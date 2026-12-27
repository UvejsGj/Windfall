// Standard user, no network, driver installation or device state changes.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include "link-status.h"
#include <stdio.h>
#include <wchar.h>
#include "pinned.h"
#include "firmware.h"
#include "calibration-host.h"
#include "startup-host.h"
#include "channel.h"
#include "packet.h"
#include "retirement.h"
#include "pnvm-status.h"
#include "pnp-inventory.h"

static const GUID WfInterface = WF_INTERFACE_GUID;

// Fixed caller buffers. Reject directories, devices and reparse points,
// and refuse extra trailing bytes instead of parsing a truncated prefix.
static DWORD ReadReply(const WCHAR *path, BYTE *out, DWORD capacity)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info;
    DWORD read = 0;
    BOOL ok = GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &info) &&
              !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
              !info.nFileSizeHigh && info.nFileSizeLow && info.nFileSizeLow <= capacity &&
              ReadFile(h, out, info.nFileSizeLow, &read, NULL) && read == info.nFileSizeLow;
    CloseHandle(h);
    return ok ? read : 0;
}

static int TraceCount(const WCHAR *s, unsigned *value)
{
    if (!*s || (*s == L'0' && s[1])) return 0;
    unsigned n = 0;
    for (; *s; ++s) {
        if (*s < L'0' || *s > L'9') return 0;
        n = n * 10u + (unsigned)(*s - L'0');
        if (n > 65536) return 0;
    }
    *value = n;
    return 1;
}

static int InspectRetirement(WCHAR **args)
{
    unsigned issued, confirmed;
    BYTE data[WfSavedCount][WfFlushReply];
    WF_SAVED_RECORD records[WfSavedCount];
    WF_QUEUE_OBSERVATION observation;
    puts("Offline records only. DMA retirement unverified. Never reuse buffers based on this result.");
    if (!TraceCount(args[0], &issued) || !TraceCount(args[1], &confirmed) || confirmed > issued) {
        puts("Expected full per-queue counts with 0 <= confirmed <= issued <= 65536.");
        return 5;
    }
    for (unsigned i = 0; i < WfSavedCount; ++i) {
        records[i].data = data[i];
        records[i].bytes = ReadReply(args[i + 2], data[i], sizeof(data[i]));
    }
    WF_TRACE_RESULT result = WfInspectRetirement(records, issued, confirmed, &observation);
    if (result != WfTraceParsed) {
        if (result == WfTraceAdd) puts("Missing, unsupported or mismatched queue allocation.");
        if (result == WfTraceFlush) puts("Missing, unsupported or mismatched flush records.");
        if (result == WfTraceRemove) puts("Missing, unsupported or mismatched queue removal.");
        return 5;
    }
    printf("Submitted %u, confirmed %u. Initial %u, expected %u, before flush %u, after flush %u.\n",
           issued, confirmed, observation.initial, observation.expected, observation.before, observation.after);
    unsigned warnings = observation.warnings;
    if (warnings & WfTraceEmpty) puts("No submissions to verify.");
    if (warnings & WfTracePending) puts("Some sends are unconfirmed.");
    if (warnings & WfTraceMoved) puts("The flush advanced the read pointer. Frames may have been discarded.");
    if (warnings & WfTracePosition) puts("The final pointer disagrees with the submission count.");
    if (warnings & WfTraceRemoveBody) puts("REMOVE has a payload. This differs from the header-only simulation.");
    else puts("REMOVE has a header only. This does not establish a DMA fence.");
    if (!warnings) puts("Queue records agree. Capture origin and timing remain unverified.");
    return warnings ? 6 : 0;
}

