// Punch list 103: RemoteRx against a mock KiwiSDR and a mock UberSDR on
// loopback (one port each, HTTP and WebSocket on it, as the real ones).
// Checked: the probe tells the two apart; the Kiwi gets auth / ident /
// compression / AR OK / setup / tune in order, a retune follows the VFO, SND
// becomes audio at the radio's rate with the S meter; a bad password stops
// the retries. The UberSDR gets /connection then /ws with the tuning in the
// query, a tune message, Opus becomes audio; a refusal waits.
#include "remoterx.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrlQuery>
#include <QWebSocket>
#include <QWebSocketServer>
#include <opus/opus.h>

#include <cmath>
#include <cstdio>
#include <functional>
#include <string>

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL %s\n", msg); ++failures; } else std::printf("ok   %s\n", msg); } while (0)

static bool waitFor(const std::function<bool()> &f, int ms = 4000)
{
    QElapsedTimer t;
    t.start();
    while (!f() && t.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return f();
}

// One port: plain HTTP answered by `http`, an Upgrade handed to the WS server.
class MockServer : public QObject
{
public:
    std::function<QByteArray(const QByteArray &method, const QByteArray &path, const QByteArray &body, int *code)> http;
    std::function<void(QWebSocket *)> onWs;
    QStringList wsPaths;
    QTcpServer tcp;
    QWebSocketServer ws{QStringLiteral("mock"), QWebSocketServer::NonSecureMode};

    MockServer()
    {
        tcp.listen(QHostAddress::LocalHost, 0);
        connect(&tcp, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket *s = tcp.nextPendingConnection()) {
                connect(s, &QTcpSocket::readyRead, this, [this, s]() { serve(s); });
            }
        });
        connect(&ws, &QWebSocketServer::newConnection, this, [this]() {
            while (QWebSocket *c = ws.nextPendingConnection()) {
                wsPaths << c->requestUrl().toString();
                if (onWs) onWs(c);
            }
        });
    }
    int port() const { return tcp.serverPort(); }
    void serve(QTcpSocket *s)
    {
        const QByteArray head = s->peek(65536);
        const int end = head.indexOf("\r\n\r\n");
        if (end < 0) return;
        if (head.toLower().contains("upgrade: websocket")) {
            s->disconnect(this);
            ws.handleConnection(s);
            return;
        }
        int len = 0;
        for (const QByteArray &l : head.left(end).split('\n'))
            if (l.toLower().startsWith("content-length:")) len = l.mid(15).trimmed().toInt();
        if (head.size() < end + 4 + len) return;
        s->read(end + 4 + len);
        const QList<QByteArray> first = head.left(head.indexOf("\r\n")).split(' ');
        int code = 200;
        const QByteArray body = http ? http(first.value(0), first.value(1), head.mid(end + 4, len), &code) : QByteArray();
        if (code == 404 && body.isEmpty()) {
            s->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        } else {
            s->write("HTTP/1.1 " + QByteArray::number(code) + " X\r\nServer: KiwiSDR_v1.800\r\nContent-Length: "
                     + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
        }
        s->flush();
        s->disconnectFromHost();
    }
};

