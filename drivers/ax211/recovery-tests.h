// Hardware reset is simulated. The driver must never release a page on
// the basis of elapsed time, a pending reset, or successful unmapping alone.
#pragma once
typedef enum {
    ResetOk, ResetUnsupported, ResetLost, ResetDomainBusy, ResetWrongIdentity,
    ResetOwnerGone, ResetUnmasked, ResetUnmapFault, ResetFlushFault,
    ResetLateRemoval, ResetChangedChip, ResetChangedBar, ResetClockRunning,
    ResetForeignOwner, ResetSpuriousMask, ResetStillBusy, ResetDomainChanged,
    ResetNoPower, ResetNoCallback, ResetAccessLost, ResetStale, ResetBadFlush,
    ResetWaiter, ResetLateChange, ResetCases
} RECOVERY_CASE;

static int RecoveryFunction(void *context)
{
    LIFE_TEST *s = context;
    PHYS_TEST *t = &s->t;
    if (++s->resetCalls != 1 || s->lost || s->c.phase != WfHeld || t->mapped ||
        !t->domain.revoked || !t->stop.timedOut || t->stop.lost || t->domain.dirty ||
        t->rig.pool.count != 79 || t->bell != 1 || t->ack || t->unmaps != 79 ||
        powerFixture.resets != 1 || s->c.grantPossible || s->c.queued || s->c.waiting)
        ++s->error;
    if (s->resetCase == ResetUnsupported) return 0;
    ++powerFixture.resets;
    powerFixture.regs[0] = powerFixture.regs[9] = powerFixture.regs[8] = 0;
    switch (s->resetCase) {
    case ResetLateRemoval: s->lost = 1; break;
    case ResetChangedChip: ++powerFixture.regs[0x28/4]; break;
    case ResetChangedBar: t->rig.pci[17] ^= 0x40; break;
    case ResetClockRunning: powerFixture.regs[9] = 5; break;
    case ResetForeignOwner: powerFixture.regs[0] = 0x02000000; break;
    case ResetSpuriousMask: powerFixture.regs[3] = 1; break;
    case ResetStillBusy: powerFixture.regs[8] = 0x80; break;
    case ResetDomainChanged: t->nonempty = 1; break;
    case ResetBadFlush: return 0;
    case ResetLateChange: powerFixture.failAt = powerFixture.accesses + 7; break;
    }
    return 1;
}

static int RecoveryTests(const unsigned char *pci, const unsigned char *fw, size_t bytes)
{
    static const WF_LIFE_OPS ops = {LifeLost, LifeBind, LifeStart, LifeIdentify,
                                    LifeStop, LifeOffline, LifeClose};
    for (unsigned i = 0; i < ResetCases; ++i) {
        LIFE_TEST s = {0};
        s.pci = pci;
        s.fw = fw;
        s.bytes = bytes;
        s.scenario = LifeStopFail;
        s.resetCase = i;
        WF_LIFE *l = &s.life;
        l->owner = &s;
        l->ops = &ops;
        CHECK(WfLifeBind(l) && WfLifeEnter(l) && WfCycleEnable(&s.c) && WfLifeIdentify(l));
        if (i != ResetNoCallback) s.c.board.functionReset = RecoveryFunction;
        switch (i) {
        case ResetUnmapFault: s.t.failUnmap = 27; break;
        case ResetFlushFault: s.t.persistentFlush = 2; break;
        case ResetAccessLost: s.t.failAt = 12; break;
        case ResetStale: s.t.stale = 1; break;
        }
        int pending = i != ResetUnmapFault && i != ResetFlushFault && i != ResetNoCallback &&
                      i != ResetAccessLost && i != ResetStale;
        CHECK(WfLifeStop(l) == pending && !s.resetCalls && s.t.rig.pool.count == 79);
        CHECK(s.c.phase == (pending ? WfResetPending : WfHeld));
        CHECK(s.t.unmaps == 79 && s.t.rig.revocations == 1);
        if (i == ResetFlushFault) CHECK(s.t.flushes == 3 && s.t.domain.dirty);
        switch (i) {
        case ResetLost: s.lost = 1; break;
        case ResetDomainBusy: s.t.nonempty = 1; break;
        case ResetWrongIdentity: s.t.rig.pci[8]++; break;
        case ResetOwnerGone: powerFixture.regs[0] = 0; break;
        case ResetUnmasked: powerFixture.regs[3] = 1; break;
        case ResetWaiter: s.c.waiting = 1; break;
        }
        CHECK(WfLifeExit(l, i != ResetNoPower) == (i == ResetOk));
        unsigned called = i <= ResetUnsupported || (i >= ResetLateRemoval && i <= ResetDomainChanged) ||
                          i == ResetBadFlush || i == ResetLateChange;
        CHECK(s.resetCalls == called && !s.error && !s.t.bad && !powerFixture.invalid);
        CHECK(!WfRecoverTimeout(&s.c) && s.resetCalls == called);
        CHECK(WfLifeRelease(l) == (i == ResetOk));
        CHECK(s.t.rig.pool.count == (i ? 79u : 0u) && s.t.unmaps == 79 && s.stops == 1);
        if (i) CHECK(!WfLifeBind(l));
        while (s.t.rig.pool.count) free(s.t.rig.pool.handles[--s.t.rig.pool.count]);
    }
    printf("PASS: %d recovery scenarios. No hardware reset issued.\n", ResetCases);
    return 0;
}
