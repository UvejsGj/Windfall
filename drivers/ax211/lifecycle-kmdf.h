// Static component for a future lab function driver. No DriverEntry.
// DeviceAdd supplies immutable kernel-owned firmware for the device lifetime.
// No file path, user pointer, IOCTL, radio interface or automatic restart.
#pragma once
#include "capture.h"
#include "radio-boot.h"
// Inert template with no firmware and no data-plane attachment.
const WF_RADIO_SOURCE *WfLifecycleControl(void);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfLifecycleCreate(PWDFDEVICE_INIT *init, const WF_RADIO_SOURCE *source, WDFDEVICE *device);

// Driver-internal, synchronous software calls for a referenced device.
// Input and output buffers must be disjoint, CPU-owned, and valid for the
// call. The epoch is scoped to this device lifetime. No live queue access.
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_ID WfLifecycleOpenPackets(WDFDEVICE device, const unsigned char sender[6],
                                    const unsigned char peer[6],
                                    unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan);
// Opt in to a passive one-shot watchdog, including quiet intervals.
// In this mode Poll, HandoffAt and ServiceAt use the owner's sample
// under the packet lock and ignore the caller's timestamp.
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_ID WfLifecycleOpenWatched(WDFDEVICE device, const unsigned char sender[6],
                                    const unsigned char peer[6],
                                    unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan);
_IRQL_requires_(PASSIVE_LEVEL)
int WfLifecycleReplyExpired(WDFDEVICE device, WF_PACKET_ID epoch);
_IRQL_requires_(PASSIVE_LEVEL)
int WfLifecycleBindStation(WDFDEVICE device, WF_PACKET_ID epoch, const unsigned char *body,
                           size_t bytes, const WF_QUEUE_PLAN *plan);
_IRQL_requires_(PASSIVE_LEVEL)
WF_STREAM_RESULT WfLifecycleEnqueue(WDFDEVICE device, const WF_STREAM_CONTEXT *origin,
                                    const unsigned char *wire, size_t bytes);
// Frozen software inputs only. None of these functions are ISR callbacks.
_IRQL_requires_(PASSIVE_LEVEL)
int WfLifecycleRevokeChannel(WDFDEVICE device, WF_PACKET_ID epoch);
_IRQL_requires_(PASSIVE_LEVEL)
WF_STREAM_RESULT WfLifecycleCapture(WDFDEVICE device, const WF_CAPTURE_OWNER *owner,
                                    const WF_STREAM_CONTEXT *origins, unsigned records,
                                    const unsigned char *wire, size_t bytes);
_IRQL_requires_(PASSIVE_LEVEL)
// The library schedules its own passive worker. The caller may query
// readiness or try Next after signalling, without scheduling a worker.
WF_CAPTURE_NOTICE WfLifecycleSignal(WDFDEVICE device, WF_CAPTURE_HEAD head, int fatal);
_IRQL_requires_(PASSIVE_LEVEL)
WF_SERVICE_RESULT WfLifecycleWake(WDFDEVICE device, WF_PACKET_ID epoch, WF_STREAM_WAKE *wake);
_IRQL_requires_(PASSIVE_LEVEL)
WF_STREAM_RESULT WfLifecycleSubmitPage(WDFDEVICE device, const WF_STREAM_CONTEXT *origins,
                                       unsigned records, const unsigned char *wire, size_t bytes,
                                       WF_STREAM_WAKE *wake);
_IRQL_requires_(PASSIVE_LEVEL)
WF_SERVICE_RESULT WfLifecycleService(WDFDEVICE device, WF_STREAM_WAKE wake, WF_DELIVERY *out,
                                     unsigned budget, unsigned *written, WF_STREAM_WAKE *next);
// For deferred delivery, supply the current monotonic poll clock, not the
// timestamp of the original notification. Keep polling during quiet periods.
_IRQL_requires_(PASSIVE_LEVEL)
WF_SERVICE_RESULT WfLifecycleServiceAt(WDFDEVICE device, WF_STREAM_WAKE wake, WF_PACKET_ID nowMs,
                                       WF_DELIVERY *out, unsigned budget, unsigned *written,
                                       WF_STREAM_WAKE *next);
_IRQL_requires_(PASSIVE_LEVEL)
WF_STREAM_RESULT WfLifecycleNext(WDFDEVICE device, WF_PACKET_ID epoch,
                                 WF_PACKET_ID *resolved, WF_PACKET *packet);
// Call periodically from the passive owner. A zero result invalidates the
// caller's session. Use a new open/configure sequence before submitting.
_IRQL_requires_(PASSIVE_LEVEL)
int WfLifecyclePoll(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID nowMs);
// Staging returns only a ticket. Handoff requires disjoint caller-owned
// arrays of capacity elements in heap storage, never on the kernel stack.
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecycleStageTx(WDFDEVICE device, WF_PACKET_ID epoch,
                                 const unsigned char *frame, size_t length, unsigned channel,
                                 WF_PACKET_ID *ticket);
_IRQL_requires_(PASSIVE_LEVEL)
WF_HANDOFF_RESULT WfLifecycleHandoff(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                     WF_TX_RECORD *records, WF_TX_PLAN *plans,
                                     unsigned capacity, unsigned *written);
// Use the poll clock at handoff. Staging and the first in-flight reply
// have separate budgets. Later batches cannot extend a pending reply.
_IRQL_requires_(PASSIVE_LEVEL)
WF_HANDOFF_RESULT WfLifecycleHandoffAt(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                       WF_PACKET_ID nowMs, WF_TX_RECORD *records,
                                       WF_TX_PLAN *plans, unsigned capacity, unsigned *written);
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecycleTx(WDFDEVICE device, WF_PACKET_ID epoch,
                            const unsigned char *frame, size_t length, unsigned channel,
                            WF_PACKET_ID *ticket, WF_TX_PLAN *plan);
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecycleRefill(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                WF_RX_POST *posts, unsigned capacity, unsigned *written);
_IRQL_requires_(PASSIVE_LEVEL)
WF_PACKET_KIND WfLifecyclePostRx(WDFDEVICE device, WF_PACKET_ID epoch,
                                WF_PACKET_ID *ticket, WF_RX_POST *post);
