// Internal KMDF component. No DriverEntry, hardware mapping or IOCTL.
#pragma once
#include "startup-irq.h"
#include "common-buffer.h"

// One-shot object for one INTx or single MSI pair in PrepareHardware.
// The future owner must first verify exclusive ownership of the controller,
// vector configuration, reset, power, coherency and DMA containment.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WF_VECTOR_MODE mode, PCM_PARTIAL_RESOURCE_DESCRIPTOR raw,
                         PCM_PARTIAL_RESOURCE_DESCRIPTOR translated, WDFINTERRUPT *interrupt);

// D0Entry, before interrupts are enabled. All arguments are kernel-owned.
// Keep the pool and nonpaged I/O backend alive until safe release.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupPrepare(WDFINTERRUPT interrupt, const WF_REPORT *report,
                          WF_KM_POOL *pool, const WF_START_IO *io,
                          const unsigned char *image, size_t bytes);

// D0EntryPostInterruptsEnabled. Success identifies the SKU only.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupWait(WDFINTERRUPT interrupt, WF_ALIVE *identity);

// After disconnect, quiescence and draining all callbacks, including the
// waiter. Never recycle a published queue based on timeout or removal.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupRelease(WDFINTERRUPT interrupt, BOOLEAN dmaStopped, BOOLEAN callbacksDrained);
