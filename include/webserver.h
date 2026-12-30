#ifndef WEBSERVER_H
#define WEBSERVER_H

#include <QObject>
#include <QMutex>
#include <QMutexLocker>
#include <QTcpServer>
#include <QTcpSocket>
#include <QFile>
#include <QMimeDatabase>
#include <QtWebSockets/QWebSocketServer>
#include <QtWebSockets/QWebSocket>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QTimer>
#include <QSet>
#include <QHash>
#include <QPointer>
#include <QThread>
#include <QSslSocket>
#include <QSslKey>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QUdpSocket>
#include <QUrlQuery>
#include <QSettings>
#include <memory>
#include "peaklimiter.h"
#include <atomic>
#include "logbook.h"
#include "webauth.h"
#include "serverload.h"
#include "radioreach.h"
#include "rxnr.h"
#include <QElapsedTimer>
class RemoteRx;
class flexRxDsp;
class RxVoter;
namespace AetherSDR { class RfkitConnection; }

#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
#include <QAudioDeviceInfo>
#include <QAudioInput>
#include <QAudioOutput>
#else
#include <QMediaDevices>
#include <QAudioDevice>
#include <QAudioSource>
#include <QAudioSink>
#endif

#include "cachingqueue.h"
#include "audioconverter.h"
#include "freedvprocessor.h"
#include "ysfprocessor.h"
#include "freedvreporter.h"
#include "pskreporter.h"
#include "radeprocessor.h"
#include "direwolfprocessor.h"
#include "ax25linkprocessor.h"
#include "aprsprocessor.h"
#include "memorystore.h"
#include "ssltcpserver.h"

#ifdef Q_OS_MACOS
class TlsProxyWorker;
#endif

class callLookup;
class QNetworkAccessManager;

class ServerUpgrade;
class StationLink;
class webServer : public QObject
{
    Q_OBJECT

public:
    explicit webServer(QObject *parent = nullptr);
    ~webServer();

    // State for the terminal status page, which reads it from the main thread
    // while this object lives on the web thread — hence the atomics.
    enum ListenState { ListenPending, ListenOk, ListenFailed };
    ListenState webListenState() const { return ListenState(webListen_.load()); }
    ListenState restListenState() const { return ListenState(restListen_.load()); }
    bool httpsActive() const { return httpsActive_.load(); }
    int browserCount() const { return browserCount_.load(); }
    // Who is connected, for the terminal status page (main thread): names,
    // addresses when login is off, guests counted together.
    QString browserNames() const { QMutexLocker l(&browserNamesMutex_); return browserNames_; }

signals:
    // FreeDV / RADE started / stopped decoding the receive audio (the Flex's
    // NNR stays off the modem signal while it does).
    void freedvRxActive(bool active);
    void flexNnrRemote(bool on);            // NR after the vote: the Flex's own off
    void closed();
    void requestPowerOn();
    void requestPowerOff();
    void requestLanDisconnect();
    void requestLanReconnect();
    // Punch list 73: the page picked another radio (servermain::switchRadio).
    void requestRadioSwitch(int index, QString who);
    // Page -> flexCommander::setFlexDsp (see there for the keys).
    void flexDspSet(QString key, int index, int value);
    // Punch list 53: PTT (kind 0) / TUNE (kind 1) straight to flexCommander::
    // txRequest, stamped with when the press arrived (epoch ms). Connected
    // only while a Flex is the rig; otherwise PTT takes the cachingQueue.
    void flexTx(int kind, bool on, qint64 stampMs, QString who);
    void flexSessionMicLevel(int level);    // punch list 90: the operator's Flex MIC level
    void flexMemorySet(QString action, int id, QJsonObject fields);
    void setupConverter(QAudioFormat inFormat, codecType inCodec,
                        QAudioFormat outFormat, codecType outCodec,
                        quint8 opusComplexity, quint8 resampleQuality);
    void sendToConverter(audioPacket audio);
    void setupTxConverter(QAudioFormat inFormat, codecType inCodec,
                          QAudioFormat outFormat, codecType outCodec,
                          quint8 opusComplexity, quint8 resampleQuality);
    void sendToTxConverter(audioPacket audio);
    void haveTxAudioData(audioPacket audio);
    void setupFreeDV(int mode, quint32 radioSampleRate);
    void sendToFreeDVRx(audioPacket audio);
    void sendToFreeDVTx(audioPacket audio);
    void setupRade(quint32 radioSampleRate, bool v2);
    void sendToRadeRx(audioPacket audio);
    void sendToRadeTx(audioPacket audio);
    // YSF digital voice (punch list 100), to YsfProcessor on its thread
    void setupYsf(quint32 radioSampleRate, bool p25);
    void sendToYsfRx(audioPacket audio);
    void sendToYsfTx(audioPacket audio);
    void ysfTxBegin(QJsonObject cfg);
    void ysfTxEnd();
    void ysfTxAbort();
    void ysfSetRxDgid(int dgid);
    void ysfSetRxNac(int nac);
    void ysfSetRxPolarity(int pol);
    void setupPacket(quint32 radioSampleRate);
    void sendToPacketRx(audioPacket audio);

public slots:
    void init(quint16 httpPort, quint16 wsPort);
    void receiveRigCaps(rigCapabilities* caps);
    void receiveRxAudio(audioPacket audio);
    void setupAudio(quint8 codec, quint32 sampleRate);
    void setupUsbAudio(quint32 sampleRate, QString preferredInputName = QString(),
                       QString preferredOutputName = QString());
    void setLanInfo(bool isLan, bool connected);
    void setLanAudioBuffer(int ms);     // --lan-buffer: what the radio buffers of our TX audio
    // Settings file used for persistent prefs written from the web layer.
    // Empty = use QSettings defaults (QCoreApplication org/app name).
    void setSettingsFile(const QString &path);
    // --name tag: sent to the browser as rigInfo.name so the top bar and
    // tab title show it instead of the rig model.
    void setInstanceName(const QString &name);
    // Punch list 73: the --radio profiles for the page's RADIO menu, and the
    // one in use; onRadioSwitched once servermain has opened the new one.
    // targets: "host:port" per radio (port 0 = the type's default), for the
    // radio check (punch list 95).
    void setRadioProfiles(QStringList names, QStringList types, QStringList targets, int index);
    void onRadioSwitched(int index, QString who);
    // Who may use which radio (--radio ...;users=a,b - one comma list per
    // radio, empty = everyone), what is wired to it ("amp", "tuner") and the
    // start screen's layout (--radio-list).
    void setRadioAccess(QStringList users, QStringList devices, QString listStyle);
    // --rfkit host[:port]: an RF-KIT (RF2K-S) amplifier on the LAN, shown in
    // the AMP panel. Runs on the web thread; empty = no amplifier.
    void configureRfkit(const QString &target);
    // --mfj998 <port>: an MFJ-998 IntelliTuner on a serial port, shown as the
    // TUNER applet. allowTune ([Tuner] Mfj998AllowTune) enables the TUNE
    // button. reads ([Tuner] Mfj998Reads, default on) lets it read C, L and
    // the antenna while the tuner sleeps; with both off nothing is ever
    // written to the tuner. control ([Tuner] Mfj998AllowControl) enables
    // the writes (set L / C, C up / down, antenna, amp relay, tuning mode,
    // store memory). Empty = none.
    void configureMfj998(const QString &port, bool allowTune, bool reads, bool control);
    // Punch list 89b: the amp stays with the station whatever radio is
    // chosen; only the radio it belongs to keys it (fast polling, the over's
    // peak). false while another radio is selected.
    void setAmpOwnedByRig(bool owned);
    // The MFJ-998 is wired to the Flex: with another radio selected it is on
    // the /tuner page only, not on the radio page.
    void setTunerOwnedByRig(bool owned);
    // Punch list 42: the RF2K-S is woken when someone who may transmit
    // connects and kept awake every `secs` while they are on (0 = wake only,
    // no repeats). [Amplifier] KeepAwakeSecs, default 60.
    void setAmpKeepAwake(int secs);
    // Punch list 45: [Amplifier] RxPollMs / TxPollMs.
    void setAmpPollIntervals(int rxMs, int txMs);
    // Punch list 48: no amp traffic while no browser is connected; polling
    // stops `secs` after the last one leaves ([Amplifier] IdleGraceSecs;
    // -1 = the --on-demand grace, else 30 s).
    void setAmpIdleGrace(int secs);
    // FlexRadio EQ / TX audio processing snapshot (flexCommander::flexDspState),
    // pushed to the page as {type:'flexDsp'} for FUNC > EQ and FUNC > PROC.
    void onFlexDspState(QJsonObject state);
    void onFlexLinkState(bool up);          // punch list 90: the MIC level put back once the link is up
    // FlexRadio memory list (flexCommander::flexMemories), pushed to the page
    // as {type:'flexMemories', list} for the MEMORIES applet.
    void onFlexMemories(QJsonArray list);
    // The MFJ-998 on a cable in the Flex's rear USB port (--mfj998 radio).
    void onFlexUsbCable(QString serial, QJsonObject fields, bool removed);
    void setFlexUsbPeer(QObject *flex);
    void onSmartLinkRadios(bool known, QStringList radios);   // for the radio check
    // NNR's NR GAIN (flexCommander::flexNnrGain) as {type:'nnrGain', gain, active}.
    void onFlexNnrGain(float gain, bool active);
    // The Flex is on the air / back to RX, as {type:'onAir', value} (punch list 26d).
    void onFlexOnAir(bool onAir);
    void onFlexOtherTx(bool on);    // another MultiFlex station transmits
    // --on-demand: hold the rig's LAN session only while a browser is
    // connected; release it idleSeconds after the last one leaves.
    void setOnDemand(int idleSeconds);
    // --rest: the plain-HTTP REST port (web port + 1) listens on every
    // interface. Default: 127.0.0.1 only, so it can never be port forwarded.
    // With web users set up, LAN requests to it need HTTP Basic auth.
    void setRestLan(bool lan);
    void setGuestView(bool on);
    // Punch list 40: guests may also tune (receive side only) while no
    // signed-in user is connected; the radio is put back afterwards.
    void setGuestTune(bool on);
    // Punch list 41: request access, roles, callsign lookup, ntfy push.
    // Keys: allowRequests, stationRules, ntfyServer, ntfyTopic, hamqthUser,
    // hamqthPassword, qrzUser, qrzPassword.
    void setAccessConfig(const QVariantMap &cfg);
    // Logbook path and remote-logging (WSJT-X UDP) setup from settings +
    // command-line overrides; runs once on the web thread at startup.
    void configureLogbook(const QString &logbookOverride,
                          const QString &remoteLogOverride,
                          bool noRemoteLog, bool remoteLogDecodes);
    // PTT requested via rigctld (Hamlib TCP). Routed through the same
    // setPTT path the WebSocket clients use, so RADE EOO synthesis,
    // packet TX gating and ALC meter polling stay coherent.
    void onRigCtlPtt(bool on);
private slots:
    // HTTP
    void onHttpConnection();
    void onHttpReadyRead();
    void onHttpDisconnected();

