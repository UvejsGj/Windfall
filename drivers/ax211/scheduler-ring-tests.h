// Independent endpoint for the WDK callback harness. Only this console
// executable publishes scheduler commands. No register access or adapter.
enum {
    RingLap = 1, RingMixed, RingPressure, RingBacklog, RingSleep, RingOpenDirty,
    RingOpenPublish, RingOpenSlot, RingOpenHeader, RingOpenDuplicate, RingOpenAck,
    RingOpenLate, RingOpenMutation, RingOpenDenied, RingRemovePublish, RingRemovePending,
    RingRemoveSlot, RingRemoveDuplicate, RingRemoveBody, RingRemoveMissing,
    RingRemoveFlags, RingRemoveSuffix, RingRemoveChanged, RingRemoveOld,
    RingRemoveReplayed, RingBadPtr, RingBadStage, RingDirtyTail, RingFenceRefused,
    RingFenceOld, RingFenceSlot, RingFenceOwner, RingFenceProducer, RingFenceConsumer,
    RingFenceLive, RingFenceMissing, RingFenceRepeated, RingFenceGone, RingFenceDeadline,
    RingAddPublish, RingAddMissing, RingAddLate, RingAddDuplicate, RingAddReused,
    RingAddInvalid, RingAddShort, RingAddFlags, RingAddChanged, RingAddSlot,
    RingHeldChanged, RingEnd, RingRace
};
static unsigned ringCase, ringRace;
static struct {
    WF_PACKET_ID epoch, token, published, consumed, expires;
    unsigned submitted, stopped, rx;
    UCHAR image[WF_COMMAND_ALLOC];
} endpoint;

static UCHAR *RingMemory(void)
{
    return card.memory.stage.block[WfCommands].handle;
}

static NTSTATUS TestPublish(WDFDEVICE d, unsigned next, ULONGLONG deadline)
{
    CHECK(d == rig.device && rig.locked && !rig.irqLock && !rig.inIsr);
    CHECK(next == 5 + endpoint.submitted && next <= 65 && deadline > rig.time);
    CHECK(!WfPortAllowsWrite(&mockPort, WfCommandPointer, next));
    unsigned slot = next - 1;
    unsigned i = endpoint.submitted++;
    int remove = i & 1;
    if (remove) endpoint.expires = deadline;
    else if (i) CHECK(endpoint.expires == deadline && endpoint.stopped == i / 2);
    // Compare every byte, including previous commands and untouched gaps.
    // Use the fixed transport contract, never the driver's command copy.
    unsigned a = 32768 + 512 + 32 * i;
    unsigned b = 32768 + 2560 + 24 * i;
    UCHAR *tfd = endpoint.image + slot * 256u;
    WF_U64 address = card.memory.stage.block[WfCommands].logical;
    WfStore16(tfd, 2);
    WfStore16(tfd + 2, 20);
    WfStore64(tfd + 4, address + a);
    WfStore16(tfd + 12, 24);
    WfStore64(tfd + 14, address + b);
    UCHAR head[] = {0x17,5,(UCHAR)slot,0,36,0,0,3,(UCHAR)remove,0,0,0,8};
    memcpy(endpoint.image + a, head, sizeof(head));
    if (!remove) {
        endpoint.image[b + 4] = 4;
        WfStore64(endpoint.image + b + 8, 0x10400000ULL);
        WfStore64(endpoint.image + b + 16, 0x10401000ULL);
    }
    CHECK(!memcmp(endpoint.image, RingMemory(), sizeof(endpoint.image)));
    if ((!i && ringCase == RingOpenPublish) || (remove && ringCase == RingRemovePublish) ||
        (i == 2 && ringCase == RingAddPublish)) return STATUS_UNSUCCESSFUL;
    if (remove && ringCase == RingRemovePending) return STATUS_PENDING;
    return STATUS_SUCCESS;
}

