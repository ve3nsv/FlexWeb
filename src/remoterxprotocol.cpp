#include "remoterxprotocol.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStringList>
#include <QUrl>

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace RemoteRxProto {

Link parseLink(const QString &text)
{
    Link l;
    QString t = text.trimmed();
    if (t.isEmpty()) { l.error = QStringLiteral("no address"); return l; }
    const bool hadScheme = t.contains(QStringLiteral("://"));
    if (!hadScheme) t.prepend(QStringLiteral("http://"));
    const QUrl u(t, QUrl::TolerantMode);
    const QString scheme = u.scheme().toLower();
    if (!u.isValid() || u.host().isEmpty()) { l.error = QStringLiteral("not a web address"); return l; }
    if (scheme == QLatin1String("https") || scheme == QLatin1String("wss")) l.tls = true;
    else if (scheme != QLatin1String("http") && scheme != QLatin1String("ws")) {
        l.error = QStringLiteral("not a web address"); return l;
    }
    l.host = u.host().toLower();
    // No port: a bare host is a Kiwi on 8073, a link the scheme's own port.
    l.port = u.port() >= 0 ? u.port() : (l.tls ? 443 : (hadScheme ? 80 : 8073));
    if (l.port <= 0 || l.port > 65535) { l.error = QStringLiteral("bad port"); return l; }
    l.ok = true;
    return l;
}

QString linkText(const Link &l)
{
    return QStringLiteral("%1://%2:%3").arg(l.tls ? QStringLiteral("https") : QStringLiteral("http"))
        .arg(l.host).arg(l.port);
}

QList<Link> parseLinks(const QString &text)
{
    QList<Link> out;
    auto bad = [&out](const QString &why) {
        Link l; l.error = why;
        out = { l };
        return out;
    };
    static const QRegularExpression sep(QStringLiteral("[\\s,;]+"));
    static const QRegularExpression range(QStringLiteral("^(.*:)(\\d{1,5})-(\\d{1,5})(/.*)?$"));
    const QStringList parts = text.split(sep, Qt::SkipEmptyParts);
    if (parts.isEmpty()) return bad(QStringLiteral("no address"));
    for (const QString &p : parts) {
        QStringList one;
        const QRegularExpressionMatch m = range.match(p);
        if (m.hasMatch()) {
            const int a = m.captured(2).toInt(), b = m.captured(3).toInt();
            if (b < a || b - a >= kMaxPool) return bad(QStringLiteral("bad port range"));
            for (int port = a; port <= b; ++port) one << m.captured(1) + QString::number(port) + m.captured(4);
        } else {
            one << p;
        }
        for (const QString &t : one) {
            const Link l = parseLink(t);
            if (!l.ok) return bad(l.error);
            bool dup = false;
            for (const Link &o : out) dup = dup || (o.host == l.host && o.port == l.port && o.tls == l.tls);
            if (!dup) out << l;
        }
    }
    if (out.size() > kMaxPool) return bad(QStringLiteral("more than %1 receivers").arg(kMaxPool));
    return out;
}

QString linksText(const QList<Link> &ls)
{
    QStringList t;
    for (const Link &l : ls) t << linkText(l);
    return t.join(QLatin1Char(' '));
}

int pickPool(const QVector<Info> &infos, const QVector<bool> &avoid, int current)
{
    int best = -1;
    for (int i = 0; i < infos.size(); ++i) {
        const Info &a = infos[i];
        if (!a.ok || a.offline || a.full() || (i < avoid.size() && avoid[i])) continue;
        if (best < 0) { best = i; continue; }
        const Info &b = infos[best];
        const int sa = a.snr < 0 ? 0 : a.snr, sb = b.snr < 0 ? 0 : b.snr;
        if (std::abs(sa - sb) > 2) { if (sa > sb) best = i; continue; }
        const int ua = a.users < 0 ? 0 : a.users, ub = b.users < 0 ? 0 : b.users;
        if (ua != ub) { if (ua < ub) best = i; continue; }
        if (i == current) best = i;
    }
    return best;
}

Tune tuneFor(const QString &rigMode, qint64 hz, bool haveEdges, int lo, int hi, int width)
{
    Tune t;
    t.hz = hz;
    const QString m = rigMode.trimmed().toUpper();
    int defW = 2700;
    if (m == QLatin1String("CW") || m == QLatin1String("CW-U") || m == QLatin1String("CWU")) { t.mode = "cwu"; defW = 500; }
    else if (m == QLatin1String("CW-R") || m == QLatin1String("CWL") || m == QLatin1String("CW-L")) { t.mode = "cwl"; defW = 500; }
    else if (m.startsWith(QLatin1String("LSB")) || m == QLatin1String("DIGL") || m.startsWith(QLatin1String("RTTY"))) t.mode = "lsb";
    else if (m == QLatin1String("AM") || m == QLatin1String("AM-D")) { t.mode = "am"; defW = 9000; }
    else if (m == QLatin1String("SAM")) { t.mode = "sam"; defW = 9000; }
    else if (m == QLatin1String("NFM") || m == QLatin1String("FM-N")) { t.mode = "nfm"; defW = 10000; }
    else if (m.startsWith(QLatin1String("FM")) || m == QLatin1String("DFM") || m.startsWith(QLatin1String("WFM"))) { t.mode = "fm"; defW = 12000; }
    else t.mode = "usb";                   // USB, USB-D, DIGU, FDV, PKT ...
    if (haveEdges && hi > lo) {
        t.lo = lo;
        t.hi = hi;
        return t;
    }
    const int w = width > 0 ? width : defW;
    if (t.mode == QLatin1String("usb")) { t.lo = 100; t.hi = 100 + w; }
    else if (t.mode == QLatin1String("lsb")) { t.lo = -100 - w; t.hi = -100; }
    else { t.lo = -w / 2; t.hi = w / 2; }
    return t;
}

int bandOf(qint64 hz)
{
    // Between 160, 80, 60, 40, 30, 20, 17, 15, 12, 10, 6, 2 m.
    static const double edges[] = { 2.7, 4.6, 6.2, 8.8, 12.2, 16.0, 19.6, 23.2, 26.5, 40.0, 100.0 };
    int b = 0;
    while (b < int(sizeof edges / sizeof *edges) && double(hz) > edges[b] * 1e6) ++b;
    return b;
}

int kiwiAudioRate(const QString &value)
{
    bool ok = false;
    const double r = value.toDouble(&ok);
    return ok && r >= 8000.0 && r <= 96000.0 ? int(r) : 0;     // (false for nan)
}

QString kiwiAuthCommand(const QString &password)
{
    // The Kiwi takes p= as one token, '#' meaning none, percent-decoded.
    const QByteArray enc = password.isEmpty() ? QByteArrayLiteral("#") : QUrl::toPercentEncoding(password);
    if (enc.size() > 256) return QString();
    return QStringLiteral("SET auth t=kiwi p=%1").arg(QString::fromLatin1(enc));
}

QString kiwiTuneCommand(const Tune &t, int cwPitchHz)
{
    QString mod = t.mode;
    int lo = t.lo, hi = t.hi;
    double khz = double(t.hz) / 1000.0;
    if (mod == QLatin1String("fm") || mod == QLatin1String("nfm")) mod = QStringLiteral("nbfm");
    if (mod == QLatin1String("cwu") || mod == QLatin1String("cwl")) {
        // The Kiwi's freq is the BFO and the cuts are relative to it: the
        // carrier sent as is comes out at 0 Hz (AetherSDR #4423). Move the BFO
        // so the carrier is heard at the pitch, on the side the radio uses.
        const bool lower = mod == QLatin1String("cwl");
        mod = QStringLiteral("cw");
        if (cwPitchHz > 0) {
            const int room = std::max(0, lower ? kKiwiMaxAudioHz + lo : kKiwiMaxAudioHz - hi);
            const int shift = (lower ? -1 : 1) * std::min(cwPitchHz, room);
            lo += shift;
            hi += shift;
            khz -= shift / 1000.0;
        }
    }
    lo = std::max(-kKiwiMaxAudioHz, std::min(kKiwiMaxAudioHz, lo));
    hi = std::max(-kKiwiMaxAudioHz, std::min(kKiwiMaxAudioHz, hi));
    return QStringLiteral("SET mod=%1 low_cut=%2 high_cut=%3 freq=%4")
        .arg(mod).arg(lo).arg(hi).arg(khz, 0, 'f', 3);
}

KiwiSnd kiwiDecodeSnd(const QByteArray &frame)
{
    // "SND" flags(1) sequence(u32 LE) S meter(u16 BE, 0.1 dB from -127 dBm)
    // then 16-bit PCM, big-endian unless flag 0x80.
    KiwiSnd s;
    if (frame.size() < 10 || frame.size() > kMaxFrameBytes || !frame.startsWith("SND")) return s;
    const auto *b = reinterpret_cast<const uchar *>(frame.constData());
    const quint8 flags = b[3];
    s.squelched = flags & 0x40;
    s.compressed = flags & 0x10;
    const qint16 raw = qint16((b[8] << 8) | b[9]);
    s.dbm = -127.0f + raw * 0.1f;
    if (s.compressed) return s;              // compression=0 is asked for
    const int n = (frame.size() - 10) / 2;
    const bool le = flags & 0x80;
    s.pcm.resize(n);
    const uchar *p = b + 10;
    for (int i = 0; i < n; i++)
        s.pcm[i] = le ? qint16(p[2 * i] | (p[2 * i + 1] << 8)) : qint16((p[2 * i] << 8) | p[2 * i + 1]);
    s.ok = true;
    return s;
}

QList<QPair<QString, QString>> kiwiParseMsg(const QByteArray &frame)
{
    QList<QPair<QString, QString>> out;
    if (!frame.startsWith("MSG")) return out;
    const QStringList parts = QString::fromUtf8(frame.mid(3)).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const QString &p : parts) {
        const int eq = p.indexOf(QLatin1Char('='));
        if (eq == 0) continue;
        if (eq < 0) out.append({p, QString()});
        else out.append({p.left(eq), QUrl::fromPercentEncoding(p.mid(eq + 1).toUtf8()).trimmed()});
    }
    return out;
}

