/*
 * test_copypageoff_offline.c - Offline unit tests for LsAccel 1.1.16 / 1.1.17 CPU-fallback
 *                              shared-VRAM pageoff decision, unlocked-DMA outcome & seed race,
 *                              and holdback state machine.
 *
 * Tests exact production logic in ls-accel/ls_copypageoff.h:
 *   1. lsCopyPageoffDecide(): all combinations of hasRes, resType, resFlags, isScanout,
 *      valid[0] (SysMem valid), valid[6] (shared VRAM newest).
 *   2. lsCopyPageoffReadyFromOutcome() & lsCopyPageoffShouldMarkValid():
 *      - OK and NOT_FOUND immediately ready (0 bogus skips on non-shared surfaces)
 *      - ERROR enters holdback
 *      - seed match vs concurrent SURF_DIRTY seed bump during unlocked DMA
 *   3. lsCopyPageoffStep(): normal ready reset, holdback up to LS_COPY_PAGEOFF_MAX_HELD (4),
 *      safety release on 5th consecutive miss, recovery reset.
 *   4. End-to-end simulation of dual-display 8-bit login screen (l10r on depth 0):
 *      - dirty shared VRAM (valid0=0, valid6=1) -> unlocked DMA pageoff -> valid0=1 -> non-zero SysMem
 *      - subsequent static frame (valid0=1, valid6=1) -> skips redundant DMA pageoff
 *      - concurrent GPU dirty during unlocked DMA -> seed moves -> valid0 NOT stamped -> next frame pulls newer pixels
 *      - non-shared surface (NOT_FOUND) -> proceeds directly with 0 skips
 *      - transient DMA error -> holds previous frame without drawing black, recovers cleanly
 */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>

#include "ls_copypageoff.h"

static void test_decide_matrix(void) {
    /* Primary bug case: non-scanout 0xc0 IOSurface, SysMem stale/zero, shared VRAM newest */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, 0x0000u, 0x0001u) == LS_CP_NEED_PAGEOFF);
    /* Higher bits in valid0/valid6 must not mask plane 0 check */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, 0x0002u, 0x0003u) == LS_CP_NEED_PAGEOFF);

    /* Already paged off / SysMem valid -> no redundant pageoff */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, 0x0001u, 0x0001u) == LS_CP_ALREADY_READY);
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, 0x0001u, 0x0000u) == LS_CP_ALREADY_READY);

    /* Never dirtied in shared VRAM -> must NOT pageoff (would risk clobbering CPU pixels) */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, 0x0000u, 0x0000u) == LS_CP_ALREADY_READY);
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, 0x0000u, 0x0002u) == LS_CP_ALREADY_READY);

    /* Guardrails: missing resource, wrong type, invalid/purgeable bit15, scanout resource */
    assert(lsCopyPageoffDecide(0, 0xc0u, 0u, 0, 0x0000u, 0x0001u) == LS_CP_ALREADY_READY);
    assert(lsCopyPageoffDecide(1, 0x40u, 0u, 0, 0x0000u, 0x0001u) == LS_CP_ALREADY_READY);
    assert(lsCopyPageoffDecide(1, 0xc0u, 0x8000u, 0, 0x0000u, 0x0001u) == LS_CP_ALREADY_READY);
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 1, 0x0000u, 0x0001u) == LS_CP_ALREADY_READY);

    printf("[PASS] test_decide_matrix\n");
}

static void test_outcome_and_seed_guard(void) {
    assert(lsCopyPageoffReadyFromOutcome(LS_CPO_OK) == 1);
    assert(lsCopyPageoffReadyFromOutcome(LS_CPO_NOT_FOUND) == 1);
    assert(lsCopyPageoffReadyFromOutcome(LS_CPO_ERROR) == 0);

    assert(lsCopyPageoffShouldMarkValid(42u, 42u, 7u, 7u) == 1);
    /* CPU lock seed advance blocks stale valid[0] stamp */
    assert(lsCopyPageoffShouldMarkValid(42u, 43u, 7u, 7u) == 0);
    assert(lsCopyPageoffShouldMarkValid(0xFFFFFFFFu, 0u, 7u, 7u) == 0);
    /* Concurrent SURF_DIRTY fDirtySeq advance (even with unchanged lock seed) blocks stamp */
    assert(lsCopyPageoffShouldMarkValid(42u, 42u, 7u, 8u) == 0);
    assert(lsCopyPageoffShouldMarkValid(42u, 42u, 0xFFFFFFFFu, 0u) == 0);

    printf("[PASS] test_outcome_and_seed_guard\n");
}

