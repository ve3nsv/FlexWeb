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
                                  && frameName(b[0].bytes) == "tune finished, result 00 10");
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

    // 12:49:51 UTC on 80 m: bit 2 clears mid-over (the amp permission, provisional), a live reading of this carrier.
    run("FA FF 01 70 00 00 1C", 100000);
    run("FF 03 27 00 73 18", 100953);
    const Status &s = t.status();
    report("live reading kept apart from key-down", s.live.valid && s.live.fwd == 807 && s.live.ref == 115
                                                    && s.lastOver.fwd == 368);
    report("bit 2 clear: amp permission off (provisional)", !flagAmpPermit(s.flags) && flagAmpProtect(s.flags)
                                                          && flagNetworkIn(s.flags) && !flagAntenna2(s.flags));
    QJsonObject j = toJson(s, 101000);
    // BCD: 03 27 = 32.7 W, 00 73 = 7.3 W -> SWR 2.79
    report("json: live 32.7 W", near(j["live"].toObject()["watts"].toDouble(), 32.7, 0.001));
    report("json: live SWR 2.79", near(j["live"].toObject()["swr"].toDouble(), 2.79, 0.01));
    report("json: no StickyTune from the flags", !j.contains("stickyTune") && j.contains("ampPermitFlag")
                                                && !j["ampPermitFlag"].toBool() && !j.contains("swrOk"));

    // RF drops while tuning: interrupted.
    run("FE FE 06 01 01 00 F8 FD", 101600);
    run("FF 00 00 00 00 1C FB", 105000);
    report("tune interrupted by RF off", !t.status().tuning && t.status().lastTuneResult == "interrupted");

    // No-value key-down (forward 1 count).
    run("FA FF 00 01 00 00 1C", 110000);
    report("no-value key-down flagged", t.status().lastOver.noValue
                                       && !toJson(t.status(), 110000)["lastOver"].toObject().contains("swr"));

    // Tune-finished frame: b3 b4 kept raw (its meaning is not established); W9MDB's failure codes.
    run("FE FE 06 01 00 00 F9 FD", 120000);
    run("FE FE 06 00 00 15 E5 FD", 125000);
    report("tune finished, raw result kept", t.status().lastTuneResult == "finished" && t.status().lastTuneRaw == "00 15"
                                             && t.status().tuneBy == "command"
                                             && toJson(t.status(), 125000)["lastTune"].toObject()["raw"].toString() == "00 15"
                                             && toJson(t.status(), 125000)["lastTune"].toObject()["swr"].toDouble() == 1.5);
    {
        // 2026-12-22 00:08:05, 160 m: the start frame never came.
        Decoder d2; Tracker t2;
        auto run2 = [&](const char *h, qint64 ms) { for (const Event &e : d2.feed(hex(h))) t2.apply(e, ms); };
        run2("FE FE 06 00 00 10 EA FD", 10);
        report("a result with no RF is no SWR", t2.status().lastTuneSwr == 0);
        run2("FA FF 00 01 00 00 18", 100);
        run2("FF 01 90 00 33 18", 175);
        run2("FE FE 06 00 00 26 D4 FD", 24650);
        report("tune result SWR without its start", std::abs(t2.status().lastTuneSwr - 2.6) < 1e-9 && t2.status().lastTuneMs == 0);
        run2("FE FE 10 41 16 51 48 FD", 24660);
        run2("FE FE 10 42 00 00 AE FD", 24670);
        run2("FE FE 10 41 16 51 48 FD", 24680);
        report("same L / C: the result stands", !t2.status().lastTuneOld);
        run2("FE FE 11 08 15 00 D2 FD", 24700);
        report("target SWR", toJson(t2.status(), 24700)["targetSwr"].toDouble() == 1.5
                             && queryCommand(Query::TargetSwr) == hex("FE FE 11 08 00 00 E7 FD"));
        run2("FE FE 10 41 08 06 A1 FD", 60000);       // 2026-12-22 13:20:26, recalled on 80 m
        report("other L / C: an old result", t2.status().lastTuneOld
                                             && toJson(t2.status(), 60000)["lastTune"].toObject()["old"].toBool());
        run2("FA FF 01 90 00 33 18", 61000);
        run2("FF 01 90 00 33 18", 61200);
        run2("FE FE 06 01 01 00 F8 FD", 61300);
        run2("FE FE 06 00 00 25 D5 FD", 86000);
        report("a new tune is current again", !t2.status().lastTuneOld && std::abs(t2.status().lastTuneSwr - 2.5) < 1e-9);
    }
    run("FE FE 06 01 00 00 F9 FD", 130000);
    run("FE FE 06 01 81 00 78 FD", 131000);
    report("tune failed: decrease power", !t.status().tuning && t.status().lastTuneResult == "failed: decrease power");
    // The overload notice is not a C value, and is shown until the next tune.
    const int cBefore = t.status().capPf;
    run("FE FE 10 41 82 50 DD FD", 140000);
    report("overload notice: not a value", t.status().capPf == cBefore && t.status().overloads == 1
                                           && toJson(t.status(), 141000)["overload"].toBool()
                                           && frameName(hex("FE FE 10 41 82 50 DD FD")) == "overload notice");
    report("overload notice: gone after 5 min", !toJson(t.status(), 441000).contains("overload"));
    run("FE FE 06 01 02 00 F7 FD", 450000);
    report("StickyTune start", t.status().tuning && t.status().tuneBy == "sticky" && t.status().overloadAtMs < 0);
    run("FE FE 06 01 80 00 79 FD", 451000);
    report("tune failed: increase power", !t.status().tuning && t.status().lastTuneResult == "failed: increase power");
}

