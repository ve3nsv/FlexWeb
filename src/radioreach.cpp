#include "smartlinkclient.h"
#include "radioreach.h"
#include "flexprotocol.h"

#include <QHostAddress>
#include <QHostInfo>
#include <QPointer>
#include <QRandomGenerator>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtEndian>
#include <QDebug>

static const int kProbeMs = 3000;
static const int kFreshMs = 45000;       // one round and a probe: older is not shown
static const int kLingerMs = 60000;

RadioReach::RadioReach(QObject *parent) : QObject(parent)
{
    clock_.start();
    timer_.setInterval(30000);
    connect(&timer_, &QTimer::timeout, this, [this]() { probeAll(); });
    linger_.setSingleShot(true);
    linger_.setInterval(kLingerMs);
    connect(&linger_, &QTimer::timeout, this, [this]() { if (!active_) dropSockets(); });
    ownRetry_.setSingleShot(true);
    connect(&ownRetry_, &QTimer::timeout, this, [this]() { ownListUpdate(); });
    autoTimer_.setInterval(2000);
    connect(&autoTimer_, &QTimer::timeout, this, [this]() {
        for (int i = 0; i < targets_.size(); ++i)
            if (isFlexAuto(targets_[i]) && gen_[i]) probe(i);
    });
}

bool RadioReach::isFlexAuto(const Target &t)
{
    return t.type == QLatin1String("flex")
        && (t.host.isEmpty() || t.host.compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0);
}

QString RadioReach::state(int i) const
{
    if (i < 0 || i >= state_.size()) return QStringLiteral("none");
    if (state_[i] == QLatin1String("none")) return state_[i];
    const bool fresh = at_[i] >= 0 && clock_.elapsed() - at_[i] < kFreshMs;
    return fresh && !state_[i].isEmpty() ? state_[i] : QStringLiteral("checking");
}

void RadioReach::setTargets(const QVector<Target> &targets)
{
    bool same = targets.size() == targets_.size();
    for (int i = 0; same && i < targets.size(); ++i)
        same = targets[i].name == targets_[i].name && targets[i].type == targets_[i].type
            && targets[i].host == targets_[i].host && targets[i].port == targets_[i].port;
    if (same) return;
    targets_ = targets;
    state_ = QVector<QString>(targets.size());
    why_ = QVector<QString>(targets.size());
    logged_ = QVector<QString>(targets.size());
    misses_ = QVector<int>(targets.size(), 0);
    gen_ = QVector<quint64>(targets.size(), 0);
    at_ = QVector<qint64>(targets.size(), -1);
    fails_ = QVector<int>(targets.size(), 0);
    dropSockets();
    if (active_) QTimer::singleShot(500, this, [this]() { if (active_) probeAll(); });
}

void RadioReach::setActive(bool on)
{
    if (on == active_) return;
    active_ = on;
    if (on) {
        linger_.stop();
        timer_.start();
        QTimer::singleShot(500, this, [this]() { if (active_) probeAll(); });
        return;
    }
    timer_.stop();
    autoTimer_.stop();
    ownListStop();
    linger_.start();
    // Nothing more is sent: the probes under way are dropped, the results
    // keep their age (state).
    for (int i = 0; i < gen_.size(); ++i) { gen_[i] = 0; misses_[i] = 0; fails_[i] = 0; }
    pendGen_.fill(0);
}

void RadioReach::setSmartLinkRadios(bool known, const QStringList &radios)
{
    slKnown_ = known;
    slRadios_ = radios;
    ownListUpdate();
    reprobeSmartLink();
}

void RadioReach::reprobeSmartLink()
{
    if (!active_) return;
    for (int i = 0; i < targets_.size(); ++i)
        if (targets_[i].type == QLatin1String("smartlink") && gen_[i]) probe(i);
}

void RadioReach::ownListStop()
{
    ownRetry_.stop();
    ownKnown_ = false;
    ownRadios_.clear();
    if (!ownSl_) return;
    ownSl_->disconnect(this);
    ownSl_->close();
    ownSl_->deleteLater();
    ownSl_ = nullptr;
}

