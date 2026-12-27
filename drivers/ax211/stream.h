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

// A withdrawal is an out-of-band stop, never a queued control record.
// A stale withdrawal cannot close a replacement session. There is no
// matching grant operation. A new simulated session must start from zero.
static inline int WfLifeRevokeChannel(WF_LIFE *l, WF_PACKET_ID epoch)
{
    // A passive timer may have expired this exact session while the
    // withdrawal waited for the lock. Never leave a restart indication.
    if (l && epoch && epoch == l->epoch && epoch == l->expiredTxEpoch) {
        l->expiredTxEpoch = 0;
        return 1;
    }
    if (!WfStreamCurrent(l, epoch)) return 0;
    WfLifeDrain(l);
    return 1;
}

typedef enum { WfRecordUnknown, WfRecordQueue, WfRecordTx, WfRecordRx, WfRecordAlive } WF_RECORD_KIND;

// After boot we never query a new profile or request a TX flush. Any
// such record invalidates the assumptions of the current packet owner.
// Inspect only validated headers. Even an incomplete CHUB body means
// that the previous profile can no longer be relied on.
static inline int WfInvalidatesRadio(const unsigned char *r)
{
    return (r[5] <= 1 && (r[4] == 0xc9 || r[4] == 0xc8 || r[4] == 0x1e)) ||
           (r[5] == 12 && r[4] == 2);
}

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

// A CPU-owned snapshot ends at the last record, excluding any tail padding.
// The transport supplies one ownership context per record. Alignment bytes
// between records carry no data and are never copied into the stream.
#define WF_STREAM_ALIGN 64u
#define WF_PAGE_RECORDS (WF_RX_COPY_BYTES / WF_STREAM_ALIGN)
static inline unsigned WfStreamAlign(unsigned offset)
{
    return (offset + WF_STREAM_ALIGN - 1u) & ~(WF_STREAM_ALIGN - 1u);
}

// Software tag and address are deterministic offsets into a simulated pool.
// A caller must keep the full epoch and serial alongside the short tag.
static inline WF_CAPTURE_OWNER WfCaptureOwner(WF_PACKET_ID epoch, WF_PACKET_ID serial)
{
    WF_CAPTURE_OWNER owner = {0};
    owner.epoch = epoch;
    owner.serial = serial;
    owner.td = WfRxTransfer((unsigned)(serial % WF_CAPTURE_DEPTH));
    owner.cd[4] = owner.td.bytes[0];
    return owner;
}

static inline int WfCaptureMatches(const WF_CAPTURE_OWNER *owner, WF_PACKET_ID epoch, WF_PACKET_ID serial)
{
    WF_CAPTURE_OWNER expected = WfCaptureOwner(epoch, serial);
    return owner->epoch == epoch && owner->serial == serial &&
           !memcmp(&owner->td, &expected.td, sizeof(expected.td)) &&
           !memcmp(owner->cd, expected.cd, sizeof(expected.cd));
}

// Validate before publishing anything, including valid prefixes. Input must
// be stable and disjoint from the stream until the call returns.
static inline WF_STREAM_RESULT WfStreamAdmit(WF_LIFE *l, const WF_STREAM_CONTEXT *origins,
                                            unsigned records, const unsigned char *wire, size_t bytes,
                                            int pack, const WF_CAPTURE_OWNER *capture)
{
    if (!origins || !records || records > WF_PAGE_RECORDS || !wire ||
        bytes < WF_FW_PREFIX || bytes > WF_RX_COPY_BYTES) return WfStreamInvalid;
    WF_PACKET_ID epoch = origins[0].epoch;
    if (!WfStreamCurrent(l, epoch)) return WfStreamClosed;
    WF_STREAM *s = l->stream;
    WF_CAPTURE_RING *ring = &s->capture;
    // Direct submissions must never make an unsignalled suffix visible.
    int blocked = !capture && ring->taken != ring->submitted;
    if (capture) {
        if (capture->epoch != epoch || capture->serial != ring->submitted) return WfStreamIgnored;
        if (ring->submitted == ~0ULL || !WfCaptureMatches(capture, epoch, ring->submitted)) {
            WfLifeDrain(l);
            return WfStreamClosed;
        }
        blocked = ring->submitted - ring->taken >= WF_CAPTURE_DEPTH;
    }
    unsigned offset = 0;
    WF_RECORD_KIND kind = WfRecordUnknown;
    for (unsigned i = 0; i < records; ++i) {
        if (origins[i].reserved || origins[i].epoch != epoch || offset + WF_FW_PREFIX > bytes)
            return WfStreamInvalid;
        unsigned length = (WfDword(wire + offset) & 0x3fffu) + 4u;
        if (offset + length > bytes || !WfFwRecord(wire + offset, length)) return WfStreamInvalid;
        if (WfInvalidatesRadio(wire + offset)) {
            WfLifeDrain(l);
            return WfStreamClosed;
        }
        kind = WfStreamClass(wire + offset);
        offset += length;
        if (i + 1 < records) offset = WfStreamAlign(offset);
    }
    if (offset != bytes) return WfStreamInvalid;
    if (blocked) return WfStreamFull;
    // Only a control record can occupy the extra slot. A full result
    // means the producer keeps the entire page and may retry unchanged.
    if (records > WF_STREAM_DEPTH - s->count ||
        (records + s->count == WF_STREAM_DEPTH && (kind == WfRecordRx || kind == WfRecordUnknown)))
        return WfStreamFull;
    if (s->consumed > ~0ULL - (s->count + records)) {
        WfLifeDrain(l);
        return WfStreamClosed;
    }
    unsigned page = (s->pageHead + s->pages) % WF_STREAM_DEPTH;
    unsigned base = 0;
    // The single-record simulator producer can pack a free suffix. Already
    // queued bytes and ownership cutoffs remain immutable, even mid-service.
    if (pack && s->count) {
        WF_STREAM_ITEM *tail = &s->items[(s->head + s->count - 1) % WF_STREAM_DEPTH];
        unsigned start = WfStreamAlign(tail->offset + tail->length);
        if (start + bytes <= WF_RX_COPY_BYTES) {
            base = start;
            tail->last = 0;
            page = (s->pageHead + s->pages - 1) % WF_STREAM_DEPTH;
        }
    }
    offset = 0;
    for (unsigned i = 0; i < records; ++i) {
        WF_STREAM_ITEM *item = &s->items[(s->head + s->count + i) % WF_STREAM_DEPTH];
        item->origin = origins[i];
        item->completion = WfTxRejected;
        item->completed = ~0ULL;
        item->completedQueue = item->completedPosition = 0;
        // A delayed record may never match a request made after its arrival.
        item->issuedTx = l->nextTx - l->queue.staged;
        item->issuedRx = l->rx->next;
        item->bound = l->stationEpoch == epoch;
        item->length = (WfDword(wire + offset) & 0x3fffu) + 4u;
        item->offset = base + offset;
        item->last = i + 1 == records;
        memcpy(s->wire[page] + item->offset, wire + offset, item->length);
        offset = WfStreamAlign(offset + item->length);
    }
    if (!base) ++s->pages;
    s->count += records;
    if (capture) {
        WF_CAPTURE_ENTRY *entry = &ring->entries[ring->submitted % WF_CAPTURE_DEPTH];
        entry->owner = *capture;
        entry->records = records;
        entry->end = s->consumed + s->count;
        ++ring->submitted;
    } else {
        s->visible = s->count;
    }
    return WfStreamCurrent(l, epoch) ? WfStreamQueued : WfStreamClosed;
}

