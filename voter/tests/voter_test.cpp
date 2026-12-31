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
#include "directory.h"
#include "rxsource.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkProxyFactory>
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
        tcp.listen(QHostAddress::Any, 0);      // every address of this computer: macOS takes "localhost" as ::1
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

// A mock OpenWebRX: the handshake, a config with the band in use, ADPCM
// audio once the client has started the DSP and set an offset inside it.
class MockOwrx : public QObject
{
public:
    QTcpServer tcp;
    QWebSocketServer ws{QStringLiteral("mock"), QWebSocketServer::NonSecureMode};
    QPointer<QWebSocket> conn;
    QStringList texts;
    QString path;
    double center = 7100000, rate = 384000;
    bool tuned = false;
    QTimer pace;
    Speech speech{7, 200.0};
    int stepIndex = 0, predictor = 0, sinceSync = 0;
    MockOwrx()
    {
        tcp.listen(QHostAddress::LocalHost, 0);
        connect(&tcp, &QTcpServer::newConnection, this, [this]() {
            while (QTcpSocket *s = tcp.nextPendingConnection())
                connect(s, &QTcpSocket::readyRead, this, [this, s]() { if (s->peek(4096).contains("\r\n\r\n")) { s->disconnect(this); ws.handleConnection(s); } });
        });
        connect(&ws, &QWebSocketServer::newConnection, this, [this]() {
            while (QWebSocket *c = ws.nextPendingConnection()) {
                conn = c;
                path = c->requestUrl().path();
                tuned = false;
                connect(c, &QWebSocket::disconnected, c, &QObject::deleteLater);
                connect(c, &QWebSocket::textMessageReceived, this, [this, c](const QString &t) {
                    texts << t;
                    if (t.startsWith("SERVER DE CLIENT")) { c->sendTextMessage("CLIENT DE SERVER server=openwebrx version=v1.2.90"); sendConfig(); }
                    if (t.contains("offset_freq")) tuned = true;
                });
            }
        });
        pace.setTimerType(Qt::PreciseTimer);
        connect(&pace, &QTimer::timeout, this, [this]() {
            QVector<qint16> pcm(480);                 // 40 ms at 12 kHz
            for (qint16 &v : pcm) v = speech.next();
            const QByteArray a = OwrxAdpcm::encode(pcm, stepIndex, predictor, sinceSync);
            if (conn && tuned) conn->sendBinaryMessage(QByteArray(1, char(2)) + a);
        });
        pace.start(40);
    }
    void sendConfig()
    {
        if (conn) conn->sendTextMessage(QStringLiteral("{\"type\":\"config\",\"value\":{\"center_freq\":%1,\"samp_rate\":%2,\"audio_compression\":\"adpcm\"}}").arg(center, 0, 'f', 0).arg(rate, 0, 'f', 0));
    }
    QString url() const { return QStringLiteral("http://127.0.0.1:%1/").arg(tcp.serverPort()); }
};

static QByteArray fixture(const char *name)
{
    QFile f(QStringLiteral(VOTER_TEST_DATA) + '/' + name);
    f.open(QIODevice::ReadOnly);
    return f.readAll();
}

