// No entry point or user interface. A translated domain contains only the
// backend's private, zeroed pages. The command register stays Windows-owned.
#pragma once
#include "cycle.h"

#define WF_DMA_SLOTS 74u
#define WF_DMA_BASE 0x10000000ULL
#define WF_DMA_STEP 0x40000u
#define WF_DEVICE_READ 1u
#define WF_DEVICE_WRITE 2u

static inline WF_U64 WfDmaAddress(unsigned slot)
{
    return WF_DMA_BASE + slot * WF_DMA_STEP;
}

static inline unsigned WfDmaSpan(unsigned bytes)
{
    if (!bytes || bytes > WF_RX_MAX_BLOCK) return 0;
    return (bytes + WF_RX_PAGE - 1u) & ~(WF_RX_PAGE - 1u);
}

typedef struct {
    void *ctx;
    int (*map)(void *, unsigned slot, const WF_BLOCK *, unsigned permissions);
    int (*unmap)(void *, unsigned slot);
    int (*flush)(void *);
    unsigned mapped, dirty, consumed, revoked;
} WF_REMAP;

static inline int WfGrantPages(WF_REMAP *d, const WF_START_MEMORY *m)
{
    if (!m || !d || d->consumed || d->revoked || d->mapped || d->dirty ||
        !d->map || !d->unmap || !d->flush ||
        !m->stage.ready || m->stage.published || m->stage.owner != &m->rx ||
        m->rx.count != WfRxBlockCount || m->rx.prepared != WF_RX_SEED ||
        m->stage.count != WF_DMA_SLOTS - WfRxBlockCount) return 0;
    d->consumed = 1;
    for (unsigned i = 0; i < WF_DMA_SLOTS; ++i) {
        const WF_BLOCK *b = i < WfRxBlockCount ? &m->rx.blocks[i] :
                            &m->stage.block[i - WfRxBlockCount];
        if (!b->handle || b->logical != WfDmaAddress(i) || !WfDmaSpan(b->size)) return 0;
        // Only the completion ring, indices and receive slabs are writable.
        unsigned permissions = WF_DEVICE_READ;
        if (i >= WfCompletions && i < WfRxBlockCount) permissions |= WF_DEVICE_WRITE;
        if (!d->map(d->ctx, i, b, permissions)) return 0;
        ++d->mapped;
        d->dirty = 1;
    }
    if (!d->flush(d->ctx)) return 0;
    d->dirty = 0;
    return 1;
}

// Even after a failure, remove every other mapping and flush translations.
// A failed unmap is terminal. Only a flush after complete unmapping
// may be repeated once. Never unmap an address twice.
static inline int WfRevokePages(WF_REMAP *d)
{
    if (!d || !d->unmap || !d->flush || d->mapped > WF_DMA_SLOTS) return 0;
    if (d->revoked) return !d->dirty && !d->mapped;
    d->revoked = 1;
    unsigned failed = 0;
    for (unsigned i = d->mapped; i; --i)
        if (!d->unmap(d->ctx, i - 1)) failed = 1;
    if (!d->flush(d->ctx) && (failed || !d->flush(d->ctx))) failed = 1;
    d->dirty = failed;
    if (!failed) d->mapped = 0;
    return !failed;
}

enum {
    WfPrphWriteAddress = 0x444, WfPrphReadAddress = 0x448,
    WfPrphWriteData = 0x44c, WfPrphReadData = 0x450,
    WfResetDone = 4, WfMacRequest = 8
};
// Pre-BZ 32-bit peripheral transactions. The UMAC doorbell includes
// the So/GF UMAC offset. RFH addresses do not use that offset.
#define WF_RESET_BELL 0x03d05c04u
#define WF_RX_CONFIG  0x03a07880u
#define WF_RX_STATUS  0x03a07824u

typedef struct {
    void *ctx;
    int (*read)(void *, unsigned, unsigned *);
    int (*write)(void *, unsigned, unsigned);
    void (*waitUs)(unsigned);
    unsigned lost, requested, acknowledged, disabled, timedOut;
} WF_SHUTDOWN;

static inline int WfStopRead(WF_SHUTDOWN *s, unsigned reg, unsigned *v)
{
    if (s->lost || !s->read(s->ctx, reg, v) || *v == ~0u ||
        (*v & ~15u) == 0xa5a5a5a0u || (*v & ~15u) == 0x5a5a5a50u) {
        s->lost = 1;
        return 0;
    }
    return 1;
}

