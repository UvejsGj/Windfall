#pragma once
#include "cycle.h"
#include "packet-life.h"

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
