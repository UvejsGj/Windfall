// Synthetic snapshots exercise the same page allocation and tag layout as
// queue zero. All buffers are host-owned and destroyed between test cases.
#pragma once
#include "rx-snapshot.h"

static unsigned char *SnapshotPage(WF_RX *rx, unsigned tag)
{
    unsigned page = tag - 1;
    return rx->cpu[WfSlab0 + page / WF_RX_SLAB_PAGES] + page % WF_RX_SLAB_PAGES * WF_RX_PAGE;
}

static int SnapshotTests(unsigned char *pci)
{
    WF_REPORT report = {0};
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x370, 0x10d000, &report));
    WF_RX rx = {0};
    RX_POOL pool = {0};
    pool.failAt = WfRxBlockCount;
    WF_ALLOCATOR a = {&pool, RxAlloc, RxFree, ~0ULL, WF_RX_PAGE};
    WF_RX_RESULT_SET *out = malloc(sizeof(*out));
    CHECK(out != NULL);
    CHECK(!WfDecodeRxSnapshot(NULL, out) && !WfDecodeRxSnapshot(&rx, NULL));
    for (unsigned scenario = 0; scenario < 19; ++scenario) {
        CHECK(WfRxPrepare(&rx, &report, &a, RxView) == WfRxOk);
        WF_RX_CD *cd = (WF_RX_CD *)rx.cpu[WfCompletions];
        unsigned short *head = (unsigned short *)rx.cpu[WfHeads];
        *head = WF_RX_SEED;
        // Reverse order exercises noncontiguous completion IDs and every slab.
        for (unsigned i = 0; i < WF_RX_SEED; ++i) {
            unsigned tag = WF_RX_SEED - i;
            cd[i].id = (unsigned short)tag;
            unsigned char *page = SnapshotPage(&rx, tag);
            if (!i) RxFixture(page);
            else {
                PacketFixture(page, i % 2 ? 208 : 136, 2, 4);
                page[52] = (unsigned char)i;
                page[53] = 0;
            }
        }
        unsigned char *last = SnapshotPage(&rx, 1);
        unsigned char *saved = rx.cpu[WfSlab0];
        switch (scenario) {
        case 0: break;
        case 1: *head = 1; break;
        case 2:
            SnapshotPage(&rx, 125)[4] = 0x77; // unrelated short command
            SnapshotPage(&rx, 124)[50] = 44; // wrong channel
            break;
        case 3: *head = 0; break;
        case 4: *head = WF_RX_SEED + 1; break;
        case 5: cd[127].id = 0; break;
        case 6: cd[127].id = WF_RX_SEED + 1; break;
        case 7: cd[127].id = cd[0].id; break;
        case 8: cd[127].id = cd[16].id; break;
        case 9: cd[127].flags = 1; break;
        case 10: RxFixture(last); break;
        case 11: last[0] = 0; break;
        case 12: last[1] = 0x3f; break;
        case 13: last[2] = 1; break;
        case 14: last[8] ^= 1; break;
        case 15: rx.cpu[WfSlab0] = NULL; break;
        case 16: rx.blocks[WfSlab0].size--; break;
        case 17: SnapshotPage(&rx, 128)[8] = 0; break;
        case 18: cd[0].flags = 1; break;
        }
        memset(out, 0xaa, sizeof(*out));
        CHECK(WfDecodeRxSnapshot(&rx, out) == (scenario < 3));
        if (scenario < 3) {
            unsigned skipped = scenario == 2 ? 2u : 0u;
            CHECK(out->identity.sku[0] == 42 && out->identity.sku[1] == 2);
            CHECK(out->filtered == skipped && out->accepted == *head - 1u - skipped);
            for (unsigned i = 0; i < out->accepted; ++i) {
                unsigned order = i + 1 + (i >= 2 ? skipped : 0);
                CHECK(out->frames[i].deviceTime == order);
                CHECK(out->frames[i].payload[0] == (order % 2 ? 208 : 136));
            }
            memset(last, 0, WF_RX_PAGE);
            if (!scenario) CHECK(out->frames[126].payload[0] == 208);
        }
        if (scenario >= 3) CHECK(RxZero((unsigned char *)out, sizeof(*out)));
        if (rx.aliveSeen) {
            CHECK(!WfDecodeRxSnapshot(&rx, out));
            CHECK(RxZero((unsigned char *)out, sizeof(*out)));
        }
        rx.cpu[WfSlab0] = saved;
        WfRxDiscard(&rx, &a);
        CHECK(!pool.live && !pool.errors && !WfDecodeRxSnapshot(&rx, out));
    }
    free(out);
    puts("PASS: 19 frozen queue scenarios, including 127 frames, replay and late faults.");
    return 0;
}
