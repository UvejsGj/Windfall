// User-mode inspection of saved API 89 records only. No code here
// submits a command, accesses DMA, or returns a reusable queue.
#pragma once
#if defined(_KERNEL_MODE)
#error A saved trace cannot authorize a device operation.
#endif
#include "packet.h"

enum {
    WfSavedAdd, WfSavedAllocation, WfSavedFlush, WfSavedFlushed,
    WfSavedRemove, WfSavedRemoved, WfSavedCount,
    WfFlushEntries = 16, WfFlushReply = 8 + 4 + WfFlushEntries * 8
};

typedef struct {
    const unsigned char *data;
    size_t bytes;
} WF_SAVED_RECORD;

typedef struct {
    unsigned initial, before, after, expected, warnings;
} WF_QUEUE_OBSERVATION;

enum {
    WfTracePending = 1, WfTraceMoved = 2, WfTracePosition = 4,
    WfTraceRemoveBody = 8, WfTraceEmpty = 16
};

typedef enum {
    WfTraceInputs, WfTraceAdd, WfTraceFlush, WfTraceRemove, WfTraceParsed
} WF_TRACE_RESULT;

static inline unsigned WfTrace16(const unsigned char *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

// Windfall's narrow profile uses wide command headers on queue zero.
// A zero command-version byte is also used by reference transports.
// The capture's firmware identity and version table must be checked separately.
static inline int WfTraceExchange(const WF_SAVED_RECORD *pair, unsigned opcode, unsigned group,
                                  unsigned version, unsigned requestBytes, unsigned responseBytes)
{
    const unsigned char *cmd = pair[0].data, *reply = pair[1].data;
    if (!cmd || !reply || pair[0].bytes != requestBytes || pair[1].bytes != responseBytes ||
        requestBytes < 8 || responseBytes < 8 || !WfFwRecord(reply, responseBytes)) return 0;
    return cmd[0] == opcode && cmd[1] == group && cmd[2] < 128 && !cmd[3] &&
           WfTrace16(cmd + 4) == requestBytes - 8 && !cmd[6] && (!cmd[7] || cmd[7] == version) &&
           WfDword(reply) == responseBytes - 4 && reply[4] == opcode &&
           (reply[5] == group || (group == 1 && !reply[5])) && reply[6] == cmd[2] && !reply[7];
}

// A consistent transcript is only a consistency result. A flush can
// discard frames and neither short pointer establishes a DMA fence.
static inline WF_TRACE_RESULT WfInspectRetirement(const WF_SAVED_RECORD *records,
    unsigned issued, unsigned confirmed, WF_QUEUE_OBSERVATION *out)
{
    if (!out) return WfTraceInputs;
    memset(out, 0, sizeof(*out));
    if (!records || confirmed > issued || issued > 65536) return WfTraceInputs;
    if (!WfTraceExchange(records + WfSavedAdd, 0x17, 5, 3, 44, 16)) return WfTraceAdd;
    const unsigned char *add = records[WfSavedAdd].data + 8;
    const unsigned char *allocation = records[WfSavedAllocation].data + 8;
    unsigned mask = WfDword(add + 4), tid = WfDword(add + 8), queue = WfTrace16(allocation);
    // Check one station, one data TID and a 128-entry ring. The memory
    // addresses at the end of ADD are deliberately ignored and may be redacted.
    if (WfDword(add) || !mask || (mask & (mask - 1)) || tid >= 16 ||
        WfDword(add + 12) || WfDword(add + 16) != 4 || !queue || queue > 31 ||
        WfTrace16(allocation + 2) || WfTrace16(allocation + 6)) return WfTraceAdd;

    if (!WfTraceExchange(records + WfSavedFlush, 0x1e, 1, 2, 16, WfFlushReply) ||
        records[WfSavedFlush].data[2] == records[WfSavedAdd].data[2]) return WfTraceFlush;
    const unsigned char *flush = records[WfSavedFlush].data + 8;
    const unsigned char *reply = records[WfSavedFlushed].data + 8;
    unsigned station = WfDword(flush), tids = WfTrace16(flush + 4);
    unsigned count = WfTrace16(reply + 2);
    if (station >= 32 || (1u << station) != mask || station != WfTrace16(reply) ||
        !(tids & (1u << tid)) || WfTrace16(flush + 6) || !count || count > WfFlushEntries)
        return WfTraceFlush;
    const unsigned char *match = NULL;
    unsigned seenTid = 0, seenQueue = 0;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *entry = reply + 4 + i * 8;
        unsigned t = WfTrace16(entry), q = WfTrace16(entry + 2);
        if (t >= 16 || !q || q > 31 || !(tids & (1u << t)) ||
            (seenTid & (1u << t)) || (seenQueue & (1u << q))) return WfTraceFlush;
        seenTid |= 1u << t;
        seenQueue |= 1u << q;
        if (t == tid && q == queue) match = entry;
    }
    if (!match) return WfTraceFlush;

    size_t completion = records[WfSavedRemoved].bytes;
    if ((completion != 8 && completion != 16) ||
        !WfTraceExchange(records + WfSavedRemove, 0x17, 5, 3, 44, (unsigned)completion) ||
        records[WfSavedRemove].data[2] == records[WfSavedAdd].data[2] ||
        records[WfSavedRemove].data[2] == records[WfSavedFlush].data[2]) return WfTraceRemove;
    const unsigned char *remove = records[WfSavedRemove].data + 8;
    if (WfDword(remove) != 1 || WfDword(remove + 4) != mask || WfDword(remove + 8) != tid)
        return WfTraceRemove;
    for (unsigned j = 12; j < 36; ++j)
        if (remove[j]) return WfTraceRemove;

    out->initial = WfTrace16(allocation + 4);
    out->expected = (out->initial + issued) & 65535u;
    out->before = WfTrace16(match + 4);
    out->after = WfTrace16(match + 6);
    if (!issued) out->warnings |= WfTraceEmpty;
    if (issued != confirmed) out->warnings |= WfTracePending;
    if (out->before != out->after) out->warnings |= WfTraceMoved;
    if (out->after != out->expected) out->warnings |= WfTracePosition;
    if (completion != 8) out->warnings |= WfTraceRemoveBody;
    return WfTraceParsed;
}
