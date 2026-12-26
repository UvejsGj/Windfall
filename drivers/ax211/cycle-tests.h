// One simulated PCI function for power, startup, completion and teardown.
// No Windows device calls, executable firmware or real DMA mappings.
#pragma once
#include "cycle.h"

typedef enum {
    RigOk, RigOverlap, RigTimeout, RigFault, RigNeverEnabled,
    RigWrongOwner, RigPartialGrant, RigFailedStop, RigBusyFetch,
    RigBusySram, RigBusyRx, RigConfigOn, RigStatusLost, RigStopTimeout,
    RigFailedRevoke, RigGrantStuck, RigResetTimeout, RigClockOn,
    RigInterruptLost, RigStuckMask, RigWrongBar, RigBootStuck,
    RigLostMaster, RigReadFailed, RigPublishLost, RigBeforeGrant,
    RigGrantUnreadable, RigAfterReset, RigDrainExpired, RigCount
} RIG_CASE;

typedef struct {
    WF_HOST_POOL pool;
    IRQ_FIXTURE irq;
    unsigned char pci[WF_PCI_BYTES];
    unsigned grants, revocations, samples, stopCalls, pciReads, invalid;
    RIG_CASE fault;
} CYCLE_RIG;

static int RigRead(void *context, unsigned offset, unsigned *v)
{
    (void)context;
    return PowerRead(&powerFixture, offset, v);
}

static int RigWrite(void *context, unsigned offset, unsigned before, unsigned v)
{
    CYCLE_RIG *r = context;
    if (offset == WfResetCsr && (v & 0x80) && r->grants &&
        (r->pci[4] != 2 || !r->revocations)) ++r->invalid;
    return PowerWrite(&powerFixture, offset, before, v);
}

static int RigStartRead(void *context, unsigned offset, unsigned *v)
{
    CYCLE_RIG *r = context;
    if (r->pci[4] != 6) ++r->invalid;
    r->irq.ctrl = powerFixture.regs[0];
    r->irq.rev = powerFixture.regs[0x28 / 4];
    r->irq.rf = powerFixture.regs[0x9c / 4];
    return TestReadCsr(&r->irq, offset, v);
}

static int RigStartWrite(void *context, unsigned offset, unsigned v)
{
    CYCLE_RIG *r = context;
    if (r->pci[4] != 6 || r->revocations) ++r->invalid;
    if (offset == 0x120 && r->fault == RigPublishLost) return 0;
    if (!TestWriteCsr(&r->irq, offset, v)) return 0;
    if (offset == 0) powerFixture.regs[0] = v;
    if (offset == 12) powerFixture.regs[3] = v;
    return 1;
}

static void RigFence(void *context)
{
    CYCLE_RIG *r = context;
    TestFence(&r->irq);
}

static int RigPci(void *context, unsigned char *pci)
{
    CYCLE_RIG *r = context;
    ++r->pciReads;
    memcpy(pci, r->pci, WF_PCI_BYTES);
    if (r->fault == RigWrongBar && r->pciReads == 4) pci[17] ^= 0x40;
    if (r->fault == RigBeforeGrant && r->pciReads == 2) pci[8]++;
    if (r->fault == RigAfterReset && r->pciReads == 6) pci[4] |= 4;
    return !(r->fault == RigGrantUnreadable && r->pciReads == 3);
}

static int RigGrant(void *context, const WF_START_MEMORY *m)
{
    CYCLE_RIG *r = context;
    if (r->pool.count != 79 || m->stage.published || !m->stage.ready ||
        powerFixture.resets != 1 || r->pci[4] != 2) ++r->invalid;
    ++r->grants;
    r->pci[4] = 6;
    return r->fault != RigPartialGrant;
}

static int RigRevoke(void *context)
{
    CYCLE_RIG *r = context;
    if (!r->grants || r->revocations || r->pool.count != 79) ++r->invalid;
    ++r->revocations;
    if (r->fault == RigFailedRevoke) return 0;
    if (r->fault != RigGrantStuck) r->pci[4] = 2;
    if (r->fault == RigLostMaster) powerFixture.regs[8] &= ~0x100u;
    return 1;
}

