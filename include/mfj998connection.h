#pragma once

// MFJ-998 IntelliTuner on a serial port (rear DB-9, 8N1 at the tuner's own
// rate: "COM12@57600" pins it, a bare port name finds it - the last rate that
// answered first, then 4800 / 9600 / 19200 / 38400 / 57600, a wake byte each,
// never a write). It runs on a thread of its own (webServer::configureMfj998):
// nothing on the web thread can delay a frame inside the tuner's ~100 ms
// awake window. Listens to
// what the tuner reports by itself and publishes it as a {type:"tuner"}
// snapshot. It writes only:
//  - the tune request (Mfj998::tuneCommand), when the operator has enabled
//    it ([Tuner] Mfj998AllowTune=true), the tuner is awake (RF on the line)
//    and not already tuning;
//  - the reads (Mfj998::queryCommand), unless [Tuner] Mfj998Reads=false: all
//    of them 2 s after the port opens and every 60 s, the quick set (C, L,
//    side, antenna, network, last RF frequency) 0.5 s after each over, tune
//    or front-panel key ends, only while the tuner sleeps, the rig is not
//    transmitting and the line has been quiet for 0.4 s. Each read is its
//    own wake: 00, FA, the frame 30 ms after the 00 (5 ms after FA at
//    least), reply, then the tuner's FB and 20 ms before the next 00 (250 ms
//    when no FB comes: a wake before FB found the tuner still awake and went
//    unanswered, v0.5 capture 2026-12-20). A read with no reply is read once
//    more after a fresh wake; RF ends the round. On the air a read waits for
//    the tuner's next FF report and goes 30 ms after its 00 (one per report);
//    an on-air write goes 18 ms after its 00, RF and power checked again;
//  - the writes (Mfj998::controlCommand: set C / L, C up / down, antenna,
//    amp relay, tuning mode, store memory) when [Tuner] Mfj998AllowControl
//    =true, each followed by the read that shows what it did. Only with no
//    RF on the line and the rig not transmitting (a relay switched under
//    power can weld or burn), never while tuning; RF arriving stops them.
//    A write is never sent twice on its own (a lost reply plus a resend
//    would move twice): the read-back says what happened. A reply counts
//    only if it is the request's own function and sub-function (or an
//    error): a late or unasked frame never answers a write.
// See mfj998protocol.h.

#include "mfj998protocol.h"

#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QString>

class QSerialPort;
class QTimer;

class Mfj998Connection : public QObject {
    Q_OBJECT
public:
    explicit Mfj998Connection(QObject *parent = nullptr);
    ~Mfj998Connection() override;

    void open(const QString &portName);
    void close();
    bool isOpen() const;
    QString portName() const { return portName_; }

    void setTuneAllowed(bool on) { tuneAllowed_ = on; }
    bool tuneAllowed() const { return tuneAllowed_; }
    void setReadsEnabled(bool on);
    void setControlAllowed(bool on) { controlAllowed_ = on; }
    bool controlAllowed() const { return controlAllowed_; }
    // Queues one write and its read-back. Returns false with a reason
    // ("nocontrol", "offline", "rf", "transmitting", "tuning", "busy",
    // "range") when it does not.
    bool requestControl(Mfj998::Control c, int value, QString *reason);
    // BYPASS and RESTORE, receive only, with the tuner's own toggle (05 01,
    // the front panel's short press; 2026-12-18 Toggle capture: from engaged
    // it answers 00 and bypasses, again it answers 01 and puts back the
    // unsaved match). Bypass reads C / L steps, side, antenna and network
    // (10 43) first and keeps them for this session only; restore is offered
    // only while nothing since could have changed what the tuner holds (RF,
    // a tune, any other control, a flag change, reconnect) and re-reads all
    // of it before the one 05 01. The toggle is never repeated: no reply is
    // reported, not retried. 05 00 is not used (after it a toggle stays
    // bypassed, Recall 2026-12-18 22:25).
    // [Tuner] RelayStepRestore=true keeps the older 05 00 bypass and the
    // relay-step restore (02 00 / 03 00 / 04 00) until the native one is
    // verified on the station. Reasons as requestControl, plus "bypassed",
    // "lcunknown", "nosaved", "notbypass".
    bool requestBypass(QString *reason);
    bool requestRestore(QString *reason);
    static constexpr double kTunerRatedWatts = 1500.0; // manual: 1500 W SSB/CW
    static constexpr double kHotMaxWatts = 20.0;     // MFJ-998 manual: manual tuning under 20 W
    // MFJ-998 manual, specifications: maximum power while tuning 100 W with
    // foldback (the Flex folds back on SWR), 20 W without; the tuner stops a
    // tune over 75 W with SWR over 3.0 ("QRP").
    static constexpr double kTuneMaxWatts = 100.0;
    static constexpr double kTuneHighSwrWatts = 75.0;
    static constexpr qint64 kHotPowerFreshMs = 1000;