static inline int WfStopWrite(WF_SHUTDOWN *s, unsigned reg, unsigned v)
{
    if (s->lost || !s->write(s->ctx, reg, v)) {
        s->lost = 1;
        return 0;
    }
    return 1;
}

static inline int WfStopOwner(WF_SHUTDOWN *s)
{
    unsigned v;
    if (!WfStopRead(s, WfInterfaceCsr, &v) ||
        (v & (WF_HOST_OWN | WF_FOREIGN)) != WF_HOST_OWN) {
        s->lost = 1;
        return 0;
    }
    return 1;
}

static inline int WfDropMac(WF_SHUTDOWN *s)
{
    unsigned v;
    return WfStopOwner(s) && WfStopRead(s, WfPowerCsr, &v) &&
           WfStopWrite(s, WfPowerCsr, v & ~WfMacRequest);
}

static inline int WfTakeMac(WF_SHUTDOWN *s)
{
    unsigned v;
    if (!WfStopOwner(s) || !WfStopRead(s, WfPowerCsr, &v) ||
        !(v & WF_INIT_DONE) || (v & WfMacRequest) ||
        !WfStopWrite(s, WfPowerCsr, v | WfMacRequest)) return 0;
    s->waitUs(2);
    for (unsigned i = 0; i <= 15; ++i) {
        if (!WfStopRead(s, WfPowerCsr, &v)) return 0;
        if ((v & 0x1du) == (WF_CLOCK_READY | WF_INIT_DONE | WfMacRequest))
            return WfStopOwner(s);
        if (i < 15) s->waitUs(1000);
    }
    WfDropMac(s);
    return 0;
}

static inline int WfStopQuiet(WF_SHUTDOWN *s)
{
    unsigned cause, mask;
    return WfStopRead(s, WfInterruptMask, &mask) && !mask &&
           WfStopRead(s, WfCause, &cause) && !(cause & (WfResetDone | WF_CAUSE_FATAL));
}

// Called once at passive level after ISR admission is closed. Poll the
// masked legacy cause register. Never consume an old acknowledgement or
// clear unrelated causes. No retry of the firmware doorbell.
static inline int WfFirmwareStop(WF_SHUTDOWN *s)
{
    unsigned cause;
    if (!s || !s->read || !s->write || !s->waitUs || s->requested || s->lost ||
        !WfStopQuiet(s) || !WfTakeMac(s)) return 0;
    // Acquiring the clock may have taken several milliseconds.
    if (!WfStopQuiet(s)) {
        if (!s->lost) WfDropMac(s);
        return 0;
    }
    s->requested = 1;
    if (!WfStopWrite(s, WfPrphWriteAddress, WF_RESET_BELL) ||
        !WfStopWrite(s, WfPrphWriteData, 3) || !WfDropMac(s)) return 0;
    for (unsigned i = 0; i <= 200; ++i) {
        if (!WfStopOwner(s) || !WfStopRead(s, WfCause, &cause) || (cause & WF_CAUSE_FATAL))
            return 0;
        if (cause & WfResetDone) {
            if (!WfStopWrite(s, WfCause, WfResetDone) || !WfStopQuiet(s)) return 0;
            s->acknowledged = 1;
            break;
        }
        if (i < 200) s->waitUs(1000);
    }
    if (!s->acknowledged) {
        s->timedOut = 1;
        return 0;
    }
    if (!WfTakeMac(s) ||
        !WfStopWrite(s, WfPrphWriteAddress, WF_RX_CONFIG) ||
        !WfStopWrite(s, WfPrphWriteData, 0) || !WfDropMac(s)) return 0;
    s->disabled = 1;
    return 1;
}

static inline int WfFirmwareStatus(WF_SHUTDOWN *s, unsigned *cfg, unsigned *status)
{
    unsigned config, state;
    if (!s || !cfg || !status || !s->disabled || !WfTakeMac(s) ||
        !WfStopWrite(s, WfPrphReadAddress, WF_RX_CONFIG) ||
        !WfStopRead(s, WfPrphReadData, &config) ||
        !WfStopWrite(s, WfPrphReadAddress, WF_RX_STATUS) ||
        !WfStopRead(s, WfPrphReadData, &state) || !WfDropMac(s) || !WfStopQuiet(s)) return 0;
    *cfg = config;
    *status = state;
    return 1;
}
