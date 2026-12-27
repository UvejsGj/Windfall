// Single-owner SO/GF startup transport. Runs synchronously at PASSIVE_LEVEL
// after ALIVE, with interrupts masked. No runtime queue or user interface.
#pragma once
#include "physical.h"
#include "lifecycle-kmdf.h"

enum { WfCommandPointer = 0x460, WfPnvmBellBit = 1u << 20, WfBootCommands = 4 };
C_ASSERT(WF_RX_COPY_BYTES == WF_RX_PAGE);
C_ASSERT(WF_SCRATCH_ALLOC <= WF_RX_MAX_BLOCK && WF_COMMAND_ALLOC <= WF_RX_MAX_BLOCK);
C_ASSERT(WfBootCommands * 128u <= WF_COMMAND_ALLOC - WF_COMMAND_BYTES);
enum { WfPortIdle, WfPortWaiting, WfPortCalibrated, WfPortChecking, WfPortDone, WfPortFailed };

typedef struct {
    const WF_START_MEMORY *memory;
    WF_CPU_VIEW view;
    WF_SHUTDOWN *mac;
    void *ctx;
    WF_U64 (*clock)(void *);
    int (*mapped)(void *);
    void (*fence)(void *);
    void (*pause)(void *);
    int (*write)(void *, unsigned, unsigned);
} WF_RADIO_PORT;

typedef struct WF_TRANSPORT {
    WF_RADIO_PORT io;
    WF_PNVM_ID request, sequence;
    WF_U64 deadline, sample;
    unsigned phase, consumed, observed, producer, polls;
    unsigned char used[WF_RX_SEED];
    WF_RADIO_PAGE page; // private nonpaged copy, never on the kernel stack
} WF_TRANSPORT;

static inline int WfPortFail(WF_TRANSPORT *t)
{
    t->phase = WfPortFailed;
    memset(&t->page, 0, sizeof(t->page));
    return 0;
}

static inline int WfPortReady(WF_TRANSPORT *t)
{
    WF_RADIO_PORT *p = &t->io;
    if (t->phase == WfPortFailed || !p->mapped(p->ctx) ||
        p->mac->lost || p->mac->requested || !WfStopOwner(p->mac) ||
        !WfStopQuiet(p->mac)) return 0;
    WF_U64 now = p->clock(p->ctx);
    if (now < t->sample || now >= t->deadline) return 0;
    t->sample = now;
    return 1;
}

// Separate from power and reset. The counter is advanced before each
// irreversible write, including a write whose final status is uncertain.
static inline int WfPortAllowsWrite(const WF_TRANSPORT *t, unsigned reg, unsigned value)
{
    if (reg == WfPrphWriteAddress)
        return value == WF_RESET_BELL && t->phase == WfPortWaiting && !t->producer;
    if (reg == WfPrphWriteData)
        return value == WfPnvmBellBit && t->phase == WfPortWaiting && t->producer == 1;
    return reg == WfCommandPointer && value && value <= WfBootCommands &&
           t->phase == WfPortChecking && t->producer == value + 1u;
}

// ALIVE consumed slot zero. This boot never replenishes the seeded prefix,
// so neither a wrap nor a producer beyond the original 128 tags is legal.
static inline int WfPortObserve(WF_TRANSPORT *t)
{
    const WF_RX *rx = &t->io.memory->rx;
    if (!WfPortReady(t)) return 0;
    unsigned head = *(const volatile unsigned short *)rx->cpu[WfHeads];
    t->io.fence(t->io.ctx);
    if (head < t->observed || head > WF_RX_SEED) return 0;
    t->observed = head;
    return 1;
}

// Recheck the empty queue *after* clock acquisition, immediately before the
// one-way write. No retry, including a failure to drop MAC access afterward.
static inline int WfPortPublish(WF_TRANSPORT *t, unsigned producer)
{
    WF_RADIO_PORT *p = &t->io;
    if (producer > WfBootCommands || producer != t->producer ||
        !WfPortReady(t) || !WfTakeMac(p->mac)) return 0;
    p->fence(p->ctx);
    int ok = producer || p->write(p->ctx, WfPrphWriteAddress, WF_RESET_BELL);
    if (ok) ok = WfPortObserve(t) && t->observed == t->consumed;
    if (ok) {
        ++t->producer;
        ok = producer ? p->write(p->ctx, WfCommandPointer, producer) :
                        p->write(p->ctx, WfPrphWriteData, WfPnvmBellBit);
    }
    if (!p->mac->lost && p->mapped(p->ctx) && !WfDropMac(p->mac)) return 0;
    return ok && WfPortReady(t);
}

