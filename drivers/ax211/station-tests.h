// Synthetic station v1, unassociated single-link peer. No firmware calls.
#pragma once
#include "stream.h"

static int StationTests(void)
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
    l->stream = &testStream;
    WF_QUEUE_PLAN plan;
    unsigned char badPeer[6] = {0};
    CHECK(!WfLifeOpenPackets(l, lifeSender, badPeer, 6, 20, &plan));
    badPeer[0] = 1;
    CHECK(!WfLifeOpenPackets(l, lifeSender, badPeer, 6, 20, &plan));
    CHECK(!WfLifeOpenPackets(l, lifeSender, lifeSender, 6, 20, &plan));
    CHECK(!WfLifeOpenPackets(l, lifeSender, NULL, 6, 20, &plan));
    WF_PACKET_ID epoch = WfLifeOpenPackets(l, lifeSender, lifePeer, 6, 20, &plan);
    CHECK(epoch && !l->stationEpoch);
    unsigned char body[96];
    memcpy(body, testStation, sizeof(body));
    CHECK(WfStationMatches(lifePeer, body, sizeof(body), &plan, (unsigned char)epoch));
    for (unsigned i = 0; i < sizeof(body); ++i) {
        CHECK(!WfStationMatches(lifePeer, body, i, &plan, (unsigned char)epoch));
        body[i] ^= 0x80;
        CHECK(!WfStationMatches(lifePeer, body, sizeof(body), &plan, (unsigned char)epoch));
        body[i] ^= 0x80;
    }
    CHECK(!WfStationMatches(lifePeer, body, (size_t)-1, &plan, (unsigned char)epoch));
    for (unsigned i = 0; i < sizeof(plan); ++i) {
        WF_QUEUE_PLAN bad = plan;
        ((unsigned char *)&bad)[i] ^= 1;
        CHECK(!WfStationMatches(lifePeer, body, sizeof(body), &bad, (unsigned char)epoch));
    }
    CHECK(!WfLifeBindStation(l, epoch + 1, body, sizeof(body), &plan));
    WF_STREAM_CONTEXT origin = {epoch, ~0ULL, ~0ULL, {0}, 1, 0};
    unsigned char ack[16] = {12,0,0,0,0x17,5,(unsigned char)epoch,0,7};
    CHECK(WfLifeEnqueue(l, &origin, ack, sizeof(ack)) == WfStreamQueued);
    CHECK(WfLifeBindStation(l, epoch, body, sizeof(body), &plan));
    CHECK(!WfLifeBindStation(l, epoch, body, sizeof(body), &plan));
    WF_PACKET packet;
    WF_PACKET_ID ticket;
    CHECK(WfLifeNext(l, epoch, &ticket, &packet) == WfStreamIgnored);
    CHECK(!WfLifeCurrent(l, epoch) && !l->stationQueue);
    CHECK(WfLifeEnqueue(l, &origin, ack, sizeof(ack)) == WfStreamQueued);
    CHECK(WfLifeNext(l, epoch, &ticket, &packet) == WfStreamConfigured && l->stationQueue == 7);
    unsigned char wire[4096];
    size_t n = PacketFixture(wire, 8, 0, 0);
    memcpy(wire + 82, lifeSender, 6);
    WF_TX_PLAN tx;
    wire[76] = 4;
    CHECK(WfLifeTx(l, epoch, wire + 72, n - 72, 6, &ticket, &tx) == WfPacketFiltered);
    CHECK(!l->pending && !l->nextTx && RxZero((unsigned char *)&tx, sizeof(tx)));
    wire[76] = 1;
    CHECK(WfLifeTx(l, epoch, wire + 72, n - 72, 6, &ticket, &tx) == WfPacketData);
    WF_RX_POST post;
    unsigned char cd[32] = {0};
    for (unsigned i = 0; i < 4; ++i) {
        TestDirection(wire, 1);
        if (i == 0) wire[82] ^= 4;
        if (i == 1) wire[76] ^= 4;
        if (i == 2) wire[76] |= 1;
        CHECK(WfLifePostRx(l, epoch, &ticket, &post) == WfPacketPosted);
        cd[4] = post.bytes[0];
        CHECK(WfLifeRx(l, epoch, ticket, cd, 32, wire, n, &packet) ==
              (i < 2 ? WfPacketFiltered : WfPacketData));
        CHECK(!l->rx->pending && l->pending == 1 && WfLifeCurrent(l, epoch));
        if (i < 2) CHECK(RxZero((const unsigned char *)&packet, sizeof(packet)));
    }
    l->queue.id = 6;
    CHECK(!WfLifeCurrent(l, epoch) && !l->stationEpoch && !l->pending && !l->queue.phase);
    CHECK(RxZero(l->peer, 6));
    epoch = WfLifeOpenPackets(l, lifeSender, lifePeer, 6, 20, &plan);
    body[4] = 3;
    CHECK(!WfLifeBindStation(l, epoch, body, sizeof(body), &plan));
    CHECK(!l->queue.phase && !l->stationEpoch && !l->stationQueue);
    puts("PASS: station and link binding, premature ACK, queue changes and peer mismatch.");
    return 0;
}
