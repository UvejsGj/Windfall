// Source-level test of the identity probe's actual callbacks. Compile only
// into a console EXE with the Windows user-mode libraries. No KMDF runtime.
// WDK declarations, structures and initializers are real. The calls below
// are redirected in this translation unit only, never in the SYS build.
#if defined(_KERNEL_MODE) || defined(WF_AX211_RX) || !defined(WF_PROBE_HOST_TEST)
#error This file is for the user-mode identity probe test only.
#endif
#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h>
#include <stdio.h>
#include <stdlib.h>
#include "session.h"

static void Check(int pass, int line, const char *test)
{
    if (!pass) {
        fprintf(stderr, "Probe callback test failed at line %d: %s\n", line, test);
        exit(1);
    }
}
#define CHECK(test) Check(!!(test), __LINE__, #test)

enum { NoFault, DriverFault, DeviceFault, QueueFault, InterfaceFault,
       BusFault, ShortConfig, BadPci, NoRange, TwoRanges, LargeRange,
       ShortRange, MissingDescriptor, MapFault, BufferFault };

static struct {
    int fault, stage;
    PFN_WDF_DRIVER_DEVICE_ADD add;
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    PFN_WDF_IO_QUEUE_IO_DEVICE_CONTROL query;
    WF_SESSION session;
    CM_PARTIAL_RESOURCE_DESCRIPTOR resources[2];
    ULONG window[WF_WINDOW / sizeof(ULONG)];
    unsigned refs, maps, reads, unmaps;
    struct {
        NTSTATUS status;
        ULONG_PTR bytes;
        unsigned retrieved, completed;
        ULONG guard1;
        WF_REPORT data;
        ULONG guard2;
    } io;
} lab;

#define DEVICE ((WDFDEVICE)&lab.session)
#define REQUEST ((WDFREQUEST)&lab.io)
#define QUEUE ((WDFQUEUE)&lab.query)
#define LIST ((WDFCMRESLIST)&lab.resources)

