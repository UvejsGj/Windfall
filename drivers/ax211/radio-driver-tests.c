// Windows console test only. Compile the real registration, power and
// packet callbacks. Substitute WDF services and the physical/IRQ boundary.
#if defined(_KERNEL_MODE) || !defined(WF_RADIO_HOST_TEST)
#error Not a driver source.
#endif
#include <ntddk.h>
#include <wdf.h>
#include <wdmguid.h>
#include <stdio.h>
#include <stdlib.h>
#include "lifecycle-kmdf.h"
#include "physical-kmdf.h"
static void TestMxWrite(PULONG address, ULONG value);
#undef READ_REGISTER_UCHAR
#undef READ_REGISTER_ULONG
#undef WRITE_REGISTER_ULONG
#define READ_REGISTER_UCHAR(p) (*(p))
#define READ_REGISTER_ULONG(p) (*(p))
#define WRITE_REGISTER_ULONG(p,v) TestMxWrite(p,v)
#include "startup-kmdf.h"
#include "packet-fixture.h"
#include "renewal-thread.h"

static void Require(int ok, int line, const char *expr)
{
    if (!ok) {
        fprintf(stderr, "Integrated test failed at %d: %s\n", line, expr);
        exit(1);
    }
}
#define CHECK(expr) Require(!!(expr), __LINE__, #expr)
static ULONG mxPage[WfMsixSpan / sizeof(ULONG)];
static unsigned mxWrites;
static void TestMxWrite(PULONG address, ULONG value)
{
    CHECK(address >= mxPage && address < mxPage + RTL_NUMBER_OF(mxPage));
    unsigned reg = (unsigned)(address - mxPage) * 4u;
    ++mxWrites;
    if (reg == WfMsixFlow || reg == WfMsixHw || reg == WfMsixAuto) *address &= ~value;
    else {
        CHECK(reg == WfMsixFlowMask || reg == WfMsixHwMask);
        *address = value;
    }
}
enum {
    Normal, UnknownSku, OtherChip, NoAlive, BadIssue, Early, WrongOwner, Duplicate,
    BadTail, BadStatus, Restart, Overflow, Timeout, LostRead, BadChannel, OldChannel,
    LostChannel, FailedAttach, LostAttach, ChangedPnvm, StalePage, LateChannel,
    SkippedPage, BackwardClock, LostIssue, End
};
static struct {
    int fault, locked;
    unsigned allocations, reads, stops, attaches, detaches, profile;
    PVOID pool[5];
    ULONGLONG time, deadline, afterSample;
    WF_PNVM_ID request;
    WDFDEVICE device;
    PFN_WDF_DRIVER_DEVICE_ADD add;
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_INTERRUPT_CONFIG interrupts;
    int inIsr, irqLock, irqQueued;
    unsigned work, timers, rxCause, rxMask, rxWrites;
    unsigned workers, renewQueued, renewFlushes, joined;
    PFN_WDF_WORKITEM worker[2];
    WDFTIMER lastTimer;
    CM_PARTIAL_RESOURCE_DESCRIPTOR resource;
    CM_PARTIAL_RESOURCE_DESCRIPTOR raw[6], translated[6];
    ULONG rawCount, translatedCount;
    unsigned vectors;
    unsigned created;
    int movedTable, singleOnly;
    const WF_RADIO_PACKETS *packets;
} rig;

static NTSTATUS Allocate(size_t size, PVOID *out)
{
    CHECK(rig.allocations < RTL_NUMBER_OF(rig.pool));
    *out = rig.pool[rig.allocations++] = calloc(1, size);
    CHECK(*out);
    return STATUS_SUCCESS;
}

static NTSTATUS MakeDevice(PWDF_OBJECT_ATTRIBUTES attrs, WDFDEVICE *device)
{
    CHECK(!rig.device);
    Allocate(attrs->ContextTypeInfo->ContextSize, (PVOID *)&rig.device);
    *device = rig.device;
    return STATUS_SUCCESS;
}

