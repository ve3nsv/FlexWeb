// RxVoter (receiver voting) under a simulated net: four receivers hear the
// same stations at different SNRs and delays, their audio arrives in
// jittered packets, and some add AGC, static crashes or fading. Checked:
//   - the member heard is the best one (or within 1 dB) for nearly every over;
//   - the members end up lined up (each held back by its delay difference);
//   - a move within an over never lands inside a voiced syllable;
//   - the member heard does not run dry once settled.
// Built and run by tests/test_cpp_units.py.
#include "rxvoter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

namespace {

const double kPi = 3.14159265358979323846;
int fails = 0;
// ONLY=<scenario> runs that scenario alone (the level and band tests are
// left out): its checks count, the others' are skipped.
const char *gOnly = std::getenv("ONLY");
bool gSkip = false;

#define CHECK(cond, ...) do { if (!gSkip && !(cond)) { std::printf("FAIL: "); std::printf(__VA_ARGS__); std::printf("\n"); ++fails; } } while (0)

struct Biquad {
    double b0, b1, b2, a1, a2, z1 = 0, z2 = 0;
    static Biquad make(bool high, double f, double fs) {
        const double w = 2 * kPi * f / fs, q = 0.7071, al = std::sin(w) / (2 * q), c = std::cos(w);
        Biquad b;
        const double a0 = 1 + al;
        if (high) { b.b0 = (1 + c) / 2 / a0; b.b1 = -(1 + c) / a0; b.b2 = b.b0; }
        else      { b.b0 = (1 - c) / 2 / a0; b.b1 = (1 - c) / a0;  b.b2 = b.b0; }
        b.a1 = -2 * c / a0; b.a2 = (1 - al) / a0;
        return b;
    }
    double run(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

std::vector<double> bandnoise(std::mt19937 &rng, size_t n, double fs)
{
    std::normal_distribution<double> g(0, 1);
    Biquad h1 = Biquad::make(true, 300, fs), h2 = Biquad::make(true, 300, fs);
    Biquad l1 = Biquad::make(false, 2700, fs), l2 = Biquad::make(false, 2700, fs);
    std::vector<double> y(n);
    double p = 0;
    for (size_t i = 0; i < n; ++i) {
        y[i] = l2.run(l1.run(h2.run(h1.run(g(rng)))));
        p += y[i] * y[i];
    }
    const double r = std::sqrt(p / n);
    for (double &v : y) v /= r;
    return y;
}

double uni(std::mt19937 &rng, double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); }

// Speech-like: syllables with a gliding 90-220 Hz pitch under two formants,
// one in five unvoiced; gaps between syllables and longer ones between words.
// on[] marks the samples that carry speech: 1 unvoiced, 2 voiced.
void speech(std::mt19937 &rng, std::vector<double> &out, std::vector<uint8_t> &on, size_t a, size_t b, double fs)
{
    size_t t = a;
    while (t < b) {
        const size_t syl = std::min<size_t>(size_t(uni(rng, 0.12, 0.25) * fs), b - t);
        const double amp = uni(rng, 0.5, 1.0);
        if (uni(rng, 0, 1) < 0.2) {
            std::vector<double> nz = bandnoise(rng, syl + 64, fs);
            for (size_t i = 0; i < syl; ++i) {
                out[t + i] = amp * std::pow(std::sin(kPi * i / syl), 0.6) * nz[i];
                on[t + i] = 1;
            }
        } else {
            const double f0 = uni(rng, 90, 220), glide = uni(rng, -0.15, 0.15);
            const double F1 = uni(rng, 400, 900), F2 = uni(rng, 1100, 2400);
            std::vector<double> ph(30);
            for (double &p : ph) p = uni(rng, 0, 2 * kPi);
            std::vector<double> seg(syl, 0.0);
            double acc = 0, pw = 0;
            for (size_t i = 0; i < syl; ++i) {
                const double f = f0 * (1 + glide * double(i) / syl);
                acc += 2 * kPi * f / fs;
                double s = 0;
                for (int k = 1; k < 30; ++k) {
                    const double fk = k * f;
                    if (fk > 2700) break;
                    if (fk < 240) continue;
                    const double g = std::exp(-std::pow((fk - F1) / 300, 2)) + 0.6 * std::exp(-std::pow((fk - F2) / 400, 2)) + 0.05;
                    s += g * std::sin(k * acc + ph[size_t(k)]);
                }
                seg[i] = s;
                pw += s * s;
            }
            const double r = std::sqrt(pw / syl) + 1e-9;
            for (size_t i = 0; i < syl; ++i) {
                out[t + i] = amp * std::pow(std::sin(kPi * i / syl), 0.6) * seg[i] / r;
                on[t + i] = 2;
            }
        }
        t += syl;
        t += size_t((uni(rng, 0, 1) < 0.2 ? uni(rng, 0.2, 0.4) : uni(rng, 0.04, 0.15)) * fs);
    }
}

struct Over { double a, b; std::vector<double> snr; bool resumed = false; };

static const double kLoseS = 0.23;

struct Scenario {
    const char *name;
    double snrLo, snrHi;
    bool agc = false, qrn = false;
    double doppler = 0;
    bool stall = false;     // member 2's stream stops for 3 s at 40 s, then bursts in
    double hiccup = 0;      // member 3's (the slowest) stream stops for 0.6 s at this time (s), then bursts in
    double clockStall = 0;  // the caller does not pull for 0.7 s at this time (s), and drops that time (webServer::voteTick)
    double driftPpm = 0;    // members 1-3 (the SDRs) deliver this much slower than real time (their clocks)
    double repeatStall = 0; // member 3 (the slowest) stalls this long (s) every 12 s from 30 s on, then bursts in (K1VL, a KiwiSDR, 1.0.245)
    double bestBy = 0;      // member 3 hears every new over this much (dB) better than the best of the others
    double good = 0;        // GOOD ENOUGH at this SNR as the voter reads it, member 0 the home (the radio); 0 = off
    double sharedStall = 0; // members 1-3 (every remote) stop this long (s) together every 12 s from 30 s on: a cause they share, not either receiver (1.0.259)
    double allStall = 0;    // every member, the radio too, stops this long (s) at 40 s, then bursts in (1.0.267: 10 s of silence)
    double trickle = 0;     // member trickleR stops this long (s) every 25 s from 30 s on, then catches up at trickleX times real time (K1VL, 1.0.319)
    int trickleR = 3;
    double trickleX = 2;    // ... at this many times real time
    int bestByR = 3;
    double tx = 0;          // I transmit for 6 s from this time (s): the SDRs hear me, the radio my monitor 0.98 s earlier, the voter paused
    double loseS = 0.23;    // ... how much it loses (s); 2 s = the radio's link dropped that long (1.0.339)
    int others = 0;         // the last this many members hear another conversation at othersDb, and the net not at all
    double othersDb = 15;
    bool turns = false;     // a round table: every other station is heard by member 3 alone, the rest by all but it
    double trim = 0;        // TRIM (dB) on member trimR
    int trimR = 1;
    double lose = 0;        // member 0 (the radio) loses 230 ms of audio at this time (s), arriving on time otherwise (a Flex's slice made again on a band change, 1.0.252)
};

struct Result {
    double within2 = 0, within1 = 0, meanLoss = 0, worst = 0;
    int moves = 0, midWord = 0, heardDry = 0;
    int resumed = 0, resumeFlips = 0;   // a speaker's pause over HOLD, and switches there
    int shiftedMs = 0, speechMs = 0;    // speech heard read faster or slower than real time (pitch shifted)
    int splices = 0, spliceInSpeech = 0; // corrections made as a jump, and those that landed in a syllable
    int homeGood = 0, homeKept = 0;     // GOOD ENOUGH: overs the home hears well, and kept on it
    int homeWeak = 0, weakWithin1 = 0;  // ... and the overs it does not: the best, or another that is clear
    std::vector<float> delayMs;
    double holdBefore = 0, holdAfter = 0;   // hiccup: the radio's hold, 10 s before / most of the 15 s after
    int steadyDry = 0;                  // ticks (10 ms) a member whose audio never stopped was read dry or called stalling
    int restarts1 = 0;                  // member 3 (kiwi) started over (after 60 s)
    int stallFlagged = 0;               // ticks after 40 s with a member flagged STALLS
    uint64_t sharedGaps = 0;            // gaps the voter saw shared by several members
    double maxZeroMs = 0;               // the longest run of digital silence out of the voter after 30 s
    int otherTicks[8] = {};             // OTHER: ticks each member was taken to hear another conversation
    int onTrim = 0, heardTicks = 0;     // TRIM: ticks heard on the trimmed member
    int onOthers = 0, afterOthers = 0;  // others: ticks heard on such a member, of those from 40 s on
    int lateChanges = 0;                // LATE: times a member stopped or started being waited for
    double dry0Pct = 0;                 // lose: share of the time, from 10 s after the loss on, member 0 has no audio to read
    double misalignPct = 0;             // lose: share of the time, from 20 s after the loss on, the members are read over 100 ms apart (source time)
    // Switch audibility (punch list 103d): at each change of the member
    // heard after 20 s - the speech-level step (as each is heard), the time
    // error (source time of the new against the old) and, when the switch
    // falls in a pause, the step in the output's level across it (60 ms
    // either side).
    int aba = 0;                        // changes straight back to the receiver just left, within 5 s
    double clearLoss = 0;               // speech heard: how far under the best receiver at that moment (its fades), mean dB, anything over 16 dB counted as 16
    int switches = 0, levelOver = 0, timeOver = 0, noiseN = 0, noiseOver = 0;
    double levelMax = 0, timeMaxMs = 0, noiseMax = 0;
};

Result run(const Scenario &sc, unsigned seed, int nOvers, int rate)
{
    gSkip = gOnly && std::string(gOnly) != sc.name;
    if (gSkip) return Result();
    std::mt19937 rng(seed);
    const std::vector<double> lat = {0.10, 0.30, 0.45, 0.60};
    const int nrx = int(lat.size());
    std::vector<Over> overs;
    double t = 3.0;
    for (int k = 0; k < nOvers; ++k) {
        // One over in three is the last speaker again after a pause just
        // over HOLD (the same paths); the others are a new station, which
        // takes longer to come in.
        Over o;
        o.resumed = k > 0 && uni(rng, 0, 1) < 0.33;
        if (o.resumed) t = overs.back().b + uni(rng, 0.85, 1.1);
        o.a = t;
        o.b = t + uni(rng, 3, 10);
        if (o.resumed) o.snr = overs.back().snr;
        else for (int r = 0; r < nrx; ++r) o.snr.push_back(uni(rng, sc.snrLo, sc.snrHi));
        if (!o.resumed && sc.bestBy > 0) {
            o.snr[size_t(sc.bestByR)] = -99;
            o.snr[size_t(sc.bestByR)] = *std::max_element(o.snr.begin(), o.snr.end()) + sc.bestBy;
        }
        for (int q = 0; q < sc.others; ++q) o.snr[size_t(nrx - 1 - q)] = -25;
        if (sc.turns && !o.resumed) {
            if (k % 2) o.snr = {-25, -25, -25, 15};
            else o.snr[3] = -25;
        }
        overs.push_back(o);
        t = o.b + uni(rng, 1.4, 3.0);
    }
    const double fs = rate;
    const size_t total = size_t((t + 3.0) * fs);
    std::vector<double> sp(total, 0.0);
    std::vector<uint8_t> on(total, 0);
    for (const Over &o : overs) speech(rng, sp, on, size_t(o.a * fs), size_t(o.b * fs), fs);
    double pw = 0;
    size_t cnt = 0;
    for (size_t i = 0; i < total; ++i) if (on[i]) { pw += sp[i] * sp[i]; ++cnt; }
    const double norm = std::sqrt(pw / std::max<size_t>(cnt, 1));
    for (double &v : sp) v /= norm;

    // Each receiver's audio (source time) and its true signal power per over.
    std::vector<std::vector<int16_t>> rx(static_cast<size_t>(nrx));
    std::vector<std::vector<double>> truth(overs.size(), std::vector<double>(size_t(nrx)));
    std::vector<std::vector<float>> nowDb(static_cast<size_t>(nrx));   // SNR at each moment (10 ms), with the fading
    const double noiseAmp = 300.0;                      // int16 noise RMS
    for (int r = 0; r < nrx; ++r) {
        std::vector<double> nz = bandnoise(rng, total, fs);
        std::vector<double> y(total);
        // Fading: a sum of 8 Doppler-shifted paths, unit mean power.
        std::vector<double> fd(8), fph(8);
        for (int k = 0; k < 8; ++k) { fd[size_t(k)] = sc.doppler * std::cos(uni(rng, 0, 2 * kPi)); fph[size_t(k)] = uni(rng, 0, 2 * kPi); }
        std::vector<double> sigPow(overs.size(), 0.0), sigCnt(overs.size(), 0.0);
        size_t ov = 0;
        for (size_t i = 0; i < total; ++i) {
            const double ts = double(i) / fs;
            while (ov < overs.size() && ts > overs[ov].b) ++ov;
            double g = 1.0;
            if (sc.doppler > 0) {
                double re = 0, im = 0;
                for (int k = 0; k < 8; ++k) { const double a = 2 * kPi * fd[size_t(k)] * ts + fph[size_t(k)]; re += std::cos(a); im += std::sin(a); }
                g = std::max(std::sqrt((re * re + im * im) / 8.0), 0.056);
            }
            double s = 0;
            if (ov < overs.size() && ts >= overs[ov].a) {
                s = sp[i] * std::pow(10.0, overs[ov].snr[size_t(r)] / 20) * g;
                if (on[i]) { sigPow[ov] += s * s; sigCnt[ov] += 1; }
            }
            if (i % size_t(rate / 100) == 0)
                nowDb[size_t(r)].push_back(ov < overs.size() ? float(overs[ov].snr[size_t(r)] + 20 * std::log10(g)) : -99.f);
            y[i] = (s + nz[i]) * noiseAmp;
        }
        if (r >= nrx - sc.others) {
            // One conversation all through, in step on every such member.
            std::mt19937 qr(seed + 1000);
            std::vector<double> q(total, 0.0);
            std::vector<uint8_t> qo(total, 0);
            for (double a = 1; a < double(total) / fs - 9;) {
                const double b = a + uni(qr, 4, 8);
                speech(qr, q, qo, size_t(a * fs), size_t(b * fs), fs);
                a = b + uni(qr, 0.5, 2.0);
            }
            double e = 0;
            size_t c = 0;
            for (size_t i = 0; i < total; ++i) if (qo[i]) { e += q[i] * q[i]; ++c; }
            const double k = noiseAmp * std::pow(10.0, sc.othersDb / 20) / std::sqrt(e / double(std::max<size_t>(c, 1)));
            for (size_t i = 0; i < total; ++i) y[i] += k * q[i];
        }
        for (size_t k = 0; k < overs.size(); ++k) truth[k][size_t(r)] = 10 * std::log10(sigPow[k] / std::max(sigCnt[k], 1.0) + 1e-12);
        if (sc.qrn) {
            const int bursts = int(total / fs);
            for (int k = 0; k < bursts; ++k) {
                const size_t i = size_t(uni(rng, 0, double(total - size_t(0.04 * fs))));
                const size_t L = size_t(uni(rng, 0.005, 0.03) * fs);
                const double a = noiseAmp * std::pow(10.0, uni(rng, 15, 30) / 20);
                std::normal_distribution<double> g(0, 1);
                for (size_t j = 0; j < L; ++j) y[i + j] += a * g(rng);
            }
        }
        if (sc.agc && r > 0) {
            // Fast attack, hang, then the gain creeps up again (the noise rises).
            const double hang[] = {0, 0.3, 1.0, 0.1}, decay[] = {0, 20, 6, 40};
            const int fr = rate / 50;
            double gdb = 0;
            int hold = 0;
            for (size_t i = 0; i + size_t(fr) <= total; i += size_t(fr)) {
                double e = 0;
                for (int j = 0; j < fr; ++j) e += y[i + size_t(j)] * y[i + size_t(j)];
                e = std::sqrt(e / fr) + 1e-9;
                const double want = std::min(20 * std::log10(8000.0 / e), 40.0);
                if (want < gdb) { gdb = want; hold = int(hang[r] * 50); }
                else if (hold > 0) --hold;
                else gdb = std::min(want, gdb + decay[r] / 50);
                const double gl = std::pow(10.0, gdb / 20);
                for (int j = 0; j < fr; ++j) y[i + size_t(j)] *= gl;
            }
        }
        rx[size_t(r)].resize(total);
        for (size_t i = 0; i < total; ++i) rx[size_t(r)][i] = int16_t(std::max(-32768.0, std::min(32767.0, y[i])));
    }

    if (sc.tx > 0) {
        const size_t a0 = size_t(sc.tx * fs), n = size_t(6 * fs), lead = size_t(0.98 * fs);
        std::vector<double> mine(n + lead, 0.0);
        std::vector<uint8_t> mon(n + lead, 0);
        speech(rng, mine, mon, 0, n, fs);
        for (size_t i = 0; i < n && a0 + i < total; ++i) {
            for (int q = 1; q < nrx; ++q)
                rx[size_t(q)][a0 + i] = int16_t(std::max(-32000.0, std::min(32000.0, rx[size_t(q)][a0 + i] + 8000.0 * mine[i])));
            rx[0][a0 + i] = int16_t(std::max(-32000.0, std::min(32000.0, 3000.0 * mine[i + lead] + 100.0 * std::sin(double(i)))));
        }
    }

    // Deliver: the radio in steady 20 ms packets, the SDRs in 40 ms packets
    // arriving up to 60 ms late; the voter is read every 10 ms.
    RxVoter v(rate);
    v.setMembers(nrx);
    {
        RxVoter::Settings vs = v.settings();
        vs.goodDb = sc.good;
        v.setSettings(vs);
        if (sc.good > 0) v.setHome(0);
        v.setTrim(sc.trimR, sc.trim);
    }
    std::vector<size_t> sent(size_t(nrx), 0);
    std::vector<double> nextArrive(size_t(nrx), 0);
    const size_t tick = size_t(rate / 100);
    std::vector<int16_t> out(tick);
    double zeroRun = 0.0;
    std::vector<int> heardAt;                          // per 10 ms tick
    std::vector<double> srcAt;                         // source time then heard
    uint64_t prevMoves = 0;
    int prevHeard = -1, leftR = -1;
    double leftT = -1e9;
    uint32_t prevSplices = 0;
    double prevSample = 0.0;
    Result res;
    // A member's sample count runs on the source clock, but for the radio
    // after it lost audio: its samples from then on are kLoseS later.
    auto srcOf = [&](int r, double sample) {
        return sample / fs + (sc.lose > 0 && r == 0 && sample >= sc.lose * fs ? sc.loseS : 0.0);
    };
    int misN = 0, misOut = 0;
    long dryN = 0, dry0 = 0;
    std::vector<double> outDb;                         // output level per 10 ms tick
    struct PendingNoise { size_t tick; size_t src; };
    std::vector<PendingNoise> pendingNoise;
    for (size_t w = 0; w + tick < total; w += tick) {
        const double wall = double(w) / fs;
        for (int r = 0; r < nrx; ++r) {
            const size_t pkt = size_t((r == 0 ? 0.02 : 0.04) * fs);
            while (true) {
                const size_t s0 = sent[size_t(r)];
                if (s0 + pkt > total) break;
                const double srcEnd = double(s0 + pkt) / fs;
                double arrive = srcEnd * (r == 0 ? 1.0 : 1.0 + sc.driftPpm * 1e-6) + lat[size_t(r)] + (r == 0 ? 0.0 : uni(rng, 0, 0.06));
                if (sc.stall && r == 2 && srcEnd > 40 && srcEnd < 43) arrive = std::max(arrive, 43.0 + lat[2]);
                if (sc.repeatStall > 0 && r == 3 && srcEnd > 30) {
                    const double ph = std::fmod(srcEnd - 30, 12.0);
                    if (ph < sc.repeatStall) arrive = std::max(arrive, srcEnd - ph + sc.repeatStall + lat[3]);
                }
                if (sc.sharedStall > 0 && r >= 1 && srcEnd > 30) {
                    const double ph = std::fmod(srcEnd - 30, 12.0);
                    if (ph < sc.sharedStall) arrive = std::max(arrive, srcEnd - ph + sc.sharedStall + 0.65);
                }
                if (sc.trickle > 0 && r == sc.trickleR && srcEnd > 30) {
                    const double ph = std::fmod(srcEnd - 30, 25.0);
                    if (ph < sc.trickle * sc.trickleX / (sc.trickleX - 1)) arrive = std::max(arrive, srcEnd - ph + sc.trickle + ph / sc.trickleX + lat[size_t(r)]);
                }
                if (sc.allStall > 0 && srcEnd > 40 && srcEnd < 40 + sc.allStall)
                    arrive = std::max(arrive, 40 + sc.allStall + lat[size_t(r)]);
                if (sc.hiccup > 0 && r == 3 && srcEnd > sc.hiccup && srcEnd < sc.hiccup + 0.6)
                    arrive = std::max(arrive, sc.hiccup + 0.6 + lat[3]);
                arrive = std::max(arrive, nextArrive[size_t(r)]);   // in order
                if (arrive > wall) break;
                if (sc.lose > 0 && r == 0 && s0 >= size_t(sc.lose * fs) && s0 < size_t(sc.lose * fs) + pkt) {
                    sent[0] += size_t(sc.loseS * fs);           // never delivered
                    continue;
                }
                nextArrive[size_t(r)] = arrive;
                v.push(r, rx[size_t(r)].data() + s0, int(pkt));
                sent[size_t(r)] += pkt;
            }
        }
        if (sc.clockStall > 0 && wall >= sc.clockStall && wall < sc.clockStall + 0.7) continue;
        if (sc.tx > 0) v.setPaused(wall >= sc.tx && wall < sc.tx + 6.6);
        v.pull(out.data(), int(tick));
        {
            bool z = true;
            for (size_t j = 0; j < tick && z; ++j) z = out[j] == 0;
            zeroRun = z ? zeroRun + double(tick) / fs : 0.0;
            if (wall > 30) res.maxZeroMs = std::max(res.maxZeroMs, zeroRun * 1000.0);
        }
        if (sc.trickle > 0 && wall > 30)
            for (int r = 0; r < nrx; ++r)
                if (r != sc.trickleR && (!v.stat(r).live || v.stat(r).stallMs > 0.f)) ++res.steadyDry;
        const int h = v.heard();
        for (int r = 0; r < nrx; ++r) res.otherTicks[r] += v.stat(r).other;
        if (wall > 40) { ++res.afterOthers; res.onOthers += h >= nrx - sc.others; }
        // Pitch: the member heard read at other than real time while its
        // speech is heard (0.3 % is 5 cents, under what is heard).
        // A splice is a jump, not a pitch change: its tick is left out.
        const uint32_t spl = h >= 0 ? v.stat(h).splices : 0;
        if (h >= 0 && h == prevHeard && wall > 20) {
            const double smp = v.stat(h).sample;
            const size_t si = size_t(std::max(0.0, smp));
            if (si < total && on[si]) {
                res.speechMs += 10;
                if (spl == prevSplices && std::fabs((smp - prevSample) / double(tick) - 1.0) > 0.004) res.shiftedMs += 10;
                if (spl != prevSplices) ++res.spliceInSpeech;
            }
        }
        if (h >= 0 && h == prevHeard && spl != prevSplices) ++res.splices;
        {
            double e = 0;
            for (int16_t x : out) e += double(x) * x;
            outDb.push_back(10 * std::log10(e / double(tick) / (32767.0 * 32767.0) + 1e-12));
        }
        if (h >= 0 && prevHeard >= 0 && h != prevHeard && wall > 20) {
            ++res.switches;
            if (h == leftR && wall - leftT < 5.0) ++res.aba;
            leftR = prevHeard;
            leftT = wall;
            const RxVoter::Stat a = v.stat(prevHeard), b = v.stat(h);
            if (a.levelDb > -98.f && b.levelDb > -98.f && a.levelSet && b.levelSet) {
                const double d = std::fabs(double(a.levelDb) - double(b.levelDb));
                res.levelMax = std::max(res.levelMax, d);
                res.levelOver += d > 1.0;
            }
            const double te = std::fabs(srcOf(h, b.sample) - srcOf(prevHeard, a.sample)) * 1000.0;
            res.timeMaxMs = std::max(res.timeMaxMs, te);
            res.timeOver += te > 5.0;
            if (std::getenv("SWDBG") && te > 5.0)
                std::printf("  switch %.2f s %d->%d time %.1f ms (late %d/%d, realigns %u/%u, moved %d, pick frame %llu)\n", wall, prevHeard, h, te,
                            a.late, b.late, a.realigns, b.realigns, int(v.lastPick().moved), (unsigned long long)v.lastPick().frame);
            pendingNoise.push_back({outDb.size(), size_t(std::max(0.0, b.sample))});
        }
        prevHeard = h;
        prevSplices = spl;
        prevSample = h >= 0 ? v.stat(h).sample : 0.0;
        heardAt.push_back(h);
        if (wall > 20 && h >= 0) { ++res.heardTicks; res.onTrim += h == sc.trimR; }
        if (std::getenv("CAL") && h >= 0) {
            const double src = srcOf(h, v.stat(h).sample);
            for (size_t k = 0; k < overs.size(); ++k)
                if (src > overs[k].a + 1.5 && src < overs[k].b) {
                    for (int r = 0; r < nrx; ++r) { const float e = v.stat(r).snrDb; if (e > -98.f && v.stat(r).live) std::printf("CAL %.2f %.2f\n", truth[k][size_t(r)], e); }
                    break;
                }
        }
        srcAt.push_back(h >= 0 ? srcOf(h, v.stat(h).sample) : -1.0);
        if (sc.lose > 0 && wall > sc.lose + 10) { ++dryN; if (!v.stat(0).live) ++dry0; }
        if ((sc.lose > 0 && wall > sc.lose + 20) || (sc.tx > 0 && wall > sc.tx + 8)) {
            ++misN;
            double lo = 1e9, hi = -1e9;
            for (int r = 0; r < nrx; ++r) {
                const RxVoter::Stat st = v.stat(r);
                if (!st.live || st.late) continue;
                lo = std::min(lo, srcOf(r, st.sample));
                hi = std::max(hi, srcOf(r, st.sample));
            }
            if (hi - lo > 0.1) ++misOut;
        }
        // A move inside an over: was a voiced syllable under way (the 60 ms
        // up to it)? A syllable may start just as the switch is made, after
        // the gap it waited for - that sounds like a switch between words.
        // (Every member's sample count runs on the source clock here.)
        if (v.moves() != prevMoves && wall > 20) {
            const double src = v.stat(h).sample / fs - 0.01;   // the 10 ms just read
            int voiced = 0, n = 0;
            for (double d = -0.06; d <= 0.0; d += 0.005) {
                const size_t i = size_t(std::max(0.0, src + d) * fs);
                if (i < total) { voiced += on[i] == 2; ++n; }
            }
            if (voiced * 2 > n) ++res.midWord;
        }
        prevMoves = v.moves();
        const double ev = sc.hiccup > 0 ? sc.hiccup : sc.clockStall;
        if (ev > 0 && v.stat(0).live) {
            const double b = v.stat(0).bufferMs;
            if (wall > ev - 10 && wall < ev) res.holdBefore = std::max(res.holdBefore, b);
            if (wall > ev + 10 && wall < ev + 18) res.holdAfter = std::max(res.holdAfter, b);
        }
        if (wall > 20 && h >= 0 && v.stat(h).live && v.stat(h).bufferMs < 1.0) {
            ++res.heardDry;
            if (std::getenv("DRYDBG")) std::printf("DRY t %.2f h %d buf %.1f moves %d\n", wall, h, v.stat(h).bufferMs, int(v.moves()));
        }
        if (std::getenv("VDBG") && (std::getenv("VALL") || w % size_t(fs / 4) < tick) && wall > std::atof(std::getenv("VDBG")) && wall < std::atof(std::getenv("VDBG")) + 3) {
            std::printf("t %6.2f h %d", wall, h);
            for (int r = 0; r < nrx; ++r) { const auto st = v.stat(r);
                std::printf(" | %d %s%s%s b%4.0f d%4.0f snr%5.1f", r, st.live ? "L" : "-", st.late ? "P" : "", st.stallMs > 0 ? "S" : "", st.bufferMs, st.delayMs, st.snrDb); }
            std::printf("\n");
        }
        if (wall <= 60) res.restarts1 = -int(v.stat(3).restarts);
        if (wall > 40) for (int r = 0; r < nrx; ++r) res.stallFlagged += v.stat(r).stallMs > 0;
    }
    res.restarts1 += int(v.stat(3).restarts);
    res.sharedGaps = v.sharedStalls();
    // The hiss across a switch made in a pause: 60 ms before against 60 ms
    // after (the switch tick's output is the old one's), when no speech is
    // in the source around it.
    for (const PendingNoise &p : pendingNoise) {
        if (p.tick < 7 || p.tick + 6 > outDb.size()) continue;
        bool quiet = true;
        for (double d = -0.1; d <= 0.1 && quiet; d += 0.005) {
            const double si = double(p.src) + d * fs;
            if (si >= 0 && size_t(si) < total && on[size_t(si)]) quiet = false;
        }
        if (!quiet) continue;
        double before = 0, after = 0;
        for (int k = 1; k <= 6; ++k) before += std::pow(10.0, outDb[p.tick - 1 - size_t(k)] / 10);
        for (int k = 0; k < 6; ++k) after += std::pow(10.0, outDb[p.tick + size_t(k)] / 10);
        const double d = std::fabs(10 * std::log10(before / after));
        ++res.noiseN;
        res.noiseMax = std::max(res.noiseMax, d);
        res.noiseOver += d > 2.0;
        if (std::getenv("SWDBG") && d > 2.0) std::printf("  hiss step %.1f dB at %.2f s\n", d, double(p.tick) * tick / fs);
    }
    if (misN) res.misalignPct = 100.0 * misOut / misN;
    if (dryN) res.dry0Pct = 100.0 * dry0 / dryN;
    res.moves = int(v.moves());
    for (int r = 0; r < nrx; ++r) {
        res.delayMs.push_back(v.stat(r).delayMs);
        res.lateChanges += int(v.stat(r).lateChanges);
    }

    // Score: what was heard during each over's speech, after the vote.
    double sumLoss = 0;
    int counted = 0, good = 0, good2 = 0, clearN = 0;
    // The member heard at a source time (the last tick that reached it).
    auto heardAtSrc = [&](double src) {
        int h = -1;
        for (size_t ti = 0; ti < heardAt.size(); ++ti)
            if (heardAt[ti] >= 0 && srcAt[ti] <= src) h = heardAt[ti];
        return h;
    };
    for (size_t k = 0; k < overs.size(); ++k) {
        if (overs[k].a < 15) continue;                 // let the alignment settle
        const double srcA = overs[k].a + v.settings().decideS + 0.3;
        double heardLin = 0;
        int n = 0, onHome = 0;
        for (size_t ti = 0; ti < heardAt.size(); ++ti) {
            if (heardAt[ti] < 0 || srcAt[ti] < srcA || srcAt[ti] > overs[k].b) continue;
            heardLin += std::pow(10.0, truth[k][size_t(heardAt[ti])] / 10);
            onHome += heardAt[ti] == 0;
            ++n;
        }
        if (!n) continue;
        if (sc.good > 0) {
            const double bestK = *std::max_element(truth[k].begin(), truth[k].end());
            const double lossK = bestK - 10 * std::log10(heardLin / n);
            if (truth[k][0] >= 20) { ++res.homeGood; res.homeKept += onHome * 10 >= n * 9; }
            else if (truth[k][0] < 12) { ++res.homeWeak; res.weakWithin1 += lossK <= 1.0 || 10 * std::log10(heardLin / n) >= sc.good - 4; }
        }
        if (overs[k].resumed) {
            // The same speaker after a pause: a switch between the end of
            // the last over and the pick in this one is a needless flip,
            // unless the receiver left was more than 1 dB worse.
            const int before = heardAtSrc(overs[k - 1].b - 0.2), after = heardAtSrc(srcA);
            ++res.resumed;
            if (before >= 0 && after >= 0 && before != after
                && truth[k][size_t(after)] < truth[k][size_t(before)] + 1.0) ++res.resumeFlips;
        }
        const double best = *std::max_element(truth[k].begin(), truth[k].end());
        const double loss = best - 10 * std::log10(heardLin / n);
        sumLoss += loss;
        res.worst = std::max(res.worst, loss);
        good += loss <= 1.0;
        good2 += loss <= 2.0;
        ++counted;
    }
    res.within1 = counted ? 100.0 * good / counted : 0;
    res.within2 = counted ? 100.0 * good2 / counted : 0;
    res.meanLoss = counted ? sumLoss / counted : 99;
    for (size_t ti = 2000; ti < heardAt.size(); ++ti) {
        const size_t i = size_t(std::max(0.0, srcAt[ti]) * fs), k = i / tick;
        if (heardAt[ti] < 0 || i >= total || on[i] != 2 || k >= nowDb[0].size()) continue;
        float b = -99.f;
        for (int r = 0; r < nrx; ++r) b = std::max(b, nowDb[size_t(r)][k]);
        res.clearLoss += double(std::min(b, 16.f) - std::min(nowDb[size_t(heardAt[ti])][k], 16.f));
        ++clearN;
    }
    if (clearN) res.clearLoss /= clearN;
    return res;
}

void report(const char *name, const Result &r)
{
    if (gSkip) return;
    std::printf("%-8s best within 1 dB %3.0f%%  mean loss %.2f dB  worst %.1f dB  moves %d  mid-word %d  dry %d  flips %d/%d  pitch %.1f%%  splices %d (%d in speech)  delays",
                name, r.within1, r.meanLoss, r.worst, r.moves, r.midWord, r.heardDry, r.resumeFlips, r.resumed,
                r.speechMs ? 100.0 * r.shiftedMs / r.speechMs : 0.0, r.splices, r.spliceInSpeech);
    for (float d : r.delayMs) std::printf(" %.0f", d);
    std::printf(" ms  late %d\n", r.lateChanges);
    // Every member hears the one net in these.
    for (int i = 0; i < 4; ++i) CHECK(r.otherTicks[i] == 0, "%s: member %d taken to hear another conversation (%d ticks)", name, i, r.otherTicks[i]);
    std::printf("%-8s switches %d: level step max %.1f dB (%d over 1 dB), time max %.1f ms (%d over 5 ms), hiss step in pauses max %.1f dB (%d of %d over 2 dB)\n",
                name, r.switches, r.levelMax, r.levelOver, r.timeMaxMs, r.timeOver, r.noiseMax, r.noiseOver, r.noiseN);
    // Switches nobody should hear: the place in the speech within 10 ms
    // (no more than 3 over 5 ms), the hiss in a pause within 3 dB (6 under
    // the AGC test's radio, whose noise swells between words), the speech
    // level within 1 dB on all but 3 (the members here have no AGC: each
    // over's level follows its SNR until LEVEL has measured it). The kiwi
    // test's switches are forced (a receiver ran dry) and not held to it.
    const std::string n(name);
    if (n == "kiwi") return;
    CHECK(r.timeMaxMs <= 10.0 && r.timeOver <= 3, "%s: a switch %.1f ms off in the speech (%d over 5 ms)", name, r.timeMaxMs, r.timeOver);
    CHECK(r.levelOver <= 3 && r.levelMax <= 4.5, "%s: %d switches stepped the level over 1 dB (at most %.1f)", name, r.levelOver, r.levelMax);
    CHECK(r.noiseMax <= (n == "agc" ? 6.0 : 3.0), "%s: the hiss stepped %.1f dB on a switch in a pause", name, r.noiseMax);
    // Receivers that hear the station alike: no level step at all.
    if (n == "close") CHECK(r.levelMax <= 3.0, "close: the level stepped %.1f dB on a switch", r.levelMax);
}

// MATCH: the same station and band noise reach an "UberSDR" (ka9q-radio's
// AGC, given the true noise level) and the "radio" (its own AGC, which lets
// the noise come up between words, at another level). Each is locked in turn
// and heard; with MATCH on the radio their speech and the hiss between words
// agree, without it they do not.
struct Levels { double speechDb, gapDb; int peak = 0; };

Levels levelsOf(const std::vector<int16_t> &out, int rate)
{
    const size_t hop = size_t(rate / 50);
    std::vector<double> db;
    for (size_t i = size_t(rate) * 12; i + hop <= out.size(); i += hop) {     // after 12 s
        double p = 0;
        for (size_t j = 0; j < hop; ++j) p += double(out[i + j]) * out[i + j];
        db.push_back(10 * std::log10(p / hop / (32767.0 * 32767.0) + 1e-12));
    }
    std::sort(db.begin(), db.end());
    int peak = 0;
    for (size_t i = size_t(rate) * 12; i < out.size(); ++i) peak = std::max(peak, std::abs(int(out[i])));
    return {db[db.size() * 9 / 10], db[db.size() / 10], peak};
}

Levels matchRun(double snrDb, int lockMember, bool match, unsigned seed, int rate, double uberDb = 0.0, bool home = false,
                bool radioDeaf = false, double radioGainDb = 0.0, double volume = 1.0)
{
    std::mt19937 rng(seed);
    const double fs = rate;
    const size_t n = size_t(fs * 45);
    std::vector<double> sp(n, 0.0);
    std::vector<uint8_t> on(n, 0);
    speech(rng, sp, on, size_t(fs * 2), n, fs);
    const std::vector<double> nz = bandnoise(rng, n, fs);
    const double sigA = std::pow(10.0, snrDb / 20.0);       // noise rms 1
    std::vector<double> ant(n);
    for (size_t i = 0; i < n; ++i) ant[i] = sigA * sp[i] + nz[i];

    // ka9q-radio linear.c, per 20 ms block, with the true noise amplitude.
    const double H = 32767.0 * 0.17782794, thr = 0.17782794;
    const size_t hop = size_t(fs / 50);
    std::vector<int16_t> uber(n), radio(n);
    {
        double g = 0;
        for (size_t b = 0; b + hop <= n; b += hop) {
            double p = 0;
            for (size_t j = 0; j < hop; ++j) p += ant[b + j] * ant[b + j];
            const double ampl = std::sqrt(p / hop);
            double ng = std::min(H / ampl, thr * H / 1.0);
            if (g > 0) ng = std::min(ng, g * std::pow(10.0, 20.0 * 0.02 / 20.0));
            const double step = g > 0 ? std::pow(ng / g, 1.0 / hop) : 1.0;
            if (g <= 0) g = ng;
            for (size_t j = 0; j < hop; ++j) {
                uber[b + j] = int16_t(std::max(-32767.0, std::min(32767.0, ant[b + j] * g * std::pow(10.0, uberDb / 20.0))));
                g *= step;
            }
        }
    }
    // A radio's AGC: fast attack, 500 ms decay, up to a gain that puts the
    // band noise at -20 dBFS between words; speech to -8 dBFS.
    {
        double env = 0;
        const double att = 1 - std::exp(-1 / (0.002 * fs)), rel = 1 - std::exp(-1 / (0.5 * fs));
        const double gmax = 32767.0 * 0.1;
        for (size_t i = 0; i < n; ++i) {
            const double a = std::fabs(ant[i]);
            env += (a > env ? att : rel) * (a - env);
            const double g = std::min(gmax, 32767.0 * 0.4 / std::max(env, 1e-6));
            radio[i] = int16_t(std::max(-32767.0, std::min(32767.0, (radioDeaf ? nz[i] : ant[i]) * g * std::pow(10.0, radioGainDb / 20.0))));
        }
    }

    RxVoter v(rate);
    v.setMembers(2);
    v.setPassband(300, 2700);
    v.setNeedsMatch(0, match);       // the radio
    if (home) v.setHome(0);
    v.setLock(lockMember);
    v.setVolume(volume);
    std::vector<int16_t> out(n), buf(hop / 2);
    const size_t step = hop / 2;
    for (size_t i = 0; i + step <= n; i += step) {
        v.push(0, radio.data() + i, int(step));
        v.push(1, uber.data() + i, int(step));
        v.pull(out.data() + i, int(step));
    }
    return levelsOf(out, rate);
}

void matchTests(int rate)
{
    // OUTPUT: no gain of its own - the vote plays at the level every member
    // is brought to, the UberSDR's as it arrives (5 dB under the nominal
    // here), whichever member is heard, never over -1 dBFS.
    for (double snr : {15.0, 30.0}) {
        const Levels raw = matchRun(snr, 1, false, 23, rate, -5.0);   // the UberSDR alone
        const Levels u = matchRun(snr, 1, true, 23, rate, -5.0, true);
        const Levels r = matchRun(snr, 0, true, 23, rate, -5.0, true);
        std::printf("output %2.0f dB SNR @%d: speech UberSDR alone %.1f, voted uber %.1f radio %.1f dBFS; "
                    "between words uber %.1f radio %.1f; peaks %d / %d\n",
                    snr, rate, raw.speechDb, u.speechDb, r.speechDb, u.gapDb, r.gapDb, u.peak, r.peak);
        CHECK(std::fabs(u.speechDb - raw.speechDb) <= 2.5, "output %.0f dB: voted uber %.1f vs the UberSDR alone %.1f dBFS", snr, u.speechDb, raw.speechDb);
        CHECK(std::fabs(r.speechDb - raw.speechDb) <= 2.5, "output %.0f dB: voted radio %.1f vs the UberSDR alone %.1f dBFS", snr, r.speechDb, raw.speechDb);
        CHECK(std::fabs(u.speechDb + 15.0) <= 4.0 && std::fabs(r.speechDb + 15.0) <= 4.0, "output %.0f dB: voted speech %.1f / %.1f, want near -15 dBFS", snr, u.speechDb, r.speechDb);
        CHECK(std::fabs(u.gapDb - r.gapDb) <= 3.0, "output %.0f dB: between words %.1f vs %.1f dBFS", snr, r.gapDb, u.gapDb);
        CHECK(std::max(u.peak, r.peak) <= 29300, "output %.0f dB: peak %d over -1 dBFS", snr, std::max(u.peak, r.peak));
    }
    // A fixed level: the radio's own level (its AF on a Flex) moves nothing
    // (following it swung the output 9 dB from over to over, 1.0.252), and
    // the volume (AF while voting) is a plain gain after the vote.
    {
        const Levels lo = matchRun(15.0, 0, true, 23, rate, -5.0, true, false, -10.0);
        const Levels hi = matchRun(15.0, 0, true, 23, rate, -5.0, true, false, 0.0);
        const Levels half = matchRun(15.0, 0, true, 23, rate, -5.0, true, false, 0.0, 0.5);
        std::printf("output level @%d: radio 10 dB down %.1f, as it is %.1f dBFS; volume 0.5 %.1f dBFS\n",
                    rate, lo.speechDb, hi.speechDb, half.speechDb);
        CHECK(std::fabs(lo.speechDb - hi.speechDb) <= 1.0, "output: radio 10 dB down moved the vote %.1f -> %.1f dBFS", hi.speechDb, lo.speechDb);
        CHECK(std::fabs(half.speechDb - hi.speechDb + 6.0) <= 1.0, "volume 0.5: %.1f vs %.1f dBFS, not 6 dB down", half.speechDb, hi.speechDb);
    }
    // levelGap: the radio's own level against the receivers', for the
    // Flex's audio level (webServer::voteFlexLevel).
    {
        RxVoter v(rate);
        v.setMembers(2);
        v.setPassband(300, 2700);
        v.setNeedsMatch(0, true);
        double gapAt[2] = {0, 0};
        for (int k = 0; k < 2; ++k) {
            const double radioDb = k ? -10.0 : 0.0;
            std::mt19937 rng(31);
            const double fs = rate;
            const size_t n = size_t(fs * 30);
            std::vector<double> sp(n, 0.0);
            std::vector<uint8_t> on(n, 0);
            speech(rng, sp, on, size_t(fs * 1), n, fs);
            const std::vector<double> nz = bandnoise(rng, n, fs);
            std::vector<int16_t> a(n), b(n), out(n);
            for (size_t i = 0; i < n; ++i) {
                const double x = 10.0 * sp[i] + nz[i];
                b[i] = int16_t(std::max(-32767.0, std::min(32767.0, x * 1500.0 * std::pow(10.0, -5.0 / 20.0))));
                a[i] = int16_t(std::max(-32767.0, std::min(32767.0, x * 1500.0 * std::pow(10.0, radioDb / 20.0))));
            }
            v.resetRawLevel(0);
            const size_t step = size_t(fs / 100);
            for (size_t i = 0; i + step <= n; i += step) {
                v.push(0, a.data() + i, int(step));
                v.push(1, b.data() + i, int(step));
                v.pull(out.data() + i, int(step));
            }
            CHECK(v.levelGap(0, gapAt[k]), "levelGap: no answer after 30 s of speech (radio %+.0f dB)", radioDb);
        }
        std::printf("levelGap @%d: radio 5 dB over the receiver %+.1f dB, 5 dB under %+.1f dB\n", rate, gapAt[0], gapAt[1]);
        CHECK(std::fabs(gapAt[0] + 5.0) <= 2.0, "levelGap: radio 5 dB over reads %+.1f dB", gapAt[0]);
        CHECK(std::fabs(gapAt[1] - 5.0) <= 2.0, "levelGap: radio 5 dB under reads %+.1f dB", gapAt[1]);
    }
    // A radio that hears only noise (the weakest receiver, 1.0.242: no
    // clear speech to measure its level on): the vote plays the UberSDR at
    // its own level.
    {
        const Levels alone = matchRun(20.0, 1, false, 23, rate, -5.0);
        const Levels u = matchRun(20.0, 1, true, 23, rate, -5.0, true, true);
        std::printf("output, radio hears nothing @%d: voted uber speech %.1f, between words %.1f dBFS, peak %d\n",
                    rate, u.speechDb, u.gapDb, u.peak);
        CHECK(std::fabs(u.speechDb - alone.speechDb) <= 1.5, "output, radio deaf: speech %.1f dBFS, the UberSDR alone %.1f", u.speechDb, alone.speechDb);
        CHECK(u.peak <= 29300, "output, radio deaf: peak %d over -1 dBFS", u.peak);
    }
    // An UberSDR delivering its audio 5 dB under the nominal level (K3FEF and
    // N2EPE did): the radio is trimmed to it.
    for (double snr : {15.0, 30.0}) {
        const Levels u = matchRun(snr, 1, true, 23, rate, -5.0);
        const Levels r = matchRun(snr, 0, true, 23, rate, -5.0);
        std::printf("match %2.0f dB SNR @%d, UberSDR 5 dB low: speech uber %.1f radio %.1f, between words uber %.1f radio %.1f dBFS\n",
                    snr, rate, u.speechDb, r.speechDb, u.gapDb, r.gapDb);
        CHECK(std::fabs(u.speechDb - r.speechDb) <= 2.5, "trim %.0f dB: speech %.1f vs %.1f dBFS", snr, r.speechDb, u.speechDb);
        CHECK(std::fabs(u.gapDb - r.gapDb) <= 3.0, "trim %.0f dB: between words %.1f vs %.1f dBFS", snr, r.gapDb, u.gapDb);
    }
    for (double snr : {6.0, 15.0, 30.0}) {
        const Levels u = matchRun(snr, 1, true, 21, rate);
        const Levels r = matchRun(snr, 0, true, 21, rate);
        const Levels raw = matchRun(snr, 0, false, 21, rate);
        std::printf("match %2.0f dB SNR @%d: speech uber %.1f radio %.1f (unmatched %.1f) dBFS, "
                    "between words uber %.1f radio %.1f (unmatched %.1f)\n",
                    snr, rate, u.speechDb, r.speechDb, raw.speechDb, u.gapDb, r.gapDb, raw.gapDb);
        CHECK(std::fabs(u.speechDb - r.speechDb) <= 2.5, "match %.0f dB: speech %.1f vs %.1f dBFS", snr, r.speechDb, u.speechDb);
        CHECK(std::fabs(u.gapDb - r.gapDb) <= 2.5, "match %.0f dB: between words %.1f vs %.1f dBFS", snr, r.gapDb, u.gapDb);
        // A strong signal levels the same through either AGC (and LEVEL
        // brings both to -15 dBFS): there is only something to match while
        // the noise is close to the speech.
        CHECK(snr > 10 || std::fabs(u.gapDb - raw.gapDb) > 3.0 || std::fabs(u.speechDb - raw.speechDb) > 3.0,
              "match %.0f dB: the unmatched radio already sounded the same (test has no teeth)", snr);
    }
}

// The common passband: a radio filtering 100-2900 Hz and an SDR 50-3500 Hz
// (the UberSDRs measured flat to ~50 Hz) with the same edges asked for
// (100-2800). Each locked in turn: with the band filter neither carries more
// than a trace under 100 Hz or over 3.2 kHz, and the bass at 220-300 Hz stays.
struct Tone { double hiDb, loDb, bassDb; };

Tone toneOf(const std::vector<int16_t> &x, double fs)
{
    // A spectrum (Hann, 1024 points) summed over the last 5 s.
    const int N = 1024;
    std::vector<double> c(size_t(N) * (N / 2 + 1)), sn(c.size()), w(static_cast<size_t>(N)), P(size_t(N / 2 + 1), 0.0);
    for (int i = 0; i < N; ++i) w[size_t(i)] = 0.5 - 0.5 * std::cos(2 * kPi * i / N);
    for (int k = 0; k <= N / 2; ++k)
        for (int i = 0; i < N; ++i) {
            c[size_t(k) * N + size_t(i)] = w[size_t(i)] * std::cos(2 * kPi * k * i / N);
            sn[size_t(k) * N + size_t(i)] = w[size_t(i)] * std::sin(2 * kPi * k * i / N);
        }
    for (size_t a = size_t(fs); a + size_t(N) <= x.size(); a += size_t(N))
        for (int k = 0; k <= N / 2; ++k) {
            double re = 0, im = 0;
            for (int i = 0; i < N; ++i) { re += c[size_t(k) * N + size_t(i)] * x[a + size_t(i)]; im += sn[size_t(k) * N + size_t(i)] * x[a + size_t(i)]; }
            P[size_t(k)] += re * re + im * im;
        }
    double all = 0, hi = 0, lo = 0, bass = 0;
    for (int k = 1; k <= N / 2; ++k) {
        const double f = k * fs / N;
        all += P[size_t(k)];
        if (f > 3200) hi += P[size_t(k)];
        if (f < 100) lo += P[size_t(k)];
        if (f > 220 && f < 300) bass += P[size_t(k)];
    }
    return { 10 * std::log10(hi / all + 1e-12), 10 * std::log10(lo / all + 1e-12), 10 * std::log10(bass / all + 1e-12) };
}

Tone bandRun(int member, bool band, int rate)
{
    std::mt19937 rng(31);
    std::normal_distribution<double> g(0, 1);
    const double fs = rate;
    const size_t n = size_t(fs * 6);
    // Steep filters, as a radio's and an SDR's are: 3 sections a side.
    auto chain = [&](double lo, double hi) {
        std::vector<Biquad> c;
        for (int k = 0; k < 3; ++k) c.push_back(Biquad::make(true, lo, fs));
        for (int k = 0; k < 3; ++k) c.push_back(Biquad::make(false, hi, fs));
        return c;
    };
    std::vector<Biquad> ca = chain(100, 2900), cb = chain(50, 3500);
    std::vector<int16_t> x0(n), x1(n);
    for (size_t i = 0; i < n; ++i) {
        double w0 = g(rng) * 2000, w1 = w0;
        for (Biquad &q : ca) w0 = q.run(w0);
        for (Biquad &q : cb) w1 = q.run(w1);
        x0[i] = int16_t(w0);
        x1[i] = int16_t(w1);
    }
    RxVoter v(rate);
    v.setMembers(2);
    RxVoter::Settings s = v.settings();
    s.band = band;
    v.setSettings(s);
    v.setPassband(100, 2800);
    v.setLock(member);
    const int hop = rate / 100;
    std::vector<int16_t> out(static_cast<size_t>(hop)), heard;
    for (size_t i = 0; i + size_t(hop) <= n; i += size_t(hop)) {
        v.push(0, x0.data() + i, hop);
        v.push(1, x1.data() + i, hop);
        v.pull(out.data(), hop);
        heard.insert(heard.end(), out.begin(), out.end());
    }
    return toneOf(heard, fs);
}

void bandTests(int rate)
{
    const Tone r = bandRun(0, true, rate), u = bandRun(1, true, rate);
    const Tone rr = bandRun(0, false, rate), ur = bandRun(1, false, rate);
    std::printf("band @%d: over 3.2 kHz radio %.1f sdr %.1f dB (unfiltered %.1f / %.1f), under 100 Hz radio %.1f sdr %.1f dB (unfiltered %.1f / %.1f), 220-300 Hz radio %.1f sdr %.1f dB (unfiltered %.1f / %.1f)\n",
                rate, r.hiDb, u.hiDb, rr.hiDb, ur.hiDb, r.loDb, u.loDb, rr.loDb, ur.loDb, r.bassDb, u.bassDb, rr.bassDb, ur.bassDb);
    // The test has teeth: unfiltered, the SDR is brighter and carries more
    // under 100 Hz (its bass makes the treble a smaller share: 4 dB, not 6).
    CHECK(ur.hiDb - rr.hiDb > 4, "band: the test has no teeth (unfiltered SDR only %.1f dB brighter)", ur.hiDb - rr.hiDb);
    CHECK(ur.loDb - rr.loDb > 5, "band: the test has no teeth (unfiltered SDR only %.1f dB more under 100 Hz)", ur.loDb - rr.loDb);
    // What either carries outside the common band is 25 dB under the rest:
    // too little to tell the two apart by.
    CHECK(std::max(u.hiDb, r.hiDb) < -25, "band: over 3.2 kHz the SDR %.1f, the radio %.1f dB", u.hiDb, r.hiDb);
    CHECK(std::max(u.loDb, r.loDb) < -25, "band: under 100 Hz the SDR %.1f, the radio %.1f dB", u.loDb, r.loDb);
    // A voice's bass is kept: 220-300 Hz within 3 dB of the unfiltered SDR.
    CHECK(ur.bassDb - u.bassDb < 3, "band: 220-300 Hz cut by %.1f dB", ur.bassDb - u.bassDb);
}


// R8: a receiver tuned 30 Hz off the radio, and duller (its harmonics over
// 1 kHz 6 dB down): the voter finds the offset and raises its treble.
void specTests(int rate)
{
    std::mt19937 rng(11);
    RxVoter v(rate);
    v.setMembers(2);
    v.setHome(0);
    const double dur = 40.0, fs = rate;
    const size_t total = size_t(dur * fs);
    std::vector<int16_t> a(total), b(total);
    double ph0[40] = {0}, ph1[40] = {0};
    double t0 = 0, f0 = 120;
    size_t sylEnd = 0, gapEnd = 0;
    std::normal_distribution<double> g(0, 1);
    for (size_t i = 0; i < total; ++i) {
        if (i >= gapEnd) {                       // a new syllable, then a gap
            const double syl = uni(rng, 0.15, 0.35), gap = uni(rng, 0.05, 0.25);
            sylEnd = i + size_t(syl * fs);
            gapEnd = sylEnd + size_t(gap * fs);
            f0 = uni(rng, 100, 170);
            t0 = double(i) / fs;
        }
        double sa = 0, sb = 0;
        if (i < sylEnd) {
            const double t = double(i) / fs - t0;
            const double f = f0 * (1.0 + 0.15 * t);          // gliding pitch
            const double env = std::sin(kPi * t / (double(sylEnd) / fs - t0));
            for (int k = 1; k < 40; ++k) {
                const double fa = k * f, fb = k * f + 30.0;
                if (fb > 3000) break;
                const double amp = 1.0 / k;
                ph0[k] += 2 * kPi * fa / fs;
                ph1[k] += 2 * kPi * fb / fs;
                sa += amp * std::sin(ph0[k]);
                sb += amp * (fb > 1000 ? 0.5 : 1.0) * std::sin(ph1[k]);
            }
            sa *= env; sb *= env;
        }
        a[i] = int16_t(std::lround(4000 * sa + 30 * g(rng)));
        b[i] = int16_t(std::lround(4000 * sb + 30 * g(rng)));
    }
    const int tick = rate / 100;
    std::vector<int16_t> out(static_cast<size_t>(tick));
    for (size_t i = 0; i + size_t(tick) <= total; i += size_t(tick)) {
        v.push(0, a.data() + i, tick);
        v.push(1, b.data() + i, tick);
        v.pull(out.data(), tick);
    }
    const RxVoter::Stat st = v.stat(1);
    std::printf("spec @%d: tuning %s %.1f Hz (want 30), tone %.1f dB (want about +6)\n",
                rate, st.tuneKnown ? "found" : "not found", st.tuneHz, st.eqDb);
    CHECK(st.tuneKnown && std::fabs(st.tuneHz - 30.0) < 4.0, "spec: tuning offset %.1f Hz, want 30", st.tuneHz);
    CHECK(st.eqDb > 3.0 && st.eqDb < 7.0, "spec: tone %.1f dB, want about +6", st.eqDb);
}

// A steady tone (a carrier, a heterodyne) is not voice: K3FEF and the
// radio read 40 dB on a 715 Hz whistle (1.0.259). Member 0 has speech at
// about 15 dB, member 1 a 715 Hz tone, then speech with the tone under it.
void toneTests(int rate)
{
    std::mt19937 rng(13);
    RxVoter v(rate);
    v.setMembers(2);
    v.setHome(0);
    const double dur = 40.0, fs = rate;
    const size_t total = size_t(dur * fs);
    std::vector<int16_t> a(total), b(total);
    double ph[40] = {0}, tph = 0;
    double t0 = 0, f0 = 120;
    size_t sylEnd = 0, gapEnd = 0;
    std::normal_distribution<double> g(0, 1);
    for (size_t i = 0; i < total; ++i) {
        if (i >= gapEnd) {
            const double syl = uni(rng, 0.15, 0.35), gap = uni(rng, 0.05, 0.25);
            sylEnd = i + size_t(syl * fs);
            gapEnd = sylEnd + size_t(gap * fs);
            f0 = uni(rng, 100, 170);
            t0 = double(i) / fs;
        }
        double s = 0;
        if (i < sylEnd) {
            const double t = double(i) / fs - t0;
            const double env = std::sin(kPi * t / (double(sylEnd) / fs - t0));
            for (int k = 1; k < 40 && k * f0 <= 3000; ++k) { ph[k] += 2 * kPi * k * f0 * (1.0 + 0.15 * t) / fs; s += std::sin(ph[k]) / k; }
            s *= env;
        }
        tph += 2 * kPi * 715.0 / fs;
        a[i] = int16_t(std::lround(4000 * s + 400 * g(rng)));
        b[i] = int16_t(std::lround((double(i) / fs > 20 ? 2000 * s : 0.0) + 6000 * std::sin(tph) + 400 * g(rng)));
    }
    const int tick = rate / 100;
    std::vector<int16_t> out(static_cast<size_t>(tick));
    int heard1 = 0, ticks = 0;
    float maxSnr1 = -99.f;
    for (size_t i = 0; i + size_t(tick) <= total; i += size_t(tick)) {
        v.push(0, a.data() + i, tick);
        v.push(1, b.data() + i, tick);
        v.pull(out.data(), tick);
        if (double(i) / fs > 5) { ++ticks; heard1 += v.heard() == 1; maxSnr1 = std::max(maxSnr1, v.stat(1).snrDb); }
    }
    std::printf("tone @%d: the whistling member heard %d of %d ticks, its SNR at most %.1f dB\n", rate, heard1, ticks, double(maxSnr1));
    CHECK(heard1 == 0, "tone: the whistling member was heard %d ticks", heard1);
    CHECK(maxSnr1 < 10.f, "tone: the whistling member read %.1f dB", double(maxSnr1));
}

// CW: Morse at 600 Hz on two receivers through a 500 Hz filter, the home at
// 20 dB, the other at 6. The voice measure means nothing on it (it stayed
// on the weaker one): with voting held the home is heard, or the locked
// member; without a home the one heard stays.
int cwHeard(bool hold, bool home, int lock, int member)
{
    const int rate = 24000;
    const double fs = rate;
    std::mt19937 rng(17);
    std::normal_distribution<double> g(0, 1);
    RxVoter v(rate);
    v.setMembers(2);
    v.setPassband(350, 850);
    if (home) v.setHome(0);
    v.setHold(hold);
    v.setLock(lock);
    std::vector<Biquad> f[2];
    for (auto &c : f) for (int k = 0; k < 2; ++k) { c.push_back(Biquad::make(true, 350, fs)); c.push_back(Biquad::make(false, 850, fs)); }
    const int tick = rate / 100;
    std::vector<int16_t> x(static_cast<size_t>(tick)), out(static_cast<size_t>(tick));
    int n = 0, heard = 0;
    const double dit = 0.06, level[2] = { 20, 6 };
    for (int t = 0; t < 100 * 60; ++t) {
        for (int r = 0; r < 2; ++r) {
            for (int i = 0; i < tick; ++i) {
                const double ts = (double(t) * tick + i) / fs;
                // "K" (-.-) over and over, 10 s on, 4 s off.
                const double u = std::fmod(ts, 14.0) < 10.0 ? std::fmod(ts / dit, 16.0) : 15.0;
                const bool key = u < 3 || (u >= 4 && u < 5) || (u >= 6 && u < 9);
                double nz = g(rng);
                for (Biquad &q : f[r]) nz = q.run(nz);
                const double a = std::pow(10.0, level[r] / 20) * 0.2 * 1.414;
                x[size_t(i)] = int16_t(2000 * (nz + (key ? a * std::sin(2 * kPi * 600 * ts) : 0.0)));
            }
            v.push(r, x.data(), tick);
        }
        v.pull(out.data(), tick);
        if (t > 500) { ++n; heard += v.heard() == member; }
    }
    return heard * 100 / n;
}

void holdTests()
{
    const int free = cwHeard(false, true, -1, 0), held = cwHeard(true, true, -1, 0), locked = cwHeard(true, true, 1, 1);
    const int stay = std::max(cwHeard(true, false, -1, 0), cwHeard(true, false, -1, 1));
    std::printf("cw       the 20 dB receiver heard %d%% voting, %d%% held; locked member %d%%; no home, one kept %d%%\n", free, held, locked, stay);
    CHECK(held == 100, "cw: the home heard only %d%% with voting held", held);
    CHECK(locked == 100, "cw: the locked member heard only %d%% with voting held", locked);
    CHECK(stay == 100, "cw: no home, no one member kept (%d%%)", stay);
}

// A member added and one removed while voting: the others keep their audio
// and place, and the vote goes on. silent() is the vote's own silence, not
// the volume at 0 (it had the vote started over every 2 s).
void memberTests()
{
    const int rate = 24000, tick = rate / 100;
    std::mt19937 rng(19);
    std::vector<double> sp(size_t(rate) * 40, 0.0);
    std::vector<uint8_t> on(sp.size(), 0);
    speech(rng, sp, on, size_t(rate), sp.size(), rate);
    std::normal_distribution<double> g(0, 1);
    RxVoter v(rate);
    v.setMembers(2);
    v.setHome(0);
    const double amp[3] = { 2.0, 4.0, 12.0 };           // 0 home, 1 better, 2 joins, best
    std::vector<int> id = { 0, 1 };
    std::vector<int16_t> x(static_cast<size_t>(tick)), out(static_cast<size_t>(tick));
    int silentVol0 = 0, dry = 0, heard2 = 0, late = 0;
    for (size_t i = 0; i + size_t(tick) <= sp.size(); i += size_t(tick)) {
        const double ts = double(i) / rate;
        if (ts >= 12 && id.size() == 2 && id[1] == 1) { const int k = v.addMember(); CHECK(k == 2, "add: member number %d", k); id.push_back(2); }
        if (ts >= 26 && id.size() == 3) {
            const double before = v.stat(2).sample;
            v.removeMember(1);
            id.erase(id.begin() + 1);
            CHECK(v.members() == 2 && std::fabs(v.stat(1).sample - before) < 1.0, "remove: the one after it lost its place");
            CHECK(v.heard() >= 0, "remove: heard %d", v.heard());
        }
        for (size_t k = 0; k < id.size(); ++k) {
            for (int j = 0; j < tick; ++j) x[size_t(j)] = int16_t(std::max(-32767.0, std::min(32767.0, 300 * (amp[id[k]] * sp[i + size_t(j)] + g(rng)))));
            v.push(int(k), x.data(), tick);
        }
        v.setVolume(ts > 30 && ts < 34 ? 0.0 : 1.0);
        v.pull(out.data(), tick);
        if (ts > 30.5 && ts < 34) silentVol0 += v.silent();
        if (ts > 5 && (ts < 30 || ts > 34)) dry += v.silent();
        if (ts > 36) { ++late; heard2 += v.heard() >= 0 && id[size_t(v.heard())] == 2; }
    }
    std::printf("members  silent ticks %d (at volume 0: %d), the best heard at the end %d of %d\n", dry, silentVol0, heard2, late);
    CHECK(silentVol0 == 0, "members: volume 0 read as the vote's own silence (%d ticks)", silentVol0);
    CHECK(dry == 0, "members: %d silent ticks while a member came and went", dry);
    CHECK(heard2 * 10 >= late * 9, "members: the best member heard %d of %d ticks", heard2, late);
}

} // namespace

int main()
{
    // Pitch strength calibration: noise alone stays under the voice threshold.
    {
        std::mt19937 rng(7);
        RxVoter v(24000);
        v.setMembers(1);
        std::vector<double> nz = bandnoise(rng, 24000 * 20, 24000);
        std::vector<int16_t> pcm(nz.size());
        for (size_t i = 0; i < nz.size(); ++i) pcm[i] = int16_t(nz[i] * 1000);
        std::vector<int16_t> out(240);
        int overs = 0;
        bool was = false;
        for (size_t i = 0; i + 240 <= pcm.size(); i += 240) {
            v.push(0, pcm.data() + i, 240);
            v.pull(out.data(), 240);
            if (v.overActive() && !was) ++overs;
            was = v.overActive();
        }
        CHECK(overs <= 1, "noise alone started %d overs", overs);
        std::printf("noise alone: %d overs in 20 s\n", overs);
    }

    if (!gOnly || std::string(gOnly) == "spec") {
        specTests(24000);
        specTests(48000);
    }
    if (!gOnly || std::string(gOnly) == "tone") {
        toneTests(24000);
        toneTests(48000);
    }
    if (!gOnly || std::string(gOnly) == "cw") holdTests();
    if (!gOnly || std::string(gOnly) == "members") memberTests();
    if (!gOnly || std::string(gOnly) == "match") {
        matchTests(24000);
        matchTests(48000);
    }
    if (!gOnly) {
        bandTests(24000);
        bandTests(48000);

    }

    const int rate = 24000;
    Scenario clear{"clear", 0, 25};
    Scenario close{"close", 10, 13};
    Scenario agc{"agc", 0, 25}; agc.agc = true;
    Scenario qrn{"qrn", 0, 25}; qrn.qrn = true;
    Scenario fading{"fading", 0, 25}; fading.doppler = 0.3;

    // Several receivers that hear the net nearly alike, fading: clear ones
    // (all about 20 dB) and middling ones, GOOD ENOUGH on as it is by
    // default, over four nets each. Builds up to 316 changed receiver 6
    // times a minute, half of them straight back.
    for (const bool strong : {true, false}) {
        Scenario cf{strong ? "clearfade" : "midfade", strong ? 17.0 : 7.0, strong ? 23.0 : 13.0};
        cf.doppler = 0.3;
        cf.good = 20;
        int sw = 0, aba = 0, mid = 0;
        double loss = 0, clr = 0;
        for (unsigned seed : {41u, 42u, 43u, 44u}) {
            const Result c = run(cf, seed, 30, 24000);
            sw += c.switches; aba += c.aba; mid += c.midWord; loss += c.meanLoss / 4; clr += c.clearLoss / 4;
        }
        if (gSkip) continue;
        // Before (builds up to 316): 161 and 170 switches, 32 and 44 straight
        // back, 1.40 and 3.98 dB.
        std::printf("%-9s switches %d, straight back within 5 s %d, mean loss %.2f dB (moment by moment, over 16 dB as 16: %.2f)\n", cf.name, sw, aba, loss, clr);
        CHECK(sw <= (strong ? 120 : 145), "%s: %d switches", cf.name, sw);
        CHECK(aba <= (strong ? 14 : 20), "%s: %d changes straight back within 5 s", cf.name, aba);
        CHECK(loss <= (strong ? 1.9 : 1.2), "%s: mean loss %.2f dB", cf.name, loss);
        CHECK(mid == 0, "%s: %d moves mid-word", cf.name, mid);
    }

    // TRIM: receivers alike (10-13 dB); one trimmed up is the one heard, one
    // trimmed down is not, and 0 leaves the vote to itself.
    {
        double on[3] = {0, 0, 0};
        const double trims[3] = {-10, 0, 10};
        for (int k = 0; k < 3; ++k) {
            Scenario ts{"trim", 10, 13}; ts.trim = trims[k];
            const Result o = run(ts, 71, 15, 24000);
            on[k] = 100.0 * o.onTrim / std::max(1, o.heardTicks);
        }
        if (!gSkip) {
            std::printf("trim     heard at -10 / 0 / +10 dB: %.0f / %.0f / %.0f %% of the time\n", on[0], on[1], on[2]);
            CHECK(on[0] <= 2 && on[2] >= 95 && on[1] > on[0] && on[1] < on[2], "trim: heard %.0f / %.0f / %.0f %%", on[0], on[1], on[2]);
        }
    }

    // OTHER: the last member hears a different
    // conversation, louder than the net: it must not be heard for long, nor
    // may a member that hears the net ever be taken for one.
    for (const double f : {0.0, 0.3}) {
        Scenario od{"other", 5, 15}; od.others = 1; od.doppler = f;
        const Result o = run(od, 51, 20, rate);
        if (gSkip) continue;
        std::printf("other    fading %.1f Hz: heard on the other conversation %.0f%% of the time, set aside %d s, the others %d s, mean loss %.2f dB\n", f,
                    100.0 * o.onOthers / std::max(1, o.afterOthers), o.otherTicks[3] / 100, (o.otherTicks[0] + o.otherTicks[1] + o.otherTicks[2]) / 100, o.meanLoss);
        CHECK(o.onOthers * 20 <= o.afterOthers, "other: the member hearing another conversation was heard %d of %d ticks", o.onOthers, o.afterOthers);
        CHECK(o.otherTicks[0] + o.otherTicks[1] + o.otherTicks[2] == 0, "other: a member that hears the net was set aside");
    }
    // A round table where one station is heard by one receiver alone: it is
    // picked for that station, never set aside.
    {
        Scenario tn{"turns", 8, 18}; tn.turns = true;
        const Result o = run(tn, 52, 24, rate);
        if (!gSkip) {
            std::printf("turns    set aside %d ticks, mean loss %.2f dB\n", o.otherTicks[0] + o.otherTicks[1] + o.otherTicks[2] + o.otherTicks[3], o.meanLoss);
            CHECK(o.otherTicks[0] + o.otherTicks[1] + o.otherTicks[2] + o.otherTicks[3] == 0, "turns: a member was set aside in a round table");
            CHECK(o.meanLoss <= 2.0, "turns: mean loss %.2f dB", o.meanLoss);
        }
    }

    Result r = run(clear, 11, 30, rate);
    report("clear", r);
    // LATE: the slowest member here (150 ms behind the next) is not waited
    // for once it goes 30 s unheard; an over whose best it is starts on the
    // runner-up until it is back (a step back and the next gap), so a few
    // overs are not within 1 dB all through - the mean loss says how little.
    CHECK(r.within1 >= 85, "clear: only %.0f%% of overs within 1 dB of the best", r.within1);
    CHECK(r.lateChanges >= 2, "clear: the slowest member was never set aside and brought back (%d)", r.lateChanges);
    CHECK(r.meanLoss <= 0.5, "clear: mean loss %.2f dB", r.meanLoss);
    CHECK(r.shiftedMs == 0, "clear: %d ms of speech heard pitch-shifted", r.shiftedMs);
    CHECK(r.midWord == 0, "clear: %d moves mid-word", r.midWord);
    CHECK(r.resumeFlips == 0, "clear: %d of %d resumed overs switched receiver for under 1 dB", r.resumeFlips, r.resumed);
    CHECK(r.heardDry == 0, "clear: the member heard ran dry %d times", r.heardDry);
    // Lined up on the slowest (0.6 s): the others held back by the difference.
    const double want[] = {500, 300, 150, 0};
    for (int i = 0; i < 4; ++i)
        CHECK(std::fabs(r.delayMs[size_t(i)] - want[i]) <= 80, "clear: member %d held back %.0f ms, want %.0f", i, r.delayMs[size_t(i)], want[i]);

    r = run(close, 12, 30, rate);
    report("close", r);
    // Two receivers within a dB of each other for the whole run. The vote
    // now keeps the one heard unless another is clearly (>= kNewOverDb /
    // kKeepDb) ahead, because a 1 dB SNR gain is inaudible but the change
    // of receiver is not (1.0.259: 56 of 323 picks were within 1 dB, 120
    // switches). So the one heard sits a fraction of a dB behind the best
    // at times - within1 drops - but the ear hears a steadier signal: what
    // matters is that the mean loss stays tiny and the switches are few.
    // (A new over changes receiver for 2 dB, no longer for 1: within 2 dB.)
    CHECK(r.within2 >= 80, "close: only %.0f%% within 2 dB", r.within2);
    CHECK(r.meanLoss <= 0.8, "close: mean loss %.2f dB", r.meanLoss);
    CHECK(r.switches <= 5, "close: %d switches (the preference should keep them few)", r.switches);
    CHECK(r.midWord == 0, "close: %d moves mid-word", r.midWord);
    CHECK(r.resumeFlips * 8 <= r.resumed, "close: %d of %d resumed overs switched receiver for under 1 dB", r.resumeFlips, r.resumed);

    r = run(agc, 13, 30, rate);
    report("agc", r);
    CHECK(r.within1 >= 85, "agc: only %.0f%% within 1 dB", r.within1);
    CHECK(r.meanLoss <= 1.0, "agc: mean loss %.2f dB", r.meanLoss);

    r = run(qrn, 14, 30, rate);
    report("qrn", r);
    CHECK(r.within1 >= 75, "qrn: only %.0f%% within 1 dB", r.within1);   // LATE, see clear
    CHECK(r.meanLoss <= 1.0, "qrn: mean loss %.2f dB", r.meanLoss);

    r = run(fading, 15, 30, rate);
    report("fading", r);
    CHECK(r.meanLoss <= 2.5, "fading: mean loss %.2f dB", r.meanLoss);
    CHECK(r.midWord == 0, "fading: %d moves mid-word", r.midWord);

    // One stream pauses 0.6 s and bursts back in: everyone else must not be
    // held back by its stall for the minute after (1.0.242: the radio held
    // 500-1000 ms after such hiccups, 200 ms otherwise).
    Scenario hic{"hiccup", 0, 25}; hic.hiccup = 70;
    r = run(hic, 18, 30, rate);
    report("hiccup", r);
    std::printf("hiccup   the radio held %.0f ms before, at most %.0f ms 10-18 s after\n", r.holdBefore, r.holdAfter);
    CHECK(r.holdBefore > 0 && r.holdAfter > 0, "hiccup: no hold measured");
    CHECK(r.holdAfter - r.holdBefore < 150, "hiccup: the radio held %.0f ms after one stream's 0.6 s pause, %.0f before", r.holdAfter, r.holdBefore);

    // The caller's clock stalls 0.7 s (the web thread busy) and that time
    // is dropped: S is that far behind; it must not stay so for a minute.
    Scenario cst{"clock", 0, 25}; cst.clockStall = 70;
    r = run(cst, 19, 30, rate);
    report("clock", r);
    std::printf("clock    the radio held %.0f ms before, at most %.0f ms 10-18 s after\n", r.holdBefore, r.holdAfter);
    CHECK(r.holdBefore > 0 && r.holdAfter > 0, "clock: no hold measured");
    CHECK(r.holdAfter - r.holdBefore < 150, "clock: the radio held %.0f ms 10 s after a 0.7 s stall, %.0f before", r.holdAfter, r.holdBefore);
    CHECK(r.midWord == 0, "clock: %d moves mid-word", r.midWord);

    // A stream that stalls and catches up is lined up again.
    Scenario stall{"stall", 0, 25}; stall.stall = true;
    r = run(stall, 17, 30, rate);
    report("stall", r);
    CHECK(r.within1 >= 85, "stall: only %.0f%% within 1 dB", r.within1);
    for (int i = 0; i < 4; ++i)
        CHECK(std::fabs(r.delayMs[size_t(i)] - want[i]) <= 80, "stall: member %d held back %.0f ms, want %.0f", i, r.delayMs[size_t(i)], want[i]);
    CHECK(r.heardDry <= 40, "stall: the member heard ran dry %d times", r.heardDry);

    // The best receiver stalls 0.7 s every 12 s and bursts back in (K1VL,
    // a KiwiSDR, 1.0.245: started over 30 times in 20 min). Nobody waits
    // for it (waiting held every receiver 600 ms back, 1.0.255): it loses
    // the vote at once when it runs dry and is taken back at the next gap
    // once it has its audio again. It neither starts over nor holds the
    // others back; about half the overs have a stall in them, heard on the
    // next best for a second or two.
    // Every remote receiver stops 0.8 s at once every 12 s (a cause they
    // share - the station's path, a relay; the radio is on the LAN): K1RA and K3FEF stopped for
    // 1 s within 160 ms, 1.0.259, and both were taken for repeat stallers.
    // Shared gaps are not stalls: nobody is flagged.
    // Every receiver, the radio too, stops for 1 s at once (the station's
    // network, the PC): the vote must play again as soon as audio is back
    // (1.0.267: 10 s of digital silence while the clock slewed back).
    {
        Scenario as{"allstall", 0, 20}; as.allStall = 1.0;
        const Result ra = run(as, 29, 30, rate);
        if (!gSkip) {
            std::printf("allstall longest silence %.0f ms, heard dry %d\n", ra.maxZeroMs, ra.heardDry);
            CHECK(ra.maxZeroMs < 1600, "allstall: %.0f ms of digital silence", ra.maxZeroMs);
        }
    }
    // The best receiver drops out for seconds, starts over and is picked at
    // once, before it is lined up: the others - nothing wrong with them -
    // must not be read dry for it (1.0.319: called stalling, all but one,
    // for a minute, then silence; here 79 s of it, seed 32).
    struct Trickle { double len; unsigned seed; int who; };
    for (const Trickle &t : {Trickle{3.2, 32, 2}, Trickle{4.0, 31, 2}, Trickle{4.0, 32, 1}}) {
        Scenario tr{"trickle", 0, 20}; tr.trickle = t.len; tr.trickleX = 1.3; tr.trickleR = tr.bestByR = t.who; tr.bestBy = 6;
        const Result rt = run(tr, t.seed, 20, rate);
        if (gSkip) continue;
        std::printf("trickle  %.1f s on member %d: the others read dry %d ticks, longest silence %.0f ms\n", t.len, t.who, rt.steadyDry, rt.maxZeroMs);
        CHECK(rt.steadyDry <= 400, "trickle: the other members read dry or called stalling for %d ticks", rt.steadyDry);
        CHECK(rt.maxZeroMs < 500, "trickle: %.0f ms of digital silence", rt.maxZeroMs);
    }
    Scenario link{"link", 0, 20}; link.sharedStall = 0.8;
    r = run(link, 23, 30, rate);
    if (!gSkip) {
        std::printf("link     shared gaps %llu, ticks flagged stalling %d, heard dry %d\n", (unsigned long long)r.sharedGaps, r.stallFlagged, r.heardDry);
        CHECK(r.sharedGaps >= 6, "link: only %llu shared gaps seen", (unsigned long long)r.sharedGaps);
        CHECK(r.stallFlagged == 0, "link: members flagged stalling for %d ticks", r.stallFlagged);
    }

    Scenario kiwi{"kiwi", 0, 20}; kiwi.repeatStall = 0.7; kiwi.bestBy = 6;
    r = run(kiwi, 21, 40, rate);
    report("kiwi", r);
    std::printf("kiwi     member 3 started over %d times after 60 s\n", r.restarts1);
    CHECK(r.restarts1 <= 1, "kiwi: the stalling member started over %d times after 60 s", r.restarts1);
    CHECK(r.heardDry <= 60, "kiwi: the member heard ran dry %d times", r.heardDry);
    for (size_t i = 0; i + 1 < r.delayMs.size(); ++i)
        CHECK(r.delayMs[i] <= 560, "kiwi: member %zu held back %.0f ms (waiting for the staller)", i, r.delayMs[i]);
    CHECK(r.meanLoss <= 2.5, "kiwi: mean loss %.2f dB", r.meanLoss);
    CHECK(r.within1 >= 40, "kiwi: only %.0f%% within 1 dB", r.within1);

    // The radio loses 230 ms of audio (a Flex's slice made again on a band
    // change, 1.0.252) and goes on arriving on time: its samples now carry
    // a moment 230 ms later than before. It must be lined up again - a
    // re-measure that looked only 200 ms either way never found it, and the
    // radio stayed 230 ms out (a switch to or from it doubled or dropped
    // that much) with every receiver held back for it.
    Scenario lose{"lose", 0, 25}; lose.lose = 60;
    r = run(lose, 22, 30, rate);
    report("lose", r);
    std::printf("lose     members read over 100 ms apart %.1f%% of the time from 20 s after the loss\n", r.misalignPct);
    CHECK(r.misalignPct <= 2.0, "lose: members read over 100 ms apart %.1f%% of the time after the radio lost 230 ms", r.misalignPct);
    CHECK(r.within1 >= 85, "lose: only %.0f%% within 1 dB", r.within1);
    CHECK(r.heardDry <= 60, "lose: the member heard ran dry %d times", r.heardDry);
    // The radio's link drops for 2 s (its UDP audio is lost, not late) and
    // comes back on time: the radio must be started over and lined up again.
    // 1.0.339 read it dry for 2 min ("no audio"), then held every other
    // receiver 2 s behind it until VOTE was turned off and on.
    {
        Scenario l2{"lose2", 0, 25}; l2.lose = 60; l2.loseS = 2.0;
        const Result r2 = run(l2, 22, 30, rate);
        if (!gSkip) {
            std::printf("lose2    members read over 100 ms apart %.1f%% of the time from 20 s after the loss, the radio held %.0f ms then\n", r2.misalignPct, r2.holdAfter);
            CHECK(r2.misalignPct <= 2.0, "lose2: members read over 100 ms apart %.1f%% of the time after the radio lost 2 s", r2.misalignPct);
            CHECK(r2.dry0Pct <= 5.0, "lose2: the radio was read dry %.0f%% of the time from 10 s after the loss", r2.dry0Pct);
        }
    }

    // My own over: while I transmit the SDRs hear me on the air and the
    // radio carries my voice 0.98 s earlier (its monitor). Nobody's receive
    // audio moved, so no member may be lined up on that (1.0.335: the radio
    // put 979 ms off right after an over, every receiver held a second
    // longer for 70 s; another time 368 ms for as long as the vote ran).
    Scenario tx{"tx", 0, 25}; tx.tx = 60;
    r = run(tx, 22, 30, rate);
    report("tx", r);
    std::printf("tx       members read over 100 ms apart %.1f%% of the time after my over\n", r.misalignPct);
    CHECK(r.misalignPct <= 2.0, "tx: members read over 100 ms apart %.1f%% of the time after a 6 s over of my own", r.misalignPct);

    // GOOD ENOUGH: the radio (member 0) is kept whenever it hears the
    // station well, even with an SDR better still; under that, the vote.
    Scenario good{"good", 0, 30}; good.good = 20;
    r = run(good, 18, 40, rate);
    report("good", r);
    std::printf("good     radio good in %d overs, kept on it in %d; weak in %d, a clear one or the best within 1 dB in %d\n",
                r.homeGood, r.homeKept, r.homeWeak, r.weakWithin1);
    CHECK(r.homeGood >= 5 && r.homeKept * 10 >= r.homeGood * 8, "good: kept on the radio in %d of %d overs it heard well", r.homeKept, r.homeGood);
    CHECK(r.homeWeak >= 5 && r.weakWithin1 * 100 >= r.homeWeak * 85, "good: a clear one or the best within 1 dB in %d of %d overs the radio heard weakly", r.weakWithin1, r.homeWeak);

    // The SDRs' clocks run 300 ppm slow against the PC's (an UberSDR's Opus
    // stream at its own rate): the voter keeps them lined up without
    // shifting the pitch of the speech heard.
    Scenario drift{"drift", 0, 25}; drift.driftPpm = 300;
    r = run(drift, 19, 40, rate);
    report("drift", r);
    CHECK(r.within1 >= 85, "drift: only %.0f%% within 1 dB", r.within1);
    CHECK(r.shiftedMs == 0, "drift: %d ms of speech heard pitch-shifted", r.shiftedMs);

    // 48 kHz (an Icom over LAN) works the same.
    r = run(clear, 16, 20, 48000);
    report("48k", r);
    CHECK(r.within2 >= 90, "48 kHz: only %.0f%% within 2 dB", r.within2);

    // Peaks over the ceiling (loud FT8, a peak every 30 ms) must not click:
    // energy the limiter puts above the audio's own band. Cutting at the peak
    // itself put 1 ms in 100 at -43 dBFS (1.0.319, crackling).
    for (int rt : {24000, 48000}) {
        PeakLimiter lim(rt);
        const double tones[] = {520, 830, 1140, 1490, 1870, 2230, 2610};
        double worst = 0, peak = 0;
        std::vector<double> y;
        for (int i = 0; i < rt * 4; ++i) {
            double v = 0;
            for (double f : tones) v += std::sin(2 * M_PI * f * i / rt + f);
            y.push_back(lim.process(v * 32767.0 * 0.4));
            peak = std::max(peak, std::fabs(y.back()));
        }
        // 4 cascaded two-pole high-passes at 6 kHz.
        const double w0 = 2 * M_PI * 6000.0 / rt, al = std::sin(w0) / 1.4142, cw = std::cos(w0);
        for (int s = 0; s < 4; ++s) {
            double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
            for (double &v : y) {
                const double o = ((1 + cw) / 2 * (v + x2) - (1 + cw) * x1 + 2 * cw * y1 - (1 - al) * y2) / (1 + al);
                x2 = x1; x1 = v; y2 = y1; y1 = o; v = o;
            }
        }
        for (size_t i = size_t(rt); i < y.size(); ++i) worst = std::max(worst, std::fabs(y[i]));
        const double db = 20 * std::log10(worst / 32767.0 + 1e-9);
        std::printf("limiter  %d Hz: peak %.2f dBFS, worst click %.0f dBFS\n", rt, 20 * std::log10(peak / 32767.0), db);
        CHECK(peak <= 32767.0 * 0.8913, "limiter: peak %.0f over the ceiling", peak);
        CHECK(db < -65, "limiter: clicks at %.0f dBFS", db);
        PeakLimiter quiet(rt);
        double off = 0;
        for (int i = 0; i < rt; ++i) {
            const double o = quiet.process(10000.0 * std::sin(0.1 * i));
            if (i >= quiet.delay()) off = std::max(off, std::fabs(o - 10000.0 * std::sin(0.1 * (i - quiet.delay()))));
        }
        CHECK(off < 0.01, "limiter: quiet audio changed by %.3f", off);
    }

    if (fails) { std::printf("%d check(s) failed\n", fails); return 1; }
    std::printf("all passed\n");
    return 0;
}
