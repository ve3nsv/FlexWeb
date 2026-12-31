#include "directory.h"
#include <QtEndian>
#include <QFile>
#include <QHash>
#include <cmath>
#include "remoterxprotocol.h"

#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cmath>

Q_DECLARE_LOGGING_CATEGORY(logVoter)

using namespace DirectoryParse;

namespace {
const qint64 kRecheckMs = 6 * 3600 * 1000;     // a receiver is asked at most this often
const qint64 kListMs = 3600 * 1000;            // the lists are read again this often
const int kParallel = 4;
const int kProbeTimeoutMs = 8000;
const int kMaxBody = 4 * 1024 * 1024;
const char *kAgent = "flexweb-voter (receiver directory)";

QString cleanUrl(QString u)
{
    u = u.trimmed();
    while (u.endsWith('?') || u.endsWith('/')) u.chop(1);
    return u;
}
bool parseGps(const QString &s, double &lat, double &lon)
{
    static const QRegularExpression re(QStringLiteral("\\(?\\s*(-?\\d+(?:\\.\\d+)?)\\s*,\\s*(-?\\d+(?:\\.\\d+)?)"));
    const auto m = re.match(s);
    if (!m.hasMatch()) return false;
    lat = m.captured(1).toDouble();
    lon = m.captured(2).toDouble();
    return std::fabs(lat) <= 90 && std::fabs(lon) <= 180 && !(lat == 0 && lon == 0);
}
QVector<QPair<double, double>> parseBands(const QString &s)
{
    QVector<QPair<double, double>> out;        // "0-30000000" or "0-30000000,50000000-54000000"
    for (const QString &part : s.split(',', Qt::SkipEmptyParts)) {
        const QStringList ab = part.trimmed().split('-');
        if (ab.size() == 2 && ab[1].toDouble() > ab[0].toDouble()) out.append({ab[0].toDouble(), ab[1].toDouble()});
    }
    return out;
}
}

bool Entry::covers(double hz) const
{
    for (const auto &b : bands)
        if (hz >= b.first && hz <= b.second) return true;
    return false;
}

QString DirectoryParse::countryAt(double lat, double lon)
{
    struct City { qint16 lat, lon; char cc[2]; };
    static QVector<City> cities;
    static QHash<QByteArray, QString> names;
    static QHash<quint32, QString> seen;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        QFile f(QStringLiteral(":/voterdata/cities.bin"));
        if (f.open(QIODevice::ReadOnly)) {
            const QByteArray b = f.readAll();
            cities.reserve(b.size() / 6);
            for (int i = 0; i + 6 <= b.size(); i += 6) {
                const uchar *p = reinterpret_cast<const uchar *>(b.constData()) + i;
                cities.append({qFromLittleEndian<qint16>(p), qFromLittleEndian<qint16>(p + 2), {char(p[4]), char(p[5])}});
            }
        }
        QFile n(QStringLiteral(":/voterdata/countries.txt"));
        if (n.open(QIODevice::ReadOnly))
            for (const QByteArray &line : n.readAll().split('\n'))
                if (line.size() > 3) names.insert(line.left(2), QString::fromUtf8(line.mid(3)));
    }
    if (cities.isEmpty() || lat < -90 || lat > 90) return QString();
    const int la = qRound(lat * 100), lo = qRound(lon * 100);
    const quint32 key = quint32(la + 9000) << 16 | quint32(lo + 18000);
    const auto it = seen.constFind(key);
    if (it != seen.constEnd()) return *it;
    const double c = std::cos(lat * M_PI / 180.0);
    double best = 1e18;
    const City *at = nullptr;
    for (const City &ct : cities) {
        double dlo = std::abs(ct.lon - lo);
        if (dlo > 18000) dlo = 36000 - dlo;
        const double dla = ct.lat - la, d = dla * dla + dlo * c * dlo * c;
        if (d < best) { best = d; at = &ct; }
    }
    const QByteArray cc(at->cc, 2);
    const QString name = names.value(cc, QString::fromLatin1(cc));
    seen.insert(key, name);
    return name;
}

