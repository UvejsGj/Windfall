// KMDF-only allocation backend. The device owns the enabler.
#pragma once
#include "bootstrap.h"

typedef struct {
    WDFDMAENABLER enabler;
    unsigned alignment;
} WF_KM_POOL;

WF_ALLOCATOR WfCommonAllocator(WF_KM_POOL *pool, WF_U64 lastAddress);
unsigned char *WfCommonView(void *handle);
_IRQL_requires_(PASSIVE_LEVEL)
int WfReserveCommonBuffers(WF_BOOT *boot, const WF_LAYOUT *plan, WF_KM_POOL *pool, WF_U64 lastAddress);
