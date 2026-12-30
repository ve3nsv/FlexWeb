#ifndef FLEXCOMMANDER_H
#define FLEXCOMMANDER_H

// rigCommander for FlexRadio Systems SDRs (FLEX-6000 / FLEX-8000 / Aurora).
//
// Unlike the CI-V / CAT rigs, a Flex is a network server with no front-panel
// VFO for wfweb to poll: the client owns a *slice* (receiver) on a
// *panadapter*, subscribes to status, and gets everything pushed to it.
//
//   TCP 4992  SmartSDR API: commands out, responses + status in
//   UDP       VITA-49 from the radio to our port: panadapter FFT, meters,
//             RX audio (remote_audio_rx, float32 24 kHz)
//   UDP 4991  VITA-49 to the radio: DAX TX audio (float32 24 kHz)
//
// flexCommander maps wfweb's funcs onto that model: VFO A = our slice, the
// scope = our panadapter's FFT, browser audio <-> remote_audio_rx / dax_tx.
// GET requests from the queue are answered from the pushed state.
//
// Protocol details come from AetherSDR (https://github.com/aethersdr/AetherSDR,
// GPLv3) via flexprotocol.h.

#include "peaklimiter.h"
#include "rigcommander.h"
#include "flexprotocol.h"
#include "rxnr.h"

#include <QTcpSocket>
#include <QSslSocket>
#include "smartlinkclient.h"
#include <QUdpSocket>
#include <QHostAddress>
#include <QTimer>
#include <QSet>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QJsonArray>
#include <functional>
#include <memory>
#include "nnrfilter.h"

struct SpeexResamplerState_;
class flexRxDsp;
class QThread;

class flexCommander : public rigCommander
{
    Q_OBJECT

public:
    explicit flexCommander(rigCommander* parent = nullptr);
    explicit flexCommander(quint8 guid[GUIDLEN], rigCommander* parent = nullptr);
    ~flexCommander();

public slots:
    // FreeDV / RADE decoding the receive audio: a speech model must not
    // touch the modem signal, whatever the page asked (punch list 34c).
    void setNnrHold(bool hold) { nnrHold = hold; }
    // A remote receiver or the vote is heard: the noise reduction runs on
    // that audio in webServer, after the vote - the radio's own stays off.
    void setNnrRemote(bool on) { nnrRemote = on; }
    // Punch list 90: the operator's MIC level (webServer, from the page or
    // QSettings). Every session reset goes back to it, so a temporary
    // digital-mode level ends with its session and a late reset of an old
    // session restores the right level instead of overwriting it.
    void setSessionModLevel(int level) { sessionModLevel = qBound(0, level, 255); }
    void process() override;
    void commSetup(rigTypedef rigList, quint16 rigCivAddr, QString rigSerialPort, quint32 rigBaudRate, QString vsp, quint16 tcp, quint8 wf) override;
    void commSetup(rigTypedef rigList, quint16 rigCivAddr, udpPreferences prefs, audioSetup rxSetup, audioSetup txSetup, QString vsp, quint16 tcp) override;
    void closeComm() override;
    void setPTTType(pttType_t ptt) override;

    void powerOn() override;
    void powerOff() override;

    void setRigID(quint16 rigID) override;
    void setCIVAddr(quint16 civAddr) override;

    void handleNewData(const QByteArray& data) override;
    void receiveBaudRate(quint32 baudrate) override;

    void receiveCommand(funcs func, QVariant value, uchar receiver) override;

