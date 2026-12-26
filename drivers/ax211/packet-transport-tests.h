// Console-only fake device. The normal packet callbacks must use the
// mappings from the same power cycle as the calibration replies.
enum {
    DataOk, DataMap, DataTagZero, DataTagHigh, DataBootReuse, DataReuse,
    DataEarly, DataFlags, DataBackwards, DataOverrun, DataDescriptor,
    DataTail, DataRestart, DataTruncated, DataTxDescriptor, DataTxCount,
    DataTxBytes, DataTxOwner, DataLatePage, DataLateOwner, DataEnd
};
static unsigned dataFault;

static int DataIncoming(WDFDEVICE d, const WF_STREAM_CONTEXT *origin, const UCHAR *wire, size_t n)
{
    WF_OWNER *o = WfOwner(d);
    const WF_RADIO_PACKETS *p = rig.packets;
    WF_STREAM_WAKE wake;
    WF_PACKET_ID serial = o->data.taken;
    WF_RX_CD *cd = CardCd() + serial;
    UCHAR *page = CardPage(3);
    memcpy(page, wire, n);
    switch (dataFault) {
    case DataTagZero: cd->id = 0; break;
    case DataTagHigh: cd->id = 4097; break;
    case DataBootReuse: cd->id = 17; break; // ALIVE tag
    case DataReuse: cd->id = 2; break; // queue response tag
    case DataEarly: cd->id = 130; break; // not yet in a published group
    case DataFlags: cd->flags = 1; break;
    case DataBackwards: *CardHead() -= 2; break;
    case DataOverrun: *CardHead() += 128; break;
    case DataDescriptor: card.memory.rx.cpu[WfTransfers][2 * 16 + 8] ^= 1; break;
    case DataTail: page[4095] = 1; break;
    case DataRestart: page[4] = 1; page[5] = 0; break;
    case DataTruncated: WfStore32(page, 0x3fff); break;
    default: break;
    }
    WF_STREAM_CONTEXT stale = *origin;
    --stale.epoch;
    CHECK(p->receive(d, &stale, 1, &wake) == WfStreamClosed && o->data.taken == serial);
    WF_STREAM_RESULT result = p->receive(d, origin, 1, &wake);
    if (dataFault >= DataTagZero && dataFault <= DataTruncated) {
        CHECK(result == WfStreamClosed && o->data.taken == serial && !o->life.stream->count);
        CHECK(o->life.queue.phase == WfQueueOff);
        return 0;
    }
    CHECK(result == WfStreamQueued && o->data.taken == serial + 1u);
    CHECK(o->data.tag[2] == 131 && o->data.posted == 128 + o->data.taken);
    for (unsigned i = 0; i < WF_RX_PAGE; ++i) CHECK(!page[i]);
    const WF_RX_TD *td = (const WF_RX_TD *)card.memory.rx.cpu[WfTransfers];
    CHECK(td[128 + serial].id == 131 && td[128 + serial].address == td[2].address);
    return 1;
}