static inline int WfPortBuffer(const WF_BLOCK *b, unsigned index, unsigned bytes)
{
    return b->handle && b->size == bytes && b->logical == WfDmaAddress(index);
}

// The owner already checked the two SHA-256 pins, fragmented-image bit,
// hardware revision and ALIVE SKU. The PNVM request has no wire cookie.
// Allow exactly one issue in this fresh DMA domain, with no backlog.
static inline int WfPortIssue(WF_TRANSPORT *t, WF_PNVM_ID request, WF_U64 deadline,
    const unsigned char *data, WF_PROFILE_COPY layout, WF_PNVM_ID *fence)
{
    WF_RADIO_PORT *p = &t->io;
    if (fence) *fence = ~0ULL;
    if (t->phase != WfPortIdle || !request || !deadline || !data || !fence ||
        !layout.firstBytes || layout.firstBytes > WF_FRAGMENT_BYTES ||
        layout.totalBytes <= layout.firstBytes || layout.totalBytes > WF_PNVM_SIZE ||
        layout.totalBytes - layout.firstBytes > WF_FRAGMENT_BYTES ||
        !p->memory || !p->view || !p->mac || !p->mac->read || !p->mac->write ||
        !p->mac->waitUs || !p->clock || !p->mapped ||
        !p->fence || !p->pause || !p->write) return WfPortFail(t);
    t->deadline = deadline;
    t->phase = WfPortWaiting;
    if (!WfPortReady(t)) return WfPortFail(t);
    const WF_RX *rx = &p->memory->rx;
    const WF_STAGE *s = &p->memory->stage;
    if (!s->published || !s->ready || s->owner != rx ||
        s->count != WF_DMA_SLOTS - WfRxBlockCount || rx->count != WfRxBlockCount ||
        rx->prepared != WF_RX_SEED || !rx->aliveSeen || rx->aliveSeen > WF_RX_SEED ||
        !WfPortBuffer(&s->block[WfScratch], WfRxBlockCount + WfScratch, WF_SCRATCH_ALLOC) ||
        !WfPortBuffer(&s->block[WfCommands], WfRxBlockCount + WfCommands, WF_COMMAND_ALLOC))
        return WfPortFail(t);
    for (unsigned i = 0; i < WfRxBlockCount; ++i)
        if (!WfPortBuffer(&rx->blocks[i], i, WfRxBytes(i)) || !rx->cpu[i] ||
            ((size_t)rx->cpu[i] & 7u) || p->view(rx->blocks[i].handle) != rx->cpu[i])
            return WfPortFail(t);
    t->observed = t->consumed = 1;
    const volatile WF_RX_CD *cd = (const volatile WF_RX_CD *)rx->cpu[WfCompletions];
    if (!WfPortObserve(t) || t->observed != 1 || cd->flags || cd->id != rx->aliveSeen)
        return WfPortFail(t);
    t->used[rx->aliveSeen - 1u] = 1;
    const WF_BLOCK *b = &s->block[WfScratch];
    unsigned char *scratch = p->view(b->handle);
    if (!scratch || WfDword(scratch+16) || WfDword(scratch+20) || WfDword(scratch+24))
        return WfPortFail(t);
    unsigned char *table = scratch + WF_RX_PAGE;
    unsigned char *payload = table + WF_RX_PAGE;
    WF_U64 address = b->logical + 2u * WF_RX_PAGE;
    memset(table, 0, WF_SCRATCH_ALLOC - WF_RX_PAGE);
    memcpy(payload, data, layout.firstBytes);
    memcpy(payload + WF_FRAGMENT_BYTES, data + layout.firstBytes,
           layout.totalBytes - layout.firstBytes);
    WfStore64(table, address);
    WfStore64(table + 8, address + WF_FRAGMENT_BYTES);
    WfStore64(scratch + 16, b->logical + WF_RX_PAGE);
    WfStore32(scratch + 24, layout.totalBytes);
    t->request = request;
    if (!WfPortPublish(t, 0)) return WfPortFail(t);
    *fence = 0; // local contiguous sequence begins after ALIVE
    return 1;
}

