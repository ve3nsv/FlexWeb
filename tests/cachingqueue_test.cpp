// cachingQueue: PTT goes ahead of the queue and is sent at once (audit 6.2),
// and a changed short value is a change (audit 6.4). Built by
// tests/test_cachingqueue.py.
#include "cachingqueue.h"
#include <QElapsedTimer>
#include <cstdio>


static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

struct Sent { funcs func; QVariant param; qint64 ms; };

class cachingQueueTest {
public:
    static bool compare(QVariant a, QVariant b) { return cachingQueue::getInstance()->compare(a, b); }
};

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);
    cachingQueue* q = cachingQueue::getInstance();

    // 6.4
    CHECK(cachingQueueTest::compare(QVariant::fromValue<short>(5), QVariant::fromValue<short>(-7)));
    CHECK(!cachingQueueTest::compare(QVariant::fromValue<short>(5), QVariant::fromValue<short>(5)));

    // 6.2
    QMutex m;
    QList<Sent> sent;
    QElapsedTimer t;
    QObject::connect(q, &cachingQueue::haveCommand, [&](funcs f, QVariant v, uchar) {
        QMutexLocker l(&m);
        sent.append({f, v, t.elapsed()});
    });
    auto take = [&](int ms) { QThread::msleep(ulong(ms)); QMutexLocker l(&m); auto s = sent; sent.clear(); return s; };
    const int tick = 100;
    q->interval(tick);
    QThread::msleep(20);
    t.start();
    auto ptt = [&](bool on) { q->addUnique(priorityImmediate, queueItem(funcTransceiverStatus, QVariant::fromValue<bool>(on), false, 0)); };
    const funcs reads[] = {funcRfGain, funcAfGain, funcSquelch, funcRFPower, funcMicGain, funcNRLevel};

    // An unkey behind six reads: out at once, once more at the next tick.
    for (funcs f : reads) q->add(priorityImmediate, f);
    t.restart();
    ptt(false);
    QList<Sent> s = take(tick * 9);
    CHECK(s.size() == 8);
    CHECK(s.value(0).func == funcTransceiverStatus && !s.value(0).param.toBool() && s.value(0).ms < 40);
    CHECK(s.value(1).func == funcTransceiverStatus && s.value(1).ms > tick / 2);
    CHECK(s.value(2).func == funcRfGain);                 // the rest keeps its order
    CHECK(s.value(7).func == funcNRLevel);

    // Key-up with reads waiting: at once. With a frequency set waiting: after it.
    for (funcs f : reads) q->add(priorityImmediate, f);
    t.restart();
    ptt(true);
    s = take(tick * 9);
    CHECK(s.size() == 7 && s.value(0).func == funcTransceiverStatus && s.value(0).param.toBool() && s.value(0).ms < 40);
    for (funcs f : reads) q->add(priorityImmediate, f);
    q->addUnique(priorityImmediate, queueItem(funcSelectedFreq, QVariant::fromValue<uint>(7100000), false, 0));
    ptt(true);
    s = take(tick * 11);
    CHECK(s.size() == 8 && s.value(0).func == funcSelectedFreq && s.value(1).func == funcTransceiverStatus);

    // A key-up still waiting never follows a later unkey.
    q->addUnique(priorityImmediate, queueItem(funcSelectedFreq, QVariant::fromValue<uint>(7200000), false, 0));
    ptt(true);
    ptt(false);
    s = take(tick * 6);
    CHECK(s.size() == 3);
    for (const Sent& x : s) if (x.func == funcTransceiverStatus) CHECK(!x.param.toBool());
    // ... nor does the unkey's repeat follow a later key-up.
    ptt(false);
    QThread::msleep(20);
    ptt(true);
    s = take(tick * 4);
    CHECK(s.size() == 2 && s.last().param.toBool());

    // A refresh of a stale value (getCache) does not evict the queued set.
    for (funcs f : reads) q->add(priorityImmediate, f);
    q->addUnique(priorityImmediate, queueItem(funcUSBModLevel, QVariant::fromValue<ushort>(77), false, 0));
    q->getCache(funcUSBModLevel, 0);
    q->getCache(funcUSBModLevel, 0);
    s = take(tick * 10);
    CHECK(s.size() == 8 && s.value(6).func == funcUSBModLevel && s.value(6).param.toInt() == 77);
    CHECK(s.value(7).func == funcUSBModLevel && !s.value(7).param.isValid());

    std::printf(failures ? "%d FAILED\n" : "all passed (%d)\n", failures);
    return failures ? 1 : 0;
}
