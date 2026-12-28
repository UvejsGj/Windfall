// Software transport only. The test link or the callback harness serializes
// these operations. There is no IVAR programming or PCI access in this file.
#pragma once
#if defined(_KERNEL_MODE) || !defined(WF_RADIO_HOST_TEST)
#error The three-vector endpoint is restricted to the in-process Windows lab.
#endif

// Explicit *test* routing. Vector numbers and roles cannot be learned from
// the PnP descriptor count. Q0 carries both RX data and TX replies. The
// loader DMA event is never a TX completion. No other RX queue is armed.
enum { LabQ0, LabFlow, LabControl };
// The split test isolates failures. The two shared tests project only Q0
// and the non-RX causes onto the first or last default vector. All other
// receive queues remain disabled. No route is inferred from Windows.
enum { LabSplit, LabDefaultLast, LabDefaultFirst, LabRoutes };
#define LAB_FH_Q0       1u
#define LAB_FH_LOAD     (1u << 16)
#define LAB_FH_ERROR    (1u << 21)
#define LAB_HW_ALIVE    1u
#define LAB_HW_STOP     ((1u << 3) | (1u << 6) | (1u << 7) | (1u << 25) | (1u << 29))

typedef struct {
    WF_U64 generation;
    unsigned index, vector;
} WF_LAB_INTERRUPT;

typedef struct {
    WF_LAB_INTERRUPT handles[WfLabVectors];
    WF_U64 generation, delivered[WfLabVectors], batches;
    unsigned flow, control, pending, active, stopped;
} WF_LAB_BANK;

static int LabBankOpen(WF_LAB_BANK *bank, const WF_VECTOR_SET *set, WF_U64 generation,
                       unsigned route)
{
    if (bank->active || route >= LabRoutes || !generation || generation <= bank->generation ||
        set->count != WfLabVectors || set->single != WfUnknownMode ||
        set->layout.entries < WfLabVectors || set->layout.entries > WfLabMessages) return 0;
    memset(bank, 0, sizeof(*bank));
    bank->generation = generation;
    bank->control = route == LabDefaultFirst ? LabQ0 : LabControl;
    bank->flow = route == LabSplit ? LabFlow : bank->control;
    for (unsigned i = 0; i < WfLabVectors; ++i) {
        bank->handles[i] = (WF_LAB_INTERRUPT){generation, set->slots[i].index, set->slots[i].vector};
    }
    bank->active = 1;
    return 1;
}

static void LabBankClose(WF_LAB_BANK *bank)
{
    bank->active = 0;
    bank->pending = 0;
}

// Stage the simulated cause before a shared worker runs. A stale handle
// cannot report a cause on a replacement binding. A current but misrouted
// source, an unexpected load or a restart must veto queued packet work.
static int LabBankPost(WF_LAB_BANK *bank, WF_LAB_INTERRUPT handle, unsigned fh, unsigned hwCause)
{
    if (!bank->active || bank->stopped || handle.generation != bank->generation ||
        (!fh && !hwCause)) return 0;
    unsigned i = 0;
    while (i < WfLabVectors && (handle.index != bank->handles[i].index ||
                               handle.vector != bank->handles[i].vector)) ++i;
    if (i == WfLabVectors) return 0;
    unsigned cause;
    if (i == LabQ0 && fh == LAB_FH_Q0 && !hwCause) cause = WF_CAUSE_RX;
    else if (i == bank->control && hwCause == LAB_HW_ALIVE &&
             (!fh || (i == LabQ0 && fh == LAB_FH_Q0))) cause = WF_CAUSE_ALIVE;
    else cause = WF_CAUSE_FATAL;
    ++bank->delivered[i];
    bank->pending |= cause;
    return 1;
}

static unsigned LabBankTake(WF_LAB_BANK *bank)
{
    if (!bank->active || !bank->pending || bank->stopped) return 0;
    unsigned cause = bank->pending;
    bank->pending = 0;
    ++bank->batches;
    if (cause & WF_RUNTIME_STOP) {
        bank->stopped = 1;
        return cause & WF_RUNTIME_STOP;
    }
    return cause;
}

// One ordinary BAR and three message descriptors interleaved with the
// memory assignment. All addresses, vectors and affinities are invented.
static void LabResources(void)
{
    memset(rig.raw, 0, sizeof(rig.raw));
    memset(rig.translated, 0, sizeof(rig.translated));
    rig.rawCount = rig.translatedCount = 4;
    for (unsigned i = 0; i < 4; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a = &rig.raw[i], b = &rig.translated[i];
        if (i == 1) {
            a->Type = b->Type = CmResourceTypeMemory;
            a->ShareDisposition = b->ShareDisposition = CmResourceShareDeviceExclusive;
            a->u.Memory.Start.QuadPart = 0x100004000ULL;
            b->u.Memory.Start.QuadPart = 0x200008000ULL;
            a->u.Memory.Length = b->u.Memory.Length = 16384;
            continue;
        }
        a->Type = b->Type = CmResourceTypeInterrupt;
        a->Flags = b->Flags = CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE;
        a->ShareDisposition = b->ShareDisposition = CmResourceShareDeviceExclusive;
        a->u.MessageInterrupt.Raw.MessageCount = 1;
        b->u.MessageInterrupt.Translated.Level = 6;
        b->u.MessageInterrupt.Translated.Vector = 0x80 + i;
        b->u.MessageInterrupt.Translated.Affinity = 1;
    }
}

static WF_LAB_BANK bank;
static int threeVectors;
static unsigned labRoute;
