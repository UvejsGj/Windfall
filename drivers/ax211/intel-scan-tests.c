// Synthetic Windows reports only. No WLAN client, adapter or network.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cfgmgr32.h>
#include <stdio.h>
#include <wchar.h>
#include "link-status.h"
#include "intel-scan.h"

#define CHECK(expr) do { if (!(expr)) { printf("FAIL at line %d\n", __LINE__); return 1; } } while (0)

int main(void)
{
    WF_INTEL_SAMPLE sample = {0};
    sample.adapter.Data1 = 42;
    sample.state = wlan_interface_state_disconnected;
    sample.wired.Value = 1;
    WLAN_RADIO_STATE radio = {0};
    CHECK(!WfIntelRadio(&sample, &radio, sizeof(radio)));
    for (DWORD n = 1; n <= WLAN_MAX_PHY_INDEX; ++n) {
        radio.dwNumberOfPhys = n;
        const DWORD bytes = FIELD_OFFSET(WLAN_RADIO_STATE, PhyRadioState) +
                            n * (DWORD)sizeof(WLAN_PHY_RADIO_STATE);
        for (DWORD i = 0; i < n; ++i) {
            radio.PhyRadioState[i].dwPhyIndex = n - 1 - i;
            radio.PhyRadioState[i].dot11SoftwareRadioState = dot11_radio_state_on;
            radio.PhyRadioState[i].dot11HardwareRadioState = dot11_radio_state_on;
        }
        CHECK(!WfIntelRadio(&sample, &radio, bytes - 1));
        CHECK(WfIntelRadio(&sample, &radio, bytes) && WfIntelReady(&sample));
        radio.PhyRadioState[n-1].dot11SoftwareRadioState = dot11_radio_state_off;
        CHECK(WfIntelRadio(&sample, &radio, bytes) && !WfIntelReady(&sample));
        radio.PhyRadioState[n-1].dot11SoftwareRadioState = dot11_radio_state_on;
        radio.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_unknown;
        CHECK(WfIntelRadio(&sample, &radio, bytes) && !WfIntelReady(&sample));
        radio.PhyRadioState[0].dot11HardwareRadioState = dot11_radio_state_on;
        radio.PhyRadioState[0].dwPhyIndex = n == 1 ? 1 : 0;
        CHECK(!WfIntelRadio(&sample, &radio, bytes));
        radio.PhyRadioState[0].dwPhyIndex = n - 1;
        CHECK(WfIntelRadio(&sample, &radio, bytes));
    }
    radio.dwNumberOfPhys = 65;
    CHECK(!WfIntelRadio(&sample, &radio, sizeof(radio)));
    for (unsigned i = 0; i < 9; ++i) {
        WF_SCAN_WATCH watch = {sample.adapter, 0};
        WF_INTEL_SAMPLE changed = sample;
        switch (i) {
        case 0: changed.adapter.Data1++; break;
        case 1: changed.wired.Value++; break;
        case 2: changed.target++; break;
        case 3: changed.state = wlan_interface_state_connected; break;
        case 4: changed.version[0] = L'1'; break;
        case 5: changed.inf[0] = L'x'; break;
        case 6: changed.phys--; break;
        case 7: changed.enabled--; break;
        case 8: watch.adapter.Data1++; break;
        }
        CHECK(!WfIntelArm(&watch, &sample, &changed));
    }
    WLAN_NOTIFICATION_DATA event = {WLAN_NOTIFICATION_SOURCE_ACM, wlan_notification_acm_scan_complete};
    event.InterfaceGuid = sample.adapter;
    WF_SCAN_WATCH watch = {sample.adapter, 0};
    WfIntelNotify(&event, &watch);
    CHECK(!WfIntelArm(&watch, &sample, &sample)); // stale completion
    watch.flags = 0;
    CHECK(WfIntelArm(&watch, &sample, &sample));
    CHECK(!WfIntelArm(&watch, &sample, &sample));
    event.InterfaceGuid.Data1++;
    WfIntelNotify(&event, &watch);
    event.InterfaceGuid = sample.adapter;
    event.NotificationSource = WLAN_NOTIFICATION_SOURCE_MSM;
    WfIntelNotify(&event, &watch);
    CHECK(!WfIntelComplete(&watch));
    event.NotificationSource = WLAN_NOTIFICATION_SOURCE_ACM;
    WfIntelNotify(&event, &watch);
    CHECK(WfIntelComplete(&watch));
    WfIntelNotify(&event, &watch);
    CHECK(!WfIntelComplete(&watch));
    const DWORD failures[] = {
        wlan_notification_acm_scan_fail, wlan_notification_acm_connection_start,
        wlan_notification_acm_connection_complete, wlan_notification_acm_connection_attempt_fail,
        wlan_notification_acm_disconnecting, wlan_notification_acm_disconnected,
        wlan_notification_acm_interface_arrival, wlan_notification_acm_interface_removal
    };
    for (unsigned i = 0; i < ARRAYSIZE(failures); ++i) {
        watch.flags = WfScanArmed;
        event.NotificationCode = failures[i];
        WfIntelNotify(&event, &watch);
        event.NotificationCode = wlan_notification_acm_scan_complete;
        WfIntelNotify(&event, &watch);
        CHECK(!WfIntelComplete(&watch));
    }

    WLAN_STATISTICS stats = {0};
    WF_INTEL_COUNTERS a = {0}, b = {0};
    ULONGLONG tx, rx;
    CHECK(!WfIntelCounts(&a, &stats, sizeof(stats)));
    stats.dwNumberOfPhys = 1;
    CHECK(!WfIntelCounts(&a, &stats, sizeof(stats) - 1));
    CHECK(WfIntelCounts(&a, &stats, sizeof(stats)));
    stats.PhyCounters[0].ullReceivedFrameCount = 17;
    stats.PhyCounters[0].ullTransmittedFrameCount = 3;
    CHECK(WfIntelCounts(&b, &stats, sizeof(stats)));
    CHECK(WfIntelDelta(&a, &b, &tx, &rx) && tx == 3 && rx == 17);
    CHECK(!WfIntelDelta(&b, &a, &tx, &rx));
    stats.dwNumberOfPhys = 2;
    CHECK(!WfIntelCounts(&a, &stats, sizeof(stats)));
    a.count = 2;
    CHECK(!WfIntelDelta(&a, &b, &tx, &rx));
    b.count = 2;
    b.received[1] = ~0ULL - 4;
    CHECK(!WfIntelDelta(&a, &b, &tx, &rx));
    puts("PASS: 64 PHY sizes, target changes, notification ordering and counter bounds. No WLAN calls.");
    return 0;
}
