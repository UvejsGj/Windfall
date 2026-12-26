// So/GF context-info v2. Only the owner of the immutable, hash-checked
// image may call WfStage. No file I/O, user pointers or register mapping.
#pragma once
#include "rx.h"
#include "firmware.h"

#define WF_UCODE_SIZE 1737112u
#define WF_UCODE_SHA256 "7423E128E22EE9A6B6B3167DE7E1E7977A3F03313D7D928557A1CA7CC30AC019"
#define WF_IML_BYTES 13944u
#define WF_SCRATCH_BYTES 1660u
#define WF_SCRATCH_FULL (WF_SCRATCH_BYTES + 8u * 8u)
#define WF_COMMAND_BYTES (128u * 256u)
// Keep the published ring and scratch lengths unchanged. Reserve private,
// device-read-only tails for calibration and four non-recycled commands.
#define WF_FRAGMENT_BYTES (4u * WF_RX_PAGE)
#define WF_SCRATCH_ALLOC (2u * WF_RX_PAGE + 2u * WF_FRAGMENT_BYTES)
#define WF_COMMAND_ALLOC (WF_COMMAND_BYTES + WF_RX_PAGE)
// Data queue storage lives through the same grant and shutdown as RX.
// The first page is the byte-count table, followed by 128 x 256-byte TFDs.
#define WF_DATA_TABLE_BYTES (9u * WF_RX_PAGE)
#define WF_DATA_SLAB_BYTES (32u * WF_RX_PAGE)
#define WF_DATA_SLABS 4u
enum { WfContextV2, WfScratch, WfCommands, WfLoader, WfDataTables, WfDataSlab0,
       WfFirstSection = WfDataSlab0 + WF_DATA_SLABS,
       WfStageLimit = WfFirstSection + WfGroups * WF_GROUP_LIMIT };

#define WF_DMA_SLOTS (WfRxBlockCount + WfFirstSection + 58u)
#define WF_DMA_BASE 0x10000000ULL
#define WF_DMA_STEP 0x40000u
static inline WF_U64 WfDmaAddress(unsigned slot)
{
    return WF_DMA_BASE + slot * WF_DMA_STEP;
}

typedef struct {
    WF_BLOCK block[WfStageLimit];
    WF_ALLOCATOR allocator;
    const WF_RX *owner;
    unsigned count, ready, published;
    unsigned rev, rf;
} WF_STAGE;

static inline void WfStore16(unsigned char *dst, unsigned value)
{
    dst[0] = (unsigned char)value;
    dst[1] = (unsigned char)(value >> 8);
}

static inline void WfStore32(unsigned char *dst, unsigned value)
{
    WfStore16(dst, value);
    WfStore16(dst + 2, value >> 16);
}

static inline void WfStore64(unsigned char *dst, WF_U64 value)
{
    WfStore32(dst, (unsigned)value);
    WfStore32(dst + 4, (unsigned)(value >> 32));
}

static inline int WfUnstage(WF_STAGE *s, int dmaStopped, int callbacksDrained)
{
    if (!s || (s->published && (!dmaStopped || !callbacksDrained))) return 0;
    while (s->count) {
        WF_BLOCK *b = &s->block[--s->count];
        s->allocator.release(s->allocator.context, b->handle);
        memset(b, 0, sizeof(*b));
    }
    memset(s, 0, sizeof(*s));
    return 1;
}

static inline unsigned char *WfNewBlock(WF_STAGE *s, const WF_RX *rx,
                                        WF_CPU_VIEW view, unsigned bytes)
{
    WF_ALLOCATOR *a = &s->allocator;
    if (s->count >= WfStageLimit) return NULL;
    WF_BLOCK *b = &s->block[s->count];
    if (!a->allocate(a->context, bytes, b)) return NULL;
    if (!WfBlockValid(a, s->block, s->count, b, bytes) ||
        !WfBlockValid(a, rx->blocks, rx->count, b, bytes) ||
        (b->logical >> 32) != ((b->logical + (bytes - 1u)) >> 32)) {
        if (b->handle) a->release(a->context, b->handle);
        return NULL;
    }
    ++s->count;
    unsigned char *p = view(b->handle);
    if (p) memset(p, 0, bytes);
    return p;
}

