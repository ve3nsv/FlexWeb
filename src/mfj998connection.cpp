#include "mfj998connection.h"
#include "logcategories.h"

#include <QSerialPort>
#include <QTimer>

#include <cmath>

namespace {
// An auto-status value as the bytes on the wire: 0x3005 -> "30 05".
QString cfgHex(int v)
{
    return QStringLiteral("%1 %2").arg(v >> 8 & 0xFF, 2, 16, QLatin1Char('0'))
                                  .arg(v & 0xFF, 2, 16, QLatin1Char('0')).toUpper();
}
}

Mfj998Connection::Mfj998Connection(QObject *parent) : QObject(parent)
{
    clock_.start();
    reopenTimer_ = new QTimer(this);
    reopenTimer_->setSingleShot(true);
    reopenTimer_->setInterval(5000);
    connect(reopenTimer_, &QTimer::timeout, this, &Mfj998Connection::tryOpen);
    pollTimer_ = new QTimer(this);
    pollTimer_->setSingleShot(true);
    connect(pollTimer_, &QTimer::timeout, this, &Mfj998Connection::startPoll);
    periodicTimer_ = new QTimer(this);
    periodicTimer_->setInterval(60000);
    connect(periodicTimer_, &QTimer::timeout, this, &Mfj998Connection::startPoll);
    stepTimer_ = new QTimer(this);
    stepTimer_->setSingleShot(true);
    connect(stepTimer_, &QTimer::timeout, this, &Mfj998Connection::pollTimeout);
    overEndTimer_ = new QTimer(this);
    overEndTimer_->setSingleShot(true);
    overEndTimer_->setInterval(kOverHoldMs);
    connect(overEndTimer_, &QTimer::timeout, this, [this]() {
        if (tracker_.status().awake) return;
        endOver();
        publish();
    });
    tickTimer_ = new QTimer(this);
    tickTimer_->setInterval(1000);
    connect(tickTimer_, &QTimer::timeout, this, [this]() {
        if (tracker_.status().tuning) publish();
        else tickTimer_->stop();
    });
}

Mfj998Connection::~Mfj998Connection()
{
    close();
}

void Mfj998Connection::open(const QString &portName)
{
    close();
    telemetryTries_ = 0;
    portName_ = portName.trimmed();
    if (!portName_.isEmpty()) tryOpen();
}

void Mfj998Connection::close()
{
    reopenTimer_->stop();
    pollTimer_->stop();
    periodicTimer_->stop();
    stepTimer_->stop();
    overEndTimer_->stop();
    overOpen_ = false;
    lastOverStats_ = OverStats();
    pollState_ = PollState::Idle;
    pollQueue_.clear();
    if (port_) {
        port_->close();
        port_->deleteLater();
        port_ = nullptr;
    }
    decoder_.reset();
    tracker_.reset();
}

bool Mfj998Connection::isOpen() const
{
    return port_ && port_->isOpen();
}

void Mfj998Connection::tryOpen()
{
    if (port_) { port_->deleteLater(); port_ = nullptr; }
    port_ = new QSerialPort(this);
    port_->setPortName(portName_);
    port_->setBaudRate(4800);
    port_->setDataBits(QSerialPort::Data8);
    port_->setParity(QSerialPort::NoParity);
    port_->setStopBits(QSerialPort::OneStop);
    port_->setFlowControl(QSerialPort::NoFlowControl);
    if (!port_->open(QIODevice::ReadWrite)) {
        const QString why = port_->errorString();
        if (why != lastError_)
            qCWarning(logWebServer).noquote() << "MFJ-998: cannot open" << portName_ << "-" << why;
        lastError_ = why;
        emit portError(why);
        port_->deleteLater();
        port_ = nullptr;
        publish();
        reopenTimer_->start();
        return;
    }
    // Leave DTR/RTS as they are: the tuner does not use them.
    lastError_.clear();
    qCInfo(logWebServer).noquote() << "MFJ-998: listening on" << portName_ << "(4800 8N1)";
    connect(port_, &QSerialPort::readyRead, this, &Mfj998Connection::onReadyRead);
    connect(port_, &QSerialPort::errorOccurred, this, [this](QSerialPort::SerialPortError e) {
        if (e == QSerialPort::NoError || !port_) return;
        // A USB adapter unplugged (or upset by RF) reports a resource error.
        if (e == QSerialPort::ResourceError || e == QSerialPort::PermissionError
            || e == QSerialPort::DeviceNotFoundError) {
            lastError_ = port_->errorString();
            qCWarning(logWebServer).noquote() << "MFJ-998: port lost -" << lastError_ << "- reopening in 5 s";
            port_->close();
            pollTimer_->stop();
            periodicTimer_->stop();
            stepTimer_->stop();
            pollState_ = PollState::Idle;
            pollQueue_.clear();
            decoder_.reset();
            tracker_.reset();
            overEndTimer_->stop();
            overOpen_ = false;
            publish();
            reopenTimer_->start();
        }
    });
    publish();
    if (readsEnabled_) {
        schedulePoll(2000);
        periodicTimer_->start();
    }
}

