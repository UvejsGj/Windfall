// Synthetic saved records only. The command data never reaches a transport.
#pragma once
#include "retirement.h"

static int RetirementTests(void)
{
    unsigned char add[44] = {0x17,5,4,0,36,0,0,3};
    unsigned char allocated[16] = {12,0,0,0,0x17,5,4,0,7,0,0,0,0xf0,0xff};
    unsigned char flush[16] = {0x1e,1,5,0,8,0,0,2,3,0,0,0,1};
    unsigned char flushed[140] = {136,0,0,0,0x1e,1,5,0,3,0,1,0,0,0,7,0,0xf0,0xff,0xf0,0xff};
    unsigned char remove[44] = {0x17,5,6,0,36,0,0,3,1};
    unsigned char removed[16] = {4,0,0,0,0x17,5,6};
    add[12] = remove[12] = 8;
    add[24] = 4;
    WF_SAVED_RECORD rec[] = {
        {add,44}, {allocated,16}, {flush,16}, {flushed,140}, {remove,44}, {removed,8}
    };
    WF_QUEUE_OBSERVATION o;
    CHECK(WfInspectRetirement(rec, 65536, 65536, &o) == WfTraceParsed && !o.warnings);
    CHECK(o.initial == 65520 && o.before == o.initial && o.after == o.expected);
    CHECK(WfInspectRetirement(rec, 65536, 0, &o) == WfTraceParsed && o.warnings == WfTracePending);
    CHECK(WfInspectRetirement(rec, 0, 0, &o) == WfTraceParsed && o.warnings == WfTraceEmpty);
    CHECK(WfInspectRetirement(rec, 1, 2, &o) == WfTraceInputs && !o.initial);
    CHECK(WfInspectRetirement(rec, 65537, 1, &o) == WfTraceInputs);
    CHECK(WfInspectRetirement(NULL, 0, 0, &o) == WfTraceInputs);
    CHECK(WfInspectRetirement(rec, 0, 0, NULL) == WfTraceInputs);
    for (unsigned i = 0; i < WfSavedCount; ++i) {
        WF_SAVED_RECORD original = rec[i];
        for (size_t n = 0; n < original.bytes; ++n) {
            rec[i].bytes = n;
            CHECK(WfInspectRetirement(rec, 65536, 65536, &o) != WfTraceParsed && !o.initial);
        }
        rec[i].bytes = (size_t)-1;
        CHECK(WfInspectRetirement(rec, 65536, 65536, &o) != WfTraceParsed);
        rec[i] = original;
        rec[i].data = NULL;
        CHECK(WfInspectRetirement(rec, 65536, 65536, &o) != WfTraceParsed);
        rec[i] = original;
    }
    // These fields must agree even if a firmware response looks successful.
    unsigned char *mutations[] = {
        add,add+1,add+3,add+4,add+6,add+8,add+12,add+16,add+20,add+24,
        allocated,allocated+4,allocated+5,allocated+6,allocated+7,allocated+8,allocated+10,allocated+14,
        flush,flush+2,flush+8,flush+12,flush+14,
        flushed,flushed+4,flushed+6,flushed+7,flushed+8,flushed+10,flushed+12,flushed+14,
        remove,remove+4,remove+8,remove+12,remove+16,remove+43,
        removed,removed+4,removed+5,removed+6,removed+7
    };
    for (size_t i = 0; i < sizeof(mutations) / sizeof(mutations[0]); ++i) {
        *mutations[i] ^= 1;
        CHECK(WfInspectRetirement(rec, 65536, 65536, &o) != WfTraceParsed);
        *mutations[i] ^= 1;
    }
    for (unsigned i = 1; i <= 65536; ++i) {
        unsigned pos = (65520u + i) & 65535u;
        flushed[16] = flushed[18] = (unsigned char)pos;
        flushed[17] = flushed[19] = (unsigned char)(pos >> 8);
        CHECK(WfInspectRetirement(rec, i, i, &o) == WfTraceParsed && !o.warnings && o.expected == pos);
        flushed[16] ^= 1;
        CHECK(WfInspectRetirement(rec, i, i, &o) == WfTraceParsed && o.warnings == WfTraceMoved);
        flushed[18] ^= 1;
        CHECK(WfInspectRetirement(rec, i, i, &o) == WfTraceParsed && o.warnings == WfTracePosition);
    }
    flushed[16] = flushed[18] = 0xf0;
    // A larger completed set can report a different TID first.
    flush[12] = 3;
    flushed[10] = 2;
    memcpy(flushed + 20, flushed + 12, 8);
    CHECK(WfInspectRetirement(rec, 65536, 65536, &o) == WfTraceFlush);
    flushed[12] = 1;
    CHECK(WfInspectRetirement(rec, 65536, 65536, &o) == WfTraceFlush);
    flushed[14] = 9;
    CHECK(WfInspectRetirement(rec, 65536, 65536, &o) == WfTraceParsed && !o.warnings);
    flushed[10] = 17;
    CHECK(WfInspectRetirement(rec, 65536, 65536, &o) == WfTraceFlush);
    flushed[10] = 2;
    flushed[5] = 0; // short response to a long-group request
    rec[WfSavedRemoved].bytes = 16;
    removed[0] = 12;
    CHECK(WfInspectRetirement(rec, 65536, 65536, &o) == WfTraceParsed && o.warnings == WfTraceRemoveBody);

    // Fill the entire response. The target is last, with the highest
    // supported TID, queue, station bit and command indices. Reject
    // duplicates even among entries unrelated to the target.
    rec[WfSavedRemoved].bytes = 8;
    removed[0] = 4;
    add[2] = allocated[6] = 125;
    flush[2] = flushed[6] = 126;
    remove[2] = removed[6] = 127;
    add[12] = remove[12] = 0;
    add[15] = remove[15] = 128;
    add[16] = remove[16] = 15;
    allocated[8] = flush[8] = flushed[8] = 31;
    allocated[12] = allocated[13] = flush[12] = flush[13] = 255;
    flushed[10] = 16;
    memset(flushed + 12, 0, sizeof(flushed) - 12);
    for (unsigned i = 0; i < 16; ++i) {
        flushed[12 + i * 8] = (unsigned char)i;
        flushed[14 + i * 8] = (unsigned char)(16 + i);
    }
    CHECK(WfInspectRetirement(rec, 1, 1, &o) == WfTraceParsed && !o.warnings && !o.expected);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned char *entry = flushed + 12 + i * 8;
        entry[0] ^= 1;
        CHECK(WfInspectRetirement(rec, 1, 1, &o) == WfTraceFlush);
        entry[0] ^= 1;
        entry[2] ^= 1;
        CHECK(WfInspectRetirement(rec, 1, 1, &o) == WfTraceFlush);
        entry[2] ^= 1;
    }
    flush[8] = 32;
    CHECK(WfInspectRetirement(rec, 1, 1, &o) == WfTraceFlush);
    puts("PASS: saved queue exchanges, all 65536 positions and full-count aliasing. No DMA evidence.");
    return 0;
}
