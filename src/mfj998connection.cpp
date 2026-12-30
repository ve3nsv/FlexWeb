#include "mfj998connection.h"
#include "logcategories.h"

#include <QRegularExpression>
#include <QSerialPort>
#include <QSettings>
#include <QJsonArray>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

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
    connect(periodicTimer_, &QTimer::timeout, this, [this]() {
        // A lost write stays locked until the tuner was read whole.
        invalidate(lockReason_.isEmpty() && quietOnAir_ ? kRoutineFields : kAllFields, "fallback", 0, false);
    });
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
    loadSaved();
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
    // "COM12@57600" pins the rate; a bare name finds it, starting with the
    // rate that answered last time.
    baudPinned_ = 0;
    const int at = portName_.lastIndexOf(QLatin1Char('@'));
    if (at > 0) {
        bool ok = false;
        const int b = portName_.mid(at + 1).trimmed().toInt(&ok);
        if (ok && std::find(std::begin(Mfj998::kBauds), std::end(Mfj998::kBauds), b)
                                                != std::end(Mfj998::kBauds))
            baudPinned_ = b;
        else
            qCWarning(logWebServer).noquote() << "MFJ-998:" << portName_.mid(at + 1)
                                              << "is not a rate the tuner offers (4800, 9600, 19200, 38400, 57600) - using 4800";
        portName_ = portName_.left(at).trimmed();
    }
    // 4800 unless pinned: on the bench tuner 19200 / 38400 corrupted bytes,
    // 57600 dropped into reconnects and 9600 looked clean for three minutes
    // only (2026-12-20). No search: a rate that half works is worse than
    // NO ANSWER.
    baud_ = baudPinned_ ? baudPinned_ : 4800;
    baudLocked_ = false;
    baudTried_ = 0;
    // "flexusb": the tuner on a USB-serial cable in the FlexRadio's own rear
    // USB port, reached through the radio (usb_cable passthrough). No port
    // here: the link comes up when webServer says the cable is ready
    // (setRadioLink). 4800 only - the cable is set to that.
    radioLink_ = isRadioPort(portName_);
    radioUp_ = false;
    if (radioLink_) { baud_ = 4800; baudPinned_ = 4800; publish(); return; }
    if (!portName_.isEmpty()) tryOpen();
}

// Every byte to the tuner goes through here.
void Mfj998Connection::tx(const QByteArray &bytes)
{
    if (radioLink_) { if (radioUp_) emit radioWrite(radioCable_, bytes); }
    else if (port_) port_->write(bytes);
}

// The cable in the radio is ready (passthrough 4800 8N1) and the radio is
// connected, or no longer.
void Mfj998Connection::setRadioLink(const QString &serial, bool up)
{
    if (!radioLink_) return;
    if (up == radioUp_ && (!up || serial == radioCable_)) return;
    if (radioUp_) {
        qCInfo(logWebServer).noquote() << "MFJ-998: the link through the radio is down";
        radioUp_ = false;
        linkLost(QStringLiteral("radio link down"));
    }
    radioCable_ = serial;
    if (!up) { publish(); return; }
    radioUp_ = true;
    lastError_.clear();
    baudLocked_ = false;
    qCInfo(logWebServer).noquote() << "MFJ-998: listening through the radio's USB port (4800 8N1)";
    publish();
    if (readsEnabled_) {
        invalidate(kAllFields, "connect", 2000, false);
        periodicTimer_->start();
    }
}

void Mfj998Connection::radioData(const QString &serial, const QByteArray &bytes)
{
    if (radioLink_ && radioUp_ && serial == radioCable_) feed(bytes);
}

// The link is gone (the port lost, the radio released): everything in
// flight is dropped and nothing read stays believed.
void Mfj998Connection::linkLost(const QString &why)
{
    pollTimer_->stop();
    periodicTimer_->stop();
    stepTimer_->stop();
    pollState_ = PollState::Idle;
    pollQueue_.clear();
    pendingFields_ = staleFields_ = 0;
    refreshFlags_ = -1;
    urgentDueMs_ = trailDueMs_ = -1;
    bgRetries_ = 0; burstRf_ = false;
    ++session_;
    decoder_.reset();
    ++rfEpoch_; tracker_.reset();
    overEndTimer_->stop();
    overOpen_ = false;
    pending_ = OverStats(); pendingLastMs_ = -1;
    invalidateNative(why);
    noAnswer_ = false; silentRounds_ = 0; lastAnswerMs_ = -1;
    baudLocked_ = false; baudTried_ = 0;
    periodicTimer_->setInterval(60000);
    publish();
}

void Mfj998Connection::close()
{
    reopenTimer_->stop();
    pollTimer_->stop();
    periodicTimer_->stop();
    stepTimer_->stop();
    overEndTimer_->stop();
    tunePending_ = false;
    zeroRecordMs_ = poweredRecordMs_ = -1;
    lastFlags_ = -1;
    invalidRecordMs_ = lastAnyRxMs_ = -1;
    overRatedMs_ = -1;
    tunerBand_ = tunerKhz_ = -1;
    highPowerMs_ = -1; highPowerW_ = 0; overpowerBypass_ = false;
    peaks_.clear();
    overOpen_ = false;
    lastOverStats_ = OverStats();
    pending_ = OverStats(); pendingLastMs_ = -1;
    invalidateNative(QStringLiteral("port closed"));
    pollState_ = PollState::Idle;
    pollQueue_.clear();
    pendingFields_ = staleFields_ = 0;
    refreshFlags_ = -1;
    urgentDueMs_ = trailDueMs_ = -1;
    bgRetries_ = 0; burstRf_ = false;
    ++session_;
    if (port_) {
        port_->close();
        port_->deleteLater();
        port_ = nullptr;
    }
    radioUp_ = false;
    decoder_.reset();
    ++rfEpoch_; tracker_.reset();
    noAnswer_ = false; silentRounds_ = 0; lastAnswerMs_ = -1;
    baudLocked_ = false; baudTried_ = 0;
    periodicTimer_->setInterval(60000);
}

bool Mfj998Connection::isOpen() const
{
    return radioLink_ ? radioUp_ : (port_ && port_->isOpen());
}

void Mfj998Connection::tryOpen()
{
    if (port_) { port_->deleteLater(); port_ = nullptr; }
    port_ = new QSerialPort(this);
    port_->setPortName(portName_);
    port_->setBaudRate(baud_);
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
    qCInfo(logWebServer).noquote() << "MFJ-998: listening on" << portName_
                                   << QStringLiteral("(%1 8N1%2)").arg(baud_).arg(baudPinned_ ? ", pinned" : "");
    connect(port_, &QSerialPort::readyRead, this, &Mfj998Connection::onReadyRead);
    connect(port_, &QSerialPort::errorOccurred, this, [this](QSerialPort::SerialPortError e) {
        if (e == QSerialPort::NoError || !port_) return;
        // A USB adapter unplugged (or upset by RF) reports a resource error.
        if (e == QSerialPort::ResourceError || e == QSerialPort::PermissionError
            || e == QSerialPort::DeviceNotFoundError) {
            lastError_ = port_->errorString();
            qCWarning(logWebServer).noquote() << "MFJ-998: port lost -" << lastError_ << "- reopening in 5 s";
            port_->close();
            linkLost(QStringLiteral("port lost"));
            reopenTimer_->start();
        }
    });
    publish();
    if (readsEnabled_) {
        invalidate(kAllFields, "connect", 2000, false);
        periodicTimer_->start();
    }
}

void Mfj998Connection::onReadyRead()
{
    if (port_) feed(port_->readAll());
}