    // Power telemetry (auto-status, 21 16 b3 b4). Only the three settings
    // tested on the tuner (2026-12-15) are accepted: 0x0002 (A, 200 ms),
    // 0x1001 (B, 100 ms), 0x3005 (C, 500 ms). b4 is the interval in 100 ms
    // steps; b3 is not known. Written in receive only, read back; kept until
    // changed (0x0002 again after a restart). Reasons as requestControl, plus
    // "untested" for any other value.
    bool requestTelemetry(int config, QString *reason);
    static bool telemetryTested(int config) { return config == 0x0002 || config == 0x1001 || config == 0x3005; }
    // Diagnostic: every raw FF record logged; the page shows the raw
    // reading (no smoothing).
    void setDiagnostic(bool on);
    // Since the last report with power, ms; -1 = none this session.
    qint64 msSincePower() const { return poweredRecordMs_ < 0 ? -1 : clock_.elapsed() - poweredRecordMs_; }

    // Sends FE FE 06 01 01 00 F8 FD once. Returns false with a reason
    // ("disabled", "offline", "norf", "tuning", "busy") when it does not.
    bool requestTune(QString *reason);

    // The radio is transmitting (MOX, TUNE, a footswitch, another program):
    // no background reads until it is not. Says only when to be quiet - no
    // reading, limit or setting of the tuner goes by it.
    void setRadioKeyed(bool on);
    // The operator's tick box, on by default. Off = the reads on the air as
    // they were until 1.0.345, to compare the radio's silences with and
    // without them (2026-12-30).
    void setQuietOnAir(bool on);

    // The current snapshot: decoded state plus connection fields.
    QJsonObject snapshot() const;

