// Receiver voting - see include/rxvoter.h.
#include "rxvoter.h"

#include <cstdio>

#include <algorithm>
#include <cmath>

namespace {
constexpr int kFrameHz = 50;          // 20 ms frames
constexpr int kActWin = 8;            // a voice = 3 voiced frames in the last 8
constexpr int kActNeed = 3;
constexpr int kGapFrames = 8;         // a gap between words: 160 ms without voice
constexpr int kPeriod = 100;          // depth bookkeeping and alignment every 2 s
constexpr int kAlignBlocks = 500;     // 10 s of envelope compared
constexpr int kSearchFar = 100;       // first measurement: up to +-2 s
constexpr int kSearchNear = 10;       // re-measuring: +-200 ms
constexpr double kBigJumpS = 0.3;     // a re-measure moving a member further than this ...
constexpr int kBigJumpAgree = 6;      // ... needs this many in a row (12 s) with no break in either stream
constexpr double kBreakS = 30.0;      // a break (a start over, 100 ms without audio) explains a big jump this long
constexpr int kHpBlocks = 12;         // envelope high-pass: less the +-240 ms mean
constexpr double kPi = 3.14159265358979323846;
// SNRs here are true dB of the voiced frames (snrFromHarm's mapping).
// Weak signals: under kWeakDb the estimate wobbles by a
// couple of dB from one second to the next, and two receivers about equal
// took turns looking 2 dB ahead (1.0.242: 12 moves in 5 min, K1RA -> radio
// -> K3FEF in 16 s at 2-5 dB). A move there needs kWeakMarginDb over one
// window and over two.
constexpr float kWeakDb = 10.f;
constexpr float kWeakMarginDb = 4.5f;
// LATE: a member arriving over kLateMs after all the others, not heard for
// kLateIdleS, is not waited for (VE6WZ: ~90 ms behind, heard 4 s in 6 min).
// 100 ms: at 60 a receiver running 61 ms late sat on the line and was set
// aside and waited for again 19 times in 49 min, each a step of the clock
// (VA3XA, 1.0.329).
constexpr double kLateMs = 100.0;
constexpr int kLateIdleS = 30;
// ... and once waited for again, not set aside again for this long: a
// member whose lateness jitters (K1VL, 116-232 ms) went in and out three
// times in 23 s, each a step of everyone's clock.
constexpr int kReparkS = 120;
// After a member is waited for again (unparked), its MATCH gain and LEVEL
// trim need a moment to bring its hiss to the others' before it is heard,
// or a switch to it steps the noise (11 dB on an AGC receiver just
// unparked, 1.0.259). It rejoins the clock at once; it is only held off
// being *played* for this long, or until its trim settles.
constexpr int kSettleFrames = 40;     // 0.8 s
// A change of receiver is heard, a dB or two more SNR is not (two sessions,
// builds 313 / 316: 516 changes in 87 min, 188 for under 2 dB, half of them
// straight back to the receiver just left). A new over changes receiver for
// kNewOverDb more SNR, kNewOverWeakDb when the best is weak (under kWeakDb).
constexpr float kNewOverDb = 2.0f;
constexpr float kNewOverWeakDb = 3.0f;
// GOOD ENOUGH once heard: kept until this much under the figure.
constexpr float kGoodHystDb = 4.0f;
// Back to a receiver left less than kReturnS ago: only when it is
// kReturnDb better, over 1 s and over 2: the one heard has faded.
constexpr int kReturnS = 5;
constexpr float kReturnDb = 6.0f;
// STALLS: a member whose stream stopped and burst back in twice within
// this long is waited for by its worst stall (K1VL, a KiwiSDR, 1.0.245:
// 0.5-1 s every ~12 s, started over 30 times in 20 min, each a drop);
// forgotten after this long without one. Not over kStallMaxS: that is
// not waited for.
constexpr int kStallForgetS = 120;
constexpr double kStallMaxS = 1.5;
// R8: spectra of 128 ms of analysis audio (8 kHz), zero-padded to 2048
// (3.9 Hz a bin); tuning looked for within +-kTuneLag bins.
constexpr int kSpecN = 1024, kSpecF = 2048, kTuneLag = 26;
// OTHER (judgeOthers): envelopes over 10 s match this well = the same
// conversation, this badly = not; a verdict stands this long without news.
// (tests/rxvoter_test.cpp: the same scores 0.45-0.97, static and AGC
// included, another one 0.19-0.37.)
constexpr float kAgreeSame = 0.55f, kAgreeOther = 0.40f;
constexpr float kOtherSnrDb = 4.0f;       // only a member with a voice of its own is judged
constexpr int kOtherHoldS = 30;
constexpr float kStallPenaltyDb = 1.5f;   // a repeat staller ranks this much lower
constexpr double kToneNccf = 0.9;         // pitchStrength: a correlation this negative is a steady tone, not voice
}

RxVoter::RxVoter(int rate)
    : rate_(rate > 0 ? rate : 48000)
{
    dec_ = std::max(1, int(std::lround(rate_ / 8000.0)));
    ar_ = double(rate_) / dec_;
    hop_ = rate_ / kFrameHz;
    lim_ = PeakLimiter(rate_);
    aWin_ = int(ar_ * 0.032);
    lagMin_ = int(ar_ / 220.0);
    lagMax_ = int(ar_ / 90.0) + 1;
    cap_ = rate_ * 6;
    hist_ = 8 * kFrameHz;
    histB_ = 16 * kFrameHz;
    fineN_ = std::max(1, rate_ / 1000);
    histF_ = 16 * 1000;
    margin_ = 0.06 * rate_;
}

void RxVoter::setMembers(int n)
{
    m_.clear();
    tmp_.clear();
    for (int i = 0; i < n; ++i) addMember();
    S_ = sCorr_ = 0.0;
    heard_ = -1;
    lock_ = -1;
    over_ = pending_ = false;
    xfFrom_ = -1;
    xfLeft_ = 0;
    pick_ = Pick();
}

void RxVoter::setLock(int member)
{
    lock_ = (member >= 0 && member < members()) ? member : -1;
}

int RxVoter::keep() const
{
    if (lock_ >= 0 || !hold_) return lock_;
    return home_ >= 0 && home_ < members() ? home_ : heard_;
}

int RxVoter::addMember()
{
    Member m;
    m.ring.assign(size_t(cap_), 0);
    m.blk.assign(size_t(histB_), 0.f);
    m.fin.assign(size_t(histF_), 0.f);
    m.h.assign(size_t(hist_), 0.f);
    m.v.assign(size_t(hist_), 0);
    m.win.reserve(size_t(aWin_ + hop_));
    m.dly.assign(size_t(hop_), 0);
    m.lim = PeakLimiter(rate_);
    m.agree.assign(m_.size() + 1, -1.f);
    for (Member &o : m_) o.agree.push_back(-1.f);
    m_.push_back(std::move(m));
    tmp_.push_back(std::vector<int16_t>(size_t(hop_)));
    return members() - 1;
}

void RxVoter::removeMember(int member)
{
    if (member < 0 || member >= members()) return;
    if (member == heard_) {                              // the best of the others takes over at once
        std::vector<float> est;
        for (int i = 0; i < members(); ++i) est.push_back(live(i) ? ranked(i, kFrameHz) : -99.f);
        int b = -1;
        for (int i = 0; i < members(); ++i)
            if (i != member && live(i) && (b < 0 || est[size_t(i)] > est[size_t(b)])) b = i;
        if (b >= 0) moveTo(b, false, est);
    }
    m_.erase(m_.begin() + member);
    for (Member &o : m_) o.agree.erase(o.agree.begin() + member);
    tmp_.erase(tmp_.begin() + member);
    // The others keep their place in the line-up; everything that names a
    // member by number moves down one.
    for (int *i : {&heard_, &lock_, &home_, &xfFrom_, &heardEstOf_, &pick_.member, &pick_.next}) {
        if (*i == member) *i = -1;
        else if (*i > member) --*i;
    }
    if (xfFrom_ < 0) xfLeft_ = 0;
    homeEstAt_ = heardEstAt_ = ~uint64_t(0);
}

void RxVoter::setNeedsMatch(int member, bool on)
{
    if (member < 0 || member >= members()) return;
    Member &m = m_[size_t(member)];
    m.needsMatch = on;
    m.g = m.gStep = 1.0;
    m.gTo = 0.0;
    m.n2 = -1.0;
}

void RxVoter::setPassband(double loHz, double hiHz)
{
    // The audio band: SSB's edges either side of the carrier, AM's from 0.
    double lo, hi;
    if ((loHz < 0) != (hiHz < 0)) { lo = 0.0; hi = std::max(std::fabs(loHz), std::fabs(hiHz)); }
    else { lo = std::min(std::fabs(loHz), std::fabs(hiHz)); hi = std::max(std::fabs(loHz), std::fabs(hiHz)); }
    // Too narrow to find the noise in (CW): no MATCH.
    if (hi - lo < 1000.0) lo = hi = 0.0;
    if (lo == passLo_ && hi == passHi_) return;
    passLo_ = lo;
    passHi_ = hi;
    dftDirty_ = true;
    bandDirty_ = true;
}

// ---- The common passband ----
// The radio and the SDRs do not filter alike (a FLEX-6400 cut at 2.9 kHz,
// the UberSDRs passed 3.5 kHz with the same edges asked for): every member
// goes through the same Butterworth high-pass (4th order) and low-pass (8th:
// the radios' own filters are close to brick walls) at the edges given, so a
// switch keeps the tone. Off under 1 kHz wide (CW) and
// with Settings::band false.
void RxVoter::buildBand()
{
    bandDirty_ = false;
    bandOn_ = false;
    for (auto &q : bq_) { q[0] = 1.0; q[1] = q[2] = q[3] = q[4] = 0.0; }
    if (passHi_ - passLo_ < 1000.0) return;
    static const double kQ[2] = { 0.54119610, 1.30656296 };
    static const double kQ8[4] = { 0.50979558, 0.60134489, 0.89997622, 2.56291545 };
    auto design = [&](double *c, double f, double Q, bool hp) {
        const double w = 2.0 * kPi * f / rate_, cw = std::cos(w), al = std::sin(w) / (2.0 * Q);
        const double a0 = 1.0 + al;
        const double b1 = hp ? -(1.0 + cw) : (1.0 - cw);
        const double b0 = hp ? (1.0 + cw) / 2.0 : (1.0 - cw) / 2.0;
        c[0] = b0 / a0; c[1] = b1 / a0; c[2] = b0 / a0;
        c[3] = -2.0 * cw / a0; c[4] = (1.0 - al) / a0;
    };
    // The low edge no lower than 200 Hz: the UberSDRs pass audio flat to
    // about 50 Hz with the radio's edges (K3FEF / N2EPE measured, -2 dB at
    // 200-250 Hz), so 200 keeps a voice's bass and still drops hum and rumble.
    const double lo = std::max(passLo_, 200.0);
    for (int i = 0; i < 2; ++i) design(bq_[i], lo, kQ[i], true);
    if (passHi_ < 0.45 * rate_) for (int i = 0; i < 4; ++i) design(bq_[2 + i], passHi_, kQ8[i], false);
    bandOn_ = true;
}

void RxVoter::bandApply(Member &m, int16_t *x, int n)
{
    if (!set_.band) return;
    if (bandDirty_) buildBand();
    if (!bandOn_) return;
    for (int i = 0; i < n; ++i) {
        double v = x[i];
        for (int s = 0; s < 6; ++s) {
            const double *c = bq_[s];
            double *z = m.bz[s];
            const double y = c[0] * v + z[0];
            z[0] = c[1] * v - c[3] * y + z[1];
            z[1] = c[2] * v - c[4] * y;
            v = y;
        }
        x[i] = int16_t(std::max(-32767.0, std::min(32767.0, std::round(v))));
    }
}

// ---- MATCH: ka9q-radio's linear-demod AGC (see rxvoter.h) ----

namespace {
constexpr double kSqrt2 = 1.41421356237309505;
constexpr double kHeadroom = 32767.0 * 0.17782794;   // -15 dBFS
constexpr double kThreshold = 0.17782794;           // noise 15 dB under the headroom
constexpr double kRecoveryPerFrame = 1.0471285;     // 20 dB/s over a 20 ms frame
constexpr double kRecoveryHeard = 1.0069317;        // 3 dB/s
constexpr double kLevelDb = -15.0;                  // LEVEL: every member's speech, dBFS
constexpr double kMaxGain = 1000.0;                 // +60 dB
constexpr double kN0Quantile = 0.10, kN0Times = 1.5, kN0Alpha = 0.1;
}