void Mfj998Connection::onReadyRead()
{
    if (!port_) return;
    const QByteArray data = port_->readAll();
    const qint64 now = clock_.elapsed();
    lastRxMs_ = now;
    bool changed = false;
    for (const Mfj998::Event &e : decoder_.feed(data)) {
        const Mfj998::Status before = tracker_.status();
        tracker_.apply(e, now);
        changed = true;
        if (diag_ && e.kind == Mfj998::EventKind::Record) {
            // One line per raw record against the RF-KIT over the same window
            // (its readings since the previous record): mean power, mean of
            // sqrt (an average of voltage, squared), max and the last one.
            const AmpWindow &a = ampWin_;
            qCInfo(logWebServer).noquote() << QStringLiteral(
                "MFJ-998 diag: rec cfg=%1 t=%2 dt=%3 raw=%4 fwd=%5 ref=%6 flags=%7 awake=%8 | amp n=%9 mean=%10 vmean2=%11 max=%12 last=%13 lastAge=%14")
                .arg(cfgHex(telemetryTarget_).remove(' ')).arg(now)
                .arg(diagPrevRecMs_ < 0 ? -1 : now - diagPrevRecMs_)
                .arg(QString(e.bytes.toHex(' ').toUpper()))
                .arg(Mfj998::watts(e.fwd), 0, 'f', 1).arg(Mfj998::watts(e.ref), 0, 'f', 1)
                .arg(QString::number(e.flags, 16).rightJustified(2, QLatin1Char('0')).toUpper()).arg(tracker_.status().awake ? 1 : 0)
                .arg(a.n).arg(a.n ? a.sum / a.n : 0, 0, 'f', 1)
                .arg(a.n ? (a.sumSqrt / a.n) * (a.sumSqrt / a.n) : 0, 0, 'f', 1)
                .arg(a.max, 0, 'f', 0).arg(a.last, 0, 'f', 0)
                .arg(a.lastAtMs < 0 ? -1 : now - a.lastAtMs);
            diagPrevRecMs_ = now;
            const double keepLast = ampWin_.last; const qint64 keepAt = ampWin_.lastAtMs;
            ampWin_ = AmpWindow();
            ampWin_.last = keepLast; ampWin_.lastAtMs = keepAt;
        }
        // The key-down record (first after FA) carries the previous over's
        // measurement: it is not part of this over's peak or average.
        if (e.kind == Mfj998::EventKind::Record && tracker_.status().awake
            && !tracker_.status().keydownRecord) {
            tunerPowerW_ = std::max(0.0, Mfj998::watts(e.fwd));
            tunerPowerAtMs_ = now;
            if (tunerPowerW_ > 0.2) {
                ++over_.n;
                over_.sum += tunerPowerW_;
                over_.max = std::max(over_.max, tunerPowerW_);
                over_.refMax = std::max(over_.refMax, std::max(0.0, Mfj998::watts(e.ref)));
            }
        }
        {
            const Mfj998::Reading &lv = tracker_.status().live;
            if (lv.valid && !lv.noValue) heldLive_ = lv;
        }
        if (!before.awake && tracker_.status().awake) {
            overEndTimer_->stop();
            if (!overOpen_) {            // a new over, not the next word of this one
                over_ = OverStats(); over_.startMs = now;
                heldLive_ = Mfj998::Reading();
                overOpen_ = true;
            }
        }
        if (before.awake && !tracker_.status().awake && overOpen_) {
            overLastMs_ = now;
            overEndTimer_->start();      // endOver() unless RF is back within kOverHoldMs
        }
        const bool polling = pollState_ != PollState::Idle;
        if (polling) {
            using K = Mfj998::EventKind;
            if (e.kind == K::Record) {
                // 2026-12-15 12:38:37: a record came 9 ms after a frame with no
                // RF on the line. Only one that shows power is RF.
                const bool power = !(Mfj998::watts(e.fwd) <= 0.2 && e.ref == 0);
                // With auto-status on, our own wake brings a no-power record
                // every 200 ms: only a record with power is worth the log.
                // With RF the tuner sends a record every 100 ms: one line per
                // command, not 198 an hour (2026-12-16 log).
                if (power && !rfRecordLogged_) {
                    qCInfo(logWebServer).noquote() << "MFJ-998: record during a command"
                                                   << e.bytes.toHex(' ').toUpper() << "- RF";
                    rfRecordLogged_ = true;
                }
                if (power && !pollQueue_.isEmpty() && pollQueue_.first().hot) {
                    if (pollQueue_.first().fn != 0x30 && Mfj998::watts(e.fwd) > kHotMaxWatts) endPoll("over 20 W on the line");
                } else if (power) {
                    endPoll("RF on the line");
                }
            } else if (e.kind == K::Wake && pollState_ == PollState::WaitWake) {
                // The frame 5 ms after FA, as the probe did (W9MDB: "sleep 3ms").
                pollState_ = PollState::WaitReply;
                stepTimer_->stop();
                QTimer::singleShot(5, this, [this]() {
                    if (pollState_ != PollState::WaitReply || !port_ || pollQueue_.isEmpty()) return;
                    Op &op = pollQueue_.first();
                    op.sent = true;
            rfRecordLogged_ = false;
                    rfRecordLogged_ = false;
                    if (op.write)
                        qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "-" << op.frame.toHex(' ').toUpper();
                    port_->write(op.frame);
                    stepTimer_->start(op.write ? 600 : 400);
                });
            } else if (e.kind == K::Frame && pollState_ == PollState::WaitReply && !pollQueue_.isEmpty()
                       && e.bytes.size() == 8
                       && ((quint8(e.bytes[2]) == pollQueue_.first().fn && quint8(e.bytes[3]) == pollQueue_.first().sub)
                           || (quint8(e.bytes[2]) == 0x00 && quint8(e.bytes[3]) == 0x01)
                           || pollQueue_.first().write)) {
                stepTimer_->stop();
                const Op op = pollQueue_.takeFirst();
                const bool refused = quint8(e.bytes[2]) == 0x00 && quint8(e.bytes[3]) == 0x01;
                if (op.write) {
                    qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "reply"
                                                   << e.bytes.toHex(' ').toUpper() << Mfj998::frameName(e.bytes);
                    if (refused) {
                        // Error = not executed: drop its read-back.
                        int fallback = -1;
                        if (!pollQueue_.isEmpty() && pollQueue_.first().readback) fallback = pollQueue_.takeFirst().lFallback;
                        if (fallback >= 0) {
                            qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "refused - no L step command, set L instead";
                            lStepFallback(fallback, op.hot);
                        } else
                        commandResult(op.label, QStringLiteral("refused: ") + Mfj998::frameName(e.bytes), false);
                    } else if (pollQueue_.isEmpty() || !pollQueue_.first().readback) {
                        commandResult(op.label, QStringLiteral("done (reply %1)").arg(QString::fromLatin1(e.bytes.toHex(' ').toUpper())), true);
                    }
                } else if (refused) {
                    qCInfo(logWebServer).noquote() << "MFJ-998: read refused -" << Mfj998::frameName(e.bytes);
                    if (op.readback) commandResult(op.label, QStringLiteral("read-back refused: ") + Mfj998::frameName(e.bytes), false);
                } else if (op.readback) {
                    const int v = Mfj998::replyValue(e.bytes, op.query);
                    auto show = [&op](int x) {
                        return op.query == Mfj998::Query::Inductance ? QStringLiteral("%1 uH").arg(x / 100.0, 0, 'f', 2)
                             : op.query == Mfj998::Query::Capacitance ? QStringLiteral("%1 pF").arg(x)
                             : op.query == Mfj998::Query::AmpRelay ? QString(x ? "on" : "off")
                             : op.query == Mfj998::Query::Antenna ? QStringLiteral("ANT %1").arg(x)
                             : op.query == Mfj998::Query::AutoStatus ? QString::number(x, 16).rightJustified(4, QLatin1Char('0')).toUpper()
                             : QString::number(x, 16).toUpper();
                    };
                    const QString now = v < 0 ? QStringLiteral("?") : show(v);
                    const QString was = op.before < 0 ? QString() : show(op.before) + QStringLiteral(" -> ");
                    if (op.expect >= 0)
                        commandResult(op.label, (v == op.expect ? QStringLiteral("ok: ") : QStringLiteral("asked %1, reads ").arg(show(op.expect)))
                                                + was + now, v == op.expect);
                    else if (op.lFallback >= 0 && v >= 0 && v == op.before) {
                        qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "- L did not move, set L instead";
                        lStepFallback(op.lFallback, op.hot);
                    } else
                        commandResult(op.label, (v == op.before ? QStringLiteral("no change: ") : QStringLiteral("ok: ")) + was + now,
                                      v >= 0 && v != op.before);
                }
                // Power telemetry: the read cycle checks the auto-status
                // setting and sets 00 02 when it is anything else (the tuner
                // was found at 00 00; a power cycle may reset it).
                if (!op.write && !op.readback && !refused && op.query == Mfj998::Query::AutoStatus) {
                    const int want = telemetryTarget_;
                    const int v = Mfj998::replyValue(e.bytes, op.query);
                    bool queued = false;      // a write already waiting (two reads in one round)
                    for (const Op &q : pollQueue_) if (q.write && q.fn == 0x21 && q.sub == 0x16) queued = true;
                    if (v >= 0 && v != want && telemetryTries_ < 3 && !queued) {
                        ++telemetryTries_;
                        Op w;
                        w.frame = Mfj998::autoStatusCommand(quint8(want >> 8), quint8(want));
                        w.fn = 0x21; w.sub = 0x16; w.write = true;
                        w.label = QStringLiteral("power telemetry (auto-status %1, was %2)").arg(cfgHex(want), cfgHex(v));
                        Op r = readOp(Mfj998::Query::AutoStatus);
                        r.readback = true; r.label = w.label; r.expect = want; r.before = v;
                        pollQueue_.append(w);
                        pollQueue_.append(r);
                    }
                }
                if (refused && !op.write && !op.readback) {
                    endPoll("refused");
                } else {
                    pollState_ = PollState::WaitSleep;
                    stepTimer_->start(400);
                }
            } else if (e.kind == K::Sleep && pollState_ == PollState::WaitSleep) {
                pollState_ = PollState::Gap;          // let it settle before the next wake
                stepTimer_->start(300);
            } else if (e.kind == K::Frame || e.kind == K::BadFrame || e.kind == K::Stray) {
                endPoll("unexpected bytes");
            }
        } else if (e.kind == Mfj998::EventKind::Sleep && before.awake && readsEnabled_) {
            // An over, a tune or a front-panel key ended: L / C may have moved.
            // Read half a second after the tuner sleeps (it was 3 s, and a
            // front-panel L press showed 3.5 s late, 2026-12-17 09:56); the
            // read stops by itself if RF comes back.
            schedulePoll(500);
        }
        if (e.kind == Mfj998::EventKind::Frame && e.bytes.size() == 8 && quint8(e.bytes[2]) == 0x06)
            tuneAnswered_ = true;             // tune started / finished
        if (e.kind == Mfj998::EventKind::Frame) {
            const Mfj998::Status &st = tracker_.status();
            const bool lcFrame = polling && quint8(e.bytes[2]) != 0x00;
            const bool lcChanged = st.capPf != before.capPf || st.indUh != before.indUh
                                   || st.antennaSel != before.antennaSel;
            const QString name = Mfj998::frameName(e.bytes);
            if (!lcFrame || lcChanged)
                qCInfo(logWebServer).noquote() << "MFJ-998:" << e.bytes.toHex(' ').toUpper()
                                               << (name.isEmpty() ? QStringLiteral("(unknown frame)") : name);
        } else if (e.kind == Mfj998::EventKind::BadFrame || e.kind == Mfj998::EventKind::Stray) {
            qCDebug(logWebServer).noquote() << "MFJ-998: unexpected bytes" << e.bytes.toHex(' ').toUpper();
        }
    }
    if (tracker_.status().tuning && !tickTimer_->isActive()) tickTimer_->start();
    if (changed && pollState_ == PollState::Idle) publish();
}