static NTSTATUS TestRetirement(WDFDEVICE d, const WF_RENEW_ID *owner, ULONGLONG deadline,
                               WF_SCHED_FENCE *out)
{
    CHECK(d == rig.device && !rig.locked && !rig.irqLock && !rig.inIsr);
    CHECK(rig.time < deadline && deadline == endpoint.expires);
    CHECK(endpoint.submitted == 2 * (endpoint.stopped + 1));
    if (!endpoint.token) endpoint.token = owner->scheduler;
    CHECK(owner->epoch == endpoint.epoch && owner->scheduler == endpoint.token);
    CHECK(owner->operation == 1 && owner->previous == scheduler.queue);
    CHECK(owner->boundary == endpoint.published && owner->position == scheduler.initial);
    CHECK(owner->index == (UCHAR)(endpoint.epoch + 2 * endpoint.stopped + 1));
    ++endpoint.stopped;
    out->mapping = mockPort.request;
    out->serial = endpoint.stopped;
    out->slot = 3 + endpoint.submitted;
    out->owner = *owner;
    out->producer = endpoint.published;
    out->consumer = endpoint.consumed;
    out->stopped = 1;
    if (ringCase == RingFenceRefused) return STATUS_NOT_SUPPORTED;
    if (ringCase == RingFenceOld) --out->mapping;
    if (ringCase == RingFenceSlot) --out->slot;
    if (ringCase == RingFenceOwner) --out->owner.scheduler;
    if (ringCase == RingFenceProducer) out->producer -= 65536;
    if (ringCase == RingFenceConsumer) --out->consumer;
    if (ringCase == RingFenceLive) out->stopped = 0;
    if (ringCase == RingFenceMissing) out->serial = 0;
    if (ringCase == RingFenceRepeated) out->serial = 1;
    if (ringCase == RingFenceGone) rig.power.EvtDeviceSurpriseRemoval(d);
    if (ringCase == RingFenceDeadline) rig.time = deadline;
    if (ringCase == RingRace) TestRenewPause();
    return STATUS_SUCCESS;
}

static const WF_SCHED_IO testRuntime = {TestPublish, TestRetirement};

static void RingBegin(WF_PACKET_ID epoch)
{
    memset(&endpoint, 0, sizeof(endpoint));
    endpoint.epoch = epoch;
    memcpy(endpoint.image, RingMemory(), sizeof(endpoint.image));
    if (ringCase == RingOpenDirty) RingMemory()[32768 + 512] = 1;
    memset(&scheduler, 0, sizeof(scheduler));
    scheduler.queue = 7;
    scheduler.initial = 0xfff0;
}

static void RingClosed(WF_OWNER *o)
{
    CHECK(!o->receiving && !o->life.queue.phase && !o->watch.epoch);
    CHECK(!rig.packets->expired(o->device, endpoint.epoch));
    MixTx(endpoint.epoch, WfPacketClosed, endpoint.published);
    MixResult(endpoint.epoch, WfStreamClosed, ~0ULL);
}

// The initial ADD has a physical slot distinct from the epoch index.
// The real packet stream must configure only the normalized, frozen result.
static int RingOpenResult(WDFDEVICE d, int bound)
{
    WF_OWNER *o = WfOwner(d);
    WF_PACKET_ID epoch = endpoint.epoch;
    WF_STREAM_CONTEXT origin = {epoch, ~0ULL, ~0ULL, {0}, 1, 0};
    WF_STREAM_WAKE wake;
    if (ringCase == RingOpenDirty || ringCase == RingOpenPublish) {
        CHECK(!bound && endpoint.submitted == (unsigned)(ringCase == RingOpenPublish));
        RingClosed(o);
        return 0;
    }
    CHECK(bound && endpoint.submitted == 1);
    CHECK(rig.packets->receive(d, &origin, 1, &wake) == WfStreamEmpty);
    UCHAR *p = CardPage(2);
    CardRecord(p, 8, 0x17, 5, 4, 0);
    p[8] = 7;
    WfStore32(p + 12, 0xfff0);
    if (ringCase == RingOpenSlot) p[6] = (UCHAR)epoch;
    if (ringCase == RingOpenHeader) p[3] = 128;
    if (ringCase == RingOpenDuplicate) memcpy(p + 64, p, 16);
    if (ringCase == RingOpenAck) p[0] = 4;
    if (ringCase == RingOpenLate) rig.time += 50000000;
    if (ringCase == RingOpenMutation) RingMemory()[1024] = 0;
    if (ringCase == RingOpenDenied) origin.phyAccepted = 0;
    WF_STREAM_RESULT result = rig.packets->receive(d, &origin, 1, &wake);
    if (ringCase >= RingOpenSlot && ringCase <= RingOpenDenied) {
        CHECK(result == WfStreamClosed);
        RingClosed(o);
        return 0;
    }
    CHECK(result == WfStreamQueued);
    CHECK(rig.packets->receive(d, &origin, 1, &wake) == WfStreamClosed);
    MixResult(epoch, WfStreamConfigured, ~0ULL);
    MixTx(epoch, WfPacketClosed, 0);
    SetupRuntime();
    CHECK(!rig.packets->startRx(d, epoch) && rig.packets->startDuplex(d, epoch));
    CHECK(o->data.queueMask == 128 && o->data.scheduler && o->receiving);
    return 1;
}

