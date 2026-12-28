// The CM descriptor covers the whole BAR. Request only the radio's
// interrupt CSRs. A page boundary cannot isolate the PCI table on all
// parts. Keep the two views distinct and never synthesize a BAR base by
// subtracting an offset from the interrupt view.
#pragma once
#include "vector-kmdf.h"
#include "msix-csr.h"
C_ASSERT(WfRxProducer + sizeof(ULONG) <= 0x2000);
C_ASSERT(WfMsixFlow >= 0x2000 + WfLabMessages * 16);
C_ASSERT(WfMsixFlow + WfMsixBytes <= 0x3000);
C_ASSERT(WfMsixRoute + 45 < WfMsixFlow + WfMsixBytes);

_IRQL_requires_(PASSIVE_LEVEL)
static inline void WfMxUnmapWindow(WF_MSIX_CSR *s)
{
    PUCHAR window = s->window;
    RtlZeroMemory(s, sizeof(*s));
    if (window) MmUnmapIoSpace(window, WfMsixBytes);
}

_IRQL_requires_(PASSIVE_LEVEL)
static inline int WfMxMapWindow(WF_MSIX_CSR *s, const WF_VECTOR_SET *v,
                                PHYSICAL_ADDRESS address, PUCHAR prefix, volatile LONG *lost)
{
    if (!s || s->base || s->window || !prefix || !v || !WfMxAperture(v) ||
        address.QuadPart <= 0 || (address.QuadPart & (PAGE_SIZE - 1)) ||
        (WF_U64)address.QuadPart != v->translatedBase ||
        v->translatedBase > 0x7fffffffffffffffULL - (v->bytes - 1u) ||
        !lost || InterlockedCompareExchange(lost, 0, 0)) return 0;
    address.QuadPart += WfMsixFlow;
    s->window = MmMapIoSpaceEx(address, WfMsixBytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (!s->window) return 0;
    s->base = prefix;
    s->lost = lost;
    if (WfMxPresent(s)) return 1;
    WfMxUnmapWindow(s);
    return 0;
}
