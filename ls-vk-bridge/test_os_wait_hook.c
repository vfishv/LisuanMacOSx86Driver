/*
 * test_os_wait_hook.c - Offline unit tests for libvulkan_gf.so os_wait_from_cpu (0x1796c0)
 *                       vtable hang blind-spot fix in ls_vk_icd.c.
 */
#include "ls_vk_icd.c"

#include <assert.h>

typedef struct {
    uint8_t  pad0[0x30];
    volatile uint64_t *cpu_va;
    uint8_t  pad1[0x18];
    uint32_t sync_handle;
    uint32_t bo_handle;
} fake_sync_obj;

typedef struct {
    uint8_t pad[0x78];
    int     drm_fd;
} fake_dev;

static int      g_io_calls = 0;
static int      g_io_last_fd = -1;
static uint32_t g_io_last_handle = 0;
static uint64_t g_io_last_val = 0;
static int      g_io_mode = 0; /* 0=signal, 1=EIO, 2=ETIMEDOUT */
static volatile uint64_t *g_io_signal_ptr[4] = { NULL, NULL, NULL, NULL };

static int mock_sync_wait_fn(int fd, uint32_t sync_handle, uint64_t fence_value) {
    g_io_calls++;
    g_io_last_fd = fd;
    g_io_last_handle = sync_handle;
    g_io_last_val = fence_value;
    if (g_io_mode == 1) { errno = EIO; return -1; }
    if (g_io_mode == 2) { errno = ETIMEDOUT; return -1; }
    if (sync_handle < 4u && g_io_signal_ptr[sync_handle]) {
        *g_io_signal_ptr[sync_handle] = fence_value;
    }
    return 0;
}

typedef struct {
    volatile uint64_t *ptr;
    uint64_t val;
    unsigned delay_us;
} bg_sig_arg;

static void *bg_signaler(void *p) {
    bg_sig_arg *a = (bg_sig_arg *)p;
    usleep(a->delay_us);
    __atomic_store_n(a->ptr, a->val, __ATOMIC_RELEASE);
    return NULL;
}

