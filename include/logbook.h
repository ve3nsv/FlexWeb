#ifndef LOGBOOK_H
#define LOGBOOK_H

#include <QLockFile>
#include <memory>
#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>

// One QSO as the server stores it.  JSON only at the edges (REST/WebSocket);
// ADIF on disk.  Kept as a plain struct rather than a QJsonObject so a
// lifetime log (100k+ records) stays small in memory.
struct QsoRecord {
    QString id;         // stable UUID, persisted as APP_WFWEB_ID
    QString date;       // YYYYMMDD (UTC)
    QString time;       // HHMMSS (UTC)
    QString call;
    qint64  freq = 0;   // Hz
    QString band;
    QString mode;
    QString grid;       // MY_GRIDSQUARE
    QString theirGrid;  // GRIDSQUARE
    QString rstSent;
    QString rstRcvd;
    QString comment;
    QString name;
    QString stationCall;  // STATION_CALLSIGN: the call this station used for the QSO
    int     df = -1;    // digi audio offset in Hz, <0 = not set
    // UTC stamp (yyyyMMddTHHmmssZ) of the export that included this record,
    // persisted as APP_WFWEB_EXPORTED.  Empty = not exported yet ("new").
    // Set by the client that saved the export (see Logbook::markExported),
    // so a record logged while a download was in flight is never skipped.
    QString exported;
    // ADIF fields wfweb does not use, kept as they were read (tag, raw value)
    // so that a log from another program loses nothing in a rewrite.
    QList<QPair<QByteArray, QByteArray>> extra;

    bool isValid() const { return !call.isEmpty(); }
    // Chronological sort key.  Entries without date/time sort first (oldest).
    QString sortKey() const { return date + time; }
    QJsonObject toJson() const;
    // One <...> record terminated by <EOR>\n.  appFields=false leaves out the
    // APP_WFWEB_* bookkeeping (id, export stamp, digi offset) for files meant
    // for other logging services.
    QByteArray toAdif(bool appFields = true) const;
    // Whitelists and length-caps untrusted input; empty call => invalid record.
    static QsoRecord fromJson(const QJsonObject &in, const QString &id = QString());
    // Trim / upper-case / cap every field and mint an id; the single
    // normalisation path for JSON input and ADIF parsing alike.
    QsoRecord normalized() const;
};

// The station logbook: a plain ADIF file on disk plus a chronological
// in-memory index.  Adds append one record; edits and deletes rewrite the
// file atomically.  Never hands out the whole log — callers page through it.
class Logbook {
public:
    struct Page {
        QList<QsoRecord> entries;   // newest first
        QString next;               // cursor for the following page, empty at the end
    };

    static QByteArray adifHeader();
    static QList<QsoRecord> parseAdif(const QByteArray &data);
    // ADIF 3.1.4 MODE / SUBMODE for a mode as wfweb names it (FT4, JS8, USB,
    // CW-R, FREEDV, ...), and back.  A name ADIF has no word for is passed on.
    static QPair<QString, QString> adifMode(const QString &mode);
    static QString modeFromAdif(const QString &mode, const QString &submode);
    static QString exportStamp();   // now, in the APP_WFWEB_EXPORTED format
    // Does a logbook in `dir` outlive the process's container?
    //
    // Why this exists: before the server-side logbook, the QSO log lived in
    // each browser, so running wfweb in a throw-away container was harmless.
    // Now every browser hands its log to the server on first connect, and a
    // container started without a volume keeps that file only until it is
    // recreated (`docker run --rm`, an image upgrade, `docker compose up`).
    // Operators upgrading without reading DOCKER.md would lose their log
    // silently.  The server therefore checks, warns, and tells the browsers,
    // which keep their own copy while this is false (see the SPA's
    // logbookPersistent).
    //
    // Answers false only inside a container (Docker or Podman markers, or
    // the cgroup names) AND when `dir` is on the container's own root
    // filesystem or on an anonymous volume; see logbook.cpp for the exact
    // rules and their limits.  Never false outside a container.  Linux only;
    // on other platforms it is always true.
    static bool isPersistentLocation(const QString &dir);
    // Testable core of the above: `mountinfo` is the text of
    // /proc/self/mountinfo and `inContainer` the result of the marker check.
    static bool isPersistentLocation(const QString &dir, const QString &mountinfo, bool inContainer);
    static QString cursorFor(const QsoRecord &r) { return r.sortKey() + QLatin1Char('|') + r.id; }

    // Sets the path, creates the file with a header if missing, otherwise
    // loads it.  Returns false if the file could not be read or created.
    // A file from another program is copied to <path>.<yyyyMMdd-HHmmss>.bak
    // before it is rewritten for the first time.
    bool open(const QString &path);
    const QString &path() const { return path_; }
    // Other FlexWeb processes write the same file (one per radio): every
    // change takes the file's lock and first loads what they wrote.
    void setShared(bool on) { shared_ = on; }
    // Loads the file again if it is not as this one left it.
    bool refresh();
    int count() const { return records_.size(); }

    bool add(QsoRecord &r);                       // assigns r.id if empty
    bool update(const QString &id, QsoRecord r);  // r.id is replaced by id
    bool remove(const QString &id);
    // Never discards data: a non-empty file is renamed to
    // <path>.<yyyyMMdd-HHmmss>.bak before the header-only file is written.
    bool clear(QString *backupPath = nullptr);
    // Adds entries not already present (same call, date, time to the minute,
    // band and ADIF mode).  Returns the number added, or -1 if the file could
    // not be written; one file rewrite for the whole batch.
    int merge(const QList<QsoRecord> &incoming);
    const QsoRecord *find(const QString &id) const;

    // Export bookkeeping.  toAdif(true) is the "download new" document;
    // markExported() stamps the given ids (one rewrite) and returns how many
    // records changed.
    int unexportedCount() const;
    QByteArray toAdif(bool unexportedOnly, bool appFields = true) const;
    QStringList unexportedIds() const;
    int markExported(const QStringList &ids);

    // Up to `limit` entries older than `before` (a cursor from a previous
    // page, empty = start from the newest), optionally only those with the
    // given callsign.
    Page page(int limit, const QString &before, const QString &call) const;
    // Every distinct callsign with the bands it was worked on, as
    // {"K1ABC": ["20M", "40M"], ...}.  One pass over the log; the browser
    // derives its "new one" / "new on this band" hints from this rather than
    // paging through 100k records.
    QJsonObject workedCalls() const;

private:
    int insertSorted(const QsoRecord &r);
    int indexOf(const QString &id) const;
    int lowerBound(const QString &sortKey, const QString &id) const;
    bool rewrite() const;
    bool append(const QsoRecord &r) const;
    QString backupName() const;

    // Held during a change of a shared file.
    class Hold {
    public:
        explicit Hold(Logbook &b);
        ~Hold();
    private:
        Logbook &book_;
        std::unique_ptr<QLockFile> lock_;
    };
    QString fileStamp() const;
    bool shared_ = false;
    QString stamp_;              // the file as last read or written here
    QString path_;
    mutable bool backupDue_ = false;   // another program's file, not yet copied
    QList<QsoRecord> records_;   // ascending by (sortKey, id)
};

#endif // LOGBOOK_H
