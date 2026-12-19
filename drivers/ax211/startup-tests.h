#pragma once
#include "startup-host.h"

typedef struct {
    unsigned cause, mask, ctrl, rev, rf, flow, posted, fences, ops, failAt, invalid, dead;
    unsigned writes[16], values[16], n;
} IRQ_FIXTURE;

static int TestAccess(IRQ_FIXTURE *f)
{
    if (f->dead) ++f->invalid;
    if (++f->ops == f->failAt) f->dead = 1;
    return !f->dead;
}

static int TestReadCsr(void *context, unsigned offset, unsigned *value)
{
    IRQ_FIXTURE *f = context;
    if (!TestAccess(f)) return 0;
    switch (offset) {
    case 0x28: *value = f->rev; break;
    case 0x9c: *value = f->rf; break;
    case 0: *value = f->ctrl; break;
    case 8: *value = f->cause; break;
    default: ++f->invalid; return 0;
    }
    return 1;
}

static int TestWriteCsr(void *context, unsigned offset, unsigned value)
{
    IRQ_FIXTURE *f = context;
    if (!TestAccess(f)) return 0;
    if (f->n < ARRAYSIZE(f->writes)) {
        f->writes[f->n] = offset;
        f->values[f->n++] = value;
    }
    switch (offset) {
    case 0: f->ctrl = value; break;
    case 8: f->cause &= ~value; break;
    case 12: f->mask = value; break;
    case 16: f->flow = value; break;
    case 0x118: case 0x11c: case 0x120: case 0x124: case 0x128: break;
    case 0x1c80: f->posted += value; break;
    default: ++f->invalid; return 0;
    }
    return 1;
}

static void TestFence(void *context) { ++((IRQ_FIXTURE *)context)->fences; }

static size_t StartupFixture(unsigned char *fw)
{
    WfStore32(fw + 4, 0x0a4c5749);
    size_t n = 88;
    n += AddRecord(fw + n, 36, 12, 89);
    WfStore32(fw + n - 8, 0x5afa0ea1u);
    n += AddRecord(fw + n, 27, 4, 2);
    n += AddRecord(fw + n, 58, 12, 0x010d0037);
    n += AddRecord(fw + n, 48, 4, 0x06000001);
    const unsigned counts[] = {15, 17, 26};
    for (unsigned g = 0; g < 3; ++g) {
        if (g) n += AddRecord(fw + n, 19, 8, g == 1 ? WF_CPU_SPLIT : WF_PAGING_SPLIT);
        for (unsigned i = 0; i < counts[g]; ++i) {
            n += AddRecord(fw + n, 19, 8, i + 1);
            WfStore32(fw + n - 4, 100 * (g + 1) + i);
        }
    }
    n += AddRecord(fw + n, 52, WF_IML_BYTES, 0xabcdefff);
    fw[n - 1] = 0x39;
    return n;
}

