// Independent byte-level checks. Only the host test executable runs these.
#pragma once
#include "transmit.h"

static int TransmitTests(void)
{
    static const unsigned char sender[6] = {2,1,2,3,4,5};
    static const unsigned char target[6] = {2,9,8,7,6,5};
    unsigned char sample[4096];
    unsigned char *mac = sample + 72;
    WF_TX_PLAN plan;
    WF_PACKET received;
    unsigned types[] = {208, 8, 136};
    for (unsigned t = 0; t < 3; ++t) {
        size_t bytes = PacketFixture(sample, types[t], 0, 0);
        unsigned length = (unsigned)bytes - 72;
        unsigned header = t == 2 ? 26u : 24u;
        unsigned pad = t == 2 ? 2u : 0u;
        WF_PACKET_KIND kind = t ? WfPacketData : WfPacketAction;
        memcpy(mac + 4, target, 6);
        memcpy(mac + 10, sender, 6);
        for (unsigned n = 0; n < length; ++n) {
            CHECK(WfPrepareAwdlTx(mac, n, sender, 6, 0, &plan) == WfPacketInvalid);
            CHECK(RxZero((unsigned char *)&plan, sizeof(plan)));
        }
        for (unsigned slot = 0; slot < 256; ++slot) {
            memset(&plan, 0xcc, sizeof(plan));
            CHECK(WfPrepareAwdlTx(mac, length, sender, 6, slot, &plan) == kind);
            CHECK(plan.span[0] == 20 && plan.span[1] == (pad ? 40u : 36u));
            CHECK(plan.span[2] == length - header);
            CHECK(WfDword(plan.bytes) == (0x0100001cu | (slot << 16)));
            CHECK(WfDword(plan.bytes + 4) == (0x20000u | length));
            CHECK(WfDword(plan.bytes + 8) == (pad ? 0x2d00u : 0xc00u));
            CHECK(RxZero(plan.bytes + 12, 20));
            CHECK(!memcmp(plan.bytes + 32, mac, header));
            CHECK(RxZero(plan.bytes + 32 + header, pad));
            CHECK(!memcmp(plan.bytes + 32 + header + pad, mac + header, length - header));
            CHECK(RxZero(plan.bytes + 32 + length + pad, WF_TX_CAPACITY - 32 - length - pad));
        }
        // Simulated RX owns its own copy, including the alignment bytes.
        memcpy(mac, plan.bytes + 32, length + pad);
        sample[0] += (unsigned char)pad;
        sample[8] += (unsigned char)pad;
        sample[11] = pad ? 32 : 0;
        CHECK(WfDecodeAwdlRx(sample, bytes + pad, &received) == kind);
        CHECK(received.length == length && !memcmp(received.payload, mac, header));
        CHECK(!memcmp(received.payload + header, mac + header + pad, length - header));
    }

    PacketFixture(sample, 136, 0, 0);
    memcpy(mac + 4, target, 6);
    memcpy(mac + 10, sender, 6);
    mac[46] = 8;
    mac[47] = 216; // 2264 IPv6 payload bytes
    mac[2345] = 0x7a;
    CHECK(WfPrepareAwdlTx(mac, 2346, sender, 6, 0, &plan) == WfPacketData);
    CHECK(plan.bytes[2379] == 0x7a && WfDword(plan.bytes + 4) == 0x2092au);
    mac[2345] = 0;
    CHECK(plan.bytes[2379] == 0x7a);
    CHECK(WfPrepareAwdlTx(mac, 2347, sender, 6, 0, &plan) == WfPacketInvalid);
    CHECK(WfPrepareAwdlTx(mac, (size_t)-1, sender, 6, 0, &plan) == WfPacketInvalid);
    CHECK(WfPrepareAwdlTx(mac, 2346, sender, 6, 256, &plan) == WfPacketInvalid);
    CHECK(WfPrepareAwdlTx(mac, 2346, sender, 44, 0, &plan) == WfPacketFiltered);
    CHECK(WfPrepareAwdlTx(mac, 2346, target, 6, 0, &plan) == WfPacketFiltered);
    CHECK(WfPrepareAwdlTx(mac, 2346, NULL, 6, 0, &plan) == WfPacketInvalid);
    CHECK(WfPrepareAwdlTx(NULL, 2346, sender, 6, 0, &plan) == WfPacketInvalid);
    CHECK(WfPrepareAwdlTx(mac, 2346, sender, 6, 0, NULL) == WfPacketInvalid);
    memset(mac + 4, 0, 6);
    CHECK(WfPrepareAwdlTx(mac, 2346, sender, 6, 0, &plan) == WfPacketFiltered);
    CHECK(RxZero((unsigned char *)&plan, sizeof(plan)));
    puts("PASS: offline AWDL transmit layout, 256 command indices, bounds and RX reconstruction.");
    return 0;
}