void RxVoter::buildDft()
{
    dftDirty_ = false;
    dftN_ = aWin_;
    const int N = dftN_;
    int k0 = int(std::ceil((passLo_ + 50.0) * N / ar_));
    int k1 = int(std::floor((passHi_ - 50.0) * N / ar_));
    k0 = std::max(1, k0);
    k1 = std::min(N / 2 - 1, k1);
    dftBins_ = std::max(0, k1 - k0 + 1);
    dftCos_.assign(size_t(dftBins_) * size_t(N), 0.f);
    dftSin_.assign(size_t(dftBins_) * size_t(N), 0.f);
    dftE_.assign(size_t(dftBins_), 0.f);
    double w2 = 0.0;
    std::vector<double> w(static_cast<size_t>(N));
    for (int n = 0; n < N; ++n) {
        w[size_t(n)] = 0.5 - 0.5 * std::cos(2.0 * kPi * n / N);   // Hann
        w2 += w[size_t(n)] * w[size_t(n)];
    }
    for (int b = 0; b < dftBins_; ++b)
        for (int n = 0; n < N; ++n) {
            const double ph = 2.0 * kPi * double(k0 + b) * n / N;
            dftCos_[size_t(b) * size_t(N) + size_t(n)] = float(w[size_t(n)] * std::cos(ph));
            dftSin_[size_t(b) * size_t(N) + size_t(n)] = float(w[size_t(n)] * std::sin(ph));
        }
    dftK_ = w2 > 0.0 ? 2.0 / (N * w2) : 0.0;
}

void RxVoter::matchFrame(Member &m)
{
    const double peak = std::sqrt(m.peak2);
    m.peak2 = 0.0;
    m.gStep = 1.0;
    m.gTo = 0.0;
    if (!set_.match || !m.needsMatch) { m.g = 1.0; return; }
    if (dftDirty_) buildDft();
    if (dftBins_ < 8) { m.g = 1.0; return; }
    if (int(m.win.size()) < dftN_ || m.shortRead) return;
    // While I transmit a receiver hears me, not the band: nothing is learned
    // from it (the radio came back 14 dB off after an over, 1.0.335). A loud
    // signal is still cut.
    if (paused_) {
        if (peak * m.g > kSqrt2 * kHeadroom) {
            m.gTo = kSqrt2 * kHeadroom / peak;
            m.gStep = std::pow(m.gTo / m.g, 200.0 / rate_);
        }
        return;
    }

    // Bin energies over the passband (n0.c works on the channel's bins).
    const int N = dftN_;
    const float *x = m.win.data() + (m.win.size() - size_t(N));
    double tot = 0.0;
    for (int b = 0; b < dftBins_; ++b) {
        const float *c = dftCos_.data() + size_t(b) * size_t(N);
        const float *sn = dftSin_.data() + size_t(b) * size_t(N);
        double re = 0.0, im = 0.0;
        for (int n = 0; n < N; ++n) { re += double(c[n]) * x[n]; im += double(sn[n]) * x[n]; }
        dftE_[size_t(b)] = float(re * re + im * im);
        tot += dftE_[size_t(b)];
    }
    // n0.c: the mean of the bins under T x the q quantile, corrected for
    // the exponential distribution's tail cut off.
    std::vector<float> sorted(dftE_);
    const size_t qi = size_t(kN0Quantile * (sorted.size() - 1));
    std::nth_element(sorted.begin(), sorted.begin() + long(qi), sorted.end());
    const double lim = kN0Times * sorted[qi];
    double sum = 0.0;
    int cnt = 0;
    for (float e : dftE_) if (e < lim) { sum += e; ++cnt; }
    static const double kCorr = [] {
        const double z = kN0Times * -std::log(1.0 - kN0Quantile);
        return 1.0 / (1.0 - (z * std::exp(-z)) / (1.0 - std::exp(-z)));
    }();
    const double n0 = cnt ? sum / cnt * kCorr : 0.0;
    const double pn = dftK_ * n0 * dftBins_;
    const double pt = dftK_ * tot;
    const bool first = m.n2 < 0.0;
    // A jump of more than 3 dB in one frame is a syllable leaking into the
    // lowest bins (a fricative, harmonics close together), not the noise:
    // it moves the estimate a tenth as fast. A radio's AGC raising the hiss
    // between words climbs less than that per frame and is followed in full.
    const double a = (!first && pn > 2.0 * m.n2) ? kN0Alpha * 0.1 : kN0Alpha;
    m.n2 = first ? pn : m.n2 + a * (pn - m.n2);

    // linear.c
    if (peak * m.g > kSqrt2 * kHeadroom) {
        // A sudden loud signal: cut within 5 ms (in one step it clicked).
        m.gTo = kSqrt2 * kHeadroom / peak;
        m.gStep = std::pow(m.gTo / m.g, 200.0 / rate_);
        return;
    }
    const double ampl = std::sqrt(std::max(pt, 1e-6));
    const double bn = std::sqrt(std::max(m.n2, 1e-6));
    double ng = std::min(kHeadroom / ampl, kThreshold * kHeadroom / bn);
    ng = std::min(ng, kMaxGain);
    if (first) { m.g = ng; return; }
    // The gain climbs back 20 dB/s in pauses; on the member heard during an
    // over 3 dB/s, so the hiss does not swell between its words (R2).
    const bool heardOver = over_ && heard_ >= 0 && &m == &m_[size_t(heard_)];
    ng = std::min(ng, m.g * (heardOver ? kRecoveryHeard : kRecoveryPerFrame));
    if (ng > 0.0) m.gStep = std::pow(ng / m.g, 1.0 / hop_);
}

// LEVEL (see rxvoter.h): measure every member, trim the matched ones.
void RxVoter::levelApply(Member &m, int16_t *x, int n)
{
    for (int i = 0; i < n; ++i) m.outAcc += double(x[i]) * x[i];
    // Raised, a member's peaks could clip here, before the output limiter
    // sees them: its own limiter at -1 dBFS. It runs untrimmed too, since it
    // delays: every member must stay as late as the others.
    const double t = set_.match ? std::pow(10.0, m.trimDb / 20.0) : 1.0;
    for (int i = 0; i < n; ++i) x[i] = int16_t(std::lround(m.lim.process(x[i] * t)));
}

void RxVoter::levelFrame(Member &m, bool ok)
{
    // The output of this frame is the input frame before it (one frame late):
    // hPrev is its pitch strength.
    const double e = m.outAcc / hop_;
    m.outAcc = 0.0;
    if (ok && m.hPrev > 0.9f && e > 0.0) {
        const double db = 10.0 * std::log10(e / (32767.0 * 32767.0));
        m.lvlDb = m.lvlN == 0 ? db : m.lvlDb + (db - m.lvlDb) / 250.0;   // ~5 s of such frames
        if (m.lvlN < 1000000) ++m.lvlN;
    }
    if (!set_.match) { m.trimDb = 0.0; return; }
    // Every member's speech is brought to one fixed level (kLevelDb), as a
    // comparator's inputs are all set to one level: the vote plays at it
    // whichever receiver is heard. A member trims only once it has had
    // strong voiced frames of its own (a matched one: where its AGC puts
    // speech, the headroom, until then).
    if (m.lvlN < 50 && !m.needsMatch) return;
    const double own = m.lvlN >= 50 ? m.lvlDb : kLevelDb;
    const double want = std::max(-12.0, std::min(12.0, kLevelDb - own));
    // On the member heard during an over a quarter as fast (R2): a level
    // that moves under a voice is heard; frozen, the first member heard
    // never got there in a long over.
    // (Full speed until it first gets there: a member's first strong frames.)
    const bool heardOver = over_ && heard_ >= 0 && &m == &m_[size_t(heard_)];
    if (m.lvlN >= 50 && std::fabs(want - m.trimDb) < 1.0) m.trimSettled = true;
    const double step = (heardOver && m.trimSettled ? 0.25 : 1.0) / kFrameHz;
    m.trimDb += std::max(-step, std::min(step, want - m.trimDb));
}

void RxVoter::matchApply(Member &m, int16_t *x, int n, int at)
{
    const bool on = set_.match && m.needsMatch;
    const int slice = std::max(1, rate_ / 500);      // 2 ms
    for (int i = 0; i < n; ++i) {
        const int16_t raw = x[i];
        int16_t &d = m.dly[size_t(at + i)];
        const double v = d;                           // the frame before
        d = raw;
        if (!on) { x[i] = int16_t(v); continue; }
        m.sliceAcc += double(raw) * raw;              // peaks of the frame to come
        if (++m.sliceCnt == slice) {
            m.peak2 = std::max(m.peak2, m.sliceAcc / slice);
            m.sliceAcc = 0.0;
            m.sliceCnt = 0;
        }
        double y = v * m.g;
        m.g *= m.gStep;
        if (m.gTo > 0.0 && m.g <= m.gTo) { m.g = m.gTo; m.gStep = 1.0; m.gTo = 0.0; }
        if (y > 32767.0 || y < -32767.0) {           // never clip (a backstop: the peak rule comes first)
            m.g = 32767.0 / std::fabs(v);
            m.gStep = 1.0;
            m.gTo = 0.0;
            y = y > 0 ? 32767.0 : -32767.0;
        }
        x[i] = int16_t(std::lround(y));
    }
}

void RxVoter::restart(Member &m)
{
    // Read from its newest audio less the margin; where that sits against
    // the others is measured again.
    if (m.started) {
        ++m.restarts;
        // A stream that bursts back after a gap re-joins here (not through
        // unpark): its hiss must be re-matched before it is switched to,
        // or the noise steps (an AGC receiver restarted 11 dB, 1.0.259).
        m.unparkAt = frame_;
        m.trimSettled = false;
    }
    m.started = m.recv >= uint64_t(margin_);
    m.aligned = false;
    m.jumpSeen = false;
    m.breakAt = frame_;
    m.bigFrom = -1e18;
    m.D = double(m.recv) - margin_ - S_;
    m.pos = S_ + m.D;
    m.parked = m.wanted = false;
    m.heardAt = frame_;
    m.vminCur = 1e18;
    m.minCur = m.minPrev = 1e18;
    m.sumDepth = 0.0;
    m.nDepth = 0;
}

void RxVoter::reset(int member)
{
    if (member < 0 || member >= members()) return;
    Member &m = m_[size_t(member)];
    m.recv = 0;
    m.blkAcc = 0.0;
    m.blkCnt = 0;
    std::fill(m.blk.begin(), m.blk.end(), 0.f);
    std::fill(m.fin.begin(), m.fin.end(), 0.f);
    m.finAcc = 0.0;
    m.finCnt = 0;
    m.win.clear();
    std::fill(m.agree.begin(), m.agree.end(), -1.f);
    for (Member &o : m_) o.agree[size_t(member)] = -1.f;
    m.otherTill = 0;
    m.started = m.aligned = false;
    m.minCur = m.minPrev = 1e18;
}

