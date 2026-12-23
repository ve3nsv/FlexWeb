#include "radeprocessor.h"
#include "logcategories.h"
#include "audio/resampler/speex_resampler.h"
#include "rade_text_v2.h"

extern "C" {
#include <rade_api.h>
#include <rade_dsp.h>
#include "rade_text.h"
#include <lpcnet.h>
#include <fargan.h>
#include <arch.h>
#include <cpu_support.h>
}

#include <QTime>
#include <QtMath>
#include <QFile>
#include <QtEndian>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <vector>

// Constants from rade_dsp.h
static const int SPEECH_RATE      = RADE_FS_SPEECH;    // 16000
static const int MODEM_RATE       = RADE_FS;           // 8000
static const float V2_RX_SCALE    = 32768.0f / RADE_INT16_SCALE;   // full scale -> the level V2's AGC is centred on
static const int LPCNET_FRAME_SZ  = LPCNET_FRAME_SIZE; // 160 samples (10ms at 16kHz)

// Modem output to 16 bit: V1 at the codec2 FreeDV level (~5 % ALC), V2 (whose
// peaks come out 1.7 dB lower) brought to the same peak.
float RadeProcessor::txScale() const { return v2_ ? 0.40f : 0.33f; }

RadeProcessor::RadeProcessor(QObject *parent)
    : QObject(parent)
{
}

RadeProcessor::~RadeProcessor()
{
    cleanup();
}

void RadeProcessor::computeHilbertCoeffs()
{
    int center = HILBERT_DELAY;
    for (int i = 0; i < HILBERT_NTAPS; i++) {
        int n = i - center;
        if (n == 0 || (n & 1) == 0) {
            hilbertCoeffs[i] = 0.0f;
        } else {
            float h = 2.0f / (M_PI * n);
            float w = 0.54f - 0.46f * cosf(2.0f * M_PI * i / (HILBERT_NTAPS - 1));
            hilbertCoeffs[i] = h * w;
        }
    }
}

bool RadeProcessor::init(quint32 radioSampleRate, bool v2)
{
    cleanup();
    v2_ = v2;
    radioRate_ = radioSampleRate;

    // Initialize RADE global state (safe to call multiple times)
    rade_initialize();

    char builtIn[] = "";                 // the weights are compiled in
    r = rade_open(builtIn, (v2_ ? RADE_MODE_V2 : 0) | RADE_USE_C_ENCODER | RADE_USE_C_DECODER | RADE_VERBOSE_0);
    if (!r) {
        qWarning() << "RADE: failed to open";
        return false;
    }

    // Query sizes from API
    nFeaturesInOut = rade_n_features_in_out(r);
    nTxOut = rade_n_tx_out(r);
    nTxEooOut = rade_n_tx_eoo_out(r);
    nEooBits = rade_n_eoo_bits(r);
    ninMax = rade_nin_max(r);

    framesPerMf = nFeaturesInOut / RADE_NB_TOTAL_FEATURES;

    // Create LPCNet encoder for TX feature extraction
    lpcnetEnc = lpcnet_encoder_create();
    if (!lpcnetEnc) {
        qWarning() << "RADE: failed to create LPCNet encoder";
        cleanup();
        return false;
    }
    archFlags = opus_select_arch();

    // Create FARGAN vocoder for RX speech synthesis
    fargan = (FARGANState *)calloc(1, sizeof(FARGANState));
    if (!fargan) {
        qWarning() << "RADE: failed to allocate FARGAN state";
        cleanup();
        return false;
    }
    fargan_init(fargan);

    // Create resamplers
    int err;
    const int quality = 5;

    if (radioRate_ != (quint32)MODEM_RATE) {
        rxDownsampler = wf_resampler_init(1, radioRate_, MODEM_RATE, quality, &err);
        txUpsampler = wf_resampler_init(1, MODEM_RATE, radioRate_, quality, &err);
    }
    if (radioRate_ != (quint32)SPEECH_RATE) {
        rxUpsampler = wf_resampler_init(1, SPEECH_RATE, radioRate_, quality, &err);
        txDownsampler = wf_resampler_init(1, radioRate_, SPEECH_RATE, quality, &err);
    }

    // Hilbert transform coefficients
    computeHilbertCoeffs();
    memset(hilbertHistory, 0, sizeof(hilbertHistory));
    hilbertHistIdx = 0;

    // TX feature buffer
    txFeatureBuf.resize(nFeaturesInOut);
    txFeatureBuf.fill(0.0f);
    txFeatIdx = 0;

    // RX FARGAN warmup
    farganWarmupBuf.resize(5 * RADE_NB_TOTAL_FEATURES);
    farganWarmupBuf.fill(0.0f);
    farganReady = false;
    farganWarmupFrames = 0;

    if (v2_) {
        // V2 streams the callsign, one bit per modem frame, all through the over
        radeTextV2 = rade_text_v2_create();
        rade_text_v2_set_rx_callback(radeTextV2, &RadeProcessor::textV2RxCallback, this);
        textV2Reset_ = false;
        setTextV2Callsign();
    } else {
        // RADE text encoder/decoder for callsign in EOO
        radeText = rade_text_create();
        rade_text_set_rx_callback(radeText, &RadeProcessor::radeTextRxCallback, this);
    }

    rxAccumulator.clear();
    txAccumulator.clear();
    stopRequested.store(false);
    txEooPrepared = false;
    enabled_ = true;

    qInfo() << "RADE:" << (v2_ ? "V2" : "V1") << "initialized, modemRate=" << MODEM_RATE
            << "speechRate=" << SPEECH_RATE
            << "framesPerMf=" << framesPerMf
            << "nFeaturesInOut=" << nFeaturesInOut
            << "nTxOut=" << nTxOut
            << "ninMax=" << ninMax
            << "radioRate=" << radioSampleRate;

    return true;
}

