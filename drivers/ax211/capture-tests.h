// Passive replay of producer, interrupt and worker interleavings.
#pragma once
#include "capture.h"

static int CaptureTests(void)
{
    _Static_assert(WF_CAPTURE_SLOTS == WF_RX_SLOTS && WF_CAPTURE_DEPTH <= WF_RX_SEED &&
                   sizeof(WF_RX_POST) == sizeof(WF_RX_TD) &&
                   sizeof(((WF_CAPTURE_OWNER *)0)->cd) == sizeof(WF_RX_CD), "capture geometry");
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
    WF_PACKET_ID epoch = TestOpen(l, lifeSender);
    CHECK(epoch);
    WF_CAPTURE_RING *ring = &testStream.capture;
    unsigned char page[72] = {4,0,0,0,0x45,0,0,0x80};
    memcpy(page + 64, page, 8);
    WF_STREAM_CONTEXT origins[2] = {{epoch, ~0ULL, ~0ULL, {0}, 0, 0}};
    origins[1] = origins[0];
    WF_STREAM_WAKE wake, next;
    unsigned n, more;
    static WF_DELIVERY events[16];
    WF_CAPTURE_OWNER first = WfCaptureOwner(epoch, 0);
    CHECK(WfLifeSignal(l, WfCaptureHead(epoch, 0), 0) == WfNoticeIdle);
    CHECK(WfLifeCapture(l, &first, origins, 2, page, 71) == WfStreamInvalid);
    CHECK(!ring->submitted && !testStream.count);
    // Exercise all 4096 heads twice, with the same 16 tags reused.
    for (unsigned round = 0; round < 513; ++round) {
        WF_PACKET_ID start = (WF_PACKET_ID)round * WF_CAPTURE_DEPTH;
        CHECK(ring->submitted == start);
        for (unsigned i = 0; i < WF_CAPTURE_DEPTH; ++i) {
            WF_CAPTURE_OWNER c = WfCaptureOwner(epoch, start + i);
            CHECK(c.serial == ring->submitted && c.td.bytes[0] == i + 1 && c.cd[4] == i + 1);
            CHECK(WfLifeCapture(l, &c, origins, 2, page, 72) == WfStreamQueued);
            CHECK(WfLifeCapture(l, &c, origins, 2, page, 72) == WfStreamIgnored);
        }
        WF_CAPTURE_OWNER full = WfCaptureOwner(epoch, ring->submitted);
        CHECK(WfLifeCapture(l, &full, origins, 1, page, 8) == WfStreamFull);
        CHECK(WfLifeEnqueue(l, origins, page, 8) == WfStreamFull);
        CHECK(WfLifePublish(l, epoch, 16, &more, &wake) == WfServiceIdle && !more);
        CHECK(testStream.count == 32 && !testStream.visible && !wake.epoch);
        CHECK(WfLifeSignal(l, WfCaptureHead(epoch, start + 1), 0) == WfNoticeSchedule);
        CHECK(WfLifeSignal(l, WfCaptureHead(epoch, start + 1), 0) == WfNoticeCoalesced);
        CHECK(WfLifePublish(l, epoch, 0, &more, &wake) == WfServiceInvalid && !more);
        CHECK(WfLifePublish(l, epoch, 16, &more, &wake) == WfServiceMore && !more);
        CHECK(WfLifeService(l, wake, events, 16, &n, &next) == WfServiceIdle && n == 2);
        CHECK(testStream.count == 30 && !testStream.visible);
        for (unsigned i = 2; i <= 16; ++i) {
            WF_CAPTURE_HEAD head = WfCaptureHead(epoch, start + i);
            CHECK(WfLifeSignal(l, head, 0) == (i == 2 ? WfNoticeSchedule : WfNoticeCoalesced));
        }
        CHECK(WfLifeSignal(l, WfCaptureHead(epoch, start), 0) == WfNoticeStale);
        if (start >= 4096)
            CHECK(WfLifeSignal(l, WfCaptureHead(epoch, start + 16 - 4096), 0) == WfNoticeStale);
        CHECK(WfLifePublish(l, epoch, 7, &more, &wake) == WfServiceMore && more);
        CHECK(testStream.visible == 14 && testStream.count == 30);
        CHECK(WfLifePublish(l, epoch, 8, &more, &wake) == WfServiceMore && !more);
        CHECK(WfLifeService(l, wake, events, 16, &n, &next) == WfServiceMore && n == 16);
        CHECK(WfLifeService(l, next, events, 16, &n, &wake) == WfServiceIdle && n == 14);
        CHECK(!testStream.count && !testStream.pages && ring->submitted == ring->taken);
        CHECK(RxZero((const unsigned char *)ring->entries, sizeof(ring->entries)));
    }
    // A completion captured before a request cannot become valid merely
    // because an interrupt or worker runs after that request.
    unsigned char wire[4096];
    size_t bytes = PacketFixture(wire, 8, 0, 0);
    WF_CAPTURE_OWNER c = WfCaptureOwner(epoch, ring->submitted);
    origins[0].rxTicket = 0;
    origins[0].cd[4] = 1;
    CHECK(WfLifeCapture(l, &c, origins, 1, wire, bytes) == WfStreamQueued);
    WF_RX_POST post;
    WF_PACKET_ID ticket;
    CHECK(WfLifePostRx(l, epoch, &ticket, &post) == WfPacketPosted && !ticket);
    CHECK(WfLifeSignal(l, WfCaptureHead(epoch, ring->submitted), 0) == WfNoticeSchedule);
    CHECK(WfLifePublish(l, epoch, 1, &more, &wake) == WfServiceMore && !more);
    CHECK(WfLifeService(l, wake, events, 1, &n, &next) == WfServiceIdle && n == 1);
    CHECK(events[0].kind == WfStreamIgnored && l->rx->pending == 1);
    // Withdraw while TX, RX, unread records and an unpublished completion
    // are all outstanding. Even the reserved control slot is occupied.
    WF_TX_PLAN command;
    wire[76] = 2;
    memcpy(wire + 82, lifeSender, 6);
    CHECK(WfLifeTx(l, epoch, wire + 72, bytes - 72, 6, &ticket, &command) == WfPacketData);
    for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i)
        CHECK(WfLifeEnqueue(l, origins, page, 8) == WfStreamQueued);
    unsigned char reply[8] = {4,0,0,0,0x1c,0,0,7};
    c = WfCaptureOwner(epoch, ring->submitted);
    CHECK(WfLifeCapture(l, &c, origins, 1, reply, 8) == WfStreamQueued);
    CHECK(WfLifeSignal(l, WfCaptureHead(epoch, ring->submitted), 0) == WfNoticeSchedule);
    CHECK(WfLifeWake(l, epoch, &wake) == WfServiceMore);
    CHECK(!WfLifeRevokeChannel(l, epoch + 1) && testStream.count == WF_STREAM_DEPTH);
    CHECK(WfLifeRevokeChannel(l, epoch) && !WfLifeRevokeChannel(l, epoch));
    CHECK(!l->pending && !l->rx->pending && !l->queue.phase);
    CHECK(RxZero((const unsigned char *)l->stream, sizeof(*l->stream)));
    CHECK(WfLifeService(l, wake, events, 16, &n, &next) == WfServiceClosed && !n);
    CHECK(WfLifeTx(l, epoch, wire + 72, bytes - 72, 6, &ticket, &command) == WfPacketClosed);
    CHECK(WfLifePostRx(l, epoch, &ticket, &post) == WfPacketClosed);
    WF_PACKET_ID fresh = TestOpen(l, lifeSender);
    CHECK(fresh && fresh != epoch && !WfLifeRevokeChannel(l, epoch));
    CHECK(WfLifeRevokeChannel(l, fresh));
    // A delayed update from a prior session cannot revoke a fresh one.
    // A current one must stop even when every regular FIFO slot is full.
    fresh = TestOpen(l, lifeSender);
    CHECK(fresh && fresh != epoch);
    unsigned char change[12] = {8,0,0,0,0xc9,0,0,128};
    CHECK(WfLifeEnqueue(l, origins, change, sizeof(change)) == WfStreamClosed);
    CHECK(WfStreamCurrent(l, fresh));
    origins[0].epoch = fresh;
    for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i)
        CHECK(WfLifeEnqueue(l, origins, page, 8) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, origins, change, sizeof(change)) == WfStreamClosed);
    CHECK(!WfStreamCurrent(l, fresh) && !testStream.count && !l->expiredTxEpoch);
    for (unsigned fault = 0; fault < 10; ++fault) {
        epoch = TestOpen(l, lifeSender);
        origins[0].epoch = epoch;
        c = WfCaptureOwner(epoch, 0);
        CHECK(WfLifeSignal(l, WfCaptureHead(first.epoch, 1), 1) == WfNoticeClosed);
        CHECK(WfLifeCapture(l, &first, origins, 1, page, 8) == WfStreamIgnored);
        CHECK(WfLifeCapture(l, &c, origins, 1, page, 8) == WfStreamQueued);
        WF_CAPTURE_HEAD head = WfCaptureHead(epoch, 1);
        if (fault < 3) {
            if (fault == 0) head.head = WF_CAPTURE_SLOTS;
            if (fault == 1) head = WfCaptureHead(epoch, 2);
            CHECK(WfLifeSignal(l, head, fault == 2) == WfNoticeClosed);
        } else {
            CHECK(WfLifeSignal(l, head, 0) == WfNoticeSchedule);
            WF_CAPTURE_ENTRY *entry = &ring->entries[0];
            if (fault == 3) entry->owner.cd[4]++;
            if (fault == 4) entry->owner.cd[6]++;
            if (fault == 5) entry->owner.td.bytes[9]++;
            if (fault == 6) entry->owner.serial += 4096;
            if (fault == 7) entry->end++;
            if (fault == 8) entry->records++;
            if (fault == 9) owner.loseAfter = 2;
            CHECK(WfLifePublish(l, epoch, 16, &more, &wake) == WfServiceClosed && !more && !wake.epoch);
        }
        CHECK(!l->queue.phase && RxZero((const unsigned char *)l->stream, sizeof(*l->stream)));
    }
    puts("PASS: simulated completion interrupts, masked suffixes, stale heads and descriptor reuse.");
    return 0;
}