void RxVoter::push(int member, const int16_t *pcm, int n)
{
    if (member < 0 || member >= members() || n <= 0) return;
    Member &m = m_[size_t(member)];
    for (int i = 0; i < n; ++i) {
        const uint64_t k = m.recv + uint64_t(i);
        m.ring[size_t(k % uint64_t(cap_))] = pcm[i];
        // Level of each 20 ms block of samples as received.
        m.blkAcc += double(pcm[i]) * pcm[i];
        if (++m.blkCnt == hop_) {
            const uint64_t b = k / uint64_t(hop_);
            m.blk[size_t(b % uint64_t(histB_))] = float(10.0 * std::log10(m.blkAcc / hop_ + 1.0));
            m.blkAcc = 0.0;
            m.blkCnt = 0;
        }
        m.finAcc += double(pcm[i]) * pcm[i];
        if (++m.finCnt == fineN_) {
            const uint64_t b = k / uint64_t(fineN_);
            m.fin[size_t(b % uint64_t(histF_))] = float(10.0 * std::log10(m.finAcc / fineN_ + 1.0));
            m.finAcc = 0.0;
            m.finCnt = 0;
        }
    }
    m.recv += uint64_t(n);
    // Nothing arrived for over 250 ms, then this: a stall, whether or not
    // it ran dry (one held back for enough no longer does, and would be
    // forgotten).
    if (m.started && m.aligned && !m.parked && frame_ - m.lastPushFrame > uint64_t(kFrameHz / 4))
        noteGap(m, m.lastPushFrame, double(frame_ - m.lastPushFrame) * hop_);
    if (frame_ - m.lastPushFrame > uint64_t(kFrameHz / 10)) m.breakAt = frame_;
    m.lastPushFrame = frame_;
    m.arrMax[0] = std::max(m.arrMax[0], double(m.recv) - double(frame_) * hop_);
    if (!m.started) {
        if (m.recv >= uint64_t(margin_)) restart(m);
        return;
    }
    // Far behind (more than the ring holds) or far ahead (it stalled and
    // the reader ran on): start it over.
    // A lined-up member that stalled is read on, dry, at S + D, and is in
    // step again as soon as its audio catches up: started over only after
    // a stall of over 3 s.
    const double depth = double(m.recv) - m.pos;
    const double tooFar = m.aligned ? -3.0 * rate_ : -0.5 * rate_;
    if (depth < -0.5 * rate_ && m.aligned && m.stallAt != frame_
        && (m.gapCounted || frame_ - m.gapTo > uint64_t(3 * kFrameHz)) && arrivedLate(m)) noteStall(m, -depth + margin_);
    if (depth > cap_ - 2.0 * hop_ || depth < tooFar) { restart(m); return; }
    // Read dry by 0.3 s or more, its audio arriving all the while, and no
    // nearer after 1.5 s: that audio is not late, it was lost (a radio's UDP
    // stream after its link dropped 2 s, 1.0.339 - read dry for 2 min, then
    // every other receiver held 2 s behind it). A stream that bursts back
    // makes the gap up at once. Started over and lined up again.
    if (m.aligned && depth < -0.3 * rate_) {
        if (m.lostChkAt == 0) { m.lostChkAt = frame_; m.lostDepth = depth; }
        else if (frame_ - m.lostChkAt >= uint64_t(3 * kFrameHz / 2)) {
            if (depth < m.lostDepth + 0.1 * rate_) {
                m.lostChkAt = 0;
                m.lostMs = float(-depth * 1000.0 / rate_);
                ++m.lostN;
                restart(m);
                return;
            }
            m.lostChkAt = frame_;
            m.lostDepth = depth;
        }
    } else m.lostChkAt = 0;
}

// Has member m's audio fallen 0.3 s or more behind its own usual pace (the
// most it was ahead of the frames in the last 8 s)? One read dry only
// because S ran ahead has not: called a stall, it was no longer waited for,
// so S never came back, and every receiver but one was read dry until the
// vote fell silent (1.0.319: the radio on the LAN "kept stalling").
bool RxVoter::arrivedLate(const Member &m) const
{
    double best = -1e18;
    for (double a : m.arrMax) best = std::max(best, a);
    return best > -1e17 && double(m.recv) - double(frame_) * hop_ < best - 0.3 * rate_;
}

// A gap in one member's arrival: its own stall, unless another member
// had one at the same time (still in it, or its last gap overlaps this
// one by the time either bursts back) - then the cause is one they share
// (the station's internet path, a relay both go through), not either
// receiver: K1RA and K3FEF stopped for 1 s within 160 ms while the radio
// on the LAN ran on, 1.0.259. Neither counts it; one already counted is
// taken back.
void RxVoter::noteGap(Member &m, uint64_t from, double size)
{
    const uint64_t slack = kFrameHz / 10;        // 100 ms either side
    bool shared = false;
    for (auto &o : m_) {
        if (&o == &m || !o.started) continue;
        const bool inGap = frame_ - o.lastPushFrame > uint64_t(kFrameHz / 4);
        const bool overlaps = o.gapTo != 0 && o.gapFrom <= frame_ + slack && from <= o.gapTo + slack;
        if (!inGap && !overlaps) continue;
        shared = true;
        if (overlaps && o.gapCounted) {
            o.gapCounted = false;
            if (o.stallN > 0) --o.stallN;
            if (o.stallN == 0) o.stallSz = 0.0;
        }
    }
    m.gapFrom = from;
    m.gapTo = frame_;
    m.gapCounted = !shared;
    if (shared) { ++sharedStalls_; return; }
    noteStall(m, size);
}

void RxVoter::noteStall(Member &m, double size)
{
    if (frame_ - m.stallAt > uint64_t(kStallForgetS * kFrameHz)) { m.stallN = 0; m.stallSz = 0.0; }
    ++m.stallN;
    m.stallAt = frame_;
    m.stallSz = std::min(std::max(m.stallSz, 1.15 * size), kStallMaxS * rate_);
}

void RxVoter::read(int idx, double sEnd, int16_t *out, int n)
{
    Member &m = m_[size_t(idx)];
    m.shortRead = false;
    if (!m.started) {
        std::fill(out, out + n, int16_t(0));
        return;
    }
    // Follow S + D: a little faster or slower when behind or ahead. A member
    // not heard, by up to 25 %. The member heard by 0.3 % at most (5 cents,
    // under what is heard; a clock's drift is a hundredth of that): read up
    // to 10 % fast or slow whenever its voice detector heard no voice, weak
    // speech on K3FEF came out pitch-shifted. Over 10 ms out, the rest is
    // made up in one splice, crossfaded over 10 ms, in a pause (lowFrames:
    // the level within 3 dB of the noise floor for 160 ms, and no voice).
    double dev = 0.25;
    // LATE: a member not waited for follows S + Dp, its own margin.
    double tgt = sEnd + m.D;
    m.vminCur = std::min(m.vminCur, double(m.recv) - tgt);
    if (m.parked) tgt = std::min(sEnd + m.Dp, double(m.recv) - hop_);
    const double want = tgt - n;             // where this block should start
    if (idx == heard_) {
        dev = 0.003;
        if (std::fabs(want - m.pos) > 0.01 * rate_ && m.spliceLeft == 0
            && m.lowFrames >= kGapFrames && !m.act) {
            // After S jumped ahead (period()): skip only what is quiet in
            // the audio ahead (within 3 dB of the noise floor, block by
            // block), so that catch-up of hundreds of ms never cuts into
            // the next word; the rest waits for the next pause. (Not for a
            // stream that burst back after a stall: it is re-lined while
            // it catches up, and held back it ran dry.)
            double to = want;
            if (quietCatch_ && want - m.pos > 0.05 * rate_ && m.floorE > 0.0) {
                const uint64_t cap = uint64_t(cap_);
                double q = m.pos;
                while (q + hop_ <= want && q + hop_ + 1.0 < double(m.recv)) {
                    double e = 0.0;
                    const uint64_t i0 = uint64_t(q);
                    for (int k = 0; k < hop_; ++k) {
                        const double v = m.ring[size_t((i0 + uint64_t(k)) % cap)];
                        e += v * v;
                    }
                    if (e / hop_ >= 2.0 * m.floorE) break;
                    q += hop_;
                }
                to = q;
            }
            if (std::fabs(to - m.pos) > 0.01 * rate_) {
                m.splicePos = m.pos;
                m.spliceLen = m.spliceLeft = std::max(1, rate_ / 100);
                m.pos = to;
                ++m.splices;
            }
            if (std::fabs(want - to) <= 0.01 * rate_) quietCatch_ = false;
        }
    } else {
        m.spliceLeft = 0;
    }
    double rho = (tgt - m.pos) / n;
    rho = std::max(1.0 - dev, std::min(1.0 + dev, rho));
    const uint64_t cap = uint64_t(cap_);
    auto at = [&](double p, bool &dry) -> double {
        if (p < 0.0 || p + 1.0 >= double(m.recv)) { dry = true; return 0.0; }
        const uint64_t i0 = uint64_t(p);
        const double f = p - double(i0);
        return m.ring[size_t(i0 % cap)] * (1.0 - f) + m.ring[size_t((i0 + 1) % cap)] * f;
    };
    for (int i = 0; i < n; ++i) {
        // Not there (yet): silence, the position runs on so the member stays
        // lined up; the depth control makes room.
        bool dry = false;
        double s = at(m.pos, dry);
        if (m.spliceLeft > 0) {
            bool oldDry = false;
            const double w = 1.0 - double(m.spliceLeft) / m.spliceLen;
            s = w * s + (1.0 - w) * at(m.splicePos, oldDry);
            m.splicePos += rho;
            --m.spliceLeft;
        }
        if (dry) m.shortRead = true;
        out[i] = int16_t(std::lround(std::max(-32768.0, std::min(32767.0, s))));
        m.eAcc += s * s;
        m.pos += rho;
    }
    const double depth = double(m.recv) - m.pos;
    m.minCur = std::min(m.minCur, depth);
    m.sumDepth += depth;
    ++m.nDepth;
}

void RxVoter::feedAnalysis(Member &m, const int16_t *x, int n)
{
    for (int i = 0; i < n; ++i) {
        m.decAcc += x[i];
        if (++m.decCnt == dec_) {
            m.pend.push_back(float(m.decAcc / dec_));
            m.decAcc = 0.0;
            m.decCnt = 0;
        }
    }
}

float RxVoter::pitchStrength(const std::vector<float> &x) const
{
    const int N = int(x.size());
    if (N < lagMax_ * 2) return 0.f;
    double mean = 0.0;
    for (float s : x) mean += s;
    mean /= N;
    std::vector<double> y(static_cast<size_t>(N)), P(static_cast<size_t>(N + 1), 0.0);
    for (int i = 0; i < N; ++i) {
        y[size_t(i)] = x[size_t(i)] - mean;
        P[size_t(i + 1)] = P[size_t(i)] + y[size_t(i)] * y[size_t(i)];
    }
    double best = 0.0, worst = 0.0;
    for (int t = lagMin_; t <= lagMax_ && t < N; ++t) {
        double num = 0.0;
        for (int i = 0; i + t < N; ++i) num += y[size_t(i)] * y[size_t(i + t)];
        const double e0 = P[size_t(N - t)], e1 = P[size_t(N)] - P[size_t(t)];
        if (e0 <= 0.0 || e1 <= 0.0) continue;
        const double r = num / std::sqrt(e0 * e1);
        best = std::max(best, r);
        worst = std::min(worst, r);
    }
    // A steady tone (a carrier, a heterodyne) is perfectly periodic too, and
    // read as flawless speech: K3FEF and the radio scored 40 dB on a 715 Hz
    // whistle (1.0.259). A sinusoid's correlation swings to -1 between its
    // peaks; voice, many harmonics, never comes near. Not voice.
    if (worst < -kToneNccf) return 0.f;
    return float(best);
}

float RxVoter::snrFromHarm(float h)
{
    // Pitch strength as a ratio reads compressed - about 0.8 x the true SNR
    // up to 12 dB, then saturating at 12-13 by 20 dB (speech is not quite
    // periodic) - so a receiver 6 dB better read 1.5 dB better and a 2 dB
    // margin was out of reach. Mapped back onto the true SNR of the voiced
    // frames, measured in tests/rxvoter_test.cpp (CAL=1, the clear, fading
    // and AGC scenarios: medians), monotone, so the order is unchanged.
    static const float kRaw[] = { -3.f, 0.f, 1.f, 2.5f, 5.f, 7.6f, 9.4f, 10.8f, 11.5f, 12.f, 12.7f, 13.5f };
    static const float kTrue[] = { -4.f, 0.f, 2.f, 4.f, 8.f, 10.f, 12.f, 14.5f, 17.f, 20.f, 24.f, 30.f };
    constexpr int n = int(sizeof(kRaw) / sizeof(kRaw[0]));
    const float c = std::min(0.995f, std::max(0.01f, h));
    const float raw = 10.f * std::log10(c / (1.f - c));
    if (raw <= kRaw[0]) return kTrue[0] + (raw - kRaw[0]);
    for (int i = 1; i < n; ++i)
        if (raw <= kRaw[i])
            return kTrue[i - 1] + (raw - kRaw[i - 1]) * (kTrue[i] - kTrue[i - 1]) / (kRaw[i] - kRaw[i - 1]);
    return std::min(40.f, kTrue[n - 1] + (raw - kRaw[n - 1]) * 6.f);
}

// What the vote ranks by: the SNR, but GOOD ENOUGH puts the home member (the
// radio) first whenever its own is at least goodDb - or 4 dB under that
// once it is heard, so a reading around the threshold does not swing the
// vote to and fro. The home's SNR for that is taken over the whole over so
// far (homeEst_), steadier than the one-second window a move compares.
float RxVoter::homeEst() const
{
    if (homeEstAt_ != frame_) {
        homeEstAt_ = frame_;
        homeEst_ = (home_ >= 0 && home_ < members() && live(home_)) ? ranked(home_, homeWin_) : -99.f;
    }
    return homeEst_;
}

