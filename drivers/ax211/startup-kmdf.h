// Internal KMDF component. No DriverEntry, hardware mapping or IOCTL.
#pragma once
#include "cycle.h"

// One interrupt per device, created in DeviceAdd. The owner validates
// the assigned vector at PrepareHardware and on every D0 entry.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WDFINTERRUPT *interrupt);

// D0Entry, before interrupts are enabled. All arguments are kernel-owned.
// Keep the allocator and nonpaged board backend alive until safe release.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupPrepare(WDFINTERRUPT interrupt, const WF_BOARD *board,
                          const WF_ALLOCATOR *allocator, WF_CPU_VIEW view,
                          const unsigned char *image, size_t bytes);

// D0EntryPostInterruptsEnabled. Success identifies the SKU only.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupWait(WDFINTERRUPT interrupt, WF_ALIVE *identity, WF_REPORT *chip,
                        volatile LONG *lost);

// Serialized D0ExitPreInterruptsDisabled. Failure retains the memory and
// requires external containment. Do not destroy the pool on this path.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupRelease(WDFINTERRUPT interrupt);

// D0 exit after disconnect, failed entry or resource release.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupOffline(WDFINTERRUPT interrupt, int powered);
