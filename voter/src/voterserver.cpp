#include "voterserver.h"
#include "voteengine.h"
#include "directory.h"

#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include "remoterx.h"
#include <QJsonDocument>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>
#include <QWebSocketServer>
#include <QtEndian>

namespace {
const int kMaxHead = 16384;
const int kLogRing = 200;
QByteArray headerOf(const QByteArray &head, const char *name)
{
    for (const QByteArray &line : head.split('\n')) {
        const int c = line.indexOf(':');
        if (c > 0 && line.left(c).trimmed().toLower() == name) return line.mid(c + 1).trimmed();
    }
    return {};
}
const char *mimeOf(const QString &p)
{
    if (p.endsWith(".html")) return "text/html; charset=utf-8";
    if (p.endsWith(".js") || p.endsWith(".mjs")) return "text/javascript; charset=utf-8";
    if (p.endsWith(".css")) return "text/css; charset=utf-8";
    if (p.endsWith(".svg")) return "image/svg+xml";
    if (p.endsWith(".png")) return "image/png";
    return "application/octet-stream";
}
}

VoterServer::VoterServer(VoteEngine *engine, Directory *dir, QObject *parent) : QObject(parent), engine_(engine), dir_(dir)
{
    // The directory changes one receiver at a time while it is being
    // checked: the pages are told once a second at most, and ask again.
    dirNotify_ = new QTimer(this);
    dirNotify_->setSingleShot(true);
    dirNotify_->setInterval(1000);
    connect(dirNotify_, &QTimer::timeout, this, [this]() { QJsonObject o; o["type"] = "dirChanged"; sendAll(o); });
    connect(dir_, &Directory::changed, this, [this]() { if (!dirNotify_->isActive()) dirNotify_->start(); });
    tcp_ = new QTcpServer(this);
    ws_ = new QWebSocketServer(QStringLiteral("voter"), QWebSocketServer::NonSecureMode, this);
    release_ = new QTimer(this);
    release_->setSingleShot(true);
    release_->setInterval(20000);
    connect(release_, &QTimer::timeout, this, [this]() { if (listeners_.isEmpty()) engine_->setListening(false); });

    connect(tcp_, &QTcpServer::newConnection, this, [this]() {
        while (QTcpSocket *s = tcp_->nextPendingConnection()) {
            connect(s, &QTcpSocket::readyRead, this, [this, s]() { onHttp(s); });
            connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            QTimer::singleShot(15000, s, [s]() { if (!s->property("ws").toBool() && !s->property("served").toBool()) s->abort(); });
        }
    });
    connect(ws_, &QWebSocketServer::newConnection, this, [this]() {
        while (QWebSocket *c = ws_->nextPendingConnection()) {
            clients_ << c;
            dir_->setActive(true);
            connect(c, &QWebSocket::textMessageReceived, this, [this, c](const QString &t) { onWsText(c, t); });
            connect(c, &QWebSocket::disconnected, this, [this, c]() {
                clients_.removeAll(c);
                if (clients_.isEmpty()) dir_->setActive(false);
                listeners_.remove(c);
                listenersChanged();
                c->deleteLater();
            });
            c->sendTextMessage(QJsonDocument(engine_->configJson()).toJson(QJsonDocument::Compact));
            QJsonObject lg;
            lg["type"] = "log";
            lg["lines"] = QJsonArray::fromStringList(logRing_);
            c->sendTextMessage(QJsonDocument(lg).toJson(QJsonDocument::Compact));
        }
    });
    connect(engine_, &VoteEngine::configChanged, this, [this]() { sendAll(engine_->configJson()); });
    connect(engine_, &VoteEngine::status, this, &VoterServer::sendAll);
    connect(engine_, &VoteEngine::audio, this, [this](const QByteArray &pcm) {
        if (listeners_.isEmpty()) return;
        QByteArray msg(6, 0);
        msg[0] = 0x02;
        qToLittleEndian<quint16>(seq_++, reinterpret_cast<uchar *>(msg.data()) + 2);
        msg += pcm;
        for (QWebSocket *c : listeners_) {
            // A page that does not read (asleep, bad link) gets no backlog of audio.
            if (c->bytesToWrite() < 256 * 1024) c->sendBinaryMessage(msg);
        }
    });
}

bool VoterServer::listen(const QHostAddress &addr, quint16 port) { return tcp_->listen(addr, port); }
quint16 VoterServer::port() const { return tcp_->serverPort(); }

void VoterServer::logLine(const QString &line)
{
    QMetaObject::invokeMethod(this, [this, line]() {
        logRing_ << line;
        while (logRing_.size() > kLogRing) logRing_.removeFirst();
        QJsonObject lg;
        lg["type"] = "log";
        lg["lines"] = QJsonArray{line};
        sendAll(lg);
    }, Qt::QueuedConnection);
}

