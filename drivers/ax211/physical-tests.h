// Exercise the actual remapping and firmware-stop policies against RAM.
// No kernel adapter, PCI write, physical page or IOMMU is used here.
#pragma once
#include "physical.h"

typedef struct {
    CYCLE_RIG rig;
    WF_REMAP domain;
    WF_SHUTDOWN stop;
    unsigned bad, mapped, unmaps, flushes, failMap, failUnmap, failFlush;
    unsigned address, bell, ack, polls, accesses, failAt, dead;
    unsigned stale, noAck, fatal, stuckAck, deny, noClock, nonempty, busy, config;
    int refuse, attached, released;
    unsigned oldDuringClock, lateFault, persistentFlush;
    unsigned routing, routeCalls;
} PHYS_TEST;

static int SimDmaTake(void *context, unsigned bytes, WF_BLOCK *out)
{
    PHYS_TEST *t = context;
    unsigned index = t->rig.pool.count;
    if (t->routing && t->routeCalls != 1) ++t->bad;
    if (!HostTake(&t->rig.pool, bytes, out)) return 0;
    out->logical = 0x10000000ULL + index * 0x40000u;
    return 1;
}

static void SimDmaReturn(void *context, void *handle)
{
    PHYS_TEST *t = context;
    if (t->domain.mapped || t->domain.dirty || t->mapped ||
        (t->domain.consumed && (!t->domain.revoked || powerFixture.resets != 2))) ++t->bad;
    HostDrop(&t->rig.pool, handle);
}

static int SimMapSlot(void *context, unsigned index, const WF_BLOCK *b, unsigned flags)
{
    PHYS_TEST *t = context;
    if (index != t->mapped || b->handle != t->rig.pool.handles[index] ||
        b->logical != 0x10000000ULL + 0x40000u * index ||
        flags != (index > 0 && index < 12 ? 3u : 1u)) ++t->bad;
    if (index == t->failMap) return 0;
    ++t->mapped;
    return 1;
}

static int SimUnmapSlot(void *context, unsigned index)
{
    PHYS_TEST *t = context;
    if (index + 1 != t->mapped || t->rig.pool.count != 79) ++t->bad;
    ++t->unmaps;
    --t->mapped;
    return index != t->failUnmap;
}

static int SimFlush(void *context)
{
    PHYS_TEST *t = context;
    ++t->flushes;
    return t->flushes != t->failFlush && (!t->persistentFlush || t->flushes < t->persistentFlush);
}

static int SimStopAccess(PHYS_TEST *t)
{
    if (t->dead) ++t->bad;
    if (++t->accesses == t->failAt) t->dead = 1;
    return !t->dead;
}

static int SimStopRead(void *context, unsigned reg, unsigned *v)
{
    PHYS_TEST *t = context;
    if (!SimStopAccess(t)) return 0;
    switch (reg) {
    case 0: *v = t->deny ? 0x02000000 : powerFixture.regs[0]; break;
    case 8:
        *v = 0x04000000; // unrelated cause must be left alone
        if (t->stale || (t->oldDuringClock && (powerFixture.regs[9] & 8)) ||
            (t->bell && ++t->polls >= 3 && !t->noAck && (!t->ack || t->stuckAck)))
            *v |= 4;
        if ((t->bell && t->fatal) || (t->lateFault && !t->config)) *v |= 0x20000000;
        break;
    case 12: *v = powerFixture.regs[3]; break;
    case 0x24: *v = powerFixture.regs[9] & (t->noClock ? ~1u : ~0u); break;
    case 0x450:
        if (t->address == 0x03a07880) *v = t->config;
        else if (t->address == 0x03a07824) *v = t->busy ? 0xc0000000 : 0xe0000000;
        else { ++t->bad; return 0; }
        break;
    default: ++t->bad; return 0;
    }
    return 1;
}

