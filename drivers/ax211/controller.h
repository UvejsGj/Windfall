// AX211 So/GF controller-only power cycle. The caller serializes D0 and
// release, supplies the assigned BAR and ensures DMA is isolated.
// No DMA, firmware, peripheral window, interrupt unmask or radio commands.
#pragma once
#include "rx.h"

enum {
    WfInterfaceCsr = 0x000, WfInterruptMask = 0x00c,
    WfResetCsr = 0x020, WfPowerCsr = 0x024, WfLinkCsr = 0x03c,
    WfMailbox = 0x088, WfLinkTiming = 0x100, WfWaitThreshold = 0x240,
    WfControlSpan = WfWaitThreshold + 4
};
#define WF_HOST_OWN 0x00400000u
#define WF_FOREIGN  0x43000000u  // ME, AMT or persistence
#define WF_WAKE     0x00080000u
#define WF_BOOT_BITS 0x82u
#define WF_RESET_REQUEST 0x80u
#define WF_MASTER_IDLE 0x100u
#define WF_STOP_MASTER 0x200u
#define WF_INIT_DONE 4u
#define WF_CLOCK_READY 1u
#define WF_SLEEPING 0x10u

typedef struct {
    void *context;
    int (*read)(void *, unsigned offset, unsigned *value);
    int (*write)(void *, unsigned offset, unsigned before, unsigned value);
    void (*delayUs)(unsigned us);
} WF_POWER_BUS;

typedef enum {
    WfPowerOff, WfPowerClaiming, WfPowerOwned, WfPowerActive,
    WfPowerStopping, WfPowerBlocked, WfPowerLost
} WF_POWER_PHASE;

typedef struct {
    WF_POWER_PHASE phase;
    WF_REPORT identity;
} WF_POWER;

// Verify the bus-relative BAR0 separately from the translated CPU address.
// Reject a second aperture, IO/ROM, prefetchable BARs and address wrap.
static inline int WfControlResource(const unsigned char *pci, size_t bytes, unsigned count,
                                    WF_U64 raw, WF_U64 translated, unsigned length)
{
    if (!WfMatchPci(pci, bytes) || count != 1 || !raw || !translated ||
        length < WF_RX_PAGE || (length & (length - 1u)) ||
        (raw & (length - 1u)) || (translated & (WF_RX_PAGE - 1u)) ||
        raw > 0x7fffffffffffffffULL - (length - 1u) ||
        translated > 0x7fffffffffffffffULL - (length - 1u)) return 0;
    unsigned low = WfDword(pci + 0x10);
    if ((low & 15u) != 0 && (low & 15u) != 4) return 0;
    WF_U64 bar = low & ~15u;
    if (low & 4u) bar |= (WF_U64)WfDword(pci + 0x14) << 32;
    return bar == raw;
}

// PCI command bits 0..2: memory decoding only. This component never
// changes configuration space or tries to take the network driver offline.
static inline int WfControlPciReady(const unsigned char *pci, size_t bytes)
{
    return WfMatchPci(pci, bytes) && (pci[4] & 7u) == 2;
}

static inline int WfControlReadable(unsigned reg)
{
    switch (reg) {
    case WfInterfaceCsr: case WfInterruptMask: case WfResetCsr:
    case WfPowerCsr: case WF_HW_REV: case WF_HW_RF_ID:
    case WfLinkCsr: case WfLinkTiming: case WfWaitThreshold:
        return 1;
    default: return 0;
    }
}

// A fixed set of transitions, including a write-only OS-alive mailbox.
// The read-only identity registers can never be destinations.
static inline int WfControlChange(unsigned reg, unsigned before, unsigned after)
{
    switch (reg) {
    case WfInterfaceCsr:
        return !(before & (WF_FOREIGN | WF_BOOT_BITS)) &&
            (after == (before | WF_HOST_OWN) ||
             ((before & WF_HOST_OWN) && after == (before | WF_WAKE)));
    case WfInterruptMask: return after == 0;
    case WfResetCsr:
        if (before & 0x83u) return 0; // never replay reset or NMI requests
        return after == (before | WF_STOP_MASTER) ||
               ((before & WF_MASTER_IDLE) && after == (before | WF_RESET_REQUEST));
    case WfPowerCsr:
        return after == (before | WF_INIT_DONE) || after == (before & ~WF_INIT_DONE);
    case WfMailbox: return after == 0x20;
    case WfLinkCsr: return after == (before | 2u);
    case WfLinkTiming: return after == (before | 0x00800000u);
    case WfWaitThreshold: return after == (before | 0xffff0000u);
    default: return 0;
    }
}

