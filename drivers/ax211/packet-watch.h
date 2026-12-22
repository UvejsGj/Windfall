// Optional one-shot scheduling for the passive packet owner. No timer
// callback retains a queue, a ticket, or a deadline across a restart.
#pragma once
#include "packet-life.h"

typedef struct {
    WF_PACKET_ID epoch, sample;
    int armed;
} WF_PACKET_WATCH;

// Sample under the packet lock. A late callback only asks for the current
// state to be checked. The owner supplies fresh time, never the old due time.
// The zero epoch selects the original, caller-driven clock.
static inline void WfWatchBegin(WF_PACKET_WATCH *w, WF_LIFE *l, WF_PACKET_ID now, int timer)
{
    if (timer) w->armed = 0;
    w->sample = now;
    if (w->epoch && !WfLifePoll(l, w->epoch, now)) w->epoch = 0;
}

// After the operation, start the budget for any newly outstanding work.
// Return a relative delay once. Progress can only push the deadline later,
// so an earlier queued callback can be reused without restarting the timer.
// On early wake, subtract the elapsed interval instead of giving a new wait.
static inline unsigned WfWatchEnd(WF_PACKET_WATCH *w, WF_LIFE *l)
{
    if (!w->epoch) return 0;
    if (!l || !WfLifePoll(l, w->epoch, w->sample)) {
        w->epoch = 0;
        return 0;
    }
    if (w->armed || !l->queue.waiting) return 0;
    w->armed = 1;
    return WF_PACKET_WAIT_MS - (unsigned)(w->sample - l->queue.waitingSince);
}

static inline WF_PACKET_ID WfWatchTime(const WF_PACKET_WATCH *w, WF_PACKET_ID supplied)
{
    return w->epoch ? w->sample : supplied;
}

// Only the power owner can clear the outstanding wake. Close packet access
// first, then synchronously stop the platform timer outside the lock.
static inline void WfWatchStop(WF_PACKET_WATCH *w)
{
    memset(w, 0, sizeof(*w));
}