static inline WF_STREAM_RESULT WfLifeSubmitPage(WF_LIFE *l, const WF_STREAM_CONTEXT *origins,
                                               unsigned records, const unsigned char *wire, size_t bytes)
{
    return WfStreamAdmit(l, origins, records, wire, bytes, 0, NULL);
}

static inline WF_STREAM_RESULT WfLifeEnqueue(WF_LIFE *l, const WF_STREAM_CONTEXT *origin,
                                            const unsigned char *wire, size_t bytes)
{
    return WfStreamAdmit(l, origin, 1, wire, bytes, 1, NULL);
}

static inline WF_STREAM_RESULT WfStreamDispatch(WF_LIFE *l, const WF_STREAM_ITEM *item,
                                                WF_PACKET_ID *resolved, WF_PACKET *out)
{
    const WF_STREAM_CONTEXT *o = &item->origin;
    const unsigned char *p = l->stream->wire[l->stream->pageHead] + item->offset;
    size_t n = item->length;
    if (o->epoch != l->epoch || !WfFwRecord(p, n)) return WfStreamIgnored;
    switch (WfStreamClass(p)) {
    case WfRecordQueue:
        if (!item->bound || o->rxTicket != ~0ULL || o->generation != ~0ULL || o->phyAccepted > 1)
            return WfStreamIgnored;
        return WfLifeConfigure(l, o->epoch, (int)o->phyAccepted, p, n) ?
               WfStreamConfigured : WfStreamIgnored;
    case WfRecordTx: {
        if (item->completion != WfTxRejected) {
            // Already retired by the interrupt consumer. Never complete
            // a second time, even if another command owns this slot now.
            WF_PACKET_ID ticket = item->completed;
            if (ticket >= item->issuedTx || ticket >= l->nextTx - l->pending ||
                (ticket >> 16) != o->generation || o->rxTicket != ~0ULL ||
                p[7] != item->completedQueue || p[6] != (item->completedPosition & 255u) ||
                WfQueueResultAt(item->completedQueue, item->completedPosition,
                                p + WF_FW_PREFIX, n - WF_FW_PREFIX) != item->completion) {
                WfLifeDrain(l);
                return WfStreamClosed;
            }
            *resolved = ticket;
            return item->completion == WfTxSent ? WfStreamSent : WfStreamDropped;
        }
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
    if (!s->visible) return WfStreamEmpty;
    WF_STREAM_ITEM *item = &s->items[s->head];
    if (!s->pages || item->offset >= WF_RX_COPY_BYTES ||
        item->length > WF_RX_COPY_BYTES - item->offset) {
        WfLifeDrain(l);
        return WfStreamClosed;
    }
    WF_STREAM_RESULT result = WfStreamDispatch(l, item, resolved, out);
    if (!WfStreamCurrent(l, epoch)) {
        *resolved = ~0ULL;
        memset(out, 0, sizeof(*out));
        return WfStreamClosed;
    }
    memset(s->wire[s->pageHead] + item->offset, 0, item->length);
    if (item->last) {
        s->pageHead = (s->pageHead + 1) % WF_STREAM_DEPTH;
        --s->pages;
    }
    ++s->consumed;
    memset(item, 0, sizeof(*item));
    s->head = (s->head + 1) % WF_STREAM_DEPTH;
    --s->count;
    --s->visible;
    return result;
}
