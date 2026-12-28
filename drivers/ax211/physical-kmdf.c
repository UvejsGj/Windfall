// Static library. No loadable image, PCI configuration writes, fallback
// domain, caller-selected physical addresses, or user mapping.
#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h>
#include "physical-kmdf.h"
#include "startup-kmdf.h"
#include "physical.h"
#include "lifecycle.h"
#include "radio-transport.h"
#include "pci-kmdf.h"
#include "vector-kmdf.h"
#include "msix-route.h"
#include "msix-window.h"

#define WF_PHYS_TAG 'pAfW'
#define WF_BAR_BYTES (WfRxProducer + sizeof(ULONG))
C_ASSERT(PAGE_SIZE == WF_RX_PAGE);
C_ASSERT(IOMMU_ACCESS_READ == WF_DEVICE_READ && IOMMU_ACCESS_WRITE == WF_DEVICE_WRITE);

typedef struct {
    PMDL mdl;
    unsigned char *cpu;
    unsigned bytes, span;
    IOMMU_DMA_LOGICAL_ADDRESS address;
} WF_PRIVATE_PAGE;

struct WF_PHYSICAL {
    WDFDEVICE device;
    PUCHAR base;
    WF_VECTOR_SET vectors;
    WF_MSIX_CSR msix;
    WDFINTERRUPT primary;
    volatile LONG *removed;
    WF_BOARD board;
    WF_SHUTDOWN stop;
    DMA_IOMMU_INTERFACE_EX api;
    PIOMMU_DMA_DEVICE token;
    PIOMMU_DMA_DOMAIN domain;
    WF_REMAP remap;
    WF_TRANSPORT transport;
    WF_PRIVATE_PAGE pages[WF_DMA_SLOTS];
    unsigned count;
    BOOLEAN attached, attempted, unexpectedAddress, retain;
};

static int Present(WF_PHYSICAL *p)
{
    return p->removed && !InterlockedCompareExchange(p->removed, 0, 0);
}

// The owner keeps this mapping resident until callbacks and removal
// notifications have drained. No wait or pageable operation from the ISR.
static int ReadBar(void *context, unsigned reg, unsigned *v)
{
    WF_PHYSICAL *p = context;
    if ((reg & 3) || reg >= WF_BAR_BYTES || !Present(p)) return 0;
    *v = READ_REGISTER_ULONG((PULONG)(p->base + reg));
    if (*v == ~0u || (*v & ~15u) == 0xa5a5a5a0u || (*v & ~15u) == 0x5a5a5a50u)
        InterlockedExchange(p->removed, 1);
    return Present(p);
}

static int WriteBar(WF_PHYSICAL *p, unsigned reg, unsigned v)
{
    if ((reg & 3) || reg >= WF_BAR_BYTES || !Present(p)) return 0;
    WRITE_REGISTER_ULONG((PULONG)(p->base + reg), v);
    return Present(p);
}

static int PowerReadBar(void *context, unsigned reg, unsigned *v)
{
    WF_PHYSICAL *p = context;
    return !p->msix.failed && WfControlReadable(reg) && ReadBar(context, reg, v);
}

static int PowerWriteBar(void *context, unsigned reg, unsigned before, unsigned value)
{
    WF_PHYSICAL *p = context;
    if (!p->attached) return 0;
    if (p->msix.base) {
        if (!WfMxPowerTransition(&p->msix, reg, before, value)) return 0;
    } else if (!WfControlChange(reg, before, value)) return 0;
    p->retain = TRUE;
    return WriteBar(p, reg, value);
}

static int StartReadBar(void *context, unsigned reg, unsigned *v)
{
    WF_PHYSICAL *p = context;
    if (p->msix.base && reg == WfCause) return WfMxCause(&p->msix, v);
    return (reg == WF_HW_REV || reg == WF_HW_RF_ID || reg == WfBootCtrl ||
            reg == WfCause) && ReadBar(context, reg, v);
}