    // The tuner on a cable in the FlexRadio's rear USB port (open("flexusb")).
    bool radioLink() const { return radioLink_; }
    // The --mfj998 values that mean "through the radio" instead of a port.
    static bool isRadioPort(const QString &port) {
        const QString p = port.trimmed().toLower();
        return p == QLatin1String("radio") || p == QLatin1String("flexusb");
    }
public slots:
    void setRadioLink(const QString &serial, bool up);
    void radioData(const QString &serial, const QByteArray &bytes);

signals:
    void statusChanged(const QJsonObject &snapshot);
    void portError(const QString &message);
    void radioWrite(const QString &serial, const QByteArray &bytes);

private:
    void onReadyRead();
    void radioCommandWake();
    void feed(const QByteArray &data);
    void tx(const QByteArray &bytes);
    void linkLost(const QString &why);
    bool radioLink_ = false, radioUp_ = false;
    QString radioCable_;
    QByteArray lastReply_;
    qint64 lastReplyMs_ = -1;
    void tryOpen();
    void publish();
    // Event-driven refresh (2026-12-22 handoff): the fields an event may
    // have changed are marked pending, each with a generation; a busy line
    // delays the reads, never drops them. A read clears its field only if
    // no newer event marked it again since the frame went out.
    enum Field : quint32 {
        FieldC = 1u << 0, FieldL = 1u << 1, FieldSide = 1u << 2, FieldNetwork = 1u << 3,
        FieldAntenna = 1u << 4, FieldSticky = 1u << 5, FieldMode = 1u << 6, FieldRelay = 1u << 7,
        FieldPermit = 1u << 8, FieldFreq = 1u << 9, FieldAutoStatus = 1u << 10, FieldBaud = 1u << 11,
        FieldTarget = 1u << 12 };
    static constexpr int kFieldCount = 13;
    static constexpr quint32 kAllFields = (1u << kFieldCount) - 1;
    // FA ... FB with no RF: a front-panel key (which one is never known).
    static constexpr quint32 kPanelFields = FieldC | FieldL | FieldSide | FieldSticky;
    // A tune, a recall at key-down, a network or antenna change.
    static constexpr quint32 kMatchFields = FieldC | FieldL | FieldSide;
    // The once-a-minute check: not what every status report already says
    // (network, antenna, mode, amp enable: ~3500 reads, never a difference,
    // 2026-12-30). Those are read on connect and to check a command.
    static constexpr quint32 kRoutineFields = kAllFields & ~quint32(FieldNetwork | FieldAntenna | FieldMode | FieldPermit);
    static constexpr int kUnkeyTailMs = 300;        // reports still on their way at unkey
    static constexpr int kForeignRfQuietMs = 2000;  // power, the radio not keyed: this long without
    bool radioKeyed_ = false;
    bool quietOnAir_ = true;
    int tuneFrames_ = 0;                            // 06 frames seen, ever (quiet off)
    qint64 radioUnkeyMs_ = -1;
    quint64 operatorTuneEpoch_ = 0;                 // the over in which the operator's TUNE went out
    int airWaitMs() const;
    struct Op;
    static bool background(const Op &op);
    static int fieldIndex(Mfj998::Query q);     // -1: not a refreshed field (steps, SWR)
    static Mfj998::Query fieldQuery(int index);
    static const char *fieldName(int index);
    // Mark fields pending. trailing: a repeated panel event pushes its own
    // deadline back (bursts merge); otherwise the earliest deadline is kept.
    void invalidate(quint32 fields, const char *why, int delayMs, bool trailing);
    void armPump();                  // the timer for the next eligible read round
    void startPoll();                // the pump: one round of the pending fields, when allowed
    quint32 pendingFields_ = 0;      // read wanted
    quint32 staleFields_ = 0;        // the last read of it failed: the shown value is old
    quint32 fieldGen_[kFieldCount] = {};
    qint64 urgentDueMs_ = -1, trailDueMs_ = -1;
    int bgRetries_ = 0;              // background retries since the last event (one, after 2 s)
    quint64 session_ = 0;            // a reply from before a reconnect clears nothing
    bool roundFull_ = false;         // this round reads every field (confirms a locked write)
    int refreshFlags_ = -1;          // FF flags as last seen by the refresh (-1: not yet)
    bool burstRf_ = false;           // this wake carried RF (an over): its end reads 11 80
    qint64 lastTxMs_ = -100000;      // our last byte on the line (an FA soon after it is ours)
    // Counts for the replay tests and the diag log.
    struct RefreshStats { int events = 0, rounds = 0, reads = 0, cleared = 0, superseded = 0,
                          failed = 0, retries = 0, queueMax = 0; qint64 lastPanelFbMs = -1, lcAfterFbMs = -1; };
    RefreshStats refreshStats_;
    QString lastRefreshWhy_;
    void pollStep();               // next wake for the query at the head
    void pollTimeout();
    void endPoll(const char *why); // nullptr = finished normally