Info kiwiParseStatus(const QByteArray &body, const QByteArray &serverHeader)
{
    Info i;
    bool sawKey = false;
    for (const QByteArray &line : body.split('\n')) {
        const int eq = line.indexOf('=');
        if (eq <= 0) continue;
        const QByteArray k = line.left(eq).trimmed();
        const QString v = QString::fromUtf8(line.mid(eq + 1)).trimmed();
        if (k == "name") { i.name = v; sawKey = true; }
        else if (k == "loc") i.location = v;
        else if (k == "users") { i.users = v.toInt(); sawKey = true; }
        else if (k == "users_max") i.usersMax = v.toInt();
        else if (k == "snr") {
            const QStringList f = v.split(QLatin1Char(','));
            bool ok = false;
            const int n = f.last().trimmed().toInt(&ok);
            if (ok) i.snr = n;
        }
        else if (k == "offline") i.offline = v == QLatin1String("yes");
        else if (k == "status") { sawKey = true; if (v != QLatin1String("active")) i.offline = true; }
    }
    const QString server = QString::fromLatin1(serverHeader);
    const bool web888 = server.contains(QLatin1String("Web888"), Qt::CaseInsensitive)
        || server.contains(QLatin1String("ZynqSDR"), Qt::CaseInsensitive);
    i.ok = sawKey;
    i.kind = web888 ? QStringLiteral("web888") : QStringLiteral("kiwi");
    return i;
}

