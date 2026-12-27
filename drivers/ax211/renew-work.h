// Included only in the passive KMDF packet owner. One queued wake owns
// at most REMOVE and ADD. Blocking calls run outside both locks.
#pragma once

static int CanRenew(WF_OWNER *o)
{
    if (!o->packetAccess || !o->receiving || !o->data.duplex || (!o->source.renew && !o->source.runtime) ||
        !o->watch.epoch || o->watch.epoch != o->data.epoch) return 0;
    if (RxStep(o, WfRxCheck) == WfRxFailed || Lost(o)) {
        FailReceive(o);
        return 0;
    }
    return 1;
}

// Scanning the mapped table can take time even with the packet lock
// held. Recheck after the scan, before dispatch and before releasing
// the lock on a replacement queue. ADD cannot reset the REMOVE budget.
static int RenewInTime(WF_OWNER *o, ULONGLONG deadline)
{
    ULONGLONG now = KeQueryInterruptTime();
    if (now >= deadline || now / 10000ULL < o->watch.sample) return 0;
    o->watch.sample = now / 10000ULL;
    return RxStep(o, WfRxCheck) != WfRxFailed && !Lost(o);
}

// REMOVE confirms the scheduler command only. A separate provider must
// observe retirement, keyed by the mapping, the issued slot and host ID.
// No packet view survives the unlock. D0 exit closes access and joins us.
static int SchedulerRetired(WF_OWNER *o, const WF_RENEW_COMMAND *issued,
                            unsigned slot, ULONGLONG deadline, WF_RENEW_REPLY *reply)
{
    WF_SCHED_RING *s = &o->scheduler;
    WF_SCHED_FENCE proof = {0};
    WF_PACKET_ID request = NextRequest();
    if (!request || !SchedulerCounts(o) || s->confirmed != s->published) return 0;
    s->retiring = 1;
    PacketLeave(o);
    NTSTATUS status = Lost(o) ? STATUS_DEVICE_REMOVED :
        o->source.runtime->retire(o->device, request, deadline, &proof);
    PacketEnter(o, 0);
    if (!CanRenew(o) || !s->retiring) return 0;
    s->retiring = 0;
    if (status != STATUS_SUCCESS || !RenewInTime(o, deadline) ||
        proof.mapping != s->mapping || proof.slot != slot || proof.serial <= s->fence ||
        proof.stopped != 1 || proof.request != request || !SchedulerCounts(o) ||
        proof.queue != issued->owner.previous || proof.position != issued->owner.position ||
        proof.producer != s->published || proof.consumer != s->confirmed ||
        proof.consumer != proof.producer || issued->owner.boundary != o->life.nextTx ||
        !SchedulerDescriptor(o, slot, 0)) return 0;
    s->fence = proof.serial;
    reply->producer = s->base + proof.producer;
    reply->consumer = s->base + proof.consumer;
    reply->stopped = proof.stopped;
    reply->fenced = 1;
    return 1;
}

static int SchedulerContinue(WF_OWNER *o, ULONGLONG deadline)
{
    WF_SCHED_RING *s = &o->scheduler;
    WF_PACKET_PORT *p = &o->data;
    WF_LIFE *l = &o->life;
    WF_SCHED_RESPONSE *c = &p->control;
    if (s->retiring || p->scheduler != s->token || !SchedulerMapping(o) ||
        !WfDataQueueIdentity(p, l) || !SchedulerCounts(o) || !WfDataHead(p)) return 0;
    // A new page may appear between scheduling and executing the wake.
    // Resume only after it has been admitted by the normal IRQ path.
    if (p->held || p->observed != p->taken) return 1;
    unsigned changes = (unsigned)((l->queue.first - p->baseTx) / WF_QUEUE_SPAN);
    unsigned slot = WfBootCommands + 2u * changes + l->queue.renewing;
    if (c->length) {
        WF_RENEW_COMMAND issued = s->command;
        WF_RENEW_REPLY reply = {0};
        reply.owner = issued.owner;
        if (c->ready != 1 || s->next != slot + 1 || c->slot != slot ||
            !WfDataControl(c, c->reply, c->length) ||
            !SchedulerDescriptor(o, slot, 0) || !RenewInTime(o, deadline)) return 0;
        if (l->queue.renewing == WfRenewRemove) {
            if (c->length != 8 || !SchedulerRetired(o, &issued, slot, deadline, &reply)) return 0;
        } else {
            if (l->queue.renewing != WfRenewAdd || c->length != sizeof(reply.response)) return 0;
            reply.bytes = c->length;
            memcpy(reply.response, c->reply, sizeof(reply.response));
            reply.response[6] = (unsigned char)issued.owner.index;
        }
        WF_RENEW_STATE state = WfRenewAccept(p, l, &issued, &reply, o->watch.sample);
        if ((state != WfRenewIssue && state != WfRenewDone) || !RenewInTime(o, deadline)) return 0;
        memset(c, 0, sizeof(*c));
        memset(&s->command, 0, sizeof(s->command));
        if (state == WfRenewDone) return 1;
        ++slot;
        if (!WfDataHead(p)) return 0;
        if (p->held || p->observed != p->taken) return 1;
    }
    if (!WfRenewCommand(p, l, &s->command) || !RenewInTime(o, deadline)) return 0;
    return SchedulerPost(o, slot, deadline);
}

_Use_decl_annotations_
static VOID RenewQueue(WDFWORKITEM work)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(work);
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    if (!o->renewPending || !CanRenew(o)) {
        PacketLeave(o);
        return;
    }
    o->renewPending = FALSE;
    ULONGLONG deadline = (o->life.queue.waitingSince + WF_PACKET_WAIT_MS) * 10000ULL;
    if (o->source.runtime) {
        if (!SchedulerContinue(o, deadline) && o->receiving) FailReceive(o);
        PacketLeave(o);
        return;
    }
    for (unsigned op = WfRenewRemove; op <= WfRenewAdd; ++op) {
        WF_RENEW_COMMAND command;
        WF_RENEW_REPLY reply = {0};
        if (o->life.queue.renewing != op || !WfRenewCommand(&o->data, &o->life, &command) ||
            !RenewInTime(o, deadline)) {
            FailReceive(o);
            break;
        }
        PacketLeave(o);
        NTSTATUS status = Lost(o) ? STATUS_DEVICE_REMOVED :
                          o->source.renew(device, &command, deadline, &reply);
        PacketEnter(o, 0);
        if (!CanRenew(o)) break;
        if (status != STATUS_SUCCESS) {
            FailReceive(o);
            break;
        }
        WF_RENEW_STATE state = WfRenewAccept(&o->data, &o->life, &command, &reply, o->watch.sample);
        if (state == WfRenewFailed || !RenewInTime(o, deadline)) {
            FailReceive(o);
            break;
        }
        if (state != WfRenewIssue) break;
    }
    PacketLeave(o);
}
