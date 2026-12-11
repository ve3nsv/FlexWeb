// Receive noise reduction (punch list 59 / 60): NR2 and RN2 lower a
// noise-only signal, keep a voice-like one, and switching NNR -> NR2 -> RN2
// -> off through rxNrChain leaves no gap and no click. Built and run by
// tests/test_rxnr.py (the RNNoise weights come from a binary .rcc of
// resources/rnnoise.qrc, registered below).
#include "rxnr.h"
#include "nnrstage.h"

#include <QCoreApplication>
#include <QDir>
#include <QJsonObject>
#include <QResource>
#include <QVector>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    std::printf(__VA_ARGS__); std::printf("\n"); ++failures; } } while (0)

static double rmsOf(const QVector<float>& v, int from, int to)
{
    double s = 0.0;
    for (int i = from; i < to; ++i) s += double(v[i]) * v[i];
    return to > from ? std::sqrt(s / (to - from)) : 0.0;
}

static QVector<float> whiteNoise(int n, float sigma, unsigned seed)
{
    std::mt19937 g(seed);
    std::normal_distribution<float> d(0.0f, sigma);
    QVector<float> v(n);
    for (float& x : v) x = d(g);
    return v;
}

// Speech-like: syllables of 120-250 ms (voiced, 110-190 Hz with a pitch
// glide and 12 harmonics, rising and falling) with short gaps, in phrases of
// ~1.6 s with 0.5 s pauses, over light noise. A steady tone would not do: a
// spectral NR rightly learns anything stationary as noise within seconds.
// `voiced` marks the samples inside a syllable.
static QVector<float> voice(int n, int rate, unsigned seed, QVector<char>* voiced = nullptr)
{
    QVector<float> v = whiteNoise(n, 0.004f, seed);
    if (voiced) voiced->fill(0, n);
    std::mt19937 g(seed + 1);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    int i = int(0.1 * rate);
    while (i < n) {
        const int phraseEnd = std::min(n, i + int((1.3 + 0.6 * u(g)) * rate));
        while (i < phraseEnd) {
            const int len = int((0.12 + 0.13 * u(g)) * rate);
            const double f0 = 110.0 + 80.0 * u(g), glide = (u(g) - 0.5) * 40.0;
            double ph = 0.0;
            for (int k = 0; k < len && i + k < n; ++k) {
                const double x = double(k) / len;
                const double env = std::sin(M_PI * x);              // rise and fall
                ph += 2 * M_PI * (f0 + glide * x) / rate;
                double s = 0.0;
                for (int h = 1; h <= 12; ++h) s += std::sin(h * ph + h) / h * (1.0 + 0.5 * std::sin(h * 0.7 + x * 3));
                v[i + k] += float(0.1 * env * s);
                if (voiced && env > 0.5) (*voiced)[i + k] = 1;
            }
            i += len + int((0.04 + 0.06 * u(g)) * rate);
        }
        i += int(0.5 * rate);
    }
    return v;
}

// Through a reducer the way a host feeds it: 20 ms blocks.
static QVector<float> through(rxDenoiser& d, const QVector<float>& in, int block)
{
    QVector<float> out;
    for (int i = 0; i < in.size(); i += block) {
        QVector<float> b = in.mid(i, block);
        d.process(b);
        out += b;
    }
    return out;
}

static void noiseIsLowered(int kind, int rate)
{
    rxNrConfig cfg;
    auto d = rxNr::make(kind, rate);
    CHECK(d, "%s did not start at %d Hz", rxNr::name(kind), rate);
    if (!d) return;
    rxNr::apply(d.get(), kind, cfg, 0);
    const QVector<float> in = whiteNoise(rate * 4, 0.1f, 7);
    const QVector<float> out = through(*d, in, rate / 50);
    CHECK(out.size() == in.size(), "%s: %d samples in, %d out", rxNr::name(kind), int(in.size()), int(out.size()));
    const double a = rmsOf(in, rate * 3, rate * 4), b = rmsOf(out, rate * 3, rate * 4);
    std::printf("%s @%d: noise only %.4f -> %.4f (%.1f dB), delay %d ms\n", rxNr::name(kind), rate, a, b,
                20 * std::log10(std::max(b, 1e-9) / a), d->delayMs());
    CHECK(b < 0.5 * a, "%s @%d Hz did not lower noise: %.4f -> %.4f", rxNr::name(kind), rate, a, b);
    // ... and lets a voice through (not silenced with the noise)
    auto v = rxNr::make(kind, rate);
    rxNr::apply(v.get(), kind, cfg, 0);
    const QVector<float> vin = voice(rate * 4, rate, 9);
    const QVector<float> vout = through(*v, vin, rate / 50);
    const double va = rmsOf(vin, rate * 1, rate * 4), vb = rmsOf(vout, rate * 1, rate * 4);
    std::printf("%s @%d: voice %.4f -> %.4f\n", rxNr::name(kind), rate, va, vb);
    CHECK(vb > 0.3 * va, "%s @%d Hz removed the voice: %.4f -> %.4f", rxNr::name(kind), rate, va, vb);
}

