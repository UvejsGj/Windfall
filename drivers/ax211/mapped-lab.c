// SPDX-License-Identifier: GPL-2.0-only
// Optional, in-process file-transfer test only. The simulator link mutex
// serializes both endpoints. Model exactly one local Windows packet owner.
// Use the same WDF substitutes and callback registrations as the console tests.
#include "sim/mapped-lab.h"
#define wmain WfLabUnusedConsoleEntry
#include "radio-driver-tests.c"
#undef wmain

static volatile LONG labActive;
static PUCHAR labImage, labPnvm;
static int labRejected;

static PUCHAR LabFixture(const wchar_t *name, size_t size)
{
    wchar_t *path = NULL;
    size_t chars;
    CHECK(!_wdupenv_s(&path, &chars, name) && path && chars > 1);
    PUCHAR data = LoadFixture(path, size);
    free(path);
    return data;
}

static void LabReport(const char *event)
{
    // This serialized endpoint delivers one Q0 wake per confirmation,
    // inbound packet and scheduler reply after the polled initial ADD.
    // Real hardware may coalesce interrupts.
    CHECK(rig.vectors == WfLabVectors && !bank.pending && !bank.stopped);
    CHECK(!bank.delivered[LabFlow] && !bank.delivered[LabControl]);
    CHECK(bank.batches == bank.delivered[LabQ0] &&
          bank.batches == endpoint.published + endpoint.rx + 2ULL * endpoint.stopped);
    fprintf(stderr, "AX211 mapped %s tx=%llu rx=%u commands=%u retired=%u vectors=%u q0=%llu\n",
            event, endpoint.published, endpoint.rx, endpoint.submitted, endpoint.stopped,
            rig.vectors, bank.delivered[LabQ0]);
    fflush(stderr);
}