QJsonObject Entry::toJson() const
{
    QJsonObject o;
    o["kind"] = kind; o["name"] = name; o["site"] = site;
    o["urls"] = QJsonArray::fromStringList(urls);
    if (hasPos) { o["lat"] = lat; o["lon"] = lon; }
    if (users >= 0) o["users"] = users;
    if (usersMax >= 0) o["usersMax"] = usersMax;
    if (snr >= 0) o["snr"] = snr;
    QJsonArray bs;
    for (const auto &b : bands) bs.append(QJsonArray{b.first, b.second});
    if (!bs.isEmpty()) o["bands"] = bs;
    if (!status.isEmpty()) o["status"] = status;
    if (!note.isEmpty()) o["note"] = note;
    if (checkedAt) o["checkedAt"] = double(checkedAt);
    return o;
}

Entry Entry::fromJson(const QJsonObject &o)
{
    Entry e;
    e.kind = o["kind"].toString(); e.name = o["name"].toString(); e.site = o["site"].toString();
    for (const QJsonValue &v : o["urls"].toArray()) e.urls << v.toString();
    e.hasPos = o.contains("lat");
    e.lat = o["lat"].toDouble(); e.lon = o["lon"].toDouble();
    e.users = o["users"].toInt(-1); e.usersMax = o["usersMax"].toInt(-1); e.snr = o["snr"].toInt(-1);
    for (const QJsonValue &v : o["bands"].toArray()) e.bands.append({v.toArray()[0].toDouble(), v.toArray()[1].toDouble()});
    e.status = o["status"].toString(); e.note = o["note"].toString();
    e.checkedAt = qint64(o["checkedAt"].toDouble());
    return e;
}

QVector<Entry> DirectoryParse::parseReceiverbook(const QByteArray &html)
{
    QVector<Entry> out;
    const int at = html.indexOf("var receivers");
    const int from = at < 0 ? -1 : html.indexOf('[', at);
    if (from < 0) return out;
    // The array ends at the first "];" that closes it: find it by parsing.
    int end = html.indexOf("];\n", from);
    QJsonDocument doc;
    while (end > 0) {
        doc = QJsonDocument::fromJson(html.mid(from, end - from + 1));
        if (doc.isArray()) break;
        end = html.indexOf("];\n", end + 1);
    }
    for (const QJsonValue &sv : doc.array()) {
        const QJsonObject st = sv.toObject();
        const QJsonArray c = st["location"].toObject()["coordinates"].toArray();
        for (const QJsonValue &rv : st["receivers"].toArray()) {
            const QJsonObject r = rv.toObject();
            const QString type = r["type"].toString();
            Entry e;
            e.kind = type == QLatin1String("KiwiSDR") ? QStringLiteral("kiwi") : type == QLatin1String("OpenWebRX") ? QStringLiteral("owrx") : QString();
            const QString url = cleanUrl(r["url"].toString());
            if (e.kind.isEmpty() || !QUrl(url).isValid() || QUrl(url).host().isEmpty()) continue;
            e.urls << url;
            e.name = r["label"].toString().simplified().left(80);
            e.site = st["label"].toString().simplified().left(80);
            if (c.size() == 2) { e.lon = c[0].toDouble(); e.lat = c[1].toDouble(); e.hasPos = true; }
            out.append(e);
        }
    }
    return out;
}

QVector<Entry> DirectoryParse::parseRx888(const QByteArray &json)
{
    QVector<Entry> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(json).object()["devices"].toArray()) {
        const QJsonObject d = v.toObject();
        Entry e;
        e.kind = QStringLiteral("web888");
        const QString url = cleanUrl(d["url"].toString());
        if (!QUrl(url).isValid() || QUrl(url).host().isEmpty()) continue;
        e.urls << url;
        e.name = e.site = d["name"].toString().simplified().left(80);
        e.hasPos = parseGps(d["gps"].toString(), e.lat, e.lon);
        e.users = d["users"].toString().toInt();
        e.usersMax = d["max_users"].toString().toInt();
        const QStringList snr = d["snr"].toString().split(',');
        e.snr = snr.value(1, snr.value(0)).toInt();
        e.bands = parseBands(d["bands"].toString());
        const QString st = d["status"].toString().toLower();
        e.status = st == QLatin1String("active") ? QStringLiteral("up") : QStringLiteral("down");
        if (e.status == QLatin1String("down")) e.note = st == QLatin1String("inaccessible") ? QStringLiteral("its list says it cannot be reached") : QStringLiteral("offline");
        e.checkedAt = QDateTime::currentMSecsSinceEpoch();
        out.append(e);
    }
    return out;
}

