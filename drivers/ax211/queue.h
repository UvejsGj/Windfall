// Offline API 89 channel and scheduler fixtures. No hardware command
// submission, physical station provisioning or DMA address.
#pragma once
#include "transmit.h"

#define WF_PACKET_WINDOW 128u
#define WF_QUEUE_SPAN 65536ULL
#define WF_TX_RESPONSE_BYTES 48u
#define WF_STATION_V1_BYTES 96u
#define WF_SIM_STATION 3u
#define WF_SIM_LINK 2u
typedef unsigned long long WF_PACKET_ID;
typedef enum { WfQueueOff, WfQueueOpening, WfQueueReady } WF_QUEUE_PHASE;
typedef enum { WfTxRejected, WfTxSent, WfTxDropped } WF_TX_RESULT;

typedef struct {
    unsigned char phy[32]; // PHY_CONTEXT_CMD v4
    unsigned char request[8]; // wide scheduler request header
    unsigned char add[36]; // DATA_PATH SCD_QUEUE_CONFIG_CMD v3
} WF_QUEUE_PLAN;

typedef struct {
    WF_QUEUE_PHASE phase;
    unsigned char requestIndex;
    unsigned id, initial, staged, renewing;
    WF_PACKET_ID first;
    WF_PACKET_ID waitingSince, lastPoll;
    int waiting;
} WF_QUEUE;

static inline int WfQueuePlan(unsigned channel, unsigned widthMHz, WF_QUEUE_PLAN *plan)
{
    if (!plan) return 0;
    memset(plan, 0, sizeof(*plan));
    if (channel != 6 || widthMHz != 20) return 0;
    // Context 0, ADD, 2.4 GHz, primary 6, 20 MHz, LMAC 0. Other words
    // including the v4 reserved chain word stay zero.
    plan->phy[4] = 1;
    plan->phy[8] = (unsigned char)channel;
    plan->phy[12] = 1;
    // Reserved software command queue zero. The lifecycle assigns the
    // eight-bit command index once the opening request owns an epoch.
    plan->request[0] = 0x17;
    plan->request[1] = 5;
    plan->request[4] = sizeof(plan->add);
    plan->request[7] = 3;
    // Distinct identifiers make a station/link swap observable.
    // Single synthetic station 3, TID 0, ADD. 2^(4+3) = 128 entries.
    // The two 64-bit address fields remain empty, even in kernel builds.
    plan->add[4] = 1u << WF_SIM_STATION;
    plan->add[16] = 4;
    return 1;
}

// A single unassociated test peer on one simulated link. The v1 body
// is supplied by the simulator, never inferred from a firmware default.
// Require both addresses, type PEER (0), and zeroed optional fields.
static inline int WfStationMatches(const unsigned char peer[6], const unsigned char *body,
                                   size_t bytes, const WF_QUEUE_PLAN *plan, unsigned char index)
{
    WF_QUEUE_PLAN expected;
    if (!peer || !body || bytes != WF_STATION_V1_BYTES || !plan ||
        !WfQueuePlan(6, 20, &expected)) return 0;
    expected.request[2] = index;
    if (memcmp(plan, &expected, sizeof(expected)) ||
        WfDword(body) != WF_SIM_STATION || WfDword(body + 4) != WF_SIM_LINK ||
        WfDword(plan->add + 4) != (1u << WF_SIM_STATION) ||
        memcmp(body + 8, peer, 6) || body[14] || body[15] || memcmp(body + 16, peer, 6))
        return 0;
    for (unsigned i = 22; i < WF_STATION_V1_BYTES; ++i)
        if (body[i]) return 0;
    return 1;
}

// Unwrapped queue response v2. The fixture reserves queue zero and uses
// only IDs representable in the short command sequence.
static inline int WfQueueAccept(WF_QUEUE *q, const unsigned char *p, size_t n)
{
    if (q->phase != WfQueueOpening || !p || n != 8 ||
        !p[0] || p[0] > 31 || p[1] || p[2] || p[3] || p[6] || p[7]) return 0;
    q->id = p[0];
    q->initial = WfDword(p + 4) & 0xffffu;
    q->phase = WfQueueReady;
    return 1;
}

static inline unsigned WfQueuePosition(const WF_QUEUE *q, WF_PACKET_ID ticket)
{
    return (unsigned)((ticket - q->first + q->initial) & 0xffffu);
}

// TX response v7, one unaggregated status followed by the scheduler SSN.
// A valid 16-bit position alone never identifies an outstanding host ticket.
// Require the full session and ticket in the caller before consuming a slot.
static inline WF_TX_RESULT WfQueueResultAt(unsigned id, unsigned pos, const unsigned char *p, size_t n)
{
    if (!id || id > 31 || pos > 0xffffu || !p ||
        n != WF_TX_RESPONSE_BYTES || p[0] != 1 || WfDword(p + 36) != id)
        return WfTxRejected;
    if (p[42] != (pos & 255u) || p[43] != id ||
        WfDword(p + 44) != ((pos + 1) & 0xffffu)) return WfTxRejected;
    if (p[40] == 1 || p[40] == 2) return WfTxSent;
    if (p[40] >= 0x81 && p[40] <= 0x92) return WfTxDropped;
    return WfTxRejected; // postponed, unknown or incomplete
}

static inline WF_TX_RESULT WfQueueResult(const WF_QUEUE *q, WF_PACKET_ID ticket,
                                        const unsigned char *p, size_t n)
{
    if (q->phase != WfQueueReady || ticket < q->first) return WfTxRejected;
    return WfQueueResultAt(q->id, WfQueuePosition(q, ticket), p, n);
}