static ULONG BusRead(PVOID ctx, ULONG space, PVOID buffer, ULONG offset, ULONG size)
{
    const unsigned char prefix[] = {0x86,0x80,0x70,0x7a,2,0,0x10,0,0x11,0,0x80,2};
    UCHAR *p = buffer;
    CHECK(ctx == &rig && space == PCI_WHICHSPACE_CONFIG && !offset && size == 256);
    memcpy(p, prefix, sizeof(prefix));
    p[44] = 0x86; p[45] = 0x80; p[46] = 0x94;
    p[0x34] = 0x40; p[0x40] = 1; p[0x3d] = 1;
    if (rig.rawCount) {
        p[0x10] = 4; p[0x11] = 0x40; p[0x14] = 1; // synthetic 64-bit BAR0
        p[0x41] = 0x50;
        p[0x50] = 5; // MSI inactive
        p[0x51] = 0x70;
        p[0x70] = 0x11; p[0x72] = 15; p[0x73] = 0x80;
        p[0x75] = rig.movedTable ? 0x2f : 0x30;
        p[0x79] = 0x31; // synthetic BAR0 offsets
    }
    return size;
}
static void Dereference(PVOID ctx) { CHECK(ctx == &rig); }
static NTSTATUS Bus(PINTERFACE result)
{
    PBUS_INTERFACE_STANDARD bus = (PBUS_INTERFACE_STANDARD)result;
    bus->Context = &rig;
    bus->GetBusData = BusRead;
    bus->InterfaceDereference = Dereference;
    return STATUS_SUCCESS;
}

static void Lock(int acquire)
{
    if (acquire) TestPacketLock(1);
    CHECK(acquire != rig.locked);
    rig.locked = acquire;
    if (!acquire) TestPacketLock(0);
}

static ULONGLONG TestInterruptTime(void)
{
    ULONGLONG sample = rig.time;
    if (rig.afterSample) {
        rig.time = rig.afterSample;
        rig.afterSample = 0;
    }
    return sample;
}
#undef KeQueryInterruptTime
#define KeQueryInterruptTime() TestInterruptTime()
#define WdfDriverCreate(d,p,a,c,h) ((void)(d), (void)(p), rig.add = (c)->EvtDriverDeviceAdd, STATUS_SUCCESS)
#define WdfObjectGetTypedContextWorker(h,t) ((PVOID)(h))
#define WdfDeviceInitSetPnpPowerEventCallbacks(i,p) (rig.power = *(p))
#define WdfDeviceCreate(i,a,d) MakeDevice(a,d)
#define WdfFdoQueryForInterface(d,id,b,s,v,x) Bus(b)
static ULONG TestResourceCount(WDFCMRESLIST list)
{
    if (list == (WDFCMRESLIST)rig.raw) return rig.rawCount;
    if (list == (WDFCMRESLIST)rig.translated) return rig.translatedCount;
    CHECK(list == (WDFCMRESLIST)&rig.resource);
    return 1;
}
static PCM_PARTIAL_RESOURCE_DESCRIPTOR TestResource(WDFCMRESLIST list, ULONG i)
{
    CHECK(i < TestResourceCount(list));
    return (PCM_PARTIAL_RESOURCE_DESCRIPTOR)list + i;
}
#define WdfCmResourceListGetCount(l) TestResourceCount(l)
#define WdfCmResourceListGetDescriptor(l,i) TestResource(l,i)
#define WdfMemoryCreate(a,p,t,s,m,b) ((void)(m), Allocate(s,b))
#define WdfWaitLockCreate(a,l) (*(l) = (WDFWAITLOCK)&rig, STATUS_SUCCESS)
#define WdfWaitLockAcquire(l,t) Lock(1)
#define WdfWaitLockRelease(l) Lock(0)
static NTSTATUS TestWorker(const WDF_WORKITEM_CONFIG *cfg, WDFWORKITEM *work)
{
    CHECK(rig.workers < 2 && cfg->EvtWorkItemFunc && !cfg->AutomaticSerialization);
    rig.worker[rig.workers] = cfg->EvtWorkItemFunc;
    *work = (WDFWORKITEM)&rig.worker[rig.workers++];
    return STATUS_SUCCESS;
}

static void TestEnqueue(WDFWORKITEM work)
{
    CHECK(rig.locked);
    if (work == (WDFWORKITEM)&rig.worker[0]) ++rig.work;
    else {
        CHECK(work == (WDFWORKITEM)&rig.worker[1] && !rig.renewQueued);
        rig.renewQueued = 1;
    }
}

static void RunRenewWorker(void)
{
    CHECK(rig.renewQueued && !rig.locked && !rig.irqLock && !rig.inIsr);
    rig.renewQueued = 0;
    rig.worker[1]((WDFWORKITEM)&rig.worker[1]);
}