static void testParts()
{
    using namespace DirectoryParse;
    // The public lists.
    const QVector<Entry> rb = parseReceiverbook(fixture("receiverbook.html"));
    CHECK(rb.size() == 7, "receiverbook: KiwiSDR and OpenWebRX taken, WebSDR left out");
    CHECK(rb[0].kind == "kiwi" && rb[0].urls[0] == "http://sdr.example.org:8073" && rb[1].urls[0] == "http://sdr.example.org:8075", "receiverbook: links cleaned");
    CHECK(rb[0].hasPos && std::fabs(rb[0].lat - 43.5) < 1e-6 && std::fabs(rb[0].lon + 72.9) < 1e-6, "receiverbook: position (lon, lat)");
    const QVector<Entry> w = parseRx888(fixture("rx888.json"));
    CHECK(w.size() == 2 && w[0].kind == "web888" && w[0].users == 11 && w[0].usersMax == 12 && w[0].snr == 16 && w[0].status == "up", "Web-888 list: users, SNR, up");
    CHECK(w[0].covers(7185000) && !w[0].covers(50000000) && std::fabs(w[0].lat - 58.085) < 1e-6 && w[1].status == "down", "Web-888 list: bands, position, one down");
    const QVector<Entry> u = parseUber(fixture("ubersdr.json"));
    CHECK(u.size() == 1 && u[0].kind == "uber" && u[0].urls[0] == "https://w9xxx.example.org" && u[0].users == 2 && u[0].usersMax == 20, "UberSDR list: link, users");
    CHECK(u[0].note.contains("session limit 60 min") && u[0].status == "up" && u[0].covers(14200000), "UberSDR list: session limit, coverage");
    CHECK(parseReceiverbook("<html>nothing</html>").isEmpty() && parseRx888("{").isEmpty() && parseUber("[]").isEmpty(), "a list that is not one gives nothing");

    // One site, several receivers = one entry.
    const QVector<Entry> g = groupSites(rb);
    int k9 = -1, n9 = -1, plain = 0;
    for (int i = 0; i < g.size(); ++i) {
        if (g[i].name.startsWith("K9ZZZ")) k9 = i;
        if (g[i].name.startsWith("N9YYY")) n9 = i;
        if (g[i].name.contains("Tauranga")) ++plain;
    }
    CHECK(k9 >= 0 && g[k9].urls.size() == 2 && g[k9].name == "K9ZZZ Somewhere, Vermont, USA", "grouping: the same host on two ports is one entry, numbering off its name");
    CHECK(n9 >= 0 && g[n9].urls.size() == 2, "grouping: numbered names at one place are one entry");
    CHECK(plain == 2, "grouping: an unnumbered shared name is not a site");
    CHECK(g.size() == 5, "grouping: five entries from seven");

    // What a receiver says of itself.
    Entry e = rb[2];
    applyKiwiStatus(e, "status=active\noffline=no\nname=X\nusers=4\nusers_max=4\nbands=0-30000000\ngps=(42.03, -72.5)\nsnr=28,25\next_api=1\n");
    CHECK(e.status == "up" && e.full() && e.covers(7185000) && e.snr == 25, "KiwiSDR /status: up, full, bands, SNR");
    applyKiwiStatus(e, "status=active\noffline=no\nusers=1\nusers_max=4\next_api=0\n");
    CHECK(e.note.contains("no outside programs"), "KiwiSDR /status: one that allows no outside programs says so");
    Entry o = rb[6];
    applyOwrxStatus(o, R"({"receiver":{"name":"x"},"max_clients":20,"sdrs":[{"name":"a","profiles":[{"name":"40m","center_freq":7100000,"sample_rate":384000},{"name":"2m","center_freq":145000000,"sample_rate":2400000}]}]})");
    CHECK(o.status == "up" && o.covers(7185000) && o.covers(145500000) && !o.covers(14200000), "OpenWebRX status.json: the bands of its profiles");
    applyOwrxStatus(o, "<html>");
    CHECK(o.status == "down", "OpenWebRX: something else answering is not one");

    double lat = 0, lon = 0;
    CHECK(gridToLatLon("FN25", lat, lon) && std::fabs(lat - 45.5) < 1e-6 && std::fabs(lon + 75.0) < 1e-6 && !gridToLatLon("ZZ99", lat, lon), "grid to position");
    CHECK(std::fabs(distanceKm(45.5, -75.0, 43.5, -72.9) - 277.0) < 8.0, "distance");

    // Country from position (nearest city), also close to a border.
    CHECK(countryAt(43.65, -79.38) == "Canada" && countryAt(43.5, -72.9) == "United States" && countryAt(42.9, -78.9) == "United States"
          && countryAt(45.42, -75.69) == "Canada" && countryAt(51.5, -0.12) == "United Kingdom" && countryAt(-37.7, 176.2) == "New Zealand",
          "country from position");

    // The finder's sort orders.
    {
        QNetworkAccessManager nam;
        Directory dir(&nam, QString());
        dir.setHome("FN25");
        QVector<Entry> es;
        const auto add = [&](const char *name, double la, double lo, int snr) {
            Entry e; e.kind = "kiwi"; e.name = name; e.urls << QStringLiteral("http://%1.example:8073").arg(es.size());
            e.lat = la; e.lon = lo; e.hasPos = true; e.snr = snr; e.status = "up"; es << e;
        };
        add("zulu", 45.4, -75.7, 10);       // Ottawa: nearest
        add("Alpha", 51.5, -0.1, 30);       // London
        add("mike", 40.7, -74.0, 20);       // New York
        Entry nopos; nopos.kind = "kiwi"; nopos.name = "bravo"; nopos.urls << "http://9.example:8073"; nopos.status = "up"; es << nopos;
        dir.setEntries(es);
        const auto order = [&](const char *sort) {
            QString s;
            for (const QJsonValue &v : dir.query({{"sort", sort}, {"limit", 50}})["rows"].toArray()) s += v.toObject()["name"].toString().left(1);
            return s;
        };
        CHECK(order("distance") == "zmAb", "sort: nearest first, place not known last");
        CHECK(order("snr") == "Amzb", "sort: best SNR first");
        CHECK(order("name") == "Abmz", "sort: by name, capitals or not");
        CHECK(order("country") == "zAmb", "sort: by country (Canada, United Kingdom, United States), place not known last");
        CHECK(dir.query({{"sort", "country"}})["rows"].toArray()[0].toObject()["country"].toString() == "Canada", "rows carry the country");
    }

    // OpenWebRX audio: the decoder against the encoder, in odd-sized pieces.
    QVector<qint16> pcm(6000);
    for (int i = 0; i < pcm.size(); ++i) pcm[i] = qint16(9000 * std::sin(2 * M_PI * 440 * i / 12000.0));
    int si = 0, pr = 0, ss = 0;
    const QByteArray enc = OwrxAdpcm::encode(pcm, si, pr, ss);
    OwrxAdpcm dec;
    QVector<qint16> out;
    for (int at = 0; at < enc.size(); at += 37) out += dec.decode(reinterpret_cast<const uchar *>(enc.constData()) + at, qMin(37, enc.size() - at));
    double err = 0, sig = 0;
    for (int i = 200; i < out.size(); ++i) { err += double(out[i] - pcm[i]) * (out[i] - pcm[i]); sig += double(pcm[i]) * pcm[i]; }
    CHECK(out.size() == pcm.size() && 10 * std::log10(sig / err) > 25.0, "OpenWebRX ADPCM decodes (SYNC blocks, any packet split)");

    RemoteRxProto::Tune t = RemoteRxProto::tuneFor("LSB", 7185000, false, 0, 0, 2700);
    QJsonObject p = QJsonDocument::fromJson(OwrxSource::tuneJson(t, 600, 7100000, 384000)).object()["params"].toObject();
    CHECK(p["offset_freq"].toInt() == 85000 && p["mod"].toString() == "lsb" && p["low_cut"].toInt() == -2800 && p["high_cut"].toInt() == -100, "OpenWebRX tuning: offset from its centre, mode, filter");
    CHECK(OwrxSource::tuneJson(t, 600, 14200000, 384000).isEmpty(), "OpenWebRX tuning: outside its band in use = no tuning");
    p = QJsonDocument::fromJson(OwrxSource::tuneJson(RemoteRxProto::tuneFor("CW", 7030000, false, 0, 0, 500), 600, 7100000, 384000)).object()["params"].toObject();
    CHECK(p["mod"].toString() == "cw" && p["offset_freq"].toInt() == -70600 && p["low_cut"].toInt() == 350 && p["high_cut"].toInt() == 850, "OpenWebRX tuning: CW at the pitch");

    // The client against a mock receiver.
    MockOwrx mock;
    OwrxSource src(nullptr);
    QByteArray audio;
    QObject::connect(&src, &RxSource::audio, [&](const QByteArray &a) { audio += a; });
    RemoteRx::Receiver r{"o1", "Mock OWRX", mock.url(), "", "owrx"};
    src.start(r, "N0CALL", 24000, t, 600);
    CHECK(waitFor([&]() { return src.state() == RemoteRx::Listening && audio.size() > 24000; }), "OpenWebRX: connects, tunes, audio at the voter's rate");
    const QString all = mock.texts.join('\n');
    CHECK(mock.path == "/ws/" && all.startsWith("SERVER DE CLIENT client=flexweb-voter type=receiver") && all.contains("\"output_rate\":12000"), "OpenWebRX: handshake and rates");
    CHECK(all.indexOf("\"action\":\"start\"") > 0 && all.indexOf("\"action\":\"start\"") < all.indexOf("offset_freq") && !all.contains("selectprofile"), "OpenWebRX: DSP started, then tuned; the profile is never changed");
    // Somebody moves the shared receiver to another band.
    mock.center = 14200000;
    mock.sendConfig();
    CHECK(waitFor([&]() { return src.state() == RemoteRx::Waiting; }) && src.detail().contains("does not cover"), "OpenWebRX: its band moved away = waiting, with the reason");
    mock.center = 7150000;
    mock.sendConfig();
    audio.clear();
    CHECK(waitFor([&]() { return src.state() == RemoteRx::Listening && !audio.isEmpty(); }), "OpenWebRX: heard again when its band is back");
    if (mock.conn) mock.conn->sendTextMessage("{\"type\":\"backoff\",\"reason\":\"Too many clients\"}");
    CHECK(waitFor([&]() { return src.state() == RemoteRx::Waiting; }) && src.detail().contains("Too many clients"), "OpenWebRX: a refusal is shown in the receiver's words");
    src.stop();
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (!qEnvironmentVariableIsSet("VOTER_DEMO")) testParts();
    QTemporaryDir dir;
    qputenv("VOTER_CONFIG_DIR", dir.path().toLocal8Bit());

    MockKiwi good(1, 150.0), poor(2, 1500.0);     // the same station, 20 dB apart in noise
    VoteEngine engine;
    Directory directory(engine.network(), QString());
    engine.setDirectory(&directory);
    VoterServer server(&engine, &directory);
    server.setReleaseMs(300);
    // VOTER_DEMO=<port>: the page on that port with the two mock receivers
    // saved, kept running to be looked at in a browser.
    if (qEnvironmentVariableIsSet("VOTER_DEMO")) {
        if (qEnvironmentVariableIsSet("VOTER_DEMO_PROXY")) QNetworkProxyFactory::setUseSystemConfiguration(true);
        server.listen(QHostAddress::LocalHost, quint16(qEnvironmentVariableIntValue("VOTER_DEMO")));
        engine.command({{"cmd", "setStation"}, {"callsign", "N0CALL"}, {"grid", "FN25"}});
        engine.command({{"cmd", "addReceiver"}, {"name", "Mock good"}, {"url", good.url()}, {"kind", "kiwi"}});
        engine.command({{"cmd", "addReceiver"}, {"name", "Mock poor"}, {"url", poor.url()}, {"kind", "kiwi"}});
        return app.exec();
    }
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

    // Noise reduction after the vote: NR2, then NNR, then off; the audio keeps coming in real time.
    const auto nrKind = [&]() { return vote.contains("nr") ? vote["nr"].toObject()["kind"].toInt(-1) : -1; };
    const auto flows = [&]() {
        QElapsedTimer nt; nt.start();
        const qint64 n0 = audioSamples; const double p0 = sumSq;
        waitFor([&]() { return nt.elapsed() >= 2000; }, 3000);
        const double r = (audioSamples - n0) * 1000.0 / nt.elapsed();
        return std::fabs(r - VoteEngine::kRate) < VoteEngine::kRate * 0.08 && sumSq > p0;
    };
    send({{"cmd", "setNr"}, {"nnr", 1}, {"nrKind", 1}});
    CHECK(waitFor([&]() { return nrKind() == 1; }, 8000) && config["nr"].toObject()["nnr"].toInt() == 1, "noise reduction: NR2 runs");
    CHECK(vote["nr"].toObject()["delayMs"].toInt() > 0 && flows(), "NR2: audio in real time, its delay is told");
    send({{"cmd", "setNr"}, {"nnr", 1}, {"nrKind", 0}, {"nnrModel", 0}});
    CHECK(waitFor([&]() { return nrKind() == 0; }, 8000), "noise reduction: NNR runs");
    std::printf("     NNR Standard load %d %% of real time\n", vote["nr"].toObject()["load"].toInt());
    CHECK(flows(), "NNR: audio in real time");
    send({{"cmd", "setNr"}, {"nrKind", 7}, {"nnrStrength", 500}});
    CHECK(waitFor([&]() { return config["nr"].toObject()["nnrStrength"].toInt() == 100 || nrKind() == 0; }, 3000) && config["nr"].toObject()["nrKind"].toInt() <= 1, "a setting out of range is brought within it");
    send({{"cmd", "setNr"}, {"nnr", 0}});
    CHECK(waitFor([&]() { return !vote.contains("nr") && config["nr"].toObject()["nnr"].toInt() == 0; }, 5000) && flows(), "noise reduction off: audio goes on");

    // Retune: both follow, the connections are kept.
    good.cmds.clear(); poor.cmds.clear();
    send({{"cmd", "setTune"}, {"hz", 14200000}, {"mode", "USB"}});
    CHECK(waitFor([&]() { return good.cmds.join('\n').contains("freq=14200.000") && poor.cmds.join('\n').contains("freq=14200.000"); }), "a retune reaches both receivers");
    CHECK(good.cmds.join('\n').contains("SET mod=usb low_cut=100 high_cut=2800") && good.connects == 1, "USB at the mode's usual width, same connection");

    // TRIM: kept per receiver, within +-15 dB.
    auto trimOf = [&](const QString &id) {
        for (const QJsonValue &v : config["receivers"].toArray()) if (v.toObject()["id"].toString() == id) return v.toObject()["trim"].toInt();
        return -99;
    };
    send({{"cmd", "setTrim"}, {"id", poorId}, {"db", 40}});
    CHECK(waitFor([&]() { return trimOf(poorId) == 15; }) && trimOf(goodId) == 0, "a trim is kept for its receiver, within 15 dB");
    send({{"cmd", "setTrim"}, {"id", poorId}, {"db", 0}});
    CHECK(waitFor([&]() { return trimOf(poorId) == 0; }), "and taken off again");

    // Favourites: kept apart from the list, the password never sent to the page.
    auto favs = [&]() { return config["favourites"].toArray(); };
    const QString goodUrl = [&]() { for (const QJsonValue &v : config["receivers"].toArray()) if (v.toObject()["id"].toString() == goodId) return v.toObject()["url"].toString(); return QString(); }();
    send({{"cmd", "setFavourite"}, {"url", goodUrl}, {"name", "Good"}, {"kind", "kiwi"}, {"on", true}});
    send({{"cmd", "setFavourite"}, {"url", goodUrl}, {"name", "Good"}, {"kind", "kiwi"}, {"on", true}});
    send({{"cmd", "setFavourite"}, {"url", "http://fav.example:8073"}, {"name", "Fav"}, {"kind", "kiwi"}, {"on", true}});
    CHECK(waitFor([&]() { return favs().size() == 2; }) && !favs()[0].toObject().contains("password") && !favs()[1].toObject().contains("password"), "favourites are kept once each, without their password");
    send({{"cmd", "addFavourite"}, {"url", "http://fav.example:8073"}});
    CHECK(waitFor([&]() { return config["receivers"].toArray().size() == 3 && config["receivers"].toArray()[2].toObject()["member"].toBool(); }), "a favourite is put into the list and the vote");
    send({{"cmd", "removeReceiver"}, {"id", config["receivers"].toArray()[2].toObject()["id"].toString()}});
    CHECK(waitFor([&]() { return config["receivers"].toArray().size() == 2; }) && favs().size() == 2, "removed from the list, it stays a favourite");
    send({{"cmd", "setFavourite"}, {"url", "http://fav.example:8073"}, {"on", false}});
    CHECK(waitFor([&]() { return favs().size() == 1; }), "a favourite is taken off");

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

    // AUTOMATIC: receivers from the lists are brought in while listening; one
    // it added that goes offline is dropped; a full one is kept and shown.
    {
        MockKiwi a(3, 200.0), b(4, 400.0);
        QVector<DirectoryParse::Entry> es;
        for (MockKiwi *k : {&a, &b}) {
            DirectoryParse::Entry e;
            e.kind = "kiwi"; e.name = k == &a ? "Auto A" : "Auto B"; e.urls << (k == &a ? k->url() : k->url().replace("127.0.0.1", "localhost"));   // two hosts: two sites
            e.status = "up"; e.users = 0; e.usersMax = 4; e.bands.append({0, 30e6}); e.snr = 20;
            es << e;
        }
        DirectoryParse::Entry full = es[0];
        full.name = "Full one"; full.urls = QStringList{"http://127.0.0.9:9"}; full.users = 4;
        es << full;
        directory.setEntries(es);
        send({{"cmd", "listen"}, {"on", true}});
        send({{"cmd", "setAuto"}, {"on", true}, {"target", 3}});
        CHECK(waitFor([&]() { return a.conn && b.conn && config["receivers"].toArray().size() == 3; }, 10000), "automatic: receivers from the lists are added and connected");
        bool flagged = false, fullAdded = false;
        for (const QJsonValue &v : config["receivers"].toArray()) {
            flagged = flagged || v.toObject()["auto"].toBool();
            fullAdded = fullAdded || v.toObject()["name"].toString() == "Full one";
        }
        CHECK(flagged && !fullAdded, "automatic: marked AUTO; a full receiver is not picked");
        send({{"cmd", "setAuto"}, {"on", false}});
        send({{"cmd", "listen"}, {"on", false}});
        waitFor([&]() { return !engine.listening(); });
    }

    std::printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
