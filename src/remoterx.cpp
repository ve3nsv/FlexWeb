#include "remoterx.h"

#include "logcategories.h"
#include "resampler/speex_resampler.h"
#ifndef Q_OS_LINUX
#include "opus.h"
#else
#include "opus/opus.h"
#endif

#include <QDateTime>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>
#include <QWebSocket>

#include <vector>

using namespace RemoteRxProto;

namespace {
const QString kClientName = QStringLiteral("wfweb");
constexpr int kRetryMs = 10000;
constexpr int kBusyRetryMs = 30000;
constexpr int kNoAudioMs = 15000;

QNetworkRequest httpRequest(const QUrl &u)
{
    QNetworkRequest req(u);
    req.setHeader(QNetworkRequest::UserAgentHeader, kClientName);
#if (QT_VERSION >= QT_VERSION_CHECK(5, 15, 0))
    req.setTransferTimeout(8000);
#endif
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    return req;
}
} // namespace

RemoteRx::RemoteRx(QObject *parent) : QObject(parent)
{
    nam_ = new QNetworkAccessManager(this);
    keepalive_ = new QTimer(this);
    retry_ = new QTimer(this);
    retry_->setSingleShot(true);
    noAudio_ = new QTimer(this);
    noAudio_->setSingleShot(true);
    noAudio_->setInterval(kNoAudioMs);
    connect(retry_, &QTimer::timeout, this, &RemoteRx::connectNow);
    connect(keepalive_, &QTimer::timeout, this, [this]() {
        if (!ws_) return;
        if (rx_.kind == QLatin1String("uber"))
            ws_->sendTextMessage(QStringLiteral("{\"type\":\"ping\"}"));
        else
            sendKiwi(QStringLiteral("SET keepalive"));
    });
    connect(noAudio_, &QTimer::timeout, this, [this]() {
        qCWarning(logWebServer) << "Remote RX:" << rx_.name << "sent no audio for" << kNoAudioMs / 1000 << "s";
        retryLater(kRetryMs, QStringLiteral("no audio"));
    });
}

RemoteRx::~RemoteRx()
{
    closeSocket();
    if (opus_) opus_decoder_destroy(opus_);
    if (rs_) wf_resampler_destroy(rs_);
}

QString RemoteRx::stateName() const
{
    switch (state_) {
    case Idle: return QStringLiteral("off");
    case Connecting: return QStringLiteral("connecting");
    case Listening: return QStringLiteral("listening");
    case Waiting: return QStringLiteral("waiting");
    case Failed: return QStringLiteral("failed");
    }
    return QString();
}

QJsonObject RemoteRx::statusJson() const
{
    QJsonObject o;
    o["id"] = rx_.id;
    o["name"] = rx_.name;
    o["kind"] = rx_.kind;
    o["state"] = stateName();
    o["detail"] = detail_;
    return o;
}

void RemoteRx::setState(State s, const QString &detail)
{
    if (s == state_ && detail == detail_) return;
    state_ = s;
    detail_ = detail;
    qCInfo(logWebServer).noquote() << "Remote RX:" << rx_.name << stateName() << (detail.isEmpty() ? QString() : "- " + detail);
    emit stateChanged();
}

void RemoteRx::start(const Receiver &r, const QString &callsign, int outRate, const Tune &t, int cwPitch)
{
    stop();
    rx_ = r;
    callsign_ = callsign;
    outRate_ = outRate > 0 ? outRate : 48000;
    tune_ = t;
    cwPitch_ = cwPitch;
    wanted_ = true;
    fatal_ = false;
    connectNow();
}

void RemoteRx::stop()
{
    wanted_ = false;
    retry_->stop();
    closeSocket();
    if (state_ != Idle) setState(Idle, QString());
}

void RemoteRx::closeSocket()
{
    gen_++;
    keepalive_->stop();
    noAudio_->stop();
    if (ws_) {
        QWebSocket *w = ws_;
        ws_ = nullptr;
        w->disconnect(this);
        w->close();
        w->deleteLater();
    }
}

void RemoteRx::retryLater(int ms, const QString &why)
{
    closeSocket();
    if (!wanted_) return;
    if (fatal_) { setState(Failed, why); return; }
    setState(Waiting, why);
    retry_->start(ms);
}

