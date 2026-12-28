// KMDF interrupt registration, synchronized receive operations and
// callbacks. The host harness replaces WDF services only in this unit.
#pragma once
#include "startup-kmdf.h"
#include "vector-kmdf.h"
#include "msix-route.h"

typedef struct {
    WF_CYCLE cycle;
    ULONGLONG started;
    BOOLEAN retired, stopping, enabled;
    WF_RX_RUNTIME runtime;
    WF_MSIX_CSR *csr;
    unsigned connected;
    // Everything from wake onwards persists across D0 cycles.
    WF_RX_WAKE wake;
    WDFINTERRUPT primary, handles[WfLabVectors];
    unsigned index;
} WF_KM_START;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(WF_KM_START, WfStartContext)

static EVT_WDF_INTERRUPT_ENABLE WfEnable;
static EVT_WDF_INTERRUPT_DISABLE WfDisable;
static EVT_WDF_INTERRUPT_ISR WfIsr;
static EVT_WDF_INTERRUPT_WORKITEM ReceiveWork;

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupCreate(WDFDEVICE device, WDFINTERRUPT *interrupt, WF_RX_WAKE wake)
{
    if (!device || !interrupt || !wake) return STATUS_INVALID_PARAMETER;
    *interrupt = NULL;
    WDF_OBJECT_ATTRIBUTES lockAttributes;
    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
    lockAttributes.ParentObject = device;
    WDFSPINLOCK lock;
    NTSTATUS status = WdfSpinLockCreate(&lockAttributes, &lock);
    if (!NT_SUCCESS(status)) return status;
    WDF_INTERRUPT_CONFIG cfg;
    WDF_INTERRUPT_CONFIG_INIT(&cfg, WfIsr, NULL);
    cfg.SpinLock = lock;
    cfg.EvtInterruptEnable = WfEnable;
    cfg.EvtInterruptDisable = WfDisable;
    cfg.EvtInterruptWorkItem = ReceiveWork;
    cfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WF_KM_START);
    WDFINTERRUPT handles[WfLabVectors] = {0};
    for (unsigned i = 0; i < WfLabVectors; ++i) {
        status = WdfInterruptCreate(device, &cfg, &attributes, &handles[i]);
        if (!NT_SUCCESS(status)) return status; // framework owns partial objects
        WF_KM_START *slot = WfStartContext(handles[i]);
        slot->wake = wake;
        slot->primary = handles[0];
        slot->index = i;
        WfStartContext(handles[0])->handles[i] = handles[i];
    }
    *interrupt = handles[0];
    return STATUS_SUCCESS;
}

// Called at passive level before power-up or a DMA grant. A common DIRQL
// and a common lock serialize the three ISRs and all passive transitions.
_IRQL_requires_(PASSIVE_LEVEL)
static int WfMessageInfo(WF_KM_START *root, const WF_VECTOR_SET *v)
{
    for (unsigned i = 0; i < WfLabVectors; ++i) {
        WDF_INTERRUPT_INFO info;
        if (!root->handles[i] || WfStartContext(root->handles[i])->index != i ||
            WfStartContext(root->handles[i])->primary != root->primary) return 0;
        WDF_INTERRUPT_INFO_INIT(&info);
        WdfInterruptGetInfo(root->handles[i], &info);
        const WF_MESSAGE_SLOT *slot = &v->slots[i];
        if (!info.MessageSignaled || info.MessageNumber != i ||
            info.Vector != slot->vector || info.Irql <= DISPATCH_LEVEL ||
            info.Irql != slot->level || info.Irql != v->slots[0].level ||
            info.Group != slot->group || info.TargetProcessorSet != slot->affinity)
            return 0;
    }
    return 1;
}

_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS WfStartupAssign(WDFINTERRUPT primary, const WF_VECTOR_SET *v, WF_MSIX_CSR *csr)
{
    if (!primary || !v || !csr || !WfMxAperture(v) ||
        !WfMxPresent(csr) || csr->ready || csr->phase != WfMxCold) return STATUS_INVALID_PARAMETER;
    WF_KM_START *root = WfStartContext(primary);
    if (root->primary != primary || root->csr || root->connected || root->enabled ||
        root->retired || root->cycle.phase != WfUnused) return STATUS_INVALID_DEVICE_STATE;
    if (!WfMessageInfo(root, v)) return STATUS_DEVICE_CONFIGURATION_ERROR;
    root->csr = csr;
    return STATUS_SUCCESS;
}

