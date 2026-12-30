// See include/stationfront.h.
#include "stationfront.h"

#include "ssltcpserver.h"
#include "stationlink.h"
#include "webcert.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QLocalSocket>
#include <QRandomGenerator>
#include <QUrl>
#include <QUrlQuery>
#ifndef Q_OS_WIN
#include <signal.h>
#endif

static constexpr int kMaxOpen = 256;            // as webServer's own limits
static constexpr int kMaxPerPeer = 64;
static constexpr int kMaxHeader = 32 * 1024;
static constexpr int kRequestMs = 20000;
static constexpr qint64 kPipe = 128 * 1024;     // waiting for a browser; more stays with the worker
static constexpr int kRestartMs = 2000, kRestartMostMs = 30000;
static constexpr int kStopMs = 12000;

static QByteArray headerValue(const QByteArray &head, const QByteArray &lowerName)
{
    for (const QByteArray &line : head.split('\n')) {
        const int c = line.indexOf(':');
        if (c > 0 && line.left(c).trimmed().toLower() == lowerName) return line.mid(c + 1).trimmed();
    }
    return QByteArray();
}

namespace {
// One connection from a browser (or a script) and the worker it is passed to.
// Every request is looked at, so a kept connection can go to another radio's
// worker with its next one; a WebSocket is passed through from then on.
class Pipe : public QObject
{
public:
    Pipe(StationFront *f, QTcpSocket *c, bool rest) : QObject(c), front_(f), c_(c), rest_(rest)
    {
        peer_ = c->peerAddress().toString().toLatin1();
        c->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        connect(c, &QTcpSocket::readyRead, this, [this]() { fromClient(); });
        connect(c, &QTcpSocket::disconnected, this, [this]() { gone(); });
        connect(c, &QTcpSocket::bytesWritten, this, [this]() { fromWorker(); });
        if (auto *ssl = qobject_cast<QSslSocket *>(c))
            connect(ssl, &QSslSocket::encryptedBytesWritten, this, [this]() { fromWorker(); });
        QTimer::singleShot(kRequestMs, this, [this]() { if (!worker_ && !answered_) c_->abort(); });
        if (c->bytesAvailable()) QTimer::singleShot(0, this, [this]() { fromClient(); });
    }
    std::function<void()> upgraded;

private:
    enum State { Head, Body, Through } state_ = Head;

    void fromClient()
    {
        if (answered_) { c_->readAll(); return; }
        if (state_ == Through) { if (worker_) worker_->write(c_->readAll()); return; }
        in_ += c_->readAll();
        while (!in_.isEmpty()) {
            if (state_ == Body) {
                const QByteArray part = in_.left(int(qMin<qint64>(body_, in_.size())));
                in_.remove(0, part.size());
                body_ -= part.size();
                if (worker_) worker_->write(part);
                if (body_ == 0) state_ = Head;
                continue;
            }
            const int end = in_.indexOf("\r\n\r\n");
            if (end > kMaxHeader || (end < 0 && in_.size() > kMaxHeader)) { answer(431, "headers too large"); return; }
            if (end < 0) return;
            const QByteArray head = in_.left(end);
            in_.remove(0, end + 4);
            if (!request(head)) return;
            if (state_ == Through) {
                worker_->write(in_);
                in_.clear();
                return;
            }
        }
    }

    bool request(const QByteArray &head)
    {
        QList<QByteArray> lines = head.split('\n');
        const QList<QByteArray> first = lines.first().trimmed().split(' ');
        const bool ws = !rest_ && headerValue(head, "upgrade").toLower() == "websocket";
        const StationFront::Worker *w = first.size() >= 2 ? front_->route(first[1], rest_) : nullptr;
        if (first.size() < 2) { answer(400, "bad request"); return false; }
        if (!w) {
            answer(503, "FlexWeb is starting", first[0] == "GET" && !ws && !first[1].startsWith("/api/"));
            return false;
        }
        bool ok = true;
        const QByteArray cl = headerValue(head, "content-length");
        body_ = cl.isEmpty() ? 0 : cl.toLongLong(&ok);
        if (!ok || body_ < 0) { answer(400, "bad Content-Length"); return false; }
        to(rest_ ? w->rest : w->http);
        // Ours in front, whatever the browser sent under those names left out.
        QByteArray out = lines.takeFirst().trimmed() + "\r\n" + station::kPeerHeader + ": " + peer_ + "\r\n"
                         + station::kKeyHeader + ": " + front_->key() + "\r\n";
        for (const QByteArray &l : lines) {
            if (l.trimmed().toLower().startsWith("x-flexweb-")) continue;
            out += (l.endsWith('\r') ? l.left(l.size() - 1) : l) + "\r\n";
        }
        worker_->write(out + "\r\n");
        if (ws) {
            state_ = Through;
            if (upgraded) upgraded();
        } else if (body_ > 0) state_ = Body;
        return true;
    }

