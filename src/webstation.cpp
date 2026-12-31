// webServer as one radio's part of a station: one operator, one radio.
// See include/stationlink.h (the processes) and webserver.h (the claim).
#include "webserver.h"

#include "radioreach.h"
#include "serverupgrade.h"
#include "stationlink.h"
#include "wfweb_version.h"

#include <algorithm>
#include <QCoreApplication>
#include <QDateTime>

static qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
// Shorter in the tests.
static int claimHoldMs() { const int v = qEnvironmentVariableIntValue("WFWEB_CLAIM_HOLD_MS"); return v > 0 ? v : 120000; }
static int takeWarnMs() { const int v = qEnvironmentVariableIntValue("WFWEB_TAKE_WARN_MS"); return v > 0 ? v : 30000; }

// ---- The process in the station -----------------------------------------

void webServer::stationListen()
{
    httpServer = new QTcpServer(this);
    restServer = new QTcpServer(this);
    const bool ok = httpServer->listen(QHostAddress::LocalHost, 0) && restServer->listen(QHostAddress::LocalHost, 0);
    webListen_ = restListen_ = ok ? ListenOk : ListenFailed;
    if (!ok) { qWarning() << "Station: no local port to listen on"; QCoreApplication::exit(1); return; }
    connect(httpServer, &QTcpServer::newConnection, this, &webServer::onHttpConnection);
    connect(restServer, &QTcpServer::newConnection, this, &webServer::onHttpConnection);
    wsServer = new QWebSocketServer(QStringLiteral("FlexWeb"), QWebSocketServer::NonSecureMode, this);
    connect(wsServer, &QWebSocketServer::newConnection, this, &webServer::onWsNewConnection);
    claimHold_ = new QTimer(this);
    claimHold_->setSingleShot(true);
    connect(claimHold_, &QTimer::timeout, this, [this]() { claimTo(QString(), QStringLiteral("gone for %1 s").arg(claimHoldMs() / 1000)); });
    takeTimer_ = new QTimer(this);
    takeTimer_->setInterval(250);
    connect(takeTimer_, &QTimer::timeout, this, &webServer::takeTick);
    statusBeat_ = new QTimer(this);
    connect(statusBeat_, &QTimer::timeout, this, &webServer::stationStatus);
    statusBeat_->start(250);
    stationLink_ = new StationLink(this);
    stationLink_->message = [this](const QJsonObject &o) { stationMessage(o); };
    stationLink_->lost = []() {
        qWarning() << "Station: the front has gone - stopping";
        QCoreApplication::quit();
    };
    stationLink_->start(httpServer->serverPort(), restServer->serverPort());
    qInfo().noquote() << "Station: this is the FlexWeb of" << radioNames_.value(radioIndex_);
}

// Only what the front passes on, and who sent it.
bool webServer::stationPeerOf(QTcpSocket *socket)
{
    if (!socket->property("stationPeer").isNull()) return true;
    const QByteArray head = socket->peek(4096);
    QByteArray key, peer;
    for (const QByteArray &l : head.left(head.indexOf("\r\n\r\n")).split('\n')) {
        const int c = l.indexOf(':');
        if (c < 0) continue;
        const QByteArray n = l.left(c).trimmed();
        if (key.isEmpty() && n == station::kKeyHeader) key = l.mid(c + 1).trimmed();
        if (peer.isEmpty() && n == station::kPeerHeader) peer = l.mid(c + 1).trimmed();
    }
    if (key.isEmpty() || key != station::workerKey()) {
        if (!head.contains("\r\n\r\n") && head.size() < 4096) return false;      // more to come
        socket->abort();
        return false;
    }
    socket->setProperty("stationPeer", QString::fromLatin1(peer));
    return true;
}