    // WebSocket
    void onWsNewConnection();
    void onWsTextMessage(QString message);
    void onWsBinaryMessage(QByteArray message);
    void onWsDisconnected();

    // Cache
    void receiveCache(cacheItem item);

    // Periodic status push
    void sendPeriodicStatus();

    // Audio converter output
    void onRxConverted(audioPacket audio);
    void onTxConverted(audioPacket audio);

    // USB audio capture
    void readUsbAudio();
    void onAudioStateChanged(QAudio::State state);

    // USB audio output (TX): drives precise PKT unkey via QAudioOutput's
    // own state machine — fires when Qt's internal queue actually underruns.
    void onUsbAudioOutputStateChanged(QAudio::State state);

    // FreeDV codec2
    void onFreeDVRxReady(audioPacket audio);
    void onFreeDVTxReady(audioPacket audio);
    void onFreeDVStats(float snr, bool sync);
    void onFreeDVRxCallsign(const QString &callsign);
    // YSF (punch list 100)
    void onYsfCall(QJsonObject call);
    void onYsfStatus(bool synced, int quality, int polarity);
    void onYsfTxFinished();
    void onReporterStateChanged(int state);
    void onPskReporterStateChanged(int state);
    void drainFreeDVTxBuffer();
    void usbTxPump();

    // RADE V1
    void onRadeRxReady(audioPacket audio);
    void onRadeTxReady(audioPacket audio);
    void onRadeStats(float snr, bool sync, float freqOffset, int mistune);
    void onRadeRxCallsign(const QString &callsign);

    // Dire Wolf packet (AX.25 / APRS)
    void onPacketRxDecoded(int chan, QJsonObject frame);
    void onPacketTxDecoded(int chan, QJsonObject frame);
    void onPacketTxReady(audioPacket audio);
    void onPacketTxFailed(QString reason);
    void drainPacketLanTxBuffer();
    void drainPacketUsbTxBuffer();

    // APRS station database / beacon scheduler
    void onAprsStationUpdated(QJsonObject station);
    void onAprsStationsCleared();
    bool aprsBeaconTuning(quint64 &hz, QString &mode);
    bool aprsBeaconOnFrequency();
    void broadcastAprsBeacon(const QString &reason = QString());
    void onAprsBeaconRequested(QString src, QString dst,
                               QStringList path, QString info);


private:
    void serveStaticFile(QTcpSocket *socket, const QString &path);
    void httpWait(QTcpSocket *socket);
    void httpAnswered(QTcpSocket *socket);
    // Issue #69: the plain-HTTP REST port used to hand back the SPA for any
    // non-/api/v1 GET, which left a browser stuck retrying a WebSocket that
    // only exists on the HTTPS port.  Serve a human-readable signpost instead.
    void serveRestInfoPage(QTcpSocket *socket, const QByteArray &headerSection);
    void sendHttpResponse(QTcpSocket *socket, int statusCode, const QString &statusText,
                         const QByteArray &contentType, const QByteArray &body, const QByteArray &cacheHeaders = QByteArray());
    void handleRestRequest(QTcpSocket *socket, const QString &method,
                           const QString &path, const QUrlQuery &query,
                           const QByteArray &body);
    void sendRestResponse(QTcpSocket *socket, int statusCode, const QJsonObject &json);
    QJsonObject buildInfoJson() const;
    void sendJsonToAll(const QJsonObject &obj);
    void sendJsonTo(QWebSocket *client, const QJsonObject &obj);
    void startReporterSnrTimer();
    void stopReporterSnrTimer();
    // Notify clients of the current state of either reporter.  The displayed
    // state distinguishes "waiting" (checkbox on but the matching mode isn't
    // active) from "connecting" (actually trying to reach the server).
    void notifyFreedvReporterStatus();
    void notifyPskReporterStatus();
    void sendBinaryToAll(const QByteArray &data);
    void sendBinaryToAudioClients(const QByteArray &data);
    // Common TX-audio writer.  Takes mono int16 LE PCM, expands to stereo
    // if the device requires it, optionally applies freedvTxGain (ALC-
    // controlled), and writes to usbAudioOutputDevice.  Called from
    // usbTxPump (mic / FT8 / voice — applyGain=false) and
    // drainPacketUsbTxBuffer (PKT — applyGain=true).  Same writer for
    // both, which is the structural unification of TX audio plumbing.
    void txWritePcmFrame(const QByteArray &pcmMonoLE, bool applyGain);
    // Browser-frame coalescing in front of txWritePcmFrame (see
    // usbTxPending): bytes of mono PCM per device write, the pending-
    // buffer reset for when the mic session ends or another TX path takes
    // the device.
    int usbTxPeriodBytes() const;
    void usbTxReset();
    void handleCommand(QWebSocket *client, const QJsonObject &cmd);
    void handleCommandMore(QWebSocket *client, const QString &type, const QJsonObject &cmd);
    // One station callsign + grid for the whole server, persisted under
    // [Station] in the settings file and pushed to every browser.  Replaces
    // the old per-browser value that the last client to connect used to
    // overwrite (a stale tab could silently swap the call on every QSO).
    void applyStationCallsign(const QString &call, const QString &grid, bool persist);
    // CW keyer macros: [CW] Macro1..Macro10 in the settings file, one set for
    // every browser (#141).  applyCwMacros replaces the whole set, persists
    // it and pushes it to every client.
    void loadCwMacros();
    void applyCwMacros(const QJsonObject &macros, const char *who);
    QJsonObject cwMacrosJson() const;
    std::unique_ptr<QSettings> openSettings() const;
    // Station logbook (see logbook.h).  These wrap the Logbook mutations
    // with the WebSocket delta events and the WSJT-X emission.
    bool logbookAdd(QsoRecord &r);
    bool logbookUpdate(const QString &id, const QsoRecord &r);
    bool logbookRemove(const QString &id);
    void logbookReset();
    QJsonObject logbookSummary() const;
    bool logbookClear(const char *who);
    void wsjtxSendHeartbeat();
    void wsjtxSendStatus();
    void wsjtxSendQso(const QsoRecord &qso);
    void wsjtxSendDecode(const QJsonObject &cmd);
    void wsjtxSendClose();
    void wsjtxSendDatagram(const QByteArray &packet);
    bool configureWsjtxTarget(const QString &target);
    void requestVfoUpdate();
    void disableFreeDV();
    bool isFreeDVCompatibleMode(rigMode_t mk) const;
    void sendCurrentState(QWebSocket *client);
    QString modeToString(modeInfo m);
    // JSON for a cached rig value, or null when the rig had nothing to report
    // (blank memory channel): Hz == 0 / a default modeInfo / filter 0xff.
    static QJsonValue freqJson(const freqt &f);
    QJsonValue modeJson(const modeInfo &m);
    static QJsonValue filterJson(const modeInfo &m);
    modeInfo stringToMode(const QString &mode);
    QJsonObject buildStatusJson();
    // Operating freq / mode with the fallbacks memory mode needs (#138).
    cacheItem operatingFreqCache(const vfoCommandType &t);
    cacheItem operatingModeCache(const vfoCommandType &t);
    codecType codecByteToType(quint8 codec);
    bool setupSsl();

    QHash<QTcpSocket*, QByteArray> socketBuffers; // accumulate partial TCP reads

