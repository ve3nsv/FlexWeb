#include "voteengine.h"
#include "wfweb_version.h"
#include "directory.h"
#include "nrworker.h"

#include <QDateTime>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <cmath>

Q_LOGGING_CATEGORY(logVoter, "voter")

namespace {
const char *kHome = "Vote/Home";
double clampD(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }
QString dbText(float v) { return v <= -98.f ? QStringLiteral("no voice") : QStringLiteral("%1 dB").arg(double(v), 0, 'f', 1); }
}

VoteEngine::VoteEngine(QObject *parent) : QObject(parent)
{
    nam_ = new QNetworkAccessManager(this);
    tuneTimer_ = new QTimer(this);          // a spun dial is one retune
    tuneTimer_->setSingleShot(true);
    tuneTimer_->setInterval(100);
    connect(tuneTimer_, &QTimer::timeout, this, &VoteEngine::retune);
    autoTimer_ = new QTimer(this);
    autoTimer_->setInterval(15000);
    connect(autoTimer_, &QTimer::timeout, this, &VoteEngine::autoStep);

    nrThread_ = new QThread(this);
    nrThread_->setObjectName("NoiseReduction");
    nr_ = new NrWorker(kRate);
    nr_->moveToThread(nrThread_);
    connect(nrThread_, &QThread::finished, nr_, &QObject::deleteLater);
    connect(nr_, &NrWorker::audio, this, &VoteEngine::audio);
    connect(nr_, &NrWorker::state, this, [this](int kind, int model, int delayMs, QString note, int loadPct) {
        nrState_ = QJsonObject{{"kind", kind}, {"model", model}, {"delayMs", delayMs}, {"note", note}, {"load", loadPct}};
    });
    nrThread_->start(QThread::HighPriority);
    loadNr();
}

// The noise reduction settings are this program's own (Nr/... in its
// settings), never FlexWeb's file: rxNrConfig::load / save are not used.
void VoteEngine::loadNr()
{
    auto st = store();
    QJsonObject keys;
    rxNrConfig().toJson(keys);
    for (auto it = keys.constBegin(); it != keys.constEnd(); ++it)
        if (st->contains("Nr/" + it.key())) nrCfg_.set(it.key(), st->value("Nr/" + it.key()).toInt());
    if (nrCfg_.kind != rxNrConfig::NNR && nrCfg_.kind != rxNrConfig::NR2) nrCfg_.kind = rxNrConfig::NNR;
    nrUsed_ = nrCfg_.on;
    const rxNrConfig c = nrCfg_;
    QMetaObject::invokeMethod(nr_, [w = nr_, c]() { w->applySettings(c); }, Qt::QueuedConnection);
}

void VoteEngine::saveNr()
{
    auto st = store();
    QJsonObject keys;
    nrCfg_.toJson(keys);
    for (auto it = keys.constBegin(); it != keys.constEnd(); ++it) st->setValue("Nr/" + it.key(), it.value().toInt());
    st->sync();
}

// The voted audio on its way out: through the noise reduction once that was
// switched on (it then stays in the path, so on / off never jumps in time).
void VoteEngine::sendOut(const QByteArray &pcm)
{
    if (!nrUsed_) { emit audio(pcm); return; }
    const qint64 at = QDateTime::currentMSecsSinceEpoch();
    QMetaObject::invokeMethod(nr_, [w = nr_, pcm, at]() { w->process(pcm, at); }, Qt::QueuedConnection);
}

void VoteEngine::setDirectory(Directory *d)
{
    dir_ = d;
    if (dir_) dir_->setHome(store()->value("Station/Grid").toString());
}

VoteEngine::~VoteEngine()
{
    stop();
    nrThread_->quit();
    nrThread_->wait(3000);
}

// VOTER_CONFIG_DIR puts the settings in an ini file there (tests).
std::unique_ptr<QSettings> VoteEngine::store() const
{
    const QByteArray dir = qgetenv("VOTER_CONFIG_DIR");
    if (!dir.isEmpty())
        return std::make_unique<QSettings>(QString::fromLocal8Bit(dir) + "/voter.ini", QSettings::IniFormat);
    return std::make_unique<QSettings>("flexweb-voter", "voter");
}

QList<RemoteRx::Receiver> VoteEngine::receivers() const
{
    auto st = store();
    QList<RemoteRx::Receiver> out;
    for (const QString &id : st->value("Receivers/Order").toStringList()) {
        RemoteRx::Receiver r;
        r.id = id;
        r.name = st->value("Receivers/" + id + "/Name").toString();
        r.url = st->value("Receivers/" + id + "/Url").toString();
        r.password = st->value("Receivers/" + id + "/Password").toString();
        r.kind = st->value("Receivers/" + id + "/Kind").toString();
        if (!r.url.isEmpty()) out << r;
    }
    return out;
}

bool VoteEngine::readReceiver(const QString &id, RemoteRx::Receiver &r) const
{
    for (const RemoteRx::Receiver &x : receivers())
        if (x.id == id) { r = x; return true; }
    return false;
}

QJsonArray VoteEngine::favourites() const
{
    return QJsonDocument::fromJson(store()->value("Favourites").toByteArray()).array();
}

QStringList VoteEngine::memberIds() const
{
    auto st = store();
    QStringList ids;
    const QStringList want = st->value("Vote/Members").toStringList();
    for (const RemoteRx::Receiver &r : receivers())
        if (want.contains(r.id) && ids.size() < kMaxMembers) ids << r.id;
    return ids;
}

