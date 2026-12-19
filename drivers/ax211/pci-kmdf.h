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