QVector<Entry> DirectoryParse::parseUber(const QByteArray &json)
{
    QVector<Entry> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(json).object()["instances"].toArray()) {
        const QJsonObject d = v.toObject();
        Entry e;
        e.kind = QStringLiteral("uber");
        const QString url = cleanUrl(d["public_url"].toString());
        if (!QUrl(url).isValid() || QUrl(url).host().isEmpty()) continue;
        e.urls << url;
        const QString call = d["callsign"].toString().simplified();
        e.name = (call.isEmpty() ? d["name"].toString() : call + QStringLiteral(" - ") + d["location"].toString()).simplified().left(80);
        e.site = e.name;
        e.lat = d["latitude"].toDouble(); e.lon = d["longitude"].toDouble();
        e.hasPos = !(e.lat == 0 && e.lon == 0);
        e.usersMax = d["max_clients"].toInt(-1);
        if (e.usersMax >= 0) e.users = qMax(0, e.usersMax - d["available_clients"].toInt());
        e.snr = d["snr_1_8_30_mhz"].toInt(-1);
        const QJsonObject tr = d["tuning_range"].toObject();
        if (tr["max_frequency"].toDouble() > tr["min_frequency"].toDouble()) e.bands.append({tr["min_frequency"].toDouble(), tr["max_frequency"].toDouble()});
        e.status = d["is_online"].toBool() ? QStringLiteral("up") : QStringLiteral("down");
        QStringList notes;
        const int limit = d["max_session_time"].toInt();
        if (limit > 0) notes << QStringLiteral("session limit %1 min").arg(limit / 60);
        if (d["human_check"].toBool()) notes << QStringLiteral("asks visitors to prove they are human");
        if (d["approved_apps_only"].toBool() || d["bypassed_users_only"].toBool()) notes << QStringLiteral("approved users only");
        e.note = notes.join(QStringLiteral(", "));
        e.checkedAt = QDateTime::currentMSecsSinceEpoch();
        out.append(e);
    }
    return out;
}

void DirectoryParse::applyKiwiStatus(Entry &e, const QByteArray &body)
{
    const RemoteRxProto::Info info = RemoteRxProto::kiwiParseStatus(body, QByteArray());
    e.checkedAt = QDateTime::currentMSecsSinceEpoch();
    if (!info.ok) { e.status = QStringLiteral("down"); e.note = QStringLiteral("did not answer as a KiwiSDR"); return; }
    e.status = info.offline ? QStringLiteral("down") : QStringLiteral("up");
    e.note = info.offline ? QStringLiteral("its owner has it offline") : QString();
    e.users = info.users;
    e.usersMax = info.usersMax;
    e.snr = info.snr;
    for (const QByteArray &line : body.split('\n')) {
        const int eq = line.indexOf('=');
        if (eq < 0) continue;
        const QByteArray k = line.left(eq).trimmed();
        const QString v = QString::fromUtf8(line.mid(eq + 1)).trimmed();
        if (k == "bands") { const auto b = parseBands(v); if (!b.isEmpty()) e.bands = b; }
        else if (k == "gps" && !e.hasPos) e.hasPos = parseGps(v, e.lat, e.lon);
        else if (k == "ext_api" && v.toInt() == 0 && e.status == QLatin1String("up")) e.note = QStringLiteral("allows no outside programs");
    }
}

