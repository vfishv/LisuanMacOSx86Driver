/*
 * ls_copypageoff.h - Pure-C dirty-surface table, decision & holdback state machine for
 *                    LsVkDisplayPipe CPU-fallback shared-VRAM pageoff (LsAccel 1.1.16–1.1.18).
 *
 * Grounded in:
 *   - IOAcceleratorFamily2 (KDK 26.7.3_25G342) disassembly:
 *       IOAccelDisplayPipeUserClient2::transactionEnd (0x51258 -> 0x51456 -> 0x4b1d5)
 *       holds lsFamLock (accel+0x88) while blocking on pipe->fWorkLoop, while
 *       IOAccelDisplayPipe::event_interrupt_gated (0x4c896 -> 0x4ca2a) runs INSIDE
 *       pipe->fWorkLoop and calls performTransaction(). Therefore performTransaction()
 *       MUST NEVER acquire lsFamLock (AB-BA lock inversion!).
 *   - LsDRMPageoffSurface (ls-drm/lsdrm.cpp:3430-3533): needs only (surface_id, md),
 *     completely independent of lsFamLock.
 *   - NullMoth nvidia-macos-driver/kexts/NVRM/accel/nvrm-accel.cpp:1545-1546, 1737-1740,
 *     2040-2066 (nvSVPend IOSimpleLock dirty table), 2683-2710.
 *
 * Kept header-only with zero kernel dependencies so test_copypageoff_offline.c
 * compiles and tests the exact production logic on the host.
 */
#ifndef LS_COPYPAGEOFF_H
#define LS_COPYPAGEOFF_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_COPY_PAGEOFF_MAX_HELD 4u
#define LS_COPY_DIRTY_CAP        2048u /* power of 2; ~24 KB static footprint */
#define LS_COPY_DIRTY_MASK       (LS_COPY_DIRTY_CAP - 1u)
#define LS_COPY_DIRTY_MAX_LIVE   1536u /* <=75% load factor -> guaranteed >=512 empty slots */

enum LsCopyPageoffAction {
    LS_CP_ALREADY_READY = 0, /* SysMem already valid or surface not dirty in shared VRAM */
    LS_CP_NEED_PAGEOFF  = 1  /* Surface was dirtied in shared VRAM and seed unchanged */
};

enum LsCopyPageoffOutcome {
    LS_CPO_OK        = 0, /* LsDRMPageoffSurface DMA succeeded */
    LS_CPO_NOT_FOUND = 1, /* Surface not in LsDRM shared_surfs -> SysMem is already canonical */
    LS_CPO_ERROR     = 2  /* Transient busy/timeout/DMA error -> hold back up to MAX_HELD */
};

typedef struct LsCopyDirtySlot {
    uint32_t sid;   /* 0 = empty */
    uint32_t gen;   /* monotonic sequence from LsCopyDirtyTable::seq (always >= 1) */
    uint32_t seed;  /* IOSurface::getLockSeed() observed at SURF_DIRTY */
} LsCopyDirtySlot;

typedef struct LsCopyDirtyTable {
    LsCopyDirtySlot slots[LS_COPY_DIRTY_CAP];
    uint32_t        count;
    uint32_t        seq;
    uint32_t        evictions;
} LsCopyDirtyTable;

static inline uint32_t lsCopyDirtyHash(uint32_t sid)
{
    return ((sid * 2654435761u) >> 21) & LS_COPY_DIRTY_MASK;
}

/* Knuth Algorithm R backward-shift deletion (zero tombstones, preserves probe chains). */
static inline void lsCopyDirtyRemoveAt(LsCopyDirtyTable *t, uint32_t hole)
{
    uint32_t cur = hole;
    for (;;) {
        cur = (cur + 1u) & LS_COPY_DIRTY_MASK;
        if (t->slots[cur].sid == 0u) {
            break;
        }
        uint32_t home = lsCopyDirtyHash(t->slots[cur].sid);
        if (((hole - home) & LS_COPY_DIRTY_MASK) < ((cur - home) & LS_COPY_DIRTY_MASK)) {
            t->slots[hole] = t->slots[cur];
            hole = cur;
        }
    }
    t->slots[hole].sid  = 0u;
    t->slots[hole].gen  = 0u;
    t->slots[hole].seed = 0u;
    if (t->count > 0u) t->count--;
}

/* Evict the single oldest-generation entry when table reaches LS_COPY_DIRTY_MAX_LIVE. */
static inline void lsCopyDirtyEvictOldest(LsCopyDirtyTable *t)
{
    uint32_t bestIdx = LS_COPY_DIRTY_CAP;
    uint32_t bestAge = 0u;
    for (uint32_t i = 0u; i < LS_COPY_DIRTY_CAP; i++) {
        if (t->slots[i].sid == 0u) continue;
        uint32_t age = (uint32_t)(t->seq - t->slots[i].gen);
        if (bestIdx == LS_COPY_DIRTY_CAP || age > bestAge) {
            bestIdx = i;
            bestAge = age;
        }
    }
    if (bestIdx < LS_COPY_DIRTY_CAP) {
        lsCopyDirtyRemoveAt(t, bestIdx);
        t->evictions++;
    }
}

/* Record that surface_id has newer GPU-written pixels in shared VRAM at lock seed `seed`.
 * Returns the assigned generation (>= 1), or 0 if sid == 0. */