static int InspectChannel(const WCHAR *nvPath, const WCHAR *mccPath)
{
    BYTE nvm[WF_NVM_V4_BYTES], mcc[WF_MCC_MAX_BYTES];
    DWORD n = ReadReply(nvPath, nvm, sizeof(nvm));
    DWORD m = ReadReply(mccPath, mcc, sizeof(mcc));
    WF_CHANNEL_REPORT r;
    if (!WfInspectChannel6(nvm, n, mcc, m, &r)) {
        puts("Missing or malformed offline reply bodies. No channel decision.");
        return 5;
    }
    printf("Channel 6 offline flags. NVM %08X (%u entries), MCC %08X (%u entries).\n",
           r.nvmFlags, r.nvmCount, r.mccFlags, r.mccCount);
    unsigned warnings = WfChannelWarnings(&r);
    if (warnings & WfNoBand) puts("2.4 GHz capability missing.");
    if (warnings & WfNoChains) puts("Missing transmit or receive chains.");
    if (warnings & WfNoProfile) puts("Regional profile unavailable or inconclusive.");
    if (warnings & WfNoValid) puts("Channel validity missing.");
    if (warnings & WfNoActive) puts("Active channel flag missing.");
    if (warnings & WfNoWidth) puts("20 MHz flag missing.");
    if (warnings & WfRestrictions) puts("Radar, indoor, concurrency or spreading conditions need review.");
    if (warnings & WfNoRegion) puts("No specific regional code in the reply.");
    if (warnings & WfNoOrigin) puts("Regional source is missing, a query or inconclusive.");
    if (warnings & WfLegacyNoIr) puts("Legacy NVM check flags no initiation of radiation. Review the current rules.");
    if (warnings & WfUnknownFlags) puts("Unrecognized high channel bits.");
    if (r.status == 1) puts("Profile unchanged. The previous profile and its freshness are unverified.");
    puts("Unauthenticated snapshots only. Physical transmission remains disabled.");
    return warnings ? 6 : 0;
}

// Saved snapshots only. Keep raw revision IDs and calibration identifiers
// out of the output. A PNVM declaration alone cannot validate an image.
static int InspectIdentity(const WF_IMAGE *image, const WF_PNVM *profiles,
                           const WCHAR *reportPath, const WCHAR *alivePath)
{
    WF_REPORT report = {0};
    BYTE packet[WF_FW_PREFIX + WF_ALIVE_BYTES];
    WF_ALIVE alive;
    puts("Unauthenticated snapshots only. No profile applied. Physical startup disabled.");
    DWORD bytes = ReadReply(reportPath, (BYTE *)&report, sizeof(report));
    if (!WfValidReply(&report, bytes)) {
        puts("Missing or malformed identity report.");
        return 5;
    }
    bytes = ReadReply(alivePath, packet, sizeof(packet));
    if (bytes != sizeof(packet) || !WfFwRecord(packet, bytes) ||
        !WfDecodeAlive(packet, bytes, image->aliveVersion, &alive)) {
        puts("Missing or malformed ALIVE v6 record.");
        return 5;
    }
    int imageMatch = WfTypeMatch(&report, image);
    if (!imageMatch && (WfMacType(report.hardwareRevision) != WF_SOF_TYPE ||
                       WfRfType(report.rfId) != image->rf)) {
        puts("Controller or radio type outside the pinned pair.");
        return 6;
    }
    if (!WfFindProfile(&report, image, profiles, alive.sku)) {
        puts("No unique calibration match for this identity and all three SKU words.");
        return 6;
    }
    if (!imageMatch) {
        puts("Calibration declaration only. Controller type differs from the firmware image.");
        return 6;
    }
    puts("Image types and one calibration profile match the supplied records.");
    return 0;
}

