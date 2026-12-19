// Serialized passive PnP owner. Only the monotonic loss signal can race it.
// ReleaseHardware can follow any partial transition, including failed prepare.
#pragma once
#include "cycle.h"

typedef enum {
    WfLifeCold, WfLifeBound, WfLifeArmed, WfLifeReady,
    WfLifeStopped, WfLifeFailed, WfLifeHeld, WfLifeGone
} WF_LIFE_PHASE;

typedef struct {
    int (*lost)(void *);
    int (*bind)(void *);
    int (*enter)(void *);
    int (*identify)(void *);
    int (*stop)(void *);
    int (*offline)(void *, int powered);
    int (*close)(void *);
} WF_LIFE_OPS;

typedef struct {
    const WF_LIFE_OPS *ops;
    void *owner;
    WF_LIFE_PHASE phase;
    unsigned binding, session;
} WF_LIFE;

static inline int WfLifeBind(WF_LIFE *l)
{
    if (l->phase != WfLifeCold || l->binding || l->ops->lost(l->owner)) return 0;
    l->binding = 1;
    l->phase = WfLifeFailed;
    if (!l->ops->bind(l->owner) || l->ops->lost(l->owner)) return 0;
    l->phase = WfLifeBound;
    return 1;
}

// A failed D0 entry may never get a matching D0 exit. No interrupt has
// been enabled yet. Use the disconnected cleanup path synchronously.
static inline int WfLifeEnter(WF_LIFE *l)
{
    if (l->phase != WfLifeBound || l->session || l->ops->lost(l->owner)) return 0;
    l->session = 1;
    l->phase = WfLifeArmed;
    if (l->ops->enter(l->owner) && !l->ops->lost(l->owner)) return 1;
    l->phase = l->ops->offline(l->owner, 0) ? WfLifeFailed : WfLifeHeld;
    l->session = 0;
    return 0;
}

// Only called in the connected interval, including post-enable failure.
// Never invoke a failed shutdown twice.
static inline int WfLifeStop(WF_LIFE *l)
{
    if (l->phase == WfLifeStopped || (l->session && l->phase == WfLifeFailed)) return 1;
    if (l->phase != WfLifeArmed && l->phase != WfLifeReady) return 0;
    l->phase = WfLifeHeld;
    if (!l->ops->stop(l->owner)) return 0;
    l->phase = WfLifeStopped;
    return 1;
}

static inline int WfLifeIdentify(WF_LIFE *l)
{
    if (l->phase != WfLifeArmed) return 0;
    if (!l->ops->lost(l->owner) && l->ops->identify(l->owner) && !l->ops->lost(l->owner)) {
        l->phase = WfLifeReady;
        return 1;
    }
    if (WfLifeStop(l)) l->phase = WfLifeFailed;
    return 0;
}

static inline int WfLifeExit(WF_LIFE *l, int powered)
{
    if (!l->session) return l->phase != WfLifeHeld;
    l->session = 0;
    int clean = l->ops->offline(l->owner, powered && l->phase != WfLifeHeld &&
                                !l->ops->lost(l->owner));
    if (!clean || l->phase == WfLifeHeld) {
        l->phase = WfLifeHeld;
        return 0;
    }
    // Only a fully stopped, still-present device may resume without rebind.
    l->phase = l->phase == WfLifeStopped && !l->ops->lost(l->owner) ?
               WfLifeBound : WfLifeFailed;
    return 1;
}

static inline int WfLifeRelease(WF_LIFE *l)
{
    if (!l->binding) return l->phase != WfLifeHeld;
    int clean = WfLifeExit(l, 0);
    l->binding = 0;
    if (!l->ops->close(l->owner) || !clean) {
        l->phase = WfLifeHeld;
        return 0;
    }
    l->phase = l->ops->lost(l->owner) ? WfLifeGone : WfLifeCold;
    return 1;
}

