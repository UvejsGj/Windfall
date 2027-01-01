// Standalone, read-only AX211 observation. No scan, connection, setting
// change or device command. The only supported switch is --observe.
#include "intel-status.h"
#include "intel-observe.h"

static int ReadObservation(HANDLE client, WF_INTEL_OBSERVATION *s)
{
    if (!Sample(client, &s->radio) || !WfIntelReady(&s->radio)) return 0;
    WLAN_INTERFACE_CAPABILITY *cap = NULL;
    s->capabilityError = WlanGetInterfaceCapability(client, &s->radio.adapter, NULL, &cap);
    int ok = s->capabilityError || WfObserveTypes(s, cap);
    if (cap) WlanFreeMemory(cap);
    if (!ok) return 0;

    DWORD bytes = 0;
    PVOID value = NULL;
    s->modeError = WlanQueryInterface(client, &s->radio.adapter,
        wlan_intf_opcode_current_operation_mode, NULL, &bytes, &value, NULL);
    ok = s->modeError || WfObserveMode(s, value, bytes);
    if (value) WlanFreeMemory(value);
    if (!ok) return 0;

    MIB_IF_ROW2 row = {0};
    s->counterError = ConvertInterfaceGuidToLuid(&s->radio.adapter, &row.InterfaceLuid);
    if (!s->counterError) s->counterError = GetIfEntry2(&row);
    return s->counterError || WfObserveBytes(s, &row);
}

int wmain(int argc, WCHAR **argv)
{
    if (argc != 2 || wcscmp(argv[1], L"--observe")) {
        puts("Usage: WindfallIntelObserve --observe");
        return 1;
    }
    HANDLE client = NULL;
    DWORD version = 0;
    DWORD status = WlanOpenHandle(2, NULL, &version, &client);
    if (status || !client || version != 2) {
        if (client) WlanCloseHandle(client, NULL);
        puts("Windows Wi-Fi service unavailable.");
        return 2;
    }
    WF_INTEL_OBSERVATION a = {0}, b = {0};
    int valid = ReadObservation(client, &a);
    ULONGLONG start = GetTickCount64();
    if (valid) {
        Sleep(1000);
        valid = ReadObservation(client, &b) && WfObserveStable(&a, &b);
    }
    ULONGLONG elapsed = GetTickCount64() - start;
    if (WlanCloseHandle(client, NULL) || !valid || elapsed > 5000) {
        puts("Incomplete, delayed or inconsistent Intel sample. Discard this result.");
        return 3;
    }
    // The version was restricted to safe package field characters on input.
    printf("{\"schema\":1,\"scope\":\"Intel AX211 observation\",\"intelVersion\":\"%ls\","
           "\"radioEntries\":%lu,\"allEnabled\":true,\"disconnected\":true,"
           "\"wiredRoute\":true,\"secureBoot\":true,\"elapsedMs\":%llu,",
           a.radio.version, a.radio.phys, elapsed);
    printf("\"capabilityError\":%lu,\"phyTypes\":", a.capabilityError);
    if (a.capabilityError) printf("null");
    else {
        putchar('[');
        for (DWORD i = 0; i < a.count; ++i) printf("%s%lu", i ? "," : "", a.phy[i]);
        putchar(']');
    }
    printf(",\"modeError\":%lu,\"mode\":", a.modeError);
    if (a.modeError) printf("null");
    else printf("\"%s\"", a.mode == DOT11_OPERATION_MODE_EXTENSIBLE_STATION ? "station" : "monitor");
    printf(",\"counterError\":%lu,\"interfaceByteDelta\":", a.counterError);
    if (a.counterError) printf("null");
    else printf("{\"out\":%llu,\"in\":%llu}", b.outBytes - a.outBytes, b.inBytes - a.inBytes);
    puts(",\"scanRequested\":false,\"hardwareTransferTested\":false}");
    return 0;
}
