// Serialized packet handoff shared by the KMDF lab and RadioPhy harness.
// This layer only stages descriptors. The synchronized interrupt owner
// publishes receive credits. No send commands or user-provided addresses.
#pragma once
#include "startup.h"
#include "capture.h"

typedef char WF_TX_LAYOUT_FITS[
    WF_PACKET_WINDOW * WF_TX_STRIDE == WF_DATA_SLABS * WF_DATA_SLAB_BYTES &&
    WF_RX_PAGE + WF_PACKET_WINDOW * WF_TFH_BYTES == WF_DATA_TABLE_BYTES &&
    WF_PACKET_WINDOW == WF_RX_SEED && WF_RX_COPY_BYTES == WF_RX_PAGE ? 1 : -1];

// One solicited scheduler response at a time. The passive owner sets
// slot and length before publishing the descriptor. No wire address.
typedef struct {
    unsigned slot, length, ready;
    unsigned char reply[16];
} WF_SCHED_RESPONSE;

typedef struct {
    const WF_RX *rx;
    unsigned char *tables, *slab[WF_DATA_SLABS];
    void *ctx;
    void (*fence)(void *);
    WF_PACKET_ID epoch, taken, posted, observed, firstTx, endTx;
    // In interrupt mode, only a completed producer write grants credit.
    WF_PACKET_ID published;
    unsigned automatic, duplex;
    // Nonzero only with a scheduler provider. Wire-only queues cannot
    // reuse an ID during this mapping, even after a successful REMOVE.
    unsigned queueMask;
    WF_PACKET_ID scheduler, baseTx;
    // Slot metadata is host-owned. The NIC can only return a short tag.
    WF_PACKET_ID posting[WF_RX_SEED], ticket[WF_PACKET_WINDOW];
    // A page already visible when a descriptor was staged cannot
    // acknowledge that command, even if the worker processes it later.
    WF_PACKET_ID earliest[WF_PACKET_WINDOW];
    unsigned tag[WF_RX_SEED], staged;
    // A full stream leaves the page owned by the producer. Only the
    // identical page and the same issue cutoffs may be retried.
    unsigned held, heldTag;
    WF_PACKET_ID issuedTx, issuedRx;
    WF_SCHED_RESPONSE control;
    WF_STREAM_CONTEXT origins[WF_PAGE_RECORDS];
    unsigned char add[36], copy[WF_RX_PAGE];
} WF_PACKET_PORT;

static inline WF_U64 WfDataAddress(unsigned slot)
{
    return WfDmaAddress(WfRxBlockCount + WfDataSlab0 + slot / 32u) +
           (slot % 32u) * WF_TX_STRIDE + WF_TX_OFFSET;
}

static inline unsigned char *WfDataBytes(WF_PACKET_PORT *p, unsigned slot)
{
    return p->slab[slot / 32u] + (slot % 32u) * WF_TX_STRIDE + WF_TX_OFFSET;
}

static inline unsigned char *WfDataRxBytes(const WF_RX *rx, unsigned slot)
{
    return rx->cpu[WfSlab0 + slot / WF_RX_SLAB_PAGES] +
           (slot % WF_RX_SLAB_PAGES) * WF_RX_PAGE;
}

static inline WF_RX_TD WfDataTd(const WF_RX *rx, unsigned slot, unsigned tag)
{
    WF_RX_TD td = {0};
    td.id = (unsigned short)tag;
    td.address = rx->blocks[WfSlab0 + slot / WF_RX_SLAB_PAGES].logical +
                 (slot % WF_RX_SLAB_PAGES) * WF_RX_PAGE;
    return td;
}

