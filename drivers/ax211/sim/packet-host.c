// SPDX-License-Identifier: GPL-2.0-only
// Only the user-mode simulator links this shim. No WDK or device interface.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdlib.h>
#define WF_SIM_PACKET_GENERATION 1
#include "packet-work.h"
#include "channel.h"
#include "pnvm-wait.h"
#include "queue-renew.h"

#ifdef WF_MAPPED_LAB
#include "mapped-lab.h"
#include <stdio.h>
#endif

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

// The opaque Rust handle points to the first member. The remaining fields
// emulate the data mappings of a new device, with no firmware or BAR.
typedef struct {
    WF_LIFE life;
    WF_PACKET_PORT port;
    WF_RENEW_COMMAND issued;
    WF_RX rx;
    WF_BLOCK data[1 + WF_DATA_SLABS];
    unsigned next;
#ifdef WF_MAPPED_LAB
    int mapped;
#endif
} WF_SIM_PORT;

static int SimAllocate(void *ctx, unsigned bytes, WF_BLOCK *b)
{
    WF_SIM_PORT *s = ctx;
    b->logical = WfDmaAddress(s->next++);
    b->size = bytes;
    b->handle = calloc(1, bytes);
    return b->handle != NULL;
}

static void SimFree(void *ctx, void *handle) { (void)ctx; free(handle); }
static void SimFence(void *ctx) { (void)ctx; } // link mutex serializes both roles
static unsigned char *SimView(void *handle) { return handle; }

static void SimRelease(WF_SIM_PORT *s)
{
    WF_ALLOCATOR a = {s, SimAllocate, SimFree, 0xffffffffu, WF_RX_PAGE};
    memset(&s->port, 0, sizeof(s->port));
    memset(&s->issued, 0, sizeof(s->issued));
    for (unsigned i = 0; i <= WF_DATA_SLABS; ++i) free(s->data[i].handle);
    memset(s->data, 0, sizeof(s->data));
    WfRxDiscard(&s->rx, &a);
    s->next = 0;
}

static int SimOpen(WF_SIM_PORT *s, WF_PACKET_ID epoch, WF_QUEUE_PLAN *plan)
{
    static const unsigned char used[WF_RX_SEED] = {0};
    const WF_REPORT chip = {32, WF_VERSION, 0x7a708086u, 0x00948086u, 0x11, 0x370, 0x10d000, 0};
    WF_ALLOCATOR a = {s, SimAllocate, SimFree, 0xffffffffu, WF_RX_PAGE};
    if (WfRxPrepare(&s->rx, &chip, &a, SimView) != WfRxOk) return 0;
    s->next = WfRxBlockCount + WfDataTables;
    for (unsigned i = 0; i <= WF_DATA_SLABS; ++i)
        if (!SimAllocate(s, i ? WF_DATA_SLAB_BYTES : WF_DATA_TABLE_BYTES, &s->data[i])) return 0;
    if (!WfDataOpen(&s->port, &s->life, epoch, plan, &s->rx, s->data, SimView,
                    0, used, SimFence, s)) return 0;
    memcpy(plan->add, s->port.add, sizeof(plan->add));
    return 1;
}

