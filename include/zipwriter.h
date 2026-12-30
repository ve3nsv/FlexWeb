#ifndef ZIPWRITER_H
#define ZIPWRITER_H

#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QPair>
#include <array>

// A ZIP of a few files held in memory (the server log download). qCompress
// gives a zlib stream: its raw deflate part is what a ZIP holds.
namespace ZipWriter {

inline quint32 crc32(const QByteArray &d)
{
    static const std::array<quint32, 256> table = [] {
        std::array<quint32, 256> t{};
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ ((c & 1) ? 0xEDB88320u : 0u);
            t[i] = c;
        }
        return t;
    }();
    quint32 c = 0xFFFFFFFFu;
    for (const char ch : d) c = (c >> 8) ^ table[(c ^ quint8(ch)) & 0xFF];
    return c ^ 0xFFFFFFFFu;
}

inline QByteArray pack(const QList<QPair<QByteArray, QByteArray>> &files, const QDateTime &when)
{
    auto le = [](QByteArray &b, quint32 v, int bytes) { while (bytes--) { b.append(char(v & 0xFF)); v >>= 8; } };
    const QDate d = when.date();
    const QTime t = when.time();
    const quint32 stamp = (quint32(d.year() - 1980) << 25) | (quint32(d.month()) << 21) | (quint32(d.day()) << 16)
                        | (quint32(t.hour()) << 11) | (quint32(t.minute()) << 5) | quint32(t.second() / 2);
    QByteArray out, dir;
    for (const auto &f : files) {
        QByteArray body = qCompress(f.second, 6);
        body = body.mid(6, body.size() - 10);        // Qt's length, zlib's header and checksum
        const bool stored = f.second.isEmpty();
        if (stored) body.clear();
        QByteArray common;
        le(common, 20, 2); le(common, 0x0800, 2); le(common, stored ? 0 : 8, 2); le(common, stamp, 4);
        le(common, crc32(f.second), 4); le(common, quint32(body.size()), 4); le(common, quint32(f.second.size()), 4);
        le(common, quint32(f.first.size()), 2); le(common, 0, 2);
        const quint32 at = quint32(out.size());
        out += "PK\x03\x04" + common + f.first + body;
        dir += QByteArray("PK\x01\x02\x14\x00", 6) + common;
        le(dir, 0, 2); le(dir, 0, 2); le(dir, 0, 2); le(dir, 0, 4); le(dir, at, 4);
        dir += f.first;
    }
    const quint32 at = quint32(out.size());
    out += dir + "PK\x05\x06";
    le(out, 0, 4); le(out, quint32(files.size()), 2); le(out, quint32(files.size()), 2);
    le(out, quint32(dir.size()), 4); le(out, at, 4); le(out, 0, 2);
    return out;
}

} // namespace ZipWriter

#endif