RemoteRxProto::Tune VoteEngine::tune() const
{
    auto st = store();
    return RemoteRxProto::tuneFor(st->value("Tune/Mode", "LSB").toString(),
                                  st->value("Tune/Hz", 7185000).toLongLong(), false, 0, 0,
                                  st->value("Tune/Width", 2700).toInt());
}

QJsonObject VoteEngine::configJson() const
{
    auto st = store();
    QJsonObject o;
    o["type"] = "config";
    o["version"] = QStringLiteral(FLEXWEB_VERSION);
    o["rate"] = kRate;
    o["hz"] = double(st->value("Tune/Hz", 7185000).toLongLong());
    o["mode"] = st->value("Tune/Mode", "LSB").toString();
    o["width"] = st->value("Tune/Width", 2700).toInt();
    o["cwPitch"] = st->value("Tune/CwPitch", 600).toInt();
    o["volume"] = st->value("Vote/Volume", 1.0).toDouble();
    o["decide"] = st->value("Vote/Decide", 1.0).toDouble();
    o["hold"] = st->value("Vote/Hold", 1.2).toDouble();
    o["good"] = st->value("Vote/GoodDb", 20.0).toDouble();
    o["match"] = st->value("Vote/Match", true).toBool();
    o["home"] = st->value(kHome).toString();
    o["lock"] = st->value("Vote/Lock").toString();
    o["callsign"] = st->value("Station/Callsign").toString();
    o["grid"] = st->value("Station/Grid").toString();
    o["maxMembers"] = kMaxMembers;
    QJsonObject nr;
    nrCfg_.toJson(nr);
    o["nr"] = nr;
    o["auto"] = st->value("Vote/Auto", false).toBool();
    o["autoTarget"] = st->value("Vote/AutoTarget", 4).toInt();
    const QStringList members = st->value("Vote/Members").toStringList();
    QJsonArray rs;
    for (const RemoteRx::Receiver &r : receivers()) {
        QJsonObject j;
        j["id"] = r.id;
        j["name"] = r.name;
        j["url"] = r.url;
        j["kind"] = r.kind;
        j["hasPassword"] = !r.password.isEmpty();     // the password itself never leaves the server
        j["member"] = members.contains(r.id);
        j["trim"] = st->value("Receivers/" + r.id + "/Trim", 0).toInt();
        j["auto"] = st->value("Receivers/" + r.id + "/Auto").toBool();
        j["pool"] = r.kind == QLatin1String("owrx") ? 1 : RemoteRxProto::parseLinks(r.url).size();
        rs.append(j);
    }
    o["receivers"] = rs;
    QJsonArray fs;
    for (const QJsonValue &v : favourites()) {
        QJsonObject f = v.toObject();
        f.remove("password");
        fs.append(f);
    }
    o["favourites"] = fs;
    o["listening"] = listening_;
    return o;
}

QString VoteEngine::nameOf(int i) const
{
    return i >= 0 && i < members_.size() ? members_[i].name : QStringLiteral("?");
}

int VoteEngine::indexOf(const RxSource *rx) const
{
    for (int i = 0; i < members_.size(); ++i)
        if (rx && members_[i].rx == rx) return i;
    return -1;
}

void VoteEngine::setListening(bool on)
{
    if (on == listening_) return;
    listening_ = on;
    if (on) start(); else stop();
    emit configChanged();
}

void VoteEngine::applySettings()
{
    if (!voter_) return;
    auto st = store();
    RxVoter::Settings vs;
    vs.decideS = st->value("Vote/Decide", 1.0).toDouble();
    vs.holdS = st->value("Vote/Hold", 1.2).toDouble();
    vs.match = st->value("Vote/Match", true).toBool();
    vs.goodDb = st->value("Vote/GoodDb", 20.0).toDouble();
    voter_->setSettings(vs);
    voter_->setVolume(st->value("Vote/Volume", 1.0).toDouble());
    const RemoteRxProto::Tune t = tune();
    voter_->setPassband(t.lo, t.hi);
    // CW or a narrow filter: nothing to vote on by voice; one receiver is kept.
    const QString hold = (t.mode.startsWith(QLatin1String("cw")) || t.hi - t.lo < 1000) ? QStringLiteral("cw") : QString();
    voter_->setHold(!hold.isEmpty());
    for (int i = 0; i < members_.size(); ++i)
        voter_->setTrim(i, st->value("Receivers/" + members_[i].id + "/Trim", 0).toInt());
    if (hold != hold_) {
        hold_ = hold;
        qCInfo(logVoter).noquote() << (hold.isEmpty() ? "Voting on voice again" : "CW / narrow filter - not voting, one receiver is kept");
    }
}

void VoteEngine::start()
{
    stop();
    voter_.reset(new RxVoter(kRate));
    hold_.clear();
    tunedMode_ = tune().mode;
    tunedHz_ = tune().hz;
    applySettings();
    syncMembers();
    pace_ = new QTimer(this);
    pace_->setTimerType(Qt::PreciseTimer);
    pace_->setInterval(10);
    connect(pace_, &QTimer::timeout, this, &VoteEngine::tick);
    statusTimer_ = new QTimer(this);
    statusTimer_->setInterval(100);     // ten pictures a second: at four the page looked like a slow film
    connect(statusTimer_, &QTimer::timeout, this, [this]() { emit status(statusJson()); });
    clock_.start();
    pulled_ = 0;
    pace_->start();
    statusTimer_->start();
    autoTimer_->start();
    QTimer::singleShot(2000, this, &VoteEngine::autoStep);
    QStringList names;
    for (const Member &m : members_) names << m.name;
    qCInfo(logVoter).noquote() << (names.isEmpty() ? QStringLiteral("Listening: no receivers are in the vote yet")
                                                   : QStringLiteral("Listening: voting between ") + names.join(", "));
}

