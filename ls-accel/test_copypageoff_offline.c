/*
 * test_copypageoff_offline.c - Offline unit tests for LsAccel 1.1.18 zero-lsFamLock
 *                              LsCopyDirtyTable, unlocked-DMA outcome & race handling,
 *                              and holdback state machine.
 *
 * Tests exact production logic in ls-accel/ls_copypageoff.h:
 *   1. test_dirty_table_basics_and_collisions:
 *      - mark, check, update, clear, clearAll
 *      - Knuth Algorithm R backward-shift deletion under forced hash collisions
 *        (every surviving key must stay findable across wraparound boundaries)
 *   2. test_dirty_table_seed_and_gen_races:
 *      - CPU IOSurfaceUnlock seed bump invalidates GPU-dirty entry (no CPU pixel clobber)
 *      - concurrent SURF_DIRTY during unlocked DMA advances gen -> clearIfGen preserves dirty
 *      - 32-bit seq wraparound skips 0 and keeps oldest-age eviction exact
 *   3. test_dirty_table_eviction_at_max_live:
 *      - inserting > LS_COPY_DIRTY_MAX_LIVE (1536) surfaces caps count at 1536,
 *        evicts strictly oldest-gen entries, and never evicts active display surfaces
 *   4. test_outcome_and_holdback_policy:
 *      - OK and NOT_FOUND -> ready immediately (0 bogus skips)
 *      - ERROR -> hold frames 1..4, safety release on 5th miss, recovery reset
 *   5. test_login_screen_zero_famlock_simulation:
 *      - end-to-end dual-head 8-bit login screen (l10r on depth 0) with 0 lsFamLock calls,
 *        concurrent SURF_DIRTY during DMA, static frame skip, NOT_FOUND, resource free,
 *        CPU overwrite, and transient DMA error holdback
 */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "ls_copypageoff.h"

static void test_dirty_table_basics_and_collisions(void) {
    LsCopyDirtyTable t;
    memset(&t, 0, sizeof(t));

    /* Empty table & sid == 0 guard */
    uint32_t gen = 123u;
    assert(lsCopyDirtyMark(&t, 0u, 1u) == 0u);
    assert(lsCopyDirtyCheck(&t, 0u, 1u, &gen) == LS_CP_ALREADY_READY && gen == 0u);
    assert(lsCopyDirtyCheck(&t, 0x42u, 1u, &gen) == LS_CP_ALREADY_READY && gen == 0u);

    /* Basic mark -> check -> clear */
    uint32_t g1 = lsCopyDirtyMark(&t, 0x101u, 5u);
    assert(g1 == 1u && t.count == 1u);
    assert(lsCopyDirtyCheck(&t, 0x101u, 5u, &gen) == LS_CP_NEED_PAGEOFF && gen == g1);
    assert(lsCopyDirtyClear(&t, 0x101u) == 1 && t.count == 0u);
    assert(lsCopyDirtyClear(&t, 0x101u) == 0);
    assert(lsCopyDirtyCheck(&t, 0x101u, 5u, &gen) == LS_CP_ALREADY_READY);

    /* Force heavy collisions specifically landing near the wraparound boundary (bucket 2046/2047) */
    uint32_t keys[64];
    uint32_t nKeys = 0u;
    for (uint32_t sid = 1u; nKeys < 64u && sid < 1000000u; sid++) {
        uint32_t h = lsCopyDirtyHash(sid);
        if (h == LS_COPY_DIRTY_CAP - 2u || h == LS_COPY_DIRTY_CAP - 1u || h == 0u) {
            keys[nKeys++] = sid;
        }
    }
    assert(nKeys == 64u);

    for (uint32_t i = 0u; i < nKeys; i++) {
        uint32_t g = lsCopyDirtyMark(&t, keys[i], 100u + i);
        assert(g != 0u);
    }
    assert(t.count == nKeys);

    /* Delete every even-indexed colliding key; every odd-indexed key must remain findable */
    for (uint32_t i = 0u; i < nKeys; i += 2u) {
        assert(lsCopyDirtyClear(&t, keys[i]) == 1);
    }
    assert(t.count == nKeys / 2u);
    for (uint32_t i = 0u; i < nKeys; i++) {
        enum LsCopyPageoffAction a = lsCopyDirtyCheck(&t, keys[i], 100u + i, &gen);
        if ((i & 1u) == 0u) {
            assert(a == LS_CP_ALREADY_READY && gen == 0u);
        } else {
            assert(a == LS_CP_NEED_PAGEOFF && gen != 0u);
        }
    }

    /* Delete remaining odd keys in reverse order -> count must return to 0 with all slots empty */
    for (int i = (int)nKeys - 1; i >= 0; i -= 2) {
        assert(lsCopyDirtyClear(&t, keys[i]) == 1);
    }
    assert(t.count == 0u);
    for (uint32_t i = 0u; i < LS_COPY_DIRTY_CAP; i++) {
        assert(t.slots[i].sid == 0u);
    }

    printf("[PASS] test_dirty_table_basics_and_collisions\n");
}