void Mfj998Connection::setReadsEnabled(bool on)
{
    readsEnabled_ = on;
    if (!on) {
        pollTimer_->stop();
        periodicTimer_->stop();
    } else if (isOpen()) {
        schedulePoll(2000);
        periodicTimer_->start();
    }
}

void Mfj998Connection::schedulePoll(int ms)
{
    if (!readsEnabled_ || pollState_ != PollState::Idle) return;
    if (!pollTimer_->isActive() || pollTimer_->remainingTime() > ms) pollTimer_->start(ms);
}

void Mfj998Connection::startPoll()
{
    if (!readsEnabled_ || !isOpen() || pollState_ != PollState::Idle) return;
    const Mfj998::Status &st = tracker_.status();
    const qint64 quiet = clock_.elapsed() - lastRxMs_;
    if (st.awake || st.tuning || transmitting_ || quiet < 400) {
        schedulePoll(1000);                           // try again when it is quiet
        return;
    }
    pollQueue_ = { readOp(Mfj998::Query::Capacitance), readOp(Mfj998::Query::Inductance),
                   readOp(Mfj998::Query::Antenna), readOp(Mfj998::Query::AmpRelay),
                   readOp(Mfj998::Query::AutoStatus) };
    tracker_.setPolling(true);
    pollStep();
}