void VoteEngine::stop()
{
    for (Member &m : members_)
        if (m.rx) { m.rx->disconnect(this); m.rx->stop(); m.rx->deleteLater(); }
    members_.clear();
    autoTimer_->stop();
    if (pace_) { pace_->stop(); pace_->deleteLater(); pace_ = nullptr; }
    if (statusTimer_) { statusTimer_->stop(); statusTimer_->deleteLater(); statusTimer_ = nullptr; }
    const bool was = bool(voter_);
    voter_.reset();
    loggedPick_ = ~uint64_t(0);
    loggedOver_ = false;
    slowAt_ = timingAt_ = zeroMs_ = 0;
    if (was) QMetaObject::invokeMethod(nr_, [w = nr_]() { w->reset(); }, Qt::QueuedConnection);
    if (was) qCInfo(logVoter).noquote() << "Stopped: the receivers are released";
}

// Members come and go one by one: the others keep their connection and
// their place in the line-up.
void VoteEngine::syncMembers()
{
    if (!voter_) return;
    const QStringList want = memberIds();
    for (int i = members_.size() - 1; i >= 0; --i) {
        if (want.contains(members_[i].id)) continue;
        if (RxSource *rx = members_[i].rx) { rx->disconnect(this); rx->stop(); rx->deleteLater(); }
        members_.removeAt(i);
        voter_->removeMember(i);
    }
    auto st = store();
    const RemoteRxProto::Tune t = tune();
    const QString call = st->value("Station/Callsign").toString();
    const int pitch = st->value("Tune/CwPitch", 600).toInt();
    for (const QString &id : want) {
        bool have = false;
        for (const Member &m : members_) have = have || m.id == id;
        RemoteRx::Receiver r;
        if (have || !readReceiver(id, r)) continue;
        Member m;
        m.id = id;
        m.name = r.name;
        m.kind = r.kind;
        m.rx = RxSource::create(r.kind, nam_, this);
        m.isAuto = st->value("Receivers/" + id + "/Auto").toBool();
        members_.append(m);
        // MATCH: an UberSDR's audio has been through ka9q-radio's AGC
        // already; the others get it in the voter.
        const int at = voter_->addMember();
        voter_->setNeedsMatch(at, m.kind != QLatin1String("uber"));
        voter_->setTrim(at, st->value("Receivers/" + id + "/Trim", 0).toInt());
        RxSource *rx = m.rx;
        connect(rx, &RxSource::audio, this, [this, rx](QByteArray pcm) { push(indexOf(rx), pcm); });
        connect(rx, &RxSource::level, this, [this, rx](float db, bool dbm) {
            const int i = indexOf(rx);
            if (i >= 0) { members_[i].sDb = db; members_[i].sDbm = dbm; }
        });
        connect(rx, &RxSource::stateChanged, this, [this, rx]() {
            const int i = indexOf(rx);
            if (i < 0) return;
            // A new connection is a new stream: line it up again.
            if (rx->state() == RemoteRx::Listening && members_[i].lastState != RemoteRx::Listening && voter_)
                voter_->reset(i);
            // RemoteRx writes its own "Remote RX: ..." line for each change.
            if (rx->state() != members_[i].lastState && members_[i].kind == QLatin1String("owrx"))
                qCInfo(logVoter).noquote() << QStringLiteral("%1: %2%3").arg(members_[i].name, rx->stateName(),
                                                 rx->detail().isEmpty() ? QString() : QStringLiteral(" - ") + rx->detail());
            members_[i].lastState = rx->state();
        });
        rx->start(r, call, kRate, t, pitch);
    }
    const QString home = st->value(kHome).toString(), lock = st->value("Vote/Lock").toString();
    int h = -1, l = -1;
    for (int i = 0; i < members_.size(); ++i) {
        if (members_[i].id == home) h = i;
        if (members_[i].id == lock) l = i;
    }
    voter_->setHome(h);
    voter_->setLock(l);
}

void VoteEngine::retune()
{
    if (!voter_) return;
    const RemoteRxProto::Tune t = tune();
    const int pitch = store()->value("Tune/CwPitch", 600).toInt();
    for (int i = 0; i < members_.size(); ++i) {
        Member &m = members_[i];
        if (m.rx) {
            // The tuning check measured the other sideband or band (as FlexWeb).
            const RemoteRxProto::Tune was = m.rx->dialTune();
            if (was.mode != t.mode || RemoteRxProto::bandOf(was.hz) != RemoteRxProto::bandOf(t.hz)) voter_->resetTune(i);
            // A tuning correction holds for one band.
            if (m.rx->tuneOffset() && RemoteRxProto::bandOf(m.rx->dialTune().hz) != RemoteRxProto::bandOf(t.hz)) m.rx->setTuneOffset(0);
            m.rx->tune(t, pitch);
        }
    }
    // A new frequency or sideband is another conversation.
    if (t.mode != tunedMode_ || std::llabs(t.hz - tunedHz_) > 500) { voter_->newFrequency(); tunedMode_ = t.mode; tunedHz_ = t.hz; }
    applySettings();
}