    QTcpServer *httpServer = nullptr;
    QTcpServer *restServer = nullptr;  // plain HTTP for microcontrollers/scripts (SSL mode only)
    quint16 webHttpsPort = 0;          // configured HTTPS/web-UI port, for the REST signpost (#69)
    QWebSocketServer *wsServer = nullptr;
    QList<QWebSocket *> wsClients;
    // Punch list 89: browsers on the amplifier page (/amp.html, WebSocket
    // "?amp=1"). They see the amp and control it with the same rights as on
    // the radio page, but they are not radio users: they neither connect the
    // radio on demand nor keep it held, are not counted by DISCONNECT, and get
    // only the amp messages (ampOnlyTypes) - no scope, meters or audio.
    QSet<QWebSocket *> ampOnly_;
    // The radio page's start screen (?standby=1): no radio is connected for
    // it until CLICK TO START sends wantRadio (on-demand only).
    QSet<QWebSocket *> standby_;
    bool isAmpOnly(QWebSocket *c) const { return ampOnly_.contains(c); }
    static QString stationPage(const QString &name);   // "amp" / "tuner" / "station" or empty
    bool holdsTx(QWebSocket *client) const;
    // Transmit guard (punch list 104, webserver.cpp).
    bool txHeld() const { return pttClient != nullptr || extTx_; }
    bool txHeldByOther(QWebSocket *client) const;
    QString txHolderName() const;
    bool txLockRefuses(QWebSocket *client, const char *what);
    void setTxHolder(bool on, QWebSocket *client, int kind);   // kind: 0 PTT, 1 TUNE
    void txGuardTick();
    void notifyTxCut(QWebSocket *client, const QString &reason);
    int txLimitSecs();
    qint64 txGuardNow() const;
    void sendPtt(bool on, const QString &who);
    void unkeyNow(const char *why);
    void externalPtt(bool on, const QString &who);
    bool ampKeyedRefuses(QWebSocket *client, const char *what);
    bool extTx_ = false;                  // keyed by a program, not a browser
    QString extTxWho_;                    // "rigctld" / "REST"
    int txKind_ = 0;
    int txLimitSecs_ = -1;                // -1: not read yet, 0: no limit
    bool txWarned_ = false;
    qint64 txSince_ = 0, txHolderSeen_ = 0, txGuardLast_ = 0;
    quint32 radeUnkeyGen_ = 0;
    QTimer *txGuard_ = nullptr;
    QJsonObject radioTuneJson() const;
    void sendRadioTune();
    // Any browser that uses the radio (not only the amp page).
    bool radioClientsPresent() const {
        for (QWebSocket *c : wsClients) if (!ampOnly_.contains(c) && !standby_.contains(c)) return true;
        return false;
    }
    void sendAmpPageState(QWebSocket *client);
    // Web login (webAuth): who each browser is signed in as.
    webAuth auth;
    QHash<QWebSocket *, QString> wsUser;
    bool restLan = false;
    // Guest view-only (punch list 2): the login page's "View only" button.
    // A guest's commands are refused except the read-only ones (guestAllowed).
    bool guestView_ = false;
    // Restricted: the anonymous guest, or a signed-in LISTENER (punch list
    // 41): every guest rule applies to both.
    bool isGuest(QWebSocket *c) const {
        return c && (wsUser.value(c) == QLatin1String(webAuth::kGuest) || wsRole.value(c) == QLatin1String("listener") || listensOnly(c));
    }
    // One operator, one radio (src/webstation.cpp): this process is one
    // radio's of a station (stationlink.h). The first signed-in user who asks
    // to operate has the radio (claimUser_) until DISCONNECT, or 2 minutes
    // after their last page left; everyone else only listens. An
    // administrator can take it over: 30 s warning, and it waits for the end
    // of a transmission.
    bool station_ = false;
    bool stationUp_ = false;                // every radio's FlexWeb has been up
    StationLink *stationLink_ = nullptr;
    QString claimUser_;
    qint64 claimSince_ = 0;
    QTimer *claimHold_ = nullptr, *takeTimer_ = nullptr, *statusBeat_ = nullptr;
    QString takeUser_;                      // the administrator taking over
    qint64 takeAt_ = 0;
    bool takeWaits_ = false;
    QSet<QWebSocket *> lobby_;              // start pages: not in wsClients
    QVector<QJsonObject> stationRadios_;    // what each radio's process said last
    QJsonObject stationSaid_;
    QStringList stationLogs_;
    int stationPages_ = 0;
    bool listensOnly(QWebSocket *c) const {
        if (!station_ || ampOnly_.contains(c)) return false;
        const QString u = wsUser.value(c);
        return !u.isEmpty() && u != claimUser_;
    }
    void stationListen();
    bool stationPeerOf(QTcpSocket *socket);
    void stationMessage(const QJsonObject &o);
    void stationShare(const char *what);
    void stationStatus();
    bool stationTransmitting() const;
    bool stationWatched() const;
    void stationRadioTo(QJsonObject &r, int i, QWebSocket *forClient) const;
    void sendLobby(QWebSocket *c);
    void claimRadio(QWebSocket *c);
    void claimLetGo(const QString &user, const char *why);
    void claimLeft(const QString &user);
    void claimTo(QString user, const QString &why);
    void claimCheck();
    int claimListeners(QWebSocket *but) const;
    bool claimPresent(const QString &user, QWebSocket *but = nullptr) const;
    bool claimCommand(QWebSocket *client, const QString &type);
    QJsonObject claimJson(QWebSocket *c) const;
    void claimTell();
    void takeTick();
    void takeEnd();
    bool isAnonGuest(QWebSocket *c) const { return c && wsUser.value(c) == QLatin1String(webAuth::kGuest); }
    bool isAdmin(QWebSocket *c) const { return c && wsRole.value(c) == QLatin1String("admin") && !wsUser.value(c).isEmpty(); }
    QHash<QWebSocket *, QString> wsRole;          // admin / operator / listener / guest
    // Access requests (punch list 41)
    bool allowRequests_ = false;
    QString stationRules_, ntfyServer_, ntfyTopic_;
    callLookup *lookup_ = nullptr;
    QNetworkAccessManager *notifyNam_ = nullptr;
    QHash<QString, QList<qint64>> requestTimes_;  // per address, for the rate limit
    void serveRequestPage(QTcpSocket *socket, int status, const QString &error, bool sent = false);
    void handleAccessRequest(QTcpSocket *socket, const QByteArray &body);
    void onLookedUp(const QString &call, const QJsonObject &result);
    void notifyNewRequest(const QString &call);
    void sendAccessRequests(QWebSocket *to = nullptr);   // count to the admins (or one)
    void handleUserAdmin(QWebSocket *client, const QString &type, const QJsonObject &cmd);
    // FUNC > SERVER, admins only: the log download, upgrade and go back. Each
    // one asks for the admin's password again (POST /api/server).
    void handleServerAction(QTcpSocket *socket, const QString &user, const QByteArray &body);
    void sendServerInfo(QWebSocket *to = nullptr);
    ServerUpgrade *upgrade_ = nullptr;
    void applyRoleChange(const QString &user);
    static bool guestAllowed(const QString &cmd);
    // LISTEN & TUNE guests (punch list 40)
    bool guestTune_ = false;
    bool guestMayTune(QWebSocket *c) const;       // may this guest / listener tune now
    bool operatorPresent() const;                 // a signed-in admin or operator is connected
    static bool guestTuneAllowed(const QString &cmd, const QJsonObject &obj);
    struct GuestSnapItem { funcs func; QVariant value; uchar receiver; };
    QList<GuestSnapItem> guestSnap_;              // rig functions, in restore order
    QList<QPair<QString, QPair<int, int>>> guestSnapFlex_;   // flexDsp key, (index, value)
    bool guestSnapTaken_ = false;
    bool guestSnapFreeDV_ = false;
    void takeGuestSnapshot();
    void restoreGuestSnapshot(const char *why);
    void broadcastGuestMode();
    QHash<QByteArray, qint64> restBasicOk;   // sha256(user:pass) -> valid until (ms)
    QString requestUser(QTcpSocket *socket, const QByteArray &headers);
    // TX lock: who holds PTT ("user" or the browser's address).
    QString clientLabel(QWebSocket *c) const;
    void broadcastTxState();
    // Who is connected (punch list 22): {type:'clients'} to every browser,
    // coalesced by clientsTimer (connects, leaves, TX, talk, audio).
    void scheduleClientsBroadcast();
    void broadcastClients();
    QTimer *clientsTimer = nullptr;
    // Intercom during TX: what each browser hears while ANOTHER browser
    // transmits: "off" (silence), "op" (the operator's mic, sent straight
    // through) or "air" (the radio's monitor of the transmission; MON is
    // switched on for the duration when nobody had it on).
    QHash<QWebSocket *, QString> txListen;
    bool autoMon = false;
    void updateAutoMon();
    void forwardOperatorAudio(const QByteArray &pcm, bool modemTagged);
    // Opus to the browser (AUDIO > QUALITY): one shared encoder for every
    // browser that asked for it; RX audio goes out as 20 ms Opus frames,
    // [0x05][0x00][seq_u16LE][rateDiv_u16LE][opus], instead of 0x02 PCM.
    QSet<QWebSocket *> opusClients;
    OpusEncoder *rxOpusEnc = nullptr;
    // TX voice as Opus (0x09 frames), one decoder per browser.
    QHash<QWebSocket *, OpusDecoder *> txOpusDec;
    int rxOpusRate = 0;
    QByteArray rxOpusPending;          // PCM waiting for a whole frame
    quint16 rxOpusSeq = 0;
    void sendRxOpus(const QByteArray &pcm);
    bool rxAudioWanted(QWebSocket *client) const;
    // Two-way intercom (AUDIO > TALK): a browser's mic sent as 0x06 is
    // forwarded to the other browsers as 0x07 [0x07][talker][seq][rateDiv]
    // [PCM 48 kHz], each talker on its own playback line in the page, so
    // several can talk at once over the receiver audio. Never transmitted.
    QHash<QWebSocket *, quint8> talkerId;
    QHash<QWebSocket *, qint64> talkLastMs;
    quint8 nextTalkerId = 1;
    QTimer *talkTimer = nullptr;
    void onTalkFrame(QWebSocket *from, const QByteArray &pcm);
    void broadcastTalkers();
    // Time (FT8/JS8 timing): the server checks this computer's clock against
    // an NTP server; browsers measure theirs against the server ("timePing").
    QUdpSocket *ntpSocket = nullptr;
    QTimer *ntpTimer = nullptr;
    qint64 ntpSentMs = 0;
    qint64 ntpOffsetMs = 0;       // NTP time - this computer's clock
    bool ntpOk = false;
    QString ntpServer = QStringLiteral("pool.ntp.org");
    void startNtp();
    void ntpQuery();
    void ntpReadyRead();
    QJsonObject timeStatusJson() const;
    bool restAuthorized(QTcpSocket *socket, const QByteArray &headers, QString *user = nullptr);
    static bool mayOperate(const QString &user);
    bool originAllowed(const QByteArray &headers, bool localRest, QByteArray *cors = nullptr);
    QSet<QByteArray> originLogged_;               // each refused site once in the log
    // Limits (audit 2.6): HTTP connections under way; what each browser was
    // signed in with, and the TCP socket under its WebSocket for wsBacklog.
    QSet<QTcpSocket *> httpOpen_;
    qint64 httpFullLoggedMs_ = 0;
    qint64 httpSilentLoggedMs_ = 0;
    QHash<QWebSocket *, QString> wsStamp_;
    QHash<QString, QPointer<QTcpSocket>> wsRaw_;  // address/port, between upgrade and WebSocket
    QHash<QWebSocket *, QPointer<QTcpSocket>> wsTcp_;
    static QString wsPeerKey(const QHostAddress &a, quint16 port);
    qint64 wsBacklog(QWebSocket *c) const;
    void checkClients();
    void dropClient(QWebSocket *c, const QString &why);
    void releaseTx(QWebSocket *c);
    QString restPttUser_;                         // signed-in user who keyed over REST
    // next: the page to return to after sign-in; only "amp" (punch list 89)
    // is honoured, anything else goes to the radio page.
    void serveLoginPage(QTcpSocket *socket, int status, const QString &error, const QString &next = QString());
    void handleLogin(QTcpSocket *socket, const QByteArray &body);
    void sendRedirect(QTcpSocket *socket, const QByteArray &location, const QByteArray &extraHeader = QByteArray());
    cachingQueue *queue = nullptr;
    rigCapabilities *rigCaps = nullptr;
    QTimer *statusTimer = nullptr;
    QMimeDatabase mimeDb;
    bool rigPoweredOn = true;
    bool lanMode = false;
    bool lanConnected = false;
    // The rig declares the ATU command but keeps refusing its status read
    // (IC-705 with no AH-705 attached): hide the tuner until it answers.
    bool tunerRejected = false;