    // FUNC > EQ and FUNC > PROC on the page (webServer::flexDspSet). Keys:
    // rxEqOn / txEqOn (value 0/1), rxEqBand / txEqBand (index 0-7, value
    // -10..10 dB), rxEqFlat / txEqFlat, proc (0/1), procLevel (0 NOR, 1 DX,
    // 2 DX+), dexp (0/1), dexpLevel (0-100), micLevel (0-100), txLo / txHi
    // (TX filter edges, Hz).
    void setFlexDsp(QString key, int index, int value);
    // The radio's memories (MEMORIES applet): action "apply" / "create" /
    // "set" / "remove"; fields name, group for create and set.
    void flexMemoryCommand(QString action, int id, QJsonObject fields);
    // USB-serial cables in the radio's rear USB ports (usb_cable). Bytes for
    // a passthrough cable, one setting of a cable, and "report them all again"
    // (the radio pushes no status for a speed / framing change).
    void usbCableWrite(QString serial, QByteArray bytes);
    void usbCableSet(QString serial, QString key, QString value);
    void usbCableRefresh();
    // Punch list 53: PTT (kind 0, xmit) and the TUNE carrier (kind 1) from the
    // web server, straight here - not through the cachingQueue's 70 ms tick.
    // stampMs: when the server got the press (epoch ms; 0 = no age check).
    // A key-up older than kTxStaleMs is dropped, never sent late; an unkey is
    // always sent. One command per kind in flight: presses meanwhile collapse
    // to the latest state, sent when the radio answers (like AetherSDR's
    // TxCoordinator / FlexPttWireSession).
    void txRequest(int kind, bool on, qint64 stampMs, QString who);

signals:
    // The radio's EQ and TX audio processing, as the page shows it.
    void flexDspState(QJsonObject state);
    // The radio's memory list, every time it changes (coalesced).
    void flexMemories(QJsonArray list);
    // One cable as the radio reports it (only the keys in that status), or
    // removed; and the bytes a passthrough cable received.
    void usbCable(QString serial, QJsonObject fields, bool removed);
    void usbCableData(QString serial, QByteArray bytes);
    // NNR's NR GAIN reading (post / pre level, 0..1), about 5 per second
    // while NNR runs; active=false once it stops.
    void flexNnrGain(float gain, bool active);
    // The interlock reached TRANSMITTING (true) or left it (false): the page
    // keeps RX audio silent from its PTT press until the radio is on the air.
    void onAirChanged(bool onAir);
    // MultiFlex: another station transmits on this radio / has stopped.
    void otherTxChanged(bool on);
    // Another client (SmartSDR, Maestro...) disconnected us, or the radio
    // dropped us for a duplicate client id. servermain closes the LAN session
    // so wfweb stays off the radio until a browser asks to connect again.
    void evicted(QString reason);
    // The SmartSDR session is up (true) or gone (false): the terminal status
    // page shows the radio as connected only while it is up.
    void linkState(bool up);
    // The SmartLink radio list ("serial\nnickname" each) for the radio check
    // (RadioReach); known = false when the broker session is gone.
    void smartLinkRadios(bool known, QStringList radios);

private slots:
    void tcpConnected();
    void tcpDisconnected();
    void tcpError(QAbstractSocket::SocketError err);
    void tcpReadyRead();
    void udpReadyRead();
    void discoveryReadyRead();
    void pingTick();
    void reconnectTick();
    void adoptOrCreateSlice();
    void webTxAudio(const audioPacket& data);

private:
    using responseFn = std::function<void(quint32 code, const QString& body)>;

    // Connection
    void startConnect();
    void resetSession();
    quint32 sendCmd(const QString& cmd, responseFn cb = nullptr);
    void processLine(const QString& line);
    void handleStatus(const flexProtocol::message& msg);
    void handleSliceStatus(int id, const QMap<QString, QString>& kvs);
    void handlePanStatus(const QString& panId, const QMap<QString, QString>& kvs);
    void handleTransmitStatus(const QMap<QString, QString>& kvs);
    void handleMeterStatus(const QString& body);
    void adoptPan(const QString& id);
    void configurePan();
    void recenterPan();
    void createAudioStreams();
    void setStatus(const QString& message, bool connected);

    // VITA-49
    void handleFft(const QByteArray& d, const flexProtocol::vitaPacket& p);
    void handleMeters(const QByteArray& d, const flexProtocol::vitaPacket& p);
    void handleRxAudio(const QByteArray& d, const flexProtocol::vitaPacket& p);
    void logUdpStats();

