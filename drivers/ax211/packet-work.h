// The owner holds its passive packet lock across signal/enqueue and
// run/requeue. No callback keeps a pointer to a session or a capture page.
// This is separate from the startup interrupt and has no hardware inputs.
#pragma once
#include "capture.h"

#define WF_WORK_BUDGET 8u
typedef struct {
    WF_PACKET_ID queued, successor;
} WF_PACKET_WORK;

static inline WF_CAPTURE_NOTICE WfWorkSignal(WF_PACKET_WORK *work, WF_LIFE *l,
                                             WF_CAPTURE_HEAD head, int fatal)
{
    WF_CAPTURE_NOTICE notice = WfLifeSignal(l, head, fatal);
    if (notice != WfNoticeSchedule && notice != WfNoticeCoalesced) return notice;
    if (!work->queued) {
        work->queued = head.epoch;
        return WfNoticeSchedule;
    }
    // A stop/reopen may precede the old callback. A valid signal for a
    // newer session replaces only the successor, never the queued epoch.
    if (head.epoch != work->queued) work->successor = head.epoch;
    return WfNoticeCoalesced;
}

// Return true only when the owner must enqueue one more callback.
// Completing a stale callback never publishes records in a later session.
static inline int WfWorkRun(WF_PACKET_WORK *work, WF_LIFE *l)
{
    WF_PACKET_ID epoch = work->queued;
    if (!l || !epoch) {
        memset(work, 0, sizeof(*work));
        return 0;
    }
    WF_STREAM_WAKE wake;
    unsigned more;
    WF_SERVICE_RESULT result = WfLifePublish(l, epoch, WF_WORK_BUDGET, &more, &wake);
    if (result == WfServiceMore && more) return 1;
    work->queued = work->successor;
    work->successor = 0;
    if (work->queued && !WfStreamCurrent(l, work->queued)) work->queued = 0;
    return work->queued != 0;
}

static inline void WfWorkCancel(WF_PACKET_WORK *work)
{
    memset(work, 0, sizeof(*work));
}
