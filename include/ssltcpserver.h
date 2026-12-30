#ifndef SSLTCPSERVER_H
#define SSLTCPSERVER_H
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>

// SSL-enabled TCP server for HTTPS
class SslTcpServer : public QTcpServer {
public:
    QSslCertificate cert;
    QSslKey key;
    explicit SslTcpServer(QObject *parent = nullptr) : QTcpServer(parent) {}
protected:
    void incomingConnection(qintptr handle) override {
        QSslSocket *socket = new QSslSocket(this);
        if (socket->setSocketDescriptor(handle)) {
            // No client certificates are asked for, so no CA list. The
            // default one is the system store: on Windows Qt copied every
            // root into each connection's TLS context, ~300 ms of the web
            // thread per connection - a page load took 9 s, one file at a time.
            QSslConfiguration conf = socket->sslConfiguration();
            conf.setCaCertificates(QList<QSslCertificate>());
            conf.setPeerVerifyMode(QSslSocket::VerifyNone);
            socket->setSslConfiguration(conf);
            socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
            socket->setLocalCertificate(cert);
            socket->setPrivateKey(key);
            socket->startServerEncryption();
            addPendingConnection(socket);
        } else {
            delete socket;
        }
    }
};

#endif
