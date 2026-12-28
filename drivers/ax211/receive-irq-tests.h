// Windows console only. Inject completions through real descriptor
// storage, IRQ policy, passive owner, timer and stream callbacks.
enum {
    IrqWrap = 1, IrqBurst, IrqPacked, IrqPressure, IrqLate, IrqQuiet,
    IrqRearm, IrqRemoval, IrqCloseQueued, IrqFatal, IrqRestart, IrqReadLost,
    IrqMaskLost, IrqBadPage, IrqForgedReply, IrqBadPost, IrqEarlyCredit,
    IrqWriteLost, IrqOwnerLost, IrqMccChange, IrqMccShort, IrqMccReply,
    IrqFlush, IrqNvmReply, IrqEnd
};
static unsigned irqCase;
static struct {
    WF_U64 next, published;
    unsigned reads, writes, wraps, injected, failed, tag, flow, fences;
} hw;

static unsigned char *InjectRx(unsigned sequence)
{
    WF_PACKET_PORT *p = &WfOwner(rig.device)->data;
    WF_RX_TD *td = (WF_RX_TD *)card.memory.rx.cpu[WfTransfers];
    // The boot harness deliberately consumed nonsequential tags. Walk
    // remaining postings once, then follow the newly replenished suffix.
    while (hw.next < 128 && p->posting[hw.next] != hw.next) ++hw.next;
    CHECK(hw.next < hw.published);
    WF_RX_TD *post = &td[hw.next++ % 4096];
    unsigned tag = post->id, slot = (tag - 1u) % 128;
    CHECK(tag && tag <= 4096 && tag == p->tag[slot]);
    CHECK(post->address == WfDmaAddress(WfSlab0 + slot / 16) + slot % 16 * 4096);
    UCHAR *page = card.memory.rx.cpu[WfSlab0 + slot / 16] + slot % 16 * 4096;
    CHECK(!WfDword(page));
    CHECK(PacketFixture(page, 8, 0, 0) == 156);
    memcpy(page + 76, sender, 6);
    memcpy(page + 82, peer, 6);
    WfStore32(page + 52, sequence);
    unsigned head = *CardHead();
    CHECK(head < 4096);
    CardCd()[head].id = (unsigned short)tag;
    *CardHead() = (unsigned short)((head + 1u) % 4096);
    ++hw.injected;
    return page;
}

static int RuntimeRead(void *ctx, unsigned reg, unsigned *v)
{
    CHECK(ctx == &hw && !hw.failed && (rig.irqLock || rig.inIsr));
    ++hw.reads;
    if (irqStub.csr) {
        if (reg == WfBootCtrl) return WfMxRead(irqStub.csr, reg, v);
        CHECK(reg == WfCause && WfMxCause(irqStub.csr, v) && *v == rig.rxCause);
        return 1;
    }
    if (reg == WfBootCtrl) {
        *v = irqCase == IrqOwnerLost && hw.injected ? 0 : WF_HOST_OWN;
        if (!*v) hw.failed = 1; // assert no further access, even to mask
        return 1;
    }
    CHECK(reg == WfCause);
    *v = rig.rxCause;
    if (irqCase == IrqReadLost && hw.injected) {
        *v = 0xffffffffu;
        hw.failed = 1;
    }
    return 1;
}

static void RuntimeFence(void *ctx)
{
    CHECK(ctx == &hw);
    ++hw.fences;
}