// GOOD ENOUGH for whichever receiver is heard: one that is already clear is
// kept, within an over and across overs, until it fades kGoodHystDb under
// the figure - on its last second and on its last 2 s (or the over so
// far), so neither a word it lost nor a fade it is back from counts. The home
// member, itself good enough, is taken at the next over's pick.
bool RxVoter::heardClear() const
{
    if (set_.goodDb <= 0.0 || keep() >= 0 || heard_ < 0 || !pickable(heard_) || other(heard_)) return false;
    if (heardEstAt_ != frame_ || heardEstOf_ != heard_) {
        heardEstAt_ = frame_;
        heardEstOf_ = heard_;
        heardEst_ = std::max(ranked(heard_, std::min(homeWin_, 2 * kFrameHz)), ranked(heard_, kFrameHz));
    }
    return heardEst_ >= float(set_.goodDb) - kGoodHystDb;
}

bool RxVoter::mayReturn(int b, const std::vector<float> &sc, const std::vector<float> &est) const
{
    const Member &m = m_[size_t(b)];
    if (other(heard_)) return true;
    if (m.leftAt == 0 || frame_ - m.leftAt >= uint64_t(kReturnS * kFrameHz)) return true;
    if (heard_ < 0 || (sc[size_t(b)] >= 999.f && !heardClear())) return true;   // the home, good enough
    return est[size_t(b)] >= est[size_t(heard_)] + kReturnDb && ranked(b, 2 * kFrameHz) >= ranked(heard_, 2 * kFrameHz) + kReturnDb;
}

std::vector<float> RxVoter::scores(const std::vector<float> &est) const
{
    std::vector<float> sc(est);
    // A member that keeps stalling ranks kStallPenaltyDb lower: picked only
    // when it is clearly the best, it is seldom the one that drops out.
    for (int i = 0; i < members(); ++i)
        if (stalling(i) && sc[size_t(i)] > -98.f) sc[size_t(i)] -= kStallPenaltyDb;
    if (heardClear()) sc[size_t(heard_)] = 500.f;
    const double good = set_.goodDb - (heard_ == home_ ? kGoodHystDb : 0.0);
    if (set_.goodDb > 0.0 && keep() < 0 && home_ >= 0 && home_ < members() && live(home_)
        && homeEst() >= float(good))
        sc[size_t(home_)] = 1000.f;
    // OTHER: behind every member that hears this conversation.
    for (int i = 0; i < members(); ++i)
        if (other(i)) sc[size_t(i)] = -99.f;
    return sc;
}

float RxVoter::snrOver(int member, int frames) const
{
    const Member &m = m_[size_t(member)];
    const int n = int(std::min<uint64_t>(uint64_t(std::min(frames, hist_)), frame_));
    if (n <= 0) return -99.f;
    std::vector<float> h;
    h.reserve(size_t(n));
    for (int k = 1; k <= n; ++k) h.push_back(m.h[size_t((frame_ - uint64_t(k)) % uint64_t(hist_))]);
    std::sort(h.begin(), h.end());
    const int top = std::max(3, n * 2 / 5);
    double s = 0.0;
    int c = 0;
    for (int k = int(h.size()) - 1; k >= 0 && c < top; --k, ++c) s += h[size_t(k)];
    return c ? snrFromHarm(float(s / c)) : -99.f;
}

float RxVoter::ranked(int member, int frames) const
{
    const float s = snrOver(member, frames);
    return s > -98.f ? s + m_[size_t(member)].bias : s;
}

int RxVoter::voicedIn(int member, int frames) const
{
    const Member &m = m_[size_t(member)];
    int c = 0;
    for (int k = 1; k <= frames && uint64_t(k) <= frame_; ++k)
        c += m.v[size_t((frame_ - uint64_t(k)) % uint64_t(hist_))];
    return c;
}

bool RxVoter::quietFor(int member, int frames) const
{
    return voicedIn(member, frames) == 0;
}

bool RxVoter::feeding(int i) const
{
    // Audio arriving (it may still be running dry while S makes room).
    if (i < 0 || i >= members()) return false;
    const Member &m = m_[size_t(i)];
    // (A repeat staller is not waited for: it loses the vote while it is
    // dry, as a late frame does on a comparator - see period().)
    return m.started && frame_ - m.lastPushFrame <= 25;
}

bool RxVoter::stalling(int i) const
{
    const Member &m = m_[size_t(i)];
    return m.stallN >= 2 && frame_ - m.stallAt <= uint64_t(kStallForgetS * kFrameHz);
}

bool RxVoter::live(int i) const
{
    if (i < 0 || i >= members()) return false;
    const Member &m = m_[size_t(i)];
    return feeding(i) && m.underrunFrames < 15;
}

bool RxVoter::pickable(int i) const
{
    return live(i) && !m_[size_t(i)].parked;
}

bool RxVoter::other(int i) const
{
    return i >= 0 && i < members() && i != home_ && i != lock_ && frame_ < m_[size_t(i)].otherTill;
}

void RxVoter::newFrequency()
{
    tunedAt_ = frame_;
    for (Member &m : m_) {
        std::fill(m.agree.begin(), m.agree.end(), -1.f);
        m.otherTill = 0;
    }
}

float RxVoter::envelopeMatch(int a, int b) const
{
    // The best match of the two received level envelopes (less their
    // +-240 ms mean) over 10 s, at any lag within +-2 s of arrival: it does
    // not need the two lined up, which two conversations never are.
    // -1 = not enough audio, or nothing moving in it.
    const Member &A = m_[size_t(a)], &B = m_[size_t(b)];
    const int64_t H = kHpBlocks, Rs = kSearchFar, W = kAlignBlocks;
    const int64_t aDone = int64_t(A.recv / uint64_t(hop_)), bDone = int64_t(B.recv / uint64_t(hop_));
    const int64_t aAt = aDone - Rs - H - W, bAt = bDone - 2 * Rs - H - W;   // b searched over W + 2 Rs
    if (aAt - H < std::max<int64_t>(0, aDone - histB_ + 1) || bAt - H < std::max<int64_t>(0, bDone - histB_ + 1)) return -1.f;
    auto hp = [&](const Member &x, int64_t from, int64_t count) {
        std::vector<float> out(static_cast<size_t>(count));
        double run = 0.0;
        for (int64_t k = -H; k <= H; ++k) run += x.blk[size_t((from + k) % histB_)];
        for (int64_t k = 0; k < count; ++k) {
            if (k) run += x.blk[size_t((from + k + H) % histB_)] - x.blk[size_t((from + k - H - 1) % histB_)];
            out[size_t(k)] = float(x.blk[size_t((from + k) % histB_)] - run / double(2 * H + 1));
        }
        return out;
    };
    const std::vector<float> x = hp(A, aAt, W), y = hp(B, bAt, W + 2 * Rs);
    float sx = 0.f;
    for (float v : x) sx += v * v;
    if (sx < W * 4.f) return -1.f;
    float best = 0.f;
    for (int64_t L = 0; L <= 2 * Rs; ++L) {
        float sxy = 0.f, sy = 0.f;
        const float *q = y.data() + L;
        for (int64_t k = 0; k < W; ++k) { sxy += x[size_t(k)] * q[k]; sy += q[k] * q[k]; }
        if (sy > 0.f) best = std::max(best, sxy / std::sqrt(sx * sy));
    }
    return best;
}

void RxVoter::judgeOthers()
{
    const int n = members();
    // Not on audio from before a retune, nor on my own transmission.
    const uint64_t span = uint64_t(kAlignBlocks + 2 * kSearchFar + 2 * kHpBlocks);
    if (n < 3 || (tunedAt_ && frame_ - tunedAt_ < span) || (pausedSeen_ && frame_ - pausedAt_ < span)) return;
    std::vector<uint8_t> speaks(size_t(n), 0);
    for (int i = 0; i < n; ++i)
        speaks[size_t(i)] = live(i) && voicedIn(i, hist_) >= 2 * kFrameHz && snrOver(i, hist_) >= kOtherSnrDb;
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j) {
            if (!speaks[size_t(i)] || !speaks[size_t(j)]) continue;
            const float c = envelopeMatch(i, j);
            if (c < 0.f) continue;
            float &a = m_[size_t(i)].agree[size_t(j)];
            a = a < 0.f ? c : 0.5f * (a + c);
            m_[size_t(j)].agree[size_t(i)] = a;
        }
    const auto same = [&](int i, int j) {
        return i == j || (speaks[size_t(i)] && speaks[size_t(j)] && m_[size_t(i)].agree[size_t(j)] >= kAgreeSame);
    };
    std::vector<int> size(size_t(n), 0);
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) size[size_t(i)] += same(i, j);
    for (int i = 0; i < n; ++i) {
        if (!speaks[size_t(i)]) continue;
        bool alone = false, with = false;
        for (int a = 0; a < n; ++a) {
            // The group around a: two or more, larger than this member's
            // own, or the home's.
            if (a == i || size[size_t(a)] < 2) continue;
            const bool homes = home_ >= 0 && home_ < n && same(a, home_);
            if (!homes && size[size_t(a)] <= size[size_t(i)]) continue;
            bool none = true;
            for (int j = 0; j < n && none; ++j)
                if (same(a, j)) none = j != i && m_[size_t(i)].agree[size_t(j)] >= 0.f && m_[size_t(i)].agree[size_t(j)] < kAgreeOther;
            alone = alone || none;
        }
        for (int j = 0; j < n; ++j) with = with || (j != i && !other(j) && m_[size_t(i)].agree[size_t(j)] >= 0.5f * (kAgreeSame + kAgreeOther) && speaks[size_t(j)]);
        Member &m = m_[size_t(i)];
        if (alone) m.otherTill = frame_ + uint64_t(kOtherHoldS * kFrameHz);
        else if (with) m.otherTill = 0;
    }
}

bool RxVoter::levelReady(int i) const
{
    const Member &m = m_[size_t(i)];
    // Never held back once it is the one heard, nor when LEVEL is off.
    if (i == heard_ || !set_.match) return true;
    // A member that re-joined (unpark or a burst-back restart) is held off
    // being switched to until its MATCH gain and LEVEL trim have re-settled
    // its hiss. trimSettled is no use here: the trim value is unchanged
    // across a park, so it flips true again at once while the noise is
    // still stale. A plain hold since it rejoined.
    if (m.unparkAt != 0 && frame_ - m.unparkAt < uint64_t(kSettleFrames)) return false;
    return true;
}

bool RxVoter::clearlyBetter(int b, int than, const std::vector<float> &sc, const std::vector<float> &sc2,
                            const std::vector<float> &est) const
{
    // marginDb (on a weak signal kWeakMarginDb) over the last window and over
    // twice as long; never from a member heard that is already clear.
    if (than < 0 || than >= members()) return true;
    if (than == heard_ && heardClear()) return false;
    const float need = est[size_t(b)] >= kWeakDb ? float(set_.marginDb) : std::max(float(set_.marginDb), kWeakMarginDb);
    return sc[size_t(b)] >= sc[size_t(than)] + need && sc2[size_t(b)] >= sc2[size_t(than)] + need;
}

void RxVoter::unpark(int i)
{
    // Waited for again: S steps back by how late it is, at once (a 10 %
    // slew in pauses took seconds); the one heard makes it up in one splice
    // in its next pause (read()), the others follow at up to 25 %.
    Member &m = m_[size_t(i)];
    if (!m.parked) return;
    m.parked = false;
    m.unparkAt = frame_;
    m.trimSettled = false;        // its hiss must be re-matched before it is heard (levelReady)
    if (m.lateBy > 0.0) S_ -= m.lateBy;
    sCorr_ = 0.0;
    bigBack_ = false;
    for (Member &o : m_) o.minCur = o.minPrev = 1e18;   // measured against the old S
    ++m.lateChanges;
}

double RxVoter::joinJump(int member) const
{
    // How far a move to member now would skip or repeat (samples): the one
    // heard is off S + D by a step of S it has not made up yet, and the new
    // one cannot be read closer than the margin to its newest audio.
    if (heard_ < 0 || member == heard_) return 0.0;
    const Member &o = m_[size_t(heard_)];
    const Member &n = m_[size_t(member)];
    if (!o.started || !n.started || o.spliceLeft != 0) return 0.0;
    const double off = o.pos - (S_ + o.D);
    const double room = double(n.recv) - margin_ - (S_ + (n.parked ? n.Dp : n.D));
    return off > room ? off - room : 0.0;
}

