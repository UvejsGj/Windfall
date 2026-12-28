// AX211 So/GF, pre-BZ. Called at PASSIVE_LEVEL during D0 entry only.
// The caller proves a fixed three-message assignment, a mapped CSR window,
// and an attached, empty IOMMU domain. There is no generic register API.
#pragma once
#include "physical.h"
#include "msix-csr.h"

// UREG_CHICK + So UMAC offset, encoded for a 32-bit peripheral transaction.
// This is not the adjacent firmware shutdown doorbell.
#define WF_MX_MODE_ADDR (0x03000000u | (0xa05c00u + 0x300000u))
#define WF_MX_MODE_ENABLE (1u << 25)

// Called from the validated power bus, never directly from the ISR.
// Forget the previous route before the reset write, including a write
// that loses the device before completion can be observed.
static inline int WfMxPowerTransition(WF_MSIX_CSR *s, unsigned reg, unsigned before, unsigned value)
{
    if (!WfControlChange(reg, before, value) || !WfMxPresent(s)) return 0;
    if (reg == WfResetCsr) {
        // A disappearing adapter can return ~0 from both mask registers.
        // Require a distinct, still-owned sample after the mask reads.
        unsigned owner;
        if (!WfMxMasked(s) || !WfMxRead(s, WfBootCtrl, &owner)) return 0;
        if ((owner & (WF_HOST_OWN | WF_FOREIGN | WF_BOOT_BITS)) != WF_HOST_OWN) {
            InterlockedExchange(s->lost, 1);
            return 0;
        }
        if (value & WF_RESET_REQUEST) WfMxInvalidate(s, WfMxResetting);
    }
    return WfMxPresent(s);
}

static inline int WfMxClockPhase(const WF_MSIX_CSR *s)
{
    return !s->ready && (s->phase == WfMxRouting || s->phase == WfMxProgrammed);
}

static inline int WfMxRouteRead(void *context, unsigned reg, unsigned *v)
{
    WF_MSIX_CSR *s = context;
    if (!WfMxPresent(s) || (!WfMxClockPhase(s) && s->phase != WfMxRouted)) return 0;
    switch (reg) {
    case WfInterfaceCsr: case WfPowerCsr: case WfResetCsr: case WfInterruptMask:
    case WF_HW_REV: case WF_HW_RF_ID: case WfPrphReadData: break;
    default: return 0;
    }
    *v = READ_REGISTER_ULONG((PULONG)(s->base + reg));
    if (*v == ~0u || (*v & ~15u) == 0xa5a5a5a0u || (*v & ~15u) == 0x5a5a5a50u)
        InterlockedExchange(s->lost, 1);
    return WfMxPresent(s);
}

static inline int WfMxRouteOwner(WF_MSIX_CSR *s)
{
    unsigned owner;
    if (!WfMxRouteRead(s, WfInterfaceCsr, &owner)) return 0;
    if ((owner & (WF_HOST_OWN | WF_FOREIGN | WF_BOOT_BITS)) == WF_HOST_OWN) return 1;
    InterlockedExchange(s->lost, 1);
    return 0;
}

// A changed identity or a new reset request is terminal, even when a
// subsequent sample would look healthy. No cleanup write is safe then.
static inline int WfMxSameController(WF_MSIX_CSR *s, const WF_REPORT *id)
{
    unsigned rev, rf, reset;
    if (WfMxRouteOwner(s) && WfMxRouteRead(s, WF_HW_REV, &rev) && rev == id->hardwareRevision &&
        WfMxRouteRead(s, WF_HW_RF_ID, &rf) && rf == id->rfId &&
        WfMxRouteRead(s, WfResetCsr, &reset) && !(reset & (0x83u | WF_STOP_MASTER))) return 1;
    s->failed = 1;
    return 0;
}

static inline int WfMxRouteDevice(WF_MSIX_CSR *s, const WF_REPORT *id, int request)
{
    unsigned mask, power;
    unsigned expected = WF_INIT_DONE | WF_CLOCK_READY | (request ? WfMacRequest : 0u);
    return WfMxSameController(s, id) &&
           WfMxRouteRead(s, WfInterruptMask, &mask) && !mask &&
           WfMxRouteRead(s, WfPowerCsr, &power) &&
           (power & (WF_INIT_DONE | WF_CLOCK_READY | WF_SLEEPING | WfMacRequest)) == expected;
}

// Reuse the shutdown component's bounded MAC clock request, but never
// expose its firmware command or RFH writes to the route programmer.
static inline int WfMxRouteClock(void *context, unsigned reg, unsigned value)
{
    WF_MSIX_CSR *s = context;
    unsigned before;
    if (reg != WfPowerCsr || !WfMxClockPhase(s) ||
        !WfMxSameController(s, &s->identity) || !WfMxRouteRead(s, reg, &before) ||
        !(before & WF_INIT_DONE) || (before ^ value) != WfMacRequest) return 0;
    WRITE_REGISTER_ULONG((PULONG)(s->base + WfPowerCsr), value);
    return WfMxPresent(s);
}

static inline int WfMxModeSafe(WF_MSIX_CSR *s, const WF_REPORT *id)
{
    return WfMxClockPhase(s) && WfMxRouteDevice(s, id, 1) && WfMxMasked(s) && WfMxQuiet(s);
}

static inline int WfMxReadMode(WF_MSIX_CSR *s, const WF_REPORT *id, unsigned *mode)
{
    if (!WfMxModeSafe(s, id)) return 0;
    WRITE_REGISTER_ULONG((PULONG)(s->base + WfPrphReadAddress), WF_MX_MODE_ADDR);
    return WfMxModeSafe(s, id) && WfMxRouteRead(s, WfPrphReadData, mode);
}

