// One startup per interrupt object. All state transitions are serialized
// by the interrupt lock. This module provides no physical register backend.
#pragma once
#include "startup.h"
#include "controller.h"

// A single MSI-X descriptor can look like a single MSI. Require the
// owning driver to establish the PCI mode separately. Never infer MSI.
typedef enum { WfUnknownMode, WfIntx, WfOneMsi } WF_VECTOR_MODE;
static inline int WfVectorAllowed(WF_VECTOR_MODE mode, int rawMessage,
                                  int translatedMessage, unsigned messages)
{
    if (mode == WfIntx) return !rawMessage && !translatedMessage && !messages;
    return mode == WfOneMsi && rawMessage && translatedMessage && messages == 1;
}

#define WF_CAUSE_ALIVE 0x00000001u
#define WF_CAUSE_RX    0x80000000u
#define WF_CAUSE_FATAL 0x220000c0u // hardware/software fault, RF or thermal kill
#define WF_START_MASK (WF_CAUSE_ALIVE | WF_CAUSE_RX | WF_CAUSE_FATAL)
enum { WfBootCtrl = 0, WfCause = 8, WfMask = 12, WfFlow = 16,
       WfContextAddr = 0x118, WfLoaderAddr = 0x120, WfLoaderSize = 0x128,
       WfRxProducer = 0x1c80 };

// Nonblocking, resident operations only. A failed access is terminal.
// The fence orders coherent buffers against status reads and doorbells.
typedef struct {
    void *context;
    int (*read)(void *, unsigned offset, unsigned *value);
    int (*write)(void *, unsigned offset, unsigned value);
    void (*fence)(void *);
} WF_START_IO;

typedef enum { WfCold, WfStarting, WfPosted, WfIdentified, WfFault,
               WfExpired, WfRemoved, WfCancelled } WF_START_STATE;
typedef struct {
    WF_START_IO io;
    WF_RX *rx;
    WF_START_STATE state;
    unsigned pending;
    WF_ALIVE identity;
} WF_IRQ;

static inline int WfRunning(const WF_IRQ *q)
{
    return q->state == WfStarting || q->state == WfPosted;
}

static inline int WfWrite(WF_IRQ *q, unsigned offset, unsigned value)
{
    if (q->state == WfRemoved) return 0;
    if (q->io.write(q->io.context, offset, value)) return 1;
    q->state = WfRemoved;
    q->pending = 0;
    return 0;
}

static inline int WfRead(WF_IRQ *q, unsigned offset, unsigned *value)
{
    if (q->state == WfRemoved) return 0;
    if (q->io.read(q->io.context, offset, value) && *value != 0xffffffffu &&
        (*value & ~15u) != 0xa5a5a5a0u && (*value & ~15u) != 0x5a5a5a50u) return 1;
    q->state = WfRemoved;
    q->pending = 0;
    return 0;
}

static inline void WfFinish(WF_IRQ *q, WF_START_STATE state)
{
    if (!WfRunning(q)) return;
    q->pending = 0;
    if (WfWrite(q, WfMask, 0)) q->state = state;
}

static inline int WfAddress(WF_IRQ *q, unsigned offset, WF_U64 address)
{
    return WfWrite(q, offset, (unsigned)address) &&
           WfWrite(q, offset + 4, (unsigned)(address >> 32));
}

// Caller owns a reset, powered, quiescent target. No callback may recycle
// allocations once a base address could have become visible to the device.
static inline int WfLaunch(WF_IRQ *q, WF_STAGE *s, WF_RX *rx, const WF_START_IO *io)
{
    unsigned rev, rf, ctrl, cause;
    if (!q || q->state != WfCold || !s || !s->ready || s->published ||
        !rx || s->owner != rx || rx->count != WfRxBlockCount || rx->prepared != WF_RX_SEED ||
        rx->aliveSeen || !io || !io->read || !io->write || !io->fence) return 0;
    q->io = *io;
    q->rx = rx;
    if (!WfRead(q, WF_HW_REV, &rev) || !WfRead(q, WF_HW_RF_ID, &rf) ||
        !WfRead(q, WfBootCtrl, &ctrl) || !WfRead(q, WfCause, &cause)) return 0;
    if (rev != s->rev || rf != s->rf ||
        (ctrl & (WF_HOST_OWN | WF_FOREIGN | WF_BOOT_BITS)) != WF_HOST_OWN ||
        (cause & WF_START_MASK)) {
        q->state = WfFault;
        return 0;
    }
    if (!WfWrite(q, WfMask, 0)) return 0;
    q->state = WfStarting;
    s->published = 1;
    io->fence(io->context);
    if (!WfAddress(q, WfContextAddr, s->block[WfContextV2].logical) ||
        !WfAddress(q, WfLoaderAddr, s->block[WfLoader].logical) ||
        !WfWrite(q, WfLoaderSize, WF_IML_BYTES) ||
        !WfWrite(q, WfMask, WF_START_MASK)) return 0;
    io->fence(io->context);
    return WfWrite(q, WfBootCtrl, ctrl | 2u);
}

// ISR: don't claim someone else's vector. Mask before acknowledging only
// owned causes. Preserve all outstanding bits until deferred service.
static inline int WfCapture(WF_IRQ *q, unsigned message)
{
    unsigned cause;
    if (message || !WfRunning(q) || !WfRead(q, WfCause, &cause)) return 0;
    cause &= WF_START_MASK;
    if (!cause) return 0;
    if (!WfWrite(q, WfMask, 0) || !WfWrite(q, WfCause, cause)) return 1;
    if ((cause & WF_CAUSE_RX) && !WfWrite(q, WfFlow, 0x40030000u)) return 1;
    q->pending |= cause;
    return 1;
}

// DPC: only a single, unfragmented completion for queue zero is accepted.
// No allocation, looping over the ring, firmware execution or freeing here.
static inline void WfService(WF_IRQ *q)
{
    if (!WfRunning(q) || !q->pending) return;
    unsigned cause = q->pending;
    q->pending = 0;
    if (cause & WF_CAUSE_FATAL) {
        WfFinish(q, WfFault);
        return;
    }
    if (q->state == WfStarting && (cause & WF_CAUSE_ALIVE)) {
        q->io.fence(q->io.context);
        if (!WfWrite(q, WfRxProducer, q->rx->prepared)) return;
        q->state = WfPosted;
    }
    if (cause & WF_CAUSE_RX) {
        if (q->state != WfPosted) {
            WfFinish(q, WfFault);
            return;
        }
        const volatile unsigned short *head = (const volatile unsigned short *)q->rx->cpu[WfHeads];
        unsigned done = *head;
        q->io.fence(q->io.context);
        if (done) {
            WF_ALIVE alive;
            if (done != 1 || !WfRxTakeAlive(q->rx, 0, WF_ALIVE_VERSION, &alive)) {
                WfFinish(q, WfFault);
                return;
            }
            WfFinish(q, WfIdentified);
            if (q->state == WfIdentified) q->identity = alive;
            return;
        }
        // Status can lag an RX interrupt. Allow a bounded recheck by
        // the passive waiter even if the device never interrupts again.
        q->pending = WF_CAUSE_RX;
    }
    WfWrite(q, WfMask, WF_START_MASK);
}

// Use the same two-second budget for DPCs and passive retries, measured
// in Windows interrupt-time ticks (100 ns) from enable.
static inline void WfServiceBeforeDeadline(WF_IRQ *q, WF_U64 elapsed)
{
    if (elapsed >= 20000000ULL) WfFinish(q, WfExpired);
    else WfService(q);
}
