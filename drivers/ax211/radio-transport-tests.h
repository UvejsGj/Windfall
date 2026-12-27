// Windows console harness only. Exercise the real boot transport through
// the registered callbacks. All addresses below refer to invented IOVAs.
#include "startup-host.h"

enum {
    PortOk, PortBacklog, PortRace, PortReuse, PortFlag, PortOverrun,
    PortBadLength, PortDuplicate, PortBadSuffix, PortStatus, PortRestart,
    PortEarlyInit, PortWrongSequence, PortWrongGroup, PortMissingInit,
    PortRepeatInit, PortBadAck, PortShortInfo, PortDenied, PortNoReply,
    PortLate, PortClockBack, PortFatal, PortRemoved, PortBadMapping,
    PortNoMac, PortWriteFailed, PortChangedTag, PortRegression, PortBadAlive,
    PortStalePnvm, PortExtraReply, PortZeroTag, PortHighTag, PortMccChanged,
    PortNoRegion, PortNoSource, PortLegacyIr, PortEnd
};

static struct {
    WF_HOST_POOL pool;
    WF_START_MEMORY memory;
    WF_SHUTDOWN mac;
    unsigned fault, power, address, commands, bells, gone, phase, waits;
} card;

static int CardAllocate(void *ctx, unsigned bytes, WF_BLOCK *out)
{
    WF_U64 logical = WfDmaAddress(card.pool.count);
    if (!HostTake(ctx, bytes, out)) return 0;
    out->logical = logical;
    return 1;
}

static int CardRead(void *ctx, unsigned reg, unsigned *v)
{
    CHECK(ctx == &card && !card.gone);
    if (reg == WfPowerCsr) *v = card.power;
    else if (reg == WfInterfaceCsr) *v = WF_HOST_OWN;
    else if (reg == WfInterruptMask) *v = 0;
    else if (reg == WfCause) *v = card.fault == PortFatal && card.bells ? WF_CAUSE_FATAL : 0;
    else return 0;
    return 1;
}

static int CardPower(void *ctx, unsigned reg, unsigned v)
{
    CHECK(ctx == &card && !card.gone && reg == WfPowerCsr && (card.power ^ v) == WfMacRequest);
    card.power = v;
    return 1;
}

static void CardDelay(unsigned us) { CHECK(us == 2 || us == 1000); }
static WF_U64 CardClock(void *ctx) { CHECK(ctx == &card); return rig.time; }
static int CardMapped(void *ctx) { CHECK(ctx == &card); return !card.gone; }

static unsigned short *CardHead(void) { return (unsigned short *)card.memory.rx.cpu[WfHeads]; }
static WF_RX_CD *CardCd(void) { return (WF_RX_CD *)card.memory.rx.cpu[WfCompletions]; }

static void CardFence(void *ctx)
{
    CHECK(ctx == &card);
    if (card.bells && *CardHead() == 2) {
        if (card.fault == PortChangedTag && ++card.phase == 3) CardCd()[1].id = 11;
        if (card.fault == PortRegression) *CardHead() = 1;
    }
}

// Completions deliberately cross slab boundaries and use nonsequential IDs.
static UCHAR *CardPage(unsigned tag)
{
    unsigned slot = (*CardHead())++;
    CHECK(tag && tag <= WF_RX_SEED && slot < WF_RX_SEED);
    CardCd()[slot].id = (unsigned short)tag;
    return card.memory.rx.cpu[WfSlab0 + (tag - 1) / 16] + ((tag - 1) % 16) * WF_RX_PAGE;
}

static void CardRecord(UCHAR *p, unsigned body, UCHAR code, UCHAR group, UCHAR seq, UCHAR flags)
{
    WfStore32(p, body + 4);
    p[4] = code; p[5] = group; p[6] = seq; p[7] = flags;
}

static void CardCalibration(void)
{
    if (card.fault == PortNoReply || card.fault == PortLate || card.fault == PortRemoved) return;
    if (rig.profile & 1u) CardRecord(CardPage(90), 0, 33, 10, 0, 128);
    UCHAR *p = CardPage(128);
    CardRecord(p, 0, 33, 10, 0, 128);
    CardRecord(p + 64, 4, 0xfe, 12, 0, 128);
    WfStore32(p + 128, 0x55550000);
    switch (card.fault) {
    case PortReuse: CardCd()[1].id = 17; break;
    case PortZeroTag: CardCd()[1].id = 0; break;
    case PortHighTag: CardCd()[1].id = 129; break;
    case PortFlag: CardCd()[1].flags = 1; break;
    case PortOverrun: *CardHead() = 129; break;
    case PortBadLength: WfStore32(p + 64, 4092); break;
    case PortDuplicate: memcpy(p + 128, p + 64, 12); break;
    case PortBadSuffix: WfStore32(p + 128, 0); p[4095] = 1; break;
    case PortStatus: p[72] = 1; break;
    case PortRestart: p[4] = 1; p[5] = 0; break;
    case PortEarlyInit: p[4] = 4; p[5] = 0; break;
    case PortClockBack: --rig.time; break;
    default: break;
    }
}

