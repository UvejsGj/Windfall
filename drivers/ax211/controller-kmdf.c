// Compiled only into the controller library. Never linked into either SYS.
#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h>
#include "controller.h"
#include "controller-kmdf.h"

typedef struct {
    KSPIN_LOCK lock;
    PUCHAR base;
    BOOLEAN removed;
    WF_U64 raw, translated;
    unsigned length;
    WF_POWER power;
} WF_KM_CONTROLLER;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WF_KM_CONTROLLER, WfDeviceControl)

static EVT_WDF_DEVICE_PREPARE_HARDWARE ControllerPrepare;
static EVT_WDF_DEVICE_D0_ENTRY ControllerEnter;
static EVT_WDF_DEVICE_D0_EXIT ControllerExit;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL ControllerRemoved;
static EVT_WDF_DEVICE_RELEASE_HARDWARE ControllerRelease;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfCreateControllerDevice(PWDFDEVICE_INIT *init, WDFDEVICE *device)
{
    WDF_PNPPOWER_EVENT_CALLBACKS callbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&callbacks);
    callbacks.EvtDevicePrepareHardware = ControllerPrepare;
    callbacks.EvtDeviceD0Entry = ControllerEnter;
    callbacks.EvtDeviceD0Exit = ControllerExit;
    callbacks.EvtDeviceSurpriseRemoval = ControllerRemoved;
    callbacks.EvtDeviceReleaseHardware = ControllerRelease;
    WdfDeviceInitSetPnpPowerEventCallbacks(*init, &callbacks);
    WdfDeviceInitSetExclusive(*init, TRUE);
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, WF_KM_CONTROLLER);
    NTSTATUS status = WdfDeviceCreate(init, &attrs, device);
    if (NT_SUCCESS(status)) KeInitializeSpinLock(&WfDeviceControl(*device)->lock);
    return status;
}

// Each register operation shares a lock with removal and unmapping. Never
// hold this lock over a delay, a PCI query, or a WDF power transition.
static int ControlRead(void *context, unsigned offset, unsigned *value)
{
    WF_KM_CONTROLLER *c = context;
    if (!WfControlReadable(offset) || offset > WfControlSpan - sizeof(ULONG)) return 0;
    KIRQL old;
    KeAcquireSpinLock(&c->lock, &old);
    int ok = c->base && !c->removed;
    if (ok) *value = READ_REGISTER_ULONG((PULONG)(c->base + offset));
    KeReleaseSpinLock(&c->lock, old);
    return ok;
}

