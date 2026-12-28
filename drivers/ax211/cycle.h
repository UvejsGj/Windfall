// One startup and shutdown. Shared by the KMDF library and the host rig.
// Windows owns PCI command state. The translated backend must prove its
// private domain is empty at each boundary outside the grant interval.
#pragma once
#include "controller.h"
#include "startup-irq.h"

enum { WfStopFailed, WfStopSucceeded, WfStopTimedOut };
// Only a confirmed quiet, owned device may unwind through an ordinary
// power-down. Uncertain register state requires independent containment.
typedef enum { WfRouteUncertain, WfRouteRefused, WfRouteConfigured } WF_ROUTE_RESULT;

typedef struct {
    WF_POWER_BUS power;
    WF_START_IO start;
    WF_U64 raw, translated;
    unsigned length;
    // All board operations run at passive level on power.context.
    int (*readPci)(void *, unsigned char pci[WF_PCI_BYTES]);
    int (*grant)(void *, const WF_START_MEMORY *);
    // Independent platform containment. Must be safe after device loss,
    // including a partially successful grant. Never touches device MMIO.
    int (*revoke)(void *);
    // Stop producers, finish any required firmware handshake, disable RX.
    int (*stopRx)(void *);
    int (*rxStatus)(void *, unsigned *dmaConfig, unsigned *status);
    int (*emptyDomain)(void *);
    int (*attachDomain)(void *);
    void (*released)(void *);
    // Optional, after disconnect only. A firmware timeout is the sole
    // eligible cause. Never reset a lost device or an uncertain domain.
    int (*functionReset)(void *);
    // Optional. Runs once per cold or resumed boot after controller reset,
    // with empty translations, before allocation or firmware publication.
    WF_ROUTE_RESULT (*route)(void *, const WF_REPORT *);
} WF_BOARD;

typedef enum {
    WfUnused, WfPrepared, WfServing, WfClosing, WfDraining, WfReleased, WfHeld,
    WfResetPending
} WF_CYCLE_PHASE;

typedef struct {
    WF_BOARD board;
    WF_POWER power;
    WF_START_MEMORY memory;
    WF_IRQ irq;
    WF_CYCLE_PHASE phase;
    unsigned queued, waiting, grantPossible;
} WF_CYCLE;

// Run against a fresh PCI snapshot at every DMA boundary. The owner must
// supply a single validated BAR0 assignment and stable resource lifetime.
static inline int WfCyclePci(const WF_BOARD *b, unsigned char *pci, unsigned command)
{
    memset(pci, 0, WF_PCI_BYTES);
    if (!b->readPci(b->power.context, pci) ||
        !WfControlResource(pci, WF_PCI_BYTES, 1, b->raw, b->translated, b->length)) return 0;
    if (b->emptyDomain) {
        if ((pci[4] & 7u) != 6u) return 0;
        return command == 6 || b->emptyDomain(b->power.context);
    }
    return (pci[4] & 7u) == command;
}

static inline int WfCycleRevoke(WF_CYCLE *c)
{
    if (!c->grantPossible) return 1;
    if (!c->board.revoke(c->board.power.context)) return 0;
    c->grantPossible = 0;
    return 1;
}

// Terminal on uncertain device state. Keep handles, receive buffers and
// their owner alive. No callback may retry hardware access from this state.
static inline int WfCycleHold(WF_CYCLE *c)
{
    c->phase = WfHeld;
    WfCycleRevoke(c);
    memset(&c->irq.identity, 0, sizeof(c->irq.identity));
    return 0;
}

static inline int WfCycleReleaseStopped(WF_CYCLE *c)
{
    if (c->grantPossible || c->power.phase != WfPowerOff || c->queued || c->waiting ||
        !WfReleaseMemory(&c->memory, 1, 1)) return WfCycleHold(c);
    memset(&c->irq, 0, sizeof(c->irq));
    memset(&c->power.identity, 0, sizeof(c->power.identity));
    c->phase = WfReleased;
    if (c->board.released) c->board.released(c->board.power.context);
    return 1;
}

// Only the private domain can unwind a failed grant before publication.
// Keep the original startup failure even if all resources were reclaimed.
static inline int WfAbortGrant(WF_CYCLE *c)
{
    const WF_BOARD *b = &c->board;
    unsigned char pci[WF_PCI_BYTES];
    if (!b->emptyDomain || c->memory.stage.published) return WfCycleHold(c);
    if (!WfCycleRevoke(c)) {
        c->phase = WfHeld;
        return 0;
    }
    if (!WfCyclePci(b, pci, 2) || !WfControlIdentity(&c->power, &b->power) ||
        !WfPowerExit(&c->power, &b->power) || !WfCyclePci(b, pci, 2))
        return WfCycleHold(c);
    WfCycleReleaseStopped(c);
    return 0;
}

