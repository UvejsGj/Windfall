#pragma once
#include "controller.h"

// Ordinary RAM only. Values, ordering checks and simulated side effects
// are independent of the power implementation's masks.
typedef struct {
    unsigned regs[0x244 / 4];
    unsigned accesses, failAt, dead, invalid, writes, resets, masks, stops, mail;
    unsigned denyOwner, stuckMaster, stuckReset, stuckClock, stuckInit, stuckMask;
    unsigned changeAfterReset, foreignAfterReset, delayed, pending, elapsed;
    unsigned loseDuringStop, clockStaysOn;
} POWER_FIXTURE;

static POWER_FIXTURE powerFixture;

static void PowerDefaults(void)
{
    memset(&powerFixture, 0, sizeof(powerFixture));
    powerFixture.regs[0x28 / 4] = 0x371;
    powerFixture.regs[0x9c / 4] = 0x10d000;
    powerFixture.regs[0x100 / 4] = 0x100;
    powerFixture.regs[0x240 / 4] = 0x3456;
    powerFixture.regs[0x3c / 4] = 0x400;
    powerFixture.regs[0x24 / 4] = 0x08000000;
}

static int PowerAccess(POWER_FIXTURE *f, unsigned offset)
{
    if (f->dead || offset > 0x240 || offset % 4) {
        ++f->invalid;
        return 0;
    }
    if (++f->accesses == f->failAt) f->dead = 1;
    return !f->dead;
}

static int PowerRead(void *context, unsigned offset, unsigned *value)
{
    POWER_FIXTURE *f = context;
    if (!PowerAccess(f, offset)) return 0;
    if (offset == 0x20 && f->pending && !--f->pending) f->regs[8] |= 0x100;
    *value = f->regs[offset / 4];
    return 1;
}

static int PowerWrite(void *context, unsigned offset, unsigned before, unsigned value)
{
    POWER_FIXTURE *f = context;
    if (!PowerAccess(f, offset)) return 0;
    unsigned *reg = &f->regs[offset / 4];
    ++f->writes;
    if (offset != 0x88 && offset != 0xc && before != *reg) ++f->invalid;
    switch (offset) {
    case 0:
        if (value & 0x43000082u) ++f->invalid;
        if (f->denyOwner) return 1;
        break;
    case 0x88:
        if (value != 32 || !(f->regs[0] & 0x400000)) ++f->invalid;
        ++f->mail;
        break;
    case 0xc:
        if (value) ++f->invalid;
        ++f->masks;
        if (f->stuckMask) value = 1;
        break;
    case 0x20:
        if (value & 0x80) {
            if (!(*reg & 0x100) || f->stops <= f->resets) ++f->invalid;
            ++f->resets;
            if (!f->stuckReset) value = 0;
            f->regs[0] = f->foreignAfterReset ? 0x02000000 : 0;
            if (f->changeAfterReset) ++f->regs[0x28 / 4];
        } else {
            if (!(value & 0x200) || f->masks <= f->stops || f->regs[3]) ++f->invalid;
            ++f->stops;
            if (f->loseDuringStop) f->regs[0] = 0x2000000;
            if (!f->stuckMaster) {
                if (f->delayed) f->pending = 4;
                else value |= 0x100;
            }
        }
        break;
    case 0x24:
        if (value & 4) {
            if (f->resets < 1 || f->mail < 2) ++f->invalid;
            if (!f->stuckClock) value |= 1;
        } else if (f->stuckInit) value |= 4;
        else if (!f->clockStaysOn) value &= ~1u;
        break;
    case 0x3c: case 0x100: case 0x240: break;
    default: ++f->invalid; return 0;
    }
    *reg = value;
    return 1;
}

static void PowerDelay(unsigned us)
{
    if (us != 10 && us != 1000 && us != 5000) ++powerFixture.invalid;
    powerFixture.elapsed += us;
}

