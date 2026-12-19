// Standard user, no network, driver installation or device state changes.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <wchar.h>
#include "probe.h"

static const GUID WfInterface = WF_INTERFACE_GUID;

// Bind the optional interface query to the one matched PnP instance.
static int QueryDriver(DEVINST instance)
{
    WCHAR id[MAX_DEVICE_ID_LEN];
    WCHAR paths[2048] = {0};
    WF_REPORT reply = {0};
    DWORD bytes = 0;
    if (CM_Get_Device_IDW(instance, id, ARRAYSIZE(id), 0) != CR_SUCCESS ||
        CM_Get_Device_Interface_ListW((LPGUID)&WfInterface, id, paths, ARRAYSIZE(paths),
            CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !paths[0] ||
            paths[wcslen(paths) + 1] != 0) {
        puts("No unique Windfall probe interface is active. Leave the installed driver in place.");
        return 3;
    }
    HANDLE h = CreateFileW(paths, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        puts("The diagnostic interface could not be opened.");
        return 3;
    }
    BOOL ok = DeviceIoControl(h, WF_QUERY, NULL, 0, &reply, sizeof(reply), &bytes, NULL);
    CloseHandle(h);
    if (!ok || !WfValidReply(&reply, bytes)) {
        puts("The diagnostic driver did not return a valid revision report.");
        return 3;
    }
    printf("Windfall probe replied. Hardware revision 0x%08X.\n", reply.hardwareRevision);
    return 0;
}

static int CheckPresent(BOOL query)
{
    ULONG chars = 0;
    CONFIGRET cr = CR_BUFFER_SMALL;
    WCHAR *ids = NULL;
    const ULONG flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    for (int attempt = 0; attempt < 3 && cr == CR_BUFFER_SMALL; ++attempt) {
        if (CM_Get_Device_ID_List_SizeW(&chars, L"PCI", flags) != CR_SUCCESS ||
            !chars || chars > 1024 * 1024) return 1;
        ids = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)chars + 2) * sizeof(WCHAR));
        if (!ids) return 1;
        cr = CM_Get_Device_ID_ListW(L"PCI", ids, chars, flags);
        if (cr == CR_SUCCESS) break;
        HeapFree(GetProcessHeap(), 0, ids);
        ids = NULL;
    }
    if (cr != CR_SUCCESS || !ids || !*ids) {
        if (ids) HeapFree(GetProcessHeap(), 0, ids);
        return 1;
    }

    ULONG matches = 0;
    DEVINST target = 0;
    for (WCHAR *id = ids; *id; id += wcslen(id) + 1) {
        if (!WfInstanceMatches(id)) continue;
        if (CM_Locate_DevNodeW(&target, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
            HeapFree(GetProcessHeap(), 0, ids);
            return 1;
        }
        ++matches;
    }
    HeapFree(GetProcessHeap(), 0, ids);
    if (matches != 1) {
        puts(matches ? "Multiple matching adapters. No selection made." :
                       "No exact AX211 match for this research build.");
        return 2;
    }
    puts("Matched Intel AX211 (8086:7A70, subsystem 00948086, revision 11).");
    ULONG state = 0, problem = 0;
    if (CM_Get_DevNode_Status(&state, &problem, target, 0) != CR_SUCCESS) return 1;
    if ((state & DN_HAS_PROBLEM) || !(state & DN_STARTED)) {
        printf("Windows has not started this device successfully. Problem code %lu.\n", problem);
        return 4;
    }
    puts("Windows reports the device is started.");
    if (query) return QueryDriver(target);
    puts("Checked Windows device information only. No hardware access requested.");
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc > 2 || (argc == 2 && wcscmp(argv[1], L"--query-driver"))) {
        puts("Usage: WindfallAx211Check [--query-driver]");
        return 1;
    }
    int result = CheckPresent(argc == 2);
    if (result == 1) puts("Windows device inventory is unavailable. No result.");
    puts("Built-in AirDrop is not available in this driver milestone.");
    return result;
}