int main(void) {
    _Static_assert(offsetof(fake_sync_obj, cpu_va) == 0x30, "cpu_va offset");
    _Static_assert(offsetof(fake_sync_obj, sync_handle) == 0x50, "sync_handle offset");
    _Static_assert(offsetof(fake_dev, drm_fd) == 0x78, "drm_fd offset");
    _Static_assert(offsetof(ls_pil_signal_wait_arg, count) == 0x00, "count offset");
    _Static_assert(offsetof(ls_pil_signal_wait_arg, sync_objs) == 0x08, "sync_objs offset");
    _Static_assert(offsetof(ls_pil_signal_wait_arg, values) == 0x10, "values offset");
    _Static_assert(offsetof(ls_pil_signal_wait_arg, wait_all) == 0x18, "wait_all offset");
    _Static_assert(offsetof(ls_pil_signal_wait_arg, timeout) == 0x20, "timeout offset");

    fake_dev dev;
    memset(&dev, 0, sizeof dev);
    dev.drm_fd = 10001;

    volatile uint64_t fv1 = 0, fv2 = 0;
    fake_sync_obj so1, so2;
    memset(&so1, 0, sizeof so1);
    memset(&so2, 0, sizeof so2);
    so1.cpu_va = &fv1; so1.sync_handle = 1u;
    so2.cpu_va = &fv2; so2.sync_handle = 2u;
    g_io_signal_ptr[1] = &fv1;
    g_io_signal_ptr[2] = &fv2;

    void *objs1[1] = { &so1 };
    uint64_t vals1[1] = { 10ULL };

    /* 1. Instant hit: 0 syscalls, returns 0 */
    fv1 = 10ULL;
    g_io_calls = 0;
    ls_pil_signal_wait_arg a1 = { .count = 1, .sync_objs = objs1, .values = vals1, .wait_all = 1, .timeout = UINT64_MAX };
    int rc = g100_os_wait_from_cpu_impl(&dev, &a1, mock_sync_wait_fn);
    assert(rc == 0 && g_io_calls == 0);
    printf("  [PASS] 1. Instant hit (0 ioctls, rc=0)\n");

    /* 2. timeout == 0 poll miss: 0 syscalls, returns 4 */
    fv1 = 9ULL;
    g_io_calls = 0;
    a1.timeout = 0ULL;
    rc = g100_os_wait_from_cpu_impl(&dev, &a1, mock_sync_wait_fn);
    assert(rc == 4 && g_io_calls == 0);
    printf("  [PASS] 2. Poll miss timeout==0 (0 ioctls, rc=4)\n");

    /* 3. Short finite monotonic wall-clock timeout (5 ms): no clock() CPU-time stall, no LS_GF_SYNC_WAIT */
    fv1 = 0ULL;
    g_io_calls = 0;
    a1.timeout = 5000ULL; /* 5 ms in us */
    uint64_t t0 = icd_monotonic_ns();
    rc = g100_os_wait_from_cpu_impl(&dev, &a1, mock_sync_wait_fn);
    uint64_t dt_ms = (icd_monotonic_ns() - t0) / 1000000ULL;
    assert(rc == 4 && g_io_calls == 0 && dt_ms >= 4 && dt_ms < 200);
    printf("  [PASS] 3. Short finite wall-clock timeout 5ms (elapsed=%llums, 0 ioctls, rc=4)\n",
           (unsigned long long)dt_ms);

    /* 4a. Infinite UINT64_MAX escalates to LS_GF_SYNC_WAIT -> signals fence -> returns 0 */
    fv1 = 0ULL;
    g_io_calls = 0; g_io_mode = 0;
    a1.timeout = UINT64_MAX;
    rc = g100_os_wait_from_cpu_impl(&dev, &a1, mock_sync_wait_fn);
    assert(rc == 0 && g_io_calls == 1 && g_io_last_fd == 10001 && g_io_last_handle == 1u && g_io_last_val == 10ULL);
    printf("  [PASS] 4a. Infinite wait escalates to LS_GF_SYNC_WAIT (calls=1, fd=10001, h=1, v=10, rc=0)\n");

    /* 4b. Guilty-VM banned (EIO) returns 4 immediately instead of spinning forever */
    fv1 = 0ULL;
    g_io_calls = 0; g_io_mode = 1;
    rc = g100_os_wait_from_cpu_impl(&dev, &a1, mock_sync_wait_fn);
    assert(rc == 4 && g_io_calls == 1);
    printf("  [PASS] 4b. Guilty-VM EIO exits cleanly (calls=1, rc=4)\n");

    /* 4c. Kernel ETIMEDOUT returns 4 immediately instead of spinning forever */
    fv1 = 0ULL;
    g_io_calls = 0; g_io_mode = 2;
    rc = g100_os_wait_from_cpu_impl(&dev, &a1, mock_sync_wait_fn);
    assert(rc == 4 && g_io_calls == 1);
    printf("  [PASS] 4c. Kernel ETIMEDOUT exits cleanly (calls=1, rc=4)\n");

    /* 5. Multi-object wait_all == 1 escalates both handles cleanly */
    fv1 = 0ULL; fv2 = 0ULL;
    void *objs2[2] = { &so1, &so2 };
    uint64_t vals2[2] = { 10ULL, 20ULL };
    ls_pil_signal_wait_arg a2 = { .count = 2, .sync_objs = objs2, .values = vals2, .wait_all = 1, .timeout = UINT64_MAX };
    g_io_calls = 0; g_io_mode = 0;
    rc = g100_os_wait_from_cpu_impl(&dev, &a2, mock_sync_wait_fn);
    assert(rc == 0 && g_io_calls == 2 && fv1 == 10ULL && fv2 == 20ULL);
    printf("  [PASS] 5. Multi-object wait_all==1 escalates both handles (calls=2, rc=0)\n");

    /* 6. Multi-object wait_any (wait_all == 0) wakes cleanly when bg thread signals object #2 at 10ms */
    fv1 = 0ULL; fv2 = 0ULL;
    a2.wait_all = 0;
    a2.timeout = 500000ULL; /* 500 ms */
    g_io_calls = 0;
    bg_sig_arg bga = { .ptr = &fv2, .val = 20ULL, .delay_us = 10000u };
    pthread_t th;
    assert(pthread_create(&th, NULL, bg_signaler, &bga) == 0);
    t0 = icd_monotonic_ns();
    rc = g100_os_wait_from_cpu_impl(&dev, &a2, mock_sync_wait_fn);
    dt_ms = (icd_monotonic_ns() - t0) / 1000000ULL;
    pthread_join(th, NULL);
    assert(rc == 0 && dt_ms >= 8 && dt_ms < 200);
    printf("  [PASS] 6. Multi-object wait_any bg signal (elapsed=%llums, rc=0)\n", (unsigned long long)dt_ms);

    printf("ALL os_wait_from_cpu hook unit tests PASSED (8/8).\n");
    return 0;
}