static int RigStop(void *context)
{
    CYCLE_RIG *r = context;
    if (powerFixture.regs[3] || r->pci[4] != 6 || r->pool.count != 79) ++r->invalid;
    ++r->stopCalls;
    if (r->fault != RigBootStuck) powerFixture.regs[0] &= ~2u;
    return r->fault != RigFailedStop;
}

static int RigStatus(void *context, unsigned *cfg, unsigned *status)
{
    CYCLE_RIG *r = context;
    if (r->stopCalls != 1 || r->revocations || r->pool.count != 79) ++r->invalid;
    ++r->samples;
    *cfg = r->fault == RigConfigOn;
    *status = 0xe0000000u;
    // The first idle indication is transient. Never accept it on its own.
    if (r->samples == 2 || r->fault == RigBusyFetch) *status &= ~0x20000000u;
    if (r->fault == RigBusySram) *status &= ~0x40000000u;
    if (r->fault == RigBusyRx) *status &= ~0x80000000u;
    if (r->fault == RigStatusLost) *status = 0xffffffffu;
    return r->fault != RigReadFailed;
}

static void RigRelease(void *context, void *handle)
{
    CYCLE_RIG *r = context; // pool is the first member
    if (r->grants && (r->revocations != 1 || r->pci[4] != 2 ||
        r->pciReads != 6 || powerFixture.resets != 2 ||
        (powerFixture.regs[9] & 5) || powerFixture.regs[3])) ++r->invalid;
    HostDrop(&r->pool, handle);
}

