// Drive the same PnP policy, cycle, startup waiter, and translated-memory
// model as the static backend. The fixture alone owns simulated devices.
#pragma once
#include "lifecycle.h"
#include "stream.h"

typedef enum {
    LifeNormal, LifeBindFail, LifeBindLost, LifeStartFail, LifeEnterLost,
    LifeGrantFail, LifeNoEnable, LifeEnableFail, LifeTimeout, LifePostLost,
    LifeReadyLost, LifeTxLost, LifeStopFail, LifeDropFail, LifeNoPre, LifeNoExit,
    LifeExitFail, LifeCloseFail, LifeSleepLost, LifeBeforePostLost, LifeCases
} LIFE_SCENARIO;

typedef struct {
    PHYS_TEST t;
    WF_LIFE life;
    WF_CYCLE c;
    const unsigned char *pci, *fw;
    size_t bytes;
    LIFE_SCENARIO scenario;
    unsigned opens, starts, waits, stops, exits, closes;
    unsigned resetCalls, resetCase;
    unsigned loseAfter;
    int lost, error;
} LIFE_TEST;

static int LifeLost(void *p)
{
    LIFE_TEST *s = p;
    if (s->loseAfter && !--s->loseAfter) s->lost = 1;
    return s->lost;
}

static int LifeBind(void *p)
{
    LIFE_TEST *s = p;
    ++s->opens;
    if (s->scenario == LifeBindLost) s->lost = 1;
    return s->scenario != LifeBindFail;
}

static int LifePci(void *p, unsigned char *pci)
{
    return !LifeLost(p) && RigPci(p, pci);
}

static int LifeStart(void *p)
{
    LIFE_TEST *s = p;
    PHYS_TEST *t = &s->t;
    ++s->starts;
    if (s->lost || s->c.phase != WfUnused || t->rig.pool.count || t->mapped) ++s->error;
    SimPhysicalInit(t);
    PowerDefaults();
    WF_BOARD b = {
        {t, RigRead, SimPowerWrite, PowerDelay},
        {t, RigStartRead, RigStartWrite, RigFence},
        0x100004000ULL, 0x8000, 0x4000, LifePci, SimPhysicalGrant, SimPhysicalRevoke,
        SimPhysicalStop, SimPhysicalStatus, SimPhysicalEmpty, SimAttach, SimReleased
    };
    WF_ALLOCATOR a = {t, SimDmaTake, SimDmaReturn, 0xffffffffu, WF_RX_PAGE};
    memcpy(t->rig.pci, s->pci, WF_PCI_BYTES);
    t->rig.pci[4] = 6;
    WfStore32(t->rig.pci + 16, 0x4004);
    WfStore32(t->rig.pci + 20, 1);
    switch (s->scenario) {
    case LifeStartFail: t->rig.pool.failAt = 18; break;
    case LifeGrantFail: t->failMap = 35; break;
    case LifeEnableFail: t->rig.fault = RigPublishLost; break;
    case LifeStopFail: t->noAck = 1; break;
    case LifeDropFail: t->failUnmap = 4; break;
    default: break;
    }
    int ok = WfCyclePrepare(&s->c, &b, &a, HostView, s->fw, s->bytes);
    if (s->scenario == LifeEnterLost) s->lost = 1;
    return ok;
}

static int LifeIdentify(void *p)
{
    LIFE_TEST *s = p;
    WF_CYCLE *c = &s->c;
    ++s->waits;
    if (s->lost || !WfCycleJoin(c)) { ++s->error; return 0; }
    WF_ALIVE id;
    if (s->scenario == LifeTimeout) {
        if (WfCyclePoll(c, 20000000, &id) != WfExpired) ++s->error;
        return 0;
    }
    s->t.rig.irq.cause = 0x80000001;
    RxFixture(c->memory.rx.cpu[WfSlab0]);
    ((WF_RX_CD *)c->memory.rx.cpu[WfCompletions])[0].id = 1;
    c->memory.rx.cpu[WfHeads][0] = 1;
    if (!WfCycleInterrupt(c, 0) || WfCyclePoll(c, 1, &id) != WfIdentified) ++s->error;
    if (s->scenario == LifePostLost) s->lost = 1;
    return !s->error;
}

