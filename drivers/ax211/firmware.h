// Shared metadata parser. No firmware instructions are interpreted.
// Field definitions and source provenance are documented in docs/ax211.md.
#pragma once
#include <string.h>
#include "probe.h"
#include "layout.h"

#define WF_FW_API 89u
#define WF_PNVM_SKUS 4u
#define WF_PNVM_PARTS 2u
#define WF_SOF_TYPE 0x043u // Additional PNVM declaration, offline inspection only.

typedef struct {
    const unsigned char *p;
    size_t left;
} WF_CURSOR;

typedef struct {
    unsigned int type;
    unsigned int length;
    const unsigned char *data;
} WF_TLV;

typedef struct {
    unsigned mac, link, station, nvm, mcc, pnvm;
} WF_RADIO_VERSIONS;

// Record only explicitly advertised versions. A missing STA_CONFIG
// entry is not evidence for either a default layout or lack of support.
static inline int WfRadioVersions(const unsigned char *p, size_t n, WF_RADIO_VERSIONS *out)
{
    WF_RADIO_VERSIONS v = {0};
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (!p || !n || n % 4) return 0;
    for (; n; n -= 4, p += 4) {
        unsigned *field;
        unsigned value = p[2];
        switch (((unsigned)p[1] << 8) | p[0]) {
        case 0x0308: field = &v.mac; break;
        case 0x0309: field = &v.link; break;
        case 0x030a: field = &v.station; break;
        case 0x0c02: field = &v.nvm; value = p[3]; break;
        case 0x01c8: field = &v.mcc; value = p[3]; break;
        case 0x0cfe: // PNVM_INIT_COMPLETE_NTFY, notification only in API 89
            if (p[2] != 99 || !p[3] || p[3] == 99 || p[3] == 0xff || v.pnvm) return 0;
            v.pnvm = p[3];
            continue;
        default: continue;
        }
        if (*field || !value || value == 99 || (value == 0xff) ||
            ((field == &v.nvm || field == &v.mcc) ? p[2] != 1 : p[3] != 0)) return 0;
        *field = value;
    }
    *out = v;
    return 1;
}

typedef struct {
    unsigned int api, build, mac, rf, processors, sections, aliveVersion, resetHandshake;
    unsigned int fragmentedPnvm;
    WF_LAYOUT layout;
    unsigned packetVersions;
    WF_RADIO_VERSIONS radio;
    unsigned mcc11ax, lar, wifiMcc, multiMcc;
} WF_IMAGE;

static inline int WfRadioFixture(const WF_IMAGE *image)
{
    return image && image->api == WF_FW_API && image->packetVersions && image->mcc11ax &&
           image->lar && (image->wifiMcc || image->multiMcc) &&
           image->radio.mac == 2 && image->radio.link == 2 && !image->radio.station &&
           image->radio.nvm == 4 && image->radio.mcc == 6 && image->radio.pnvm == 1;
}

// Separate compatibility gate for the software packet path. A valid
// identity/ALIVE image alone does not establish these command formats.
static inline int WfPacketVersions(const unsigned char *p, size_t n)
{
    static const unsigned char versions[][4] = {
        {0x08, 1, 4, 0},   // PHY_CONTEXT
        {0x17, 5, 3, 2},   // SCD_QUEUE_CONFIG
        {0x1c, 1, 10, 7},  // TX
        {0x1e, 1, 2, 1},   // TXPATH_FLUSH, offline reply inspection only
        {0xc1, 0, 99, 5}   // RX_MPDU
    };
    unsigned seen = 0;
    if (!p || !n || n % 4) return 0;
    for (; n; n -= 4, p += 4) {
        for (unsigned i = 0; i < sizeof(versions) / sizeof(versions[0]); ++i) {
            const unsigned char *v = versions[i];
            if (p[0] != v[0] || p[1] != v[1]) continue;
            if ((seen & (1u << i)) || p[2] != v[2] || p[3] != v[3]) return 0;
            seen |= 1u << i;
        }
    }
    return seen == (1u << (sizeof(versions) / sizeof(versions[0]))) - 1u;
}

static inline int WfNextRecord(WF_CURSOR *cursor, WF_TLV *record)
{
    if (!cursor->p || cursor->left < 8) return 0;
    unsigned int n = WfDword(cursor->p + 4);
    size_t padding = (4u - (n & 3u)) & 3u;
    size_t space = cursor->left - 8;
    if (n > space || padding > space - n) return 0;
    record->type = WfDword(cursor->p);
    record->length = n;
    record->data = cursor->p + 8;
    cursor->left = space - n - padding;
    cursor->p = record->data + n + padding;
    return 1;
}

