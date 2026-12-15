#include "mfj998protocol.h"

#include <QJsonValue>
#include <cmath>

namespace Mfj998 {

namespace {
constexpr int kMaxFrame = 40;     // FE FE ... FD longer than this is garbage
constexpr double kCurveK = 9.31;
constexpr double kCurveN = 1.248;

double swrFromRatio(double refOverFwd)
{
    if (refOverFwd <= 0) return 1.0;
    const double g = std::sqrt(refOverFwd);
    return g < 1.0 ? (1.0 + g) / (1.0 - g) : 0.0;
}
} // namespace

QVector<Event> Decoder::feed(const QByteArray &data)
{
    buf_.append(data);
    QVector<Event> out;
    int i = 0;
    const int n = buf_.size();
    while (i < n) {
        const quint8 b = quint8(buf_[i]);
        if (b == 0xFA || b == 0xFB) {
            Event e;
            e.kind = b == 0xFA ? EventKind::Wake : EventKind::Sleep;
            e.bytes = buf_.mid(i, 1);
            out.append(e);
            ++i;
        } else if (b == 0xFF) {
            if (n - i < 6) break;                       // wait for the rest
            Event e;
            e.kind = EventKind::Record;
            e.bytes = buf_.mid(i, 6);
            e.fwd = quint16(quint8(buf_[i + 1]) << 8 | quint8(buf_[i + 2]));
            e.ref = quint16(quint8(buf_[i + 3]) << 8 | quint8(buf_[i + 4]));
            e.flags = quint8(buf_[i + 5]);
            out.append(e);
            i += 6;
        } else if (b == 0xFE) {
            if (n - i < 2) break;
            if (quint8(buf_[i + 1]) != 0xFE) {
                Event e; e.kind = EventKind::Stray; e.bytes = buf_.mid(i, 1);
                out.append(e); ++i; continue;
            }
            // The checksum byte can be FD itself: take the first FD at which
            // the checksum holds.
            int end = -1, firstFd = -1;
            for (int j = i + 2; j < n && j - i <= kMaxFrame; ++j) {
                if (quint8(buf_[j]) != 0xFD) continue;
                if (firstFd < 0) firstFd = j;
                if (frameChecksumOk(buf_.mid(i, j - i + 1))) { end = j; break; }
            }
            if (end >= 0) {
                Event e; e.kind = EventKind::Frame; e.bytes = buf_.mid(i, end - i + 1);
                out.append(e); i = end + 1;
            } else if (n - i > kMaxFrame) {
                const int stop = firstFd >= 0 ? firstFd : i + 1;
                Event e; e.kind = EventKind::BadFrame; e.bytes = buf_.mid(i, stop - i + 1);
                out.append(e); i = stop + 1;
            } else {
                break;                                  // incomplete: wait
            }
        } else {
            Event e; e.kind = EventKind::Stray; e.bytes = buf_.mid(i, 1);
            out.append(e); ++i;
        }
    }
    buf_.remove(0, i);
    return out;
}

double swrRaw(quint16 fwd, quint16 ref)
{
    if (fwd <= 2) return 0.0;
    return swrFromRatio(double(ref) / double(fwd));
}

double provisionalWatts(quint16 counts)
{
    if (counts == 0) return 0.0;
    return std::pow(double(counts) / kCurveK, 1.0 / kCurveN);
}

double provisionalSwr(quint16 fwd, quint16 ref)
{
    if (fwd <= 2) return 0.0;
    if (ref == 0) return 1.0;
    return swrFromRatio(provisionalWatts(ref) / provisionalWatts(fwd));
}

bool frameChecksumOk(const QByteArray &frame)
{
    if (frame.size() < 5 || quint8(frame[0]) != 0xFE || quint8(frame[1]) != 0xFE
        || quint8(frame[frame.size() - 1]) != 0xFD)
        return false;
    int sum = 0;
    for (int k = 2; k < frame.size() - 1; ++k) sum += quint8(frame[k]);
    return (sum & 0xFF) == 0;
}

QString frameName(const QByteArray &f)
{
    if (f.size() != 8) return QString();
    const QByteArray body = f.mid(2, 4).toHex().toUpper();
    if (body == "06010100") return QStringLiteral("tune started by AUTO");
    if (body == "06010000") return QStringLiteral("tune started by command/button");
    if (body == "06000010") return QStringLiteral("tune finished");
    if (body == "01000000") return QStringLiteral("function 01 ack");
    if (quint8(f[2]) == 0x00 && quint8(f[3]) == 0x01 && quint8(f[5]) == 0x00)
        return QStringLiteral("error %1").arg(QString::number(int(quint8(f[4])), 16).rightJustified(2, QLatin1Char('0')).toUpper());
    return QString();
}

QByteArray tuneCommand()
{
    return QByteArray::fromHex("FEFE06010100F8FD");
}

void Tracker::apply(const Event &e, qint64 nowMs)
{
    switch (e.kind) {
    case EventKind::Wake:
        st_.awake = true;
        expectKeydown_ = true;
        st_.live = Reading();
        break;
    case EventKind::Sleep:
        st_.awake = false;
        expectKeydown_ = false;
        if (st_.tuning) {                // RF went before "tune finished"
            st_.tuning = false;
            st_.lastTuneResult = QStringLiteral("interrupted");
            st_.lastTuneMs = nowMs - st_.tuneStartMs;
            st_.lastTuneEndMs = nowMs;
        }
        break;
    case EventKind::Record: {
        Reading r;
        r.valid = true;
        r.fwd = e.fwd; r.ref = e.ref; r.flags = e.flags; r.atMs = nowMs;
        r.noValue = e.fwd <= 2 && e.ref == 0;
        st_.flagsKnown = true;
        st_.flags = e.flags;
        if (expectKeydown_) {            // first record after FA: the previous over
            expectKeydown_ = false;
            st_.lastOver = r;
        } else if (e.fwd == 0 && e.ref == 0) {
            st_.live = Reading();        // RF off
        } else {
            st_.live = r;                // flag change mid-over: this carrier
        }
        break;
    }
    case EventKind::Frame: {
        st_.lastFrame = QString::fromLatin1(e.bytes.toHex(' ').toUpper());
        if (e.bytes.size() != 8) break;
        const quint8 b1 = quint8(e.bytes[2]), b2 = quint8(e.bytes[3]),
                     b3 = quint8(e.bytes[4]), b4 = quint8(e.bytes[5]);
        if (b1 == 0x06 && b2 == 0x01 && b4 == 0x00) {
            st_.tuning = true;
            st_.tuneBy = b3 == 0x01 ? QStringLiteral("auto") : QStringLiteral("command");
            st_.tuneStartMs = nowMs;
        } else if (b1 == 0x06 && b2 == 0x00 && b3 == 0x00 && b4 == 0x10) {
            if (st_.tuning) st_.lastTuneMs = nowMs - st_.tuneStartMs;
            st_.tuning = false;
            st_.lastTuneResult = QStringLiteral("finished");
            st_.lastTuneEndMs = nowMs;
            ++st_.tunesCompleted;
        } else if (b1 == 0x00 && b2 == 0x01 && b4 == 0x00) {
            st_.lastError = b3;
        }
        break;
    }
    case EventKind::BadFrame:
    case EventKind::Stray:
        break;
    }
}

namespace {
QJsonObject readingJson(const Reading &r)
{
    QJsonObject o;
    o["fwd"] = r.fwd;
    o["ref"] = r.ref;
    o["flags"] = QString::number(r.flags, 16).rightJustified(2, QLatin1Char('0')).toUpper();
    o["noValue"] = r.noValue;
    if (!r.noValue) {
        o["watts"] = std::round(provisionalWatts(r.fwd) * 10.0) / 10.0;
        const double s = provisionalSwr(r.fwd, r.ref);
        if (s > 0) o["swr"] = std::round(s * 100.0) / 100.0;
        const double raw = swrRaw(r.fwd, r.ref);
        if (raw > 0) o["swrRaw"] = std::round(raw * 100.0) / 100.0;
    }
    return o;
}
} // namespace

QJsonObject toJson(const Status &st, qint64 nowMs)
{
    QJsonObject o;
    o["type"] = "tuner";
    o["model"] = "MFJ-998";
    o["awake"] = st.awake;
    o["tuning"] = st.tuning;
    if (st.tuning) {
        o["tuneBy"] = st.tuneBy;
        o["tuneElapsedMs"] = double(nowMs - st.tuneStartMs);
    }
    if (st.flagsKnown) {
        o["antenna"] = flagAntenna2(st.flags) ? 2 : 1;
        o["network"] = flagNetworkIn(st.flags) ? "in" : "bypass";
        // SWR OK means something only while RF is present.
        if (st.awake) o["swrOk"] = flagSwrOk(st.flags);
    }
    if (st.live.valid) o["live"] = readingJson(st.live);
    if (st.lastOver.valid) o["lastOver"] = readingJson(st.lastOver);
    if (!st.lastTuneResult.isEmpty()) {
        QJsonObject t;
        t["result"] = st.lastTuneResult;
        t["durationMs"] = double(st.lastTuneMs);
        t["agoMs"] = double(nowMs - st.lastTuneEndMs);
        o["lastTune"] = t;
    }
    o["tunesCompleted"] = st.tunesCompleted;
    if (st.lastError >= 0) o["lastError"] = st.lastError;
    o["provisional"] = true;   // watts and SWR come from the provisional 80 m curve
    return o;
}

} // namespace Mfj998
