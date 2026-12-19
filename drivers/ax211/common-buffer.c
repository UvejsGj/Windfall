// Linked only into the separate receive build. No device programming.
#include <ntddk.h>
#include <wdf.h>
#include "common-buffer.h"

unsigned char *WfCommonView(void *handle)
{
    return WdfCommonBufferGetAlignedVirtualAddress((WDFCOMMONBUFFER)handle);
}

_IRQL_requires_(PASSIVE_LEVEL)
static int AllocateCommon(void *context, unsigned bytes, WF_BLOCK *out)
{
    WF_KM_POOL *pool = context;
    WDF_COMMON_BUFFER_CONFIG config;
    WDFCOMMONBUFFER buffer;
    WDF_COMMON_BUFFER_CONFIG_INIT(&config, pool->alignment - 1u);
    NTSTATUS status = WdfCommonBufferCreateWithConfig(pool->enabler, bytes,
        &config, WDF_NO_OBJECT_ATTRIBUTES, &buffer);
    if (!NT_SUCCESS(status)) return 0;

    void *memory = WdfCommonBufferGetAlignedVirtualAddress(buffer);
    if (!memory || WdfCommonBufferGetLength(buffer) != bytes) {
        WdfObjectDelete(buffer);
        return 0;
    }
    RtlZeroMemory(memory, bytes);
    out->handle = buffer;
    out->logical = (WF_U64)WdfCommonBufferGetAlignedLogicalAddress(buffer).QuadPart;
    out->size = bytes;
    return 1;
}

_IRQL_requires_(PASSIVE_LEVEL)
static void ReleaseCommon(void *context, void *handle)
{
    UNREFERENCED_PARAMETER(context);
    WDFCOMMONBUFFER buffer = (WDFCOMMONBUFFER)handle;
    RtlSecureZeroMemory(WdfCommonBufferGetAlignedVirtualAddress(buffer), WdfCommonBufferGetLength(buffer));
    WdfObjectDelete(buffer);
}

WF_ALLOCATOR WfCommonAllocator(WF_KM_POOL *pool, WF_U64 lastAddress)
{
    WF_ALLOCATOR ops = {pool, AllocateCommon, ReleaseCommon, lastAddress, pool->alignment};
    return ops;
}

// The caller owns the pool and boot context for the entire session.
_IRQL_requires_(PASSIVE_LEVEL)
int WfReserveCommonBuffers(WF_BOOT *boot, const WF_LAYOUT *plan, WF_KM_POOL *pool, WF_U64 lastAddress)
{
    if (!pool || !pool->enabler || !lastAddress) return 0;
    WF_ALLOCATOR ops = WfCommonAllocator(pool, lastAddress);
    return WfReserve(boot, plan, &ops);
}
