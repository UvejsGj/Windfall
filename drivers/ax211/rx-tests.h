// Host-only tests for the receive code shared with the WDK build.
#pragma once
#include <stdlib.h>
#include "rx.h"

typedef struct {
    void *stack[WfRxBlockCount];
    unsigned live, failAt, fault, errors;
} RX_POOL;

static int RxAlloc(void *context, unsigned bytes, WF_BLOCK *out)
{
    RX_POOL *pool = context;
    unsigned i = pool->live;
    if (i >= WfRxBlockCount || i == pool->failAt) return 0;
    void *memory = malloc(bytes);
    if (!memory) return 0;
    memset(memory, 0xa5, bytes);
    pool->stack[pool->live++] = memory;
    out->handle = memory;
    out->size = bytes;
    out->logical = 0x100000000ULL + i * WF_RX_MAX_BLOCK;
    if (i == WfRxBlockCount - 1) {
        if (pool->fault == 1) ++out->logical;
        if (pool->fault == 2) out->logical = 0x100001000ULL;
        if (pool->fault == 3) out->logical = ~0xfffULL;
        if (pool->fault == 4) --out->size;
    }
    return 1;
}

static void RxFree(void *context, void *handle)
{
    RX_POOL *pool = context;
    if (!pool->live || pool->stack[pool->live - 1] != handle) {
        ++pool->errors;
        return;
    }
    pool->stack[--pool->live] = NULL;
    free(handle);
}

static unsigned char *RxView(void *handle) { return handle; }
static unsigned char *RxMissing(void *handle) { (void)handle; return NULL; }

static int RxZero(const unsigned char *start, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) if (start[i]) return 0;
    return 1;
}

static void RxFixture(unsigned char *p)
{
    // Explicit wire offsets, independent of the decoder's constants.
    memset(p, 0, 152);
    p[0] = 148;
    p[4] = 1;
    p[8] = 0xfe;
    p[9] = 0xca;
    p[124] = 42;
    p[128] = 2;
}

static int RxNotifications(WF_RX *rx)
{
    WF_ALIVE out = {0};
    unsigned char *p = rx->cpu[WfRxBlockCount - 1] + 15 * WF_RX_PAGE;
    WF_RX_CD *cd = (WF_RX_CD *)rx->cpu[WfCompletions];
    const unsigned slot = WF_RX_SLOTS - 1;
    RxFixture(p);
    for (size_t bytes = 0; bytes < 152; ++bytes) {
        out.sku[0] = 123;
        CHECK(!WfDecodeAlive(p, bytes, 6, &out) && !out.sku[0]);
    }
    CHECK(WfDecodeAlive(p, 152, 6, &out));
    CHECK(out.sku[0] == 42 && out.sku[1] == 2 && !out.sku[2]);
    CHECK(!WfRxTakeAlive(rx, slot, 6, &out) && !out.sku[0]);
    cd[slot].id = WF_RX_SEED + 1;
    CHECK(!WfRxTakeAlive(rx, slot, 6, &out));
    cd[slot].id = WF_RX_SEED;
    cd[slot].flags = 1;
    CHECK(!WfRxTakeAlive(rx, slot, 6, &out));
    cd[slot].flags = 0;
    CHECK(!WfRxTakeAlive(rx, WF_RX_SLOTS, 6, &out));
    CHECK(!WfRxTakeAlive(rx, slot, 5, &out));
    unsigned offsets[] = {0, 1, 2, 4, 5, 8, 9};
    for (unsigned i = 0; i < ARRAYSIZE(offsets); ++i) {
        p[offsets[i]] ^= 1;
        CHECK(!WfRxTakeAlive(rx, slot, 6, &out));
        p[offsets[i]] ^= 1;
    }
    memset(p + 124, 0, 12);
    CHECK(!WfRxTakeAlive(rx, slot, 6, &out));
    RxFixture(p);
    p[135] = 0x82;
    CHECK(WfRxTakeAlive(rx, slot, 6, &out));
    CHECK(out.sku[0] == 42 && out.sku[1] == 2 && out.sku[2] == 0x82000000u);
    CHECK(!WfRxTakeAlive(rx, slot, 6, &out));
    CHECK(!out.sku[0] && !out.sku[1] && !out.sku[2]);
    return 0;
}

