// Real mapped callback table, interrupt entry, passive work and timers.
// Inject queue-zero pages in RAM. The test never rings a TX doorbell.
enum {
    MixPacked = 1, MixDisorder, MixInvalid, MixIndex, MixFull, MixPause,
    MixMutate, MixReserved, MixBlocked, MixPreIssue, MixMissing, MixTie,
    MixLag, MixProgress, MixRevoke, MixRemove, MixFatal, MixStop,
    MixDescriptor, MixCount, MixPayload, MixOwner, MixSuffix, MixUnexpected,
    MixManual, MixRxOnly, MixExclusive, MixRestart, MixEnd
};
static unsigned mixCase;

static void MixTx(WF_PACKET_ID epoch, WF_PACKET_KIND expected, WF_PACKET_ID issued)
{
    UCHAR wire[4096];
    CHECK(PacketFixture(wire, 8, 0, 0) == 156);
    memcpy(wire + 76, peer, 6);
    memcpy(wire + 82, sender, 6);
    WF_TX_PLAN tx;
    WF_PACKET_ID ticket;
    CHECK(rig.packets->tx(rig.device, epoch, wire + 72, 84, 6, &ticket, &tx) == expected);
    if (expected == WfPacketData) {
        WF_PACKET_ID first = WfOwner(rig.device)->life.queue.first;
        CHECK(ticket == issued && tx.bytes[2] == (UCHAR)(0xf0 + issued - first) && tx.bytes[3] == 7);
        CHECK(!memcmp(tx.bytes + WF_TX_PREFIX, wire + 72, 84));
    } else CHECK(ticket == ~0ULL && !WfDword(tx.bytes));
}

static void MixReply(UCHAR *p, unsigned issue, UCHAR status)
{
    unsigned pos = (0xfff0u + issue) & 0xffff;
    memset(p, 0, 64);
    CardRecord(p, 48, 0x1c, 0, (UCHAR)pos, 7);
    p[8] = 1;
    p[44] = 7;
    p[48] = status;
    p[50] = (UCHAR)pos;
    p[51] = 7;
    WfStore32(p + 52, (pos + 1) & 65535);
}

static UCHAR *MixPage(unsigned issue, UCHAR status)
{
    UCHAR *p = InjectRx(0);
    memset(p, 0, 156);
    MixReply(p, issue, status);
    return p;
}

static void MixService(void)
{
    RuntimeSignal(WF_CAUSE_RX);
    RunInterruptWork(rig.device);
    RuntimeDrain();
}

static void MixResult(WF_PACKET_ID epoch, WF_STREAM_RESULT expected, WF_PACKET_ID ticket)
{
    WF_PACKET packet;
    WF_PACKET_ID resolved;
    CHECK(rig.packets->next(rig.device, epoch, &resolved, &packet) == expected);
    CHECK(resolved == ticket && !packet.length);
}

static void MixFill(void)
{
    for (unsigned i = 0; i < 128; ++i) {
        InjectRx(i);
        if (i % 32 == 31) MixService();
    }
    CHECK(WfOwner(rig.device)->life.stream->count == 128);
}

// Inject exactly after the mapping is written, before the final head
// sample. The response must remain ineligible despite its matching SSN.
static unsigned mixFences;
static void MixRace(void *ctx)
{
    CardFence(ctx);
    if (++mixFences == 2) MixPage(0, 1);
}

static void MixSequences(WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(rig.device);
    // Cross SSN zero after 16 sends. Reuse every short header 256
    // times, replaying an older response with the identical header.
    for (unsigned i = 0; i < 65536; ++i) {
        MixTx(epoch, WfPacketData, i);
        UCHAR *page = MixPage(i, 1);
        if (i >= 256) {
            MixReply(page, i - 256, 0x81);
            MixReply(page + 64, i, 1);
        }
        MixService();
        if (i >= 256) MixResult(epoch, WfStreamIgnored, ~0ULL);
        MixResult(epoch, WfStreamSent, i);
        CHECK(o->data.firstTx == i + 1 && !o->life.pending && o->receiving);
    }
    MixTx(epoch, WfPacketClosed, 65536);
    CHECK(o->life.nextTx == 65536 && !o->life.pending && hw.wraps == 16);
    MixPage(0, 1);
    InjectRx(0);
    MixService();
    MixResult(epoch, WfStreamIgnored, ~0ULL);
    RuntimePacket(epoch, 0);
}

