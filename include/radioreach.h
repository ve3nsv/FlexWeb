#ifndef RADIOREACH_H
#define RADIOREACH_H

// Punch list 95: is each radio of the RADIO menu answering on the network?
// Every 30 s, one probe per radio, in the radio's own protocol (no ICMP,
// which needs privileges on Windows and says nothing about the radio's
// control service):
//   icomlan  - an "Are you there" (0x03, 16 bytes) to the control port, sent
//              three times over 1.2 s; any "I am here" (0x04) within 3 s is
//              an answer. It opens no session: no login follows.
//   flex     - a TCP connect to the API port (4992) within 3 s, closed at once.
//   flex "auto" - its own discovery broadcast (UDP 4992, about one a second)
//              heard within 10 s, never a connection; the port is shared with
//              the commander's listener. Which Flex sent it cannot be told
//              from "auto", so any counts.
//   smartlink - the account's radio list, while the commander holds one
//              (setSmartLinkRadios); never a sign-in of our own.
// A probe that gets no answer is tried again 1 s later, and the radio is
// "down" only when that one gets none either: a radio across a VPN missed one
// probe in three, both of a remote station's radios at once, and showed
// "not answering" every 90 s while it was on and in use (punch list 95b).
// The Icom probes of one radio all go from one UDP socket (one source port)
// for as long as the checks run: a probe from a new port every 30 s went
// unanswered in bursts of over 5 s, four checks in ten, both radios at once,
// while ICMP over the same VPN lost nothing (794 of 794) - the path drops
// new UDP flows, not packets (punch list 95c).
// A radio that fails is checked again after 5 s, then 10 s, then with the
// others every 30 s.
// Only while a radio page is open (setActive); the sockets stay 60 s after
// the last page left, so a reload asks from the same UDP port, and a result
// older than one round is not shown again ("checking" until the next one).
// The radio connected right now is not probed while its link is up
// (linkUp says so): the link is the better check.
//
// No Q_OBJECT: lambdas only, Qt Core + Network.

#include <QObject>
#include <QString>
#include <QVector>
#include <QTimer>
#include <QStringList>
#include <QElapsedTimer>
#include <functional>

class RadioReach : public QObject {
public:
    struct Target {
        QString name;
        QString type;      // flex | smartlink | icomlan
        QString host;
        quint16 port = 0;
    };
    explicit RadioReach(QObject *parent = nullptr);

    // Keeps the results when the list is the same (a radio switch resends it).
    void setTargets(const QVector<Target> &targets);
    void setInterval(int ms) { timer_.setInterval(ms); }
    // Checks run only while a radio page is open (as the amp is polled):
    // an idle server sends nothing to the radios.
    void setActive(bool on);

    // The SmartLink radio list as the commander got it: one entry per radio,
    // "serial\nnickname"; known = false when it holds none (any more).
    void setSmartLinkRadios(bool known, const QStringList &radios);

    // "up", "down", "checking" (no fresh result yet) or "none" (cannot be
    // checked); why: "no answer", "refused", "no address", "not online" with "down".
    QString state(int i) const;
    QString why(int i) const { return state(i) == QLatin1String("down") ? why_[i] : QString(); }

    std::function<bool(int)> linkUp;      // index -> its link is up now
    std::function<void()> changed;        // a state changed

    void probeAll();

private:
    void probe(int i);
    void probeIcom(int i, quint64 gen);
    void probeFlex(int i, quint64 gen);
    void withAddress(int i, quint64 gen, std::function<void(const class QHostAddress &)> fn);
    void result(int i, quint64 gen, const QString &state, const QString &why);
    class QUdpSocket *icomSocket(int i);
    void dropSockets();
    void probeFlexAuto(int i, quint64 gen);
    void flexAutoListen();
    bool flexHeard() const { return flexHeardAt_ >= 0 && clock_.elapsed() - flexHeardAt_ < 10000; }
    static bool isFlexAuto(const Target &t);

    QVector<Target> targets_;
    QVector<QString> state_, why_;
    QVector<QString> logged_;            // the last state put in the log (kept while inactive)
    QVector<int> misses_;                // probes in a row without an answer
    QVector<quint64> gen_;               // per radio: a late answer to an old probe is ignored
    QVector<class QUdpSocket *> sock_;   // per Icom radio: its one probe socket
    QVector<quint64> pendGen_;           // per radio: the probe awaiting an "I am here" (0 = none)
    QVector<quint32> sentId_;            // per radio: our id in the probes (fixed, like a client's)
    quint64 nextGen_ = 1;
    bool active_ = false;
    QTimer timer_;
    QTimer linger_;                      // sockets kept after the last page left
    QTimer autoTimer_;                   // flex "auto": is the broadcast still coming
    QElapsedTimer clock_;
    QVector<qint64> at_;                 // when each result came (clock_ ms, -1 = none)
    QVector<int> fails_;                 // "down" results in a row: 5 s, 10 s, then 30 s
    class QUdpSocket *flexSock_ = nullptr;   // the discovery broadcast (UDP 4992)
    bool flexSockTried_ = false;         // the bind was tried (flexSock_ null = refused)
    qint64 flexSince_ = 0, flexHeardAt_ = -1;
    bool slKnown_ = false;
    QStringList slRadios_;
    // With no radio link holding a SmartLink session (the start screen, an
    // Icom in use), the check asks SmartLink for the account's radio list
    // itself: the stored sign-in, one session kept while a page is open.
    class smartLinkClient *ownSl_ = nullptr;
    bool ownKnown_ = false;
    QStringList ownRadios_;
    QTimer ownRetry_;
    void ownListUpdate();
    void ownListStop();
    void reprobeSmartLink();
};

#endif
