// The web server's certificate: made on the first start, checked on every one.
// Shared by webServer and the station's front (stationfront.cpp).
#include "webcert.h"

#include <QDebug>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSaveFile>
#include <QStandardPaths>
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/pem.h>
#include <openssl/bn.h>
#endif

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

bool webcert::ensure(QString *certOut, QString *keyOut)
{
    QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dataDir);
    *certOut = dataDir + "/wfweb-web.crt";
    *keyOut = dataDir + "/wfweb-web.key";

    const QString certPath = *certOut, keyPath = *keyOut;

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
    return true;
}

bool webcert::load(const QString &certPath, const QString &keyPath, QSslCertificate *cert, QSslKey *key)
{
    // Load certificate into Qt types (non-proxy path)
    QFile certFile(certPath);
    if (!certFile.open(QIODevice::ReadOnly)) {
        qWarning() << "Web: Cannot read SSL certificate";
        return false;
    }
    *cert = QSslCertificate(&certFile, QSsl::Pem);
    certFile.close();
    if (cert->isNull()) {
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
    *key = QSslKey(keyPem, QSsl::Rsa, QSsl::Pem);
    if (key->isNull()) *key = QSslKey(keyPem, QSsl::Ec, QSsl::Pem);
    if (key->isNull()) {
        qWarning() << "Web: Invalid SSL private key";
        return false;
    }
    return true;
}
