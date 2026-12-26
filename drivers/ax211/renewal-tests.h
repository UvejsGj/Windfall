// Independent in-memory scheduler. Exercise the real registered worker
// and control callback without enabling the link target or touching a NIC.
#define RENEW_SENDS (3u * 65536u + 32u)
enum {
    RenewSustained = 1, RenewBacklog, RenewBusy, RenewStopQueued, RenewWithRx,
    RenewDeferred, RenewRemoveFailed, RenewRemovePending, RenewRemoveLate,
    RenewNotStopped, RenewNotFenced, RenewOldProducer, RenewOldConsumer,
    RenewBadBoundary, RenewBadOwner, RenewBadEpoch, RenewBadOperation,
    RenewAddFailed, RenewAddLate, RenewAddShort, RenewAddIndex, RenewAddFlags,
    RenewAddBody, RenewRepeatId, RenewPriorId, RenewQueueZero, RenewQueueHigh,
    RenewRevoke, RenewRemoveGone, RenewAddGone, RenewFatal, RenewLateWorker,
    RenewClockRollback, RenewMap, RenewTicket, RenewDirty, RenewStaged,
    RenewChanged, RenewWrongPosition, RenewExhausted, RenewEnd
};
static unsigned renewCase;
static struct {
    WF_PACKET_ID boundary, epoch, scheduler;
    unsigned calls, queue, initial, serial, replacements, stopped;
} scheduler;

static void RenewalTx(WF_PACKET_ID epoch, WF_PACKET_ID issue)
{
    UCHAR wire[4096];
    CHECK(PacketFixture(wire, 8, 0, 0) == 156);
    memcpy(wire + 76, peer, 6);
    memcpy(wire + 82, sender, 6);
    WF_TX_PLAN tx;
    WF_PACKET_ID ticket;
    CHECK(!scheduler.stopped);
    CHECK(rig.packets->tx(rig.device, epoch, wire + 72, 84, 6, &ticket, &tx) == WfPacketData);
    CHECK(ticket == issue && tx.bytes[3] == scheduler.queue);
    CHECK(tx.bytes[2] == (UCHAR)(scheduler.initial + issue));
    CHECK(!memcmp(tx.bytes + WF_TX_PREFIX, wire + 72, 84));
}

static void RenewalReply(UCHAR *r, unsigned issue, UCHAR status)
{
    MixReply(r, issue + scheduler.initial - 0xfff0u, status);
    r[7] = r[44] = r[51] = (UCHAR)scheduler.queue;
}