    // Which meter the browser's second TX bar is showing. SWR and ALC are
    // polled unconditionally, so only Comp/Vd/Id need a poll of their own —
    // adding all three permanently would just starve the slower polls.
    funcs txMeterFunc = funcNone;

    // Locally tracked active VFO/receiver. Mirrors cachingQueue::rigState.vfo
    // but is read/written entirely on webThread, so receiveCache() can route
    // funcSelectedFreq/funcUnselectedFreq without re-locking the queue mutex
    // (see issue #31 / commit 126f0f0c for the deadlock this avoids).
    // Updated from: WebSocket selectVFO handler (predictively), incoming
    // funcSelectVFO/funcVFOMainSelect/funcVFOSubSelect cache events, and
    // reconciled from queue->getState() inside sendPeriodicStatus().
    vfo_t activeVfoLocal = vfoA;
    uchar activeReceiver = 0;
    // Mirror of "the rig is in memory mode", kept next to activeVfoLocal for
    // the same reason: receiveCache() must not call queue->getState(). In
    // memory mode the frequency replies describe the recalled channel, not
    // either VFO, so they must not land in the browser's VFO A/B slots (#108).
    bool memModeLocal = false;

    std::atomic<int> webListen_{ListenPending};
    std::atomic<int> restListen_{ListenPending};
    std::atomic<bool> httpsActive_{false};
    std::atomic<int> browserCount_{0};
    mutable QMutex browserNamesMutex_;
    QString browserNames_;

    // SSL
    bool sslEnabled = false;
    QSslCertificate sslCert;
    QSslKey sslKey;
#ifdef Q_OS_MACOS
    QString sslCertPath;
    QString sslKeyPath;
    // OpenSSL TLS proxy (bypasses Secure Transport CertificateRequest issue)
    bool useOpenSslProxy = false;
    TlsProxyWorker *tlsProxyWorker = nullptr;
    QThread *tlsProxyThread = nullptr;
    quint16 internalHttpPort = 0;
#endif

    // Audio streaming (LAN: converter-based, USB: direct capture)
    audioConverter *rxConverter = nullptr;
    QThread *rxConverterThread = nullptr;
    quint8 rigCodec = 0;
    quint32 rigSampleRate = 0;
    bool audioConfigured = false;
    QString audioErrorReason;
    quint16 audioSeq = 0;
    QSet<QWebSocket *> audioClients;

    // TX audio converter (LAN path: PCM → rig codec)
    audioConverter *txConverter = nullptr;
    QThread *txConverterThread = nullptr;

    // USB direct audio capture
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
    QAudioInput *usbAudioInput = nullptr;
#else
    QAudioSource *usbAudioInput = nullptr;
#endif
    QIODevice *usbAudioDevice = nullptr;
    QTimer *usbAudioPollTimer = nullptr;

    // TX audio (USB output to rig)
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
    QAudioOutput *usbAudioOutput = nullptr;
#else
    QAudioSink *usbAudioOutput = nullptr;
#endif
    QIODevice *usbAudioOutputDevice = nullptr;
    bool txAudioConfigured = false;
    int usbOutputChannels = 1;
    // Pre-TX buffer: accumulate chunks before starting ALSA so it begins with
    // a full buffer instead of racing the drain rate from the first byte.
    QByteArray preTxBuffer;
    bool preTxBuffering = false;
    bool txAudioActive = false; // true once pre-buffer is flushed; stops device on IdleState
    // Browser TX frames are far smaller than the device's period: the mic
    // worklet posts one 128-sample quantum (2.7 ms) per WebSocket message,
    // the FT8/JS8 pacer 512 samples.  Qt's WinMM backend gives every
    // write() its own 40 ms wave block whatever its size and drops what it
    // cannot place, so writing them one by one starved the device of all
    // but ~13 ms in every 200 ms and chopped the speech (#136).  Frames
    // queue here and usbTxPump writes them one full period at a time.
    QByteArray usbTxPending;          // mono int16 LE awaiting a full period
    QTimer *usbTxPumpTimer = nullptr; // keeps draining once the device was full
    qint64 usbTxLastFrameMs = 0;      // wall clock of the last browser frame
    bool usbTxOverflowLogged = false;

    // Single-writer rule for browser TX audio: wall-clock of the last
    // modem-tagged (header byte 1 & 0x01) frame.  Untagged mic frames are
    // dropped while within 300 ms of this — see onWsBinaryMessage().
    qint64 lastModemAudioMs = 0;

    // SHA1 fingerprint (first 12 hex chars) of the embedded SPA assets.
    // Sent in getStatus replies so an open tab can detect a server upgrade
    // on WS reconnect and reload itself — see init() and index.html.
    QString spaBuildId;
    struct staticFile { QByteArray etag, deflated; };
    QHash<QString, staticFile> staticFiles_;   // the page's files as sent, by path

    // DATA MOD OFF auto-switch to USB when web mic is active
    rigInput savedDataOffMod;
    bool dataOffModSaved = false;
    QWebSocket *micActiveClient = nullptr;
    // The browser that last keyed the rig with setPTT. If it disconnects
    // while the rig is keyed (closed tab, lost network, a latched PTT), the
    // server unkeys rather than leave the transmitter on.
    QWebSocket *pttClient = nullptr;
    QStringList radioNames_, radioTypes_;   // punch list 73
    int radioIndex_ = -1;
    RadioReach *radioReach_ = nullptr;      // punch list 95: who answers
    void restoreFlexMicLevel();             // punch list 90: the operator's saved Flex MIC level
    void addRadiosTo(QJsonObject &o, QWebSocket *forClient = nullptr) const;
    // Radio access: a signed-in user sees and uses only the radios ticked for
    // them (admins all; login off = everyone). A browser whose user may not
    // use the radio in use is "barred": kept out of wsClients, so nothing the
    // radio sends reaches it and it is no radio user; it gets the list of its
    // own radios and may ask for one (selectRadio), nothing else.
    QVector<QStringList> radioUsers_;
    QStringList radioDevices_;
    QString radioListStyle_;
    QSet<QWebSocket *> barred_;
    bool radioAccessOn() const { for (const QStringList &l : radioUsers_) if (!l.isEmpty()) return true; return false; }
    bool userMayUseRadio(const QString &user, const QString &role, int i) const;
    bool mayUseRadio(QWebSocket *c, int i) const { return userMayUseRadio(wsUser.value(c), wsRole.value(c), i); }
    bool mayUseStationPage(QWebSocket *c) const;
    void sendBarred(QWebSocket *c);
    void sendRadiosToAll(const QString &type);
    void noteRadioPower(bool on);
    QHash<int, QPair<bool, qint64>> radioPower_;  // per radio: on, when seen (ms)
    QString radioHeldBy(QWebSocket *asker) const;
    void sendRadioReach();
    void updateRadioReachActive();
    // Punch list 76: page settings per user and per radio, kept here
    // (QSettings "wfweb"/"pageprefs") instead of in each browser.
    QString pagePrefsUser(QWebSocket *c) const;
    QString pagePrefsRadioKey() const;
    void addPagePrefsTo(QJsonObject &o, QWebSocket *c) const;

    // Browser-mic diagnostics.  A browser whose default input is the rig's
    // own USB codec streams the receiver audio back into the transmitter,
    // which is silent on the air, and nothing in the log said so.  The
    // browser now names the device it captures with enableMic; the server
    // logs it, warns (log + micWarning to the client) when it is the rig's
    // capture device, and logs the level of the mic frames it receives
    // every 5 s and at session end so a silent source is visible too.
    QString rigCaptureDeviceName;   // the input device setupUsbAudio() picked
    QString micDeviceLabel;         // what the browser said it captures from
    qint64 micStatBytes = 0;
    int micStatPeak = 0;
    int micStatClips = 0;               // flat tops (3 samples in a row at full scale) since the last log line
    int micStatRun = 0;
    qint64 micStatLastLogMs = 0;
    void micStatsAccumulate(const QByteArray &pcm, QWebSocket *from);
    void micStatsLog(const char *why);

