// FlexWeb Receiver Voter: votes between online SDR receivers, no radio.
#include "voteengine.h"
#include "voterserver.h"
#include "directory.h"
#include "../../include/wfweb_version.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QMutex>
#include <QProcess>
#include <QNetworkProxyFactory>
#include <QStandardPaths>
#include <cstdio>

static VoterServer *g_server = nullptr;
static QFile *g_logFile = nullptr;
static QMutex g_logMutex;

// The log is kept beside the program, where it is easy to find: the folder
// of the .exe, of the AppImage, or the one holding the macOS app. A folder
// that cannot be written to (Program Files) leaves it in the data folder.
static QString logFolder(const QString &dataDir)
{
    if (qEnvironmentVariableIsSet("VOTER_CONFIG_DIR")) return dataDir;       // tests keep everything in one place
    QString dir = QCoreApplication::applicationDirPath();
    const QString appImage = QString::fromLocal8Bit(qgetenv("APPIMAGE"));
    if (!appImage.isEmpty()) dir = QFileInfo(appImage).absolutePath();
    const int bundle = dir.indexOf(QLatin1String(".app/Contents/MacOS"));
    if (bundle > 0) dir = QFileInfo(dir.left(bundle + 4)).absolutePath();
    QFile probe(dir + "/voter.log");
    if (probe.open(QIODevice::Append)) return dir;
    return dataDir;
}

static void handler(QtMsgType type, const QMessageLogContext &, const QString &msg)
{
    if (type == QtDebugMsg) return;
    // Qt's own note about a receiver whose name no longer resolves: no use to anyone.
    if (msg.startsWith(QLatin1String("QHttpNetworkConnectionPrivate"))) return;
    const char *lvl = type == QtWarningMsg ? "WRN" : type == QtInfoMsg ? "INF" : "ERR";
    const QString line = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss.zzz ") + lvl + " " + msg;
    {
        QMutexLocker l(&g_logMutex);
        std::fprintf(stderr, "%s\n", qPrintable(line));
        if (g_logFile) {
            // Kept to 5 MB: the file before it is kept once as .1.
            if (g_logFile->size() > 5 * 1024 * 1024) {
                const QString name = g_logFile->fileName();
                g_logFile->close();
                QFile::remove(name + ".1");
                QFile::rename(name, name + ".1");
                g_logFile->open(QIODevice::Append | QIODevice::Text);
            }
            g_logFile->write(line.toUtf8() + '\n');
            g_logFile->flush();
        }
    }
    if (g_server) g_server->logLine(QDateTime::currentDateTime().toString("hh:mm:ss ") + msg);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName("flexweb-voter");
    app.setApplicationVersion(FLEXWEB_VERSION);
    QCommandLineParser p;
    p.setApplicationDescription("Votes between online SDR receivers (KiwiSDR, Web-888, UberSDR, OpenWebRX) and plays the best one in the browser.");
    p.addHelpOption();
    p.addVersionOption();
    p.addOption({{"p", "port"}, "Port of the page (default 8090).", "port", "8090"});
    p.addOption({"lan", "Let other devices on the network open the page (default: this computer only). There is no login."});
    p.addOption({{"l", "logfile"}, "Log file (default: voter.log beside the program).", "file"});
    p.addOption({"no-log", "Keep no log file."});
    p.addOption({"no-browser", "Do not open the page in the browser at start."});
    p.process(app);
    QString dataDir = QString::fromLocal8Bit(qgetenv("VOTER_CONFIG_DIR"));
    if (dataDir.isEmpty()) dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dataDir);
    if (!p.isSet("no-log")) {
        g_logFile = new QFile(p.isSet("logfile") ? p.value("logfile") : logFolder(dataDir) + "/voter.log");
        if (!g_logFile->open(QIODevice::Append | QIODevice::Text)) { delete g_logFile; g_logFile = nullptr; }
    }
    qInstallMessageHandler(handler);

    QNetworkProxyFactory::setUseSystemConfiguration(true);     // a proxy set on this computer is used
    VoteEngine engine;
    Directory directory(engine.network(), dataDir + "/directory.json");
    engine.setDirectory(&directory);
    VoterServer server(&engine, &directory);
    g_server = &server;
    const quint16 port = quint16(p.value("port").toUInt());
    if (!server.listen(p.isSet("lan") ? QHostAddress::Any : QHostAddress::LocalHost, port)) {
        qCritical().noquote() << "Cannot listen on port" << port << "- is another copy running?";
        return 1;
    }
    qInfo().noquote() << QStringLiteral("Receiver Voter %1: open http://localhost:%2/ in a browser%3")
                             .arg(FLEXWEB_VERSION).arg(server.port())
                             .arg(p.isSet("lan") ? QStringLiteral(" (also reachable from the network, no login)") : QString());
    if (g_logFile) qInfo().noquote() << "Log file:" << g_logFile->fileName();
    if (!p.isSet("no-browser") && !qEnvironmentVariableIsSet("VOTER_NO_BROWSER")) {
        const QString url = QStringLiteral("http://localhost:%1/").arg(port);
#if defined(Q_OS_WIN)
        QProcess::startDetached(QStringLiteral("cmd"), {"/c", "start", "", url});
#elif defined(Q_OS_MACOS)
        QProcess::startDetached(QStringLiteral("open"), {url});
#else
        if (qEnvironmentVariableIsSet("DISPLAY") || qEnvironmentVariableIsSet("WAYLAND_DISPLAY"))
            QProcess::startDetached(QStringLiteral("xdg-open"), {url});
#endif
    }
    const int rc = app.exec();
    g_server = nullptr;
    return rc;
}