// Our own list is wanted while a page is open, a SmartLink radio is in the
// menu and the radio's link has none; never a second session beside the link's.
void RadioReach::ownListUpdate()
{
    bool any = false;
    for (const Target &t : targets_) any = any || t.type == QLatin1String("smartlink");
    if (!active_ || !any || slKnown_ || !smartLinkClient::haveStoredToken()) { ownListStop(); return; }
    if (ownSl_ || ownRetry_.isActive()) return;
    ownSl_ = new smartLinkClient(this);
    auto again = [this]() {
        const bool was = ownKnown_;
        ownListStop();
        ownRetry_.start(60000);
        if (was) reprobeSmartLink();
    };
    QObject::connect(ownSl_, &smartLinkClient::radioList, this, [this](const QList<smartLinkRadio> &radios) {
        ownRadios_.clear();
        for (const smartLinkRadio &r : radios) ownRadios_ << r.serial + "\n" + r.nickname + "\n" + r.model + "\n" + r.callsign;
        ownKnown_ = true;
        reprobeSmartLink();
    });
    QObject::connect(ownSl_, &smartLinkClient::authFailed, this, [again](const QString &) { again(); }, Qt::QueuedConnection);
    QObject::connect(ownSl_, &smartLinkClient::serverDisconnected, this, [again]() { again(); }, Qt::QueuedConnection);
    if (!ownSl_->loginWithStoredToken()) again();
}

void RadioReach::probeAll()
{
    if (!active_) return;
    for (int i = 0; i < targets_.size(); ++i) probe(i);
}

void RadioReach::probe(int i)
{
    const Target &t = targets_[i];
    const quint64 gen = nextGen_++;
    gen_[i] = gen;
    if (linkUp && linkUp(i)) { result(i, gen, QStringLiteral("up"), QString()); return; }
    if (t.type == QLatin1String("icomlan") && !t.host.isEmpty()) probeIcom(i, gen);
    else if (isFlexAuto(t)) probeFlexAuto(i, gen);
    else if (t.type == QLatin1String("flex")) probeFlex(i, gen);
    else if (t.type == QLatin1String("smartlink") && (slKnown_ || ownKnown_)) {
        // Found exactly as the link will find it (smartLinkClient::findRadio).
        QList<smartLinkRadio> radios;
        for (const QString &r : slKnown_ ? slRadios_ : ownRadios_) {
            const QStringList f = r.split(QLatin1Char('\n'));
            smartLinkRadio x;
            x.serial = f.value(0);
            x.nickname = f.value(1);
            x.model = f.value(2);
            x.callsign = f.value(3);
            radios << x;
        }
        const bool found = smartLinkClient::findRadio(radios, t.host) >= 0;
        result(i, gen, found ? QStringLiteral("up") : QStringLiteral("down"),
               found ? QString() : QStringLiteral("not online"));
    } else {
        if (t.type == QLatin1String("smartlink")) ownListUpdate();
        result(i, gen, QStringLiteral("none"), QString());
    }
}

