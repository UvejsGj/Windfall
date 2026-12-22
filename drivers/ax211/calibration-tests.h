#pragma once
#include "calibration-host.h"
#include "pnvm-status.h"

static int CalibrationTests(const WF_IMAGE *image, unsigned char *source, size_t bytes,
                            const WF_PNVM *profiles)
{
    unsigned char out[9];
    WF_PROFILE_COPY copy;
    unsigned char packet[WF_PNVM_STATUS_BYTES] = {8,0,0,0,0xfe,12,0,0x80,0x12,0x34,0x56,0x78};
    unsigned status;
    CHECK(WfDecodePnvmStatus(packet, sizeof(packet), 1, &status) && status == 0x78563412);
    CHECK(!WfDecodePnvmStatus(packet, sizeof(packet), 2, &status) && status == ~0u);
    CHECK(!WfDecodePnvmStatus(NULL, sizeof(packet), 1, &status));
    CHECK(!WfDecodePnvmStatus(packet, sizeof(packet), 1, NULL));
    for (unsigned n = 0; n <= sizeof(packet) + 1; ++n) {
        if (n == sizeof(packet)) continue;
        CHECK(!WfDecodePnvmStatus(packet, n, 1, &status) && status == ~0u);
    }
    for (unsigned i = 0; i < 256; ++i) {
        packet[5] = (unsigned char)i;
        CHECK(WfDecodePnvmStatus(packet, sizeof(packet), 1, &status) == (i == 12));
        packet[5] = 12;
        packet[4] = (unsigned char)i;
        CHECK(WfDecodePnvmStatus(packet, sizeof(packet), 1, &status) == (i == 0xfe));
        packet[4] = 0xfe;
    }
    for (unsigned i = 0; i < WF_PNVM_SKUS; ++i) {
        unsigned sku[3] = {42, i, 0};
        unsigned char expected[7] = {(unsigned char)(i + 1),0,0,0,0,0,(unsigned char)(i + 5)};
        for (unsigned n = 0; n <= sizeof(out); ++n) {
            memset(out, 0xbb, sizeof(out));
            int ok = WfCopyProfile(source, bytes, image, sku, out, n, &copy);
            CHECK(ok == (n >= sizeof(expected)));
            CHECK(copy.totalBytes == (ok ? 7u : 0u) && copy.firstBytes == (ok ? 3u : 0u));
            if (ok) CHECK(!memcmp(out, expected, sizeof(expected)));
            CHECK(RxZero(out + copy.totalBytes, n - copy.totalBytes));
            for (unsigned j = n; j < sizeof(out); ++j) CHECK(out[j] == 0xbb);
        }
        for (unsigned word = 0; word < 3; ++word) {
            sku[word] ^= 0x80000000u;
            CHECK(!WfCopyProfile(source, bytes, image, sku, out, sizeof(out), &copy));
            CHECK(!copy.totalBytes && !copy.firstBytes && RxZero(out, sizeof(out)));
            sku[word] ^= 0x80000000u;
        }
        // A malformed section in any candidate invalidates the full file,
        // even if a preceding candidate would have matched.
        const WF_PROFILE *p = &profiles->profiles[i];
        for (unsigned j = 0; j < WF_PNVM_PARTS; ++j) {
            unsigned char *marker = source + p->offset[j] - 4;
            for (unsigned k = 0; k < 4; ++k) {
                marker[k] ^= 1;
                CHECK(!WfCopyProfile(source, bytes, image, profiles->profiles[0].sku, out, sizeof(out), &copy));
                CHECK(!copy.totalBytes && !copy.firstBytes && RxZero(out, sizeof(out)));
                marker[k] ^= 1;
            }
        }
    }
    const unsigned *sku = profiles->profiles[0].sku;
    for (size_t n = 0; n < bytes; ++n) {
        CHECK(!WfCopyProfile(source, n, image, sku, out, sizeof(out), &copy));
        CHECK(!copy.totalBytes && !copy.firstBytes && RxZero(out, sizeof(out)));
    }
    CHECK(!WfCopyProfile(source, bytes, image, NULL, out, sizeof(out), &copy));
    CHECK(!WfCopyProfile(source, bytes, image, sku, NULL, sizeof(out), &copy));
    CHECK(!WfCopyProfile(source, bytes, image, sku, out, sizeof(out), NULL));
    CHECK(!WfCopyProfile(source, (size_t)-1, image, sku, out, sizeof(out), &copy));
    puts("PASS: calibration copy boundaries, section markers, SKU mismatch and truncation.");
    return 0;
}

// Caller owns the private, verified read buffer. Change and restore only
// that memory to check both section boundaries against the pinned digests.
static int CalibrationPinned(const WF_IMAGE *image, unsigned char *pnvm)
{
    WF_PNVM profiles;
    CHECK(WfParsePnvm(pnvm, WF_PNVM_SIZE, image, &profiles));
    CHECK(CheckCopies(pnvm, WF_PNVM_SIZE, image, &profiles));
    for (unsigned i = 0; i < profiles.count; ++i) {
        const WF_PROFILE *p = &profiles.profiles[i];
        for (unsigned j = 0; j < WF_PNVM_PARTS; ++j) {
            for (unsigned end = 0; end < 2; ++end) {
                unsigned pos = p->offset[j] + (end ? p->bytes[j] - 1 : 0);
                CHECK(pos < WF_PNVM_SIZE);
                pnvm[pos] ^= 1;
                CHECK(!CheckCopies(pnvm, WF_PNVM_SIZE, image, &profiles));
                pnvm[pos] ^= 1;
            }
        }
    }
    CHECK(MatchesPinnedDigest(pnvm, WF_PNVM_SIZE, WF_PNVM_SHA256));
    puts("PASS: 8 pinned calibration payloads and 16 boundary changes. Memory only.");
    return 0;
}