    enum class PollState { Idle, WaitWake, WaitReply, WaitSleep, Gap,
                           WaitRecord,     // on the air: a read waits for the tuner's next FF report
                           RadioFb };   // on the air: a read waits for the tuner's next FF report
    static constexpr int kFrameAfterWakeMs = 30;   // the frame >= 30 ms after its 00 ...
    static constexpr int kFrameAfterFaMs = 5;      // ... and >= 5 ms after FA
    static constexpr int kGuardAfterFbMs = 20;     // the next 00 after the tuner's FB
    static constexpr int kNoFbFallbackMs = 250;    // no FB after a reply: carry on after this
    static constexpr int kHotWriteDelayMs = 18;    // on the air: a write 18 ms after its 00
    static constexpr int kHotReadDelayMs = 30;     // on the air: a read 30 ms after its 00
    static constexpr int kRecordWaitMs = 300;
    static constexpr int kRadioPartMs = 150;       // through the radio: how long the rest of a report cut in two is waited for
    static constexpr int kRecordSilenceMs = 1000;   // keyed, no report this long: probably tuning, nothing is sent
    qint64 recordWaitFromMs_ = 0;
    static constexpr int kReplyTimeoutMs = 850;     // v0.7 app
    static constexpr int kReadRetries = 2;          // a missed read, read again twice
    static constexpr int kWakeAbortRetries = 2;
    static constexpr int kZeroPowerMaxAgeMs = 1500; // before a toggle
    static constexpr int kZeroPowerRereadMs = 900;  // older: read 10 43 again for a fresh report
    static constexpr int kNoRfBeforeToggleMs = 1200;
    static constexpr int kPeakWindowMs = 1200;      // no peak of 20 W or more in this window
    static constexpr double kCarrierMinWatts = 5.0; // on-carrier actions: 5 W ...
    static constexpr int kPowerUnknownHoldMs = 2000;// a report with bad digits holds the controls
    static constexpr int kQuietBeforeReadMs = 400;  // a background round: no RF / reply bytes for this long
    static constexpr int kPanelDelayMs = 500;       // after a front-panel FB (bursts within it merge)
    static constexpr int kBgRetryMs = 2000;         // a failed background round: once more after this
    // Through the radio's USB port (FLEX-6400 bench, 2026-12-27).
    static constexpr int kRadioWakeZeros = 21;         // a read: this many 00 then the frame, one write (44 ms at 4800)
    static constexpr int kRadioFrameAfterWakeMs = 55;  // a command: FA, a second 00, the frame this long after it
    static constexpr int kRadioOwnFaMs = 450;          // our wake's FA came back 42-233 ms later
    static constexpr int kRadioExtraMs = 300;          // on top of every reply timeout
    static constexpr int kOwnFaMs = 300;            // an FA this soon after our byte is our wake's
    static constexpr int kRxQuietMs = 4;            // no byte for this long before a frame goes
    static constexpr int kFrameWindowMs = 80;       // the frame within 80 ms of the wake      // on the air: no FF report in this long, read anyway