static int SimStopWrite(void *context, unsigned reg, unsigned v)
{
    PHYS_TEST *t = context;
    if (!SimStopAccess(t)) return 0;
    if (reg >= 0x444 && !(powerFixture.regs[9] & 8)) ++t->bad;
    switch (reg) {
    case 0x24:
        if ((v ^ powerFixture.regs[9]) != 8) ++t->bad;
        powerFixture.regs[9] = v;
        break;
    case 8:
        if (!t->bell || t->ack || v != 4) ++t->bad;
        ++t->ack;
        powerFixture.regs[0] &= ~2u;
        break;
    case 0x444: case 0x448: t->address = v; break;
    case 0x44c:
        if (t->address == 0x03d05c04 && v == 3 && !t->bell) ++t->bell;
        else if (t->address == 0x03a07880 && v == 0 && t->ack) t->config = 0;
        else ++t->bad;
        break;
    default: ++t->bad; return 0;
    }
    return 1;
}

static void SimStopDelay(unsigned us)
{
    if (us != 2 && us != 1000) ++powerFixture.invalid;
    powerFixture.elapsed += us;
}

static void SimPhysicalInit(PHYS_TEST *t)
{
    memset(t, 0, sizeof(*t));
    t->rig.pool.failAt = t->failMap = t->failUnmap = ~0u;
    WF_REMAP domain = {t, SimMapSlot, SimUnmapSlot, SimFlush};
    WF_SHUTDOWN stop = {t, SimStopRead, SimStopWrite, SimStopDelay};
    t->domain = domain;
    t->stop = stop;
    t->config = 1;
}

static int SimPhysicalGrant(void *context, const WF_START_MEMORY *m)
{
    PHYS_TEST *t = context;
    if (t->routing && t->routeCalls != 1) ++t->bad;
    return WfGrantPages(&t->domain, m);
}

static int SimPhysicalEmpty(void *context)
{
    PHYS_TEST *t = context;
    return t->attached && !t->nonempty && !t->domain.dirty && !t->domain.mapped && !t->mapped;
}

static int SimAttach(void *context)
{
    PHYS_TEST *t = context;
    if (t->attached || powerFixture.accesses || t->rig.pool.count) ++t->bad;
    if (t->refuse) return 0;
    t->attached = 1;
    return 1;
}

static void SimReleased(void *context)
{
    PHYS_TEST *t = context;
    if (!SimPhysicalEmpty(t) || t->rig.pool.count || powerFixture.resets != 2) ++t->bad;
    ++t->released;
}

static int SimPowerWrite(void *context, unsigned offset, unsigned before, unsigned v)
{
    PHYS_TEST *t = context;
    if (offset == 0x20 && (v & 0x80) && !SimPhysicalEmpty(t)) ++t->bad;
    return RigWrite(context, offset, before, v);
}

static int SimPhysicalRevoke(void *context)
{
    PHYS_TEST *t = context;
    ++t->rig.revocations;
    return WfRevokePages(&t->domain);
}

static int SimPhysicalStop(void *context)
{
    WF_SHUTDOWN *s = &((PHYS_TEST *)context)->stop;
    if (WfFirmwareStop(s)) return WfStopSucceeded;
    return s->timedOut && !s->lost ? WfStopTimedOut : WfStopFailed;
}

static int SimPhysicalStatus(void *context, unsigned *cfg, unsigned *status)
{
    return WfFirmwareStatus(&((PHYS_TEST *)context)->stop, cfg, status);
}

