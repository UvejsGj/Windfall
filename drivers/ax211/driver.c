#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h>
#include "session.h"

static const GUID WfInterface = WF_INTERFACE_GUID;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WF_SESSION, WfContext)

static PUCHAR MapWindow(ULONGLONG start)
{
    PHYSICAL_ADDRESS address;
    address.QuadPart = (LONGLONG)start;
    return MmMapIoSpaceEx(address, WF_WINDOW, PAGE_READONLY | PAGE_NOCACHE);
}

static unsigned int ReadIdentity(PUCHAR base, unsigned int offset)
{
    if (offset != WF_HW_REV && offset != WF_HW_RF_ID) return 0;
    return READ_REGISTER_ULONG((PULONG)(base + offset));
}

static void UnmapWindow(PUCHAR base)
{
    MmUnmapIoSpace(base, WF_WINDOW);
}

static const WF_BUS Operations = {MapWindow, ReadIdentity, UnmapWindow};

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD WfAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE WfPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE WfRelease;
EVT_WDF_DEVICE_D0_ENTRY WfEnter;
EVT_WDF_DEVICE_D0_EXIT WfLeave;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL WfQuery;

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, WfAdd);
    return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS WfAdd(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_IO_QUEUE_CONFIG queue;
    WDFDEVICE device;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDevicePrepareHardware = WfPrepare;
    power.EvtDeviceReleaseHardware = WfRelease;
    power.EvtDeviceD0Entry = WfEnter;
    power.EvtDeviceD0Exit = WfLeave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);
    WdfDeviceInitSetDeviceType(init, WF_DEVICE_TYPE);
    WdfDeviceInitSetCharacteristics(init, FILE_DEVICE_SECURE_OPEN, TRUE);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WF_SESSION);
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.PowerManaged = WdfTrue;
    queue.EvtIoDeviceControl = WfQuery;
    status = WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;
    return WdfDeviceCreateDeviceInterface(device, &WfInterface, NULL);
}

_Use_decl_annotations_
NTSTATUS WfPrepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    WF_SESSION *ctx = WfContext(device);
    UCHAR config[WF_PCI_BYTES] = {0};
    BUS_INTERFACE_STANDARD bus = {0};
    ULONG bytes, count = 0, length = 0;
    PHYSICAL_ADDRESS start = {0};
    NTSTATUS status;
    UNREFERENCED_PARAMETER(raw);
    if (ctx->registers) return STATUS_INVALID_DEVICE_STATE;
    status = WdfFdoQueryForInterface(device, &GUID_BUS_INTERFACE_STANDARD,
        (PINTERFACE)&bus, sizeof(bus), 1, NULL);
    if (!NT_SUCCESS(status)) return status;
    bytes = bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, config, 0, sizeof(config));
    bus.InterfaceDereference(bus.Context);
    if (!WfMatchPci(config, bytes)) return STATUS_DEVICE_CONFIGURATION_ERROR;

    for (ULONG i = 0; i < WdfCmResourceListGetCount(translated); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR resource = WdfCmResourceListGetDescriptor(translated, i);
        if (!resource || resource->Type == CmResourceTypeMemoryLarge)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (resource->Type != CmResourceTypeMemory) continue;
        ++count;
        start = resource->u.Memory.Start;
        length = resource->u.Memory.Length;
    }
    switch (WfPrepareSession(ctx, &Operations, config, bytes, count, (ULONGLONG)start.QuadPart, length)) {
    case WfOk: return STATUS_SUCCESS;
    case WfNoMapping: return STATUS_INSUFFICIENT_RESOURCES;
    default: return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
}

_Use_decl_annotations_
NTSTATUS WfEnter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    switch (WfStartSession(WfContext(device), &Operations)) {
    case WfOk: return STATUS_SUCCESS;
    case WfBadState: return STATUS_INVALID_DEVICE_STATE;
    default: return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

_Use_decl_annotations_
NTSTATUS WfLeave(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    WfSleepSession(WfContext(device));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS WfRelease(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    WfReleaseSession(WfContext(device), &Operations);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID WfQuery(WDFQUEUE queue, WDFREQUEST request, size_t output, size_t input, ULONG code)
{
    WF_SESSION *ctx = WfContext(WdfIoQueueGetDevice(queue));
    WF_REPORT *reply;
    NTSTATUS status;
    if (!WfQueryAllowed(code, input, output)) {
        WdfRequestComplete(request, code != WF_QUERY ? STATUS_INVALID_DEVICE_REQUEST :
            input ? STATUS_INVALID_PARAMETER : STATUS_BUFFER_TOO_SMALL);
        return;
    }
    if (!WfValidReply(&ctx->snapshot, sizeof(ctx->snapshot))) {
        WdfRequestComplete(request, STATUS_DEVICE_NOT_READY);
        return;
    }
    status = WdfRequestRetrieveOutputBuffer(request, sizeof(*reply), (PVOID *)&reply, NULL);
    if (!NT_SUCCESS(status)) {
        WdfRequestComplete(request, status);
        return;
    }
    *reply = ctx->snapshot;
    WdfRequestCompleteWithInformation(request, STATUS_SUCCESS, sizeof(*reply));
}
