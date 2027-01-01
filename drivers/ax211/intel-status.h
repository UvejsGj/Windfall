// Read-only checks shared by the two Intel status programs. No scan requests.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include <stdio.h>
#include <wchar.h>
#include "device-inventory.h"
#include "intel-scan.h"

static int WiredDefault(NET_LUID *out)
{
    PMIB_IPFORWARD_TABLE2 routes = NULL;
    if (GetIpForwardTable2(AF_INET, &routes) != NO_ERROR || !routes) return 0;
    NET_LUID selected = {0};
    for (ULONG i = 0; i < routes->NumEntries; ++i) {
        const MIB_IPFORWARD_ROW2 *route = &routes->Table[i];
        if (route->DestinationPrefix.PrefixLength || !route->ValidLifetime || route->Loopback) continue;
        MIB_IF_ROW2 row = {0};
        row.InterfaceLuid = route->InterfaceLuid;
        if (GetIfEntry2Ex(MibIfEntryNormalWithoutStatistics, &row) != NO_ERROR ||
            row.Type != IF_TYPE_ETHERNET_CSMACD || !row.InterfaceAndOperStatusFlags.HardwareInterface ||
            row.OperStatus != IfOperStatusUp || row.MediaConnectState != MediaConnectStateConnected)
            continue;
        if (selected.Value && selected.Value != row.InterfaceLuid.Value) {
            selected.Value = 0;
            break;
        }
        selected = row.InterfaceLuid;
    }
    FreeMibTable(routes);
    *out = selected;
    return !!selected.Value;
}

static int CheckWindows(WF_INTEL_SAMPLE *s)
{
    DWORD boot = 0, size = sizeof(boot);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\SecureBoot\\State",
                     L"UEFISecureBootEnabled", RRF_RT_REG_DWORD, NULL, &boot, &size) || boot != 1) {
        puts("Secure Boot not confirmed. Stopping.");
        return 0;
    }
    ULONG status = 0, problem = 0;
    WCHAR service[64], section[128];
    if (WfFindTarget(&s->target) ||
        CM_Get_DevNode_Status(&status, &problem, s->target, 0) != CR_SUCCESS ||
        !(status & DN_STARTED) || (status & DN_HAS_PROBLEM) || problem ||
        !ReadPackageField(s->target, &DEVPKEY_Device_Service, service, ARRAYSIZE(service)) ||
        _wcsicmp(service, L"Netwtw14") ||
        !ReadPackageField(s->target, &DEVPKEY_Device_DriverInfSection, section, ARRAYSIZE(section)) ||
        _wcsicmp(section, L"Install_GEN_SLR_GfP2_211_AX_6G_2x2_WinT") ||
        !ReadPackageField(s->target, &DEVPKEY_Device_DriverVersion, s->version, ARRAYSIZE(s->version)) ||
        !ReadPackageField(s->target, &DEVPKEY_Device_DriverInfPath, s->inf, ARRAYSIZE(s->inf))) {
        puts("Expected a single running AX211 on the supported Intel driver.");
        return 0;
    }
    if (ReadLink(s->target, &s->adapter) != WfLinkDisconnected) {
        puts("The AX211 is connected or its link is unknown. Stopping.");
        return 0;
    }
    if (!WiredDefault(&s->wired)) {
        puts("No unique physical Ethernet default route. Stopping.");
        return 0;
    }
    return 1;
}

static int Sample(HANDLE client, WF_INTEL_SAMPLE *s)
{
    if (!CheckWindows(s)) return 0;
    DWORD bytes = 0;
    PVOID data = NULL;
    DWORD err = WlanQueryInterface(client, &s->adapter, wlan_intf_opcode_interface_state,
                                   NULL, &bytes, &data, NULL);
    if (err || !data || bytes != sizeof(s->state)) {
        if (data) WlanFreeMemory(data);
        printf("Interface state unavailable (Windows %lu).\n", err);
        return 0;
    }
    memcpy(&s->state, data, bytes);
    WlanFreeMemory(data);
    if (s->state != wlan_interface_state_disconnected) {
        puts("Windows Wi-Fi is not idle. Stopping.");
        return 0;
    }
    data = NULL;
    bytes = 0;
    err = WlanQueryInterface(client, &s->adapter, wlan_intf_opcode_radio_state,
                             NULL, &bytes, &data, NULL);
    int ok = !err && WfIntelRadio(s, data, bytes);
    if (data) WlanFreeMemory(data);
    if (!ok) printf("Radio status unavailable or inconsistent (Windows %lu).\n", err);
    return ok;
}