void RemoteRx::tune(const Tune &t, int cwPitch)
{
    const bool same = t.hz == tune_.hz && t.mode == tune_.mode && t.lo == tune_.lo && t.hi == tune_.hi && cwPitch == cwPitch_;
    tune_ = t;
    cwPitch_ = cwPitch;
    if (!same) sendTune();
}

void RemoteRx::sendTune()
{
    if (!ws_ || tune_.hz <= 0) return;
    if (rx_.kind == QLatin1String("uber")) {
        if (ws_->state() == QAbstractSocket::ConnectedState) ws_->sendTextMessage(QString::fromUtf8(uberTuneJson(tune_)));
    } else if (kiwiSetupSent_) {
        sendKiwi(kiwiTuneCommand(tune_, cwPitch_));
    }
}

void RemoteRx::connectNow()
{
    if (!wanted_) return;
    closeSocket();
    const Link l = parseLink(rx_.url);
    if (!l.ok) { fatal_ = true; retryLater(0, l.error); return; }
    setState(Connecting, QString());
    if (rx_.kind == QLatin1String("uber")) openUber(l);
    else openKiwi(l);
}

void RemoteRx::openKiwi(const Link &l)
{
    kiwiRateAcked_ = false;
    kiwiSetupSent_ = false;
    // The Kiwi's own web client: /ws/kiwi/<session>/SND; Web-888 only parses
    // the bare kiwi/<session>/SND (AetherSDR).
    const QString prefix = rx_.kind == QLatin1String("web888") ? QStringLiteral("kiwi") : QStringLiteral("ws/kiwi");
    const quint64 session = (1ULL << 62) + quint64(QDateTime::currentMSecsSinceEpoch());
    const QString scheme = l.tls ? QStringLiteral("wss") : QStringLiteral("ws");
    const QUrl url(QStringLiteral("%1://%2:%3/%4/%5/SND").arg(scheme, l.host).arg(l.port).arg(prefix).arg(session));
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, kClientName);
    req.setRawHeader("Origin", QStringLiteral("%1://%2:%3").arg(l.tls ? "https" : "http", l.host).arg(l.port).toUtf8());

    ws_ = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
    const quint64 g = gen_;
    connect(ws_, &QWebSocket::connected, this, [this, g]() {
        if (g != gen_) return;
        sendKiwi(kiwiAuthCommand(rx_.password));
        if (!callsign_.isEmpty()) sendKiwi(QStringLiteral("SET ident_user=%1").arg(QString::fromLatin1(QUrl::toPercentEncoding(callsign_))));
        sendKiwi(QStringLiteral("SET compression=0"));
        keepalive_->start(10000);
        noAudio_->start();
    });
    connect(ws_, &QWebSocket::binaryMessageReceived, this, [this, g](const QByteArray &b) { if (g == gen_) onBinary(b); });
    connect(ws_, &QWebSocket::textMessageReceived, this, [this, g](const QString &t) { if (g == gen_) onBinary(t.toUtf8()); });
    connect(ws_, &QWebSocket::disconnected, this, [this, g]() {
        if (g != gen_) return;
        retryLater(kRetryMs, QStringLiteral("connection closed"));
    });
    ws_->open(req);
}