static inline int WfPowerFail(WF_POWER *p, WF_POWER_PHASE phase)
{
    memset(&p->identity, 0, sizeof(p->identity));
    p->phase = phase;
    return 0;
}

static inline int WfControlRead(WF_POWER *p, const WF_POWER_BUS *bus,
                                unsigned reg, unsigned *v)
{
    if (p->phase == WfPowerLost || p->phase == WfPowerBlocked ||
        !WfControlReadable(reg)) return 0;
    if (!bus->read(bus->context, reg, v) || *v == 0xffffffffu ||
        (*v & ~15u) == 0xa5a5a5a0u || (*v & ~15u) == 0x5a5a5a50u)
        return WfPowerFail(p, WfPowerLost);
    return 1;
}

static inline int WfControlWrite(WF_POWER *p, const WF_POWER_BUS *bus,
                                 unsigned reg, unsigned before, unsigned after)
{
    if (p->phase == WfPowerLost || p->phase == WfPowerBlocked || p->phase == WfPowerOff)
        return 0;
    if (!WfControlChange(reg, before, after)) return WfPowerFail(p, WfPowerBlocked);
    if (!bus->write(bus->context, reg, before, after)) return WfPowerFail(p, WfPowerLost);
    return 1;
}

static inline int WfControlSet(WF_POWER *p, const WF_POWER_BUS *bus, unsigned reg, unsigned bits)
{
    unsigned v;
    return WfControlRead(p, bus, reg, &v) && WfControlWrite(p, bus, reg, v, v | bits);
}

static inline int WfControlPoll(WF_POWER *p, const WF_POWER_BUS *bus, unsigned reg,
                                unsigned mask, unsigned expected, unsigned retries, unsigned delay)
{
    for (;;) {
        unsigned v;
        if (!WfControlRead(p, bus, reg, &v)) return 0;
        if (reg == WfInterfaceCsr && (v & (WF_FOREIGN | WF_BOOT_BITS)))
            return WfPowerFail(p, WfPowerBlocked);
        if ((v & mask) == expected) return 1;
        if (!retries) return 0;
        --retries;
        bus->delayUs(delay);
    }
}

static inline int WfControlIdentity(WF_POWER *p, const WF_POWER_BUS *bus)
{
    unsigned rev, rf;
    if (!WfControlRead(p, bus, WF_HW_REV, &rev) ||
        !WfControlRead(p, bus, WF_HW_RF_ID, &rf)) return 0;
    if (p->identity.hardwareRevision != rev || p->identity.rfId != rf)
        return WfPowerFail(p, WfPowerBlocked);
    return 1;
}

static inline int WfClaimController(WF_POWER *p, const WF_POWER_BUS *bus)
{
    p->phase = WfPowerClaiming;
    if (!WfControlSet(p, bus, WfInterfaceCsr, WF_HOST_OWN) ||
        !WfControlPoll(p, bus, WfInterfaceCsr, WF_HOST_OWN, WF_HOST_OWN, 5, 10))
        return 0;
    p->phase = WfPowerOwned;
    return WfControlWrite(p, bus, WfMailbox, 0, 0x20);
}

// Require the stop acknowledgement before reset. A fixed delay by itself
// cannot prove that bus mastering stopped or a reset completed.
static inline int WfStopMaster(WF_POWER *p, const WF_POWER_BUS *bus)
{
    if (p->phase != WfPowerActive && p->phase != WfPowerOwned) return 0;
    p->phase = WfPowerStopping;
    if (!WfControlIdentity(p, bus) ||
        !WfControlPoll(p, bus, WfInterfaceCsr, WF_HOST_OWN, WF_HOST_OWN, 0, 0) ||
        !WfControlWrite(p, bus, WfInterruptMask, 0, 0) ||
        !WfControlPoll(p, bus, WfInterruptMask, ~0u, 0, 0, 0) ||
        !WfControlSet(p, bus, WfResetCsr, WF_STOP_MASTER) ||
        !WfControlPoll(p, bus, WfResetCsr, WF_MASTER_IDLE, WF_MASTER_IDLE, 10, 10))
        return 0;
    return 1;
}

