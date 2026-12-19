// Host tests only. Handles are slots in a test array. Logical addresses are
// invented numbers and never converted to pointers or passed to a driver.
#pragma once
#include "bootstrap.h"

typedef struct {
    unsigned attempts, live, releases, invalid, failAt;
    unsigned used[WfGroups * WF_GROUP_LIMIT];
    WF_U64 overrideAddress;
    int overrideSecond, wrongSize;
} TEST_POOL;

static int TestAllocate(void *context, unsigned bytes, WF_BLOCK *out)
{
    TEST_POOL *pool = context;
    unsigned index = pool->attempts++;
    if (pool->failAt == index + 1) return 0;
    if (index >= ARRAYSIZE(pool->used) || pool->used[index]) {
        ++pool->invalid;
        return 0;
    }
    ++pool->live;
    pool->used[index] = bytes;
    out->handle = &pool->used[index];
    out->logical = pool->overrideSecond && index == 1 ?
        pool->overrideAddress : (index + 1ULL) * WF_SECTION_LIMIT;
    out->size = pool->wrongSize ? bytes - 1 : bytes;
    return 1;
}

static void TestRelease(void *context, void *handle)
{
    TEST_POOL *pool = context;
    for (unsigned i = 0; i < ARRAYSIZE(pool->used); ++i) {
        if (handle != &pool->used[i]) continue;
        if (!pool->used[i]) break;
        pool->used[i] = 0;
        --pool->live;
        ++pool->releases;
        return;
    }
    ++pool->invalid;
}

static WF_ALLOCATOR TestAllocator(TEST_POOL *pool)
{
    WF_ALLOCATOR a = {pool, TestAllocate, TestRelease, 0xffffffffULL, 256};
    return a;
}

static int LayoutTests(void)
{
    WF_LAYOUT plan = {0};
    WF_GROUP group = WfLmac;
    CHECK(!WfLayoutBytes(&plan));
    CHECK(!WfAddSection(&plan, &group, WF_CPU_SPLIT, 4));
    CHECK(!WfAddSection(&plan, &group, 0, WF_SECTION_LIMIT + 1));
    CHECK(!WfAddSection(&plan, &group, 1, 0));
    for (unsigned i = 0; i < WF_GROUP_LIMIT; ++i)
        CHECK(WfAddSection(&plan, &group, 1, WF_SECTION_LIMIT));
    CHECK(!WfAddSection(&plan, &group, 1, 4));
    CHECK(!WfAddSection(&plan, &group, WF_PAGING_SPLIT, 4));
    CHECK(!WfAddSection(&plan, &group, WF_CPU_SPLIT, 3));
    CHECK(WfAddSection(&plan, &group, WF_CPU_SPLIT, 4));
    CHECK(!WfAddSection(&plan, &group, WF_PAGING_SPLIT, 4));
    CHECK(WfAddSection(&plan, &group, 1, 256));
    CHECK(!WfAddSection(&plan, &group, WF_CPU_SPLIT, 4));
    CHECK(WfAddSection(&plan, &group, WF_PAGING_SPLIT, 4));
    CHECK(!WfLayoutBytes(&plan));
    CHECK(WfAddSection(&plan, &group, 1, 128));
    CHECK(!WfAddSection(&plan, &group, WF_PAGING_SPLIT, 4));
    CHECK(WfLayoutBytes(&plan) == WF_GROUP_LIMIT * WF_SECTION_LIMIT + 384);
    plan.count[WfUmac] = WF_GROUP_LIMIT + 1;
    CHECK(!WfLayoutBytes(&plan));
    return 0;
}

