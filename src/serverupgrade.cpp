#include "serverupgrade.h"
#include "wfweb_version.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>

#include <cstdio>

static QJsonObject readJson(const QString &path)
{
    QFile f(path);
    return f.open(QFile::ReadOnly) ? QJsonDocument::fromJson(f.read(65536)).object() : QJsonObject();
}

ServerUpgrade::ServerUpgrade(QObject *parent) : QObject(parent)
{
    const QString root = QString::fromLocal8Bit(qgetenv("FLEXWEB_UPGRADE_ROOT"));   // tests
#ifdef Q_OS_LINUX
    state_ = root + "/var/lib/flexweb";
    build_ = readJson(root + "/usr/share/flexweb/build.json");
    status_ = readJson(state_ + "/status.json");
#endif
    poll_.setInterval(500);
    connect(&poll_, &QTimer::timeout, this, [this]() { tick(); });
    if (busy()) poll_.start();          // started by the helper, which is still at it
}

bool ServerUpgrade::available() const
{
    const QFileInfo dir(state_ + "/request");
    return !build_.isEmpty() && dir.isDir() && dir.isWritable();
}

bool ServerUpgrade::busy() const
{
    if (askedAt_) return true;
    const QString s = status_["state"].toString();
    return !s.isEmpty() && s != "done" && s != "failed"
           && QDateTime::currentSecsSinceEpoch() - qint64(status_["time"].toDouble()) < 20 * 60;
}

bool ServerUpgrade::leave(const QString &name, const QByteArray &text) const
{
    // Written beside it and renamed over it, so the helper never reads half a
    // word. In a station two processes may do so at the same moment: each has
    // its own copy, and the file is never gone in between.
    const QString path = state_ + "/request/" + name;
    const QString mine = path + ".new" + QString::number(QCoreApplication::applicationPid());
    QFile f(mine);
    if (!f.open(QFile::WriteOnly | QFile::Truncate) || f.write(text) != text.size()) return false;
    f.close();
    return std::rename(QFile::encodeName(mine).constData(), QFile::encodeName(path).constData()) == 0;
}

bool ServerUpgrade::ask(const QString &what)
{
    if (!available() || busy() || !leave("go", what.toLatin1())) return false;
    askedAt_ = QDateTime::currentMSecsSinceEpoch();
    poll_.start();
    if (changed) changed();
    return true;
}

void ServerUpgrade::ready()
{
    if (available()) leave("ready", QByteArray(FLEXWEB_BUILD));
}

void ServerUpgrade::tick()
{
    const QJsonObject now = readJson(state_ + "/status.json");
    if (askedAt_) {
        if (qint64(now["time"].toDouble()) >= askedAt_ / 1000 && now != status_) askedAt_ = 0;
        else if (QDateTime::currentMSecsSinceEpoch() - askedAt_ > 20000) {
            // Nobody picked it up: take it back, so it does not start later.
            QFile::remove(state_ + "/request/go");
            askedAt_ = 0;
            status_ = QJsonObject{{"state", "failed"}, {"text", "the server's upgrade helper did not start"},
                                  {"time", double(QDateTime::currentSecsSinceEpoch())}};
            qWarning() << "Upgrade: the helper did not take the request (flexweb-upgrade.path)";
            poll_.stop();
            if (changed) changed();
            return;
        } else return;
    }
    if (!now.isEmpty() && now != status_) {
        if (now["state"] != status_["state"])
            qInfo().noquote() << "Upgrade:" << now["state"].toString() << now["text"].toString();
        status_ = now;
        goingDown_ = false;
        if (changed) changed();
    }
    if (status_["state"].toString() == "waiting" && !(transmitting && transmitting())
            && !goingDown_ && leave("idle", "1")) {
        goingDown_ = true;              // the restart follows at once
        if (changed) changed();
    }
    if (!busy()) poll_.stop();
}

void ServerUpgrade::check(bool now)
{
    const qint64 t = QDateTime::currentMSecsSinceEpoch();
    if (!available() || checking_ || (!now && checkedAt_ && t - checkedAt_ < 6 * 3600 * 1000LL)) return;
    checkedAt_ = t;
    checking_ = true;
    if (!nam_) nam_ = new QNetworkAccessManager(this);
    QNetworkRequest req(QUrl(build_["base"].toString() + build_["manifest"].toString()));
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setHeader(QNetworkRequest::UserAgentHeader, "FlexWeb");
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    req.setTransferTimeout(20000);
#endif
    QNetworkReply *r = nam_->get(req);
    connect(r, &QNetworkReply::finished, this, [this, r]() {
        r->deleteLater();
        checking_ = false;
        const int build = r->error() == QNetworkReply::NoError
            ? QJsonDocument::fromJson(r->readAll()).object()["build"].toInt() : 0;
        checkError_ = build ? QString() : QStringLiteral("could not look for a newer build");
        if (build) latest_ = build;
        else qInfo().noquote() << "Upgrade: could not look for a newer build:" << r->errorString();
        if (changed) changed();
    });
}

QJsonObject ServerUpgrade::toJson() const
{
    QJsonObject o{{"available", available()}, {"busy", busy()}};
    if (!available()) return o;
    o["build"] = build_["build"].toInt();
    o["latest"] = latest_;
    o["checking"] = checking_;
    if (goingDown_) o["goingDown"] = true;
    if (!checkError_.isEmpty()) o["checkError"] = checkError_;
    if (QFile::exists(state_ + "/previous.deb"))
        o["previous"] = readJson(state_ + "/previous.json")["build"].toInt();
    if (askedAt_) o["status"] = QJsonObject{{"state", "asked"}};
    else if (!status_.isEmpty()) o["status"] = status_;
    return o;
}
