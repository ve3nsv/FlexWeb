// Remote receiver as the receive antenna (punch list 103): the wire helpers
// for a KiwiSDR (or Web-888) and an UberSDR, pure Qt5Core so
// tests/remoterxprotocol_test.cpp links them alone.
//
// The KiwiSDR side follows AetherSDR's KiwiSdrProtocol (GPLv3): SND frame
// layout, the auth command's encoding, the CW BFO offset (#4423). The UberSDR
// side follows ka9q_ubersdr's python client (GPLv3): /connection, /ws, the
// version 4 Opus header.
#pragma once

#include <QByteArray>
#include <QList>
#include <QPair>
#include <QString>
#include <QVector>

namespace RemoteRxProto {

// What a receiver link as typed (or pasted from the browser's address bar)
// comes down to. A bare host gets http and the Kiwi port 8073.
struct Link {
    bool ok = false;
    QString host;
    int port = 0;
    bool tls = false;
    QString error;
};
Link parseLink(const QString &text);
QString linkText(const Link &l);          // "http(s)://host:port"
// One receiver site with several receivers (K1VL: five KiwiSDRs on ports
// 8073-8077) is one entry: links separated by spaces, commas or semicolons,
// and "host:8073-8077" for a run of ports (at most kMaxPool). The first bad
// link makes the list bad (ok false in the one returned).
constexpr int kMaxPool = 8;
QList<Link> parseLinks(const QString &text);
QString linksText(const QList<Link> &ls); // "http://h:8073 http://h:8074"

// One tuning, the same for both kinds. lo / hi are the passband edges in Hz
// relative to the dial frequency (negative below it), as the Flex reports
// them. mode is the canonical remote mode: usb lsb cwu cwl am sam fm nfm.
struct Tune {
    qint64 hz = 0;
    QString mode;
    int lo = 0;
    int hi = 0;
};
// From the rig's mode name and what is known of its filter: the edges when
// the radio reports them (haveEdges), else the width (0 = the mode's usual).
Tune tuneFor(const QString &rigMode, qint64 hz, bool haveEdges, int lo, int hi, int width);

// Which stretch of spectrum around an amateur band this is (split half way
// between the bands): a receiver's tuning correction holds for one of them.
int bandOf(qint64 hz);
// The dial correction (RF Hz) for audio that sounds audioHz higher than the
// radio's: up on USB, down on LSB.
inline int dialStep(const QString &mode, int audioHz) { return mode == QLatin1String("lsb") ? -audioHz : audioHz; }

// --- KiwiSDR ---
constexpr int kKiwiMaxAudioHz = 6000;     // ~12 kHz sound stream
// The sound rate as announced: 12000 or 20250 (a 3-channel Kiwi). 0 when it
// cannot be one - it sizes the resampler, so nothing else is taken.
int kiwiAudioRate(const QString &value);
constexpr int kMaxFrameBytes = 65536;     // the largest message a receiver sends is a few kB
QString kiwiAuthCommand(const QString &password);    // empty = too long
QString kiwiTuneCommand(const Tune &t, int cwPitchHz);
struct KiwiSnd {
    bool ok = false;
    bool squelched = false;
    bool compressed = false;
    float dbm = -127.0f;
    QVector<qint16> pcm;
};
KiwiSnd kiwiDecodeSnd(const QByteArray &frame);
// "MSG a=1 b c=%20x": key / value pairs, values percent-decoded.
QList<QPair<QString, QString>> kiwiParseMsg(const QByteArray &frame);

// What the probe shows before a receiver is saved.
struct Info {
    bool ok = false;
    QString kind;            // "kiwi", "web888", "uber"
    QString name;
    QString location;
    int users = -1;
    int usersMax = -1;
    int snr = -1;            // Kiwi "snr=all,hf": the HF figure, dB
    bool offline = false;
    bool full() const { return usersMax > 0 && users >= usersMax; }
};
Info kiwiParseStatus(const QByteArray &body, const QByteArray &serverHeader);
Info uberParseDescription(const QByteArray &json);
// Which receiver of a pool to use: one that answered, is not offline, has a
// free channel and is not set aside (avoid[i]); of those the best SNR (2 dB
// counts as the same), then the fewest users, then the one in use (current),
// then the first. -1 when none.
int pickPool(const QVector<Info> &infos, const QVector<bool> &avoid, int current);

// --- UberSDR ---
constexpr int kUberProtocolVersion = 4;
QByteArray uberTuneJson(const Tune &t);
// Version 4 Opus header, carried forward per connection.
struct UberOpusState {
    bool haveMeta = false;
    quint64 ts = 0;
    int rate = 0;
    int channels = 0;
    qint16 power = -32768;          // centi-dB, -32768 = no reading
    bool haveNext = false;          // nextTs: where the last packet's audio ended (ns)
    quint64 nextTs = 0;
};
// Returns the offset of the Opus body, or -1 when the header is not valid.
int uberOpusHeader(const QByteArray &pkt, UberOpusState &st);
// The samples (at outRate) the server left out before this packet, from its
// timestamp (ns) against where the last one ended; this packet holds
// `samples` at outRate. The UberSDR skips packets in SAM (K3FEF: 40-100 ms
// steps for 20 ms packets, 72 % of real time delivered): played back to back
// the stream ran slow and the vote restarted it every second. A step back,
// or one over a second, starts over (no fill).
int uberGapSamples(UberOpusState &st, int samples, int outRate);

} // namespace RemoteRxProto
