// Host-only negative tests. All records and addresses are synthetic.
#pragma once
#include "packet-life.h"

static int QueueTests(void)
{
    unsigned char versions[20] = {8,1,4,0, 23,5,3,2, 28,1,10,7, 193,0,99,5};
    CHECK(WfPacketVersions(versions, sizeof(versions)));
    for (size_t i = 0; i < 16; ++i) {
        CHECK(!WfPacketVersions(versions, i));
        versions[i] ^= 1;
        CHECK(!WfPacketVersions(versions, sizeof(versions)));
        versions[i] ^= 1;
        memcpy(versions + 16, versions + (i & 12), 4);
        CHECK(!WfPacketVersions(versions, sizeof(versions)));
        memset(versions + 16, 0, 4);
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
    unsigned char reply[8] = {9,0,0,0,0xff,0xff};
    for (unsigned ch = 0; ch < 256; ++ch) {
        CHECK(!WfLifeOpenPackets(l, lifeSender, ch, 40, &plan));
        if (ch != 6) CHECK(!WfLifeOpenPackets(l, lifeSender, ch, 20, &plan));
        CHECK(!l->epoch && !l->queue.phase);
    }
    for (unsigned i = 0; i < 18; ++i) {
        WF_PACKET_ID id = WfLifeOpenPackets(l, lifeSender, 6, 20, &plan);
        CHECK(id && !WfLifeCurrent(l, id));
        CHECK(!WfLifeConfigure(l, id - 1, 1, reply, 8));
        CHECK(l->queue.phase == WfQueueOpening);
        unsigned char bad[8];
        memcpy(bad, reply, sizeof(bad));
        if (i < 8) bad[i] = i ? 1 : 0;
        if (i == 4) bad[0] = 32;
        if (i == 5) bad[0] = 255;
        CHECK(!WfLifeConfigure(l, id, i != 17, bad, i < 8 || i == 17 ? 8 : i == 16 ? 9 : i - 8));
        CHECK(!l->queue.phase && !WfLifeConfigure(l, id, 1, reply, 8));
    }
    WF_PACKET_ID id = WfLifeOpenPackets(l, lifeSender, 6, 20, &plan);
    const WF_QUEUE_PLAN expected = {{0,0,0,0,1,0,0,0,6,0,0,0,1},
                                    {0,0,0,0,1,0,0,0,0,0,0,0,0,0,0,0,4}};
    CHECK(!memcmp(&plan, &expected, sizeof(plan)));
    CHECK(WfLifeConfigure(l, id, 1, reply, 8) && WfLifeCurrent(l, id));
    CHECK(!WfLifeConfigure(l, id, 1, reply, 8));
    unsigned char status[48] = {1};
    status[36] = status[43] = 9;
    status[40] = 1;
    status[42] = 255;
    l->nextTx = l->pending = 1;
    for (size_t n = 0; n <= 49; ++n) {
        if (n != 48) CHECK(WfLifeComplete(l, id, 0, status, n) == WfTxRejected);
    }
    const unsigned offsets[] = {0,36,37,38,39,42,43,44,45,46,47};
    for (size_t i = 0; i < sizeof(offsets)/sizeof(offsets[0]); ++i) {
        status[offsets[i]] ^= 1;
        CHECK(WfLifeComplete(l, id, 0, status, 48) == WfTxRejected);
        status[offsets[i]] ^= 1;
    }
    for (unsigned i = 0; i < 256; ++i) {
        status[40] = (unsigned char)i;
        WF_TX_RESULT expectedStatus = i == 1 || i == 2 ? WfTxSent :
                                      i >= 0x81 && i <= 0x92 ? WfTxDropped : WfTxRejected;
        CHECK(WfQueueResult(&l->queue, 0, status, 48) == expectedStatus);
    }
    status[40] = 0x40;
    CHECK(WfLifeComplete(l, id, 0, status, 48) == WfTxRejected && l->pending == 1);
    status[40] = 0x82;
    CHECK(WfLifeComplete(l, id, 0, status, 48) == WfTxDropped && !l->pending);
    CHECK(WfLifeComplete(l, id, 0, status, 48) == WfTxRejected);
    // Replay the identical on-wire bytes a full 16-bit cycle later.
    l->nextTx += 65536;
    l->pending = 1;
    CHECK(WfLifeComplete(l, id, 0, status, 48) == WfTxRejected && l->pending);
    s.loseAfter = 2;
    CHECK(WfLifeComplete(l, id, 65536, status, 48) == WfTxRejected && !l->queue.phase);
    puts("PASS: software PHY, scheduler, command versions and single-frame TX responses.");
    return 0;
}
