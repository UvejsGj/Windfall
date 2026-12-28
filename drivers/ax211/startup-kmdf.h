// Internal KMDF component. No DriverEntry, hardware mapping or IOCTL.
#pragma once
#include "cycle.h"
#include "receive-irq.h"

typedef void (*WF_RX_WAKE)(WDFDEVICE);

#include "msix-csr.h"
struct WF_VECTOR_SET;
// Three device-owned objects. Windows leaves surplus objects disconnected.
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WDFINTERRUPT *interrupt, WF_RX_WAKE wake);

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupAssign(WDFINTERRUPT primary, const struct WF_VECTOR_SET *vectors, WF_MSIX_CSR *csr);

_IRQL_requires_(PASSIVE_LEVEL)
int WfStartupBinding(WDFINTERRUPT primary, const struct WF_VECTOR_SET *vectors, WF_MSIX_CSR *csr);

// Caller serializes against D0 exit. Pass a stack snapshot, never a
// pointer to paged packet state. No polling under the interrupt lock.
_IRQL_requires_(PASSIVE_LEVEL)
WF_RX_EVENT WfStartupReceive(WDFINTERRUPT interrupt, const WF_RX_STEP *step);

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
