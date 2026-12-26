// Separate integration target. Never linked into the probe or RX image.
#include <ntddk.h>
#include <wdf.h>
#include "lifecycle-kmdf.h"

// The source is fixed for this image. No registry, filesystem or user input.
// The link verification image deliberately omits both firmware buffers.
const WF_RADIO_SOURCE *WfRadioSource(void);
DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddRadio;

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    const WF_RADIO_SOURCE *source = WfRadioSource();
    if (!source || !source->image || !source->pnvm || !source->issue ||
        !source->read || !source->channels || !source->attach || !source->detach)
        return STATUS_NOT_SUPPORTED;
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AddRadio);
    return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}

_Use_decl_annotations_
static NTSTATUS AddRadio(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDFDEVICE device;
    return WfLifecycleCreate(&init, WfRadioSource(), &device);
}
