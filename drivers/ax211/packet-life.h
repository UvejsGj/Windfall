// Serialized passive PnP owner. Only the monotonic loss signal can race it.
// ReleaseHardware can follow any partial transition, including failed prepare.
#pragma once
#include "tx-ring.h"
#include "rx-ring.h"

// Each device has private packet storage. No caller-owned pointers survive.
// One extra slot lets a control reply follow a full window of receive pages.
#define WF_STREAM_DEPTH (WF_PACKET_WINDOW + 1u)
typedef struct {
    WF_PACKET_ID epoch, generation, rxTicket;
    unsigned char cd[32];
    unsigned phyAccepted, reserved;
} WF_STREAM_CONTEXT;

typedef struct {
    WF_STREAM_CONTEXT origin;
    WF_PACKET_ID issuedTx, issuedRx;
    unsigned offset, length, last, bound;
    // Only the serialized mapped consumer can set these. A confirmed
    // slot may already be reused when the provider reads the result.
    WF_TX_RESULT completion;
    WF_PACKET_ID completed;
    unsigned completedQueue, completedPosition;
} WF_STREAM_ITEM;

// Private completion descriptors for CPU snapshots. The 16 pending
// copies are independent of receive tickets consumed by decoded MPDUs.
#define WF_CAPTURE_DEPTH 16u
#define WF_CAPTURE_SLOTS 4096u
typedef struct {
    WF_PACKET_ID epoch, serial;
    WF_RX_POST td;
    unsigned char cd[32];
} WF_CAPTURE_OWNER;

typedef struct {
    WF_CAPTURE_OWNER owner;
    WF_PACKET_ID end;
    unsigned records;
} WF_CAPTURE_ENTRY;

typedef struct {
    WF_PACKET_ID taken, signalled, submitted;
    WF_CAPTURE_ENTRY entries[WF_CAPTURE_DEPTH];
} WF_CAPTURE_RING;

typedef struct {
    unsigned head, count, visible, pageHead, pages;
    WF_PACKET_ID consumed;
    WF_CAPTURE_RING capture;
    WF_STREAM_ITEM items[WF_STREAM_DEPTH];
    // A separate cursor prevents reuse of a partially consumed page
    // when the metadata ring wraps. At worst each item owns one page.
    unsigned char wire[WF_STREAM_DEPTH][WF_RX_COPY_BYTES];
} WF_STREAM;

typedef enum {
    WfStreamEmpty, WfStreamQueued, WfStreamFull, WfStreamClosed, WfStreamInvalid,
    WfStreamIgnored, WfStreamConfigured, WfStreamSent, WfStreamDropped,
    WfStreamAction, WfStreamData, WfStreamFiltered, WfStreamBadFrame
} WF_STREAM_RESULT;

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
    WF_PACKET_ID epoch, nextTx, expiredTxEpoch;
    unsigned pending;
    WF_QUEUE queue;
    WF_TX_RING *tx;
    WF_RX_RING *rx;
    WF_STREAM *stream;
    unsigned char sender[6], peer[6];
    WF_PACKET_ID stationEpoch;
    unsigned stationQueue;
} WF_LIFE;

