// Included only in the passive KMDF packet owner. One queued wake owns
// at most REMOVE and ADD. No provider command runs under either lock.
#pragma once

static int CanRenew(WF_OWNER *o)
{
    if (!o->packetAccess || !o->receiving || !o->data.duplex || !o->source.renew ||
        !o->watch.epoch || o->watch.epoch != o->data.epoch) return 0;
    if (RxStep(o, WfRxCheck) == WfRxFailed || Lost(o)) {
        FailReceive(o);
        return 0;
    }
    return 1;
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
    for (unsigned op = WfRenewRemove; op <= WfRenewAdd; ++op) {
        WF_RENEW_COMMAND command;
        WF_RENEW_REPLY reply = {0};
        if (o->life.queue.renewing != op || !WfRenewCommand(&o->data, &o->life, &command)) {
            FailReceive(o);
            break;
        }
        PacketLeave(o);
        NTSTATUS status = o->source.renew(device, &command, deadline, &reply);
        PacketEnter(o, 0);
        if (!CanRenew(o)) break;
        if (status != STATUS_SUCCESS) {
            FailReceive(o);
            break;
        }
        WF_RENEW_STATE state = WfRenewAccept(&o->data, &o->life, &command, &reply, o->watch.sample);
        if (state == WfRenewFailed) {
            FailReceive(o);
            break;
        }
        if (state != WfRenewIssue) break;
    }
    PacketLeave(o);
}