// One function-scoped reset after an unanswered firmware request. The
// interrupt is disconnected and the translation domain must remain empty.
static inline int WfRecoverTimeout(WF_CYCLE *c)
{
    const WF_BOARD *b = &c->board;
    unsigned char pci[WF_PCI_BYTES];
    unsigned owner, mask, gp, reset;
    if (c->phase != WfResetPending) return 0;
    c->phase = WfHeld; // seal before the first operation, including failure
    memset(&c->irq.identity, 0, sizeof(c->irq.identity));
    if (!b->functionReset || !b->emptyDomain || c->grantPossible || c->waiting || c->queued ||
        c->power.phase != WfPowerActive || !c->memory.stage.published ||
        c->irq.state == WfRemoved || !WfCyclePci(b, pci, 2) ||
        !WfControlIdentity(&c->power, &b->power) ||
        !WfControlRead(&c->power, &b->power, WfInterfaceCsr, &owner) ||
        (owner & (WF_HOST_OWN | WF_FOREIGN | WF_RESET_REQUEST)) != WF_HOST_OWN ||
        !WfControlRead(&c->power, &b->power, WfInterruptMask, &mask) || mask ||
        !b->functionReset(b->power.context)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (i) b->power.delayUs(1000);
        if (!WfCyclePci(b, pci, 2) || !WfControlIdentity(&c->power, &b->power) ||
            !WfControlRead(&c->power, &b->power, WfInterfaceCsr, &owner) ||
            (owner & (WF_FOREIGN | WF_BOOT_BITS)) ||
            !WfControlRead(&c->power, &b->power, WfInterruptMask, &mask) || mask ||
            !WfControlRead(&c->power, &b->power, WfPowerCsr, &gp) || (gp & 0x1d) ||
            !WfControlRead(&c->power, &b->power, WfResetCsr, &reset) || (reset & 0x283))
            return 0;
    }
    if (!WfCyclePci(b, pci, 2)) return 0;
    c->power.phase = WfPowerOff;
    return WfCycleReleaseStopped(c);
}

// Called only while disconnected. The lifecycle path defers service to
// its synchronous startup waiter, so no queued DPC can outlive disable.
static inline int WfOfflineCycle(WF_CYCLE *c, int powered)
{
    if (c->queued || c->waiting || c->phase == WfHeld || c->phase == WfDraining) return 0;
    if (c->phase == WfUnused || c->phase == WfReleased) return !c->grantPossible;
    if (!powered) return WfCycleHold(c);
    if (c->phase == WfResetPending) return WfRecoverTimeout(c);
    WfCycleClose(c);
    if (!WfCycleTakeStop(c)) return 0;
    return WfCycleShutdown(c) || WfRecoverTimeout(c);
}

// A single message descriptor alone cannot distinguish MSI from MSI-X.
// Reject ambiguous message configurations and any enabled MSI-X function.
// Read-only snapshot of the conventional type-0 PCI config header.
static inline int WfLifeVector(const unsigned char *pci, size_t bytes, WF_VECTOR_MODE mode)
{
    if (!pci || bytes != 256 || !WfMatchPci(pci, WF_PCI_BYTES) || !(pci[6] & 0x10) ||
        !pci[0x34] || (mode != WfIntx && mode != WfOneMsi)) return 0;
    WF_U64 visited = 0;
    unsigned msi = 0, msix = 0;
    for (unsigned i = pci[0x34]; i; i = pci[i+1]) {
        if (i < 0x40 || (i & 3) || !pci[i] || pci[i] == 255) return 0;
        WF_U64 bit = 1ULL << (i / 4);
        if (visited & bit) return 0;
        visited |= bit;
        if (pci[i] == 0x11) {
            if (msix++ || i > 244 || (pci[i+3] & 0x80) || mode == WfOneMsi) return 0;
        }
        if (pci[i] == 5) {
            unsigned length = (pci[i+3] & 1) ? 20u : 10u;
            if (pci[i+2] & 0x80) length += 4;
            if (msi++ || i + length > bytes || (pci[i+2] & 0x70) ||
                (mode == WfIntx && (pci[i+2] & 1))) return 0;
        }
    }
    return mode == WfOneMsi ? msi == 1 : pci[0x3d] >= 1 && pci[0x3d] <= 4;
}
