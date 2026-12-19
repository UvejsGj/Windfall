// Controller-only function device for an isolated test target. No entry
// point, user-facing interface, file access, enabler or DMA queues.
#pragma once
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfCreateControllerDevice(PWDFDEVICE_INIT *init, WDFDEVICE *device);