void webServer::stationMessage(const QJsonObject &o)
{
    const QString type = o["type"].toString();
    if (type == "quit") { QCoreApplication::quit(); return; }
    if (type == "share") {
        const QString what = o["what"].toString();
        if (what == "logbook") {
            logbook_.refresh();
            sendJsonToAll(logbookSummary());
        } else if (what == "callsign") {
            auto st = openSettings();
            applyStationCallsign(st->value("Station/Callsign").toString(), st->value("Station/Grid").toString(), false);
        } else if (what == "cwMacros") {
            loadCwMacros();
            sendJsonToAll(QJsonObject{{"type", "cwMacrosChanged"}, {"macros", cwMacrosJson()}});
        } else if (what == "sstv") {
            loadSstvSettings();
            sendJsonToAll(QJsonObject{{"type", "sstvSettings"}, {"freqs", sstvFreqs_}, {"templates", sstvTemplates_}});
        } else if (what == "requests") {
            const QList<QWebSocket *> clients = wsClients;
            for (QWebSocket *c : clients) if (isAdmin(c)) sendAccessRequests(c);
        }
        return;
    }
    if (type != "station") return;
    const QVector<QJsonObject> before = stationRadios_;
    stationRadios_.clear();
    bool upgrading = false;
    for (const QJsonValue &v : o["radios"].toArray()) {
        stationRadios_ << v.toObject();
        upgrading = upgrading || v.toObject()["upgrading"].toBool();
    }
    stationLogs_.clear();
    for (const QJsonValue &v : o["logs"].toArray()) stationLogs_ << v.toString();
    if (o["allUp"].toBool() && !stationUp_) { stationUp_ = true; upgrade_->ready(); }
    if (upgrading) upgrade_->follow();
    updateRadioReachActive();
    // std::equal: QVector's own == does not build with the Windows compiler.
    auto same = [](const QVector<QJsonObject> &a, const QVector<QJsonObject> &b) {
        return a.size() == b.size() && std::equal(a.cbegin(), a.cend(), b.cbegin());
    };
    if (same(stationRadios_, before)) return;
    // The dial of a radio moves many times a second: for the start pages only.
    auto still = [](QVector<QJsonObject> l) {
        for (QJsonObject &r : l) for (const char *k : {"freq", "mode", "tx", "on", "pages"}) r.remove(QLatin1String(k));
        return l;
    };
    if (!same(still(before), still(stationRadios_))) sendRadiosToAll(QStringLiteral("radioReach"));
    else for (QWebSocket *c : qAsConst(lobby_)) sendLobby(c);
}

void webServer::stationShare(const char *what)
{
    if (stationLink_) stationLink_->send(QJsonObject{{"type", "share"}, {"what", QLatin1String(what)}});
}

bool webServer::stationTransmitting() const
{
    for (const QJsonObject &r : stationRadios_) if (r["tx"].toBool()) return true;
    return false;
}

bool webServer::stationWatched() const
{
    for (const QJsonObject &r : stationRadios_) if (r["pages"].toInt() > 0) return true;
    return false;
}

// This radio, for the others and for every start page.
void webServer::stationStatus()
{
    if (!stationLink_) return;
    QJsonObject o{{"type", "status"}, {"pages", stationPages_}, {"tx", remoteTxNow()},
                  {"amp", !rfkitTarget_.isEmpty()}, {"tuner", mfj_ != nullptr}, {"link", lanConnected && rigCaps}};
    int on = 0;
    for (QWebSocket *c : qAsConst(wsClients)) if (!isAmpOnly(c)) ++on;
    o["on"] = on;
    if (!claimUser_.isEmpty()) {
        o["user"] = claimUser_;
        o["mins"] = int((nowMs() - claimSince_) / 60000);
    }
    if (radioReach_) {
        o["reach"] = radioReach_->state(radioIndex_);
        if (!radioReach_->why(radioIndex_).isEmpty()) o["reachWhy"] = radioReach_->why(radioIndex_);
    }
    if (radioPower_.contains(radioIndex_)) {
        o["power"] = radioPower_[radioIndex_].first ? QStringLiteral("on") : QStringLiteral("off");
        o["powerAt"] = radioPower_[radioIndex_].second;
    }
    if (rigCaps) o["model"] = rigCaps->modelName;
    else if (stationSaid_.contains("model")) o["model"] = stationSaid_["model"];     // as last connected
    if (lanConnected && rigCaps && queue && rigPoweredOn) {
        const cacheItem f = operatingFreqCache(queue->getVfoCommand(vfoA, 0, false));
        if (f.value.isValid()) o["freq"] = double(f.value.value<freqt>().Hz);
        const cacheItem m = operatingModeCache(queue->getVfoCommand(vfoA, 0, false));
        if (m.value.isValid()) o["mode"] = modeJson(m.value.value<modeInfo>());
    }
    if (upgrade_ && upgrade_->busy()) o["upgrading"] = true;
    if (o == stationSaid_) return;
    stationSaid_ = o;
    stationLink_->send(o);
}