static int ControllerTests(const unsigned char *original)
{
    unsigned char pci[WF_PCI_BYTES];
    memcpy(pci, original, sizeof(pci));
    pci[4] = 2;
    WfStore32(pci + 16, 0x4004);
    WfStore32(pci + 20, 1);
    const WF_U64 raw = 0x100004000ULL;
    CHECK(WfControlResource(pci, 48, 1, raw, 0x8000, 0x4000));
    CHECK(!WfControlResource(pci, 47, 1, raw, 0x8000, 0x4000));
    CHECK(!WfControlResource(pci, 48, 1, 0x4000, 0x8000, 0x4000));
    CHECK(!WfControlResource(pci, 48, 2, raw, 0x8000, 0x4000));
    CHECK(!WfControlResource(pci, 48, 1, raw, 0x8001, 0x4000));
    CHECK(!WfControlResource(pci, 48, 1, raw, 0x8000, 512));
    CHECK(!WfControlResource(pci, 48, 1, raw, 0x8000, 0x3000));
    CHECK(!WfControlResource(pci, 48, 1, raw, ~0xfffULL, 0x4000));
    pci[16] |= 8;
    CHECK(!WfControlResource(pci, 48, 1, raw, 0x8000, 0x4000));
    pci[16] = 4;
    CHECK(!WfControlChange(0x28, 0, 1));
    CHECK(!WfControlChange(0x9c, 0, 1));
    CHECK(!WfControlChange(0x20, 0, 0x80));
    CHECK(!WfControlChange(0x20, 2, 0x202));
    CHECK(!WfControlChange(0x0c, 0, 1));
    CHECK(!WfControlChange(0, 0, 2));
    CHECK(!WfControlChange(0x24, 0, 0x08000000));
    CHECK(!WfControlChange(0x118, 0, 0));
    CHECK(!WfControlChange(0x1c80, 0, 128));
    CHECK(!WfControlReadable(0x118) && !WfControlReadable(0x1c80));
    POWER_FIXTURE *f = &powerFixture;
    const WF_POWER_BUS bus = {f, PowerRead, PowerWrite, PowerDelay};
    WF_POWER p = {0};
    PowerDefaults();
    for (unsigned cmd = 0; cmd < 8; ++cmd) {
        if (cmd == 2) continue;
        pci[4] = (unsigned char)cmd;
        CHECK(!WfPowerEnter(&p, &bus, pci, 48) && !f->accesses);
    }
    pci[4] = 2;
    unsigned points = 0;
    for (unsigned cycle = 0; cycle < 128; ++cycle) {
        f->delayed = 1;
        unsigned prior = f->accesses;
        CHECK(WfPowerEnter(&p, &bus, pci, 48));
        CHECK(p.phase == WfPowerActive && WfRxTarget(&p.identity));
        CHECK(!WfPowerEnter(&p, &bus, pci, 48));
        CHECK(f->regs[0x100 / 4] == 0x800100 && f->regs[0x240 / 4] == 0xffff3456);
        CHECK(f->regs[0x3c / 4] == 0x402 && f->regs[0x24 / 4] == 0x08000005);
        CHECK(WfPowerExit(&p, &bus) && WfPowerExit(&p, &bus));
        CHECK(p.phase == WfPowerOff && !p.identity.size && !f->invalid);
        CHECK(f->regs[0x24 / 4] == 0x08000000 && !f->regs[3]);
        CHECK(f->resets == 2 * (cycle + 1) && f->resets == f->stops);
        if (!cycle) points = f->accesses;
        CHECK(points == f->accesses - prior);
    }
    CHECK(points > 40 && f->elapsed == 128 * 10060);
    // Every access in a successful D0 cycle can become the final one.
    for (unsigned i = 1; i <= points; ++i) {
        PowerDefaults();
        memset(&p, 0, sizeof(p));
        f->delayed = 1;
        f->failAt = i;
        if (WfPowerEnter(&p, &bus, pci, 48)) CHECK(!WfPowerExit(&p, &bus));
        CHECK(p.phase == WfPowerLost && !p.identity.size);
        CHECK(!WfPowerExit(&p, &bus) && !WfPowerEnter(&p, &bus, pci, 48));
        CHECK(f->dead && !f->invalid && f->accesses == i);
    }
    for (unsigned i = 0; i < 19; ++i) {
        PowerDefaults();
        memset(&p, 0, sizeof(p));
        switch (i) {
        case 0: f->regs[0] = 0x02000000; break;
        case 1: f->regs[0] = 0x40000000; break;
        case 2: f->regs[0] = 2; break;
        case 3: f->regs[3] = 1; break;
        case 4: f->regs[9] |= 4; break;
        case 5: f->regs[0x28/4] = 0x430; break;
        case 6: f->regs[0x9c/4] = 0x10e000; break;
        case 7: f->regs[0] = 0xffffffffu; break;
        case 8: f->regs[0x28/4] = 0xa5a5a5a5u; break;
        case 9: f->denyOwner = 1; break;
        case 10: f->stuckMaster = 1; break;
        case 11: f->stuckReset = 1; break;
        case 12: f->stuckClock = 1; break;
        case 13: f->changeAfterReset = 1; break;
        case 14: f->foreignAfterReset = 1; break;
        case 15: f->stuckMask = 1; break;
        case 16: f->regs[8] = 0x80; break;
        case 17: f->regs[0] = 0x5a5a5a50; break;
        case 18: f->regs[9] |= 1; break;
        }
        CHECK(!WfPowerEnter(&p, &bus, pci, 48) && !p.identity.size);
        CHECK(!f->invalid && f->elapsed <= 35000);
        if (i < 9 || i >= 16) CHECK(!f->writes);
        if (i == 9 || i == 10 || i == 15) CHECK(!f->resets);
        if (i == 12) CHECK(f->resets == 2 && !(f->regs[9] & 4));
        unsigned last = f->accesses;
        CHECK(!WfPowerExit(&p, &bus) && f->accesses == last);
    }
    for (unsigned i = 0; i < 8; ++i) {
        PowerDefaults();
        memset(&p, 0, sizeof(p));
        CHECK(WfPowerEnter(&p, &bus, pci, 48));
        unsigned before = f->writes;
        switch (i) {
        case 0: f->stuckMaster = 1; break;
        case 1: f->stuckReset = 1; break;
        case 2: f->stuckInit = 1; break;
        case 3: f->regs[0] = 0; break;
        case 4: f->regs[0x9c/4]++; break;
        case 5: f->regs[0] |= 0x02000000; break;
        case 6: f->loseDuringStop = 1; break;
        case 7: f->clockStaysOn = 1; break;
        }
        CHECK(!WfPowerExit(&p, &bus) && !p.identity.size && p.phase == WfPowerBlocked);
        if (!i || i == 6) CHECK(f->resets == 1);
        if (i >= 3 && i <= 5) CHECK(f->writes == before);
        CHECK(!f->invalid);
    }
    printf("PASS: 128 controller power cycles, removal at %u access points and 27 fault scenarios.\n", points);
    return 0;
}
