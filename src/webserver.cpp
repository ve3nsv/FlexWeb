#include "webserver.h"
#include "serverload.h"
#include "serverupgrade.h"
#include "zipwriter.h"
#include "rfkitconnection.h"
#include "mfj998connection.h"
#include "remoterx.h"
#include "rxvoter.h"
#include "flexrxdsp.h"
#include <QUuid>
// Punch list 103: the saved remote receivers (defined at the end of the file).
static QList<RemoteRx::Receiver> readAllReceivers();
static bool readReceiver(const QString &id, RemoteRx::Receiver &out);
static void writeReceivers(const QList<RemoteRx::Receiver> &list);
#include "freedvprocessor.h"
#include <QtMath>
#include <codec2/freedv_api.h>
#include "logcategories.h"
#include "wfweb_version.h"
#include "wsjtxmessage.h"
#include "calllookup.h"
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QJsonDocument>
#include <QRegularExpression>
#include <algorithm>

#include <QStandardPaths>
#include <QDir>
#include <QDirIterator>
#include <QCryptographicHash>
#include <QProcess>
#include <QSaveFile>
#include <QSettings>
#include <QSslConfiguration>
#include <QTimer>
#include <QThread>
#include <QDateTime>
#include <QMetaMethod>
#include <QHostInfo>
#include <QPointer>
#include <QThreadPool>
#include <QtEndian>

#ifdef Q_OS_WIN
#include <windows.h>
#include <objbase.h>
#endif

#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/pem.h>
#include <openssl/bn.h>
#endif

#ifdef Q_OS_MACOS
#include "tlsproxy.h"
#endif

// Fixed TX gain applied to RADE modem output (and the EOO frame) in the
// webserver before writing to the USB CODEC. Combined with its txScale()
// in radeprocessor.cpp, this gives a stable drive level that hits ~100%
// power on a full-duty signal. Kept separate from freedvTxGain so the
// classic-FreeDV ALC loop can't affect RADE.
static constexpr float RADE_TX_GAIN = 0.4f;

// Repeater duplex direction on the wire. The browser and the REST clients
// speak these three names; the parser only ever caches simplex / DUP- / DUP+,
// so the default arm is just a guard.
// The rig's make for the browser (its CW keyer model keys Icom timing).
static QString manufacturerName(manufacturersType_t m)
{
    switch (m) {
    case manufIcom: return QStringLiteral("Icom");
    case manufKenwood: return QStringLiteral("Kenwood");
    case manufYaesu: return QStringLiteral("Yaesu");
    case manufFlexRadio: return QStringLiteral("FlexRadio");
    }
    return QStringLiteral("Unknown");
}

// Punch list 78: the rig's tone menu (IC-7300 SET > Tone Control / TBW), CI-V
// 1A 05 - bass / treble 0-10 (the rig shows -5..+5) - and 16 58 (SSB TX
// bandwidth 0 WIDE, 1 MID, 2 NAR). Only what the rig file declares is
// offered; read when the page opens the panel (getToneCtls), not polled.
static const struct { const char *key; funcs func; } kToneCtls[] = {
    { "ssbTxBass", funcSSBTXBass }, { "ssbTxTreble", funcSSBTXTreble },
    { "amTxBass",  funcAMTXBass },  { "amTxTreble",  funcAMTXTreble },
    { "fmTxBass",  funcFMTXBass },  { "fmTxTreble",  funcFMTXTreble },
    { "ssbRxBass", funcSSBRXBass }, { "ssbRxTreble", funcSSBRXTreble },
    { "amRxBass",  funcAMRXBass },  { "amRxTreble",  funcAMRXTreble },
    { "fmRxBass",  funcFMRXBass },  { "fmRxTreble",  funcFMRXTreble },
    { "ssbTxBw",   funcSSBTXBandwidth },
};
static const char *toneCtlKey(funcs f)
{
    for (const auto &t : kToneCtls) if (t.func == f) return t.key;
    return nullptr;
}

static QString duplexModeName(duplexMode_t dm)
{
    switch (dm) {
    case dmDupMinus: return QStringLiteral("DUP-");
    case dmDupPlus:  return QStringLiteral("DUP+");
    default:         return QStringLiteral("OFF");
    }
}

// Inverse of duplexModeName(). Returns dmSimplex for anything unrecognised,
// which is the safe direction: it turns the repeater shift off.
static duplexMode_t duplexModeFromName(const QString &name)
{
    if (name.compare(QLatin1String("DUP-"), Qt::CaseInsensitive) == 0) return dmDupMinus;
    if (name.compare(QLatin1String("DUP+"), Qt::CaseInsensitive) == 0) return dmDupPlus;
    return dmSimplex;
}

// Repeater access tone on the wire. The names follow the labels Icom prints on
// the rig itself, so what the browser shows matches the front panel. The UI
// only offers the first four; the combined modes exist because a rig with the
// "Tone Squelch Type" register can be left in one from its front panel and we
// must be able to report that faithfully rather than lie about it.
static QString toneModeName(rptAccessTxRx_t m)
{
    switch (m) {
    case ratrTN: return QStringLiteral("TONE");
    case ratrNT: return QStringLiteral("TSQL");
    case ratrDD: return QStringLiteral("DTCS");
    case ratrDN: return QStringLiteral("DTCS(T)");
    case ratrTD: return QStringLiteral("TONE(T)/DTCS(R)");
    case ratrDT: return QStringLiteral("DTCS(T)/TSQL(R)");
    case ratrTT: return QStringLiteral("TONE(T)/TSQL(R)");
    default:     return QStringLiteral("OFF");
    }
}

// Inverse of toneModeName(). Anything unrecognised turns the tone off, which
// is the safe direction — it can only stop us keying a repeater, never start.
static rptAccessTxRx_t toneModeFromName(const QString &name)
{
    const QString n = name.trimmed().toUpper();
    if (n == QLatin1String("TONE"))            return ratrTN;
    if (n == QLatin1String("TSQL"))            return ratrNT;
    if (n == QLatin1String("DTCS"))            return ratrDD;
    if (n == QLatin1String("DTCS(T)"))         return ratrDN;
    if (n == QLatin1String("TONE(T)/DTCS(R)")) return ratrTD;
    if (n == QLatin1String("DTCS(T)/TSQL(R)")) return ratrDT;
    if (n == QLatin1String("TONE(T)/TSQL(R)")) return ratrTT;
    return ratrNN;
}

// Look a tone / DTCS register up in the rig's own table. The toneInfo we hand
// the queue carries the rig's label as well as the register, because the
// memory writer matches stored channels by name.
static bool findToneByReg(const std::vector<toneInfo> &table, ushort reg, toneInfo *out)
{
    for (const toneInfo &t : table) {
        if (t.tone == reg) { *out = t; return true; }
    }
    return false;
}

// Does the mode transmit a CTCSS tone / squelch on one?
static bool toneModeUsesTone(rptAccessTxRx_t m)
{
    return m == ratrTN || m == ratrTD || m == ratrTT;
}
static bool toneModeUsesTsql(rptAccessTxRx_t m)
{
    return m == ratrNT || m == ratrDT || m == ratrTT;
}
static bool toneModeUsesDtcs(rptAccessTxRx_t m)
{
    return m == ratrDD || m == ratrDN || m == ratrTD || m == ratrDT;
}

webServer::webServer(QObject *parent) :
    QObject(parent)
{
    // wfweb's own memory channels (issue #114), next to the generated TLS
    // cert. Opened unconditionally: whether it gets used is decided per rig
    // by memoryContentsSupported(), which needs rigCaps we don't have yet.
    memStore.open(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                  + "/memories.json");
    remoteMuteTx_ = QSettings("wfweb", "receivers").value("MuteTx", true).toBool();   // punch list 103
}

namespace {
// The MFJ-998 connection runs on its own thread (webServer::mfjThread_): a
// call that needs its answer waits for it there, the rest are posted.
template <typename F> bool mfjCall(Mfj998Connection *m, F f)
{
    bool r = false;
    QMetaObject::invokeMethod(m, [&r, &f]() { r = f(); }, Qt::BlockingQueuedConnection);
    return r;
}
template <typename F> void mfjPost(Mfj998Connection *m, F f)
{
    QMetaObject::invokeMethod(m, std::move(f), Qt::QueuedConnection);
}
} // namespace

webServer::~webServer()
{
    if (rxOpusEnc) { opus_encoder_destroy(rxOpusEnc); rxOpusEnc = nullptr; }
    for (OpusDecoder *d : txOpusDec) opus_decoder_destroy(d);
    txOpusDec.clear();
    wsjtxSendClose();
    // Restore DATA MOD OFF setting if mic was active.  ~servermain() waits
    // for the queue to dispatch this before it closes the rig port.
    if (dataOffModSaved && queue) {
        queue->addUnique(priorityImmediate, queueItem(funcDATAOffMod, QVariant::fromValue<rigInput>(savedDataOffMod), false, 0));
        dataOffModSaved = false;
        micActiveClient = nullptr;
        qInfo() << "Web: Restored DATA MOD OFF setting (server shutting down)";
    }
    // The radio's AF, AGC and RF gain back too, the same way.
    if (!remoteRxId_.isEmpty()) {
        stopVote();
        remoteRxId_.clear();
        remoteAf_ = -1;
        remoteGiveBack();
    }
    if (statusTimer) {
        statusTimer->stop();
    }
    usbTxReset();
    if (usbAudioOutput) {
        usbAudioOutput->stop();
        delete usbAudioOutput;
        usbAudioOutput = nullptr;
        usbAudioOutputDevice = nullptr;
    }
    if (usbAudioPollTimer) {
        usbAudioPollTimer->stop();
        delete usbAudioPollTimer;
        usbAudioPollTimer = nullptr;
    }
    if (usbAudioInput) {
        usbAudioInput->stop();
        delete usbAudioInput;
        usbAudioInput = nullptr;
    }
    if (freedvTxDrainTimer) {
        freedvTxDrainTimer->stop();
    }
    if (freedvThread) {
        freedvThread->quit();
        freedvThread->wait();
    }
    stopMfj();
    if (ysfThread) {
        ysfThread->quit();
        ysfThread->wait();
    }
    if (nnrThread_) {
        nnrThread_->quit();
        nnrThread_->wait();
    }
    if (radeThread) {
        if (radeProcessor) radeProcessor->stopRequested.store(true);
        radeThread->quit();
        radeThread->wait();
    }
    if (dwThread) {
        dwThread->quit();
        dwThread->wait();
    }
    if (txConverterThread) {
        txConverterThread->quit();
        txConverterThread->wait();
    }
    if (rxConverterThread) {
        rxConverterThread->quit();
        rxConverterThread->wait();
    }
#ifdef Q_OS_MACOS
    if (tlsProxyWorker) {
        tlsProxyWorker->stop();
    }
    if (tlsProxyThread) {
        tlsProxyThread->quit();
        tlsProxyThread->wait();
    }
#endif
    if (wsServer) {
        wsServer->close();
    }
    if (restServer) {
        restServer->close();
    }
    if (httpServer) {
        httpServer->close();
    }
    audioClients.clear();
    qDeleteAll(wsClients);
    wsClients.clear();
}


#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
// Generate a self-signed PEM certificate and key using the OpenSSL C API.
// Returns true on success, writing PEM files to certPath and keyPath.
static bool generateSelfSignedCert(const QString &certPath, const QString &keyPath)
{
    bool ok = false;
    EVP_PKEY *pkey = nullptr;
    X509 *x509 = nullptr;
    BIO *certBio = nullptr;
    BIO *keyBio = nullptr;
    RSA *rsa = nullptr;
    BIGNUM *bn = nullptr;

    // Generate 2048-bit RSA key
    pkey = EVP_PKEY_new();
    if (!pkey) goto cleanup;

    rsa = RSA_new();
    bn = BN_new();
    if (!rsa || !bn) goto cleanup;
    if (!BN_set_word(bn, RSA_F4)) goto cleanup;
    if (!RSA_generate_key_ex(rsa, 2048, bn, nullptr)) goto cleanup;
    if (!EVP_PKEY_assign_RSA(pkey, rsa)) goto cleanup;
    rsa = nullptr; // now owned by pkey

    // Create X509 certificate
    x509 = X509_new();
    if (!x509) goto cleanup;

    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_get_notBefore(x509), 0);
    X509_gmtime_adj(X509_get_notAfter(x509), 365L * 10 * 24 * 3600); // 10 years
    X509_set_pubkey(x509, pkey);

    {
        X509_NAME *name = X509_get_subject_name(x509);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>("FlexWeb"), -1, -1, 0);
        X509_set_issuer_name(x509, name); // self-signed
    }

    if (!X509_sign(x509, pkey, EVP_sha256())) goto cleanup;

    // Write certificate PEM
    certBio = BIO_new_file(certPath.toLocal8Bit().constData(), "wb");
    if (!certBio) goto cleanup;
    if (!PEM_write_bio_X509(certBio, x509)) goto cleanup;

    // Write private key PEM (unencrypted)
    keyBio = BIO_new_file(keyPath.toLocal8Bit().constData(), "wb");
    if (!keyBio) goto cleanup;
    if (!PEM_write_bio_PrivateKey(keyBio, pkey, nullptr, nullptr, 0, nullptr, nullptr)) goto cleanup;

    ok = true;

cleanup:
    if (certBio) BIO_free(certBio);
    if (keyBio) BIO_free(keyBio);
    if (x509) X509_free(x509);
    if (pkey) EVP_PKEY_free(pkey);
    if (rsa) RSA_free(rsa);
    if (bn) BN_free(bn);
    return ok;
}
#endif // Q_OS_WIN || Q_OS_MACOS

// The first PEM block of a file whose label ends in `label`, decoded; empty
// when there is none or it is cut short (the DER length does not add up).
static QByteArray pemBlock(const QString &path, const QByteArray &label)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QByteArray();
    const QByteArray t = f.read(1 << 20);
    const int name = t.indexOf(label + "-----");
    const int from = name < 0 ? -1 : name + label.size() + 5;
    const int to = from < 0 ? -1 : t.indexOf("-----END", from);
    if (to < 0) return QByteArray();
    const QByteArray der = QByteArray::fromBase64(t.mid(from, to - from));
    if (der.size() < 4 || quint8(der[0]) != 0x30) return QByteArray();
    int len = quint8(der[1]), head = 2;
    if (len & 0x80) {
        const int n = len & 0x7f;
        if (n < 1 || n > 3 || der.size() < 2 + n) return QByteArray();
        len = 0;
        for (int i = 0; i < n; ++i) len = (len << 8) | quint8(der[2 + i]);
        head += n;
    }
    return head + len == der.size() ? der : QByteArray();
}

// Why this certificate / key pair cannot be used; empty = it can.
static QString sslPairFault(const QString &certPath, const QString &keyPath)
{
    const QByteArray cert = pemBlock(certPath, "CERTIFICATE"), key = pemBlock(keyPath, "PRIVATE KEY");
    if (cert.isEmpty()) return QStringLiteral("the certificate cannot be read");
    if (key.isEmpty()) return QStringLiteral("the private key cannot be read");
    // RSA: the modulus (in front of the public exponent 65537) is in both.
    const int e = cert.indexOf(QByteArray::fromHex("0203010001"));
    if (e >= 64 && !key.contains(cert.mid(e - 64, 64)))
        return QStringLiteral("the private key does not belong to the certificate");
    return QString();
}

static bool writeWhole(const QString &path, const QString &from)
{
    QFile in(from);
    if (!in.open(QIODevice::ReadOnly)) return false;
    QSaveFile out(path);                 // replaces the file in one step
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    out.write(in.readAll());
    return out.commit();
}

// Makes a new pair next to the old one, then puts it in place, the key
// first: whatever interrupts it, a pair that does not match is made again.
static bool generateSslPair(const QString &certPath, const QString &keyPath)
{
    const QString newCert = certPath + ".new", newKey = keyPath + ".new";
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // Use OpenSSL C API directly (openssl CLI not available on Windows,
    // avoids Secure Transport issues on macOS)
    bool ok = generateSelfSignedCert(newCert, newKey);
    if (!ok) qWarning() << "Web: Failed to generate SSL certificate via OpenSSL API";
#else
    QProcess proc;
    proc.start("openssl", QStringList()
        << "req" << "-x509" << "-newkey" << "rsa:2048"
        << "-keyout" << newKey << "-out" << newCert
        << "-days" << "3650" << "-nodes"
        << "-subj" << "/CN=FlexWeb");
    bool ok = proc.waitForFinished(10000) && proc.exitCode() == 0;
    if (!ok) qWarning() << "Web: Failed to generate SSL certificate:" << proc.readAllStandardError();
#endif
    if (ok) {
        const QString why = sslPairFault(newCert, newKey);
        if (!why.isEmpty()) qWarning().noquote() << "Web: the new SSL certificate is not usable:" << why;
        ok = why.isEmpty() && writeWhole(keyPath, newKey) && writeWhole(certPath, newCert);
        if (!ok) qWarning() << "Web: Failed to save the new SSL certificate at" << certPath;
    }
    QFile::remove(newCert);
    QFile::remove(newKey);
    if (ok) qInfo() << "Web: SSL certificate generated at" << certPath;
    return ok;
}

bool webServer::setupSsl()
{
    if (!QSslSocket::supportsSsl()) {
        qInfo() << "Web: SSL not supported on this system, using plain HTTP";
        return false;
    }

    QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dataDir);
    QString certPath = dataDir + "/wfweb-web.crt";
    QString keyPath = dataDir + "/wfweb-web.key";

    // Generate self-signed cert if not present
    if (!QFile::exists(certPath) || !QFile::exists(keyPath)) {
        qInfo() << "Web: Generating self-signed SSL certificate...";
        if (!generateSslPair(certPath, keyPath)) return false;
    } else {
        // A damaged pair used to switch encryption off at every start.
        const QString why = sslPairFault(certPath, keyPath);
        if (!why.isEmpty()) {
            qWarning().noquote() << "Web:" << why << "- making a new certificate (browsers ask to accept it once); the old files are kept as .bad";
            for (const QString &p : {certPath, keyPath}) {
                QFile::remove(p + ".bad");
                QFile::rename(p, p + ".bad");
            }
            if (!generateSslPair(certPath, keyPath)) return false;
        }
    }

#ifdef Q_OS_MACOS
    sslCertPath = certPath;
    sslKeyPath = keyPath;
    // On macOS, Qt5 uses Secure Transport which always sends CertificateRequest
    // to clients, causing Safari to prompt for a client certificate.
    // Use an OpenSSL-based TLS proxy instead.
    if (!QSslSocket::sslLibraryVersionString().contains("OpenSSL")) {
        useOpenSslProxy = true;
        qInfo() << "Web: Will use OpenSSL TLS proxy (Secure Transport workaround)";
        return true;
    }
#endif

    // Load certificate into Qt types (non-proxy path)
    QFile certFile(certPath);
    if (!certFile.open(QIODevice::ReadOnly)) {
        qWarning() << "Web: Cannot read SSL certificate";
        return false;
    }
    sslCert = QSslCertificate(&certFile, QSsl::Pem);
    certFile.close();
    if (sslCert.isNull()) {
        qWarning() << "Web: Invalid SSL certificate";
        return false;
    }

    // Load private key
    QFile keyFile(keyPath);
    if (!keyFile.open(QIODevice::ReadOnly)) {
        qWarning() << "Web: Cannot read SSL private key";
        return false;
    }
    const QByteArray keyPem = keyFile.readAll();
    keyFile.close();
    sslKey = QSslKey(keyPem, QSsl::Rsa, QSsl::Pem);
    if (sslKey.isNull()) sslKey = QSslKey(keyPem, QSsl::Ec, QSsl::Pem);
    if (sslKey.isNull()) {
        qWarning() << "Web: Invalid SSL private key";
        return false;
    }

    qInfo() << "Web: SSL certificate loaded successfully";
    return true;
}

void webServer::init(quint16 httpPort, quint16 wsPort)
{
    webHttpsPort = httpPort; // remembered for the REST-port signpost (#69)
    this->setObjectName("Web Server");
    queue = cachingQueue::getInstance();
    rigCaps = queue->getRigCaps();

    connect(queue, SIGNAL(rigCapsUpdated(rigCapabilities*)), this, SLOT(receiveRigCaps(rigCapabilities*)));
    connect(queue, SIGNAL(cacheUpdated(cacheItem)), this, SLOT(receiveCache(cacheItem)));

    // A rig that keeps refusing the tuner-status read has nothing to tune (an
    // IC-705 declares the command for the optional AH-705 and answers FA
    // without one): pull the TUNE tile once the queue gives up on the read.
    // receiveCache() restores it the moment a real value arrives.
    connect(queue, &cachingQueue::cacheRejected, this, [this](cacheItem item) {
        if (item.command != funcTunerStatus || tunerRejected) return;
        tunerRejected = true;
        QJsonObject update;
        update["type"] = "update";
        update["hasTuner"] = false;
        sendJsonToAll(update);
    });

    upgrade_ = new ServerUpgrade(this);
    upgrade_->changed = [this]() { sendServerInfo(); };
    upgrade_->transmitting = [this]() { return remoteTxNow(); };

    sslEnabled = setupSsl();
    httpsActive_ = sslEnabled;

    if (sslEnabled) {
#ifdef Q_OS_MACOS
        if (useOpenSslProxy) {
            // macOS: plain HTTP server on localhost, TLS proxy on the real port
            httpServer = new QTcpServer(this);
            if (httpServer->listen(QHostAddress::LocalHost, 0)) {
                internalHttpPort = httpServer->serverPort();
                qInfo() << "Web: Internal HTTP server on localhost:" << internalHttpPort;
                connect(httpServer, &QTcpServer::newConnection, this, &webServer::onHttpConnection);
            } else {
                qWarning() << "Web: Internal HTTP server failed to listen";
            }

            // Start OpenSSL TLS proxy in its own thread
            tlsProxyWorker = new TlsProxyWorker(httpPort, internalHttpPort, sslCertPath, sslKeyPath);
            tlsProxyThread = new QThread(this);
            tlsProxyThread->setObjectName("TlsProxy");
            tlsProxyWorker->moveToThread(tlsProxyThread);
            connect(tlsProxyThread, &QThread::started, tlsProxyWorker, &TlsProxyWorker::start);
            connect(tlsProxyThread, &QThread::finished, tlsProxyWorker, &QObject::deleteLater);
            connect(tlsProxyWorker, &TlsProxyWorker::error, this, [this](const QString &msg) {
                qWarning() << "Web: TLS proxy error:" << msg;
                webListen_ = ListenFailed;
            });
            webListen_ = ListenOk;
            tlsProxyThread->start();
        } else
#endif
        {
            // HTTPS + WSS on a single port (Linux/Windows: QSslSocket with OpenSSL backend)
            SslTcpServer *sslServer = new SslTcpServer(this);
            sslServer->cert = sslCert;
            sslServer->key = sslKey;
            httpServer = sslServer;

            if (httpServer->listen(QHostAddress::Any, httpPort)) {
                qInfo() << "Web HTTPS server listening on port" << httpPort;
                webListen_ = ListenOk;
                connect(httpServer, &QTcpServer::newConnection, this, &webServer::onHttpConnection);
            } else {
                qWarning() << "Web HTTPS server failed to listen on port" << httpPort;
                webListen_ = ListenFailed;
            }
        }

        // WebSocket server in NonSecureMode (SSL handled by SslTcpServer or TLS proxy)
        wsServer = new QWebSocketServer(QStringLiteral("FlexWeb"), QWebSocketServer::NonSecureMode, this);
        connect(wsServer, &QWebSocketServer::newConnection, this, &webServer::onWsNewConnection);

        // Plain HTTP server on wsPort for microcontrollers/scripts that don't support TLS
        // 127.0.0.1 only unless --rest: plain HTTP, so it must never be
        // reachable through a port forward by default.
        restServer = new QTcpServer(this);
        if (restServer->listen(restLan ? QHostAddress(QHostAddress::Any) : QHostAddress(QHostAddress::LocalHost), wsPort)) {
            qInfo() << "Web plain HTTP REST server listening on port" << wsPort
                    << (restLan ? "on all interfaces (--rest)" : "on 127.0.0.1 only (--rest opens it to the LAN)")
                    << "(use http:// on this port for scripts/microcontrollers)";
            restListen_ = ListenOk;
            connect(restServer, &QTcpServer::newConnection, this, &webServer::onHttpConnection);
        } else {
            qWarning() << "Web plain HTTP REST server failed to listen on port" << wsPort;
            restListen_ = ListenFailed;
        }
    } else {
        qWarning() << "Web: NO ENCRYPTION - no usable certificate, so the page, the sign-in passwords and the audio"
                      " cross the network in clear (http, not https), and browsers will not offer the microphone.";
        // Plain HTTP + WS on separate ports (fallback)
        httpServer = new QTcpServer(this);
        if (httpServer->listen(QHostAddress::Any, httpPort)) {
            qInfo() << "Web HTTP server listening on port" << httpPort;
            webListen_ = ListenOk;
            connect(httpServer, &QTcpServer::newConnection, this, &webServer::onHttpConnection);
        } else {
            qWarning() << "Web HTTP server failed to listen on port" << httpPort;
            webListen_ = ListenFailed;
        }

        wsServer = new QWebSocketServer(QStringLiteral("FlexWeb"), QWebSocketServer::NonSecureMode, this);
        if (wsServer->listen(QHostAddress::Any, wsPort)) {
            qInfo() << "Web WebSocket server listening on port" << wsPort;
            connect(wsServer, &QWebSocketServer::newConnection, this, &webServer::onWsNewConnection);
        } else {
            qWarning() << "Web WebSocket server failed to listen on port" << wsPort;
        }
    }

    if (webListen_ == ListenOk) upgrade_->ready();

    if (webAuth::hasUsers())
        qInfo() << "Web login is on:" << webAuth::users().size() << "user(s)";
    else
        qWarning() << "Web login is off: anyone who can reach port" << httpPort
                   << "can use the radio. Add a user with  wfweb --add-user <name>  (FlexWeb's wfweb.exe) before port forwarding.";

    // Open pages against the user store (another program can change it), and
    // browsers that stopped reading.
    auto *checkTimer = new QTimer(this);
    connect(checkTimer, &QTimer::timeout, this, &webServer::checkClients);
    checkTimer->start(1000);

    startNtp();

    // Periodic status updates (meters, etc.) every 200ms
    statusTimer = new QTimer(this);
    connect(statusTimer, &QTimer::timeout, this, &webServer::sendPeriodicStatus);
    statusTimer->start(200);

    // Server CPU / memory for the page's CPU chip (punch list 17), every 2 s
    // while a browser is connected.
    serverLoadTimer = new QTimer(this);
    connect(serverLoadTimer, &QTimer::timeout, this, [this]() {
        const QJsonObject o = serverLoad.sample();
        if (!wsClients.isEmpty())
            sendJsonToAll(o);
    });
    serverLoadTimer->start(2000);

    // Fingerprint the embedded SPA so an already-open tab can detect a
    // server upgrade.  The SPA's WebSocket auto-reconnects across server
    // restarts, so without this a tab keeps running pre-upgrade JS forever
    // (HTTP no-store only helps on a fresh page load).  The browser
    // compares this id on every getStatus reply and reloads itself when
    // it changes — see the 'status' handler in index.html.
    {
        QStringList paths;
        QDirIterator it(":/web", QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            if (it.fileInfo().isFile()) paths.append(it.filePath());
        }
        paths.sort();
        QCryptographicHash h(QCryptographicHash::Sha1);
        for (const QString &p : paths) {
            QFile f(p);
            if (f.open(QIODevice::ReadOnly)) h.addData(f.readAll());
        }
        spaBuildId = QString::fromLatin1(h.result().toHex().left(12));
        qInfo() << "Web: SPA build id" << spaBuildId;
    }
}

// Icom documents the IC-7600's power-on command (18 01) as accepted only at
// the [REMOTE] jack, and the rig leaves its USB interface unpowered in
// standby.  A wfweb session on the USB port can therefore switch that radio
// off but can never switch it back on — the user has to walk over and press
// POWER (issue #104).  Wired through [REMOTE] instead, power control works
// normally, and nothing on the wire tells the two cable paths apart, so this
// is a warning for the confirm dialog rather than a lost capability.
static bool powerOnNeedsRemoteJack(const rigCapabilities *caps)
{
    return caps != Q_NULLPTR && caps->modelName == QLatin1String("IC-7600");
}

// Punch list 90: the Flex's MIC level as the operator last set it, 75 %
// (unity) if never set - FlexWeb's own gain on the browser mic. The
// commander resets every session to the level given here
// (flexSessionMicLevel -> flexCommander::setSessionModLevel), so neither a
// temporary digital-mode level nor a late reset of the old session can
// replace it; the set below applies it to the session now. Sent when the
// caps arrive and again when the link is up (onFlexLinkState).
void webServer::restoreFlexMicLevel()
{
    if (!rigCaps || rigCaps->manufacturer != manufFlexRadio || !queue) return;
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("flex"));
    const QVariant v = st.value(QStringLiteral("MicGain/") + pagePrefsRadioKey());
    // YSF holds unity (75 %) while it is on: the level scales the modem's
    // audio too, and the operator's voice level (29 %) put the over 9 dB
    // under a DM32's deviation (an SDR recording, 2026-12-02).
    const ushort level = ysfEnabled ? ushort(191) : ushort(qBound(0, v.isValid() ? v.toInt() : 191, 255));
    qInfo().noquote() << QString("Web: Flex MIC level %1 % (%2 \"%3\")")
                             .arg(qRound(level * 100.0 / 255))
                             .arg(ysfEnabled ? "unity while YSF is on, for" : v.isValid() ? "saved for" : "default, nothing saved for")
                             .arg(pagePrefsRadioKey());
    emit flexSessionMicLevel(level);   // what every session reset goes back to
    queue->addUnique(priorityImmediate, queueItem(funcUSBModLevel, QVariant::fromValue<ushort>(level), false, 0));
}

void webServer::onFlexLinkState(bool up)
{
    flexUsbLinkUp_ = up;
    if (!up) usbCables_.clear();
    tunerCableStep();
    if (up) restoreFlexMicLevel();
    if (up) { flatSent_.clear(); flatTries_.clear(); flatLetGo_ = false; flexDataTx_ = -1; }
    if (up) ysfOwedToneSent_ = false;   // a new session: what is owed is sent again
    if (up) {
        // A new session (on-demand reconnect keeps the same flexCommander):
        // where its NR runs and whether it is held, as things are now. A
        // stale "NR runs after the vote" left the Flex's NNR off after a
        // release and reconnect (1.0.239: NNR on, never active).
        updateFlexNnrRemote();
        emit flexNnrRemote(flexNnrRemote_);
        emit freedvRxActive(freedvEnabled || ysfEnabled);
    }
}

void webServer::receiveRigCaps(rigCapabilities *caps)
{
    // Queued: these may be of a commander already deleted (a radio switch
    // while connecting); the current ones have a signal of their own.
    if (caps && caps != queue->getRigCaps()) return;
    rigCaps = caps;
    // The commander's own NR back on, and told so: an on-demand release keeps
    // the same flexCommander, and one left with setNnrRemote(true) after the
    // vote kept the Flex's NNR off for the rest of the session (1.0.239).
    flexNnrRemote_ = false;
    emit flexNnrRemote(false);
    nnrCfgLoaded_ = false;                  // and the settings are the new radio's
    nnrActive_ = nnrStepped_ = nnrOnNr2_ = false;
    if (nnrDsp_) QMetaObject::invokeMethod(nnrDsp_, [w = nnrDsp_]() { w->reset(); }, Qt::QueuedConnection);
    updateFlexNnrRemote();
    loadYsfOwed();
    remoteOwedLoad();
    restoreFlexMicLevel();
    tunerRejected = false;   // new rig, new evidence
    txMetersPolled_ = false; // a new rig's queue holds no TX meter polls
    // Each rig keeps its own local channel list, so swapping radios doesn't
    // hand an IC-718's memories to an IC-706.
    memStore.setRig(rigCaps ? rigCaps->modelName : QString());
    // Notify connected clients that rig capabilities changed
    if (rigCaps) {
        QJsonObject obj;
        obj["type"] = "rigConnected";
        obj["model"] = rigCaps->modelName;
        obj["manufacturer"] = manufacturerName(rigCaps->manufacturer);
        obj["hasTransmit"] = rigCaps->hasTransmit;
        obj["hasSpectrum"] = rigCaps->hasSpectrum;
        obj["spectLenMax"] = rigCaps->spectLenMax;
        obj["spectAmpMax"] = rigCaps->spectAmpMax;
        obj["hasMainSub"] = rigCaps->hasCommand29;
        // Antenna tuner: only rigs whose .rig declares the ATU command have
        // something to tune, so the TUNE tile and the FUNC TUNER button
        // follow that capability instead of appearing on every rig.
        obj["hasTuner"] = rigCaps->commands.contains(funcTunerStatus);
        obj["hasPowerControl"] = rigCaps->commands.contains(funcPowerControl);
        // Speech compressor (punch list 77): FUNC COMP tile, GAIN COMP row.
        obj["micLan"] = micLevelFunc() == funcLANModLevel;
        obj["hasCompressor"] = rigCaps->commands.contains(funcCompressor);
        obj["hasCompLevel"] = rigCaps->commands.contains(funcCompressorLevel);
        {
            QJsonArray tc;
            for (const auto &t : kToneCtls) if (rigCaps->commands.contains(t.func)) tc.append(QString(t.key));
            obj["toneCtls"] = tc;
        }
        obj["powerOnNeedsRemoteJack"] = powerOnNeedsRemoteJack(rigCaps);
        addToneCaps(obj);
        addBandCaps(obj);
        addTxMeterCaps(obj);
        // A new rig may not have the meter the previous selection named.
        if (txMeterFunc != funcNone && !rigCaps->commands.contains(txMeterFunc))
            txMeterFunc = funcNone;
        applyTxMeterPoll();

        QJsonArray modes;
        for (const modeInfo &mi : rigCaps->modes) {
            modes.append(mi.name);
        }
        obj["modes"] = modes;
        obj["audioAvailable"] = audioConfigured;
        if (audioConfigured) {
            obj["audioSampleRate"] = (int)rigSampleRate;
        }
        obj["txAudioAvailable"] = txAudioConfigured;
        obj["rigAudioInputName"] = rigCaptureDeviceName;
        obj["freedvModes"] = freedvModeList();
        if (!rigCaps->scopeCenterSpans.empty()) {
            QJsonArray spans;
            for (const centerSpanData &s : rigCaps->scopeCenterSpans) {
                QJsonObject span;
                span["reg"] = s.reg;
                span["name"] = s.name;
                span["freq"] = (int)s.freq;
                spans.append(span);
            }
            obj["spans"] = spans;
        }
        if (!rigCaps->scopeModes.empty()) {
            // The rig's scope modes (Center / Fixed / Scroll-C / Scroll-F) as the
            // rig file lists them; the browser picks which keys to show.
            QJsonArray scopeModes;
            for (const genericType &m : rigCaps->scopeModes) {
                if (m.num > 3) continue;
                QJsonObject sm;
                sm["num"] = (int)m.num;
                sm["name"] = m.name;
                scopeModes.append(sm);
            }
            obj["scopeModes"] = scopeModes;
        }
        // The browser may set the Fixed-mode window (setScopeEdges) only when the
        // rig file carries the 0x27 0x1E range table and both edge commands.
        obj["scopeFixedEdges"] = !rigCaps->scopeEdgeRanges.empty() &&
            rigCaps->commands.contains(funcScopeFixedEdgeFreq) && rigCaps->commands.contains(funcScopeEdge);
        if (!rigCaps->preamps.empty()) {
            QJsonArray preamps;
            for (const genericType &p : rigCaps->preamps) {
                QJsonObject po;
                po["num"] = p.num;
                po["name"] = p.name;
                // Band-limited entries (IC-705: PREAMP 2 is HF/50 MHz only).
                // Absent = valid across the rig's whole coverage.
                if (p.minFreq) po["minFreq"] = double(p.minFreq);
                if (p.maxFreq) po["maxFreq"] = double(p.maxFreq);
                preamps.append(po);
            }
            obj["preamps"] = preamps;
        }
        if (!rigCaps->attenuators.empty()) {
            QJsonArray attenuators;
            for (const genericType &a : rigCaps->attenuators) {
                QJsonObject ao;
                ao["num"] = a.num;
                ao["name"] = a.name;
                // Band-limited entries (IC-705: the attenuator is HF/50 MHz only).
                // Absent = valid across the rig's whole coverage.
                if (a.minFreq) ao["minFreq"] = double(a.minFreq);
                if (a.maxFreq) ao["maxFreq"] = double(a.maxFreq);
                attenuators.append(ao);
            }
            obj["attenuators"] = attenuators;
        }
        if (!rigCaps->antennas.empty()) {
            QJsonArray antennas;
            for (const genericType &a : rigCaps->antennas) {
                QJsonObject ao;
                ao["num"] = a.num;
                ao["name"] = a.name;
                antennas.append(ao);
            }
            obj["antennas"] = antennas;
            obj["hasRxAnt"] = rigCaps->commands.contains(funcRXAntenna);
        }
        if (!rigCaps->filters.empty()) {
            QJsonArray filters;
            for (const filterType &f : rigCaps->filters) {
                QJsonObject fo;
                fo["num"] = f.num;
                fo["name"] = f.name;
                filters.append(fo);
            }
            obj["filters"] = filters;
        }
        // Memory-group capabilities. memGroups is the highest group number
        // (IC-9700: 3, one per band); memStart is the lowest (1 on the 9700,
        // 0 on rigs whose groups are zero-based). Rigs with no groups report
        // memGroups < memStart and the browser keeps group 0.
        obj["memGroups"] = rigCaps->memGroups;
        obj["memStart"] = rigCaps->memStart;
        // Rig has a memory-mode toggle (V/M): the browser offers MEM in the
        // VFO cycle only when the rig can actually enter/leave memory mode.
        obj["hasMemoryMode"] = rigCaps->commands.contains(funcMemoryMode)
                            && memoryContentsSupported();
        // These channels are wfweb's, not the radio's (issue #114). The panel
        // says so, and hides anything that would act on the rig's own list.
        obj["memoriesLocal"] = !memoryContentsSupported();
        sendJsonToAll(obj);

        // Issue #76: rigs with an antenna selector but no periodic Antenna
        // poll (IC-746/9100/756-family, Kenwood) need one initial read so the
        // FUNC page shows the real selection. Harmless elsewhere: periodic-poll
        // rigs (IC-7610/785x) refresh it anyway and set-only rigs drop the get.
        if (!rigCaps->antennas.empty() && rigCaps->commands.contains(funcAntenna)) {
            queue->add(priorityImmediate, funcAntenna, false, 0);
        }

        // Issue #31: poll both VFOs on initial connect so the Sub VFO display
        // is populated without requiring user interaction. requestVfoUpdate()
        // schedules a 200ms-delayed read of freq/mode for VFO A and (on cmd29
        // rigs) VFO B; on non-cmd29 rigs the periodic status poll backfills
        // the inactive VFO once selected/unselected freqs are cached.
        requestVfoUpdate();
    }
}

// --- HTTP Static File Serving ---

// Limits before and after sign-in (audit 2.6). A page load takes six
// connections per browser; uploads are the logbook import.
static const int kHttpMaxOpen = 256;                    // requests under way, all together
static const int kHttpMaxPerPeer = 64;                  // from one address (not a local proxy's)
static const int kHttpMaxHeader = 32 * 1024;
static const qint64 kHttpMaxBody = 64 * 1024;           // sign-in forms, REST commands
static const qint64 kHttpMaxUpload = 64 * 1024 * 1024;  // someone who may change things
static const int kHttpRequestMs = 20000;                // connect to a complete request
static const int kHttpTotalMs = 600000;                 // an upload, or a slow reader
static const qint64 kWsMaxScopeBacklog = 256 * 1024;    // bytes waiting for one browser
static const qint64 kWsMaxAudioBacklog = 512 * 1024;
static const qint64 kWsMaxBacklog = 32 * 1024 * 1024;

static QByteArray headerValue(const QByteArray &headers, const QByteArray &lowerName)
{
    for (const QByteArray &line : headers.split('\n')) {
        const int c = line.indexOf(':');
        if (c > 0 && line.left(c).trimmed().toLower() == lowerName) return line.mid(c + 1).trimmed();
    }
    return QByteArray();
}

// "Host:" value or an origin's authority without its port.
static QByteArray hostOnly(QByteArray h)
{
    h = h.split(',').first().trimmed().toLower();
    if (h.startsWith('[')) return h.left(h.indexOf(']') + 1);
    const int colon = h.indexOf(':');
    return colon < 0 ? h : h.left(colon);
}

// A browser says which site a request comes from; only this server's own
// pages may use the API and the WebSocket. No Origin and no Sec-Fetch-Site =
// not a browser page (a script, a microcontroller). The port is not
// compared: the page and the plain WebSocket are on two ports of one host.
// A proxy or tunnel that changes Host sends X-Forwarded-Host (a page of
// another site cannot set it), and browsers say "same-origin" themselves;
// [Web] AllowedOrigins (comma separated, "https://host[:port]") for the rest.
bool webServer::originAllowed(const QByteArray &headers, bool localRest, QByteArray *cors)
{
    const QByteArray origin = headerValue(headers, "origin").toLower();
    const QByteArray site = headerValue(headers, "sec-fetch-site").toLower();
    if (origin.isEmpty()) return site.isEmpty() || site == "same-origin" || site == "none";
    const QByteArray host = hostOnly(headerValue(headers, "host"));
    const int sep = origin.indexOf("://");
    const QByteArray from = sep < 0 ? QByteArray() : hostOnly(origin.mid(sep + 3));
    // The REST port nobody but this computer reaches: a name that is not
    // this computer's was pointed at it from outside.
    const bool strange = localRest && host != "localhost" && !host.startsWith("127.") && host != "[::1]";
    if (!strange && !from.isEmpty()
            && (site == "same-origin" || from == host || from == hostOnly(headerValue(headers, "x-forwarded-host"))))
        return true;
    const QStringList allowed = openSettings()->value("Web/AllowedOrigins").toStringList();
    for (const QString &a : allowed)
        for (const QString &one : a.split(',')) {
            if (one.trimmed().toLower().toUtf8() != origin) continue;
            if (cors) *cors = origin;
            return true;
        }
    if (!originLogged_.contains(origin) && originLogged_.size() < 50) {
        originLogged_.insert(origin);
        qWarning().noquote() << "Web: refused a request from another web site's page:" << QString::fromLatin1(origin.left(120))
                             << "(allow it with AllowedOrigins under [Web] in the settings file)";
    }
    return false;
}

static QByteArray corsHeaders(QTcpSocket *socket)
{
    const QByteArray o = socket->property("corsOrigin").toByteArray();
    if (o.isEmpty()) return QByteArray();
    return "Access-Control-Allow-Origin: " + o + "\r\nVary: Origin\r\n"
           "Access-Control-Allow-Methods: GET, PUT, POST, DELETE, OPTIONS\r\n"
           "Access-Control-Allow-Headers: Content-Type, Authorization\r\n";
}

void webServer::onHttpConnection()
{
    QTcpServer *srv = qobject_cast<QTcpServer *>(sender());
    if (!srv) return;
    QTcpSocket *socket = srv->nextPendingConnection();
    if (!socket) return;
    int same = 0;
    if (!socket->peerAddress().isLoopback())
        for (QTcpSocket *s : httpOpen_) if (s->peerAddress() == socket->peerAddress()) ++same;
    if (httpOpen_.size() >= kHttpMaxOpen || same >= kHttpMaxPerPeer) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - httpFullLoggedMs_ > 60000) {
            httpFullLoggedMs_ = now;
            qWarning().noquote() << "Web: too many connections open - refusing more, the last from" << socket->peerAddress().toString();
        }
        socket->abort();
        socket->deleteLater();
        return;
    }
    httpOpen_.insert(socket);
    connect(socket, &QObject::destroyed, this, [this, socket]() { httpOpen_.remove(socket); });
    httpWait(socket);
    // Tag connections arriving on the plain-HTTP REST port so onHttpReadyRead
    // can serve them the signpost page instead of the SPA (#69).
    if (srv == restServer)
        socket->setProperty("isRestPort", true);
    connect(socket, &QTcpSocket::readyRead, this, &webServer::onHttpReadyRead);
    connect(socket, &QTcpSocket::disconnected, this, &webServer::onHttpDisconnected);
}

// A new wait for a request: one that never completes, and a reader that never
// finishes. An upgraded socket (httpOpen_ no longer has it) is left alone.
void webServer::httpWait(QTcpSocket *socket)
{
    const int turn = socket->property("turn").toInt() + 1;      // an older wait's timers do nothing
    socket->setProperty("turn", turn);
    socket->setProperty("answered", false);
    socket->setProperty("need", 0);
    socket->setProperty("upload", false);
    QTimer::singleShot(kHttpRequestMs, socket, [this, socket, turn]() {
        if (!httpOpen_.contains(socket) || socket->property("turn").toInt() != turn
                || socket->property("answered").toBool() || socket->property("upload").toBool()) return;
        if (turn > 1) {                          // idle, or the last answer still going out: then after it
            socket->setProperty("answered", true);
            socket->disconnectFromHost();
            return;
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - httpSilentLoggedMs_ > 10000) {
            httpSilentLoggedMs_ = now;
            QSslSocket *ssl = qobject_cast<QSslSocket *>(socket);
            qInfo().noquote() << "Web: a connection from" << socket->peerAddress().toString() << "brought no request in"
                              << kHttpRequestMs / 1000 << "s" << (ssl && !ssl->isEncrypted() ? "(its TLS handshake never finished)" : "")
                              << "- closed";
        }
        socket->abort();
    });
    QTimer::singleShot(kHttpTotalMs, socket, [this, socket, turn]() {
        if (httpOpen_.contains(socket) && socket->property("turn").toInt() == turn) socket->abort();
    });
}

// The page's files: the connection stays for the next one (keepAlive). A page
// load made 60-80 connections, and one lost on the way (a VPN path does that)
// left the page on LOADING for 20 s, without the file.
void webServer::httpAnswered(QTcpSocket *socket)
{
    socket->flush();
    if (socket->property("keepAlive").toBool()) httpWait(socket);
    else socket->disconnectFromHost();
}

void webServer::onHttpReadyRead()
{
    QTcpSocket *socket = qobject_cast<QTcpSocket *>(sender());
    if (!socket) return;

    if (socket->property("answered").toBool()) { socket->readAll(); return; }   // being answered

    // WebSocket upgrade applies to SSL sockets or connections through the TLS proxy
    bool isSslConnection = qobject_cast<QSslSocket *>(socket);
#ifdef Q_OS_MACOS
    if (!isSslConnection && useOpenSslProxy)
        isSslConnection = (socket->localPort() == internalHttpPort);
#endif
    if (isSslConnection) {
        QByteArray peek = socket->peek(4096);
        if (peek.contains("Upgrade: websocket") || peek.contains("Upgrade: WebSocket")) {
            if (webAuth::hasUsers() && requestUser(socket, peek).isEmpty()) {
                socket->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                socket->flush();
                socket->disconnectFromHost();
                return;
            }
            disconnect(socket, &QTcpSocket::readyRead, this, &webServer::onHttpReadyRead);
            disconnect(socket, &QTcpSocket::disconnected, this, &webServer::onHttpDisconnected);
            httpOpen_.remove(socket);
            if (wsRaw_.size() > 100) wsRaw_.clear();     // handshakes that never finished
            wsRaw_.insert(wsPeerKey(socket->peerAddress(), socket->peerPort()), socket);
            wsServer->handleConnection(socket);
            return;
        }
    }

    // Accumulate — body may arrive in a later TCP segment than the headers
    socketBuffers[socket] += socket->readAll();
    const QByteArray &request = socketBuffers[socket];
    // Headers seen and accepted, the body still coming.
    const qint64 need = socket->property("need").toLongLong();
    if (request.size() < need) return;
    auto refuse = [this, socket](int code, const char *why) {
        socketBuffers.remove(socket);
        socket->setProperty("answered", true);
        sendRestResponse(socket, code, QJsonObject{{"error", QString::fromLatin1(why)}});
    };

    // Wait until we have the complete headers
    int sepIdx = request.indexOf("\r\n\r\n");
    if (sepIdx > kHttpMaxHeader || (sepIdx < 0 && request.size() > kHttpMaxHeader)) {
        refuse(431, "headers too large");
        return;
    }
    if (sepIdx < 0) return;

    if (!need) {
        // Never a credential in the log (a debug log gets pasted around), and
        // not the launcher's readiness poll every 2 s (most of a day's log).
        QByteArray head = request.left(sepIdx);
        if (!head.startsWith("GET /api/v1/radio/info ")) {
            QList<QByteArray> lines = head.split('\n');
            for (QByteArray &l : lines) {
                const QByteArray low = l.trimmed().toLower();
                if (low.startsWith("cookie:") || low.startsWith("authorization:")
                    || low.startsWith("proxy-authorization:"))
                    l = l.left(l.indexOf(':') + 1) + " <removed>";
            }
            qDebug() << "REST headers:" << lines.join('\n');
        }
    }

    QByteArray headerSection = request.left(sepIdx);
    QByteArray lowerHeaders = headerSection.toLower();

    // If there's a Content-Length, wait until the full body has arrived
    const QByteArray cl = headerValue(headerSection, "content-length");
    bool clOk = true;
    const qint64 contentLength = cl.isEmpty() ? 0 : cl.toLongLong(&clOk);
    if (!clOk || contentLength < 0) { refuse(400, "bad Content-Length"); return; }
    if (!need) {
        if (contentLength > kHttpMaxUpload) { refuse(413, "too large"); return; }
        if (contentLength > kHttpMaxBody) {
            // More than a form or a command: only from someone who may send it.
            QString who;
            const bool rest = socket->property("isRestPort").toBool();
            bool ok = rest ? restAuthorized(socket, headerSection, &who) : true;
            if (!rest && webAuth::hasUsers()) who = requestUser(socket, headerSection);
            if (!rest && webAuth::hasUsers() && who.isEmpty()) ok = false;
            if (!ok || (!who.isEmpty() && !mayOperate(who))) { refuse(ok ? 403 : 401, ok ? "view only" : "login required"); return; }
            socket->setProperty("upload", true);
        }
        socket->setProperty("need", sepIdx + 4 + contentLength);
        if (request.size() < sepIdx + 4 + contentLength) return;   // wait for next readyRead
    }

    // Full request received — extract body then release the buffer
    const QByteArray body = request.mid(sepIdx + 4, int(contentLength));
    const bool more = request.size() > sepIdx + 4 + contentLength;   // sent ahead: not kept, asked again
    socketBuffers.remove(socket);
    socket->setProperty("answered", true);

    // Parse first line: METHOD /path HTTP/1.1
    int firstLineEnd = headerSection.indexOf("\r\n");
    QByteArray firstLine = (firstLineEnd >= 0) ? headerSection.left(firstLineEnd) : headerSection;
    QList<QByteArray> parts = firstLine.split(' ');
    if (parts.size() < 2) return;

    QString method = QString::fromUtf8(parts[0]);
    QString path = QString::fromUtf8(parts[1]);

    // Split off the query string; the logbook list endpoint takes parameters
    QUrlQuery query;
    int qIdx = path.indexOf('?');
    if (qIdx >= 0) {
        query.setQuery(path.mid(qIdx + 1));
        path = path.left(qIdx);
    }

    // Another web site's page may not use the API or post the sign-in forms.
    if (path.startsWith("/api/") || method != "GET") {
        QByteArray cors;
        if (!originAllowed(headerSection, socket->property("isRestPort").toBool() && !restLan, &cors)) {
            sendRestResponse(socket, 403, QJsonObject{{"error", "not from this server's page"}});
            return;
        }
        socket->setProperty("corsOrigin", cors);
    }

    // OPTIONS preflight for CORS
    if (method == "OPTIONS") {
        sendRestResponse(socket, 200, QJsonObject());
        return;
    }

    // Web login (webAuth): on as soon as one user exists. The page, its
    // files and the /api/ on the web port need a session cookie; the REST
    // port, when opened to the LAN with --rest, takes HTTP Basic auth.
    const bool onRestPort = socket->property("isRestPort").toBool();
    if (!onRestPort) {
        const bool loginOn = webAuth::hasUsers();
        // A request without a session: where it came from and what it asked
        // for, at INFO (scanners loaded /login three times in an afternoon
        // and the debug header lines carry no address).
        auto logUnsigned = [&](const char *what) {
            QString addr = socket->peerAddress().toString();
            if (addr.startsWith(QLatin1String("::ffff:"))) addr = addr.mid(7);
            QString ua;
            const int u = lowerHeaders.indexOf("\nuser-agent:");
            if (u >= 0) {
                const int e = headerSection.indexOf('\r', u + 1);
                ua = QString::fromLatin1(headerSection.mid(u + 12, e < 0 ? -1 : e - u - 12)).trimmed().left(120);
                for (QChar &ch : ua) if (ch.unicode() < 32 || ch.unicode() > 126) ch = QLatin1Char('?');
            }
            QString shownPath = path.left(80), shownMethod = method.left(10);
            for (QChar &ch : shownPath) if (ch.unicode() < 32 || ch.unicode() > 126) ch = QLatin1Char('?');
            for (QChar &ch : shownMethod) if (ch.unicode() < 32 || ch.unicode() > 126) ch = QLatin1Char('?');
            qInfo().noquote() << QStringLiteral("Web: %1 %2 from %3 (not signed in, %4)%5")
                                     .arg(shownMethod, shownPath, addr, QLatin1String(what),
                                          ua.isEmpty() ? QString() : QStringLiteral(" - \"%1\"").arg(ua));
        };
        if (path == "/login") {
            if (loginOn && method != "POST") logUnsigned("sign-in page");
            if (!loginOn) sendRedirect(socket, "/");
            else if (method == "POST") handleLogin(socket, body);
            else serveLoginPage(socket, 200, QString(), query.queryItemValue(QStringLiteral("next")));
            return;
        }
        if (path == "/request") {
            // Request access (punch list 41): only when the admin allows it.
            if (!loginOn || !allowRequests_) sendRedirect(socket, "/login");
            else if (method == "POST") handleAccessRequest(socket, body);
            else serveRequestPage(socket, 200, QString());
            return;
        }
        if (path == "/logout") {
            webAuth::endSession(webAuth::cookieToken(headerSection));
            sendRedirect(socket, loginOn ? "/login" : "/", webAuth::clearCookieHeader());
            return;
        }
        const QString reqUser = loginOn ? requestUser(socket, headerSection) : QString();
        socket->setProperty("restUser", reqUser);
        if (path.startsWith("/api/") && !reqUser.isEmpty() && !userMayUseRadio(reqUser, webAuth::role(reqUser), radioIndex_)) {
            sendRestResponse(socket, 403, QJsonObject{{"error", "not one of your radios"}});
            return;
        }
        if (method != "GET" && !reqUser.isEmpty() && !mayOperate(reqUser)) {
            // View only: the page and its files, never a change through /api/.
            QJsonObject err;
            err["error"] = "view only";
            sendRestResponse(socket, 403, err);
            return;
        }
        if (loginOn && reqUser.isEmpty()) {
            logUnsigned("refused");
            if (path.startsWith("/api/")) {
                QJsonObject err;
                err["error"] = "login required";
                sendRestResponse(socket, 401, err);
            } else if (method == "GET" && (path == "/amp.html" || !stationPage(path.mid(1)).isEmpty())) {
                const QString page = path == "/amp.html" ? QStringLiteral("amp") : stationPage(path.mid(1));
                sendRedirect(socket, "/login?next=" + page.toLatin1());   // punch list 89: back to the amp / tuner page
            } else if (method == "GET" && (path == "/" || path.endsWith(".html"))) {
                sendRedirect(socket, "/login");
            } else {
                sendHttpResponse(socket, 401, "Unauthorized", "text/plain", "Login required");
            }
            return;
        }
    } else if (QString who; restAuthorized(socket, headerSection, &who)) {
        socket->setProperty("restUser", who);
        if (!who.isEmpty() && !userMayUseRadio(who, webAuth::role(who), radioIndex_)) {
            sendRestResponse(socket, 403, QJsonObject{{"error", "not one of your radios"}});
            return;
        }
        if (method != "GET" && !who.isEmpty() && !mayOperate(who)) {   // the page's rules here too
            sendRestResponse(socket, 403, QJsonObject{{"error", "view only"}});
            return;
        }
    } else {
        QByteArray r = "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"FlexWeb\"\r\n"
                       "Content-Type: application/json\r\nContent-Length: 26\r\nConnection: close\r\n\r\n"
                       "{\"error\":\"login required\"}";
        socket->write(r);
        socket->flush();
        socket->disconnectFromHost();
        return;
    }

    if (path == "/api/server" && method == "POST" && !onRestPort) {
        handleServerAction(socket, requestUser(socket, headerSection), body);
        return;
    }

    // REST API routing
    if (path.startsWith("/api/v1/")) {
        handleRestRequest(socket, method, path, query, body);
        return;
    }

    if (method != "GET") {
        sendHttpResponse(socket, 405, "Method Not Allowed", "text/plain", "Method Not Allowed");
        return;
    }

    // On the plain-HTTP REST port, a non-API GET is almost always a browser
    // that reached for the wrong port: serving the SPA here leaves it stuck
    // retrying a WebSocket that only lives on the HTTPS port.  Hand back a
    // signpost to the real web UI instead (#69).
    if (socket->property("isRestPort").toBool()) {
        serveRestInfoPage(socket, headerSection);
        return;
    }

    // Default to index.html
    if (path == "/") {
        path = "/index.html";
    }
    // Punch list 89: the amplifier page; the same file has the tuner and the
    // amp + tuner tabs and picks its tab from the address.
    if (!stationPage(path.mid(1)).isEmpty()) path = "/amp.html";

    socket->setProperty("ifNoneMatch", headerValue(headerSection, "if-none-match"));
    socket->setProperty("deflate", headerValue(headerSection, "accept-encoding").toLower().contains("deflate"));
    socket->setProperty("keepAlive", !more && firstLine.trimmed().endsWith("HTTP/1.1")
                                         && !headerValue(headerSection, "connection").toLower().contains("close"));
    serveStaticFile(socket, path);
}

void webServer::onHttpDisconnected()
{
    QTcpSocket *socket = qobject_cast<QTcpSocket *>(sender());
    if (socket) {
        socketBuffers.remove(socket);
        httpOpen_.remove(socket);
        socket->deleteLater();
    }
}

void webServer::serveStaticFile(QTcpSocket *socket, const QString &path)
{
    // Serve from Qt resource system. The files change only with the binary, so
    // a file's hash is its ETag: a reload (every radio switch is one) asks
    // whether its copy is still good and gets a 304 instead of 1-2 MB, and
    // what does travel goes compressed. Over a 2-4 Mbit/s link a switch took
    // 15-25 s on LOADING without these.
    QString resourcePath = ":/web" + path;
    const auto known = staticFiles_.constFind(path);
    if (known != staticFiles_.constEnd()
            && socket->property("ifNoneMatch").toByteArray().contains(known->etag)) {
        socket->write("HTTP/1.1 304 Not Modified\r\nETag: " + known->etag
                      + "\r\nCache-Control: private, no-cache\r\nVary: Accept-Encoding\r\nConnection: "
                      + (socket->property("keepAlive").toBool() ? "keep-alive" : "close") + "\r\n\r\n");
        httpAnswered(socket);
        return;
    }
    QFile file(resourcePath);

    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        sendHttpResponse(socket, 404, "Not Found", "text/plain", "Not Found");
        return;
    }

    QByteArray body = file.readAll();
    file.close();

    // Determine content type
    QByteArray contentType = "application/octet-stream";
    if (path.endsWith(".html")) contentType = "text/html; charset=utf-8";
    else if (path.endsWith(".js")) contentType = "application/javascript; charset=utf-8";
    else if (path.endsWith(".mjs")) contentType = "application/javascript; charset=utf-8";
    else if (path.endsWith(".map")) contentType = "application/json; charset=utf-8";
    else if (path.endsWith(".css")) contentType = "text/css; charset=utf-8";
    else if (path.endsWith(".png")) contentType = "image/png";
    else if (path.endsWith(".jpg")) contentType = "image/jpeg";
    else if (path.endsWith(".svg")) contentType = "image/svg+xml";
    else if (path.endsWith(".ico")) contentType = "image/x-icon";
    else if (path.endsWith(".wasm")) contentType = "application/wasm"; // required for WebAssembly streaming compile
    else if (path.endsWith(".onnx")) contentType = "application/octet-stream";

    staticFile &sf = staticFiles_[path];
    if (sf.etag.isEmpty()) {
        sf.etag = '"' + QCryptographicHash::hash(body, QCryptographicHash::Sha1).toHex().left(20) + '"';
        // "deflate" is the zlib format: qCompress without its length prefix.
        if (contentType.contains("charset") || contentType.startsWith("image/svg"))
            sf.deflated = qCompress(body, 6).mid(4);
    }
    if (socket->property("ifNoneMatch").toByteArray().contains(sf.etag)) {   // the first request since the start
        serveStaticFile(socket, path);
        return;
    }
    QByteArray extra = "ETag: " + sf.etag + "\r\nCache-Control: private, no-cache\r\nVary: Accept-Encoding\r\n";
    const bool compact = !sf.deflated.isEmpty() && socket->property("deflate").toBool();
    if (compact) extra += "Content-Encoding: deflate\r\n";
    sendHttpResponse(socket, 200, "OK", contentType, compact ? sf.deflated : body, extra);
}

void webServer::serveRestInfoPage(QTcpSocket *socket, const QByteArray &headerSection)
{
    // Pull the hostname out of the Host: header so we can offer a best-effort
    // link to the web UI on the HTTPS port.  Strip any port the client sent
    // (this is the REST port) and handle bracketed IPv6 literals.
    QString host;
    const QList<QByteArray> lines = headerSection.split('\n');
    for (const QByteArray &line : lines) {
        if (line.toLower().startsWith("host:")) {
            host = QString::fromUtf8(line.mid(5)).trimmed();
            break;
        }
    }
    if (host.startsWith('[')) {
        // IPv6 literal: keep "[...]" intact, drop a trailing :port
        int close = host.indexOf(']');
        if (close >= 0) host = host.left(close + 1);
    } else {
        int colon = host.indexOf(':');
        if (colon >= 0) host = host.left(colon);
    }
    if (host.isEmpty()) host = "<host>";

    QString hostEsc = host.toHtmlEscaped();
    QString webUrl = QString("https://%1:%2/").arg(hostEsc).arg(webHttpsPort);

    QString html = QStringLiteral(
        "<!DOCTYPE html>\n"
        "<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
        "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
        "<title>FlexWeb REST API</title>\n"
        "<style>\n"
        "  body { font-family: system-ui, sans-serif; max-width: 40em; margin: 3em auto;\n"
        "         padding: 0 1em; line-height: 1.5; color: #222; background: #fafafa; }\n"
        "  h1 { font-size: 1.4em; } code { background: #eee; padding: 0 .3em; border-radius: 3px; }\n"
        "  a.btn { display: inline-block; margin: 1em 0; padding: .6em 1.1em; background: #2563eb;\n"
        "          color: #fff; text-decoration: none; border-radius: 5px; }\n"
        "  .note { color: #555; font-size: .9em; }\n"
        "</style></head><body>\n"
        "<h1>This is the FlexWeb REST API endpoint</h1>\n"
        "<p>You've reached the plain-HTTP REST/API port. The web user interface is served over\n"
        "HTTPS on a different port.</p>\n"
        "<p><a class=\"btn\" href=\"%1\">Open the web UI &rarr;</a></p>\n"
        "<p class=\"note\">If that link doesn't work, the inferred port may be wrong &mdash; for\n"
        "example if you remapped ports with Docker. The web UI is the HTTPS port you mapped to the\n"
        "container's web port (default <code>8080</code>), not this REST port.</p>\n"
        "<p class=\"note\">Programmatic clients should call <code>/api/v1/&hellip;</code> on this port.\n"
        "See <a href=\"https://github.com/ve3nsv/FlexWeb/blob/master/REST_API.md\">REST_API.md</a>\n"
        "for the full API.</p>\n"
        "</body></html>\n").arg(webUrl);

    sendHttpResponse(socket, 200, "OK", "text/html; charset=utf-8", html.toUtf8());
}

void webServer::sendHttpResponse(QTcpSocket *socket, int statusCode, const QString &statusText,
                                  const QByteArray &contentType, const QByteArray &body,
                                  const QByteArray &cacheHeaders)
{
    QByteArray response;
    response.append(QString("HTTP/1.1 %1 %2\r\n").arg(statusCode).arg(statusText).toUtf8());
    response.append("Content-Type: " + contentType + "\r\n");
    if (contentType.startsWith("application/x-adif"))
        response.append("Content-Disposition: attachment; filename=logbook.adi\r\n");
    response.append(QString("Content-Length: %1\r\n").arg(body.size()).toUtf8());
    response.append(socket->property("keepAlive").toBool() ? "Connection: keep-alive\r\n" : "Connection: close\r\n");
    response.append(corsHeaders(socket));
    // Not kept by the browser unless the caller says how it is checked: the
    // page's files (serveStaticFile) are asked about on every load, so a new
    // build never leaves old JS/CSS in a reloaded page.
    if (!cacheHeaders.isEmpty()) {
        response.append(cacheHeaders);
    } else {
        response.append("Cache-Control: no-store, no-cache, must-revalidate\r\n");
        response.append("Pragma: no-cache\r\n");
    }
    response.append("\r\n");
    response.append(body);

    socket->write(response);
    httpAnswered(socket);
}

void webServer::sendRestResponse(QTcpSocket *socket, int statusCode, const QJsonObject &json)
{
    QByteArray body;
    if (!json.isEmpty())
        body = QJsonDocument(json).toJson(QJsonDocument::Compact);

    QString statusText;
    switch (statusCode) {
    case 200: statusText = "OK"; break;
    case 202: statusText = "Accepted"; break;
    case 400: statusText = "Bad Request"; break;
    case 401: statusText = "Unauthorized"; break;
    case 403: statusText = "Forbidden"; break;
    case 409: statusText = "Conflict"; break;
    case 413: statusText = "Payload Too Large"; break;
    case 431: statusText = "Request Header Fields Too Large"; break;
    case 404: statusText = "Not Found"; break;
    case 405: statusText = "Method Not Allowed"; break;
    case 503: statusText = "Service Unavailable"; break;
    default:  statusText = "OK"; break;
    }

    QByteArray response;
    response.append(QString("HTTP/1.1 %1 %2\r\n").arg(statusCode).arg(statusText).toUtf8());
    response.append("Content-Type: application/json\r\n");
    response.append(QString("Content-Length: %1\r\n").arg(body.size()).toUtf8());
    response.append("Connection: close\r\n");
    response.append(corsHeaders(socket));
    response.append("\r\n");
    response.append(body);

    socket->write(response);
    socket->flush();
    socket->disconnectFromHost();
}

void webServer::handleRestRequest(QTcpSocket *socket, const QString &method,
                                   const QString &path, const QUrlQuery &query,
                                   const QByteArray &body)
{
    // Normalize path: strip trailing slash
    QString p = path;
    if (p.length() > 1 && p.endsWith('/')) p.chop(1);

    // Helper: parse JSON body; returns empty object on empty/invalid input
    auto parseBody = [&]() -> QJsonObject {
        if (body.isEmpty()) return QJsonObject();
        QJsonParseError err;
        QJsonDocument doc = QJsonDocument::fromJson(body, &err);
        if (err.error != QJsonParseError::NoError || !doc.isObject()) return QJsonObject();
        return doc.object();
    };

    // --- Station identity: one callsign + grid for the whole server ---
    if (p == "/api/v1/station") {
        if (method == "GET") {
            sendRestResponse(socket, 200, QJsonObject{{"callsign", reporterCallsign}, {"grid", reporterGrid}});
        } else if (method == "PUT" || method == "POST") {
            const QJsonObject in = parseBody();
            applyStationCallsign(in.value("callsign").toString(), in.value("grid").toString(), true);
            sendRestResponse(socket, 200, QJsonObject{{"callsign", reporterCallsign}, {"grid", reporterGrid}});
        } else {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
        }
        return;
    }

    // --- CW keyer macros: one set for every browser ---
    if (p == "/api/v1/cw/macros") {
        if (method == "GET") {
            sendRestResponse(socket, 200, QJsonObject{{"macros", cwMacrosJson()}});
        } else if (method == "PUT" || method == "POST") {
            const QJsonObject in = parseBody();
            applyCwMacros(in.contains("macros") ? in.value("macros").toObject() : in, "REST");
            sendRestResponse(socket, 200, QJsonObject{{"macros", cwMacrosJson()}});
        } else {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
        }
        return;
    }

    // --- Station logbook (see logbook.h) ---
    // The log is never returned whole: GET pages newest-first with a cursor
    // so a lifetime log stays cheap for the browser and the Pi alike.
    if (p == "/api/v1/logbook/adif") {
        if (method == "GET") {
            // ?new=1: only records without an export stamp, as plain ADIF
            // without wfweb's own fields (a file for other services).  A
            // client that wants to confirm the export uses /export instead,
            // which also returns the ids.
            if (query.queryItemValue("new") == "1") {
                sendHttpResponse(socket, 200, "OK", "application/x-adif; charset=utf-8", logbook_.toAdif(true, false));
                return;
            }
            QFile file(logbook_.path());
            if (!file.open(QIODevice::ReadOnly)) {
                sendHttpResponse(socket, 500, "Internal Server Error", "text/plain",
                                 file.errorString().toUtf8());
                return;
            }
            sendHttpResponse(socket, 200, "OK", "application/x-adif; charset=utf-8", file.readAll());
        } else if (method == "POST") {
            // Import: merge every record of the posted ADIF document.  An
            // imported file normally comes from a log that already handled
            // its own uploads, so its records count as exported unless the
            // caller says ?new=1.
            QList<QsoRecord> incoming = Logbook::parseAdif(body);
            if (query.queryItemValue("new") != "1") {
                const QString stamp = Logbook::exportStamp();
                for (QsoRecord &r : incoming)
                    if (r.exported.isEmpty()) r.exported = stamp;
            }
            const int added = logbook_.merge(incoming);
            if (added < 0) {
                qWarning() << "Logbook: import failed, the logbook is not writable";
                sendRestResponse(socket, 500, QJsonObject{{"error", "Logbook is not writable"}});
                return;
            }
            qInfo() << "Logbook: imported" << added << "of" << incoming.size() << "QSOs over REST";
            if (added) logbookReset();
            sendRestResponse(socket, 202, QJsonObject{{"added", added}, {"skipped", incoming.size() - added},
                                                     {"total", logbook_.count()}, {"unexported", logbook_.unexportedCount()}});
        } else {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
        }
        return;
    }
    if (p == "/api/v1/logbook/worked") {
        if (method != "GET") { sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}}); return; }
        sendRestResponse(socket, 200, QJsonObject{{"calls", logbook_.workedCalls()}, {"total", logbook_.count()}});
        return;
    }
    if (p == "/api/v1/logbook/export") {
        // The "download new QSOs" document plus the ids it contains, taken
        // together so the client can confirm exactly what it saved.
        if (method != "GET") {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
            return;
        }
        const QStringList ids = logbook_.unexportedIds();
        sendRestResponse(socket, 200, QJsonObject{{"count", ids.size()},
                                                 {"ids", QJsonArray::fromStringList(ids)},
                                                 {"adif", QString::fromUtf8(logbook_.toAdif(true, false))}});
        return;
    }
    if (p == "/api/v1/logbook/exported") {
        // The client that saved a "new" download reports the ids it got.
        if (method != "POST") {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
            return;
        }
        QStringList ids;
        const QJsonArray arr = parseBody().value("ids").toArray();
        for (const QJsonValue &v : arr) ids.append(v.toString());
        const int marked = logbook_.markExported(ids);
        if (marked) {
            qInfo() << "Logbook:" << marked << "QSOs marked as exported";
            logbookReset();
        }
        sendRestResponse(socket, 200, QJsonObject{{"marked", marked}, {"unexported", logbook_.unexportedCount()}});
        return;
    }
    if (p == "/api/v1/logbook") {
        if (method == "GET") {
            const Logbook::Page pg = logbook_.page(query.queryItemValue("limit").toInt(),
                                                   query.queryItemValue("before"),
                                                   query.queryItemValue("call"));
            QJsonArray entries;
            for (const QsoRecord &r : pg.entries) entries.append(r.toJson());
            QJsonObject out{{"entries", entries}, {"total", logbook_.count()},
                            {"unexported", logbook_.unexportedCount()}};
            if (!pg.next.isEmpty()) out["next"] = pg.next;
            sendRestResponse(socket, 200, out);
        } else if (method == "POST") {
            QsoRecord r = QsoRecord::fromJson(parseBody());
            if (!r.isValid()) {
                sendRestResponse(socket, 400, QJsonObject{{"error", "A valid call is required"}});
            } else if (!logbookAdd(r)) {
                sendRestResponse(socket, 500, QJsonObject{{"error", "Logbook is not writable"}});
            } else {
                sendRestResponse(socket, 202, r.toJson());
            }
        } else if (method == "DELETE") {
            if (logbookClear("REST")) sendRestResponse(socket, 202, QJsonObject{{"status", "cleared"}});
            else sendRestResponse(socket, 500, QJsonObject{{"error", "Logbook is not writable"}});
        } else {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
        }
        return;
    }
    if (p.startsWith("/api/v1/logbook/")) {
        const QString id = p.mid(QStringLiteral("/api/v1/logbook/").size());
        if (!logbook_.find(id)) {
            sendRestResponse(socket, 404, QJsonObject{{"error", "QSO not found"}});
        } else if (method == "PUT") {
            const QsoRecord r = QsoRecord::fromJson(parseBody(), id);
            if (!r.isValid()) {
                sendRestResponse(socket, 400, QJsonObject{{"error", "A valid call is required"}});
            } else if (!logbookUpdate(id, r)) {
                sendRestResponse(socket, 500, QJsonObject{{"error", "Logbook is not writable"}});
            } else {
                sendRestResponse(socket, 200, logbook_.find(id)->toJson());
            }
        } else if (method == "DELETE") {
            logbookRemove(id);
            sendRestResponse(socket, 202, QJsonObject{{"status", "deleted"}});
        } else {
            sendRestResponse(socket, 405, QJsonObject{{"error", "Method not allowed"}});
        }
        return;
    }

    // --- GET /api/v1/radio ---
    if (p == "/api/v1/radio") {
        if (method != "GET") {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e); return;
        }
        QJsonObject resp;
        resp["info"] = buildInfoJson();
        if (queue && rigCaps) {
            QJsonObject status = buildStatusJson();
            status.remove("type");
            resp["status"] = status;
        }
        sendRestResponse(socket, 200, resp);
        return;
    }

    // --- GET /api/v1/radio/info ---
    if (p == "/api/v1/radio/info") {
        if (method != "GET") {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e); return;
        }
        QJsonObject info = buildInfoJson();
        if (!radioNames_.isEmpty()) {
            // The radios and whether each answers, for the launcher's list;
            // a signed-in caller gets only the ones that are theirs.
            QJsonObject o;
            addRadiosTo(o);
            QJsonArray list = o["radios"].toArray();
            const QString who = socket->property("restUser").toString();
            for (int i = 0; i < list.size(); ++i)
                if (!userMayUseRadio(who, webAuth::role(who), i)) list[i] = QJsonObject{{"hidden", true}};
            info["radios"] = list;
            info["radioIndex"] = radioIndex_;
        }
        sendRestResponse(socket, 200, info);
        return;
    }

    // --- GET /api/v1/radio/status ---
    if (p == "/api/v1/radio/status") {
        if (method != "GET") {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e); return;
        }
        if (!queue || !rigCaps) {
            QJsonObject e; e["error"] = "Rig not connected";
            sendRestResponse(socket, 503, e); return;
        }
        QJsonObject status = buildStatusJson();
        status.remove("type");
        sendRestResponse(socket, 200, status);
        return;
    }

    // --- GET/PUT /api/v1/radio/frequency ---
    if (p == "/api/v1/radio/frequency") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, false);
            cacheItem freqCache = queue->getCache(t.freqFunc, t.receiver);
            QJsonObject resp;
            resp["hz"] = QJsonValue(QJsonValue::Null);
            resp["mhz"] = QJsonValue(QJsonValue::Null);
            if (freqCache.value.isValid()) {
                freqt f = freqCache.value.value<freqt>();
                if (f.Hz) {
                    resp["hz"] = (qint64)f.Hz;
                    resp["mhz"] = f.MHzDouble;
                }
            }
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (!obj.contains("hz")) {
                QJsonObject e; e["error"] = "Missing field: hz";
                sendRestResponse(socket, 400, e); return;
            }
            quint64 hz = obj["hz"].toVariant().toULongLong();
            if (hz == 0) {
                QJsonObject e; e["error"] = "Invalid frequency";
                sendRestResponse(socket, 400, e); return;
            }
            freqt f;
            f.Hz = hz;
            f.MHzDouble = hz / 1.0E6;
            f.VFO = activeVFO;
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
            queue->addUnique(priorityImmediate, queueItem(t.freqFunc, QVariant::fromValue<freqt>(f), false, t.receiver));
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET/PUT /api/v1/radio/mode ---
    if (p == "/api/v1/radio/mode") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, false);
            cacheItem modeCache = operatingModeCache(t);
            QJsonObject resp;
            resp["mode"] = QJsonValue(QJsonValue::Null);
            resp["filter"] = QJsonValue(QJsonValue::Null);
            if (modeCache.value.isValid()) {
                modeInfo m = modeCache.value.value<modeInfo>();
                resp["mode"] = modeJson(m);
                resp["filter"] = filterJson(m);
            }
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (!obj.contains("mode")) {
                QJsonObject e; e["error"] = "Missing field: mode";
                sendRestResponse(socket, 400, e); return;
            }
            modeInfo m = stringToMode(obj["mode"].toString());
            if (m.mk == modeUnknown) {
                QJsonObject e; e["error"] = "Unknown mode";
                sendRestResponse(socket, 400, e); return;
            }
            if (obj.contains("filter")) {
                int filt = obj["filter"].toInt();
                if (filt >= 1 && filt <= 3) m.filter = filt;
            }
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
            queue->addUnique(priorityImmediate, queueItem(t.modeFunc, QVariant::fromValue<modeInfo>(m), false, t.receiver));
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET/PUT /api/v1/radio/vfo ---
    if (p == "/api/v1/radio/vfo") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject resp;
            vfoCommandType tA = queue->getVfoCommand(vfoA, 0, false);
            cacheItem freqA = queue->getCache(tA.freqFunc, 0);
            if (freqA.value.isValid()) resp["vfoA"] = freqJson(freqA.value.value<freqt>());
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            vfoCommandType tB = queue->getVfoCommand(vfoB, cmd29 ? 1 : 0, false);
            cacheItem freqB = queue->getCache(tB.freqFunc, cmd29 ? 1 : 0);
            if (freqB.value.isValid()) resp["vfoB"] = freqJson(freqB.value.value<freqt>());
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (obj.contains("action")) {
                QString action = obj["action"].toString();
                if (action == "swap") {
                    funcs swapFunc = funcNone;
                    if (rigCaps) {
                        if (rigCaps->commands.contains(funcVFOSwapAB))
                            swapFunc = funcVFOSwapAB;
                        else if (rigCaps->commands.contains(funcVFOSwapMS))
                            swapFunc = funcVFOSwapMS;
                    }
                    if (swapFunc != funcNone)
                        queue->add(priorityImmediate, swapFunc, false, 0);
                    requestVfoUpdate();
                    QJsonObject resp; resp["status"] = "accepted";
                    sendRestResponse(socket, 202, resp);
                } else if (action == "equalize") {
                    funcs eqFunc = funcNone;
                    if (rigCaps) {
                        if (rigCaps->commands.contains(funcVFOEqualAB))
                            eqFunc = funcVFOEqualAB;
                        else if (rigCaps->commands.contains(funcVFOEqualMS))
                            eqFunc = funcVFOEqualMS;
                    }
                    if (eqFunc != funcNone)
                        queue->add(priorityImmediate, eqFunc, false, 0);
                    requestVfoUpdate();
                    QJsonObject resp; resp["status"] = "accepted";
                    sendRestResponse(socket, 202, resp);
                } else {
                    QJsonObject e; e["error"] = "Unknown action (use swap or equalize)";
                    sendRestResponse(socket, 400, e);
                }
            } else if (obj.contains("active")) {
                QString vfoName = obj["active"].toString();
                bool wantB = (vfoName == "B");
                vfo_t v;
                if (rigCaps && rigCaps->hasCommand29)
                    v = wantB ? vfoSub : vfoMain;
                else
                    v = wantB ? vfoB : vfoA;
                activeVfoLocal = v;
                activeReceiver = wantB ? 1 : 0;
                queue->addUnique(priorityImmediate, queueItem(funcSelectVFO, QVariant::fromValue<vfo_t>(v), false));
                requestVfoUpdate();
                QJsonObject resp; resp["status"] = "accepted";
                sendRestResponse(socket, 202, resp);
            } else {
                QJsonObject e; e["error"] = "Missing field: active or action";
                sendRestResponse(socket, 400, e);
            }
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET/PUT /api/v1/radio/ptt ---
    if (p == "/api/v1/radio/ptt") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            cacheItem txStatus = queue->getCache(funcTransceiverStatus, 0);
            QJsonObject resp;
            if (txStatus.value.isValid()) resp["transmitting"] = txStatus.value.toBool();
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (!obj.contains("transmitting")) {
                QJsonObject e; e["error"] = "Missing field: transmitting";
                sendRestResponse(socket, 400, e); return;
            }
            bool on = obj["transmitting"].toBool();
            // The same lock, lane and time limit as every other key-up. OFF
            // always works: a script that asks for it means it.
            if (!on && pttClient) {
                unkeyNow("PTT off over REST");
                QJsonObject resp; resp["status"] = "accepted";
                sendRestResponse(socket, 202, resp); return;
            }
            if (pttClient && wsClients.contains(pttClient)) {
                QJsonObject e; e["error"] = "The radio is keyed by " + txHolderName();
                sendRestResponse(socket, 409, e); return;
            }
            externalPtt(on, QStringLiteral("REST"));
            restPttUser_ = on ? socket->property("restUser").toString() : QString();   // see checkClients
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET /api/v1/radio/meters ---
    if (p == "/api/v1/radio/meters") {
        if (method != "GET") {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e); return;
        }
        if (!queue || !rigCaps) {
            QJsonObject e; e["error"] = "Rig not connected";
            sendRestResponse(socket, 503, e); return;
        }
        QJsonObject resp;
        cacheItem smeter = queue->getCache(funcSMeter, 0);
        if (smeter.value.isValid()) resp["sMeter"] = smeter.value.toDouble();
        cacheItem power = queue->getCache(funcPowerMeter, 0);
        if (power.value.isValid()) resp["powerMeter"] = power.value.toDouble();
        cacheItem swr = queue->getCache(funcSWRMeter, 0);
        if (swr.value.isValid()) resp["swrMeter"] = swr.value.toDouble();
        cacheItem alc = queue->getCache(funcALCMeter, 0);
        if (alc.value.isValid()) resp["alcMeter"] = alc.value.toDouble();
        addTxMeterReadings(resp);
        sendRestResponse(socket, 200, resp);
        return;
    }

    // --- GET/PUT /api/v1/radio/gains ---
    if (p == "/api/v1/radio/gains") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject resp;
            cacheItem afGain = queue->getCache(funcAfGain, 0);
            if (remoteAf_ >= 0) resp["afGain"] = remoteAf_;
            else if (afGain.value.isValid()) resp["afGain"] = afGain.value.toInt();
            cacheItem rfGain = queue->getCache(funcRfGain, 0);
            if (rfGain.value.isValid()) resp["rfGain"] = rfGain.value.toInt();
            cacheItem rfPower = queue->getCache(funcRFPower, 0);
            if (rfPower.value.isValid()) resp["rfPower"] = rfPower.value.toInt();
            cacheItem squelch = queue->getCache(funcSquelch, 0);
            if (squelch.value.isValid()) resp["squelch"] = squelch.value.toInt();
            cacheItem micGain = queue->getCache(micLevelFunc(), 0);
            if (micGain.value.isValid()) resp["micGain"] = micGain.value.toInt();
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (obj.isEmpty()) {
                QJsonObject e; e["error"] = "Empty or invalid JSON body";
                sendRestResponse(socket, 400, e); return;
            }
            if (obj.contains("afGain")) {
                ushort val = static_cast<ushort>(qBound(0, obj["afGain"].toInt(), 255));
                if (remoteAf_ >= 0) remoteAfSet(val);
                else queue->addUnique(priorityImmediate, queueItem(funcAfGain, QVariant::fromValue<ushort>(val), false, 0));
            }
            if (obj.contains("rfGain")) {
                ushort val = static_cast<ushort>(qBound(0, obj["rfGain"].toInt(), 255));
                if (!voteHolds(funcRfGain, val)) queue->addUnique(priorityImmediate, queueItem(funcRfGain, QVariant::fromValue<ushort>(val), false, 0));
            }
            if (obj.contains("rfPower")) {
                ushort val = static_cast<ushort>(qBound(0, obj["rfPower"].toInt(), 255));
                queue->addUnique(priorityImmediate, queueItem(funcRFPower, QVariant::fromValue<ushort>(val), false, 0));
            }
            if (obj.contains("squelch")) {
                ushort val = static_cast<ushort>(qBound(0, obj["squelch"].toInt(), 255));
                queue->addUnique(priorityImmediate, queueItem(funcSquelch, QVariant::fromValue<ushort>(val), false, 0));
            }
            if (obj.contains("micGain")) {
                ushort val = static_cast<ushort>(qBound(0, obj["micGain"].toInt(), 255));
                queue->addUnique(priorityImmediate, queueItem(micLevelFunc(), QVariant::fromValue<ushort>(val), false, 0));
            }
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET/PUT /api/v1/radio/rx ---
    if (p == "/api/v1/radio/rx") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject resp;
            cacheItem preamp = queue->getCache(funcPreamp, 0);
            if (preamp.value.isValid()) resp["preamp"] = preamp.value.toInt();
            cacheItem att = queue->getCache(funcAttenuator, 0);
            if (att.value.isValid()) resp["attenuator"] = att.value.toInt();
            cacheItem nb = queue->getCache(funcNoiseBlanker, 0);
            if (nb.value.isValid()) resp["nb"] = nb.value.toBool();
            cacheItem nr = queue->getCache(funcNoiseReduction, 0);
            if (nr.value.isValid()) resp["nr"] = nr.value.toBool();
            cacheItem agc = queue->getCache(funcAGC, 0);
            if (agc.value.isValid()) resp["agc"] = agc.value.toInt();
            cacheItem anf = queue->getCache(funcAutoNotch, 0);
            if (anf.value.isValid()) resp["autoNotch"] = anf.value.toBool();
            cacheItem fw = queue->getCache(funcFilterWidth, 0);
            if (fw.value.isValid()) resp["filterWidth"] = fw.value.toInt();
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (obj.isEmpty()) {
                QJsonObject e; e["error"] = "Empty or invalid JSON body";
                sendRestResponse(socket, 400, e); return;
            }
            if (obj.contains("preamp")) {
                uchar val = static_cast<uchar>(qBound(0, obj["preamp"].toInt(), 255));
                queue->addUnique(priorityImmediate, queueItem(funcPreamp, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("attenuator")) {
                uchar val = static_cast<uchar>(qBound(0, obj["attenuator"].toInt(), 255));
                queue->addUnique(priorityImmediate, queueItem(funcAttenuator, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("nb")) {
                uchar val = obj["nb"].toBool() ? 1 : 0;
                queue->addUnique(priorityImmediate, queueItem(funcNoiseBlanker, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("nr")) {
                uchar val = obj["nr"].toBool() ? 1 : 0;
                queue->addUnique(priorityImmediate, queueItem(funcNoiseReduction, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("agc")) {
                uchar val = static_cast<uchar>(qBound(0, obj["agc"].toInt(), 255));
                if (!voteHolds(funcAGC, val)) queue->add(priorityImmediate, queueItem(funcAGC, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("autoNotch")) {
                uchar val = obj["autoNotch"].toBool() ? 1 : 0;
                queue->addUnique(priorityImmediate, queueItem(funcAutoNotch, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("filterWidth")) {
                ushort val = static_cast<ushort>(qBound(0, obj["filterWidth"].toInt(), 10000));
                queue->addUnique(priorityImmediate, queueItem(funcFilterWidth, QVariant::fromValue<ushort>(val), false, 0));
            }
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET/PUT /api/v1/radio/tx ---
    if (p == "/api/v1/radio/tx") {
        if (method == "GET") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject resp;
            cacheItem split = queue->getCache(funcSplitStatus, 0);
            if (split.value.isValid()) resp["split"] = split.value.toBool();
            cacheItem tuner = queue->getCache(funcTunerStatus, 0);
            if (tuner.value.isValid()) resp["tuner"] = tuner.value.toInt();
            cacheItem comp = queue->getCache(funcCompressor, 0);
            if (comp.value.isValid()) resp["compressor"] = comp.value.toBool();
            cacheItem mon = queue->getCache(funcMonitor, 0);
            if (mon.value.isValid()) resp["monitor"] = mon.value.toBool();
            cacheItem duplex = queue->getCache(funcDuplexMode, 0);
            if (duplex.value.isValid())
                resp["duplex"] = duplexModeName(duplex.value.value<duplexMode_t>());
            if (rigCaps->commands.contains(funcReadFreqOffset)) {
                cacheItem dupOffset = queue->getCache(funcReadFreqOffset, 0);
                if (dupOffset.value.isValid())
                    resp["duplexOffset"] = (double)dupOffset.value.value<freqt>().Hz;
            }
            addToneStatus(resp);
            sendRestResponse(socket, 200, resp);
        } else if (method == "PUT") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (obj.isEmpty()) {
                QJsonObject e; e["error"] = "Empty or invalid JSON body";
                sendRestResponse(socket, 400, e); return;
            }
            if (obj.contains("split")) {
                uchar val = obj["split"].toBool() ? 1 : 0;
                queue->addUnique(priorityImmediate, queueItem(funcSplitStatus, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("tuner")) {
                uchar val = static_cast<uchar>(qBound(0, obj["tuner"].toInt(), 2));
                queue->addUnique(priorityImmediate, queueItem(funcTunerStatus, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("compressor")) {
                uchar val = obj["compressor"].toBool() ? 1 : 0;
                queue->add(priorityImmediate, queueItem(funcCompressor, QVariant::fromValue<uchar>(val), false, 0));
            }
            if (obj.contains("duplex")) {
                duplexMode_t dm = duplexModeFromName(obj["duplex"].toString());
                queue->addUnique(priorityImmediate, queueItem(funcSplitStatus, QVariant::fromValue<duplexMode_t>(dm), false, 0));
                queue->receiveValue(funcDuplexMode, QVariant::fromValue<duplexMode_t>(dm), 0);
            }
            if (obj.contains("duplexOffset")) {
                freqt off;
                off.Hz = static_cast<quint64>(qBound(0.0, obj["duplexOffset"].toDouble(), 99999900.0)) / 100 * 100;
                off.MHzDouble = off.Hz / 1000000.0;
                queue->addUnique(priorityImmediate, queueItem(funcSendFreqOffset, QVariant::fromValue<freqt>(off), false, 0));
                queue->receiveValue(funcReadFreqOffset, QVariant::fromValue<freqt>(off), 0);
            }
            if (obj.contains("toneMode") && toneCommandsAvailable()) {
                applyToneMode(toneModeFromName(obj["toneMode"].toString()));
            }
            for (const auto &pair : { std::make_pair(QStringLiteral("toneFreq"), funcToneFreq),
                                      std::make_pair(QStringLiteral("tsqlFreq"), funcTSQLFreq) }) {
                if (!obj.contains(pair.first) || !rigCaps->commands.contains(pair.second)) continue;
                toneInfo t;
                if (!findToneByReg(rigCaps->ctcss, static_cast<ushort>(obj[pair.first].toInt()), &t)) continue;
                queue->addUnique(priorityImmediate, queueItem(pair.second, QVariant::fromValue<toneInfo>(t), false, 0));
                queue->receiveValue(pair.second, QVariant::fromValue<toneInfo>(t), 0);
            }
            if (obj.contains("dtcsCode") && rigCaps->commands.contains(funcDTCSCode)) {
                toneInfo t;
                if (findToneByReg(rigCaps->dtcs, static_cast<ushort>(obj["dtcsCode"].toInt()), &t)) {
                    int pol = obj["dtcsPolarity"].toInt();
                    t.tinv = (pol & 2) != 0;
                    t.rinv = (pol & 1) != 0;
                    queue->addUnique(priorityImmediate, queueItem(funcDTCSCode, QVariant::fromValue<toneInfo>(t), false, 0));
                    queue->receiveValue(funcDTCSCode, QVariant::fromValue<toneInfo>(t), 0);
                }
            }
            if (obj.contains("monitor")) {
                uchar val = obj["monitor"].toBool() ? 1 : 0;
                queue->add(priorityImmediate, queueItem(funcMonitor, QVariant::fromValue<uchar>(val), false, 0));
            }
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- POST/DELETE /api/v1/radio/cw ---
    if (p == "/api/v1/radio/cw") {
        if (method == "POST") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            QJsonObject obj = parseBody();
            if (!obj.contains("text")) {
                QJsonObject e; e["error"] = "Missing field: text";
                sendRestResponse(socket, 400, e); return;
            }
            QString text = obj["text"].toString();
            if (text.isEmpty()) {
                QJsonObject e; e["error"] = "Empty CW text";
                sendRestResponse(socket, 400, e); return;
            }
            if (pttClient && wsClients.contains(pttClient)) {
                QJsonObject e; e["error"] = "The radio is keyed by " + txHolderName();
                sendRestResponse(socket, 409, e); return;
            }
            if (obj.contains("wpm")) {
                ushort wpm = static_cast<ushort>(qBound(6, obj["wpm"].toInt(), 48));
                queue->add(priorityImmediate, queueItem(funcKeySpeed, QVariant::fromValue<ushort>(wpm), false, 0));
            }
            queue->add(priorityImmediate, queueItem(funcSendCW, QVariant::fromValue<QString>(text)));
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else if (method == "DELETE") {
            if (!queue || !rigCaps) {
                QJsonObject e; e["error"] = "Rig not connected";
                sendRestResponse(socket, 503, e); return;
            }
            queue->add(priorityImmediate, queueItem(funcSendCW, QVariant::fromValue<QString>(QString())));
            QJsonObject resp; resp["status"] = "accepted";
            sendRestResponse(socket, 202, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- GET /api/v1/radio/memories ---
    if (p == "/api/v1/radio/memories") {
        if (method == "GET") {
            QJsonArray arr;
            if (!memoryContentsSupported()) {
                // wfweb's own channels (issue #114) — no rig scan behind this
                // one, so it answers straight away and is always complete.
                for (const localMemory &m : memStore.all()) arr.append(localMemoryToJson(m));
            } else {
                for (auto it = memories.constBegin(); it != memories.constEnd(); ++it) {
                    if (!it.value().del) {
                        arr.append(memoryToJson(it.value()));
                    }
                }
            }
            QJsonObject resp;
            resp["memories"] = arr;
            resp["count"] = arr.size();
            resp["local"] = !memoryContentsSupported();
            sendRestResponse(socket, 200, resp);
        } else {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e);
        }
        return;
    }

    // --- POST /api/v1/radio/memories/{channel}/recall ---
    if (p.startsWith("/api/v1/radio/memories/") && p.endsWith("/recall")) {
        if (method != "POST") {
            QJsonObject e; e["error"] = "Method not allowed";
            sendRestResponse(socket, 405, e); return;
        }
        if (!queue || !rigCaps) {
            QJsonObject e; e["error"] = "Rig not connected";
            sendRestResponse(socket, 503, e); return;
        }
        // Extract channel number from path; optional group in the JSON body.
        // Pre-existing off-by-one: "/api/v1/radio/memories/" is 23 characters,
        // so mid(22) kept the separator and every channel parsed as 0.
        QString mid = p.mid(23); // after "/api/v1/radio/memories/"
        mid.chop(7); // remove "/recall"
        int ch = mid.toInt();
        if (ch <= 0) {
            QJsonObject e; e["error"] = "Invalid channel number";
            sendRestResponse(socket, 400, e); return;
        }
        int group = parseBody().value("group").toInt(0);
        QString err;
        if (!memoryContentsSupported()) {
            if (!recallLocalMemory(ch, &err)) {
                QJsonObject e; e["error"] = err;
                sendRestResponse(socket, 400, e); return;
            }
            QJsonObject ok; ok["channel"] = ch; ok["local"] = true;
            sendRestResponse(socket, 200, ok); return;
        }
        if (!recallMemoryOnRig(ch, group, &err)) {
            QJsonObject e; e["error"] = err;
            sendRestResponse(socket, 400, e); return;
        }
        QJsonObject resp; resp["status"] = "accepted";
        sendRestResponse(socket, 202, resp);
        return;
    }

    // 404 for unknown paths
    QJsonObject e; e["error"] = "Unknown API endpoint";
    sendRestResponse(socket, 404, e);
}

// --- WebSocket ---

void webServer::onWsNewConnection()
{
    QWebSocket *pSocket = wsServer->nextPendingConnection();
    if (!pSocket) return;
    QPointer<QTcpSocket> raw = wsRaw_.take(wsPeerKey(pSocket->peerAddress(), pSocket->peerPort()));

    QByteArray head;
    for (const char *h : {"Host", "Origin", "X-Forwarded-Host", "Sec-Fetch-Site"})
        if (pSocket->request().hasRawHeader(h)) head += QByteArray(h) + ": " + pSocket->request().rawHeader(h) + "\n";
    if (!originAllowed(head, false)) {
        pSocket->close(QWebSocketProtocol::CloseCodePolicyViolated, "not from this server's page");
        pSocket->deleteLater();
        return;
    }

    // Web login: the handshake carries the session cookie.
    QString user;
    if (webAuth::hasUsers()) {
        const QByteArray cookie = pSocket->request().rawHeader("Cookie");
        user = webAuth::sessionUser(webAuth::cookieToken("Cookie: " + cookie));
        if (user == QLatin1String(webAuth::kGuest) && !guestView_)
            user.clear();
        if (user.isEmpty()) {
            qWarning() << "Web: refused a browser without a valid login from" << pSocket->peerAddress().toString();
            pSocket->close(QWebSocketProtocol::CloseCodePolicyViolated, "login required");
            pSocket->deleteLater();
            return;
        }
    }
    wsUser.insert(pSocket, user);
    if (!user.isEmpty()) wsStamp_.insert(pSocket, webAuth::passwordStamp(user));
    wsTcp_.insert(pSocket, raw);
    // Login off: everyone has the radio, as before roles.
    wsRole.insert(pSocket, user.isEmpty() ? QStringLiteral("admin")
                         : user == QLatin1String(webAuth::kGuest) ? QStringLiteral("guest")
                         : webAuth::role(user));
    // A guest hears the transmitting operator from the start, as a signed-in
    // browser does once its page has sent setTxListen (punch list 23).
    if (user == QLatin1String(webAuth::kGuest))
        txListen.insert(pSocket, QStringLiteral("op"));

    connect(pSocket, &QWebSocket::textMessageReceived, this, &webServer::onWsTextMessage);
    connect(pSocket, &QWebSocket::binaryMessageReceived, this, &webServer::onWsBinaryMessage);
    connect(pSocket, &QWebSocket::disconnected, this, &webServer::onWsDisconnected);

    const bool ampPage = QUrlQuery(pSocket->requestUrl()).queryItemValue(QStringLiteral("amp")) == QLatin1String("1");
    // Not one of this user's radios (or, for the amp / tuner page, no radio
    // of theirs has one): no radio user, nothing of the radio's sent to it.
    if (ampPage ? !mayUseStationPage(pSocket) : !mayUseRadio(pSocket, radioIndex_)) {
        barred_.insert(pSocket);
        qInfo().noquote() << "Web client connected (not one of their radios):" << pSocket->peerAddress().toString()
                          << QString("(%1)").arg(user);
        sendBarred(pSocket);
        updateRadioReachActive();
        return;
    }
    wsClients.append(pSocket);
    browserCount_ = wsClients.size();
    if (ampPage) ampOnly_.insert(pSocket);
    const bool standby = !ampPage && QUrlQuery(pSocket->requestUrl()).queryItemValue(QStringLiteral("standby")) == QLatin1String("1");
    if (standby) standby_.insert(pSocket);
    qInfo().noquote() << (ampPage ? "Web client connected (amp page):" : standby ? "Web client connected (start screen):" : "Web client connected:")
                      << pSocket->peerAddress().toString()
                      << (user.isEmpty() ? QString() : QString("(%1)").arg(user));
    if (ampPage) {
        // Punch list 89: the amp page polls the amp, never the radio.
        updateAmpPolling();
        updateRadioReachActive();
        if (!isGuest(pSocket)) QTimer::singleShot(0, this, [this]() { updateAmpAwake(); });
        sendAmpPageState(pSocket);
        scheduleClientsBroadcast();
        return;
    }
    if (!standby) onDemandBrowserArrived();
    updateAmpPolling();
    updateTunerLeave();
    updateRadioReachActive();
    // A signed-in operator takes the radio back from tuning guests and
    // listeners (punch list 40, 41).
    if (!user.isEmpty() && !isGuest(pSocket)) {
        if (guestSnapTaken_) restoreGuestSnapshot("a signed-in user connected");
        QTimer::singleShot(0, this, [this]() { broadcastGuestMode(); });
    }
    if (!isGuest(pSocket)) QTimer::singleShot(0, this, [this]() { updateAmpAwake(); });
    if (isAdmin(pSocket) && webAuth::hasUsers()) {
        QPointer<QWebSocket> s(pSocket);
        QTimer::singleShot(0, this, [this, s]() { if (s) sendAccessRequests(s); });
    }

    // Send current state to new client
    sendCurrentState(pSocket);
    scheduleClientsBroadcast();
    if (pttClient) {
        QJsonObject st;
        st["type"] = "txState";
        st["on"] = true;
        st["by"] = clientLabel(pttClient);
        st["mine"] = false;
        sendJsonTo(pSocket, st);
    }
}

void webServer::onWsTextMessage(QString message)
{
    QWebSocket *pClient = qobject_cast<QWebSocket *>(sender());
    if (!pClient) return;

    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(message.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        qWarning() << "Web: Invalid JSON from client:" << parseError.errorString();
        return;
    }

    if (pClient == pttClient) txHolderSeen_ = txGuardNow();
    QJsonObject cmd = doc.object();
    handleCommand(pClient, cmd);
}

void webServer::onWsDisconnected()
{
    QWebSocket *pClient = qobject_cast<QWebSocket *>(sender());
    if (pClient && barred_.remove(pClient)) {
        wsUser.remove(pClient);
        wsRole.remove(pClient);
        wsStamp_.remove(pClient);
        wsTcp_.remove(pClient);
        txListen.remove(pClient);
        pClient->deleteLater();
        updateRadioReachActive();
        return;
    }
    if (pClient) {
        qInfo() << "Web client disconnected:" << pClient->peerAddress().toString();
        if (pClient == pttClient) {
            // Punch list 104: PTT and the TUNE carrier both, and whatever
            // digital voice was going out with it.
            unkeyNow("the browser holding PTT disconnected");
        }
        if (pClient == micActiveClient) {
            micStatsLog("client disconnected");
            micDeviceLabel.clear();
            usbTxReset();
        }
        // Restore DATA MOD OFF if this client had mic active
        if (pClient == micActiveClient && dataOffModSaved && queue) {
            queue->addUnique(priorityImmediate, queueItem(funcDATAOffMod, QVariant::fromValue<rigInput>(savedDataOffMod), false, 0));
            dataOffModSaved = false;
            micActiveClient = nullptr;
            qInfo() << "Web: Restored DATA MOD OFF setting (client disconnected)";
        }
        // Stop FreeDV/RADE TX drain to prevent ALSA underruns
        // - only when nobody is left transmitting: another browser closing
        // used to cut the operator's over. A packet burst is left alone too:
        // it unkeys by itself, and stopping its drain here left the radio
        // keyed with packetTxBusy stuck (punch list 104).
        if (freedvTxActive && !pttClient && !extTx_ && !packetTxBusy) {
            freedvTxBuffer.clear();
            freedvTxActive = false;
            if (freedvTxDrainTimer) freedvTxDrainTimer->stop();
            txAudioActive = false;
            if (usbAudioOutput) {
                usbAudioOutput->stop();
                usbAudioOutputDevice = nullptr;
            }
        }
        audioClients.remove(pClient);
        ampOnly_.remove(pClient);
        standby_.remove(pClient);
        wsUser.remove(pClient);
        wsRole.remove(pClient);
        wsStamp_.remove(pClient);
        wsTcp_.remove(pClient);
        txListen.remove(pClient);
        if (voteHoldClients_.remove(pClient)) flexFlatCheck(true);
        if (talkLastMs.remove(pClient)) QTimer::singleShot(0, this, [this]() { broadcastTalkers(); });
        talkerId.remove(pClient);
        opusClients.remove(pClient);
        if (OpusDecoder *d = txOpusDec.take(pClient)) opus_decoder_destroy(d);
        wsClients.removeAll(pClient);
        browserCount_ = wsClients.size();
        scheduleClientsBroadcast();
        pClient->deleteLater();
        // The last guest gone: the radio goes back as it was (punch list 40).
        if (guestSnapTaken_) {
            bool guestLeft = false;
            for (QWebSocket *c : wsClients) if (isGuest(c)) guestLeft = true;
            if (!guestLeft) restoreGuestSnapshot("the last guest left");
        }
        broadcastGuestMode();
        updateAmpAwake();
        updateAmpPolling();
        updateTunerLeave();
        updateRadioReachActive();
        onDemandBrowserLeft();
        // Punch list 103: a public receiver's channel is not held for nobody.
        if (!remoteRxId_.isEmpty() && !radioClientsPresent()) {
            qCInfo(logWebServer) << "Remote RX: the last radio page left - back to the radio's receiver";
            selectRemoteRx(QString(), nullptr);
        }
    }
}

void webServer::onWsBinaryMessage(QByteArray message)
{
    if (message.size() < 6) return;
    // A guest sends nothing that reaches the radio or the other browsers
    // (mic, intercom talk, packet / digital TX audio).
    if (isGuest(qobject_cast<QWebSocket *>(sender()))) return;
    if (barred_.contains(qobject_cast<QWebSocket *>(sender()))) return;

    quint8 msgType = static_cast<quint8>(message[0]);

    if (msgType == 0x06) {
        // Intercom talk: to the other browsers only, never to the radio.
        QWebSocket *talker = qobject_cast<QWebSocket *>(sender());
        if (talker) onTalkFrame(talker, message.mid(6));
        return;
    }
    if (msgType == 0x09) {
        // TX voice as Opus (the page's AUDIO > QUALITY OPUS): decode to
        // 48 kHz mono int16 and carry on exactly as a 0x03 mic frame.
        QWebSocket *src = qobject_cast<QWebSocket *>(sender());
        if (!src) return;
        OpusDecoder *dec = txOpusDec.value(src, nullptr);
        if (!dec) {
            int err = 0;
            dec = opus_decoder_create(48000, 1, &err);
            if (err != OPUS_OK || !dec) return;
            txOpusDec.insert(src, dec);
        }
        QByteArray pcm(5760 * 2, 0);          // up to 120 ms at 48 kHz
        const int n = opus_decode(dec, reinterpret_cast<const unsigned char *>(message.constData() + 6),
                                  message.size() - 6, reinterpret_cast<opus_int16 *>(pcm.data()), 5760, 0);
        if (n <= 0) return;
        pcm.resize(n * 2);
        QByteArray m(6, 0);
        m[0] = 0x03; m[1] = 0x00;            // untagged: voice, not modem audio
        m[2] = message[2]; m[3] = message[3];
        m.append(pcm);
        message = m;
        msgType = 0x03;
    }
    if (msgType != 0x03) return; // Only handle TX audio (0x03)

    // TX lock: while a browser holds PTT, only its audio goes to the radio;
    // another browser's open mic would otherwise be mixed into the
    // transmission.
    QWebSocket *from = qobject_cast<QWebSocket *>(sender());
    if (pttClient && from && from != pttClient) return;
    if (pttClient) txHolderSeen_ = txGuardNow();

    if (!txAudioConfigured) return;

    // Extract PCM data after 6-byte header: [0x03][0x00][seq_u16LE][reserved_u16LE][PCM...]
    QByteArray pcmData = message.mid(6);
    if (pcmData.isEmpty()) return;

    // A packet burst owns the TX audio path (ALSA on USB, the TX converter
    // on LAN).  The browser keeps streaming mic frames regardless — mic
    // stays enabled across PTT cycles — and writing them here would
    // interleave mic samples with the modem audio in the same sink and
    // garble the packet on the air.  Drop mic audio until the burst
    // completes; the unkey path re-arms the mic pre-buffer.
    if (packetTxBusy || packetUsbTxActive) return;

    // Single-writer rule for browser TX audio: modem-generated frames
    // (FT8/JS8 pacers, TUNE) tag header byte 1 with 0x01; mic/voice frames
    // are untagged.  While a tagged stream is flowing, drop untagged frames
    // — this stops a mic left streaming (in this client or another tab or
    // device) from interleaving with the modem audio and garbling the
    // transmission.  300 ms covers pacer jitter without noticeably delaying
    // mic resumption after the modem stream ends.
    const bool modemTagged = (static_cast<quint8>(message[1]) & 0x01) != 0;
    if (!modemTagged) micStatsAccumulate(pcmData, from);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (modemTagged)
        lastModemAudioMs = nowMs;
    else if (nowMs - lastModemAudioMs < 300)
        return;

    // Intercom: the browsers listening to the operator hear this frame.
    if (pttClient && from == pttClient)
        forwardOperatorAudio(pcmData, modemTagged);

    // YSF (punch list 100): the operator's voice goes to the IMBE encoder,
    // never to the radio as plain FM.
    if (ysfEnabled && !modemTagged) {
        if (ysfTxOn && !ysfReleasing) {
            audioPacket pkt;
            pkt.data = pcmData;
            pkt.time = QTime::currentTime();
            pkt.sent = 0;
            pkt.volume = 1.0;
            emit sendToYsfTx(pkt);
        }
        return;
    }

    // Modem audio must never enter the FreeDV/RADE voice codec — if the
    // FreeDV mode was left enabled (it survives mode changes between voice
    // modes), route tagged frames straight to the rig like normal digi TX.
    if (freedvEnabled && !modemTagged) {
        audioPacket pkt;
        pkt.data = pcmData;
        pkt.time = QTime::currentTime();
        pkt.sent = 0;
        pkt.volume = 1.0;
        if (isRadeMode(freedvModeName))
            emit sendToRadeTx(pkt);
        else
            emit sendToFreeDVTx(pkt);
        return;
    }

    if (usbAudioOutput && txAudioConfigured) {
        // USB path.  preTxBuffer holds raw mono until the device starts;
        // from then on frames queue in usbTxPending and usbTxPump writes
        // them a period at a time.  Expansion to stereo (if needed)
        // happens inside txWritePcmFrame so the same writer serves the
        // mic, FT8 and PKT paths.
        if (preTxBuffering) {
            // Accumulate chunks until the buffer reaches the device's full capacity,
            // then start ALSA and dump them all at once.  This ensures ALSA begins
            // with a full buffer rather than an empty one, providing a real jitter
            // absorber instead of racing the drain rate from the first byte.
            preTxBuffer.append(pcmData);
            const int bufSize = 9600; // ~100ms at 48kHz mono 16-bit
            if (preTxBuffer.size() >= bufSize) {
                preTxBuffering = false;
                usbAudioOutputDevice = usbAudioOutput->start();
                if (usbAudioOutputDevice) {
                    txAudioActive = true;
                    usbTxPending = preTxBuffer;
                    usbTxLastFrameMs = QDateTime::currentMSecsSinceEpoch();
                    if (!usbTxPumpTimer) {
                        usbTxPumpTimer = new QTimer(this);
                        usbTxPumpTimer->setTimerType(Qt::PreciseTimer);
                        connect(usbTxPumpTimer, &QTimer::timeout, this, &webServer::usbTxPump);
                    }
                    usbTxPumpTimer->start(10);
                    qInfo() << "Web: TX audio device started, period=" << usbTxPeriodBytes()
                            << "bytes mono, bufSize=" << usbAudioOutput->bufferSize();
                    usbTxPump();
                } else {
                    qWarning() << "Web: TX audio ALSA start() failed after pre-buffer";
                }
                preTxBuffer.clear();
            }
        } else {
            usbTxPending.append(pcmData);
            usbTxLastFrameMs = QDateTime::currentMSecsSinceEpoch();
            usbTxPump();
        }
    } else if (txConverter) {
        // LAN path. The rig's UDP audio jitter buffer expects audio in ~20 ms
        // chunks at wall-clock cadence — exactly what wfview's mic and our own
        // packet modem deliver. The browser hands us tiny 128-sample (256-byte,
        // 2.67 ms) frames; forwarding each one immediately floods the rig with
        // ~378 packets/s and, on some rigs (IC-7610), keys the radio but
        // produces no modulation. Coalesce into 20 ms slices first. The browser
        // is a real-time source, so re-chunking preserves the cadence without a
        // separate pacer. (issue #72)
        if (micLanTxChunkBytes <= 0) {
            quint32 rate = rigSampleRate ? rigSampleRate : 48000;
            micLanTxChunkBytes = (int)(rate / 50) * (int)sizeof(qint16); // 20 ms mono
        }
        // One-shot confirmation that the LAN mic path engaged and browser
        // frames are being coalesced into 20 ms slices. (issue #72)
        if (!micLanTxLogged) {
            qInfo() << "Web: LAN mic TX - first PCM frame from browser," << pcmData.size() << "bytes, coalescing to" << micLanTxChunkBytes;
            micLanTxLogged = true;
        }
        micLanTxBuffer.append(pcmData);
        while (micLanTxBuffer.size() >= micLanTxChunkBytes) {
            audioPacket pkt;
            pkt.data = micLanTxBuffer.left(micLanTxChunkBytes);
            pkt.time = QTime::currentTime();
            pkt.sent = 0;
            pkt.volume = 1.0;
            micLanTxBuffer.remove(0, micLanTxChunkBytes);
            emit sendToTxConverter(pkt);
        }
    }
}

void webServer::onTxConverted(audioPacket audio)
{
    if (audio.data.isEmpty()) return;
    emit haveTxAudioData(audio);
}

void webServer::requestVfoUpdate()
{
    // After a VFO change, request fresh freq/mode from the radio.
    // Use a short delay to let the queue process the VFO command first,
    // then the normal receiveCache flow pushes the update to web clients.
    QTimer::singleShot(200, this, [this]() {
        if (!queue) return;
        bool cmd29 = rigCaps && rigCaps->hasCommand29;
        vfoCommandType tA = queue->getVfoCommand(vfoA, 0, false);
        if (tA.freqFunc != funcNone)
            queue->add(priorityImmediate, tA.freqFunc, false, 0);
        if (tA.modeFunc != funcNone)
            queue->add(priorityImmediate, tA.modeFunc, false, 0);
        // On cmd29 rigs also refresh the sub receiver (VFO B).
        if (cmd29) {
            vfoCommandType tB = queue->getVfoCommand(vfoB, 1, false);
            if (tB.freqFunc != funcNone)
                queue->add(priorityImmediate, tB.freqFunc, false, 1);
            if (tB.modeFunc != funcNone)
                queue->add(priorityImmediate, tB.modeFunc, false, 1);
        }
    });
}

bool webServer::isFreeDVCompatibleMode(rigMode_t mk) const
{
    // FreeDV/RADE modulates audio that the rig transmits as SSB/AM/FM.
    // Modes that carry their own digital signalling (CW, RTTY, PSK, FT8-in-data)
    // are mutually exclusive with FreeDV.
    switch (mk) {
    case modeLSB:
    case modeUSB:
    case modeAM:
    case modeFM:
    case modeLSB_D:
    case modeUSB_D:
    case modeAMN:
    case modeWFM:
    case modeDATAFM:
    case modeDATAFMN:
        return true;
    default:
        return false;
    }
}

QJsonArray webServer::freedvModeList()
{
    // The first is the one FreeDV starts in. FreeDV 3.0 (December 2026) has
    // RADE V2 only; the others are for stations still on older versions.
    return QJsonArray{QStringLiteral("RADEV2"), QStringLiteral("RADE"),
                      QStringLiteral("700D"), QStringLiteral("700E"), QStringLiteral("1600")};
}

void webServer::disableFreeDV()
{
    if (!freedvEnabled) return;
    freedvEnabled = false;
    flexFlatCheck(true);
    emit freedvRxActive(false);
    freedvSync = false;
    updateFdvGuess();
    freedvSNR = 0.0f;
    freedvTxBuffer.clear();
    freedvTxActive = false;
    if (freedvTxDrainTimer) freedvTxDrainTimer->stop();
    if (freedvProcessor)
        QMetaObject::invokeMethod(freedvProcessor, "cleanup", Qt::QueuedConnection);
    freedvFreqOffset = 0.0f;
    freedvMistune = 0;
    radeRxCallsign.clear();
    if (radeProcessor) {
        radeProcessor->stopRequested.store(true);  // immediate cross-thread halt
        QMetaObject::invokeMethod(radeProcessor, "cleanup", Qt::QueuedConnection);
    }
    if (freedvReporter && reporterEnabled) {
        freedvReporter->disconnectFromService();
        qInfo() << "Web: Reporter disconnected (FreeDV disabled)";
    }
    // Reporter checkbox may still be on — flip the displayed state from
    // "connected" to "waiting" so the UI stops looking active.
    notifyFreedvReporterStatus();
    qInfo() << "Web: FreeDV disabled";
}

// Is the browser's mic label the rig's own capture device?  Same name on
// Windows (both come from the endpoint's friendly name; Chromium appends
// the USB id).  On Linux and macOS Qt's ALSA/pulse names and the browser's
// labels differ, but the Icom codec calls itself "USB Audio CODEC" in both.
static bool labelIsRigCapture(const QString &label, const QString &rigName)
{
    if (label.isEmpty() || rigName.isEmpty()) return false;
    if (label.contains(rigName, Qt::CaseInsensitive)) return true;
    static const QString codec = QStringLiteral("USB Audio CODEC");
    return label.contains(codec, Qt::CaseInsensitive) && rigName.contains(codec, Qt::CaseInsensitive);
}

void webServer::handleCommand(QWebSocket *client, const QJsonObject &cmd)
{
    QString type = cmd["cmd"].toString();

    // Not one of this user's radios: it may ask for one of its own, no more.
    if (client && barred_.contains(client)) {
        if (type == QLatin1String("wantRadio")) sendBarred(client);
        if (type != QLatin1String("selectRadio") || isGuest(client)) return;
    }

    // Made a listener while on the air: they can no longer unkey, so it is done
    // for them on their page's next message (at most a second later).
    if (client && client == pttClient && isGuest(client))
        unkeyNow("the operator holding PTT may no longer transmit");

    if (isGuest(client) && !guestAllowed(type)) {
        if (!(guestMayTune(client) && guestTuneAllowed(type, cmd))) {
            QJsonObject r;
            r["type"] = "guestRefused";
            r["cmd"] = type;
            sendJsonTo(client, r);
            return;
        }
        // The first change a tuning guest makes: remember the radio first.
        if (!guestSnapTaken_) takeGuestSnapshot();
    }
    if (type == "usersList" || type == "userApprove" || type == "userReject"
        || type == "userSetRole" || type == "userRemove") {
        handleUserAdmin(client, type, cmd);
        return;
    }
    if (type == "getServerInfo") {
        if (isAdmin(client)) { upgrade_->check(cmd["check"].toBool()); sendServerInfo(client); }
        return;
    }

    if (type == "qsoLogged") {
        QsoRecord r = QsoRecord::fromJson(cmd["qso"].toObject());
        if (!logbookAdd(r)) {
            qWarning() << "Web: qsoLogged ignored (invalid record or logbook not writable)";
            // An unwritable logbook: the page keeps the QSO and says so.
            if (r.isValid())
                sendJsonTo(client, QJsonObject{{"type", "qsoSaveFailed"}, {"call", r.call}, {"qso", cmd["qso"]}});
        }
    }
    else if (type == "updateQso") {
        const QString id = cmd["id"].toString();
        const QsoRecord r = QsoRecord::fromJson(cmd["qso"].toObject(), id);
        if (!logbookUpdate(id, r) && r.isValid() && logbook_.find(id)) {
            qWarning() << "Web: updateQso failed, the logbook is not writable";
            sendJsonTo(client, QJsonObject{{"type", "qsoSaveFailed"}, {"call", r.call}});
        }
    }
    else if (type == "deleteQso") {
        logbookRemove(cmd["id"].toString());
    }
    else if (type == "mergeLogbook") {
        // Migration of a browser-local (localStorage) log.  The browser drops
        // its copy only when this reply says the merge is on persistent
        // storage; otherwise it keeps it and re-sends on every connect.
        QList<QsoRecord> incoming;
        const QJsonArray entries = cmd["entries"].toArray();
        for (const QJsonValue &v : entries) {
            QsoRecord r = QsoRecord::fromJson(v.toObject());
            if (r.stationCall.isEmpty()) r.stationCall = reporterCallsign;   // logged at this station
            incoming.append(r);
        }
        const int added = logbook_.merge(incoming);
        if (added < 0) {
            // Not saved: no logbookMerged, so the browser keeps its copy.
            qWarning() << "Logbook: merge failed, the logbook is not writable";
            sendJsonTo(client, QJsonObject{{"type", "qsoSaveFailed"}, {"call", ""}});
            return;
        }
        if (added) {
            qInfo() << "Logbook: merged" << added << "of" << incoming.size() << "browser-local QSOs";
            logbookReset();
        }
        sendJsonTo(client, QJsonObject{{"type", "logbookMerged"}, {"added", added},
                                       {"total", logbook_.count()}, {"persistent", logbookPersistent_},
                                       {"unexported", logbook_.unexportedCount()}});
    }
    else if (type == "setFrequency") {
        quint64 hz = cmd["value"].toVariant().toULongLong();
        if (hz > 0) {
            freqt f;
            f.Hz = hz;
            f.MHzDouble = hz / 1.0E6;
            f.VFO = activeVFO;
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
            queue->addUnique(priorityImmediate, queueItem(t.freqFunc, QVariant::fromValue<freqt>(f), false, t.receiver));
        }
    }
    else if (type == "setBand") {
        // BAND key: recall the rig's band stacking register (CI-V 1A 01).
        // `bsr` is the rig file's Bands\N\BSR code the page got in
        // rigInfo.bands[].bsr, `reg` 1..3 the slot (1 = most recent). The
        // reply lands in receiveCache() -> applyMemoryToVfo(). Rigs without
        // the command advertise bsr 0 and the page sends setFrequency instead.
        const int bsr = cmd["bsr"].toInt();
        const int reg = qBound(1, cmd["reg"].toInt(1), 3);
        bool known = false;
        if (rigCaps && rigCaps->manufacturer == manufIcom
                && rigCaps->commands.contains(funcBandStackReg) && bsr > 0) {
            for (const bandType &b : rigCaps->bands) {
                if (b.bsr == bsr) { known = true; break; }
            }
        }
        if (!known) {
            qCWarning(logWebServer) << "setBand: no band stacking register" << bsr << "on this rig";
            return;
        }
        // The rig only stores the VFO into a register from its own BAND key
        // (bench IC-7300: CI-V tuning never touches the stack), so do what
        // the key does first: store the current VFO in the register of the
        // band being left (`save`: its bsr + the slot last recalled there).
        // Read-modify-write — the reply handler below swaps in freq / mode /
        // filter and writes the record back with its tone bytes intact.
        pendingBsrSave = {};
        const QJsonObject save = cmd["save"].toObject();
        const int saveBsr = save["bsr"].toInt();
        const int saveReg = qBound(1, save["reg"].toInt(1), 3);
        if (saveBsr > 0 && !(saveBsr == bsr && saveReg == reg)) {
            bool cmd29 = rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
            const cacheItem fc = queue->getCache(t.freqFunc, t.receiver);
            const cacheItem mc = queue->getCache(t.modeFunc, t.receiver);
            if (fc.value.isValid() && mc.value.isValid()) {
                const freqt f = fc.value.value<freqt>();
                const modeInfo m = mc.value.value<modeInfo>();
                if (f.Hz > 0 && m.reg != 0xff) {
                    pendingBsrSave.bsr = saveBsr;
                    pendingBsrSave.reg = saveReg;
                    pendingBsrSave.hz = qint64(f.Hz);
                    pendingBsrSave.mode = m.reg;
                    pendingBsrSave.filter = (m.filter > 0 && m.filter != 0xff) ? m.filter : 1;
                    queue->add(priorityImmediate, queueItem(funcBandStackReg,
                               QVariant::fromValue<bandStackType>(bandStackType(uchar(saveBsr), uchar(saveReg))), false, 0));
                }
            }
        }
        // add(), not addUnique(): a bandStackType with freq 0 is the read
        // request; icomcommander skips the post-set read-back for this func.
        queue->add(priorityImmediate, queueItem(funcBandStackReg,
                   QVariant::fromValue<bandStackType>(bandStackType(uchar(bsr), uchar(reg))), false, 0));
    }
    else if (type == "setMode") {
        QString modeName = cmd["value"].toString();
        modeInfo m = stringToMode(modeName);
        if (m.mk != modeUnknown) {
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
            // Preserve the current filter from cache instead of resetting to FIL1
            cacheItem modeCache = operatingModeCache(t);
            if (modeCache.value.isValid()) {
                modeInfo cached = modeCache.value.value<modeInfo>();
                m.filter = cached.filter;
            }
            // An explicit filter rides in the same command: the panel-close
            // restore needs mode + filter as one set, a trailing setFilter
            // would rebuild from the cache before the mode reply lands.
            const int wantFilter = cmd["filter"].toInt(0);
            if (wantFilter >= 1 && wantFilter <= 3) m.filter = wantFilter;
            qCDebug(logWebServer) << "setMode:" << modeName << "mk=" << m.mk << "reg=" << m.reg
                                  << "name=" << m.name << "filter=" << m.filter << "func=" << t.modeFunc;
            queue->addUnique(priorityImmediate, queueItem(t.modeFunc, QVariant::fromValue<modeInfo>(m), false, t.receiver));
        } else {
            qCWarning(logWebServer) << "setMode: unknown mode name:" << modeName;
        }
    }
    else if (type == "selectVFO") {
        QString vfoName = cmd["value"].toString();
        // On cmd29 rigs (IC-7610/785x/9700/905) selecting a VFO means Main/Sub,
        // not A/B. funcSelectVFO in icomcommander maps vfo_t to the right command.
        if (vfoName == "MEM") {
            // Memory mode — the front-panel V/M (bare CI-V 08 / FR2). Leave
            // activeVfoLocal alone so a later switch back to VFO returns here.
            if (rigCaps && rigCaps->commands.contains(funcMemoryMode)) {
                memModeLocal = true;
                queue->addUnique(priorityImmediate, queueItem(funcSelectVFO, QVariant::fromValue<vfo_t>(vfoMem), false));
                requestVfoUpdate();
            }
            return;
        }
        bool wantB = (vfoName == "B");
        vfo_t v;
        if (rigCaps && rigCaps->hasCommand29)
            v = wantB ? vfoSub : vfoMain;
        else
            v = wantB ? vfoB : vfoA;
        // Leaving memory mode on a cmd29 rig needs a real VFO-mode select
        // (bare CI-V 07): Main/Sub select alone does not exit memory mode.
        // On A/B rigs the VFO A/B select (07 00/01) exits it by itself.
        if (rigCaps && rigCaps->hasCommand29
                && (queue->getState().vfoMode == vfoModeMem || queue->getState().vfo == vfoMem)
                && rigCaps->commands.contains(funcVFOModeSelect)) {
            queue->add(priorityImmediate, funcVFOModeSelect, false, 0);
        }
        activeVfoLocal = v;
        activeReceiver = wantB ? 1 : 0;
        memModeLocal = false;
        queue->addUnique(priorityImmediate, queueItem(funcSelectVFO, QVariant::fromValue<vfo_t>(v), false));
        requestVfoUpdate();
    }
    else if (type == "swapVFO") {
        // IC-7300/7100/705/etc use VFO Swap A/B; IC-7610/785x/9700/905 use Swap M/S.
        funcs swapFunc = funcNone;
        if (rigCaps) {
            if (rigCaps->commands.contains(funcVFOSwapAB))
                swapFunc = funcVFOSwapAB;
            else if (rigCaps->commands.contains(funcVFOSwapMS))
                swapFunc = funcVFOSwapMS;
        }
        if (swapFunc != funcNone)
            queue->add(priorityImmediate, swapFunc, false, 0);
        requestVfoUpdate();
    }
    else if (type == "equalizeVFO") {
        funcs eqFunc = funcNone;
        if (rigCaps) {
            if (rigCaps->commands.contains(funcVFOEqualAB))
                eqFunc = funcVFOEqualAB;
            else if (rigCaps->commands.contains(funcVFOEqualMS))
                eqFunc = funcVFOEqualMS;
        }
        if (eqFunc != funcNone)
            queue->add(priorityImmediate, eqFunc, false, 0);
        requestVfoUpdate();
    }
    else if (type == "setPTT") {
        bool on = cmd["value"].toBool();
        // TX lock: one browser transmits at a time. Another browser can
        // neither key over it nor unkey it (its own release after a refused
        // press must not cut the operator off).
        if (txHeldByOther(client)) {
            if (on) txLockRefuses(client, "PTT");
            return;
        }
        if (on && ampWakeRefuses(client, "PTT")) return;
        ++radeUnkeyGen_;             // a delayed RADE unkey must not cut this over
        // YSF (punch list 100). Key: the radio keys as usual and the header
        // goes once it is on the air (Flex interlock, else a short wait).
        // Let go: the voice still queued and the terminator go out first; the
        // unkey follows txFinished (ysfUnkeyNow), as RADE holds it for its EOO.
        if (ysfEnabled && on && ysfReleasing) {
            // Keyed again while the terminator goes out: the radio stays
            // keyed and a new over starts after it (ysfUnkeyNow). The delayed
            // unkey used to drop the radio under the new over.
            ysfRekey = true;
            qInfo() << "Web: YSF / P25 PTT on during the terminator - a new over follows it";
            broadcastYsfStatus();
            return;
        } else if (ysfEnabled && on && !ysfTxOn && !ysfTxStartPending) {
            if (ysfP25 ? !p25Id : reporterCallsign.trimmed().isEmpty()) {
                QJsonObject r;
                r["type"] = "ysfRefused";
                r["reason"] = ysfP25 ? "p25id" : "callsign";
                sendJsonTo(client, r);
                qInfo() << (ysfP25 ? "Web: P25 PTT refused - no radio ID set" : "Web: YSF PTT refused - no station callsign set");
                return;
            }
            ysfTxStartPending = true;
            const bool flex = rigCaps && rigCaps->manufacturer == manufFlexRadio;
            QTimer::singleShot(flex ? 1000 : 200, this, [this]() { ysfStartTx(); });
        } else if (ysfEnabled && !on && ysfTxStartPending && !ysfTxOn) {
            ysfTxStartPending = false;                // let go before the header: plain unkey
        } else if (ysfEnabled && !on && ysfTxOn && !ysfReleasing) {
            ysfReleasing = true;
            ysfReleaseClient = client;
            emit ysfTxEnd();
            if (!ysfReleaseSafety) {
                ysfReleaseSafety = new QTimer(this);
                ysfReleaseSafety->setSingleShot(true);
                connect(ysfReleaseSafety, &QTimer::timeout, this, [this]() {
                    qWarning() << "Web: YSF / P25 terminator not done after 2.5 s - unkeying";
                    emit ysfTxAbort();
                    ysfUnkeyNow();
                });
            }
            ysfReleaseSafety->start(2500);
            qInfo() << "Web: YSF / P25 PTT off - sending the terminator before the unkey";
            broadcastYsfStatus();
            return;
        } else if (ysfEnabled && !on && ysfReleasing) {
            ysfRekey = false;                         // already letting go (a re-key let go too)
            return;
        }
        // On PTT-off with RADE: synthesise an EOO frame carrying the callsign
        // and delay the radio unkey so the OFDM frame plays out before the
        // radio stops transmitting. RadeProcessor::sendEoo() emits txReady;
        // onRadeTxReady routes it through the same USB-or-LAN path as voice
        // frames, so this works for both USB-attached and LAN-attached rigs.
        bool radeUnkey = !on && freedvEnabled && isRadeMode(freedvModeName) && radeProcessor;
        bool hasTxOut  = (usbAudioOutput && txAudioConfigured) || txConverter;
        if (radeUnkey && hasTxOut) {
            setTxHolder(false, client, 0);
            broadcastTxState();
            updateAutoMon();
            QMetaObject::invokeMethod(radeProcessor, "sendEoo", Qt::BlockingQueuedConnection);
            qInfo() << "Web: queued RADE EOO frame, delaying unkey 300ms";
            const quint32 gen = radeUnkeyGen_;
            QTimer::singleShot(300, this, [this, gen]() {
                if (gen != radeUnkeyGen_) return;        // keyed again meanwhile
                queue->add(priorityImmediate, queueItem(funcTransceiverStatus, QVariant::fromValue<bool>(false), false, uchar(0)));
                queue->del(funcALCMeter, 0);
                qInfo() << "Web: RADE delayed unkey sent";
            });
            return;
        }
        // Punch list 53 / 54c: on a Flex, straight to the radio link (fenced,
        // latest wins), never behind the cachingQueue's tick; logged with who.
        const QString who = client ? clientLabel(client) : (extTxWho_.isEmpty() ? QStringLiteral("rigctld") : extTxWho_);
        qInfo().noquote() << "Web: PTT" << (on ? "on" : "off") << "from" << who;
        sendPtt(on, who);
        if (!on && txKind_ == 1) emit flexTx(1, false, QDateTime::currentMSecsSinceEpoch(), who);   // off is off: TUNE too
        // The amp's fast schedule starts with the request, before the radio
        // reports TRANSMITTING, so the first readings are not missed.
        if (on && rfkit_ && ampOwnedByRig_) rfkit_->kickFast();
        setTxHolder(on, client, 0);
        broadcastTxState();
        updateAutoMon();
        // TX meters only while transmitting (the S meter has the fast slot
        // to itself in receive); the rig's own TX status confirms it.
        setTxMeterPolling(on);
    }
    else if (type == "setAfGain") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        if (remoteAf_ >= 0) { remoteAfSet(val); return; }
        queue->addUnique(priorityImmediate, queueItem(funcAfGain, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setRfGain") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        if (voteHolds(funcRfGain, val)) return;
        queue->addUnique(priorityImmediate, queueItem(funcRfGain, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setRfPower") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcRFPower, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setSquelch") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcSquelch, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setMicGain") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(micLevelFunc(), QVariant::fromValue<ushort>(val), false, 0));
        // Punch list 90: on a Flex this level is FlexWeb's own gain on the
        // browser mic (no radio setting holds it), so it is kept per radio
        // and put back when the Flex connects. Not the digital modes' level.
        if (rigCaps && rigCaps->manufacturer == manufFlexRadio && !cmd["temp"].toBool()) {
            QSettings st(QStringLiteral("wfweb"), QStringLiteral("flex"));
            st.setValue(QStringLiteral("MicGain/") + pagePrefsRadioKey(), int(val));
            emit flexSessionMicLevel(val);
        }
    }
    else if (type == "setAttenuator") {
        uchar val = static_cast<uchar>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcAttenuator, QVariant::fromValue<uchar>(val), false, 0));
    }
    else if (type == "setPreamp") {
        uchar val = static_cast<uchar>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcPreamp, QVariant::fromValue<uchar>(val), false, 0));
    }
    else if (type == "setAntenna") {
        // Issue #76: one command carries both the antenna selector and the
        // RX-antenna flag — they travel in a single CI-V 0x12 frame.
        antennaInfo ant;
        ant.antenna = static_cast<quint8>(qBound(0, cmd["antenna"].toInt(), 7));
        ant.rx = cmd["rx"].toBool();
        queue->addUnique(priorityImmediate, queueItem(funcAntenna, QVariant::fromValue<antennaInfo>(ant), false, 0));
    }
    else if (type == "setNoiseBlanker") {
        bool on = cmd["value"].toBool();
        queue->addUnique(priorityImmediate, queueItem(funcNoiseBlanker, QVariant::fromValue<uchar>(on ? 1 : 0), false, 0));
        QTimer::singleShot(200, this, [this]() {
            if (queue) queue->add(priorityImmediate, funcNoiseBlanker, false, 0);
        });
    }
    else if (type == "setNoiseReduction") {
        bool on = cmd["value"].toBool();
        queue->addUnique(priorityImmediate, queueItem(funcNoiseReduction, QVariant::fromValue<uchar>(on ? 1 : 0), false, 0));
        QTimer::singleShot(200, this, [this]() {
            if (queue) queue->add(priorityImmediate, funcNoiseReduction, false, 0);
        });
    }
    else if (type == "setAGC") {
        uchar val = static_cast<uchar>(qBound(0, cmd["value"].toInt(), 255));
        if (voteHolds(funcAGC, val)) return;
        queue->add(priorityImmediate, queueItem(funcAGC, QVariant::fromValue<uchar>(val), false, 0));
    }
    else if (type == "setCompressor") {
        bool on = cmd["value"].toBool();
        queue->add(priorityImmediate, queueItem(funcCompressor, QVariant::fromValue<uchar>(on ? 1 : 0), false, 0));
    }
    else if (type == "getToneCtls") {
        // The TONE panel opened: read what the rig file declares.
        if (!rigCaps) return;
        for (const auto &t : kToneCtls)
            if (rigCaps->commands.contains(t.func))
                queue->add(priorityImmediate, t.func, false, 0);   // once (other priorities repeat)
    }
    else if (type == "setToneCtl") {
        if (!rigCaps) return;
        const QString key = cmd["key"].toString();
        for (const auto &t : kToneCtls) {
            if (key != QLatin1String(t.key) || !rigCaps->commands.contains(t.func)) continue;
            const int hi = t.func == funcSSBTXBandwidth ? 2 : 10;
            const uchar v = static_cast<uchar>(qBound(0, cmd["value"].toInt(), hi));
            const auto c = rigCaps->commands.value(t.func);
            if (v < c.minVal || v > c.maxVal)
                // The commander refuses a value outside the rig file's range
                // without a word (IC-7300.rig once had bass / treble Max=0).
                qWarning().noquote() << QString("Web: %1 = %2 is outside the rig file's range %3-%4 - the radio will not get it")
                    .arg(key).arg(v).arg(c.minVal).arg(c.maxVal);
            queue->addUnique(priorityImmediate, queueItem(t.func, QVariant::fromValue<uchar>(v), false, 0));
            queue->add(priorityImmediate, t.func, false, 0);   // read back: the page shows what the rig took
            break;
        }
    }
    else if (type == "setCompLevel") {
        // CI-V 14 0E, 0-255 (the rig shows 0-10).
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcCompressorLevel, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setAudioCodec") {
        // AUDIO > QUALITY: "opus" or "pcm" for this browser's receive audio.
        const int rate = rigSampleRate ? int(rigSampleRate) : 48000;
        const bool rateOk = rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000;
        const bool opus = cmd["value"].toString() == "opus" && rateOk;
        if (opus) opusClients.insert(client); else opusClients.remove(client);
        QJsonObject r;
        r["type"] = "audioCodec";
        r["value"] = opus ? "opus" : "pcm";
        r["sampleRate"] = rate;
        sendJsonTo(client, r);
    }
    else if (type == "setTxListen") {
        QString mode = cmd["mode"].toString();
        // A guest hears the operator or nothing: ON-AIR would switch the
        // radio's monitor on, which is a change to the radio (punch list 23).
        if (isGuest(client) && mode == "air") mode = "op";
        txListen.insert(client, (mode == "op" || mode == "air") ? mode : QString("off"));
        updateAutoMon();
    }
    else if (type == "setMonitor") {
        bool on = cmd["value"].toBool();
        queue->add(priorityImmediate, queueItem(funcMonitor, QVariant::fromValue<uchar>(on ? 1 : 0), false, 0));
    }
    else if (type == "setMonitorGain") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcMonitorGain, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setTuner") {
        // value: 0=off, 1=on, 2=start tuning
        uchar val = static_cast<uchar>(qBound(0, cmd["value"].toInt(), 2));
        queue->addUnique(priorityImmediate, queueItem(funcTunerStatus, QVariant::fromValue<uchar>(val), false, 0));
        // Query status to trigger cache update
        QTimer::singleShot(200, this, [this]() {
            if (queue) queue->add(priorityImmediate, funcTunerStatus, false, 0);
        });
    }
    else if (type == "setTxMeter") {
        // Which reading the browser's second TX bar is showing. Only Comp/Vd/Id
        // need a poll of their own — SWR and ALC are already polled.
        QString kind = cmd["value"].toString();
        funcs f = (kind == "comp") ? funcCompMeter
                : (kind == "vd")   ? funcVdMeter
                : (kind == "id")   ? funcIdMeter : funcNone;
        if (f != txMeterFunc) {
            txMeterFunc = f;
            applyTxMeterPoll();
        }
    }
    else if (type == "setAutoNotch") {
        bool on = cmd["value"].toBool();
        queue->addUnique(priorityImmediate, queueItem(funcAutoNotch, QVariant::fromValue<uchar>(on ? 1 : 0), false, 0));
        QTimer::singleShot(200, this, [this]() {
            if (queue) queue->add(priorityImmediate, funcAutoNotch, false, 0);
        });
    }
    else if (type == "setFilterWidth") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 10000));
        queue->addUnique(priorityImmediate, queueItem(funcFilterWidth, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setPBTInner") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcPBTInner, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setPBTOuter") {
        ushort val = static_cast<ushort>(qBound(0, cmd["value"].toInt(), 255));
        queue->addUnique(priorityImmediate, queueItem(funcPBTOuter, QVariant::fromValue<ushort>(val), false, 0));
    }
    else if (type == "setFilterShape") {
        int shape = qBound(0, cmd["value"].toInt(), 1);  // 0=sharp, 1=soft
        // Get current filter from mode cache
        int filter = 1;
        vfoCommandType t = queue->getVfoCommand(vfoA, 0, false);
        cacheItem modeCache = operatingModeCache(t);
        if (modeCache.value.isValid()) {
            modeInfo m = modeCache.value.value<modeInfo>();
            filter = qBound(1, (int)m.filter, 3);
        }
        uchar val = uchar(shape + (filter * 10));
        queue->addUnique(priorityImmediate, queueItem(funcFilterShape, QVariant::fromValue<uchar>(val), false, 0));
    }
    else if (type == "setFilter") {
        int filterNum = cmd["value"].toInt();
        if (filterNum >= 1 && filterNum <= 3) {
            // Same targeting as setMode: the filter rides in the mode command,
            // which is the Selected one in VFO mode and the plain 06 in memory
            // mode (the per-VFO caches say nothing there, see operatingModeCache).
            bool cmd29 = rigCaps && rigCaps->hasCommand29;
            uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
            vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
            cacheItem modeCache = operatingModeCache(t);
            if (modeCache.value.isValid()) {
                modeInfo m = modeCache.value.value<modeInfo>();
                m.filter = filterNum;
                queue->addUnique(priorityImmediate, queueItem(t.modeFunc, QVariant::fromValue<modeInfo>(m), false, t.receiver));
                // Width and shape are stored per filter; re-read both so the
                // FILTER window shows the new filter's values.
                bool hasShape = rigCaps && rigCaps->commands.contains(funcFilterShape);
                QTimer::singleShot(200, this, [this, hasShape]() {
                    if (!queue) return;
                    queue->add(priorityImmediate, funcFilterWidth, false, 0);
                    if (hasShape) queue->add(priorityImmediate, funcFilterShape, false, 0);
                });
            }
        }
    }
    else if (type == "setSplit") {
        bool on = cmd["value"].toBool();
        bool supported = rigCaps && rigCaps->commands.contains(funcSplitStatus);
        qCInfo(logWebServer) << "setSplit:" << on << "supported=" << supported
                             << "hasCmd29=" << (rigCaps && rigCaps->hasCommand29);
        if (supported) {
            queue->addUnique(priorityImmediate, queueItem(funcSplitStatus, QVariant::fromValue<uchar>(on ? 1 : 0), false, 0));
        }
    }
    else if (type == "setDuplex") {
        // Repeater shift direction. Shares CI-V 0x0F with split, so it is sent
        // as a duplexMode_t (the encoder appends the raw sub-command byte)
        // rather than the uchar setSplit uses.
        duplexMode_t dm = duplexModeFromName(cmd["value"].toString());
        bool supported = rigCaps && rigCaps->commands.contains(funcSendFreqOffset);
        qCInfo(logWebServer) << "setDuplex:" << cmd["value"].toString() << "supported=" << supported;
        if (supported) {
            queue->addUnique(priorityImmediate, queueItem(funcSplitStatus, QVariant::fromValue<duplexMode_t>(dm), false, 0));
            // The rig echoes 0x0F back through the periodic poll, but push the
            // new direction now so the tile doesn't lag a poll interval.
            queue->receiveValue(funcDuplexMode, QVariant::fromValue<duplexMode_t>(dm), 0);
        }
    }
    else if (type == "setToneMode") {
        if (!queue || !rigCaps || !toneCommandsAvailable()) return;
        applyToneMode(toneModeFromName(cmd["value"].toString()));
    }
    else if (type == "setToneFreq" || type == "setTsqlFreq") {
        if (!queue || !rigCaps) return;
        funcs f = (type == "setToneFreq") ? funcToneFreq : funcTSQLFreq;
        if (!rigCaps->commands.contains(f)) return;
        toneInfo t;
        if (!findToneByReg(rigCaps->ctcss, static_cast<ushort>(cmd["value"].toInt()), &t)) {
            qCWarning(logWebServer) << type << "unknown tone" << cmd["value"].toInt();
            return;
        }
        queue->addUnique(priorityImmediate, queueItem(f, QVariant::fromValue<toneInfo>(t), false, 0));
        queue->receiveValue(f, QVariant::fromValue<toneInfo>(t), 0);
    }
    else if (type == "setDtcsCode") {
        if (!queue || !rigCaps || !rigCaps->commands.contains(funcDTCSCode)) return;
        toneInfo t;
        if (!findToneByReg(rigCaps->dtcs, static_cast<ushort>(cmd["value"].toInt()), &t)) {
            qCWarning(logWebServer) << "setDtcsCode: unknown code" << cmd["value"].toInt();
            return;
        }
        // Polarity is one field on the wire: bit 1 inverts TX, bit 0 inverts RX.
        int pol = cmd["polarity"].toInt();
        t.tinv = (pol & 2) != 0;
        t.rinv = (pol & 1) != 0;
        queue->addUnique(priorityImmediate, queueItem(funcDTCSCode, QVariant::fromValue<toneInfo>(t), false, 0));
        queue->receiveValue(funcDTCSCode, QVariant::fromValue<toneInfo>(t), 0);
    }
    else if (type == "setDuplexOffset") {
        // Offset in Hz. The rig takes 3 BCD bytes from the 100 Hz digit up,
        // so anything finer than 100 Hz cannot be represented.
        freqt off;
        off.Hz = static_cast<quint64>(qBound(0.0, cmd["value"].toDouble(), 99999900.0)) / 100 * 100;
        off.MHzDouble = off.Hz / 1000000.0;
        if (rigCaps && rigCaps->commands.contains(funcSendFreqOffset)) {
            queue->addUnique(priorityImmediate, queueItem(funcSendFreqOffset, QVariant::fromValue<freqt>(off), false, 0));
            queue->receiveValue(funcReadFreqOffset, QVariant::fromValue<freqt>(off), 0);
        }
    }
    else if (type == "setSpan") {
        int idx = cmd["value"].toInt();
        if (rigCaps && idx >= 0 && idx < (int)rigCaps->scopeCenterSpans.size()) {
            centerSpanData span = rigCaps->scopeCenterSpans.at(idx);
            queue->addUnique(priorityImmediate, queueItem(funcScopeSpan, QVariant::fromValue<centerSpanData>(span), false, 0));
        }
    }
    else if (type == "setScopeRef") {
        // Scope reference level in tenths of a dB (-200..+200). The browser
        // renders the REF shift itself (the streamed wave data doesn't move
        // with it); this mirrors the value to the rig so its screen matches.
        // The Icom encoder takes an int in tenths: 25 -> BCD 02 50 -> +2.5 dB.
        int tenths = qBound(-200, cmd["value"].toInt(), 200);
        if (rigCaps && rigCaps->commands.contains(funcScopeRef))
            queue->addUnique(priorityImmediate, queueItem(funcScopeRef, QVariant::fromValue<int>(tenths), false, 0));
    }
    else if (type == "setScopeSpeed") {
        // Scope sweep speed (0x27 0x1A): 0 = FAST, 1 = MID, 2 = SLOW. The
        // browser scrolls its own waterfall at the matching rows-per-sweep.
        uchar speed = static_cast<uchar>(qBound(0, cmd["value"].toInt(), 2));
        if (rigCaps && rigCaps->commands.contains(funcScopeSpeed))
            queue->addUnique(priorityImmediate, queueItem(funcScopeSpeed, QVariant::fromValue<uchar>(speed), false, 0));
    }
    else if (type == "setScopeMode") {
        // Scope mode (0x27 0x14): 0 = Center, 1 = Fixed, 2 = Scroll-C,
        // 3 = Scroll-F. The browser draws whichever the rig reports (the mode
        // rides in every spectrum frame) and re-commands its last pick on
        // connect, so nothing forces Center any more (issue #113).
        uchar mode = static_cast<uchar>(qBound(0, cmd["value"].toInt(), 3));
        if (rigCaps && rigCaps->commands.contains(funcScopeMode))
            queue->addUnique(priorityImmediate, queueItem(funcScopeMode, QVariant::fromValue<uchar>(mode), false, 0));
    }
    else if (type == "setScopeEdges") {
        // Fixed-mode window, lower/upper in Hz (issue #113). Written into edge
        // set 3 of the frequency range that holds it (0x27 0x1E), leaving sets
        // 1 and 2 as the operator set them on the rig, then that set is
        // selected (0x27 0x16). Rigs without a range table in their rig file
        // don't get here: rigInfo reports scopeFixedEdges=false.
        quint64 lower = static_cast<quint64>(cmd["lower"].toDouble());
        quint64 upper = static_cast<quint64>(cmd["upper"].toDouble());
        if (rigCaps && upper > lower && rigCaps->commands.contains(funcScopeFixedEdgeFreq) && rigCaps->commands.contains(funcScopeEdge)) {
            scopeEdgeSetting e;
            for (const genericType &r : rigCaps->scopeEdgeRanges) {
                if (lower >= r.minFreq && upper <= r.maxFreq) { e.range = r.num; break; }
            }
            if (e.range) {
                e.edge = 3;
                e.lower = lower;
                e.upper = upper;
                queue->addUnique(priorityImmediate, queueItem(funcScopeFixedEdgeFreq, QVariant::fromValue<scopeEdgeSetting>(e), false, 0));
                queue->addUnique(priorityImmediate, queueItem(funcScopeEdge, QVariant::fromValue<uchar>(e.edge), false, 0));
            } else {
                qCInfo(logWebServer) << "setScopeEdges: no fixed-edge range holds" << lower << "-" << upper << "Hz";
            }
        }
    }
    else if (type == "enableAudio") {
        bool enable = cmd["value"].toBool();
        if (enable) {
            if (audioConfigured) {
                audioClients.insert(client);
                scheduleClientsBroadcast();
                qInfo() << "Web: Audio enabled for client" << client->peerAddress().toString();
                QJsonObject resp;
                resp["type"] = "audioStatus";
                resp["enabled"] = true;
                resp["sampleRate"] = (int)rigSampleRate;
                sendJsonTo(client, resp);
            } else {
                QJsonObject resp;
                resp["type"] = "audioStatus";
                resp["enabled"] = false;
                resp["reason"] = "Audio not available (USB rig or not configured)";
                sendJsonTo(client, resp);
            }
        } else {
            audioClients.remove(client);
            scheduleClientsBroadcast();
            qInfo() << "Web: Audio disabled for client" << client->peerAddress().toString();
            QJsonObject resp;
            resp["type"] = "audioStatus";
            resp["enabled"] = false;
            sendJsonTo(client, resp);
        }
    }
    else if (type == "enableMic") {
        bool enable = cmd["value"].toBool();
        if (enable) {
            // Save current DATA MOD OFF setting and switch it to the input that
            // matches our audio transport. LAN-attached rigs carry mic audio over
            // the Icom UDP audio stream, so their DATA MOD OFF must be "LAN";
            // USB-attached rigs use "USB". Forcing USB on a LAN rig (e.g. IC-7610,
            // IC-7300 MK2, IC-9700) keys the radio with no modulation. (issue #72)
            // Save the baseline once per mic session.  TUNE and the FT8/JS8
            // TX path send enableMic unconditionally, so a second enable can
            // arrive while the mic is already on; by then the periodic poll
            // has refreshed the cache to the input we switched to, and saving
            // that would make the later restore leave the rig on USB/LAN (#95).
            if (!dataOffModSaved) {
                cacheItem cache = queue->getCache(funcDATAOffMod, 0);
                if (cache.value.isValid()) {
                    savedDataOffMod = cache.value.value<rigInput>();
                    dataOffModSaved = true;
                }
            }
            // Reset the LAN mic-session state so each session coalesces and
            // logs afresh.
            micLanTxLogged = false;
            micLanTxBuffer.clear();
            // Pick the mod input from rig capabilities: LAN when LAN-connected,
            // otherwise USB (shared with the packet TX path).
            rigInput modInput;
            if (pickDataModInput(modInput)) {
                queue->addUnique(priorityImmediate, queueItem(funcDATAOffMod, QVariant::fromValue<rigInput>(modInput), false, 0));
                qInfo() << "Web: Set DATA MOD OFF to" << modInput.name << "for web mic";
            } else {
                qInfo() << "Web: No suitable mod input found in rig capabilities";
            }
            micActiveClient = client;
            // TUNE and the FT8/JS8 TX path repeat enableMic without a
            // device while the mic is already on; only a real mic start
            // names one, and only that resets the session diagnostics.
            if (cmd.contains("device")) {
                micDeviceLabel = cmd["device"].toString();
                micStatBytes = 0;
                micStatPeak = 0;
                micStatLastLogMs = QDateTime::currentMSecsSinceEpoch();
                const QString from = cmd["autoSwitchedFrom"].toString();
                qInfo().noquote() << "Web: browser mic device:" << micDeviceLabel
                        << (from.isEmpty() ? QString()
                                           : QStringLiteral("(browser default was the rig codec %1, switched automatically)").arg(from))
                        << "(rig capture device:" << rigCaptureDeviceName << ")";
                if (labelIsRigCapture(micDeviceLabel, rigCaptureDeviceName)) {
                    const QString why = QStringLiteral("The browser is capturing the radio's own USB audio codec (")
                            + micDeviceLabel
                            + QStringLiteral("): that is the receiver audio, not a microphone, so the transmission "
                                             "will be silent. Choose another input device in the browser's "
                                             "microphone settings.");
                    qWarning().noquote() << "Web:" << why;
                    QJsonObject warn;
                    warn["type"] = "micWarning";
                    warn["message"] = why;
                    sendJsonTo(client, warn);
                }
            }
            if (usbAudioOutput) {
                // Stop any previous session cleanly, then arm the pre-buffer.
                // ALSA will be started only once the pre-buffer is full, so it
                // never begins with an empty buffer and races the drain rate.
                if (usbAudioOutput->state() != QAudio::StoppedState)
                    usbAudioOutput->stop();
                usbAudioOutputDevice = nullptr;
                usbTxReset();
                preTxBuffer.clear();
                preTxBuffering = true;
                // Reset FreeDV TX state so onFreeDVTxReady() will restart ALSA
                freedvTxBuffer.clear();
                freedvTxActive = false;
                if (freedvTxDrainTimer) freedvTxDrainTimer->stop();
            }
        } else {
            // Restore previous DATA MOD OFF setting
            if (dataOffModSaved && queue) {
                queue->addUnique(priorityImmediate, queueItem(funcDATAOffMod, QVariant::fromValue<rigInput>(savedDataOffMod), false, 0));
                qInfo() << "Web: Restored DATA MOD OFF setting";
            }
            dataOffModSaved = false;
            micStatsLog("session end");
            micDeviceLabel.clear();
            micActiveClient = nullptr;
            preTxBuffering = false;
            preTxBuffer.clear();
            freedvTxBuffer.clear();
            freedvTxActive = false;
            if (freedvTxDrainTimer) freedvTxDrainTimer->stop();
            txAudioActive = false;
            micLanTxBuffer.clear();
            usbTxReset();
            if (usbAudioOutput) {
                usbAudioOutput->stop();
                usbAudioOutputDevice = nullptr;
            }
        }
    }
    else if (type == "getStatus") {
        sendCurrentState(client);
    }
    else if (type == "sendCW") {
        QString text = cmd["text"].toString();
        if (!text.isEmpty()) {
            if (txLockRefuses(client, "CW")) return;
            queue->add(priorityImmediate, queueItem(funcSendCW, QVariant::fromValue<QString>(text)));
            qCDebug(logWebServer) << "sendCW:" << text;
        }
    }
    else if (type == "setCWSpeed") {
        ushort wpm = static_cast<ushort>(qBound(6, cmd["wpm"].toInt(), 48));
        queue->add(priorityImmediate, queueItem(funcKeySpeed, QVariant::fromValue<ushort>(wpm), false, 0));
        qCDebug(logWebServer) << "setCWSpeed:" << wpm << "WPM";
    }
    else if (type.startsWith("amp") && type != "ampState" && !ampOwnedByRig_ && !isAmpOnly(client)) {
        // Punch list 93: the radio page has no amp on a radio that does not
        // own it (the panel is hidden there); the /amp page still has it.
        return;
    }
    else if (type.startsWith("tuner") && !tunerOwnedByRig_ && !isAmpOnly(client)) {
        return;     // the same for the MFJ-998 (the /tuner page still has it)
    }
    else if (type.startsWith("amp") && type != "ampState" && !ampControlAllowed(client)) {
        // Amp controls are refused, not just hidden on the page: anyone who
        // can open the page could otherwise switch a kilowatt amplifier.
        return;
    }
    else if (type == "ampOperate") {
        // RF-KIT: OPERATE / STANDBY. The panel repaints from the amplifier's
        // reply, never from this request.
        ampCmdClient_ = client;   // punch list 50: a refusal goes back here
        if (cmd["value"].toBool() && ampKeyedRefuses(client, "OPERATE")) return;   // STANDBY always works
        if (rfkit_) rfkit_->setOperate(cmd["value"].toBool());
    }
    else if (type == "ampTune") {
        // Asks the amplifier's own autotune to start (modified servers only;
        // the connection refuses otherwise). It tunes only while a tune
        // carrier is on the air; nothing here keys the radio.
        ampCmdClient_ = client;
        if (rfkit_) rfkit_->startTune();
    }
    else if (type == "ampAntenna") {
        // Internal antennas 1-4 only; the connection refuses anything else.
        ampCmdClient_ = client;
        if (ampKeyedRefuses(client, "ANTENNA")) return;
        if (rfkit_) {
            AetherSDR::Rfkit::Antenna a;
            a.type = AetherSDR::Rfkit::AntennaType::Internal;
            a.number = cmd["value"].toInt();
            rfkit_->selectAntenna(a);
        }
    }
    else if (type == "tunerTune") {
        // MFJ-998: one tune request (FE FE 06 01 01 00 F8 FD). Same rules as
        // the amp controls (signed in, nobody else transmitting); the
        // connection also refuses unless enabled, RF is on the line and the
        // tuner is not already tuning. Nothing here keys the radio.
        if (!ampControlAllowed(client)) return;
        QString reason = QStringLiteral("offline");
        if (!mfj_ || !mfjCall(mfj_, [&]() { return mfj_->requestTune(&reason); })) {
            QJsonObject r;
            r["type"] = "tunerRefused";
            r["reason"] = reason;
            sendJsonTo(client, r);
        }
    }
    else if (type == "tunerControl") {
        // MFJ-998 writes ([Tuner] Mfj998AllowControl): {action, value}.
        // action: lUp, lDown, cUp, cDown (the tuner's own steps, 03 / 02, no
        // RF needed), antenna (1/2), ampRelay (bool), mode ("auto"/"semi"),
        // store, cSide (04 00: the capacitor side relay, transmitter <-> antenna),
        // bypass and restore (the tuner's own toggle, 05 01, once, with a
        // snapshot check; [Tuner] RelayStepRestore keeps the older 05 00 /
        // step-up pair). No set C / set L: with no RF
        // the 998 echoes them without carrying them out. The connection
        // refuses the rest with RF on the line, while transmitting or tuning
        // (L / C steps on the air at 20 W or less).
        if (!ampControlAllowed(client)) return;
        const QString action = cmd["action"].toString();
        const QJsonValue v = cmd["value"];
        using C = Mfj998::Control;
        C c = C::CUp;
        int value = 0;
        bool known = true;
        if (action == "cUp") c = C::CUp;
        else if (action == "cDown") c = C::CDown;
        else if (action == "lUp") c = C::LUp;
        else if (action == "lDown") c = C::LDown;
        else if (action == "antenna") { c = C::Antenna; value = v.toInt(); }
        else if (action == "ampRelay") { c = C::AmpRelay; value = v.toBool() ? 1 : 0; }
        else if (action == "mode") { c = C::TuningMode; value = v.toString() == "semi" ? 1 : v.toString() == "auto" ? 0 : -1; }
        else if (action == "store") c = C::StoreMemory;
        else if (action == "bypass") c = C::Bypass;
        else if (action == "cSide") c = C::CSideToggle;      // 04 00, receive only
        else if (action != "restore") known = false;
        QString reason = known ? QStringLiteral("offline") : QStringLiteral("range");
        const bool sent = known && mfj_ && mfjCall(mfj_, [&]() {
            return action == "restore" ? mfj_->requestRestore(&reason) : mfj_->requestControl(c, value, &reason);
        });
        if (!sent) {
            QJsonObject r;
            r["type"] = "tunerRefused";
            r["reason"] = reason;
            sendJsonTo(client, r);
        }
    }
    else if (type == "tunerBypassOnLeave") {
        // {on}: bypass the tuner once the last operator has left (updateTunerLeave).
        if (!ampControlAllowed(client)) return;
        tunerBypassOnLeave_ = cmd["on"].toBool();
        QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).setValue(QStringLiteral("BypassOnLeave"), tunerBypassOnLeave_);
        qCInfo(logWebServer).noquote() << "MFJ-998: bypass on disconnect" << (cmd["on"].toBool() ? "ON" : "OFF") << "by" << clientLabel(client);
        if (!tunerJson_.isEmpty()) publishTuner(tunerJson_);
    }
    else if (type == "tunerQuietOnAir") {
        // {on}: no tuner reads while transmitting (a tick box, to compare).
        if (!ampControlAllowed(client)) return;
        tunerQuietOnAir_ = cmd["on"].toBool();
        QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).setValue(QStringLiteral("QuietOnAir"), tunerQuietOnAir_);
        if (mfj_) mfjPost(mfj_, [m = mfj_, on = tunerQuietOnAir_]() { m->setQuietOnAir(on); });
        qCInfo(logWebServer).noquote() << "MFJ-998: tuner reads while transmitting"
                                       << (tunerQuietOnAir_ ? "OFF" : "ON") << "by" << clientLabel(client);
        if (!tunerJson_.isEmpty()) publishTuner(tunerJson_);
    }
    else if (type == "tunerCable") {
        // {serial}: the operator's CONNECT for the cable in the radio's USB
        // port the tuner is on - the go-ahead to set that cable up. An
        // empty serial lets it go (its settings are left as they are).
        if (!ampControlAllowed(client) || !tunerViaRadio_) return;
        const QString serial = cmd["serial"].toString();
        if (!serial.isEmpty() && !usbCables_.contains(serial)) return;
        tunerCable_ = serial;
        tunerCableGo_ = !serial.isEmpty();
        tunerCableWant_.clear();
        QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).setValue(QStringLiteral("RadioCable"), serial);
        qCInfo(logWebServer).noquote() << "MFJ-998:" << (serial.isEmpty() ? "USB cable let go" : "USB cable chosen") << "by" << clientLabel(client);
        tunerCableStep();
    }
    else if (type == "tunerTelemetry" || type == "tunerDiag") {
        // MFJ-998 power-telemetry comparison: tunerTelemetry {config: "0002" /
        // "1001" / "3005"} (the three settings tested on the tuner; anything
        // else is refused), tunerDiag {on}: raw records logged against the
        // RF-KIT, no smoothing on the page; remembered across restarts.
        if (!ampControlAllowed(client)) return;
        QString reason = QStringLiteral("offline");
        bool ok = false;
        if (mfj_ && type == "tunerDiag") {
            const bool on = cmd["on"].toBool();
            mfjPost(mfj_, [m = mfj_, on]() { m->setDiagnostic(on); });
            QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).setValue(QStringLiteral("Diag"), cmd["on"].toBool());
            ok = true;
        }
        else if (mfj_) {
            bool num = false;
            const int config = cmd["config"].toString().toInt(&num, 16);
            ok = num && mfjCall(mfj_, [&]() { return mfj_->requestTelemetry(config, &reason); });
            if (!num) reason = QStringLiteral("untested");
        }
        if (!ok) {
            QJsonObject r;
            r["type"] = "tunerRefused";
            r["reason"] = reason;
            sendJsonTo(client, r);
        }
    }
    else if (type == "ampErrorReset") {
        // Only while the amp reports a fault (RESET is red then).
        ampCmdClient_ = client;
        if (ampKeyedRefuses(client, "RESET")) return;
        if (rfkit_ && ampFault_) rfkit_->resetError();
    }
    else if (type == "stopCW") {
        // Send empty string to stop CW transmission
        queue->add(priorityImmediate, queueItem(funcSendCW, QVariant::fromValue<QString>(QString())));
        qCDebug(logWebServer) << "stopCW";
    }
    else if (type == "setPower") {
        bool on = cmd["value"].toBool();
        if (on) {
            emit requestPowerOn();
        } else {
            emit requestPowerOff();
        }
    }
    else if (type == "timePing") {
        // Browser clock sync: echo its send time with ours (NTP-corrected).
        QJsonObject p = timeStatusJson();
        p["type"] = "timePong";
        p["t0"] = cmd["t0"];
        p["ts"] = double(QDateTime::currentMSecsSinceEpoch() + ntpOffsetMs);
        sendJsonTo(client, p);
    }
    else if (type == "flexMemory") {
        // MEMORIES applet: {cmd:'flexMemory', action, id, name?, group?}.
        QJsonObject fields;
        if (cmd.contains("name")) fields["name"] = cmd["name"].toString();
        if (cmd.contains("group")) fields["group"] = cmd["group"].toString();
        emit flexMemorySet(cmd["action"].toString(), cmd["id"].toInt(), fields);
    }
    else if (type == "flexDsp") {
        // FUNC > EQ / PROC on a Flex: {cmd:'flexDsp', key, index, value}.
        const QString key = cmd["key"].toString();
        if (key == "tune") {
            // The TUNE carrier keys the radio: same TX lock as PTT.
            const bool on = cmd["value"].toInt() != 0;
            if (txHeldByOther(client)) {
                if (on) txLockRefuses(client, "TUNE");
                return;
            }
            if (on && ampWakeRefuses(client, "TUNE")) return;
            setTxHolder(on, client, 1);
            if (on && rfkit_ && ampOwnedByRig_) rfkit_->kickFast();
            broadcastTxState();
            // Punch list 53 / 54c: the TUNE carrier takes the same fenced lane as PTT.
            const QString who = clientLabel(client);
            qInfo().noquote() << "Web: TUNE" << (on ? "on" : "off") << "from" << who;
            emit flexTx(1, on, QDateTime::currentMSecsSinceEpoch(), who);
        } else {
            emit flexDspSet(key, cmd["index"].toInt(), cmd["value"].toInt());
        }
    }
    else if (type == "setTxLimit") {
        // The longest over in seconds, for every source; 0 = no limit.
        txLimitSecs_ = qBound(0, cmd["secs"].toInt(600), 3600);
        if (txLimitSecs_ > 0 && txLimitSecs_ < 30) txLimitSecs_ = 30;
        QSettings("wfweb", "transmit").setValue("LimitSecs", txLimitSecs_);
        txWarned_ = false;
        qInfo().noquote() << "Web: transmit time limit" << txLimitSecs_ << "s, set by" << clientLabel(client);
        QJsonObject o;
        o["type"] = "txLimitSet";
        o["secs"] = txLimitSecs_;
        sendJsonToAll(o);
    }
    else if (type == "disconnectLan") {
        if (txLockRefuses(client, "DISCONNECT")) return;
        if (txHeld()) unkeyNow("DISCONNECT");
        releaseRig("rig released");
    }
    else if (type == "setPagePrefs") {
        // Punch list 76: {radio: {key: value|null}, user: {...}} from the
        // page's localStorage writes (debounced there). Guests keep theirs.
        if (!client || isGuest(client)) return;
        QSettings st(QStringLiteral("wfweb"), QStringLiteral("pageprefs"));
        const QString base = QStringLiteral("u/") + pagePrefsUser(client) + QLatin1Char('/');
        const struct { const char *scope; QString group; } scopes[] = {
            { "radio", base + QStringLiteral("radio/") + pagePrefsRadioKey() + QLatin1Char('/') },
            { "user",  base + QStringLiteral("all/") },
        };
        int n = 0;
        for (const auto &sc : scopes) {
            const QJsonObject kv = cmd[QLatin1String(sc.scope)].toObject();
            for (auto it = kv.begin(); it != kv.end(); ++it) {
                const QString key = it.key();
                if (key.isEmpty() || key.size() > 64 || key.contains(QLatin1Char('/'))) continue;
                if (it.value().isNull()) st.remove(sc.group + key);
                else st.setValue(sc.group + key, it.value().toString().left(8192));
                n++;
            }
        }
        st.sync();
        Q_UNUSED(n);
    }
    else if (type == "leaveSession") {
        // The page's DISCONNECT: this browser leaves and the radio is
        // released now (punch list 87: a radio nobody uses must not stay
        // held by the server), also with this user's other browsers on -
        // they get radioReleased and their power-off screen (Connect LAN,
        // RADIO). Not when another signed-in user is on (punch list 87b:
        // one user's DISCONNECT never takes the radio from another), not by
        // a guest, and not while another browser is transmitting.
        int others = 0;
        QSet<QString> otherUsers;
        const QString me = client ? wsUser.value(client) : QString();
        for (QWebSocket *c : wsClients) {
            if (c == client || isGuest(c) || isAmpOnly(c) || c->state() != QAbstractSocket::ConnectedState) continue;
            others++;
            if (wsUser.value(c) != me) otherUsers.insert(wsUser.value(c));
        }
        QWebSocket *keyer = (pttClient && pttClient != client) ? pttClient : nullptr;
        const bool guest = client && isGuest(client);
        const bool release = lanConnected && !keyer && !guest && otherUsers.isEmpty();
        const QString who = client ? clientLabel(client) : QStringLiteral("?");
        qInfo().noquote() << QString("Web: DISCONNECT by %1 - %2").arg(who,
            release ? (others ? QString("releasing the radio (%1 other browser%2 on)").arg(others).arg(others > 1 ? "s" : "")
                              : QStringLiteral("releasing the radio"))
                    : !lanConnected ? QStringLiteral("the radio is not connected")
                    : keyer ? QString("%1 is transmitting, the radio stays").arg(clientLabel(keyer))
                    : guest ? QStringLiteral("a guest, the radio stays")
                            : QString("the radio stays with %1").arg(QStringList(otherUsers.values()).join(QStringLiteral(", "))));
        QJsonObject r;
        r["type"] = "leaveResult";
        r["released"] = release;
        r["others"] = others;
        if (keyer && lanConnected) r["keyedBy"] = clientLabel(keyer);
        if (!otherUsers.isEmpty() && lanConnected) r["otherUsers"] = QStringList(otherUsers.values()).join(QStringLiteral(", "));
        if (client) sendJsonTo(client, r);
        if (release) {
            QJsonObject n;
            n["type"] = "radioReleased";
            n["by"] = who;
            for (QWebSocket *c : wsClients)
                if (c != client) sendJsonTo(c, n);
            tunerReleased_ = true;
            updateTunerLeave();
            if (tunerBypassBeforeRigGoes()) {
                qInfo() << "Web: keeping the radio until the tuner is bypassed";
                tunerReleaseWaits_ = 0;
                QTimer::singleShot(250, this, &webServer::releaseRigAfterTuner);
            } else releaseRig("rig released");
        }
    }
    else if (type == "hb") {
        // The page's once-a-second "still here" (see wsHeartbeat in index.html):
        // after a Wi-Fi roam the network learns the browser's new access point
        // only from traffic the browser sends. Nothing to do.
    }
    else if (type == "wantRadio") {
        // CLICK TO START on a page that landed in standby: now it is a radio page.
        if (standby_.remove(client)) {
            qInfo().noquote() << "Web: start pressed by" << clientLabel(client);
            onDemandBrowserArrived();
            updateTunerLeave();
            scheduleClientsBroadcast();   // the start pages show who is on the radio
        }
    }
    else if (type == "reconnectLan") {
        releaseRigFlush();
        emit requestLanReconnect();
    }
    else {
        handleCommandMore(client, type, cmd);
    }
}

// The rest of handleCommand's chain. In two parts because MSVC counts every
// "else if" as one more nested block and gives up at 128 (C1061); a new
// command goes in either.
void webServer::handleCommandMore(QWebSocket *client, const QString &type, const QJsonObject &cmd)
{
    if (type == "getRemoteRx") {
        sendJsonTo(client, remoteRxJson());
    }
    else if (type == "remoteRxSelect") {     // punch list 103 (not for guests: not in guestAllowed)
        selectRemoteRx(cmd["id"].toString(), client);
    }
    else if (type == "remoteRxMuteTx") {
        remoteMuteTx_ = cmd["value"].toBool(true);
        QSettings("wfweb", "receivers").setValue("MuteTx", remoteMuteTx_);
        broadcastRemoteRx();
    }
    else if (type == "remoteVoteMember") {   // receiver voting: who votes (not for guests)
        const QString id = cmd["id"].toString();
        const bool on = cmd["on"].toBool();
        QSettings st("wfweb", "receivers");
        if (id == "radio") {
            st.setValue("Vote/Radio", on);
        } else {
            RemoteRx::Receiver r;
            if (!readReceiver(id, r)) return;
            QStringList ids = st.value("Vote/Members").toStringList();
            ids.removeAll(id);
            if (on) {
                if (ids.size() >= 4) {
                    QJsonObject e;
                    e["type"] = "remoteRxRefused";
                    e["text"] = "Four remote receivers at most";
                    sendJsonTo(client, e);
                    return;
                }
                ids.append(id);
            }
            st.setValue("Vote/Members", ids);
        }
        st.sync();
        qCInfo(logWebServer).noquote() << "Remote RX: vote member" << id << (on ? "on" : "off") << "by" << clientLabel(client);
        voteMembersChanged(client);
        broadcastRemoteRx();
    }
    else if (type == "remoteVoteHold") {     // a page's digital mode (FT8, JS8, SSTV, packet): hold the vote (not for guests)
        if (!client) return;
        if (cmd["on"].toBool()) voteHoldClients_.insert(client);
        else voteHoldClients_.remove(client);
        voteHoldUpdate();
        flexFlatCheck(true);                 // and nothing shapes its audio in a Flex
    }
    else if (type == "remoteVoteLock") {     // keep one receiver ("" = vote)
        voteLockId_ = cmd["id"].toString().left(40);
        if (voter_) {
            int lock = -1;
            for (int i = 0; i < voteMembers_.size(); ++i)
                if (voteMembers_[i].id == voteLockId_) lock = i;
            voter_->setLock(lock);
        }
        broadcastRemoteRx();
        broadcastVote();
    }
    else if (type == "remoteVoteSet") {      // DECIDE / HOLD, seconds; MATCH
        QSettings st("wfweb", "receivers");
        if (cmd.contains("match")) st.setValue("Vote/Match", cmd["match"].toBool());
        if (cmd.contains("decide")) st.setValue("Vote/Decide", qBound(0.4, cmd["decide"].toDouble(), 3.0));
        if (cmd.contains("hold")) st.setValue("Vote/Hold", qBound(0.3, cmd["hold"].toDouble(), 3.0));
        if (cmd.contains("good")) st.setValue("Vote/GoodDb", qBound(0.0, cmd["good"].toDouble(), 30.0));
        st.sync();
        if (voter_) {
            RxVoter::Settings vs = voter_->settings();
            vs.decideS = st.value("Vote/Decide", 1.0).toDouble();
            vs.holdS = st.value("Vote/Hold", 1.2).toDouble();
            vs.match = st.value("Vote/Match", true).toBool();
            vs.goodDb = voteGoodDb(st);
            voter_->setSettings(vs);
        }
        broadcastRemoteRx();
    }
    else if (type == "remoteRxProbe" || type == "remoteRxAdd" || type == "remoteRxRemove" || type == "remoteRxMove") {
        // The station's list: an admin's, or anyone's while login is off.
        if (webAuth::hasUsers() && !isAdmin(client)) {
            QJsonObject e;
            e["type"] = "remoteRxRefused";
            e["text"] = "Only an admin can change the receiver list";
            sendJsonTo(client, e);
            return;
        }
        if (type == "remoteRxProbe") {
            static QNetworkAccessManager *nam = nullptr;
            if (!nam) nam = new QNetworkAccessManager(this);
            QPointer<QWebSocket> who(client);
            const QString url = cmd["url"].toString().left(512);
            RemoteRx::probe(nam, url, this, [this, who](QJsonObject r) {
                r["type"] = "remoteRxProbe";
                if (who && wsClients.contains(who)) sendJsonTo(who, r);
            });
            return;
        }
        QList<RemoteRx::Receiver> list = readAllReceivers();
        if (type == "remoteRxAdd") {
            RemoteRx::Receiver r;
            const QList<RemoteRxProto::Link> ls = RemoteRxProto::parseLinks(cmd["url"].toString().left(512));
            const RemoteRxProto::Link &l = ls.first();
            const QString kind = cmd["kind"].toString();
            if (!l.ok || (kind != "kiwi" && kind != "web888" && kind != "uber")) return;
            r.id = QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
            r.url = RemoteRxProto::linksText(ls);   // several: one site's pool
            r.kind = kind;
            r.name = cmd["name"].toString().trimmed().left(40);
            if (r.name.isEmpty()) r.name = l.host;
            r.password = cmd["password"].toString().left(256);
            list.append(r);
            qCInfo(logWebServer).noquote() << "Remote RX: added" << r.name << r.kind << r.url << "by" << clientLabel(client);
        } else if (type == "remoteRxMove") {
            // One place left (by -1) or right (by 1) in the list.
            const QString id = cmd["id"].toString();
            const int by = cmd["by"].toInt() < 0 ? -1 : 1;
            for (int i = 0; i < list.size(); ++i)
                if (list[i].id == id) {
                    const int j = i + by;
                    if (j < 0 || j >= list.size()) return;
                    list.swapItemsAt(i, j);
                    break;
                }
        } else {
            const QString id = cmd["id"].toString();
            if (id == remoteRxId_) selectRemoteRx(QString(), client);
            {   // out of the vote too
                QSettings st("wfweb", "receivers");
                QStringList ids = st.value("Vote/Members").toStringList();
                if (ids.removeAll(id)) {
                    st.setValue("Vote/Members", ids);
                    st.sync();
                    voteMembersChanged(client);
                }
            }
            for (int i = list.size() - 1; i >= 0; --i)
                if (list[i].id == id) {
                    qCInfo(logWebServer).noquote() << "Remote RX: removed" << list[i].name << "by" << clientLabel(client);
                    list.removeAt(i);
                }
        }
        writeReceivers(list);
        broadcastRemoteRx();
    }
    else if (type == "selectRadio") {
        // Punch list 73: another radio. Never while anyone transmits (the
        // switch closes the link), never by a guest (not in guestAllowed).
        const int idx = cmd["index"].toInt(-1);
        if (idx < 0 || idx >= radioNames_.size() || idx == radioIndex_ || radioSwitchHeld_) return;
        const bool barredAsker = client && barred_.contains(client);
        if (client && !mayUseRadio(client, idx)) {
            qInfo().noquote() << "Web: radio switch by" << clientLabel(client) << "refused - not one of their radios";
            QJsonObject r;
            r["type"] = "radioRefused";
            r["reason"] = "notallowed";
            r["text"] = "That radio is not one of yours";
            sendJsonTo(client, r);
            return;
        }
        if (pttClient || nnrTx_ || ampTxAir_) {
            QJsonObject r;
            r["type"] = "radioRefused";
            r["reason"] = "tx";
            r["text"] = "Not while transmitting - unkey first";
            if (client) sendJsonTo(client, r);
            return;
        }
        // Never from under someone else on the radio: a start page's RADIO
        // key switched the station while another user operated it. The same
        // user on another device may; an admin may when asked to (force).
        const QString holder = radioHeldBy(client);
        if (!holder.isEmpty() && !(cmd["force"].toBool() && isAdmin(client))) {
            qInfo().noquote() << "Web: radio switch by" << (client ? clientLabel(client) : QStringLiteral("server"))
                              << "refused -" << holder << "is on" << radioNames_.value(radioIndex_);
            QJsonObject r;
            r["type"] = "radioRefused";
            r["reason"] = "inuse";
            r["by"] = holder;
            r["admin"] = isAdmin(client);
            r["text"] = (barredAsker ? QStringLiteral("The radio") : radioNames_.value(radioIndex_)) + " is in use by " + holder;
            if (client) sendJsonTo(client, r);
            return;
        }
        const QString who = client ? clientLabel(client) : QStringLiteral("server");
        QJsonObject o;
        o["type"] = "radioSwitching";
        o["index"] = idx;
        o["name"] = radioNames_[idx];
        o["by"] = who;
        sendJsonToAll(o);
        const bool ysfGone = ysfOffBeforeRigGoes("switching radios");
        const bool owed = remoteOffBeforeRigGoes("switching radios") || ysfGone;
        const bool tuner = tunerBypassBeforeRigGoes();
        if (tuner) qInfo() << "Web: keeping the radio until the tuner is bypassed, then switching";
        if (owed || tuner) {
            // The restore commands (and the tuner's bypass) go out first;
            // meanwhile no other switch, and none at all if someone keys.
            radioSwitchHeld_ = true;
            tunerReleaseWaits_ = 0;
            QTimer::singleShot(owed ? 500 : 250, this, [this, idx, who]() { radioSwitchWhenLetGo(idx, who); });
        } else
            emit requestRadioSwitch(idx, who);
    }
    else if (type == "getMemories") {
        if (!queue || !rigCaps) {
            QJsonObject err;
            err["type"] = "memoryScanComplete";
            err["count"] = 0;
            err["error"] = "Rig not connected";
            sendJsonTo(client, err);
            return;
        }
        // Radios that can't report a channel's contents get wfweb's own list
        // instead of an error (issue #114).
        if (!memoryContentsSupported()) {
            sendLocalMemories(client);
            return;
        }
        int start = cmd.contains("start") ? cmd["start"].toInt() : 1;
        int end = cmd.contains("end") ? cmd["end"].toInt() : 99;
        int group = cmd.contains("group") ? cmd["group"].toInt() : 0;
        // The cached channels stay put while the rig is re-read: a rename
        // during the scan still finds its source and a client that connects
        // mid-scan gets the previous picture. Whatever the scan does not
        // report again is dropped when it completes (scanNextMemory) (#108).
        memoryScanSeen.clear();
        memoryScanActive = true;
        memoryScanCurrent = start;
        memoryScanEnd = end;
        memoryScanGroup = group;
        // Initialize scan timer on first use
        if (!memoryScanTimer) {
            memoryScanTimer = new QTimer(this);
            memoryScanTimer->setSingleShot(true);
            memoryScanTimer->setInterval(500);
            connect(memoryScanTimer, &QTimer::timeout, this, &webServer::scanNextMemory);
        }
        // Request first channel. Memory reads and writes are addressed by
        // channel, so two of them are never duplicates of each other: plain
        // add(), not addUnique(), which compares command and receiver only
        // and would evict a queued request for a *different* channel (#108).
        uint val = (uint(group) << 16) | uint(start);
        queue->add(priorityImmediate, queueItem(funcMemoryContents, QVariant::fromValue<uint>(val), false, 0));
        memoryScanTimer->start();
    }
    else if (type == "recallMemory") {
        // Recall the channel on the radio itself so tone / tone squelch /
        // duplex offset apply. Wire protocol is {channel, group} only — the
        // rig's stored contents are authoritative, never client-supplied.
        if (!queue || !rigCaps) return;
        if (!cmd.contains("channel")) return;
        int ch = cmd["channel"].toInt(-1);
        int group = cmd.contains("group") ? cmd["group"].toInt() : 0;
        QString err;
        if (!memoryContentsSupported()) {
            if (!recallLocalMemory(ch, &err))
                sendMemoryError(client, err);
            else
                qCInfo(logWebServer) << "recallMemory (local): channel=" << ch;
            return;
        }
        if (!recallMemoryOnRig(ch, group, &err)) {
            qCWarning(logWebServer) << "recallMemory: channel=" << ch << "group=" << group << ":" << err;
        } else {
            qCInfo(logWebServer) << "recallMemory: channel=" << ch << "group=" << group;
        }
    }
    else if (type == "writeMemory") {
        if (!queue || !rigCaps) return;
        int ch = cmd["channel"].toInt();
        int group = cmd.contains("group") ? cmd["group"].toInt() : 0;
        // Channel 0 is real on zero-based rigs (IC-705/905)
        if (ch < 0 || (ch == 0 && rigCaps->memStart != 0)) return;
        // Radios that cannot store a channel themselves keep wfweb's own list
        // (issue #114). Checked before the Main/Sub cache plumbing below,
        // which only matters on the rig path.
        if (!memoryContentsSupported()) {
            QString err;
            if (!writeLocalMemory(ch, cmd["name"].toString(), &err))
                sendMemoryError(client, err);
            else
                qCInfo(logWebServer) << "writeMemory (local): channel=" << ch;
            return;
        }
        // Everything below is captured from the band the operator is actually
        // on. On a Main/Sub rig (IC-7600/7610/785x/7760) the two bands have
        // their own caches, indexed by receiver, so a write from SUB that
        // reads receiver 0 stores MAIN's frequency and mode instead (#108).
        // A/B rigs have one receiver and reach the selected VFO through
        // funcSelectedFreq/Mode, so rx stays 0 and nothing changes for them.
        bool memCmd29 = rigCaps->hasCommand29;
        uchar memRx = memCmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
        // A cache is only keyed by receiver when the rig scopes that command
        // with the 0x29 prefix. Commands it does not scope — every command on
        // the IC-7600, which has no 0x29 at all — always answer under
        // receiver 0, so asking for receiver 1 would miss them entirely.
        auto memCacheRx = [&](funcs f) -> uchar {
            if (!memCmd29 || memRx == 0) return 0;
            auto it = rigCaps->commands.find(f);
            return (it != rigCaps->commands.end() && it.value().cmd29) ? memRx : 0;
        };
        // Build memoryType from current VFO state
        memoryType mem;
        mem.channel = ch;
        mem.group = group;
        mem.del = false;
        mem.skip = 0;
        mem.scan = 0;
        memset(mem.name, ' ', sizeof(mem.name) - 1);
        mem.name[sizeof(mem.name) - 1] = '\0';
        if (cmd.contains("name")) {
            QByteArray nb = cmd["name"].toString().toLatin1().left(int(sizeof(mem.name)) - 1);
            memcpy(mem.name, nb.constData(), size_t(nb.size()));
        }
        // The DV callsign buffers and duplex offsets have no default
        // initializers. Rigs whose MemFormat includes them (IC-705 t/u/v
        // fields) serialize whatever is in there — uninitialized garbage gets
        // the whole write rejected (FA). The IC-7300 never showed this only
        // because its format has no DV fields.
        memset(mem.UR, 0, sizeof(mem.UR));
        memset(mem.URB, 0, sizeof(mem.URB));
        memset(mem.R1, 0, sizeof(mem.R1));
        memset(mem.R1B, 0, sizeof(mem.R1B));
        memset(mem.R2, 0, sizeof(mem.R2));
        memset(mem.R2B, 0, sizeof(mem.R2B));
        mem.duplexOffset.Hz = 0;
        mem.duplexOffset.MHzDouble = 0.0;
        mem.split = 0;
        // Repeater tone and shift, captured from the live caches so the
        // channel stores what you are actually hearing. These are not
        // optional extras: the 'j'/'J' MemFormat specs pack the duplex
        // direction and the tone mode into a single byte, so writing one
        // without the other silently clears the repeater shift.
        mem.tonemode = static_cast<quint8>(currentToneMode());
        cacheItem toneCache = queue->getCache(funcToneFreq, memCacheRx(funcToneFreq));
        if (toneCache.value.isValid()) mem.tone = toneCache.value.value<toneInfo>().name;
        cacheItem tsqlCache = queue->getCache(funcTSQLFreq, memCacheRx(funcTSQLFreq));
        if (tsqlCache.value.isValid()) mem.tsql = tsqlCache.value.value<toneInfo>().name;
        cacheItem dtcsCache = queue->getCache(funcDTCSCode, memCacheRx(funcDTCSCode));
        if (dtcsCache.value.isValid()) {
            // Only a code the rig actually lists: the struct's own default is a
            // CTCSS value, and a memory carrying it is rejected outright.
            toneInfo dt = dtcsCache.value.value<toneInfo>();
            toneInfo known;
            if (findToneByReg(rigCaps->dtcs, dt.tone, &known)) {
                mem.dtcs = dt.tone;
                mem.dtcsp = (dt.tinv ? 2 : 0) | (dt.rinv ? 1 : 0);
            } else {
                qCWarning(logWebServer) << "writeMemory: ignoring unknown DTCS code" << dt.tone;
            }
        }
        // The stored duplex is the low nibble of duplexMode_t (0 simplex,
        // 1 DUP-, 2 DUP+), not the 0x1x register value.
        cacheItem dupCache = queue->getCache(funcDuplexMode, memCacheRx(funcDuplexMode));
        if (dupCache.value.isValid())
            mem.duplex = static_cast<quint8>(dupCache.value.value<duplexMode_t>()) & 0x0f;
        if (rigCaps->commands.contains(funcReadFreqOffset)) {
            cacheItem offCache = queue->getCache(funcReadFreqOffset, memCacheRx(funcReadFreqOffset));
            if (offCache.value.isValid()) mem.duplexOffset = offCache.value.value<freqt>();
        }
        // A channel that says "shift down" with no shift transmits on its own
        // receive frequency. Refuse rather than store that.
        if (mem.duplex != 0 && mem.duplexOffset.Hz == 0) {
            qCWarning(logWebServer) << "writeMemory: refusing channel" << ch
                                    << "- duplex set with no offset";
            if (client) {
                QJsonObject err;
                err["type"] = "error";
                err["message"] = "Memory not saved: repeater shift is set but the offset is unknown";
                sendJsonTo(client, err);
            }
            return;
        }
        mem.duplexOffsetB = mem.duplexOffset;
        // Get the current operating frequency and mode. getVfoCommand only
        // routes to funcSelectedFreq/Mode while the rig is in VFO mode, and
        // rigs differ in which cache the periodic poll fills — so fall back
        // through the same sources buildStatusJson uses. In memory mode the
        // selected-freq cache carries the recalled channel's frequency, so a
        // write from MEM captures what you're actually listening to.
        vfoCommandType tA = queue->getVfoCommand(vfoA, memRx, false);
        cacheItem freqCache = queue->getCache(tA.freqFunc, tA.receiver);
        if (!freqCache.value.isValid()) freqCache = queue->getCache(funcSelectedFreq, 0);
        if (!freqCache.value.isValid()) freqCache = queue->getCache(funcFreq, memCacheRx(funcFreq));
        if (freqCache.value.isValid()) {
            mem.frequency = freqCache.value.value<freqt>();
        }
        if (mem.frequency.Hz == 0) {
            // Never send the rig a 0 Hz channel — it NGs the write (FA).
            qCWarning(logWebServer) << "writeMemory: no cached frequency, refusing to write channel" << ch;
            if (client) {
                QJsonObject err;
                err["type"] = "error";
                err["message"] = "Memory write failed: no known frequency";
                sendJsonTo(client, err);
            }
            return;
        }
        cacheItem modeCache = queue->getCache(tA.modeFunc, tA.receiver);
        if (!modeCache.value.isValid()) modeCache = queue->getCache(funcSelectedMode, 0);
        if (!modeCache.value.isValid()) modeCache = queue->getCache(funcMode, memCacheRx(funcMode));
        if (modeCache.value.isValid()) {
            modeInfo m = modeCache.value.value<modeInfo>();
            mem.mode = m.reg;
            mem.filter = m.filter > 0 ? m.filter : 1;
            mem.datamode = m.data == 0xff ? 0 : m.data;
        } else {
            mem.mode = 1; // USB
            mem.filter = 1;
            mem.datamode = 0;
        }
        // Copy VFO A to B fields (no split support)
        mem.frequencyB = mem.frequency;
        mem.modeB = mem.mode;
        mem.filterB = mem.filter;
        mem.datamodeB = mem.datamode;
        mem.tonemodeB = mem.tonemode;
        mem.toneB = mem.tone;
        mem.tsqlB = mem.tsql;
        mem.dtcsB = mem.dtcs;
        mem.dtcspB = mem.dtcsp;
        mem.duplexB = mem.duplex;
        queue->add(priorityImmediate, queueItem(funcMemoryContents, QVariant::fromValue<memoryType>(mem), false, 0));
    }
    else if (type == "renameMemory") {
        // Rewrite an existing channel with a new name. The rest of the
        // contents come from the server's cached copy of the channel, so
        // tone / duplex / split written from the rig's front panel survive.
        if (!queue || !rigCaps) return;
        int ch = cmd["channel"].toInt();
        int group = cmd.contains("group") ? cmd["group"].toInt() : 0;
        if (ch <= 0 && !(ch == 0 && rigCaps->memStart == 0)) return;
        if (!memoryContentsSupported()) {
            if (!memStore.rename(ch, cmd["name"].toString())) {
                sendMemoryError(client, "Could not rename that memory");
                return;
            }
            QJsonObject msg;
            msg["type"] = "memoryChannel";
            msg["memory"] = localMemoryToJson(memStore.get(ch));
            sendJsonToAll(msg);
            return;
        }
        quint32 key = (quint32(group) << 16) | quint32(ch);
        auto it = memories.find(key);
        if (it == memories.end()) {
            qCWarning(logWebServer) << "renameMemory: channel" << ch << "group" << group << "not cached";
            return;
        }
        memoryType mem = it.value();
        memset(mem.name, ' ', sizeof(mem.name) - 1);
        mem.name[sizeof(mem.name) - 1] = '\0';
        QByteArray nb = cmd["name"].toString().toLatin1().left(int(sizeof(mem.name)) - 1);
        memcpy(mem.name, nb.constData(), size_t(nb.size()));
        mem.del = false;
        memories[key] = mem;
        queue->add(priorityImmediate, queueItem(funcMemoryContents, QVariant::fromValue<memoryType>(mem), false, 0));
        // Let every client refresh the row without a rescan
        QJsonObject memUpdate;
        memUpdate["type"] = "memoryChannel";
        memUpdate["memory"] = memoryToJson(mem);
        sendJsonToAll(memUpdate);
    }
    else if (type == "clearMemory") {
        if (!queue || !rigCaps) return;
        int ch = cmd["channel"].toInt();
        int group = cmd.contains("group") ? cmd["group"].toInt() : 0;
        if (ch <= 0) return;
        if (!memoryContentsSupported()) {
            memStore.remove(ch);
            QJsonObject msg;
            msg["type"] = "memoryChannel";
            QJsonObject m;
            m["channel"] = ch;
            m["group"] = 0;
            m["del"] = true;
            m["local"] = true;
            msg["memory"] = m;
            sendJsonToAll(msg);
            qCInfo(logWebServer) << "clearMemory (local): channel=" << ch;
            return;
        }
        // Write a deleted/empty memory via funcMemoryContents (same path as writeMemory)
        memoryType mem;
        mem.channel = ch;
        mem.group = group;
        mem.del = true;
        mem.split = 0;
        mem.skip = 0;
        mem.scan = 0;
        memset(mem.name, 0, sizeof(mem.name));
        memset(mem.UR, 0, sizeof(mem.UR));
        memset(mem.URB, 0, sizeof(mem.URB));
        memset(mem.R1, 0, sizeof(mem.R1));
        memset(mem.R2, 0, sizeof(mem.R2));
        memset(mem.R1B, 0, sizeof(mem.R1B));
        memset(mem.R2B, 0, sizeof(mem.R2B));
        qCInfo(logWebServer) << "clearMemory: channel=" << ch << "group=" << group;
        queue->add(priorityImmediate, queueItem(funcMemoryContents, QVariant::fromValue<memoryType>(mem), false, 0));
        quint32 key = (quint32(group) << 16) | ch;
        memories.remove(key);
    }
    else if (type == "setYsf") {
        // Punch list 100: {enabled, mode ysf/p25 (with enabled), txDgid, rxDgid,
        // narrow, dest, txPolarity normal/invert, p25Nac (receive: hex, empty =
        // every call), p25TxNac (hex), p25Tg, p25Id}; any subset. Kept in QSettings("wfweb","ysf").
        QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
        if (cmd.contains("txDgid")) { ysfTxDgid = qBound(0, cmd["txDgid"].toInt(), 126); st.setValue("TxDgid", ysfTxDgid); }
        if (cmd.contains("rxDgid")) {
            ysfRxDgid = qBound(0, cmd["rxDgid"].toInt(), 126); st.setValue("RxDgid", ysfRxDgid);
            emit ysfSetRxDgid(ysfRxDgid);
        }
        if (cmd.contains("narrow")) { ysfNarrow = cmd["narrow"].toBool(); st.setValue("Narrow", ysfNarrow); }
        if (cmd.contains("dest")) {
            ysfDest = cmd["dest"].toString().trimmed().toUpper().left(10);
            st.setValue("Dest", ysfDest);
        }
        if (cmd.contains("txPolarity")) {
            ysfTxPol = cmd["txPolarity"].toString().toLower() == QLatin1String("invert") ? QStringLiteral("invert") : QStringLiteral("normal");
            st.setValue("TxPolarity", ysfTxPol);
        }
        if (cmd.contains("p25Nac")) {
            bool ok = false;
            const int nac = cmd["p25Nac"].toString().trimmed().toInt(&ok, 16);
            p25RxNac = ok && nac > 0 && nac <= 0xFFF ? nac : 0;
            st.setValue("P25Nac", p25RxNac);
            emit ysfSetRxNac(p25RxNac);
        }
        if (cmd.contains("p25TxNac")) {
            bool ok = false;
            const int nac = cmd["p25TxNac"].toString().trimmed().toInt(&ok, 16);
            // F7E and F7F are receivers' and repeaters' "any": not sent
            if (ok && nac > 0 && nac <= 0xFFF && nac != 0xF7E && nac != 0xF7F) { p25TxNac = nac; st.setValue("P25TxNac", nac); }
        }
        if (cmd.contains("p25Tg")) { p25Tg = qBound(1, cmd["p25Tg"].toInt(), 65535); st.setValue("P25Tg", p25Tg); }
        if (cmd.contains("p25Id")) { p25Id = qBound(0, cmd["p25Id"].toInt(), 0xFFFFFC); st.setValue("P25Id", p25Id); }
        if (cmd.contains("enabled")) {
            const bool on = cmd["enabled"].toBool();
            const bool p25 = on && cmd["mode"].toString().toLower() == QLatin1String("p25");
            if ((on != ysfEnabled || (on && p25 != ysfP25)) && txLockRefuses(client, "YSF")) { broadcastYsfStatus(); return; }
            setYsfEnabled(on, "the page", p25);
        }
        else broadcastYsfStatus();
    }
    else if (type == "getYsf") {
        QJsonObject o = ysfStatusJson();
        if (!ysfLastCall.isEmpty()) o["lastCall"] = ysfLastCall;
        sendJsonTo(client, o);
    }
    else if (type == "setFreeDV") {
        bool enable = cmd["enabled"].toBool();
        QString modeName = cmd["mode"].toString();
        // The modem in use changes under a transmission: not from another
        // browser, and never without letting go first (punch list 104).
        if ((enable || freedvEnabled) && txLockRefuses(client, "the mode change")) return;
        if (client && pttClient == client && (freedvEnabled || ysfEnabled)) unkeyNow("FreeDV / RADE changed while transmitting");
        if (enable && audioConfigured) {
            if (ysfEnabled) setYsfEnabled(false, "FreeDV / RADE on");   // punch list 100
            // FreeDV/RADE rides on SSB. If the user is parked on a mode that
            // isn't USB/LSB (e.g. CW/RTTY/FM left over from a previous session),
            // force to the right sideband for the current frequency — USB on
            // bands >= 10 MHz, LSB below. This matches HF ham convention.
            if (queue) {
                vfoCommandType t = queue->getVfoCommand(vfoA, 0, true);
                cacheItem modeCache = operatingModeCache(t);
                cacheItem freqCache = operatingFreqCache(t);
                if (modeCache.value.isValid()) {
                    modeInfo cur = modeCache.value.value<modeInfo>();
                    if (cur.mk != modeUSB && cur.mk != modeLSB) {
                        quint64 hz = 0;
                        if (freqCache.value.isValid())
                            hz = freqCache.value.value<freqt>().Hz;
                        QString forced = (hz >= 10000000ULL) ? QStringLiteral("USB")
                                                             : QStringLiteral("LSB");
                        modeInfo m = stringToMode(forced);
                        m.filter = cur.filter;
                        qCInfo(logWebServer) << "FreeDV enable: forcing mode from"
                                             << modeToString(cur) << "to" << forced
                                             << "at" << (double)hz/1e6 << "MHz";
                        queue->addUnique(priorityImmediate,
                                         queueItem(t.modeFunc,
                                                   QVariant::fromValue<modeInfo>(m),
                                                   false, 0));
                    }
                }
            }
            if (isRadeMode(modeName) && radeProcessor) {
                freedvModeName = modeName;
                freedvEnabled = true;
                if (freedvProcessor)
                    QMetaObject::invokeMethod(freedvProcessor, "cleanup", Qt::QueuedConnection);
                emit setupRade(rigSampleRate, modeName == "RADEV2");
                // Send cached callsign to RADE processor for EOO encoding
                if (!reporterCallsign.isEmpty()) {
                    QMetaObject::invokeMethod(radeProcessor, "setTxCallsign",
                                              Qt::QueuedConnection,
                                              Q_ARG(QString, reporterCallsign));
                }
                emit freedvRxActive(true);
                qInfo().noquote() << "Web:" << (modeName == "RADEV2" ? "RADE V2" : "RADE V1") << "enabled";
            } else if (freedvProcessor) {
                int mode = -1;
                if (modeName == "700D") mode = FREEDV_MODE_700D;
                else if (modeName == "700E") mode = FREEDV_MODE_700E;
                else if (modeName == "1600") mode = FREEDV_MODE_1600;
                if (mode >= 0) {
                    freedvModeName = modeName;
                    freedvEnabled = true;
                    if (radeProcessor) {
                        radeProcessor->stopRequested.store(true);
                        QMetaObject::invokeMethod(radeProcessor, "cleanup", Qt::QueuedConnection);
                    }
                    emit setupFreeDV(mode, rigSampleRate);
                    emit freedvRxActive(true);
                    qInfo() << "Web: FreeDV enabled, mode=" << modeName;
                }
            }
            flexFlatCheck(true);
            // Reconnect reporter when entering FreeDV/RADE mode
            if (freedvEnabled && freedvReporter && reporterEnabled)
                freedvReporter->connectToService();
            // Even without a connect, flip "waiting" → "connecting" / "connected"
            // (or back the other way for disable) for the UI right away.
            notifyFreedvReporterStatus();
        } else {
            disableFreeDV();
        }
        QJsonObject notify;
        notify["type"] = "freedvStatus";
        notify["enabled"] = freedvEnabled;
        notify["freedvMode"] = freedvModeName;
        notify["freedvSync"] = freedvSync;
        notify["freedvSNR"] = (double)freedvSNR;
        if (isRadeMode(freedvModeName))
            notify["freedvFreqOffset"] = (double)freedvFreqOffset;
        sendJsonToAll(notify);
    }
    else if (type == "setFreeDVTxGain") {
        float gain = (float)cmd["value"].toDouble();
        freedvTxGain = qBound(0.01f, gain, 1.0f);
    }
    else if (type == "setFreeDVMonitor") {
        freedvMonitor = cmd["value"].toBool();
    }
    else if (type == "packetEnable") {
        packetEnabled = cmd["value"].toBool();
        if (dwProc) {
            QMetaObject::invokeMethod(dwProc, "setEnabled", Qt::QueuedConnection,
                                      Q_ARG(bool, packetEnabled));
        }
        packetSaveSettings();
        QJsonObject notify;
        notify["type"] = "packetStatus";
        notify["enabled"] = packetEnabled;
        notify["mode"] = packetMode;
        sendJsonToAll(notify);
    }
    else if (type == "packetSetMode") {
        int baud = cmd["value"].toInt(-1);
        if (baud == 300 || baud == 1200 || baud == 9600) {
            // Changing the baud rate invalidates the physical-layer timing
            // any live AX.25 session is calibrated for.  t1v evolves from
            // the observed srt once a session is open; switching 1200→300
            // leaves T1 far too short, so the sender retries long before
            // the peer can even finish TXing an ACK at the new speed.
            // Tear down active sessions so a fresh Connect picks up the
            // new frack/retry values cleanly.
            if (axProc) {
                for (TerminalSession *s : termSessions) {
                    if (s->state == TerminalSession::Connected
                        || s->state == TerminalSession::Connecting) {
                        QByteArray info = QStringLiteral("*** Mode change — link closed").toUtf8();
                        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
                        termAppendScrollback(s, e);
                        termBroadcastData(s->sid, e);
                        s->state = TerminalSession::Disconnecting;
                        termBroadcastSession(s);
                        QMetaObject::invokeMethod(axProc, "disconnectRequest", Qt::QueuedConnection,
                                                  Q_ARG(int, TERM_FIXED_CLIENT),
                                                  Q_ARG(int, s->chan),
                                                  Q_ARG(QString, s->ownCall),
                                                  Q_ARG(QString, s->peerCall),
                                                  Q_ARG(QStringList, s->digis));
                    }
                }
            }

            packetMode = baud;
            if (dwProc) {
                QMetaObject::invokeMethod(dwProc, "setMode", Qt::QueuedConnection,
                                          Q_ARG(int, baud));
            }
            if (axProc) {
                QMetaObject::invokeMethod(axProc, "setLinkParamsForBaud", Qt::QueuedConnection,
                                          Q_ARG(int, baud));
            }
            packetSaveSettings();
            QJsonObject notify;
            notify["type"] = "packetStatus";
            notify["enabled"] = packetEnabled;
            notify["mode"] = packetMode;
            sendJsonToAll(notify);
        }
    }
    else if (type == "packetTx") {
        // {src, dst, info}  required;  path: [ "WIDE1-1", ... ]  optional
        QString src  = cmd["src"].toString().trimmed().toUpper();
        QString dst  = cmd["dst"].toString().trimmed().toUpper();
        QString info = cmd["info"].toString();
        QStringList pathList;
        if (cmd.value("path").isArray()) {
            QJsonArray arr = cmd["path"].toArray();
            for (int i = 0; i < arr.size(); i++) {
                QString p = arr[i].toString().trimmed().toUpper();
                if (!p.isEmpty()) pathList.append(p);
            }
        }

        QString failReason;
        if (!packetEnabled || !dwProc) {
            failReason = "packet modem not enabled";
        } else if (src.isEmpty() || dst.isEmpty() || info.isEmpty()) {
            failReason = "src, dst, and info are required";
        } else if (!(txAudioConfigured && usbAudioOutput) && !txConverter) {
            // Either USB mode (usbAudioOutput + txAudioConfigured both set
            // by setupUsbAudio) or LAN mode (txConverter set by setupAudio).
            failReason = "TX audio not configured";
        } else if (packetTxBusy || freedvTxActive) {
            failReason = "TX already in progress";
        } else if (txHeldByOther(client)) {
            failReason = "the radio is keyed by " + txHolderName();
        } else if (ampWakeRefuses(client, "packet TX")) {
            failReason = "amplifier waking";
        }

        if (!failReason.isEmpty()) {
            QJsonObject notify;
            notify["type"] = "packetTxFailed";
            notify["reason"] = failReason;
            sendJsonToAll(notify);
        } else {
            QString monitor = src + ">" + dst;
            if (!pathList.isEmpty()) monitor += "," + pathList.join(",");
            monitor += ":" + info;

            // Claim the TX slot now — without this flag, a second packetTx
            // that arrives before the queued encode completes would slip
            // past the "already in progress" guard.  Cleared by the drain
            // timer on completion, or by onPacketTxFailed on error.
            setPacketTxBusy(true);

            // Key the radio immediately so it's settled by the time the
            // encoded burst arrives via onPacketTxReady.
            queuePacketModInput();
            queue->add(priorityImmediate,
                       queueItem(funcTransceiverStatus,
                                 QVariant::fromValue<bool>(true), false, uchar(0)));
            queue->addUnique(priorityHighest,
                             queueItem(funcALCMeter, true, 0));

            QMetaObject::invokeMethod(dwProc, "transmitFrame", Qt::QueuedConnection,
                                      Q_ARG(QString, monitor));

            QJsonObject notify;
            notify["type"] = "packetTxStarted";
            notify["monitor"] = monitor;
            sendJsonToAll(notify);
            qInfo().noquote() << "Web: Packet TX queued:" << monitor;
        }
    }
    // ---- APRS ----
    else if (type == "aprsRequestSnapshot") {
        if (aprsProc) {
            QJsonObject snap = aprsProc->snapshot();
            sendJsonTo(client, snap);
        }
    }
    else if (type == "aprsClearStations") {
        if (aprsProc) {
            QMetaObject::invokeMethod(aprsProc, "clearStations", Qt::QueuedConnection);
        }
    }
    else if (type == "aprsTxBeacon") {
        // {src, lat, lon, symTable, symCode, comment, path?: ["WIDE1-1",...]}
        if (!aprsProc) return;
        QString src      = cmd["src"].toString().trimmed().toUpper();
        double  lat      = cmd["lat"].toDouble();
        double  lon      = cmd["lon"].toDouble();
        QString symTable = cmd.value("symTable").toString();
        QString symCode  = cmd.value("symCode").toString();
        QString comment  = cmd.value("comment").toString();
        QStringList path;
        if (cmd.value("path").isArray()) {
            QJsonArray arr = cmd["path"].toArray();
            for (int i = 0; i < arr.size(); i++) {
                QString p = arr[i].toString().trimmed().toUpper();
                if (!p.isEmpty()) path.append(p);
            }
        }
        if (src.isEmpty()) {
            QJsonObject notify;
            notify["type"] = "packetTxFailed";
            notify["reason"] = "APRS beacon needs source callsign";
            sendJsonToAll(notify);
            return;
        }
        QChar st = symTable.isEmpty() ? QChar('/') : symTable.at(0);
        QChar sc = symCode.isEmpty()  ? QChar('.') : symCode.at(0);
        QMetaObject::invokeMethod(aprsProc, "txBeaconNow", Qt::QueuedConnection,
                                  Q_ARG(QString, src),
                                  Q_ARG(double, lat),
                                  Q_ARG(double, lon),
                                  Q_ARG(QChar, st),
                                  Q_ARG(QChar, sc),
                                  Q_ARG(QString, comment),
                                  Q_ARG(QStringList, path));
    }
    else if (type == "aprsBeaconConfig") {
        // {enabled, intervalSec, src, lat, lon, symTable, symCode, comment, path}
        if (!aprsProc) return;
        bool   enabled  = cmd.value("enabled").toBool();
        int    interval = cmd.value("intervalSec").toInt(600);
        QString src     = cmd["src"].toString().trimmed().toUpper();
        double  lat     = cmd["lat"].toDouble();
        double  lon     = cmd["lon"].toDouble();
        QString symTable= cmd.value("symTable").toString();
        QString symCode = cmd.value("symCode").toString();
        QString comment = cmd.value("comment").toString();
        QStringList path;
        if (cmd.value("path").isArray()) {
            QJsonArray arr = cmd["path"].toArray();
            for (int i = 0; i < arr.size(); i++) {
                QString p = arr[i].toString().trimmed().toUpper();
                if (!p.isEmpty()) path.append(p);
            }
        }
        QChar st = symTable.isEmpty() ? QChar('/') : symTable.at(0);
        QChar sc = symCode.isEmpty()  ? QChar('.') : symCode.at(0);
        QString refused;
        if (enabled && !aprsProc->beaconEnabled()) {
            quint64 hz = 0;
            QString mode;
            if (aprsBeaconTuning(hz, mode)) {
                aprsBeaconHz_ = hz;
                aprsBeaconMode_ = mode;
            } else {
                enabled = false;
                refused = QStringLiteral("Beacon not started: the radio's frequency is not known yet");
            }
        }
        aprsProc->beaconGate = [this]() { return aprsBeaconOnFrequency(); };
        aprsProc->setBeaconConfig(enabled, interval, src, lat, lon, st, sc, comment, path);
        broadcastAprsBeacon(refused);
    }
    // ---- AX.25 connected-mode terminal sessions ----
    else if (type == "termList") {
        QJsonArray sessions;
        for (const TerminalSession *s : termSessions) {
            sessions.append(termSessionToJson(s));
        }
        QJsonObject reply;
        reply["type"] = "termList";
        reply["sessions"] = sessions;
        // termList is per-client; reply only to the requesting socket if we
        // can identify it.  For now broadcast (cheap, idempotent).
        sendJsonToAll(reply);
    }
    else if (type == "termHistory") {
        QString sid = cmd["sid"].toString();
        TerminalSession *s = termSessions.value(sid, nullptr);
        QJsonObject reply;
        reply["type"] = "termHistory";
        reply["sid"] = sid;
        QJsonArray entries;
        if (s) {
            for (const QJsonObject &e : s->scrollback) entries.append(e);
        }
        reply["entries"] = entries;
        sendJsonToAll(reply);
    }
    else if (type == "termConnect") {
        QString own  = cmd["ownCall"].toString().trimmed().toUpper();
        QString peer = cmd["peerCall"].toString().trimmed().toUpper();
        int chan = cmd.value("chan").toInt(0);
        QStringList digis;
        if (cmd.value("digis").isArray()) {
            QJsonArray arr = cmd["digis"].toArray();
            for (int i = 0; i < arr.size(); i++) {
                QString d = arr[i].toString().trimmed().toUpper();
                if (!d.isEmpty()) digis.append(d);
            }
        }
        QString failReason;
        TerminalSession *existing = termFindByEndpoints(chan, own, peer);
        if (!packetEnabled || !dwProc || !axProc) failReason = "packet modem not enabled";
        else if (own.isEmpty() || peer.isEmpty()) failReason = "ownCall and peerCall are required";
        else if (existing && existing->state != TerminalSession::Disconnected)
            failReason = "session already in progress";

        if (!failReason.isEmpty()) {
            QJsonObject notify;
            notify["type"] = "termError";
            notify["reason"] = failReason;
            sendJsonToAll(notify);
        } else {
            TerminalSession *s = existing;
            if (!s) {
                s = new TerminalSession();
                s->sid = termMakeSid();
                s->chan = chan;
                s->ownCall = own;
                s->peerCall = peer;
                s->createdMs = QDateTime::currentMSecsSinceEpoch();
                termSessions.insert(s->sid, s);
            }
            s->digis = digis;
            s->state = TerminalSession::Connecting;
            s->lastActivityMs = QDateTime::currentMSecsSinceEpoch();
            // Make sure we'll accept inbound to this own_call too.
            termEnsureRegistered(chan, own);
            {
                QJsonObject e = termScrollbackEntry(QStringLiteral("info"),
                    QString("Connecting to %1...").arg(peer).toUtf8());
                termAppendScrollback(s, e);
                termBroadcastSession(s);
                termBroadcastData(s->sid, e);
            }
            QMetaObject::invokeMethod(axProc, "connectRequest", Qt::QueuedConnection,
                                      Q_ARG(int, TERM_FIXED_CLIENT),
                                      Q_ARG(int, chan),
                                      Q_ARG(QString, own),
                                      Q_ARG(QString, peer),
                                      Q_ARG(QStringList, digis));
            qInfo().noquote() << "Web: termConnect" << s->sid << own << "->" << peer;
        }
    }
    else if (type == "termDisconnect") {
        QString sid = cmd["sid"].toString();
        TerminalSession *s = termSessions.value(sid, nullptr);
        if (s && axProc) {
            bool force = (s->state == TerminalSession::Disconnecting);
            // ax25_link's state_2_awaiting_release handler (dl_disconnect_request
            // with S->state == state_2_awaiting_release) treats a second
            // disconnect as the "impatient application" case: send DM
            // (expedited), stop T1, go straight to state_0_disconnected, and
            // fire server_link_terminated.  So re-issuing the same dlq event
            // here gets us instant tear-down for free.
            s->state = TerminalSession::Disconnecting;
            {
                QJsonObject e = termScrollbackEntry(QStringLiteral("info"),
                    force ? QStringLiteral("Forcing disconnect...").toUtf8()
                          : QStringLiteral("Disconnecting...").toUtf8());
                termAppendScrollback(s, e);
                termBroadcastSession(s);
                termBroadcastData(s->sid, e);
            }
            QMetaObject::invokeMethod(axProc, "disconnectRequest", Qt::QueuedConnection,
                                      Q_ARG(int, TERM_FIXED_CLIENT),
                                      Q_ARG(int, s->chan),
                                      Q_ARG(QString, s->ownCall),
                                      Q_ARG(QString, s->peerCall),
                                      Q_ARG(QStringList, s->digis));
        }
    }
    else if (type == "termSend") {
        QString sid = cmd["sid"].toString();
        QString text = cmd["data"].toString();
        TerminalSession *s = termSessions.value(sid, nullptr);
        if (s && axProc && s->state == TerminalSession::Connected) {
            QByteArray data = text.toUtf8();
            QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                                      Q_ARG(int, TERM_FIXED_CLIENT),
                                      Q_ARG(int, s->chan),
                                      Q_ARG(QString, s->ownCall),
                                      Q_ARG(QString, s->peerCall),
                                      Q_ARG(QStringList, s->digis),
                                      Q_ARG(int, 0xF0),
                                      Q_ARG(QByteArray, data));
            QJsonObject entry = termScrollbackEntry(QStringLiteral("tx"), data);
            termAppendScrollback(s, entry);
            termBroadcastData(s->sid, entry);
        }
    }
    else if (type == "termClose") {
        // Force-remove a session record from the server.  Sends a disconnect
        // first if the link is still up; the resulting linkTerminated will
        // also clean up but this lets a stuck session be wiped immediately.
        QString sid = cmd["sid"].toString();
        TerminalSession *s = termSessions.take(sid);
        if (s) {
            if (axProc && s->state != TerminalSession::Disconnected) {
                QMetaObject::invokeMethod(axProc, "disconnectRequest", Qt::QueuedConnection,
                                          Q_ARG(int, TERM_FIXED_CLIENT),
                                          Q_ARG(int, s->chan),
                                          Q_ARG(QString, s->ownCall),
                                          Q_ARG(QString, s->peerCall),
                                          Q_ARG(QStringList, s->digis));
            }
            QJsonObject notify;
            notify["type"] = "termClose";
            notify["sid"] = sid;
            sendJsonToAll(notify);
            delete s;
        }
    }
    else if (type == "termRegister") {
        // Standalone callsign registration so the server accepts inbound
        // connections without the operator first making an outbound call.
        QString own = cmd["ownCall"].toString().trimmed().toUpper();
        int chan = cmd.value("chan").toInt(0);
        if (!own.isEmpty()) termEnsureRegistered(chan, own);
    }
    else if (type == "termUnregister") {
        QString own = cmd["ownCall"].toString().trimmed().toUpper();
        int chan = cmd.value("chan").toInt(0);
        if (!own.isEmpty() && axProc && termRegisteredOwnCalls.remove(own)) {
            QMetaObject::invokeMethod(axProc, "unregisterCallsign", Qt::QueuedConnection,
                                      Q_ARG(int, TERM_FIXED_CLIENT),
                                      Q_ARG(int, chan),
                                      Q_ARG(QString, own));
        }
    }
    else if (type == "termFileSend") {
        QString sid  = cmd["sid"].toString();
        QString name = cmd["name"].toString();
        QByteArray data = QByteArray::fromBase64(cmd["dataB64"].toString().toLatin1());
        TerminalSession *s = termSessions.value(sid, nullptr);
        if (s && !name.isEmpty() && !data.isEmpty()
            && s->state == TerminalSession::Connected
            && !s->xfer.active) {
            yappSendFile(s, name, data);
        } else {
            QJsonObject notify;
            notify["type"] = "termError";
            notify["reason"] = !s ? "unknown session"
                : (s->xfer.active ? "transfer already in progress"
                                  : "session not connected");
            sendJsonToAll(notify);
        }
    }
    else if (type == "termFileAbort") {
        QString sid = cmd["sid"].toString();
        TerminalSession *s = termSessions.value(sid, nullptr);
        if (s && s->xfer.active) yappAbortSend(s);
    }
    else if (type == "termXferAccept") {
        QString sid = cmd["sid"].toString();
        TerminalSession *s = termSessions.value(sid, nullptr);
        if (s && s->xfer.active && s->xfer.phase == "awaiting_accept") {
            yappSendRR(s);
            s->xfer.phase = QStringLiteral("active");
            qInfo().noquote() << "Web: YAPP accept → RR sent" << s->sid;
        }
    }
    else if (type == "termXferReject") {
        QString sid = cmd["sid"].toString();
        TerminalSession *s = termSessions.value(sid, nullptr);
        if (s && s->xfer.active && s->xfer.phase == "awaiting_accept") {
            yappSendAB(s);
            xferBroadcastEnd(s, /*aborted=*/true);
            QByteArray info = QStringLiteral("*** Rejected").toUtf8();
            QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
            termAppendScrollback(s, e);
            termBroadcastData(s->sid, e);
            s->xfer = XferState{};
            qInfo().noquote() << "Web: YAPP reject → AB sent" << s->sid;
        }
    }
    else if (type == "setReporter") {
        // Only the on/off flags: the station callsign and grid are server
        // state (see applyStationCallsign), not something each browser
        // re-asserts.
        // "enabled" is the legacy field (FreeDV reporter); "freedvEnabled"
        // is the explicit name now that PSK Reporter is also configured here.
        reporterEnabled = cmd.contains("freedvEnabled")
                            ? cmd["freedvEnabled"].toBool()
                            : cmd["enabled"].toBool();
        bool wantPsk = cmd["pskEnabled"].toBool();

        // ---- FreeDV Reporter ----
        if (reporterEnabled) {
            if (!freedvReporter) {
                freedvReporter = new FreeDVReporter(this);
                connect(freedvReporter, &FreeDVReporter::stateChanged,
                        this, &webServer::onReporterStateChanged);
            }
            freedvReporter->setStation(reporterCallsign, reporterGrid);
            if (!reporterMessage.isEmpty()) freedvReporter->setMessage(reporterMessage);

            // Seed reporter with current frequency from cache
            if (queue) {
                vfoCommandType t = queue->getVfoCommand(vfoA, 0, false);
                cacheItem freqCache = queue->getCache(t.freqFunc, 0);
                if (freqCache.value.isValid()) {
                    freqt f = freqCache.value.value<freqt>();
                    if (f.Hz > 0) freedvReporter->updateFrequency(f.Hz);
                }
            }

            // Only connect if FreeDV/RADE mode is currently active
            if (freedvEnabled) {
                freedvReporter->updateTx(freedvModeName, false);
                freedvReporter->connectToService();
            }
        } else {
            if (freedvReporter)
                freedvReporter->disconnectFromService();
        }

        // ---- PSK Reporter (FT8/FT4) ----
        pskReporterEnabled = wantPsk;
        if (pskReporterEnabled) {
            if (!pskReporter) {
                pskReporter = new PskReporter(this);
                connect(pskReporter, &PskReporter::stateChanged,
                        this, &webServer::onPskReporterStateChanged);
            }
            pskReporter->setStation(reporterCallsign, reporterGrid);

            if (queue) {
                vfoCommandType t = queue->getVfoCommand(vfoA, 0, false);
                cacheItem freqCache = queue->getCache(t.freqFunc, 0);
                if (freqCache.value.isValid()) {
                    freqt f = freqCache.value.value<freqt>();
                    if (f.Hz > 0) pskReporter->updateFrequency(f.Hz);
                }
            }

            // Connect only if a digital mode panel (FT8/FT4) is currently active.
            if (digiActive) {
                pskReporter->updateTx(digiMode, false);
                pskReporter->connectToService();
            }
        } else {
            if (pskReporter)
                pskReporter->disconnectFromService();
        }

        // Pass callsign to RADE processor for EOO encoding
        if (radeProcessor && !reporterCallsign.isEmpty()) {
            QMetaObject::invokeMethod(radeProcessor, "setTxCallsign",
                                      Qt::QueuedConnection,
                                      Q_ARG(QString, reporterCallsign));
        }

        notifyFreedvReporterStatus();
        notifyPskReporterStatus();
    }
    else if (type == "setReporterMessage") {
        // The Message column on qso.freedv.org; kept in the settings file.
        reporterMessage = cmd["message"].toString().simplified().left(80);
        {
            auto settings = openSettings();
            settings->setValue("Station/ReporterMessage", reporterMessage);
        }
        if (freedvReporter) freedvReporter->setMessage(reporterMessage);
        QJsonObject o;
        o["type"] = "reporterMessage";
        o["message"] = reporterMessage;
        for (QWebSocket *c : wsClients) sendJsonTo(c, o);
        qInfo().noquote() << "Web: FreeDV Reporter message:" << (reporterMessage.isEmpty() ? QString("(none)") : reporterMessage);
    }
    else if (type == "setStationCallsign") {
        // A browser changed the station callsign (or grid) in one of its
        // panels.  Persist it and push it to every other browser; an empty
        // grid leaves the stored one alone (a panel without the grid input
        // in view sends none).
        applyStationCallsign(cmd["callsign"].toString(), cmd["grid"].toString(), true);
    }
    else if (type == "setNnr") {
        // NNR settings for a radio other than the Flex (the Flex takes
        // them as flexDsp keys): the same keys, the same panel.
        if (!nnrForThisRig()) return;
        nnrEnsureCfg();
        if (nnrCfg_.set(cmd["key"].toString(), cmd["value"].toInt())) {
            nnrCfg_.save();
            nnrApplyCfg();
            sendJsonToAll(nnrStateJson());
        }
    }
    else if (type == "setSstvSettings") {
        // SSTV band list and / or picture templates, edited in a browser:
        // persisted and pushed to every browser.
        applySstvSettings(cmd, "browser");
    }
    else if (type == "setCWMacros") {
        // A browser edited a CW macro: the whole set comes back and
        // replaces the server's (persisted, pushed to every browser).
        applyCwMacros(cmd["macros"].toObject(), "browser");
    }
    else if (type == "setDigiActive") {
        // Browser opens / closes the FT8/FT4 panel.  PSK Reporter only
        // connects while a digital mode is actually being decoded.
        digiActive = cmd["active"].toBool();
        QString m = cmd["mode"].toString().toUpper();
        if (m == "FT8" || m == "FT4") digiMode = m;

        if (pskReporter && pskReporterEnabled) {
            if (digiActive) {
                pskReporter->updateTx(digiMode, false);
                pskReporter->connectToService();
            } else {
                // Flush whatever's queued before going dormant.
                pskReporter->disconnectFromService();
            }
        }
        // Even if no reporter object exists yet, the displayed state can flip
        // between "waiting" and "disconnected" based on digiActive — refresh.
        notifyPskReporterStatus();
    }
    else if (type == "reportDigiSpot") {
        // Browser-side FT8/FT4 decode → forward to PSK Reporter.  The browser
        // computes the on-air RF frequency (rig dial + audio offset) so the
        // backend doesn't need to know the rig's USB/LSB sense.
        if (pskReporter && pskReporterEnabled && digiActive) {
            QString call = cmd["callsign"].toString().toUpper().trimmed();
            QString grid = cmd["grid"].toString().toUpper().trimmed();
            QString mode = cmd["mode"].toString().toUpper().trimmed();
            if (mode != "FT8" && mode != "FT4") mode = digiMode;
            int snr = cmd["snr"].toInt();
            quint64 freqHz = cmd["freq"].toVariant().toULongLong();
            if (freqHz > 0) pskReporter->updateFrequency(freqHz);
            if (!remoteRxActive()) pskReporter->updateRxSpotWithGrid(call, grid, mode, snr);   // punch list 103: heard on a remote receiver, not here
        }
        if (wsjtxEnabled_ && wsjtxDecodes_) wsjtxSendDecode(cmd);
    }
    else {
        qWarning() << "Web: Unknown command:" << type;
        QJsonObject err;
        err["type"] = "error";
        err["message"] = QString("Unknown command: %1").arg(type);
        sendJsonTo(client, err);
    }
}

QJsonObject webServer::buildInfoJson() const
{
    QJsonObject info;
    // Where the station log lives, so scripts (and the test suite on any
    // platform) can find the file without guessing the data directory.
    info["logbookPath"] = logbook_.path();
    info["logbookPersistent"] = logbookPersistent_;
    info["stationCallsign"] = reporterCallsign;
    info["stationGrid"] = reporterGrid;
    info["cwMacros"] = cwMacrosJson();
    info["sstvFreqs"] = sstvFreqs_;
    info["sstvTemplates"] = sstvTemplates_;
    info["version"] = QString(FLEXWEB_VERSION);
    info["baseVersion"] = QString(WFWEB_VERSION);
    // Instance tag from --name; empty means "show the rig model".
    info["name"] = instanceName_;

    // freedvModes depends only on compile-time flags, not on the rig,
    // so it must be sent regardless of whether rigCaps is populated yet.
    info["freedvModes"] = freedvModeList();

    info["isLan"] = lanMode;
    info["lanConnected"] = lanConnected;

    if (rigCaps) {
        info["connected"] = true;
        info["model"] = rigCaps->modelName;
        info["manufacturer"] = manufacturerName(rigCaps->manufacturer);
        info["hasTransmit"] = rigCaps->hasTransmit;
        info["hasSpectrum"] = rigCaps->hasSpectrum;
        info["spectLenMax"] = rigCaps->spectLenMax;
        info["spectAmpMax"] = rigCaps->spectAmpMax;

        QJsonArray modes;
        for (const modeInfo &mi : rigCaps->modes) {
            modes.append(mi.name);
        }
        info["modes"] = modes;
        info["audioAvailable"] = audioConfigured;
        if (audioConfigured) {
            info["audioSampleRate"] = (int)rigSampleRate;
        }
        info["txAudioAvailable"] = txAudioConfigured;
        info["rigAudioInputName"] = rigCaptureDeviceName;
        info["hasFilterSettings"] = rigCaps->commands.contains(funcPBTInner);
        info["hasPowerControl"] = rigCaps->commands.contains(funcPowerControl);
        info["micLan"] = micLevelFunc() == funcLANModLevel;
        info["hasCompressor"] = rigCaps->commands.contains(funcCompressor);
        info["hasCompLevel"] = rigCaps->commands.contains(funcCompressorLevel);
        {
            QJsonArray tc;
            for (const auto &t : kToneCtls) if (rigCaps->commands.contains(t.func)) tc.append(QString(t.key));
            info["toneCtls"] = tc;
        }
        info["powerOnNeedsRemoteJack"] = powerOnNeedsRemoteJack(rigCaps);
        info["hasMainSub"] = rigCaps->hasCommand29;
        // Repeater duplex: only the rigs whose .rig declares the offset
        // command (IC-705/9700/905/785x) can shift the TX frequency, so the
        // DUP tile follows that capability rather than a model list.
        info["hasDuplex"] = rigCaps->commands.contains(funcSendFreqOffset);
        // Antenna tuner (see receiveRigCaps): tuner-less rigs (IC-9700/905,
        // the receivers, the older HF rigs) never declare the ATU command.
        // The IC-705 declares it for the optional AH-705 and refuses the
        // status read without one — tunerRejected tracks that.
        info["hasTuner"] = rigCaps->commands.contains(funcTunerStatus) && !tunerRejected;
        addToneCaps(info);
        addBandCaps(info);
        addTxMeterCaps(info);
        if (!rigCaps->scopeCenterSpans.empty()) {
            QJsonArray spans;
            for (const centerSpanData &s : rigCaps->scopeCenterSpans) {
                QJsonObject span;
                span["reg"] = s.reg;
                span["name"] = s.name;
                span["freq"] = (int)s.freq;
                spans.append(span);
            }
            info["spans"] = spans;
        }
        if (!rigCaps->scopeModes.empty()) {
            // The rig's scope modes (Center / Fixed / Scroll-C / Scroll-F) as the
            // rig file lists them; the browser picks which keys to show.
            QJsonArray scopeModes;
            for (const genericType &m : rigCaps->scopeModes) {
                if (m.num > 3) continue;
                QJsonObject sm;
                sm["num"] = (int)m.num;
                sm["name"] = m.name;
                scopeModes.append(sm);
            }
            info["scopeModes"] = scopeModes;
        }
        // The browser may set the Fixed-mode window (setScopeEdges) only when the
        // rig file carries the 0x27 0x1E range table and both edge commands.
        info["scopeFixedEdges"] = !rigCaps->scopeEdgeRanges.empty() &&
            rigCaps->commands.contains(funcScopeFixedEdgeFreq) && rigCaps->commands.contains(funcScopeEdge);
        if (!rigCaps->preamps.empty()) {
            QJsonArray preamps;
            for (const genericType &p : rigCaps->preamps) {
                QJsonObject po;
                po["num"] = p.num;
                po["name"] = p.name;
                // Band-limited entries (IC-705: PREAMP 2 is HF/50 MHz only).
                // Absent = valid across the rig's whole coverage.
                if (p.minFreq) po["minFreq"] = double(p.minFreq);
                if (p.maxFreq) po["maxFreq"] = double(p.maxFreq);
                preamps.append(po);
            }
            info["preamps"] = preamps;
        }
        if (!rigCaps->attenuators.empty()) {
            QJsonArray attenuators;
            for (const genericType &a : rigCaps->attenuators) {
                QJsonObject ao;
                ao["num"] = a.num;
                ao["name"] = a.name;
                // Band-limited entries (IC-705: the attenuator is HF/50 MHz only).
                // Absent = valid across the rig's whole coverage.
                if (a.minFreq) ao["minFreq"] = double(a.minFreq);
                if (a.maxFreq) ao["maxFreq"] = double(a.maxFreq);
                attenuators.append(ao);
            }
            info["attenuators"] = attenuators;
        }
        if (!rigCaps->antennas.empty()) {
            QJsonArray antennas;
            for (const genericType &a : rigCaps->antennas) {
                QJsonObject ao;
                ao["num"] = a.num;
                ao["name"] = a.name;
                antennas.append(ao);
            }
            info["antennas"] = antennas;
            info["hasRxAnt"] = rigCaps->commands.contains(funcRXAntenna);
        }
        if (!rigCaps->filters.empty()) {
            QJsonArray filters;
            for (const filterType &f : rigCaps->filters) {
                QJsonObject fo;
                fo["num"] = f.num;
                fo["name"] = f.name;
                filters.append(fo);
            }
            info["filters"] = filters;
        }
        info["memGroups"] = rigCaps->memGroups;
        info["memStart"] = rigCaps->memStart;
        info["hasMemoryMode"] = rigCaps->commands.contains(funcMemoryMode)
                             && memoryContentsSupported();
        info["memoriesLocal"] = !memoryContentsSupported();
    } else {
        info["connected"] = false;
    }
    return info;
}

void webServer::onRigCtlPtt(bool on)
{
    externalPtt(on, QStringLiteral("rigctld"));
}

// PTT from a program (rigctld, REST): the same setPTT branch the browsers use,
// with no client. sendJsonTo ignores a null client.
void webServer::externalPtt(bool on, const QString &who)
{
    if (!queue) return;
    extTxWho_ = who;
    QJsonObject cmd;
    cmd["cmd"] = "setPTT";
    cmd["value"] = on;
    handleCommand(nullptr, cmd);
}

// ---------------------------------------------------------------------------
// Transmit guard (punch list 104). Everything that keys the radio through
// FlexWeb has a holder: a browser (pttClient) or a program (extTx_). The guard
// unkeys when the browser goes silent (the page says "hb" every second, and
// its mic audio counts too) and when an over passes the time limit.
// ---------------------------------------------------------------------------
static const qint64 kTxHolderSilentMs = 5000;
static const int kTxGuardTickMs = 500;

qint64 webServer::txGuardNow() const
{
    // Monotonic: a clock set by NTP must neither cut an over nor extend one.
    static QElapsedTimer t;
    if (!t.isValid()) t.start();
    return t.elapsed();
}

bool webServer::txHeldByOther(QWebSocket *client) const
{
    return pttClient && pttClient != client && wsClients.contains(pttClient);
}

QString webServer::txHolderName() const
{
    return pttClient ? clientLabel(pttClient) : extTx_ ? extTxWho_ : QString();
}

// The one-operator lock for everything that transmits or would disturb a
// transmission. Tells the browser that asked, and says so in the log.
bool webServer::txLockRefuses(QWebSocket *client, const char *what)
{
    if (!txHeldByOther(client)) return false;
    QJsonObject busy;
    busy["type"] = "txBusy";
    busy["by"] = clientLabel(pttClient);
    sendJsonTo(client, busy);
    qInfo().noquote() << "Web:" << what << "refused for" << (client ? clientLabel(client) : extTxWho_)
                      << "- the radio is keyed by" << clientLabel(pttClient);
    return true;
}

void webServer::setTxHolder(bool on, QWebSocket *client, int kind)
{
    pttClient = on ? client : nullptr;
    extTx_ = on && !client;
    txKind_ = kind;
    txHolderSeen_ = txGuardNow();
    if (on) { txSince_ = txHolderSeen_; txWarned_ = false; }      // each key-up is a new over
    updateTunerTx();
    if (!on) {
        if (txGuard_) txGuard_->stop();
        return;
    }
    if (!txGuard_) {
        txGuard_ = new QTimer(this);
        txGuard_->setInterval(kTxGuardTickMs);
        connect(txGuard_, &QTimer::timeout, this, &webServer::txGuardTick);
    }
    if (!txGuard_->isActive()) { txGuardLast_ = txHolderSeen_; txGuard_->start(); }
}

void webServer::txGuardTick()
{
    const qint64 now = txGuardNow();
    // This thread itself was held up: the browser's messages are still
    // waiting to be read, so its silence proves nothing.
    if (now - txGuardLast_ > 3 * kTxGuardTickMs) txHolderSeen_ = now;
    txGuardLast_ = now;
    if (!txHeld()) { txGuard_->stop(); return; }
    if (pttClient && now - txHolderSeen_ > kTxHolderSilentMs) {
        QWebSocket *gone = pttClient;
        unkeyNow("nothing heard from the browser holding PTT for 5 s");
        // It may be back in a moment (a Wi-Fi gap): its page must not go on
        // thinking it transmits.
        notifyTxCut(gone, QStringLiteral("silent"));
        return;
    }
    const int limit = txLimitSecs();
    if (limit <= 0) return;
    const qint64 left = qint64(limit) * 1000 - (now - txSince_);
    if (left <= 0) {
        QWebSocket *who = pttClient;
        unkeyNow("the transmit time limit was reached");
        notifyTxCut(who, QStringLiteral("limit"));
    } else if (left <= 15000 && !txWarned_) {
        txWarned_ = true;
        QJsonObject o;
        o["type"] = "txLimit";
        o["left"] = int((left + 999) / 1000);
        sendJsonTo(pttClient, o);
    }
}

void webServer::notifyTxCut(QWebSocket *client, const QString &reason)
{
    if (!client || !wsClients.contains(client)) return;
    QJsonObject o;
    o["type"] = "txCut";
    o["reason"] = reason;
    o["limit"] = txLimitSecs();
    sendJsonTo(client, o);
}

int webServer::txLimitSecs()
{
    if (txLimitSecs_ < 0) {
        bool ok = false;
        const int env = qEnvironmentVariableIntValue("WFWEB_TX_LIMIT_SECS", &ok);    // tests
        txLimitSecs_ = ok ? qBound(0, env, 3600)
                          : qBound(0, QSettings("wfweb", "transmit").value("LimitSecs", 600).toInt(), 3600);
    }
    return txLimitSecs_;
}

// PTT on the shortest way to this radio: the Flex's own lane, else the queue.
void webServer::sendPtt(bool on, const QString &who)
{
    static const QMetaMethod flexTxSignal = QMetaMethod::fromSignal(&webServer::flexTx);
    if (isSignalConnected(flexTxSignal))
        emit flexTx(0, on, QDateTime::currentMSecsSinceEpoch(), who);
    else if (queue)
        queue->add(priorityImmediate, queueItem(funcTransceiverStatus, QVariant::fromValue<bool>(on), false, uchar(0)));
}

// Unkey at once, whoever holds it and whatever is going out: PTT and TUNE,
// with no terminator or end-of-over frame to wait for.
void webServer::unkeyNow(const char *why)
{
    const QString who = txHolderName();
    const bool tune = txKind_ == 1;
    qWarning().noquote() << "Web: unkeying -" << why << (who.isEmpty() ? QString() : "(" + who + ")");
    ++radeUnkeyGen_;
    if (ysfTxOn || ysfTxStartPending || ysfReleasing) {
        emit ysfTxAbort();
        ysfTxOn = ysfTxStartPending = ysfReleasing = ysfRekey = false;
        ysfReleaseClient.clear();
        if (ysfReleaseSafety) ysfReleaseSafety->stop();
        broadcastYsfStatus();
    }
    sendPtt(false, QStringLiteral("FlexWeb"));
    if (tune) emit flexTx(1, false, QDateTime::currentMSecsSinceEpoch(), QStringLiteral("FlexWeb"));
    setTxHolder(false, nullptr, 0);
    if (queue) queue->del(funcALCMeter, 0);
    setTxMeterPolling(false);
    QTimer::singleShot(0, this, [this]() { broadcastTxState(); updateAutoMon(); });
}

// Amp relays never switch with RF on them (punch list 104): its antenna,
// OPERATE and RESET wait until the station is off the air. STANDBY does not.
bool webServer::ampKeyedRefuses(QWebSocket *client, const char *what)
{
    if (!ampTxRig_ && !ampTxAir_ && !(ampOwnedByRig_ && (txHeld() || packetTxBusy))) return false;
    qCInfo(logWebServer) << "RF-KIT amplifier:" << what << "refused - the station is transmitting";
    QJsonObject o;
    o["type"] = "ampRefused";
    o["reason"] = "keyed";
    o["what"] = QString::fromLatin1(what);
    sendJsonTo(client, o);
    return true;
}

// Punch list 89: the pages served from amp.html, and the only ones a sign-in
// may return to besides the radio's. Empty = not one of them.
QString webServer::stationPage(const QString &name)
{
    for (const char *p : {"amp", "tuner", "station"})
        if (name == QLatin1String(p)) return name;
    return QString();
}

// The radio's TUNE carrier and on-air state for the amp / tuner page: its
// tuner TUNE follows the radio's TUNE, never MOX, as on the radio page.
// known = a Flex is connected (other radios do not report TUNE).
QJsonObject webServer::radioTuneJson() const
{
    QJsonObject o;
    o["type"] = "radioTune";
    o["known"] = !flexDspJson_.isEmpty();     // "tune" itself is absent until its first use
    o["tune"] = flexDspJson_.value("tune").toInt() != 0;
    o["onAir"] = remoteAir_;
    return o;
}

// Is this browser the one keying the radio - or, for the amp / tuner page,
// which never keys anything itself, the same operator's page?
bool webServer::holdsTx(QWebSocket *client) const
{
    if (!client || !pttClient) return false;
    if (client == pttClient) return true;
    const QString user = wsUser.value(client);
    return isAmpOnly(client) && !user.isEmpty() && !isGuest(client) && user == wsUser.value(pttClient);
}

void webServer::sendRadioTune()
{
    if (ampOnly_.isEmpty()) return;
    const QJsonObject o = radioTuneJson();
    for (QWebSocket *c : ampOnly_) sendJsonTo(c, o);
}

// Punch list 89: what the amp page needs on connect - who it is signed in
// as, whether an amp is configured, the amp's last state and the TX lock.
void webServer::sendAmpPageState(QWebSocket *client)
{
    QJsonObject info;
    info["type"] = "ampPageInfo";
    info["webUser"] = isAnonGuest(client) ? QStringLiteral("guest") : wsUser.value(client);
    info["guest"] = isGuest(client);
    info["role"] = wsRole.value(client);
    info["webLogin"] = webAuth::hasUsers();
    info["ampConfigured"] = !rfkitTarget_.isEmpty();
    info["target"] = rfkitTarget_;
    info["tunerConfigured"] = mfj_ != nullptr;
    sendJsonTo(client, info);
    sendJsonTo(client, radioTuneJson());
    if (!rfkitTarget_.isEmpty() && !ampJson_.isEmpty())
        sendJsonTo(client, ampJson_);
    if (!tunerJson_.isEmpty())
        sendJsonTo(client, tunerJson_);
    if (pttClient) {
        QJsonObject st;
        st["type"] = "txState";
        st["on"] = true;
        st["by"] = clientLabel(pttClient);
        st["mine"] = holdsTx(client);
        sendJsonTo(client, st);
    }
}

void webServer::sendCurrentState(QWebSocket *client)
{
    QJsonObject info = buildInfoJson();
    info["type"] = "rigInfo";
    info["ysf"] = ysfStatusJson();          // punch list 100
    info["txLimit"] = txLimitSecs();        // punch list 104
    addPagePrefsTo(info, client);
    if (!audioConfigured && !audioErrorReason.isEmpty()) {
        info["audioError"] = audioErrorReason;
    }
    info["remoteLogEnabled"] = wsjtxEnabled_;
    info["remoteLogTarget"] = wsjtxTarget_;
    info["remoteLogDecodes"] = wsjtxDecodes_;
    info["logbookPath"] = logbook_.path();
    info["logbookCount"] = logbook_.count();
    info["logbookPersistent"] = logbookPersistent_;
    // Web login: who this browser is signed in as ("" when login is off).
    info["webUser"] = isAnonGuest(client) ? QStringLiteral("guest") : wsUser.value(client);
    info["guest"] = isGuest(client);
    info["guestTune"] = isGuest(client) && guestMayTune(client);
    info["role"] = wsRole.value(client);
    info["webLogin"] = webAuth::hasUsers();
    info["txOpus"] = true;      // accepts 0x09 Opus voice frames (onWsBinaryMessage)
    // The browser adopts these on connect instead of pushing its own copy.
    info["stationCallsign"] = reporterCallsign;
    info["stationGrid"] = reporterGrid;
    info["reporterMessage"] = reporterMessage;
    // Punch list 93: the radio page shows the amp only on the radio that
    // owns it (the Flex); the /amp page shows it whatever is selected.
    info["ampConfigured"] = !rfkitTarget_.isEmpty() && ampOwnedByRig_;
    info["tunerConfigured"] = mfj_ != nullptr && tunerOwnedByRig_;
    addRadiosTo(info, client);

    sendJsonTo(client, info);
    sendJsonTo(client, remoteRxJson());     // punch list 103
    if (!rfkitTarget_.isEmpty() && ampOwnedByRig_ && !ampJson_.isEmpty())
        sendJsonTo(client, ampJson_);
    if (tunerOwnedByRig_ && !tunerJson_.isEmpty())
        sendJsonTo(client, tunerJson_);
    if (!flexDspJson_.isEmpty()) {
        QJsonObject d = flexDspJson_;
        flexNnrShown(d);
        d["type"] = "flexDsp";
        sendJsonTo(client, d);
    }
    if (nnrForThisRig())
        sendJsonTo(client, nnrStateJson());
    if (!fdvHeard_.isEmpty()) {
        QJsonObject h;
        h["type"] = "freedvHeard";
        h["list"] = fdvHeard_;
        sendJsonTo(client, h);
    }
    if (haveFlexMemories_) {
        QJsonObject m;
        m["type"] = "flexMemories";
        m["list"] = flexMemoriesJson_;
        sendJsonTo(client, m);
    }
    // The log itself is paged over REST; this only tells the browser to fetch page 1.
    sendJsonTo(client, logbookSummary());

    // Send current status
    if (rigCaps) {
        sendJsonTo(client, buildStatusJson());
    }

    // APRS station database — push the full set so the panel renders
    // immediately on reload instead of waiting for the next beacon to
    // arrive over the air.
    if (aprsProc) {
        sendJsonTo(client, aprsProc->snapshot());
    }
}

// The frequency / mode the rig is operating with. getVfoCommand() names the
// per-VFO cache (funcSelectedFreq / funcSelectedMode on an A/B rig); in
// memory mode it names the plain 03 / 04 reads instead, and the Icom
// commander files those replies under the Selected funcs too, so the named
// cache never fills there while the periodic 25 00 / 26 00 poll keeps the
// Selected one live with the recalled channel (IC-7300, measured). Anything
// that only looked at the named cache saw nothing in memory mode: setFilter
// silently did nothing (#138) and the status went out with null freq/mode.
// Only funcs the rig has are consulted: getCache() re-requests an empty slot.
cacheItem webServer::operatingFreqCache(const vfoCommandType &t)
{
    if (!queue || !rigCaps || t.freqFunc == funcNone) return cacheItem();
    cacheItem c = queue->getCache(t.freqFunc, t.receiver);
    if (!c.value.isValid() && rigCaps->commands.contains(funcSelectedFreq))
        c = queue->getCache(funcSelectedFreq, 0);
    if (!c.value.isValid() && rigCaps->commands.contains(funcFreq))
        c = queue->getCache(funcFreq, t.receiver);
    return c;
}

cacheItem webServer::operatingModeCache(const vfoCommandType &t)
{
    if (!queue || !rigCaps || t.modeFunc == funcNone) return cacheItem();
    cacheItem c = queue->getCache(t.modeFunc, t.receiver);
    if (!c.value.isValid() && rigCaps->commands.contains(funcSelectedMode))
        c = queue->getCache(funcSelectedMode, 0);
    if (!c.value.isValid() && rigCaps->commands.contains(funcMode))
        c = queue->getCache(funcMode, t.receiver);
    return c;
}

QJsonObject webServer::buildStatusJson()
{
    QJsonObject status;
    status["type"] = "status";
    // SPA fingerprint — lets a tab that survived a server upgrade (the
    // WebSocket auto-reconnects) notice the mismatch and reload itself.
    if (!spaBuildId.isEmpty())
        status["buildId"] = spaBuildId;

    vfoCommandType t = queue->getVfoCommand(vfoA, 0, false);

    // Frequency - keep current VFO frequency for backwards compat. The key is
    // always present: null before the first reply and while the rig has no
    // frequency to report (blank memory channel), never a bogus number.
    cacheItem freqCache = operatingFreqCache(t);
    status["frequency"] = freqCache.value.isValid()
                        ? freqJson(freqCache.value.value<freqt>())
                        : QJsonValue(QJsonValue::Null);

    // VFO A and VFO B frequencies (send both).
    // On cmd29 rigs (IC-7610 etc) the two VFOs are Main (rx=0) and Sub (rx=1),
    // both accessed via funcFreq with different receiver indices. On A/B rigs
    // (IC-7300 etc) funcSelectedFreq/funcUnselectedFreq are keyed by which
    // VFO is currently selected on the radio, NOT by the literal A/B labels —
    // so we have to consult rigState.vfo to map them back to A/B.
    // In memory mode those caches hold the recalled channel (both of them on
    // an IC-7300), so the VFO slots are left alone: the browser keeps the
    // values from before the recall and shows "frequency" instead (#108).
    bool cmd29 = rigCaps && rigCaps->hasCommand29;
    bool inMem = (queue->getState().vfo == vfoMem);
    if (cmd29) {
        vfoCommandType tA = queue->getVfoCommand(vfoA, 0, false);
        cacheItem freqCacheA = queue->getCache(tA.freqFunc, 0);
        if (freqCacheA.value.isValid() && !inMem) {
            status["vfoAFrequency"] = freqJson(freqCacheA.value.value<freqt>());
        }
        vfoCommandType tB = queue->getVfoCommand(vfoB, 1, false);
        cacheItem freqCacheB = queue->getCache(tB.freqFunc, 1);
        if (freqCacheB.value.isValid() && !inMem) {
            status["vfoBFrequency"] = freqJson(freqCacheB.value.value<freqt>());
        }
        status["selectedVfo"] = (queue->getState().vfo == vfoMem) ? "MEM"
                              : (queue->getState().vfo == vfoSub) ? "B" : "A";
    } else {
        bool bSelected = (queue->getState().vfo == vfoB);
        cacheItem selCache = queue->getCache(funcSelectedFreq, 0);
        cacheItem unselCache = queue->getCache(funcUnselectedFreq, 0);
        if (!selCache.value.isValid()) selCache = freqCache; // fall back to plain funcFreq
        if (selCache.value.isValid() && !inMem) {
            status[bSelected ? "vfoBFrequency" : "vfoAFrequency"] = freqJson(selCache.value.value<freqt>());
        }
        if (unselCache.value.isValid() && !inMem) {
            status[bSelected ? "vfoAFrequency" : "vfoBFrequency"] = freqJson(unselCache.value.value<freqt>());
        }
        status["selectedVfo"] = (queue->getState().vfo == vfoMem) ? "MEM"
                              : bSelected ? "B" : "A";
    }

    // Current memory channel number (for the browser's MEM tile) — last
    // channel select seen, from whichever select command this rig uses.
    if (queue->getState().vfo == vfoMem) {
        cacheItem memCh = queue->getCache(funcMemoryMode, 0);
        if (!memCh.value.isValid()) memCh = queue->getCache(funcMemorySelect, 0);
        bool ok = false;
        int ch = memCh.value.toInt(&ok);
        if (ok) status["memChannel"] = ch;
    }

    // Mode - same contract as frequency: keys always present, null when unknown.
    cacheItem modeCache = operatingModeCache(t);
    if (modeCache.value.isValid()) {
        modeInfo m = modeCache.value.value<modeInfo>();
        status["mode"] = modeJson(m);
        status["filter"] = filterJson(m);
    } else {
        status["mode"] = QJsonValue(QJsonValue::Null);
        status["filter"] = QJsonValue(QJsonValue::Null);
    }

    // S-Meter
    cacheItem smeter = queue->getCache(funcSMeter, 0);
    if (smeter.value.isValid()) {
        status["sMeter"] = smeter.value.toDouble();
    }

    // Power meter
    cacheItem power = queue->getCache(funcPowerMeter, 0);
    if (power.value.isValid()) {
        status["powerMeter"] = power.value.toDouble();
    }

    // SWR
    cacheItem swr = queue->getCache(funcSWRMeter, 0);
    if (swr.value.isValid()) {
        status["swrMeter"] = swr.value.toDouble();
    }

    // ALC
    cacheItem alc = queue->getCache(funcALCMeter, 0);
    if (alc.value.isValid()) {
        status["alcMeter"] = alc.value.toDouble();
    }

    // Switchable second TX bar (Comp / Vd / Id) — only one is ever polled.
    addTxMeterReadings(status);

    // TX status
    cacheItem txStatus = queue->getCache(funcTransceiverStatus, 0);
    if (txStatus.value.isValid()) {
        status["transmitting"] = txStatus.value.toBool();
    }

    // Power state (on/off)
    cacheItem powerState = queue->getCache(funcPowerControl, 0);
    if (powerState.value.isValid()) {
        rigPoweredOn = powerState.value.toBool();
    }
    status["powerState"] = rigPoweredOn;

    status["isLan"] = lanMode;
    status["lanConnected"] = lanConnected;

    // FreeDV
    status["freedv"] = freedvEnabled;
    if (freedvEnabled) {
        status["freedvMode"] = freedvModeName;
        status["freedvSync"] = freedvSync;
        status["freedvSNR"] = (double)freedvSNR;
        if (isRadeMode(freedvModeName)) {
            status["freedvFreqOffset"] = (double)freedvFreqOffset;
            status["freedvMistune"] = freedvMistune;
        }
    }

    // Reporter
    status["reporterEnabled"] = reporterEnabled;
    static const char *reporterStateNames[] = {"disconnected", "connecting", "connected", "error"};
    if (freedvReporter) {
        int s = static_cast<int>(freedvReporter->state());
        status["reporterState"] = QString(reporterStateNames[qBound(0, s, 3)]);
    }
    status["pskReporterEnabled"] = pskReporterEnabled;
    if (pskReporter) {
        int s = static_cast<int>(pskReporter->state());
        status["pskReporterState"] = QString(reporterStateNames[qBound(0, s, 3)]);
    }

    // AF Gain
    cacheItem afGain = queue->getCache(funcAfGain, 0);
    if (remoteAf_ >= 0) status["afGain"] = remoteAf_;     // the volume of the remote receiver / vote
    else if (afGain.value.isValid()) {
        status["afGain"] = afGain.value.toInt();
    }

    // RF Gain
    cacheItem rfGain = queue->getCache(funcRfGain, 0);
    if (rfGain.value.isValid()) {
        status["rfGain"] = rfGain.value.toInt();
    }

    // RF Power
    cacheItem rfPower = queue->getCache(funcRFPower, 0);
    if (rfPower.value.isValid()) {
        status["rfPower"] = rfPower.value.toInt();
    }

    // Squelch
    cacheItem squelch = queue->getCache(funcSquelch, 0);
    if (squelch.value.isValid()) {
        status["squelch"] = squelch.value.toInt();
    }

    // Mic Gain
    cacheItem micGain = queue->getCache(micLevelFunc(), 0);
    if (micGain.value.isValid()) {
        status["micGain"] = micGain.value.toInt();
    }

    // Split
    cacheItem split = queue->getCache(funcSplitStatus, 0);
    if (split.value.isValid()) {
        status["split"] = split.value.toBool();
    }

    // Repeater duplex direction and offset. getCache() re-requests anything
    // stale, so only ask on rigs that actually have the command — otherwise
    // every status tick burns an immediate queue slot the rig will reject.
    cacheItem duplex = queue->getCache(funcDuplexMode, 0);
    if (duplex.value.isValid()) {
        status["duplex"] = duplexModeName(duplex.value.value<duplexMode_t>());
    }
    if (rigCaps && rigCaps->commands.contains(funcReadFreqOffset)) {
        cacheItem dupOffset = queue->getCache(funcReadFreqOffset, 0);
        if (dupOffset.value.isValid()) {
            status["duplexOffset"] = (double)dupOffset.value.value<freqt>().Hz;
        }
    }

    // Repeater access tone (TONE / TSQL / DTCS)
    addToneStatus(status);

    // Monitor
    cacheItem mon = queue->getCache(funcMonitor, 0);
    if (mon.value.isValid()) status["monitor"] = mon.value.toBool();
    cacheItem monGain = queue->getCache(funcMonitorGain, 0);
    if (monGain.value.isValid()) status["monitorGain"] = monGain.value.toInt();

    // Speech compressor and its level - only asked on rigs that have them
    // (getCache() re-requests a miss).
    if (rigCaps && rigCaps->commands.contains(funcCompressor)) {
        cacheItem comp = queue->getCache(funcCompressor, 0);
        if (comp.value.isValid()) status["compressor"] = comp.value.toBool();
    }
    if (rigCaps && rigCaps->commands.contains(funcCompressorLevel)) {
        cacheItem compLevel = queue->getCache(funcCompressorLevel, 0);
        if (compLevel.value.isValid()) status["compLevel"] = compLevel.value.toInt();
    }

    // Tuner (0=off, 1=on, 2=tuning)
    cacheItem tuner = queue->getCache(funcTunerStatus, 0);
    if (tuner.value.isValid()) status["tuner"] = tuner.value.toInt();

    // Preamp
    cacheItem preamp = queue->getCache(funcPreamp, 0);
    if (preamp.value.isValid()) status["preamp"] = preamp.value.toInt();

    // Antenna selector (+ RX antenna flag) — only cached on rigs that have one
    cacheItem antCache = queue->getCache(funcAntenna, 0);
    if (antCache.value.isValid() && !strcmp(antCache.value.typeName(), "antennaInfo")) {
        antennaInfo ant = antCache.value.value<antennaInfo>();
        status["antenna"] = ant.antenna;
        status["rxAntenna"] = ant.rx;
    }

    // Auto Notch
    cacheItem anf = queue->getCache(funcAutoNotch, 0);
    if (anf.value.isValid()) status["autoNotch"] = anf.value.toBool();

    // Noise Blanker
    cacheItem nb = queue->getCache(funcNoiseBlanker, 0);
    if (nb.value.isValid()) status["nb"] = nb.value.toBool();

    // Noise Reduction
    cacheItem nr = queue->getCache(funcNoiseReduction, 0);
    if (nr.value.isValid()) status["nr"] = nr.value.toBool();

    // AGC time constant: 0 off (Flex), 1 fast, 2 mid, 3 slow
    cacheItem agcSt = queue->getCache(funcAGC, 0);
    if (agcSt.value.isValid()) status["agc"] = agcSt.value.toInt();

    // IF Filter Width
    cacheItem fw = queue->getCache(funcFilterWidth, 0);
    if (fw.value.isValid()) status["filterWidth"] = fw.value.toInt();

    // PBT Inner/Outer
    cacheItem pbtIn = queue->getCache(funcPBTInner, 0);
    if (pbtIn.value.isValid()) status["pbtInner"] = pbtIn.value.toInt();
    cacheItem pbtOut = queue->getCache(funcPBTOuter, 0);
    if (pbtOut.value.isValid()) status["pbtOuter"] = pbtOut.value.toInt();

    // Filter Shape
    cacheItem fs = queue->getCache(funcFilterShape, 0);
    if (fs.value.isValid()) status["filterShape"] = fs.value.toInt();

    // CW pitch (Hz): the browser sidetone follows it
    if (rigCaps && rigCaps->commands.contains(funcCwPitch)) {
        cacheItem cp = queue->getCache(funcCwPitch, 0);
        if (cp.value.isValid()) status["cwPitch"] = cp.value.toInt();
    }

    // Spectrum span
    cacheItem spanCache = queue->getCache(funcScopeSpan, 0);
    if (spanCache.value.isValid() && rigCaps) {
        centerSpanData span = spanCache.value.value<centerSpanData>();
        for (int i = 0; i < (int)rigCaps->scopeCenterSpans.size(); i++) {
            if (rigCaps->scopeCenterSpans.at(i).reg == span.reg) {
                status["spanIndex"] = i;
                break;
            }
        }
    }
    cacheItem scopeModeCache = queue->getCache(funcScopeMode, 0);
    if (scopeModeCache.value.isValid())
        status["scopeMode"] = (int)scopeModeCache.value.value<uchar>();

    return status;
}

void webServer::receiveCache(cacheItem item)
{
    // Tone state is mirrored here, ahead of the no-clients shortcut below: the
    // REST status and a memory write both need it whether or not a browser is
    // attached. Nothing in this block may call back into the queue — see the
    // note on these members in webserver.h.
    switch (item.command) {
    case funcToneSquelchType:
        toneModeCache = item.value.value<rptrAccessData>().accessMode;
        break;
    case funcRepeaterTone: toneFlagTone = item.value.toBool(); break;
    case funcRepeaterTSQL: toneFlagTsql = item.value.toBool(); break;
    case funcRepeaterDTCS: toneFlagDtcs = item.value.toBool(); break;
    case funcTunerStatus: tunerRejected = false; break;   // the rig answered: it has a tuner
    case funcAfGain:
        if (item.receiver != 0) break;
        radioAf_ = qBound(0, item.value.toInt(), 255);
        // (A Flex reports one before it has a slice: onFlexDspState.)
        if (rigCaps && rigCaps->manufacturer != manufFlexRadio) remoteRigTalks();
        break;
    // NNR (nnrRx) runs on voice modes, not while transmitting
    case funcMode:
    case funcModeGet:
    case funcModeSet:
    case funcSelectedMode:
        if (item.receiver == 0) nnrModeKind_ = int(item.value.value<modeInfo>().mk);
        break;
    case funcTransceiverStatus:
        nnrTx_ = item.value.toBool();
        updateTunerTx();
        if (ampTxRig_ != (nnrTx_ && ampOwnedByRig_)) { ampTxRig_ = nnrTx_ && ampOwnedByRig_; updateAmpTx(); }
        // Not here: a queue call from inside receiveCache can deadlock on
        // an echo (CLAUDE.md, BAND picker) - posted, it runs after return.
        if (nnrTx_ != txMetersPolled_)
            QMetaObject::invokeMethod(this, [this, tx = nnrTx_]() { setTxMeterPolling(tx); }, Qt::QueuedConnection);
        // (300 ms: the last audio out of the drain, and no stale report.)
        if (!nnrTx_ && freedvTxActive) QTimer::singleShot(300, this, &webServer::freedvTxIdle);
        break;
    // The tone scan reads the squelch, not the browser, so it too is serviced
    // before that shortcut — otherwise a sweep whose last client walked away
    // would run to exhaustion without noticing it had found the tone. Only the
    // rig ever reports this register, so this slot is always reached through a
    // queued connection here and the queue calls below are safe.
    default:
        break;
    }

    // What a remote receiver is tuned to follows the radio whether or not a
    // browser is attached: the radio reports its frequency once on connect,
    // so a vote started by a page that loaded after that was sent 0 Hz and
    // every UberSDR / KiwiSDR refused it ("Frequency 0 Hz is out of range").
    {
        const bool mine = !(rigCaps && rigCaps->hasCommand29) || item.receiver == activeReceiver;
        switch (item.command) {
        case funcFreq: case funcFreqGet: case funcFreqSet: case funcFreqTR: case funcSelectedFreq:
            if (mine) {
                const freqt f = item.value.value<freqt>();
                if (f.Hz && qint64(f.Hz) != remoteHz_) {
                    remoteHz_ = qint64(f.Hz); remoteRxApplyBand(); remoteRxRetune();
                }
            }
            break;
        case funcMode: case funcModeGet: case funcModeSet: case funcModeTR: case funcSelectedMode:
            if (mine) {
                const modeInfo m = item.value.value<modeInfo>();
                if (m.reg != 0xff && modeToString(m) != remoteMode_) { remoteMode_ = modeToString(m); remoteRxRetune(); }
            }
            break;
        case funcFilterWidth:
            if (item.value.toInt() != remoteWidth_) { remoteWidth_ = item.value.toInt(); remoteRxRetune(); }
            break;
        case funcCwPitch:
            if (item.value.toInt() > 0 && item.value.toInt() != remoteCwPitch_) { remoteCwPitch_ = item.value.toInt(); remoteRxRetune(); }
            break;
        default:
            break;
        }
    }

    if (wsClients.isEmpty()) return;

    QJsonObject update;
    update["type"] = "update";

    funcs func = item.command;

    // A dual-receiver rig (IC-7610, IC-9700, ...) is polled for these on Main
    // and Sub in turn, but the page has one control each and sets Main
    // (receiver 0). Sub's reading would overwrite the button between polls:
    // PRE set on Main snapped back to Sub's OFF, ATT showed Sub's (punch
    // list 97). Frequency, mode and the S meter are handled in their cases.
    if (item.receiver != 0) {
        switch (func) {
        case funcPreamp: case funcAttenuator: case funcAntenna:
        case funcRfGain: case funcSquelch: case funcAfGain:
        case funcNoiseBlanker: case funcNoiseReduction: case funcAGC:
        case funcIPPlus: case funcFilterWidth: case funcPBTInner: case funcPBTOuter:
        case funcScopeMode: case funcScopeSpan: case funcScopeSpeed: case funcScopeHold:
            return;
        default:
            break;
        }
    }

    // Map various freq/mode funcs to canonical names
    if (func == funcFreqTR || func == funcSelectedFreq || func == funcFreq) {
        func = funcFreq;
    } else if (func == funcModeTR || func == funcSelectedMode || func == funcMode) {
        func = funcMode;
    }

    switch (func) {
    case funcFreq:
    case funcFreqGet:
    case funcFreqSet:
    {
        // After canonicalization above, this case also handles funcFreqTR
        // and funcSelectedFreq. On cmd29 rigs the receiver index in
        // item.receiver is authoritative (0=Main/A, 1=Sub/B); on non-cmd29
        // rigs the freq belongs to whichever VFO we currently track as
        // active. The local mirror (activeVfoLocal/activeReceiver) is
        // updated by the VFO-selection cases below and from the WebSocket
        // selectVFO handler — never via queue->getState() from this slot
        // (would re-enter the queue mutex; see issue #31 / 126f0f0c).
        freqt f = item.value.value<freqt>();
        QJsonValue hz = freqJson(f);
        bool cmd29 = rigCaps && rigCaps->hasCommand29;
        bool isActive = cmd29 ? (item.receiver == activeReceiver) : true;
        if (memModeLocal) {
            // Memory mode: the operating band reports the recalled channel,
            // which belongs to neither VFO slot, and the other band's read
            // answers with the channel too (IC-7300, measured) so it says
            // nothing about that VFO. Only the operating frequency goes out;
            // the VFO slots keep what they held before the recall (#108).
            if (!isActive) return;
        } else if (cmd29) {
            update[item.receiver == 1 ? "vfoBFrequency" : "vfoAFrequency"] = hz;
        } else {
            bool activeIsB = (activeVfoLocal == vfoB);
            update[activeIsB ? "vfoBFrequency" : "vfoAFrequency"] = hz;
        }
        if (isActive) {
            update["frequency"] = hz;
            // Reporters keep the last real frequency while the rig has none.
            if (f.Hz && freedvReporter) freedvReporter->updateFrequency(f.Hz);
            if (f.Hz && pskReporter) pskReporter->updateFrequency(f.Hz);
        }
        break;
    }
    case funcUnselectedFreq:
    {
        // Non-cmd29 rigs report the inactive VFO's freq via this func.
        // cmd29 rigs use receiver-indexed funcFreq, handled above.
        if (rigCaps && rigCaps->hasCommand29) return;
        if (memModeLocal) return; // echoes the recalled channel, see funcFreq
        freqt f = item.value.value<freqt>();
        bool activeIsB = (activeVfoLocal == vfoB);
        update[activeIsB ? "vfoAFrequency" : "vfoBFrequency"] = freqJson(f);
        break;
    }
    case funcSelectVFO:
    {
        vfo_t v = item.value.value<vfo_t>();
        if (v == vfoUnknown) return;
        if (v == vfoMem) {
            // Memory mode: report it, but keep activeVfoLocal pointing at the
            // last real VFO so command targeting (and a later switch back to
            // VFO mode) still lands on it.
            memModeLocal = true;
            update["selectedVfo"] = "MEM";
            break;
        }
        bool isB = (v == vfoB || v == vfoSub);
        memModeLocal = false;
        activeVfoLocal = v;
        activeReceiver = isB ? 1 : 0;
        update["selectedVfo"] = isB ? "B" : "A";
        break;
    }
    case funcMemoryMode:
    case funcMemorySelect:
    {
        // Channel-select value (recall, MC reply, CI-V 08 echo) — surface the
        // current memory channel number for the browser's MEM indicator.
        bool ok = false;
        int ch = item.value.toInt(&ok);
        if (!ok) return;
        update["memChannel"] = ch;
        break;
    }
    case funcVFOASelect:
    case funcVFOMainSelect:
        activeVfoLocal = (rigCaps && rigCaps->hasCommand29) ? vfoMain : vfoA;
        activeReceiver = 0;
        memModeLocal = false;
        update["selectedVfo"] = "A";
        break;
    case funcVFOBSelect:
    case funcVFOSubSelect:
        activeVfoLocal = (rigCaps && rigCaps->hasCommand29) ? vfoSub : vfoB;
        activeReceiver = 1;
        memModeLocal = false;
        update["selectedVfo"] = "B";
        break;
    case funcMode:
    case funcModeGet:
    case funcModeSet:
    {
        // cmd29 rigs report Main and Sub in turn: only the receiver the page
        // operates (and setMode targets) is shown, as for the frequency.
        // Sub's mode used to snap the mode back after every change (punch
        // list 97).
        if (rigCaps && rigCaps->hasCommand29 && item.receiver != activeReceiver) return;
        modeInfo m = item.value.value<modeInfo>();
        update["mode"] = modeJson(m);
        update["filter"] = filterJson(m);
        // FreeDV/RADE only makes sense on voice-carrying modes. If the rig
        // (or the user) switches to CW/RTTY/PSK/etc, tear it down so it
        // doesn't keep trying to decode/encode through a non-audio modem.
        if (ysfEnabled && !ysfModeOk(m.name) && QDateTime::currentMSecsSinceEpoch() > ysfModeGraceUntil
                && !(rigCaps && rigCaps->hasCommand29 && item.receiver != activeReceiver))
            QMetaObject::invokeMethod(this, [this]() { setYsfEnabled(false, "mode left FM"); }, Qt::QueuedConnection);
        if (freedvEnabled && !isFreeDVCompatibleMode(m.mk)) {
            // Off the air first, or the open mic goes out in the new mode.
            // Posted: this runs with the queue's mutex held.
            if (txHeld()) QMetaObject::invokeMethod(this, [this]() { if (txHeld()) unkeyNow("the mode left FreeDV / RADE while transmitting"); }, Qt::QueuedConnection);
            qCInfo(logWebServer) << "Disabling FreeDV: mode changed to"
                                 << modeToString(m) << "which is not voice-compatible";
            disableFreeDV();
            QJsonObject notify;
            notify["type"] = "freedvStatus";
            notify["enabled"] = false;
            notify["freedvMode"] = freedvModeName;
            notify["freedvSync"] = false;
            notify["freedvSNR"] = 0.0;
            if (isRadeMode(freedvModeName))
                notify["freedvFreqOffset"] = 0.0;
            sendJsonToAll(notify);
        }
        break;
    }
    case funcSMeter:
        // A dual-receiver rig reports Main and Sub in turn. The page has one
        // meter and the periodic "meters" message reads receiver 0, so push
        // only that one — otherwise the reading flips between the two.
        if (item.receiver != 0) return;
        update["sMeter"] = item.value.toDouble();
        break;
    case funcPowerMeter:
        update["powerMeter"] = item.value.toDouble();
        break;
    case funcSWRMeter:
        update["swrMeter"] = item.value.toDouble();
        break;
    case funcALCMeter:
        update["alcMeter"] = item.value.toDouble();
        break;
    case funcCompMeter:
        update["compMeter"] = item.value.toDouble();
        break;
    case funcVdMeter:
        update["vdMeter"] = item.value.toDouble();
        break;
    case funcIdMeter:
        update["idMeter"] = item.value.toDouble();
        break;
    case funcTransceiverStatus:
        update["transmitting"] = item.value.toBool();
        // Punch list 100: the radio unkeyed elsewhere (TX timeout, another
        // control) while YSF was sending - stop the modulation. Only after it
        // was seen transmitting: a stale report can follow the key-up.
        if (ysfTxOn && item.value.toBool()) ysfAirSeen = true;
        if (!item.value.toBool() && ysfTxOn && ysfAirSeen && !ysfReleasing)
            QMetaObject::invokeMethod(this, [this]() {
                if (ysfTxOn && !ysfReleasing) { emit ysfTxAbort(); ysfTxOn = false; broadcastYsfStatus(); }
            }, Qt::QueuedConnection);
        if (freedvReporter) freedvReporter->updateTx(freedvModeName, item.value.toBool());
        break;
    case funcAfGain:
        update["afGain"] = remoteAf_ >= 0 ? remoteAf_ : item.value.toInt();
        break;
    case funcRfGain:
        update["rfGain"] = item.value.toInt();
        break;
    case funcRFPower:
        update["rfPower"] = item.value.toInt();
        break;
    case funcSquelch:
        update["squelch"] = item.value.toInt();
        break;
    case funcUSBModLevel:
    case funcLANModLevel:
        if (item.command != micLevelFunc()) break;
        update["micGain"] = item.value.toInt();
        break;
    case funcScopeWaveData:
    {
        // Send spectrum data as binary message for efficiency
        scopeData sd = item.value.value<scopeData>();
        if (!sd.valid || sd.data.isEmpty()) return;

        // Binary format: [msgType(1)] [scopeMode(1)] [outOfRange(1)] [padding(1)] [startFreq float32(4)] [endFreq float32(4)] [data(N)]
        // scopeMode: 0 Center, 1 Fixed, 2 Scroll-C, 3 Scroll-F (rig 0x27 0x14).
        // outOfRange: 1 when the VFO is outside a Fixed window; data is then all zero.
        QByteArray msg;
        msg.resize(12 + sd.data.size());
        msg[0] = 0x01;  // msgType: spectrum data
        msg[1] = static_cast<char>(sd.mode);
        msg[2] = sd.oor ? 1 : 0;
        msg[3] = 0;     // padding

        float startF = static_cast<float>(sd.startFreq);
        float endF = static_cast<float>(sd.endFreq);
        memcpy(msg.data() + 4, &startF, 4);
        memcpy(msg.data() + 8, &endF, 4);
        memcpy(msg.data() + 12, sd.data.constData(), sd.data.size());

        sendBinaryToAll(msg);
        return; // Don't send as JSON
    }
    case funcMonitor:
        update["monitor"] = item.value.toBool();
        break;
    case funcMonitorGain:
        update["monitorGain"] = item.value.toInt();
        break;
    case funcCompressor:
        update["compressor"] = item.value.toBool();
        break;
    case funcCompressorLevel:
        update["compLevel"] = item.value.toInt();
        break;
    case funcSSBTXBass: case funcSSBTXTreble: case funcAMTXBass: case funcAMTXTreble:
    case funcFMTXBass: case funcFMTXTreble: case funcSSBRXBass: case funcSSBRXTreble:
    case funcAMRXBass: case funcAMRXTreble: case funcFMRXBass: case funcFMRXTreble:
    case funcSSBTXBandwidth: {
        const char *k = toneCtlKey(item.command);
        if (!k) break;
        QJsonObject tc;
        tc[k] = item.value.toInt();
        update["toneCtl"] = tc;
        break;
    }
    case funcSplitStatus:
        update["split"] = item.value.toBool();
        break;
    case funcDuplexMode:
        update["duplex"] = duplexModeName(item.value.value<duplexMode_t>());
        break;
    // Whichever dialect reported, re-derive the one mode the browser knows.
    case funcToneSquelchType:
    case funcRepeaterTone:
    case funcRepeaterTSQL:
    case funcRepeaterDTCS:
        scheduleToneModeNotify();
        return;
    case funcToneFreq:
        update["toneFreq"] = item.value.value<toneInfo>().tone;
        break;
    case funcTSQLFreq:
        update["tsqlFreq"] = item.value.value<toneInfo>().tone;
        break;
    case funcDTCSCode:
    {
        toneInfo t = item.value.value<toneInfo>();
        update["dtcsCode"] = t.tone;
        update["dtcsPolarity"] = (t.tinv ? 2 : 0) | (t.rinv ? 1 : 0);
        break;
    }
    case funcReadFreqOffset:
    case funcSendFreqOffset:
        update["duplexOffset"] = (double)item.value.value<freqt>().Hz;
        break;
    case funcTunerStatus:
        update["tuner"] = item.value.toInt();  // 0=off, 1=on, 2=tuning
        update["hasTuner"] = true;             // a value proves the tuner is there
        break;
    case funcPreamp:
        update["preamp"] = item.value.toInt();
        break;
    case funcAttenuator:
        update["attenuator"] = item.value.toInt();
        break;
    case funcAntenna:
    {
        antennaInfo ant = item.value.value<antennaInfo>();
        update["antenna"] = ant.antenna;
        update["rxAntenna"] = ant.rx;
        break;
    }
    case funcAutoNotch:
        update["autoNotch"] = item.value.toBool();
        break;
    case funcNoiseBlanker:
        update["nb"] = item.value.toBool();
        break;
    case funcNoiseReduction:
        update["nr"] = item.value.toBool();
        break;
    case funcFilterWidth:
        update["filterWidth"] = item.value.toInt();
        break;
    case funcPBTInner:
        update["pbtInner"] = item.value.toInt();
        break;
    case funcAGC:
        update["agc"] = item.value.toInt();
        break;
    case funcPBTOuter:
        update["pbtOuter"] = item.value.toInt();
        break;
    case funcCwPitch:
        update["cwPitch"] = item.value.toInt();
        break;
    case funcFilterShape:
        update["filterShape"] = item.value.toInt();
        break;
    case funcScopeSpan:
    {
        centerSpanData span = item.value.value<centerSpanData>();
        if (rigCaps) {
            for (int i = 0; i < (int)rigCaps->scopeCenterSpans.size(); i++) {
                if (rigCaps->scopeCenterSpans.at(i).reg == span.reg) {
                    update["spanIndex"] = i;
                    update["spanName"] = span.name;
                    break;
                }
            }
        }
        break;
    }
    case funcScopeMode:
        // Polled and read back after every set, so a change made on the rig's
        // own MENU reaches the browser between spectrum frames.
        update["scopeMode"] = (int)item.value.value<uchar>();
        break;
    case funcPowerControl:
        rigPoweredOn = item.value.toBool();
        update["powerState"] = rigPoweredOn;
        noteRadioPower(rigPoweredOn);
        break;
    case funcBandStackReg:
    {
        // Band stacking register reply for a setBand request. Our own
        // request (freq 0) is echoed back through the cache on this thread
        // with the queue mutex held, so it must leave without touching the
        // queue; the real reply comes from the rig thread (queued).
        if (strcmp(item.value.typeName(), "bandStackType") != 0) return;
        if (bsrWriteEchoPending) { bsrWriteEchoPending = false; return; }   // our write, echoed
        const bandStackType bsr = item.value.value<bandStackType>();
        if (bsr.freq.Hz == 0) return;                                        // our read, echoed
        if (pendingBsrSave.bsr == bsr.band && pendingBsrSave.reg == bsr.reg) {
            // The register being left: write it back with the VFO we had.
            bandStackType w = bsr;
            w.freq.Hz = pendingBsrSave.hz;
            w.freq.MHzDouble = pendingBsrSave.hz / 1.0E6;
            w.mode = pendingBsrSave.mode;
            w.filter = pendingBsrSave.filter;
            pendingBsrSave = {};
            qCInfo(logWebServer) << "setBand: storing" << w.freq.Hz << "Hz mode" << w.mode << "filter" << w.filter
                                 << "in register" << w.band << "/" << w.reg;
            bsrWriteEchoPending = true;
            queue->add(priorityImmediate, queueItem(funcBandStackReg, QVariant::fromValue<bandStackType>(w), false, 0));
            return;
        }
        qCInfo(logWebServer) << "setBand: register" << bsr.band << "/" << bsr.reg
                             << "->" << bsr.freq.Hz << "Hz mode" << bsr.mode << "filter" << bsr.filter;
        // Data mode is deliberately not restored: wfweb owns data mode itself.
        applyMemoryToVfo(qint64(bsr.freq.Hz), bsr.mode, bsr.filter, 0);
        return;
    }
    case funcMemoryContents:
    {
        // Only process actual memory data from the radio (memoryType),
        // not our own queued request values (uint) echoed back via cache.
        if (strcmp(item.value.typeName(), "memoryType") != 0) {
            return;
        }
        memoryType mem = item.value.value<memoryType>();
        quint32 key = (quint32(mem.group) << 16) | mem.channel;
        bool empty = mem.del || (mem.frequency.Hz == 0 && mem.mode == 0);
        if (empty) {
            memories.remove(key);
        } else {
            memories[key] = mem;
        }
        // Anything the running scan hears about its group survives the
        // reconcile at scan end — including a channel saved or renamed while
        // the scan was already past it (the write echoes back through the
        // cache with the contents we sent).
        if (memoryScanActive && !mem.del && int(mem.group) == memoryScanGroup)
            memoryScanSeen.insert(key);
        // A reply belongs to the running scan only if it matches the group and
        // channel we are waiting on; a late reply from before a scan restart
        // (e.g. a group switch) must not stop the timer or advance the counter.
        // Our own clear echoes back as a deleted entry and says nothing about
        // what the rig holds, so it neither stops the timer nor advances the
        // scan: the rig's own reply, or the 500 ms timeout, does that.
        bool scanReply = memoryScanActive && !mem.del
                && int(mem.group) == memoryScanGroup
                && int(mem.channel) == memoryScanCurrent;
        if (scanReply && memoryScanTimer) memoryScanTimer->stop();
        // Broadcast to clients (only non-empty channels)
        if (!empty) {
            QJsonObject memUpdate;
            memUpdate["type"] = "memoryChannel";
            memUpdate["memory"] = memoryToJson(mem);
            sendJsonToAll(memUpdate);
        }
        if (scanReply) scanNextMemory();
        return; // Don't send as generic update
    }
    default:
        return; // Don't send updates for unhandled funcs
    }

    sendJsonToAll(update);
}

void webServer::sendPeriodicStatus()
{
    if (wsClients.isEmpty() || !rigCaps) return;

    // Reconcile the local active-VFO mirror with the queue's authoritative
    // rigState. Cheap, off the receiveCache hot path, and recovers any drift
    // from rig-initiated VFO changes that didn't echo back via transceive.
    // vfoMem is deliberately not mirrored: activeVfoLocal keeps the last real
    // VFO for command targeting, while the MEM indicator itself stays fresh
    // because buildStatusJson() reads rigState.vfo directly on every tick.
    if (queue) {
        vfo_t qv = queue->getState().vfo;
        memModeLocal = (qv == vfoMem);
        if (qv != vfoUnknown && qv != vfoMem && qv != activeVfoLocal) {
            activeVfoLocal = qv;
            activeReceiver = (qv == vfoB || qv == vfoSub) ? 1 : 0;
        }
    }

    // The duplex offset is asked for nowhere else: buildStatusJson() runs only
    // when a browser connects, so the one request it makes lands while the
    // cache is still cold and nothing ever retries. The rig also keeps a
    // separate offset per band, so a band change silently replaces it. Poll it
    // on a slow tick — getCache() re-requests only what has gone stale, and
    // receiveCache() pushes duplexOffset to clients when it changes.
    // The tuner status rides the same tick on rigs whose .rig file does not
    // poll it: a TUNER press on the rig's own panel would otherwise never
    // reach the browser, and it is the evidence the NAK back-off needs to
    // hide the tile on an IC-705 with no AH-705 (see tunerRejected).
    if (queue && rigCaps && ++slowPollTick % 25 == 0) {   // 200 ms tick -> 5 s
        if (rigCaps->commands.contains(funcReadFreqOffset))
            queue->getCache(funcReadFreqOffset, 0);
        if (rigCaps->commands.contains(funcTunerStatus))
            queue->getCache(funcTunerStatus, 0);
        // Said at once while someone watches, not when the next one is due.
        if (aprsProc && aprsProc->beaconEnabled() && !packetTxBusy) aprsBeaconOnFrequency();
    }

    // Request meter updates by querying current cache values
    QJsonObject status;
    status["type"] = "meters";

    // A Flex pushes every S-meter reading as it arrives (the 'update'
    // message). Re-sending the cached one here put an older reading between
    // the live ones and made the meter stutter (punch list 18); polled rigs
    // still get theirs from this tick.
    if (!(rigCaps && rigCaps->manufacturer == manufFlexRadio)) {
        cacheItem smeter = queue->getCache(funcSMeter, 0);
        if (smeter.value.isValid()) {
            status["sMeter"] = smeter.value.toDouble();
        }
    }

    cacheItem power = queue->getCache(funcPowerMeter, 0);
    if (power.value.isValid()) {
        status["powerMeter"] = power.value.toDouble();
    }

    cacheItem swr = queue->getCache(funcSWRMeter, 0);
    if (swr.value.isValid()) {
        status["swrMeter"] = swr.value.toDouble();
    }

    cacheItem alc = queue->getCache(funcALCMeter, 0);
    if (alc.value.isValid()) {
        status["alcMeter"] = alc.value.toDouble();
    }

    addTxMeterReadings(status);

    cacheItem txStatus = queue->getCache(funcTransceiverStatus, 0);
    if (txStatus.value.isValid()) {
        status["transmitting"] = txStatus.value.toBool();
    }

    // Include FreeDV/RADE stats when active (5Hz update rate)
    if (freedvEnabled) {
        status["freedvSync"] = freedvSync;
        status["freedvSNR"] = (double)freedvSNR;
        if (isRadeMode(freedvModeName)) {
            status["freedvFreqOffset"] = (double)freedvFreqOffset;
            status["freedvMistune"] = freedvMistune;
        }
    }

    sendJsonToAll(status);
}

void webServer::sendJsonToAll(const QJsonObject &obj)
{
    QByteArray data = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    // Punch list 89: the amp page gets the amp's own messages and the ones
    // its controls depend on, not the radio's stream of updates and meters.
    bool forAmpPage = false;
    if (!ampOnly_.isEmpty()) {
        const QString t = obj.value(QStringLiteral("type")).toString();
        forAmpPage = t == QLatin1String("amp") || t == QLatin1String("ampRefused")
                  || t == QLatin1String("txState") || t == QLatin1String("serverLoad")
                  || t == QLatin1String("radioSwitched")
                  || t == QLatin1String("tuner");
    }
    // Punch list 93: amp messages reach the radio page only while the
    // selected radio owns the amp; the tuner's likewise.
    bool ampMsg = false;
    if (!ampOwnedByRig_ || !tunerOwnedByRig_) {
        const QString t = obj.value(QStringLiteral("type")).toString();
        ampMsg = (!ampOwnedByRig_ && (t == QLatin1String("amp") || t == QLatin1String("ampRefused")))
              || (!tunerOwnedByRig_ && t == QLatin1String("tuner"));
    }
    for (QWebSocket *client : wsClients) {
        if (!forAmpPage && ampOnly_.contains(client)) continue;
        if (ampMsg && !ampOnly_.contains(client)) continue;
        client->sendTextMessage(QString::fromUtf8(data));
    }
}

void webServer::sendJsonTo(QWebSocket *client, const QJsonObject &obj)
{
    if (!client) return;         // rigctld and REST key through the same commands without a browser
    QByteArray data = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    client->sendTextMessage(QString::fromUtf8(data));
}

void webServer::sendBinaryToAll(const QByteArray &data)
{
    for (QWebSocket *client : wsClients) {
        if (ampOnly_.contains(client)) continue;   // scope / spectrum: not on the amp page
        if (wsBacklog(client) > kWsMaxScopeBacklog) continue;
        client->sendBinaryMessage(data);
    }
}

void webServer::sendBinaryToAudioClients(const QByteArray &data)
{
    // While a browser transmits, receive audio (0x02) goes to the other
    // browsers only if they chose to hear the radio's monitor ("air"); the
    // operator hears it unless MON was switched on just for the listeners.
    const bool rxAudio = !data.isEmpty() && quint8(data[0]) == 0x02;
    for (QWebSocket *client : audioClients) {
        if (rxAudio && !rxAudioWanted(client)) continue;
        // Opus browsers get this receive audio from sendRxOpus below.
        if (rxAudio && quint8(data[1]) == 0x00 && opusClients.contains(client)) continue;
        if (wsBacklog(client) > kWsMaxAudioBacklog) continue;
        client->sendBinaryMessage(data);
    }
    if (rxAudio && data.size() > 6 && quint8(data[1]) == 0x00 && !opusClients.isEmpty())
        sendRxOpus(data.mid(6));
}

void webServer::onTalkFrame(QWebSocket *from, const QByteArray &pcm)
{
    if (pcm.size() < 2 || pcm.size() > 48000) return;
    if (!talkerId.contains(from)) {
        if (nextTalkerId == 0) nextTalkerId = 1;
        talkerId.insert(from, nextTalkerId++);
    }
    const bool started = !talkLastMs.contains(from);
    talkLastMs.insert(from, QDateTime::currentMSecsSinceEpoch());
    if (started) {
        qInfo().noquote() << "Web: intercom -" << clientLabel(from) << "is talking";
        broadcastTalkers();
    }
    if (!talkTimer) {
        // A talker who stops sending (TALK off, tab closed) drops off after 0.5 s.
        talkTimer = new QTimer(this);
        talkTimer->setInterval(250);
        connect(talkTimer, &QTimer::timeout, this, [this]() {
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            bool changed = false;
            for (auto it = talkLastMs.begin(); it != talkLastMs.end();) {
                if (now - it.value() > 500) { it = talkLastMs.erase(it); changed = true; }
                else ++it;
            }
            if (changed) broadcastTalkers();
            if (talkLastMs.isEmpty()) talkTimer->stop();
        });
    }
    if (!talkTimer->isActive()) talkTimer->start();

    QByteArray msg(6, 0);
    msg[0] = 0x07;
    msg[1] = char(talkerId.value(from));
    const quint16 seq = audioSeq++;
    const quint16 rateDiv = 48;              // browser mic frames are 48 kHz
    memcpy(msg.data() + 2, &seq, 2);
    memcpy(msg.data() + 4, &rateDiv, 2);
    msg.append(pcm);
    for (QWebSocket *c : audioClients)
        if (c != from && wsBacklog(c) <= kWsMaxAudioBacklog) c->sendBinaryMessage(msg);
}

void webServer::broadcastTalkers()
{
    scheduleClientsBroadcast();
    QJsonArray who;
    for (auto it = talkLastMs.constBegin(); it != talkLastMs.constEnd(); ++it)
        who.append(clientLabel(it.key()));
    for (QWebSocket *c : wsClients) {
        if (isAmpOnly(c)) continue;
        QJsonObject o;
        o["type"] = "talkers";
        o["who"] = who;
        o["me"] = talkLastMs.contains(c);
        sendJsonTo(c, o);
    }
}

bool webServer::rxAudioWanted(QWebSocket *client) const
{
    // A remote receiver with MUTE ON TX off: everyone hears this station on it.
    if (remoteRxActive() && !remoteMuteTx_) return true;
    if (pttClient && wsClients.contains(pttClient))
        return client == pttClient ? !autoMon : txListen.value(client) == "air";
    return true;
}

void webServer::sendRxOpus(const QByteArray &pcm)
{
    const int rate = rigSampleRate ? int(rigSampleRate) : 48000;
    if (rate != 8000 && rate != 12000 && rate != 16000 && rate != 24000 && rate != 48000)
        return;   // not an Opus rate: those browsers stay on PCM (setAudioCodec refuses)
    if (!rxOpusEnc || rxOpusRate != rate) {
        if (rxOpusEnc) opus_encoder_destroy(rxOpusEnc);
        int err = 0;
        rxOpusEnc = opus_encoder_create(rate, 1, OPUS_APPLICATION_AUDIO, &err);
        if (err != OPUS_OK) { rxOpusEnc = nullptr; return; }
        opus_encoder_ctl(rxOpusEnc, OPUS_SET_BITRATE(32000));
        opus_encoder_ctl(rxOpusEnc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        rxOpusRate = rate;
        rxOpusPending.clear();
    }
    rxOpusPending.append(pcm);
    const int frameBytes = rate / 50 * 2;     // 20 ms mono int16
    while (rxOpusPending.size() >= frameBytes) {
        unsigned char out[1500];
        const int n = opus_encode(rxOpusEnc, reinterpret_cast<const opus_int16 *>(rxOpusPending.constData()),
                                  rate / 50, out, sizeof(out));
        rxOpusPending.remove(0, frameBytes);
        if (n <= 0) continue;
        QByteArray msg(6, 0);
        msg[0] = 0x05;
        const quint16 seq = rxOpusSeq++;
        const quint16 rateDiv = quint16(rate / 1000);
        memcpy(msg.data() + 2, &seq, 2);
        memcpy(msg.data() + 4, &rateDiv, 2);
        msg.append(reinterpret_cast<const char *>(out), n);
        for (QWebSocket *c : opusClients)
            if (audioClients.contains(c) && rxAudioWanted(c) && wsBacklog(c) <= kWsMaxAudioBacklog)
                c->sendBinaryMessage(msg);
    }
}

void webServer::forwardOperatorAudio(const QByteArray &pcm, bool modemTagged)
{
    QList<QWebSocket *> to;
    for (QWebSocket *c : audioClients)
        if (c != pttClient && txListen.value(c) == "op")
            to.append(c);
    if (to.isEmpty() || pcm.size() < 2)
        return;
    // Mic frames are 48 kHz; the page plays at the rig's rate (FT8/JS8
    // frames already are at it). Linear resampling is plenty for a voice
    // feed that only listeners hear.
    const int inRate = modemTagged && rigSampleRate ? int(rigSampleRate) : 48000;
    const int outRate = rigSampleRate ? int(rigSampleRate) : 48000;
    QByteArray out = pcm;
    if (inRate != outRate) {
        const int n = pcm.size() / 2;
        const int m = int(qint64(n) * outRate / inRate);
        const qint16 *src = reinterpret_cast<const qint16 *>(pcm.constData());
        out.resize(m * 2);
        qint16 *dst = reinterpret_cast<qint16 *>(out.data());
        for (int i = 0; i < m; ++i) {
            const double x = double(i) * inRate / outRate;
            const int k = int(x);
            const double f = x - k;
            const qint16 a = src[qMin(k, n - 1)], b = src[qMin(k + 1, n - 1)];
            dst[i] = qint16(a + (b - a) * f);
        }
    }
    // [0x02][0x01 = intercom][seq][rateDiv][PCM]: the page plays it at the
    // listen volume and keeps it out of its decoders.
    QByteArray msg(6, 0);
    msg[0] = 0x02;
    msg[1] = 0x01;
    const quint16 seq = audioSeq++;
    const quint16 rateDiv = quint16(outRate / 1000);
    memcpy(msg.data() + 2, &seq, 2);
    memcpy(msg.data() + 4, &rateDiv, 2);
    msg.append(out);
    for (QWebSocket *c : to)
        if (wsBacklog(c) <= kWsMaxAudioBacklog) c->sendBinaryMessage(msg);
}

void webServer::updateAutoMon()
{
    bool want = false;
    if (pttClient && wsClients.contains(pttClient))
        for (QWebSocket *c : audioClients)
            if (c != pttClient && txListen.value(c) == "air")
                want = true;
    if (want && !autoMon) {
        const cacheItem mon = queue ? queue->getCache(funcMonitor, 0) : cacheItem();
        if (mon.value.isValid() && mon.value.toBool())
            return;   // MON already on: the operator chose to hear it
        autoMon = true;
        queue->add(priorityImmediate, queueItem(funcMonitor, QVariant::fromValue<uchar>(1), false, 0));
        qInfo() << "Web: MON on for listeners during TX";
    } else if (!want && autoMon) {
        autoMon = false;
        if (queue) queue->add(priorityImmediate, queueItem(funcMonitor, QVariant::fromValue<uchar>(0), false, 0));
        qInfo() << "Web: MON off again after TX";
    }
}

// Common TX-audio writer.  Used by the mic-frame WS handler and by the
// PKT USB pacer so both TX paths share one piece of plumbing.  Mono in;
// expanded to stereo here when the device requires it.  ALC-controlled
// gain is opt-in via applyGain — modem audio (FreeDV/RADE/PKT) needs it
// or it'll clip the rig's USB input; mic/FT8 paths already deliver
// post-mixer levels and pass false.
void webServer::txWritePcmFrame(const QByteArray &pcmMonoLE, bool applyGain)
{
    if (!usbAudioOutput || !usbAudioOutputDevice) return;
    if (pcmMonoLE.isEmpty()) return;

    QByteArray writeData;
    if (usbOutputChannels == 2) {
        int numSamples = pcmMonoLE.size() / (int)sizeof(qint16);
        writeData.resize(numSamples * 4);
        const qint16 *src = reinterpret_cast<const qint16 *>(pcmMonoLE.constData());
        qint16 *dst = reinterpret_cast<qint16 *>(writeData.data());
        for (int i = 0; i < numSamples; i++) {
            dst[i * 2]     = src[i];
            dst[i * 2 + 1] = src[i];
        }
    } else {
        writeData = pcmMonoLE;
    }

    if (applyGain && freedvTxGain < 0.99f) {
        qint16 *samples = reinterpret_cast<qint16 *>(writeData.data());
        int count = writeData.size() / (int)sizeof(qint16);
        for (int i = 0; i < count; i++)
            samples[i] = qBound((int)-32768, (int)(samples[i] * freedvTxGain), (int)32767);
    }

    usbAudioOutputDevice->write(writeData);
}

// Mono bytes per device write.  The device's own period is the unit: on
// WinMM a write shorter than it still spends a whole wave block, on ALSA
// and CoreAudio any size lands in the ring buffer.  Clamped so an odd
// backend value (a huge pulse period, none at all on Qt6) can neither add
// latency nor starve the pump.
int webServer::usbTxPeriodBytes() const
{
    const int ch = qMax(1, usbOutputChannels);
    int bytes = 0;
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
    if (usbAudioOutput) bytes = usbAudioOutput->periodSize() / ch;
#endif
    if (bytes < 960 || bytes > 4800)   // 10..50 ms at 48 kHz
        bytes = 1920;                  // 20 ms
    return bytes & ~1;
}

// Write the pending browser audio one period at a time, as long as the
// device has room for a whole one.  Runs on every incoming frame and on
// the pump timer, which keeps draining once the device had been full.
void webServer::usbTxPump()
{
    if (!usbAudioOutput || !usbAudioOutputDevice || usbTxPending.isEmpty()) return;
    const int ch = qMax(1, usbOutputChannels);
    const int period = usbTxPeriodBytes();

    // The browser is a real-time source, so this only grows when the
    // device stops taking data.  Drop the oldest rather than build up
    // latency.
    const int cap = 48000;  // 500 ms
    if (usbTxPending.size() > cap) {
        if (!usbTxOverflowLogged) {
            qWarning() << "Web: TX audio device not draining, dropping"
                       << (usbTxPending.size() - cap) << "bytes";
            usbTxOverflowLogged = true;
        }
        usbTxPending.remove(0, usbTxPending.size() - cap);
    }

    while (usbTxPending.size() >= period && usbAudioOutput->bytesFree() >= period * ch) {
        txWritePcmFrame(usbTxPending.left(period), /*applyGain=*/false);
        usbTxPending.remove(0, period);
    }

    // A tail shorter than a period goes out once the stream has stopped:
    // the device reports Idle after it ran dry (WinMM, ALSA), or nothing
    // has arrived for 100 ms, which never happens inside a live 2.7 ms
    // frame stream (the pulse backend never reports Idle in push mode).
    // Either way the device is silent already, so padding costs nothing,
    // and the end of an FT8 frame is not lost.
    if (!usbTxPending.isEmpty() && usbTxPending.size() < period
            && (usbAudioOutput->state() == QAudio::IdleState
                || QDateTime::currentMSecsSinceEpoch() - usbTxLastFrameMs >= 100)) {
        usbTxPending.append(QByteArray(period - usbTxPending.size(), 0));
        txWritePcmFrame(usbTxPending, /*applyGain=*/false);
        usbTxPending.clear();
    }
}

// Drop whatever the browser sent but the device has not taken, and stop
// the pump.  Called wherever the mic session ends or another TX path
// (FreeDV, RADE, PKT) takes the device over.
void webServer::usbTxReset()
{
    usbTxPending.clear();
    usbTxOverflowLogged = false;
    if (usbTxPumpTimer) usbTxPumpTimer->stop();
}

// Running peak of the untagged (mic) frames the browser sends, logged every
// 5 s while they flow and once more when the session ends.  A browser that
// captures the wrong device, a muted input or a stream that never starts
// all show up here as a peak near the floor, where before the log only
// said the mic was enabled.
void webServer::micStatsAccumulate(const QByteArray &pcm, QWebSocket *from)
{
    const qint16 *s = reinterpret_cast<const qint16 *>(pcm.constData());
    const int n = pcm.size() / (int)sizeof(qint16);
    for (int i = 0; i < n; i++) {
        const int a = qAbs((int)s[i]);
        if (a > micStatPeak) micStatPeak = a;
        if (a < 32700) micStatRun = 0;
        else if (++micStatRun == 3) ++micStatClips;      // a flat top: clipped before it got here
    }
    micStatBytes += pcm.size();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - micStatLastLogMs >= 5000) {
        // Said on the talker's page too: a few flat tops are nobody's
        // problem, ten in 5 s are heard as distortion.
        if (micStatClips >= 10 && from) sendJsonTo(from, QJsonObject{{"type", "micClip"}, {"clips", micStatClips}});
        micStatsLog("last 5 s");
        micStatLastLogMs = now;
        micStatBytes = 0;
        micStatPeak = 0;
        micStatClips = 0;
    }
}

void webServer::micStatsLog(const char *why)
{
    if (micStatBytes <= 0) return;
    const double seconds = micStatBytes / (48000.0 * sizeof(qint16));
    const double dbfs = micStatPeak > 0 ? 20.0 * std::log10(micStatPeak / 32768.0) : -120.0;
    QString line = QStringLiteral("Web: mic audio (%1): %2 s received, peak %3 dBFS")
            .arg(QString::fromLatin1(why)).arg(seconds, 0, 'f', 1).arg(dbfs, 0, 'f', 1);
    if (dbfs < -60.0)
        line += QStringLiteral(" - silence: the browser is sending no signal");
    if (micStatClips > 0)
        line += QStringLiteral(" - CLIPPED %1 times: the microphone's input level on the operator's computer is too high").arg(micStatClips);
    qInfo().noquote() << line;
    micStatBytes = 0;
    micStatPeak = 0;
    micStatClips = 0;
}

// icomCommander caches a frequency the rig could not report as Hz == 0 and a
// mode it could not report as a default modeInfo (IC-705 on a blank memory
// channel answers both reads with a lone 0xFF). Emit JSON null for those so
// the keys stay present and a client can tell "no value" from a number.
QJsonValue webServer::freqJson(const freqt &f)
{
    return f.Hz ? QJsonValue((qint64)f.Hz) : QJsonValue(QJsonValue::Null);
}

QJsonValue webServer::modeJson(const modeInfo &m)
{
    return m.reg == 0xff ? QJsonValue(QJsonValue::Null) : QJsonValue(modeToString(m));
}

QJsonValue webServer::filterJson(const modeInfo &m)
{
    return m.filter == 0xff ? QJsonValue(QJsonValue::Null) : QJsonValue(int(m.filter));
}

QString webServer::modeToString(modeInfo m)
{
    if (m.name.isEmpty()) {
        // Fallback
        switch (m.mk) {
        case modeLSB: return "LSB";
        case modeUSB: return "USB";
        case modeAM: return "AM";
        case modeCW: return "CW";
        case modeRTTY: return "RTTY";
        case modeFM: return "FM";
        case modeCW_R: return "CW-R";
        case modeRTTY_R: return "RTTY-R";
        case modeLSB_D: return "LSB-D";
        case modeUSB_D: return "USB-D";
        default: return "Unknown";
        }
    }
    return m.name;
}

modeInfo webServer::stringToMode(const QString &mode)
{
    modeInfo m;
    m.mk = modeUnknown;

    if (!rigCaps) return m;

    for (const modeInfo &mi : rigCaps->modes) {
        if (mi.name.compare(mode, Qt::CaseInsensitive) == 0) {
            m = mi;
            m.filter = 1;
            m.data = 0;
            return m;
        }
    }
    return m;
}

// --- Memory Channels ---

QString webServer::modeRegToString(quint8 reg) const
{
    if (rigCaps) {
        for (const modeInfo &mi : rigCaps->modes) {
            if (mi.reg == reg) return mi.name;
        }
    }
    return QString("?%1").arg(reg);
}

QJsonObject webServer::memoryToJson(const memoryType &mem)
{
    QJsonObject o;
    o["group"] = mem.group;
    o["channel"] = mem.channel;
    o["frequency"] = (qint64)mem.frequency.Hz;
    o["mode"] = modeRegToString(mem.mode);
    o["modeReg"] = mem.mode;
    o["filter"] = mem.filter;
    o["name"] = QString::fromLatin1(mem.name).trimmed();
    o["duplex"] = mem.duplex;
    o["split"] = (int)mem.split;
    o["tonemode"] = mem.tonemode;
    // The stored nibble uses the same encoding as the live tone mode, so the
    // browser can label a channel without repeating the enum.
    o["toneModeName"] = toneModeName(static_cast<rptAccessTxRx_t>(mem.tonemode));
    o["tone"] = mem.tone;
    o["tsql"] = mem.tsql;
    o["dtcs"] = mem.dtcs;
    o["dtcsPolarity"] = mem.dtcsp;
    o["duplexOffset"] = (qint64)mem.duplexOffset.Hz;
    o["skip"] = mem.skip;
    o["del"] = mem.del;
    if (mem.frequency.Hz == 0 && mem.mode == 0) {
        o["empty"] = true;
    }
    // Include VFO B data if split
    if (mem.split) {
        o["frequencyB"] = (qint64)mem.frequencyB.Hz;
        o["modeB"] = modeRegToString(mem.modeB);
    }
    return o;
}

void webServer::scanNextMemory()
{
    memoryScanCurrent++;
    if (memoryScanCurrent > memoryScanEnd || !queue) {
        memoryScanActive = false;
        if (memoryScanTimer) memoryScanTimer->stop();
        QJsonObject done;
        done["type"] = "memoryScanComplete";
        // Channels of this group the scan did not report were cleared on the
        // radio, or a write never landed: drop them now the picture is complete.
        for (auto it = memories.begin(); it != memories.end(); ) {
            if (int(it.key() >> 16) == memoryScanGroup && !memoryScanSeen.contains(it.key()))
                it = memories.erase(it);
            else
                ++it;
        }
        // Count only the scanned group — a late reply from a previous scan
        // may have parked an entry under another group's key.
        int count = 0;
        for (auto it = memories.constBegin(); it != memories.constEnd(); ++it) {
            if (!it.value().del && int(it.key() >> 16) == memoryScanGroup) count++;
        }
        done["count"] = count;
        sendJsonToAll(done);
        return;
    }
    uint val = (uint(memoryScanGroup) << 16) | uint(memoryScanCurrent);
    // add(), not addUnique(): see the getMemories handler.
    queue->add(priorityImmediate, queueItem(funcMemoryContents, QVariant::fromValue<uint>(val), false, 0));
    if (memoryScanTimer) memoryScanTimer->start();
}

// Can this rig report a memory channel's *contents*? Two halves, and both
// matter (issue #114):
//
//   - funcMemoryContents (CI-V 1A 00 on Icom) is the command that reads a
//     channel back. The IC-718 and the IC-706 family predate it entirely —
//     they can select, write and clear a channel, but never say what is in
//     one, so there is nothing to build a list from.
//   - memParser is the byte layout that command's payload uses, taken from
//     the rig file's MemFormat. The IC-746 / IC-756PRO family declare the
//     command but ship an empty MemFormat, and serializing a memoryType
//     against an empty parser appends no bytes at all — putting a payload-less
//     "1A 00" on the wire, which the radio answers with NG.
//
// Every entry point that reads or writes channel contents gates on this.
// Channel *select* (funcMemoryMode / funcMemorySelect) is a separate
// capability and is checked where it is used, in recallMemoryOnRig().
bool webServer::memoryContentsSupported() const
{
    return rigCaps && rigCaps->commands.contains(funcMemoryContents)
        && !rigCaps->memParser.isEmpty();
}

// Report a failed memory action back to the client that asked for it. Before
// this, the unsupported-rig paths in handleCommand() simply returned, leaving
// the browser's Save / rename / clear looking like they had worked.
void webServer::sendMemoryError(QWebSocket *client, const QString &error)
{
    QJsonObject obj;
    obj["type"] = "memoryError";
    obj["error"] = error;
    sendJsonTo(client, obj);
}

// Put a stored frequency + mode onto the VFO. This is all a memory recall can
// be when the channel's contents live outside the radio (local memories) or
// when the rig has no channel-select command at all — no tone, no duplex, no
// split, because neither source carries them.
void webServer::applyMemoryToVfo(qint64 hz, quint8 modeReg, quint8 filter, quint8 datamode)
{
    if (!queue || !rigCaps) return;
    const uchar rx = rigCaps->hasCommand29
                   ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;
    const vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
    if (hz > 0) {
        freqt f;
        f.Hz = hz;
        f.MHzDouble = hz / 1.0E6;
        f.VFO = activeVFO;
        queue->addUnique(priorityImmediate, queueItem(t.freqFunc, QVariant::fromValue<freqt>(f), false, t.receiver));
    }
    for (const modeInfo &mi : rigCaps->modes) {
        if (mi.reg == modeReg) {
            modeInfo m = mi;
            m.filter = filter > 0 ? filter : 1;
            m.data = datamode;
            queue->addUnique(priorityImmediate, queueItem(t.modeFunc, QVariant::fromValue<modeInfo>(m), false, t.receiver));
            break;
        }
    }
    requestVfoUpdate();
}

// Local channels reach the browser as the same "memoryChannel" records the rig
// path sends, so the panel renders both without knowing which it is looking at.
// The fields a local channel cannot carry are simply left out.
QJsonObject webServer::localMemoryToJson(const localMemory &m) const
{
    QJsonObject o;
    o["group"] = 0;
    o["channel"] = m.channel;
    o["frequency"] = m.frequency;
    o["mode"] = modeRegToString(m.modeReg);
    o["modeReg"] = m.modeReg;
    o["filter"] = m.filter;
    o["name"] = m.name;
    o["local"] = true;
    o["del"] = false;
    if (m.frequency == 0) o["empty"] = true;
    return o;
}

// The local answer to "getMemories". No scan and no timer — the list is
// already in memory, so every channel goes out at once.
void webServer::sendLocalMemories(QWebSocket *client)
{
    const QList<localMemory> list = memStore.all();
    for (const localMemory &m : list) {
        QJsonObject msg;
        msg["type"] = "memoryChannel";
        msg["memory"] = localMemoryToJson(m);
        sendJsonTo(client, msg);
    }
    QJsonObject done;
    done["type"] = "memoryScanComplete";
    done["count"] = list.size();
    done["local"] = true;
    sendJsonTo(client, done);
}

// Store what the radio is on right now as local channel `channel`.
bool webServer::writeLocalMemory(int channel, const QString &name, QString *error)
{
    if (!queue) {
        if (error) *error = "Rig not connected";
        return false;
    }
    localMemory m;
    m.channel = channel;
    m.name = name;

    // Same cache fallback chain the rig write path uses: rigs differ in which
    // cache the periodic poll fills, and the IC-718 class fills only funcFreq.
    const vfoCommandType tA = queue->getVfoCommand(vfoA, 0, false);
    cacheItem freqCache = queue->getCache(tA.freqFunc, 0);
    if (!freqCache.value.isValid()) freqCache = queue->getCache(funcSelectedFreq, 0);
    if (!freqCache.value.isValid()) freqCache = queue->getCache(funcFreq, 0);
    if (freqCache.value.isValid()) m.frequency = qint64(freqCache.value.value<freqt>().Hz);
    // Refuse a channel with no frequency rather than storing a 0 Hz entry the
    // user would have to notice and delete. Same guard the rig path uses.
    if (m.frequency <= 0) {
        if (error) *error = "No frequency to store yet";
        return false;
    }
    cacheItem modeCache = queue->getCache(tA.modeFunc, 0);
    if (!modeCache.value.isValid()) modeCache = queue->getCache(funcSelectedMode, 0);
    if (!modeCache.value.isValid()) modeCache = queue->getCache(funcMode, 0);
    if (modeCache.value.isValid()) {
        const modeInfo mi = modeCache.value.value<modeInfo>();
        m.modeReg = quint8(mi.reg);
        m.filter = quint8(mi.filter > 0 ? mi.filter : 1);
    }
    if (!memStore.set(m)) {
        if (error) *error = "Could not save the memory file";
        return false;
    }
    // Everyone watching gets the new row without a rescan.
    QJsonObject msg;
    msg["type"] = "memoryChannel";
    msg["memory"] = localMemoryToJson(m);
    sendJsonToAll(msg);
    return true;
}

// Recall a local channel: tune the VFO, nothing else. Deliberately does NOT
// touch the rig's own memory mode — on a radio like the IC-718 the CI-V 08
// select would jump to *its* channel N, which has nothing to do with the entry
// wfweb is storing under that number.
bool webServer::recallLocalMemory(int channel, QString *error)
{
    if (!memStore.contains(channel)) {
        if (error) *error = "No such memory channel";
        return false;
    }
    const localMemory m = memStore.get(channel);
    applyMemoryToVfo(m.frequency, m.modeReg, m.filter, 0);
    return true;
}

// Recall a stored channel *on the radio* (issue #92) so the rig itself
// restores the channel's full contents — mode, filter, repeater tone / tone
// squelch, duplex direction and offset — instead of replaying freq + mode
// from the cache. The wire protocol is {channel, group} only: the rig's own
// data stays authoritative, clients never supply channel contents.
bool webServer::recallMemoryOnRig(int channel, int group, QString *error)
{
    if (!queue || !rigCaps) {
        if (error) *error = "Rig not connected";
        return false;
    }
    if (channel < 0 || group < 0) {
        if (error) *error = "Invalid channel or group";
        return false;
    }

    // Per-rig select dialect. Kenwood defines BOTH funcMemoryMode (FR2, a
    // bare toggle) and funcMemorySelect (MC, takes the channel) — MC must
    // win or the channel digit gets appended to FR2. Yaesu has only MC.
    // Icom has only funcMemoryMode (CI-V 08), which takes the channel.
    funcs selCmd = rigCaps->commands.contains(funcMemorySelect) ? funcMemorySelect
                 : rigCaps->commands.contains(funcMemoryMode)   ? funcMemoryMode
                 : funcNone;

    const quint32 key = (quint32(group) << 16) | quint32(channel);
    bool cmd29 = rigCaps->hasCommand29;
    uchar rx = cmd29 ? (queue->getState().vfo == vfoSub ? 1 : 0) : 0;

    if (selCmd == funcNone) {
        // No channel-select command at all: fall back to replaying the cached
        // channel contents onto the VFO. No tone/offset, but better than
        // nothing. Same freq/mode path as the canonical set handlers; the
        // filter and datamode come from the channel itself.
        auto it = memories.find(key);
        if (it == memories.end()) {
            if (error) *error = "Rig has no memory recall command and channel is not cached";
            return false;
        }
        const memoryType &mem = it.value();
        applyMemoryToVfo(qint64(mem.frequency.Hz), mem.mode, mem.filter, mem.datamode);
        return true;
    }

    // Does this rig actually store a group in its channels? MemGroups alone
    // lies on some rigs (IC-7610 declares 1 with no group field) — trust the
    // memParser's 'a' spec instead.
    bool hasGroupField = false;
    for (const memParserFormat &parse : rigCaps->memParser) {
        if (parse.spec == 'a') { hasGroupField = true; break; }
    }

    if (hasGroupField) {
        if (rigCaps->commands.contains(funcMemoryGroup)) {
            // Direct group select (CI-V 08 A0). The commander encodes the
            // group to this rig's field width (1 or 2 BCD bytes).
            queue->addUnique(priorityImmediate, queueItem(funcMemoryGroup, QVariant::fromValue<uint>(uint(group)), false, 0));
        } else {
            // IC-9700/IC-9100: groups exist but there is no group-select
            // command — channel select acts on the bank owned by the current
            // band. Derive the band from the group (Bands\N\MemoryGroup in
            // the rig file) and nudge the VFO onto it first. If the rig is
            // sitting in memory mode, drop back to VFO mode before retuning.
            if (queue->getState().vfoMode == vfoModeMem || queue->getState().vfo == vfoMem) {
                if (rigCaps->commands.contains(funcVFOModeSelect)) {
                    queue->add(priorityImmediate, funcVFOModeSelect, false, 0);
                }
            }
            quint64 bandHz = 0;
            for (const bandType &b : rigCaps->bands) {
                if (b.memGroup == group) { bandHz = b.lowFreq; break; }
            }
            // Prefer the server-cached channel frequency (it is inside the
            // right band by definition and avoids an extra band-edge hop).
            auto it = memories.constFind(key);
            if (it != memories.constEnd() && it.value().frequency.Hz > 0) {
                bandHz = it.value().frequency.Hz;
            }
            if (bandHz > 0) {
                freqt f;
                f.Hz = bandHz;
                f.MHzDouble = bandHz / 1.0E6;
                f.VFO = activeVFO;
                vfoCommandType t = queue->getVfoCommand(vfoA, rx, true);
                queue->addUnique(priorityImmediate, queueItem(t.freqFunc, QVariant::fromValue<freqt>(f), false, t.receiver));
            } else {
                qCWarning(logWebServer) << "recallMemory: no band found for memory group" << group
                                        << "- recalling from the current band's bank";
            }
        }
    }

    // Select the channel — the radio loads mode, filter, tone, tone squelch,
    // duplex direction and offset from it.
    queue->addUnique(priorityImmediate, queueItem(selCmd, QVariant::fromValue<uint>(uint(channel)), false, 0));

    // Selecting a channel does not flip the rig into memory mode by itself
    // (Icom stays on VFO A/B, Kenwood needs FR2). funcSelectVFO(vfoMem) sends
    // the bare mode select (CI-V 08 / FR2;) and marks the queue's rigState.
    // Distinct queue command from the channel select above, so addUnique
    // doesn't dedup it. Yaesu MC already switches to memory operation and
    // defines no memory-mode toggle, so nothing is queued there.
    if (rigCaps->commands.contains(funcMemoryMode)) {
        queue->addUnique(priorityImmediate, queueItem(funcSelectVFO, QVariant::fromValue<vfo_t>(vfoMem), false, 0));
    }

    // Read freq/mode back so the browser display follows the recalled channel.
    requestVfoUpdate();
    // …and the tone the channel just restored, so the TONE tile and indicator
    // show what the rig is actually doing rather than the previous VFO's tone.
    for (funcs f : { funcToneSquelchType, funcRepeaterTone, funcRepeaterTSQL,
                     funcRepeaterDTCS, funcToneFreq, funcTSQLFreq, funcDTCSCode }) {
        if (rigCaps->commands.contains(f)) queue->addUnique(priorityImmediate, f, false, 0);
    }
    return true;
}

// --- Repeater access tone ---

// The rig's band table, one entry per band, for the browser's BAND picker.
// A .rig carries a separate row per ITU region wherever the edges differ
// (40 m is 7.0-7.2 MHz in region 1, 7.0-7.3 in region 2) and nothing here
// picks a region, so each band is folded to its widest edges: the picker
// only needs "where does this band start" and "which band is this
// frequency in". num is the availableBands enum (rigidentities.h), which
// is what the browser keys its button labels on.
void webServer::addBandCaps(QJsonObject &o) const
{
    if (!rigCaps || rigCaps->bands.empty()) return;
    struct edges { QString name; quint64 lo; quint64 hi; int bsr; };
    QMap<int, edges> folded;
    // bsr: the band's CI-V 1A 01 stacking-register code (0 = none). The
    // page sends setBand for those bands and setFrequency for the rest.
    // Icom only: the Kenwood/Yaesu rig files carry band codes under the
    // same label, but there funcBandStackReg is a native band-select
    // (BD/BU0/BS) with no readable record, so they keep the plain path.
    const bool hasBsr = rigCaps->manufacturer == manufIcom
                     && rigCaps->commands.contains(funcBandStackReg);
    for (const bandType &b : rigCaps->bands) {
        if (b.band == bandUnknown || b.highFreq <= b.lowFreq) continue;
        auto it = folded.find(int(b.band));
        if (it == folded.end()) {
            folded.insert(int(b.band), edges{b.name, b.lowFreq, b.highFreq, hasBsr ? int(b.bsr) : 0});
        } else {
            it->lo = qMin(it->lo, b.lowFreq);
            it->hi = qMax(it->hi, b.highFreq);
        }
    }
    QJsonArray bands;
    for (auto it = folded.constBegin(); it != folded.constEnd(); ++it) {
        QJsonObject bo;
        bo["num"] = it.key();
        bo["name"] = it->name;
        bo["start"] = double(it->lo);
        bo["end"] = double(it->hi);
        bo["bsr"] = it->bsr;
        bands.append(bo);
    }
    o["bands"] = bands;
}

// The bottom bar of the browser's meter is switchable: SWR (default), ALC,
// COMP, Vd and Id, the same set the rig's own multi-function meter offers.
// Send one descriptor per meter the rig can actually drive, so the browser
// never offers a reading this radio cannot produce.
//
// Each descriptor carries the rig's own calibration table ([rigVal, actual]
// pairs straight out of the .rig file) plus the actual value where the red
// zone starts. That is exactly what the rig prints on its meter face: the
// bar is linear in the raw register value, and the table says which reading
// each printed tick corresponds to. A meter with no table would read out raw
// 0..255 counts, so it is left out rather than shown lying.
void webServer::addTxMeterCaps(QJsonObject &o) const
{
    if (!rigCaps) return;
    struct meterDesc { const char *kind; funcs func; meter_t meter; };
    static const meterDesc meters[] = {
        { "swr",  funcSWRMeter,  meterSWR     },
        { "alc",  funcALCMeter,  meterALC     },
        { "comp", funcCompMeter, meterComp    },
        { "vd",   funcVdMeter,   meterVoltage },
        { "id",   funcIdMeter,   meterCurrent },
    };
    QJsonArray list;
    for (const meterDesc &d : meters) {
        if (!rigCaps->commands.contains(d.func)) continue;
        const QMap<int, double> &cal = rigCaps->meters[d.meter];
        if (cal.isEmpty()) continue;
        QJsonArray points;
        for (auto it = cal.constBegin(); it != cal.constEnd(); ++it) {
            QJsonArray pt;
            pt.append(it.key());
            pt.append(it.value());
            points.append(pt);
        }
        QJsonObject m;
        m["kind"] = d.kind;
        m["cal"] = points;
        // meterLines[] is only written for a cal point flagged RedLine.
        if (rigCaps->meterLines[d.meter] != 0.0)
            m["red"] = rigCaps->meterLines[d.meter];
        list.append(m);
    }
    o["txMeters"] = list;

    // The Power table, so the page can tell this rig's 100 % from watts (the
    // reading it gets is in watts, and a 10 W rig's full scale is not 100).
    QJsonArray poCal;
    const QMap<int, double> &po = rigCaps->meters[meterPower];
    for (auto it = po.constBegin(); it != po.constEnd(); ++it) {
        QJsonArray pt;
        pt.append(it.key());
        pt.append(it.value());
        poCal.append(pt);
    }
    o["poCal"] = poCal;

    // The keyer speed range from the rig file (Icom 6-48 WPM, Kenwood and
    // Yaesu up to 60), so the CW bar's speed box clamps to this radio (#141).
    if (rigCaps->commands.contains(funcKeySpeed)) {
        const funcType &ks = rigCaps->commands[funcKeySpeed];
        if (ks.maxVal > ks.minVal) {
            QJsonObject r;
            r["min"] = ks.minVal;
            r["max"] = ks.maxVal;
            o["cwSpeedRange"] = r;
        }
    }
}

// Po / SWR / ALC are polled only while transmitting. They read zero in
// receive, and polled all the time they shared the S meter's Highest slot:
// on an IC-7300 over RS-BA1 the S meter came every ~420 ms instead of
// ~140 ms. The Flex pushes its meters, so nothing is polled for it; a rig
// whose .rig file polls one of them itself keeps that poll.
void webServer::setTxMeterPolling(bool tx)
{
    if (!queue || !rigCaps || rigCaps->manufacturer == manufFlexRadio) return;
    if (tx == txMetersPolled_) return;
    txMetersPolled_ = tx;
    QSet<funcs> fromRigFile;
    for (const auto &cap : rigCaps->periodic) fromRigFile.insert(cap.func);
    for (funcs f : { funcPowerMeter, funcSWRMeter, funcALCMeter }) {
        if (!rigCaps->commands.contains(f) || fromRigFile.contains(f)) continue;
        if (tx) queue->addUnique(priorityHighest, queueItem(f, true, 0));
        else queue->del(f, 0);
    }
}

// The cached reading of whichever optional meter is currently polled. Only
// one of the three is ever in the queue, so at most one key appears.
void webServer::addTxMeterReadings(QJsonObject &o) const
{
    const char *key = (txMeterFunc == funcCompMeter) ? "compMeter"
                    : (txMeterFunc == funcVdMeter)   ? "vdMeter"
                    : (txMeterFunc == funcIdMeter)   ? "idMeter" : nullptr;
    if (!queue || !key) return;
    cacheItem c = queue->getCache(txMeterFunc, 0);
    if (c.value.isValid()) o[key] = c.value.toDouble();
}

// Poll whichever of Comp/Vd/Id the browser's second TX bar is showing, and
// drop the poll for the other two. SWR/ALC/power are polled unconditionally
// elsewhere, so selecting them just clears the extra poll.
void webServer::applyTxMeterPoll()
{
    if (!queue || !rigCaps) return;
    static const funcs optional[] = { funcCompMeter, funcVdMeter, funcIdMeter };
    for (funcs f : optional) {
        if (f == txMeterFunc) continue;
        queue->del(f, 0);
    }
    if (txMeterFunc != funcNone && rigCaps->commands.contains(txMeterFunc))
        queue->addUnique(priorityHighest, queueItem(txMeterFunc, true, 0));
}

// What the browser needs to draw the TONE panel: which of the three tone kinds
// this rig can do, whether the tone *frequency* is settable (the IC-905 can
// engage a tone but has no 0x1B register), and the rig's own tone tables.
void webServer::addToneCaps(QJsonObject &o) const
{
    if (!rigCaps) return;
    const bool hasTone = toneCommandsAvailable();
    o["hasCTCSS"] = hasTone && !rigCaps->ctcss.empty();
    o["hasDTCS"] = hasTone && !rigCaps->dtcs.empty()
                && rigCaps->commands.contains(funcDTCSCode);
    o["hasToneSqlType"] = rigCaps->commands.contains(funcToneSquelchType);
    o["canSetToneFreq"] = rigCaps->commands.contains(funcToneFreq);
    o["canSetTsqlFreq"] = rigCaps->commands.contains(funcTSQLFreq);
    if (hasTone && !rigCaps->ctcss.empty()) {
        QJsonArray tones;
        for (const toneInfo &t : rigCaps->ctcss) tones.append(t.tone);
        o["ctcssTones"] = tones;
    }
    if (o["hasDTCS"].toBool()) {
        QJsonArray codes;
        for (const toneInfo &t : rigCaps->dtcs) codes.append(t.tone);
        o["dtcsCodes"] = codes;
    }
}

// True when the rig can engage a tone at all — either dialect will do.
bool webServer::toneCommandsAvailable() const
{
    if (!rigCaps) return false;
    return rigCaps->commands.contains(funcToneSquelchType)
        || rigCaps->commands.contains(funcRepeaterTone)
        || rigCaps->commands.contains(funcRepeaterTSQL)
        || rigCaps->commands.contains(funcRepeaterDTCS);
}

// Collapse whichever dialect the rig speaks into a single rptAccessTxRx_t.
// Rigs with the "Tone Squelch Type" register report the combined modes
// directly; the rest are three independent booleans we fold together.
//
// Reads only the mirrored members (see the note in webserver.h) so it is safe
// to call from receiveCache(), which may hold the queue mutex.
rptAccessTxRx_t webServer::currentToneMode() const
{
    if (!rigCaps) return ratrNN;
    if (rigCaps->commands.contains(funcToneSquelchType)) return toneModeCache;
    // DTCS wins over the CTCSS pair: a rig in DTCS is not also sending a tone.
    if (toneFlagDtcs) return ratrDD;
    if (toneFlagTone && toneFlagTsql) return ratrTT;
    if (toneFlagTsql) return ratrNT;
    if (toneFlagTone) return ratrTN;
    return ratrNN;
}

// Write the mode back out in whichever dialect the rig speaks. On the boolean
// rigs every flag is written every time — leaving the previous mode's flag set
// would silently combine the two.
void webServer::applyToneMode(rptAccessTxRx_t mode)
{
    if (!queue || !rigCaps) return;
    if (rigCaps->commands.contains(funcToneSquelchType)) {
        rptrAccessData r;
        r.accessMode = mode;
        queue->addUnique(priorityImmediate,
                         queueItem(funcToneSquelchType, QVariant::fromValue<rptrAccessData>(r), false, 0));
        queue->receiveValue(funcToneSquelchType, QVariant::fromValue<rptrAccessData>(r), 0);
        return;
    }
    struct { funcs f; bool on; } flags[] = {
        { funcRepeaterTone, toneModeUsesTone(mode) },
        { funcRepeaterTSQL, toneModeUsesTsql(mode) },
        { funcRepeaterDTCS, toneModeUsesDtcs(mode) },
    };
    for (const auto &fl : flags) {
        if (!rigCaps->commands.contains(fl.f)) continue;
        queue->addUnique(priorityImmediate, queueItem(fl.f, QVariant::fromValue<bool>(fl.on), false, 0));
        queue->receiveValue(fl.f, QVariant::fromValue<bool>(fl.on), 0);
    }
    scheduleToneModeNotify();
}

// Coalesce the tone-mode notification. Three flags land as three separate
// cache updates — whether we just wrote them or the rig is answering a poll —
// and folding after each one would flash a mode nobody selected.
void webServer::scheduleToneModeNotify()
{
    if (!toneModeNotifyTimer) {
        toneModeNotifyTimer = new QTimer(this);
        toneModeNotifyTimer->setSingleShot(true);
        toneModeNotifyTimer->setInterval(60);
        connect(toneModeNotifyTimer, &QTimer::timeout, this, [this]() {
            if (wsClients.isEmpty()) return;
            QJsonObject u;
            u["type"] = "update";
            u["toneMode"] = toneModeName(currentToneMode());
            sendJsonToAll(u);
        });
    }
    toneModeNotifyTimer->start();
}

// Shared by the periodic status and the REST status document.
void webServer::addToneStatus(QJsonObject &o)
{
    if (!queue || !rigCaps || !toneCommandsAvailable()) return;
    // currentToneMode() is served from the mirrored members, so ask the queue
    // for the mode registers here — getCache() re-requests anything stale, and
    // this runs from the status build, where the queue mutex is free.
    if (rigCaps->commands.contains(funcToneSquelchType)) {
        queue->getCache(funcToneSquelchType, 0);
    } else {
        for (funcs f : { funcRepeaterTone, funcRepeaterTSQL, funcRepeaterDTCS }) {
            if (rigCaps->commands.contains(f)) queue->getCache(f, 0);
        }
    }
    o["toneMode"] = toneModeName(currentToneMode());
    if (rigCaps->commands.contains(funcToneFreq)) {
        cacheItem c = queue->getCache(funcToneFreq, 0);
        if (c.value.isValid()) o["toneFreq"] = c.value.value<toneInfo>().tone;
    }
    if (rigCaps->commands.contains(funcTSQLFreq)) {
        cacheItem c = queue->getCache(funcTSQLFreq, 0);
        if (c.value.isValid()) o["tsqlFreq"] = c.value.value<toneInfo>().tone;
    }
    if (rigCaps->commands.contains(funcDTCSCode)) {
        cacheItem c = queue->getCache(funcDTCSCode, 0);
        if (c.value.isValid()) {
            toneInfo t = c.value.value<toneInfo>();
            o["dtcsCode"] = t.tone;
            o["dtcsPolarity"] = (t.tinv ? 2 : 0) | (t.rinv ? 1 : 0);
        }
    }
}



// --- Audio Streaming ---

codecType webServer::codecByteToType(quint8 codec)
{
    switch (codec) {
    case 0x01:
    case 0x20:
        return PCMU;
    case 0x40:
    case 0x41:
        return OPUS;
    case 0x80:
        return ADPCM;
    case 0x02:
    case 0x04:
    case 0x08:
    case 0x10:
    default:
        return LPCM;
    }
}

void webServer::setLanInfo(bool isLan, bool connected)
{
    bool changed = (lanMode != isLan) || (lanConnected != connected);
    bool justConnected = connected && !lanConnected;
    // The startup report: with --on-demand, a browser that reconnected to a
    // restarted server before this arrived still has to open the rig.
    bool firstReport = isLan && !lanMode;
    lanMode = isLan;
    lanConnected = connected;
    onDemandPending_ = false;
    remoteOwedWait_ = false;
    if (!connected) remoteRigReady_ = false;
    // Disconnected (by the idle timer, or the page's Disconnect button):
    // nothing left to time out.
    if (!connected && onDemandTimer_) onDemandTimer_->stop();
    if (firstReport && !connected && radioClientsPresent()) onDemandBrowserArrived();
    if (!changed) return;
    QJsonObject obj;
    obj["type"] = "lanStatus";
    obj["isLan"] = lanMode;
    obj["lanConnected"] = lanConnected;
    sendJsonToAll(obj);

    // On LAN power-up, the rig caps may already be known (cached from a prior
    // session) so receiveRigCaps won't fire again. Poll both VFOs here so the
    // Sub VFO display populates without user interaction (issue #31).
    if (justConnected && tunerReleased_) { tunerReleased_ = false; updateTunerLeave(); }
    if (justConnected && rigCaps) requestVfoUpdate();
}

void webServer::setupAudio(quint8 codec, quint32 sampleRate)
{
    if (audioConfigured) {
        qInfo() << "Web: Audio already configured, skipping";
        return;
    }
    if (codec == 0 || sampleRate == 0) {
        qInfo() << "Web: Audio not available (codec=0 or sampleRate=0)";
        return;
    }

    rigCodec = codec;
    rigSampleRate = sampleRate;

    // Create audio converter in its own thread
    rxConverter = new audioConverter();
    rxConverterThread = new QThread(this);
    rxConverterThread->setObjectName("webAudioConv()");
    rxConverter->moveToThread(rxConverterThread);

    connect(this, &webServer::setupConverter, rxConverter, &audioConverter::init);
    connect(this, &webServer::sendToConverter, rxConverter, &audioConverter::convert);
    connect(rxConverter, &audioConverter::converted, this, &webServer::onRxConverted);
    connect(rxConverterThread, &QThread::finished, rxConverter, &QObject::deleteLater);

    rxConverterThread->start();

    // Input format: what the rig sends
    QAudioFormat inFormat = toQAudioFormat(codec, sampleRate);
    codecType inCodec = codecByteToType(codec);

    // Output format: 16-bit signed LE mono at the rig's sample rate
    // (browser handles any resampling needed)
    QAudioFormat outFormat;
    outFormat.setSampleRate(sampleRate);
    outFormat.setChannelCount(1);
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
    outFormat.setSampleSize(16);
    outFormat.setSampleType(QAudioFormat::SignedInt);
    outFormat.setByteOrder(QAudioFormat::LittleEndian);
    outFormat.setCodec("audio/pcm");
#else
    outFormat.setSampleFormat(QAudioFormat::Int16);
#endif

    emit setupConverter(inFormat, inCodec, outFormat, LPCM, 5, 4);

    // TX converter: PCM Int16 (from browser) → rig codec (for transmission)
    txConverter = new audioConverter();
    txConverterThread = new QThread(this);
    txConverterThread->setObjectName("webTxConv()");
    txConverter->moveToThread(txConverterThread);

    connect(this, &webServer::setupTxConverter, txConverter, &audioConverter::init);
    connect(this, &webServer::sendToTxConverter, txConverter, &audioConverter::convert);
    connect(txConverter, &audioConverter::converted, this, &webServer::onTxConverted);
    connect(txConverterThread, &QThread::finished, txConverter, &QObject::deleteLater);

    txConverterThread->start();

    // TX: input is PCM Int16 mono (from browser), output is rig codec format
    emit setupTxConverter(outFormat, LPCM, inFormat, inCodec, 5, 4);

    txAudioConfigured = true;
    audioConfigured = true;

    // FreeDV processor thread (created once, activated on demand)
    freedvProcessor = new FreeDVProcessor();
    freedvThread = new QThread(this);
    freedvThread->setObjectName("webFreeDV()");
    freedvProcessor->moveToThread(freedvThread);

    connect(this, &webServer::setupFreeDV, freedvProcessor, &FreeDVProcessor::init);
    connect(this, &webServer::sendToFreeDVRx, freedvProcessor, &FreeDVProcessor::processRx);
    connect(this, &webServer::sendToFreeDVTx, freedvProcessor, &FreeDVProcessor::processTx);
    connect(freedvProcessor, &FreeDVProcessor::rxReady, this, &webServer::onFreeDVRxReady);
    connect(freedvProcessor, &FreeDVProcessor::txReady, this, &webServer::onFreeDVTxReady);
    connect(freedvProcessor, &FreeDVProcessor::statsUpdate, this, &webServer::onFreeDVStats);
    connect(freedvProcessor, &FreeDVProcessor::rxCallsign, this, &webServer::onFreeDVRxCallsign);
    connect(freedvThread, &QThread::finished, freedvProcessor, &QObject::deleteLater);

    freedvThread->start();
    ensureYsfProcessor();

    // RADE V1 processor thread (created once, activated on demand)
    radeProcessor = new RadeProcessor();
    radeThread = new QThread(this);
    radeThread->setObjectName("webRADE()");
    radeProcessor->moveToThread(radeThread);

    connect(this, &webServer::setupRade, radeProcessor, &RadeProcessor::init);
    connect(this, &webServer::sendToRadeRx, radeProcessor, &RadeProcessor::processRx);
    connect(this, &webServer::sendToRadeTx, radeProcessor, &RadeProcessor::processTx);
    connect(radeProcessor, &RadeProcessor::rxReady, this, &webServer::onRadeRxReady);
    connect(radeProcessor, &RadeProcessor::txReady, this, &webServer::onRadeTxReady);
    connect(radeProcessor, &RadeProcessor::statsUpdate, this, &webServer::onRadeStats);
    connect(radeProcessor, &RadeProcessor::rxCallsign, this, &webServer::onRadeRxCallsign);
    connect(radeThread, &QThread::finished, radeProcessor, &QObject::deleteLater);

    radeThread->start();

    // Dire Wolf packet processor thread (created once, activated on demand)
    dwProc = new DireWolfProcessor();
    dwThread = new QThread(this);
    dwThread->setObjectName("webPacket()");
    dwProc->moveToThread(dwThread);

    connect(this, &webServer::setupPacket, dwProc, &DireWolfProcessor::init);
    connect(this, &webServer::sendToPacketRx, dwProc, &DireWolfProcessor::processRx);
    connect(dwProc, &DireWolfProcessor::rxFrameDecoded, this, &webServer::onPacketRxDecoded);
    connect(dwProc, &DireWolfProcessor::txFrameDecoded, this, &webServer::onPacketTxDecoded);
    connect(dwProc, &DireWolfProcessor::txReady, this, &webServer::onPacketTxReady);
    connect(dwProc, &DireWolfProcessor::txFailed, this, &webServer::onPacketTxFailed);
    connect(dwThread, &QThread::finished, dwProc, &QObject::deleteLater);

    dwThread->start();

    // Initialize the modem at the current rig sample rate so it's ready when enabled.
    emit setupPacket(sampleRate);

    // AX.25 connected-mode: spin up the data-link state machine.  Owns
    // its own dispatcher thread internally; we just connect signals.
    if (!axProc) {
        axProc = new AX25LinkProcessor(this);
        // Connected-mode TX: ax25_link → AX25LinkProcessor → DireWolfProcessor.
        // QueuedConnection lets the dispatcher thread cross into the dwProc thread.
        connect(axProc, &AX25LinkProcessor::transmitFrameBytes,
                dwProc, &DireWolfProcessor::transmitFrameBytes,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::linkEstablished,
                this,   &webServer::onAxLinkEstablished,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::linkTerminated,
                this,   &webServer::onAxLinkTerminated,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::rxData,
                this,   &webServer::onAxRxData,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::dataAcked,
                this,   &webServer::onAxDataAcked,
                Qt::QueuedConnection);
        axProc->start();

        // APRS layer.  Lives in the webserver thread; receives decoded
        // RX frames via queued connection, broadcasts station deltas to
        // all WS clients, and asks us to TX beacons through the same
        // path packetTx uses.
        aprsProc = new AprsProcessor(this);
        connect(dwProc, &DireWolfProcessor::rxFrameDecoded,
                aprsProc, &AprsProcessor::onRxFrame,
                Qt::QueuedConnection);
        connect(aprsProc, &AprsProcessor::stationUpdated,
                this, &webServer::onAprsStationUpdated);
        connect(aprsProc, &AprsProcessor::stationsCleared,
                this, &webServer::onAprsStationsCleared);
        connect(aprsProc, &AprsProcessor::txBeaconRequested,
                this, &webServer::onAprsBeaconRequested);

        // Mirror the setupUsbAudio() startup block: load persisted
        // packet enable/mode and apply it to the processors.  Without
        // this, the LAN path leaves paclen at the static-init default
        // (128) instead of baud-scaling it via setLinkParamsForBaud.
        packetLoadSettings();
        QMetaObject::invokeMethod(axProc, "setLinkParamsForBaud", Qt::QueuedConnection,
                                  Q_ARG(int, packetMode));
        QMetaObject::invokeMethod(dwProc, "setMode", Qt::QueuedConnection,
                                  Q_ARG(int, packetMode));
        if (packetEnabled) {
            QMetaObject::invokeMethod(dwProc, "setEnabled", Qt::QueuedConnection,
                                      Q_ARG(bool, true));
        }
    }

    qInfo() << "Web: Audio configured, codec=" << Qt::hex << codec
            << "sampleRate=" << Qt::dec << sampleRate;

    // Notify already-connected web clients that audio is now available
    if (!wsClients.isEmpty()) {
        QJsonObject notify;
        notify["type"] = "audioAvailable";
        notify["available"] = true;
        notify["sampleRate"] = (int)sampleRate;
        notify["txAudioAvailable"] = true;
        sendJsonToAll(notify);
    }
}

void webServer::receiveRxAudio(audioPacket audio)
{
    if (!audioConfigured) return;
    if (remoteRxActive() && !voteRadioWanted()) return;   // punch list 103: the remote receiver is heard instead
    // Forward audio whenever *any* consumer cares: browser audio clients,
    // or an active packet modem that needs samples even when no one is
    // listening to RX audio in the browser.
    bool haveConsumer = !audioClients.isEmpty();
    haveConsumer = haveConsumer || packetEnabled;
    if (!haveConsumer) return;
    if (voteRadioWanted()) {                 // to PCM, then into the vote (onRxConverted)
        if (rxConverter) emit sendToConverter(audio);
        else votePush(voteRadio_, audio.data);
        return;
    }
    if (ysfEnabled) {                        // punch list 100
        emit sendToYsfRx(audio);
        return;
    }
    if (freedvEnabled && !freedvMonitor) {
        if (isRadeMode(freedvModeName))
            emit sendToRadeRx(audio);
        else
            emit sendToFreeDVRx(audio);
    } else {
        emit sendToConverter(audio);
    }
}

void webServer::onFreeDVRxReady(audioPacket audio)
{
    // While voting the decoders are fed PCM (the voted audio) and give PCM
    // back; the converter carries the radio's audio into the vote.
    if (voteActive()) { deliverRxPcm(audio); return; }
    if (rxConverter) {
        // LAN path: feed into converter
        emit sendToConverter(audio);
    } else {
        // USB path: send directly to browser clients
        quint16 rateDiv = static_cast<quint16>(rigSampleRate / 1000);
        QByteArray msg;
        int headerSize = 6;
        msg.resize(headerSize + audio.data.size());
        msg[0] = 0x02;
        msg[1] = 0x00;
        quint16 seq = audioSeq++;
        memcpy(msg.data() + 2, &seq, 2);
        memcpy(msg.data() + 4, &rateDiv, 2);
        memcpy(msg.data() + headerSize, audio.data.constData(), audio.data.size());
        sendBinaryToAudioClients(msg);
    }
}

void webServer::onFreeDVTxReady(audioPacket audio)
{
    if (usbAudioOutput && txAudioConfigured) {
        // Expand mono → stereo if needed
        QByteArray writeData;
        if (usbOutputChannels == 2) {
            int numSamples = audio.data.size() / 2;
            writeData.resize(numSamples * 4);
            const qint16 *src = reinterpret_cast<const qint16 *>(audio.data.constData());
            qint16 *dst = reinterpret_cast<qint16 *>(writeData.data());
            for (int i = 0; i < numSamples; i++) {
                dst[i * 2] = src[i];
                dst[i * 2 + 1] = src[i];
            }
        } else {
            writeData = audio.data;
        }

        // Apply ALC-controlled gain to modem output. Not to YSF's, which
        // comes this way too: its level is its deviation.
        if (!ysfEnabled && freedvTxGain < 0.99f) {
            qint16 *samples = reinterpret_cast<qint16 *>(writeData.data());
            int count = writeData.size() / (int)sizeof(qint16);
            for (int i = 0; i < count; i++)
                samples[i] = qBound((int)-32768, (int)(samples[i] * freedvTxGain), (int)32767);
        }

        // Accumulate modem output; drain timer feeds ALSA at a steady rate
        freedvTxBuffer.append(writeData);

        // Start ALSA and drain timer on first data
        if (!freedvTxActive) {
            freedvTxActive = true;
            // Stop any existing ALSA session (started by normal mic path)
            if (usbAudioOutput->state() != QAudio::StoppedState)
                usbAudioOutput->stop();
            usbAudioOutputDevice = nullptr;
            usbTxReset();

            usbAudioOutputDevice = usbAudioOutput->start();
            if (usbAudioOutputDevice) {
                txAudioActive = true;
                preTxBuffering = false;
                // Pre-fill ALSA with silence for headroom
                QByteArray prefill(4800 * usbOutputChannels, 0);  // 50ms
                usbAudioOutputDevice->write(prefill);

                if (!freedvTxDrainTimer) {
                    freedvTxDrainTimer = new QTimer(this);
                    freedvTxDrainTimer->setTimerType(Qt::PreciseTimer);
                    connect(freedvTxDrainTimer, &QTimer::timeout, this, &webServer::drainFreeDVTxBuffer);
                }
                freedvTxDrainTimer->start(10);  // 10ms ticks
                qInfo() << "Web: FreeDV TX started, ALSA bufSize=" << usbAudioOutput->bufferSize();
            } else {
                qWarning() << "Web: FreeDV TX ALSA start() failed";
                freedvTxActive = false;
            }
        }
    } else if (txConverter) {
        flexFreedvLevel(audio.data);
        emit sendToTxConverter(audio);
    }
}

// The radio is back in receive: the over's audio is out. The flag stayed set
// until the mode was turned off, which kept a remote receiver muted and
// packet TX refused. The next over starts the sound card afresh.
void webServer::freedvTxIdle()
{
    if (!freedvTxActive || nnrTx_ || remoteAir_ || pttClient || ysfTxOn) return;
    freedvTxBuffer.clear();
    freedvTxActive = false;
    if (freedvTxDrainTimer) freedvTxDrainTimer->stop();
}

void webServer::drainFreeDVTxBuffer()
{
    if (!usbAudioOutputDevice) return;

    // Write 10ms per tick (48kHz × 2 bytes × channels × 0.010s)
    int chunkSize = 960 * usbOutputChannels;  // 960 bytes mono, 1920 stereo

    if (freedvTxBuffer.size() >= chunkSize) {
        usbAudioOutputDevice->write(freedvTxBuffer.left(chunkSize));
        freedvTxBuffer.remove(0, chunkSize);
    } else if (!freedvTxBuffer.isEmpty()) {
        // Partial data: pad with silence to maintain timing
        QByteArray chunk = freedvTxBuffer;
        chunk.append(QByteArray(chunkSize - chunk.size(), 0));
        usbAudioOutputDevice->write(chunk);
        freedvTxBuffer.clear();
    } else if (radeEooDraining) {
        // One-shot RADE EOO frame fully drained — stop ALSA and clean up.
        // PKT no longer rides this drain function; it has its own pacer
        // (drainPacketUsbTxBuffer) and an event-driven unkey via
        // QAudioOutput::stateChanged → IdleState.
        radeEooDraining = false;
        freedvTxActive = false;
        freedvTxDrainTimer->stop();
        txAudioActive = false;
        if (usbAudioOutput) {
            usbAudioOutput->stop();
            usbAudioOutputDevice = nullptr;
        }
        qInfo() << "Web: RADE EOO drain complete, ALSA stopped";
        return;
    } else {
        // No data: write silence to keep ALSA fed
        QByteArray silence(chunkSize, 0);
        usbAudioOutputDevice->write(silence);
    }
}

void webServer::onFreeDVStats(float snr, bool sync)
{
    freedvSNR = snr;
    bool wasSync = freedvSync;
    freedvSync = sync;
    if (sync != wasSync) {
        QJsonObject notify;
        notify["type"] = "freedvStatus";
        notify["freedvSync"] = sync;
        notify["freedvSNR"] = (double)snr;
        sendJsonToAll(notify);

        if (freedvReporter) {
            if (sync) {
                // Sync acquired: send immediate report, start periodic updates
                lastReportedCallsign.clear();
                if (!remoteRxActive()) freedvReporter->updateRxSpot(QString(), freedvModeName, (int)snr);
                startReporterSnrTimer();
            } else {
                // Sync lost: stop periodic updates
                stopReporterSnrTimer();
            }
        }
    }
    updateFdvGuess();
}
// A callsign decoded in either FreeDV family: kept in the heard list and
// shown on every page (classic modes during the over, RADE after its EOO).
void webServer::noteFreeDVCallsign(const QString &callsign)
{
    QJsonObject e;
    e["callsign"] = callsign;
    e["mode"] = freedvModeName;
    e["snr"] = double(qRound(freedvSNR * 10.0f)) / 10.0;
    e["at"] = double(QDateTime::currentMSecsSinceEpoch());
    for (int i = fdvHeard_.size() - 1; i >= 0; --i)
        if (fdvHeard_.at(i).toObject().value("callsign").toString() == callsign) fdvHeard_.removeAt(i);
    fdvHeard_.prepend(e);
    while (fdvHeard_.size() > 10) fdvHeard_.removeLast();
    QJsonObject o = e;
    o["type"] = "freedvCallsign";
    sendJsonToAll(o);
}

void webServer::onFreeDVRxCallsign(const QString &callsign)
{
    qInfo() << "FreeDV: decoded callsign:" << callsign;
    // The text channel repeats the callsign through the over: tell the page
    // once per change, not on every repeat.
    if (fdvHeard_.isEmpty() || fdvHeard_.first().toObject().value("callsign").toString() != callsign
        || QDateTime::currentMSecsSinceEpoch() - qint64(fdvHeard_.first().toObject().value("at").toDouble()) > 5000)
        noteFreeDVCallsign(callsign);
    lastReportedCallsign = callsign;
    if (freedvReporter && freedvSync)
        if (!remoteRxActive()) freedvReporter->updateRxSpot(callsign, freedvModeName, (int)freedvSNR);   // punch list 103: heard on a remote receiver, not here
}

// "waiting" replaces "connecting" when a reporter is enabled but the
// matching mode (FreeDV or FT8/FT4) is not currently active — there is
// nothing to connect to yet, so saying "connecting" would be misleading.
static QString reporterDisplayState(SpotReporter::State s, bool enabled, bool modeActive)
{
    if (!enabled) return QStringLiteral("disconnected");
    if (!modeActive) return QStringLiteral("waiting");
    switch (s) {
    case SpotReporter::Disconnected: return QStringLiteral("disconnected");
    case SpotReporter::Connecting:   return QStringLiteral("connecting");
    case SpotReporter::Connected:    return QStringLiteral("connected");
    case SpotReporter::Error:        return QStringLiteral("error");
    }
    return QStringLiteral("disconnected");
}

void webServer::notifyFreedvReporterStatus()
{
    SpotReporter::State s = freedvReporter ? freedvReporter->state()
                                           : SpotReporter::Disconnected;
    QJsonObject notify;
    notify["type"] = "reporterStatus";
    notify["enabled"] = reporterEnabled;
    notify["state"] = reporterDisplayState(s, reporterEnabled, freedvEnabled);
    sendJsonToAll(notify);
}

void webServer::notifyPskReporterStatus()
{
    SpotReporter::State s = pskReporter ? pskReporter->state()
                                        : SpotReporter::Disconnected;
    QJsonObject notify;
    notify["type"] = "pskReporterStatus";
    notify["enabled"] = pskReporterEnabled;
    notify["state"] = reporterDisplayState(s, pskReporterEnabled, digiActive);
    sendJsonToAll(notify);
}

void webServer::onReporterStateChanged(int /*state*/)
{
    notifyFreedvReporterStatus();
}

void webServer::onPskReporterStateChanged(int /*state*/)
{
    notifyPskReporterStatus();
}

void webServer::startReporterSnrTimer()
{
    if (!reporterSnrTimer) {
        reporterSnrTimer = new QTimer(this);
        reporterSnrTimer->setInterval(4000);
        connect(reporterSnrTimer, &QTimer::timeout, this, [this]() {
            if (freedvReporter && freedvSync)
                if (!remoteRxActive()) freedvReporter->updateRxSpot(lastReportedCallsign, freedvModeName, (int)freedvSNR);
        });
    }
    reporterSnrTimer->start();
}

void webServer::stopReporterSnrTimer()
{
    if (reporterSnrTimer)
        reporterSnrTimer->stop();
    lastReportedCallsign.clear();
}

void webServer::onRadeRxReady(audioPacket audio)
{
    // Same output path as FreeDV: decoded speech -> converter or direct to browser
    if (voteActive()) { deliverRxPcm(audio); return; }
    if (rxConverter) {
        emit sendToConverter(audio);
    } else {
        quint16 rateDiv = static_cast<quint16>(rigSampleRate / 1000);
        QByteArray msg;
        int headerSize = 6;
        msg.resize(headerSize + audio.data.size());
        msg[0] = 0x02;
        msg[1] = 0x00;
        quint16 seq = audioSeq++;
        memcpy(msg.data() + 2, &seq, 2);
        memcpy(msg.data() + 4, &rateDiv, 2);
        memcpy(msg.data() + headerSize, audio.data.constData(), audio.data.size());
        sendBinaryToAudioClients(msg);
    }
}

void webServer::onRadeTxReady(audioPacket audio)
{
    // Same output path as FreeDV TX: modem tones -> USB ALSA or LAN converter
    if (usbAudioOutput && txAudioConfigured) {
        QByteArray writeData;
        if (usbOutputChannels == 2) {
            int numSamples = audio.data.size() / 2;
            writeData.resize(numSamples * 4);
            const qint16 *src = reinterpret_cast<const qint16 *>(audio.data.constData());
            qint16 *dst = reinterpret_cast<qint16 *>(writeData.data());
            for (int i = 0; i < numSamples; i++) {
                dst[i * 2] = src[i];
                dst[i * 2 + 1] = src[i];
            }
        } else {
            writeData = audio.data;
        }

        // RADE uses a fixed TX level. The modem is a full-duty constant-envelope
        // signal, and radeprocessor.cpp already applies its txScale(). Multiplying
        // by a drifting freedvTxGain on top caused progressive power loss — use a
        // known-good constant instead and keep the ALC loop out of RADE entirely.
        {
            qint16 *samples = reinterpret_cast<qint16 *>(writeData.data());
            int count = writeData.size() / (int)sizeof(qint16);
            for (int i = 0; i < count; i++)
                samples[i] = qBound((int)-32768, (int)(samples[i] * RADE_TX_GAIN), (int)32767);
        }

        freedvTxBuffer.append(writeData);

        if (!freedvTxActive) {
            freedvTxActive = true;
            if (usbAudioOutput->state() != QAudio::StoppedState)
                usbAudioOutput->stop();
            usbAudioOutputDevice = nullptr;
            usbTxReset();

            usbAudioOutputDevice = usbAudioOutput->start();
            if (usbAudioOutputDevice) {
                txAudioActive = true;
                preTxBuffering = false;
                QByteArray prefill(4800 * usbOutputChannels, 0);
                usbAudioOutputDevice->write(prefill);

                if (!freedvTxDrainTimer) {
                    freedvTxDrainTimer = new QTimer(this);
                    freedvTxDrainTimer->setTimerType(Qt::PreciseTimer);
                    connect(freedvTxDrainTimer, &QTimer::timeout, this, &webServer::drainFreeDVTxBuffer);
                }
                freedvTxDrainTimer->start(10);
                qInfo() << "Web: RADE TX started, ALSA bufSize=" << usbAudioOutput->bufferSize();
            } else {
                qWarning() << "Web: RADE TX ALSA start() failed";
                freedvTxActive = false;
            }
        }
    } else if (txConverter) {
        flexFreedvLevel(audio.data);
        emit sendToTxConverter(audio);
    }
}

void webServer::onRadeStats(float snr, bool sync, float freqOffset, int mistune)
{
    freedvMistune = sync ? 0 : mistune;
    freedvSNR = snr;
    freedvFreqOffset = freqOffset;
    bool wasSync = freedvSync;
    freedvSync = sync;
    if (sync != wasSync) {
        QJsonObject notify;
        notify["type"] = "freedvStatus";
        notify["freedvSync"] = sync;
        notify["freedvSNR"] = (double)snr;
        notify["freedvFreqOffset"] = (double)freqOffset;
        sendJsonToAll(notify);
        if (freedvReporter) {
            if (sync) {
                // Sync acquired: send immediate report, start periodic updates
                lastReportedCallsign.clear();
                if (!remoteRxActive()) freedvReporter->updateRxSpot(QString(), freedvModeName, (int)snr);
                startReporterSnrTimer();
            } else {
                // Sync lost: stop periodic updates
                stopReporterSnrTimer();
            }
        }
        // Callsign clearing is handled by a timer started in onRadeRxCallsign.
    }
    updateFdvGuess();
}

// Punch list 39: while FreeDV / RADE is synced, the station FreeDV Reporter
// says is transmitting on our frequency, shown on the page as "CALL?" until
// the callsign itself decodes. Never reported back as heard.
void webServer::updateFdvGuess()
{
    QString guess;
    if (freedvEnabled && freedvSync && freedvReporter && freedvReporter->state() == SpotReporter::Connected)
        guess = freedvReporter->transmittingNear(1000);
    if (guess == fdvGuess_) return;
    fdvGuess_ = guess;
    QJsonObject o;
    o["type"] = "freedvGuess";
    o["callsign"] = guess;
    sendJsonToAll(o);
}

void webServer::onRadeRxCallsign(const QString &callsign)
{
    // RADE V2 repeats the callsign every 4.5 s through the over: the page is
    // refreshed each time, the log and FreeDV Reporter get it once per over
    // (the 4 s report timer carries it from there).
    const bool repeat = freedvSync && callsign == lastReportedCallsign;
    radeRxCallsign = callsign;
    noteFreeDVCallsign(callsign);

    // Send to browser
    QJsonObject notify;
    notify["type"] = "radeCallsign";
    notify["callsign"] = callsign;
    sendJsonToAll(notify);

    // Clear the callsign from the UI after 5 seconds
    if (!radeCallsignClearTimer) {
        radeCallsignClearTimer = new QTimer(this);
        radeCallsignClearTimer->setSingleShot(true);
        connect(radeCallsignClearTimer, &QTimer::timeout, this, [this]() {
            radeRxCallsign.clear();
            QJsonObject csNotify;
            csNotify["type"] = "radeCallsign";
            csNotify["callsign"] = QString();
            sendJsonToAll(csNotify);
        });
    }
    radeCallsignClearTimer->start(5000);

    // Report to FreeDV Reporter with the decoded callsign.
    if (repeat) return;
    // No sync check: RADE V1's callsign arrives from the EOO frame which is
    // the last frame — sync is already lost by the time the callback fires.
    lastReportedCallsign = callsign;
    if (freedvReporter && remoteRxActive()) {
        // Punch list 103: heard on a remote receiver, not at this station.
        qInfo() << "Web: not reporting" << callsign << "to FreeDV Reporter - heard on a remote receiver";
    } else if (freedvReporter) {
        qInfo() << "Web: reporting RX spot to FreeDV Reporter:" << callsign
                << "mode=" << freedvModeName << "snr=" << (int)freedvSNR;
        freedvReporter->updateRxSpot(callsign, freedvModeName, (int)freedvSNR);
    } else {
        qInfo() << "Web: no FreeDV Reporter instance, skipping RX spot";
    }

    qInfo() << "Web: RADE decoded callsign:" << callsign;
}

void webServer::onPacketRxDecoded(int chan, QJsonObject frame)
{
    QJsonObject msg = frame;
    msg["type"] = "packetRxFrame";
    msg["chan"] = chan;
    msg["ts"] = QDateTime::currentMSecsSinceEpoch();
    sendJsonToAll(msg);

    qInfo() << "Web: packet RX chan=" << chan
            << "src=" << frame.value("src").toString()
            << "dst=" << frame.value("dst").toString()
            << "info=" << frame.value("info").toString();
}

void webServer::onPacketTxDecoded(int chan, QJsonObject frame)
{
    QJsonObject msg = frame;
    msg["type"] = "packetRxFrame";   // shared handler in the web UI
    msg["chan"] = chan;
    msg["tx"] = true;
    msg["ts"] = QDateTime::currentMSecsSinceEpoch();
    sendJsonToAll(msg);
}

void webServer::onAprsStationUpdated(QJsonObject station)
{
    // Already has type="aprsStation" set inside the processor.
    sendJsonToAll(station);
}

void webServer::onAprsStationsCleared()
{
    QJsonObject msg;
    msg["type"] = "aprsSnapshot";
    msg["stations"] = QJsonArray();
    if (aprsProc) msg["beacon"] = aprsProc->beaconJson();
    sendJsonToAll(msg);
}

// The rig's frequency and mode now; false when they are not known.
bool webServer::aprsBeaconTuning(quint64 &hz, QString &mode)
{
    if (!queue || !rigCaps) return false;
    const vfoCommandType t = queue->getVfoCommand(vfoA, 0, false);
    const cacheItem f = operatingFreqCache(t), m = operatingModeCache(t);
    hz = f.value.isValid() ? f.value.value<freqt>().Hz : 0;
    mode = m.value.isValid() ? modeToString(m.value.value<modeInfo>()) : QString();
    return hz > 0 && !mode.isEmpty();
}

// The periodic beacon runs without a browser, so it must not follow the dial:
// it belongs to the frequency and mode it was enabled on and is dropped, not
// held, when either has changed.
bool webServer::aprsBeaconOnFrequency()
{
    quint64 hz = 0;
    QString mode;
    if (!aprsProc || !aprsBeaconTuning(hz, mode)) return false;
    // Someone is on the air (split shows the transmit frequency): not now.
    const cacheItem tx = queue->getCache(funcTransceiverStatus, 0);
    if (txHeld() || (tx.value.isValid() && tx.value.toBool())) return false;
    if (qAbs(qint64(hz) - qint64(aprsBeaconHz_)) <= 1000 && mode == aprsBeaconMode_) return true;
    qInfo().noquote() << "Web: APRS beacon off - enabled on" << aprsBeaconHz_ << aprsBeaconMode_
                      << "- the rig is on" << hz << mode;
    aprsProc->stopBeacon();
    broadcastAprsBeacon(QStringLiteral("Beacon off: the frequency or mode changed"));
    return false;
}

void webServer::broadcastAprsBeacon(const QString &reason)
{
    if (!aprsProc) return;
    QJsonObject msg{{"type", "aprsBeacon"}, {"beacon", aprsProc->beaconJson()}};
    if (!reason.isEmpty()) msg["reason"] = reason;
    sendJsonToAll(msg);
}

// Pick the DATA MOD OFF input matching our audio transport: LAN when
// LAN-connected, otherwise USB. The LAN input is matched by name
// ("LAN"/"WLAN") — its numeric type is inconsistent across rig files
// (inputLAN on the IC-7610, but inputMICACCA on the IC-9700/IC-7300 MK2),
// whereas the name is uniform. Fall back to USB if the rig lists no LAN
// input. (issue #72)
bool webServer::pickDataModInput(rigInput &out) const
{
    if (!rigCaps) return false;
    if (lanMode) {
        for (const rigInput &inp : rigCaps->inputs) {
            if (inp.name.contains("LAN", Qt::CaseInsensitive)) {
                out = inp;
                return true;
            }
        }
    }
    for (const rigInput &inp : rigCaps->inputs) {
        if (inp.type == inputUSB) {
            out = inp;
            return true;
        }
    }
    return false;
}

// The modulation level that belongs to our audio: a LAN rig transmits from
// its LAN input, whose level is not the USB one (audit 6.3).
funcs webServer::micLevelFunc() const
{
    rigInput in;
    if (lanMode && rigCaps && rigCaps->commands.contains(funcLANModLevel)
            && pickDataModInput(in) && in.name.contains("LAN", Qt::CaseInsensitive))
        return funcLANModLevel;
    return funcUSBModLevel;
}

// Route the radio's modulator to our audio transport before a packet TX.
// The mic path does this in enableMic, but packet TX (APRS beacons,
// terminal sessions) never involves the mic — without this the radio
// keys up with the DATA MOD OFF input pointing at MIC/USB while the
// AFSK arrives over LAN, transmitting a dead carrier.
void webServer::queuePacketModInput()
{
    rigInput modInput;
    if (!queue || !pickDataModInput(modInput)) return;
    queue->addUnique(priorityImmediate,
                     queueItem(funcDATAOffMod,
                               QVariant::fromValue<rigInput>(modInput), false, 0));
    if (!packetModInputLogged) {
        packetModInputLogged = true;
        qInfo() << "Web: Set DATA MOD OFF to" << modInput.name << "for packet TX";
    }
}

// Beacon TX: AprsProcessor asked us to transmit a UI frame.  Mirror the
// packetTx command path so PTT / draining / status messages stay
// consistent with operator-initiated TX.
void webServer::onAprsBeaconRequested(QString src, QString dst,
                                      QStringList path, QString info)
{
    if (!packetEnabled || !dwProc) {
        qWarning() << "Web: APRS beacon dropped — packet modem not enabled";
        return;
    }
    if (!(txAudioConfigured && usbAudioOutput) && !txConverter) {
        qWarning() << "Web: APRS beacon dropped — TX audio not configured";
        return;
    }
    if (packetTxBusy || freedvTxActive || txHeld()) {
        qInfo() << "Web: APRS beacon dropped — TX already in progress";
        return;
    }
    if (src.isEmpty() || dst.isEmpty() || info.isEmpty()) return;

    QString monitor = src + ">" + dst;
    if (!path.isEmpty()) monitor += "," + path.join(",");
    monitor += ":" + info;

    setPacketTxBusy(true);
    queuePacketModInput();
    queue->add(priorityImmediate,
               queueItem(funcTransceiverStatus,
                         QVariant::fromValue<bool>(true), false, uchar(0)));
    queue->addUnique(priorityHighest,
                     queueItem(funcALCMeter, true, 0));

    QMetaObject::invokeMethod(dwProc, "transmitFrame", Qt::QueuedConnection,
                              Q_ARG(QString, monitor));

    QJsonObject notify;
    notify["type"] = "packetTxStarted";
    notify["monitor"] = monitor;
    sendJsonToAll(notify);
    qInfo().noquote() << "Web: APRS beacon TX queued:" << monitor;
}

// Receives the complete encoded burst for a single AX.25 frame (entire
// preamble+frame+postamble in one audioPacket).  USB path: appends to the
// PKT-owned packetUsbTxBuffer and lets drainPacketUsbTxBuffer feed ALSA
// in 10 ms slices; the radio is unkeyed when QAudioOutput goes
// IdleState (queue underran), gated by packetTxAwaitingIdle.  LAN path:
// 20 ms slices into the TX converter, unkey 50 ms after the last chunk.
// packetTxBusy is held high across both paths until the radio is unkeyed.
void webServer::onPacketTxReady(audioPacket audio)
{
    // Tee the TX PCM to audio clients for waterfall visualisation.  Radios
    // mute their RX path while keyed, so the browser otherwise sees pure
    // silence during TX — the web UI feeds this back into the same analyser
    // so the TX signal is visible.  Binary format mirrors RX (msgType 0x04):
    //   [0x04][0x00][seq_u16LE][rateDiv_u16LE][PCM_Int16LE...]
    if (!audioClients.isEmpty() && !audio.data.isEmpty()) {
        quint32 rate = rigSampleRate ? rigSampleRate : 48000;
        quint16 rateDiv = static_cast<quint16>(rate / 1000);
        QByteArray msg;
        int headerSize = 6;
        msg.resize(headerSize + audio.data.size());
        msg[0] = 0x04;
        msg[1] = 0x00;
        quint16 seq = audioSeq++;
        memcpy(msg.data() + 2, &seq, 2);
        memcpy(msg.data() + 4, &rateDiv, 2);
        memcpy(msg.data() + headerSize, audio.data.constData(), audio.data.size());
        sendBinaryToAudioClients(msg);
    }

    // If a connected-mode file transfer is in progress, this audio burst
    // is the encoding of the YAPP frame we queued last — advance
    // progress and pump the next one.  Doing it here (rather than on a
    // Qt timer) keeps at most one frame in ax25_link's queue, so Abort
    // doesn't leave a long tail of pre-queued frames on the air.
    if (TerminalSession *x = yappFindActiveTxXfer()) {
        x->xfer.framesSent++;
        if (x->xfer.framesPlanned > 0) {
            x->xfer.done = qMin<qint64>(x->xfer.total,
                (qint64)x->xfer.total * x->xfer.framesSent / x->xfer.framesPlanned);
        }
        xferBroadcastProgress(x);

        if (x->xfer.framesSent >= x->xfer.framesPlanned) {
            // EF audio just left the encoder.  Don't tear down yet —
            // YAPP says the transfer is only complete when the peer's
            // AF (ACK 0x03) arrives confirming they got the whole file.
            // The AF handler in yappHandleFrame() does the real
            // completion (broadcast end, scrollback "File sent",
            // clear xfer).  yappFindActiveTxXfer() gates on
            // phase == "active", so this transition stops the pump.
            x->xfer.phase = QStringLiteral("awaiting_af");
            QByteArray info = QStringLiteral("*** All frames sent — awaiting AF from peer").toUtf8();
            QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
            termAppendScrollback(x, e);
            termBroadcastData(x->sid, e);
            qInfo().noquote() << "Web: YAPP TX awaiting AF" << x->sid
                              << x->xfer.name << x->xfer.total << "B";

            // Safety net: if AF never arrives, declare failed after
            // 60 s.  Mirrors the awaiting_rr timer in yappSendFile.
            QString sid = x->sid;
            QTimer::singleShot(60000, this, [this, sid]() {
                TerminalSession *cur = termSessions.value(sid, nullptr);
                if (!cur || !cur->xfer.active) return;
                if (cur->xfer.phase != "awaiting_af") return;
                QByteArray info = QStringLiteral("*** No AF from peer — transfer may have failed").toUtf8();
                QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
                termAppendScrollback(cur, e);
                termBroadcastData(cur->sid, e);
                xferBroadcastEnd(cur, /*aborted=*/true);
                cur->xfer = XferState{};
                qWarning().noquote() << "Web: YAPP TX AF timeout" << sid;
            });
        } else {
            yappPumpNextFrame(x);
        }
    }

    auto unkey = [this]() {
        if (queue) {
            queue->add(priorityImmediate,
                       queueItem(funcTransceiverStatus,
                                 QVariant::fromValue<bool>(false), false, uchar(0)));
            queue->del(funcALCMeter, 0);
        }
    };

    // Key PTT if no burst is currently in flight.  The packetTx command
    // does this itself before invoking transmitFrame, so packetTxBusy
    // is already true on that path; for connected-mode TX (AX25LinkProcessor
    // → transmitFrameBytes), nothing has keyed the radio yet, so do it
    // here.  Drain logic (drainPacketUsbTxBuffer / drainPacketLanTxBuffer)
    // handles the unkey when the buffer empties.
    if (!packetTxBusy && txHeld()) {
        // Someone is talking: this burst would go out over them and its end
        // unkey them. The link layer sends the frame again.
        qInfo() << "Web: packet frame not sent - the radio is keyed by" << txHolderName();
        return;
    }
    if (!packetTxBusy) {
        if (queue) {
            queuePacketModInput();
            queue->add(priorityImmediate,
                       queueItem(funcTransceiverStatus,
                                 QVariant::fromValue<bool>(true), false, uchar(0)));
            queue->addUnique(priorityHighest,
                             queueItem(funcALCMeter, true, 0));
        }
        setPacketTxBusy(true);
    }

    // LAN path: route through the TX converter instead of USB output.
    // The Opus encoder inside audioConverter only accepts specific frame
    // sizes (2.5 / 5 / 10 / 20 / 40 / 60 ms at sample rate), so a single
    // multi-hundred-ms blob would be dropped.  Chunk into 20 ms slices
    // and emit them at wall-clock rate — matches the mic path and keeps
    // the rig's UDP audio jitter buffer happy.
    if (!usbAudioOutput || !txAudioConfigured) {
        if (txConverter) {
            quint32 rate = rigSampleRate ? rigSampleRate : 48000;
            packetLanTxChunkBytes = (int)(rate / 50) * (int)sizeof(qint16);
            // APPEND — multiple YAPP frames arrive back-to-back during a
            // file transfer; replacing the buffer here would truncate any
            // audio still being drained from the previous frame and garble
            // the on-air stream, triggering AX.25 retries.  Timer only
            // starts on the first frame; subsequent calls just extend the
            // playout.
            bool wasIdle = packetLanTxBuffer.isEmpty()
                           && (!packetLanTxTimer || !packetLanTxTimer->isActive());
            flexPacketLevel(audio.data);
            packetLanTxBuffer.append(audio.data);
            if (!packetLanTxTimer) {
                packetLanTxTimer = new QTimer(this);
                packetLanTxTimer->setTimerType(Qt::PreciseTimer);
                connect(packetLanTxTimer, &QTimer::timeout,
                        this, &webServer::drainPacketLanTxBuffer);
            }
            qInfo() << "Web: Packet LAN TX"
                    << (wasIdle ? "started" : "appended")
                    << "bytes=" << audio.data.size()
                    << "total=" << packetLanTxBuffer.size()
                    << "chunkBytes=" << packetLanTxChunkBytes;
            if (wasIdle) packetLanTxTimer->start(20);
            return;
        }
        qWarning() << "Web: Packet TX: no USB output and no TX converter";
        setPacketTxBusy(false);
        unkey();
        QJsonObject notify;
        notify["type"] = "packetTxFailed";
        notify["reason"] = "no TX audio path available";
        sendJsonToAll(notify);
        return;
    }

    // USB path: append raw mono to PKT-owned buffer, kick off ALSA on
    // first data, drain via packetUsbTxDrainTimer at 10 ms ticks.  The
    // unkey is driven by QAudioOutput::stateChanged → IdleState (Qt's
    // queue underran) instead of a fixed post-empty timer, so the PTT
    // drops within ~30 ms of the last sample actually leaving the
    // soundcard rather than ~300 ms after the app buffer emptied.
    packetUsbTxBuffer.append(audio.data);
    setPacketTxBusy(true);

    // New frame arrived during the post-empty wait — cancel pending unkey
    // and resume pacing so the radio stays keyed across the gap.  This
    // matters most for back-to-back YAPP frames where a small gap between
    // dwThread bursts must not unkey the radio.
    if (packetTxAwaitingIdle) {
        packetTxAwaitingIdle = false;
        if (packetTxIdleWatchdog) packetTxIdleWatchdog->stop();
        if (packetUsbTxDrainTimer && !packetUsbTxDrainTimer->isActive())
            packetUsbTxDrainTimer->start(10);
    }

    if (!packetUsbTxActive) {
        packetUsbTxActive = true;
        // Stop any prior ALSA session (e.g. mic was active).  Mode mutex
        // means this is rare; keep the safety net.
        if (usbAudioOutput->state() != QAudio::StoppedState)
            usbAudioOutput->stop();
        usbAudioOutputDevice = nullptr;
        usbTxReset();

        usbAudioOutputDevice = usbAudioOutput->start();
        if (!usbAudioOutputDevice) {
            qWarning() << "Web: PKT TX ALSA start() failed";
            packetUsbTxActive = false;
            setPacketTxBusy(false);
            packetUsbTxBuffer.clear();
            unkey();
            QJsonObject notify;
            notify["type"] = "packetTxFailed";
            notify["reason"] = "audio output start failed";
            sendJsonToAll(notify);
            return;
        }
        txAudioActive = true;
        preTxBuffering = false;
        // 20 ms silence prefill — enough headroom that the 10 ms drain
        // timer can be jittered by ~one tick without underrunning the
        // first symbol, but small enough that ALSA's tail at end-of-
        // burst (~prefill) drains quickly when we stop writing.  The
        // FreeDV/RADE paths still use a larger 50 ms prefill because
        // their continuous codec output is more sensitive to underrun.
        const int prefillBytes = (int)((rigSampleRate ? rigSampleRate : 48000) / 50)
                                 * (int)sizeof(qint16) * usbOutputChannels;
        QByteArray prefill(prefillBytes, 0);
        usbAudioOutputDevice->write(prefill);

        if (!packetUsbTxDrainTimer) {
            packetUsbTxDrainTimer = new QTimer(this);
            packetUsbTxDrainTimer->setTimerType(Qt::PreciseTimer);
            connect(packetUsbTxDrainTimer, &QTimer::timeout,
                    this, &webServer::drainPacketUsbTxBuffer);
        }
        packetUsbTxDrainTimer->start(10);
        qInfo() << "Web: PKT USB TX started, audioBytes=" << audio.data.size()
                << "bufSize=" << usbAudioOutput->bufferSize();
    }
}

void webServer::onPacketTxFailed(QString reason)
{
    qWarning() << "Web: Packet TX failed:" << reason;
    // Release the TX slot and unkey if we already keyed.
    setPacketTxBusy(false);
    packetTxAwaitingIdle = false;
    if (packetTxIdleWatchdog) packetTxIdleWatchdog->stop();
    if (packetUsbTxDrainTimer) packetUsbTxDrainTimer->stop();
    packetUsbTxBuffer.clear();
    bool tookUsbSession = packetUsbTxActive;
    packetUsbTxActive = false;
    // Mirror the unkey path's mic recovery: if PKT had taken over the ALSA
    // session, stop it and re-arm the mic pre-buffer for the still-
    // streaming mic client.
    if (tookUsbSession && usbAudioOutput) {
        if (usbAudioOutput->state() != QAudio::StoppedState)
            usbAudioOutput->stop();
        usbAudioOutputDevice = nullptr;
        txAudioActive = false;
        usbTxReset();
        if (micActiveClient) {
            preTxBuffer.clear();
            preTxBuffering = true;
        }
    }
    if (queue) {
        queue->add(priorityImmediate,
                   queueItem(funcTransceiverStatus,
                             QVariant::fromValue<bool>(false), false, uchar(0)));
        queue->del(funcALCMeter, 0);
    }
    QJsonObject notify;
    notify["type"] = "packetTxFailed";
    notify["reason"] = reason;
    sendJsonToAll(notify);
}

// LAN path drain: feeds one 20 ms chunk per tick into the TX converter.
// The chunker emits at real-time rate, so when packetLanTxBuffer empties
// the audio is already in flight to the rig (UDP send queue + network +
// rig's UDP audio jitter buffer).  Add a small slack for the rig-side
// jitter buffer (~40–60 ms typical on Icom UDP audio); 50 ms covers it
// without the wasteful airtime of the old 300 ms guess.
void webServer::drainPacketLanTxBuffer()
{
    if (packetLanTxBuffer.isEmpty()) {
        if (packetLanTxTimer) packetLanTxTimer->stop();
        qDebug() << "Web: Packet LAN TX drained, scheduling unkey";
        QTimer::singleShot(50, this, [this]() {
            setPacketTxBusy(false);
            if (queue) {
                queue->add(priorityImmediate,
                           queueItem(funcTransceiverStatus,
                                     QVariant::fromValue<bool>(false), false, uchar(0)));
                queue->del(funcALCMeter, 0);
            }
            QJsonObject notify;
            notify["type"] = "packetTxComplete";
            sendJsonToAll(notify);
        });
        return;
    }

    int take = qMin(packetLanTxChunkBytes, packetLanTxBuffer.size());
    audioPacket chunk;
    chunk.data = packetLanTxBuffer.left(take);
    chunk.time = QTime::currentTime();
    chunk.volume = 1.0;
    packetLanTxBuffer.remove(0, take);
    emit sendToTxConverter(chunk);
}

// PKT USB drain.  Pops one 10 ms chunk per tick and writes it via the
// shared writer.  When the last byte goes out we stop the timer in the
// same tick (not the next one — that wasted ~10 ms of PTT-on time) and
// flip into packetTxAwaitingIdle; QAudioOutput's stateChanged →
// IdleState then drives the unkey (no fixed-300 ms guess).
void webServer::drainPacketUsbTxBuffer()
{
    if (!usbAudioOutputDevice) return;

    // 10 ms @ rigSampleRate, mono int16.  rigSampleRate is 48000 in
    // practice; chunkSize falls out at 960 bytes mono.
    const quint32 rate = rigSampleRate ? rigSampleRate : 48000;
    const int chunkSize = (int)(rate / 100) * (int)sizeof(qint16);

    auto enterAwaitingIdle = [this]() {
        packetUsbTxDrainTimer->stop();
        packetTxAwaitingIdle = true;
        qInfo() << "Web: PKT USB drain complete — awaiting ALSA idle";

        // If ALSA is already idle right now (rare race where the prefill
        // never queued behind real audio), stateChanged won't fire again
        // — schedule the handler to run on the next event loop tick.
        if (usbAudioOutput && usbAudioOutput->state() == QAudio::IdleState) {
            QMetaObject::invokeMethod(this, [this]() {
                onUsbAudioOutputStateChanged(QAudio::IdleState);
            }, Qt::QueuedConnection);
            return;
        }

        // Backstop watchdog.  On some Qt5/ALSA configurations — notably
        // raw hw: devices that fell back to nearestFormat (e.g. IC-7300
        // CODEC negotiating 44100/stereo when 48000/mono was requested)
        // — QAudioOutput::stateChanged(IdleState) is never delivered when
        // the buffer underruns, leaving the radio keyed indefinitely.
        // Fire the unkey ourselves after a generous bound: the device
        // queue cannot exceed ~prefill (20 ms) plus drain-rate skew over
        // the burst (~10 % of the burst duration), so 500 ms is well past
        // any legitimate drain even for the longest single AX.25 frame.
        if (!packetTxIdleWatchdog) {
            packetTxIdleWatchdog = new QTimer(this);
            packetTxIdleWatchdog->setSingleShot(true);
            connect(packetTxIdleWatchdog, &QTimer::timeout, this, [this]() {
                if (!packetTxAwaitingIdle) return;
                qInfo() << "Web: PKT USB idle watchdog — IdleState never fired, forcing unkey";
                onUsbAudioOutputStateChanged(QAudio::IdleState);
            });
        }
        packetTxIdleWatchdog->start(500);
    };

    if (packetUsbTxBuffer.size() >= chunkSize) {
        QByteArray chunk = packetUsbTxBuffer.left(chunkSize);
        packetUsbTxBuffer.remove(0, chunkSize);
        txWritePcmFrame(chunk, /*applyGain=*/true);
        // If that was the last full chunk and nothing's queued behind it,
        // there's no more useful work for the timer — flip to awaiting
        // now instead of burning another 10 ms tick to discover empty.
        if (packetUsbTxBuffer.isEmpty()) enterAwaitingIdle();
    } else if (!packetUsbTxBuffer.isEmpty()) {
        // Partial trailing data: pad with silence to maintain timing.
        QByteArray chunk = packetUsbTxBuffer;
        chunk.append(QByteArray(chunkSize - chunk.size(), 0));
        packetUsbTxBuffer.clear();
        txWritePcmFrame(chunk, /*applyGain=*/true);
        enterAwaitingIdle();
    } else {
        enterAwaitingIdle();
    }
}

// Triggers the PKT USB unkey precisely when Qt's queue underruns —
// i.e. the tail samples have actually been emitted.  Replaces the old
// 300 ms blind guard with an event-driven completion plus a tiny 5 ms
// slack for the rig's USB-audio chip buffer between Qt and the
// modulator.  Qt5's IdleState in ALSA push mode fires after the PCM
// device underruns, so the audio is already on the wire by then —
// the slack only covers the small DMA buffer downstream of ALSA.
void webServer::onUsbAudioOutputStateChanged(QAudio::State state)
{
    if (state != QAudio::IdleState) return;
    if (!packetTxAwaitingIdle) return;

    // Latch immediately so a follow-up Idle (e.g. from a stop/start
    // race during back-to-back transfers) can't queue a duplicate.
    packetTxAwaitingIdle = false;
    if (packetTxIdleWatchdog) packetTxIdleWatchdog->stop();

    QTimer::singleShot(5, this, [this]() {
        if (usbAudioOutput && usbAudioOutput->state() != QAudio::StoppedState)
            usbAudioOutput->stop();
        usbAudioOutputDevice = nullptr;
        packetUsbTxActive = false;
        txAudioActive = false;
        setPacketTxBusy(false);

        // PKT stole the ALSA session and left the device null.  If a mic
        // client is still streaming (its frames were dropped during the
        // burst), re-arm the pre-buffer so the next mic frames restart the
        // device — otherwise they'd hit a null device and be silently
        // dropped until the user toggled the mic.
        usbTxReset();
        if (micActiveClient && usbAudioOutput) {
            preTxBuffer.clear();
            preTxBuffering = true;
        }

        if (queue) {
            queue->add(priorityImmediate,
                       queueItem(funcTransceiverStatus,
                                 QVariant::fromValue<bool>(false), false, uchar(0)));
            queue->del(funcALCMeter, 0);
        }
        QJsonObject notify;
        notify["type"] = "packetTxComplete";
        sendJsonToAll(notify);
        qInfo() << "Web: PKT TX idle-driven unkey";
    });
}

// ---- Packet-modem pref persistence ----
//
// packetEnabled and packetMode survive a wfweb restart via the same
// QSettings file the rest of servermain uses.  Load at setupAudio() /
// setupUsbAudio() time (after dwProc exists so we can apply them);
// save on every user change.

void webServer::setSettingsFile(const QString &path)
{
    packetSettingsFile_ = path;
}

std::unique_ptr<QSettings> webServer::openSettings() const
{
    return std::unique_ptr<QSettings>(packetSettingsFile_.isEmpty()
        ? new QSettings()
        : new QSettings(packetSettingsFile_, QSettings::IniFormat));
}

void webServer::applyStationCallsign(const QString &callIn, const QString &gridIn, bool persist)
{
    const QString call = callIn.toUpper().trimmed();
    const QString grid = gridIn.toUpper().trimmed();
    const bool changed = call != reporterCallsign || (!grid.isEmpty() && grid != reporterGrid);
    reporterCallsign = call;
    if (!grid.isEmpty()) reporterGrid = grid;
    if (persist) {
        auto settings = openSettings();
        settings->setValue("Station/Callsign", reporterCallsign);
        settings->setValue("Station/Grid", reporterGrid);
    }
    qInfo().noquote() << "Station:" << (reporterCallsign.isEmpty() ? QStringLiteral("<no callsign>") : reporterCallsign)
                      << reporterGrid << (persist ? "(saved)" : "(from settings)");
    if (radeProcessor)
        QMetaObject::invokeMethod(radeProcessor, "setTxCallsign", Qt::QueuedConnection,
                                  Q_ARG(QString, reporterCallsign));
    if (freedvReporter) freedvReporter->setStation(reporterCallsign, reporterGrid);
    if (pskReporter)    pskReporter->setStation(reporterCallsign, reporterGrid);
    if (changed)
        sendJsonToAll(QJsonObject{{"type", "stationChanged"}, {"callsign", reporterCallsign}, {"grid", reporterGrid}});
}

// The CW bar has ten macro keys (slot 5 is the EDIT key, so it never holds
// one).  They used to live in each browser's localStorage, which meant
// setting them up again on every device and after every cache wipe (#141);
// now the settings file holds them under [CW] Macro1..Macro10 and every
// browser shows the same set, like the station callsign.
static const int kCwMacroSlots = 10;

static QString cwMacroKey(int slot)
{
    return QStringLiteral("CW/Macro%1").arg(slot);
}

void webServer::loadCwMacros()
{
    auto settings = openSettings();
    cwMacros_.clear();
    for (int slot = 1; slot <= kCwMacroSlots; slot++) {
        const QString text = settings->value(cwMacroKey(slot)).toString().trimmed();
        if (!text.isEmpty()) cwMacros_.insert(slot, text);
    }
    if (!cwMacros_.isEmpty())
        qInfo().noquote() << "CW macros:" << cwMacros_.size() << "(from settings)";
}

QJsonObject webServer::cwMacrosJson() const
{
    QJsonObject out;
    for (auto it = cwMacros_.cbegin(); it != cwMacros_.cend(); ++it)
        out[QString::number(it.key())] = it.value();
    return out;
}

void webServer::applyCwMacros(const QJsonObject &macros, const char *who)
{
    QMap<int, QString> next;
    for (auto it = macros.begin(); it != macros.end(); ++it) {
        bool ok = false;
        const int slot = it.key().toInt(&ok);
        if (!ok || slot < 1 || slot > kCwMacroSlots) continue;
        // The keyer takes upper-case text; 500 characters is far beyond any
        // macro and keeps a stray paste out of the settings file.
        const QString text = it.value().toString().trimmed().toUpper().left(500);
        if (!text.isEmpty()) next.insert(slot, text);
    }
    if (next == cwMacros_) return;
    cwMacros_ = next;

    auto settings = openSettings();
    for (int slot = 1; slot <= kCwMacroSlots; slot++) {
        if (cwMacros_.contains(slot)) settings->setValue(cwMacroKey(slot), cwMacros_.value(slot));
        else settings->remove(cwMacroKey(slot));
    }
    qInfo().noquote() << "CW macros:" << cwMacros_.size() << QString("(saved, from %1)").arg(who);
    sendJsonToAll(QJsonObject{{"type", "cwMacrosChanged"}, {"macros", cwMacrosJson()}});
}

// SSTV calling frequencies and picture templates. The panel defines and
// checks their contents; the server keeps them as JSON arrays, bounded in
// size, so every browser shows the same list.
static const int kSstvSettingMaxBytes = 32768;

static QJsonArray sstvArrayFromSetting(const QVariant &v)
{
    const QByteArray raw = v.toString().toUtf8();
    if (raw.isEmpty() || raw.size() > kSstvSettingMaxBytes) return QJsonArray();
    const QJsonDocument d = QJsonDocument::fromJson(raw);
    return d.isArray() ? d.array() : QJsonArray();
}

void webServer::loadSstvSettings()
{
    auto settings = openSettings();
    sstvFreqs_ = sstvArrayFromSetting(settings->value("SSTV/Frequencies"));
    sstvTemplates_ = sstvArrayFromSetting(settings->value("SSTV/Templates"));
}

void webServer::applySstvSettings(const QJsonObject &in, const char *who)
{
    auto settings = openSettings();
    bool changed = false;
    const auto take = [&](const char *key, const char *settingKey, QJsonArray &cur) {
        if (!in.contains(QLatin1String(key)) || !in.value(QLatin1String(key)).isArray()) return;
        const QJsonArray next = in.value(QLatin1String(key)).toArray();
        const QByteArray raw = QJsonDocument(next).toJson(QJsonDocument::Compact);
        if (raw.size() > kSstvSettingMaxBytes || next == cur) return;
        cur = next;
        if (next.isEmpty()) settings->remove(QLatin1String(settingKey));
        else settings->setValue(QLatin1String(settingKey), QString::fromUtf8(raw));
        changed = true;
    };
    take("freqs", "SSTV/Frequencies", sstvFreqs_);
    take("templates", "SSTV/Templates", sstvTemplates_);
    if (!changed) return;
    qInfo().noquote() << "SSTV settings saved, from" << who;
    sendJsonToAll(QJsonObject{{"type", "sstvSettings"}, {"freqs", sstvFreqs_}, {"templates", sstvTemplates_}});
}

void webServer::configureLogbook(const QString &logbookOverride,
                                 const QString &remoteLogOverride,
                                 bool noRemoteLog, bool remoteLogDecodes)
{
    auto settings = openSettings();

    // Station identity first: the logbook and the remote logger both stamp
    // QSOs with it.
    applyStationCallsign(settings->value("Station/Callsign").toString(),
                         settings->value("Station/Grid").toString(), false);
    reporterMessage = settings->value("Station/ReporterMessage").toString().left(80);
    loadCwMacros();
    loadSstvSettings();

    // --logbook wins over Logbook= in the settings file.  A relative path in
    // a named profile resolves next to that profile, so contest.conf can
    // carry its own contest.adi.
    QString path = logbookOverride.isEmpty() ? settings->value("Logbook").toString()
                                             : logbookOverride;
    if (path.isEmpty())
        path = QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
                   .filePath(QStringLiteral("logbook.adi"));
    else if (QFileInfo(path).isRelative() && !packetSettingsFile_.isEmpty())
        path = QFileInfo(packetSettingsFile_).dir().filePath(path);
    path = QDir::cleanPath(path);

    if (logbook_.open(path))
        qInfo().noquote() << "Logbook:" << path << QString("(%1 QSOs)").arg(logbook_.count());
    else
        qWarning().noquote() << "Logbook: cannot open or create" << path << "- QSOs will not be saved";

    // A container without a volume keeps the file only as long as the
    // container lives, and since browsers now hand their log to the server
    // that would be silent data loss for anyone upgrading a `docker run`
    // without a -v.  Detection lives in Logbook::isPersistentLocation (see
    // the block comment there for how and its limits); here we log it and
    // pass `persistent` to every browser, which keeps its own copy of what
    // it logs while this is false (SPA: logbookPersistent).
    logbookPersistent_ = Logbook::isPersistentLocation(QFileInfo(path).absolutePath());
    if (!logbookPersistent_)
        qWarning().noquote() << "Logbook: NOT PERSISTENT -" << path
                             << "is inside the container's own filesystem and will be lost when the"
                             << "container is recreated. Mount a volume at /data (see DOCKER.md).";

    // Remote logging is a server-side setting only ([RemoteLog] in the
    // settings file, --remote-log on the command line): where the station's
    // QSO stream goes is deployment configuration, and the browser has no
    // login, so it only gets to see the state (rigInfo.remoteLog*).
    // --remote-log implies enable, --no-remote-log wins (same rules as
    // rigctld).  The WSJTX/* keys are read as a fallback for the dev builds
    // that briefly used them.
    const auto setting = [&settings](const char *key, const QVariant &def) {
        const QVariant v = settings->value(QString("RemoteLog/") + key);
        return v.isValid() ? v : settings->value(QString("WSJTX/") + key, def);
    };
    wsjtxDecodes_ = remoteLogDecodes || setting("Decodes", false).toBool();
    wsjtxTarget_ = remoteLogOverride.isEmpty() ? setting("Target", QString()).toString()
                                               : remoteLogOverride;
    const bool enabled = !remoteLogOverride.isEmpty() || setting("Enabled", false).toBool();
    if (noRemoteLog || !enabled || wsjtxTarget_.isEmpty())
        qInfo() << "Remote log: disabled";
    else if (configureWsjtxTarget(wsjtxTarget_))
        qInfo().noquote() << "Remote log: sending QSOs to" << wsjtxAddress_.toString() + ':' + QString::number(wsjtxPort_)
                          << "as" << wsjtxId_ << (wsjtxDecodes_ ? "(WSJT-X UDP protocol, with decodes)" : "(WSJT-X UDP protocol)");
    else
        qWarning() << "Remote log: cannot resolve target" << wsjtxTarget_;
}

// --- Logbook mutations: file, then WebSocket delta, then WSJT-X ---
// Every browser applies the delta to whatever page it has loaded; nobody
// ever receives the whole log.

QJsonObject webServer::logbookSummary() const
{
    return QJsonObject{{"type", "logbook"}, {"count", logbook_.count()},
                       {"unexported", logbook_.unexportedCount()}, {"persistent", logbookPersistent_}};
}

bool webServer::logbookAdd(QsoRecord &r)
{
    if (r.isValid() && r.stationCall.isEmpty()) r.stationCall = reporterCallsign;
    if (!r.isValid() || !logbook_.add(r)) return false;
    sendJsonToAll(QJsonObject{{"type", "qsoAdded"}, {"qso", r.toJson()}, {"count", logbook_.count()},
                              {"unexported", logbook_.unexportedCount()}});
    wsjtxSendQso(r);
    return true;
}

bool webServer::logbookUpdate(const QString &id, const QsoRecord &r)
{
    if (!logbook_.update(id, r)) return false;
    sendJsonToAll(QJsonObject{{"type", "qsoUpdated"}, {"qso", logbook_.find(id)->toJson()}});
    return true;
}

bool webServer::logbookRemove(const QString &id)
{
    if (!logbook_.remove(id)) return false;
    sendJsonToAll(QJsonObject{{"type", "qsoDeleted"}, {"id", id}, {"count", logbook_.count()},
                              {"unexported", logbook_.unexportedCount()}});
    return true;
}

// Whole-log change (clear, merge, import): browsers reload their first page.
void webServer::logbookReset()
{
    sendJsonToAll(logbookSummary());
}

bool webServer::logbookClear(const char *who)
{
    QString backup;
    if (!logbook_.clear(&backup)) {
        qWarning() << "Logbook: clear failed (" << who << ")";
        return false;
    }
    if (backup.isEmpty()) qInfo().noquote() << "Logbook: cleared (" << who << "), it was already empty";
    else qInfo().noquote() << "Logbook: cleared (" << who << "), previous file kept as" << backup;
    logbookReset();
    return true;
}

// --- WSJT-X UDP emitter ---

bool webServer::configureWsjtxTarget(const QString &target)
{
    QString host = target.trimmed();
    quint16 port = 2237;
    const int colon = host.lastIndexOf(':');
    // host:port — but leave a bare IPv6 literal alone
    if (colon > 0 && !host.mid(colon + 1).contains(':')) {
        bool ok = false;
        const int p = host.mid(colon + 1).toInt(&ok);
        if (ok && p > 0 && p < 65536) {
            port = quint16(p);
            host = host.left(colon);
        }
    }
    QHostAddress address;
    if (!address.setAddress(host)) {
        const auto found = QHostInfo::fromName(host).addresses();
        if (found.isEmpty()) return false;
        address = found.first();
    }
    wsjtxAddress_ = address;
    wsjtxPort_ = port;
    wsjtxEnabled_ = true;
    if (!wsjtxSocket_) wsjtxSocket_ = new QUdpSocket(this);
    if (!wsjtxHeartbeatTimer_) {
        wsjtxHeartbeatTimer_ = new QTimer(this);
        connect(wsjtxHeartbeatTimer_, &QTimer::timeout, this, &webServer::wsjtxSendHeartbeat);
    }
    // Listeners (JTAlert, GridTracker) drop a client whose heartbeats stop.
    wsjtxHeartbeatTimer_->start(15000);
    wsjtxSendHeartbeat();
    return true;
}

void webServer::wsjtxSendDatagram(const QByteArray &packet)
{
    if (!wsjtxEnabled_ || !wsjtxSocket_) return;
    wsjtxSocket_->writeDatagram(packet, wsjtxAddress_, wsjtxPort_);
}

void webServer::wsjtxSendHeartbeat()
{
    wsjtxSendDatagram(WsjtxMessage::heartbeat(wsjtxId_, WsjtxMessage::Schema,
                                              QString(FLEXWEB_VERSION), QString()));
    wsjtxSendStatus();
}

void webServer::wsjtxSendStatus()
{
    WsjtxMessage::StatusFields status;
    if (queue && rigCaps) {
        const vfoCommandType v = queue->getVfoCommand(vfoA, 0, false);
        const cacheItem fc = operatingFreqCache(v);
        if (fc.value.isValid()) status.dialFrequency = fc.value.value<freqt>().Hz;
        const cacheItem mc = operatingModeCache(v);
        if (mc.value.isValid()) status.mode = modeToString(mc.value.value<modeInfo>());
    }
    if (digiActive && (digiMode == QLatin1String("FT8") || digiMode == QLatin1String("FT4")))
        status.mode = digiMode;
    status.txMode = status.mode;
    status.deCall = reporterCallsign;
    status.deGrid = reporterGrid;
    wsjtxSendDatagram(WsjtxMessage::status(wsjtxId_, status));
}

void webServer::wsjtxSendClose()
{
    if (wsjtxEnabled_) wsjtxSendDatagram(WsjtxMessage::close(wsjtxId_));
}

void webServer::wsjtxSendQso(const QsoRecord &q)
{
    if (!wsjtxEnabled_) return;
    wsjtxSendStatus();
    QDateTime when(QDate::fromString(q.date, "yyyyMMdd"), QTime::fromString(q.time, "hhmmss"), Qt::UTC);
    if (!when.isValid()) when = QDateTime::currentDateTimeUtc();

    WsjtxMessage::QsoFields f;
    f.dateOff = when;
    f.dateOn = when;
    f.dxCall = q.call;
    f.dxGrid = q.theirGrid;
    f.txFrequency = quint64(q.freq);
    f.mode = q.mode;
    f.reportSent = q.rstSent;
    f.reportReceived = q.rstRcvd;
    f.comments = q.comment;
    f.name = q.name;
    f.myCall = q.stationCall.isEmpty() ? reporterCallsign : q.stationCall;
    f.myGrid = q.grid.isEmpty() ? reporterGrid : q.grid;
    // Both messages, exactly as WSJT-X does: loggers pick whichever they parse.
    wsjtxSendDatagram(WsjtxMessage::qsoLogged(wsjtxId_, f));
    wsjtxSendDatagram(WsjtxMessage::loggedAdif(wsjtxId_, (Logbook::adifHeader() + q.toAdif()).trimmed()));
}

void webServer::wsjtxSendDecode(const QJsonObject &cmd)
{
    // Two browsers decoding the same audio report the same decode; forward
    // each distinct (slot time, offset, text) once within 30 s.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const QString key = cmd["time"].toString() + '|' + QString::number(cmd["df"].toInt())
                      + '|' + cmd["message"].toString();
    for (auto it = wsjtxDecodesSent_.begin(); it != wsjtxDecodesSent_.end();) {
        if (now - it.value() > 30000) it = wsjtxDecodesSent_.erase(it);
        else ++it;
    }
    if (wsjtxDecodesSent_.contains(key)) return;
    wsjtxDecodesSent_.insert(key, now);

    WsjtxMessage::DecodeFields d;
    d.time = QTime::fromString(cmd["time"].toString(), "hh:mm:ss");
    d.snr = cmd["snr"].toInt();
    d.deltaTime = cmd["dt"].toDouble();
    d.deltaFrequency = quint32(qMax(0, cmd["df"].toInt()));
    d.mode = cmd["mode"].toString();
    d.message = cmd["message"].toString();
    wsjtxSendDatagram(WsjtxMessage::decode(wsjtxId_, d));
}

void webServer::setAmpOwnedByRig(bool owned)
{
    ampOwnedByRig_ = owned;
    if (!owned) { ampTxRig_ = false; ampTxAir_ = false; }
    updateAmpTx();
    updateAmpAwake();   // punch list 89c: keep-awake follows the selected radio
}

void webServer::setTunerOwnedByRig(bool owned)
{
    if (tunerOwnedByRig_ == owned) return;
    tunerOwnedByRig_ = owned;
    updateTunerLeave();   // bypass on leave / restore on return follow the tuner's radio
}

void webServer::stopMfj()
{
    if (!mfj_) return;
    Mfj998Connection *m = mfj_;
    QThread *t = mfjThread_;
    mfj_ = nullptr;
    mfjThread_ = nullptr;
    disconnect(m, nullptr, this, nullptr);
    // Closed on its own thread (its port and timers live there), deleted
    // when that thread finishes.
    QMetaObject::invokeMethod(m, [m]() { m->close(); }, Qt::BlockingQueuedConnection);
    QObject::connect(t, &QThread::finished, m, &QObject::deleteLater);
    t->quit();
    t->wait(3000);
    delete t;
}

void webServer::publishTuner(QJsonObject o)
{
    const QString net = o.value(QStringLiteral("networkRead")).toString();
    if (tunerLeftBypass_ == 1 && net == QLatin1String("bypass")) tunerLeftSet(2);
    else if (tunerLeftBypass_ == 2 && net == QLatin1String("in")) tunerLeftSet(0);
    // Somebody is on already (a server restart with the page open).
    if (tunerLeftBypass_ == 2 && net == QLatin1String("bypass") && !tunerReturnPending_ && !tunerReturnSent_ && operatorOnRadio())
        QMetaObject::invokeMethod(this, [this]() { updateTunerLeave(); }, Qt::QueuedConnection);
    if (tunerViaRadio_) {
        QJsonArray cables;
        for (auto it = usbCables_.cbegin(); it != usbCables_.cend(); ++it) {
            const QString t = it->value("type").toString();
            // Only a CAT or passthrough cable can be the tuner's: the others
            // (bit, BCD, LDPA) drive other equipment.
            if (t != QLatin1String("cat") && t != QLatin1String("passthrough")) continue;
            QJsonObject c;
            c["serial"] = it.key(); c["name"] = it->value("name"); c["type"] = t;
            c["speed"] = it->value("speed"); c["plugged"] = it->value("plugged_in").toString() != QLatin1String("0");
            cables.append(c);
        }
        o["viaRadio"] = true;
        o["radioCables"] = cables;
        o["radioCable"] = tunerCable_;
        o["radioCableState"] = tunerCableState_;
    }
    o["bypassOnLeave"] = tunerBypassOnLeave_;
    o["quietOnAir"] = tunerQuietOnAir_;
    o["leftBypassed"] = tunerLeftBypass_ == 2;
    tunerJson_ = o;
    sendJsonToAll(o);
}

// A signed-in operator with the radio page open: not a guest or listener, the
// amp / tuner page, or a start screen nobody has clicked.
bool webServer::operatorOnRadio() const
{
    if (tunerReleased_) return false;
    // The tuner is one radio's: somebody on another radio of the station is
    // not on it (an operator on the IC-7610 had the Flex's tuner restored,
    // and bypassed again when they left, 1.0.335).
    if (!tunerOwnedByRig_) return false;
    for (QWebSocket *c : wsClients)
        if (!wsUser.value(c).isEmpty() && !isGuest(c) && !isAmpOnly(c) && !standby_.contains(c)) return true;
    return false;
}

// 2 (the tuner reads the bypass we sent at the disconnect) is kept on disk:
// after a server restart the operator who comes back still gets the RESTORE.
void webServer::tunerLeftSet(int v)
{
    if (v == tunerLeftBypass_) return;
    tunerLeftBypass_ = v;
    if (v != 2) tunerReturnSent_ = false;
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("tuner"));
    if (v == 2) st.setValue(QStringLiteral("LeftBypassed"), true);
    else st.remove(QStringLiteral("LeftBypassed"));
}

// An operator is back and the tuner still sits in the bypass sent when the
// last one left: the tuner's own toggle, once. Nothing sent (RF, a read in
// progress, the tuner not read yet) is looked at again; a toggle that went
// out is never repeated - the RESTORE key and TUNE are there.
void webServer::tunerReturnRestore()
{
    tunerReturnPending_ = false;
    if (!mfj_ || tunerLeftBypass_ != 2 || tunerReturnSent_ || !operatorOnRadio()) return;
    QString reason = QStringLiteral("offline");
    if (mfjCall(mfj_, [&]() { return mfj_->requestRestore(&reason); })) {
        tunerReturnSent_ = true;
        qCInfo(logWebServer) << "MFJ-998: an operator is back - RESTORE sent (the tuner was bypassed at the disconnect)";
        return;
    }
    static const QStringList passing { QStringLiteral("busy"), QStringLiteral("locked"), QStringLiteral("lcunknown"),
                                       QStringLiteral("powerunknown"), QStringLiteral("rf"), QStringLiteral("tuning"),
                                       QStringLiteral("offline") };
    if (passing.contains(reason) && ++tunerReturnTries_ < 20) {
        tunerReturnPending_ = true;
        QTimer::singleShot(3000, this, &webServer::tunerReturnRestore);
        return;
    }
    qCInfo(logWebServer).noquote() << "MFJ-998: not restored on return -" << reason;
}

void webServer::updateTunerLeave()
{
    if (operatorOnRadio()) {
        tunerHadOperator_ = true;
        if (tunerLeftBypass_ == 1) tunerLeftSet(0);   // not carried out: a BYPASS pressed later is not ours
        if (tunerLeaveTimer_) tunerLeaveTimer_->stop();
        if (tunerLeftBypass_ == 2 && !tunerReturnPending_ && !tunerReturnSent_) {
            tunerReturnPending_ = true;
            tunerReturnTries_ = 0;
            QTimer::singleShot(1500, this, &webServer::tunerReturnRestore);
        }
        return;
    }
    if (!tunerHadOperator_) return;      // only after someone was on
    tunerHadOperator_ = false;
    const QSettings st(QStringLiteral("wfweb"), QStringLiteral("tuner"));
    if (!mfj_ || !tunerBypassOnLeave_) return;
    if (!tunerLeaveTimer_) {
        tunerLeaveTimer_ = new QTimer(this);
        tunerLeaveTimer_->setSingleShot(true);
        connect(tunerLeaveTimer_, &QTimer::timeout, this, &webServer::tunerLeaveBypass);
    }
    tunerLeftAt_ = QDateTime::currentMSecsSinceEpoch();
    tunerLeaveTries_ = 0;
    const int secs = qBound(1, st.value(QStringLiteral("BypassLeaveSecs"), 30).toInt(), 3600);
    if (tunerOwnedByRig_) qCInfo(logWebServer) << "MFJ-998: the last operator left - bypass in" << secs << "s unless one comes back";
    else qCInfo(logWebServer) << "MFJ-998: another radio was selected - bypass in" << secs << "s unless the tuner's radio is used again";
    tunerLeaveTimer_->start(secs * 1000);
}

void webServer::tunerLeaveBypass()
{
    if (!mfj_ || !tunerBypassOnLeave_ || operatorOnRadio()) return;
    auto leave = [](const char *why) { qCInfo(logWebServer).noquote() << "MFJ-998: not bypassed after the disconnect -" << why; };
    // Somebody or something still transmits through the tuner.
    if (aprsProc && aprsProc->beaconEnabled()) return leave("the APRS beacon is on");
    if (remoteTxNow()) return leave("the radio is transmitting");
    qint64 sincePower = -1;
    mfjCall(mfj_, [&]() { sincePower = mfj_->msSincePower(); return true; });
    if (sincePower >= 0 && sincePower < QDateTime::currentMSecsSinceEpoch() - tunerLeftAt_ - 1000)
        return leave("another program transmitted since");
    QString reason = QStringLiteral("offline");
    if (mfjCall(mfj_, [&]() { return mfj_->requestControl(Mfj998::Control::Bypass, 0, &reason); })) {
        tunerLeftSet(1);
        qCInfo(logWebServer) << "MFJ-998: nobody on the radio - bypass sent (BYPASS WHEN I DISCONNECT)";
        return;
    }
    // Nothing was sent. A reason that passes by itself is looked at again; a
    // bypass that was sent is never repeated.
    static const QStringList passing { QStringLiteral("busy"), QStringLiteral("locked"),
                                       QStringLiteral("lcunknown"), QStringLiteral("powerunknown") };
    if (passing.contains(reason) && ++tunerLeaveTries_ < 6) { tunerLeaveTimer_->start(tunerReleased_ && tunerViaRadio_ ? 2000 : 10000); return; }
    leave(reason == QLatin1String("bypassed") ? "it already is" : qPrintable(reason));
}

void webServer::configureMfj998(const QString &port, bool allowTune, bool reads, bool control)
{
    stopMfj();
    tunerJson_ = QJsonObject();
    if (port.trimmed().isEmpty()) return;
    tunerBypassOnLeave_ = QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).value(QStringLiteral("BypassOnLeave"), false).toBool();
    tunerLeftBypass_ = QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).value(QStringLiteral("LeftBypassed"), false).toBool() ? 2 : 0;
    tunerReturnSent_ = tunerReturnPending_ = false;
    tunerViaRadio_ = Mfj998Connection::isRadioPort(port);
    tunerRadioUp_ = false; tunerCableGo_ = false; tunerCableWant_.clear();
    tunerCable_ = tunerViaRadio_ ? QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).value(QStringLiteral("RadioCable")).toString() : QString();
    mfj_ = new Mfj998Connection();
    mfj_->setTuneAllowed(allowTune);
    mfj_->setReadsEnabled(reads);
    mfj_->setControlAllowed(control);
    tunerQuietOnAir_ = QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).value(QStringLiteral("QuietOnAir"), true).toBool();
    mfj_->setQuietOnAir(tunerQuietOnAir_);
    // DIAG is remembered across restarts (QSettings "wfweb","tuner" Diag).
    mfj_->setDiagnostic(QSettings(QStringLiteral("wfweb"), QStringLiteral("tuner")).value(QStringLiteral("Diag"), false).toBool());
    connect(mfj_, &Mfj998Connection::statusChanged, this, [this](const QJsonObject &o) {
        publishTuner(o);
    });                                  // queued: emitted on mfjThread_
    qCInfo(logWebServer).noquote() << "MFJ-998 tuner on" << port.trimmed()
                                   << (allowTune ? "- TUNE button enabled" : "- TUNE off")
                                   << (reads ? "- reads C / L / antenna" : "- no reads")
                                   << (control ? "- L / C / antenna / relay / memory controls ON (testing)" : "")
                                   << (tunerQuietOnAir_ ? "- no reads while transmitting" : "- reads while transmitting ON");
    mfjThread_ = new QThread();
    mfjThread_->setObjectName(QStringLiteral("Mfj998"));
    mfj_->moveToThread(mfjThread_);
    mfjThread_->start(QThread::HighPriority);
    QMetaObject::invokeMethod(mfj_, [m = mfj_, port, keyed = tunerTx_]() { m->setRadioKeyed(keyed); m->open(port); }, Qt::QueuedConnection);
    wireTunerToRadio();
    tunerCableStep();
}

// The radio's commander, for the tuner's bytes: connected straight from the
// tuner's thread to the radio's, not through this one (a command's frame is
// timed to its wake byte).
void webServer::setFlexUsbPeer(QObject *flex)
{
    flexUsbPeer_ = flex;
    wireTunerToRadio();
}

void webServer::wireTunerToRadio()
{
    if (!mfj_ || !flexUsbPeer_ || !tunerViaRadio_) return;
    connect(mfj_, SIGNAL(radioWrite(QString,QByteArray)), flexUsbPeer_, SLOT(usbCableWrite(QString,QByteArray)),
            Qt::ConnectionType(Qt::QueuedConnection | Qt::UniqueConnection));
    connect(flexUsbPeer_, SIGNAL(usbCableData(QString,QByteArray)), mfj_, SLOT(radioData(QString,QByteArray)),
            Qt::ConnectionType(Qt::QueuedConnection | Qt::UniqueConnection));
}

void webServer::onFlexUsbCable(QString serial, QJsonObject fields, bool removed)
{
    if (removed) usbCables_.remove(serial);
    else {
        QJsonObject &c = usbCables_[serial];
        for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) c[it.key()] = it.value();
    }
    tunerCableStep();
}

// Where the tuner's cable stands, and its next setting if the operator
// asked for it. The link is up only on a cable that reads passthrough 4800
// 8N1 with no flow control: a saved cable that reads anything else waits
// for CONNECT (it may be the amplifier's CAT cable now).
void webServer::tunerCableStep()
{
    if (!tunerViaRadio_ || !mfj_) return;
    static const char *const want[][2] = { { "type", "passthrough" }, { "speed", "4800" }, { "data_bits", "8" },
                                           { "stop_bits", "1" }, { "parity", "none" }, { "flow_control", "none" } };
    const QJsonObject c = usbCables_.value(tunerCable_);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QString state, differs, to;
    if (!flexUsbLinkUp_) state = QStringLiteral("noradio");
    else if (tunerCable_.isEmpty()) state = QStringLiteral("pick");
    else if (c.isEmpty() || c.value("plugged_in").toString() == QLatin1String("0")) state = QStringLiteral("unplugged");
    else {
        for (const auto &w : want)
            if (c.value(QLatin1String(w[0])).toString().toLower() != QLatin1String(w[1])) { differs = QLatin1String(w[0]); to = QLatin1String(w[1]); break; }
        const QString type = c.value("type").toString();
        if (differs.isEmpty()) { state = QStringLiteral("ready"); tunerCableGo_ = false; tunerCableWant_.clear(); }
        else if (!tunerCableGo_) state = tunerCableState_ == QLatin1String("failed") ? tunerCableState_ : QStringLiteral("connect");
        else if (type != QLatin1String("cat") && type != QLatin1String("passthrough")) { state = QStringLiteral("failed"); tunerCableGo_ = false; }
        else if (tunerCableWant_ == differs && now - tunerCableAskedMs_ < 5000) state = QStringLiteral("setting");   // its status is on the way
        else if (tunerCableWant_ == differs) {
            // Asked once, and 5 s later the radio still reports the old value.
            qCWarning(logWebServer).noquote() << "MFJ-998: the radio did not take the USB cable's" << differs << "setting";
            state = QStringLiteral("failed"); tunerCableGo_ = false; tunerCableWant_.clear();
        } else {
            state = QStringLiteral("setting");
            tunerCableWant_ = differs; tunerCableAskedMs_ = now;
            // The radio reports a type change by itself, a speed or framing
            // change only when asked.
            QMetaObject::invokeMethod(flexUsbPeer_, "usbCableSet", Qt::QueuedConnection,
                                      Q_ARG(QString, tunerCable_), Q_ARG(QString, differs), Q_ARG(QString, to));
            QMetaObject::invokeMethod(flexUsbPeer_, "usbCableRefresh", Qt::QueuedConnection);
            if (!tunerCableTimer_) {
                tunerCableTimer_ = new QTimer(this);
                tunerCableTimer_->setSingleShot(true);
                connect(tunerCableTimer_, &QTimer::timeout, this, &webServer::tunerCableStep);
            }
            tunerCableTimer_->start(5100);
        }
    }
    const bool up = state == QLatin1String("ready");
    const bool changed = state != tunerCableState_ || up != tunerRadioUp_;
    if (state != tunerCableState_)
        qCInfo(logWebServer).noquote() << "MFJ-998: the cable in the radio's USB port -"
            << (up ? "ready (passthrough 4800 8N1)" : state == QLatin1String("setting") ? "being set up"
                : state == QLatin1String("connect") ? "not set up for the tuner; waiting for CONNECT on the tuner panel"
                : state == QLatin1String("pick") ? "none chosen yet" : state == QLatin1String("unplugged") ? "not reported by the radio"
                : state == QLatin1String("noradio") ? "the radio is not connected" : "could not be set up");
    tunerCableState_ = state;
    if (up != tunerRadioUp_) {
        tunerRadioUp_ = up;
        QMetaObject::invokeMethod(mfj_, "setRadioLink", Qt::QueuedConnection, Q_ARG(QString, tunerCable_), Q_ARG(bool, up));
    }
    if (changed || !usbCables_.isEmpty()) {
        if (!tunerJson_.isEmpty()) publishTuner(tunerJson_);
    }
}

void webServer::configureRfkit(const QString &target)
{
    using namespace AetherSDR;
    // Punch list 89b: a radio switch that keeps the same amp keeps its
    // connection - the RF2K-S must never have a request dropped mid-way.
    if (rfkit_ && target.trimmed() == rfkitTarget_) return;
    rfkitTarget_ = target.trimmed();
    ampSilentSinceMs_ = 0;
    if (rfkit_) {
        rfkit_->disconnect();
        rfkit_->deleteLater();
        rfkit_ = nullptr;
    }
    ampJson_ = QJsonObject();
    if (rfkitTarget_.isEmpty())
        return;

    // host or host:port (the amplifier's REST API defaults to 8080).
    QString host = rfkitTarget_;
    quint16 port = Rfkit::kDefaultPort;
    const int colon = host.lastIndexOf(':');
    if (colon > 0 && !host.contains("::")) {
        bool ok = false;
        const int p = host.mid(colon + 1).toInt(&ok);
        if (ok && p > 0 && p < 65536) { port = quint16(p); host = host.left(colon); }
    }

    rfkitHost_ = host;
    rfkitPort_ = port;
    ampFailLogged_.clear();
    rfkit_ = new RfkitConnection(this);
    rfkit_->setAutoReconnect(true);
    rfkit_->setPollIntervals(ampRxPollMs_, ampTxPollMs_);
    connect(rfkit_, &RfkitConnection::connected, this, [this]() {
        qCInfo(logWebServer) << "RF-KIT amplifier connected:" << rfkit_->description();
        ampFailLogged_.clear();
        updateAmpTx();
        // Punch list 46: let a just-restarted amp answer a few ordinary
        // polls before the slow wake request takes its one-at-a-time server.
        QTimer::singleShot(3000, this, [this]() {
            if (rfkit_ && rfkit_->isConnected()) updateAmpAwake(true);
        });
    });
    connect(rfkit_, &RfkitConnection::wakeAnswered, this, [this](bool ok) {
        if (!ampWaking_) return;
        ampWaking_ = false;
        if (!ok) qCInfo(logWebServer) << "RF-KIT amplifier: wake request got no answer";
        publishAmp();
    });
    connect(rfkit_, &RfkitConnection::answering, this, [this](bool ok, int silentMs) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (!ok) {
            ampSilentSinceMs_ = now - silentMs;
            qCInfo(logWebServer) << "RF-KIT amplifier: no answer for" << silentMs / 1000.0 << "s - shown on the page";
        } else {
            if (!ampSilentSinceMs_) return;
            qCInfo(logWebServer) << "RF-KIT amplifier: silence ended after" << (now - ampSilentSinceMs_) << "ms";
            ampSilentSinceMs_ = 0;
        }
        publishAmp();
    });
    connect(rfkit_, &RfkitConnection::disconnected, this, [this]() {
        ampSilentSinceMs_ = 0;
        ampWaking_ = false;            // the wake went with the link; it is asked again on connect
        ampJson_ = QJsonObject();
        publishAmp();
    });
    connect(rfkit_, &RfkitConnection::connectionFailed, this, [this](const QString &why) {
        // Punch list 49: say why, once per change of reason, not every retry.
        const QString key = QString::fromLatin1(RfkitConnection::failureKey(rfkit_->lastFailure()));
        if (key != ampFailLogged_) {
            ampFailLogged_ = key;
            const QString what = key == "refused" ? "the amp's program is not running (connection refused)"
                               : key == "noanswer" ? "the amp is not answering - busy, another program may be using it, or it is off"
                               : key == "noroute" ? "the network cannot reach it"
                               : key == "notrfkit" ? "something else answers at that address"
                                                   : why;
            qCInfo(logWebServer).noquote() << "RF-KIT amplifier not reachable at" << rfkitTarget_ << "-" << what
                                           << "(" + why + ")";
        }
        ampJson_ = QJsonObject();
        ampJson_["type"] = "amp";
        ampJson_["connected"] = false;
        ampJson_["target"] = rfkitTarget_;
        ampJson_["error"] = why;
        ampJson_["offlineReason"] = key;
        ampFault_ = false;
        ampWaking_ = false;
        ampSilentSinceMs_ = 0;
        sendJsonToAll(ampJson_);
    });
    connect(rfkit_, &RfkitConnection::commandRefused, this, [this](const QString &what, const QString &reason) {
        // Punch list 50: the amp turned a command down - tell whoever sent it.
        QJsonObject o;
        o["type"] = "ampRefused";
        o["reason"] = "amp";
        o["what"] = what;
        o["text"] = reason;
        qCInfo(logWebServer).noquote() << "RF-KIT amplifier refused" << what + ":" << reason;
        if (ampCmdClient_ && wsClients.contains(ampCmdClient_.data())) sendJsonTo(ampCmdClient_.data(), o);
        else for (QWebSocket *c : wsClients)
            if (!isGuest(c) && (ampOwnedByRig_ || isAmpOnly(c))) sendJsonTo(c, o);   // punch list 93
    });
    connect(rfkit_, &RfkitConnection::statusUpdated, this, [this](const Rfkit::Status &st) {
        QJsonObject o;
        o["type"] = "amp";
        o["connected"] = true;
        o["target"] = rfkitTarget_;
        // PUT /tuner exists only on a modified restServer.py; learned per
        // connection by the probe (RfkitConnection::maybeProbeTuneApi).
        o["tuneApi"] = st.tuneApi == Rfkit::TuneApi::Supported ? "supported"
                     : st.tuneApi == Rfkit::TuneApi::Unsupported ? "unsupported" : "unknown";
        if (st.info) {
            o["device"] = st.info->customName.isEmpty() ? st.info->device : st.info->customName;
            o["model"] = st.info->device;
        }
        if (st.operate)
            o["operate"] = (*st.operate == Rfkit::OperateMode::Operate);
        if (st.power) {
            const Rfkit::Power &p = *st.power;
            o["fwd"] = p.forward.value;
            o["ref"] = p.reflected.value;
            o["swr"] = double(p.swr.value);
            o["temp"] = double(Rfkit::temperatureCelsius(p.temperature));
            o["volts"] = double(p.voltage.value);
            o["amps"] = double(p.current.value);
            // TUNE drive hint (RF2K-S manual 7.2: 4-39 W, 10 W or more
            // recommended): "outside" / "low" / "good" / "unknown".
            const Rfkit::TuneDrive d = Rfkit::tuneDrive(p);
            o["tuneDrive"] = d == Rfkit::TuneDrive::Good ? "good" : d == Rfkit::TuneDrive::Low ? "low"
                           : d == Rfkit::TuneDrive::Outside ? "outside" : "unknown";
        }
        if (st.data) {
            o["band"] = Rfkit::formatBand(st.data->band);
            o["freq"] = Rfkit::formatFrequency(st.data->frequency);
            o["status"] = st.data->status;
        }
        if (st.tuner) {
            // The ATU badge (AetherSDR's TunerPill, KPA1500 wording): ATU IN /
            // ATU MAN in use (green), ATU NO TUNE (red: the amp blocks TX),
            // ATU MAN BYP / BYP / OFF neutral (the operator's own setting).
            const Rfkit::TunerPill pill = Rfkit::tunerPill(*st.tuner);
            o["tunerPill"] = Rfkit::tunerPillLabel(pill);
            o["tunerInUse"] = Rfkit::tunerPillInUse(pill);
            o["tunerAlert"] = Rfkit::tunerPillIsAlert(pill);
            o["tunerKnown"] = pill != Rfkit::TunerPill::Unknown;
            o["tuneAllowed"] = Rfkit::tuneAllowed(*st.tuner);
            o["tuner"] = Rfkit::tunerModeLabel(st.tuner->mode);
            o["tunerSetup"] = Rfkit::tunerSetupLabel(st.tuner->setup);
            // The stored network for this frequency, in the amp's own units.
            auto iv = [](const std::optional<Rfkit::IntValue> &v) {
                return v ? QString("%1 %2").arg(v->value).arg(v->unit).trimmed() : QString();
            };
            if (st.tuner->l) o["tunerL"] = iv(st.tuner->l);
            if (st.tuner->c) o["tunerC"] = iv(st.tuner->c);
            if (st.tuner->tunedFrequency) o["tunerFreq"] = iv(st.tuner->tunedFrequency);
            if (st.tuner->segmentSize) o["tunerSegment"] = iv(st.tuner->segmentSize);
        }
        if (st.interfaceState)
            o["iface"] = Rfkit::interfaceLabel(st.interfaceState->active);
        // The amp's fault: any non-empty /data status (the manual's eight
        // messages: High SWR, Overheating, ...; idle is "") or the
        // interface's error. RESET is red, and acts, only while there is one.
        QString fault = st.data ? st.data->status.trimmed() : QString();
        if (fault.isEmpty() && st.interfaceState) fault = st.interfaceState->error.trimmed();
        o["ampError"] = fault;
        ampFault_ = !fault.isEmpty();
        if (st.antennas) {
            QJsonArray ants;
            for (const Rfkit::AntennaWithState &a : *st.antennas) {
                QJsonObject j;
                const bool ext = a.antenna.type == Rfkit::AntennaType::External;
                j["external"] = ext;
                j["num"] = a.antenna.number;
                j["label"] = ext && a.externalPort ? QString("EXT %1").arg(a.externalPort)
                                                   : Rfkit::antennaLabel(a.antenna);
                j["state"] = a.state == Rfkit::AntennaState::Active ? "active"
                           : a.state == Rfkit::AntennaState::Disabled ? "disabled" : "available";
                ants.append(j);
            }
            o["antennas"] = ants;
        }
        ampJson_ = o;
        publishAmp();
    });
    // Punch list 48: nothing is sent to the amp until a browser is on.
    if (wsClients.isEmpty()) {
        ampIdle_ = true;
        qCInfo(logWebServer) << "RF-KIT amplifier:" << host << port << "- polled while a browser is connected";
        return;
    }
    ampIdle_ = false;
    qCInfo(logWebServer) << "RF-KIT amplifier: connecting to" << host << port;
    rfkit_->connectNetwork(host, port);
}

void webServer::setAmpIdleGrace(int secs)
{
    ampIdleGraceSecs_ = qBound(-1, secs, 3600);
}

// Punch list 48. The RF2K-S's one-at-a-time server is left alone while nobody
// looks: after the last browser leaves (and a grace, so a page reload does not
// reconnect) FlexWeb sends it nothing - no polls, no reconnect attempts. The
// first browser connects it again; after 3+ minutes alone the amp sleeps
// anyway, and that browser waits for the ~5 s wake either way.
void webServer::updateAmpPolling()
{
    if (!rfkit_) return;
    if (!ampIdleTimer_) {
        ampIdleTimer_ = new QTimer(this);
        ampIdleTimer_->setSingleShot(true);
        connect(ampIdleTimer_, &QTimer::timeout, this, [this]() {
            if (!rfkit_ || !wsClients.isEmpty() || ampIdle_) return;
            ampIdle_ = true;
            rfkit_->disconnect();
            ampJson_ = QJsonObject();
            ampFailLogged_.clear();
            qCInfo(logWebServer) << "RF-KIT amplifier: no browser, polling stopped (nothing is sent to the amp until one connects)";
        });
    }
    if (!wsClients.isEmpty()) {
        ampIdleTimer_->stop();
        if (ampIdle_) {
            ampIdle_ = false;
            qCInfo(logWebServer) << "RF-KIT amplifier: a browser connected, polling resumed -" << rfkitHost_ << rfkitPort_;
            rfkit_->connectNetwork(rfkitHost_, rfkitPort_);
        }
        return;
    }
    if (ampIdle_ || ampIdleTimer_->isActive()) return;
    const int grace = ampIdleGraceSecs_ >= 0 ? ampIdleGraceSecs_ : (onDemandIdleSec_ > 0 ? onDemandIdleSec_ : 30);
    ampIdleTimer_->start(qMax(0, grace) * 1000);
}

// Who may change the amplifier (OPERATE / STANDBY, tune, antenna, error
// reset): a signed-in named user, while no other browser holds the TX lock.
// With web login off (no users) the amp is read-only for everyone. A refusal
// is told to that browser (ampRefused) so the page can say why.
bool webServer::ampControlAllowed(QWebSocket *client)
{
    QString reason;
    if (!webAuth::hasUsers())
        reason = "nousers";
    else if (!client || wsUser.value(client).isEmpty())
        reason = "signin";
    else if (pttClient && !holdsTx(client) && wsClients.contains(pttClient))
        reason = "tx:" + wsUser.value(pttClient);
    if (reason.isEmpty())
        return true;
    qCInfo(logWebServer) << "RF-KIT command refused:" << reason;
    if (client) {
        QJsonObject o;
        o["type"] = "ampRefused";
        o["reason"] = reason;
        sendJsonTo(client, o);
    }
    return false;
}

void webServer::publishAmp()
{
    QJsonObject o = ampJson_;
    if (o.isEmpty()) {
        o["type"] = "amp";
        o["connected"] = false;
        o["target"] = rfkitTarget_;
    }
    if (o.value("connected").toBool()) {
        o["waking"] = ampWaking_;
        // Punch list 44: the page's peak follows the over (the radio keyed).
        o["keyed"] = ampTxRig_ || ampTxAir_;
        if (ampSilentSinceMs_)
            o["noAnswerMs"] = double(QDateTime::currentMSecsSinceEpoch() - ampSilentSinceMs_);
    }
    sendJsonToAll(o);
}

// Punch list 42: RF does not wake the RF2K-S (the user, 2026-12-05) and it is
// ready ~5 s after the wake request, whose answer ends ampWaking_. Keying in
// between would go out into a sleeping amp, so it is refused, and the one who
// keyed is told. Only the first wake of a session counts (keep-awake repeats
// find the amp awake), and only while this radio owns the amp.
bool webServer::ampWakeRefuses(QWebSocket *client, const char *what)
{
    if (!rfkit_ || !ampOwnedByRig_ || !ampWaking_ || !rfkit_->isConnected()) return false;
    qCInfo(logWebServer) << "RF-KIT amplifier: still waking -" << what << "refused";
    if (client && wsClients.contains(client)) {
        QJsonObject o;
        o["type"] = "ampRefused";
        o["reason"] = "waking";
        o["what"] = QString::fromLatin1(what);
        sendJsonTo(client, o);
    }
    return true;
}

void webServer::setAmpKeepAwake(int secs)
{
    ampKeepAwakeSecs_ = qBound(0, secs, 3600);
    if (ampKeepAwake_) ampKeepAwake_->setInterval(qMax(1, ampKeepAwakeSecs_) * 1000);
}

// Punch list 42. The RF2K-S's API cannot say whether it sleeps, and nothing
// it is polled with wakes it; the empty PUT /tuner does (RfkitConnection::
// wake). Wanted while a browser that may transmit is connected (a signed-in
// admin / operator, or anyone with login off): a guest or listener cannot
// key, so it neither wakes the amp nor keeps it awake. When the last such
// browser leaves, the repeats stop and the amp's own sleep timer runs.
void webServer::updateAmpAwake(bool ampJustConnected)
{
    // Punch list 89c: woken and kept awake for a signed-in user while the
    // radio it belongs to is selected, or from the amp page; with another
    // radio selected the amp is only read and its own sleep timer runs.
    bool want = false;
    if (rfkit_ && rfkit_->isConnected())
        for (QWebSocket *c : wsClients)
            if (!isGuest(c) && (ampOwnedByRig_ || isAmpOnly(c))) { want = true; break; }
    if (!ampKeepAwake_) {
        ampKeepAwake_ = new QTimer(this);
        ampKeepAwake_->setInterval(qMax(1, ampKeepAwakeSecs_) * 1000);
        connect(ampKeepAwake_, &QTimer::timeout, this, [this]() {
            if (rfkit_ && ampAwakeWanted_) rfkit_->wake();
        });
    }
    if (want && (!ampAwakeWanted_ || ampJustConnected)) {
        qCInfo(logWebServer) << "RF-KIT amplifier: waking it"
                             << (ampKeepAwakeSecs_ ? QString("(kept awake every %1 s while a user is on)").arg(ampKeepAwakeSecs_)
                                                   : QString("(no keep-awake)"));
        rfkit_->wake();
        ampWaking_ = true;
        publishAmp();
        if (ampKeepAwakeSecs_) ampKeepAwake_->start();
    } else if (!want && ampAwakeWanted_) {
        qCInfo(logWebServer) << (ampOwnedByRig_ ? "RF-KIT amplifier: no user on, keep-awake stopped (the amp's sleep timer runs)"
                                                : "RF-KIT amplifier: another radio is selected and no amp page is open, keep-awake stopped (the amp's sleep timer runs)");
        ampKeepAwake_->stop();
        if (ampWaking_) { ampWaking_ = false; publishAmp(); }
    }
    ampAwakeWanted_ = want;
}

// Punch list 43: the amp has no keyed flag, so its poll schedule follows the
// radio - the rig's TX status, and on a Flex its interlock (onAir), which also
// covers another client keying and a TUNE carrier.
void webServer::updateAmpTx()
{
    const bool keyed = ampTxRig_ || ampTxAir_;
    if (rfkit_) rfkit_->setTransmitting(keyed);
    if (keyed != ampKeyedPublished_) {
        ampKeyedPublished_ = keyed;
        if (rfkit_ && rfkit_->isConnected()) publishAmp();   // the page's over starts / ends now
    }
}

void webServer::updateTunerTx()
{
    const bool keyed = remoteTxNow() || flexOtherTx_;
    if (keyed == tunerTx_) return;
    tunerTx_ = keyed;
    if (mfj_) mfjPost(mfj_, [m = mfj_, keyed]() { m->setRadioKeyed(keyed); });
}

void webServer::setAmpPollIntervals(int rxMs, int txMs)
{
    ampRxPollMs_ = rxMs;
    ampTxPollMs_ = txMs;
    if (rfkit_) rfkit_->setPollIntervals(rxMs, txMs);
}

void webServer::setInstanceName(const QString &name)
{
    instanceName_ = name;
    // Same convention as WSJT-X's "--rig-name": listeners show the tag.
    wsjtxId_ = name.isEmpty() ? QStringLiteral("FlexWeb") : QStringLiteral("FlexWeb - ") + name;
}

static QSettings *packetSettingsFor(const QString &file)
{
    return file.isEmpty()
        ? new QSettings()
        : new QSettings(file, QSettings::IniFormat);
}

void webServer::packetLoadSettings()
{
    QSettings *s = packetSettingsFor(packetSettingsFile_);
    packetEnabled = s->value("Packet/Enabled", false).toBool();
    int m = s->value("Packet/Mode", 300).toInt();
    if (m == 300 || m == 1200 || m == 9600) packetMode = m;
    delete s;
    qInfo() << "Web: Packet prefs loaded — enabled=" << packetEnabled
            << "mode=" << packetMode;
}

void webServer::packetSaveSettings()
{
    QSettings *s = packetSettingsFor(packetSettingsFile_);
    s->setValue("Packet/Enabled", packetEnabled);
    s->setValue("Packet/Mode", packetMode);
    s->sync();
    delete s;
}

// ---- AX.25 connected-mode terminal session helpers ----

QString webServer::termMakeSid()
{
    return QStringLiteral("t%1").arg(termNextSidNum++);
}

QJsonObject webServer::termSessionToJson(const TerminalSession *s) const
{
    QJsonObject j;
    j["sid"] = s->sid;
    j["chan"] = s->chan;
    j["ownCall"] = s->ownCall;
    j["peerCall"] = s->peerCall;
    QJsonArray digisJ;
    for (const QString &d : s->digis) digisJ.append(d);
    j["digis"] = digisJ;
    const char *st = "disconnected";
    switch (s->state) {
    case TerminalSession::Disconnected:  st = "disconnected"; break;
    case TerminalSession::Connecting:    st = "connecting";   break;
    case TerminalSession::Connected:     st = "connected";    break;
    case TerminalSession::Disconnecting: st = "disconnecting";break;
    }
    j["state"] = QString::fromLatin1(st);
    j["incoming"] = s->incoming;
    j["createdMs"] = (qint64)s->createdMs;
    return j;
}

QJsonObject webServer::termScrollbackEntry(const QString &dir, const QByteArray &data)
{
    QJsonObject e;
    e["ts"] = QDateTime::currentMSecsSinceEpoch();
    e["dir"] = dir;          // "rx" | "tx" | "info"
    // Send as UTF-8 string for printable text; binary payloads still survive
    // round-tripping because Qt's QString::fromUtf8 preserves byte sequences
    // it can decode and uses replacement characters otherwise.  YAPP-C
    // (M6) will switch to base64.
    e["data"] = QString::fromUtf8(data);
    return e;
}

void webServer::termAppendScrollback(TerminalSession *s, const QJsonObject &entry)
{
    s->scrollback.append(entry);
    while (s->scrollback.size() > TERM_SCROLLBACK_MAX) s->scrollback.removeFirst();
    s->lastActivityMs = QDateTime::currentMSecsSinceEpoch();
}

void webServer::termBroadcastSession(const TerminalSession *s)
{
    QJsonObject notify = termSessionToJson(s);
    notify["type"] = "termSession";
    sendJsonToAll(notify);
}

void webServer::termBroadcastData(const QString &sid, const QJsonObject &entry)
{
    QJsonObject notify = entry;
    notify["type"] = "termData";
    notify["sid"] = sid;
    sendJsonToAll(notify);
}

webServer::TerminalSession *webServer::termFindByEndpoints(int chan,
                                                            const QString &own,
                                                            const QString &peer)
{
    for (TerminalSession *s : termSessions) {
        if (s->chan == chan && s->ownCall == own && s->peerCall == peer)
            return s;
    }
    return nullptr;
}

void webServer::termEnsureRegistered(int chan, const QString &ownCall)
{
    if (termRegisteredOwnCalls.contains(ownCall)) return;
    if (!axProc) return;
    termRegisteredOwnCalls.insert(ownCall);
    QMetaObject::invokeMethod(axProc, "registerCallsign", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT),
                              Q_ARG(int, chan),
                              Q_ARG(QString, ownCall));
}

void webServer::onAxLinkEstablished(int client, int chan,
                                    const QString &peerCall, const QString &ownCall,
                                    bool incoming)
{
    (void)client;
    TerminalSession *s = termFindByEndpoints(chan, ownCall, peerCall);
    if (!s) {
        // Inbound to a registered own_call: create a session record so the
        // browser can attach.  The user might not have a UI tab open yet —
        // termList will surface it on next refresh.
        s = new TerminalSession();
        s->sid = termMakeSid();
        s->chan = chan;
        s->ownCall = ownCall;
        s->peerCall = peerCall;
        s->incoming = true;
        s->createdMs = QDateTime::currentMSecsSinceEpoch();
        s->lastActivityMs = s->createdMs;
        termSessions.insert(s->sid, s);
    }
    s->state = TerminalSession::Connected;
    // Session first, data second: a brand-new (inbound) sid must reach the
    // browser as a termSession so the tab is created and promoted; the
    // termData then lands in that tab.  The browser only pulls termHistory
    // when the active tab changes, so without the termData broadcast these
    // info lines were invisible until a reload.
    QJsonObject e = termScrollbackEntry(QStringLiteral("info"),
        QString("*** CONNECTED to %1").arg(peerCall).toUtf8());
    termAppendScrollback(s, e);
    termBroadcastSession(s);
    termBroadcastData(s->sid, e);
    qInfo().noquote() << "Web: AX.25 link up" << s->sid
                      << ownCall << "<->" << peerCall
                      << (incoming ? "(inbound)" : "(outbound)");
}

void webServer::onAxLinkTerminated(int client, int chan,
                                   const QString &peerCall, const QString &ownCall,
                                   int timeout)
{
    (void)client;
    TerminalSession *s = termFindByEndpoints(chan, ownCall, peerCall);
    if (!s) return;
    s->state = TerminalSession::Disconnected;
    QString reason = timeout ? QStringLiteral("*** DISCONNECTED (link timeout)")
                             : QStringLiteral("*** DISCONNECTED");
    QJsonObject e = termScrollbackEntry(QStringLiteral("info"), reason.toUtf8());
    termAppendScrollback(s, e);
    termBroadcastSession(s);
    termBroadcastData(s->sid, e);
    qInfo().noquote() << "Web: AX.25 link down" << s->sid
                      << "timeout=" << timeout;
}

void webServer::onAxRxData(int client, int chan,
                           const QString &peerCall, const QString &ownCall,
                           int pid, const QByteArray &data)
{
    (void)client; (void)pid;
    TerminalSession *s = termFindByEndpoints(chan, ownCall, peerCall);
    if (!s) {
        qWarning() << "Web: AX.25 rxData for unknown session"
                   << ownCall << "<->" << peerCall << "chan=" << chan;
        return;
    }
    // Split the incoming stream into ordinary text + YAPP frames.  YAPP
    // frames (SOH-led) are dispatched by yappHandleFrame; what comes back
    // in textOut is just the non-YAPP bytes, which become normal scrollback.
    QByteArray textOut;
    yappFeedIncoming(s, data, textOut);
    if (!textOut.isEmpty()) {
        QJsonObject entry = termScrollbackEntry(QStringLiteral("rx"), textOut);
        termAppendScrollback(s, entry);
        termBroadcastData(s->sid, entry);
    }
}

void webServer::onAxDataAcked(int client, int chan,
                              const QString &ownCall, const QString &peerCall,
                              int count)
{
    (void)client;
    if (count <= 0) return;
    TerminalSession *s = termFindByEndpoints(chan, ownCall, peerCall);
    if (!s) return;     // ack for a session we don't track — silent drop
    QJsonObject notify;
    notify["type"]  = "termAck";
    notify["sid"]   = s->sid;
    notify["count"] = count;
    sendJsonToAll(notify);
}

// ---- YAPP framing (per IW3FQG spec, www.ir3ip.net/iw3fqg/doc/yapp.htm) ----
//
// Each packet is identified by its leading control byte; the remaining
// bytes are either a fixed 1-byte signature (for ENQ/ACK/ETX forms) or
// a length-prefixed payload (for SOH/STX/CAN forms).
//
//   SI (Send_Init)  ENQ(0x05) 0x01
//   RR (Rcv_Rdy)    ACK(0x06) 0x01
//   AF (Ack_EOF)    ACK(0x06) 0x03
//   HD (Header)     SOH(0x01) len  "<filename>\0<size-ascii>\0"  [data also
//                                   optionally carries date/time per YAPP-C]
//   DT (Data)       STX(0x02) len  <bytes>   ; len==0 means 256 bytes
//   EF (End_Of_File) ETX(0x03) 0x01
//   CN (Cancel)     CAN(0x18) len  [optional ASCII reason]
//
// The earlier implementation used SOH-led frames with a type letter
// inside — that framing interoperates only with its mirror image and
// fails against real YAPP peers (BPQ, classic YAPP clients).

QByteArray webServer::yappBuildSI() { return QByteArray("\x05\x01", 2); }
QByteArray webServer::yappBuildRR() { return QByteArray("\x06\x01", 2); }
QByteArray webServer::yappBuildRF() { return QByteArray("\x06\x02", 2); }
QByteArray webServer::yappBuildAF() { return QByteArray("\x06\x03", 2); }
QByteArray webServer::yappBuildAT() { return QByteArray("\x06\x04", 2); }
QByteArray webServer::yappBuildEF() { return QByteArray("\x03\x01", 2); }
QByteArray webServer::yappBuildET() { return QByteArray("\x04\x01", 2); }

QByteArray webServer::yappBuildHD(const QString &name, qint64 size)
{
    QByteArray body;
    body.append(name.toUtf8());
    body.append('\0');
    body.append(QString::number(size).toLatin1());
    body.append('\0');
    // No date/time — classic YAPP accepts an HD with just name\0size\0.
    Q_ASSERT(body.size() > 0 && body.size() <= 255);
    QByteArray out;
    out.reserve(body.size() + 2);
    out.append((char)0x01);                        // SOH
    out.append((char)(uchar)body.size());
    out.append(body);
    return out;
}

QByteArray webServer::yappBuildDT(const QByteArray &chunk)
{
    Q_ASSERT(chunk.size() > 0 && chunk.size() <= 256);
    QByteArray out;
    out.reserve(chunk.size() + 2);
    out.append((char)0x02);                        // STX
    // len=0 encodes 256 per spec — only legal when chunk is exactly 256
    out.append((char)(uchar)(chunk.size() == 256 ? 0 : chunk.size()));
    out.append(chunk);
    return out;
}

QByteArray webServer::yappBuildCN(const QString &reason)
{
    QByteArray body = reason.toUtf8();
    if (body.size() > 255) body.truncate(255);
    QByteArray out;
    out.reserve(body.size() + 2);
    out.append((char)0x18);                        // CAN
    out.append((char)(uchar)body.size());
    out.append(body);
    return out;
}

void webServer::yappFeedIncoming(TerminalSession *s, const QByteArray &chunk,
                                 QByteArray &textOut)
{
    YappRxState &y = s->yapp;
    for (int i = 0; i < chunk.size(); i++) {
        quint8 b = (quint8)chunk[i];
        switch (y.phase) {
        case YappRxState::Idle:
            switch (b) {
            case 0x05:                             // ENQ → SI start
                y.phase = YappRxState::AwaitSISig;
                break;
            case 0x06:                             // ACK → RR or AF
                y.phase = YappRxState::AwaitACKSub;
                break;
            case 0x01:                             // SOH → HD
                y.pendingKind = YappKind::HD;
                y.phase = YappRxState::AwaitLen;
                break;
            case 0x02:                             // STX → DT
                y.pendingKind = YappKind::DT;
                y.phase = YappRxState::AwaitLen;
                break;
            case 0x03:                             // ETX → EF
                y.phase = YappRxState::AwaitEFSig;
                break;
            case 0x04:                             // EOT → ET (session end)
                y.phase = YappRxState::AwaitETSig;
                break;
            case 0x18:                             // CAN → CN
                y.pendingKind = YappKind::CN;
                y.phase = YappRxState::AwaitLen;
                break;
            default:
                // Plain terminal text — everything else falls through
                // to the scrollback.  Control bytes that *aren't* YAPP
                // openings (e.g., BEL, VT, FF) also land here; they're
                // rare in practice and a mis-triggered YAPP parse is a
                // bigger UX hit than a stray control char.
                textOut.append((char)b);
                break;
            }
            break;

        case YappRxState::AwaitSISig:
            // Per spec, SI is exactly ENQ+0x01.  If the second byte is
            // not 0x01, treat the ENQ as noise and drop it (do not push
            // the current byte to textOut — it may still be a valid
            // YAPP lead byte, but the preceding stray ENQ is gone).
            if (b == 0x01) yappHandleFrame(s, YappKind::SI, QByteArray());
            y.phase = YappRxState::Idle;
            break;

        case YappRxState::AwaitACKSub:
            switch (b) {
            case 0x01: yappHandleFrame(s, YappKind::RR, QByteArray()); break;
            case 0x02: yappHandleFrame(s, YappKind::RF, QByteArray()); break;
            case 0x03: yappHandleFrame(s, YappKind::AF, QByteArray()); break;
            case 0x04: yappHandleFrame(s, YappKind::AT, QByteArray()); break;
            case 0x05: yappHandleFrame(s, YappKind::CA, QByteArray()); break;
            // 0x06 (ACK ACK = RT, YappC enable) and other variants
            // are silently dropped — we only speak base YAPP today.
            default: break;
            }
            y.phase = YappRxState::Idle;
            break;

        case YappRxState::AwaitEFSig:
            if (b == 0x01) yappHandleFrame(s, YappKind::EF, QByteArray());
            y.phase = YappRxState::Idle;
            break;

        case YappRxState::AwaitETSig:
            if (b == 0x01) yappHandleFrame(s, YappKind::ET, QByteArray());
            y.phase = YappRxState::Idle;
            break;

        case YappRxState::AwaitLen: {
            // Spec: DT treats len=0 as 256 bytes.  HD and CN don't have
            // a documented 256-byte form — a zero-length HD/CN means
            // "no payload" and is dispatched immediately.
            int len = (b == 0 && y.pendingKind == YappKind::DT)
                          ? 256 : (int)b;
            if (len == 0) {
                yappHandleFrame(s, y.pendingKind, QByteArray());
                y.phase = YappRxState::Idle;
            } else {
                y.remaining = len;
                y.buffer.clear();
                y.phase = YappRxState::AwaitData;
            }
            break;
        }

        case YappRxState::AwaitData:
            y.buffer.append((char)b);
            if (--y.remaining == 0) {
                yappHandleFrame(s, y.pendingKind, y.buffer);
                y.phase = YappRxState::Idle;
            }
            break;
        }
    }
}

void webServer::xferBroadcastStart(const TerminalSession *s)
{
    QJsonObject notify;
    notify["type"]  = "termXferStart";
    notify["sid"]   = s->sid;
    notify["dir"]   = s->xfer.dir;
    notify["name"]  = s->xfer.name;
    notify["total"] = (qint64)s->xfer.total;
    notify["phase"] = s->xfer.phase;
    sendJsonToAll(notify);
    qInfo().noquote() << "Web: xferStart" << s->sid << s->xfer.dir
                      << s->xfer.phase
                      << s->xfer.name << s->xfer.total << "B"
                      << "wsClients=" << wsClients.size();
}

void webServer::xferBroadcastProgress(TerminalSession *s, bool force)
{
    // Throttle to at most 10 updates/sec so WS doesn't get flooded on
    // large files.
    qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!force && now - s->xfer.lastProgressMs < 100) return;
    s->xfer.lastProgressMs = now;

    QJsonObject notify;
    notify["type"]  = "termXferProgress";
    notify["sid"]   = s->sid;
    notify["done"]  = (qint64)s->xfer.done;
    notify["total"] = (qint64)s->xfer.total;
    sendJsonToAll(notify);
    qInfo().noquote() << "Web: xferProgress" << s->sid
                      << s->xfer.done << "/" << s->xfer.total;
}

void webServer::xferBroadcastEnd(const TerminalSession *s, bool aborted)
{
    QJsonObject notify;
    notify["type"]    = "termXferEnd";
    notify["sid"]     = s->sid;
    notify["aborted"] = aborted;
    sendJsonToAll(notify);
}

void webServer::yappHandleFrame(TerminalSession *s, YappKind kind, const QByteArray &data)
{
    YappRxState &y = s->yapp;
    switch (kind) {
    case YappKind::SI: {             // peer wants to send a file
        if (s->xfer.active) {
            // Already busy with another xfer; reject.
            yappSendAB(s);
            return;
        }
        // YAPP SI carries no payload — the sender identity comes from
        // the AX.25 source callsign (which we already have in peerCall).
        QString senderInfo = s->peerCall.isEmpty()
            ? QStringLiteral("(unknown)") : s->peerCall;
        s->xfer.active = true;
        s->xfer.dir    = QStringLiteral("rx");
        s->xfer.phase  = QStringLiteral("awaiting_accept");
        s->xfer.name.clear();
        s->xfer.total  = 0;
        s->xfer.done   = 0;

        QJsonObject notify;
        notify["type"]       = "termXferRequest";
        notify["sid"]        = s->sid;
        notify["senderInfo"] = senderInfo;
        sendJsonToAll(notify);

        QByteArray info = QString("*** %1 wants to send you a file — accept or reject")
            .arg(senderInfo).toUtf8();
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
        termAppendScrollback(s, e);
        termBroadcastData(s->sid, e);
        qInfo().noquote() << "Web: YAPP SI received" << s->sid << "from" << senderInfo;
        break;
    }

    case YappKind::RR:               // peer accepted our SI
        if (s->xfer.active && s->xfer.dir == "tx" && s->xfer.phase == "awaiting_rr") {
            yappStartDataPhase(s);
        } else {
            qWarning().noquote() << "Web: unexpected YAPP RR" << s->sid
                                 << "active=" << s->xfer.active
                                 << "dir="    << s->xfer.dir
                                 << "phase="  << s->xfer.phase;
        }
        break;

    case YappKind::AF:               // peer ACKed our EF — TX transfer done
        if (s->xfer.active && s->xfer.dir == "tx"
            && s->xfer.phase == "awaiting_af") {
            QByteArray info = QString("*** File sent: %1 (%2 bytes)")
                .arg(s->xfer.name).arg(s->xfer.total).toUtf8();
            QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
            termAppendScrollback(s, e);
            termBroadcastData(s->sid, e);
            xferBroadcastEnd(s, /*aborted=*/false);
            qInfo().noquote() << "Web: YAPP TX complete (AF received)" << s->sid
                              << s->xfer.name << s->xfer.total << "B";
            s->xfer = XferState{};
        } else {
            qWarning().noquote() << "Web: unexpected YAPP AF" << s->sid
                                 << "active=" << s->xfer.active
                                 << "dir="    << s->xfer.dir
                                 << "phase="  << s->xfer.phase;
        }
        break;

    case YappKind::HD: {             // HD — new file starting
        int nul1 = data.indexOf('\0');
        if (nul1 < 0) return;
        QString name = QString::fromUtf8(data.constData(), nul1);
        int nul2 = data.indexOf('\0', nul1 + 1);
        QString szStr = (nul2 < 0)
            ? QString::fromLatin1(data.constData() + nul1 + 1, data.size() - nul1 - 1)
            : QString::fromLatin1(data.constData() + nul1 + 1, nul2 - nul1 - 1);
        qint64 sz = szStr.toLongLong();
        y.filename = name;
        y.filesize = sz;
        y.fileBuf.clear();
        y.active = true;

        // Kick off the shared transfer widget on the UI.
        s->xfer.active = true;
        s->xfer.dir    = QStringLiteral("rx");
        s->xfer.name   = name;
        s->xfer.total  = sz;
        s->xfer.done   = 0;
        xferBroadcastStart(s);

        QByteArray info = QString("*** Incoming file: %1 (%2 bytes)")
            .arg(name).arg(sz).toUtf8();
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
        termAppendScrollback(s, e);
        termBroadcastData(s->sid, e);
        qInfo().noquote() << "Web: YAPP RX start" << s->sid << name << sz << "B";

        // Per the IW3FQG state table, the receiver must send RF
        // (ACK 0x02) after HD before the sender will start streaming
        // DT chunks.  Without this the link goes silent right after
        // the file header parses.
        yappSendRF(s);
        break;
    }

    case YappKind::RF:               // peer ACKed our HD — start data
        // We don't currently gate DT TX on RF (yappStartDataPhase
        // queues HD+DTs+EF up-front and pumps them).  Logged for
        // visibility; once we add gated-TX, this is where it'd fire.
        qInfo().noquote() << "Web: YAPP RF received (peer ready for DT)" << s->sid;
        break;

    case YappKind::AT:               // peer ACKed end-of-transmission (multi-file)
    case YappKind::CA:               // peer ACKed our cancel — finalize teardown
        // Single-file flows don't normally see these; nothing to do
        // beyond noting that they arrived.
        qInfo().noquote() << "Web: YAPP" << (kind == YappKind::AT ? "AT" : "CA")
                          << "received" << s->sid;
        break;

    case YappKind::ET:               // peer's "end of transmission" — session done
        // Sender is telling us no more files will come in this YAPP
        // session.  We must ACK with AT or the sender stays in
        // YAPP-transfer state and rejects any subsequent terminal text
        // as "Unexpected message during YAPP Transfer".  BPQ sends ET
        // immediately after we AF the last EF.
        yappSendAT(s);
        qInfo().noquote() << "Web: YAPP ET received — AT sent" << s->sid;
        break;

    case YappKind::DT:               // DT — data block
        if (y.active) {
            y.fileBuf.append(data);
            s->xfer.done = y.fileBuf.size();
            xferBroadcastProgress(s);
        }
        break;

    case YappKind::EF: {             // EF — end of file
        if (!y.active) return;
        s->xfer.done = y.fileBuf.size();
        xferBroadcastProgress(s, /*force=*/true);

        // Tell the sender we got the whole file — per spec, the
        // receiver owes AF in response to EF.
        yappSendAF(s);

        QByteArray info = QString("*** File complete: %1 (%2 bytes)")
            .arg(y.filename).arg(y.fileBuf.size()).toUtf8();
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
        termAppendScrollback(s, e);
        termBroadcastData(s->sid, e);

        QJsonObject notify;
        notify["type"]    = "termFile";
        notify["sid"]     = s->sid;
        notify["name"]    = y.filename;
        notify["bytes"]   = (qint64)y.fileBuf.size();
        notify["dataB64"] = QString::fromLatin1(y.fileBuf.toBase64());
        sendJsonToAll(notify);

        xferBroadcastEnd(s, /*aborted=*/false);
        s->xfer = XferState{};

        qInfo().noquote() << "Web: YAPP RX complete" << s->sid
                          << y.filename << y.fileBuf.size() << "B";

        y.filename.clear();
        y.fileBuf.clear();
        y.filesize = 0;
        y.active = false;
        break;
    }

    case YappKind::CN: {             // cancel from peer
        if (!s->xfer.active) return;
        QString peerReason = QString::fromUtf8(data).trimmed();
        QString reason;
        if (s->xfer.dir == "tx") {
            reason = (s->xfer.phase == "awaiting_rr")
                ? QStringLiteral("*** Peer rejected the transfer")
                : QStringLiteral("*** Transfer aborted by peer");
        } else {
            reason = QString("*** Transfer aborted by sender: %1").arg(y.filename);
        }
        if (!peerReason.isEmpty()) reason += QString(" (%1)").arg(peerReason);
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), reason.toUtf8());
        termAppendScrollback(s, e);
        termBroadcastData(s->sid, e);

        xferBroadcastEnd(s, /*aborted=*/true);
        s->xfer = XferState{};

        y.filename.clear();
        y.fileBuf.clear();
        y.filesize = 0;
        y.active = false;
        qInfo().noquote() << "Web: YAPP cancel from peer" << s->sid
                          << "reason=" << peerReason;
        break;
    }
    }
}

void webServer::yappSendFile(TerminalSession *s, const QString &name,
                             const QByteArray &data)
{
    if (!axProc || s->state != TerminalSession::Connected) return;
    if (s->xfer.active) return;     // already transferring

    // Classic YAPP handshake: announce intent with SI, wait for RR
    // before any file bytes hit the air.  SI carries no payload per
    // spec — the sender's identity comes from the AX.25 source call.
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                              Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                              Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                              Q_ARG(QByteArray, yappBuildSI()));

    s->xfer.active       = true;
    s->xfer.dir          = QStringLiteral("tx");
    s->xfer.name         = name;
    s->xfer.total        = data.size();
    s->xfer.done         = 0;
    s->xfer.abortPending = false;
    s->xfer.phase        = QStringLiteral("awaiting_rr");
    s->xfer.pendingData  = data;
    xferBroadcastStart(s);

    QByteArray info = QString("*** Requesting to send %1 (%2 bytes) — awaiting peer acceptance...")
        .arg(name).arg(data.size()).toUtf8();
    QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
    termAppendScrollback(s, e);
    termBroadcastData(s->sid, e);
    qInfo().noquote() << "Web: YAPP SI sent" << s->sid
                      << name << data.size() << "B — awaiting RR";

    // Safety net: if the peer never replies within 60 s, tear down.
    QString sid = s->sid;
    QTimer::singleShot(60000, this, [this, sid]() {
        TerminalSession *cur = termSessions.value(sid, nullptr);
        if (!cur || !cur->xfer.active) return;
        if (cur->xfer.phase != "awaiting_rr") return;
        QByteArray info = QStringLiteral("*** Transfer timed out — peer did not respond").toUtf8();
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
        termAppendScrollback(cur, e);
        termBroadcastData(cur->sid, e);
        xferBroadcastEnd(cur, /*aborted=*/true);
        cur->xfer = XferState{};
    });
}

void webServer::yappSendRR(TerminalSession *s)
{
    if (!axProc) return;
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                              Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                              Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                              Q_ARG(QByteArray, yappBuildRR()));
}

void webServer::yappSendAF(TerminalSession *s)
{
    if (!axProc) return;
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                              Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                              Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                              Q_ARG(QByteArray, yappBuildAF()));
}

void webServer::yappSendRF(TerminalSession *s)
{
    if (!axProc) return;
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                              Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                              Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                              Q_ARG(QByteArray, yappBuildRF()));
}

void webServer::yappSendAT(TerminalSession *s)
{
    if (!axProc) return;
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                              Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                              Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                              Q_ARG(QByteArray, yappBuildAT()));
}

void webServer::yappSendAB(TerminalSession *s)
{
    // "AB" in the old type-letter framing; in real YAPP it's a Cancel
    // frame (CAN) with an optional reason.  Callers ignore the reason,
    // so send it empty.
    if (!axProc) return;
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                              Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                              Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                              Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                              Q_ARG(QByteArray, yappBuildCN()));
}

void webServer::yappStartDataPhase(TerminalSession *s)
{
    s->xfer.phase = QStringLiteral("active");

    // Build the complete YAPP frame list up front: HD + DTs + EF.
    // Frames are then pumped out one at a time via onPacketTxReady so
    // at most one frame ever sits in ax25_link's I-frame queue.
    QByteArray payload = s->xfer.pendingData;
    s->xfer.pendingData.clear();

    s->xfer.pendingYappFrames.clear();
    s->xfer.pendingYappFrames.append(yappBuildHD(s->xfer.name, s->xfer.total));

    // DT chunk size: keep each DT inside one I-frame.  AX.25 paclen is
    // baud-scaled (64 on HF/300, 128 on 1200, 256 on 9600); subtract 2
    // for the STX + len YAPP header.  YAPP's len=0=256 special case
    // means the encoded DT frame is at most 258 bytes, so paclen=256
    // emits 256-byte data chunks correctly via yappBuildDT.
    int paclen = AX25LinkProcessor::currentPaclen();
    if (paclen < 8)   paclen = 8;
    if (paclen > 256) paclen = 256;
    const int kDataChunk = paclen - 2;
    for (int off = 0; off < payload.size(); off += kDataChunk) {
        s->xfer.pendingYappFrames.append(yappBuildDT(payload.mid(off, kDataChunk)));
    }
    s->xfer.pendingYappFrames.append(yappBuildEF());
    s->xfer.framesPlanned = s->xfer.pendingYappFrames.size();
    s->xfer.framesSent = 0;

    QByteArray info = QString("*** Peer accepted — sending %1 (%2 bytes, %3 frames)")
        .arg(s->xfer.name).arg(s->xfer.total).arg(s->xfer.framesPlanned).toUtf8();
    QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
    termAppendScrollback(s, e);
    termBroadcastData(s->sid, e);

    // Re-broadcast xferStart so the UI transitions from "awaiting" to "active".
    xferBroadcastStart(s);
    qInfo().noquote() << "Web: YAPP TX start (post-RR)" << s->sid
                      << s->xfer.name << s->xfer.total << "B"
                      << s->xfer.framesPlanned << "frames";

    // Queue the first frame; subsequent frames are pumped from
    // onPacketTxReady once the previous one's audio is ready.
    yappPumpNextFrame(s);
}

void webServer::yappPumpNextFrame(TerminalSession *s)
{
    if (!axProc || !s->xfer.active || s->xfer.dir != "tx") return;

    // Abort interrupts the pump.  AB jumps the queue: we clear any
    // remaining YAPP frames that haven't been handed to ax25_link yet,
    // then send AB as the very next frame.
    if (s->xfer.abortPending) {
        s->xfer.pendingYappFrames.clear();
        QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
            Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
            Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
            Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
            Q_ARG(QByteArray, yappBuildCN(QStringLiteral("user abort"))));
        QByteArray info = QStringLiteral("*** Transfer aborted").toUtf8();
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
        termAppendScrollback(s, e);
        termBroadcastData(s->sid, e);
        xferBroadcastEnd(s, /*aborted=*/true);
        s->xfer = XferState{};
        return;
    }

    if (s->xfer.pendingYappFrames.isEmpty()) return;

    QByteArray frame = s->xfer.pendingYappFrames.takeFirst();
    QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
        Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
        Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
        Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
        Q_ARG(QByteArray, frame));
}

webServer::TerminalSession *webServer::yappFindActiveTxXfer()
{
    for (TerminalSession *s : termSessions) {
        if (s->xfer.active && s->xfer.dir == "tx"
            && s->xfer.phase == "active") return s;
    }
    return nullptr;
}

void webServer::yappAbortSend(TerminalSession *s)
{
    if (!s || !s->xfer.active) return;
    if (s->xfer.dir == "tx") {
        // Flagged: the timer will send AB and tear down next tick.
        s->xfer.abortPending = true;
    } else {
        // RX-side abort: send CN and clear our state.
        if (axProc) {
            QMetaObject::invokeMethod(axProc, "sendData", Qt::QueuedConnection,
                Q_ARG(int, TERM_FIXED_CLIENT), Q_ARG(int, s->chan),
                Q_ARG(QString, s->ownCall), Q_ARG(QString, s->peerCall),
                Q_ARG(QStringList, s->digis), Q_ARG(int, 0xF0),
                Q_ARG(QByteArray, yappBuildCN(QStringLiteral("user abort"))));
        }
        QByteArray info = QStringLiteral("*** Transfer aborted").toUtf8();
        QJsonObject e = termScrollbackEntry(QStringLiteral("info"), info);
        termAppendScrollback(s, e);
        termBroadcastData(s->sid, e);
        xferBroadcastEnd(s, /*aborted=*/true);
        s->xfer = XferState{};
        s->yapp.active = false;
        s->yapp.fileBuf.clear();
        s->yapp.filename.clear();
        s->yapp.filesize = 0;
    }
}

void webServer::onRxConverted(audioPacket audio)
{
    // While voting the converter carries the radio's receive audio only (the
    // decoders' output skips it): into the vote.
    if (voteRadioWanted()) { votePush(voteRadio_, audio.data); return; }
    deliverRxPcm(audio);
}

void webServer::deliverRxPcm(audioPacket audio)
{
    // Fan decoded PCM out to the packet processor. Independent of audio clients:
    // decoding can happen even when no browser is listening to audio.
    if (packetEnabled) {
        emit sendToPacketRx(audio);
    }

    if (audioClients.isEmpty()) return;
    if (nnrRx(audio.data)) return;          // sent when the noise reduction hands it back
    sendRxPcmToClients(audio.data);
}


void webServer::setupUsbAudio(quint32 sampleRate, QString preferredInputName,
                              QString preferredOutputName)
{
    if (sampleRate > 0) {
        rigSampleRate = sampleRate;
    }

    if (audioConfigured) {
        return;
    }

#ifdef Q_OS_WIN
    // Ensure COM is initialized on this thread (required for Windows audio APIs).
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
#endif

    // Prefer the resolved name (so we pin to the same physical device the
    // rigCommander side picked). Fall back to the legacy USB/CODEC heuristic
    // for single-CODEC setups where no name was supplied.
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
    QAudioDeviceInfo usbDevice;
    bool found = false;
    qInfo() << "Web: Available audio input devices:";
    QList<QAudioDeviceInfo> inputDevices = QAudioDeviceInfo::availableDevices(QAudio::AudioInput);
    for (const QAudioDeviceInfo &dev : inputDevices) {
        qInfo() << "Web:  " << dev.deviceName();
    }
    if (inputDevices.isEmpty()) {
        // A working backend always lists something (ALSA reports at least
        // "default"), so an empty list means no Qt audio backend plugin is
        // loaded.  On Debian/Ubuntu the ALSA and PulseAudio backends ship in
        // libqt5multimedia5-plugins, not in libqt5multimedia5 (#98).
        qWarning() << "Web: Qt Multimedia found no audio input devices at all:"
                   << "no audio backend plugin is loaded. On Debian/Ubuntu install"
                   << "libqt5multimedia5-plugins.";
    }
    if (!preferredInputName.isEmpty()) {
        for (const QAudioDeviceInfo &dev : inputDevices) {
            if (dev.deviceName() == preferredInputName) {
                usbDevice = dev;
                found = true;
                qInfo() << "Web: Selected rig audio device (exact match):" << dev.deviceName();
                break;
            }
        }
        if (!found) {
            for (const QAudioDeviceInfo &dev : inputDevices) {
                if (dev.deviceName().contains(preferredInputName, Qt::CaseInsensitive)) {
                    usbDevice = dev;
                    found = true;
                    qInfo() << "Web: Selected rig audio device (substring match):" << dev.deviceName();
                    break;
                }
            }
        }
    }
    if (!found) {
        for (const QAudioDeviceInfo &dev : inputDevices) {
            if (dev.deviceName().contains("USB", Qt::CaseInsensitive) ||
                dev.deviceName().contains("CODEC", Qt::CaseInsensitive)) {
                usbDevice = dev;
                found = true;
                qInfo() << "Web: Selected rig audio device:" << dev.deviceName();
                break;
            }
        }
    }
    if (!found) {
        qWarning() << "Web: No rig audio device found for direct capture";
        audioErrorReason = inputDevices.isEmpty()
            ? "No audio backend loaded (on Debian/Ubuntu install libqt5multimedia5-plugins)."
            : "No compatible audio device found.";
        if (!wsClients.isEmpty()) {
            QJsonObject err;
            err["type"] = "audioError";
            err["reason"] = audioErrorReason;
            sendJsonToAll(err);
        }
        return;
    }

    QAudioFormat format;
    format.setSampleRate(sampleRate);
    format.setChannelCount(1);
    format.setSampleSize(16);
    format.setSampleType(QAudioFormat::SignedInt);
    format.setByteOrder(QAudioFormat::LittleEndian);
    format.setCodec("audio/pcm");

    rigCaptureDeviceName = usbDevice.deviceName();
    if (!usbDevice.isFormatSupported(format)) {
        // Try stereo (some USB codecs only support stereo)
        format.setChannelCount(2);
        if (!usbDevice.isFormatSupported(format)) {
            format = usbDevice.nearestFormat(format);
            qInfo() << "Web: Using nearest format:" << format.sampleRate()
                     << "ch=" << format.channelCount()
                     << "size=" << format.sampleSize();
        }
    }

    usbAudioInput = new QAudioInput(usbDevice, format, this);

#ifdef Q_OS_WIN
    // Monitor state changes (Windows audio diagnostics)
    connect(usbAudioInput, &QAudioInput::stateChanged, this, &webServer::onAudioStateChanged);
#endif

#else
    QAudioDevice usbDevice;
    bool found = false;
    QList<QAudioDevice> inputDevices = QMediaDevices::audioInputs();
    for (const QAudioDevice &dev : inputDevices) {
        qInfo() << "Web:  " << dev.description();
    }
    if (!preferredInputName.isEmpty()) {
        for (const QAudioDevice &dev : inputDevices) {
            if (dev.description() == preferredInputName) {
                usbDevice = dev;
                found = true;
                qInfo() << "Web: Selected rig audio device (exact match):" << dev.description();
                break;
            }
        }
        if (!found) {
            for (const QAudioDevice &dev : inputDevices) {
                if (dev.description().contains(preferredInputName, Qt::CaseInsensitive)) {
                    usbDevice = dev;
                    found = true;
                    qInfo() << "Web: Selected rig audio device (substring match):" << dev.description();
                    break;
                }
            }
        }
    }
    if (!found) {
        for (const QAudioDevice &dev : inputDevices) {
            if (dev.description().contains("USB", Qt::CaseInsensitive) ||
                dev.description().contains("CODEC", Qt::CaseInsensitive)) {
                usbDevice = dev;
                found = true;
                qInfo() << "Web: Selected rig audio device:" << dev.description();
                break;
            }
        }
    }
    if (!found) {
        qWarning() << "Web: No rig audio device found for direct capture";
        audioErrorReason = "No compatible audio device found.";
        if (!wsClients.isEmpty()) {
            QJsonObject err;
            err["type"] = "audioError";
            err["reason"] = audioErrorReason;
            sendJsonToAll(err);
        }
        return;
    }

    QAudioFormat format;
    format.setSampleRate(sampleRate);
    format.setChannelCount(1);
    format.setSampleFormat(QAudioFormat::Int16);

    rigCaptureDeviceName = usbDevice.description();
    usbAudioInput = new QAudioSource(usbDevice, format, this);
#ifdef Q_OS_WIN
    connect(usbAudioInput, &QAudioSource::stateChanged, this, &webServer::onAudioStateChanged);
#endif
#endif

    rigSampleRate = format.sampleRate();

    usbAudioDevice = usbAudioInput->start();
    if (!usbAudioDevice) {
        qWarning() << "Web: Failed to start USB audio capture";
        delete usbAudioInput;
        usbAudioInput = nullptr;
        audioErrorReason = "Found audio device but failed to open it. It may be in use by another application.";
        if (!wsClients.isEmpty()) {
            QJsonObject err;
            err["type"] = "audioError";
            err["reason"] = audioErrorReason;
            sendJsonToAll(err);
        }
        return;
    }

    connect(usbAudioDevice, &QIODevice::readyRead, this, &webServer::readUsbAudio);

    // readyRead is not reliably emitted for QAudioInput in pull mode on
    // Windows and ALSA backends.  Use a poll timer as a fallback.
    usbAudioPollTimer = new QTimer(this);
    connect(usbAudioPollTimer, &QTimer::timeout, this, &webServer::readUsbAudio);
    usbAudioPollTimer->start(20);  // 20ms = 960 samples at 48kHz

    audioConfigured = true;

    // FreeDV processor thread (created once, activated on demand)
    if (!freedvProcessor) {
        freedvProcessor = new FreeDVProcessor();
        freedvThread = new QThread(this);
        freedvThread->setObjectName("webFreeDV()");
        freedvProcessor->moveToThread(freedvThread);

        connect(this, &webServer::setupFreeDV, freedvProcessor, &FreeDVProcessor::init);
        connect(this, &webServer::sendToFreeDVRx, freedvProcessor, &FreeDVProcessor::processRx);
        connect(this, &webServer::sendToFreeDVTx, freedvProcessor, &FreeDVProcessor::processTx);
        connect(freedvProcessor, &FreeDVProcessor::rxReady, this, &webServer::onFreeDVRxReady);
        connect(freedvProcessor, &FreeDVProcessor::txReady, this, &webServer::onFreeDVTxReady);
        connect(freedvProcessor, &FreeDVProcessor::statsUpdate, this, &webServer::onFreeDVStats);
        connect(freedvProcessor, &FreeDVProcessor::rxCallsign, this, &webServer::onFreeDVRxCallsign);
        connect(freedvThread, &QThread::finished, freedvProcessor, &QObject::deleteLater);

        freedvThread->start();
    }
    ensureYsfProcessor();

    // RADE V1 processor thread (created once, activated on demand)
    if (!radeProcessor) {
        radeProcessor = new RadeProcessor();
        radeThread = new QThread(this);
        radeThread->setObjectName("webRADE()");
        radeProcessor->moveToThread(radeThread);

        connect(this, &webServer::setupRade, radeProcessor, &RadeProcessor::init);
        connect(this, &webServer::sendToRadeRx, radeProcessor, &RadeProcessor::processRx);
        connect(this, &webServer::sendToRadeTx, radeProcessor, &RadeProcessor::processTx);
        connect(radeProcessor, &RadeProcessor::rxReady, this, &webServer::onRadeRxReady);
        connect(radeProcessor, &RadeProcessor::txReady, this, &webServer::onRadeTxReady);
        connect(radeProcessor, &RadeProcessor::statsUpdate, this, &webServer::onRadeStats);
        connect(radeProcessor, &RadeProcessor::rxCallsign, this, &webServer::onRadeRxCallsign);
        connect(radeThread, &QThread::finished, radeProcessor, &QObject::deleteLater);

        radeThread->start();
    }

    // Dire Wolf packet processor (mirrors the LAN path in setupAudio()).
    if (!dwProc) {
        dwProc = new DireWolfProcessor();
        dwThread = new QThread(this);
        dwThread->setObjectName("webPacket()");
        dwProc->moveToThread(dwThread);

        connect(this, &webServer::setupPacket, dwProc, &DireWolfProcessor::init);
        connect(this, &webServer::sendToPacketRx, dwProc, &DireWolfProcessor::processRx);
        connect(dwProc, &DireWolfProcessor::rxFrameDecoded, this, &webServer::onPacketRxDecoded);
        connect(dwProc, &DireWolfProcessor::txFrameDecoded, this, &webServer::onPacketTxDecoded);
        connect(dwProc, &DireWolfProcessor::txReady, this, &webServer::onPacketTxReady);
        connect(dwProc, &DireWolfProcessor::txFailed, this, &webServer::onPacketTxFailed);
        connect(dwThread, &QThread::finished, dwProc, &QObject::deleteLater);

        dwThread->start();
        emit setupPacket(rigSampleRate);
    }

    if (!axProc) {
        axProc = new AX25LinkProcessor(this);
        connect(axProc, &AX25LinkProcessor::transmitFrameBytes,
                dwProc, &DireWolfProcessor::transmitFrameBytes,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::linkEstablished,
                this,   &webServer::onAxLinkEstablished,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::linkTerminated,
                this,   &webServer::onAxLinkTerminated,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::rxData,
                this,   &webServer::onAxRxData,
                Qt::QueuedConnection);
        connect(axProc, &AX25LinkProcessor::dataAcked,
                this,   &webServer::onAxDataAcked,
                Qt::QueuedConnection);
        axProc->start();

        // APRS layer.  Mirrors the LAN-audio path in setupAudio(): without
        // this the USB capture path decodes UI frames into the Monitor view
        // but the Heard Stations list never populates because nothing is
        // listening on rxFrameDecoded for parsing.
        aprsProc = new AprsProcessor(this);
        connect(dwProc, &DireWolfProcessor::rxFrameDecoded,
                aprsProc, &AprsProcessor::onRxFrame,
                Qt::QueuedConnection);
        connect(aprsProc, &AprsProcessor::stationUpdated,
                this, &webServer::onAprsStationUpdated);
        connect(aprsProc, &AprsProcessor::stationsCleared,
                this, &webServer::onAprsStationsCleared);
        connect(aprsProc, &AprsProcessor::txBeaconRequested,
                this, &webServer::onAprsBeaconRequested);

        // Load persisted enable/mode state, then apply it to the processors
        // and broadcast a packetStatus so the UI picks up the restored value.
        packetLoadSettings();
        QMetaObject::invokeMethod(axProc, "setLinkParamsForBaud", Qt::QueuedConnection,
                                  Q_ARG(int, packetMode));
        QMetaObject::invokeMethod(dwProc, "setMode", Qt::QueuedConnection,
                                  Q_ARG(int, packetMode));
        if (packetEnabled) {
            QMetaObject::invokeMethod(dwProc, "setEnabled", Qt::QueuedConnection,
                                      Q_ARG(bool, true));
        }
    }

    qInfo() << "Web: USB audio capture configured, sampleRate=" << rigSampleRate
            << "channels=" << format.channelCount();

    // Also configure USB audio output (playback) for TX audio.
    // Same matching strategy as the input above.
#if (QT_VERSION < QT_VERSION_CHECK(6,0,0))
    QAudioDeviceInfo usbOutDevice;
    bool outFound = false;
    QList<QAudioDeviceInfo> outputDevices = QAudioDeviceInfo::availableDevices(QAudio::AudioOutput);
    if (!preferredOutputName.isEmpty()) {
        for (const QAudioDeviceInfo &dev : outputDevices) {
            if (dev.deviceName() == preferredOutputName) {
                usbOutDevice = dev;
                outFound = true;
                qInfo() << "Web: Found rig audio output device (exact match):" << dev.deviceName();
                break;
            }
        }
        if (!outFound) {
            for (const QAudioDeviceInfo &dev : outputDevices) {
                if (dev.deviceName().contains(preferredOutputName, Qt::CaseInsensitive)) {
                    usbOutDevice = dev;
                    outFound = true;
                    qInfo() << "Web: Found rig audio output device (substring match):" << dev.deviceName();
                    break;
                }
            }
        }
    }
    if (!outFound) {
        for (const QAudioDeviceInfo &dev : outputDevices) {
            if (dev.deviceName().contains("USB", Qt::CaseInsensitive) ||
                dev.deviceName().contains("CODEC", Qt::CaseInsensitive)) {
                usbOutDevice = dev;
                outFound = true;
                qInfo() << "Web: Found rig audio output device:" << dev.deviceName();
                break;
            }
        }
    }
    if (outFound) {
        QAudioFormat outFormat;
        outFormat.setSampleRate(sampleRate);
        outFormat.setChannelCount(1);
        outFormat.setSampleSize(16);
        outFormat.setSampleType(QAudioFormat::SignedInt);
        outFormat.setByteOrder(QAudioFormat::LittleEndian);
        outFormat.setCodec("audio/pcm");

        usbOutputChannels = 1;
        if (!usbOutDevice.isFormatSupported(outFormat)) {
            outFormat.setChannelCount(2);
            usbOutputChannels = 2;
            if (!usbOutDevice.isFormatSupported(outFormat)) {
                outFormat = usbOutDevice.nearestFormat(outFormat);
                usbOutputChannels = outFormat.channelCount();
                qInfo() << "Web: TX using nearest format:" << outFormat.sampleRate()
                         << "ch=" << outFormat.channelCount()
                         << "size=" << outFormat.sampleSize();
            }
        }

        usbAudioOutput = new QAudioOutput(usbOutDevice, outFormat, this);
        connect(usbAudioOutput, &QAudioOutput::stateChanged,
                this, &webServer::onUsbAudioOutputStateChanged);
        // Device starts stopped; it is started fresh on each enableMic=true via pre-buffer.
        txAudioConfigured = true;
        qInfo() << "Web: USB audio output configured for TX, channels=" << usbOutputChannels;
    }
#else
    QAudioDevice usbOutDevice;
    bool outFound = false;
    QList<QAudioDevice> outputDevices = QMediaDevices::audioOutputs();
    if (!preferredOutputName.isEmpty()) {
        for (const QAudioDevice &dev : outputDevices) {
            if (dev.description() == preferredOutputName) {
                usbOutDevice = dev;
                outFound = true;
                qInfo() << "Web: Found rig audio output device (exact match):" << dev.description();
                break;
            }
        }
        if (!outFound) {
            for (const QAudioDevice &dev : outputDevices) {
                if (dev.description().contains(preferredOutputName, Qt::CaseInsensitive)) {
                    usbOutDevice = dev;
                    outFound = true;
                    qInfo() << "Web: Found rig audio output device (substring match):" << dev.description();
                    break;
                }
            }
        }
    }
    if (!outFound) {
        for (const QAudioDevice &dev : outputDevices) {
            if (dev.description().contains("USB", Qt::CaseInsensitive) ||
                dev.description().contains("CODEC", Qt::CaseInsensitive)) {
                usbOutDevice = dev;
                outFound = true;
                qInfo() << "Web: Found rig audio output device:" << dev.description();
                break;
            }
        }
    }
    if (outFound) {
        QAudioFormat outFormat;
        outFormat.setSampleRate(sampleRate);
        outFormat.setChannelCount(1);
        outFormat.setSampleFormat(QAudioFormat::Int16);

        usbOutputChannels = 1;
        // Qt6 QAudioSink handles format negotiation internally

        usbAudioOutput = new QAudioSink(usbOutDevice, outFormat, this);
        connect(usbAudioOutput, &QAudioSink::stateChanged,
                this, &webServer::onUsbAudioOutputStateChanged);
        usbAudioOutputDevice = usbAudioOutput->start();
        if (usbAudioOutputDevice) {
            txAudioConfigured = true;
            qInfo() << "Web: USB audio output configured for TX";
        } else {
            qWarning() << "Web: Failed to start USB audio output";
            delete usbAudioOutput;
            usbAudioOutput = nullptr;
        }
    }
#endif

    // Notify connected clients
    if (!wsClients.isEmpty()) {
        QJsonObject notify;
        notify["type"] = "audioAvailable";
        notify["available"] = true;
        notify["sampleRate"] = (int)rigSampleRate;
        notify["txAudioAvailable"] = txAudioConfigured;
        notify["rigAudioInputName"] = rigCaptureDeviceName;
        sendJsonToAll(notify);
    }
}

void webServer::onAudioStateChanged(QAudio::State state)
{
#ifdef Q_OS_WIN
    if (state == QAudio::StoppedState && usbAudioInput && usbAudioInput->error() != QAudio::NoError) {
        qWarning() << "Web: Audio stopped with error, attempting restart...";
        QTimer::singleShot(1000, this, [this]() {
            if (usbAudioInput && usbAudioInput->state() == QAudio::StoppedState) {
                usbAudioDevice = usbAudioInput->start();
                if (usbAudioDevice) {
                    connect(usbAudioDevice, &QIODevice::readyRead, this, &webServer::readUsbAudio);
                    qInfo() << "Web: Audio restart successful";
                } else {
                    qWarning() << "Web: Audio restart failed";
                }
            }
        });
    }
#else
    Q_UNUSED(state)
#endif
}

void webServer::readUsbAudio()
{
    if (!usbAudioDevice) return;
    // Forward whenever *any* consumer cares: browser audio clients, an
    // active packet modem, or anything we need to drain so the input
    // buffer doesn't pile up.
    bool haveConsumer = !audioClients.isEmpty();
    haveConsumer = haveConsumer || packetEnabled;
    if (!haveConsumer) {
        // Still drain so the input buffer stays healthy.
        usbAudioDevice->readAll();
        return;
    }

    QByteArray data = usbAudioDevice->readAll();
    if (data.isEmpty()) return;
    if (remoteRxActive() && !voteRadioWanted()) return;   // punch list 103: the remote receiver is heard instead

    // If stereo, mix down to mono (average L+R)
    int channels = usbAudioInput ? usbAudioInput->format().channelCount() : 1;
    if (channels == 2) {
        int numSamples = data.size() / (2 * channels); // 16-bit stereo
        QByteArray mono;
        mono.resize(numSamples * 2);
        const qint16 *src = reinterpret_cast<const qint16 *>(data.constData());
        qint16 *dst = reinterpret_cast<qint16 *>(mono.data());
        for (int i = 0; i < numSamples; i++) {
            dst[i] = static_cast<qint16>((static_cast<qint32>(src[i*2]) + src[i*2+1]) / 2);
        }
        data = mono;
    }
    if (voteRadioWanted()) { votePush(voteRadio_, data); return; }

    // FreeDV RX path: decode modem tones before sending to browser.
    // This also works during TX when the radio's MONITOR is on,
    // providing a loopback test of the full TX/RX chain.
    // When freedvMonitor is set, bypass decoding to hear raw SSB.
    if (ysfEnabled) {                        // punch list 100: YSF decodes the FM audio
        audioPacket pkt;
        pkt.data = data;
        pkt.time = QTime::currentTime();
        pkt.seq = audioSeq++;
        pkt.sent = 0;
        pkt.volume = 1.0;
        emit sendToYsfRx(pkt);
        return;
    }
    if (freedvEnabled && !freedvMonitor) {
        audioPacket pkt;
        pkt.data = data;
        pkt.time = QTime::currentTime();
        pkt.seq = audioSeq++;
        pkt.sent = 0;
        pkt.volume = 1.0;
        if (isRadeMode(freedvModeName))
            emit sendToRadeRx(pkt);
        else
            emit sendToFreeDVRx(pkt);
        return;
    }

    // Fan out to the Dire Wolf demod.  The LAN path feeds packet via the
    // audioConverter (onRxConverted); USB is already PCM Int16 at
    // rigSampleRate, so send it straight in.
    if (packetEnabled) {
        audioPacket pkt;
        pkt.data = data;
        pkt.time = QTime::currentTime();
        pkt.seq = audioSeq;
        pkt.sent = 0;
        pkt.volume = 1.0;
        emit sendToPacketRx(pkt);
    }

    if (audioClients.isEmpty()) return;
    if (nnrRx(data)) return;                // sent when the noise reduction hands it back
    sendRxPcmToClients(data);
}

// ============================================================
// --on-demand: hold the rig only while a browser is connected
// ============================================================
// The rig is opened when the first browser arrives and closed once the last
// one has been gone for onDemandIdleSec_. The grace period covers a page
// reload or a dropped Wi-Fi link, which reconnect within seconds. Only the
// browser WebSocket counts: the REST API and rigctld neither open the
// session nor hold it open.

QString webServer::clientLabel(QWebSocket *c) const
{
    if (!c) return QString();
    const QString user = wsUser.value(c);
    if (user == QLatin1String(webAuth::kGuest)) return QStringLiteral("guest");
    if (!user.isEmpty()) return user;
    QString addr = c->peerAddress().toString();
    if (addr.startsWith("::ffff:")) addr = addr.mid(7);
    return addr;
}

// Who is transmitting, for every browser: the page shows "TX: <who>" and
// holds its PTT while another browser has the radio.
bool webServer::nnrForThisRig() const
{
    return rigCaps && rigCaps->manufacturer != manufFlexRadio;
}

// Punch list 103: on a Flex the noise reduction runs in the radio's RX DSP,
// on the radio's audio alone. With a remote receiver or the vote heard it
// moves here, after the vote, with the Flex's own settings: every receiver
// is denoised alike, and the voter compares the radio's plain audio - NNR
// silencing its hiss between words had the vote pick an SDR in the gaps.
bool webServer::nnrFlexRemote() const
{
    return rigCaps && rigCaps->manufacturer == manufFlexRadio && remoteRxActive();
}

// While the noise reduction runs here, the Flex reports its own as idle:
// the page is shown this one's.
void webServer::flexNnrShown(QJsonObject &o) const
{
    if (!flexNnrRemote_) return;
    o["nnrActive"] = nnrActive_;
    o["nnrDelayMs"] = nnrActive_ ? nnrDelayMs_ : 0;
    o["nnrModelInUse"] = nnrActive_ && nnrCfg_.kind == rxNrConfig::NNR ? nnrModelInUse_ : nnrCfg_.model;
    o["nnrStepDown"] = nnrStepped_;
    o["nnrOnNr2"] = nnrOnNr2_;
}

void webServer::updateFlexNnrRemote()
{
    const bool on = nnrFlexRemote();
    if (on == flexNnrRemote_) return;
    flexNnrRemote_ = on;
    emit flexNnrRemote(on);
    if (on && nnrCfgLoaded_) nnrAdoptFlex(flexDspJson_);
    if (rigCaps && rigCaps->manufacturer == manufFlexRadio)
        qCInfo(logWebServer).noquote() << (on ? "Remote RX: the Flex's noise reduction runs after the vote / remote receiver"
                                              : "Remote RX: the Flex's noise reduction back on the radio's audio");
}

// The settings: this radio's saved ones, or on a Flex the radio's own (its
// flexDsp state, the same keys; not saved - the Flex owns them).
void webServer::nnrEnsureCfg()
{
    if (nnrCfgLoaded_) return;
    nnrCfgLoaded_ = true;
    nnrCfg_ = rxNrConfig();
    nnrCfg_.load();
    if (!(rigCaps && rigCaps->manufacturer == manufFlexRadio) || !nnrAdoptFlex(flexDspJson_)) nnrApplyCfg();
}

bool webServer::nnrAdoptFlex(const QJsonObject &state)
{
    rxNrConfig c = nnrCfg_;
    for (auto it = state.begin(); it != state.end(); ++it) {
        if (!rxNrConfig::isKey(it.key())) continue;
        const QJsonValue v = it.value();
        if (v.isBool()) c.set(it.key(), v.toBool() ? 1 : 0);
        else if (v.isDouble()) c.set(it.key(), v.toInt());
    }
    QJsonObject a, b;
    nnrCfg_.toJson(a);
    c.toJson(b);
    if (a == b) return false;
    nnrCfg_ = c;
    nnrApplyCfg();
    return true;
}

void webServer::nnrApplyCfg()
{
    if (!nnrDsp_) return;                   // nnrEnsureDsp gives it the settings
    QMetaObject::invokeMethod(nnrDsp_, [w = nnrDsp_, st = nnrCfg_]() { w->applySettings(st); }, Qt::QueuedConnection);
}

void webServer::nnrEnsureDsp()
{
    if (nnrDsp_) return;
    nnrThread_ = new QThread(this);
    nnrThread_->setObjectName("rxnr");
    nnrDsp_ = new flexRxDsp(QByteArray());
    nnrDsp_->setLogTag(QStringLiteral("Receive NR"));
    nnrDsp_->applySettings(nnrCfg_);
    nnrDsp_->moveToThread(nnrThread_);
    connect(nnrThread_, &QThread::finished, nnrDsp_, &QObject::deleteLater);
    connect(nnrDsp_, &flexRxDsp::audio, this, &webServer::onNnrAudio, Qt::QueuedConnection);
    connect(nnrDsp_, &flexRxDsp::nnrGain, this, [this](float gain, bool active) {
        if (nnrActive_) onFlexNnrGain(gain, active);
    }, Qt::QueuedConnection);
    connect(nnrDsp_, &flexRxDsp::nnrState, this, [this](bool active, int model, int delayMs, bool stepped, bool onNr2) {
        const bool wasActive = nnrActive_;
        nnrActive_ = active;
        nnrModelInUse_ = model;
        nnrDelayMs_ = delayMs;
        nnrStepped_ = stepped;
        nnrOnNr2_ = onNr2;
        nnrStateChanged();
        if (wasActive && !active) onFlexNnrGain(1.0f, false);
    }, Qt::QueuedConnection);
    connect(nnrDsp_, &flexRxDsp::nnrFailed, this, [this](int) {
        // It could not start at this rate: off, and the page is told. A
        // Flex's own setting is the radio's; it is only not run here.
        if (nnrForThisRig()) {
            nnrCfg_.on = 0;
            nnrCfg_.save();
            nnrApplyCfg();
        }
        nnrStateChanged();
    }, Qt::QueuedConnection);
    nnrThread_->start(QThread::HighPriority);
}

QJsonObject webServer::nnrStateJson()
{
    nnrEnsureCfg();
    QJsonObject o;
    nnrCfg_.toJson(o);
    o["nnrModelInUse"] = nnrActive_ && nnrCfg_.kind == rxNrConfig::NNR ? nnrModelInUse_ : nnrCfg_.model;
    o["nnrActive"] = nnrActive_;
    o["nnrDelayMs"] = nnrActive_ ? nnrDelayMs_ : 0;
    o["nnrStepDown"] = nnrStepped_;
    o["nnrOnNr2"] = nnrOnNr2_;
    o["type"] = "nnrState";
    return o;
}

// The reducer went on or off, or stepped down / up: the page is told - on a
// Flex inside its flexDsp state, which the panel reads.
void webServer::nnrStateChanged()
{
    if (nnrFlexRemote()) {
        if (flexDspJson_.isEmpty()) return;
        QJsonObject d = flexDspJson_;
        flexNnrShown(d);
        d["type"] = "flexDsp";
        sendJsonToAll(d);
    } else if (nnrForThisRig()) {
        sendJsonToAll(nnrStateJson());
    }
}

// NNR on the RX audio of a radio other than the Flex, as flexCommander does
// for the Flex: voice modes only (SSB, AM), never while transmitting (the
// stream then carries the monitor of our own signal, which TX LISTEN ON-AIR
// relays as sent). Browser listeners hear it; the packet modem does not.
// True: the block went to the worker and is sent when it comes back.
bool webServer::nnrRx(const QByteArray &pcm)
{
    // Blocks still in the worker: this one follows them, whatever the
    // settings now (the order of the audio is kept).
    if (nnrInFlight_ == 0) {
        if (!nnrForThisRig() && !nnrFlexRemote()) return false;
        nnrEnsureCfg();
        if (!nnrCfg_.on && !nnrActive_) return false;
    }
    nnrEnsureDsp();
    const int rate = int(rigSampleRate);
    // Voice: SSB and every AM, synchronous AM too (the Flex's SAM is
    // modeS_AMD; its own NNR counts it, this one left it waiting).
    const bool voice = nnrModeKind_ == int(modeLSB) || nnrModeKind_ == int(modeUSB) || nnrModeKind_ == int(modeAM)
                       || nnrModeKind_ == int(modeS_AMD) || nnrModeKind_ == int(modeS_AML) || nnrModeKind_ == int(modeS_AMU)
                       || nnrModeKind_ == int(modeAMN);
    const bool wanted = nnrCfg_.on && voice && !nnrTx_ && rxNr::rateOk(nnrCfg_.kind, rate);
    const int n = pcm.size() / 2;
    QVector<float> v(n);
    const qint16 *s = reinterpret_cast<const qint16 *>(pcm.constData());
    for (int i = 0; i < n; ++i) v[i] = qFromLittleEndian<qint16>(s[i]) / 32768.0f;
    ++nnrInFlight_;
    QMetaObject::invokeMethod(nnrDsp_, [w = nnrDsp_, v, rate, wanted, at = QDateTime::currentMSecsSinceEpoch(),
                                        seq = nnrSeq_++]() { w->process(v, rate, wanted, at, seq); },
                              Qt::QueuedConnection);
    return true;
}

// A block back from the noise reduction thread: out to the browsers.
void webServer::onNnrAudio(const audioPacket &pkt)
{
    if (nnrInFlight_ > 0) --nnrInFlight_;
    if (!audioClients.isEmpty()) sendRxPcmToClients(pkt.data);
}

// Binary format: [0x02][0x00][seq_u16LE][rateDiv_u16LE][PCM_Int16LE...]
// rateDiv = sampleRate / 1000 (e.g. 48 for 48kHz)
void webServer::sendRxPcmToClients(const QByteArray &pcm)
{
    // A gap or a run of digital silence in what goes to the browsers, when
    // not transmitting: logged (at most every 10 s), so a gap in a
    // recording can be placed on this side or on the network's.
    {
        const bool tx = remoteTxNow();
        if (rxSendClock_.isValid()) {
            const qint64 gap = rxSendClock_.elapsed();
            if (gap > 400 && !tx && voteActive() && rxSendClock_.msecsSinceReference() - rxSendGapLoggedAt_ > 10000) {
                rxSendGapLoggedAt_ = rxSendClock_.msecsSinceReference();
                qCInfo(logWebServer).noquote() << QStringLiteral("Web: no RX audio went to the browsers for %1 ms").arg(gap);
            }
        }
        rxSendClock_.start();
        const int16_t *s = reinterpret_cast<const int16_t *>(pcm.constData());
        const int n = pcm.size() / 2;
        bool zero = n > 0;
        for (int i = 0; i < n && zero; ++i) zero = s[i] == 0;
        if (zero && !tx && remoteAf_ != 0) {          // (AF 0 is meant to be silent)
            rxZeroSamples_ += n;
        } else {
            const qint64 ms = rigSampleRate ? rxZeroSamples_ * 1000 / qint64(rigSampleRate) : 0;
            // (Not what MUTE ON TX holds after a transmission.)
            const bool txTail = remoteTxAt_ && QDateTime::currentMSecsSinceEpoch() - remoteTxAt_ < remoteMuteTailMs() + ms + 100;
            if (ms >= 300 && voteActive() && !txTail)
                qCInfo(logWebServer).noquote() << QStringLiteral("Web: the RX audio sent to the browsers was digital silence for %1 ms (the vote's own output: %2)")
                                                      .arg(ms).arg(voteOutZeroPeakMs_ >= ms / 2 ? QStringLiteral("silent too") : QStringLiteral("not silent - the silence came after it"));
            voteOutZeroPeakMs_ = 0;
            rxZeroSamples_ = 0;
        }
    }
    const quint16 rateDiv = static_cast<quint16>(rigSampleRate / 1000);
    const int headerSize = 6;
    QByteArray msg;
    msg.resize(headerSize + pcm.size());
    msg[0] = 0x02;  // msgType: RX audio
    msg[1] = 0x00;  // reserved
    const quint16 seq = audioSeq++;
    memcpy(msg.data() + 2, &seq, 2);
    memcpy(msg.data() + 4, &rateDiv, 2);
    memcpy(msg.data() + headerSize, pcm.constData(), pcm.size());
    sendBinaryToAudioClients(msg);
}

void webServer::scheduleClientsBroadcast()
{
    if (!clientsTimer) {
        clientsTimer = new QTimer(this);
        clientsTimer->setSingleShot(true);
        clientsTimer->setInterval(250);
        connect(clientsTimer, &QTimer::timeout, this, &webServer::broadcastClients);
    }
    if (!clientsTimer->isActive()) clientsTimer->start();
}

// One entry per browser: its user (or "guest", or its address when login
// is off), whether it is this browser, holds TX, talks, has audio on. A
// guest is never shown another browser's address.
void webServer::broadcastClients()
{
    {
        QStringList names;
        int guests = 0;
        for (QWebSocket *c : wsClients) {
            if (isAnonGuest(c)) { guests++; continue; }
            const QString user = wsUser.value(c);
            names << (user.isEmpty() ? clientLabel(c) : user) + (c == pttClient ? QStringLiteral(" (TX)")
                                                                   : isAmpOnly(c) ? QStringLiteral(" (amp)") : QString());
        }
        if (guests) names << QString("%1 guest%2").arg(guests).arg(guests > 1 ? "s" : "");
        QMutexLocker l(&browserNamesMutex_);
        browserNames_ = names.join(QStringLiteral(", "));
    }
    for (QWebSocket *to : wsClients) {
        if (isAmpOnly(to)) continue;   // punch list 89: the amp page has no browser list
        const bool toGuest = isAnonGuest(to);
        QJsonArray list;
        for (QWebSocket *c : wsClients) {
            QJsonObject e;
            const QString user = wsUser.value(c);
            const bool guest = isAnonGuest(c);
            e["listener"] = !guest && isGuest(c);
            e["name"] = guest ? QStringLiteral("guest")
                      : !user.isEmpty() ? user
                      : toGuest ? QStringLiteral("browser") : clientLabel(c);
            e["guest"] = guest;
            e["you"] = c == to;
            e["tx"] = c == pttClient;
            e["amp"] = isAmpOnly(c);   // punch list 89: on the amplifier page only
            e["standby"] = standby_.contains(c);   // on the start screen, not using the radio
            e["talk"] = talkLastMs.contains(c);
            e["audio"] = audioClients.contains(c);
            list.append(e);
        }
        QJsonObject o;
        o["type"] = "clients";
        o["list"] = list;
        sendJsonTo(to, o);
    }
}

void webServer::broadcastTxState()
{
    scheduleClientsBroadcast();
    for (QWebSocket *c : wsClients) {
        QJsonObject st;
        st["type"] = "txState";
        st["on"] = pttClient != nullptr;
        st["by"] = clientLabel(pttClient);
        st["mine"] = holdsTx(c);
        sendJsonTo(c, st);
    }
}

// ─── Time ────────────────────────────────────────────────────────────────
// SNTP (RFC 4330) against pool.ntp.org every 15 minutes: the offset makes
// FT8/JS8 slots right even when this computer's clock drifts. A failed
// query keeps the last good offset (or none).

void webServer::startNtp()
{
    const QString env = qEnvironmentVariable("WFWEB_NTP_SERVER");
    if (!env.isEmpty()) ntpServer = env;
    if (ntpServer.compare("off", Qt::CaseInsensitive) == 0) return;
    ntpSocket = new QUdpSocket(this);
    ntpSocket->bind(QHostAddress(QHostAddress::AnyIPv4), 0);
    connect(ntpSocket, &QUdpSocket::readyRead, this, &webServer::ntpReadyRead);
    ntpTimer = new QTimer(this);
    ntpTimer->setInterval(15 * 60 * 1000);
    connect(ntpTimer, &QTimer::timeout, this, &webServer::ntpQuery);
    ntpTimer->start();
    QTimer::singleShot(2000, this, &webServer::ntpQuery);
}

void webServer::ntpQuery()
{
    if (!ntpSocket) return;
    QHostInfo::lookupHost(ntpServer, this, [this](const QHostInfo &info) {
        if (!ntpSocket) return;
        QHostAddress addr;
        for (const QHostAddress &a : info.addresses())
            if (a.protocol() == QAbstractSocket::IPv4Protocol) { addr = a; break; }
        if (addr.isNull()) {
            qWarning() << "Time: cannot resolve NTP server" << ntpServer;
            return;
        }
        QByteArray pkt(48, 0);
        pkt[0] = char(0x1B);            // LI 0, version 3, client
        ntpSentMs = QDateTime::currentMSecsSinceEpoch();
        ntpSocket->writeDatagram(pkt, addr, 123);
    });
}

void webServer::ntpReadyRead()
{
    while (ntpSocket && ntpSocket->hasPendingDatagrams()) {
        QByteArray d;
        d.resize(int(ntpSocket->pendingDatagramSize()));
        ntpSocket->readDatagram(d.data(), d.size());
        const qint64 t4 = QDateTime::currentMSecsSinceEpoch();
        if (d.size() < 48 || ntpSentMs == 0) continue;
        auto ts = [&d](int off) {
            const quint32 sec = qFromBigEndian<quint32>(reinterpret_cast<const uchar*>(d.constData()) + off);
            const quint32 frac = qFromBigEndian<quint32>(reinterpret_cast<const uchar*>(d.constData()) + off + 4);
            return (qint64(sec) - 2208988800LL) * 1000 + qint64((quint64(frac) * 1000) >> 32);
        };
        const qint64 t2 = ts(32), t3 = ts(40);
        if (t3 <= 0) continue;
        const qint64 rtt = (t4 - ntpSentMs) - (t3 - t2);
        if (rtt < 0 || rtt > 2000) continue;
        ntpOffsetMs = ((t2 - ntpSentMs) + (t3 - t4)) / 2;
        ntpOk = true;
        ntpSentMs = 0;
        qInfo().noquote() << QString("Time: this computer's clock is %1 ms %2 NTP (%3, round trip %4 ms)")
            .arg(qAbs(ntpOffsetMs)).arg(ntpOffsetMs > 0 ? "behind" : "ahead of").arg(ntpServer).arg(rtt);
        QJsonObject o = timeStatusJson();
        o["type"] = "timeStatus";
        sendJsonToAll(o);
    }
}

QJsonObject webServer::timeStatusJson() const
{
    QJsonObject o;
    o["ntpOk"] = ntpOk;
    o["ntpOffsetMs"] = double(ntpOffsetMs);
    o["ntpServer"] = ntpServer;
    return o;
}

void webServer::setRestLan(bool lan)
{
    restLan = lan;
}

void webServer::setGuestView(bool on)
{
    guestView_ = on;
    if (on) {
        qInfo() << "Web: guest view-only is on (the login page offers \"View only\")";
    } else {
        // Turned off: guest sessions end, open guest browsers are closed.
        webAuth::endUserSessions(QLatin1String(webAuth::kGuest));
        const QList<QWebSocket *> clients = wsClients;
        for (QWebSocket *c : clients)
            if (isGuest(c))
                c->close(QWebSocketProtocol::CloseCodePolicyViolated, "guest view is off");
    }
}

void webServer::setGuestTune(bool on)
{
    guestTune_ = on;
    if (on) qInfo() << "Web: guests may tune (receive side only, no transmit) while no signed-in user is on";
}

bool webServer::operatorPresent() const
{
    for (QWebSocket *c : wsClients)   // the amp page (punch list 89) does not operate the radio
        if (!wsUser.value(c).isEmpty() && !isGuest(c) && !isAmpOnly(c)) return true;
    return false;
}

// A LISTENER (punch list 41) tunes whenever no operator is on; the anonymous
// guest only with --guest-tune.
bool webServer::guestMayTune(QWebSocket *c) const
{
    if (!isGuest(c) || operatorPresent()) return false;
    if (isAnonGuest(c)) return guestTune_ && guestView_;
    return true;
}

// LISTEN & TUNE (punch list 40): what a guest may change while it may tune -
// the receive side only. An allow-list: a command not named here (anything
// that transmits, keys, changes TX settings, the amplifier, the station, the
// log or the server) stays refused until it is classified.
bool webServer::guestTuneAllowed(const QString &cmd, const QJsonObject &obj)
{
    static const QSet<QString> rx = {
        "setFrequency", "setMode", "setFilter", "setFilterWidth", "setFilterShape", "setPBTInner",
        "setPBTOuter", "setBand", "selectVFO", "swapVFO", "equalizeVFO", "setSpan", "setScopeEdges",
        "setScopeMode", "setScopeRef", "setScopeSpeed", "setAGC", "setAttenuator", "setPreamp",
        "setAntenna", "setNoiseBlanker", "setNoiseReduction", "setAutoNotch", "setNnr", "setRfGain",
        "setSquelch", "setAfGain", "recallMemory", "setFreeDV", "setFreeDVMonitor", "packetEnable",
        "packetSetMode",
    };
    if (rx.contains(cmd)) return true;
    if (cmd == QLatin1String("flexMemory"))
        return obj.value("action").toString() == QLatin1String("apply");
    if (cmd == QLatin1String("flexDsp")) {
        static const QSet<QString> keys = {
            "rxAnt", "rxEqOn", "rxEqBand", "rxEqFlat", "apf", "apfLevel", "wnb", "wnbLevel", "nbLevel",
            "nrLevel", "anfLevel", "tnfEnabled", "panCenter", "panBandwidth", "panFree", "panRfGain",
            "filterLo", "filterHi", "band", "nnr", "nnrStrength", "nnrModel", "nnrAlpha", "nnrKnee",
            "nnrTau", "nnrMaxGain", "nnrAttack", "nnrRelease",
            "nrKind", "nr2Method", "nr2Npe", "nr2Ae", "nr2Max", "nr2Floor", "nr2Smooth", "nr2Qspp",
            "nr2Fill", "nr2FillLevel",
        };
        return keys.contains(obj.value("key").toString());
    }
    return false;
}

// The receive state a tuning guest may change, read from the cache (and the
// Flex's own state), so it can be put back exactly.
void webServer::takeGuestSnapshot()
{
    guestSnap_.clear();
    guestSnapFlex_.clear();
    if (!queue || !rigCaps) return;
    auto take = [this](funcs f, uchar rx = 0) {
        if (!rigCaps->commands.contains(f)) return;
        const cacheItem c = queue->getCache(f, rx);
        if (c.value.isValid()) guestSnap_.append({f, c.value, rx});
    };
    // Mode and frequency as the rest of the server reads and sets them.
    const vfoCommandType t = queue->getVfoCommand(vfoA, 0, true);
    const cacheItem mc = operatingModeCache(t), fc = operatingFreqCache(t);
    if (mc.value.isValid()) guestSnap_.append({t.modeFunc, mc.value, t.receiver});
    if (fc.value.isValid()) guestSnap_.append({t.freqFunc, fc.value, t.receiver});
    for (funcs f : {funcFilterWidth, funcPBTInner, funcPBTOuter, funcAGC, funcPreamp, funcAttenuator,
                    funcNoiseBlanker, funcNoiseReduction, funcAutoNotch, funcRfGain, funcSquelch,
                    funcAfGain, funcScopeSpan})
        take(f);
    if (flexDspJson_.isEmpty()) {
        take(funcAntenna);
    } else {
        const QJsonObject &d = flexDspJson_;
        const int ant = d.value("rxAntList").toArray().toVariantList().indexOf(d.value("rxAnt").toString());
        if (ant >= 0) guestSnapFlex_.append({QStringLiteral("rxAnt"), {0, ant}});
        const QJsonObject eq = d.value("rxEq").toObject();
        if (!eq.isEmpty()) {
            const QJsonArray b = eq.value("bands").toArray();
            for (int i = 0; i < b.size() && i < 8; ++i) guestSnapFlex_.append({QStringLiteral("rxEqBand"), {i, b.at(i).toInt()}});
            guestSnapFlex_.append({QStringLiteral("rxEqOn"), {0, eq.value("on").toVariant().toInt()}});
        }
        // JSON keeps on/off as booleans: toVariant().toInt() reads them as 0/1.
        auto num = [&d](const char *k) { return d.value(QLatin1String(k)).toVariant().toInt(); };
        for (const char *k : {"apf", "apfLevel", "wnb", "wnbLevel", "nbLevel", "nrLevel", "anfLevel",
                              "tnfEnabled", "nnr", "nnrStrength", "nnrModel", "nnrAlpha", "nnrKnee",
                              "nnrTau", "nnrMaxGain", "nnrAttack", "nnrRelease", "nrKind", "nr2Method",
                              "nr2Npe", "nr2Ae", "nr2Max", "nr2Floor", "nr2Smooth", "nr2Qspp", "nr2Fill",
                              "nr2FillLevel"}) {
            if (d.contains(QLatin1String(k))) guestSnapFlex_.append({QString::fromLatin1(k), {0, num(k)}});
        }
        if (d.contains("rfg")) guestSnapFlex_.append({QStringLiteral("panRfGain"), {0, num("rfg")}});
        // The receive filter after the mode (queued first): high, low, high again
        // so neither edge is clamped by the other's old value.
        if (d.contains("rxLo") && d.contains("rxHi")) {
            guestSnapFlex_.append({QStringLiteral("filterHi"), {0, num("rxHi")}});
            guestSnapFlex_.append({QStringLiteral("filterLo"), {0, num("rxLo")}});
            guestSnapFlex_.append({QStringLiteral("filterHi"), {0, num("rxHi")}});
        }
    }
    guestSnapFreeDV_ = freedvEnabled;
    guestSnapTaken_ = true;
    qInfo() << "Web: a guest is tuning; the radio's receive settings are saved to put back"
            << "(" << guestSnap_.size() + guestSnapFlex_.size() << "settings )";
}

void webServer::restoreGuestSnapshot(const char *why)
{
    if (!guestSnapTaken_) return;
    guestSnapTaken_ = false;
    // FreeDV the guest turned on goes off first (it may have forced the mode).
    if (freedvEnabled && !guestSnapFreeDV_) disableFreeDV();
    if (queue) {
        for (const GuestSnapItem &i : guestSnap_)
            queue->addUnique(priorityImmediate, queueItem(i.func, i.value, false, i.receiver));
    }
    // The Flex settings after the mode (queued above) has landed, so a mode
    // change does not reset the filter or levels just put back.
    const auto flex = guestSnapFlex_;
    QTimer::singleShot(500, this, [this, flex]() {
        for (const auto &k : flex) emit flexDspSet(k.first, k.second.first, k.second.second);
    });
    qInfo() << "Web: radio put back as it was before the guest tuned -" << why;
    guestSnap_.clear();
    guestSnapFlex_.clear();
}

// Each guest learns whether it may tune now (no signed-in user on).
void webServer::broadcastGuestMode()
{
    for (QWebSocket *c : wsClients) {
        if (!isGuest(c)) continue;
        if (isAnonGuest(c) && !guestTune_) continue;
        QJsonObject o;
        o["type"] = "guestMode";
        o["tune"] = guestMayTune(c);
        sendJsonTo(c, o);
    }
}

// What a guest may send: receive audio for itself, read-only requests. Every
// other command changes the radio, the amplifier, the station or the log.
bool webServer::guestAllowed(const QString &cmd)
{
    static const QSet<QString> ok = {
        QStringLiteral("enableAudio"), QStringLiteral("setAudioCodec"), QStringLiteral("getStatus"),
        QStringLiteral("timePing"), QStringLiteral("aprsRequestSnapshot"), QStringLiteral("termList"),
        QStringLiteral("termHistory"), QStringLiteral("getMemories"),
        QStringLiteral("wantRadio"),     // CLICK TO START: connects the radio as landing did before
        QStringLiteral("getYsf"),        // punch list 100: YSF state, read only
        QStringLiteral("getRemoteRx"),   // punch list 103: the receiver list, read only
        QStringLiteral("setTxListen"),   // OPERATOR / OFF only (see setTxListen)
        QStringLiteral("hb"),            // the page's "still here" (does nothing)
    };
    return ok.contains(cmd);
}

// ─── Web login ─────────────────────────────────────────────────────────────

QString webServer::requestUser(QTcpSocket *socket, const QByteArray &headers)
{
    Q_UNUSED(socket)
    const QString user = webAuth::sessionUser(webAuth::cookieToken(headers));
    if (user == QLatin1String(webAuth::kGuest) && !guestView_)
        return QString();
    return user;
}

// admin or operator: may send what changes something.
bool webServer::mayOperate(const QString &user)
{
    const QString r = webAuth::role(user);
    return r == QLatin1String("admin") || r == QLatin1String("operator");
}

// user: who signed in (HTTP Basic); empty where no login is asked for.
bool webServer::restAuthorized(QTcpSocket *socket, const QByteArray &headers, QString *user)
{
    if (!restLan || !webAuth::hasUsers())
        return true;   // 127.0.0.1-only, or no users at all
    const QHostAddress peer = socket->peerAddress();
    if (peer.isLoopback() || peer.toString() == "::ffff:127.0.0.1")
        return true;
    QByteArray cred;
    for (const QByteArray &line : headers.split('\n')) {
        const QByteArray l = line.trimmed();
        if (l.toLower().startsWith("authorization: basic "))
            cred = QByteArray::fromBase64(l.mid(21).trimmed());
    }
    const int colon = cred.indexOf(':');
    if (colon <= 0)
        return false;
    const QString address = peer.toString();
    if (auth.lockedOut(address))
        return false;
    const QString name = QString::fromUtf8(cred.left(colon));
    const bool suspended = webAuth::role(name) == QLatin1String("suspended");
    // The stored hash is in the key: a new password ends the remembered one.
    const QByteArray key = QCryptographicHash::hash(cred + '\n' + webAuth::passwordStamp(name).toUtf8(), QCryptographicHash::Sha256);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (user) *user = name;
    if (restBasicOk.value(key) > now)
        return !suspended;
    // PBKDF2 is slow on purpose; a script repeats the same credentials, so
    // a good pair is remembered for 10 minutes.
    if (webAuth::checkPassword(QString::fromUtf8(cred.left(colon)), QString::fromUtf8(cred.mid(colon + 1)))) {
        if (restBasicOk.size() > 100) restBasicOk.clear();
        restBasicOk.insert(key, now + 600000);
        auth.recordSuccess(address);
        return !suspended;
    }
    auth.recordFailure(address);
    qWarning().noquote() << "Web: wrong REST credentials from" << address;
    return false;
}

void webServer::sendRedirect(QTcpSocket *socket, const QByteArray &location, const QByteArray &extraHeader)
{
    QByteArray r = "HTTP/1.1 303 See Other\r\nLocation: " + location + "\r\n";
    if (!extraHeader.isEmpty())
        r += extraHeader + "\r\n";
    r += "Content-Length: 0\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n";
    socket->write(r);
    socket->flush();
    socket->disconnectFromHost();
}

void webServer::serveLoginPage(QTcpSocket *socket, int status, const QString &error, const QString &next)
{
    // Punch list 89: the one page sign-in may return to besides the radio's.
    const QString nextField = stationPage(next).isEmpty() ? QString()
        : QStringLiteral("<input type=\"hidden\" name=\"next\" value=\"%1\">").arg(stationPage(next));
    QString title = instanceName_.isEmpty() ? QStringLiteral("wfweb") : instanceName_;
    QString page = QStringLiteral(R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>%1 sign in</title>
<style>
:root{color-scheme:dark}
body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;
 background:#0f0f1a;color:#c8d8e8;font:15px system-ui,-apple-system,Segoe UI,sans-serif}
form{width:min(320px,calc(100vw - 32px));background:#121a26;border:1px solid #2a3a4d;border-radius:6px;padding:24px}
h1{margin:0 0 4px;font-size:20px;color:#e6f0fa}
p.sub{margin:0 0 18px;color:#8ea8c0;font-size:13px}
label{display:block;margin:12px 0 4px;font-size:13px;color:#8ea8c0}
input[type=text],input[type=password]{box-sizing:border-box;width:100%;padding:10px;border-radius:4px;
 border:1px solid #304050;background:#0b0b14;color:#e6f0fa;font-size:16px}
input:focus{outline:2px solid #00b4d8;outline-offset:1px}
.row{display:flex;align-items:center;gap:8px;margin-top:14px;font-size:14px}
button{margin-top:18px;width:100%;padding:11px;border:0;border-radius:4px;background:#00b4d8;color:#041019;
 font-weight:700;font-size:15px;cursor:pointer}
.err{margin-top:14px;padding:8px 10px;border-radius:4px;background:#3a1418;color:#ffb4b4;font-size:13px}
body{flex-direction:column;gap:12px}
form.guest{padding:14px 24px}
form.guest button{margin-top:0;background:#1d2b3a;color:#c8d8e8;border:1px solid #304050}
form.guest p.sub{margin:8px 0 0;text-align:center}
</style></head><body>
<form method="post" action="/login" autocomplete="on">
<h1>%1</h1><p class="sub">Sign in to use the radio</p>
<label for="u">User name</label><input id="u" name="user" type="text" autocomplete="username" autocapitalize="none" required autofocus>
<label for="p">Password</label><input id="p" name="password" type="password" autocomplete="current-password" required>
<label class="row"><input type="checkbox" name="remember" value="1" checked> Keep me signed in on this device</label>
<button type="submit">Sign in</button>%2%5
</form>%3%4</body></html>
)HTML");
    const QString err = error.isEmpty() ? QString() : QString("<div class=\"err\" role=\"alert\">%1</div>").arg(error.toHtmlEscaped());
    // Guest view-only (setGuestView): a second form, no password.
    const QString guest = !guestView_ ? QString() : QStringLiteral(
        "<form method=\"post\" action=\"/login\" class=\"guest\"><input type=\"hidden\" name=\"guest\" value=\"1\">%1"
        "<button type=\"submit\">View only (no password)</button>"
        "<p class=\"sub\">See and hear the radio; nothing can be changed or transmitted.</p></form>").arg(nextField);
    // Request access (punch list 41)
    const QString req = !allowRequests_ ? QString() : QStringLiteral(
        "<p class=\"sub\" style=\"margin:0\"><a href=\"/request\" style=\"color:#7fd3e6\">Request access</a>"
        " - the station owner approves each request</p>");
    page = page.arg(title.toHtmlEscaped(), err, guest, req, nextField);
    sendHttpResponse(socket, status, status == 200 ? "OK" : (status == 429 ? "Too Many Requests" : "Unauthorized"),
                     "text/html; charset=utf-8", page.toUtf8());
}

void webServer::handleLogin(QTcpSocket *socket, const QByteArray &body)
{
    QUrlQuery form(QString::fromUtf8(body).replace('+', ' '));
    const QString user = form.queryItemValue("user", QUrl::FullyDecoded).trimmed();
    const QString password = form.queryItemValue("password", QUrl::FullyDecoded);
    const bool remember = form.queryItemValue("remember") == "1";
    const QString next = stationPage(form.queryItemValue("next"));
    const QByteArray home = "/" + next.toLatin1();
    const QString address = socket->peerAddress().toString();
    int left = 0;
    if (auth.lockedOut(address, &left)) {
        serveLoginPage(socket, 429, QString("Too many wrong passwords from this address. Try again in %1 min.")
                                        .arg((left + 59) / 60), next);
        return;
    }
    if (form.queryItemValue("guest") == "1") {
        if (!guestView_) {
            serveLoginPage(socket, 401, "View only is not available on this server.", next);
            return;
        }
        qInfo().noquote() << "Web: guest (view only) from" << address;
        QByteArray cookie = webAuth::setCookieHeader(webAuth::createSession(QLatin1String(webAuth::kGuest), false), false);
        if (!sslEnabled) cookie.replace("; Secure", "");
        sendRedirect(socket, home, cookie);
        return;
    }
    if (!auth.beginAttempt(address)) {
        serveLoginPage(socket, 429, "Too many sign-ins from this address at once. Try again.", next);
        return;
    }
    // PBKDF2 off the web thread: audio keeps flowing to the other browsers.
    QPointer<QTcpSocket> sock(socket);
    QPointer<webServer> self(this);
    QThreadPool::globalInstance()->start([self, sock, user, password, remember, address, next, home]() {
        bool ok = webAuth::checkPassword(user, password);
        // Punch list 41: say why instead of "wrong password".
        const bool suspended = ok && webAuth::role(user) == QLatin1String("suspended");
        const bool pending = !ok && webAuth::checkRequestPassword(user, password);
        if (suspended) ok = false;
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, sock, user, remember, address, ok, suspended, pending, next, home]() {
            self->auth.endAttempt(address);
            if (suspended || pending) {
                qInfo().noquote() << "Web:" << user << (suspended ? "is suspended" : "is waiting for approval") << "- sign-in from" << address;
                if (sock) self->serveLoginPage(sock, 401, suspended
                    ? QStringLiteral("This account is suspended. Ask the station owner.")
                    : QStringLiteral("Your request is waiting for the station owner's approval."), next);
                return;
            }
            if (ok) {
                self->auth.recordSuccess(address);
                qInfo().noquote() << "Web:" << user << "signed in from" << address;
                QByteArray cookie = webAuth::setCookieHeader(webAuth::createSession(user, remember), remember);
                // Plain-HTTP fallback (no certificate): a Secure cookie would never come back.
                if (!self->sslEnabled) cookie.replace("; Secure", "");
                if (sock) self->sendRedirect(sock, home, cookie);
            } else {
                self->auth.recordFailure(address);
                qWarning().noquote() << "Web: failed sign-in" << (user.isEmpty() ? QString() : "as " + user) << "from" << address;
                int wait = 0;
                if (!sock) return;
                if (self->auth.lockedOut(address, &wait))
                    self->serveLoginPage(sock, 429, QString("Too many wrong passwords from this address. Try again in %1 min.").arg((wait + 59) / 60), next);
                else
                    self->serveLoginPage(sock, 401, "Wrong user name or password.", next);
            }
        }, Qt::QueuedConnection);
    });
}

// ─── Request access, roles, notification (punch list 41) ──────────────────

void webServer::setAccessConfig(const QVariantMap &cfg)
{
    allowRequests_ = cfg.value("allowRequests").toBool();
    stationRules_ = cfg.value("stationRules").toString();
    ntfyServer_ = cfg.value("ntfyServer").toString().trimmed();
    if (ntfyServer_.isEmpty()) ntfyServer_ = QStringLiteral("https://ntfy.sh");
    while (ntfyServer_.endsWith('/')) ntfyServer_.chop(1);
    ntfyTopic_ = cfg.value("ntfyTopic").toString().trimmed();
    if (!lookup_) {
        lookup_ = new callLookup(this);
        connect(lookup_, &callLookup::looked, this, &webServer::onLookedUp);
    }
    QString dir = qEnvironmentVariable("WFWEB_CONFIG_DIR");
    if (dir.isEmpty()) dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    lookup_->configure(dir, cfg.value("hamqthUser").toString(), cfg.value("hamqthPassword").toString(),
                       cfg.value("qrzUser").toString(), cfg.value("qrzPassword").toString());
    if (allowRequests_)
        qInfo().noquote() << "Web: the sign-in page offers \"Request access\""
                          << (ntfyTopic_.isEmpty() ? QString("(no ntfy topic set)") : "- new requests push to " + ntfyServer_ + "/<topic>");
}

void webServer::serveRequestPage(QTcpSocket *socket, int status, const QString &error, bool sent)
{
    const QString title = instanceName_.isEmpty() ? QStringLiteral("wfweb") : instanceName_;
    QString page = QStringLiteral(R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>%1 request access</title>
<style>
:root{color-scheme:dark}
body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;
 background:#0f0f1a;color:#c8d8e8;font:15px system-ui,-apple-system,Segoe UI,sans-serif}
form,div.box{width:min(380px,calc(100vw - 32px));background:#121a26;border:1px solid #2a3a4d;border-radius:6px;padding:24px;margin:16px 0}
h1{margin:0 0 4px;font-size:20px;color:#e6f0fa}
p.sub{margin:0 0 14px;color:#8ea8c0;font-size:13px}
label{display:block;margin:12px 0 4px;font-size:13px;color:#8ea8c0}
input[type=text],input[type=password],input[type=email],textarea{box-sizing:border-box;width:100%;padding:10px;border-radius:4px;
 border:1px solid #304050;background:#0b0b14;color:#e6f0fa;font-size:16px;font-family:inherit}
textarea{min-height:70px}
input:focus,textarea:focus{outline:2px solid #00b4d8;outline-offset:1px}
.rules{margin-top:14px;padding:10px;border:1px solid #2a3a4d;border-radius:4px;background:#0b0b14;font-size:13px;white-space:pre-wrap;max-height:180px;overflow:auto}
.row{display:flex;align-items:flex-start;gap:8px;margin-top:12px;font-size:14px}
button{margin-top:18px;width:100%;padding:11px;border:0;border-radius:4px;background:#00b4d8;color:#041019;font-weight:700;font-size:15px;cursor:pointer}
.err{margin-top:14px;padding:8px 10px;border-radius:4px;background:#3a1418;color:#ffb4b4;font-size:13px}
a{color:#7fd3e6}
</style></head><body>%2</body></html>
)HTML");
    QString inner;
    if (sent) {
        inner = QStringLiteral("<div class=\"box\" role=\"status\"><h1>Request sent</h1><p class=\"sub\">The station owner has been told. "
                               "Once your request is approved, sign in with your callsign and the password you chose.</p>"
                               "<a href=\"/login\">Back to sign in</a></div>");
    } else {
        const QString err = error.isEmpty() ? QString() : QString("<div class=\"err\" role=\"alert\">%1</div>").arg(error.toHtmlEscaped());
        const QString rules = stationRules_.trimmed().isEmpty()
            ? QStringLiteral("Transmit only within your licence, identify as required, and follow the station owner's instructions.")
            : stationRules_.trimmed();
        inner = QString(R"HTML(<form method="post" action="/request" autocomplete="on">
<h1>%1</h1><p class="sub">Request access. The station owner approves each request; you start as a listener.</p>
<label for="c">Callsign (your user name)</label><input id="c" name="call" type="text" autocapitalize="characters" maxlength="8" required autofocus>
<label for="n">Name</label><input id="n" name="name" type="text" autocomplete="name" maxlength="100" required>
<label for="e">Email (optional)</label><input id="e" name="email" type="email" autocomplete="email" maxlength="100">
<label for="p">Password (at least 8 characters)</label><input id="p" name="password" type="password" autocomplete="new-password" minlength="8" required>
<label for="t">Note to the station owner (optional)</label><textarea id="t" name="note" maxlength="500"></textarea>
<div class="rules">%2</div>
<label class="row"><input type="checkbox" name="rules" value="1" required> I agree to the station rules</label>
<button type="submit">Send request</button>%3
<p class="sub" style="margin:14px 0 0"><a href="/login">Back to sign in</a></p>
</form>)HTML").arg(title.toHtmlEscaped(), rules.toHtmlEscaped(), err);
    }
    page = page.arg(title.toHtmlEscaped(), inner);
    sendHttpResponse(socket, status, status == 200 ? "OK" : (status == 429 ? "Too Many Requests" : "Bad Request"),
                     "text/html; charset=utf-8", page.toUtf8());
}

void webServer::handleAccessRequest(QTcpSocket *socket, const QByteArray &body)
{
    QUrlQuery form(QString::fromUtf8(body).replace('+', ' '));
    auto val = [&form](const char *k) { return form.queryItemValue(QLatin1String(k), QUrl::FullyDecoded).trimmed(); };
    const QString call = val("call").toUpper();
    const QString password = form.queryItemValue("password", QUrl::FullyDecoded);
    const QString address = socket->peerAddress().toString();
    // Three requests per address per hour.
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (requestTimes_.size() > 10000 && !requestTimes_.contains(address)) requestTimes_.clear();
    QList<qint64> &times = requestTimes_[address];
    times.erase(std::remove_if(times.begin(), times.end(), [now](qint64 t) { return now - t > 3600000; }), times.end());
    if (times.size() >= 3) {
        serveRequestPage(socket, 429, "Too many requests from this address. Try again later.");
        return;
    }
    if (val("rules") != QLatin1String("1")) {
        serveRequestPage(socket, 400, "Please agree to the station rules.");
        return;
    }
    if (val("name").isEmpty()) {
        serveRequestPage(socket, 400, "Please give your name.");
        return;
    }
    times << now;
    QJsonObject info;
    info["name"] = val("name");
    info["email"] = val("email");
    info["note"] = val("note");
    info["address"] = address;
    // PBKDF2 off the web thread.
    QPointer<QTcpSocket> sock(socket);
    QPointer<webServer> self(this);
    QThreadPool::globalInstance()->start([self, sock, call, info, password]() {
        QString error;
        const bool ok = webAuth::addRequest(call, info, password, &error);
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, sock, call, ok, error, info]() {
            if (!ok) {
                if (sock) self->serveRequestPage(sock, 400, error);
                return;
            }
            qInfo().noquote() << "Web: access requested by" << call << "(" << info.value("name").toString() << ") from"
                              << info.value("address").toString();
            if (sock) self->serveRequestPage(sock, 200, QString(), true);
            self->sendAccessRequests();
            // The push waits for the lookup (at most 15 s).
            if (self->lookup_) {
                self->lookup_->lookup(call);
                QPointer<webServer> s2(self);
                QTimer::singleShot(15000, self.data(), [s2, call]() {
                    if (s2 && !webAuth::request(call).isEmpty() && !webAuth::request(call).contains("lookup"))
                        s2->notifyNewRequest(call);
                });
            } else {
                self->notifyNewRequest(call);
            }
        }, Qt::QueuedConnection);
    });
}

void webServer::onLookedUp(const QString &call, const QJsonObject &result)
{
    if (webAuth::request(call).isEmpty()) return;
    const bool first = !webAuth::request(call).contains("lookup");
    webAuth::setRequestLookup(call, result);
    qInfo().noquote() << "Web: lookup" << call << result.value("source").toString()
                      << (result.value("found").toBool() ? result.value("name").toString() + " " + result.value("qual").toString()
                                                          : "not found " + result.value("error").toString());
    if (first) notifyNewRequest(call);
    sendAccessRequests();
}

// ntfy: a plain HTTPS POST to <server>/<topic>; the admin's phone app
// subscribes to the topic (keep it private: anyone who knows it can read it).
void webServer::notifyNewRequest(const QString &call)
{
    if (ntfyTopic_.isEmpty()) return;
    const QJsonObject r = webAuth::request(call);
    const QJsonObject lk = r.value("lookup").toObject();
    QString line = call + " requests access";
    if (!r.value("name").toString().isEmpty()) line += " - " + r.value("name").toString();
    if (lk.value("found").toBool()) {
        line += "\n" + lk.value("source").toString() + ": " + lk.value("name").toString();
        if (!lk.value("qual").toString().isEmpty()) line += ", " + lk.value("qual").toString();
        if (!lk.value("class").toString().isEmpty()) line += ", class " + lk.value("class").toString();
        const QString where = QStringList({lk.value("city").toString(), lk.value("region").toString(), lk.value("country").toString()})
                                  .filter(QRegularExpression("\\S")).join(", ");
        if (!where.isEmpty()) line += " (" + where + ")";
    } else if (!lk.isEmpty()) {
        line += "\nLookup: not found";
    }
    if (!r.value("note").toString().isEmpty()) line += "\n\"" + r.value("note").toString() + "\"";
    if (!notifyNam_) notifyNam_ = new QNetworkAccessManager(this);
    QNetworkRequest req(QUrl(ntfyServer_ + "/" + QString::fromLatin1(QUrl::toPercentEncoding(ntfyTopic_))));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "text/plain; charset=utf-8");
    const QString title = (instanceName_.isEmpty() ? QStringLiteral("FlexWeb") : instanceName_) + ": access request";
    req.setRawHeader("Title", title.toUtf8());
    req.setRawHeader("Tags", "radio");
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    req.setTransferTimeout(20000);
#endif
    QNetworkReply *reply = notifyNam_->post(req, line.toUtf8());
    connect(reply, &QNetworkReply::finished, this, [reply, call]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError)
            qWarning().noquote() << "Web: ntfy push for" << call << "failed:" << reply->errorString();
        else
            qInfo().noquote() << "Web: ntfy push sent for" << call;
    });
}

void webServer::sendAccessRequests(QWebSocket *to)
{
    QJsonObject o;
    o["type"] = "accessRequests";
    o["count"] = webAuth::requestCount();
    const QList<QWebSocket *> targets = to ? QList<QWebSocket *>{to} : wsClients;
    for (QWebSocket *c : targets)
        if (isAdmin(c)) sendJsonTo(c, o);
}

// FUNC > USERS, admins only.
void webServer::handleUserAdmin(QWebSocket *client, const QString &type, const QJsonObject &cmd)
{
    QJsonObject r;
    r["type"] = "usersResult";
    r["cmd"] = type;
    if (!isAdmin(client) || !webAuth::hasUsers()) {
        r["ok"] = false;
        r["error"] = "Only the station's admin can manage users.";
        sendJsonTo(client, r);
        return;
    }
    const QString me = wsUser.value(client);
    const QString name = cmd.value("name").toString();
    const QString role = cmd.value("role").toString();
    bool ok = true;
    QString error;
    if (type == "usersList") {
        // answered below
    } else if (type == "userApprove") {
        const QString want = role.isEmpty() ? QStringLiteral("listener") : role;
        ok = webAuth::approveRequest(name, want);
        if (!ok) error = "Could not approve " + name + ".";
        else qInfo().noquote() << "Web:" << me << "approved" << name << "as" << want;
    } else if (type == "userReject") {
        ok = webAuth::rejectRequest(name);
        if (ok) qInfo().noquote() << "Web:" << me << "rejected the request from" << name;
    } else if (type == "userSetRole") {
        if (name == me && role != QLatin1String("admin")) { ok = false; error = "You cannot change your own role."; }
        else if (webAuth::role(name) == QLatin1String("admin") && role != QLatin1String("admin") && webAuth::adminCount() <= 1) {
            ok = false; error = "The last admin cannot be demoted.";
        } else {
            ok = webAuth::setRole(name, role);
            if (ok) { qInfo().noquote() << "Web:" << me << "set" << name << "to" << role; applyRoleChange(name); }
        }
    } else if (type == "userRemove") {
        if (name == me) { ok = false; error = "You cannot remove yourself."; }
        else if (webAuth::role(name) == QLatin1String("admin") && webAuth::adminCount() <= 1) { ok = false; error = "The last admin cannot be removed."; }
        else {
            ok = webAuth::removeUser(name);
            if (ok) { qInfo().noquote() << "Web:" << me << "removed user" << name; applyRoleChange(name); }
        }
    }
    if (!ok && error.isEmpty()) error = "That did not work.";
    QJsonArray users;
    for (const QString &u : webAuth::users()) {
        QJsonObject e;
        e["name"] = u;
        e["role"] = webAuth::role(u);
        e["you"] = u == me;
        bool on = false;
        for (QWebSocket *c : wsClients) if (wsUser.value(c) == u) on = true;
        e["online"] = on;
        users.append(e);
    }
    r["ok"] = ok;
    if (!error.isEmpty()) r["error"] = error;
    r["users"] = users;
    r["requests"] = webAuth::requests();
    sendJsonTo(client, r);
    if (type != "usersList") sendAccessRequests();
}

// FUNC > SERVER. {action: log | upgrade | back, password}: signed in as an
// admin is not enough, the password is asked for every time.
void webServer::handleServerAction(QTcpSocket *socket, const QString &user, const QByteArray &body)
{
    const QJsonObject o = QJsonDocument::fromJson(body).object();
    const QString action = o["action"].toString(), password = o["password"].toString();
    const QString address = socket->peerAddress().toString();
    auto no = [this](QTcpSocket *s, int code, const QString &why) { sendRestResponse(s, code, QJsonObject{{"error", why}}); };
    if (!webAuth::hasUsers()) { no(socket, 403, "Add a web user with a password first."); return; }
    if (webAuth::role(user) != QLatin1String("admin")) { no(socket, 403, "Only an administrator can do this."); return; }
    if (action != "log" && action != "upgrade" && action != "back") { no(socket, 400, "bad request"); return; }
    int left = 0;
    if (!auth.beginAttempt(address, &left)) {
        no(socket, 429, left > 0 ? QString("Too many wrong passwords. Try again in %1 min.").arg((left + 59) / 60)
                                 : QStringLiteral("Too many tries at once. Try again."));
        return;
    }
    QPointer<QTcpSocket> sock(socket);
    QPointer<webServer> self(this);
    const QString logPath = qApp->property("logFile").toString();
    QThreadPool::globalInstance()->start([self, sock, user, action, password, address, logPath, no]() {
        const bool ok = webAuth::checkPassword(user, password);
        QByteArray zip;
        if (ok && action == "log") {
            // The end of each file: a server that runs for weeks writes long logs.
            constexpr qint64 kMost = 100LL << 20;
            QList<QPair<QByteArray, QByteArray>> files;
            const QStringList paths{logPath, logPath + ".1"};
            for (const QString &p : paths) {
                QFile f(p);
                if (p.isEmpty() || !f.open(QFile::ReadOnly)) continue;
                if (f.size() > kMost) f.seek(f.size() - kMost);
                files.append({files.isEmpty() ? QByteArray("wfweb-server.log") : QByteArray("wfweb-server-previous.log"), f.read(kMost)});
            }
            if (!files.isEmpty()) zip = ZipWriter::pack(files, QDateTime::currentDateTime());
        }
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, sock, user, action, address, ok, zip, no]() {
            self->auth.endAttempt(address);
            if (!ok) {
                self->auth.recordFailure(address);
                qWarning().noquote() << "Web: wrong password from" << user << "at" << address << "for the server's" << action;
                if (sock) no(sock, 403, "Wrong password.");
                return;
            }
            self->auth.recordSuccess(address);
            if (action == "log") {
                qInfo().noquote() << "Web:" << user << "downloads the server log";
                if (!sock) return;
                if (zip.isEmpty()) no(sock, 500, "The log could not be read.");
                else self->sendHttpResponse(sock, 200, "OK", "application/zip", zip);
                return;
            }
            // Not while the radio is on the air; the helper asks again before
            // it restarts FlexWeb.
            QString why;
            if (!self->upgrade_->available()) why = "This server cannot be upgraded from the page.";
            else if (self->upgrade_->busy()) why = "An upgrade is already under way.";
            else if (self->remoteTxNow()) why = "The radio is transmitting. Try again when it is not.";
            else if (!self->upgrade_->ask(action)) why = "The server's upgrade helper could not be asked.";
            qInfo().noquote() << "Web:" << user << "asks for" << action << (why.isEmpty() ? QStringLiteral("- started") : "- refused: " + why);
            if (!sock) return;
            if (why.isEmpty()) self->sendRestResponse(sock, 200, QJsonObject{{"ok", true}});
            else no(sock, 409, why);
        }, Qt::QueuedConnection);
    });
}

void webServer::sendServerInfo(QWebSocket *to)
{
    QJsonObject o = upgrade_->toJson();
    o["type"] = "serverInfo";
    o["version"] = QString(FLEXWEB_VERSION);
    const QList<QWebSocket *> targets = to ? QList<QWebSocket *>{to} : wsClients;
    for (QWebSocket *c : targets) {
        if (isAdmin(c)) sendJsonTo(c, o);
        if (o["goingDown"].toBool()) sendJsonTo(c, QJsonObject{{"type", "serverRestarting"}});
    }
}

// This browser's transmission ends now: its user may no longer transmit.
void webServer::releaseTx(QWebSocket *c)
{
    if (!c || c != pttClient) return;
    unkeyNow("its user may no longer transmit, or its page stopped reading");
}

// Closes a browser whose sign-in no longer holds. Nothing it still sends is
// taken, and one that does not answer the close is cut off.
void webServer::dropClient(QWebSocket *c, const QString &why)
{
    releaseTx(c);
    disconnect(c, &QWebSocket::textMessageReceived, this, nullptr);
    disconnect(c, &QWebSocket::binaryMessageReceived, this, nullptr);
    qInfo().noquote() << "Web: closing the page of" << clientLabel(c) << "-" << why;
    c->close(QWebSocketProtocol::CloseCodePolicyViolated, why);
    QTimer::singleShot(3000, c, [c]() { c->abort(); });
}

QString webServer::wsPeerKey(const QHostAddress &a, quint16 port)
{
    return a.toString() + QLatin1Char('/') + QString::number(port);
}

// Bytes this browser has not taken yet. With TLS they wait encrypted in the
// socket under the WebSocket, whose own count stays at 0.
qint64 webServer::wsBacklog(QWebSocket *c) const
{
    if (auto *ssl = qobject_cast<QSslSocket *>(wsTcp_.value(c).data()))
        return ssl->bytesToWrite() + ssl->encryptedBytesToWrite();
    return c->bytesToWrite();
}

// Every second: a password changed, a user suspended, demoted or removed
// from the page, the launcher or the command line reaches the open pages.
void webServer::checkClients()
{
    QHash<QString, QPair<QString, QString>> now;      // user -> role, password stamp
    auto account = [&now](const QString &u) {
        if (!now.contains(u)) now.insert(u, qMakePair(webAuth::role(u), webAuth::passwordStamp(u)));
        return now.value(u);
    };
    const QList<QWebSocket *> clients = wsClients;
    QStringList roleChanged;
    for (QWebSocket *c : clients) {
        if (c->state() != QAbstractSocket::ConnectedState) continue;
        if (wsBacklog(c) > kWsMaxBacklog) {
            qWarning().noquote() << "Web:" << clientLabel(c) << "stopped reading - connection cut";
            releaseTx(c);
            c->abort();
            continue;
        }
        const QString u = wsUser.value(c);
        if (u.isEmpty() || isAnonGuest(c)) continue;
        const auto a = account(u);
        if (!a.first.isEmpty() && a.second != wsStamp_.value(c)) dropClient(c, QStringLiteral("password changed"));
        else if (a.first != wsRole.value(c) && !roleChanged.contains(u)) roleChanged << u;
    }
    for (const QString &u : roleChanged) applyRoleChange(u);
    if (!restPttUser_.isEmpty() && !mayOperate(restPttUser_)) {
        if (extTx_) unkeyNow("the REST user holding PTT may no longer transmit");
        restPttUser_.clear();
    }
}

// A user's role changed (or the user was removed): the open browsers follow.
void webServer::applyRoleChange(const QString &user)
{
    const QString role = webAuth::role(user);
    const QList<QWebSocket *> clients = wsClients;
    for (QWebSocket *c : clients) {
        if (wsUser.value(c) != user) continue;
        if (role.isEmpty() || role == QLatin1String("suspended")) {
            dropClient(c, role.isEmpty() ? QStringLiteral("account removed") : QStringLiteral("account suspended"));
            continue;
        }
        if (role == QLatin1String("listener")) releaseTx(c);
        wsRole.insert(c, role);
        sendCurrentState(c);
    }
    if (guestSnapTaken_ && operatorPresent()) restoreGuestSnapshot("a user became an operator");
    broadcastGuestMode();
    updateAmpAwake();
    scheduleClientsBroadcast();
}

void webServer::setOnDemand(int idleSeconds)
{
    onDemandIdleSec_ = qMax(0, idleSeconds);
    if (onDemandIdleSec_ == 0) {
        if (onDemandTimer_) onDemandTimer_->stop();
        return;
    }
    if (!onDemandTimer_) {
        onDemandTimer_ = new QTimer(this);
        onDemandTimer_->setSingleShot(true);
        connect(onDemandTimer_, &QTimer::timeout, this, [this]() {
            if (radioClientsPresent() || !lanConnected) return;
            // The tuner is reached through this radio: BYPASS WHEN I
            // DISCONNECT has to go out (and be read back) before the radio
            // is let go. Two minutes at most.
            if (tunerViaRadio_ && tunerRadioUp_ && tunerBypassOnLeave_ && onDemandTunerWaits_ < 24
                && ((tunerLeaveTimer_ && tunerLeaveTimer_->isActive()) || tunerLeftBypass_ == 1)) {
                if (!onDemandTunerWaits_++) qInfo() << "On-demand: keeping the radio until the tuner is bypassed";
                onDemandTimer_->start(5000);
                return;
            }
            onDemandTunerWaits_ = 0;
            qInfo() << "On-demand: no browser for" << onDemandIdleSec_
                    << "s, releasing the rig";
            const bool ysfGone = ysfOffBeforeRigGoes("rig released");
            if (remoteOffBeforeRigGoes("rig released") || ysfGone)
                QTimer::singleShot(500, this, [this]() {   // let the restore commands out first
                    if (!radioClientsPresent() && lanConnected) emit requestLanDisconnect();
                    else { remoteOwedWait_ = false; flexFlatLetGo(false); }
                });
            else
                emit requestLanDisconnect();
        });
    }
    // A browser may already be connected (it raced the startup).
    if (radioClientsPresent()) onDemandBrowserArrived();
}

void webServer::onDemandBrowserArrived()
{
    if (onDemandIdleSec_ == 0) return;
    if (onDemandTimer_) onDemandTimer_->stop();
    const bool leaving = releaseRigFlush();   // it goes, and comes back below
    if (lanMode && (!lanConnected || leaving) && !onDemandPending_) {
        qInfo() << "On-demand: browser connected, connecting to the rig";
        onDemandPending_ = true;
        emit requestLanReconnect();
    }
}

void webServer::onDemandBrowserLeft()
{
    if (onDemandIdleSec_ == 0 || radioClientsPresent() || !onDemandTimer_) return;
    if (!lanConnected && !onDemandPending_) return;
    qInfo() << "On-demand: last browser closed, releasing the rig in"
            << onDemandIdleSec_ << "s unless one comes back";
    onDemandTimer_->start(onDemandIdleSec_ * 1000);
}

void webServer::onFlexNnrGain(float gain, bool active)
{
    QJsonObject o;
    o["type"] = "nnrGain";
    o["gain"] = double(std::lround(gain * 1000)) / 1000.0;
    o["active"] = active;
    sendJsonToAll(o);
}

void webServer::setRadioProfiles(QStringList names, QStringList types, QStringList targets, int index)
{
    radioNames_ = names;
    radioTypes_ = types;
    radioIndex_ = index;
    // Punch list 95: every radio of the menu is checked every 30 s; the page
    // marks the ones that do not answer.
    if (!radioReach_) {
        radioReach_ = new RadioReach(this);
        radioReach_->linkUp = [this](int i) { return i == radioIndex_ && lanConnected && rigCaps != nullptr; };
        radioReach_->changed = [this]() { sendRadioReach(); };
    }
    QVector<RadioReach::Target> list;
    for (int i = 0; i < names.size(); ++i) {
        RadioReach::Target t;
        t.name = names[i];
        t.type = i < types.size() ? types[i] : QString();
        const QString hp = i < targets.size() ? targets[i] : QString();
        const int colon = hp.lastIndexOf(QLatin1Char(':'));
        t.host = colon > 0 ? hp.left(colon) : hp;
        t.port = colon > 0 ? quint16(hp.mid(colon + 1).toUInt()) : 0;
        list << t;
    }
    radioReach_->setTargets(list);
    updateRadioReachActive();
}

void webServer::onSmartLinkRadios(bool known, QStringList radios)
{
    if (radioReach_) radioReach_->setSmartLinkRadios(known, radios);
}

void webServer::updateRadioReachActive()
{
    int barredPages = 0;
    for (QWebSocket *c : barred_) if (QUrlQuery(c->requestUrl()).queryItemValue(QStringLiteral("amp")) != QLatin1String("1")) ++barredPages;
    if (radioReach_) radioReach_->setActive(wsClients.size() > ampOnly_.size() || barredPages > 0);
}

// The rig's power state as the current radio reports it, kept per radio so
// the start page can show OFF on a radio that was switched off when it was
// last connected. Broadcast only when it changes.
void webServer::noteRadioPower(bool on)
{
    if (radioNames_.isEmpty() || radioIndex_ < 0 || radioIndex_ >= radioNames_.size()) return;
    const bool changed = !radioPower_.contains(radioIndex_) || radioPower_[radioIndex_].first != on;
    radioPower_[radioIndex_] = qMakePair(on, QDateTime::currentMSecsSinceEpoch());
    if (changed) sendRadioReach();
}

void webServer::sendRadioReach()
{
    if (radioNames_.isEmpty()) return;
    sendRadiosToAll(QStringLiteral("radioReach"));
}

// The radio list, each browser its own: a radio that is not one of the
// user's is an empty place in it (the positions are the radios' numbers).
void webServer::sendRadiosToAll(const QString &type)
{
    if (radioNames_.isEmpty()) return;
    if (!radioAccessOn() && barred_.isEmpty()) {
        QJsonObject o;
        addRadiosTo(o);
        o["type"] = type;
        sendJsonToAll(o);
        return;
    }
    for (QWebSocket *c : wsClients) {
        if (ampOnly_.contains(c)) continue;
        QJsonObject o;
        addRadiosTo(o, c);
        o["type"] = type;
        sendJsonTo(c, o);
    }
    for (QWebSocket *c : barred_) sendBarred(c);
}

bool webServer::userMayUseRadio(const QString &user, const QString &role, int i) const
{
    if (i < 0 || i >= radioUsers_.size() || radioUsers_[i].isEmpty()) return true;
    if (user.isEmpty()) return true;                    // login off: nobody to tell apart
    if (user == QLatin1String(webAuth::kGuest)) return radioUsers_[i].contains(QLatin1String(webAuth::kGuest));
    if (role == QLatin1String("admin")) return true;    // never locked out
    return radioUsers_[i].contains(user.toLower());
}

// The amp / tuner page: for a user with a radio the amplifier or tuner is wired to.
bool webServer::mayUseStationPage(QWebSocket *c) const
{
    if (!radioAccessOn()) return true;
    bool any = false;
    for (int i = 0; i < radioNames_.size(); ++i) {
        if (radioDevices_.value(i).isEmpty()) continue;
        any = true;
        if (mayUseRadio(c, i)) return true;
    }
    return !any;
}

void webServer::sendBarred(QWebSocket *c)
{
    QJsonObject o;
    o["type"] = "radioBarred";
    addRadiosTo(o, c);
    o["user"] = wsUser.value(c);
    o["role"] = wsRole.value(c);
    o["guest"] = isGuest(c);
    sendJsonTo(c, o);
}

void webServer::setRadioAccess(QStringList users, QStringList devices, QString listStyle)
{
    radioUsers_.clear();
    for (const QString &u : users) radioUsers_ << u.split(QLatin1Char(','), Qt::SkipEmptyParts);
    radioDevices_ = devices;
    radioListStyle_ = listStyle == QLatin1String("stacked") ? listStyle : QString();
    for (int i = 0; i < radioUsers_.size() && i < radioNames_.size(); ++i)
        if (!radioUsers_[i].isEmpty())
            qInfo().noquote() << "Web: radio" << radioNames_[i] << "is for" << radioUsers_[i].join(", ").replace("*guest", "guests")
                              << "(and admins)";
}

QString webServer::pagePrefsUser(QWebSocket *c) const
{
    QString u = wsUser.value(c);
    if (u.isEmpty()) u = QStringLiteral("_");          // no web login: one set
    u.replace(QLatin1Char('/'), QLatin1Char('_'));
    return u;
}

// The radio the per-radio settings belong to: the RADIO menu's profile, or
// "default" on a one-radio server (known before any rig is connected, so a
// page loaded on demand gets its radio's settings with the first rigInfo).
QString webServer::pagePrefsRadioKey() const
{
    QString k = (radioIndex_ >= 0 && radioIndex_ < radioNames_.size()) ? radioNames_.at(radioIndex_) : QStringLiteral("default");
    k.replace(QLatin1Char('/'), QLatin1Char('_'));
    return k.isEmpty() ? QStringLiteral("default") : k;
}

void webServer::addPagePrefsTo(QJsonObject &o, QWebSocket *c) const
{
    if (!c || isGuest(c)) return;
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("pageprefs"));
    const QString base = QStringLiteral("u/") + pagePrefsUser(c) + QLatin1Char('/');
    auto read = [&st](const QString &group) {
        QJsonObject out;
        st.beginGroup(group);
        for (const QString &k : st.childKeys()) out[k] = st.value(k).toString();
        st.endGroup();
        return out;
    };
    QJsonObject pp;
    pp["radioKey"] = pagePrefsRadioKey();
    pp["radio"] = read(base + QStringLiteral("radio/") + pagePrefsRadioKey());
    pp["user"] = read(base + QStringLiteral("all"));
    o["pagePrefs"] = pp;
}

// Who else is operating the radio: a signed-in user (not a guest or
// listener) on a radio page - not the start screen, not the amp page - other
// than the asker's own user. Empty when nobody else is.
QString webServer::radioHeldBy(QWebSocket *asker) const
{
    const QString me = asker ? clientLabel(asker) : QString();
    for (QWebSocket *c : wsClients) {
        if (c == asker || standby_.contains(c) || ampOnly_.contains(c) || isGuest(c)) continue;
        const QString who = clientLabel(c);
        if (who != me) return who;
    }
    return QString();
}

void webServer::addRadiosTo(QJsonObject &o, QWebSocket *forClient) const
{
    if (radioNames_.isEmpty()) return;
    QJsonArray list;
    if (!radioListStyle_.isEmpty()) o["radioListStyle"] = radioListStyle_;
    for (int i = 0; i < radioNames_.size(); ++i) {
        QJsonObject r;
        if (forClient && !mayUseRadio(forClient, i)) {
            r["hidden"] = true;              // not one of this user's: no name, no state
            list.append(r);
            continue;
        }
        r["name"] = radioNames_[i];
        r["type"] = i < radioTypes_.size() ? radioTypes_[i] : QString();
        if (radioReach_) {
            r["reach"] = radioReach_->state(i);
            if (!radioReach_->why(i).isEmpty()) r["reachWhy"] = radioReach_->why(i);
        }
        // Switched on or off, as last seen on that radio's own link (an Icom
        // that is switched off still answers on the LAN, so the reach check
        // cannot tell); "power" absent = not seen since the server started.
        if (radioPower_.contains(i)) {
            r["power"] = radioPower_[i].first ? QStringLiteral("on") : QStringLiteral("off");
            r["powerAt"] = radioPower_[i].second;
        }
        list.append(r);
    }
    o["radios"] = list;
    o["radioIndex"] = radioIndex_;
}

void webServer::onRadioSwitched(int index, QString who)
{
    // The switch is done: whoever is on the new radio is on it, and on its
    // tuner if it has one (setTunerOwnedByRig came first). The link shows as
    // up all through a switch, so setLanInfo does not clear this.
    if (tunerReleased_) { tunerReleased_ = false; updateTunerLeave(); }
    radioIndex_ = index;
    // The last radio's Flex state must not reach the next one's pages (they
    // reload on radioSwitched and get sendCurrentState): a Flex republishes
    // its own once connected, an Icom has none.
    flexDspJson_ = QJsonObject();
    sendRadioTune();
    flexMemoriesJson_ = QJsonArray();
    // The cache was emptied with the old rig; a value it no longer has
    // leaves this mirror as it was, so the last radio's "off" would stay.
    rigPoweredOn = true;
    QJsonObject o;
    o["type"] = "radioSwitched";
    o["index"] = index;
    o["name"] = index >= 0 && index < radioNames_.size() ? radioNames_[index] : QString();
    o["by"] = who;
    // With each page its own settings for this radio: it stores them before
    // it reloads, instead of finding them after and reloading again.
    QList<QWebSocket *> out;
    for (QWebSocket *c : wsClients) {
        QJsonObject mine = o;
        if (!ampOnly_.contains(c)) addPagePrefsTo(mine, c);
        // Not one of this browser's user's radios: it is told to load the
        // start screen again and let go at once (it reconnects barred).
        const bool may = ampOnly_.contains(c) ? mayUseStationPage(c) : mayUseRadio(c, index);
        if (!may) { mine = QJsonObject{{"type", "radiosChanged"}}; out << c; }
        sendJsonTo(c, mine);
    }
    for (QWebSocket *c : barred_) sendJsonTo(c, QJsonObject{{"type", "radiosChanged"}});
    for (QWebSocket *c : out) {
        c->flush();
        c->close(QWebSocketProtocol::CloseCodeNormal, "another radio");
    }
    qInfo().noquote() << "Web: radio switched to" << o["name"].toString() << "by" << who;
}

void webServer::onFlexOnAir(bool onAir)
{
    // YSF (punch list 100): the header goes once the Flex is on the air;
    // off the air while sending, not letting go - stop the modulation.
    if (onAir && ysfTxStartPending) ysfStartTx();
    if (onAir && ysfTxOn) ysfAirSeen = true;
    if (!onAir && ysfTxOn && ysfAirSeen && !ysfReleasing) {
        emit ysfTxAbort();
        ysfTxOn = false;
        broadcastYsfStatus();
    }
    ampTxAir_ = onAir && ampOwnedByRig_;
    updateAmpTx();
    remoteAir_ = onAir;
    updateTunerTx();
    QJsonObject o;
    o["type"] = "onAir";
    o["value"] = onAir;
    sendJsonToAll(o);
    sendRadioTune();
}

void webServer::onFlexOtherTx(bool on)
{
    // Its RF may go through this amp: readings and the refusals of a change
    // while keyed go by it, as they did when it was taken for ours.
    ampTxAir_ = (on || remoteAir_) && ampOwnedByRig_;
    updateAmpTx();
    flexOtherTx_ = on;
    updateTunerTx();
    QJsonObject o;
    o["type"] = "otherTx";
    o["value"] = on;
    sendJsonToAll(o);
}

void webServer::onFlexMemories(QJsonArray list)
{
    flexMemoriesJson_ = list;
    haveFlexMemories_ = true;
    QJsonObject o;
    o["type"] = "flexMemories";
    o["list"] = list;
    sendJsonToAll(o);
}

// What the Flex does to audio on the way, and the value (or the range) that
// leaves a data signal alone. Not PROC for YSF / P25: the page's FM clean path
// has it, which keeps it off until FM is left. The TX filter is not in DFM.
struct webServer::FlatKey { const char *key, *debt, *name; int lo, hi, flat; bool ysf; };
const webServer::FlatKey webServer::kFlatKeys[6] = {
    { "txEqOn", "FlexTxEq", "TX EQ", 0, 0, 0, true },
    { "rxEqOn", "FlexRxEq", "RX EQ", 0, 0, 0, true },
    { "dexp",   "FlexDexp", "DEXP", 0, 0, 0, true },
    { "proc",   "FlexProc", "speech processor", 0, 0, 0, false },
    { "txLo",   "FlexTxLo", "TX filter low", 0, 100, 50, false },
    { "txHi",   "FlexTxHi", "TX filter high", 3000, 10000, 3000, false },
};

void webServer::onFlexDspState(QJsonObject state)
{
    const QJsonObject prev = flexDspJson_;
    flexDspJson_ = state;
    if (prev.isEmpty() || state.value("tune").toInt() != prev.value("tune").toInt()) sendRadioTune();
    if (rigCaps && rigCaps->manufacturer == manufFlexRadio && nnrCfgLoaded_) nnrAdoptFlex(state);
    if (state.value("slice").toInt(-1) < 0) remoteRigReady_ = false;
    else if (!remoteRigReady_) remoteRigTalks();
    // Punch list 103: the Flex reports its receive passband edges.
    if (state.contains("rxLo") && state.contains("rxHi")) {
        const int lo = state.value("rxLo").toInt(), hi = state.value("rxHi").toInt();
        if (!remoteEdges_ || lo != remoteLo_ || hi != remoteHi_) {
            remoteEdges_ = hi > lo;
            remoteLo_ = lo;
            remoteHi_ = hi;
            remoteRxRetune();
        }
    }
    flexFlatCheck(false, prev);
    // While YSF is on the CTCSS stays off. It can come on under it: YSF off
    // then straight on again before the radio answered the restore (the "on"
    // lands after YSF is back), or YSF switched on before the first DSP state
    // came (ysfToneOff saw nothing to turn off).
    if (ysfEnabled) {
        auto toneOn = [](const QJsonObject &o) {
            const QString tm = o.value("toneMode").toString().toLower();
            return !tm.isEmpty() && tm != QLatin1String("off");
        };
        if (toneOn(state) && !toneOn(prev)) {
            emit flexDspSet(QStringLiteral("toneMode"), 0, 0);
            setYsfOwed(ysfOwedTone_, ysfOwedToneSent_, QStringLiteral("FlexTone"), true);
            qInfo() << "Web: Flex CTCSS came on while YSF is on - off again";
        }
    }
    if (ysfOwedTone_ && !ysfEnabled && state.contains("toneMode")) {
        const QString tm = state.value("toneMode").toString().toLower();
        if (!tm.isEmpty() && tm != QLatin1String("off")) {
            setYsfOwed(ysfOwedTone_, ysfOwedToneSent_, QStringLiteral("FlexTone"), false);
            qInfo() << "Web: Flex CTCSS is on again (owed by YSF, now settled)";
        } else if (!ysfOwedToneSent_) {
            ysfOwedToneSent_ = true;
            emit flexDspSet(QStringLiteral("toneMode"), 0, 1);
            qInfo() << "Web: Flex CTCSS back on - YSF turned it off in an earlier session";
        }
    }
    flexNnrShown(state);
    state["type"] = "flexDsp";
    sendJsonToAll(state);
}

// ─── YSF digital voice, Yaesu System Fusion compatible (punch list 100) ─────

bool webServer::isYsfMode(const QString &modeName)
{
    // FM, NFM, the Flex's DFM (flat digital FM), Icom FM-D: the discriminator
    // audio YSF needs. Not WFM (broadcast).
    const QString n = modeName.toUpper();
    return n.contains(QLatin1String("FM")) && n != QLatin1String("WFM");
}

// The mode YSF can decode on this rig. A rig with the Flex's DFM (flat digital
// FM) needs it: its FM / NFM audio is voice-filtered and de-emphasised, which
// destroys the four C4FM levels (user recording, 2026-12-02: the 4800 Hz
// symbol rate clearly there, nothing decodable). Other rigs: any FM mode.
bool webServer::ysfModeOk(const QString &modeName)
{
    if (stringToMode(QStringLiteral("DFM")).mk != modeUnknown)
        return modeName.compare(QLatin1String("DFM"), Qt::CaseInsensitive) == 0;
    return isYsfMode(modeName);
}

void webServer::loadYsfSettings()
{
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
    ysfTxDgid = qBound(0, st.value("TxDgid", 0).toInt(), 126);
    ysfRxDgid = qBound(0, st.value("RxDgid", 0).toInt(), 126);
    ysfNarrow = st.value("Narrow", false).toBool();
    p25RxNac = qBound(0, st.value("P25Nac", 0).toInt(), 0xFFF);
    p25TxNac = qBound(1, st.value("P25TxNac", 0x293).toInt(), 0xFFF);
    p25Tg = qBound(1, st.value("P25Tg", 1).toInt(), 65535);
    p25Id = qBound(0, st.value("P25Id", 0).toInt(), 0xFFFFFC);
    st.remove("Level");                       // the TX level is fixed now (was a slider)
    ysfDest = st.value("Dest").toString();
    ysfTxPol = st.value("TxPolarity").toString() == QLatin1String("invert") ? QStringLiteral("invert") : QStringLiteral("normal");
}

// The receive polarity found on an earlier call with this model of rig
int webServer::ysfSavedRxPol() const
{
    if (!rigCaps) return 0;
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
    const int p = st.value(QStringLiteral("RxPolarity/") + rigCaps->modelName, 0).toInt();
    return p < 0 ? -1 : p > 0 ? 1 : 0;
}

// Not inferred from receive: the FLEX-6400 inverts its DFM receive audio
// and not its transmit (the user's SDR, a DM32 beside our over, 2026-12-02).
bool webServer::ysfTxInverted() const
{
    return ysfTxPol == QLatin1String("invert");
}

// The Flex's CTCSS YSF owes this model of rig (see ysfToneOff), in QSettings
// so it outlives the session.
void webServer::setYsfOwed(bool &flag, bool &sent, const QString &what, bool owed)
{
    flag = owed;
    if (!owed) sent = false;
    if (!rigCaps) return;
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
    const QString key = QStringLiteral("Owed/") + rigCaps->modelName + QLatin1Char('/') + what;
    if (owed) st.setValue(key, true);
    else st.remove(key);
}

void webServer::loadYsfOwed()
{
    ysfOwedTone_ = ysfOwedToneSent_ = false;
    flatOwed_.clear();
    flatSent_.clear();
    if (!rigCaps) return;
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
    const QString base = QStringLiteral("Owed/") + rigCaps->modelName + QLatin1Char('/');
    ysfOwedTone_ = st.value(base + QStringLiteral("FlexTone"), false).toBool();
    QStringList what;
    if (ysfOwedTone_) what << QStringLiteral("CTCSS");
    for (const FlatKey &k : kFlatKeys) {
        const QVariant v = st.value(base + QLatin1String(k.debt));
        if (!v.isValid()) continue;
        flatOwed_[QLatin1String(k.key)] = v.toInt();
        what << QLatin1String(k.name);
    }
    if (!what.isEmpty())
        qInfo().noquote() << "Web: a data mode owes the" << rigCaps->modelName << "its" << what.join(", ") << "- put back once it is off";
}

// A data signal goes to the Flex, and comes from it, as it is: nothing that
// shapes speech may touch it (the user's rule, 2026-12-24). The radio applies
// its TX EQ, speech processor, DEXP and TX filter to browser (DAX) audio in
// USB / LSB / DFM too, and the RX EQ to what the decoders hear. FT8 / FT4, JS8,
// SSTV and packet are the pages' (voteHoldClients_), FreeDV and YSF / P25 the
// server's. What was on is owed ("Owed/<model>/..." in the ysf settings) until
// the radio reports it back, so a session that ends in between does not leave
// SmartSDR / AetherSDR without it.
bool webServer::flexFlatWanted(bool withYsf) const
{
    return !flatLetGo_ && (!voteHoldClients_.isEmpty() || freedvEnabled || packetTxBusy || (withYsf && ysfEnabled));
}

// A packet can go out with no page open (an APRS beacon): nothing shapes it either.
void webServer::setPacketTxBusy(bool busy)
{
    if (busy == packetTxBusy) return;
    packetTxBusy = busy;
    updateTunerTx();
    flexFlatCheck(true);
}

// Packet audio to a Flex at one level, whatever the modem makes: on SSB the
// data modes' (-2 dBFS peak, the set power), on FM the one for 3 kHz of
// deviation. Full scale is 5.16 kHz in DFM, from YSF and P25 overs measured
// off the air; the modem's near full scale was much too wide.
void webServer::flexPacketLevel(QByteArray &pcm)
{
    if (!rigCaps || rigCaps->manufacturer != manufFlexRadio || !queue) return;
    qint16 *x = reinterpret_cast<qint16 *>(pcm.data());
    const int n = pcm.size() / int(sizeof(qint16));
    int peak = 0;
    for (int i = 0; i < n; ++i) peak = qMax(peak, qAbs(int(x[i])));
    if (!peak) return;
    const QString mode = operatingModeCache(queue->getVfoCommand(vfoA, 0, false)).value.value<modeInfo>().name;
    const double want = mode.contains(QLatin1String("FM")) ? 3000.0 / 5160.0 : 0.794;
    const double g = want * 32767.0 / peak;
    for (int i = 0; i < n; ++i) x[i] = qint16(qBound(-32767.0, x[i] * g, 32767.0));
    qInfo().noquote() << QString("Web: packet to the Flex in %1 at %2 dBFS").arg(mode).arg(20 * std::log10(want), 0, 'f', 1);
}

// FreeDV to a Flex: the modems' output, made for an Icom's USB input, peaks
// at -8 (RADE) and -6 dBFS (codec2); up to about -3 dBFS, so that the peaks
// make the power set by RF POWER without being cut.
void webServer::flexFreedvLevel(QByteArray &pcm)
{
    if (!rigCaps || rigCaps->manufacturer != manufFlexRadio || ysfEnabled) return;
    const double g = isRadeMode(freedvModeName) ? 1.75 : 1.4;
    qint16 *x = reinterpret_cast<qint16 *>(pcm.data());
    for (int i = 0; i < pcm.size() / 2; ++i) x[i] = qint16(qBound(-32767.0, x[i] * g, 32767.0));
}

// changed: a data mode came or went (else a new state from the radio, prev the one before).
void webServer::flexFlatCheck(bool changed, const QJsonObject &prev)
{
    if (!rigCaps || rigCaps->manufacturer != manufFlexRadio) return;
    const int dataTx = flexFlatWanted(true) ? 1 : 0;
    if (dataTx != flexDataTx_ && !flexDspJson_.isEmpty()) {
        flexDataTx_ = dataTx;
        emit flexDspSet(QStringLiteral("dataTx"), 0, dataTx);        // no MIC gain on top, no limiter
    }
    auto value = [](const QJsonObject &o, const QString &key) {
        if (key.endsWith(QLatin1String("EqOn"))) {
            const QJsonValue v = o.value(key.left(4)).toObject().value("on");
            return v.isBool() ? int(v.toBool()) : -1;
        }
        if (key.startsWith(QLatin1String("tx")) && !o.value("txFilterKnown").toBool()) return -1;
        const QJsonValue v = o.value(key);
        return v.isBool() ? int(v.toBool()) : v.isDouble() ? v.toInt() : -1;
    };
    for (const FlatKey &k : kFlatKeys) {
        const QString key = QLatin1String(k.key);
        const int now = value(flexDspJson_, key);
        if (now < 0) continue;
        const int flat = now < k.lo ? k.flat : now > k.hi ? k.flat : now;
        if (flexFlatWanted(k.ysf)) {
            if (now == flat || (!changed && now == value(prev, key))) continue;
            emit flexDspSet(key, 0, flat);
            flexFlatOwe(k, now);
            qInfo().noquote() << "Web: data mode on - Flex" << k.name << (k.hi ? QString("%1 Hz -> %2 Hz").arg(now).arg(flat) : QStringLiteral("off"));
        } else if (flatOwed_.contains(key)) {
            // Settled only once it has stood for 3 s: a radio still loading its
            // saved settings after a connect takes the "on", then puts the old
            // "off" back over it (a user's TX EQ was lost that way for a day).
            const qint64 at = flatSent_.value(key, 0);
            const bool sent = at > 0, stood = sent && QDateTime::currentMSecsSinceEpoch() - at >= 2900;
            if (now != flat && (stood || (!sent && !changed))) {
                flexFlatOwe(k, -1);
                qInfo().noquote() << "Web: Flex" << k.name << "is as it was before the data mode";
            } else if (stood) {
                flatSent_.remove(key);
                if (++flatTries_[key] < 4) flexFlatCheck(true);
            } else if (!sent) {
                flatSent_.insert(key, QDateTime::currentMSecsSinceEpoch());
                QTimer::singleShot(3000, this, [this]() { flexFlatCheck(false, flexDspJson_); });
                emit flexDspSet(key, 0, flatOwed_.value(key));
                qInfo().noquote() << "Web: data mode off - Flex" << k.name << "back";
            }
        }
    }
}

void webServer::flexFlatOwe(const FlatKey &k, int value)
{
    const QString key = QLatin1String(k.key);
    flatSent_.remove(key);
    flatTries_.remove(key);
    QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
    const QString at = QStringLiteral("Owed/") + rigCaps->modelName + QLatin1Char('/') + QLatin1String(k.debt);
    if (value < 0) { flatOwed_.remove(key); st.remove(at); }
    else { flatOwed_[key] = value; st.setValue(at, value); }
}

// The radio is about to go with a data mode still on: what it is owed goes
// back now. True if something was sent. Undone when the link is up again.
bool webServer::flexFlatLetGo(bool go)
{
    flatLetGo_ = go;
    flexFlatCheck(true);
    return go && !flatSent_.isEmpty();
}

// The radio is about to go (on-demand release, another radio): YSF off
// first, so the TX EQ, the tone and the MIC level go back while the link is
// still up. Returns true if YSF was on (the caller lets the commands out
// before it closes the link).
bool webServer::ysfOffBeforeRigGoes(const char *why)
{
    const bool on = ysfEnabled;
    if (on) setYsfEnabled(false, why);
    return flexFlatLetGo(true) || on;
}

// The same for the vote / remote receiver: ended, so the radio's own AF, AGC
// and RF gain go back while its link is still up. Not while keyed (nothing
// waits then): they stay owed.
bool webServer::remoteOffBeforeRigGoes(const char *why)
{
    remoteOwedWait_ = remoteTxNow();
    if (!remoteRxId_.isEmpty()) {
        qCInfo(logWebServer) << "Remote RX: ended -" << why;
        selectRemoteRx(QString(), nullptr);
    }
    return remoteGiveBack();
}

// Close the radio's link - at once, or when something had to go back to it
// first, once that is out (the queue is emptied when the link closes). Never
// under a radio that someone keyed in between.
void webServer::releaseRig(const char *why)
{
    if (releaseHeld_) return;
    const bool flat = flexFlatLetGo(true);
    if (!remoteOffBeforeRigGoes(why) && !flat) { emit requestLanDisconnect(); return; }
    releaseHeld_ = true;
    QTimer::singleShot(500, this, &webServer::releaseRigNow);
}

// The tuner is reached through this radio, which is about to be let go
// (DISCONNECT, or another radio selected): BYPASS WHEN I DISCONNECT goes out
// now and is read back first (1.0.338 let go in 0.5 s and the bypass, due
// 30 s later, had no path: "not bypassed ... offline"; the radio switch did
// the same until 1.0.344). true = wait for it (tunerBypassPending).
bool webServer::tunerBypassBeforeRigGoes()
{
    if (!mfj_ || !tunerViaRadio_ || !tunerRadioUp_ || !tunerBypassOnLeave_) return false;
    if (!tunerReleased_) {
        tunerReleased_ = true;       // nobody is on the tuner's radio from here
        updateTunerLeave();
    }
    if (tunerLeaveTimer_ && tunerLeaveTimer_->isActive()) {
        tunerLeaveTimer_->stop();
        tunerLeaveBypass();
    }
    return tunerBypassPending();
}

bool webServer::tunerBypassPending() const
{
    return tunerLeftBypass_ == 1 || (tunerLeaveTimer_ && tunerLeaveTimer_->isActive());
}

// A radio switch that waits for the settings going back to the radio and for
// the tuner's bypass, 15 s at most. Dropped if someone keys meanwhile (once a
// bypass that was sent has been read back, so that RESTORE follows it).
void webServer::radioSwitchWhenLetGo(int idx, const QString &who)
{
    const bool keyed = pttClient || nnrTx_ || ampTxAir_;
    if (tunerBypassPending() && (!keyed || tunerLeftBypass_ == 1) && ++tunerReleaseWaits_ < 60) {
        QTimer::singleShot(250, this, [this, idx, who]() { radioSwitchWhenLetGo(idx, who); });
        return;
    }
    radioSwitchHeld_ = false;
    if (keyed) {
        qInfo() << "Web: radio switch dropped - keyed while the settings went back to the radio";
        flexFlatLetGo(false);
        if (tunerReleased_ && lanConnected) {   // the radio stays, and so does its tuner
            tunerReleased_ = false;
            updateTunerLeave();
        }
        // Every page showed "Switching to ..." - take it down.
        QJsonObject r;
        r["type"] = "radioRefused";
        r["reason"] = "tx";
        r["text"] = "Radio not switched - someone keyed up";
        sendJsonToAll(r);
        return;
    }
    if (tunerLeaveTimer_ && tunerReleased_) tunerLeaveTimer_->stop();
    emit requestRadioSwitch(idx, who);
}

// DISCONNECT with the tuner on the radio's USB port: the radio goes once the
// tuner reads bypassed, the bypass could not be sent, or after 15 s. Not when
// somebody took the radio again in between.
void webServer::releaseRigAfterTuner()
{
    if (!tunerReleased_ || !lanConnected) return;
    if (tunerBypassPending() && ++tunerReleaseWaits_ < 60) { QTimer::singleShot(250, this, &webServer::releaseRigAfterTuner); return; }
    if (tunerLeaveTimer_) tunerLeaveTimer_->stop();
    releaseRig("rig released");
}

void webServer::releaseRigNow()
{
    if (!releaseHeld_) return;
    if (remoteTxNow()) { QTimer::singleShot(500, this, &webServer::releaseRigNow); return; }
    releaseHeld_ = false;
    emit requestLanDisconnect();
}

// Someone wants the radio while its link is about to be closed: close it now,
// so that opening it again comes after. true = it was. A keyed one stays.
bool webServer::releaseRigFlush()
{
    if (!releaseHeld_) return false;
    const bool keyed = remoteTxNow();
    if (!keyed) releaseRigNow();
    releaseHeld_ = false;
    return !keyed;
}

void webServer::ensureYsfProcessor()
{
    if (ysfProcessor) return;
    loadYsfSettings();
    ysfProcessor = new YsfProcessor();
    ysfThread = new QThread(this);
    ysfThread->setObjectName("webYSF()");
    ysfProcessor->moveToThread(ysfThread);
    connect(this, &webServer::setupYsf, ysfProcessor, &YsfProcessor::init);
    connect(this, &webServer::sendToYsfRx, ysfProcessor, &YsfProcessor::processRx);
    connect(this, &webServer::sendToYsfTx, ysfProcessor, &YsfProcessor::processTx);
    connect(this, &webServer::ysfTxBegin, ysfProcessor, &YsfProcessor::txBegin);
    connect(this, &webServer::ysfTxEnd, ysfProcessor, &YsfProcessor::txEnd);
    connect(this, &webServer::ysfTxAbort, ysfProcessor, &YsfProcessor::txAbort);
    connect(this, &webServer::ysfSetRxDgid, ysfProcessor, &YsfProcessor::setRxDgid);
    connect(this, &webServer::ysfSetRxNac, ysfProcessor, &YsfProcessor::setRxNac);
    connect(this, &webServer::ysfSetRxPolarity, ysfProcessor, &YsfProcessor::setRxPolarity);
    // Same audio routes as FreeDV: the browser (RX) and the radio (TX).
    connect(ysfProcessor, &YsfProcessor::rxReady, this, &webServer::onFreeDVRxReady);
    connect(ysfProcessor, &YsfProcessor::txReady, this, &webServer::onFreeDVTxReady);
    connect(ysfProcessor, &YsfProcessor::callEvent, this, &webServer::onYsfCall);
    connect(ysfProcessor, &YsfProcessor::status, this, &webServer::onYsfStatus);
    connect(ysfProcessor, &YsfProcessor::txFinished, this, &webServer::onYsfTxFinished);
    connect(ysfThread, &QThread::finished, ysfProcessor, &QObject::deleteLater);
    ysfThread->start();
}

void webServer::ysfSetupModem()
{
    ysfSynced = false;
    ysfQuality = 0;
    emit setupYsf(rigSampleRate, ysfP25);
    emit ysfSetRxDgid(ysfRxDgid);
    emit ysfSetRxNac(p25RxNac);
    ysfRxPol = ysfSavedRxPol();
    if (ysfRxPol) emit ysfSetRxPolarity(ysfRxPol);
}

void webServer::setYsfEnabled(bool on, const char *why, bool p25)
{
    if (on && (!audioConfigured || !ysfProcessor)) {
        qWarning() << "Web: YSF not available - no rig audio";
        on = false;
    }
    if (on && ysfEnabled && p25 != ysfP25) {      // YSF <-> P25: another modem, the radio stays as it is
        if (txHeld() || ysfTxOn || ysfTxStartPending) unkeyNow("YSF / P25 changed while transmitting");
        ysfTxOn = ysfTxStartPending = ysfRekey = false;
        if (ysfReleasing) ysfUnkeyNow();
        ysfP25 = p25;
        ysfSetupModem();
        emit flexDspSet(QStringLiteral("c4fmWidth"), 0, ysfP25 ? 10000 : 12000);
        qInfo().noquote() << "Web:" << ysfModeName() << "on -" << why;
        broadcastYsfStatus();
        return;
    }
    if (on == ysfEnabled) { broadcastYsfStatus(); return; }
    if (on) {
        if (freedvEnabled) disableFreeDV();
        ysfEnabled = true;
        ysfP25 = p25;
        ysfSetupModem();
        restoreFlexMicLevel();                // a Flex: unity while YSF is on
        emit freedvRxActive(true);            // the Flex's noise tools stay off the modem audio
        ysfToneOff();
        emit flexDspSet(QStringLiteral("c4fmWidth"), 0, ysfP25 ? 10000 : 12000);
        // YSF is FM: off an FM mode, go to the Flex's flat DFM, else FM.
        if (queue && rigCaps) {
            vfoCommandType t = queue->getVfoCommand(vfoA, 0, true);
            const cacheItem mc = operatingModeCache(t);
            const QString cur = mc.value.isValid() ? mc.value.value<modeInfo>().name : QString();
            if (!ysfModeOk(cur)) {
                modeInfo m = stringToMode(QStringLiteral("DFM"));
                if (m.mk == modeUnknown) m = stringToMode(QStringLiteral("FM"));
                if (m.mk != modeUnknown) {
                    qInfo().noquote() << "Web:" << ysfModeName() << "on - mode" << cur << "->" << m.name;
                    ysfModeGraceUntil = QDateTime::currentMSecsSinceEpoch() + 2000;
                    queue->addUnique(priorityImmediate, queueItem(t.modeFunc, QVariant::fromValue<modeInfo>(m), false, t.receiver));
                }
            }
        }
    } else {
        // Punch list 104: off while transmitting used to leave the radio
        // keyed with the open mic on it as plain FM. Unkey first.
        if (txHeld() || ysfTxOn || ysfTxStartPending) unkeyNow("YSF switched off while transmitting");
        ysfEnabled = false;
        ysfTxOn = ysfTxStartPending = ysfRekey = false;
        ysfSynced = false;
        ysfQuality = 0;
        if (ysfProcessor) QMetaObject::invokeMethod(ysfProcessor, "cleanup", Qt::QueuedConnection);
        if (!freedvEnabled) {
            emit freedvRxActive(false);
            // USB rigs: YSF's TX audio rode FreeDV's drain (onFreeDVTxReady);
            // stop it as disableFreeDV does, or packet TX stays blocked.
            freedvTxBuffer.clear();
            freedvTxActive = false;
            if (freedvTxDrainTimer) freedvTxDrainTimer->stop();
        }
        // Letting go was in progress: unkey now, there is no terminator to wait for.
        if (ysfReleasing) ysfUnkeyNow();
        ysfToneRestore();
        emit flexDspSet(QStringLiteral("c4fmWidth"), 0, 0);
        restoreFlexMicLevel();                // a Flex: the operator's MIC level back
    }
    qInfo().noquote() << "Web:" << ysfModeName() << (ysfEnabled ? "on" : "off") << "-" << why;
    broadcastYsfStatus();
}

// A CTCSS tone under the C4FM adds its own deviation to every symbol and the
// far end cannot decode the over; Fusion uses DG-ID in its place. YSF on
// turns the tone (and the Flex's TX EQ) off, YSF off puts them back as they were.
void webServer::ysfToneOff()
{
    ysfToneRestore_ = false;
    // The Flex's TX equalizer works on DAX audio in DFM too: the user's
    // (+10 dB at 1 and 2 kHz, the rest flat) cut everything below 500 Hz and
    // above 2 kHz by ~10 dB against the band, and no Fusion radio could
    // decode the over (an SDR recording beside the user's DM32 through the
    // same receiver, 2026-12-02). C4FM needs the path flat: off while YSF is.
    // What YSF owes the Flex (TX EQ, CTCSS) is kept in QSettings
    // ("Owed/<model>/FlexTxEq", "FlexTone") until the radio reports it on again: a session that ends with YSF
    // on (browser closed, server stopped, a crash) must not leave the EQ off
    // for SmartSDR / AetherSDR (the user found it off, 2026-12-04).
    flexFlatCheck(true);
    if (flexDspJson_.contains("toneMode")) {
        const QString tm = flexDspJson_.value("toneMode").toString().toLower();
        if (!tm.isEmpty() && tm != QLatin1String("off")) {
            emit flexDspSet(QStringLiteral("toneMode"), 0, 0);
            setYsfOwed(ysfOwedTone_, ysfOwedToneSent_, QStringLiteral("FlexTone"), true);
            qInfo().noquote() << "Web: YSF on - CTCSS" << tm << "off";
        }
    } else if (toneCommandsAvailable()) {
        const rptAccessTxRx_t m = currentToneMode();
        if (m != ratrNN) {
            ysfSavedTone_ = m;
            ysfToneRestore_ = true;
            applyToneMode(ratrNN);
            qInfo().noquote() << "Web: YSF on - tone" << toneModeName(m) << "off";
        }
    }
}

void webServer::ysfToneRestore()
{
    flexFlatCheck(true);
    if (ysfOwedTone_) {
        emit flexDspSet(QStringLiteral("toneMode"), 0, 1);
        ysfOwedToneSent_ = true;              // cleared once the radio reports it on
        qInfo() << "Web: YSF off - CTCSS back on";
    }
    if (!ysfToneRestore_) return;
    ysfToneRestore_ = false;
    applyToneMode(ysfSavedTone_);
    qInfo() << "Web: YSF off - tone back";
}

void webServer::ysfStartTx()
{
    if (!ysfTxStartPending || !ysfEnabled) return;
    ysfTxStartPending = false;
    ysfTxOn = true;
    ysfAirSeen = false;
    QJsonObject cfg;
    cfg["src"] = reporterCallsign.trimmed().toUpper();
    cfg["dest"] = ysfDest;
    cfg["dgid"] = ysfTxDgid;
    cfg["narrow"] = ysfNarrow;
    cfg["invert"] = ysfTxInverted();
    cfg["p25Nac"] = p25TxNac;
    cfg["p25Tg"] = p25Tg;
    cfg["p25Id"] = p25Id;
    emit ysfTxBegin(cfg);
    broadcastYsfStatus();
}

void webServer::setLanAudioBuffer(int ms)
{
    lanAudioBufferMs = ms;
}

// How much modem audio written last is still to be played: the sound card's
// buffer (USB), or the buffer the radio was told to use (Icom LAN).
int webServer::txAudioPendingMs() const
{
    if (rigCaps && rigCaps->manufacturer == manufFlexRadio) return 0;
    if (usbAudioOutput && txAudioConfigured) {
        const int perMs = 96 * qMax(1, usbOutputChannels);      // 48 kHz, 16 bit (drainFreeDVTxBuffer)
        const int inCard = usbAudioOutputDevice ? qMax(0, usbAudioOutput->bufferSize() - usbAudioOutput->bytesFree()) : 0;
        return qMin(500, (freedvTxBuffer.size() + inCard) / perMs + 10);
    }
    return lanMode ? qMin(500, lanAudioBufferMs) : 0;
}

void webServer::onYsfTxFinished()
{
    if (ysfReleasing) {
        // The end of the terminator is still in the audio buffer on the way to
        // the radio. ysfReleaseSafety stays the upper limit.
        const int ms = txAudioPendingMs();
        if (ms > 0) QTimer::singleShot(ms, this, &webServer::ysfUnkeyNow);
        else ysfUnkeyNow();
        return;
    }
    ysfTxOn = false;
    broadcastYsfStatus();
}

void webServer::ysfUnkeyNow()
{
    if (!ysfReleasing) return;
    ysfReleasing = false;
    ysfTxOn = false;
    ysfTxStartPending = false;
    if (ysfReleaseSafety) ysfReleaseSafety->stop();
    if (ysfRekey && ysfEnabled) {
        // PTT came back during the terminator: no unkey, the next header
        // goes at once (the radio is still on the air).
        ysfRekey = false;
        ysfReleaseClient.clear();
        txSince_ = txGuardNow();          // a new over for the time limit
        txWarned_ = false;
        ysfTxStartPending = true;
        ysfStartTx();
        ysfAirSeen = true;
        qInfo() << "Web: YSF / P25 new over straight after the terminator";
        return;
    }
    ysfRekey = false;
    // The ordinary unkey (Flex lane or the queue), as from the browser that let go.
    QJsonObject c;
    c["cmd"] = QStringLiteral("setPTT");
    c["value"] = false;
    handleCommand(ysfReleaseClient.data(), c);
    ysfReleaseClient.clear();
    broadcastYsfStatus();
}

void webServer::onYsfCall(QJsonObject call)
{
    ysfLastCall = call;
    QJsonObject o = call;
    o["type"] = QStringLiteral("ysfCall");
    sendJsonToAll(o);
}

void webServer::onYsfStatus(bool synced, int quality, int polarity)
{
    if (!ysfEnabled) return;
    bool changed = synced != ysfSynced || qAbs(quality - ysfQuality) >= 5;
    if (polarity && polarity != ysfRxPol) {
        ysfRxPol = polarity;
        changed = true;
        if (rigCaps) {
            QSettings st(QStringLiteral("wfweb"), QStringLiteral("ysf"));
            st.setValue(QStringLiteral("RxPolarity/") + rigCaps->modelName, polarity);
        }
        qInfo().noquote() << "Web:" << ysfModeName() << "-" << (rigCaps ? rigCaps->modelName : QStringLiteral("the rig"))
                          << "receives" << (polarity < 0 ? "inverted" : "upright");
    }
    ysfSynced = synced;
    ysfQuality = quality;
    if (changed) broadcastYsfStatus();
}

QJsonObject webServer::ysfStatusJson() const
{
    QJsonObject o;
    o["type"] = QStringLiteral("ysfStatus");
    o["enabled"] = ysfEnabled;
    o["mode"] = ysfP25 ? QStringLiteral("p25") : QStringLiteral("ysf");
    o["p25Nac"] = p25RxNac ? QString::number(p25RxNac, 16).toUpper().rightJustified(3, QLatin1Char('0')) : QString();
    o["p25TxNac"] = QString::number(p25TxNac, 16).toUpper().rightJustified(3, QLatin1Char('0'));
    o["p25Tg"] = p25Tg;
    o["p25Id"] = p25Id;
    o["synced"] = ysfSynced;
    o["quality"] = ysfQuality;
    o["tx"] = ysfTxOn || ysfTxStartPending;
    o["releasing"] = ysfReleasing;
    o["txDgid"] = ysfTxDgid;
    o["rxDgid"] = ysfRxDgid;
    o["narrow"] = ysfNarrow;
    o["dest"] = ysfDest;
    o["rxPolarity"] = ysfRxPol < 0 ? QStringLiteral("inverted") : ysfRxPol > 0 ? QStringLiteral("upright") : QString();
    o["txPolarity"] = ysfTxPol;
    o["txInverted"] = ysfTxInverted();
    o["callsign"] = reporterCallsign.trimmed().toUpper();
    o["available"] = ysfProcessor != nullptr && audioConfigured;
    return o;
}

void webServer::broadcastYsfStatus()
{
    sendJsonToAll(ysfStatusJson());
}

// ============================================================
// Punch list 103: a remote receiver as the receive antenna
// ============================================================

static const char *kReceiversGroup = "receivers";

QJsonArray webServer::remoteRxList() const
{
    QSettings st("wfweb", kReceiversGroup);
    QJsonArray list;
    const int n = st.beginReadArray("Receivers");
    for (int i = 0; i < n; ++i) {
        st.setArrayIndex(i);
        QJsonObject r;
        r["id"] = st.value("Id").toString();
        r["name"] = st.value("Name").toString();
        r["url"] = st.value("Url").toString();
        r["kind"] = st.value("Kind").toString();
        r["hasPassword"] = !st.value("Password").toString().isEmpty();
        list.append(r);
    }
    st.endArray();
    return list;
}

static bool readReceiver(const QString &id, RemoteRx::Receiver &out)
{
    QSettings st("wfweb", kReceiversGroup);
    const int n = st.beginReadArray("Receivers");
    bool found = false;
    for (int i = 0; i < n && !found; ++i) {
        st.setArrayIndex(i);
        if (st.value("Id").toString() != id) continue;
        out.id = id;
        out.name = st.value("Name").toString();
        out.url = st.value("Url").toString();
        out.password = st.value("Password").toString();
        out.kind = st.value("Kind").toString();
        found = true;
    }
    st.endArray();
    return found;
}

static void writeReceivers(const QList<RemoteRx::Receiver> &list)
{
    QSettings st("wfweb", kReceiversGroup);
    st.remove("Receivers");
    st.beginWriteArray("Receivers", list.size());
    for (int i = 0; i < list.size(); ++i) {
        st.setArrayIndex(i);
        st.setValue("Id", list[i].id);
        st.setValue("Name", list[i].name);
        st.setValue("Url", list[i].url);
        st.setValue("Password", list[i].password);
        st.setValue("Kind", list[i].kind);
    }
    st.endArray();
}

static QList<RemoteRx::Receiver> readAllReceivers()
{
    QList<RemoteRx::Receiver> out;
    QSettings st("wfweb", kReceiversGroup);
    const int n = st.beginReadArray("Receivers");
    for (int i = 0; i < n; ++i) {
        st.setArrayIndex(i);
        RemoteRx::Receiver r;
        r.id = st.value("Id").toString();
        r.name = st.value("Name").toString();
        r.url = st.value("Url").toString();
        r.password = st.value("Password").toString();
        r.kind = st.value("Kind").toString();
        out.append(r);
    }
    st.endArray();
    return out;
}

static const QString kVoteId = QStringLiteral("vote");
static const QString kVoteRadio = QStringLiteral("radio");
static const int kVoteMaxRemote = 4;

QJsonObject webServer::remoteRxJson() const
{
    QJsonObject o;
    o["type"] = "remoteRx";
    o["list"] = remoteRxList();
    o["selected"] = remoteRxId_;
    o["muteTx"] = remoteMuteTx_;
    o["vote"] = voteConfigJson();
    if (remoteRxId_ == kVoteId) {
        o["name"] = "VOTE";
        o["kind"] = "vote";
        o["state"] = remoteParked_ ? QStringLiteral("outOfBand") : QStringLiteral("voting");
        o["detail"] = remoteParked_ ? QStringLiteral("160 m - 10 m only") : QString();
    } else if (remoteRx_ && !remoteRxId_.isEmpty()) {
        o["name"] = remoteRx_->receiver().name;
        o["kind"] = remoteRx_->receiver().kind;
        o["state"] = remoteParked_ ? QStringLiteral("outOfBand") : remoteRx_->stateName();
        o["detail"] = remoteParked_ ? QStringLiteral("160 m - 10 m only") : remoteRx_->detail();
        const int left = remoteRx_->dailyLeftSecs();
        if (left >= 0) o["dailyLeftS"] = left;
    } else {
        o["state"] = "off";
    }
    return o;
}

void webServer::broadcastRemoteRx()
{
    updateFlexNnrRemote();                  // every change of what is heard comes through here
    remoteAfSync();
    sendJsonToAll(remoteRxJson());
}

void webServer::remoteAfSync()
{
    const bool remote = remoteRxActive();
    if (remote && remoteAf_ < 0) {
        // radioAf_, not getCache: this can run inside a queue echo.
        remoteAf_ = remoteOwedAf_ >= 0 ? remoteOwedAf_ : radioAf_ >= 0 ? radioAf_ : 128;
        remoteAfRef_ = (rigCaps && rigCaps->manufacturer == manufFlexRadio)
            ? qBound(10, QSettings("wfweb", kReceiversGroup).value("Vote/FlexLevel", 50).toInt(), 100) : 50;
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: AF %1 is now only the volume of what is heard (as received at %2)")
                                              .arg(int(std::lround(remoteAf_ * 100.0 / 255.0))).arg(remoteAfRef_);
    } else if (!remote && remoteAf_ >= 0) {
        // AF is the radio's own again, where it was before (the vote moves
        // a Flex's; nothing else here does).
        remoteAf_ = -1;
        const int own = remoteOwedAf_ >= 0 ? remoteOwedAf_ : radioAf_;
        if (own >= 0) {
            QJsonObject u;
            u["type"] = "update";
            u["afGain"] = own;
            sendJsonToAll(u);
        }
        // Posted: this can run inside receiveCache (a band change), where a
        // queue call can deadlock on an echo.
        QMetaObject::invokeMethod(this, [this]() { remoteGiveBack(); }, Qt::QueuedConnection);
    }
    if (voter_) voter_->setVolume(remoteAfGain());
}

void webServer::remoteOwe(int &what, const char *name, int value)
{
    what = value;
    if (remoteOwedKey_.isEmpty()) return;
    QSettings st("wfweb", kReceiversGroup);
    if (value >= 0) st.setValue(remoteOwedKey_ + QLatin1String(name), value);
    else st.remove(remoteOwedKey_ + QLatin1String(name));
}

// Another radio, or none: what the last one is owed stays in the settings.
void webServer::remoteOwedLoad()
{
    remoteOwedWait_ = false;
    voteFlexAf_ = -1;
    if (!rigCaps) {
        radioAf_ = remoteOwedAf_ = voteHeldAgc_ = voteHeldRf_ = -1;
        remoteOwedKey_.clear();
        remoteRigReady_ = false;
        return;
    }
    QString model = rigCaps->modelName;
    model.replace(QLatin1Char('/'), QLatin1Char('_'));
    remoteOwedKey_ = QStringLiteral("Owed/%1/%2/").arg(pagePrefsRadioKey(), model);
    QSettings st("wfweb", kReceiversGroup);
    remoteOwedAf_ = st.value(remoteOwedKey_ + "Af", -1).toInt();
    voteHeldAgc_ = st.value(remoteOwedKey_ + "Agc", -1).toInt();
    voteHeldRf_ = st.value(remoteOwedKey_ + "Rf", -1).toInt();
    if (remoteRigReady_) remoteRigTalks();
}

// The radio is there and takes settings: what it is owed from before its link
// went. Posted: this runs inside receiveCache, where a queue call can deadlock.
void webServer::remoteRigTalks()
{
    remoteRigReady_ = true;
    // The radio's AF as it stands. A release and reconnect of the same radio
    // forgets radioAf_ (remoteOwedLoad) while the cache keeps the value, and
    // the cache says nothing when the radio reports the same level again:
    // the vote then never set the radio's level or learned it (1.0.329, the
    // radio came out 9 dB under the receivers all evening).
    QMetaObject::invokeMethod(this, [this]() {
        if (radioAf_ >= 0 || !queue || !remoteRigReady_) return;
        const cacheItem c = queue->getCache(funcAfGain, 0);
        if (c.value.isValid()) radioAf_ = qBound(0, c.value.toInt(), 255);
    }, Qt::QueuedConnection);
    if (remoteOwedAf_ >= 0 || voteHeldAgc_ >= 0 || voteHeldRf_ >= 0)
        QMetaObject::invokeMethod(this, [this]() { remoteGiveBack(); }, Qt::QueuedConnection);
}

// The radio's AF from before the vote moved it, and the AGC and RF gain asked
// for while it voted. Never from inside receiveCache.
bool webServer::remoteGiveBack()
{
    if (voteRadioWanted() || remoteOwedWait_ || !remoteRigReady_ || !queue || !rigCaps || (lanMode && !lanConnected)) return false;
    const int af = remoteOwedAf_, agc = voteHeldAgc_, rf = voteHeldRf_;
    if (af < 0 && agc < 0 && rf < 0) return false;
    if (af >= 0) remoteOwe(remoteOwedAf_, "Af", -1);
    if (agc >= 0) remoteOwe(voteHeldAgc_, "Agc", -1);
    if (rf >= 0) remoteOwe(voteHeldRf_, "Rf", -1);
    if (af >= 0) queue->addUnique(priorityImmediate, queueItem(funcAfGain, QVariant::fromValue<ushort>(ushort(af)), false, 0));
    if (agc >= 0) queue->add(priorityImmediate, queueItem(funcAGC, QVariant::fromValue<uchar>(uchar(agc)), false, 0));
    if (rf >= 0) queue->addUnique(priorityImmediate, queueItem(funcRfGain, QVariant::fromValue<ushort>(ushort(rf)), false, 0));
    qCInfo(logWebServer).noquote() << "Remote RX: back to the radio:" << (af >= 0 ? QStringLiteral("AF %1").arg(af) : QString())
                                   << (agc >= 0 ? QStringLiteral("AGC %1").arg(agc) : QString())
                                   << (rf >= 0 ? QStringLiteral("AGC threshold / RF gain %1").arg(rf) : QString());
    return true;
}

double webServer::remoteAfGain() const
{
    if (remoteAf_ < 0) return 1.0;
    if (remoteAf_ == 0) return 0.0;
    const double af100 = remoteAf_ * 100.0 / 255.0;
    return std::pow(10.0, qBound(-60.0, af100 - remoteAfRef_, 12.0) / 20.0);
}

void webServer::remoteAfSet(int val)
{
    remoteAf_ = qBound(0, val, 255);
    if (voter_) voter_->setVolume(remoteAfGain());
    QJsonObject u;
    u["type"] = "update";
    u["afGain"] = remoteAf_;
    sendJsonToAll(u);
}

bool webServer::remoteRxActive() const
{
    if (remoteRxId_.isEmpty() || remoteParked_) return false;
    return remoteRxId_ == kVoteId ? bool(voter_) : remoteRx_ != nullptr;
}

bool webServer::voteActive() const
{
    return remoteRxId_ == kVoteId && !remoteParked_ && voter_;
}

bool webServer::remoteInBand() const
{
    // 0 = no frequency yet: not a reason to refuse.
    return remoteHz_ == 0 || (remoteHz_ >= 1800000 && remoteHz_ <= 29700000);
}

void webServer::remoteRxApplyBand()
{
    if (remoteRxId_.isEmpty()) return;
    const bool park = !remoteInBand();
    if (park == remoteParked_) return;
    remoteParked_ = park;
    if (park) {
        if (remoteRxId_ == kVoteId) stopVote();
        else if (remoteRx_) remoteRx_->stop();
        qCInfo(logWebServer).noquote() << "Remote RX: paused -" << remoteHz_ << "Hz is outside 160 m - 10 m, the radio's receiver is heard";
    } else if (remoteRxId_ == kVoteId) {
        qCInfo(logWebServer).noquote() << "Remote RX: back in 160 m - 10 m, voting again";
        if (!startVote(nullptr)) { remoteRxId_.clear(); remoteParked_ = false; }
    } else {
        RemoteRx::Receiver r;
        if (!readReceiver(remoteRxId_, r) || !remoteRx_) { remoteRxId_.clear(); remoteParked_ = false; broadcastRemoteRx(); return; }
        qCInfo(logWebServer).noquote() << "Remote RX: back in 160 m - 10 m, reconnecting" << r.name;
        remoteRx_->start(r, reporterCallsign, int(rigSampleRate),
                         RemoteRxProto::tuneFor(remoteMode_, remoteHz_, remoteEdges_, remoteLo_, remoteHi_, remoteWidth_),
                         remoteCwPitch_);
    }
    broadcastRemoteRx();
}

bool webServer::remoteTxNow() const
{
    return nnrTx_ || remoteAir_ || txHeld() || packetTxBusy || ysfTxOn;
}

// What is heard is late: the radio's own audio by the 300 ms allowed for its
// report and its link, the voted audio by as long as the vote holds the radio
// besides, a remote receiver by its own way here (an UberSDR says how much,
// else 700 ms). The end of this station's own over is still in it that long.
int webServer::remoteMuteTailMs() const
{
    const auto receiver = [](const RemoteRx *rx) {
        const int late = rx ? rx->lateMs() : -1;
        return late < 0 ? 700 : qMax(100, late) + 200;
    };
    double ms = 300.0;
    if (voteActive()) {
        const bool radio = voteRadio_ >= 0 && voteRadio_ < voteMembers_.size() && voter_->stat(voteRadio_).live;
        if (radio) {
            ms += voter_->stat(voteRadio_).bufferMs + 20.0;
        } else {
            for (int i = 0; i < voteMembers_.size(); ++i) {
                const RxVoter::Stat st = voter_->stat(i);
                if (voteMembers_[i].rx && st.live && !st.late)
                    ms = qMax(ms, receiver(voteMembers_[i].rx) + double(st.bufferMs) + 20.0);
            }
        }
    } else if (remoteRxActive()) {
        ms = receiver(remoteRx_);
    }
    return int(qBound(300.0, ms, 3000.0));
}

void webServer::ensureRemoteTuneTimer()
{
    if (remoteTuneTimer_) return;
    remoteTuneTimer_ = new QTimer(this);
    remoteTuneTimer_->setSingleShot(true);
    remoteTuneTimer_->setInterval(100);   // coalesce a tuning knob (UberSDR rate-limits)
    connect(remoteTuneTimer_, &QTimer::timeout, this, [this]() {
        if (!remoteRxActive()) return;
        const RemoteRxProto::Tune t = RemoteRxProto::tuneFor(remoteMode_, remoteHz_, remoteEdges_, remoteLo_, remoteHi_, remoteWidth_);
        if (voteActive()) {
            voter_->setPassband(t.lo, t.hi);
            voteHoldUpdate();
            for (int i = 0; i < voteMembers_.size(); ++i) {
                RemoteRx *rx = voteMembers_[i].rx;
                if (!rx) continue;
                // The tuning check measured the other sideband or band.
                const RemoteRxProto::Tune was = rx->dialTune();
                if (was.mode != t.mode || RemoteRxProto::bandOf(was.hz) != RemoteRxProto::bandOf(t.hz)) voter_->resetTune(i);
                rx->tune(t, remoteCwPitch_);
            }
        } else if (remoteRx_) {
            remoteRx_->tune(t, remoteCwPitch_);
        }
    });
}

void webServer::selectRemoteRx(const QString &id, QWebSocket *by)
{
    if (id == remoteRxId_) return;
    const QString who = by ? clientLabel(by) : QStringLiteral("server");
    auto refuse = [&](const QString &text) {
        QJsonObject e;
        e["type"] = "remoteRxRefused";
        e["text"] = text;
        if (by) sendJsonTo(by, e);
    };
    RemoteRx::Receiver r;
    if (id == kVoteId) {
        if (!rigSampleRate) { refuse("The radio's audio is not running yet"); return; }
        const QJsonObject v = voteConfigJson();
        if (v["members"].toArray().size() + (v["radio"].toBool() ? 1 : 0) < 2) {
            refuse("Pick at least two receivers to vote between");
            return;
        }
    } else if (!id.isEmpty()) {
        if (!readReceiver(id, r)) return;
        if (!rigSampleRate) { refuse("The radio's audio is not running yet"); return; }
    }

    // Leave what was selected.
    if (remoteRxId_ == kVoteId) stopVote();
    else if (remoteRx_) remoteRx_->stop();
    remoteRxId_.clear();
    remoteParked_ = false;

    if (id.isEmpty()) {
        qCInfo(logWebServer).noquote() << "Remote RX: back to the radio's receiver, by" << who;
        broadcastRemoteRx();
        return;
    }
    ensureRemoteTuneTimer();
    remoteRxId_ = id;
    remoteParked_ = !remoteInBand();
    if (id == kVoteId) {
        qCInfo(logWebServer).noquote() << "Remote RX: voting, selected by" << who;
        if (remoteParked_)
            qCInfo(logWebServer).noquote() << "Remote RX: paused -" << remoteHz_ << "Hz is outside 160 m - 10 m, the radio's receiver is heard";
        else if (!startVote(by)) { remoteRxId_.clear(); remoteParked_ = false; }
        broadcastRemoteRx();
        return;
    }
    if (!remoteRx_) {
        remoteRx_ = new RemoteRx(this);
        connect(remoteRx_, &RemoteRx::audio, this, &webServer::onRemoteRxAudio);
        connect(remoteRx_, &RemoteRx::stateChanged, this, &webServer::broadcastRemoteRx);
        connect(remoteRx_, &RemoteRx::level, this, [this](float db, bool dbm) {
            if (voteActive()) return;
            QJsonObject o;
            o["type"] = "remoteRxLevel";
            o["db"] = std::round(db * 10.0) / 10.0;
            o["dbm"] = dbm;
            sendJsonToAll(o);
        });
    }
    qCInfo(logWebServer).noquote() << "Remote RX:" << r.name << "(" + r.kind + ")" << "selected by" << who;
    if (remoteParked_) {
        qCInfo(logWebServer).noquote() << "Remote RX: paused -" << remoteHz_ << "Hz is outside 160 m - 10 m, the radio's receiver is heard";
        broadcastRemoteRx();
        return;
    }
    remoteRx_->start(r, reporterCallsign, int(rigSampleRate),
                     RemoteRxProto::tuneFor(remoteMode_, remoteHz_, remoteEdges_, remoteLo_, remoteHi_, remoteWidth_),
                     remoteCwPitch_);
    broadcastRemoteRx();
}

void webServer::remoteRxRetune()
{
    if (remoteRxActive() && remoteTuneTimer_ && !remoteTuneTimer_->isActive()) remoteTuneTimer_->start();
}

void webServer::onRemoteRxAudio(QByteArray pcm)
{
    if (!remoteRxActive() || voteActive() || pcm.isEmpty()) return;
    // AF is the volume of a remote receiver too (the vote applies it itself).
    // A data mode gets it as it came, at most turned down: no gain, no limiter.
    const double g = remoteForData() ? qMin(1.0, remoteAfGain()) : remoteAfGain();
    if (!remoteLim_ || remoteLimRate_ != int(rigSampleRate)) {
        remoteLimRate_ = int(rigSampleRate);
        remoteLim_.reset(new PeakLimiter(remoteLimRate_));
    }
    int16_t *p = reinterpret_cast<int16_t *>(pcm.data());
    const int n = int(pcm.size() / 2);
    for (int i = 0; i < n; ++i) p[i] = int16_t(std::lround(remoteForData() ? p[i] * g : remoteLim_->process(p[i] * g)));
    remoteRxOut(pcm);
}

void webServer::remoteRxOut(QByteArray pcm)
{
    // While transmitting the remote receiver hears this station, loud: with
    // MUTE ON TX it goes silent (the stream keeps running, so the browser's
    // buffer and the decoders carry on) until the over's end has gone by
    // in what is heard (remoteMuteTailMs).
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (remoteTxNow()) remoteTxAt_ = now;
    if (remoteMuteTx_ && remoteTxAt_ && now - remoteTxAt_ < remoteMuteTailMs()) pcm.fill(0);
    audioPacket pkt;
    pkt.data = pcm;
    pkt.time = QTime::currentTime();
    pkt.seq = audioSeq;
    pkt.sent = 0;
    pkt.volume = 1.0;
    if (ysfEnabled) { emit sendToYsfRx(pkt); return; }
    if (freedvEnabled && !freedvMonitor) {
        if (isRadeMode(freedvModeName)) emit sendToRadeRx(pkt);
        else emit sendToFreeDVRx(pkt);
        return;
    }
    deliverRxPcm(pkt);
}

// ---- Receiver voting ----

QJsonObject webServer::voteConfigJson() const
{
    QSettings st("wfweb", kReceiversGroup);
    QJsonObject v;
    QJsonArray members;
    const QStringList ids = st.value("Vote/Members").toStringList();
    for (const QString &id : ids) members.append(id);
    v["members"] = members;
    v["radio"] = st.value("Vote/Radio", true).toBool();
    v["decide"] = st.value("Vote/Decide", 1.0).toDouble();
    v["hold"] = st.value("Vote/Hold", 1.2).toDouble();
    v["good"] = voteGoodDb(st);
    v["match"] = st.value("Vote/Match", true).toBool();
    v["lock"] = voteLockId_;
    v["max"] = kVoteMaxRemote;
    return v;
}

bool webServer::startVote(QWebSocket *by)
{
    stopVote();
    const QJsonObject cfg = voteConfigJson();
    voter_.reset(new RxVoter(int(rigSampleRate)));
    RxVoter::Settings vs;
    vs.decideS = cfg["decide"].toDouble();
    vs.holdS = cfg["hold"].toDouble();
    vs.match = cfg["match"].toBool();
    vs.goodDb = cfg["good"].toDouble();
    voter_->setSettings(vs);
    voter_->setVolume(remoteAfGain());
    const RemoteRxProto::Tune t = RemoteRxProto::tuneFor(remoteMode_, remoteHz_, remoteEdges_, remoteLo_, remoteHi_, remoteWidth_);
    voter_->setPassband(t.lo, t.hi);
    syncVoteMembers();
    if (voteMembers_.size() < 2) {
        stopVote();
        QJsonObject e;
        e["type"] = "remoteRxRefused";
        e["text"] = "Pick at least two receivers to vote between";
        if (by) sendJsonTo(by, e);
        return false;
    }
    voteHoldUpdate();
    votePace_ = new QTimer(this);
    votePace_->setTimerType(Qt::PreciseTimer);
    votePace_->setInterval(10);
    connect(votePace_, &QTimer::timeout, this, &webServer::voteTick);
    voteStatus_ = new QTimer(this);
    voteStatus_->setInterval(250);
    connect(voteStatus_, &QTimer::timeout, this, &webServer::broadcastVote);
    voteClock_.start();
    votePulled_ = 0;
    votePace_->start();
    voteStatus_->start();
    QStringList names;
    for (const VoteMember &m : voteMembers_) names << m.name;
    qCInfo(logWebServer).noquote() << "Remote RX: voting between" << names.join(", ");
    return true;
}

int webServer::voteIndexOf(const RemoteRx *rx) const
{
    for (int i = 0; i < voteMembers_.size(); ++i)
        if (rx && voteMembers_[i].rx == rx) return i;
    return -1;
}

// Members come and go one by one: the others keep their connection and their
// place in the line-up (every change used to connect them all afresh).
void webServer::syncVoteMembers()
{
    if (!voter_) return;
    QStringList want;
    const QJsonObject cfg = voteConfigJson();
    if (cfg["radio"].toBool()) want << kVoteRadio;
    RemoteRx::Receiver r;
    int remotes = 0;
    for (const QJsonValue &v : cfg["members"].toArray())
        if (remotes < kVoteMaxRemote && readReceiver(v.toString(), r)) { want << r.id; ++remotes; }
    const auto drop = [](auto &list, int i) { if (i < list.size()) list.removeAt(i); };
    for (int i = voteMembers_.size() - 1; i >= 0; --i) {
        if (want.contains(voteMembers_[i].id)) continue;
        if (RemoteRx *rx = voteMembers_[i].rx) {
            rx->disconnect(this);
            rx->stop();
            rx->deleteLater();
        }
        voteMembers_.removeAt(i);
        voter_->removeMember(i);
        drop(voteLoggedAlign_, i); drop(voteLoggedLost_, i); drop(voteLoggedLate_, i); drop(voteLoggedStall_, i);
        drop(voteSlowMs_, i); drop(voteSlowSince_, i); drop(voteSlowLogged_, i);
    }
    const RemoteRxProto::Tune t = RemoteRxProto::tuneFor(remoteMode_, remoteHz_, remoteEdges_, remoteLo_, remoteHi_, remoteWidth_);
    for (const QString &id : want) {
        if (std::any_of(voteMembers_.begin(), voteMembers_.end(), [&](const VoteMember &m) { return m.id == id; })) continue;
        VoteMember m;
        m.id = id;
        m.name = QStringLiteral("the radio");
        if (id != kVoteRadio) {
            if (!readReceiver(id, r)) continue;
            m.name = r.name;
            m.kind = r.kind;
            m.rx = new RemoteRx(this);
        }
        voteMembers_.append(m);
        // MATCH: an UberSDR's audio has been through ka9q-radio's AGC already;
        // the radio's and a KiwiSDR's get it in the voter.
        voter_->setNeedsMatch(voter_->addMember(), m.kind != QLatin1String("uber"));
        RemoteRx *rx = m.rx;
        if (!rx) continue;
        connect(rx, &RemoteRx::audio, this, [this, rx](QByteArray pcm) { votePush(voteIndexOf(rx), pcm); });
        connect(rx, &RemoteRx::stateChanged, this, [this, rx]() {
            const int i = voteIndexOf(rx);
            if (i < 0) return;
            // A new connection is a new stream: line it up again.
            if (rx->state() == RemoteRx::Listening && voteMembers_[i].lastState != RemoteRx::Listening && voter_)
                voter_->reset(i);
            voteMembers_[i].lastState = rx->state();
        });
        rx->start(r, reporterCallsign, int(rigSampleRate), t, remoteCwPitch_);
    }
    voteRadio_ = -1;
    int lock = -1;
    for (int i = 0; i < voteMembers_.size(); ++i) {
        if (voteMembers_[i].id == kVoteRadio) voteRadio_ = i;
        if (voteMembers_[i].id == voteLockId_) lock = i;
    }
    voter_->setHome(voteRadio_);          // GOOD ENOUGH keeps the radio
    voter_->setLock(lock);
}

// The saved members changed (the MEMBERS tiles, a receiver removed from the
// list): the vote carries on with who is left, and ends under two.
void webServer::voteMembersChanged(QWebSocket *by)
{
    if (remoteRxId_ != kVoteId) return;
    const QJsonObject v = voteConfigJson();
    if (v["members"].toArray().size() + (v["radio"].toBool() ? 1 : 0) < 2) { selectRemoteRx(QString(), by); return; }
    if (remoteParked_ || !voter_) return;
    syncVoteMembers();
    if (voteRadio_ < 0) {                 // the radio is out of it: its own settings back
        voteFlexAf_ = -1;
        remoteGiveBack();
    }
    broadcastVote();
}

void webServer::voteHoldUpdate()
{
    if (!voteActive()) return;
    const RemoteRxProto::Tune t = RemoteRxProto::tuneFor(remoteMode_, remoteHz_, remoteEdges_, remoteLo_, remoteHi_, remoteWidth_);
    QString hold;
    if (remoteForData()) hold = QStringLiteral("digital");
    else if (t.mode.startsWith(QLatin1String("cw")) || t.hi - t.lo < 1000) hold = QStringLiteral("cw");
    voter_->setHold(!hold.isEmpty());
    if (hold == voteHold_) return;
    voteHold_ = hold;
    qCInfo(logWebServer).noquote() << (hold.isEmpty() ? "Remote RX: voting on voice again"
                                       : hold == "cw" ? "Remote RX: CW - not voting, one receiver is kept"
                                                      : "Remote RX: a digital mode - not voting, one receiver is kept");
}

bool webServer::voteHolds(funcs f, int value)
{
    if (!voteActive() || voteRadio_ < 0) return false;
    if (f == funcAGC) remoteOwe(voteHeldAgc_, "Agc", value);
    else remoteOwe(voteHeldRf_, "Rf", value);
    qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: the radio's %1 is held while voting - set to %2 when the vote ends")
        .arg(f == funcAGC ? QStringLiteral("AGC") : QStringLiteral("AGC threshold / RF gain")).arg(value);
    QJsonObject m;
    m["type"] = "voteHeld";
    m["what"] = f == funcAGC ? "agc" : "rfGain";
    sendJsonToAll(m);
    return true;
}

void webServer::stopVote()
{
    voteFlexAf_ = -1;
    // Posted: stopVote can run inside a queue echo (receiveCache).
    QMetaObject::invokeMethod(this, [this]() { remoteGiveBack(); }, Qt::QueuedConnection);
    voteHold_.clear();
    for (VoteMember &m : voteMembers_)
        if (m.rx) {
            m.rx->disconnect(this);
            m.rx->stop();
            m.rx->deleteLater();
        }
    voteMembers_.clear();
    voteRadio_ = -1;
    if (votePace_) { votePace_->stop(); votePace_->deleteLater(); votePace_ = nullptr; }
    if (voteStatus_) { voteStatus_->stop(); voteStatus_->deleteLater(); voteStatus_ = nullptr; }
    voter_.reset();
    voteLoggedPick_ = ~uint64_t(0);
    voteLoggedOver_ = false;
    voteLoggedAlign_.clear(); voteLoggedLost_.clear();
    voteSeen_.clear(); voteSeenDue_ = 0; voteLoggedShared_ = 0;
    voteLoggedLate_.clear();
    voteLoggedStall_.clear();
    voteSlowMs_.clear();
    voteSlowSince_.clear();
    voteSlowLogged_.clear();
    voteSlowAt_ = 0;
    voteTimingAt_ = 0;
    voteHoldMs_ = 0.0;
}

void webServer::votePush(int member, const QByteArray &pcm)
{
    if (!voteActive() || member < 0 || member >= voteMembers_.size() || pcm.size() < 2) return;
    const int16_t *x = reinterpret_cast<const int16_t *>(pcm.constData());
    const int n = int(pcm.size() / 2);
    voter_->push(member, x, n);
    // A data mode: the receiver kept is passed on as it came. The vote's band
    // filter, levelling, treble shelf and read speed (up to 0.3 %) are for voice.
    if (remoteForData() && member == voter_->heard()) {
        const double g = qMin(1.0, remoteAfGain());
        QByteArray raw(pcm);
        int16_t *y = reinterpret_cast<int16_t *>(raw.data());
        for (int i = 0; i < n && g < 1.0; ++i) y[i] = int16_t(std::lround(y[i] * g));
        remoteRxOut(raw);
    }
    for (int i = 0; i < n; i += 16)
        if (x[i]) { voteInAt_ = QDateTime::currentMSecsSinceEpoch(); break; }
}

// The vote putting out digital silence for 2 s while its members bring
// audio is the vote stuck, not the band quiet (a receiver's hiss is never
// zeros): logged with its state, and started over, as turning VOTE off and
// on did (1.0.267: 10 s of silence). Its silence before the volume: AF 0 is
// not a fault. Once a minute at most.
void webServer::voteWatchdog(const QByteArray &out, bool paused)
{
    const int n = int(out.size() / 2);
    const bool zero = n > 0 && voter_->silent();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!zero || paused || remoteTxNow() || now - voteInAt_ > 500) { voteOutZeroMs_ = 0; return; }
    voteOutZeroMs_ += qint64(n) * 1000 / qMax(1, int(rigSampleRate));
    voteOutZeroPeakMs_ = qMax(voteOutZeroPeakMs_, voteOutZeroMs_);
    if (voteOutZeroMs_ < 2000 || voteRestarting_ || (voteRestartAt_ && now - voteRestartAt_ < 60000)) return;
    voteRestarting_ = true;
    voteRestartAt_ = now;
    qCWarning(logWebServer).noquote() << QStringLiteral("Remote RX: the vote put out digital silence for %1 ms while its receivers had audio - starting it over. State: %2")
                                             .arg(voteOutZeroMs_).arg(QString::fromStdString(voter_->debugState()));
    // Posted: not from inside voteTick, which is still using the voter.
    QMetaObject::invokeMethod(this, [this]() {
        voteRestarting_ = false;
        voteOutZeroMs_ = 0;
        if (!voteActive() || remoteRxId_ != kVoteId) return;
        stopVote();
        if (!startVote(nullptr)) { remoteRxId_.clear(); remoteParked_ = false; }
        broadcastRemoteRx();
    }, Qt::QueuedConnection);
}

void webServer::voteTick()
{
    if (!voteActive()) return;
    const int rate = int(rigSampleRate);
    const int hop = rate / 50;
    const qint64 want = voteClock_.nsecsElapsed() / 1000 * rate / 1000000;
    qint64 due = want - votePulled_;
    if (due > rate / 2) {                    // the thread stalled: carry on from now, no burst
        // (The voter jumps its clock ahead at its next re-measure, so the
        // receivers are not held this much longer for a minute after.)
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote clock stalled %1 ms - the web thread was busy; that audio is skipped")
                                              .arg((due - hop) * 1000 / rate);
        votePulled_ = want - hop;
        due = hop;
    }
    if (due < hop) return;
    const int n = int(due / hop) * hop;
    QByteArray pcm(n * 2, Qt::Uninitialized);
    const bool paused = remoteTxNow() || (remoteTxAt_ && QDateTime::currentMSecsSinceEpoch() - remoteTxAt_ < remoteMuteTailMs());
    voter_->setPaused(paused);
    voter_->pull(reinterpret_cast<int16_t *>(pcm.data()), n);
    votePulled_ += n;
    voteWatchdog(pcm, paused);
    if (!remoteForData()) remoteRxOut(pcm);  // else votePush has passed it on
    voteLog();
}

// One line per pick and per over's end, so a log shows what was heard and why.
// Which receiver makes the vote late: the one that arrives well after all
// the others holds every receiver (the radio too) back by that much, and a
// receiver whose stream keeps stalling by the stall it is waited out for.
// Shown on the page (VOTE row, scope line) and logged, so it can be taken out.
// GOOD ENOUGH in true dB (Vote/GoodDb). Before 1.0.259 it was on the voter's
// compressed pitch-strength scale (Vote/Good: 9 / 12 / 15, about 12 / 20 /
// 25 true dB), carried over once.
double webServer::voteGoodDb(QSettings &st)
{
    if (st.contains("Vote/GoodDb")) return st.value("Vote/GoodDb").toDouble();
    double db = 20.0;
    if (st.contains("Vote/Good")) {
        const double old = st.value("Vote/Good").toDouble();
        db = old <= 0.0 ? 0.0 : old <= 9.0 ? 12.0 : old <= 12.0 ? 20.0 : 25.0;
    }
    st.setValue("Vote/GoodDb", db);
    return db;
}

// A receiver's row goes grey on the page when no audio comes from it, or when
// no voice has been heard on it: one line when that starts and when it ends,
// several receivers at once in one line, with the reason.
void webServer::voteStateLog(qint64 now)
{
    constexpr qint64 kNoVoiceMs = 10000, kGatherMs = 1000;
    if (remoteTxNow() || (remoteTxAt_ && now - remoteTxAt_ < 2000)) {      // on the air: nobody is expected to hear
        for (VoteSeen &s : voteSeen_) if (s.voiceAt) s.voiceAt = now;
        return;
    }
    for (int i = 0; i < voteMembers_.size(); ++i) {
        const RxVoter::Stat st = voter_->stat(i);
        VoteSeen &s = voteSeen_[voteMembers_[i].id];
        if (st.live) s.liveAt = now;
        if (st.voiced) s.voiceAt = now;
        if (!s.liveAt) continue;                                           // still connecting
        const int state = !st.live ? 2 : s.voiceAt && now - s.voiceAt > kNoVoiceMs ? 1 : 0;
        if (state == s.now) continue;
        s.now = state;
        if (!voteSeenDue_) voteSeenDue_ = now + kGatherMs;
    }
    const uint64_t shared = voter_->sharedStalls();
    if (shared != voteLoggedShared_ && !voteSeenDue_) voteSeenDue_ = now + kGatherMs;
    if (!voteSeenDue_ || now < voteSeenDue_) return;
    voteSeenDue_ = 0;
    QStringList noAudio, noVoice, back;
    for (const VoteMember &m : voteMembers_) {
        VoteSeen &s = voteSeen_[m.id];
        if (s.now == s.said) continue;
        const QString why = m.rx && !m.rx->detail().isEmpty() ? QStringLiteral(" [%1]").arg(m.rx->detail()) : QString();
        const QString after = s.since ? QStringLiteral(" after %1 s").arg((now - s.since) / 1000) : QString();
        if (s.now == 2) noAudio << m.name + why;
        else if (s.now == 1) noVoice << m.name;
        else back << m.name + after;
        if (s.said == 0) s.since = now;
        s.said = s.now;
    }
    if (!noAudio.isEmpty())
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote - no audio from %1%2").arg(noAudio.join(", "),
            noAudio.size() > 1 ? QStringLiteral(" - at the same moment, so more likely the network they share than the receivers") : QString());
    if (!noVoice.isEmpty())
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote - no voice heard for 10 s on %1 (its audio still comes)").arg(noVoice.join(", "));
    if (!back.isEmpty())
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote - back: %1").arg(back.join(", "));
    if (shared != voteLoggedShared_) {
        voteLoggedShared_ = shared;
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote - several receivers' audio stopped at the same moment (up to %1 ms): the network they share, not the receivers")
                                              .arg(double(voter_->lastSharedGapMs()), 0, 'f', 0);
    }
}

void webServer::voteSlowUpdate()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - voteSlowAt_ < 250) return;
    voteSlowAt_ = now;
    voteStateLog(now);
    voteHoldUpdate();
    // R8: a remote receiver whose voice comes out pitched off the radio's is
    // tuned off it (an SDR's reference, a Flex's own offset): its dial is
    // moved by that much, at most every 20 s, and measured again.
    for (int i = 0; i < voteMembers_.size(); ++i) {
        VoteMember &vm = voteMembers_[i];
        if (!vm.rx || now - vm.retunedAt < 20000) continue;
        const RxVoter::Stat st = voter_->stat(i);
        if (!st.tuneKnown || std::fabs(st.tuneHz) < 8.f) continue;
        const int off = qBound(-300, vm.rx->tuneOffset() + RemoteRxProto::dialStep(vm.rx->dialTune().mode, int(std::lround(st.tuneHz))), 300);
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: %1 sounds %2 Hz %3 than the radio - its dial moved %4 Hz (now %5 Hz off the radio's)")
            .arg(vm.name).arg(double(std::fabs(st.tuneHz)), 0, 'f', 0).arg(st.tuneHz > 0 ? QStringLiteral("higher") : QStringLiteral("lower"))
            .arg(off - vm.rx->tuneOffset()).arg(off);
        vm.rx->setTuneOffset(off);
        voter_->resetTune(i);
        vm.retunedAt = now;
    }
    const int n = voteMembers_.size();
    voteSlowMs_.resize(n);
    voteSlowSince_.resize(n);
    voteSlowLogged_.resize(n);
    QVector<float> raw(n, 0.f);
    int slowest = -1, others = 0;
    float lo = 1e9f;
    for (int i = 0; i < n; ++i) {
        const RxVoter::Stat st = voter_->stat(i);
        if (!st.live || st.late) continue;
        ++others;
        if (st.delayMs < lo) { lo = st.delayMs; slowest = i; }
    }
    // The lag is against the radio heard alone: the remote receiver that
    // arrives last holds the radio (and every other receiver) back by as much
    // as it trails the radio. The radio itself is never flagged - when it is
    // the last to arrive (its DSP and network audio take longer than most
    // SDRs') the others wait for it at no cost to the radio. Without the
    // radio in the vote, the last one costs what it trails the next.
    const bool radioRef = voteRadio_ >= 0 && voteRadio_ < n && [&]() {
        const RxVoter::Stat st = voter_->stat(voteRadio_);
        return st.live && !st.late;
    }();
    if (slowest >= 0 && slowest != voteRadio_) {
        float ref = 1e9f;
        if (radioRef) {
            ref = voter_->stat(voteRadio_).delayMs;
        } else if (others >= 2) {
            for (int i = 0; i < n; ++i) {
                if (i == slowest) continue;
                const RxVoter::Stat st = voter_->stat(i);
                if (st.live && !st.late) ref = (std::min)(ref, st.delayMs);
            }
        }
        if (ref < 1e8f) raw[slowest] = ref - lo;
    }
    const auto name = [this](int i) {
        return voteMembers_[i].rx ? voteMembers_[i].rx->receiver().name : QStringLiteral("the radio");
    };
    for (int i = 0; i < n; ++i) {
        const float r = raw[i];
        if (r >= 150.f) {
            if (!voteSlowSince_[i]) voteSlowSince_[i] = now;
            if (voteSlowMs_[i] > 0.f || now - voteSlowSince_[i] >= 3000) voteSlowMs_[i] = r;
        } else {
            voteSlowSince_[i] = 0;
            voteSlowMs_[i] = r < 100.f ? 0.f : (voteSlowMs_[i] > 0.f ? r : 0.f);
        }
        const float shown = voteSlowMs_[i];
        if (shown > 0.f && (voteSlowLogged_[i] <= 0.f || shown > voteSlowLogged_[i] + 150.f)) {
            voteSlowLogged_[i] = shown;
            qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: %1 is lagging the vote - every receiver is held %2 ms longer for it (it arrives after all the others)")
                .arg(name(i)).arg(double(shown), 0, 'f', 0);
        } else if (shown <= 0.f && voteSlowLogged_[i] > 0.f) {
            voteSlowLogged_[i] = 0.f;
            qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: %1 no longer lags the vote").arg(name(i));
        }
    }
}

void webServer::voteFlexLevel()
{
    if (!voter_ || !queue || !rigCaps || rigCaps->manufacturer != manufFlexRadio) return;
    if (voteRadio_ < 0 || voteRadio_ >= voteMembers_.size() || !voter_->settings().match) return;
    auto setLevel = [this](int v100, const QString &why) {
        const int before = voteFlexAf_ < 0 ? -1 : int(std::lround(voteFlexAf_ * 100.0 / 255.0));
        voteFlexAf_ = qBound(0, int(std::lround(v100 * 255.0 / 100.0)), 255);
        if (!why.isEmpty()) QSettings("wfweb", kReceiversGroup).setValue("Vote/FlexLevel", v100);
        queue->addUnique(priorityImmediate, queueItem(funcAfGain, QVariant::fromValue<ushort>(ushort(voteFlexAf_)), false, 0));
        voter_->resetRawLevel(voteRadio_);
        if (before < 0)
            qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: the Flex's audio level set to %1 for the vote (AF is the volume)").arg(v100);
        else
            qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: the Flex's audio level %1 -> %2 (%3)").arg(before).arg(v100).arg(why);
    };
    // What it has now goes back to it when the vote ends (remoteGiveBack).
    if (remoteOwedAf_ < 0) {
        if (radioAf_ < 0 || !remoteRigReady_) return;     // not reported yet
        remoteOwe(remoteOwedAf_, "Af", radioAf_);
    }
    // Where it ended up last time (the taper and the receivers' levels do
    // not change much), else 50.
    if (voteFlexAf_ < 0) { setLevel(qBound(10, QSettings("wfweb", kReceiversGroup).value("Vote/FlexLevel", 50).toInt(), 100), QString()); return; }
    // Only between overs: a step is heard least there (MATCH takes it up).
    double gap = 0.0;
    if (voter_->overActive() || !voter_->levelGap(voteRadio_, gap) || std::fabs(gap) < 1.5) return;
    const int cur = int(std::lround(voteFlexAf_ * 100.0 / 255.0));
    // Half the gap in level units (about 1 dB each), so an unknown taper
    // never overshoots; re-measured (5 s of speech) before the next step.
    int step = int(std::lround(gap / 2.0));
    if (step == 0) step = gap > 0 ? 1 : -1;
    step = qBound(-10, step, 10);
    const int next = qBound(10, cur + step, 100);
    if (next == cur) return;
    setLevel(next, QStringLiteral("its speech %1 dB %2 the receivers'")
                       .arg(std::fabs(gap), 0, 'f', 1).arg(gap > 0 ? "under" : "over"));
}

void webServer::voteLog()
{
    voteFlexLevel();
    voteSlowUpdate();
    const auto name = [this](int i) {
        return i >= 0 && i < voteMembers_.size() ? voteMembers_[i].name : QStringLiteral("?");
    };
    const RxVoter::Pick p = voter_->lastPick();
    if (p.member >= 0 && p.frame != voteLoggedPick_) {
        voteLoggedPick_ = p.frame;
        const auto db = [](float v) {
            return v <= -98.f ? QStringLiteral("no voice") : QStringLiteral("%1 dB").arg(double(v), 0, 'f', 1);
        };
        QString why = voter_->lock() >= 0 ? QStringLiteral("locked, ") : QString();
        why += QStringLiteral("SNR ") + db(p.snrDb);
        // GOOD ENOUGH goes by the home's SNR over the over so far (up to
        // 8 s), not the last second shown above: say which.
        if (p.good) why += QStringLiteral(" (good enough: %1 dB over the over so far)").arg(double(p.goodDb), 0, 'f', 1);
        if (p.next >= 0)
            why += QStringLiteral(", next best %1 %2").arg(name(p.next), db(p.nextDb));
        if (std::fabs(p.joinMs) >= 10.f)
            why += QStringLiteral(" (joined %1 ms %2 of the clock)").arg(std::lround(std::fabs(p.joinMs))).arg(p.joinMs > 0 ? QStringLiteral("ahead") : QStringLiteral("behind"));
        qCInfo(logWebServer).noquote() << (p.moved ? "Remote RX: vote moved to" : "Remote RX: vote picked")
                                       << name(p.member) << "-" << why;
    }
    // A member's line-up moved or its stream was started over: the place a
    // switch to it can double or drop a word.
    for (int i = 0; i < voteMembers_.size(); ++i) {
        const RxVoter::Stat st = voter_->stat(i);
        if (i >= voteLoggedStall_.size()) voteLoggedStall_.append(0.f);
        if ((st.stallMs > 0.f) != (voteLoggedStall_[i] > 0.f) || st.stallMs > voteLoggedStall_[i] + 50.f) {
            if (st.stallMs > 0.f)
                qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: %1 keeps stalling - its audio stops and bursts back (the worst %2 ms); "
                                                                 "nobody waits for it: it loses the vote while its audio is stopped")
                                                      .arg(name(i)).arg(double(st.stallMs), 0, 'f', 0);
            else
                qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: %1 no longer stalls (none for 2 min)").arg(name(i));
            voteLoggedStall_[i] = st.stallMs;
        }
        if (i >= voteLoggedLate_.size()) voteLoggedLate_.append(st.lateChanges);
        if (st.lateChanges != voteLoggedLate_[i]) {
            voteLoggedLate_[i] = st.lateChanges;
            if (st.late)
                qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote stops waiting for %1 - it arrives %2 ms after the others "
                                                                 "and was not heard for 30 s (scored, not picked, until it is clearly the best)")
                                                      .arg(name(i)).arg(double(st.lateMs), 0, 'f', 0);
            else
                qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote waits for %1 again").arg(name(i));
        }
        if (i >= voteLoggedAlign_.size()) {
            voteLoggedAlign_.append({st.realigns, st.restarts});
            continue;
        }
        QPair<uint32_t, uint32_t> &seen = voteLoggedAlign_[i];
        if (st.realigns != seen.first)
            qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote re-lined %1 by %2 ms (now held %3 ms)")
                                                  .arg(name(i)).arg(double(st.realignMs), 0, 'f', 0).arg(double(st.delayMs), 0, 'f', 0);
        if (st.restarts != seen.second) {
            const bool lost = st.lostN != voteLoggedLost_.value(i);
            if (lost)
                qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote restarted %1 - about %2 ms of its audio was lost on the way (not late); it is lined up again")
                                                      .arg(name(i)).arg(double(st.lostMs), 0, 'f', 0);
            else
                qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote restarted %1 - its audio ran too far behind or ahead (buffer %2 ms)")
                                                      .arg(name(i)).arg(double(st.bufferMs), 0, 'f', 0);
            if (voteLoggedLost_.size() <= i) voteLoggedLost_.resize(i + 1);
            voteLoggedLost_[i] = st.lostN;
        }
        seen = {st.realigns, st.restarts};
    }
    // Latency, 10 s in and then every minute: how long each member is held
    // (from its arrival to being played), which one sets the pace, and what
    // voting adds to the radio heard alone (its hold + MATCH's 20 ms frame).
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!voteTimingAt_) voteTimingAt_ = nowMs + 10000;
    if (nowMs >= voteTimingAt_) {
        voteTimingAt_ = nowMs + 60000;
        QStringList held;
        int slowest = -1;
        float slowMs = 1e9f;
        for (int i = 0; i < voteMembers_.size(); ++i) {
            const RxVoter::Stat st = voter_->stat(i);
            if (!st.live) { held << QStringLiteral("%1 no audio").arg(name(i)); continue; }
            if (st.late) { held << QStringLiteral("%1 not waited for (%2 ms late)").arg(name(i)).arg(double(st.lateMs), 0, 'f', 0); continue; }
            held << QStringLiteral("%1 %2 ms").arg(name(i)).arg(double(st.bufferMs), 0, 'f', 0);
            if (st.delayMs < slowMs) { slowMs = st.delayMs; slowest = i; }
        }
        QString tail;
        if (slowest >= 0) tail = QStringLiteral(" (the slowest: %1)").arg(name(slowest));
        if (voteRadio_ >= 0 && voteRadio_ < voteMembers_.size() && voter_->stat(voteRadio_).live)
            tail += QStringLiteral("; voting adds about %1 ms to %2 heard alone")
                        .arg(double(voter_->stat(voteRadio_).bufferMs) + 20.0, 0, 'f', 0).arg(name(voteRadio_));
        tail += QStringLiteral("; fine line-up %1 of %2 (last %3 ms from the coarse); %4 moves off a receiver that ran dry; %5 gaps several receivers had at once (a shared cause, not counted as stalls)")
                    .arg(voter_->fineOk()).arg(voter_->fineTried()).arg(double(voter_->fineResidMs()), 0, 'f', 1)
                    .arg(qulonglong(voter_->failovers())).arg(qulonglong(voter_->sharedStalls()));
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote timing - held ") + held.join(", ") + tail;
    }
    const bool over = voter_->overActive();
    if (voteLoggedOver_ && !over)
    {
        QStringList gains;               // MATCH gain + level trim of the matched members
        for (int i = 0; i < voteMembers_.size(); ++i) {
            const float g = voter_->stat(i).gainDb;
            if (g != 0.f) gains << QStringLiteral("%1 %2%3 dB").arg(name(i), g > 0 ? "+" : "").arg(double(g), 0, 'f', 1);
        }
        QString tail = gains.isEmpty() ? QString() : QStringLiteral(", match ") + gains.join(", ");
        qCInfo(logWebServer).noquote() << QStringLiteral("Remote RX: vote over ended on %1 (%2 moves in overs so far)%3")
                                              .arg(name(voter_->heard())).arg(qulonglong(voter_->moves())).arg(tail);
    }
    voteLoggedOver_ = over;
}

void webServer::broadcastVote()
{
    if (!voteActive() || wsClients.isEmpty()) return;
    QJsonObject o;
    o["type"] = "remoteVote";
    const int heard = voter_->heard();
    o["heard"] = heard >= 0 && heard < voteMembers_.size() ? voteMembers_[heard].id : QString();
    o["over"] = voter_->overActive();
    o["lock"] = voteLockId_;
    o["moves"] = double(voter_->moves());
    if (!voteHold_.isEmpty()) o["hold"] = voteHold_;
    // How long the vote holds the radio's audio (its buffer + MATCH's 20 ms
    // frame): the page holds the radio's scope and S meter back by as much
    // more, or they run ahead of what is heard.
    if (voteRadio_ >= 0 && voteRadio_ < voteMembers_.size() && voter_->stat(voteRadio_).live) {
        const double hold = voter_->stat(voteRadio_).bufferMs + 20.0;
        voteHoldMs_ = voteHoldMs_ <= 0.0 ? hold : voteHoldMs_ + 0.2 * (hold - voteHoldMs_);
        o["radioHoldMs"] = int(std::lround(voteHoldMs_));
    } else {
        voteHoldMs_ = 0.0;
    }
    const RxVoter::Pick p = voter_->lastPick();
    if (p.member >= 0 && p.member < voteMembers_.size()) {
        QJsonObject pk;
        pk["id"] = voteMembers_[p.member].id;
        pk["db"] = std::round(p.snrDb * 10.0) / 10.0;
        if (p.next >= 0 && p.next < voteMembers_.size()) {
            pk["next"] = voteMembers_[p.next].id;
            pk["nextDb"] = std::round(p.nextDb * 10.0) / 10.0;
        }
        pk["moved"] = p.moved;
        pk["agoMs"] = double((voter_->frames() - p.frame) * 20);
        o["pick"] = pk;
    }
    QJsonArray members;
    for (int i = 0; i < voteMembers_.size(); ++i) {
        const RxVoter::Stat st = voter_->stat(i);
        QJsonObject m;
        m["id"] = voteMembers_[i].id;
        if (voteMembers_[i].rx) {
            m["name"] = voteMembers_[i].rx->receiver().name;
            m["kind"] = voteMembers_[i].rx->receiver().kind;
            m["state"] = voteMembers_[i].rx->stateName();
            m["detail"] = voteMembers_[i].rx->detail();
            const int left = voteMembers_[i].rx->dailyLeftSecs();
            if (left >= 0) m["dailyLeftS"] = left;
        } else {
            m["name"] = "RADIO";
            m["kind"] = "radio";
            m["state"] = st.live ? QStringLiteral("listening") : QStringLiteral("waiting");
        }
        m["live"] = st.live;
        m["voiced"] = st.voiced;
        if (st.snrDb > -90.f) m["snr"] = std::round(st.snrDb * 10.0) / 10.0;
        m["delayMs"] = int(std::lround(st.delayMs));
        if (st.late) m["lateMs"] = int(std::lround(st.lateMs));
        if (voteSlowMs_.value(i) > 0.f) m["slowMs"] = int(std::lround(voteSlowMs_.value(i)));
        if (st.stallMs > 0.f) m["stallMs"] = int(std::lround(st.stallMs));
        if (std::fabs(st.eqDb) >= 0.5f) m["eqDb"] = std::round(st.eqDb * 10.f) / 10.0;
        if (i < voteMembers_.size() && voteMembers_[i].rx && voteMembers_[i].rx->tuneOffset()) m["tuneHz"] = voteMembers_[i].rx->tuneOffset();
        m["gainDb"] = std::round(st.gainDb * 10.0) / 10.0;
        members.append(m);
    }
    o["members"] = members;
    sendJsonToAll(o);
}
