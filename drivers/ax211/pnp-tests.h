#pragma once
#include "pnp-sample.h"

static int PnpTests(void)
{
    IRQ_RESOURCE irq = {0};
    irq.IRQ_Header.IRQD_Type = IRQType_Range;
    irq.IRQ_Header.IRQD_Flags = fIRQD_Edge;
    WF_PNP_SAMPLE assigned = {0};
    for (ULONG bytes = 0; bytes <= sizeof(irq) + 1; ++bytes) {
        WF_PNP_SAMPLE snapshot = {0};
        int valid = bytes == sizeof(IRQ_DES) || bytes == sizeof(irq);
        CHECK(WfPnpInterrupt(&snapshot, &irq, bytes) == valid);
        CHECK(snapshot.irq == (unsigned)valid && snapshot.edge == (unsigned)valid && !snapshot.shared);
    }
    irq.IRQ_Header.IRQD_Count = 1;
    CHECK(!WfPnpInterrupt(&assigned, &irq, sizeof(irq)));
    irq.IRQ_Header.IRQD_Count = 0;
    irq.IRQ_Header.IRQD_Type = 0;
    CHECK(!WfPnpInterrupt(&assigned, &irq, sizeof(irq)));
    irq.IRQ_Header.IRQD_Type = IRQType_Range;
    for (unsigned i = 0; i < 16; ++i) {
        if (i == 3) {
            CHECK(assigned.distinct == 3 && assigned.edge == 3 && !assigned.shared);
            irq.IRQ_Header.IRQD_Flags = fIRQD_Share;
        }
        irq.IRQ_Header.IRQD_Alloc_Num = 32 + (i % 3);
        CHECK(WfPnpInterrupt(&assigned, &irq, sizeof(irq)));
    }
    CHECK(!WfPnpInterrupt(&assigned, &irq, sizeof(irq)));
    CHECK(assigned.irq == 16 && assigned.distinct == 3 && assigned.edge == 3 && assigned.shared == 13);
    // Representative sizes and counts, synthetic base above 4 GiB.
    WF_PNP_SAMPLE s = {0};
    s.type = 4;
    s.baseClass = 2;
    s.subClass = 128;
    s.bars = 256;
    s.support = 7;
    s.maximum = 16;
    s.irq = 3;
    CHECK(!WfPnpWindow(&s));
    MEM_RESOURCE mem = {0};
    MEM_DES *d = &mem.MEM_Header;
    d->MD_Type = MType_Range;
    d->MD_Alloc_Base = 0x100004000ULL;
    d->MD_Alloc_End = d->MD_Alloc_Base + 0x3fff;
    for (ULONG bytes = 0; bytes <= sizeof(mem) + 1; ++bytes) {
        WF_PNP_SAMPLE copy = s;
        int valid = bytes == sizeof(*d) || bytes == sizeof(mem);
        CHECK(WfPnpMemory(&copy, &mem, bytes) == valid);
        CHECK(WfPnpSpan(&copy) == valid && WfPnpWindow(&copy) == valid);
    }
    d->MD_Count = 1;
    CHECK(!WfPnpMemory(&s, &mem, sizeof(mem)));
    d->MD_Count = 0;
    d->MD_Type = 0;
    CHECK(!WfPnpMemory(&s, &mem, sizeof(mem)));
    d->MD_Type = MType_Range;
    d->MD_Flags = fMD_WINDOW_DECODE;
    CHECK(!WfPnpMemory(&s, &mem, sizeof(mem)));
    d->MD_Flags = mMD_Prefetchable;
    CHECK(!WfPnpMemory(&s, &mem, sizeof(mem)));
    d->MD_Flags = 0;
    CHECK(!WfPnpRange(&s, 0, 0xfff) && !WfPnpRange(&s, 2, 1));
    CHECK(!WfPnpRange(&s, 1, 0x100000000ULL) && !WfPnpRange(&s, 1, ~0ULL));
    CHECK(!s.memory && WfPnpMemory(&s, &mem, sizeof(mem)));
    CHECK(s.length == 16384 && s.base == d->MD_Alloc_Base && WfPnpSpan(&s));
    for (unsigned i = 0; i < 32; ++i) {
        WF_PNP_SAMPLE copy = s;
        copy.bars ^= 1u << i;
        CHECK(!WfPnpWindow(&copy));
    }
    WF_PNP_SAMPLE copy = s;
    copy.base += 4;
    CHECK(WfPnpWindow(&copy) && !WfPnpSpan(&copy));
    copy.base++;
    CHECK(!WfPnpWindow(&copy));
    copy = s;
    copy.length = WF_WINDOW;
    CHECK(WfPnpWindow(&copy) && !WfPnpSpan(&copy));
    --copy.length;
    CHECK(!WfPnpWindow(&copy));
    copy = s;
    copy.large = 1;
    CHECK(!WfPnpWindow(&copy));
    copy = s;
    copy.io = 1;
    CHECK(!WfPnpWindow(&copy));
    copy = s;
    copy.type = 0;
    CHECK(!WfPnpWindow(&copy));
    CHECK(WfPnpMemory(&s, &mem, sizeof(mem)) && !WfPnpWindow(&s));
    puts("PASS: Windows allocation samples, bounded memory descriptors and BAR checks. No device access.");
    return 0;
}
