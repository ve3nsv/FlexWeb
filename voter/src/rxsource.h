// One receiver feeding the vote. KiwiSDR / Web-888 / UberSDR go through
// FlexWeb's RemoteRx unchanged (KiwiUberSource); OpenWebRX has a client of
// its own here (OwrxSource). Audio out is int16 mono at the rate given.
#pragma once

#include "remoterx.h"

#include <QElapsedTimer>

class RxSource : public QObject
{
    Q_OBJECT
public:
    using QObject::QObject;
    static RxSource *create(const QString &kind, QNetworkAccessManager *nam, QObject *parent);
    virtual void start(const RemoteRx::Receiver &r, const QString &callsign, int outRate,
                       const RemoteRxProto::Tune &t, int cwPitch) = 0;
    virtual void stop() = 0;
    virtual void tune(const RemoteRxProto::Tune &t, int cwPitch) = 0;
    virtual void setTuneOffset(int hz) = 0;
    virtual int tuneOffset() const = 0;
    virtual RemoteRxProto::Tune dialTune() const = 0;
    virtual RemoteRx::State state() const = 0;
    virtual QString detail() const = 0;     // why it waits or failed, in the receiver's words where it gives them
    virtual int dailyLeftSecs() const { return -1; }
    QString stateName() const;
signals:
    void audio(QByteArray pcm);
    void stateChanged();
    void level(float db, bool dbm);
};

class KiwiUberSource : public RxSource
{
    Q_OBJECT
public:
    explicit KiwiUberSource(QObject *parent);
    void start(const RemoteRx::Receiver &r, const QString &c, int rate, const RemoteRxProto::Tune &t, int p) override { rx_.start(r, c, rate, t, p); }
    void stop() override { rx_.stop(); }
    void tune(const RemoteRxProto::Tune &t, int p) override { rx_.tune(t, p); }
    void setTuneOffset(int hz) override { rx_.setTuneOffset(hz); }
    int tuneOffset() const override { return rx_.tuneOffset(); }
    RemoteRxProto::Tune dialTune() const override { return rx_.dialTune(); }
    RemoteRx::State state() const override { return rx_.state(); }
    QString detail() const override { return rx_.detail(); }
    int dailyLeftSecs() const override { return rx_.dailyLeftSecs(); }
private:
    RemoteRx rx_;
};

// IMA ADPCM as OpenWebRX sends it: "SYNC", the codec state (step index and
// predictor, int16 LE each), then 1001 data bytes, low nibble first.
class OwrxAdpcm
{
public:
    void reset() { *this = OwrxAdpcm(); }
    QVector<qint16> decode(const uchar *d, int n);
    static QByteArray encode(const QVector<qint16> &pcm, int &stepIndex, int &predictor, int &sinceSync);   // tests
private:
    qint16 nibble(int nb);
    int stepIndex_ = 0, predictor_ = 0, step_ = 0;
    int sync_ = 0, counter_ = 0, phase_ = 0, bufN_ = 0;
    uchar buf_[4] = {0, 0, 0, 0};
};

class QTimer;
class QWebSocket;
struct SpeexResamplerState_;

// OpenWebRX / OpenWebRX+. The receiver's SDR is shared by everyone on it and
// tuned to one band ("profile") at a time: this client never changes the
// profile - when the band in use does not cover the frequency it waits and
// says so. It reconnects slowly (OpenWebRX+ bans addresses that reconnect
// fast).
class OwrxSource : public RxSource
{
    Q_OBJECT
public:
    explicit OwrxSource(QObject *parent);
    ~OwrxSource() override;
    void start(const RemoteRx::Receiver &r, const QString &callsign, int outRate, const RemoteRxProto::Tune &t, int cwPitch) override;
    void stop() override;
    void tune(const RemoteRxProto::Tune &t, int cwPitch) override;
    void setTuneOffset(int hz) override { offsetHz_ = hz; sendTune(); }
    int tuneOffset() const override { return offsetHz_; }
    RemoteRxProto::Tune dialTune() const override;
    RemoteRx::State state() const override { return state_; }
    QString detail() const override { return detail_; }
    // The dspcontrol message for a tuning on a receiver centred at centerHz
    // with sampRate; empty when the frequency is outside what it covers now.
    static QByteArray tuneJson(const RemoteRxProto::Tune &t, int cwPitch, double centerHz, double sampRate);
private:
    void open();
    void closeSocket();
    void retryLater(int ms, const QString &why, bool failed = false);
    void setState(RemoteRx::State s, const QString &detail);
    void onText(const QString &t);
    void onBinary(const QByteArray &b);
    void sendTune();

    RemoteRx::Receiver rx_;
    int outRate_ = 24000, cwPitch_ = 600, offsetHz_ = 0;
    RemoteRxProto::Tune tune_;
    bool wanted_ = false, started_ = false, covered_ = false, adpcm_ = true;
    RemoteRx::State state_ = RemoteRx::Idle;
    QString detail_;
    QWebSocket *ws_ = nullptr;
    QTimer *retry_ = nullptr, *noAudio_ = nullptr;
    quint64 gen_ = 0;
    double center_ = 0, sampRate_ = 0;
    int audioRate_ = 12000;
    OwrxAdpcm codec_;
    SpeexResamplerState_ *rs_ = nullptr;
    qint64 levelAt_ = 0;
    int fails_ = 0;
};
