// Serialized passive PnP owner. Only the monotonic loss signal can race it.
// ReleaseHardware can follow any partial transition, including failed prepare.
#pragma once
#include "transmit.h"

// All buffers belong to the synchronous caller. The driver retains only the
// sender and the in-order window of command numbers, never a packet pointer.
#define WF_PACKET_WINDOW 128u
typedef unsigned long long WF_PACKET_ID;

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
    WF_PACKET_ID epoch, nextTx;
    unsigned pending, packetsOpen;
    unsigned char sender[6];
} WF_LIFE;

static inline void WfLifeDrain(WF_LIFE *l)
{
    l->packetsOpen = 0;
    l->pending = 0;
    memset(l->sender, 0, sizeof(l->sender));
    // Never rewind epoch or nextTx across a restart of this owner.
}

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
    WfLifeDrain(l);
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
    WfLifeDrain(l);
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
    WfLifeDrain(l);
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

// A successful startup only permits processing software-owned copies.
// This gate never grants DMA, selects a channel or sets radioReady.
static inline int WfLifePacketReady(WF_LIFE *l)
{
    if (!l || !l->binding || !l->session || l->phase != WfLifeReady) return 0;
    if (!l->ops->lost(l->owner)) return 1;
    WfLifeDrain(l);
    return 0;
}

static inline WF_PACKET_ID WfLifeOpenPackets(WF_LIFE *l, const unsigned char sender[6])
{
    static const unsigned char zero[6] = {0};
    if (!WfLifePacketReady(l) || l->packetsOpen || l->epoch == ~0ULL ||
        !sender || (sender[0] & 1u) || !memcmp(sender, zero, 6)) return 0;
    memcpy(l->sender, sender, 6);
    ++l->epoch;
    l->packetsOpen = 1;
    return WfLifePacketReady(l) ? l->epoch : 0;
}

static inline int WfLifeCurrent(WF_LIFE *l, WF_PACKET_ID epoch)
{
    return WfLifePacketReady(l) && l->packetsOpen && epoch && epoch == l->epoch;
}

static inline WF_PACKET_KIND WfLifeTx(WF_LIFE *l, WF_PACKET_ID epoch,
                                      const unsigned char *frame, size_t length,
                                      unsigned channel, WF_PACKET_ID *ticket, WF_TX_PLAN *plan)
{
    if (ticket) *ticket = ~0ULL; // never issued, including on command zero
    if (plan) memset(plan, 0, sizeof(*plan));
    if (!ticket || !plan) return WfPacketInvalid;
    if (!WfLifeCurrent(l, epoch) || l->nextTx == ~0ULL) return WfPacketClosed;
    if (l->pending >= WF_PACKET_WINDOW) return WfPacketFull;
    WF_PACKET_KIND kind = WfPrepareAwdlTx(frame, length, l->sender, channel,
                                         (unsigned)(l->nextTx & 255u), plan);
    if (!WfLifeCurrent(l, epoch)) {
        memset(plan, 0, sizeof(*plan));
        return WfPacketClosed;
    }
    if (kind == WfPacketData || kind == WfPacketAction) {
        *ticket = l->nextTx++;
        ++l->pending;
    }
    return kind;
}

// Retirement releases one credit whether the transport delivered or dropped
// the frame. The caller keeps the delivery result separate from this check.
static inline int WfLifeRetire(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID ticket)
{
    if (!WfLifeCurrent(l, epoch) || !l->pending || ticket != l->nextTx - l->pending) return 0;
    --l->pending;
    return WfLifeCurrent(l, epoch);
}

static inline WF_PACKET_KIND WfLifeRx(WF_LIFE *l, WF_PACKET_ID epoch,
                                      const unsigned char *wire, size_t bytes, WF_PACKET *out)
{
    if (!out) return WfPacketInvalid;
    if (WfLifeCurrent(l, epoch)) {
        WF_PACKET_KIND kind = WfDecodeAwdlRx(wire, bytes, out);
        if (WfLifeCurrent(l, epoch)) return kind;
    }
    memset(out, 0, sizeof(*out));
    return WfPacketClosed;
}
