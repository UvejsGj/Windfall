// One saved queue-zero PNVM_INIT_COMPLETE_NTFY v1 record, never a grant.
// Sequence is transport metadata, not an identifier for a particular SKU.
#pragma once
#include "packet.h"

#define WF_PNVM_STATUS_BYTES (WF_FW_PREFIX + 4u)

static inline int WfDecodePnvmStatus(const unsigned char *packet, size_t bytes,
                                     unsigned version, unsigned *status)
{
    if (!status) return 0;
    *status = ~0u;
    if (version != 1 || bytes != WF_PNVM_STATUS_BYTES || !WfFwRecord(packet, bytes) ||
        packet[4] != 0xfe || packet[5] != 0x0c) return 0;
    *status = WfDword(packet + WF_FW_PREFIX);
    return 1;
}
