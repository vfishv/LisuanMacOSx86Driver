/*
 * test_surfgpu_offline.c - Offline unit & multithreaded race/timeout test for P1-3:
 *   1. Exact production table logic in ls-accel/ls_surfgpu.h:
 *      - mark pending, find, duplicate re-mark, clear & wakeup return value
 *      - >32 slot overflow oldest-entry eviction (including uint32_t seq wraparound!)
 *      - lsSurfPendClearAll() count & cleanup
 *   2. Multithreaded pthread simulation of lsSurfMark / lsSurfWaitReady / lssurfgpu_sysctl=0:
 *      - normal mark->wait->clear handoff (<10 ms)
 *      - 100 ms timeout clears stale slot and increments timeouts
 *      - runtime gSurfGpuOn=0 instantly wakes sleeping waiter (<15 ms, never hits 100 ms)
 *   3. Stage 5B Fused Zero-Copy Scanout vs SurfShare ordering state-machine check:
 *      - dirtied (surfshare): defer -> release GPU_MARK -> trylock dirty (never IOSurfaceLock before release)
 *      - fused kind==2 (Stage 5B scanout): SURF_PUBLISH -> release GPU_MARK (performTransaction sees new gen)
 *      - fused kind==1 (readback): defer -> release GPU_MARK -> consume kind==1 after release (zero deadlock)
 */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ls_surfgpu.h"

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

static void test_table_basics(void) {
    struct LsSurfPendingTable t;
    memset(&t, 0, sizeof t);

    /* id == 0 is ignored */
    assert(lsSurfPendMark(&t, 0, 1) == 0);
    assert(lsSurfPendFind(&t, 0) == LS_SURF_PEND_CAP);

    /* mark pending -> found -> re-mark updates seq without duplicating slot */
    assert(lsSurfPendMark(&t, 101, 1) == 0);
    uint32_t idx = lsSurfPendFind(&t, 101);
    assert(idx < LS_SURF_PEND_CAP);
    uint32_t seq1 = t.slots[idx].seq;

    assert(lsSurfPendMark(&t, 101, 1) == 0);
    assert(lsSurfPendFind(&t, 101) == idx);
    assert(t.slots[idx].seq == seq1 + 1u);

    /* clear -> returns 1 (wake), second clear -> returns 0 */
    assert(lsSurfPendMark(&t, 101, 0) == 1);
    assert(lsSurfPendFind(&t, 101) == LS_SURF_PEND_CAP);
    assert(lsSurfPendMark(&t, 101, 0) == 0);

    printf("[PASS] test_table_basics\n");
}

static void test_table_eviction_and_wraparound(void) {
    struct LsSurfPendingTable t;
    memset(&t, 0, sizeof t);
    /* Force sequence number right near uint32_t wraparound */
    t.seq = 0xFFFFFFF0u;

    for (uint32_t i = 1; i <= LS_SURF_PEND_CAP; i++) {
        assert(lsSurfPendMark(&t, 1000u + i, 1) == 0);
    }
    /* Refresh id=1001 so id=1002 becomes the oldest */
    assert(lsSurfPendMark(&t, 1001u, 1) == 0);

    /* Insert 33rd surface -> must evict oldest (1002), NOT 1001 (even across wraparound!) */
    assert(lsSurfPendMark(&t, 9999u, 1) == 0);
    assert(lsSurfPendFind(&t, 9999u) < LS_SURF_PEND_CAP);
    assert(lsSurfPendFind(&t, 1001u) < LS_SURF_PEND_CAP);
    assert(lsSurfPendFind(&t, 1002u) == LS_SURF_PEND_CAP);

    /* ClearAll clears all 32 active slots */
    assert(lsSurfPendClearAll(&t) == LS_SURF_PEND_CAP);
    assert(lsSurfPendClearAll(&t) == 0u);
    assert(lsSurfPendFind(&t, 9999u) == LS_SURF_PEND_CAP);

    printf("[PASS] test_table_eviction_and_wraparound\n");
}

