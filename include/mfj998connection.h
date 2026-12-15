#pragma once

// MFJ-998 IntelliTuner on a serial port (rear DB-9, 4800 8N1). Listens to
// what the tuner reports by itself and publishes it as a {type:"tuner"}
// snapshot. The only byte sequence it can ever write is the tune request
// (Mfj998::tuneCommand), and only when the operator has enabled it in the
// settings file ([Tuner] Mfj998AllowTune=true), the tuner is awake (RF on
// the line) and not already tuning. See mfj998protocol.h.

#include "mfj998protocol.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QString>

class QSerialPort;
class QTimer;

class Mfj998Connection : public QObject {
    Q_OBJECT
public:
    explicit Mfj998Connection(QObject *parent = nullptr);
    ~Mfj998Connection() override;

    void open(const QString &portName);
    void close();
    bool isOpen() const;
    QString portName() const { return portName_; }

    void setTuneAllowed(bool on) { tuneAllowed_ = on; }
    bool tuneAllowed() const { return tuneAllowed_; }

    // Sends FE FE 06 01 01 00 F8 FD once. Returns false with a reason
    // ("disabled", "offline", "norf", "tuning", "busy") when it does not.
    bool requestTune(QString *reason);

    // The current snapshot: decoded state plus connection fields.
    QJsonObject snapshot() const;

signals:
    void statusChanged(const QJsonObject &snapshot);
    void portError(const QString &message);

private:
    void onReadyRead();
    void tryOpen();
    void publish();

    QSerialPort *port_ = nullptr;
    QTimer *reopenTimer_ = nullptr;
    QTimer *tickTimer_ = nullptr;      // keeps the tune clock moving on the page
    QString portName_;
    QString lastError_;
    bool tuneAllowed_ = false;
    qint64 lastTuneRequestMs_ = 0;
    QElapsedTimer clock_;
    Mfj998::Decoder decoder_;
    Mfj998::Tracker tracker_;
};