void RadeProcessor::cleanup()
{
    enabled_ = false;
    if (radeText) {
        rade_text_destroy(radeText);
        radeText = nullptr;
    }
    if (radeTextV2) {
        rade_text_v2_destroy(radeTextV2);
        radeTextV2 = nullptr;
    }
    if (r) {
        rade_close(r);
        r = nullptr;
    }
    if (lpcnetEnc) {
        lpcnet_encoder_destroy(lpcnetEnc);
        lpcnetEnc = nullptr;
    }
    if (fargan) {
        free(fargan);
        fargan = nullptr;
    }
    destroyResamplers();
    rxAccumulator.clear();
    txAccumulator.clear();
    txFeatureBuf.fill(0.0f);
    txFeatIdx = 0;
    farganReady = false;
    farganWarmupFrames = 0;
}

void RadeProcessor::destroyResamplers()
{
    if (rxDownsampler) { wf_resampler_destroy(rxDownsampler); rxDownsampler = nullptr; }
    if (rxUpsampler) { wf_resampler_destroy(rxUpsampler); rxUpsampler = nullptr; }
    if (txDownsampler) { wf_resampler_destroy(txDownsampler); txDownsampler = nullptr; }
    if (txUpsampler) { wf_resampler_destroy(txUpsampler); txUpsampler = nullptr; }
}

void RadeProcessor::setEnabled(bool enabled)
{
    enabled_ = enabled;
}