static int RxTests(unsigned char *pci)
{
    const WF_BUS bus = {SimMap, SimRead, SimUnmap};
    RX_POOL pool = {0};
    WF_SESSION s = {0};
    WF_RX rx = {0};
    WF_ALLOCATOR a = {&pool, RxAlloc, RxFree, ~0ULL, WF_RX_PAGE};
    CHECK(WfPrepareSession(&s, &bus, pci, WF_PCI_BYTES, 1, 0x1000, 4096) == WfOk);
    sim.rev = 0x370;
    sim.rf = 0x10e000;
    CHECK(WfStartSession(&s, &bus) == WfOk);
    CHECK(WfRxEnter(&s, &bus, &rx, &a, RxView) == WfRxWrongChip);
    CHECK(!s.snapshot.size && !pool.live);
    sim.rf = 0x10d000;
    for (pool.failAt = 0; pool.failAt < WfRxBlockCount; ++pool.failAt) {
        CHECK(WfStartSession(&s, &bus) == WfOk);
        CHECK(WfRxEnter(&s, &bus, &rx, &a, RxView) == WfRxAllocation);
        CHECK(!s.snapshot.size && !rx.count && !rx.prepared && !pool.live && !pool.errors);
    }
    for (pool.fault = 0; pool.fault <= 4; ++pool.fault) {
        CHECK(WfStartSession(&s, &bus) == WfOk);
        CHECK(WfRxEnter(&s, &bus, &rx, &a, pool.fault ? RxView : RxMissing) == WfRxBadMapping);
        CHECK(!rx.count && !pool.live && !pool.errors);
    }
    pool.fault = 0;
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(WfStartSession(&s, &bus) == WfOk);
        sim.rev = i ? 0xffffffffu : 0x371;
        CHECK(WfRxEnter(&s, &bus, &rx, &a, RxView) == WfRxWrongChip);
        CHECK(!s.snapshot.size && !rx.count && !pool.live && !pool.errors);
        sim.rev = 0x370;
    }
    for (unsigned cycle = 0; cycle < 64; ++cycle) {
        CHECK(WfStartSession(&s, &bus) == WfOk);
        CHECK(WfRxEnter(&s, &bus, &rx, &a, RxView) == WfRxOk);
        CHECK(WfRxEnter(&s, &bus, &rx, &a, RxView) == WfRxBadState);
        CHECK(pool.live == 12 && rx.prepared == 128 && !rx.aliveSeen);
        WF_RX_REPORT r = {s.snapshot, sizeof(r), 1, WF_RX_SLOTS, rx.prepared};
        CHECK(WfValidRxReply(&r, 48) && !WfValidRxReply(&r, 47));
        r.version = 2;
        CHECK(!WfValidRxReply(&r, 48));
        r.version = 1;
        r.identity.radioReady = 1;
        CHECK(!WfValidRxReply(&r, 48));
        WF_RX_TD *td = (WF_RX_TD *)rx.cpu[WfTransfers];
        for (unsigned i = 0; i < 128; ++i) {
            CHECK(td[i].id == i + 1 && RxZero((unsigned char *)td[i].reserved, 6));
            CHECK(td[i].address == 0x100000000ULL + (4 + i / 16) * 131072 + (i % 16) * 4096);
        }
        CHECK(RxZero((unsigned char *)&td[128], (4096 - 128) * 16));
        for (unsigned i = 1; i < WfRxBlockCount; ++i)
            CHECK(RxZero(rx.cpu[i], rx.blocks[i].size));
        CHECK(RxNotifications(&rx) == 0);
        WfSleepSession(&s);
        WfRxDiscard(&rx, &a);
        WfRxDiscard(&rx, &a);
        CHECK(!rx.count && !rx.prepared && !rx.aliveSeen && !pool.live && !pool.errors);
    }
    WfReleaseSession(&s, &bus);
    CHECK(!sim.invalid && !s.registers);
    puts("PASS: 12 receive allocation failures, 64 receive power cycles and synthetic ALIVE v6.");
    return 0;
}