static int PhysicalCycles(const unsigned char *original, const unsigned char *fw, size_t bytes)
{
    for (unsigned scenario = 0; scenario < 16; ++scenario) {
        PHYS_TEST t;
        SimPhysicalInit(&t);
        PowerDefaults();
        WF_BOARD board = {
            {&t, RigRead, SimPowerWrite, PowerDelay},
            {&t, RigStartRead, RigStartWrite, RigFence},
            0x100004000ULL, 0x8000, 0x4000, RigPci, SimPhysicalGrant, SimPhysicalRevoke,
            SimPhysicalStop, SimPhysicalStatus, SimPhysicalEmpty, SimAttach, SimReleased
        };
        WF_ALLOCATOR a = {&t, SimDmaTake, SimDmaReturn, 0xffffffffu, WF_RX_PAGE};
        WF_CYCLE c = {0};
        memcpy(t.rig.pci, original, WF_PCI_BYTES);
        t.rig.pci[4] = 6;
        WfStore32(t.rig.pci + 16, 0x4004);
        WfStore32(t.rig.pci + 20, 1);
        switch (scenario) {
        case 1: t.nonempty = 1; break;
        case 2: t.rig.pci[4] = 2; break;
        case 3: t.failMap = 71; break;
        case 4: t.failFlush = 1; break;
        case 5: t.failFlush = 2; break;
        case 6: t.failUnmap = 37; break;
        case 7: t.noAck = 1; break;
        case 8: t.stale = 1; break;
        case 9: t.busy = 1; break;
        case 10: t.failAt = 10; break;
        case 11: t.refuse = 1; break;
        case 12: board.released = NULL; break;
        case 13: board.emptyDomain = NULL; break;
        case 14: t.rig.pool.failAt = 7; break;
        case 15: powerFixture.stuckReset = 1; break;
        }
        int ok = WfCyclePrepare(&c, &board, &a, HostView, fw, bytes);
        if (scenario >= 14) {
            CHECK(!ok && !t.bad && t.attached && !t.rig.pool.count && !t.mapped);
            CHECK(t.released == (scenario == 14) && c.phase == (scenario == 14 ? WfReleased : WfHeld));
            continue;
        }
        if (scenario == 1 || scenario == 2 || scenario >= 11) {
            CHECK(!ok && !powerFixture.accesses && !t.rig.pool.count && !t.mapped);
            CHECK(!t.bad && !t.released && t.attached == (scenario < 11));
            continue;
        }
        if (scenario == 3 || scenario == 4) CHECK(!ok && !t.rig.irq.n);
        else {
            CHECK(ok && t.mapped == 79 && WfCycleEnable(&c));
            t.rig.irq.cause = 0x80000001;
            RxFixture(c.memory.rx.cpu[WfSlab0]);
            ((WF_RX_CD *)c.memory.rx.cpu[WfCompletions])[0].id = 1;
            c.memory.rx.cpu[WfHeads][0] = 1;
            CHECK(WfCycleInterrupt(&c, 0));
            WfCycleQueued(&c, 1);
            WfCycleDpc(&c, 1);
            CHECK(c.irq.state == WfIdentified);
            WfCycleClose(&c);
            CHECK(WfCycleTakeStop(&c));
            CHECK(WfCycleShutdown(&c) == (scenario == 0 || scenario == 5));
        }
        int recovered = scenario == 3 || scenario == 4 || scenario == 5;
        CHECK(t.attached && t.released == (!scenario || recovered));
        CHECK(t.rig.pci[4] == 6 && !t.bad && !t.rig.invalid && !t.rig.pool.errors);
        CHECK(!powerFixture.invalid && t.rig.revocations == 1 && !t.mapped);
        if (recovered) {
            CHECK(c.phase == WfReleased && !t.rig.pool.count && powerFixture.resets == 2);
            CHECK(t.unmaps == (scenario == 3 ? 71u : 79u));
            CHECK(t.flushes == scenario - 2);
        } else if (!scenario) {
            CHECK(t.ack == 1 && t.bell == 1 && !t.config && t.unmaps == 79);
            CHECK(c.phase == WfReleased && t.rig.pool.count == 0 && powerFixture.resets == 2);
        } else {
            CHECK(c.phase == WfHeld && t.rig.pool.count == 79 && powerFixture.resets == 1);
            // Simulated device and translations end with the fixture.
            while (t.rig.pool.count) free(t.rig.pool.handles[--t.rig.pool.count]);
        }
    }
    return 0;
}

