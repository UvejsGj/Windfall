// Host-only timer tests. The Windows thread pool supplies real callbacks.
// All packet memory, clock samples, replies and device state are synthetic.
#pragma once
#include "packet-watch.h"
#include "deadline-tests.h"

typedef struct {
    SRWLOCK lock;
    WF_PACKET_WATCH watch;
    WF_LIFE *life;
    HANDLE arrived;
    WF_PACKET_ID sample;
    unsigned calls, delay;
} WF_TEST_TIMER;

static VOID CALLBACK WatchCallback(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_TIMER timer)
{
    (void)instance;
    (void)timer;
    WF_TEST_TIMER *f = context;
    SetEvent(f->arrived);
    AcquireSRWLockExclusive(&f->lock);
    WfWatchBegin(&f->watch, f->life, f->sample, 1);
    f->delay = WfWatchEnd(&f->watch, f->life);
    ++f->calls;
    ReleaseSRWLockExclusive(&f->lock);
}

// Hold the packet lock until the Windows callback has started. Exercise
// expiry, completion, shutdown and replacement on the other side of that
// lock. Never return with an outstanding thread or a referenced fixture.
static int WatchInterleavings(WF_LIFE *l)
{
    WF_TEST_TIMER f = {0};
    InitializeSRWLock(&f.lock);
    f.arrived = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!f.arrived) return 0;
    PTP_TIMER timer = CreateThreadpoolTimer(WatchCallback, &f, NULL);
    if (!timer) {
        CloseHandle(f.arrived);
        return 0;
    }
    int ok = 1;
    for (unsigned i = 0; ok && i < 128; ++i) {
        unsigned mode = i % 4;
        AcquireSRWLockExclusive(&f.lock);
        f.life = l;
        f.sample = WF_PACKET_WAIT_MS;
        WF_PACKET_ID old = TestOpen(l, lifeSender), ticket = ~0ULL;
        WfWatchBegin(&f.watch, l, 0, 0);
        f.watch.epoch = old;
        if (!old || !DeadlineSend(l, &ticket) || WfWatchEnd(&f.watch, l) != WF_PACKET_WAIT_MS)
            ok = 0;
        FILETIME immediate = {0, 0};
        SetThreadpoolTimer(timer, &immediate, 0, 0);
        if (WaitForSingleObject(f.arrived, 5000) != WAIT_OBJECT_0) ok = 0;
        if (mode == 1) {
            WfWatchBegin(&f.watch, l, f.sample - 1, 0);
            if (!TestRetire(l, old, ticket) || WfWatchEnd(&f.watch, l)) ok = 0;
        } else if (mode == 2) {
            WfWatchStop(&f.watch);
            WfLifeDrain(l);
            f.life = NULL;
        } else if (mode == 3) {
            WfWatchBegin(&f.watch, l, f.sample - 1, 0);
            if (!WfLifeRevokeChannel(l, old) || WfWatchEnd(&f.watch, l)) ok = 0;
            f.watch.epoch = TestOpen(l, lifeSender);
            if (!f.watch.epoch || f.watch.epoch == old || !DeadlineSend(l, &ticket) ||
                WfWatchEnd(&f.watch, l)) ok = 0; // reuse the earlier callback
        }
        ReleaseSRWLockExclusive(&f.lock);
        SetThreadpoolTimer(timer, NULL, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer, FALSE);
        if (f.calls != i + 1 || f.delay != (mode == 3 ? WF_PACKET_WAIT_MS - 1 : 0) ||
            f.watch.armed != (mode == 3) || l->expiredTxEpoch != (mode == 0 ? old : 0) ||
            l->pending != (mode == 3 ? 1u : 0u)) ok = 0;
        if (mode == 3 && !TestRetire(l, f.watch.epoch, ticket)) ok = 0;
        WfWatchStop(&f.watch);
        WfLifeDrain(l);
    }
    CloseThreadpoolTimer(timer);
    CloseHandle(f.arrived);
    return ok;
}

