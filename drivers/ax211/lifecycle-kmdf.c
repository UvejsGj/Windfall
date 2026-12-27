// KMDF owns the interrupt for the device lifetime. Prepare/release own
// the BAR. Each D0 transition gets a separate verified DMA session.
#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h>
#include "lifecycle-kmdf.h"
#include "packet-work.h"
#include "packet-watch.h"
#include "startup-kmdf.h"
#include "physical-kmdf.h"
#include "lifecycle.h"
#include "packet-transport.h"

typedef struct {
    WF_LIFE life;
    WF_PACKET_PORT data;
    WF_SCHED_RING scheduler;
    BOOLEAN receiving, pressure, resumeRx;
    unsigned lag;
    WDFDEVICE device;
    WDFINTERRUPT irq;
    WDFWAITLOCK packetLock;
    WDFWORKITEM packetWork, renewWork;
    BOOLEAN renewPending;
    WDFTIMER packetTimer, lagTimer;
    WF_PACKET_WATCH watch;
    WF_PACKET_WORK pendingWork;
    BOOLEAN packetAccess, attached;
    WF_PHYSICAL *physical;
    volatile LONG lost;
    WF_RADIO_SOURCE source;
    WF_IMAGE info;
    WF_PNVM_ID boot;
    WF_PNVM_WAIT wait;
    WF_RADIO_SCRATCH *scratch;
    WF_VECTOR_MODE mode;
    WDFCMRESLIST raw, translated; // Borrowed only inside PrepareHardware.
    NTSTATUS error;
    BOOLEAN ownsSlot;
} WF_OWNER;

// One lab device per loaded image. Never let automatic re-enumeration
// create a second DMA owner after an uncertain close. This guard cannot
// survive driver unload and is not proof that a device has stopped.
static volatile LONG occupied;
static WF_PHYSICAL * volatile quarantine;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WF_OWNER, WfOwner)
static EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
static EVT_WDF_DEVICE_D0_ENTRY Enter;
static EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED Post;
static EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED Pre;
static EVT_WDF_DEVICE_D0_EXIT Leave;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL Surprise;
static EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
static EVT_WDF_WORKITEM PublishPackets;
static EVT_WDF_WORKITEM RenewQueue;
static EVT_WDF_TIMER CheckDeadline;
static EVT_WDF_TIMER CheckLag;
static void WakeReceive(WDFDEVICE device);

static int Lost(void *context)
{
    WF_OWNER *o = context;
    return InterlockedCompareExchange(&o->lost, 0, 0) != 0;
}

#include "radio-start.h"
#include "radio-transport.h"

// Only the serialized post-ALIVE path can request the private port.
static WF_TRANSPORT *ControlPort(WDFDEVICE d)
{
    WF_OWNER *o = WfOwner(d);
    return o->life.phase == WfLifeArmed && o->info.fragmentedPnvm &&
           !Lost(o) && o->physical ? WfPhysicalPort(o->physical) : NULL;
}