static int ControlWrite(void *context, unsigned offset, unsigned before, unsigned value)
{
    WF_KM_CONTROLLER *c = context;
    if (!WfControlChange(offset, before, value) || offset > WfControlSpan - sizeof(ULONG)) return 0;
    KIRQL old;
    KeAcquireSpinLock(&c->lock, &old);
    int ok = c->base && !c->removed;
    if (ok) WRITE_REGISTER_ULONG((PULONG)(c->base + offset), value);
    KeReleaseSpinLock(&c->lock, old);
    return ok;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void ControlDelay(unsigned us)
{
    if (us <= 10) {
        KeStallExecutionProcessor(us);
        return;
    }
    LARGE_INTEGER delay;
    delay.QuadPart = -(LONGLONG)us * 10;
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

_IRQL_requires_(PASSIVE_LEVEL)
static int ReadControllerPci(WDFDEVICE device, unsigned char *pci)
{
    BUS_INTERFACE_STANDARD iface = {0};
    NTSTATUS status = WdfFdoQueryForInterface(device, &GUID_BUS_INTERFACE_STANDARD,
        (PINTERFACE)&iface, sizeof(iface), 1, NULL);
    if (!NT_SUCCESS(status)) return 0;
    ULONG bytes = iface.GetBusData(iface.Context, PCI_WHICHSPACE_CONFIG, pci, 0, WF_PCI_BYTES);
    iface.InterfaceDereference(iface.Context);
    return WfMatchPci(pci, bytes);
}

static int ExclusiveMmio(PCM_PARTIAL_RESOURCE_DESCRIPTOR d)
{
    return d->Type == CmResourceTypeMemory &&
        (d->ShareDisposition == CmResourceShareDeviceExclusive ||
         d->ShareDisposition == CmResourceShareDriverExclusive) &&
        !(d->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY |
                     CM_RESOURCE_MEMORY_PREFETCHABLE | CM_RESOURCE_MEMORY_COMBINEDWRITE |
                     CM_RESOURCE_MEMORY_CACHEABLE));
}

_Use_decl_annotations_
static NTSTATUS ControllerPrepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    WF_KM_CONTROLLER *c = WfDeviceControl(device);
    unsigned char pci[WF_PCI_BYTES];
    ULONG count = 0, length = 0;
    PHYSICAL_ADDRESS address = {0};
    WF_U64 bar = 0;
    if (c->base || c->power.phase != WfPowerOff || !raw || !translated ||
        WdfCmResourceListGetCount(raw) != WdfCmResourceListGetCount(translated) ||
        !ReadControllerPci(device, pci)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (ULONG i = 0; i < WdfCmResourceListGetCount(translated); ++i) {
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
    if (!WfControlResource(pci, sizeof(pci), count, bar, (WF_U64)address.QuadPart, length))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PUCHAR base = MmMapIoSpaceEx(address, WfControlSpan, PAGE_READWRITE | PAGE_NOCACHE);
    if (!base) return STATUS_INSUFFICIENT_RESOURCES;
    KIRQL old;
    KeAcquireSpinLock(&c->lock, &old);
    BOOLEAN removed = c->removed;
    if (!removed) {
        c->raw = bar;
        c->translated = (WF_U64)address.QuadPart;
        c->length = length;
        c->base = base;
    }
    KeReleaseSpinLock(&c->lock, old);
    if (!removed) return STATUS_SUCCESS;
    MmUnmapIoSpace(base, WfControlSpan);
    return STATUS_DEVICE_REMOVED;
}

_IRQL_requires_(PASSIVE_LEVEL)
static int VerifyAssignment(WDFDEVICE device, WF_KM_CONTROLLER *c, unsigned char *pci)
{
    KIRQL old;
    KeAcquireSpinLock(&c->lock, &old);
    int available = c->base && !c->removed;
    KeReleaseSpinLock(&c->lock, old);
    return available && ReadControllerPci(device, pci) && WfControlPciReady(pci, WF_PCI_BYTES) &&
        WfControlResource(pci, WF_PCI_BYTES, 1, c->raw, c->translated, c->length);
}

_Use_decl_annotations_
static NTSTATUS ControllerEnter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    WF_KM_CONTROLLER *c = WfDeviceControl(device);
    unsigned char pci[WF_PCI_BYTES];
    if (!VerifyAssignment(device, c, pci)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    const WF_POWER_BUS bus = {c, ControlRead, ControlWrite, ControlDelay};
    return WfPowerEnter(&c->power, &bus, pci, sizeof(pci)) ?
        STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

_Use_decl_annotations_
static NTSTATUS ControllerExit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    WF_KM_CONTROLLER *c = WfDeviceControl(device);
    unsigned char pci[WF_PCI_BYTES];
    if (!VerifyAssignment(device, c, pci)) {
        WfPowerFail(&c->power, WfPowerLost);
        return STATUS_DEVICE_NOT_CONNECTED;
    }
    const WF_POWER_BUS bus = {c, ControlRead, ControlWrite, ControlDelay};
    return WfPowerExit(&c->power, &bus) ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
}

_Use_decl_annotations_
static VOID ControllerRemoved(WDFDEVICE device)
{
    WF_KM_CONTROLLER *c = WfDeviceControl(device);
    KIRQL old;
    KeAcquireSpinLock(&c->lock, &old);
    c->removed = TRUE;
    KeReleaseSpinLock(&c->lock, old);
}

_Use_decl_annotations_
static NTSTATUS ControllerRelease(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    WF_KM_CONTROLLER *c = WfDeviceControl(device);
    KIRQL old;
    KeAcquireSpinLock(&c->lock, &old);
    PUCHAR base = c->base;
    c->base = NULL;
    KeReleaseSpinLock(&c->lock, old);
    if (base) MmUnmapIoSpace(base, WfControlSpan);
    // ReleaseHardware can run without D0. Never access registers here.
    if (c->power.phase != WfPowerOff) WfPowerFail(&c->power, WfPowerBlocked);
    return STATUS_SUCCESS;
}
