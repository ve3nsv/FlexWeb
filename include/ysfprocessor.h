#ifndef YSFPROCESSOR_H
#define YSFPROCESSOR_H

// YSF digital voice, Yaesu System Fusion compatible (punch list 100): the C
// station in resources/ysf-src (ysf_host) on its own thread, between the
// radio's FM discriminator audio and the browser. Receive: DN, V/D-1 and VW;
// transmit: VW. Modelled on FreeDVProcessor; webServer routes its rxReady /
// txReady through the same paths as FreeDV's (onFreeDVRxReady / TxReady).
// P25 Phase 1 (p25_host) is the other mode of the same path.

#include <QObject>
#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QVector>
#include "audioconverter.h"

struct ysf_host;
struct p25_host;
typedef struct SpeexResamplerState_ SpeexResamplerState;
class QTimer;

class YsfProcessor : public QObject {
    Q_OBJECT
public:
    explicit YsfProcessor(QObject *parent = nullptr);
    ~YsfProcessor();

public slots:
    bool init(quint32 radioSampleRate, bool p25 = false);
    void cleanup();
    void processRx(audioPacket audio);      // discriminator audio at the radio rate
    void processTx(audioPacket audio);      // browser mic at the radio rate
    // {src, dest, dgid, narrow, invert (the radio's modulation is inverted)};
    // P25: {p25Nac, p25Tg, p25Id, invert}
    void txBegin(QJsonObject cfg);
    void txEnd();                           // voice still queued is sent, then the terminator
    void txAbort();                         // stop at once (radio unkeyed elsewhere)
    void setRxDgid(int dgid);               // 0 = every call
    void setRxNac(int nac);                 // P25: 0 = every call
    // The radio's receive polarity found before (+1 / -1; 0 = not known):
    // the receiver starts from it, so a first call's header is not lost
    // while the syncs find it again.
    void setRxPolarity(int pol);

signals:
    void rxReady(audioPacket audio);
    void txReady(audioPacket audio);
    void txFinished();                      // the terminator is out: the radio may unkey
    // {mode: ysf/p25, event: start/update/end, src, dest, down, up, dt: VD1/DATA/DN/VW,
    //  dgid, narrow, late, played, frames, voice, bad}; P25: {mode, event, src and
    //  dst (radio IDs, 0 = not known), tg, unit, nac (hex), emergency,
    //  encrypted, late, played, frames, voice, bad}
    void callEvent(QJsonObject call);
    // polarity: the radio's receive audio as the frame syncs found it,
    // +1 upright, -1 inverted, 0 not known yet
    void status(bool synced, int quality, int polarity);

private:
    friend struct YsfCallbacks;             // ysf_host's C callbacks (ysfprocessor.cpp)
    QByteArray resample(SpeexResamplerState *r, const qint16 *in, int n, quint32 from, quint32 to);
    void addSpeech(const qint16 *pcm, int n);
    void txStart();
    void rxReset();
    const qint16 *trimClicks(const qint16 *in, int n);
    void txTick();
    void destroy();
    // Speech held at peaks near -6 dBFS: the voice into the encoder, and the
    // decoded voice out (a VW call comes out of IMBE at the far end's mic level).
    struct VoiceLeveller {
        const char *what;
        float gain = 1.0f;                  // kept from one over to the next
        float env = 0.0f;
        float inPeak = 0.0f, outPeak = 0.0f;
        int samples = 0;
        explicit VoiceLeveller(const char *w) : what(w) {}
        void run(qint16 *pcm, int n, const char *mode);
    };
    VoiceLeveller txVoice{"TX"};
    VoiceLeveller rxVoice{"RX"};


    ysf_host *host = nullptr;               // YSF, or
    p25_host *p25 = nullptr;                // P25
    quint32 radioRate_ = 0;
    bool enabled_ = false;

    SpeexResamplerState *rxDown = nullptr;  // radio -> 8 kHz (discriminator)
    SpeexResamplerState *rxUp = nullptr;    // 8 kHz -> radio (speech)
    SpeexResamplerState *txDown = nullptr;  // radio -> 8 kHz (mic)
    SpeexResamplerState *txUp = nullptr;    // 8 kHz -> radio (modulation)

    QVector<qint16> rxFifo;                 // decoded speech at 8 kHz
    bool rxPrimed = false;
    qint64 rxSamplesIn = 0;                 // 8 kHz samples since the last status
    bool lastSynced = false;
    int lastPolarity = 0;

    QTimer *txTimer = nullptr;
    QElapsedTimer txClock;
    qint64 txSent = 0;                      // 8 kHz modulation samples sent
    QVector<qint16> clickBuf;                      // trimClicks
    float clickLevel = 0;
    bool txOn = false;
    bool txEnding = false;
};

#endif // YSFPROCESSOR_H
