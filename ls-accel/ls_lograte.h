/*
 * ls_lograte.h - Kernel log rate cap for LsAccel.kext.
 *
 * Pure C/C++ helper with no kernel dependencies so host unit tests (test_lograte.c)
 * can exercise the exact same code path.
 *
 * Ported from NullMoth Systems' kexts/NVRM/nvrm_lograte.h (Driver 3.2, issue #382):
 *   Copyright (c) 2026 NullMoth Systems.
 *   SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Caps log output at `perSec` lines per 1000 ms window. When a window drops lines,
 * the first line admitted in a subsequent window reports `*report = dropped` so a
 * flood stays visible as a single summary line without filling the kernel log buffer.
 */
#ifndef LS_LOGRATE_H
#define LS_LOGRATE_H

#include <stdint.h>

struct LsLogRate {
    uint64_t winStartMs;
    uint32_t inWin;
    uint32_t dropped;
};

/*
 * nowMs: monotonic clock in milliseconds.
 * *report: set to the number of lines dropped in the previous window (0 when none),
 *          to be printed before the newly admitted line.
 * Returns 1 when the current line may be logged, 0 when dropped.
 */
static inline int lsLogRateAllow(struct LsLogRate *s, uint64_t nowMs, uint32_t perSec, uint32_t *report)
{
    *report = 0;
    if (nowMs - s->winStartMs >= 1000ULL || nowMs < s->winStartMs) {
        *report = s->dropped;
        s->dropped = 0;
        s->inWin = 0;
        s->winStartMs = nowMs;
    }
    if (s->inWin < perSec) {
        s->inWin++;
        return 1;
    }
    s->dropped++;
    return 0;
}

#endif /* LS_LOGRATE_H */