void Mfj998Connection::feed(const QByteArray &data)
{
    const qint64 now = clock_.elapsed();
    if (!data.isEmpty()) lastByteMs_ = now;
    bool changed = false;
    for (const Mfj998::Event &e : decoder_.feed(data)) {
        // A no-power report does not make the line busy: with power reports
        // on the tuner sends one every ~230 ms for ~2 s after each wake, and
        // frames sent between them were answered (2026-12-20 log). Waiting
        // for them to stop held a front-panel L press back ~2 s.
        lastAnyRxMs_ = now;
        if (!(e.kind == Mfj998::EventKind::Record && Mfj998::watts(e.fwd) >= 0 && Mfj998::watts(e.fwd) <= 0.2
              && e.ref == 0)) lastRxMs_ = now;
        if (e.kind == Mfj998::EventKind::Wake) lastWakeMs_ = now;
        const Mfj998::Status before = tracker_.status();
        tracker_.apply(e, now);
        changed = true;
        if (diag_ && e.kind == Mfj998::EventKind::Record) {
            // One line per raw record.
            qCInfo(logWebServer).noquote() << QStringLiteral(
                "MFJ-998 diag: rec cfg=%1 t=%2 dt=%3 raw=%4 fwd=%5 ref=%6 flags=%7 awake=%8")
                .arg(cfgHex(telemetryTarget_).remove(' ')).arg(now)
                .arg(diagPrevRecMs_ < 0 ? -1 : now - diagPrevRecMs_)
                .arg(QString(e.bytes.toHex(' ').toUpper()))
                .arg(Mfj998::watts(e.fwd), 0, 'f', 1).arg(Mfj998::watts(e.ref), 0, 'f', 1)
                .arg(QString::number(e.flags, 16).rightJustified(2, QLatin1Char('0')).toUpper()).arg(tracker_.status().awake ? 1 : 0);
            diagPrevRecMs_ = now;
        }
        const bool rfStarted = !before.rfConfirmed && tracker_.status().rfConfirmed;
        const bool polling = pollState_ != PollState::Idle;
        if (e.kind == Mfj998::EventKind::Sleep) { ++rfEpoch_; carrier_.clear(); }
        if (rfStarted) {
            ++rfEpoch_;
            pollTimer_->stop();
            overEndTimer_->stop();
            if (!overOpen_) {            // a new over, not the next word of this one
                over_ = OverStats(); over_.startMs = now;
                heldLive_ = Mfj998::Reading();
                overOpen_ = true;
            }
            flushPending(now, true);     // the samples that came before confirmation
            // RESTORE stays armed across a carrier (handoff rule 2, 0.7.5):
            // check SWR bypassed, unkey, restore. An AUTO tune (5 W or more),
            // the network engaging by itself or an antenna change clear it.
        }
        // Meter data: every powered record, the key-down record and those
        // before RF is confirmed included (2026-12-20 FinalRF SSB windows: 74
        // of 116 wake intervals at 4800 had a single powered report; the first
        // record after FA matched the next one as often as the previous
        // interval's, so it is not dropped as stale). Idle wake samples read
        // 0.1-0.2 W in every capture: under the 0.2 W floor. Confirmation (a
        // second powered record) still decides RF, TUNE and the on-air reads.
        if (e.kind == Mfj998::EventKind::Record && tracker_.status().awake
            && Mfj998::watts(e.fwd) >= 0 && Mfj998::watts(e.ref) >= 0) {
            const double fw = std::max(0.0, Mfj998::watts(e.fwd));
            // The 20 W gate: the key-down record too (a higher reading only
            // refuses more).
            tunerPowerW_ = fw;
            tunerPowerAtMs_ = now;
            if (tracker_.status().keydownRecord) {
                // The key-down record can carry the last over's reading: not
                // part of this carrier.
            } else if (fw > 0.2) {
                carrier_.append(qMakePair(now, fw));
                while (carrier_.size() > 1 && now - carrier_.first().first > kSteadyMs + 400) carrier_.removeFirst();
            } else {
                carrier_.clear();                       // a pause: not one carrier
            }
            if (fw > 0.2) {
                if (!overOpen_ && pending_.n > 0 && now - pendingLastMs_ > kOverHoldMs)
                    flushPending(now, false);
                OverStats &dst = overOpen_ ? over_ : pending_;
                if (!overOpen_ && pending_.n == 0) {
                    pending_.startMs = now;
                    pendingHostWake_ = polling;
                }
                ++dst.n;
                dst.sum += fw;
                dst.max = std::max(dst.max, fw);
                dst.refMax = std::max(dst.refMax, std::max(0.0, Mfj998::watts(e.ref)));
                if (!overOpen_) pendingLastMs_ = now;
            }
        }
        {
            const Mfj998::Reading &lv = tracker_.status().live;
            if (lv.valid && !lv.noValue) heldLive_ = lv;
        }
        noteTunerFrequency(tracker_.status().freqKhz);
        if (e.kind == Mfj998::EventKind::Record) {
            const int prevFlags = lastFlags_;
            lastFlags_ = e.flags;
            const double fw = Mfj998::watts(e.fwd), rw = Mfj998::watts(e.ref);
            // Overpower bypass (station logs 2026-12-21): no status bit says
            // so - the network bit drops within ~3 s of a 1500 W+ reading
            // (every carrier that reached A6 00, 1600 W top of scale).
            if (fw >= kOverpowerWatts) { highPowerMs_ = now; highPowerW_ = std::max(highPowerW_, fw); }
            else if (highPowerMs_ >= 0 && now - highPowerMs_ > kOverpowerBypassMs) highPowerW_ = 0;
            if (prevFlags >= 0 && (prevFlags & 0x10) && fw >= 0 && !(e.flags & 0x10)
                && highPowerMs_ >= 0 && now - highPowerMs_ <= kOverpowerBypassMs) {
                overpowerW_ = highPowerW_;
                overpowerBypass_ = true;
                qCInfo(logWebServer).noquote() << "MFJ-998: overpower bypass - the tuner bypassed itself after"
                    << QString::number(overpowerW_, 'f', 0) << "W (manual: bypass over 1500 W); the next key-up will see a high SWR"
                    << "and AUTO retunes at exciter power";
            } else if (fw >= 0 && (e.flags & 0x10)) {
                overpowerBypass_ = false;
            }
            if (fw < 0 || rw < 0) {
                // Bad BCD: power unknown, never 0 W (handoff rule 9). Controls
                // stay refused for a while and the line counts as busy.
                if (invalidRecordMs_ < 0 || now - invalidRecordMs_ > 10000)
                    qCInfo(logWebServer).noquote() << "MFJ-998: power report with bad digits"
                                                   << e.bytes.toHex(' ').toUpper() << "- power unknown, controls held";
                invalidRecordMs_ = now;
            } else if (fw <= 0.2 && e.ref == 0) {
                zeroRecordMs_ = now;
            } else {
                poweredRecordMs_ = now;
                notePeak(now, fw);
                noteRated(now, fw, "the tuner reads");
            }
        }
        if (before.awake && !tracker_.status().awake && overOpen_) {
            overLastMs_ = now;
            overEndTimer_->start();      // endOver() unless RF is back within kOverHoldMs
        }
        if (polling) {
            using K = Mfj998::EventKind;
            if (e.kind == K::Record) {
                // 2026-12-15 12:38:37: a record came 9 ms after a frame with no
                // RF on the line. Only one that shows power is RF.
                const bool badDigits = Mfj998::watts(e.fwd) < 0 || Mfj998::watts(e.ref) < 0;
                const bool power = badDigits || !(Mfj998::watts(e.fwd) <= 0.2 && e.ref == 0);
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
                    if (pollQueue_.first().write && pollQueue_.first().fn != 0x30
                        && (badDigits || Mfj998::watts(e.fwd) > kHotMaxWatts))
                        endPoll(badDigits ? "power unknown (bad report)" : "over 20 W on the line");
                    // A fresh report on the air: a waiting read goes now, 30 ms
                    // after its 00 (one read per report; the tuner has just
                    // sent, the line is quiet until the next).
                    else if (pollState_ == PollState::WaitRecord && tracker_.status().awake)
                        sendHotHead(kHotReadDelayMs);
                } else if (power) {
                    endPoll("RF on the line");
                }
            } else if (e.kind == K::Wake && pollState_ == PollState::WaitWake) {
                markAnswer();
                if (!baudLocked_) {
                    baudLocked_ = true;
                    baudTried_ = 0;
                    qCInfo(logWebServer).noquote() << "MFJ-998: answering at" << baud_ << "baud";
                }
                // The frame 30 ms after our 00 and at least 5 ms after FA (the
                // guided RF tests that lost 1 read in 405 had a median of 31 ms
                // from wake to frame).
                pollState_ = PollState::WaitReply;
                stepTimer_->stop();
                if (radioLink_) {
                    // A command through the radio: the FA says the tuner is
                    // there, but came back too late to send into this wake
                    // (42-233 ms). Its FB next - the tuner asleep again, a
                    // known state - then a second 00 and the frame 55 ms
                    // after it (radioCommandWake). No FA, no command.
                    pollState_ = PollState::RadioFb;
                    stepTimer_->start(kNoFbFallbackMs + kRadioExtraMs);
                } else {
                const qint64 sinceWake = wakeSentMs_ < 0 ? kFrameAfterWakeMs : now - wakeSentMs_;
                const int delay = int(std::max<qint64>(kFrameAfterFaMs, kFrameAfterWakeMs - sinceWake));
                const quint64 seq = pollQueue_.isEmpty() ? 0 : pollQueue_.first().seq;
                QTimer::singleShot(delay, Qt::PreciseTimer, this, [this, seq]() { sendFrameWhenQuiet(seq); });
                }
            } else if (e.kind == K::Frame && pollState_ == PollState::WaitReply && !pollQueue_.isEmpty()
                       && pollQueue_.first().sent && e.bytes.size() == 8
                       && (pollQueue_.first().write
                               ? (quint8(e.bytes[2]) == pollQueue_.first().fn && quint8(e.bytes[3]) == pollQueue_.first().sub)
                                     || (quint8(e.bytes[2]) == 0x00 && quint8(e.bytes[3]) == 0x01 && quint8(e.bytes[5]) == 0x00)
                               : Mfj998::isReplyTo(e.bytes, pollQueue_.first().query))) {
                // Only the request's own reply (or an error) answers it: a
                // late reply or a frame the tuner sends by itself (a tune
                // starting) never does.
                stepTimer_->stop();
                markAnswer();
                const Op op = pollQueue_.takeFirst();
                lastReply_ = e.bytes; lastReplyMs_ = now;
                const bool refused = quint8(e.bytes[2]) == 0x00 && quint8(e.bytes[3]) == 0x01;
                if (!op.write && op.field >= 0 && op.session == session_) {
                    // Any read of the field answers it - a control's read-back
                    // too - unless an event marked it again after the frame
                    // went: that one stays pending (an older reply never
                    // clears newer work). Refused: answered, not read again.
                    const quint32 bit = 1u << op.field;
                    ++refreshStats_.reads;
                    if (fieldGen_[op.field] == op.gen) { pendingFields_ &= ~bit; ++refreshStats_.cleared; }
                    else ++refreshStats_.superseded;
                    staleFields_ &= ~bit;
                    if (!refused && (op.field == 0 || op.field == 1) && refreshStats_.lastPanelFbMs >= 0
                        && refreshStats_.lcAfterFbMs < 0)
                        refreshStats_.lcAfterFbMs = now - refreshStats_.lastPanelFbMs;
                }
                if (!op.write && (op.group == 3 || op.group == 4))
                    qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "read"
                                                   << op.frame.mid(2, 2).toHex(' ').toUpper() << "->" << e.bytes.toHex(' ').toUpper()
                                                   << Mfj998::frameName(e.bytes)
                                                   << QStringLiteral("(%1)").arg(lastFlags_ < 0 ? QStringLiteral("no status yet")
                                                                                     : Mfj998::flagsText(quint8(lastFlags_)));
                if (op.write && op.gate)
                    nativeReply_ = quint8(e.bytes[2]) == 0x05 && quint8(e.bytes[3]) == 0x01 ? int(quint8(e.bytes[4])) : -2;
                if (op.write) {
                    qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "reply"
                                                   << e.bytes.toHex(' ').toUpper() << Mfj998::frameName(e.bytes);
                    if (refused) {
                        // Error = not executed: drop its read-back (and the
                        // rest of a bypass / restore).
                        if (!pollQueue_.isEmpty() && pollQueue_.first().readback) pollQueue_.removeFirst();
                        if (op.group)
                            for (int i = pollQueue_.size() - 1; i >= 0; --i)
                                if (pollQueue_[i].group == op.group) pollQueue_.removeAt(i);
                        commandResult(op.label, QStringLiteral("refused: ") + Mfj998::frameName(e.bytes), false);
                    } else if (pollQueue_.isEmpty() || !pollQueue_.first().readback) {
                        // STORE: the reply is only an acknowledgement - the
                        // tuner's memory cannot be read back.
                        commandResult(op.label, op.fn == 0x30 ? QStringLiteral("acknowledged by the tuner")
                                      : QStringLiteral("done (reply %1)").arg(QString::fromLatin1(e.bytes.toHex(' ').toUpper())), true);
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
                             : op.query == Mfj998::Query::CSteps || op.query == Mfj998::Query::LSteps ? QStringLiteral("%1 steps").arg(x)
                             : op.query == Mfj998::Query::CSide ? QString(x ? "antenna side" : "transmitter side")
                             : op.query == Mfj998::Query::Network ? QString(x ? "engaged" : "bypass")
                             : QString::number(x, 16).toUpper();
                    };
                    const QString now = v < 0 ? QStringLiteral("?") : show(v);
                    const QString was = op.before < 0 ? QString() : show(op.before) + QStringLiteral(" -> ");
                    if (op.afterNoReply && v == op.before)
                        commandResult(op.label, QStringLiteral("not carried out (no reply), still ") + now
                                                + QStringLiteral(" - press again"), false);
                    else if (op.afterNoReply)
                        commandResult(op.label, QStringLiteral("no reply; reads ") + was + now
                                                + QStringLiteral(" (the tuner may have changed it itself)"), false);
                    else if (op.expect >= 0)
                        commandResult(op.label, (v == op.expect ? QStringLiteral("ok: ") : QStringLiteral("asked %1, reads ").arg(show(op.expect)))
                                                + was + now, v == op.expect);
                    else
                        commandResult(op.label, (v == op.before ? QStringLiteral("no change: ") : QStringLiteral("ok: ")) + was + now,
                                      v >= 0 && v != op.before);
                    if (op.summary) finishGroup(op);
                }
                // Restore: the capacitor side read decides whether 04 00
                // (a toggle) is needed. Sent once, then read back.
                if (!op.write && !refused && op.sideTarget >= 0) {
                    const int v = Mfj998::replyValue(e.bytes, op.query);
                    if (v >= 0 && v != op.sideTarget) {
                        Op w;
                        w.frame = Mfj998::controlCommand(Mfj998::Control::CSideToggle, 0);
                        w.fn = 0x04; w.sub = 0x00; w.write = true; w.group = op.group;
                        w.label = op.label;
                        Op r = readOp(Mfj998::Query::CSide);
                        r.readback = true; r.label = op.label; r.group = op.group;
                        r.expect = op.sideTarget; r.before = v;
                        pollQueue_.insert(0, r);
                        pollQueue_.insert(0, w);
                    }
                }
                // Power telemetry is read, never changed on its own (the
                // operator's TELEMETRY choice writes it): with it off the
                // tuner reports power only at wake and RF off.
                if (!op.write && !op.readback && !refused && op.query == Mfj998::Query::AutoStatus) {
                    const int v = Mfj998::replyValue(e.bytes, op.query);
                    if (v >= 0 && !telemetryTested(v) && telemetryTries_++ == 0)
                        qCInfo(logWebServer).noquote() << "MFJ-998: power telemetry is" << cfgHex(v)
                                                       << "- not one of the tested settings; left as it is";
                }
                // The tuner's rate as it reads it: the PC talks at baud_, so a
                // different one is a misread.
                if (!op.write && !refused && op.query == Mfj998::Query::Baud) {
                    const int b = Mfj998::baudForCode(Mfj998::replyValue(e.bytes, op.query));
                    if (b != baud_)
                        qCWarning(logWebServer).noquote() << "MFJ-998: the tuner reads its rate as"
                                                          << (b ? QString::number(b) : QStringLiteral("unknown")) << "- the port is at" << baud_;
                }
                // Any write answered: show it now (a step's reply carries the new
                // value; BYPASS's sets L / C to 0), not after the read-back.
                if (op.write && !refused) publish();
                if (refused && !op.write && !op.readback) {
                    endPoll("refused");
                } else if (op.chain && !radioLink_ && !pollQueue_.isEmpty() && pollQueue_.first().chain) {
                    // BYPASS: the next frame in the same wake, 5 ms after this
                    // reply, unless the tuner sleeps first (2026-12-18 fast
                    // test: 3 reads in one wake in ~150 ms, 4 of 5 runs; in
                    // one the tuner slept after the first reply).
                    pollState_ = PollState::WaitSleep;
                    stepTimer_->stop();
                    QTimer::singleShot(5, this, [this]() { chainNext(); });
                } else if (op.hot && tracker_.status().awake) {
                    // On the air the tuner stays awake: no FB to wait for.
                    pollState_ = PollState::Gap;
                    stepTimer_->start(kGuardAfterFbMs);
                } else {
                    // The next wake only after the tuner's FB (a wake sent
                    // before it finds the tuner awake and goes unanswered).
                    pollState_ = PollState::WaitSleep;
                    stepTimer_->start(kNoFbFallbackMs);
                }
            } else if (e.kind == K::Sleep && pollState_ == PollState::WaitSleep) {
                // FB: the next wake 20 ms later (50 ms gave 5 of 5 in the
                // 2026-12-18 fast test; the old 300 ms made a round of reads
                // take seconds).
                pollState_ = PollState::Gap;
                stepTimer_->start(kGuardAfterFbMs);
            } else if (e.kind == K::Sleep && pollState_ == PollState::RadioFb) {
                stepTimer_->stop();
                QTimer::singleShot(kGuardAfterFbMs, Qt::PreciseTimer, this, [this]() { radioCommandWake(); });
            } else if (e.kind == K::Sleep && pollState_ == PollState::WaitReply && radioLink_
                       && (pollQueue_.isEmpty() || !pollQueue_.first().sent || now - lastTxMs_ < 100)) {
                // Through the radio an FB before our frame, or under 100 ms
                // after it, is the earlier wake's: it says nothing of ours.
            } else if (e.kind == K::Sleep && pollState_ == PollState::WaitReply && !pollQueue_.isEmpty()
                       && !pollQueue_.first().sent) {
                // FB before our frame went: this wake is lost (a frame now
                // would land on a sleeping tuner). Nothing was sent, so a
                // fresh wake is safe for a write too; twice at most.
                Op &op = pollQueue_.first();
                ++op.seq;                         // the pending frame timer stands down
                if (++op.wakeAborts > kWakeAbortRetries) {
                    endPoll("the tuner slept before the frame");
                } else {
                    qCInfo(logWebServer).noquote() << "MFJ-998: the tuner slept before the frame - waking it again";
                    pollState_ = PollState::Gap;
                    stepTimer_->start(kGuardAfterFbMs);
                }
            } else if (e.kind == K::Sleep && pollState_ == PollState::WaitRecord) {
                // RF ended before the report: the read goes the receive way.
                stepTimer_->stop();
                pollState_ = PollState::Gap;
                stepTimer_->start(kGuardAfterFbMs);
            } else if (radioLink_ && e.kind == K::Frame && e.bytes == lastReply_ && now - lastReplyMs_ < 1000) {
                // Through the radio a reply can come twice: the second copy
                // answers nothing and stops nothing.
            } else if (e.kind == K::Frame && e.bytes.size() == 8 && quint8(e.bytes[2]) == 0x06) {
                // The tuner's own tune frames (started / finished / failed),
                // not an answer to ours: a write already sent goes on (its
                // reply is still to come, or its timeout). Tuning: nothing
                // else is sent (2026-12-22 00:08:05: the start came during a
                // read, was not logged, and three reads went into the tune).
                if (tracker_.status().tuning
                    && !(!pollQueue_.isEmpty() && pollQueue_.first().write && pollQueue_.first().sent))
                    endPoll("the tuner is tuning");
            } else if (e.kind == K::Frame && (pollState_ == PollState::WaitReply || pollState_ == PollState::WaitSleep)) {
                // Another frame - a late reply to an earlier request: logged,
                // and it answers nothing.
                qCInfo(logWebServer).noquote() << "MFJ-998: not the reply waited for, ignored:" << e.bytes.toHex(' ').toUpper()
                                               << Mfj998::frameName(e.bytes);
            } else if ((e.kind == K::BadFrame || e.kind == K::Stray) && pollState_ == PollState::WaitWake
                       && !baudLocked_) {
                // Garbage for FA while the rate is not yet found: the tuner
                // answering at another rate. Counts as no FA, so the next
                // rate is tried.
                qCInfo(logWebServer).noquote() << "MFJ-998: garbled answer at" << baud_ << "baud:"
                                               << e.bytes.toHex(' ').toUpper();
                endPoll("no FA after the wake byte");
            } else if (e.kind == K::Frame || e.kind == K::BadFrame || e.kind == K::Stray) {
                qCInfo(logWebServer).noquote() << "MFJ-998: unexpected during a command:" << e.bytes.toHex(' ').toUpper()
                                               << Mfj998::frameName(e.bytes);
                endPoll("unexpected bytes");
            }
        }
        // What needs reading, by cause (2026-12-22 handoff). Marked here
        // whatever the line is doing; the reads wait for a quiet, sleeping
        // tuner. FA / FB name no key, and an unchanged FF is no event.
        if (e.kind == Mfj998::EventKind::Wake && polling && pollState_ != PollState::WaitWake
            && now - lastTxMs_ > (radioLink_ ? kRadioOwnFaMs : kOwnFaMs)) {
            // A wake that is not ours, between our reads: someone at the
            // front panel (the tracker leaves it out while we poll).
            invalidate(kPanelFields, "front panel (wake during reads)", kPanelDelayMs, true);
        }
        if (e.kind == Mfj998::EventKind::Sleep && before.awake) {
            // The tuner's own wake ended (ours never sets awake): an over or
            // a front-panel key. An over's L / C were marked at key-down
            // (an on-air read may already have them); its end adds 11 80.
            // FA ... FB alone, FF or not, is a front-panel key: L / C / side
            // and StickyTune (2026-12-15 042019: four of six L presses were
            // FA FB only).
            if (burstRf_) {
                invalidate(FieldFreq, "unkey", kPanelDelayMs, false);
            } else {
                refreshStats_.lastPanelFbMs = now;
                refreshStats_.lcAfterFbMs = -1;
                invalidate(kPanelFields, "front panel (wake / sleep)", kPanelDelayMs, true);
            }
            burstRf_ = false;
        }
        if (rfStarted) {
            // A new over: a memory recall at key-down can change the match
            // and nothing says so (L / C / side are never sent by the tuner
            // on its own). Read once after unkey, never on the air.
            burstRf_ = true;
            invalidate(kMatchFields | FieldFreq | (quietOnAir_ ? 0 : FieldNetwork), "key-down", kPanelDelayMs, false);
        }
        if (e.kind == Mfj998::EventKind::Record && Mfj998::watts(e.fwd) >= 0 && Mfj998::watts(e.ref) >= 0) {
            // A flag known for the first time is no transition.
            const int d = refreshFlags_ < 0 ? 0 : (refreshFlags_ ^ e.flags) & 0x3D;
            refreshFlags_ = e.flags;
            quint32 f = 0;
            // The flags carry the antenna, the network, the mode and the amp
            // enable themselves (Mfj998Tracker): only what they may have
            // moved, and are not told, is read.
            if (d & 0x11) f |= kMatchFields;                         // antenna, network in / bypass
            if (d & 0x08) f |= FieldRelay;                           // the amp relay setting
            if (!quietOnAir_) {
                if (d & 0x11) f |= FieldNetwork;
                if (d & 0x01) f |= FieldAntenna;
                if (d & 0x20) f |= FieldMode;
                if (d & 0x0C) f |= FieldPermit | FieldRelay;
            }
            if (f) invalidate(f, "status flags changed", kPanelDelayMs, false);
        }
        if (rfStarted && readsEnabled_ && !quietOnAir_) {
            const int seen = tuneFrames_;
            const auto epoch = rfEpoch_;
            QTimer::singleShot(500, this, [this, seen, epoch]() {
                if (epoch == rfEpoch_ && tuneFrames_ == seen) readOnAir(QStringLiteral("after key-down"));
            });
        }
        if (e.kind == Mfj998::EventKind::Frame && e.bytes.size() == 8 && quint8(e.bytes[2]) == 0x06)
        {
            ++tuneFrames_;
            invalidateNative(QStringLiteral("tune frame"));
            // StickyTune turns itself off after its tune, unannounced.
            invalidate(kMatchFields | FieldFreq | FieldSticky, "tune", 300, false);
        }
        if (nativeSnap_.valid) {
            // Anything that says the tuner is no longer as 05 01 left it.
            const Mfj998::Status &ns = tracker_.status();
            if (e.kind == Mfj998::EventKind::Frame && e.bytes.size() == 8 && quint8(e.bytes[2]) == 0x05
                && quint8(e.bytes[3]) == 0x00)
                invalidateNative(QStringLiteral("05 00"));
            else if (ns.flagsKnown && before.flagsKnown && ((ns.flags ^ before.flags) & 0x11))
                invalidateNative(QStringLiteral("network / antenna flag changed"));
            else if (ns.network == 1 || ns.cSteps > 0 || ns.lStepCount > 0
                     || (ns.antennaSel && ns.antennaSel != nativeSnap_.ant))
                invalidateNative(QStringLiteral("no longer bypassed as left"));
        }
        if (tracker_.status().tunesCompleted != tunesSeen_) {
            // A new match: the setting kept by BYPASS is out of date (a
            // reset tracker counts from 0 again: not a tune).
            const bool tuned = tracker_.status().tunesCompleted > tunesSeen_;
            tunesSeen_ = tracker_.status().tunesCompleted;
            // The operator's own TUNE is checked like every other command,
            // also on the air. A tune the tuner started itself is read after
            // unkey.
            const bool byOperator = tuned && (!quietOnAir_ || operatorTuneEpoch_ == rfEpoch_);
            operatorTuneEpoch_ = 0;
            if (byOperator) {
                const auto epoch = rfEpoch_;
                QTimer::singleShot(300, this, [this, epoch]() {
                    if (epoch == rfEpoch_) readOnAir(QStringLiteral("after the tune"));
                });
            }
            if (tuned && (bypassRef_.c >= 0 || !restoreDiff_.isEmpty())) {
                bypassRef_ = NativeSnap();       // a new match: nothing to compare a RESTORE with
                storeBypassRef();
                restoreDiff_.clear();
            }
            if (tuned && savedC_ >= 0) {
                qCInfo(logWebServer).noquote() << "MFJ-998: tune finished - the setting kept by BYPASS is forgotten";
                savedC_ = savedL_ = savedSide_ = -1;
                storeSaved();
            }
        }
        if (e.kind == Mfj998::EventKind::Frame) {
            const Mfj998::Status &st = tracker_.status();
            const bool tuneFrame = e.bytes.size() == 8 && quint8(e.bytes[2]) == 0x06;
            const bool lcFrame = polling && quint8(e.bytes[2]) != 0x00 && !tuneFrame;
            const bool lcChanged = st.capPf != before.capPf || st.indUh != before.indUh
                                   || st.antennaSel != before.antennaSel;
            const QString name = Mfj998::frameName(e.bytes);
            if (!lcFrame || lcChanged)
                qCInfo(logWebServer).noquote() << "MFJ-998:" << e.bytes.toHex(' ').toUpper()
                                               << (name.isEmpty() ? QStringLiteral("(unknown frame)") : name);
            // A new L / C is shown as soon as it is read, not at the end of
            // the read round (a front-panel press showed ~0.5 s later).
            if ((lcChanged || tuneFrame) && pollState_ != PollState::Idle) publish();
        } else if (e.kind == Mfj998::EventKind::BadFrame || e.kind == Mfj998::EventKind::Stray) {
            // Info, not debug: what the tuner says to an unexpected command
            // (a tune request with no RF, 2026-12-17 10:55) was not in the log.
            qCInfo(logWebServer).noquote() << "MFJ-998: unexpected bytes" << e.bytes.toHex(' ').toUpper()
                                           << (e.kind == Mfj998::EventKind::BadFrame ? "(bad frame)" : "(stray)");
        }
    }
    if (tracker_.status().tuning && !tickTimer_->isActive()) tickTimer_->start();
    if (changed && pollState_ == PollState::Idle) publish();
}

