// Host-only. Use the same passive work and service paths as the static
// library, with a caller-controlled monotonic clock and no real radio.
#pragma once
#include "packet-work-tests.h"

static int DeadlineSend(WF_LIFE *l, WF_PACKET_ID *ticket)
{
    unsigned char wire[4096];
    size_t bytes = PacketFixture(wire, 8, 0, 0);
    TestDirection(wire, 0);
    WF_TX_PLAN plan;
    return WfLifeTx(l, l->epoch, wire + 72, bytes - 72, 6, ticket, &plan) == WfPacketData;
}

// TestOpen starts each session at position 0xfff0 on queue 7. Successive
// sessions therefore have identical short replies but different owners.
static int DeadlineReply(WF_LIFE *l, WF_PACKET_ID ticket, unsigned offset)
{
    WF_STREAM_CONTEXT tx = {l->epoch, ticket >> 16, ~0ULL, {0}, 0, 0};
    WF_CAPTURE_OWNER owner = WfCaptureOwner(l->epoch, l->stream->capture.submitted);
    unsigned char reply[56] = {52,0,0,0,0x1c,0,0,7,1};
    reply[6] = reply[50] = (unsigned char)(0xf0 + offset);
    reply[44] = reply[51] = 7;
    reply[48] = 1;
    reply[52] = (unsigned char)(0xf1 + offset);
    reply[53] = 0xff;
    return WfLifeCapture(l, &owner, &tx, 1, reply, sizeof(reply)) == WfStreamQueued;
}

static int DeadlineBoundary(WF_LIFE *l)
{
    WF_PACKET_WORK work = {0};
    WF_STREAM_WAKE wake, next;
    WF_DELIVERY out[2];
    unsigned n;
    for (unsigned setup = 0; setup <= 1; ++setup) {
        for (unsigned i = 0; i < 4; ++i) {
            WF_QUEUE_PLAN plan;
            WF_PACKET_ID epoch = setup ? TestBeginPackets(l, lifeSender, 6, 20, &plan)
                                       : TestOpen(l, lifeSender);
            WF_PACKET_ID ticket = ~0ULL;
            CHECK(epoch && (setup || DeadlineSend(l, &ticket)));
            CHECK(!l->expiredTxEpoch);
            CHECK(WfLifePoll(l, epoch, 20));
            if (setup) {
                WF_STREAM_CONTEXT origin = {epoch, ~0ULL, ~0ULL, {0}, 1, 0};
                WF_CAPTURE_OWNER owner = WfCaptureOwner(epoch, 0);
                unsigned char ack[16] = {12,0,0,0,0x17,5,0,0,7};
                ack[6] = (unsigned char)epoch;
                CHECK(WfLifeCapture(l, &owner, &origin, 1, ack, sizeof(ack)) == WfStreamQueued);
            } else CHECK(DeadlineReply(l, ticket, 0));
            CHECK(WfWorkSignal(&work, l, WfCaptureHead(epoch, 1), 0) == WfNoticeSchedule);
            CHECK(!WfWorkRun(&work, l) && l->queue.waiting);
            CHECK(WfLifeWake(l, epoch, &wake) == WfServiceMore);
            CHECK(WfLifeServiceAt(l, wake, ~0ULL, out, 0, &n, &next) == WfServiceInvalid);
            CHECK(l->queue.lastPoll == 20 && l->stream->visible == 1);
            memset(out, 0x7f, sizeof(out));
            WF_PACKET_ID now = i == 3 ? 19 : 20 + WF_PACKET_WAIT_MS - 1 + i;
            WF_SERVICE_RESULT result = WfLifeServiceAt(l, wake, now, out, 2, &n, &next);
            CHECK(l->expiredTxEpoch == (!setup && (i == 1 || i == 2) ? epoch : 0));
            CHECK(!next.epoch && !next.cursor);
            if (!i) {
                CHECK(result == WfServiceIdle && n == 1 && !l->queue.waiting);
                CHECK(out[0].kind == (setup ? WfStreamConfigured : WfStreamSent));
                CHECK(setup || out[0].resolved == ticket);
                CHECK(WfLifePoll(l, epoch, now + WF_PACKET_WAIT_MS));
                WfLifeDrain(l);
            } else {
                CHECK(result == WfServiceClosed && !n && !l->queue.phase && !l->pending);
                CHECK(RxZero((const unsigned char *)out, sizeof(out)));
                CHECK(!l->stream->visible && !l->stream->count && !l->stream->capture.submitted);
            }
        }
    }

    // The first completion buys the next send one budget. Neither a stale
    // cursor nor unrelated traffic can extend it or roll its clock back.
    WF_PACKET_ID epoch = TestOpen(l, lifeSender), first, second;
    CHECK(epoch && DeadlineSend(l, &first) && DeadlineSend(l, &second));
    CHECK(WfLifePoll(l, epoch, 0));
    CHECK(DeadlineReply(l, first, 0) && WorkCapture(l, 1) && DeadlineReply(l, second, 1));
    CHECK(WfWorkSignal(&work, l, WfCaptureHead(epoch, 3), 0) == WfNoticeSchedule);
    CHECK(!WfWorkRun(&work, l) && WfLifeWake(l, epoch, &wake) == WfServiceMore);
    WF_PACKET_ID start = WF_PACKET_WAIT_MS - 1;
    CHECK(WfLifeServiceAt(l, wake, start, out, 1, &n, &next) == WfServiceMore);
    CHECK(n == 1 && out[0].kind == WfStreamSent && out[0].resolved == first);
    CHECK(l->pending == 1 && l->queue.waiting && l->queue.waitingSince == start);
    CHECK(WfLifeServiceAt(l, wake, 0, out, 1, &n, &next) == WfServiceStale && !n);
    CHECK(next.cursor == 1 && l->queue.lastPoll == start);
    CHECK(WfLifeServiceAt(l, next, start + 1, out, 1, &n, &wake) == WfServiceMore);
    CHECK(n == 1 && out[0].kind == WfStreamIgnored && l->queue.waitingSince == start);
    CHECK(WfLifeServiceAt(l, wake, start + WF_PACKET_WAIT_MS, out, 1, &n, &next) == WfServiceClosed);
    CHECK(!n && !next.epoch && !l->pending && !TestRetire(l, epoch, second));
    return 0;
}