static inline int WfCyclePrepare(WF_CYCLE *c, const WF_BOARD *b, const WF_ALLOCATOR *a,
                                 WF_CPU_VIEW view, const unsigned char *image, size_t bytes)
{
    unsigned char pci[WF_PCI_BYTES];
    if (!c || c->phase != WfUnused || !b || !b->readPci || !b->grant || !b->revoke ||
        !b->stopRx || !b->rxStatus || !b->start.read || !b->start.write ||
        !b->start.fence || !b->power.context || b->power.context != b->start.context) return 0;
    // The kernel caller has already verified the private firmware copy.
    // Translated mode requires the entire ownership contract.
    if (b->emptyDomain || b->attachDomain || b->released || b->route) {
        if (!b->emptyDomain || !b->attachDomain || !b->released ||
            !b->attachDomain(b->power.context)) return 0;
    }
    if (!WfCyclePci(b, pci, 2)) return 0;
    c->board = *b;
    if (!WfPowerEnterCore(&c->power, &c->board.power, pci, sizeof(pci), b->emptyDomain != NULL))
        return WfCycleHold(c);
    int routed = 1;
    if (b->route) {
        if (!WfCyclePci(b, pci, 2) || !WfControlIdentity(&c->power, &b->power))
            return WfCycleHold(c);
        WF_ROUTE_RESULT result = b->route(b->power.context, &c->power.identity);
        if ((result != WfRouteConfigured && result != WfRouteRefused) ||
            !WfCyclePci(b, pci, 2) || !WfControlIdentity(&c->power, &b->power) ||
            !WfControlPoll(&c->power, &b->power, WfInterfaceCsr, WF_HOST_OWN, WF_HOST_OWN, 0, 0) ||
            !WfControlPoll(&c->power, &b->power, WfPowerCsr, 0x1du, WF_INIT_DONE | WF_CLOCK_READY, 0, 0))
            return WfCycleHold(c);
        routed = result == WfRouteConfigured;
    }
    if (!routed || !WfPrepareMemory(&c->memory, &c->power.identity, a, view, image, bytes)) {
        // Entry failure may skip D0Exit. No addresses were published.
        if (WfCyclePci(b, pci, 2) && WfPowerExit(&c->power, &c->board.power) &&
            WfCyclePci(b, pci, 2)) {
            c->phase = WfReleased;
            if (b->released) b->released(b->power.context);
        } else WfCycleHold(c);
        return 0;
    }
    if (!WfCyclePci(b, pci, 2) || !WfControlIdentity(&c->power, &c->board.power) ||
        !WfControlPoll(&c->power, &c->board.power, WfInterfaceCsr,
                       WF_HOST_OWN, WF_HOST_OWN, 0, 0)) {
        // Before the first grant and any publication no device could
        // reference these addresses. Even a failed resample can unwind.
        WfReleaseMemory(&c->memory, 0, 1);
        return WfCycleHold(c);
    }
    c->grantPossible = 1;
    if (!b->grant(b->power.context, &c->memory)) return WfAbortGrant(c);
    if (!WfCyclePci(b, pci, 6)) return WfCycleHold(c);
    c->phase = WfPrepared;
    return 1;
}

// Enable, capture, DPC, waiter and close operations use the same interrupt
// lock. The passive stop routine can only start after work is excluded.
static inline int WfCycleEnable(WF_CYCLE *c)
{
    if (c->phase != WfPrepared) return 0;
    if (!WfLaunch(&c->irq, &c->memory.stage, &c->memory.rx, &c->board.start)) {
        c->phase = WfClosing;
        return 0;
    }
    c->phase = WfServing;
    return 1;
}

static inline int WfCycleInterrupt(WF_CYCLE *c, unsigned message)
{
    return c->phase == WfServing && WfCapture(&c->irq, message);
}

// A coalesced interrupt has no new work item. A worker already dequeued
// may overlap the next one, so a boolean would lose an outstanding user.
static inline void WfCycleQueued(WF_CYCLE *c, int enqueued)
{
    if (enqueued && c->phase == WfServing) ++c->queued;
}

