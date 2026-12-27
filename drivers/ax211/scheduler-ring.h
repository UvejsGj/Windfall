// Private passive packet owner, included by lifecycle-kmdf.c. Device-facing
// command layout only. The inert driver supplies no publication or fence I/O.
#pragma once

// The four boot commands occupy the first 512 bytes of the payload page.
// Reserve one slot for the initial ADD and two per replacement. TB0 carries
// the first 20 bytes. TB1 carries the remaining 24 in a disjoint region.
enum { WfSchedCount = 1 + 2 * 30, WfSchedFirst = 512, WfSchedSecond = 2560 };
C_ASSERT(WfBootCommands * 128u <= WfSchedFirst);
C_ASSERT((WfBootCommands + WfSchedCount) * 256u <= WF_COMMAND_BYTES);
C_ASSERT(WfSchedFirst + 32u * WfSchedCount <= WfSchedSecond);
C_ASSERT(WF_COMMAND_BYTES + WfSchedSecond + 24u * WfSchedCount <= WF_COMMAND_ALLOC);

static int SchedulerMapping(WF_OWNER *o)
{
    WF_SCHED_RING *s = &o->scheduler;
    if (!o->packetAccess || !o->physical || Lost(o) || !s->mapping || !s->token ||
        !s->ring || s->epoch != o->data.epoch || s->epoch != o->watch.epoch ||
        s->epoch != o->life.epoch || !WfLifePacketReady(&o->life)) return 0;
    WF_TRANSPORT *t = WfPhysicalPort(o->physical);
    if (!t || t->phase != WfPortDone || t->request != s->mapping ||
        t->producer != WfBootCommands + 1 || !t->io.mapped(t->io.ctx) ||
        !t->io.memory || &t->io.memory->rx != o->data.rx) return 0;
    const WF_STAGE *stage = &t->io.memory->stage;
    const WF_BLOCK *b = &stage->block[WfCommands];
    if (!stage->published || !stage->ready || stage->owner != o->data.rx ||
        stage->count != WF_DMA_SLOTS - WfRxBlockCount ||
        !WfPortBuffer(b, WfRxBlockCount + WfCommands, WF_COMMAND_ALLOC) ||
        t->io.view(b->handle) != s->ring) return 0;
    for (unsigned i = 0; i <= WF_DATA_SLABS; ++i) {
        b = &stage->block[WfDataTables + i];
        if (!WfPortBuffer(b, WfRxBlockCount + WfDataTables + i,
                          i ? WF_DATA_SLAB_BYTES : WF_DATA_TABLE_BYTES) ||
            t->io.view(b->handle) != (i ? o->data.slab[i - 1] : o->data.tables)) return 0;
    }
    return 1;
}

// Never follow a DMA pointer from the descriptor. Regenerate the complete
// record from the slot, the fixed mapping and the locked request snapshot.
static int SchedulerDescriptor(WF_OWNER *o, unsigned slot, int stage)
{
    WF_SCHED_RING *s = &o->scheduler;
    if (slot < WfBootCommands || slot >= WfBootCommands + WfSchedCount ||
        !SchedulerMapping(o)) return 0;
    unsigned index = slot - WfBootCommands;
    unsigned first = WF_COMMAND_BYTES + WfSchedFirst + index * 32u;
    unsigned second = WF_COMMAND_BYTES + WfSchedSecond + index * 24u;
    WF_U64 base = WfDmaAddress(WfRxBlockCount + WfCommands);
    unsigned char head[32] = {0}, tfd[256] = {0};
    memcpy(head, s->command.header, 8);
    head[2] = (unsigned char)slot;
    memcpy(head + 8, s->command.body, 12);
    WfStore16(tfd, 2);
    WfStore16(tfd + 2, 20);
    WfStore64(tfd + 4, base + first);
    WfStore16(tfd + 12, 24);
    WfStore64(tfd + 14, base + second);
    unsigned char *descriptor = s->ring + slot * 256u;
    WF_PACKET_PORT *p = &o->data;
    p->fence(p->ctx);
    if (stage) {
        if (!WfRenewZero(descriptor, sizeof(tfd)) ||
            !WfRenewZero(s->ring + first, sizeof(head)) ||
            !WfRenewZero(s->ring + second, 24)) return 0;
        memcpy(s->ring + first, head, sizeof(head));
        memcpy(s->ring + second, s->command.body + 12, 24);
        memcpy(descriptor, tfd, sizeof(tfd));
        p->fence(p->ctx);
    }
    return !memcmp(descriptor, tfd, sizeof(tfd)) &&
           !memcmp(s->ring + first, head, sizeof(head)) &&
           !memcmp(s->ring + second, s->command.body + 12, 24);
}