static int InspectPair(const WCHAR *ucode, const WCHAR *pnvm,
                       const WCHAR *reportPath, const WCHAR *alivePath, const WCHAR *completionPath)
{
    const DWORD imageBytes = WF_UCODE_SIZE, pnvmBytes = WF_PNVM_SIZE;
    BYTE *data = ReadPinned(ucode, imageBytes, WF_UCODE_SHA256);
    WF_IMAGE image = {0};
    BOOL ok = data && WfParseImage(data, imageBytes, &image) &&
              image.resetHandshake && WfRadioFixture(&image) && HostStagePinned(data, imageBytes);
    if (data) HeapFree(GetProcessHeap(), 0, data);
    if (!ok) {
        puts("Cannot verify or prepare the firmware fixture in host memory.");
        return 5;
    }
    data = ReadPinned(pnvm, pnvmBytes, WF_PNVM_SHA256);
    WF_PNVM profiles = {0};
    ok = data && WfParsePnvm(data, pnvmBytes, &image, &profiles) &&
         CheckCopies(data, pnvmBytes, &image, &profiles);
    if (data) HeapFree(GetProcessHeap(), 0, data);
    if (!ok) {
        puts("PNVM unavailable or different from the approved offline fixture.");
        return 5;
    }
    if (reportPath && alivePath) {
        int result = InspectIdentity(&image, &profiles, reportPath, alivePath);
        if (result || !completionPath) return result;
        BYTE packet[WF_PNVM_STATUS_BYTES];
        DWORD bytes = ReadReply(completionPath, packet, sizeof(packet));
        unsigned status;
        if (!WfDecodePnvmStatus(packet, bytes, image.radio.pnvm, &status)) {
            puts("Missing or malformed PNVM completion v1 record.");
            return 5;
        }
        // This record carries no SKU or session proof.
        if (status) {
            puts("PNVM completion reports nonzero status. No hardware conclusion.");
            return 6;
        }
        puts("PNVM completion reports zero status. Session association unverified.");
        return 0;
    }
    printf("Verified offline pair. API %u, build %08X, %u CPUs, %u runtime records.\n",
           image.api, image.build, image.processors, image.sections);
    printf("Offline layout: %u LMAC, %u UMAC, %u paging sections, %u payload bytes.\n",
           image.layout.count[WfLmac], image.layout.count[WfUmac],
           image.layout.count[WfPaging], WfLayoutBytes(&image.layout));
    printf("Firmware startup notification: ALIVE v%u.\n", image.aliveVersion);
    puts("Firmware advertises the reset handshake. No reset issued.");
    puts("Offline packet formats match the simulator. No radio commands sent.");
    puts("SCD queue v3/reply v2 and TX flush v2/reply v1. No DMA retirement observed.");
    printf("LAR %u, Wi-Fi MCC API %u, multi-MCC %u, 11ax MCC %u. Metadata only.\n",
           image.lar, image.wifiMcc, image.multiMcc, image.mcc11ax);
    printf("MAC v%u and link v%u. Station version unlisted. Physical setup disabled.\n",
           image.radio.mac, image.radio.link);
    printf("NVM reply v%u and MCC reply v%u. No live channel permissions checked.\n",
           image.radio.nvm, image.radio.mcc);
    puts("Offline copy verified: 13944 loader bytes and 58 runtime sections.");
    puts("Verified 8 calibration payloads across 4 candidates, 54824 bytes in memory.");
    printf("MAC type %03X, RF type %03X, %u candidate PNVM profiles.\n",
           image.mac, image.rf, profiles.count);
    unsigned sof = 0;
    for (unsigned i = 0; i < profiles.count; ++i)
        if (profiles.profiles[i].declaresSof) ++sof;
    printf("PNVM also lists MAC %03X / RF %03X in %u of %u profiles.\n",
           WF_SOF_TYPE, image.rf, sof, profiles.count);
    puts("Hardware unverified. No profile selected. No driver or radio access.");
    return 0;
}

// Bind the optional interface query to the one matched PnP instance.
static int QueryDriver(DEVINST instance, BOOL receive)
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
    if (receive) {
        WF_RX_REPORT rx = {0};
        BOOL read = DeviceIoControl(h, WF_RX_QUERY, NULL, 0, &rx, sizeof(rx), &bytes, NULL);
        CloseHandle(h);
        if (!read || !WfValidRxReply(&rx, bytes)) {
            puts("No valid receive-lab report. Leave the installed driver in place.");
            return 3;
        }
        printf("Receive lab: %u of %u slots prepared in host memory. Radio inactive.\n",
               rx.prepared, rx.slots);
        return 0;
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
        if (WfMacType(reply.hardwareRevision) == WF_SOF_TYPE && WfRfType(reply.rfId) == WF_RF_TYPE)
            puts("SOF/GF is an offline calibration candidate only. Hardware startup is blocked.");
        printf("Stop. This build requires MAC %03X and RF %03X. Restore the Intel driver.\n",
               WF_MAC_TYPE, WF_RF_TYPE);
        return 6;
    }
    puts("Chip types match. A confirmed SKU is still required.");
    return 0;
}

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