static int LifeStop(void *p)
{
    LIFE_TEST *s = p;
    ++s->stops;
    if (s->life.pending || s->life.queue.phase || (s->life.stream && s->life.stream->count)) ++s->error;
    if (s->lost) s->c.irq.state = WfRemoved;
    WfCycleClose(&s->c);
    return WfCycleTakeStop(&s->c) && (WfCycleShutdown(&s->c) || s->c.phase == WfResetPending);
}

static int LifeOffline(void *p, int powered)
{
    LIFE_TEST *s = p;
    ++s->exits;
    if (s->life.pending || s->life.queue.phase || (s->life.stream && s->life.stream->count)) ++s->error;
    if (s->lost && powered) ++s->error;
    unsigned accesses = powerFixture.accesses, stops = s->t.accesses;
    int ok = WfOfflineCycle(&s->c, powered);
    if (!powered && (accesses != powerFixture.accesses || stops != s->t.accesses)) ++s->error;
    if (!ok) return 0;
    if (s->t.rig.pool.count || s->t.mapped || s->t.domain.dirty) ++s->error;
    memset(&s->c, 0, sizeof(s->c));
    return s->scenario != LifeExitFail;
}

static int LifeClose(void *p)
{
    LIFE_TEST *s = p;
    ++s->closes;
    if (s->life.pending || s->life.queue.phase || (s->life.stream && s->life.stream->count)) ++s->error;
    return !s->t.rig.pool.count && s->scenario != LifeCloseFail;
}

static const unsigned char lifeSender[6] = {2,1,2,3,4,5};
// Serial host tests keep the large packet store off the stack.
static WF_TX_RING testTx;
static WF_RX_RING testRx;
static WF_STREAM testStream;

// Build independent complete RX records for the existing payload tests.
static int TestConfigure(WF_LIFE *l, WF_PACKET_ID epoch, int accepted,
                         const unsigned char *body, size_t n)
{
    unsigned char wire[17] = {0,0,0,0,0x17,5};
    if (n > 9) return 0;
    wire[0] = (unsigned char)(n + 4);
    wire[6] = (unsigned char)epoch;
    memcpy(wire + 8, body, n < 8 ? n : 8);
    return WfLifeConfigure(l, epoch, accepted, wire, n + 8);
}

static WF_TX_RESULT TestComplete(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID ticket,
                                 const unsigned char *body, size_t n)
{
    unsigned char wire[57] = {0,0,0,0,0x1c};
    if (n > 49) return WfTxRejected;
    wire[0] = (unsigned char)(n + 4);
    wire[6] = body[42];
    wire[7] = body[43];
    memcpy(wire + 8, body, n < 48 ? n : 48);
    WF_PACKET_ID resolved;
    WF_TX_RESULT result = WfLifeComplete(l, epoch, ticket >> 16, wire, n + 8, &resolved);
    if (resolved != (result == WfTxRejected ? ~0ULL : ticket))
        ++((LIFE_TEST *)l->owner)->error;
    return result;
}

static const unsigned char lifePeer[6] = {2,0,0,0,0,0};
static const unsigned char testStation[96] = {3,0,0,0, 2,0,0,0, 2,0,0,0,0,0,0,0, 2};

static void TestDirection(unsigned char *wire, int incoming)
{
    memcpy(wire + 76, incoming ? lifeSender : lifePeer, 6);
    memcpy(wire + 82, incoming ? lifePeer : lifeSender, 6);
}

static WF_PACKET_ID TestBeginPackets(WF_LIFE *l, const unsigned char *sender,
                                     unsigned channel, unsigned width, WF_QUEUE_PLAN *plan)
{
    WF_PACKET_ID epoch = WfLifeOpenPackets(l, sender, lifePeer, channel, width, plan);
    return epoch && WfLifeBindStation(l, epoch, testStation, sizeof(testStation), plan) ? epoch : 0;
}

static WF_PACKET_ID TestOpen(WF_LIFE *l, const unsigned char *sender)
{
    const unsigned char reply[8] = {7,0,0,0,0xf0,0xff};
    WF_QUEUE_PLAN plan;
    WF_PACKET_ID epoch = TestBeginPackets(l, sender, 6, 20, &plan);
    return epoch && TestConfigure(l, epoch, 1, reply, sizeof(reply)) ? epoch : 0;
}