    void to(quint16 port)
    {
        if (worker_ && port_ == port && worker_->state() != QAbstractSocket::UnconnectedState
                && worker_->state() != QAbstractSocket::ClosingState) return;
        drop();
        port_ = port;
        worker_ = new QTcpSocket(this);
        // Bound first: the kernel's buffers can only be made small before the
        // connection. What a slow browser has not taken must wait where the
        // worker sees it and leaves scope frames out.
        worker_->bind(QHostAddress(QHostAddress::LocalHost));
        worker_->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 65536);
        worker_->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        worker_->setReadBufferSize(kPipe);
        connect(worker_, &QTcpSocket::readyRead, this, [this]() { fromWorker(); });
        connect(worker_, &QTcpSocket::disconnected, this, [this]() { workerGone(); });
        connect(worker_, &QTcpSocket::stateChanged, this, [this](QAbstractSocket::SocketState s) {
            if (s == QAbstractSocket::UnconnectedState && !sent_) workerGone();     // refused
        });
        worker_->connectToHost(QHostAddress(QHostAddress::LocalHost), port);
    }

    void drop()
    {
        if (!worker_) return;
        worker_->disconnect(this);
        worker_->disconnectFromHost();
        worker_->deleteLater();
        worker_ = nullptr;
        sent_ = false;
    }

    void fromWorker()
    {
        if (!worker_) return;
        qint64 waiting = c_->bytesToWrite();
        if (auto *ssl = qobject_cast<QSslSocket *>(c_)) waiting += ssl->encryptedBytesToWrite();
        if (waiting >= kPipe || !worker_->bytesAvailable()) return;
        sent_ = true;
        c_->write(worker_->read(kPipe));
    }

    void workerGone()
    {
        if (!worker_) return;
        const bool sent = sent_;
        if (worker_->bytesAvailable()) c_->write(worker_->readAll());
        drop();
        if (!sent && state_ != Through) answer(503, "FlexWeb is starting");
        else c_->disconnectFromHost();          // once everything is out
    }

    void gone()
    {
        drop();
        c_->deleteLater();                      // and this with it
    }

    void answer(int code, const char *why, bool page = false)
    {
        answered_ = true;
        const QByteArray text = page
            ? QByteArray("<!DOCTYPE html><meta charset=utf-8><meta http-equiv=refresh content=2><title>FlexWeb</title>"
                         "<body style='background:#0a0a0a;color:#0aa;font:20px system-ui,sans-serif;text-align:center;padding-top:30vh'>")
                  + why + "\xE2\x80\xA6"
            : QByteArray("{\"error\":\"") + why + "\"}";
        c_->write("HTTP/1.1 " + QByteArray::number(code) + " Unavailable\r\nContent-Type: "
                  + (page ? "text/html" : "application/json") + "\r\nCache-Control: no-store\r\nContent-Length: "
                  + QByteArray::number(text.size()) + "\r\nConnection: close\r\n\r\n" + text);
        c_->disconnectFromHost();
    }

    StationFront *front_;
    QTcpSocket *c_;
    QTcpSocket *worker_ = nullptr;
    QByteArray in_, peer_;
    qint64 body_ = 0;
    quint16 port_ = 0;
    bool rest_, sent_ = false, answered_ = false;
};
}

StationFront::StationFront(const Setup &setup, QObject *parent) : QObject(parent), setup_(setup), local_(this)
{
    quint32 r[8];
    QRandomGenerator::system()->fillRange(r);
    key_ = QByteArray(reinterpret_cast<const char *>(r), sizeof r).toHex();
    tell_.setSingleShot(true);
    tell_.setInterval(50);
    connect(&tell_, &QTimer::timeout, this, [this]() { tell(); });
}

StationFront::~StationFront() { stopWorkers(); }

QString StationFront::workerLog(const QString &log, const QString &radio)
{
    QString n;
    for (const QChar &c : radio) n += c.isLetterOrNumber() ? c : QLatin1Char('-');
    const QFileInfo f(log);
    return f.dir().filePath(f.completeBaseName() + QLatin1Char('-') + n
                            + (f.suffix().isEmpty() ? QString() : QLatin1Char('.') + f.suffix()));
}