    // wfweb glue
    void determineRigCaps();
    void identify();
    void report(funcs func, const QVariant& value);
    bool reportCurrent(funcs func);
    modeInfo modeFor(const QString& flexMode, int filter) const;
    QString flexModeForReg(quint8 reg) const;
    int filterNumForWidth(const QString& mode, int width) const;
    void applyFilterWidth(int widthHz);
    void sliceSet(const QString& kv);
    void setTransmit(bool on);
    struct TxLane {
        bool want = false;       // the latest state asked for
        bool sent = false;       // the last state sent to the radio
        bool known = false;      // something was sent this session
        quint32 inflight = 0;    // its sequence number, until the radio answers
        qint64 inflightAt = 0;
        qint64 wantStamp = 0;
        QString wantWho;
        bool retryArmed = false;
    } txLane[2];
    static constexpr qint64 kTxStaleMs = 300;
    static constexpr qint64 kTxInflightMs = 1000;   // no answer by then: send the latest anyway
    void txDispatch(int kind);

    // Transport
    // A QSslSocket: plain TCP on the LAN, TLS to the radio over SmartLink.
    QSslSocket* tcp = nullptr;
    QUdpSocket* udp = nullptr;
    QUdpSocket* discovery = nullptr;
    QString discoveredSerial;       // "auto": the radio found first
    // A link the radio stopped answering on is given up after this many ping
    // ticks (1 s): it survives a radio that is busy for a few seconds.
    static constexpr int kSilentTicks = 8;
    int silentTicks = 0;
    bool unkeyOnLink = false;       // lost while transmitting: xmit 0 first when it is back
    void linkTxOff();
    QTimer* pingTimer = nullptr;
    QTimer* reconnectTimer = nullptr;
    QByteArray lineBuffer;
    QHostAddress radioAddress;
    quint16 radioPort = 4992;
    quint16 radioUdpPort = 4991;
    bool useDiscovery = false;
    bool closing = false;

    // SmartLink (--smartlink <radio>, prefs.ipAddress "smartlink:<radio>"):
    // the SmartLink server brokers the session, the radio is reached on its
    // public address over TLS, and UDP is registered from our side
    // ("client udp_register") instead of "client udpport".
    bool wan = false;
    QString wanRadioName;
    smartLinkClient* smartLink = nullptr;
    smartLinkRadio wanRadio;
    QString wanHandle;
    bool wanConnectRequested = false;
    bool wanUdpConfirmed = false;
    QTimer* wanRegisterTimer = nullptr;
    QTimer* wanWatchdog = nullptr;
    void startWan();
    void wanRadioList(const QList<smartLinkRadio>& radios);
    void wanConnectReady(const QString& handle, const QString& serial);
    void wanEncrypted();
    void wanRetry(const QString& why, int ms);
    void sendUdpRegister();

    quint32 nextSeq = 1;
    QHash<quint32, responseFn> pending;
    quint32 clientHandle = 0;
    bool handshakeDone = false;     // "client gui" accepted
    bool rigIdentified = false;     // determineRigCaps() ran this session
    bool infoDone = false;          // the radio answered "info" (model name)
    bool capsLoaded = false;
    QString firmware;
    QString radioModel;
    QString radioNickname;

    // Our receiver
    int sliceId = -1;
    bool sliceCreatePending = false;
    // A reconnect (on demand, page Connect): where FlexWeb was. The radio
    // restores its own saved slice for our client id, often somewhere else
    // (40 m LSB when we left on a 2 m repeater); the adopted slice is tuned
    // back to this. 0 = nothing to resume (first connect).
    quint64 resumeHz = 0;
    QString resumeMode;
    // ... and, in FM, the repeater: shift, direction, PL tone, squelch. A
    // slice the radio restores or FlexWeb creates starts simplex with no
    // tone - the operator could not open the repeater after a reconnect.
    bool resumeFm = false;
    QString resumeRptDir, resumeToneMode;
    double resumeRptOffsetMHz = 0.0, resumeToneHz = 0.0;
    bool resumeSquelchOn = false;
    int resumeSquelchLevel = 20;
    void resumeSliceState(int id);
    QString panId;                  // "0x40000000"
    quint32 panStreamId = 0;
    quint32 rxStreamId = 0;
    quint32 txStreamId = 0;
    int txPacketCount = 0;