Mfj998Connection::Op Mfj998Connection::readOp(Mfj998::Query q)
{
    Op op;
    op.frame = Mfj998::queryCommand(q);
    op.fn = quint8(op.frame[2]);
    op.sub = quint8(op.frame[3]);
    op.query = q;
    return op;
}

bool Mfj998Connection::powerNow(double *w) const
{
    const qint64 now = clock_.elapsed();
    // The higher of the fresh readings: the tuner's looks like a short average
    // (SSB read under 10 % of the amp's peaks, 2026-12-15), the amp's is close
    // to the peak, and the relays see the peaks.
    bool any = false;
    *w = 0;
    if (tunerPowerAtMs_ >= 0 && now - tunerPowerAtMs_ <= kHotPowerFreshMs) { *w = std::max(*w, tunerPowerW_); any = true; }
    if (linePowerAtMs_ >= 0 && now - linePowerAtMs_ <= kHotPowerFreshMs) { *w = std::max(*w, linePowerW_); any = true; }
    return any;
}

void Mfj998Connection::endOver()
{
    // One line per over: the tuner's readings (key-down record left out)
    // against the amp's.
    if (overOpen_ && over_.n > 0)
        qCInfo(logWebServer).noquote() << QStringLiteral("MFJ-998: over %1 s - tuner %2 readings, avg %3 W, max %4 W, max ref %5 W | amp max %6")
            .arg((overLastMs_ - over_.startMs) / 1000.0, 0, 'f', 1).arg(over_.n)
            .arg(over_.sum / over_.n, 0, 'f', 1).arg(over_.max, 0, 'f', 1).arg(over_.refMax, 0, 'f', 1)
            .arg(over_.ampMax >= 0 ? QStringLiteral("%1 W").arg(over_.ampMax, 0, 'f', 0) : QStringLiteral("-"));
    if (overOpen_ && over_.n > 0) lastOverStats_ = over_;
    over_ = OverStats();
    overOpen_ = false;
}