    // Pick the DATA MOD OFF input matching our audio transport: "LAN"/"WLAN"
    // by name when LAN-connected, otherwise USB by type (see issue #72 —
    // the LAN input's numeric type is inconsistent across .rig files).
    // Returns false if rigCaps lists no suitable input.
    bool pickDataModInput(rigInput &out) const;
    funcs micLevelFunc() const;     // MIC GAIN: the level of the input pickDataModInput takes
    // Queue the DATA MOD OFF switch for a packet TX.  Every packet keying
    // site must call this before PTT: unlike the mic path there is no
    // enableMic step, so nothing else routes the modulator to the audio
    // transport — without it the radio keys a dead carrier (silent FM).
    void queuePacketModInput();
    bool packetModInputLogged = false;

    // One-shot log guard for the LAN web-mic TX path (issue #72): logs once per
    // mic session that browser frames are arriving and being coalesced.
    bool micLanTxLogged = false;

    // LAN web-mic TX coalescing (issue #72): the browser streams tiny
    // 128-sample frames; the rig's UDP audio jitter buffer wants ~20 ms
    // chunks (as wfview's mic and the packet modem send). Accumulate browser
    // frames here and emit 20 ms slices. micLanTxChunkBytes is the 20 ms size
    // at the rig sample rate, computed lazily on the first frame.
    QByteArray micLanTxBuffer;
    int micLanTxChunkBytes = 0;

    // YSF digital voice, Yaesu System Fusion compatible (punch list 100).
    // Settings in QSettings("wfweb","ysf"); the processor runs on ysfThread.
    YsfProcessor *ysfProcessor = nullptr;
    QThread *ysfThread = nullptr;
    bool ysfEnabled = false;
    bool ysfSynced = false;
    int ysfQuality = 0;
    // P25 Phase 1: the other mode of the same path. ysfEnabled is "C4FM voice
    // on"; ysfP25 says which. Receive NAC 0 = every call; radio ID 0 = not set.
    bool ysfP25 = false;
    int p25RxNac = 0, p25TxNac = 0x293, p25Tg = 1, p25Id = 0;
    const char *ysfModeName() const { return ysfP25 ? "P25" : "YSF"; }
    int ysfTxDgid = 0, ysfRxDgid = 0;
    bool ysfNarrow = false;
    QString ysfDest;                    // empty = CQ / group
    // The radio's polarity: receive as the frame syncs found it (+1 / -1,
    // 0 not known; kept per rig model in [RxPolarity]); transmit "normal" or
    // "invert", set by hand (a radio need not invert both ways: the
    // FLEX-6400 inverts DFM receive only).
    int ysfRxPol = 0;
    QString ysfTxPol = QStringLiteral("normal");
    bool ysfTxInverted() const;
    int ysfSavedRxPol() const;
    // TX: keyed, waiting for the radio to be on the air before the header
    // (ysfTxStartPending); sending (ysfTxOn); let go, the terminator still
    // going out, the unkey held until txFinished (ysfReleasing, who let go).
    bool ysfTxStartPending = false, ysfTxOn = false, ysfReleasing = false;
    bool radioSwitchHeld_ = false;      // a radio switch waits for YSF's restore commands and the tuner's bypass
    bool ysfRekey = false;              // keyed again while the terminator went out: a new over, no unkey
    bool ysfAirSeen = false;            // the radio reported TX during this YSF transmission
    // CTCSS that YSF turned off (a tone under the C4FM spoils the symbols;
    // Fusion uses DG-ID instead), put back when YSF goes off.
    bool ysfToneRestore_ = false;
    bool ysfOwedTone_ = false;          // YSF turned the Flex's CTCSS off and owes it back (kept in QSettings)
    bool ysfOwedToneSent_ = false;      // ... the "on" sent this session, waiting for the radio to report it
    // Data modes: the Flex's EQs, DEXP, PROC and TX filter out of the way, then back (flexFlatCheck).
    struct FlatKey;
    static const FlatKey kFlatKeys[6];
    QMap<QString, int> flatOwed_;       // key -> the operator's value
    QMap<QString, qint64> flatSent_;    // sent back at, waiting for it to stand
    QMap<QString, int> flatTries_;
    bool flatLetGo_ = false;            // the radio is about to go
    int flexDataTx_ = -1;               // what flexCommander was last told ("dataTx")
    bool flexFlatWanted(bool withYsf) const;
    void flexFlatCheck(bool changed, const QJsonObject &prev = QJsonObject());
    void flexFlatOwe(const FlatKey &k, int value);
    bool flexFlatLetGo(bool go);
    void setPacketTxBusy(bool busy);
    void flexPacketLevel(QByteArray &pcm);
    void flexFreedvLevel(QByteArray &pcm);
    bool remoteForData() const { return ysfEnabled || freedvEnabled || !voteHoldClients_.isEmpty(); }
    void setYsfOwed(bool &flag, bool &sent, const QString &what, bool owed);
    void loadYsfOwed();
    bool ysfOffBeforeRigGoes(const char *why);
    rptAccessTxRx_t ysfSavedTone_ = ratrNN;
    qint64 ysfModeGraceUntil = 0;       // after YSF on set FM: reports of the old mode do not turn it off
    QPointer<QWebSocket> ysfReleaseClient;
    QTimer *ysfReleaseSafety = nullptr;
    QJsonObject ysfLastCall;
    void ensureYsfProcessor();
    void loadYsfSettings();
    void setYsfEnabled(bool on, const char *why, bool p25 = false);
    void ysfSetupModem();
    void ysfStartTx();
    void ysfUnkeyNow();
    int txAudioPendingMs() const;
    int lanAudioBufferMs = 150;
    void ysfToneOff();
    void ysfToneRestore();
    QJsonObject ysfStatusJson() const;
    void broadcastYsfStatus();
    static bool isYsfMode(const QString &modeName);
    bool ysfModeOk(const QString &modeName);

    // FreeDV processing
    FreeDVProcessor *freedvProcessor = nullptr;
    QThread *freedvThread = nullptr;
    FreeDVReporter *freedvReporter = nullptr;
    PskReporter *pskReporter = nullptr;
    QString reporterCallsign;
    QString reporterGrid;
    QString reporterMessage;             // FreeDV Reporter "Message" column
    QMap<int, QString> cwMacros_;       // slot (1..10) -> macro text
    // SSTV panel settings shared by every browser (punch list 9 / 10):
    // [SSTV] Frequencies and Templates in the settings file, each a JSON
    // array the panel owns (empty = the panel's defaults).
    QJsonArray sstvFreqs_, sstvTemplates_;
    void loadSstvSettings();
    void applySstvSettings(const QJsonObject &in, const char *who);
    bool reporterEnabled = false;       // FreeDV Reporter toggle
    bool pskReporterEnabled = false;    // pskreporter.info toggle (FT8/FT4)
    bool digiActive = false;            // browser DIGI panel open (FT8/FT4)
    QString digiMode = QStringLiteral("FT8");
    bool freedvEnabled = false;
    int freedvMode = 0;
    QString freedvModeName = QStringLiteral("RADEV2");
    // "RADEV2" is RADE V2 (FreeDV 3.0), "RADE" is RADE V1.
    static bool isRadeMode(const QString &m) { return m == QLatin1String("RADEV2") || m == QLatin1String("RADE"); }
    static QJsonArray freedvModeList();
    int freedvMistune = 0;               // RADE V2: +1 signal too high in the audio to lock, -1 too low
    float freedvSNR = 0.0f;
    bool freedvSync = false;
    QTimer *reporterSnrTimer = nullptr;    // periodic SNR updates to FreeDV Reporter
    QString lastReportedCallsign;          // callsign to include in periodic reports
    QByteArray freedvTxBuffer;
    QTimer *freedvTxDrainTimer = nullptr;
    bool freedvTxActive = false;  // true once ALSA restarted for FreeDV TX
    void freedvTxIdle();          // the over is out: not transmitting any more
    float freedvTxGain = 0.25f;   // ALC-controlled gain applied to modem output
    bool freedvMonitor = false;   // bypass FreeDV RX to hear raw SSB

    // RADE V1 processing
    RadeProcessor *radeProcessor = nullptr;
    QThread *radeThread = nullptr;
    float freedvFreqOffset = 0.0f;  // RADE frequency offset estimate
    QString radeRxCallsign;          // last decoded callsign from EOO
    // FreeDV / RADE stations heard, newest first, at most 10 (punch list 34):
    // {callsign, mode, snr, at (ms since epoch)}, pushed as {type:'freedvCallsign'}
    // on each decode and as {type:'freedvHeard'} to a browser that connects.
    QJsonArray fdvHeard_;
    void noteFreeDVCallsign(const QString &callsign);
    QString fdvGuess_;
    void updateFdvGuess();
    bool radeEooDraining = false;    // true while draining EOO frame to ALSA
    QTimer *radeCallsignClearTimer = nullptr;  // delayed UI clear after decode

    // Dire Wolf packet (AX.25 / APRS)
    DireWolfProcessor *dwProc = nullptr;
    QThread *dwThread = nullptr;
    AX25LinkProcessor *axProc = nullptr;
    AprsProcessor *aprsProc = nullptr;
    quint64 aprsBeaconHz_ = 0;            // where the periodic beacon was enabled
    QString aprsBeaconMode_;
    bool packetEnabled = false;
    int  packetMode = 300;     // 300 / 1200 / 9600 — single active modem
    // PKT TX in flight (any path).  Held from the first audio burst until
    // the rig has been unkeyed.  Replaces packetTxDraining — broader name
    // reflecting that PKT now has its own pipeline (no longer borrowing
    // FreeDV's drain machinery).
    bool packetTxBusy = false;