void RadeProcessor::processRx(audioPacket audio)
{
    if (!enabled_ || stopRequested.load(std::memory_order_relaxed) || !r || !fargan) return;

    const qint16 *inSamples = reinterpret_cast<const qint16 *>(audio.data.constData());
    int inCount = audio.data.size() / (int)sizeof(qint16);

    // Step 1: Resample radio rate -> 8kHz modem rate
    QVector<float> modemFloat;
    int modemCount;

    if (rxDownsampler) {
        spx_uint32_t inLen = inCount;
        spx_uint32_t outLen = (spx_uint32_t)(inCount * (double)MODEM_RATE / radioRate_) + 64;
        QVector<float> inFloat(inCount);
        for (int i = 0; i < inCount; i++)
            inFloat[i] = inSamples[i] / 32768.0f;

        modemFloat.resize(outLen);
        wf_resampler_process_float(rxDownsampler, 0, inFloat.data(), &inLen, modemFloat.data(), &outLen);
        modemCount = outLen;
        modemFloat.resize(modemCount);
    } else {
        modemCount = inCount;
        modemFloat.resize(modemCount);
        for (int i = 0; i < modemCount; i++)
            modemFloat[i] = inSamples[i] / 32768.0f;
    }

    // Step 2: Hilbert transform (real -> IQ complex)
    // Produces one RADE_COMP per input sample
    int iqBytes = modemCount * (int)sizeof(RADE_COMP);
    QByteArray iqBuf(iqBytes, 0);
    RADE_COMP *iq = reinterpret_cast<RADE_COMP *>(iqBuf.data());

    for (int i = 0; i < modemCount; i++) {
        float sample = modemFloat[i];

        // Update circular history buffer
        hilbertHistory[hilbertHistIdx] = sample;

        // Compute imaginary part via FIR convolution
        float imag = 0.0f;
        int idx = hilbertHistIdx;
        for (int k = 0; k < HILBERT_NTAPS; k++) {
            imag += hilbertCoeffs[k] * hilbertHistory[idx];
            idx--;
            if (idx < 0) idx = HILBERT_NTAPS - 1;
        }

        // Real part is delayed by HILBERT_DELAY samples
        int delayIdx = hilbertHistIdx - HILBERT_DELAY;
        if (delayIdx < 0) delayIdx += HILBERT_NTAPS;
        float real = hilbertHistory[delayIdx];

        iq[i].real = v2_ ? real * V2_RX_SCALE : real;
        iq[i].imag = v2_ ? imag * V2_RX_SCALE : imag;

        hilbertHistIdx = (hilbertHistIdx + 1) % HILBERT_NTAPS;
    }

    // Step 3: Accumulate IQ samples
    rxAccumulator.append(iqBuf);

    // Our own transmission stopped the received audio: symbols from before and
    // after it do not belong to one callsign.
    if (textV2Reset_) {
        textV2Reset_ = false;
        if (radeTextV2) rade_text_v2_rx_reset(radeTextV2);
    }

    // Step 4: Process complete frames via rade_rx
    int nin = rade_nin(r);
    while (rxAccumulator.size() >= nin * (int)sizeof(RADE_COMP)) {
        RADE_COMP *rxIn = reinterpret_cast<RADE_COMP *>(rxAccumulator.data());

        QVector<float> featOut(nFeaturesInOut);
        QVector<float> eooBits(nEooBits);
        int hasEoo = 0;

        const bool wasSync = rade_sync(r) != 0;
        int nOut = rade_rx(r, featOut.data(), &hasEoo, nEooBits ? eooBits.data() : nullptr, rxIn);

        if (radeTextV2) {
            if (nOut > 0) rade_text_v2_rx_symbol(radeTextV2, rade_rx_get_data_symbol(r));
            // The place in the callsign's cycle is lost with the sync.
            if (wasSync && !rade_sync(r)) rade_text_v2_rx_reset(radeTextV2);
        }

        // Decode callsign from EOO bits. Say what happened either way, so a
        // missing callsign in the log tells "no end of over seen" from "seen
        // but did not decode" (punch list 34c).
        if (hasEoo && radeText) {
            double mag = 0.0;
            for (float b : eooBits) mag += std::fabs(b);
            eooDecoded_ = false;
            rade_text_rx(radeText, eooBits.data(), nEooBits);
            if (eooDecoded_)
                ;   // radeTextRxCallback logged it
            else
                qInfo() << "RADE: end of over seen, callsign did not decode (none sent, or too weak); mean |sym|"
                        << QString::number(nEooBits ? mag / nEooBits : 0.0, 'f', 2)
                        << "SNR" << QString::number(rade_snrdB_3k_est(r), 'f', 1);
        }

        // Remove consumed samples
        rxAccumulator.remove(0, nin * sizeof(RADE_COMP));

        // Update nin for next iteration (dynamic, like freedv_nin)
        nin = rade_nin(r);

        if (nOut > 0) {
            int nFrames = nOut / RADE_NB_TOTAL_FEATURES;

            for (int f = 0; f < nFrames; f++) {
                float *feat = featOut.data() + f * RADE_NB_TOTAL_FEATURES;

                if (!farganReady) {
                    // Warmup: accumulate first 5 frames
                    memcpy(farganWarmupBuf.data() + farganWarmupFrames * RADE_NB_TOTAL_FEATURES,
                           feat, RADE_NB_TOTAL_FEATURES * sizeof(float));
                    farganWarmupFrames++;

                    if (farganWarmupFrames >= 5) {
                        // Pack features at stride NB_FEATURES (not NB_TOTAL_FEATURES)
                        QVector<float> packed(5 * NB_FEATURES, 0.0f);
                        for (int i = 0; i < 5; i++)
                            memcpy(packed.data() + i * NB_FEATURES,
                                   farganWarmupBuf.data() + i * RADE_NB_TOTAL_FEATURES,
                                   NB_FEATURES * sizeof(float));

                        float zeros[LPCNET_FRAME_SZ] = {0};
                        fargan_cont(fargan, zeros, packed.data());
                        farganReady = true;
                    }
                    continue;
                }

                // Synthesize speech from features
                float fpcm[LPCNET_FRAME_SZ];
                fargan_synthesize(fargan, fpcm, feat);

                // Convert float -> int16
                QVector<qint16> speechOut(LPCNET_FRAME_SZ);
                for (int s = 0; s < LPCNET_FRAME_SZ; s++) {
                    float v = fpcm[s] * 32768.0f;
                    if (v > 32767.0f) v = 32767.0f;
                    if (v < -32767.0f) v = -32767.0f;
                    speechOut[s] = (qint16)floor(0.5 + (double)v);
                }

                // Resample 16kHz -> radio rate
                QByteArray speechData;
                if (rxUpsampler) {
                    spx_uint32_t inLen = LPCNET_FRAME_SZ;
                    spx_uint32_t outLen = (spx_uint32_t)(LPCNET_FRAME_SZ * (double)radioRate_ / SPEECH_RATE) + 64;
                    QVector<float> inFloat(LPCNET_FRAME_SZ);
                    for (int i = 0; i < LPCNET_FRAME_SZ; i++)
                        inFloat[i] = speechOut[i] / 32768.0f;

                    QVector<float> outFloat(outLen);
                    wf_resampler_process_float(rxUpsampler, 0, inFloat.data(), &inLen, outFloat.data(), &outLen);

                    speechData.resize(outLen * sizeof(qint16));
                    qint16 *out = reinterpret_cast<qint16 *>(speechData.data());
                    for (spx_uint32_t i = 0; i < outLen; i++)
                        out[i] = qBound(-32768, (int)(outFloat[i] * 32768.0f), 32767);
                } else {
                    speechData = QByteArray(reinterpret_cast<const char *>(speechOut.data()),
                                            LPCNET_FRAME_SZ * sizeof(qint16));
                }

                audioPacket out;
                out.data = speechData;
                out.time = QTime::currentTime();
                out.seq = audio.seq;
                out.sent = 0;
                out.volume = audio.volume;
                emit rxReady(out);
            }
        }

        // Emit stats (report -5 dB when not synced, like other FreeDV modes)
        bool sync = rade_sync(r) != 0;
        float snr = sync ? (float)rade_snrdB_3k_est(r) : -5.0f;
        float foff = rade_freq_offset(r);
        emit statsUpdate(snr, sync, foff, rade_mistune(r));

        // Reset FARGAN on loss of sync
        if (!sync && farganReady) {
            fargan_init(fargan);
            farganReady = false;
            farganWarmupFrames = 0;
        }
    }
}

