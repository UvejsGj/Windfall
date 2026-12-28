// Call the KMDF handlers through their registered entry points. The host
// build replaces register access, WDF services and the DMA boundary only.
#pragma once
static int MxTestRead(void *context, unsigned reg, unsigned *v)
{
    if (reg == WfCause) return WfMxCause(context, v);
    if (reg == WF_HW_REV || reg == WF_HW_RF_ID) { *v = 0; return 1; }
    return WfMxRead(context, reg, v);
}

static int MxTestWrite(void *context, unsigned reg, unsigned v)
{
    if (reg == WfMask) return WfMxMask(context, v);
    if (reg == WfCause) return WfMxAck(context, v);
    if (reg == WfFlow) return v == 0x40030000u;
    return reg == WfBootCtrl || reg == WfContextAddr || reg == WfLoaderAddr ||
           reg == WfContextAddr + 4 || reg == WfLoaderAddr + 4 || reg == WfLoaderSize;
}

static void MxTestFence(void *context) { CHECK(context); }

static int MxFire(unsigned slot, unsigned message)
{
    CHECK(slot < 3 && !rig.inIsr);
    rig.inIsr = 1;
    int claimed = rig.interrupts.EvtInterruptIsr(irqStub.handles[slot], message);
    rig.inIsr = 0;
    return claimed;
}