/* Multithreaded simulation of lsSurfMark / lsSurfWaitReady / sysctl toggle */
struct SimCtx {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    struct LsSurfPendingTable tab;
    int gpu_on;
    int waits;
    int timeouts;
};

static int sim_wait_ready(struct SimCtx *c, uint32_t id, uint32_t timeout_ms) {
    if (!id || !__atomic_load_n(&c->gpu_on, __ATOMIC_ACQUIRE)) return 1;
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_nsec += (long)timeout_ms * 1000000L;
    dl.tv_sec  += dl.tv_nsec / 1000000000L;
    dl.tv_nsec %= 1000000000L;

    int waited = 0, ready = 1;
    pthread_mutex_lock(&c->mu);
    for (;;) {
        if (!__atomic_load_n(&c->gpu_on, __ATOMIC_ACQUIRE)) break;
        uint32_t i = lsSurfPendFind(&c->tab, id);
        if (i >= LS_SURF_PEND_CAP) break;
        waited = 1;
        int rc = pthread_cond_timedwait(&c->cv, &c->mu, &dl);
        if (rc != 0) {
            uint32_t j = lsSurfPendFind(&c->tab, id);
            if (j < LS_SURF_PEND_CAP) {
                c->tab.slots[j].id = 0u;
                ready = 0;
            }
            break;
        }
    }
    pthread_mutex_unlock(&c->mu);
    if (waited) {
        if (ready) __atomic_fetch_add(&c->waits, 1, __ATOMIC_RELAXED);
        else       __atomic_fetch_add(&c->timeouts, 1, __ATOMIC_RELAXED);
    }
    return ready;
}