static int StartWriteBar(void *context, unsigned reg, unsigned v)
{
    WF_PHYSICAL *p = context;
    if (p->remap.mapped != WF_DMA_SLOTS || p->remap.dirty || p->remap.revoked ||
        p->stop.requested || p->stop.lost || !p->attached) return 0;
    int runtime = p->transport.phase == WfPortDone;
    if (runtime && reg != WfRxProducer && reg != WfMask && reg != WfCause && reg != WfFlow)
        return 0;
    switch (reg) {
    case WfContextAddr: if (v != WfDmaAddress(WfRxBlockCount + WfContextV2)) return 0; break;
    case WfLoaderAddr: if (v != WfDmaAddress(WfRxBlockCount + WfLoader)) return 0; break;
    case WfContextAddr + 4: case WfLoaderAddr + 4: if (v) return 0; break;
    case WfLoaderSize: if (v != WF_IML_BYTES) return 0; break;
    case WfRxProducer:
        if (runtime ? (v >= WF_RX_SLOTS || (v & 7u)) : v != WF_RX_SEED) return 0;
        break;
    case WfMask:
        if (v && (runtime ? (v != WF_RUNTIME_MASK && v != WF_RUNTIME_STOP) :
                            v != WF_START_MASK)) return 0;
        break;
    case WfCause: if (!v || (v & ~(runtime ? WF_RUNTIME_MASK : WF_START_MASK))) return 0; break;
    case WfFlow: if (v != 0x40030000u) return 0; break;
    case WfBootCtrl: {
        unsigned current;
        if (!ReadBar(p, reg, &current) || (current & (WF_FOREIGN | WF_BOOT_BITS)) ||
            !(current & WF_HOST_OWN) || v != (current | 2u)) return 0;
        break;
    }
    default: return 0;
    }
    if (p->msix.base) {
        if (reg == WfMask) return WfMxMask(&p->msix, v);
        if (reg == WfCause) return WfMxAck(&p->msix, v);
        // RX was acknowledged in the flow bank together with the cause.
        if (reg == WfFlow) return WfMxPresent(&p->msix) && !(p->msix.fh & WF_MX_RX);
    }
    return WriteBar(p, reg, v);
}

static void OrderMemory(void *context)
{
    UNREFERENCED_PARAMETER(context);
    KeMemoryBarrier();
}

static int ShutdownRead(void *context, unsigned reg, unsigned *v)
{
    WF_PHYSICAL *p = context;
    if (p->msix.ready && reg == WfCause) {
        unsigned hw;
        if (!WfMxCause(&p->msix, v) || !WfMxRead(&p->msix, WfMsixHw, &hw)) return 0;
        *v |= hw & WfResetDone;
        if (hw & WF_MX_HW_ERROR) *v |= WF_CAUSE_FATAL;
        return 1;
    }
    if (p->msix.ready && reg == WfInterruptMask && !WfMxVerify(&p->msix)) return 0;
    if (reg != WfInterfaceCsr && reg != WfPowerCsr && reg != WfInterruptMask &&
        reg != WfCause && reg != WfPrphReadData) return 0;
    return ReadBar(context, reg, v);
}

static int ShutdownWrite(void *context, unsigned reg, unsigned v)
{
    WF_PHYSICAL *p = context;
    switch (reg) {
    case WfPowerCsr: {
        unsigned current;
        if (!ReadBar(p, reg, &current) || (v ^ current) != WfMacRequest) return 0;
        break;
    }
    case WfCause:
        if (v != WfResetDone) return 0;
        if (p->msix.ready) return WfMxResetAck(&p->msix);
        break;
    case WfPrphReadAddress: if (v != WF_RX_CONFIG && v != WF_RX_STATUS) return 0; break;
    case WfPrphWriteAddress:
        if (v != (p->stop.acknowledged ? WF_RX_CONFIG : WF_RESET_BELL)) return 0;
        break;
    case WfPrphWriteData:
        if (v != (p->stop.acknowledged ? 0u : 3u)) return 0;
        break;
    default: return 0;
    }
    return WriteBar(p, reg, v);
}

static int StopRx(void *context)
{
    WF_SHUTDOWN *s = &((WF_PHYSICAL *)context)->stop;
    if (WfFirmwareStop(s)) return WfStopSucceeded;
    return s->timedOut && !s->lost ? WfStopTimedOut : WfStopFailed;
}