static int RuntimeWrite(void *ctx, unsigned reg, unsigned v)
{
    CHECK(ctx == &hw && !hw.failed && (rig.irqLock || rig.inIsr));
    ++hw.writes;
    switch (reg) {
    case WfMask:
        CHECK(!v || v == WF_RUNTIME_STOP || v == WF_RUNTIME_MASK);
        if (irqCase == IrqMaskLost && hw.injected && !v) {
            hw.failed = 1;
            return 0;
        }
        if (irqStub.csr) CHECK(WfMxMask(irqStub.csr, v));
        rig.rxMask = v;
        if (irqCase == IrqRearm && hw.injected == 1 && v == WF_RUNTIME_MASK)
            InjectRx(1); // head races the unmask, with no fresh interrupt
        break;
    case WfCause:
        CHECK(!rig.rxMask && v && !(v & ~WF_RUNTIME_MASK));
        if (irqStub.csr) CHECK(WfMxAck(irqStub.csr, v));
        rig.rxCause &= ~v;
        break;
    case WfFlow:
        CHECK(!rig.rxMask && v == 0x40030000u);
        if (irqStub.csr) CHECK(!irqStub.csr->fh);
        ++hw.flow;
        break;
    case WfRxProducer: {
        WF_PACKET_PORT *p = &WfOwner(rig.device)->data;
        WF_U64 next = p->posted & ~7ULL;
        CHECK(!rig.rxMask && hw.fences && next > hw.published);
        CHECK(v < 4096 && !(v & 7u) && v == next % 4096);
        CHECK(next - hw.published <= 128 && next <= p->taken + 128);
        if (irqCase == IrqWriteLost && hw.injected) {
            hw.failed = 1;
            return 0;
        }
        if (next / 4096 != hw.published / 4096) ++hw.wraps;
        hw.published = next;
        ++rig.rxWrites;
        break;
    }
    default: CHECK(0); break;
    }
    return 1;
}

static int FireInterrupt(unsigned message)
{
    CHECK(!rig.locked && !rig.irqLock && !rig.inIsr);
    rig.inIsr = 1;
    int claimed = rig.interrupts.EvtInterruptIsr((WDFINTERRUPT)&irqStub, message);
    rig.inIsr = 0;
    return claimed;
}

static void RunInterruptWork(WDFDEVICE d)
{
    CHECK(rig.irqQueued && !rig.irqLock && !rig.locked);
    rig.irqQueued = 0;
    rig.interrupts.EvtInterruptWorkItem((WDFINTERRUPT)&irqStub, (WDFOBJECT)d);
}

static void RuntimeSignal(unsigned cause)
{
    if (rig.vectors == WfLabVectors) {
        // Take one snapshot per signalled vector, even if the same vector
        // carries both a packet and a condition that must stop delivery.
        unsigned fh[WfLabVectors] = {0}, hwCause[WfLabVectors] = {0};
        if (cause & WF_RUNTIME_RX) fh[LabQ0] |= LAB_FH_Q0;
        if (cause & WF_CAUSE_FATAL) fh[bank.flow] |= LAB_FH_ERROR;
        if (cause & WF_CAUSE_ALIVE) hwCause[bank.control] |= LAB_HW_ALIVE;
        for (unsigned i = 0; i < WfLabVectors; ++i)
            if (fh[i] || hwCause[i]) CHECK(LabBankPost(&bank, bank.handles[i], fh[i], hwCause[i]));
        cause = LabBankTake(&bank);
        CHECK(cause);
    }
    rig.rxCause |= cause;
    // The mapped file harness uses the actual split route. The independent
    // vector model above predicts the cause and counts every delivery.
    if (irqStub.csr) {
        CHECK(cause == WF_CAUSE_RX && irqStub.connected == 7 && rig.rxMask == WF_RUNTIME_MASK);
        CHECK(irqStub.csr->window[0x80] == 0x80 && !(MX_HOST_CSR(0x2804) & 1));
        CHECK(!MX_HOST_CSR(0x2810) && !MX_HOST_CSR(0x2800));
        MX_HOST_CSR(0x2800) = 1;
        MX_HOST_CSR(0x2810) = 1;
    }
    int result = FireInterrupt(0);
    if (irqStub.csr) CHECK(!MX_HOST_CSR(0x2810) && !MX_HOST_CSR(0x2800) && WfMxMasked(irqStub.csr));
    CHECK(result == (irqCase != IrqReadLost && irqCase != IrqOwnerLost) && rig.irqQueued);
    CHECK(!rig.rxMask || hw.failed);
}