WF_LIFE *WfSimCreate(void)
{
    static const WF_LIFE_OPS ops = {RamLost, RamOk, RamOk, RamOk, RamOk, RamOffline, RamOk};
    WF_LIFE *l = calloc(1, sizeof(WF_SIM_PORT));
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
        .nvm = {[8]=1, [12]=1, [16]=1, [20]=1, [24]=6, [48]=11, [49]=1},
        .mcc = {[4]='S', [5]='U', [12]=5, [16]=6, [40]=9, [41]=1}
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
    if (!epoch || !WfLifeBindStation(l, epoch, station, WF_STATION_V1_BYTES, plan) ||
        !SimOpen((WF_SIM_PORT *)l, epoch, plan)) return 0;
#ifdef WF_MAPPED_LAB
    ((WF_SIM_PORT *)l)->mapped = WfLabOpen(sender, peer, station);
#endif
    return epoch;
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
                      const unsigned char *wire, size_t bytes, WF_PACKET_ID nowMs)
{
    WF_CAPTURE_RING *ring = &l->stream->capture;
    WF_SIM_PORT *s = (WF_SIM_PORT *)l;
    WF_PACKET_PORT *p = &s->port;
    if (!WfStreamCurrent(l, origin->epoch) || p->epoch != origin->epoch) return WfStreamClosed;
    if (!WfFwRecord(wire, bytes)) return WfStreamInvalid;
    if (WfInvalidatesRadio(wire)) {
        WfLifeDrain(l);
        return WfStreamClosed;
    }
    // Reserve capacity before moving the emulated producer. A retry of
    // the same input must not create a second device completion.
    WF_RECORD_KIND kind = WfStreamClass(wire);
    if (l->stream->count == WF_STREAM_DEPTH || (l->stream->count == WF_STREAM_DEPTH - 1 &&
        (kind == WfRecordRx || kind == WfRecordUnknown))) return WfStreamFull;
    WF_STREAM_CONTEXT checked = *origin;
    WF_PACKET_ID end = p->firstTx;
    if (kind == WfRecordTx) {
        // The simulated producer retains its issue-time generation, even
        // after 65536 sends. Require that proof in addition to the same
        // queue, sequence and descriptor checks as the interrupt worker.
        if (!WfLifeCurrent(l, origin->epoch) || !WfLifePoll(l, origin->epoch, nowMs))
            return WfStreamClosed;
        checked.generation = ~0ULL;
        if (origin->rxTicket == ~0ULL && origin->generation == (end >> 16) &&
            !WfDataMatch(p, l, &end, &checked, wire, (unsigned)bytes)) {
            WfLifeDrain(l);
            return WfStreamClosed;
        }
    }
    unsigned index = (unsigned)(p->taken % WF_RX_SLOTS);
    unsigned slot = index % WF_RX_SEED;
    const WF_RX_TD *td = (const WF_RX_TD *)s->rx.cpu[WfTransfers] + index;
    WF_RX_CD *cd = (WF_RX_CD *)s->rx.cpu[WfCompletions] + index;
    if (td->id != index + 1u || td->address != WfDmaAddress(WfSlab0 + slot / 16u) +
        (slot % 16u) * WF_RX_PAGE) return WfStreamClosed;
    unsigned char *page = s->rx.cpu[WfSlab0 + slot / 16u] + (slot % 16u) * WF_RX_PAGE;
    memcpy(page, wire, bytes);
#ifdef WF_MAPPED_LAB
    if (s->mapped && kind == WfRecordRx) WfLabReceive(origin->rxTicket, page, bytes);
#endif
    cd->id = td->id;
    *(unsigned short *)s->rx.cpu[WfHeads] = (unsigned short)((index + 1u) % WF_RX_SLOTS);
    WF_STREAM_RESULT result = WfDataReceive(p, l, &checked, 1, 1);
    if (result == WfStreamQueued && (kind == WfRecordTx || ring->submitted - ring->taken == WF_CAPTURE_DEPTH)) {
        WF_STREAM_WAKE wake;
        if (SimFlush(l, origin->epoch, &wake) != WfServiceMore) return WfStreamClosed;
        // Never retire an unsignalled capture. Publish the immutable
        // prefix first, then account for progress before returning.
        if (end != p->firstTx && (!WfDataConfirm(p, l, 1, end) ||
            !WfLifePoll(l, origin->epoch, nowMs))) {
            WfLifeDrain(l);
            return WfStreamClosed;
        }
    }
    return (unsigned)result;
}

_Static_assert(sizeof(WF_RENEW_ID) == 40 && sizeof(WF_RENEW_COMMAND) == 88 &&
               offsetof(WF_RENEW_COMMAND, body) == 48 && sizeof(WF_RENEW_REPLY) == 88 &&
               offsetof(WF_RENEW_REPLY, response) == 68, "Check Rust scheduler layout");

int WfSimScheduler(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID first)
{
    WF_SIM_PORT *s = (WF_SIM_PORT *)l;
    return WfLifeCurrent(l, epoch) && l->nextTx == first && WfRenewEnable(&s->port, l, epoch);
}