void VoteEngine::push(int member, const QByteArray &pcm)
{
    if (!voter_ || member < 0 || member >= members_.size() || pcm.size() < 2) return;
    const int16_t *x = reinterpret_cast<const int16_t *>(pcm.constData());
    const int n = int(pcm.size() / 2);
    voter_->push(member, x, n);
    for (int i = 0; i < n; i += 16)
        if (x[i]) { inAt_ = QDateTime::currentMSecsSinceEpoch(); break; }
}

void VoteEngine::tick()
{
    if (!voter_) return;
    const int hop = kRate / 50;
    const qint64 want = clock_.nsecsElapsed() / 1000 * kRate / 1000000;
    qint64 due = want - pulled_;
    if (due > kRate / 2) {                  // this thread stalled: carry on from now, no burst
        qCInfo(logVoter).noquote() << QStringLiteral("Vote clock stalled %1 ms - the program was busy; that audio is skipped").arg((due - hop) * 1000 / kRate);
        pulled_ = want - hop;
        due = hop;
    }
    if (due < hop) return;
    const int n = int(due / hop) * hop;
    QByteArray pcm(n * 2, Qt::Uninitialized);
    if (members_.isEmpty()) pcm.fill(0);
    else voter_->pull(reinterpret_cast<int16_t *>(pcm.data()), n);
    pulled_ += n;
    if (!members_.isEmpty()) { watchdog(n); logVote(); }
    sendOut(pcm);
}

// The vote putting out digital silence for 2 s while its receivers bring
// audio is the vote stuck (a receiver's hiss is never zeros): logged with its
// state and started over. Once a minute at most.
void VoteEngine::watchdog(int n)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!voter_->silent() || now - inAt_ > 500) { zeroMs_ = 0; return; }
    zeroMs_ += qint64(n) * 1000 / kRate;
    if (zeroMs_ < 2000 || restarting_ || (restartAt_ && now - restartAt_ < 60000)) return;
    restarting_ = true;
    restartAt_ = now;
    qCWarning(logVoter).noquote() << QStringLiteral("The vote put out digital silence for %1 ms while its receivers had audio - starting it over. State: %2")
                                         .arg(zeroMs_).arg(QString::fromStdString(voter_->debugState()));
    QMetaObject::invokeMethod(this, [this]() {       // posted: tick() is still using the voter
        restarting_ = false;
        zeroMs_ = 0;
        if (listening_) start();
    }, Qt::QueuedConnection);
}

void VoteEngine::slowUpdate()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - slowAt_ < 250) return;
    slowAt_ = now;
    const int n = members_.size();
    // A receiver whose voice comes out pitched off the home receiver's is
    // tuned off it: its dial is moved by that much, at most every 20 s.
    for (int i = 0; i < n; ++i) {
        Member &vm = members_[i];
        if (now - vm.retunedAt < 20000) continue;
        const RxVoter::Stat st = voter_->stat(i);
        if (!st.tuneKnown || std::fabs(st.tuneHz) < 8.f) continue;
        const int off = qBound(-300, vm.rx->tuneOffset() + RemoteRxProto::dialStep(vm.rx->dialTune().mode, int(std::lround(st.tuneHz))), 300);
        qCInfo(logVoter).noquote() << QStringLiteral("%1 sounds %2 Hz %3 than the home receiver - its dial moved %4 Hz (now %5 Hz off)")
            .arg(vm.name).arg(double(std::fabs(st.tuneHz)), 0, 'f', 0).arg(st.tuneHz > 0 ? QStringLiteral("higher") : QStringLiteral("lower"))
            .arg(off - vm.rx->tuneOffset()).arg(off);
        vm.rx->setTuneOffset(off);
        voter_->resetTune(i);
        vm.retunedAt = now;
    }
    // LAGGING: the receiver that arrives last holds every other back by what
    // it trails the next slowest.
    int slowest = -1, others = 0;
    float lo = 1e9f, next = 1e9f;
    for (int i = 0; i < n; ++i) {
        const RxVoter::Stat st = voter_->stat(i);
        if (!st.live || st.late) continue;
        ++others;
        if (st.delayMs < lo) { next = lo; lo = st.delayMs; slowest = i; }
        else if (st.delayMs < next) next = st.delayMs;
    }
    for (int i = 0; i < n; ++i) {
        Member &m = members_[i];
        const float r = (i == slowest && others >= 2 && next < 1e8f) ? next - lo : 0.f;
        if (r >= 150.f) {
            if (!m.slowSince) m.slowSince = now;
            if (m.slowMs > 0.f || now - m.slowSince >= 3000) m.slowMs = r;
        } else {
            m.slowSince = 0;
            m.slowMs = r < 100.f ? 0.f : (m.slowMs > 0.f ? r : 0.f);
        }
        if (m.slowMs > 0.f && (m.logSlow <= 0.f || m.slowMs > m.logSlow + 150.f)) {
            m.logSlow = m.slowMs;
            qCInfo(logVoter).noquote() << QStringLiteral("%1 is lagging the vote - every receiver is held %2 ms longer for it").arg(m.name).arg(double(m.slowMs), 0, 'f', 0);
        } else if (m.slowMs <= 0.f && m.logSlow > 0.f) {
            m.logSlow = 0.f;
            qCInfo(logVoter).noquote() << QStringLiteral("%1 no longer lags the vote").arg(m.name);
        }
    }
}

