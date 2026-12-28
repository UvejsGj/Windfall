// Faults target the same inline register operations used in the physical
// backend, with no WDK imports or handles to a Windows device.
#pragma once
static WF_REPORT MxHostIdentity(void)
{
    WF_REPORT identity;
    UCHAR pci[256] = {0};
    CHECK(BusRead(&rig, PCI_WHICHSPACE_CONFIG, pci, 0, sizeof(pci)) == 256);
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x370, 0x10d000, &identity));
    return identity;
}

static void MxHostCheckRoutes(void)
{
    CHECK(mxDevice.byteWrites == 8 && mxDevice.requests == 1 && mxDevice.releases == 1);
    CHECK(mxPage[9] == 5 && mxDevice.delay == 2 && mxDevice.mode == 0x02000000);
    CHECK(MX_HOST_CSR(0x2804) == ~0u && MX_HOST_CSR(0x280c) == ~0u);
    CHECK(!MX_HOST_CSR(0x2800) && !MX_HOST_CSR(0x2808));
    for (unsigned n = 0x2880; n < 0x28c0; ++n) {
        unsigned expected = 0x55;
        for (unsigned i = 0; i < RTL_NUMBER_OF(mxOffsets); ++i)
            if (n == mxOffsets[i]) expected = i < 2 ? 128 + i : 130;
        CHECK(((PUCHAR)mxWindow)[n - 0x2800] == expected);
    }
}