static NTSTATUS RegisterDriver(PWDF_DRIVER_CONFIG config)
{
    CHECK(config->EvtDriverDeviceAdd && !lab.stage);
    if (lab.fault == DriverFault) return STATUS_UNSUCCESSFUL;
    lab.add = config->EvtDriverDeviceAdd;
    lab.stage = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS CreateDevice(PWDFDEVICE_INIT *init, PWDF_OBJECT_ATTRIBUTES attrs, WDFDEVICE *device)
{
    CHECK(lab.stage == 1 && *init && attrs->ContextTypeInfo->ContextSize == sizeof(WF_SESSION));
    CHECK(lab.power.EvtDevicePrepareHardware && lab.power.EvtDeviceReleaseHardware &&
          lab.power.EvtDeviceD0Entry && lab.power.EvtDeviceD0Exit);
    if (lab.fault == DeviceFault) return STATUS_UNSUCCESSFUL;
    *device = DEVICE;
    *init = NULL;
    lab.stage = 2;
    return STATUS_SUCCESS;
}

static NTSTATUS CreateQueue(WDFDEVICE device, PWDF_IO_QUEUE_CONFIG config)
{
    CHECK(device == DEVICE && lab.stage == 2 && config->DefaultQueue);
    CHECK(config->PowerManaged == WdfTrue && config->DispatchType == WdfIoQueueDispatchSequential);
    CHECK(config->EvtIoDeviceControl != NULL);
    if (lab.fault == QueueFault) return STATUS_UNSUCCESSFUL;
    lab.query = config->EvtIoDeviceControl;
    lab.stage = 3;
    return STATUS_SUCCESS;
}

static NTSTATUS Publish(WDFDEVICE device, const GUID *id)
{
    const GUID expected = WF_INTERFACE_GUID;
    CHECK(device == DEVICE && lab.stage == 3 && !memcmp(id, &expected, sizeof(expected)));
    if (lab.fault == InterfaceFault) return STATUS_UNSUCCESSFUL;
    lab.stage = 4;
    return STATUS_SUCCESS;
}

static ULONG ReadConfig(PVOID context, ULONG space, PVOID out, ULONG offset, ULONG length)
{
    UCHAR pci[WF_PCI_BYTES] = {0x86,0x80,0x70,0x7a,0,0,0,0,0x11,0,0x80,2};
    CHECK(context == &lab && lab.refs == 1 && space == PCI_WHICHSPACE_CONFIG);
    CHECK(!offset && length == sizeof(pci));
    pci[44] = 0x86;
    pci[45] = 0x80;
    pci[46] = 0x94;
    if (lab.fault == BadPci) pci[8] = 0x12;
    if (lab.fault == ShortConfig) --length;
    memcpy(out, pci, length);
    return length;
}

static void DropBus(PVOID context)
{
    CHECK(context == &lab && lab.refs == 1);
    --lab.refs;
}

static NTSTATUS QueryBus(WDFDEVICE device, const GUID *id, PINTERFACE out, USHORT bytes, USHORT version)
{
    PBUS_INTERFACE_STANDARD bus = (PBUS_INTERFACE_STANDARD)out;
    CHECK(device == DEVICE && lab.stage == 4 && !lab.refs);
    CHECK(id == &GUID_BUS_INTERFACE_STANDARD && bytes == sizeof(*bus) && version == 1);
    if (lab.fault == BusFault) return STATUS_NOT_SUPPORTED;
    ++lab.refs;
    bus->Context = &lab;
    bus->GetBusData = ReadConfig;
    bus->InterfaceDereference = DropBus;
    return STATUS_SUCCESS;
}

static PCM_PARTIAL_RESOURCE_DESCRIPTOR Descriptor(WDFCMRESLIST list, ULONG index)
{
    CHECK(list == LIST && index < 2 && !lab.refs);
    if (lab.fault == MissingDescriptor) return NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR r = &lab.resources[index];
    r->Type = CmResourceTypeMemory;
    if (!index && lab.fault != TwoRanges) r->Type = CmResourceTypeInterrupt;
    if (index && lab.fault == NoRange) r->Type = CmResourceTypePort;
    if (index && lab.fault == LargeRange) r->Type = CmResourceTypeMemoryLarge;
    r->u.Memory.Start.QuadPart = 0x2000;
    r->u.Memory.Length = lab.fault == ShortRange ? WF_WINDOW - 1 : WF_WINDOW;
    return r;
}

static PUCHAR MapBytes(PHYSICAL_ADDRESS start, SIZE_T bytes, ULONG protection)
{
    CHECK(!lab.refs && lab.maps == lab.unmaps && start.QuadPart == 0x2000);
    CHECK(bytes == sizeof(lab.window) && protection == (PAGE_READONLY | PAGE_NOCACHE));
    if (lab.fault == MapFault) return NULL;
    ++lab.maps;
    return (PUCHAR)lab.window;
}

static ULONG ReadWord(PULONG word)
{
    CHECK(lab.maps == lab.unmaps + 1);
    CHECK(word == lab.window + WF_HW_REV / 4 || word == lab.window + WF_HW_RF_ID / 4);
    ++lab.reads;
    return *word;
}

static void UnmapBytes(PUCHAR base, SIZE_T bytes)
{
    CHECK(base == (PUCHAR)lab.window && bytes == sizeof(lab.window));
    CHECK(lab.maps == lab.unmaps + 1);
    ++lab.unmaps;
}

static NTSTATUS GetBuffer(WDFREQUEST request, size_t bytes, PVOID *out)
{
    CHECK(request == REQUEST && !lab.io.retrieved && !lab.io.completed && bytes == sizeof(WF_REPORT));
    ++lab.io.retrieved;
    if (lab.fault == BufferFault) return STATUS_INSUFFICIENT_RESOURCES;
    *out = &lab.io.data;
    return STATUS_SUCCESS;
}

static void Complete(WDFREQUEST request, NTSTATUS status, ULONG_PTR bytes)
{
    CHECK(request == REQUEST && !lab.io.completed);
    ++lab.io.completed;
    lab.io.status = status;
    lab.io.bytes = bytes;
}

#undef READ_REGISTER_ULONG
#define READ_REGISTER_ULONG(p) ReadWord(p)
#define MmMapIoSpaceEx MapBytes
#define MmUnmapIoSpace UnmapBytes
#define WdfDriverCreate(d,p,a,c,h) ((void)(d), (void)(p), RegisterDriver(c))
#define WdfDeviceInitSetPnpPowerEventCallbacks(i,p) (lab.power = *(p))
#define WdfDeviceInitSetDeviceType(i,t) CHECK((t) == WF_DEVICE_TYPE)
#define WdfDeviceInitSetCharacteristics(i,c,b) CHECK((c) == FILE_DEVICE_SECURE_OPEN && (b))
#define WdfDeviceCreate CreateDevice
#define WdfIoQueueCreate(d,c,a,h) CreateQueue(d,c)
#define WdfDeviceCreateDeviceInterface(d,id,r) Publish(d,id)
#define WdfFdoQueryForInterface(d,id,b,s,v,x) QueryBus(d,id,b,s,v)
#define WdfCmResourceListGetCount(list) 2u
#define WdfCmResourceListGetDescriptor Descriptor
#define WdfObjectGetTypedContextWorker(h,t) ((PVOID)(h))
#define WdfIoQueueGetDevice(q) ((q) == QUEUE ? DEVICE : NULL)
#define WdfRequestRetrieveOutputBuffer(r,s,b,l) GetBuffer(r,s,b)
#define WdfRequestComplete(r,s) Complete(r,s,0)
#define WdfRequestCompleteWithInformation Complete
#include <initguid.h>
#include "driver.c"

static NTSTATUS Start(int fault)
{
    DRIVER_OBJECT driver = {0};
    UNICODE_STRING path = {0};
    CHECK(lab.refs == 0 && lab.maps == lab.unmaps);
    memset(&lab, 0, sizeof(lab));
    lab.fault = fault;
    lab.window[WF_HW_REV/4] = WF_MAC_TYPE << 4;
    lab.window[WF_HW_RF_ID/4] = WF_RF_TYPE << 12;
    NTSTATUS status = DriverEntry(&driver, &path);
    if (!NT_SUCCESS(status)) return status;
    return lab.add((WDFDRIVER)&lab.add, (PWDFDEVICE_INIT)&lab.power);
}

static void Query(ULONG code, size_t input, size_t output, NTSTATUS expected)
{
    unsigned reads = lab.reads;
    WF_REPORT empty = {0};
    memset(&lab.io, 0, sizeof(lab.io));
    lab.io.guard1 = lab.io.guard2 = 0x1a2b3c4d;
    lab.query(QUEUE, REQUEST, output, input, code);
    CHECK(lab.io.completed == 1 && lab.io.status == expected && lab.reads == reads);
    CHECK(lab.io.guard1 == 0x1a2b3c4d && lab.io.guard2 == 0x1a2b3c4d);
    if (expected == STATUS_SUCCESS) {
        CHECK(lab.io.retrieved == 1 && WfValidReply(&lab.io.data, lab.io.bytes));
        CHECK(lab.io.data.hardwareRevision == lab.window[WF_HW_REV/4]);
        CHECK(lab.io.data.rfId == lab.window[WF_HW_RF_ID/4] && !lab.io.data.radioReady);
    } else {
        CHECK(lab.io.retrieved == (unsigned)(lab.fault == BufferFault));
        CHECK(!lab.io.bytes && !memcmp(&lab.io.data, &empty, sizeof(empty)));
    }
}

static void Release(void)
{
    CHECK(lab.power.EvtDeviceReleaseHardware(DEVICE, LIST) == STATUS_SUCCESS);
    CHECK(!lab.refs && lab.maps == lab.unmaps && !lab.session.registers);
    Query(WF_QUERY, 0, sizeof(WF_REPORT), STATUS_DEVICE_NOT_READY);
}

int main(void)
{
    for (int fault = DriverFault; fault <= InterfaceFault; ++fault) {
        CHECK(Start(fault) == STATUS_UNSUCCESSFUL && lab.stage == fault - 1);
        CHECK(!lab.maps && !lab.reads);
    }
    for (int fault = BusFault; fault <= MapFault; ++fault) {
        CHECK(Start(fault) == STATUS_SUCCESS);
        NTSTATUS expected = fault == BusFault ? STATUS_NOT_SUPPORTED :
            fault == MapFault ? STATUS_INSUFFICIENT_RESOURCES : STATUS_DEVICE_CONFIGURATION_ERROR;
        CHECK(lab.power.EvtDevicePrepareHardware(DEVICE, NULL, LIST) == expected);
        CHECK(!lab.refs && !lab.maps && !lab.reads);
        Release();
    }
    for (int bad = 0; bad < 4; ++bad) {
        CHECK(Start(NoFault) == STATUS_SUCCESS);
        CHECK(lab.power.EvtDevicePrepareHardware(DEVICE, NULL, LIST) == STATUS_SUCCESS);
        lab.window[(bad < 2 ? WF_HW_REV : WF_HW_RF_ID)/4] = bad % 2 ? ~0u : 0u;
        CHECK(lab.power.EvtDeviceD0Entry(DEVICE, WdfPowerDeviceD3) == STATUS_DEVICE_HARDWARE_ERROR);
        CHECK(lab.reads == (bad < 2 ? 1u : 2u));
        Release();
    }

    CHECK(Start(NoFault) == STATUS_SUCCESS);
    CHECK(lab.power.EvtDeviceD0Entry(DEVICE, WdfPowerDeviceD3) == STATUS_INVALID_DEVICE_STATE);
    CHECK(lab.power.EvtDevicePrepareHardware(DEVICE, NULL, LIST) == STATUS_SUCCESS);
    CHECK(lab.power.EvtDevicePrepareHardware(DEVICE, NULL, LIST) == STATUS_INVALID_DEVICE_STATE);
    for (unsigned cycle = 0; cycle < 64; ++cycle) {
        Query(WF_QUERY, 0, sizeof(WF_REPORT), STATUS_DEVICE_NOT_READY);
        lab.window[WF_HW_RF_ID/4] = (WF_RF_TYPE << 12) | cycle;
        CHECK(lab.power.EvtDeviceD0Entry(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
        Query(WF_QUERY, 0, sizeof(WF_REPORT), STATUS_SUCCESS);
        Query(WF_QUERY, 0, 128, STATUS_SUCCESS);
        Query(WF_RX_QUERY, 0, 128, STATUS_INVALID_DEVICE_REQUEST);
        Query(WF_QUERY, 1, 128, STATUS_INVALID_PARAMETER);
        Query(WF_QUERY, 0, sizeof(WF_REPORT)-1, STATUS_BUFFER_TOO_SMALL);
        lab.fault = BufferFault;
        Query(WF_QUERY, 0, sizeof(WF_REPORT), STATUS_INSUFFICIENT_RESOURCES);
        lab.fault = NoFault;
        CHECK(lab.power.EvtDeviceD0Exit(DEVICE, WdfPowerDeviceD3) == STATUS_SUCCESS);
    }
    CHECK(lab.maps == 1 && lab.reads == 128);
    Release();
    Release();
    CHECK(lab.unmaps == 1);
    puts("PASS: identity probe callbacks, 64 power cycles, 128 simulated reads. No driver loaded.");
    return 0;
}