void RxVoter::moveTo(int member, bool withinOver, const std::vector<float> &est)
{
    if (member < 0) return;
    float joinMs = 0.f;
    if (member != heard_) {
        if (heard_ >= 0) {
            // Pick up exactly where the one heard is: it may not be at
            // S + D yet (it makes up a step of S - a member waited for
            // again or not - only in its next pause), and a switch to
            // S + D then played that stretch twice or not at all
            // (1.0.245: 100-230 ms doubled or dropped on K1VL's switches).
            // S follows the listener; the others follow S.
            Member &o = m_[size_t(heard_)];
            Member &n = m_[size_t(member)];
            if (o.started && n.started && o.spliceLeft == 0) {
                double off = o.pos - (S_ + o.D);
                // (Never closer than the margin to what the new one has
                // received: S steps back when it is still making up a step
                // of its own - read at S + D at once it ran dry, 1.0.258
                // tests.)
                const double room = double(n.recv) - margin_ - (S_ + (n.parked ? n.Dp : n.D));
                if (off > room) off = room;
                if (std::fabs(off) > 0.01 * rate_) {
                    joinMs = float(off * 1000.0 / rate_);
                    S_ += off;
                    sCorr_ = 0.0;
                    for (Member &q : m_) q.minCur = q.minPrev = 1e18;
                }
                n.pos = S_ + (n.parked ? n.Dp : n.D);
                n.spliceLeft = 0;
            }
            // A switch in a pause glides from one hiss to the other over
            // 250 ms, equal power (R7: a noise floor that steps is heard
            // even between words); cut to 10 ms when a voice starts. In a
            // word, or off a member that ran dry: 10 ms.
            const Member &h = m_[size_t(heard_)];
            const bool pause = !h.act && !m_[size_t(member)].act && !h.shortRead;
            xfFrom_ = heard_;
            xfPow_ = pause;
            xfLen_ = xfLeft_ = std::max(1, pause ? rate_ / 4 : rate_ / 100);
        }
        // (One left because its audio stopped may be gone back to at once.)
        if (heard_ >= 0) m_[size_t(heard_)].leftAt = m_[size_t(heard_)].shortRead ? 0 : frame_;
        heard_ = member;
        if (withinOver) ++moves_;
    }
    Pick p;
    p.member = member;
    p.moved = withinOver;
    p.frame = frame_;
    p.joinMs = joinMs;
    if (int(est.size()) == members()) {
        p.snrDb = est[size_t(member)] - m_[size_t(member)].bias;
        float second = -1e9f;
        for (int i = 0; i < members(); ++i)
            if (i != member && est[size_t(i)] > second) { second = est[size_t(i)]; p.next = i; }
        if (p.next >= 0) p.nextDb = second - m_[size_t(p.next)].bias;
        p.good = member == home_ && scores(est)[size_t(member)] >= 999.f;
        if (p.good) p.goodDb = homeEst();
    }
    pick_ = p;
}

void RxVoter::align(int idx, int ref)
{
    // Which of member idx's received samples carries the same moment as a
    // given one of ref's: the block lag at which their received level
    // envelopes match best. That offset stays put however the two are read.
    // The envelopes are high-passed (less their +-250 ms mean): an over can
    // be strong on one receiver and weak on the other, and the next one the
    // other way round, which would drown the syllables in a plain match.
    Member &m = m_[size_t(idx)];
    const Member &R = m_[size_t(ref)];
    const int64_t H = kHpBlocks;
    const int64_t refDone = int64_t(R.recv / uint64_t(hop_));
    const int64_t iDone = int64_t(m.recv / uint64_t(hop_));
    const double guess = m.aligned ? m.D - R.D : double(m.recv) - double(R.recv);
    const int64_t Lg = int64_t(std::lround(guess / hop_));
    // Re-measures look as far as the first one: a stream that lost audio
    // (a Flex's slice made again on a band change dropped 230 ms) moves by
    // more than the near window, and a near search then never finds it -
    // or finds a syllable off. The near peak is kept unless one further out
    // is clearly the better match (below).
    const int64_t Rs = kSearchFar;
    const int64_t end = std::min(refDone - H, iDone - Lg - Rs - H);
    const int64_t start = end - kAlignBlocks;
    if (start - H < std::max<int64_t>(0, refDone - histB_ + 1)
        || start + Lg - Rs - H < std::max<int64_t>(0, iDone - histB_ + 1))
        return;
    auto hp = [&](const Member &x, int64_t from, int64_t count) {
        std::vector<double> raw(static_cast<size_t>(count + 2 * H)), out(static_cast<size_t>(count));
        for (int64_t k = 0; k < count + 2 * H; ++k) raw[size_t(k)] = x.blk[size_t((from - H + k) % histB_)];
        double run = 0.0;
        for (int64_t k = 0; k < 2 * H + 1; ++k) run += raw[size_t(k)];
        for (int64_t k = 0; k < count; ++k) {
            if (k) run += raw[size_t(k + 2 * H)] - raw[size_t(k - 1)];
            out[size_t(k)] = raw[size_t(k + H)] - run / double(2 * H + 1);
        }
        return out;
    };
    const std::vector<double> x = hp(R, start, kAlignBlocks);
    const std::vector<double> y = hp(m, start + Lg - Rs, kAlignBlocks + 2 * Rs);
    double sx = 0.0;
    for (double a : x) sx += a * a;
    if (sx < kAlignBlocks * 4.0) return;          // under 2 dB of movement: nothing to go by
    std::vector<double> c(static_cast<size_t>(2 * Rs + 1), 0.0);
    for (int64_t L = 0; L <= 2 * Rs; ++L) {
        double sxy = 0.0, sy = 0.0;
        for (int k = 0; k < kAlignBlocks; ++k) {
            const double b = y[size_t(L + k)];
            sxy += x[size_t(k)] * b;
            sy += b * b;
        }
        c[size_t(L)] = sy > 0 ? sxy / std::sqrt(sx * sy) : 0.0;
    }
    int bi = int(std::max_element(c.begin(), c.end()) - c.begin());
    if (m.aligned) {
        // Where it is now, give or take kSearchNear: taken unless a peak
        // further out stands clearly above it and above every other peak.
        int ni = int(Rs - kSearchNear);
        for (int k = int(Rs - kSearchNear); k <= int(Rs + kSearchNear); ++k)
            if (c[size_t(k)] > c[size_t(ni)]) ni = k;
        bool far = std::abs(bi - int(Rs)) > kSearchNear && c[size_t(bi)] - c[size_t(ni)] >= 0.1;
        // Where it was before its last big jump: the better match there is
        // enough to go back (a wrong jump is otherwise as hard to leave as
        // it should have been to take).
        bool back = false;
        if (m.bigFrom > -1e17) {
            const int oi = int(std::lround((m.bigFrom - guess) / hop_)) + int(Rs);
            int pk = -1;
            for (int k = std::max(1, oi - 2); k <= std::min(int(c.size()) - 2, oi + 2); ++k)
                if (pk < 0 || c[size_t(k)] > c[size_t(pk)]) pk = k;
            if (pk > 0 && std::abs(pk - int(Rs)) > kSearchNear && c[size_t(pk)] > c[size_t(ni)]) {
                back = true;
                bi = pk;
            }
        }
        if (far && !back) {
            double second = -1.0;
            for (int k = 1; k + 1 < int(c.size()); ++k)
                if (std::abs(k - bi) > 3 && c[size_t(k)] >= c[size_t(k - 1)] && c[size_t(k)] >= c[size_t(k + 1)])
                    second = std::max(second, c[size_t(k)]);
            far = c[size_t(bi)] - second >= 0.1;
        }
        if (!far && !back) {
            bi = ni;
            if (bi == int(Rs - kSearchNear) || bi == int(Rs + kSearchNear)) return;   // on the edge: not a peak
        }
    }
    std::vector<double> sorted = c;
    std::nth_element(sorted.begin(), sorted.begin() + long(sorted.size() / 2), sorted.end());
    const double med = sorted[sorted.size() / 2];
    if (c[size_t(bi)] < 0.4 || (!m.aligned && c[size_t(bi)] - med < 0.3)) return;
    if (bi == 0 || bi == int(c.size()) - 1) return;   // on the edge: not a peak
    // Syllables come at a nearly even rate, so the match has several peaks;
    // the first measurement waits until one stands clear of the rest.
    if (!m.aligned) {
        double second = -1.0;
        for (int k = 1; k + 1 < int(c.size()); ++k)
            if (std::abs(k - bi) > 3 && c[size_t(k)] >= c[size_t(k - 1)] && c[size_t(k)] >= c[size_t(k + 1)])
                second = std::max(second, c[size_t(k)]);
        if (c[size_t(bi)] - second < 0.15) return;
    }
    const double a = c[size_t(bi - 1)], b0 = c[size_t(bi)], b = c[size_t(bi + 1)];
    const double den = a - 2.0 * b0 + b;
    const double frac = den < 0.0 ? std::max(-0.5, std::min(0.5, 0.5 * (a - b) / den)) : 0.0;
    double want = R.D + (double(Lg + bi - Rs) + frac) * hop_;
    alignFine(idx, ref, want);
    if (m.aligned && std::fabs(want - m.D) > 2.0 * hop_) {
        // A jump: speech envelopes match a syllable or two off as well, and
        // a wrong one doubles or drops a word on the next switch. Taken
        // only when the next measurement (2 s on) finds the same place.
        if (!m.jumpSeen || std::fabs(want - m.jumpD) > 2.0 * hop_) {
            m.jumpSeen = true;
            m.jumpD = want;
            m.jumpCount = 1;
            return;
        }
        ++m.jumpCount;
        // A big one (over 300 ms) with no break in either stream to explain
        // it is a match on a repeating rhythm, not a move: the radio was
        // put 979 ms off and every receiver held a second longer for 70 s,
        // another 368 ms off for as long as the vote ran (1.0.335). Audio
        // does not shift that far unless a stream stopped or started over,
        // so without that it takes kBigJumpAgree measurements in a row -
        // except back to where it was before its last big jump, the undo of
        // a wrong one.
        const bool big = std::fabs(want - m.D) > kBigJumpS * rate_;
        const uint64_t since = uint64_t(kBreakS * kFrameHz);
        const bool broke = frame_ - m.breakAt < since || frame_ - R.breakAt < since
                           || m.breakAt == frame_ || R.breakAt == frame_;
        const bool undo = m.bigFrom > -1e17 && std::fabs(want - (R.D + m.bigFrom)) <= 2.0 * hop_;
        if (big && !broke && !undo && m.jumpCount < kBigJumpAgree) return;
        m.bigFrom = big && !undo ? m.D - R.D : -1e18;
        m.realignMs = float((want - m.D) * 1000.0 / rate_);
        ++m.realigns;
        m.D = want;
    } else if (!m.aligned) {
        m.D = want;
        lineupAt_ = frame_;
    } else {
        m.D += 0.5 * (want - m.D);                   // settle, not jump, on re-measures
    }
    m.jumpSeen = false;
    m.aligned = true;
}

