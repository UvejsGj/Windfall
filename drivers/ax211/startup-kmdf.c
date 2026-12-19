// Compiled to a static driver library only. No entry point, MMIO binding,
// user-supplied firmware path or device claim in either Windfall SYS.
#include <ntddk.h>
#include <wdf.h>
#include <bcrypt.h>
#include "startup-kmdf.h"

typedef struct {
    WF_START_MEMORY memory;
    WF_START_IO io;
    WF_IRQ irq;
    ULONGLONG started;
    BOOLEAN retired;
} WF_KM_START;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WF_KM_START, WfStartContext)

static EVT_WDF_INTERRUPT_ENABLE WfEnable;
static EVT_WDF_INTERRUPT_DISABLE WfDisable;
static EVT_WDF_INTERRUPT_ISR WfIsr;
static EVT_WDF_INTERRUPT_DPC WfDpc;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WF_VECTOR_MODE mode, PCM_PARTIAL_RESOURCE_DESCRIPTOR raw,
                         PCM_PARTIAL_RESOURCE_DESCRIPTOR translated, WDFINTERRUPT *interrupt)
{
    if (!raw || !translated || !interrupt || raw->Type != CmResourceTypeInterrupt ||
        translated->Type != CmResourceTypeInterrupt) return STATUS_NOT_SUPPORTED;
    int message = raw->Flags & CM_RESOURCE_INTERRUPT_MESSAGE;
    if (!WfVectorAllowed(mode, message, translated->Flags & CM_RESOURCE_INTERRUPT_MESSAGE,
                         message ? raw->u.MessageInterrupt.Raw.MessageCount : 0))
        return STATUS_NOT_SUPPORTED;
    WDF_INTERRUPT_CONFIG cfg;
    WDF_INTERRUPT_CONFIG_INIT(&cfg, WfIsr, WfDpc);
    cfg.InterruptRaw = raw;
    cfg.InterruptTranslated = translated;
    cfg.EvtInterruptEnable = WfEnable;
    cfg.EvtInterruptDisable = WfDisable;
    cfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WF_KM_START);
    return WdfInterruptCreate(device, &cfg, &attributes, interrupt);
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupPrepare(WDFINTERRUPT interrupt, const WF_REPORT *report,
                          WF_KM_POOL *pool, const WF_START_IO *io,
                          const unsigned char *image, size_t bytes)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (ctx->retired || ctx->memory.stage.ready || ctx->irq.state != WfCold)
        return STATUS_INVALID_DEVICE_STATE;
    if (!WfRxTarget(report) || !pool || !pool->enabler || !io || !io->read ||
        !io->write || !io->fence || !image || bytes != WF_UCODE_SIZE)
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
        WF_ALLOCATOR a = WfCommonAllocator(pool, ~0ULL);
        if (!WfPrepareMemory(&ctx->memory, report, &a, WfCommonView, copy, bytes))
            status = STATUS_DEVICE_CONFIGURATION_ERROR;
        else ctx->io = *io;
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
    if (ctx->retired || !WfLaunch(&ctx->irq, &ctx->memory.stage, &ctx->memory.rx, &ctx->io))
        return STATUS_DEVICE_NOT_READY;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS WfDisable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(device);
    WF_KM_START *ctx = WfStartContext(interrupt);
    WfFinish(&ctx->irq, WfCancelled);
    ctx->retired = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static BOOLEAN WfIsr(WDFINTERRUPT interrupt, ULONG message)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (!WfCapture(&ctx->irq, message)) return FALSE;
    // A DPC may already be queued. Pending bits remain latched.
    WdfInterruptQueueDpcForIsr(interrupt);
    return TRUE;
}

_Use_decl_annotations_
static VOID WfDpc(WDFINTERRUPT interrupt, WDFOBJECT associated)
{
    UNREFERENCED_PARAMETER(associated);
    WdfInterruptAcquireLock(interrupt);
    WF_KM_START *ctx = WfStartContext(interrupt);
    WfServiceBeforeDeadline(&ctx->irq, KeQueryInterruptTime() - ctx->started);
    WdfInterruptReleaseLock(interrupt);
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupWait(WDFINTERRUPT interrupt, WF_ALIVE *identity)
{
    if (!identity) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(identity, sizeof(*identity));
    WF_KM_START *ctx = WfStartContext(interrupt);
    LARGE_INTEGER delay;
    delay.QuadPart = -100000; // 10 ms, no spin or waiting at interrupt level
    for (;;) {
        WdfInterruptAcquireLock(interrupt);
        WF_IRQ *q = &ctx->irq;
        WfServiceBeforeDeadline(q, KeQueryInterruptTime() - ctx->started);
        WF_START_STATE state = q->state;
        if (state == WfIdentified && !ctx->retired) *identity = q->identity;
        if (ctx->retired) state = WfCancelled;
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
NTSTATUS WfStartupRelease(WDFINTERRUPT interrupt, BOOLEAN dmaStopped, BOOLEAN callbacksDrained)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (WfRunning(&ctx->irq) ||
        !WfReleaseMemory(&ctx->memory, dmaStopped, callbacksDrained)) return STATUS_DEVICE_BUSY;
    ctx->retired = TRUE;
    RtlZeroMemory(&ctx->io, sizeof(ctx->io));
    RtlZeroMemory(&ctx->irq, sizeof(ctx->irq));
    return STATUS_SUCCESS;
}