    // Slice state (as last reported by the radio)
    quint64 freqHz = 0;
    QString mode;
    int filterLo = 0;
    int filterHi = 0;
    int filterNum = 1;
    // Icom-style twin PBT on the Flex filter: 0..255, 128 = centred. Each
    // shifts a copy of the base filter by up to half its width; the slice
    // filter is their overlap (the page draws the same model).
    int pbtIn = 128, pbtOut = 128;
    // AetherSDR-style scope: the panadapter stays where the user put it and
    // only scrolls when the VFO nears an edge (scope "fixed glass" for the
    // page); off = wfweb's CENTER mode, re-centred on every tune.
    bool panFree = false;
    int filterBaseW = 0;                 // width before PBT (0 = filterHi - filterLo)
    int sentLo = 0, sentHi = 0;          // the last edges wfweb set
    void applyFilter();
    int audioLevel = 50;            // 0..100
    int agcThreshold = 65;          // 0..100, used as "RF gain"
    QString agcMode;
    bool nb = false;
    bool nr = false;
    bool anf = false;
    bool squelchOn = false;
    int squelchLevel = 20;          // 0..100
    // YSF / P25 on (setFlexDsp c4fmWidth): DFM's receive filter that wide and
    // the squelch open; what they were is put back when it goes off.
    int c4fmWidth = 0;
    bool c4fmHeld = false, c4fmSquelch = false;
    int c4fmLo = 0, c4fmHi = 0, c4fmSquelchLevel = 0;
    void c4fmReceive();
    QString rxAnt;
    QString txAnt;
    // The slice's own antenna lists (ant_list / tx_ant_list in its status):
    // everything this radio can receive or transmit on, RX_A / XVTA included.
    QStringList rxAntList, txAntList;
    // 2 m through a transverter: tuning into 144-148 MHz moves RX and TX to
    // the XVTR port, leaving the band puts back the HF antennas it had.
    bool on2m = false;
    QString hfRxAnt, hfTxAnt;
    // FM repeater (slice): offset direction "simplex"/"down"/"up", offset
    // in MHz, CTCSS encode "off"/"ctcss_tx" and its tone in Hz.
    QString rptDir = QStringLiteral("simplex");
    double rptOffsetMHz = 0.0;
    // The slice's tx_offset_freq: what actually moves the transmitter. The
    // radio keeps it apart from repeater_offset_dir / fm_repeater_offset_freq,
    // and a memory recall or band change can set those without it.
    double txOffsetMHz = 0.0;
    bool txOffsetKnown = false;
    void syncRepeaterTxOffset();
    QString fmToneMode = QStringLiteral("off");
    double fmToneHz = 0.0;
    // Time from "xmit 1" to the radio on the air, smoothed: the FT8/JS8 page
    // starts that much earlier (flexDsp keyDelayMs).
    int keyDelayMs = -1;
    // VFO B = a second slice of ours on the same panadapter, muted, mode and
    // filter following A. Selecting B points tuning at it; SPLIT makes it
    // the TX slice.
    int sliceB = -1;
    bool sliceBPending = false;
    quint64 bFreqHz = 0;
    bool selB = false;
    bool splitOn = false;
    void ensureSliceB(std::function<void()> then = nullptr);
    void handleSliceBStatus(const QMap<QString, QString>& kvs);
    void reportVfoFreqs();
    void setSplit(bool on);
    void tuneSlice(int id, quint64 hz);
    // Radio memories by index, as the radio reports them ("sub memories all").
    QMap<int, QMap<QString, QString>> memories;
    bool memPublishPending = false;
    void handleMemoryStatus(const QString& object, const QMap<QString, QString>& kvs);
    void publishMemories();
    // After leaving 2 m: the antennas wfweb put back, and until when it
    // defends them against the radio's own per-band antenna recall, which
    // can land after our command.
    QString hfRestoreRx, hfRestoreTx;
    qint64 hfRestoreUntilMs = 0;
    static bool isTwoMetres(quint64 hz) { return hz >= 144000000ULL && hz <= 148000000ULL; }
    void rememberHfAntennas();
    void applyBandAntennas();
    void setSliceAntennas(const QString& rx, const QString& tx);
    bool ritOn = false;
    int ritFreq = 0;
    QStringList antList;

