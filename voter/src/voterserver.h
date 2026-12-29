// The standalone voter's web server: the page's files and one WebSocket on
// the same port. Text frames are JSON (commands in; config, vote status and
// log lines out), binary frames are the voted audio:
//   [0x02][0x00][seq_u16LE][0x0000][PCM int16 LE mono at VoteEngine::kRate]
#pragma once

#include <QHostAddress>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QStringList>

class QTcpServer;
class QTcpSocket;
class QTimer;
class QWebSocket;
class QWebSocketServer;
class VoteEngine;
class Directory;

class VoterServer : public QObject
{
    Q_OBJECT
public:
    VoterServer(VoteEngine *engine, Directory *dir, QObject *parent = nullptr);
    bool listen(const QHostAddress &addr, quint16 port);
    quint16 port() const;
    void logLine(const QString &line);      // from the message handler, any thread
    void setReleaseMs(int ms);              // how long after the last listener the receivers are let go

private:
    void onHttp(QTcpSocket *s);
    void serveFile(QTcpSocket *s, QString path, bool head);
    void onWsText(QWebSocket *ws, const QString &text);
    void sendAll(const QJsonObject &o);
    void listenersChanged();
    bool originOk(const QByteArray &head) const;

    VoteEngine *engine_;
    Directory *dir_;
    QTimer *dirNotify_;
    QTcpServer *tcp_;
    QWebSocketServer *ws_;
    QList<QWebSocket *> clients_;
    QSet<QWebSocket *> listeners_;          // pages that asked for audio
    QTimer *release_;                       // the receivers are let go 20 s after the last listener
    QStringList logRing_;
    quint16 seq_ = 0;
};
