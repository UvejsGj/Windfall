// Passive packet owner, included by lifecycle-kmdf.c only. The ISR never
// reads a pageable stream or takes the wait lock. A queued wake carries
// no saved mapping, producer index or rights across a power transition.
#pragma once

static void FailReceive(WF_OWNER *o)
{
    CloseReceive(o);
    WfLifeDrain(&o->life);
}

static void QueueReceive(WF_OWNER *o)
{
    if (!o->resumeRx) {
        o->resumeRx = TRUE;
        WdfWorkItemEnqueue(o->packetWork);
    }
}

static void ContinueReceive(WF_OWNER *o, WF_RX_EVENT event, int lagging)
{
    if (event == WfRxFailed || Lost(o)) {
        FailReceive(o);
    } else if (event == WfRxMore) {
        o->lag = 0;
        QueueReceive(o);
    } else if (!o->pressure && (lagging || event == WfRxLag)) {
        // DMA status sometimes follows its cause. Recheck without spinning
        // and never let an interrupt storm create an unbounded retry loop.
        if (++o->lag > 4) FailReceive(o);
        else WdfTimerStart(o->packetTimer, WDF_REL_TIMEOUT_IN_MS(1));
    } else o->lag = 0;
}

static void ServiceReceive(WF_OWNER *o)
{
    o->resumeRx = FALSE;
    if (!o->packetAccess || !o->receiving) return;
    WF_PACKET_PORT *p = &o->data;
    if (!WfLifeCurrent(&o->life, p->epoch)) {
        FailReceive(o);
        return;
    }
    WF_RX_EVENT begin = RxStep(o, WfRxBegin);
    if (begin == WfRxFailed) {
        FailReceive(o);
        return;
    }
    o->pressure = FALSE;
    unsigned pages = 0;
    while (pages < WF_RX_BUDGET) {
        WF_STREAM_RESULT result = WfDataReceive(p, &o->life, NULL, 0, 0);
        if (result == WfStreamEmpty) break;
        if (result == WfStreamFull) {
            o->pressure = TRUE;
            break;
        }
        if (result != WfStreamQueued || Lost(o)) {
            FailReceive(o);
            return;
        }
        ++pages;
    }
    WF_RX_EVENT end = RxStep(o, o->pressure ? WfRxPause : WfRxEnd);
    ContinueReceive(o, end, !pages && (begin == WfRxMore || (o->lag && o->lag < 4)));
}

static void WakeReceive(WDFDEVICE device)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    ServiceReceive(o);
    PacketLeave(o);
}

// Explicit opt-in by a mapped provider after the station / queue handshake.
// Do not mix manual receive credits or unresolved sends with automatic RX.
// The link-check provider refuses attachment and can never request this.
static int StartReceive(WDFDEVICE device, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(device);
    WF_PACKET_PORT *p = &o->data;
    PacketEnter(o, 0);
    int ok = 0;
    if (o->packetAccess && !o->receiving && !p->automatic && p->rx &&
        p->epoch == epoch && WfLifeCurrent(&o->life, epoch) && !p->held &&
        !o->life.pending && !o->life.rx->pending && !o->life.stream->count &&
        o->life.stream->capture.submitted == o->life.stream->capture.taken) {
        p->automatic = 1;
        p->published = WF_RX_SEED;
        if (p->taken > WF_RX_SEED || !WfDataHead(p) || p->observed != p->taken) {
            FailReceive(o);
        } else {
            o->receiving = TRUE;
            ContinueReceive(o, RxStep(o, WfRxArm), 0);
            ok = o->receiving;
        }
    }
    PacketLeave(o);
    return ok;
}