static inline int WfParseImage(const unsigned char *bytes, size_t length, WF_IMAGE *image)
{
    WF_IMAGE info = {0};
    if (!image) return 0;
    *image = info;
    if (!bytes || length < 88 || length > 4u * 1024 * 1024 ||
        WfDword(bytes) != 0 || WfDword(bytes + 4) != 0x0a4c5749u) return 0;
    WF_CURSOR cursor = {bytes + 88, length - 88};
    WF_GROUP group = WfLmac;
    unsigned resetWord = 0;
    unsigned mccWord = 0;
    unsigned firstApi = 0, firstCaps = 0;
    WF_TLV r;
    while (cursor.left) {
        if (!WfNextRecord(&cursor, &r)) return 0;
        switch (r.type) {
        case 29: // API_CHANGES_SET, Wi-Fi MCC update API bit 9
            if (r.length != 8) return 0;
            if (WfDword(r.data) == 0) {
                if (firstApi) return 0;
                firstApi = 1;
                info.wifiMcc = (WfDword(r.data + 4) >> 9) & 1u;
            }
            break;
        case 30: // ENABLED_CAPABILITIES
            if (r.length != 8) return 0;
            if (WfDword(r.data) == 0) {
                if (firstCaps) return 0;
                firstCaps = 1;
                info.lar = (WfDword(r.data + 4) >> 1) & 1u;
                info.multiMcc = (WfDword(r.data + 4) >> 29) & 1u;
            } else if (WfDword(r.data) == 1) {
                if (resetWord) return 0;
                resetWord = 1;
                info.fragmentedPnvm = WfDword(r.data + 4) & 1u;
                info.resetHandshake = (WfDword(r.data + 4) >> 25) & 1u;
            } else if (WfDword(r.data) == 2) {
                if (mccWord) return 0;
                mccWord = 1;
                info.mcc11ax = (WfDword(r.data + 4) >> 25) & 1u; // capability 89
            }
            break;
        case 48: // CMD_VERSIONS: command, group, command version, notification version
            if (info.aliveVersion || !r.length || r.length % 4) return 0;
            for (unsigned i = 0; i < r.length; i += 4) {
                if (r.data[i] != 1 || r.data[i + 1] != 0) continue;
                if (info.aliveVersion || r.data[i + 3] != WF_ALIVE_VERSION) return 0;
                info.aliveVersion = r.data[i + 3];
            }
            if (!info.aliveVersion) return 0;
            info.packetVersions = WfPacketVersions(r.data, r.length);
            if (!WfRadioVersions(r.data, r.length, &info.radio)) return 0;
            break;
        case 36: // FW_VERSION
            if (info.api || r.length != 12 || WfDword(r.data) != WF_FW_API) return 0;
            info.api = WfDword(r.data);
            info.build = WfDword(r.data + 4);
            break;
        case 27: // NUM_OF_CPU
            if (info.processors || r.length != 4 || WfDword(r.data) != 2) return 0;
            info.processors = 2;
            break;
        case 58: // HW_TYPE
            if (info.mac || r.length != 12) return 0;
            info.mac = WfDword(r.data) & 0xffffu;
            info.rf = WfDword(r.data) >> 16;
            if (info.mac != WF_MAC_TYPE || info.rf != WF_RF_TYPE) return 0;
            break;
        case 19: // SEC_RT, including any layout markers
            if (r.length < 4 || !WfAddSection(&info.layout, &group, WfDword(r.data), r.length - 4)) return 0;
            ++info.sections;
            break;
        }
    }
    if (!info.mac || !info.api || !info.processors || !info.aliveVersion ||
        !WfLayoutBytes(&info.layout)) return 0;
    *image = info;
    return 1;
}

typedef struct {
    unsigned int sku[3];
    unsigned int version;
    unsigned int sections;
    int hardwareMatch;
    int declaresSof;
    // File offsets only. Never store a borrowed pointer or a device address.
    unsigned offset[WF_PNVM_PARTS], bytes[WF_PNVM_PARTS];
} WF_PROFILE;

typedef struct {
    WF_PROFILE profiles[WF_PNVM_SKUS];
    unsigned int count;
} WF_PNVM;

static inline int WfProfileComplete(const WF_PROFILE *p)
{
    return p && p->version && p->sections == WF_PNVM_PARTS && p->hardwareMatch;
}