static void TestMxCallbacks(void)
{
    WF_REPORT chip = MxHostIdentity();
    static const unsigned order[][3] = {
        {0,1,2},{0,2,1},{1,0,2},{1,2,0},{2,0,1},{2,1,0}
    };
    for (unsigned pass = 0; pass < RTL_NUMBER_OF(order); ++pass) {
        WDFDEVICE d = PrepareRig(Normal);
        CHECK(rig.created == 3);
        WF_VECTOR_SET v = WfOwner(d)->vectors;
        CHECK(WfMxAperture(&v));
        v.layout.pending = 0x2ff8;
        CHECK(!WfMxAperture(&v));
        v = WfOwner(d)->vectors;
        volatile LONG lost = 0;
        WF_MSIX_CSR s = {(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        memset(mxPage, 0, sizeof(mxPage));
        memset(mxWindow, 0, sizeof(mxWindow));
        mxWrites = 0;
        mxPage[0] = WF_HOST_OWN;
        MX_HOST_CSR(WfMsixFlowMask) = MX_HOST_CSR(WfMsixHwMask) = ~0u;
        unsigned offsets[] = {0x2880,0x2895,0x28a0,0x28a3,0x28a6,0x28a7,0x28b9,0x28bd};
        for (unsigned i = 0; i < RTL_NUMBER_OF(offsets); ++i) {
            CHECK(!WfMxVerify(&s) && !mxWrites);
            s.window[offsets[i] - 0x2800] = (UCHAR)(i < 2 ? 128 + i : 130);
        }
        CHECK(WfMxVerify(&s));
        for (unsigned i = 0; i < 3; ++i) {
            WF_VECTOR_SET bad = v;
            ++bad.slots[i].vector;
            CHECK(!NT_SUCCESS(WfStartupAssign(irqStub.primary, &bad, &s)));
            bad = v;
            ++bad.slots[i].level;
            CHECK(!NT_SUCCESS(WfStartupAssign(irqStub.primary, &bad, &s)));
            bad = v;
            ++bad.slots[i].affinity;
            CHECK(!NT_SUCCESS(WfStartupAssign(irqStub.primary, &bad, &s)));
            CHECK(!irqStub.csr && !mxWrites);
        }
        CHECK(NT_SUCCESS(WfStartupAssign(irqStub.primary, &v, &s)));
        CHECK(!NT_SUCCESS(WfStartupAssign(irqStub.primary, &v, &s)));
        MxHostReset(&s, &lost);
        CHECK(WfStartupBinding(irqStub.primary, &v, &s));
        for (unsigned i = 0; i < 3; ++i) {
            WF_VECTOR_SET bad = v;
            ++bad.slots[i].vector;
            CHECK(!WfStartupBinding(irqStub.primary, &bad, &s));
            bad = v;
            ++bad.slots[i].group;
            CHECK(!WfStartupBinding(irqStub.primary, &bad, &s));
            WDFINTERRUPT saved = irqStub.handles[i];
            irqStub.handles[i] = NULL;
            CHECK(!WfStartupBinding(irqStub.primary, &v, &s));
            irqStub.handles[i] = saved;
        }
        WF_MSIX_CSR wrong = s;
        CHECK(!WfStartupBinding(irqStub.primary, &v, &wrong) && !mxWrites);
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteConfigured);
        CHECK(WfStartupBinding(irqStub.primary, &v, &s));
        MxHostCheckRoutes();
        CHECK(WfMxConfirm(&s, MxHostDelay));
        mxWrites = 0;
        s.ready = 1;
        CHECK(!WfStartupBinding(irqStub.primary, &v, &s));
        WF_CYCLE *c = &irqStub.cycle;
        c->phase = WfPrepared;
        c->board.start = (WF_START_IO){&s, MxTestRead, MxTestWrite, MxTestFence};
        c->memory.stage.owner = &c->memory.rx;
        c->memory.stage.ready = 1;
        c->memory.rx.count = WfRxBlockCount;
        c->memory.rx.prepared = WF_RX_SEED;
        for (unsigned i = 0; i < 3; ++i) {
            unsigned slot = order[pass][i];
            CHECK(!MxFire(slot, slot) && !mxWrites);
            CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptEnable(irqStub.handles[slot], d)));
            CHECK(irqStub.enabled == (i == 2));
        }
        CHECK(c->phase == WfServing && c->memory.stage.published);
        MX_HOST_CSR(WfMsixAuto) = 7;
        MX_HOST_CSR(WfMsixHw) = WF_CAUSE_ALIVE | 2u;
        CHECK(!MxFire(2, 0) && MX_HOST_CSR(WfMsixAuto) == 7);
        CHECK(MxFire(2, 2) && c->irq.pending == WF_CAUSE_ALIVE);
        CHECK(MX_HOST_CSR(WfMsixAuto) == 3 && MX_HOST_CSR(WfMsixHw) == 2u && !rig.irqQueued);
        CHECK(WfMxVerify(&s));
        c->irq.state = WfIdentified;
        c->irq.pending = 0;
        irqStub.runtime.active = 1;
        CHECK(WfMxMask(&s, WF_RUNTIME_MASK));
        CHECK(!WfMxWrite(&s, WfMsixAuto, 7) && !WfMxWrite(&s, WfMsixHw, 2u));
        MX_HOST_CSR(WfMsixFlow) = WF_MX_RX | 2u;
        if (pass < 2) MX_HOST_CSR(WfMsixFlow) |= WF_MX_FLOW_ERROR;
        if (pass >= 2 && pass < 4) MX_HOST_CSR(WfMsixHw) |= 8u;
        unsigned first = order[pass][0];
        CHECK(MxFire(first, first) && rig.irqQueued);
        CHECK(irqStub.runtime.fatal == (unsigned)(pass < 4));
        CHECK(MX_HOST_CSR(WfMsixFlow) == 2u && MX_HOST_CSR(WfMsixHw) == 2u);
        for (unsigned i = 1; i < 3; ++i) {
            unsigned slot = order[pass][i];
            CHECK(!MxFire(slot, slot));
        }
        CHECK(!MX_HOST_CSR(WfMsixAuto) && WfMxVerify(&s));
        CHECK(!WfMxResetAck(&s));
        MX_HOST_CSR(WfMsixHw) |= 4u;
        CHECK(WfMxResetAck(&s) && MX_HOST_CSR(WfMsixHw) == 2u);
        for (unsigned i = 0; i < 3; ++i) {
            unsigned slot = order[pass][2-i];
            CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptDisable(irqStub.handles[slot], d)));
            unsigned writes = mxWrites;
            CHECK(!MxFire(0, 0) && writes == mxWrites);
        }
        CHECK(!irqStub.connected && !irqStub.enabled && irqStub.retired);
        mxPage[0] = pass & 1u ? 0 : ~0u;
        unsigned writes = mxWrites;
        CHECK(!WfMxMask(&s, WF_RUNTIME_MASK) && lost && writes == mxWrites);
        CHECK(!WfMxWrite(&s, WfMsixAuto, 1) && writes == mxWrites);
        mxDevice.lost = NULL;
        ReleaseRig(d);
    }
    // Disconnection before the last enable, or routing changed after
    // verification. Neither path may publish the context address.
    for (unsigned fault = 0; fault < 21; ++fault) {
        WDFDEVICE d = PrepareRig(Normal);
        volatile LONG lost = 0;
        WF_MSIX_CSR s = {(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        mxPage[0] = WF_HOST_OWN;
        mxWrites = 0;
        CHECK(NT_SUCCESS(WfStartupAssign(irqStub.primary, &WfOwner(d)->vectors, &s)));
        MxHostReset(&s, &lost);
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteConfigured);
        CHECK(WfMxConfirm(&s, MxHostDelay));
        mxWrites = 0;
        s.ready = 1;
        CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptEnable(irqStub.handles[1], d)));
        CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptEnable(irqStub.handles[2], d)));
        switch (fault) {
        case 0: CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptDisable(irqStub.handles[1], d))); break;
        case 1: mxPage[0] |= 2; break;
        case 2: mxPage[9] |= 8; break;
        case 3: mxPage[9] &= ~1u; break;
        case 4: mxPage[0x28 / 4]++; break;
        case 5: mxPage[0x9c / 4]++; break;
        case 6: mxPage[3] = 1; break;
        case 7: mxPage[8] = 0x80; break;
        case 8: MX_HOST_CSR(0x2804) ^= 1; break;
        case 9: MX_HOST_CSR(0x280c) ^= 8; break;
        case 10: MX_HOST_CSR(0x2800) = 1; break;
        case 11: MX_HOST_CSR(0x2808) = 4; break;
        case 12: mxPage[0] |= 1u << 30; break;
        default: s.window[mxOffsets[fault - 13] - 0x2800] ^= 1; break;
        }
        CHECK(!NT_SUCCESS(rig.interrupts.EvtInterruptEnable(irqStub.primary, d)));
        CHECK(!irqStub.enabled && irqStub.retired && !mxWrites && !MxFire(1, 1));
        if (fault) CHECK(s.failed && !WfMxLaunchable(&s) && !WfMxMask(&s, 0) && !mxWrites);
        CHECK(!irqStub.cycle.memory.stage.published);
        if (fault) CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptDisable(irqStub.handles[1], d)));
        CHECK(NT_SUCCESS(rig.interrupts.EvtInterruptDisable(irqStub.handles[2], d)));
        mxDevice.lost = NULL;
        ReleaseRig(d);
    }
    puts("PASS: KMDF MSI-X callbacks, six enable and disable orders. RAM only.");
    puts("PASS: 21 interrupted or invalid final enables. No context published.");
}
