// VoiceLeveller (include/voiceleveller.h) on a speech-like signal: bursts of
// a 150 Hz buzz with pauses of room noise between them.
#include "voiceleveller.h"
#include <cstdio>
#include <vector>

static int failures = 0;
static void check(bool ok, const char *what, double a, double b)
{
    std::printf("%s %s: %.1f (limit %.1f)\n", ok ? "ok  " : "FAIL", what, a, b);
    if (!ok) ++failures;
}
static const int kFs = 8000;
static unsigned rnd = 1;
static double noise() { rnd = rnd * 1103515245u + 12345u; return ((rnd >> 16) & 0x7fff) / 16384.0 - 1.0; }

// talk(seconds, rms dBFS): 300 ms words, 150 ms pauses with noise near -62 dBFS
static void talk(std::vector<int16_t> &v, double secs, double db)
{
    const double amp = 32768 * std::pow(10.0, db / 20) / 0.72;
    for (int i = 0; i < int(secs * kFs); ++i) {
        const int p = i % 3600;
        double y = noise() * 45;
        if (p < 2400) {
            double q = 0;
            for (int h = 1; h < 12; ++h) q += std::sin(2 * M_PI * 150 * h * i / kFs) / h;
            y += amp * q * (1 - std::fabs(p - 1200) / 2400.0);
        }
        v.push_back(int16_t(std::max(-32000.0, std::min(32000.0, y))));
    }
}
static double rms(const std::vector<int16_t> &v, double from, double to)   // seconds
{
    double p = 0;
    const int a = int(from * kFs), b = int(to * kFs);
    for (int i = a; i < b; ++i) p += double(v[i]) * v[i];
    return 10 * std::log10(p / (b - a) / 1073741824.0 + 1e-10);
}
static std::vector<int16_t> run(std::vector<int16_t> v)
{
    VoiceLeveller l;
    for (size_t i = 0; i < v.size(); i += 133) l.run(v.data() + i, int(std::min<size_t>(133, v.size() - i)));
    return v;
}

int main()
{
    // quiet, loud and in between end up alike
    std::vector<int16_t> v;
    for (double db : {-35.0, -15.0, -25.0}) talk(v, 4.5, db);
    const auto y = run(v);
    const double a = rms(y, 1.8, 4.5), b = rms(y, 6.3, 9.0), c = rms(y, 10.8, 13.5);
    const double hi = std::max(a, std::max(b, c)), lo = std::min(a, std::min(b, c));
    check(hi - lo < 2.0, "level apart over 20 dB of mic level", hi - lo, 2.0);
    check(hi < -18 && lo > -26, "speech level", lo, -26);

    // a pop on the mic leaves the words after it alone
    std::vector<int16_t> w;
    talk(w, 9.0, -28);
    const auto plain = run(w);
    for (int i = 0; i < 480; ++i) w[4 * kFs + i] = int16_t(30000 * std::sin(2 * M_PI * 60 * i / kFs));
    const auto popped = run(w);
    const double drop = rms(plain, 4.15, 5.0) - rms(popped, 4.15, 5.0);
    check(drop < 2.0, "words after a pop turned down by", drop, 2.0);
    int peak = 0;
    for (int16_t s : popped) peak = std::max(peak, std::abs(int(s)));
    check(peak <= 23300, "peak", peak, 23300);

    // a long pause does not turn the room up
    std::vector<int16_t> p;
    talk(p, 5.4, -22);
    for (int i = 0; i < 10 * kFs; ++i) p.push_back(int16_t(noise() * 45));
    const auto q = run(p);
    const double up = rms(q, 14, 15) - rms(p, 14, 15), speech = rms(q, 3.6, 5.4) - rms(p, 3.6, 5.4);
    check(up < speech + 1.0, "gain on the room after 10 s", up, speech + 1.0);

    // the bass cut: deep bass well down, the voice band alone
    auto cut = [](double hz) {
        std::vector<int16_t> t;
        for (int i = 0; i < kFs; ++i) t.push_back(int16_t(8000 * std::sin(2 * M_PI * hz * i / kFs)));
        auto o = t;
        VoiceBassCut().run(o.data(), int(o.size()));
        return rms(o, 0.2, 1.0) - rms(t, 0.2, 1.0);
    };
    check(cut(100) < -14, "at 100 Hz", cut(100), -14);
    check(std::fabs(cut(250) + 3) < 0.3, "at 250 Hz", cut(250), -3);
    check(cut(500) > -0.5, "at 500 Hz", cut(500), -0.5);
    check(std::fabs(cut(2000)) < 0.1, "at 2 kHz", cut(2000), 0.1);
    return failures;
}
