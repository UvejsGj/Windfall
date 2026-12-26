// Offline scheduler handoff. Caller owns the passive packet lock except
// while the provider executes a command. No hardware access in this file.
#pragma once
#include "packet-transport.h"

typedef enum { WfRenewNone, WfRenewRemove, WfRenewAdd } WF_RENEW_OP;
typedef enum { WfRenewIdle, WfRenewBusy, WfRenewIssue, WfRenewDone, WfRenewFailed } WF_RENEW_STATE;

// Metadata stays with the original request. The control queue's short
// index alone is not evidence that the previous DMA owner stopped.
typedef struct {
    WF_PACKET_ID scheduler, epoch, boundary;
    unsigned operation, previous, position, index;
} WF_RENEW_ID;

typedef struct {
    WF_RENEW_ID owner;
    unsigned char header[8], body[36];
} WF_RENEW_COMMAND;

typedef struct {
    WF_RENEW_ID owner;
    // REMOVE needs a successful stop plus the provider's independent,
    // unwrapped producer and consumer cursors and a DMA retirement fence.
    WF_PACKET_ID producer, consumer;
    unsigned stopped, fenced;
    // ADD needs a frozen scheduler response v2 including its short header.
    unsigned bytes;
    unsigned char response[16];
} WF_RENEW_REPLY;

static inline int WfRenewEnable(WF_PACKET_PORT *p, WF_LIFE *l, WF_PACKET_ID scheduler)
{
    if (!scheduler || p->scheduler || p->queueMask || !p->rx || !WfLifeCurrent(l, p->epoch) ||
        !l->queue.id || l->queue.id > 31 || l->queue.renewing || l->pending || p->held ||
        p->firstTx != p->endTx || p->endTx != l->nextTx || l->nextTx != l->queue.first ||
        p->automatic != p->duplex) return 0;
    p->scheduler = scheduler;
    p->baseTx = l->nextTx;
    p->queueMask = 1u << l->queue.id;
    p->staged = l->queue.initial;
    return WfDataQueueIdentity(p, l);
}

static inline int WfRenewDue(const WF_PACKET_PORT *p, const WF_LIFE *l)
{
    return p->scheduler && p->endTx - l->queue.first == WF_QUEUE_SPAN;
}

static inline WF_RENEW_STATE WfRenewAbort(WF_LIFE *l)
{
    WfLifeDrain(l);
    return WfRenewFailed;
}

// Rebuild instead of trusting a copied IOVA or a caller-provided plan.
static inline int WfRenewLayout(const WF_PACKET_PORT *p, WF_QUEUE_PLAN *plan)
{
    if (!WfQueuePlan(6, 20, plan)) return 0;
    WF_U64 base = WfDmaAddress(WfRxBlockCount + WfDataTables);
    WfStore64(plan->add + 20, base);
    WfStore64(plan->add + 28, base + WF_RX_PAGE);
    return !memcmp(p->add, plan->add, sizeof(p->add));
}

static inline int WfRenewZero(const unsigned char *p, size_t length)
{
    for (size_t i = 0; i < length; ++i)
        if (p[i]) return 0;
    return 1;
}

static inline int WfRenewDrained(WF_PACKET_PORT *p, WF_LIFE *l)
{
    const WF_QUEUE *q = &l->queue;
    if (!WfRenewDue(p, l) || !p->rx || !WfDataQueueIdentity(p, l) ||
        p->firstTx != p->endTx || p->endTx != l->nextTx || l->pending || q->staged ||
        (!WfDataMayRecycle(p) && p->queueMask == 0xfffffffeu)) return 0;
    p->fence(p->ctx);
    for (unsigned i = 0; i < WF_PACKET_WINDOW; ++i)
        if (p->ticket[i] != ~0ULL || p->earliest[i] || l->tx->used[i] || l->tx->owner[i] ||
            !WfRenewZero(WfDataBytes(p, i), WF_TX_STRIDE - WF_TX_OFFSET))
            return 0;
    // The whole table is private to this queue and was zeroed on open.
    // A mismatch is an ownership fault, never a reason to clear it here.
    return WfRenewZero(p->tables, WF_DATA_TABLE_BYTES);
}

// Start only when a caller needs another send. Nothing consumes or
// retains that frame. RX and already confirmed outcomes remain available.
static inline WF_RENEW_STATE WfRenewBegin(WF_PACKET_PORT *p, WF_LIFE *l,
                                          WF_PACKET_ID epoch, WF_PACKET_ID now)
{
    if (epoch != p->epoch || !WfLifeCurrent(l, epoch)) return WfRenewFailed;
    if (!WfRenewDue(p, l)) return WfRenewIdle;
    if (!WfLifePoll(l, epoch, now)) return WfRenewFailed;
    if (l->queue.renewing || l->pending || p->held) return WfRenewBusy;
    if (!WfDataHead(p)) return WfRenewAbort(l);
    if (p->observed != p->taken || l->stream->capture.submitted != l->stream->capture.taken)
        return WfRenewBusy;
    if (!WfRenewDrained(p, l) || l->queue.waiting || l->nextTx == ~0ULL)
        return WfRenewAbort(l);
    // Both steps must finish within one deadline. Expiry during renewal
    // is never a lost file-transfer acknowledgment.
    l->queue.renewing = WfRenewRemove;
    return WfLifePoll(l, epoch, now) ? WfRenewIssue : WfRenewFailed;
}