static int CycleTests(const unsigned char *original, const unsigned char *fw, size_t bytes)
{
    for (unsigned scenario = 0; scenario < RigCount + 79; ++scenario) {
        CYCLE_RIG r = {0};
        WF_CYCLE c = {0};
        PowerDefaults();
        memcpy(r.pci, original, WF_PCI_BYTES);
        r.pci[4] = 2;
        WfStore32(r.pci + 16, 0x4004);
        WfStore32(r.pci + 20, 1);
        WF_BOARD b = {
            {&r, RigRead, RigWrite, PowerDelay},
            {&r, RigStartRead, RigStartWrite, RigFence},
            0x100004000ULL, 0x8000, 0x4000,
            RigPci, RigGrant, RigRevoke, RigStop, RigStatus
        };
        WF_ALLOCATOR a = {&r.pool, HostTake, RigRelease, ~0ULL, WF_RX_PAGE};
        r.pool.failAt = ~0u;
        if (scenario >= RigCount) {
            r.pool.failAt = scenario - RigCount;
            CHECK(!WfCyclePrepare(&c, &b, &a, HostView, fw, bytes));
            CHECK(c.phase == WfReleased && !r.pool.count && !r.grants);
            CHECK(!r.invalid && !r.pool.errors && powerFixture.resets == 2);
            continue;
        }
        r.fault = (RIG_CASE)scenario;
        int prepared = WfCyclePrepare(&c, &b, &a, HostView, fw, bytes);
        if (scenario == RigBeforeGrant) {
            CHECK(!prepared && c.phase == WfHeld && !r.grants && !r.pool.count);
            continue;
        }
        if (scenario == RigPartialGrant || scenario == RigGrantUnreadable) {
            CHECK(!prepared && !r.irq.n && c.phase == WfHeld);
        } else {
            CHECK(prepared && c.phase == WfPrepared && r.pool.count == 79);
            CHECK(HostCompare(&c.memory.stage, fw, bytes));
            if (scenario == RigWrongOwner) powerFixture.regs[0] |= 0x02000000u;
            if (scenario == RigWrongOwner || scenario == RigPublishLost) {
                CHECK(!WfCycleEnable(&c));
                CHECK(c.memory.stage.published == (scenario == RigPublishLost ? 1u : 0u));
            } else if (scenario != RigNeverEnabled) {
                CHECK(WfCycleEnable(&c) && !WfCycleEnable(&c));
                CHECK(WfCycleJoin(&c) && !WfCycleJoin(&c));
                WF_ALIVE identity = {0};
                if (scenario == RigTimeout) {
                    CHECK(WfCyclePoll(&c, 20000000, &identity) == WfExpired);
                } else if (scenario == RigInterruptLost) {
                    r.irq.cause = 0xffffffffu;
                    CHECK(!WfCycleInterrupt(&c, 0));
                    CHECK(WfCyclePoll(&c, 1, &identity) == WfRemoved);
                } else {
                    r.irq.cause = WF_CAUSE_ALIVE;
                    CHECK(WfCycleInterrupt(&c, 0));
                    WfCycleQueued(&c, 1);
                    if (scenario == RigOverlap || scenario == RigDrainExpired) {
                        r.irq.cause = WF_CAUSE_RX;
                        CHECK(WfCycleInterrupt(&c, 0));
                        WfCycleQueued(&c, 0); // already queued
                        CHECK(c.queued == 1);
                        r.irq.cause = WF_CAUSE_ALIVE;
                        CHECK(WfCycleInterrupt(&c, 0));
                        WfCycleQueued(&c, 1); // first worker dequeued
                        WfCycleClose(&c);
                        CHECK(!WfCycleTakeStop(&c) && !WfCycleShutdown(&c));
                        if (scenario == RigDrainExpired) {
                            CHECK(WfCycleAbandon(&c) && WfCycleRevoke(&c));
                            CHECK(r.pool.count == 79 && !WfCycleAbandon(&c));
                        }
                        WfCycleDpc(&c, 1);
                        CHECK(c.queued == 1 && !WfCycleTakeStop(&c));
                        WfCycleDpc(&c, 2);
                        CHECK(!c.queued && !WfCycleTakeStop(&c) && r.pool.count == 79);
                        CHECK(WfCyclePoll(&c, 3, &identity) == WfCancelled);
                        CHECK(!r.irq.posted && !identity.sku[0]);
                    } else {
                        WfCycleDpc(&c, 1);
                        CHECK(r.irq.posted == 128 && WfCyclePoll(&c, 2, &identity) == WfPosted);
                        RxFixture(c.memory.rx.cpu[WfSlab0]);
                        ((WF_RX_CD *)c.memory.rx.cpu[WfCompletions])[0].id = 1;
                        c.memory.rx.cpu[WfHeads][0] = 1;
                        r.irq.cause = WF_CAUSE_RX | (scenario == RigFault ? 0x20000000 : 0);
                        CHECK(WfCycleInterrupt(&c, 0));
                        WfCycleQueued(&c, 1);
                        WfCycleDpc(&c, 3);
                        CHECK(WfCyclePoll(&c, 4, &identity) ==
                            (scenario == RigFault ? WfFault : WfIdentified));
                        CHECK(identity.sku[0] == (scenario == RigFault ? 0u : 42u));
                    }
                }
            }
            WfCycleClose(&c);
            CHECK(!WfCycleJoin(&c) && !WfCycleInterrupt(&c, 0));
            if (scenario == RigDrainExpired) CHECK(!WfCycleTakeStop(&c) && !r.stopCalls);
            else CHECK(WfCycleTakeStop(&c) && !WfCycleTakeStop(&c));
            if (scenario == RigStopTimeout) powerFixture.stuckMaster = 1;
            if (scenario == RigResetTimeout) powerFixture.stuckReset = 1;
            if (scenario == RigClockOn) powerFixture.clockStaysOn = 1;
            if (scenario == RigStuckMask) powerFixture.regs[3] = 1;
            int ok = WfCycleShutdown(&c);
            CHECK(ok == (scenario <= RigNeverEnabled));
            CHECK(WfCycleShutdown(&c) == ok);
            if (ok) {
                CHECK(!r.pool.count && c.phase == WfReleased && !c.irq.rx);
                CHECK(r.samples == (scenario == RigNeverEnabled ? 0u : 4u));
            }
        }
        CHECK(r.revocations == 1 && !r.invalid && !r.pool.errors && !powerFixture.invalid);
        if (scenario > RigNeverEnabled) {
            CHECK(c.phase == WfHeld && r.pool.count == 79);
            CHECK(!WfCycleInterrupt(&c, 0) && !WfCycleEnable(&c) && !WfCycleShutdown(&c));
            if (scenario >= RigBusyFetch && scenario <= RigConfigOn) CHECK(r.samples == 21);
            // Destroy only the fixture's private malloc arena. The driver
            // must not have called its buffer release path in these cases.
            while (r.pool.count) free(r.pool.handles[--r.pool.count]);
        }
    }
    printf("PASS: %u integrated cycle scenarios and 79 pre-grant allocation failures. Synthetic I/O only.\n",
           (unsigned)RigCount);
    return 0;
}