void RxVoter::alignFine(int idx, int ref, double &want)
{
    // The 20 ms envelope places a member to a few ms at best (5-12 ms off
    // on the AGC test's switches: a word's onset heard early or late). The
    // match is redone on 1 ms blocks of the received level, high-passed
    // (less their +-10 ms mean: the onsets), over the last 4 s, within
    // +-15 ms of the coarse place; taken when it is a clear peak.
    const Member &m = m_[size_t(idx)];
    const Member &R = m_[size_t(ref)];
    fineTried_++;
    const int64_t W = 4000, Rs = 15, H = 10;
    const double lag = (want - R.D) / fineN_;                  // fine blocks, idx - ref
    const int64_t L0 = int64_t(std::floor(lag));
    const int64_t refDone = int64_t(R.recv / uint64_t(fineN_));
    const int64_t iDone = int64_t(m.recv / uint64_t(fineN_));
    const int64_t end = std::min(refDone - H - 2, iDone - L0 - Rs - H - 2);
    const int64_t start = end - W;
    if (start - H < std::max<int64_t>(0, refDone - histF_ + 1)
        || start + L0 - Rs - H < std::max<int64_t>(0, iDone - histF_ + 1))
        return;
    auto hp = [&](const Member &x, int64_t from, int64_t count) {
        std::vector<double> raw(static_cast<size_t>(count + 2 * H)), out(static_cast<size_t>(count));
        for (int64_t k = 0; k < count + 2 * H; ++k) raw[size_t(k)] = x.fin[size_t((from - H + k) % histF_)];
        double run = 0.0;
        for (int64_t k = 0; k < 2 * H + 1; ++k) run += raw[size_t(k)];
        for (int64_t k = 0; k < count; ++k) {
            if (k) run += raw[size_t(k + 2 * H)] - raw[size_t(k - 1)];
            out[size_t(k)] = raw[size_t(k + H)] - run / double(2 * H + 1);
        }
        return out;
    };
    const std::vector<double> x = hp(R, start, W);
    const std::vector<double> y = hp(m, start + L0 - Rs, W + 2 * Rs);
    double sx = 0.0;
    for (double a : x) sx += a * a;
    if (sx <= 0.0) return;
    std::vector<double> c(static_cast<size_t>(2 * Rs + 1), 0.0);
    for (int64_t L = 0; L <= 2 * Rs; ++L) {
        double sxy = 0.0, sy = 0.0;
        for (int64_t k = 0; k < W; ++k) {
            const double b = y[size_t(L + k)];
            sxy += x[size_t(k)] * b;
            sy += b * b;
        }
        c[size_t(L)] = sy > 0 ? sxy / std::sqrt(sx * sy) : 0.0;
    }
    const int bi = int(std::max_element(c.begin(), c.end()) - c.begin());
    if (bi == 0 || bi == int(c.size()) - 1) return;           // on the edge: not a peak
    std::vector<double> sorted = c;
    std::nth_element(sorted.begin(), sorted.begin() + long(sorted.size() / 2), sorted.end());
    if (c[size_t(bi)] < 0.25 || c[size_t(bi)] - sorted[sorted.size() / 2] < 0.08) return;
    const double a = c[size_t(bi - 1)], b0 = c[size_t(bi)], b = c[size_t(bi + 1)];
    const double den = a - 2.0 * b0 + b;
    const double frac = den < 0.0 ? std::max(-0.5, std::min(0.5, 0.5 * (a - b) / den)) : 0.0;
    const double fine = R.D + (double(L0 + bi - Rs) + frac) * fineN_;
    fineOk_++;
    fineResidMs_ = float((fine - want) * 1000.0 / rate_);
    want = fine;
}

namespace {
void fftInPlace(std::vector<double> &re, std::vector<double> &im)
{
    const size_t n = re.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double a = -2.0 * kPi / double(len);
        const double wr = std::cos(a), wi = std::sin(a);
        for (size_t i = 0; i < n; i += len) {
            double cr = 1.0, ci = 0.0;
            for (size_t k = 0; k < len / 2; ++k) {
                const size_t u = i + k, v = u + len / 2;
                const double tr = re[v] * cr - im[v] * ci, ti = re[v] * ci + im[v] * cr;
                re[v] = re[u] - tr; im[v] = im[u] - ti;
                re[u] += tr; im[u] += ti;
                const double nr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = nr;
            }
        }
    }
}
}

void RxVoter::specFrame(Member &m)
{
    // The power spectrum of the last 128 ms as read (before the band
    // filter, MATCH and LEVEL), Hann-windowed, in dB.
    if (m.sring.size() != size_t(kSpecN)) { m.spec.clear(); return; }
    std::vector<double> re(size_t(kSpecF), 0.0), im(size_t(kSpecF), 0.0);
    for (int i = 0; i < kSpecN; ++i) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * i / (kSpecN - 1));
        re[size_t(i)] = w * m.sring[(m.sPos + size_t(i)) % size_t(kSpecN)];
    }
    fftInPlace(re, im);
    m.spec.resize(size_t(kSpecF / 2));
    for (int b = 0; b < kSpecF / 2; ++b)
        m.spec[size_t(b)] = float(10.0 * std::log10(re[size_t(b)] * re[size_t(b)] + im[size_t(b)] * im[size_t(b)] + 1.0));
}

void RxVoter::specPair(int ref)
{
    // A frame strong and voiced on the home member and on another, read at
    // the same moment: the same harmonics on both, moved by however far
    // apart they are tuned, and the same voice through two receivers'
    // filters.
    // (A member tuned off is not periodic - its harmonics are not
    // multiples of one pitch - so only the home's voicing is asked for.)
    if (ref < 0 || ref >= members() || m_[size_t(ref)].spec.empty()) return;
    if (m_[size_t(ref)].h[size_t(frame_ % uint64_t(hist_))] <= 0.9f) return;
    const std::vector<float> &R = m_[size_t(ref)].spec;
    const double hz = ar_ / kSpecF;
    const int b0 = int(300.0 / hz), b1 = int(std::min(2700.0, ar_ / 2 - 100.0) / hz);
    const int bs = int(1000.0 / hz);
    if (b1 - b0 < 4 * kTuneLag) return;
    for (int i = 0; i < members(); ++i) {
        Member &m = m_[size_t(i)];
        if (i == ref || m.spec.empty() || !m.aligned || other(i)) continue;
        if (m.xc.size() != size_t(2 * kTuneLag + 1)) m.xc.assign(size_t(2 * kTuneLag + 1), 0.0);
        // Mean-removed log spectra (the harmonics' ripple), correlated.
        double mr = 0.0, mm = 0.0;
        for (int b = b0; b < b1; ++b) { mr += R[size_t(b)]; mm += m.spec[size_t(b)]; }
        mr /= (b1 - b0); mm /= (b1 - b0);
        double er = 0.0, em = 0.0;
        for (int b = b0 + kTuneLag; b < b1 - kTuneLag; ++b) er += (R[size_t(b)] - mr) * (R[size_t(b)] - mr);
        for (int b = b0; b < b1; ++b) em += (m.spec[size_t(b)] - mm) * (m.spec[size_t(b)] - mm);
        if (er <= 0.0 || em <= 0.0) continue;
        for (int L = -kTuneLag; L <= kTuneLag; ++L) {
            double sxy = 0.0;
            for (int b = b0 + kTuneLag; b < b1 - kTuneLag; ++b)
                sxy += (R[size_t(b)] - mr) * (m.spec[size_t(b + L)] - mm);
            m.xc[size_t(L + kTuneLag)] += sxy / std::sqrt(er * em);
        }
        ++m.xcN;
        // Band energies under / over 1 kHz on the same frame.
        for (int b = b0; b < b1; ++b) {
            const double pr = std::pow(10.0, R[size_t(b)] / 10.0), pm = std::pow(10.0, m.spec[size_t(b)] / 10.0);
            if (b < bs) { m.loR += pr; m.loI += pm; } else { m.hiR += pr; m.hiI += pm; }
        }
        ++m.eqN;
    }
}

void RxVoter::specPeriod()
{
    const double hz = ar_ / kSpecF;
    for (int i = 0; i < members(); ++i) {
        Member &m = m_[size_t(i)];
        if (m.xcN >= 40 && m.xc.size() == size_t(2 * kTuneLag + 1)) {
            const int n = int(m.xc.size());
            const int bi = int(std::max_element(m.xc.begin(), m.xc.end()) - m.xc.begin());
            double mean = 0.0;
            for (double v : m.xc) mean += v;
            mean /= n;
            const double pk = m.xc[size_t(bi)] / m.xcN, avg = mean / m.xcN;
            if (bi > 0 && bi < n - 1 && pk > 0.2 && pk - avg > 0.1) {
                const double a = m.xc[size_t(bi - 1)], b0 = m.xc[size_t(bi)], b = m.xc[size_t(bi + 1)];
                const double den = a - 2.0 * b0 + b;
                const double frac = den < 0.0 ? std::max(-0.5, std::min(0.5, 0.5 * (a - b) / den)) : 0.0;
                m.tuneHz = float((bi - kTuneLag + frac) * hz);
                m.tuneKnown = true;
            }
            for (double &v : m.xc) v *= 0.5;
            m.xcN /= 2;
        }
        if (m.eqN >= 40 && m.loI > 0 && m.hiI > 0 && m.loR > 0 && m.hiR > 0) {
            // Its treble against its bass, over the home's: a high shelf
            // the other way, within 6 dB, half the way each period.
            const double tilt = 10.0 * std::log10((m.hiI / m.loI) / (m.hiR / m.loR));
            const double want = std::max(-6.0, std::min(6.0, -tilt));
            m.eqDb += 0.5 * (want - m.eqDb);
            m.loI *= 0.5; m.hiI *= 0.5; m.loR *= 0.5; m.hiR *= 0.5;
            m.eqN /= 2;
        }
    }
}

void RxVoter::resetTune(int member)
{
    if (member < 0 || member >= members()) return;
    Member &m = m_[size_t(member)];
    std::fill(m.xc.begin(), m.xc.end(), 0.0);
    m.xcN = 0;
    m.tuneKnown = false;
    m.tuneHz = 0.f;
}

void RxVoter::eqApply(Member &m, int16_t *x, int n)
{
    if (!set_.match || std::fabs(m.eqDb) < 0.25) return;
    if (std::fabs(m.shDb - m.eqDb) > 0.1) {
        // RBJ high shelf, 1 kHz, S = 1.
        const double A = std::pow(10.0, m.eqDb / 40.0), w0 = 2.0 * kPi * 1000.0 / rate_;
        const double cw = std::cos(w0), al = std::sin(w0) / 2.0 * std::sqrt(2.0), sa = 2.0 * std::sqrt(A) * al;
        const double b0 = A * ((A + 1) + (A - 1) * cw + sa), b1 = -2 * A * ((A - 1) + (A + 1) * cw), b2 = A * ((A + 1) + (A - 1) * cw - sa);
        const double a0 = (A + 1) - (A - 1) * cw + sa, a1 = 2 * ((A - 1) - (A + 1) * cw), a2 = (A + 1) - (A - 1) * cw - sa;
        m.shc[0] = b0 / a0; m.shc[1] = b1 / a0; m.shc[2] = b2 / a0; m.shc[3] = a1 / a0; m.shc[4] = a2 / a0;
        m.shDb = m.eqDb;
    }
    for (int i = 0; i < n; ++i) {
        const double v = x[i];
        const double y = m.shc[0] * v + m.shz[0];
        m.shz[0] = m.shc[1] * v - m.shc[3] * y + m.shz[1];
        m.shz[1] = m.shc[2] * v - m.shc[4] * y;
        x[i] = int16_t(std::max(-32767.0, std::min(32767.0, std::round(y))));
    }
}

