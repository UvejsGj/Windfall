#pragma once
#ifdef _KERNEL_MODE
#error The controller model runs in the host process only.
#endif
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
