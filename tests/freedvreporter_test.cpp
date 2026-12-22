// FreeDVReporter when the site does not answer (audit 4.7): each wait is
// longer than the last, and an opening that hangs is given up.
// Run by tests/test_freedvreporter.py.
#include "freedvreporter.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QTcpServer>
#include <cstdio>

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

static void spin(int ms)
{
    QEventLoop l;
    QTimer::singleShot(ms, &l, &QEventLoop::quit);
    l.exec();
}

// Times (ms) at which it started to connect, over ms.
static QVector<qint64> attempts(FreeDVReporter &r, int ms)
{
    QVector<qint64> at;
    QElapsedTimer t;
    t.start();
    const auto c = QObject::connect(&r, &SpotReporter::stateChanged, [&](SpotReporter::State s) {
        if (s == SpotReporter::Connecting) at << t.elapsed();
    });
    r.connectToService();
    spin(ms);
    QObject::disconnect(c);
    r.disconnectFromService();
    return at;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTcpServer srv;
    srv.listen(QHostAddress::LocalHost);
    const int port = srv.serverPort();

    // Accepts and says nothing: given up after the open timeout, then 2 s.
    {
        FreeDVReporter r;
        r.setStation("N0CALL", "AA00");
        r.setServer("127.0.0.1", port, 1000);
        const QVector<qint64> at = attempts(r, 3600);
        CHECK(at.size() == 2);
        if (at.size() == 2) CHECK(at[1] > 2800 && at[1] < 3500);
        spin(2500);         // disconnected by us: no more of it
        CHECK(r.state() == SpotReporter::Disconnected);
    }
    // Refuses: 2 s, then 4 s, not 2 s for ever.
    srv.close();
    {
        FreeDVReporter r;
        r.setStation("N0CALL", "AA00");
        r.setServer("127.0.0.1", port, 1000);
        const QVector<qint64> at = attempts(r, 9000);
        CHECK(at.size() == 3);
        for (qint64 v : at) std::printf("%lld ", (long long)v);
        if (at.size() == 3) { CHECK(at[1] > 1800 && at[1] < 2600); CHECK(at[2] - at[1] > 3700); }
    }
    std::printf(failures ? "%d failed\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