static void TestMxProvision(void)
{
    WF_REPORT chip = MxHostIdentity();
    volatile LONG lost = 0;
    WF_MSIX_CSR s = {(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
    unsigned operations = 0, samples = 0, checks = 0;
    for (unsigned boot = 0; boot < 64; ++boot) {
        MxHostReset(&s, &lost);
        if (boot & 1) mxDevice.mode = 0x02000000;
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteConfigured);
        if (!boot) {
            operations = mxDevice.steps;
            samples = mxDevice.controllerSamples;
        }
        CHECK(!lost && !s.ready && s.phase == WfMxProgrammed && !WfMxLaunchable(&s));
        CHECK(mxDevice.modeWrites == (unsigned)!(boot & 1));
        MxHostCheckRoutes();
        CHECK(!WfMxSetMode(&s, &chip));
        CHECK(WfMxConfirm(&s, MxHostDelay));
        if (!boot) checks = mxDevice.steps - operations;
        CHECK(mxDevice.requests == 2 && mxDevice.releases == 2 && mxDevice.byteWrites == 8);
        CHECK(mxDevice.modeWrites == (unsigned)!(boot & 1) && mxDevice.readbacks == 4);
        CHECK(s.phase == WfMxRouted && WfMxLaunchable(&s));
        unsigned before = mxWrites;
        CHECK(!WfMxConfirm(&s, MxHostDelay) && before == mxWrites);
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteUncertain && before == mxWrites);
        CHECK(!WfMxMask(&s, WF_RUNTIME_MASK) && before == mxWrites && !s.failed);
        s.ready = 1;
        s.hw = s.fh = 1;
        WfMxInvalidate(&s, WfMxResetting);
        CHECK(!s.ready && !s.hw && !s.fh && !WfMxLaunchable(&s));
    }
    CHECK(operations > 100 && operations < 1024 && checks >= 50 && checks < operations);
    for (unsigned i = 1; i <= checks + 12; ++i) {
        lost = 0;
        s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        MxHostReset(&s, &lost);
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteConfigured);
        if (i <= checks) mxDevice.removeAt = mxDevice.steps + i;
        else switch (i - checks) {
        case 1: mxDevice.mode = 0; break;
        case 2: mxDevice.mode = 0x01000000; break;
        case 3: mxDevice.modeDrift = 4; break;
        case 4: mxDevice.mode = 0x02000001; break;
        case 5: mxDevice.keepClock = 1; break;
        case 6: mxDevice.sleep = 1; break;
        case 7: MX_HOST_CSR(0x2800) = 1; break;
        case 8: MX_HOST_CSR(0x2808) = 4; break;
        case 9: MX_HOST_CSR(0x2804) ^= 1; break;
        case 10: mxPage[9] |= 8; break;
        case 11: mxPage[0x28 / 4]++; break;
        case 12: s.window[0x80] ^= 1; break;
        }
        CHECK(!WfMxConfirm(&s, MxHostDelay));
        CHECK(!s.ready && s.failed && s.phase == WfMxRejected);
        CHECK(mxDevice.byteWrites == 8 && mxDevice.modeWrites == 1);
        if (i <= checks) CHECK(lost && mxDevice.steps == mxDevice.removeAt);
        else if (i - checks <= 4) CHECK(!lost && mxDevice.releases == 2 && mxPage[9] == 5);
        else if (i - checks > 6) CHECK(mxDevice.requests == 1);
        unsigned writes = mxWrites;
        CHECK(!WfMxConfirm(&s, MxHostDelay) && !WfMxLaunchable(&s) && writes == mxWrites);
    }
    printf("PASS: %u removal points and 12 mode or route faults before mapping. RAM only.\n", checks);
    CHECK(samples >= 48 && samples < operations);
    for (unsigned cut = 1; cut <= samples; ++cut) {
        lost = 0;
        s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        MxHostReset(&s, &lost);
        mxDevice.wrongSample = cut;
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteUncertain);
        CHECK(mxDevice.changed && mxDevice.controllerSamples == cut && s.failed);
        CHECK(!s.ready && !WfMxLaunchable(&s) && !WfMxMask(&s, 0));
    }
    printf("PASS: %u transient controller changes blocked all later register access. RAM only.\n", samples);
    // At every access boundary the simulated adapter can disappear. The
    // next register access after loss would fail in MxHostStep.
    for (unsigned cut = 1; cut <= operations; ++cut) {
        lost = 0;
        s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        MxHostReset(&s, &lost);
        mxDevice.removeAt = cut;
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteUncertain);
        CHECK(lost && !s.ready && s.failed && mxDevice.steps == cut);
        CHECK(!WfMxLaunchable(&s) && !WfMxVerify(&s));
    }
    for (unsigned i = 1; i <= RTL_NUMBER_OF(mxOffsets); ++i) {
        lost = 0;
        s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        MxHostReset(&s, &lost);
        mxDevice.corruptAt = i;
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteRefused);
        CHECK(mxDevice.byteWrites == i && !lost && !s.ready && !s.failed && WfMxMasked(&s));
        CHECK(mxDevice.releases == 1 && mxPage[9] == 5 && s.phase == WfMxRejected);
        MxHostReset(&s, &lost);
        mxDevice.foreign = i;
        CHECK(WfMxConfigure(&s, &chip, MxHostDelay) == WfRouteUncertain);
        CHECK(lost && s.failed && !s.ready && mxDevice.byteWrites == i && !mxDevice.releases);
    }
    for (unsigned fault = 0; fault < 26; ++fault) {
        lost = 0;
        s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        MxHostReset(&s, &lost);
        WF_REPORT sample = chip;
        switch (fault) {
        case 0: s.phase = WfMxCold; break;
        case 1: s.phase = WfMxRouted; break;
        case 2: s.ready = 1; break;
        case 3: sample.hardwareRevision = 0x430; break;
        case 4: sample.rfId ^= 0x1000; break;
        case 5: mxPage[0x28/4] ^= 1; break;
        case 6: mxPage[0x9c/4] ^= 1; break;
        case 7: mxPage[0] = 0; break;
        case 8: mxPage[0] |= 0x80; break;
        case 9: mxPage[9] |= 8; break;
        case 10: mxPage[9] &= ~1u; break;
        case 11: mxPage[8] = 0x80; break;
        case 12: mxPage[3] = 1; break;
        case 13: MX_HOST_CSR(0x2800) = 1; break;
        case 14: MX_HOST_CSR(0x2808) = 4; break;
        case 15: MX_HOST_CSR(0x2808) = 0x80; break;
        case 16: mxDevice.mode = 0x1000000; break;
        case 17: mxDevice.mode = 0x2000001; break;
        case 18: mxDevice.modeDrift = 2; break;
        case 19: mxDevice.modeDrift = 3; break;
        case 20: mxDevice.droppedWrite = 1; break;
        case 21: mxDevice.droppedWrite = 2; break;
        case 22: mxDevice.droppedWrite = 6; break; // UREG_CHICK data
        case 23: mxDevice.sleep = 1; break;
        case 24: mxDevice.keepClock = 1; break;
        case 25: mxDevice.mode = ~0u; break;
        }
        CHECK(WfMxConfigure(&s, &sample, MxHostDelay) != WfRouteConfigured);
        CHECK(!WfMxLaunchable(&s));
        if (fault <= 12) CHECK(!mxWrites);
        if (fault == 13) CHECK(MX_HOST_CSR(0x2800) == 1);
        if (fault == 14) CHECK(MX_HOST_CSR(0x2808) == 4);
        if (fault == 15) CHECK(MX_HOST_CSR(0x2808) == 0x80);
        if (fault == 23) CHECK(mxDevice.delay == 15002 && mxDevice.releases == 1);
        if (fault == 24) CHECK(s.failed && (mxPage[9] & 8));
        if (fault == 25) CHECK(lost && !mxDevice.releases);
    }
    mxDevice.lost = NULL;
    printf("PASS: AX211 routing after 64 resets, %u removal points and 42 injected faults. RAM only.\n",
           operations);
}
