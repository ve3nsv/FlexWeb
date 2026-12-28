// Remote receiver as the receive antenna (punch list 103): a KiwiSDR /
// Web-888 or an UberSDR heard in place of the radio's own receiver. Lives on
// the web server's thread; audio out is int16 mono at the radio's rate, so it
// goes where the radio's receive audio goes.
#pragma once

#include "remoterxprotocol.h"

#include <QJsonObject>
#include <functional>
#include <QObject>
#include <QString>

class QNetworkAccessManager;
class QNetworkReply;
class QTimer;
class QWebSocket;
struct OpusDecoder;
struct SpeexResamplerState_;
typedef struct SpeexResamplerState_ SpeexResamplerState;

class RemoteRx : public QObject
{
    Q_OBJECT
public:
    struct Receiver {
        QString id;          // key in the saved list
        QString name;
        QString url;         // "http://host:8073", "https://host"; several = a pool
        QString password;
        QString kind;        // "kiwi", "web888", "uber"
    };
    enum State { Idle, Connecting, Listening, Waiting, Failed };

    explicit RemoteRx(QObject *parent = nullptr);
    ~RemoteRx() override;

    // Connect and keep connected (retrying) until stop().
    void start(const Receiver &r, const QString &callsign, int outRate,
               const RemoteRxProto::Tune &t, int cwPitch);
    void stop();
    void tune(const RemoteRxProto::Tune &t, int cwPitch);
    // While voting: how far this receiver's dial is moved off the radio's
    // (RF Hz, whatever the sideband), from the voter's tuning check. USB /
    // LSB only; back to 0 on another band.
    void setTuneOffset(int hz);
    int tuneOffset() const { return offsetHz_; }
    RemoteRxProto::Tune dialTune() const;   // what is sent: the radio's tuning plus the offset

    // How late what it delivers is against the PC's clock (ms, an UberSDR's
    // time stamps); -1 = not known (a KiwiSDR sends none).
    int lateMs() const { return lateMs_ < 0.0 ? -1 : int(lateMs_); }
    const Receiver &receiver() const { return rx_; }
    State state() const { return state_; }
    QString stateName() const;
    QString detail() const { return detail_; }
    QJsonObject statusJson() const;
    // Listening time this receiver still allows in its rolling 24 hours (UberSDR
    // /connection daily_time_remaining_secs, counted down while listening);
    // -1 = no limit or not known (a KiwiSDR does not say).
    int dailyLeftSecs() const;

    // Probe a link: what kind of receiver answers there, its name, location
    // and users. done() gets {ok, kind, url, name, location, users, usersMax,
    // error}. The reply is parented to ctx.
    static void probe(QNetworkAccessManager *nam, const QString &url, QObject *ctx,
                      std::function<void(QJsonObject)> done);

signals:
    void audio(QByteArray pcm);
    void stateChanged();
    void level(float db, bool dbm);    // dBm (Kiwi) or dBFS (UberSDR), ~5 Hz

private:
    void connectNow();
    void poolChoose(quint64 g, const QVector<RemoteRxProto::Info> &infos);
    void openLink(const RemoteRxProto::Link &l);
    static void probeOne(QNetworkAccessManager *nam, const RemoteRxProto::Link &l, QObject *ctx,
                         std::function<void(const RemoteRxProto::Info &, const QString &)> done);
    void openKiwi(const RemoteRxProto::Link &l);
    void openUber(const RemoteRxProto::Link &l);
    void onBinary(const QByteArray &b);
    void onText(const QString &t);
    void onKiwiMsg(const QByteArray &b);
    void sendKiwi(const QString &cmd);
    void sendTune();
    void deliver(const qint16 *pcm, int n, int rate);
    void setState(State s, const QString &detail);
    void retryLater(int ms, const QString &why);
    void closeSocket();
    static QWebSocket *newSocket(QObject *parent);
    void noteLevel(float db, bool dbm);

    Receiver rx_;
    QString callsign_;
    int outRate_ = 48000;
    RemoteRxProto::Tune tune_;
    int cwPitch_ = 600;
    int offsetHz_ = 0;
    bool wanted_ = false;
    State state_ = Idle;
    QString detail_;

    QNetworkAccessManager *nam_ = nullptr;
    QWebSocket *ws_ = nullptr;
    QTimer *keepalive_ = nullptr;
    QTimer *retry_ = nullptr;
    QTimer *noAudio_ = nullptr;
    bool fatal_ = false;          // bad password: no retry
    // A pool (several links, one site): the one in use, and until when each
    // is set aside after it refused, closed or went quiet.
    QList<RemoteRxProto::Link> links_;
    int cur_ = -1;
    QVector<qint64> avoidUntil_;
    QVector<bool> apiRefused_;    // per receiver: it turned this program away (too_busy=0)
    quint64 gen_ = 0;             // ignores a closed socket's late signals

    // Kiwi
    bool kiwiRateAcked_ = false;
    bool kiwiSetupSent_ = false;
    int kiwiRate_ = 12000;
    // UberSDR
    QString uberSession_;
    RemoteRxProto::UberOpusState uberOpus_;
    OpusDecoder *opus_ = nullptr;

    SpeexResamplerState *rs_ = nullptr;
    int rsIn_ = 0;
    double lateMs_ = -1.0;
    qint64 levelAt_ = 0;
    float levelDb_ = -999.0f;
    bool levelDbm_ = false;
    qint64 audioFrames_ = 0;
    qint64 dailyLeftS_ = -1;      // at dailyAt_ (or when listening stopped)
    qint64 dailyAt_ = 0;          // ms epoch listening started, 0 = not counting
};