static int PackageInfo(DEVINST instance)
{
    WCHAR version[64], inf[64], section[256], service[64];
    if (!ReadPackageField(instance, &DEVPKEY_Device_DriverVersion, version, ARRAYSIZE(version)) ||
        !ReadPackageField(instance, &DEVPKEY_Device_DriverInfPath, inf, ARRAYSIZE(inf)) ||
        !ReadPackageField(instance, &DEVPKEY_Device_DriverInfSection, section, ARRAYSIZE(section)) ||
        !ReadPackageField(instance, &DEVPKEY_Device_Service, service, ARRAYSIZE(service))) return 1;
    printf("{\"version\":\"%ls\",\"inf\":\"%ls\",\"section\":\"%ls\",\"service\":\"%ls\"}\n",
           version, inf, section, service);
    return 0;
}

static WF_LINK ReadLink(DEVINST instance)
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
    return WfLinkState(&row, &guid);
}

static int CheckPresent(BOOL query, BOOL package, BOOL receive, BOOL resources)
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
    if (!package && !resources) puts("Matched Intel AX211 (8086:7A70, subsystem 00948086, revision 11).");
    ULONG state = 0, problem = 0;
    if (CM_Get_DevNode_Status(&state, &problem, target, 0) != CR_SUCCESS) return 1;
    if ((state & DN_HAS_PROBLEM) || !(state & DN_STARTED)) {
        printf("Windows has not started this device successfully. Problem code %lu.\n", problem);
        return 4;
    }
    if (package) return PackageInfo(target);
    if (resources) return WfPnpCheck(target);
    puts("Windows reports the device is started.");
    if (query || receive) return QueryDriver(target, receive);
    switch (ReadLink(target)) {
    case WfLinkActive:
        puts("Wi-Fi is connected through this AX211. Replacing the driver would disconnect it.");
        break;
    case WfLinkDisconnected:
        puts("Windows reports this AX211 is disconnected.");
        break;
    default:
        puts("Cannot confirm the Wi-Fi connection state.");
    }
    puts("Keep the Intel driver installed.");
    puts("Checked Windows device information only. No hardware access requested.");
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc == 4 + WfSavedCount && !wcscmp(argv[1], L"--inspect-retirement"))
        return InspectRetirement(argv + 2);
    if (argc == 4 && !wcscmp(argv[1], L"--inspect-channel"))
        return InspectChannel(argv[2], argv[3]);
    if (argc == 4 && !wcscmp(argv[1], L"--inspect-pair"))
        return InspectPair(argv[2], argv[3], NULL, NULL, NULL);
    if (argc == 6 && !wcscmp(argv[1], L"--inspect-identity"))
        return InspectPair(argv[2], argv[3], argv[4], argv[5], NULL);
    if (argc == 7 && !wcscmp(argv[1], L"--inspect-calibration"))
        return InspectPair(argv[2], argv[3], argv[4], argv[5], argv[6]);
    BOOL package = argc == 2 && !wcscmp(argv[1], L"--driver-info");
    BOOL query = argc == 2 && !wcscmp(argv[1], L"--query-driver");
    BOOL receive = argc == 2 && !wcscmp(argv[1], L"--query-rx");
    BOOL resources = argc == 2 && !wcscmp(argv[1], L"--check-resources");
    if (argc != 1 && !package && !query && !receive && !resources) {
        puts("Usage: WindfallAx211Check [--driver-info | --check-resources | --query-driver | --query-rx]");
        puts("       WindfallAx211Check --inspect-pair <ucode file> <pnvm file>");
        puts("       WindfallAx211Check --inspect-identity <ucode file> <pnvm file> <report> <ALIVE>");
        puts("       WindfallAx211Check --inspect-calibration <ucode file> <pnvm file> <report> <ALIVE> <completion>");
        puts("       WindfallAx211Check --inspect-channel <NVM v4 body> <MCC v6 body>");
        puts("       WindfallAx211Check --inspect-retirement <issued> <confirmed> <add> <allocated> <flush> <flushed> <remove> <removed>");
        return 1;
    }
    int result = CheckPresent(query, package, receive, resources);
    if (result == 1 && !resources) puts("Windows device inventory is unavailable. No result.");
    if (!package && !resources) puts("Built-in AirDrop is not available in this driver milestone.");
    return result;
}
