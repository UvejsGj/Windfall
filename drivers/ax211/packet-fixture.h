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
