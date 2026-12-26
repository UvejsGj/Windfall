// Compiled to a static driver library only. No entry point, MMIO binding,
// user-supplied firmware path or device claim in either Windfall SYS.
#include <ntddk.h>
#include <wdf.h>
#include <bcrypt.h>
#include "startup-kmdf.h"
#include "lifecycle.h"

typedef struct {
    WF_CYCLE cycle;
    ULONGLONG started;
    BOOLEAN retired, stopping, enabled;
} WF_KM_START;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WF_KM_START, WfStartContext)

static EVT_WDF_INTERRUPT_ENABLE WfEnable;
static EVT_WDF_INTERRUPT_DISABLE WfDisable;
static EVT_WDF_INTERRUPT_ISR WfIsr;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WDFINTERRUPT *interrupt)
{
    if (!device || !interrupt) return STATUS_INVALID_PARAMETER;
    WDF_INTERRUPT_CONFIG cfg;
    WDF_INTERRUPT_CONFIG_INIT(&cfg, WfIsr, NULL);
    cfg.EvtInterruptEnable = WfEnable;
    cfg.EvtInterruptDisable = WfDisable;
    cfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WF_KM_START);
    return WdfInterruptCreate(device, &cfg, &attributes, interrupt);
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupPrepare(WDFINTERRUPT interrupt, const WF_BOARD *board,
                          const WF_ALLOCATOR *allocator, WF_CPU_VIEW view,
                          const unsigned char *image, size_t bytes)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (ctx->retired || ctx->cycle.phase != WfUnused)
        return STATUS_INVALID_DEVICE_STATE;
    if (!board || !allocator || !view || !image || bytes != WF_UCODE_SIZE)
        return STATUS_INVALID_PARAMETER;

    // Hash and parse the same private copy. The caller must never hand
    // this path a user buffer. The copy is needed only at passive level.
    unsigned char *copy = ExAllocatePool2(POOL_FLAG_PAGED, bytes, 'iAfW');
    if (!copy) return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(copy, image, bytes);
    UCHAR digest[32];
    NTSTATUS status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, copy, (ULONG)bytes,
                                 digest, sizeof(digest));
    if (NT_SUCCESS(status)) {
        static const char digits[] = "0123456789ABCDEF";
        for (unsigned i = 0; i < sizeof(digest); ++i) {
            if (digits[digest[i] >> 4] != WF_UCODE_SHA256[2*i] ||
                digits[digest[i] & 15] != WF_UCODE_SHA256[2*i + 1]) {
                status = STATUS_INVALID_IMAGE_HASH;
                break;
            }
        }
    }
    if (NT_SUCCESS(status)) {
        WF_IMAGE info;
        if (!WfParseImage(copy, bytes, &info) || !info.resetHandshake ||
            !WfCyclePrepare(&ctx->cycle, board, allocator, view, copy, bytes))
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    RtlSecureZeroMemory(copy, bytes);
    ExFreePoolWithTag(copy, 'iAfW');
    return status;
}

// The framework holds the interrupt lock for enable, disable and ISR.
_Use_decl_annotations_
static NTSTATUS WfEnable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(device);
    WF_KM_START *ctx = WfStartContext(interrupt);
    ctx->started = KeQueryInterruptTime();
    if (ctx->retired || !WfCycleEnable(&ctx->cycle))
        return STATUS_DEVICE_NOT_READY;
    ctx->enabled = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS WfDisable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(device);
    WF_KM_START *ctx = WfStartContext(interrupt);
    ctx->enabled = FALSE;
    if (!ctx->retired) WfCycleClose(&ctx->cycle);
    ctx->retired = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static BOOLEAN WfIsr(WDFINTERRUPT interrupt, ULONG message)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    // The bounded post-enable waiter consumes pending causes. There is
    // no DPC that could acquire a disconnected interrupt's lock.
    return !ctx->retired && WfCycleInterrupt(&ctx->cycle, message) ? TRUE : FALSE;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupWait(WDFINTERRUPT interrupt, WF_ALIVE *identity, WF_REPORT *chip,
                        volatile LONG *lost)
{
    if (!identity || !chip || !lost) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(identity, sizeof(*identity));
    RtlZeroMemory(chip, sizeof(*chip));
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (!ctx->enabled) return STATUS_INVALID_DEVICE_STATE;
    LARGE_INTEGER delay;
    delay.QuadPart = -100000; // 10 ms, no spin or waiting at interrupt level
    WdfInterruptAcquireLock(interrupt);
    int joined = !ctx->retired && WfCycleJoin(&ctx->cycle);
    WdfInterruptReleaseLock(interrupt);
    if (!joined) return STATUS_INVALID_DEVICE_STATE;
    for (;;) {
        WdfInterruptAcquireLock(interrupt);
        if (InterlockedCompareExchange(lost, 0, 0)) WfCycleClose(&ctx->cycle);
        WF_START_STATE state = WfCyclePoll(&ctx->cycle, KeQueryInterruptTime() - ctx->started, identity);
        // Take both observations from the same D0 cycle, under the IRQ lock.
        if (state == WfIdentified) *chip = ctx->cycle.power.identity;
        WdfInterruptReleaseLock(interrupt);
        if (state == WfIdentified) return STATUS_SUCCESS;
        if (state == WfExpired) return STATUS_IO_TIMEOUT;
        if (state == WfRemoved) return STATUS_DEVICE_REMOVED;
        if (state == WfCancelled) return STATUS_CANCELLED;
        if (state != WfStarting && state != WfPosted) return STATUS_DEVICE_NOT_READY;
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupRelease(WDFINTERRUPT interrupt)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (!ctx->enabled) return STATUS_INVALID_DEVICE_STATE;
    LARGE_INTEGER delay;
    delay.QuadPart = -10000; // 1 ms
    for (unsigned i = 0; i <= 100; ++i) {
        WdfInterruptAcquireLock(interrupt);
        if (ctx->stopping) {
            WdfInterruptReleaseLock(interrupt);
            return STATUS_DEVICE_BUSY;
        }
        if (!ctx->retired) WfCycleClose(&ctx->cycle);
        ctx->retired = TRUE;
        int ready = WfCycleTakeStop(&ctx->cycle);
        int expired = i == 100 && WfCycleAbandon(&ctx->cycle);
        if (ready || expired) ctx->stopping = TRUE;
        WdfInterruptReleaseLock(interrupt);
        // No wait, PCI operation, memory release or power transition under
        // the interrupt lock. A late ISR sees retired and never uses cycle.
        if (ready) {
            // Only the pre-disable work is complete. A pending recovery
            // must still succeed in D0Exit before release or reuse.
            return WfCycleShutdown(&ctx->cycle) || ctx->cycle.phase == WfResetPending ?
                   STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
        }
        if (expired) return WfCycleRevoke(&ctx->cycle) ? STATUS_IO_TIMEOUT : STATUS_DEVICE_HARDWARE_ERROR;
        if (i < 100) KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    return STATUS_DEVICE_BUSY;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupOffline(WDFINTERRUPT interrupt, int powered)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    ctx->retired = TRUE;
    if (!WfOfflineCycle(&ctx->cycle, powered)) return STATUS_DEVICE_HARDWARE_ERROR;
    RtlSecureZeroMemory(ctx, sizeof(*ctx));
    return STATUS_SUCCESS;
}
