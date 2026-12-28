// Verify exactly which bytes are requested from Windows. Do not model
// the gap or the OS-owned table as accessible host memory.
#pragma once
#if defined(_KERNEL_MODE) || !defined(WF_RADIO_HOST_TEST)
#error Test-only substitutes for mapping and unmapping.
#endif
static struct {
    unsigned attempts, maps, unmaps, fault;
    volatile LONG lost;
} mxWindows;

static PVOID MxMapStub(PHYSICAL_ADDRESS address, SIZE_T bytes, ULONG flags)
{
    CHECK(address.QuadPart == 0x20000a800ULL && bytes == 0xc0);
    CHECK(flags == (PAGE_READWRITE | PAGE_NOCACHE));
    CHECK(mxWindows.maps == mxWindows.unmaps && !mxWindows.lost);
    ++mxWindows.attempts;
    if (mxWindows.fault == 1) return NULL;
    if (mxWindows.fault == 2) mxWindows.lost = 1;
    ++mxWindows.maps;
    return mxWindow;
}

static void MxUnmapStub(PVOID view, SIZE_T bytes)
{
    CHECK(view == mxWindow && bytes == 0xc0 && mxWindows.maps == mxWindows.unmaps + 1);
    ++mxWindows.unmaps;
}

#define MmMapIoSpaceEx MxMapStub
#define MmUnmapIoSpace MxUnmapStub
#include "msix-window.h"
#undef MmMapIoSpaceEx
#undef MmUnmapIoSpace

static void TestMxWindows(const WF_VECTOR_SET *binding)
{
    UCHAR pci[256] = {0};
    CHECK(BusRead(&rig, PCI_WHICHSPACE_CONFIG, pci, 0, sizeof(pci)) == 256);
    // A separate synthetic PCI capability chain with the table in the
    // third page, 2 KiB before the radio interrupt block.
    pci[0x34] = 0xc8;
    pci[0xc8] = 1; pci[0xc9] = 0xd0;
    pci[0xd0] = 5; pci[0xd1] = 0x40; pci[0xd2] = 0x80;
    pci[0x40] = 0x10; pci[0x41] = 0x80;
    pci[0x80] = 0x11; pci[0x82] = 15; pci[0x83] = 0x80;
    WfStore32(pci + 0x84, 0x2000);
    WfStore32(pci + 0x88, 0x3000);
    WF_VECTOR_SET sample = *binding;
    CHECK(!WfVectorLayout(pci, sizeof(pci), &sample)); // old binding must stay frozen
    memset(&sample.layout, 0, sizeof(sample.layout));
    CHECK(WfVectorLayout(pci, sizeof(pci), &sample) && WfMxAperture(&sample));
    PHYSICAL_ADDRESS address;
    address.QuadPart = (LONGLONG)sample.translatedBase;
    for (unsigned profile = 0; profile < 2; ++profile) {
        WF_VECTOR_SET v = profile ? sample : *binding;
        for (unsigned field = 0; field < 2; ++field) {
            for (unsigned offset = 0; offset < 0x4000; offset += 8) {
                WF_VECTOR_SET change = v;
                if (field) change.layout.table = offset;
                else change.layout.pending = offset;
                CHECK(WfMxAperture(&change) == (offset == (field ? v.layout.table : v.layout.pending)));
            }
        }
        for (unsigned fault = 0; fault < 7; ++fault) {
            WF_MSIX_CSR s = {0};
            WF_VECTOR_SET current = v;
            memset(&mxWindows, 0, sizeof(mxWindows));
            mxWindows.fault = fault;
            PHYSICAL_ADDRESS base = address;
            if (fault == 3) mxWindows.lost = 1;
            if (fault == 4) base.QuadPart += 4096;
            if (fault == 5) current.layout.table = 0x2800;
            if (fault == 6) current.layout.pending = 0x2890;
            CHECK(WfMxMapWindow(&s, &current, base, (PUCHAR)mxPage, &mxWindows.lost) == !fault);
            if (!fault) {
                CHECK(WfMxPresent(&s) && s.base == (PUCHAR)mxPage && s.window == (PUCHAR)mxWindow);
                CHECK(!WfMxMapWindow(&s, &current, base, (PUCHAR)mxPage, &mxWindows.lost));
                CHECK(WfMxPresent(&s));
            }
            CHECK(mxWindows.attempts == (unsigned)(fault < 3));
            CHECK(mxWindows.maps == (unsigned)(fault == 0 || fault == 2));
            WfMxUnmapWindow(&s);
            WfMxUnmapWindow(&s);
            CHECK(!s.base && !s.window && !s.lost && mxWindows.maps == mxWindows.unmaps);
        }
    }
    puts("PASS: 8192 table and pending offsets, 14 interrupt mapping cases. RAM only.");
}