bool Mfj998Connection::background(const Op &op)
{
    return !op.write && !op.readback && !op.hot && op.group == 0;
}

// Nothing is asked of the tuner on FlexWeb's own account while there is a
// transmission: what changes then and matters live (power, SWR, status, tune
// start and end) it sends by itself, and the rest is read once after unkey.
// The radio's keying decides. Speech gaps do not: the tuner sleeps between
// words, and reads in them put nearly two requests a second on the air (~8000,
// of which ~30 told anything the tuner had not, 2026-12-30). Power with the
// radio not known to be keyed (another radio on this tuner) holds the reads
// until it has been gone for kForeignRfQuietMs.
// 0 = may read; -1 = keyed; > 0 = ms to wait.
int Mfj998Connection::airWaitMs() const
{
    if (!quietOnAir_) return 0;
    if (radioKeyed_) return -1;
    if (poweredRecordMs_ < 0 || (radioUnkeyMs_ >= 0 && poweredRecordMs_ <= radioUnkeyMs_ + kUnkeyTailMs)) return 0;
    return int(std::max<qint64>(0, poweredRecordMs_ + kForeignRfQuietMs - clock_.elapsed()));
}

void Mfj998Connection::setRadioKeyed(bool on)
{
    if (on == radioKeyed_) return;
    radioKeyed_ = on;
    if (on) {
        pollTimer_->stop();
        return;
    }
    radioUnkeyMs_ = clock_.elapsed();
    if (!pendingFields_) return;
    urgentDueMs_ = radioUnkeyMs_ + kPanelDelayMs;
    armPump();
}

void Mfj998Connection::setQuietOnAir(bool on)
{
    if (on == quietOnAir_) return;
    quietOnAir_ = on;
    if (on && radioKeyed_) pollTimer_->stop();
    else if (pendingFields_) armPump();
    publish();
}

void Mfj998Connection::setReadsEnabled(bool on)
{
    readsEnabled_ = on;
    if (!on) {
        pollTimer_->stop();
        periodicTimer_->stop();
    } else if (isOpen()) {
        invalidate(kAllFields, "reads on", 2000, false);
        periodicTimer_->start();
    }
}

int Mfj998Connection::fieldIndex(Mfj998::Query q)
{
    using Q = Mfj998::Query;
    switch (q) {
    case Q::Capacitance: return 0;  case Q::Inductance: return 1;  case Q::CSide: return 2;
    case Q::Network: return 3;      case Q::Antenna: return 4;     case Q::StickyTune: return 5;
    case Q::TuningMode: return 6;   case Q::AmpRelay: return 7;    case Q::AmpPermit: return 8;
    case Q::Frequency: return 9;    case Q::AutoStatus: return 10; case Q::Baud: return 11;
    case Q::TargetSwr: return 12;
    default: return -1;             // steps, SWR: read by the controls that need them
    }
}

// Also the order of a round: what the page shows first, settings last.
Mfj998::Query Mfj998Connection::fieldQuery(int index)
{
    using Q = Mfj998::Query;
    static const Q kQ[kFieldCount] = { Q::Capacitance, Q::Inductance, Q::CSide, Q::Network, Q::Antenna,
                                       Q::StickyTune, Q::TuningMode, Q::AmpRelay, Q::AmpPermit,
                                       Q::Frequency, Q::AutoStatus, Q::Baud, Q::TargetSwr };
    return kQ[index];
}

const char *Mfj998Connection::fieldName(int index)
{
    static const char *const kN[kFieldCount] = { "c", "l", "side", "network", "antenna", "sticky",
                                                 "mode", "relay", "permit", "freq", "autostatus", "baud", "target" };
    return index >= 0 && index < kFieldCount ? kN[index] : "?";
}

void Mfj998Connection::invalidate(quint32 fields, const char *why, int delayMs, bool trailing)
{
    fields &= kAllFields;
    if (!fields) return;
    for (int i = 0; i < kFieldCount; ++i)
        if (fields & (1u << i)) ++fieldGen_[i];   // a reply to a frame sent before now clears nothing
    pendingFields_ |= fields;
    bgRetries_ = 0;                               // a new event: a new retry budget
    ++refreshStats_.events;
    lastRefreshWhy_ = QString::fromLatin1(why);
    const qint64 due = clock_.elapsed() + std::max(0, delayMs);
    if (trailing) trailDueMs_ = due;              // the panel's own events push each other back
    else urgentDueMs_ = urgentDueMs_ < 0 ? due : std::min(urgentDueMs_, due);
    armPump();
}

void Mfj998Connection::armPump()
{
    // Busy: endPoll comes back here. Never a deadline in the past twice.
    if (!readsEnabled_ || !isOpen() || pollState_ != PollState::Idle || !pendingFields_) return;
    const qint64 now = clock_.elapsed();
    qint64 due = urgentDueMs_ < 0 ? trailDueMs_ : trailDueMs_ < 0 ? urgentDueMs_ : std::min(urgentDueMs_, trailDueMs_);
    if (due < 0) due = now;
    due = std::max(due, lastRxMs_ + kQuietBeforeReadMs);       // the next eligible moment, directly
    if (const int wait = airWaitMs()) {
        if (wait < 0) return;                                  // keyed: setRadioKeyed(false) comes back here
        due = std::max(due, now + wait);
    }
    pollTimer_->start(int(std::max<qint64>(0, due - now)));
}