static NTSTATUS ControlIssue(WDFDEVICE d, WF_PNVM_ID request, ULONGLONG deadline,
    const unsigned char *data, WF_PROFILE_COPY layout, WF_PNVM_ID *fence)
{
    WF_TRANSPORT *t = ControlPort(d);
    return t && WfPortIssue(t, request, deadline, data, layout, fence) ?
           STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS ControlPage(WDFDEVICE d, ULONGLONG deadline, WF_RADIO_PAGE *out)
{
    WF_TRANSPORT *t = ControlPort(d);
    return t && WfPortRead(t, deadline, out) ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS ControlChannels(WDFDEVICE d, WF_PNVM_ID request, ULONGLONG deadline,
                                WF_RADIO_CHANNEL *out)
{
    WF_TRANSPORT *t = ControlPort(d);
    return t && WfPortChannels(t, request, deadline, out) ?
           STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS NoPacketRadio(WDFDEVICE d, const WF_RADIO_PACKETS *packets)
{
    UNREFERENCED_PARAMETER(d);
    UNREFERENCED_PARAMETER(packets);
    return STATUS_NOT_SUPPORTED;
}

static void NoPacketDetach(WDFDEVICE d) { UNREFERENCED_PARAMETER(d); }

const WF_RADIO_SOURCE *WfLifecycleControl(void)
{
    static const WF_RADIO_SOURCE source = {NULL, NULL, 0, 0, ControlIssue, ControlPage,
                                           ControlChannels, NoPacketRadio, NoPacketDetach, NULL, NULL};
    return &source;
}

static int Record(WF_OWNER *o, NTSTATUS status)
{
    if (NT_SUCCESS(status)) return 1;
    if (NT_SUCCESS(o->error)) o->error = status;
    return 0;
}

static NTSTATUS Result(WF_OWNER *o, int ok)
{
    NTSTATUS error = o->error;
    o->error = STATUS_SUCCESS;
    if (ok) return STATUS_SUCCESS;
    if (o->life.phase == WfLifeHeld) return STATUS_DEVICE_HARDWARE_ERROR;
    if (Lost(o)) return STATUS_DEVICE_REMOVED;
    return NT_SUCCESS(error) || error == STATUS_NOT_SUPPORTED ?
           STATUS_DEVICE_CONFIGURATION_ERROR : error;
}

static int VerifyVector(WF_OWNER *o)
{
    if (Lost(o)) return 0;
    BUS_INTERFACE_STANDARD bus = {0};
    NTSTATUS status = WdfFdoQueryForInterface(o->device, &GUID_BUS_INTERFACE_STANDARD,
        (PINTERFACE)&bus, sizeof(bus), 1, NULL);
    if (!Record(o, status)) return 0;
    UCHAR pci[256] = {0};
    ULONG bytes = Lost(o) ? 0 :
        bus.GetBusData(bus.Context, PCI_WHICHSPACE_CONFIG, pci, 0, sizeof(pci));
    bus.InterfaceDereference(bus.Context);
    return !Lost(o) && WfLifeVector(pci, bytes, o->mode);
}

static int Bind(void *context)
{
    WF_OWNER *o = context;
    if (InterlockedCompareExchange(&occupied, 1, 0)) return Record(o, STATUS_DEVICE_BUSY);
    o->ownsSlot = TRUE;
    o->mode = WfUnknownMode;
    if (!o->raw || !o->translated || !o->irq ||
        WdfCmResourceListGetCount(o->raw) != WdfCmResourceListGetCount(o->translated)) return 0;
    for (ULONG i = 0; i < WdfCmResourceListGetCount(o->raw); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR a = WdfCmResourceListGetDescriptor(o->raw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR b = WdfCmResourceListGetDescriptor(o->translated, i);
        if (!a || !b || a->Type != b->Type) return 0;
        if (a->Type != CmResourceTypeInterrupt) continue;
        if (o->mode != WfUnknownMode) return 0;
        int message = a->Flags & CM_RESOURCE_INTERRUPT_MESSAGE;
        o->mode = message ? WfOneMsi : WfIntx;
        if (!WfVectorAllowed(o->mode, message, b->Flags & CM_RESOURCE_INTERRUPT_MESSAGE,
                             message ? a->u.MessageInterrupt.Raw.MessageCount : 0)) return 0;
    }
    return o->mode != WfUnknownMode && VerifyVector(o) &&
           Record(o, WfPhysicalOpen(o->device, o->raw, o->translated, &o->lost, &o->physical));
}

static int Start(void *context)
{
    WF_OWNER *o = context;
    return VerifyVector(o) &&
           Record(o, WfPhysicalPrepare(o->physical, o->irq, o->source.image, o->source.imageBytes));
}

static int Identify(void *context)
{
    WF_OWNER *o = context;
    WF_ALIVE identity = {0};
    WF_REPORT chip = {0};
    NTSTATUS status = WfStartupWait(o->irq, &identity, &chip, &o->lost);
    if (status == STATUS_SUCCESS) status = CheckRadio(o, &chip, &identity);
    else if (NT_SUCCESS(status)) status = STATUS_DEVICE_PROTOCOL_ERROR;
    WfPnvmStop(&o->wait);
    RtlSecureZeroMemory(o->scratch, sizeof(*o->scratch));
    RtlSecureZeroMemory(&chip, sizeof(chip));
    RtlSecureZeroMemory(&identity, sizeof(identity));
    return Record(o, status);
}

static int Stop(void *context)
{
    WF_OWNER *o = context;
    return Record(o, WfStartupRelease(o->irq));
}

static int Offline(void *context, int powered)
{
    WF_OWNER *o = context;
    int clean = Record(o, WfStartupOffline(o->irq, powered));
    // Attempt independent DMA containment even if the IRQ cycle was held.
    return Record(o, WfPhysicalSleep(o->physical)) && clean;
}

static int Close(void *context)
{
    WF_OWNER *o = context;
    o->mode = WfUnknownMode;
    return !o->physical || Record(o, WfPhysicalClose(&o->physical));
}

static const WF_LIFE_OPS Ops = {Lost, Bind, Start, Identify, Stop, Offline, Close};

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfLifecycleCreate(PWDFDEVICE_INIT *init, const WF_RADIO_SOURCE *source, WDFDEVICE *device)
{
    if (!init || !*init || !device || !source) return STATUS_INVALID_PARAMETER;
    if (source->runtime &&
        (source->issue != ControlIssue || source->renew || !source->runtime->publish ||
         !source->runtime->send || !source->runtime->retire)) return STATUS_INVALID_PARAMETER;
    WF_IMAGE info;
    NTSTATUS status = CheckSource(source, &info);
    if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDevicePrepareHardware = Prepare;
    power.EvtDeviceD0Entry = Enter;
    power.EvtDeviceD0EntryPostInterruptsEnabled = Post;
    power.EvtDeviceD0ExitPreInterruptsDisabled = Pre;
    power.EvtDeviceD0Exit = Leave;
    power.EvtDeviceSurpriseRemoval = Surprise;
    power.EvtDeviceReleaseHardware = Release;
    WdfDeviceInitSetPnpPowerEventCallbacks(*init, &power);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WF_OWNER);
    status = WdfDeviceCreate(init, &attributes, device);
    if (!NT_SUCCESS(status)) return status;
    WF_OWNER *o = WfOwner(*device);
    o->device = *device;
    o->source = *source;
    o->info = info;
    o->life.ops = &Ops;
    o->life.owner = o;
    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
    attributes.ParentObject = *device;
    status = WdfWaitLockCreate(&attributes, &o->packetLock);
    if (!NT_SUCCESS(status)) return status;
    WDF_WORKITEM_CONFIG workConfig;
    WDF_WORKITEM_CONFIG_INIT(&workConfig, PublishPackets);
    // Only the explicit packet lock serializes the worker. A PnP
    // callback can flush it without waiting on its own framework lock.
    workConfig.AutomaticSerialization = FALSE;
    status = WdfWorkItemCreate(&workConfig, &attributes, &o->packetWork);
    if (!NT_SUCCESS(status)) return status;
    WDF_WORKITEM_CONFIG_INIT(&workConfig, RenewQueue);
    workConfig.AutomaticSerialization = FALSE;
    status = WdfWorkItemCreate(&workConfig, &attributes, &o->renewWork);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG timerConfig;
    WDF_TIMER_CONFIG_INIT(&timerConfig, CheckDeadline);
    timerConfig.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES timerAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);
    timerAttributes.ParentObject = *device;
    timerAttributes.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&timerConfig, &timerAttributes, &o->packetTimer);
    if (!NT_SUCCESS(status)) return status;
    // DMA rechecks and a pending send can both have independent due times.
    WDF_TIMER_CONFIG_INIT(&timerConfig, CheckLag);
    timerConfig.AutomaticSerialization = FALSE;
    status = WdfTimerCreate(&timerConfig, &timerAttributes, &o->lagTimer);
    if (!NT_SUCCESS(status)) return status;
    // Private CPU memory. No common buffer, device mapping or bus address.
    WDFMEMORY memory;
    PVOID storage = NULL;
    status = WdfMemoryCreate(&attributes, PagedPool, 'bAfW', sizeof(WF_RADIO_SCRATCH), &memory, &storage);
    if (!NT_SUCCESS(status)) return status;
    RtlZeroMemory(storage, sizeof(WF_RADIO_SCRATCH));
    o->scratch = storage;
    status = WdfMemoryCreate(&attributes, PagedPool, 'tAfW', sizeof(WF_TX_RING), &memory, &storage);
    if (!NT_SUCCESS(status)) return status;
    RtlZeroMemory(storage, sizeof(WF_TX_RING));
    o->life.tx = storage;
    status = WdfMemoryCreate(&attributes, PagedPool, 'rAfW', sizeof(WF_RX_RING), &memory, &storage);
    if (!NT_SUCCESS(status)) return status;
    RtlZeroMemory(storage, sizeof(WF_RX_RING));
    o->life.rx = storage;
    status = WdfMemoryCreate(&attributes, PagedPool, 'sAfW', sizeof(WF_STREAM), &memory, &storage);
    if (!NT_SUCCESS(status)) return status;
    RtlZeroMemory(storage, sizeof(WF_STREAM));
    o->life.stream = storage;
    return WfStartupCreate(*device, &o->irq, WakeReceive);
}

// The packet lock serializes these short interrupt-lock transactions
// against D0 exit. Never call back into the packet owner from DIRQL.
static WF_RX_EVENT RxStep(WF_OWNER *o, WF_RX_OP op)
{
    WF_PACKET_PORT *p = &o->data;
    WF_RX_STEP step = {op, p->rx, p->epoch, p->taken, p->posted, p->published};
    if ((op == WfRxArm || op == WfRxEnd || op == WfRxPause) && !WfDataRefillReady(p))
        return WfRxFailed;
    WF_RX_EVENT event = WfStartupReceive(o->irq, &step);
    if (event != WfRxFailed && (op == WfRxArm || op == WfRxEnd || op == WfRxPause))
        p->published = p->posted & ~7ULL;
    return event;
}

static void CloseReceive(WF_OWNER *o)
{
    if (o->receiving) {
        o->receiving = FALSE;
        RxStep(o, WfRxStop);
    }
    o->pressure = o->resumeRx = FALSE;
    o->renewPending = FALSE;
    o->lag = 0;
}

// The PnP owner publishes the ready interval after startup and closes it
// before teardown. No sleeping hardware operation or flush under this lock.
_IRQL_requires_(PASSIVE_LEVEL)
static void PacketAccess(WF_OWNER *o, BOOLEAN allow)
{
    WdfWaitLockAcquire(o->packetLock, NULL);
    o->packetAccess = allow && !Lost(o);
    if (!o->packetAccess) {
        CloseReceive(o);
        WfWatchStop(&o->watch);
        WfWorkCancel(&o->pendingWork);
        WfLifeDrain(&o->life);
        // Forget views under the same lock before the mapping is revoked.
        // The DMA owner alone clears mapped pages after shutdown.
        RtlSecureZeroMemory(&o->data, sizeof(o->data));
        RtlSecureZeroMemory(&o->scheduler, sizeof(o->scheduler));
    }
    WdfWaitLockRelease(o->packetLock);
    // The closed gate prevents enqueue after cancellation. Never flush
    // under the lock needed by a callback already waiting to run.
    if (!allow) {
        // A provider command can already be outside the packet lock.
        // Join it before detach or DMA shutdown. Its result has no
        // rights to reopen the closed gate.
        WdfWorkItemFlush(o->renewWork);
        // No new calls may pass the gate. Join the provider outside the
        // packet lock before releasing any startup or power resources.
        if (o->attached) {
            o->attached = FALSE;
            o->source.detach(o->device);
        }
        WdfTimerStop(o->packetTimer, TRUE);
        WdfTimerStop(o->lagTimer, TRUE);
        WdfWorkItemFlush(o->packetWork);
    }
}

// The passive timer can be late. Check before any completion can win a
// tie, then arm any new wait using the same sample under the same lock.
_IRQL_requires_(PASSIVE_LEVEL)
static void PacketEnter(WF_OWNER *o, int timer)
{
    WdfWaitLockAcquire(o->packetLock, NULL);
    WfWatchBegin(&o->watch, o->packetAccess ? &o->life : NULL,
                 KeQueryInterruptTime() / 10000ULL, timer);
}

_IRQL_requires_(PASSIVE_LEVEL)
static void PacketLeave(WF_OWNER *o)
{
    unsigned delay = WfWatchEnd(&o->watch, o->packetAccess ? &o->life : NULL);
    if (o->receiving && !WfLifeCurrent(&o->life, o->data.epoch)) CloseReceive(o);
    if (delay) WdfTimerStart(o->packetTimer, WDF_REL_TIMEOUT_IN_MS(delay));
    WdfWaitLockRelease(o->packetLock);
}

#include "scheduler-ring.h"
#include "receive-work.h"
#include "renew-work.h"

_Use_decl_annotations_
static VOID CheckDeadline(WDFTIMER timer)
{
    WF_OWNER *o = WfOwner((WDFDEVICE)WdfTimerGetParentObject(timer));
    PacketEnter(o, 1);
    PacketLeave(o);
}

_Use_decl_annotations_
static VOID CheckLag(WDFTIMER timer)
{
    WF_OWNER *o = WfOwner((WDFDEVICE)WdfTimerGetParentObject(timer));
    PacketEnter(o, 0);
    if (o->lag) ServiceReceive(o);
    PacketLeave(o);
}

// During automatic service only the interrupt worker may admit records,
// and only Next may drain them and restart a paused producer. Block the
// legacy CPU replay and batch entry points even after a terminal fault.
static WF_LIFE *ManualPackets(WF_OWNER *o)
{
    return o->packetAccess && !o->data.automatic && !o->scheduler.mapping ? &o->life : NULL;
}

_Use_decl_annotations_
static VOID PublishPackets(WDFWORKITEM work)
{
    WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(work);
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    if (o->resumeRx) ServiceReceive(o);
    if (WfWorkRun(&o->pendingWork, ManualPackets(o)))
        WdfWorkItemEnqueue(work);
    PacketLeave(o);
}

_Use_decl_annotations_
WF_PACKET_ID WfLifecycleOpenPackets(WDFDEVICE device, const unsigned char sender[6],
                                    const unsigned char peer[6],
                                    unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_PACKET_ID epoch = WfLifeOpenPackets(ManualPackets(o), sender, peer,
                                          channel, widthMHz, plan);
    PacketLeave(o);
    return epoch;
}

_Use_decl_annotations_
WF_PACKET_ID WfLifecycleOpenWatched(WDFDEVICE device, const unsigned char sender[6],
                                    const unsigned char peer[6],
                                    unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_PACKET_ID epoch = WfLifeOpenPackets(ManualPackets(o), sender, peer,
                                          channel, widthMHz, plan);
    if (epoch) o->watch.epoch = epoch;
    PacketLeave(o);
    return epoch;
}

_Use_decl_annotations_
int WfLifecycleReplyExpired(WDFDEVICE device, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    int expired = o->packetAccess && epoch && !Lost(o) && o->life.expiredTxEpoch == epoch;
    PacketLeave(o);
    return expired;
}

_Use_decl_annotations_
int WfLifecycleBindStation(WDFDEVICE device, WF_PACKET_ID epoch, const unsigned char *body,
                           size_t bytes, const WF_QUEUE_PLAN *plan)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    int bound = WfLifeBindStation(ManualPackets(o), epoch, body, bytes, plan);
    if (bound && o->source.issue == ControlIssue) {
        WF_TRANSPORT *t = WfPhysicalPort(o->physical);
        bound = t && t->phase == WfPortDone && t->consumed == t->observed &&
                WfDataOpen(&o->data, &o->life, epoch, plan, &t->io.memory->rx,
                           &t->io.memory->stage.block[WfDataTables], t->io.view,
                           t->consumed, t->used, t->io.fence, t->io.ctx);
        if (bound && o->source.runtime) bound = SchedulerOpen(o, t);
        if (!bound) WfLifeDrain(&o->life);
    }
    PacketLeave(o);
    return bound;
}

