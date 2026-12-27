#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <wchar.h>
#include <stdio.h>
#include "session.h"
#include "firmware.h"
#include "link-status.h"
#include "pinned.h"

#define CHECK(condition) do { \
    ++checks; if (!(condition)) { fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

static unsigned checks;
#include "boot-tests.h"
static struct {
    unsigned maps, reads, unmaps, invalid;
    int deny;
    unsigned rev, rf;
    unsigned char window[WF_WINDOW];
} sim;

static unsigned char *SimMap(unsigned long long start)
{
    ++sim.maps;
    if (start != 0x1000) ++sim.invalid;
    return sim.deny ? NULL : sim.window;
}

static unsigned int SimRead(unsigned char *base, unsigned offset)
{
    ++sim.reads;
    if (base != sim.window) ++sim.invalid;
    if (offset == 0x28u) return sim.rev;
    if (offset == 0x9cu) return sim.rf;
    ++sim.invalid;
    return 0;
}

static void SimUnmap(unsigned char *base)
{
    if (base != sim.window) ++sim.invalid;
    ++sim.unmaps;
}

#include "rx-tests.h"
#include "packet-tests.h"
#include "transmit-tests.h"
#include "snapshot-tests.h"

static int SessionTests(unsigned char *pci)
{
    const WF_BUS bus = {SimMap, SimRead, SimUnmap};
    WF_SESSION session = {0};
    const WF_REPORT empty = {0};
    WF_IMAGE image = {0};
    image.mac = WF_MAC_TYPE;
    image.rf = WF_RF_TYPE;
    CHECK(WfStartSession(&session, &bus) == WfBadState);
    CHECK(WfPrepareSession(&session, &bus, pci, 47, 1, 0x1000, 4096) == WfBadResource);
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 2, 0x1000, 4096) == WfBadResource);
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 1, 0x1000, 159) == WfBadResource);
    pci[46] ^= 1;
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 1, 0x1000, 4096) == WfBadResource);
    pci[46] ^= 1;
    CHECK(!sim.maps && !sim.reads);
    sim.deny = 1;
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 1, 0x1000, 4096) == WfNoMapping);
    WfReleaseSession(&session, &bus);
    CHECK(!sim.unmaps && !sim.reads);
    sim.deny = 0;
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 1, 0x1000, 160) == WfOk);
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 1, 0x1000, 160) == WfBadState);
    CHECK(sim.maps == 2);
    sim.rev = 0xffffffffu;
    CHECK(WfStartSession(&session, &bus) == WfBadRead && sim.reads == 1);
    sim.rev = 0x370;
    sim.rf = 0xffffffffu;
    CHECK(WfStartSession(&session, &bus) == WfBadRead);
    CHECK(!memcmp(&session.snapshot, &empty, sizeof(empty)));
    sim.rf = 0x10d000;
    for (unsigned cycle = 0; cycle < 1000; ++cycle) {
        sim.rev = 0x370 + (cycle & 15);
        if (WfStartSession(&session, &bus) != WfOk ||
            !WfTypeMatch(&session.snapshot, &image) ||
            session.snapshot.hardwareRevision != sim.rev) return 1;
        WfSleepSession(&session);
        if (memcmp(&session.snapshot, &empty, sizeof(empty))) return 1;
    }
    CHECK(sim.reads == 2003 && sim.maps == 2);
    sim.rf = 0x10e000;
    CHECK(WfStartSession(&session, &bus) == WfOk && !WfTypeMatch(&session.snapshot, &image));
    sim.rf = 0x10d000;
    sim.rev = 0x430;
    CHECK(WfStartSession(&session, &bus) == WfOk && !WfTypeMatch(&session.snapshot, &image));
    sim.rev = 0x370;
    CHECK(WfStartSession(&session, &bus) == WfOk && WfTypeMatch(&session.snapshot, &image));
    sim.rf = 0;
    CHECK(WfStartSession(&session, &bus) == WfBadRead);
    CHECK(!WfValidReply(&session.snapshot, sizeof(session.snapshot)));
    WfReleaseSession(&session, &bus);
    WfReleaseSession(&session, &bus);
    CHECK(!session.registers && sim.unmaps == 1 && !sim.invalid);
    CHECK(WfStartSession(&session, &bus) == WfBadState);
    CHECK(WfPrepareSession(&session, &bus, pci, 48, 1, 0x1000, 4096) == WfOk);
    WfReleaseSession(&session, &bus);
    CHECK(sim.unmaps == 2 && sim.maps == 3);
    return 0;
}