static int StartupTests(const unsigned char *pci)
{
    CHECK(WfVectorAllowed(WfIntx, 0, 0, 0));
    CHECK(WfVectorAllowed(WfOneMsi, 2, 2, 1));
    CHECK(!WfVectorAllowed(WfUnknownMode, 2, 2, 1));
    CHECK(!WfVectorAllowed(WfOneMsi, 2, 2, 2));
    CHECK(!WfVectorAllowed(WfOneMsi, 2, 0, 1));
    CHECK(!WfVectorAllowed(WfIntx, 2, 2, 1));
    static unsigned char fw[32000];
    size_t n = StartupFixture(fw);
    WF_HOST_POOL pool = {0};
    pool.failAt = ~0u;
    WF_ALLOCATOR a = {&pool, HostTake, HostDrop, ~0ULL, WF_RX_PAGE};
    WF_RX rx = {0};
    WF_STAGE s = {0};
    WF_REPORT report;
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x370, 0x10d000, &report));
    CHECK(WfRxPrepare(&rx, &report, &a, HostView) == WfRxOk);
    for (unsigned i = 0; i < 62; ++i) {
        pool.failAt = WfRxBlockCount + i;
        CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw, n));
        CHECK(!s.count && !s.ready && !pool.errors && pool.count == WfRxBlockCount);
    }
    pool.failAt = ~0u;
    pool.overrideLast = rx.blocks[WfTransfers].logical;
    CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw, n));
    pool.overrideLast = 0x2fffff000ULL; // crosses 4 GiB
    CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw, n));
    pool.overrideLast = 0;
    CHECK(!WfStage(&s, &report, &rx, &a, RxMissing, fw, n));
    CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw, n - WF_IML_BYTES - 8));
    CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw, n - 1));
    CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw,
                   n + AddRecord(fw + n, 52, WF_IML_BYTES, 123)));
    CHECK(!pool.errors && pool.count == WfRxBlockCount);

    for (unsigned scenario = 0; scenario < 20; ++scenario) {
        IRQ_FIXTURE f = {0};
        f.ctrl = 0x400000;
        f.rev = 0x370;
        f.rf = 0x10d000;
        WF_START_IO io = {&f, TestReadCsr, TestWriteCsr, TestFence};
        WF_IRQ q = {0};
        CHECK(WfStage(&s, &report, &rx, &a, HostView, fw, n));
        CHECK(!WfStage(&s, &report, &rx, &a, HostView, fw, n));
        CHECK(HostCompare(&s, fw, n));
        const unsigned char *ctx = s.block[WfContextV2].handle;
        const unsigned char *scr = s.block[WfScratch].handle;
        CHECK(WfDword(ctx + 96) == 1660 && HostQword(ctx + 88) == s.block[WfScratch].logical);
        CHECK(HostQword(ctx + 60) == rx.blocks[WfCompletions].logical);
        CHECK(HostQword(ctx + 52) == s.block[WfCommands].logical);
        CHECK(HostQword(ctx + 32) == rx.blocks[WfPeripheral].logical + 3072);
        CHECK(HostQword(ctx + 24) == rx.blocks[WfPeripheral].logical + 2048);
        CHECK(HostQword(ctx + 16) == rx.blocks[WfHeads].logical);
        CHECK(WfDword(ctx + 68) == 0xc0004 && RxZero(ctx + 100, 4096 - 100));
        CHECK(WfDword(scr) == f.rev && WfDword(scr + 4) == 431);
        CHECK(WfDword(scr + 8) == 0xf0000 && HostQword(scr + 48) == rx.blocks[0].logical);
        CHECK(RxZero(s.block[WfCommands].handle, 32768));
        if (scenario < 12) f.failAt = scenario + 1; // every launch access
        if (scenario == 12) ++f.rf;
        if (scenario == 13) f.cause = WF_CAUSE_ALIVE;
        if (scenario < 14) {
            CHECK(!WfLaunch(&q, &s, &rx, &io));
            CHECK(q.state == (scenario < 12 ? WfRemoved : WfFault));
            CHECK(f.ctrl == 0x400000 && !f.invalid);
            if (scenario >= 12) CHECK(!f.n);
        } else {
            CHECK(WfLaunch(&q, &s, &rx, &io));
            CHECK(!WfLaunch(&q, &s, &rx, &io));
            unsigned offsets[] = {12, 0x118, 0x11c, 0x120, 0x124, 0x128, 12, 0};
            CHECK(f.n == 8 && !memcmp(f.writes, offsets, sizeof(offsets)));
            CHECK(f.values[2] == 1 && f.values[4] == 1 && f.values[5] == 13944);
            CHECK(f.mask == WF_START_MASK && f.ctrl == 0x400002 && f.fences == 2);
            CHECK(!WfUnstage(&s, 0, 1) && !WfUnstage(&s, 1, 0) && s.count == 62);
            f.cause = 1u << 26;
            CHECK(!WfCapture(&q, 0) && f.mask == WF_START_MASK);
            f.cause |= WF_CAUSE_ALIVE;
            CHECK(!WfCapture(&q, 1) && f.n == 8);
            if (scenario == 14) {
                WfFinish(&q, WfExpired);
                CHECK(!WfCapture(&q, 0) && q.state == WfExpired);
            } else if (scenario == 15) {
                f.cause = 0xa5a5a5a5;
                CHECK(!WfCapture(&q, 0) && q.state == WfRemoved && f.n == 8);
            } else if (scenario == 16) {
                CHECK(WfCapture(&q, 0) && !f.mask && f.cause == (1u << 26));
                f.cause |= WF_CAUSE_RX | (1u << 29);
                CHECK(WfCapture(&q, 0));
                WfService(&q);
                CHECK(q.state == WfFault && !f.posted && !f.mask && !rx.aliveSeen);
            } else if (scenario == 17) {
                f.cause = WF_CAUSE_RX;
                CHECK(WfCapture(&q, 0));
                WfService(&q);
                CHECK(q.state == WfFault && !f.posted);
            } else if (scenario == 18) {
                CHECK(WfCapture(&q, 0));
                WfFinish(&q, WfCancelled);
                WfService(&q);
                CHECK(!f.posted && q.state == WfCancelled && !q.pending);
            } else {
                CHECK(WfCapture(&q, 0));
                WfService(&q);
                CHECK(q.state == WfPosted && f.posted == 128 && !q.identity.sku[0]);
                f.cause |= WF_CAUSE_RX | WF_CAUSE_ALIVE;
                CHECK(WfCapture(&q, 0));
                WfService(&q);
                CHECK(f.posted == 128 && q.state == WfPosted && q.pending == WF_CAUSE_RX);
                CHECK(f.flow == 0x40030000 && f.mask == WF_START_MASK);
                RxFixture(rx.cpu[WfSlab0]);
                ((WF_RX_CD *)rx.cpu[WfCompletions])[0].id = 1;
                rx.cpu[WfHeads][0] = 1;
                WfService(&q);
                CHECK(q.state == WfIdentified && q.identity.sku[0] == 42 && q.identity.sku[1] == 2);
                CHECK(!f.mask && !WfCapture(&q, 0) && !q.pending);
            }
        }
        CHECK(!f.invalid && WfUnstage(&s, 1, 1) && pool.count == WfRxBlockCount);
    }
    WfRxDiscard(&rx, &a);
    CHECK(!pool.count && !pool.errors);
    WF_START_MEMORY memory = {0};
    pool.failAt = 73;
    CHECK(!WfPrepareMemory(&memory, &report, &a, HostView, fw, n));
    CHECK(!memory.rx.count && !memory.stage.count && !pool.errors && !pool.count);
    pool.failAt = ~0u;
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        IRQ_FIXTURE f = {0};
        f.ctrl = 0x400000;
        f.rev = 0x370;
        f.rf = 0x10d000;
        WF_START_IO io = {&f, TestReadCsr, TestWriteCsr, TestFence};
        WF_IRQ q = {0};
        CHECK(WfPrepareMemory(&memory, &report, &a, HostView, fw, n));
        CHECK(WfLaunch(&q, &memory.stage, &memory.rx, &io));
        f.cause = WF_CAUSE_ALIVE | WF_CAUSE_RX;
        if (scenario == 3) f.cause |= 0x80; // RF kill
        if (scenario == 4) f.failAt = f.ops + 3; // lost while acknowledging
        CHECK(WfCapture(&q, 0));
        memory.rx.cpu[WfHeads][0] = scenario == 2 ? 2 : 1;
        RxFixture(memory.rx.cpu[WfSlab0]);
        ((WF_RX_CD *)memory.rx.cpu[WfCompletions])[0].id = scenario == 1 ? 129 : 1;
        WfServiceBeforeDeadline(&q, scenario == 0 ? 20000000ULL : 19999999ULL);
        CHECK(q.state == (scenario == 0 ? WfExpired : scenario == 4 ? WfRemoved :
                          scenario == 5 ? WfIdentified : WfFault));
        CHECK(q.identity.sku[0] == (scenario == 5 ? 42u : 0u));
        CHECK(!WfReleaseMemory(&memory, 0, 1) && !WfReleaseMemory(&memory, 1, 0));
        CHECK(pool.count == 74 && !f.invalid && memory.rx.count == 12);
        CHECK(WfReleaseMemory(&memory, 1, 1) && WfReleaseMemory(&memory, 1, 1));
        CHECK(!pool.count && !pool.errors);
    }
    puts("PASS: 62 startup allocation failures, 12 failed register accesses and simulated IRQ delivery.");
    return 0;
}