void testCurve()
{
    // BCD tenths of a watt: FF 81 10 00 11 = 811.0 W / 1.1 W (amp meter 730 W),
    // FF 02 87 = 28.7 W.
    report("bcd 0x8110 = 811.0 W", near(watts(0x8110), 811.0, 0.001));
    report("bcd 0x0287 = 28.7 W", near(watts(0x0287), 28.7, 0.001));
    report("not BCD -> -1", watts(0x00A0) < 0 && bcd2(0x1A, 0x00) == -1);
    // Over 999.9 W: whole watts, the leading 1 as hex A (2026-12-21 logs).
    report("A0 05 = 1005 W", near(watts(0xA005), 1005.0, 0.001));
    report("A4 39 = 1439 W", near(watts(0xA439), 1439.0, 0.001));
    report("A6 00 = 1600 W", near(watts(0xA600), 1600.0, 0.001));
    report("99 70 = 997.0 W", near(watts(0x9970), 997.0, 0.001));
    report("A digit low / B high / AA -> -1", watts(0xA0A0) < 0 && watts(0xB000) < 0 && watts(0xAA00) < 0);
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

    {
        // The tuner moved L / C itself: not shown until each is read or
        // stepped (2026-12-30 09:04:12, 155 pF shown at 108); the values the
        // commands go by are kept.
        Tracker m = t; Decoder dm;
        auto feed = [&](const char *h, qint64 ms) { for (const Event &e : dm.feed(hex(h))) m.apply(e, ms); };
        auto shown = [&](const char *k) { return toJson(m.status(), 9000)["lc"].toObject().contains(k); };
        feed("FE FE 11 02 01 00 EC FD", 5100);
        report("L / C / side shown when read", shown("cPf") && shown("lUh") && shown("cSide"));
        feed("FE FE 06 01 01 00 F8 FD", 6000);
        report("unknown from the start of an AUTO tune", !shown("cPf") && !shown("lUh") && !shown("cSide") && shown("antenna"));
        feed("FE FE 06 00 00 10 EA FD", 7000);
        report("unknown after it, kept inside", !shown("cPf") && !shown("lUh") && m.status().capPf == 186);
        feed("FE FE 02 00 00 08 F6 FD", 7500);
        report("a C step tells C only", shown("cPf") && !shown("lUh") && m.status().capPf == 124);
        feed("FE FE 10 42 02 75 37 FD", 8000);
        feed("FE FE 11 02 00 00 ED FD", 8100);
        report("each read brings it back", shown("lUh") && shown("cSide"));
        // Bypassed, then switched in by itself with a stored setting: 0 / 0
        // is not the setting any more (08:52:33).
        feed("FE FE 05 01 00 00 FA FD", 8200);
        report("bypass is 0 / 0", shown("cPf") && shown("lUh") && m.status().capPf == 0);
        feed("FA FF 00 59 00 19 0C", 8300);
        report("still bypassed", shown("cPf") && shown("lUh"));
        feed("FF 00 89 00 00 1C", 8400);
        report("switched in by itself: unknown", !shown("cPf") && !shown("lUh"));
    }

    // RF arriving during a read: the record makes it awake.
    Tracker r;
    r.setPolling(true);
    Decoder d2;
    for (const Event &e : d2.feed(hex("FA FF 03 27 00 73 18"))) r.apply(e, 1);
    report("RF during a read wakes it", r.status().awake && r.status().lastOver.valid);

    Tracker retry;
    Decoder serial;
    retry.setPolling(true);
    for (const auto &e : serial.feed(hex("FA"))) retry.apply(e, 10);
    retry.setPolling(false);
    for (const auto &e : serial.feed(hex("FF 78 60 01 68 1C"))) retry.apply(e, 110);
    report("late first FF quarantined", retry.status().awake && !retry.status().rfConfirmed
           && !retry.status().live.valid);
    for (const auto &e : serial.feed(hex("FF 00 95 00 00 1C"))) retry.apply(e, 310);
    report("rekey after poll", retry.status().rfConfirmed && retry.status().live.valid
           && retry.status().live.fwd == 0x0095);
    for (const auto &e : serial.feed(hex("FF 00 00 00 00 1C FB"))) retry.apply(e, 510);
    report("sleep clears RF", !retry.status().awake && !retry.status().rfConfirmed);
    for (const auto &e : serial.feed(hex("FA FF 00 95 00 00 1C FF 00 02 00 00 1C"))) retry.apply(e, 710);
    report("wake history and noise alone are not live RF", !retry.status().rfConfirmed);

    // A no-power record during our own exchange keeps the last over shown.
    Tracker k;
    Decoder d3;
    for (const Event &e : d3.feed(hex("FA FF 92 00 05 30 1C FB"))) k.apply(e, 1);       // an over: 920 W
    k.setPolling(true);
    for (const Event &e : d3.feed(hex("FA FF 00 01 00 00 1C"))) k.apply(e, 2);         // our wake, no power
    report("no-power record while polling ignored", !k.status().awake && near(watts(k.status().lastOver.fwd), 920.0, 0.01));
    // An error is cleared by the next ordinary frame.
    for (const Event &e : d3.feed(hex("FE FE 00 01 01 00 FE FD"))) k.apply(e, 3);
    const bool errShown = k.status().lastError == 1;
    for (const Event &e : d3.feed(hex("FE FE 10 41 01 55 59 FD"))) k.apply(e, 4);
    report("error cleared by the next reply", errShown && k.status().lastError == -1);

    // Auto-status (probe r5, 2026-12-15): 21 16 00 02 echoed, 11 16 read back,
    // then an FF record every 200 ms while keyed.
    report("auto-status frame", autoStatusCommand(kTelemetryB3, kTelemetryB4) == hex("FE FE 21 16 00 02 C7 FD")
                                && autoStatusCommand(0x10, 0x01) == hex("FE FE 21 16 10 01 B8 FD")
                                && autoStatusCommand(0x30, 0x05) == hex("FE FE 21 16 30 05 94 FD"));
    report("auto-status read", queryCommand(Query::AutoStatus) == hex("FE FE 11 16 00 00 D9 FD")
                               && replyValue(hex("FE FE 11 16 00 02 D7 FD"), Query::AutoStatus) == 0x0002
                               && replyValue(hex("FE FE 11 16 30 05 A4 FD"), Query::AutoStatus) == 0x3005
                               && frameName(hex("FE FE 11 16 00 02 D7 FD")) == "auto-status 00 02");
    Tracker s;
    Decoder d4;
    for (const Event &e : d4.feed(hex("FE FE 11 16 00 02 D7 FD"))) s.apply(e, 1);
    report("auto-status in json", toJson(s.status(), 2)["telemetryMs"].toInt() == 200);
    // The over from the capture: key-down record, then 7.7 W every 200 ms, zeros, FB.
    for (const Event &e : d4.feed(hex("FA FF 00 01 00 00 1C"))) s.apply(e, 10);
    for (int i = 0; i < 5; ++i)
        for (const Event &e : d4.feed(hex("FF 00 77 00 00 1C"))) s.apply(e, 210 + i * 200);
    const bool liveOk = s.status().live.valid && near(watts(s.status().live.fwd), 7.7, 0.01);
    for (const Event &e : d4.feed(hex("FF 00 00 00 00 1C FB"))) s.apply(e, 1300);
    report("streamed over: live, then last over", liveOk && !s.status().live.valid && !s.status().awake
                                                 && near(watts(s.status().lastOver.fwd), 7.7, 0.01));
}

