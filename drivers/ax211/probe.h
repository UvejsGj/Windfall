// Shared by the KMDF driver, read-only Windows checker and host tests.
#pragma once
#define WF_PCI_ID L"PCI\\VEN_8086&DEV_7A70&SUBSYS_00948086&REV_11"
#define WF_DEVICE_TYPE 0x8321u
#define WF_INTERFACE_GUID {0x93787187,0x6b08,0x45d3,{0x8f,0x1a,0x53,0xc1,0x07,0x11,0xd9,0x10}}
#define WF_QUERY CTL_CODE(WF_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)
#define WF_RX_QUERY CTL_CODE(WF_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define WF_VERSION 2u
#define WF_PCI_BYTES 48u
#define WF_HW_REV 0x28u
#define WF_HW_RF_ID 0x9cu
#define WF_WINDOW (WF_HW_RF_ID + 4u)
#define WF_MAC_TYPE 0x037u
#define WF_RF_TYPE  0x10du
#define WF_ALIVE_VERSION 6u

#ifndef _KERNEL_MODE
static inline int WfInstanceMatches(const wchar_t *id)
{
    const size_t n = sizeof(WF_PCI_ID) / sizeof(wchar_t) - 1;
    return id && !_wcsnicmp(id, WF_PCI_ID, n) && id[n] == L'\\' && id[n + 1] != 0;
}
#endif

// Fixed-width, pointer-free reply. No caller-selected registers or addresses.
typedef struct {
    unsigned int size, version, vendorDevice, subsystem, revision, hardwareRevision, rfId, radioReady;
} WF_REPORT;
typedef char WF_REPORT_SIZE_CHECK[sizeof(WF_REPORT) == 32 ? 1 : -1];

// Fixed-size diagnostic reply. No device or host addresses cross the boundary.
typedef struct {
    WF_REPORT identity;
    unsigned int size, version, slots, prepared;
} WF_RX_REPORT;
typedef char WF_RX_REPORT_SIZE_CHECK[sizeof(WF_RX_REPORT) == 48 ? 1 : -1];

static inline unsigned int WfMacType(unsigned int rev) { return (rev >> 4) & 0xfffu; }
static inline unsigned int WfRfType(unsigned int id) { return (id >> 12) & 0xfffu; }

static inline unsigned int WfDword(const unsigned char *p)
{
    return p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) |
           ((unsigned int)p[3] << 24);
}

// Type 0 PCI header, including subsystem vendor 8086 and device 0094.
static inline int WfMatchPci(const unsigned char *p, size_t bytes)
{
    return p && bytes == WF_PCI_BYTES && WfDword(p) == 0x7a708086u &&
           WfDword(p + 0x2c) == 0x00948086u && p[8] == 0x11 &&
           p[10] == 0x80 && p[11] == 0x02 && (p[14] & 0x7f) == 0;
}

static inline int WfValidRevision(unsigned int rev)
{
    return rev != 0 && rev != 0xffffffffu;
}

static inline int WfReport(const unsigned char *pci, size_t bytes, unsigned int rev,
                           unsigned int rfId, WF_REPORT *r)
{
    WF_REPORT empty = {0};
    if (!r) return 0;
    *r = empty;
    if (!WfMatchPci(pci, bytes) || !WfValidRevision(rev) || !WfValidRevision(rfId)) return 0;
    r->size = sizeof(*r);
    r->version = WF_VERSION;
    r->vendorDevice = WfDword(pci);
    r->subsystem = WfDword(pci + 0x2c);
    r->revision = pci[8];
    r->hardwareRevision = rev;
    r->rfId = rfId;
    r->radioReady = 0; // Neither build starts firmware or enables the radio.
    return 1;
}

static inline int WfValidReply(const WF_REPORT *r, size_t bytes)
{
    return r && bytes == sizeof(*r) && r->size == bytes && r->version == WF_VERSION &&
           r->vendorDevice == 0x7a708086u && r->subsystem == 0x00948086u &&
           r->revision == 0x11 && WfValidRevision(r->hardwareRevision) &&
           WfValidRevision(r->rfId) && !r->radioReady;
}

static inline int WfQueryAllowed(unsigned int code, size_t input, size_t output)
{
    return code == WF_QUERY && input == 0 && output >= sizeof(WF_REPORT);
}

static inline int WfWindowAllowed(unsigned int count, unsigned long long start, unsigned int length)
{
    return count == 1 && start != 0 && !(start & 3u) &&
           start <= 0x7fffffffffffffffull - WF_WINDOW && length >= WF_WINDOW;
}
