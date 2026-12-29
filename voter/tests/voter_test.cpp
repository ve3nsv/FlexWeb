// The standalone voter end to end, in one process: two mock KiwiSDRs on
// loopback (the handshake of tests/remoterx_test.cpp), the engine, its web
// server, and a WebSocket client standing in for the page. Checked: the
// page's files and config, a receiver added and probed, the password never
// sent back, listening connects both receivers on the set frequency, voted
// audio arrives in real time, the better receiver is the one heard, a retune
// reaches both, one receiver alone still plays, and the receivers are
// released when nobody listens.
#include "voteengine.h"
#include "voterserver.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QWebSocket>
#include <QWebSocketServer>
#include <QtEndian>

#include <cmath>
#include <cstdio>
#include <functional>
#include <random>

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { std::printf("FAIL %s\n", msg); ++failures; } else std::printf("ok   %s\n", msg); } while (0)

static bool waitFor(const std::function<bool()> &f, int ms = 5000)
{
    QElapsedTimer t;
    t.start();
    while (!f() && t.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return f();
}

// A voice-like signal: harmonics of a 120 Hz pitch in syllables, 4 s of
// speech then 2 s of pause, in noise. The same "station" on every receiver,
// each with its own noise level.
struct Speech {
    double t = 0;
    std::mt19937 rng;
    double noise;
    Speech(unsigned seed, double noiseAmp) : rng(seed), noise(noiseAmp) {}
    qint16 next()
    {
        t += 1.0 / 12000.0;
        const double cyc = std::fmod(t, 6.0);
        double v = 0;
        if (cyc < 4.0) {
            const double syl = 0.5 + 0.5 * std::sin(2 * M_PI * 3.0 * t);
            for (int h = 1; h <= 18; ++h) v += std::sin(2 * M_PI * 120.0 * h * t) / h;
            v *= 3000.0 * syl;
        }
        std::normal_distribution<double> n(0.0, noise);
        return qint16(qBound(-32000.0, v + n(rng), 32000.0));
    }
};

class MockKiwi : public QObject
{
public:
    QTcpServer tcp;
    QWebSocketServer ws{QStringLiteral("mock"), QWebSocketServer::NonSecureMode};
    QPointer<QWebSocket> conn;
    QStringList cmds;
    int connects = 0;
    Speech speech;
    QTimer pace;
    QElapsedTimer clock;
    qint64 sent = 0;

    MockKiwi(unsigned seed, double noise) : speech(seed, noise)
    {
        tcp.listen(QHostAddress::LocalHost, 0);
        connect(&tcp, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket *s = tcp.nextPendingConnection())
                connect(s, &QTcpSocket::readyRead, this, [this, s]() { serve(s); });
        });
        connect(&ws, &QWebSocketServer::newConnection, this, [this]() {
            while (QWebSocket *c = ws.nextPendingConnection()) {
                conn = c;
                ++connects;
                connect(c, &QWebSocket::disconnected, c, &QObject::deleteLater);
                cmds.clear();
                c->sendBinaryMessage("MSG sample_rate=12001.135");
                c->sendBinaryMessage("MSG reason_disabled= down=0");
                connect(c, &QWebSocket::textMessageReceived, this, [this, c](const QString &t) {
                    cmds << t;
                    if (t.startsWith("SET auth")) {
                        c->sendBinaryMessage("MSG badp=0");
                        c->sendBinaryMessage("MSG rx_chans=4 chan_no_pwd=0 is_local=0,0,0 max_camp=4");
                        c->sendBinaryMessage("MSG center_freq=15000000 bandwidth=30000000 adc_clk_nom=66666600");
                        c->sendBinaryMessage("MSG audio_init=0 audio_rate=12000");
                    }
                });
            }
        });
        clock.start();
        pace.setTimerType(Qt::PreciseTimer);
        connect(&pace, &QTimer::timeout, this, [this]() {
            // Real time: 512-sample frames as the clock allows.
            while (sent + 512 <= clock.elapsed() * 12) {
                QByteArray f("SND");
                f.append(char(0x00));
                f.append("\x01\x00\x00\x00", 4);
                f.append(char(0x02));
                f.append(char(0x9e));
                for (int i = 0; i < 512; ++i) { const qint16 v = speech.next(); f.append(char((v >> 8) & 0xff)); f.append(char(v & 0xff)); }
                sent += 512;
                if (conn && cmds.join('\n').contains("SET mod=")) conn->sendBinaryMessage(f);
            }
        });
        pace.start(10);
    }
    QString url() const { return QStringLiteral("http://127.0.0.1:%1").arg(tcp.serverPort()); }
    void serve(QTcpSocket *s)
    {
        const QByteArray head = s->peek(65536);
        if (head.indexOf("\r\n\r\n") < 0) return;
        if (head.toLower().contains("upgrade: websocket")) { s->disconnect(this); ws.handleConnection(s); return; }
        s->readAll();
        const QByteArray body = head.startsWith("GET /status") ? "status=active\noffline=no\nname=Mock Kiwi\nusers=1\nusers_max=4\nloc=Here\n" : "";
        s->write((body.isEmpty() ? QByteArray("HTTP/1.1 404 Not Found") : QByteArray("HTTP/1.1 200 OK"))
                 + "\r\nServer: KiwiSDR_v1.800\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
        s->flush();
        s->disconnectFromHost();
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    qputenv("VOTER_CONFIG_DIR", dir.path().toLocal8Bit());

    MockKiwi good(1, 150.0), poor(2, 1500.0);     // the same station, 20 dB apart in noise
    VoteEngine engine;
    VoterServer server(&engine);
    server.setReleaseMs(300);
    CHECK(server.listen(QHostAddress::LocalHost, 0), "server listens");
    const QString base = QStringLiteral("127.0.0.1:%1").arg(server.port());

    // The page's files.
    QNetworkAccessManager nam;
    QNetworkReply *rep = nam.get(QNetworkRequest(QUrl("http://" + base + "/")));
    waitFor([&]() { return rep->isFinished(); });
    CHECK(rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200 && rep->readAll().contains("<!DOCTYPE html>"), "page served");
    rep = nam.get(QNetworkRequest(QUrl("http://" + base + "/../../etc/passwd")));
    waitFor([&]() { return rep->isFinished(); });
    CHECK(rep->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404, "nothing outside the page's files");

    // Another site's page may not open the socket.
    QWebSocket foreign(QStringLiteral("http://evil.example"));
    bool foreignOpen = false, foreignDone = false;
    QObject::connect(&foreign, &QWebSocket::connected, [&]() { foreignOpen = true; });
    QObject::connect(&foreign, QOverload<QAbstractSocket::SocketError>::of(&QWebSocket::error), [&](QAbstractSocket::SocketError) { foreignDone = true; });
    QObject::connect(&foreign, &QWebSocket::disconnected, [&]() { foreignDone = true; });
    foreign.open(QUrl("ws://" + base + "/ws"));
    waitFor([&]() { return foreignOpen || foreignDone; }, 3000);
    CHECK(!foreignOpen, "a foreign origin is refused");

    QWebSocket page(QStringLiteral("http://") + base);
    QJsonObject config, vote, probe, refused;
    qint64 audioSamples = 0;
    int badFrames = 0;
    double sumSq = 0;
    QObject::connect(&page, &QWebSocket::textMessageReceived, [&](const QString &t) {
        const QJsonObject o = QJsonDocument::fromJson(t.toUtf8()).object();
        const QString type = o["type"].toString();
        if (type == "config") config = o;
        else if (type == "vote") vote = o;
        else if (type == "probe") probe = o;
        else if (type == "refused") refused = o;
    });
    QObject::connect(&page, &QWebSocket::binaryMessageReceived, [&](const QByteArray &b) {
        if (b.size() < 8 || quint8(b[0]) != 0x02 || (b.size() - 6) % 2) { ++badFrames; return; }
        const qint16 *x = reinterpret_cast<const qint16 *>(b.constData() + 6);
        const int n = (b.size() - 6) / 2;
        for (int i = 0; i < n; ++i) sumSq += double(x[i]) * x[i];
        audioSamples += n;
    });
    page.open(QUrl("ws://" + base + "/ws"));
    CHECK(waitFor([&]() { return !config.isEmpty(); }), "page connects and gets the settings");
    CHECK(config["rate"].toInt() == VoteEngine::kRate && config["receivers"].toArray().isEmpty(), "settings: rate, no receivers yet");
    const auto send = [&](const QJsonObject &o) { page.sendTextMessage(QJsonDocument(o).toJson(QJsonDocument::Compact)); };

    send({{"cmd", "probe"}, {"url", good.url()}});
    CHECK(waitFor([&]() { return !probe.isEmpty(); }) && probe["ok"].toBool() && probe["kind"].toString() == "kiwi", "probe: a KiwiSDR");

    send({{"cmd", "setStation"}, {"callsign", "n0call"}});
    send({{"cmd", "setTune"}, {"hz", 7185000}, {"mode", "LSB"}, {"width", 2700}});
    send({{"cmd", "addReceiver"}, {"name", "Good"}, {"url", good.url()}, {"kind", "kiwi"}, {"password", "hunter2"}});
    send({{"cmd", "addReceiver"}, {"name", "Poor"}, {"url", poor.url()}, {"kind", "kiwi"}});
    CHECK(waitFor([&]() { return config["receivers"].toArray().size() == 2; }), "two receivers saved");
    const QByteArray cfgText = QJsonDocument(config).toJson();
    CHECK(!cfgText.contains("hunter2") && config["receivers"].toArray()[0].toObject()["hasPassword"].toBool(), "a password is never sent to the page");
    CHECK(config["callsign"].toString() == "N0CALL", "callsign saved");
    const QString goodId = config["receivers"].toArray()[0].toObject()["id"].toString();
    const QString poorId = config["receivers"].toArray()[1].toObject()["id"].toString();
    send({{"cmd", "addReceiver"}, {"name", "Again"}, {"url", good.url()}, {"kind", "kiwi"}});
    CHECK(waitFor([&]() { return !refused.isEmpty(); }) && config["receivers"].toArray().size() == 2, "the same receiver twice is refused");
    CHECK(good.connects == 0 && poor.connects == 0, "nobody listening: no receiver is contacted");

    // Listen.
    send({{"cmd", "listen"}, {"on", true}});
    CHECK(waitFor([&]() { return good.cmds.join('\n').contains("SET mod=") && poor.cmds.join('\n').contains("SET mod="); }), "listening connects both receivers");
    CHECK(good.cmds.join('\n').contains("SET mod=lsb low_cut=-2800 high_cut=-100 freq=7185.000"), "tuned to the set frequency, mode and filter");
    CHECK(good.cmds.join('\n').contains("SET ident_user=N0CALL") && good.cmds.value(0) == "SET auth t=kiwi p=hunter2", "callsign and password reach the receiver");
    waitFor([&]() { return audioSamples > 0; });
    QElapsedTimer t;
    t.start();
    const qint64 a0 = audioSamples;
    waitFor([&]() { return t.elapsed() >= 3000; }, 4000);
    const double rate = (audioSamples - a0) * 1000.0 / t.elapsed();
    std::printf("     audio rate %.0f samples/s\n", rate);
    CHECK(badFrames == 0 && std::fabs(rate - VoteEngine::kRate) < VoteEngine::kRate * 0.05, "voted audio arrives in real time");
    // After a few overs the receiver with 20 dB less noise is the one heard.
    CHECK(waitFor([&]() {
        if (vote["heard"].toString() != goodId) return false;
        for (const QJsonValue &m : vote["members"].toArray())
            if (!m.toObject()["live"].toBool() || !m.toObject().contains("snr")) return false;
        return vote["members"].toArray().size() == 2;
    }, 30000), "the better receiver is heard, both are scored");
    double snrGood = 0, snrPoor = 0;
    for (const QJsonValue &m : vote["members"].toArray())
        (m.toObject()["id"].toString() == goodId ? snrGood : snrPoor) = m.toObject()["snr"].toDouble();
    std::printf("     SNR good %.1f dB, poor %.1f dB\n", snrGood, snrPoor);
    CHECK(snrGood > snrPoor + 5.0, "its signal to noise reads higher");
    CHECK(sumSq > 0, "the audio is not silence");

    // Retune: both follow, the connections are kept.
    good.cmds.clear(); poor.cmds.clear();
    send({{"cmd", "setTune"}, {"hz", 14200000}, {"mode", "USB"}});
    CHECK(waitFor([&]() { return good.cmds.join('\n').contains("freq=14200.000") && poor.cmds.join('\n').contains("freq=14200.000"); }), "a retune reaches both receivers");
    CHECK(good.cmds.join('\n').contains("SET mod=usb low_cut=100 high_cut=2800") && good.connects == 1, "USB at the mode's usual width, same connection");

    // Lock, then one receiver alone.
    send({{"cmd", "setVote"}, {"lock", poorId}});
    CHECK(waitFor([&]() { return vote["heard"].toString() == poorId; }, 10000), "LOCK plays the locked receiver");
    send({{"cmd", "setVote"}, {"lock", ""}});
    send({{"cmd", "setMember"}, {"id", poorId}, {"on", false}});
    CHECK(waitFor([&]() { return !poor.conn && vote["members"].toArray().size() == 1; }), "a receiver taken out of the vote is released");
    const qint64 a1 = audioSamples;
    const double s1 = sumSq;
    CHECK(waitFor([&]() { return vote["heard"].toString() == goodId && audioSamples > a1 + VoteEngine::kRate && sumSq > s1; }, 10000), "one receiver alone still plays");
    CHECK(good.connects == 1, "the other kept its connection");

    send({{"cmd", "setTune"}, {"hz", 1}});
    refused = QJsonObject();
    CHECK(waitFor([&]() { return !refused.isEmpty(); }), "a frequency out of range is refused");

    // Nobody listening: the receivers are let go.
    send({{"cmd", "listen"}, {"on", false}});
    CHECK(waitFor([&]() { return !good.conn && !engine.listening(); }), "nobody listening: the receivers are released");
    send({{"cmd", "removeReceiver"}, {"id", goodId}});
    CHECK(waitFor([&]() { return config["receivers"].toArray().size() == 1; }), "a receiver removed");

    std::printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
