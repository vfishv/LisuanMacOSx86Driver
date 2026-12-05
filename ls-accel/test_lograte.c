/*
 * Offline host unit test for ls-accel/ls_lograte.h (NullMoth 3.2 #382 port).
 * Build & run:
 *   xcrun clang -O2 -Wall -Wextra -Werror ls-accel/test_lograte.c -o /tmp/test_lograte && /tmp/test_lograte
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "ls_lograte.h"

static int gFails = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__); gFails++; } \
} while (0)

int main(void)
{
    struct LsLogRate st = {0, 0, 0};
    uint32_t rep = 999;

    /* 1. First 200 lines within window [1000..1999 ms] are all admitted with report=0 */
    for (uint32_t i = 0; i < 200; i++) {
        int ok = lsLogRateAllow(&st, 1000ULL + i, 200, &rep);
        CHECK(ok == 1, "first 200 lines admitted");
        CHECK(rep == 0, "no dropped report during first window");
    }

    /* 2. Lines 201..250 within the same 1s window are dropped */
    for (uint32_t i = 0; i < 50; i++) {
        int ok = lsLogRateAllow(&st, 1500ULL + i, 200, &rep);
        CHECK(ok == 0, "excess lines in same window dropped");
        CHECK(rep == 0, "report stays 0 while still in saturated window");
    }
    CHECK(st.dropped == 50, "dropped counter tracks 50 dropped lines");

    /* 3. Boundary at 1999 ms is still inside window [1000..1999] */
    CHECK(lsLogRateAllow(&st, 1999ULL, 200, &rep) == 0, "999 ms elapsed still drops");
    CHECK(rep == 0, "report still 0 at 999 ms");
    CHECK(st.dropped == 51, "dropped incremented to 51");

    /* 4. At 2000 ms (>= 1000 ms later), window rolls over, admits line, reports 51 dropped */
    CHECK(lsLogRateAllow(&st, 2000ULL, 200, &rep) == 1, "new window admits first line");
    CHECK(rep == 51, "first line of new window reports exact 51 dropped");
    CHECK(st.dropped == 0, "dropped reset after report");
    CHECK(st.inWin == 1, "inWin is 1 after first admitted line");

    /* 5. Next line in new window reports 0 dropped */
    CHECK(lsLogRateAllow(&st, 2005ULL, 200, &rep) == 1, "second line admitted");
    CHECK(rep == 0, "subsequent line reports 0");

    /* 6. Quiet gap of 5 seconds with no drops resets cleanly with report=0 */
    CHECK(lsLogRateAllow(&st, 7500ULL, 200, &rep) == 1, "line after quiet gap admitted");
    CHECK(rep == 0, "quiet gap reports 0");

    /* 7. Monotonic clock jump backward resets safely and preserves pending drop report */
    for (uint32_t i = 0; i < 205; i++) (void)lsLogRateAllow(&st, 7600ULL, 200, &rep);
    CHECK(st.dropped == 6, "6 lines dropped before backward jump (1 + 205 - 200 = 6)");
    CHECK(lsLogRateAllow(&st, 100ULL, 200, &rep) == 1, "backward clock jump resets window");
    CHECK(rep == 6, "backward jump still surfaces dropped count");

    /* 8. Boot tick 0 edge case works cleanly */
    struct LsLogRate z = {0, 0, 0};
    CHECK(lsLogRateAllow(&z, 0ULL, 2, &rep) == 1 && rep == 0, "boot tick 0 first line");
    CHECK(lsLogRateAllow(&z, 10ULL, 2, &rep) == 1 && rep == 0, "boot tick 10 second line");
    CHECK(lsLogRateAllow(&z, 20ULL, 2, &rep) == 0 && rep == 0, "boot tick 20 third line dropped");
    CHECK(lsLogRateAllow(&z, 1000ULL, 2, &rep) == 1 && rep == 1, "1000 ms reports 1 dropped");

    if (gFails) {
        fprintf(stderr, "test_lograte: FAILED (%d failures)\n", gFails);
        return 1;
    }
    printf("test_lograte: ALL PASS (8/8 suites)\n");
    return 0;
}