void RadeProcessor::processTx(audioPacket audio)
{
    if (!enabled_ || stopRequested.load(std::memory_order_relaxed) || !r || !lpcnetEnc) return;

    const qint16 *inSamples = reinterpret_cast<const qint16 *>(audio.data.constData());
    int inCount = audio.data.size() / (int)sizeof(qint16);

    // Step 1: Resample radio rate -> 16kHz speech rate
    QByteArray speechBuf;
    if (txDownsampler) {
        spx_uint32_t inLen = inCount;
        spx_uint32_t outLen = (spx_uint32_t)(inCount * (double)SPEECH_RATE / radioRate_) + 64;
        QVector<float> inFloat(inCount);
        for (int i = 0; i < inCount; i++)
            inFloat[i] = inSamples[i] / 32768.0f;

        QVector<float> outFloat(outLen);
        wf_resampler_process_float(txDownsampler, 0, inFloat.data(), &inLen, outFloat.data(), &outLen);

        speechBuf.resize(outLen * sizeof(qint16));
        qint16 *out = reinterpret_cast<qint16 *>(speechBuf.data());
        for (spx_uint32_t i = 0; i < outLen; i++)
            out[i] = qBound(-32768, (int)(outFloat[i] * 32768.0f), 32767);
    } else {
        speechBuf = audio.data;
    }

    // Step 2: Accumulate speech samples
    txAccumulator.append(speechBuf);

    // Step 3: Process 10ms frames (160 samples at 16kHz)
    while (txAccumulator.size() >= LPCNET_FRAME_SZ * (int)sizeof(qint16)) {
        const qint16 *pcm = reinterpret_cast<const qint16 *>(txAccumulator.constData());

        // Extract features for this 10ms frame
        // lpcnet_compute_single_frame_features expects opus_int16 (= int16_t)
        lpcnet_compute_single_frame_features(lpcnetEnc,
            const_cast<opus_int16 *>(reinterpret_cast<const opus_int16 *>(pcm)),
            txFeatureBuf.data() + txFeatIdx * RADE_NB_TOTAL_FEATURES,
            archFlags);

        txAccumulator.remove(0, LPCNET_FRAME_SZ * sizeof(qint16));
        txFeatIdx++;

        // When we have enough feature frames, encode a modem frame
        if (txFeatIdx >= framesPerMf) {
            QVector<RADE_COMP> iqOut(nTxOut);
            if (radeTextV2) {
                rade_tx_set_data_symbol(r, rade_text_v2_tx_next_symbol(radeTextV2));
                textV2Reset_ = true;
            }
            int nOut = rade_tx(r, iqOut.data(), txFeatureBuf.data());
            txFeatIdx = 0;

            if (nOut > 0) {
                // Convert complex IQ -> real modem PCM (extract real part)
                // Scale down to match codec2 FreeDV output levels (~5% ALC)
                QVector<qint16> modemOut(nOut);
                for (int i = 0; i < nOut; i++) {
                    float v = iqOut[i].real * 32768.0f * txScale();
                    if (v > 32767.0f) v = 32767.0f;
                    if (v < -32767.0f) v = -32767.0f;
                    modemOut[i] = (qint16)v;
                }

                // Resample 8kHz -> radio rate
                QByteArray modemData;
                if (txUpsampler) {
                    spx_uint32_t inLen = nOut;
                    spx_uint32_t outLen = (spx_uint32_t)(nOut * (double)radioRate_ / MODEM_RATE) + 64;
                    QVector<float> inFloat(nOut);
                    for (int i = 0; i < nOut; i++)
                        inFloat[i] = modemOut[i] / 32768.0f;

                    QVector<float> outFloat(outLen);
                    wf_resampler_process_float(txUpsampler, 0, inFloat.data(), &inLen, outFloat.data(), &outLen);

                    modemData.resize(outLen * sizeof(qint16));
                    qint16 *out = reinterpret_cast<qint16 *>(modemData.data());
                    for (spx_uint32_t i = 0; i < outLen; i++)
                        out[i] = qBound(-32768, (int)(outFloat[i] * 32768.0f), 32767);
                } else {
                    modemData = QByteArray(reinterpret_cast<const char *>(modemOut.data()),
                                           nOut * sizeof(qint16));
                }

                audioPacket out;
                out.data = modemData;
                out.time = QTime::currentTime();
                out.seq = audio.seq;
                out.sent = 0;
                out.volume = audio.volume;
                emit txReady(out);
            }

            // Prepare EOO bits on first modem frame if not already done
            if (!txEooPrepared) {
                prepareTxEooBits();
                txEooPrepared = true;
            }
        }
    }
}

