// Packed CPU snapshots, passive wakeups and resumable dispatch.
#pragma once
#include "service.h"

static int ServiceTests(void)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    static WF_DELIVERY events[WF_SERVICE_BUDGET];
    static WF_STREAM snapshot;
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
    WF_STREAM_CONTEXT origins[WF_PAGE_RECORDS] = {0};
    unsigned char page[WF_RX_COPY_BYTES] = {0};
    const unsigned char unknown[8] = {4,0,0,0,0x45,0,0,0x80};
    const unsigned char restart[8] = {4,0,0,0,1,0,0,0x80};
    WF_STREAM_WAKE wake, next, duplicate;
    unsigned n;
    CHECK(WfLifeWake(l, epoch, &wake) == WfServiceIdle && !wake.epoch);
    CHECK(WfLifeService(l, wake, events, 1, &n, &next) == WfServiceInvalid && !n);
    for (unsigned i = 0; i < WF_PAGE_RECORDS; ++i) {
        origins[i].epoch = epoch;
        origins[i].generation = origins[i].rxTicket = ~0ULL;
        memcpy(page + i * WF_STREAM_ALIGN, unknown, 8);
    }
    // 63 short records and one exact final 64-byte record.
    page[4032] = 60;
    page[8] = 0xba;
    CHECK(WfLifeSubmitPage(l, origins, 0, page, 4096) == WfStreamInvalid);
    CHECK(WfLifeSubmitPage(l, origins, 65, page, 4096) == WfStreamInvalid);
    CHECK(WfLifeSubmitPage(l, origins, 64, page, 4097) == WfStreamInvalid);
    for (unsigned i = 0; i < 4096; ++i)
        CHECK(WfLifeSubmitPage(l, origins, 64, page, i) == WfStreamInvalid);
    for (unsigned i = 0; i < 64; ++i) {
        origins[i].reserved = 1;
        CHECK(WfLifeSubmitPage(l, origins, 64, page, 4096) == WfStreamInvalid);
        origins[i].reserved = 0;
        origins[i].epoch++;
        CHECK(WfLifeSubmitPage(l, origins, 64, page, 4096) ==
              (i ? WfStreamInvalid : WfStreamClosed));
        origins[i].epoch--;
        page[i * 64 + 1] ^= 0x40;
        CHECK(WfLifeSubmitPage(l, origins, 64, page, 4096) == WfStreamInvalid);
        page[i * 64 + 1] ^= 0x40;
    }
    CHECK(!memcmp(l->stream, &snapshot, sizeof(snapshot)));
    CHECK(WfLifeSubmitPage(l, origins, 64, page, 4096) == WfStreamQueued);
    CHECK(!testStream.wire[0][8] && testStream.pages == 1);
    CHECK(WfLifeWake(l, epoch, &wake) == WfServiceMore && !wake.cursor);
    CHECK(WfLifeSubmitPage(l, origins, 64, page, 4096) == WfStreamQueued);
    CHECK(WfLifeWake(l, epoch, &duplicate) == WfServiceMore && duplicate.cursor == wake.cursor);
    snapshot = testStream;
    CHECK(WfLifeSubmitPage(l, origins, 2, page, 72) == WfStreamFull);
    CHECK(WfLifeService(l, wake, events, 0, &n, &next) == WfServiceInvalid && !n);
    CHECK(WfLifeService(l, wake, events, 17, &n, &next) == WfServiceInvalid && !n);
    CHECK(!memcmp(l->stream, &snapshot, sizeof(snapshot)));
    CHECK(WfLifeService(l, wake, events, 2, &n, &next) == WfServiceMore && n == 2);
    CHECK(WfLifeService(l, duplicate, events, 1, &n, &wake) == WfServiceStale && !n);
    CHECK(wake.cursor == 2 && testStream.pages == 2 && testStream.count == 126);
    CHECK(WfLifeSubmitPage(l, origins, 2, page, 72) == WfStreamQueued);
    CHECK(testStream.head == 2 && testStream.pages == 3 && testStream.items[0].offset == 64);
    for (unsigned i = 2; i < 130; ++i) {
        CHECK(WfLifeService(l, wake, events, 1, &n, &next) ==
              (i == 129 ? WfServiceIdle : WfServiceMore));
        CHECK(n == 1 && events[0].kind == WfStreamIgnored);
        CHECK(testStream.pages == (i < 63 ? 3u : i < 127 ? 2u : i < 129 ? 1u : 0u));
        wake = next;
    }
    CHECK(!wake.epoch && RxZero((const unsigned char *)testStream.wire, sizeof(testStream.wire)));

    // One mixed page wraps both rings repeatedly. Pausing after RX must
    // preserve the following TX reply even when the producer reuses its input.
    unsigned char wire[4096];
    unsigned bytes = (unsigned)PacketFixture(wire, 8, 0, 0);
    wire[76] = 2;
    memcpy(wire + 82, lifeSender, 6);
    unsigned end = WfStreamAlign(bytes);
    WF_TX_PLAN command;
    WF_RX_POST post;
    for (unsigned i = 0; i < 400; ++i) {
        WF_PACKET_ID tx;
        CHECK(WfLifeTx(l, epoch, wire + 72, bytes - 72, 6, &tx, &command) == WfPacketData);
        CHECK(WfLifePostRx(l, epoch, &origins[0].rxTicket, &post) == WfPacketPosted);
        origins[0].cd[4] = post.bytes[0];
        origins[1].generation = tx >> 16;
        unsigned pos = WfQueuePosition(&l->queue, tx);
        unsigned char done[56] = {52,0,0,0,0x1c,0,0,7,1};
        done[44] = done[51] = 7;
        done[48] = 1;
        done[6] = done[50] = (unsigned char)pos;
        done[52] = (unsigned char)(pos + 1);
        done[53] = (unsigned char)((pos + 1) >> 8);
        memcpy(page, wire, bytes);
        TestDirection(page, 1);
        memcpy(page + end, done, 56);
        CHECK(WfLifeSubmitPage(l, origins, 2, page, end + 56) == WfStreamQueued);
        memset(page, 0, sizeof(page));
        CHECK(WfLifeWake(l, epoch, &wake) == WfServiceMore);
        CHECK(WfLifeService(l, wake, events, 1, &n, &next) == WfServiceMore && n == 1);
        CHECK(events[0].kind == WfStreamData && events[0].resolved == i && l->pending == 1);
        CHECK(WfLifeService(l, next, events, 16, &n, &wake) == WfServiceIdle && n == 1);
        CHECK(events[0].kind == WfStreamSent && events[0].resolved == tx && !l->pending);
    }

    // Closing inside a budget scrubs already decoded results and all suffixes.
    memcpy(page, unknown, 8);
    memcpy(page + 64, restart, 8);
    memcpy(page + 128, unknown, 8);
    CHECK(WfLifeSubmitPage(l, origins, 3, page, 136) == WfStreamQueued);
    CHECK(WfLifeWake(l, epoch, &wake) == WfServiceMore);
    CHECK(WfLifeService(l, wake, events, 16, &n, &next) == WfServiceClosed && !n && !next.epoch);
    CHECK(RxZero((const unsigned char *)events, sizeof(events)));
    CHECK(RxZero((const unsigned char *)l->stream, sizeof(*l->stream)));
    origins[0].epoch = TestOpen(l, lifeSender);
    CHECK(WfLifeEnqueue(l, origins, unknown, 8) == WfStreamQueued);
    CHECK(WfLifeService(l, wake, events, 1, &n, &next) == WfServiceClosed && !n);
    CHECK(testStream.count == 1);
    CHECK(WfLifeWake(l, origins[0].epoch, &wake) == WfServiceMore);
    owner.loseAfter = 4;
    CHECK(WfLifeService(l, wake, events, 1, &n, &next) == WfServiceClosed && !n && owner.lost);
    CHECK(RxZero((const unsigned char *)l->stream, sizeof(*l->stream)));
    puts("PASS: atomic packed pages, split budgets, stale wakes, wrap, restart and loss.");
    return 0;
}