static int RxStatus(void *context, unsigned *cfg, unsigned *status)
{
    return WfFirmwareStatus(&((WF_PHYSICAL *)context)->stop, cfg, status);
}

static int ReadPci(void *context, unsigned char *pci)
{
    WF_PHYSICAL *p = context;
    return !p->msix.failed && Present(p) && ReadControllerPci(p->device, pci) && Present(p);
}

// Private locked pages, never WDF common buffers mapped a second time.
// Logical addresses are reserved by position inside a new, empty domain.
static int TakePage(void *context, unsigned bytes, WF_BLOCK *out)
{
    WF_PHYSICAL *p = context;
    unsigned span = WfDmaSpan(bytes);
    if (!span || !Present(p) || p->remap.consumed || p->count >= WF_DMA_SLOTS) return 0;
    PHYSICAL_ADDRESS low = {0}, high = {0}, skip = {0};
    high.QuadPart = MAXLONGLONG;
    PMDL mdl = MmAllocatePagesForMdlEx(low, high, skip, span, MmCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (!mdl) return 0;
    void *cpu = NULL;
    if (!mdl->Next && !MmGetMdlByteOffset(mdl) && MmGetMdlByteCount(mdl) == span)
        cpu = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                           NormalPagePriority | MdlMappingNoExecute);
    if (!cpu) {
        MmFreePagesFromMdl(mdl);
        ExFreePool(mdl);
        return 0;
    }
    RtlZeroMemory(cpu, span);
    WF_PRIVATE_PAGE *slot = &p->pages[p->count];
    slot->mdl = mdl;
    slot->cpu = cpu;
    slot->bytes = bytes;
    slot->span = span;
    out->logical = WfDmaAddress(p->count++);
    out->handle = slot;
    out->size = bytes;
    return 1;
}

static unsigned char *ViewPage(void *handle)
{
    return ((WF_PRIVATE_PAGE *)handle)->cpu;
}

static void ReturnPage(void *context, void *handle)
{
    WF_PHYSICAL *p = context;
    if (p->remap.dirty || p->remap.mapped || !p->count ||
        handle != &p->pages[p->count - 1]) return;
    WF_PRIVATE_PAGE *slot = handle;
    RtlSecureZeroMemory(slot->cpu, slot->span);
    MmUnmapLockedPages(slot->cpu, slot->mdl);
    MmFreePagesFromMdl(slot->mdl);
    ExFreePool(slot->mdl);
    RtlZeroMemory(slot, sizeof(*slot));
    --p->count;
}

static int MapPage(void *context, unsigned i, const WF_BLOCK *block, unsigned permissions)
{
    WF_PHYSICAL *p = context;
    if (!Present(p) || !p->attached || i >= p->count || p->unexpectedAddress) return 0;
    WF_PRIVATE_PAGE *slot = &p->pages[i];
    if (block->handle != slot || block->size != slot->bytes || !slot->mdl ||
        slot->address || slot->span != WfDmaSpan(block->size)) return 0;
    IOMMU_MAP_PHYSICAL_ADDRESS map = {0};
    map.MapType = MapPhysicalAddressTypeMdl;
    map.Mdl.Mdl = slot->mdl;
    IOMMU_DMA_LOGICAL_ADDRESS requested = WfDmaAddress(i);
    NTSTATUS status = p->api.V2.MapLogicalRangeEx(p->domain, permissions, &map,
        &requested, NULL, NULL, &slot->address);
    if (!NT_SUCCESS(status)) return 0;
    // Record even a mismatched successful mapping for exact rollback.
    if (slot->address != WfDmaAddress(i)) p->unexpectedAddress = TRUE;
    return 1;
}

static int UnmapPage(void *context, unsigned i)
{
    WF_PHYSICAL *p = context;
    if (!p->attached || i >= p->count) return 0;
    WF_PRIVATE_PAGE *slot = &p->pages[i];
    NTSTATUS status = p->api.V2.UnmapLogicalRange(p->domain, slot->address,
                                                  slot->span / PAGE_SIZE);
    if (NT_SUCCESS(status)) slot->address = 0;
    return NT_SUCCESS(status);
}