void RadeProcessor::setTxCallsign(const QString &callsign)
{
    QMutexLocker lock(&callsignMutex_);
    txCallsign_ = callsign.toUpper().trimmed();
    txEooPrepared = false;  // re-encode on next TX
    lock.unlock();
    setTextV2Callsign();
}

void RadeProcessor::setTextV2Callsign()
{
    if (!radeTextV2) return;
    QMutexLocker lock(&callsignMutex_);
    const QByteArray cs = txCallsign_.toLatin1();
    rade_text_v2_generate_tx_string(radeTextV2, cs.constData(), cs.size());
    if (!cs.isEmpty()) qInfo() << "RADE: V2 sends the callsign" << txCallsign_ << "through the over";
}

void RadeProcessor::textV2RxCallback(rade_text_v2_t, const char *txt, int length, void *state)
{
    RadeProcessor *self = static_cast<RadeProcessor *>(state);
    const QString callsign = QString::fromLatin1(txt, length).trimmed();
    if (!callsign.isEmpty()) emit self->rxCallsign(callsign);
}

void RadeProcessor::prepareTxEooBits()
{
    if (!r || !radeText) return;

    QMutexLocker lock(&callsignMutex_);
    QByteArray cs = txCallsign_.toLatin1();
    if (cs.isEmpty()) return;

    QVector<float> eooBits(nEooBits, 0.0f);
    rade_text_generate_tx_string(radeText, cs.constData(), cs.size(),
                                 eooBits.data(), nEooBits);
    rade_tx_set_eoo_bits(r, eooBits.data());
    qInfo() << "RADE: encoded TX callsign" << txCallsign_ << "into EOO bits";
}

