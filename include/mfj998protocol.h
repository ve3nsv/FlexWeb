#pragma once

// MFJ-998 IntelliTuner rear DB-9 serial protocol (factory firmware 1208),
// as decoded from passive captures at VE3NSV, 2026-12-15. Nothing here comes
// from MFJ documentation; every rule below was observed on the air.
//
// Link: 4800 8N1. The tuner sleeps between overs and talks only while awake:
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
// Flags: bit 0 antenna 2, bit 2 SWR OK (clears above the AUTO threshold),
// bit 3 always set, bit 4 tuning network in circuit (clear = bypass).
//
// The only command this code can build is the tune request
// FE FE 06 01 01 00 F8 FD (confirmed twice, 2026-12-15). Nothing else is
// ever sent: the firmware's other functions are undocumented and may write
// to the tuner's memories.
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
private:
    QByteArray buf_;
};

// Flags byte
inline bool flagAntenna2(quint8 f) { return f & 0x01; }
inline bool flagSwrOk(quint8 f)    { return f & 0x04; }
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

// The one command: start a tune. The tuner tunes only with RF present.
QByteArray tuneCommand();

struct Reading {
    bool valid = false;
    quint16 fwd = 0, ref = 0;
    quint8 flags = 0;
    bool noValue = false;      // forward 0.1-0.2 W, nothing reflected: no RF (noise floor)
    qint64 atMs = 0;
};

struct Status {
    bool awake = false;        // RF present (or woken by a byte)
    bool tuning = false;
    QString tuneBy;            // "auto" / "command"
    qint64 tuneStartMs = 0;
    qint64 lastTuneMs = 0;     // duration of the last completed tune
    QString lastTuneResult;    // "finished" / "interrupted" / "failed: ..."
    double lastTuneSwr = 0;    // SWR in the tune-finished frame (BCD tenths), 0 = none
    qint64 lastTuneEndMs = 0;
    int tunesCompleted = 0;
    bool flagsKnown = false;
    quint8 flags = 0;
    Reading live;              // mid-over status record (current carrier)
    Reading lastOver;          // key-down record: the previous over
    int lastError = -1;        // last 00 01 cc 00 code
    QString lastFrame;         // hex of the last frame of any kind
};

// Folds decoder events into a Status. Timestamps are the caller's clock.
class Tracker {
public:
    void apply(const Event &e, qint64 nowMs);
    const Status &status() const { return st_; }
    void reset() { st_ = Status(); expectKeydown_ = false; }
private:
    Status st_;
    bool expectKeydown_ = false;
};

// The {type:"tuner"} snapshot sent to the page (without connection fields).
QJsonObject toJson(const Status &st, qint64 nowMs);

} // namespace Mfj998
