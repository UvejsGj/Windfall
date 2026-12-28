// Inspect paired PnP resources at PASSIVE_LEVEL. Do not retain WDF descriptors
// after PrepareHardware. This is a description, never an interrupt grant.
#pragma once
#include "startup-irq.h"
#include "mmio-resource.h"

enum { WfLabVectors = 3, WfLabMessages = 16 };
typedef struct {
    ULONG index, vector, level;
    USHORT group;
    KAFFINITY affinity;
} WF_MESSAGE_SLOT;

typedef struct {
    unsigned offset, entries, table, pending;
} WF_MSIX_LAYOUT;

typedef struct WF_VECTOR_SET {
    WF_VECTOR_MODE single;
    unsigned count, bytes;
    WF_U64 rawBase, translatedBase;
    WF_MESSAGE_SLOT slots[WfLabVectors];
    WF_MSIX_LAYOUT layout;
} WF_VECTOR_SET;

// Only the three-message path consumes the extra records. A single
// message still needs the independent PCI mode check in WfLifeVector.
static inline int WfVectorResources(WDFCMRESLIST raw, WDFCMRESLIST translated, WF_VECTOR_SET *out)
{
    WF_VECTOR_SET set = {0};
    RtlZeroMemory(out, sizeof(*out));
    if (!raw || !translated) return 0;
    ULONG n = WdfCmResourceListGetCount(raw);
    if (!n || n > 128 || n != WdfCmResourceListGetCount(translated)) return 0;
    int multi = 1;
    unsigned memory = 0;
    for (ULONG i = 0; i < n; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a = WdfCmResourceListGetDescriptor(raw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR b = WdfCmResourceListGetDescriptor(translated, i);
        if (!a || !b || a->Type != b->Type) return 0;
        if (a->Type == CmResourceTypeMemory) {
            set.bytes = a->u.Memory.Length;
            set.rawBase = (WF_U64)a->u.Memory.Start.QuadPart;
            set.translatedBase = (WF_U64)b->u.Memory.Start.QuadPart;
            if (++memory != 1 || !ExclusiveMmio(a) || !ExclusiveMmio(b) ||
                set.bytes != b->u.Memory.Length) multi = 0;
        }
        if (a->Type == CmResourceTypeMemoryLarge || a->Type == CmResourceTypePort) multi = 0;
        if (a->Type != CmResourceTypeInterrupt) continue;
        if (set.count >= WfLabVectors) return 0;
        int message = a->Flags & CM_RESOURCE_INTERRUPT_MESSAGE;
        WF_VECTOR_MODE mode = message ? WfOneMsi : WfIntx;
        if (!WfVectorAllowed(mode, message, b->Flags & CM_RESOURCE_INTERRUPT_MESSAGE,
                             message ? a->u.MessageInterrupt.Raw.MessageCount : 0)) return 0;
        if (!set.count) set.single = mode;
        if (!message || !(a->Flags & CM_RESOURCE_INTERRUPT_LATCHED) ||
            !(b->Flags & CM_RESOURCE_INTERRUPT_LATCHED) ||
            a->ShareDisposition != CmResourceShareDeviceExclusive ||
            b->ShareDisposition != CmResourceShareDeviceExclusive) multi = 0;
        WF_MESSAGE_SLOT *slot = &set.slots[set.count];
        slot->index = i;
        if (message) {
            slot->vector = b->u.MessageInterrupt.Translated.Vector;
#if defined(NT_PROCESSOR_GROUPS)
            slot->group = b->u.MessageInterrupt.Translated.Group;
#endif
            slot->level = b->u.MessageInterrupt.Translated.Level;
            slot->affinity = b->u.MessageInterrupt.Translated.Affinity;
            if (!slot->vector || !slot->level || slot->level > HIGH_LEVEL || !slot->affinity) multi = 0;
            for (unsigned j = 0; j < set.count; ++j)
                if (set.slots[j].group == slot->group && set.slots[j].vector == slot->vector &&
                    (set.slots[j].affinity & slot->affinity)) multi = 0;
        }
        ++set.count;
    }
    if (set.count != 1) {
        if (!multi || set.count != WfLabVectors || memory != 1) return 0;
        set.single = WfUnknownMode;
    }
    *out = set;
    return 1;
}

static inline int WfSingleInterruptResources(WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    WF_VECTOR_SET set;
    return WfVectorResources(raw, translated, &set) && set.count == 1 &&
           (set.single == WfIntx || set.single == WfOneMsi);
}

// Validate a conventional PCI snapshot. A descriptor count or a Windows
// feature flag does not establish the active MSI-X mode. Do not access
// the vector table or pending bits, which Windows owns.
static inline int WfMsixSnapshot(const unsigned char *pci, size_t bytes, unsigned span,
                                 WF_MSIX_LAYOUT *layout)
{
    if (!pci || bytes != 256 || !WfMatchPci(pci, WF_PCI_BYTES) || !(pci[6] & 0x10) ||
        !pci[0x34] || span < WfRxProducer + sizeof(ULONG) || (span & (span - 1u))) return 0;
    WF_U64 used = 0;
    unsigned msi = 0;
    WF_MSIX_LAYOUT found = {0};
    for (unsigned i = pci[0x34]; i; i = pci[i+1]) {
        if (i < 0x40 || (i & 3) || !pci[i] || pci[i] == 255) return 0;
        unsigned length = 4;
        if (pci[i] == 5) {
            if (msi++ || (pci[i+2] & 0x71)) return 0;
            length = (pci[i+3] & 1) ? 20u : 10u;
            if (pci[i+2] & 0x80) length += 4;
        }
        if (pci[i] == 0x11) {
            if (found.entries || i > 244 || pci[i+3] != 0x80) return 0;
            length = 12;
            found.offset = i;
            found.entries = 1u + pci[i+2];
            found.table = WfDword(pci + i + 4);
            found.pending = WfDword(pci + i + 8);
            // The model has only BAR0. Reserve the controller prefix and
            // the full advertised table, even when only three entries are used.
            if (found.entries < WfLabVectors || found.entries > WfLabMessages ||
                ((found.table | found.pending) & 7u) ||
                found.table < WfRxProducer + sizeof(ULONG) || found.pending < WfRxProducer + sizeof(ULONG) ||
                found.table > span - found.entries * 16u || found.pending > span - 8u ||
                (found.table < found.pending + 8u && found.pending < found.table + found.entries * 16u))
                return 0;
        }
        if (i + length > bytes) return 0;
        WF_U64 mask = ((1ULL << ((length + 3u) / 4u)) - 1u) << (i / 4u);
        if (used & mask) return 0;
        used |= mask;
    }
    if (!found.entries) return 0;
    if (layout->entries) return !memcmp(layout, &found, sizeof(found));
    *layout = found;
    return 1;
}

static inline int WfVectorLayout(const unsigned char *pci, size_t bytes, WF_VECTOR_SET *set)
{
    return bytes == 256 && set->count == WfLabVectors &&
           WfControlResource(pci, WF_PCI_BYTES, 1, set->rawBase, set->translatedBase, set->bytes) &&
           WfMsixSnapshot(pci, bytes, set->bytes, &set->layout);
}

// Accept only known positions outside the two requested register spans.
// The table can share a physical page with the interrupt registers. Never
// request the gap between the controller prefix and those registers.
static inline int WfMxAperture(const WF_VECTOR_SET *s)
{
    return s->bytes == 16384 && s->count == WfLabVectors &&
           s->layout.entries == WfLabMessages &&
           ((s->layout.table == 0x2000 && s->layout.pending == 0x3000) ||
            (s->layout.table == 0x3000 && s->layout.pending == 0x3100));
}