void RadeProcessor::sendEoo()
{
    QByteArray data = generateEooAudio();
    if (!data.isEmpty()) {
        audioPacket out;
        out.data = data;
        out.time = QTime::currentTime();
        out.seq = 0;
        out.sent = 0;
        out.volume = 1.0;
        emit txReady(out);
    }
}

QByteArray RadeProcessor::generateEooAudio()
{
    if (!r || !enabled_) {
        qInfo() << "RADE: generateEooAudio early return, r=" << (r != nullptr) << "enabled=" << enabled_;
        return QByteArray();
    }

    // Generate EOO frame (carries the encoded callsign)
    QVector<RADE_COMP> iqOut(nTxEooOut);
    int nOut = rade_tx_eoo(r, iqOut.data());

    if (nOut <= 0) {
        txEooPrepared = false;
        return QByteArray();
    }

    QVector<qint16> modemOut(nOut);
    for (int i = 0; i < nOut; i++) {
        float v = iqOut[i].real * 32768.0f * txScale();
        modemOut[i] = (qint16)qBound(-32768.0f, v, 32767.0f);
    }

    // Resample 8kHz -> radio rate
    QByteArray modemData;
    if (txUpsampler) {
        spx_uint32_t inLen = nOut;
        spx_uint32_t outLen = (spx_uint32_t)(nOut * (double)radioRate_ / MODEM_RATE) + 64;
        QVector<float> inFloat(nOut);
        for (int i = 0; i < nOut; i++)
            inFloat[i] = modemOut[i] / 32768.0f;

        QVector<float> outFloat(outLen);
        wf_resampler_process_float(txUpsampler, 0, inFloat.data(), &inLen,
                                   outFloat.data(), &outLen);

        modemData.resize(outLen * sizeof(qint16));
        qint16 *out = reinterpret_cast<qint16 *>(modemData.data());
        for (spx_uint32_t i = 0; i < outLen; i++)
            out[i] = qBound(-32768, (int)(outFloat[i] * 32768.0f), 32767);
    } else {
        modemData = QByteArray(reinterpret_cast<const char *>(modemOut.data()),
                               nOut * sizeof(qint16));
    }

    qInfo() << "RADE: generated EOO frame (" << nOut << "IQ samples," << modemData.size() << "bytes)";
    txEooPrepared = false;  // re-encode for next TX session
    return modemData;
}

