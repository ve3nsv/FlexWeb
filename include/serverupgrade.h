#ifndef SERVERUPGRADE_H
#define SERVERUPGRADE_H

#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <functional>

class QNetworkAccessManager;

// FUNC > SERVER: upgrade FlexWeb, or go back, from the page (Ubuntu package
// only). FlexWeb cannot install anything itself: it leaves one word for the
// root helper (packaging/upgrade/flexweb-upgrade) in a directory of its own
// and shows what the helper reports. Lives on the web server's thread.
class ServerUpgrade : public QObject
{
public:
    explicit ServerUpgrade(QObject *parent = nullptr);

    bool available() const;             // the helper is installed and may be asked
    bool busy() const;
    bool ask(const QString &what);      // "upgrade" | "back"
    void check(bool now);               // looks up the newest build (at most every 6 h, or now)
    void ready();                       // the web server is up: tells a helper that waits for it
    void follow() { if (!poll_.isActive()) poll_.start(); }     // another radio's process asked for one
    QJsonObject toJson() const;

    std::function<void()> changed;              // toJson() is different
    std::function<bool()> transmitting;         // the helper may restart FlexWeb only while false

private:
    void tick();
    bool leave(const QString &name, const QByteArray &text) const;

    QString state_;                     // /var/lib/flexweb
    QJsonObject build_;                 // this package's build.json
    QJsonObject status_;                // the helper's status.json
    QTimer poll_;
    QNetworkAccessManager *nam_ = nullptr;
    qint64 checkedAt_ = 0, askedAt_ = 0;
    int latest_ = 0;
    bool checking_ = false, goingDown_ = false;
    QString checkError_;
};

#endif