// Keep a full host serial per buffer. Rotate the nonzero completion tag
// on reuse so an immediate duplicate cannot claim the replacement page.
// The passive owner prepares credits here before the interrupt-lock update.
static inline void WfDataRecycle(WF_PACKET_PORT *p, unsigned slot)
{
    unsigned tag = (p->tag[slot] - 1u + WF_RX_SEED) % WF_RX_SLOTS + 1u;
    WF_RX_TD *td = (WF_RX_TD *)p->rx->cpu[WfTransfers];
    memset(WfDataRxBytes(p->rx, slot), 0, WF_RX_PAGE);
    td[p->posted % WF_RX_SLOTS] = WfDataTd(p->rx, slot, tag);
    p->tag[slot] = tag;
    p->posting[slot] = p->posted++;
    p->fence(p->ctx);
}

static inline int WfDataHead(WF_PACKET_PORT *p)
{
    unsigned wire = *(const volatile unsigned short *)p->rx->cpu[WfHeads];
    p->fence(p->ctx);
    if (wire >= WF_RX_SLOTS || p->posted < p->taken ||
        p->posted - p->taken != WF_RX_SEED) return 0;
    unsigned ahead = (wire + WF_RX_SLOTS - (unsigned)(p->taken % WF_RX_SLOTS)) % WF_RX_SLOTS;
    WF_PACKET_ID grant = p->automatic ? p->published : (p->posted & ~7ULL);
    if (grant < p->taken || grant > p->posted || (grant & 7u) ||
        ahead > grant - p->taken || p->taken + ahead < p->observed) return 0;
    p->observed = p->taken + ahead;
    return 1;
}

// Inherit the boot queue without starting over at entry zero. The boot
// consumer may have received arbitrary tags. Only those are recyclable.
static inline int WfDataOpen(WF_PACKET_PORT *p, WF_LIFE *l, WF_PACKET_ID epoch,
    const WF_QUEUE_PLAN *plan, const WF_RX *rx, const WF_BLOCK *data, WF_CPU_VIEW view,
    unsigned consumed, const unsigned char *used, void (*fence)(void *), void *ctx)
{
    if (!p || p->rx || !plan || !rx || !data || !view || !fence || !used ||
        !WfLifePacketReady(l) || !epoch || epoch != l->epoch || l->stationEpoch != epoch ||
        l->queue.phase != WfQueueOpening || l->pending || !l->stream ||
        rx->count != WfRxBlockCount || rx->prepared != WF_RX_SEED || consumed > WF_RX_SEED)
        return 0;
    unsigned count = 0;
    for (unsigned i = 0; i < WfRxBlockCount; ++i) {
        const WF_BLOCK *b = &rx->blocks[i];
        if (!b->handle || b->logical != WfDmaAddress(i) || b->size != WfRxBytes(i) ||
            !rx->cpu[i] || ((size_t)rx->cpu[i] & 7u) || view(b->handle) != rx->cpu[i]) return 0;
    }
    for (unsigned i = 0; i <= WF_DATA_SLABS; ++i) {
        const WF_BLOCK *b = &data[i];
        if (!b->handle || b->logical != WfDmaAddress(WfRxBlockCount + WfDataTables + i) ||
            b->size != (i ? WF_DATA_SLAB_BYTES : WF_DATA_TABLE_BYTES)) return 0;
        unsigned char *cpu = view(b->handle);
        if (!cpu || ((size_t)cpu & 7u)) return 0;
        if (i) p->slab[i - 1] = cpu;
        else p->tables = cpu;
    }
    const WF_RX_TD *td = (const WF_RX_TD *)rx->cpu[WfTransfers];
    for (unsigned i = 0; i < WF_RX_SEED; ++i) {
        WF_RX_TD expected = WfDataTd(rx, i, i + 1u);
        if (used[i] > 1 || memcmp(&td[i], &expected, sizeof(expected))) return 0;
        count += used[i];
        p->posting[i] = i;
        p->tag[i] = i + 1u;
        p->ticket[i] = ~0ULL;
    }
    if (count != consumed || (consumed && (!rx->aliveSeen || rx->aliveSeen > WF_RX_SEED ||
        !used[rx->aliveSeen - 1u])) ||
        *(const volatile unsigned short *)rx->cpu[WfHeads] != consumed) return 0;
    p->ctx = ctx;
    p->fence = fence;
    p->rx = rx;
    p->taken = p->observed = consumed;
    p->posted = WF_RX_SEED;
    p->firstTx = p->endTx = l->nextTx;
    memcpy(p->add, plan->add, sizeof(p->add));
    WfStore64(p->add + 20, data->logical);
    WfStore64(p->add + 28, data->logical + WF_RX_PAGE);
    for (unsigned i = 0; i < WF_RX_SEED; ++i)
        if (used[i]) WfDataRecycle(p, i);
    if (!WfDataHead(p) || p->observed != p->taken || !WfLifePacketReady(l)) return 0;
    p->epoch = epoch;
    return 1;
}