void testBypassReply()
{
    // 09:19:26: the L read-back after 05 00 was lost, L 0.28 stayed shown and
    // a second BYPASS kept 0 / 0. The 05 reply alone now shows L 0 / C 0.
    Tracker t; Decoder d;
    for (const Event &e : d.feed(hex("FE FE 10 41 08 06 A1 FD FE FE 10 42 00 28 86 FD"))) t.apply(e, 1);
    const bool before = t.status().capPf == 806 && near(t.status().indUh, 0.28, 0.001);
    for (const Event &e : d.feed(hex("FE FE 05 00 00 00 FB FD"))) t.apply(e, 2);
    report("bypass reply shows L 0 / C 0", before && t.status().capPf == 0 && t.status().indUh == 0
                                           && t.status().cSteps == 0 && t.status().lStepCount == 0);
}

void testStepReplyValues()
{
    // The values read on the tuner for these step counts (2026-12-18).
    bool ok = true;
    for (auto [n, pf] : { std::pair{41, 635}, {52, 806}, {53, 821}, {57, 883}, {58, 899}, {51, 790}, {7, 108}, {0, 0} })
        ok = ok && cPfFromSteps(n) == pf;
    report("C steps -> pF", ok);
    Tracker t; Decoder d;
    for (const Event &e : d.feed(hex("FE FE 02 00 00 53 AB FD FE FE 03 00 00 03 FA FD"))) t.apply(e, 5);
    report("step replies show the value at once", t.status().capPf == 821 && near(t.status().indUh, 0.28, 0.001));
}

