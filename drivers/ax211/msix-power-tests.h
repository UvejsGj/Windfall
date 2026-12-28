// Join the controller fixture and register fixture at the real power bus
// boundary. The inert RAM controller loses routes during every reset.
#pragma once
#include "controller-host.h"

static int MxPowerRead(void *ctx, unsigned reg, unsigned *value)
{
    return WfMxPresent(ctx) && PowerRead(&powerFixture, reg, value);
}

static int MxPowerWrite(void *ctx, unsigned reg, unsigned before, unsigned value)
{
    WF_MSIX_CSR *s = ctx;
    mxPage[0] = powerFixture.regs[0];
    if (!WfMxPowerTransition(s, reg, before, value)) return 0;
    if (reg == 0x20 && (value & 0x80)) {
        CHECK(s->phase == WfMxResetting && !s->ready && !s->identity.size && !s->fh && !s->hw);
        mxDevice.mode = 0;
        memset(mxWindow, 0, sizeof(mxWindow));
        memset((PUCHAR)mxWindow + 0x80, 0x55, 64);
    }
    return PowerWrite(&powerFixture, reg, before, value);
}

static int MxPowerBegin(WF_MSIX_CSR *s, WF_POWER *power, unsigned fault)
{
    unsigned char pci[256] = {0};
    CHECK(BusRead(&rig, PCI_WHICHSPACE_CONFIG, pci, 0, sizeof(pci)) == 256);
    pci[4] = 6;
    PowerDefaults();
    powerFixture.regs[0x28 / 4] = 0x370;
    powerFixture.regs[9] = 0;
    CHECK(s->phase == WfMxCold && WfMxPresent(s));
    memset(&mxDevice, 0, sizeof(mxDevice));
    mxDevice.lost = s->lost;
    mxWrites = 0;
    // A valid-looking inherited setup must never satisfy the new boot.
    mxDevice.mode = 0x02000000;
    memset(mxWindow, 0, sizeof(mxWindow));
    for (unsigned i = 0; i < RTL_NUMBER_OF(mxOffsets); ++i)
        s->window[mxOffsets[i] - 0x2800] = (UCHAR)(i < 2 ? 128 + i : 130);
    MX_HOST_CSR(0x2804) = MX_HOST_CSR(0x280c) = ~0u;
    switch (fault) {
    case 1: MX_HOST_CSR(0x2804) ^= 1; break;
    case 2: MX_HOST_CSR(0x280c) ^= 1; break;
    case 3: powerFixture.stuckMaster = 1; break;
    case 4: powerFixture.stuckReset = 1; break;
    case 5: powerFixture.changeAfterReset = 1; break;
    case 6: powerFixture.foreignAfterReset = 1; break;
    case 7: powerFixture.stuckClock = 1; break;
    case 8: powerFixture.denyOwner = 1; break;
    }
    WF_POWER_BUS bus = {s, MxPowerRead, MxPowerWrite, PowerDelay};
    if (!WfPowerEnterCore(power, &bus, pci, WF_PCI_BYTES, 1)) return 0;
    CHECK(!powerFixture.invalid && powerFixture.resets == 1 && s->phase == WfMxResetting);
    CHECK(!mxDevice.mode && !mxWrites && s->window[0x80] == 0x55);
    memcpy(mxPage, powerFixture.regs, sizeof(powerFixture.regs));
    return 1;
}

static void MxPowerEnd(WF_MSIX_CSR *s, WF_POWER *power)
{
    WF_POWER_BUS bus = {s, MxPowerRead, MxPowerWrite, PowerDelay};
    CHECK(s->ready && s->phase == WfMxRouted && !s->failed);
    memcpy(powerFixture.regs, mxPage, sizeof(powerFixture.regs));
    CHECK(WfPowerExit(power, &bus));
    CHECK(power->phase == WfPowerOff && !powerFixture.invalid && powerFixture.resets == 2);
    CHECK(!s->ready && !WfMxLaunchable(s) && s->phase == WfMxResetting && !mxDevice.mode);
    WfMxInvalidate(s, WfMxCold);
}

static void TestMxPower(void)
{
    volatile LONG lost = 0;
    WF_MSIX_CSR s = {(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
    WF_POWER power = {0};
    for (unsigned i = 0; i < 64; ++i) {
        CHECK(MxPowerBegin(&s, &power, 0));
        CHECK(WfMxConfigure(&s, &power.identity, MxHostDelay) == WfRouteConfigured);
        CHECK(!WfMxLaunchable(&s) && WfMxConfirm(&s, MxHostDelay));
        CHECK(WfMxLaunchable(&s) && mxDevice.modeWrites == 1 && mxDevice.byteWrites == 8);
        s.ready = 1;
        CHECK(WfMxMask(&s, WF_START_MASK));
        CHECK(!WfMxPowerTransition(&s, 0x20, 0x300, 0x380) && s.ready);
        CHECK(WfMxMask(&s, 0));
        CHECK(!WfMxPowerTransition(&s, 0x20, 0, 0x80) && s.ready);
        MxPowerEnd(&s, &power);
    }
    for (unsigned i = 1; i <= 8; ++i) {
        WF_POWER broken = {0};
        s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
        CHECK(!MxPowerBegin(&s, &broken, i));
        CHECK(!mxWrites && !s.ready && !WfMxLaunchable(&s));
        CHECK(!mxDevice.requests && !mxDevice.byteWrites && !mxDevice.modeWrites);
    }
    // Both mask registers legitimately read as all ones. Losing the
    // adapter on either sample, or returning a disconnected owner value,
    // must prevent both stop and reset writes.
    for (unsigned op = 0; op < 2; ++op) {
        for (unsigned fault = 0; fault < 9; ++fault) {
            lost = 0;
            s = (WF_MSIX_CSR){(PUCHAR)mxPage, &lost, (PUCHAR)mxWindow};
            MxHostReset(&s, &lost);
            s.phase = WfMxRouted;
            s.ready = 1;
            MX_HOST_CSR(0x2804) = MX_HOST_CSR(0x280c) = ~0u;
            switch (fault) {
            case 0: mxPage[0] = 0; break;
            case 1: mxPage[0] = ~0u; break;
            case 2: mxPage[0] = 0xa5a5a5a0u; break;
            case 3: mxPage[0] |= 2; break;
            case 4: mxPage[0] |= 0x02000000; break;
            case 5: mxPage[0] |= 0x80; break;
            default: mxDevice.removeAt = fault - 5; break;
            }
            CHECK(!WfMxPowerTransition(&s, 0x20, op ? 0x300 : 0, op ? 0x380 : 0x200));
            CHECK(lost && !mxWrites && !WfMxPresent(&s));
        }
    }
    mxDevice.lost = NULL;
    puts("PASS: 18 ownership and removal faults before stop or reset. RAM only.");
    puts("PASS: 64 controller cycles with route loss and 8 failed starts. RAM only.");
}
