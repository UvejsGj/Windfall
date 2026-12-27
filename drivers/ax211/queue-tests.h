// Host-only negative tests. All records and addresses are synthetic.
#pragma once
#include "packet-life.h"

static int QueueTests(void)
{
    unsigned char versions[24] = {8,1,4,0, 23,5,3,2, 28,1,10,7, 193,0,99,5, 30,1,2,1};
    CHECK(WfPacketVersions(versions, sizeof(versions)));
    for (size_t i = 0; i < 20; ++i) {
        CHECK(!WfPacketVersions(versions, i));
        versions[i] ^= 1;
        CHECK(!WfPacketVersions(versions, sizeof(versions)));
        versions[i] ^= 1;
        memcpy(versions + 20, versions + (i & ~3u), 4);
        CHECK(!WfPacketVersions(versions, sizeof(versions)));
        memset(versions + 20, 0, 4);
    }

    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    LIFE_TEST s = {0};
    WF_LIFE *l = &s.life;
    l->ops = &ops;
    l->owner = &s;
    l->binding = l->session = 1;
    l->phase = WfLifeReady;
    WF_QUEUE_PLAN plan;
    CHECK(!TestOpen(l, lifeSender));
    l->tx = &testTx;
    CHECK(!TestOpen(l, lifeSender));
    l->rx = &testRx;
    unsigned char reply[8] = {9,0,0,0,0xff,0xff};
    for (unsigned ch = 0; ch < 256; ++ch) {
        CHECK(!TestBeginPackets(l, lifeSender, ch, 40, &plan));
        if (ch != 6) CHECK(!TestBeginPackets(l, lifeSender, ch, 20, &plan));
        CHECK(!l->epoch && !l->queue.phase);
    }
    for (unsigned i = 0; i < 18; ++i) {
        WF_PACKET_ID id = TestBeginPackets(l, lifeSender, 6, 20, &plan);
        CHECK(id && !WfLifeCurrent(l, id));
        CHECK(!TestConfigure(l, id - 1, 1, reply, 8));
        CHECK(l->queue.phase == WfQueueOpening);
        unsigned char bad[8];
        memcpy(bad, reply, sizeof(bad));
        if (i < 8) bad[i] = i ? 1 : 0;
        if (i == 4) bad[0] = 32;
        if (i == 5) bad[0] = 255;
        CHECK(!TestConfigure(l, id, i != 17, bad, i < 8 || i == 17 ? 8 : i == 16 ? 9 : i - 8));
        if (i >= 8 && i <= 16) {
            CHECK(l->queue.phase == WfQueueOpening);
            CHECK(!TestConfigure(l, id, 0, reply, 8));
        }
        CHECK(!l->queue.phase && !TestConfigure(l, id, 1, reply, 8));
    }
    WF_PACKET_ID id = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    const WF_QUEUE_PLAN expected = {{0,0,0,0,1,0,0,0,6,0,0,0,1},
                                    {0x17,5,(unsigned char)id,0,36,0,0,3},
                                    {0,0,0,0,8,0,0,0,0,0,0,0,0,0,0,0,4}};
    CHECK(!memcmp(&plan, &expected, sizeof(plan)));
    CHECK(TestConfigure(l, id, 1, reply, 8) && WfLifeCurrent(l, id));
    CHECK(!TestConfigure(l, id, 1, reply, 8));
    unsigned char status[48] = {1};
    status[36] = status[43] = 9;
    status[40] = 1;
    status[42] = 255;
    unsigned char wire[4096];
    size_t bytes = PacketFixture(wire, 136, 0, 0);
    wire[76] = 2;
    memcpy(wire + 82, lifeSender, 6);
    WF_TX_PLAN tx;
    WF_PACKET_ID ticket;
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &ticket, &tx) == WfPacketData && !ticket);
    WF_TX_RECORD record;
    WF_TX_PLAN copy;
    CHECK(WfTxInspect(l->tx, &l->queue, ticket, &record, &copy));
    CHECK(!memcmp(&copy, &tx, sizeof(tx)));
    CHECK(record.slot[0] == 127 && !record.slot[1] && WfTxGet16(record.count) == bytes - 72);
    CHECK(WfDword(record.descriptor + 4) == 127 * 4096 + 64);
    CHECK(WfDword(record.descriptor + 14) == 127 * 4096 + 84);
    CHECK(WfDword(record.descriptor + 24) == 127 * 4096 + 124);
    CHECK(!WfTxStage(l->tx, &l->queue, ticket, &tx));
    CHECK(!WfTxStage(l->tx, &l->queue, ticket + 128, &tx));
    CHECK(!WfTxInspect(l->tx, &l->queue, ticket + 65536, &record, &copy));
    CHECK(!record.descriptor[0] && !copy.span[0]);
    for (unsigned i = 0; i < WF_TFH_BYTES; ++i) {
        l->tx->descriptors[127][i] ^= 1;
        CHECK(!WfTxInspect(l->tx, &l->queue, ticket, NULL, NULL));
        l->tx->descriptors[127][i] ^= 1;
    }
    for (size_t n = 0; n <= 49; ++n) {
        if (n != 48) CHECK(TestComplete(l, id, 0, status, n) == WfTxRejected);
    }
    const unsigned offsets[] = {0,36,37,38,39,42,43,44,45,46,47};
    for (size_t i = 0; i < sizeof(offsets)/sizeof(offsets[0]); ++i) {
        status[offsets[i]] ^= 1;
        CHECK(TestComplete(l, id, 0, status, 48) == WfTxRejected);
        status[offsets[i]] ^= 1;
    }
    for (unsigned i = 0; i < 256; ++i) {
        status[40] = (unsigned char)i;
        WF_TX_RESULT expectedStatus = i == 1 || i == 2 ? WfTxSent :
                                      i >= 0x81 && i <= 0x92 ? WfTxDropped : WfTxRejected;
        CHECK(WfQueueResult(&l->queue, 0, status, 48) == expectedStatus);
    }
    status[40] = 0x40;
    CHECK(TestComplete(l, id, 0, status, 48) == WfTxRejected && l->pending == 1);
    status[40] = 0x82;
    CHECK(TestComplete(l, id, 0, status, 48) == WfTxDropped && !l->pending);
    static const WF_TX_RING empty = {0};
    CHECK(!memcmp(l->tx, &empty, sizeof(empty)));
    CHECK(TestComplete(l, id, 0, status, 48) == WfTxRejected);
    // Replay the identical on-wire bytes a full 16-bit cycle later.
    l->nextTx = 65536;
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &ticket, &tx) == WfPacketData && ticket == 65536);
    CHECK(TestComplete(l, id, 0, status, 48) == WfTxRejected && l->pending);
    s.loseAfter = 2;
    CHECK(TestComplete(l, id, 65536, status, 48) == WfTxRejected && !l->queue.phase);
    CHECK(!memcmp(l->tx, &empty, sizeof(empty)));
    s.lost = 0;
    id = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    CHECK(TestConfigure(l, id, 1, reply, 8));
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &ticket, &tx) == WfPacketData);
    l->tx->counts[127][1] ^= 1;
    CHECK(TestComplete(l, id, ticket, status, 48) == WfTxRejected);
    CHECK(!WfLifeCurrent(l, id) && !l->pending && !memcmp(l->tx, &empty, sizeof(empty)));

    static const WF_RX_RING emptyRx = {0};
    _Static_assert(sizeof(WF_RX_POST) == sizeof(WF_RX_TD) && WF_RX_COPY_BYTES == WF_RX_PAGE &&
                   WF_PACKET_WINDOW == WF_RX_SEED, "Match queue-zero descriptors and seed");
    id = TestOpen(l, lifeSender);
    WF_RX_POST post;
    WF_PACKET packet;
    unsigned char cd[32] = {0};
    TestDirection(wire, 1);
    for (unsigned round = 0; round < 33; ++round) {
        unsigned base = round * WF_PACKET_WINDOW;
        for (unsigned slot = 0; slot < WF_PACKET_WINDOW; ++slot) {
            CHECK(WfLifePostRx(l, id, &ticket, &post) == WfPacketPosted && ticket == base + slot);
            CHECK(WfDword(post.bytes) == slot + 1 && WfDword(post.bytes + 8) == slot * 4096);
        }
        CHECK(WfLifePostRx(l, id, &ticket, &post) == WfPacketFull && ticket == ~0ULL);
        CHECK(WfLifeRx(l, id, base + 1, cd, 32, wire, bytes, &packet) == WfPacketStale);
        CHECK(!packet.length && l->rx->pending == WF_PACKET_WINDOW);
        for (unsigned slot = 0; slot < WF_PACKET_WINDOW; ++slot) {
            cd[4] = (unsigned char)(slot + 1);
            if (round) {
                CHECK(WfLifeRx(l, id, base + slot - WF_PACKET_WINDOW, cd, 32, wire, bytes,
                               &packet) == WfPacketStale && !packet.length);
            }
            CHECK(WfLifeRx(l, id, base + slot, cd, 32, wire, bytes, &packet) == WfPacketData);
            CHECK(packet.length == bytes - 72 && !memcmp(packet.payload, wire + 72, packet.length));
            CHECK(!memcmp(l->rx->page[slot], emptyRx.page[slot], WF_RX_COPY_BYTES));
        }
    }
    // Rejected payloads release exactly one page. A bad completion, ownership
    // mismatch or unexpected firmware restart closes the whole session.
    TestDirection(wire, 0);
    CHECK(WfLifePostRx(l, id, &ticket, &post) == WfPacketPosted);
    cd[4] = 1;
    CHECK(WfLifeRx(l, id, ticket, cd, 32, wire, 4097, &packet) == WfPacketInvalid);
    CHECK(!l->rx->pending && !packet.length && WfLifeCurrent(l, id));
    WfLifeDrain(l);
    for (unsigned fault = 0; fault < 9; ++fault) {
        id = TestOpen(l, lifeSender);
        CHECK(WfLifePostRx(l, id, &ticket, &post) == WfPacketPosted && !ticket);
        memset(cd, 0, sizeof(cd));
        cd[4] = 1;
        if (fault == 0) cd[4] = 0;
        if (fault == 1) cd[4] = 2;
        if (fault == 2) cd[5] = 1;
        if (fault == 3) cd[6] = 1;
        if (fault == 4) l->rx->posted[0].bytes[15] ^= 1;
        if (fault == 5) wire[4] = 1;
        CHECK(WfLifeRx(l, id, ticket, fault == 6 ? NULL : cd, fault == 7 ? 31 : fault == 8 ? 33 : 32,
                       wire, bytes, &packet) == WfPacketClosed);
        wire[4] = 193;
        CHECK(!packet.length && !WfLifeCurrent(l, id) && !memcmp(l->rx, &emptyRx, sizeof(emptyRx)));
    }
    id = TestOpen(l, lifeSender);
    l->rx->next = ~0ULL;
    CHECK(WfLifePostRx(l, id, &ticket, &post) == WfPacketClosed && !l->queue.phase);
    // No configuration reply. A late response cannot open a replacement.
    id = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    CHECK(WfLifePoll(l, id, 12) && WfLifePoll(l, id, 5011));
    CHECK(!WfLifePoll(l, id, 5012) && !l->queue.phase);
    CHECK(!TestConfigure(l, id, 1, reply, 8));
    id = TestOpen(l, lifeSender);
    CHECK(!WfLifePoll(l, id - 1, ~0ULL));
    CHECK(WfLifePoll(l, id, 0) && WfLifePoll(l, id, 100000));
    CHECK(WfLifePostRx(l, id, &ticket, &post) == WfPacketPosted);
    CHECK(WfLifePoll(l, id, 200000)); // idle posted receive is healthy
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &ticket, &tx) == WfPacketData);
    CHECK(WfLifePoll(l, id, 200001));
    WF_PACKET_ID second;
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &second, &tx) == WfPacketData);
    CHECK(!TestRetire(l, id, second));
    CHECK(WfLifePoll(l, id, 205000));
    CHECK(!WfLifePoll(l, id, 205001) && !TestRetire(l, id, ticket));
    CHECK(!memcmp(l->tx, &empty, sizeof(empty)) && !memcmp(l->rx, &emptyRx, sizeof(emptyRx)));
    id = TestOpen(l, lifeSender);
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &ticket, &tx) == WfPacketData);
    CHECK(WfLifeTx(l, id, wire + 72, bytes - 72, 6, &second, &tx) == WfPacketData);
    CHECK(WfLifePoll(l, id, 1) && WfLifePoll(l, id, 5000));
    CHECK(TestRetire(l, id, ticket));
    CHECK(WfLifePoll(l, id, 5001) && WfLifePoll(l, id, 10000));
    CHECK(TestRetire(l, id, second) && WfLifePoll(l, id, ~0ULL));
    CHECK(!WfLifePoll(l, id, 0) && !l->queue.phase);
    CHECK(!s.error);
    puts("PASS: timeout, late acknowledgement, restart and clock rollback.");
    puts("PASS: private TX and RX windows, 4224 receive pages and ownership faults.");
    puts("PASS: software PHY, scheduler, command versions and single-frame TX responses.");
    return 0;
}