// One line per pick, move, over's end and timing change, so the log shows
// what was heard and why.
void VoteEngine::logVote()
{
    slowUpdate();
    const RxVoter::Pick p = voter_->lastPick();
    if (p.member >= 0 && p.frame != loggedPick_) {
        loggedPick_ = p.frame;
        QString why = voter_->lock() >= 0 ? QStringLiteral("locked, ") : QString();
        why += QStringLiteral("SNR ") + dbText(p.snrDb);
        if (p.good) why += QStringLiteral(" (good enough: %1 dB over the over so far)").arg(double(p.goodDb), 0, 'f', 1);
        if (p.next >= 0) why += QStringLiteral(", next best %1 %2").arg(nameOf(p.next), dbText(p.nextDb));
        if (std::fabs(p.joinMs) >= 10.f)
            why += QStringLiteral(" (joined %1 ms %2 of the clock)").arg(std::lround(std::fabs(p.joinMs))).arg(p.joinMs > 0 ? QStringLiteral("ahead") : QStringLiteral("behind"));
        qCInfo(logVoter).noquote() << (p.moved ? "Vote moved to" : "Vote picked") << nameOf(p.member) << "-" << why;
    }
    for (int i = 0; i < members_.size(); ++i) {
        Member &m = members_[i];
        const RxVoter::Stat st = voter_->stat(i);
        if ((st.stallMs > 0.f) != (m.logStall > 0.f) || st.stallMs > m.logStall + 50.f) {
            if (st.stallMs > 0.f)
                qCInfo(logVoter).noquote() << QStringLiteral("%1 keeps stalling - its audio stops and bursts back (the worst %2 ms); it loses the vote while its audio is stopped").arg(m.name).arg(double(st.stallMs), 0, 'f', 0);
            else
                qCInfo(logVoter).noquote() << QStringLiteral("%1 no longer stalls (none for 2 min)").arg(m.name);
            m.logStall = st.stallMs;
        }
        if (st.other != m.logOther) {
            m.logOther = st.other;
            qCInfo(logVoter).noquote() << (st.other ? QStringLiteral("%1 hears a different conversation from the others - not picked while it does")
                                                    : QStringLiteral("%1 is back in the vote (no longer heard on a different conversation)")).arg(m.name);
        }
        if (st.lateChanges != m.logLate) {
            m.logLate = st.lateChanges;
            if (st.late)
                qCInfo(logVoter).noquote() << QStringLiteral("Vote stops waiting for %1 - it arrives %2 ms after the others and was not heard for 30 s").arg(m.name).arg(double(st.lateMs), 0, 'f', 0);
            else
                qCInfo(logVoter).noquote() << QStringLiteral("Vote waits for %1 again").arg(m.name);
        }
        if (st.realigns != m.logRealign)
            qCInfo(logVoter).noquote() << QStringLiteral("Vote re-lined %1 by %2 ms (now held %3 ms)").arg(m.name).arg(double(st.realignMs), 0, 'f', 0).arg(double(st.delayMs), 0, 'f', 0);
        if (st.restarts != m.logRestart) {
            if (st.lostN != m.logLost)
                qCInfo(logVoter).noquote() << QStringLiteral("Vote restarted %1 - about %2 ms of its audio was lost on the way; it is lined up again").arg(m.name).arg(double(st.lostMs), 0, 'f', 0);
            else
                qCInfo(logVoter).noquote() << QStringLiteral("Vote restarted %1 - its audio ran too far behind or ahead (buffer %2 ms)").arg(m.name).arg(double(st.bufferMs), 0, 'f', 0);
        }
        m.logRealign = st.realigns;
        m.logRestart = st.restarts;
        m.logLost = st.lostN;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!timingAt_) timingAt_ = now + 10000;
    if (now >= timingAt_) {
        timingAt_ = now + 60000;
        QStringList held;
        for (int i = 0; i < members_.size(); ++i) {
            const RxVoter::Stat st = voter_->stat(i);
            if (!st.live) held << QStringLiteral("%1 no audio").arg(nameOf(i));
            else if (st.late) held << QStringLiteral("%1 not waited for (%2 ms late)").arg(nameOf(i)).arg(double(st.lateMs), 0, 'f', 0);
            else held << QStringLiteral("%1 %2 ms").arg(nameOf(i)).arg(double(st.bufferMs), 0, 'f', 0);
        }
        qCInfo(logVoter).noquote() << QStringLiteral("Vote timing - held ") + held.join(", ")
            + QStringLiteral("; %1 moves off a receiver that ran dry; %2 gaps several receivers had at once").arg(qulonglong(voter_->failovers())).arg(qulonglong(voter_->sharedStalls()));
    }
    const bool over = voter_->overActive();
    if (loggedOver_ && !over)
        qCInfo(logVoter).noquote() << QStringLiteral("Over ended on %1 (%2 moves in overs so far)").arg(nameOf(voter_->heard())).arg(qulonglong(voter_->moves()));
    loggedOver_ = over;
}

