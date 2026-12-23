#include "ysfprocessor.h"
#include "audio/resampler/speex_resampler.h"
#include "ysf_host.h"
#include "p25_host.h"

#include <QDebug>
#include <QTime>
#include <QTimer>
#include <algorithm>
#include <cmath>
#include <cstring>

// Punch list 100. See ysfprocessor.h.

static const quint32 kModemRate = 8000;
static const int kPrimeSamples = 960;            // 120 ms of speech before playing
static const int kP25Cushion = 480;              // P25 voice comes 180 ms at a time: 60 ms ahead of it
static const int kTxTickMs = 20;
static const int kStatusSamples = 2000;           // status every 250 ms of audio

struct YsfCallbacks {
    static void speech(void *ctx, const int16_t *pcm, size_t n)
    {
        static_cast<YsfProcessor *>(ctx)->addSpeech(pcm, int(n));
    }
    static void p25Speech(void *ctx, const int16_t *pcm, size_t n)
    {
        auto *p = static_cast<YsfProcessor *>(ctx);
        // The next piece is due just as this one has played: without a
        // cushion any lateness of the radio's audio is a gap in a word.
        if (p->rxFifo.isEmpty()) p->rxFifo.fill(0, kP25Cushion);
        p->addSpeech(pcm, int(n));
    }
    static void p25Call(void *ctx, const p25_host_call_t *c, int event)
    {
        static const char *kEv[] = {"start", "update", "end"};
        const QString nac = QString::number(c->nac, 16).toUpper().rightJustified(3, QLatin1Char('0'));
        QJsonObject o;
        o["event"] = QString(kEv[event >= 0 && event <= 2 ? event : 1]);
        o["src"] = double(c->src);
        o["dst"] = double(c->dst);
        o["tg"] = int(c->tgid);
        o["unit"] = c->unit_call;
        o["mode"] = QStringLiteral("p25");
        o["nac"] = nac;
        o["emergency"] = c->emergency;
        o["encrypted"] = c->encrypted;
        o["late"] = c->late;
        o["played"] = c->played;
        o["frames"] = int(c->units);
        o["voice"] = int(c->voice_frames);
        o["bad"] = int(c->bad_frames);
        auto *p = static_cast<YsfProcessor *>(ctx);
        if (event != 1)
            qInfo().noquote() << QString("P25: call %1, NAC %2, %3 %4%5%6, quality %7 %%8")
                                     .arg(QString(kEv[event == 2 ? 2 : 0]), nac, c->unit_call ? QStringLiteral("to radio") : QStringLiteral("talk group"))
                                     .arg(c->unit_call ? c->dst : c->tgid)
                                     .arg(c->encrypted ? QStringLiteral(", encrypted") : QString(), c->played ? QString() : QStringLiteral(", other NAC"))
                                     .arg(p25_host_rx_quality(p->p25))
                                     .arg(event == 2 ? QString(", %1 units, %2 voice frames, %3 bad").arg(c->units).arg(c->voice_frames).arg(c->bad_frames) : QString());
        emit p->callEvent(o);
    }
    static void call(void *ctx, const ysf_host_call_t *c, int event)
    {
        static const char *kDt[] = {"VD1", "DATA", "DN", "VW"};
        static const char *kEv[] = {"start", "update", "end"};
        QJsonObject o;
        o["event"] = QString(kEv[event >= 0 && event <= 2 ? event : 1]);
        o["mode"] = QStringLiteral("ysf");
        o["src"] = QString::fromLatin1(c->src).trimmed();
        o["dest"] = QString::fromLatin1(c->dest).trimmed();
        o["down"] = QString::fromLatin1(c->down).trimmed();
        o["up"] = QString::fromLatin1(c->up).trimmed();
        o["dt"] = QString(kDt[c->dt & 3]);
        o["dgid"] = int(c->dgid);
        o["narrow"] = c->dev == 1;
        o["late"] = c->late;
        o["played"] = c->played;
        o["frames"] = int(c->frames);
        o["voice"] = int(c->voice_blocks);
        o["bad"] = int(c->bad_blocks);
        emit static_cast<YsfProcessor *>(ctx)->callEvent(o);
    }
};

