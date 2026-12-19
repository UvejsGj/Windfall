// Serialized startup bookkeeping. Shared allocation checks are also used
// by the separate KMDF receive driver. No device register I/O here.
// The caller serializes notifications and state changes. Reserve/reclaim
// run at passive level, outside interrupt context, with exclusive ownership.
#pragma once
#include "layout.h"

typedef unsigned long long WF_U64;
typedef struct {
    void *handle;
    WF_U64 logical;
    unsigned size;
} WF_BLOCK;

// Success transfers one handle to the caller. Failure transfers none.
typedef struct {
    void *context;
    int (*allocate)(void *context, unsigned bytes, WF_BLOCK *out);
    void (*release)(void *context, void *handle);
    WF_U64 lastAddress; // Inclusive logical DMA limit supplied by the backend.
    unsigned alignment;
} WF_ALLOCATOR;

typedef enum { WfIdle, WfReserved, WfWaiting, WfOnline, WfStopping } WF_PHASE;
typedef struct {
    WF_ALLOCATOR allocator;
    WF_BLOCK blocks[WfGroups * WF_GROUP_LIMIT];
    unsigned count, pagingStart;
    WF_U64 epoch;
    WF_PHASE phase;
    unsigned pending;
} WF_BOOT;

// Logical events only. Never pass raw interrupt status or treat these as
// register masks. Alive means that the full startup response was validated.
#define WF_EVENT_ALIVE 1u
#define WF_EVENT_ERROR 2u
#define WF_EVENT_TIMEOUT 4u

static inline int WfBlockValid(const WF_ALLOCATOR *a, const WF_BLOCK *blocks,
                               unsigned count, const WF_BLOCK *block, unsigned size)
{
    if (!size || !block->handle || block->size != size || !block->logical ||
        (block->logical & (a->alignment - 1u)) ||
        block->logical > a->lastAddress || size - 1u > a->lastAddress - block->logical)
        return 0;
    WF_U64 last = block->logical + (size - 1u);
    for (unsigned i = 0; i < count; ++i) {
        const WF_BLOCK *prior = &blocks[i];
        if (block->logical <= prior->logical + (prior->size - 1u) && prior->logical <= last)
            return 0;
    }
    return 1;
}

static inline void WfReleaseRange(WF_BOOT *boot, unsigned begin, unsigned end)
{
    while (end > begin) {
        WF_BLOCK *b = &boot->blocks[--end];
        void *handle = b->handle;
        WF_BLOCK empty = {0};
        *b = empty;
        if (handle) boot->allocator.release(boot->allocator.context, handle);
    }
}

static inline void WfReturnToIdle(WF_BOOT *boot)
{
    WF_ALLOCATOR empty = {0};
    WfReleaseRange(boot, 0, boot->count);
    boot->allocator = empty;
    boot->count = boot->pagingStart = boot->pending = 0;
    boot->phase = WfIdle;
    // Preserve epoch across shutdown. Never accept a previous boot's work.
}

static inline int WfReserve(WF_BOOT *boot, const WF_LAYOUT *plan, const WF_ALLOCATOR *a)
{
    if (!boot || boot->phase != WfIdle || boot->epoch == ~0ULL ||
        !WfLayoutBytes(plan) || !a || !a->allocate || !a->release ||
        !a->alignment || (a->alignment & (a->alignment - 1u))) return 0;
    boot->allocator = *a;
    for (unsigned g = 0; g < WfGroups; ++g) {
        if (g == WfPaging) boot->pagingStart = boot->count;
        for (unsigned i = 0; i < plan->count[g]; ++i) {
            unsigned bytes = plan->bytes[g][i];
            WF_BLOCK b = {0};
            if (!a->allocate(a->context, bytes, &b)) {
                WfReturnToIdle(boot);
                return 0;
            }
            if (!WfBlockValid(a, boot->blocks, boot->count, &b, bytes)) {
                if (b.handle) a->release(a->context, b.handle);
                WfReturnToIdle(boot);
                return 0;
            }
            boot->blocks[boot->count++] = b;
        }
    }
    ++boot->epoch;
    boot->phase = WfReserved;
    return 1;
}

// The model assumes ownership passes to a device here. There is no doorbell,
// firmware copy, or other hardware action in this implementation.
static inline int WfArm(WF_BOOT *boot, WF_U64 epoch)
{
    if (boot->phase != WfReserved || boot->epoch != epoch) return 0;
    boot->phase = WfWaiting;
    return 1;
}

typedef enum { WfIgnored, WfWakeWorker, WfCoalesced } WF_NOTICE;
static inline WF_NOTICE WfNotify(WF_BOOT *boot, WF_U64 epoch, unsigned events)
{
    if (epoch != boot->epoch) return WfIgnored;
    if (boot->phase == WfWaiting) events &= WF_EVENT_ALIVE | WF_EVENT_ERROR | WF_EVENT_TIMEOUT;
    else if (boot->phase == WfOnline) events &= WF_EVENT_ERROR;
    else return WfIgnored;
    if (!events) return WfIgnored;
    WF_NOTICE result = boot->pending ? WfCoalesced : WfWakeWorker;
    boot->pending |= events;
    return result;
}

static inline int WfStop(WF_BOOT *boot, WF_U64 epoch)
{
    if (epoch != boot->epoch || boot->phase == WfIdle) return 0;
    boot->pending = 0;
    if (boot->phase == WfReserved) WfReturnToIdle(boot);
    else boot->phase = WfStopping;
    return 1;
}

// Passive worker. Error and timeout take precedence over a simultaneous
// successful start. Keep paging buffers for the rest of this boot.
static inline int WfDrain(WF_BOOT *boot, WF_U64 epoch)
{
    if (epoch != boot->epoch || !boot->pending) return 0;
    unsigned events = boot->pending;
    boot->pending = 0;
    if (events & (WF_EVENT_ERROR | WF_EVENT_TIMEOUT)) return WfStop(boot, epoch);
    if (boot->phase != WfWaiting || !(events & WF_EVENT_ALIVE)) return 0;
    WfReleaseRange(boot, 0, boot->pagingStart);
    boot->phase = WfOnline;
    return 1;
}

// A timeout, cancellation or removal alone never proves DMA has stopped.
// A future backend must independently establish both conditions.
static inline int WfReclaim(WF_BOOT *boot, WF_U64 epoch, int dmaIdle, int callbacksDrained)
{
    if (boot->phase != WfStopping || boot->epoch != epoch || !dmaIdle || !callbacksDrained) return 0;
    WfReturnToIdle(boot);
    return 1;
}