// Freeze and validate the entire page, including any coalesced suffix.
// A zero marker is accepted only in the untouched tail of a fresh page.
static inline int WfPortSplit(WF_RADIO_PAGE *p)
{
    unsigned offset = 0;
    while (offset < WF_RX_COPY_BYTES) {
        const unsigned char *r = p->data + offset;
        unsigned word = WfDword(r);
        if (word == 0x55550000u) break;
        if (!word) {
            for (unsigned j = offset; j < WF_RX_COPY_BYTES; ++j)
                if (p->data[j]) return 0;
            break;
        }
        unsigned bytes = 4u + (word & 0x3fffu);
        if (bytes > WF_RX_COPY_BYTES - offset || !WfFwRecord(r, bytes) ||
            p->count == WF_PAGE_RECORDS || (!r[5] && (r[4] == 1 || r[4] == 2))) return 0;
        ++p->count;
        p->bytes = offset + bytes;
        offset = WfStreamAlign(p->bytes);
    }
    return p->count != 0;
}

static inline int WfPortPage(WF_TRANSPORT *t)
{
    WF_RADIO_PORT *p = &t->io;
    const WF_RX *rx = &p->memory->rx;
    for (;;) {
        if (t->consumed >= WF_RX_SEED || !WfPortObserve(t)) return 0;
        if (t->observed > t->consumed) break;
        if (t->polls >= 2000u) return 0;
        ++t->polls;
        p->pause(p->ctx);
    }
    const volatile WF_RX_CD *cd =
        (const volatile WF_RX_CD *)rx->cpu[WfCompletions] + t->consumed;
    unsigned tag = cd->id;
    if (cd->flags || !tag || tag > WF_RX_SEED || t->used[tag - 1u]) return 0;
    unsigned index = tag - 1u;
    const unsigned char *src = rx->cpu[WfSlab0 + index / WF_RX_SLAB_PAGES] +
                               (index % WF_RX_SLAB_PAGES) * WF_RX_PAGE;
    WF_RADIO_PAGE *page = &t->page;
    memset(page, 0, sizeof(*page));
    p->fence(p->ctx);
    memcpy(page->data, src, WF_RX_PAGE);
    p->fence(p->ctx);
    if (cd->flags || cd->id != tag || !WfPortSplit(page) || !WfPortObserve(t)) return 0;
    t->used[index] = 1;
    ++t->consumed;
    page->first = t->sequence + 1;
    t->sequence += page->count; // at most 127 * 64, no wrap
    return 1;
}

static inline int WfPortRead(WF_TRANSPORT *t, WF_U64 deadline, WF_RADIO_PAGE *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (!out || t->phase != WfPortWaiting || deadline != t->deadline ||
        !WfPortPage(t)) return WfPortFail(t);
    WF_RADIO_PAGE *page = &t->page;
    unsigned offset = 0;
    for (unsigned i = 0; i < page->count; ++i) {
        const unsigned char *r = page->data + offset;
        unsigned n = (WfDword(r) & 0x3fffu) + 4u;
        if (!(r[7] & 0x80u) || (!r[5] && r[4] == 4)) return WfPortFail(t);
        if (r[4] == 0xfe && r[5] == 12) {
            unsigned status;
            if (t->phase != WfPortWaiting || !WfDecodePnvmStatus(r, n, 1, &status) || status)
                return WfPortFail(t);
            page->owner[i] = t->request;
            t->phase = WfPortCalibrated;
        }
        offset = WfStreamAlign(offset + n);
    }
    *out = *page;
    return 1;
}

// Wide command headers, queue zero. All four descriptors and their data
// remain mapped and immutable until shutdown. No caller-defined opcodes.
static const unsigned char wfBootIds[WfBootCommands][2] = {
    {3, 2}, {0, 12}, {2, 12}, {0xc8, 1}
};