YsfProcessor::YsfProcessor(QObject *parent) : QObject(parent) {}

YsfProcessor::~YsfProcessor()
{
    destroy();
}

void YsfProcessor::addSpeech(const qint16 *pcm, int n)
{
    const int at = rxFifo.size();
    rxFifo.resize(at + n);
    std::memcpy(rxFifo.data() + at, pcm, size_t(n) * sizeof(qint16));
    rxVoice.run(rxFifo.data() + at, n, p25 ? "P25" : "YSF");
    // a stall upstream must not build a backlog: keep the newest 1 s
    if (rxFifo.size() > 8000) rxFifo.remove(0, rxFifo.size() - 8000);
}

bool YsfProcessor::init(quint32 radioSampleRate, bool p25Mode)
{
    destroy();
    radioRate_ = radioSampleRate ? radioSampleRate : 48000;
    static const ysf_host_cbs_t cbs = {&YsfCallbacks::speech, &YsfCallbacks::call};
    static const p25_host_cbs_t p25cbs = {&YsfCallbacks::p25Speech, &YsfCallbacks::p25Call};
    if (p25Mode) p25 = p25_host_create(&p25cbs, this);
    else host = ysf_host_create(&cbs, this);
    if (!host && !p25) {
        qWarning() << "YSF / P25: could not create the station";
        return false;
    }
    if (radioRate_ != kModemRate) {
        int err = 0;
        rxDown = wf_resampler_init(1, radioRate_, kModemRate, 5, &err);
        rxUp = wf_resampler_init(1, kModemRate, radioRate_, 5, &err);
        txDown = wf_resampler_init(1, radioRate_, kModemRate, 5, &err);
        txUp = wf_resampler_init(1, kModemRate, radioRate_, 5, &err);
    }
    if (!txTimer) {
        txTimer = new QTimer(this);
        txTimer->setTimerType(Qt::PreciseTimer);
        connect(txTimer, &QTimer::timeout, this, &YsfProcessor::txTick);
    }
    rxFifo.clear();
    rxPrimed = false;
    rxSamplesIn = 0;
    lastSynced = false;
    lastPolarity = 0;
    enabled_ = true;
    qInfo() << (p25Mode ? "P25: on, radio rate" : "YSF: on, radio rate") << radioRate_;
    return true;
}

void YsfProcessor::cleanup()
{
    destroy();
}

void YsfProcessor::destroy()
{
    enabled_ = false;
    if (txTimer) txTimer->stop();
    txOn = txEnding = false;
    if (host) { ysf_host_destroy(host); host = nullptr; }
    if (p25) { p25_host_destroy(p25); p25 = nullptr; }
    for (SpeexResamplerState **r : {&rxDown, &rxUp, &txDown, &txUp})
        if (*r) { wf_resampler_destroy(*r); *r = nullptr; }
    rxFifo.clear();
}

QByteArray YsfProcessor::resample(SpeexResamplerState *r, const qint16 *in, int n, quint32 from, quint32 to)
{
    if (!r) return QByteArray(reinterpret_cast<const char *>(in), n * int(sizeof(qint16)));
    QVector<float> fin(n);
    for (int i = 0; i < n; i++) fin[i] = in[i] / 32768.0f;
    spx_uint32_t inLen = static_cast<spx_uint32_t>(n);
    spx_uint32_t outLen = static_cast<spx_uint32_t>(n * double(to) / from) + 64;
    QVector<float> fout(static_cast<int>(outLen));
    wf_resampler_process_float(r, 0, fin.data(), &inLen, fout.data(), &outLen);
    QByteArray out(int(outLen) * int(sizeof(qint16)), Qt::Uninitialized);
    qint16 *o = reinterpret_cast<qint16 *>(out.data());
    for (spx_uint32_t i = 0; i < outLen; i++) o[i] = qint16(qBound(-32768, int(fout[int(i)] * 32768.0f), 32767));
    return out;
}