// Validate the software descriptor, then derive each IOVA independently.
// No address in a completion or transfer descriptor becomes a CPU pointer.
static inline int WfDataDescribe(const WF_LIFE *l, WF_PACKET_ID ticket, WF_TX_RECORD *r)
{
    if (!WfTxInspect(l->tx, &l->queue, ticket, r, NULL)) return 0;
    unsigned slot = WfTxGet16(r->slot);
    if (slot >= WF_PACKET_WINDOW) return 0;
    WF_U64 address = WfDataAddress(slot);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned char *tb = r->descriptor + 2 + i * 10;
        WfStore64(tb + 2, address);
        address += WfTxGet16(tb);
    }
    return address <= WfDataAddress(slot) + WF_TX_STRIDE - WF_TX_OFFSET;
}

static inline int WfDataCheckTx(WF_PACKET_PORT *p, WF_LIFE *l, WF_PACKET_ID ticket)
{
    WF_TX_RECORD expected;
    if (ticket < p->firstTx || ticket >= p->endTx || !WfDataDescribe(l, ticket, &expected)) return 0;
    unsigned slot = WfTxGet16(expected.slot);
    return p->ticket[slot] == ticket &&
           !memcmp(p->tables + 2u * slot, expected.count, 2) &&
           !memcmp(p->tables + WF_RX_PAGE + slot * WF_TFH_BYTES, expected.descriptor, WF_TFH_BYTES) &&
           !memcmp(WfDataBytes(p, slot), l->tx->page[slot] + WF_TX_OFFSET, WF_TX_STRIDE - WF_TX_OFFSET);
}

// Only the standalone RAM shim keeps an independent generation alongside
// every reply. Clearing both runtime flags cannot opt KMDF into reuse.
#if defined(WF_SIM_PACKET_GENERATION) && (defined(_KERNEL_MODE) || defined(WF_RADIO_HOST_TEST))
#error The interrupt path has no independent packet generation.
#endif
static inline int WfDataMayRecycle(const WF_PACKET_PORT *p)
{
#ifdef WF_SIM_PACKET_GENERATION
    return !p->automatic && !p->duplex;
#else
    (void)p;
    return 0;
#endif
}

// The scheduler cannot silently change the start of a queue to evade
// sequence exhaustion. Cross-check the command index and occupied IDs
// against the original software ticket, including a nonzero boot offset.
static inline int WfDataQueueIdentity(const WF_PACKET_PORT *p, const WF_LIFE *l)
{
    const WF_QUEUE *q = &l->queue;
    if (!p->scheduler || !p->queueMask || (p->queueMask & 1u) ||
        !q->id || q->id > 31 || !(p->queueMask & (1u << q->id)) ||
        p->epoch != l->epoch ||
        (!WfDataMayRecycle(p) && (p->automatic != 1 || p->duplex != 1)) ||
        q->first < p->baseTx || q->first > p->endTx || q->initial > 65535u ||
        (q->first - p->baseTx) % WF_QUEUE_SPAN ||
        p->staged != WfQueuePosition(q, p->endTx)) return 0;
    WF_PACKET_ID changes = (q->first - p->baseTx) / WF_QUEUE_SPAN;
    if ((!WfDataMayRecycle(p) && changes >= 31) ||
        q->requestIndex != (unsigned char)(p->epoch + 2u * changes)) return 0;
    unsigned used = 0;
    for (unsigned bits = p->queueMask; bits; bits &= bits - 1u) ++used;
    return used == changes % 31u + 1u;
}

