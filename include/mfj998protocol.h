#pragma once

// MFJ-998 IntelliTuner rear DB-9 serial protocol (factory firmware 1208),
// as decoded from passive captures at VE3NSV, 2026-12-15. Nothing here comes
// from MFJ documentation; every rule below was observed on the air.
//
// Link: 8N1 at the rate set on the tuner's front panel: 4800 (00), 9600
// (01), 19200 (02), 38400 (03) or 57600 (04), as 11 15 reads it (4800, 9600
// and 57600 confirmed on this tuner, 2026-12-20; 115200 does not exist). The
// PC must match it; the tuner's rate is never written. The tuner sleeps
// between overs and talks only while awake:
//
//   FA                       wake (RF arrived, or a byte was received)
//   FB                       sleep (~98 ms after the last byte it received
//                            when there is no RF; at RF off otherwise)
//   FF f1 f0 r1 r0 fl        status record: 16-bit forward and reflected
//                            counts, flags byte. Sent at wake (it then
//                            describes the PREVIOUS over), when a flag
//                            changes mid-over (a live reading of the current
//                            carrier), and as all zeros at RF off.
//   FE FE b1 b2 b3 b4 ck FD  frame; b1+b2+b3+b4+ck = 0 mod 256. The
//                            checksum byte can itself be FD.
//
// Frames seen: 06 01 01 00 tune started by AUTO, 06 01 00 00 tune started by
// command/button, 06 00 00 10 tune finished, 01 00 00 00 function 01 ack,
// 00 01 cc 00 error cc (01 unknown function, 02 bad byte 2, 03 bad data,
// 05 bad checksum).
//
// Flags: bit 0 antenna 2, bit 2 probable live amp permission (NOT
// StickyTune - that is 11 05), bit 3 probable amp protection setting (not
// always set), bit 4 tuning network in circuit (clear = bypass; 10 43 checks
// it), bit 5 SEMI mode. Bits 2 / 3 are provisional: display only.
//
// Commands this code can build, and nothing else:
//   FE FE 06 01 01 00 F8 FD  tune request (confirmed twice, 2026-12-15)
//   FE FE 10 41 00 00 AF FD  read C: reply 10 41 hh ll, BCD pF, high byte
//                            first (01 86 = 186 pF, 2026-12-15)
//   FE FE 10 42 00 00 AE FD  read L: reply 10 42 hh ll, BCD 0.01 uH
//                            (00 85 = 0.85 uH)
//   FE FE 11 03 00 00 EC FD  read antenna: reply 11 03 aa 00, aa 0 = ANT 1,
//                            else ANT 2 (W9MDB)
//   FE FE 11 06 00 00 E9 FD  read amp relay: reply 11 06 rr 00, rr 1 = on
//   FE FE 11 14 00 00 DB FD  read tuning mode (read-back after a set only;
//                            11 / 21 pairs as for 03 and 06 - not W9MDB's)
// Writes, every one W9MDB's MFJ-928 driver sends (the 998 is the same
// tuner for more power), for testing - not yet seen on this tuner:
//   21 00 hh ll  set C, BCD pF high byte first (as the 10 41 reply)
//   21 01 hh ll  set L, BCD 0.01 uH high byte first, as 21 00 / 10 42.
//                His 2021 22 01 gets error 01 (unknown function) from the
//                998 (2026-12-15 12:38:37); his 2019 21 01 sent the digits
//                low byte first and unscaled - the 998's own reads are high
//                byte first in 0.01 uH, so this is the form tried.
//   02 00 hh ll  C up hhll steps   02 01 hh ll  C down hhll steps (BCD,
//                relative; the reply is the new step count, 2026-12-18:
//                02 00 00 41 from 0 = 41 steps = 635 pF, 02 00 00 01 at 41
//                = 42). Works with no RF.
//   03 00 hh ll  L up hhll steps   03 01 hh ll  L down (BCD, relative, reply
//                the new step count; 03 00 00 05 from 0 = 0.47 uH). Works
//                with no RF. (02 02 / 02 03 answer error 02.)
//   04 00 00 00  toggle the capacitor side (transmitter <-> antenna); the
//                reply's byte 3 is the new side (00 transmitter, 01 antenna).
//   05 00 00 00  BYPASS: C and L to 0, flags 1C -> 0C, at once, no RF
//                needed; the data bytes are ignored (2026-12-18).
//   11 00 / 11 01 / 11 02  read C steps (BCD, 15.5 pF each), L steps (BCD,
//                0.095 uH each), capacitor side (00 transmitter, 01 antenna).
//   05 01 00 00  the front panel's bypass toggle: from engaged it answers
//                05 01 00 00 and bypasses (C / L read 0), sent once more it
//                answers 05 01 01 00 and puts the unsaved match back
//                (2026-12-18 Toggle capture). BYPASS / RESTORE use it, with a
//                snapshot and read-backs, never twice in one action.
// Restore after 05 00, frequency-free: 02 00 <saved C steps>, 03 00 <saved
// L steps> from 0, 04 00 if the side differs (verified on the tuner
// 2026-12-18 02:15). None of 02 / 03 / 04 / 05 is ever sent twice: a lost
// reply plus a resend would move twice. After 05 00 a 05 01 stays bypassed.
//   11 80 00 00  last RF frequency the tuner measured: reply 11 8d hh ll,
//                kHz = 10000 x d + BCD(hhll) (11 80 72 55 = 7255 kHz, 11 82
//                12 50 = 21250 kHz). Can be stale or zero; not the radio's dial.
//   11 15 00 00  the tuner's serial rate (see Link).
//   21 03 aa 00  antenna (aa = antenna - 1)
//   21 06 rr 00  amp relay (rr 1 = on)
//   21 14 mm 00  tuning mode (mm 1 = semi-auto, W9MDB; 0 = auto, inferred)
//   30 00 00 00  store the current setting in memory (W9MDB sends it after
//                a tune that ends under SWR 2.0)
// On this 998: 21 01 (set L, BCD step count) is carried out on the air -
// every set L with RF on 2026-12-16 22:05-22:07 moved L to the asked step -
// but echoed and NOT carried out with no RF (2026-12-17: set L 0 from 2.37
// uH, set C 0 / 155 from 713 pF, no change; 21 00 01 55 answered 21 00 00
// 92). Set C on the air is untried. About one command in ten on the air
// gets no reply and is not carried out. Nothing is ever sent again on its
// own (no automatic retry of a step, toggle, tune, recall or STORE): the
// read-back says what happened and the operator presses again. Reads are
// safe to repeat. C steps are 15.5 pF: C up / down answer the step count in
// BCD (02 01 00 45 = 45 steps = 697 pF). A tap of TUNE with no RF is the
// front panel's own bypass toggle (05 01 over the serial port).
// Not built: 21 16 auto-status (W9MDB tried three values and ended with
// "leave it alone"), 06 00 00 00. W9MDB's GetAmpStatus() (TunerMFJ928.cs)
// sent 06 01 00 00 - his tune command - from v0.25 (2019-11-01), from a
// button only, its result never used. v0.54 (ddbadec, 2021-06-02, message
// "v0.54") did two things at once: called it at every connect, right after
// CMDAmp(1) and followed by 1 s of waiting and "Tuner not talking??" if
// nothing came back, and changed 06 01 to 06 00 00 00 (FA on the wire, his
// SendCmd fills the checksum): a liveness ping, made harmless by not being
// a tune request. 06 00 is what the 998 itself sends when a tune ends
// (06 00 00 10); his parser reads it as tune-done + SWR. Whether the 998
// takes it as a command was tested 2026-12-17 12:23 and 12:26 (one send
// each, no RF, SEMI, L 0.66 uH / C 186 pF / ANT 1): answered at once with
// 06 00 00 10 - the same frame as its own "tune finished" - and nothing
// changed: L, C, antenna, amp relay, mode, auto-status and the record flags
// (3C) read the same before and after. So 06 00 is a query of the last tune
// result (hence W9MDB's ping works), not a bypass or cancel. 11 06 is the
// amp relay read.
// The reads and writes are from W9MDB's AmpAutoTunerUtil; functions 02, 10
// and 11 exist on the 998 (error 02 to an invalid byte 2), 34 does not.
// Every frame goes the same way: a 00 byte wakes the tuner (FA ~4.5 ms
// later), the frame 5 ms after FA, then its reply.
//
// Pure codec: Qt5Core only, so tests/mfj998protocol_test.cpp links it alone.

