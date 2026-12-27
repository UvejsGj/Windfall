// Independent endpoint for the WDK callback harness. Only the RAM
// tests publish scheduler commands. No register access or adapter.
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
    RingHeldChanged, RingFenceQueue, RingFencePosition, RingSendPending, RingSendRefused,
    RingSendLate, RingSendMutated, RingSendGone, RingSendDirtyMap, RingSendLost,
    RingSendMiscount, RingAckMiscount, RingAckMap, RingNoRetry,
    RingStageBusy, RingStageMutation, RingStageExpire, RingStageAdd, RingHiddenReply,
    RingDataWindow, RingStaleStart, RingAddSaved, RingRemoveSaved, RingRemoveMcc,
    RingAddMcc, RingTxMcc, RingStageMcc, RingStageFlush, RingStageTag, RingStagePacket,
    RingEnd, RingRace, RingFile
};
static unsigned ringCase, ringRace;
static struct {
    WF_PACKET_ID epoch, token, base, published, consumed, expires;
    unsigned submitted, stopped, rx, position, notifications, injected;
    UCHAR image[WF_COMMAND_ALLOC];
} endpoint;

#ifdef WF_MAPPED_LAB
// Keep a copy before allowing the driver to retire and erase the slot.
static struct {
    unsigned length;
    UCHAR bytes[WF_TX_CAPACITY];
} fileTx;
static unsigned char fileAllocation[16];
#endif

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

// The device sees a short producer pointer, never the host ticket. Derive
// the next slot from our own count. Read the mapped tables independently.
static NTSTATUS TestDataPublish(WDFDEVICE d, unsigned queue, unsigned position, ULONGLONG deadline)
{
    CHECK(d == rig.device && rig.locked && !rig.irqLock && !rig.inIsr);
    CHECK(deadline > rig.time && deadline - rig.time <= 50000000ULL);
    CHECK(endpoint.submitted == 2 * endpoint.stopped + 1 && queue == scheduler.queue);
    CHECK(endpoint.published >= endpoint.consumed && endpoint.published - endpoint.consumed < 128);
    unsigned current = (scheduler.initial + (unsigned)(endpoint.published - endpoint.base)) & 65535u;
    CHECK(position == ((current + 1) & 65535u));
    unsigned slot = current % 128u;
    WF_BLOCK *blocks = card.memory.stage.block;
    UCHAR *table = blocks[WfDataTables].handle;
    UCHAR *tfd = table + 4096 + slot * 256u;
    WF_BLOCK *slab = &blocks[WfDataSlab0 + slot / 32u];
    unsigned offset = slot % 32u * 4096u + 64;
    UCHAR *cmd = (UCHAR *)slab->handle + offset;
    int action = ringCase == RingDataWindow && endpoint.published % 3 == 0;
    int qos = ringCase == RingDataWindow && endpoint.published % 3 == 1;
    unsigned length = action ? 40 : qos ? 2346 : 84;
#ifdef WF_MAPPED_LAB
    if (ringCase == RingFile) {
        length = WfTxGet16(cmd + 4);
        CHECK(!fileTx.length && length >= 24 && length <= WF_MPDU_MAX);
        action = cmd[32] == 208;
        qos = cmd[32] == 136;
        CHECK(!qos || length >= 26);
    }
#endif
    unsigned header = qos ? 26 : 24, padded = qos ? 28 : 24;
    CHECK(WfTxGet16(table + 2 * slot) == length && WfTxGet16(tfd) == 3);
    CHECK(WfTxGet16(tfd + 2) == 20 && HostQword(tfd + 4) == slab->logical + offset);
    CHECK(WfTxGet16(tfd + 12) == 12 + padded && HostQword(tfd + 14) == slab->logical + offset + 20);
    CHECK(WfTxGet16(tfd + 22) == length - header &&
          HostQword(tfd + 24) == slab->logical + offset + 32 + padded);
    CHECK(cmd[32] == (action ? 208 : qos ? 136 : 8));
    if (qos) CHECK(!cmd[58] && !cmd[59]);
    CHECK(cmd[0] == 0x1c && cmd[2] == (UCHAR)current && cmd[3] == queue);
    CHECK(!memcmp(cmd + 42, sender, 6));
#ifdef WF_MAPPED_LAB
    if (ringCase == RingFile) {
        fileTx.length = 32 + padded + length - header;
        CHECK(fileTx.length <= sizeof(fileTx.bytes));
        memcpy(fileTx.bytes, cmd, fileTx.length);
    } else
#endif
    {
        CHECK(!memcmp(cmd + 36, peer, 6));
        if (qos) CHECK(cmd[2379] == 0x7a);
    }
    ++endpoint.notifications;
    if (ringCase == RingSendPending) return STATUS_PENDING;
    if (ringCase == RingSendRefused) return STATUS_UNSUCCESSFUL;
    ++endpoint.published;
    endpoint.position = position;
    if (ringCase == RingSendLate) rig.time = deadline;
    if (ringCase == RingSendMutated) tfd[20] ^= 1;
    if (ringCase == RingSendGone) card.gone = 1;
    if (ringCase == RingSendLost) rig.power.EvtDeviceSurpriseRemoval(d);
    return STATUS_SUCCESS;
}