static inline WF_PACKET_KIND WfDataSend(WF_PACKET_PORT *p, WF_LIFE *l, WF_PACKET_ID epoch,
    const WF_PACKET_ID *now, const unsigned char *frame, size_t length, unsigned channel,
    WF_PACKET_ID *ticket, WF_TX_PLAN *plan, WF_TX_RECORD *record)
{
    if (ticket) *ticket = ~0ULL;
    if (plan) memset(plan, 0, sizeof(*plan));
    if (record) memset(record, 0, sizeof(*record));
    if (!ticket || !plan || !record || !l || !epoch || (p->automatic && !p->duplex) || epoch != p->epoch ||
        !WfLifeCurrent(l, epoch)) return WfPacketClosed;
    if (p->endTx != l->nextTx || p->firstTx != l->nextTx - l->pending) goto fail;
    // An enabled provider must finish renewal before accepting another
    // frame. Full never transfers ownership of the caller's frame.
    if (p->duplex || p->scheduler) {
        WF_PACKET_ID span = p->endTx - l->queue.first;
        if (span > WF_QUEUE_SPAN || (p->scheduler && !WfDataQueueIdentity(p, l))) goto fail;
        if (l->queue.renewing || span == WF_QUEUE_SPAN) {
            if (!p->scheduler || (!WfDataMayRecycle(p) && p->queueMask == 0xfffffffeu))
                return WfPacketClosed;
            if (!l->queue.renewing && !l->pending) {
                WF_PACKET_KIND eligible = WfLifeInspectTx(l, frame, length, channel);
                if (eligible != WfPacketData && eligible != WfPacketAction) return eligible;
            }
            return WfPacketFull;
        }
    }
    if (!WfDataHead(p)) goto fail;
    if (p->observed != p->taken) return WfPacketFull;
    WF_PACKET_KIND kind = WfLifeTxOne(l, epoch, now, frame, length, channel, ticket, plan, record);
    if (kind != WfPacketAction && kind != WfPacketData) return kind;
    if (*ticket != p->endTx || !WfDataDescribe(l, *ticket, record)) goto fail;
    unsigned slot = WfTxGet16(record->slot);
    if (p->ticket[slot] != ~0ULL) goto fail;
    unsigned char *bytes = WfDataBytes(p, slot);
    memcpy(bytes, plan->bytes, sizeof(plan->bytes));
    memcpy(p->tables + WF_RX_PAGE + slot * WF_TFH_BYTES, record->descriptor, WF_TFH_BYTES);
    memcpy(p->tables + 2u * slot, record->count, 2);
    p->ticket[slot] = p->endTx++;
    p->fence(p->ctx);
    if (!WfDataCheckTx(p, l, *ticket) || !WfDataHead(p) || (!p->duplex && p->observed != p->taken) ||
        !WfLifeCurrent(l, epoch)) goto fail;
    p->earliest[slot] = p->observed;
    // The harness delivers from the mapped copy, not the original frame.
    memcpy(plan->bytes, bytes, sizeof(plan->bytes));
    p->staged = WfQueuePosition(&l->queue, p->endTx);
    return kind;
fail:
    *ticket = ~0ULL;
    memset(plan, 0, sizeof(*plan));
    memset(record, 0, sizeof(*record));
    WfLifeDrain(l);
    return WfPacketClosed;
}