void RadeProcessor::radeTextRxCallback(rade_text_t, const char *txt,
                                       int length, void *state)
{
    RadeProcessor *self = static_cast<RadeProcessor *>(state);
    QString callsign = QString::fromLatin1(txt, length).trimmed();
    if (!callsign.isEmpty()) {
        self->eooDecoded_ = true;
        qInfo() << "RADE: decoded callsign from EOO:" << callsign;
        emit self->rxCallsign(callsign);
    }
}

// 16-bit mono PCM out of a WAV file; false (with the reason printed) if it is not one.
static bool readTestWav(const QString &path, QByteArray &pcm, int &rate)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { std::fprintf(stderr, "rade-rx-test: cannot open %s\n", qPrintable(path)); return false; }
    const QByteArray wav = f.readAll();
    // RIFF / WAVE, PCM 16-bit mono: find "fmt " and "data"
    if (wav.size() < 44 || !wav.startsWith("RIFF") || wav.mid(8, 4) != "WAVE") { std::fprintf(stderr, "rade-rx-test: not a WAV file\n"); return false; }
    rate = 0;
    int pos = 12, channels = 0, bits = 0, dataPos = -1, dataLen = 0;
    while (pos + 8 <= wav.size()) {
        const QByteArray id = wav.mid(pos, 4);
        const int len = qFromLittleEndian<qint32>(reinterpret_cast<const uchar *>(wav.constData() + pos + 4));
        if (id == "fmt ") {
            const uchar *p = reinterpret_cast<const uchar *>(wav.constData() + pos + 8);
            channels = qFromLittleEndian<quint16>(p + 2);
            rate = qFromLittleEndian<qint32>(p + 4);
            bits = qFromLittleEndian<quint16>(p + 14);
        } else if (id == "data") {
            dataPos = pos + 8;
            dataLen = qMin(len, wav.size() - dataPos);
            break;
        }
        pos += 8 + len + (len & 1);
    }
    if (dataPos < 0 || channels != 1 || bits != 16 || rate <= 0) {
        std::fprintf(stderr, "rade-rx-test: need 16-bit mono PCM (got %d ch, %d bit, %d Hz)\n", channels, bits, rate);
        return false;
    }
    pcm = wav.mid(dataPos, dataLen);
    return true;
}

int RadeProcessor::runWavTest(const QString &path, bool v2)
{
    QByteArray pcm;
    int rate = 0;
    if (!readTestWav(path, pcm, rate)) return 2;
    RadeProcessor rp;
    QStringList calls;
    QObject::connect(&rp, &RadeProcessor::rxCallsign, [&calls](const QString &c) {
        calls << c;
        std::printf("callsign %s\n", qPrintable(c));
        std::fflush(stdout);
    });
    if (!rp.init(quint32(rate), v2)) { std::fprintf(stderr, "rade-rx-test: RADE init failed\n"); return 2; }
    int frames = 0, synced = 0;
    float best = -99.0f;
    int high = 0, low = 0;
    QObject::connect(&rp, &RadeProcessor::statsUpdate, [&](float snr, bool sync, float, int mistune) {
        ++frames;
        if (mistune > 0) ++high; else if (mistune < 0) ++low;
        if (sync) { ++synced; best = qMax(best, snr); }
    });
    const int chunk = rate / 50 * 2;   // 20 ms, as the radio's audio arrives
    for (int off = 0; off + chunk <= pcm.size(); off += chunk) {
        audioPacket pkt;
        pkt.data = pcm.mid(off, chunk);
        rp.processRx(pkt);
    }
    std::printf("sync %d %% of the time, best SNR %.1f dB\n", frames ? 100 * synced / frames : 0, double(synced ? best : 0.0f));
    if (high + low) std::printf("signal too %s in the audio to lock\n", high > low ? "high" : "low");
    std::printf("rade-rx-test: %d callsign(s) decoded\n", int(calls.size()));
    rp.cleanup();
    return calls.isEmpty() ? 1 : 0;
}

