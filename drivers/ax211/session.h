// The driver and the host simulator share the same power and mapping lifetime.
// The only operations are a fixed read-only window, two fixed reads and unmap.
#pragma once
#include "probe.h"

typedef struct {
    unsigned char *(*map)(unsigned long long start);
    unsigned int (*read)(unsigned char *base, unsigned int offset);
    void (*unmap)(unsigned char *base);
} WF_BUS;

typedef struct {
    unsigned char *registers;
    unsigned char config[WF_PCI_BYTES];
    WF_REPORT snapshot;
} WF_SESSION;

typedef enum { WfOk, WfBadState, WfBadResource, WfNoMapping, WfBadRead } WF_RESULT;

static inline WF_RESULT WfPrepareSession(WF_SESSION *s, const WF_BUS *bus,
    const unsigned char *config, size_t bytes, unsigned count, unsigned long long start, unsigned length)
{
    if (s->registers) return WfBadState;
    if (!WfMatchPci(config, bytes) || !WfWindowAllowed(count, start, length)) return WfBadResource;
    unsigned char *base = bus->map(start);
    if (!base) return WfNoMapping;
    s->registers = base;
    for (size_t i = 0; i < WF_PCI_BYTES; ++i) s->config[i] = config[i];
    return WfOk;
}

static inline void WfSleepSession(WF_SESSION *s)
{
    WF_REPORT empty = {0};
    s->snapshot = empty;
}

static inline WF_RESULT WfStartSession(WF_SESSION *s, const WF_BUS *bus)
{
    WfSleepSession(s);
    if (!s->registers) return WfBadState;
    unsigned int rev = bus->read(s->registers, WF_HW_REV);
    if (!WfValidRevision(rev)) return WfBadRead;
    unsigned int rfId = bus->read(s->registers, WF_HW_RF_ID);
    if (!WfReport(s->config, sizeof(s->config), rev, rfId, &s->snapshot)) return WfBadRead;
    return WfOk;
}

static inline void WfReleaseSession(WF_SESSION *s, const WF_BUS *bus)
{
    unsigned char *base = s->registers;
    WF_SESSION empty = {0};
    *s = empty;
    if (base) bus->unmap(base);
}