static void MixPressure(WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(rig.device);
    MixFill();
    WF_PACKET_ID taken = o->data.taken;
    if (mixCase == MixReserved) {
        MixPage(0, 1);
        MixService();
        CHECK(!o->pressure && !o->life.pending && o->life.stream->count == 129);
        rig.time += 60000000;
        CheckDeadline(o->packetTimer);
        CHECK(!rig.packets->expired(rig.device, epoch));
        for (unsigned i = 0; i < 128; ++i) RuntimePacket(epoch, i);
        MixResult(epoch, WfStreamSent, 0);
        return;
    }
    UCHAR *page = InjectRx(128);
    MixReply(page + 192, 0, 1);
    MixService();
    CHECK(o->pressure && o->data.held == 2 && o->data.taken == taken);
    CHECK(o->life.pending == 1 && o->data.ticket[112] == 0);
    MixTx(epoch, WfPacketFull, 1);
    RuntimePacket(epoch, 0);
    CHECK(o->resumeRx);
    if (mixCase == MixMutate) page[192 + 48] = 2;
    RuntimeDrain();
    if (mixCase == MixMutate) {
        CHECK(!o->receiving && o->data.ticket[112] == 0 && o->data.taken == taken);
        MixResult(epoch, WfStreamClosed, ~0ULL);
        return;
    }
    CHECK(!o->pressure && !o->data.held && o->data.taken == taken + 1);
    CHECK(!o->life.pending && o->data.ticket[112] == ~0ULL);
    for (unsigned i = 1; i <= 128; ++i) RuntimePacket(epoch, i);
    MixResult(epoch, WfStreamSent, 0);
}

static void MixTimeout(WDFDEVICE d, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(d);
    WF_PACKET_ID start = o->life.queue.waitingSince;
    CHECK(o->watch.armed && o->life.queue.waiting);
    rig.time += 49990000;
    if (mixCase == MixProgress) {
        MixTx(epoch, WfPacketData, 1);
        MixPage(0, 1);
        MixService();
        CHECK(o->life.queue.waitingSince == start + 4999 && o->life.pending == 1);
        rig.time += 10000;
        CheckDeadline(o->packetTimer);
        CHECK(o->receiving && o->watch.armed);
        rig.time += 49980000;
        MixPage(1, 0x81);
        MixService();
        CHECK(!o->life.queue.waiting && !o->life.pending);
        rig.time += 60000000;
        CheckDeadline(o->packetTimer);
        MixResult(epoch, WfStreamSent, 0);
        MixResult(epoch, WfStreamDropped, 1);
        return;
    }
    if (mixCase == MixLag) {
        CHECK(rig.lastTimer == o->packetTimer && o->packetTimer != o->lagTimer);
        MixService(); // early cause, no head yet
        CHECK(o->lag && o->watch.armed && rig.lastTimer == o->lagTimer);
        MixPage(0, 2);
        CheckLag(o->lagTimer);
        CHECK(!o->lag && !o->life.pending && !o->life.queue.waiting);
        rig.time += 10000;
        CheckDeadline(o->packetTimer);
        MixResult(epoch, WfStreamSent, 0);
        return;
    }
    if (mixCase == MixMissing) {
        MixReply(InjectRx(0) + 192, 0, 0x42);
        MixService();
        RuntimePacket(epoch, 0);
        MixResult(epoch, WfStreamIgnored, ~0ULL);
        CHECK(o->life.queue.waitingSince == start);
    }
    MixPage(0, 1);
    RuntimeSignal(WF_CAUSE_RX);
    rig.time += 10000;
    if (mixCase == MixMissing) CheckDeadline(o->packetTimer);
    RunInterruptWork(d);
    CHECK(!o->receiving && o->data.ticket[112] == 0 && rig.packets->expired(d, epoch));
    MixResult(epoch, WfStreamClosed, ~0ULL);
    WF_QUEUE_PLAN plan;
    CHECK(!rig.packets->open(d, sender, peer, 6, 20, &plan) && rig.packets->expired(d, epoch));
    CHECK(rig.packets->revoke(d, epoch) && !rig.packets->expired(d, epoch));
}

static void MixBatch(WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(rig.device);
    for (unsigned i = 1; i < 128; ++i) MixTx(epoch, WfPacketData, i);
    MixTx(epoch, WfPacketFull, 128);
    MixPage(0, 1);
    MixService();
    CHECK(o->life.pending == 127 && o->data.ticket[112] == ~0ULL);
    MixTx(epoch, WfPacketData, 128);
    MixResult(epoch, WfStreamSent, 0);
    CHECK(o->life.pending == 128 && o->data.ticket[112] == 128);
    for (unsigned i = 1; i <= 128; i += 64) {
        UCHAR *page = MixPage(i, 2);
        for (unsigned j = 1; j < 64; ++j) MixReply(page + j * 64, i + j, 2);
    }
    MixService();
    CHECK(!o->life.pending && o->data.firstTx == 129 && !o->life.queue.waiting);
    for (unsigned i = 1; i <= 128; ++i) MixResult(epoch, WfStreamSent, i);
}

