// Drive the same PnP policy, cycle, startup waiter, and translated-memory
// model as the static backend. The fixture alone owns simulated devices.
#pragma once
#include "lifecycle.h"

typedef enum {
    LifeNormal, LifeBindFail, LifeBindLost, LifeStartFail, LifeEnterLost,
    LifeGrantFail, LifeNoEnable, LifeEnableFail, LifeTimeout, LifePostLost,
    LifeReadyLost, LifeStopFail, LifeDropFail, LifeNoPre, LifeNoExit,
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
    int lost, error;
} LIFE_TEST;

static int LifeLost(void *p)
{
    return ((LIFE_TEST *)p)->lost;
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
    if (s->lost) s->c.irq.state = WfRemoved;
    WfCycleClose(&s->c);
    return WfCycleTakeStop(&s->c) && (WfCycleShutdown(&s->c) || s->c.phase == WfResetPending);
}

static int LifeOffline(void *p, int powered)
{
    LIFE_TEST *s = p;
    ++s->exits;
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
    return !s->t.rig.pool.count && s->scenario != LifeCloseFail;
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
        l->owner = &s;
        l->ops = &ops;
        CHECK(!WfLifeEnter(l) && !WfLifeIdentify(l) && !WfLifeStop(l));
        int bound = WfLifeBind(l);
        CHECK(bound == (i != LifeBindFail && i != LifeBindLost) && !WfLifeBind(l));
        unsigned rounds = i == LifeNormal ? 64 : 1;
        for (unsigned j = 0; bound && j < rounds; ++j) {
            int entered = WfLifeEnter(l);
            CHECK(entered == (i != LifeStartFail && i != LifeGrantFail && i != LifeEnterLost));
            CHECK(!WfLifeEnter(l));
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
                if (i == LifeReadyLost) s.lost = 1;
                if (i == LifeNoExit) break;
                if (i != LifeNoPre) {
                    int stopped = WfLifeStop(l);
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
                   i == LifeBeforePostLost || i == LifePostLost || i == LifeReadyLost ||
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
            CHECK(WfLifeIdentify(l) && WfLifeStop(l) && WfLifeExit(l, 1));
            CHECK(WfLifeRelease(l) && s.opens == 2 && s.closes == 2 && !s.error);
            CHECK(!s.t.rig.pool.count && !s.t.mapped && !s.t.bad);
        }
        if (s.t.rig.pool.count) CHECK(held && s.t.rig.pool.count == 74);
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