// Synthetic fixtures contain only public container fields and zero data.
static size_t AddRecord(unsigned char *dst, unsigned type, unsigned length, unsigned first)
{
    memcpy(dst, &type, 4);
    memcpy(dst + 4, &length, 4);
    memcpy(dst + 8, &first, 4);
    return 8 + ((length + 3u) & ~3u);
}

#include "startup-tests.h"
#include "calibration-tests.h"
#include "pnvm-wait-tests.h"

static int FirmwareTests(const unsigned char *pci)
{
    unsigned char fw[288] = {0,0,0,0,0x49,0x57,0x4c,0x0a};
    unsigned char pn[512] = {0};
    const unsigned types = 0x010d0037;
    WF_IMAGE image = {0};
    WF_PNVM profiles = {0};
    WF_REPORT report = {0};
    size_t n = 88, m = 0;
    n += AddRecord(fw + n, 36, 12, 89);
    n += AddRecord(fw + n, 27, 4, 2);
    n += AddRecord(fw + n, 58, 12, types);
    size_t versionOffset = n + 11;
    n += AddRecord(fw + n, 48, 4, 0x06000001);
    n += AddRecord(fw + n, 19, 5, 1);
    n += AddRecord(fw + n, 19, 8, WF_CPU_SPLIT);
    n += AddRecord(fw + n, 19, 9, 2);
    n += AddRecord(fw + n, 19, 8, WF_PAGING_SPLIT);
    n += AddRecord(fw + n, 19, 7, 3);
    for (unsigned i = 0; i < 4; ++i) {
        m += AddRecord(pn + m, 64, 12, 42);
        pn[m - 8] = (unsigned char)i; // Only word 2 differs.
        m += AddRecord(pn + m, 58, 12, types);
        m += AddRecord(pn + m, 62, 4, 123);
        m += AddRecord(pn + m, 19, 7, 0xcafedead);
        pn[m - 4] = (unsigned char)(i + 1);
        pn[m - 1] = 0xaa; // TLV padding must not be copied.
        m += AddRecord(pn + m, 19, 8, 0xdeadcafe);
        pn[m - 1] = (unsigned char)(i + 5);
    }
    for (size_t i = 0; i < n; ++i) {
        if (WfParseImage(fw, i, &image)) return 1;
    }
    CHECK(WfParseImage(fw, n, &image));
    CHECK(image.api == 89 && image.processors == 2 && image.sections == 5);
    CHECK(WfLayoutBytes(&image.layout) == 9);
    CHECK(image.aliveVersion == 6);
    CHECK(!image.resetHandshake && n + 32 <= sizeof(fw));
    size_t cap = n + AddRecord(fw + n, 30, 8, 1);
    WfStore32(fw + n + 12, 0x02000000u);
    CHECK(WfParseImage(fw, cap, &image) && image.resetHandshake);
    WfStore32(fw + n + 12, 0xfdffffffu);
    CHECK(WfParseImage(fw, cap, &image) && !image.resetHandshake);
    CHECK(!WfParseImage(fw, cap + AddRecord(fw + cap, 30, 8, 1), &image));
    CHECK(!WfParseImage(fw, n + AddRecord(fw + n, 30, 4, 1), &image));
    fw[versionOffset] = 5;
    CHECK(!WfParseImage(fw, n, &image));
    fw[versionOffset] = 6;
    CHECK(!WfParseImage(fw, n + AddRecord(fw + n, 48, 4, 0x06000001), &image));
    CHECK(!WfParseImage(fw, n + AddRecord(fw + n, 19, 8, WF_CPU_SPLIT), &image));
    CHECK(!WfParseImage(fw, n + AddRecord(fw + n, 19, 4, 1), &image));
    CHECK(!WfParseImage(fw, n + AddRecord(fw + n, 36, 12, 89), &image));
    CHECK(!image.api && !image.mac && !image.sections);
    fw[4] ^= 1;
    CHECK(!WfParseImage(fw, n, &image));
    fw[4] ^= 1;
    fw[96] = 90;
    CHECK(!WfParseImage(fw, n, &image));
    fw[96] = 89;
    memset(fw + 92, 0xff, 4);
    CHECK(!WfParseImage(fw, n, &image));
    memset(fw + 92, 0, 4);
    fw[92] = 12;
    CHECK(WfParseImage(fw, n, &image));
    for (size_t i = 0; i < m; ++i) {
        if (WfParsePnvm(pn, i, &image, &profiles)) return 1;
    }
    CHECK(WfParsePnvm(pn, m, &image, &profiles));
    CHECK(CalibrationTests(&image, pn, m, &profiles) == 0);
    CHECK(!WfParsePnvm(pn, m + AddRecord(pn + m, 64, 12, 99), &image, &profiles));
    CHECK(!profiles.count && !profiles.profiles[0].version);
    pn[12] = 1;
    CHECK(!WfParsePnvm(pn, m, &image, &profiles)); // duplicate SKU
    pn[12] = 0;
    pn[28] ^= 1;
    CHECK(!WfParsePnvm(pn, m, &image, &profiles)); // wrong MAC
    pn[28] ^= 1;
    pn[30] ^= 1;
    CHECK(!WfParsePnvm(pn, m, &image, &profiles)); // wrong RF
    pn[30] ^= 1;
    memset(pn + 4, 0xff, 4);
    CHECK(!WfParsePnvm(pn, m, &image, &profiles));
    memset(pn + 4, 0, 4);
    pn[4] = 12;
    CHECK(WfParsePnvm(pn, m, &image, &profiles));
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x370, 0x10d000, &report));
    unsigned char notification[152];
    WF_ALIVE alive;
    RxFixture(notification);
    CHECK(WfDecodeAlive(notification, sizeof(notification), image.aliveVersion, &alive));
    unsigned *sku = alive.sku;
    CHECK(WfFindProfile(&report, &image, &profiles, sku) == &profiles.profiles[2]);
    // Additional hardware declarations must belong to this exact SKU.
    WF_REPORT sof = {0};
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x430, 0x2010d000, &sof));
    CHECK(!WfFindProfile(&sof, &image, &profiles, sku));
    unsigned char dual[512] = {0};
    size_t insert = 2 * (m / 4) + 40; // after the third SKU and its SO type
    CHECK(m + 20 <= sizeof(dual));
    memcpy(dual, pn, insert);
    AddRecord(dual + insert, 58, 12, 0x010d0043u);
    memcpy(dual + insert + 20, pn + insert, m - insert);
    WF_PNVM extra = {0};
    CHECK(WfParsePnvm(dual, m + 20, &image, &extra));
    CHECK(WfFindProfile(&sof, &image, &extra, sku) == &extra.profiles[2]);
    CHECK(!WfFindProfile(&sof, &image, &extra, extra.profiles[1].sku));
    CHECK(!WfRxTarget(&sof) && !WfTypeMatch(&sof, &image));
    dual[insert + 8] = 0x37; // duplicate SO declaration
    CHECK(!WfParsePnvm(dual, m + 20, &image, &extra));
    dual[insert + 8] = 0x43;
    dual[insert + 10] ^= 1;
    CHECK(!WfParsePnvm(dual, m + 20, &image, &extra));
    CHECK(!WfFindProfile(&report, &image, &profiles, NULL));
    sku[2] = 1;
    CHECK(!WfFindProfile(&report, &image, &profiles, sku));
    sku[2] = 0;
    report.rfId = 0x10e000;
    CHECK(!WfFindProfile(&report, &image, &profiles, sku));
    report.rfId = 0x10d000;
    profiles.profiles[3] = profiles.profiles[2];
    CHECK(!WfFindProfile(&report, &image, &profiles, sku));
    return 0;
}

