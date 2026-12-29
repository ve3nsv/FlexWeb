#include "rxsource.h"

#include "resampler/speex_resampler.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>
#include <cmath>

Q_DECLARE_LOGGING_CATEGORY(logVoter)

QString RxSource::stateName() const
{
    switch (state()) {
    case RemoteRx::Idle: return QStringLiteral("off");
    case RemoteRx::Connecting: return QStringLiteral("connecting");
    case RemoteRx::Listening: return QStringLiteral("listening");
    case RemoteRx::Waiting: return QStringLiteral("waiting");
    case RemoteRx::Failed: return QStringLiteral("failed");
    }
    return QString();
}

RxSource *RxSource::create(const QString &kind, QNetworkAccessManager *, QObject *parent)
{
    if (kind == QLatin1String("owrx")) return new OwrxSource(parent);
    return new KiwiUberSource(parent);
}

KiwiUberSource::KiwiUberSource(QObject *parent) : RxSource(parent)
{
    connect(&rx_, &RemoteRx::audio, this, &RxSource::audio);
    connect(&rx_, &RemoteRx::stateChanged, this, &RxSource::stateChanged);
    connect(&rx_, &RemoteRx::level, this, &RxSource::level);
}

// ---- ADPCM ----

namespace {
const int kIndex[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
const int kStep[89] = { 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
const int kRetryMs = 30000;        // never sooner: OpenWebRX+ bans fast reconnects
const int kLongRetryMs = 30 * 60000;
}

// As openwebrx's AudioEngine.js ImaAdpcmCodec (decodeNibble / decodeWithSync).
qint16 OwrxAdpcm::nibble(int nb)
{
    stepIndex_ = qBound(0, stepIndex_ + kIndex[nb], 88);
    int diff = step_ >> 3;
    if (nb & 1) diff += step_ >> 2;
    if (nb & 2) diff += step_ >> 1;
    if (nb & 4) diff += step_;
    if (nb & 8) diff = -diff;
    predictor_ = qBound(-32768, predictor_ + diff, 32767);
    step_ = kStep[stepIndex_];
    return qint16(predictor_);
}

QVector<qint16> OwrxAdpcm::decode(const uchar *d, int n)
{
    QVector<qint16> out;
    out.reserve(n * 2);
    static const char kSync[] = "SYNC";
    for (int i = 0; i < n; ++i) {
        switch (phase_) {
        case 0:
            if (d[i] != uchar(kSync[sync_++])) sync_ = 0;
            if (sync_ == 4) { bufN_ = 0; phase_ = 1; }
            break;
        case 1:
            buf_[bufN_++] = d[i];
            if (bufN_ == 4) {
                stepIndex_ = qBound(0, int(qint16(buf_[0] | (buf_[1] << 8))), 88);
                predictor_ = qint16(buf_[2] | (buf_[3] << 8));
                counter_ = 1000;
                phase_ = 2;
            }
            break;
        default:
            out.append(nibble(d[i] & 0x0f));
            out.append(nibble(d[i] >> 4));
            if (counter_-- == 0) { sync_ = 0; phase_ = 0; }
            break;
        }
    }
    return out;
}

// The matching encoder (csdr's), for the test's mock receiver.
QByteArray OwrxAdpcm::encode(const QVector<qint16> &pcm, int &stepIndex, int &predictor, int &sinceSync)
{
    QByteArray out;
    const auto enc = [&](int sample) {
        const int step = kStep[stepIndex];
        int diff = sample - predictor, nb = 0;
        if (diff < 0) { nb = 8; diff = -diff; }
        int vp = step >> 3, s = step;
        if (diff >= s) { nb |= 4; diff -= s; vp += s; }
        s >>= 1;
        if (diff >= s) { nb |= 2; diff -= s; vp += s; }
        s >>= 1;
        if (diff >= s) { nb |= 1; vp += s; }
        predictor = qBound(-32768, predictor + ((nb & 8) ? -vp : vp), 32767);
        stepIndex = qBound(0, stepIndex + kIndex[nb], 88);
        return nb;
    };
    for (int i = 0; i + 1 < pcm.size(); i += 2) {
        if (sinceSync <= 0) {
            out.append("SYNC", 4);
            out.append(char(stepIndex & 0xff)); out.append(char((stepIndex >> 8) & 0xff));
            out.append(char(predictor & 0xff)); out.append(char((predictor >> 8) & 0xff));
            sinceSync = 1001;
        }
        const int lo = enc(pcm[i]), hi = enc(pcm[i + 1]);
        out.append(char(lo | (hi << 4)));
        --sinceSync;
    }
    return out;
}

// ---- OpenWebRX ----

OwrxSource::OwrxSource(QObject *parent) : RxSource(parent)
{
    retry_ = new QTimer(this);
    retry_->setSingleShot(true);
    connect(retry_, &QTimer::timeout, this, &OwrxSource::open);
    noAudio_ = new QTimer(this);
    noAudio_->setSingleShot(true);
    noAudio_->setInterval(15000);
    connect(noAudio_, &QTimer::timeout, this, [this]() {
        if (wanted_ && state_ == RemoteRx::Listening) { closeSocket(); retryLater(kRetryMs, QStringLiteral("no audio")); }
    });
}

OwrxSource::~OwrxSource()
{
    closeSocket();
    if (rs_) wf_resampler_destroy(rs_);
}

void OwrxSource::setState(RemoteRx::State s, const QString &detail)
{
    if (s == state_ && detail == detail_) return;
    state_ = s;
    detail_ = detail;
    emit stateChanged();
}

void OwrxSource::start(const RemoteRx::Receiver &r, const QString &, int outRate, const RemoteRxProto::Tune &t, int cwPitch)
{
    stop();
    rx_ = r;
    outRate_ = outRate;
    tune_ = t;
    cwPitch_ = cwPitch;
    wanted_ = true;
    fails_ = 0;
    open();
}

void OwrxSource::stop()
{
    wanted_ = false;
    retry_->stop();
    noAudio_->stop();
    closeSocket();
    setState(RemoteRx::Idle, QString());
}

void OwrxSource::closeSocket()
{
    ++gen_;
    if (!ws_) return;
    ws_->disconnect(this);
    ws_->close();
    ws_->deleteLater();
    ws_ = nullptr;
}

void OwrxSource::retryLater(int ms, const QString &why, bool failed)
{
    if (!wanted_) return;
    if (failed) { setState(RemoteRx::Failed, why); return; }
    // A growing wait: 30 s, 1, 2, 4 min ... a receiver is never hammered.
    const int wait = qMin(kLongRetryMs, qMax(ms, kRetryMs << qMin(fails_, 5)));
    ++fails_;
    setState(RemoteRx::Waiting, wait >= 120000 ? QStringLiteral("%1 - trying again in %2 min").arg(why).arg(wait / 60000) : why);
    retry_->start(wait);
}

void OwrxSource::open()
{
    if (!wanted_) return;
    closeSocket();
    QUrl u(rx_.url.trimmed());
    if (!u.isValid() || u.host().isEmpty()) { retryLater(0, QStringLiteral("the link is not valid"), true); return; }
    u.setScheme(u.scheme() == QLatin1String("https") ? QStringLiteral("wss") : QStringLiteral("ws"));
    QString path = u.path();
    if (!path.endsWith('/')) path += '/';
    u.setPath(path + "ws/");
    u.setQuery(QString());
    started_ = covered_ = false;
    center_ = sampRate_ = 0;
    codec_.reset();
    setState(RemoteRx::Connecting, QString());
    ws_ = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    ws_->setMaxAllowedIncomingMessageSize(1 << 20);
    const quint64 g = gen_;
    connect(ws_, &QWebSocket::connected, this, [this, g]() {
        if (g != gen_) return;
        ws_->sendTextMessage(QStringLiteral("SERVER DE CLIENT client=flexweb-voter type=receiver"));
    });
    connect(ws_, &QWebSocket::textMessageReceived, this, [this, g](const QString &t) { if (g == gen_) onText(t); });
    connect(ws_, &QWebSocket::binaryMessageReceived, this, [this, g](const QByteArray &b) { if (g == gen_) onBinary(b); });
    connect(ws_, &QWebSocket::disconnected, this, [this, g]() {
        if (g != gen_) return;
        const QString why = state_ == RemoteRx::Waiting && !detail_.isEmpty() ? detail_ : QStringLiteral("connection closed");
        closeSocket();
        if (state_ != RemoteRx::Failed) retryLater(kRetryMs, why);
    });
    connect(ws_, QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error), this, [this, g](QAbstractSocket::SocketError) {
        if (g != gen_) return;
        const QString why = ws_->errorString();
        closeSocket();
        retryLater(kRetryMs, why);
    });
    ws_->open(u);
}

QByteArray OwrxSource::tuneJson(const RemoteRxProto::Tune &t, int cwPitch, double centerHz, double sampRate)
{
    if (centerHz <= 0 || sampRate <= 0) return {};
    QString mod = t.mode;
    double dial = double(t.hz);
    int lo = t.lo, hi = t.hi;
    if (mod.startsWith(QLatin1String("cw"))) {
        // OpenWebRX's CW is upper sideband with the passband at the pitch.
        const int w = qMax(50, t.hi - t.lo);
        mod = QStringLiteral("cw");
        dial -= cwPitch;
        lo = cwPitch - w / 2;
        hi = cwPitch + w / 2;
    } else if (mod == QLatin1String("fm")) {
        mod = QStringLiteral("nfm");
    }
    const double off = dial - centerHz;
    // The whole passband has to sit inside what the receiver digitises now.
    if (off + lo < -sampRate / 2 || off + hi > sampRate / 2) return {};
    QJsonObject p;
    p["low_cut"] = lo;
    p["high_cut"] = hi;
    p["offset_freq"] = qint64(std::llround(off));
    p["mod"] = mod;
    p["squelch_level"] = -150;
    QJsonObject o;
    o["type"] = "dspcontrol";
    o["params"] = p;
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

RemoteRxProto::Tune OwrxSource::dialTune() const
{
    RemoteRxProto::Tune t = tune_;
    if (t.mode == QLatin1String("usb") || t.mode == QLatin1String("lsb")) t.hz += offsetHz_;
    return t;
}

void OwrxSource::tune(const RemoteRxProto::Tune &t, int cwPitch)
{
    tune_ = t;
    cwPitch_ = cwPitch;
    sendTune();
}

void OwrxSource::sendTune()
{
    if (!ws_ || !wanted_ || center_ <= 0) return;
    const QByteArray j = tuneJson(dialTune(), cwPitch_, center_, sampRate_);
    covered_ = !j.isEmpty();
    if (!covered_) {
        noAudio_->stop();
        setState(RemoteRx::Waiting, QStringLiteral("its band in use now (%1 - %2 MHz) does not cover this frequency; this program never changes a shared receiver's band")
                     .arg((center_ - sampRate_ / 2) / 1e6, 0, 'f', 3).arg((center_ + sampRate_ / 2) / 1e6, 0, 'f', 3));
        return;
    }
    if (!started_) {
        ws_->sendTextMessage(QStringLiteral("{\"type\":\"dspcontrol\",\"action\":\"start\"}"));
        started_ = true;
    }
    ws_->sendTextMessage(QString::fromUtf8(j));
    if (state_ != RemoteRx::Listening) { setState(RemoteRx::Connecting, QString()); noAudio_->start(); }
}

void OwrxSource::onText(const QString &t)
{
    if (t.startsWith(QLatin1String("CLIENT DE SERVER"))) {
        ws_->sendTextMessage(QStringLiteral("{\"type\":\"connectionproperties\",\"params\":{\"output_rate\":12000,\"hd_output_rate\":48000}}"));
        audioRate_ = 12000;
        return;
    }
    const QJsonObject o = QJsonDocument::fromJson(t.toUtf8()).object();
    const QString type = o["type"].toString();
    if (type == QLatin1String("config")) {
        const QJsonObject v = o["value"].toObject();
        const bool moved = v.contains("center_freq") || v.contains("samp_rate");
        if (v.contains("center_freq")) center_ = v["center_freq"].toDouble();
        if (v.contains("samp_rate")) sampRate_ = v["samp_rate"].toDouble();
        if (v.contains("audio_compression")) adpcm_ = v["audio_compression"].toString() != QLatin1String("none");
        if (moved) sendTune();              // also when somebody else changed the band
    } else if (type == QLatin1String("smeter")) {
        const double lin = o["value"].toDouble();
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (lin > 0 && now - levelAt_ >= 200) { levelAt_ = now; emit level(float(10.0 * std::log10(lin)), false); }
    } else if (type == QLatin1String("backoff")) {
        const QString reason = o["reason"].toString(QStringLiteral("refused by the receiver"));
        const bool banned = reason.contains(QLatin1String("banned"), Qt::CaseInsensitive);
        closeSocket();
        fails_ = banned ? 5 : fails_;
        retryLater(banned ? kLongRetryMs : 60000, reason);
    } else if (type == QLatin1String("sdr_error") || type == QLatin1String("demodulator_error")) {
        closeSocket();
        retryLater(60000, o["value"].toString(QStringLiteral("receiver error")).left(120));
    }
}

void OwrxSource::onBinary(const QByteArray &b)
{
    if (b.size() < 2 || quint8(b[0]) != 2 || !covered_) return;     // 2 = audio at output_rate
    QVector<qint16> pcm;
    if (adpcm_) {
        pcm = codec_.decode(reinterpret_cast<const uchar *>(b.constData()) + 1, b.size() - 1);
    } else {
        pcm.resize((b.size() - 1) / 2);
        memcpy(pcm.data(), b.constData() + 1, size_t(pcm.size()) * 2);
    }
    if (pcm.isEmpty()) return;
    if (!rs_) {
        int err = 0;
        rs_ = wf_resampler_init(1, static_cast<spx_uint32_t>(audioRate_), static_cast<spx_uint32_t>(outRate_), 5, &err);
        if (!rs_) return;
    }
    spx_uint32_t in = static_cast<spx_uint32_t>(pcm.size());
    spx_uint32_t out = static_cast<spx_uint32_t>(qint64(pcm.size()) * outRate_ / audioRate_ + 64);
    QByteArray o(int(out) * 2, Qt::Uninitialized);
    wf_resampler_process_int(rs_, 0, pcm.constData(), &in, reinterpret_cast<spx_int16_t *>(o.data()), &out);
    o.truncate(int(out) * 2);
    if (state_ != RemoteRx::Listening) { fails_ = 0; setState(RemoteRx::Listening, QString()); }
    noAudio_->start();
    if (!o.isEmpty()) emit audio(o);
}