    // PKT USB pacer: dwThread delivers a whole frame in one audioPacket;
    // we feed it to ALSA in 10 ms slices via this timer.  Separate from
    // FreeDV's so the two codecs don't fight over a shared buffer/flag.
    QByteArray packetUsbTxBuffer;
    QTimer *packetUsbTxDrainTimer = nullptr;
    bool packetUsbTxActive = false;     // ALSA started for PKT TX
    bool packetTxAwaitingIdle = false;  // app buffer drained; waiting for
                                        // QAudioOutput → IdleState before
                                        // unkeying (replaces the old 300 ms
                                        // guess on USB).
    QTimer *packetTxIdleWatchdog = nullptr;  // backstop: some Qt5/ALSA
                                        // configurations (raw hw: devices
                                        // opened via nearestFormat) never
                                        // emit IdleState — fire the unkey
                                        // anyway so PTT can't latch on.

    // PKT LAN pacer: converter's Opus path requires fixed frame sizes, so
    // the burst is fed in 20 ms slices at wall-clock rate.
    QByteArray packetLanTxBuffer;
    QTimer *packetLanTxTimer = nullptr;
    int packetLanTxChunkBytes = 0;

    // ---- AX.25 connected-mode terminal sessions ----
    // Sessions live server-side and survive WebSocket disconnects so a
    // browser refresh keeps the session active.  ax25_link's "client" id
    // is fixed at 1 — the server is one logical app — and individual
    // sessions are keyed by sid (server-issued) and uniquely identified
    // to ax25_link by the (own, peer, chan) tuple.
    // Minimal YAPP receive-side state.  One instance per session.  Feeds
    // bytes of an incoming AX.25 data stream through a 4-state framer that
    // splits YAPP control frames (SOH <len> <type> <data>) from ordinary
    // terminal text; YAPP frames are dispatched by type and ordinary bytes
    // fall through to the scrollback.
    // YAPP packet kinds, one per leading control byte on the wire.
    // ENQ(0x05)=SI  ACK(0x06)=RR or AF  SOH(0x01)=HD  STX(0x02)=DT
    // ETX(0x03)=EF  CAN(0x18)=CN        Per IW3FQG YAPP spec.
    enum class YappKind { SI, RR, RF, AF, AT, CA, HD, DT, EF, ET, CN };

    struct YappRxState {
        // AwaitSISig / AwaitACKSub / AwaitEFSig consume the second
        // signature byte (0x01 / 0x01|0x03 / 0x01) that confirms the
        // fixed-form packets.  AwaitLen + AwaitData collect the body
        // of the length-prefixed packets (HD/DT/CN); pendingKind
        // remembers which kind the leading control byte signalled.
        enum Phase {
            Idle,
            AwaitSISig,
            AwaitACKSub,
            AwaitEFSig,
            AwaitETSig,
            AwaitLen,
            AwaitData
        } phase = Idle;
        YappKind   pendingKind = YappKind::HD;
        int        remaining = 0;
        QByteArray buffer;

        // Current file being received (HD seen, EF not yet)
        QString    filename;
        qint64     filesize = 0;
        QByteArray fileBuf;
        bool       active = false;
        qint64     lastProgressMs = 0;
    };

    // Per-session transfer tracking — shared by TX and RX so the UI can
    // show a single "transfer in progress" widget.  TX side updates are
    // driven by yappSendFile as frames are queued; RX side by
    // yappHandleFrame as DT blocks arrive.
    struct XferState {
        bool       active = false;
        QString    dir;          // "tx" or "rx"
        QString    name;
        qint64     total = 0;
        qint64     done = 0;
        qint64     lastProgressMs = 0;
        bool       abortPending = false;  // TX only
        // SI/RR handshake state:
        //   "awaiting_rr"      — TX: SI sent, waiting for peer RR
        //   "awaiting_accept"  — RX: SI received, waiting for user accept
        //   "active"           — data flowing (HD/DT/EF)
        QString    phase;
        QByteArray pendingData;  // TX: buffered file bytes until RR arrives
        // TX-side pump: the YAPP frame list, queued one at a time
        // through onPacketTxReady so at most one frame sits in
        // ax25_link's I-frame queue.  Makes Abort take effect within
        // one frame instead of waiting for a pre-queued backlog to
        // drain on the air.
        QList<QByteArray> pendingYappFrames;
        int        framesPlanned = 0;
        int        framesSent = 0;
    };

    struct TerminalSession {
        QString sid;
        int     chan = 0;
        QString ownCall;
        QString peerCall;
        QStringList digis;
        enum State { Disconnected, Connecting, Connected, Disconnecting };
        State   state = Disconnected;
        QList<QJsonObject> scrollback;        // capped via TERM_SCROLLBACK_MAX
        qint64  createdMs = 0;
        qint64  lastActivityMs = 0;
        bool    incoming = false;
        YappRxState yapp;
        XferState   xfer;
    };
    QMap<QString, TerminalSession*> termSessions;
    int termNextSidNum = 1;
    static constexpr int TERM_FIXED_CLIENT = 1;
    static constexpr int TERM_SCROLLBACK_MAX = 1000;
    QSet<QString> termRegisteredOwnCalls;   // tracked so we don't double-register

    // QSettings backing file — populated by servermain after getSettingsFilePath
    // resolves the -s flag.  Empty means "use the default (QSettings org/app)".
    QString packetSettingsFile_;
    QString instanceName_;
    // RF-KIT amplifier (rfkitconnection.h). ampJson_ is the last "amp"
    // message, replayed to browsers that connect later.
    AetherSDR::RfkitConnection *rfkit_ = nullptr;
    // MFJ-998 tuner (mfj998connection.h); tunerJson_ is the last snapshot.
    // It lives on mfjThread_: its frames have to land inside the tuner's
    // ~100 ms awake window whatever the web thread is doing. Calls into it
    // go through mfjCall (blocking, for a result) or mfjPost.
    class Mfj998Connection *mfj_ = nullptr;
    QThread *mfjThread_ = nullptr;
    void stopMfj();
    // BYPASS WHEN I DISCONNECT (QSettings "wfweb","tuner" BypassOnLeave, off
    // by default): the last operator gone for BypassLeaveSecs (30), the tuner
    // is put in bypass once, in receive, so the receivers on the same antenna
    // hear every band alike. Nothing is put back by itself.
    bool operatorOnRadio() const;
    void updateTunerLeave();
    void tunerLeaveBypass();
    void publishTuner(QJsonObject o);
    QTimer *tunerLeaveTimer_ = nullptr;
    qint64 tunerLeftAt_ = 0;             // when the last operator left
    int tunerLeaveTries_ = 0;
    // The counterpart of BYPASS WHEN I DISCONNECT: RESTORE once when an
    // operator is back (one toggle, never repeated once sent).
    void tunerReturnRestore();
    void tunerLeftSet(int v);
    bool tunerReturnPending_ = false;
    bool tunerReturnSent_ = false;
    int tunerReturnTries_ = 0;
    bool tunerHadOperator_ = false;
    bool tunerReleased_ = false;         // DISCONNECT released the radio (other pages may stay open)
    bool tunerBypassOnLeave_ = false;
    bool tunerQuietOnAir_ = true;          // no tuner reads while transmitting ([Tuner] QuietOnAir)
    // The tuner through the radio: the cables the radio reports, the one
    // chosen ([Tuner] RadioCable), and its set-up to passthrough 4800 8N1 -
    // only after the operator's CONNECT (tunerCableGo_), one setting at a
    // time, each confirmed by the radio's status.
    bool tunerViaRadio_ = false;
    QMap<QString, QJsonObject> usbCables_;
    QString tunerCable_, tunerCableWant_, tunerCableState_;
    bool tunerCableGo_ = false, tunerRadioUp_ = false, flexUsbLinkUp_ = false;
    qint64 tunerCableAskedMs_ = 0;
    int onDemandTunerWaits_ = 0;
    QTimer *tunerCableTimer_ = nullptr;
    QPointer<QObject> flexUsbPeer_;
    void tunerCableStep();
    void wireTunerToRadio();
    int tunerLeftBypass_ = 0;            // 1 bypass sent, 2 the tuner reads bypassed
    QJsonObject tunerJson_;
    QString rfkitTarget_;
    QJsonObject ampJson_;
    bool ampControlAllowed(QWebSocket *client);
    // Punch list 42 / 43: wake + keep-awake, and the radio's TX state for
    // the amp's poll schedule.
    QTimer *ampKeepAwake_ = nullptr;
    int ampKeepAwakeSecs_ = 60;
    int ampRxPollMs_ = 250, ampTxPollMs_ = 25;
    bool ampAwakeWanted_ = false;
    bool ampWaking_ = false;
    bool ampWakeRefuses(QWebSocket *client, const char *what);   // keying while the amp wakes (punch list 42)

