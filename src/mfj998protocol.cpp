#include "mfj998protocol.h"

#include <QJsonValue>
#include <cmath>

namespace Mfj998 {

namespace {
constexpr int kMaxFrame = 40;     // FE FE ... FD longer than this is garbage
// 11 80's reply names the leading decimal digit of the kHz in its second
// byte (11 80 / 11 81 / 11 82 ...): a reply to the frequency read.
bool isFreqReply(quint8 b1, quint8 b2) { return b1 == 0x11 && b2 >= 0x80 && b2 <= 0x89; }

// The tuner's overload notice: its overload status in the value place of a
// register frame (the register bytes are left over from the last read).
// Never a value.
bool isOverloadNotice(const QByteArray &f)
{
    if (f.size() != 8) return false;
    const quint8 b1 = quint8(f[2]), b2 = quint8(f[3]);
    return quint8(f[4]) == 0x82 && (b1 == 0x10 || b1 == 0x11) && !isFreqReply(b1, b2);
}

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

int bcd2(quint8 hi, quint8 lo)
{
    const int d[4] = { hi >> 4, hi & 0x0F, lo >> 4, lo & 0x0F };
    int v = 0;
    for (int x : d) {
        if (x > 9) return -1;
        v = v * 10 + x;
    }
    return v;
}

double watts(quint16 raw)
{
    // Up to 999.9 W: four BCD digits in tenths. Above that (station logs,
    // 2026-12-21) the tuner sends whole watts with the leading 1 as hex A:
    // A0 05 = 1005 W, A6 00 = 1600 W (its top of scale). B-F never seen:
    // invalid.
    const quint8 hi = quint8(raw >> 8), lo = quint8(raw & 0xFF);
    if ((hi >> 4) == 0xA) {
        const int v = bcd2(hi & 0x0F, lo);
        return v < 0 ? -1.0 : 1000.0 + v;
    }
    const int v = bcd2(hi, lo);
    return v < 0 ? -1.0 : v / 10.0;
}

double swrFromWatts(double fwdW, double refW)
{
    if (fwdW <= 0.2 || refW < 0) return 0.0;
    return swrFromRatio(refW / fwdW);
}

double swr(quint16 fwd, quint16 ref)
{
    return swrFromWatts(watts(fwd), watts(ref));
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

QString flagsText(quint8 f)
{
    return QStringLiteral("ANT %1, %2, %3, amp keying %4, amp bypass control %5")
        .arg(flagAntenna2(f) ? 2 : 1).arg(flagNetworkIn(f) ? "engaged" : "bypass").arg(f & 0x20 ? "semi" : "auto")
        .arg(flagAmpPermit(f) ? "allowed" : "blocked").arg(flagAmpProtect(f) ? "on" : "off");
}

QString frameName(const QByteArray &f)
{
    if (f.size() != 8) return QString();
    const QByteArray body = f.mid(2, 4).toHex().toUpper();
    if (isOverloadNotice(f)) return QStringLiteral("overload notice");
    if (body == "06010200") return QStringLiteral("tune started by StickyTune");
    if (body == "06010100") return QStringLiteral("tune started by AUTO");
    if (body == "06010000") return QStringLiteral("tune started by command/button");
    if (quint8(f[2]) == 0x06 && quint8(f[3]) == 0x00)
        return QStringLiteral("tune finished, result %1").arg(QString::fromLatin1(f.mid(4, 2).toHex(' ').toUpper()));
    if (quint8(f[2]) == 0x05 && quint8(f[3]) == 0x01)
        return quint8(f[4]) == 0x00 ? QStringLiteral("toggle: now bypass")
             : quint8(f[4]) == 0x01 ? QStringLiteral("toggle: now engaged")
             : QStringLiteral("toggle: %1").arg(QString::fromLatin1(f.mid(4, 2).toHex().toUpper()));
    if (quint8(f[2]) == 0x11 && quint8(f[3]) == 0x05)
        return QStringLiteral("StickyTune %1").arg(quint8(f[4]) ? "on" : "off");
    if (isFreqReply(quint8(f[2]), quint8(f[3]))) {
        const int v = replyValue(f, Query::Frequency);
        return v >= 0 ? QStringLiteral("last RF %1 kHz").arg(v) : QStringLiteral("last RF (not BCD)");
    }
    if (quint8(f[2]) == 0x11 && quint8(f[3]) == 0x15)
        return baudForCode(quint8(f[4])) ? QStringLiteral("the tuner's baud rate %1").arg(baudForCode(quint8(f[4])))
                                         : QStringLiteral("the tuner's baud rate, unknown code %1").arg(quint8(f[4]));
    if (quint8(f[2]) == 0x10 && quint8(f[3]) == 0x40) {
        const int v = bcd2(quint8(f[4]), quint8(f[5]));
        return v >= 0 ? QStringLiteral("SWR %1 (10 40)").arg(v / 10.0, 0, 'f', 1) : QStringLiteral("SWR (not BCD)");
    }
    if (quint8(f[2]) == 0x10 && quint8(f[3]) == 0x43)
        return QStringLiteral("network %1").arg(quint8(f[4]) ? "engaged" : "bypass");
    if (quint8(f[2]) == 0x10 && quint8(f[3]) == 0x44)
        return QStringLiteral("amp permission %1 (provisional)").arg(quint8(f[4]) ? "on" : "off");
    if (quint8(f[2]) == 0x06 && quint8(f[3]) == 0x01 && quint8(f[4]) >= 0x80)
        return quint8(f[4]) == 0x80 ? QStringLiteral("tune failed: increase power")
             : quint8(f[4]) == 0x81 ? QStringLiteral("tune failed: decrease power")
             : QStringLiteral("tune failed: overload");
    if (body == "01000000") return QStringLiteral("function 01 ack");
    if (quint8(f[2]) == 0x10 && quint8(f[3]) == 0x41) {
        const int v = bcd2(quint8(f[4]), quint8(f[5]));
        return v >= 0 ? QStringLiteral("C %1 pF").arg(v) : QStringLiteral("C (not BCD)");
    }
    if (quint8(f[2]) == 0x10 && quint8(f[3]) == 0x42) {
        const int v = bcd2(quint8(f[4]), quint8(f[5]));
        return v >= 0 ? QStringLiteral("L %1 uH").arg(v / 100.0, 0, 'f', 2) : QStringLiteral("L (not BCD)");
    }
    if (quint8(f[2]) == 0x11 && (quint8(f[3]) == 0x00 || quint8(f[3]) == 0x01)) {
        const int v = bcd2(quint8(f[4]), quint8(f[5]));
        return QStringLiteral("%1 steps %2").arg(quint8(f[3]) ? "L" : "C", v >= 0 ? QString::number(v) : QStringLiteral("(not BCD)"));
    }
    if ((quint8(f[2]) == 0x11 && quint8(f[3]) == 0x02) || (quint8(f[2]) == 0x04 && quint8(f[3]) == 0x00))
        return QStringLiteral("%1C side %2").arg(quint8(f[2]) == 0x04 ? QStringLiteral("toggled: ") : QString(),
                                                 quint8(f[4]) ? QStringLiteral("antenna") : QStringLiteral("transmitter"));
    if ((quint8(f[2]) == 0x02 || quint8(f[2]) == 0x03) && quint8(f[3]) <= 0x01) {
        const int v = bcd2(quint8(f[4]), quint8(f[5]));
        return QStringLiteral("%1 %2, now %3 steps").arg(quint8(f[2]) == 0x02 ? "C" : "L", quint8(f[3]) ? "down" : "up",
                                                         v >= 0 ? QString::number(v) : QStringLiteral("?"));
    }
    if (quint8(f[2]) == 0x05 && quint8(f[3]) == 0x00) return QStringLiteral("bypass");
    if (quint8(f[2]) == 0x11 && quint8(f[3]) == 0x03)
        return QStringLiteral("antenna %1").arg(quint8(f[4]) == 0 ? 1 : 2);
    if (quint8(f[2]) == 0x11 && quint8(f[3]) == 0x06)
        return QStringLiteral("amp relay %1").arg(quint8(f[4]) ? "on" : "off");
    if (quint8(f[2]) == 0x11 && quint8(f[3]) == 0x08)
        return QStringLiteral("target SWR %1").arg(bcd2(0, quint8(f[4])) / 10.0, 0, 'f', 1);
    if (quint8(f[2]) == 0x11 && quint8(f[3]) == 0x14)
        return QStringLiteral("tuning mode %1").arg(QString::number(quint8(f[4]), 16).rightJustified(2, QLatin1Char('0')).toUpper());
    if ((quint8(f[2]) == 0x11 || quint8(f[2]) == 0x21) && quint8(f[3]) == 0x16)
        return QStringLiteral("auto-status %1%2 %3").arg(quint8(f[2]) == 0x21 ? QStringLiteral("set ") : QString(),
                   QString::number(quint8(f[4]), 16).rightJustified(2, QLatin1Char('0')).toUpper(),
                   QString::number(quint8(f[5]), 16).rightJustified(2, QLatin1Char('0')).toUpper());
    if (body == "30000000") return QStringLiteral("store memory");
    if (quint8(f[2]) == 0x21 || quint8(f[2]) == 0x22 || quint8(f[2]) == 0x02)
        return QStringLiteral("write %1 %2").arg(QString::number(quint8(f[2]), 16).rightJustified(2, QLatin1Char('0')),
                                                 QString::number(quint8(f[3]), 16).rightJustified(2, QLatin1Char('0'))).toUpper();
    if (quint8(f[2]) == 0x00 && quint8(f[3]) == 0x01 && quint8(f[5]) == 0x00)
        return QStringLiteral("error %1").arg(QString::number(int(quint8(f[4])), 16).rightJustified(2, QLatin1Char('0')).toUpper());
    return QString();
}

QByteArray tuneCommand()
{
    return QByteArray::fromHex("FEFE06010100F8FD");
}

namespace {
void queryCode(Query q, quint8 &fn, quint8 &sub)
{
    switch (q) {
    case Query::Capacitance: fn = 0x10; sub = 0x41; break;
    case Query::Inductance:  fn = 0x10; sub = 0x42; break;
    case Query::Antenna:     fn = 0x11; sub = 0x03; break;
    case Query::AmpRelay:    fn = 0x11; sub = 0x06; break;
    case Query::TuningMode:  fn = 0x11; sub = 0x14; break;
    case Query::AutoStatus:  fn = 0x11; sub = 0x16; break;
    case Query::CSteps:      fn = 0x11; sub = 0x00; break;
    case Query::LSteps:      fn = 0x11; sub = 0x01; break;
    case Query::CSide:       fn = 0x11; sub = 0x02; break;
    case Query::StickyTune:  fn = 0x11; sub = 0x05; break;
    case Query::Swr:         fn = 0x10; sub = 0x40; break;
    case Query::Network:     fn = 0x10; sub = 0x43; break;
    case Query::AmpPermit:   fn = 0x10; sub = 0x44; break;
    case Query::Frequency:   fn = 0x11; sub = 0x80; break;
    case Query::Baud:        fn = 0x11; sub = 0x15; break;
    case Query::TargetSwr:   fn = 0x11; sub = 0x08; break;
    }
}

bool toBcd4(int v, quint8 &hi, quint8 &lo)
{
    if (v < 0 || v > 9999) return false;
    hi = quint8((v / 1000) << 4 | (v / 100) % 10);
    lo = quint8(((v / 10) % 10) << 4 | v % 10);
    return true;
}
} // namespace

QByteArray frame4(quint8 b1, quint8 b2, quint8 b3, quint8 b4)
{
    QByteArray f = QByteArray::fromHex("FEFE");
    f.append(char(b1)); f.append(char(b2)); f.append(char(b3)); f.append(char(b4));
    f.append(char(quint8(-(b1 + b2 + b3 + b4))));
    f.append(char(0xFD));
    return f;
}

QByteArray queryCommand(Query q)
{
    quint8 fn = 0, sub = 0;
    queryCode(q, fn, sub);
    return frame4(fn, sub, 0, 0);
}

QByteArray autoStatusCommand(quint8 b3, quint8 b4)
{
    return frame4(0x21, 0x16, b3, b4);
}

QByteArray controlCommand(Control c, int value)
{
    quint8 hi = 0, lo = 0;
    switch (c) {
    case Control::SetC:
        if (value > 3999 || !toBcd4(value, hi, lo)) return QByteArray();
        return frame4(0x21, 0x00, hi, lo);
    case Control::SetL:
        if (value < 0 || lSteps(value) > kLStepMax || !toBcd4(lSteps(value), hi, lo)) return QByteArray();
        return frame4(0x21, 0x01, hi, lo);
    case Control::CUp: case Control::CDown: case Control::LUp: case Control::LDown: {
        // A count of steps, relative (02 C / 03 L, 00 up / 01 down).
        const int n = value <= 0 ? 1 : value;
        if (n > kStepCountMax || !toBcd4(n, hi, lo)) return QByteArray();
        const bool l = c == Control::LUp || c == Control::LDown;
        const bool down = c == Control::CDown || c == Control::LDown;
        return frame4(l ? 0x03 : 0x02, down ? 0x01 : 0x00, hi, lo);
    }
    case Control::Bypass:      return frame4(0x05, 0x00, 0x00, 0x00);
    case Control::NativeToggle: return frame4(0x05, 0x01, 0x00, 0x00);
    case Control::CSideToggle: return frame4(0x04, 0x00, 0x00, 0x00);
    case Control::Antenna:
        if (value != 1 && value != 2) return QByteArray();
        return frame4(0x21, 0x03, quint8(value - 1), 0x00);
    case Control::AmpRelay:
        if (value != 0 && value != 1) return QByteArray();
        return frame4(0x21, 0x06, quint8(value), 0x00);
    case Control::TuningMode:
        if (value != 0 && value != 1) return QByteArray();
        return frame4(0x21, 0x14, quint8(value), 0x00);
    case Control::StoreMemory: return frame4(0x30, 0x00, 0x00, 0x00);
    }
    return QByteArray();
}

bool readbackFor(Control c, Query *q)
{
    switch (c) {
    case Control::SetC: case Control::CUp: case Control::CDown: *q = Query::Capacitance; return true;
    case Control::SetL: case Control::LUp: case Control::LDown: *q = Query::Inductance; return true;
    case Control::Antenna:    *q = Query::Antenna; return true;
    case Control::AmpRelay:   *q = Query::AmpRelay; return true;
    case Control::TuningMode: *q = Query::TuningMode; return true;
    case Control::CSideToggle: *q = Query::CSide; return true;
    case Control::StoreMemory: case Control::Bypass: case Control::NativeToggle: return false;
    }
    return false;
}

int baudForCode(int code)
{
    return code >= 0 && code < int(sizeof(kBauds) / sizeof(kBauds[0])) ? kBauds[code] : 0;
}

int replyValue(const QByteArray &f, Query q)
{
    quint8 fn = 0, sub = 0;
    queryCode(q, fn, sub);
    if (q == Query::Frequency) {
        if (f.size() != 8 || !isFreqReply(quint8(f[2]), quint8(f[3]))) return -1;
        const int v = bcd2(quint8(f[4]), quint8(f[5]));
        return v < 0 ? -1 : 10000 * (quint8(f[3]) & 0x0F) + v;
    }
    if (f.size() != 8 || quint8(f[2]) != fn || quint8(f[3]) != sub) return -1;
    const quint8 b3 = quint8(f[4]), b4 = quint8(f[5]);
    switch (q) {
    case Query::Capacitance: case Query::Inductance:
    case Query::CSteps: case Query::LSteps: return bcd2(b3, b4);
    case Query::CSide: return b3 ? 1 : 0;
    case Query::Antenna:   return b3 == 0 ? 1 : 2;
    case Query::AmpRelay:  return b3 ? 1 : 0;
    case Query::TuningMode: return b3;
    case Query::AutoStatus: return b3 << 8 | b4;
    case Query::StickyTune: case Query::Network: case Query::AmpPermit: return b3 ? 1 : 0;
    case Query::Swr: return bcd2(b3, b4);
    case Query::Baud: return b3;
    case Query::TargetSwr: return bcd2(0, b3);
    case Query::Frequency: break;
    }
    return -1;
}

bool isReplyTo(const QByteArray &f, Query q)
{
    if (f.size() != 8) return false;
    quint8 fn = 0, sub = 0;
    queryCode(q, fn, sub);
    const quint8 b1 = quint8(f[2]), b2 = quint8(f[3]);
    if (q == Query::Frequency && isFreqReply(b1, b2)) return true;
    return (b1 == fn && b2 == sub) || (b1 == 0x00 && b2 == 0x01 && quint8(f[5]) == 0x00);
}

void Tracker::apply(const Event &e, qint64 nowMs)
{
    switch (e.kind) {
    case EventKind::Wake:
        // Our own wake byte (a read, or the 00 sent before a frame on the
        // air while RF already has the tuner awake), not a new over.
        if (polling_ || st_.awake) break;
        st_.awake = true;
        expectKeydown_ = true;
        st_.live = Reading();
        break;
    case EventKind::Sleep:
        st_.awake = false;
        st_.rfConfirmed = false;
        expectKeydown_ = false;
        if (st_.tuning) {                // RF went before "tune finished"
            st_.tuning = false;
            st_.lastTuneResult = QStringLiteral("interrupted");
            st_.lastTuneSwr = 0;
            st_.lastTuneMs = nowMs - st_.tuneStartMs;
            st_.lastTuneEndMs = nowMs;
        }
        break;
    case EventKind::Record: {
        // The flags are the tuner's state whatever else the record is: kept
        // from every record. (They were skipped with the rest during our own
        // exchanges, and after a 05 01 bypass the network bit stayed "in"
        // until the next record outside one - RESTORE then read "not
        // bypassed" while every record said bypass, 2026-12-20 15:12:33.)
        if (watts(e.fwd) >= 0 && watts(e.ref) >= 0) { st_.flagsKnown = true; st_.flags = e.flags; }
        // A no-power record during our own exchange is not an over: keep
        // the last one shown.
        if (polling_ && !st_.awake && watts(e.fwd) <= 0.2 && e.ref == 0) break;
        // FA can be consumed by a poll that ends before the first FF.
        // Quarantine that first powered record just like a normal key-down.
        const bool powered = watts(e.fwd) > 0.2 && watts(e.ref) >= 0;
        if (!st_.awake && (polling_ || powered)) {
            st_.awake = true;
            expectKeydown_ = true;
        }
        if (watts(e.fwd) < 0 || watts(e.ref) < 0) break;
        Reading r;
        r.valid = true;
        r.fwd = e.fwd; r.ref = e.ref; r.flags = e.flags; r.atMs = nowMs;
        r.noValue = watts(e.fwd) <= 0.2 && e.ref == 0;
        st_.flagsKnown = true;
        st_.flags = e.flags;
        if ((e.flags & 0xC2) == 0) {     // bits never seen set: a damaged report
            // The report says these by itself; each matched its read every
            // time (~3500, 2026-12-30), so they are not asked for.
            // Switched in by itself from bypass (AUTO, a stored setting for
            // this frequency): L 0 / C 0 is no longer the setting.
            if (flagNetworkIn(e.flags) && st_.network == 0 && st_.capPf == 0 && std::lround(st_.indUh * 100) == 0)
                st_.lcMoved();
            st_.network = flagNetworkIn(e.flags) ? 1 : 0;
            st_.antennaSel = flagAntenna2(e.flags) ? 2 : 1;
            st_.tuningMode = (e.flags & 0x20) ? 1 : 0;
            st_.ampPermit = flagAmpPermit(e.flags) ? 1 : 0;
        }
        st_.keydownRecord = expectKeydown_;
        if (expectKeydown_) {            // first record after FA: the previous over
            expectKeydown_ = false;
            st_.lastOver = r;
        } else if (e.fwd == 0 && e.ref == 0) {
            // RF off. With auto-status on, the over's last reading is the
            // last streamed one (the key-down record comes next wake).
            if (st_.live.valid && !st_.live.noValue) st_.lastOver = st_.live;
            st_.live = Reading();
        } else {
            if (powered && !st_.rfConfirmed) { st_.rfConfirmed = true; st_.rfSinceMs = nowMs; }
            st_.live = r;                // flag change mid-over: this carrier
        }
        break;
    }
    case EventKind::Frame: {
        st_.lastFrame = QString::fromLatin1(e.bytes.toHex(' ').toUpper());
        // An error is shown until the tuner's next ordinary frame.
        if (e.bytes.size() == 8 && !(quint8(e.bytes[2]) == 0x00 && quint8(e.bytes[3]) == 0x01)) st_.lastError = -1;
        if (e.bytes.size() != 8) break;
        const quint8 b1 = quint8(e.bytes[2]), b2 = quint8(e.bytes[3]),
                     b3 = quint8(e.bytes[4]), b4 = quint8(e.bytes[5]);
        if (isOverloadNotice(e.bytes)) {
            // Not a register value (it read as 8250 pF): the tuner saying it
            // is overloaded. It bypasses itself a few seconds later.
            st_.overloadAtMs = nowMs;
            ++st_.overloads;
            break;
        }
        if (b1 == 0x06 && b2 == 0x01 && b3 >= 0x80) {     // 80 yy: refused
            // W9MDB: 80 QRO (more power), 81 QRP (less power), 82 QRT (overload)
            if (st_.tuning) st_.lastTuneMs = nowMs - st_.tuneStartMs;
            st_.tuning = false;
            st_.lastTuneResult = b3 == 0x80 ? QStringLiteral("failed: increase power")
                               : b3 == 0x81 ? QStringLiteral("failed: decrease power")
                               : b3 == 0x82 ? QStringLiteral("failed: overload")
                               : QStringLiteral("failed");
            st_.lastTuneRaw.clear();
            st_.lastTuneSwr = 0;
            st_.lastTuneEndMs = nowMs;
        } else if (b1 == 0x06 && b2 == 0x01 && b4 == 0x00) {
            st_.overloadAtMs = -1;       // a new tune: the notice is history
            st_.tuning = true;
            // 00 command / button, 01 AUTO (SWR over threshold), 02 StickyTune
            st_.tuneBy = b3 == 0x01 ? QStringLiteral("auto")
                       : b3 == 0x02 ? QStringLiteral("sticky") : QStringLiteral("command");
            st_.tuneStartMs = nowMs;
            st_.lcMoved();
        } else if (b1 == 0x06 && b2 == 0x00) {
            {
                const int v = bcd2(b3, b4);
                st_.lastTuneOld = false;
                st_.lastTuneC = st_.lastTuneL = -1;
                st_.lastTuneSwr = (st_.tuning || st_.rfConfirmed) && v >= 10 ? v / 10.0 : 0;
            }
            // The start was not heard (2026-12-22 00:08:05): no duration.
            st_.lastTuneMs = st_.tuning ? nowMs - st_.tuneStartMs : 0;
            st_.tuning = false;
            st_.lastTuneResult = QStringLiteral("finished");
            st_.lastTuneRaw = QString::fromLatin1(e.bytes.mid(4, 2).toHex(' ').toUpper());
            st_.lastTuneEndMs = nowMs;
            ++st_.tunesCompleted;
            st_.lcMoved();               // its start may not have been heard
        } else if (b1 == 0x00 && b2 == 0x01 && b4 == 0x00) {
            st_.lastError = b3;
        } else if (b1 == 0x10 && (b2 == 0x41 || b2 == 0x42)) {
            const int v = bcd2(b3, b4);
            if (v >= 0) {
                if (b2 == 0x41) { st_.capPf = v; st_.cOld = false; }
                else { st_.indUh = v / 100.0; st_.lOld = false; }
                st_.lcAtMs = nowMs;
                if (st_.lastTuneSwr > 0 && !st_.tuning) {
                    int &ref = b2 == 0x41 ? st_.lastTuneC : st_.lastTuneL;
                    if (ref < 0) ref = v;
                    else if (ref != v) st_.lastTuneOld = true;
                }
            }
        } else if (b1 == 0x11 && b2 == 0x03) {
            st_.antennaSel = b3 == 0 ? 1 : 2;
            st_.lcAtMs = nowMs;
        } else if (b1 == 0x11 && b2 == 0x06) {
            st_.ampRelay = b3 ? 1 : 0;
        } else if (b1 == 0x11 && b2 == 0x14) {
            st_.tuningMode = b3;
        } else if (b1 == 0x11 && b2 == 0x16) {
            st_.autoStatus = b3 << 8 | b4;
        } else if (b1 == 0x11 && b2 == 0x05) {
            st_.stickyTune = b3 ? 1 : 0;
        } else if (b1 == 0x10 && b2 == 0x43) {
            st_.network = b3 ? 1 : 0;
        } else if (b1 == 0x10 && b2 == 0x44) {
            st_.ampPermit = b3 ? 1 : 0;
        } else if (isFreqReply(b1, b2)) {
            const int v = replyValue(e.bytes, Query::Frequency);
            if (v >= 0) { st_.freqKhz = v; st_.freqAtMs = nowMs; }
        } else if (b1 == 0x11 && b2 == 0x15) {
            st_.baudCode = b3;
        } else if (b1 == 0x11 && b2 == 0x08) {
            const int v = bcd2(0, b3);
            if (v >= 10 && v <= 20) st_.targetSwr10 = v;
        } else if (b1 == 0x10 && b2 == 0x40) {
            const int v = bcd2(b3, b4);
            if (v >= 0) {
                st_.swrRead = v / 10.0;
                st_.swrAtMs = nowMs;
                st_.swrWithRf = st_.rfConfirmed;
            }
        } else if (b1 == 0x05 && b2 == 0x01 && b4 == 0x00 && b3 <= 0x01) {
            // The toggle's reply says where it went (2026-12-18 Toggle):
            // 00 bypass (C / L read 0), 01 engaged (the read-backs say what).
            st_.lastToggle = b3;
            st_.network = b3;
            if (b3 == 0x00) {
                st_.cSteps = 0; st_.lStepCount = 0;
                st_.capPf = 0; st_.indUh = 0;
                st_.cOld = st_.lOld = false;
                st_.lcAtMs = nowMs;
            }
        } else if ((b1 == 0x11 && b2 == 0x00) || (b1 == 0x02 && b2 <= 0x01)) {
            const int v = bcd2(b3, b4);       // C steps: a read, or a step's reply
            if (v >= 0) st_.cSteps = v;
            // A step's reply is the new count: show the value now, the
            // read-back half a second later confirms it. pF = steps x 15.5,
            // truncated (41 = 635, 52 = 806, 53 = 821, 58 = 899, 7 = 108).
            if (v >= 0 && b1 == 0x02) { st_.capPf = cPfFromSteps(v); st_.cOld = false; st_.lcAtMs = nowMs; }
        } else if ((b1 == 0x11 && b2 == 0x01) || (b1 == 0x03 && b2 <= 0x01)) {
            const int v = bcd2(b3, b4);
            if (v >= 0) st_.lStepCount = v;
            if (v >= 0 && b1 == 0x03) { st_.indUh = lHundredths(v) / 100.0; st_.lOld = false; st_.lcAtMs = nowMs; }
        } else if ((b1 == 0x11 && b2 == 0x02) || (b1 == 0x04 && b2 == 0x00)) {
            st_.cSide = b3 ? 1 : 0;
            st_.sideOld = false;
        } else if (b1 == 0x05 && b2 == 0x00) {
            // Bypass: C and L go to 0 (the read-backs that follow confirm).
            // The pF / uH values too: a read-back lost after it (09:19:26)
            // left L 0.28 shown, the page offered BYPASS again and that one
            // kept 0 / 0 as the setting to restore.
            st_.cSteps = 0; st_.lStepCount = 0;
            st_.capPf = 0; st_.indUh = 0;
            st_.cOld = st_.lOld = false;
            st_.network = 0;
            st_.lcAtMs = nowMs;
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
    o["atMs"] = double(r.atMs);        // the page's meter takes each reading once, by this
    const double fw = watts(r.fwd), rw = watts(r.ref);
    if (fw >= 0) o["watts"] = fw;
    if (rw >= 0) o["refWatts"] = rw;
    if (!r.noValue) {
        const double s = swrFromWatts(fw, rw);
        if (s > 0) o["swr"] = std::round(s * 100.0) / 100.0;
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
    o["rfConfirmed"] = st.rfConfirmed;
    o["tuning"] = st.tuning;
    if (st.tuning) {
        o["tuneBy"] = st.tuneBy;
        o["tuneElapsedMs"] = double(nowMs - st.tuneStartMs);
    }
    if (st.flagsKnown) {
        o["antenna"] = st.antennaSel ? st.antennaSel : (flagAntenna2(st.flags) ? 2 : 1);
        o["network"] = flagNetworkIn(st.flags) ? "in" : "bypass";
        // Provisional: display only, never an interlock.
        o["ampPermitFlag"] = flagAmpPermit(st.flags);
        o["ampProtectFlag"] = flagAmpProtect(st.flags);
    }
    if (st.stickyTune >= 0) o["stickyTune"] = st.stickyTune == 1;      // 11 05 only
    if (st.network >= 0) o["networkRead"] = st.network ? "in" : "bypass";
    if (st.ampPermit >= 0) o["ampPermit"] = st.ampPermit == 1;          // 10 44, provisional
    if (st.swrRead >= 0) {
        QJsonObject s;
        s["swr"] = st.swrRead;
        s["agoMs"] = double(nowMs - st.swrAtMs);
        // Current only while this over's RF is confirmed and the read came in it.
        s["current"] = st.rfConfirmed && st.swrWithRf && st.swrAtMs >= st.rfSinceMs;
        o["swrRead"] = s;
    }
    if (st.live.valid) o["live"] = readingJson(st.live);
    if (st.lastOver.valid) o["lastOver"] = readingJson(st.lastOver);
    if (!st.lastTuneResult.isEmpty()) {
        QJsonObject t;
        t["result"] = st.lastTuneResult;
        t["durationMs"] = double(st.lastTuneMs);
        if (!st.lastTuneRaw.isEmpty()) t["raw"] = st.lastTuneRaw;
        if (st.lastTuneSwr > 0) t["swr"] = st.lastTuneSwr;
        if (st.lastTuneOld) t["old"] = true;
        t["agoMs"] = double(nowMs - st.lastTuneEndMs);
        o["lastTune"] = t;
    }
    o["tunesCompleted"] = st.tunesCompleted;
    if (st.capPf >= 0 || st.indUh >= 0 || st.antennaSel) {
        QJsonObject n;
        // Left out (the page shows a dash) once the tuner has moved them itself.
        if (st.capPf >= 0 && !st.cOld) n["cPf"] = st.capPf;
        if (st.indUh >= 0 && !st.lOld) n["lUh"] = st.indUh;
        if (st.antennaSel) n["antenna"] = st.antennaSel;
        if (st.ampRelay >= 0) n["ampRelay"] = st.ampRelay == 1;
        if (st.cSteps >= 0 && !st.cOld) n["cSteps"] = st.cSteps;
        if (st.lStepCount >= 0 && !st.lOld) n["lSteps"] = st.lStepCount;
        if (st.cSide >= 0 && !st.sideOld) n["cSide"] = st.cSide ? QStringLiteral("ant") : QStringLiteral("tx");
        if (st.tuningMode >= 0) n["mode"] = st.tuningMode == 1 ? QStringLiteral("semi")
                                          : st.tuningMode == 0 ? QStringLiteral("auto")
                                          : QString::number(st.tuningMode, 16).toUpper();
        n["agoMs"] = double(nowMs - st.lcAtMs);
        if (!o.contains("antenna") && st.antennaSel) o["antenna"] = st.antennaSel;
        o["lc"] = n;
    }
    if (st.lastError >= 0) o["lastError"] = st.lastError;
    // Shown for five minutes, or until the next tune starts.
    if (st.overloadAtMs >= 0 && nowMs - st.overloadAtMs < 300000) o["overload"] = true;
    if (st.autoStatus >= 0) o["telemetryMs"] = (st.autoStatus & 0xFF) * 100;   // 0 = off
    if (st.freqKhz >= 0) {
        QJsonObject f;                   // the tuner's own last measurement, not the dial
        f["kHz"] = st.freqKhz;
        f["agoMs"] = double(nowMs - st.freqAtMs);
        o["lastRf"] = f;
    }
    if (st.targetSwr10 > 0) o["targetSwr"] = st.targetSwr10 / 10.0;
    if (st.baudCode >= 0) o["tunerBaud"] = baudForCode(st.baudCode);
    o["provisional"] = false;  // BCD watts as the tuner reports them (its own calibration)
    return o;
}

} // namespace Mfj998
