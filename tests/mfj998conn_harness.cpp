// Drives Mfj998Connection (src/mfj998connection.cpp) against a simulated
// MFJ-998 on a pty (tests/mfj998_sim.py, tests/test_mfj998.py). The
// connection runs on a thread of its own and is called the way webServer
// calls it (mfjCall / mfjPost). Commands on stdin, one a line:
//   control <cUp|cDown|lUp|lDown|cSide|store>   bypass   restore   tune
//   tx <0|1>   power <watts>   reads <0|1>   snap   quit
// Output, one a line: "LOG <ms> <text>", "LC <ms> <lUh> <cPf>",
// "RESULT <what> <ok|refused> <reason>", "SNAP <json>".

#include "mfj998connection.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QMutex>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <QThread>

#include <cstdio>
#include <unistd.h>

static QElapsedTimer g_clock;

static void out(const QString &line)
{
    // One write a line, under a lock: the tuner thread logs while the main
    // thread prints a SNAP, and a SNAP over 1 kB was split by a log line.
    static QMutex mutex;
    QMutexLocker lock(&mutex);
    const QByteArray b = line.toUtf8() + '\n';
    std::fwrite(b.constData(), 1, size_t(b.size()), stdout);
    std::fflush(stdout);
}

static void handler(QtMsgType, const QMessageLogContext &, const QString &msg)
{
    out(QStringLiteral("LOG %1 %2").arg(g_clock.elapsed()).arg(msg));
}

template <typename F> static bool call(Mfj998Connection *m, F f)
{
    bool r = false;
    QMetaObject::invokeMethod(m, [&r, &f]() { r = f(); }, Qt::BlockingQueuedConnection);
    return r;
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    g_clock.start();
    qInstallMessageHandler(handler);
    if (argc < 2) { std::fprintf(stderr, "usage: harness <port>\n"); return 2; }

    auto *m = new Mfj998Connection();
    m->setReadsEnabled(true);
    m->setControlAllowed(true);
    m->setTuneAllowed(true);
    QThread thread;
    m->moveToThread(&thread);
    thread.start(QThread::HighPriority);

    QJsonObject last;
    double lastL = -2, lastC = -2;
    QObject::connect(m, &Mfj998Connection::statusChanged, &app, [&](const QJsonObject &o) {
        last = o;
        const QJsonObject lc = o["lc"].toObject();
        const double l = lc.contains("lUh") ? lc["lUh"].toDouble() : -1;
        const double c = lc.contains("cPf") ? lc["cPf"].toDouble() : -1;
        if (l != lastL || c != lastC) {
            lastL = l; lastC = c;
            out(QStringLiteral("LC %1 %2 %3").arg(g_clock.elapsed()).arg(l).arg(c));
        }
    });
    const QString port = QString::fromLocal8Bit(argv[1]);
    QMetaObject::invokeMethod(m, [m, port]() { m->open(port); }, Qt::QueuedConnection);

    QSocketNotifier stdinNote(STDIN_FILENO, QSocketNotifier::Read);
    QByteArray buf;
    QObject::connect(&stdinNote, &QSocketNotifier::activated, &app, [&]() {
        char tmp[512];
        const ssize_t n = ::read(STDIN_FILENO, tmp, sizeof tmp);
        if (n <= 0) { app.quit(); return; }
        buf.append(tmp, int(n));
        int nl;
        while ((nl = buf.indexOf('\n')) >= 0) {
            const QStringList w = QString::fromUtf8(buf.left(nl)).trimmed().split(QLatin1Char(' '), Qt::SkipEmptyParts);
            buf.remove(0, nl + 1);
            if (w.isEmpty()) continue;
            QString reason;
            bool ok = false;
            const QString cmd = w[0];
            if (cmd == "quit") { app.quit(); return; }
            if (cmd == "snap") { out("SNAP " + QString::fromUtf8(QJsonDocument(last).toJson(QJsonDocument::Compact))); continue; }
            if (cmd == "reads") {              // reads 0: receive only, nothing sent
                const bool on = w.value(1) != "0";
                QMetaObject::invokeMethod(m, [m, on]() { m->setReadsEnabled(on); }, Qt::BlockingQueuedConnection);
                out(QStringLiteral("RESULT reads ok"));
                continue;
            }
            if (cmd == "tx") {                 // the radio's keying, as webServer::updateTunerTx tells it
                const bool on = w.value(1) != "0";
                QMetaObject::invokeMethod(m, [m, on]() { m->setRadioKeyed(on); }, Qt::BlockingQueuedConnection);
                out(QStringLiteral("RESULT tx ok"));
                continue;
            }
            if (cmd == "quiet") {              // the page's "No tuner reads while transmitting"
                const bool on = w.value(1) != "0";
                QMetaObject::invokeMethod(m, [m, on]() { m->setQuietOnAir(on); }, Qt::BlockingQueuedConnection);
                out(QStringLiteral("RESULT quiet ok"));
                continue;
            }
            if (cmd == "tune") ok = call(m, [&]() { return m->requestTune(&reason); });
            else if (cmd == "bypass") ok = call(m, [&]() { return m->requestBypass(&reason); });
            else if (cmd == "restore") ok = call(m, [&]() { return m->requestRestore(&reason); });
            else if (cmd == "control") {
                using C = Mfj998::Control;
                const QString a = w.value(1);
                C c = a == "cUp" ? C::CUp : a == "cDown" ? C::CDown : a == "lUp" ? C::LUp : a == "lDown" ? C::LDown
                    : a == "cSide" ? C::CSideToggle : a == "ampRelay" ? C::AmpRelay : a == "mode" ? C::TuningMode
                    : C::StoreMemory;
                const int v = a == "mode" ? (w.value(2) == "semi" ? 1 : 0) : w.value(2).toInt();
                ok = call(m, [&]() { return m->requestControl(c, v, &reason); });
            }
            out(QStringLiteral("RESULT %1 %2 %3").arg(w.join('_')).arg(ok ? "ok" : "refused").arg(reason));
        }
    });

    const int rc = app.exec();
    QMetaObject::invokeMethod(m, [m]() { m->close(); }, Qt::BlockingQueuedConnection);
    QObject::connect(&thread, &QThread::finished, m, &QObject::deleteLater);
    thread.quit();
    thread.wait();
    return rc;
}
