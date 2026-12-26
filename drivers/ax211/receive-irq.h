// Queue zero after ALIVE and calibration. Only the interrupt lock owner
// touches this state. No pageable packet storage or wait under that lock.
#pragma once
#include "startup-irq.h"

#define WF_RUNTIME_RX (WF_CAUSE_RX | 8u) // FH_RX and SW_RX
#define WF_RUNTIME_STOP (WF_CAUSE_FATAL | WF_CAUSE_ALIVE)
#define WF_RUNTIME_MASK (WF_RUNTIME_RX | WF_RUNTIME_STOP)
#define WF_RX_BUDGET 16u

typedef enum { WfRxArm, WfRxBegin, WfRxEnd, WfRxPause, WfRxStop, WfRxCheck } WF_RX_OP;
typedef enum { WfRxFailed, WfRxIdle, WfRxMore, WfRxLag } WF_RX_EVENT;
typedef struct {
    WF_RX_OP op;
    const WF_RX *owner;
    WF_U64 epoch, taken, posted, published;
} WF_RX_STEP;
typedef struct {
    WF_U64 epoch, taken, published;
    unsigned active, fatal, pending, masked, servicing;
} WF_RX_RUNTIME;

// Losing ownership is terminal for this boot, including later attempts to
// mask the vector. Do not write even an acknowledgement on another owner's BAR.
static inline int WfRxOwned(WF_IRQ *q)
{
    unsigned v;
    if (q->state != WfIdentified || !WfRead(q, WfBootCtrl, &v)) return 0;
    if ((v & (WF_HOST_OWN | WF_FOREIGN)) == WF_HOST_OWN) return 1;
    q->state = WfRemoved;
    return 0;
}

static inline int WfRxMask(WF_RX_RUNTIME *r, WF_IRQ *q)
{
    if (r->masked) return 1;
    if (!WfWrite(q, WfMask, 0)) return 0;
    r->masked = 1;
    return 1;
}

static inline void WfRxDisarm(WF_RX_RUNTIME *r, WF_IRQ *q)
{
    if (r->active && !r->masked && (!WfRxOwned(q) || !WfRxMask(r, q))) r->fatal = 1;
    r->active = r->servicing = r->pending = 0;
}

// Return 1 for an owned interrupt, 0 for an unrelated cause, -1 for
// inaccessible hardware. A failed read requires cleanup but cannot
// establish that this device asserted a shared interrupt.
static inline int WfRxCapture(WF_RX_RUNTIME *r, WF_IRQ *q, unsigned message)
{
    unsigned cause;
    if (!r->active || r->fatal || message) return 0;
    if (!WfRead(q, WfCause, &cause)) {
        r->fatal = 1;
        return -1;
    }
    cause &= WF_RUNTIME_MASK;
    if (!cause) return 0;
    if (!WfRxOwned(q)) {
        r->fatal = 1;
        return -1;
    }
    if (!WfRxMask(r, q) || !WfWrite(q, WfCause, cause) ||
        ((cause & WF_RUNTIME_RX) && !WfWrite(q, WfFlow, 0x40030000u))) r->fatal = 1;
    if (cause & WF_RUNTIME_STOP) r->fatal = 1;
    r->pending |= cause;
    return 1;
}

// The passive owner passes a small stack snapshot. The only allowed
// producer advances cover fully validated groups within the original
// window. Keep the unwrapped counters private across the 4096 -> 0 edge.
static inline WF_RX_EVENT WfRxTransition(WF_RX_RUNTIME *r, WF_IRQ *q, const WF_RX_STEP *s)
{
    if (s->op == WfRxCheck)
        return r->active && !r->fatal && s->epoch == r->epoch ? WfRxIdle : WfRxFailed;
    if (s->op == WfRxStop) {
        WfRxDisarm(r, q);
        return r->fatal ? WfRxFailed : WfRxIdle;
    }
    if (r->fatal || !s->epoch || !s->owner || s->owner != q->rx || !WfRxOwned(q)) goto fail;
    if (s->op == WfRxArm) {
        if (r->active || r->epoch || !s->taken || s->taken > WF_RX_SEED ||
            s->published != WF_RX_SEED) goto fail;
        r->epoch = s->epoch;
        r->active = 1;
        r->published = WF_RX_SEED;
        r->taken = s->taken;
    }
    if (!r->active || s->epoch != r->epoch || s->published != r->published ||
        s->taken < r->taken || s->taken > r->published || s->posted < s->taken ||
        s->posted - s->taken != WF_RX_SEED || s->taken - r->taken > WF_RX_BUDGET ||
        !WfRxMask(r, q)) goto fail;
    WfRxCapture(r, q, 0);
    if (r->fatal) goto fail;
    if (s->op == WfRxArm) r->pending = 0; // polled startup already consumed its replies
    if (s->op == WfRxBegin) {
        if (r->servicing || s->taken != r->taken) goto fail;
        r->servicing = 1;
        unsigned pending = r->pending;
        r->pending = 0;
        return pending ? WfRxMore : WfRxIdle;
    }
    if (s->op != WfRxArm && (!r->servicing || (s->op != WfRxEnd && s->op != WfRxPause)))
        goto fail;
    r->servicing = 0;
    r->taken = s->taken;
    WF_U64 next = s->posted & ~7ULL;
    if (next < r->published || next - r->published > WF_RX_SEED) goto fail;
    if (next != r->published) {
        unsigned before = *(const volatile unsigned short *)q->rx->cpu[WfHeads];
        if (before >= WF_RX_SLOTS ||
            (before + WF_RX_SLOTS - (unsigned)(s->taken % WF_RX_SLOTS)) % WF_RX_SLOTS >
            r->published - s->taken) goto fail;
        q->io.fence(q->io.context);
        if (!WfWrite(q, WfRxProducer, (unsigned)(next % WF_RX_SLOTS))) goto fail;
        r->published = next;
    }
    // Leave fatal/restart reporting enabled while the consumer is full.
    // Recheck both cause and head after unmasking, including lost edges.
    if (!WfWrite(q, WfMask, s->op == WfRxPause ? WF_RUNTIME_STOP : WF_RUNTIME_MASK)) goto fail;
    r->masked = 0;
    WfRxCapture(r, q, 0);
    if (r->fatal) goto fail;
    if (s->op == WfRxPause) {
        if (r->masked && !WfWrite(q, WfMask, WF_RUNTIME_STOP)) goto fail;
        r->masked = 0;
        return WfRxIdle;
    }
    unsigned head = *(const volatile unsigned short *)q->rx->cpu[WfHeads];
    q->io.fence(q->io.context);
    unsigned ahead = (head + WF_RX_SLOTS - (unsigned)(s->taken % WF_RX_SLOTS)) % WF_RX_SLOTS;
    if (head >= WF_RX_SLOTS || ahead > r->published - s->taken) goto fail;
    if (ahead) {
        if (!WfRxMask(r, q)) goto fail;
        return WfRxMore;
    }
    return r->pending ? WfRxLag : WfRxIdle;
fail:
    r->fatal = 1;
    WfRxDisarm(r, q);
    return WfRxFailed;
}