static void MixTest(WDFDEVICE d, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(d);
    const WF_RADIO_PACKETS *p = rig.packets;
    SetupRuntime();
    CHECK(p->startDuplex && !p->startDuplex(d, epoch + 1));
    if (mixCase == MixManual) {
        MixTx(epoch, WfPacketData, 0);
        CHECK(!p->startDuplex(d, epoch));
        WF_STREAM_CONTEXT origin = {epoch, 0, ~0ULL, {0}, 0, 0};
        WF_STREAM_WAKE wake;
        MixReply(CardPage(4), 0, 1);
        CHECK(p->receive(d, &origin, 1, &wake) == WfStreamQueued);
        MixResult(epoch, WfStreamSent, 0);
        CHECK(!p->startDuplex(d, epoch));
        return;
    }
    if (mixCase == MixRxOnly) {
        CHECK(p->startRx(d, epoch) && !p->startDuplex(d, epoch));
        MixTx(epoch, WfPacketClosed, 0);
        return;
    }
    CHECK(p->startDuplex(d, epoch) && !p->startRx(d, epoch) && !p->startDuplex(d, epoch));
    CHECK(o->receiving && o->data.duplex && rig.rxMask == WF_RUNTIME_MASK);
    WF_RX_POST post;
    WF_PACKET_ID ticket;
    CHECK(p->postRx(d, epoch, &ticket, &post) == WfPacketClosed);
    MixTx(epoch - 1, WfPacketClosed, 0);
    if (mixCase == MixRestart) {
        MixTx(epoch, WfPacketData, 65534 + epoch);
        if (epoch == 1) {
            MixPage(0, 1);
            RuntimeSignal(WF_CAUSE_RX);
            return; // stop while the first session still owns the result
        }
        CHECK(epoch == 2 && rig.irqQueued && o->life.pending == 1);
        RunInterruptWork(d); // stale wake, new mapping contains no result
        MixResult(1, WfStreamClosed, ~0ULL);
        MixResult(epoch, WfStreamEmpty, ~0ULL);
        MixPage(0, 0x81);
        MixService();
        MixResult(epoch, WfStreamDropped, 65536);
        return;
    }
    if (mixCase == MixIndex) {
        MixSequences(epoch);
        return;
    }
    if (mixCase == MixBlocked) {
        MixPage(0, 1);
        MixTx(epoch, WfPacketFull, 0);
        MixService();
    }
    if (mixCase == MixPreIssue) {
        mixFences = 0;
        o->data.fence = MixRace;
    }
    MixTx(epoch, WfPacketData, 0);
    CHECK(o->life.pending == 1 && o->data.ticket[112] == 0);
    if (mixCase == MixExclusive) {
        UCHAR bytes[64];
        MixReply(bytes, 0, 1);
        WF_STREAM_CONTEXT origin = {epoch, 0, ~0ULL, {0}, 0, 0};
        WF_STREAM_WAKE wake;
        WF_CAPTURE_OWNER owner = WfCaptureOwner(epoch, 0);
        unsigned written;
        CHECK(WfLifecycleEnqueue(d, &origin, bytes, 56) == WfStreamClosed);
        CHECK(WfLifecycleSubmitPage(d, &origin, 1, bytes, 56, &wake) == WfStreamClosed);
        CHECK(WfLifecycleCapture(d, &owner, &origin, 1, bytes, 56) == WfStreamClosed);
        CHECK(WfLifecycleSignal(d, WfCaptureHead(epoch, 1), 1) == WfNoticeClosed);
        CHECK(WfLifecycleStageTx(d, epoch, bytes, 56, 6, &ticket) == WfPacketClosed);
        CHECK(WfLifecycleRefill(d, epoch, 0, &post, 1, &written) == WfPacketClosed && !written);
        CHECK(!o->life.stream->count && o->life.pending == 1 && o->data.ticket[112] == 0);
        MixPage(0, 0x81);
        MixService();
        CHECK(WfLifecycleWake(d, epoch, &wake) == WfServiceClosed);
        MixResult(epoch, WfStreamDropped, 0);
        return;
    }
    if (mixCase == MixBlocked || mixCase == MixPreIssue) {
        if (mixCase == MixPreIssue) {
            CHECK(mixFences == 3);
            o->data.fence = CardFence;
            MixService();
        }
        MixPage(0, 0x82);
        MixService();
        MixResult(epoch, WfStreamIgnored, ~0ULL);
        MixResult(epoch, WfStreamDropped, 0);
        return;
    }
    if (mixCase == MixPause || mixCase == MixMutate || mixCase == MixReserved) {
        MixPressure(epoch);
        return;
    }
    if (mixCase >= MixMissing && mixCase <= MixProgress) {
        MixTimeout(d, epoch);
        return;
    }
    if (mixCase == MixFull) {
        MixBatch(epoch);
        return;
    }
    if (mixCase == MixPacked || mixCase == MixDisorder) {
        MixTx(epoch, WfPacketData, 1);
        UCHAR *page = InjectRx(0);
        if (mixCase == MixPacked) {
            MixReply(page + 192, 0, 1);
            MixReply(page + 256, 0, 1); // duplicate, adjacent to real drop
            MixReply(page + 320, 1, 0x92);
        } else {
            MixReply(page + 192, 1, 1);
            MixReply(page + 256, 0, 1);
        }
        InjectRx(1);
        MixService();
        RuntimePacket(epoch, 0);
        if (mixCase == MixDisorder) {
            CHECK(o->life.pending == 1 && o->data.firstTx == 1);
            MixResult(epoch, WfStreamIgnored, ~0ULL);
            MixPage(1, 0x81);
            MixService();
        }
        MixResult(epoch, WfStreamSent, 0);
        if (mixCase == MixPacked) {
            MixResult(epoch, WfStreamIgnored, ~0ULL);
            MixResult(epoch, WfStreamDropped, 1);
        }
        RuntimePacket(epoch, 1);
        if (mixCase == MixDisorder) MixResult(epoch, WfStreamDropped, 1);
        CHECK(o->data.firstTx == 2 && !o->life.pending && !o->life.rx->pending);
        MixResult(epoch, WfStreamEmpty, ~0ULL);
        return;
    }
    if (mixCase == MixInvalid) {
        static const unsigned changed[] = {6, 7, 8, 44, 46, 48, 50, 51, 52, 53, 54};
        UCHAR *page = MixPage(0, 1);
        for (unsigned i = 0; i < RTL_NUMBER_OF(changed); ++i) {
            MixReply(page + i * 64, 0, 1);
            page[i * 64 + changed[i]] ^= 1;
        }
        CardRecord(page + RTL_NUMBER_OF(changed) * 64, 0, 0x1c, 0, 0xf0, 7);
        MixService();
        CHECK(o->life.pending == 1 && o->data.ticket[112] == 0);
        for (unsigned i = 0; i <= RTL_NUMBER_OF(changed); ++i) MixResult(epoch, WfStreamIgnored, ~0ULL);
        MixPage(0, 1);
        MixService();
        MixResult(epoch, WfStreamSent, 0);
        return;
    }
    WF_PACKET_ID old = o->data.taken;
    unsigned char *page = InjectRx(0);
    MixReply(page + 192, 0, 1);
    if (mixCase == MixSuffix) WfStore32(page + 256, 0x3fff);
    if (mixCase == MixUnexpected) CardRecord(page + 256, 0, 0x17, 5, 0, 0);
    if (mixCase == MixDescriptor) o->data.tables[4096 + 112 * 256 + 8] ^= 1;
    if (mixCase == MixCount) o->data.tables[224] ^= 1;
    if (mixCase == MixPayload) WfDataBytes(&o->data, 112)[83] ^= 1;
    if (mixCase == MixOwner) o->life.tx->owner[112] = 128;
    RuntimeSignal(WF_CAUSE_RX | (mixCase == MixFatal ? WF_CAUSE_FATAL : 0));
    if (mixCase == MixStop) return;
    if (mixCase == MixFatal) MixTx(epoch, WfPacketClosed, 1);
    if (mixCase == MixRemove) rig.power.EvtDeviceSurpriseRemoval(d);
    if (mixCase == MixRevoke) CHECK(p->revoke(d, epoch));
    RunInterruptWork(d);
    CHECK(!o->receiving && !o->life.stream->count && !o->life.pending && !o->life.rx->pending);
    CHECK(o->data.taken == old && o->data.ticket[112] == 0 && o->data.firstTx == 0);
    CHECK(!p->expired(d, epoch));
    MixResult(epoch, WfStreamClosed, ~0ULL);
}