// One round of the pending fields, in fieldQuery order, when the line and
// the tuner allow it: asleep, not tuning, nothing from it for 400 ms.
void Mfj998Connection::startPoll()
{
    if (!readsEnabled_ || !isOpen() || pollState_ != PollState::Idle) return;
    if (noAnswer_ || !baudLocked_) pendingFields_ |= kAllFields;   // a probe reads the tuner whole
    if (!pendingFields_) return;
    const Mfj998::Status &st = tracker_.status();
    // Its last report had power: silent because it tunes, more likely than a
    // lost FB.
    const int lostMs = poweredRecordMs_ > zeroRecordMs_ ? kSilentTuneMs : kLostFbMs;
    if (st.awake && !st.tuning && clock_.elapsed() - lastAnyRxMs_ > lostMs
        && (poweredRecordMs_ < 0 || clock_.elapsed() - poweredRecordMs_ > kLostFbMs)) {
        // Awake, but nothing from the tuner for 2 s: an awake tuner reports
        // every ~230 ms, so its FB was lost. Asleep again (handoff: an
        // unmatched FA expires); everything is read again.
        qCInfo(logWebServer).noquote() << "MFJ-998: no FB after the tuner's wake and nothing from it for"
            << (clock_.elapsed() - lastAnyRxMs_) << "ms - taken as asleep, reading it again";
        tracker_.expireAwake();
        carrier_.clear();
        endOver();
        pendingFields_ |= kAllFields;
        publish();
    }
    if (tracker_.status().awake || st.tuning) {
        // Its sleep or the tune's end brings the reads; this is only the
        // safety net if that FB is never heard.
        pollTimer_->start(1000);
        return;
    }
    const qint64 now = clock_.elapsed();
    if (now - lastRxMs_ < kQuietBeforeReadMs || airWaitMs() != 0) { armPump(); return; }
    ++roundId_;
    ++refreshStats_.rounds;
    QStringList names;
    for (int i = 0; i < kFieldCount; ++i)
        if (pendingFields_ & (1u << i)) {
            pollQueue_.append(readOp(fieldQuery(i)));
            names << QString::fromLatin1(fieldName(i));
        }
    roundFull_ = pendingFields_ == kAllFields;
    refreshStats_.queueMax = std::max(refreshStats_.queueMax, int(pollQueue_.size()));
    if (diag_)
        qCInfo(logWebServer).noquote() << "MFJ-998 diag: refresh" << names.join(QLatin1Char(','))
                                       << "-" << lastRefreshWhy_;
    urgentDueMs_ = trailDueMs_ = -1;
    tracker_.setPolling(true);
    pollStep();
}

void Mfj998Connection::readOnAir(const QString &label)
{
    if (!isOpen() || !readsEnabled_) return;
    if (tracker_.status().tuning) return;   // the tune's own end reads it
    // Not keyed: the read after the tuner sleeps covers it.
    if (!tracker_.status().rfConfirmed) return;
    // A command already queued reads back what it changed.
    for (const Op &op : pollQueue_) if (op.write || op.readback) return;
    QVector<Op> ops;
    for (Mfj998::Query q : { Mfj998::Query::Swr, Mfj998::Query::Capacitance, Mfj998::Query::Inductance,
                             Mfj998::Query::CSide }) {
        if (q == Mfj998::Query::Swr && quietOnAir_) continue;      // the reports carry it
        Op r = readOp(q);
        r.hot = true;              // sent on the air, like a read-back
        r.label = label;
        ops.append(r);
    }
    enqueue(ops);
}

Mfj998Connection::Op Mfj998Connection::readOp(Mfj998::Query q)
{
    Op op;
    op.frame = Mfj998::queryCommand(q);
    op.fn = quint8(op.frame[2]);
    op.sub = quint8(op.frame[3]);
    op.query = q;
    op.field = fieldIndex(q);
    return op;
}

bool Mfj998Connection::powerNow(double *w) const
{
    const qint64 now = clock_.elapsed();
    // The tuner's own reading, when fresh (it stands alone: no outside meter).
    bool any = false;
    *w = 0;
    if (tunerPowerAtMs_ >= 0 && now - tunerPowerAtMs_ <= kHotPowerFreshMs) { *w = std::max(*w, tunerPowerW_); any = true; }
    return any;
}

// The highest power seen (tuner report or the line meter) in the last
// kPeakWindowMs.
void Mfj998Connection::notePeak(qint64 nowMs, double w)
{
    peaks_.append(qMakePair(nowMs, w));
    while (!peaks_.isEmpty() && nowMs - peaks_.first().first > kPeakWindowMs) peaks_.removeFirst();
}

double Mfj998Connection::peakRecent() const
{
    const qint64 now = clock_.elapsed();
    double p = 0;
    for (const auto &x : peaks_) if (now - x.first <= kPeakWindowMs) p = std::max(p, x.second);
    return p;
}

// A steady carrier: powered readings with no sleep or 0 W between them for
// kSteadyMs, the newest fresh, all within kSteadyRatio of the highest.
bool Mfj998Connection::steadyCarrier() const
{
    const qint64 now = clock_.elapsed();
    if (carrier_.size() < 3 || now - carrier_.last().first > kHotPowerFreshMs) return false;
    if (carrier_.last().first - carrier_.first().first < kSteadyMs) return false;
    double lo = carrier_.first().second, hi = lo;
    for (const auto &x : carrier_) { lo = std::min(lo, x.second); hi = std::max(hi, x.second); }
    return lo >= kSteadyRatio * hi;
}

bool Mfj998Connection::rfRecent() const
{
    return tracker_.status().awake || overOpen_
        || (poweredRecordMs_ >= 0 && clock_.elapsed() - poweredRecordMs_ < kOverHoldMs);
}

bool Mfj998Connection::powerUnknown() const
{
    return invalidRecordMs_ >= 0 && clock_.elapsed() - invalidRecordMs_ < kPowerUnknownHoldMs;
}

// Why an action on a carrier is refused now, or nullptr (handoff rule 7).
const char *Mfj998Connection::carrierRefusal(bool store) const
{
    double w = 0;
    if (!tracker_.status().rfConfirmed) return "norf";
    if (!powerNow(&w)) return "powerunknown";
    if (w < kCarrierMinWatts) return "lowpower";
    if (w >= kHotMaxWatts) return "power";
    if (peakRecent() >= kHotMaxWatts) return "peak";
    // A held carrier, not speech or a first reading left from the last over:
    // on SSB the tuner's reading misses the peaks (an amp at 1029 W read
    // 6.9 W, 2026-12-17), and the key-down record can repeat the last over.
    if (!steadyCarrier()) return "notsteady";
    if (store) {
        const Mfj998::Status &st = tracker_.status();
        const bool engaged = st.flagsKnown ? (st.flags & 0x10) != 0 : st.network == 1;
        if (!engaged) return "storebypassed";
        const Mfj998::Reading &r = st.live;
        if (!r.valid || r.noValue) return "swrunknown";
        const double swr = Mfj998::swr(r.fwd, r.ref);
        if (!(swr >= 1.0) || swr > 3.0) return "swr";
    }
    return nullptr;
}

const char *Mfj998Connection::tuneRefusal() const
{
    const Mfj998::Status &st = tracker_.status();
    if (!tuneAllowed_) return "disabled";
    if (!isOpen()) return "offline";
    if (!st.rfConfirmed) return "norf";
    if (st.tuning) return "tuning";
    if (controlsLocked()) return "locked";
    if (powerUnknown()) return "powerunknown";
    double w = 0;
    if (!powerNow(&w)) return "powerunknown";
    if (w < kCarrierMinWatts) return "lowpower";
    if (w > kTuneMaxWatts || peakRecent() > kTuneMaxWatts) return "tunepower";
    if (!steadyCarrier()) return "notsteady";       // speech (SSB), not the radio's TUNE carrier
    if (w > kTuneHighSwrWatts) {
        const Mfj998::Reading &r = st.live;
        const double swr = r.valid && !r.noValue ? Mfj998::swr(r.fwd, r.ref) : 0;
        if (!(swr >= 1.0) || swr > 3.0) return "tuneswr";
    }
    return nullptr;
}

bool Mfj998Connection::controlsLocked() const { return !lockReason_.isEmpty(); }

void Mfj998Connection::lockControls(const QString &why)
{
    if (lockReason_.isEmpty())
        qCInfo(logWebServer).noquote() << "MFJ-998: controls locked -" << why << "- until the next read confirms the tuner's state";
    lockReason_ = why;
    lockRound_ = roundId_;
    publish();
}

// Over the tuner's rating (1500 W SSB/CW): the tuner bypasses itself (QRT).
// Logged at most every 10 s, and shown on the page for 5 s.
void Mfj998Connection::noteRated(qint64 nowMs, double w, const char *src)
{
    if (!(w > kTunerRatedWatts)) return;
    if (overRatedMs_ < 0 || nowMs - overRatedMs_ > 10000)
        qCInfo(logWebServer).noquote() << "MFJ-998:" << src << QString::number(w, 'f', 0)
                                       << "W - over the tuner's 1500 W rating";
    overRatedMs_ = nowMs;
}

// Restore does not check the frequency: on another band it would bring back
// the old band's match (handoff 3), so a band change clears it - the band of
// the RF the tuner itself measured (11 80), nothing from the radio.
void Mfj998Connection::noteTunerFrequency(int khz)
{
    if (khz <= 0 || khz == tunerKhz_) return;
    tunerKhz_ = khz;
    static const int kBands[][2] = { {1800, 2000}, {3500, 4000}, {5250, 5450}, {7000, 7300}, {10100, 10150},
                                     {14000, 14350}, {18068, 18168}, {21000, 21450}, {24890, 24990},
                                     {28000, 29700}, {50000, 54000} };
    int band = 0;
    for (int i = 0; i < int(std::size(kBands)); ++i)
        if (khz >= kBands[i][0] && khz <= kBands[i][1]) { band = i + 1; break; }
    if (tunerBand_ >= 0 && band != tunerBand_)
        invalidateNative(QStringLiteral("the tuner measured RF on another band (RESTORE would bring back the old band's match)"));
    tunerBand_ = band;
}

void Mfj998Connection::endOver()
{
    // One line per over: the tuner's readings (key-down record left out).
    if (overOpen_ && over_.n > 0)
        qCInfo(logWebServer).noquote() << QStringLiteral("MFJ-998: over %1 s - tuner %2 readings, avg %3 W, max %4 W, max ref %5 W")
            .arg((overLastMs_ - over_.startMs) / 1000.0, 0, 'f', 1).arg(over_.n)
            .arg(over_.sum / over_.n, 0, 'f', 1).arg(over_.max, 0, 'f', 1).arg(over_.refMax, 0, 'f', 1);
    if (overOpen_ && over_.n > 0) lastOverStats_ = over_;
    over_ = OverStats();
    overOpen_ = false;
}

// Samples with power from before RF was confirmed: into the over (fold), or
// logged as unconfirmed - never silently dropped.
void Mfj998Connection::flushPending(qint64 now, bool fold)
{
    if (pending_.n == 0) return;
    if (fold && overOpen_ && now - pendingLastMs_ <= kOverHoldMs) {
        if (pending_.startMs < over_.startMs || over_.n == 0) over_.startMs = pending_.startMs;
        over_.n += pending_.n;
        over_.sum += pending_.sum;
        over_.max = std::max(over_.max, pending_.max);
        over_.refMax = std::max(over_.refMax, pending_.refMax);
    } else {
        qCInfo(logWebServer).noquote() << QStringLiteral("MFJ-998: unconfirmed RF - %1 powered report(s), max %2 W, max ref %3 W (%4 wake; no second powered record)")
            .arg(pending_.n).arg(pending_.max, 0, 'f', 1).arg(pending_.refMax, 0, 'f', 1)
            .arg(pendingHostWake_ ? QStringLiteral("our") : QStringLiteral("the tuner's own"));
    }
    pending_ = OverStats();
    pendingLastMs_ = -1;
}

void Mfj998Connection::invalidateNative(const QString &why)
{
    if (!nativeSnap_.valid) return;
    nativeSnap_.valid = false;
    qCInfo(logWebServer).noquote() << "MFJ-998: RESTORE (05 01) brings back the tuner's own last setting, not checked against ours -" << why;
}

