// KMDF interrupt registration, synchronized receive operations and
// callbacks. The host harness replaces WDF services only in this unit.
#pragma once
#include "startup-kmdf.h"

typedef struct {
    WF_CYCLE cycle;
    ULONGLONG started;
    BOOLEAN retired, stopping, enabled;
    WF_RX_RUNTIME runtime;
    WF_RX_WAKE wake;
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
    WDF_INTERRUPT_CONFIG cfg;
    WDF_INTERRUPT_CONFIG_INIT(&cfg, WfIsr, NULL);
    cfg.EvtInterruptEnable = WfEnable;
    cfg.EvtInterruptDisable = WfDisable;
    cfg.EvtInterruptWorkItem = ReceiveWork;
    cfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, WF_KM_START);
    NTSTATUS status = WdfInterruptCreate(device, &cfg, &attributes, interrupt);
    if (NT_SUCCESS(status)) WfStartContext(*interrupt)->wake = wake;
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
    WfRxDisarm(&ctx->runtime, &ctx->cycle.irq);
    if (!ctx->retired) WfCycleClose(&ctx->cycle);
    ctx->retired = TRUE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static BOOLEAN WfIsr(WDFINTERRUPT interrupt, ULONG message)
{
    WF_KM_START *ctx = WfStartContext(interrupt);
    if (!ctx->retired && ctx->runtime.active) {
        int owned = WfRxCapture(&ctx->runtime, &ctx->cycle.irq, message);
        // FALSE from QueueWorkItem means a wake is already queued.
        if (owned) WdfInterruptQueueWorkItemForIsr(interrupt);
        return owned > 0 ? TRUE : FALSE;
    }
    return !ctx->retired && WfCycleInterrupt(&ctx->cycle, message) ? TRUE : FALSE;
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
