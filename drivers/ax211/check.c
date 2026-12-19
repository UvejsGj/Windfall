// Standard user, no network, driver installation or device state changes.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <wchar.h>
#include <bcrypt.h>
#include "firmware.h"

static const GUID WfInterface = WF_INTERFACE_GUID;

// Pin a single, documented fixture pair. Hash and inspect the same bytes.
// No firmware data or filenames cross the driver boundary.
static BYTE *ReadPinned(const WCHAR *path, DWORD size, const char *expected)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    BY_HANDLE_FILE_INFORMATION info;
    BYTE *data = NULL;
    DWORD read = 0;
    if (GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
        !info.nFileSizeHigh && info.nFileSizeLow == size) {
        data = HeapAlloc(GetProcessHeap(), 0, size);
    }
    BOOL ok = data && ReadFile(file, data, size, &read, NULL) && read == size;
    CloseHandle(file);
    if (!data) return NULL;
    BYTE digest[32];
    if (ok && BCRYPT_SUCCESS(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, data, size,
                                      digest, sizeof(digest)))) {
        char hex[65];
        for (unsigned i = 0; i < sizeof(digest); ++i)
            sprintf_s(hex + 2 * i, sizeof(hex) - 2 * i, "%02X", (unsigned int)digest[i]);
        if (!strcmp(hex, expected)) return data;
    }
    HeapFree(GetProcessHeap(), 0, data);
    return NULL;
}

static int InspectPair(const WCHAR *ucode, const WCHAR *pnvm)
{
    const DWORD imageBytes = 1737112, pnvmBytes = 55208;
    BYTE *data = ReadPinned(ucode, imageBytes,
        "7423E128E22EE9A6B6B3167DE7E1E7977A3F03313D7D928557A1CA7CC30AC019");
    WF_IMAGE image = {0};
    BOOL ok = data && WfParseImage(data, imageBytes, &image);
    if (data) HeapFree(GetProcessHeap(), 0, data);
    if (!ok) {
        puts("Firmware unavailable or different from the approved offline fixture.");
        return 5;
    }
    data = ReadPinned(pnvm, pnvmBytes,
        "7340883F82BF6151C7494B32C73AEFC690817B1FD3F67C39FD54070AC8F30345");
    WF_PNVM profiles = {0};
    ok = data && WfParsePnvm(data, pnvmBytes, &image, &profiles);
    if (data) HeapFree(GetProcessHeap(), 0, data);
    if (!ok) {
        puts("PNVM unavailable or different from the approved offline fixture.");
        return 5;
    }
    printf("Verified offline pair. API %u, build %08X, %u CPUs, %u runtime records.\n",
           image.api, image.build, image.processors, image.sections);
    printf("Offline layout: %u LMAC, %u UMAC, %u paging sections, %u payload bytes.\n",
           image.layout.count[WfLmac], image.layout.count[WfUmac],
           image.layout.count[WfPaging], WfLayoutBytes(&image.layout));
    printf("MAC type %03X, RF type %03X, %u candidate PNVM profiles.\n",
           image.mac, image.rf, profiles.count);
    puts("Hardware unverified. No profile selected. No driver or radio access.");
    return 0;
}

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
    printf("Probe v2. MAC type %03X, RF type %03X.\n",
           WfMacType(reply.hardwareRevision), WfRfType(reply.rfId));
    WF_IMAGE target = {0};
    target.mac = WF_MAC_TYPE;
    target.rf = WF_RF_TYPE;
    if (!WfTypeMatch(&reply, &target)) {
        puts("Controller or radio differs from the research target.");
        return 6;
    }
    puts("Chip types match. A confirmed SKU is still required.");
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
    if (argc == 4 && !wcscmp(argv[1], L"--inspect-pair"))
        return InspectPair(argv[2], argv[3]);
    if (argc > 2 || (argc == 2 && wcscmp(argv[1], L"--query-driver"))) {
        puts("Usage: WindfallAx211Check [--query-driver]");
        puts("       WindfallAx211Check --inspect-pair <ucode file> <pnvm file>");
        return 1;
    }
    int result = CheckPresent(argc == 2);
    if (result == 1) puts("Windows device inventory is unavailable. No result.");
    puts("Built-in AirDrop is not available in this driver milestone.");
    return result;
}