static void TestFlush(WDFWORKITEM work)
{
    CHECK(!rig.locked);
    if (work == (WDFWORKITEM)&rig.worker[1]) {
        if (rig.renewQueued) RunRenewWorker();
        if (TestRenewJoin()) {
            CHECK(rig.packets && !rig.locked);
            ++rig.joined;
        }
        ++rig.renewFlushes;
    }
}

#define WdfWorkItemCreate(c,a,w) TestWorker(c,w)
#define WdfWorkItemFlush(w) TestFlush(w)
#define WdfWorkItemEnqueue(w) TestEnqueue(w)
#define WdfWorkItemGetParentObject(w) ((void)(w), rig.device)
#define WdfTimerGetParentObject(t) ((void)(t), rig.device)
#define WdfTimerCreate(c,a,t) ((void)(a), *(t) = (WDFTIMER)(t), STATUS_SUCCESS)
#define WdfTimerStart(t,d) do { CHECK(rig.locked); rig.lastTimer = (t); ++rig.timers; } while (0)
#define WdfTimerStop(t,w) CHECK(!rig.locked)
static NTSTATUS TestInterruptCreate(WDFDEVICE d, const WDF_INTERRUPT_CONFIG *cfg, WDFINTERRUPT *out);
static void TestInterruptLock(int take)
{
    CHECK(rig.locked && !rig.inIsr && rig.irqLock != take);
    rig.irqLock = take;
}
#define WdfInterruptCreate(d,c,a,h) ((void)(a), TestInterruptCreate(d,c,h))
#define WdfSpinLockCreate(a,h) ((void)(a), *(h) = (WDFSPINLOCK)&rig, STATUS_SUCCESS)
static void TestIrqInfo(WDFINTERRUPT irq, WDF_INTERRUPT_INFO *info);
#define WdfInterruptGetInfo(h,i) TestIrqInfo(h,i)
#define WdfInterruptAcquireLock(h) TestInterruptLock(1)
#define WdfInterruptReleaseLock(h) TestInterruptLock(0)
#define WdfInterruptQueueWorkItemForIsr(h) do { CHECK(rig.inIsr); rig.irqQueued = 1; } while (0)
#include "interrupt-kmdf.h"
#include "lifecycle-kmdf.c"
#include "radio-driver.c"
#include "msix-model.h"

static WF_RADIO_SOURCE source;
static WF_TRANSPORT mockPort;
WF_TRANSPORT *WfPhysicalPort(WF_PHYSICAL *p)
{
    CHECK(p == (WF_PHYSICAL *)&rig);
    CHECK(rig.locked == (WfOwner(rig.device)->life.phase == WfLifeReady));
    return &mockPort;
}
static WF_PNVM profiles;
#include "radio-transport-tests.h"
static WF_PNVM_ID previous;
#ifdef WF_MAPPED_LAB
// The two fixed identities from sim/mod.rs. No host addresses are used.
static const unsigned char sender[6] = {2,5,4,3,2,1}, peer[6] = {2,6,7,8,9,1};
#else
static const unsigned char sender[6] = {2,1,2,3,4,5}, peer[6] = {2};
#endif

