#pragma once
#include "pnp-sample.h"

static int WfPnpNumber(DEVINST device, const DEVPROPKEY *key, ULONG *number)
{
    DEVPROPTYPE type = 0;
    ULONG bytes = sizeof(*number);
    return CM_Get_DevNode_PropertyW(device, key, &type, (PBYTE)number, &bytes, 0) == CR_SUCCESS &&
           type == DEVPROP_TYPE_UINT32 && bytes == sizeof(*number);
}

static int WfPnpDescriptor(RES_DES handle, RESOURCEID kind, WF_PNP_SAMPLE *s)
{
    switch (kind) {
    case ResType_IO: ++s->io; break;
    case ResType_IRQ: {
        IRQ_RESOURCE irq = {0};
        ULONG size = 0;
        if (CM_Get_Res_Des_Data_Size(&size, handle, 0) != CR_SUCCESS ||
            size < sizeof(IRQ_DES) || size > sizeof(irq) ||
            CM_Get_Res_Des_Data(handle, &irq, size, 0) != CR_SUCCESS || !WfPnpInterrupt(s, &irq, size)) {
            fprintf(stderr, "Unexpected IRQ descriptor size %lu, count %lu, type %lu.\n",
                    size, irq.IRQ_Header.IRQD_Count, irq.IRQ_Header.IRQD_Type);
            return 0;
        }
        break;
    }
    case ResType_MemLarge: ++s->large; break;
    case ResType_Mem: {
        MEM_RESOURCE mem = {0};
        const MEM_DES *d = &mem.MEM_Header;
        ULONG size = 0;
        if (CM_Get_Res_Des_Data_Size(&size, handle, 0) != CR_SUCCESS ||
            size > sizeof(mem) || size < sizeof(*d) ||
            CM_Get_Res_Des_Data(handle, &mem, size, 0) != CR_SUCCESS || !WfPnpMemory(s, &mem, size)) {
            fprintf(stderr, "Unexpected memory descriptor size %lu, count %lu, type %lu.\n",
                    size, d->MD_Count, d->MD_Type);
            return 0;
        }
        break;
    }
    }
    return 1;
}

static int WfPnpRead(DEVINST device, WF_PNP_SAMPLE *s)
{
    memset(s, 0, sizeof(*s));
    if (!WfPnpNumber(device, &DEVPKEY_PciDevice_DeviceType, &s->type) ||
        !WfPnpNumber(device, &DEVPKEY_PciDevice_BaseClass, &s->baseClass) ||
        !WfPnpNumber(device, &DEVPKEY_PciDevice_SubClass, &s->subClass) ||
        !WfPnpNumber(device, &DEVPKEY_PciDevice_ProgIf, &s->progIf) ||
        !WfPnpNumber(device, &DEVPKEY_PciDevice_BarTypes, &s->bars) ||
        !WfPnpNumber(device, &DEVPKEY_PciDevice_InterruptSupport, &s->support) ||
        !WfPnpNumber(device, &DEVPKEY_PciDevice_InterruptMessageMaximum, &s->maximum)) {
        fputs("Missing PCI device property.\n", stderr);
        return 0;
    }
    LOG_CONF config;
    CONFIGRET status = CM_Get_First_Log_Conf(&config, device, ALLOC_LOG_CONF);
    if (status != CR_SUCCESS) {
        fprintf(stderr, "No allocated configuration (%lu).\n", status);
        return 0;
    }
    RES_DES previous = 0;
    int complete = 0;
    for (unsigned i = 0; i <= 128; ++i) {
        RESOURCEID kind = 0;
        RES_DES next = 0;
        CONFIGRET cr = CM_Get_Next_Res_Des(&next, previous ? previous : (RES_DES)config,
                                         ResType_All, &kind, 0);
        if (cr != CR_SUCCESS) {
            complete = cr == CR_NO_MORE_RES_DES;
            if (!complete) fprintf(stderr, "Incomplete descriptor list (%lu).\n", cr);
            break;
        }
        if (previous) CM_Free_Res_Des_Handle(previous);
        previous = next;
        if (i == 128 || !WfPnpDescriptor(next, kind, s)) break;
    }
    if (previous) CM_Free_Res_Des_Handle(previous);
    CM_Free_Log_Conf_Handle(config);
    return complete;
}

static int WfPnpCheck(DEVINST device)
{
    WF_PNP_SAMPLE a, b;
    ULONG state = 0, problem = 0;
    if (!WfPnpRead(device, &a) || !WfPnpRead(device, &b) || memcmp(&a, &b, sizeof(a)) ||
        CM_Get_DevNode_Status(&state, &problem, device, 0) != CR_SUCCESS ||
        (state & DN_HAS_PROBLEM) || !(state & DN_STARTED) || problem) {
        puts("Windows resource inventory incomplete or changed. No result.");
        return 1;
    }
    printf("{\"schema\":1,\"deviceType\":%lu,\"baseClass\":%lu,\"subClass\":%lu,\"progIf\":%lu,"
           "\"barTypes\":%lu,\"interruptSupport\":%lu,\"maximumMessages\":%lu,"
           "\"memoryRanges\":%u,\"largeRanges\":%u,\"ioRanges\":%u,\"irqDescriptors\":%u,"
           "\"edgeIrqs\":%u,\"sharedIrqs\":%u,\"distinctIrqNumbers\":%u,"
           "\"memoryBytes\":%u,\"probeWindow\":%s,\"controllerSpan\":%s,"
           "\"singleIrqDescriptor\":%s,\"hardwareReady\":false}\n",
           a.type, a.baseClass, a.subClass, a.progIf, a.bars, a.support, a.maximum, a.memory,
           a.large, a.io, a.irq, a.edge, a.shared, a.distinct, a.memory == 1 ? a.length : 0,
           WfPnpWindow(&a) ? "true" : "false", WfPnpSpan(&a) ? "true" : "false",
           a.irq == 1 ? "true" : "false");
    return WfPnpWindow(&a) ? 0 : 6;
}