// The register tests separately cover each device access. Exercise the
// handoff across reset, private domain, allocation, grant and teardown here.
static WF_ROUTE_RESULT SimRouteAfterReset(void *context, const WF_REPORT *id)
{
    PHYS_TEST *t = context;
    if (++t->routeCalls != 1 || !SimPhysicalEmpty(t) || t->domain.consumed ||
        t->rig.pool.count || powerFixture.resets != 1 || !WfRxTarget(id) ||
        (powerFixture.regs[9] & 0x1d) != 5 || (powerFixture.regs[0] & 0x00400082) != 0x00400000 ||
        t->rig.pciReads != 2) ++t->bad;
    switch (t->routing) {
    case 2: return WfRouteRefused;
    case 3: return WfRouteUncertain;
    case 4: return (WF_ROUTE_RESULT)99;
    case 5: t->rig.pci[17] ^= 0x40; break;
    case 6: powerFixture.regs[0x28 / 4]++; break;
    case 7: t->nonempty = 1; break;
    case 8: powerFixture.regs[0] |= 2; break;
    case 9: powerFixture.regs[9] |= 8; break;
    case 10: t->nonempty = 1; return WfRouteRefused;
    }
    return WfRouteConfigured;
}

static int PhysicalRouteCycles(const unsigned char *pci, const unsigned char *fw, size_t bytes)
{
    for (unsigned i = 1; i <= 16; ++i) {
        PHYS_TEST t;
        SimPhysicalInit(&t);
        t.routing = i;
        PowerDefaults();
        WF_BOARD b = {
            {&t, RigRead, SimPowerWrite, PowerDelay}, {&t, RigStartRead, RigStartWrite, RigFence},
            0x100004000ULL, 0x8000, 0x4000, RigPci, SimPhysicalGrant, SimPhysicalRevoke,
            SimPhysicalStop, SimPhysicalStatus, SimPhysicalEmpty, SimAttach, SimReleased, NULL, SimRouteAfterReset
        };
        WF_ALLOCATOR a = {&t, SimDmaTake, SimDmaReturn, 0xffffffffu, WF_RX_PAGE};
        WF_CYCLE c = {0};
        memcpy(t.rig.pci, pci, WF_PCI_BYTES);
        t.rig.pci[4] = 6;
        WfStore32(t.rig.pci + 16, 0x4004);
        WfStore32(t.rig.pci + 20, 1);
        switch (i) {
        case 11: t.rig.pool.failAt = 4; break;
        case 12: t.failMap = 4; break;
        case 13: powerFixture.stuckReset = 1; break;
        case 14: t.rig.fault = RigBeforeGrant; break;
        case 15: t.refuse = 1; break;
        case 16: b.emptyDomain = NULL; b.attachDomain = NULL; b.released = NULL; t.rig.pci[4] = 2; break;
        }
        CHECK(WfCyclePrepare(&c, &b, &a, HostView, fw, bytes) == (i == 1));
        if (i == 1) {
            CHECK(t.mapped == 79 && !c.memory.stage.published);
            WfCycleClose(&c);
            CHECK(WfCycleTakeStop(&c) && WfCycleShutdown(&c));
        }
        CHECK(!t.bad && !t.rig.invalid && !t.rig.pool.errors && !powerFixture.invalid);
        CHECK(!t.mapped && !t.rig.pool.count && !t.rig.irq.n && t.routeCalls == (i <= 12 ? 1u : 0u));
        CHECK(t.unmaps == (i == 1 ? 79u : i == 12 ? 4u : 0u));
        CHECK(t.rig.revocations == (i == 1 || i == 12 ? 1u : 0u));
        if (i == 1 || i == 2 || i == 11 || i == 12)
            CHECK(c.phase == WfReleased && t.released == 1 && powerFixture.resets == 2);
        else if (i >= 15) CHECK(!t.attached && !powerFixture.accesses && c.phase == WfUnused);
        else CHECK(c.phase == WfHeld && !t.released && powerFixture.resets <= 1);
        if (i == 3 || i == 4) CHECK(t.rig.pciReads == 2);
    }
    printf("PASS: 16 post-reset routing and DMA handoffs. RAM only.\n");
    return 0;
}

