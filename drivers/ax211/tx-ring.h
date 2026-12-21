// In-memory AX211 transmit window. Transfer buffer locations are byte
// offsets into page[][] only. No physical address or hardware producer.
#pragma once
#include "queue.h"

#define WF_TX_STRIDE 4096u
#define WF_TX_OFFSET 64u
#define WF_TFH_BYTES 256u

typedef struct {
    unsigned char descriptor[WF_TFH_BYTES];
    unsigned char count[2], slot[2];
} WF_TX_RECORD;

typedef struct {
    unsigned char page[WF_PACKET_WINDOW][WF_TX_STRIDE];
    unsigned char descriptors[WF_PACKET_WINDOW][WF_TFH_BYTES];
    unsigned char counts[WF_PACKET_WINDOW][2];
    WF_PACKET_ID owner[WF_PACKET_WINDOW];
    unsigned char used[WF_PACKET_WINDOW];
    // Serialized planning scratch. No command may escape through stage.
    WF_TX_PLAN scratch;
} WF_TX_RING;

typedef char WF_TX_PAGE_FITS[WF_TX_OFFSET + WF_TX_CAPACITY <= WF_TX_STRIDE ? 1 : -1];

static inline unsigned WfTxSlot(unsigned position)
{
    return position % WF_PACKET_WINDOW;
}

static inline void WfTxPut16(unsigned char *p, unsigned n)
{
    p[0] = (unsigned char)n;
    p[1] = (unsigned char)(n >> 8);
}

static inline unsigned WfTxGet16(const unsigned char *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

// Three packed buffers occupy the first 32 descriptor bytes. The byte
// count is the original MAC length. One 64-byte fetch has chunk code zero.
static inline int WfTxDescribe(const unsigned char *cmd, unsigned slot, unsigned queue,
                               unsigned position, WF_TX_RECORD *out)
{
    memset(out, 0, sizeof(*out));
    if (slot >= WF_PACKET_WINDOW || !queue || queue > 31 || cmd[0] != 0x1c || cmd[1] ||
        cmd[2] != (position & 255u) || cmd[3] != queue) return 0;
    unsigned len = WfTxGet16(cmd + 4);
    unsigned type = cmd[WF_TX_PREFIX];
    if (type != 0x88 && type != 8 && type != 0xd0) return 0;
    unsigned header = type == 0x88 ? 26u : 24u;
    unsigned pad = header == 26 ? 2u : 0u;
    if (len < header + 16 || len > WF_MPDU_MAX || cmd[6] != 2 || cmd[7] ||
        WfDword(cmd + 8) != (pad ? 0x2d00u : 0x0c00u)) return 0;
    for (unsigned i = 12; i < WF_TX_PREFIX; ++i)
        if (cmd[i]) return 0;
    if (pad && (cmd[WF_TX_PREFIX + header] || cmd[WF_TX_PREFIX + header + 1])) return 0;
    unsigned sizes[3] = {WF_TX_FIRST, WF_TX_PREFIX + header + pad - WF_TX_FIRST, len - header};
    out->descriptor[0] = 3;
    unsigned offset = slot * WF_TX_STRIDE + WF_TX_OFFSET;
    for (unsigned i = 0; i < 3; ++i) {
        unsigned char *tb = out->descriptor + 2 + 10 * i;
        WfTxPut16(tb, sizes[i]);
        WfTxPut16(tb + 2, offset);
        WfTxPut16(tb + 4, offset >> 16);
        offset += sizes[i];
    }
    WfTxPut16(out->count, len);
    WfTxPut16(out->slot, slot);
    return 1;
}

static inline int WfTxStage(WF_TX_RING *ring, const WF_QUEUE *q, WF_PACKET_ID ticket,
                            const WF_TX_PLAN *plan)
{
    if (!ring || q->phase != WfQueueReady || ticket < q->first) return 0;
    unsigned pos = WfQueuePosition(q, ticket), slot = WfTxSlot(pos);
    WF_TX_RECORD entry;
    if (ring->used[slot] || !WfTxDescribe(plan->bytes, slot, q->id, pos, &entry)) return 0;
    unsigned bytes = 0;
    for (unsigned i = 0; i < 3; ++i) {
        if (plan->span[i] != WfTxGet16(entry.descriptor + 2 + i * 10)) return 0;
        bytes += plan->span[i];
    }
    if (bytes > sizeof(plan->bytes)) return 0;
    memcpy(ring->page[slot] + WF_TX_OFFSET, plan->bytes, bytes);
    memcpy(ring->descriptors[slot], entry.descriptor, WF_TFH_BYTES);
    memcpy(ring->counts[slot], entry.count, 2);
    ring->owner[slot] = ticket;
    ring->used[slot] = 1;
    return 1;
}

// Never follow a descriptor address. Derive the permitted offsets from
// the slot, then validate the whole record before reading command data.
static inline int WfTxInspect(const WF_TX_RING *ring, const WF_QUEUE *q, WF_PACKET_ID ticket,
                              WF_TX_RECORD *out, WF_TX_PLAN *copy)
{
    if (out) memset(out, 0, sizeof(*out));
    if (copy) memset(copy, 0, sizeof(*copy));
    if (!ring || q->phase != WfQueueReady || ticket < q->first) return 0;
    unsigned pos = WfQueuePosition(q, ticket), slot = WfTxSlot(pos);
    WF_TX_RECORD expected;
    const unsigned char *cmd = ring->page[slot] + WF_TX_OFFSET;
    if (ring->used[slot] != 1 || ring->owner[slot] != ticket ||
        !WfTxDescribe(cmd, slot, q->id, pos, &expected) ||
        memcmp(ring->descriptors[slot], expected.descriptor, WF_TFH_BYTES) ||
        memcmp(ring->counts[slot], expected.count, 2)) return 0;
    if (copy) {
        unsigned bytes = 0;
        for (unsigned i = 0; i < 3; ++i) {
            copy->span[i] = WfTxGet16(expected.descriptor + 2 + i * 10);
            bytes += copy->span[i];
        }
        memcpy(copy->bytes, cmd, bytes);
    }
    if (out) *out = expected;
    return 1;
}

static inline void WfTxClear(WF_TX_RING *ring, unsigned slot)
{
    memset(ring->page[slot], 0, WF_TX_STRIDE);
    memset(ring->descriptors[slot], 0, WF_TFH_BYTES);
    memset(ring->counts[slot], 0, 2);
    ring->owner[slot] = 0;
    ring->used[slot] = 0;
}
