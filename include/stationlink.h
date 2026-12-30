#ifndef STATIONLINK_H
#define STATIONLINK_H
// One operator, one radio: with several --radio profiles every radio has a
// FlexWeb process of its own (a worker), and a front process (StationFront)
// owns the web port and sends each browser to its radio's worker.
//
// The workers are this same program with the same command line, told apart by
// the environment: WFWEB_STATION (the front's local socket), WFWEB_STATION_KEY
// and WFWEB_STATION_RADIO (the profile's number from 0). Front and worker talk
// in JSON, one object per line; StationLink is the worker's end.
//
// Qt Core + Network, no Q_OBJECT.
#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QObject>
#include <QString>
#include <functional>

namespace station {
// Added by the front to a request it passes on; a worker takes no request
// without the key.
constexpr const char *kPeerHeader = "X-Flexweb-Peer";
constexpr const char *kKeyHeader = "X-Flexweb-Key";

inline bool isWorker() { return !qEnvironmentVariableIsEmpty("WFWEB_STATION"); }
inline int workerRadio() { return isWorker() ? qEnvironmentVariableIntValue("WFWEB_STATION_RADIO") : -1; }
inline QByteArray workerKey() { return qgetenv("WFWEB_STATION_KEY"); }

// Whole lines out of buf -> objects.
inline void takeLines(QByteArray &buf, const std::function<void(const QJsonObject &)> &fn)
{
    int nl;
    while ((nl = buf.indexOf('\n')) >= 0) {
        const QByteArray line = buf.left(nl);
        buf.remove(0, nl + 1);
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        if (!o.isEmpty()) fn(o);
    }
}
inline QByteArray line(const QJsonObject &o) { return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n'; }
}

class StationLink : public QObject
{
public:
    explicit StationLink(QObject *parent = nullptr);
    void start(quint16 httpPort, quint16 restPort);
    void send(const QJsonObject &o);
    std::function<void(const QJsonObject &)> message;
    std::function<void()> lost;         // the front is gone: this process has no reason to stay

private:
    QLocalSocket sock_;
    QByteArray buf_;
    bool ended_ = false;
};

#endif