static void RingReply(UCHAR *r, unsigned slot, unsigned id, unsigned pos)
{
    CardRecord(r, id ? 8 : 0, 0x17, 5, (UCHAR)slot, 0);
    if (id) {
        r[8] = (UCHAR)id;
        WfStore32(r + 12, pos);
    }
}

static UCHAR *RingBlank(void)
{
    UCHAR *p = InjectRx(0);
    memset(p, 0, 156);
    return p;
}

// Only the long test walks all sends. Fault injection skips the prefix
// and completes the last TX using the actual mapped receive path.
static void RingSpan(WF_OWNER *o)
{
    unsigned stop = (unsigned)endpoint.published + 65536;
    unsigned batch = ringCase == RingLap ? 32 : 1;
    if (ringCase != RingLap) {
        endpoint.published = endpoint.consumed = stop - 1;
        o->life.nextTx = o->data.firstTx = o->data.endTx = stop - 1;
        o->data.staged = (scheduler.initial - 1u) & 65535u;
    }
    while (endpoint.published < stop) {
        for (unsigned j = 0; j < batch; ++j) {
            unsigned ticket = (unsigned)endpoint.published;
            RenewalTx(endpoint.epoch, ticket);
            unsigned slot = (scheduler.initial + ticket) % 128u;
            UCHAR *cmd = WfDataBytes(&o->data, slot);
            CHECK(cmd[2] == (UCHAR)(scheduler.initial + ticket) && cmd[3] == scheduler.queue);
            ++endpoint.published;
        }
        UCHAR *p = RingBlank();
        WF_PACKET_ID first = endpoint.consumed;
        for (unsigned j = 0; j < batch; ++j)
            RenewalReply(p + j * 64, (unsigned)endpoint.consumed++, 1);
        MixService();
        for (unsigned j = 0; j < batch; ++j) MixResult(endpoint.epoch, WfStreamSent, first + j);
    }
    CHECK(!o->life.pending && o->life.nextTx == stop);
}

static void RingRaceDuringStop(WF_OWNER *o)
{
    TestRenewLaunch(RunRenewWorker);
    CHECK(o->scheduler.retiring && !rig.locked && endpoint.submitted == 2);
    MixTx(endpoint.epoch, WfPacketFull, endpoint.published);
    switch (ringRace) {
    case RacePower: return; // D0 exit joins the blocked worker
    case RaceExpire: rig.time = endpoint.expires; CheckDeadline(o->packetTimer); break;
    case RaceWithdraw: CHECK(rig.packets->revoke(o->device, endpoint.epoch)); break;
    case RaceRemove: rig.power.EvtDeviceSurpriseRemoval(o->device); break;
    case RaceFatal: RuntimeSignal(WF_CAUSE_FATAL); break;
    case RaceStale:
        RingReply(RingBlank(), 5, 0, 0);
        MixService();
        break;
    case RaceReceive:
        InjectRx(0);
        MixService();
        RuntimePacket(endpoint.epoch, 0);
        break;
    case RacePressure:
        MixFill();
        InjectRx(128);
        MixService();
        CHECK(o->pressure && o->data.held);
        break;
    default: CHECK(0);
    }
    CHECK(!rig.renewQueued && TestRenewJoin());
}