QJsonObject VoteEngine::statusJson() const
{
    QJsonObject o;
    o["type"] = "vote";
    o["listening"] = listening_;
    if (!voter_) return o;
    const int heard = voter_->heard();
    o["heard"] = heard >= 0 && heard < members_.size() ? members_[heard].id : QString();
    o["over"] = voter_->overActive();
    o["moves"] = double(voter_->moves());
    if (!hold_.isEmpty()) o["hold"] = hold_;
    if (nrCfg_.on && !nrState_.isEmpty()) o["nr"] = nrState_;
    QJsonArray ms;
    for (int i = 0; i < members_.size(); ++i) {
        const Member &vm = members_[i];
        const RxVoter::Stat st = voter_->stat(i);
        QJsonObject m;
        m["id"] = vm.id;
        if (vm.isAuto) m["auto"] = true;
        m["state"] = vm.rx->stateName();
        m["detail"] = vm.rx->detail();
        const int left = vm.rx->dailyLeftSecs();
        if (left >= 0) m["dailyLeftS"] = left;
        m["live"] = st.live;
        m["voiced"] = st.voiced;
        if (st.snrDb > -90.f) m["snr"] = std::round(st.snrDb * 10.0) / 10.0;
        m["bufferMs"] = int(std::lround(st.bufferMs));
        if (st.other) m["other"] = true;
        if (st.late) m["lateMs"] = int(std::lround(st.lateMs));
        if (vm.slowMs > 0.f) m["slowMs"] = int(std::lround(vm.slowMs));
        if (st.stallMs > 0.f) m["stallMs"] = int(std::lround(st.stallMs));
        if (vm.rx->tuneOffset()) m["tuneHz"] = vm.rx->tuneOffset();
        if (vm.sDb > -900.f) { m["level"] = std::round(vm.sDb * 10.0) / 10.0; m["levelDbm"] = vm.sDbm; }
        m["gainDb"] = std::round(st.gainDb * 10.0) / 10.0;
        ms.append(m);
    }
    o["members"] = ms;
    return o;
}