void DirectoryParse::applyOwrxStatus(Entry &e, const QByteArray &json)
{
    e.checkedAt = QDateTime::currentMSecsSinceEpoch();
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    if (!o.contains("sdrs")) { e.status = QStringLiteral("down"); e.note = QStringLiteral("did not answer as an OpenWebRX"); return; }
    e.status = QStringLiteral("up");
    e.usersMax = o["max_clients"].toInt(-1);
    e.bands.clear();
    for (const QJsonValue &s : o["sdrs"].toArray())
        for (const QJsonValue &p : s.toObject()["profiles"].toArray()) {
            const double c = p.toObject()["center_freq"].toDouble(), w = p.toObject()["sample_rate"].toDouble();
            if (c > 0 && w > 0) e.bands.append({c - w / 2, c + w / 2});
        }
    // Which of its bands is in use is the receiver's users' choice: it is
    // heard only while that band covers the frequency.
    e.note = QStringLiteral("shared receiver: heard only while its band in use covers the frequency");
}

QString DirectoryParse::siteName(const QString &label)
{
    QString s = label;
    static const QRegularExpression num(QStringLiteral("\\(\\s*(?:kiwi(?:sdr)?\\s*)?#?\\d+(?:\\s*of\\s*\\d+)?\\s*\\)|\\b\\d+\\s*of\\s*\\d+\\b|(?<=[A-Za-z])[-_ ]#?\\d{1,2}(?=\\s|$|[-,|])|#\\d+"),
                                        QRegularExpression::CaseInsensitiveOption);
    s.remove(num);
    static const QRegularExpression junk(QStringLiteral("[^A-Za-z0-9]+"));
    return s.replace(junk, QStringLiteral(" ")).simplified().toLower();
}

QVector<Entry> DirectoryParse::groupSites(QVector<Entry> in)
{
    QVector<Entry> out;
    QHash<QString, int> byHost, byName;
    for (const Entry &e : in) {
        if (e.kind != QLatin1String("kiwi") && e.kind != QLatin1String("web888")) { out.append(e); continue; }
        const QString host = QUrl(e.urls.value(0)).host().toLower();   // a KiwiSDR and a Web-888 of one host are one site too
        // The same name counts only at the same place (within ~2 km).
        const QString name = e.kind + '|' + siteName(e.name) + (e.hasPos ? QStringLiteral("|%1|%2").arg(std::lround(e.lat * 50)).arg(std::lround(e.lon * 50)) : QString());
        int at = byHost.value(host, -1);
        // By name only when the name is numbered ("K1VL (2)", "N1NTE-3"): a
        // plain shared name ("0-30 MHz SDR") is not one site.
        static const QRegularExpression junk(QStringLiteral("[^a-z0-9]+"));
        const bool numbered = siteName(e.name).size() >= 4 && siteName(e.name) != e.name.toLower().replace(junk, QStringLiteral(" ")).simplified();
        if (at < 0 && e.hasPos && numbered) at = byName.value(name, -1);
        if (at >= 0 && out[at].urls.size() < RemoteRxProto::kMaxPool) {
            Entry &g = out[at];
            if (!g.urls.contains(e.urls.value(0))) g.urls << e.urls.value(0);
            // A receiver still carrying the factory name does not name the site.
            if (g.name.contains(QLatin1String("Tauranga")) && !e.name.contains(QLatin1String("Tauranga"))) g.name = e.name;
            // The site as a whole: any receiver up is up, channels add up.
            if (e.status == QLatin1String("up")) { if (g.status != QLatin1String("up")) { g.status = "up"; g.note = e.note; g.users = g.usersMax = -1; } }
            if (e.status == QLatin1String("up") && e.usersMax > 0) { g.users = qMax(0, g.users) + qMax(0, e.users); g.usersMax = qMax(0, g.usersMax) + e.usersMax; }
            g.snr = qMax(g.snr, e.snr);
            if (g.bands.isEmpty()) g.bands = e.bands;
            g.checkedAt = qMax(g.checkedAt, e.checkedAt);
            byHost.insert(host, at);
            continue;
        }
        out.append(e);
        byHost.insert(host, out.size() - 1);
        byName.insert(name, out.size() - 1);
    }
    for (Entry &g : out)
        if (g.urls.size() > 1) {
            QString n = g.name;
            static const QRegularExpression num(QStringLiteral("\\s*\\(\\s*(?:kiwi(?:sdr)?\\s*)?#?\\d+(?:\\s*of\\s*\\d+)?\\s*\\)|(?<=[A-Za-z])-\\d{1,2}(?=\\s|$)"), QRegularExpression::CaseInsensitiveOption);
            g.name = n.remove(num).simplified();
        }
    return out;
}