#include "controller-tests.h"
#include "cycle-tests.h"
#include "physical-tests.h"
#include "lifecycle-tests.h"
#include "queue-tests.h"
#include "notification-tests.h"
#include "stream-tests.h"
#include "service-tests.h"
#include "capture-tests.h"
#include "channel-tests.h"
#include "retirement-tests.h"
#include "pnp-tests.h"
#include "station-tests.h"
#include "packet-work-tests.h"
#include "deadline-tests.h"
#include "watch-tests.h"
#include "handoff-tests.h"
#include "refill-tests.h"
#include "recovery-tests.h"

static int LinkTests(void)
{
    const GUID expected = {1};
    MIB_IF_ROW2 row = {0};
    row.Type = IF_TYPE_IEEE80211;
    row.OperStatus = IfOperStatusUp;
    row.MediaConnectState = MediaConnectStateConnected;
    row.InterfaceAndOperStatusFlags.HardwareInterface = TRUE;
    CHECK(WfLinkState(&row, &expected) == WfLinkUnknown);
    row.InterfaceGuid = expected;
    CHECK(WfLinkState(&row, &expected) == WfLinkActive);
    row.MediaConnectState = MediaConnectStateDisconnected;
    CHECK(WfLinkState(&row, &expected) == WfLinkUnknown);
    row.OperStatus = IfOperStatusDown;
    CHECK(WfLinkState(&row, &expected) == WfLinkDisconnected);
    row.InterfaceAndOperStatusFlags.HardwareInterface = FALSE;
    CHECK(WfLinkState(&row, &expected) == WfLinkUnknown);
    row.InterfaceAndOperStatusFlags.HardwareInterface = TRUE;
    row.Type = IF_TYPE_ETHERNET_CSMACD;
    CHECK(WfLinkState(&row, &expected) == WfLinkUnknown);
    return 0;
}