static int Flush(void *context)
{
    WF_PHYSICAL *p = context;
    return p->attached && NT_SUCCESS(p->api.V2.FlushDomain(p->domain));
}

static int Empty(void *context)
{
    WF_PHYSICAL *p = context;
    return p->attached && !p->remap.mapped && !p->remap.dirty && !p->unexpectedAddress;
}

static int PortMapped(void *context)
{
    WF_PHYSICAL *p = context;
    return Present(p) && p->base && p->attempted && p->attached && p->domain &&
           !p->unexpectedAddress && p->count == WF_DMA_SLOTS &&
           p->remap.mapped == WF_DMA_SLOTS && !p->remap.dirty &&
           p->remap.consumed && !p->remap.revoked && !p->stop.requested && !p->stop.lost;
}

static WF_U64 PortClock(void *context)
{
    UNREFERENCED_PARAMETER(context);
    return KeQueryInterruptTime();
}

static void PortPause(void *context)
{
    UNREFERENCED_PARAMETER(context);
    ControlDelay(1000);
}

// Separate from both the power and reset write policies. Only the fixed
// PNVM notification and the next queue-zero pointer can pass this boundary.
static int PortWrite(void *context, unsigned reg, unsigned value)
{
    WF_PHYSICAL *p = context;
    WF_TRANSPORT *t = &p->transport;
    if (!PortMapped(p) || PortClock(p) >= t->deadline) return 0;
    return WfPortAllowsWrite(t, reg, value) && WriteBar(p, reg, value);
}

_IRQL_requires_(PASSIVE_LEVEL)
WF_TRANSPORT *WfPhysicalPort(WF_PHYSICAL *p)
{
    return p && PortMapped(p) && p->transport.io.memory ? &p->transport : NULL;
}

// The PCI configuration and device resources belong to Windows. Do not
// restore a table, a command bit or a previous driver's interrupt setup.
_IRQL_requires_(PASSIVE_LEVEL)
static int RouteResources(WF_PHYSICAL *p)
{
    UCHAR pci[256] = {0};
    return Present(p) && p->attempted && p->domain && p->token && p->attached &&
           p->msix.base == p->base && WfStartupBinding(p->primary, &p->vectors, &p->msix) &&
           ReadControllerSpan(p->device, pci, sizeof(pci)) && (pci[4] & 7u) == 6u &&
           WfVectorLayout(pci, sizeof(pci), &p->vectors) && Present(p);
}

_IRQL_requires_(PASSIVE_LEVEL)
static int RouteBinding(WF_PHYSICAL *p)
{
    return Empty(p) && !p->remap.consumed && !p->remap.revoked && RouteResources(p);
}

_IRQL_requires_(PASSIVE_LEVEL)
static WF_ROUTE_RESULT RouteAfterReset(void *context, const WF_REPORT *identity)
{
    WF_PHYSICAL *p = context;
    if (p->count || !RouteBinding(p)) return WfRouteUncertain;
    WF_ROUTE_RESULT result = WfMxConfigure(&p->msix, identity, ControlDelay);
    if (result == WfRouteUncertain || !RouteBinding(p)) return WfRouteUncertain;
    return result;
}

static int Grant(void *context, const WF_START_MEMORY *m)
{
    WF_PHYSICAL *p = context;
    if (!Empty(p) || p->count != WF_DMA_SLOTS) return 0;
    if (p->msix.base && (!RouteBinding(p) || !WfMxConfirm(&p->msix, ControlDelay) ||
                         !RouteBinding(p) || !WfMxLaunchable(&p->msix))) {
        p->msix.failed = 1;
        return 0;
    }
    if (!WfGrantPages(&p->remap, m) || !PortMapped(p)) return 0;
    if (p->msix.base) {
        if (!RouteResources(p) || !WfMxLaunchable(&p->msix)) {
            p->msix.failed = 1;
            return 0;
        }
        p->msix.ready = 1;
    }
    WF_RADIO_PORT port = {m, ViewPage, &p->stop, p, PortClock, PortMapped,
                          OrderMemory, PortPause, PortWrite};
    p->transport.io = port;
    return 1;
}