void RemoteRx::openUber(const Link &l)
{
    // Ask first: /connection says whether this client may listen (slots,
    // password, bans), then /ws with the same session id.
    uberSession_ = QUuid::createUuid().toString(QUuid::WithoutBraces);
    uberOpus_ = UberOpusState();
    QJsonObject body;
    body["user_session_id"] = uberSession_;
    if (!rx_.password.isEmpty()) body["password"] = rx_.password;
    const QUrl url(QStringLiteral("%1/connection").arg(linkText(l)));
    QNetworkRequest req = httpRequest(url);
    req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
    QNetworkReply *rep = nam_->post(req, QJsonDocument(body).toJson(QJsonDocument::Compact));
    const quint64 g = gen_;
    connect(rep, &QNetworkReply::finished, this, [this, rep, l, g]() {
        rep->deleteLater();
        if (g != gen_ || !wanted_) return;
        const int code = rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QJsonObject o = QJsonDocument::fromJson(rep->readAll()).object();
        if (code == 403) { fatal_ = true; retryLater(0, o.value("reason").toString(QStringLiteral("password refused"))); return; }
        if (rep->error() != QNetworkReply::NoError && o.isEmpty()) { retryLater(kRetryMs, rep->errorString()); return; }
        if (!o.value("allowed").toBool()) {
            retryLater(kBusyRetryMs, o.value("reason").toString(QStringLiteral("not allowed")));
            return;
        }
        QUrlQuery q;
        q.addQueryItem("frequency", QString::number(tune_.hz));
        q.addQueryItem("mode", tune_.mode.isEmpty() ? QStringLiteral("usb") : tune_.mode);
        q.addQueryItem("bandwidthLow", QString::number(tune_.lo));
        q.addQueryItem("bandwidthHigh", QString::number(tune_.hi));
        q.addQueryItem("user_session_id", uberSession_);
        q.addQueryItem("format", "opus");
        q.addQueryItem("version", QString::number(kUberProtocolVersion));
        if (!rx_.password.isEmpty())
            q.addQueryItem("password", QString::fromLatin1(QUrl::toPercentEncoding(rx_.password)));
        QUrl ws(QStringLiteral("%1://%2:%3/ws").arg(l.tls ? "wss" : "ws", l.host).arg(l.port));
        ws.setQuery(q);
        QNetworkRequest req(ws);
        req.setHeader(QNetworkRequest::UserAgentHeader, kClientName);
        ws_ = new QWebSocket(QString(), QWebSocketProtocol::VersionLatest, this);
        connect(ws_, &QWebSocket::connected, this, [this, g]() {
            if (g != gen_) return;
            keepalive_->start(30000);
            noAudio_->start();
        });
        connect(ws_, &QWebSocket::binaryMessageReceived, this, [this, g](const QByteArray &b) { if (g == gen_) onBinary(b); });
        connect(ws_, &QWebSocket::textMessageReceived, this, [this, g](const QString &t) { if (g == gen_) onText(t); });
        connect(ws_, &QWebSocket::disconnected, this, [this, g]() {
            if (g != gen_) return;
            retryLater(kRetryMs, detail_.isEmpty() || state_ == Listening ? QStringLiteral("connection closed") : detail_);
        });
        ws_->open(req);
    });
}

void RemoteRx::sendKiwi(const QString &cmd)
{
    if (cmd.isEmpty() || !ws_ || ws_->state() != QAbstractSocket::ConnectedState) return;
    ws_->sendTextMessage(cmd);
}

void RemoteRx::onText(const QString &t)
{
    // UberSDR: JSON status / error / pong.
    const QJsonObject o = QJsonDocument::fromJson(t.toUtf8()).object();
    const QString type = o.value("type").toString();
    if (type == QLatin1String("error")) {
        const QString err = o.value("error").toString(QStringLiteral("error"));
        qCWarning(logWebServer).noquote() << "Remote RX:" << rx_.name << "server error:" << err;
        // A tune it refuses (out of range) keeps the session.
        if (state_ == Listening && err.contains(QLatin1String("range"))) { detail_ = err; emit stateChanged(); return; }
        retryLater(kBusyRetryMs, err);
    }
}

void RemoteRx::onBinary(const QByteArray &b)
{
    if (rx_.kind == QLatin1String("uber")) {
        const int off = uberOpusHeader(b, uberOpus_);
        if (off < 0 || off >= b.size()) return;
        if (!opus_) {
            int err = 0;
            opus_ = opus_decoder_create(48000, 1, &err);
            if (err != OPUS_OK) { opus_ = nullptr; return; }
        }
        const auto *pkt = reinterpret_cast<const unsigned char *>(b.constData() + off);
        const int len = b.size() - off;
        // Audio the server left out (its timestamps jump, as in SAM): filled
        // before this packet so the stream keeps real time - Opus
        // concealment for up to 120 ms (on this decoder, ahead of the packet
        // it precedes), then silence.
        const int ns = opus_packet_get_nb_samples(pkt, len, 48000);
        if (ns <= 0) return;
        const int fill = uberGapSamples(uberOpus_, ns, 48000);
        if (fill > 0) {
            std::vector<opus_int16> gap(size_t(fill), 0);
            const int plcMax = std::min(fill, 5760) / 120 * 120;
            for (int done = 0; done < plcMax;) {
                const int g = opus_decode(opus_, nullptr, 0, gap.data() + done, std::min(960, plcMax - done), 0);
                if (g <= 0) break;
                done += g;
            }
            deliver(gap.data(), fill, 48000);
        }
        std::vector<opus_int16> pcm(5760);
        const int n = opus_decode(opus_, pkt, len, pcm.data(), 5760, 0);
        if (n <= 0) return;
        if (uberOpus_.power != -32768) noteLevel(uberOpus_.power / 100.0f, false);
        deliver(pcm.data(), n, 48000);
        return;
    }
    if (b.startsWith("MSG")) { onKiwiMsg(b); return; }
    if (b.startsWith("SND")) {
        const KiwiSnd s = kiwiDecodeSnd(b);
        if (!s.ok) return;
        noteLevel(s.dbm, true);
        deliver(s.pcm.constData(), s.pcm.size(), kiwiRate_);
    }
}

