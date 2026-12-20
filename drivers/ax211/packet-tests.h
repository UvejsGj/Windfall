// Host-only synthetic notifications. No packet captures or network access.
#pragma once
#include "packet.h"

static size_t PacketFixture(unsigned char *p, unsigned type, unsigned padding, unsigned fcs)
{
    static const unsigned char network[] = {0, 0x25, 0, 0xff, 0x94, 0x73};
    static const unsigned char data[] = {170,170,3,0,23,242,8,0,3,4,0,0,0,0,134,221,96};
    static const unsigned char action[] = {127,0,23,242,8,16,3};
    unsigned header = type == 136 ? 26u : 24u;
    unsigned body = type == 208 ? 16u : 60u;
    unsigned length = header + padding + body + fcs;
    memset(p, 0, 4096);
    p[0] = (unsigned char)(68 + length);
    p[4] = 193;
    p[7] = 128;
    p[8] = (unsigned char)length;
    p[10] = fcs ? 32 : 0;
    p[11] = padding ? 32 : 0;
    p[20] = 3;
    p[44] = 9;
    p[48] = 57;
    p[49] = 39;
    p[50] = 6;
    p[52] = 52;
    p[53] = 18;
    unsigned char *mac = p + 72;
    mac[0] = (unsigned char)type;
    memcpy(mac + 16, network, sizeof(network));
    memset(mac + header, 0xee, padding);
    unsigned char *payload = mac + header + padding;
    if (type == 208) memcpy(payload, action, sizeof(action));
    else {
        memcpy(payload, data, sizeof(data));
        payload[21] = 4;
        payload[59] = 0xab;
    }
    memset(payload + body, 0xcc, fcs);
    return 72u + length;
}

static int PacketTests(const unsigned char *pci)
{
    // Same public PCI ID, different measured controller in the reference project.
    WF_REPORT other = {0};
    CHECK(WfReport(pci, WF_PCI_BYTES, 0x430u, 0x2010d000u, &other));
    CHECK(WfMacType(other.hardwareRevision) == 0x43 && WfRfType(other.rfId) == 0x10d);
    CHECK(!other.radioReady && !WfRxTarget(&other));
    unsigned char p[4096];
    WF_PACKET frame;
    unsigned types[] = {208, 8, 136};
    for (unsigned t = 0; t < 3; ++t) {
        for (unsigned i = 0; i < 4; ++i) {
            size_t bytes = PacketFixture(p, types[t], i & 2, (i & 1) * 4);
            unsigned header = t == 2 ? 26u : 24u;
            CHECK(WfDecodeAwdlRx(p, bytes, &frame) == (t ? WfPacketData : WfPacketAction));
            CHECK(frame.channel == 6 && frame.deviceTime == 0x1234 && frame.rateFlags == 9);
            CHECK(frame.rssiDbm == -39 && frame.length == header + (t ? 60u : 16u));
            CHECK(frame.payload[header] == (t ? 170 : 127));
            CHECK(frame.payload[frame.length - 1] == (t ? 0xab : 0));
            CHECK(RxZero(frame.payload + frame.length, WF_MPDU_MAX - frame.length));
            for (size_t n = 0; n < bytes; ++n) {
                CHECK(WfDecodeAwdlRx(p, n, &frame) == WfPacketInvalid);
                CHECK(RxZero((const unsigned char *)&frame, sizeof(frame)));
            }
        }
    }
    size_t bytes = PacketFixture(p, 136, 2, 4);
    static const unsigned mutations[][2] = {
        {0,1}, {2,1}, {4,1}, {5,1}, {7,128}, {8,1}, {9,255}, {10,16}, {11,64},
        {20,1}, {20,2}, {21,1}, {22,64}, {23,32}, {50,1}, {72,1}, {73,64},
        {73,4}, {73,1}, {73,128}, {88,1}, {94,1}, {96,128}, {100,1}, {114,1},
        {116,16}, {121,1}
    };
    for (unsigned i = 0; i < sizeof(mutations)/sizeof(mutations[0]); ++i) {
        unsigned offset = mutations[i][0];
        unsigned char old = p[offset];
        p[offset] ^= (unsigned char)mutations[i][1];
        memset(&frame, 0xaa, sizeof(frame));
        CHECK(WfDecodeAwdlRx(p, bytes, &frame) <= WfPacketFiltered);
        CHECK(RxZero((const unsigned char *)&frame, sizeof(frame)));
        p[offset] = old;
    }
    CHECK(WfDecodeAwdlRx(NULL, bytes, &frame) == WfPacketInvalid);
    CHECK(WfDecodeAwdlRx(p, bytes, NULL) == WfPacketInvalid);
    CHECK(WfDecodeAwdlRx(p, 4097, &frame) == WfPacketInvalid);
    bytes = PacketFixture(p, 208, 0, 0);
    p[102] = 1;
    CHECK(WfDecodeAwdlRx(p, bytes, &frame) == WfPacketFiltered);
    // Exactly the output capacity is legal, including when the receive
    // descriptor also carries a pad and FCS. One extra byte is invalid.
    bytes = PacketFixture(p, 136, 2, 4);
    for (unsigned extra = 0; extra <= 1; ++extra) {
        unsigned length = 2346 + extra + 6;
        unsigned ipBytes = 2346 + extra - 26 - 16 - 40;
        p[0] = (unsigned char)(length + 68);
        p[1] = (unsigned char)((length + 68) >> 8);
        p[8] = (unsigned char)length;
        p[9] = (unsigned char)(length >> 8);
        p[120] = (unsigned char)(ipBytes >> 8);
        p[121] = (unsigned char)ipBytes;
        CHECK(WfDecodeAwdlRx(p, 72 + length, &frame) == (extra ? WfPacketInvalid : WfPacketData));
        CHECK(frame.length == (extra ? 0u : WF_MPDU_MAX));
    }
    bytes = PacketFixture(p, 208, 0, 0);
    p[102] = p[48] = p[49] = 0;
    CHECK(WfDecodeAwdlRx(p, bytes, &frame) == WfPacketAction && frame.rssiDbm == 0);
    p[96] = 0;
    CHECK(frame.payload[24] == 127);
    CHECK(WfDecodeAwdlRx(p, bytes, &frame) == WfPacketFiltered);
    puts("PASS: isolated AX211 AWDL receive decoder and mismatched controller guard.");
    return 0;
}