void RxVoter::period()
{
    specPeriod();
    // Depth: the members lined up share S, which runs margin_ behind the
    // tightest one's newest audio (its minimum over the last two periods);
    // a member not lined up keeps its own margin through D. Nothing is
    // measured while a correction is still being slewed in.
    for (int i = 0; i < members(); ++i) {
        Member &m = m_[size_t(i)];
        m.avgDepth = m.nDepth ? m.sumDepth / m.nDepth : 0.0;
        m.nDepthPrev = m.nDepth;
        m.sumDepth = 0.0;
        m.nDepth = 0;
        for (int k = 3; k > 0; --k) m.arrMax[k] = m.arrMax[k - 1];
        m.arrMax[0] = -1e18;
        if (m.stallN > 0 && frame_ - m.stallAt > uint64_t(kStallForgetS * kFrameHz)) { m.stallN = 0; m.stallSz = 0.0; }
        if (m.nDepthPrev > 0 && frame_ - m.stallAt > uint64_t(kPeriod)) m.calmRef = m.avgDepth + sOff() + m.D;
    }
    auto settle = [&](Member &m, double eff) {
        double c = eff - margin_;
        if (std::fabs(c) < 0.02 * rate_) { m.minPrev = m.minCur; c = 0.0; }
        else m.minPrev = 1e18;
        m.minCur = 1e18;
        return c;
    };
    // LATE: how far each lined-up member's newest audio is behind the
    // others' (S cancels out). One far behind and not heard lately stops
    // being waited for; it is waited for again once it catches up or the
    // lock is on it (endFrame: or once it is clearly the best).
    {
        const double late = kLateMs * rate_ / 1000.0;
        auto othersMin = [&](int skip) {
            double o = 1e18;
            for (int j = 0; j < members(); ++j) {
                const Member &q = m_[size_t(j)];
                if (j != skip && feeding(j) && q.aligned && !q.parked && !stalling(j)) o = std::min(o, q.vminCur);
            }
            return o;
        };
        // One at a time: with it out, the next slowest is the slowest, and
        // so on until nothing is waited for.
        bool parkedOne = false;
        for (const Member &m : m_) parkedOne = parkedOne || m.parked;
        for (int i = 0; i < members(); ++i) {
            Member &m = m_[size_t(i)];
            if (!feeding(i) || !m.aligned || m.vminCur > 1e17 || stalling(i)) continue;   // a staller: its stalls are not lateness
            const double o = othersMin(i);
            if (o > 1e17) continue;
            const double lag = o - m.vminCur;
            if (m.parked) {
                m.lateBy = lag;
                if (lag < 0.5 * late || i == lock_) unpark(i);
            } else if (!parkedOne && sCorr_ == 0.0 && i != heard_ && i != lock_ && i != home_
                       && frame_ - m.heardAt >= uint64_t(kLateIdleS * kFrameHz) && lag > late
                       && (m.unparkAt == 0 || frame_ - m.unparkAt >= uint64_t(kReparkS * kFrameHz))) {
                m.parked = true;
                m.Dp = m.D;
                m.lateBy = lag;
                ++m.lateChanges;
                parkedOne = true;
            }
        }
        for (Member &m : m_) m.vminCur = 1e18;
    }

    double lo = 1e18, loCur = 1e18;
    bool slewing = sCorr_ != 0.0;
    for (int i = 0; i < members(); ++i) {
        Member &m = m_[size_t(i)];
        if (m.parked) {
            // Not waited for: its own margin, as a member not lined up.
            if (feeding(i) && m.minCur < 1e17) m.Dp += settle(m, std::min(m.minCur, m.minPrev));
            else m.minPrev = m.minCur = 1e18;
            continue;
        }
        const bool moving = std::fabs(S_ + m.D - m.pos) > hop_;
        if (!feeding(i) || (m.aligned ? slewing : moving)) { m.minPrev = m.minCur = 1e18; continue; }
        if (m.aligned && stalling(i) && m.calmRef > -1e17) {
            slewing = slewing || moving;                 // in loStall, by its calm depth
        } else if (m.aligned) {
            slewing = slewing || moving;
            lo = std::min(lo, std::min(m.minCur, m.minPrev));
            loCur = std::min(loCur, m.minCur);
        } else if (m.minCur < 1e17) {
            m.D += settle(m, std::min(m.minCur, m.minPrev));
        }
    }
    // A repeat staller is waited for at its usual delay (its depth in the
    // last period without a stall), not through its stalls (punch list
    // 103d, as chan_voter drops a late frame): it runs dry in each one and
    // loses the vote while it does (endFrame moves off it at once). Waiting
    // its stalls out held every receiver up to 1.5 s back for it (1.0.255:
    // 310 ms against 90 ms).
    double loStall = 1e18;
    for (int i = 0; i < members(); ++i) {
        const Member &m = m_[size_t(i)];
        if (m.aligned && !m.parked && feeding(i) && stalling(i) && m.calmRef > -1e17)
            loStall = std::min(loStall, m.calmRef - sOff() - m.D);
    }
    if ((lo < 1e17 || loStall < 1e17) && !slewing) {
        double c = (lo < 1e17 ? lo : loStall) - margin_;
        if (loStall < 1e17) c = std::min(c, loStall - margin_);
        // A big step back for everyone, taken only when the next period
        // asks for it again: one stream's stall (a burst after a gap) had
        // S retreat by its length, and every receiver was heard up to a
        // second late for a minute after (1.0.242: held 500-1000 ms).
        const double big = 0.15 * rate_;
        // (A repeat staller's usual depth asks for it too.)
        const double back = std::min(loCur, loStall);
        const bool bigNow = back < 1e17 && back - margin_ < -big;
        // (Not just after a member was lined up or started over: making
        // room for it is a big step, and a real one.)
        if (c < -big && !(bigNow && bigBack_) && frame_ - lineupAt_ > uint64_t(2 * kPeriod)) {
            c = loCur < 1e17 ? std::min(0.0, loCur - margin_) : 0.0;
            if (c < -big) c = 0.0;
        }
        bigBack_ = bigNow;
        // Far behind (the caller's clock stalled and the time was dropped,
        // 1.0.242: the web thread busy 0.3-0.9 s, every member then held
        // that much longer for a minute at 10 % in pauses): S jumps ahead
        // at once; the one heard catches up through quiet audio only.
        // Not while a lined-up member has stopped arriving (left out of
        // lo, it would be the step back next), and only when the next
        // period asks for it again.
        bool allFeeding = true;
        for (int i = 0; i < members(); ++i)
            if (m_[size_t(i)].started && m_[size_t(i)].aligned && !m_[size_t(i)].parked && !feeding(i) && !stalling(i)) allFeeding = false;
        const bool fwdNow = c > big && allFeeding;
        if (fwdNow) {
            S_ += c;
            // One not lined up yet has no place against S: it stays put.
            for (Member &o : m_)
                if (o.started && !o.aligned && !o.parked) o.D -= c;
            quietCatch_ = true;
            c = 0.0;
            for (Member &o : m_) o.minCur = o.minPrev = 1e18;
        }
        if (std::fabs(c) < 0.02 * rate_) c = 0.0;
        sCorr_ = c;
        for (int i = 0; i < members(); ++i) {
            Member &m = m_[size_t(i)];
            if (!m.aligned || !feeding(i) || m.parked) continue;
            m.minPrev = c == 0.0 ? m.minCur : 1e18;
            m.minCur = 1e18;
        }
    } else if (slewing) {
        for (Member &m : m_) if (m.aligned) m.minPrev = m.minCur = 1e18;
    }

    // Alignment, against the member heard.
    int ref = heard_;
    if (ref < 0 || !feeding(ref)) return;
    // Not on audio from my own transmission: the SDRs hear me on the air,
    // the radio carries its monitor (or nothing), and the two do not sit as
    // received audio does. Lined up on that, the radio went 979 ms off after
    // an over and every receiver was held a second longer (1.0.335). The
    // places measured before stand until the compared stretch is clear of it.
    if (pausedSeen_ && frame_ - pausedAt_ < uint64_t(kAlignBlocks + 2 * kSearchFar + 4 * kHpBlocks + kFrameHz)) {
        for (Member &m : m_) m.jumpSeen = false;
        return;
    }
    if (!m_[size_t(ref)].aligned) {
        // Heard but not lined up (it dropped out, started over and was picked
        // at once) while others still are: it is measured against them. Made
        // the anchor, it threw their good places away, and the vote's clock
        // went 0.7 s off with it, twice in 20 s (1.0.319).
        // (Not as the vote starts, when nothing is settled yet.)
        for (int i = 0; m_[size_t(heard_)].restarts > 0 && i < members(); ++i)
            if (i != heard_ && feeding(i) && m_[size_t(i)].aligned && !m_[size_t(i)].parked
                && (ref == heard_ || voicedIn(i, 2 * kFrameHz) > voicedIn(ref, 2 * kFrameHz))) ref = i;
    }
    if (!m_[size_t(ref)].aligned) {
        // The one heard anchors the others; any lined up against another
        // anchor is measured again (it stays where it is meanwhile).
        for (Member &m : m_) m.aligned = false;
        m_[size_t(ref)].aligned = true;
    }
    for (int i = 0; i < members(); ++i)
        if (i != ref && feeding(i)) align(i, ref);
}

static const float kKeepDb = 1.5f;     // back to the over's best (wanted) / waited for again: this much more SNR
static const int kResumeFrames = 15;    // an over starting within 0.3 s of the last one's end resumes it

