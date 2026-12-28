// User-mode Native Wi-Fi evidence only. Never a Windfall driver approval.
#pragma once
#ifdef _KERNEL_MODE
#error This file is restricted to the Intel-owned Windows test.
#endif
#include <stddef.h>
#include <wlanapi.h>

typedef struct {
    GUID adapter;
    NET_LUID wired;
    DEVINST target;
    WCHAR version[64], inf[64];
    WLAN_INTERFACE_STATE state;
    DWORD phys;
    ULONGLONG enabled;
} WF_INTEL_SAMPLE;

typedef struct {
    DWORD count;
    ULONGLONG sent[WLAN_MAX_PHY_INDEX], received[WLAN_MAX_PHY_INDEX];
} WF_INTEL_COUNTERS;

static int WfIntelRadio(WF_INTEL_SAMPLE *out, const WLAN_RADIO_STATE *in, DWORD bytes)
{
    const size_t head = offsetof(WLAN_RADIO_STATE, PhyRadioState);
    if (!in || bytes < head || !in->dwNumberOfPhys || in->dwNumberOfPhys > WLAN_MAX_PHY_INDEX ||
        (bytes - head) / sizeof(in->PhyRadioState[0]) < in->dwNumberOfPhys) return 0;
    ULONGLONG enabled = 0, seen = 0;
    for (DWORD i = 0; i < in->dwNumberOfPhys; ++i) {
        const WLAN_PHY_RADIO_STATE *phy = &in->PhyRadioState[i];
        if (phy->dwPhyIndex >= in->dwNumberOfPhys) return 0;
        ULONGLONG bit = 1ULL << phy->dwPhyIndex;
        if (seen & bit) return 0;
        seen |= bit;
        if (phy->dot11SoftwareRadioState == dot11_radio_state_on &&
            phy->dot11HardwareRadioState == dot11_radio_state_on) enabled |= bit;
    }
    out->phys = in->dwNumberOfPhys;
    out->enabled = enabled;
    return 1;
}

static int WfIntelReady(const WF_INTEL_SAMPLE *s)
{
    return s->wired.Value && s->state == wlan_interface_state_disconnected && s->phys &&
           s->phys <= WLAN_MAX_PHY_INDEX && s->enabled == (~0ULL >> (64 - s->phys));
}

// Check for rebinds, a different wired route or a Wi-Fi connection change.
static int WfIntelSame(const WF_INTEL_SAMPLE *a, const WF_INTEL_SAMPLE *b)
{
    return a->target == b->target && a->wired.Value == b->wired.Value &&
           IsEqualGUID(&a->adapter, &b->adapter) && !wcscmp(a->version, b->version) &&
           !wcscmp(a->inf, b->inf) && a->state == b->state &&
           a->phys == b->phys && a->enabled == b->enabled;
}

static int WfIntelCounts(WF_INTEL_COUNTERS *out, const WLAN_STATISTICS *in, DWORD bytes)
{
    const size_t head = offsetof(WLAN_STATISTICS, PhyCounters);
    if (!in || bytes < head || !in->dwNumberOfPhys || in->dwNumberOfPhys > WLAN_MAX_PHY_INDEX ||
        (bytes - head) / sizeof(in->PhyCounters[0]) < in->dwNumberOfPhys) return 0;
    out->count = in->dwNumberOfPhys;
    for (DWORD i = 0; i < out->count; ++i) {
        out->sent[i] = in->PhyCounters[i].ullTransmittedFrameCount;
        out->received[i] = in->PhyCounters[i].ullReceivedFrameCount;
    }
    return 1;
}

// Do not report a counter reset or an overflow as a burst of traffic.
static int WfIntelDelta(const WF_INTEL_COUNTERS *a, const WF_INTEL_COUNTERS *b,
                        ULONGLONG *sent, ULONGLONG *received)
{
    if (!a->count || a->count > WLAN_MAX_PHY_INDEX || a->count != b->count) return 0;
    ULONGLONG tx = 0, rx = 0;
    for (DWORD i = 0; i < a->count; ++i) {
        if (a->sent[i] > b->sent[i] || a->received[i] > b->received[i] ||
            b->sent[i] == ~0ULL || b->received[i] == ~0ULL) return 0;
        ULONGLONG ds = b->sent[i] - a->sent[i], dr = b->received[i] - a->received[i];
        if (ds > ~0ULL - tx || dr > ~0ULL - rx) return 0;
        tx += ds;
        rx += dr;
    }
    *sent = tx;
    *received = rx;
    return 1;
}

// WLAN gives us the interface and event type, not a request ID. Reject
// overlapping events. A completion remains an observation on one interface.
enum { WfScanArmed = 1, WfScanDone = 2, WfScanInvalid = 4, WfScanFailed = 8 };
typedef struct {
    GUID adapter;
    volatile LONG flags;
} WF_SCAN_WATCH;

static void WINAPI WfIntelNotify(PWLAN_NOTIFICATION_DATA event, PVOID context)
{
    WF_SCAN_WATCH *w = context;
    if (!w || !event || event->NotificationSource != WLAN_NOTIFICATION_SOURCE_ACM ||
        !IsEqualGUID(&w->adapter, &event->InterfaceGuid)) return;
    // Ignore payloads. Never read a network name, address or profile.
    switch (event->NotificationCode) {
    case wlan_notification_acm_scan_complete:
        if (InterlockedCompareExchange(&w->flags, WfScanArmed | WfScanDone, WfScanArmed) != WfScanArmed)
            InterlockedOr(&w->flags, WfScanInvalid);
        break;
    case wlan_notification_acm_scan_fail:
        InterlockedOr(&w->flags, WfScanFailed);
        break;
    case wlan_notification_acm_interface_arrival:
    case wlan_notification_acm_interface_removal:
    case wlan_notification_acm_connection_start:
    case wlan_notification_acm_connection_complete:
    case wlan_notification_acm_connection_attempt_fail:
    case wlan_notification_acm_disconnecting:
    case wlan_notification_acm_disconnected:
        InterlockedOr(&w->flags, WfScanInvalid);
        break;
    }
}

static int WfIntelArm(WF_SCAN_WATCH *w, const WF_INTEL_SAMPLE *first, const WF_INTEL_SAMPLE *last)
{
    return WfIntelReady(first) && WfIntelSame(first, last) &&
           IsEqualGUID(&w->adapter, &last->adapter) &&
           !InterlockedCompareExchange(&w->flags, WfScanArmed, 0);
}

static int WfIntelComplete(WF_SCAN_WATCH *w)
{
    return InterlockedCompareExchange(&w->flags, 0, 0) == (WfScanArmed | WfScanDone);
}
