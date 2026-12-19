// Static component for a future lab function driver. No DriverEntry.
// DeviceAdd supplies immutable kernel-owned firmware for the device lifetime.
// No file path, user pointer, IOCTL, radio interface or automatic restart.
#pragma once
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfLifecycleCreate(PWDFDEVICE_INIT *init, const unsigned char *image,
                           size_t bytes, WDFDEVICE *device);