static void RuntimeDrain(void)
{
    WF_OWNER *o = WfOwner(rig.device);
    unsigned attempts = 0;
    while (o->resumeRx) {
        CHECK(++attempts < 10 && rig.work);
        PublishPackets(o->packetWork);
    }
}

static void RuntimePacket(WF_PACKET_ID epoch, unsigned expected)
{
    WF_PACKET_ID resolved;
    WF_PACKET packet;
    CHECK(rig.packets->next(rig.device, epoch, &resolved, &packet) == WfStreamData);
    CHECK(resolved == expected && packet.deviceTime == expected && packet.length == 84);
}

static void SetupRuntime(void)
{
    if (rig.vectors == WfLabVectors)
        CHECK(LabBankOpen(&bank, &WfOwner(rig.device)->vectors, bank.generation + 1, labRoute));
    memset(&hw, 0, sizeof(hw));
    hw.published = WF_RX_SEED;
    if (irqStub.csr) {
        CHECK(irqStub.enabled && irqStub.cycle.phase == WfServing && irqStub.cycle.irq.state == WfIdentified);
        MX_HOST_CSR(0x2800) = 1;
    } else {
        irqStub.enabled = TRUE;
        irqStub.cycle.phase = WfServing;
    }
    irqStub.cycle.irq.io = (WF_START_IO){&hw, RuntimeRead, RuntimeWrite, RuntimeFence};
    irqStub.cycle.irq.rx = &card.memory.rx;
    irqStub.cycle.irq.state = WfIdentified;
    rig.rxCause = WF_CAUSE_RX; // residual interrupt from the polled boot
}

