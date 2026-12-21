// Interpret two frozen reply bodies. No command header, file access, radio
// control, country selection or transmit grant. These are diagnostics only.
#pragma once
#include <string.h>
#include "probe.h"

#define WF_NVM_CHANNELS 110u
#define WF_NVM_V4_BYTES (28u + 4u * WF_NVM_CHANNELS)
#define WF_MCC_HEADER 20u
#define WF_MCC_MAX_BYTES (WF_MCC_HEADER + 4u * WF_NVM_CHANNELS)

typedef struct {
    unsigned nvmCount, mccCount, nvmFlags, mccFlags;
    unsigned status, lar, band, txChains, rxChains;
} WF_CHANNEL_REPORT;

// API 89 fixture: NVM_GET_INFO v4 and the pre-v8 11ax MCC layout.
// The leading fourteen entries are 2.4 GHz channels 1 through 14.
// Index 5 is the only channel modeled by the current software PHY.
static inline int WfInspectChannel6(const unsigned char *nvm, size_t nvmBytes,
                                    const unsigned char *mcc, size_t mccBytes,
                                    WF_CHANNEL_REPORT *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!nvm || !mcc || nvmBytes != WF_NVM_V4_BYTES ||
        mccBytes < WF_MCC_HEADER || mccBytes > WF_MCC_MAX_BYTES) return 0;
    unsigned fixed = WfDword(nvm + 24), variable = WfDword(mcc + 16);
    if (fixed < 6 || fixed > WF_NVM_CHANNELS || variable < 6 || variable > WF_NVM_CHANNELS ||
        mccBytes != WF_MCC_HEADER + 4u * variable || mcc[13] || mcc[14] || mcc[15])
        return 0;
    out->band = WfDword(nvm + 8) & 1u;
    out->txChains = WfDword(nvm + 12);
    out->rxChains = WfDword(nvm + 16);
    out->lar = WfDword(nvm + 20);
    out->nvmCount = fixed;
    out->mccCount = variable;
    out->nvmFlags = WfDword(nvm + 28 + 5 * 4);
    out->mccFlags = WfDword(mcc + WF_MCC_HEADER + 5 * 4);
    out->status = WfDword(mcc);
    return 1;
}

// Summarize negative evidence. A zero result leaves station, regional
// requirements, source freshness and hardware identity entirely unverified.
enum {
    WfNoBand = 1, WfNoChains = 2, WfNoProfile = 4, WfNoValid = 8,
    WfNoActive = 16, WfNoWidth = 32, WfRestrictions = 64
};
static inline unsigned WfChannelWarnings(const WF_CHANNEL_REPORT *r)
{
    unsigned flags = r->nvmFlags & r->mccFlags;
    unsigned warnings = 0;
    if (!r->band) warnings |= WfNoBand;
    if (!r->txChains || !r->rxChains) warnings |= WfNoChains;
    if (r->status > 1 || r->lar != 1) warnings |= WfNoProfile;
    if (!(flags & 1)) warnings |= WfNoValid;
    if (!(flags & 8)) warnings |= WfNoActive;
    if (!(flags & 256)) warnings |= WfNoWidth;
    if ((r->nvmFlags | r->mccFlags) & 0x30u) warnings |= WfRestrictions;
    return warnings;
}