int wmain(int argc, WCHAR **argv)
{
    if (argc != 1 && ((argc != 3 && argc != 5) || wcscmp(argv[1], L"--cycle-file") ||
                      (argc == 5 && wcscmp(argv[3], L"--pnvm-file")))) return 2;
    unsigned char pci[WF_PCI_BYTES] = {0x86,0x80,0x70,0x7a,0,0,0,0,0x11,0,0x80,0x02};
    pci[0x2c] = 0x86;
    pci[0x2d] = 0x80;
    pci[0x2e] = 0x94;
    pci[14] = 0x80; // multi-function type 0
    CHECK(WfInstanceMatches(WF_PCI_ID L"\\fixture"));
    CHECK(WfInstanceMatches(L"pci\\ven_8086&dev_7a70&subsys_00948086&rev_11\\fixture"));
    CHECK(!WfInstanceMatches(WF_PCI_ID));
    CHECK(!WfInstanceMatches(WF_PCI_ID L"0\\fixture"));
    CHECK(!WfInstanceMatches(WF_PCI_ID L"\\"));
    CHECK(!WfInstanceMatches(L"PCI\\VEN_8086&DEV_7A70&SUBSYS_00748086&REV_11\\fixture"));
    CHECK(!WfInstanceMatches(NULL));
    CHECK(WfMatchPci(pci, sizeof(pci)));
    CHECK(!WfMatchPci(NULL, sizeof(pci)));
    for (size_t i = 0; i < sizeof(pci); ++i) CHECK(!WfMatchPci(pci, i));
    const unsigned fields[] = {0,1,2,3,8,10,11,14,44,45,46,47};
    for (size_t i = 0; i < ARRAYSIZE(fields); ++i) {
        pci[fields[i]] ^= 1;
        CHECK(!WfMatchPci(pci, sizeof(pci)));
        pci[fields[i]] ^= 1;
    }
    CHECK(WfWindowAllowed(1, 0x1000, WF_WINDOW));
    CHECK(!WfWindowAllowed(0, 0x1000, WF_WINDOW));
    CHECK(!WfWindowAllowed(2, 0x1000, WF_WINDOW));
    CHECK(!WfWindowAllowed(1, 0x1000, WF_WINDOW - 1));
    CHECK(!WfWindowAllowed(1, 0x1001, 4096));
    CHECK(!WfWindowAllowed(1, 0, 4096));
    CHECK(!WfWindowAllowed(1, 0x7ffffffffffffffcULL, 4096));
    WF_REPORT report = {0};
    CHECK(!WfValidReply(&report, sizeof(report)));
    CHECK(!WfReport(pci, sizeof(pci), 0xffffffffu, 0x10d000, &report));
    CHECK(!WfReport(pci, sizeof(pci), 0, 0x10d000, &report));
    CHECK(WfReport(pci, sizeof(pci), 0x370, 0x10d000, &report));
    CHECK(WfValidReply(&report, sizeof(report)));
    CHECK(!WfValidReply(&report, sizeof(report) - 1));
    CHECK(!WfValidReply(&report, sizeof(report) + 1));
    CHECK(!WfReport(pci, sizeof(pci), 0x370, 0xffffffffu, &report));
    CHECK(!WfValidReply(&report, sizeof(report)));
    CHECK(WfReport(pci, sizeof(pci), 0x370, 0x10d000, &report));
    CHECK(WfQueryAllowed(WF_QUERY, 0, sizeof(report)));
    CHECK(!WfQueryAllowed(WF_QUERY ^ 4u, 0, sizeof(report)));
    CHECK(!WfQueryAllowed(WF_QUERY, 1, sizeof(report)));
    CHECK(!WfQueryAllowed(WF_QUERY, 0, sizeof(report) - 1));
    CHECK(!WfQueryAllowed(CTL_CODE(WF_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS), 0, sizeof(report)));
    report.radioReady = 1;
    CHECK(!WfValidReply(&report, sizeof(report)));
    report.radioReady = 0;
    report.version++;
    CHECK(!WfValidReply(&report, sizeof(report)));
    CHECK(SessionTests(pci) == 0);
    CHECK(FirmwareTests(pci) == 0);
    CHECK(CalibrationWaitTests() == 0);
    CHECK(RxTests(pci) == 0);
    CHECK(PacketTests(pci) == 0);
    CHECK(TransmitTests() == 0);
    CHECK(QueueTests() == 0);
    CHECK(NotificationTests() == 0);
    CHECK(StreamTests() == 0);
    CHECK(ServiceTests() == 0);
    CHECK(CaptureTests() == 0);
    CHECK(ChannelTests() == 0);
    CHECK(RetirementTests() == 0);
    CHECK(PnpTests() == 0);
    CHECK(StationTests() == 0);
    CHECK(PacketWorkTests() == 0);
    CHECK(DeadlineTests() == 0);
    CHECK(WatchTests() == 0);
    CHECK(HandoffTests() == 0);
    CHECK(RefillTests() == 0);
    CHECK(SnapshotTests(pci) == 0);
    CHECK(StartupTests(pci) == 0);
    CHECK(ControllerTests(pci) == 0);
    static unsigned char fixture[32000];
    size_t bytes = StartupFixture(fixture);
    CHECK(CycleTests(pci, fixture, bytes) == 0);
    CHECK(PhysicalTests(pci, fixture, bytes) == 0);
    CHECK(VectorTests(pci) == 0);
    CHECK(LifeScenarios(pci, fixture, bytes) == 0);
    CHECK(RecoveryTests(pci, fixture, bytes) == 0);
    if (argc >= 3) {
        BYTE *data = ReadPinned(argv[2], WF_UCODE_SIZE, WF_UCODE_SHA256);
        if (!data) {
            fputs("Cannot verify the pinned API 89 cycle fixture.\n", stderr);
            return 5;
        }
        WF_IMAGE profile;
        int result = !WfParseImage(data, WF_UCODE_SIZE, &profile) || !WfRadioFixture(&profile);
        if (!result && argc == 5) {
            BYTE *pnvm = ReadPinned(argv[4], WF_PNVM_SIZE, WF_PNVM_SHA256);
            if (!pnvm) result = 1;
            else {
                result = CalibrationPinned(&profile, pnvm);
                SecureZeroMemory(pnvm, WF_PNVM_SIZE);
                HeapFree(GetProcessHeap(), 0, pnvm);
            }
        }
        if (!result) result = CycleTests(pci, data, WF_UCODE_SIZE);
        if (!result) result = PhysicalCycles(pci, data, WF_UCODE_SIZE);
        if (!result) result = LifeScenarios(pci, data, WF_UCODE_SIZE);
        if (!result) result = RecoveryTests(pci, data, WF_UCODE_SIZE);
        HeapFree(GetProcessHeap(), 0, data);
        CHECK(!result);
        puts("PASS: repeated with pinned API 89 bytes. No firmware executed.");
    }
    CHECK(BootTests() == 0);
    CHECK(LinkTests() == 0);
    printf("PASS: %u host checks, including 1000 simulated sleep/resume cycles. No driver loaded.\n", checks);
    return 0;
}
