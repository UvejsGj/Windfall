// Drive the same passive policy as the static KMDF library. Exercise
// deterministic interleavings, then a Windows user-mode thread pool.
#pragma once
#include "packet-work.h"

static int WorkCapture(WF_LIFE *l, unsigned count)
{
    const unsigned char record[8] = {4,0,0,0,0x45,0,0,0x80};
    WF_STREAM_CONTEXT origin = {l->epoch, ~0ULL, ~0ULL, {0}, 0, 0};
    for (unsigned i = 0; i < count; ++i) {
        WF_CAPTURE_OWNER c = WfCaptureOwner(l->epoch, l->stream->capture.submitted);
        if (WfLifeCapture(l, &c, &origin, 1, record, sizeof(record)) != WfStreamQueued)
            return 0;
    }
    return 1;
}

typedef struct {
    SRWLOCK lock;
    WF_PACKET_WORK pending;
    WF_LIFE *life;
    unsigned calls, active, failed, last, stale;
} WF_POOL_FIXTURE;

static VOID CALLBACK WorkPoolCallback(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work)
{
    (void)instance;
    WF_POOL_FIXTURE *f = context;
    AcquireSRWLockExclusive(&f->lock);
    ++f->calls;
    int stale = f->active && f->pending.queued != f->life->epoch;
    if (WfWorkRun(&f->pending, f->active ? f->life : NULL)) SubmitThreadpoolWork(work);
    unsigned visible = f->life->stream->visible;
    if (stale) {
        ++f->stale;
        if (visible != f->last) f->failed = 1;
    }
    if ((!f->active && visible) || visible < f->last || visible - f->last > WF_WORK_BUDGET)
        f->failed = 1;
    f->last = visible;
    ReleaseSRWLockExclusive(&f->lock);
}

// No CHECK exits while Windows still owns a callback. All state and
// input buffers remain live until the last thread has released the lock.
static int WorkPoolTests(WF_LIFE *l)
{
    WF_POOL_FIXTURE f = {0};
    InitializeSRWLock(&f.lock);
    f.life = l;
    PTP_WORK work = CreateThreadpoolWork(WorkPoolCallback, &f, NULL);
    if (!work) return 0;
    for (unsigned round = 0; round < 256 && !f.failed; ++round) {
        AcquireSRWLockExclusive(&f.lock);
        f.last = 0;
        f.active = 1;
        WF_PACKET_ID epoch = TestOpen(l, lifeSender);
        if (!epoch || !WorkCapture(l, WF_CAPTURE_DEPTH)) f.failed = 1;
        ReleaseSRWLockExclusive(&f.lock);
        for (unsigned i = 1; i <= WF_CAPTURE_DEPTH; ++i) {
            AcquireSRWLockExclusive(&f.lock);
            WF_CAPTURE_NOTICE result = WfWorkSignal(&f.pending, l, WfCaptureHead(epoch, i), 0);
            if (result == WfNoticeSchedule) SubmitThreadpoolWork(work);
            else if (result != WfNoticeCoalesced) f.failed = 1;
            ReleaseSRWLockExclusive(&f.lock);
        }
        if (round & 1u) {
            // Close the gate before flushing. A callback can be waiting for
            // this lock and must have a chance to acquire it before return.
            AcquireSRWLockExclusive(&f.lock);
            f.active = 0;
            f.last = 0;
            WfWorkCancel(&f.pending);
            WfLifeDrain(l);
            ReleaseSRWLockExclusive(&f.lock);
        }
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        AcquireSRWLockExclusive(&f.lock);
        if (f.pending.queued || f.pending.successor ||
            l->stream->visible != (f.active ? WF_CAPTURE_DEPTH : 0)) f.failed = 1;
        f.active = 0;
        WfWorkCancel(&f.pending);
        WfLifeDrain(l);
        ReleaseSRWLockExclusive(&f.lock);
        WaitForThreadpoolWorkCallbacks(work, FALSE);
    }
    CloseThreadpoolWork(work);
    return !f.failed && f.calls >= 256;
}

static int PacketWorkTests(void)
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
    WF_PACKET_WORK work = {0};
    WF_STREAM_WAKE wake;
    CHECK(!WfWorkRun(&work, l));
    for (unsigned count = 1; count <= WF_CAPTURE_DEPTH; ++count) {
        for (unsigned split = 1; split <= count; ++split) {
            WF_PACKET_ID epoch = TestOpen(l, lifeSender);
            CHECK(epoch && WorkCapture(l, count));
            CHECK(WfWorkSignal(&work, l, WfCaptureHead(epoch, split), 0) == WfNoticeSchedule);
            CHECK(WfWorkSignal(&work, l, WfCaptureHead(epoch, split), 0) == WfNoticeCoalesced);
            CHECK(WfLifeWake(l, epoch, &wake) == WfServiceIdle);
            int pending = WfWorkRun(&work, l);
            CHECK(pending == (split > WF_WORK_BUDGET));
            CHECK(testStream.visible == (pending ? WF_WORK_BUDGET : split));
            WF_CAPTURE_NOTICE late = WfWorkSignal(&work, l, WfCaptureHead(epoch, count), 0);
            CHECK(late == (pending ? WfNoticeCoalesced :
                           count == split ? WfNoticeIdle : WfNoticeSchedule));
            for (unsigned pass = 0; work.queued && pass < 2; ++pass) WfWorkRun(&work, l);
            CHECK(!work.queued && !work.successor && testStream.visible == count);
            CHECK(WfLifeWake(l, epoch, &wake) == WfServiceMore && wake.epoch == epoch);
            CHECK(!WfWorkRun(&work, l));
            WfLifeDrain(l);
        }
    }
    WF_PACKET_ID old = TestOpen(l, lifeSender);
    CHECK(old && WorkCapture(l, 16));
    CHECK(WfWorkSignal(&work, l, WfCaptureHead(old, 16), 0) == WfNoticeSchedule);
    CHECK(WfWorkRun(&work, l) && testStream.visible == 8);
    CHECK(WfLifeRevokeChannel(l, old));
    for (unsigned i = 0; i < 3; ++i) {
        WF_PACKET_ID epoch = TestOpen(l, lifeSender);
        CHECK(epoch && WorkCapture(l, 4));
        CHECK(WfWorkSignal(&work, l, WfCaptureHead(epoch, 4), 0) == WfNoticeCoalesced);
        CHECK(work.queued == old && work.successor == epoch);
        if (i != 2) CHECK(WfLifeRevokeChannel(l, epoch));
    }
    CHECK(WfWorkRun(&work, l) && !testStream.visible && work.queued == l->epoch);
    CHECK(!WfWorkRun(&work, l) && testStream.visible == 4);
    CHECK(WorkCapture(l, 2));
    CHECK(WfWorkSignal(&work, l, WfCaptureHead(l->epoch, 6), 0) == WfNoticeSchedule);
    CHECK(WfWorkSignal(&work, l, WfCaptureHead(l->epoch, 6), 1) == WfNoticeClosed);
    CHECK(!WfWorkRun(&work, l) && !testStream.visible && !l->queue.phase);
    CHECK(WorkPoolTests(l));
    WF_PACKET_ID epoch = TestOpen(l, lifeSender);
    CHECK(epoch && WorkCapture(l, 1));
    CHECK(WfWorkSignal(&work, l, WfCaptureHead(epoch, 1), 0) == WfNoticeSchedule);
    owner.lost = 1;
    CHECK(!WfWorkRun(&work, l) && !l->queue.phase && !testStream.visible);
    puts("PASS: deferred publication, restart, fatal loss and 256 Windows thread pool cycles.");
    return 0;
}
