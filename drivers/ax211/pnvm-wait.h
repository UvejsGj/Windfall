// Software-only ownership of a single calibration notification per boot.
// The serialized caller reserves a unique request at issue time and
// carries it with the receive operation. Never infer it from wire bytes
// or stamp an old record with the current request at dispatch time.
#pragma once
#include "pnvm-status.h"
#include <string.h>

typedef unsigned long long WF_PNVM_ID;
typedef struct {
    WF_PNVM_ID boot, request;
    unsigned sample, deadline, phase;
    unsigned char record[WF_PNVM_STATUS_BYTES];
} WF_PNVM_WAIT;

enum { WfPnvmIdle, WfPnvmWaiting, WfPnvmCaptured };
typedef enum {
    WfPnvmFailed = -1, WfPnvmStale = 0, WfPnvmPending = 1, WfPnvmComplete = 2
} WF_PNVM_RESULT;

// Keep both high-water marks across stop, cancellation and failure.
// No record buffer or tick can survive into another operation.
static inline void WfPnvmStop(WF_PNVM_WAIT *w)
{
    w->phase = WfPnvmIdle;
    w->sample = w->deadline = 0;
    memset(w->record, 0, sizeof(w->record));
}

static inline int WfPnvmArm(WF_PNVM_WAIT *w, WF_PNVM_ID boot, WF_PNVM_ID request,
                            unsigned now, unsigned deadline)
{
    if (!w || w->phase || boot <= w->boot || request <= w->request || now >= deadline) return 0;
    w->boot = boot;
    w->request = request;
    w->sample = now;
    w->deadline = deadline;
    w->phase = WfPnvmWaiting;
    return 1;
}

static inline WF_PNVM_RESULT WfPnvmPoll(WF_PNVM_WAIT *w, WF_PNVM_ID request, unsigned now)
{
    if (!w || !w->phase || !request || request != w->request) return WfPnvmStale;
    if (now < w->sample || now >= w->deadline) {
        WfPnvmStop(w);
        return WfPnvmFailed;
    }
    w->sample = now;
    return WfPnvmPending;
}

// The transport has already routed this record to a calibration request.
// Copy before releasing its storage. A second arrival cannot replace it.
static inline WF_PNVM_RESULT WfPnvmCapture(WF_PNVM_WAIT *w, WF_PNVM_ID request, unsigned now,
                                          const unsigned char *packet, size_t bytes)
{
    if (!w || w->phase != WfPnvmWaiting) return WfPnvmStale;
    WF_PNVM_RESULT result = WfPnvmPoll(w, request, now);
    if (result != WfPnvmPending) return result;
    if (!packet || bytes != sizeof(w->record)) {
        WfPnvmStop(w);
        return WfPnvmFailed;
    }
    memcpy(w->record, packet, bytes);
    w->phase = WfPnvmCaptured;
    return WfPnvmPending;
}

// Recheck the original deadline at consumption. A captured reply is not
// progress. Zero is the only status accepted in this simulation.
static inline WF_PNVM_RESULT WfPnvmDispatch(WF_PNVM_WAIT *w, WF_PNVM_ID request, unsigned now)
{
    if (!w || w->phase != WfPnvmCaptured) return WfPnvmStale;
    WF_PNVM_RESULT result = WfPnvmPoll(w, request, now);
    if (result != WfPnvmPending) return result;
    unsigned status;
    int ok = WfDecodePnvmStatus(w->record, sizeof(w->record), 1, &status) && !status;
    WfPnvmStop(w);
    return ok ? WfPnvmComplete : WfPnvmFailed;
}
