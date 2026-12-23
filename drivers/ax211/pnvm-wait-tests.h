// Generated queue-zero records only. The wait is serialized by its owner.
#pragma once
#include "pnvm-wait.h"

static int CalibrationOrder(const unsigned char *record)
{
    // Every ordering of two arrivals, a wake, a stale wake, cancellation
    // and the absolute deadline. Once cancelled or expired, no wake may
    // authorize progress even if its bytes had already been copied.
    for (unsigned n = 0; n < 720; ++n) {
        WF_PNVM_WAIT w = {0};
        CHECK(WfPnvmArm(&w, 1, 91, 1, 10));
        unsigned remaining[6] = {0,1,2,3,4,5};
        unsigned index = n, open = 1, captured = 0, accepted = 0;
        for (unsigned count = 6; count; --count) {
            unsigned pick = index % count;
            index /= count;
            unsigned event = remaining[pick];
            remaining[pick] = remaining[count - 1];
            unsigned tick = 8 - count;
            if (event == 0) {
                int fresh = open && !captured;
                CHECK(WfPnvmCapture(&w, 91, tick, record, WF_PNVM_STATUS_BYTES) ==
                      (fresh ? WfPnvmPending : WfPnvmStale));
                if (fresh) captured = 1;
            } else if (event == 1) {
                CHECK(WfPnvmCapture(&w, 90, ~0u, NULL, 0) == WfPnvmStale);
            } else if (event == 2) {
                WF_PNVM_RESULT r = WfPnvmDispatch(&w, 91, tick);
                if (open && captured) {
                    CHECK(r == WfPnvmComplete && !accepted);
                    ++accepted;
                    open = captured = 0;
                } else CHECK(r == WfPnvmStale);
            } else if (event == 3) {
                CHECK(WfPnvmDispatch(&w, 90, 0) == WfPnvmStale);
            } else if (event == 4) {
                WfPnvmStop(&w);
                open = captured = 0;
            } else {
                CHECK(WfPnvmPoll(&w, 91, 10) == (open ? WfPnvmFailed : WfPnvmStale));
                open = captured = 0;
            }
            unsigned expected = open ? (captured ? WfPnvmCaptured : WfPnvmWaiting) : WfPnvmIdle;
            CHECK(w.phase == expected);
            CHECK(captured ? !memcmp(w.record, record, sizeof(w.record)) : RxZero(w.record, sizeof(w.record)));
        }
        CHECK(!WfPnvmArm(&w, 1, 92, 0, 10) && !WfPnvmArm(&w, 2, 91, 0, 10));
        CHECK(WfPnvmArm(&w, 2, 92, 0, 10));
        CHECK(WfPnvmDispatch(&w, 91, 10) == WfPnvmStale && !w.sample);
    }
    return 0;
}

static int CalibrationWaitTests(void)
{
    const unsigned char record[WF_PNVM_STATUS_BYTES] = {8,0,0,0,0xfe,0x0c,0,0x80};
    WF_PNVM_WAIT w = {0};
    CHECK(!WfPnvmArm(&w, 0, 1, 2, 10) && !WfPnvmArm(&w, 1, 0, 2, 10));
    CHECK(!WfPnvmArm(&w, 1, 1, 10, 10));
    CHECK(WfPnvmCapture(&w, 1, 1, record, sizeof(record)) == WfPnvmStale);
    CHECK(WfPnvmArm(&w, 1, 1, 2, 10) && !WfPnvmArm(&w, 2, 2, 2, 10));
    CHECK(WfPnvmDispatch(&w, 1, 2) == WfPnvmStale);
    CHECK(WfPnvmCapture(&w, 1, 3, NULL, sizeof(record)) == WfPnvmFailed);
    for (unsigned n = 0; n <= sizeof(record) + 1; ++n) {
        if (n == sizeof(record)) continue;
        CHECK(WfPnvmArm(&w, n + 2, n + 3, 2, 10));
        CHECK(WfPnvmCapture(&w, w.request, 2, record, n) == WfPnvmFailed);
        CHECK(!w.phase && RxZero(w.record, sizeof(w.record)));
    }
    for (unsigned delay = 0; delay <= 11; ++delay) {
        unsigned char buffer[sizeof(record)];
        memcpy(buffer, record, sizeof(buffer));
        CHECK(WfPnvmArm(&w, delay + 30, delay + 40, 1, 10));
        CHECK(WfPnvmCapture(&w, w.request, 2, buffer, sizeof(buffer)) == WfPnvmPending);
        memset(buffer, 0xff, sizeof(buffer));
        CHECK(WfPnvmCapture(&w, w.request, 3, buffer, sizeof(buffer)) == WfPnvmStale);
        CHECK(WfPnvmDispatch(&w, w.request, delay) ==
              (delay >= 2 && delay < 10 ? WfPnvmComplete : WfPnvmFailed));
        CHECK(WfPnvmDispatch(&w, w.request, 3) == WfPnvmStale);
        CHECK(!w.phase && !w.deadline && !w.sample && RxZero(w.record, sizeof(w.record)));
    }
    CHECK(WfPnvmArm(&w, ~0ULL, ~0ULL, 0, 10));
    WfPnvmStop(&w);
    CHECK(!WfPnvmArm(&w, 1, 1, 0, 10));
    CHECK(!CalibrationOrder(record));
    puts("PASS: calibration ownership and 720 capture, dispatch, stop and expiry orderings.");
    return 0;
}