    // Transmit state
    int rfPower = 100;              // 0..100
    int micLevel = 50;              // 0..100
    bool daxTx = false;
    bool monitor = false;
    int monitorGain = 50;
    bool processor = false;
    // EQ and processor state for flexDspState. The radio does not echo a
    // client's own changes here either, so every set updates these at once.
    struct eqState { bool on = false; int bands[8] = {0, 0, 0, 0, 0, 0, 0, 0}; };
    eqState eqRx, eqTx;
    int procLevel = 0;              // speech_processor_level: 0 NOR, 1 DX, 2 DX+
    bool dexpOn = false;            // compander (downward expander)
    int dexpLevel = 0;
    int txFilterLo = 100, txFilterHi = 2900;
    bool txFilterKnown = false;     // ... reported by the radio
    bool dataTx = false;            // a data mode is on: MIC does nothing
    bool dspStateDirty = false;
    QTimer* dspPublishTimer = nullptr;
    void handleEqStatus(bool tx, const QMap<QString, QString>& kvs);
    void publishDsp();
    // Radio settings the page shows as they are (levels, CW, tune, limits,
    // XIT, WNB, TNF): page key -> value, published in flexDsp.
    QMap<QString, int> extra;
    // Receive noise reduction (NNR / NR2, rxnr.h) on the RX audio; settings
    // kept in QSettings("wfweb", "nnr"), shared with webServer's receive NR.
    rxNrConfig nnrCfg;
    // The filter runs on rxDsp's own thread (punch list 52, flexrxdsp.h);
    // these mirror what it reports (nnrState).
    int nnrModelInUse = 0;
    int nnrDelayMs = 0;
    bool nnrSteppedDown = false;    // Premium stepped down to Standard for load (punch list 57)
    bool nnrOnNr2 = false;          // NNR handed over to NR2 for load (punch list 59)
    bool nnrWasActive = false;
    QThread* rxDspThread = nullptr;
    flexRxDsp* rxDsp = nullptr;
    void ensureRxDsp();
    void stopRxDsp();
    bool nnrModeOk() const;
    void nnrApply();
    void nnrLoad();
    void nnrSave();
    bool setNnr(const QString& key, int value);
    QMap<int, QJsonObject> tnfs;          // tnf id -> {id, freq (Hz), width (Hz), depth, permanent}
    void takeExtra(const QMap<QString, QString>& kvs, const char* const (*map)[2], int n);
    bool setExtra(const QString& key, int index, int value);
    int cwSpeed = 20;
    int cwPitch = 600;
    bool transmitting = false;
    bool tuning = false;
    QString atuStatus;
    bool atuPresent = false;
    int modLevel = 191;             // wfweb 0..255 "USB mod level", 75% = unity gain
    int sessionModLevel = 191;      // punch list 90: what a session reset goes back to

    // Panadapter
    double panCenterMHz = 0.0;
    double panBandwidthMHz = 0.0;
    int panXPixels = 0;
    int panYPixels = 0;
    int panRfGain = 0;
    // The panadapter's preamp/attenuator range ("display pan rfgain_info"):
    // FLEX-6400 -8..32 in 8 dB steps; other models differ.
    int rfgLow = -8, rfgHigh = 32, rfgStep = 8;
    int snapRfGain(int dB) const;
    void setPanRfGain(int dB);
    int scopeFps = 20;
    bool panConfigured = false;
    bool recenterPending = false;
    QTimer* panAssertTimer = nullptr;
    void sendPanCenter();
    QTimer* panBwAssertTimer = nullptr;
    void setPanBandwidth(double mhz);
    double panBwRadio = 0.0;        // the span the radio last took
    QHash<QString, QMap<QString, QString>> panStates;   // every pan's last status, by id
    flexProtocol::fftAssembler fft;
    static constexpr int kPanYPixels = 1201;      // 0.1 dB per pixel over the range below
    static constexpr int kPanMinDbm = -150;
    static constexpr int kPanMaxDbm = -30;
    double panMinDbm = kPanMinDbm;
    double panMaxDbm = kPanMaxDbm;
    float noiseFloorDbm = -999.0f;