bool Mfj998Connection::requestControl(Mfj998::Control c, int value, QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (c == Mfj998::Control::Bypass) return requestBypass(reason);
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    // Never store the bypass: the tuner keeps any setting under SWR 3.0, and
    // L 0 / C 0 read SWR 2.51 on 80 m (2026-12-16).
    if (c == Mfj998::Control::StoreMemory && !st.awake) return refuse("storenorf");
    if (c == Mfj998::Control::StoreMemory && st.capPf == 0 && st.indUh >= 0
        && std::lround(st.indUh * 100) == 0)
        return refuse("storezero");
    // On the air only the matching network may be trimmed, and only at low
    // power: the relays switch under RF (manual, Manual Tuning: "less than 20
    // watts"). Store moves no relay and is the manual's own on-air step (it
    // refuses a setting over SWR 3.0, so it needs RF; W9MDB stores right after
    // a tune): any power. Antenna, amp relay and mode stay receive-only.
    const bool lc = c == Mfj998::Control::SetL || c == Mfj998::Control::SetC
                 || c == Mfj998::Control::CUp || c == Mfj998::Control::CDown
                 || c == Mfj998::Control::LUp || c == Mfj998::Control::LDown;
    const bool store = c == Mfj998::Control::StoreMemory;
    const bool hot = st.awake;
    // L up / down: the tuner's own L step (03 00 / 03 01 00 01), which works
    // with no RF (2026-12-18); one step per press.
    if (c == Mfj998::Control::LUp || c == Mfj998::Control::LDown
        || c == Mfj998::Control::CUp || c == Mfj998::Control::CDown)
        value = 1;
    if (controlsLocked()) return refuse("locked");
    if (powerUnknown()) return refuse("powerunknown");
    // On a carrier (handoff rule 7): L / C steps and STORE only in the
    // 5 W - under 20 W window (manual: 5 W to tune, manual tuning under
    // 20 W), no peak of 20 W or more in 1.2 s; STORE also with the network engaged and SWR 3.0 or
    // less, and only on a carrier (the tuner stores for the frequency it
    // measures).
    if (store && !hot) return refuse("storenorf");
    // A pause inside an over or just after it: nothing switches (the next
    // word would find a relay moving, and the tuner restores its own match
    // at unkey).
    if (!hot && rfRecent()) return refuse("rf");
    if (hot) {
        if (!lc && !store) return refuse("rf");
        if (const char *why = carrierRefusal(store)) return refuse(why);
    }
    // The amp relay (11 06, AMP ENABLE OUT) "MUST be used when implementing
    // Auto-Tune" (manual): no AUTO with it disabled, and it is not disabled
    // unless the tuner reads SEMI. Disabled, the amplifier never keyed on
    // this station (2026-12-21); the tuner enables it again at power-up.
    // Both the last read and the latest report's flags must agree (0x20
    // SEMI, 0x08 amp relay enabled): a front-panel change since the read
    // shows in the flags first.
    const bool semiNow = st.tuningMode == 1 && (lastFlags_ < 0 || (lastFlags_ & 0x20));
    const bool relayNow = st.ampRelay == 1 && (lastFlags_ < 0 || (lastFlags_ & 0x08));
    if (c == Mfj998::Control::AmpRelay && value == 0 && !semiNow) return refuse("relayauto");
    if (c == Mfj998::Control::TuningMode && value == 0 && !relayNow) return refuse("autorelay");
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    QVector<Op> ops = controlOps(c, value, hot);
    if (ops.isEmpty()) return refuse("range");
    invalidateNative(ops.first().label);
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
    case Mfj998::Control::Bypass:      w.label = QStringLiteral("bypass"); break;
    case Mfj998::Control::CSideToggle: w.label = QStringLiteral("C side toggle"); break;
    }
    QVector<Op> ops { w };
    Mfj998::Query q;
    if (Mfj998::readbackFor(c, &q)) {
        Op r = readOp(q);
        r.readback = true;
        r.hot = hot;
        r.label = w.label;
        const bool step = c == Mfj998::Control::CUp || c == Mfj998::Control::CDown
                       || c == Mfj998::Control::LUp || c == Mfj998::Control::LDown
                       || c == Mfj998::Control::CSideToggle;      // relative: report what changed
        r.expect = step ? -1 : c == Mfj998::Control::SetL ? Mfj998::lHundredths(Mfj998::lSteps(value)) : value;
        // Not known after the tuner moved it itself: a step that worked could
        // land on the old value and be told as "no change".
        r.before = q == Mfj998::Query::Capacitance ? (st.cOld ? -1 : st.capPf)
                 : q == Mfj998::Query::Inductance ? (st.lOld || st.indUh < 0 ? -1 : int(std::lround(st.indUh * 100)))
                 : q == Mfj998::Query::Antenna ? (st.antennaSel ? st.antennaSel : -1)
                 : q == Mfj998::Query::AmpRelay ? st.ampRelay
                 : q == Mfj998::Query::CSide ? (st.sideOld ? -1 : st.cSide) : st.tuningMode;
        ops.append(r);
    }
    // Changing the amp relay turns StickyTune off on the tuner (2026-12-21):
    // read 11 05 again.
    if (c == Mfj998::Control::AmpRelay) {
        Op s = readOp(Mfj998::Query::StickyTune);
        s.hot = hot;
        ops.append(s);
    }
    return ops;
}

