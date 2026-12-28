// AX211 interrupt registers in BAR0, separate from the OS-owned PCI
// message table and pending bitmap. All accesses run under the shared
// interrupt lock or while the device is disconnected. Only the passive
// post-reset routine in msix-route.h can write the routing bytes.
#pragma once
#include "receive-irq.h"

enum {
    WfMsixFlow = 0x2800, WfMsixFlowMask = 0x2804,
    WfMsixHw = 0x2808, WfMsixHwMask = 0x280c, WfMsixAuto = 0x2810,
    WfMsixRxRoute = 0x2880, WfMsixRoute = 0x2890, WfMsixBytes = 0xc0
};
#define WF_MX_RX 1u
#define WF_MX_FLOW_ERROR (1u << 21)
#define WF_MX_HW_ERROR (WF_CAUSE_FATAL | 8u)
#define WF_MX_HW (WF_MX_HW_ERROR | WF_CAUSE_ALIVE)

// Queue zero, flow error, then ALIVE and pre-BZ faults. The high bit
// requests explicit acknowledgement. The low bits are message ordinals,
// never processor vectors, physical addresses or caller-supplied indices.
static const struct { unsigned offset; UCHAR value; } WfMxRoutes[] = {
    {WfMsixRxRoute, 0x80}, {WfMsixRoute + 5, 0x81},
    {WfMsixRoute + 16, 0x82}, {WfMsixRoute + 19, 0x82},
    {WfMsixRoute + 22, 0x82}, {WfMsixRoute + 23, 0x82},
    {WfMsixRoute + 41, 0x82}, {WfMsixRoute + 45, 0x82}
};
typedef enum {
    WfMxCold, WfMxResetting, WfMxRouting, WfMxProgrammed, WfMxRouted, WfMxRejected
} WF_MX_PHASE;

typedef struct {
    PUCHAR base;
    volatile LONG *lost;
    PUCHAR window; // separate mapping, offset zero is WfMsixFlow
    unsigned fh, hw, ready, failed;
    WF_MX_PHASE phase;
    WF_REPORT identity;
} WF_MSIX_CSR;

static inline void WfMxInvalidate(WF_MSIX_CSR *s, WF_MX_PHASE phase)
{
    s->ready = s->fh = s->hw = 0;
    memset(&s->identity, 0, sizeof(s->identity));
    s->phase = phase;
}

static inline int WfMxPresent(WF_MSIX_CSR *s)
{
    return s && s->base && s->window && s->lost && !s->failed &&
           !InterlockedCompareExchange(s->lost, 0, 0);
}

static inline int WfMxRead(WF_MSIX_CSR *s, unsigned reg, unsigned *value)
{
    if (!WfMxPresent(s) || (reg & 3u) || reg > WfMsixHwMask ||
        (reg != WfBootCtrl && reg < WfMsixFlow)) return 0;
    PUCHAR p = reg == WfBootCtrl ? s->base : s->window + (reg - WfMsixFlow);
    unsigned v = READ_REGISTER_ULONG((PULONG)p);
    // All bits set is legal in the active-low mask registers only.
    if ((v == ~0u && reg != WfMsixFlowMask && reg != WfMsixHwMask) ||
        (v & ~15u) == 0xa5a5a5a0u || (v & ~15u) == 0x5a5a5a50u)
        InterlockedExchange(s->lost, 1);
    *value = v;
    return WfMxPresent(s);
}

static inline int WfMxOwn(WF_MSIX_CSR *s)
{
    unsigned v;
    if (!WfMxRead(s, WfBootCtrl, &v)) return 0;
    if ((v & (WF_HOST_OWN | WF_FOREIGN)) == WF_HOST_OWN) return 1;
    InterlockedExchange(s->lost, 1);
    return 0;
}

static inline int WfMxMasked(WF_MSIX_CSR *s)
{
    unsigned fh, hw;
    return WfMxRead(s, WfMsixFlowMask, &fh) && WfMxRead(s, WfMsixHwMask, &hw) &&
           fh == ~0u && hw == ~0u;
}

static inline int WfMxVerify(WF_MSIX_CSR *s)
{
    if (!WfMxOwn(s) || !WfMxMasked(s)) return 0;
    for (unsigned i = 0; i < RTL_NUMBER_OF(WfMxRoutes); ++i) {
        if (!WfMxPresent(s) ||
            READ_REGISTER_UCHAR(s->window + (WfMxRoutes[i].offset - WfMsixFlow)) !=
            WfMxRoutes[i].value) return 0;
    }
    return WfMxOwn(s);
}

// Never clear stale packets, firmware responses, reset indications or
// safety events to manufacture a clean boot. Shutdown has separate rules.
static inline int WfMxQuiet(WF_MSIX_CSR *s)
{
    unsigned fh, hw;
    return WfMxRead(s, WfMsixFlow, &fh) && WfMxRead(s, WfMsixHw, &hw) &&
           !fh && !hw && WfMxOwn(s);
}

