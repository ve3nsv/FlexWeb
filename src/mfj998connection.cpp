#include "mfj998connection.h"
#include "logcategories.h"

#include <QSerialPort>
#include <QTimer>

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
    portName_ = portName.trimmed();
    if (!portName_.isEmpty()) tryOpen();
}

void Mfj998Connection::close()
{
    reopenTimer_->stop();
    pollTimer_->stop();
    periodicTimer_->stop();
    stepTimer_->stop();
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
        const bool polling = pollState_ != PollState::Idle;
        if (polling) {
            using K = Mfj998::EventKind;
            if (e.kind == K::Record) {
                endPoll("RF on the line");
            } else if (e.kind == K::Wake && pollState_ == PollState::WaitWake) {
                // The frame 5 ms after FA, as the probe did (W9MDB: "sleep 3ms").
                pollState_ = PollState::WaitReply;
                stepTimer_->stop();
                QTimer::singleShot(5, this, [this]() {
                    if (pollState_ != PollState::WaitReply || !port_ || pollQueue_.isEmpty()) return;
                    port_->write(Mfj998::queryCommand(pollQueue_.first()));
                    stepTimer_->start(400);
                });
            } else if (e.kind == K::Frame && pollState_ == PollState::WaitReply
                       && !pollQueue_.isEmpty() && Mfj998::isReplyTo(e.bytes, pollQueue_.first())) {
                stepTimer_->stop();
                if (quint8(e.bytes[2]) == 0x00) {
                    qCInfo(logWebServer).noquote() << "MFJ-998: read refused -" << Mfj998::frameName(e.bytes);
                    endPoll("refused");
                } else {
                    pollQueue_.removeFirst();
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
            schedulePoll(3000);                       // an over or a tune ended: L/C may have moved
        }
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
    if (st.awake || st.tuning || transmitting_ || quiet < 1500) {
        schedulePoll(3000);                           // try again when it is quiet
        return;
    }
    pollQueue_ = { Mfj998::Query::Capacitance, Mfj998::Query::Inductance, Mfj998::Query::Antenna };
    tracker_.setPolling(true);
    pollStep();
}

void Mfj998Connection::pollStep()
{
    if (pollQueue_.isEmpty()) { endPoll(nullptr); return; }
    if (transmitting_ || tracker_.status().awake) { endPoll("transmitting"); return; }
    decoder_.reset();
    pollState_ = PollState::WaitWake;
    port_->write(QByteArray(1, '\0'));
    stepTimer_->start(200);
}

void Mfj998Connection::pollTimeout()
{
    switch (pollState_) {
    case PollState::WaitWake:  endPoll("no FA after the wake byte"); break;
    case PollState::WaitReply: endPoll("no reply"); break;
    case PollState::WaitSleep:                       // no FB seen: carry on after a gap
    case PollState::Gap:       pollStep(); break;
    case PollState::Idle: break;
    }
}

void Mfj998Connection::endPoll(const char *why)
{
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
    return true;
}

QJsonObject Mfj998Connection::snapshot() const
{
    QJsonObject o = Mfj998::toJson(tracker_.status(), clock_.elapsed());
    o["connected"] = isOpen();
    o["port"] = portName_;
    o["tuneAllowed"] = tuneAllowed_;
    o["readsEnabled"] = readsEnabled_;
    if (!isOpen() && !lastError_.isEmpty()) o["error"] = lastError_;
    return o;
}

void Mfj998Connection::publish()
{
    emit statusChanged(snapshot());
}
