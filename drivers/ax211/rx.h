// AX211 So/GF queue zero. All values in device memory are little endian.
// WDF common buffers stay CPU-owned throughout this driver milestone.
// No function in this file publishes a pointer or producer index to the NIC.
#pragma once
#include <stddef.h>
#include <string.h>
#include "probe.h"
#include "session.h"
#include "bootstrap.h"

#define WF_RX_SLOTS 4096u
#define WF_RX_PAGE 4096u
#define WF_RX_SLAB_PAGES 16u
#define WF_RX_SLABS 8u
#define WF_RX_SEED (WF_RX_SLAB_PAGES * WF_RX_SLABS)
#define WF_RX_TD_BYTES (16u * WF_RX_SLOTS)
#define WF_RX_CD_BYTES (32u * WF_RX_SLOTS)
#define WF_RX_MAX_BLOCK WF_RX_CD_BYTES

enum { WfTransfers, WfCompletions, WfHeads, WfPeripheral, WfSlab0,
       WfRxBlockCount = WfSlab0 + WF_RX_SLABS };

typedef struct {
    unsigned short id, reserved[3];
    WF_U64 address;
} WF_RX_TD;

typedef struct {
    unsigned reserved;
    unsigned short id;
    unsigned char flags, padding[25];
} WF_RX_CD;

typedef char WF_RX_TD_SIZE[sizeof(WF_RX_TD) == 16 && offsetof(WF_RX_TD, address) == 8 ? 1 : -1];
typedef char WF_RX_CD_SIZE[sizeof(WF_RX_CD) == 32 && offsetof(WF_RX_CD, id) == 4 &&
                           offsetof(WF_RX_CD, flags) == 6 ? 1 : -1];
typedef char WF_RX_BATCH[WF_RX_SEED < WF_RX_SLOTS && WF_RX_SEED % 8 == 0 ? 1 : -1];

typedef struct {
    WF_BLOCK blocks[WfRxBlockCount];
    unsigned char *cpu[WfRxBlockCount];
    unsigned count, prepared, aliveSeen; // zero or the consumed one-based tag
} WF_RX;

typedef unsigned char *(*WF_CPU_VIEW)(void *handle);
typedef enum { WfRxOk, WfRxBadState, WfRxWrongChip, WfRxAllocation, WfRxBadMapping } WF_RX_RESULT;

static inline unsigned WfRxBytes(unsigned index)
{
    if (index == WfTransfers) return WF_RX_TD_BYTES;
    if (index == WfCompletions) return WF_RX_CD_BYTES;
    if (index == WfHeads || index == WfPeripheral) return WF_RX_PAGE;
    return index < WfRxBlockCount ? WF_RX_SLAB_PAGES * WF_RX_PAGE : 0;
}

static inline int WfRxTarget(const WF_REPORT *report)
{
    return WfValidReply(report, sizeof(*report)) &&
        WfMacType(report->hardwareRevision) == WF_MAC_TYPE &&
        WfRfType(report->rfId) == WF_RF_TYPE;
}

static inline int WfValidRxReply(const WF_RX_REPORT *r, size_t bytes)
{
    return r && bytes == sizeof(*r) && r->size == sizeof(*r) && r->version == 1 &&
        WfRxTarget(&r->identity) && r->slots == WF_RX_SLOTS && r->prepared == WF_RX_SEED;
}

// Only valid before hardware handoff. A future live queue must first mask
// interrupts, drain callbacks and prove DMA idle before reusing this path.
static inline void WfRxDiscard(WF_RX *rx, const WF_ALLOCATOR *a)
{
    rx->prepared = 0;
    rx->aliveSeen = 0;
    while (rx->count) {
        unsigned i = --rx->count;
        void *handle = rx->blocks[i].handle;
        WF_BLOCK empty = {0};
        rx->blocks[i] = empty;
        rx->cpu[i] = NULL;
        if (handle) a->release(a->context, handle);
    }
}