_Use_decl_annotations_
WF_STREAM_RESULT WfLifecycleEnqueue(WDFDEVICE device, const WF_STREAM_CONTEXT *origin,
                                    const unsigned char *wire, size_t bytes)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_STREAM_RESULT result = WfLifeEnqueue(ManualPackets(o), origin, wire, bytes);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
int WfLifecyclePoll(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID nowMs)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    nowMs = WfWatchTime(&o->watch, nowMs);
    int healthy = WfLifePoll(o->packetAccess ? &o->life : NULL, epoch, nowMs);
    PacketLeave(o);
    return healthy;
}

_Use_decl_annotations_
WF_PACKET_KIND WfLifecycleStageTx(WDFDEVICE device, WF_PACKET_ID epoch,
                                 const unsigned char *frame, size_t length, unsigned channel,
                                 WF_PACKET_ID *ticket)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_PACKET_KIND kind = WfLifeStageTx(ManualPackets(o), epoch,
                                       frame, length, channel, ticket);
    PacketLeave(o);
    return kind;
}

_Use_decl_annotations_
WF_HANDOFF_RESULT WfLifecycleHandoff(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                     WF_TX_RECORD *records, WF_TX_PLAN *plans,
                                     unsigned capacity, unsigned *written)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_HANDOFF_RESULT result = WfLifeHandoff(ManualPackets(o), epoch,
                                             first, records, plans, capacity, written);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_HANDOFF_RESULT WfLifecycleHandoffAt(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                       WF_PACKET_ID nowMs, WF_TX_RECORD *records,
                                       WF_TX_PLAN *plans, unsigned capacity, unsigned *written)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    nowMs = WfWatchTime(&o->watch, nowMs);
    WF_HANDOFF_RESULT result = WfLifeHandoffAt(ManualPackets(o), epoch,
                                               first, nowMs, records, plans, capacity, written);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_PACKET_KIND WfLifecycleTx(WDFDEVICE device, WF_PACKET_ID epoch,
                            const unsigned char *frame, size_t length, unsigned channel,
                            WF_PACKET_ID *ticket, WF_TX_PLAN *plan)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_LIFE *l = o->packetAccess ? &o->life : NULL;
    WF_TX_RECORD record;
    if (o->receiving && RxStep(o, WfRxCheck) == WfRxFailed) FailReceive(o);
    if (o->source.runtime && (!o->receiving || !o->data.automatic || !o->data.duplex ||
        !o->data.scheduler || o->data.scheduler != o->scheduler.token)) l = NULL;
    if (l && o->source.runtime && epoch == o->data.epoch &&
        (!SchedulerCounts(o) || !SchedulerMapping(o))) {
        FailReceive(o);
        l = NULL;
    }
    WF_PACKET_KIND kind = o->source.issue == ControlIssue ?
        WfDataSend(&o->data, l, epoch, NULL, frame, length, channel, ticket, plan, &record) :
        WfLifeTx(l, epoch, frame, length, channel, ticket, plan);
    if (o->source.runtime && (kind == WfPacketData || kind == WfPacketAction) &&
        !SchedulerSend(o, *ticket)) {
        // Publication may already have happened. Do not retry or clear
        // device-visible bytes. Only teardown can revoke this mapping.
        *ticket = ~0ULL;
        RtlZeroMemory(plan, sizeof(*plan));
        FailReceive(o);
        kind = WfPacketClosed;
    }
    if (kind == WfPacketFull && o->receiving && (o->source.renew || o->source.runtime) && o->data.duplex &&
        WfRenewDue(&o->data, &o->life)) {
        WF_RENEW_STATE state = WfRenewBegin(&o->data, &o->life, epoch, o->watch.sample);
        if (state == WfRenewFailed) kind = WfPacketClosed;
        if (state == WfRenewIssue) {
            o->renewPending = TRUE;
            WdfWorkItemEnqueue(o->renewWork);
        }
    }
    PacketLeave(o);
    return kind;
}