// One radio's place in the list the pages get.
void webServer::stationRadioTo(QJsonObject &r, int i, QWebSocket *forClient) const
{
    const QJsonObject s = stationRadios_.value(i);
    for (const char *k : {"reach", "reachWhy", "power", "powerAt", "model", "freq", "mode", "mins", "tx", "on"}) {
        const QLatin1String key(k);
        if (s.contains(key)) r[key] = s[key]; else r.remove(key);
    }
    r["up"] = s["up"].toBool();
    r["amp"] = s["amp"].toBool();
    r["tuner"] = s["tuner"].toBool();
    const QString user = s["user"].toString();
    if (!user.isEmpty()) {
        r["user"] = !forClient || isAnonGuest(forClient) ? QStringLiteral("another operator") : user;
        r["mine"] = forClient && user == wsUser.value(forClient);
    }
}

void webServer::sendLobby(QWebSocket *c)
{
    QJsonObject o;
    addRadiosTo(o, c);
    o["type"] = "lobby";
    o["webUser"] = isAnonGuest(c) ? QStringLiteral("guest") : wsUser.value(c);
    o["role"] = wsRole.value(c);
    o["webLogin"] = !wsUser.value(c).isEmpty();
    o["buildId"] = spaBuildId;
    o["version"] = QString(FLEXWEB_VERSION);
    sendJsonTo(c, o);
}

// ---- Who has the radio --------------------------------------------------

bool webServer::claimPresent(const QString &user, QWebSocket *but) const
{
    for (QWebSocket *c : wsClients)
        if (c != but && !isAmpOnly(c) && c->state() == QAbstractSocket::ConnectedState && wsUser.value(c) == user) return true;
    return false;
}

int webServer::claimListeners(QWebSocket *but) const
{
    if (!station_) return 0;
    int n = 0;
    for (QWebSocket *c : wsClients)
        if (c != but && !isAmpOnly(c) && !isAnonGuest(c) && isGuest(c) && c->state() == QAbstractSocket::ConnectedState) ++n;
    return n;
}

void webServer::claimRadio(QWebSocket *c)
{
    const QString user = wsUser.value(c), role = wsRole.value(c);
    if (!station_ || user.isEmpty() || (role != QLatin1String("admin") && role != QLatin1String("operator"))) return;
    if (user == claimUser_) { claimHold_->stop(); return; }
    if (claimUser_.isEmpty()) claimTo(user, QStringLiteral("it was free"));
}

// The radio changes hands ("" = nobody's). Whoever had it goes on listening.
void webServer::claimTo(QString user, const QString &why)      // a copy: takeUser_ is cleared below
{
    if (user == claimUser_) return;
    if (!claimUser_.isEmpty() && txHeld()) unkeyNow("the radio went to someone else");
    qInfo().noquote() << QString("Station: %1 - %2 (%3)").arg(radioNames_.value(radioIndex_),
        user.isEmpty() ? QString("free, %1 let go").arg(claimUser_)
        : claimUser_.isEmpty() ? QString("operated by %1").arg(user)
        : QString("%1 takes over from %2").arg(user, claimUser_), why);
    if (!user.isEmpty() && guestSnapTaken_) restoreGuestSnapshot("an operator took the radio");
    const QString was = claimUser_;
    claimUser_ = user;
    claimSince_ = nowMs();
    claimHold_->stop();
    takeEnd();
    const QList<QWebSocket *> clients = wsClients;
    for (QWebSocket *c : clients) {
        const QString u = wsUser.value(c);
        if (!isAmpOnly(c) && !u.isEmpty() && (u == was || u == user)) sendCurrentState(c);
    }
    claimTell();
    broadcastGuestMode();
    updateAmpAwake();
    updateTunerLeave();
    scheduleClientsBroadcast();
    stationStatus();
}