void RemoteRx::onKiwiMsg(const QByteArray &b)
{
    for (const auto &kv : kiwiParseMsg(b)) {
        const QString &k = kv.first;
        const QString &v = kv.second;
        if (k == QLatin1String("audio_rate")) {
            // The Kiwi sends audio_rate once the password is accepted (its
            // sample_rate comes earlier, when the socket opens): ack the rate
            // and tune at once - it streams nothing until freq, mode,
            // passband, AGC and AR OK have all arrived.
            const int r = int(v.toDouble());
            if (r > 0) kiwiRate_ = r;
            if (!kiwiRateAcked_) {
                kiwiRateAcked_ = true;
                sendKiwi(QStringLiteral("SET AR OK in=%1 out=%2").arg(v).arg(outRate_ >= 44100 ? 48000 : 24000));
            }
            if (!kiwiSetupSent_) {
                kiwiSetupSent_ = true;
                sendKiwi(QStringLiteral("SERVER DE CLIENT %1 SND").arg(kClientName));
                sendKiwi(QStringLiteral("SET squelch=0 param=0.00"));
                sendKiwi(QStringLiteral("SET genattn=0"));
                sendKiwi(QStringLiteral("SET gen=0 mix=-1"));
                sendKiwi(QStringLiteral("SET agc=1 hang=0 thresh=-100 slope=6 decay=1000 manGain=50"));
                sendTune();
                sendKiwi(QStringLiteral("SET keepalive"));
            }
        } else if (k == QLatin1String("badp")) {
            const int code = v.toInt();
            if (code == 1) { fatal_ = true; retryLater(0, QStringLiteral("password refused")); return; }
            if (code == 2) { retryLater(kRetryMs, QStringLiteral("receiver still starting")); return; }
            if (code == 3) { fatal_ = true; retryLater(0, QStringLiteral("receiver has no admin password set")); return; }
            if (code == 5) { retryLater(kBusyRetryMs, QStringLiteral("too many connections from this address")); return; }
            if (code != 0) { fatal_ = true; retryLater(0, QStringLiteral("refused by the receiver (%1)").arg(code)); return; }
        } else if (k == QLatin1String("too_busy")) {
            // too_busy=0: this Kiwi admits no non-browser clients at all.
            if (v == QLatin1String("0")) { fatal_ = true; retryLater(0, QStringLiteral("this KiwiSDR does not allow API clients")); return; }
            retryLater(kBusyRetryMs, QStringLiteral("all channels in use"));
            return;
        } else if (k == QLatin1String("down")) {
            if (v.isEmpty() || v == QLatin1String("0")) continue;     // sent with reason_disabled, not a fault
            retryLater(kBusyRetryMs, QStringLiteral("receiver down"));
            return;
        } else if (k == QLatin1String("reason_disabled") && !v.isEmpty()) {
            retryLater(kBusyRetryMs, QStringLiteral("receiver disabled: %1").arg(v.left(80)));
            return;
        } else if (k == QLatin1String("wb_only") || k == QLatin1String("exclusive_use")) {
            retryLater(kBusyRetryMs, k == QLatin1String("wb_only") ? QStringLiteral("receiver is wideband-only") : QStringLiteral("receiver in exclusive use"));
            return;
        } else if (k == QLatin1String("password_timeout") || k == QLatin1String("kiwi_kick")) {
            retryLater(kBusyRetryMs, k == QLatin1String("kiwi_kick") ? QStringLiteral("kicked by the receiver's admin") : QStringLiteral("password timeout"));
            return;
        } else if (k == QLatin1String("inactivity_timeout")) {
            retryLater(kRetryMs, QStringLiteral("inactivity timeout"));
            return;
        } else if (k == QLatin1String("ip_limit") || k == QLatin1String("redirect")) {
            retryLater(kBusyRetryMs, k == QLatin1String("ip_limit") ? QStringLiteral("time limit reached") : QStringLiteral("receiver redirects elsewhere"));
            return;
        }
    }
}