bool DirectoryParse::gridToLatLon(const QString &grid, double &lat, double &lon)
{
    const QString g = grid.trimmed().toUpper();
    if (g.size() < 4 || g[0] < 'A' || g[0] > 'R' || g[1] < 'A' || g[1] > 'R' || !g[2].isDigit() || !g[3].isDigit()) return false;
    lon = (g[0].unicode() - 'A') * 20.0 - 180.0 + (g[2].unicode() - '0') * 2.0;
    lat = (g[1].unicode() - 'A') * 10.0 - 90.0 + (g[3].unicode() - '0') * 1.0;
    if (g.size() >= 6 && g[4] >= 'A' && g[4] <= 'X' && g[5] >= 'A' && g[5] <= 'X') {
        lon += (g[4].unicode() - 'A') * (2.0 / 24) + 1.0 / 24;
        lat += (g[5].unicode() - 'A') * (1.0 / 24) + 0.5 / 24;
    } else { lon += 1.0; lat += 0.5; }
    return true;
}

double DirectoryParse::distanceKm(double lat1, double lon1, double lat2, double lon2)
{
    const double r = M_PI / 180.0, dLat = (lat2 - lat1) * r, dLon = (lon2 - lon1) * r;
    const double a = std::sin(dLat / 2) * std::sin(dLat / 2) + std::cos(lat1 * r) * std::cos(lat2 * r) * std::sin(dLon / 2) * std::sin(dLon / 2);
    return 6371.0 * 2 * std::atan2(std::sqrt(a), std::sqrt(1 - a));
}

// ---- Directory ----

Directory::Directory(QNetworkAccessManager *nam, const QString &cacheFile, QObject *parent)
    : QObject(parent), nam_(nam), cacheFile_(cacheFile)
{
    listTimer_ = new QTimer(this);
    listTimer_->setInterval(60000);
    connect(listTimer_, &QTimer::timeout, this, [this]() {
        if (active_ && QDateTime::currentMSecsSinceEpoch() - listsAt_ > kListMs) fetchLists();
    });
    pumpTimer_ = new QTimer(this);
    pumpTimer_->setInterval(1500);            // a gentle pace: a few receivers a second at most
    connect(pumpTimer_, &QTimer::timeout, this, &Directory::pump);
    saveTimer_ = new QTimer(this);
    saveTimer_->setSingleShot(true);
    saveTimer_->setInterval(5000);
    connect(saveTimer_, &QTimer::timeout, this, &Directory::save);
    load();
}

void Directory::setHome(const QString &grid) { haveHome_ = gridToLatLon(grid, homeLat_, homeLon_); }

void Directory::setActive(bool on)
{
    if (on == active_) return;
    active_ = on;
    if (!on) { listTimer_->stop(); pumpTimer_->stop(); return; }
    listTimer_->start();
    pumpTimer_->start();
    if (QDateTime::currentMSecsSinceEpoch() - listsAt_ > kListMs) fetchLists();
}

void Directory::refreshNow() { fetchLists(); }

double Directory::distanceOf(const Entry &e) const
{
    return haveHome_ && e.hasPos ? distanceKm(homeLat_, homeLon_, e.lat, e.lon) : 1e9;
}

