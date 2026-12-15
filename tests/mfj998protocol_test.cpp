// MFJ-998 serial codec tests. Every byte sequence below is copied from a real
// capture at VE3NSV (2026-12-15), including the way the bytes were split
// across serial reads.

#include "mfj998protocol.h"

#include <QByteArray>
#include <QJsonObject>

#include <cmath>
#include <cstdio>

using namespace Mfj998;

namespace {

int g_failed = 0;

void report(const char *name, bool ok)
{
    std::printf("%s %s\n", ok ? "[ OK ]" : "[FAIL]", name);
    if (!ok) ++g_failed;
}

QByteArray hex(const char *h) { return QByteArray::fromHex(QByteArray(h).replace(' ', "")); }

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

void testSplitStream()
{
    // station3 12:57 UTC: key-down record, then RF-off record split over two reads.
    Decoder d;
    auto a = d.feed(hex("FA FF 80 60 00 11 1C"));
    auto b = d.feed(hex("FF 00 00"));
    auto c = d.feed(hex("00 00 1C FB"));
    report("split: wake + key-down record in one read",
           a.size() == 2 && a[0].kind == EventKind::Wake && a[1].kind == EventKind::Record
           && a[1].fwd == 32864 && a[1].ref == 17 && a[1].flags == 0x1C);
    report("split: partial record waits", b.isEmpty());
    report("split: completed zero record then sleep",
           c.size() == 2 && c[0].kind == EventKind::Record && c[0].fwd == 0 && c[1].kind == EventKind::Sleep);
}

void testFrames()
{
    Decoder d;
    // 13:28:13 UTC: "tune finished" arrived as 7 bytes, then FD alone.
    auto a = d.feed(hex("FE FE 06 00 00 10 EA"));
    auto b = d.feed(hex("FD"));
    report("frame split before FD waits", a.isEmpty());
    report("tune finished frame", b.size() == 1 && b[0].kind == EventKind::Frame
                                  && frameName(b[0].bytes) == "tune finished, SWR 1.0");
    // C3 probe 09:15 local: error 02, whose checksum byte is FD.
    auto c = d.feed(hex("FA FE FE 00 01 02 00 FD FD FB"));
    report("checksum FD frame parsed whole",
           c.size() == 3 && c[1].kind == EventKind::Frame && c[1].bytes.size() == 8
           && frameName(c[1].bytes) == "error 02" && c[2].kind == EventKind::Sleep);
    // C1: error 05 (checksum byte FA must not be read as a wake).
    auto e = d.feed(hex("FE FE 00 01 05 00 FA FD"));
    report("checksum FA inside frame", e.size() == 1 && frameName(e[0].bytes) == "error 05");
    report("tune command bytes", tuneCommand() == hex("FE FE 06 01 01 00 F8 FD")
                                 && frameChecksumOk(tuneCommand()));
    report("AUTO tune start name", frameName(hex("FE FE 06 01 01 00 F8 FD")) == "tune started by AUTO");
}

void testGarbage()
{
    Decoder d;
    auto a = d.feed(hex("12 FE 34"));
    report("stray bytes reported", a.size() == 3 && a[0].kind == EventKind::Stray
                                   && a[1].kind == EventKind::Stray && a[2].kind == EventKind::Stray);
    QByteArray junk = hex("FE FE");
    junk.append(QByteArray(45, '\x11'));
    auto b = d.feed(junk);
    report("unterminated frame dropped", !b.isEmpty() && b[0].kind == EventKind::BadFrame);
}

void testTracker()
{
    // 80 m AUTO tune, 13:27:33 - 13:28:21 UTC (times in ms).
    Decoder d; Tracker t;
    auto run = [&](const char *h, qint64 ms) { for (const Event &e : d.feed(hex(h))) t.apply(e, ms); };
    run("FA FF 03 07 00 01 1C", 0);
    report("key-down record is the previous over",
           t.status().awake && t.status().lastOver.valid && t.status().lastOver.fwd == 775 && !t.status().live.valid);
    run("FE FE 06 01 01 00 F8 FD", 968);
    report("tuning by AUTO", t.status().tuning && t.status().tuneBy == "auto");
    run("FE FE 06 00 00 10 EA FD", 39484);
    report("tune finished, duration", !t.status().tuning && t.status().lastTuneResult == "finished"
                                      && t.status().lastTuneMs == 38516 && t.status().tunesCompleted == 1);
    run("FF 00 00 00 00 1C FB", 43484);
    report("asleep after RF off", !t.status().awake && !t.status().live.valid);

    // 12:49:51 UTC on 80 m: SWR-OK clears mid-over, a live reading of this carrier.
    run("FA FF 01 70 00 00 1C", 100000);
    run("FF 03 27 00 73 18", 100953);
    const Status &s = t.status();
    report("live reading kept apart from key-down", s.live.valid && s.live.fwd == 807 && s.live.ref == 115
                                                    && s.lastOver.fwd == 368);
    report("bit 2 clear: SWR not OK", !flagSwrOk(s.flags) && flagNetworkIn(s.flags) && !flagAntenna2(s.flags));
    QJsonObject j = toJson(s, 101000);
    // BCD: 03 27 = 32.7 W, 00 73 = 7.3 W -> SWR 2.79 (the tuner's own SWR-OK bit is clear)
    report("json: live 32.7 W", near(j["live"].toObject()["watts"].toDouble(), 32.7, 0.001));
    report("json: live SWR 2.79", near(j["live"].toObject()["swr"].toDouble(), 2.79, 0.01));
    report("json: swrOk false while awake", j.contains("swrOk") && !j["swrOk"].toBool());

    // RF drops while tuning: interrupted.
    run("FE FE 06 01 01 00 F8 FD", 101600);
    run("FF 00 00 00 00 1C FB", 105000);
    report("tune interrupted by RF off", !t.status().tuning && t.status().lastTuneResult == "interrupted");

    // No-value key-down (forward 1 count).
    run("FA FF 00 01 00 00 1C", 110000);
    report("no-value key-down flagged", t.status().lastOver.noValue
                                       && !toJson(t.status(), 110000)["lastOver"].toObject().contains("swr"));

    // Tune-finished frame carries the final SWR (BCD tenths); W9MDB's failure codes.
    run("FE FE 06 01 00 00 F9 FD", 120000);
    run("FE FE 06 00 00 15 E5 FD", 125000);
    report("tune finished with SWR 1.5", t.status().lastTuneResult == "finished" && near(t.status().lastTuneSwr, 1.5, 0.001)
                                         && t.status().tuneBy == "command");
    run("FE FE 06 01 00 00 F9 FD", 130000);
    run("FE FE 06 01 81 00 78 FD", 131000);
    report("tune failed: decrease power", !t.status().tuning && t.status().lastTuneResult == "failed: decrease power");
}

void testCurve()
{
    // BCD tenths of a watt: FF 81 10 00 11 = 811.0 W / 1.1 W (amp meter 730 W),
    // FF 02 87 = 28.7 W.
    report("bcd 0x8110 = 811.0 W", near(watts(0x8110), 811.0, 0.001));
    report("bcd 0x0287 = 28.7 W", near(watts(0x0287), 28.7, 0.001));
    report("not BCD -> -1", watts(0x00A0) < 0 && bcd2(0x1A, 0x00) == -1);
    report("SWR 811.0/1.1 ~1.08", near(swr(0x8110, 0x0011), 1.08, 0.01));
    report("no SWR without forward", swr(0x0001, 0x0000) == 0.0);
}

void testReads()
{
    // The three reads as sent on 2026-12-15, and the replies the tuner gave.
    report("query C bytes", queryCommand(Query::Capacitance) == hex("FE FE 10 41 00 00 AF FD"));
    report("query L bytes", queryCommand(Query::Inductance) == hex("FE FE 10 42 00 00 AE FD"));
    report("query antenna bytes", queryCommand(Query::Antenna) == hex("FE FE 11 03 00 00 EC FD"));
    report("queries checksum", frameChecksumOk(queryCommand(Query::Capacitance))
                               && frameChecksumOk(queryCommand(Query::Inductance))
                               && frameChecksumOk(queryCommand(Query::Antenna)));
    const QByteArray c = hex("FE FE 10 41 01 86 28 FD"), l = hex("FE FE 10 42 00 85 29 FD"),
                     a = hex("FE FE 11 03 00 00 EC FD"), err = hex("FE FE 00 01 02 00 FD FD");
    report("reply matching", isReplyTo(c, Query::Capacitance) && !isReplyTo(c, Query::Inductance)
                             && isReplyTo(l, Query::Inductance) && isReplyTo(a, Query::Antenna)
                             && isReplyTo(err, Query::Inductance));
    report("names", frameName(c) == "C 186 pF" && frameName(l) == "L 0.85 uH" && frameName(a) == "antenna 1");

    // A read round: our wake byte's FA must not look like RF.
    Tracker t;
    Decoder d;
    t.setPolling(true);
    for (const QByteArray &rx : { hex("FA") + c + hex("FB"), hex("FA") + l + hex("FB"), hex("FA") + a + hex("FB") })
        for (const Event &e : d.feed(rx)) {
            t.apply(e, 5000);
            if (e.kind == EventKind::Wake)
                report("polled FA is not RF", !t.status().awake);
        }
    t.setPolling(false);
    report("C/L/antenna read", t.status().capPf == 186 && near(t.status().indUh, 0.85, 1e-9)
                               && t.status().antennaSel == 1 && !t.status().awake);
    const QJsonObject j = toJson(t.status(), 6000);
    const QJsonObject lc = j["lc"].toObject();
    report("json lc", lc["cPf"].toInt() == 186 && near(lc["lUh"].toDouble(), 0.85, 1e-9)
                      && lc["antenna"].toInt() == 1 && lc["agoMs"].toDouble() == 1000
                      && j["antenna"].toInt() == 1 && !j.contains("network"));

    // RF arriving during a read: the record makes it awake.
    Tracker r;
    r.setPolling(true);
    Decoder d2;
    for (const Event &e : d2.feed(hex("FA FF 03 27 00 73 18"))) r.apply(e, 1);
    report("RF during a read wakes it", r.status().awake && r.status().lastOver.valid);
}

} // namespace

int main()
{
    testSplitStream();
    testFrames();
    testGarbage();
    testTracker();
    testCurve();
    testReads();
    std::printf("%s\n", g_failed ? "FAILED" : "ALL PASSED");
    return g_failed ? 1 : 0;
}