void testControls()
{
    // W9MDB's MFJ-928 frames (TunerMFJ928.cs), with his checksum
    // (1024 - b1 - b2 - b3 - b4) & 0xFF, for the values read on 2026-12-15.
    report("set C 186 pF", controlCommand(Control::SetC, 186) == hex("FE FE 21 00 01 86 58 FD"));
    // 22 01 got error 01 from the 998; 21 01 in the 998's own read format.
    // 21 01 takes 0.095 uH steps in BCD (21 01 00 33 answered with L 3.13 uH).
    report("set L 0.85 uH = 9 steps", controlCommand(Control::SetL, 85) == hex("FE FE 21 01 00 09 D5 FD"));
    report("set L 2.28 uH = 24 steps", controlCommand(Control::SetL, 228) == hex("FE FE 21 01 00 24 BA FD"));
    report("L steps <-> reads", lSteps(313) == 33 && lHundredths(33) == 313 && lHundredths(25) == 237
                                && lHundredths(9) == 85 && lHundredths(7) == 66 && lSteps(lHundredths(255)) == 255);
    report("over 255 steps is empty", controlCommand(Control::SetL, 2440).isEmpty()
                                      && !controlCommand(Control::SetL, lHundredths(255)).isEmpty());
    report("C up / down", controlCommand(Control::CUp, 0) == hex("FE FE 02 00 00 01 FD FD")
                          && controlCommand(Control::CDown, 0) == hex("FE FE 02 01 00 01 FC FD"));
    report("L up / down", controlCommand(Control::LUp, 0) == hex("FE FE 03 00 00 01 FC FD")
                          && controlCommand(Control::LDown, 0) == hex("FE FE 03 01 00 01 FB FD"));
    report("step counts", controlCommand(Control::CUp, 41) == hex("FE FE 02 00 00 41 BD FD")
                          && controlCommand(Control::LUp, 5) == hex("FE FE 03 00 00 05 F8 FD")
                          && controlCommand(Control::CUp, 1000).isEmpty());
    report("bypass", controlCommand(Control::Bypass, 0) == hex("FE FE 05 00 00 00 FB FD"));
    report("C side toggle", controlCommand(Control::CSideToggle, 0) == hex("FE FE 04 00 00 00 FC FD"));
    report("step / side reads", queryCommand(Query::CSteps) == hex("FE FE 11 00 00 00 EF FD")
                                && queryCommand(Query::LSteps) == hex("FE FE 11 01 00 00 EE FD")
                                && queryCommand(Query::CSide) == hex("FE FE 11 02 00 00 ED FD"));
    report("step / side replies", replyValue(hex("FE FE 11 00 00 41 AE FD"), Query::CSteps) == 41
                                  && replyValue(hex("FE FE 11 02 01 00 EC FD"), Query::CSide) == 1);
    report("antenna 2", controlCommand(Control::Antenna, 2) == hex("FE FE 21 03 01 00 DB FD"));
    report("amp relay on", controlCommand(Control::AmpRelay, 1) == hex("FE FE 21 06 01 00 D8 FD"));
    report("semi-auto", controlCommand(Control::TuningMode, 1) == hex("FE FE 21 14 01 00 CA FD"));
    report("store memory", controlCommand(Control::StoreMemory, 0) == hex("FE FE 30 00 00 00 D0 FD"));
    report("set C 3926 pF", controlCommand(Control::SetC, 3926) == hex("FE FE 21 00 39 26 80 FD"));
    report("out of range is empty", controlCommand(Control::SetC, 4000).isEmpty()
                                    && controlCommand(Control::SetL, 2500).isEmpty()
                                    && controlCommand(Control::SetC, -1).isEmpty()
                                    && controlCommand(Control::Antenna, 3).isEmpty());
    bool allOk = true;
    for (Control c : { Control::SetC, Control::SetL, Control::CUp, Control::CDown, Control::Antenna,
                       Control::AmpRelay, Control::TuningMode, Control::StoreMemory,
                       Control::LUp, Control::LDown, Control::Bypass, Control::CSideToggle }) {
        const QByteArray f = controlCommand(c, c == Control::Antenna ? 1 : 0);
        allOk = allOk && frameChecksumOk(f);
    }
    report("every write checksums", allOk);
    report("amp relay read bytes", queryCommand(Query::AmpRelay) == hex("FE FE 11 06 00 00 E9 FD"));
    Query q;
    report("read-backs", readbackFor(Control::CUp, &q) && q == Query::Capacitance
                         && readbackFor(Control::SetL, &q) && q == Query::Inductance
                         && !readbackFor(Control::StoreMemory, &q)
                         && readbackFor(Control::LUp, &q) && q == Query::Inductance
                         && !readbackFor(Control::Bypass, &q));
    report("reply values", replyValue(hex("FE FE 10 41 01 86 28 FD"), Query::Capacitance) == 186
                           && replyValue(hex("FE FE 10 42 00 85 29 FD"), Query::Inductance) == 85
                           && replyValue(hex("FE FE 11 06 01 00 E8 FD"), Query::AmpRelay) == 1
                           && replyValue(hex("FE FE 10 41 01 86 28 FD"), Query::Inductance) == -1);
}

} // namespace