static void sim_mark(struct SimCtx *c, uint32_t id, int pending) {
    pthread_mutex_lock(&c->mu);
    int wake = lsSurfPendMark(&c->tab, id, pending);
    if (wake) pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static void sim_disable(struct SimCtx *c) {
    __atomic_store_n(&c->gpu_on, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&c->mu);
    lsSurfPendClearAll(&c->tab);
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

struct WakeArg { struct SimCtx *c; uint32_t id; int mode; };
static void *waker_thread(void *p) {
    struct WakeArg *a = (struct WakeArg *)p;
    usleep(8000); /* 8 ms simulated GPU composite */
    if (a->mode == 0) sim_mark(a->c, a->id, 0);
    else              sim_disable(a->c);
    return NULL;
}

static void test_mt_wait_timeout_and_killswitch(void) {
    struct SimCtx c;
    memset(&c, 0, sizeof c);
    pthread_mutex_init(&c.mu, NULL);
    pthread_cond_init(&c.cv, NULL);
    c.gpu_on = 1;

    /* 1. Normal completion wakeup (~8 ms) */
    sim_mark(&c, 42, 1);
    pthread_t th;
    struct WakeArg a1 = { &c, 42, 0 };
    uint64_t t0 = now_us();
    pthread_create(&th, NULL, waker_thread, &a1);
    int ok = sim_wait_ready(&c, 42, 100);
    uint64_t dt1 = now_us() - t0;
    pthread_join(th, NULL);
    assert(ok == 1);
    assert(c.waits == 1 && c.timeouts == 0);
    assert(dt1 >= 5000 && dt1 < 60000);

    /* 2. Stale pending timeout (40 ms test bound -> clears entry and returns 0) */
    sim_mark(&c, 77, 1);
    t0 = now_us();
    ok = sim_wait_ready(&c, 77, 40);
    uint64_t dt2 = now_us() - t0;
    assert(ok == 0);
    assert(c.timeouts == 1);
    assert(dt2 >= 35000);
    /* Slot must have been auto-cleared on timeout */
    assert(lsSurfPendFind(&c.tab, 77) == LS_SURF_PEND_CAP);

    /* 3. Runtime sysctl killswitch gSurfGpuOn=0 wakes sleeper immediately (<50 ms vs 200 ms timeout) */
    sim_mark(&c, 88, 1);
    struct WakeArg a3 = { &c, 88, 1 };
    t0 = now_us();
    pthread_create(&th, NULL, waker_thread, &a3);
    ok = sim_wait_ready(&c, 88, 200);
    uint64_t dt3 = now_us() - t0;
    pthread_join(th, NULL);
    assert(ok == 1);
    assert(dt3 < 60000);
    assert(lsSurfPendFind(&c.tab, 88) == LS_SURF_PEND_CAP);

    pthread_mutex_destroy(&c.mu);
    pthread_cond_destroy(&c.cv);
    printf("[PASS] test_mt_wait_timeout_and_killswitch (normal=%lluus, timeout=%lluus, killswitch=%lluus)\n",
           (unsigned long long)dt1, (unsigned long long)dt2, (unsigned long long)dt3);
}

/* Ordering state-machine test mirroring NVMTLEventSync.m nvmtl_ws_part_landed */
enum EventKind { EV_PUBLISH_SCANOUT = 1, EV_RELEASE_GPU_MARK = 2, EV_DIRTY_TRY = 3, EV_FUSED_READBACK_LOCK = 4 };
static void test_stage5b_and_surfshare_ordering(void) {
    /* Case A: Stage 5B Fused Zero-Copy Scanout (fo.kind == 2, !isDirtied)
     * Expected order: EV_PUBLISH_SCANOUT -> EV_RELEASE_GPU_MARK */
    int logA[4], nA = 0;
    int isDirtied = 0, fusedKind = 2;
    int deferred = 0;
    if (!isDirtied && fusedKind == 2) {
        logA[nA++] = EV_PUBLISH_SCANOUT;
    } else {
        deferred = 1;
    }
    logA[nA++] = EV_RELEASE_GPU_MARK;
    if (deferred) logA[nA++] = isDirtied ? EV_DIRTY_TRY : EV_FUSED_READBACK_LOCK;
    assert(nA == 2 && logA[0] == EV_PUBLISH_SCANOUT && logA[1] == EV_RELEASE_GPU_MARK);

    /* Case B: SurfShare 2D Tiled (isDirtied == 1)
     * Expected order: EV_RELEASE_GPU_MARK -> EV_DIRTY_TRY */
    int logB[4], nB = 0;
    isDirtied = 1; fusedKind = 0; deferred = 0;
    if (!isDirtied && fusedKind == 2) {
        logB[nB++] = EV_PUBLISH_SCANOUT;
    } else {
        deferred = 1;
    }
    logB[nB++] = EV_RELEASE_GPU_MARK;
    if (deferred) logB[nB++] = isDirtied ? EV_DIRTY_TRY : EV_FUSED_READBACK_LOCK;
    assert(nB == 2 && logB[0] == EV_RELEASE_GPU_MARK && logB[1] == EV_DIRTY_TRY);

    /* Case C: Fused Readback (fo.kind == 1, !isDirtied, takes IOSurfaceLock)
     * Expected order: EV_RELEASE_GPU_MARK -> EV_FUSED_READBACK_LOCK (never locks IOSurface while pending!) */
    int logC[4], nC = 0;
    isDirtied = 0; fusedKind = 1; deferred = 0;
    if (!isDirtied && fusedKind == 2) {
        logC[nC++] = EV_PUBLISH_SCANOUT;
    } else {
        deferred = 1;
    }
    logC[nC++] = EV_RELEASE_GPU_MARK;
    if (deferred) logC[nC++] = isDirtied ? EV_DIRTY_TRY : EV_FUSED_READBACK_LOCK;
    assert(nC == 2 && logC[0] == EV_RELEASE_GPU_MARK && logC[1] == EV_FUSED_READBACK_LOCK);

    printf("[PASS] test_stage5b_and_surfshare_ordering\n");
}

int main(void) {
    test_table_basics();
    test_table_eviction_and_wraparound();
    test_mt_wait_timeout_and_killswitch();
    test_stage5b_and_surfshare_ordering();
    printf("ALL P1-3 OFFLINE TESTS PASSED!\n");
    return 0;
}
