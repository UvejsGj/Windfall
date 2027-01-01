// Standalone Windows test with Intel's Wi-Fi driver still attached.
// No network selection, packet capture, queries for scan results or driver IOCTLs.
#include "intel-status.h"

// Static lifetime, one session per process. Only the flags change during callbacks.
static WF_SCAN_WATCH watch;

static void Counters(HANDLE client, const WF_INTEL_SAMPLE *s, WF_INTEL_COUNTERS *counts)
{
    DWORD bytes = 0;
    PVOID data = NULL;
    DWORD err = WlanQueryInterface(client, &s->adapter, wlan_intf_opcode_statistics,
                                   NULL, &bytes, &data, NULL);
    if (err || !WfIntelCounts(counts, data, bytes) || counts->count != s->phys) {
        counts->count = 0;
        printf("Optional Wi-Fi frame counters unavailable (Windows %lu).\n", err);
    }
    if (data) WlanFreeMemory(data);
}

static int Observe(HANDLE client, int scan)
{
    WF_INTEL_SAMPLE first = {0}, before = {0}, last = {0};
    WF_INTEL_COUNTERS a = {0}, b = {0};
    if (!Sample(client, &first)) return 2;
    printf("AX211 on Intel %ls. Secure Boot enabled. Ethernet default route present.\n",
           first.version);
    printf("Idle Wi-Fi. Physical-layer entries: %lu. All radios on: %s.\n",
           first.phys, WfIntelReady(&first) ? "yes" : "no");
    if (scan) {
        if (!WfIntelReady(&first)) {
            puts("No scan requested. A radio is off or its state is unknown.");
            return 2;
        }
        watch.adapter = first.adapter;
        DWORD err = WlanRegisterNotification(client, WLAN_NOTIFICATION_SOURCE_ACM, FALSE,
                                             WfIntelNotify, &watch, NULL, NULL);
        if (err) {
            printf("Cannot monitor scan completion (Windows %lu). No scan requested.\n", err);
            return 3;
        }
    }
    Counters(client, &first, &a);
    ULONGLONG start = GetTickCount64();
    if (scan) {
        if (!Sample(client, &before) || !WfIntelArm(&watch, &first, &before)) {
            puts("State changed before the request. No scan requested.");
            return 3;
        }
        start = GetTickCount64();
        // At most one OS-managed request. No SSID, custom data or retry.
        DWORD err = WlanScan(client, &first.adapter, NULL, NULL, NULL);
        if (err) {
            printf("Windows declined the scan request (Windows %lu). No retry.\n", err);
            return 4;
        }
        while (InterlockedCompareExchange(&watch.flags, 0, 0) == WfScanArmed &&
               GetTickCount64() - start < 7000) Sleep(20);
    } else Sleep(1000);
    ULONGLONG elapsed = GetTickCount64() - start;
    if (!Sample(client, &last) || !WfIntelSame(&first, &last)) {
        puts("Windows or adapter state changed. Discard this result.");
        return 5;
    }
    Counters(client, &last, &b);
    if (scan) {
        DWORD err = WlanRegisterNotification(client, WLAN_NOTIFICATION_SOURCE_NONE,
                                             TRUE, NULL, NULL, NULL, NULL);
        if (err || elapsed >= 7000 || !WfIntelComplete(&watch)) {
            puts("Scan failed, timed out or overlapped another event. Inconclusive. No retry.");
            return 6;
        }
        printf("Observed one scan completion on the AX211 in %llu ms.\n", elapsed);
    }
    ULONGLONG tx = 0, rx = 0;
    if (WfIntelDelta(&a, &b, &tx, &rx))
        printf("Intel frame counter changes during the sample: TX %llu, RX %llu.\n", tx, rx);
    else puts("No comparable frame counters. Traffic unverified.");
    puts("Intel and Ethernet checks matched at both ends. No Windfall driver was loaded.");
    return 0;
}

int wmain(int argc, WCHAR **argv)
{
    if (argc != 2 || (wcscmp(argv[1], L"--observe") && wcscmp(argv[1], L"--scan-once"))) {
        puts("Choose --observe for read-only checks or --scan-once for one Windows Wi-Fi scan.");
        return 1;
    }
    HANDLE client = NULL;
    DWORD version = 0;
    DWORD err = WlanOpenHandle(2, NULL, &version, &client);
    if (err || !client || version != 2) {
        if (client) WlanCloseHandle(client, NULL);
        printf("Windows Wi-Fi service unavailable (Windows %lu).\n", err);
        return 2;
    }
    int result = Observe(client, !wcscmp(argv[1], L"--scan-once"));
    err = WlanCloseHandle(client, NULL);
    if (err) {
        puts("Session close failed. Discard this result.");
        return 7;
    }
    return result;
}
