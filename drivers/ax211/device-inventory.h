// Shared Windows inventory only. No device writes or WLAN API calls.
#pragma once
#include "link-status.h"
#include "probe.h"

// Limit the machine-readable report to package metadata. No PCI instance
// path, network names, MAC address or user identifiers leave this process.
static BOOL ReadPackageField(DEVINST instance, const DEVPROPKEY *key, WCHAR *out, ULONG capacity)
{
    DEVPROPTYPE type;
    ULONG size = capacity * sizeof(WCHAR);
    if (CM_Get_DevNode_PropertyW(instance, key, &type, (PBYTE)out, &size, 0) != CR_SUCCESS ||
        type != DEVPROP_TYPE_STRING || size < 2 * sizeof(WCHAR) ||
        size > capacity * sizeof(WCHAR) || size % sizeof(WCHAR)) return FALSE;
    ULONG n = size / sizeof(WCHAR) - 1;
    if (out[n]) return FALSE;
    for (ULONG i = 0; i < n; ++i) {
        WCHAR c = out[i];
        if (!(c >= L'0' && c <= L'9') && !(c >= L'A' && c <= L'Z') &&
            !(c >= L'a' && c <= L'z') && c != L'_' && c != L'-' && c != L'.') return FALSE;
    }
    return TRUE;
}

static WF_LINK ReadLink(DEVINST instance, GUID *matched)
{
    HKEY key;
    if (CM_Open_DevNode_Key(instance, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting,
                           &key, CM_REGISTRY_SOFTWARE) != CR_SUCCESS) return WfLinkUnknown;
    WCHAR value[39] = {0};
    DWORD size = sizeof(value);
    LSTATUS result = RegGetValueW(key, NULL, L"NetCfgInstanceId", RRF_RT_REG_SZ, NULL, value, &size);
    RegCloseKey(key);
    GUID guid;
    if (result != ERROR_SUCCESS || size != sizeof(value) || value[0] != L'{' || value[37] != L'}' ||
        value[38] || FAILED(IIDFromString(value, &guid))) return WfLinkUnknown;
    MIB_IF_ROW2 row = {0};
    if (ConvertInterfaceGuidToLuid(&guid, &row.InterfaceLuid) != NO_ERROR ||
        GetIfEntry2Ex(MibIfEntryNormalWithoutStatistics, &row) != NO_ERROR) return WfLinkUnknown;
    if (matched) *matched = guid;
    return WfLinkState(&row, &guid);
}

static int WfFindTarget(DEVINST *out)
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
    if (matches != 1) return 2;
    *out = target;
    return 0;
}
