#include "nrworker.h"

#include "resampler/speex_resampler.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QVector>
#include <QtEndian>
#include <cmath>

Q_DECLARE_LOGGING_CATEGORY(logVoter)

NrWorker::NrWorker(int rate, QObject *parent) : QObject(parent), rate_(rate)
{
    int err = 0;
    up_ = wf_resampler_init(1, static_cast<spx_uint32_t>(rate_), static_cast<spx_uint32_t>(kNrRate), 5, &err);
    down_ = wf_resampler_init(1, static_cast<spx_uint32_t>(kNrRate), static_cast<spx_uint32_t>(rate_), 5, &err);
}

NrWorker::~NrWorker()
{
    if (up_) wf_resampler_destroy(up_);
    if (down_) wf_resampler_destroy(down_);
}

void NrWorker::applySettings(rxNrConfig cfg)
{
    const bool again = cfg.on && (!cfg_.on || cfg.kind != cfg_.kind || cfg.model != cfg_.model);
    cfg_ = cfg;
    if (again) {                        // asked for again: every rung is tried afresh
        stepped_ = nr2_ = failed_ = false;
        premiumLoad_ = 0.0;
        stepWait_ = nr2Wait_ = kWaitMs;
        chain_.setNnrStepDown(false);
    }
    chain_.applyConfig(cfg_);
}

void NrWorker::reset()
{
    chain_.reset();
    bypass_ = false;
    load_ = 0.0;
    runningSince_ = QDateTime::currentMSecsSinceEpoch();
    if (up_) wf_resampler_reset_mem(up_);
    if (down_) wf_resampler_reset_mem(down_);
}

void NrWorker::say(qint64 now, bool force)
{
    const int kind = chain_.current() ? chain_.kind() : -1;
    const int model = chain_.nnrModelInUse();
    const int delay = chain_.current() ? chain_.current()->delayMs() : 0;
    const QString note = failed_ ? QStringLiteral("failed") : bypass_ ? QStringLiteral("pass")
                       : (nr2_ && kind == rxNrConfig::NR2) ? QStringLiteral("nr2")
                       : (stepped_ && kind == rxNrConfig::NNR) ? QStringLiteral("standard") : QString();
    const bool changed = kind != lastKind_ || model != lastModel_ || delay != lastDelay_ || note != lastNote_;
    if (!changed && !(force && kind >= 0 && now - saidAt_ >= 2000)) return;
    lastKind_ = kind; lastModel_ = model; lastDelay_ = delay; lastNote_ = note;
    saidAt_ = now;
    emit state(kind, model, delay, note, int(std::lround(100.0 * load_)));
}

