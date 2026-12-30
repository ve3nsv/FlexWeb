#ifndef STATIONFRONT_H
#define STATIONFRONT_H
// The front of a station with several radios (include/stationlink.h): owns
// the web port, starts one FlexWeb per radio and keeps it running, and passes
// each browser's connection on to the FlexWeb of the radio it names
// (?radio=<name> on the WebSocket and the REST calls). It decides nothing
// about users: every worker reads the same sign-ins, and who operates a radio
// is that radio's worker's business. Every worker is told what the others
// report, so any of them can show the start page.
//
// Qt Core + Network, no Q_OBJECT. Lives on the main thread.
#include <QElapsedTimer>
#include <QHash>
#include <functional>
#include <memory>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QLocalSocket>
#include <QLocalServer>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QVector>
#include "radioprofile.h"

class StationFront : public QObject
{
public:
    struct Setup {
        QStringList arguments;          // this process's own, passed on
        QVector<radioProfile> radios;
        quint16 webPort = 8080;
        bool restLan = false;
        QString logFile;                // the workers' logs go beside it
    };
    explicit StationFront(const Setup &setup, QObject *parent = nullptr);
    ~StationFront();
    bool start();                       // false: the port or the certificate failed

    // <log>.log -> <log>-<radio>.log
    static QString workerLog(const QString &log, const QString &radio);

    struct Worker {
        int index = 0;
        QString name, log;
        QProcess *proc = nullptr;
        QPointer<QLocalSocket> link;
        QByteArray buf;
        quint16 http = 0, rest = 0;     // 0 = not up
        QJsonObject status;
        int fails = 0;
        QElapsedTimer up;
    };
    // The worker a request goes to; null = none is up.
    const Worker *route(const QByteArray &target, bool rest) const;
    QByteArray key() const { return key_; }

private:
    void accept(QTcpServer *srv, bool rest);
    void startWorker(int i);
    void onLink(QLocalSocket *s);
    void onMessage(QLocalSocket *s, const QJsonObject &o);
    void sendToAll(const QJsonObject &o, int except = -1);
    void tellSoon();
    void tell();
    void stopWorkers();

    Setup setup_;
    QByteArray key_;
    QVector<Worker> workers_;
    QLocalServer local_;
    QTcpServer *web_ = nullptr, *rest_ = nullptr;
    QTimer tell_;
    QHash<QObject *, QHostAddress> waiting_;   // connections that are not WebSockets
    bool stopping_ = false, saidUp_ = false;
    qint64 fullLoggedMs_ = 0;
};

#endif