static void RuntimeTest(WDFDEVICE d, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(d);
    const WF_RADIO_PACKETS *p = rig.packets;
    SetupRuntime();
    CHECK(p->startRx && !p->startRx(d, epoch - 1u) && p->startRx(d, epoch));
    CHECK(!p->startRx(d, epoch) && rig.rxMask == WF_RUNTIME_MASK && !o->lag);
    WF_RX_POST post;
    WF_PACKET_ID ticket;
    CHECK(p->postRx(d, epoch, &ticket, &post) == WfPacketClosed);
    rig.rxCause = 0x04000000u;
    CHECK(!FireInterrupt(1));
    CHECK(!FireInterrupt(0));
    CHECK(rig.rxCause == 0x04000000u && rig.rxMask == WF_RUNTIME_MASK);

    if (irqCase == IrqWrap) {
        for (unsigned i = 0; i < 8200; ++i) {
            InjectRx(i);
            RuntimeSignal(i & 1 ? 8u : WF_CAUSE_RX);
            RunInterruptWork(d);
            CHECK(o->receiving && !o->resumeRx && rig.rxMask == WF_RUNTIME_MASK);
            CHECK(hw.published == o->data.published && hw.published == (o->data.posted & ~7ULL));
            RuntimePacket(epoch, i);
        }
        CHECK(hw.wraps == 2 && rig.rxWrites >= 1025 && hw.flow == 8201);
        CHECK(!o->life.rx->pending && !o->life.stream->count && rig.rxCause == 0x04000000u);
        return;
    }
    if (irqCase == IrqLate || irqCase == IrqQuiet) {
        unsigned old = rig.timers;
        RuntimeSignal(WF_CAUSE_RX);
        RunInterruptWork(d);
        CHECK(o->lag == 1 && rig.timers == old + 1);
        if (irqCase == IrqLate) InjectRx(0);
        for (unsigned i = 0; i < 4 && o->lag; ++i) CheckLag(o->lagTimer);
        CHECK(!o->lag && o->receiving && rig.rxMask == WF_RUNTIME_MASK);
        if (irqCase == IrqLate) RuntimePacket(epoch, 0);
        return;
    }
    if (irqCase == IrqBurst || irqCase == IrqPressure) {
        unsigned count = irqCase == IrqBurst ? 45 : 128;
        for (unsigned i = 0; i < count; ++i) {
            if (i && !(i % 32)) {
                RuntimeSignal(WF_CAUSE_RX);
                RunInterruptWork(d);
                CHECK(o->resumeRx);
                RuntimeDrain();
            }
            InjectRx(i);
        }
        RuntimeSignal(WF_CAUSE_RX);
        RuntimeSignal(8); // coalesced wake
        RunInterruptWork(d);
        RuntimeDrain();
        if (irqCase == IrqPressure) {
            InjectRx(128);
            RuntimeSignal(WF_CAUSE_RX);
            RunInterruptWork(d);
            CHECK(o->pressure && o->data.held && !o->resumeRx && rig.rxMask == WF_RUNTIME_STOP);
            RuntimePacket(epoch, 0);
            CHECK(o->resumeRx);
            RuntimeDrain();
            CHECK(!o->pressure && !o->data.held && rig.rxMask == WF_RUNTIME_MASK);
            for (unsigned i = 1; i <= count; ++i) RuntimePacket(epoch, i);
        } else {
            for (unsigned i = 0; i < count; ++i) RuntimePacket(epoch, i);
        }
        CHECK(!o->life.rx->pending && !o->life.stream->count);
        return;
    }

    UCHAR *page = InjectRx(0);
    if (irqCase == IrqPacked || irqCase == IrqBadPage) {
        memcpy(page + 192, page, 156);
        WfStore32(page + 192 + 52, 1);
        if (irqCase == IrqBadPage) WfStore32(page + 192, 0x3fff);
    }
    if (irqCase == IrqForgedReply) { page[4] = 0x1c; page[7] = 7; }
    // An otherwise valid first packet must never escape a revoked page.
    if (irqCase == IrqMccChange) CardRecord(page + 192, 4, 0xc9, 0, 0, 128);
    if (irqCase == IrqMccShort) CardRecord(page + 192, 0, 0xc9, 1, 0, 128);
    if (irqCase == IrqMccReply) CardRecord(page + 192, 44, 0xc8, 1, 0, 128);
    if (irqCase == IrqFlush) CardRecord(page + 192, 132, 0x1e, 0, 0, 128);
    if (irqCase == IrqNvmReply) CardRecord(page + 192, 468, 2, 12, 0, 128);
    if (irqCase == IrqBadPost) {
        WF_RX_TD *td = (WF_RX_TD *)card.memory.rx.cpu[WfTransfers];
        CHECK(o->data.posted > o->data.published);
        td[o->data.published].address ^= 4096;
    }
    if (irqCase == IrqEarlyCredit) *CardHead() = (unsigned short)(o->data.published + 1);
    unsigned cause = WF_CAUSE_RX;
    if (irqCase == IrqFatal) cause |= WF_CAUSE_FATAL;
    if (irqCase == IrqRestart) cause |= WF_CAUSE_ALIVE;
    RuntimeSignal(cause);
    if (irqCase == IrqCloseQueued) return;
    if (irqCase == IrqRemoval) rig.power.EvtDeviceSurpriseRemoval(d);
    RunInterruptWork(d);
    if (irqCase == IrqPacked || irqCase == IrqRearm) {
        RuntimeDrain();
        RuntimePacket(epoch, 0);
        RuntimePacket(epoch, 1);
        CHECK(!o->life.rx->pending && rig.rxMask == WF_RUNTIME_MASK);
    } else {
        CHECK(!o->receiving && !irqStub.runtime.active && o->life.queue.phase == WfQueueOff);
        CHECK(!o->life.stream->count && !o->life.rx->pending && !rig.rxWrites);
        CHECK(hw.failed || !rig.rxMask);
    }
}