// A DMA owner must revoke its grant between stop and reset. Recheck
// ownership and require MASTER_IDLE in the reset register update itself.
static inline int WfResetStopped(WF_POWER *p, const WF_POWER_BUS *bus)
{
    if (p->phase != WfPowerStopping ||
        !WfControlPoll(p, bus, WfInterfaceCsr, WF_HOST_OWN, WF_HOST_OWN, 0, 0) ||
        !WfControlSet(p, bus, WfResetCsr, WF_RESET_REQUEST)) return 0;
    bus->delayUs(5000);
    if (!WfControlPoll(p, bus, WfResetCsr, WF_RESET_REQUEST, 0, 5, 1000) ||
        !WfControlIdentity(p, bus) ||
        !WfControlPoll(p, bus, WfInterfaceCsr, WF_FOREIGN | WF_BOOT_BITS, 0, 0, 0)) return 0;
    unsigned v;
    if (!WfControlRead(p, bus, WfPowerCsr, &v) ||
        !WfControlWrite(p, bus, WfPowerCsr, v, v & ~WF_INIT_DONE) ||
        !WfControlPoll(p, bus, WfPowerCsr, WF_INIT_DONE | WF_CLOCK_READY, 0, 5, 1000) ||
        !WfControlPoll(p, bus, WfInterruptMask, ~0u, 0, 0, 0)) return 0;
    p->phase = WfPowerOff;
    return 1;
}

static inline int WfHaltController(WF_POWER *p, const WF_POWER_BUS *bus)
{
    return WfStopMaster(p, bus) && WfResetStopped(p, bus);
}

static inline int WfPowerExit(WF_POWER *p, const WF_POWER_BUS *bus)
{
    if (p->phase == WfPowerOff) return 1;
    if (p->phase == WfPowerLost || p->phase == WfPowerBlocked) return 0;
    if (WfHaltController(p, bus)) {
        memset(&p->identity, 0, sizeof(p->identity));
        return 1;
    }
    return WfPowerFail(p, p->phase == WfPowerLost ? WfPowerLost : WfPowerBlocked);
}

// The integrated path may enter with Windows-managed bus mastering only
// after verifying that an empty translation domain is attached.
static inline int WfPowerEnterCore(WF_POWER *p, const WF_POWER_BUS *bus,
                                   const unsigned char *pci, size_t bytes, int isolated)
{
    unsigned rev, rf, value;
    if (!p || p->phase != WfPowerOff || !bus || !bus->read || !bus->write ||
        !bus->delayUs || !WfMatchPci(pci, bytes) ||
        (pci[4] & 7u) != (isolated ? 6u : 2u)) return 0;
    if (!WfControlRead(p, bus, WF_HW_REV, &rev) ||
        !WfControlRead(p, bus, WF_HW_RF_ID, &rf) ||
        !WfReport(pci, bytes, rev, rf, &p->identity) || !WfRxTarget(&p->identity) ||
        !WfControlRead(p, bus, WfInterfaceCsr, &value) ||
        (value & (WF_FOREIGN | WF_BOOT_BITS)) ||
        !WfControlRead(p, bus, WfPowerCsr, &value) || (value & 0x1du) ||
        !WfControlRead(p, bus, WfInterruptMask, &value) || value ||
        !WfControlRead(p, bus, WfResetCsr, &value) || (value & 0x83u) ||
        !WfClaimController(p, bus) || !WfHaltController(p, bus) ||
        !WfClaimController(p, bus)) goto fail;

    if (!WfControlSet(p, bus, WfLinkTiming, 0x00800000u) ||
        !WfControlSet(p, bus, WfWaitThreshold, 0xffff0000u) ||
        !WfControlSet(p, bus, WfInterfaceCsr, WF_WAKE) ||
        !WfControlSet(p, bus, WfLinkCsr, 2u) ||
        !WfControlSet(p, bus, WfPowerCsr, WF_INIT_DONE) ||
        !WfControlPoll(p, bus, WfPowerCsr, WF_INIT_DONE | WF_CLOCK_READY | WF_SLEEPING,
                       WF_INIT_DONE | WF_CLOCK_READY, 25, 1000) ||
        !WfControlIdentity(p, bus) ||
        !WfControlPoll(p, bus, WfInterfaceCsr, WF_HOST_OWN, WF_HOST_OWN, 0, 0)) goto fail;
    p->phase = WfPowerActive;
    return 1;

fail:
    // KMDF does not call D0Exit after a failed D0Entry.
    if (p->phase == WfPowerOwned) WfPowerExit(p, bus);
    return WfPowerFail(p, p->phase == WfPowerLost ? WfPowerLost : WfPowerBlocked);
}

static inline int WfPowerEnter(WF_POWER *p, const WF_POWER_BUS *bus,
                               const unsigned char *pci, size_t bytes)
{
    return WfPowerEnterCore(p, bus, pci, bytes, 0);
}
