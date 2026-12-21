// Receive buffer groups are atomic. A legitimate near-full ring returns
// a short prefix. Corruption or loss returns no descriptors at all.
#pragma once
#include "stream.h"

static int RefillTests(void)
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
    WF_RX_POST posts[WF_REFILL_LIMIT];
    unsigned written;
    unsigned char wire[4096], cd[32] = {0};
    size_t bytes = PacketFixture(wire, 8, 0, 0);
    TestDirection(wire, 1);
    WF_PACKET packet;
    WF_PACKET_ID epoch = TestOpen(l, lifeSender);
    CHECK(WfLifeRefill(l, epoch, 0, posts, 0, &written) == WfPacketInvalid && !written);
    CHECK(WfLifeRefill(l, epoch, 0, posts, 17, &written) == WfPacketInvalid);
    CHECK(WfLifeRefill(l, epoch, 0, NULL, 1, &written) == WfPacketInvalid);
    CHECK(WfLifeRefill(l, epoch, 0, posts, 1, NULL) == WfPacketInvalid);
    CHECK(WfLifeRefill(l, epoch + 1, 0, posts, 16, &written) == WfPacketClosed);
    CHECK(WfLifeRefill(l, epoch, 1, posts, 16, &written) == WfPacketStale);
    for (unsigned i = 0; i < WF_PACKET_WINDOW; i += 16) {
        CHECK(WfLifeRefill(l, epoch, i, posts, 16, &written) == WfPacketPosted && written == 16);
        CHECK(WfLifeRefill(l, epoch, i, posts, 16, &written) == WfPacketStale && !written);
        CHECK(RxZero((const unsigned char *)posts, sizeof(posts)));
    }
    CHECK(WfLifeRefill(l, epoch, 128, posts, 16, &written) == WfPacketFull && !written);
    // Return between one and sixteen credits in FIFO order. Cross the
    // 128-slot boundary on partial batches as well as complete ones.
    WF_PACKET_ID first = 0;
    for (unsigned pass = 0; pass < 256; ++pass) {
        unsigned count = pass % WF_REFILL_LIMIT + 1;
        for (unsigned i = 0; i < count; ++i) {
            cd[4] = (unsigned char)((first + i) % WF_PACKET_WINDOW + 1);
            CHECK(WfLifeRx(l, epoch, first + i, cd, sizeof(cd), wire, bytes, &packet) == WfPacketData);
        }
        memset(posts, 0x77, sizeof(posts));
        CHECK(WfLifeRefill(l, epoch, first + WF_PACKET_WINDOW, posts, 16, &written) == WfPacketPosted);
        CHECK(written == count && l->rx->pending == WF_PACKET_WINDOW);
        for (unsigned i = 0; i < WF_REFILL_LIMIT; ++i) {
            unsigned slot = (unsigned)((first + i) % WF_PACKET_WINDOW);
            if (i < count) {
                CHECK(WfDword(posts[i].bytes) == slot + 1 && WfDword(posts[i].bytes + 8) == slot * 4096);
            } else CHECK(RxZero(posts[i].bytes, sizeof(posts[i].bytes)));
        }
        CHECK(WfLifeRx(l, epoch, first, cd, sizeof(cd), wire, bytes, &packet) == WfPacketStale);
        first += count;
    }
    CHECK(WfLifeRevokeChannel(l, epoch));
    for (unsigned fault = 0; fault < 18; ++fault) {
        epoch = TestOpen(l, lifeSender);
        if (fault < 16) l->rx->posted[15].bytes[fault] = 1;
        if (fault == 16) l->rx->next = ~0ULL - 15;
        if (fault == 17) owner.loseAfter = 2;
        CHECK(WfLifeRefill(l, epoch, l->rx->next, posts, 16, &written) == WfPacketClosed);
        CHECK(!written && !l->queue.phase && RxZero((const unsigned char *)posts, sizeof(posts)));
        CHECK(RxZero((const unsigned char *)l->rx, sizeof(*l->rx)));
    }
    puts("PASS: receive refill, partial batches, stale tickets, damaged slots and shutdown.");
    return 0;
}
