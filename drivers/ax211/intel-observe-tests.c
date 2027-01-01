// RAM-only reports. No Native Wi-Fi library, adapter or network.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <wchar.h>
#include "intel-observe.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d\n", __LINE__); return 1; } } while (0)

int main(void)
{
    WF_INTEL_OBSERVATION a = {0};
    a.radio.wired.Value = 9;
    a.radio.adapter.Data1 = 39;
    a.radio.state = wlan_interface_state_disconnected;
    a.radio.phys = 6;
    a.radio.enabled = 63;
    WLAN_INTERFACE_CAPABILITY cap = {0};
    cap.interfaceType = wlan_interface_type_native_802_11;
    CHECK(!WfObserveTypes(&a, NULL) && !WfObserveTypes(&a, &cap));
    for (DWORD i = 0; i < WLAN_MAX_PHY_INDEX; ++i) {
        cap.dwNumberOfSupportedPhys = i + 1;
        cap.dot11PhyTypes[i] = (DOT11_PHY_TYPE)(i + 1);
        CHECK(WfObserveTypes(&a, &cap) && a.count == i + 1 && a.phy[i] == i + 1);
    }
    cap.dwNumberOfSupportedPhys++;
    CHECK(!WfObserveTypes(&a, &cap));
    cap.dwNumberOfSupportedPhys = 1;
    cap.interfaceType = wlan_interface_type_invalid;
    CHECK(!WfObserveTypes(&a, &cap));
    DWORD mode = 0;
    CHECK(!WfObserveMode(&a, &mode, sizeof(mode)));
    mode = DOT11_OPERATION_MODE_NETWORK_MONITOR;
    CHECK(!WfObserveMode(&a, &mode, sizeof(mode) - 1));
    CHECK(!WfObserveMode(&a, &mode, sizeof(mode) + 1));
    CHECK(!WfObserveMode(&a, NULL, sizeof(mode)));
    CHECK(WfObserveMode(&a, &mode, sizeof(mode)) && a.mode == mode);
    mode = DOT11_OPERATION_MODE_EXTENSIBLE_STATION;
    CHECK(WfObserveMode(&a, &mode, sizeof(mode)) && a.mode == mode);

    MIB_IF_ROW2 row = {0};
    row.Type = IF_TYPE_IEEE80211;
    row.InterfaceAndOperStatusFlags.HardwareInterface = 1;
    row.OperStatus = IfOperStatusDown;
    row.MediaConnectState = MediaConnectStateDisconnected;
    row.InterfaceGuid = a.radio.adapter;
    CHECK(!WfObserveBytes(&a, &row));
    row.InterfaceLuid = a.radio.wired;
    CHECK(!WfObserveBytes(&a, &row));
    row.InterfaceLuid.Value = 11;
    row.InOctets = 1ULL << 33;
    row.OutOctets = 42;
    CHECK(WfObserveBytes(&a, &row) && a.outBytes == 42 && a.inBytes == 1ULL << 33);
    CHECK(WfObserveStable(&a, &a));
    for (int i = 0; i < 7; ++i) {
        MIB_IF_ROW2 wrong = row;
        switch (i) {
        case 0: wrong.InterfaceGuid.Data1++; break;
        case 1: wrong.OperStatus = IfOperStatusUp; break;
        case 2: wrong.MediaConnectState = MediaConnectStateConnected; break;
        case 3: wrong.Type = IF_TYPE_ETHERNET_CSMACD; break;
        case 4: wrong.InterfaceAndOperStatusFlags.HardwareInterface = 0; break;
        case 5: wrong.InOctets = ~0ULL; break;
        case 6: wrong.OutOctets = ~0ULL; break;
        }
        CHECK(!WfObserveBytes(&a, &wrong));
    }
    WF_INTEL_OBSERVATION b = a;
    b.inBytes++;
    b.outBytes++;
    CHECK(WfObserveStable(&a, &b));
    for (int i = 0; i < 14; ++i) {
        b = a;
        switch (i) {
        case 0: b.radio.adapter.Data1++; break;
        case 1: b.radio.wired.Value++; break;
        case 2: b.radio.enabled--; break;
        case 3: b.radio.state = wlan_interface_state_connected; break;
        case 4: b.mode = DOT11_OPERATION_MODE_NETWORK_MONITOR; break;
        case 5: b.capabilityError = ERROR_NOT_SUPPORTED; break;
        case 6: b.counterError = ERROR_ACCESS_DENIED; break;
        case 7: b.modeError = ERROR_INVALID_FUNCTION; break;
        case 8: b.count--; break;
        case 9: b.phy[b.count - 1]++; break;
        case 10: b.wifi.Value++; break;
        case 11: b.inBytes--; break;
        case 12: b.outBytes--; break;
        case 13: b.radio.version[0] = L'9'; break;
        }
        CHECK(!WfObserveStable(&a, &b));
    }
    b = (WF_INTEL_OBSERVATION){0};
    b.radio = a.radio;
    b.capabilityError = b.modeError = b.counterError = ERROR_NOT_SUPPORTED;
    CHECK(WfObserveStable(&b, &b));
    b.radio.enabled = 0;
    CHECK(!WfObserveStable(&b, &b));
    puts("PASS: 64 capability sizes, operation modes, counter bounds and 21 inconsistent samples. Offline only.");
    return 0;
}
