// See include/stationlink.h.
#include "stationlink.h"

StationLink::StationLink(QObject *parent) : QObject(parent), sock_(this)
{
    auto gone = [this]() {
        if (ended_) return;
        ended_ = true;
        if (lost) lost();
    };
    connect(&sock_, &QLocalSocket::readyRead, this, [this]() {
        buf_ += sock_.readAll();
        station::takeLines(buf_, [this](const QJsonObject &o) { if (message) message(o); });
    });
    connect(&sock_, &QLocalSocket::disconnected, this, gone);
    connect(&sock_, &QLocalSocket::stateChanged, this, [this, gone](QLocalSocket::LocalSocketState s) {
        if (s == QLocalSocket::UnconnectedState) gone();     // never connected at all
    });
}

void StationLink::start(quint16 httpPort, quint16 restPort)
{
    sock_.connectToServer(qEnvironmentVariable("WFWEB_STATION"));
    send(QJsonObject{{"type", "hello"}, {"key", QString::fromLatin1(station::workerKey())},
                     {"radio", station::workerRadio()}, {"http", int(httpPort)}, {"rest", int(restPort)}});
}

void StationLink::send(const QJsonObject &o)
{
    if (ended_) return;
    sock_.write(station::line(o));
}
