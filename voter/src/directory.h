// The public receiver lists, checked and grouped.
//   KiwiSDR, OpenWebRX   https://www.receiverbook.de/map   (var receivers = [...] in the page)
//   Web-888              https://www.rx-888.com/api/devices
//   UberSDR              https://instances.ubersdr.org/api/instances
// A list says a receiver exists; whether it is up, has a free channel and
// covers a frequency comes from the list where it says so (Web-888,
// UberSDR) and else from one small request to the receiver itself (KiwiSDR
// /status, OpenWebRX /status.json) - never an audio connection. Each is
// asked at most every 6 h, a few at a time, nearest first, and the result
// is kept on disk. Several receivers of one site are one entry (a pool).
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QVector>

class QNetworkAccessManager;
class QTimer;

namespace DirectoryParse {
struct Entry {
    QString kind;            // kiwi, web888, uber, owrx
    QString name;
    QStringList urls;        // several = one site's receivers (a pool)
    QString site;            // station label on the list
    double lat = 0, lon = 0;
    bool hasPos = false;
    int users = -1, usersMax = -1;
    int snr = -1;
    QVector<QPair<double, double>> bands;   // Hz it covers; empty = not known yet
    QString status;          // "", up, down
    QString note;            // e.g. the daily limit, why it is down
    qint64 checkedAt = 0;    // ms epoch of the last answer or miss
    QString key() const { return kind + '|' + urls.value(0); }
    bool full() const { return usersMax > 0 && users >= usersMax; }
    bool covers(double hz) const;
    QJsonObject toJson() const;
    static Entry fromJson(const QJsonObject &o);
};
// The country a position is in, by its nearest city (GeoNames table in the
// resources); "" when the table is missing. Near a border it can be wrong.
QString countryAt(double lat, double lon);
QVector<Entry> parseReceiverbook(const QByteArray &html);
QVector<Entry> parseRx888(const QByteArray &json);
QVector<Entry> parseUber(const QByteArray &json);
// One answer from the receiver itself, merged into e.
void applyKiwiStatus(Entry &e, const QByteArray &body);
void applyOwrxStatus(Entry &e, const QByteArray &json);
// Receivers of one site become one entry: the same host on several ports,
// or the same name once its numbering ("(2)", "-3", "2 of 3") is taken off
// at the same place. KiwiSDR and Web-888 only, at most 8 each.
QVector<Entry> groupSites(QVector<Entry> in);
QString siteName(const QString &label);
bool gridToLatLon(const QString &grid, double &lat, double &lon);
double distanceKm(double lat1, double lon1, double lat2, double lon2);
}

class Directory : public QObject
{
    Q_OBJECT
public:
    Directory(QNetworkAccessManager *nam, const QString &cacheFile, QObject *parent = nullptr);
    void setHome(const QString &grid);
    void setActive(bool on);                 // lists and checks run only while a page is open
    void refreshNow();
    // What the page shows: filtered, nearest first.
    QJsonObject query(const QJsonObject &q) const;
    // For the automatic mode: receivers up, with a channel free, covering hz, best first.
    QVector<DirectoryParse::Entry> candidates(double hz, int max) const;
    // The vote learned something the lists do not say (it refused this program, and why).
    void noteRefusal(const QString &url, const QString &why);
    QString refusal(const QString &url) const;
    int size() const { return entries_.size(); }
    void setEntries(const QVector<DirectoryParse::Entry> &e) { entries_ = e; emit changed(); }   // tests

signals:
    void changed();

private:
    void fetchLists();
    void listDone(const QString &source, const QVector<DirectoryParse::Entry> &got, bool ok);
    void pump();
    void probe(int i);
    void save() const;
    void load();
    double distanceOf(const DirectoryParse::Entry &e) const;

    QNetworkAccessManager *nam_;
    QString cacheFile_;
    QVector<DirectoryParse::Entry> entries_;
    QHash<QString, QVector<DirectoryParse::Entry>> bySource_;
    QHash<QString, QPair<qint64, QString>> refused_;   // url -> until, why
    QSet<QString> inFlight_;
    QTimer *listTimer_, *pumpTimer_, *saveTimer_;
    bool active_ = false;
    bool haveHome_ = false;
    double homeLat_ = 0, homeLon_ = 0;
    qint64 listsAt_ = 0;
    QStringList listErrors_;
};