static void RingHandshake(WF_OWNER *o)
{
    WF_PACKET_ID epoch = endpoint.epoch;
    unsigned before = endpoint.submitted;
    unsigned slot = before + 4;
    unsigned newId = 1 + (scheduler.queue + 10) % 31u;
    unsigned pos = (0xfff0u + 997u * (endpoint.stopped + 1)) & 65535u;
    MixTx(epoch, WfPacketFull, endpoint.published);
    CHECK(rig.renewQueued);
    if (ringCase == RingBadPtr) ++o->scheduler.next;
    if (ringCase == RingBadStage) ++mockPort.request;
    if (ringCase == RingDirtyTail) RingMemory()[32768 + 2560 + 24] = 1;
    if (ringCase == RingBacklog) {
        InjectRx(0);
        RunRenewWorker();
        CHECK(endpoint.submitted == before && !rig.renewQueued);
        MixService();
        RuntimePacket(epoch, 0);
    }
    RunRenewWorker();
    if (ringCase == RingBadPtr || ringCase == RingBadStage || ringCase == RingDirtyTail) {
        CHECK(endpoint.submitted == before);
        RingClosed(o);
        return;
    }
    CHECK(endpoint.submitted == before + 1);
    if (ringCase == RingRemoveMissing) {
        rig.time = endpoint.expires;
        CheckDeadline(o->packetTimer);
    }
    if (ringCase == RingRemovePublish || ringCase == RingRemovePending ||
        ringCase == RingRemoveMissing) {
        RingClosed(o);
        return;
    }
    CHECK(o->life.queue.renewing == WfRenewRemove && !rig.renewQueued);
    if (ringCase == RingSleep) return;
    UCHAR *p;
    if (ringCase == RingMixed || ringCase == RingLap) {
        // Keep a receive record on each side of the solicited completion.
        p = InjectRx(endpoint.rx);
        memcpy(p + 256, p, 156);
        WfStore32(p + 256 + 52, endpoint.rx + 1);
        p += 192;
    } else if (ringCase == RingPressure || ringCase == RingHeldChanged) {
        MixFill();
        p = InjectRx(128) + 192;
    } else p = RingBlank();
    RingReply(p, slot, 0, 0);
    if (ringCase == RingRemoveSlot) ++p[6];
    if (ringCase == RingRemoveOld) --p[6];
    if (ringCase == RingRemoveDuplicate) memcpy(p + 64, p, 8);
    if (ringCase == RingRemoveBody) p[0] = 12;
    if (ringCase == RingRemoveFlags) p[7] = 128;
    if (ringCase == RingRemoveSuffix) p[4095] = 1;
    if (ringCase == RingRemoveChanged) RingMemory()[slot * 256 + 70] = 1;
    MixService();
    if (ringCase == RingPressure || ringCase == RingHeldChanged) {
        CHECK(o->pressure && !rig.renewQueued && !o->data.control.ready);
        if (ringCase == RingHeldChanged) --p[6];
        RuntimePacket(epoch, 0);
        RuntimeDrain();
        if (ringCase == RingPressure)
            for (unsigned i = 1; i <= 128; ++i) RuntimePacket(epoch, i);
    }
    if (ringCase == RingRemoveReplayed) {
        RingReply(RingBlank(), slot, 0, 0);
        MixService();
    }
    if (ringCase == RingRace) {
        RingRaceDuringStop(o);
        if (ringRace == RacePower) return;
        if (ringRace == RacePressure) {
            CHECK(endpoint.submitted == before + 1 && endpoint.stopped == 1);
            RuntimePacket(epoch, 0);
            RuntimeDrain();
            for (unsigned i = 1; i <= 128; ++i) RuntimePacket(epoch, i);
        }
    }
    if (rig.renewQueued) RunRenewWorker();
    if ((ringCase >= RingRemoveSlot && ringCase <= RingRemoveReplayed) ||
        (ringCase >= RingFenceRefused && ringCase <= RingFenceDeadline &&
         (ringCase != RingFenceRepeated || before > 1)) ||
        ringCase == RingHeldChanged || (ringCase == RingRace && ringRace < RacePressure)) {
        CHECK(endpoint.submitted == before + 1);
        RingClosed(o);
        return;
    }
    CHECK(endpoint.submitted == before + 2 && endpoint.stopped == (before + 1) / 2);
    if (ringCase == RingAddMissing) {
        rig.time = endpoint.expires;
        CheckDeadline(o->packetTimer);
    }
    if (ringCase == RingAddPublish || ringCase == RingAddMissing) {
        RingClosed(o);
        return;
    }
    CHECK(o->life.queue.renewing == WfRenewAdd && !rig.renewQueued);
    if (ringCase == RingLap || ringCase == RingMixed) {
        p = InjectRx(endpoint.rx + 2);
        memmove(p + 64, p, 156);
        memset(p, 0, 64);
    } else p = RingBlank();
    RingReply(p, slot + 1, newId, pos);
    if (ringCase == RingAddDuplicate) memcpy(p + 64, p, 16);
    if (ringCase == RingAddReused) p[8] = (UCHAR)scheduler.queue;
    if (ringCase == RingAddInvalid) p[10] = 1;
    if (ringCase == RingAddShort) p[0] = 4;
    if (ringCase == RingAddFlags) p[3] = 128;
    if (ringCase == RingAddSlot) --p[6];
    MixService();
    if (ringCase == RingAddLate) rig.time = endpoint.expires;
    if (ringCase == RingAddChanged) RingMemory()[32768 + 2560 + 2 * 24 + 8] ^= 1;
    if (rig.renewQueued) RunRenewWorker();
    if (ringCase >= RingAddLate && ringCase <= RingAddSlot) {
        RingClosed(o);
        return;
    }
    CHECK(o->receiving && !o->life.queue.renewing && !o->life.queue.waiting &&
          !o->data.control.length && !o->data.control.ready && !o->renewPending);
    CHECK(o->life.queue.id == newId && o->life.queue.initial == pos &&
          o->life.nextTx == endpoint.published);
    scheduler.queue = newId;
    scheduler.initial = pos;
    if (ringCase == RingLap || ringCase == RingMixed) {
        for (unsigned i = 0; i < 3; ++i) RuntimePacket(epoch, endpoint.rx++);
    }
    MixResult(epoch, WfStreamEmpty, ~0ULL);
}