// Continuous voiced sound (no pauses: a switch always lands in signal) with
// a slowly wandering pitch, so no reducer takes it for steady noise.
static QVector<float> continuousVoice(int n, int rate)
{
    QVector<float> v = whiteNoise(n, 0.003f, 5);
    double ph = 0.0;
    for (int i = 0; i < n; ++i) {
        const double t = double(i) / rate;
        const double f0 = 140.0 + 35.0 * std::sin(2 * M_PI * 0.7 * t) + 15.0 * std::sin(2 * M_PI * 2.3 * t);
        ph += 2 * M_PI * f0 / rate;
        double s = 0.0;
        for (int h = 1; h <= 14; ++h) s += std::sin(h * ph + h) / h * (1.0 + 0.6 * std::sin(h * 0.9 + 3.1 * t));
        v[i] += float(0.08 * (0.8 + 0.2 * std::sin(2 * M_PI * 3.0 * t)) * s);
    }
    return v;
}

// NNR -> NR2 -> (RN2 or NNR) -> off -> NR2, a second each, through the
// chain: no step between samples much bigger than the signal's own (a
// click), and around each switch the sound never drops far below what it was
// just before (a gap). What a reducer does to the signal in its own steady
// state is not the chain's business (noiseIsLowered covers that).
static void switchingIsSeamless(int rate)
{
    rxNrConfig cfg;
    rxNrChain chain;
    const int block = rate / 50;
    const QVector<float> in = continuousVoice(rate * 6, rate);
#ifdef WFWEB_RN2
    int kinds[] = {rxNrConfig::NNR, rxNrConfig::NR2, rxNrConfig::RN2, -1, rxNrConfig::NR2, rxNrConfig::NR2};
#else
    int kinds[] = {rxNrConfig::NNR, rxNrConfig::NR2, rxNrConfig::NNR, -1, rxNrConfig::NR2, rxNrConfig::NR2};
#endif
    for (int& k : kinds) if (k == rxNrConfig::NNR && !rxNr::rateOk(k, rate)) k = rxNrConfig::NR2;
    QVector<float> out;
    for (int i = 0; i < in.size(); i += block) {
        QVector<float> b = in.mid(i, block);
        chain.run(b, kinds[std::min(5, i / rate)], rate, cfg);
        CHECK(b.size() == block || i + block > in.size(), "block of %d became %d", block, int(b.size()));
        out += b;
    }
    float inStep = 0.0f, outStep = 0.0f;
    for (int i = 1; i < in.size(); ++i) inStep = std::max(inStep, std::fabs(in[i] - in[i - 1]));
    int worstAt = 0;
    for (int i = rate / 2; i < out.size(); ++i) {
        const float d = std::fabs(out[i] - out[i - 1]);
        if (d > outStep) { outStep = d; worstAt = i; }
    }
    std::printf("switching @%d: largest step in %.4f, out %.4f (at %.3f s)\n", rate, inStep, outStep,
                double(worstAt) / rate);
    CHECK(outStep < 2.0f * inStep, "a click at %.3f s: step %.4f vs the signal's %.4f",
          double(worstAt) / rate, outStep, inStep);
    const int w = rate / 100;
    for (int sw = 1; sw <= 4; ++sw) {
        if (kinds[sw] == kinds[sw - 1]) continue;
        const int at = sw * rate;
        const double before = rmsOf(out, at - rate / 5, at);           // the 200 ms before
        double lowest = 1e9;
        for (int a = at; a + w <= at + rate / 4; a += w) lowest = std::min(lowest, rmsOf(out, a, a + w));
        std::printf("  switch at %d s (%s -> %s): before %.4f, lowest 10 ms after %.4f\n", sw,
                    kinds[sw - 1] < 0 ? "off" : rxNr::name(kinds[sw - 1]), kinds[sw] < 0 ? "off" : rxNr::name(kinds[sw]),
                    before, lowest);
        CHECK(lowest > 0.3 * before, "a gap after the switch at %d s: %.4f, was %.4f", sw, lowest, before);
    }
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
#ifdef WFWEB_RN2
    if (argc < 2 || !QResource::registerResource(QString::fromLocal8Bit(argv[1]))) {
        std::printf("usage: %s <rnnoise.rcc>\n", argv[0]);
        return 2;
    }
#endif
    // NR2 / RN2 at a disabled kind: refused, not crashed
    CHECK(rxNr::make(rxNrConfig::NNR, 44100) == nullptr, "NNR at 44.1 kHz should be refused");
    for (int rate : {48000, 24000, 16000, 8000}) {
        if (rxNr::rateOk(rxNrConfig::NNR, rate)) noiseIsLowered(rxNrConfig::NNR, rate);
        noiseIsLowered(rxNrConfig::NR2, rate);
#ifdef WFWEB_RN2
        noiseIsLowered(rxNrConfig::RN2, rate);
#endif
    }
    switchingIsSeamless(48000);
    switchingIsSeamless(24000);

    // TX / CW then back: the same reducer comes back (NR2 keeps its noise
    // floor), not a new one per over
    {
        rxNrConfig cfg;
        rxNrChain chain;
        QVector<float> b = continuousVoice(960, 48000);
        for (int i = 0; i < 20; ++i) { QVector<float> x = b; chain.run(x, rxNrConfig::NR2, 48000, cfg); }
        rxDenoiser* first = chain.current();
        for (int i = 0; i < 5; ++i) { QVector<float> x = b; chain.run(x, -1, 48000, cfg); }
        CHECK(chain.current() == nullptr, "still running after off");
        for (int i = 0; i < 5; ++i) { QVector<float> x = b; chain.run(x, rxNrConfig::NR2, 48000, cfg); }
        CHECK(chain.current() == first, "a new NR2 was built instead of the parked one");
    }

    // After a TX gap NR2 keeps its noise estimate (AetherSDR #3821): once
    // its one-second dry -> wet ramp is over it suppresses as before.
    {
        const int rate = 24000, blk = 480;
        rxNrConfig cfg;
        rxNrChain warm, cold;
        const QVector<float> before = whiteNoise(rate * 4, 0.1f, 11), after = whiteNoise(rate * 3, 0.1f, 12);
        for (int i = 0; i + blk <= before.size(); i += blk) {
            QVector<float> x = before.mid(i, blk);
            warm.run(x, rxNrConfig::NR2, rate, cfg);
        }
        warm.reset();                                   // TX
        QVector<float> w, c;
        for (int i = 0; i + blk <= after.size(); i += blk) {
            QVector<float> x = after.mid(i, blk), y = x;
            warm.run(x, rxNrConfig::NR2, rate, cfg);
            cold.run(y, rxNrConfig::NR2, rate, cfg);
            w += x; c += y;
        }
        // after the warm-up and SpectralNR's 1 s ramp
        const int from = rate * 3 / 2, to = rate * 3;
        const double rw = rmsOf(w, from, to), rc = rmsOf(c, from, to), ra = rmsOf(after, from, to);
        std::printf("NR2 after a TX gap: %.4f (resumed) vs %.4f (cold), input %.4f\n", rw, rc, ra);
        CHECK(rw < 0.5 * ra, "NR2 let the noise through after a TX gap: %.4f of %.4f", rw, ra);
        CHECK(rw <= rc * 1.05, "NR2 resumed worse than a cold start: %.4f vs %.4f", rw, rc);
    }

    // nnrStage (web thread): a Flex that stepped Premium down hands that on
    // when the noise reduction moves after the vote, and choosing a model
    // again starts the ladder over. Its load guard is reported, not checked
    // (it depends on this machine's speed).
    {
        const QString dir = QDir::tempPath() + "/rxnr_test_cfg";
        QDir().mkpath(dir);
        qputenv("WFWEB_CONFIG_DIR", dir.toLocal8Bit());
        const int rate = 48000, blk = 960;
        auto feed = [&](nnrStage& st, int blocks) {
            const QVector<float> v = continuousVoice(blk * blocks, rate);
            for (int i = 0; i < blocks; ++i) {
                QByteArray pcm(blk * 2, 0);
                qint16* s16 = reinterpret_cast<qint16*>(pcm.data());
                for (int k = 0; k < blk; ++k) s16[k] = qint16(v[i * blk + k] * 20000.0f);
                st.process(pcm, rate, true);
            }
        };
        QJsonObject flex{{"nnr", true}, {"nrKind", 0}, {"nnrModel", 1}, {"nnrStepDown", true}};
        nnrStage st;
        st.adopt(flex);
        feed(st, 100);
        CHECK(st.active(), "nnrStage did not start");
        CHECK(st.state().value("nnrModelInUse").toInt() == 0,
              "Premium ran after the vote although the Flex had stepped it down");
        nnrStage fresh;
        flex["nnrStepDown"] = false;
        fresh.adopt(flex);
        feed(fresh, 300);
        std::printf("nnrStage Premium here: model in use %d (%s)\n", fresh.state().value("nnrModelInUse").toInt(),
                    fresh.state().value("nrKind").toInt() == 0 ? "NNR" : "NR2");
        qunsetenv("WFWEB_CONFIG_DIR");
    }

    // the settings round-trip and stay in range
    rxNrConfig c;
#ifdef WFWEB_RN2
    CHECK(c.set("nrKind", 7) && c.kind == rxNrConfig::RN2, "nrKind not clamped: %d", c.kind);
#else
    CHECK(c.set("nrKind", 7) && c.kind == rxNrConfig::NR2, "nrKind allows RN2 without RN2 built: %d", c.kind);
#endif
    CHECK(c.set("nr2Max", 999) && c.nr2Max == 200, "nr2Max not clamped: %d", c.nr2Max);
    CHECK(c.set("rn2Dry", -3) && c.rn2Dry == 0, "rn2Dry not clamped: %d", c.rn2Dry);
    CHECK(!c.set("nope", 1), "an unknown key was taken");
    CHECK(rxNrConfig::isKey("nr2Fill") && !rxNrConfig::isKey("setPTT"), "isKey");

    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