static int SchedulerClock(WF_OWNER *o, ULONGLONG deadline)
{
    ULONGLONG now = KeQueryInterruptTime();
    if (now >= deadline || now / 10000ULL < o->watch.sample || Lost(o)) return 0;
    o->watch.sample = now / 10000ULL;
    return 1;
}

static int SchedulerPost(WF_OWNER *o, unsigned slot, ULONGLONG deadline)
{
    WF_SCHED_RING *s = &o->scheduler;
    WF_PACKET_PORT *p = &o->data;
    if (s->next != slot || s->retiring || p->control.length || p->control.ready ||
        (s->staged && s->staged != slot) || p->held || !SchedulerClock(o, deadline) ||
        !SchedulerDescriptor(o, slot, !s->staged) || !WfDataHead(p) || !SchedulerMapping(o) ||
        (p->automatic && RxStep(o, WfRxCheck) == WfRxFailed) ||
        !SchedulerClock(o, deadline)) return 0;
    if (p->taken != p->observed) {
        // Traffic arrived during staging. No pointer has been published.
        // Defer to receive service and revalidate the same immutable slot.
        if (!p->automatic) return 0;
        s->staged = slot;
        return 1;
    }
    s->staged = 0;
    p->control.slot = slot;
    p->control.length = s->command.owner.operation == WfRenewRemove ? 8 : 16;
    // Never publish or overwrite this slot twice, even on uncertain I/O.
    ++s->next;
    return o->source.runtime->publish(o->device, s->next, deadline) == STATUS_SUCCESS &&
           SchedulerClock(o, deadline) && SchedulerDescriptor(o, slot, 0);
}

static int SchedulerOpen(WF_OWNER *o, WF_TRANSPORT *t)
{
    WF_SCHED_RING *s = &o->scheduler;
    WF_QUEUE *q = &o->life.queue;
    WF_QUEUE_PLAN plan;
    if (s->mapping || !t || !t->io.memory || !q->waiting || q->phase != WfQueueOpening ||
        !WfRenewLayout(&o->data, &plan)) return 0;
    const WF_BLOCK *b = &t->io.memory->stage.block[WfCommands];
    if (!WfPortBuffer(b, WfRxBlockCount + WfCommands, WF_COMMAND_ALLOC)) return 0;
    s->mapping = t->request;
    s->epoch = o->data.epoch;
    s->token = NextRequest();
    s->base = o->life.nextTx;
    s->ring = t->io.view(b->handle);
    s->next = WfBootCommands;
    memcpy(s->command.header, plan.request, sizeof(plan.request));
    s->command.header[2] = q->requestIndex;
    memcpy(s->command.body, plan.add, sizeof(plan.add));
    return SchedulerPost(o, WfBootCommands, (q->waitingSince + WF_PACKET_WAIT_MS) * 10000ULL);
}

static int SchedulerOpening(WF_OWNER *o)
{
    WF_SCHED_RING *s = &o->scheduler;
    return o->life.queue.phase == WfQueueOpening &&
           o->life.queue.requestIndex == s->command.header[2] &&
           o->data.control.slot == WfBootCommands && o->data.control.length == 16 &&
           s->next == WfBootCommands + 1 && SchedulerDescriptor(o, WfBootCommands, 0);
}

// The host keeps its ticket across restarts. This pair of counters
// starts at zero for each new mapping and never trusts a truncated SSN.
static int SchedulerCounts(const WF_OWNER *o)
{
    const WF_SCHED_RING *s = &o->scheduler;
    const WF_PACKET_PORT *p = &o->data;
    return s->base == p->baseTx && p->firstTx >= s->base && p->endTx >= p->firstTx &&
           s->published == p->endTx - s->base && s->confirmed == p->firstTx - s->base &&
           s->published - s->confirmed == o->life.pending &&
           p->endTx == o->life.nextTx && s->token && p->scheduler == s->token;
}

