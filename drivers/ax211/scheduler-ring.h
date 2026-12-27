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
    return stage->published && stage->ready && stage->owner == o->data.rx &&
           WfPortBuffer(b, WfRxBlockCount + WfCommands, WF_COMMAND_ALLOC) &&
           t->io.view(b->handle) == s->ring;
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
        p->held || !SchedulerClock(o, deadline) || !SchedulerDescriptor(o, slot, 1) ||
        !WfDataHead(p) || p->taken != p->observed || !SchedulerMapping(o) ||
        (p->automatic && RxStep(o, WfRxCheck) == WfRxFailed) ||
        !SchedulerClock(o, deadline)) return 0;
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
