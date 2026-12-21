// Static component for a future lab function driver. No DriverEntry.
// DeviceAdd supplies immutable kernel-owned firmware for the device lifetime.
// No file path, user pointer, IOCTL, radio interface or automatic restart.
#pragma once
#include "packet-life.h"
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfLifecycleCreate(PWDFDEVICE_INIT *init, const unsigned char *image,
                           size_t bytes, WDFDEVICE *device);

// Driver-internal, synchronous software calls for a referenced device.
// Input and output buffers must be disjoint, CPU-owned, and valid for the
// call. The epoch is scoped to this device lifetime. No live queue access.
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_ID WfLifecycleOpenPackets(WDFDEVICE device, const unsigned char sender[6],
                                    unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan);
_IRQL_requires_(PASSIVE_LEVEL)
int WfLifecycleConfigure(WDFDEVICE device, WF_PACKET_ID epoch, int phyAccepted,
                         const unsigned char *reply, size_t bytes);
// Call periodically from the passive owner. A zero result invalidates the
// caller's session. Use a new open/configure sequence before submitting.
_IRQL_requires_(PASSIVE_LEVEL)
int WfLifecyclePoll(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID nowMs);
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecycleTx(WDFDEVICE device, WF_PACKET_ID epoch,
                            const unsigned char *frame, size_t length, unsigned channel,
                            WF_PACKET_ID *ticket, WF_TX_PLAN *plan);
_IRQL_requires_(PASSIVE_LEVEL)
// Both reply entry points require a complete transport record.
// Preserve generation = issued ticket >> 16 with the submission.
WF_TX_RESULT WfLifecycleComplete(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID generation,
                                 const unsigned char *reply, size_t bytes, WF_PACKET_ID *resolved);
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecyclePostRx(WDFDEVICE device, WF_PACKET_ID epoch,
                                WF_PACKET_ID *ticket, WF_RX_POST *post);
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecycleRx(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID ticket,
                            const unsigned char *cd, size_t cdBytes,
                            const unsigned char *wire, size_t bytes, WF_PACKET *packet);