void Directory::fetchLists()
{
    listsAt_ = QDateTime::currentMSecsSinceEpoch();
    listErrors_.clear();
    struct Src { const char *name, *url; QVector<Entry> (*parse)(const QByteArray &); };
    static const Src srcs[] = {
        {"receiverbook.de (KiwiSDR, OpenWebRX)", "https://www.receiverbook.de/map", parseReceiverbook},
        {"rx-888.com (Web-888)", "https://www.rx-888.com/api/devices", parseRx888},
        {"ubersdr.org (UberSDR)", "https://instances.ubersdr.org/api/instances", parseUber},
    };
    for (const Src &s : srcs) {
        QNetworkRequest rq{QUrl(QString::fromLatin1(s.url))};
        rq.setHeader(QNetworkRequest::UserAgentHeader, kAgent);
        rq.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        rq.setTransferTimeout(30000);
        QNetworkReply *rep = nam_->get(rq);
        const QString name = QString::fromLatin1(s.name);
        const auto parse = s.parse;
        connect(rep, &QNetworkReply::finished, this, [this, rep, name, parse]() {
            rep->deleteLater();
            const QByteArray body = rep->error() == QNetworkReply::NoError ? rep->read(kMaxBody) : QByteArray();
            const QVector<Entry> got = parse(body);
            if (got.isEmpty()) {
                listErrors_ << name;
                qCWarning(logVoter).noquote() << "Receiver list not read:" << name << "-" << (rep->error() == QNetworkReply::NoError ? QStringLiteral("nothing usable in it") : rep->errorString());
            } else {
                qCInfo(logVoter).noquote() << QStringLiteral("Receiver list read: %1, %2 receivers").arg(name).arg(got.size());
            }
            listDone(name, got, !got.isEmpty());
        });
    }
}

void Directory::listDone(const QString &source, const QVector<Entry> &got, bool ok)
{
    if (ok) bySource_.insert(source, got);
    if (bySource_.isEmpty()) { emit changed(); return; }
    // What was learned from the receivers themselves is kept across a new list.
    QHash<QString, Entry> known;
    for (const Entry &e : entries_)
        for (const QString &u : e.urls) known.insert(e.kind + '|' + u, e);
    QVector<Entry> all;
    QSet<QString> seen;
    // A receiver on two lists is taken from the one that says more (Web-888's, UberSDR's).
    QVector<Entry> flat;
    for (const QVector<Entry> &list : bySource_) flat += list;
    std::stable_sort(flat.begin(), flat.end(), [](const Entry &a, const Entry &b) {
        const auto late = [](const Entry &e) { return e.kind == QLatin1String("kiwi") || e.kind == QLatin1String("owrx"); };
        return !late(a) && late(b);
    });
    QSet<QString> urls;
    for (Entry e : flat) {
            if (urls.contains(e.urls.value(0))) continue;
            urls.insert(e.urls.value(0));
            seen.insert(e.key());
            if (e.kind == QLatin1String("kiwi") || e.kind == QLatin1String("owrx")) {
                const auto it = known.constFind(e.key());
                if (it != known.constEnd() && it->urls.size() == 1) {
                    e.status = it->status; e.note = it->note; e.users = it->users; e.usersMax = it->usersMax;
                    e.snr = it->snr; e.bands = it->bands; e.checkedAt = it->checkedAt;
                    if (!e.hasPos && it->hasPos) { e.hasPos = true; e.lat = it->lat; e.lon = it->lon; }
                }
            }
            all.append(e);
        }
    // A source that failed this time keeps what it gave last time (the cache).
    for (const Entry &e : entries_) {
        bool sourceRead = false;
        for (auto it = bySource_.constBegin(); it != bySource_.constEnd(); ++it)
            for (const Entry &x : it.value()) if (x.kind == e.kind) { sourceRead = true; break; }
        if (!sourceRead && e.urls.size() == 1 && !seen.contains(e.key())) { all.append(e); seen.insert(e.key()); }
    }
    entries_ = all;                             // ungrouped; grouped when asked for
    saveTimer_->start();
    emit changed();
}

// The next few receivers that have not been asked lately, nearest first.
void Directory::pump()
{
    if (!active_ || inFlight_.size() >= kParallel) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    int best = -1;
    double bestD = 1e18;
    for (int i = 0; i < entries_.size(); ++i) {
        const Entry &e = entries_[i];
        if (e.kind != QLatin1String("kiwi") && e.kind != QLatin1String("owrx")) continue;
        if (inFlight_.contains(e.key())) continue;
        // One that did not answer is asked again after a day, not 6 h.
        if (e.checkedAt && now - e.checkedAt < (e.status == QLatin1String("down") ? 4 : 1) * kRecheckMs) continue;
        const double d = distanceOf(e);
        if (d < bestD) { bestD = d; best = i; }
    }
    if (best >= 0) probe(best);
}