static QByteArray sndFrame(const QVector<qint16> &pcm, int rawMeter)
{
    QByteArray f("SND");
    f.append(char(0x00));
    f.append("\x01\x00\x00\x00", 4);
    f.append(char((rawMeter >> 8) & 0xff));
    f.append(char(rawMeter & 0xff));
    for (qint16 v : pcm) { f.append(char((v >> 8) & 0xff)); f.append(char(v & 0xff)); }
    return f;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QNetworkAccessManager nam;

    // ---------------- KiwiSDR ----------------
    MockServer kiwi;
    QStringList kiwiCmds;
    QString kiwiPassword = "secret";
    QByteArray kiwiRateMsg = "12000";
    kiwi.http = [](const QByteArray &, const QByteArray &path, const QByteArray &, int *code) -> QByteArray {
        if (path == "/status") return "status=active\noffline=no\nname=Mock Kiwi\nusers=1\nusers_max=4\nloc=Here\n";
        *code = 404;
        return QByteArray();
    };
    QPointer<QWebSocket> kiwiConn;
    QTimer kiwiAudio;
    kiwi.onWs = [&](QWebSocket *c) {
        kiwiConn = c;
        // The real server's order: sample_rate as soon as the SND task
        // starts (before auth), down=0 with an empty reason, then after a
        // good password badp=0 and the audio setup (center_freq, audio_rate).
        c->sendBinaryMessage("MSG sample_rate=12001.135");
        c->sendBinaryMessage("MSG reason_disabled= down=0");
        QObject::connect(c, &QWebSocket::textMessageReceived, [&, c](const QString &t) {
            kiwiCmds << t;
            if (t.startsWith("SET auth")) {
                const bool good = t.endsWith("p=" + kiwiPassword);
                c->sendBinaryMessage(good ? "MSG badp=0" : "MSG badp=1");
                if (good) {
                    c->sendBinaryMessage("MSG rx_chans=4 chan_no_pwd=0 is_local=0,0,0 max_camp=4");
                    c->sendBinaryMessage("MSG center_freq=15000000 bandwidth=30000000 adc_clk_nom=66666600");
                    c->sendBinaryMessage("MSG audio_init=0 audio_rate=" + kiwiRateMsg);
                }
            }
        });
    };
    QVector<qint16> tone(512);
    for (int i = 0; i < 512; i++) tone[i] = qint16(8000 * std::sin(2 * M_PI * 1000 * i / 12000.0));
    QObject::connect(&kiwiAudio, &QTimer::timeout, [&]() {
        if (kiwiConn && kiwiCmds.join('\n').contains("SET mod=")) kiwiConn->sendBinaryMessage(sndFrame(tone, 670));
    });
    kiwiAudio.start(40);

    QJsonObject probe;
    RemoteRx::probe(&nam, QStringLiteral("http://127.0.0.1:%1/").arg(kiwi.port()), &app, [&](QJsonObject o) { probe = o; });
    waitFor([&]() { return !probe.isEmpty(); });
    CHECK(probe.value("ok").toBool() && probe.value("kind").toString() == "kiwi", "probe: Kiwi");
    CHECK(probe.value("name").toString() == "Mock Kiwi" && probe.value("usersMax").toInt() == 4, "probe: Kiwi name, users");

    RemoteRx rx;
    QByteArray audio;
    float meter = 0;
    bool meterDbm = false;
    QObject::connect(&rx, &RemoteRx::audio, [&](const QByteArray &a) { audio.append(a); });
    QObject::connect(&rx, &RemoteRx::level, [&](float db, bool dbm) { meter = db; meterDbm = dbm; });
    RemoteRx::Receiver r{"k1", "Mock Kiwi", QStringLiteral("http://127.0.0.1:%1").arg(kiwi.port()), "secret", "kiwi"};
    rx.start(r, "VE3NSV", 48000, RemoteRxProto::tuneFor("LSB", 7185000, true, -2700, -100, 0), 600);
    waitFor([&]() { return audio.size() > 48000; });
    const QString all = kiwiCmds.join('\n');
    CHECK(kiwi.wsPaths.value(0).contains("/ws/kiwi/") && kiwi.wsPaths.value(0).endsWith("/SND"), "Kiwi: /ws/kiwi/<session>/SND");
    CHECK(kiwiCmds.value(0) == "SET auth t=kiwi p=secret", "Kiwi: auth first");
    CHECK(all.contains("SET ident_user=VE3NSV") && all.contains("SET compression=0"), "Kiwi: ident, no compression");
    CHECK(all.contains("SET AR OK in=12000 out=48000"), "Kiwi: rate acknowledged");
    CHECK(all.indexOf("SERVER DE CLIENT") > all.indexOf("SET AR OK"), "Kiwi: setup after the rate");
    CHECK(all.contains("SET mod=lsb low_cut=-2700 high_cut=-100 freq=7185.000"), "Kiwi: tuned to the VFO");
    CHECK(rx.state() == RemoteRx::Listening, "Kiwi: listening");
    CHECK(audio.size() > 48000, "Kiwi: audio arrives");
    // 512 samples at 12 kHz = 2048 at 48 kHz: the rate is the radio's.
    CHECK(meterDbm && std::fabs(meter + 60.0f) < 0.2f, "Kiwi: S meter in dBm");
    kiwiCmds.clear();
    rx.tune(RemoteRxProto::tuneFor("CW", 7030000, true, -250, 250, 0), 600);
    waitFor([&]() { return kiwiCmds.join('\n').contains("SET mod=cw"); });
    CHECK(kiwiCmds.join('\n').contains("SET mod=cw low_cut=350 high_cut=850 freq=7029.400"), "Kiwi: retune, CW pitch offset");
    // The tuning correction is the receiver's RF error: the same Hz on USB
    // and LSB, none on CW, none on another band.
    CHECK(RemoteRxProto::dialStep("usb", 20) == 20 && RemoteRxProto::dialStep("lsb", 20) == -20, "tuning: higher audio = dial up on USB, down on LSB");
    rx.tune(RemoteRxProto::tuneFor("USB", 7100000, true, 100, 2900, 0), 600);
    rx.setTuneOffset(30);
    CHECK(rx.dialTune().hz == 7100030, "tuning: USB moved 30 Hz up");
    rx.tune(RemoteRxProto::tuneFor("LSB", 7100000, true, -2900, -100, 0), 600);
    CHECK(rx.dialTune().hz == 7100030, "tuning: the same RF correction on LSB");
    rx.tune(RemoteRxProto::tuneFor("CW", 7030000, true, -250, 250, 0), 600);
    CHECK(rx.dialTune().hz == 7030000, "tuning: none on CW");
    kiwiCmds.clear();
    rx.tune(RemoteRxProto::tuneFor("USB", 14200000, true, 100, 2900, 0), 600);
    waitFor([&]() { return kiwiCmds.join('\n').contains("SET mod=usb"); });
    CHECK(rx.tuneOffset() == 0 && kiwiCmds.join('\n').contains("freq=14200.000"), "tuning: none on another band");
    rx.stop();
    CHECK(rx.state() == RemoteRx::Idle, "Kiwi: stopped");

    // A sound rate no Kiwi has, and an oversized message: no audio, no
    // resampler built for it, a retry later.
    for (const char *bad : { "1", "1e300", "nan", "2000000000" }) {
        kiwiRateMsg = bad;
        audio.clear();
        rx.start(r, QString(), 48000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
        waitFor([&]() { return rx.state() == RemoteRx::Waiting; });
        CHECK(rx.state() == RemoteRx::Waiting && audio.isEmpty(), (std::string("Kiwi: sound rate refused: ") + bad).c_str());
        rx.stop();
    }
    kiwiRateMsg = "12000";

    // Bad password: failed, no retry.
    kiwiCmds.clear();
    kiwi.wsPaths.clear();
    r.password = "wrong";
    rx.start(r, QString(), 48000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
    waitFor([&]() { return rx.state() == RemoteRx::Failed; });
    CHECK(rx.state() == RemoteRx::Failed && rx.detail().contains("password"), "Kiwi: bad password fails");
    waitFor([]() { return false; }, 300);
    CHECK(kiwi.wsPaths.size() == 1, "Kiwi: no retry after a bad password");
    rx.stop();

    // ---------------- A pool: one site, two Kiwis ----------------
    // B is the emptier: used first. When B drops us (a full Kiwi making room
    // for a browser), the other is taken at once, not after 10-30 s.
    MockServer kiwiB;
    kiwiB.http = [](const QByteArray &, const QByteArray &path, const QByteArray &, int *code) -> QByteArray {
        if (path == "/status") return "status=active\noffline=no\nname=Mock Kiwi\nusers=0\nusers_max=4\nsnr=30,20\n";
        *code = 404;
        return QByteArray();
    };
    QPointer<QWebSocket> bConn;
    bool bTuned = false;
    kiwiB.onWs = [&](QWebSocket *c) {
        bConn = c;
        c->sendBinaryMessage("MSG sample_rate=12001.135");
        QObject::connect(c, &QWebSocket::textMessageReceived, [&, c](const QString &t) {
            if (t.startsWith("SET auth")) { c->sendBinaryMessage("MSG badp=0"); c->sendBinaryMessage("MSG audio_init=0 audio_rate=12000"); }
            if (t.startsWith("SET mod=")) bTuned = true;
        });
    };
    QTimer bAudio;
    QObject::connect(&bAudio, &QTimer::timeout, [&]() { if (bConn && bTuned) bConn->sendBinaryMessage(sndFrame(tone, 670)); });
    bAudio.start(40);
    const QString poolUrl = QStringLiteral("127.0.0.1:%1, http://127.0.0.1:%2").arg(kiwi.port()).arg(kiwiB.port());
    probe = QJsonObject();
    RemoteRx::probe(&nam, poolUrl, &app, [&](QJsonObject o) { probe = o; });
    waitFor([&]() { return !probe.isEmpty(); });
    CHECK(probe.value("ok").toBool() && probe.value("links").toInt() == 2 && probe.value("free").toInt() == 2
          && probe.value("url").toString().count("http://") == 2, "pool probe: two receivers, both free");
    kiwi.wsPaths.clear();
    kiwiCmds.clear();
    audio.clear();
    r.password = "secret";
    r.url = probe.value("url").toString();
    rx.start(r, QString(), 48000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
    waitFor([&]() { return rx.state() == RemoteRx::Listening && audio.size() > 24000; });
    CHECK(rx.state() == RemoteRx::Listening && kiwiB.wsPaths.size() == 1 && kiwi.wsPaths.isEmpty(), "pool: the emptier receiver");
    CHECK(rx.detail() == "receiver 2 of 2", "pool: which one is shown");
    QElapsedTimer bootT;
    bootT.start();
    bConn->close();                               // booted
    bTuned = false;
    waitFor([&]() { return rx.state() == RemoteRx::Listening && kiwi.wsPaths.size() == 1; });
    CHECK(rx.state() == RemoteRx::Listening && kiwi.wsPaths.size() == 1 && rx.detail() == "receiver 1 of 2", "pool: dropped, the other taken");
    CHECK(bootT.elapsed() < 3000, "pool: at once, not after the retry wait");
    rx.stop();

    // ---------------- A pool where receivers turn this program away ----------------
    // The emptier one refuses (too_busy=0): it is set aside and the other
    // plays. When both refuse, the entry says so and waits.
    bool refC = true, refD = false;
    auto refuser = [&](MockServer &m, bool *refuse, int users, QPointer<QWebSocket> *conn, bool *tuned) {
        m.http = [users](const QByteArray &, const QByteArray &path, const QByteArray &, int *code) -> QByteArray {
            if (path == "/status") return QByteArray("status=active\noffline=no\nname=Mock Kiwi\nusers=") + QByteArray::number(users) + "\nusers_max=4\nsnr=30,20\n";
            *code = 404;
            return QByteArray();
        };
        m.onWs = [=](QWebSocket *c) {
            *conn = c;
            c->sendBinaryMessage("MSG sample_rate=12001.135");
            QObject::connect(c, &QWebSocket::textMessageReceived, [=](const QString &t) {
                if (t.startsWith("SET auth")) {
                    if (*refuse) { c->sendBinaryMessage("MSG too_busy=0"); return; }
                    c->sendBinaryMessage("MSG badp=0"); c->sendBinaryMessage("MSG audio_init=0 audio_rate=12000");
                }
                if (t.startsWith("SET mod=")) *tuned = true;
            });
        };
    };
    MockServer kiwiC, kiwiD;
    QPointer<QWebSocket> cConn, dConn;
    bool cTuned = false, dTuned = false;
    refuser(kiwiC, &refC, 0, &cConn, &cTuned);
    refuser(kiwiD, &refD, 2, &dConn, &dTuned);
    QTimer dAudio;
    QObject::connect(&dAudio, &QTimer::timeout, [&]() { if (dConn && dTuned) dConn->sendBinaryMessage(sndFrame(tone, 670)); });
    dAudio.start(40);
    {
        RemoteRx rr;
        QByteArray got;
        QObject::connect(&rr, &RemoteRx::audio, [&](const QByteArray &pcm) { got += pcm; });
        RemoteRx::Receiver q{"p2", "Pool", QString(), QString(), "kiwi"};
        q.url = QStringLiteral("http://127.0.0.1:%1 http://127.0.0.1:%2").arg(kiwiC.port()).arg(kiwiD.port());
        rr.start(q, QString(), 48000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
        waitFor([&]() { return rr.state() == RemoteRx::Listening && got.size() > 12000; });
        CHECK(rr.state() == RemoteRx::Listening && rr.detail() == "receiver 2 of 2" && kiwiC.wsPaths.size() == 1,
              "pool: the one that refuses this program is set aside, the other plays");
        rr.stop();
        // Asked again (off and on): the refuser is not picked a second time.
        dTuned = false;
        rr.start(q, QString(), 48000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
        waitFor([&]() { return rr.state() == RemoteRx::Listening; });
        CHECK(rr.state() == RemoteRx::Listening && kiwiC.wsPaths.size() == 1, "pool: the refuser is not asked again at once");
        rr.stop();
    }
    {
        MockServer kiwiE, kiwiF;
        QPointer<QWebSocket> eConn, fConn;
        bool eTuned = false, fTuned = false, yes = true;
        refuser(kiwiE, &yes, 0, &eConn, &eTuned);
        refuser(kiwiF, &yes, 1, &fConn, &fTuned);
        RemoteRx rr;
        RemoteRx::Receiver q{"p3", "Pool", QString(), QString(), "kiwi"};
        q.url = QStringLiteral("http://127.0.0.1:%1 http://127.0.0.1:%2").arg(kiwiE.port()).arg(kiwiF.port());
        rr.start(q, QString(), 48000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
        waitFor([&]() { return rr.detail().contains("all 2 receivers refused"); });
        CHECK(rr.state() == RemoteRx::Waiting && rr.detail().contains("all 2 receivers refused")
              && kiwiE.wsPaths.size() == 1 && kiwiF.wsPaths.size() == 1, "pool: every receiver refused - said so, each asked once");
        rr.stop();
    }

    // ---------------- UberSDR ----------------
    MockServer uber;
    QJsonObject connReq;
    bool allow = true;
    QByteArray refuseWhy = "Maximum sessions reached";
    int connPosts = 0;
    QStringList uberMsgs;
    uber.http = [&](const QByteArray &method, const QByteArray &path, const QByteArray &body, int *code) -> QByteArray {
        if (path == "/api/description")
            return R"({"receiver":{"name":"Mock Uber","location":"There"},"max_clients":10,"available_clients":7})";
        if (method == "POST" && path == "/connection") {
            connReq = QJsonDocument::fromJson(body).object();
            ++connPosts;
            // The daily allowance as UberSDR reports it (rolling 24 h).
            return allow ? QByteArray(R"({"allowed":true,"daily_time_remaining_secs":5400})")
                         : QByteArray(R"({"allowed":false,"daily_time_remaining_secs":0,"reason":")") + refuseWhy + "\"}";
        }
        *code = 404;
        return QByteArray();
    };
    QPointer<QWebSocket> uberConn;
    uber.onWs = [&](QWebSocket *c) {
        uberConn = c;
        QObject::connect(c, &QWebSocket::textMessageReceived, [&](const QString &t) { uberMsgs << t; });
    };
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(12000, 1, OPUS_APPLICATION_AUDIO, &err);
    bool first = true;
    QTimer uberAudio;
    QObject::connect(&uberAudio, &QTimer::timeout, [&]() {
        if (!uberConn) return;
        unsigned char out[1000];
        QVector<qint16> pcm(240);   // 20 ms at 12 kHz
        for (int i = 0; i < 240; i++) pcm[i] = qint16(8000 * std::sin(2 * M_PI * 700 * i / 12000.0));
        const int n = opus_encode(enc, pcm.constData(), 240, out, sizeof out);
        QByteArray pkt;
        if (first) {
            pkt.append(char(0x03));
            pkt.append(QByteArray(8, '\0'));
            pkt.append(char(0xe0)); pkt.append(char(0x5d));     // 12000
            pkt.append(char(1));
            first = false;
        } else {
            pkt.append(char(0x01));
            pkt.append(char(0x02));                              // ts delta +1
        }
        pkt.append(char(0x18)); pkt.append(char(0xfc)); pkt.append("\0\0", 2);   // -10.00 dB
        pkt.append(reinterpret_cast<const char *>(out), n);
        uberConn->sendBinaryMessage(pkt);
    });
    uberAudio.start(20);

    probe = QJsonObject();
    RemoteRx::probe(&nam, QStringLiteral("127.0.0.1:%1").arg(uber.port()), &app, [&](QJsonObject o) { probe = o; });
    waitFor([&]() { return !probe.isEmpty(); });
    CHECK(probe.value("ok").toBool() && probe.value("kind").toString() == "uber", "probe: UberSDR");
    CHECK(probe.value("users").toInt() == 3 && probe.value("usersMax").toInt() == 10, "probe: UberSDR users");

    audio.clear();
    meterDbm = true;
    RemoteRx::Receiver u{"u1", "Mock Uber", QStringLiteral("http://127.0.0.1:%1").arg(uber.port()), QString(), "uber"};
    rx.start(u, "VE3NSV", 24000, RemoteRxProto::tuneFor("LSB", 7185000, true, -2700, -50, 0), 600);
    waitFor([&]() { return audio.size() > 24000; });
    const QUrlQuery q(QUrl(uber.wsPaths.value(0)));
    CHECK(!connReq.value("user_session_id").toString().isEmpty(), "Uber: /connection with a session id");
    CHECK(QUrl(uber.wsPaths.value(0)).path() == "/ws", "Uber: /ws");
    CHECK(q.queryItemValue("user_session_id") == connReq.value("user_session_id").toString(), "Uber: same session on /ws");
    CHECK(q.queryItemValue("frequency") == "7185000" && q.queryItemValue("mode") == "lsb"
          && q.queryItemValue("bandwidthLow") == "-2700" && q.queryItemValue("bandwidthHigh") == "-50", "Uber: tuning in the query");
    CHECK(q.queryItemValue("format") == "opus" && q.queryItemValue("version") == "4", "Uber: Opus, version 4");
    CHECK(audio.size() > 24000 && rx.state() == RemoteRx::Listening, "Uber: Opus decoded to audio");
    CHECK(!meterDbm && std::fabs(meter + 10.0f) < 0.1f, "Uber: level in dBFS");
    CHECK(rx.dailyLeftSecs() > 5390 && rx.dailyLeftSecs() <= 5400
          && rx.statusJson().value("dailyLeftS").toInt() == rx.dailyLeftSecs(), "Uber: daily allowance left");
    rx.tune(RemoteRxProto::tuneFor("USB", 14074000, true, 100, 2900, 0), 600);
    waitFor([&]() { return !uberMsgs.isEmpty(); });
    const QJsonObject tm = QJsonDocument::fromJson(uberMsgs.value(0).toUtf8()).object();
    CHECK(tm.value("type").toString() == "tune" && tm.value("frequency").toDouble() == 14074000
          && tm.value("mode").toString() == "usb" && tm.value("bandwidthHigh").toInt() == 2900, "Uber: tune message");
    rx.stop();

    allow = false;
    rx.start(u, QString(), 24000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
    waitFor([&]() { return rx.state() == RemoteRx::Waiting; });
    CHECK(rx.state() == RemoteRx::Waiting && rx.detail().contains("Maximum"), "Uber: refused - waits and retries");
    rx.stop();

    // A daily time limit (K1RA, 1.0.259): not asked again every 30 s.
    refuseWhy = "Daily limit reached";
    connPosts = 0;
    rx.start(u, QString(), 24000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
    waitFor([&]() { return rx.state() == RemoteRx::Waiting; });
    CHECK(rx.state() == RemoteRx::Waiting && rx.detail().contains("30 min"), "Uber: daily limit - waits 30 min");
    CHECK(rx.dailyLeftSecs() == 0, "Uber: daily limit - none left");
    rx.stop();
    // The vote started over, or the receiver picked again: still not asked.
    CHECK(connPosts == 1, "Uber: daily limit - asked once");
    {
        RemoteRx again;
        again.start(u, QString(), 24000, RemoteRxProto::tuneFor("USB", 14074000, false, 0, 0, 0), 600);
        waitFor([&]() { return connPosts > 1; }, 500);
        CHECK(connPosts == 1 && again.state() == RemoteRx::Waiting && again.detail().contains("in 30 min"),
              "Uber: daily limit - remembered when started again");
    }
    opus_encoder_destroy(enc);

    if (failures) { std::printf("%d failed\n", failures); return 1; }
    std::printf("remoterx: all passed\n");
    return 0;
}
