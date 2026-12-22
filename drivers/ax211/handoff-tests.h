// TX publication happens after preparation. Exercise delayed delivery of a
// valid-looking reply that was captured before publication.
#pragma once
#include "stream.h"

static int HandoffTests(void)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    static WF_TX_RECORD records[WF_HANDOFF_LIMIT];
    static WF_TX_PLAN plans[WF_HANDOFF_LIMIT];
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
    unsigned char wire[4096];
    size_t length = PacketFixture(wire, 136, 0, 0) - 72;
    TestDirection(wire, 0);
    unsigned char *frame = wire + 72;
    unsigned written;
    WF_PACKET_ID ticket;
    CHECK(WfLifeHandoff(l, epoch, 0, records, plans, 0, &written) == WfHandoffInvalid && !written);
    CHECK(WfLifeHandoff(l, epoch, 0, records, plans, 9, &written) == WfHandoffInvalid);
    CHECK(WfLifeHandoff(l, epoch, 0, records, plans, 8, &written) == WfHandoffEmpty);
    CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData && !ticket);
    CHECK(WfLifeTx(l, epoch, frame, length, 6, &ticket, plans) == WfPacketFull && ticket == ~0ULL);
    CHECK(!TestRetire(l, epoch, 0) && l->pending == 1 && l->queue.staged == 1);
    WF_STREAM_CONTEXT tx = {epoch, 0, ~0ULL, {0}, 0, 0};
    unsigned char done[56] = {52,0,0,0,0x1c,0,0xf0,7,1};
    done[44] = done[51] = 7;
    done[48] = 1;
    done[50] = 0xf0;
    done[52] = 0xf1;
    done[53] = 0xff;
    CHECK(WfLifeEnqueue(l, &tx, done, sizeof(done)) == WfStreamQueued);
    CHECK(WfLifeHandoff(l, epoch + 1, 0, records, plans, 1, &written) == WfHandoffClosed);
    CHECK(WfLifeHandoff(l, epoch, 1, records, plans, 1, &written) == WfHandoffStale);
    CHECK(WfLifeHandoff(l, epoch, 0, records, plans, 8, &written) == WfHandoffReady);
    CHECK(written == 1 && plans[0].bytes[2] == 0xf0 && !l->queue.staged && l->pending == 1);
    CHECK(WfLifeHandoff(l, epoch, 0, records, plans, 8, &written) == WfHandoffStale && !written);
    CHECK(RxZero((const unsigned char *)plans, sizeof(plans)));
    WF_PACKET packet;
    CHECK(WfLifeNext(l, epoch, &ticket, &packet) == WfStreamIgnored && l->pending == 1);
    CHECK(WfLifeEnqueue(l, &tx, done, sizeof(done)) == WfStreamQueued);
    CHECK(WfLifeNext(l, epoch, &ticket, &packet) == WfStreamSent && !ticket && !l->pending);

    // Cross both 8-bit and 16-bit wrap with a full window and a mixture of
    // outstanding and staged commands. A freed prefix can be filled again.
    l->nextTx = 65530;
    WF_PACKET_ID first = l->nextTx;
    for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i) {
        frame[length - 1] = (unsigned char)i;
        CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData && ticket == first + i);
    }
    CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketFull);
    for (unsigned i = 0; i < 2 * WF_PACKET_WINDOW; i += 8) {
        CHECK(WfLifeHandoff(l, epoch, first + i, records, plans, 8, &written) == WfHandoffReady);
        CHECK(written == 8);
        for (unsigned j = 0; j < 8; ++j) {
            unsigned pos = WfQueuePosition(&l->queue, first + i + j);
            CHECK(WfTxGet16(records[j].slot) == pos % WF_PACKET_WINDOW);
            CHECK(plans[j].bytes[2] == (unsigned char)pos && plans[j].bytes[3] == 7);
            CHECK(plans[j].bytes[WF_TX_PREFIX + length + 1] == (unsigned char)(i + j));
            CHECK(TestRetire(l, epoch, first + i + j));
            if (i < WF_PACKET_WINDOW) {
                frame[length - 1] = (unsigned char)(i + j + WF_PACKET_WINDOW);
                CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData);
            }
        }
        if (l->pending) CHECK(!TestRetire(l, epoch, first + i + 8));
    }
    CHECK(!l->pending && !l->queue.staged && !owner.error);
    WfLifeDrain(l);
    // A bad final slot must erase earlier copies before returning.
    for (unsigned fault = 0; fault < 7; ++fault) {
        epoch = TestOpen(l, lifeSender);
        first = l->nextTx;
        for (unsigned i = 0; i < 8; ++i)
            CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData);
        unsigned last = WfTxSlot(WfQueuePosition(&l->queue, ticket));
        unsigned char *cmd = l->tx->page[last] + WF_TX_OFFSET;
        if (fault == 0) l->tx->descriptors[last][4] ^= 1;
        if (fault == 1) l->tx->owner[last] ^= 65536;
        if (fault == 2) cmd[WF_TX_PREFIX + 10] ^= 2;
        if (fault == 3) cmd[WF_TX_PREFIX + 4] ^= 4;
        if (fault == 4) cmd[WF_TX_PREFIX + 26] ^= 1;
        if (fault == 5) cmd[31] ^= 1;
        if (fault == 6) owner.loseAfter = 2;
        CHECK(WfLifeHandoff(l, epoch, first, records, plans, 8, &written) == WfHandoffClosed);
        CHECK(!written && !l->queue.phase && !l->pending);
        CHECK(RxZero((const unsigned char *)records, sizeof(records)));
        CHECK(RxZero((const unsigned char *)plans, sizeof(plans)));
        CHECK(RxZero((const unsigned char *)l->tx, sizeof(*l->tx)));
    }
    owner.lost = 0;
    epoch = TestOpen(l, lifeSender);
    CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData);
    CHECK(WfLifePoll(l, epoch, 0) && !WfLifePoll(l, epoch, 5000));
    CHECK(WfLifeHandoff(l, epoch, ticket, records, plans, 1, &written) == WfHandoffClosed);
    CHECK(!written && !l->queue.staged && !l->pending);
    CHECK(!l->expiredTxEpoch); // Nothing ever left the staging queue.

    // Waiting for local handoff cannot consume the first reply budget.
    // Another batch must not extend the oldest in-flight command's wait.
    epoch = TestOpen(l, lifeSender);
    first = l->nextTx;
    for (unsigned i = 0; i < 2; ++i)
        CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData);
    CHECK(WfLifePoll(l, epoch, 0) && WfLifePoll(l, epoch, WF_PACKET_WAIT_MS - 1));
    CHECK(WfLifeHandoff(l, epoch, first, records, plans, 1, &written) == WfHandoffReady);
    CHECK(written == 1 && WfLifePoll(l, epoch, WF_PACKET_WAIT_MS));
    CHECK(l->queue.waitingSince == WF_PACKET_WAIT_MS);
    CHECK(WfLifePoll(l, epoch, 2 * WF_PACKET_WAIT_MS - 1));
    CHECK(WfLifeHandoff(l, epoch, first + 1, records, plans, 1, &written) == WfHandoffReady);
    CHECK(written == 1 && !WfLifePoll(l, epoch, 2 * WF_PACKET_WAIT_MS));
    CHECK(l->expiredTxEpoch == epoch && !l->pending);

    // Dispatch at the deadline loses to the prior wait. Report reply
    // loss only if a previous command really had been handed off.
    for (unsigned flight = 0; flight < 2; ++flight) {
        for (unsigned boundary = 0; boundary < 4; ++boundary) {
            epoch = TestOpen(l, lifeSender);
            first = l->nextTx;
            for (unsigned j = 0; j < 1 + flight; ++j)
                CHECK(WfLifeStageTx(l, epoch, frame, length, 6, &ticket) == WfPacketData);
            WF_PACKET_ID start = 20, limit = start + WF_PACKET_WAIT_MS;
            CHECK(WfLifePoll(l, epoch, start));
            if (flight) {
                CHECK(WfLifeHandoffAt(l, epoch, first, start, records, plans, 1, &written) == WfHandoffReady);
                CHECK(written == 1 && l->queue.waitingSince == start);
                ++first;
            }
            CHECK(WfLifeHandoffAt(l, epoch, first + 1, ~0ULL, records, plans, 1, &written) == WfHandoffStale);
            CHECK(WfLifeHandoffAt(l, epoch - 1, first, 0, records, plans, 1, &written) == WfHandoffClosed);
            CHECK(WfLifeHandoffAt(l, epoch, first, ~0ULL, records, plans, 0, &written) == WfHandoffInvalid);
            CHECK(!written && l->queue.lastPoll == start && l->queue.waitingSince == start);
            WF_PACKET_ID now = boundary == 3 ? start - 1 : limit - 1 + boundary;
            memset(records, 0x33, sizeof(records));
            memset(plans, 0x33, sizeof(plans));
            WF_HANDOFF_RESULT result = WfLifeHandoffAt(l, epoch, first, now, records, plans, 8, &written);
            if (!boundary) {
                WF_PACKET_ID replyStart = flight ? start : now;
                CHECK(result == WfHandoffReady && written == 1 && !l->queue.staged);
                CHECK(l->queue.waiting && l->queue.waitingSince == replyStart);
                CHECK(WfLifeHandoffAt(l, epoch, first + 1, ~0ULL, records, plans, 1, &written) == WfHandoffEmpty);
                CHECK(WfLifePoll(l, epoch, replyStart + WF_PACKET_WAIT_MS - 1));
                CHECK(!WfLifePoll(l, epoch, replyStart + WF_PACKET_WAIT_MS) && l->expiredTxEpoch == epoch);
            } else {
                CHECK(result == WfHandoffClosed && !written && !l->pending && !l->queue.phase);
                CHECK(l->expiredTxEpoch == (flight && boundary != 3 ? epoch : 0));
                CHECK(RxZero((const unsigned char *)records, sizeof(records)));
                CHECK(RxZero((const unsigned char *)plans, sizeof(plans)));
            }
        }
    }
    WF_PACKET_ID now = 10;
    CHECK(WfLifeTxOne(NULL, epoch, &now, frame, length, 6, &ticket, plans, records) == WfPacketClosed);
    CHECK(ticket == ~0ULL && RxZero((const unsigned char *)records, sizeof(*records)));
    epoch = TestOpen(l, lifeSender);
    first = l->nextTx;
    CHECK(WfLifeTxOne(l, epoch, &now, frame, length, 6, &ticket, plans, records) == WfPacketData);
    CHECK(ticket == first && l->queue.waitingSince == now && l->queue.waiting);
    now += WF_PACKET_WAIT_MS;
    CHECK(WfLifeTxOne(l, epoch, &now, frame, length, 6, &ticket, plans, records) == WfPacketClosed);
    CHECK(ticket == ~0ULL && l->nextTx == first + 1 && l->expiredTxEpoch == epoch);
    CHECK(RxZero((const unsigned char *)plans, sizeof(*plans)) && !l->pending);
    puts("PASS: separate staging and reply deadlines, stale handoffs and clock rollback.");
    puts("PASS: ordered TX handoff, premature replies, full window, batch faults and loss.");
    return 0;
}