static int PhysicalTests(const unsigned char *pci, const unsigned char *fw, size_t bytes)
{
    CHECK(!WfDmaSpan(0) && !WfDmaSpan(131073) && WfDmaSpan(13944) == 16384);
    PHYS_TEST t;
    SimPhysicalInit(&t);
    WF_REPORT r;
    WF_START_MEMORY m = {0};
    WF_ALLOCATOR a = {&t, SimDmaTake, SimDmaReturn, 0xffffffffu, WF_RX_PAGE};
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x371, 0x10d000, &r));
    CHECK(WfPrepareMemory(&m, &r, &a, HostView, fw, bytes));
    for (unsigned i = 0; i < 158; ++i) {
        WF_REMAP d = t.domain;
        t.failMap = i < 79 ? i : ~0u;
        t.failUnmap = i >= 79 ? i - 79 : ~0u;
        t.unmaps = t.flushes = 0;
        CHECK(WfGrantPages(&d, &m) == (i >= 79));
        CHECK(!WfGrantPages(&d, &m));
        CHECK(WfRevokePages(&d) == (i < 79));
        CHECK(WfRevokePages(&d) == (i < 79));
        CHECK(!t.bad && t.unmaps == (i < 79 ? i : 79) && !t.mapped);
        CHECK((d.dirty != 0) == (i >= 79));
    }
    CHECK(WfReleaseMemory(&m, 0, 1) && !t.rig.pool.count && !t.bad);
    unsigned points = 0;
    for (unsigned i = 0; i <= points + 8; ++i) {
        SimPhysicalInit(&t);
        PowerDefaults();
        powerFixture.regs[0] = 0x400002;
        powerFixture.regs[9] = 5;
        if (i && i <= points) t.failAt = i;
        else if (i) {
            switch (i - points) {
            case 1: t.noAck = 1; break;
            case 2: t.stale = 1; break;
            case 3: t.stuckAck = 1; break;
            case 4: t.fatal = 1; break;
            case 5: t.noClock = 1; powerFixture.regs[9] = 4; break;
            case 6: t.deny = 1; break;
            case 7: t.oldDuringClock = 1; break;
            case 8: t.lateFault = 1; break;
            }
        }
        unsigned cfg = ~0u, status = 0;
        int result = WfFirmwareStop(&t.stop) && WfFirmwareStatus(&t.stop, &cfg, &status);
        if (t.bad || powerFixture.invalid || (result != !i))
            fprintf(stderr, "Shutdown case %u/%u, accesses %u, invalid %u/%u, result %d, bell %u, ack %u\n",
                    i, points, t.accesses, t.bad, powerFixture.invalid, result, t.bell, t.ack);
        CHECK(!t.bad && !powerFixture.invalid && (result == !i));
        if (!i) {
            points = t.accesses;
            CHECK(points > 25 && cfg == 0 && status == 0xe0000000u && !(powerFixture.regs[9] & 8));
            CHECK(!WfFirmwareStop(&t.stop) && t.bell == 1);
        } else if (i <= points) CHECK(t.dead && t.stop.lost && t.accesses == i);
        else if (t.lateFault) CHECK(t.stop.disabled && t.ack && !t.config && cfg == ~0u && !status);
        else {
            CHECK(!t.stop.disabled && t.config == 1 && powerFixture.elapsed <= 200010);
            if (t.oldDuringClock) CHECK(!t.bell && !(powerFixture.regs[9] & 8));
        }
    }
    CHECK(PhysicalCycles(pci, fw, bytes) == 0);
    CHECK(PhysicalRouteCycles(pci, fw, bytes) == 0);
    printf("PASS: 158 DMA faults, %u shutdown access failures and 16 translated cycles. RAM only.\n", points);
    return 0;
}