Info uberParseDescription(const QByteArray &json)
{
    Info i;
    const QJsonDocument d = QJsonDocument::fromJson(json);
    if (!d.isObject()) return i;
    const QJsonObject o = d.object();
    if (!o.contains(QLatin1String("receiver")) && !o.contains(QLatin1String("max_clients"))) return i;
    const QJsonObject r = o.value(QLatin1String("receiver")).toObject();
    i.ok = true;
    i.kind = QStringLiteral("uber");
    i.name = r.value(QLatin1String("name")).toString();
    if (i.name.isEmpty()) i.name = r.value(QLatin1String("callsign")).toString();
    i.location = r.value(QLatin1String("location")).toString();
    i.usersMax = o.value(QLatin1String("max_clients")).toInt(-1);
    const int avail = o.value(QLatin1String("available_clients")).toInt(-1);
    if (i.usersMax >= 0 && avail >= 0) i.users = std::max(0, i.usersMax - avail);
    return i;
}

QByteArray uberTuneJson(const Tune &t)
{
    QJsonObject o;
    o["type"] = "tune";
    o["frequency"] = double(t.hz);
    o["mode"] = t.mode;
    o["bandwidthLow"] = t.lo;
    o["bandwidthHigh"] = t.hi;
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

static bool readUvarint(const QByteArray &b, int &off, quint64 &v)
{
    v = 0;
    int shift = 0;
    while (off < b.size() && shift < 64) {
        const quint8 c = quint8(b[off++]);
        v |= quint64(c & 0x7f) << shift;
        if (c < 0x80) return true;
        shift += 7;
    }
    return false;
}

int uberOpusHeader(const QByteArray &pkt, UberOpusState &st)
{
    // flags(1): bit 0 signal quality, bit 1 metadata. Metadata: timestamp
    // u64 LE, rate uvarint, channels u8. Else a zigzag timestamp delta.
    // Quality: power, noise int16 LE centi-dB.
    if (pkt.isEmpty()) return -1;
    const quint8 flags = quint8(pkt[0]);
    if (flags & ~0x03) return -1;
    int off = 1;
    if (flags & 0x02) {
        if (pkt.size() < off + 8) return -1;
        quint64 ts;
        std::memcpy(&ts, pkt.constData() + off, 8);
        st.ts = ts;
        off += 8;
        quint64 rate;
        if (!readUvarint(pkt, off, rate) || off >= pkt.size()) return -1;
        st.rate = int(rate);
        st.channels = quint8(pkt[off++]);
        st.haveMeta = true;
    } else {
        if (!st.haveMeta) return -1;
        quint64 u;
        if (!readUvarint(pkt, off, u)) return -1;
        const qint64 delta = qint64(u >> 1) ^ -qint64(u & 1);
        st.ts += quint64(delta);
    }
    if (flags & 0x01) {
        if (pkt.size() < off + 4) return -1;
        st.power = qint16(quint8(pkt[off]) | (quint8(pkt[off + 1]) << 8));
        off += 4;
    }
    if (st.rate <= 0 || st.channels <= 0) return -1;
    return off;
}

int uberGapSamples(UberOpusState &st, int samples, int outRate)
{
    if (outRate <= 0 || samples <= 0) return 0;
    int fill = 0;
    if (st.haveNext && st.ts > st.nextTs) {
        const quint64 gapNs = st.ts - st.nextTs;
        // Under 2.5 ms is the clocks' rounding; over a second, a new stream.
        if (gapNs >= 2500000ULL && gapNs <= 1000000000ULL)
            fill = int(gapNs * quint64(outRate) / 1000000000ULL);
    }
    st.nextTs = st.ts + quint64(samples) * 1000000000ULL / quint64(outRate);
    st.haveNext = true;
    return fill;
}

} // namespace RemoteRxProto