_Use_decl_annotations_
int WfLifecycleRevokeChannel(WDFDEVICE device, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    int revoked = WfLifeRevokeChannel(o->packetAccess ? &o->life : NULL, epoch);
    PacketLeave(o);
    return revoked;
}

_Use_decl_annotations_
WF_STREAM_RESULT WfLifecycleCapture(WDFDEVICE device, const WF_CAPTURE_OWNER *owner,
                                    const WF_STREAM_CONTEXT *origins, unsigned records,
                                    const unsigned char *wire, size_t bytes)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_STREAM_RESULT result = WfLifeCapture(ManualPackets(o), owner,
                                           origins, records, wire, bytes);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_CAPTURE_NOTICE WfLifecycleSignal(WDFDEVICE device, WF_CAPTURE_HEAD head, int fatal)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_CAPTURE_NOTICE result = WfWorkSignal(&o->pendingWork, ManualPackets(o),
                                            head, fatal);
    if (result == WfNoticeSchedule) WdfWorkItemEnqueue(o->packetWork);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_SERVICE_RESULT WfLifecycleWake(WDFDEVICE device, WF_PACKET_ID epoch, WF_STREAM_WAKE *wake)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_SERVICE_RESULT result = WfLifeWake(ManualPackets(o), epoch, wake);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_STREAM_RESULT WfLifecycleSubmitPage(WDFDEVICE device, const WF_STREAM_CONTEXT *origins,
                                       unsigned records, const unsigned char *wire, size_t bytes,
                                       WF_STREAM_WAKE *wake)
{
    if (!wake) return WfStreamInvalid;
    RtlZeroMemory(wake, sizeof(*wake));
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_LIFE *l = ManualPackets(o);
    WF_STREAM_RESULT result = WfLifeSubmitPage(l, origins, records, wire, bytes);
    if ((result == WfStreamQueued || result == WfStreamFull) &&
        WfLifeWake(l, origins[0].epoch, wake) == WfServiceClosed)
        result = WfStreamClosed;
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_SERVICE_RESULT WfLifecycleService(WDFDEVICE device, WF_STREAM_WAKE wake, WF_DELIVERY *out,
                                     unsigned budget, unsigned *written, WF_STREAM_WAKE *next)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_SERVICE_RESULT result = WfLifeService(ManualPackets(o), wake, out,
                                            budget, written, next);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_SERVICE_RESULT WfLifecycleServiceAt(WDFDEVICE device, WF_STREAM_WAKE wake, WF_PACKET_ID nowMs,
                                       WF_DELIVERY *out, unsigned budget, unsigned *written,
                                       WF_STREAM_WAKE *next)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    nowMs = WfWatchTime(&o->watch, nowMs);
    WF_SERVICE_RESULT result = WfLifeServiceAt(ManualPackets(o), wake, nowMs,
                                              out, budget, written, next);
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_STREAM_RESULT WfLifecycleNext(WDFDEVICE device, WF_PACKET_ID epoch,
                                 WF_PACKET_ID *resolved, WF_PACKET *packet)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    if (o->receiving && RxStep(o, WfRxCheck) == WfRxFailed) FailReceive(o);
    WF_STREAM_RESULT result = WfLifeNext(o->packetAccess ? &o->life : NULL, epoch, resolved, packet);
    if (o->receiving && o->pressure && result >= WfStreamIgnored) QueueReceive(o);
    if ((result == WfStreamSent || result == WfStreamDropped) &&
        o->source.issue == ControlIssue && !WfDataRetire(&o->data, &o->life)) {
        WfLifeDrain(&o->life);
        *resolved = ~0ULL;
        RtlZeroMemory(packet, sizeof(*packet));
        result = WfStreamClosed;
    }
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
WF_PACKET_KIND WfLifecycleRefill(WDFDEVICE device, WF_PACKET_ID epoch, WF_PACKET_ID first,
                                WF_RX_POST *posts, unsigned capacity, unsigned *written)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_PACKET_KIND kind = WfLifeRefill(ManualPackets(o), epoch, first,
                                      posts, capacity, written);
    PacketLeave(o);
    return kind;
}

