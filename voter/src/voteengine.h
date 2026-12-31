// The standalone voter's engine: the receivers, the tuning and the vote.
// It owns one RxVoter and one RemoteRx per receiver in the vote - the same
// classes FlexWeb uses (src/rxvoter.cpp, src/remoterx.cpp), compiled from
// where they are. There is no radio here: frequency, mode and filter are
// set by the user, nothing transmits, and the "home" receiver (GOOD ENOUGH,
// the tone / tuning reference) is one the user picks, or none.
#pragma once

#include "rxnr.h"
#include "rxsource.h"
#include "rxvoter.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QSettings>
#include <QVector>
#include <memory>

class QTimer;
class QThread;
class NrWorker;

class VoteEngine : public QObject
{
    Q_OBJECT
public:
    static constexpr int kRate = 24000;     // audio out, Hz, int16 mono
    static constexpr int kMaxMembers = 8;
    static constexpr int kMaxFavourites = 200;
    static constexpr int kTrimMax = 15;     // TRIM, dB either way

    explicit VoteEngine(QObject *parent = nullptr);
    void setDirectory(class Directory *d);
    ~VoteEngine() override;

    // Receivers are contacted only while someone listens.
    void setListening(bool on);
    bool listening() const { return listening_; }

    QJsonObject configJson() const;         // receivers, tuning, settings (no passwords)
    QJsonObject statusJson() const;         // the vote now, ~4 Hz
    // One command from the page; the answer is empty or {error:"..."}.
    QJsonObject command(const QJsonObject &c);
    QNetworkAccessManager *network() const { return nam_; }

signals:
    void audio(QByteArray pcm);             // voted audio, kRate
    void configChanged();
    void status(QJsonObject s);

private:
    struct Member {
        QString id, name, kind;
        RxSource *rx = nullptr;
        RemoteRx::State lastState = RemoteRx::Idle;
        qint64 retunedAt = 0;
        qint64 notListeningSince = 0;
        bool isAuto = false;
        float sDb = -999.f;
        bool sDbm = false;
        // what was last logged
        float logStall = 0.f, logSlow = 0.f, slowMs = 0.f;
        qint64 slowSince = 0;
        bool logOther = false;
        uint32_t logLate = 0, logRealign = 0, logRestart = 0, logLost = 0;
    };
    std::unique_ptr<QSettings> store() const;
    QList<RemoteRx::Receiver> receivers() const;
    QJsonArray favourites() const;       // [{name, url, kind, password}], kept apart from the receivers in the list
    bool readReceiver(const QString &id, RemoteRx::Receiver &r) const;
    QStringList memberIds() const;
    RemoteRxProto::Tune tune() const;
    void start();
    void stop();
    void syncMembers();
    void retune();
    void applySettings();
    int indexOf(const RxSource *rx) const;
    void autoStep();
    bool addSaved(RemoteRx::Receiver r, bool isAuto, QString *error);
    void removeSaved(const QString &id);
    void push(int member, const QByteArray &pcm);
    void tick();
    void watchdog(int n);
    void slowUpdate();
    void logVote();
    QString nameOf(int i) const;
    void loadNr();
    void saveNr();
    void sendOut(const QByteArray &pcm);

    QNetworkAccessManager *nam_ = nullptr;
    bool listening_ = false;
    std::unique_ptr<RxVoter> voter_;
    QVector<Member> members_;
    QTimer *pace_ = nullptr;
    QTimer *statusTimer_ = nullptr;
    QTimer *tuneTimer_ = nullptr;
    QTimer *autoTimer_ = nullptr;
    class Directory *dir_ = nullptr;
    QHash<QString, qint64> autoDropped_;     // url -> not added again before
    QElapsedTimer clock_;
    qint64 pulled_ = 0;
    qint64 inAt_ = 0, zeroMs_ = 0, restartAt_ = 0, slowAt_ = 0, timingAt_ = 0;
    bool restarting_ = false;
    uint64_t loggedPick_ = ~uint64_t(0);
    bool loggedOver_ = false;
    QString hold_;
    QString tunedMode_;          // what the vote is listening to (newFrequency)
    qint64 tunedHz_ = 0;
    // Noise reduction after the vote (nrworker.h), on its own thread.
    QThread *nrThread_ = nullptr;
    NrWorker *nr_ = nullptr;
    rxNrConfig nrCfg_;
    bool nrUsed_ = false;
    QJsonObject nrState_;
};