static inline WF_RX_RESULT WfRxPrepare(WF_RX *rx, const WF_REPORT *report,
                                       const WF_ALLOCATOR *a, WF_CPU_VIEW view)
{
    if (!rx || rx->count || rx->prepared || !a || !a->allocate || !a->release ||
        !view || !a->lastAddress || a->alignment != WF_RX_PAGE) return WfRxBadState;
    if (!WfRxTarget(report)) return WfRxWrongChip;

    for (unsigned i = 0; i < WfRxBlockCount; ++i) {
        unsigned bytes = WfRxBytes(i);
        WF_BLOCK *block = &rx->blocks[i];
        if (!a->allocate(a->context, bytes, block)) {
            WfRxDiscard(rx, a);
            return WfRxAllocation;
        }
        ++rx->count;
        if (!WfBlockValid(a, rx->blocks, i, block, bytes) ||
            !(rx->cpu[i] = view(block->handle)) || ((size_t)rx->cpu[i] & 7u)) {
            WfRxDiscard(rx, a);
            return WfRxBadMapping;
        }
        memset(rx->cpu[i], 0, bytes);
    }

    // Seed only a bounded prefix. Tags start at 1. Leave the unused TDs,
    // all completion entries, index storage and reserved fields zeroed.
    WF_RX_TD *td = (WF_RX_TD *)rx->cpu[WfTransfers];
    for (unsigned i = 0; i < WF_RX_SEED; ++i) {
        const WF_BLOCK *slab = &rx->blocks[WfSlab0 + i / WF_RX_SLAB_PAGES];
        td[i].id = (unsigned short)(i + 1u);
        td[i].address = slab->logical + (i % WF_RX_SLAB_PAGES) * WF_RX_PAGE;
    }
    rx->prepared = WF_RX_SEED;
    return WfRxOk;
}

// Called after the first identity sample. Check again after allocating, as
// the device may have disappeared or changed while Windows was allocating.
static inline WF_RX_RESULT WfRxEnter(WF_SESSION *session, const WF_BUS *bus, WF_RX *rx,
                                     const WF_ALLOCATOR *a, WF_CPU_VIEW view)
{
    if (!session || !session->registers || !bus || !bus->read ||
        !rx || rx->count || rx->prepared) return WfRxBadState;
    WF_REPORT initial = session->snapshot;
    WF_RX_RESULT result = WfRxPrepare(rx, &initial, a, view);
    if (result == WfRxOk) {
        if (WfStartSession(session, bus) == WfOk &&
            session->snapshot.hardwareRevision == initial.hardwareRevision &&
            session->snapshot.rfId == initial.rfId) return WfRxOk;
        WfRxDiscard(rx, a);
        result = WfRxWrongChip;
    }
    WfSleepSession(session);
    return result;
}

// Decode only a completed, synchronized, host-owned snapshot. Never trust
// a device-supplied pointer. No hardware completion is polled in this build.
typedef struct { unsigned sku[3]; } WF_ALIVE;
#define WF_ALIVE_BYTES 144u
#define WF_ALIVE_SKU 116u

static inline int WfDecodeAlive(const unsigned char *packet, size_t bytes,
                                unsigned version, WF_ALIVE *out)
{
    WF_ALIVE result = {0};
    if (!out) return 0;
    *out = result;
    // 4-byte length/flags, 4-byte short command header, v6 payload.
    if (!packet || version != WF_ALIVE_VERSION || bytes < 8 + WF_ALIVE_BYTES ||
        (WfDword(packet) & 0x003f3fffu) != 4 + WF_ALIVE_BYTES || // queue zero
        packet[4] != 1 || packet[5] != 0 ||
        packet[8] != 0xfe || packet[9] != 0xca) return 0;
    for (unsigned i = 0; i < 3; ++i)
        result.sku[i] = WfDword(packet + 8 + WF_ALIVE_SKU + i * 4);
    if (!(result.sku[0] | result.sku[1] | result.sku[2])) return 0;
    *out = result;
    return 1;
}

// Caller must own the queue and have verified the producer advanced.
// Only a single complete ALIVE is supported per prepared queue. Convert
// the returned tag to a CPU view, never a device-provided address.
static inline int WfRxTakeAlive(WF_RX *rx, unsigned slot, unsigned version, WF_ALIVE *out)
{
    WF_ALIVE empty = {0};
    if (!out) return 0;
    *out = empty;
    if (!rx || rx->aliveSeen || rx->count != WfRxBlockCount ||
        rx->prepared != WF_RX_SEED || slot >= WF_RX_SLOTS) return 0;
    const WF_RX_CD *cd = (const WF_RX_CD *)rx->cpu[WfCompletions];
    if (!cd || cd[slot].flags) return 0;
    unsigned id = cd[slot].id;
    if (!id || id > rx->prepared) return 0;
    unsigned page = id - 1u;
    const unsigned char *slab = rx->cpu[WfSlab0 + page / WF_RX_SLAB_PAGES];
    if (!slab || !WfDecodeAlive(slab + (page % WF_RX_SLAB_PAGES) * WF_RX_PAGE,
                                WF_RX_PAGE, version, out)) return 0;
    rx->aliveSeen = id;
    return 1;
}