// Hold the packet lock while queuing the old worker to control which
// side of expiry it runs on. No sleeps or assumptions about CPU speed.
static int DeadlinePool(WF_LIFE *l)
{
    WF_POOL_FIXTURE f = {0};
    InitializeSRWLock(&f.lock);
    f.life = l;
    f.active = 1;
    PTP_WORK worker = CreateThreadpoolWork(WorkPoolCallback, &f, NULL);
    if (!worker) return 0;
    for (unsigned round = 0; round < 256 && !f.failed; ++round) {
        unsigned mode = round % 4;
        unsigned count = 1 + (round / 4) % WF_CAPTURE_DEPTH;
        unsigned oldCount = mode == 3 ? WF_CAPTURE_DEPTH : count;
        WF_PACKET_ID old = TestOpen(l, lifeSender), previous = 0, issued = 0;
        if (!old || !DeadlineSend(l, &previous) || !WfLifePoll(l, old, 0) ||
            !WorkCapture(l, oldCount - 1) || !DeadlineReply(l, previous, 0) ||
            WfWorkSignal(&f.pending, l, WfCaptureHead(old, oldCount), 0) != WfNoticeSchedule) {
            f.failed = 1;
            break;
        }
        WF_STREAM_WAKE delayed = {old, 0};
        if (mode == 0) {
            // Publish before expiry, but hold the consumer until restart.
            SubmitThreadpoolWork(worker);
            WaitForThreadpoolWorkCallbacks(worker, FALSE);
            if (WfLifeWake(l, old, &delayed) != WfServiceMore || f.last != oldCount)
                f.failed = 1;
        }
        AcquireSRWLockExclusive(&f.lock);
        // Leave the second publication pass queued across the timeout.
        if (mode == 3 && (!WfWorkRun(&f.pending, l) || l->stream->visible != WF_WORK_BUDGET))
            f.failed = 1;
        if (mode != 0) SubmitThreadpoolWork(worker);
        if (WfLifePoll(l, old, WF_PACKET_WAIT_MS) || l->stream->count || l->pending)
            f.failed = 1;
        f.last = 0;
        if (mode == 1) {
            // Let the old worker see a closed session before the next open.
            ReleaseSRWLockExclusive(&f.lock);
            WaitForThreadpoolWorkCallbacks(worker, FALSE);
            AcquireSRWLockExclusive(&f.lock);
            if (f.pending.queued || f.pending.successor || l->stream->visible) f.failed = 1;
        }
        WF_PACKET_ID epoch = TestOpen(l, lifeSender);
        if (!epoch || epoch == old || !DeadlineSend(l, &issued) || issued == previous ||
            !WfLifePoll(l, epoch, 1) || !WorkCapture(l, count - 1) || !DeadlineReply(l, issued, 0))
            f.failed = 1;
        WF_CAPTURE_NOTICE notice = WfWorkSignal(&f.pending, l, WfCaptureHead(epoch, count), 0);
        if (notice != (mode < 2 ? WfNoticeSchedule : WfNoticeCoalesced)) f.failed = 1;
        if (notice == WfNoticeSchedule) SubmitThreadpoolWork(worker);
        ReleaseSRWLockExclusive(&f.lock);
        WaitForThreadpoolWorkCallbacks(worker, FALSE);

        WF_STREAM_WAKE wake, next;
        static WF_DELIVERY out[WF_SERVICE_BUDGET];
        unsigned n;
        if (f.last != count || f.pending.queued || f.pending.successor ||
            WfLifeServiceAt(l, delayed, ~0ULL, out, count, &n, &next) != WfServiceClosed ||
            n || next.epoch || l->queue.lastPoll != 1 || l->stream->visible != count ||
            WfLifePoll(l, old, ~0ULL) || l->pending != 1 ||
            WfLifeWake(l, epoch, &wake) != WfServiceMore ||
            WfLifeServiceAt(l, wake, WF_PACKET_WAIT_MS, out, count, &n, &next) != WfServiceIdle ||
            n != count || out[count - 1].kind != WfStreamSent || out[count - 1].resolved != issued ||
            l->pending || l->stream->count) f.failed = 1;
        for (unsigned i = 0; i + 1 < count; ++i)
            if (out[i].kind != WfStreamIgnored) f.failed = 1;
        f.last = 0;
        WfLifeDrain(l);
    }
    WaitForThreadpoolWorkCallbacks(worker, FALSE);
    CloseThreadpoolWork(worker);
    return !f.failed && f.stale == 128;
}

static int DeadlineTests(void)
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
    CHECK(DeadlineBoundary(l) == 0);
    CHECK(DeadlinePool(l));
    puts("PASS: setup and TX deadlines, stale wakes and 256 Windows timeout/restart cycles.");
    return 0;
}