void webServer::claimLetGo(const QString &user, const char *why)
{
    if (!station_ || user.isEmpty() || user != claimUser_) return;
    claimTo(takeUser_, QLatin1String(why));     // straight to who was taking over, if anyone
}

// A page of theirs has gone (already out of wsClients).
void webServer::claimLeft(const QString &user)
{
    if (!station_ || user.isEmpty()) return;
    if (user == takeUser_ && !claimPresent(user)) { takeEnd(); claimTell(); }
    if (user != claimUser_ || claimPresent(user)) return;
    if (!takeUser_.isEmpty()) { claimTo(takeUser_, QStringLiteral("they left")); return; }
    claimHold_->start(claimHoldMs());
}

void webServer::claimCheck()
{
    if (claimUser_.isEmpty()) return;
    const QString r = webAuth::role(claimUser_);
    if (r != QLatin1String("admin") && r != QLatin1String("operator")) claimTo(QString(), QStringLiteral("may no longer operate"));
}

bool webServer::claimCommand(QWebSocket *client, const QString &type)
{
    if (!client) return false;
    const QString user = wsUser.value(client);
    if (type == QLatin1String("operate")) {
        if (isAmpOnly(client) || barred_.contains(client)) return true;
        claimRadio(client);
        sendJsonTo(client, claimJson(client));
        return true;
    }
    if (type == QLatin1String("takeOver")) {
        if (!isAdmin(client) || isAmpOnly(client) || barred_.contains(client) || user == claimUser_ || !takeUser_.isEmpty()) return true;
        if (claimUser_.isEmpty()) { claimRadio(client); return true; }
        if (!claimPresent(claimUser_)) { claimTo(user, QStringLiteral("they were not there")); return true; }
        qInfo().noquote() << QString("Station: %1 asks to take over from %2").arg(user, claimUser_);
        takeUser_ = user;
        takeAt_ = nowMs() + takeWarnMs();
        takeWaits_ = false;
        takeTimer_->start();
        claimTell();
        return true;
    }
    if (type == QLatin1String("takeOverCancel")) {
        if (user == takeUser_ && !takeUser_.isEmpty()) { takeEnd(); claimTell(); }
        return true;
    }
    if (type == QLatin1String("letGo")) {
        if (user == claimUser_ && !takeUser_.isEmpty()) { takeAt_ = nowMs(); takeTick(); }
        return true;
    }
    return false;
}

void webServer::takeEnd()
{
    takeUser_.clear();
    takeWaits_ = false;
    if (takeTimer_) takeTimer_->stop();
}

void webServer::takeTick()
{
    if (takeUser_.isEmpty()) return;
    if (nowMs() < takeAt_) return;
    if (remoteTxNow() || ampTxAir_) {
        if (!takeWaits_) { takeWaits_ = true; claimTell(); }
        return;
    }
    claimTo(takeUser_, QStringLiteral("after the warning"));
}

QJsonObject webServer::claimJson(QWebSocket *c) const
{
    const QString me = wsUser.value(c), role = wsRole.value(c);
    const bool guest = isAnonGuest(c);
    QJsonObject o{{"type", "station"}, {"radio", radioNames_.value(radioIndex_)},
                  {"user", claimUser_.isEmpty() || !guest ? claimUser_ : QStringLiteral("Another operator")},
                  {"mine", !me.isEmpty() && me == claimUser_},
                  {"listening", isGuest(c)},
                  {"may", role == QLatin1String("admin") || role == QLatin1String("operator")}};
    if (!takeUser_.isEmpty()) {
        o["take"] = QJsonObject{{"by", guest ? QStringLiteral("An administrator") : takeUser_}, {"mine", me == takeUser_},
                                {"secs", int(qMax<qint64>(0, takeAt_ - nowMs() + 999) / 1000)}, {"waits", takeWaits_}};
    }
    return o;
}

void webServer::claimTell()
{
    const QList<QWebSocket *> clients = wsClients;
    for (QWebSocket *c : clients) if (!isAmpOnly(c)) sendJsonTo(c, claimJson(c));
}
