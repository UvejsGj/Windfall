// User-mode Windows inventory only. No PCI config reads, mappings or handles to the adapter.
#pragma once
#ifdef _KERNEL_MODE
#error Windows inventory is not a driver resource list.
#endif
#include <cfgmgr32.h>
#include <pciprop.h>
#include "startup-irq.h"

typedef struct {
    ULONG type, baseClass, subClass, progIf, bars, support, maximum;
    unsigned memory, large, io, irq, length;
    unsigned edge, shared, distinct;
    IRQ_DES assignments[16]; // local comparisons only, no vector or affinity in output
    ULONGLONG base; // for validation and comparison only, never printed or serialized
} WF_PNP_SAMPLE;

// Configuration Manager reports the assignment as seen by Windows.
// These flags and counts do not identify MSI, MSI-X or an IVAR layout.
static inline int WfPnpInterrupt(WF_PNP_SAMPLE *s, const IRQ_RESOURCE *record, ULONG size)
{
    const IRQ_DES *d = &record->IRQ_Header;
    if (s->irq >= ARRAYSIZE(s->assignments) ||
        (size != sizeof(*d) && size != sizeof(*record)) || d->IRQD_Count ||
        d->IRQD_Type != IRQType_Range) return 0;
    unsigned i = 0;
    while (i < s->irq && s->assignments[i].IRQD_Alloc_Num != d->IRQD_Alloc_Num) ++i;
    if (i == s->irq) ++s->distinct;
    if (d->IRQD_Flags & mIRQD_Share) ++s->shared;
    if (d->IRQD_Flags & mIRQD_Edge_Level) ++s->edge;
    s->assignments[s->irq++] = *d;
    return 1;
}

static inline int WfPnpRange(WF_PNP_SAMPLE *s, ULONGLONG base, ULONGLONG end)
{
    if (!base || end < base || end > 0x7fffffffffffffffULL || end - base >= 0xffffffffu)
        return 0;
    if (!s->memory) {
        s->base = base;
        s->length = (unsigned)(end - base + 1);
    }
    ++s->memory;
    return 1;
}

// ALLOC_LOG_CONF describes an assignment, not a list of acceptable ranges.
// The Windows resource may include space for one unused MEM_RANGE.
static inline int WfPnpMemory(WF_PNP_SAMPLE *s, const MEM_RESOURCE *mem, ULONG size)
{
    const MEM_DES *d = &mem->MEM_Header;
    return (size == sizeof(*d) || size == sizeof(*mem)) && !d->MD_Count &&
           d->MD_Type == MType_Range && !(d->MD_Flags & (fMD_WINDOW_DECODE | mMD_Prefetchable)) &&
           WfPnpRange(s, d->MD_Alloc_Base, d->MD_Alloc_End);
}

// Compare only facts available without a function driver. Addresses reported
// by Configuration Manager cannot replace the raw/translated KMDF pair.
static inline int WfPnpWindow(const WF_PNP_SAMPLE *s)
{
    return s->type == DevProp_PciDevice_DeviceType_PciExpressRootComplexIntegratedEndpoint &&
           s->baseClass == 2 && s->subClass == 0x80 && !s->progIf &&
           DevProp_PciDevice_NonPrefetchable_MemoryBarCount(s->bars) == 1 &&
           !DevProp_PciDevice_32BitPrefetchable_MemoryBarCount(s->bars) &&
           !DevProp_PciDevice_64BitPrefetchable_MemoryBarCount(s->bars) &&
           !DevProp_PciDevice_IoBarCount(s->bars) && !s->io && !s->large &&
           WfWindowAllowed(s->memory, s->base, s->length);
}

static inline int WfPnpSpan(const WF_PNP_SAMPLE *s)
{
    return WfPnpWindow(s) && s->length >= WfRxProducer + sizeof(ULONG) &&
           !(s->length & (s->length - 1u)) && !(s->base & (WF_RX_PAGE - 1u));
}
