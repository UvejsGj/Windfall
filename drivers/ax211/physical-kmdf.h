// Laboratory library only. No DriverEntry, INF or public IOCTL.
// All calls except loss notification are serialized by the device owner.
#pragma once
typedef struct WF_PHYSICAL WF_PHYSICAL;

// Bind assigned resources during PrepareHardware. This does not touch MMIO.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalOpen(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated,
                        WF_PHYSICAL **out);

// D0 only. Provide the device's own startup interrupt and kernel-owned
// pinned image. Keep this object through WfStartupRelease and disconnect.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalPrepare(WF_PHYSICAL *p, WDFINTERRUPT interrupt,
                           const unsigned char *image, size_t bytes);

// Latch missing hardware before any teardown. Stop notifications and drain
// all users before Close. The owner retains a failed or held object.
void WfPhysicalRemoved(WF_PHYSICAL *p);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfPhysicalClose(WF_PHYSICAL **owner);
