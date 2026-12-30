// Load of the receive noise reducer: processing time over the audio it covered.
// A running mean at first, then a slow average, and "known" only after two
// seconds of audio: the first block after an over carries the model's cold
// start (171 % of real time for one block, 52 % on average) and must not
// decide which model this computer can run (1.0.343).
#ifndef RXLOAD_H
#define RXLOAD_H

class rxLoad
{
public:
    static constexpr double kKnownSec = 2.0;

    void reset() { proc = audio = ema = 0.0; }
    void add(double procSec, double audioSec)
    {
        if (audioSec <= 0.0) return;
        proc += procSec;
        audio += audioSec;
        ema = audio < kKnownSec ? proc / audio : ema * 0.95 + (procSec / audioSec) * 0.05;
    }
    bool known() const { return audio >= kKnownSec; }
    double value() const { return ema; }

private:
    double proc = 0.0, audio = 0.0, ema = 0.0;
};

#endif // RXLOAD_H