void RemoteRx::noteLevel(float db, bool dbm)
{
    levelDb_ = db;
    levelDbm_ = dbm;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - levelAt_ >= 200) {
        levelAt_ = now;
        emit level(db, dbm);
    }
}

void RemoteRx::deliver(const qint16 *pcm, int n, int rate)
{
    if (n <= 0) return;
    noAudio_->start();
    if (state_ != Listening) setState(Listening, QString());
    if (rate == outRate_) {
        emit audio(QByteArray(reinterpret_cast<const char *>(pcm), n * 2));
        return;
    }
    if (!rs_ || rsIn_ != rate) {
        if (rs_) wf_resampler_destroy(rs_);
        int err = 0;
        rs_ = wf_resampler_init(1, static_cast<spx_uint32_t>(rate), static_cast<spx_uint32_t>(outRate_), 5, &err);
        rsIn_ = rate;
        if (!rs_) return;
    }
    spx_uint32_t inLen = static_cast<spx_uint32_t>(n);
    spx_uint32_t outLen = static_cast<spx_uint32_t>(qint64(n) * outRate_ / rate + 64);
    QByteArray out(int(outLen) * 2, Qt::Uninitialized);
    wf_resampler_process_int(rs_, 0, pcm, &inLen, reinterpret_cast<spx_int16_t *>(out.data()), &outLen);
    out.resize(int(outLen) * 2);
    if (!out.isEmpty()) emit audio(out);
}

void RemoteRx::probe(QNetworkAccessManager *nam, const QString &url, QObject *ctx,
                     std::function<void(QJsonObject)> done)
{
    const Link l = parseLink(url);
    if (!l.ok) {
        QJsonObject o; o["ok"] = false; o["error"] = l.error;
        done(o);
        return;
    }
    const QString base = linkText(l);
    auto finish = [done, base](const Info &i, const QString &err) {
        QJsonObject o;
        o["ok"] = i.ok;
        o["url"] = base;
        if (i.ok) {
            o["kind"] = i.kind;
            o["name"] = i.name;
            o["location"] = i.location;
            o["users"] = i.users;
            o["usersMax"] = i.usersMax;
            o["offline"] = i.offline;
        } else {
            o["error"] = err;
        }
        done(o);
    };
    // A Kiwi answers /status with key=value lines; an UberSDR /api/description
    // with JSON. Kiwi first: it is the more common, and an UberSDR's /status
    // is not key=value.
    QNetworkReply *r1 = nam->get(httpRequest(QUrl(base + QStringLiteral("/status"))));
    r1->setParent(ctx);
    QObject::connect(r1, &QNetworkReply::finished, ctx, [nam, ctx, r1, base, finish]() {
        r1->deleteLater();
        const Info ki = kiwiParseStatus(r1->readAll(), r1->rawHeader("Server"));
        if (r1->error() == QNetworkReply::NoError && ki.ok) { finish(ki, QString()); return; }
        const QString err1 = r1->errorString();
        QNetworkReply *r2 = nam->get(httpRequest(QUrl(base + QStringLiteral("/api/description"))));
        r2->setParent(ctx);
        QObject::connect(r2, &QNetworkReply::finished, ctx, [r2, finish, err1]() {
            r2->deleteLater();
            const Info ui = uberParseDescription(r2->readAll());
            if (ui.ok) { finish(ui, QString()); return; }
            finish(ui, r2->error() != QNetworkReply::NoError ? r2->errorString()
                                                              : QStringLiteral("no KiwiSDR or UberSDR answers there"));
            Q_UNUSED(err1);
        });
    });
}