// Near FM's threshold the discriminator clicks: spikes far over the signal,
// which the 8 kHz filter would spread over several symbols. The four levels'
// peaks stay under 2.6 times their mean size (real recordings, unchanged by
// this), so what is over it goes: 21 % damaged voice frames became 12 % on a
// signal 8 dB over the noise.
const qint16 *YsfProcessor::trimClicks(const qint16 *in, int n)
{
    clickBuf.resize(n);
    double sum = 0;
    for (int i = 0; i < n; i++) sum += qAbs(int(in[i]));
    const float mean = float(sum / n);
    const float keep = std::exp(-float(n) / (0.2f * radioRate_));
    clickLevel = qMax(mean, clickLevel * keep + mean * (1 - keep));
    const int top = int(qMin(32767.0f, 2.6f * clickLevel));
    for (int i = 0; i < n; i++) clickBuf[i] = qint16(qBound(-top, int(in[i]), top));
    return clickBuf.constData();
}

void YsfProcessor::processRx(audioPacket audio)
{
    if (!enabled_ || (!host && !p25)) return;
    const int n = audio.data.size() / int(sizeof(qint16));
    if (n <= 0) return;
    const qint16 *in = reinterpret_cast<const qint16 *>(audio.data.constData());
    if (p25) in = trimClicks(in, n);
    const QByteArray m = resample(rxDown, in, n, radioRate_, kModemRate);
    const int m8 = m.size() / int(sizeof(qint16));
    // Our own transmission is not decoded (a rig's monitor would loop it back).
    if (txOn) { }
    else if (p25) p25_host_rx(p25, reinterpret_cast<const int16_t *>(m.constData()), size_t(m8));
    else ysf_host_rx(host, reinterpret_cast<const int16_t *>(m.constData()), size_t(m8));

    // As much speech out as discriminator audio came in, so the browser's
    // stream stays continuous: silence between calls, primed with 120 ms.
    QVector<qint16> out(m8, 0);
    if (!rxPrimed && rxFifo.size() >= kPrimeSamples) rxPrimed = true;
    if (rxPrimed) {
        const int take = qMin(m8, rxFifo.size());
        std::memcpy(out.data(), rxFifo.constData(), size_t(take) * sizeof(qint16));
        rxFifo.remove(0, take);
        if (take < m8) rxPrimed = false;           // ran dry: prime again
    }
    audioPacket pkt;
    pkt.data = resample(rxUp, out.constData(), m8, kModemRate, radioRate_);
    pkt.time = QTime::currentTime();
    pkt.seq = audio.seq;
    pkt.sent = 0;
    pkt.volume = audio.volume;
    emit rxReady(pkt);

    rxSamplesIn += m8;
    const bool synced = p25 ? p25_host_rx_synced(p25) : ysf_host_rx_synced(host);
    const int pol = p25 ? p25_host_rx_polarity(p25) : ysf_host_rx_polarity(host);
    if (pol != lastPolarity && pol != 0)
        qInfo().noquote() << (p25 ? "P25:" : "YSF:") << "the radio's receive audio is" << (pol < 0 ? "inverted" : "upright")
                          << "(found on the frame syncs)";
    if (rxSamplesIn >= kStatusSamples || synced != lastSynced || pol != lastPolarity) {
        rxSamplesIn = 0;
        lastSynced = synced;
        lastPolarity = pol;
        emit status(synced, !synced ? 0 : p25 ? p25_host_rx_quality(p25) : ysf_host_rx_quality(host), pol);
    }
}

void YsfProcessor::processTx(audioPacket audio)
{
    if (!enabled_ || (!host && !p25) || !txOn || txEnding) return;
    const int n = audio.data.size() / int(sizeof(qint16));
    if (n <= 0) return;
    QByteArray s = resample(txDown, reinterpret_cast<const qint16 *>(audio.data.constData()), n, radioRate_, kModemRate);
    txVoice.run(reinterpret_cast<qint16 *>(s.data()), s.size() / int(sizeof(qint16)), p25 ? "P25" : "YSF");
    const int16_t *pcm = reinterpret_cast<const int16_t *>(s.constData());
    const size_t len = size_t(s.size() / int(sizeof(qint16)));
    if (p25) p25_host_tx_speech(p25, pcm, len);
    else ysf_host_tx_speech(host, pcm, len);
}

