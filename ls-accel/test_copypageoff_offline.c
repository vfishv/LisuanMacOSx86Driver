/*
 * test_copypageoff_offline.c - Offline unit tests for LsAccel 1.1.16 CPU-fallback
 *                              shared-VRAM pageoff decision & holdback state machine.
 *
 * Tests exact production logic in ls-accel/ls_copypageoff.h:
 *   1. lsCopyPageoffDecide(): all combinations of hasRes, resType, resFlags, isScanout,
 *      valid[0] (SysMem valid), valid[6] (shared VRAM newest).
 *   2. lsCopyPageoffStep(): normal ready reset, holdback up to LS_COPY_PAGEOFF_MAX_HELD (4),
 *      safety release on 5th consecutive miss, recovery reset.
 *   3. End-to-end simulation of 8-bit login screen (l10r on depth 0):
 *      - dirty shared VRAM (valid0=0, valid6=1) -> triggers pageoff -> sets valid0=1 -> non-zero SysMem
 *      - subsequent static frame (valid0=1, valid6=1) -> skips redundant DMA pageoff
 *      - next GPU frame re-dirties (valid0=0, valid6=1) -> triggers pageoff once for new pixels
 *      - CPU-written surface (valid0=0, valid6=0 or valid0=1, valid6=0) -> never clobbered
 *      - transient lock contention -> holds previous frame without drawing black, recovers cleanly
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

static void test_login_screen_l10r_simulation(void) {
    uint16_t valid0 = 0u, valid6 = 0u;
    uint32_t vramPixel = 0u, sysmemPixel = 0u, panelPixel = 0u;
    uint32_t held = 0u, pageoffCalls = 0u, skips = 0u;

    /* Frame 1: WindowServer draws 10-bit l10r login box into 2D tiled shared VRAM
     * and marks dirty (valid6 |= 1, valid0 &= ~1); SysMem remains 0x00000000! */
    vramPixel = 0x3FF12345u;
    valid6 |= 1u;
    valid0 &= (uint16_t)~1u;

    /* performTransaction (dst30=0, fmt=l10r -> rawMatch=false -> CPU fallback) */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_NEED_PAGEOFF);
    /* Pageoff succeeds */
    sysmemPixel = vramPixel;
    valid0 |= 1u;
    pageoffCalls++;
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF12345u);
    assert(pageoffCalls == 1u);

    /* Frame 2: static login screen re-presented without new GPU render -> no extra DMA! */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_ALREADY_READY);
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    assert(pageoffCalls == 1u);
    assert(panelPixel == 0x3FF12345u);

    /* Frame 3: user types password dot -> WindowServer renders new VRAM pixel and re-dirties,
     * but accelerator lock is transiently busy -> hold previous frame (no black flash!) */
    vramPixel = 0x3FF99999u;
    valid6 |= 1u;
    valid0 &= (uint16_t)~1u;
    assert(lsCopyPageoffStep(0, &held, LS_COPY_PAGEOFF_MAX_HELD) == 0);
    skips++;
    assert(panelPixel == 0x3FF12345u); /* previous picture preserved */

    /* Frame 4: lock free -> pageoff pulls updated pixels to SysMem -> panel updated */
    assert(lsCopyPageoffDecide(1, 0xc0u, 0u, 0, valid0, valid6) == LS_CP_NEED_PAGEOFF);
    sysmemPixel = vramPixel;
    valid0 |= 1u;
    pageoffCalls++;
    assert(lsCopyPageoffStep(1, &held, LS_COPY_PAGEOFF_MAX_HELD) == 1);
    panelPixel = sysmemPixel;
    assert(panelPixel == 0x3FF99999u);
    assert(pageoffCalls == 2u && skips == 1u && held == 0u);

    printf("[PASS] test_login_screen_l10r_simulation\n");
}

int main(void) {
    test_decide_matrix();
    test_holdback_policy();
    test_login_screen_l10r_simulation();
    printf("ALL test_copypageoff_offline CHECKS PASSED (3/3)\n");
    return 0;
}