// 2026-12-20 protocol reference: 11 05, 10 40, 10 43, 10 44, 05 01.
static void testNativeReads()
{
    using namespace Mfj998;
    report("11 05 / 10 40 / 10 43 / 10 44 read bytes",
           queryCommand(Query::StickyTune) == hex("FE FE 11 05 00 00 EA FD")
           && queryCommand(Query::Swr) == hex("FE FE 10 40 00 00 B0 FD")
           && queryCommand(Query::Network) == hex("FE FE 10 43 00 00 AD FD")
           && queryCommand(Query::AmpPermit) == hex("FE FE 10 44 00 00 AC FD"));
    report("05 01 bytes (Toggle capture)", controlCommand(Control::NativeToggle, 0) == hex("FE FE 05 01 00 00 FA FD"));
    Query q;
    report("05 01 has no automatic read-back", !readbackFor(Control::NativeToggle, &q));
    report("reply values 11 05 / 10 43 / 10 40",
           replyValue(hex("FE FE 11 05 01 00 E9 FD"), Query::StickyTune) == 1
           && replyValue(hex("FE FE 10 43 00 00 AD FD"), Query::Network) == 0
           && replyValue(hex("FE FE 10 40 01 55 5A FD"), Query::Swr) == 155);
    Decoder d; Tracker t;
    auto run = [&](const char *h, qint64 ms) { for (const Event &e : d.feed(hex(h))) t.apply(e, ms); };
    run("FE FE 11 05 00 00 EA FD", 1000);
    report("StickyTune from 11 05", t.status().stickyTune == 0 && toJson(t.status(), 1000)["stickyTune"].toBool() == false);
    // Toggle 2026-12-18 22:41: 05 01 from engaged -> 00 00, bypass; again -> 01 00, engaged.
    run("FE FE 10 41 01 24 8A FD", 1100);
    run("FE FE 05 01 00 00 FA FD", 1200);
    report("05 01 reply 00: bypass, L / C 0", t.status().network == 0 && t.status().lastToggle == 0
                                             && t.status().capPf == 0 && t.status().cSteps == 0);
    run("FE FE 05 01 01 00 F9 FD", 1300);
    report("05 01 reply 01: engaged (read-backs say what)", t.status().network == 1 && t.status().lastToggle == 1);
    report("frame names", frameName(hex("FE FE 05 01 00 00 FA FD")) == "toggle: now bypass"
                          && frameName(hex("FE FE 06 00 00 10 EA FD")) == "tune finished, result 00 10");
    // 10 40 is current only with this over's RF confirmed.
    run("FE FE 10 40 00 10 A0 FD", 2000);
    QJsonObject j = toJson(t.status(), 2000);
    report("10 40 idle: shown, not current", j["swrRead"].toObject()["swr"].toDouble() == 1.0
                                            && !j["swrRead"].toObject()["current"].toBool());
    run("FA FF 00 70 00 00 1C", 3000);     // key-down record
    run("FF 00 71 00 00 1C", 3100);        // second powered record: RF confirmed
    run("FE FE 10 40 01 55 5A FD", 3200);
    report("10 40 with RF: current", t.status().rfConfirmed && toJson(t.status(), 3200)["swrRead"].toObject()["current"].toBool());
    run("FF 00 00 00 00 1C FB", 3300);
    report("10 40 after sleep: not current", !toJson(t.status(), 3400)["swrRead"].toObject()["current"].toBool());
    run("FA FF 00 72 00 00 1C", 4000);
    run("FF 00 73 00 00 1C", 4100);
    report("10 40 from the last over: not current in the next", !toJson(t.status(), 4200)["swrRead"].toObject()["current"].toBool());
}