    // Punch list 103: a remote receiver (KiwiSDR / Web-888 / UberSDR) heard
    // in place of the radio's receiver. The saved list is the station's
    // (QSettings("wfweb","receivers")); "" selected = the radio.
    RemoteRx *remoteRx_ = nullptr;
    QString remoteRxId_;
    bool remoteMuteTx_ = true;        // silence it while transmitting (else hear yourself on it)
    qint64 remoteTxAt_ = 0;           // last moment seen keyed (mute holds remoteMuteTailMs after)
    bool remoteAir_ = false;          // the Flex's interlock
    qint64 remoteHz_ = 0;
    QString remoteMode_;
    int remoteWidth_ = 0;
    bool remoteEdges_ = false;
    int remoteLo_ = 0, remoteHi_ = 0;
    int remoteCwPitch_ = 600;
    QTimer *remoteTuneTimer_ = nullptr;
    // Remote receivers cover 160 m through 10 m only: outside 1.8-29.7 MHz
    // the selected one is parked (disconnected, the radio heard) and comes
    // back by itself when the dial returns.
    bool remoteParked_ = false;
    bool remoteInBand() const;
    void remoteRxApplyBand();
    QJsonArray remoteRxList() const;
    QJsonObject remoteRxJson() const;
    void broadcastRemoteRx();
    void selectRemoteRx(const QString &id, QWebSocket *by);
    void remoteRxRetune();
    void onRemoteRxAudio(QByteArray pcm);
    void remoteRxOut(QByteArray pcm);         // remote / voted audio: MUTE ON TX, YSF, FreeDV, the browsers
    void ensureRemoteTuneTimer();
    bool remoteRxActive() const;
    bool remoteTxNow() const;
    // Receiver voting ("vote" selected): the radio and up to four remote
    // receivers heard at once, the one with the best SNR played (RxVoter,
    // include/rxvoter.h). Members, DECIDE and HOLD in the receivers settings
    // (Vote/*); LOCK is for the session.
    struct VoteMember {
        QString id;                   // "radio" or a receiver's id
        QString name;                 // for the log
        QString kind;                 // "uber", "kiwi", "web888"; "" = the radio
        RemoteRx *rx = nullptr;       // nullptr for the radio
        int lastState = 0;
        qint64 retunedAt = 0;         // the voter's tuning check last moved its dial
    };
    std::unique_ptr<RxVoter> voter_;
    QList<VoteMember> voteMembers_;
    int voteRadio_ = -1;              // the radio's member, -1 = not in the vote
    QString voteLockId_;
    QTimer *votePace_ = nullptr;      // pulls the voted audio on the PC's clock
    QTimer *voteStatus_ = nullptr;    // {type:'remoteVote'} at 4 Hz
    QElapsedTimer voteClock_;
    qint64 votePulled_ = 0;
    uint64_t voteLoggedPick_ = ~uint64_t(0);   // the last pick written to the log (its frame)
    bool voteLoggedOver_ = false;
    // Watchdog (1.0.267: the vote put out 10 s of digital silence while every
    // member had audio, until VOTE was turned off and on): the time the
    // members last brought a sample that was not zero, and how long the
    // vote's own output has been zeros (ms, not transmitting).
    qint64 voteInAt_ = 0;
    qint64 voteOutZeroMs_ = 0;
    qint64 voteOutZeroPeakMs_ = 0;   // the longest such run since the last browser-silence log line
    bool voteRestarting_ = false;
    void voteWatchdog(const QByteArray &out, bool paused);
    qint64 voteTimingAt_ = 0;     // next "vote timing" log line (ms since epoch; 0 = vote just started)
    double voteHoldMs_ = 0.0;     // the radio's audio held by the vote, smoothed (remoteVote radioHoldMs)
    QVector<uint32_t> voteLoggedLate_;                     // per member: LATE changes written to the log
    QVector<float> voteLoggedStall_;                       // per member: STALLS hold written to the log
    // Per member: how much it holds every receiver back (shown once over
    // 150 ms for 3 s, cleared under 100 ms), and since when it is over.
    QVector<float> voteSlowMs_;
    QVector<qint64> voteSlowSince_;
    QVector<float> voteSlowLogged_;
    qint64 voteSlowAt_ = 0;
    void voteStateLog(qint64 now);                          // a receiver without audio or voice, and back
    struct VoteSeen { int said = 0, now = 0; qint64 voiceAt = 0, liveAt = 0, since = 0; };
    QHash<QString, VoteSeen> voteSeen_;
    qint64 voteSeenDue_ = 0;
    uint64_t voteLoggedShared_ = 0;
    // AF while a remote receiver or the vote is heard: only the volume of
    // what is heard, never sent to the radio (the comparator's inputs are
    // held at one level, voteFlexLevel). Taken from the radio when one
    // starts, given back to it when the radio is heard again. -1 = the
    // radio's own AF is in use. The volume follows the Flex's own taper,
    // about 1 dB a step (1.0.252 / 1.0.255: 11 steps = 10.7 dB): at the
    // audio level that puts the radio at the receivers' level
    // (remoteAfRef_, Vote/FlexLevel when the remote receiver or vote
    // started) it plays as received, so AF sounds the same voting or not.
    int remoteAf_ = -1;
    int remoteAfRef_ = 50;      // 0..100
    std::unique_ptr<PeakLimiter> remoteLim_;   // one remote receiver's audio after AF
    int remoteLimRate_ = 0;
    int radioAf_ = -1;          // the radio's AF as it last reported it
    // The Flex's audio level while voting (0..255 as funcAfGain; -1 = not
    // set yet): 50 % at the start, then stepped at the end of an over until
    // its speech arrives at the remote receivers' level (voteFlexLevel).
    int voteFlexAf_ = -1;
    // R3: while the radio is in the vote its AGC and AGC threshold / RF gain
    // are held where they were (a change moves its level and noise against
    // the other receivers mid-over); a change asked for then is kept here
    // and sent when the vote ends. -1 = none.
    // The same with the AF it had before the vote moved it. Kept per radio in
    // the receivers settings (Owed/<radio>/<model>/) until sent, so that a
    // link that goes first gets them when it is back, and no other radio does.
    int voteHeldAgc_ = -1, voteHeldRf_ = -1;
    int remoteOwedAf_ = -1;
    QString remoteOwedKey_;               // the radio they belong to
    bool remoteRigReady_ = false;         // it is there and takes settings (a Flex: it has a slice)
    void remoteRigTalks();
    bool remoteOwedWait_ = false;         // the link is being closed: nothing more is sent on it
    void remoteOwe(int &what, const char *name, int value);
    void remoteOwedLoad();
    bool remoteGiveBack();                // true = something was sent
    bool remoteOffBeforeRigGoes(const char *why);
    bool releaseHeld_ = false;            // the link closes once what was owed is out
    void releaseRig(const char *why);
    void releaseRigNow();
    void releaseRigAfterTuner();
    bool tunerBypassBeforeRigGoes();
    bool tunerBypassPending() const;
    void radioSwitchWhenLetGo(int idx, const QString &who);
    int tunerReleaseWaits_ = 0;
    bool releaseRigFlush();
    // Voting is held while the voice measure means nothing: CW or a narrow
    // filter, a digital mode of the server's or of a page's (FT8, JS8, SSTV, packet).
    QSet<QWebSocket *> voteHoldClients_;
    QString voteHold_;                    // "", "cw", "digital"
    void voteHoldUpdate();
    int remoteMuteTailMs() const;         // how late the end of this station's own over still is
    bool voteHolds(funcs f, int value);
    void voteFlexLevel();
    void remoteAfSync();
    void remoteAfSet(int val);
    double remoteAfGain() const;
    static double voteGoodDb(QSettings &st);
    void voteSlowUpdate();
    QVector<uint32_t> voteLoggedLost_;                      // per member: lost-audio restarts written to the log
    QVector<QPair<uint32_t, uint32_t>> voteLoggedAlign_;   // per member: re-lines, restarts written to the log
    bool voteActive() const;
    bool voteRadioWanted() const { return voteActive() && voteRadio_ >= 0; }
    bool startVote(QWebSocket *by);
    void syncVoteMembers();                   // bring the running vote's members to the saved list, the others untouched
    int voteIndexOf(const RemoteRx *rx) const;
    void voteMembersChanged(QWebSocket *by);
    qint64 voteRestartAt_ = 0;                // the watchdog last started it over
    void stopVote();
    void votePush(int member, const QByteArray &pcm);
    void voteTick();
    void voteLog();
    void broadcastVote();
    QJsonObject voteConfigJson() const;
    void deliverRxPcm(audioPacket audio);     // PCM at rigSampleRate to packet, NNR and the browsers
    // Punch list 61: when the amp stopped answering the request in flight
    // (ms since epoch; 0 = answering). Sent as noAnswerMs while connected.
    qint64 ampSilentSinceMs_ = 0;
    bool ampTxRig_ = false, ampTxAir_ = false;
    bool tunerOwnedByRig_ = true;
    bool ampOwnedByRig_ = true;   // punch list 89b, setAmpOwnedByRig
    bool ampKeyedPublished_ = false;   // the `keyed` last sent to the pages
    void updateAmpAwake(bool ampJustConnected = false);
    void updateAmpTx();
    // The tuner hears when the radio is transmitting, so that it is asked
    // nothing on the air: any holder here, the rig's TX status, the Flex's
    // interlock, another station on this Flex.
    void updateTunerTx();
    bool tunerTx_ = false, flexOtherTx_ = false;
    bool ampFault_ = false;          // the amp reports a fault: RESET acts
    // Punch list 48: polled only while a browser is connected.
    QString rfkitHost_;
    quint16 rfkitPort_ = 8080;
    bool ampIdle_ = false;           // no browser: no requests to the amp
    QTimer *ampIdleTimer_ = nullptr;
    int ampIdleGraceSecs_ = -1;
    void updateAmpPolling();
    // Punch list 49 / 50: the reason last logged, and who sent the last amp
    // command (an amp refusal goes back to that browser).
    QString ampFailLogged_;
    QPointer<QWebSocket> ampCmdClient_;
    QJsonObject flexDspJson_;
    QJsonArray flexMemoriesJson_;
    bool haveFlexMemories_ = false;   // last flexDsp snapshot, replayed to new browsers

