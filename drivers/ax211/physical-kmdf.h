// Laboratory library only. No DriverEntry, INF or public IOCTL.
// All calls except loss notification are serialized by the device owner.
#pragma once
typedef struct WF_PHYSICAL WF_PHYSICAL;
struct WF_TRANSPORT;
_IRQL_requires_(PASSIVE_LEVEL)
struct WF_TRANSPORT *WfPhysicalPort(WF_PHYSICAL *p);

// Shared loss latch belongs to the device, outliving any one BAR mapping.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalOpen(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated,
                        volatile LONG *removed, WF_PHYSICAL **out);

// D0 only. Provide the device's own startup interrupt and kernel-owned
// pinned image. Keep this object through WfStartupRelease and disconnect.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalPrepare(WF_PHYSICAL *p, WDFINTERRUPT interrupt,
                           const unsigned char *image, size_t bytes);

// After disconnect only. Sleep keeps the resource mapping for resume.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalSleep(WF_PHYSICAL *p);
// Always unmaps the BAR. Failed teardown retains private DMA ownership.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalClose(WF_PHYSICAL **owner);