void Directory::probe(int i)
{
    const Entry e = entries_[i];
    const QString key = e.key();
    inFlight_.insert(key);
    QUrl u(e.urls.value(0));
    QString path = u.path();
    if (!path.endsWith('/')) path += '/';
    u.setPath(path + (e.kind == QLatin1String("kiwi") ? QStringLiteral("status") : QStringLiteral("status.json")));
    QNetworkRequest rq(u);
    rq.setHeader(QNetworkRequest::UserAgentHeader, kAgent);
    rq.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    rq.setTransferTimeout(kProbeTimeoutMs);
    QNetworkReply *rep = nam_->get(rq);
    connect(rep, &QNetworkReply::finished, this, [this, rep, key]() {
        rep->deleteLater();
        inFlight_.remove(key);
        for (Entry &x : entries_) {
            if (x.key() != key) continue;
            if (rep->error() != QNetworkReply::NoError) {
                x.checkedAt = QDateTime::currentMSecsSinceEpoch();
                x.status = QStringLiteral("down");
                x.note = QStringLiteral("did not answer");
            } else if (x.kind == QLatin1String("kiwi")) {
                applyKiwiStatus(x, rep->read(65536));
            } else {
                applyOwrxStatus(x, rep->read(kMaxBody));
            }
            break;
        }
        saveTimer_->start();
        emit changed();
    });
}

void Directory::noteRefusal(const QString &url, const QString &why)
{
    const QString u = cleanUrl(url.section(' ', 0, 0));
    const auto was = refused_.value(u);
    refused_.insert(u, {QDateTime::currentMSecsSinceEpoch() + 2 * 3600 * 1000, why});
    if (was.second != why) emit changed();
}

QString Directory::refusal(const QString &url) const
{
    const auto it = refused_.constFind(cleanUrl(url.section(' ', 0, 0)));
    return it != refused_.constEnd() && it->first > QDateTime::currentMSecsSinceEpoch() ? it->second : QString();
}

