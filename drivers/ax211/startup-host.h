// User-mode exercise of staging with ordinary RAM and invented addresses.
// Nothing here is a mapping, a firmware interpreter or an executable page.
#pragma once
#include <stdlib.h>
#include "startup-irq.h"

typedef struct {
    void *handles[WfRxBlockCount + WfStageLimit];
    unsigned count, failAt, errors;
    WF_U64 overrideLast;
} WF_HOST_POOL;

static int HostTake(void *context, unsigned bytes, WF_BLOCK *out)
{
    WF_HOST_POOL *h = context;
    if (h->count >= ARRAYSIZE(h->handles) || h->count == h->failAt) return 0;
    void *p = malloc(bytes);
    if (!p) return 0;
    memset(p, 0xa5, bytes);
    out->handle = p;
    out->size = bytes;
    out->logical = 0x100000000ULL + h->count * WF_RX_MAX_BLOCK;
    if (h->overrideLast && h->count == WfRxBlockCount + WfCommands)
        out->logical = h->overrideLast;
    h->handles[h->count++] = p;
    return 1;
}

static void HostDrop(void *context, void *handle)
{
    WF_HOST_POOL *h = context;
    if (!h->count || handle != h->handles[h->count - 1]) {
        ++h->errors;
        return;
    }
    h->handles[--h->count] = NULL;
    free(handle);
}

static unsigned char *HostView(void *handle) { return handle; }

static inline WF_U64 HostQword(const unsigned char *p)
{
    return WfDword(p) | ((WF_U64)WfDword(p + 4) << 32);
}

// Replay the file records independently and compare every copied byte
// and address against its slot in the three scratch tables.
static inline int HostCompare(const WF_STAGE *s, const unsigned char *data, size_t size)
{
    WF_CURSOR cur = {data + 88, size - 88};
    WF_TLV t;
    unsigned next = WfFirstSection, offset = 636, loaders = 0;
    const unsigned char *p = s->block[WfScratch].handle;
    while (cur.left) {
        if (!WfNextRecord(&cur, &t)) return 0;
        if (t.type == 52) {
            if (t.length != WF_IML_BYTES || memcmp(s->block[WfLoader].handle, t.data, t.length))
                return 0;
            ++loaders;
        }
        if (t.type != 19) continue;
        if (t.length <= 4) return 0;
        unsigned tag = WfDword(t.data);
        if (tag == WF_CPU_SPLIT) offset = 124;
        else if (tag == WF_PAGING_SPLIT) offset = 1148;
        else {
            if (next >= s->count || offset + 8 > WF_SCRATCH_BYTES) return 0;
            const WF_BLOCK *b = &s->block[next++];
            if (b->size != t.length - 4 || b->logical != HostQword(p + offset) ||
                memcmp(b->handle, t.data + 4, b->size)) return 0;
            offset += 8;
        }
    }
    return next == s->count && loaders == 1;
}

static inline int HostStagePinned(const unsigned char *data, size_t bytes)
{
    WF_HOST_POOL pool = {0};
    pool.failAt = ~0u;
    WF_ALLOCATOR a = {&pool, HostTake, HostDrop, ~0ULL, WF_RX_PAGE};
    WF_RX rx = {0};
    WF_STAGE stage = {0};
    const WF_REPORT fixture = {32, WF_VERSION, 0x7a708086u, 0x00948086u, 0x11, 0x370, 0x10d000, 0};
    if (WfRxPrepare(&rx, &fixture, &a, HostView) != WfRxOk) return 0;
    int ok = WfStage(&stage, &fixture, &rx, &a, HostView, data, bytes) &&
             stage.count == 67 && HostCompare(&stage, data, bytes);
    WfUnstage(&stage, 0, 0);
    WfRxDiscard(&rx, &a);
    return ok && !pool.count && !pool.errors;
}