int WfLabOpen(const unsigned char local[6], const unsigned char remote[6],
              const unsigned char station[96])
{
    if (!memcmp(local, peer, 6)) {
        CHECK(!memcmp(remote, sender, 6));
        return 0;
    }
    CHECK(!memcmp(local, sender, 6) && !memcmp(remote, peer, 6));
    CHECK(!InterlockedCompareExchange(&labActive, 1, 0));
    labRejected = 0;
    source = *WfLifecycleControl();
    CHECK(source.attach(NULL, NULL) == STATUS_NOT_SUPPORTED && !source.runtime);
    source.image = labImage = LabFixture(L"WINDFALL_TEST_UCODE", WF_UCODE_SIZE);
    source.imageBytes = WF_UCODE_SIZE;
    source.pnvm = labPnvm = LabFixture(L"WINDFALL_TEST_PNVM", WF_PNVM_SIZE);
    source.pnvmBytes = WF_PNVM_SIZE;
    WF_IMAGE info;
    CHECK(CheckSource(&source, &info) == STATUS_SUCCESS);
    CHECK(WfParsePnvm(labPnvm, WF_PNVM_SIZE, &info, &profiles));
    source.attach = Attach;
    source.detach = Detach;
    source.runtime = &testRuntime;
    irqCase = IrqEnd;
    ringCase = RingFile;
    threeVectors = 1;
    WDFDEVICE d = PrepareRig(Normal);
    CHECK(rig.power.EvtDeviceD0Entry(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(rig.power.EvtDeviceD0EntryPostInterruptsEnabled(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(rig.packets && mockPort.phase == WfPortDone);
    WF_QUEUE_PLAN plan;
    WF_PACKET_ID epoch = rig.packets->open(d, sender, peer, 6, 20, &plan);
    CHECK(epoch && !WfOwner(d)->life.nextTx);
    RingBegin(epoch);
    CHECK(RingOpenResult(d, rig.packets->bind(d, epoch, station, 96, &plan)));
    LabReport("open");
    return 1;
}

void WfLabRequest(unsigned long long ticket, const unsigned char *mac, size_t length)
{
    CHECK(labActive && !labRejected && length >= 24 && length <= WF_MPDU_MAX && !rig.renewQueued);
    CHECK(ticket && !(ticket % 65536) && ticket == endpoint.published && ticket == endpoint.consumed);
    WF_PACKET_ID issued;
    WF_TX_PLAN plan;
    CHECK(rig.packets->tx(rig.device, endpoint.epoch, mac, length, 6, &issued, &plan) == WfPacketFull);
    CHECK(issued == ~0ULL && !fileTx.length && !WfDword(plan.bytes));
    CHECK(ticket == endpoint.published && rig.renewQueued);
}

int WfLabAllocate(unsigned long long ticket, unsigned index, const unsigned char *response, size_t bytes)
{
    CHECK(labActive && !labRejected && rig.renewQueued && ticket == endpoint.published);
    CHECK(bytes == sizeof(fileAllocation) && response[6] == index);
    WF_OWNER *o = WfOwner(rig.device);
    memcpy(fileAllocation, response, bytes);
    labRejected = response[8] == scheduler.queue;
    RingHandshake(o);
    memset(fileAllocation, 0, sizeof(fileAllocation));
    CHECK(ticket == endpoint.published && endpoint.stopped == ticket / 65536 && !rig.renewQueued);
    CHECK(!o->receiving == labRejected && !fileTx.length);
    LabReport(labRejected ? "rejected" : "renew");
    return !labRejected;
}

void WfLabSend(unsigned long long ticket, const unsigned char *mac, size_t length,
               unsigned char *command, size_t size)
{
    CHECK(labActive && !labRejected && length >= 24 && length <= WF_MPDU_MAX && size == sizeof(fileTx.bytes));
    CHECK(ticket == endpoint.published && ticket == endpoint.consumed && !fileTx.length && !rig.renewQueued);
    WDFDEVICE d = rig.device;
    WF_PACKET_ID epoch = endpoint.epoch, issued;
    WF_TX_PLAN plan;
    WF_PACKET_KIND kind = rig.packets->tx(d, epoch, mac, length, 6, &issued, &plan);
    CHECK(kind == (mac[0] == 208 ? WfPacketAction : WfPacketData));
    CHECK(issued == ticket && endpoint.published == ticket + 1);
    CHECK(fileTx.length == 32 + length + (mac[0] == 136 ? 2 : 0));
    CHECK(!memcmp(fileTx.bytes, plan.bytes, fileTx.length));
    // Both paths saw the same queue assignment. Include queue and index.
    CHECK(!memcmp(command, fileTx.bytes, fileTx.length));
    memcpy(command, fileTx.bytes, fileTx.length);
    memset(&fileTx, 0, sizeof(fileTx));
    RenewalReply(RingBlank(), (unsigned)ticket, 1);
    ++endpoint.consumed;
    MixService();
    MixResult(epoch, WfStreamSent, ticket);
    CHECK(WfOwner(d)->scheduler.confirmed == endpoint.consumed);
}

void WfLabReceive(unsigned long long ticket, unsigned char *record, size_t bytes)
{
    CHECK(labActive && !labRejected && ticket == endpoint.rx && bytes >= 100 && bytes <= WF_RX_PAGE);
    WF_PACKET packet;
    WF_PACKET_ID resolved;
    unsigned header = record[72] == 136 ? 26u : 24u;
    unsigned pad = header == 26 ? 2u : 0u;
    CHECK(bytes >= 72u + header + pad + 4u && bytes <= 72u + WF_MPDU_MAX + pad + 4u);
    memcpy(RingBlank(), record, bytes);
    MixService();
    WF_STREAM_RESULT result = rig.packets->next(rig.device, endpoint.epoch, &resolved, &packet);
    CHECK(result == (record[72] == 208 ? WfStreamAction : WfStreamData));
    CHECK(resolved == ticket && packet.length == bytes - 72u - pad - 4u);
    CHECK(packet.channel == record[50] && packet.deviceTime == WfDword(record + 52));
    CHECK(packet.rssiDbm == -(int)record[48] && !packet.rateFlags);
    CHECK(!memcmp(packet.payload, record + 72, header));
    CHECK(!memcmp(packet.payload + header, record + 72 + header + pad, packet.length - header));
    // Use the Windows delivery as the source of the peer frame in the
    // portable decoder, retaining the descriptor, QoS gap and synthetic FCS.
    memcpy(record + 72, packet.payload, header);
    memcpy(record + 72 + header + pad, packet.payload + header, packet.length - header);
    if (!(++endpoint.rx % 65536)) LabReport("receive");
}

void WfLabClose(void)
{
    CHECK(labActive && endpoint.published == endpoint.consumed && !fileTx.length);
    WDFDEVICE d = rig.device;
    WF_OWNER *o = WfOwner(d);
    CHECK(!rig.renewQueued && !o->life.pending && !o->receiving == labRejected && !hw.failed);
    CHECK(o->scheduler.confirmed == endpoint.published && endpoint.notifications == endpoint.published);
    CHECK(endpoint.submitted == 1 + 2 * endpoint.stopped);
    MixResult(endpoint.epoch, labRejected ? WfStreamClosed : WfStreamEmpty, ~0ULL);
    CHECK(rig.power.EvtDeviceD0ExitPreInterruptsDisabled(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
    CHECK(!o->scheduler.mapping && !o->receiving && !o->packetAccess && !rig.packets);
    CHECK(rig.interrupts.EvtInterruptDisable(o->irq, d) == STATUS_SUCCESS);
    CHECK(rig.power.EvtDeviceD0Exit(d, WdfPowerDeviceD3) == STATUS_SUCCESS);
    ReleaseRig(d);
    memset(&source, 0, sizeof(source));
    free(labImage);
    free(labPnvm);
    labImage = labPnvm = NULL;
    LabReport("close");
    CHECK(InterlockedExchange(&labActive, 0) == 1);
}