    // Punch list 52d / 54b: the UDP loop handles a bounded batch per call and
    // yields, so commands and the radio's replies always get a turn; a timer
    // notices when this thread could not run for a while and says so.
    static constexpr int kUdpBatch = 64;
    bool udpDrainScheduled = false;
    QTimer* stallTimer = nullptr;
    QElapsedTimer stallClock;
    void noteUdpArrival();                 // logs a silence of the radio's whole output
    static constexpr int kUdpSilenceMs = 800;
    qint64 lastUdpMs = -1;
    QElapsedTimer usbWriteClock;
    QVector<qint64> usbWrites;             // the tuner writes of the last 40 s (usbWriteClock ms)
    qint64 stallLoggedAtMs = 0;
    void checkStall();

    // Diagnostics (logged every 10 s)
    QSet<quint64> udpSeen;
    QMap<QString, int> udpStats;
    QElapsedTimer udpStatsTimer;
    int scopeFramesSent = 0;
    int scopeFramesDropped = 0;

    // Meters
    struct meterDef { QString src; int num = -1; QString name; QString unit; };
    QHash<quint16, meterDef> meters;
    // Meter readings are passed on as they arrive (flushMeters); the dirty
    // flags say which group a packet changed.
    bool meterSDirty = false;
    bool meterTxDirty = false;
    void flushMeters();
    double lastSMeter = -54.0;
    double lastPower = 0.0;
    double lastSwr = 1.0;
    double lastAlc = 0.0;
    // A Flex has no ALC reading for audio drive (its HWALC meter is the
    // external ALC jack, 0 dBFS with nothing plugged in), so wfweb's ALC is
    // the peak of the DAX TX audio we send, over ~100 ms: 0 up to -2 dBFS,
    // 1.0 at full scale. The FT8/JS8 drive loop then holds the DAX level
    // just under clipping, which is where the radio makes its set power.
    float txPeakWindow = 0.0f;
    QElapsedTimer txPeakTimer;
    double lastComp = 0.0;
    double lastVolts = 0.0;
    double lastAmps = 0.0;

    // Audio
    SpeexResamplerState_* rxResampler = nullptr;
    // remote_audio_rx compression: "opus" over SmartLink by default (about
    // 30x less than raw float), "none" on the LAN; WFWEB_FLEX_AUDIO /
    // --flex-audio opus|none|auto overrides.
    QString rxCompression;
    struct OpusDecoder* opusDec = nullptr;
    QVector<float> decodeOpus(const QByteArray& d, const flexProtocol::vitaPacket& p);
    SpeexResamplerState_* txResampler = nullptr;
    quint32 rxSeq = 0;
    // Lost RX audio packets: counted (10 s log line) and short gaps filled.
    int rxLastCount = -1;           // the stream's 4-bit packet counter
    bool rxLate = false;
    int rxFillCredit = 64;
    QVector<float> rxLastBlock;
    int rxAudioLost(int count);
    QVector<float> concealRxAudio(int lost, bool opus, QVector<float>& next) const;
    QVector<float> txAccumulator;   // mono 24 kHz, waiting for a full packet
    void txOverEnds();              // drops what is left of an over's audio
    PeakLimiter txLimiter{24000, 0.891};   // MIC over 75 % (gain): peaks held, not cut flat
    QTimer* txFlush = nullptr;
    bool txLimiting = false;               // ... from the first such block to the end of the over
    // DAX TX audio between "xmit 1" and the radio actually transmitting
    // (interlock TRANSMITTING) is held, not sent: the radio drops DAX audio
    // until it is on the air, which cut the start of every FT8/JS8 frame
    // (and a voice over's first syllable). Sent as soon as it is on the air.
    bool nnrHold = false;           // setNnrHold: FreeDV / RADE is decoding
    bool nnrRemote = false;         // setNnrRemote: NR runs after the vote instead
    bool txRequested = false;       // we sent xmit 1, no xmit 0 since
    bool onAir = false;             // interlock state TRANSMITTING, by us
    bool otherTx = false;           // ... by another station (MultiFlex)
    QVector<QByteArray> txPending;
    QElapsedTimer txKeyTimer;       // xmit 1 -> on the air, for the log
    static constexpr int kMaxPendingPackets = 24000 / 128;   // 1 s of 128-frame DAX packets

    QHash<quint16, rigInfo> rigList;
};

#endif // FLEXCOMMANDER_H