static void test_dirty_table_seed_and_gen_races(void) {
    LsCopyDirtyTable t;
    memset(&t, 0, sizeof(t));

    /* CPU IOSurfaceUnlock advances seed -> stale GPU-dirty entry auto-cleared */
    uint32_t g1 = lsCopyDirtyMark(&t, 0x200u, 10u);
    assert(g1 == 1u && t.count == 1u);
    uint32_t gen = 0u;
    assert(lsCopyDirtyCheck(&t, 0x200u, 11u, &gen) == LS_CP_ALREADY_READY);
    assert(gen == 0u && t.count == 0u);

    /* Concurrent SURF_DIRTY advances gen during DMA -> clearIfGen must NOT clear newer dirty */
    uint32_t g2 = lsCopyDirtyMark(&t, 0x300u, 20u);
    assert(lsCopyDirtyCheck(&t, 0x300u, 20u, &gen) == LS_CP_NEED_PAGEOFF && gen == g2);
    uint32_t g3 = lsCopyDirtyMark(&t, 0x300u, 20u); /* same seed, newer GPU commit */
    assert(g3 > g2);
    assert(lsCopyDirtyClearIfGen(&t, 0x300u, g2) == 0); /* refused! */
    assert(t.count == 1u);
    assert(lsCopyDirtyCheck(&t, 0x300u, 20u, &gen) == LS_CP_NEED_PAGEOFF && gen == g3);
    assert(lsCopyDirtyClearIfGen(&t, 0x300u, g3) == 1); /* now clears! */
    assert(t.count == 0u);

    /* 32-bit seq wraparound skips 0 */
    t.seq = 0xFFFFFFFEu;
    uint32_t gw1 = lsCopyDirtyMark(&t, 0x401u, 1u);
    uint32_t gw2 = lsCopyDirtyMark(&t, 0x402u, 1u);
    uint32_t gw3 = lsCopyDirtyMark(&t, 0x403u, 1u);
    assert(gw1 == 0xFFFFFFFFu && gw2 == 1u && gw3 == 2u);
    lsCopyDirtyClearAll(&t);
    assert(t.count == 0u);

    printf("[PASS] test_dirty_table_seed_and_gen_races\n");
}

static void test_dirty_table_eviction_at_max_live(void) {
    LsCopyDirtyTable t;
    memset(&t, 0, sizeof(t));

    /* Fill past LS_COPY_DIRTY_MAX_LIVE (1536) with 2000 distinct surfaces */
    for (uint32_t sid = 1u; sid <= 2000u; sid++) {
        uint32_t g = lsCopyDirtyMark(&t, sid, 7u);
        assert(g != 0u);
        /* Keep sid=1 refreshed as an active WindowServer display surface every 500 marks */
        if ((sid % 500u) == 0u) {
            (void)lsCopyDirtyMark(&t, 1u, 7u);
        }
    }
    assert(t.count == LS_COPY_DIRTY_MAX_LIVE);
    assert(t.evictions == 2000u - LS_COPY_DIRTY_MAX_LIVE);

    /* Active refreshed display surface (sid=1) and newest surfaces (1900..2000) MUST still be present */
    uint32_t gen = 0u;
    assert(lsCopyDirtyCheck(&t, 1u, 7u, &gen) == LS_CP_NEED_PAGEOFF && gen != 0u);
    for (uint32_t sid = 1900u; sid <= 2000u; sid++) {
        assert(lsCopyDirtyCheck(&t, sid, 7u, &gen) == LS_CP_NEED_PAGEOFF && gen != 0u);
    }
    /* Oldest unrefreshed surfaces (sid=2..100) MUST have been evicted */
    for (uint32_t sid = 2u; sid <= 100u; sid++) {
        assert(lsCopyDirtyCheck(&t, sid, 7u, &gen) == LS_CP_ALREADY_READY);
    }

    printf("[PASS] test_dirty_table_eviction_at_max_live (evictions=%u)\n", t.evictions);
}

