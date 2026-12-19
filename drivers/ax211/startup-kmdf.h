// Internal KMDF component. No DriverEntry, hardware mapping or IOCTL.
#pragma once
#include "cycle.h"

// One-shot object for one INTx or single MSI pair in PrepareHardware.
// The future owner must first verify exclusive ownership of the controller,
// vector configuration, reset, power, coherency and DMA containment.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WF_VECTOR_MODE mode, PCM_PARTIAL_RESOURCE_DESCRIPTOR raw,
                         PCM_PARTIAL_RESOURCE_DESCRIPTOR translated, WDFINTERRUPT *interrupt);

// D0Entry, before interrupts are enabled. All arguments are kernel-owned.
// Keep the allocator and nonpaged board backend alive until safe release.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupPrepare(WDFINTERRUPT interrupt, const WF_BOARD *board,
                          const WF_ALLOCATOR *allocator, WF_CPU_VIEW view,
                          const unsigned char *image, size_t bytes);

// D0EntryPostInterruptsEnabled. Success identifies the SKU only.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupWait(WDFINTERRUPT interrupt, WF_ALIVE *identity);

// Serialized D0ExitPreInterruptsDisabled. Failure retains the memory and
// requires external containment. Do not destroy the pool on this path.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupRelease(WDFINTERRUPT interrupt);