bool StationFront::start()
{
    QString cert, key;
    auto *web = new SslTcpServer(this);
    web_ = web;
    if (!QSslSocket::supportsSsl() || !webcert::ensure(&cert, &key) || !webcert::load(cert, key, &web->cert, &web->key)) {
        qWarning() << "Station: no usable certificate";
        return false;
    }
    if (!web_->listen(QHostAddress::Any, setup_.webPort)) {
        qWarning() << "Web HTTPS server failed to listen on port" << setup_.webPort;
        return false;
    }
    qInfo() << "Web HTTPS server listening on port" << setup_.webPort;
    connect(web_, &QTcpServer::newConnection, this, [this]() { accept(web_, false); });
    rest_ = new QTcpServer(this);
    const quint16 restPort = setup_.webPort + 1;
    if (rest_->listen(setup_.restLan ? QHostAddress(QHostAddress::Any) : QHostAddress(QHostAddress::LocalHost), restPort)) {
        qInfo() << "Web plain HTTP REST server listening on port" << restPort
                << (setup_.restLan ? "on all interfaces (--rest)" : "on 127.0.0.1 only (--rest opens it to the LAN)");
        connect(rest_, &QTcpServer::newConnection, this, [this]() { accept(rest_, true); });
    } else qWarning() << "Web plain HTTP REST server failed to listen on port" << restPort;

    local_.setSocketOptions(QLocalServer::UserAccessOption);
    const QString name = QStringLiteral("flexweb-") + QString::number(QCoreApplication::applicationPid())
                         + QLatin1Char('-') + QString::fromLatin1(key_.left(8));
    if (!local_.listen(name)) {
        qWarning().noquote() << "Station: cannot open its local socket:" << local_.errorString();
        return false;
    }
    connect(&local_, &QLocalServer::newConnection, this, [this]() {
        while (QLocalSocket *s = local_.nextPendingConnection()) onLink(s);
    });
    for (int i = 0; i < setup_.radios.size(); ++i) {
        Worker w;
        w.index = i;
        w.name = setup_.radios[i].name;
        w.log = workerLog(setup_.logFile, w.name);
        for (const Worker &o : qAsConst(workers_))      // two names with the same letters
            if (o.log == w.log) w.log = workerLog(setup_.logFile, w.name + QLatin1Char('-') + QString::number(i + 1));
        workers_ << w;
    }
    qInfo().noquote() << QString("Station: %1 radios, one operator each - every radio has a FlexWeb of its own").arg(workers_.size());
    for (int i = 0; i < workers_.size(); ++i) startWorker(i);
    return true;
}

void StationFront::startWorker(int i)
{
    if (stopping_) return;
    Worker &w = workers_[i];
    if (w.proc) w.proc->deleteLater();
    w.proc = new QProcess(this);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert("WFWEB_STATION", local_.fullServerName());
    env.insert("WFWEB_STATION_KEY", QString::fromLatin1(key_));
    env.insert("WFWEB_STATION_RADIO", QString::number(i));
    env.insert("WFWEB_NO_TUI", "1");
    w.proc->setProcessEnvironment(env);
    w.proc->setStandardInputFile(QProcess::nullDevice());
    w.proc->setStandardOutputFile(QProcess::nullDevice());   // it writes its own log file
    w.proc->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    QStringList args;
    for (const QString &a : setup_.arguments)
        if (a != QLatin1String("-b") && a != QLatin1String("--background")) args << a;
    args << "-l" << w.log;
    connect(w.proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [this, i](int code, QProcess::ExitStatus st) {
        Worker &w = workers_[i];
        w.http = w.rest = 0;
        w.status = QJsonObject();
        tellSoon();
        if (stopping_) return;
        w.fails = w.up.elapsed() > 60000 ? 0 : w.fails + 1;
        const int wait = qMin(kRestartMs << qMin(w.fails, 5), kRestartMostMs);
        qWarning().noquote() << QString("Station: the FlexWeb of %1 stopped (%2) - starting it again in %3 s")
                                    .arg(w.name, st == QProcess::CrashExit ? QStringLiteral("crashed") : QString("exit code %1").arg(code))
                                    .arg(wait / 1000);
        QTimer::singleShot(wait, this, [this, i]() { startWorker(i); });
    });
    connect(w.proc, &QProcess::errorOccurred, this, [this, i](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || stopping_) return;
        qWarning().noquote() << "Station: the FlexWeb of" << workers_[i].name << "cannot be started:" << workers_[i].proc->errorString();
        QTimer::singleShot(kRestartMostMs, this, [this, i]() { startWorker(i); });
    });
    w.up.start();
    w.proc->start(QCoreApplication::applicationFilePath(), args);
    qInfo().noquote() << QString("Station: %1 - log %2").arg(w.name, w.log);
}

void StationFront::stopWorkers()
{
    if (stopping_) return;
    stopping_ = true;
    if (web_) web_->close();
    if (rest_) rest_->close();
    for (Worker &w : workers_)
        if (w.proc && w.proc->state() != QProcess::NotRunning) {
#ifdef Q_OS_WIN
            if (w.link) { w.link->write(station::line(QJsonObject{{"type", "quit"}})); w.link->flush(); }
#else
            w.proc->terminate();
#endif
        }
    QElapsedTimer t;
    t.start();
    for (Worker &w : workers_) {
        if (!w.proc) continue;
        w.proc->disconnect(this);
        if (w.proc->state() != QProcess::NotRunning && !w.proc->waitForFinished(int(qMax<qint64>(1, kStopMs - t.elapsed())))) {
            qWarning().noquote() << "Station: the FlexWeb of" << w.name << "did not stop - ending it";
            w.proc->kill();
            w.proc->waitForFinished(2000);
        }
    }
}

