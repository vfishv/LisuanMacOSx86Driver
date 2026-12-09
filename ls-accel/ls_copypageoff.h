/*
 * ls_copypageoff.h - Pure-C decision & holdback state machine for LsVkDisplayPipe
 *                    CPU-fallback shared-VRAM pageoff (LsAccel 1.1.16 / 1.1.17).
 *
 * Grounded in NullMoth nvidia-macos-driver/kexts/NVRM/accel/nvrm-accel.cpp:1545-1546,
 * 1737-1740, 2683-2710 (nvAccelSurfCopyReady) and LsVkResource::pageoff() (lsaccel.cpp:2033-2081).
 *
 * Kept header-only with zero kernel dependencies so test_copypageoff_offline.c
 * compiles and tests the exact production decision logic on the host.
 */
#ifndef LS_COPYPAGEOFF_H
#define LS_COPYPAGEOFF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_COPY_PAGEOFF_MAX_HELD 4u

enum LsCopyPageoffAction {
    LS_CP_ALREADY_READY = 0, /* SysMem already valid or resource not backed by dirty shared VRAM */
    LS_CP_NEED_PAGEOFF  = 1  /* Non-scanout 0xc0 IOSurface with !(valid0 & 1) && (valid6 & 1) */
};

enum LsCopyPageoffOutcome {
    LS_CPO_OK        = 0, /* LsDRMPageoffSurface DMA succeeded */
    LS_CPO_NOT_FOUND = 1, /* Surface not in LsDRM shared_surfs -> SysMem is already canonical */
    LS_CPO_ERROR     = 2  /* Transient busy/timeout/DMA error -> hold back up to MAX_HELD */
};

/* Decide whether a CPU-fallback display frame needs a shared-VRAM -> SysMem pageoff.
 * Returns LS_CP_NEED_PAGEOFF only when the resource is a non-scanout IOSurface (type 0xc0,
 * flags bit15 clear) whose shared VRAM was marked newest (valid[6] & 1) while SysMem is
 * stale/empty (!(valid[0] & 1)). */
static inline enum LsCopyPageoffAction lsCopyPageoffDecide(
    int hasRes,
    uint8_t resType,
    uint32_t resFlags,
    int isScanout,
    uint16_t valid0,
    uint16_t valid6)
{
    if (!hasRes || isScanout || resType != 0xc0u || (resFlags & 0x8000u) != 0u) {
        return LS_CP_ALREADY_READY;
    }
    if ((valid0 & 1u) != 0u) {
        return LS_CP_ALREADY_READY;
    }
    if ((valid6 & 1u) == 0u) {
        return LS_CP_ALREADY_READY;
    }
    return LS_CP_NEED_PAGEOFF;
}

/* Map LsDRMPageoffSurface outcome to ready flag:
 *   - OK / NOT_FOUND -> ready = 1 (proceed immediately, zero bogus skips)
 *   - ERROR          -> ready = 0 (enter bounded holdback) */
static inline int lsCopyPageoffReadyFromOutcome(enum LsCopyPageoffOutcome outcome)
{
    return (outcome == LS_CPO_OK || outcome == LS_CPO_NOT_FOUND) ? 1 : 0;
}

/* After unlocked DMA completes, only stamp valid[0] |= 1 when neither IOSurface lock seed
 * (CPU IOSurfaceUnlock) nor the per-resource LS_ACCEL_SURF_DIRTY sequence counter advanced
 * during DMA. */
static inline int lsCopyPageoffShouldMarkValid(
    uint32_t seedBefore,
    uint32_t seedAfter,
    uint32_t dirtySeqBefore,
    uint32_t dirtySeqAfter)
{
    return (seedBefore == seedAfter && dirtySeqBefore == dirtySeqAfter) ? 1 : 0;
}

/* Per-pipe holdback step (matches nvrm-accel.cpp:2706-2709):
 *   - ready != 0: reset *heldCount = 0 and return 1 (proceed with mapSurface + present).
 *   - ready == 0: hold back up to maxHeld consecutive frames (return 0 -> keep previous
 *                 picture on panel instead of overwriting with stale/zero SysMem); on the
 *                 (maxHeld + 1)-th miss, reset *heldCount = 0 and return 1 so the panel
 *                 can never permanently freeze. */
static inline int lsCopyPageoffStep(int ready, uint32_t *heldCount, uint32_t maxHeld)
{
    if (ready) {
        if (heldCount) *heldCount = 0u;
        return 1;
    }
    if (!heldCount || maxHeld == 0u) {
        if (heldCount) *heldCount = 0u;
        return 1;
    }
    if (++(*heldCount) <= maxHeld) {
        return 0;
    }
    *heldCount = 0u;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* LS_COPYPAGEOFF_H */
