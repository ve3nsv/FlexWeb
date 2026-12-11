#pragma once

// The receive noise reduction (nnrStage) off the web server's thread: NNR
// takes a large share of real time on a slow PC, and on the web thread that
// stalled the vote, the browsers and the page (1.0.236). webServer posts each
// block of RX audio here in order and sends what comes back. The stage
// itself stays owned by webServer and is shared under `mutex` (settings and
// state are read and changed from the web thread).

#include <QByteArray>
#include <QMutex>
#include <QMutexLocker>
#include <QObject>
#include <memory>

#include "nnrstage.h"

class nnrWorker : public QObject
{
    Q_OBJECT
public:
    nnrWorker(QMutex* m, std::unique_ptr<nnrStage>* s) : mutex(m), stage(s) {}

public slots:
    void process(QByteArray pcm, int rate, bool allowed)
    {
        bool changed = false, active = false;
        float gain = 1.0f;
        {
            QMutexLocker l(mutex);
            if (*stage) {
                changed = (*stage)->process(pcm, rate, allowed);
                active = (*stage)->active();
                gain = (*stage)->gain();
            }
        }
        emit done(pcm, changed, active, gain);
    }

signals:
    // `changed`: the reducer went on or off (the page is told).
    void done(QByteArray pcm, bool changed, bool active, float gain);

private:
    QMutex* mutex;
    std::unique_ptr<nnrStage>* stage;
};