_Use_decl_annotations_
WF_PACKET_KIND WfLifecyclePostRx(WDFDEVICE device, WF_PACKET_ID epoch,
                                WF_PACKET_ID *ticket, WF_RX_POST *post)
{
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_PACKET_KIND kind = WfLifePostRx(ManualPackets(o),
                                       epoch, ticket, post);
    PacketLeave(o);
    return kind;
}

_Use_decl_annotations_
static NTSTATUS Prepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    WF_OWNER *o = WfOwner(device);
    o->raw = raw;
    o->translated = translated;
    int ok = WfLifeBind(&o->life);
    o->raw = o->translated = NULL;
    return Result(o, ok);
}

_Use_decl_annotations_
static NTSTATUS Enter(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    WF_OWNER *o = WfOwner(device);
    return Result(o, WfLifeEnter(&o->life));
}

_IRQL_requires_(PASSIVE_LEVEL)
static WF_STREAM_RESULT ReceiveMapped(WDFDEVICE device, const WF_STREAM_CONTEXT *origins,
                                      unsigned records, WF_STREAM_WAKE *wake)
{
    if (!wake) return WfStreamInvalid;
    RtlZeroMemory(wake, sizeof(*wake));
    WF_OWNER *o = WfOwner(device);
    PacketEnter(o, 0);
    WF_LIFE *l = o->packetAccess ? &o->life : NULL;
    WF_STREAM_RESULT result = WfStreamClosed;
    if (l && !Lost(o) && (!o->source.runtime || (!o->data.automatic && origins &&
        origins->epoch == o->data.epoch && o->life.queue.phase == WfQueueOpening &&
        o->data.control.length))) {
        if (o->source.runtime && !SchedulerOpening(o)) WfLifeDrain(l);
        else result = WfDataReceive(&o->data, l, origins, records, 0);
        if (o->source.runtime && result == WfStreamQueued) {
            if (!SchedulerOpening(o) ||
                !SchedulerClock(o, (l->queue.waitingSince + WF_PACKET_WAIT_MS) * 10000ULL)) {
                WfLifeDrain(l);
                result = WfStreamClosed;
            } else RtlZeroMemory(&o->data.control, sizeof(o->data.control));
        }
    }
    if ((result == WfStreamQueued || result == WfStreamFull) &&
        WfLifeWake(l, o->data.epoch, wake) == WfServiceClosed) result = WfStreamClosed;
    PacketLeave(o);
    return result;
}