static int Revoke(void *context)
{
    WF_PHYSICAL *p = context;
    RtlSecureZeroMemory(&p->transport, sizeof(p->transport));
    return WfRevokePages(&p->remap) && Empty(p);
}

// No platform, bus-wide or power-rail reset. Query only while in D0
// after interrupt disconnect. Pending is never proof of completion.
_IRQL_requires_(PASSIVE_LEVEL)
static int FunctionReset(void *context)
{
    WF_PHYSICAL *p = context;
    WF_SHUTDOWN *s = &p->stop;
    if (!Present(p) || !s->requested || !s->timedOut || s->lost || s->acknowledged ||
        !p->remap.revoked || !Empty(p) || p->count != WF_DMA_SLOTS) return 0;
    DEVICE_RESET_INTERFACE_STANDARD iface = {0};
    const USHORT size = (USHORT)FIELD_OFFSET(DEVICE_RESET_INTERFACE_STANDARD, QueryBusSpecificResetInfo);
    NTSTATUS status = WdfFdoQueryForInterface(p->device, &GUID_DEVICE_RESET_INTERFACE_STANDARD,
        (PINTERFACE)&iface, size, DEVICE_RESET_INTERFACE_VERSION_1, NULL);
    if (status != STATUS_SUCCESS || !iface.InterfaceDereference) return 0;
    int done = 0;
    if (iface.Size >= size && iface.Version == DEVICE_RESET_INTERFACE_VERSION_1 &&
        iface.DeviceReset && (iface.SupportedResetTypes & (1u << FunctionLevelDeviceReset)) &&
        Present(p) && WfStopQuiet(s) && WfStopOwner(s) && Present(p)) {
        // Recovery is a stop operation. A later D0 entry must reconfigure.
        if (p->msix.base) WfMxInvalidate(&p->msix, WfMxCold);
        done = iface.DeviceReset(iface.Context, FunctionLevelDeviceReset, 0, NULL) == STATUS_SUCCESS;
    }
    iface.InterfaceDereference(iface.Context);
    return done && Present(p) && Empty(p) && Flush(p);
}

static NTSTATUS AttachEmpty(WF_PHYSICAL *p)
{
    NTSTATUS status = IoGetIommuInterfaceEx(DMA_IOMMU_INTERFACE_EX_VERSION_2, 0, &p->api);
    if (!NT_SUCCESS(status)) return status;
    DMA_IOMMU_INTERFACE_V2 *ops = &p->api.V2;
    if (p->api.Version != DMA_IOMMU_INTERFACE_EX_VERSION_2 ||
        p->api.Size < DMA_IOMMU_INTERFACE_EX_V2_SIZE || !ops->CreateDevice ||
        !ops->QueryAvailableDomainTypes || !ops->CreateDomainEx || !ops->AttachDeviceEx ||
        !ops->MapLogicalRangeEx || !ops->UnmapLogicalRange || !ops->FlushDomain ||
        !ops->DetachDeviceEx || !ops->DeleteDomain || !ops->DeleteDevice)
        return STATUS_NOT_SUPPORTED;
    PIOMMU_DMA_DEVICE token = NULL;
    status = ops->CreateDevice(WdfDeviceWdmGetPhysicalDevice(p->device), NULL, &token);
    if (!NT_SUCCESS(status)) return status;
    if (!token) return STATUS_DEVICE_CONFIGURATION_ERROR;
    p->token = token;
    ULONG types = 0;
    ops->QueryAvailableDomainTypes(p->token, &types);
    if (!(types & (1u << DomainTypeTranslate))) return STATUS_NOT_SUPPORTED;
    IOMMU_DMA_DOMAIN_CREATION_FLAGS flags = {0};
    PIOMMU_DMA_DOMAIN domain = NULL;
    status = ops->CreateDomainEx(DomainTypeTranslate, flags, NULL, NULL, &domain);
    if (!NT_SUCCESS(status)) return status;
    if (!domain) return STATUS_DEVICE_CONFIGURATION_ERROR;
    p->domain = domain;
    status = ops->AttachDeviceEx(p->domain, p->token);
    if (NT_SUCCESS(status)) p->attached = TRUE;
    return status;
}