static int TestRetire(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID ticket)
{
    unsigned pos = (unsigned)((ticket - l->queue.first + 0xfff0u) & 0xffffu);
    unsigned char reply[48] = {1};
    reply[36] = 7;
    reply[40] = 1;
    reply[42] = (unsigned char)pos;
    reply[43] = 7;
    reply[44] = (unsigned char)(pos + 1);
    reply[45] = (unsigned char)((pos + 1) >> 8);
    return TestComplete(l, epoch, ticket, reply, sizeof(reply)) == WfTxSent;
}

// Exercise the packet gate on the real startup fixture. Always leave one
// outstanding command for the stop, failed stop or early release to cancel.
static int LifeTraffic(LIFE_TEST *s)
{
    WF_LIFE *l = &s->life;
    WF_TX_PLAN plan;
    WF_PACKET rx;
    WF_PACKET_ID ticket, old = l->epoch, first = l->nextTx;
    unsigned char wire[4096], *mac = wire + 72;
    size_t bytes = PacketFixture(wire, 8, 0, 0);
    size_t len = bytes - 72;
    mac[4] = 2;
    CHECK(!TestOpen(l, mac + 10));
    WF_PACKET_ID epoch = TestOpen(l, lifeSender);
    CHECK(epoch == old + 1 && !TestOpen(l, lifeSender));
    CHECK(WfLifeTx(l, epoch, mac, len, 6, &ticket, &plan) == WfPacketFiltered);
    CHECK(!l->pending && ticket == ~0ULL);
    memcpy(mac + 10, lifeSender, 6);
    CHECK(WfLifeTx(l, old, mac, len, 6, &ticket, &plan) == WfPacketClosed);
    unsigned char cd[32] = {0};
    WF_RX_POST post;
    WF_PACKET_ID token;
    CHECK(WfLifePostRx(l, old, &token, &post) == WfPacketClosed);
    CHECK(WfLifeRx(l, old, 0, cd, 32, wire, bytes, &rx) == WfPacketClosed && !rx.length);
    for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i) {
        CHECK(WfLifeTx(l, epoch, mac, len, 6, &ticket, &plan) == WfPacketData);
        CHECK(ticket == first + i && plan.bytes[2] == (unsigned char)(0xfff0 + i) && plan.bytes[3] == 7);
    }
    CHECK(!memcmp(plan.bytes + WF_TX_PREFIX, mac, len));
    CHECK(WfLifeTx(l, epoch, mac, len, 6, &ticket, &plan) == WfPacketFull);
    CHECK(!plan.span[0] && ticket == ~0ULL);
    CHECK(WfLifePostRx(l, epoch, &token, &post) == WfPacketPosted && !token);
    cd[4] = post.bytes[0];
    TestDirection(wire, 1);
    CHECK(WfLifeRx(l, epoch, token, cd, 32, wire, bytes, &rx) == WfPacketData);
    CHECK(rx.length == len && !memcmp(rx.payload, mac, len));
    CHECK(WfLifePostRx(l, epoch, &token, &post) == WfPacketPosted && token == 1);
    cd[4] = post.bytes[0];
    CHECK(!TestRetire(l, old, first) && !TestRetire(l, epoch, first + 1));
    if (first >= 256) CHECK(!TestRetire(l, epoch, first - 256));
    for (unsigned i = 0; i + 1 < WF_PACKET_WINDOW; ++i) {
        CHECK(TestRetire(l, epoch, first + i));
        CHECK(!TestRetire(l, epoch, first + i));
    }
    CHECK(l->pending == 1);
    WF_STREAM_CONTEXT queued = {epoch, ~0ULL, token, {0}, 0, 0};
    queued.cd[4] = post.bytes[0];
    CHECK(WfLifeEnqueue(l, &queued, wire, bytes) == WfStreamQueued);
    if (s->scenario == LifeReadyLost) {
        s->loseAfter = 2; // removal between validation and return
        CHECK(WfLifeRx(l, epoch, token, cd, 32, wire, bytes, &rx) == WfPacketClosed && !rx.length);
        CHECK(!l->pending && !l->queue.phase && s->lost);
    } else if (s->scenario == LifeTxLost) {
        TestDirection(wire, 0);
        s->loseAfter = 2;
        CHECK(WfLifeTx(l, epoch, mac, len, 6, &ticket, &plan) == WfPacketClosed);
        CHECK(!plan.span[0] && ticket == ~0ULL && l->nextTx == first + WF_PACKET_WINDOW);
        CHECK(!l->pending && !l->queue.phase && s->lost);
    }
    return 0;
}