    // --on-demand (setOnDemand). onDemandPending_ is set between asking
    // servermain to connect and its setLanInfo() answer, so a burst of
    // browser connections asks once.
    int onDemandIdleSec_ = 0;
    QTimer *onDemandTimer_ = nullptr;
    bool onDemandPending_ = false;
    void onDemandBrowserArrived();
    void onDemandBrowserLeft();
    void publishAmp();
    Logbook logbook_;
    bool logbookPersistent_ = true;   // false: container without a volume, file dies with it
    QUdpSocket *wsjtxSocket_ = nullptr;
    QHostAddress wsjtxAddress_;
    quint16 wsjtxPort_ = 2237;
    bool wsjtxEnabled_ = false;
    bool wsjtxDecodes_ = false;
    QTimer *wsjtxHeartbeatTimer_ = nullptr;
    QString wsjtxId_ = QStringLiteral("wfweb");
    QString wsjtxTarget_;
    // Two browsers decoding the same audio would forward the same decode
    // twice; remember what went out recently, keyed on time+df+text.
    QHash<QString, qint64> wsjtxDecodesSent_;
    void    packetLoadSettings();
    void    packetSaveSettings();

    QString termMakeSid();
    QJsonObject termSessionToJson(const TerminalSession *s) const;
    QJsonObject termScrollbackEntry(const QString &dir, const QByteArray &data);
    // YAPP helpers
    void       yappFeedIncoming(TerminalSession *s, const QByteArray &chunk,
                                QByteArray &textOut);
    void       yappHandleFrame(TerminalSession *s, YappKind kind, const QByteArray &data);
    void       yappSendFile   (TerminalSession *s, const QString &name,
                                const QByteArray &data);
    void       yappStartDataPhase(TerminalSession *s);
    void       yappPumpNextFrame(TerminalSession *s);
    TerminalSession *yappFindActiveTxXfer();
    void       yappSendRR     (TerminalSession *s);   // ACK 0x01
    void       yappSendRF     (TerminalSession *s);   // ACK 0x02
    void       yappSendAF     (TerminalSession *s);   // ACK 0x03
    void       yappSendAT     (TerminalSession *s);   // ACK 0x04
    void       yappSendAB     (TerminalSession *s);   // CN with no reason
    void       yappAbortSend  (TerminalSession *s);
    void       xferBroadcastStart(const TerminalSession *s);
    void       xferBroadcastProgress(TerminalSession *s, bool force = false);
    void       xferBroadcastEnd(const TerminalSession *s, bool aborted);
    // Per-kind frame builders.  Each returns the exact bytes to queue
    // into the AX.25 I-frame info field.
    static QByteArray yappBuildSI();                              // ENQ 01
    static QByteArray yappBuildRR();                              // ACK 01
    static QByteArray yappBuildRF();                              // ACK 02
    static QByteArray yappBuildAF();                              // ACK 03
    static QByteArray yappBuildAT();                              // ACK 04
    static QByteArray yappBuildHD(const QString &name, qint64 size);  // SOH len data
    static QByteArray yappBuildDT(const QByteArray &chunk);        // STX len data
    static QByteArray yappBuildEF();                              // ETX 01
    static QByteArray yappBuildET();                              // EOT 01
    static QByteArray yappBuildCN(const QString &reason = {});     // CAN len [reason]
    void termAppendScrollback(TerminalSession *s, const QJsonObject &entry);
    void termBroadcastSession(const TerminalSession *s);
    void termBroadcastData(const QString &sid, const QJsonObject &entry);
    TerminalSession *termFindByEndpoints(int chan, const QString &own, const QString &peer);
    void termEnsureRegistered(int chan, const QString &ownCall);

private slots:
    // AX25LinkProcessor signal handlers (queued).
    void onAxLinkEstablished(int client, int chan,
                             const QString &peerCall, const QString &ownCall,
                             bool incoming);
    void onAxLinkTerminated (int client, int chan,
                             const QString &peerCall, const QString &ownCall,
                             int timeout);
    void onAxRxData         (int client, int chan,
                             const QString &peerCall, const QString &ownCall,
                             int pid, const QByteArray &data);
    void onAxDataAcked      (int client, int chan,
                             const QString &ownCall, const QString &peerCall,
                             int count);

private:

    // Memory channel scanning
    QMap<quint32, memoryType> memories;  // key = (group << 16) | channel
    QSet<quint32> memoryScanSeen;         // keys reported by the running scan
    bool memoryScanActive = false;
    int memoryScanCurrent = 0;
    int memoryScanEnd = 0;
    int memoryScanGroup = 0;
    QTimer *memoryScanTimer = nullptr;
    QJsonObject memoryToJson(const memoryType &mem);
    QString modeRegToString(quint8 reg) const;
    void scanNextMemory();
    bool recallMemoryOnRig(int channel, int group, QString *error = nullptr);
    bool memoryContentsSupported() const;
    void sendMemoryError(QWebSocket *client, const QString &error);

    // wfweb's own channels, for rigs that can't store one (issue #114).
    // Used exactly when memoryContentsSupported() is false, so the two paths
    // never both apply and the browser talks the same protocol to either.
    MemoryStore memStore;
    QJsonObject localMemoryToJson(const localMemory &m) const;
    void sendLocalMemories(QWebSocket *client);
    bool writeLocalMemory(int channel, const QString &name, QString *error);
    bool recallLocalMemory(int channel, QString *error);
    // Replay a stored frequency + mode onto the current VFO. Shared by the
    // local-memory recall and by recallMemoryOnRig()'s no-select-command
    // fallback, which does exactly the same thing from the rig's own cache.
    void applyMemoryToVfo(qint64 hz, quint8 modeReg, quint8 filter, quint8 datamode);

    // setBand write-back: the band stacking register being left and the VFO
    // state to store in it. Filled by the setBand handler, consumed by the
    // matching 1A 01 reply in receiveCache() (read-modify-write).
    struct { int bsr = 0; int reg = 0; qint64 hz = 0; quint8 mode = 0; quint8 filter = 0; } pendingBsrSave;
    // Set right before queueing the write-back: queue->add() echoes the
    // value through receiveCache() synchronously, and that echo carries a
    // real frequency, so it is otherwise indistinguishable from a reply.
    bool bsrWriteEchoPending = false;

    // Repeater access tone (TONE / TSQL / DTCS). Rigs speak one of two
    // dialects — the single "Tone Squelch Type" register (IC-705/9700/905) or
    // independent TONE/TSQL/DTCS booleans (IC-7300/7610/…) — and these two
    // helpers hide the difference behind one rptAccessTxRx_t.
    // Tone state is mirrored into these members by receiveCache() rather than
    // read back out of the queue on demand. receiveCache() can run
    // *synchronously inside* cachingQueue::receiveValue() — Qt picks a direct
    // connection when the emit happens on the receiver's own thread, which is
    // exactly what applyToneMode() does — and the queue mutex is held for the
    // duration. Calling queue->getCache() from there deadlocks.
    rptAccessTxRx_t toneModeCache = ratrNN;   // the 0x16 0x5D dialect
    bool toneFlagTone = false;                // the 0x16 0x42/0x43/0x4B dialect
    bool toneFlagTsql = false;
    bool toneFlagDtcs = false;
    rptAccessTxRx_t currentToneMode() const;
    void applyToneMode(rptAccessTxRx_t mode);
    // The boolean dialect needs three writes (and answers three reads) for one
    // mode, so the folded value is briefly nonsense — TONE on its way to TSQL
    // reads as TONE(T)/TSQL(R) in between. Clients are told once things settle.
    int slowPollTick = 0;        // 5 s tick in sendPeriodicStatus (duplex offset, tuner status)
    ServerLoad serverLoad;       // CPU / memory sampler for the CPU chip
    // Receive noise reduction for the radios other than the Flex (punch
    // list 19d) and, on a Flex, after the vote / a remote receiver (103): a
    // flexRxDsp of its own - the Flex's worker, with its overload ladder and
    // pass-through when behind - on nnrThread_, fed and answered by posted
    // calls, so the web thread never waits on it. The settings live here.
    rxNrConfig nnrCfg_;
    bool nnrCfgLoaded_ = false;
    QThread *nnrThread_ = nullptr;
    flexRxDsp *nnrDsp_ = nullptr;
    int nnrInFlight_ = 0;                   // blocks posted, not yet back (keeps the order)
    quint32 nnrSeq_ = 0;
    bool nnrActive_ = false, nnrStepped_ = false, nnrOnNr2_ = false;   // as the worker reports
    int nnrModelInUse_ = 0, nnrDelayMs_ = 0;
    void nnrEnsureCfg();
    bool nnrAdoptFlex(const QJsonObject &state);
    void nnrApplyCfg();
    void nnrEnsureDsp();
    void onNnrAudio(const audioPacket &pkt);
    void nnrStateChanged();
    void sendRxPcmToClients(const QByteArray &pcm);
    // Gaps in the RX audio sent to the browsers (server side), logged so a
    // gap heard in the browser can be told apart from one on the network.
    QElapsedTimer rxSendClock_;
    qint64 rxSendGapLoggedAt_ = 0;
    qint64 rxZeroSamples_ = 0;
    int nnrModeKind_ = -1;       // modeInfo.mk of the current mode
    bool nnrTx_ = false;
    bool txMetersPolled_ = false;   // Po / SWR / ALC in the queue (only while transmitting)
    void setTxMeterPolling(bool tx);
    bool nnrForThisRig() const;
    bool nnrRx(const QByteArray &pcm);      // true: posted to the worker, sent when it is back
    bool nnrFlexRemote() const;             // a Flex, with a remote receiver or the vote heard
    void updateFlexNnrRemote();
    void flexNnrShown(QJsonObject &o) const;
    bool flexNnrRemote_ = false;            // what the Flex was last told
    QJsonObject nnrStateJson();
    QTimer *serverLoadTimer = nullptr;
    QTimer *toneModeNotifyTimer = nullptr;
    void scheduleToneModeNotify();
    void addToneCaps(QJsonObject &o) const;
    void addBandCaps(QJsonObject &o) const;
    void addTxMeterCaps(QJsonObject &o) const;
    void addTxMeterReadings(QJsonObject &o) const;
    void applyTxMeterPoll();
    void addToneStatus(QJsonObject &o);
    bool toneCommandsAvailable() const;
};

#endif // WEBSERVER_H