void Mfj998Connection::setLinePower(double watts, double refWatts)
{
    linePowerW_ = watts;
    linePowerAtMs_ = clock_.elapsed();
    if (diag_) {
        ampWin_.n++;
        ampWin_.sum += std::max(0.0, watts);
        ampWin_.sumSqrt += std::sqrt(std::max(0.0, watts));
        ampWin_.max = std::max(ampWin_.max, watts);
        ampWin_.last = watts;
        ampWin_.lastAtMs = linePowerAtMs_;
        if (watts >= 1 || tracker_.status().awake || overOpen_)
            qCInfo(logWebServer).noquote() << QStringLiteral("MFJ-998 diag: amp t=%1 fwd=%2 ref=%3")
                .arg(linePowerAtMs_).arg(watts, 0, 'f', 0).arg(refWatts, 0, 'f', 0);
    }
    if (tracker_.status().awake || overOpen_) over_.ampMax = std::max(over_.ampMax, watts);
    if (pollState_ != PollState::Idle && !pollQueue_.isEmpty() && pollQueue_.first().hot
        && pollQueue_.first().fn != 0x30 && watts > kHotMaxWatts)
        endPoll("over 20 W on the line");
}

bool Mfj998Connection::requestControl(Mfj998::Control c, int value, QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    // On the air only the matching network may be trimmed, and only at low
    // power: the relays switch under RF (manual, Manual Tuning: "less than 20
    // watts"). Store moves no relay and is the manual's own on-air step (it
    // refuses a setting over SWR 3.0, so it needs RF; W9MDB stores right after
    // a tune): any power. Antenna, amp relay and mode stay receive-only.
    const bool lc = c == Mfj998::Control::SetL || c == Mfj998::Control::SetC
                 || c == Mfj998::Control::CUp || c == Mfj998::Control::CDown
                 || c == Mfj998::Control::LUp || c == Mfj998::Control::LDown;
    const bool store = c == Mfj998::Control::StoreMemory;
    const bool hot = transmitting_ || st.awake;
    if (hot && store) {
        // no power limit
    } else if (hot) {
        if (!lc) return refuse(transmitting_ ? "transmitting" : "rf");
        double w = 0;
        if (!powerNow(&w)) return refuse("powerunknown");
        if (w > kHotMaxWatts) return refuse("power");
    }
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    QVector<Op> ops = controlOps(c, value, hot);
    if (ops.isEmpty()) return refuse("range");
    commandResult(ops.first().label, QStringLiteral("sending"), true);
    enqueue(ops);
    return true;
}