static void test_outcome_and_holdback_policy(void) {
    assert(lsCopyPageoffReadyFromOutcome(LS_CPO_OK) == 1);
    assert(lsCopyPageoffReadyFromOutcome(LS_CPO_NOT_FOUND) == 1);
    assert(lsCopyPageoffReadyFromOutcome(LS_CPO_ERROR) == 0);

    uint32_t held = 3u;
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1 && held == 0u);

    for (uint32_t i = 1u; i <= LS_COPY_PAGEOFF_MAX_HELD; i++) {
        assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
        assert(held == i);
    }
    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1 && held == 0u);

    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    assert(held == 2u);
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1 && held == 0u);

    assert(lsCopyPageoffStep(0, NULL, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(lsCopyPageoffStep(0, &held, 0u) == 1);

    printf("[PASS] test_outcome_and_holdback_policy\n");
}

static void test_login_screen_zero_famlock_simulation(void) {
    LsCopyDirtyTable dirty;
    memset(&dirty, 0, sizeof(dirty));

    const uint32_t kSurf = 0x1a2bu;
    uint32_t seed = 10u;
    uint32_t vramPixel = 0u, sysmemPixel = 0u, panelPixel = 0u;
    uint32_t held = 0u, pageoffCalls = 0u, skips = 0u;

    /* Frame 1: WindowServer renders 10-bit l10r login screen into 2D tiled shared VRAM
     * and calls SURF_DIRTY (SysMem stays 0 until pageoff). */
    vramPixel = 0x3FF12345u;
    (void)lsCopyDirtyMark(&dirty, kSurf, seed);

    uint32_t genBefore = 0u;
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_NEED_PAGEOFF);
    /* Unlocked DMA pageoff (zero lsFamLock!) */
    sysmemPixel = vramPixel;
    pageoffCalls++;
    assert(lsCopyDirtyClearIfGen(&dirty, kSurf, genBefore) == 1);
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_OK), &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF12345u && pageoffCalls == 1u && skips == 0u);

    /* Frame 2: Static login screen -> not in dirty table -> 0 DMA, 0 skips */
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_ALREADY_READY);
    assert(pageoffCalls == 1u);

    /* Frame 3: Concurrent SURF_DIRTY arrives during unlocked DMA -> gen advances -> stays dirty */
    vramPixel = 0x3FF55555u;
    (void)lsCopyDirtyMark(&dirty, kSurf, seed);
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_NEED_PAGEOFF);
    sysmemPixel = vramPixel;
    pageoffCalls++;
    /* Newer GPU render lands before Phase 3 clearIfGen */
    vramPixel = 0x3FF99999u;
    (void)lsCopyDirtyMark(&dirty, kSurf, seed);
    assert(lsCopyDirtyClearIfGen(&dirty, kSurf, genBefore) == 0);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF55555u);

    /* Frame 4: Next present pulls 0x3FF99999 cleanly */
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_NEED_PAGEOFF);
    sysmemPixel = vramPixel;
    pageoffCalls++;
    assert(lsCopyDirtyClearIfGen(&dirty, kSurf, genBefore) == 1);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF99999u && pageoffCalls == 3u && skips == 0u);

    /* Frame 5: CPU IOSurfaceUnlock writes new pixels (seed++) -> must NOT overwrite with old VRAM */
    vramPixel = 0x3FF00001u;
    (void)lsCopyDirtyMark(&dirty, kSurf, seed);
    sysmemPixel = 0x3FF77777u;
    seed++;
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_ALREADY_READY);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF77777u && pageoffCalls == 3u);

    /* Frame 6: Surface not in LsDRM shared_surfs (NOT_FOUND) -> cleared & proceeds with 0 skips */
    (void)lsCopyDirtyMark(&dirty, kSurf, seed);
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_NEED_PAGEOFF);
    assert(lsCopyDirtyClearIfGen(&dirty, kSurf, genBefore) == 1);
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_NOT_FOUND), &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(held == 0u && skips == 0u);

    /* Frame 7: Transient DMA error -> holds previous frame without black flash */
    (void)lsCopyDirtyMark(&dirty, kSurf, seed);
    assert(lsCopyDirtyCheck(&dirty, kSurf, seed, &genBefore) == LS_CP_NEED_PAGEOFF);
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_ERROR), &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    skips++;
    assert(held == 1u && skips == 1u && panelPixel == 0x3FF77777u);

    /* Resource free clears leftover dirty entry */
    assert(lsCopyDirtyClear(&dirty, kSurf) == 1 && dirty.count == 0u);

    printf("[PASS] test_login_screen_zero_famlock_simulation\n");
}

int main(void) {
    test_dirty_table_basics_and_collisions();
    test_dirty_table_seed_and_gen_races();
    test_dirty_table_eviction_at_max_live();
    test_outcome_and_holdback_policy();
    test_login_screen_zero_famlock_simulation();
    printf("ALL test_copypageoff_offline CHECKS PASSED (5/5)\n");
    return 0;
}