void NrWorker::process(QByteArray pcm, qint64 queuedAtMs)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!cfg_.on && !used_) { emit audio(pcm); return; }     // never switched on: untouched
    if (cfg_.on && !used_) {
        used_ = true;
        runningSince_ = now;
    }
    const int n = pcm.size() / 2;
    if (n <= 0 || !up_ || !down_) { emit audio(pcm); return; }

    // 24 kHz -> 48 kHz
    QVector<float> in(n);
    const auto *src = reinterpret_cast<const qint16 *>(pcm.constData());
    for (int i = 0; i < n; ++i) in[i] = float(qFromLittleEndian<qint16>(src[i])) / 32768.0f;
    QVector<float> x(n * kNrRate / rate_ + 32);
    spx_uint32_t inLen = static_cast<spx_uint32_t>(n), outLen = static_cast<spx_uint32_t>(x.size());
    wf_resampler_process_float(up_, 0, in.constData(), &inLen, x.data(), &outLen);
    x.resize(int(outLen));

    const int want = !cfg_.on || failed_ ? -1
                   : (cfg_.kind == rxNrConfig::NNR && nr2_) ? int(rxNrConfig::NR2) : cfg_.kind;
    const qint64 behind = now - queuedAtMs;
    const double blockSec = double(x.size()) / kNrRate;

    if (chain_.current() && want >= 0 && want == chain_.kind()) {
        const bool nnr = want == rxNrConfig::NNR;
        // 1. Premium that cannot keep up steps down to Standard ...
        if (nnr && !stepped_ && cfg_.model == 1 && chain_.nnrModelInUse() == 1
            && (load_ > 0.85 || (behind > kBehindMs && load_ > 0.70))) {
            if (stepUpAt_ && now - stepUpAt_ < 120000) stepWait_ = qMin(stepWait_ * 2, kWaitMaxMs);
            else if (stepUpAt_ && now - stepUpAt_ > 600000) stepWait_ = kWaitMs;
            stepped_ = true;
            steppedAt_ = now;
            premiumLoad_ = qMax(premiumLoad_, load_);
            const int pct = int(std::lround(100.0 * load_));
            chain_.setNnrStepDown(true);
            load_ = 0.0;
            if (premiumLoad_ >= 1.0)
                qCWarning(logVoter).noquote() << QStringLiteral("Noise reduction: NNR Premium needs %1 % of real time on this computer - staying on Standard (choose Premium again to retry)").arg(pct);
            else
                qCWarning(logVoter).noquote() << QStringLiteral("Noise reduction: NNR Premium too slow on this computer (%1 % of real time) - using Standard; Premium again in %2 s if there is room").arg(pct).arg(stepWait_ / 1000);
        }
        // ... and goes back up after a stable wait with room to spare.
        if (nnr && stepped_ && cfg_.model == 1 && now - steppedAt_ >= stepWait_ && premiumLoad_ < 1.0
            && now - runningSince_ > 10000 && load_ > 0.0 && load_ < 0.35 && behind < kCaughtUpMs) {
            stepped_ = false;
            stepUpAt_ = now;
            chain_.setNnrStepDown(false);
            load_ = 0.0;
            qCInfo(logVoter).noquote() << "Noise reduction: NNR back to Premium";
        }
        // 2. Standard that cannot keep up either: NR2 takes over.
        if (nnr && chain_.nnrModelInUse() == 0 && now - runningSince_ > 3000 && behind > kBehindMs && load_ > 0.70) {
            if (nr2EndAt_ && now - nr2EndAt_ < 120000) nr2Wait_ = qMin(nr2Wait_ * 2, kWaitMaxMs);
            else if (nr2EndAt_ && now - nr2EndAt_ > 600000) nr2Wait_ = kWaitMs;
            nr2_ = true;
            nr2At_ = now;
            qCWarning(logVoter).noquote() << QStringLiteral("Noise reduction: NNR Standard using %1 % of real time - NR2 takes over, NNR again in %2 s").arg(int(std::lround(100.0 * load_))).arg(nr2Wait_ / 1000);
        }
        if (want == rxNrConfig::NR2 && nr2_ && now - nr2At_ >= nr2Wait_ && behind < kCaughtUpMs) {
            nr2_ = false;
            nr2EndAt_ = now;
            qCInfo(logVoter).noquote() << "Noise reduction: NR2 hands back to NNR";
        }
        // 3. Far behind: the audio passes through as it is until it has caught up.
        if (!bypass_ && behind > kBypassMs) {
            bypass_ = true;
            qCWarning(logVoter).noquote() << QStringLiteral("Noise reduction: %1 %2 ms behind - the audio is passed through until it catches up").arg(rxNr::name(want)).arg(behind);
        } else if (bypass_ && behind < kCaughtUpMs) {
            bypass_ = false;
            chain_.reset();              // runs unheard for its latency, then fades in
            runningSince_ = now;
            qCInfo(logVoter).noquote() << QStringLiteral("Noise reduction: %1 caught up").arg(rxNr::name(want));
        }
        if (!bypass_) {
            QElapsedTimer t;
            t.start();
            chain_.run(x, want, kNrRate, cfg_);
            const double sec = t.nsecsElapsed() / 1e9;
            if (blockSec > 0.0) {
                const double l = sec / blockSec;
                load_ = load_ == 0.0 ? l : load_ * 0.95 + l * 0.05;
                winProc_ += sec;
                winAudio_ += blockSec;
            }
        }
    } else {
        // Starting, another kind, or off: the chain crossfades.
        const int was = chain_.current() ? chain_.kind() : -1;
        chain_.run(x, want, kNrRate, cfg_);
        bypass_ = false;
        load_ = 0.0;
        runningSince_ = now;
        if (want >= 0 && chain_.failed() && !chain_.current()) {
            failed_ = true;
            qCWarning(logVoter).noquote() << QStringLiteral("Noise reduction: %1 could not start").arg(rxNr::name(want));
        }
        const int is = chain_.current() ? chain_.kind() : -1;
        if (is != was && is >= 0)
            qCInfo(logVoter).noquote() << QStringLiteral("Noise reduction: %1 on%2, delay %3 ms")
                .arg(rxNr::name(is)).arg(is == rxNrConfig::NNR ? (chain_.nnrModelInUse() ? ", model Premium" : ", model Standard") : "")
                .arg(chain_.current()->delayMs());
        else if (is != was) qCInfo(logVoter).noquote() << "Noise reduction: off";
    }
    if (now - logAt_ >= 60000) {         // once a minute while it runs: what it costs
        if (winAudio_ > 0.0 && chain_.current())
            qCInfo(logVoter).noquote() << QStringLiteral("Noise reduction: %1 load %2 % of real time").arg(rxNr::name(chain_.kind())).arg(int(std::lround(100.0 * winProc_ / winAudio_)));
        logAt_ = now;
        winProc_ = winAudio_ = 0.0;
    }
    say(now, true);

    // 48 kHz -> 24 kHz
    QVector<float> y(x.size() * rate_ / kNrRate + 32);
    inLen = static_cast<spx_uint32_t>(x.size());
    outLen = static_cast<spx_uint32_t>(y.size());
    wf_resampler_process_float(down_, 0, x.constData(), &inLen, y.data(), &outLen);
    QByteArray out(int(outLen) * 2, Qt::Uninitialized);
    auto *dst = reinterpret_cast<qint16 *>(out.data());
    for (int i = 0; i < int(outLen); ++i)
        dst[i] = qToLittleEndian<qint16>(qint16(std::lround(qBound(-1.0f, y[i], 1.0f) * 32767.0f)));
    emit audio(out);
}