static inline int WfMxSetMode(WF_MSIX_CSR *s, const WF_REPORT *id)
{
    unsigned mode;
    // Refuse an unexpected mode or unrelated active features. Never echo
    // arbitrary peripheral data back to the device.
    if (s->phase != WfMxRouting || !WfMxReadMode(s, id, &mode) ||
        (mode && mode != WF_MX_MODE_ENABLE)) return 0;
    if (!mode) {
        if (!WfMxModeSafe(s, id)) return 0;
        WRITE_REGISTER_ULONG((PULONG)(s->base + WfPrphWriteAddress), WF_MX_MODE_ADDR);
        if (!WfMxModeSafe(s, id)) return 0;
        WRITE_REGISTER_ULONG((PULONG)(s->base + WfPrphWriteData), WF_MX_MODE_ENABLE);
    }
    return WfMxReadMode(s, id, &mode) && mode == WF_MX_MODE_ENABLE;
}

static inline int WfMxProgram(WF_MSIX_CSR *s, const WF_REPORT *id, void (*waitUs)(unsigned))
{
    if (s->phase != WfMxRouting || !WfMxRouteDevice(s, id, 0)) return 0;
    // Both sources stay masked until all Windows interrupt objects have
    // connected and the startup state machine explicitly unmasks them.
    WRITE_REGISTER_ULONG((PULONG)(s->window + (WfMsixFlowMask - WfMsixFlow)), ~0u);
    if (!WfMxRouteDevice(s, id, 0)) return 0;
    WRITE_REGISTER_ULONG((PULONG)(s->window + (WfMsixHwMask - WfMsixFlow)), ~0u);
    if (!WfMxMasked(s) || !WfMxQuiet(s) || !WfMxRouteDevice(s, id, 0)) return 0;
    WF_SHUTDOWN clock = {s, WfMxRouteRead, WfMxRouteClock, waitUs};
    if (!WfTakeMac(&clock)) return 0;
    int ok = WfMxSetMode(s, id);
    if (ok) {
        for (unsigned i = 0; i < RTL_NUMBER_OF(WfMxRoutes); ++i) {
            if (!WfMxModeSafe(s, id)) { ok = 0; break; }
            PUCHAR byte = s->window + (WfMxRoutes[i].offset - WfMsixFlow);
            WRITE_REGISTER_UCHAR(byte, WfMxRoutes[i].value);
            if (!WfMxPresent(s) || READ_REGISTER_UCHAR(byte) != WfMxRoutes[i].value) {
                ok = 0;
                break;
            }
        }
    }
    unsigned mode;
    if (ok) ok = WfMxReadMode(s, id, &mode) && mode == WF_MX_MODE_ENABLE;
    // A failed readback still owes the clock request. Loss of identity
    // or ownership forbids even a cleanup write.
    if (!WfMxRouteDevice(s, id, 1) || !WfDropMac(&clock)) return 0;
    return ok && WfMxRouteDevice(s, id, 0) && WfMxVerify(s) && WfMxQuiet(s);
}

static inline WF_ROUTE_RESULT WfMxConfigure(WF_MSIX_CSR *s, const WF_REPORT *id,
                                            void (*waitUs)(unsigned))
{
    if (!WfMxPresent(s) || !id || !WfRxTarget(id) || !waitUs || s->ready ||
        s->phase != WfMxResetting) return WfRouteUncertain;
    s->phase = WfMxRouting;
    s->identity = *id;
    if (WfMxProgram(s, &s->identity, waitUs)) {
        s->phase = WfMxProgrammed;
        return WfRouteConfigured;
    }
    // No repeated write and no attempt to reconstruct a previous owner's
    // routes. Only a confirmed masked and idle controller may be reset.
    int quiet = WfMxRouteDevice(s, id, 0) && WfMxMasked(s) && WfMxQuiet(s);
    WfMxInvalidate(s, WfMxRejected);
    if (!quiet) s->failed = 1;
    return quiet ? WfRouteRefused : WfRouteUncertain;
}

// Read-only, bounded checks before and after mapping and on the last
// interrupt enable. Never request clocks or program routes at DIRQL.
static inline int WfMxLaunchable(WF_MSIX_CSR *s)
{
    if (!WfMxPresent(s) || s->phase != WfMxRouted || !WfRxTarget(&s->identity)) return 0;
    if (WfMxRouteDevice(s, &s->identity, 0) && WfMxVerify(s) && WfMxQuiet(s) &&
        WfMxRouteOwner(s)) return 1;
    s->failed = 1;
    return 0;
}

// Allocation and firmware staging may take time. Under the still-empty
// domain, sample UREG_CHICK again just before the first mapping. Only
// the clock request and read address may be written here. Never repair a
// lost mode, clear a pending cause or retry a failed confirmation.
static inline int WfMxConfirm(WF_MSIX_CSR *s, void (*waitUs)(unsigned))
{
    if (!WfMxPresent(s) || !waitUs || s->phase != WfMxProgrammed || s->ready) return 0;
    const WF_REPORT *id = &s->identity;
    WF_SHUTDOWN clock = {s, WfMxRouteRead, WfMxRouteClock, waitUs};
    if (WfRxTarget(id) && WfMxRouteDevice(s, id, 0) && WfMxVerify(s) &&
        WfMxQuiet(s) && WfTakeMac(&clock)) {
        unsigned mode;
        int ok = WfMxReadMode(s, id, &mode) && mode == WF_MX_MODE_ENABLE;
        if (WfMxRouteDevice(s, id, 1) && WfDropMac(&clock) && ok) {
            s->phase = WfMxRouted;
            if (WfMxLaunchable(s)) return 1;
        }
    }
    WfMxInvalidate(s, WfMxRejected);
    s->failed = 1;
    return 0;
}