// If completions arrived during staging, consider all visible records
// before publishing the TX pointer. This is a veto only. Do not consume,
// acknowledge, repost or promote anything to the software stream.
static int SchedulerReviewRx(WF_PACKET_PORT *p)
{
    if (p->held || p->observed < p->taken || p->observed - p->taken > WF_RX_SEED) return 0;
    for (WF_PACKET_ID i = p->taken; i < p->observed; ++i) {
        unsigned tag = WfDataRxTag(p, i);
        if (!tag) return 0;
        p->fence(p->ctx);
        memcpy(p->copy, WfDataRxBytes(p->rx, (tag - 1u) % WF_RX_SEED), sizeof(p->copy));
        p->fence(p->ctx);
        int ok = WfDataRxTag(p, i) == tag;
        unsigned offset = 0;
        while (ok && offset < WF_RX_PAGE) {
            const unsigned char *r = p->copy + offset;
            unsigned word = WfDword(r);
            if (word == 0x55550000u) break;
            if (!word) {
                ok = WfRenewZero(r, WF_RX_PAGE - offset);
                break;
            }
            unsigned n = 4u + (word & 0x3fffu);
            if (n > WF_RX_PAGE - offset || !WfFwRecord(r, n) || WfInvalidatesRadio(r) ||
                (!r[5] && (r[4] == 1 || r[4] == 2)) || (r[5] == 12 && r[4] == 0xfe)) {
                ok = 0;
                break;
            }
            offset = WfStreamAlign(offset + n);
        }
        memset(p->copy, 0, sizeof(p->copy));
        if (!ok || !offset) return 0;
        // No page can be reposted under this lock. Each recheck adds at
        // most the remaining published credits, bounded by WF_RX_SEED.
        if (i + 1 == p->observed && !WfDataHead(p)) return 0;
    }
    return 1;
}

static int SchedulerSend(WF_OWNER *o, WF_PACKET_ID ticket)
{
    WF_SCHED_RING *s = &o->scheduler;
    WF_PACKET_PORT *p = &o->data;
    WF_LIFE *l = &o->life;
    if (ticket < s->base || ticket - s->base != s->published ||
        p->endTx != ticket + 1 || p->control.length || s->retiring ||
        !WfLifePoll(l, p->epoch, o->watch.sample) || !l->queue.waiting ||
        l->queue.renewing || !WfDataQueueIdentity(p, l) || !SchedulerMapping(o)) return 0;
    ULONGLONG deadline = (l->queue.waitingSince + WF_PACKET_WAIT_MS) * 10000ULL;
    unsigned queue = l->queue.id, position = p->staged;
    unsigned slot = WfTxSlot(WfQueuePosition(&l->queue, ticket));
    p->fence(p->ctx);
    if (!WfDataCheckTx(p, l, ticket) || RxStep(o, WfRxCheck) == WfRxFailed ||
        !WfDataHead(p) || !SchedulerReviewRx(p) || !SchedulerClock(o, deadline)) return 0;
    // Pages visible before this publication cannot confirm this send.
    p->earliest[slot] = p->observed;
    if (o->source.runtime->send(o->device, queue, position, deadline) != STATUS_SUCCESS) return 0;
    ++s->published;
    p->fence(p->ctx);
    return SchedulerClock(o, deadline) && SchedulerMapping(o) &&
           RxStep(o, WfRxCheck) != WfRxFailed && SchedulerCounts(o) &&
           WfDataCheckTx(p, l, ticket);
}

static int SchedulerConfirm(WF_OWNER *o, WF_PACKET_ID first)
{
    WF_SCHED_RING *s = &o->scheduler;
    const WF_PACKET_PORT *p = &o->data;
    if (first < s->base || first - s->base != s->confirmed || first > p->firstTx ||
        p->firstTx - first > WF_PAGE_RECORDS || p->firstTx > p->endTx) return 0;
    s->confirmed += p->firstTx - first;
    return SchedulerCounts(o);
}

// No work item polls for a response. A committed receive page wakes the
// owner. Let the ordinary interrupt drain clear any backlog first.
static void SchedulerWake(WF_OWNER *o)
{
    if (!o->source.runtime || !o->receiving || !o->life.queue.renewing ||
        o->scheduler.retiring || o->renewPending || o->data.held ||
        (o->data.control.length && !o->data.control.ready)) return;
    o->renewPending = TRUE;
    WdfWorkItemEnqueue(o->renewWork);
}