void Mfj998Connection::enqueue(const QVector<Op> &ops)
{
    if (pollState_ == PollState::Idle) {
        ++roundId_;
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
    // Keyed: the background reads are dropped (they stay wanted and go after
    // unkey), an on-air L / C / store goes on.
    const bool onAir = airWaitMs() != 0;
    if (awake || onAir)
        while (!pollQueue_.isEmpty() && !pollQueue_.first().hot && !pollQueue_.first().write
               && !pollQueue_.first().readback && (awake || pollQueue_.first().group == 0)) {
            if (pollQueue_.first().field >= 0) pendingFields_ |= 1u << pollQueue_.first().field;
            pollQueue_.removeFirst();
        }
    if (pollQueue_.isEmpty()) { endPoll(nullptr); return; }
    if (tracker_.status().tuning) { endPoll("the tuner is tuning"); return; }
    if (!gateHead()) return;
    if (pollQueue_.first().hot) {
        double w = 0;
        // The limit is for the relays: reads (which move none) and store go at any power.
        if (pollQueue_.first().write && pollQueue_.first().fn != 0x30 && powerNow(&w) && w > kHotMaxWatts) {
            endPoll("over 20 W on the line"); return;
        }
        // RF came after the press: a relay step now needs the same steady
        // low-power carrier as one pressed on the air.
        if (awake && pollQueue_.first().write && pollQueue_.first().fn != 0x30 && carrierRefusal(false)) {
            endPoll("RF on the line, not a steady 5-20 W carrier"); return;
        }
        if (awake) {
            // The tuner is awake with RF. A write goes now, 18 ms after its
            // 00; a read waits for the tuner's next FF report and goes
            // between reports (at most one a report).
            if (radioLink_) {
                // Through the radio a frame cannot be placed between the
                // tuner's reports: 00 and the frame 55 ms later, as the
                // TUNE request goes on this path (3 of 3 on the station
                // tuner, 2026-12-27). A step that gets no reply is not sent
                // again; its read-back says what the tuner holds.
                sendHotHead(kRadioFrameAfterWakeMs);
            } else if (pollQueue_.first().write) {
                sendHotHead(kHotWriteDelayMs);
            } else {
                pollState_ = PollState::WaitRecord;
                recordWaitFromMs_ = clock_.elapsed();
                stepTimer_->start(kRecordWaitMs);
            }
            return;
        }
    } else if (awake) {
        endPoll("transmitting / RF on the line");
        return;
    }
    if (decoder_.midRecord()) {
        // Never flush a report still arriving (handoff: parse every byte in
        // order; a USB adapter delivers a record in pieces): its tail would
        // read as unexpected bytes and its flags would be lost. Wait for
        // it; a part older than 30 ms is a broken one and is dropped.
        // Through the radio the bytes come in status messages ~50 ms apart,
        // and a report is often cut between two of them (27 rounds of reads
        // lost to its tail in under five hours, 1.0.339): 150 ms there.
        if (clock_.elapsed() - lastByteMs_ < (radioLink_ ? kRadioPartMs : 30)) {
            const PollState state = pollState_;
            const quint64 round = roundId_;
            QTimer::singleShot(10, this, [this, state, round]() {
                if (pollState_ == state && roundId_ == round && !pollQueue_.isEmpty()) pollStep();
            });
            return;
        }
        decoder_.reset();
    }
    pollQueue_.first().seq = ++opSeq_;
    wakeSentMs_ = clock_.elapsed();
    if (radioLink_ && !pollQueue_.first().write) {
        // Through the radio the FA comes back 42-233 ms after the wake: too
        // late to time a frame by. A read goes as one write, 21 zero bytes
        // then the frame - at 4800 baud the zeros take 44 ms, so the serial
        // line itself makes the gap from wake to frame and the network
        // cannot disturb it (FLEX-6400 bench, 2026-12-27). Reads only: a
        // command waits for the FA (below).
        pollState_ = PollState::WaitReply;
        Op &op = pollQueue_.first();
        op.sent = true;
        if (op.field >= 0) { op.gen = fieldGen_[op.field]; op.session = session_; }
        rfRecordLogged_ = false;
        lastTxMs_ = clock_.elapsed(); tx(QByteArray(kRadioWakeZeros, '\0') + op.frame);
        stepTimer_->start(replyTimeoutMs(op));
        return;
    }
    pollState_ = PollState::WaitWake;
    lastTxMs_ = clock_.elapsed(); tx(QByteArray(1, '\0'));
    stepTimer_->start(kFaWaitMs + (radioLink_ ? kRadioExtraMs : 0));   // handoff: FA within about 350 ms
}

// A command through the radio, second half: the tuner answered our first
// 00 and has gone back to sleep. 00 again and the frame 55 ms after it.
void Mfj998Connection::radioCommandWake()
{
    if (pollState_ != PollState::RadioFb || !isOpen() || pollQueue_.isEmpty()) return;
    if (tracker_.status().awake) { endPoll("transmitting / RF on the line"); return; }
    pollState_ = PollState::WaitReply;
    const quint64 seq = pollQueue_.first().seq;
    wakeSentMs_ = clock_.elapsed();
    lastTxMs_ = wakeSentMs_; tx(QByteArray(1, '\0'));
    stepTimer_->start(kRadioFrameAfterWakeMs + 500);
    QTimer::singleShot(kRadioFrameAfterWakeMs, Qt::PreciseTimer, this, [this, seq]() {
        if (pollState_ != PollState::WaitReply || !isOpen() || pollQueue_.isEmpty()
            || pollQueue_.first().seq != seq || pollQueue_.first().sent) return;
        if (tracker_.status().awake) { endPoll("transmitting / RF on the line"); return; }
        sendHeadFrame();
    });
}

// The head op on the air: 00 now, the frame delayMs later - RF and, for a
// write that moves a relay, the 20 W limit checked again at that moment.
void Mfj998Connection::sendHotHead(int delayMs)
{
    if (pollQueue_.isEmpty() || !isOpen()) return;
    Op &op = pollQueue_.first();
    op.seq = ++opSeq_;
    const quint64 seq = op.seq;
    stepTimer_->stop();
    pollState_ = PollState::WaitReply;
    lastTxMs_ = clock_.elapsed(); tx(QByteArray(1, '\0'));
    QTimer::singleShot(delayMs, Qt::PreciseTimer, this, [this, seq]() {
        if (pollState_ != PollState::WaitReply || !isOpen() || pollQueue_.isEmpty() || pollQueue_.first().seq != seq) return;
        const Op &h = pollQueue_.first();
        if (h.write) {
            double w = 0;
            if (!tracker_.status().awake) { pollState_ = PollState::Gap; stepTimer_->start(kGuardAfterFbMs); return; }
            if (h.fn != 0x30 && (!powerNow(&w) || w > kHotMaxWatts)) {
                endPoll(powerNow(&w) ? "over 20 W on the line" : "power not known");
                return;
            }
            if (carrierRefusal(h.fn == 0x30)) { endPoll("the carrier changed before the step was sent"); return; }
        }
        qCInfo(logWebServer).noquote() << "MFJ-998:" << h.label << (h.write ? "(on the air) -" : h.readback ? "read-back (on the air) -" : "read (on the air) -")
                                       << h.frame.toHex(' ').toUpper();
        sendHeadFrame();
    });
}

// The head op's frame now, and its reply timeout from now.
// The frame goes 30-80 ms after the wake, never into bytes still arriving
// (a power report's tail, handoff 1). Past 80 ms the window is gone: the
// tuner's FB, then a fresh wake (nothing was sent).
void Mfj998Connection::sendFrameWhenQuiet(quint64 seq)
{
    if (pollState_ != PollState::WaitReply || !isOpen() || pollQueue_.isEmpty() || pollQueue_.first().seq != seq) return;
    const qint64 now = clock_.elapsed();
    const qint64 sinceWake = wakeSentMs_ < 0 ? 0 : now - wakeSentMs_;
    if (now - lastAnyRxMs_ < kRxQuietMs || decoder_.midRecord()) {
        if (sinceWake + kRxQuietMs < kFrameWindowMs) {
            QTimer::singleShot(kRxQuietMs, Qt::PreciseTimer, this, [this, seq]() { sendFrameWhenQuiet(seq); });
            return;
        }
        Op &op = pollQueue_.first();
        ++op.seq;
        if (++op.wakeAborts > kWakeAbortRetries) { endPoll("bytes from the tuner filled the send window"); return; }
        qCInfo(logWebServer).noquote() << "MFJ-998: the tuner was still sending 80 ms after the wake - waking it again";
        pollState_ = PollState::WaitSleep;
        stepTimer_->start(kNoFbFallbackMs);
        return;
    }
    sendHeadFrame();
}

void Mfj998Connection::sendHeadFrame()
{
    if (pollQueue_.isEmpty() || !isOpen()) return;
    Op &op = pollQueue_.first();
    op.sent = true;
    if (op.field >= 0) { op.gen = fieldGen_[op.field]; op.session = session_; }
    rfRecordLogged_ = false;
    if (op.write && !op.hot)
        qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "-" << op.frame.toHex(' ').toUpper();
    lastTxMs_ = clock_.elapsed(); tx(op.frame);
    stepTimer_->start(replyTimeoutMs(op));
}

bool Mfj998Connection::gateHead()
{
    if (!pollQueue_.isEmpty() && pollQueue_.first().gate) {
        // The one 05 01 of a bypass / restore: sent only if the reads just
        // made agree; otherwise nothing is sent.
        const Mfj998::Status &st = tracker_.status();
        const int group = pollQueue_.first().group;
        // Fresh 0 W before the toggle (handoff rule 1): a no-power report
        // under 1.5 s old, nothing with power - or with bad digits - in the
        // last 1.2 s. The tuner skips reports on some wakes: older than
        // 0.9 s, 10 43 is read again (twice at most) and its report counted.
        const qint64 nowMs = clock_.elapsed();
        auto within = [nowMs](qint64 t, int ms) { return t >= 0 && nowMs - t < ms; };
        if (within(poweredRecordMs_, kNoRfBeforeToggleMs) || within(invalidRecordMs_, kNoRfBeforeToggleMs)) {
            endPoll(within(invalidRecordMs_, kNoRfBeforeToggleMs) ? "power unknown (bad report)" : "power on the line");
            return false;
        }
        const qint64 zeroAge = zeroRecordMs_ < 0 ? std::numeric_limits<qint64>::max() : nowMs - zeroRecordMs_;
        Op &g = pollQueue_.first();
        if (zeroAge > kZeroPowerRereadMs && g.freshReads < 2) {
            ++g.freshReads;
            Op r = readOp(Mfj998::Query::Network);
            r.group = g.group; r.label = g.label;
            qCInfo(logWebServer).noquote() << "MFJ-998:" << g.label << "- no 0 W report for"
                                           << (zeroRecordMs_ < 0 ? QStringLiteral("ever") : QStringLiteral("%1 ms").arg(zeroAge))
                                           << "- reading 10 43 again for a fresh one";
            pollQueue_.prepend(r);
            return true;
        }
        if (zeroAge > kZeroPowerMaxAgeMs) {
            endPoll("no 0 W report in the last 1.5 s");
            return false;
        }
        if (st.cSteps < 0 || st.lStepCount < 0 || st.cSide < 0 || !st.antennaSel || st.network < 0) {
            endPoll("steps / side / antenna / network not read");
            return false;
        }
        if (group == 3) {
            if (st.network != 1 || (st.flagsKnown && !(st.flags & 0x10))) { endPoll("not engaged - 05 01 would engage"); return false; }
            if (st.cSteps == 0 && st.lStepCount == 0) { endPoll("already L 0 / C 0"); return false; }
            nativeTaking_ = NativeSnap();
            nativeTaking_.c = st.cSteps; nativeTaking_.l = st.lStepCount; nativeTaking_.side = st.cSide;
            nativeTaking_.ant = st.antennaSel; nativeTaking_.flags = st.flagsKnown ? st.flags : -1;
            nativeTaking_.cPf = st.capPf; nativeTaking_.lH = st.indUh < 0 ? -1 : int(std::lround(st.indUh * 100));
            qCInfo(logWebServer).noquote() << QStringLiteral("MFJ-998: bypass (05 01) snapshot C %1 / L %2 steps, C side %3, ANT %4, flags %5")
                .arg(st.cSteps).arg(st.lStepCount).arg(st.cSide ? "antenna" : "transmitter").arg(st.antennaSel)
                .arg(st.flagsKnown ? QString::number(st.flags, 16).rightJustified(2, QLatin1Char('0')).toUpper() : QStringLiteral("?"));
        } else {
            const NativeSnap &s = nativeSnap_;
            // Sent only into a bypass read just now: into an engaged
            // network the same toggle would bypass it.
            const char *why = st.network != 0 || (st.flagsKnown && (st.flags & 0x10)) ? "not bypassed"
                            : st.cSteps != 0 || st.lStepCount != 0 ? "C / L not 0"
                            : s.valid && st.cSide != s.side ? "C side differs from the snapshot"
                            : s.valid && st.antennaSel != s.ant ? "antenna differs from the snapshot" : nullptr;
            if (why) { invalidateNative(QString::fromLatin1(why)); endPoll(why); return false; }
            nativeTarget_ = s;
            nativeSnap_.valid = false;   // one attempt: used up whatever the result
        }
        nativeReply_ = -1;
        return true;
    }
    if (pollQueue_.isEmpty() || !pollQueue_.first().saveSteps) return true;
    // BYPASS: keep the steps and side read just before it, or send nothing.
    const Mfj998::Status &st = tracker_.status();
    if (st.cSteps < 0 || st.lStepCount < 0 || st.cSide < 0) {
        endPoll("C / L steps not read");
        return false;
    }
    if (st.cSteps == 0 && st.lStepCount == 0) {
        // Already bypassed: keeping 0 / 0 would lose the setting RESTORE needs.
        endPoll("already L 0 / C 0 - the kept setting is unchanged");
        return false;
    }
    savedC_ = st.cSteps; savedL_ = st.lStepCount; savedSide_ = st.cSide;
    storeSaved();
    qCInfo(logWebServer).noquote() << QStringLiteral("MFJ-998: bypass keeps C %1 steps, L %2 steps, C side %3")
        .arg(savedC_).arg(savedL_).arg(savedSide_ ? "antenna" : "transmitter");
    pollQueue_.first().saveSteps = false;
    return true;
}

void Mfj998Connection::chainNext()
{
    // The FB came first (state Gap / next wake already running): the usual way.
    if (pollState_ != PollState::WaitSleep || pollQueue_.isEmpty() || !isOpen()) return;
    if (tracker_.status().awake) { endPoll("transmitting / RF on the line"); return; }
    if (!gateHead()) return;
    Op &op = pollQueue_.first();
    op.sent = true;
    if (op.field >= 0) { op.gen = fieldGen_[op.field]; op.session = session_; }
    op.chained = true;
    op.seq = ++opSeq_;
    chainSentMs_ = clock_.elapsed();
    if (op.write)
        qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "(same wake) -" << op.frame.toHex(' ').toUpper();
    pollState_ = PollState::WaitReply;
    lastTxMs_ = clock_.elapsed(); tx(op.frame);
    stepTimer_->start(200);       // replies came in 30-60 ms
}

void Mfj998Connection::pollTimeout()
{
    switch (pollState_) {
    case PollState::WaitWake:
        endPoll("no FA after the wake byte");
        break;
    case PollState::WaitReply:
        // A BYPASS frame sent in the same wake got no answer: the tuner went
        // to sleep around it. Once more, with a wake - unless our frame woke
        // it (FA since), then the frame alone. Reads and 05 00 are safe twice.
        if (!pollQueue_.isEmpty() && pollQueue_.first().chained && !pollQueue_.first().chainRetried && isOpen()) {
            Op &op = pollQueue_.first();
            op.chainRetried = true;
            op.chained = false;
            qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "- no answer in the same wake, sent again"
                                           << op.frame.toHex(' ').toUpper();
            if (lastWakeMs_ > chainSentMs_) {
                lastTxMs_ = clock_.elapsed(); tx(op.frame);
                stepTimer_->start(replyTimeoutMs(op));
            } else {
                pollState_ = PollState::Gap;
                stepTimer_->start(50);
            }
            break;
        }
        // A read with no reply (it got lost, or the tuner was busy): reads
        // are safe to repeat, so once more after the tuner's FB and a fresh
        // wake - or, on the air, at its next report.
        if (!pollQueue_.isEmpty() && !pollQueue_.first().write && pollQueue_.first().readRetries < kReadRetries && isOpen()
            && !(airWaitMs() != 0 && background(pollQueue_.first()))) {
            Op &op = pollQueue_.first();
            ++op.readRetries;
            op.sent = false;
            qCInfo(logWebServer).noquote() << "MFJ-998:" << (op.label.isEmpty() ? QString::fromLatin1(op.frame.mid(2, 2).toHex(' ').toUpper()) : op.label)
                                           << "- no answer, read again";
            pollState_ = PollState::WaitSleep;
            stepTimer_->start(kNoFbFallbackMs);
            break;
        }
        // A write is never sent again on its own (a step, a toggle, a tune,
        // STORE: a lost reply plus a resend would act twice; v0.7 handoff):
        // the read-back that follows says what happened, and an uncertain
        // result stays uncertain.
        if (!pollQueue_.isEmpty() && pollQueue_.first().write) {
            const Op op = pollQueue_.takeFirst();
            qCInfo(logWebServer).noquote() << "MFJ-998:" << op.label << "- no reply";
            lockControls(op.label + QStringLiteral(" got no reply"));
            if (!pollQueue_.isEmpty() && pollQueue_.first().readback) pollQueue_.first().afterNoReply = true;
            if (pollQueue_.isEmpty() || !pollQueue_.first().readback)
                commandResult(op.label, QStringLiteral("sent, no reply - not known whether it was done"), false);
            pollState_ = PollState::WaitSleep;
            stepTimer_->start(kNoFbFallbackMs);
            break;
        }
        if (!pollQueue_.isEmpty() && pollQueue_.first().field >= 0 && !pollQueue_.first().write)
            staleFields_ |= 1u << pollQueue_.first().field;   // the last good value stays shown, marked old
        endPoll("no reply");
        break;
    case PollState::WaitRecord:
        // Keyed and no report: the tuner is silent while it tunes, and its
        // "tune started" can be missed (2026-12-22 00:08:05: three reads went
        // into a 24 s tune). Nothing is sent without a fresh report; the
        // tune's end or the unkey reads it.
        if (!tracker_.status().awake) pollStep();
        else if (clock_.elapsed() - recordWaitFromMs_ < kRecordSilenceMs) stepTimer_->start(kRecordWaitMs);
        else endPoll("no power reports while keyed - the tuner may be tuning");
        break;
    case PollState::RadioFb:   radioCommandWake(); break;    // no FB seen: asleep by now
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
    // No FA at this rate and the tuner has not answered at it on this
    // connection: try the next rate (a wake byte only), all of them once
    // before NO ANSWER.
    if (why && qstrcmp(why, "no FA after the wake byte") == 0 && !baudLocked_
        && !tracker_.status().awake && nextBaud()) {
        if (++baudTried_ < int(std::size(Mfj998::kBauds))) {
            invalidate(kAllFields, "next rate", 300, false);
            publish();
            return;
        }
        baudTried_ = 0;
    }
    if (why && (qstrcmp(why, "no FA after the wake byte") == 0 || qstrcmp(why, "no reply") == 0)
        && !tracker_.status().awake && !noAnswer_ && lastAnswerMs_ >= 0 && ++silentRounds_ < 2) {
        // It answered before: one missed wake byte is the tuner falling
        // asleep after an over, not a tuner that is off. NO ANSWER when the
        // next round (2 s later) fails too.
    } else if (why && (qstrcmp(why, "no FA after the wake byte") == 0 || qstrcmp(why, "no reply") == 0)
        && !tracker_.status().awake && !noAnswer_) {
        // The port is open but the tuner said nothing: off, or not listening
        // (after function 31 it ignored every wake for 15 minutes while the
        // page showed IDLE). Shown as NO ANSWER; checked every 10 s.
        noAnswer_ = true;
        periodicTimer_->setInterval(10000);
        if (readsEnabled_) periodicTimer_->start();
        qCInfo(logWebServer).noquote() << "MFJ-998: the tuner is not answering - checking every 10 s";
    }
    if (why) {
        if (++pollFailures_ == 1 || pollFailures_ % 10 == 0)
            qCInfo(logWebServer).noquote() << "MFJ-998: L/C read stopped -" << why
                                           << QStringLiteral("(%1 in a row)").arg(pollFailures_);
    } else {
        pollFailures_ = 0;
        silentRounds_ = 0;
        // A later round read the tuner whole: the lock after an unanswered
        // write ends (the read is the confirmation the handoff asks for).
        if (!lockReason_.isEmpty() && roundId_ != lockRound_ && roundFull_) {
            qCInfo(logWebServer).noquote() << "MFJ-998: controls unlocked - the tuner was read again";
            lockReason_.clear();
        }
    }
    publish();
    // Locked in this round: a full read of its own confirms the state.
    roundFull_ = false;
    if (!lockReason_.isEmpty() && roundId_ == lockRound_) invalidate(kAllFields, "confirm after a lost write", 300, false);
    if (tunePending_) sendTune();     // a TUNE pressed during the reads: the line is free now
    if (pollState_ != PollState::Idle || !pendingFields_) return;
    // Work left: marked during the round, or not read because the round
    // stopped. RF, a tune or a refusal: the sleep / tune end brings it back
    // (startPoll waits for them). A failed read: once more after 2 s, then
    // only on the next event or the 60 s check - never straight into a
    // late reply.
    const bool failed = why && (qstrcmp(why, "no reply") == 0 || qstrcmp(why, "no FA after the wake byte") == 0
                                || qstrcmp(why, "unexpected bytes") == 0 || qstrcmp(why, "the tuner slept before the frame") == 0
                                || qstrcmp(why, "bytes from the tuner filled the send window") == 0);
    if (!failed) { armPump(); return; }
    ++refreshStats_.failed;
    if (bgRetries_++ == 0) {
        ++refreshStats_.retries;
        urgentDueMs_ = clock_.elapsed() + kBgRetryMs;
        trailDueMs_ = -1;
        armPump();
    }
}

// Write replies: a step count of more than one can take the relays a while
// (an L reply came 3 s late in the 2026-12-18 sub-code scan).
int Mfj998Connection::replyTimeoutMs(const Op &op) const
{
    if (radioLink_) return (!op.hot && op.write && (op.fn == 0x02 || op.fn == 0x03 || op.fn == 0x05) ? 3000 : kReplyTimeoutMs) + kRadioExtraMs;
    if (!op.write) return kReplyTimeoutMs;
    // On the air every step is one step: the usual 600 ms.
    return !op.hot && (op.fn == 0x02 || op.fn == 0x03 || op.fn == 0x05) ? 3000 : kReplyTimeoutMs;
}

// On the air the tuner is awake and no wake byte was sent before a frame -
// and the first command of every over got no reply and was not carried out
// (2026-12-18 03:33:38 L up, 03:34:15 L up, 03:35:36 C down; every later one
// in the same over answered; the first tune request of a carrier too,
// 2026-12-17 09:21 / 09:27). So the frame goes as in receive: 00 first, the
// frame 10 ms later.
void Mfj998Connection::sendOnAir(const QByteArray &frame, int delayMs)
{
    if (!isOpen()) return;
    if (radioLink_) delayMs = kRadioFrameAfterWakeMs;
    lastTxMs_ = clock_.elapsed(); tx(QByteArray(1, '\0'));
    QTimer::singleShot(delayMs, Qt::PreciseTimer, this, [this, frame]() { if (isOpen()) { lastTxMs_ = clock_.elapsed(); tx(frame); } });
}

bool Mfj998Connection::nextBaud()
{
    return false;     // one rate only (see open())
    if (baudPinned_ || !port_) return false;
    const auto *b = std::find(std::begin(Mfj998::kBauds), std::end(Mfj998::kBauds), baud_);
    const int next = (b == std::end(Mfj998::kBauds) || b + 1 == std::end(Mfj998::kBauds)) ? Mfj998::kBauds[0] : *(b + 1);
    qCInfo(logWebServer).noquote() << "MFJ-998: no answer at" << baud_ << "baud - trying" << next;
    baud_ = next;
    port_->setBaudRate(baud_);
    port_->clear();
    decoder_.reset();
    return true;
}

void Mfj998Connection::loadSaved()
{
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("tuner"));
    relayStepRestore_ = st.value(QStringLiteral("RelayStepRestore"), false).toBool();
    savedC_ = st.value(QStringLiteral("BypassCSteps"), -1).toInt();
    savedL_ = st.value(QStringLiteral("BypassLSteps"), -1).toInt();
    savedSide_ = st.value(QStringLiteral("BypassCSide"), -1).toInt();
    if (!relayStepRestore_ || savedC_ < 0 || savedL_ < 0 || savedSide_ < 0 || savedC_ > Mfj998::kStepCountMax
        || savedL_ > Mfj998::kStepCountMax)
        savedC_ = savedL_ = savedSide_ = -1;
    bypassRef_ = NativeSnap();
    bypassRef_.c = st.value(QStringLiteral("BypassRefC"), -1).toInt();
    bypassRef_.l = st.value(QStringLiteral("BypassRefL"), -1).toInt();
    bypassRef_.side = st.value(QStringLiteral("BypassRefSide"), -1).toInt();
    bypassRef_.ant = st.value(QStringLiteral("BypassRefAnt"), -1).toInt();
    if (bypassRef_.c < 0 || bypassRef_.l < 0 || bypassRef_.c > Mfj998::kStepCountMax || bypassRef_.l > Mfj998::kStepCountMax)
        bypassRef_ = NativeSnap();
}

void Mfj998Connection::storeBypassRef()
{
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("tuner"));
    for (const char *k : { "BypassRefC", "BypassRefL", "BypassRefSide", "BypassRefAnt" })
        if (bypassRef_.c < 0) st.remove(QLatin1String(k));
    if (bypassRef_.c < 0) return;
    st.setValue(QStringLiteral("BypassRefC"), bypassRef_.c);
    st.setValue(QStringLiteral("BypassRefL"), bypassRef_.l);
    st.setValue(QStringLiteral("BypassRefSide"), bypassRef_.side);
    st.setValue(QStringLiteral("BypassRefAnt"), bypassRef_.ant);
}

