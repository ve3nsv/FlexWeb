// See include/nnrstage.h.
#include "nnrstage.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QVector>
#include <QtGlobal>
#include <cmath>

nnrStage::nnrStage() { cfg.load(); }
nnrStage::~nnrStage() = default;

void nnrStage::resetLadder()
{
    steppedDown = onNr2 = false;
    chain.setNnrStepDown(false);
    loadEma = 0.0;
    loadBlocks = 0;
}

bool nnrStage::set(const QString& key, int value)
{
    const int on = cfg.on, kind = cfg.kind, model = cfg.model;
    if (!cfg.set(key, value)) return false;
    // The operator chose a reducer or model: their choice, measured afresh.
    if (cfg.on != on || cfg.kind != kind || cfg.model != model) resetLadder();
    chain.applyConfig(cfg);
    cfg.save();
    return true;
}

bool nnrStage::adopt(const QJsonObject& state)
{
    rxNrConfig c = cfg;
    for (auto it = state.begin(); it != state.end(); ++it) {
        if (!rxNrConfig::isKey(it.key())) continue;
        const QJsonValue v = it.value();
        if (v.isBool()) c.set(it.key(), v.toBool() ? 1 : 0);
        else if (v.isDouble()) c.set(it.key(), v.toInt());
    }
    // The Flex measured Premium too slow on this PC (or handed over to NR2):
    // start where it ended up, not on Premium again.
    const bool flexDown = state.value("nnrStepDown").toBool();
    const bool flexNr2 = state.value("nnrOnNr2").toBool();
    QJsonObject a, b;
    cfg.toJson(a);
    c.toJson(b);
    const bool changed = a != b;
    if (changed && (c.on != cfg.on || c.kind != cfg.kind || c.model != cfg.model)) resetLadder();
    if (flexDown && !steppedDown) { steppedDown = true; chain.setNnrStepDown(true); }
    if (flexNr2) onNr2 = true;
    if (!changed) return false;
    cfg = c;
    chain.applyConfig(cfg);
    return true;
}

void nnrStage::measure(double procSec, double blockSec)
{
    if (blockSec <= 0.0) return;
    const double l = procSec / blockSec;
    loadEma = loadEma == 0.0 ? l : loadEma * 0.95 + l * 0.05;
    // The first blocks after a start include the warm-up: not yet a measure.
    if (++loadBlocks < 50 || cfg.kind != rxNrConfig::NNR || chain.kind() != rxNrConfig::NNR) return;
    if (chain.nnrModelInUse() == 1 && loadEma > kPremiumMaxLoad) {
        qWarning().noquote() << QString("NNR Premium too slow here (%1 % of real time on the web server's thread) - "
                                        "using Standard until NNR is chosen again").arg(int(std::lround(100.0 * loadEma)));
        steppedDown = true;
        chain.setNnrStepDown(true);
        loadEma = 0.0;
        loadBlocks = 0;
    } else if (chain.nnrModelInUse() == 0 && loadEma > kStandardMaxLoad) {
        qWarning().noquote() << QString("NNR Standard too slow here (%1 % of real time on the web server's thread) - "
                                        "NR2 takes over until NNR is chosen again").arg(int(std::lround(100.0 * loadEma)));
        onNr2 = true;
        loadEma = 0.0;
        loadBlocks = 0;
    }
}

bool nnrStage::process(QByteArray& pcm, int rate, bool allowed)
{
    const int want = cfg.kind == rxNrConfig::NNR && onNr2 ? int(rxNrConfig::NR2) : cfg.kind;
    const int kind = cfg.on && allowed && rxNr::rateOk(want, rate) ? want : -1;
    // Off and already faded out: nothing to do.
    if (kind < 0 && !chain.current() && !wasActive) return false;
    const int n = pcm.size() / 2;
    qint16* s = reinterpret_cast<qint16*>(pcm.data());
    QVector<float> v(n);
    for (int i = 0; i < n; ++i) v[i] = s[i] / 32768.0f;
    const int before = chain.kind();
    const bool running = kind >= 0 && kind == before;
    QElapsedTimer t;
    t.start();
    chain.run(v, kind, rate, cfg);
    if (running) measure(t.nsecsElapsed() / 1e9, double(n) / rate);
    else { loadEma = 0.0; loadBlocks = 0; }
    for (int i = 0; i < n; ++i) s[i] = qint16(qBound(-32768, int(v[i] * 32767.0f), 32767));
    if (chain.failed()) {
        qWarning().noquote() << QString("%1 could not start at %2 Hz").arg(rxNr::name(cfg.kind)).arg(rate);
        cfg.on = 0;                 // and the page is told (state() below)
        wasActive = chain.current() != nullptr;
        return true;
    } else if (chain.current() && chain.kind() != before) {
        qInfo().noquote() << QString("%1 on (receive audio)%2, delay %3 ms")
            .arg(rxNr::name(chain.kind()))
            .arg(chain.kind() == rxNrConfig::NNR ? (chain.nnrModelInUse() ? ", model Premium" : ", model Standard") : "")
            .arg(chain.current()->delayMs());
    }
    const bool nowActive = chain.current() != nullptr;
    if (nowActive == wasActive) return false;
    wasActive = nowActive;
    return true;
}

float nnrStage::gain() const { return chain.current() ? chain.current()->gain() : 1.0f; }

QJsonObject nnrStage::state() const
{
    QJsonObject st;
    cfg.toJson(st);
    st["nnrModelInUse"] = chain.current() && chain.kind() == rxNrConfig::NNR ? chain.nnrModelInUse() : cfg.model;
    st["nnrActive"] = wasActive;
    st["nnrDelayMs"] = chain.current() ? chain.current()->delayMs() : 0;
    return st;
}