static int LifeScenarios(const unsigned char *pci, const unsigned char *fw, size_t bytes)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    for (int i = 0; i < LifeCases; ++i) {
        LIFE_TEST s = {0};
        s.scenario = (LIFE_SCENARIO)i;
        s.pci = pci;
        s.fw = fw;
        s.bytes = bytes;
        WF_LIFE *l = &s.life;
        l->tx = &testTx;
        l->rx = &testRx;
        l->stream = &testStream;
        l->owner = &s;
        l->ops = &ops;
        CHECK(!TestOpen(l, lifeSender));
        CHECK(!WfLifeEnter(l) && !WfLifeIdentify(l) && !WfLifeStop(l));
        int bound = WfLifeBind(l);
        CHECK(bound == (i != LifeBindFail && i != LifeBindLost) && !WfLifeBind(l));
        unsigned rounds = i == LifeNormal ? 64 : 1;
        for (unsigned j = 0; bound && j < rounds; ++j) {
            int entered = WfLifeEnter(l);
            CHECK(entered == (i != LifeStartFail && i != LifeGrantFail && i != LifeEnterLost));
            CHECK(!WfLifeEnter(l));
            CHECK(!TestOpen(l, lifeSender));
            if (!entered) {
                CHECK(s.exits == 1 && !s.stops);
                break;
            }
            if (i != LifeNoEnable) CHECK(WfCycleEnable(&s.c) == (i != LifeEnableFail));
            if (i != LifeNoEnable && i != LifeEnableFail) {
                if (i == LifeBeforePostLost) {
                    s.lost = 1;
                    s.c.irq.state = WfRemoved;
                }
                CHECK(WfLifeIdentify(l) == (i != LifeTimeout && i != LifePostLost &&
                                            i != LifeBeforePostLost));
                CHECK(!WfLifeIdentify(l));
                if (l->phase == WfLifeReady) CHECK(LifeTraffic(&s) == 0);
                else CHECK(!TestOpen(l, lifeSender));
                if (i == LifeNoExit) break;
                if (i != LifeNoPre) {
                    int stopped = WfLifeStop(l);
                    CHECK(!WfLifeCurrent(l, l->epoch) && !l->pending);
                    CHECK(stopped == (!s.lost && i != LifeStopFail && i != LifeDropFail));
                    CHECK(WfLifeStop(l) == stopped && s.stops == j + 1);
                }
            }
            // Simulate framework disable before D0 exit.
            if (!s.lost) WfCycleClose(&s.c);
            int clean = WfLifeExit(l, 1);
            CHECK(clean == (!s.lost && i != LifeStopFail && i != LifeDropFail &&
                            i != LifeExitFail && i != LifeEnableFail));
            CHECK(s.exits == j + 1 && !s.t.bad && !s.t.rig.invalid && !powerFixture.invalid);
            if (i == LifeSleepLost) s.lost = 1;
            if (i == LifeNormal) CHECK(l->phase == WfLifeBound && !s.t.rig.pool.count);
            if (i == LifeTimeout || i == LifeSleepLost) CHECK(!WfLifeEnter(l));
        }
        int held = i == LifeEnterLost || i == LifeEnableFail ||
                   i == LifeBeforePostLost || i == LifePostLost || i == LifeReadyLost || i == LifeTxLost ||
                   i == LifeStopFail || i == LifeDropFail || i == LifeNoExit ||
                   i == LifeCloseFail || i == LifeExitFail;
        CHECK(WfLifeRelease(l) == !held);
        CHECK(WfLifeRelease(l) == !held && s.closes == 1 && !s.error && !s.t.bad);
        CHECK(!l->session && !l->binding && s.exits == s.starts);
        CHECK(!s.t.mapped && s.t.rig.revocations <= 1);
        if (held || s.lost) {
            CHECK(l->phase == (held ? WfLifeHeld : WfLifeGone) && !WfLifeBind(l));
        } else {
            CHECK(l->phase == WfLifeCold && !s.t.rig.pool.count);
            s.scenario = LifeNormal;
            CHECK(WfLifeBind(l) && WfLifeEnter(l) && WfCycleEnable(&s.c));
            CHECK(WfLifeIdentify(l) && LifeTraffic(&s) == 0);
            CHECK(WfLifeStop(l) && WfLifeExit(l, 1));
            // Neither a session nor a command ID may wrap to a reused value.
            l->epoch = ~0ULL - 1;
            l->nextTx = ~0ULL - 1;
            CHECK(WfLifeEnter(l) && WfCycleEnable(&s.c) && WfLifeIdentify(l));
            CHECK(TestOpen(l, lifeSender) == ~0ULL);
            unsigned char wire[4096];
            size_t n = PacketFixture(wire, 208, 0, 0);
            wire[76] = 2;
            memcpy(wire + 82, lifeSender, 6);
            WF_TX_PLAN plan;
            WF_PACKET_ID id;
            CHECK(WfLifeTx(l, l->epoch, wire + 72, n - 72, 6, &id, &plan) == WfPacketAction);
            CHECK(id == ~0ULL - 1 && TestRetire(l, l->epoch, id));
            CHECK(WfLifeTx(l, l->epoch, wire + 72, n - 72, 6, &id, &plan) == WfPacketClosed);
            CHECK(!l->pending && id == ~0ULL && !plan.span[0]);
            CHECK(WfLifeStop(l) && WfLifeExit(l, 1));
            CHECK(WfLifeEnter(l) && WfCycleEnable(&s.c) && WfLifeIdentify(l));
            CHECK(!TestOpen(l, lifeSender));
            CHECK(WfLifeStop(l) && WfLifeExit(l, 1));
            CHECK(WfLifeRelease(l) && s.opens == 2 && s.closes == 2 && !s.error);
            CHECK(!s.t.rig.pool.count && !s.t.mapped && !s.t.bad);
        }
        if (s.t.rig.pool.count) CHECK(held && s.t.rig.pool.count == 79);
        while (s.t.rig.pool.count) free(s.t.rig.pool.handles[--s.t.rig.pool.count]);
    }
    printf("PASS: %d lifecycle scenarios including 64 D0 cycles in one binding. RAM only.\n", LifeCases);
    return 0;
}

