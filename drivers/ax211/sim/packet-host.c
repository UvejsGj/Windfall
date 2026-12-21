// SPDX-License-Identifier: GPL-2.0-only
// Only the user-mode simulator links this shim. No WDK or device interface.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdlib.h>
#include "packet-work.h"

// The Rust firmware model checks startup first. These callbacks only model
// transitions, without opening any device or running the KMDF backend.
static int RamOk(void *p) { return p != NULL; }
static int RamLost(void *p) { (void)p; return 0; }
static int RamOffline(void *p, int powered) { (void)powered; return RamOk(p); }

WF_LIFE *WfSimCreate(void)
{
    static const WF_LIFE_OPS ops = {RamLost, RamOk, RamOk, RamOk, RamOk, RamOffline, RamOk};
    WF_LIFE *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->ops = &ops;
    l->owner = l;
    l->tx = calloc(1, sizeof(*l->tx));
    l->rx = calloc(1, sizeof(*l->rx));
    l->stream = calloc(1, sizeof(*l->stream));
    if (l->tx && l->rx && l->stream && WfLifeBind(l)) return l;
    free(l->stream);
    free(l->rx);
    free(l->tx);
    free(l);
    return NULL;
}

_Static_assert(sizeof(WF_QUEUE_PLAN) == 76 && offsetof(WF_QUEUE_PLAN, request) == 32 &&
               offsetof(WF_QUEUE_PLAN, add) == 40,
               "Check Rust queue plan layout");

WF_PACKET_ID WfSimBoot(WF_LIFE *l, const unsigned char sender[6], const unsigned char peer[6],
                       const unsigned char station[WF_STATION_V1_BYTES], WF_QUEUE_PLAN *plan)
{
    if (!WfLifeEnter(l) || !WfLifeIdentify(l)) return 0;
    WF_PACKET_ID epoch = WfLifeOpenPackets(l, sender, peer, 6, 20, plan);
    return epoch && WfLifeBindStation(l, epoch, station, WF_STATION_V1_BYTES, plan) ? epoch : 0;
}

int WfSimRevoke(WF_LIFE *l, WF_PACKET_ID epoch)
{
    return WfLifeRevokeChannel(l, epoch);
}

_Static_assert(sizeof(WF_STREAM_CONTEXT) == 64 && offsetof(WF_STREAM_CONTEXT, cd) == 24 &&
               offsetof(WF_STREAM_CONTEXT, phyAccepted) == 56, "Check Rust origin layout");

// The producer injects a completion interrupt for each full burst. A
// consumer also flushes a partial burst before reading the stream.
static WF_SERVICE_RESULT SimFlush(WF_LIFE *l, WF_PACKET_ID epoch, WF_STREAM_WAKE *wake)
{
    WF_CAPTURE_HEAD head = WfCaptureHead(epoch, l->stream->capture.submitted);
    WF_PACKET_WORK work = {0};
    if (WfWorkSignal(&work, l, head, 0) == WfNoticeClosed) return WfServiceClosed;
    // The link mutex excludes other producers. Complete the same bounded
    // passes synchronously here. Only the KMDF library schedules callbacks.
    while (work.queued) WfWorkRun(&work, l);
    return WfLifeWake(l, epoch, wake);
}

unsigned WfSimEnqueue(WF_LIFE *l, const WF_STREAM_CONTEXT *origin,
                      const unsigned char *wire, size_t bytes)
{
    WF_CAPTURE_RING *ring = &l->stream->capture;
    WF_CAPTURE_OWNER owner = WfCaptureOwner(origin->epoch, ring->submitted);
    WF_STREAM_RESULT result = WfLifeCapture(l, &owner, origin, 1, wire, bytes);
    if (result == WfStreamQueued && ring->submitted - ring->taken == WF_CAPTURE_DEPTH) {
        WF_STREAM_WAKE wake;
        if (SimFlush(l, origin->epoch, &wake) != WfServiceMore) return WfStreamClosed;
    }
    return (unsigned)result;
}

int WfSimPoll(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID nowMs)
{
    return WfLifePoll(l, epoch, nowMs);
}

void WfSimStop(WF_LIFE *l)
{
    if (!l->session) return;
    WfLifeStop(l);
    WfLifeExit(l, 1);
}

void WfSimDestroy(WF_LIFE *l)
{
    WfSimStop(l);
    WfLifeRelease(l);
    free(l->stream);
    free(l->rx);
    free(l->tx);
    free(l);
}

_Static_assert(sizeof(WF_TX_PLAN) == 2392 && offsetof(WF_TX_PLAN, bytes) == 12,
               "Check Rust TxPlan layout");

_Static_assert(sizeof(WF_TX_RECORD) == 260, "Check Rust descriptor layout");

unsigned WfSimPrepareTx(WF_LIFE *l, WF_PACKET_ID epoch, const unsigned char *frame,
                        size_t length, unsigned channel, WF_PACKET_ID *issued,
                        WF_TX_PLAN *out, WF_TX_RECORD *record)
{
    WF_PACKET_KIND kind = WfLifeTx(l, epoch, frame, length, channel, issued, out);
    if (kind == WfPacketData || kind == WfPacketAction) {
        // Overwrite the planner output with the copy from the occupied slot.
        if (!WfTxInspect(l->tx, &l->queue, *issued, record, out)) {
            WfLifeDrain(l);
            return WfPacketClosed;
        }
    }
    return (unsigned)kind;
}

_Static_assert(sizeof(WF_DELIVERY) == 2384 && offsetof(WF_DELIVERY, resolved) == 8 &&
               offsetof(WF_DELIVERY, packet) == 16, "Check Rust event layout");

unsigned WfSimService(WF_LIFE *l, WF_PACKET_ID epoch, WF_DELIVERY *out, unsigned budget)
{
    WF_STREAM_WAKE wake, next;
    unsigned written = 0;
    if (SimFlush(l, epoch, &wake) == WfServiceMore)
        WfLifeService(l, wake, out, budget, &written, &next);
    return written;
}

unsigned WfSimPages(WF_LIFE *l)
{
    return l->stream->pages;
}

_Static_assert(sizeof(WF_PACKET) == 2368 && offsetof(WF_PACKET, payload) == 20,
               "Check Rust Packet layout");

_Static_assert(sizeof(WF_RX_POST) == 16, "Check Rust receive descriptor layout");

unsigned WfSimPostRx(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID *ticket, WF_RX_POST *post)
{
    return (unsigned)WfLifePostRx(l, epoch, ticket, post);
}
