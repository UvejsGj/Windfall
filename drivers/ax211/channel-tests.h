#pragma once
#include "channel.h"

static int ChannelTests(void)
{
    WF_IMAGE image = {0};
    image.api = 89;
    image.packetVersions = image.mcc11ax = 1;
    unsigned char commands[28] = {
        8,3,2,0, 9,3,2,0, 2,12,1,4, 0xc8,1,1,6, 0xfe,12,99,1, 10,3,1,0
    };
    CHECK(WfRadioVersions(commands, 16, &image.radio) && !WfRadioFixture(&image));
    CHECK(WfRadioVersions(commands, 20, &image.radio) && WfRadioFixture(&image));
    CHECK(WfRadioVersions(commands, 24, &image.radio) && !WfRadioFixture(&image));
    CHECK(image.radio.station == 1);
    for (unsigned i = 0; i < 6; ++i) {
        memcpy(commands + 24, commands + i * 4, 4);
        CHECK(!WfRadioVersions(commands, 28, &image.radio));
        CHECK(!WfRadioFixture(&image));
    }
    for (unsigned i = 0; i < 20; ++i) {
        commands[i] ^= 0x40;
        CHECK(!WfRadioVersions(commands, 20, &image.radio) || !WfRadioFixture(&image));
        commands[i] ^= 0x40;
        CHECK(!WfRadioVersions(commands, i, &image.radio) || !WfRadioFixture(&image));
    }

    unsigned char nvm[WF_NVM_V4_BYTES] = {0}, mcc[WF_MCC_MAX_BYTES] = {0};
    WF_CHANNEL_REPORT r;
    nvm[8] = nvm[12] = nvm[16] = nvm[20] = 1;
    nvm[24] = mcc[16] = 110;
    nvm[48] = mcc[40] = 9;
    nvm[49] = mcc[41] = 1;
    CHECK(WfInspectChannel6(nvm, 468, mcc, 460, &r) && !WfChannelWarnings(&r));
    CHECK(r.nvmFlags == 265 && r.mccFlags == 265 && r.nvmCount == 110 && r.mccCount == 110);
    for (unsigned i = 0; i < 468; ++i)
        CHECK(!WfInspectChannel6(nvm, i, mcc, 460, &r) && !r.nvmCount);
    for (unsigned i = 0; i < 460; ++i)
        CHECK(!WfInspectChannel6(nvm, 468, mcc, i, &r) && !r.mccCount);
    CHECK(!WfInspectChannel6(nvm, (size_t)-1, mcc, 460, &r));
    CHECK(!WfInspectChannel6(nvm, 468, mcc, (size_t)-1, &r));
    CHECK(!WfInspectChannel6(NULL, 468, mcc, 460, &r));
    CHECK(!WfInspectChannel6(nvm, 468, NULL, 460, &r));
    for (unsigned i = 0; i < 256; ++i) {
        nvm[24] = mcc[16] = (unsigned char)i;
        CHECK(WfInspectChannel6(nvm, 468, mcc, 20u + 4u * i, &r) == (i >= 6 && i <= 110));
    }
    nvm[24] = mcc[16] = 6;
    CHECK(WfInspectChannel6(nvm, 468, mcc, 44, &r) && !WfChannelWarnings(&r));
    for (unsigned i = 0; i < 2; ++i) {
        unsigned char *flags = i ? mcc + 40 : nvm + 48;
        flags[0] = 0x30;
        flags[1] = 0;
        CHECK(WfInspectChannel6(nvm, 468, mcc, 44, &r));
        CHECK(WfChannelWarnings(&r) == (WfNoValid | WfNoActive | WfNoWidth | WfRestrictions));
        flags[0] = 9;
        flags[1] = 1;
    }
    nvm[8] = nvm[16] = 0;
    mcc[0] = 2;
    CHECK(WfInspectChannel6(nvm, 468, mcc, 44, &r));
    CHECK(WfChannelWarnings(&r) == (WfNoBand | WfNoChains | WfNoProfile));
    mcc[14] = 1;
    CHECK(!WfInspectChannel6(nvm, 468, mcc, 44, &r));
    mcc[14] = 0;
    mcc[19] = 0x80;
    CHECK(!WfInspectChannel6(nvm, 468, mcc, 44, &r));
    puts("PASS: offline station versions and frozen NVM/MCC channel reports.");
    return 0;
}
