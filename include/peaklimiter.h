#ifndef PEAKLIMITER_H
#define PEAKLIMITER_H

// Peak limiter that looks ahead: the audio comes out 5 ms late, and the gain
// is already down, on a 5 ms ramp, when a peak arrives. One that cuts at the
// peak itself makes a click of every peak it catches: loud FT8, a peak every
// 30 ms, crackled. The gain comes back at 20 dB/s. Below the ceiling the audio
// is untouched (only late). No Qt.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

class PeakLimiter {
public:
    explicit PeakLimiter(int rate = 48000, double ceiling = 32767.0 * 0.89125)
        : n_(std::max(2, rate / 200)), ceil_(ceiling), rec_(std::pow(10.0, 1.0 / rate)),
          audio_(size_t(n_), 0.0), held_(size_t(n_), 1.0), qv_(size_t(n_)), qt_(size_t(n_)), sum_(n_) {}

    int delay() const { return n_ - 1; }
    double gain() const { return sum_ / n_; }

    // One sample in, the one delay() before it out, never over the ceiling.
    double process(double x)
    {
        const double a = std::fabs(x);
        const double need = a > ceil_ ? ceil_ / a : 1.0;
        // The least gain any of the last n_ samples needs (monotonic queue).
        while (qn_ > 0 && qv_[size_t((qh_ + qn_ - 1) % n_)] >= need) --qn_;
        if (qn_ > 0 && t_ - qt_[size_t(qh_)] >= n_) { qh_ = (qh_ + 1) % n_; --qn_; }
        qv_[size_t((qh_ + qn_) % n_)] = need;
        qt_[size_t((qh_ + qn_) % n_)] = t_;
        ++qn_;
        g_ = std::min(qv_[size_t(qh_)], g_ * rec_);
        // Averaged over the same stretch: a ramp, there in time for the peak.
        sum_ += g_ - held_[size_t(at_)];
        held_[size_t(at_)] = g_;
        audio_[size_t(at_)] = x;
        at_ = (at_ + 1) % n_;
        if (at_ == 0) {                      // no rounding error builds up
            sum_ = 0.0;
            for (double h : held_) sum_ += h;
        }
        ++t_;
        const double y = audio_[size_t(at_)] * (sum_ / n_);
        return std::max(-ceil_, std::min(ceil_, y));
    }

private:
    int n_;
    double ceil_, rec_, g_ = 1.0;
    std::vector<double> audio_, held_, qv_;
    std::vector<int64_t> qt_;
    double sum_;
    int qh_ = 0, qn_ = 0, at_ = 0;
    int64_t t_ = 0;
};

#endif
