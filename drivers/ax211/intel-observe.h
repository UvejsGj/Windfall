// Pure snapshot validation. No WLAN calls, network names or addresses.
#pragma once
#include "link-status.h"
#include "intel-scan.h"

typedef struct {
    WF_INTEL_SAMPLE radio;
    DWORD count, phy[WLAN_MAX_PHY_INDEX], mode;
    DWORD capabilityError, modeError, counterError;
    NET_LUID wifi;
    ULONG64 outBytes, inBytes;
} WF_INTEL_OBSERVATION;

static int WfObserveTypes(WF_INTEL_OBSERVATION *out, const WLAN_INTERFACE_CAPABILITY *value)
{
    if (!value || value->interfaceType != wlan_interface_type_native_802_11 ||
        !value->dwNumberOfSupportedPhys || value->dwNumberOfSupportedPhys > WLAN_MAX_PHY_INDEX)
        return 0;
    // Capability count and the radio state count come from different API
    // calls. Keep both without assuming a one-to-one index mapping.
    out->count = value->dwNumberOfSupportedPhys;
    for (DWORD i = 0; i < out->count; ++i)
        out->phy[i] = (DWORD)value->dot11PhyTypes[i];
    return 1;
}

static int WfObserveMode(WF_INTEL_OBSERVATION *out, const void *data, DWORD bytes)
{
    if (!data || bytes != sizeof(out->mode)) return 0;
    memcpy(&out->mode, data, bytes);
    return out->mode == DOT11_OPERATION_MODE_EXTENSIBLE_STATION ||
           out->mode == DOT11_OPERATION_MODE_NETWORK_MONITOR;
}

static int WfObserveBytes(WF_INTEL_OBSERVATION *out, const MIB_IF_ROW2 *row)
{
    if (!row || !row->InterfaceLuid.Value || row->InterfaceLuid.Value == out->radio.wired.Value ||
        WfLinkState(row, &out->radio.adapter) != WfLinkDisconnected ||
        row->InOctets == ~0ULL || row->OutOctets == ~0ULL) return 0;
    out->wifi = row->InterfaceLuid;
    out->outBytes = row->OutOctets;
    out->inBytes = row->InOctets;
    return 1;
}

static int WfObserveStable(const WF_INTEL_OBSERVATION *a, const WF_INTEL_OBSERVATION *b)
{
    if (!WfIntelSame(&a->radio, &b->radio) || !WfIntelReady(&a->radio) ||
        a->modeError != b->modeError || a->mode != b->mode ||
        a->capabilityError != b->capabilityError || a->count != b->count ||
        a->count > WLAN_MAX_PHY_INDEX ||
        a->counterError != b->counterError || a->wifi.Value != b->wifi.Value ||
        a->inBytes > b->inBytes || a->outBytes > b->outBytes) return 0;
    return !memcmp(a->phy, b->phy, (size_t)a->count * sizeof(a->phy[0]));
}