// Reclaim only a prefix retired by the existing owner/ticket
// checks. On a failed device leave the pages intact for domain revocation.
static inline int WfDataRetire(WF_PACKET_PORT *p, WF_LIFE *l)
{
    if (!WfLifeCurrent(l, p->epoch) || p->endTx != l->nextTx ||
        p->firstTx > p->endTx || p->endTx - p->firstTx > WF_PACKET_WINDOW ||
        p->endTx - p->firstTx < l->pending) return 0;
    while (p->firstTx < p->endTx - l->pending) {
        unsigned slot = WfTxSlot(WfQueuePosition(&l->queue, p->firstTx));
        if (p->ticket[slot] != p->firstTx) return 0;
        memset(WfDataBytes(p, slot), 0, WF_TX_STRIDE - WF_TX_OFFSET);
        memset(p->tables + WF_RX_PAGE + slot * WF_TFH_BYTES, 0, WF_TFH_BYTES);
        memset(p->tables + 2u * slot, 0, 2);
        p->ticket[slot] = ~0ULL;
        p->earliest[slot] = 0;
        ++p->firstTx;
    }
    return 1;
}

// Verify every staged transfer before announcing a complete group. This
// runs at passive level. At most 128 tags can be outstanding at once.
static inline int WfDataRefillReady(const WF_PACKET_PORT *p)
{
    if (!p->automatic || !p->rx || (p->published & 7u) ||
        p->taken > p->published || p->published > p->posted ||
        p->posted - p->taken != WF_RX_SEED) return 0;
    const WF_RX_TD *td = (const WF_RX_TD *)p->rx->cpu[WfTransfers];
    for (WF_PACKET_ID i = p->published; i < (p->posted & ~7ULL); ++i) {
        const WF_RX_TD *entry = td + i % WF_RX_SLOTS;
        unsigned tag = entry->id;
        if (!tag || tag > WF_RX_SLOTS) return 0;
        unsigned slot = (tag - 1u) % WF_RX_SEED;
        WF_RX_TD expected = WfDataTd(p->rx, slot, tag);
        if (p->tag[slot] != tag || p->posting[slot] != i ||
            memcmp(entry, &expected, sizeof(expected))) return 0;
    }
    return 1;
}

// Match only a contiguous prefix of the host-owned queue. A stale,
// postponed or out-of-order response keeps the invalid generation, so
// it cannot become eligible when earlier records are delivered later.
static inline int WfDataMatch(WF_PACKET_PORT *p, WF_LIFE *l, WF_PACKET_ID *next,
    WF_STREAM_CONTEXT *o, const unsigned char *r, unsigned n)
{
    if (*next == p->endTx || r[7] != l->queue.id ||
        r[6] != (WfQueuePosition(&l->queue, *next) & 255u) ||
        WfQueueResult(&l->queue, *next, r + WF_FW_PREFIX, n - WF_FW_PREFIX) == WfTxRejected)
        return 1;
    unsigned slot = WfTxSlot(r[6]);
    if (p->taken < p->earliest[slot]) return 1;
    if (!WfDataCheckTx(p, l, *next)) return 0;
    o->generation = *next >> 16;
    ++*next;
    return 1;
}