static int WatchTests(void)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    LIFE_TEST owner = {0};
    WF_LIFE *l = &owner.life;
    l->ops = &ops;
    l->owner = &owner;
    l->binding = l->session = 1;
    l->phase = WfLifeReady;
    l->tx = &testTx;
    l->rx = &testRx;
    l->stream = &testStream;
    WF_PACKET_WATCH w = {0};
    WF_QUEUE_PLAN plan;
    WF_PACKET_ID first, second;
    WfWatchBegin(&w, l, 100, 0);
    w.epoch = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    CHECK(w.epoch && WfWatchEnd(&w, l) == WF_PACKET_WAIT_MS);
    CHECK(WfWatchTime(&w, ~0ULL) == 100 && w.armed);
    for (unsigned i = 1; i < WF_PACKET_WAIT_MS; ++i) {
        WfWatchBegin(&w, l, 100 + i, 1);
        CHECK(WfWatchEnd(&w, l) == WF_PACKET_WAIT_MS - i);
    }
    WfWatchBegin(&w, l, 100 + WF_PACKET_WAIT_MS, 1);
    CHECK(!WfWatchEnd(&w, l) && !w.epoch && !w.armed && !l->queue.phase && !l->expiredTxEpoch);

    // A quiet receiver consumes no timer. The first outstanding send arms
    // one. A reply at the deadline cannot retire the expired submission.
    WfWatchBegin(&w, l, 0, 0);
    WF_PACKET_ID epoch = TestOpen(l, lifeSender);
    w.epoch = epoch;
    CHECK(epoch && !WfWatchEnd(&w, l));
    WfWatchBegin(&w, l, 20000, 0);
    CHECK(DeadlineSend(l, &first) && WfWatchEnd(&w, l) == WF_PACKET_WAIT_MS);
    WfWatchBegin(&w, l, 24999, 0);
    CHECK(DeadlineSend(l, &second) && TestRetire(l, epoch, first));
    CHECK(!WfWatchEnd(&w, l) && w.armed);
    WfWatchBegin(&w, l, 25000, 1);
    CHECK(WfWatchEnd(&w, l) == 4999);
    WfWatchBegin(&w, l, 29999, 0);
    CHECK(!TestRetire(l, epoch, second) && !WfWatchEnd(&w, l));
    CHECK(l->expiredTxEpoch == epoch && !w.epoch && w.armed);
    CHECK(!WfLifeRevokeChannel(l, epoch - 1) && l->expiredTxEpoch == epoch);
    CHECK(WfLifeRevokeChannel(l, epoch) && !l->expiredTxEpoch);

    // Old callbacks cannot switch a manual session to the platform clock.
    epoch = TestOpen(l, lifeSender);
    CHECK(epoch && DeadlineSend(l, &first) && WfLifePoll(l, epoch, 7));
    WfWatchBegin(&w, l, ~0ULL, 1);
    CHECK(!WfWatchEnd(&w, l) && !w.armed && WfWatchTime(&w, 8) == 8);
    CHECK(l->queue.lastPoll == 7 && TestRetire(l, epoch, first));
    WfLifeDrain(l);

    // Rollback and removal close the link without a missing-reply signal.
    for (unsigned loss = 0; loss < 2; ++loss) {
        WfWatchBegin(&w, l, 3, 0);
        w.epoch = TestOpen(l, lifeSender);
        CHECK(w.epoch && DeadlineSend(l, &first) && WfWatchEnd(&w, l) == WF_PACKET_WAIT_MS);
        owner.lost = (int)loss;
        WfWatchBegin(&w, l, loss ? 5003 : 2, 1);
        CHECK(!WfWatchEnd(&w, l) && !w.epoch && !l->expiredTxEpoch && !l->pending);
        owner.lost = 0;
    }
    CHECK(WatchInterleavings(l));
    puts("PASS: passive watchdog, quiet expiry and 128 Windows timer callback races.");
    return 0;
}