static inline uint32_t lsCopyDirtyMark(LsCopyDirtyTable *t, uint32_t sid, uint32_t seed)
{
    if (!t || !sid) return 0u;
    if (++t->seq == 0u) t->seq = 1u;
    const uint32_t gen = t->seq;

    uint32_t idx = lsCopyDirtyHash(sid);
    for (uint32_t probe = 0u; probe < LS_COPY_DIRTY_CAP; probe++) {
        uint32_t curSid = t->slots[idx].sid;
        if (curSid == sid) {
            t->slots[idx].gen  = gen;
            t->slots[idx].seed = seed;
            return gen;
        }
        if (curSid == 0u) {
            if (t->count >= LS_COPY_DIRTY_MAX_LIVE) {
                lsCopyDirtyEvictOldest(t);
                /* Re-probe from home after backward-shift eviction */
                idx = lsCopyDirtyHash(sid);
                while (t->slots[idx].sid != 0u) {
                    idx = (idx + 1u) & LS_COPY_DIRTY_MASK;
                }
            }
            t->slots[idx].sid  = sid;
            t->slots[idx].gen  = gen;
            t->slots[idx].seed = seed;
            t->count++;
            return gen;
        }
        idx = (idx + 1u) & LS_COPY_DIRTY_MASK;
    }
    return gen;
}

/* Check whether `sid` needs a shared-VRAM -> SysMem pageoff before CPU-fallback presentation.
 * - Not in table -> LS_CP_ALREADY_READY.
 * - In table, but curSeed != recorded seed -> CPU IOSurfaceUnlock overwrote SysMem after
 *   SURF_DIRTY, so SysMem is already newer -> remove stale entry and return LS_CP_ALREADY_READY.
 * - In table and curSeed == recorded seed -> store *outGen and return LS_CP_NEED_PAGEOFF. */
static inline enum LsCopyPageoffAction lsCopyDirtyCheck(
    LsCopyDirtyTable *t,
    uint32_t sid,
    uint32_t curSeed,
    uint32_t *outGen)
{
    if (outGen) *outGen = 0u;
    if (!t || !sid || t->count == 0u) return LS_CP_ALREADY_READY;

    uint32_t idx = lsCopyDirtyHash(sid);
    for (uint32_t probe = 0u; probe < LS_COPY_DIRTY_CAP; probe++) {
        uint32_t curSid = t->slots[idx].sid;
        if (curSid == 0u) return LS_CP_ALREADY_READY;
        if (curSid == sid) {
            if (t->slots[idx].seed != curSeed) {
                lsCopyDirtyRemoveAt(t, idx);
                return LS_CP_ALREADY_READY;
            }
            if (outGen) *outGen = t->slots[idx].gen;
            return LS_CP_NEED_PAGEOFF;
        }
        idx = (idx + 1u) & LS_COPY_DIRTY_MASK;
    }
    return LS_CP_ALREADY_READY;
}

/* After unlocked DMA completes, remove `sid` ONLY if its generation still matches `genBefore`.
 * If a concurrent newer SURF_DIRTY arrived during DMA, `gen` advanced -> keep dirty so the
 * next frame pulls the newer GPU pixels. Returns 1 if cleared, 0 otherwise. */
static inline int lsCopyDirtyClearIfGen(LsCopyDirtyTable *t, uint32_t sid, uint32_t genBefore)
{
    if (!t || !sid || !genBefore || t->count == 0u) return 0;

    uint32_t idx = lsCopyDirtyHash(sid);
    for (uint32_t probe = 0u; probe < LS_COPY_DIRTY_CAP; probe++) {
        uint32_t curSid = t->slots[idx].sid;
        if (curSid == 0u) return 0;
        if (curSid == sid) {
            if (t->slots[idx].gen == genBefore) {
                lsCopyDirtyRemoveAt(t, idx);
                return 1;
            }
            return 0;
        }
        idx = (idx + 1u) & LS_COPY_DIRTY_MASK;
    }
    return 0;
}

/* Unconditionally clear `sid` (e.g. LsVkResource::pageoff() succeeded or resource freed). */
static inline int lsCopyDirtyClear(LsCopyDirtyTable *t, uint32_t sid)
{
    if (!t || !sid || t->count == 0u) return 0;

    uint32_t idx = lsCopyDirtyHash(sid);
    for (uint32_t probe = 0u; probe < LS_COPY_DIRTY_CAP; probe++) {
        uint32_t curSid = t->slots[idx].sid;
        if (curSid == 0u) return 0;
        if (curSid == sid) {
            lsCopyDirtyRemoveAt(t, idx);
            return 1;
        }
        idx = (idx + 1u) & LS_COPY_DIRTY_MASK;
    }
    return 0;
}

static inline void lsCopyDirtyClearAll(LsCopyDirtyTable *t)
{
    if (!t) return;
    memset(t->slots, 0, sizeof(t->slots));
    t->count = 0u;
}

/* Map LsDRMPageoffSurface outcome to ready flag:
 *   - OK / NOT_FOUND -> ready = 1 (proceed immediately, zero bogus skips)
 *   - ERROR          -> ready = 0 (enter bounded holdback) */
static inline int lsCopyPageoffReadyFromOutcome(enum LsCopyPageoffOutcome outcome)
{
    return (outcome == LS_CPO_OK || outcome == LS_CPO_NOT_FOUND) ? 1 : 0;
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