#include <QByteArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

namespace Mfj998 {

enum class EventKind { Wake, Sleep, Record, Frame, BadFrame, Stray };

struct Event {
    EventKind kind = EventKind::Stray;
    QByteArray bytes;          // exactly as received
    quint16 fwd = 0;           // Record only
    quint16 ref = 0;
    quint8 flags = 0;
};

// Streaming parser: bytes may arrive split anywhere.
class Decoder {
public:
    QVector<Event> feed(const QByteArray &data);
    void reset() { buf_.clear(); }
    // Part of a frame or a power report is buffered: more bytes are coming.
    bool midRecord() const { return !buf_.isEmpty(); }
private:
    QByteArray buf_;
};

// Flags byte
inline bool flagAntenna2(quint8 f) { return f & 0x01; }
// Bit 2 is NOT StickyTune (2026-12-20 CloseoutV2: 11 05 0000 with bit 2 set,
// and set with 11 05 0100). It fell with 10 44 during a 3.7 MHz tune at SWR
// over the amp-bypass threshold while 11 06 stayed on (FinalRF 01:52:06), and
// bits 2-3 cleared with amp protection off: probably the live amp permission.
// The integration handoff (0.7.8, seen): 0x04 = amp enabled (cleared =
// inhibited, also about 0.9 s before a tune starts), 0x08 = amp-control
// field present. Display only: no interlock reads it.
inline bool flagAmpPermit(quint8 f) { return f & 0x04; }
inline bool flagAmpProtect(quint8 f) { return f & 0x08; }
inline bool flagNetworkIn(quint8 f){ return f & 0x10; }

// Forward and reflected are packed BCD in tenths of a watt, high byte first
// (W9MDB's MFJ-928 driver; every record captured from this MFJ-998, 37
// distinct bytes, is valid BCD - FF 81 10 = 811.0 W, FF 03 27 = 32.7 W).
// The earlier power-law curve was BCD read as binary. Returns -1 when a
// nibble is over 9 (not BCD).
int bcd2(quint8 hi, quint8 lo);
double watts(quint16 raw);
// SWR from forward / reflected watts. 0 when not computable.
double swrFromWatts(double fwdW, double refW);
double swr(quint16 fwd, quint16 ref);

bool frameChecksumOk(const QByteArray &frame);     // FE FE ... FD
QString frameName(const QByteArray &frame);        // "" when unknown
QString flagsText(quint8 flags);                   // the FF record's status flags in words

// Start a tune. The tuner tunes only with RF present.
QByteArray tuneCommand();

// The read-only queries (see the header comment).
enum class Query { Capacitance, Inductance, Antenna, AmpRelay, TuningMode, AutoStatus,
                   CSteps, LSteps, CSide,
                   StickyTune,   // 11 05: live StickyTune (0000 off, 0100 on)
                   Swr,          // 10 40: SWR x10 (BCD)
                   Network,      // 10 43: 0000 bypass, 0100 engaged
                   AmpPermit,    // 10 44: probable live amp permission (provisional)
                   Frequency,    // 11 80: last RF frequency measured, kHz (reply 11 80-89)
                   Baud,         // 11 15: the tuner's serial rate code (00 4800 ... 04 57600)
                   TargetSwr };  // 11 08: target SWR x10, BCD in the high byte (1.0-2.0)

// The serial rates the tuner offers, by its 11 15 code; 0 for an unknown code.
int baudForCode(int code);
inline constexpr int kBauds[] = { 4800, 9600, 19200, 38400, 57600 };

// Auto-status (power telemetry), 21 16 b3 b4 / read 11 16. Tested on this
// 998 (firmware 1208) 2026-12-15, probe r5: each setting was echoed and read
// back; with RF the tuner then sends an FF record every b4 x 100 ms
// (00 02 -> 200 ms, 10 01 -> 100 ms, 30 05 -> 500 ms), none without RF and
// none after FB. The tuner was found at 00 00 (records only at wake / flag
// change / RF off). b3's meaning is unknown. FlexWeb sets 00 02: 5 a second.
inline constexpr quint8 kTelemetryB3 = 0x00, kTelemetryB4 = 0x02;
QByteArray autoStatusCommand(quint8 b3, quint8 b4);
QByteArray queryCommand(Query q);

// L is a count of 0.095 uH steps (the smallest coil on the schematic:
// .095 .095 .19 .38 .76 1.52 3.04 6.08 12.16 uH). Every L read so far is
// steps x 9.5 hundredths, truncated (0.85 = 9, 0.95 = 10, 2.37 = 25,
// 3.13 = 33). Set L (21 01) takes the step count in BCD: on 2026-12-15
// 21 01 01 05 (105 steps) was answered 21 01 00 33 and L read 3.13 uH
// (33 steps - clamped, probably by the LC limit), 21 01 03 03 and 03 23
// (over 255 steps) got error 03.
inline constexpr int kLStepMax = 255;
inline int lSteps(int hundredths) { return int(hundredths / 9.5 + 0.5); }
inline int lHundredths(int steps) { return int(steps * 9.5); }
// C steps -> pF as the tuner reads it (15.5 pF a step, truncated).
inline int cPfFromSteps(int steps) { return steps * 31 / 2; }

// The writes (see the header comment). value: pF for SetC, 0.01 uH for
// SetL (sent as the nearest step count), 1 / 2 for Antenna, 0 / 1 for AmpRelay and TuningMode (1 = semi),
// a step count for CUp / CDown / LUp / LDown (0 = one step, at most
// kStepCountMax), unused otherwise. Empty when value is out of range.
enum class Control { SetC, SetL, CUp, CDown, LUp, LDown, Antenna, AmpRelay, TuningMode, StoreMemory,
                     Bypass, CSideToggle,
                     NativeToggle };  // 05 01: the front panel's bypass toggle (never repeated)
inline constexpr int kStepCountMax = 999;
QByteArray controlCommand(Control c, int value);
// The read that shows what a write did; false for StoreMemory and Bypass
// (checked with more than one read).
bool readbackFor(Control c, Query *q);
// The value a read reply carries (pF, 0.01 uH, antenna 1/2, relay 0/1,
// mode byte); -1 when it is not that reply or not BCD.
int replyValue(const QByteArray &frame, Query q);
QByteArray frame4(quint8 b1, quint8 b2, quint8 b3, quint8 b4);
// True when frame is the reply to q: its function / sub-function, or an
// error frame (00 01 cc 00).
bool isReplyTo(const QByteArray &frame, Query q);

struct Reading {
    bool valid = false;
    quint16 fwd = 0, ref = 0;
    quint8 flags = 0;
    bool noValue = false;      // forward 0.1-0.2 W, nothing reflected: no RF (noise floor)
    qint64 atMs = 0;
};

struct Status {
    bool rfConfirmed = false; // powered live sample since last sleep
    bool awake = false;        // RF present (or woken by a byte)
    bool tuning = false;
    QString tuneBy;            // "auto" / "command"
    qint64 tuneStartMs = 0;
    qint64 lastTuneMs = 0;     // duration of the last completed tune
    QString lastTuneResult;    // "finished" / "interrupted" / "failed: ..."
    QString lastTuneRaw;       // b3 b4 of the tune-finished frame (06 00), hex as received:
                               // SWR x10 (2026-12-22: 00 26 with 10 40 = 2.6 beside it)
    double lastTuneSwr = 0;    // the same as a number, 0 = none; only from a tune with RF (06 00
                               // without one is an old result answered again)
    // The match in use is no longer that tune's: another L or C since (a
    // memory recall on a new band sends no tune frame, 2026-12-22 13:20).
    bool lastTuneOld = false;
    int lastTuneC = -1;        // pF / uH x100 first read after it
    int lastTuneL = -1;
    int targetSwr10 = -1;      // read with 11 08 (-1 not read)
    qint64 lastTuneEndMs = 0;
    int tunesCompleted = 0;
    bool flagsKnown = false;
    quint8 flags = 0;
    Reading live;              // mid-over status record (current carrier)
    Reading lastOver;          // key-down record: the previous over
    bool keydownRecord = false; // the last record was that key-down record
    int lastError = -1;        // last 00 01 cc 00 code
    qint64 overloadAtMs = -1;  // the tuner's overload notice (not a register value), -1 = none
    int overloads = 0;
    int capPf = -1;            // read with 10 41 (-1 = not read yet)
    double indUh = -1;         // read with 10 42
    int antennaSel = 0;        // read with 11 03 (1 / 2, 0 = not read)
    int ampRelay = -1;         // read with 11 06 (1 on, 0 off, -1 not read)
    int tuningMode = -1;       // read with 11 14 (raw byte, -1 not read)
    int autoStatus = -1;       // read with 11 16: b3 << 8 | b4 (-1 not read)
    int cSteps = -1;           // read with 11 00, or a C step reply (-1 not read)
    int lStepCount = -1;       // read with 11 01, or an L step reply
    int cSide = -1;            // read with 11 02 or a 04 reply: 0 transmitter, 1 antenna
    // The tuner moved L, C and the C side itself (a tune, or its memory put
    // back at key-down) and does not say where to: the values above are from
    // before it until each is read or stepped. Shown as unknown; what the
    // commands go by is not changed.
    bool cOld = false, lOld = false, sideOld = false;
    void lcMoved() { cOld = lOld = sideOld = true; }
    int stickyTune = -1;       // read with 11 05 (1 on, 0 off, -1 not read)
    int network = -1;          // read with 10 43, or a 05 01 reply (1 engaged, 0 bypass)
    int ampPermit = -1;        // read with 10 44 (provisional)
    double swrRead = -1;       // read with 10 40
    qint64 swrAtMs = 0;
    bool swrWithRf = false;    // 10 40 answered while RF was confirmed, in this over
    qint64 rfSinceMs = 0;      // when rfConfirmed last became true
    int lastToggle = -1;       // b3 of the last 05 01 reply (0 now bypass, 1 now engaged)
    qint64 lcAtMs = 0;         // when the last of these replies came
    int freqKhz = -1;          // read with 11 80: last RF frequency measured (0 = none yet)
    qint64 freqAtMs = 0;
    int baudCode = -1;         // read with 11 15
    QString lastFrame;         // hex of the last frame of any kind
};

// Folds decoder events into a Status. Timestamps are the caller's clock.
class Tracker {
public:
    void apply(const Event &e, qint64 nowMs);
    const Status &status() const { return st_; }
    void reset() { st_ = Status(); expectKeydown_ = false; polling_ = false; }
    // While a read is in flight the FA it causes is not RF: it must not
    // mark the tuner awake or make the next record the previous over.
    void setPolling(bool on) { polling_ = on; }
    // A wake whose FB never came (a lost byte): asleep again, RF unknown
    // rather than off - only so the reads can resume.
    void expireAwake() { st_.awake = false; st_.rfConfirmed = false; st_.live = Reading(); expectKeydown_ = false; }
private:
    Status st_;
    bool expectKeydown_ = false;
    bool polling_ = false;
};

// The {type:"tuner"} snapshot sent to the page (without connection fields).
QJsonObject toJson(const Status &st, qint64 nowMs);

} // namespace Mfj998