// A RESTORE brought the network back: is it the setting the tuner had
// before the bypass? Compared once; said on the page until the next tune.
void Mfj998Connection::noteRestored()
{
    const Mfj998::Status &st = tracker_.status();
    const NativeSnap r = bypassRef_;
    bypassRef_ = NativeSnap();
    storeBypassRef();
    restoreDiff_.clear();
    if (r.c < 0 || st.network != 1 || st.cSteps < 0 || st.lStepCount < 0) return;
    if (st.cSteps == r.c && st.lStepCount == r.l && (r.side < 0 || st.cSide == r.side) && (r.ant <= 0 || st.antennaSel == r.ant)) return;
    const auto show = [](int c, int l, int side, int ant) {
        return QStringLiteral("C %1 pF / L %2 uH, C on the %3 side, ANT %4").arg(int(c * 15.5))
            .arg(Mfj998::lHundredths(l) / 100.0, 0, 'f', 2).arg(side ? "antenna" : "transmitter").arg(ant);
    };
    restoreDiff_ = QStringLiteral("now %1 - before the bypass %2").arg(show(st.cSteps, st.lStepCount, st.cSide, st.antennaSel),
                                                                    show(r.c, r.l, r.side, r.ant));
    qCInfo(logWebServer).noquote() << "MFJ-998: RESTORE brought back another setting -" << restoreDiff_;
}

void Mfj998Connection::storeSaved()
{
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("tuner"));
    if (savedC_ < 0) {
        st.remove(QStringLiteral("BypassCSteps"));
        st.remove(QStringLiteral("BypassLSteps"));
        st.remove(QStringLiteral("BypassCSide"));
    } else {
        st.setValue(QStringLiteral("BypassCSteps"), savedC_);
        st.setValue(QStringLiteral("BypassLSteps"), savedL_);
        st.setValue(QStringLiteral("BypassCSide"), savedSide_);
    }
}

bool Mfj998Connection::requestBypass(QString *reason)
{
    return relayStepRestore_ ? requestBypassRelay(reason) : requestNativeBypass(reason);
}

bool Mfj998Connection::requestRestore(QString *reason)
{
    return relayStepRestore_ ? requestRestoreRelay(reason) : requestNativeRestore(reason);
}

// BYPASS with 05 01. Reads first (steps, side, antenna, network); the gate
// checks them and keeps them; one 05 01; read-backs. No retries.
bool Mfj998Connection::requestNativeBypass(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    if (controlsLocked()) return refuse("locked");
    if (powerUnknown()) return refuse("powerunknown");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (rfRecent()) return refuse("rf");
    if (st.capPf < 0 || st.indUh < 0) return refuse("lcunknown");
    // 05 01 is a toggle: from bypass it would engage. Never sent unless the
    // tuner reads engaged (checked again at the gate).
    // Pressed while a RESTORE is being sent or read back: it goes after that,
    // once. L / C still read 0 then, so the network read decides.
    bool restoring = false;
    for (const Op &op : pollQueue_) {
        if (op.group == 4) restoring = true;
        else if (op.write) return refuse("busy");
    }
    if (!restoring && (st.network == 0 || (st.network < 0 && st.capPf == 0 && std::lround(st.indUh * 100) == 0)))
        return refuse("bypassed");
    const QString label = QStringLiteral("bypass (05 01)");
    QVector<Op> ops;
    for (Mfj998::Query q : { Mfj998::Query::CSteps, Mfj998::Query::LSteps, Mfj998::Query::CSide,
                             Mfj998::Query::Antenna, Mfj998::Query::Network }) {
        Op r = readOp(q);
        r.group = 3; r.label = label;
        ops.append(r);
    }
    Op w;
    w.frame = Mfj998::controlCommand(Mfj998::Control::NativeToggle, 0);
    w.fn = 0x05; w.sub = 0x01; w.write = true; w.group = 3; w.label = label; w.gate = true;
    ops.append(w);
    Op rn = readOp(Mfj998::Query::Network);
    rn.readback = true; rn.group = 3; rn.label = label; rn.expect = 0; rn.before = 1;
    Op rc = readOp(Mfj998::Query::CSteps);
    rc.readback = true; rc.group = 3; rc.label = label; rc.expect = 0;
    Op rl = readOp(Mfj998::Query::LSteps);
    rl.readback = true; rl.group = 3; rl.label = label; rl.expect = 0; rl.summary = true;
    ops << rn << rc << rl << readOp(Mfj998::Query::Capacitance) << readOp(Mfj998::Query::Inductance);
    commandResult(label, QStringLiteral("sending"), true);
    if (restoring) { pollQueue_ += ops; return true; }
    enqueue(ops);
    return true;
}

// RESTORE with 05 01: only after this session's verified 05 01 bypass, with
// nothing since that could change what the tuner holds. Re-reads network,
// steps, side and antenna; the gate compares them; one 05 01; read-backs
// compared with the snapshot. One attempt: the eligibility is used up.
bool Mfj998Connection::requestNativeRestore(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    if (controlsLocked()) return refuse("locked");
    if (powerUnknown()) return refuse("powerunknown");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (rfRecent()) return refuse("rf");
    if (st.network == 1) return refuse("notbypass");
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    // RESTORE is the tuner's own toggle: the tuner keeps its last setting
    // and brings it back itself. What FlexWeb read before the bypass (when
    // it still has it: lost at a restart, a reconnect, a band change) only
    // checks the result.
    NativeSnap s = nativeSnap_;
    if (!s.valid) { s = NativeSnap(); s.c = s.l = s.side = s.ant = -1; }
    const QString label = s.valid ? QStringLiteral("restore (05 01) C %1 / L %2 steps").arg(s.c).arg(s.l)
                                  : QStringLiteral("restore (05 01)");
    QVector<Op> ops;
    for (Mfj998::Query q : { Mfj998::Query::Network, Mfj998::Query::CSteps, Mfj998::Query::LSteps,
                             Mfj998::Query::CSide, Mfj998::Query::Antenna }) {
        Op r = readOp(q);
        r.group = 4; r.label = label;
        ops.append(r);
    }
    Op w;
    w.frame = Mfj998::controlCommand(Mfj998::Control::NativeToggle, 0);
    w.fn = 0x05; w.sub = 0x01; w.write = true; w.group = 4; w.label = label; w.gate = true;
    ops.append(w);
    auto rb = [&](Mfj998::Query q, int expect, int before, bool summary) {
        Op r = readOp(q);
        r.readback = true; r.group = 4; r.label = label; r.expect = expect; r.before = before; r.summary = summary;
        ops.append(r);
    };
    rb(Mfj998::Query::Network, 1, 0, false);
    rb(Mfj998::Query::CSteps, s.c, 0, false);
    rb(Mfj998::Query::LSteps, s.l, 0, false);
    rb(Mfj998::Query::CSide, s.side, -1, false);
    rb(Mfj998::Query::Antenna, s.ant, -1, true);
    ops << readOp(Mfj998::Query::Capacitance) << readOp(Mfj998::Query::Inductance);
    commandResult(label, QStringLiteral("sending"), true);
    enqueue(ops);
    return true;
}

bool Mfj998Connection::requestBypassRelay(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (rfRecent()) return refuse("rf");
    if (st.capPf < 0 || st.indUh < 0) return refuse("lcunknown");
    // Already L 0 / C 0: nothing to keep, and keeping zeros would lose the
    // setting a restore needs.
    if (st.capPf == 0 && std::lround(st.indUh * 100) == 0) return refuse("bypassed");
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    const QString label = QStringLiteral("bypass");
    QVector<Op> ops;
    for (Mfj998::Query q : { Mfj998::Query::CSteps, Mfj998::Query::LSteps, Mfj998::Query::CSide }) {
        Op r = readOp(q);
        r.group = 1; r.label = label; r.chain = true;
        ops.append(r);
    }
    Op w;
    w.frame = Mfj998::controlCommand(Mfj998::Control::Bypass, 0);
    w.fn = 0x05; w.sub = 0x00; w.write = true; w.group = 1; w.label = label;
    w.saveSteps = true;
    w.chain = true;
    ops.append(w);
    Op rc = readOp(Mfj998::Query::Capacitance);
    rc.readback = true; rc.group = 1; rc.label = label; rc.expect = 0; rc.before = st.capPf;
    Op rl = readOp(Mfj998::Query::Inductance);
    rl.readback = true; rl.group = 1; rl.label = label; rl.expect = 0;
    rl.before = int(std::lround(st.indUh * 100)); rl.summary = true;
    Op rs = readOp(Mfj998::Query::CSide);          // for the page's C SIDE tile
    rc.chain = rl.chain = rs.chain = true;
    rs.group = 1; rs.label = label;
    ops.append(rc);
    ops.append(rl);
    ops.append(rs);
    commandResult(label, QStringLiteral("sending"), true);
    enqueue(ops);
    return true;
}

bool Mfj998Connection::requestRestoreRelay(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (rfRecent()) return refuse("rf");
    if (savedC_ < 0) return refuse("nosaved");
    if (st.capPf < 0 || st.indUh < 0) return refuse("lcunknown");
    // The steps are relative: from anything but L 0 / C 0 they would land
    // somewhere else.
    if (st.capPf != 0 || std::lround(st.indUh * 100) != 0) return refuse("notbypass");
    for (const Op &op : pollQueue_) if (op.write) return refuse("busy");
    const QString label = QStringLiteral("restore C %1 / L %2 steps").arg(savedC_).arg(savedL_);
    QVector<Op> ops;
    auto step = [&](Mfj998::Control c, int n) {
        Op w;
        w.frame = Mfj998::controlCommand(c, n);
        w.fn = quint8(w.frame[2]); w.sub = quint8(w.frame[3]);
        w.write = true; w.group = 2; w.label = label;
        ops.append(w);
    };
    if (savedC_ > 0) step(Mfj998::Control::CUp, savedC_);
    if (savedL_ > 0) step(Mfj998::Control::LUp, savedL_);
    Op side = readOp(Mfj998::Query::CSide);
    side.group = 2; side.label = label; side.sideTarget = savedSide_;
    ops.append(side);
    Op rc = readOp(Mfj998::Query::CSteps);
    rc.readback = true; rc.group = 2; rc.label = label; rc.expect = savedC_; rc.before = 0;
    Op rl = readOp(Mfj998::Query::LSteps);
    rl.readback = true; rl.group = 2; rl.label = label; rl.expect = savedL_; rl.before = 0; rl.summary = true;
    ops.append(rc);
    ops.append(rl);
    // pF / uH for the page.
    ops.append(readOp(Mfj998::Query::Capacitance));
    ops.append(readOp(Mfj998::Query::Inductance));
    commandResult(label, QStringLiteral("sending"), true);
    enqueue(ops);
    return true;
}