_Use_decl_annotations_
static NTSTATUS Post(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    static const WF_RADIO_PACKETS packets = {
        WfLifecycleOpenWatched, WfLifecycleBindStation, WfLifecycleTx,
        WfLifecyclePostRx, WfLifecycleSubmitPage, WfLifecycleNext,
        WfLifecycleReplyExpired, WfLifecycleRevokeChannel, NULL, NULL, NULL
    };
    static const WF_RADIO_PACKETS mapped = {
        WfLifecycleOpenWatched, WfLifecycleBindStation, WfLifecycleTx,
        WfLifecyclePostRx, NULL, WfLifecycleNext,
        WfLifecycleReplyExpired, WfLifecycleRevokeChannel, ReceiveMapped, StartReceive, StartDuplex
    };
    WF_OWNER *o = WfOwner(device);
    if (!WfLifeIdentify(&o->life)) return Result(o, 0);
    PacketAccess(o, TRUE);
    if (!Lost(o)) {
        o->attached = TRUE;
        NTSTATUS status = o->source.attach(device, o->source.issue == ControlIssue ? &mapped : &packets);
        if (status == STATUS_SUCCESS && !Lost(o)) return Result(o, 1);
        Record(o, NT_SUCCESS(status) ? STATUS_DEVICE_PROTOCOL_ERROR : status);
    }
    PacketAccess(o, FALSE);
    if (WfLifeStop(&o->life)) o->life.phase = WfLifeFailed;
    return Result(o, 0);
}

_Use_decl_annotations_
static NTSTATUS Pre(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    WF_OWNER *o = WfOwner(device);
    PacketAccess(o, FALSE);
    return Result(o, WfLifeStop(&o->life));
}

_Use_decl_annotations_
static NTSTATUS Leave(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    WF_OWNER *o = WfOwner(device);
    PacketAccess(o, FALSE);
    return Result(o, WfLifeExit(&o->life, 1));
}

_Use_decl_annotations_
static VOID Surprise(WDFDEVICE device)
{
    // May race any PnP callback, including unmap/free. Never fetch the
    // transient physical object or take a potentially disconnected lock.
    InterlockedExchange(&WfOwner(device)->lost, 1);
}

_Use_decl_annotations_
static NTSTATUS Release(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    WF_OWNER *o = WfOwner(device);
    PacketAccess(o, FALSE);
    int clean = WfLifeRelease(&o->life);
    if (o->ownsSlot) {
        o->ownsSlot = FALSE;
        if (clean) InterlockedExchange(&occupied, 0);
        else {
            // Keep private allocations independent of WDF parent deletion.
            // No callback can resume or dereference this retained object.
            quarantine = o->physical;
            o->physical = NULL;
        }
    }
    return Result(o, clean);
}