static inline int WfParsePnvm(const unsigned char *bytes, size_t length,
                              const WF_IMAGE *image, WF_PNVM *result)
{
    WF_PNVM info = {0};
    if (!result) return 0;
    *result = info;
    if (!bytes || length > 256u * 1024 || !image ||
        image->mac != WF_MAC_TYPE || image->rf != WF_RF_TYPE) return 0;
    WF_CURSOR cursor = {bytes, length};
    WF_PROFILE *profile = NULL;
    WF_TLV r;
    while (cursor.left) {
        if (!WfNextRecord(&cursor, &r)) return 0;
        if (r.type == 64) { // PNVM_SKU: all three words must be compared.
            if (r.length != 12 || info.count == WF_PNVM_SKUS ||
                (profile && !WfProfileComplete(profile))) return 0;
            profile = &info.profiles[info.count];
            for (unsigned i = 0; i < 3; ++i) profile->sku[i] = WfDword(r.data + i * 4);
            if (!(profile->sku[0] | profile->sku[1] | profile->sku[2])) return 0;
            for (unsigned i = 0; i < info.count; ++i) {
                const unsigned *sku = info.profiles[i].sku;
                if (sku[0] == profile->sku[0] && sku[1] == profile->sku[1] &&
                    sku[2] == profile->sku[2]) return 0;
            }
            ++info.count;
            continue;
        }
        if (!profile) return 0;
        switch (r.type) {
        case 58:
            if (r.length != 12 || profile->version || profile->sections) return 0;
            if ((WfDword(r.data) >> 16) != image->rf) return 0;
            if ((WfDword(r.data) & 0xffffu) == image->mac) {
                if (profile->hardwareMatch) return 0;
                profile->hardwareMatch = 1;
            } else if ((WfDword(r.data) & 0xffffu) == WF_SOF_TYPE) {
                if (profile->declaresSof) return 0;
                profile->declaresSof = 1;
            } else return 0;
            break;
        case 62: // PNVM_VERSION
            if (r.length != 4 || profile->version || !profile->hardwareMatch || !WfDword(r.data)) return 0;
            profile->version = WfDword(r.data);
            break;
        case 19:
            // The pinned pair has exactly two SEC_RT chunks per SKU.
            // Treat the first word as a format marker, never an address.
            if (r.length <= 4 || !profile->version || !profile->hardwareMatch ||
                profile->sections >= WF_PNVM_PARTS ||
                WfDword(r.data) != (profile->sections ? 0xdeadcafeu : 0xcafedeadu)) return 0;
            profile->offset[profile->sections] = (unsigned)(r.data + 4 - bytes);
            profile->bytes[profile->sections] = r.length - 4;
            ++profile->sections;
            break;
        default:
            return 0; // Only the documented record set in this pinned pair.
        }
    }
    if (info.count != WF_PNVM_SKUS || !WfProfileComplete(profile)) return 0;
    *result = info;
    return 1;
}

static inline int WfTypeMatch(const WF_REPORT *report, const WF_IMAGE *image)
{
    return WfValidReply(report, sizeof(*report)) && image &&
        image->mac == WF_MAC_TYPE && image->rf == WF_RF_TYPE &&
        WfMacType(report->hardwareRevision) == image->mac && WfRfType(report->rfId) == image->rf;
}

// Offline candidate lookup only. The PCI subsystem and RF type are not a
// substitute for the three-word SKU. No default profile or partial match.
static inline const WF_PROFILE *WfFindProfile(const WF_REPORT *report, const WF_IMAGE *image,
                                            const WF_PNVM *pnvm, const unsigned sku[3])
{
    // The SO image and a PNVM entry may cover different MAC revisions.
    // A SOF match is evidence for this individual SKU only. Never use it as
    // permission to start the controller or make the receive queue live.
    int sof = WfValidReply(report, sizeof(*report)) &&
        WfMacType(report->hardwareRevision) == WF_SOF_TYPE && WfRfType(report->rfId) == WF_RF_TYPE;
    if (!image || image->mac != WF_MAC_TYPE || image->rf != WF_RF_TYPE ||
        (!sof && !WfTypeMatch(report, image)) || image->api != WF_FW_API || !WfLayoutBytes(&image->layout) ||
        !pnvm || pnvm->count != WF_PNVM_SKUS || !sku || !(sku[0] | sku[1] | sku[2])) return NULL;
    const WF_PROFILE *match = NULL;
    for (unsigned i = 0; i < pnvm->count; ++i) {
        const WF_PROFILE *p = &pnvm->profiles[i];
        if (!WfProfileComplete(p)) return NULL;
        if (sku[0] != p->sku[0] || sku[1] != p->sku[1] || sku[2] != p->sku[2]) continue;
        if (match || (sof && !p->declaresSof)) return NULL;
        match = p;
    }
    return match;
}