// "auto" has no address to try: the Flex's own broadcast says it is there.
void RadioReach::flexAutoListen()
{
    if (flexSock_) return;
    auto *sock = new QUdpSocket(this);
    if (!sock->bind(QHostAddress(QHostAddress::AnyIPv4), 4992, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        if (!flexSockTried_)
            qInfo().noquote() << "Radio check: cannot listen for a Flex on UDP 4992 (" + sock->errorString()
                                     + ") - a Flex set to \"auto\" is not checked";
        flexSockTried_ = true;
        sock->deleteLater();
        return;
    }
    flexSockTried_ = true;
    flexSince_ = clock_.elapsed();
    connect(sock, &QUdpSocket::readyRead, this, [this, sock]() {
        bool flex = false;
        while (sock->hasPendingDatagrams()) {
            QByteArray d(int(sock->pendingDatagramSize()), '\0');
            sock->readDatagram(d.data(), d.size());
            const QMap<QString, QString> kv = flexProtocol::parseDiscovery(d);
            flex = flex || kv.contains(QStringLiteral("serial")) || kv.contains(QStringLiteral("model"));
        }
        if (!flex) return;
        flexHeardAt_ = clock_.elapsed();
        if (!active_) return;
        for (int i = 0; i < targets_.size(); ++i)
            if (isFlexAuto(targets_[i]) && gen_[i] && state(i) != QLatin1String("up")) probe(i);
    });
    flexSock_ = sock;
}

void RadioReach::probeFlexAuto(int i, quint64 gen)
{
    flexAutoListen();
    if (!flexSock_) { result(i, gen, QStringLiteral("none"), QString()); return; }
    if (!autoTimer_.isActive()) autoTimer_.start();
    if (flexHeard()) result(i, gen, QStringLiteral("up"), QString());
    else if (clock_.elapsed() - flexSince_ >= 10000) {
        misses_[i] = 1;                  // 10 s of silence is the answer: no second try
        result(i, gen, QStringLiteral("down"), QStringLiteral("no answer"));
    }
}

void RadioReach::withAddress(int i, quint64 gen, std::function<void(const QHostAddress &)> fn)
{
    const QHostAddress direct(targets_[i].host);
    if (!direct.isNull()) { fn(direct); return; }
    QPointer<RadioReach> self(this);
    QHostInfo::lookupHost(targets_[i].host, this, [self, i, gen, fn](const QHostInfo &info) {
        if (!self || i >= self->gen_.size() || self->gen_[i] != gen) return;
        for (const QHostAddress &a : info.addresses())
            if (a.protocol() == QAbstractSocket::IPv4Protocol) { fn(a); return; }
        if (!info.addresses().isEmpty()) { fn(info.addresses().first()); return; }
        self->result(i, gen, QStringLiteral("down"), QStringLiteral("no address"));
    });
}

void RadioReach::dropSockets()
{
    for (QUdpSocket *s : sock_) if (s) { s->close(); s->deleteLater(); }
    if (flexSock_) { flexSock_->close(); flexSock_->deleteLater(); }
    flexSock_ = nullptr;
    flexSockTried_ = false;
    flexHeardAt_ = -1;
    autoTimer_.stop();
    sock_ = QVector<QUdpSocket *>(targets_.size(), nullptr);
    pendGen_ = QVector<quint64>(targets_.size(), 0);
    sentId_ = QVector<quint32>(targets_.size(), 0);
}

QUdpSocket *RadioReach::icomSocket(int i)
{
    if (i >= sock_.size()) return nullptr;
    if (sock_[i]) return sock_[i];
    auto *sock = new QUdpSocket(this);
    if (!sock->bind(QHostAddress(QHostAddress::Any), 0)) {
        sock->deleteLater();
        return nullptr;
    }
    sentId_[i] = QRandomGenerator::global()->generate() | 1u;
    connect(sock, &QUdpSocket::readyRead, this, [this, sock, i]() {
        while (sock->hasPendingDatagrams()) {
            QByteArray d(int(sock->pendingDatagramSize()), '\0');
            sock->readDatagram(d.data(), d.size());
            if (i >= pendGen_.size() || d.size() < 16 || qFromLittleEndian<quint16>(d.constData() + 4) != 0x04)
                continue;
            const quint64 g = pendGen_[i];
            if (!g) continue;              // a late answer to a probe already settled
            pendGen_[i] = 0;
            result(i, g, QStringLiteral("up"), QString());
        }
    });
    sock_[i] = sock;
    return sock;
}

void RadioReach::probeIcom(int i, quint64 gen)
{
    const quint16 port = targets_[i].port ? targets_[i].port : 50001;
    withAddress(i, gen, [this, i, gen, port](const QHostAddress &addr) {
        QUdpSocket *sock = icomSocket(i);
        if (!sock) { result(i, gen, QStringLiteral("none"), QString()); return; }
        pendGen_[i] = gen;
        // control_packet: len, type, seq, sentid, rcvdid (little-endian)
        QByteArray pkt(16, '\0');
        qToLittleEndian<quint32>(16, pkt.data());
        qToLittleEndian<quint16>(0x03, pkt.data() + 4);
        qToLittleEndian<quint32>(sentId_[i], pkt.data() + 8);
        for (int k = 0; k < 3; ++k)
            QTimer::singleShot(k * 600, sock, [this, sock, i, gen, pkt, addr, port]() {
                if (i < pendGen_.size() && pendGen_[i] == gen) sock->writeDatagram(pkt, addr, port);
            });
        QTimer::singleShot(kProbeMs, sock, [this, i, gen]() {
            if (i >= pendGen_.size() || pendGen_[i] != gen) return;
            pendGen_[i] = 0;
            result(i, gen, QStringLiteral("down"), QStringLiteral("no answer"));
        });
    });
}

void RadioReach::probeFlex(int i, quint64 gen)
{
    const quint16 port = targets_[i].port ? targets_[i].port : 4992;
    withAddress(i, gen, [this, i, gen, port](const QHostAddress &addr) {
        auto *sock = new QTcpSocket(this);
        auto done = std::make_shared<bool>(false);
        auto finish = [this, sock, i, gen, done](const QString &state, const QString &why) {
            if (*done) return;
            *done = true;
            result(i, gen, state, why);
            sock->abort();
            sock->deleteLater();
        };
        connect(sock, &QTcpSocket::connected, this, [finish]() { finish(QStringLiteral("up"), QString()); });
        auto onError = [finish](QAbstractSocket::SocketError e) {
            finish(QStringLiteral("down"), e == QAbstractSocket::ConnectionRefusedError
                       ? QStringLiteral("refused") : QStringLiteral("no answer"));
        };
#if QT_VERSION < QT_VERSION_CHECK(5, 15, 0)
        connect(sock, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error), this, onError);
#else
        connect(sock, &QAbstractSocket::errorOccurred, this, onError);
#endif
        QTimer::singleShot(kProbeMs, sock, [finish]() { finish(QStringLiteral("down"), QStringLiteral("no answer")); });
        sock->connectToHost(addr, port);
    });
}

