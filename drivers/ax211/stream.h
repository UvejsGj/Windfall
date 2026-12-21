// Single CPU-owned FIFO. The caller serializes producers and consumers.
// The short command header selects the handler. Trusted metadata only
// verifies ownership. No interrupt, firmware queue or device is accessed.
#pragma once
#include "packet-life.h"

static inline int WfStreamCurrent(WF_LIFE *l, WF_PACKET_ID epoch)
{
    return WfLifePacketReady(l) && l->stream && epoch && l->epoch == epoch &&
           l->queue.phase != WfQueueOff;
}

typedef enum { WfRecordUnknown, WfRecordQueue, WfRecordTx, WfRecordRx, WfRecordAlive } WF_RECORD_KIND;

// Only inspect a header after WfFwRecord has validated the complete record.
static inline WF_RECORD_KIND WfStreamClass(const unsigned char *wire)
{
    if (wire[7] & 0x80u) {
        if (wire[5]) return WfRecordUnknown;
        if (wire[4] == 0xc1) return WfRecordRx;
        if (wire[4] == 1) return WfRecordAlive;
    } else {
        if (wire[4] == 0x17 && wire[5] == 5) return WfRecordQueue;
        if (wire[4] == 0x1c && !wire[5]) return WfRecordTx;
    }
    return WfRecordUnknown;
}

static inline WF_STREAM_RESULT WfLifeEnqueue(WF_LIFE *l, const WF_STREAM_CONTEXT *origin,
                                            const unsigned char *wire, size_t bytes)
{
    if (!origin || origin->reserved) return WfStreamInvalid;
    if (!WfStreamCurrent(l, origin->epoch)) return WfStreamClosed;
    if (!WfFwRecord(wire, bytes)) return WfStreamInvalid;
    WF_STREAM *s = l->stream;
    WF_RECORD_KIND kind = WfStreamClass(wire);
    if (s->count >= WF_STREAM_DEPTH ||
        (s->count >= WF_PACKET_WINDOW && (kind == WfRecordRx || kind == WfRecordUnknown)))
        return WfStreamFull;
    unsigned tail = (s->head + s->count) % WF_STREAM_DEPTH;
    WF_STREAM_ITEM *item = &s->items[tail];
    item->origin = *origin;
    // A delayed record may never match a request made after its arrival.
    item->issuedTx = l->nextTx;
    item->issuedRx = l->rx->next;
    item->length = (unsigned)bytes;
    memcpy(item->wire, wire, bytes);
    ++s->count;
    return WfStreamCurrent(l, origin->epoch) ? WfStreamQueued : WfStreamClosed;
}

static inline WF_STREAM_RESULT WfStreamDispatch(WF_LIFE *l, const WF_STREAM_ITEM *item,
                                                WF_PACKET_ID *resolved, WF_PACKET *out)
{
    const WF_STREAM_CONTEXT *o = &item->origin;
    const unsigned char *p = item->wire;
    size_t n = item->length;
    if (o->epoch != l->epoch || !WfFwRecord(p, n)) return WfStreamIgnored;
    switch (WfStreamClass(p)) {
    case WfRecordQueue:
        if (o->rxTicket != ~0ULL || o->generation != ~0ULL || o->phyAccepted > 1)
            return WfStreamIgnored;
        return WfLifeConfigure(l, o->epoch, (int)o->phyAccepted, p, n) ?
               WfStreamConfigured : WfStreamIgnored;
    case WfRecordTx: {
        if (o->rxTicket != ~0ULL || !l->pending ||
            l->nextTx - l->pending >= item->issuedTx) return WfStreamIgnored;
        WF_TX_RESULT result = WfLifeComplete(l, o->epoch, o->generation, p, n, resolved);
        if (result == WfTxSent) return WfStreamSent;
        if (result == WfTxDropped) return WfStreamDropped;
        return WfStreamIgnored;
    }
    case WfRecordRx: {
        if (o->generation != ~0ULL || o->rxTicket >= item->issuedRx) return WfStreamIgnored;
        WF_PACKET_KIND result = WfLifeRx(l, o->epoch, o->rxTicket, o->cd, sizeof(o->cd), p, n, out);
        if (result == WfPacketStale || result == WfPacketClosed) return WfStreamIgnored;
        *resolved = o->rxTicket;
        if (result == WfPacketAction) return WfStreamAction;
        if (result == WfPacketData) return WfStreamData;
        if (result == WfPacketFiltered) return WfStreamFiltered;
        return WfStreamBadFrame;
    }
    case WfRecordAlive:
        // Startup already finished. Another ALIVE invalidates every owner.
        WfLifeDrain(l);
        return WfStreamClosed;
    default:
        return WfStreamIgnored;
    }
}

// Deliver exactly one result, including a rejected record, in arrival order.
// Dispatch may synchronously close the session and clear the entire FIFO.
static inline WF_STREAM_RESULT WfLifeNext(WF_LIFE *l, WF_PACKET_ID epoch,
                                         WF_PACKET_ID *resolved, WF_PACKET *out)
{
    if (resolved) *resolved = ~0ULL;
    if (out) memset(out, 0, sizeof(*out));
    if (!out || !resolved) return WfStreamInvalid;
    if (!WfStreamCurrent(l, epoch)) return WfStreamClosed;
    WF_STREAM *s = l->stream;
    if (!s->count) return WfStreamEmpty;
    WF_STREAM_ITEM *item = &s->items[s->head];
    WF_STREAM_RESULT result = WfStreamDispatch(l, item, resolved, out);
    if (!WfStreamCurrent(l, epoch)) {
        *resolved = ~0ULL;
        memset(out, 0, sizeof(*out));
        return WfStreamClosed;
    }
    memset(item, 0, sizeof(*item));
    s->head = (s->head + 1) % WF_STREAM_DEPTH;
    --s->count;
    return result;
}