// The write and its read-back for one control; empty when out of range.
QVector<Mfj998Connection::Op> Mfj998Connection::controlOps(Mfj998::Control c, int value, bool hot) const
{
    const Mfj998::Status &st = tracker_.status();
    Op w;
    w.frame = Mfj998::controlCommand(c, value);
    if (w.frame.isEmpty()) return {};
    w.fn = quint8(w.frame[2]);
    w.sub = quint8(w.frame[3]);
    w.write = true;
    w.hot = hot;
    switch (c) {
    case Mfj998::Control::SetC:       w.label = QStringLiteral("set C %1 pF").arg(value); break;
    case Mfj998::Control::SetL:       w.label = QStringLiteral("set L %1 uH (%2 steps)")
                                                 .arg(Mfj998::lHundredths(Mfj998::lSteps(value)) / 100.0, 0, 'f', 2)
                                                 .arg(Mfj998::lSteps(value)); break;
    case Mfj998::Control::CUp:        w.label = QStringLiteral("C up"); break;
    case Mfj998::Control::CDown:      w.label = QStringLiteral("C down"); break;
    case Mfj998::Control::LUp:        w.label = QStringLiteral("L up"); break;
    case Mfj998::Control::LDown:      w.label = QStringLiteral("L down"); break;
    case Mfj998::Control::Antenna:    w.label = QStringLiteral("antenna %1").arg(value); break;
    case Mfj998::Control::AmpRelay:   w.label = QStringLiteral("amp relay %1").arg(value ? "on" : "off"); break;
    case Mfj998::Control::TuningMode: w.label = QStringLiteral("tuning mode %1").arg(value ? "semi-auto" : "auto"); break;
    case Mfj998::Control::StoreMemory: w.label = QStringLiteral("store memory"); break;
    }
    QVector<Op> ops { w };
    Mfj998::Query q;
    if (Mfj998::readbackFor(c, &q)) {
        Op r = readOp(q);
        r.readback = true;
        r.hot = hot;
        r.label = w.label;
        const bool step = c == Mfj998::Control::CUp || c == Mfj998::Control::CDown
                       || c == Mfj998::Control::LUp || c == Mfj998::Control::LDown;
        r.expect = step ? -1 : c == Mfj998::Control::SetL ? Mfj998::lHundredths(Mfj998::lSteps(value)) : value;
        r.before = q == Mfj998::Query::Capacitance ? st.capPf
                 : q == Mfj998::Query::Inductance ? (st.indUh < 0 ? -1 : int(std::lround(st.indUh * 100)))
                 : q == Mfj998::Query::Antenna ? (st.antennaSel ? st.antennaSel : -1)
                 : q == Mfj998::Query::AmpRelay ? st.ampRelay : st.tuningMode;
        // L step: one 0.095 uH coil step from the last read, set with set L
        // if the tuner has no L step command (refused, or L stays put).
        if ((c == Mfj998::Control::LUp || c == Mfj998::Control::LDown) && st.indUh >= 0) {
            const int steps = Mfj998::lSteps(int(std::lround(st.indUh * 100)))
                              + (c == Mfj998::Control::LUp ? 1 : -1);
            if (steps >= 0 && steps <= Mfj998::kLStepMax) r.lFallback = Mfj998::lHundredths(steps);
        }
        ops.append(r);
    }
    return ops;
}

// An L step the tuner did not make: set L to the next coil step instead,
// next in the queue (the reply handler carries on with it).
void Mfj998Connection::lStepFallback(int hundredths, bool hot)
{
    QVector<Op> ops = controlOps(Mfj998::Control::SetL, hundredths, hot);
    for (int i = 0; i < ops.size(); ++i) pollQueue_.insert(i, ops[i]);
}

void Mfj998Connection::enqueue(const QVector<Op> &ops)
{
    if (pollState_ == PollState::Idle) {
        pollTimer_->stop();
        pollQueue_ = ops;
        tracker_.setPolling(true);
        pollStep();
    } else {
        // Next, ahead of the reads - but behind the read already on the line
        // (its reply is matched against the head of the queue).
        const bool inFlight = pollState_ == PollState::WaitWake || pollState_ == PollState::WaitReply;
        const int at = inFlight && !pollQueue_.isEmpty() ? 1 : 0;
        for (int i = 0; i < ops.size(); ++i) pollQueue_.insert(at + i, ops[i]);
    }
}

// BYPASS / RESTORE: the tuner's own bypass, toggled with the same frame its
// TUNE button reports (06 01, the tune request) sent with no RF on the line.
// A tap of TUNE without RF toggles bypass and keeps the match: in bypass it
// reads L 0 / C 0 and the record's network bit clears, back in it reads the
// match again (2026-12-17 09:29-09:30). Set L / set C are acknowledged by the
// 998 and not carried out (09:16-09:22), so they are not used here. A toggle:
// refused when the tuner is already where it was asked to go.
bool Mfj998Connection::requestBypass(bool on, QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (transmitting_) return refuse("transmitting");
    if (st.awake) return refuse("rf");
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    if (st.indUh < 0 || st.capPf < 0) return refuse("lcunknown");
    const bool bypassNow = st.capPf == 0 && std::lround(st.indUh * 100) == 0;
    if (bypassNow == on) return refuse(on ? "already" : "notbypassed");
    const QString what = on ? QStringLiteral("bypass (TUNE tap, no RF)") : QStringLiteral("restore (TUNE tap, no RF)");
    Op w;
    w.frame = Mfj998::tuneCommand();
    w.fn = quint8(w.frame[2]);
    w.sub = quint8(w.frame[3]);
    w.write = true;
    w.label = what;
    Op r = readOp(Mfj998::Query::Capacitance);
    r.readback = true;
    r.label = what;
    r.expect = on ? 0 : -1;                 // restore: any change from 0 is the match back
    r.before = st.capPf;
    Op l = readOp(Mfj998::Query::Inductance);
    qCInfo(logWebServer).noquote() << "MFJ-998:" << what << "requested - now L"
                                   << st.indUh << "uH, C" << st.capPf << "pF";
    commandResult(what, QStringLiteral("sending"), true);
    enqueue({ w, r, l });
    return true;
}

