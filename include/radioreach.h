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
//   smartlink, flex "auto" - not checked (no address to try).
// A probe that gets no answer is tried again 1 s later, and the radio is
// "down" only when that one gets none either: a radio across a VPN missed one
// probe in three, both of a remote station's radios at once, and showed
// "not answering" every 90 s while it was on and in use (punch list 95b).
// The Icom probes of one radio all go from one UDP socket (one source port)
// for as long as the checks run: a probe from a new port every 30 s went
// unanswered in bursts of over 5 s, four checks in ten, both radios at once,
// while ICMP over the same VPN lost nothing (794 of 794) - the path drops
// new UDP flows, not packets (punch list 95c).
// Only while a radio page is open (setActive).
// The radio connected right now is not probed while its link is up
// (linkUp says so): the link is the better check.
//
// No Q_OBJECT: lambdas only, Qt Core + Network.

#include <QObject>
#include <QString>
#include <QVector>
#include <QTimer>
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
    // an idle server sends nothing to the radios. Off forgets the results.
    void setActive(bool on);

    // "up", "down" or "" (not checked yet / cannot be checked); why: "no answer",
    // "refused", "no address" with "down".
    QString state(int i) const { return i >= 0 && i < state_.size() ? state_[i] : QString(); }
    QString why(int i) const { return i >= 0 && i < why_.size() ? why_[i] : QString(); }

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
};

#endif