int RadeProcessor::runLoopTest(const QString &path, bool v2)
{
    QByteArray pcm;
    int rate = 0;
    if (!readTestWav(path, pcm, rate)) return 2;
    RadeProcessor tx, rx;
    if (!tx.init(quint32(rate), v2) || !rx.init(quint32(rate), v2)) { std::fprintf(stderr, "rade-loop-test: RADE init failed\n"); return 2; }
    tx.setTxCallsign(QStringLiteral("VE3TEST"));
    QByteArray air, speech;
    QStringList calls;
    int frames = 0, synced = 0;
    float best = -99.0f;
    QObject::connect(&tx, &RadeProcessor::txReady, [&](const audioPacket &p) { air += p.data; });
    QObject::connect(&rx, &RadeProcessor::rxReady, [&](const audioPacket &p) { speech += p.data; });
    QObject::connect(&rx, &RadeProcessor::rxCallsign, [&](const QString &c) { calls << c; });
    QObject::connect(&rx, &RadeProcessor::statsUpdate, [&](float snr, bool sync, float, int) {
        ++frames;
        if (sync) { ++synced; best = qMax(best, snr); }
    });
    const int chunk = rate / 50 * 2;
    auto run = [chunk](const QByteArray &in, const std::function<void(const audioPacket &)> &fn) {
        for (int off = 0; off + chunk <= in.size(); off += chunk) { audioPacket p; p.data = in.mid(off, chunk); fn(p); }
    };
    run(pcm, [&](const audioPacket &p) { tx.processTx(p); });
    tx.sendEoo();
    const double airSeconds = air.size() / 2.0 / rate;
    double sq = 0.0;
    int peak = 0;
    const qint16 *a = reinterpret_cast<const qint16 *>(air.constData());
    for (int i = 0; i < air.size() / 2; ++i) { sq += double(a[i]) * a[i]; peak = qMax(peak, qAbs(int(a[i]))); }
    air.append(QByteArray(rate * 2, 0));         // a second of silence after the over
    run(air, [&](const audioPacket &p) { rx.processRx(p); });
    std::printf("sent %.1f s (rms %.0f, peak %d), heard %.1f s of speech, sync %d %%, best SNR %.1f dB, callsigns: %s\n",
                airSeconds, std::sqrt(sq / qMax(1, a ? int(airSeconds * rate) : 1)), peak, speech.size() / 2.0 / rate,
                frames ? 100 * synced / frames : 0, double(synced ? best : 0.0f), qPrintable(calls.join(' ')));
    // The speech that comes out against what went in: loudness per 20 ms, at
    // the delay that fits best.
    auto envelope = [rate](const QByteArray &b) {
        const int step = rate / 50, n = b.size() / 2 / step;
        const qint16 *s = reinterpret_cast<const qint16 *>(b.constData());
        std::vector<double> e(size_t(n), 0.0);
        for (int i = 0; i < n; ++i) {
            double p = 1.0;
            for (int k = 0; k < step; ++k) p += double(s[i * step + k]) * s[i * step + k];
            e[size_t(i)] = std::log10(p / step + 100.0);
        }
        return e;
    };
    const std::vector<double> ein = envelope(pcm), eout = envelope(speech);
    double match = 0.0;
    for (int lag = -50; lag <= 50; ++lag) {
        double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0; int n = 0;
        for (int i = 0; i < int(ein.size()); ++i) {
            if (i + lag < 0 || i + lag >= int(eout.size())) continue;
            const double x = ein[size_t(i)], y = eout[size_t(i + lag)];
            sa += x; sb += y; saa += x * x; sbb += y * y; sab += x * y; ++n;
        }
        if (n < 100) continue;
        const double d = (saa - sa * sa / n) * (sbb - sb * sb / n);
        if (d > 0) match = qMax(match, (sab - sa * sb / n) / std::sqrt(d));
    }
    std::printf("speech match %.2f\n", match);
    const bool ok = match > 0.85 && calls.contains(QStringLiteral("VE3TEST")) && speech.size() > pcm.size() * 7 / 10;
    std::printf("rade-loop-test: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
