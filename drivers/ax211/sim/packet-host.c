// SPDX-License-Identifier: GPL-2.0-only
// Only the user-mode simulator links this shim. No WDK or device interface.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdlib.h>
#include "packet-work.h"
#include "channel.h"
#include "pnvm-wait.h"

_Static_assert(sizeof(WF_PNVM_WAIT) == 40 && offsetof(WF_PNVM_WAIT, request) == 8 &&
               offsetof(WF_PNVM_WAIT, record) == 28, "Check Rust calibration layout");

int WfSimArm(WF_PNVM_WAIT *w, WF_PNVM_ID boot, WF_PNVM_ID request, unsigned tick, unsigned deadline)
{
    return WfPnvmArm(w, boot, request, tick, deadline);
}

int WfSimCapture(WF_PNVM_WAIT *w, WF_PNVM_ID request, unsigned tick,
                 const unsigned char *record, size_t bytes)
{
    return WfPnvmCapture(w, request, tick, record, bytes);
}

int WfSimDispatch(WF_PNVM_WAIT *w, WF_PNVM_ID request, unsigned tick)
{
    return WfPnvmDispatch(w, request, tick);
}

void WfSimCancelCalibration(WF_PNVM_WAIT *w)
{
    WfPnvmStop(w);
}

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

// Fixed synthetic NVM v4 and MCC v6 bodies, each declaring six entries.
// Reject changes even in reserved bytes. This is an exact fixture check
// inside the RAM simulator, never an authorization to operate a radio.
typedef struct {
    unsigned char nvm[WF_NVM_V4_BYTES];
    unsigned char mcc[WF_MCC_HEADER + 6 * 4];
} WF_SIM_CHANNEL;
_Static_assert(sizeof(WF_SIM_CHANNEL) == 512 && offsetof(WF_SIM_CHANNEL, mcc) == 468,
               "Check Rust channel fixture layout");

static int SimChannelMatches(const WF_SIM_CHANNEL *data)
{
    static const WF_SIM_CHANNEL expected = {
        .nvm = {[8]=1, [12]=1, [16]=1, [20]=1, [24]=6, [48]=9, [49]=1},
        .mcc = {[16]=6, [40]=9, [41]=1}
    };
    WF_CHANNEL_REPORT r;
    return data && WfInspectChannel6(data->nvm, sizeof(data->nvm), data->mcc, sizeof(data->mcc), &r)
        && !WfChannelWarnings(&r) && !memcmp(data, &expected, sizeof(expected));
}

WF_PACKET_ID WfSimBoot(WF_LIFE *l, const unsigned char sender[6], const unsigned char peer[6],
                       const unsigned char station[WF_STATION_V1_BYTES],
                       const WF_SIM_CHANNEL *channel, WF_QUEUE_PLAN *plan)
{
    if (!WfLifeEnter(l) || !WfLifeIdentify(l) || !SimChannelMatches(channel)) return 0;
    WF_PACKET_ID epoch = WfLifeOpenPackets(l, sender, peer, 6, 20, plan);
    return epoch && WfLifeBindStation(l, epoch, station, WF_STATION_V1_BYTES, plan) ? epoch : 0;
}

// A refresh can leave the current session alone or withdraw it. There is
// no transition from a closed channel back to an open one.
int WfSimRefreshChannel(WF_LIFE *l, WF_PACKET_ID epoch, const WF_SIM_CHANNEL *channel)
{
    if (!WfStreamCurrent(l, epoch)) return 0;
    if (SimChannelMatches(channel)) return 1;
    return WfLifeRevokeChannel(l, epoch) ? -1 : 0;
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

int WfSimReplyExpired(const WF_LIFE *l, WF_PACKET_ID epoch)
{
    return epoch && l->epoch == epoch && l->expiredTxEpoch == epoch;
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

unsigned WfSimPrepareTx(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID nowMs, const unsigned char *frame,
                        size_t length, unsigned channel, WF_PACKET_ID *issued,
                        WF_TX_PLAN *out, WF_TX_RECORD *record)
{
    return (unsigned)WfLifeTxOne(l, epoch, &nowMs, frame, length, channel, issued, out, record);
}

_Static_assert(sizeof(WF_DELIVERY) == 2384 && offsetof(WF_DELIVERY, resolved) == 8 &&
               offsetof(WF_DELIVERY, packet) == 16, "Check Rust event layout");

unsigned WfSimService(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID nowMs,
                      WF_DELIVERY *out, unsigned budget)
{
    WF_STREAM_WAKE wake, next;
    unsigned written = 0;
    if (SimFlush(l, epoch, &wake) == WfServiceMore)
        WfLifeServiceAt(l, wake, nowMs, out, budget, &written, &next);
    return written;
}

unsigned WfSimPages(WF_LIFE *l)
{
    return l->stream->pages;
}

_Static_assert(sizeof(WF_PACKET) == 2368 && offsetof(WF_PACKET, payload) == 20,
               "Check Rust Packet layout");

_Static_assert(sizeof(WF_RX_POST) == 16, "Check Rust receive descriptor layout");

unsigned WfSimRefill(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID first,
                     WF_RX_POST *posts, unsigned capacity, unsigned *written)
{
    return (unsigned)WfLifeRefill(l, epoch, first, posts, capacity, written);
}