void Mfj998Connection::commandResult(const QString &label, const QString &result, bool ok)
{
    lastCommand_ = QJsonObject();
    lastCommand_["what"] = label;
    lastCommand_["result"] = result;
    lastCommand_["ok"] = ok;
    lastCommand_["atMs"] = double(clock_.elapsed());
    if (result != QLatin1String("sending"))
        qCInfo(logWebServer).noquote() << "MFJ-998:" << label << "-" << result;
    publish();
}

void Mfj998Connection::pollStep()
{
    const bool awake = tracker_.status().awake;
    // Keyed: the background reads are dropped, an on-air L / C / store goes on.
    if (transmitting_ || awake)
        while (!pollQueue_.isEmpty() && !pollQueue_.first().hot && !pollQueue_.first().write
               && !pollQueue_.first().readback)
            pollQueue_.removeFirst();
    if (pollQueue_.isEmpty()) { endPoll(nullptr); return; }
    if (pollQueue_.first().hot) {
        double w = 0;
        if (pollQueue_.first().fn != 0x30 && powerNow(&w) && w > kHotMaxWatts) { endPoll("over 20 W on the line"); return; }
        if (awake) {
            // The tuner is awake with RF: no wake byte, the frame at once
            // (as the tune request is sent during an over).
            Op &op = pollQueue_.first();
            pollState_ = PollState::WaitReply;
            op.sent = true;
            qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << (op.write ? "(on the air) -" : "read-back (on the air) -")
                                           << op.frame.toHex(' ').toUpper();
            port_->write(op.frame);
            stepTimer_->start(op.write ? 600 : 400);
            return;
        }
    } else if (transmitting_ || awake) {
        endPoll("transmitting / RF on the line");
        return;
    }
    decoder_.reset();
    pollState_ = PollState::WaitWake;
    port_->write(QByteArray(1, '\0'));
    stepTimer_->start(200);
}

void Mfj998Connection::pollTimeout()
{
    switch (pollState_) {
    case PollState::WaitWake:
        endPoll("no FA after the wake byte");
        break;
    case PollState::WaitReply:
        if (!pollQueue_.isEmpty() && pollQueue_.first().write && pollQueue_.first().hot
            && !pollQueue_.first().resent && tracker_.status().awake && port_) {
            // On the air about one command in ten got no reply and was not
            // carried out (2026-12-16 20:43:46 C up, 22:05:46 C down, 22:06:26
            // set L: the user's next press worked): send it once more.
            Op &op = pollQueue_.first();
            op.resent = true;
            qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "- no reply, sent again" << op.frame.toHex(' ').toUpper();
            port_->write(op.frame);
            stepTimer_->start(600);
            break;
        }
        if (!pollQueue_.isEmpty() && pollQueue_.first().write) {
            // A write may not answer: its read-back says what it did.
            const Op op = pollQueue_.takeFirst();
            qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "- no reply";
            if (pollQueue_.isEmpty() || !pollQueue_.first().readback)
                commandResult(op.label, QStringLiteral("sent, no reply"), true);
            pollState_ = PollState::WaitSleep;
            stepTimer_->start(400);
            break;
        }
        endPoll("no reply");
        break;
    case PollState::WaitSleep:                       // no FB seen: carry on after a gap
    case PollState::Gap:       pollStep(); break;
    case PollState::Idle: break;
    }
}

void Mfj998Connection::endPoll(const char *why)
{
    if (why)
        for (const Op &op : pollQueue_)
            if (op.write || op.readback) {
                commandResult(op.label, QStringLiteral("stopped: %1%2").arg(QString::fromLatin1(why),
                              !op.write ? QStringLiteral(" (sent, not read back)")
                              : op.sent ? QStringLiteral(" (sent, no answer - read it again to see)")
                                        : QStringLiteral(" (not sent)")), false);
                break;
            }
    stepTimer_->stop();
    pollState_ = PollState::Idle;
    pollQueue_.clear();
    tracker_.setPolling(false);
    if (why) {
        if (++pollFailures_ == 1 || pollFailures_ % 10 == 0)
            qCInfo(logWebServer).noquote() << "MFJ-998: L/C read stopped -" << why
                                           << QStringLiteral("(%1 in a row)").arg(pollFailures_);
    } else {
        pollFailures_ = 0;
    }
    publish();
}

