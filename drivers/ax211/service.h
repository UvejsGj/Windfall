// Passive software notification service. Wakeups are level-triggered:
// more arrivals before service share the same token. A duplicate work
// item cannot consume a later burst or run across an epoch change.
#pragma once
#include "stream.h"

#define WF_SERVICE_BUDGET 16u
typedef struct {
    WF_PACKET_ID epoch, cursor;
} WF_STREAM_WAKE;

typedef struct {
    WF_STREAM_RESULT kind;
    WF_PACKET_ID resolved;
    WF_PACKET packet;
} WF_DELIVERY;

typedef enum {
    WfServiceIdle, WfServiceMore, WfServiceStale, WfServiceClosed, WfServiceInvalid
} WF_SERVICE_RESULT;

static inline WF_SERVICE_RESULT WfLifeWake(WF_LIFE *l, WF_PACKET_ID epoch, WF_STREAM_WAKE *wake)
{
    if (!wake) return WfServiceInvalid;
    memset(wake, 0, sizeof(*wake));
    if (!WfStreamCurrent(l, epoch)) return WfServiceClosed;
    if (!l->stream->visible) return WfServiceIdle;
    wake->epoch = epoch;
    wake->cursor = l->stream->consumed;
    return WfServiceMore;
}

// The owner serializes submissions, scheduling and service. Caller supplies
// disjoint storage (never allocate an array of WF_DELIVERY on a kernel stack).
// On closure no results from this pass escape. A stale wake returns the
// current token, if any, without advancing it. No callback under the lock.
static inline WF_SERVICE_RESULT WfLifeDispatch(WF_LIFE *l, WF_STREAM_WAKE wake,
                                              const WF_PACKET_ID *nowMs, WF_DELIVERY *out,
                                              unsigned budget, unsigned *written, WF_STREAM_WAKE *next)
{
    if (written) *written = 0;
    if (next) memset(next, 0, sizeof(*next));
    if (!out || !written || !next || !budget || budget > WF_SERVICE_BUDGET || !wake.epoch)
        return WfServiceInvalid;
    memset(out, 0, sizeof(*out) * budget);
    WF_SERVICE_RESULT state = WfLifeWake(l, wake.epoch, next);
    if (state != WfServiceMore) return state;
    if (wake.cursor != next->cursor) return WfServiceStale;
    // Only the current wake may move the clock. Publishing an ACK is not
    // progress. The watchdog wins a tie with dispatch of the first record.
    if (nowMs && !WfLifePoll(l, wake.epoch, *nowMs)) {
        memset(next, 0, sizeof(*next));
        return WfServiceClosed;
    }
    while (*written < budget && l->stream->visible) {
        WF_DELIVERY *entry = &out[*written];
        entry->kind = WfLifeNext(l, wake.epoch, &entry->resolved, &entry->packet);
        if (entry->kind == WfStreamClosed) break;
        ++*written;
    }
    state = WfLifeWake(l, wake.epoch, next);
    // A terminal reply clears waiting. Start the next outstanding send's
    // budget at this same instant, even if no other reply has arrived yet.
    if (nowMs && state != WfServiceClosed && l->pending && !l->queue.waiting &&
        !WfLifePoll(l, wake.epoch, *nowMs)) {
        memset(next, 0, sizeof(*next));
        state = WfServiceClosed;
    }
    if (state == WfServiceClosed) {
        memset(out, 0, sizeof(*out) * budget);
        *written = 0;
    }
    return state;
}

static inline WF_SERVICE_RESULT WfLifeService(WF_LIFE *l, WF_STREAM_WAKE wake, WF_DELIVERY *out,
                                             unsigned budget, unsigned *written, WF_STREAM_WAKE *next)
{
    return WfLifeDispatch(l, wake, NULL, out, budget, written, next);
}

static inline WF_SERVICE_RESULT WfLifeServiceAt(WF_LIFE *l, WF_STREAM_WAKE wake, WF_PACKET_ID nowMs,
                                               WF_DELIVERY *out, unsigned budget, unsigned *written,
                                               WF_STREAM_WAKE *next)
{
    return WfLifeDispatch(l, wake, &nowMs, out, budget, written, next);
}