const WF_RADIO_SOURCE *WfRadioSource(void) { return &source; }
static WF_KM_START irqStub;
static WF_KM_START extraIrqs[2];
static void TestIrqInfo(WDFINTERRUPT irq, WDF_INTERRUPT_INFO *info)
{
    unsigned i = WfStartContext(irq)->index;
    CHECK(i < rig.created && irqStub.handles[i] == irq);
    info->MessageSignaled = TRUE;
    info->MessageNumber = i;
    info->Vector = i ? 0x81 + i : 0x80;
    info->TargetProcessorSet = 1;
    info->Irql = 6;
}
static NTSTATUS TestInterruptCreate(WDFDEVICE d, const WDF_INTERRUPT_CONFIG *cfg, WDFINTERRUPT *out)
{
    CHECK(d == rig.device && !cfg->AutomaticSerialization && !cfg->EvtInterruptDpc);
    CHECK(cfg->EvtInterruptIsr && cfg->EvtInterruptWorkItem && cfg->EvtInterruptDisable);
    CHECK(rig.created < 3 && cfg->SpinLock == (WDFSPINLOCK)&rig);
    WF_KM_START *slot = rig.created ? &extraIrqs[rig.created-1] : &irqStub;
    ++rig.created;
    memset(slot, 0, sizeof(*slot));
    rig.interrupts = *cfg;
    *out = (WDFINTERRUPT)slot;
    return STATUS_SUCCESS;
}
NTSTATUS WfPhysicalOpen(WDFDEVICE d, WDFCMRESLIST raw, WDFCMRESLIST translated,
                        volatile LONG *lost, WF_PHYSICAL **out)
{
    CHECK(d == rig.device && raw && translated && !*lost && !rig.locked);
    CHECK(WfSingleInterruptResources(raw, translated) == !rig.rawCount);
    if (rig.singleOnly && !WfSingleInterruptResources(raw, translated))
        return STATUS_NOT_SUPPORTED;
    rig.vectors = WfOwner(d)->vectors.count;
    CHECK(rig.vectors == (rig.rawCount ? (unsigned)WfLabVectors : 1u));
    *out = (WF_PHYSICAL *)&rig;
    return STATUS_SUCCESS;
}
NTSTATUS WfPhysicalPrepare(WF_PHYSICAL *p, WDFINTERRUPT irq, const UCHAR *image, size_t bytes)
{
    CHECK(p && irq && image == source.image && bytes == WF_UCODE_SIZE && !rig.locked);
    return STATUS_SUCCESS;
}
NTSTATUS WfStartupWait(WDFINTERRUPT irq, WF_ALIVE *alive, WF_REPORT *chip, volatile LONG *lost)
{
    CHECK(irq && !*lost && !rig.locked);
    if (rig.fault == NoAlive) return STATUS_IO_TIMEOUT;
    UCHAR pci[256] = {0};
    BusRead(&rig, PCI_WHICHSPACE_CONFIG, pci, 0, sizeof(pci));
    CHECK(WfReport(pci, WF_PCI_BYTES, rig.fault == OtherChip ? 0x430 : 0x370, 0x10d000, chip));
    memcpy(alive->sku, profiles.profiles[rig.profile].sku, sizeof(alive->sku));
    if (source.issue == ControlIssue) CardStart(chip, alive);
    if (rig.fault == UnknownSku) memset(alive->sku, 0, sizeof(alive->sku));
    return STATUS_SUCCESS;
}
NTSTATUS WfStartupRelease(WDFINTERRUPT irq)
{
    CHECK(irq && !rig.locked && !rig.packets);
    CHECK(!WfOwner(rig.device)->data.rx && !WfOwner(rig.device)->data.epoch);
    if (source.issue == ControlIssue) CardStop();
    ++rig.stops;
    return STATUS_SUCCESS;
}
NTSTATUS WfStartupOffline(WDFINTERRUPT irq, int powered)
{
    LabBankClose(&bank);
    CHECK(irq && !rig.locked && !rig.packets);
    CHECK(powered == (!rig.movedTable && !Lost(WfOwner(rig.device))));
    // Mirror the successful disconnect boundary in startup-kmdf.c.
    memset(&irqStub, 0, FIELD_OFFSET(WF_KM_START, wake));
    return STATUS_SUCCESS;
}
NTSTATUS WfPhysicalSleep(WF_PHYSICAL *p) { CHECK(p); return STATUS_SUCCESS; }
NTSTATUS WfPhysicalClose(WF_PHYSICAL **p) { CHECK(*p); *p = NULL; return STATUS_SUCCESS; }

static NTSTATUS Issue(WDFDEVICE d, WF_PNVM_ID request, ULONGLONG deadline,
                      const UCHAR *data, WF_PROFILE_COPY layout, WF_PNVM_ID *fence)
{
    CHECK(d == rig.device && !rig.locked && request > previous && deadline > rig.time);
    previous = rig.request = request;
    rig.deadline = deadline;
    rig.reads = 0;
    const WF_PROFILE *p = &profiles.profiles[rig.profile];
    CHECK(layout.firstBytes == p->bytes[0] && layout.totalBytes == p->bytes[0] + p->bytes[1]);
    CHECK(!memcmp(data, source.pnvm + p->offset[0], p->bytes[0]));
    CHECK(!memcmp(data + layout.firstBytes, source.pnvm + p->offset[1], p->bytes[1]));
    *fence = rig.fault == Early ? 1024 : 10;
    if (rig.fault == LostIssue) rig.power.EvtDeviceSurpriseRemoval(d);
    return rig.fault == BadIssue ? STATUS_PENDING : STATUS_SUCCESS;
}