// v0.7 handoff: 11 80 last RF frequency (selector digit + BCD kHz), 11 15
// serial rate.
static void testFreqBaud()
{
    using namespace Mfj998;
    report("11 80 query frame", queryCommand(Query::Frequency) == frame4(0x11, 0x80, 0, 0));
    report("11 80 72 55 = 7255 kHz", replyValue(frame4(0x11, 0x80, 0x72, 0x55), Query::Frequency) == 7255);
    report("11 82 12 50 = 21250 kHz", replyValue(frame4(0x11, 0x82, 0x12, 0x50), Query::Frequency) == 21250);
    report("11 81 reply is the frequency read's", isReplyTo(frame4(0x11, 0x81, 0x40, 0x00), Query::Frequency)
                                                  && !isReplyTo(frame4(0x11, 0x81, 0x40, 0x00), Query::LSteps));
    // Refresh handoff 2026-12-22: the reply to 11 80 shown as 14.225 MHz.
    report("FE FE 11 81 42 25 07 FD = 14225 kHz", hex("FE FE 11 81 42 25 07 FD") == frame4(0x11, 0x81, 0x42, 0x25)
                                               && replyValue(hex("FE FE 11 81 42 25 07 FD"), Query::Frequency) == 14225);
    report("frequency not BCD", replyValue(frame4(0x11, 0x80, 0x7A, 0x55), Query::Frequency) == -1);
    report("11 15 codes", baudForCode(0) == 4800 && baudForCode(1) == 9600 && baudForCode(4) == 57600
                          && baudForCode(5) == 0 && baudForCode(-1) == 0);
    report("11 15 04 00 D6 FD", frame4(0x11, 0x15, 0x04, 0x00) == hex("FE FE 11 15 04 00 D6 FD")
                                && replyValue(hex("FE FE 11 15 04 00 D6 FD"), Query::Baud) == 4);
    Decoder d; Tracker t;
    for (const Event &e : d.feed(frame4(0x11, 0x82, 0x12, 0x50) + hex("FE FE 11 15 04 00 D6 FD"))) t.apply(e, 500);
    const QJsonObject j = toJson(t.status(), 700);
    report("tracker: last RF + baud", t.status().freqKhz == 21250 && j["lastRf"].toObject()["kHz"].toInt() == 21250
                                      && j["lastRf"].toObject()["agoMs"].toDouble() == 200 && j["tunerBaud"].toInt() == 57600);
    report("frame names 11 80 / 11 15", frameName(frame4(0x11, 0x80, 0x72, 0x55)) == "last RF 7255 kHz"
                                        && frameName(hex("FE FE 11 15 04 00 D6 FD")) == "the tuner's baud rate 57600");
    // The error frame whose checksum is FD (handoff): parsed whole.
    Decoder d2;
    const QVector<Event> ev = d2.feed(hex("FE FE 00 01 02 00 FD FD"));
    report("error frame with FD checksum", ev.size() == 1 && ev[0].kind == EventKind::Frame
                                           && isReplyTo(ev[0].bytes, Query::Capacitance));
}

// 2026-12-20 15:12:33: the no-power records during our own reads were
// skipped whole, flags too, so after a 05 01 bypass the network bit stayed
// "in" and RESTORE read "not bypassed". Flags come from every record.
static void testFlagsDuringPolling()
{
    using namespace Mfj998;
    Decoder d; Tracker t;
    for (const Event &e : d.feed(hex("FF 00 00 00 00 1C"))) t.apply(e, 100);
    t.setPolling(true);
    for (const Event &e : d.feed(hex("FF 00 00 00 00 0C"))) t.apply(e, 200);
    report("flags kept from a no-power record during a read", t.status().flagsKnown && t.status().flags == 0x0C
                                                             && !t.status().awake);
}

int main()
{
    testSplitStream();
    testFrames();
    testGarbage();
    testTracker();
    testBypassReply();
    testStepReplyValues();
    testCurve();
    testReads();
    testControls();
    testNativeReads();
    testFreqBaud();
    testFlagsDuringPolling();
    std::printf("%s\n", g_failed ? "FAILED" : "ALL PASSED");
    return g_failed ? 1 : 0;
}
