// Noise reduction on the voted audio: FlexWeb's NNR (WDSP neural, Standard /
// Premium) and NR2 (spectral), its own code compiled from where it is
// (src/rxnr.cpp and what that needs). It runs after the vote, so the voter
// compares plain audio, as FlexWeb does on a Flex.
//
// On a thread of its own: NNR Premium can take most of a processor, and the
// vote's 10 ms clock must never wait for it. The overload ladder is
// FlexWeb's (flexRxDsp), without the radio: Premium that cannot keep up
// steps down to Standard, Standard that cannot hands over to NR2, and only
// far behind does the audio pass through as it is. NNR runs at 48 kHz (it
// needs a multiple of 16 kHz), so the audio is taken up from the vote's
// 24 kHz and back.
#pragma once

#include "rxnr.h"

#include <QByteArray>
#include <QObject>

struct SpeexResamplerState_;

class NrWorker : public QObject
{
    Q_OBJECT
public:
    explicit NrWorker(int rate, QObject *parent = nullptr);
    ~NrWorker() override;

    static constexpr int kNrRate = 48000;
    static constexpr qint64 kBehindMs = 200, kBypassMs = 600, kCaughtUpMs = 50;
    static constexpr qint64 kWaitMs = 60000, kWaitMaxMs = 600000;

    // All on the worker's thread (posted by VoteEngine).
    void process(QByteArray pcm, qint64 queuedAtMs);
    void applySettings(rxNrConfig cfg);
    void reset();                      // listening stopped: nothing of the old audio is kept

signals:
    void audio(QByteArray pcm);
    // On change, and every 2 s while it runs: what is really running.
    // kind -1 = off; note: "" or "standard" (Premium stepped down), "nr2"
    // (NNR handed over), "pass" (too far behind), "failed".
    void state(int kind, int model, int delayMs, QString note, int loadPct);

private:
    void say(qint64 now, bool force);

    int rate_;
    rxNrConfig cfg_;
    rxNrChain chain_;
    SpeexResamplerState_ *up_ = nullptr, *down_ = nullptr;
    bool used_ = false;                // switched on once: the 48 kHz path stays, so on / off never jumps
    double load_ = 0.0;                // processor time per second of audio
    bool stepped_ = false, nr2_ = false, bypass_ = false, failed_ = false;
    qint64 steppedAt_ = 0, stepUpAt_ = 0, stepWait_ = kWaitMs;
    qint64 nr2At_ = 0, nr2EndAt_ = 0, nr2Wait_ = kWaitMs;
    qint64 runningSince_ = 0, saidAt_ = 0, logAt_ = 0;
    double premiumLoad_ = 0.0, winProc_ = 0.0, winAudio_ = 0.0;
    int lastKind_ = -2, lastModel_ = -1, lastDelay_ = -1;
    QString lastNote_;
};