// Explicit little-endian stores: the command, completion and scratch
// pointers in this packed format are not naturally aligned.
static inline int WfStage(WF_STAGE *s, const WF_REPORT *r, const WF_RX *rx,
                          const WF_ALLOCATOR *a, WF_CPU_VIEW view,
                          const unsigned char *image, size_t bytes)
{
    WF_IMAGE info;
    if (!s || s->count || s->published || s->ready || !rx || rx->count != WfRxBlockCount ||
        rx->prepared != WF_RX_SEED || rx->aliveSeen || !WfRxTarget(r) ||
        !a || !a->allocate || !a->release || a->alignment != WF_RX_PAGE || !view ||
        !WfParseImage(image, bytes, &info) || info.build != 0x5afa0ea1u) return 0;
    for (unsigned i = 0; i < rx->count; ++i) {
        const WF_BLOCK *b = &rx->blocks[i];
        if (!rx->cpu[i] || !WfBlockValid(a, rx->blocks, i, b, WfRxBytes(i)) ||
            (b->logical >> 32) != ((b->logical + (b->size - 1u)) >> 32)) return 0;
    }
    s->allocator = *a;
    unsigned char *ctx = WfNewBlock(s, rx, view, WF_RX_PAGE);
    if (!ctx) goto fail;
    unsigned char *scratch = WfNewBlock(s, rx, view, WF_SCRATCH_ALLOC);
    if (!scratch || !WfNewBlock(s, rx, view, WF_COMMAND_ALLOC)) goto fail;
    unsigned char *loader = WfNewBlock(s, rx, view, WF_IML_BYTES);
    if (!loader) goto fail;
    if (!WfNewBlock(s, rx, view, WF_DATA_TABLE_BYTES)) goto fail;
    for (unsigned i = 0; i < WF_DATA_SLABS; ++i)
        if (!WfNewBlock(s, rx, view, WF_DATA_SLAB_BYTES)) goto fail;

    WF_CURSOR cursor = {image + 88, bytes - 88};
    WF_TLV tlv;
    unsigned haveLoader = 0, index = 0;
    WF_GROUP group = WfLmac;
    // The wire order is UMAC, LMAC, paging. The file puts LMAC first.
    const unsigned table[] = {124 + 512, 124, 124 + 1024};
    while (cursor.left) {
        if (!WfNextRecord(&cursor, &tlv)) goto fail;
        if (tlv.type == 52) {
            if (haveLoader || tlv.length != WF_IML_BYTES) goto fail;
            memcpy(loader, tlv.data, tlv.length);
            haveLoader = 1;
        }
        if (tlv.type != 19) continue;
        if (tlv.length <= 4) goto fail;
        unsigned tag = WfDword(tlv.data);
        if (tag == WF_CPU_SPLIT || tag == WF_PAGING_SPLIT) {
            if (index != info.layout.count[group]) goto fail;
            group = tag == WF_CPU_SPLIT ? WfUmac : WfPaging;
            index = 0;
            continue;
        }
        if (index >= info.layout.count[group] || tlv.length - 4 != info.layout.bytes[group][index])
            goto fail;
        unsigned slot = s->count;
        if (slot >= WfStageLimit) goto fail;
        unsigned char *section = WfNewBlock(s, rx, view, tlv.length - 4);
        if (!section) goto fail;
        memcpy(section, tlv.data + 4, tlv.length - 4);
        WfStore64(scratch + table[group] + index * 8, s->block[slot].logical);
        ++index;
    }
    if (!haveLoader || group != WfPaging || index != info.layout.count[group]) goto fail;
    WfStore16(scratch, r->hardwareRevision);
    WfStore16(scratch + 4, WF_SCRATCH_FULL / 4);
    WfStore32(scratch + 8, 0xf0000u); // 4 KiB receive, MTR mode, 256-byte entries
    WfStore64(scratch + 48, rx->blocks[WfTransfers].logical);
    WF_U64 peripheral = rx->blocks[WfPeripheral].logical;
    WfStore64(ctx + 8, peripheral);
    WfStore64(ctx + 16, rx->blocks[WfHeads].logical);
    WfStore64(ctx + 24, peripheral + 2048);
    WfStore64(ctx + 32, peripheral + 3072);
    WfStore64(ctx + 52, s->block[WfCommands].logical);
    WfStore64(ctx + 60, rx->blocks[WfCompletions].logical);
    WfStore16(ctx + 68, 4);  // log2(128) - 3
    WfStore16(ctx + 70, 12); // log2(4096)
    WfStore64(ctx + 88, s->block[WfScratch].logical);
    WfStore32(ctx + 96, WF_SCRATCH_BYTES);
    s->rev = r->hardwareRevision;
    s->rf = r->rfId;
    s->owner = rx;
    s->ready = 1;
    return 1;
fail:
    WfUnstage(s, 0, 0);
    return 0;
}

// The KMDF owner keeps all DMA-visible memory private. It must never
// release the receive ring separately after publishing context addresses.
typedef struct {
    WF_STAGE stage;
    WF_RX rx;
} WF_START_MEMORY;

static inline int WfPrepareMemory(WF_START_MEMORY *m, const WF_REPORT *r,
                                 const WF_ALLOCATOR *a, WF_CPU_VIEW view,
                                 const unsigned char *image, size_t bytes)
{
    if (m->stage.count || WfRxPrepare(&m->rx, r, a, view) != WfRxOk) return 0;
    if (WfStage(&m->stage, r, &m->rx, a, view, image, bytes)) return 1;
    WfRxDiscard(&m->rx, a);
    return 0;
}

static inline int WfReleaseMemory(WF_START_MEMORY *m, int dmaStopped, int callbacksDrained)
{
    if (!callbacksDrained) return 0;
    WF_ALLOCATOR a = m->stage.allocator;
    if (!WfUnstage(&m->stage, dmaStopped, callbacksDrained)) return 0;
    WfRxDiscard(&m->rx, &a);
    return 1;
}
