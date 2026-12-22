// Host-only pinned calibration evidence, shared by the offline checker
// and AddressSanitizer tests. No user-supplied digest or output path.
#pragma once
#include "calibration.h"
#include "pinned.h"

#define WF_PNVM_SIZE 55208u
#define WF_PNVM_SHA256 "7340883F82BF6151C7494B32C73AEFC690817B1FD3F67C39FD54070AC8F30345"

// Independently computed from the concatenated section payloads in file
// order. Neither the markers nor record padding contribute to a digest.
static int CheckCopies(const BYTE *source, DWORD length, const WF_IMAGE *image,
                       const WF_PNVM *profiles)
{
    static const struct { unsigned size; const char *digest; } pinned[] = {
        {13660, "F36B26E4677AFC40C4340132446FBF523D3A0FF90C3A5CBDC1AC77A4BEC18996"},
        {13840, "36C9BF3802B3FDFC1F384CD9574DA3C8F0CA78F873A677AED568607C2491EAB0"},
        {13640, "EFDA0195527FB6EA74E3FC8F2CBCBA1FEF082A6D91B6E9B3C8B64CEF55919FBB"},
        {13684, "FE7CD0B74FBD4AE73742CCA1185387F30BF37D02F898B6E5F6FEFDA67FE87E0C"}
    };
    if (profiles->count != ARRAYSIZE(pinned)) return 0;
    const DWORD capacity = 13840;
    BYTE *scratch = HeapAlloc(GetProcessHeap(), 0, capacity);
    if (!scratch) return 0;
    unsigned total = 0;
    for (unsigned i = 0; i < profiles->count; ++i) {
        WF_PROFILE_COPY copy;
        if (!WfCopyProfile(source, length, image, profiles->profiles[i].sku, scratch, capacity, &copy) ||
            copy.firstBytes != 1656 || copy.totalBytes != pinned[i].size ||
            !MatchesPinnedDigest(scratch, copy.totalBytes, pinned[i].digest)) {
            total = 0;
            break;
        }
        total += copy.totalBytes;
    }
    SecureZeroMemory(scratch, capacity);
    HeapFree(GetProcessHeap(), 0, scratch);
    return total == 54824;
}