static void RingTest(WDFDEVICE d, int bound)
{
    if (!RingOpenResult(d, bound)) return;
    WF_OWNER *o = WfOwner(d);
    if (ringCase == RingSleep && endpoint.epoch == 2) {
        CHECK(o->life.nextTx == 65536 && !o->data.control.ready && endpoint.submitted == 1);
        MixTx(1, WfPacketClosed, 65536);
        MixResult(1, WfStreamClosed, ~0ULL);
        endpoint.published = endpoint.consumed = 65536;
    } else {
        unsigned count = ringCase == RingLap ? 30u : ringCase == RingFenceRepeated ? 2u : 1u;
        for (unsigned n = 0; n < count; ++n) {
            RingSpan(o);
            RingHandshake(o);
        }
    }
    if (ringCase == RingLap) {
        RingSpan(o);
        CHECK(endpoint.published == 2031616 && endpoint.consumed == 2031616 &&
              endpoint.submitted == 61 && endpoint.stopped == 30 && endpoint.rx == 90);
        MixTx(endpoint.epoch, WfPacketClosed, 2031616);
        CHECK(o->receiving && !rig.renewQueued && !memcmp(endpoint.image, RingMemory(), sizeof(endpoint.image)));
    } else if (o->receiving && !o->life.queue.renewing) {
        RenewalTx(endpoint.epoch, endpoint.published);
        RenewalReply(RingBlank(), (unsigned)endpoint.published, 1);
        MixService();
        MixResult(endpoint.epoch, WfStreamSent, endpoint.published);
    }
}