    QSerialPort *port_ = nullptr;
    QTimer *reopenTimer_ = nullptr;
    QTimer *tickTimer_ = nullptr;      // keeps the tune clock moving on the page
    QString portName_;
    QString lastError_;
    bool tuneAllowed_ = false;
    bool readsEnabled_ = true;
    int telemetryTries_ = 0;       // an untested auto-status setting logged (once a connection)
    int telemetryTarget_ = 0x0002; // the auto-status setting kept on the tuner
    bool diag_ = false;
    qint64 diagPrevRecMs_ = -1;
    struct OverStats { int n = 0; double sum = 0, max = 0, refMax = 0; qint64 startMs = 0; };
    OverStats over_;
    OverStats lastOverStats_;      // the last over that had readings
    // Powered records before RF is confirmed (the key-down record, a lone
    // SSB syllable): kept, and folded into the over once it is confirmed
    // within kOverHoldMs. Never dropped from the meter data.
    OverStats pending_;
    qint64 pendingLastMs_ = -1;
    bool pendingHostWake_ = false; // the wake was ours (a read in flight)
    void flushPending(qint64 now, bool fold);
    // On SSB the tuner sleeps ~100 ms into every pause between words. A gap
    // under kOverHoldMs is the same over: one log line, and the page keeps
    // RF and the last reading (rfHeld) instead of flickering to IDLE. The
    // tracker's own awake stays raw: tune, the 20 W gate and the wake byte
    // go by it.
    static constexpr int kOverHoldMs = 1500;
    QTimer *overEndTimer_ = nullptr;
    bool overOpen_ = false;
    qint64 overLastMs_ = 0;        // when the tuner last went to sleep in this over
    Mfj998::Reading heldLive_;     // the over's last reading with power
    void endOver();
    double tunerPowerW_ = -1;      // the tuner's own forward power (auto-status records)
    qint64 tunerPowerAtMs_ = -1;
    bool powerNow(double *w) const;   // the tuner's own reading, if fresh
    QTimer *pollTimer_ = nullptr;      // when the next round starts
    QTimer *periodicTimer_ = nullptr;  // every 60 s
    QTimer *stepTimer_ = nullptr;      // timeouts and gaps inside a round
    PollState pollState_ = PollState::Idle;
    struct Op {
        QByteArray frame;
        quint8 fn = 0, sub = 0;
        bool write = false;
        bool readback = false;     // the read that checks the write before it
        bool sent = false;         // the frame has gone out
        bool afterNoReply = false; // read-back of a write that got no reply
        bool chain = false;        // may follow the previous reply in the same wake (BYPASS: reads and
                                   // 05 00, all safe to send twice)
        bool chained = false;      // this send went without a wake byte
        bool chainRetried = false; // ... and was sent again with one
        bool wakeRetried = false;  // (unused)
        int readRetries = 0;       // a read with no answer: read again, twice at most
        int wakeAborts = 0;        // FB came before the frame: woken again, twice at most
        int freshReads = 0;        // gate: 10 43 read again for a fresh 0 W report (twice at most)
        bool hot = false;          // L / C on the air (20 W or less): no wake byte while the tuner is awake
        int expect = -1;           // readback: the value the write asked for (-1 = report only)
        int before = -1;           // readback: the value before the write
        Mfj998::Query query = Mfj998::Query::Capacitance;
        QString label;
        int group = 0;             // 1 bypass, 2 restore: a refused write drops the rest of its group
        bool saveSteps = false;    // the bypass write: keep the steps just read before sending it
        int sideTarget = -1;       // a C side read: toggle (04 00) when it differs from this
        bool summary = false;      // the group's last read-back: report the whole result
        bool gate = false;         // native 05 01 (group 3 bypass / 4 restore): checked just before sending
        quint64 seq = 0;           // set when it goes on the line
        int field = -1;            // fieldIndex(query) for a read
        quint32 gen = 0;           // fieldGen_[field] when the frame went out
        quint64 session = 0;       // session_ then
    };
    int replyTimeoutMs(const Op &op) const;
    void sendOnAir(const QByteArray &frame, int delayMs);   // 00, then the frame delayMs later
    void sendHotHead(int delayMs);   // the head op on the air: 00, the frame after delayMs, then its timeout
    void sendHeadFrame();            // the head op's frame now, then its timeout
    quint64 opSeq_ = 0;              // the op on the line (a delayed send checks it is still the head)
    quint64 headSeq_ = 0;
    qint64 wakeSentMs_ = -1;         // our last wake byte
    bool gateHead();               // BYPASS: keep the steps before 05 00; false = round ended
    void chainNext();              // send the next chain op while the tuner is still awake
    void markAnswer();             // the tuner answered: clears NO ANSWER
    void readOnAir(const QString &label); // keyed: read C / L / side on the air (after the operator's TUNE)
    qint64 chainSentMs_ = -1, lastWakeMs_ = -1;
    void finishGroup(const Op &op);
    void loadSaved();
    void storeSaved();
    // The setting kept by the last BYPASS (-1 = none). Relay-step mode only.
    int savedC_ = -1, savedL_ = -1, savedSide_ = -1;
    bool relayStepRestore_ = false;    // [Tuner] RelayStepRestore: the older 05 00 / relay-step pair
    bool requestBypassRelay(QString *reason);
    bool requestRestoreRelay(QString *reason);
    bool requestNativeBypass(QString *reason);
    bool requestNativeRestore(QString *reason);
    // What the tuner held when 05 01 bypassed it (this session only).
    struct NativeSnap { bool valid = false; int c = -1, l = -1, side = -1, ant = -1, flags = -1, cPf = -1, lH = -1; };
    NativeSnap nativeSnap_;        // valid = RESTORE (05 01) may be offered
    NativeSnap nativeTaking_;      // taken at the bypass gate, kept once verified
    NativeSnap nativeTarget_;      // what a restore must read back
    // What the tuner read before the last verified bypass, kept on disk: a
    // RESTORE after a restart or reconnect is compared with it, and the page
    // warns when the tuner came back with another setting.
    NativeSnap bypassRef_;
    QString restoreDiff_;
    void storeBypassRef();
    void noteRestored();
    int nativeReply_ = -1;         // b3 of this group's 05 01 reply (-1 none, -2 another frame)
    void invalidateNative(const QString &why);
    int tunesSeen_ = 0;            // tunes completed: a new tune forgets the saved setting
    QVector<Op> pollQueue_;
    QVector<Op> controlOps(Mfj998::Control c, int value, bool hot) const;
    void enqueue(const QVector<Op> &ops);
    bool controlAllowed_ = false;
    QJsonObject lastCommand_;
    void commandResult(const QString &label, const QString &result, bool ok);
    static Op readOp(Mfj998::Query q);
    qint64 lastRxMs_ = -100000;
    int pollFailures_ = 0;
    qint64 lastTuneRequestMs_ = 0;
    qint64 zeroRecordMs_ = -1, poweredRecordMs_ = -1;   // last FF record without / with power
    qint64 invalidRecordMs_ = -1;                       // last one with bad BCD (power unknown)
    qint64 lastAnyRxMs_ = -1;
    QVector<QPair<qint64, double>> peaks_;
    // The tuner's powered readings since it last slept or read 0 W: TUNE
    // needs a steady carrier (the radio's TUNE, a held key), not speech -
    // on SSB the power swings through 5-100 W and the key flickered.
    QVector<QPair<qint64, double>> carrier_;
    static constexpr int kSilentTuneMs = 90000;     // the same after a report with power: it may be tuning (44 s seen)
    static constexpr int kLostFbMs = 2000;          // awake with nothing from the tuner this long: its FB was lost
    static constexpr int kFaWaitMs = 350;           // FA after our 00 (integration handoff: about 350 ms)
    static constexpr int kSteadyMs = 500;           // steady for this long
    static constexpr double kSteadyRatio = 0.8;     // lowest reading at least 80 % of the highest
    bool steadyCarrier() const;
    // RF now, a pause inside an over (the tuner sleeps ~100 ms into every
    // SSB pause), or within kOverHoldMs of the last powered reading: no
    // relay may switch (it would switch under RF at the next word), and the
    // tuner puts its own match back at unkey.
    qint64 lastByteMs_ = -1;   // the last byte of any kind from the tuner
    bool rfRecent() const;
    void notePeak(qint64 nowMs, double w);
    double peakRecent() const;
    bool powerUnknown() const;
    const char *carrierRefusal(bool store) const;
    // Why TUNE is not available now, or nullptr (also the page's lit TUNE).
    const char *tuneRefusal() const;
    QString lockReason_;                                // a sent write unanswered: controls held
    quint64 roundId_ = 0, lockRound_ = 0;
    bool controlsLocked() const;
    void lockControls(const QString &why);
    qint64 overRatedMs_ = -1;                           // last power over kTunerRatedWatts
    // The tuner's overpower bypass: the network bit drops within
    // kOverpowerBypassMs of a reading at or over kOverpowerWatts. Shown until
    // the network is in again.
    static constexpr double kOverpowerWatts = 1500.0;
    static constexpr qint64 kOverpowerBypassMs = 3000;
    qint64 highPowerMs_ = -1;
    double highPowerW_ = 0, overpowerW_ = 0;
    bool overpowerBypass_ = false;
    void noteRated(qint64 nowMs, double w, const char *src);
    int tunerBand_ = -1, tunerKhz_ = -1;
    void noteTunerFrequency(int khz);   // 11 80: a band change clears RESTORE
    void sendFrameWhenQuiet(quint64 seq);
    int lastFlags_ = -1;
    bool tunePending_ = false;    // TUNE pressed during background reads: sent when they end
    void sendTune();
    // The serial rate: pinned ("COM12@57600"), else found by a wake byte at
    // each rate in turn, starting with the last one that answered.
    int baud_ = 4800;
    int baudPinned_ = 0;
    bool baudLocked_ = false;          // the tuner answered at baud_ on this connection
    int baudTried_ = 0;                // rates tried without an answer since the last one
    bool nextBaud();                   // auto: move to the next rate; false = pinned
    quint64 rfEpoch_ = 0;        // invalidate callbacks across sleep and reconnect
    qint64 lastAnswerMs_ = -1;         // the tuner last answered us (FA to our wake, or a reply)
    int silentRounds_ = 0;             // rounds in a row without an answer
    bool noAnswer_ = false;            // its last wake / command went unanswered: NO ANSWER, checked every 10 s
    bool rfRecordLogged_ = false;      // "record during a command" logged for the op on the line
    QElapsedTimer clock_;
    Mfj998::Decoder decoder_;
    Mfj998::Tracker tracker_;
};
