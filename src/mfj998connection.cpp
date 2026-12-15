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
            decoder_.reset();
            tracker_.reset();
            publish();
            reopenTimer_->start();
        }
    });
    publish();
}

void Mfj998Connection::onReadyRead()
{
    if (!port_) return;
    const QByteArray data = port_->readAll();
    const qint64 now = clock_.elapsed();
    bool changed = false;
    for (const Mfj998::Event &e : decoder_.feed(data)) {
        tracker_.apply(e, now);
        changed = true;
        if (e.kind == Mfj998::EventKind::Frame) {
            const QString name = Mfj998::frameName(e.bytes);
            qCInfo(logWebServer).noquote() << "MFJ-998:" << e.bytes.toHex(' ').toUpper()
                                           << (name.isEmpty() ? QStringLiteral("(unknown frame)") : name);
        } else if (e.kind == Mfj998::EventKind::BadFrame || e.kind == Mfj998::EventKind::Stray) {
            qCDebug(logWebServer).noquote() << "MFJ-998: unexpected bytes" << e.bytes.toHex(' ').toUpper();
        }
    }
    if (tracker_.status().tuning && !tickTimer_->isActive()) tickTimer_->start();
    if (changed) publish();
}

bool Mfj998Connection::requestTune(QString *reason)
{
    auto refuse = [reason](const char *r) { if (reason) *reason = QString::fromLatin1(r); return false; };
    if (!tuneAllowed_) return refuse("disabled");
    if (!isOpen()) return refuse("offline");
    if (!tracker_.status().awake) return refuse("norf");        // the tuner tunes only with RF
    if (tracker_.status().tuning) return refuse("tuning");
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
    if (!isOpen() && !lastError_.isEmpty()) o["error"] = lastError_;
    return o;
}

void Mfj998Connection::publish()
{
    emit statusChanged(snapshot());
}
