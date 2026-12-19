// Offline budget for the pinned API 89 candidate. These are software limits,
// not hardware descriptors. No pointers into the firmware survive parsing.
#pragma once

#define WF_GROUP_LIMIT 32u
#define WF_SECTION_LIMIT 32768u
#define WF_CPU_SPLIT 0xffffccccu
#define WF_PAGING_SPLIT 0xaaaabbbbu

typedef enum { WfLmac, WfUmac, WfPaging, WfGroups } WF_GROUP;
typedef struct {
    unsigned count[WfGroups];
    unsigned bytes[WfGroups][WF_GROUP_LIMIT];
} WF_LAYOUT;

static inline int WfAddSection(WF_LAYOUT *plan, WF_GROUP *group, unsigned tag, unsigned size)
{
    if ((unsigned)*group >= WfGroups) return 0;
    unsigned *count = &plan->count[*group];
    if (tag == WF_CPU_SPLIT || tag == WF_PAGING_SPLIT) {
        // Each separator in this image has one extra word, never a buffer.
        if (!*count || size != 4) return 0;
        if (*group == WfLmac && tag == WF_CPU_SPLIT) *group = WfUmac;
        else if (*group == WfUmac && tag == WF_PAGING_SPLIT) *group = WfPaging;
        else return 0;
        return 1;
    }
    if (*count >= WF_GROUP_LIMIT || !size || size > WF_SECTION_LIMIT) return 0;
    plan->bytes[*group][(*count)++] = size;
    return 1;
}

static inline unsigned WfLayoutBytes(const WF_LAYOUT *plan)
{
    unsigned total = 0;
    if (!plan) return 0;
    for (unsigned g = 0; g < WfGroups; ++g) {
        if (!plan->count[g] || plan->count[g] > WF_GROUP_LIMIT) return 0;
        for (unsigned i = 0; i < plan->count[g]; ++i) {
            unsigned size = plan->bytes[g][i];
            if (!size || size > WF_SECTION_LIMIT) return 0;
            total += size; // At most 3 * 32 * 32 KiB.
        }
    }
    return total;
}