static int AllocationTests(void)
{
    WF_BOOT boot = {0};
    TEST_POOL pool = {0};
    WF_ALLOCATOR a = TestAllocator(&pool);
    // Observed section counts, synthetic lengths. Fail every reservation in turn.
    WF_LAYOUT plan = {{15, 17, 26}, {{0}}};
    for (unsigned g = 0; g < WfGroups; ++g)
        for (unsigned i = 0; i < plan.count[g]; ++i)
            plan.bytes[g][i] = WF_SECTION_LIMIT;
    for (unsigned failure = 1; failure <= 58; ++failure) {
        memset(&pool, 0, sizeof(pool));
        pool.failAt = failure;
        CHECK(!WfReserve(&boot, &plan, &a));
        CHECK(!pool.invalid && !pool.live && pool.releases == failure - 1);
        CHECK(boot.phase == WfIdle && !boot.count && !boot.epoch);
    }
    // Null, misaligned, overlapping, out-of-range and wrapping mappings.
    const WF_U64 invalid[] = {0, 1, WF_SECTION_LIMIT, WF_SECTION_LIMIT + 256,
        0xffffff00ULL, 0x100000000ULL, ~255ULL};
    for (unsigned i = 0; i < ARRAYSIZE(invalid); ++i) {
        memset(&pool, 0, sizeof(pool));
        pool.overrideSecond = 1;
        pool.overrideAddress = invalid[i];
        if (invalid[i] == ~255ULL) a.lastAddress = ~0ULL;
        CHECK(!WfReserve(&boot, &plan, &a));
        CHECK(!pool.invalid && !pool.live && pool.releases == 2);
    }
    memset(&pool, 0, sizeof(pool));
    pool.wrongSize = 1;
    CHECK(!WfReserve(&boot, &plan, &a) && pool.releases == 1 && !pool.live);
    memset(&pool, 0, sizeof(pool));
    a.alignment = 3;
    CHECK(!WfReserve(&boot, &plan, &a) && !pool.attempts);
    a = TestAllocator(&pool);
    boot.epoch = ~0ULL;
    CHECK(!WfReserve(&boot, &plan, &a) && !pool.attempts);
    boot.epoch = 0;
    CHECK(WfReserve(&boot, &plan, &a) && pool.live == 58);
    CHECK(!WfReserve(&boot, &plan, &a));
    WF_U64 old = boot.epoch;
    CHECK(WfStop(&boot, old) && !pool.live && boot.phase == WfIdle);
    memset(&pool, 0, sizeof(pool));
    CHECK(WfReserve(&boot, &plan, &a));
    WF_U64 id = boot.epoch;
    CHECK(id != old && !WfArm(&boot, old) && WfArm(&boot, id));
    CHECK(WfNotify(&boot, old, WF_EVENT_ERROR) == WfIgnored);
    CHECK(WfNotify(&boot, id, WF_EVENT_ALIVE) == WfWakeWorker);
    CHECK(WfNotify(&boot, id, WF_EVENT_ALIVE) == WfCoalesced);
    CHECK(!WfDrain(&boot, old) && !WfStop(&boot, old) && pool.live == 58);
    CHECK(WfDrain(&boot, id) && boot.phase == WfOnline && pool.live == 26);
    CHECK(!WfDrain(&boot, id) && WfNotify(&boot, id, WF_EVENT_TIMEOUT) == WfIgnored);
    for (unsigned i = 0; i < 58; ++i) CHECK(!!pool.used[i] == (i >= 32));
    CHECK(WfNotify(&boot, id, WF_EVENT_ERROR) == WfWakeWorker);
    CHECK(WfDrain(&boot, id) && boot.phase == WfStopping);
    CHECK(!WfReclaim(&boot, old, 1, 1) && pool.live == 26);
    CHECK(WfReclaim(&boot, id, 1, 1) && !pool.live && !pool.invalid && pool.releases == 58);
    CHECK(!WfReclaim(&boot, id, 1, 1));
    return 0;
}

// Enumerate every five-step ordering of six logical operations. This checks
// serialization invariants, not kernel-level ISR or DMA concurrency.
static int OrderingTests(void)
{
    const WF_LAYOUT plan = {{1, 1, 1}, {{64}, {64}, {64}}};
    for (unsigned order = 0; order < 7776; ++order) {
        TEST_POOL pool = {0};
        WF_ALLOCATOR a = TestAllocator(&pool);
        WF_BOOT boot = {0};
        CHECK(WfReserve(&boot, &plan, &a) && WfArm(&boot, boot.epoch));
        WF_U64 id = boot.epoch;
        unsigned ops = order;
        for (unsigned step = 0; step < 5; ++step, ops /= 6) {
            unsigned before = pool.live, pending = boot.pending;
            WF_PHASE phase = boot.phase;
            switch (ops % 6) {
            case 0: WfNotify(&boot, id, WF_EVENT_ALIVE); break;
            case 1: WfNotify(&boot, id, WF_EVENT_ERROR); break;
            case 2: WfNotify(&boot, id, WF_EVENT_TIMEOUT); break;
            case 3:
                WfDrain(&boot, id);
                if (pending & (WF_EVENT_ERROR | WF_EVENT_TIMEOUT)) {
                    CHECK(boot.phase == WfStopping && pool.live == before);
                }
                break;
            case 4: WfStop(&boot, id); break;
            case 5: WfNotify(&boot, id, 0x80000000u); break;
            }
            CHECK(phase != WfStopping || boot.phase == WfStopping);
            CHECK(!WfReclaim(&boot, id, 1, 0) && !WfReclaim(&boot, id, 0, 1));
            CHECK(pool.used[2] && !pool.invalid);
            CHECK(pool.live == before || (phase == WfWaiting && boot.phase == WfOnline &&
                pending == WF_EVENT_ALIVE && pool.live == 1));
        }
        CHECK(WfStop(&boot, id) && WfReclaim(&boot, id, 1, 1));
        CHECK(!pool.live && !pool.invalid && pool.releases == 3 && !boot.pending);
    }
    return 0;
}

static int BootTests(void)
{
    CHECK(LayoutTests() == 0);
    CHECK(AllocationTests() == 0);
    CHECK(OrderingTests() == 0);
    puts("PASS: 58 allocation failures and 7776 startup event orderings. Synthetic memory only.");
    return 0;
}