static void test_holdback_policy(void) {
    uint32_t held = 0u;

    /* Ready always proceeds and resets held count */
    held = 3u;
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(held == 0u);

    /* Consecutive misses: hold frames 1..4, release on frame 5 to prevent panel freeze */
    for (uint32_t i = 1u; i <= LS_COPY_PAGEOFF_MAX_HELD; i++) {
        assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
        assert(held == i);
    }
    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(held == 0u);

    /* Recovery after partial holdback */
    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    assert(held == 2u);
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(held == 0u);

    /* NULL heldCount or maxHeld == 0 always proceeds */
    assert(lsCopyPageoffStep(0, NULL, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(lsCopyPageoffStep(0, &held, 0u) == 1);

    printf("[PASS] test_holdback_policy\n");
}

static void test_login_screen_unlocked_dma_simulation(void) {
    uint16_t valid0 = 0u, valid6 = 0u;
    uint32_t seed = 10u, dirtySeq = 0u;
    uint32_t vramPixel = 0u, sysmemPixel = 0u, panelPixel = 0u;
    uint32_t held = 0u, pageoffCalls = 0u, skips = 0u;

    /* Frame 1: WindowServer draws 10-bit l10r login box into 2D tiled shared VRAM
     * and marks dirty (valid6 |= 1, valid0 &= ~1, fDirtySeq++); SysMem remains 0! */
    vramPixel = 0x3FF12345u;
    valid6 |= 1u;
    valid0 &= (uint16_t)~1u;
    dirtySeq++;

    /* Phase 1: check under short lsFamLock -> NEED_PAGEOFF, capture seed & dirtySeq */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_NEED_PAGEOFF);
    uint32_t seedBefore = seed, dirtySeqBefore = dirtySeq;
    /* Phase 2: unlocked DMA succeeds -> Phase 3: unchanged -> stamp valid0 |= 1 */
    sysmemPixel = vramPixel;
    pageoffCalls++;
    if (lsCopyPageoffShouldMarkValid(seedBefore, seed, dirtySeqBefore, dirtySeq)) valid0 |= 1u;
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_OK), &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF12345u && (valid0 & 1u) == 1u && pageoffCalls == 1u);

    /* Frame 2: static login screen -> valid0 already set -> 0 extra DMA */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_ALREADY_READY);
    assert(pageoffCalls == 1u);

    /* Frame 3: GPU renders new frame -> while unlocked DMA is in flight, WindowServer
     * concurrently submits SURF_DIRTY (fDirtySeq++ without bumping CPU lock seed). Current
     * frame still presents coherent pixels, AND Phase 3 refuses to stamp valid0=1! */
    vramPixel = 0x3FF55555u;
    valid6 |= 1u;
    valid0 &= (uint16_t)~1u;
    dirtySeq++;
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_NEED_PAGEOFF);
    seedBefore = seed;
    dirtySeqBefore = dirtySeq;
    sysmemPixel = vramPixel;
    pageoffCalls++;
    /* Concurrent newer SURF_DIRTY arrives before Phase 3 (seed unchanged, dirtySeq++) */
    vramPixel = 0x3FF99999u;
    dirtySeq++;
    if (lsCopyPageoffShouldMarkValid(seedBefore, seed, dirtySeqBefore, dirtySeq)) valid0 |= 1u;
    assert((valid0 & 1u) == 0u); /* NOT stamped over newer dirty */
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_OK), &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF55555u);

    /* Frame 4: next present sees valid0 == 0 and pulls 0x3FF99999 cleanly */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_NEED_PAGEOFF);
    seedBefore = seed;
    dirtySeqBefore = dirtySeq;
    sysmemPixel = vramPixel;
    pageoffCalls++;
    if (lsCopyPageoffShouldMarkValid(seedBefore, seed, dirtySeqBefore, dirtySeq)) valid0 |= 1u;
    assert((valid0 & 1u) == 1u);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF99999u && pageoffCalls == 3u && skips == 0u);

    /* Frame 5: non-shared surface (valid6=1 from IOAccel, LsDRM returns NOT_FOUND) -> 0 skips! */
    valid0 = 0u; valid6 = 1u;
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_NEED_PAGEOFF);
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_NOT_FOUND), &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(held == 0u && skips == 0u);

    /* Frame 6: transient DMA error -> hold previous frame without black flash */
    assert(lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(LS_CPO_ERROR), &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    skips++;
    assert(held == 1u && skips == 1u && panelPixel == 0x3FF99999u);

    printf("[PASS] test_login_screen_unlocked_dma_simulation\n");
}

int main(void) {
    test_decide_matrix();
    test_outcome_and_seed_guard();
    test_holdback_policy();
    test_login_screen_unlocked_dma_simulation();
    printf("ALL test_copypageoff_offline CHECKS PASSED (4/4)\n");
    return 0;
}