static int AttachVerified(void *context)
{
    WF_PHYSICAL *p = context;
    unsigned char pci[WF_PCI_BYTES];
    unsigned rev, rf, owner, gp, mask, reset;
    if (p->attached || p->token || p->domain || !ReadPci(p, pci) || (pci[4] & 7) != 6 ||
        !WfControlResource(pci, sizeof(pci), 1, p->board.raw, p->board.translated, p->board.length) ||
        !ReadBar(p, WF_HW_REV, &rev) || WfMacType(rev) != WF_MAC_TYPE ||
        !ReadBar(p, WF_HW_RF_ID, &rf) || WfRfType(rf) != WF_RF_TYPE ||
        !ReadBar(p, WfInterfaceCsr, &owner) || (owner & (WF_FOREIGN | WF_BOOT_BITS)) ||
        !ReadBar(p, WfPowerCsr, &gp) || (gp & 0x1d) ||
        !ReadBar(p, WfResetCsr, &reset) || (reset & 0x83u) ||
        !ReadBar(p, WfInterruptMask, &mask) || mask) return 0;
    if (p->msix.base && !WfMxMasked(&p->msix)) return 0;
    return Present(p) && NT_SUCCESS(AttachEmpty(p)) && Present(p);
}

static void Released(void *context)
{
    WF_PHYSICAL *p = context;
    if (Present(p) && Empty(p) && !p->count) p->retain = FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalOpen(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated,
                        volatile LONG *removed, WF_PHYSICAL **out)
{
    if (!out || *out || !device || !raw || !translated || !removed ||
        InterlockedCompareExchange(removed, 0, 0) ||
        WdfCmResourceListGetCount(raw) != WdfCmResourceListGetCount(translated))
        return STATUS_INVALID_PARAMETER;
    WF_VECTOR_SET vectors;
    UCHAR pci[256] = {0};
    if (!WfVectorResources(raw, translated, &vectors) ||
        !ReadControllerSpan(device, pci, sizeof(pci))) return STATUS_DEVICE_CONFIGURATION_ERROR;
    int multi = vectors.count == WfLabVectors;
    if (multi ? (!WfVectorLayout(pci, sizeof(pci), &vectors) || !WfMxAperture(&vectors)) :
                !WfLifeVector(pci, sizeof(pci), vectors.single)) return STATUS_NOT_SUPPORTED;
    ULONG count = 0, length = 0;
    PHYSICAL_ADDRESS address = {0};
    WF_U64 bar = 0;
    for (ULONG i = 0; i < WdfCmResourceListGetCount(raw); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a = WdfCmResourceListGetDescriptor(raw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR b = WdfCmResourceListGetDescriptor(translated, i);
        if (!a || !b || a->Type != b->Type || a->Type == CmResourceTypeMemoryLarge ||
            a->Type == CmResourceTypePort) return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (a->Type != CmResourceTypeMemory) continue;
        if (!ExclusiveMmio(a) || !ExclusiveMmio(b) || a->u.Memory.Length != b->u.Memory.Length)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        ++count;
        bar = (WF_U64)a->u.Memory.Start.QuadPart;
        address = b->u.Memory.Start;
        length = b->u.Memory.Length;
    }
    if (length < WF_BAR_BYTES ||
        !WfControlResource(pci, WF_PCI_BYTES, count, bar, (WF_U64)address.QuadPart, length))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    WF_PHYSICAL *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*p), WF_PHYS_TAG);
    if (!p) return STATUS_INSUFFICIENT_RESOURCES;
    p->vectors = vectors;
    p->base = MmMapIoSpaceEx(address, WF_BAR_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
    if (!p->base) {
        ExFreePoolWithTag(p, WF_PHYS_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    p->device = device;
    p->removed = removed;
    if (multi && !WfMxMapWindow(&p->msix, &p->vectors, address, p->base, removed)) {
        MmUnmapIoSpace(p->base, WF_BAR_BYTES);
        ExFreePoolWithTag(p, WF_PHYS_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    WF_BOARD board = {
        {p, PowerReadBar, PowerWriteBar, ControlDelay},
        {p, StartReadBar, StartWriteBar, OrderMemory},
        bar, (WF_U64)address.QuadPart, length, ReadPci, Grant, Revoke, StopRx, RxStatus,
        Empty, AttachVerified, Released, FunctionReset, multi ? RouteAfterReset : NULL
    };
    p->board = board;
    WF_SHUTDOWN stop = {p, ShutdownRead, ShutdownWrite, ControlDelay};
    p->stop = stop;
    WF_REMAP remap = {p, MapPage, UnmapPage, Flush};
    p->remap = remap;
    *out = p;
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalPrepare(WF_PHYSICAL *p, WDFINTERRUPT interrupt,
                           const unsigned char *image, size_t bytes)
{
    if (!p || !Present(p) || !p->base || p->attempted || !interrupt ||
        WdfInterruptGetDevice(interrupt) != p->device ||
        !image || bytes != WF_UCODE_SIZE) return STATUS_INVALID_PARAMETER;
    if (p->msix.base) {
        UCHAR pci[256] = {0};
        if (!ReadControllerSpan(p->device, pci, sizeof(pci)) ||
            !WfVectorLayout(pci, sizeof(pci), &p->vectors)) return STATUS_DEVICE_CONFIGURATION_ERROR;
        NTSTATUS status = WfStartupAssign(interrupt, &p->vectors, &p->msix);
        if (!NT_SUCCESS(status)) return status;
        p->primary = interrupt;
    }
    p->attempted = TRUE;
    WF_ALLOCATOR a = {p, TakePage, ReturnPage, MAXULONG, PAGE_SIZE};
    return WfStartupPrepare(interrupt, &p->board, &a, ViewPage, image, bytes);
}

_IRQL_requires_(PASSIVE_LEVEL)
static NTSTATUS DropDomain(WF_PHYSICAL *p)
{
    // No device access. A failed start can skip the normal stop sequence.
    if (p->remap.consumed && !p->remap.revoked) Revoke(p);
    if (p->retain || p->count || p->remap.mapped || p->remap.dirty || p->unexpectedAddress)
        return STATUS_DEVICE_BUSY;
    NTSTATUS status;
    if (p->attached) {
        status = p->api.V2.DetachDeviceEx(p->token);
        if (!NT_SUCCESS(status)) return status;
        p->attached = FALSE;
    }
    if (p->domain) {
        status = p->api.V2.DeleteDomain(p->domain);
        if (!NT_SUCCESS(status)) return status;
        p->domain = NULL;
    }
    if (p->token) {
        status = p->api.V2.DeleteDevice(p->token);
        if (!NT_SUCCESS(status)) return status;
        p->token = NULL;
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalSleep(WF_PHYSICAL *p)
{
    if (!p || !p->base) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = DropDomain(p);
    if (!NT_SUCCESS(status)) {
        p->retain = TRUE;
        return status;
    }
    WF_SHUTDOWN stop = {p, ShutdownRead, ShutdownWrite, ControlDelay};
    WF_REMAP remap = {p, MapPage, UnmapPage, Flush};
    p->stop = stop;
    p->remap = remap;
    RtlZeroMemory(&p->api, sizeof(p->api));
    p->attempted = FALSE;
    p->primary = NULL;
    WfMxInvalidate(&p->msix, WfMxCold);
    return STATUS_SUCCESS;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalClose(WF_PHYSICAL **owner)
{
    if (!owner || !*owner || !(*owner)->base) return STATUS_INVALID_PARAMETER;
    WF_PHYSICAL *p = *owner;
    NTSTATUS status = DropDomain(p);
    WfMxUnmapWindow(&p->msix);
    MmUnmapIoSpace(p->base, WF_BAR_BYTES);
    p->base = NULL;
    p->removed = NULL;
    p->device = NULL;
    if (!NT_SUCCESS(status)) return status;
    ExFreePoolWithTag(p, WF_PHYS_TAG);
    *owner = NULL;
    return STATUS_SUCCESS;
}
