// Offline AX211 Gen3 command layout for one AWDL MAC frame. The three
// spans are byte counts in host memory only. No device addresses, DMA
// descriptors, station configuration or doorbells are produced here.
#pragma once
#include "packet.h"

#define WF_TX_PREFIX 32u  // short command header + v10 fixed fields
#define WF_TX_FIRST 20u
#define WF_TX_CAPACITY (WF_TX_PREFIX + WF_MPDU_MAX + 2u)
#define WF_TX_SIM_QUEUE 1u

typedef struct {
    unsigned span[3];
    unsigned char bytes[WF_TX_CAPACITY];
} WF_TX_PLAN;

// Caller owns disjoint storage. The simulator supplies the sender identity,
// channel and queue index. Never derive the sender from an inbound packet.
static inline WF_PACKET_KIND WfPrepareAwdlTx(const unsigned char *frame, size_t length,
                                             const unsigned char sender[6], unsigned channel,
                                             unsigned index, WF_TX_PLAN *out)
{
    static const unsigned char empty[6] = {0};
    if (!out) return WfPacketInvalid;
    memset(out, 0, sizeof(*out));
    if (!sender || !frame || length > WF_MPDU_MAX || index > 255u) return WfPacketInvalid;
    WF_PACKET_KIND kind = WfClassifyAwdl(frame, (unsigned)length, 0, 0);
    if (kind != WfPacketData && kind != WfPacketAction) return kind;
    if (channel != 6 || (sender[0] & 1) || !memcmp(sender, empty, 6) ||
        memcmp(frame + 10, sender, 6) || !memcmp(frame + 4, empty, 6)) return WfPacketFiltered;

    unsigned header = frame[0] == 0x88 ? 26u : 24u;
    unsigned pad = header == 26 ? 2u : 0u;
    unsigned char *cmd = out->bytes;
    cmd[0] = 0x1c;
    cmd[2] = (unsigned char)index;
    cmd[3] = WF_TX_SIM_QUEUE;
    // The MAC length excludes command, alignment padding and FCS.
    cmd[4] = (unsigned char)length;
    cmd[5] = (unsigned char)(length >> 8);
    cmd[6] = 2; // unencrypted, no explicit rate override
    // Offload bits 8..12 count 16-bit header words. Bit 13 signals padding.
    cmd[9] = (unsigned char)((header / 2u) | (pad ? 0x20u : 0u));
    memcpy(cmd + WF_TX_PREFIX, frame, header);
    memcpy(cmd + WF_TX_PREFIX + header + pad, frame + header, length - header);
    out->span[0] = WF_TX_FIRST;
    out->span[1] = WF_TX_PREFIX + header + pad - WF_TX_FIRST;
    out->span[2] = (unsigned)length - header;
    return kind;
}
