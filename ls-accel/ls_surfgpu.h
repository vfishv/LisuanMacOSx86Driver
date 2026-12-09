/*
 * ls_surfgpu.h - Per-IOSurfaceID GPU pending-write tracker for LsAccel.kext.
 *
 * Pure C/C++ table logic with no kernel dependencies so host unit tests can
 * exercise the exact same code path used inside LsVkAccel.
 *
 * Ported from NullMoth Systems' kexts/NVRM/accel/nvrm-accel.cpp (nvSurfMark / nvSurfWaitReady):
 *   Copyright (c) 2026 NullMoth Systems.
 *   SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#ifndef LS_SURFGPU_H
#define LS_SURFGPU_H

#include <stdint.h>

#define LS_SURF_PEND_CAP 32u

struct LsSurfPendingSlot {
    uint32_t id;
    uint32_t seq;
};

struct LsSurfPendingTable {
    struct LsSurfPendingSlot slots[LS_SURF_PEND_CAP];
    uint32_t seq;
};

/*
 * Mark surface `id` as pending (pending != 0) or ready (pending == 0).
 * Caller MUST hold the table lock.
 * Returns 1 when a previously pending entry was cleared (caller should wake waiters), 0 otherwise.
 */
static inline int lsSurfPendMark(struct LsSurfPendingTable *t, uint32_t id, int pending)
{
    if (!t || !id) return 0;
    uint32_t slot = LS_SURF_PEND_CAP;
    uint32_t oldest = 0u;
    for (uint32_t i = 0u; i < LS_SURF_PEND_CAP; i++) {
        if (t->slots[i].id == id) {
            slot = i;
            break;
        }
        if (slot == LS_SURF_PEND_CAP && t->slots[i].id == 0u) {
            slot = i;
        }
        if ((int32_t)(t->slots[i].seq - t->slots[oldest].seq) < 0) {
            oldest = i;
        }
    }
    if (pending) {
        if (slot == LS_SURF_PEND_CAP) {
            slot = oldest; /* >32 concurrent compositor surfaces: evict oldest mark */
        }
        t->slots[slot].id  = id;
        t->slots[slot].seq = ++t->seq;
        return 0;
    }
    if (slot < LS_SURF_PEND_CAP && t->slots[slot].id == id) {
        t->slots[slot].id = 0u;
        return 1;
    }
    return 0;
}

/*
 * Find slot index of pending surface `id`, or LS_SURF_PEND_CAP if not pending.
 * Caller MUST hold the table lock.
 */
static inline uint32_t lsSurfPendFind(const struct LsSurfPendingTable *t, uint32_t id)
{
    if (!t || !id) return LS_SURF_PEND_CAP;
    for (uint32_t i = 0u; i < LS_SURF_PEND_CAP; i++) {
        if (t->slots[i].id == id) return i;
    }
    return LS_SURF_PEND_CAP;
}

/*
 * Clear all pending entries (used when debug.lsaccel_surface_gpu_on is toggled to 0
 * or on driver stop). Returns count of previously active entries cleared.
 * Caller MUST hold the table lock.
 */
static inline uint32_t lsSurfPendClearAll(struct LsSurfPendingTable *t)
{
    if (!t) return 0u;
    uint32_t cleared = 0u;
    for (uint32_t i = 0u; i < LS_SURF_PEND_CAP; i++) {
        if (t->slots[i].id != 0u) {
            t->slots[i].id = 0u;
            cleared++;
        }
    }
    return cleared;
}

#endif /* LS_SURFGPU_H */