static inline void WfCycleDpc(WF_CYCLE *c, WF_U64 elapsed)
{
    if (!c->queued) return;
    if (c->phase == WfServing) WfServiceBeforeDeadline(&c->irq, elapsed);
    --c->queued;
}

static inline int WfCycleJoin(WF_CYCLE *c)
{
    if (c->phase != WfServing || c->waiting) return 0;
    c->waiting = 1;
    return 1;
}

static inline WF_START_STATE WfCyclePoll(WF_CYCLE *c, WF_U64 elapsed, WF_ALIVE *result)
{
    memset(result, 0, sizeof(*result));
    if (!c->waiting) return WfCancelled;
    WF_START_STATE state = WfCancelled;
    if (c->phase == WfServing) {
        WfServiceBeforeDeadline(&c->irq, elapsed);
        state = c->irq.state;
        if (state == WfIdentified) *result = c->irq.identity;
    }
    if (state != WfStarting && state != WfPosted) c->waiting = 0;
    return state;
}

static inline void WfCycleClose(WF_CYCLE *c)
{
    if (c->phase != WfServing && c->phase != WfPrepared) return;
    c->phase = WfClosing;
    WfFinish(&c->irq, WfCancelled);
}

static inline int WfCycleTakeStop(WF_CYCLE *c)
{
    if (c->phase != WfClosing || c->queued || c->waiting) return 0;
    c->phase = WfDraining;
    return 1;
}

// Deadline expired. Seal the state under the interrupt lock, then call
// WfCycleRevoke outside it. Late workers may only clear their counts.
static inline int WfCycleAbandon(WF_CYCLE *c)
{
    if (c->phase != WfClosing || (!c->queued && !c->waiting)) return 0;
    c->phase = WfHeld;
    memset(&c->irq.identity, 0, sizeof(c->irq.identity));
    return 1;
}

// RFH_GEN_STATUS_AX210 bits 29..31: descriptor fetch, SRAM DMA, RXF DMA.
// Require RX configuration disabled and two consecutive idle observations
// before attempting controller stop. Neither sample alone permits release.
static inline int WfCycleRxIdle(const WF_BOARD *b)
{
    unsigned consecutive = 0;
    for (unsigned i = 0; i <= 20; ++i) {
        unsigned config, status;
        if (!b->rxStatus(b->power.context, &config, &status) ||
            config == ~0u || status == ~0u) return 0;
        if (!config && (status & 0xe0000000u) == 0xe0000000u) {
            if (++consecutive == 2) return 1;
        } else consecutive = 0;
        if (i < 20) b->power.delayUs(1000);
    }
    return 0;
}

// Serialized passive owner only, after WfCycleTakeStop. Never infer DMA
// safety from an interrupt, timeout, queue silence, or disconnect alone.
static inline int WfCycleShutdown(WF_CYCLE *c)
{
    if (c->phase == WfReleased) return 1;
    if (c->phase != WfDraining || c->queued || c->waiting) return 0;
    const WF_BOARD *b = &c->board;
    unsigned char pci[WF_PCI_BYTES];
    if (c->irq.state == WfRemoved || !WfCyclePci(b, pci, 6) ||
        !WfControlIdentity(&c->power, &b->power)) return WfCycleHold(c);

    unsigned owner;
    if (!WfControlRead(&c->power, &b->power, WfInterfaceCsr, &owner) ||
        (owner & (WF_HOST_OWN | WF_FOREIGN)) != WF_HOST_OWN ||
        !WfControlPoll(&c->power, &b->power, WfInterruptMask, ~0u, 0, 0, 0))
        return WfCycleHold(c);
    if (c->memory.stage.published) {
        int stop = b->stopRx(b->power.context);
        if (stop == WfStopTimedOut && b->emptyDomain && b->functionReset) {
            c->phase = WfHeld;
            if (WfCycleRevoke(c) && b->emptyDomain(b->power.context))
                c->phase = WfResetPending;
            return 0;
        }
        if (stop != WfStopSucceeded || !WfCycleRxIdle(b)) return WfCycleHold(c);
    }
    if (!WfStopMaster(&c->power, &b->power)) return WfCycleHold(c);
    // Do not retry a failed containment operation or reset after failure.
    if (!WfCycleRevoke(c)) {
        c->phase = WfHeld;
        return 0;
    }
    if (!WfCyclePci(b, pci, 2) || !WfControlIdentity(&c->power, &b->power) ||
        !WfResetStopped(&c->power, &b->power) || !WfCyclePci(b, pci, 2))
        return WfCycleHold(c);
    return WfCycleReleaseStopped(c);
}