static int VectorTests(const unsigned char *original)
{
    unsigned char pci[256] = {0};
    memcpy(pci, original, WF_PCI_BYTES);
    pci[6] = 0x10;
    pci[0x34] = 0x40;
    pci[0x3d] = 1;
    pci[0x40] = 5;
    CHECK(WfLifeVector(pci, 256, WfIntx) && WfLifeVector(pci, 256, WfOneMsi));
    CHECK(!WfLifeVector(pci, 255, WfIntx) && !WfLifeVector(pci, 256, WfUnknownMode));
    pci[0x42] = 1;
    CHECK(!WfLifeVector(pci, 256, WfIntx));
    pci[0x42] = 0x10;
    CHECK(!WfLifeVector(pci, 256, WfOneMsi));
    pci[0x42] = 0;
    pci[0x41] = 0x50;
    pci[0x50] = 0x11;
    CHECK(!WfLifeVector(pci, 256, WfOneMsi) && WfLifeVector(pci, 256, WfIntx));
    pci[0x53] = 0x80;
    CHECK(!WfLifeVector(pci, 256, WfIntx));
    pci[0x53] = 0;
    pci[0x51] = 0x40;
    CHECK(!WfLifeVector(pci, 256, WfIntx));
    pci[0x51] = 0xff;
    CHECK(!WfLifeVector(pci, 256, WfIntx));
    pci[0x34] = 0xf4;
    pci[0xf4] = 5;
    pci[0xf6] = 0x80;
    CHECK(!WfLifeVector(pci, 256, WfOneMsi));
    pci[0xf6] = 0;
    pci[0xf7] = 1;
    CHECK(!WfLifeVector(pci, 256, WfOneMsi));
    pci[0xf7] = 0;
    pci[0xf5] = 0x40;
    CHECK(!WfLifeVector(pci, 256, WfOneMsi));
    return 0;
}
