#ifndef VOICELEVELLER_H
#define VOICELEVELLER_H

// Holds speech at one loudness: the voice into the YSF / P25 encoder, and the
// decoded voice out (it comes at the far end's mic level). 8 kHz, 16 bit.
//
// The gain follows the speech's own level, 20 ms at a time: a pause or room
// noise does not move it, and a pop or a knock on the mic counts for little.
// The one before followed the peaks, so each "P" took the voice after it down
// by 10 dB for a second (a station told the user their level was uneven,
// 2026-12-23). Peaks are held by a limiter of their own, 5 ms ahead.
#include <algorithm>
#include <cmath>
#include <cstdint>

// The microphone's deep bass out, as a handheld does it: 12 dB / octave under
// 250 Hz. Close to a mic it was 10 dB over other voices. A higher cut makes
// the encoder miss the pitch of some voices.
class VoiceBassCut
{
public:
    void run(int16_t *pcm, int n)
    {
        // Butterworth high-pass, 2nd order, 250 Hz at 8 kHz
        for (int i = 0; i < n; ++i) {
            const double x = pcm[i];
            const double y = 0.87033078 * (x - 2 * x1_ + x2_) + 1.72377617 * y1_ - 0.75754694 * y2_;
            x2_ = x1_; x1_ = x;
            y2_ = y1_; y1_ = y;
            pcm[i] = int16_t(std::max(-32768.0, std::min(32767.0, y)));
        }
    }

private:
    double x1_ = 0, x2_ = 0, y1_ = 0, y2_ = 0;
};

class VoiceLeveller
{
public:
    float gainDb() const { return gain_; }
    // Another voice may come now: find its level at once.
    void newVoice() { heard_ = 0; }

    void run(int16_t *pcm, int n)
    {
        for (int i = 0; i < n; ++i) {
            const float x = pcm[i];
            power_ += x * x;
            if (++count_ == kFrame) {
                frame(10.0f * std::log10(power_ / kFrame / 1073741824.0f + 1e-10f));
                power_ = 0;
                count_ = 0;
            }
            lin_ += (std::pow(10.0f, gain_ / 20.0f) - lin_) * 0.005f;     // 25 ms
            const float y = delay_[at_];
            delay_[at_] = x * lin_;
            need_[at_] = std::min(1.0f, kLimit / std::max(1.0f, std::fabs(x * lin_)));
            float m = 1.0f;
            for (float v : need_) m = std::min(m, v);
            hold_ = m < hold_ ? m : hold_ + (m - hold_) * 0.0025f;        // back in 50 ms
            soft_[at_] = hold_;
            at_ = (at_ + 1) % kAhead;
            float s = 0;
            for (float v : soft_) s += v;
            pcm[i] = int16_t(y * s / kAhead);
        }
    }

private:
    static constexpr int kFrame = 160;
    static constexpr int kAhead = 40;
    static constexpr float kLimit = 23197.0f;       // -3 dBFS

    void frame(float db)
    {
        floor_ = db < floor_ ? db : std::min(db, floor_ + 0.06f);         // the room: up 3 dB/s
        if (db < -55.0f || db < floor_ + 10.0f) return;                   // a pause
        const float d = std::min(db - level_, heard_ < 5 ? 60.0f : 9.0f); // a pop counts little
        ++heard_;
        if (heard_ > 5 && d < -20.0f) level_ -= 0.3f;                     // far down: 15 dB/s
        else level_ += d * std::max(1.0f / std::min(heard_, 1000), d > 0 ? 0.1f : 0.08f);
        gain_ = std::max(-20.0f, std::min(30.0f, -20.0f - level_));       // speech at -20 dBFS rms
    }

    float level_ = -34.0f, floor_ = -60.0f, gain_ = 0, lin_ = 1.0f, hold_ = 1.0f, power_ = 0;
    int heard_ = 0, count_ = 0, at_ = 0;
    float delay_[kAhead] = {}, need_[kAhead] = {}, soft_[kAhead] = {};
};

#endif