static inline int WfMxWrite(WF_MSIX_CSR *s, unsigned reg, unsigned v)
{
    if (!s->ready || s->phase != WfMxRouted || !WfMxOwn(s)) return 0;
    switch (reg) {
    case WfMsixFlowMask: if ((~v) & ~(WF_MX_RX | WF_MX_FLOW_ERROR)) return 0; break;
    case WfMsixHwMask: if ((~v) & ~WF_MX_HW) return 0; break;
    case WfMsixFlow: if (!v || (v & ~s->fh)) return 0; break;
    case WfMsixHw: if (!v || (v & ~(s->hw & WF_MX_HW))) return 0; break;
    case WfMsixAuto: if (v != 1 && v != 2 && v != 4) return 0; break;
    default: return 0;
    }
    WRITE_REGISTER_ULONG((PULONG)(s->window + (reg - WfMsixFlow)), v);
    return WfMxPresent(s);
}

static inline int WfMxMask(WF_MSIX_CSR *s, unsigned mask)
{
    if (!WfMxPresent(s) || !s->ready || s->phase != WfMxRouted) return 0;
    if (mask && mask != WF_START_MASK && mask != WF_RUNTIME_MASK && mask != WF_RUNTIME_STOP) return 0;
    unsigned fh = ~((mask ? WF_MX_FLOW_ERROR : 0u) | ((mask & WF_CAUSE_RX) ? WF_MX_RX : 0u));
    unsigned hw = mask ? ~WF_MX_HW : ~0u, a, b;
    // Enable stop reporting before data. Disable data first on shutdown.
    int written = mask ? (WfMxWrite(s, WfMsixHwMask, hw) && WfMxWrite(s, WfMsixFlowMask, fh)) :
                         (WfMxWrite(s, WfMsixFlowMask, fh) && WfMxWrite(s, WfMsixHwMask, hw));
    if (written && WfMxRead(s, WfMsixFlowMask, &a) && WfMxRead(s, WfMsixHwMask, &b) &&
        a == fh && b == hw && WfMxOwn(s)) return 1;
    if (WfMxPresent(s)) {
        WfMxWrite(s, WfMsixFlowMask, ~0u);
        WfMxWrite(s, WfMsixHwMask, ~0u);
        s->failed = 1;
    }
    return 0;
}

// Read both banks for every entry. A coincident kill must win even if
// Windows delivers the packet vector first. Retain only owned W1C bits.
static inline int WfMxCause(WF_MSIX_CSR *s, unsigned *cause)
{
    unsigned fh, hw;
    if (!s->ready || !WfMxOwn(s) || !WfMxRead(s, WfMsixFlow, &fh) ||
        !WfMxRead(s, WfMsixHw, &hw)) return 0;
    s->fh = fh & (WF_MX_RX | WF_MX_FLOW_ERROR);
    s->hw = hw & WF_MX_HW;
    *cause = ((s->fh & WF_MX_RX) ? WF_CAUSE_RX : 0u) | (s->hw & WF_CAUSE_ALIVE);
    if ((s->fh & WF_MX_FLOW_ERROR) || (s->hw & WF_MX_HW_ERROR)) *cause |= WF_CAUSE_FATAL;
    return 1;
}

static inline int WfMxAck(WF_MSIX_CSR *s, unsigned cause)
{
    unsigned fh = ((cause & WF_CAUSE_RX) ? WF_MX_RX : 0u) |
                  ((cause & WF_CAUSE_FATAL) ? WF_MX_FLOW_ERROR : 0u);
    unsigned hw = (cause & WF_CAUSE_ALIVE) | ((cause & WF_CAUSE_FATAL) ? WF_MX_HW_ERROR : 0u);
    fh &= s->fh;
    hw &= s->hw;
    if ((!fh && !hw) || (fh && !WfMxWrite(s, WfMsixFlow, fh)) ||
        (hw && !WfMxWrite(s, WfMsixHw, hw))) return 0;
    s->fh &= ~fh;
    s->hw &= ~hw;
    return 1;
}

// Only during the firmware-stop handshake, with normal reporting masked.
static inline int WfMxResetAck(WF_MSIX_CSR *s)
{
    unsigned hw;
    if (!s->ready || !WfMxVerify(s) || !WfMxRead(s, WfMsixHw, &hw) ||
        (hw & (WF_MX_HW_ERROR | 4u)) != 4u || !WfMxOwn(s)) return 0;
    WRITE_REGISTER_ULONG((PULONG)(s->window + (WfMsixHw - WfMsixFlow)), 4u);
    return WfMxPresent(s);
}
