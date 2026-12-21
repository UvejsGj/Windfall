// AX211 preflight codec for one CPU-owned queue-zero RX_MPDU notification.
// The caller supplies disjoint, stable storage. No MMIO, DMA or allocation.
#pragma once
#include <stddef.h>
#include <string.h>
#include "probe.h"

#define WF_MPDU_MAX 2346u
typedef enum {
    WfPacketInvalid, WfPacketFiltered, WfPacketAction, WfPacketData,
    WfPacketClosed, WfPacketFull, WfPacketPosted, WfPacketStale
} WF_PACKET_KIND;
typedef struct {
    unsigned length, channel, deviceTime, rateFlags;
    int rssiDbm; // zero if no receive chain reported energy
    unsigned char payload[WF_MPDU_MAX];
} WF_PACKET;

// One isolated queue-zero record. Size includes the four-byte short
// command header, excludes the transport word and any external alignment.
// The driver supplies the first four bytes in little endian order.
#define WF_FW_PREFIX 8u
static inline int WfFwRecord(const unsigned char *p, size_t bytes)
{
    if (!p || bytes < WF_FW_PREFIX || bytes > 4096) return 0;
    unsigned flags = WfDword(p);
    // Reserved size bits 14-15, wrong RX queue, reserved bits 27-28,
    // and reserved sequence bits 13-14 are outside this model.
    return (flags & 0x3fffu) == bytes - 4 && !(flags & 0x183fc000u) && !(p[7] & 0x60u);
}

// Common admission check for plain MAC frames and padded receive records.
// The protocol engine is still responsible for TLVs and IPv6 contents.
static inline WF_PACKET_KIND WfClassifyAwdl(const unsigned char *mac, unsigned length,
                                            unsigned pad, unsigned fcs)
{
    static const unsigned char bssid[] = {0, 0x25, 0, 0xff, 0x94, 0x73};
    static const unsigned char action[] = {127, 0, 0x17, 0xf2, 8};
    static const unsigned char snap[] = {0xaa, 0xaa, 3, 0, 0x17, 0xf2, 8, 0, 3, 4};
    if (!mac || !length || (pad && pad != 2) || (fcs && fcs != 4)) return WfPacketInvalid;
    unsigned header = mac[0] == 0x88 ? 26u : 24u;
    if (length < header + pad + fcs + 16 || length - pad - fcs > WF_MPDU_MAX)
        return WfPacketInvalid;
    if ((mac[1] & 0xc7) || (mac[22] & 15) || memcmp(mac + 16, bssid, sizeof(bssid)) ||
        (header == 26 && (mac[24] & 0x80))) return WfPacketFiltered;
    const unsigned char *body = mac + header + pad;
    unsigned bodyBytes = length - header - pad - fcs;
    if (mac[0] == 0xd0) {
        if (memcmp(body, action, sizeof(action)) || (body[6] != 0 && body[6] != 3))
            return WfPacketFiltered;
        return WfPacketAction;
    }
    if (mac[0] != 8 && mac[0] != 0x88) return WfPacketFiltered;
    if (memcmp(body, snap, sizeof(snap)) || body[14] != 0x86 || body[15] != 0xdd)
        return WfPacketFiltered;
    if (bodyBytes < 56 || (body[16] >> 4) != 6 ||
        (((unsigned)body[20] << 8) | body[21]) != bodyBytes - 56) return WfPacketInvalid;
    return WfPacketData;
}

// Intel multi-queue V3 layout, followed by the 802.11 frame.
static inline WF_PACKET_KIND WfDecodeAwdlRx(const unsigned char *p, size_t bytes, WF_PACKET *out)
{
    if (!out) return WfPacketInvalid;
    memset(out, 0, sizeof(*out));
    if (bytes < 72 || !WfFwRecord(p, bytes)) return WfPacketInvalid;
    if (p[4] != 0xc1 || p[5] != 0 || !(p[7] & 0x80))
        return WfPacketFiltered;
    const unsigned char *d = p + 8;
    unsigned length = WfDword(d) & 0xffffu;
    if (length < 24 || length != bytes - 72) return WfPacketInvalid;
    unsigned status = WfDword(d + 12);
    // Require CRC and overrun success. Drop replay, encryption/decryption,
    // duplicate, reserved high status and A-MSDU indications.
    const unsigned rejected = (1u << 7) | (15u << 8) | (1u << 22) | (1u << 29);
    if ((status & 3u) != 3u || (status & rejected) || (d[3] & 0x40u) || d[42] != 6)
        return WfPacketFiltered;
    unsigned pad = (d[3] & 0x20) ? 2u : 0u;
    unsigned fcs = (d[2] & 0xf0u) >> 3;
    if (fcs && fcs != 4) return WfPacketFiltered;
    const unsigned char *mac = d + 64;
    WF_PACKET_KIND kind = WfClassifyAwdl(mac, length, pad, fcs);
    if (kind != WfPacketData && kind != WfPacketAction) return kind;
    unsigned header = mac[0] == 0x88 ? 26u : 24u;
    const unsigned char *body = mac + header + pad;
    unsigned bodyBytes = length - header - pad - fcs;

    unsigned energy = d[40];
    if (!energy || (d[41] && d[41] < energy)) energy = d[41];
    out->rssiDbm = -(int)energy;
    out->rateFlags = WfDword(d + 36);
    out->channel = d[42];
    out->deviceTime = WfDword(d + 44);
    out->length = header + bodyBytes;
    memcpy(out->payload, mac, header);
    memcpy(out->payload + header, body, bodyBytes);
    return kind;
}