static void CardPause(void *ctx)
{
    CHECK(ctx == &card && ++card.waits <= 2000);
    if (card.fault == PortRemoved) card.gone = 1;
    else if (card.fault == PortLate || card.fault == PortMissingInit) rig.time = mockPort.deadline;
    else CHECK(card.fault == PortNoReply); // deliberately frozen clock
}

static void CardCommand(unsigned slot)
{
    static const UCHAR codes[] = {3,0,2,200}, groups[] = {2,12,12,1};
    const WF_BLOCK *b = &card.memory.stage.block[WfCommands];
    const UCHAR *ring = b->handle, *tfd = ring + slot * 256u;
    unsigned pos = 32768 + slot * 128u;
    const UCHAR *cmd = ring + pos;
    CHECK(slot < 4 && WfDword(tfd) == (slot == 3 ? 0x140002u : 0x0c0001u));
    CHECK(HostQword(tfd + 4) == b->logical + pos);
    if (slot == 3) CHECK(tfd[12] == 16 && !tfd[13] && HostQword(tfd+14) == b->logical + pos + 64);
    for (unsigned j = slot == 3 ? 22 : 12; j < 256; ++j) CHECK(!tfd[j]);
    CHECK(cmd[0] == codes[slot] && cmd[1] == groups[slot] && cmd[2] == slot && !cmd[3]);
    CHECK(WfDword(cmd + 4) == (slot == 3 ? 28u : 4u));
    CHECK(WfDword(cmd + 8) == (slot == 3 ? 0x105a5au : slot ? 0u : 2u));
    for (unsigned j = 12; j < 128; ++j) CHECK(!cmd[j]);
    UCHAR *r = CardPage(1 + 16 * (slot + 2));
    unsigned body = slot == 2 ? 468 : slot == 3 ? 460 : 0;
    CardRecord(r, body, codes[slot], groups[slot], (UCHAR)slot, 0);
    if (!slot) {
        if (card.fault == PortWrongSequence) r[6] = 1;
        if (card.fault == PortWrongGroup) r[5] = 3;
        if (card.fault == PortBadAck) { r[0] = 8; r[8] = 1; }
        if (card.fault == PortStalePnvm) CardRecord(r + 64, 4, 0xfe, 12, 0, 128);
    } else if (slot == 1) {
        if (card.fault == PortMissingInit) return;
        if (rig.profile == 1) {
            memcpy(CardPage(11), r, 8);
            CardRecord(r, 0, 4, 0, 0, 128);
        } else CardRecord(rig.profile == 2 ? CardPage(11) : r + 64, 0, 4, 0, 0, 128);
        if (card.fault == PortRepeatInit) CardRecord(r + 128, 0, 4, 0, 0, 128);
    } else if (slot == 2) {
        r[16] = r[20] = r[24] = r[28] = 1;
        r[32] = 110; r[56] = 11; r[57] = 1;
        if (card.fault == PortLegacyIr) r[56] = 9;
        if (card.fault == PortShortInfo) WfStore32(r, 468);
    } else {
        r[12] = 'S'; r[13] = 'U'; r[20] = 5;
        r[24] = 110; r[48] = 9; r[49] = 1;
        if (card.fault == PortMccChanged) CardRecord(r + 512, 4, 0xc9, 0, 0, 128);
        if (card.fault == PortNoRegion) r[12] = r[13] = '0';
        if (card.fault == PortNoSource) r[20] = 8;
        if (card.fault == PortDenied) r[48] = 0;
        if (card.fault == PortExtraReply) memcpy(CardPage(4), r, 468);
    }
}