static int DataPressure(WDFDEVICE d, WF_PACKET_ID epoch)
{
    WF_OWNER *o = WfOwner(d);
    const WF_RADIO_PACKETS *p = rig.packets;
    WF_STREAM_CONTEXT meta[64] = {0};
    WF_STREAM_WAKE wake;
    for (unsigned i = 0; i < 64; ++i) {
        meta[i].epoch = epoch;
        meta[i].rxTicket = meta[i].generation = ~0ULL;
    }
    for (unsigned i = 0; i < 2; ++i) {
        UCHAR *page = CardPage(6 + i);
        for (unsigned j = 0; j < 64; ++j) CardRecord(page + j*64, 0, 0x45, 0, 0, 128);
        CHECK(p->receive(d, meta, 64, &wake) == WfStreamQueued);
    }
    WF_PACKET_ID serial = o->data.taken, resolved;
    WF_PACKET packet;
    UCHAR *last = CardPage(8);
    CardRecord(last, 0, 0x45, 0, 0, 128);
    CHECK(p->receive(d, meta, 1, &wake) == WfStreamFull && o->data.taken == serial);
    CHECK(p->next(d, epoch, &resolved, &packet) == WfStreamIgnored);
    if (dataFault == DataLatePage) last[4] ^= 1;
    if (dataFault == DataLateOwner) meta[0].generation = 0;
    WF_STREAM_RESULT retry = p->receive(d, meta, 1, &wake);
    if (dataFault == DataLatePage || dataFault == DataLateOwner) {
        CHECK(retry == WfStreamClosed && o->life.queue.phase == WfQueueOff);
        CHECK(o->data.taken == serial && !o->data.held);
        return 0;
    }
    CHECK(retry == WfStreamQueued && o->data.taken == serial + 1u && !o->data.held);
    for (unsigned i = 0; i < 128; ++i) CHECK(p->next(d, epoch, &resolved, &packet) == WfStreamIgnored);
    CHECK(p->next(d, epoch, &resolved, &packet) == WfStreamEmpty);
    return 1;
}

static void DataOutgoing(WDFDEVICE d, WF_PACKET_ID epoch, WF_PACKET_ID ticket, const WF_TX_PLAN *plan)
{
    WF_OWNER *o = WfOwner(d);
    const WF_RADIO_PACKETS *p = rig.packets;
    UCHAR *base = card.memory.stage.block[WfDataTables].handle;
    CHECK(HostQword(o->data.add + 20) == 0x10400000 && HostQword(o->data.add + 28) == 0x10401000);
    CHECK(o->data.staged == 0xfff1 && o->data.ticket[112] == ticket);
    UCHAR *desc = base + 4096 + 112 * 256;
    UCHAR *payload = (UCHAR *)card.memory.stage.block[WfDataSlab0 + 3].handle + 16 * 4096 + 64;
    CHECK(desc[0] == 3 && !desc[1] && !memcmp(payload, plan->bytes, sizeof(plan->bytes)));
    CHECK(WfTxGet16(base + 224) == WfTxGet16(plan->bytes + 4));
    WF_U64 address = 0x10510040u;
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(WfTxGet16(desc + 2 + i*10) == plan->span[i]);
        CHECK(HostQword(desc + 4 + i*10) == address);
        address += plan->span[i];
    }
    if (dataFault == DataTxDescriptor) desc[11] ^= 1;
    if (dataFault == DataTxCount) base[224] ^= 1;
    if (dataFault == DataTxBytes) payload[100] ^= 1;
    if (dataFault == DataTxOwner) ++o->data.ticket[112];
    WF_STREAM_CONTEXT reply = {epoch, ticket >> 16, ~0ULL, {0}, 0, 0};
    WF_STREAM_WAKE wake;
    UCHAR *page = CardPage(4);
    CardRecord(page, 48, 0x1c, 0, 0xf0, 7);
    page[8] = 1; page[44] = 7; page[48] = 1;
    page[50] = 0xf0; page[51] = 7;
    page[52] = 0xf1; page[53] = 0xff;
    WF_STREAM_RESULT result = p->receive(d, &reply, 1, &wake);
    if (dataFault) {
        CHECK(result == WfStreamClosed && o->life.queue.phase == WfQueueOff);
        CHECK(desc[0] == 3); // no premature DMA reuse after a fault
        return;
    }
    CHECK(result == WfStreamQueued && desc[0] == 3);
    WF_PACKET_ID resolved;
    WF_PACKET packet;
    CHECK(p->next(d, epoch, &resolved, &packet) == WfStreamSent && resolved == ticket);
    CHECK(!WfTxGet16(base + 224) && o->data.ticket[112] == ~0ULL);
    for (unsigned i = 0; i < 256; ++i) CHECK(!desc[i]);
    for (unsigned i = 0; i < sizeof(plan->bytes); ++i) CHECK(!payload[i]);
}
