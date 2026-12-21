// Host-only owned records. Interleave complete wire notifications, including
// records whose target slot does not yet exist when they enter the FIFO.
#pragma once
#include "stream.h"

static int StreamTests(void)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    static const WF_STREAM empty = {0};
    LIFE_TEST s = {0};
    WF_LIFE *l = &s.life;
    l->ops = &ops;
    l->owner = &s;
    l->binding = l->session = 1;
    l->phase = WfLifeReady;
    l->tx = &testTx;
    l->rx = &testRx;
    l->stream = &testStream;
    WF_QUEUE_PLAN plan;
    WF_PACKET_ID epoch = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    CHECK(epoch == 1);
    WF_STREAM_CONTEXT control = {epoch, ~0ULL, ~0ULL, {0}, 1, 0};
    WF_STREAM_CONTEXT tx = {epoch, 0, ~0ULL, {0}, 0, 0};
    WF_STREAM_CONTEXT rx = {epoch, ~0ULL, 0, {0}, 0, 0};
    unsigned char ack[16] = {12,0,0,0,0x17,5,1,0,7};
    unsigned char done[56] = {52,0,0,0,0x1c,0,0,7,1};
    done[44] = done[51] = 7;
    done[48] = done[52] = 1;
    unsigned char wire[4096];
    size_t bytes = PacketFixture(wire, 8, 0, 0);
    wire[76] = 2;
    memcpy(wire + 82, lifeSender, 6);
    unsigned char unknown[8] = {4,0,0,0,0x45,0,0,0x80};
    unsigned char restart[8] = {4,0,0,0,1,0,0,0x80};
    WF_PACKET out;
    WF_PACKET_ID resolved, issued;
    WF_TX_PLAN command;
    WF_RX_POST post;
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamEmpty && resolved == ~0ULL && !out.length);
    CHECK(WfLifeEnqueue(l, NULL, ack, 16) == WfStreamInvalid);
    CHECK(WfLifeEnqueue(l, &control, NULL, 16) == WfStreamInvalid);
    CHECK(WfLifeEnqueue(l, &control, ack, (size_t)-1) == WfStreamInvalid);
    CHECK(WfLifeEnqueue(l, &control, ack, 15) == WfStreamInvalid);
    CHECK(!testStream.count);
    CHECK(WfLifeEnqueue(l, &control, ack, 16) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &tx, done, 56) == WfStreamQueued);
    rx.cd[4] = 1;
    CHECK(WfLifeEnqueue(l, &rx, wire, bytes) == WfStreamQueued);
    ack[8] = 0; // original input can change immediately
    CHECK(WfLifeNext(l, epoch + 1, &resolved, &out) == WfStreamClosed && testStream.count == 3);
    CHECK(WfLifeNext(l, epoch, &resolved, NULL) == WfStreamInvalid && testStream.count == 3);
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamConfigured && l->queue.id == 7);
    CHECK(WfLifeTx(l, epoch, wire + 72, bytes - 72, 6, &issued, &command) == WfPacketData && !issued);
    CHECK(WfLifePostRx(l, epoch, &issued, &post) == WfPacketPosted && !issued);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamIgnored);
        CHECK(l->pending == 1 && l->rx->pending == 1 && resolved == ~0ULL && !out.length);
    }

    // Unrelated headers, crossed ownership and duplicates consume no credits.
    TestDirection(wire, 1);
    CHECK(WfLifeEnqueue(l, &tx, wire, bytes) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &rx, done, 56) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &control, unknown, 8) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &control, ack, 16) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &rx, wire, bytes) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &rx, wire, bytes) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &tx, done, 56) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &tx, done, 56) == WfStreamQueued);
    rx.cd[4] = 99;
    wire[bytes - 1] ^= 1;
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamIgnored);
        CHECK(l->pending == 1 && l->rx->pending == 1);
    }
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamData && !resolved);
    CHECK(out.length == bytes - 72 && out.payload[out.length - 1] == 0xab);
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamIgnored && !out.length);
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamSent && !resolved);
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamIgnored && resolved == ~0ULL);
    CHECK(!l->pending && !l->rx->pending && !testStream.count);

    // Fill and wrap the FIFO repeatedly. The final slot is reserved for control.
    for (unsigned round = 0; round < 4; ++round) {
        TestDirection(wire, 0);
        CHECK(WfLifeTx(l, epoch, wire + 72, bytes - 72, 6, &issued, &command) == WfPacketData);
        TestDirection(wire, 1);
        done[6] = done[50] = (unsigned char)issued;
        done[52] = (unsigned char)(issued + 1);
        done[48] = 0x82;
        WF_PACKET_ID first = l->rx->next;
        for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i) {
            CHECK(WfLifePostRx(l, epoch, &rx.rxTicket, &post) == WfPacketPosted);
            rx.cd[4] = post.bytes[0];
            wire[bytes - 1] = (unsigned char)i;
            CHECK(WfLifeEnqueue(l, &rx, wire, bytes) == WfStreamQueued);
        }
        CHECK(WfLifeEnqueue(l, &rx, wire, bytes) == WfStreamFull);
        CHECK(WfLifeEnqueue(l, &control, unknown, 8) == WfStreamFull);
        CHECK(WfLifeEnqueue(l, &tx, done, 56) == WfStreamQueued);
        CHECK(WfLifeEnqueue(l, &tx, done, 56) == WfStreamFull);
        for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i) {
            CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamData && resolved == first + i);
            CHECK(out.payload[out.length - 1] == i && l->pending == 1);
        }
        CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamDropped && resolved == issued);
        CHECK(!l->pending && !l->rx->pending && !testStream.count);
        CHECK(RxZero((const unsigned char *)testStream.items, sizeof(testStream.items)));
    }

    // Loss, refusal and timeout can clear the stream inside dispatch.
    CHECK(WfLifeEnqueue(l, &control, restart, 8) == WfStreamQueued);
    CHECK(WfLifeEnqueue(l, &control, unknown, 8) == WfStreamQueued);
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamClosed && !out.length);
    CHECK(!memcmp(&testStream, &empty, sizeof(empty)) && !l->queue.phase);
    epoch = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    CHECK(WfLifeEnqueue(l, &control, ack, 16) == WfStreamClosed);
    control.epoch = epoch;
    ack[6] = (unsigned char)epoch;
    CHECK(WfLifeEnqueue(l, &control, ack, 16) == WfStreamQueued);
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamClosed);
    epoch = TestBeginPackets(l, lifeSender, 6, 20, &plan);
    control.epoch = epoch;
    CHECK(WfLifeEnqueue(l, &control, unknown, 8) == WfStreamQueued);
    CHECK(WfLifePoll(l, epoch, 0) && !WfLifePoll(l, epoch, 5000));
    CHECK(!memcmp(&testStream, &empty, sizeof(empty)));
    epoch = TestOpen(l, lifeSender);
    control.epoch = epoch;
    CHECK(WfLifeEnqueue(l, &control, unknown, 8) == WfStreamQueued);
    s.loseAfter = 2;
    CHECK(WfLifeNext(l, epoch, &resolved, &out) == WfStreamClosed && resolved == ~0ULL);
    CHECK(!memcmp(&testStream, &empty, sizeof(empty)) && s.lost && !s.error);
    puts("PASS: mixed notifications, FIFO pressure, slot ownership, timeout and removal.");
    return 0;
}