static NTSTATUS ReadPage(WDFDEVICE d, ULONGLONG deadline, WF_RADIO_PAGE *p)
{
    static const UCHAR ok[12] = {8,0,0,0,0xfe,12,0,128};
    CHECK(d == rig.device && deadline == rig.deadline && !rig.locked);
    ++rig.reads;
    p->count = 3;
    p->first = 10 + (rig.reads - 1) * 3;
    p->bytes = 140;
    for (unsigned i = 0; i < 3; ++i) {
        memcpy(p->data + 64*i, ok, sizeof(ok));
        p->owner[i] = rig.request;
    }
    p->data[8] = 1; // already queued before issue
    p->owner[2] = rig.request - 1; // delayed notification
    switch (rig.fault) {
    case Normal:
        if (rig.profile & 1) {
            if (rig.reads == 1) p->owner[1] = 0;
            else p->owner[0] = 0;
        }
        break;
    case SkippedPage:
        if (rig.reads == 1) p->owner[1] = 0;
        else { p->owner[0] = 0; ++p->first; }
        break;
    case BackwardClock: --rig.time; break;
    case WrongOwner: p->owner[0] = p->owner[1] = 0; break;
    case Duplicate: p->owner[2] = rig.request; break;
    case BadTail: --p->bytes; break;
    case BadStatus: p->data[72] = 2; break;
    case Restart: p->data[132] = 1; p->data[133] = 0; break;
    case Overflow: p->first = ~0ULL; break;
    case Timeout: rig.time = deadline; break;
    case LostRead: rig.power.EvtDeviceSurpriseRemoval(d); break;
    case StalePage:
        p->first = 10;
        if (rig.reads == 1) p->owner[1] = 0;
        break;
    default: break;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Channels(WDFDEVICE d, WF_PNVM_ID request, ULONGLONG deadline, WF_RADIO_CHANNEL *c)
{
    CHECK(!rig.locked && d == rig.device && request == rig.request && deadline == rig.deadline);
    c->owner = rig.fault == OldChannel ? request - 1 : request;
    c->nvmBytes = sizeof(c->nvm);
    c->mccBytes = sizeof(c->mcc);
    c->nvm[8] = c->nvm[12] = c->nvm[16] = c->nvm[20] = 1;
    c->nvm[24] = c->mcc[16] = 110;
    c->mcc[4] = 'S'; c->mcc[5] = 'U'; c->mcc[12] = 5;
    c->nvm[48] = 11; c->mcc[40] = 9;
    c->nvm[49] = c->mcc[41] = 1;
    if (rig.fault == BadChannel) c->nvm[48] = 0;
    if (rig.fault == LostChannel) rig.power.EvtDeviceSurpriseRemoval(d);
    if (rig.fault == LateChannel) rig.time = deadline;
    return STATUS_SUCCESS;
}

static NTSTATUS Attach(WDFDEVICE d, const WF_RADIO_PACKETS *packets)
{
    CHECK(!rig.locked && d == rig.device && !rig.packets && packets);
    ++rig.attaches;
    rig.packets = packets;
    if (rig.fault == LostAttach) rig.power.EvtDeviceSurpriseRemoval(d);
    return rig.fault == FailedAttach ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}

static void Detach(WDFDEVICE d)
{
    WF_QUEUE_PLAN plan;
    CHECK(!rig.locked && d == rig.device && rig.packets);
    CHECK(!rig.renewQueued && rig.renewFlushes > rig.detaches);
    CHECK(!rig.packets->open(d, sender, peer, 6, 20, &plan));
    ++rig.detaches;
    rig.packets = NULL;
}

#include "packet-transport-tests.h"
#include "receive-irq-tests.h"
#include "mixed-irq-tests.h"
#include "renewal-tests.h"
#include "scheduler-ring-tests.h"

// Traverse the packet entry points handed to the provider, with no direct
// calls to helpers on the happy path. Leave a TX outstanding for suspend.
static void Traffic(WDFDEVICE d, WF_PACKET_ID expected)
{
    const WF_RADIO_PACKETS *p = rig.packets;
    static const UCHAR station[96] = {3,0,0,0,2,0,0,0,2,0,0,0,0,0,0,0,2};
    WF_QUEUE_PLAN plan;
    WF_PACKET_ID epoch = p->open(d, sender, peer, 6, 20, &plan);
    CHECK(epoch == expected);
    if (ringCase) RingBegin(epoch);
    if (dataFault == DataMap) ++card.memory.stage.block[WfDataSlab0].logical;
    int bound = p->bind(d, epoch, station, sizeof(station), &plan);
    if (ringCase) {
        RingTest(d, bound);
        return;
    }
    if (dataFault == DataMap) {
        CHECK(!bound && WfOwner(d)->life.queue.phase == WfQueueOff);
        return;
    }
    CHECK(bound && (!!p->receive == (source.issue == ControlIssue)) && !p->submit == !!p->receive);
    UCHAR control[16] = {12,0,0,0,0x17,5,0,0,7,0,0,0,0xf0,0xff};
    control[6] = (UCHAR)epoch;
    WF_STREAM_CONTEXT origin = {epoch, ~0ULL, ~0ULL, {0}, 1, 0};
    WF_STREAM_WAKE wake;
    WF_PACKET_ID ticket, resolved;
    WF_PACKET packet;
    if (p->receive) {
        CHECK(p->receive(d, &origin, 1, &wake) == WfStreamEmpty);
        memcpy(CardPage(2), control, sizeof(control));
        CHECK(p->receive(d, &origin, 1, &wake) == WfStreamQueued);
    } else CHECK(p->submit(d, &origin, 1, control, sizeof(control), &wake) == WfStreamQueued);
    CHECK(p->next(d, epoch, &resolved, &packet) == WfStreamConfigured);
    if (irqCase) {
        if (renewCase) TestRenewal(d, epoch);
        else if (mixCase) MixTest(d, epoch);
        else RuntimeTest(d, epoch);
        return;
    }

    WF_RX_POST post;
    CHECK(p->postRx(d, epoch - 1, &ticket, &post) == WfPacketClosed);
    CHECK(p->postRx(d, epoch, &ticket, &post) == WfPacketPosted);
    origin.rxTicket = ticket;
    origin.cd[4] = post.bytes[0];
    origin.phyAccepted = 0;
    UCHAR wire[4096];
    size_t n = PacketFixture(wire, 8, 0, 0);
    memcpy(wire + 76, sender, 6);
    memcpy(wire + 82, peer, 6);
    if (p->receive) {
        if (!DataIncoming(d, &origin, wire, n)) return;
    } else CHECK(p->submit(d, &origin, 1, wire, n, &wake) == WfStreamQueued);
    CHECK(p->next(d, epoch, &resolved, &packet) == WfStreamData && resolved == ticket);
    CHECK(packet.length == n - 72 && !memcmp(packet.payload, wire + 72, packet.length));
    if (p->receive && !DataPressure(d, epoch)) return;
    memcpy(wire + 76, peer, 6);
    memcpy(wire + 82, sender, 6);
    WF_TX_PLAN tx;
    CHECK(p->tx(d, epoch, wire + 72, n - 72, 6, &ticket, &tx) == WfPacketData);
    CHECK(!memcmp(tx.bytes + WF_TX_PREFIX, wire + 72, n - 72));
    if (p->receive) DataOutgoing(d, epoch, ticket, &tx);
}

static WDFDEVICE PrepareRig(int fault)
{
    memset(&rig, 0, sizeof(rig));
    rig.fault = fault;
    rig.time = 50000;
    rig.resource.Type = CmResourceTypeInterrupt;
    DRIVER_OBJECT obj = {0};
    UNICODE_STRING path = {0};
    CHECK(DriverEntry(&obj, &path) == STATUS_SUCCESS && rig.add);
    CHECK(rig.add(NULL, (PWDFDEVICE_INIT)&rig) == STATUS_SUCCESS);
    WDFDEVICE d = rig.device;
    WDFCMRESLIST list = (WDFCMRESLIST)&rig.resource;
    if (threeVectors) {
        LabResources();
        CHECK(rig.power.EvtDevicePrepareHardware(d, (WDFCMRESLIST)rig.raw,
                                                  (WDFCMRESLIST)rig.translated) == STATUS_SUCCESS);
        CHECK(rig.vectors == WfLabVectors && WfOwner(d)->vectors.layout.entries == WfLabMessages);
    } else CHECK(rig.power.EvtDevicePrepareHardware(d, list, list) == STATUS_SUCCESS);
    return d;
}

static void ReleaseRig(WDFDEVICE d)
{
    WDFCMRESLIST list = rig.rawCount ? (WDFCMRESLIST)rig.translated : (WDFCMRESLIST)&rig.resource;
    CHECK(!bank.active);
    CHECK(rig.power.EvtDeviceReleaseHardware(d, list) == STATUS_SUCCESS);
    CHECK(!occupied && !rig.locked && !rig.packets && rig.attaches == rig.detaches);
    for (unsigned i = 0; i < rig.allocations; ++i) free(rig.pool[i]);
}

static void Run(int fault, unsigned cycles)
{
    WDFDEVICE d = PrepareRig(fault);
    WF_OWNER *o = WfOwner(d);
    if (mixCase == MixRestart) o->life.nextTx = 65535;
    for (unsigned i = 0; i < cycles; ++i) {
        rig.profile = i % WF_PNVM_SKUS;
        CHECK(rig.power.EvtDeviceD0Entry(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
        if (fault == ChangedPnvm) ((PUCHAR)source.pnvm)[17] ^= 1;
        NTSTATUS result = rig.power.EvtDeviceD0EntryPostInterruptsEnabled(d, WdfPowerDeviceD3);
        if (fault == ChangedPnvm) ((PUCHAR)source.pnvm)[17] ^= 1;
        CHECK(!o->wait.phase);
        for (size_t b = 0; b < sizeof(*o->scratch); ++b) CHECK(!((PUCHAR)o->scratch)[b]);
        if (fault == Normal) {
            CHECK(result == STATUS_SUCCESS && o->packetAccess && rig.packets);
            if (source.issue == ControlIssue) CHECK(mockPort.phase == WfPortDone);
            else CHECK(rig.reads == 1 + (rig.profile & 1u));
            Traffic(d, i + 1);
        } else {
            CHECK(!NT_SUCCESS(result) && !o->packetAccess && !rig.packets && rig.stops == 1);
            CHECK(rig.attaches == (unsigned)(fault == FailedAttach || fault == LostAttach));
            if (fault == Early || fault == WrongOwner) CHECK(rig.reads == WF_RADIO_PAGES);
            if (fault == StalePage || fault == SkippedPage) CHECK(rig.reads == 2);
            if (fault == LostIssue) CHECK(!rig.reads && result == STATUS_DEVICE_REMOVED);
            if (fault == BackwardClock || fault == LateChannel || fault == Timeout)
                CHECK(result == STATUS_IO_TIMEOUT);
            if (fault == ChangedPnvm) CHECK(result == STATUS_INVALID_IMAGE_HASH);
        }
        CHECK(rig.power.EvtDeviceD0ExitPreInterruptsDisabled(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
        if (renewRace) CheckRenewRace(d);
        if (ringCase) {
            CHECK(!o->scheduler.mapping && !o->scheduler.ring && !o->data.control.length);
            CHECK(rig.joined == (unsigned)(ringRace == RacePower) && !TestRenewJoin());
        }
        if (irqCase) {
            unsigned accesses = hw.reads + hw.writes;
            CHECK(!irqStub.runtime.active && !o->receiving);
            CHECK(rig.interrupts.EvtInterruptDisable(o->irq, d) == STATUS_SUCCESS);
            rig.interrupts.EvtInterruptWorkItem(o->irq, (WDFOBJECT)d); // after unmap
            CheckDeadline(o->packetTimer);
            CheckLag(o->lagTimer);
            CHECK(!FireInterrupt(0) && accesses == hw.reads + hw.writes && !rig.irqLock);
        }
        CHECK(!o->packetAccess && !o->life.pending && !rig.packets && rig.stops == i+1);
        CHECK(rig.power.EvtDeviceD0Exit(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
    }
    ReleaseRig(d);
}

static PUCHAR LoadFixture(const wchar_t *path, size_t size)
{
    FILE *file = NULL;
    CHECK(!_wfopen_s(&file, path, L"rb"));
    PUCHAR data = malloc(size);
    CHECK(data && fread(data, 1, size, file) == size && fgetc(file) == EOF && !ferror(file));
    CHECK(!fclose(file));
    return data;
}

#include "msix-tests.h"

int wmain(int argc, wchar_t **argv)
{
    CHECK(argc == 3);
    DRIVER_OBJECT obj = {0};
    UNICODE_STRING path = {0};
    CHECK(DriverEntry(&obj, &path) == STATUS_NOT_SUPPORTED && !rig.add);
    PUCHAR fw = LoadFixture(argv[1], WF_UCODE_SIZE);
    PUCHAR pnvm = LoadFixture(argv[2], WF_PNVM_SIZE);
    source = (WF_RADIO_SOURCE){fw,pnvm,WF_UCODE_SIZE,WF_PNVM_SIZE,Issue,ReadPage,Channels,Attach,Detach,NULL,NULL};
    WF_IMAGE info;
    CHECK(CheckSource(&source, &info) == STATUS_SUCCESS);
    CHECK(WfParsePnvm(pnvm, WF_PNVM_SIZE, &info, &profiles));
    for (unsigned i = 0; i < 2; ++i) {
        PUCHAR input = i ? pnvm : fw;
        input[48] ^= 1;
        CHECK(DriverEntry(&obj, &path) == STATUS_SUCCESS && rig.add);
        CHECK(rig.add(NULL, (PWDFDEVICE_INIT)&rig) == STATUS_INVALID_IMAGE_HASH && !rig.allocations);
        input[48] ^= 1;
    }
    for (int fault = Normal + 1; fault < End; ++fault) Run(fault, 1);
    Run(Normal, 64);
    source = *WfLifecycleControl();
    CHECK(DriverEntry(&obj, &path) == STATUS_NOT_SUPPORTED);
    CHECK(source.attach(NULL, NULL) == STATUS_NOT_SUPPORTED);
    source.image = fw;
    source.imageBytes = WF_UCODE_SIZE;
    source.pnvm = pnvm;
    source.pnvmBytes = WF_PNVM_SIZE;
    // Even supplying both images in this harness cannot enable packets.
    // Check the real attachment refusal and the resulting power unwind.
    Run(End, 1);
    source.attach = Attach;
    source.detach = Detach;
    Run(Normal, 4);
    for (dataFault = 1; dataFault < DataEnd; ++dataFault) Run(Normal, 1);
    printf("PASS: mapped packet queues, 4 profiles and %u injected faults. RAM only.\n", (unsigned)DataEnd-1);
    dataFault = 0;
    for (irqCase = 1; irqCase < IrqEnd; ++irqCase) Run(Normal, 1);
    printf("PASS: %u receive IRQ scenarios, 8200 frames and two ring wraps. RAM only.\n", (unsigned)IrqEnd-1);
    for (mixCase = 1; mixCase < MixEnd; ++mixCase) Run(Normal, mixCase == MixRestart ? 2 : 1);
    printf("PASS: %u mixed IRQ scenarios, 65536 sends and 16 ring wraps. RAM only.\n", (unsigned)MixEnd-1);
    mixCase = 0;
    TestMsix();
    source.renew = TestScheduler;
    for (renewCase = 1; renewCase < RenewEnd; ++renewCase)
        Run(Normal, renewCase == RenewSustained ? 2 : 1);
    printf("PASS: %u scheduler renewal scenarios, %u sustained sends. RAM only.\n",
           (unsigned)RenewEnd-1, RENEW_SENDS);
    printf("PASS: 65537 more sends after queue ID exhaustion and a fresh DMA lifetime. RAM only.\n");
    CHECK(renewMutations == 2688 && renewAlternatives == 20);
    printf("PASS: 2688 single-bit renewal changes, 20 valid alternate assignments. RAM only.\n");
    renewCase = RenewThread;
    for (renewRace = 1; renewRace < RaceEnd; ++renewRace)
        for (raceStep = 1; raceStep <= 2; ++raceStep)
            for (unsigned repeat = 0; repeat < 8; ++repeat) Run(Normal, 1);
    printf("PASS: %u threaded renewal races, both scheduler commands. RAM only.\n",
           ((unsigned)RaceEnd - 1) * 16);
    renewRace = 0;
    source.renew = NULL;
    renewCase = 0;
    source.runtime = &testRuntime;
    for (ringCase = 1; ringCase < RingEnd; ++ringCase) {
        Run(Normal, ringCase == RingSleep || ringCase == RingStaleStart ? 2 : 1);
    }
    printf("PASS: %u mapped scheduler cases, 61 control commands and 2031616 sends. RAM only.\n",
           (unsigned)RingEnd - 1);
    ringCase = RingRace;
    for (ringRace = 1; ringRace < RaceEnd; ++ringRace)
        for (unsigned repeat = 0; repeat < 8; ++repeat) Run(Normal, 1);
    printf("PASS: %u independent retirement races. RAM only.\n", ((unsigned)RaceEnd - 1) * 8);
    ringCase = ringRace = 0;
    source.runtime = NULL;
    irqCase = 0;
    for (card.fault = 1; card.fault < PortEnd; ++card.fault) Run(End, 1);
    printf("PASS: PCIe control transport, 4 profiles and %d injected faults. RAM only.\n", PortEnd-1);
    free(pnvm);
    free(fw);
    printf("PASS: integrated registration, %d startup faults and 64 RX/TX cycles. CPU only.\n", End-1);
    return 0;
}