static NTSTATUS TestScheduler(WDFDEVICE d, const WF_RENEW_COMMAND *cmd,
                              ULONGLONG deadline, WF_RENEW_REPLY *out)
{
    const WF_RENEW_ID *id = &cmd->owner;
    CHECK(d == rig.device && rig.packets && !rig.locked && !rig.irqLock && !rig.inIsr);
    CHECK(deadline > rig.time && deadline - rig.time <= 50000000ULL);
    CHECK(id->scheduler && id->epoch == scheduler.epoch && id->boundary == scheduler.boundary);
    if (!scheduler.scheduler) scheduler.scheduler = id->scheduler;
    CHECK(id->scheduler == scheduler.scheduler && id->previous == scheduler.queue);
    CHECK(id->position == scheduler.initial && id->index == (++scheduler.serial & 255u));
    UCHAR expected[] = {0x17,5,(UCHAR)id->index,0,36,0,0,3};
    CHECK(!memcmp(expected, cmd->header, sizeof(expected)));
    ++scheduler.calls;
    out->owner = *id;
    // Re-entry must report temporary backpressure without an extra work
    // item, and without claiming the frame or changing the clock.
    MixTx(id->epoch, WfPacketFull, id->boundary);
    CHECK(!rig.renewQueued);
    if (!scheduler.stopped) {
        UCHAR remove[36] = {1,0,0,0,8};
        CHECK(id->operation == WfRenewRemove && !memcmp(cmd->body, remove, 36));
        if (renewCase == RenewRemoveFailed) return STATUS_UNSUCCESSFUL;
        if (renewCase == RenewRemovePending) return STATUS_PENDING;
        if (renewCase == RenewRemoveLate) rig.time = deadline;
        if (renewCase == RenewClockRollback) rig.time = 0;
        if (renewCase == RenewRemoveGone) rig.power.EvtDeviceSurpriseRemoval(d);
        if (renewCase == RenewRevoke) CHECK(rig.packets->revoke(d, id->epoch));
        if (renewCase == RenewFatal) RuntimeSignal(WF_CAUSE_FATAL);
        if (renewCase == RenewWithRx) {
            InjectRx(0);
            MixService();
        }
        if (renewCase == RenewChanged) WfOwner(d)->data.tables[10] = 1;
        if (renewCase == RenewAddLate) rig.time = deadline - 10000ULL;
        out->producer = out->consumer = scheduler.boundary;
        out->stopped = out->fenced = 1;
        if (renewCase == RenewNotStopped) out->stopped = 0;
        if (renewCase == RenewNotFenced) out->fenced = 0;
        if (renewCase == RenewOldProducer) out->producer -= 65536;
        if (renewCase == RenewOldConsumer) --out->consumer;
        if (renewCase == RenewBadOwner) --out->owner.scheduler;
        if (renewCase == RenewBadBoundary) out->owner.boundary -= 65536;
        if (renewCase == RenewBadEpoch) --out->owner.epoch;
        if (renewCase == RenewBadOperation) out->owner.operation = WfRenewAdd;
        scheduler.stopped = 1;
    } else {
        UCHAR add[36] = {0};
        add[4] = 8;
        add[16] = 4;
        WfStore64(add + 20, 0x10400000ULL);
        WfStore64(add + 28, 0x10401000ULL);
        CHECK(id->operation == WfRenewAdd && !memcmp(cmd->body, add, 36));
        if (renewCase == RenewAddFailed) return STATUS_DEVICE_PROTOCOL_ERROR;
        if (renewCase == RenewAddLate) rig.time = deadline;
        if (renewCase == RenewAddGone) rig.power.EvtDeviceSurpriseRemoval(d);
        if (renewCase == RenewWithRx) {
            InjectRx(1);
            MixService();
        }
        // First renewal deliberately reuses the old write pointer.
        // Later ones change it to expose any dependency on the old base.
        scheduler.initial = scheduler.replacements ? 0x1234u + scheduler.replacements : 0xfff0u;
        ++scheduler.queue;
        out->bytes = 16;
        UCHAR *r = out->response;
        CardRecord(r, 8, 0x17, 5, (UCHAR)id->index, 0);
        r[8] = (UCHAR)scheduler.queue;
        WfStore32(r + 12, scheduler.initial);
        if (renewCase == RenewAddShort) --out->bytes;
        if (renewCase == RenewAddIndex) --r[6];
        if (renewCase == RenewAddFlags) r[7] = 128;
        if (renewCase == RenewAddBody) r[10] = 1;
        if (renewCase == RenewRepeatId) r[8] = (UCHAR)id->previous;
        if (renewCase == RenewPriorId) r[8] = 4;
        if (renewCase == RenewQueueZero) r[8] = 0;
        if (renewCase == RenewQueueHigh) r[8] = 32;
        scheduler.stopped = 0;
        scheduler.boundary += 65536;
        ++scheduler.replacements;
    }
    return STATUS_SUCCESS;
}

static void RenewalSwitch(WF_PACKET_ID epoch, unsigned boundary)
{
    WF_OWNER *o = WfOwner(rig.device);
    unsigned old = scheduler.queue;
    CHECK(o->life.nextTx == boundary && !o->life.pending);
    MixTx(epoch, WfPacketFull, boundary);
    CHECK(rig.renewQueued && o->renewPending && o->life.queue.waiting);
    MixTx(epoch, WfPacketFull, boundary);
    RunRenewWorker();
    CHECK(!o->life.queue.waiting && !o->life.queue.renewing && o->receiving);
    CHECK(o->life.queue.id != old && o->life.queue.id == scheduler.queue);
    CHECK(o->life.nextTx == boundary && o->life.queue.first == boundary);
}

static void RenewalSustained(WF_PACKET_ID epoch)
{
    // Hold a full batch of original outcomes across each switch. The
    // first command on the new queue can use the exact same slot.
    WF_OWNER *o = WfOwner(rig.device);
    for (unsigned i = 0; i < RENEW_SENDS; i += 32) {
        if (i && !(i % 65536)) RenewalSwitch(epoch, i);
        for (unsigned j = 0; j < 32; ++j) RenewalTx(epoch, i + j);
        if (i && !(i % 65536)) {
            for (unsigned j = 0; j < 32; ++j) MixResult(epoch, WfStreamSent, i - 32 + j);
            CHECK(o->life.pending == 32);
        }
        UCHAR *page = InjectRx(i / 32);
        unsigned offset = 192;
        if (i && !(i % 65536)) {
            MixReply(page + offset, 0, 0x81); // delayed original queue
            offset += 64;
        }
        for (unsigned j = 0; j < 32; ++j)
            RenewalReply(page + offset + j * 64, i + j, 1);
        MixService();
        RuntimePacket(epoch, i / 32);
        if (i && !(i % 65536)) MixResult(epoch, WfStreamIgnored, ~0ULL);
        CHECK(!o->life.pending && o->data.firstTx == i + 32);
        if ((i + 32) % 65536)
            for (unsigned j = 0; j < 32; ++j) MixResult(epoch, WfStreamSent, i + j);
    }
    CHECK(scheduler.calls == 6 && scheduler.replacements == 3 && !o->life.stream->count);
    CHECK(o->life.nextTx == RENEW_SENDS && hw.injected == RENEW_SENDS / 32);
}

