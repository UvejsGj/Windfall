// Offline examination of a frozen queue-zero startup snapshot. This code
// never reads live DMA, writes a producer or rearms hardware. The caller
// owns the pages exclusively until return and supplies disjoint output
// storage off the stack. Only the initial 128 posted pages are eligible.
#pragma once
#include "rx.h"
#include "packet.h"

typedef struct {
    WF_ALIVE identity;
    unsigned accepted, filtered;
    WF_PACKET frames[WF_RX_SEED - 1];
} WF_RX_RESULT_SET;

static inline int WfRxSnapshotReady(const WF_RX *rx)
{
    if (!rx || rx->count != WfRxBlockCount || rx->prepared != WF_RX_SEED || rx->aliveSeen)
        return 0;
    for (unsigned i = 0; i < WfRxBlockCount; ++i) {
        if (!rx->cpu[i] || ((size_t)rx->cpu[i] & 7u) || rx->blocks[i].size != WfRxBytes(i))
            return 0;
    }
    return 1;
}

// Slot zero must be ALIVE. A snapshot that has reached ALIVE is consumed
// once, even if a later descriptor fails. No partial data escapes an error.
static inline int WfDecodeRxSnapshot(WF_RX *rx, WF_RX_RESULT_SET *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!WfRxSnapshotReady(rx)) return 0;
    const WF_RX_CD *cd = (const WF_RX_CD *)rx->cpu[WfCompletions];
    unsigned done = *(const unsigned short *)rx->cpu[WfHeads];
    if (!done || done > WF_RX_SEED ||
        !WfRxTakeAlive(rx, 0, WF_ALIVE_VERSION, &out->identity)) return 0;

    unsigned char seen[WF_RX_SEED] = {0};
    seen[cd[0].id - 1u] = 1; // WfRxTakeAlive validated the first tag.
    for (unsigned i = 1; i < done; ++i) {
        unsigned tag = cd[i].id;
        if (cd[i].flags || !tag || tag > WF_RX_SEED || seen[tag - 1u]) goto fault;
        unsigned page = tag - 1u;
        seen[page] = 1;
        const unsigned char *p = rx->cpu[WfSlab0 + page / WF_RX_SLAB_PAGES] +
                                 (page % WF_RX_SLAB_PAGES) * WF_RX_PAGE;
        unsigned wire = WfDword(p);
        size_t bytes = 4u + (wire & 0x3fffu);
        if (bytes < 8 || bytes > WF_RX_PAGE || (wire & 0x003f0000u)) goto fault;
        if (p[4] != 0xc1 || p[5] != 0) {
            if (p[4] == 1 && p[5] == 0) goto fault; // Unexpected firmware restart.
            ++out->filtered;
            continue;
        }
        WF_PACKET_KIND kind = WfDecodeAwdlRx(p, bytes, &out->frames[out->accepted]);
        if (kind == WfPacketInvalid) goto fault;
        if (kind == WfPacketFiltered) ++out->filtered;
        else ++out->accepted;
    }
    return 1;

fault:
    memset(out, 0, sizeof(*out));
    return 0;
}