static int CardWrite(void *ctx, unsigned reg, unsigned v)
{
    CHECK(ctx == &card && !card.gone && (card.power & WfMacRequest));
    CHECK(WfPortAllowsWrite(&mockPort, reg, v));
    CHECK(!WfPortAllowsWrite(&mockPort, reg, v + 1u));
    CHECK(!WfPortAllowsWrite(&mockPort, WfPrphWriteData, 3));
    CHECK(!WfPortAllowsWrite(&mockPort, WfRxProducer, WF_RX_SEED));
    if (reg == WfPrphWriteAddress) {
        CHECK(!card.address && v == 0x03d05c04);
        card.address = v;
        if (card.fault == PortRace) *CardHead() = 2;
    } else if (reg == WfPrphWriteData) {
        CHECK(card.address && v == 0x100000 && !card.bells);
        ++card.bells;
        const WF_BLOCK *b = &card.memory.stage.block[WfScratch];
        const UCHAR *s = b->handle;
        const WF_PROFILE *f = &profiles.profiles[rig.profile];
        CHECK(HostQword(s+16) == b->logical + 4096 && WfDword(s+24) == f->bytes[0]+f->bytes[1]);
        for (unsigned i = 0; i < 2; ++i) {
            unsigned pos = 8192 + i * 16384;
            CHECK(HostQword(s + 4096 + i*8) == b->logical + pos);
            CHECK(!memcmp(s + pos, source.pnvm + f->offset[i], f->bytes[i]));
            for (unsigned j = f->bytes[i]; j < 16384; ++j) CHECK(!s[pos+j]);
        }
        for (unsigned j = 4112; j < 8192; ++j) CHECK(!s[j]);
        if (card.fault == PortWriteFailed) return 0;
        CardCalibration();
    } else {
        CHECK(reg == 0x460 && card.bells == 1 && v == card.commands + 1u && v <= 4);
        ++card.commands;
        CardCommand(v - 1u);
    }
    return 1;
}

static void CardStart(const WF_REPORT *chip, const WF_ALIVE *alive)
{
    unsigned fault = card.fault;
    memset(&card, 0, sizeof(card));
    card.fault = fault;
    card.pool.failAt = ~0u;
    card.power = WF_INIT_DONE | (fault == PortNoMac ? 0 : WF_CLOCK_READY);
    WF_ALLOCATOR a = {&card.pool, CardAllocate, HostDrop, MAXULONG, WF_RX_PAGE};
    CHECK(WfPrepareMemory(&card.memory, chip, &a, HostView, source.image, source.imageBytes));
    card.memory.stage.published = 1;
    UCHAR *p = CardPage(17);
    CardRecord(p, 144, 1, 0, 0, 128);
    p[8] = 0xfe; p[9] = 0xca;
    memcpy(p+8+WF_ALIVE_SKU, alive->sku, sizeof(alive->sku));
    WF_ALIVE decoded;
    CHECK(WfRxTakeAlive(&card.memory.rx, 0, 6, &decoded));
    CHECK(!memcmp(&decoded, alive, sizeof(decoded)));
    if (fault == PortBacklog) *CardHead() = 2;
    if (fault == PortBadAlive) CardCd()[0].id = 18;
    if (fault == PortBadMapping) ++card.memory.stage.block[WfScratch].logical;
    card.mac = (WF_SHUTDOWN){&card, CardRead, CardPower, CardDelay};
    memset(&mockPort, 0, sizeof(mockPort));
    mockPort.io = (WF_RADIO_PORT){&card.memory, HostView, &card.mac, &card, CardClock,
                                  CardMapped, CardFence, CardPause, CardWrite};
}

static void CardStop(void)
{
    CHECK(!(card.power & WfMacRequest));
    if (!card.fault) {
        CHECK(mockPort.phase == WfPortDone && card.commands == 4 && card.bells == 1);
    } else {
        CHECK(mockPort.phase == WfPortFailed);
        if (card.fault == PortRace || card.fault == PortBacklog || card.fault == PortBadMapping ||
            card.fault == PortBadAlive || card.fault == PortNoMac) CHECK(!card.bells);
        if (card.fault == PortNoReply) CHECK(card.waits == 2000);
        if (card.fault == PortMissingInit) CHECK(card.commands == 2 && card.waits == 1);
    }
    WF_PNVM_ID fence;
    CHECK(!WfPortIssue(&mockPort, 999, ~0ULL, source.pnvm, (WF_PROFILE_COPY){1,2}, &fence));
    CHECK(fence == ~0ULL);
    CHECK(WfReleaseMemory(&card.memory, 1, 1) && !card.pool.count && !card.pool.errors);
    memset(&mockPort, 0, sizeof(mockPort));
}
