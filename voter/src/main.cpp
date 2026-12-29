// FlexWeb Receiver Voter: votes between online SDR receivers, no radio.
#include "voteengine.h"
#include "voterserver.h"
#include "../../include/wfweb_version.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QMutex>
#include <cstdio>

static VoterServer *g_server = nullptr;
static QFile *g_logFile = nullptr;
static QMutex g_logMutex;

static void handler(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    if (type == QtDebugMsg) return;
    const char *lvl = type == QtWarningMsg ? "WRN" : type == QtInfoMsg ? "INF" : "ERR";
    const QString line = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz ") + lvl + " " + msg;
    {
        QMutexLocker l(&g_logMutex);
        std::fprintf(stderr, "%s\n", qPrintable(line));
        if (g_logFile) { g_logFile->write(line.toUtf8() + '\n'); g_logFile->flush(); }
    }
    if (g_server) g_server->logLine(QDateTime::currentDateTime().toString("hh:mm:ss ") + msg);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName("flexweb-voter");
    app.setApplicationVersion(WFWEB_VERSION);
    QCommandLineParser p;
    p.setApplicationDescription("Votes between online SDR receivers (KiwiSDR, Web-888, UberSDR) and plays the best one in the browser.");
    p.addHelpOption();
    p.addVersionOption();
    p.addOption({{"p", "port"}, "Port of the page (default 8090).", "port", "8090"});
    p.addOption({"lan", "Let other devices on the network open the page (default: this computer only). There is no login."});
    p.addOption({{"l", "logfile"}, "Also write the log to this file.", "file"});
    p.process(app);
    if (p.isSet("logfile")) {
        g_logFile = new QFile(p.value("logfile"));
        if (!g_logFile->open(QIODevice::Append | QIODevice::Text)) { delete g_logFile; g_logFile = nullptr; }
    }
    qInstallMessageHandler(handler);

    VoteEngine engine;
    VoterServer server(&engine);
    g_server = &server;
    const quint16 port = quint16(p.value("port").toUInt());
    if (!server.listen(p.isSet("lan") ? QHostAddress::Any : QHostAddress::LocalHost, port)) {
        qCritical().noquote() << "Cannot listen on port" << port << "- is another copy running?";
        return 1;
    }
    qInfo().noquote() << QStringLiteral("Receiver Voter %1: open http://localhost:%2/ in a browser%3")
                             .arg(WFWEB_VERSION).arg(server.port())
                             .arg(p.isSet("lan") ? QStringLiteral(" (also reachable from the network, no login)") : QString());
    const int rc = app.exec();
    g_server = nullptr;
    return rc;
}
