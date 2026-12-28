// Windows host test, using paired WDK descriptor types and the lifecycle
// callbacks. None of these PCI bytes came from a running machine.
#pragma once
#include "msix-window-tests.h"

static int LabVectorPlan(WF_VECTOR_SET *set)
{
    return WfVectorResources((WDFCMRESLIST)rig.raw, (WDFCMRESLIST)rig.translated, set);
}

static void CheckVectorResources(void)
{
    WF_VECTOR_SET set;
    LabResources();
    CHECK(LabVectorPlan(&set) && set.count == 3 && !set.single && set.bytes == 16384);
    CHECK(set.slots[0].index == 0 && set.slots[1].index == 2 && set.slots[2].index == 3);
    for (unsigned i = 0; i < 3; ++i) {
        ULONG j = i ? i + 1 : 0;
        rig.raw[j].u.MessageInterrupt.Raw.MessageCount = 2;
        CHECK(!LabVectorPlan(&set) && !set.count);
        LabResources();
        rig.translated[j].Flags = CM_RESOURCE_INTERRUPT_LATCHED;
        CHECK(!LabVectorPlan(&set));
        LabResources();
        rig.translated[j].u.MessageInterrupt.Translated.Affinity = 0;
        CHECK(!LabVectorPlan(&set));
        LabResources();
        rig.raw[j].ShareDisposition = CmResourceShareShared;
        CHECK(!LabVectorPlan(&set));
        LabResources();
        rig.translated[j].Type = CmResourceTypePort;
        CHECK(!LabVectorPlan(&set));
        LabResources();
    }
    rig.translated[2] = rig.translated[3];
    CHECK(!LabVectorPlan(&set));
    LabResources();
    rig.translated[1].u.Memory.Length = 8192;
    CHECK(!LabVectorPlan(&set));
    LabResources();
    rig.raw[1].Flags = CM_RESOURCE_MEMORY_PREFETCHABLE;
    CHECK(!LabVectorPlan(&set));
    LabResources();
    rig.rawCount = 3;
    CHECK(!LabVectorPlan(&set));
    rig.translatedCount = 3;
    CHECK(!LabVectorPlan(&set));
    LabResources();
    rig.rawCount = rig.translatedCount = 5;
    rig.raw[4] = rig.raw[3];
    rig.translated[4] = rig.translated[3];
    CHECK(!LabVectorPlan(&set));
    LabResources();
    rig.raw[1].Type = rig.translated[1].Type = CmResourceTypeMemoryLarge;
    CHECK(!LabVectorPlan(&set));
    LabResources();
    CHECK(LabVectorPlan(&set));

    UCHAR pci[256] = {0};
    CHECK(BusRead(&rig, PCI_WHICHSPACE_CONFIG, pci, 0, sizeof(pci)) == 256);
    pci[0x14] = 0;
    CHECK(!WfVectorLayout(pci, sizeof(pci), &set));
    pci[0x14] = 1;
    CHECK(WfVectorLayout(pci, sizeof(pci), &set));
    CHECK(!WfLifeVector(pci, sizeof(pci), WfOneMsi) && !WfLifeVector(pci, sizeof(pci), WfIntx));
    CHECK(set.layout.entries == 16 && set.layout.table == 0x3000 && set.layout.pending == 0x3100);
    TestMxWindows(&set);
    for (unsigned i = 0; i < 256; ++i)
        CHECK(!WfMsixSnapshot(pci, i, set.bytes, &set.layout));
    const UCHAR changes[][2] = {
        {0,0},{0x34,0},{0x41,0x40},{0x51,0x54},{0x51,0xfc},{0x52,1},
        {0x70,5},{0x71,0x74},{0x72,1},{0x72,16},{0x73,0},{0x73,0xc0},
        {0x74,1},{0x75,0x1c},{0x75,0x40},{0x78,1},{0x79,0x30},{0x79,0x40}
    };
    for (unsigned i = 0; i < RTL_NUMBER_OF(changes); ++i) {
        unsigned index = changes[i][0];
        UCHAR saved = pci[index];
        pci[index] = changes[i][1];
        WF_MSIX_LAYOUT layout = {0};
        CHECK(!WfMsixSnapshot(pci, sizeof(pci), set.bytes, &layout) && !layout.entries);
        pci[index] = saved;
    }
    // A valid but different table cannot replace an existing binding.
    pci[0x75] = 0x2f;
    CHECK(!WfMsixSnapshot(pci, sizeof(pci), set.bytes, &set.layout));
    CHECK(set.layout.table == 0x3000);

    WF_LAB_BANK events = {0};
    CHECK(!LabBankOpen(&events, &set, 1, LabRoutes));
    for (unsigned round = 1; round <= 64; ++round) {
        WF_LAB_INTERRUPT stale = events.handles[LabQ0];
        CHECK(LabBankOpen(&events, &set, round, LabSplit));
        CHECK(!LabBankOpen(&events, &set, round + 1, LabDefaultLast));
        CHECK(!LabBankPost(&events, stale, LAB_FH_Q0, 0));
        WF_LAB_INTERRUPT wrong = events.handles[LabQ0];
        ++wrong.vector;
        CHECK(!LabBankPost(&events, wrong, LAB_FH_Q0, 0));
        CHECK(!LabBankTake(&events));
        CHECK(LabBankPost(&events, events.handles[LabQ0], LAB_FH_Q0, 0));
        CHECK(LabBankPost(&events, events.handles[LabQ0], LAB_FH_Q0, 0));
        CHECK(LabBankTake(&events) == WF_CAUSE_RX && !LabBankTake(&events));
        CHECK(events.batches == 1 && events.delivered[0] == 2);
        if (round & 1) CHECK(LabBankPost(&events, events.handles[LabQ0], LAB_FH_Q0, 0));
        switch ((round >> 1) % 4) {
        case 0: CHECK(LabBankPost(&events, events.handles[LabFlow], LAB_FH_LOAD, 0)); break;
        case 1: CHECK(LabBankPost(&events, events.handles[LabControl], 0, LAB_HW_STOP)); break;
        case 2: CHECK(LabBankPost(&events, events.handles[LabControl], 0, LAB_HW_ALIVE)); break;
        default: CHECK(LabBankPost(&events, events.handles[LabFlow], LAB_FH_Q0, 0)); break;
        }
        if (!(round & 1)) CHECK(LabBankPost(&events, events.handles[LabQ0], LAB_FH_Q0, 0));
        unsigned cause = LabBankTake(&events);
        CHECK((cause & WF_RUNTIME_STOP) && !(cause & WF_RUNTIME_RX) && events.stopped);
        CHECK(!LabBankPost(&events, events.handles[LabQ0], LAB_FH_Q0, 0));
        LabBankClose(&events);
        CHECK(!LabBankOpen(&events, &set, round, LabDefaultFirst));
    }
}