// Speech levelled to peaks near -6 dBFS, both ways.
// TX: the page captures the mic with the browser's AGC off (right for the other
// digital modes); a laptop mic then gave the encoder speech peaking at -35 to
// -40 dBFS (the user's log, 2026-12-02), and the far end heard it weak and thin.
// RX: IMBE (VW) decodes at the level the far end's mic gave it, and neither VOL
// (unity at most, in the browser) nor AF (on a Flex the slice level, which only
// feeds the demodulator) could bring a quiet caller up (the user, 2026-12-04).
// The AMBE+2 path has its own gain in ysf_host; this one leaves it near unity.
// The gain falls at once on a louder peak, rises slowly (no pumping between
// words), never above +30 dB, and not at all while the input peaks under
// -46 dBFS (pauses keep their noise where it was). No sample clips.
void YsfProcessor::VoiceLeveller::run(qint16 *pcm, int n, const char *mode)
{
    static const float kTarget = 16384.0f;                    // -6 dBFS
    static const float kMaxGain = 31.6f;                      // +30 dB
    static const float kGate = 164.0f;                        // -46 dBFS (laptop-mic hiss peaks ~-50)
    static const float kRelease = std::exp(-1.0f / (0.3f * kModemRate));   // peak follower, 300 ms
    static const float kRise = 1.0f - std::exp(-1.0f / (1.0f * kModemRate)); // gain up, 1 s
    for (int i = 0; i < n; ++i) {
        const float x = float(pcm[i]);
        const float a = std::fabs(x);
        env = a > env ? a : env * kRelease;
        if (env > kGate) {
            const float want = std::min(kMaxGain, kTarget / env);
            if (want < gain) gain = want;                     // down at once
            else gain += (want - gain) * kRise;               // up slowly
        }
        float y = x * gain;
        if (y > 32000.0f) y = 32000.0f;
        if (y < -32000.0f) y = -32000.0f;
        pcm[i] = qint16(y);
        inPeak = std::max(inPeak, a);
        outPeak = std::max(outPeak, std::fabs(y));
    }
    samples += n;
    if (samples >= 5 * int(kModemRate)) {
        auto db = [](float v) { return v > 0 ? 20.0f * std::log10(v / 32768.0f) : -99.0f; };
        qInfo().noquote() << QString("%1: %2 voice (last 5 s) in peak %3 dBFS, gain %4 dB, out peak %5 dBFS")
                                 .arg(QLatin1String(mode), QLatin1String(what))
                                 .arg(double(db(inPeak)), 0, 'f', 1)
                                 .arg(double(20.0f * std::log10(gain)), 0, 'f', 1)
                                 .arg(double(db(outPeak)), 0, 'f', 1);
        samples = 0;
        inPeak = outPeak = 0;
    }
}

void YsfProcessor::rxReset()
{
    if (p25) p25_host_rx_reset(p25);
    if (host) ysf_host_rx_reset(host);
}

void YsfProcessor::txStart()
{
    txVoice.env = 0;
    txVoice.samples = 0;
    txVoice.inPeak = txVoice.outPeak = 0;
    txOn = true;
    txEnding = false;
    txSent = 0;
    txClock.start();
    txTick();                                     // the header goes now
    txTimer->start(kTxTickMs);
}