static inline int WfPortCommand(WF_TRANSPORT *t, unsigned slot)
{
    if (slot >= WfBootCommands || t->phase != WfPortChecking ||
        t->producer != slot + 1u || !WfPortReady(t)) return 0;
    const WF_BLOCK *b = &t->io.memory->stage.block[WfCommands];
    unsigned char *ring = t->io.view(b->handle);
    if (!ring) return 0;
    unsigned offset = WF_COMMAND_BYTES + slot * 128u;
    unsigned char *cmd = ring + offset, *tfd = ring + slot * 256u;
    unsigned bytes = slot == 3 ? 28u : 4u;
    memset(cmd, 0, 128);
    memset(tfd, 0, 256);
    cmd[0] = wfBootIds[slot][0];
    cmd[1] = wfBootIds[slot][1];
    cmd[2] = (unsigned char)slot;
    WfStore16(cmd + 4, bytes);
    if (!slot) WfStore32(cmd + 8, 2); // INIT_EXTENDED_CFG: NVM only
    if (slot == 3) {
        cmd[8] = cmd[9] = 'Z';
        cmd[10] = 0x10; // GET_CURRENT, no requested country change
    }
    // First transfer buffer holds up to 20 bytes. The final 16 bytes
    // of the MCC query are reserved zeros at the next cache line.
    WfStore16(tfd, slot == 3 ? 2u : 1u);
    WfStore16(tfd + 2, slot == 3 ? 20u : 12u);
    WfStore64(tfd + 4, b->logical + offset);
    if (slot == 3) {
        WfStore16(tfd + 12, 16);
        WfStore64(tfd + 14, b->logical + offset + 64u);
    }
    return WfPortPublish(t, slot + 1u);
}

static inline int WfPortResponses(WF_TRANSPORT *t, unsigned slot, WF_RADIO_CHANNEL *c)
{
    // INIT_COMPLETE can arrive on either side of the NVM_ACCESS_COMPLETE
    // response. Wait for both. Do not carry a future reply across commands.
    int reply = 0, init = 0;
    for (unsigned pages = 0; pages < 8; ++pages) {
        if (!WfPortPage(t)) return 0;
        unsigned offset = 0;
        for (unsigned i = 0; i < t->page.count; ++i) {
            const unsigned char *r = t->page.data + offset;
            unsigned n = (WfDword(r) & 0x3fffu) + 4u;
            offset = WfStreamAlign(offset + n);
            if (r[4] == 0xfe && r[5] == 12) return 0;
            if (r[7] & 0x80u) {
                if (WfInvalidatesRadio(r)) return 0;
                if (r[4] == 4 && !r[5]) {
                    if (slot != 1 || init || n != WF_FW_PREFIX) return 0;
                    init = 1;
                }
                continue;
            }
            if (reply || r[6] != slot || r[7] || r[4] != wfBootIds[slot][0] ||
                r[5] != wfBootIds[slot][1]) return 0;
            reply = 1;
            n -= WF_FW_PREFIX;
            if (slot < 2) {
                if (n && (n != 4 || WfDword(r + WF_FW_PREFIX))) return 0;
            } else if (slot == 2) {
                if (n != sizeof(c->nvm)) return 0;
                memcpy(c->nvm, r + WF_FW_PREFIX, n);
                c->nvmBytes = n;
            } else {
                if (n < WF_MCC_HEADER || n > sizeof(c->mcc)) return 0;
                memcpy(c->mcc, r + WF_FW_PREFIX, n);
                c->mccBytes = n;
            }
        }
        if (reply && (slot != 1 || init)) return 1;
    }
    return 0;
}

static inline int WfPortChannels(WF_TRANSPORT *t, WF_PNVM_ID request,
    WF_U64 deadline, WF_RADIO_CHANNEL *out)
{
    if (!out) return WfPortFail(t);
    memset(out, 0, sizeof(*out));
    if (t->phase != WfPortCalibrated || request != t->request || deadline != t->deadline)
        return WfPortFail(t);
    t->phase = WfPortChecking;
    for (unsigned slot = 0; slot < WfBootCommands; ++slot) {
        if (!WfPortCommand(t, slot) || !WfPortResponses(t, slot, out)) goto fail;
    }
    WF_CHANNEL_REPORT report;
    if (!WfPortObserve(t) || t->observed != t->consumed ||
        !WfInspectChannel6(out->nvm, out->nvmBytes, out->mcc, out->mccBytes, &report) ||
        WfChannelWarnings(&report)) goto fail;
    out->owner = request;
    t->phase = WfPortDone;
    memset(&t->page, 0, sizeof(t->page));
    return 1;
fail:
    memset(out, 0, sizeof(*out));
    return WfPortFail(t);
}