static void TestRenewal(WDFDEVICE d, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(d);
    WF_PACKET_PORT *p = &o->data;
    const WF_RADIO_PACKETS *ops = rig.packets;
    SetupRuntime();
    memset(&scheduler, 0, sizeof(scheduler));
    scheduler.boundary = 65536;
    scheduler.epoch = scheduler.serial = (unsigned)epoch;
    scheduler.queue = 7;
    scheduler.initial = 0xfff0;
    CHECK(ops->startDuplex(d, epoch) && p->scheduler && p->queueMask == 128);
    if (renewCase == RenewSustained) {
        RenewalSustained(epoch);
        return;
    }
    // All remaining cases start one command before the boundary,
    // instead of replaying the entire prefix for each injected fault.
    o->life.nextTx = p->firstTx = p->endTx = 65535;
    RenewalTx(epoch, 65535);
    MixTx(epoch, WfPacketFull, 65536);
    CHECK(!rig.renewQueued && o->life.pending == 1);
    if (renewCase == RenewBusy) {
        rig.time += 50000000;
        CheckDeadline(o->packetTimer);
        CHECK(ops->expired(d, epoch) && !o->receiving && !scheduler.calls);
        return;
    }
    MixPage(65535, 1);
    MixService();
    CHECK(!o->life.pending && o->life.stream->count == 1);
    if (renewCase != RenewWithRx) MixResult(epoch, WfStreamSent, 65535);
    if (renewCase == RenewBacklog || renewCase == RenewDeferred) {
        if (renewCase == RenewDeferred) {
            MixFill();
            InjectRx(128);
            MixService();
            CHECK(o->pressure && p->held);
        } else InjectRx(0);
        MixTx(epoch, WfPacketFull, 65536);
        CHECK(!rig.renewQueued && !o->life.queue.renewing);
        if (renewCase == RenewDeferred) {
            RuntimePacket(epoch, 0);
            RuntimeDrain();
        } else MixService();
        RenewalSwitch(epoch, 65536);
        if (renewCase == RenewDeferred) {
            for (unsigned i = 1; i <= 128; ++i) RuntimePacket(epoch, i);
        } else RuntimePacket(epoch, 0);
        return;
    }
    if (renewCase == RenewExhausted) {
        p->queueMask = 0xfffffffeu;
        MixTx(epoch, WfPacketClosed, 65536);
        CHECK(!rig.renewQueued && !scheduler.calls && o->receiving);
        InjectRx(0);
        MixService();
        RuntimePacket(epoch, 0);
        return;
    }
    if (renewCase == RenewPriorId) p->queueMask |= 1u << 4;
    if (renewCase == RenewTicket) p->ticket[122] = 3;
    if (renewCase == RenewDirty) p->tables[WF_DATA_TABLE_BYTES - 1] = 0x11;
    if (renewCase == RenewStaged) ++p->staged;
    if (renewCase == RenewMap) p->add[24] ^= 1;
    int immediate = renewCase == RenewTicket || renewCase == RenewDirty || renewCase == RenewStaged;
    MixTx(epoch, immediate ? WfPacketClosed : WfPacketFull, 65536);
    if (!immediate) {
        CHECK(rig.renewQueued && o->life.queue.renewing);
        if (renewCase == RenewStopQueued) return;
        if (renewCase == RenewLateWorker) rig.time += 50000000;
        if (renewCase == RenewWrongPosition) ++p->staged;
        RunRenewWorker();
    }
    if (renewCase == RenewWithRx) {
        CHECK(o->receiving && scheduler.replacements == 1);
        RenewalTx(epoch, 65536);
        MixResult(epoch, WfStreamSent, 65535);
        RuntimePacket(epoch, 0);
        RuntimePacket(epoch, 1);
        UCHAR *page = MixPage(0, 1);
        RenewalReply(page + 64, 0, 0x82);
        MixService();
        MixResult(epoch, WfStreamIgnored, ~0ULL);
        MixResult(epoch, WfStreamDropped, 65536);
        return;
    }
    CHECK(!o->receiving && !o->life.queue.phase && !ops->expired(d, epoch));
    CHECK(!rig.renewQueued && !o->renewPending && !o->watch.epoch);
    CHECK(o->life.nextTx == 65536 && p->firstTx == 65536 && p->endTx == 65536);
    if (immediate || renewCase == RenewLateWorker || renewCase == RenewMap ||
        renewCase == RenewWrongPosition) CHECK(!scheduler.calls);
    if (renewCase == RenewChanged) CHECK(p->tables[10] && scheduler.calls == 1);
    if (renewCase == RenewDirty) CHECK(p->tables[WF_DATA_TABLE_BYTES - 1] == 0x11);
    MixTx(epoch, WfPacketClosed, 65536);
    MixResult(epoch, WfStreamClosed, ~0ULL);
}