QJsonObject VoteEngine::command(const QJsonObject &c)
{
    const QString cmd = c["cmd"].toString();
    const auto err = [](const QString &t) { QJsonObject e; e["error"] = t; return e; };
    auto st = store();
    if (cmd == "setTune") {
        if (c.contains("hz")) {
            const qint64 hz = qint64(c["hz"].toDouble());
            if (hz < 10000 || hz > 2000000000LL) return err("That frequency is out of range");
            st->setValue("Tune/Hz", hz);
        }
        if (c.contains("mode")) {
            const QString m = c["mode"].toString().toUpper();
            if (!QStringList{"LSB", "USB", "AM", "SAM", "CW", "FM"}.contains(m)) return err("Unknown mode");
            st->setValue("Tune/Mode", m);
            if (!c.contains("width")) st->remove("Tune/Width");      // the mode's usual width
        }
        if (c.contains("width")) st->setValue("Tune/Width", qBound(50, c["width"].toInt(), 12000));
        if (c.contains("cwPitch")) st->setValue("Tune/CwPitch", qBound(300, c["cwPitch"].toInt(), 1000));
        st->sync();
        if (voter_) tuneTimer_->start();
    } else if (cmd == "setVote") {
        if (c.contains("decide")) st->setValue("Vote/Decide", clampD(c["decide"].toDouble(), 0.3, 5.0));
        if (c.contains("hold")) st->setValue("Vote/Hold", clampD(c["hold"].toDouble(), 0.3, 5.0));
        if (c.contains("good")) st->setValue("Vote/GoodDb", clampD(c["good"].toDouble(), 0.0, 40.0));
        if (c.contains("match")) st->setValue("Vote/Match", c["match"].toBool());
        if (c.contains("volume")) st->setValue("Vote/Volume", clampD(c["volume"].toDouble(), 0.0, 4.0));
        if (c.contains("home")) st->setValue(kHome, c["home"].toString());
        if (c.contains("lock")) st->setValue("Vote/Lock", c["lock"].toString());
        st->sync();
        applySettings();
        if (c.contains("home") || c.contains("lock")) syncMembers();
        if (c.contains("volume") && c.size() == 2) return {};          // a slider: no config echo
    } else if (cmd == "setNr") {
        // FlexWeb's own keys (nnr, nrKind, nnrModel, nnrStrength, nr2Max, ...), each clamped by rxNrConfig.
        const rxNrConfig was = nrCfg_;
        for (auto it = c.constBegin(); it != c.constEnd(); ++it)
            if (rxNrConfig::isKey(it.key())) nrCfg_.set(it.key(), it.value().toInt());
        if (nrCfg_.kind != rxNrConfig::NNR && nrCfg_.kind != rxNrConfig::NR2) nrCfg_.kind = was.kind;
        st.reset();
        saveNr();
        if (nrCfg_.on) nrUsed_ = true;
        if (!nrCfg_.on) nrState_ = QJsonObject();
        const rxNrConfig cfg = nrCfg_;
        QMetaObject::invokeMethod(nr_, [w = nr_, cfg]() { w->applySettings(cfg); }, Qt::QueuedConnection);
        if (was.on != cfg.on || was.kind != cfg.kind || was.model != cfg.model)
            qCInfo(logVoter).noquote() << (cfg.on ? QStringLiteral("Noise reduction asked for: %1%2").arg(rxNr::name(cfg.kind)).arg(cfg.kind == rxNrConfig::NNR ? (cfg.model ? " Premium" : " Standard") : "")
                                                 : QStringLiteral("Noise reduction asked off"));
        else return {};                                                  // a slider: no config echo
    } else if (cmd == "setStation") {
        if (c.contains("callsign")) st->setValue("Station/Callsign", c["callsign"].toString().trimmed().toUpper().left(16));
        if (c.contains("grid")) st->setValue("Station/Grid", c["grid"].toString().trimmed().left(8));
        st->sync();
        if (dir_) dir_->setHome(st->value("Station/Grid").toString());
    } else if (cmd == "setAuto") {
        const bool autoWas = st->value("Vote/Auto").toBool();
        if (c.contains("on")) st->setValue("Vote/Auto", c["on"].toBool());
        if (c.contains("target")) st->setValue("Vote/AutoTarget", qBound(2, c["target"].toInt(), kMaxMembers));
        st->sync();
        if (autoWas != st->value("Vote/Auto").toBool())
            qCInfo(logVoter).noquote() << (st->value("Vote/Auto").toBool() ? "Automatic receivers: on" : "Automatic receivers: off (the ones it added stay until removed)");
        QTimer::singleShot(0, this, &VoteEngine::autoStep);
    } else if (cmd == "addReceiver") {
        RemoteRx::Receiver r;
        r.name = c["name"].toString().left(64).trimmed();
        r.kind = c["kind"].toString();
        r.password = c["password"].toString();
        r.url = c["url"].toString();
        st.reset();
        QString e;
        if (!addSaved(r, false, &e)) return err(e);
        syncMembers();
    } else if (cmd == "removeReceiver") {
        RemoteRx::Receiver r;
        if (!readReceiver(c["id"].toString(), r)) return err("No such receiver");
        st.reset();
        removeSaved(r.id);
        // One taken out by hand is not brought back by the automatic mode for a day.
        autoDropped_.insert(r.url, QDateTime::currentMSecsSinceEpoch() + 24 * 3600 * 1000LL);
        syncMembers();
    } else if (cmd == "setTrim") {
        // Added to the receiver's signal to noise when the vote compares.
        RemoteRx::Receiver r;
        if (!readReceiver(c["id"].toString(), r)) return err("No such receiver");
        const int db = qBound(-kTrimMax, c["db"].toInt(), kTrimMax);
        st->setValue("Receivers/" + r.id + "/Trim", db);
        st->sync();
        applySettings();
        qCInfo(logVoter).noquote() << QStringLiteral("Trim: %1 %2 dB").arg(r.name, (db > 0 ? "+" : "") + QString::number(db));
    } else if (cmd == "setFavourite") {
        const QString url = c["url"].toString().trimmed().left(2000), kind = c["kind"].toString();
        QJsonArray fs = favourites();
        for (int i = fs.size() - 1; i >= 0; --i)
            if (fs[i].toObject()["url"].toString() == url) fs.removeAt(i);
        if (c["on"].toBool()) {
            if (url.isEmpty() || !QStringList{"kiwi", "web888", "uber", "owrx"}.contains(kind)) return err("Unknown kind of receiver");
            if (fs.size() >= kMaxFavourites) return err(QStringLiteral("At most %1 favourites").arg(kMaxFavourites));
            QJsonObject f{{"name", c["name"].toString().left(64).trimmed()}, {"url", url}, {"kind", kind}};
            for (const RemoteRx::Receiver &r : receivers())
                if (r.url == url && !r.password.isEmpty()) f["password"] = r.password;     // it needs one when put back
            fs.append(f);
        }
        st->setValue("Favourites", QJsonDocument(fs).toJson(QJsonDocument::Compact));
        st->sync();
    } else if (cmd == "addFavourite") {
        // Into the list and the vote.
        for (const QJsonValue &v : favourites()) {
            const QJsonObject f = v.toObject();
            if (f["url"].toString() != c["url"].toString()) continue;
            if (memberIds().size() >= kMaxMembers) return err(QStringLiteral("At most %1 receivers can be in the vote").arg(kMaxMembers));
            RemoteRx::Receiver r;
            r.name = f["name"].toString();
            r.url = f["url"].toString();
            r.kind = f["kind"].toString();
            r.password = f["password"].toString();
            st.reset();
            QString e;
            if (!addSaved(r, false, &e)) return err(e);
            syncMembers();
            emit configChanged();
            return {};
        }
        return err("No such favourite");
    } else if (cmd == "setMember") {
        const QString id = c["id"].toString();
        RemoteRx::Receiver r;
        if (!readReceiver(id, r)) return err("No such receiver");
        QStringList members = st->value("Vote/Members").toStringList();
        members.removeAll(id);
        if (c["on"].toBool()) {
            if (memberIds().size() - (memberIds().contains(id) ? 1 : 0) >= kMaxMembers)
                return err(QStringLiteral("At most %1 receivers can be in the vote").arg(kMaxMembers));
            members << id;
        }
        st->setValue("Vote/Members", members);
        st->sync();
        syncMembers();
    } else {
        return err("Unknown command");
    }
    emit configChanged();
    return {};
}