bool Mfj998Connection::requestTune(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!tuneAllowed_) return refuse("disabled");
    if (!isOpen()) return refuse("offline");
    if (!tracker_.status().awake) return refuse("norf");        // the tuner tunes only with RF
    if (tracker_.status().tuning) return refuse("tuning");
    if (pollState_ != PollState::Idle) return refuse("busy");
    const qint64 now = clock_.elapsed();
    if (lastTuneRequestMs_ && now - lastTuneRequestMs_ < 3000) return refuse("busy");
    lastTuneRequestMs_ = now;
    const QByteArray cmd = Mfj998::tuneCommand();
    qCInfo(logWebServer).noquote() << "MFJ-998: tune request" << cmd.toHex(' ').toUpper();
    port_->write(cmd);
    // 2026-12-17 09:21:50 and 09:27:44: the first request of a carrier got
    // no answer, the user's second (6-9 s later) started the tune at once.
    // No "tune started" within 0.8 s with RF still on: send it once more.
    tuneAnswered_ = false;
    QTimer::singleShot(800, this, [this, cmd]() {
        const Mfj998::Status &s = tracker_.status();
        if (tuneAnswered_ || s.tuning || !s.awake || !isOpen() || pollState_ != PollState::Idle) return;
        qCInfo(logWebServer).noquote() << "MFJ-998: tune request not answered in 0.8 s - sent again";
        tuneAnswered_ = false;
        port_->write(cmd);
    });
    return true;
}

bool Mfj998Connection::requestTelemetry(int config, QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!telemetryTested(config)) return refuse("untested");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (transmitting_ || st.awake) return refuse(transmitting_ ? "transmitting" : "rf");
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    telemetryTarget_ = config;
    telemetryTries_ = 0;
    const QString label = QStringLiteral("power telemetry %1").arg(cfgHex(config));
    qCInfo(logWebServer).noquote() << "MFJ-998:" << label << QStringLiteral("requested (%1 ms between readings)").arg((config & 0xFF) * 100);
    if (st.autoStatus == config) {
        commandResult(label, QStringLiteral("no change: already set"), true);
        publish();
        return true;
    }
    // A read of 11 16: the read cycle writes the target and reads it back.
    commandResult(label, QStringLiteral("sending"), true);
    const QVector<Op> ops { readOp(Mfj998::Query::AutoStatus) };
    if (pollState_ == PollState::Idle) {
        pollTimer_->stop();
        pollQueue_ = ops;
        tracker_.setPolling(true);
        pollStep();
    } else {
        const bool inFlight = pollState_ == PollState::WaitWake || pollState_ == PollState::WaitReply;
        pollQueue_.insert(inFlight && !pollQueue_.isEmpty() ? 1 : 0, ops.first());
    }
    return true;
}

void Mfj998Connection::setDiagnostic(bool on)
{
    if (diag_ == on) return;
    diag_ = on;
    ampWin_ = AmpWindow();
    diagPrevRecMs_ = -1;
    qCInfo(logWebServer).noquote() << "MFJ-998 diag:" << (on ? "on" : "off")
        << QStringLiteral("(auto-status %1)").arg(cfgHex(telemetryTarget_));
    publish();
}

QJsonObject Mfj998Connection::snapshot() const
{
    Mfj998::Status st = tracker_.status();
    const bool held = overOpen_ && !st.awake;    // a pause inside an over
    // Between FA and the first record, after the zeros record and in a
    // pause: the over's last reading, so SWR does not blink to "-".
    if (overOpen_ && !st.live.valid && heldLive_.valid) st.live = heldLive_;
    QJsonObject o = Mfj998::toJson(st, clock_.elapsed());
    if (held) o["rfHeld"] = true;
    // The over's MFJ readings with power (key-down record left out): the
    // page's sampled peak and average. "over" while it is open, then
    // "overDone" for the last one.
    auto overJson = [](const OverStats &v) {
        QJsonObject j;
        j["n"] = v.n;
        j["max"] = v.max;
        j["avg"] = v.n ? v.sum / v.n : 0.0;
        j["refMax"] = v.refMax;
        return j;
    };
    if (overOpen_ && over_.n > 0) o["over"] = overJson(over_);
    if (lastOverStats_.n > 0) o["overDone"] = overJson(lastOverStats_);
    o["telemetryTarget"] = QString::number(telemetryTarget_, 16).rightJustified(4, QLatin1Char('0'));
    if (diag_) o["diag"] = true;
    o["connected"] = isOpen();
    o["port"] = portName_;
    o["tuneAllowed"] = tuneAllowed_;
    o["readsEnabled"] = readsEnabled_;
    o["controlAllowed"] = controlAllowed_;
    if (!lastCommand_.isEmpty()) {
        QJsonObject c = lastCommand_;
        c["agoMs"] = double(clock_.elapsed()) - c["atMs"].toDouble();
        c.remove("atMs");
        o["lastCommand"] = c;
    }
    if (!isOpen() && !lastError_.isEmpty()) o["error"] = lastError_;
    return o;
}

void Mfj998Connection::publish()
{
    emit statusChanged(snapshot());
}
