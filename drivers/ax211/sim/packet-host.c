// SPDX-License-Identifier: GPL-2.0-only
// Only the user-mode simulator links this shim. No WDK or device interface.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdlib.h>
#include "packet-life.h"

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
    if (l->tx && l->rx && WfLifeBind(l)) return l;
    free(l->rx);
    free(l->tx);
    free(l);
    return NULL;
}

_Static_assert(sizeof(WF_QUEUE_PLAN) == 68 && offsetof(WF_QUEUE_PLAN, add) == 32,
               "Check Rust queue plan layout");

WF_PACKET_ID WfSimBoot(WF_LIFE *l, const unsigned char sender[6], WF_QUEUE_PLAN *plan)
{
    if (!WfLifeEnter(l) || !WfLifeIdentify(l)) return 0;
    return WfLifeOpenPackets(l, sender, 6, 20, plan);
}

int WfSimConfigure(WF_LIFE *l, WF_PACKET_ID epoch, const unsigned char *reply, size_t bytes)
{
    return WfLifeConfigure(l, epoch, 1, reply, bytes);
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
    free(l->rx);
    free(l->tx);
    free(l);
}

_Static_assert(sizeof(WF_TX_PLAN) == 2392 && offsetof(WF_TX_PLAN, bytes) == 12,
               "Check Rust TxPlan layout");

_Static_assert(sizeof(WF_TX_RECORD) == 260, "Check Rust descriptor layout");

unsigned WfSimPrepareTx(WF_LIFE *l, WF_PACKET_ID epoch, const unsigned char *frame,
                        size_t length, unsigned channel, WF_PACKET_ID expected,
                        WF_TX_PLAN *out, WF_TX_RECORD *record)
{
    WF_PACKET_ID ticket;
    if (l->nextTx != expected) return WfPacketClosed;
    WF_PACKET_KIND kind = WfLifeTx(l, epoch, frame, length, channel, &ticket, out);
    if (kind == WfPacketData || kind == WfPacketAction) {
        // Overwrite the planner output with the copy from the occupied slot.
        if (ticket != expected || !WfTxInspect(l->tx, &l->queue, ticket, record, out)) {
            WfLifeDrain(l);
            return WfPacketClosed;
        }
    }
    return (unsigned)kind;
}

unsigned WfSimComplete(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID ticket,
                       const unsigned char *reply, size_t bytes)
{
    return (unsigned)WfLifeComplete(l, epoch, ticket, reply, bytes);
}

_Static_assert(sizeof(WF_PACKET) == 2368 && offsetof(WF_PACKET, payload) == 20,
               "Check Rust Packet layout");

_Static_assert(sizeof(WF_RX_POST) == 16, "Check Rust receive descriptor layout");

unsigned WfSimPostRx(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID *ticket, WF_RX_POST *post)
{
    return (unsigned)WfLifePostRx(l, epoch, ticket, post);
}

unsigned WfSimDecode(WF_LIFE *l, WF_PACKET_ID epoch, WF_PACKET_ID ticket,
                     const unsigned char *cd, size_t cdBytes, const unsigned char *wire,
                     size_t size, WF_PACKET *packet)
{
    return (unsigned)WfLifeRx(l, epoch, ticket, cd, cdBytes, wire, size, packet);
}