void RadioReach::result(int i, quint64 gen, const QString &state, const QString &why)
{
    if (i >= gen_.size() || gen_[i] != gen) return;
    // One unanswered probe is not a radio gone: try again before saying so.
    // ("refused" and "no address" are answers of their own.)
    if (state == QLatin1String("down") && why == QLatin1String("no answer")) {
        if (++misses_[i] == 1) {
            QTimer::singleShot(1000, this, [this, i, gen]() {
                if (active_ && i < gen_.size() && gen_[i] == gen) probe(i);
            });
            return;
        }
    } else {
        misses_[i] = 0;
    }
    const bool same = this->state(i) == state && why_[i] == why;
    at_[i] = clock_.elapsed();
    state_[i] = state;
    why_[i] = why;
    // Down: asked again sooner than the next round, twice (a radio just
    // switched on, or a path that dropped both tries).
    if (state != QLatin1String("down")) fails_[i] = 0;
    else if (!isFlexAuto(targets_[i]) && ++fails_[i] <= 2)
        QTimer::singleShot(fails_[i] == 1 ? 5000 : 10000, this, [this, i, gen]() {
            if (active_ && i < gen_.size() && gen_[i] == gen) probe(i);
        });
    if (same) return;
    // The log gets changes only, not every browser's first check.
    const Target &t = targets_[i];
    const QString key = state + QLatin1Char('/') + why;
    if (state != QLatin1String("none") && logged_[i] != key) {
        if (state == QLatin1String("down"))
            qWarning().noquote() << QString("Radio check: \"%1\" (%2) is not answering (%3)").arg(t.name, t.host, why);
        else if (!logged_[i].isEmpty())
            qInfo().noquote() << QString("Radio check: \"%1\" (%2) is answering again").arg(t.name, t.host);
        else
            qInfo().noquote() << QString("Radio check: \"%1\" (%2) is answering").arg(t.name, t.host);
        logged_[i] = key;
    }
    if (changed) changed();
}