// Only commit after the entire page fits and its immutable copy is in
// the stream. Record progress now, not when the provider eventually
// dequeues it. The packet lock prevents observation of a partial batch.
static inline int WfDataConfirm(WF_PACKET_PORT *p, WF_LIFE *l, unsigned records, WF_PACKET_ID end)
{
    WF_STREAM *s = l->stream;
    if (!records || records > s->visible || s->visible != s->count || !s->pages ||
        p->firstTx >= end || end > p->endTx) return 0;
    unsigned first = (s->head + s->count - records) % WF_STREAM_DEPTH;
    // The most recent admission occupies one page or the free suffix
    // of that page. Resolve the checked copy, never the producer's page.
    const unsigned char *page = s->wire[(s->pageHead + s->pages - 1u) % WF_STREAM_DEPTH];
    WF_PACKET_ID next = p->firstTx;
    for (unsigned i = 0; i < records; ++i) {
        WF_STREAM_ITEM *item = &s->items[(first + i) % WF_STREAM_DEPTH];
        if (item->origin.generation == ~0ULL) continue;
        if (next >= end || item->offset >= WF_RX_COPY_BYTES || item->length > WF_RX_COPY_BYTES - item->offset ||
            item->completion != WfTxRejected || item->origin.epoch != p->epoch ||
            item->origin.rxTicket != ~0ULL || next >= item->issuedTx ||
            !WfDataCheckTx(p, l, next)) return 0;
        WF_PACKET_ID ticket;
        WF_TX_RESULT result = WfLifeComplete(l, p->epoch, item->origin.generation,
                                             page + item->offset, item->length, &ticket);
        if (result == WfTxRejected || ticket != next) return 0;
        item->completed = ticket;
        item->completion = result;
        item->completedQueue = l->queue.id;
        item->completedPosition = WfQueuePosition(&l->queue, ticket);
        ++next;
    }
    return next == end && WfDataRetire(p, l) && p->firstTx == end;
}

static inline int WfDataControl(const WF_SCHED_RESPONSE *c, const unsigned char *r, unsigned n)
{
    return c->slot && c->slot < 128 && (n == 8 || n == 16) &&
           n == c->length && WfDword(r) == n - 4 && r[4] == 0x17 && r[5] == 5 &&
           r[6] == c->slot && !r[7];
}

// Reserve one software ticket per MPDU, independently of the single
// hardware page carrying the records. Only duplex admits solicited TX.
static inline WF_STREAM_RESULT WfDataAutoPage(WF_PACKET_PORT *p, WF_LIFE *l,
                                               unsigned *count, unsigned *bytes)
{
    unsigned frames = 0, control = WF_RX_PAGE, priorBytes = 0;
    *count = *bytes = 0;
    if (!WfLifeCurrent(l, p->epoch) || l->queue.staged || (!p->duplex && l->pending) ||
        (p->scheduler && !WfDataQueueIdentity(p, l)) ||
        p->endTx != l->nextTx || p->firstTx != l->nextTx - l->pending ||
        l->rx->pending > WF_PACKET_WINDOW || l->stream->count > WF_STREAM_DEPTH ||
        l->stream->capture.taken != l->stream->capture.submitted) return WfStreamClosed;
    WF_PACKET_ID next = p->firstTx;
    for (unsigned offset = 0; offset < WF_RX_PAGE; offset = WfStreamAlign(*bytes)) {
        const unsigned char *r = p->copy + offset;
        unsigned word = WfDword(r);
        if (word == 0x55550000u) break;
        if (!word) {
            for (unsigned j = offset; j < WF_RX_PAGE; ++j)
                if (p->copy[j]) return WfStreamClosed;
            break;
        }
        unsigned n = 4u + (word & 0x3fffu);
        if (offset + n > WF_RX_PAGE || !WfFwRecord(r, n) || WfInvalidatesRadio(r) ||
            (!r[5] && (r[4] == 1 || r[4] == 2)) || (r[4] == 0xfe && r[5] == 12) ||
            *count == WF_PAGE_RECORDS) return WfStreamClosed;
        if (r[4] == 0x17 && r[5] == 5) {
            if (!p->duplex || !p->scheduler || !l->queue.renewing || p->control.ready ||
                control != WF_RX_PAGE || !WfDataControl(&p->control, r, n)) return WfStreamClosed;
            control = offset;
            priorBytes = *bytes;
            *bytes = offset + n;
            continue;
        }
        WF_STREAM_CONTEXT *o = &p->origins[(*count)++];
        memset(o, 0, sizeof(*o));
        o->epoch = p->epoch;
        o->generation = o->rxTicket = ~0ULL;
        if (!(r[7] & 0x80u)) {
            if (!p->duplex || WfStreamClass(r) != WfRecordTx ||
                !WfDataMatch(p, l, &next, o, r, n)) return WfStreamClosed;
        } else if (WfStreamClass(r) == WfRecordRx) {
            ++frames;
            o->rxTicket = 0; // reserve after checking the complete page
        }
        *bytes = offset + n;
    }
    if (!*count && control == WF_RX_PAGE) return WfStreamClosed;
    unsigned space = WF_STREAM_DEPTH - l->stream->count;
    if (frames > WF_PACKET_WINDOW - l->rx->pending || *count > space ||
        (*count && *count == space && p->origins[*count - 1].generation == ~0ULL)) return WfStreamFull;
    // Preserve the original copy through every retry. Only after checking
    // the whole page and available space can we remove the control record.
    unsigned char response[16] = {0};
    if (control != WF_RX_PAGE) {
        memcpy(response, p->copy + control, p->control.length);
        if (*bytes > control + WF_STREAM_ALIGN) {
            *bytes -= WF_STREAM_ALIGN;
            memmove(p->copy + control, p->copy + control + WF_STREAM_ALIGN, *bytes - control);
        } else *bytes = priorBytes;
    }
    for (unsigned i = 0; i < *count; ++i) {
        WF_STREAM_CONTEXT *o = &p->origins[i];
        if (o->rxTicket == ~0ULL) continue;
        WF_RX_POST post;
        if (WfLifePostRx(l, p->epoch, &o->rxTicket, &post) != WfPacketPosted)
            return WfStreamClosed;
        o->cd[4] = post.bytes[0];
    }
    if (*count && (WfLifeSubmitPage(l, p->origins, *count, p->copy, *bytes) != WfStreamQueued ||
        (next != p->firstTx && !WfDataConfirm(p, l, *count, next)))) return WfStreamClosed;
    if (control != WF_RX_PAGE) {
        memcpy(p->control.reply, response, sizeof(response));
        p->control.ready = 1;
    }
    return WfStreamQueued;
}