QJsonObject Directory::query(const QJsonObject &q) const
{
    const double hz = q["hz"].toDouble();
    const bool covers = q["covers"].toBool(true), freeOnly = q["free"].toBool(), upOnly = q["up"].toBool(true);
    const QString text = q["text"].toString().trimmed().toLower();
    QSet<QString> kinds;
    for (const QJsonValue &k : q["kinds"].toArray()) kinds.insert(k.toString());
    const QString sort = q["sort"].toString();
    const int limit = qBound(1, q["limit"].toInt(60), 2000);
    // "only": the entries with one of these links, whatever the filters (the favourites).
    const auto bare = [](QString u) { u.remove(QRegularExpression("^https?://|/+$")); return u.toLower(); };
    QSet<QString> only;
    for (const QJsonValue &u : q["only"].toArray()) only.insert(bare(u.toString()));
    struct Row { Entry e; double d; QString country; };
    QVector<Row> rows;
    int total = 0, unchecked = 0;
    for (const Entry &e : groupSites(entries_)) {
        ++total;
        if (e.status.isEmpty()) ++unchecked;
        if (q.contains("only")) {
            for (const QString &u : e.urls)
                if (only.contains(bare(u))) { rows.append({e, distanceOf(e), e.hasPos ? countryAt(e.lat, e.lon) : QString()}); break; }
            continue;
        }
        if (!kinds.isEmpty() && !kinds.contains(e.kind)) continue;
        if (!text.isEmpty() && !e.name.toLower().contains(text) && !e.site.toLower().contains(text) && !e.urls.join(' ').toLower().contains(text)) continue;
        if (upOnly && e.status == QLatin1String("down")) continue;
        if (covers && hz > 0 && !e.bands.isEmpty() && !e.covers(hz)) continue;
        if (covers && hz > 0 && e.bands.isEmpty() && e.kind == QLatin1String("owrx")) continue;   // an OpenWebRX is VHF/UHF until it says otherwise
        if (freeOnly && (e.full() || e.status != QLatin1String("up"))) continue;
        rows.append({e, distanceOf(e), e.hasPos ? countryAt(e.lat, e.lon) : QString()});
    }
    // Nearest first; the other orders fall back on it among equals.
    std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.d < b.d; });
    if (sort == QLatin1String("snr"))          // best first, the ones that give none last
        std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.e.snr > b.e.snr; });
    else if (sort == QLatin1String("name"))
        std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
            // Leading signs and emoji do not count: "- DF5VL" sorts under D.
            const auto bare = [](const QString &n) {
                int i = 0;
                while (i < n.size() && !n[i].isLetterOrNumber()) ++i;
                return n.mid(i);
            };
            return bare(a.e.name).compare(bare(b.e.name), Qt::CaseInsensitive) < 0;
        });
    else if (sort == QLatin1String("country")) // position not known: last
        std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
            if (a.country.isEmpty() != b.country.isEmpty()) return b.country.isEmpty();
            return a.country.compare(b.country, Qt::CaseInsensitive) < 0;
        });
    QJsonArray arr;
    for (int i = 0; i < rows.size() && i < limit; ++i) {
        QJsonObject o = rows[i].e.toJson();
        if (rows[i].d < 1e8) o["km"] = std::round(rows[i].d);
        if (!rows[i].country.isEmpty()) o["country"] = rows[i].country;
        const QString why = refusal(rows[i].e.urls.value(0));
        if (!why.isEmpty()) o["refused"] = why;
        if (hz > 0 && !rows[i].e.bands.isEmpty()) o["covers"] = rows[i].e.covers(hz);
        arr.append(o);
    }
    QJsonObject o;
    o["type"] = "directory";
    if (q.contains("only")) o["only"] = true;
    o["rows"] = arr;
    o["matching"] = rows.size();
    o["total"] = total;
    o["unchecked"] = unchecked;
    o["checking"] = active_ && unchecked > 0;
    o["listsAt"] = double(listsAt_);
    o["listErrors"] = QJsonArray::fromStringList(listErrors_);
    o["haveHome"] = haveHome_;
    return o;
}

QVector<Entry> Directory::candidates(double hz, int max) const
{
    struct Row { Entry e; double score; };
    QVector<Row> rows;
    for (const Entry &e : groupSites(entries_)) {
        if (e.status != QLatin1String("up") || e.full() || !e.covers(hz)) continue;
        if (e.kind == QLatin1String("owrx")) continue;    // heard only by luck of its band in use: never added by itself
        if (!refusal(e.urls.value(0)).isEmpty()) continue;
        if (e.note.contains(QLatin1String("no outside programs")) || e.note.contains(QLatin1String("approved users")) || e.note.contains(QLatin1String("human"))) continue;
        // Near first (one hop on HF), a good site's SNR counts for some distance.
        const double d = distanceOf(e);
        rows.append({e, (d > 1e8 ? 3000.0 : d) - 40.0 * qMax(0, e.snr)});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.score < b.score; });
    QVector<Entry> out;
    for (int i = 0; i < rows.size() && i < max; ++i) out.append(rows[i].e);
    return out;
}

void Directory::save() const
{
    if (cacheFile_.isEmpty()) return;
    QJsonArray arr;
    for (const Entry &e : entries_) arr.append(e.toJson());
    QJsonObject o;
    o["listsAt"] = double(listsAt_);
    o["entries"] = arr;
    QSaveFile f(cacheFile_);
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Compact));
    f.commit();
}

void Directory::load()
{
    QFile f(cacheFile_);
    if (cacheFile_.isEmpty() || !f.open(QIODevice::ReadOnly)) return;
    const QJsonObject o = QJsonDocument::fromJson(f.readAll()).object();
    listsAt_ = qint64(o["listsAt"].toDouble());
    for (const QJsonValue &v : o["entries"].toArray()) {
        const Entry e = Entry::fromJson(v.toObject());
        if (!e.kind.isEmpty() && !e.urls.isEmpty()) entries_.append(e);
    }
}