void YsfProcessor::txBegin(QJsonObject cfg)
{
    if (!enabled_) return;
    if (p25) {
        p25_host_txcfg_t c;
        std::memset(&c, 0, sizeof c);
        c.nac = uint16_t(cfg["p25Nac"].toInt());
        c.tgid = uint16_t(cfg["p25Tg"].toInt());
        c.src = uint32_t(cfg["p25Id"].toInt());
        // 1800 Hz for the outer symbols: YSF's 1536 was measured on the
        // Flex as 2550 Hz where 2700 is nominal, so 1536 * 2700 / 2550. The
        // peaks between symbols reach 0.84 of full scale.
        c.gain_q8 = 1627;
        c.invert = cfg["invert"].toBool();
        rxReset();
        p25_host_tx_begin(p25, &c);
        txStart();
        qInfo().noquote() << QString("P25: TX begin, NAC %1, talk group %2%3")
                                 .arg(QString::number(c.nac, 16).toUpper().rightJustified(3, QLatin1Char('0')))
                                 .arg(c.tgid).arg(c.invert ? QStringLiteral(", inverted") : QString());
        return;
    }
    if (!host) return;
    ysf_host_txcfg_t c;
    std::memset(&c, 0, sizeof c);
    const QByteArray src = cfg["src"].toString().toUpper().left(YSF_HOST_CALL_LEN - 1).toLatin1();
    const QByteArray dest = cfg["dest"].toString().toUpper().left(YSF_HOST_CALL_LEN - 1).toLatin1();
    std::memcpy(c.src, src.constData(), size_t(src.size()));
    std::memcpy(c.dest, dest.constData(), size_t(dest.size()));
    c.dgid = uint8_t(qBound(0, cfg["dgid"].toInt(), 126));
    c.narrow = cfg["narrow"].toBool();
    // Fixed deviation, +-2.55 kHz outer wide (half narrow): the voice is
    // levelled before the encoder and the Flex MIC level held at unity while
    // YSF is on, so nothing upstream changes it. A TX level slider (25-200 %)
    // only let it be set wrong: above ~115 % the outer symbols clipped.
    c.gain_q8 = 1536;
    c.invert = cfg["invert"].toBool();
    ysf_host_rx_reset(host);
    ysf_host_tx_begin(host, &c);
    txStart();
    qInfo().noquote() << QString("YSF: TX begin, %1 to %2, DG-ID %3, %4%5")
                             .arg(QString::fromLatin1(src), dest.isEmpty() ? QStringLiteral("CQ") : QString::fromLatin1(dest))
                             .arg(c.dgid).arg(c.narrow ? "narrow" : "wide")
                             .arg(c.invert ? QStringLiteral(", inverted") : QString());
}

void YsfProcessor::txEnd()
{
    if (!txOn || txEnding) return;
    txEnding = true;
    if (p25) p25_host_tx_end(p25);
    if (host) ysf_host_tx_end(host);
}

void YsfProcessor::txAbort()
{
    if (!txOn) return;
    txOn = txEnding = false;
    if (txTimer) txTimer->stop();
    if (p25) p25_host_tx_end(p25);
    if (host) ysf_host_tx_end(host);
    rxReset();
    qInfo() << (p25 ? "P25: TX aborted" : "YSF: TX aborted");
}

void YsfProcessor::txTick()
{
    if (!txOn || (!host && !p25)) return;
    // Paced by elapsed time, not by tick count: a late tick sends what is due.
    // 40 ms ahead, so the radio's audio path never runs dry between ticks.
    const qint64 due = (txClock.elapsed() + 40) * qint64(kModemRate) / 1000 - txSent;
    if (due <= 0) return;
    QVector<int16_t> buf(static_cast<int>(due));
    const size_t got = p25 ? p25_host_tx_pull(p25, buf.data(), size_t(due)) : ysf_host_tx_pull(host, buf.data(), size_t(due));
    txSent += qint64(got);
    if (got > 0) {
        audioPacket pkt;
        pkt.data = resample(txUp, reinterpret_cast<const qint16 *>(buf.constData()), int(got), kModemRate, radioRate_);
        pkt.time = QTime::currentTime();
        pkt.sent = 0;
        pkt.volume = 1.0;
        emit txReady(pkt);
    }
    if (got < size_t(due)) {                       // the terminator is out
        txTimer->stop();
        txOn = txEnding = false;
        rxReset();
        if (p25) qInfo() << "P25: TX finished, filler frames" << p25_host_tx_filler(p25);
        else qInfo() << "YSF: TX finished, filler blocks" << ysf_host_tx_filler(host);
        emit txFinished();
    }
}

void YsfProcessor::setRxDgid(int dgid)
{
    if (host) ysf_host_set_rx_dgid(host, uint8_t(qBound(0, dgid, 126)));
}

void YsfProcessor::setRxNac(int nac)
{
    if (p25) p25_host_set_rx_nac(p25, uint16_t(qBound(0, nac, 0xFFF)));
}

void YsfProcessor::setRxPolarity(int pol)
{
    if (host && pol) ysf_host_set_rx_polarity(host, pol);
}
