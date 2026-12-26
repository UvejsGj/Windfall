// CPU-only verification for the pinned pair. This representation is not
// an Intel command or a DMA descriptor. No device mapping or upload path.
#pragma once
#include "firmware.h"

#define WF_PNVM_SIZE 55208u
#define WF_PNVM_SHA256 "7340883F82BF6151C7494B32C73AEFC690817B1FD3F67C39FD54070AC8F30345"

typedef struct {
    unsigned firstBytes, totalBytes;
} WF_PROFILE_COPY;

// Source, destination, SKU and summary must be disjoint. The caller pins
// the source for the whole call. Re-read offsets from this exact buffer
// so an index from a different file cannot redirect the copy.
static inline int WfCopyProfile(const unsigned char *src, size_t length, const WF_IMAGE *image,
                                const unsigned sku[3], unsigned char *dst, size_t capacity,
                                WF_PROFILE_COPY *summary)
{
    if (summary) memset(summary, 0, sizeof(*summary));
    if (!dst || !capacity) return 0;
    memset(dst, 0, capacity);
    WF_PNVM parsed;
    if (!summary || !sku || !WfParsePnvm(src, length, image, &parsed)) return 0;
    const WF_PROFILE *match = NULL;
    for (unsigned i = 0; i < parsed.count; ++i) {
        const WF_PROFILE *p = &parsed.profiles[i];
        if (memcmp(sku, p->sku, sizeof(p->sku))) continue;
        if (match) return 0;
        match = p;
    }
    if (!match) return 0;
    // Validate both chunks before exposing the first byte.
    size_t total = 0;
    for (unsigned i = 0; i < WF_PNVM_PARTS; ++i) {
        unsigned offset = match->offset[i], count = match->bytes[i];
        if (offset > length || count > length - offset || count > capacity - total) return 0;
        total += count;
    }
    memcpy(dst, src + match->offset[0], match->bytes[0]);
    memcpy(dst + match->bytes[0], src + match->offset[1], match->bytes[1]);
    summary->firstBytes = match->bytes[0];
    summary->totalBytes = (unsigned)total;
    return 1;
}