static NTSTATUS TestRetirement(WDFDEVICE d, WF_PACKET_ID request, ULONGLONG deadline,
                               WF_SCHED_FENCE *out)
{
    CHECK(d == rig.device && !rig.locked && !rig.irqLock && !rig.inIsr);
    CHECK(rig.time < deadline && deadline == endpoint.expires);
    CHECK(endpoint.submitted == 2 * (endpoint.stopped + 1));
    CHECK(request > endpoint.token && endpoint.position == scheduler.initial);
    endpoint.token = request;
    ++endpoint.stopped;
    out->mapping = mockPort.request;
    out->serial = endpoint.stopped;
    out->slot = 3 + endpoint.submitted;
    out->request = request;
    out->queue = scheduler.queue;
    out->position = endpoint.position;
    out->producer = endpoint.published - endpoint.base;
    out->consumer = endpoint.consumed - endpoint.base;
    out->stopped = 1;
    if (ringCase == RingFenceRefused) return STATUS_NOT_SUPPORTED;
    if (ringCase == RingFenceOld) --out->mapping;
    if (ringCase == RingFenceSlot) --out->slot;
    if (ringCase == RingFenceOwner) --out->request;
    if (ringCase == RingFenceQueue) ++out->queue;
    if (ringCase == RingFencePosition) ++out->position;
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

static const WF_SCHED_IO testRuntime = {TestPublish, TestDataPublish, TestRetirement};

static void RingBegin(WF_PACKET_ID epoch)
{
    memset(&endpoint, 0, sizeof(endpoint));
    endpoint.epoch = epoch;
    endpoint.base = endpoint.published = endpoint.consumed = WfOwner(rig.device)->life.nextTx;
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

// Produce an ordinary receive page in the publication window. During
// data submission an early matching result must stay ineligible.
static void RingInjectWhileStaging(void *ctx)
{
    CardFence(ctx);
    if (endpoint.injected) return;
    if (ringCase == RingHiddenReply || (ringCase >= RingStageMcc && ringCase <= RingStagePacket)) {
        if (!WfOwner(rig.device)->life.pending || ++mixFences != 3) return;
        endpoint.injected = 1;
        if (ringCase == RingHiddenReply) MixPage(0, 1);
        else {
            InjectRx(0);
            if (ringCase == RingStageMcc) CardRecord(InjectRx(1) + 192, 4, 0xc9, 0, 0, 128);
            if (ringCase == RingStageFlush) CardRecord(RingBlank(), 132, 0x1e, 1, 0, 128);
            if (ringCase == RingStageTag) CardCd()[(*CardHead() + WF_RX_SLOTS - 1) % WF_RX_SLOTS].id = 0;
        }
    } else {
        unsigned slot = ringCase == RingStageAdd ? 6 : 5;
        if (!RingMemory()[slot * 256u]) return;
        endpoint.injected = 1;
        InjectRx(0);
    }
}

static void RingStaged(WF_OWNER *o, unsigned slot, unsigned published)
{
    CHECK(endpoint.injected && o->scheduler.staged == slot && !rig.renewQueued &&
          endpoint.submitted == published && !o->data.control.length);
    o->data.fence = CardFence;
    if (ringCase == RingStageExpire) {
        rig.time += 50000000;
        CheckDeadline(o->packetTimer);
        return;
    }
    MixService();
    RuntimePacket(endpoint.epoch, 0);
    CHECK(rig.renewQueued);
    if (ringCase == RingStageMutation) RingMemory()[slot * 256u + 4] ^= 1;
    RunRenewWorker();
}

// Only the long test walks all sends. Fault injection skips the prefix
// and completes the last TX using the actual mapped receive path.
static void RingSpan(WF_OWNER *o)
{
    unsigned stop = (unsigned)endpoint.published + 65536;
    unsigned batch = ringCase == RingLap ? 32 : 1;
    if (ringCase != RingLap) {
        endpoint.published = endpoint.consumed = stop - 1;
        o->scheduler.published = o->scheduler.confirmed = stop - 1 - endpoint.base;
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
            CHECK(endpoint.published == ticket + 1);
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
    // The file harness already supplied the real frame that triggered renewal.
    if (ringCase != RingFile) MixTx(epoch, WfPacketFull, endpoint.published);
    CHECK(rig.renewQueued);
    if (ringCase == RingBadPtr) ++o->scheduler.next;
    if (ringCase == RingBadStage) ++mockPort.request;
    if (ringCase == RingDirtyTail) RingMemory()[32768 + 2560 + 24] = 1;
    if (ringCase == RingStageBusy || ringCase == RingStageMutation ||
        ringCase == RingStageExpire || ringCase == RingStageAdd) o->data.fence = RingInjectWhileStaging;
    if (ringCase == RingBacklog) {
        InjectRx(0);
        RunRenewWorker();
        CHECK(endpoint.submitted == before && !rig.renewQueued);
        MixService();
        RuntimePacket(epoch, 0);
    }
    RunRenewWorker();
    if (ringCase == RingStageBusy || ringCase == RingStageMutation || ringCase == RingStageExpire)
        RingStaged(o, slot, before);
    if (ringCase == RingBadPtr || ringCase == RingBadStage || ringCase == RingDirtyTail ||
        ringCase == RingStageMutation || ringCase == RingStageExpire) {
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
    if (ringCase == RingRemoveMcc) CardRecord(p + 64, 4, 0xc9, 0, 0, 128);
    MixService();
    if (ringCase == RingRemoveMcc) {
        CHECK(!rig.renewQueued && !o->data.control.ready && !endpoint.stopped);
        RingClosed(o);
        return;
    }
    if (ringCase == RingPressure || ringCase == RingHeldChanged) {
        CHECK(o->pressure && !rig.renewQueued && !o->data.control.ready);
        if (ringCase == RingHeldChanged) --p[6];
        RuntimePacket(epoch, 0);
        RuntimeDrain();
        if (ringCase == RingPressure)
            for (unsigned i = 1; i <= 128; ++i) RuntimePacket(epoch, i);
    }
    if (ringCase == RingRemoveSaved) ++o->data.control.reply[6];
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
    if (ringCase == RingStageAdd) RingStaged(o, slot + 1, before + 1);
    if ((ringCase >= RingRemoveSlot && ringCase <= RingRemoveReplayed) ||
        (ringCase >= RingFenceRefused && ringCase <= RingFenceDeadline &&
         (ringCase != RingFenceRepeated || before > 1)) ||
        ringCase == RingHeldChanged || ringCase == RingRemoveSaved ||
        ringCase == RingFenceQueue || ringCase == RingFencePosition ||
        (ringCase == RingRace && ringRace < RacePressure)) {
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
    int reuse = 0;
#ifdef WF_MAPPED_LAB
    if (ringCase == RingFile) {
        // The transport assigns its own command slot. Preserve every
        // other byte supplied by the independent Rust scheduler.
        memcpy(p, fileAllocation, sizeof(fileAllocation));
        p[6] = (UCHAR)(slot + 1);
        newId = p[8];
        pos = WfDword(p + 12);
        reuse = newId == scheduler.queue;
    } else
#endif
    {
        RingReply(p, slot + 1, newId, pos);
    }
    if (ringCase == RingAddDuplicate) memcpy(p + 64, p, 16);
    if (ringCase == RingAddReused) p[8] = (UCHAR)scheduler.queue;
    if (ringCase == RingAddInvalid) p[10] = 1;
    if (ringCase == RingAddShort) p[0] = 4;
    if (ringCase == RingAddFlags) p[3] = 128;
    if (ringCase == RingAddSlot) --p[6];
    if (ringCase == RingAddMcc) CardRecord(p + 64, 4, 0xc9, 0, 0, 128);
    MixService();
    if (ringCase == RingAddMcc) {
        CHECK(!rig.renewQueued && !o->data.control.ready && endpoint.stopped == 1);
        RingClosed(o);
        return;
    }
    if (ringCase == RingAddLate) rig.time = endpoint.expires;
    if (ringCase == RingAddSaved) ++o->data.control.reply[6];
    if (ringCase == RingAddChanged) RingMemory()[32768 + 2560 + 2 * 24 + 8] ^= 1;
    if (rig.renewQueued) RunRenewWorker();
    if ((ringCase >= RingAddLate && ringCase <= RingAddSlot) || ringCase == RingAddSaved || reuse) {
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

static void RingDataFault(WF_OWNER *o)
{
    WF_PACKET_ID epoch = endpoint.epoch;
    if (ringCase == RingSendDirtyMap) ++card.memory.stage.block[WfDataSlab0 + 3].logical;
    if (ringCase == RingSendMiscount) ++o->scheduler.published;
    if (ringCase == RingAckMiscount || ringCase == RingAckMap || ringCase == RingNoRetry) {
        RenewalTx(epoch, 0);
        if (ringCase == RingAckMiscount) ++o->scheduler.confirmed;
        if (ringCase == RingAckMap) ++card.memory.stage.block[WfDataTables].logical;
        if (ringCase == RingNoRetry) {
            MixTx(epoch - 1, WfPacketClosed, 0);
            rig.time += 50000000;
            CheckDeadline(o->packetTimer);
            CHECK(rig.packets->expired(o->device, epoch));
            MixTx(epoch, WfPacketClosed, 1);
            CHECK(endpoint.notifications == 1 && !o->receiving);
            return;
        }
        MixPage(0, 1);
        MixService();
    } else MixTx(epoch, WfPacketClosed, 0);
    RingClosed(o);
    unsigned issued = ringCase != RingSendDirtyMap && ringCase != RingSendMiscount;
    CHECK(endpoint.notifications == issued && endpoint.submitted == 1 && !endpoint.stopped);
    // An uncertain pointer write is never retried or cleared while mapped.
    if (issued) CHECK(WfDataBytes(&o->data, 112)[0] == 0x1c);
    else CHECK(!WfDataBytes(&o->data, 112)[0]);
}

static void RingWindow(WF_OWNER *o)
{
    WF_PACKET_ID epoch = endpoint.epoch;
    UCHAR wire[4096];
    for (unsigned i = 0; i < 128; ++i) {
        unsigned type = i % 3 == 0 ? 208 : i % 3 == 1 ? 136 : 8;
        unsigned length = (unsigned)PacketFixture(wire, type, 0, 0) - 72;
        UCHAR *mac = wire + 72;
        memcpy(mac + 4, peer, 6);
        memcpy(mac + 10, sender, 6);
        if (type == 136) {
            mac[46] = 8;
            mac[47] = 216;
            mac[2345] = 0x7a;
            length = 2346;
        }
        WF_TX_PLAN plan;
        WF_PACKET_ID ticket;
        CHECK(rig.packets->tx(rig.device, epoch, mac, length, 6, &ticket, &plan) ==
              (type == 208 ? WfPacketAction : WfPacketData));
        CHECK(ticket == i);
    }
    MixTx(epoch, WfPacketFull, 128);
    CHECK(endpoint.notifications == 128 && o->scheduler.published == 128 && !o->scheduler.confirmed);
    for (unsigned n = 0; n < 128; n += 32) {
        UCHAR *p = RingBlank();
        for (unsigned i = 0; i < 32; ++i) MixReply(p + i * 64, n + i, i & 1 ? 0x81 : 1);
        endpoint.consumed += 32;
        MixService();
        CHECK(o->scheduler.confirmed == n + 32);
    }
    for (unsigned i = 0; i < 128; ++i) MixResult(epoch, i & 1 ? WfStreamDropped : WfStreamSent, i);
    CHECK(!o->life.pending && !o->life.queue.waiting && endpoint.notifications == 128);
}

static void RingTest(WDFDEVICE d, int bound)
{
    if (!RingOpenResult(d, bound)) return;
    WF_OWNER *o = WfOwner(d);
    if (ringCase == RingTxMcc) {
        MixTx(endpoint.epoch, WfPacketData, 0);
        CardRecord(MixPage(0, 1) + 64, 4, 0xc9, 0, 0, 128);
        MixService();
        CHECK(!o->scheduler.confirmed && !o->life.pending && !o->life.stream->count);
        RingClosed(o);
        return;
    }
    if (ringCase >= RingStageMcc && ringCase <= RingStagePacket) {
        mixFences = 0;
        o->data.fence = RingInjectWhileStaging;
        MixTx(endpoint.epoch, ringCase == RingStagePacket ? WfPacketData : WfPacketClosed, 0);
        o->data.fence = CardFence;
        CHECK(endpoint.injected && !o->scheduler.confirmed);
        if (ringCase == RingStagePacket) {
            CHECK(endpoint.notifications == 1 && endpoint.published == 1);
            MixPage(0, 1);
            ++endpoint.consumed;
            MixService();
            RuntimePacket(endpoint.epoch, 0);
            MixResult(endpoint.epoch, WfStreamSent, 0);
        } else {
            CHECK(!endpoint.notifications && !endpoint.published);
            RingClosed(o);
        }
        return;
    }
    if (ringCase >= RingSendPending && ringCase <= RingNoRetry) {
        RingDataFault(o);
        return;
    }
    if (ringCase == RingDataWindow) {
        RingWindow(o);
        return;
    }
    if (ringCase == RingHiddenReply) {
        mixFences = 0;
        o->data.fence = RingInjectWhileStaging;
        MixTx(endpoint.epoch, WfPacketData, 0);
        CHECK(endpoint.injected && endpoint.published == 1);
        o->data.fence = CardFence;
        MixService();
        MixResult(endpoint.epoch, WfStreamIgnored, ~0ULL);
        CHECK(!o->scheduler.confirmed && o->life.pending == 1);
        MixPage(0, 1);
        MixService();
        MixResult(endpoint.epoch, WfStreamSent, 0);
        CHECK(o->scheduler.confirmed == 1);
        return;
    }
    if (ringCase == RingStaleStart) {
        // A session that ended partway through a window must not change
        // the new device's first position or reset the host ticket.
        unsigned base = endpoint.epoch == 1 ? 0 : 17;
        CHECK(endpoint.base == base && !o->scheduler.published && !o->scheduler.confirmed);
        for (unsigned i = 0; i < 17; ++i) {
            MixTx(endpoint.epoch, WfPacketData, base + i);
            MixPage(i, 1);
            ++endpoint.consumed;
            MixService();
            MixResult(endpoint.epoch, WfStreamSent, base + i);
        }
        CHECK(o->scheduler.confirmed == 17);
        return;
    }
    if (ringCase == RingSleep && endpoint.epoch == 2) {
        CHECK(o->life.nextTx == 65536 && !o->data.control.ready && endpoint.submitted == 1);
        MixTx(1, WfPacketClosed, 65536);
        MixResult(1, WfStreamClosed, ~0ULL);
        CHECK(!o->scheduler.published && !o->scheduler.confirmed && endpoint.base == 65536);
        RingSpan(o);
        RingHandshake(o);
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
              endpoint.notifications == 2031616 && o->scheduler.confirmed == 2031616 &&
              endpoint.submitted == 61 && endpoint.stopped == 30 && endpoint.rx == 90);
        MixTx(endpoint.epoch, WfPacketClosed, 2031616);
        CHECK(o->receiving && !rig.renewQueued && !memcmp(endpoint.image, RingMemory(), sizeof(endpoint.image)));
    } else if (o->receiving && !o->life.queue.renewing) {
        WF_PACKET_ID ticket = endpoint.published;
        RenewalTx(endpoint.epoch, ticket);
        RenewalReply(RingBlank(), (unsigned)ticket, 1);
        ++endpoint.consumed;
        MixService();
        MixResult(endpoint.epoch, WfStreamSent, ticket);
    }
}