// D0 entry only. Never query WDF for the resource assignment in the ISR
// or enable callback, where the shared interrupt lock is already held.
_IRQL_requires_(PASSIVE_LEVEL)
int WfStartupBinding(WDFINTERRUPT primary, const WF_VECTOR_SET *v, WF_MSIX_CSR *csr)
{
    if (!primary || !v || !WfMxAperture(v) || !WfMxPresent(csr) || csr->ready) return 0;
    WF_KM_START *root = WfStartContext(primary);
    return root->primary == primary && root->csr == csr && !root->connected &&
           !root->enabled && !root->retired && root->cycle.phase == WfUnused &&
           WfMessageInfo(root, v);
}

// The framework holds the interrupt lock for enable, disable and ISR.
_Use_decl_annotations_
static NTSTATUS WfEnable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(device);
    WF_KM_START *slot = WfStartContext(interrupt);
    WF_KM_START *ctx = WfStartContext(slot->primary);
    unsigned bit = 1u << slot->index;
    if (ctx->retired || (ctx->connected & bit) || (!ctx->csr && slot->index))
        return STATUS_INVALID_DEVICE_STATE;
    ctx->connected |= bit;
    if (ctx->csr) {
        if (ctx->connected != 7u) return STATUS_SUCCESS;
        if (!ctx->csr->ready || !WfMxLaunchable(ctx->csr)) {
            ctx->retired = TRUE;
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    ctx->started = KeQueryInterruptTime();
    if (!WfCycleEnable(&ctx->cycle)) {
        ctx->retired = TRUE;
        if (ctx->csr && ctx->cycle.irq.state != WfRemoved) WfMxMask(ctx->csr, 0);
        return STATUS_DEVICE_NOT_READY;
    }
    ctx->enabled = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS WfDisable(WDFINTERRUPT interrupt, WDFDEVICE device)
{
    UNREFERENCED_PARAMETER(device);
    WF_KM_START *slot = WfStartContext(interrupt);
    WF_KM_START *ctx = WfStartContext(slot->primary);
    ctx->connected &= ~(1u << slot->index);
    if (!ctx->enabled) {
        // Partial connection cannot be completed by a late enable callback.
        ctx->retired = TRUE;
        return STATUS_SUCCESS;
    }
    ctx->enabled = FALSE;
    WfRxDisarm(&ctx->runtime, &ctx->cycle.irq);
    if (!ctx->retired) WfCycleClose(&ctx->cycle);
    ctx->retired = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static BOOLEAN WfIsr(WDFINTERRUPT interrupt, ULONG message)
{
    WF_KM_START *slot = WfStartContext(interrupt);
    WF_KM_START *ctx = WfStartContext(slot->primary);
    if (!ctx->enabled || ctx->retired || message != slot->index ||
        (ctx->csr ? ctx->connected != 7u : slot->index != 0)) return FALSE;
    int runtime = ctx->runtime.active;
    int owned = runtime ? WfRxCapture(&ctx->runtime, &ctx->cycle.irq, 0) :
                          WfCycleInterrupt(&ctx->cycle, 0);
    if (ctx->csr) {
        // One vector may already have consumed this one's causes. Release
        // only the delivered auto-mask bit, including on a coalesced edge.
        if (ctx->cycle.irq.state == WfRemoved ||
            !WfMxWrite(ctx->csr, WfMsixAuto, 1u << slot->index)) {
            ctx->runtime.fatal = 1;
            ctx->cycle.irq.state = WfRemoved;
            if (!owned) owned = -1;
        }
    }
    if (runtime && owned) WdfInterruptQueueWorkItemForIsr(interrupt);
    return owned > 0 ? TRUE : FALSE;
}

_Use_decl_annotations_
static VOID ReceiveWork(WDFINTERRUPT interrupt, WDFOBJECT device)
{
    // This callback is a wakeup only. It owns neither the cycle nor
    // a mapping. The device owner checks its power gate before any I/O.
    WfStartContext(interrupt)->wake((WDFDEVICE)device);
}

_IRQL_requires_(PASSIVE_LEVEL)
WF_RX_EVENT WfStartupReceive(WDFINTERRUPT interrupt, const WF_RX_STEP *step)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    WF_RX_EVENT event = WfRxFailed;
    // PnP closes the packet gate before interrupt disable. Also refuse
    // a late call before attempting to acquire a disconnected lock.
    if (!ctx->enabled || !step) return WfRxFailed;
    WdfInterruptAcquireLock(interrupt);
    if (ctx->enabled && !ctx->retired && ctx->cycle.phase == WfServing)
        event = WfRxTransition(&ctx->runtime, &ctx->cycle.irq, step);
    WdfInterruptReleaseLock(interrupt);
    return event;
}
