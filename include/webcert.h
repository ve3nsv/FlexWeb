#ifndef WEBCERT_H
#define WEBCERT_H
#include <QSslCertificate>
#include <QSslKey>
#include <QString>

namespace webcert {
// The files, made when there are none or they do not belong together.
bool ensure(QString *certPath, QString *keyPath);
bool load(const QString &certPath, const QString &keyPath, QSslCertificate *cert, QSslKey *key);
}

#endif