void StationFront::accept(QTcpServer *srv, bool rest)
{
    while (QTcpSocket *c = srv->nextPendingConnection()) {
        const QHostAddress from = c->peerAddress();
        int same = 0;
        if (!from.isLoopback()) for (const QHostAddress &a : qAsConst(waiting_)) if (a == from) ++same;
        if (waiting_.size() >= kMaxOpen || same >= kMaxPerPeer) {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            if (now - fullLoggedMs_ > 60000) {
                fullLoggedMs_ = now;
                qWarning().noquote() << "Web: too many connections open - refusing more, the last from" << from.toString();
            }
            c->abort();
            c->deleteLater();
            continue;
        }
        waiting_.insert(c, from);
        connect(c, &QObject::destroyed, this, [this, c]() { waiting_.remove(c); });
        auto *p = new Pipe(this, c, rest);
        p->upgraded = [this, c]() { waiting_.remove(c); };
    }
}

const StationFront::Worker *StationFront::route(const QByteArray &target, bool rest) const
{
    const Worker *first = nullptr, *used = nullptr, *amp = nullptr, *tuner = nullptr;
    for (const Worker &w : workers_) {
        if (!w.http) continue;
        if (!first) first = &w;
        if (!used && w.status["on"].toInt() > 0) used = &w;
        if (!amp && w.status["amp"].toBool()) amp = &w;
        if (!tuner && w.status["tuner"].toBool()) tuner = &w;
    }
    const QUrl url = QUrl::fromEncoded("http://x" + (target.startsWith('/') ? target : QByteArray("/")));
    const QString path = url.path();
    // The sign-in, its lock-out and the server's own page: one worker's.
    if (!rest && (path == "/login" || path == "/request" || path == "/logout" || path == "/api/server")) return first;
    const QUrlQuery q(url);
    if (q.hasQueryItem("radio")) {
        const QString name = q.queryItemValue("radio", QUrl::FullyDecoded);
        for (const Worker &w : workers_) if (w.name == name) return w.http ? &w : nullptr;
        return nullptr;                 // never another radio in its place
    }
    if (q.queryItemValue("amp") == "1") return amp ? amp : tuner ? tuner : first;
    if (q.queryItemValue("standby") == "1") return first;
    if (rest || path == "/" || path.startsWith("/api/")) return used ? used : first;
    return first;
}

void StationFront::onLink(QLocalSocket *s)
{
    connect(s, &QLocalSocket::disconnected, s, &QObject::deleteLater);
    s->setProperty("radio", -1);
    auto buf = std::make_shared<QByteArray>();
    connect(s, &QLocalSocket::readyRead, this, [this, s, buf]() {
        *buf += s->readAll();
        station::takeLines(*buf, [this, s](const QJsonObject &o) { onMessage(s, o); });
    });
}

void StationFront::onMessage(QLocalSocket *s, const QJsonObject &o)
{
    const QString type = o["type"].toString();
    if (type == "hello") {
        const int i = o["radio"].toInt(-1);
        if (o["key"].toString().toLatin1() != key_ || i < 0 || i >= workers_.size()) { s->abort(); return; }
        s->setProperty("radio", i);
        workers_[i].link = s;
        workers_[i].http = quint16(o["http"].toInt());
        workers_[i].rest = quint16(o["rest"].toInt());
        qInfo().noquote() << "Station:" << workers_[i].name << "is up";
        tellSoon();
        return;
    }
    const int i = s->property("radio").toInt();
    if (i < 0) return;
    if (type == "status") {
        workers_[i].status = o;
        tellSoon();
    } else sendToAll(o, i);             // something the others keep a copy of
}

void StationFront::sendToAll(const QJsonObject &o, int except)
{
    const QByteArray l = station::line(o);
    for (Worker &w : workers_)
        if (w.index != except && w.link) w.link->write(l);
}

void StationFront::tellSoon()
{
    if (!tell_.isActive()) tell_.start();
}

void StationFront::tell()
{
    QJsonArray radios, logs{setup_.logFile};
    bool all = true;
    for (const Worker &w : workers_) {
        QJsonObject r = w.status;
        r["up"] = w.http != 0;
        all = all && w.http;
        radios.append(r);
        logs.append(w.log);
    }
    if (all && !saidUp_) { saidUp_ = true; qInfo() << "Station: every radio's FlexWeb is up"; }
    sendToAll(QJsonObject{{"type", "station"}, {"radios", radios}, {"logs", logs}, {"allUp", all}});
}