// Exercise Prepare/Release on the same device. A failed prepare can be
// followed directly by ReleaseHardware without either D0 callback.
static void CheckVectorReassignment(void)
{
    WDFDEVICE d = PrepareRig(Normal);
    WF_OWNER *o = WfOwner(d);
    WDFCMRESLIST raw = (WDFCMRESLIST)rig.raw;
    WDFCMRESLIST translated = (WDFCMRESLIST)rig.translated;
    CHECK(rig.power.EvtDeviceReleaseHardware(d, translated) == STATUS_SUCCESS);
    for (unsigned fault = 0; fault < 5; ++fault) {
        LabResources();
        rig.singleOnly = 0;
        switch (fault) {
        case 0: --rig.translatedCount; break;
        case 1: rig.translated[2] = rig.translated[0]; break;
        case 2: rig.raw[3].u.MessageInterrupt.Raw.MessageCount = 2; break;
        case 3: rig.raw[1].u.Memory.Start.QuadPart += 16384; break;
        case 4: rig.singleOnly = 1; break; // legacy backend refusal
        }
        CHECK(rig.power.EvtDevicePrepareHardware(d, raw, translated) == STATUS_DEVICE_CONFIGURATION_ERROR);
        CHECK(!o->raw && !o->translated && !o->physical && !o->packetAccess && !rig.attaches);
        CHECK(rig.power.EvtDeviceReleaseHardware(d, translated) == STATUS_SUCCESS);
        CHECK(!occupied && !o->ownsSlot && !o->life.binding && !o->vectors.count &&
              !o->vectors.layout.entries && !o->vectors.rawBase && !o->vectors.translatedBase);
    }
    LabResources();
    rig.singleOnly = 0;
    rig.translated[0].u.MessageInterrupt.Translated.Vector = 0xa1;
    rig.movedTable = 1; // legal on a new binding
    CHECK(rig.power.EvtDevicePrepareHardware(d, raw, translated) == STATUS_SUCCESS);
    CHECK(o->vectors.slots[0].vector == 0xa1 && o->vectors.layout.table == 0x2f00);
    CHECK(!o->raw && !o->translated && !rig.attaches && !bank.active);
    ReleaseRig(d);
}

#include "msix-route-tests.h"
#include "msix-power-tests.h"
#include "msix-csr-tests.h"
static void TestMsix(void)
{
    CheckVectorResources();
    threeVectors = 1;
    TestMxProvision();
    TestMxPower();
    TestMxCallbacks();
    CheckVectorReassignment();
    WDFDEVICE d = PrepareRig(Normal);
    rig.movedTable = 1;
    CHECK(!NT_SUCCESS(rig.power.EvtDeviceD0Entry(d, WdfPowerDeviceD3)));
    CHECK(!rig.packets && !rig.attaches && !bank.active);
    ReleaseRig(d);
    for (labRoute = 0; labRoute < LabRoutes; ++labRoute) {
        for (irqCase = 1; irqCase < IrqEnd; ++irqCase) {
            Run(Normal, 1);
            if (irqCase == IrqFatal || irqCase == IrqRestart) {
                CHECK(bank.stopped && bank.batches == 1 && bank.delivered[0] == 1);
                CHECK(bank.delivered[1] == (unsigned)(labRoute == LabSplit && irqCase == IrqFatal));
                CHECK(bank.delivered[2] == (unsigned)(labRoute == LabDefaultLast ||
                                                      (labRoute == LabSplit && irqCase == IrqRestart)));
            }
        }
        for (mixCase = 1; mixCase < MixEnd; ++mixCase) Run(Normal, mixCase == MixRestart ? 2 : 1);
        mixCase = 0;
    }
    labRoute = LabSplit;
    threeVectors = 0;
    printf("PASS: three interrupt descriptors, 64 generations and %u RX/TX scenarios per route (%u routes). RAM only.\n",
           (unsigned)IrqEnd + (unsigned)MixEnd - 2u, (unsigned)LabRoutes);
}