bool VoteEngine::addSaved(RemoteRx::Receiver r, bool isAuto, QString *error)
{
    const auto fail = [&](const QString &t) { if (error) *error = t; return false; };
    if (!QStringList{"kiwi", "web888", "uber", "owrx"}.contains(r.kind)) return fail("Unknown kind of receiver");
    if (r.kind == QLatin1String("owrx")) {
        const QUrl u(r.url.trimmed());
        if (!u.isValid() || u.host().isEmpty() || !(u.scheme() == "http" || u.scheme() == "https")) return fail("Give the receiver's link (http://... or https://...)");
        r.url = u.toString();
    } else {
        const QList<RemoteRxProto::Link> links = RemoteRxProto::parseLinks(r.url);
        if (links.isEmpty() || !links.first().ok) return fail(links.isEmpty() ? QStringLiteral("Give the receiver's link") : links.first().error);
        r.url = RemoteRxProto::linksText(links);
        if (r.name.isEmpty()) r.name = links.first().host;
    }
    if (r.name.isEmpty()) r.name = QUrl(r.url).host();
    for (const RemoteRx::Receiver &x : receivers())
        if (x.url == r.url) return fail("That receiver is already in the list");
    auto st = store();
    r.id = QUuid::createUuid().toString(QUuid::Id128).left(12);
    QStringList order = st->value("Receivers/Order").toStringList();
    order << r.id;
    st->setValue("Receivers/Order", order);
    st->setValue("Receivers/" + r.id + "/Name", r.name);
    st->setValue("Receivers/" + r.id + "/Url", r.url);
    st->setValue("Receivers/" + r.id + "/Password", r.password);
    st->setValue("Receivers/" + r.id + "/Kind", r.kind);
    if (isAuto) st->setValue("Receivers/" + r.id + "/Auto", true);
    QStringList members = st->value("Vote/Members").toStringList();
    if (memberIds().size() < kMaxMembers) { members << r.id; st->setValue("Vote/Members", members); }
    st->sync();
    qCInfo(logVoter).noquote() << (isAuto ? "Receiver added automatically:" : "Receiver added:") << r.name << "(" + r.kind + ")";
    return true;
}

void VoteEngine::removeSaved(const QString &id)
{
    auto st = store();
    QStringList order = st->value("Receivers/Order").toStringList();
    order.removeAll(id);
    st->setValue("Receivers/Order", order);
    st->remove("Receivers/" + id);
    QStringList members = st->value("Vote/Members").toStringList();
    members.removeAll(id);
    st->setValue("Vote/Members", members);
    if (st->value(kHome).toString() == id) st->remove(kHome);
    if (st->value("Vote/Lock").toString() == id) st->remove("Vote/Lock");
    st->sync();
}

namespace {
// A receiver that answers but will not serve us now (full, a limit, a
// password, no outside programs) is shown with its reason and kept; one
// that does not answer at all is offline.
bool isRefusal(const QString &detail)
{
    static const char *words[] = { "busy", "in use", "limit", "password", "refus", "allow", "kick", "banned", "too many",
                                   "exclusive", "does not cover", "approved", "disabled", "wideband", "redirect", "human" };
    for (const char *w : words)
        if (detail.contains(QLatin1String(w), Qt::CaseInsensitive)) return true;
    return false;
}
}

// AUTOMATIC: while listening, receivers from the public lists are brought
// into the vote until `target` of them are being heard, and one it added
// that has gone offline is taken out again. A receiver that is full or
// refuses is shown with the reason and stays. Ones added by hand are never
// touched.
void VoteEngine::autoStep()
{
    if (!voter_ || !dir_) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool changed = false;
    int active = 0;
    for (int i = members_.size() - 1; i >= 0; --i) {
        Member &m = members_[i];
        const RemoteRx::State s = m.rx->state();
        if (s == RemoteRx::Listening) { m.notListeningSince = 0; ++active; continue; }
        if (!m.notListeningSince) m.notListeningSince = now;
        const QString why = m.rx->detail();
        RemoteRx::Receiver r;
        if (!readReceiver(m.id, r)) continue;
        if (isRefusal(why)) { dir_->noteRefusal(r.url, why); continue; }
        if (s == RemoteRx::Connecting && now - m.notListeningSince < 30000) { ++active; continue; }
        if (!m.isAuto || !store()->value("Vote/Auto", false).toBool() || now - m.notListeningSince < 120000) continue;
        qCInfo(logVoter).noquote() << QStringLiteral("Receiver dropped automatically: %1 is offline (%2)").arg(m.name, why.isEmpty() ? QStringLiteral("no answer") : why);
        autoDropped_.insert(r.url, now + 30 * 60000);
        removeSaved(m.id);
        changed = true;
    }
    auto st = store();
    if (st->value("Vote/Auto", false).toBool()) {
        const int target = st->value("Vote/AutoTarget", 4).toInt();
        const double hz = double(st->value("Tune/Hz", 7185000).toLongLong());
        int room = qMin(target - active, kMaxMembers - memberIds().size());
        st.reset();
        if (room > 0) {
            for (const DirectoryParse::Entry &e : dir_->candidates(hz, 40)) {
                if (room <= 0) break;
                RemoteRx::Receiver r;
                r.kind = e.kind;
                r.name = e.name.left(64).trimmed();
                r.url = e.urls.join(' ');
                if (autoDropped_.value(r.url) > now) continue;
                if (e.kind != QLatin1String("owrx")) r.url = RemoteRxProto::linksText(RemoteRxProto::parseLinks(r.url));
                if (autoDropped_.value(r.url) > now) continue;
                if (addSaved(r, true, nullptr)) { --room; changed = true; }
            }
        }
    }
    if (changed) { syncMembers(); emit configChanged(); }
}
