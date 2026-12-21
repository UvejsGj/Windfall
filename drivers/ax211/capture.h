// Software completion replay, serialized by the same passive packet lock.
// No live descriptor reads, ISR callbacks, DMA ownership or device writes.
// The producer freezes bytes at capture time. Only a signalled and verified
// prefix can be dispatched. Arrival cutoffs never advance during a pause.
#pragma once
#include "service.h"

typedef enum {
    WfNoticeIdle, WfNoticeSchedule, WfNoticeCoalesced, WfNoticeStale, WfNoticeClosed
} WF_CAPTURE_NOTICE;

typedef struct {
    WF_PACKET_ID epoch, through;
    unsigned head;
} WF_CAPTURE_HEAD;

static inline WF_CAPTURE_HEAD WfCaptureHead(WF_PACKET_ID epoch, WF_PACKET_ID through)
{
    WF_CAPTURE_HEAD head = {epoch, through, (unsigned)(through % WF_CAPTURE_SLOTS)};
    return head;
}

static inline WF_STREAM_RESULT WfLifeCapture(WF_LIFE *l, const WF_CAPTURE_OWNER *owner,
                                            const WF_STREAM_CONTEXT *origins, unsigned records,
                                            const unsigned char *wire, size_t bytes)
{
    if (!owner) return WfStreamInvalid;
    return WfStreamAdmit(l, origins, records, wire, bytes, records == 1, owner);
}

// Replay an interrupt with a captured one-past completion head. No record
// parsing or dispatch here. The full software counter resolves wrapped heads.
// A real ISR must never enter this pageable, lock-serialized test interface.
static inline WF_CAPTURE_NOTICE WfLifeSignal(WF_LIFE *l, WF_CAPTURE_HEAD head, int fatal)
{
    if (!WfStreamCurrent(l, head.epoch)) return WfNoticeClosed;
    WF_CAPTURE_RING *ring = &l->stream->capture;
    if (fatal || head.through > ring->submitted || head.head != head.through % WF_CAPTURE_SLOTS) {
        WfLifeDrain(l);
        return WfNoticeClosed;
    }
    if (head.through < ring->signalled) return WfNoticeStale;
    if (head.through == ring->taken) return WfNoticeIdle;
    int pending = ring->signalled != ring->taken;
    ring->signalled = head.through;
    return pending ? WfNoticeCoalesced : WfNoticeSchedule;
}

// A copied descriptor can be returned once its records are published.
// The stream still owns the underlying bytes until the last dispatch.
// A nonzero 'more' schedules another pass even if no new signal arrives.
static inline WF_SERVICE_RESULT WfLifePublish(WF_LIFE *l, WF_PACKET_ID epoch, unsigned budget,
                                              unsigned *more, WF_STREAM_WAKE *wake)
{
    if (more) *more = 0;
    if (wake) memset(wake, 0, sizeof(*wake));
    if (!more || !wake || !budget || budget > WF_CAPTURE_DEPTH) return WfServiceInvalid;
    if (!WfStreamCurrent(l, epoch)) return WfServiceClosed;
    WF_STREAM *s = l->stream;
    WF_CAPTURE_RING *ring = &s->capture;
    while (budget-- && ring->taken < ring->signalled) {
        WF_CAPTURE_ENTRY *entry = &ring->entries[ring->taken % WF_CAPTURE_DEPTH];
        if (!WfCaptureMatches(&entry->owner, epoch, ring->taken) ||
            entry->end <= s->consumed + s->visible || entry->end > s->consumed + s->count ||
            entry->records > WF_PAGE_RECORDS ||
            entry->end - (s->consumed + s->visible) != entry->records) {
            WfLifeDrain(l);
            return WfServiceClosed;
        }
        s->visible = (unsigned)(entry->end - s->consumed);
        memset(entry, 0, sizeof(*entry));
        ++ring->taken;
    }
    WF_SERVICE_RESULT result = WfLifeWake(l, epoch, wake);
    if (result != WfServiceClosed) *more = ring->taken != ring->signalled;
    return result;
}
