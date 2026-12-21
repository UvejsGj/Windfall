// Independent API 89 record fixtures. No firmware or device operations.
#pragma once
#include "packet-life.h"

static int NotificationTests(void)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    LIFE_TEST s = {0};
    WF_LIFE *l = &s.life;
    l->ops = &ops;
    l->owner = &s;
    l->binding = l->session = 1;
    l->phase = WfLifeReady;
    l->tx = &testTx;
    l->rx = &testRx;
    WF_QUEUE_PLAN plan;
    // An assignment for epoch 1 with a non-default initial position.
    unsigned char ack[17] = {12,0,0,0,0x17,5,1,0, 13,0,0,0,0xff,0xff};
    WF_PACKET_ID epoch = WfLifeOpenPackets(l, lifeSender, 6, 20, &plan);
    CHECK(epoch == 1 && !memcmp(ack + 4, plan.request, 4));
    CHECK(!WfLifeConfigure(l, epoch, 1, NULL, 16));
    for (size_t n = 0; n < 16; ++n) CHECK(!WfLifeConfigure(l, epoch, 1, ack, n));
    CHECK(!WfLifeConfigure(l, epoch, 1, ack, 17));
    CHECK(!WfLifeConfigure(l, epoch, 1, ack, (size_t)-1));
    // Mutate only length, queue, reserved fields and the command sequence.
    // High transport flags outside that set are permitted by this model.
    const unsigned char mask[] = {255,255,63,24,255,255,255,255};
    for (unsigned byte = 0; byte < 8; ++byte) {
        for (unsigned bit = 1; bit < 256; bit <<= 1) {
            if (!(mask[byte] & bit)) continue;
            ack[byte] ^= (unsigned char)bit;
            CHECK(!WfLifeConfigure(l, epoch, 1, ack, 16));
            CHECK(l->queue.phase == WfQueueOpening && !l->pending);
            ack[byte] ^= (unsigned char)bit;
        }
    }
    CHECK(WfLifePoll(l, epoch, 7));
    ack[6] = 2;
    CHECK(!WfLifeConfigure(l, epoch, 1, ack, 16));
    CHECK(!WfLifePoll(l, epoch, 5007));
    ack[6] = 1;
    // The short request index repeats after 256 opens. Time out each
    // intervening request without resetting the owner's session counter.
    for (unsigned i = 2; i <= 256; ++i) {
        CHECK(WfLifeOpenPackets(l, lifeSender, 6, 20, &plan) == i);
        CHECK(plan.request[2] == (unsigned char)i);
        CHECK(WfLifePoll(l, i, 0) && !WfLifePoll(l, i, 5000));
    }
    epoch = WfLifeOpenPackets(l, lifeSender, 6, 20, &plan);
    CHECK(epoch == 257 && !memcmp(ack + 4, plan.request, 4));
    CHECK(!WfLifeConfigure(l, 1, 1, ack, 16));
    CHECK(WfLifeConfigure(l, epoch, 1, ack, 16));
    CHECK(!WfLifeConfigure(l, epoch, 1, ack, 16));

    unsigned char wire[4096];
    size_t length = PacketFixture(wire, 8, 0, 0) - 72;
    wire[76] = 2;
    memcpy(wire + 82, lifeSender, 6);
    WF_TX_PLAN tx;
    WF_PACKET_ID issued, matched;
    CHECK(WfLifeTx(l, epoch, wire + 72, length, 6, &issued, &tx) == WfPacketData);
    unsigned char done[57] = {52,0,0,0,0x1c,0,255,13,1};
    done[44] = done[51] = 13;
    done[48] = 1;
    done[50] = 255; // initial position 65535, next SSN zero
    CHECK(issued == 0 && !memcmp(done + 4, tx.bytes, 4));
    CHECK(WfLifeComplete(l, epoch, 0, done, 56, NULL) == WfTxRejected);
    CHECK(WfLifeComplete(l, epoch, 0, NULL, 56, &matched) == WfTxRejected && matched == ~0ULL);
    CHECK(WfLifeComplete(l, epoch, 0, done, (size_t)-1, &matched) == WfTxRejected);
    for (size_t n = 0; n <= 57; ++n) {
        if (n == 56) continue;
        matched = 0;
        CHECK(WfLifeComplete(l, epoch, 0, done, n, &matched) == WfTxRejected);
        CHECK(matched == ~0ULL && l->pending == 1);
    }
    for (unsigned byte = 0; byte < 8; ++byte) {
        for (unsigned bit = 1; bit < 256; bit <<= 1) {
            if (!(mask[byte] & bit)) continue;
            done[byte] ^= (unsigned char)bit;
            CHECK(WfLifeComplete(l, epoch, 0, done, 56, &matched) == WfTxRejected);
            CHECK(matched == ~0ULL && l->pending == 1);
            done[byte] ^= (unsigned char)bit;
        }
    }
    CHECK(WfLifeComplete(l, epoch, 0, ack, 16, &matched) == WfTxRejected);
    CHECK(WfLifeComplete(l, epoch, 0, wire, length + 72, &matched) == WfTxRejected);
    CHECK(WfLifeComplete(l, epoch, 1, done, 56, &matched) == WfTxRejected);
    CHECK(WfLifeComplete(l, epoch - 1, 0, done, 56, &matched) == WfTxRejected);
    done[3] = 0xe0; // transport hints do not change response length
    CHECK(WfLifeComplete(l, epoch, 0, done, 56, &matched) == WfTxSent && matched == issued);
    CHECK(WfLifeComplete(l, epoch, 0, done, 56, &matched) == WfTxRejected && matched == ~0ULL);
    CHECK(!l->pending && !s.error);

    // Keep two live requests over the 16-bit scheduler wrap. Splicing the
    // newer reply body onto the oldest header must not release either.
    unsigned char next[56] = {52,0,0,0,0x1c,0,0,13,1};
    next[44] = next[51] = 13;
    next[48] = 2;
    next[52] = 1;
    unsigned char later[56];
    memcpy(later, next, 56);
    later[6] = later[50] = 1;
    later[52] = 2;
    CHECK(WfLifeTx(l, epoch, wire + 72, length, 6, &issued, &tx) == WfPacketData && issued == 1);
    CHECK(WfLifeTx(l, epoch, wire + 72, length, 6, &issued, &tx) == WfPacketData && issued == 2);
    CHECK(WfLifePoll(l, epoch, 5008));
    CHECK(WfLifeComplete(l, epoch, 0, later, 56, &matched) == WfTxRejected);
    later[6] = 0;
    CHECK(WfLifeComplete(l, epoch, 0, later, 56, &matched) == WfTxRejected);
    later[50] = 0;
    CHECK(WfLifeComplete(l, epoch, 0, later, 56, &matched) == WfTxRejected);
    CHECK(l->pending == 2 && l->queue.waiting && l->queue.waitingSince == 5008);
    CHECK(WfLifeComplete(l, epoch, 0, next, 56, &matched) == WfTxSent && matched == 1);
    CHECK(!l->queue.waiting && l->pending == 1);

    // A malformed packet cannot impersonate a firmware restart. Only a
    // valid unsolicited ALIVE header closes the pending session.
    WF_RX_POST post;
    WF_PACKET rx;
    unsigned char cd[32] = {0};
    wire[4] = 1;
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(WfLifePostRx(l, epoch, &issued, &post) == WfPacketPosted);
        cd[4] = post.bytes[0];
        wire[2] = i == 0 ? 1 : 0;
        wire[7] = i == 1 ? 0 : i == 2 ? 0xa0 : 0x80;
        WF_PACKET_KIND result = WfLifeRx(l, epoch, issued, cd, 32, wire, length + 72, &rx);
        CHECK(!rx.length);
        if (i < 3) {
            CHECK((result == WfPacketFiltered || result == WfPacketInvalid) && l->pending == 1);
        } else {
            CHECK(result == WfPacketClosed && !l->pending && !l->queue.phase);
        }
    }
    later[6] = later[50] = 1;
    CHECK(WfLifeComplete(l, epoch, 0, later, 56, &matched) == WfTxRejected && matched == ~0ULL);
    puts("PASS: complete queue and TX notifications, request index reuse and delayed replies.");
    return 0;
}