void RxVoter::endFrame()
{
    const size_t slot = size_t(frame_ % uint64_t(hist_));
    for (int i = 0; i < members(); ++i) {
        Member &m = m_[size_t(i)];
        m.win.insert(m.win.end(), m.pend.begin(), m.pend.end());
        if (m.sring.size() != size_t(kSpecN)) { m.sring.assign(size_t(kSpecN), 0.f); m.sPos = 0; }
        for (float v : m.pend) { m.sring[m.sPos] = v; m.sPos = (m.sPos + 1) % size_t(kSpecN); }
        m.pend.clear();
        if (int(m.win.size()) > aWin_) m.win.erase(m.win.begin(), m.win.end() - aWin_);
        m.underrunFrames = m.shortRead ? m.underrunFrames + 1 : 0;
        m.fullFrames = m.shortRead ? 0 : std::min(m.fullFrames + 1, 1 << 30);
        double rawE = 0.0;
        {
            // Noise floor: follows a quieter frame at once, a louder one at
            // 1 dB/s; a pause = 160 ms within 3 dB of it.
            const double e = m.eAcc / hop_;
            m.eAcc = 0.0;
            rawE = e;
            if (paused_) {
                m.lowFrames = 0;                         // my own over: not the band's noise
            } else if (!m.shortRead && e > 0.0) {
                if (m.floorE < 0.0 || e < m.floorE) m.floorE = e;
                else m.floorE *= std::pow(10.0, 0.1 / kFrameHz * 1.0);
                m.lowFrames = e < 2.0 * m.floorE ? m.lowFrames + 1 : 0;
            } else {
                m.lowFrames = 0;
            }
        }
        const bool ok = live(i) && !m.shortRead && !paused_;
        const float h = ok && int(m.win.size()) >= aWin_ ? pitchStrength(m.win) : 0.f;
        m.h[slot] = h;
        m.v[slot] = h > kVoiceOn ? 1 : 0;
        // (Only where its voice stands 6 dB over its own noise: a weak one's
        // hiss would read as treble.)
        if (ok && frame_ % 5 == 0 && m.floorE > 0.0 && rawE > 4.0 * m.floorE) specFrame(m); else m.spec.clear();
        if (ok && h > 0.9f && rawE > 0.0) {                      // levelGap: its own speech level
            const double db = 10.0 * std::log10(rawE / (32767.0 * 32767.0));
            m.rawDb = m.rawN == 0 ? db : m.rawDb + (db - m.rawDb) / 250.0;
            if (m.rawN < 1000000) ++m.rawN;
        }
        int c = 0;
        for (int k = 0; k < kActWin && uint64_t(k) <= frame_; ++k)
            c += m.v[size_t((frame_ - uint64_t(k)) % uint64_t(hist_))];
        m.act = c >= kActNeed;
        levelFrame(m, ok);
        m.hPrev = h;
        matchFrame(m);
    }
    if (heard_ >= 0 && heard_ < members()) m_[size_t(heard_)].heardAt = frame_;
    specPair(home_ >= 0 && home_ < members() ? home_ : 0);
    ++frame_;

    // No output gain: the vote plays at the level every member is brought
    // to (MATCH and LEVEL: the UberSDRs', which the radio's own audio level
    // is held at too, webServer::voteFlexLevel), as a voting comparator's
    // inputs are all set to one level. The volume (setVolume) is the only
    // thing after it. (Raising it to -12 dBFS played the vote about 8 dB over
    // the radio alone; following the radio's speech level swung it 9 dB
    // from over to over.)

    // The member to stay on: LOCK's, or while voting is held (setHold) the
    // home's, else the one heard. -1 = vote.
    const int lk = keep();
    const int decF = std::max(5, int(set_.decideS * kFrameHz));
    const int holdF = std::max(5, int(set_.holdS * kFrameHz));
    const int winF = std::max(10, int(set_.windowS * kFrameHz));
    const int moveF = std::max(10, int(set_.minMoveS * kFrameHz));
    auto estimates = [&](int frames) {
        std::vector<float> est(size_t(members()), -99.f);
        for (int i = 0; i < members(); ++i)
            if (live(i)) est[size_t(i)] = ranked(i, frames);
        return est;
    };
    auto best = [&](const std::vector<float> &est) {
        const std::vector<float> sc = scores(est);
        int b = -1;
        for (int i = 0; i < members(); ++i)
            if (pickable(i) && (b < 0 || sc[size_t(i)] > sc[size_t(b)])) b = i;
        return b;
    };

    homeWin_ = over_ ? int(frame_ - overStart_) + kActWin : winF;
    homeEstAt_ = ~uint64_t(0);

    // The member heard ran dry (a stall, a late packet): move at once to
    // the best member that has its audio, crossfaded - a comparator's late
    // frame loses the vote. Not to one that would skip or repeat.
    if (heard_ >= 0 && lk < 0 && m_[size_t(heard_)].shortRead && m_[size_t(heard_)].aligned) {
        const std::vector<float> est = estimates(winF);
        const std::vector<float> sc = scores(est);
        int b = -1;
        for (int i = 0; i < members(); ++i)
            if (i != heard_ && pickable(i) && m_[size_t(i)].aligned && !m_[size_t(i)].shortRead
                && joinJump(i) <= 0.002 * rate_ && (b < 0 || sc[size_t(i)] > sc[size_t(b)])) b = i;
        if (b >= 0) {
            // It comes back at the next gap once it has its audio again
            // (wanted: kKeepDb will do, no wait for minMoveS - this was
            // not a move on quality).
            const int left = heard_;
            ++failovers_;
            moveTo(b, over_, est);
            if (over_) m_[size_t(left)].wanted = true;
        }
    }
    if (heard_ < 0 || !live(heard_)) {
        // Nothing heard yet, or the member heard stopped: the best live one.
        const std::vector<float> est = estimates(winF);
        int b = (lk >= 0 && live(lk)) ? lk : best(est);
        if (b < 0) {
            // Only a member not waited for has audio: wait for it again.
            for (int i = 0; i < members(); ++i)
                if (live(i) && (b < 0 || est[size_t(i)] > est[size_t(b)])) b = i;
        }
        if (b >= 0 && m_[size_t(b)].parked) unpark(b);
        if (b >= 0 && b != heard_) moveTo(b, false, est);
    }
    if (lk >= 0 && m_[size_t(lk)].parked) unpark(lk);
    if (lk >= 0 && live(lk) && heard_ != lk) moveTo(lk, false, estimates(winF));

    if (paused_) {
        pausedAt_ = frame_;
        pausedSeen_ = true;
        over_ = pending_ = false;
        overEnd_ = 0;
    } else if (!over_) {
        for (int i = 0; i < members(); ++i)
            if (live(i) && m_[size_t(i)].act && !other(i)) {
                over_ = pending_ = true;
                overStart_ = frame_;
                decideAt_ = frame_ + uint64_t(decF);
                quiet_ = 0;
                break;
            }
    } else if (pending_) {
        if (frame_ >= decideAt_) {
            const std::vector<float> est = estimates(int(frame_ - overStart_) + kActWin);
            int b = lk >= 0 && live(lk) ? lk : best(est);
            // An over that starts right after the last one ended is most
            // likely the same speaker after a pause over HOLD: its receiver
            // keeps it unless another is at least the move margin better. A
            // margin-free pick there switched on 0.0 dB, twice a minute
            // (punch list 103c). An over after a longer gap is a new pick:
            // a new speaker's best receiver must win.
            const bool resumed = overEnd_ && overStart_ - overEnd_ <= uint64_t(kResumeFrames);
            const std::vector<float> sc = scores(est);
            // Keep the receiver heard unless another is clearly ahead: a
            // resumed over (same speaker) by the move margin, a new over by
            // kNewOverDb (kNewOverWeakDb when the best is weak); and not
            // back to the receiver just left (mayReturn).
            const float keep = resumed ? float(set_.marginDb)
                             : b >= 0 && est[size_t(b)] < kWeakDb ? kNewOverWeakDb : kNewOverDb;
            if (lk < 0 && b >= 0 && b != heard_ && heard_ >= 0 && pickable(heard_)
                && sc[size_t(heard_)] > -98.f
                && (sc[size_t(b)] < sc[size_t(heard_)] + keep || !mayReturn(b, sc, est)))
                b = heard_;
            // Not yet level-matched after being waited for again: hold the
            // one heard a beat rather than step the hiss (unless it is dry).
            if (lk < 0 && b >= 0 && b != heard_ && !levelReady(b) && heard_ >= 0 && pickable(heard_)
                && !m_[size_t(heard_)].shortRead) {
                m_[size_t(b)].wanted = true;
                b = heard_;
            }
            // A member not waited for that is clearly the best: wait for it
            // again (it can be moved to once S is back to it).
            for (int i = 0; i < members() && lk < 0 && b >= 0; ++i)
                if (m_[size_t(i)].parked && live(i) && sc[size_t(i)] >= sc[size_t(b)] + kKeepDb) {
                    unpark(i);
                    m_[size_t(i)].wanted = true;
                }
            if (b >= 0) moveTo(b, false, est);
            pending_ = false;
            lastMove_ = frame_;
        }
    } else {
        const bool heardAct = heard_ >= 0 && m_[size_t(heard_)].act;
        quiet_ = heardAct ? 0 : quiet_ + 1;
        if (quiet_ >= holdF) {
            over_ = false;
            overEnd_ = frame_;
            for (Member &m : m_) m.wanted = false;
        } else if (lk < 0 && heard_ >= 0
                   && (frame_ - lastMove_ >= uint64_t(moveF)
                       || std::any_of(m_.begin(), m_.end(), [](const Member &m) { return m.wanted; }))) {
            const bool moveOk = frame_ - lastMove_ >= uint64_t(moveF);
            // A gap between words is quiet on every receiver; quiet on the
            // one heard alone is as likely a fade in the middle of a word.
            bool gap = true;
            for (int i = 0; i < members() && gap; ++i)
                if (pickable(i) && !other(i) && !quietFor(i, kGapFrames)) gap = false;
            if (gap) {
                const std::vector<float> est = estimates(winF);
                const std::vector<float> sc = scores(est);
                const std::vector<float> sc2 = scores(estimates(2 * winF));
                int b = best(est);
                bool go = moveOk && b >= 0 && b != heard_ && levelReady(b) && clearlyBetter(b, heard_, sc, sc2, est)
                          && mayReturn(b, sc, est);
                // The over's best when it was decided, back now: kKeepDb will do.
                for (int i = 0; i < members() && !go && !heardClear(); ++i)
                    if (m_[size_t(i)].wanted && pickable(i) && i != heard_ && levelReady(i) && m_[size_t(i)].fullFrames >= kFrameHz / 2
                        && sc[size_t(i)] >= sc[size_t(heard_)] + kKeepDb && mayReturn(i, sc, est)) {
                        b = i;
                        go = true;
                    }
                // Not while the move would skip or repeat over 2 ms: the one
                // heard still has to make up a step of S that the new one
                // has not received yet (1.0.258 tests: 75-140 ms jumps on
                // moves to a member just waited for again); the next gap.
                if (go && joinJump(b) > 0.002 * rate_) go = false;
                if (go) {
                    for (Member &m : m_) m.wanted = false;
                    moveTo(b, true, est);
                    lastMove_ = frame_;
                }
                for (int i = 0; i < members(); ++i)
                    if (m_[size_t(i)].parked && live(i) && clearlyBetter(i, heard_, sc, sc2, est)) unpark(i);
            }
        }
    }

    if (frame_ % kPeriod == 0) { period(); judgeOthers(); }
}

std::string RxVoter::debugState() const
{
    char b[256];
    std::snprintf(b, sizeof b, "S %.0f corr %.0f heard %d paused %d vol %.3g lim %.3g", S_, sCorr_, heard_, int(paused_), vol_, lim_.gain());
    std::string s = b;
    for (int i = 0; i < members(); ++i) {
        const Member &m = m_[size_t(i)];
        std::snprintf(b, sizeof b, "; #%d started %d aligned %d parked %d recv %llu pos %.0f D %.0f Dp %.0f g %.3g trim %.1f eq %.1f",
                      i, int(m.started), int(m.aligned), int(m.parked), (unsigned long long)m.recv, m.pos, m.D, m.Dp, m.g, m.trimDb, m.eqDb);
        s += b;
    }
    return s;
}

void RxVoter::pull(int16_t *out, int n)
{
    bool sound = n <= 0;
    while (n > 0) {
        const int k = std::min(n, hop_ - posInFrame_);
        // The common clock; it slews (10 %) only while the member heard
        // carries no voice.
        double step = k;
        if (sCorr_ != 0.0 && (heard_ < 0 || !m_[size_t(heard_)].act)) {
            const double d = std::max(-0.1 * k, std::min(0.1 * k, sCorr_));
            step += d;
            sCorr_ -= d;
            if (std::fabs(sCorr_) < 0.5) sCorr_ = 0.0;
        }
        S_ += step;
        for (int i = 0; i < members(); ++i) {
            read(i, S_, tmp_[size_t(i)].data(), k);
            feedAnalysis(m_[size_t(i)], tmp_[size_t(i)].data(), k);
            bandApply(m_[size_t(i)], tmp_[size_t(i)].data(), k);
            matchApply(m_[size_t(i)], tmp_[size_t(i)].data(), k, posInFrame_);
            levelApply(m_[size_t(i)], tmp_[size_t(i)].data(), k);
            eqApply(m_[size_t(i)], tmp_[size_t(i)].data(), k);
        }
        if (heard_ < 0) {
            std::fill(out, out + k, int16_t(0));
        } else {
            const int16_t *a = tmp_[size_t(heard_)].data();
            const int shortXf = std::max(1, rate_ / 100);
            if (xfLeft_ > shortXf && xfFrom_ >= 0 && xfFrom_ < members()
                && (m_[size_t(heard_)].act || m_[size_t(xfFrom_)].act || m_[size_t(xfFrom_)].shortRead)) {
                // A voice: finish the glide within 10 ms from where it is.
                const double w = 1.0 - double(xfLeft_) / xfLen_;
                xfLeft_ = shortXf;
                xfLen_ = std::max(xfLeft_, int(std::lround(xfLeft_ / std::max(1e-3, 1.0 - w))));
            }
            for (int j = 0; j < k; ++j) {
                if (xfLeft_ > 0 && xfFrom_ >= 0 && xfFrom_ < members()) {
                    const double w = 1.0 - double(xfLeft_) / xfLen_;
                    const double wa = xfPow_ ? std::sin(w * kPi / 2) : w;
                    const double wb = xfPow_ ? std::cos(w * kPi / 2) : 1.0 - w;
                    out[j] = int16_t(std::max(-32767.0, std::min(32767.0, std::round(wa * a[j] + wb * tmp_[size_t(xfFrom_)][size_t(j)]))));
                    --xfLeft_;
                } else {
                    out[j] = a[j];
                }
            }
        }
        for (int j = 0; j < k && !sound; ++j) sound = out[j] != 0;
        {
            // The volume (AF), then a limiter at -1 dBFS (peaklimiter.h). A
            // volume change glides over ~20 ms.
            const double vstep = 1.0 / (0.02 * rate_);
            for (int j = 0; j < k; ++j) {
                if (vol_ != volTarget_)
                    vol_ = vol_ < volTarget_ ? std::min(volTarget_, vol_ + vstep) : std::max(volTarget_, vol_ - vstep);
                out[j] = int16_t(std::lround(lim_.process(out[j] * vol_)));
            }
        }
        out += k;
        n -= k;
        posInFrame_ += k;
        if (posInFrame_ >= hop_) {
            posInFrame_ = 0;
            endFrame();
        }
    }
    silent_ = !sound;
}

bool RxVoter::levelGap(int i, double &db) const
{
    if (i < 0 || i >= members()) return false;
    const Member &m = m_[size_t(i)];
    if (!m.needsMatch || m.rawN < 250) return false;
    db = kLevelDb - m.rawDb;
    return true;
}

RxVoter::Stat RxVoter::stat(int i) const
{
    Stat s;
    if (i < 0 || i >= members()) return s;
    const Member &m = m_[size_t(i)];
    s.live = live(i);
    s.voiced = m.act;
    s.snrDb = (s.live && voicedIn(i, kFrameHz) >= 3) ? snrOver(i, kFrameHz) : -99.f;
    // Held back to line up: its average depth beyond the tightest lined-up one's.
    double lo = 1e18;
    for (int j = 0; j < members(); ++j)
        if (feeding(j) && m_[size_t(j)].aligned && !m_[size_t(j)].parked)
            lo = std::min(lo, m_[size_t(j)].avgDepth);
    s.other = other(i);
    s.late = m.parked;
    s.lateMs = m.parked ? float(m.lateBy * 1000.0 / rate_) : 0.f;
    s.eqDb = float(m.eqDb);
    s.tuneHz = m.tuneHz;
    s.tuneKnown = m.tuneKnown;
    s.stallMs = stalling(i) ? float(m.stallSz / 1.15 * 1000.0 / rate_) : 0.f;
    s.lateChanges = m.lateChanges;
    s.delayMs = (m.aligned && !m.parked && lo < 1e17) ? float((m.avgDepth - lo) * 1000.0 / rate_) : 0.f;
    s.sample = m.pos;
    if (set_.match && m.needsMatch && m.g > 0.0) s.gainDb = float(20.0 * std::log10(m.g) + m.trimDb);
    s.bufferMs = m.started ? float((double(m.recv) - m.pos) * 1000.0 / rate_) : 0.f;
    s.realigns = m.realigns;
    s.realignMs = m.realignMs;
    s.restarts = m.restarts;
    s.lostN = m.lostN;
    s.lostMs = m.lostMs;
    s.splices = m.splices;
    s.levelSet = m.trimSettled;
    if (m.lvlN >= 50) s.levelDb = float(m.lvlDb + m.trimDb);
    if (m.floorE > 0.0) {
        const double g = (set_.match && m.needsMatch && m.g > 0.0) ? 20.0 * std::log10(m.g) + m.trimDb : m.trimDb;
        s.floorDb = float(10.0 * std::log10(m.floorE / (32767.0 * 32767.0)) + g);
    }
    return s;
}