// Check the triggering frame without reserving it or exposing mapped
// storage. The actual submission still validates the frame independently.
unsigned WfSimCheckRenewTx(WF_LIFE *l, WF_PACKET_ID epoch, const unsigned char *frame,
                           size_t length, unsigned channel)
{
    WF_PACKET_PORT *p = &((WF_SIM_PORT *)l)->port;
    if (!WfLifeCurrent(l, epoch) || !WfRenewDue(p, l) || l->pending || l->queue.renewing)
        return WfPacketClosed;
    WF_PACKET_KIND kind = WfLifeInspectTx(l, frame, length, channel);
#ifdef WF_MAPPED_LAB
    if (((WF_SIM_PORT *)l)->mapped && (kind == WfPacketData || kind == WfPacketAction) &&
        !WfLabRequest(l->nextTx, frame, length)) {
        // Simulator-only result outside WF_PACKET_KIND. No command was
        // submitted and the original queue must not be used again.
        WfLifeDrain(l);
        return 0x100u; // MAPPED_EXHAUSTED in scheduler.rs
    }
#endif
    return (unsigned)kind;
}

// The link mutex owns both endpoints. A copied control command is the
// only input to the independent Rust scheduler, never a mapping or lock.
unsigned WfSimRenew(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID nowMs,
                     const WF_RENEW_REPLY *reply, WF_RENEW_COMMAND *out)
{
    WF_SIM_PORT *s = (WF_SIM_PORT *)l;
    memset(out, 0, sizeof(*out));
    if (!WfLifeCurrent(l, epoch) || !s->port.scheduler) return WfRenewFailed;
    WF_RENEW_STATE state;
    if (!reply) {
        WF_STREAM_WAKE wake;
        if (SimFlush(l, epoch, &wake) == WfServiceClosed) return WfRenewFailed;
        state = WfRenewBegin(&s->port, l, epoch, nowMs);
    } else {
#ifdef WF_MAPPED_LAB
        // Deliver the same allocation (including a rejected queue ID)
        // to the Windows endpoint before accepting the portable reply.
        int decision = -1;
        if (s->mapped && s->issued.owner.operation == WfRenewAdd)
            decision = WfLabAllocate(l->nextTx, s->issued.owner.index, reply->response, reply->bytes);
#endif
        state = WfRenewAccept(&s->port, l, &s->issued, reply, nowMs);
#ifdef WF_MAPPED_LAB
        if (decision >= 0 && state != (decision ? WfRenewDone : WfRenewFailed)) {
            fprintf(stderr, "Integrated test failed: inconsistent queue decisions\n");
            exit(1);
        }
#endif
    }
    if (state == WfRenewIssue) {
        if (!WfRenewCommand(&s->port, l, &s->issued)) return WfRenewAbort(l);
        *out = s->issued;
    } else if (state != WfRenewBusy) memset(&s->issued, 0, sizeof(s->issued));
    return (unsigned)state;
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
#ifdef WF_MAPPED_LAB
    WF_SIM_PORT *s = (WF_SIM_PORT *)l;
    if (s->mapped) {
        WfLabClose();
        s->mapped = 0;
    }
#endif
    if (!l->session) return;
    WfLifeStop(l);
    WfLifeExit(l, 1);
    SimRelease((WF_SIM_PORT *)l);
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
    WF_SIM_PORT *s = (WF_SIM_PORT *)l;
    WF_PACKET_KIND result = WfDataSend(&s->port, l, epoch, &nowMs,
                                       frame, length, channel, issued, out, record);
#ifdef WF_MAPPED_LAB
    if (s->mapped && (result == WfPacketData || result == WfPacketAction))
        WfLabSend(*issued, frame, length, out->bytes, sizeof(out->bytes));
#endif
    return (unsigned)result;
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
    if (written && l->queue.phase == WfQueueReady && !WfDataRetire(&((WF_SIM_PORT *)l)->port, l)) {
        WfLifeDrain(l);
        return 0;
    }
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