static inline void WfLifeDrain(WF_LIFE *l)
{
    l->expiredTxEpoch = 0;
    if (l->stream) memset(l->stream, 0, sizeof(*l->stream));
    if (l->tx && l->queue.phase != WfQueueOff) memset(l->tx, 0, sizeof(*l->tx));
    if (l->rx && l->queue.phase != WfQueueOff) memset(l->rx, 0, sizeof(*l->rx));
    memset(&l->queue, 0, sizeof(l->queue));
    l->pending = 0;
    memset(l->sender, 0, sizeof(l->sender));
    memset(l->peer, 0, sizeof(l->peer));
    l->stationEpoch = 0;
    l->stationQueue = 0;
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

static inline WF_PACKET_ID WfLifeOpenPackets(WF_LIFE *l, const unsigned char sender[6],
                                             const unsigned char peer[6],
                                             unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan)
{
    static const unsigned char zero[6] = {0};
    if (!plan) return 0;
    memset(plan, 0, sizeof(*plan));
    if (!WfLifePacketReady(l) || !l->tx || !l->rx || l->queue.phase != WfQueueOff || l->epoch == ~0ULL ||
        !sender || (sender[0] & 1u) || !memcmp(sender, zero, 6) ||
        !peer || (peer[0] & 1u) || !memcmp(peer, zero, 6) || !memcmp(peer, sender, 6) ||
        !WfQueuePlan(channel, widthMHz, plan)) return 0;
    memcpy(l->sender, sender, 6);
    memcpy(l->peer, peer, 6);
    ++l->epoch;
    l->expiredTxEpoch = 0;
    l->queue.phase = WfQueueOpening;
    l->queue.requestIndex = (unsigned char)l->epoch;
    plan->request[2] = l->queue.requestIndex;
    l->queue.first = l->nextTx;
    if (WfLifePacketReady(l)) return l->epoch;
    memset(plan, 0, sizeof(*plan));
    return 0;
}

static inline int WfLifeBindStation(WF_LIFE *l, WF_PACKET_ID epoch, const unsigned char *body,
                                    size_t bytes, const WF_QUEUE_PLAN *plan)
{
    if (!WfLifePacketReady(l) || !epoch || l->epoch != epoch ||
        l->queue.phase != WfQueueOpening || l->stationEpoch) return 0;
    if (!WfStationMatches(l->peer, body, bytes, plan, l->queue.requestIndex)) {
        WfLifeDrain(l);
        return 0;
    }
    l->stationEpoch = epoch;
    return WfLifePacketReady(l);
}

static inline int WfLifeConfigure(WF_LIFE *l, WF_PACKET_ID epoch, int phyAccepted,
                                  const unsigned char *reply, size_t bytes)
{
    if (!WfLifePacketReady(l) || l->queue.phase != WfQueueOpening || epoch != l->epoch) return 0;
    // Unrelated, malformed and late records never acknowledge the request
    // or restart its watchdog. A matching refusal cancels the opening.
    if (!WfFwRecord(reply, bytes) || bytes != WF_FW_PREFIX + 8 ||
        reply[4] != 0x17 || reply[5] != 5 || reply[6] != l->queue.requestIndex || reply[7])
        return 0;
    if (l->stationEpoch != epoch || phyAccepted != 1 ||
        !WfQueueAccept(&l->queue, reply + WF_FW_PREFIX, bytes - WF_FW_PREFIX)) {
        WfLifeDrain(l);
        return 0;
    }
    l->stationQueue = l->queue.id;
    l->queue.waiting = 0;
    return WfLifePacketReady(l);
}

// Passive, caller-driven watchdog in monotonic milliseconds. No timer,
// reset or automatic resend. The budget is a simulator policy. The first
// observation starts the clock. Only actual progress restarts the budget.
#define WF_PACKET_WAIT_MS 5000u
static inline int WfLifePoll(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID nowMs)
{
    if (!WfLifePacketReady(l) || !epoch || l->epoch != epoch || !l->queue.phase) return 0;
    WF_QUEUE *q = &l->queue;
    if (nowMs < q->lastPoll) {
        WfLifeDrain(l);
        return 0;
    }
    q->lastPoll = nowMs;
    if (q->phase == WfQueueReady && !l->pending && !q->renewing) return 1;
    if (!q->waiting) {
        q->waiting = 1;
        q->waitingSince = nowMs;
    } else if (nowMs - q->waitingSince >= WF_PACKET_WAIT_MS) {
        // Preserve only a confirmed timeout on a handed-off command.
        // Both periodic polling and timed delivery use this same decision.
        int missingReply = q->phase == WfQueueReady && !q->renewing && l->pending > q->staged;
        WfLifeDrain(l);
        if (missingReply) l->expiredTxEpoch = epoch;
        return 0;
    }
    return 1;
}

static inline int WfLifeCurrent(WF_LIFE *l, WF_PACKET_ID epoch)
{
    if (!WfLifePacketReady(l) || l->queue.phase != WfQueueReady || !epoch || epoch != l->epoch)
        return 0;
    if (l->stationEpoch == epoch && l->stationQueue && l->stationQueue == l->queue.id &&
        l->queue.staged <= l->pending && l->pending <= WF_PACKET_WINDOW &&
        l->pending <= l->nextTx) return 1;
    WfLifeDrain(l);
    return 0;
}

// Filtering is identical for a real submission and the frame that asks
// for a queue change. Only the former may reserve a ticket or slot.
static inline WF_PACKET_KIND WfLifePlanTx(WF_LIFE *l, const unsigned char *frame,
                                          size_t length, unsigned channel)
{
    WF_TX_PLAN *plan = &l->tx->scratch;
    unsigned pos = WfQueuePosition(&l->queue, l->nextTx);
    WF_PACKET_KIND kind = WfPrepareAwdlTx(frame, length, l->sender, channel, pos & 255u, plan);
    // Multicast discovery shares the simulated link. Unicast belongs
    // only to the peer selected before queue setup.
    if ((kind == WfPacketData || kind == WfPacketAction) &&
        !(frame[4] & 1u) && memcmp(frame + 4, l->peer, 6)) {
        memset(plan, 0, sizeof(*plan));
        return WfPacketFiltered;
    }
    return kind;
}

static inline WF_PACKET_KIND WfLifeInspectTx(WF_LIFE *l, const unsigned char *frame,
                                             size_t length, unsigned channel)
{
    WF_PACKET_KIND kind = WfLifePlanTx(l, frame, length, channel);
    memset(&l->tx->scratch, 0, sizeof(l->tx->scratch));
    return kind;
}

// Prepare a private command without releasing it to the transport.
static inline WF_PACKET_KIND WfLifeStageTx(WF_LIFE *l, WF_PACKET_ID epoch,
                                           const unsigned char *frame, size_t length,
                                           unsigned channel, WF_PACKET_ID *ticket)
{
    if (ticket) *ticket = ~0ULL; // never issued, including on command zero
    if (!ticket) return WfPacketInvalid;
    if (!WfLifeCurrent(l, epoch) || l->nextTx == ~0ULL) return WfPacketClosed;
    if (l->queue.renewing || l->pending >= WF_PACKET_WINDOW) return WfPacketFull;
    WF_TX_PLAN *plan = &l->tx->scratch;
    WF_PACKET_KIND kind = WfLifePlanTx(l, frame, length, channel);
    if (kind == WfPacketData || kind == WfPacketAction) {
        plan->bytes[3] = (unsigned char)l->queue.id;
        if (!WfTxStage(l->tx, &l->queue, l->nextTx, plan) || !WfLifeCurrent(l, epoch)) {
            WfLifeDrain(l);
            memset(plan, 0, sizeof(*plan));
            return WfPacketClosed;
        }
        *ticket = l->nextTx++;
        ++l->pending;
        ++l->queue.staged;
        memset(plan, 0, sizeof(*plan));
    } else if (!WfLifeCurrent(l, epoch)) {
        return WfPacketClosed;
    }
    return kind;
}

#define WF_HANDOFF_LIMIT 8u
typedef enum {
    WfHandoffInvalid, WfHandoffClosed, WfHandoffStale, WfHandoffEmpty, WfHandoffReady
} WF_HANDOFF_RESULT;

// Caller supplies disjoint CPU arrays of 'capacity' elements. The expected
// first ticket makes a repeated request harmless, even across short-index
// wrap. No descriptor is released on a partially invalid batch.
static inline WF_HANDOFF_RESULT WfLifePublishTx(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                                const WF_PACKET_ID *nowMs,
                                                WF_TX_RECORD *records, WF_TX_PLAN *plans,
                                                unsigned capacity, unsigned *written)
{
    if (written) *written = 0;
    if (!written || !records || !plans || !capacity || capacity > WF_HANDOFF_LIMIT)
        return WfHandoffInvalid;
    memset(records, 0, sizeof(*records) * capacity);
    memset(plans, 0, sizeof(*plans) * capacity);
    if (!WfLifeCurrent(l, epoch)) return WfHandoffClosed;
    if (first != l->nextTx - l->queue.staged) return WfHandoffStale;
    if (!l->queue.staged) return WfHandoffEmpty;
    // Invalid, stale or empty requests do not own the current clock. For
    // a real batch, expire the previous wait before copying any commands.
    if (nowMs && !WfLifePoll(l, epoch, *nowMs)) return WfHandoffClosed;
    unsigned count = capacity < l->queue.staged ? capacity : l->queue.staged;
    for (unsigned i = 0; i < count; ++i) {
        if (!WfTxInspect(l->tx, &l->queue, first + i, &records[i], &plans[i])) goto fault;
        const unsigned char *mac = plans[i].bytes + WF_TX_PREFIX;
        unsigned pad = mac[0] == 0x88 ? 2u : 0u;
        unsigned bytes = WfTxGet16(records[i].count) + pad;
        WF_PACKET_KIND kind = WfClassifyAwdl(mac, bytes, pad, 0);
        if ((kind != WfPacketData && kind != WfPacketAction) ||
            memcmp(mac + 10, l->sender, 6) ||
            (!(mac[4] & 1u) && memcmp(mac + 4, l->peer, 6))) goto fault;
    }
    if (!WfLifeCurrent(l, epoch)) goto fault;
    // With no older command in flight, publication ends the local wait.
    // The untimed compatibility call starts a new budget at the next poll.
    if (l->pending == l->queue.staged) {
        l->queue.waiting = nowMs != NULL;
        l->queue.waitingSince = nowMs ? *nowMs : 0;
    }
    l->queue.staged -= count;
    *written = count;
    return WfHandoffReady;
fault:
    memset(records, 0, sizeof(*records) * capacity);
    memset(plans, 0, sizeof(*plans) * capacity);
    WfLifeDrain(l);
    return WfHandoffClosed;
}

static inline WF_HANDOFF_RESULT WfLifeHandoff(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                              WF_TX_RECORD *records, WF_TX_PLAN *plans,
                                              unsigned capacity, unsigned *written)
{
    return WfLifePublishTx(l, epoch, first, NULL, records, plans, capacity, written);
}

static inline WF_HANDOFF_RESULT WfLifeHandoffAt(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                                WF_PACKET_ID nowMs, WF_TX_RECORD *records,
                                                WF_TX_PLAN *plans, unsigned capacity, unsigned *written)
{
    return WfLifePublishTx(l, epoch, first, &nowMs, records, plans, capacity, written);
}

// Single immediate handoff. Never overtake staged work. The optional
// clock is sampled once by the owner and covers both stage and publish.
static inline WF_PACKET_KIND WfLifeTxOne(WF_LIFE *l, WF_PACKET_ID epoch,
                                         const WF_PACKET_ID *nowMs,
                                         const unsigned char *frame, size_t length, unsigned channel,
                                         WF_PACKET_ID *ticket, WF_TX_PLAN *plan, WF_TX_RECORD *record)
{
    if (ticket) *ticket = ~0ULL;
    if (plan) memset(plan, 0, sizeof(*plan));
    if (record) memset(record, 0, sizeof(*record));
    if (!ticket || !plan || !record) return WfPacketInvalid;
    if (!l) return WfPacketClosed;
    if (nowMs && (!WfLifeCurrent(l, epoch) || !WfLifePoll(l, epoch, *nowMs))) return WfPacketClosed;
    if (l->queue.staged && epoch == l->epoch && WfLifeCurrent(l, epoch)) return WfPacketFull;
    WF_PACKET_KIND kind = WfLifeStageTx(l, epoch, frame, length, channel, ticket);
    if (kind == WfPacketData || kind == WfPacketAction) {
        unsigned written;
        if (WfLifePublishTx(l, epoch, *ticket, nowMs, record, plan, 1, &written) != WfHandoffReady) {
            if (l->queue.phase != WfQueueOff) WfLifeDrain(l);
            *ticket = ~0ULL;
            return WfPacketClosed;
        }
    }
    return kind;
}

static inline WF_PACKET_KIND WfLifeTx(WF_LIFE *l, WF_PACKET_ID epoch,
                                      const unsigned char *frame, size_t length,
                                      unsigned channel, WF_PACKET_ID *ticket, WF_TX_PLAN *plan)
{
    WF_TX_RECORD record;
    return WfLifeTxOne(l, epoch, NULL, frame, length, channel, ticket, plan, &record);
}

// The transport preserves the session and the 64K submission generation
// at issue time. The device's short sequence alone repeats after 256 TXs,
// and even the scheduler SSN repeats after 65536. Resolve the full ticket
// from the owned slot, never from a caller-supplied completion number.
static inline WF_TX_RESULT WfLifeComplete(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID generation,
                                          const unsigned char *reply, size_t bytes,
                                          WF_PACKET_ID *resolved)
{
    if (!resolved) return WfTxRejected;
    *resolved = ~0ULL;
    if (!WfLifeCurrent(l, epoch) || l->pending == l->queue.staged || !WfFwRecord(reply, bytes) ||
        bytes != WF_FW_PREFIX + WF_TX_RESPONSE_BYTES || reply[4] != 0x1c ||
        reply[5] || reply[7] != l->queue.id)
        return WfTxRejected;
    unsigned slot = WfTxSlot(reply[6]);
    WF_PACKET_ID ticket = l->tx->owner[slot];
    if (!l->tx->used[slot] || ticket != l->nextTx - l->pending ||
        (ticket >> 16) != generation || ticket < l->queue.first ||
        (WfQueuePosition(&l->queue, ticket) & 255u) != reply[6])
        return WfTxRejected;
    WF_TX_RESULT result = WfQueueResult(&l->queue, ticket, reply + WF_FW_PREFIX, bytes - WF_FW_PREFIX);
    if (result == WfTxRejected) return WfTxRejected;
    if (!WfTxInspect(l->tx, &l->queue, ticket, NULL, NULL) || !WfLifeCurrent(l, epoch)) {
        WfLifeDrain(l);
        return WfTxRejected;
    }
    WfTxClear(l->tx, WfTxSlot(WfQueuePosition(&l->queue, ticket)));
    --l->pending;
    l->queue.waiting = 0;
    *resolved = ticket;
    return result;
}

// A refill request identifies the first unused full ticket. Return at
// most the available space. A repeated request must not claim more slots.
static inline WF_PACKET_KIND WfLifeRefill(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                          WF_RX_POST *posts, unsigned capacity, unsigned *written)
{
    if (written) *written = 0;
    if (!posts || !written || !capacity || capacity > WF_REFILL_LIMIT) return WfPacketInvalid;
    memset(posts, 0, sizeof(*posts) * capacity);
    if (!WfLifeCurrent(l, epoch)) return WfPacketClosed;
    WF_RX_RING *ring = l->rx;
    if (first != ring->next) return WfPacketStale;
    if (ring->pending > WF_PACKET_WINDOW || ring->pending > ring->next) goto fault;
    if (ring->pending == WF_PACKET_WINDOW) return WfPacketFull;
    unsigned count = WF_PACKET_WINDOW - ring->pending;
    if (count > capacity) count = capacity;
    if (first > ~0ULL - count) goto fault;
    for (unsigned i = 0; i < count; ++i) {
        WF_PACKET_ID ticket;
        if (WfRxReserve(ring, &ticket, &posts[i]) != WfPacketPosted || ticket != first + i)
            goto fault;
    }
    if (!WfLifeCurrent(l, epoch)) goto fault;
    *written = count;
    return WfPacketPosted;
fault:
    memset(posts, 0, sizeof(*posts) * capacity);
    WfLifeDrain(l);
    return WfPacketClosed;
}

static inline WF_PACKET_KIND WfLifePostRx(WF_LIFE *l, WF_PACKET_ID epoch,
                                          WF_PACKET_ID *ticket, WF_RX_POST *post)
{
    if (ticket) *ticket = ~0ULL;
    if (post) memset(post, 0, sizeof(*post));
    if (!ticket || !post) return WfPacketInvalid;
    WF_PACKET_ID first = l && l->rx ? l->rx->next : 0;
    unsigned written;
    WF_PACKET_KIND kind = WfLifeRefill(l, epoch, first, post, 1, &written);
    if (kind == WfPacketPosted) *ticket = first;
    return kind;
}

static inline WF_PACKET_KIND WfLifeRx(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID ticket,
                                      const unsigned char *cd, size_t cdBytes,
                                      const unsigned char *wire, size_t bytes, WF_PACKET *out)
{
    if (!out) return WfPacketInvalid;
    memset(out, 0, sizeof(*out));
    if (!WfLifeCurrent(l, epoch)) return WfPacketClosed;
    WF_PACKET_KIND kind = WfRxConsume(l->rx, ticket, cd, cdBytes, wire, bytes, out);
    if (kind == WfPacketClosed || !WfLifeCurrent(l, epoch)) {
        WfLifeDrain(l);
        memset(out, 0, sizeof(*out));
        return WfPacketClosed;
    }
    if ((kind == WfPacketData || kind == WfPacketAction) &&
        (memcmp(out->payload + 10, l->peer, 6) ||
         (!(out->payload[4] & 1u) && memcmp(out->payload + 4, l->sender, 6)))) {
        // A valid completion already returned the receive credit. Discard
        // unrelated traffic without closing the session or exposing bytes.
        memset(out, 0, sizeof(*out));
        return WfPacketFiltered;
    }
    return kind;
}
