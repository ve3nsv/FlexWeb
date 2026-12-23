#ifndef RADEPROCESSOR_H
#define RADEPROCESSOR_H

#include <QObject>
#include <QByteArray>
#include <QMutex>
#include <QVector>
#include <atomic>
#include "audioconverter.h"

// Forward declarations
struct rade;
typedef struct SpeexResamplerState_ SpeexResamplerState;
typedef void *rade_text_t;
typedef void *rade_text_v2_t;

// Opaque type from custom Opus (LPCNet)
struct LPCNetEncState;

// FARGANState is a typedef'd struct in fargan.h; we need the full
// definition for sizeof, so include it rather than forward-declaring.
extern "C" {
#include <fargan.h>
}

class RadeProcessor : public QObject {
    Q_OBJECT
public:
    explicit RadeProcessor(QObject *parent = nullptr);
    ~RadeProcessor();

    // --rade-rx-test <wav>: run a 16-bit mono recording through the same
    // receive path as the radio's audio (resampler, Hilbert, rade_rx, the
    // EOO text decoder) and print every callsign; exit 0 when at least one
    // decoded. tests/test_rade_eoo.py uses the RADE repo's off-air sample.
    // --rade-v2-rx-test <wav>: the same with a RADE V2 receiver.
    static int runWavTest(const QString &path, bool v2 = false);

    // --rade-loop-test v1|v2 <speech wav>: speech -> transmit path -> receive
    // path, with the callsign; prints sync, SNR and the decoded callsign.
    static int runLoopTest(const QString &path, bool v2);

public slots:
    // v2: RADE V2 (FreeDV 3.0); else RADE V1. The two do not decode each other.
    bool init(quint32 radioSampleRate, bool v2);
    void processRx(audioPacket audio);
    void processTx(audioPacket audio);
    void setEnabled(bool enabled);
    void setTxCallsign(const QString &callsign);
    void sendEoo();
    Q_INVOKABLE QByteArray generateEooAudio();
    void cleanup();

signals:
    void rxReady(audioPacket audio);
    void txReady(audioPacket audio);
    // mistune (V2 only): +1 the signal is too high in the audio for the
    // receiver to lock, -1 too low, 0 neither.
    void statsUpdate(float snr, bool sync, float freqOffset, int mistune);
    void rxCallsign(const QString &callsign);

private:
    void destroyResamplers();
    void computeHilbertCoeffs();
    void prepareTxEooBits();
    void setTextV2Callsign();
    float txScale() const;
    static void textV2RxCallback(rade_text_v2_t rt, const char *txt,
                                 int length, void *state);
    static void radeTextRxCallback(rade_text_t rt, const char *txt,
                                   int length, void *state);

    struct rade *r = nullptr;
    bool v2_ = false;
    rade_text_t radeText = nullptr;          // V1: callsign in the end-of-over frame
    rade_text_v2_t radeTextV2 = nullptr;     // V2: callsign streamed through the over
    bool textV2Reset_ = false;               // we transmitted: the received symbols have a hole
    bool enabled_ = false;
    quint32 radioRate_ = 0;

public:
    // Cross-thread stop flag: set from webserver thread to immediately
    // halt processing without waiting for queued cleanup() to execute.
    std::atomic<bool> stopRequested{false};

private:

    // LPCNet encoder (TX: PCM -> features)
    LPCNetEncState *lpcnetEnc = nullptr;
    int archFlags = 0;

    // FARGAN vocoder (RX: features -> PCM)
    FARGANState *fargan = nullptr;
    bool farganReady = false;
    int farganWarmupFrames = 0;

    // Resamplers: radio rate (48kHz) <-> RADE rates
    SpeexResamplerState *rxDownsampler = nullptr;   // radioRate -> 8k (modem in)
    SpeexResamplerState *rxUpsampler = nullptr;     // 16k -> radioRate (speech out)
    SpeexResamplerState *txDownsampler = nullptr;   // radioRate -> 16k (speech in)
    SpeexResamplerState *txUpsampler = nullptr;     // 8k -> radioRate (modem out)

    // Accumulation buffers
    QByteArray rxAccumulator;   // IQ samples (RADE_COMP) for rade_rx
    QByteArray txAccumulator;   // int16 speech samples at 16kHz for LPCNet

    // Hilbert transform (RX: real -> IQ)
    bool eooDecoded_ = false;       // set by radeTextRxCallback during rade_text_rx
    static const int HILBERT_NTAPS = 127;
    static const int HILBERT_DELAY = 63;  // (NTAPS-1)/2
    float hilbertCoeffs[HILBERT_NTAPS];
    float hilbertHistory[HILBERT_NTAPS];
    int hilbertHistIdx = 0;

    // TX feature accumulation
    QVector<float> txFeatureBuf;
    int txFeatIdx = 0;          // feature frames accumulated so far
    int framesPerMf = 0;        // feature frames per modem frame (V1 12, V2 4)

    // FARGAN warmup buffer (RX)
    QVector<float> farganWarmupBuf;

    // RADE API sizes (queried at init)
    int nFeaturesInOut = 0;     // total floats per rade_tx/rx call
    int nTxOut = 0;             // complex IQ samples per rade_tx call
    int nTxEooOut = 0;          // complex IQ samples per rade_tx_eoo call
    int nEooBits = 0;           // soft-decision bits in EOO
    int ninMax = 0;             // max IQ samples rade_rx can consume

    // TX callsign for EOO encoding
    QString txCallsign_;
    QMutex callsignMutex_;
    bool txEooPrepared = false;
};

#endif // RADEPROCESSOR_H