static inline int WfRenewCommand(WF_PACKET_PORT *p, WF_LIFE *l, WF_RENEW_COMMAND *out)
{
    WF_QUEUE_PLAN plan;
    WF_QUEUE *q = &l->queue;
    memset(out, 0, sizeof(*out));
    if (!WfLifeCurrent(l, p->epoch) || !q->waiting ||
        (q->renewing != WfRenewRemove && q->renewing != WfRenewAdd) ||
        !WfRenewDrained(p, l) || !WfRenewLayout(p, &plan)) return 0;
    WF_RENEW_ID *id = &out->owner;
    id->scheduler = p->scheduler;
    id->epoch = p->epoch;
    id->boundary = p->endTx;
    id->previous = q->id;
    id->position = p->staged;
    id->operation = q->renewing;
    id->index = (q->requestIndex + q->renewing) & 255u;
    memcpy(out->header, plan.request, sizeof(out->header));
    out->header[2] = (unsigned char)id->index;
    if (q->renewing == WfRenewRemove) {
        // v3 REMOVE selects the synthetic station mask and TID 0.
        // The remaining union bytes, including both addresses, stay zero.
        out->body[0] = 1;
        out->body[4] = plan.add[4];
    } else memcpy(out->body, plan.add, sizeof(out->body));
    return 1;
}

// Validate the normalized provider envelope against the command rebuilt
// from the locked mapping. Never mutate the live queue during validation.
static inline int WfRenewProof(const WF_RENEW_COMMAND *expected,
    const WF_RENEW_COMMAND *issued, const WF_RENEW_REPLY *reply, WF_QUEUE *next)
{
    const WF_RENEW_ID *id = &expected->owner;
    if (!issued || !reply || memcmp(id, &issued->owner, sizeof(*id)) ||
        memcmp(expected->header, issued->header, sizeof(expected->header)) ||
        memcmp(expected->body, issued->body, sizeof(expected->body)) ||
        memcmp(&reply->owner, id, sizeof(*id))) return 0;
    if (id->operation == WfRenewRemove)
        return reply->producer == id->boundary && reply->consumer == id->boundary &&
               reply->stopped == 1 && reply->fenced == 1 && !reply->bytes &&
               WfRenewZero(reply->response, sizeof(reply->response));
    const unsigned char *r = reply->response;
    // This provider returns a canonical 16-byte control record. General
    // RX flags accepted on the data path do not belong in this envelope.
    if (id->operation != WfRenewAdd || !next || reply->stopped || reply->fenced ||
        reply->producer || reply->consumer || reply->bytes != sizeof(reply->response) ||
        WfDword(r) != 12 || !WfFwRecord(r, reply->bytes) ||
        memcmp(r + 4, expected->header, 4) || r[8] == id->previous) return 0;
    memset(next, 0, sizeof(*next));
    next->phase = WfQueueOpening;
    next->first = id->boundary;
    next->requestIndex = expected->header[2];
    return WfQueueAccept(next, r + 8, 8);
}

// A provider failure is terminal. The PnP shutdown path remains responsible
// for the mappings, including after REMOVE succeeded and ADD then failed.
static inline WF_RENEW_STATE WfRenewAccept(WF_PACKET_PORT *p, WF_LIFE *l,
    const WF_RENEW_COMMAND *issued, const WF_RENEW_REPLY *reply, WF_PACKET_ID now)
{
    if (!issued || !p->scheduler || issued->owner.scheduler != p->scheduler ||
        issued->owner.epoch != p->epoch || !WfLifeCurrent(l, p->epoch) ||
        !l->queue.renewing || !WfLifePoll(l, p->epoch, now)) return WfRenewFailed;
    WF_RENEW_COMMAND expected;
    WF_QUEUE next = {0};
    if (!WfRenewCommand(p, l, &expected) || !WfRenewProof(&expected, issued, reply, &next))
        return WfRenewAbort(l);
    WF_QUEUE *q = &l->queue;
    if (q->renewing == WfRenewRemove) {
        q->renewing = WfRenewAdd;
        return WfRenewIssue;
    }
    next.lastPoll = q->lastPoll;
    // Only the RAM simulator retains an independent full generation
    // for each response. The interrupt path never recycles a queue ID.
    unsigned mask = p->queueMask;
    if (WfDataMayRecycle(p) && mask == 0xfffffffeu) mask = 0;
    if ((mask & (1u << next.id)) || !WfLifeCurrent(l, p->epoch)) return WfRenewAbort(l);
    p->queueMask = mask | (1u << next.id);
    p->staged = next.initial;
    l->stationQueue = next.id;
    *q = next;
    return WfDataQueueIdentity(p, l) ? WfRenewDone : WfRenewAbort(l);
}