// The last read-back of a bypass / restore: one line for the whole result.
void Mfj998Connection::finishGroup(const Op &op)
{
    const Mfj998::Status &st = tracker_.status();
    auto replyText = [this]() {
        return nativeReply_ == -1 ? QStringLiteral("no reply") : nativeReply_ == -2 ? QStringLiteral("another frame")
             : QString::number(nativeReply_, 16).rightJustified(2, QLatin1Char('0')).toUpper() + QStringLiteral("00");
    };
    if ((op.group == 3 || op.group == 4) && nativeReply_ == -2)
        lockControls(op.label + QStringLiteral(" got an unexpected reply"));
    if (op.group == 3) {
        const bool ok = nativeReply_ == 0 && st.network == 0 && st.cSteps == 0 && st.lStepCount == 0;
        if (ok) {
            nativeSnap_ = nativeTaking_; nativeSnap_.valid = true;
            bypassRef_ = nativeTaking_;
            storeBypassRef();
            restoreDiff_.clear();
        }
        const NativeSnap &s = nativeTaking_;
        commandResult(op.label, ok ? QStringLiteral("ok: bypassed (reply 0000); RESTORE kept for this session: C %1 / L %2 steps, C side %3, ANT %4")
                                         .arg(s.c).arg(s.l).arg(s.side ? "antenna" : "transmitter").arg(s.ant)
                                   : QStringLiteral("check: reply %1, network %2, C %3 / L %4 steps - RESTORE not offered")
                                         .arg(replyText()).arg(st.network).arg(st.cSteps).arg(st.lStepCount), ok);
        return;
    }
    if (op.group == 4) {
        const NativeSnap &s = nativeTarget_;
        noteRestored();
        if (!s.valid) {
            // Nothing of ours to compare with: the tuner's own last setting.
            const bool on = nativeReply_ == 1 && st.network == 1;
            commandResult(op.label, on ? QStringLiteral("ok: restored (reply 0100), the tuner's own last setting: C %1 / L %2 steps, C side %3, ANT %4")
                                             .arg(st.cSteps).arg(st.lStepCount).arg(st.cSide ? "antenna" : "transmitter").arg(st.antennaSel)
                                       : QStringLiteral("check: reply %1, network %2, C %3 / L %4 steps. Not retried.")
                                             .arg(replyText()).arg(st.network).arg(st.cSteps).arg(st.lStepCount), on);
            return;
        }
        const bool ok = nativeReply_ == 1 && st.network == 1 && st.cSteps == s.c && st.lStepCount == s.l
                        && st.cSide == s.side && st.antennaSel == s.ant;
        commandResult(op.label, ok ? QStringLiteral("ok: restored (reply 0100), C %1 / L %2 steps, C side %3, ANT %4 match the snapshot")
                                         .arg(st.cSteps).arg(st.lStepCount).arg(st.cSide ? "antenna" : "transmitter").arg(st.antennaSel)
                                   : QStringLiteral("check: reply %1, network %2, C %3 / L %4 steps, side %5, ANT %6 - snapshot C %7 / L %8, side %9, ANT %10. Not retried.")
                                         .arg(replyText()).arg(st.network).arg(st.cSteps).arg(st.lStepCount).arg(st.cSide)
                                         .arg(st.antennaSel).arg(s.c).arg(s.l).arg(s.side).arg(s.ant), ok);
        return;
    }
    if (op.group == 1) {
        const bool ok = st.capPf == 0 && st.indUh >= 0 && std::lround(st.indUh * 100) == 0;
        commandResult(op.label, ok ? QStringLiteral("ok: L 0 / C 0 (kept C %1 / L %2 steps, C side %3)")
                                         .arg(savedC_).arg(savedL_).arg(savedSide_ ? "antenna" : "transmitter")
                                   : QStringLiteral("check: C %1 pF, L %2 uH after 05 00").arg(st.capPf)
                                         .arg(st.indUh, 0, 'f', 2), ok);
    } else if (op.group == 2) {
        const bool ok = st.cSteps == savedC_ && st.lStepCount == savedL_ && st.cSide == savedSide_;
        commandResult(op.label, ok ? QStringLiteral("ok: C %1 / L %2 steps, C side %3")
                                         .arg(st.cSteps).arg(st.lStepCount).arg(st.cSide ? "antenna" : "transmitter")
                                   : QStringLiteral("check: reads C %1 / L %2 steps, side %3 - kept C %4 / L %5, side %6")
                                         .arg(st.cSteps).arg(st.lStepCount).arg(st.cSide).arg(savedC_).arg(savedL_).arg(savedSide_), ok);
    }
}

bool Mfj998Connection::requestTune(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!tuneAllowed_) return refuse("disabled");
    if (!isOpen()) return refuse("offline");
    if (!tracker_.status().rfConfirmed) return refuse("norf");        // the tuner tunes only with RF
    if (tracker_.status().tuning) return refuse("tuning");
    if (controlsLocked()) return refuse("locked");
    if (powerUnknown()) return refuse("powerunknown");
    if (const char *why = tuneRefusal()) return refuse(why);
    if (tunePending_) return refuse("busy");
    // An operator's command in progress is not cut short; background reads
    // are (a key-down read round would otherwise refuse every TUNE pressed
    // in the first second of a carrier).
    for (const Op &op : pollQueue_)
        if (op.write || op.readback) return refuse("busy");
    const qint64 now = clock_.elapsed();
    if (lastTuneRequestMs_ && now - lastTuneRequestMs_ < 3000) return refuse("busy");
    lastTuneRequestMs_ = now;
    if (pollState_ != PollState::Idle) {
        // The reads not yet on the line are dropped; one in flight gets its
        // answer (or its timeout) first, then the guard, then the tune.
        for (int i = pollQueue_.size() - 1; i >= 0; --i)
            if (!pollQueue_[i].sent) pollQueue_.removeAt(i);
        tunePending_ = true;
        if (pollState_ == PollState::WaitRecord) endPoll(nullptr);   // nothing in flight
        return true;
    }
    sendTune();
    return true;
}

void Mfj998Connection::sendTune()
{
    tunePending_ = false;
    const QByteArray cmd = Mfj998::tuneCommand();
    // Checked again: it may have waited behind a read.
    if (const char *why = tuneRefusal()) {
        qCInfo(logWebServer).noquote() << "MFJ-998: tune request not sent -" << why;
        return;
    }
    qCInfo(logWebServer).noquote() << "MFJ-998: tune request" << cmd.toHex(' ').toUpper();
    // Once: a second tune request could restart or end the tune the first
    // one began (v0.7 handoff: no automatic retry of a tune). The page shows
    // whether "tune started" came; the operator presses again if not.
    operatorTuneEpoch_ = rfEpoch_;
    sendOnAir(cmd, kHotWriteDelayMs);
}

bool Mfj998Connection::requestTelemetry(int config, QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!controlAllowed_) return refuse("nocontrol");
    // Front panel only (integration handoff, register 1116): never written.
    if (config >= 0) return refuse("frontpanel");
    if (!telemetryTested(config)) return refuse("untested");
    if (!isOpen()) return refuse("offline");
    const Mfj998::Status &st = tracker_.status();
    if (st.tuning) return refuse("tuning");
    if (rfRecent()) return refuse("rf");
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
    // The operator's choice: one write and its read-back (never written on
    // its own by the read cycle).
    Op w;
    w.frame = Mfj998::autoStatusCommand(quint8(config >> 8), quint8(config));
    w.fn = 0x21; w.sub = 0x16; w.write = true; w.label = label;
    Op r = readOp(Mfj998::Query::AutoStatus);
    r.readback = true; r.label = label; r.expect = config; r.before = st.autoStatus;
    commandResult(label, QStringLiteral("sending"), true);
    enqueue({ w, r });
    return true;
}

void Mfj998Connection::setDiagnostic(bool on)
{
    if (diag_ == on) return;
    diag_ = on;
    diagPrevRecMs_ = -1;
    qCInfo(logWebServer).noquote() << "MFJ-998 diag:" << (on ? "on" : "off")
        << QStringLiteral("(auto-status %1)").arg(cfgHex(telemetryTarget_));
    publish();
}

QJsonObject Mfj998Connection::snapshot() const
{
    Mfj998::Status st = tracker_.status();
    const bool held = overOpen_ && !st.rfConfirmed;    // a pause inside an over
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
    if (pending_.n > 0) {                // powered reports not (yet) confirmed as RF
        QJsonObject p = overJson(pending_);
        p["agoMs"] = double(clock_.elapsed() - pendingLastMs_);
        o["unconfirmed"] = p;
    }
    o["telemetryTarget"] = QString::number(telemetryTarget_, 16).rightJustified(4, QLatin1Char('0'));
    if (diag_) o["diag"] = true;
    o["connected"] = isOpen();
    o["port"] = radioLink_ ? QStringLiteral("Radio USB port") : portName_;
    // Answering = the tuner replied to us (FA to our wake, or a reply), not
    // just an open port.
    o["answering"] = isOpen() && lastAnswerMs_ >= 0 && !noAnswer_;
    o["noAnswer"] = isOpen() && noAnswer_;
    if (lastAnswerMs_ >= 0) o["answerAgoMs"] = double(clock_.elapsed() - lastAnswerMs_);
    o["tuneAllowed"] = tuneAllowed_;
    o["readsEnabled"] = readsEnabled_;
    o["controlAllowed"] = controlAllowed_;
    if (!lockReason_.isEmpty()) o["locked"] = lockReason_;
    if (powerUnknown()) o["powerUnknown"] = true;
    // Our tune command is 06 01 01 00, the bytes of an AUTO start: a start
    // within 3 s of a TUNE sent from here is ours.
    if (st.tuning && lastTuneRequestMs_ > 0 && st.tuneStartMs >= lastTuneRequestMs_
        && st.tuneStartMs - lastTuneRequestMs_ < 3000)
        o["tuneBy"] = QStringLiteral("flexweb");
    {
        const char *tw = tuneRefusal();
        o["tuneReady"] = tw == nullptr;
        if (tw) o["tuneWhy"] = QString::fromLatin1(tw);
    }
    if (overRatedMs_ >= 0 && clock_.elapsed() - overRatedMs_ < 5000) o["overRated"] = true;
    if (overpowerBypass_) o["overpowerBypassW"] = overpowerW_;
    {
        // What is waiting to be read and what failed (old values still shown).
        QJsonArray pend, stale;
        for (int i = 0; i < kFieldCount; ++i) {
            if (pendingFields_ & (1u << i)) pend.append(QString::fromLatin1(fieldName(i)));
            if (staleFields_ & (1u << i)) stale.append(QString::fromLatin1(fieldName(i)));
        }
        if (!pend.isEmpty()) o["pending"] = pend;
        if (!stale.isEmpty()) o["stale"] = stale;
        const RefreshStats &r = refreshStats_;
        QJsonObject rs;
        rs["events"] = r.events; rs["rounds"] = r.rounds; rs["reads"] = r.reads; rs["cleared"] = r.cleared;
        rs["superseded"] = r.superseded; rs["failed"] = r.failed; rs["retries"] = r.retries; rs["queueMax"] = r.queueMax;
        if (r.lcAfterFbMs >= 0) rs["lcAfterFbMs"] = double(r.lcAfterFbMs);
        o["refresh"] = rs;
    }
    if (!lastCommand_.isEmpty()) {
        QJsonObject c = lastCommand_;
        c["agoMs"] = double(clock_.elapsed()) - c["atMs"].toDouble();
        c.remove("atMs");
        // The pages get plain words; the log keeps the frames and steps.
        static const QRegularExpression codes(QStringLiteral(" \\([0-9A-F]{2} [0-9A-F]{2}\\)"));
        c["what"] = c["what"].toString().remove(codes);
        const QString res = c["result"].toString();
        if (res.startsWith(QLatin1String("ok: bypassed"))) { c["what"] = "BYPASS"; c["result"] = "done - RESTORE brings the match back"; }
        else if (res.startsWith(QLatin1String("ok: restored"))) { c["what"] = "RESTORE"; c["result"] = "done - the match is back"; }
        o["lastCommand"] = c;
    }
    if (!relayStepRestore_ && nativeSnap_.valid) {
        const NativeSnap &s = nativeSnap_;
        QJsonObject b;
        b["native"] = true;
        b["cSteps"] = s.c;
        b["lSteps"] = s.l;
        b["cSide"] = s.side ? QStringLiteral("ant") : QStringLiteral("tx");
        b["antenna"] = s.ant;
        if (s.cPf >= 0) b["cPf"] = s.cPf;
        if (s.lH >= 0) b["lUh"] = s.lH / 100.0;
        o["bypassSaved"] = b;
    }
    if (!restoreDiff_.isEmpty()) o["restoreDiffers"] = restoreDiff_;
    o["restoreMode"] = relayStepRestore_ ? QStringLiteral("relay") : QStringLiteral("native");
    if (relayStepRestore_ && savedC_ >= 0) {
        QJsonObject b;
        b["cSteps"] = savedC_;
        b["lSteps"] = savedL_;
        b["cSide"] = savedSide_ ? QStringLiteral("ant") : QStringLiteral("tx");
        b["cPf"] = int(savedC_ * 15.5);   // as the tuner reads it (41 steps = 635 pF)
        b["lUh"] = Mfj998::lHundredths(savedL_) / 100.0;
        o["bypassSaved"] = b;
    }
    if (!isOpen() && !lastError_.isEmpty()) o["error"] = lastError_;
    return o;
}

void Mfj998Connection::markAnswer()
{
    const bool first = lastAnswerMs_ < 0;
    lastAnswerMs_ = clock_.elapsed();
    if (first && !noAnswer_) { publish(); return; }   // CONNECTED at the first FA
    if (!noAnswer_) return;
    noAnswer_ = false;
    periodicTimer_->setInterval(60000);
    qCInfo(logWebServer).noquote() << "MFJ-998: the tuner is answering again";
    publish();
}

void Mfj998Connection::publish()
{
    emit statusChanged(snapshot());
}