void VoterServer::sendAll(const QJsonObject &o)
{
    if (clients_.isEmpty()) return;
    const QString t = QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
    for (QWebSocket *c : clients_) c->sendTextMessage(t);
}

void VoterServer::listenersChanged()
{
    if (!listeners_.isEmpty()) { release_->stop(); engine_->setListening(true); }
    else if (engine_->listening() && !release_->isActive()) release_->start();
}

// Only this server's own page may open the WebSocket: another web site open
// in the same browser must not be able to drive the receivers.
bool VoterServer::originOk(const QByteArray &head) const
{
    const QByteArray origin = headerOf(head, "origin");
    if (origin.isEmpty()) return true;      // a script, not a browser
    return QUrl(QString::fromLatin1(origin)).authority().toLatin1() == headerOf(head, "host");
}

void VoterServer::onHttp(QTcpSocket *s)
{
    if (s->property("ws").toBool()) return;
    const QByteArray peek = s->peek(kMaxHead);
    const int end = peek.indexOf("\r\n\r\n");
    if (end < 0) { if (peek.size() >= kMaxHead) s->abort(); return; }
    const QByteArray head = peek.left(end);
    const QList<QByteArray> first = head.left(head.indexOf('\r')).split(' ');
    if (first.size() < 3) { s->abort(); return; }
    if (headerOf(head, "upgrade").toLower() == "websocket") {
        if (!originOk(head)) { s->write("HTTP/1.1 403 Forbidden\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"); s->disconnectFromHost(); return; }
        s->setProperty("ws", true);
        s->disconnect(this);
        ws_->handleConnection(s);
        return;
    }
    s->read(end + 4);
    const QByteArray method = first[0];
    if (method != "GET" && method != "HEAD") {
        s->write("HTTP/1.1 405 Method Not Allowed\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        s->disconnectFromHost();
        return;
    }
    serveFile(s, QUrl::fromPercentEncoding(first[1].left(first[1].indexOf('?') < 0 ? first[1].size() : first[1].indexOf('?'))), method == "HEAD");
}

void VoterServer::serveFile(QTcpSocket *s, QString path, bool head)
{
    s->setProperty("served", true);
    if (path == "/" || path.isEmpty()) path = "/index.html";
    QFile f(":/voter" + path);
    // Resource paths only; ".." has no meaning in the resource tree but is refused all the same.
    if (path.contains("..") || !f.open(QIODevice::ReadOnly)) {
        s->write("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
        s->disconnectFromHost();
        return;
    }
    const QByteArray body = f.readAll();
    const QByteArray etag = '"' + QCryptographicHash::hash(body, QCryptographicHash::Sha1).toHex().left(16) + '"';
    QByteArray h = "HTTP/1.1 200 OK\r\nContent-Type: ";
    h += mimeOf(path);
    h += "\r\nContent-Length: " + QByteArray::number(body.size());
    h += "\r\nETag: " + etag + "\r\nCache-Control: no-cache\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
    s->write(h);
    if (!head) s->write(body);
    s->disconnectFromHost();
}

void VoterServer::onWsText(QWebSocket *ws, const QString &text)
{
    if (text.size() > 8192) return;
    const QJsonObject c = QJsonDocument::fromJson(text.toUtf8()).object();
    const QString cmd = c["cmd"].toString();
    if (cmd == "hb") return;                // keeps a roaming Wi-Fi client's path alive
    if (cmd == "listen") {
        if (c["on"].toBool()) listeners_.insert(ws); else listeners_.remove(ws);
        listenersChanged();
        return;
    }
    if (cmd == "dir") {
        ws->sendTextMessage(QJsonDocument(dir_->query(c)).toJson(QJsonDocument::Compact));
        return;
    }
    if (cmd == "dirRefresh") { dir_->refreshNow(); return; }
    if (cmd == "probe") {
        const QString url = c["url"].toString();
        QPointer<QWebSocket> to(ws);
        RemoteRx::probe(engine_->network(), url, this, [to](QJsonObject r) {
            if (!to) return;
            r["type"] = "probe";
            to->sendTextMessage(QJsonDocument(r).toJson(QJsonDocument::Compact));
        });
        return;
    }
    const QJsonObject r = engine_->command(c);
    if (r.contains("error")) {
        QJsonObject e = r;
        e["type"] = "refused";
        e["cmd"] = cmd;
        ws->sendTextMessage(QJsonDocument(e).toJson(QJsonDocument::Compact));
    }
}

void VoterServer::setReleaseMs(int ms) { release_->setInterval(ms); }