// Only inspect pages whose completion still names a granted posting.
static inline unsigned WfDataRxTag(const WF_PACKET_PORT *p, WF_PACKET_ID index)
{
    if (index < p->taken || index >= p->observed) return 0;
    const volatile WF_RX_CD *cd = (const volatile WF_RX_CD *)p->rx->cpu[WfCompletions] +
                                  (index % WF_RX_SLOTS);
    unsigned tag = cd->id;
    if (!tag || tag > WF_RX_SLOTS || cd->flags) return 0;
    unsigned slot = (tag - 1u) % WF_RX_SEED;
    WF_PACKET_ID grant = p->automatic ? p->published : (p->posted & ~7ULL);
    if (p->tag[slot] != tag || p->posting[slot] >= grant) return 0;
    const WF_RX_TD *td = (const WF_RX_TD *)p->rx->cpu[WfTransfers];
    WF_RX_TD expected = WfDataTd(p->rx, slot, tag);
    return memcmp(td + (p->posting[slot] % WF_RX_SLOTS), &expected, sizeof(expected)) ? 0 : tag;
}

// Manual mode accepts the exact count supplied by the trusted producer.
// Ownership information is captured separately from wire bytes. Do not
// assign the current TX generation to a delayed or ambiguous reply.
static inline WF_STREAM_RESULT WfDataReceive(WF_PACKET_PORT *p, WF_LIFE *l,
    const WF_STREAM_CONTEXT *origin, unsigned records, int capture)
{
    if (!l || (p->automatic ? (origin || records || capture) :
                (!origin || !records || records > WF_PAGE_RECORDS))) return WfStreamInvalid;
    if (!p->epoch || (origin && origin->epoch != p->epoch) || !WfStreamCurrent(l, p->epoch))
        return WfStreamClosed;
    if (p->posted == ~0ULL || !WfDataHead(p)) goto fail;
    if (p->observed == p->taken) return WfStreamEmpty;
    unsigned tag = WfDataRxTag(p, p->taken);
    if (!tag) goto fail;
    unsigned slot = (tag - 1u) % WF_RX_SEED;
    p->fence(p->ctx);
    if (p->held) {
        if ((origin && p->held != records) || p->heldTag != tag ||
            p->issuedTx != l->nextTx - l->queue.staged || p->issuedRx != l->rx->next ||
            (origin && memcmp(p->origins, origin, records * sizeof(*origin))) ||
            memcmp(p->copy, WfDataRxBytes(p->rx, slot), sizeof(p->copy))) goto fail;
    } else {
        memcpy(p->copy, WfDataRxBytes(p->rx, slot), sizeof(p->copy));
    }
    p->fence(p->ctx);
    if (WfDataRxTag(p, p->taken) != tag || !WfDataHead(p)) goto fail;
    unsigned bytes = 0;
    WF_STREAM_RESULT result;
    if (p->automatic) {
        result = WfDataAutoPage(p, l, &records, &bytes);
        goto admitted;
    }
    // The first ADD is consumed before automatic IRQ service is enabled.
    // Translate only its verified physical slot into the host request index.
    if (p->control.length) {
        if (capture || records != 1 || l->queue.phase != WfQueueOpening || p->control.ready ||
            !origin || origin->phyAccepted != 1 || origin->generation != ~0ULL ||
            origin->rxTicket != ~0ULL || p->control.length != 16 ||
            !WfDataControl(&p->control, p->copy, 16)) goto fail;
        p->copy[6] = l->queue.requestIndex;
    }
    for (unsigned i = 0; i < records; ++i) {
        unsigned offset = WfStreamAlign(bytes);
        if (offset + WF_FW_PREFIX > WF_RX_PAGE || origin[i].epoch != p->epoch) goto fail;
        const unsigned char *r = p->copy + offset;
        unsigned n = 4u + (WfDword(r) & 0x3fffu);
        if (offset + n > WF_RX_PAGE || !WfFwRecord(r, n) || WfInvalidatesRadio(r) ||
            (!r[5] && (r[4] == 1 || r[4] == 2)) || (r[4] == 0xfe && r[5] == 12))
            goto fail;
        if (WfStreamClass(r) == WfRecordTx) {
            WF_PACKET_ID ticket = p->ticket[WfTxSlot(r[6])];
            if (ticket != ~0ULL && !WfDataCheckTx(p, l, ticket)) goto fail;
        }
        bytes = offset + n;
    }
    unsigned tail = WfStreamAlign(bytes);
    if (tail < WF_RX_PAGE && WfDword(p->copy + tail) != 0x55550000u) {
        for (unsigned j = tail; j < WF_RX_PAGE; ++j)
            if (p->copy[j]) goto fail;
    }
    if (capture) {
        WF_CAPTURE_OWNER owner = WfCaptureOwner(p->epoch, l->stream->capture.submitted);
        result = WfLifeCapture(l, &owner, origin, records, p->copy, bytes);
    } else result = WfLifeSubmitPage(l, origin, records, p->copy, bytes);
admitted:
    if (result == WfStreamFull) {
        p->held = records;
        p->heldTag = tag;
        p->issuedTx = l->nextTx - l->queue.staged;
        p->issuedRx = l->rx->next;
        if (origin) memcpy(p->origins, origin, records * sizeof(*origin));
        return result;
    }
    memset(p->copy, 0, sizeof(p->copy));
    if (p->held) memset(p->origins, 0, sizeof(p->origins));
    p->held = 0;
    if (result != WfStreamQueued) goto fail;
    ++p->taken;
    WfDataRecycle(p, slot);
    return result;
fail:
    memset(p->copy, 0, sizeof(p->copy));
    memset(p->origins, 0, sizeof(p->origins));
    p->held = 0;
    WfLifeDrain(l);
    return WfStreamClosed;
}
