#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <wchar.h>
#include <stdio.h>
#include "probe.h"

#define CHECK(condition) do { \
    ++checks; if (!(condition)) { fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

int main(void)
{
    unsigned checks = 0;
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
    CHECK(!WfReport(pci, sizeof(pci), 0xffffffffu, &report));
    CHECK(!WfReport(pci, sizeof(pci), 0, &report));
    CHECK(WfReport(pci, sizeof(pci), 0x123456, &report));
    CHECK(WfValidReply(&report, sizeof(report)));
    CHECK(!WfValidReply(&report, sizeof(report) - 1));
    CHECK(!WfValidReply(&report, sizeof(report) + 1));
    CHECK(WfQueryAllowed(WF_QUERY, 0, sizeof(report)));
    CHECK(!WfQueryAllowed(WF_QUERY ^ 4u, 0, sizeof(report)));
    CHECK(!WfQueryAllowed(WF_QUERY, 1, sizeof(report)));
    CHECK(!WfQueryAllowed(WF_QUERY, 0, sizeof(report) - 1));
    report.radioReady = 1;
    CHECK(!WfValidReply(&report, sizeof(report)));
    report.radioReady = 0;
    report.version++;
    CHECK(!WfValidReply(&report, sizeof(report)));
    printf("PASS: %u host checks. No driver loaded.\n", checks);
    return 0;
}
