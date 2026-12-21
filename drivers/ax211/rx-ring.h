// RAM-only queue-zero ownership. One 4 KiB page per outstanding buffer.
// Match the receive descriptor sizes in rx.h. Address fields are offsets
// into this private array. Never dereference a field from a completion.
#pragma once
#include "queue.h"

#define WF_RX_COPY_BYTES 4096u
#define WF_REFILL_LIMIT 16u
typedef struct {
    unsigned char bytes[16];
} WF_RX_POST;

typedef struct {
    unsigned char page[WF_PACKET_WINDOW][WF_RX_COPY_BYTES];
    WF_RX_POST posted[WF_PACKET_WINDOW];
    WF_PACKET_ID next;
    unsigned pending;
} WF_RX_RING;

static inline unsigned WfRxCopySlot(WF_PACKET_ID ticket)
{
    return (unsigned)(ticket % WF_PACKET_WINDOW);
}

static inline WF_RX_POST WfRxTransfer(unsigned slot)
{
    WF_RX_POST post = {0};
    post.bytes[0] = (unsigned char)(slot + 1);
    unsigned offset = slot * WF_RX_COPY_BYTES;
    post.bytes[9] = (unsigned char)(offset >> 8);
    post.bytes[10] = (unsigned char)(offset >> 16);
    return post;
}

static inline WF_PACKET_KIND WfRxReserve(WF_RX_RING *ring, WF_PACKET_ID *ticket, WF_RX_POST *post)
{
    if (ring->pending == WF_PACKET_WINDOW) return WfPacketFull;
    if (ring->next == ~0ULL || ring->pending > WF_PACKET_WINDOW) return WfPacketClosed;
    unsigned slot = WfRxCopySlot(ring->next);
    static const WF_RX_POST empty = {0};
    if (memcmp(&ring->posted[slot], &empty, sizeof(empty))) return WfPacketClosed;
    *ticket = ring->next++;
    *post = WfRxTransfer(slot);
    ring->posted[slot] = *post;
    ++ring->pending;
    return WfPacketPosted;
}

// The simulator delivers in order. A late or out-of-order host token
// cannot consume a newer page even when both use the same 16-bit tag.
static inline WF_PACKET_KIND WfRxConsume(WF_RX_RING *ring, WF_PACKET_ID ticket,
                                         const unsigned char *cd, size_t cdBytes,
                                         const unsigned char *wire, size_t bytes, WF_PACKET *out)
{
    if (!ring->pending || ticket != ring->next - ring->pending) return WfPacketStale;
    unsigned slot = WfRxCopySlot(ticket);
    WF_RX_POST expected = WfRxTransfer(slot);
    if (!cd || cdBytes != 32 || cd[4] != slot + 1 || cd[5] || cd[6] ||
        memcmp(&expected, &ring->posted[slot], sizeof(expected))) return WfPacketClosed;

    unsigned char *page = ring->page[slot];
    WF_PACKET_KIND kind = WfPacketInvalid;
    if (wire && bytes >= 8 && bytes <= WF_RX_COPY_BYTES) {
        memcpy(page, wire, bytes);
        if (!WfFwRecord(page, bytes)) kind = WfPacketInvalid;
        else if (page[4] == 1 && page[5] == 0 && (page[7] & 0x80u))
            kind = WfPacketClosed; // unexpected unsolicited ALIVE
        else kind = WfDecodeAwdlRx(page, bytes, out);
    }
    memset(page, 0, WF_RX_COPY_BYTES);
    memset(&ring->posted[slot], 0, sizeof(expected));
    --ring->pending;
    return kind;
}
