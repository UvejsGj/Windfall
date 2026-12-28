// File-local WDK helpers shared by two separate static libraries.
#pragma once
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
static int ReadControllerSpan(WDFDEVICE device, unsigned char *pci, ULONG span)
{
    BUS_INTERFACE_STANDARD iface = {0};
    NTSTATUS status = WdfFdoQueryForInterface(device, &GUID_BUS_INTERFACE_STANDARD,
        (PINTERFACE)&iface, sizeof(iface), 1, NULL);
    if (!NT_SUCCESS(status)) return 0;
    ULONG bytes = iface.GetBusData(iface.Context, PCI_WHICHSPACE_CONFIG, pci, 0, span);
    iface.InterfaceDereference(iface.Context);
    return span >= WF_PCI_BYTES && bytes == span && WfMatchPci(pci, WF_PCI_BYTES);
}

_IRQL_requires_(PASSIVE_LEVEL)
static int ReadControllerPci(WDFDEVICE device, unsigned char *pci)
{
    return ReadControllerSpan(device, pci, WF_PCI_BYTES);
}

#include "mmio-resource.h"
