// RAM-only device behind the driver's register accessors. Independent
// physical offsets and values catch a shifted route or a wider write.
#pragma once
#if defined(_KERNEL_MODE) || !defined(WF_RADIO_HOST_TEST)
#error The routing fixture is for the Windows console harness only.
#endif
static ULONG mxPage[0x1c84 / sizeof(ULONG)];
static ULONG mxWindow[0xc0 / sizeof(ULONG)];
#define MX_HOST_CSR(reg) mxWindow[((reg) - 0x2800u) / sizeof(ULONG)]
static unsigned mxWrites;
static const unsigned mxOffsets[] = {0x2880,0x2895,0x28a0,0x28a3,0x28a6,0x28a7,0x28b9,0x28bd};
static struct {
    volatile LONG *lost;
    unsigned steps, removeAt, droppedWrite, requests, releases, delay;
    unsigned mode, readAddress, writeAddress, modeWrites, byteWrites;
    unsigned corruptAt, modeDrift, readbacks, sleep, keepClock, foreign;
    WF_U64 acknowledged[3];
    unsigned controllerSamples, wrongSample, changed;
} mxDevice;

static void MxHostStep(void)
{
    CHECK(!mxDevice.changed && (!mxDevice.lost || !*mxDevice.lost));
    if (++mxDevice.steps == mxDevice.removeAt) {
        CHECK(mxDevice.lost);
        *mxDevice.lost = 1;
    }
}

static void MxHostDelay(unsigned us)
{
    CHECK(us == 2 || us == 1000);
    mxDevice.delay += us;
}

static unsigned MxOffset(PULONG address)
{
    ULONG_PTR a = (ULONG_PTR)address;
    CHECK(!(a & 3u));
    if (a - (ULONG_PTR)mxWindow < sizeof(mxWindow))
        return 0x2800u + (unsigned)(a - (ULONG_PTR)mxWindow);
    CHECK(a - (ULONG_PTR)mxPage < sizeof(mxPage));
    return (unsigned)(a - (ULONG_PTR)mxPage);
}

static ULONG TestMxRead(PULONG address)
{
    unsigned reg = MxOffset(address);
    MxHostStep();
    if ((reg == 0x28 || reg == 0x9c || reg == 0x20) &&
        ++mxDevice.controllerSamples == mxDevice.wrongSample) {
        // One transient bad sample. Any following register access fails
        // the test even though RAM still contains the original identity.
        mxDevice.changed = 1;
        return *address ^ (reg == 0x20 ? 0x200u : 1u);
    }
    if (reg == 0x450) {
        CHECK(mxDevice.readAddress == 0x03d05c00 && (mxPage[9] & 8));
        mxDevice.readAddress = 0;
        if (++mxDevice.readbacks == mxDevice.modeDrift) return 0x1000000;
        return mxDevice.mode;
    }
    return *address;
}

static UCHAR TestMxByte(PUCHAR address)
{
    CHECK(address >= (PUCHAR)mxWindow + 0x80 && address <= (PUCHAR)mxWindow + 0xbf);
    MxHostStep();
    return *address;
}

static void TestMxRouteByte(PUCHAR address, UCHAR value)
{
    unsigned i = mxDevice.byteWrites++;
    CHECK(i < RTL_NUMBER_OF(mxOffsets) && address == (PUCHAR)mxWindow + (mxOffsets[i] - 0x2800));
    CHECK(value == (i < 2 ? 128 + i : 130));
    CHECK(mxDevice.mode == 0x02000000 && (mxPage[9] & 0x1du) == 13);
    CHECK(MX_HOST_CSR(0x2804) == ~0u && MX_HOST_CSR(0x280c) == ~0u);
    MxHostStep();
    if (++mxWrites == mxDevice.droppedWrite) return;
    *address = value;
    if (mxDevice.corruptAt == i + 1) *address ^= 1u;
    if (mxDevice.foreign == i + 1) mxPage[0] |= 1u << 30;
}

static void TestMxWrite(PULONG address, ULONG value)
{
    unsigned reg = MxOffset(address);
    MxHostStep();
    if (++mxWrites == mxDevice.droppedWrite) return;
    switch (reg) {
    case 0x2810:
        CHECK(value == 1 || value == 2 || value == 4);
        ++mxDevice.acknowledged[value == 1 ? 0 : value == 2 ? 1 : 2];
        *address &= ~value;
        break;
    case 0x2800: case 0x2808:
        *address &= ~value;
        break;
    case 0x2804: case 0x280c:
        *address = value;
        break;
    case 0x24:
        CHECK((*address ^ value) == 8);
        if (value & 8) {
            ++mxDevice.requests;
            *address = value | (mxDevice.sleep ? 16u : 0u);
        } else {
            ++mxDevice.releases;
            if (!mxDevice.keepClock) *address = value;
        }
        break;
    case 0x444: case 0x448:
        CHECK((mxPage[9] & 0x1d) == 13 && value == 0x03d05c00);
        if (reg == 0x444) mxDevice.writeAddress = value;
        else mxDevice.readAddress = value;
        break;
    case 0x44c:
        CHECK((mxPage[9] & 0x1d) == 13 && value == 0x02000000);
        CHECK(mxDevice.writeAddress == 0x03d05c00 && !mxDevice.modeWrites);
        mxDevice.writeAddress = 0;
        ++mxDevice.modeWrites;
        mxDevice.mode = value;
        break;
    default: CHECK(0);
    }
}

static void MxHostReset(WF_MSIX_CSR *s, volatile LONG *lost)
{
    memset(&mxDevice, 0, sizeof(mxDevice));
    memset(mxPage, 0, sizeof(mxPage));
    memset(mxWindow, 0, sizeof(mxWindow));
    mxDevice.lost = lost;
    mxWrites = 0;
    mxPage[0] = 0x00400000;
    mxPage[9] = 5;
    mxPage[0x28/4] = 0x370;
    mxPage[0x9c/4] = 0x10d000;
    memset((PUCHAR)mxWindow + 0x80, 0x55, 64);
    WfMxInvalidate(s, WfMxResetting);
}
