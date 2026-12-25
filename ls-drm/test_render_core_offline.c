/*
 * test_render_core_offline.c - Zero-reboot end-to-end verification of Stage 1B
 * ls_render_core.c + ls_hw_primitives.c driven directly by REAL Linux
 * libvulkan_gf.so + libSC.so (ZERO mock stubs for GEM/VA/PT/Ring0!).
 *
 * Verifies:
 *   1. Real ls_render_hw_init() MMIO programming & initial Ring0 state packet
 *   2. Real GOP framebuffer protection: VRAM [0..32 MiB) sentinel untouched
 *   3. Real 3-level hardware page tables (L0->L1->L2): every submitted DMA GPUVA
 *      walks through VRAM PTEs to the exact VRAM PA containing G100 commands
 *   4. Real Vulkan 1.3 Compute + Graphics Triangle pipeline creation & vkQueueSubmit
 *      producing valid G100 Ring0 packets & MMIO tail doorbell writes
 */
#define _DARWIN_C_SOURCE
#include "ls_render_core.h"
#include "ls_hw_primitives.h"
#include "../ls-vk-bridge/elfhost.h"
#include "../ls-vk-bridge/lnxlibc.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SIM_VRAM_SIZE    (256ULL * 1024ULL * 1024ULL)
#define SIM_GOP_RESERVE  (32ULL  * 1024ULL * 1024ULL)
#define SIM_MMIO_SIZE    (8ULL   * 1024ULL * 1024ULL)
#define SIM_DRM_FD       777

/* ---- Simulated VRAM (file-backed MAP_SHARED for exact BO mmap aliasing) + MMIO ---- */
static int            g_vram_fd   = -1;
static uint8_t       *g_vram_base = NULL;
static uint8_t       *g_mmio_base = NULL;
static ls_render_dev *g_rdev      = NULL;
static pthread_mutex_t g_lock     = PTHREAD_MUTEX_INITIALIZER;

typedef struct { uint32_t off, val; int is_w; } mmio_rec;
static mmio_rec g_mrec[4096];
static size_t   g_nmrec = 0;

static uint32_t sim_r32(const volatile uint8_t *addr) {
    uint32_t off = (uint32_t)((const uint8_t *)addr - g_mmio_base);
    uint32_t v = 0;
    if (off + 4 <= SIM_MMIO_SIZE) memcpy(&v, g_mmio_base + off, 4);
    if (g_nmrec < 4096) g_mrec[g_nmrec++] = (mmio_rec){ off, v, 0 };
    return v;
}
static void sim_w32(volatile uint8_t *addr, uint32_t val) {
    uint32_t off = (uint32_t)((uint8_t *)addr - g_mmio_base);
    if (off + 4 <= SIM_MMIO_SIZE) memcpy(g_mmio_base + off, &val, 4);
    if (g_nmrec < 4096) g_mrec[g_nmrec++] = (mmio_rec){ off, val, 1 };
}
static void *sim_zalloc(size_t sz) { return calloc(1, sz ? sz : 1); }
static void  sim_zfree(void *p)    { free(p); }
static uint64_t sim_now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Capture submitted DMA GPUVAs & sizes so we can walk their PTEs after submit */
#define MAX_CAPTURED_DMAS 64
static struct { uint64_t gpu_va; uint32_t size; } g_sub_dmas[MAX_CAPTURED_DMAS];
static size_t g_nsub_dmas = 0;
static uint32_t g_ioctl_counts[64] = {0};

typedef struct {
    uint64_t owner;
    uint64_t va;
    uint64_t bytes;
    int      valid;
} test_v_pt_slot;

typedef struct {
    test_v_pt_slot slots[3]; /* 0: owA ping, 1: owA pong, 2: owB */
    uint32_t       inv_hits;
    uint32_t       cb_calls;
    uint32_t       global_resets;
} test_v_inv_state;

static void test_v_va_inv_cb(void *ctx, uint64_t owner_id, uint64_t va_start, uint64_t va_size, int is_unmap) {
    (void)is_unmap;
    test_v_inv_state *st = (test_v_inv_state *)ctx;
    st->cb_calls++;
    if (owner_id == 0ULL && va_size == 0ULL) st->global_resets++;
    for (int i = 0; i < 3; i++) {
        if (!st->slots[i].valid) continue;
        if (owner_id != 0ULL && st->slots[i].owner != owner_id) continue;
        if (va_size == 0ULL) {
            st->slots[i].valid = 0;
            st->inv_hits++;
            continue;
        }
        uint64_t a0 = st->slots[i].va;
        uint64_t alen = (st->slots[i].bytes + 4095ULL) & ~4095ULL;
        uint64_t a1 = (a0 <= UINT64_MAX - alen) ? (a0 + alen) : UINT64_MAX;
        uint64_t b1 = (va_start <= UINT64_MAX - va_size) ? (va_start + va_size) : UINT64_MAX;
        if (a0 < b1 && va_start < a1) {
            st->slots[i].valid = 0;
            st->inv_hits++;
        }
    }
}

/* ---- Linux libdrm ABI shims routing straight into ls_render_core.c ---- */
typedef struct { uint16_t domain; uint8_t bus, dev, func; } l_drmPciBusInfo;
typedef struct { uint16_t vendor_id, device_id, subvendor_id, subdevice_id; uint8_t revision_id; } l_drmPciDeviceInfo;
typedef struct {
    char **nodes; int available_nodes, bustype;
    union { l_drmPciBusInfo *pci; void *p; } businfo;
    union { l_drmPciDeviceInfo *pci; void *p; } deviceinfo;
} l_drmDevice;
typedef struct {
    int version_major, version_minor, version_patchlevel;
    int name_len; char *name; int date_len; char *date; int desc_len; char *desc;
} l_drmVersion;
typedef struct {
    uint64_t dev, ino, nlink; uint32_t mode, uid, gid, pad0; uint64_t rdev;
    int64_t size, blksize, blocks; struct timespec atim, mtim, ctim; int64_t reserved[3];
} l_stat_t;

static l_drmDevice *alloc_dev(void) {
    l_drmDevice *d = calloc(1, sizeof *d);
    d->nodes = calloc(3, sizeof(char *));
    d->nodes[0] = strdup("/dev/dri/card0");
    d->nodes[2] = strdup("/dev/dri/renderD128");
    d->available_nodes = (1 << 0) | (1 << 2);
    d->bustype = 0;
    d->businfo.pci = calloc(1, sizeof(l_drmPciBusInfo));
    d->businfo.pci->bus = 1;
    d->deviceinfo.pci = calloc(1, sizeof(l_drmPciDeviceInfo));
    d->deviceinfo.pci->vendor_id = 0x4c54;
    d->deviceinfo.pci->device_id = 0x5006;
    d->deviceinfo.pci->subvendor_id = 0x4c54;
    d->deviceinfo.pci->subdevice_id = 0x5006;
    return d;
}
static int h_drmGetDevices2(uint32_t f, l_drmDevice **devs, int max) {
    (void)f;
    if (!devs) return 1;
    if (max < 1) return 0;
    devs[0] = alloc_dev();
    return 1;
}
static int h_drmGetDevices(l_drmDevice **devs, int max) { return h_drmGetDevices2(0, devs, max); }
static void h_drmFreeDevice(l_drmDevice **p) {
    if (!p || !*p) return;
    l_drmDevice *d = *p;
    if (d->nodes) { free(d->nodes[0]); free(d->nodes[2]); free(d->nodes); }
    free(d->businfo.pci); free(d->deviceinfo.pci); free(d); *p = NULL;
}
static void h_drmFreeDevices(l_drmDevice *devs[], int n) { for (int i = 0; i < n; i++) h_drmFreeDevice(&devs[i]); }
static int h_drmGetDevice2(int fd, uint32_t f, l_drmDevice **dev) { (void)fd; (void)f; *dev = alloc_dev(); return 0; }
static l_drmVersion *h_drmGetVersion(int fd) {
    (void)fd;
    l_drmVersion *v = calloc(1, sizeof *v);
    v->version_major = 2; v->version_minor = 62;
    v->name = strdup("gf"); v->name_len = 2;
    v->date = strdup("20261129"); v->date_len = 8;
    v->desc = strdup("Lisuan 7G100 LsDRM Stage 1B"); v->desc_len = 27;
    return v;
}
static void h_drmFreeVersion(l_drmVersion *v) { if (!v) return; free(v->name); free(v->date); free(v->desc); free(v); }
static int h_drmGetCap(int fd, uint64_t cap, uint64_t *val) {
    (void)fd; if (!val) return -1;
    *val = (cap == 0x13 || cap == 0x14) ? 1 : 0; /* SYNCOBJ / SYNCOBJ_TIMELINE */
    return 0;
}
static int h_drmSyncobjCreate(int fd, uint32_t f, uint32_t *h) { static uint32_t s = 1; (void)fd; (void)f; if (h) *h = s++; return 0; }
static int h_drmSyncobjDestroy(int fd, uint32_t h) { (void)fd; (void)h; return 0; }
static int h_drmSyncobjReset(int fd, const uint32_t *h, uint32_t c) { (void)fd; (void)h; (void)c; return 0; }
static int h_drmSyncobjSignal(int fd, const uint32_t *h, uint32_t c) { (void)fd; (void)h; (void)c; return 0; }
static int h_drmSyncobjTimelineSignal(int fd, const uint32_t *h, uint64_t *p, uint32_t c) { (void)fd; (void)h; (void)p; (void)c; return 0; }
static int h_drmSyncobjWait(int fd, uint32_t *h, unsigned n, int64_t t, unsigned f, uint32_t *fi) {
    (void)fd; (void)t;
    if (g_rdev && h && n > 0u) {
        uint64_t wf = 0; uint32_t first = 0;
        pthread_mutex_lock(&g_lock);
        int ev = ls_render_syncobj_eval_wait(g_rdev, h, NULL, n, f, &wf, &first);
        pthread_mutex_unlock(&g_lock);
        if (ev < 0 && ev != -ENOENT) { errno = -ev; return ev; }
    }
    if (fi) *fi = 0;
    return 0;
}
static int h_drmSyncobjTimelineWait(int fd, uint32_t *h, uint64_t *p, unsigned n, int64_t t, unsigned f, uint32_t *fi) { (void)fd; (void)h; (void)p; (void)n; (void)t; (void)f; if (fi) *fi = 0; return 0; }
static int h_drmSyncobjQuery(int fd, uint32_t *h, uint64_t *p, uint32_t c) { (void)fd; (void)h; for (uint32_t i = 0; i < c; i++) p[i] = 1; return 0; }
static int h_drmSyncobjQuery2(int fd, uint32_t *h, uint64_t *p, uint32_t c, uint32_t f) { (void)f; return h_drmSyncobjQuery(fd, h, p, c); }
static int h_drmSyncobjTransfer(int fd, uint32_t d, uint64_t dp, uint32_t s, uint64_t sp, uint32_t f) { (void)fd; (void)d; (void)dp; (void)s; (void)sp; (void)f; return 0; }

static int h_drmIoctl(int fd, unsigned long req, void *arg) {
    if (fd != SIM_DRM_FD) { errno = EBADF; return -1; }
    uint32_t nr = (uint32_t)(req & 0xffu);
    pthread_mutex_lock(&g_lock);
    int rc = 0;
    if (nr == 0x09) { /* DRM_IOCTL_GEM_CLOSE */
        uint32_t handle = *(uint32_t *)arg;
        rc = ls_render_gem_close(g_rdev, handle);
    } else if (nr >= 0x40) {
        uint32_t cmd = nr - 0x40;
        if (cmd < 64) g_ioctl_counts[cmd]++;
        if (cmd == LS_GF_CS && arg) {
            const ls_submit_cmd_uapi *cs = (const ls_submit_cmd_uapi *)arg;
            const ls_dma_info_uapi *dmas = (const ls_dma_info_uapi *)(uintptr_t)cs->dma_info;
            for (uint32_t i = 0; i < cs->dma_count && g_nsub_dmas < MAX_CAPTURED_DMAS; i++) {
                g_sub_dmas[g_nsub_dmas].gpu_va = dmas[i].dma_gpu_va;
                g_sub_dmas[g_nsub_dmas].size   = dmas[i].dma_size_in_byte;
                g_nsub_dmas++;
            }
        }
        rc = ls_render_gf_ioctl(g_rdev, cmd, arg);
        if (rc == 0 && cmd == LS_GF_GEM_CREATE) {
            uint64_t cf_f = 0, cf_foff = 0;
            if (ls_render_take_pending_cf_fence(g_rdev, &cf_f, &cf_foff) && cf_foff > 0ULL) {
                ls_render_diag dcf;
                ls_render_get_diag(g_rdev, &dcf);
                *(volatile uint64_t *)(g_vram_base + cf_foff) = cf_f;
                memcpy(g_mmio_base + 0x10014, &dcf.ring1_tail_bytes, 4);
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (rc < 0) { errno = -rc; return -1; }
    return 0;
}

static int h_ioctl(int fd, unsigned long req, ...) {
    va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
    if (fd == SIM_DRM_FD) return h_drmIoctl(fd, req, arg);
    return -1;
}
static int h_open(const char *path, int flags, ...) {
    if (path && !strncmp(path, "/dev/dri/", 9)) return SIM_DRM_FD;
    mode_t m = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); m = (mode_t)va_arg(ap, int); va_end(ap); }
    int df = flags & 3;
    if (flags & 0x0040) df |= O_CREAT;
    if (flags & 0x0200) df |= O_TRUNC;
    if (flags & 0x80000) df |= O_CLOEXEC;
    return open(path, df, m);
}
static int h_close(int fd) { return (fd == SIM_DRM_FD) ? 0 : close(fd); }
static int h_fstat(int fd, l_stat_t *st) {
    memset(st, 0, sizeof *st);
    if (fd == SIM_DRM_FD) {
        st->mode = S_IFCHR | 0666;
        st->rdev = (226ULL << 8) | 128ULL;
        return 0;
    }
    struct stat ds; if (fstat(fd, &ds) != 0) return -1;
    st->dev = ds.st_dev; st->ino = ds.st_ino; st->nlink = ds.st_nlink;
    st->mode = ds.st_mode; st->uid = ds.st_uid; st->gid = ds.st_gid; st->size = ds.st_size;
    return 0;
}
static int h_stat(const char *p, l_stat_t *st) {
    if (p && !strncmp(p, "/dev/dri/", 9)) return h_fstat(SIM_DRM_FD, st);
    struct stat ds; if (stat(p, &ds) != 0) return -1;
    memset(st, 0, sizeof *st);
    st->dev = ds.st_dev; st->ino = ds.st_ino; st->nlink = ds.st_nlink;
    st->mode = ds.st_mode; st->uid = ds.st_uid; st->gid = ds.st_gid; st->size = ds.st_size;
    return 0;
}
static int h_fxstat(int ver, int fd, l_stat_t *st) { (void)ver; return h_fstat(fd, st); }
static int h_xstat(int ver, const char *p, l_stat_t *st) { (void)ver; return h_stat(p, st); }

/* Simulated host system RAM BO backend (tests dom=3/4 1,033+ BOs & sysmem L2 PTEs!) */
typedef struct sim_sys_bo {
    uint64_t size;
    uint64_t fake_pa;
    void    *ptr;
} sim_sys_bo;
static uint64_t g_next_sys_pa = 0x100000000ULL; /* 4 GiB host RAM PA */
static void *sim_sys_alloc(uint64_t size, void **cpu_ptr_out) {
    sim_sys_bo *sb = calloc(1, sizeof *sb);
    if (!sb) return NULL;
    sb->size = size;
    sb->fake_pa = g_next_sys_pa;
    g_next_sys_pa += (size + 4095ULL) & ~4095ULL;
    sb->ptr = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (sb->ptr == MAP_FAILED) { free(sb); return NULL; }
    if (cpu_ptr_out) *cpu_ptr_out = sb->ptr;
    return sb;
}
static void sim_sys_free(void *h) {
    sim_sys_bo *sb = (sim_sys_bo *)h;
    if (!sb) return;
    if (sb->ptr) munmap(sb->ptr, (size_t)sb->size);
    free(sb);
}
static uint64_t sim_sys_page_pa(void *h, uint64_t page_idx) {
    sim_sys_bo *sb = (sim_sys_bo *)h;
    return sb ? (sb->fake_pa + page_idx * 4096ULL) : 0;
}
static int g_ab_fail_sys_alloc = 0;
static int g_ab_sys_live       = 0;
static void *sim_ab_sys_alloc(uint64_t size, void **cpu_ptr_out) {
    if (g_ab_fail_sys_alloc > 0) {
        g_ab_fail_sys_alloc--;
        return NULL;
    }
    void *h = sim_sys_alloc(size, cpu_ptr_out);
    if (h) g_ab_sys_live++;
    return h;
}
static void sim_ab_sys_free(void *h) {
    if (h) g_ab_sys_live--;
    sim_sys_free(h);
}
static uint64_t sim_ab_now_ns_val = 1000000000ULL;
static uint64_t sim_ab_now_ns(void) { return sim_ab_now_ns_val; }

static int g_ac_sys_live = 0;
static void *sim_ac_sys_alloc(uint64_t size, void **cpu_ptr_out) {
    (void)size;
    if (cpu_ptr_out) *cpu_ptr_out = NULL;
    g_ac_sys_live++;
    return (void *)(uintptr_t)0xAC550000ULL;
}
static void sim_ac_sys_free(void *h) {
    if (h) g_ac_sys_live--;
}
static uint64_t sim_ac_sys_page_pa(void *h, uint64_t page_idx) {
    (void)h;
    return 0x100000000ULL + ((page_idx & 0xFFFFFu) << 12);
}

static void *h_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off) {
    if (fd == SIM_DRM_FD) {
        uint64_t vram_off = 0, bo_sz = 0;
        int is_sys = 0; void *sys_h = NULL;
        pthread_mutex_lock(&g_lock);
        int rc = ls_render_lookup_mmap(g_rdev, (uint64_t)off, &vram_off, &bo_sz, &is_sys, &sys_h);
        pthread_mutex_unlock(&g_lock);
        if (rc != 0) { errno = -rc; return MAP_FAILED; }
        if (is_sys) {
            sim_sys_bo *sb = (sim_sys_bo *)sys_h;
            return sb ? sb->ptr : MAP_FAILED;
        }
        /* Map the EXACT same backing file region as g_vram_base + vram_off! */
        return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, g_vram_fd, (off_t)vram_off);
    }
    int df = 0;
    if (flags & 0x01) df |= MAP_SHARED;
    if (flags & 0x02) df |= MAP_PRIVATE;
    if (flags & 0x10) df |= MAP_FIXED;
    if (flags & 0x20) df |= MAP_ANON;
    return mmap(addr, len, prot, df, fd, (off_t)off);
}
static int h_munmap(void *addr, size_t len) { (void)addr; (void)len; return 0; }

static int h_drmCommand(int fd, unsigned long cmd_idx, void *data, unsigned long sz) {
    (void)sz;
    return h_drmIoctl(fd, 0x40UL + cmd_idx, data);
}
static int h_drmCommandNone(int fd, unsigned long cmd_idx) { return h_drmCommand(fd, cmd_idx, NULL, 0); }
static int h_fcntl(int fd, int cmd, ...) {
    va_list ap; va_start(ap, cmd); long arg = va_arg(ap, long); va_end(ap);
    if (fd == SIM_DRM_FD) return (cmd == 1030 || cmd == 0) ? SIM_DRM_FD : 0;
    if (cmd == 0) return fcntl(fd, F_DUPFD, (int)arg);
    if (cmd == 1030) return fcntl(fd, F_DUPFD_CLOEXEC, (int)arg);
    return 0;
}
static intptr_t wsi_stub(void) { return 0; }

static void *resolve_sym(void *ctx, const char *name) {
    (void)ctx;
    static const struct { const char *n; void *p; } T[] = {
        {"drmGetDevices2", h_drmGetDevices2}, {"drmGetDevices", h_drmGetDevices},
        {"drmFreeDevice", h_drmFreeDevice}, {"drmFreeDevices", h_drmFreeDevices},
        {"drmGetDevice2", h_drmGetDevice2}, {"drmGetVersion", h_drmGetVersion},
        {"drmFreeVersion", h_drmFreeVersion}, {"drmGetCap", h_drmGetCap},
        {"drmIoctl", h_drmIoctl},
        {"drmCommandWriteRead", h_drmCommand}, {"drmCommandWrite", h_drmCommand},
        {"drmCommandRead", h_drmCommand}, {"drmCommandNone", h_drmCommandNone},
        {"drmSyncobjCreate", h_drmSyncobjCreate}, {"drmSyncobjDestroy", h_drmSyncobjDestroy},
        {"drmSyncobjReset", h_drmSyncobjReset}, {"drmSyncobjSignal", h_drmSyncobjSignal},
        {"drmSyncobjTimelineSignal", h_drmSyncobjTimelineSignal},
        {"drmSyncobjWait", h_drmSyncobjWait}, {"drmSyncobjTimelineWait", h_drmSyncobjTimelineWait},
        {"drmSyncobjQuery", h_drmSyncobjQuery}, {"drmSyncobjQuery2", h_drmSyncobjQuery2},
        {"drmSyncobjTransfer", h_drmSyncobjTransfer},
        {"drmSyncobjFDToHandle", wsi_stub}, {"drmSyncobjHandleToFD", wsi_stub},
        {"drmSyncobjImportSyncFile", wsi_stub}, {"drmSyncobjExportSyncFile", wsi_stub},
        {"drmPrimeFDToHandle", wsi_stub}, {"drmPrimeHandleToFD", wsi_stub},
        {"drmAuthMagic", wsi_stub},
        {"ioctl", h_ioctl}, {"open", h_open}, {"open64", h_open}, {"close", h_close},
        {"fcntl", h_fcntl}, {"fcntl64", h_fcntl},
        {"fstat", h_fstat}, {"fstat64", h_fstat}, {"stat", h_stat}, {"stat64", h_stat},
        {"__fxstat", h_fxstat}, {"__fxstat64", h_fxstat}, {"__xstat", h_xstat}, {"__xstat64", h_xstat},
        {"mmap", h_mmap}, {"mmap64", h_mmap}, {"munmap", h_munmap},
    };
    for (size_t i = 0; i < sizeof(T)/sizeof(T[0]); i++) if (!strcmp(T[i].n, name)) return T[i].p;
    if (!strncmp(name, "xcb_", 4) || !strncmp(name, "wl_", 3) ||
        !strncmp(name, "XGet", 4) || !strncmp(name, "xshmfence_", 10) ||
        !strncmp(name, "drmMode", 7) || !strncmp(name, "drmCrtc", 7) ||
        !strcmp(name, "drmHandleEvent")) {
        return (void *)wsi_stub;
    }
    return NULL;
}

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

/* Minimal SPIR-V 1.0 Compute Shader: void main() {} (empty valid compute kernel) */
static const uint32_t kCompSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x00000006, 0x00000000,
    0x00020011, 0x00000001, /* OpCapability Shader */
    0x0003000e, 0x00000000, 0x00000001, /* OpMemoryModel Logical GLSL450 */
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, /* OpEntryPoint GLCompute %4 "main" */
    0x00060010, 0x00000004, 0x00000011, 1, 1, 1, /* LocalSize 1 1 1 */
    0x00020013, 0x00000002, /* %2 = OpTypeVoid */
    0x00030021, 0x00000003, 0x00000002, /* %3 = OpTypeFunction %2 */
    0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005,
    0x000100fd, 0x00010038
};

/* Minimal SPIR-V 1.0 Vertex Shader: gl_Position = vec4(0,0,0,1) */
static const uint32_t kVertSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x0000000d, 0x00000000,
    0x00020011, 0x00000001,
    0x0003000e, 0x00000000, 0x00000001,
    0x0006000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000a,
    0x00040047, 0x0000000a, 0x0000000b, 0x00000000, /* BuiltIn Position */
    0x00020013, 0x00000002,
    0x00030021, 0x00000003, 0x00000002,
    0x00030016, 0x00000006, 32,
    0x00040017, 0x00000007, 0x00000006, 4,
    0x00040020, 0x00000009, 3, 0x00000007, /* Output ptr vec4 */
    0x0004003b, 0x00000009, 0x0000000a, 3, /* %10 = Output Position */
    0x0004002b, 0x00000006, 0x0000000b, 0x3f800000, /* 1.0f */
    0x0007002c, 0x00000007, 0x0000000c, 0x0000000b, 0x0000000b, 0x0000000b, 0x0000000b,
    0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005,
    0x0003003e, 0x0000000a, 0x0000000c,
    0x000100fd, 0x00010038
};

/* Minimal SPIR-V 1.0 Fragment Shader: outColor = vec4(1,0,0,1) */
static const uint32_t kFragSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x0000000e, 0x00000000,
    0x00020011, 0x00000001,
    0x0003000e, 0x00000000, 0x00000001,
    0x0006000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000a,
    0x00030010, 0x00000004, 0x00000007, /* OriginUpperLeft */
    0x00040047, 0x0000000a, 0x0000001e, 0x00000000, /* Location 0 */
    0x00020013, 0x00000002,
    0x00030021, 0x00000003, 0x00000002,
    0x00030016, 0x00000006, 32,
    0x00040017, 0x00000007, 0x00000006, 4,
    0x00040020, 0x00000009, 3, 0x00000007,
    0x0004003b, 0x00000009, 0x0000000a, 3,
    0x0004002b, 0x00000006, 0x0000000b, 0x3f800000,
    0x0004002b, 0x00000006, 0x0000000c, 0x00000000,
    0x0007002c, 0x00000007, 0x0000000d, 0x0000000b, 0x0000000c, 0x0000000c, 0x0000000b,
    0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005,
    0x0003003e, 0x0000000a, 0x0000000d,
    0x000100fd, 0x00010038
};

static const char *get_lib_dir(void) {
    static char buf[512];
    if (!buf[0]) {
        const char *env = getenv("LISUAN_LINUX_LIB_DIR");
        if (env && env[0]) snprintf(buf, sizeof buf, "%s", env);
        else { const char *h = getenv("HOME"); snprintf(buf, sizeof buf, "%s/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu", h ? h : "."); }
    }
    return buf;
}
#define kLibDir (get_lib_dir())

static void *test_dlopen_hook(void *ctx, const char *file, int flags) {
    (void)ctx; (void)flags;
    if (!file) return NULL;
    const char *base = strrchr(file, '/'); base = base ? base + 1 : file;
    if (!strcmp(base, "libSC.so")) {
        char path[512], err[256];
        snprintf(path, sizeof path, "%s/libSC.so", kLibDir);
        elfhost_module *sc = elfhost_load(path, NULL, NULL, err, sizeof err);
        if (!sc) fprintf(stderr, "FAILED loading libSC.so: %s\n", err);
        return sc;
    }
    return NULL;
}

static void preload_host_cxx(void) {
    static const char *kCxx[] = {
        "/Library/GPUBundles/nvmtl/libstdc++.6.dylib",
        "/usr/local/opt/gcc/lib/gcc/current/libstdc++.6.dylib",
    };
    static const char *kGcc[] = {
        "/Library/GPUBundles/nvmtl/libgcc_s.1.1.dylib",
        "/usr/local/opt/gcc/lib/gcc/current/libgcc_s.1.1.dylib",
    };
    for (size_t i = 0; i < sizeof(kGcc)/sizeof(kGcc[0]); i++) {
        if (access(kGcc[i], R_OK) == 0) { (void)dlopen(kGcc[i], RTLD_NOW | RTLD_GLOBAL); break; }
    }
    for (size_t i = 0; i < sizeof(kCxx)/sizeof(kCxx[0]); i++) {
        if (access(kCxx[i], R_OK) == 0) { (void)dlopen(kCxx[i], RTLD_NOW | RTLD_GLOBAL); break; }
    }
    if (access("/usr/local/opt/expat/lib/libexpat.1.dylib", R_OK) == 0) {
        (void)dlopen("/usr/local/opt/expat/lib/libexpat.1.dylib", RTLD_NOW | RTLD_GLOBAL);
    }
}

static uint64_t fake_blit_pa(void *ctx, uint64_t p) {
    return *(const uint64_t *)ctx + p * 4096ULL;
}

static uint64_t g_y_now_ns = 1000000000ULL;
static uint64_t test_y_now_ns(void) { return g_y_now_ns; }

/* ---- 1.3.64 CHECK AK helpers: unified 8-bit/32-bit MMIO timeline + simulated CRTC/Ring0 ---- */
typedef struct { uint32_t kind, off, val; } ak_ev_t; /* 0=r32, 1=w32, 2=r8, 3=w8, 4=post_mhb */
static ak_ev_t g_ak_ev[4096];
static size_t  g_ak_nev = 0;
static uint8_t g_ak_tick_mask = 0;
static int     g_ak_in_reset_vbl = 0;
static int     g_ak_vbl_phase = 0;
static int     g_ak_r0_mode = 0; /* 0=consume 192B on 2nd poll, 1=wedged 0, 2=PCIe 0xffffffff, 3=128->192 in grace, 4=wedged at 128 */
static int     g_ak_r0_polls = 0;
static int     g_ak_post_mhb_ok = 0;

static void ak_rec(uint32_t kind, uint32_t off, uint32_t val) {
    if (g_ak_nev < 4096) g_ak_ev[g_ak_nev++] = (ak_ev_t){ kind, off, val };
}
static uint32_t ak_r32(const volatile uint8_t *addr) {
    uint32_t off = (uint32_t)((const uint8_t *)addr - g_mmio_base);
    uint32_t v = 0;
    if (off == 0x22cd60u) g_ak_in_reset_vbl = 1;
    if (off == 0x90b0u && g_ak_in_reset_vbl) {
        if (g_ak_vbl_phase == 0)      v = 0x08000100u;
        else if (g_ak_vbl_phase == 1) v = 0x00000101u;
        else                          v = 0x08000102u;
        g_ak_vbl_phase++;
        memcpy(g_mmio_base + off, &v, 4);
    } else if (off == 0x10004u) {
        if (g_ak_r0_mode == 2) {
            v = 0xffffffffu;
        } else {
            uint32_t tail = 0;
            memcpy(&tail, g_mmio_base + 0x10008u, 4);
            if (tail >= 192u) {
                int p = ++g_ak_r0_polls;
                if (g_ak_r0_mode == 0 && p >= 2) {
                    memcpy(g_mmio_base + 0x10004u, &tail, 4);
                } else if (g_ak_r0_mode == 3) {
                    uint32_t hsim = (p >= 46) ? tail : ((p >= 10) ? 128u : 0u);
                    memcpy(g_mmio_base + 0x10004u, &hsim, 4);
                } else if (g_ak_r0_mode == 4 && p >= 10) {
                    uint32_t hsim = 128u;
                    memcpy(g_mmio_base + 0x10004u, &hsim, 4);
                }
            }
            memcpy(&v, g_mmio_base + off, 4);
        }
    } else if (off + 4 <= SIM_MMIO_SIZE) {
        memcpy(&v, g_mmio_base + off, 4);
    }
    ak_rec(0u, off, v);
    return v;
}
static void ak_w32(volatile uint8_t *addr, uint32_t val) {
    uint32_t off = (uint32_t)((uint8_t *)addr - g_mmio_base);
    if (off == 0x22d010u) g_ak_in_reset_vbl = 0;
    if (off == 0x10008u)  g_ak_r0_polls = 0;
    if (off + 4 <= SIM_MMIO_SIZE) memcpy(g_mmio_base + off, &val, 4);
    ak_rec(1u, off, val);
}
static uint8_t ak_r8(const volatile uint8_t *addr) {
    uint32_t off = (uint32_t)((const uint8_t *)addr - g_mmio_base);
    uint8_t v = (off < SIM_MMIO_SIZE) ? g_mmio_base[off] : 0u;
    ak_rec(2u, off, (uint32_t)v);
    return v;
}
static void ak_w8(volatile uint8_t *addr, uint8_t val) {
    uint32_t off = (uint32_t)((uint8_t *)addr - g_mmio_base);
    if (off < SIM_MMIO_SIZE) g_mmio_base[off] = val;
    ak_rec(3u, off, (uint32_t)val);
}
static void ak_udelay(uint32_t us) {
    if (us == 40u) {
        for (uint32_t ci = 0u; ci < 4u; ci++) {
            if (g_ak_tick_mask & (1u << ci)) {
                uint32_t off = 0x90b0u + (ci << 12);
                uint32_t cur = 0;
                memcpy(&cur, g_mmio_base + off, 4);
                cur = (cur & ~0x01ffffffu) | ((cur + 16u) & 0x01ffffffu);
                memcpy(g_mmio_base + off, &cur, 4);
            }
        }
    }
}
static void ak_msleep(uint32_t ms) { (void)ms; }
static void ak_post_mhb_cb(void *ctx) {
    (void)ctx;
    uint32_t irq_en = 0, mhb_st = 0;
    memcpy(&irq_en, g_mmio_base + 0x22c028u, 4);
    memcpy(&mhb_st, g_mmio_base + 0x180b4u, 4);
    uint8_t sr38_3 = g_mmio_base[0x5638u];
    uint8_t sr32_3 = g_mmio_base[0x5632u];
    if (irq_en == 0u && mhb_st == 0u && (sr38_3 & 0x06u) == 0u && (sr32_3 & 0x03u) == 0u) {
        g_ak_post_mhb_ok = 1;
    }
    ak_rec(4u, 0u, 0u);
    /* Simulate safe post-MHB MSI arm (Phb+DPE+MHB+Mailbox, strictly zero VPU bits) */
    ak_w32(g_mmio_base + 0x22c028u, 0x00800051u);
}
static int ak_find_ev(size_t from, uint32_t kind, uint32_t off, int match_val, uint32_t val, uint32_t mask) {
    for (size_t i = from; i < g_ak_nev; i++) {
        if (g_ak_ev[i].kind != kind || g_ak_ev[i].off != off) continue;
        if (!match_val || (g_ak_ev[i].val & mask) == val) return (int)i;
    }
    return -1;
}

int main(void) {
    printf("=== Stage 1B Offline End-to-End Test: REAL libvulkan_gf.so -> REAL ls_render_core.c ===\n");

    /* 1. Create 256 MiB file-backed simulated VRAM + 8 MiB MMIO */
    char tmpl[] = "/tmp/ls_sim_vram_XXXXXX";
    g_vram_fd = mkstemp(tmpl);
    if (g_vram_fd < 0) { perror("mkstemp"); return 1; }
    unlink(tmpl);
    if (ftruncate(g_vram_fd, (off_t)SIM_VRAM_SIZE) != 0) { perror("ftruncate"); return 1; }
    g_vram_base = mmap(NULL, SIM_VRAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_vram_fd, 0);
    g_mmio_base = mmap(NULL, SIM_MMIO_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (g_vram_base == MAP_FAILED || g_mmio_base == MAP_FAILED) { perror("mmap"); return 1; }

    /* Fill GOP reserved region [0..32 MiB) with 0xA5 sentinel to verify ZERO corruption */
    memset(g_vram_base, 0xA5, SIM_GOP_RESERVE);

    /* 2. Bind ops & initialize REAL ls_render_core */
    ls_hw_ops ops = { sim_r32, sim_w32, sim_zalloc, sim_zfree };
    ls_render_bind_ops(&ops);

    ls_render_env env;
    memset(&env, 0, sizeof env);
    env.mmio_base = g_mmio_base;
    env.vram_cpu_base = g_vram_base;
    env.visual_vram_size = SIM_VRAM_SIZE;
    env.total_vram_size = 12ULL << 30;
    env.vram_reserve_low = SIM_GOP_RESERVE;
    env.slc_mask = 0x00ffffffu;
    env.mhb_num = 6;
    env.cl_size = 3;
    env.init_mhb_pci = 1;
    env.now_ns_fn = sim_now_ns;
    env.sysmem_alloc_fn = sim_sys_alloc;
    env.sysmem_free_fn = sim_sys_free;
    env.sysmem_page_pa_fn = sim_sys_page_pa;

    env.card_info.device_id = 0x5006;
    env.card_info.vendor_id = 0x4c54;
    env.card_info.chip_id = 0x5000;
    env.card_info.local_heap_alignment = 64 * 1024;
    env.card_info.pcie_heap_alignment = 4096;
    env.card_info.seg_count = 3;
    env.card_info.seg_descriptors[0].size = SIM_VRAM_SIZE - SIM_GOP_RESERVE;
    env.card_info.seg_descriptors[0].flags = 0x2;
    env.card_info.seg_descriptors[1].size = (12ULL * 1024 - 256ULL) * 1024 * 1024;
    env.card_info.seg_descriptors[1].flags = 0x0;
    env.card_info.seg_descriptors[2].size = 16ULL << 30;
    env.card_info.seg_descriptors[2].flags = 0x7;
    env.card_info.gpuva_start = 0;
    env.card_info.gpuva_size = 1ULL << 40;
    env.card_info.gpuva_bypass_start = 0;
    env.card_info.gpuva_bypass_size = 24ULL << 30;
    env.card_info.dma_buffer_private_data_size = 0x8000;
    env.card_info.gpc_slc_mask = 0x00ffffffu;
    env.card_info.mhb_num = 6;
    env.card_info.cl_size = 3;
    env.card_info.luid_low = 0x4c545006;
    env.card_info.luid_high = 1;
    env.card_info.msaa_2x_enable = 1;
    env.card_info.pcie_gen = 4;
    env.card_info.pci_bus = 1;

    g_rdev = ls_render_create(&env);
    if (!g_rdev) { fprintf(stderr, "ls_render_create failed\n"); return 1; }
    if (ls_render_hw_init(g_rdev) != 0) { fprintf(stderr, "ls_render_hw_init failed\n"); return 1; }
    ls_render_set_owner_proc(g_rdev, 0x1001ULL, 1001, "TestVkApp");

    ls_render_diag d0;
    ls_render_get_diag(g_rdev, &d0);
    printf("[1] ls_render_hw_init OK: mmio_ops=%zu, pt_l0=0x%llx, ring0_va=0x%llx, init_ring0_tail=%u B\n",
           g_nmrec, (unsigned long long)d0.pt_l0_vram_off, (unsigned long long)d0.ring0_bypass_va, d0.ring0_tail_bytes);
    for (size_t i = 0; i < g_nmrec; i++) {
        printf("    MMIO %s +0x%05x = 0x%08x\n", g_mrec[i].is_w ? "W" : "R", g_mrec[i].off, g_mrec[i].val);
    }

    /* 3. Load REAL Linux libvulkan_gf.so + libSC.so via elfhost */
    preload_host_cxx();
    elfhost_resolver res = { resolve_sym, test_dlopen_hook, NULL };
    char vk_path[512], err[256];
    snprintf(vk_path, sizeof vk_path, "%s/libvulkan_gf.so", kLibDir);
    elfhost_module *vklib = elfhost_load(vk_path, &res, NULL, err, sizeof err);
    if (!vklib) { fprintf(stderr, "elfhost_load failed: %s\n", err); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)elfhost_sym(vklib, "vk_icdGetInstanceProcAddr");
    if (!gipa) { fprintf(stderr, "vk_icdGetInstanceProcAddr not found\n"); return 1; }

    /* 4. Create Vulkan Instance -> PhysicalDevice -> Device -> Queue */
    typedef VkResult (*PFN_CreateInstance)(const void *, const void *, VkInstance *);
    typedef VkResult (*PFN_EnumPhys)(VkInstance, uint32_t *, VkPhysicalDevice *);
    typedef void (*PFN_GetPhysProps)(VkPhysicalDevice, void *);
    typedef VkResult (*PFN_CreateDevice)(VkPhysicalDevice, const void *, const void *, VkDevice *);
    typedef void (*PFN_GetQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);

    PFN_CreateInstance pCreateInst = (PFN_CreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "s1b-111", 1, "ls", 1, VK_API_VERSION_1_3 };
    struct { uint32_t sType; const void *pNext; uint32_t flags; const void *pApp; uint32_t nl; const char *const *l; uint32_t ne; const char *const *e; } ici = {1, NULL, 0, &app};
    VkInstance inst = NULL;
    if (pCreateInst(&ici, NULL, &inst) != 0) { fprintf(stderr, "vkCreateInstance failed\n"); return 1; }

    PFN_EnumPhys pEnum = (PFN_EnumPhys)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_GetPhysProps pProps = (PFN_GetPhysProps)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_CreateDevice pCreateDev = (PFN_CreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");

    uint32_t nphys = 1; VkPhysicalDevice phys = NULL;
    if (pEnum(inst, &nphys, &phys) != 0 || nphys < 1) { fprintf(stderr, "vkEnumeratePhysicalDevices failed (%u)\n", nphys); return 1; }
    struct { uint32_t api, drv, vid, did, type; char name[256]; uint8_t pad[1024]; } props;
    memset(&props, 0, sizeof props);
    pProps(phys, &props);
    printf("[2] Vulkan EnumeratePhysicalDevices OK: %s (vid=0x%04x did=0x%04x api=%u.%u.%u)\n",
           props.name, props.vid, props.did, props.api >> 22, (props.api >> 12) & 0x3ff, props.api & 0xfff);

    float prio = 1.0f;
    struct { uint32_t sType; const void *pNext; uint32_t flags, qfi, qc; const float *p; } qci = {2, NULL, 0, 0, 1, &prio};
    struct { uint32_t sType; const void *pNext; uint32_t flags, nq; const void *q; uint32_t nl; const char *const *l; uint32_t ne; const char *const *e; const void *f; } dci = {3, NULL, 0, 1, &qci};
    VkDevice dev = NULL;
    if (pCreateDev(phys, &dci, NULL, &dev) != 0) { fprintf(stderr, "vkCreateDevice failed\n"); return 1; }

    PFN_GetQueue pGetQ = (PFN_GetQueue)gdpa(dev, "vkGetDeviceQueue");
    VkQueue q = NULL; pGetQ(dev, 0, 0, &q);
    printf("[3] vkCreateDevice + vkGetDeviceQueue OK\n");

    /* 5. Compile Compute + Vertex + Fragment SPIR-V via libSC.so, create Compute pipeline, record & submit */
    typedef VkResult (*PFN_CreateSM)(VkDevice, const void *, const void *, VkShaderModule *);
    typedef VkResult (*PFN_CreatePL)(VkDevice, const void *, const void *, VkPipelineLayout *);
    typedef VkResult (*PFN_CreateCP)(VkDevice, uint64_t, uint32_t, const void *, const void *, VkPipeline *);
    typedef VkResult (*PFN_CreatePool)(VkDevice, const void *, const void *, VkCommandPool *);
    typedef VkResult (*PFN_AllocCB)(VkDevice, const void *, VkCommandBuffer *);
    typedef VkResult (*PFN_BeginCB)(VkCommandBuffer, const void *);
    typedef void (*PFN_BindPipe)(VkCommandBuffer, uint32_t, VkPipeline);
    typedef void (*PFN_Dispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
    typedef VkResult (*PFN_EndCB)(VkCommandBuffer);
    typedef VkResult (*PFN_Submit)(VkQueue, uint32_t, const void *, VkFence);

    PFN_CreateSM   pCreateSM   = (PFN_CreateSM)gdpa(dev, "vkCreateShaderModule");
    PFN_CreatePL   pCreatePL   = (PFN_CreatePL)gdpa(dev, "vkCreatePipelineLayout");
    PFN_CreateCP   pCreateCP   = (PFN_CreateCP)gdpa(dev, "vkCreateComputePipelines");
    PFN_CreatePool pCreatePool = (PFN_CreatePool)gdpa(dev, "vkCreateCommandPool");
    PFN_AllocCB    pAllocCB    = (PFN_AllocCB)gdpa(dev, "vkAllocateCommandBuffers");
    PFN_BeginCB    pBeginCB    = (PFN_BeginCB)gdpa(dev, "vkBeginCommandBuffer");
    PFN_BindPipe   pBindPipe   = (PFN_BindPipe)gdpa(dev, "vkCmdBindPipeline");
    PFN_Dispatch   pDispatch   = (PFN_Dispatch)gdpa(dev, "vkCmdDispatch");
    PFN_EndCB      pEndCB      = (PFN_EndCB)gdpa(dev, "vkEndCommandBuffer");
    PFN_Submit     pSubmit     = (PFN_Submit)gdpa(dev, "vkQueueSubmit");

    struct { uint32_t sType; const void *pNext; uint32_t flags; size_t sz; const uint32_t *code; } smci = {16, NULL, 0, sizeof kCompSpv, kCompSpv};
    VkShaderModule smComp = 0, smVert = 0, smFrag = 0;
    if (pCreateSM(dev, &smci, NULL, &smComp) != 0) { fprintf(stderr, "CreateSM comp failed\n"); return 1; }
    smci.sz = sizeof kVertSpv; smci.code = kVertSpv;
    if (pCreateSM(dev, &smci, NULL, &smVert) != 0) { fprintf(stderr, "CreateSM vert failed\n"); return 1; }
    smci.sz = sizeof kFragSpv; smci.code = kFragSpv;
    if (pCreateSM(dev, &smci, NULL, &smFrag) != 0) { fprintf(stderr, "CreateSM frag failed\n"); return 1; }

    struct { uint32_t sType; const void *pNext; uint32_t flags, nsl; const void *sl; uint32_t npc; const void *pc; } plci = {30};
    VkPipelineLayout pl = 0;
    if (pCreatePL(dev, &plci, NULL, &pl) != 0) { fprintf(stderr, "CreatePL failed\n"); return 1; }

    struct {
        uint32_t sType; const void *pNext; uint32_t flags;
        struct { uint32_t sType; const void *pNext; uint32_t flags, stage; VkShaderModule mod; const char *name; const void *spec; } stage;
        VkPipelineLayout layout; VkPipeline base; int32_t baseIdx;
    } cpci = {29, NULL, 0, {18, NULL, 0, 0x20, smComp, "main", NULL}, pl, 0, -1};
    VkPipeline cpipe = 0;
    if (pCreateCP(dev, 0, 1, &cpci, NULL, &cpipe) != 0) { fprintf(stderr, "CreateComputePipelines failed\n"); return 1; }
    printf("[4] Compute Pipeline compiled via libSC.so -> G100 ISA (handle=0x%llx)\n", (unsigned long long)cpipe);

    struct { uint32_t sType; const void *pNext; uint32_t flags, qfi; } poolci = {39, NULL, 0, 0};
    VkCommandPool pool = 0;
    if (pCreatePool(dev, &poolci, NULL, &pool) != 0) { fprintf(stderr, "CreateCommandPool failed\n"); return 1; }
    struct { uint32_t sType; const void *pNext; VkCommandPool pool; uint32_t level, count; } cbai = {40, NULL, pool, 0, 1};
    VkCommandBuffer cb = NULL;
    if (pAllocCB(dev, &cbai, &cb) != 0) { fprintf(stderr, "AllocCB failed\n"); return 1; }

    struct { uint32_t sType; const void *pNext; uint32_t flags; const void *inh; } cbbi = {42, NULL, 0, NULL};
    pBeginCB(cb, &cbbi);
    pBindPipe(cb, 1 /* VK_PIPELINE_BIND_POINT_COMPUTE */, cpipe);
    pDispatch(cb, 1, 1, 1);
    pEndCB(cb);

    struct { uint32_t sType; const void *pNext; uint32_t nws; const void *ws, *wm; uint32_t ncb; const VkCommandBuffer *cbs; uint32_t nss; const void *ss; } si = {4, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    size_t mmio_before = g_nmrec;
    VkResult sr = pSubmit(q, 1, &si, 0);
    printf("[5] Compute vkQueueSubmit -> %d (captured DMAs=%zu, new MMIO ops=%zu)\n", sr, g_nsub_dmas, g_nmrec - mmio_before);
    if (sr != 0 || g_nsub_dmas == 0) { fprintf(stderr, "FAIL: compute submit failed\n"); return 1; }

    /* 5b. Full 256x256 BGRA8 Graphics Triangle RenderPass + Draw + Submit! */
    PFN_vkCreateImage             pCreateImg  = (PFN_vkCreateImage)gdpa(dev, "vkCreateImage");
    PFN_vkGetImageMemoryRequirements pImgReq  = (PFN_vkGetImageMemoryRequirements)gdpa(dev, "vkGetImageMemoryRequirements");
    PFN_vkAllocateMemory          pAllocMem   = (PFN_vkAllocateMemory)gdpa(dev, "vkAllocateMemory");
    PFN_vkBindImageMemory         pBindImg    = (PFN_vkBindImageMemory)gdpa(dev, "vkBindImageMemory");
    PFN_vkCreateImageView         pCreateIV   = (PFN_vkCreateImageView)gdpa(dev, "vkCreateImageView");
    PFN_vkCreateRenderPass        pCreateRP   = (PFN_vkCreateRenderPass)gdpa(dev, "vkCreateRenderPass");
    PFN_vkCreateFramebuffer       pCreateFB   = (PFN_vkCreateFramebuffer)gdpa(dev, "vkCreateFramebuffer");
    PFN_vkCreateGraphicsPipelines pCreateGP   = (PFN_vkCreateGraphicsPipelines)gdpa(dev, "vkCreateGraphicsPipelines");
    PFN_vkCmdBeginRenderPass      pBeginRP    = (PFN_vkCmdBeginRenderPass)gdpa(dev, "vkCmdBeginRenderPass");
    PFN_vkCmdDraw                 pDraw       = (PFN_vkCmdDraw)gdpa(dev, "vkCmdDraw");
    PFN_vkCmdEndRenderPass        pEndRP      = (PFN_vkCmdEndRenderPass)gdpa(dev, "vkCmdEndRenderPass");

    VkImageCreateInfo ici2 = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D,
        VK_FORMAT_B8G8R8A8_UNORM, {256, 256, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img = 0; VkDeviceMemory imem = 0; VkImageView iv = 0;
    if (pCreateImg(dev, &ici2, NULL, &img) != 0) { fprintf(stderr, "CreateImage failed\n"); return 1; }
    VkMemoryRequirements mr; pImgReq(dev, img, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, 0 };
    if (pAllocMem(dev, &mai, NULL, &imem) != 0 || pBindImg(dev, img, imem, 0) != 0) { fprintf(stderr, "BindImageMemory failed\n"); return 1; }
    VkImageViewCreateInfo ivci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D,
        VK_FORMAT_B8G8R8A8_UNORM, {0,0,0,0}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1} };
    if (pCreateIV(dev, &ivci, NULL, &iv) != 0) { fprintf(stderr, "CreateImageView failed\n"); return 1; }

    VkAttachmentDescription att = { 0, VK_FORMAT_B8G8R8A8_UNORM, VK_SAMPLE_COUNT_1_BIT,
        VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
        VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subp = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &cref, NULL, NULL, 0, NULL };
    VkRenderPassCreateInfo rpci = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &att, 1, &subp, 0, NULL };
    VkRenderPass rp = 0; VkFramebuffer fb = 0;
    if (pCreateRP(dev, &rpci, NULL, &rp) != 0) { fprintf(stderr, "CreateRenderPass failed\n"); return 1; }
    VkFramebufferCreateInfo fbci = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, rp, 1, &iv, 256, 256, 1 };
    if (pCreateFB(dev, &fbci, NULL, &fb) != 0) { fprintf(stderr, "CreateFramebuffer failed\n"); return 1; }

    VkPipelineShaderStageCreateInfo stages[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, smVert, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, smFrag, "main", NULL }
    };
    VkPipelineVertexInputStateCreateInfo vis = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ias = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0 };
    VkViewport vp = { 0, 0, 256, 256, 0, 1 }; VkRect2D sc = { {0, 0}, {256, 256} };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, &vp, 1, &sc };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, 0, 0, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, 0, 0, 0, 0, 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { 0, 0, 0, 0, 0, 0, 0, 0xf };
    VkPipelineColorBlendStateCreateInfo cbs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, 0, 0, 1, &cba, {0,0,0,0} };
    VkGraphicsPipelineCreateInfo gpci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, NULL, 0, 2, stages, &vis, &ias, NULL, &vps, &rs, &ms, NULL, &cbs, NULL, pl, rp, 0, 0, -1 };
    VkPipeline gpipe = 0;
    if (pCreateGP(dev, 0, 1, &gpci, NULL, &gpipe) != 0) { fprintf(stderr, "CreateGraphicsPipelines failed\n"); return 1; }

    VkCommandBuffer gcb = NULL;
    if (pAllocCB(dev, &cbai, &gcb) != 0) { fprintf(stderr, "AllocCB gfx failed\n"); return 1; }
    pBeginCB(gcb, &cbbi);
    VkClearValue cv = { .color = { .float32 = { 0.0f, 0.0f, 0.25f, 1.0f } } };
    VkRenderPassBeginInfo rpbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, rp, fb, {{0,0},{256,256}}, 1, &cv };
    pBeginRP(gcb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    pBindPipe(gcb, VK_PIPELINE_BIND_POINT_GRAPHICS, gpipe);
    pDraw(gcb, 3, 1, 0, 0);
    pEndRP(gcb);
    pEndCB(gcb);

    si.cbs = &gcb;
    sr = pSubmit(q, 1, &si, 0);
    printf("[5b] Graphics Triangle vkQueueSubmit -> %d (total captured DMAs=%zu, new MMIO ops=%zu)\n", sr, g_nsub_dmas, g_nmrec - mmio_before);
    if (sr != 0 || g_nsub_dmas < 4) { fprintf(stderr, "FAIL: graphics submit failed\n"); return 1; }

    /* 6. Hardware-level verification! */
    int fails = 0;

    /* Check A: GOP region [0..32 MiB) untouched! */
    size_t gop_dirty = 0;
    for (size_t i = 0; i < SIM_GOP_RESERVE; i++) if (g_vram_base[i] != 0xA5) { gop_dirty++; break; }
    printf("  [CHECK A] GOP [0..32 MiB) untouched: %s\n", gop_dirty == 0 ? "PASS (0 bytes modified)" : "FAIL");
    if (gop_dirty) fails++;

    /* Check B: Walk REAL hardware 3-level L0->L1->L2 PTEs for every submitted DMA! */
    for (size_t i = 0; i < g_nsub_dmas; i++) {
        uint64_t pa = 0; uint32_t pte = 0;
        int wrc = ls_render_walk_pt(g_rdev, g_sub_dmas[i].gpu_va, &pa, &pte);
        int is_sys = (pte & 4u) != 0;
        if (wrc != 0 || (!is_sys && (pa < SIM_GOP_RESERVE || pa >= SIM_VRAM_SIZE)) || (is_sys && pa < 0x100000000ULL)) {
            printf("  [CHECK B] DMA[%zu] va=0x%llx sz=%u PT WALK FAILED (rc=%d pa=0x%llx pte=0x%08x)\n",
                   i, (unsigned long long)g_sub_dmas[i].gpu_va, g_sub_dmas[i].size, wrc, (unsigned long long)pa, pte);
            fails++;
        } else {
            printf("  [CHECK B] DMA[%zu] va=0x%llx sz=%u B -> PT WALK PASS! (%s pa=0x%llx pte=0x%08x)\n",
                   i, (unsigned long long)g_sub_dmas[i].gpu_va, g_sub_dmas[i].size,
                   is_sys ? "SYSMEM" : "VRAM", (unsigned long long)pa, pte);
        }
    }

    /* Check C: Ring0 tail advanced & MMIO_TAIL doorbell (0x10008) written! */
    ls_render_diag d1;
    ls_render_get_diag(g_rdev, &d1);
    int saw_doorbell = 0;
    for (size_t i = mmio_before; i < g_nmrec; i++) {
        if (g_mrec[i].is_w && g_mrec[i].off == 0x10008 && g_mrec[i].val == d1.ring0_tail_bytes) saw_doorbell = 1;
    }
    printf("  [CHECK C] Ring0 doorbell (MMIO +0x10008 == %u B, submits=%llu, fence=%llu): %s\n",
           d1.ring0_tail_bytes, (unsigned long long)d1.submits, (unsigned long long)d1.last_fence,
           saw_doorbell ? "PASS" : "FAIL");
    if (!saw_doorbell || d1.submits < 1) fails++;

    /* Check D (Stage 4A): Multi-process procid VM isolation + PT page recycling! */
    {
        const uint64_t ownerA = 0xAAAA1111ULL, ownerB = 0xBBBB2222ULL, ownerC = 0xCCCC3333ULL;
        ls_gem_create_uapi gcA = { .sizeInByte = 65536, .align = 4096, .preferredDomain = 1 };
        ls_gem_create_uapi gcB = { .sizeInByte = 65536, .align = 4096, .preferredDomain = 1 };
        ls_gem_map_gpuva_uapi gmA = { 0 }, gmB = { 0 };

        ls_render_set_owner(g_rdev, ownerA);
        int rcA1 = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcA);
        gmA.buffer = gcA.buffer;
        int rcA2 = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmA);

        ls_render_set_owner(g_rdev, ownerB);
        int rcB1 = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcB);
        gmB.buffer = gcB.buffer;
        int rcB2 = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmB);

        int pidA = ls_render_owner_procid(g_rdev, ownerA);
        int pidB = ls_render_owner_procid(g_rdev, ownerB);
        uint64_t paA = 0, paB = 0; uint32_t pteA = 0, pteB = 0;
        int wA = ls_render_walk_pt_owner(g_rdev, ownerA, gmA.gpu_va, &paA, &pteA);
        int wB = ls_render_walk_pt_owner(g_rdev, ownerB, gmB.gpu_va, &paB, &pteB);

        /* Both VMs should get identical base GPUVA 0x1000000000 yet distinct procid & distinct VRAM PA! */
        int iso_ok = (rcA1 == 0 && rcA2 == 0 && rcB1 == 0 && rcB2 == 0 &&
                      pidA >= 1 && pidB >= 1 && pidA != pidB &&
                      gmA.gpu_va == gmB.gpu_va &&
                      wA == 0 && wB == 0 && paA != paB);

        ls_render_diag d_before_rel, d_after_rel, d_after_reuse;
        ls_render_get_diag(g_rdev, &d_before_rel);
        ls_render_release_owner(g_rdev, ownerB);
        ls_render_get_diag(g_rdev, &d_after_rel);

        /* Verify Owner A's PT still intact after Owner B exits, and Owner B's procid + PT pages reclaimed */
        uint64_t paA2 = 0;
        int wA2 = ls_render_walk_pt_owner(g_rdev, ownerA, gmA.gpu_va, &paA2, NULL);
        int pidB_after = ls_render_owner_procid(g_rdev, ownerB);

        /* Owner C should reuse freed procid (pidB) and recycled PT pages! */
        ls_gem_create_uapi gcC = { .sizeInByte = 65536, .align = 4096, .preferredDomain = 1 };
        ls_gem_map_gpuva_uapi gmC = { 0 };
        ls_render_set_owner(g_rdev, ownerC);
        int rcC1 = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcC);
        gmC.buffer = gcC.buffer;
        int rcC2 = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmC);
        int pidC = ls_render_owner_procid(g_rdev, ownerC);
        ls_render_get_diag(g_rdev, &d_after_reuse);

        int rec_ok = (wA2 == 0 && paA2 == paA && pidB_after < 0 &&
                      d_after_rel.active_vms == d_before_rel.active_vms - 1 &&
                      d_after_rel.pt_free_pages >= d_before_rel.pt_free_pages + 3 &&
                      rcC1 == 0 && rcC2 == 0 && pidC == pidB &&
                      d_after_reuse.pt_free_pages <= d_after_rel.pt_free_pages - 3);

        ls_render_release_owner(g_rdev, ownerA);
        ls_render_release_owner(g_rdev, ownerC);

        printf("  [CHECK D] Stage 4A multi-proc VM isolation (pidA=%d pidB=%d same_va=0x%llx paA=0x%llx paB=0x%llx) & PT recycle (pidC=%d free=%u->%u->%u): %s\n",
               pidA, pidB, (unsigned long long)gmA.gpu_va, (unsigned long long)paA, (unsigned long long)paB,
               pidC, d_before_rel.pt_free_pages, d_after_rel.pt_free_pages, d_after_reuse.pt_free_pages,
               (iso_ok && rec_ok) ? "PASS" : "FAIL");
        if (!iso_ok || !rec_ok) fails++;
    }

    /* Check E (Stage 5): 20 concurrent VMs sharing 13 hardware procids via LRU */
    {
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        ls_render_diag d0e;
        ls_render_get_diag(g_rdev, &d0e);
        *sim_fence = d0e.last_fence;
        memcpy(g_mmio_base + 0x10004, &d0e.ring0_tail_bytes, 4);
        int ok20 = 1;
        for (int k = 0; k < 20; k++) {
            uint64_t ow = 0xEE000000ULL + (uint64_t)k;
            ls_render_set_owner(g_rdev, ow);
            ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi gm = { 0 };
            if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc) != 0) { ok20 = 0; break; }
            gm.buffer = gc.buffer;
            if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm) != 0) { ok20 = 0; break; }
            /* Submit a minimal 1-DMA CS to exercise LRU procid acquisition beyond 13 */
            ls_dma_info_uapi dm = { .dma_gpu_va = gm.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi cs;
            memset(&cs, 0, sizeof cs);
            cs.context = 1; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;
            if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs) != 0) { ok20 = 0; break; }
            /* Advance simulated GPU fence & Ring0 head so prior procids retire cleanly */
            ls_render_diag dt;
            ls_render_get_diag(g_rdev, &dt);
            *sim_fence = dt.last_fence;
            memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);
            int pid = ls_render_owner_procid(g_rdev, ow);
            if (pid < 1 || pid > 13) { ok20 = 0; break; }
        }
        ls_render_diag d20;
        ls_render_get_diag(g_rdev, &d20);
        if (d20.active_vms < 20) ok20 = 0;
        for (int k = 0; k < 20; k++) ls_render_release_owner(g_rdev, 0xEE000000ULL + (uint64_t)k);
        printf("  [CHECK E] Stage 5 20-process VM + 13-procid LRU multiplexing (peak active_VMs=%u): %s\n",
               d20.active_vms, ok20 ? "PASS" : "FAIL");
        if (!ok20) fails++;
    }

    /* Check F (Stage 5): Hardware DMA Blit (IOSurface sysmem -> BAR0 scanout) + surface cache hit */
    {
        uint64_t base_pa = 0x200000000ULL;
        uint64_t f1 = 0, f2 = 0, foff1 = 0, foff2 = 0;
        /* Blit 256 KiB (64 pages) to BAR0 offset 0x0 twice (miss -> hit) */
        int b1 = ls_render_blit_submit(g_rdev, 0x1234u, 256u * 1024u, 0x0ULL, fake_blit_pa, &base_pa, &f1, &foff1);
        int b2 = ls_render_blit_submit(g_rdev, 0x1234u, 256u * 1024u, 0x100000ULL, fake_blit_pa, &base_pa, &f2, &foff2);
        uint64_t src_pa = 0, dst_pa = 0;
        int ws = ls_render_walk_pt_owner(g_rdev, 0x4C53424C4954ULL, 0x1000000000ULL + 4096ULL, &src_pa, NULL);
        int wd = ls_render_walk_pt_owner(g_rdev, 0x4C53424C4954ULL, 0x2000000000ULL + 0x100000ULL, &dst_pa, NULL);
        int blit_ok = (b1 == 0 && b2 == 0 && f2 == f1 + 1 && foff1 == foff2 &&
                       ws == 0 && src_pa == base_pa + 4096ULL &&
                       wd == 0 && dst_pa == 0x100000ULL);
        printf("  [CHECK F] Stage 5 HW raw_blit submit+cache (f=%llu->%llu src_pa=0x%llx dst_pa=0x%llx): %s\n",
               (unsigned long long)f1, (unsigned long long)f2,
               (unsigned long long)src_pa, (unsigned long long)dst_pa,
               blit_ok ? "PASS" : "FAIL");
        if (!blit_ok) fails++;
    }

    /* Check G (1.3.15 Fix A): Ring0 mmio_head free-space & wrap guard (never laps head) */
    {
        /* Temporarily disable 1.3.16 hw_submission_limit so this test saturates the 64KiB Ring0 itself */
        ls_render_set_sched_config(g_rdev, 0, 0);
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        uint64_t ow = 0xAA000001ULL;
        ls_render_set_owner(g_rdev, ow);
        ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
        ls_gem_map_gpuva_uapi gm = { 0 };
        ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc);
        gm.buffer = gc.buffer;
        ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm);
        ls_dma_info_uapi dm = { .dma_gpu_va = gm.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
        ls_submit_cmd_uapi cs;
        memset(&cs, 0, sizeof cs);
        cs.context = 1; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;

        /* Freeze mmio_head = 0 and submit until wrap guard triggers -EAGAIN */
        uint32_t zero_head = 0u;
        memcpy(g_mmio_base + 0x10004, &zero_head, 4);
        int saw_wrap_eagain = 0;
        ls_render_diag dbef, daft;
        for (int iter = 0; iter < 512; iter++) {
            ls_render_get_diag(g_rdev, &dbef);
            int r = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs);
            if (r == -EAGAIN) {
                ls_render_get_diag(g_rdev, &daft);
                /* Verify tail & last_fence did NOT mutate on -EAGAIN */
                if (daft.ring0_tail_bytes == dbef.ring0_tail_bytes &&
                    daft.last_fence == dbef.last_fence &&
                    daft.ring_wait_hits == dbef.ring_wait_hits + 1u) {
                    saw_wrap_eagain = 1;
                }
                break;
            }
            if (r != 0) break;
        }
        /* Advance head to 0x4000 (16 KiB) -> wrap must now succeed cleanly with new tail < 0x4000 */
        uint32_t head16k = 0x4000u;
        memcpy(g_mmio_base + 0x10004, &head16k, 4);
        int rc_wrap = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs);
        ls_render_diag dw;
        ls_render_get_diag(g_rdev, &dw);
        int wrap_ok = (rc_wrap == 0 && dw.ring0_tail_bytes > 0u && dw.ring0_tail_bytes < head16k);

        /* Continue submitting with head frozen at 0x4000 -> linear guard must return -EAGAIN before reaching 0x4000 */
        int saw_lin_eagain = 0;
        for (int iter = 0; iter < 256; iter++) {
            int r = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs);
            if (r == -EAGAIN) { saw_lin_eagain = 1; break; }
            if (r != 0) break;
        }
        ls_render_diag dlin;
        ls_render_get_diag(g_rdev, &dlin);
        int lin_ok = (saw_lin_eagain && dlin.ring0_tail_bytes < head16k);

        /* Advance head = tail -> retry succeeds */
        memcpy(g_mmio_base + 0x10004, &dlin.ring0_tail_bytes, 4);
        int rc_after = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs);
        ls_render_diag dend;
        ls_render_get_diag(g_rdev, &dend);
        *sim_fence = dend.last_fence;
        memcpy(g_mmio_base + 0x10004, &dend.ring0_tail_bytes, 4);
        ls_render_release_owner(g_rdev, ow);
        ls_render_set_sched_config(g_rdev, 1, 2);

        int g_ok = (saw_wrap_eagain && wrap_ok && lin_ok && rc_after == 0);
        printf("  [CHECK G] 1.3.15 Fix A Ring0 mmio_head guard (wrap_eagain=%d wrap_tail=%u lin_eagain=%d ring_waits=%u): %s\n",
               saw_wrap_eagain, dw.ring0_tail_bytes, saw_lin_eagain, dend.ring_wait_hits, g_ok ? "PASS" : "FAIL");
        if (!g_ok) fails++;
    }

    /* Check H (1.3.15 Fix B): 64 KiB kcmd (2048 slots) + per-slot Ring0 retirement check */
    {
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        uint64_t ow = 0xBB000001ULL;
        ls_render_set_owner(g_rdev, ow);
        ls_sync_create_uapi sc = { .ring_buffer = 0 };
        int rc_sc = ls_render_gf_ioctl(g_rdev, LS_GF_SYNC_CREATE, &sc);
        ls_render_diag dstart;
        ls_render_get_diag(g_rdev, &dstart);
        *sim_fence = dstart.last_fence; /* freeze hw_fence at dstart.last_fence */

        int ok_2048 = (rc_sc == 0);
        uint64_t slot0_fence = 0;
        for (uint32_t i = 0; i < 2048u && ok_2048; i++) {
            ls_sync_signal_uapi si = { .context = 1, .sync_object_handle = sc.sync_object_handle, .fence_value = i + 1u };
            int r = ls_render_gf_ioctl(g_rdev, LS_GF_SYNC_SIGNAL, &si);
            if (r != 0) { ok_2048 = 0; break; }
            ls_render_diag dt;
            ls_render_get_diag(g_rdev, &dt);
            if (i == 0u) slot0_fence = dt.last_fence;
            /* Keep Ring0 mmio_head caught up so we specifically test kcmd slot exhaustion, not Ring0 full */
            memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);
        }
        /* 2049th signal wraps to slot 0, whose slot0_fence is NOT yet retired -> MUST return -EAGAIN */
        ls_sync_signal_uapi si2049 = { .context = 1, .sync_object_handle = sc.sync_object_handle, .fence_value = 2049u };
        int rc_2049_busy = ls_render_gf_ioctl(g_rdev, LS_GF_SYNC_SIGNAL, &si2049);
        uint64_t wait_hint = ls_render_get_pending_wait_fence(g_rdev);
        ls_render_diag dbusy;
        ls_render_get_diag(g_rdev, &dbusy);

        /* Advance hw_fence to slot0_fence -> 2049th signal MUST now succeed */
        *sim_fence = slot0_fence;
        int rc_2049_ok = ls_render_gf_ioctl(g_rdev, LS_GF_SYNC_SIGNAL, &si2049);
        ls_render_diag dend;
        ls_render_get_diag(g_rdev, &dend);
        *sim_fence = dend.last_fence;
        memcpy(g_mmio_base + 0x10004, &dend.ring0_tail_bytes, 4);
        ls_render_release_owner(g_rdev, ow);

        int h_ok = (ok_2048 && rc_2049_busy == -EAGAIN && wait_hint == slot0_fence &&
                    dbusy.kcmd_wait_hits == dstart.kcmd_wait_hits + 1u && rc_2049_ok == 0);
        printf("  [CHECK H] 1.3.15 Fix B 64KiB kcmd 2048-slot guard (2048=%d 2049_busy=%d hint=%llu==%llu retry=%d kcmd_waits=%u): %s\n",
               ok_2048, rc_2049_busy, (unsigned long long)wait_hint, (unsigned long long)slot0_fence,
               rc_2049_ok, dend.kcmd_wait_hits, h_ok ? "PASS" : "FAIL");
        if (!h_ok) fails++;
    }

    /* Check I (1.3.15 Fix C): Non-stealing lock-free hw procid eviction (>13 in-flight VMs) */
    {
        /* Temporarily disable 1.3.16 hw_submission_limit so all 13 hw procids can be held in-flight simultaneously */
        ls_render_set_sched_config(g_rdev, 0, 0);
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        ls_render_diag d0i;
        ls_render_get_diag(g_rdev, &d0i);
        *sim_fence = d0i.last_fence;
        memcpy(g_mmio_base + 0x10004, &d0i.ring0_tail_bytes, 4);

        uint64_t f_vm[14] = {0};
        int pid_vm[14] = {0};
        int setup_ok = 1;
        for (int k = 0; k < 13; k++) {
            uint64_t ow = 0xCC000000ULL + (uint64_t)k;
            ls_render_set_owner(g_rdev, ow);
            ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi gm = { 0 };
            if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc) != 0) { setup_ok = 0; break; }
            gm.buffer = gc.buffer;
            if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm) != 0) { setup_ok = 0; break; }
            ls_dma_info_uapi dm = { .dma_gpu_va = gm.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi cs;
            memset(&cs, 0, sizeof cs);
            cs.context = 1; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;
            if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs) != 0) { setup_ok = 0; break; }
            ls_render_diag dt;
            ls_render_get_diag(g_rdev, &dt);
            f_vm[k] = dt.last_fence;
            pid_vm[k] = ls_render_owner_procid(g_rdev, ow);
            memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);
        }
        /* 14th VM tries to submit while ALL 13 hw procids are still in-flight (hw_fence == d0i.last_fence < f_vm[0]) */
        uint64_t ow13 = 0xCC00000DULL;
        ls_render_set_owner(g_rdev, ow13);
        ls_gem_create_uapi gc13 = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
        ls_gem_map_gpuva_uapi gm13 = { 0 };
        ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc13);
        gm13.buffer = gc13.buffer;
        ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm13);
        ls_dma_info_uapi dm13 = { .dma_gpu_va = gm13.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
        ls_submit_cmd_uapi cs13;
        memset(&cs13, 0, sizeof cs13);
        cs13.context = 1; cs13.dma_count = 1; cs13.dma_info = (uint64_t)(uintptr_t)&dm13;

        int rc13_busy = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs13);
        uint64_t hint13 = ls_render_get_pending_wait_fence(g_rdev);
        /* Verify NO active procid was stolen! */
        int none_stolen = 1;
        for (int k = 0; k < 13; k++) {
            if (ls_render_owner_procid(g_rdev, 0xCC000000ULL + (uint64_t)k) != pid_vm[k]) none_stolen = 0;
        }
        /* Retire ONLY earliest fence f_vm[0] -> VM 13 MUST now evict VM 0 cleanly and preserve VMs 1..12 */
        *sim_fence = f_vm[0];
        int rc13_ok = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs13);
        int pid13 = ls_render_owner_procid(g_rdev, ow13);
        int pid0_after = ls_render_owner_procid(g_rdev, 0xCC000000ULL);
        int others_intact = 1;
        for (int k = 1; k < 13; k++) {
            if (ls_render_owner_procid(g_rdev, 0xCC000000ULL + (uint64_t)k) != pid_vm[k]) others_intact = 0;
        }
        ls_render_diag dend;
        ls_render_get_diag(g_rdev, &dend);
        *sim_fence = dend.last_fence;
        memcpy(g_mmio_base + 0x10004, &dend.ring0_tail_bytes, 4);
        for (int k = 0; k < 14; k++) ls_render_release_owner(g_rdev, 0xCC000000ULL + (uint64_t)k);
        ls_render_set_sched_config(g_rdev, 1, 2);

        int i_ok = (setup_ok && rc13_busy == -EAGAIN && hint13 == f_vm[0] && none_stolen &&
                    rc13_ok == 0 && pid13 == pid_vm[0] && pid0_after == 0 && others_intact &&
                    dend.procid_wait_hits > d0i.procid_wait_hits);
        printf("  [CHECK I] 1.3.15 Fix C non-stealing procid eviction (busy=%d hint=%llu==%llu intact=%d evicted_pid=%d waits=%u): %s\n",
               rc13_busy, (unsigned long long)hint13, (unsigned long long)f_vm[0],
               (none_stolen && others_intact), pid13, dend.procid_wait_hits, i_ok ? "PASS" : "FAIL");
        if (!i_ok) fails++;
    }

    /* Check J (1.3.15 Fix D): Real DRM syncobj binary + timeline + CS signal_objects + recover_gpu + owner cleanup */
    {
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        uint64_t ow = 0xDD000001ULL;
        ls_render_set_owner(g_rdev, ow);
        ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
        ls_gem_map_gpuva_uapi gm = { 0 };
        ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc);
        gm.buffer = gc.buffer;
        ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm);
        ls_dma_info_uapi dm = { .dma_gpu_va = gm.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };

        ls_render_diag d0j;
        ls_render_get_diag(g_rdev, &d0j);
        *sim_fence = d0j.last_fence;
        memcpy(g_mmio_base + 0x10004, &d0j.ring0_tail_bytes, 4);

        uint32_t s_sig = 0, s_b1 = 0, s_b2 = 0, s_tl = 0, s_rst = 0;
        int okj = 1;
        if (ls_render_syncobj_create(g_rdev, LS_DRM_SYNCOBJ_CREATE_SIGNALED, &s_sig) != 0) okj = 0;
        if (ls_render_syncobj_create(g_rdev, 0, &s_b1) != 0) okj = 0;
        if (ls_render_syncobj_create(g_rdev, 0, &s_b2) != 0) okj = 0;
        if (ls_render_syncobj_create(g_rdev, 0, &s_tl) != 0) okj = 0;
        if (ls_render_syncobj_create(g_rdev, 0, &s_rst) != 0) okj = 0;

        uint64_t wf = 0; uint32_t fs = 99;
        /* 1. CREATE_SIGNALED must immediately pass WAIT_ALL (required by vk_drm_syncobj_get_type) */
        if (ls_render_syncobj_eval_wait(g_rdev, &s_sig, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_READY) okj = 0;
        /* 2. Unsubmitted binary without WAIT_FOR_SUBMIT -> -EINVAL; with WAIT_FOR_SUBMIT -> WAIT_SUBMIT */
        if (ls_render_syncobj_eval_wait(g_rdev, &s_b1, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != -EINVAL) okj = 0;
        if (ls_render_syncobj_eval_wait(g_rdev, &s_b1, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_SUBMIT) okj = 0;

        /* 3. CS with signal_objects={s_b1} (binary, points=NULL) -> WAIT_FENCE == f_b1 */
        ls_submit_cmd_uapi cs;
        memset(&cs, 0, sizeof cs);
        cs.context = 1; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;
        cs.signal_objects.syncobj_count = 1;
        cs.signal_objects.syncobj = (uint64_t)(uintptr_t)&s_b1;
        cs.signal_objects.points  = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs) != 0) okj = 0;
        ls_render_diag db1;
        ls_render_get_diag(g_rdev, &db1);
        uint64_t f_b1 = db1.last_fence;
        memcpy(g_mmio_base + 0x10004, &db1.ring0_tail_bytes, 4);

        /* 4. Fence-only CS (dma_count=0) with signal_objects={s_b2} -> binds to f_b1 */
        memset(&cs, 0, sizeof cs);
        cs.context = 1; cs.dma_count = 0;
        cs.signal_objects.syncobj_count = 1;
        cs.signal_objects.syncobj = (uint64_t)(uintptr_t)&s_b2;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs) != 0) okj = 0;

        uint32_t pair[2] = { s_b1, s_b2 };
        if (ls_render_syncobj_eval_wait(g_rdev, pair, NULL, 2, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_FENCE || wf != f_b1) okj = 0;

        /* Advance hw_fence -> both READY! */
        *sim_fence = f_b1;
        if (ls_render_syncobj_eval_wait(g_rdev, pair, NULL, 2, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_READY) okj = 0;

        /* 5. Reset & CPU Signal */
        if (ls_render_syncobj_reset(g_rdev, &s_b1, 1) != 0) okj = 0;
        if (ls_render_syncobj_eval_wait(g_rdev, &s_b1, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_SUBMIT) okj = 0;
        if (ls_render_syncobj_signal(g_rdev, &s_b1, 1) != 0) okj = 0;
        if (ls_render_syncobj_eval_wait(g_rdev, &s_b1, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_READY) okj = 0;

        /* 6. Timeline signal(5) -> query(5) -> CS timeline signal(10) -> query/WAIT_AVAILABLE/WAIT_FENCE -> retire -> query(10) */
        uint64_t pt5 = 5, pt10 = 10, pt12 = 12, qv = 0;
        if (ls_render_syncobj_timeline_signal(g_rdev, &s_tl, &pt5, 1) != 0) okj = 0;
        if (ls_render_syncobj_query(g_rdev, &s_tl, &qv, 1, 0) != 0 || qv != 5) okj = 0;
        memset(&cs, 0, sizeof cs);
        cs.context = 1; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;
        cs.signal_objects.syncobj_count = 1;
        cs.signal_objects.syncobj = (uint64_t)(uintptr_t)&s_tl;
        cs.signal_objects.points  = (uint64_t)(uintptr_t)&pt10;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs) != 0) okj = 0;
        ls_render_diag dtl;
        ls_render_get_diag(g_rdev, &dtl);
        uint64_t f_tl = dtl.last_fence;
        memcpy(g_mmio_base + 0x10004, &dtl.ring0_tail_bytes, 4);

        if (ls_render_syncobj_query(g_rdev, &s_tl, &qv, 1, 0) != 0 || qv != 5) okj = 0;
        if (ls_render_syncobj_query(g_rdev, &s_tl, &qv, 1, LS_DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0 || qv != 10) okj = 0;
        if (ls_render_syncobj_eval_wait(g_rdev, &s_tl, &pt10, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, &wf, &fs) != LS_SYNCOBJ_EVAL_READY) okj = 0;
        if (ls_render_syncobj_eval_wait(g_rdev, &s_tl, &pt10, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_FENCE || wf != f_tl) okj = 0;
        if (ls_render_syncobj_eval_wait(g_rdev, &s_tl, &pt12, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_SUBMIT) okj = 0;

        /* 7. WAIT_ANY across {s_rst(higher fence), s_tl(lower fence)} must pick lower fence (idx 1) */
        memset(&cs, 0, sizeof cs);
        cs.context = 1; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;
        cs.signal_objects.syncobj_count = 1;
        cs.signal_objects.syncobj = (uint64_t)(uintptr_t)&s_rst;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs) != 0) okj = 0;
        uint32_t any_h[2] = { s_rst, s_tl };
        uint64_t any_p[2] = { 0, pt10 };
        if (ls_render_syncobj_eval_wait(g_rdev, any_h, any_p, 2, 0 /* WAIT_ANY */, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_FENCE || wf != f_tl || fs != 1u) okj = 0;
        *sim_fence = f_tl;
        if (ls_render_syncobj_eval_wait(g_rdev, any_h, any_p, 2, 0 /* WAIT_ANY */, &wf, &fs) != LS_SYNCOBJ_EVAL_READY || fs != 1u) okj = 0;
        if (ls_render_syncobj_query(g_rdev, &s_tl, &qv, 1, 0) != 0 || qv != 10) okj = 0;

        /* 8. recover_gpu(0) must unblock still-pending s_rst cleanly */
        if (ls_render_syncobj_eval_wait(g_rdev, &s_rst, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_WAIT_FENCE) okj = 0;
        ls_render_recover_gpu(g_rdev, 0);
        if (ls_render_syncobj_eval_wait(g_rdev, &s_rst, NULL, 1, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs) != LS_SYNCOBJ_EVAL_READY) okj = 0;

        /* 9. release_owner must free ALL remaining syncobjs (zero leak!) */
        ls_render_diag dbefore_rel, dafter_rel;
        ls_render_get_diag(g_rdev, &dbefore_rel);
        ls_render_release_owner(g_rdev, ow);
        ls_render_get_diag(g_rdev, &dafter_rel);
        if (dbefore_rel.syncobj_count != d0j.syncobj_count + 5u || dafter_rel.syncobj_count != d0j.syncobj_count) okj = 0;

        printf("  [CHECK J] 1.3.15 Fix D DRM syncobj binary+timeline+CS+reset+cleanup (sobj=%u->%u->%u): %s\n",
               d0j.syncobj_count, dbefore_rel.syncobj_count, dafter_rel.syncobj_count, okj ? "PASS" : "FAIL");
        if (!okj) fails++;
    }

    /* Check K (1.3.16): WindowServer high-priority gate + Ring0 hw_submission_limit=2 + multi-process anti-hogging */
    {
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        ls_render_set_sched_config(g_rdev, 1, 2);
        ls_render_set_high_waiters(g_rdev, 0);

        ls_render_diag d0k;
        ls_render_get_diag(g_rdev, &d0k);
        *sim_fence = d0k.last_fence;
        memcpy(g_mmio_base + 0x10004, &d0k.ring0_tail_bytes, 4);

        const uint64_t owA  = 0xEE100001ULL;
        const uint64_t owB  = 0xEE100002ULL;
        const uint64_t owC  = 0xEE100003ULL;
        const uint64_t owWS = 0xEE100004ULL;
        uint64_t vaA = 0, vaB = 0, vaC = 0, vaWS = 0;
        int okk = 1;

        /* Create BO + GPUVA for each owner (register owWS as WindowServer) */
        const uint64_t ows[4] = { owA, owB, owC, owWS };
        uint64_t *vas[4] = { &vaA, &vaB, &vaC, &vaWS };
        for (int idx = 0; idx < 4; idx++) {
            if (idx == 3) ls_render_set_owner_proc(g_rdev, ows[idx], 177, "WindowServer");
            else          ls_render_set_owner_proc(g_rdev, ows[idx], 1000 + idx, "ChromeHelper");
            ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi gm = { 0 };
            if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc) != 0) okk = 0;
            gm.buffer = gc.buffer;
            if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm) != 0) okk = 0;
            *vas[idx] = gm.gpu_va;
        }
        if (!ls_render_is_ws_owner(g_rdev, owWS) || ls_render_is_ws_owner(g_rdev, owA)) okk = 0;

        /* 1. Solo normal owner (owA): 2 in-flight allowed, 3rd returns -EAGAIN with hint == fA1 */
        ls_dma_info_uapi dmA = { .dma_gpu_va = vaA, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
        ls_submit_cmd_uapi csA;
        memset(&csA, 0, sizeof csA);
        csA.context = 1; csA.dma_count = 1; csA.dma_info = (uint64_t)(uintptr_t)&dmA;

        ls_render_set_owner(g_rdev, owA);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA) != 0) okk = 0;
        ls_render_diag dt;
        ls_render_get_diag(g_rdev, &dt);
        uint64_t fA1 = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA) != 0) okk = 0;
        ls_render_get_diag(g_rdev, &dt);
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        uint32_t thr_before = dt.sched_throttles;
        int rc_a3_busy = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA);
        uint64_t hint_a3 = ls_render_get_pending_wait_fence(g_rdev);
        ls_render_get_diag(g_rdev, &dt);
        if (rc_a3_busy != -EAGAIN || hint_a3 != fA1 || dt.sched_throttles != thr_before + 1u) okk = 0;

        /* Retire fA1 -> 3rd submit succeeds */
        *sim_fence = fA1;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA) != 0) okk = 0;
        ls_render_get_diag(g_rdev, &dt);
        *sim_fence = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        /* 2. Multi-process contention: owWS submits once (marks active), then owA is capped to 1 in-flight,
         *    owB gets the 2nd slot, owC hits global hw_limit=2, and owWS bypasses hw_limit=2! */
        ls_dma_info_uapi dmB  = { .dma_gpu_va = vaB,  .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
        ls_dma_info_uapi dmC  = { .dma_gpu_va = vaC,  .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
        ls_dma_info_uapi dmWS = { .dma_gpu_va = vaWS, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
        ls_submit_cmd_uapi csB, csC, csWS;
        memset(&csB, 0, sizeof csB);   csB.context = 1;  csB.dma_count = 1;  csB.dma_info  = (uint64_t)(uintptr_t)&dmB;
        memset(&csC, 0, sizeof csC);   csC.context = 1;  csC.dma_count = 1;  csC.dma_info  = (uint64_t)(uintptr_t)&dmC;
        memset(&csWS, 0, sizeof csWS); csWS.context = 1; csWS.dma_count = 1; csWS.dma_info = (uint64_t)(uintptr_t)&dmWS;

        ls_render_set_owner(g_rdev, owWS);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csWS) != 0) okk = 0;
        ls_render_get_diag(g_rdev, &dt);
        *sim_fence = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        /* owA gets 1 slot, then 2nd submit MUST yield -EAGAIN(fA_cont) */
        ls_render_set_owner(g_rdev, owA);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA) != 0) okk = 0;
        ls_render_get_diag(g_rdev, &dt);
        uint64_t fA_cont = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA) != -EAGAIN ||
            ls_render_get_pending_wait_fence(g_rdev) != fA_cont) okk = 0;

        /* owB gets the 2nd Ring0 slot immediately! */
        ls_render_set_owner(g_rdev, owB);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csB) != 0) okk = 0;
        ls_render_get_diag(g_rdev, &dt);
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        /* Ring0 now has 2 in-flight GFX jobs (fA_cont, fB): owC hits global hw_limit=2 */
        ls_render_set_owner(g_rdev, owC);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csC) != -EAGAIN ||
            ls_render_get_pending_wait_fence(g_rdev) != fA_cont) okk = 0;

        /* WindowServer (owWS) MUST bypass hw_limit=2 and submit immediately! */
        ls_render_set_owner(g_rdev, owWS);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csWS) != 0) okk = 0;
        ls_render_get_diag(g_rdev, &dt);
        *sim_fence = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        /* 3. High-priority waiter gate: high_waiters=1 blocks normal GFX (hint=0, sched_ws_yields++),
         *    exempts LS_GF_SYNC_SIGNAL, and admits WindowServer GFX! */
        uint32_t yld_before = dt.sched_ws_yields;
        ls_render_set_high_waiters(g_rdev, 1);

        ls_render_set_owner(g_rdev, owA);
        int rc_yld = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA);
        uint64_t hint_yld = ls_render_get_pending_wait_fence(g_rdev);
        ls_render_get_diag(g_rdev, &dt);
        if (rc_yld != -EAGAIN || hint_yld != 0ULL || dt.sched_ws_yields != yld_before + 1u) okk = 0;

        /* LS_GF_SYNC_SIGNAL on normal owner MUST still bypass while high_waiters=1 */
        ls_sync_create_uapi sck = { .ring_buffer = 0 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_SYNC_CREATE, &sck) != 0) okk = 0;
        ls_sync_signal_uapi sik = { .context = 1, .sync_object_handle = sck.sync_object_handle, .fence_value = 1u };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_SYNC_SIGNAL, &sik) != 0) okk = 0;

        /* WindowServer GFX MUST still bypass while high_waiters=1 */
        ls_render_set_owner(g_rdev, owWS);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csWS) != 0) okk = 0;

        ls_render_set_high_waiters(g_rdev, 0);
        ls_render_get_diag(g_rdev, &dt);
        *sim_fence = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);

        /* 4. Runtime kill-switch (prio=0, hw_limit=0): 4 back-to-back GFX submits on owA all succeed */
        ls_render_set_sched_config(g_rdev, 0, 0);
        ls_render_set_owner(g_rdev, owA);
        for (int k = 0; k < 4; k++) {
            if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csA) != 0) okk = 0;
        }
        ls_render_get_diag(g_rdev, &dt);
        *sim_fence = dt.last_fence;
        memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);
        ls_render_set_sched_config(g_rdev, 1, 2);

        for (int idx = 0; idx < 4; idx++) ls_render_release_owner(g_rdev, ows[idx]);
        if (ls_render_is_ws_owner(g_rdev, owWS) != 0) okk = 0;

        printf("  [CHECK K] 1.3.16 WS prio + hw_limit=2 + anti-hogging (throttles=%u->%u yields=%u->%u): %s\n",
               d0k.sched_throttles, dt.sched_throttles, d0k.sched_ws_yields, dt.sched_ws_yields,
               okk ? "PASS" : "FAIL");
        if (!okk) fails++;
    }

    /* Check L (1.3.17): 16-slot ping-pong VRAM blit cache (Ring0 fallback) + ls_render_blit_vram_invalidate coherence */
    {
        ls_render_set_gce_blit(g_rdev, 0); /* explicitly exercise Ring0 blit_vm 16-slot PT cache */
        volatile uint64_t *sim_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        ls_render_diag d0l;
        ls_render_get_diag(g_rdev, &d0l);
        *sim_fence = d0l.last_fence;
        memcpy(g_mmio_base + 0x10004, &d0l.ring0_tail_bytes, 4);

        int okl = 1;
        /* Submit 6 scanout surfaces x 2 ping-pong high-VRAM buffers (12 slots <= 16 LS_BLIT_SLOTS) */
        for (uint32_t s = 0; s < 6u && okl; s++) {
            uint32_t sid = 0x5000u + s;
            for (uint32_t sub = 0; sub < 2u; sub++) {
                uint64_t src_vram = (256ULL << 20) + ((uint64_t)(s * 2u + sub) * (4ULL << 20));
                uint64_t f = 0, foff = 0;
                int rc = ls_render_blit_vram_submit(g_rdev, sid, src_vram, 256u * 1024u, 0x0ULL, &f, &foff);
                if (rc != 0 || f == 0) { okl = 0; break; }
                ls_render_diag dt;
                ls_render_get_diag(g_rdev, &dt);
                *sim_fence = dt.last_fence;
                memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);
            }
        }
        /* Re-submit ping-pong pair for sid=0x5000: must hit cached PTEs (pt_l2_count unchanged!) */
        ls_render_diag d_pre_hit, d_post_hit;
        ls_render_get_diag(g_rdev, &d_pre_hit);
        for (uint32_t sub = 0; sub < 2u && okl; sub++) {
            uint64_t src_vram = (256ULL << 20) + ((uint64_t)sub * (4ULL << 20));
            uint64_t f = 0, foff = 0;
            if (ls_render_blit_vram_submit(g_rdev, 0x5000u, src_vram, 256u * 1024u, 0x0ULL, &f, &foff) != 0) okl = 0;
            ls_render_diag dt;
            ls_render_get_diag(g_rdev, &dt);
            *sim_fence = dt.last_fence;
            memcpy(g_mmio_base + 0x10004, &dt.ring0_tail_bytes, 4);
        }
        ls_render_get_diag(g_rdev, &d_post_hit);
        if (d_post_hit.pt_l2_count != d_pre_hit.pt_l2_count) okl = 0;

        /* Invalidate sid=0x5000 and re-submit at a new VRAM address -> must remap & walk cleanly */
        ls_render_blit_vram_invalidate(g_rdev, 0x5000u);
        uint64_t new_src = (512ULL << 20);
        uint64_t f_new = 0, foff_new = 0;
        if (ls_render_blit_vram_submit(g_rdev, 0x5000u, new_src, 256u * 1024u, 0x0ULL, &f_new, &foff_new) != 0) okl = 0;
        ls_render_diag dend;
        ls_render_get_diag(g_rdev, &dend);
        *sim_fence = dend.last_fence;
        memcpy(g_mmio_base + 0x10004, &dend.ring0_tail_bytes, 4);
        ls_render_set_gce_blit(g_rdev, 1);

        printf("  [CHECK L] 1.3.17 16-slot ping-pong VRAM blit cache + invalidate (12-surf hit l2=%u==%u remap_f=%llu): %s\n",
               d_pre_hit.pt_l2_count, d_post_hit.pt_l2_count, (unsigned long long)f_new, okl ? "PASS" : "FAIL");
        if (!okl) fails++;
    }

    /* Check M (1.3.19): Independent GCE Copy Ring1 (RB_INDEX_GCE) bypass blit + fallback + reset + va_unmap_gen */
    {
        int okm = 1;
        uint64_t r0_foff = ls_render_get_fence_vram_off(g_rdev);
        volatile uint64_t *r0_fence = (volatile uint64_t *)(g_vram_base + r0_foff);
        ls_render_diag dm0;
        ls_render_get_diag(g_rdev, &dm0);
        *r0_fence = dm0.last_fence;
        memcpy(g_mmio_base + 0x10004, &dm0.ring0_tail_bytes, 4);

        /* 1. Verify Ring1 MMIO registers (0x10010..0x1001c) initialized with enable bit29 and 64 KiB size */
        uint32_t rb1_start = 0, rb1_head = 0, rb1_tail = 0, rb1_size = 0;
        memcpy(&rb1_start, g_mmio_base + 0x10010, 4);
        memcpy(&rb1_head,  g_mmio_base + 0x10014, 4);
        memcpy(&rb1_tail,  g_mmio_base + 0x10018, 4);
        memcpy(&rb1_size,  g_mmio_base + 0x1001c, 4);
        uint64_t gce0 = dm0.gce_submits;
        uint64_t gcef0 = dm0.gce_last_fence;
        uint32_t r1_tail0 = dm0.ring1_tail_bytes;
        if ((rb1_start & 0x20000000u) == 0u || rb1_size != 65536u || rb1_head != r1_tail0 || rb1_tail != r1_tail0) okm = 0;
        if (dm0.ring1_bypass_va == 0ULL) okm = 0;

        /* 2. Submit full 2K (14,745,600 B = 900*16384 B) zero-copy VRAM->BAR0 blit on Ring1 (gce_blit=1) */
        ls_render_set_gce_blit(g_rdev, 1);
        uint64_t gf1 = 0, gfoff1 = 0;
        int rc1 = ls_render_blit_vram_submit(g_rdev, 0x6001u, (384ULL << 20), 2560u * 1440u * 4u, 0x0ULL, &gf1, &gfoff1);
        ls_render_diag dm1;
        ls_render_get_diag(g_rdev, &dm1);
        memcpy(&rb1_tail, g_mmio_base + 0x10018, 4);
        /* Must route to Ring1 (Ring0 submits & PT L2 untouched, distinct fence offset, tail += 384 B, GF_CMD_TYPE_GCE) */
        uint32_t exp_tail1 = (r1_tail0 + 384u) % 65536u;
        if (rc1 != 0 || gf1 != gcef0 + 1ULL || gfoff1 == r0_foff) okm = 0;
        if (dm1.gce_submits != gce0 + 1ULL || dm1.gce_last_fence != gcef0 + 1ULL || dm1.submits != dm0.submits || dm1.pt_l2_count != dm0.pt_l2_count) okm = 0;
        if (dm1.ring1_tail_bytes != exp_tail1 || rb1_tail != exp_tail1) okm = 0;
        /* Verify first dword of Ring1 packet has procid=0 and GF_CMD_TYPE_GCE (byte[2] bits[3:2] == 0x08) */
        uint64_t r1_vram_off = dm1.ring1_bypass_va - (dm1.ring0_bypass_va - (dm1.ring0_bypass_va & ((1ULL << 32) - 1ULL)));
        if (r1_vram_off < SIM_VRAM_SIZE) {
            const uint8_t *rpkt = g_vram_base + r1_vram_off + r1_tail0;
            if ((rpkt[0] & 0x78u) != 0u || (rpkt[2] & 0x0cu) != 0x08u) okm = 0;
        }
        /* Ring1 busy check: busy while *gce_fence < gf1, idle once retired */
        volatile uint64_t *r1_fence = (volatile uint64_t *)(g_vram_base + gfoff1);
        if (ls_render_is_busy(g_rdev) != 1u) okm = 0;
        *r1_fence = gf1;
        memcpy(g_mmio_base + 0x10014, &dm1.ring1_tail_bytes, 4);
        if (ls_render_is_busy(g_rdev) != 0u) okm = 0;

        /* 3. Exercise 18 sequential Ring1 blits (wraps 16-slot GCE IDB ring) + odd non-16K tail size */
        for (int k = 0; k < 18 && okm; k++) {
            uint64_t f = 0, fo = 0;
            uint64_t sz = (k & 1) ? (36864u + 1280u) : (256u * 1024u);
            if (ls_render_blit_vram_submit(g_rdev, 0x6002u, (400ULL << 20), sz, 0x00100000ULL, &f, &fo) != 0 || fo != gfoff1) {
                okm = 0;
                break;
            }
            ls_render_diag dtmp;
            ls_render_get_diag(g_rdev, &dtmp);
            *r1_fence = f;
            memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);
        }
        ls_render_diag dm2;
        ls_render_get_diag(g_rdev, &dm2);
        if (dm2.gce_submits != gce0 + 19ULL || dm2.submits != dm0.submits) okm = 0;

        /* 4. Runtime fallback: gce_blit=0 AND unaligned dst_vram_off=0x104 must seamlessly fall back to Ring0 */
        ls_render_set_gce_blit(g_rdev, 0);
        uint64_t ff0 = 0, ffo0 = 0;
        if (ls_render_blit_vram_submit(g_rdev, 0x6003u, (420ULL << 20), 65536u, 0x0ULL, &ff0, &ffo0) != 0 || ffo0 != r0_foff) okm = 0;
        ls_render_diag dm3;
        ls_render_get_diag(g_rdev, &dm3);
        *r0_fence = dm3.last_fence;
        memcpy(g_mmio_base + 0x10004, &dm3.ring0_tail_bytes, 4);
        if (dm3.submits != dm2.submits + 1ULL || dm3.gce_submits != gce0 + 19ULL) okm = 0;

        ls_render_set_gce_blit(g_rdev, 1);
        uint64_t ff1 = 0, ffo1 = 0;
        if (ls_render_blit_vram_submit(g_rdev, 0x6004u, (424ULL << 20), 65536u, 0x104ULL, &ff1, &ffo1) != 0 || ffo1 != r0_foff) okm = 0;
        ls_render_diag dm4;
        ls_render_get_diag(g_rdev, &dm4);
        *r0_fence = dm4.last_fence;
        memcpy(g_mmio_base + 0x10004, &dm4.ring0_tail_bytes, 4);
        if (dm4.submits != dm3.submits + 1ULL || dm4.gce_submits != gce0 + 19ULL) okm = 0;

        /* 5. Verify ls_render_owner_va_gen increments on UNMAP_VA, GEM_CLOSE, and GPU reset */
        uint64_t owM = 0xAA131900ULL;
        ls_render_set_owner(g_rdev, owM);
        ls_gem_create_uapi gc1 = { .sizeInByte = 65536, .align = 4096, .preferredDomain = 2 };
        ls_gem_create_uapi gc2 = { .sizeInByte = 65536, .align = 4096, .preferredDomain = 2 };
        ls_gem_map_gpuva_uapi gm1 = { 0 }, gm2 = { 0 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc1) != 0) okm = 0;
        gm1.buffer = gc1.buffer;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm1) != 0) okm = 0;
        uint64_t vgen0 = ls_render_owner_va_gen(g_rdev, owM);
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc2) != 0) okm = 0;
        gm2.buffer = gc2.buffer;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gm2) != 0) okm = 0;
        uint64_t vgen1 = ls_render_owner_va_gen(g_rdev, owM);
        ls_gem_free_gpuva_uapi gfva = { .map_buffer = gc1.buffer };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_FREE_VA, &gfva) != 0) okm = 0;
        uint64_t vgen2 = ls_render_owner_va_gen(g_rdev, owM);
        ls_render_gem_close(g_rdev, gc2.buffer);
        uint64_t vgen3 = ls_render_owner_va_gen(g_rdev, owM);
        if (vgen0 == 0ULL || vgen1 != vgen0 || vgen2 <= vgen1 || vgen3 <= vgen2) okm = 0;

        /* 6. GPU reset must re-init Ring1, bump va_unmap_gen, and allow post-reset Ring1 GCE blit */
        if (ls_render_recover_gpu(g_rdev, 1) != 0) okm = 0;
        uint64_t vgen4 = ls_render_owner_va_gen(g_rdev, owM);
        ls_render_diag dmr;
        ls_render_get_diag(g_rdev, &dmr);
        memcpy(&rb1_start, g_mmio_base + 0x10010, 4);
        memcpy(&rb1_tail,  g_mmio_base + 0x10018, 4);
        if (vgen4 <= vgen3 || dmr.ring1_tail_bytes != 0u || rb1_tail != 0u || (rb1_start & 0x20000000u) == 0u) okm = 0;
        uint64_t f_post = 0, fo_post = 0;
        if (ls_render_blit_vram_submit(g_rdev, 0x6005u, (432ULL << 20), 65536u, 0x0ULL, &f_post, &fo_post) != 0 || fo_post != gfoff1) okm = 0;
        ls_render_diag dmp;
        ls_render_get_diag(g_rdev, &dmp);
        *r1_fence = f_post;
        memcpy(g_mmio_base + 0x10014, &dmp.ring1_tail_bytes, 4);
        if (dmp.gce_submits != gce0 + 20ULL) okm = 0;
        ls_render_release_owner(g_rdev, owM);

        printf("  [CHECK M] 1.3.19 GCE Ring1 bypass blit + fallback + reset + va_gen (gce=%llu r0_delta=%llu vgen=%llu->%llu->%llu->%llu): %s\n",
               (unsigned long long)dmp.gce_submits, (unsigned long long)(dm2.submits - dm0.submits),
               (unsigned long long)vgen0, (unsigned long long)vgen2, (unsigned long long)vgen3, (unsigned long long)vgen4,
               okm ? "PASS" : "FAIL");
        if (!okm) fails++;
    }

    /* Check N (1.3.25): Hardware DCC/CF default-ON + 80 MiB 22/21 reserve [0x10000000..0x15000000) + DPA auto_clear + deferred Ring0 free + zero-leak */
    {
        int okn = 1;
        typedef struct { uint32_t buffer, cellindex, should_map, pad; uint64_t umd_cpu_va; } ls_get_cell_t;
        typedef struct { uint32_t buffer, size, compress_fmt, cell_index; } ls_alloc_cell_t;
        typedef struct { uint32_t buffer, kmd_fmt; } ls_get_kmdfmt_t;
        typedef struct { uint32_t handle, data_size; uint64_t data_ptr; } ls_query_infos_t;

        ls_render_diag dn0;
        ls_render_get_diag(g_rdev, &dn0);
        /* 1. Verify boot default cf_enabled=1 (1.3.25), 6-MHB gap_size=373 MiB (0x17500000),
         *    Linux gf.ko bottom dom_invisual_vram CF layout at 0x10000000 (cl_base=0x00800, cl_size=4,
         *    MMIO 0x18034=0x04000800), 262,144 slots, and ls_gf_map_cf_buffer bit31 enabled across all 6 MHBs! */
        uint32_t reg_18034 = 0u;
        memcpy(&reg_18034, g_mmio_base + 0x18034u, 4);
        if (dn0.cf_enabled != 1u || dn0.cf_gap_size != 0x17500000ULL || dn0.cf_slot_num != 262144ULL ||
            dn0.cf_vram_off != 0x10000000ULL || dn0.cf_cl_base != 0x00800u || dn0.cf_cl_size != 4u ||
            reg_18034 != 0x04000800u) okn = 0;
        if (dn0.cf_defer_count != 0u || dn0.cf_fails != 0u) okn = 0;
        for (uint32_t off = 0x31801cu; off != 0x3d801cu; off += 0x20000u) {
            uint32_t v = 0;
            memcpy(&v, g_mmio_base + off, 4);
            if ((v & 0x80000000u) == 0u) okn = 0;
        }

        const uint64_t owN = 0xCF132100ULL;
        ls_render_set_owner(g_rdev, owN);

        /* 2. With cf_enabled toggled OFF (simulating -lscfoff / sysctl=0), compressed VRAM BO must gracefully get 0xFFFFFFFF */
        ls_render_set_cf_enable(g_rdev, 0);
        ls_gem_create_uapi gc_off = { .sizeInByte = 256u * 1024u, .align = 65536, .compressFormat = 0xFFu, .is_tiled = 1, .preferredDomain = 2 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gc_off) != 0) okn = 0;
        uint64_t cf_f = 0, cf_foff = 0;
        if (ls_render_take_pending_cf_fence(g_rdev, &cf_f, &cf_foff) != 0) okn = 0;
        ls_get_cell_t gci = { .buffer = gc_off.buffer };
        ls_alloc_cell_t aci = { .buffer = gc_off.buffer, .size = 256u * 1024u, .compress_fmt = 0x22u };
        ls_get_kmdfmt_t gkf = { .buffer = gc_off.buffer };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gci) != 0 || gci.cellindex != 0xFFFFFFFFu) okn = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_ALLOC_CELL_INDEX, &aci) != 0 || aci.cell_index != 0xFFFFFFFFu) okn = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_KMDFMT, &gkf) != 0 || gkf.kmd_fmt != 0u) okn = 0;
        ls_render_gem_close(g_rdev, gc_off.buffer);

        /* 3. Re-enable cf_enable=1: create 3 compressed VRAM BOs (128 KiB=1 cell, 256 KiB=2 cells, 1 MiB=8 cells)
         *    and verify Ring1 auto_clear IDB fills full 6-MHB DPA span (e_dpa - s_dpa: 264, 528, 2112 B)! */
        ls_render_set_cf_enable(g_rdev, 1);
        uint32_t base_cell = (uint32_t)dn0.cf_cells_used; /* real libvulkan_gf.so may hold live compressed BOs from [2]..[5b] */
        uint32_t base_dpa  = (base_cell * 256u >> 7) * 22u * 6u;
        ls_gem_create_uapi gb1 = { .sizeInByte = 128u * 1024u,  .align = 65536, .compressFormat = 0xFFu, .is_tiled = 1, .preferredDomain = 2 };
        ls_gem_create_uapi gb2 = { .sizeInByte = 256u * 1024u,  .align = 65536, .compressFormat = 0xFFu, .is_tiled = 1, .preferredDomain = 2 };
        ls_gem_create_uapi gb3 = { .sizeInByte = 1024u * 1024u, .align = 65536, .compressFormat = 0x20u, .is_tiled = 1, .preferredDomain = 2 };
        uint64_t r1_foff = 0, f1 = 0, f2 = 0, f3 = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gb1) != 0 || !ls_render_take_pending_cf_fence(g_rdev, &f1, &r1_foff) || f1 == 0ULL) okn = 0;
        volatile uint64_t *r1_fence = r1_foff ? (volatile uint64_t *)(g_vram_base + r1_foff) : NULL;
        uint64_t gce_cmd_base = r1_foff + 4096ULL; /* gce_cmd_vram_off follows gce_fence_vram_off sequentially */
        /* CHECK M executed 1 Ring1 blit after reset -> slot 0 was used, so gb1=slot 1, gb2=slot 2, gb3=slot 3 */
        uint32_t *idb1 = (uint32_t *)(g_vram_base + gce_cmd_base + 1u * 512u);
        if (idb1[0] != 0xb8001004u || ((idb1[24] >> 3) & 0x1ffffu) != 264u || idb1[25] != base_dpa) okn = 0;
        ls_render_diag dtmp;
        ls_render_get_diag(g_rdev, &dtmp);
        if (r1_fence) *r1_fence = f1;
        memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);

        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gb2) != 0 || !ls_render_take_pending_cf_fence(g_rdev, &f2, &cf_foff) || f2 <= f1) okn = 0;
        uint32_t *idb2 = (uint32_t *)(g_vram_base + gce_cmd_base + 2u * 512u);
        if (idb2[0] != 0xb8001004u || ((idb2[24] >> 3) & 0x1ffffu) != 528u || idb2[25] != base_dpa + 264u) okn = 0;
        ls_render_get_diag(g_rdev, &dtmp);
        if (r1_fence) *r1_fence = f2;
        memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);

        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gb3) != 0 || !ls_render_take_pending_cf_fence(g_rdev, &f3, &cf_foff) || f3 <= f2) okn = 0;
        uint32_t *idb3 = (uint32_t *)(g_vram_base + gce_cmd_base + 3u * 512u);
        if (idb3[0] != 0xb8001004u || ((idb3[24] >> 3) & 0x1ffffu) != 2112u || idb3[25] != base_dpa + 792u) okn = 0;
        ls_render_get_diag(g_rdev, &dtmp);
        if (r1_fence) *r1_fence = f3;
        memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);

        ls_render_diag dn1;
        ls_render_get_diag(g_rdev, &dn1);
        if (dn1.cf_allocs != dn0.cf_allocs + 3u || dn1.cf_active != dn0.cf_active + 3u ||
            dn1.cf_clears != dn0.cf_clears + 3u || dn1.cf_fails != 0u ||
            dn1.cf_cells_used != dn0.cf_cells_used + 11ULL) okn = 0;

        /* 4. Verify ALLOC_CELL_INDEX (0xFF -> 0x22), GET_CELLINDEX (cell=base+1, pad=512, should_map=-EACCES),
         *    GET_KMDFMT (0x22), and GEM_QUERY_INFOS (+0x40=0x22, +0x44=base+1, +0x6c=1) */
        ls_alloc_cell_t ac2 = { .buffer = gb2.buffer, .size = 256u * 1024u, .compress_fmt = 0x22u };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_ALLOC_CELL_INDEX, &ac2) != 0 || ac2.cell_index != base_cell + 1u) okn = 0;
        ls_get_cell_t gc2_q = { .buffer = gb2.buffer, .should_map = 0 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gc2_q) != 0 || gc2_q.cellindex != base_cell + 1u || gc2_q.pad != 512u) okn = 0;
        ls_get_cell_t gc2_map = { .buffer = gb2.buffer, .should_map = 1 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gc2_map) != -EACCES) okn = 0;
        ls_get_kmdfmt_t kf2 = { .buffer = gb2.buffer };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_KMDFMT, &kf2) != 0 || kf2.kmd_fmt != 0x22u) okn = 0;
        uint8_t qbuf[200]; memset(qbuf, 0, sizeof qbuf);
        ls_query_infos_t qi2 = { .handle = gb2.buffer, .data_size = sizeof qbuf, .data_ptr = (uint64_t)(uintptr_t)qbuf };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_QUERY_INFOS, &qi2) != 0) okn = 0;
        uint32_t q_cf = 0, q_ci = 0;
        memcpy(&q_cf, qbuf + 0x40, 4); memcpy(&q_ci, qbuf + 0x44, 4);
        if (q_cf != 0x22u || q_ci != base_cell + 1u || qbuf[0x6c] != 1u) okn = 0;

        /* 5. Sysmem BO (dom=3) with compressFormat=0xFF must NOT allocate CF cells;
         *    small compressed VRAM BO (4 KiB, align=4096) must round up to 64 KiB (lisuan_gem.c:225-234) */
        ls_gem_create_uapi gsys = { .sizeInByte = 256u * 1024u, .align = 4096, .compressFormat = 0xFFu, .preferredDomain = 3 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gsys) != 0) okn = 0;
        if (ls_render_take_pending_cf_fence(g_rdev, &cf_f, &cf_foff) != 0) okn = 0;
        ls_get_cell_t gcs = { .buffer = gsys.buffer };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gcs) != 0 || gcs.cellindex != 0xFFFFFFFFu) okn = 0;

        ls_gem_create_uapi gsmall = { .sizeInByte = 4096u, .align = 4096u, .compressFormat = 0xFFu, .preferredDomain = 2 };
        uint64_t fs = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gsmall) != 0 || !ls_render_take_pending_cf_fence(g_rdev, &fs, &cf_foff)) okn = 0;
        ls_render_get_diag(g_rdev, &dtmp);
        if (r1_fence) *r1_fence = fs;
        memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);
        uint8_t qsmall[200]; memset(qsmall, 0, sizeof qsmall);
        ls_query_infos_t qis = { .handle = gsmall.buffer, .data_size = sizeof qsmall, .data_ptr = (uint64_t)(uintptr_t)qsmall };
        uint64_t small_sz = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_QUERY_INFOS, &qis) != 0) okn = 0;
        memcpy(&small_sz, qsmall + 0x00, 8);
        if (small_sz != 65536ULL) okn = 0;
        ls_render_gem_close(g_rdev, gsmall.buffer); /* Ring0 idle -> frees cell base+11 immediately */

        /* 6. Deferred Ring0-fence-gated CF free FIFO: while Ring0 is in-flight, closing gb2 [base+1..base+3) MUST defer
         *    recycling so immediate gb4 gets fresh cells [base+11..base+13) (zero Ring0/Ring1 race!), then once Ring0
         *    fence retires, gb5 reuses coalesced hole [base+1..base+3) cleanly! */
        volatile uint64_t *r0_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
        uint64_t saved_r0 = *r0_fence;
        if (dn1.last_fence > 0ULL) *r0_fence = dn1.last_fence - 1ULL; /* simulate in-flight Ring0 */

        ls_render_gem_close(g_rdev, gb2.buffer); /* defers cells [base+1..base+3) until Ring0 reaches last_fence */
        ls_render_diag dn_def;
        ls_render_get_diag(g_rdev, &dn_def);
        if (dn_def.cf_active != dn0.cf_active + 2u || dn_def.cf_defer_count != 1u ||
            dn_def.cf_cells_used != dn0.cf_cells_used + 11ULL || dn_def.cf_nspans != dn0.cf_nspans) okn = 0;

        ls_gem_create_uapi gb4 = { .sizeInByte = 256u * 1024u, .align = 65536, .compressFormat = 0x25u, .preferredDomain = 2 };
        uint64_t f4 = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gb4) != 0 || !ls_render_take_pending_cf_fence(g_rdev, &f4, &cf_foff)) okn = 0;
        ls_render_get_diag(g_rdev, &dtmp);
        if (r1_fence) *r1_fence = f4;
        memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);
        ls_get_cell_t gc4 = { .buffer = gb4.buffer };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gc4) != 0 || gc4.cellindex != base_cell + 11u) okn = 0;

        /* Advance Ring0 fence -> deferred [base+1..base+3) drains automatically on next alloc and gb5 reuses [base+1..base+3)! */
        *r0_fence = saved_r0;
        ls_gem_create_uapi gb5 = { .sizeInByte = 256u * 1024u, .align = 65536, .compressFormat = 0x26u, .preferredDomain = 2 };
        uint64_t f5 = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gb5) != 0 || !ls_render_take_pending_cf_fence(g_rdev, &f5, &cf_foff)) okn = 0;
        ls_render_get_diag(g_rdev, &dtmp);
        if (r1_fence) *r1_fence = f5;
        memcpy(g_mmio_base + 0x10014, &dtmp.ring1_tail_bytes, 4);
        ls_get_cell_t gc5 = { .buffer = gb5.buffer };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gc5) != 0 || gc5.cellindex != base_cell + 1u || dtmp.cf_defer_count != 0u) okn = 0;

        /* Process exit must reclaim ALL remaining CF nodes & coalesce back to 1 span with 0 deferred! */
        ls_render_release_owner(g_rdev, owN);
        ls_render_diag dn_end;
        ls_render_get_diag(g_rdev, &dn_end);
        if (dn_end.cf_active != dn0.cf_active || dn_end.cf_cells_used != dn0.cf_cells_used || dn_end.cf_defer_count != 0u ||
            dn_end.cf_nspans != dn0.cf_nspans || dn_end.cf_fails != 0u) okn = 0;

        printf("  [CHECK N] 1.3.25 CF def_on=%u gap=%lluMiB off=0x%llx mmio18034=0x%08x DPA_fill=(264,528,2112) defer=(%u->0) reuse=(%u,%u) spans=(%u->%u): %s\n",
               dn0.cf_enabled, (unsigned long long)(dn0.cf_gap_size >> 20), (unsigned long long)dn0.cf_vram_off, reg_18034,
               dn_def.cf_defer_count, gc4.cellindex, gc5.cellindex, dn_def.cf_nspans, dn_end.cf_nspans,
               okn ? "PASS" : "FAIL");
        if (!okn) fails++;
    }

    /* Check O (1.3.21): High-DMA LS_GF_CS (200 & 1000 DMAs, 128 syncobjs, heap path, zero 64K ring wrap livelock, ctx rb_index) */
    {
        int oko = 1;
        const uint64_t owO = 0xC5132100ULL;
        ls_render_set_owner(g_rdev, owO);

        /* 1. Verify ls_render_ctx_rb_index distinguishes GFX (0), DEC0 (3), ENC (5) */
        ls_ctx_alloc_uapi c_gfx = { .ring_buffer = 0 };
        ls_ctx_alloc_uapi c_dec = { .ring_buffer = 3 };
        ls_ctx_alloc_uapi c_enc = { .ring_buffer = 5 };
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CTX_ALLOC, &c_gfx) != 0 || ls_render_ctx_rb_index(g_rdev, c_gfx.context) != 0) oko = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CTX_ALLOC, &c_dec) != 0 || ls_render_ctx_rb_index(g_rdev, c_dec.context) != 3) oko = 0;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CTX_ALLOC, &c_enc) != 0 || ls_render_ctx_rb_index(g_rdev, c_enc.context) != 5) oko = 0;
        if (ls_render_ctx_rb_index(g_rdev, 0xdeadbeefu) != -ENOENT) oko = 0;

        /* 2. Submit dma_count=200 (>64) + sig_cnt=128 (>64) via heap path and verify all 128 syncobjs bind to Ring0 fence */
        uint32_t sh[128];
        for (uint32_t i = 0; i < 128u; i++) {
            if (ls_render_syncobj_create(g_rdev, 0u, &sh[i]) != 0) oko = 0;
        }
        ls_dma_info_uapi *dmas = (ls_dma_info_uapi *)calloc(1001u, sizeof(ls_dma_info_uapi));
        if (!dmas) oko = 0;
        for (uint32_t i = 0; i < 1001u && dmas; i++) {
            dmas[i].dma_gpu_va       = 0x1000000000ULL + (uint64_t)i * 64ULL;
            dmas[i].dma_size_in_byte = 64u;
            dmas[i].idb_type         = 0u;
            dmas[i].idb1_index       = (uint32_t)-1;
        }
        volatile uint64_t *r0_fence = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));

        ls_submit_cmd_uapi cs200;
        memset(&cs200, 0, sizeof cs200);
        cs200.context                      = c_gfx.context;
        cs200.dma_count                    = 200u;
        cs200.dma_info                     = (uint64_t)(uintptr_t)dmas;
        cs200.signal_objects.syncobj_count = 128u;
        cs200.signal_objects.syncobj       = (uint64_t)(uintptr_t)sh;
        int rc200 = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs200);
        uint64_t f200 = ls_render_get_last_fence(g_rdev);
        uint64_t wf = 0; uint32_t fsig = 0;
        int ev_pending = ls_render_syncobj_eval_wait(g_rdev, sh, NULL, 128u, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fsig);
        if (rc200 != 0 || ev_pending != LS_SYNCOBJ_EVAL_WAIT_FENCE || wf != f200) oko = 0;

        /* Advance Ring0 fence & mmio_head -> all 128 syncobjs become READY */
        ls_render_diag do1;
        ls_render_get_diag(g_rdev, &do1);
        *r0_fence = f200;
        memcpy(g_mmio_base + 0x10004, &do1.ring0_tail_bytes, 4);
        int ev_ready = ls_render_syncobj_eval_wait(g_rdev, sh, NULL, 128u, LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fsig);
        if (ev_ready != LS_SYNCOBJ_EVAL_READY) oko = 0;

        /* 3. Sweep 6 consecutive max-size dma_count=1000 (rb_bytes=32320 < 32768) submits on empty ring to prove
         *    ZERO 64 KiB ring wrap livelock across every tail alignment including near 32768! */
        int ok1000 = 1;
        for (int k = 0; k < 6; k++) {
            ls_submit_cmd_uapi cs1k;
            memset(&cs1k, 0, sizeof cs1k);
            cs1k.context   = c_gfx.context;
            cs1k.dma_count = 1000u;
            cs1k.dma_info  = (uint64_t)(uintptr_t)dmas;
            int rck = ls_render_gf_ioctl(g_rdev, LS_GF_CS, &cs1k);
            if (rck != 0) { ok1000 = 0; break; }
            ls_render_diag dok;
            ls_render_get_diag(g_rdev, &dok);
            *r0_fence = dok.last_fence;
            memcpy(g_mmio_base + 0x10004, &dok.ring0_tail_bytes, 4);
        }
        if (!ok1000) oko = 0;

        /* 4. Over-cap dma_count=1001 must return -EINVAL cleanly */
        ls_submit_cmd_uapi csOver;
        memset(&csOver, 0, sizeof csOver);
        csOver.context   = c_gfx.context;
        csOver.dma_count = 1001u;
        csOver.dma_info  = (uint64_t)(uintptr_t)dmas;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_CS, &csOver) != -EINVAL) oko = 0;

        free(dmas);
        ls_render_release_owner(g_rdev, owO);
        printf("  [CHECK O] 1.3.21 LS_GF_CS high-DMA (dma200+sig128 rc=%d ev=%d->%d, 6x dma1000 wrap=%s, ctx_rb=0/3/5): %s\n",
               rc200, ev_pending, ev_ready, ok1000 ? "OK" : "FAIL", oko ? "PASS" : "FAIL");
        if (!oko) fails++;
    }

    /* [CHECK P] 1.3.22 Read-only CF/DCC probe: bounds guards, Ring1 GCE copy (gl2=0/1), sentinel & cf_trace PTEs */
    {
        int okp = 1;
        ls_render_diag dp0;
        ls_render_get_diag(g_rdev, &dp0);
        uint64_t pf = 0, pfo = 0, pso = 0;

        /* 1. Bounds & alignment checks */
        if (ls_render_cf_probe_read(g_rdev, 0x101ULL, 512u, 0, &pf, &pfo, &pso) != -EINVAL) okp = 0;
        if (ls_render_cf_probe_read(g_rdev, dp0.cf_vram_off, 128u, 0, &pf, &pfo, &pso) != -EINVAL) okp = 0;
        if (ls_render_cf_probe_read(g_rdev, dp0.cf_vram_off, 8192u, 0, &pf, &pfo, &pso) != -EINVAL) okp = 0;
        if (ls_render_cf_probe_read(g_rdev, (12ULL << 30), 512u, 0, &pf, &pfo, &pso) != -EINVAL) okp = 0;

        /* 2. Valid Ring1 GCE probe read (gl2=0 & gl2=1) at cf_vram_off=0x10000000 */
        int rc_g0 = ls_render_cf_probe_read(g_rdev, dp0.cf_vram_off, 512u, 0, &pf, &pfo, &pso);
        uint32_t sent0 = (rc_g0 == 0 && pso < SIM_VRAM_SIZE) ? *(const uint32_t *)(g_vram_base + pso) : 0u;
        if (rc_g0 != 0 || pf == 0ULL || pso == 0ULL || sent0 != 0xA5A5A5A5u) okp = 0;
        /* Advance simulated Ring1 fence & head */
        ls_render_diag dp1;
        ls_render_get_diag(g_rdev, &dp1);
        *(volatile uint64_t *)(g_vram_base + pfo) = pf;
        memcpy(g_mmio_base + 0x10014, &dp1.ring1_tail_bytes, 4);

        uint64_t pf1 = 0, pfo1 = 0, pso1 = 0;
        int rc_g1 = ls_render_cf_probe_read(g_rdev, dp0.cf_vram_off, 512u, 1, &pf1, &pfo1, &pso1);
        if (rc_g1 != 0 || pf1 != pf + 1ULL || pso1 != pso) okp = 0;
        ls_render_diag dp2;
        ls_render_get_diag(g_rdev, &dp2);
        *(volatile uint64_t *)(g_vram_base + pfo1) = pf1;
        memcpy(g_mmio_base + 0x10014, &dp2.ring1_tail_bytes, 4);
        if (dp2.gce_submits != dp0.gce_submits + 2ULL) okp = 0;

        /* 3. Passive cf_trace capture on compressed BO alloc + LS_GF_GEM_MAP_VA */
        const uint64_t owP = 0xEE500001ULL;
        ls_render_set_owner_proc(g_rdev, owP, 5001, "cf_probe_test");
        ls_render_set_cf_enable(g_rdev, 1);
        ls_gem_create_uapi gcp;
        memset(&gcp, 0, sizeof gcp);
        gcp.sizeInByte      = 256ULL * 1024ULL;
        gcp.align           = 65536ULL;
        gcp.preferredDomain = 2u; /* dom_invisual_vram */
        gcp.compressFormat  = 1u;
        int rc_c = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcp);
        uint64_t cf_f = 0, cf_fo = 0;
        if (ls_render_take_pending_cf_fence(g_rdev, &cf_f, &cf_fo)) {
            ls_render_diag dpc;
            ls_render_get_diag(g_rdev, &dpc);
            *(volatile uint64_t *)(g_vram_base + cf_fo) = cf_f;
            memcpy(g_mmio_base + 0x10014, &dpc.ring1_tail_bytes, 4);
        }
        ls_gem_map_gpuva_uapi gmp;
        memset(&gmp, 0, sizeof gmp);
        gmp.buffer = gcp.buffer;
        int rc_m = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmp);
        struct { uint32_t buffer, cellindex, should_map, pad; uint64_t umd_cpu_va; } gci;
        memset(&gci, 0, sizeof gci);
        gci.buffer = gcp.buffer;
        int rc_gc = ls_render_gf_ioctl(g_rdev, LS_GF_GET_CELLINDEX, &gci);
        struct { uint32_t buffer, size, compress_fmt, cell_index; } aci;
        memset(&aci, 0, sizeof aci);
        aci.buffer = gcp.buffer; aci.compress_fmt = 1u;
        int rc_ac = ls_render_gf_ioctl(g_rdev, LS_GF_ALLOC_CELL_INDEX, &aci);
        struct { uint32_t buffer, kmd_fmt; } gkf;
        memset(&gkf, 0, sizeof gkf);
        gkf.buffer = gcp.buffer;
        int rc_kf = ls_render_gf_ioctl(g_rdev, LS_GF_GET_KMDFMT, &gkf);
        ls_render_diag dp3;
        ls_render_get_diag(g_rdev, &dp3);
        ls_cf_trace_entry tr[LS_CF_TRACE_CAP];
        uint32_t tr_seq = 0;
        ls_render_get_cf_trace(g_rdev, tr, &tr_seq);
        const ls_cf_trace_entry *last = (tr_seq > 0u) ? &tr[(tr_seq - 1u) & (LS_CF_TRACE_CAP - 1u)] : NULL;
        if (rc_c != 0 || rc_m != 0 || rc_gc != 0 || rc_ac != 0 || rc_kf != 0 ||
            LS_CF_TRACE_CAP != 8 ||
            dp3.cf_get_cell_cnt == 0u || dp3.cf_alloc_cell_cnt == 0u || dp3.cf_kmdfmt_cnt == 0u ||
            dp3.cf_last_cell_idx != gci.cellindex || dp3.cf_last_alloc_fmt != 1u ||
            !last || !last->valid ||
            last->pid != 5001 || last->bo_size != 256ULL * 1024ULL ||
            last->bo_vram_off < 0x15000000ULL || (last->bo_vram_off + last->bo_size) > 0x2E8B00000ULL ||
            last->cell_count != 2u || last->fill_len != 528ULL ||
            last->gpu_va != gmp.gpu_va ||
            !(last->pte_l0 & 1u) || !(last->pte_l1 & 1u) || !(last->pte_l2 & 1u)) {
            okp = 0;
        }
        ls_render_release_owner(g_rdev, owP);
        printf("  [CHECK P] 1.3.25 CF/MHB RO-probe (gl2=0/1 rc=%d/%d sent=0x%08x pa=0x%llx trace_seq=%u cap=%u ioctl=%u/%u/%u fill=%llu pte=%08x/%08x/%08x): %s\n",
               rc_g0, rc_g1, sent0, last ? (unsigned long long)last->bo_vram_off : 0ULL,
               tr_seq, (unsigned)LS_CF_TRACE_CAP,
               dp3.cf_get_cell_cnt, dp3.cf_alloc_cell_cnt, dp3.cf_kmdfmt_cnt,
               last ? (unsigned long long)last->fill_len : 0ULL,
               last ? last->pte_l0 : 0u, last ? last->pte_l1 : 0u, last ? last->pte_l2 : 0u,
               okp ? "PASS" : "FAIL");
        if (!okp) fails++;
    }

    /* [CHECK Q] 1.3.26 64 KiB GPU VRAM huge pages (MEM_TYPE_64KB) + default hw_limit=4:
     *   1. Real libvulkan_gf.so boot already mapped >=1 BO via 64 KiB huge pages (d1.huge_bos > 0);
     *   2. 5 MiB (80 x 64 KiB, 2 L1 PDEs) VRAM BO encodes L1 bit5=0x20, 6-bit L2 idx, (pfn64<<2),
     *      and ls_render_walk_pt_owner resolves arbitrary 4 KiB sub-offsets (SURF_PUBLISH parity);
     *   3. 4 KiB BAR0 BO & 128 KiB SysMem BO stay 4 KiB in segregated 4K VA arena (zero BAR0 bloat / zero clash);
     *   4. Live hot-toggle huge_page 1->0->1 cleanly unmaps & reclaims existing 64K BOs with zero leak;
     *   5. Fresh render_dev default sched_hw_limit == 4 (allows 2 in-flight jobs/owner vs WS). */
    {
        int okq = 1;
        if (!d1.huge_page_enabled || d1.huge_bos == 0u || d1.pt_l2_64k_count == 0u) okq = 0;

        const uint64_t owQ = 0xEE600001ULL;
        ls_render_set_owner_proc(g_rdev, owQ, 6001, "hugepage_test");
        ls_render_set_huge_page(g_rdev, 1);

        ls_render_diag dq0;
        ls_render_get_diag(g_rdev, &dq0);

        /* 2. 5 MiB VRAM BO -> 80 x 64 KiB pages spanning 2 L1 PDEs (64 + 16 PTEs) */
        const uint64_t big_sz = 5ULL * 1024ULL * 1024ULL;
        ls_gem_create_uapi gcBig;
        memset(&gcBig, 0, sizeof gcBig);
        gcBig.sizeInByte      = big_sz;
        gcBig.align           = 4096ULL; /* verify KMD promotes >=64K VRAM align to 64 KiB */
        gcBig.preferredDomain = 2u;      /* dom_invisual_vram */
        int rcBigC = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcBig);
        ls_gem_map_gpuva_uapi gmBig;
        memset(&gmBig, 0, sizeof gmBig);
        gmBig.buffer = gcBig.buffer;
        int rcBigM = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmBig);

        ls_render_diag dq1;
        ls_render_get_diag(g_rdev, &dq1);

        uint64_t pa0 = 0, paMid = 0, paEnd = 0;
        uint32_t pte0 = 0, pteMid = 0, pteEnd = 0;
        const uint64_t midOff = (big_sz / 2ULL) + 4096ULL; /* intentionally non-64K-aligned! */
        const uint64_t endOff = big_sz - 4096ULL;          /* intentionally non-64K-aligned! */
        int w0 = ls_render_walk_pt_owner(g_rdev, owQ, gmBig.gpu_va, &pa0, &pte0);
        int wM = ls_render_walk_pt_owner(g_rdev, owQ, gmBig.gpu_va + midOff, &paMid, &pteMid);
        int wE = ls_render_walk_pt_owner(g_rdev, owQ, gmBig.gpu_va + endOff, &paEnd, &pteEnd);

        /* Inspect raw L1 PDEs directly in simulated VRAM to prove bit5=0x20 and L2[64]==0 */
        uint32_t raw_l1_0 = 0, raw_l1_1 = 0, raw_l2_64 = 0xFFFFFFFFu;
        {
            int proc_tmp = 0;
            uint32_t l0_shr9 = 0;
            if (ls_render_get_owner_vm_mmu(g_rdev, owQ, &proc_tmp, &l0_shr9) == 0) {
                uint64_t l0_off = (uint64_t)l0_shr9 << 9;
                uint16_t l0_i = (uint16_t)((gmBig.gpu_va >> 32) & 0xffu);
                uint16_t l1_i = (uint16_t)((gmBig.gpu_va >> 22) & 0x3ffu);
                uint32_t e0 = *(const uint32_t *)(g_vram_base + l0_off + (uint64_t)l0_i * 4ULL);
                if (e0 & 1u) {
                    uint64_t l1_off = (uint64_t)(e0 >> 6) << 12;
                    raw_l1_0 = *(const uint32_t *)(g_vram_base + l1_off + (uint64_t)l1_i * 4ULL);
                    raw_l1_1 = *(const uint32_t *)(g_vram_base + l1_off + (uint64_t)(l1_i + 1u) * 4ULL);
                    if (raw_l1_0 & 1u) {
                        uint64_t l2_off = (uint64_t)(raw_l1_0 >> 6) << 12;
                        raw_l2_64 = *(const uint32_t *)(g_vram_base + l2_off + 64ULL * 4ULL);
                    }
                }
            }
        }
        uint32_t exp_pte0 = 1u | ((((uint32_t)(pa0 >> 16) << 2) & 0x7FFFFFCu) << 4);
        if (rcBigC != 0 || rcBigM != 0 ||
            gmBig.gpu_va < 0x2000000000ULL || gmBig.gpu_va >= 0x3000000000ULL ||
            (pa0 & 65535ULL) != 0ULL ||
            w0 != 0 || wM != 0 || wE != 0 ||
            paMid != pa0 + midOff || paEnd != pa0 + endOff ||
            pte0 != exp_pte0 ||
            (raw_l1_0 & 0x31u) != 0x21u || (raw_l1_1 & 0x31u) != 0x21u ||
            raw_l2_64 != 0u ||
            dq1.pt_l2_64k_count != dq0.pt_l2_64k_count + 2u ||
            dq1.huge_bos != dq0.huge_bos + 1u ||
            dq1.huge_active != dq0.huge_active + 1u) {
            okq = 0;
        }

        /* 3. Small 4 KiB BAR0 VRAM BO + 128 KiB SysMem BO in SAME VM must stay 4 KiB in [0x10..0x20 GiB) */
        ls_gem_create_uapi gcSmall, gcSys;
        memset(&gcSmall, 0, sizeof gcSmall);
        gcSmall.sizeInByte      = 4096ULL;
        gcSmall.align           = 4096ULL;
        gcSmall.preferredDomain = 1u; /* BAR0 visual VRAM */
        int rcSmallC = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcSmall);
        ls_gem_map_gpuva_uapi gmSmall = { .buffer = gcSmall.buffer };
        int rcSmallM = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmSmall);

        memset(&gcSys, 0, sizeof gcSys);
        gcSys.sizeInByte      = 128ULL * 1024ULL;
        gcSys.align           = 4096ULL;
        gcSys.preferredDomain = 3u; /* dom_system_pages */
        int rcSysC = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcSys);
        ls_gem_map_gpuva_uapi gmSys = { .buffer = gcSys.buffer };
        int rcSysM = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmSys);

        uint64_t paSmall = 0, paSys = 0; uint32_t pteSmall = 0, pteSys = 0;
        int wS = ls_render_walk_pt_owner(g_rdev, owQ, gmSmall.gpu_va, &paSmall, &pteSmall);
        int wY = ls_render_walk_pt_owner(g_rdev, owQ, gmSys.gpu_va + 4096ULL, &paSys, &pteSys);
        ls_render_diag dq2;
        ls_render_get_diag(g_rdev, &dq2);
        if (rcSmallC != 0 || rcSmallM != 0 || rcSysC != 0 || rcSysM != 0 ||
            gmSmall.gpu_va < 0x1000000000ULL || gmSmall.gpu_va >= 0x2000000000ULL ||
            gmSys.gpu_va   < 0x1000000000ULL || gmSys.gpu_va   >= 0x2000000000ULL ||
            wS != 0 || wY != 0 || (pteSmall & 4u) != 0u || (pteSys & 4u) == 0u ||
            dq2.vram_used_bytes != dq1.vram_used_bytes + 4096ULL || /* ZERO BAR0 64K bloat! */
            dq2.huge_active != dq1.huge_active) {
            okq = 0;
        }

        /* 4. Live hot-toggle huge_page 1 -> 0: new 256 KiB VRAM BO uses 4K arena while existing 64K BO still works & unmaps cleanly */
        ls_render_set_huge_page(g_rdev, 0);
        ls_gem_create_uapi gcOff;
        memset(&gcOff, 0, sizeof gcOff);
        gcOff.sizeInByte      = 256ULL * 1024ULL;
        gcOff.align           = 4096ULL;
        gcOff.preferredDomain = 2u;
        int rcOffC = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &gcOff);
        ls_gem_map_gpuva_uapi gmOff = { .buffer = gcOff.buffer };
        int rcOffM = ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &gmOff);
        uint64_t paOff = 0, paBigStill = 0;
        int wO = ls_render_walk_pt_owner(g_rdev, owQ, gmOff.gpu_va + 8192ULL, &paOff, NULL);
        int wBStill = ls_render_walk_pt_owner(g_rdev, owQ, gmBig.gpu_va + midOff, &paBigStill, NULL);

        /* Unmap & close 64K BO while huge_page==0 -> must reclaim both 64K L2 PT pages and drop huge_active */
        ls_render_gem_close(g_rdev, gcBig.buffer);
        ls_render_diag dq3;
        ls_render_get_diag(g_rdev, &dq3);
        int wBAfter = ls_render_walk_pt_owner(g_rdev, owQ, gmBig.gpu_va, &paBigStill, NULL);

        if (rcOffC != 0 || rcOffM != 0 ||
            gmOff.gpu_va < 0x1000000000ULL || gmOff.gpu_va >= 0x2000000000ULL ||
            wO != 0 || wBStill != 0 || paBigStill != pa0 + midOff ||
            wBAfter == 0 ||
            dq3.pt_l2_64k_count != dq0.pt_l2_64k_count ||
            dq3.huge_active != dq0.huge_active) {
            okq = 0;
        }

        ls_render_set_huge_page(g_rdev, 1);
        ls_render_release_owner(g_rdev, owQ);
        ls_render_diag dq4;
        ls_render_get_diag(g_rdev, &dq4);
        if (dq4.pt_l2_64k_count != dq0.pt_l2_64k_count || dq4.huge_active != dq0.huge_active) okq = 0;

        /* 5. Verify default hw_limit=4 semantics on fresh ls_render_create():
         *    - 1.3.49 default ws_app_cap=1 caps Chrome to 1 in-flight while WindowServer is active;
         *    - with ws_app_cap=0 (or non-WS contention), per_owner_cap = hw_limit/2 = 2 (1st & 2nd pass, 3rd -EAGAIN). */
        int def_hw4_ok = 1;
        {
            ls_render_env env4 = env;
            ls_render_dev *r4 = ls_render_create(&env4);
            if (!r4 || ls_render_hw_init(r4) != 0) {
                def_hw4_ok = 0;
            } else {
                const uint64_t ws4 = 0x77001ULL, app4 = 0x77002ULL;
                ls_render_set_owner_proc(r4, ws4, 701, "WindowServer");
                ls_ctx_alloc_uapi cws = { .ring_buffer = 0 };
                ls_render_gf_ioctl(r4, LS_GF_CTX_ALLOC, &cws);
                ls_dma_info_uapi d0 = { .dma_gpu_va = 0x1000000000ULL, .dma_size_in_byte = 64, .idb1_index = (uint32_t)-1 };
                ls_submit_cmd_uapi cs = { .context = cws.context, .dma_count = 1, .dma_info = (uint64_t)(uintptr_t)&d0 };
                if (ls_render_gf_ioctl(r4, LS_GF_CS, &cs) != 0) def_hw4_ok = 0;

                ls_render_set_owner_proc(r4, app4, 702, "Chrome");
                ls_ctx_alloc_uapi capp = { .ring_buffer = 0 };
                ls_render_gf_ioctl(r4, LS_GF_CTX_ALLOC, &capp);
                cs.context = capp.context;
                /* 1.3.49 default ws_app_cap=1: 1st passes, 2nd returns -EAGAIN while WS is active */
                int r_s1 = ls_render_gf_ioctl(r4, LS_GF_CS, &cs);
                int r_s2 = ls_render_gf_ioctl(r4, LS_GF_CS, &cs);
                if (r_s1 != 0 || r_s2 != -EAGAIN) def_hw4_ok = 0;
                /* With ws_app_cap=0, per_owner_cap = hw_limit/2 = 2: 2nd now passes, 3rd returns -EAGAIN! */
                ls_render_set_sched_ws_app_cap(r4, 0);
                int r_s2b = ls_render_gf_ioctl(r4, LS_GF_CS, &cs);
                int r_s3  = ls_render_gf_ioctl(r4, LS_GF_CS, &cs);
                if (r_s2b != 0 || r_s3 != -EAGAIN) def_hw4_ok = 0;
                ls_render_destroy(r4);
            }
        }
        if (!def_hw4_ok) okq = 0;

        printf("  [CHECK Q] 1.3.26 64K huge-page + hw_limit=4 (vk_huge=%u va=0x%llx l1=%08x/%08x pte0=%08x mid_ok=%d small4k_bar0=+4KB hot_toggle=OK def_hw4=%s): %s\n",
               d1.huge_bos, (unsigned long long)gmBig.gpu_va, raw_l1_0, raw_l1_1, pte0,
               (paMid == pa0 + midOff && paEnd == pa0 + endOff) ? 1 : 0,
               def_hw4_ok ? "OK" : "FAIL", okq ? "PASS" : "FAIL");
        if (!okq) fails++;
    }

    /* CHECK R: 1.3.28 Guilty VM fault isolation on GPU hang soft-reset (+ real libvulkan_gf.so ban test) */
    {
        int okr = 1;
        ls_render_env envR = env;
        ls_render_dev *rR = ls_render_create(&envR);
        ls_guilty_info gi_bad = {0}, gi_ws = {0}, gi_s3 = {0}, gi_man = {0}, gi_t1 = {0}, gi_t2 = {0};
        ls_render_diag dr_end = {0};
        int vk_ban_sr = 0;
        if (!rR || ls_render_hw_init(rR) != 0) {
            okr = 0;
        } else {
            volatile uint64_t *fvR = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(rR));
            const uint64_t wsR = 0x88001ULL, badR = 0x88002ULL, goodR = 0x88003ULL;
            ls_dma_info_uapi d0 = { .dma_gpu_va = 0x1000000000ULL, .dma_size_in_byte = 64, .idb1_index = (uint32_t)-1 };

            ls_render_set_owner_proc(rR, wsR, 101, "WindowServer");
            ls_ctx_alloc_uapi cws = { .ring_buffer = 0 };
            ls_render_gf_ioctl(rR, LS_GF_CTX_ALLOC, &cws);

            ls_render_set_owner_proc(rR, badR, 202, "Blender");
            ls_ctx_alloc_uapi cbad = { .ring_buffer = 0 };
            ls_render_gf_ioctl(rR, LS_GF_CTX_ALLOC, &cbad);
            ls_sync_create_uapi sb;
            memset(&sb, 0, sizeof sb);
            ls_render_gf_ioctl(rR, LS_GF_SYNC_CREATE, &sb);
            ls_gem_create_uapi gb = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_render_gf_ioctl(rR, LS_GF_GEM_CREATE, &gb);

            ls_render_set_owner_proc(rR, goodR, 303, "Safari");
            ls_ctx_alloc_uapi cgood = { .ring_buffer = 0 };
            ls_render_gf_ioctl(rR, LS_GF_CTX_ALLOC, &cgood);

            ls_submit_cmd_uapi cs = { .context = cbad.context, .dma_count = 1, .dma_info = (uint64_t)(uintptr_t)&d0 };

            /* 1. S3 resume (do_hw_reset=0) and manual reset (ban_guilty=0) must NEVER blame or ban */
            ls_render_set_owner_proc(rR, badR, 202, "Blender");
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            ls_render_recover_gpu_ex(rR, 0, 1, &gi_s3);
            if (gi_s3.found != 0 || ls_render_is_owner_banned(rR, badR) != 0) okr = 0;

            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            ls_render_recover_gpu_ex(rR, 1, 0, &gi_man);
            if (gi_man.found != 0 || ls_render_is_owner_banned(rR, badR) != 0) okr = 0;

            /* 2. Exact FIFO blame: completed WS job -> stalled Blender job -> queued WS & Safari victims */
            ls_render_set_owner_proc(rR, wsR, 101, "WindowServer");
            cs.context = cws.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            *fvR = ls_render_get_last_fence(rR); /* WS job finished cleanly */

            ls_render_set_owner_proc(rR, badR, 202, "Blender");
            cs.context = cbad.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            uint64_t badFence = ls_render_get_last_fence(rR); /* stalls here: *fvR < badFence */

            ls_render_set_owner_proc(rR, wsR, 101, "WindowServer");
            cs.context = cws.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;

            ls_render_set_owner_proc(rR, goodR, 303, "Safari");
            cs.context = cgood.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;

            if (ls_render_recover_gpu_ex(rR, 1, 1, &gi_bad) != 0) okr = 0;
            if (!gi_bad.found || gi_bad.owner_id != badR || gi_bad.bsd_pid != 202 ||
                strcmp(gi_bad.proc_name, "Blender") != 0 || gi_bad.fence != badFence ||
                gi_bad.hang_count != 1u || gi_bad.banned != 1u || gi_bad.exempt_ws != 0u) {
                okr = 0;
            }
            if (!ls_render_is_owner_banned(rR, badR) ||
                ls_render_is_owner_banned(rR, wsR) ||
                ls_render_is_owner_banned(rR, goodR)) {
                okr = 0;
            }

            /* 3. Banned VM CS & SYNC_SIGNAL rejected with -EIO without advancing Ring0; WS/Safari/cleanup work */
            uint64_t fenceBeforeReject = ls_render_get_last_fence(rR);
            ls_render_set_owner_proc(rR, badR, 202, "Blender");
            cs.context = cbad.context;
            int rcBadCs = ls_render_gf_ioctl(rR, LS_GF_CS, &cs);
            ls_sync_signal_uapi ssig = { .sync_object_handle = sb.sync_object_handle, .fence_value = 1 };
            int rcBadSig = ls_render_gf_ioctl(rR, LS_GF_SYNC_SIGNAL, &ssig);
            if (rcBadCs != -EIO || rcBadSig != -EIO ||
                ls_render_get_last_fence(rR) != fenceBeforeReject) {
                okr = 0;
            }

            ls_render_set_owner_proc(rR, wsR, 101, "WindowServer");
            cs.context = cws.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            *fvR = ls_render_get_last_fence(rR);

            ls_render_set_owner_proc(rR, goodR, 303, "Safari");
            cs.context = cgood.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            *fvR = ls_render_get_last_fence(rR);

            /* Cleanup & respawn of banned owner yields fresh clean VM */
            ls_render_set_owner_proc(rR, badR, 202, "Blender");
            if (ls_render_gem_close(rR, gb.buffer) != 0) okr = 0;
            ls_render_release_owner(rR, badR);
            if (ls_render_is_owner_banned(rR, badR) != 0) okr = 0;

            /* 4. WindowServer hard exemption: even if WS owns the stalled head job, NEVER ban WS */
            ls_render_set_owner_proc(rR, wsR, 101, "WindowServer");
            cs.context = cws.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0; /* *fvR < last_fence */
            if (ls_render_recover_gpu_ex(rR, 1, 1, &gi_ws) != 0) okr = 0;
            if (!gi_ws.found || !gi_ws.exempt_ws || gi_ws.banned != 0u ||
                ls_render_is_owner_banned(rR, wsR) != 0) {
                okr = 0;
            }
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            *fvR = ls_render_get_last_fence(rR);

            /* 5. Threshold=2 + live hot-disable escape hatch (ban_enabled=0 unblocks immediately) */
            ls_render_set_ban_config(rR, 1, 2u);
            ls_render_set_owner_proc(rR, goodR, 303, "Safari");
            cs.context = cgood.context;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            ls_render_recover_gpu_ex(rR, 1, 1, &gi_t1);
            if (!gi_t1.found || gi_t1.hang_count != 1u || gi_t1.banned != 0u ||
                ls_render_is_owner_banned(rR, goodR) != 0) okr = 0;
            if (ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            ls_render_recover_gpu_ex(rR, 1, 1, &gi_t2);
            if (!gi_t2.found || gi_t2.hang_count != 2u || gi_t2.banned != 1u ||
                ls_render_is_owner_banned(rR, goodR) != 1 ||
                ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != -EIO) okr = 0;

            ls_render_set_ban_config(rR, 0, 2u);
            if (ls_render_is_owner_banned(rR, goodR) != 0 ||
                ls_render_gf_ioctl(rR, LS_GF_CS, &cs) != 0) okr = 0;
            *fvR = ls_render_get_last_fence(rR);

            ls_render_get_diag(rR, &dr_end);
            if (dr_end.banned_vms_total != 2u || dr_end.banned_cs_rejects != 3u) okr = 0;
            ls_render_destroy(rR);
        }

        /* 6. End-to-end REAL libvulkan_gf.so check:
         *    - Ban TestVkApp VM -> next pSubmit must NOT touch Ring0 (LS_GF_CS rejected with -EIO);
         *    - Real vkWaitForFences -> drmSyncobjWait returns -EIO -> libvulkan_gf.so returns VK_ERROR_UNKNOWN (-13),
         *      which immediately trips nvmtl_vk_submit_finish() g_state = -1! */
        {
            typedef int (*PFN_CreateFence)(VkDevice, const void *, const void *, VkFence *);
            typedef int (*PFN_WaitFences)(VkDevice, uint32_t, const VkFence *, uint32_t, uint64_t);
            typedef void (*PFN_DestroyFence)(VkDevice, VkFence, const void *);
            PFN_CreateFence  pCreateFence  = (PFN_CreateFence)gdpa(dev, "vkCreateFence");
            PFN_WaitFences   pWaitFences   = (PFN_WaitFences)gdpa(dev, "vkWaitForFences");
            PFN_DestroyFence pDestroyFence = (PFN_DestroyFence)gdpa(dev, "vkDestroyFence");
            VkFence vkFence = NULL;
            struct { int sType; const void *pNext; uint32_t flags; } fci = { 8 /* VK_STRUCTURE_TYPE_FENCE_CREATE_INFO */, NULL, 0 };
            if (!pCreateFence || !pWaitFences || !pDestroyFence || pCreateFence(dev, &fci, NULL, &vkFence) != 0) {
                okr = 0;
            } else {
                ls_render_set_owner_proc(g_rdev, 0x1001ULL, 1001, "TestVkApp");
                volatile uint64_t *fvG = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(g_rdev));
                *fvG = ls_render_get_last_fence(g_rdev);
                int sr_ok = pSubmit(q, 1, &si, vkFence); /* puts real TestVkApp GFX job in job_q/gfx_flight */
                ls_guilty_info gi_vk = {0};
                /* Leave *fvG behind the new fence to simulate hang -> recover & ban TestVkApp */
                ls_render_recover_gpu_ex(g_rdev, 1, 1, &gi_vk);
                uint64_t fBefore = ls_render_get_last_fence(g_rdev);
                ls_render_diag dgBefore, dgAfter;
                ls_render_get_diag(g_rdev, &dgBefore);
                (void)pSubmit(q, 1, &si, vkFence); /* libvulkan_gf ignores LS_GF_CS errno, but Ring0 MUST NOT advance! */
                ls_render_get_diag(g_rdev, &dgAfter);
                vk_ban_sr = pWaitFences(dev, 1, &vkFence, 1, 1000000000ULL); /* MUST return VK_ERROR_UNKNOWN (-13)! */
                pDestroyFence(dev, vkFence, NULL);
                if (sr_ok != 0 || !gi_vk.found || gi_vk.banned != 1u ||
                    !ls_render_is_owner_banned(g_rdev, 0x1001ULL) ||
                    ls_render_get_last_fence(g_rdev) != fBefore ||
                    dgAfter.banned_cs_rejects <= dgBefore.banned_cs_rejects ||
                    vk_ban_sr != -13) {
                    okr = 0;
                }
            }
        }

        printf("  [CHECK R] 1.3.28 guilty-VM-ban (guilty=%s/%d f=%llu ban=%u ws_exempt=%u s3/man=0 thr2=%u->%u rej=%u vk_wait_err=%d): %s\n",
               gi_bad.proc_name, gi_bad.bsd_pid, (unsigned long long)gi_bad.fence,
               (unsigned)gi_bad.banned, (unsigned)gi_ws.exempt_ws,
               gi_t1.banned, gi_t2.banned, dr_end.banned_cs_rejects, vk_ban_sr,
               okr ? "PASS" : "FAIL");
        if (!okr) fails++;
    }

    /* Check S (1.3.29): MSI IRQ active mode skips pre-doorbell clear_fence_irq (0x22c044) on Ring0 & Ring1 */
    {
        int oks = 1;
        ls_render_env envS = env;
        ls_render_dev *rS = ls_render_create(&envS);
        if (!rS || ls_render_hw_init(rS) != 0) {
            oks = 0;
        } else {
            uint64_t owS = 0x55AA1329ULL;
            ls_render_set_owner_proc(rS, owS, 1329, "IrqCheckApp");
            ls_ctx_alloc_uapi ctxS = { .ring_buffer = 0 };
            if (ls_render_gf_ioctl(rS, LS_GF_CTX_ALLOC, &ctxS) != 0) oks = 0;
            ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi gm = { 0 };
            if (ls_render_gf_ioctl(rS, LS_GF_GEM_CREATE, &gc) != 0) oks = 0;
            gm.buffer = gc.buffer;
            if (ls_render_gf_ioctl(rS, LS_GF_GEM_MAP_VA, &gm) != 0) oks = 0;
            ls_dma_info_uapi dm = { .dma_gpu_va = gm.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi cs;
            memset(&cs, 0, sizeof cs);
            cs.context = ctxS.context; cs.dma_count = 1; cs.dma_info = (uint64_t)(uintptr_t)&dm;

            int clr_off_r0 = 0, db_off_r0 = 0, clr_on_r0 = 0, db_on_r0 = 0;
            int clr_off_r1 = 0, db_off_r1 = 0, clr_on_r1 = 0, db_on_r1 = 0;
            uint64_t pf = 0, pfo = 0, psc = 0;

            /* 1) irq_active=0 -> Ring0 & Ring1 MUST clear 0x22c044 before ringing doorbell */
            ls_render_set_irq_active(rS, 0);
            g_nmrec = 0;
            if (ls_render_gf_ioctl(rS, LS_GF_CS, &cs) != 0) oks = 0;
            for (size_t i = 0; i < g_nmrec; i++) {
                if (g_mrec[i].is_w && g_mrec[i].off == 0x22c044u && g_mrec[i].val == 0x10u) clr_off_r0++;
                if (g_mrec[i].is_w && g_mrec[i].off == 0x10008u) db_off_r0++;
            }
            g_nmrec = 0;
            if (ls_render_cf_probe_read(rS, SIM_GOP_RESERVE, 256u, 0, &pf, &pfo, &psc) != 0) oks = 0;
            for (size_t i = 0; i < g_nmrec; i++) {
                if (g_mrec[i].is_w && g_mrec[i].off == 0x22c044u && g_mrec[i].val == 0x10u) clr_off_r1++;
                if (g_mrec[i].is_w && g_mrec[i].off == 0x10018u) db_off_r1++;
            }

            /* 2) irq_active=1 -> Ring0 & Ring1 MUST ring doorbell with ZERO writes to 0x22c044 */
            ls_render_set_irq_active(rS, 1);
            g_nmrec = 0;
            if (ls_render_gf_ioctl(rS, LS_GF_CS, &cs) != 0) oks = 0;
            for (size_t i = 0; i < g_nmrec; i++) {
                if (g_mrec[i].is_w && g_mrec[i].off == 0x22c044u) clr_on_r0++;
                if (g_mrec[i].is_w && g_mrec[i].off == 0x10008u) db_on_r0++;
            }
            g_nmrec = 0;
            if (ls_render_cf_probe_read(rS, SIM_GOP_RESERVE, 256u, 0, &pf, &pfo, &psc) != 0) oks = 0;
            for (size_t i = 0; i < g_nmrec; i++) {
                if (g_mrec[i].is_w && g_mrec[i].off == 0x22c044u) clr_on_r1++;
                if (g_mrec[i].is_w && g_mrec[i].off == 0x10018u) db_on_r1++;
            }

            if (clr_off_r0 != 1 || db_off_r0 != 1 || clr_off_r1 != 1 || db_off_r1 != 1 ||
                clr_on_r0 != 0 || db_on_r0 != 1 || clr_on_r1 != 0 || db_on_r1 != 1) {
                oks = 0;
            }
            ls_render_destroy(rS);
            printf("  [CHECK S] 1.3.29 MSI irq_active doorbell clear-fence guard (off r0=%d/%d r1=%d/%d | on r0=%d/%d r1=%d/%d): %s\n",
                   clr_off_r0, db_off_r0, clr_off_r1, db_off_r1,
                   clr_on_r0, db_on_r0, clr_on_r1, db_on_r1,
                   oks ? "PASS" : "FAIL");
        }
        if (!oks) fails++;
    }

    /* Check T (1.3.30): Hardware clock gating (A1: 0x10768/0x1076c) on init & recovery */
    {
        int okt = 1;
        ls_render_env envT = env;
        envT.init_mhb_pci = 1u;
        ls_render_dev *rT = ls_render_create(&envT);
        uint32_t init0_68 = 0xdeadbeefu, init0_6c = 0xdeadbeefu;
        uint32_t rec1_68  = 0u,          rec1_6c  = 0u;
        uint32_t rec0_68  = 0xdeadbeefu, rec0_6c  = 0xdeadbeefu;
        if (!rT) {
            okt = 0;
        } else {
            /* Default cg_enabled=0 -> init writes 0/0 */
            if (ls_render_hw_init(rT) != 0) okt = 0;
            memcpy(&init0_68, g_mmio_base + 0x10768u, 4);
            memcpy(&init0_6c, g_mmio_base + 0x1076cu, 4);
            /* Enable cg_enabled=1 -> recover_gpu_ex writes 0x01561021 / 0x00461021 */
            ls_render_set_cg_enable(rT, 1);
            ls_render_recover_gpu_ex(rT, 0, 0, NULL);
            memcpy(&rec1_68, g_mmio_base + 0x10768u, 4);
            memcpy(&rec1_6c, g_mmio_base + 0x1076cu, 4);
            /* Disable cg_enabled=0 -> recover_gpu_ex restores 0 / 0 */
            ls_render_set_cg_enable(rT, 0);
            ls_render_recover_gpu_ex(rT, 0, 0, NULL);
            memcpy(&rec0_68, g_mmio_base + 0x10768u, 4);
            memcpy(&rec0_6c, g_mmio_base + 0x1076cu, 4);
            ls_render_destroy(rT);
            if (init0_68 != 0u || init0_6c != 0u ||
                rec1_68 != 0x01561021u || rec1_6c != 0x00461021u ||
                rec0_68 != 0u || rec0_6c != 0u) {
                okt = 0;
            }
        }
        printf("  [CHECK T] 1.3.30 HW clock gating (init0=%x/%x rec1=%08x/%08x rec0=%x/%x): %s\n",
               init0_68, init0_6c, rec1_68, rec1_6c, rec0_68, rec0_6c,
               okt ? "PASS" : "FAIL");
        if (!okt) fails++;
    }

    /* Check U (1.3.33): 2D Tiled SurfShare V2 (TILED + EXISTING_ONLY + GEM_QUERY_INFOS is_tiled=1)
     *                   + Ring1 GCE 2D Hardware Detile Pageoff (112B detile + 188B GL2 flush + RB1 TLB inv) */
    {
        int oku = 1;
        ls_render_env envU = env;
        ls_render_dev *rU = ls_render_create(&envU);
        uint32_t po_tiled_cnt = 0u, gce_sub_delta = 0u, r0_sub_delta = 0u;
        uint8_t prod_tiled_q = 0u, cons_tiled_q = 0u;
        if (!rU || ls_render_hw_init(rU) != 0) {
            oku = 0;
        } else {
            const uint64_t owProd = 0x55133301ULL;
            const uint64_t owCons = 0x55133302ULL;
            const uint32_t sid    = 0x7333u;
            const uint32_t w = 777u, h = 555u, bpp = 4u, row = 3328u, fmt = 0x0ccu;
            const uint64_t tiled_need = 896ULL * 640ULL * 4ULL; /* 2,293,760 B */
            const uint64_t lin_bytes  = (uint64_t)row * h;      /* 1,847,040 B */

            /* 1. EXISTING_ONLY on non-existent surface MUST return -ENOENT and allocate 0 shared_surfs */
            ls_render_set_owner(rU, owCons);
            ls_surf_open_meta m_ex = { LS_SURF_OPEN_IN_TILED | LS_SURF_OPEN_IN_EXISTING_ONLY, w, h, row, bpp, fmt };
            uint32_t h_none = 0, fl_none = 0; uint64_t asz_none = 0;
            if (ls_render_surf_open_ex(rU, sid, 0, tiled_need, 0u, &m_ex, &h_none, &asz_none, &fl_none) != -ENOENT) oku = 0;
            ls_render_diag du0; ls_render_get_diag(rU, &du0);
            if (du0.shared_surf_count != 0u) oku = 0;

            /* 2. Producer opens 2D Tiled shared surface -> CREATED | TILED, QUERY_INFOS reports is_tiled=1 & cf=0 */
            ls_render_set_owner(rU, owProd);
            ls_surf_open_meta m_prod = { LS_SURF_OPEN_IN_TILED, w, h, row, bpp, fmt };
            uint32_t h_prod = 0, fl_prod = 0; uint64_t asz_prod = 0;
            if (ls_render_surf_open_ex(rU, sid, 0, tiled_need, 1u, &m_prod, &h_prod, &asz_prod, &fl_prod) != 0) oku = 0;
            if (h_prod == 0u || asz_prod != 2293760ULL ||
                fl_prod != (LS_SURF_OPEN_OUT_CREATED | LS_SURF_OPEN_OUT_TILED)) oku = 0;

            uint8_t info_buf[200]; memset(info_buf, 0, sizeof info_buf);
            struct { uint32_t h, sz; uint64_t ptr; } qi = { h_prod, sizeof info_buf, (uint64_t)(uintptr_t)info_buf };
            if (ls_render_gf_ioctl(rU, LS_GF_GEM_QUERY_INFOS, &qi) != 0) oku = 0;
            prod_tiled_q = info_buf[0x6c];
            uint32_t q_cf = 0; memcpy(&q_cf, info_buf + 0x40, 4);
            if (prod_tiled_q != 1u || q_cf != 0u) oku = 0;
            struct { uint32_t buf, cell, map, pad; uint64_t va; } gc = { h_prod, 0, 0, 0, 0 };
            if (ls_render_gf_ioctl(rU, LS_GF_GET_CELLINDEX, &gc) != 0 || gc.cell != 0xFFFFFFFFu) oku = 0;

            /* 3. Consumer opens EXISTING_ONLY | TILED -> attaches without CREATED, is_tiled=1; mismatched layout fails */
            ls_render_set_owner(rU, owCons);
            uint32_t h_cons = 0, fl_cons = 0; uint64_t asz_cons = 0;
            if (ls_render_surf_open_ex(rU, sid, 0, tiled_need, 0u, &m_ex, &h_cons, &asz_cons, &fl_cons) != 0) oku = 0;
            if (h_cons == 0u || asz_cons != asz_prod || fl_cons != LS_SURF_OPEN_OUT_TILED) oku = 0;
            memset(info_buf, 0, sizeof info_buf);
            qi.h = h_cons;
            if (ls_render_gf_ioctl(rU, LS_GF_GEM_QUERY_INFOS, &qi) != 0) oku = 0;
            cons_tiled_q = info_buf[0x6c];
            if (cons_tiled_q != 1u) oku = 0;

            /* Linear open or wrong width on a tiled shared surf MUST be rejected (-EINVAL) */
            uint32_t h_bad = 0, fl_bad = 0; uint64_t asz_bad = 0;
            if (ls_render_surf_open_ex(rU, sid, 0, lin_bytes, 0u, NULL, &h_bad, &asz_bad, &fl_bad) != -EINVAL) oku = 0;
            ls_surf_open_meta m_bad = m_ex; m_bad.width = 800u;
            if (ls_render_surf_open_ex(rU, sid, 0, tiled_need, 0u, &m_bad, &h_bad, &asz_bad, &fl_bad) != -EINVAL) oku = 0;

            uint64_t lu_off = 0, lu_sz = 0; uint8_t lu_tiled = 0;
            if (ls_render_lookup_shared_surf_ex(rU, sid, 0, &lu_off, &lu_sz, &lu_tiled) != 0 ||
                lu_tiled != 1u || lu_sz != asz_prod) oku = 0;

            /* 4. Tiled pageoff MUST run on Ring1 (RB_INDEX_GCE) with 112 B 2D detile + 188 B GL2 flush IDB */
            ls_render_diag du_pre; ls_render_get_diag(rU, &du_pre);
            uint64_t pf_f = 0, pf_foff = 0;
            uint64_t po_dst_base = 0x240000000ULL;
            uint64_t r0_foff = ls_render_get_fence_vram_off(rU);
            int prc = ls_render_pageoff_submit(rU, sid, 0, lin_bytes, fake_blit_pa, &po_dst_base, &pf_f, &pf_foff);
            ls_render_diag du_post; ls_render_get_diag(rU, &du_post);
            gce_sub_delta = (uint32_t)(du_post.gce_submits - du_pre.gce_submits);
            r0_sub_delta  = (uint32_t)(du_post.submits - du_pre.submits);
            po_tiled_cnt  = du_post.pageoffs_tiled;
            if (prc != 0 || pf_f == 0ULL || pf_foff == r0_foff) oku = 0;
            if (gce_sub_delta != 1u || r0_sub_delta != 0u || po_tiled_cnt != 1u) oku = 0;
            uint64_t po_src_pa = 0, po_dst_pa = 0;
            if (ls_render_walk_pt_owner(rU, 0x4C53424C4954ULL, 0x3000000000ULL + 4096ULL, &po_src_pa, NULL) != 0 ||
                po_src_pa != lu_off + 4096ULL) oku = 0;
            if (ls_render_walk_pt_owner(rU, 0x4C53424C4954ULL, 0x3008000000ULL + 4096ULL, &po_dst_pa, NULL) != 0 ||
                po_dst_pa != po_dst_base + 4096ULL) oku = 0;

            /* Verify Ring1 RB header has non-zero procid + GF_CMD_TYPE_GCE, and slot-0 IDB matches exact 112 B detile + 0xb7851004 */
            uint64_t gce_cmd_vram = pf_foff + 4096ULL;
            const uint32_t *idb = (const uint32_t *)(g_vram_base + gce_cmd_vram);
            if (idb[0] != 0xb0600000u || idb[3] != 0x18801806u ||
                idb[4] != (uint32_t)(0x3008000000ULL >> 8) || idb[5] != 0x01158340u || idb[9] != 0x00006600u ||
                idb[10] != 0x18803006u || idb[11] != (uint32_t)(0x3000000000ULL >> 8) ||
                idb[12] != 0x01400380u || idb[16] != 0x00006640u ||
                idb[23] != 0xb8820003u || idb[24] != 0x00000308u || idb[25] != 0x0000022au || idb[27] != 0xb0700000u) {
                oku = 0;
            }
            /* Immediately following 112 B (28 dwords) is 188 B ifence_wait(rb=1, enable_gl2=true) with 0xb7851004 at dword 28+7=35 */
            if (idb[35] != 0xb7851004u) oku = 0;

            /* Retire simulated Ring1 fence, then test 1.3.34 2560x38 sub-tile strip (64x64 sub-tile: asz=655360, dw[12]=0x00200a00) */
            *(volatile uint64_t *)(g_vram_base + pf_foff) = pf_f;
            memcpy(g_mmio_base + 0x10014, &du_post.ring1_tail_bytes, 4);
            {
                const uint32_t sid_s = 0x55AA2560u;
                ls_surf_open_meta ms = { LS_SURF_OPEN_IN_TILED, 2560u, 38u, 10240u, 4u, 0x0ccu };
                uint32_t hs = 0, fls = 0; uint64_t aszs = 0;
                ls_render_set_owner(rU, owProd);
                if (ls_render_surf_open_ex(rU, sid_s, 0, 655360ULL, 1u, &ms, &hs, &aszs, &fls) != 0 ||
                    aszs != 655360ULL || (fls & 3u) != 3u) oku = 0;
                uint64_t pf_f2 = 0, pf_foff2 = 0;
                int prc2 = ls_render_pageoff_submit(rU, sid_s, 0, 2560ULL * 4ULL * 38ULL, fake_blit_pa, &po_dst_base, &pf_f2, &pf_foff2);
                ls_render_diag du_s; ls_render_get_diag(rU, &du_s);
                /* Second GCE submit lands in slot 1 (+512 B inside gce_cmd_vram) */
                const uint32_t *idb2 = (const uint32_t *)(g_vram_base + pf_foff2 + 4096ULL + 512ULL);
                if (prc2 != 0 || du_s.pageoffs_tiled != 2u ||
                    idb2[5] != 0x00130a00u || idb2[12] != 0x00200a00u ||
                    idb2[24] != 0x000009ffu || idb2[25] != 0x00000025u) oku = 0;
                *(volatile uint64_t *)(g_vram_base + pf_foff2) = pf_f2;
                memcpy(g_mmio_base + 0x10014, &du_s.ring1_tail_bytes, 4);
                ls_render_surf_unpin(rU, sid_s, 0);
            }

            /* Verify surfshare_tiled=0 rollback toggle refuses new tiled opens */
            ls_render_set_surfshare_tiled(rU, 0);
            ls_render_set_owner(rU, owProd);
            if (ls_render_surf_open_ex(rU, sid + 1u, 0, tiled_need, 1u, &m_prod, &h_bad, &asz_bad, &fl_bad) != -ENOTSUP) oku = 0;

            ls_render_surf_unpin(rU, sid, 0);
            ls_render_release_owner(rU, owProd);
            ls_render_release_owner(rU, owCons);
            ls_render_diag du_end; ls_render_get_diag(rU, &du_end);
            if (du_end.shared_surf_count != 0u) oku = 0;
            ls_render_destroy(rU);
        }
        printf("  [CHECK U] 1.3.34 2D Tiled SurfShare V2 + Ring1 GCE macro/sub-tile detile pageoff (q=%u/%u gce=+%u r0=+%u tiled_po=%u): %s\n",
               prod_tiled_q, cons_tiled_q, gce_sub_delta, r0_sub_delta, po_tiled_cnt,
               oku ? "PASS" : "FAIL");
        if (!oku) fails++;
    }

    /* Check V (1.3.35): 2D Tiled SurfShare 32B row_pitch (dst_sub256) + exact VA-range PT cache invalidation callback */
    {
        ls_render_env envV = env;
        envV.vram_reserve_low = 32ULL << 20;
        envV.visual_vram_size = 256ULL << 20;
        envV.total_vram_size  = 1024ULL << 20;
        ls_render_dev *rV = ls_render_create(&envV);
        int okv = 1;
        uint32_t sub256_dw7 = 0u;
        test_v_inv_state vst;
        memset(&vst, 0, sizeof vst);
        uint64_t vgen_before = 0ULL, vgen_after_unrelated = 0ULL;
        if (!rV || ls_render_hw_init(rV) != 0) {
            okv = 0;
        } else {
            /* Part 1: 1008x512 BGRA8 row=4032 (4032 % 256 == 192, dst_sub256 = 6) opens tiled & emits exact GCE detile */
            const uint64_t owProd = 0x55133501ULL;
            const uint32_t sid32  = 0x7335u;
            ls_render_set_owner(rV, owProd);
            ls_surf_open_meta m32 = { LS_SURF_OPEN_IN_TILED, 1008u, 512u, 4032u, 4u, 0x0ccu };
            uint32_t h32 = 0, fl32 = 0; uint64_t asz32 = 0;
            if (ls_render_surf_open_ex(rV, sid32, 0, 2097152ULL, 1u, &m32, &h32, &asz32, &fl32) != 0 ||
                h32 == 0u || asz32 != 2097152ULL ||
                fl32 != (LS_SURF_OPEN_OUT_CREATED | LS_SURF_OPEN_OUT_TILED)) okv = 0;
            uint64_t po_f = 0, po_foff = 0, dst_pa = 0x250000000ULL;
            if (ls_render_pageoff_submit(rV, sid32, 0, 4032ULL * 512ULL, fake_blit_pa, &dst_pa, &po_f, &po_foff) != 0)
                okv = 0;
            const uint32_t *idb = (const uint32_t *)(g_vram_base + po_foff + 4096ULL);
            sub256_dw7 = idb[7];
            if (idb[5] != 0x010003f0u || idb[7] != 0x01003f40u || idb[12] != 0x01000400u ||
                idb[24] != 0x000003efu || idb[25] != 0x000001ffu) okv = 0;
            ls_render_diag dv_po; ls_render_get_diag(rV, &dv_po);
            *(volatile uint64_t *)(g_vram_base + po_foff) = po_f;
            memcpy(g_mmio_base + 0x10014, &dv_po.ring1_tail_bytes, 4);
            ls_render_surf_unpin(rV, sid32, 0);

            /* Non-32B row_pitch=4048 (% 32 == 16) MUST still be rejected with -EINVAL */
            ls_surf_open_meta m16 = { LS_SURF_OPEN_IN_TILED, 1004u, 512u, 4048u, 4u, 0x0ccu };
            uint32_t h16 = 0, fl16 = 0; uint64_t asz16 = 0;
            if (ls_render_surf_open_ex(rV, sid32 + 1u, 0, 2097152ULL, 1u, &m16, &h16, &asz16, &fl16) != -EINVAL) okv = 0;
            ls_render_release_owner(rV, owProd);

            /* Part 2: Exact VA-range invalidation callback (unrelated unmaps MUST NOT evict scanout ping-pong PT cache) */
            const uint64_t owA = 0x55133510ULL;
            const uint64_t owB = 0x55133520ULL;
            ls_render_set_va_inv_cb(rV, test_v_va_inv_cb, &vst);

            ls_render_set_owner(rV, owA);
            ls_gem_create_uapi cPing = { .sizeInByte = 262144, .align = 65536, .preferredDomain = 2 };
            ls_gem_create_uapi cPong = { .sizeInByte = 262144, .align = 65536, .preferredDomain = 2 };
            ls_gem_map_gpuva_uapi mPing = { 0 }, mPong = { 0 };
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_CREATE, &cPing) != 0) okv = 0;
            mPing.buffer = cPing.buffer;
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_MAP_VA, &mPing) != 0) okv = 0;
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_CREATE, &cPong) != 0) okv = 0;
            mPong.buffer = cPong.buffer;
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_MAP_VA, &mPong) != 0) okv = 0;

            ls_render_set_owner(rV, owB);
            ls_gem_create_uapi cB = { .sizeInByte = 131072, .align = 65536, .preferredDomain = 2 };
            ls_gem_map_gpuva_uapi mB = { 0 };
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_CREATE, &cB) != 0) okv = 0;
            mB.buffer = cB.buffer;
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_MAP_VA, &mB) != 0) okv = 0;

            vst.slots[0] = (test_v_pt_slot){ owA, mPing.gpu_va, 250000ULL, 1 };
            vst.slots[1] = (test_v_pt_slot){ owA, mPong.gpu_va, 250000ULL, 1 };
            vst.slots[2] = (test_v_pt_slot){ owB, mB.gpu_va,    128000ULL, 1 };
            vst.inv_hits = 0;

            /* Unmap/close 8 unrelated transient BOs (both 4K & 64K) in owA -> va_unmap_gen bumps, PT cache inv_hits == 0! */
            ls_render_set_owner(rV, owA);
            vgen_before = ls_render_owner_va_gen(rV, owA);
            for (int t = 0; t < 8; t++) {
                ls_gem_create_uapi ct = { .sizeInByte = (t & 1) ? 65536u : 4096u, .align = 4096u, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi mt = { 0 };
                if (ls_render_gf_ioctl(rV, LS_GF_GEM_CREATE, &ct) != 0) okv = 0;
                mt.buffer = ct.buffer;
                if (ls_render_gf_ioctl(rV, LS_GF_GEM_MAP_VA, &mt) != 0) okv = 0;
                if (t & 1) {
                    ls_gem_free_gpuva_uapi ft = { .map_buffer = ct.buffer };
                    if (ls_render_gf_ioctl(rV, LS_GF_GEM_FREE_VA, &ft) != 0) okv = 0;
                }
                ls_render_gem_close(rV, ct.buffer);
            }
            vgen_after_unrelated = ls_render_owner_va_gen(rV, owA);
            if (vgen_after_unrelated < vgen_before + 8ULL) okv = 0;
            if (vst.inv_hits != 0u || !vst.slots[0].valid || !vst.slots[1].valid || !vst.slots[2].valid) okv = 0;

            /* FREE_VA on cPing MUST invalidate ONLY slot 0 (slot 1 & owB slot 2 remain valid) */
            ls_gem_free_gpuva_uapi fPing = { .map_buffer = cPing.buffer };
            if (ls_render_gf_ioctl(rV, LS_GF_GEM_FREE_VA, &fPing) != 0) okv = 0;
            if (vst.slots[0].valid || !vst.slots[1].valid || !vst.slots[2].valid || vst.inv_hits != 1u) okv = 0;

            /* GEM_CLOSE on cPong MUST invalidate ONLY slot 1 (owB slot 2 remains valid) */
            ls_render_gem_close(rV, cPong.buffer);
            if (vst.slots[1].valid || !vst.slots[2].valid || vst.inv_hits != 2u) okv = 0;

            /* Re-arm slot 0 for owA, then release_owner(owA) -> invalidates owA only, NOT owB */
            vst.slots[0].valid = 1;
            ls_render_release_owner(rV, owA);
            if (vst.slots[0].valid || !vst.slots[2].valid || vst.inv_hits != 3u) okv = 0;

            /* GPU recover MUST fire global wildcard invalidation -> clears owB slot 2 too */
            if (ls_render_recover_gpu(rV, 0) != 0) okv = 0;
            if (vst.slots[2].valid || vst.global_resets < 1u || vst.inv_hits != 4u) okv = 0;

            ls_render_release_owner(rV, owB);
            ls_render_destroy(rV);
        }
        printf("  [CHECK V] 1.3.35 32B Tiled SurfShare (dw7=0x%08x) + exact VA-range PT invalidation (vgen=%llu->%llu inv=%u cb=%u): %s\n",
               sub256_dw7, (unsigned long long)vgen_before, (unsigned long long)vgen_after_unrelated,
               vst.inv_hits, vst.cb_calls, okv ? "PASS" : "FAIL");
        if (!okv) fails++;
    }

    /* [CHECK W] 1.3.37 VPU lock-split hw_pid_vpu_pins eviction protection:
     * Pinning a VPU owner's hw procid MUST prevent Ring0/other-VM LRU eviction across >13 VMs
     * even when hw_pid_fence==0, and unpinning MUST immediately restore normal LRU eviction. */
    {
        int okw = 1;
        int pin_dec = 0, pin_enc = 0;
        uint32_t l0_dec = 0, l0_enc = 0;
        ls_render_dev *rW = ls_render_create(&env);
        if (!rW || ls_render_hw_init(rW) != 0) {
            okw = 0;
        } else {
            const uint64_t owDec = 0x56505501ULL;
            const uint64_t owEnc = 0x56505502ULL;
            if (ls_render_vpu_pin_vm_mmu(rW, owDec, &pin_dec, &l0_dec) != 0 || pin_dec < 1 || pin_dec > 13 || l0_dec == 0u) okw = 0;
            if (ls_render_vpu_pin_vm_mmu(rW, owEnc, &pin_enc, &l0_enc) != 0 || pin_enc < 1 || pin_enc > 13 || pin_enc == pin_dec) okw = 0;
            /* Nested pin on same owner (refcount=2) */
            int pin_dec2 = 0; uint32_t l0_dec2 = 0;
            if (ls_render_vpu_pin_vm_mmu(rW, owDec, &pin_dec2, &l0_dec2) != 0 || pin_dec2 != pin_dec || l0_dec2 != l0_dec) okw = 0;

            /* Churn 20 distinct Ring0 owners through all 13 hw procid slots — pinned DEC/ENC procids MUST survive! */
            for (int k = 0; k < 20; k++) {
                uint64_t ow = 0x77000000ULL + (uint64_t)k;
                int pid = 0; uint32_t l0 = 0;
                if (ls_render_get_owner_vm_mmu(rW, ow, &pid, &l0) != 0 || pid < 1 || pid > 13) { okw = 0; break; }
                if (pid == pin_dec || pid == pin_enc) { okw = 0; break; }
            }
            if (ls_render_owner_procid(rW, owDec) != pin_dec) okw = 0;
            if (ls_render_owner_procid(rW, owEnc) != pin_enc) okw = 0;

            /* Unpin once on owDec (refcount 2 -> 1): MUST STILL be protected! */
            ls_render_vpu_unpin_procid(rW, pin_dec);
            for (int k = 20; k < 35; k++) {
                uint64_t ow = 0x77000000ULL + (uint64_t)k;
                int pid = 0; uint32_t l0 = 0;
                if (ls_render_get_owner_vm_mmu(rW, ow, &pid, &l0) != 0 || pid == pin_dec || pid == pin_enc) { okw = 0; break; }
            }
            if (ls_render_owner_procid(rW, owDec) != pin_dec) okw = 0;

            /* Final unpin on owDec (1 -> 0) and owEnc (1 -> 0): LRU eviction MUST now reclaim them cleanly */
            ls_render_vpu_unpin_procid(rW, pin_dec);
            ls_render_vpu_unpin_procid(rW, pin_enc);
            int evicted_dec = 0, evicted_enc = 0;
            for (int k = 35; k < 55; k++) {
                uint64_t ow = 0x77000000ULL + (uint64_t)k;
                int pid = 0; uint32_t l0 = 0;
                if (ls_render_get_owner_vm_mmu(rW, ow, &pid, &l0) != 0) { okw = 0; break; }
                if (pid == pin_dec) evicted_dec = 1;
                if (pid == pin_enc) evicted_enc = 1;
            }
            if (!evicted_dec || !evicted_enc) okw = 0;
            ls_render_destroy(rW);
        }
        printf("  [CHECK W] 1.3.37 VPU hw_pid_vpu_pins eviction protection (dec_pid=%d enc_pid=%d, 20-VM churn + refcount + unpin): %s\n",
               pin_dec, pin_enc, okw ? "PASS" : "FAIL");
        if (!okw) fails++;
    }

    /* CHECK X: 1.3.48 Ring1 GCE 2D Tiled shared VRAM -> BAR0 scanout detile blit */
    {
        int okx = 1;
        uint64_t gce_before = 0, gce_after = 0;
        ls_render_dev *rX = ls_render_create(&env);
        if (!rX || ls_render_hw_init(rX) != 0) {
            okx = 0;
        } else {
            ls_render_set_surfshare_tiled(rX, 1);
            ls_render_set_owner(rX, 0x57530001ULL);
            const uint32_t w = 256u, h = 256u, bpp = 4u, pitch = 256u * 4u;
            const uint64_t lin_bytes = (uint64_t)pitch * (uint64_t)h;
            ls_surf_open_meta m = { LS_SURF_OPEN_IN_TILED, w, h, pitch, bpp, 0x0ccu };
            uint32_t hnd = 0u, out_fl = 0u;
            uint64_t act_sz = 0ULL;
            if (ls_render_surf_open_ex(rX, 0x4242u, 0u, lin_bytes, 1u, &m, &hnd, &act_sz, &out_fl) != 0 ||
                hnd == 0u || act_sz < lin_bytes) okx = 0;

            uint64_t sv_off = 0ULL, sv_sz = 0ULL;
            uint8_t sv_tiled = 0u;
            if (ls_render_lookup_shared_surf_ex(rX, 0x4242u, 0u, &sv_off, &sv_sz, &sv_tiled) != 0 || sv_tiled != 1u)
                okx = 0;

            /* Negative checks: mismatched bytes & out-of-bounds BAR0 offset must fail cleanly */
            uint64_t tf = 0ULL, foff = 0ULL;
            if (ls_render_blit_tiled_shared_submit(rX, 0x4242u, lin_bytes + 4096ULL, 0ULL, &tf, &foff) != -EINVAL) okx = 0;
            if (ls_render_blit_tiled_shared_submit(rX, 0x4242u, lin_bytes, env.vram_reserve_low, &tf, &foff) != -EINVAL) okx = 0;
            if (ls_render_blit_tiled_shared_submit(rX, 0x9999u, lin_bytes, 0ULL, &tf, &foff) != -ENOENT) okx = 0;

            /* Linear shared surf must be rejected by tiled blit helper */
            ls_surf_open_meta ml = { 0u, 0u, 0u, 0u, 0u, 0u };
            uint32_t hnd_l = 0u, fl_l = 0u;
            uint64_t sz_l = 0ULL;
            if (ls_render_surf_open_ex(rX, 0x4243u, 0u, lin_bytes, 1u, &ml, &hnd_l, &sz_l, &fl_l) != 0) okx = 0;
            if (ls_render_blit_tiled_shared_submit(rX, 0x4243u, lin_bytes, 0ULL, &tf, &foff) != -EINVAL) okx = 0;

            /* Positive check: valid 2D Tiled shared surf -> BAR0 scanout detile */
            ls_render_diag dx0, dx1;
            ls_render_get_diag(rX, &dx0);
            gce_before = dx0.gce_submits;
            if (ls_render_blit_tiled_shared_submit(rX, 0x4242u, lin_bytes, 0x100000ULL, &tf, &foff) != 0 ||
                tf == 0ULL || foff == 0ULL) okx = 0;
            ls_render_get_diag(rX, &dx1);
            gce_after = dx1.gce_submits;
            if (gce_after != gce_before + 1ULL) okx = 0;

            ls_render_destroy(rX);
        }
        printf("  [CHECK X] 1.3.48 Ring1 GCE 2D Tiled shared VRAM -> BAR0 scanout detile (gce_submits %llu->%llu): %s\n",
               (unsigned long long)gce_before, (unsigned long long)gce_after, okx ? "PASS" : "FAIL");
        if (!okx) fails++;
    }

    /* CHECK Y: 1.3.49 Lock-free tiled scanout detile (never stalls on unrelated app Ring0 fence)
     *          + WindowServer-active Ring0 contention cap (ws_app_cap=1 with hw_limit=4) */
    {
        int oky = 1;
        uint32_t y_eagain_r0 = 0u, y_eagain_gce = 0u, y_ws_cap_hit = 0u, y_idle_2ok = 0u;
        ls_render_env envY = env;
        envY.now_ns_fn = test_y_now_ns;
        envY.udelay_fn = NULL;
        g_y_now_ns = 1000000000ULL;
        ls_render_dev *rY = ls_render_create(&envY);
        if (!rY || ls_render_hw_init(rY) != 0) {
            oky = 0;
        } else {
            ls_render_set_surfshare_tiled(rY, 1);
            ls_render_set_sched_config(rY, 1, 4);
            ls_render_set_sched_ws_app_cap(rY, 1);

            const uint64_t owWS   = 0x57531349ULL;
            const uint64_t owGame = 0x67611349ULL;
            uint64_t vaWS = 0ULL, vaGame = 0ULL;

            ls_render_set_owner_proc(rY, owWS, 177, "WindowServer");
            {
                ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi gm = { 0 };
                if (ls_render_gf_ioctl(rY, LS_GF_GEM_CREATE, &gc) != 0) oky = 0;
                gm.buffer = gc.buffer;
                if (ls_render_gf_ioctl(rY, LS_GF_GEM_MAP_VA, &gm) != 0) oky = 0;
                vaWS = gm.gpu_va;
            }
            ls_render_set_owner_proc(rY, owGame, 4949, "ChromeHelper");
            {
                ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi gm = { 0 };
                if (ls_render_gf_ioctl(rY, LS_GF_GEM_CREATE, &gc) != 0) oky = 0;
                gm.buffer = gc.buffer;
                if (ls_render_gf_ioctl(rY, LS_GF_GEM_MAP_VA, &gm) != 0) oky = 0;
                vaGame = gm.gpu_va;
            }

            /* Open 2D Tiled shared scanout surface owned by WindowServer */
            ls_render_set_owner(rY, owWS);
            const uint32_t w = 256u, h = 256u, bpp = 4u, pitch = 256u * 4u;
            const uint64_t lin_bytes = (uint64_t)pitch * (uint64_t)h;
            ls_surf_open_meta m = { LS_SURF_OPEN_IN_TILED, w, h, pitch, bpp, 0x0ccu };
            uint32_t hnd = 0u, out_fl = 0u;
            uint64_t act_sz = 0ULL;
            if (ls_render_surf_open_ex(rY, 0x4949u, 0u, lin_bytes, 1u, &m, &hnd, &act_sz, &out_fl) != 0) oky = 0;

            uint64_t r0_foff = ls_render_get_fence_vram_off(rY);
            volatile uint64_t *r0_f = (volatile uint64_t *)(g_vram_base + r0_foff);

            /* Part 1A: WindowServer submits Ring0 GFX -> SURF_DIRTY records fWS; while fWS unretired,
             * tiled scanout detile MUST return -EAGAIN pointing to Ring0 fWS (lock-free!). */
            ls_dma_info_uapi dmWS   = { .dma_gpu_va = vaWS,   .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_dma_info_uapi dmGame = { .dma_gpu_va = vaGame, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi csWS = { 0 }, csGame = { 0 };
            csWS.context = 1; csWS.dma_count = 1; csWS.dma_info = (uint64_t)(uintptr_t)&dmWS;
            csGame.context = 1; csGame.dma_count = 1; csGame.dma_info = (uint64_t)(uintptr_t)&dmGame;

            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csWS) != 0) oky = 0;
            ls_render_diag dy;
            ls_render_get_diag(rY, &dy);
            uint64_t fWS = dy.last_fence;
            memcpy(g_mmio_base + 0x10004, &dy.ring0_tail_bytes, 4);
            ls_render_surf_note_dirty(rY, 0x4949u, 0u, owWS);

            uint64_t tf = 0ULL, foff = 0ULL;
            int rc_wait_r0 = ls_render_blit_tiled_shared_submit(rY, 0x4949u, lin_bytes, 0x100000ULL, &tf, &foff);
            if (rc_wait_r0 == -EAGAIN &&
                ls_render_get_pending_wait_fence(rY) == fWS &&
                ls_render_get_pending_wait_fence_off(rY) == r0_foff) {
                y_eagain_r0 = 1u;
            } else {
                oky = 0;
            }

            /* Part 1B: Retire fWS, then submit UNRETIRED heavy game draw fGame on Ring0.
             * Tiled scanout blit MUST succeed IMMEDIATELY without blocking on fGame! */
            *r0_f = fWS;
            ls_render_set_owner(rY, owGame);
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) != 0) oky = 0;
            ls_render_get_diag(rY, &dy);
            uint64_t fGame = dy.last_fence;
            memcpy(g_mmio_base + 0x10004, &dy.ring0_tail_bytes, 4);
            if (fGame <= fWS || *r0_f >= fGame) oky = 0;

            ls_render_set_owner(rY, owWS);
            if (ls_render_blit_tiled_shared_submit(rY, 0x4949u, lin_bytes, 0x100000ULL, &tf, &foff) != 0 ||
                tf == 0ULL || foff == r0_foff) {
                oky = 0;
            }

            /* Part 1C: While Ring1 GCE fence tf is unretired, next tiled blit MUST return -EAGAIN
             * pointing to Ring1 GCE fence (foff != r0_foff), then succeed once Ring1 fence retires. */
            uint64_t tf2 = 0ULL, foff2 = 0ULL;
            int rc_wait_gce = ls_render_blit_tiled_shared_submit(rY, 0x4949u, lin_bytes, 0x100000ULL, &tf2, &foff2);
            if (rc_wait_gce == -EAGAIN &&
                ls_render_get_pending_wait_fence(rY) == tf &&
                ls_render_get_pending_wait_fence_off(rY) == foff) {
                y_eagain_gce = 1u;
            } else {
                oky = 0;
            }
            ls_render_get_diag(rY, &dy);
            *(volatile uint64_t *)(g_vram_base + foff) = tf;
            memcpy(g_mmio_base + 0x10014, &dy.ring1_tail_bytes, 4);
            if (ls_render_blit_tiled_shared_submit(rY, 0x4949u, lin_bytes, 0x100000ULL, &tf2, &foff2) != 0 ||
                tf2 != tf + 1ULL) {
                oky = 0;
            }
            ls_render_get_diag(rY, &dy);
            *(volatile uint64_t *)(g_vram_base + foff2) = tf2;
            memcpy(g_mmio_base + 0x10014, &dy.ring1_tail_bytes, 4);

            /* Part 2A: ws_app_cap=1 with hw_limit=4 while WindowServer active (t = 1.05s, within 250ms):
             * owGame already has 1 in-flight (fGame) -> 2nd submit MUST return -EAGAIN, while owWS bypasses! */
            g_y_now_ns = 1050000000ULL;
            ls_render_set_owner(rY, owGame);
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) == -EAGAIN &&
                ls_render_get_pending_wait_fence(rY) == fGame &&
                ls_render_get_pending_wait_fence_off(rY) == r0_foff) {
                y_ws_cap_hit = 1u;
            } else {
                oky = 0;
            }
            /* WindowServer bypasses while owGame is capped */
            ls_render_set_owner(rY, owWS);
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csWS) != 0) oky = 0;
            ls_render_get_diag(rY, &dy);
            *r0_f = dy.last_fence;
            memcpy(g_mmio_base + 0x10004, &dy.ring0_tail_bytes, 4);

            /* Part 2B: ws_app_cap=0 rollback while WindowServer active -> per_owner_cap returns to limit/2=2 */
            ls_render_set_sched_ws_app_cap(rY, 0);
            ls_render_set_owner(rY, owGame);
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) != 0) oky = 0;
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) != 0) oky = 0;
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) != -EAGAIN) oky = 0;
            ls_render_get_diag(rY, &dy);
            *r0_f = dy.last_fence;
            memcpy(g_mmio_base + 0x10004, &dy.ring0_tail_bytes, 4);

            /* Part 2C: Re-enable ws_app_cap=1, advance clock >250ms (WindowServer idle) -> owGame gets full hw_limit=4 */
            ls_render_set_sched_ws_app_cap(rY, 1);
            g_y_now_ns = 2000000000ULL;
            if (ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) == 0 &&
                ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) == 0 &&
                ls_render_gf_ioctl(rY, LS_GF_CS, &csGame) == 0) {
                y_idle_2ok = 1u;
            } else {
                oky = 0;
            }
            ls_render_get_diag(rY, &dy);
            *r0_f = dy.last_fence;
            memcpy(g_mmio_base + 0x10004, &dy.ring0_tail_bytes, 4);

            ls_render_destroy(rY);
        }
        printf("  [CHECK Y] 1.3.49 Lock-free tiled scanout detile + WS-active Ring0 cap (r0_eagain=%u gce_eagain=%u ws_cap=%u idle_unthrottled=%u): %s\n",
               y_eagain_r0, y_eagain_gce, y_ws_cap_hit, y_idle_2ok, oky ? "PASS" : "FAIL");
        if (!oky) fails++;
    }

    /* Check Z: 1.3.50 SysMem >=64K BO with align>=64K rounds up to 64 KiB (eliminates VC9000D L2 PF at +0x198200)
     * while small 4K-aligned SysMem BOs stay 4 KiB-sized without waste. */
    {
        int okz = 1;
        uint64_t owZ = 0x13500001ULL;
        ls_render_set_owner(g_rdev, owZ);

        /* 720p H.264 VC9000D reference frame geometry: sz=0x198000, align=0x10000, dom=3 (SysMem) */
        ls_gem_create_uapi c720; memset(&c720, 0, sizeof c720);
        c720.sizeInByte = 0x198000ULL; c720.align = 0x10000ULL; c720.preferredDomain = 3u;
        if (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &c720) != 0 || c720.buffer == 0) okz = 0;
        ls_gem_map_gpuva_uapi m720; memset(&m720, 0, sizeof m720);
        m720.buffer = c720.buffer; m720.map_size = c720.sizeInByte;
        if (okz && (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &m720) != 0 || m720.gpu_va == 0)) okz = 0;

        uint64_t pa = 0; uint32_t pte = 0;
        /* Start, requested tail, +0x198000, exact faulting +0x198200, and rounded end +0x19f000 must all walk */
        static const uint64_t must_ok[5] = { 0x0ULL, 0x197000ULL, 0x198000ULL, 0x198200ULL, 0x19f000ULL };
        for (int k = 0; okz && k < 5; k++) {
            pa = 0; pte = 0;
            if (ls_render_walk_pt_owner(g_rdev, owZ, m720.gpu_va + must_ok[k], &pa, &pte) != 0 ||
                (pte & 4u) == 0u) {
                okz = 0;
            }
        }
        /* Page immediately past 0x1a0000 must remain unmapped */
        if (okz && ls_render_walk_pt_owner(g_rdev, owZ, m720.gpu_va + 0x1a0000ULL, &pa, &pte) == 0) okz = 0;

        /* Small 4K SysMem BO (sz=0x4000, align=0x1000) must NOT be rounded up to 64 KiB */
        ls_gem_create_uapi c4k; memset(&c4k, 0, sizeof c4k);
        c4k.sizeInByte = 0x4000ULL; c4k.align = 0x1000ULL; c4k.preferredDomain = 3u;
        if (okz && (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_CREATE, &c4k) != 0 || c4k.buffer == 0)) okz = 0;
        ls_gem_map_gpuva_uapi m4k; memset(&m4k, 0, sizeof m4k);
        m4k.buffer = c4k.buffer; m4k.map_size = c4k.sizeInByte;
        if (okz && (ls_render_gf_ioctl(g_rdev, LS_GF_GEM_MAP_VA, &m4k) != 0 || m4k.gpu_va == 0)) okz = 0;
        if (okz && ls_render_walk_pt_owner(g_rdev, owZ, m4k.gpu_va + 0x3000ULL, &pa, &pte) != 0) okz = 0;
        if (okz && ls_render_walk_pt_owner(g_rdev, owZ, m4k.gpu_va + 0x4000ULL, &pa, &pte) == 0) okz = 0;

        ls_render_release_owner(g_rdev, owZ);
        printf("  [CHECK Z] 1.3.50 SysMem >=64K align>=64K 64KiB tail PTE coverage (720p +0x198200 mapped, 4K BO unbloated): %s\n",
               okz ? "PASS" : "FAIL");
        if (!okz) fails++;
    }

    /* CHECK AA: 1.3.51 Auto Dynamic MCU Boost hysteresis governor + ls_render_get_total_gpu_ns() */
    {
        int okaa = 1;
        ls_auto_boost_state ab;
        ls_auto_boost_reset(&ab);
        uint64_t t_ns = 1000000000ULL;
        uint64_t g_ns = 0ULL;

        /* 1. Initial seed tick -> 0; light desktop (10% util) for 10 ticks -> NEVER triggers boost */
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 0u) okaa = 0;
        for (int i = 0; i < 10; i++) {
            t_ns += 100000000ULL;
            g_ns +=  10000000ULL; /* 10% util */
            if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 0u) okaa = 0;
        }
        /* 2. Single 100 ms spike (80% util) followed by idle -> MUST NOT chatter */
        t_ns += 100000000ULL; g_ns += 80000000ULL;
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 1u) != 0 || ab.active != 0u) okaa = 0;
        t_ns += 100000000ULL; g_ns += 10000000ULL;
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 0u) okaa = 0;

        /* 3. Sustained >=50% util for 2 consecutive ticks (200 ms) -> MUST engage (+1) */
        t_ns += 100000000ULL; g_ns += 60000000ULL;
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 1u) != 0 || ab.active != 0u) okaa = 0;
        t_ns += 100000000ULL; g_ns += 60000000ULL;
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 1u) != 1 || ab.active != 1u) okaa = 0;

        /* 4. 24 idle ticks (<25% & !busy) MUST stay active; 1 brief busy tick resets idle counter */
        for (int i = 0; i < 24; i++) {
            t_ns += 100000000ULL; g_ns += 5000000ULL; /* 5% util */
            if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 1u) okaa = 0;
        }
        /* Brief dip recovery resets idle countdown */
        t_ns += 100000000ULL; g_ns += 30000000ULL; /* 30% util */
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 1u) okaa = 0;

        /* 5. Full 25 consecutive idle ticks (2.5 s) -> MUST release (-1) on tick 25 */
        for (int i = 0; i < 24; i++) {
            t_ns += 100000000ULL; g_ns += 5000000ULL;
            if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 1u) okaa = 0;
        }
        t_ns += 100000000ULL; g_ns += 5000000ULL;
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != -1 || ab.active != 0u) okaa = 0;

        /* 6. Huge wall-clock jump (S3 resume >2s) MUST NOT spuriously trigger */
        t_ns += 5000000000ULL; g_ns += 4000000000ULL;
        if (ls_auto_boost_step(&ab, g_ns, t_ns, 0u) != 0 || ab.active != 0u) okaa = 0;

        /* 7. Verify ls_render_get_total_gpu_ns() is non-zero & monotonic on g_rdev */
        uint64_t gtot = ls_render_get_total_gpu_ns(g_rdev);
        if (gtot == 0ULL && env.now_ns_fn != NULL) okaa = 0;

        printf("  [CHECK AA] 1.3.51 Auto dynamic MCU Boost hysteresis (200ms engage / 2.5s release / S3 jump guard, gpu_ns=%llu): %s\n",
               (unsigned long long)gtot, okaa ? "PASS" : "FAIL");
        if (!okaa) fails++;
    }

    /* CHECK AB: 1.3.53/1.3.54 Ring1 GCE inter-VM cold-BO eviction & on-submit swap-in (incl. CF-attached BOs) */
    {
        int okab = 1;
        g_ab_fail_sys_alloc = 0;
        g_ab_sys_live       = 0;
        sim_ab_now_ns_val   = 1000000000ULL;

        /* Tight 512 MiB total VRAM -> ~160 MiB High VRAM pool (after 256 MiB BAR0 + CF/gap) */
        ls_render_env envAB = env;
        envAB.vram_reserve_low = 32ULL << 20;
        envAB.visual_vram_size = 256ULL << 20;
        envAB.total_vram_size  = 512ULL << 20;
        envAB.now_ns_fn        = sim_ab_now_ns;
        envAB.udelay_fn        = NULL;
        envAB.sysmem_alloc_fn  = sim_ab_sys_alloc;
        envAB.sysmem_free_fn   = sim_ab_sys_free;
        envAB.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAB = ls_render_create(&envAB);
        if (!rAB || ls_render_hw_init(rAB) != 0) {
            okab = 0;
        } else {
            /* Set reserve=0 first so exact High VRAM capacity tests deterministically */
            ls_render_set_evict_config(rAB, 1, 0u);
            ls_render_set_huge_page(rAB, 1);

            const uint64_t owWS = 0x57531353ULL;
            const uint64_t owA  = 0x41411353ULL;
            const uint64_t owB  = 0x42421353ULL;

            /* 1. WindowServer creates its VM & allocates a 32 MiB High-VRAM BO (MUST NEVER be evicted!) */
            ls_render_set_owner_proc(rAB, owWS, 177, "WindowServer");
            uint32_t hWS = 0; uint64_t vaWS = 0;
            {
                ls_gem_create_uapi g = { .sizeInByte = 32ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi m = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g) != 0) okab = 0;
                hWS = g.buffer; m.buffer = hWS;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m) != 0) okab = 0;
                vaWS = m.gpu_va;
            }

            /* 2. Tiny DMA buffers in BAR0 so owA & owB create their VMs with proper proc names & can submit Ring0 CS */
            uint64_t dmaVaA = 0, dmaVaB = 0;
            ls_render_set_owner_proc(rAB, owA, 1001, "AppA_Cold");
            {
                ls_gem_create_uapi g = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi m = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g) != 0) okab = 0;
                m.buffer = g.buffer;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m) != 0) okab = 0;
                dmaVaA = m.gpu_va;
            }
            ls_render_set_owner_proc(rAB, owB, 1002, "AppB_Hot");
            {
                ls_gem_create_uapi g = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi m = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g) != 0) okab = 0;
                m.buffer = g.buffer;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m) != 0) okab = 0;
                dmaVaB = m.gpu_va;
            }

            /* 3. owA allocates two 48 MiB CF-deferred (0xFF, matching libvulkan_gf.so) 64K High-VRAM BOs
             *    + one 16 MiB shared_slot scanout BO (MUST remain exempt!) */
            ls_render_set_owner(rAB, owA);
            uint32_t hA1 = 0, hA2 = 0, hAShared = 0;
            uint64_t vaA1 = 0, vaA2 = 0, vaAShared = 0;
            uint32_t hA1_cell = 0xFFFFFFFFu;
            {
                ls_gem_create_uapi g1 = { .sizeInByte = 48ULL << 20, .align = 65536, .preferredDomain = 2, .compressFormat = 0xFFu };
                ls_gem_map_gpuva_uapi m1 = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g1) != 0) okab = 0;
                hA1 = g1.buffer; m1.buffer = hA1;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m1) != 0) okab = 0;
                vaA1 = m1.gpu_va;
                /* Record hA1's CF cell_index to confirm it stays pinned & unchanged across evict+restore */
                struct { uint32_t buffer, cellindex, should_map, pad; uint64_t umd_cpu_va; } gc = { hA1, 0, 0, 0, 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GET_CELLINDEX, &gc) != 0 || gc.cellindex == 0xFFFFFFFFu) okab = 0;
                hA1_cell = gc.cellindex;

                ls_gem_create_uapi g2 = { .sizeInByte = 48ULL << 20, .align = 65536, .preferredDomain = 2, .compressFormat = 0x20u };
                ls_gem_map_gpuva_uapi m2 = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g2) != 0) okab = 0;
                hA2 = g2.buffer; m2.buffer = hA2;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m2) != 0) okab = 0;
                vaA2 = m2.gpu_va;

                uint32_t fls = 0; uint64_t aszs = 0;
                if (ls_render_surf_open_ex(rAB, 0xAB54u, 0u, 16ULL << 20, 1u, NULL, &hAShared, &aszs, &fls) != 0 || hAShared == 0u) okab = 0;
                ls_gem_map_gpuva_uapi ms = { .buffer = hAShared };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &ms) != 0) okab = 0;
                vaAShared = ms.gpu_va;
            }
            uint64_t cf_f = 0ULL, r1_foff = 0ULL;
            ls_render_take_pending_cf_fence(rAB, &cf_f, &r1_foff);
            volatile uint64_t *r1_f = r1_foff ? (volatile uint64_t *)(g_vram_base + r1_foff) : NULL;
            /* Submit one Ring0 CS for owA and leave it IN-FLIGHT first (unretired fence!) */
            ls_dma_info_uapi dmA = { .dma_gpu_va = dmaVaA, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi csA = { .context = 1, .dma_count = 1, .dma_info = (uint64_t)(uintptr_t)&dmA };
            if (ls_render_gf_ioctl(rAB, LS_GF_CS, &csA) != 0) okab = 0;

            uint64_t r0_foff = ls_render_get_fence_vram_off(rAB);
            volatile uint64_t *r0_f = (volatile uint64_t *)(g_vram_base + r0_foff);
            ls_render_diag dab;
            ls_render_get_diag(rAB, &dab);
            memcpy(g_mmio_base + 0x10004, &dab.ring0_tail_bytes, 4);
            if (r1_f) *r1_f = dab.gce_last_fence;
            memcpy(g_mmio_base + 0x10014, &dab.ring1_tail_bytes, 4);

            /* 3. While owA is STILL IN-FLIGHT on Ring0, owB allocating 64 MiB MUST NOT evict owA (spills to SysMem) */
            sim_ab_now_ns_val = 2000000000ULL;
            ls_render_set_owner(rAB, owB);
            uint32_t hB_spill = 0;
            {
                ls_gem_create_uapi gb = { .sizeInByte = 64ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &gb) != 0) okab = 0;
                hB_spill = gb.buffer;
            }
            ls_render_get_diag(rAB, &dab);
            if (dab.evict_cnt != 0u) okab = 0;
            ls_render_gem_close(rAB, hB_spill);

            /* 4. Retire owA's Ring0 fence (owA is now cold & idle!), test atomic rollback on SysMem alloc failure */
            *r0_f = dab.last_fence;
            g_ab_fail_sys_alloc = 1;
            {
                ls_gem_create_uapi gb = { .sizeInByte = 64ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &gb) != 0) okab = 0;
                ls_render_gem_close(rAB, gb.buffer);
            }
            ls_render_get_diag(rAB, &dab);
            if (dab.evict_fails != 1u || dab.evict_cnt != 0u) okab = 0;
            /* Verify owA's BOs are still mapped & intact after failed eviction rollback */
            uint64_t pa = 0; uint32_t pte = 0;
            if (ls_render_walk_pt_owner(rAB, owA, vaA1, &pa, &pte) != 0) okab = 0;

            /* 5. Now allow eviction: owB requests 80 MiB High VRAM -> MUST evict owA's cold BO(s) via Ring1 GCE! */
            uint64_t gce_before = dab.gce_submits;
            uint32_t hB1 = 0; uint64_t vaB1 = 0;
            {
                ls_gem_create_uapi gb = { .sizeInByte = 80ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi mb = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &gb) != 0) okab = 0;
                hB1 = gb.buffer; mb.buffer = hB1;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &mb) != 0) okab = 0;
                vaB1 = mb.gpu_va;
            }
            ls_render_get_diag(rAB, &dab);
            uint32_t ev_after_b = dab.evict_cnt;
            uint64_t ev_bytes_b = dab.evict_active_bytes;
            int wA1_ev = ls_render_walk_pt_owner(rAB, owA, vaA1, &pa, &pte);
            int wA2_ev = ls_render_walk_pt_owner(rAB, owA, vaA2, &pa, &pte);
            /* Must have evicted at least 1 CF-attached BO (>=48 MiB, up to 2=96 MiB), submitted Ring1 GCE DMAs,
             * unmapped evicted BO(s), kept vaWS & shared_slot vaAShared mapped, preserved hA1's CF cell & dom=2,
             * and placed owB's 80 MiB BO directly in High VRAM (dom=2, non-sysmem PTE bit2==0)! */
            if (ev_after_b < 1u || ev_after_b > 2u || ev_bytes_b != (uint64_t)ev_after_b * (48ULL << 20)) {
                printf("    [AB step5a] ev_after_b=%u ev_bytes_b=%llu\n", ev_after_b, (unsigned long long)ev_bytes_b);
                okab = 0;
            }
            if (dab.gce_submits <= gce_before) { printf("    [AB step5b] gce=%llu <= %llu\n", (unsigned long long)dab.gce_submits, (unsigned long long)gce_before); okab = 0; }
            if (wA1_ev == 0) { printf("    [AB step5c] vaA1 still mapped!\n"); okab = 0; }
            if (ev_after_b == 2u && wA2_ev == 0) { printf("    [AB step5d] vaA2 still mapped!\n"); okab = 0; }
            if (ev_after_b == 1u && wA2_ev != 0) { printf("    [AB step5e] vaA2 unexpectedly unmapped!\n"); okab = 0; }
            if (ls_render_walk_pt_owner(rAB, owWS, vaWS, &pa, &pte) != 0) { printf("    [AB step5f] WS evicted!\n"); okab = 0; }
            if (ls_render_walk_pt_owner(rAB, owA, vaAShared, &pa, &pte) != 0) { printf("    [AB step5g] shared_slot evicted!\n"); okab = 0; }
            if (ls_render_walk_pt_owner(rAB, owB, vaB1, &pa, &pte) != 0 || (pte & 4u) != 0u) { printf("    [AB step5h] owB not in High VRAM pte=0x%x\n", pte); okab = 0; }
            {
                /* Verify QUERY_INFOS on evicted hA1 keeps dom==2 & pinned cf_cell_start (lisuan_gem.c:1313) */
                uint8_t qbuf[200]; memset(qbuf, 0, sizeof qbuf);
                struct { uint32_t handle, data_size; uint64_t data_ptr; } qi = { hA1, 200u, (uint64_t)(uintptr_t)qbuf };
                ls_render_set_owner(rAB, owA);
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_QUERY_INFOS, &qi) != 0) okab = 0;
                uint32_t qdom = 0, qcf = 0, qci = 0;
                memcpy(&qdom, qbuf + 0x18, 4); memcpy(&qcf, qbuf + 0x40, 4); memcpy(&qci, qbuf + 0x44, 4);
                if (qdom != 2u || qcf != 0xFFu || qci != hA1_cell) {
                    printf("    [AB step5i] QUERY_INFOS dom=%u cf=0x%x ci=%u (exp 2/0xff/%u)\n", qdom, qcf, qci, hA1_cell);
                    okab = 0;
                }
                ls_render_set_owner(rAB, owB);
            }

            /* Submit a Ring0 CS for owB and retire both Ring0 & Ring1 so owB is idle & Ring1 slots reset */
            ls_dma_info_uapi dmB = { .dma_gpu_va = dmaVaB, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi csB = { .context = 1, .dma_count = 1, .dma_info = (uint64_t)(uintptr_t)&dmB };
            if (ls_render_gf_ioctl(rAB, LS_GF_CS, &csB) != 0) okab = 0;
            ls_render_get_diag(rAB, &dab);
            *r0_f = dab.last_fence;
            memcpy(g_mmio_base + 0x10004, &dab.ring0_tail_bytes, 4);
            if (r1_f) *r1_f = dab.gce_last_fence;
            memcpy(g_mmio_base + 0x10014, &dab.ring1_tail_bytes, 4);

            /* Also verify owB's BO is protected while owB is VPU-pinned, then unpin */
            int vpu_pid = 0; uint32_t vpu_l0 = 0;
            if (ls_render_vpu_pin_vm_mmu(rAB, owB, &vpu_pid, &vpu_l0) != 0) okab = 0;
            ls_render_vpu_unpin_procid(rAB, vpu_pid);

            /* 6. owA wakes up and submits CS -> restores evicted BO(s) by evicting owB's 80 MiB BO! */
            sim_ab_now_ns_val = 3000000000ULL;
            uint64_t gce_pre_restore = dab.gce_submits;
            ls_render_set_owner(rAB, owA);
            if (ls_render_gf_ioctl(rAB, LS_GF_CS, &csA) != 0) { printf("    [AB step6a] csA failed!\n"); okab = 0; }
            ls_render_get_diag(rAB, &dab);
            *r0_f = dab.last_fence;
            memcpy(g_mmio_base + 0x10004, &dab.ring0_tail_bytes, 4);
            if (r1_f) *r1_f = dab.gce_last_fence;
            memcpy(g_mmio_base + 0x10014, &dab.ring1_tail_bytes, 4);
            if (dab.evict_restore_cnt != ev_after_b || dab.gce_submits <= gce_pre_restore) {
                printf("    [AB step6b] restore=%u exp=%u gce=%llu\n", dab.evict_restore_cnt, ev_after_b, (unsigned long long)dab.gce_submits);
                okab = 0;
            }
            if (ls_render_walk_pt_owner(rAB, owA, vaA1, &pa, &pte) != 0 || (pte & 4u) != 0u) { printf("    [AB step6c] vaA1 not restored\n"); okab = 0; }
            if (ls_render_walk_pt_owner(rAB, owA, vaA2, &pa, &pte) != 0 || (pte & 4u) != 0u) { printf("    [AB step6d] vaA2 not restored\n"); okab = 0; }
            if (ls_render_walk_pt_owner(rAB, owB, vaB1, &pa, &pte) == 0) { printf("    [AB step6e] owB not evicted on owA restore\n"); okab = 0; }
            if (dab.evict_active_bytes != (80ULL << 20)) { printf("    [AB step6f] active=%llu\n", (unsigned long long)dab.evict_active_bytes); okab = 0; }

            /* 7. Test 4K BO fallback when WindowServer pins all remaining High VRAM:
             *    - Uncompressed 4K BO (hA4k) promotes in-place to SysMem (PTE bit2==1)
             *    - CF-attached 4K BO (hA4kCF) MUST NOT promote to SysMem; restores to BAR0 VRAM (PTE bit2==0)! */
            ls_render_set_huge_page(rAB, 0);
            ls_render_set_owner(rAB, owA);
            uint32_t hA4k = 0, hA4kCF = 0; uint64_t vaA4k = 0, vaA4kCF = 0;
            {
                ls_gem_create_uapi g4 = { .sizeInByte = 4ULL << 20, .align = 4096, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi m4 = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g4) != 0) okab = 0;
                hA4k = g4.buffer; m4.buffer = hA4k;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m4) != 0) okab = 0;
                vaA4k = m4.gpu_va;

                ls_gem_create_uapi g4c = { .sizeInByte = 4ULL << 20, .align = 4096, .preferredDomain = 2, .compressFormat = 0xFFu };
                ls_gem_map_gpuva_uapi m4c = { 0 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &g4c) != 0) okab = 0;
                hA4kCF = g4c.buffer; m4c.buffer = hA4kCF;
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_MAP_VA, &m4c) != 0) okab = 0;
                vaA4kCF = m4c.gpu_va;
            }
            /* Release hA1/hA2/hAShared so only hA4k + hA4kCF remain on owA; release owB; let WindowServer fill all High VRAM! */
            ls_render_gem_close(rAB, hA1);
            ls_render_gem_close(rAB, hA2);
            ls_render_gem_close(rAB, hAShared);
            ls_render_surf_unpin(rAB, 0xAB54u, 0u);
            ls_render_release_owner(rAB, owB);
            ls_render_set_owner_proc(rAB, owWS, 177, "WindowServer");
            {
                ls_gem_create_uapi gws1 = { .sizeInByte = 128ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &gws1) != 0) okab = 0;
                ls_gem_create_uapi gws2 = { .sizeInByte = 64ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAB, LS_GF_GEM_CREATE, &gws2) != 0) okab = 0;
            }
            ls_render_get_diag(rAB, &dab);
            if (r1_f) *r1_f = dab.gce_last_fence;
            memcpy(g_mmio_base + 0x10014, &dab.ring1_tail_bytes, 4);
            /* Now owA wakes up while WindowServer holds ALL High VRAM:
             * hA4k -> SysMem PTE (bit2==1), hA4kCF -> BAR0 VRAM PTE (bit2==0)! */
            ls_render_set_owner(rAB, owA);
            if (ls_render_gf_ioctl(rAB, LS_GF_CS, &csA) != 0) { printf("    [AB step7a] 4K fallback csA failed\n"); okab = 0; }
            ls_render_get_diag(rAB, &dab);
            *r0_f = dab.last_fence;
            memcpy(g_mmio_base + 0x10004, &dab.ring0_tail_bytes, 4);
            if (ls_render_walk_pt_owner(rAB, owA, vaA4k, &pa, &pte) != 0 || (pte & 4u) == 0u) {
                printf("    [AB step7b] uncompressed 4K BO did not promote to SysMem PTE (pte=0x%x)\n", pte);
                okab = 0;
            }
            if (ls_render_walk_pt_owner(rAB, owA, vaA4kCF, &pa, &pte) != 0 || (pte & 4u) != 0u) {
                printf("    [AB step7c] CF 4K BO MUST restore to BAR0 VRAM, not SysMem (pte=0x%x)\n", pte);
                okab = 0;
            }

            /* 8. Test evict_enabled=0 & release all owners -> ZERO active VRAM, ZERO SysMem handle leaks! */
            ls_render_set_evict_config(rAB, 0, 256u);
            ls_render_release_owner(rAB, owA);
            ls_render_release_owner(rAB, owWS);
            ls_render_get_diag(rAB, &dab);
            if (dab.invis_vram_used_bytes != 0ULL || dab.evict_active_bytes != 0ULL || g_ab_sys_live != 0) {
                printf("    [AB step8] leak invis=%llu active=%llu sys_live=%d\n",
                       (unsigned long long)dab.invis_vram_used_bytes, (unsigned long long)dab.evict_active_bytes, g_ab_sys_live);
                okab = 0;
            }

            printf("  [CHECK AB] 1.3.54 Ring1 GCE inter-VM cold-BO eviction & swap-in + CF (evict=%u restore=%u fails=%u sys_live=%d): %s\n",
                   dab.evict_cnt, dab.evict_restore_cnt, dab.evict_fails, g_ab_sys_live, okab ? "PASS" : "FAIL");
            ls_render_destroy(rAB);
        }
        if (!okab) fails++;
    }

    /* CHECK AC: 1.3.55 64 MiB PT arena (16384 pages), O(1) L2 PT hash/freelist, and compact 4 KiB SysMem VA packing */
    {
        int okac = 1;
        g_ac_sys_live = 0;
        ls_render_env envAC = env;
        envAC.vram_reserve_low  = 128ULL << 20; /* Real 7G100 GOP reserve */
        envAC.visual_vram_size  = 256ULL << 20;
        envAC.total_vram_size   = 1024ULL << 20;
        envAC.sysmem_alloc_fn   = sim_ac_sys_alloc;
        envAC.sysmem_free_fn    = sim_ac_sys_free;
        envAC.sysmem_page_pa_fn = sim_ac_sys_page_pa;

        ls_render_dev *rAC = ls_render_create(&envAC);
        uint32_t l2_compact = 0u, l2_peak = 0u, arena_peak = 0u, l2_after_free = 0u, free_after_rel = 0u;
        if (!rAC || ls_render_hw_init(rAC) != 0) {
            okac = 0;
        } else {
            /* Part 1: Compact 4 KiB SysMem VA packing (2048 x 4 KiB = 8 MiB -> <= 3 L2 pages vs old 32 L2 pages),
             * while align=64K SysMem BOs and VRAM BOs preserve 64 KiB GPUVA alignment. */
            const uint64_t owPack = 0xAC135500ULL;
            ls_render_set_owner(rAC, owPack);
            ls_render_diag d0, dpack;
            ls_render_get_diag(rAC, &d0);
            uint32_t first_h = 0u, last_h = 0u;
            uint64_t first_va = 0ULL, second_va = 0ULL, last_va = 0ULL;
            for (int k = 0; k < 2048 && okac; k++) {
                ls_gem_create_uapi cg = { .sizeInByte = 4096ULL, .align = 4096ULL, .preferredDomain = 3u };
                ls_gem_map_gpuva_uapi mg = { 0 };
                if (ls_render_gf_ioctl(rAC, LS_GF_GEM_CREATE, &cg) != 0 || cg.buffer == 0) { okac = 0; break; }
                mg.buffer = cg.buffer; mg.map_size = 4096ULL;
                if (ls_render_gf_ioctl(rAC, LS_GF_GEM_MAP_VA, &mg) != 0 || mg.gpu_va == 0) { okac = 0; break; }
                if (k == 0) { first_h = cg.buffer; first_va = mg.gpu_va; }
                if (k == 1) { second_va = mg.gpu_va; }
                if (k == 2047) { last_h = cg.buffer; last_va = mg.gpu_va; }
            }
            ls_render_get_diag(rAC, &dpack);
            l2_compact = dpack.pt_l2_count - d0.pt_l2_count;
            if (okac && (second_va != first_va + 4096ULL || l2_compact > 3u)) {
                printf("    [AC part1] expected 4K packing (va0=0x%llx va1=0x%llx l2=%u)\n",
                       (unsigned long long)first_va, (unsigned long long)second_va, l2_compact);
                okac = 0;
            }
            /* Verify align=64K SysMem BO and VRAM BO keep 64 KiB VA alignment */
            if (okac) {
                ls_gem_create_uapi c64 = { .sizeInByte = 0x198000ULL, .align = 65536ULL, .preferredDomain = 3u };
                ls_gem_map_gpuva_uapi m64 = { 0 };
                if (ls_render_gf_ioctl(rAC, LS_GF_GEM_CREATE, &c64) != 0) okac = 0;
                m64.buffer = c64.buffer;
                if (okac && (ls_render_gf_ioctl(rAC, LS_GF_GEM_MAP_VA, &m64) != 0 || (m64.gpu_va & 0xFFFFULL) != 0ULL)) okac = 0;

                ls_gem_create_uapi cv = { .sizeInByte = 4096ULL, .align = 4096ULL, .preferredDomain = 2u };
                ls_gem_map_gpuva_uapi mv = { 0 };
                if (okac && ls_render_gf_ioctl(rAC, LS_GF_GEM_CREATE, &cv) != 0) okac = 0;
                mv.buffer = cv.buffer;
                if (okac && (ls_render_gf_ioctl(rAC, LS_GF_GEM_MAP_VA, &mv) != 0 || (mv.gpu_va & 0xFFFFULL) != 0ULL)) okac = 0;
            }
            /* Verify walk + FREE_VA reclaim works cleanly */
            if (okac) {
                uint64_t wpa = 0; uint32_t wpte = 0;
                if (ls_render_walk_pt_owner(rAC, owPack, first_va, &wpa, &wpte) != 0 ||
                    ls_render_walk_pt_owner(rAC, owPack, last_va, &wpa, &wpte) != 0) okac = 0;
                ls_gem_free_gpuva_uapi fu = { .map_buffer = first_h };
                if (ls_render_gf_ioctl(rAC, LS_GF_GEM_FREE_VA, &fu) != 0) okac = 0;
                if (ls_render_walk_pt_owner(rAC, owPack, first_va, &wpa, &wpte) == 0) okac = 0;
                if (ls_render_walk_pt_owner(rAC, owPack, last_va, &wpa, &wpte) != 0) okac = 0;
                (void)last_h;
            }
            ls_render_release_owner(rAC, owPack);

            /* Part 2: Exceed old 8,192 PT ceiling -> allocate >10,000 live L2 PT pages across 40 VMs,
             * verify PTE lookup, mid-run FREE_VA reclaim + hash reuse, and 100% zero-leak release. */
            const int kVms = 40;
            const int kBosPerVm = 16; /* 16 x 64 MiB = 1 GiB -> 256 L2 pages/VM; 40 x 256 = 10,240 L2 pages > 8,192! */
            uint32_t sample_h[40];
            uint64_t sample_va[40];
            memset(sample_h, 0, sizeof sample_h);
            memset(sample_va, 0, sizeof sample_va);
            for (int v = 0; v < kVms && okac; v++) {
                uint64_t ow = 0xAC135510ULL + (uint64_t)v;
                ls_render_set_owner(rAC, ow);
                for (int j = 0; j < kBosPerVm && okac; j++) {
                    ls_gem_create_uapi cg = { .sizeInByte = 64ULL << 20, .align = 4096ULL, .preferredDomain = 3u };
                    ls_gem_map_gpuva_uapi mg = { 0 };
                    if (ls_render_gf_ioctl(rAC, LS_GF_GEM_CREATE, &cg) != 0 || cg.buffer == 0) { okac = 0; break; }
                    mg.buffer = cg.buffer;
                    if (ls_render_gf_ioctl(rAC, LS_GF_GEM_MAP_VA, &mg) != 0 || mg.gpu_va == 0) { okac = 0; break; }
                    if (j == kBosPerVm - 1) { sample_h[v] = cg.buffer; sample_va[v] = mg.gpu_va; }
                }
            }
            ls_render_diag dp;
            ls_render_get_diag(rAC, &dp);
            l2_peak    = dp.pt_l2_count;
            arena_peak = dp.pt_arena_used_pages;
            if (okac && (l2_peak < 10000u || arena_peak <= 8192u || arena_peak > 16384u)) {
                printf("    [AC part2] peak l2=%u arena=%u (expected l2>=10000, 8192<arena<=16384)\n", l2_peak, arena_peak);
                okac = 0;
            }
            /* Walk last BO of every VM, unmap VM 0's last BO to trigger maybe_reclaim_l2 (16 L2 pages), then remap */
            for (int v = 0; v < kVms && okac; v++) {
                uint64_t ow = 0xAC135510ULL + (uint64_t)v;
                uint64_t wpa = 0; uint32_t wpte = 0;
                if (ls_render_walk_pt_owner(rAC, ow, sample_va[v] + (63ULL << 20), &wpa, &wpte) != 0 || (wpte & 4u) == 0u) {
                    printf("    [AC part2 walk] vm=%d failed\n", v);
                    okac = 0;
                }
            }
            if (okac) {
                ls_render_set_owner(rAC, 0xAC135510ULL);
                ls_gem_free_gpuva_uapi fu = { .map_buffer = sample_h[0] };
                if (ls_render_gf_ioctl(rAC, LS_GF_GEM_FREE_VA, &fu) != 0) okac = 0;
                ls_render_diag df;
                ls_render_get_diag(rAC, &df);
                l2_after_free = df.pt_l2_count;
                if (l2_after_free + 16u != l2_peak) {
                    printf("    [AC part2 reclaim] l2_after_free=%u expected %u\n", l2_after_free, l2_peak - 16u);
                    okac = 0;
                }
                ls_gem_map_gpuva_uapi mr = { .buffer = sample_h[0] };
                if (ls_render_gf_ioctl(rAC, LS_GF_GEM_MAP_VA, &mr) != 0) okac = 0;
                ls_render_get_diag(rAC, &df);
                if (df.pt_l2_count != l2_peak) okac = 0;
            }
            /* Release all 40 VMs -> verify 100% L0/L1/L2 pages returned to pt_free_pages & zero sysmem leaks */
            for (int v = 0; v < kVms; v++) {
                ls_render_release_owner(rAC, 0xAC135510ULL + (uint64_t)v);
            }
            ls_render_diag dend;
            ls_render_get_diag(rAC, &dend);
            free_after_rel = dend.pt_free_pages;
            if (okac && (dend.pt_l2_count != d0.pt_l2_count || dend.pt_l1_count != d0.pt_l1_count ||
                         dend.active_vms != d0.active_vms || dend.bo_count != d0.bo_count ||
                         g_ac_sys_live != 0 || free_after_rel < 10000u)) {
                printf("    [AC part2 release] l2=%u(exp %u) l1=%u(exp %u) vms=%u bos=%u sys=%d free=%u\n",
                       dend.pt_l2_count, d0.pt_l2_count, dend.pt_l1_count, d0.pt_l1_count,
                       dend.active_vms, dend.bo_count, g_ac_sys_live, free_after_rel);
                okac = 0;
            }
            ls_render_destroy(rAC);
        }
        printf("  [CHECK AC] 1.3.55 64MiB PT arena + O(1) L2 hash + 4K SysMem VA (pack_l2=%u peak_l2=%u arena=%u reclaim=%u free=%u): %s\n",
               l2_compact, l2_peak, arena_peak, l2_after_free, free_after_rel, okac ? "PASS" : "FAIL");
        if (!okac) fails++;
    }

    /* CHECK AD: 1.3.57 Orphan shared IOSurface stats + non-blocking ORPHAN_ONLY reclaim */
    {
        int okad = 1;
        ls_render_env envAD = env;
        envAD.vram_reserve_low  = 32ULL << 20;
        envAD.visual_vram_size  = 256ULL << 20;
        envAD.total_vram_size   = 512ULL << 20;
        envAD.now_ns_fn         = sim_ab_now_ns;
        envAD.udelay_fn         = NULL;
        envAD.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAD.sysmem_free_fn    = sim_ab_sys_free;
        envAD.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAD = ls_render_create(&envAD);
        uint32_t orphan_unpins_final = 0u;
        if (!rAD || ls_render_hw_init(rAD) != 0) {
            okad = 0;
        } else {
            const uint64_t owA = 0xAD135701ULL;
            const uint32_t sid = 0xAD57u;
            const uint64_t sz4 = 4ULL << 20;
            ls_render_set_owner_proc(rAD, owA, 2057, "SourcetreeSim");

            /* Tiny DMA buffer so owA can submit a Ring0 CS */
            uint64_t dmaVa = 0;
            {
                ls_gem_create_uapi gd = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi md = { 0 };
                if (ls_render_gf_ioctl(rAD, LS_GF_GEM_CREATE, &gd) != 0) okad = 0;
                md.buffer = gd.buffer;
                if (ls_render_gf_ioctl(rAD, LS_GF_GEM_MAP_VA, &md) != 0) okad = 0;
                dmaVa = md.gpu_va;
            }
            ls_dma_info_uapi dmAD = { .dma_gpu_va = dmaVa, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi csAD;
            memset(&csAD, 0, sizeof csAD);
            csAD.context = 1; csAD.dma_count = 1; csAD.dma_info = (uint64_t)(uintptr_t)&dmAD;
            volatile uint64_t *r0_f = (volatile uint64_t *)(g_vram_base + ls_render_get_fence_vram_off(rAD));

            /* 1. Open shared surface (kernel_pin=1 -> refcount=2): NOT orphan, ORPHAN_ONLY must return -EBUSY */
            uint32_t h1 = 0, outFl1 = 0;
            uint64_t act1 = 0, origOff = 0, origSz = 0;
            ls_surf_open_meta meta = { 0 };
            if (ls_render_surf_open_ex(rAD, sid, 0u, sz4, 1u, &meta, &h1, &act1, &outFl1) != 0 ||
                (outFl1 & LS_SURF_OPEN_OUT_CREATED) == 0u || act1 != sz4) okad = 0;
            if (ls_render_lookup_shared_surf(rAD, sid, 0u, &origOff, &origSz) != 0 || origSz != sz4) okad = 0;

            ls_render_diag da;
            ls_render_get_diag(rAD, &da);
            if (da.shared_surf_count != 1u || da.shared_surf_bytes != sz4 ||
                da.shared_surf_orphan_cnt != 0u || da.shared_surf_orphan_bytes != 0ULL) {
                printf("    [AD step1] cnt=%u bytes=%llu orph_cnt=%u orph_bytes=%llu\n",
                       da.shared_surf_count, (unsigned long long)da.shared_surf_bytes,
                       da.shared_surf_orphan_cnt, (unsigned long long)da.shared_surf_orphan_bytes);
                okad = 0;
            }
            if (ls_render_surf_unpin_ex(rAD, sid, 0u, LS_SURF_UNPIN_ORPHAN_ONLY) != -EBUSY) {
                printf("    [AD step1] ORPHAN_ONLY with active BO did not return -EBUSY!\n");
                okad = 0;
            }

            /* 2. Submit Ring0 CS (keep fence IN-FLIGHT), mark dirty, close BO (refcount=1 -> orphan) */
            if (ls_render_gf_ioctl(rAD, LS_GF_CS, &csAD) != 0) okad = 0;
            ls_render_surf_note_dirty(rAD, sid, 0u, owA);
            ls_render_gem_close(rAD, h1);
            ls_render_get_diag(rAD, &da);
            if (da.shared_surf_count != 1u || da.shared_surf_orphan_cnt != 1u ||
                da.shared_surf_orphan_bytes != sz4 || da.shared_surf_bytes != sz4) {
                printf("    [AD step2] cnt=%u orph_cnt=%u orph_bytes=%llu\n",
                       da.shared_surf_count, da.shared_surf_orphan_cnt, (unsigned long long)da.shared_surf_orphan_bytes);
                okad = 0;
            }
            /* While writer fence is in-flight, ORPHAN_ONLY MUST skip (-EBUSY) without stalling! */
            if (ls_render_surf_unpin_ex(rAD, sid, 0u, LS_SURF_UNPIN_ORPHAN_ONLY) != -EBUSY) {
                printf("    [AD step2] ORPHAN_ONLY with in-flight writer fence did not return -EBUSY!\n");
                okad = 0;
            }

            /* 3. Retire Ring0 fence -> ORPHAN_ONLY MUST succeed and free High VRAM immediately! */
            *r0_f = da.last_fence;
            memcpy(g_mmio_base + 0x10004, &da.ring0_tail_bytes, 4);
            if (ls_render_surf_unpin_ex(rAD, sid, 0u, LS_SURF_UNPIN_ORPHAN_ONLY) != 0) {
                printf("    [AD step3] ORPHAN_ONLY after fence retire failed!\n");
                okad = 0;
            }
            ls_render_get_diag(rAD, &da);
            orphan_unpins_final = da.shared_surf_orphan_unpins;
            if (da.shared_surf_count != 0u || da.shared_surf_bytes != 0ULL ||
                da.shared_surf_orphan_cnt != 0u || da.shared_surf_orphan_bytes != 0ULL ||
                da.shared_surf_orphan_unpins != 1u || da.invis_vram_used_bytes != 0ULL) {
                printf("    [AD step3] post-reclaim cnt=%u bytes=%llu orph_unpins=%u invis=%llu\n",
                       da.shared_surf_count, (unsigned long long)da.shared_surf_bytes,
                       da.shared_surf_orphan_unpins, (unsigned long long)da.invis_vram_used_bytes);
                okad = 0;
            }

            /* 4. Subsequent LsVkResource::free() forced unpin must return -ENOENT (no double-free) */
            if (ls_render_surf_unpin(rAD, sid, 0u) != -ENOENT) {
                printf("    [AD step4] duplicate forced unpin did not return -ENOENT!\n");
                okad = 0;
            }

            /* 5. Re-open same surface_id after reclaim -> MUST set LS_SURF_OPEN_OUT_CREATED! */
            uint32_t h2 = 0, outFl2 = 0;
            uint64_t act2 = 0;
            if (ls_render_surf_open_ex(rAD, sid, 0u, sz4, 1u, &meta, &h2, &act2, &outFl2) != 0 ||
                (outFl2 & LS_SURF_OPEN_OUT_CREATED) == 0u || act2 != sz4) {
                printf("    [AD step5] reopen after orphan reclaim did not set CREATED (fl=0x%x)\n", outFl2);
                okad = 0;
            }

            /* 6. Clean forced unpin teardown */
            ls_render_gem_close(rAD, h2);
            if (ls_render_surf_unpin(rAD, sid, 0u) != 0) okad = 0;
            ls_render_get_diag(rAD, &da);
            if (da.shared_surf_count != 0u || da.invis_vram_used_bytes != 0ULL) okad = 0;

            ls_render_release_owner(rAD, owA);
            ls_render_destroy(rAD);
        }
        printf("  [CHECK AD] 1.3.57 orphan shared_surf stats + non-blocking ORPHAN_ONLY reclaim (orphan_unpins=%u): %s\n",
               orphan_unpins_final, okad ? "PASS" : "FAIL");
        if (!okad) fails++;
    }

    /* CHECK AE: 1.3.58 Watermarked orphan reclaim (-EAGAIN below hi_mb, frees at/above hi_mb or min=0) */
    {
        int okae = 1;
        ls_render_env envAE = env;
        envAE.vram_reserve_low  = 32ULL << 20;
        envAE.visual_vram_size  = 256ULL << 20;
        envAE.total_vram_size   = 512ULL << 20;
        envAE.now_ns_fn         = sim_ab_now_ns;
        envAE.udelay_fn         = NULL;
        envAE.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAE.sysmem_free_fn    = sim_ab_sys_free;
        envAE.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAE = ls_render_create(&envAE);
        uint32_t unpins_ae = 0u;
        if (!rAE || ls_render_hw_init(rAE) != 0) {
            okae = 0;
        } else {
            const uint64_t ow = 0xAE135801ULL;
            const uint32_t sid1 = 0xAE01u, sid2 = 0xAE02u;
            const uint64_t sz4 = 4ULL << 20;
            ls_surf_open_meta meta = { 0 };
            ls_render_set_owner_proc(rAE, ow, 2058, "WatermarkSim");

            /* 1. Open sid1 (4 MiB), keep BO active -> even below 8 MiB watermark, active BO MUST return -EBUSY (not -EAGAIN) */
            uint32_t h1 = 0, fl1 = 0; uint64_t act1 = 0;
            if (ls_render_surf_open_ex(rAE, sid1, 0u, sz4, 1u, &meta, &h1, &act1, &fl1) != 0) okae = 0;
            if (ls_render_surf_unpin_opt(rAE, sid1, 0u, LS_SURF_UNPIN_ORPHAN_ONLY, 8ULL << 20) != -EBUSY) {
                printf("    [AE step1] active BO did not return -EBUSY!\n");
                okae = 0;
            }

            /* 2. Close BO -> sid1 becomes 4 MiB orphan. Watermark 8 MiB -> MUST return -EAGAIN and keep VRAM intact */
            ls_render_gem_close(rAE, h1);
            if (ls_render_surf_unpin_opt(rAE, sid1, 0u, LS_SURF_UNPIN_ORPHAN_ONLY, 8ULL << 20) != -EAGAIN) {
                printf("    [AE step2] orphan below 8MiB watermark did not return -EAGAIN!\n");
                okae = 0;
            }
            ls_render_diag dae;
            ls_render_get_diag(rAE, &dae);
            if (dae.shared_surf_count != 1u || dae.shared_surf_orphan_cnt != 1u ||
                dae.invis_vram_used_bytes != sz4 || dae.shared_surf_orphan_unpins != 0u) {
                printf("    [AE step2] VRAM changed under watermark! cnt=%u invis=%llu unpins=%u\n",
                       dae.shared_surf_count, (unsigned long long)dae.invis_vram_used_bytes, dae.shared_surf_orphan_unpins);
                okae = 0;
            }

            /* 3. Open sid2 (4 MiB) -> total High VRAM reaches 8 MiB (>= 8 MiB watermark).
             *    Now sid1 orphan reclaim with 8 MiB watermark MUST succeed and free 4 MiB! */
            uint32_t h2 = 0, fl2 = 0; uint64_t act2 = 0;
            if (ls_render_surf_open_ex(rAE, sid2, 0u, sz4, 1u, &meta, &h2, &act2, &fl2) != 0) okae = 0;
            if (ls_render_surf_unpin_opt(rAE, sid1, 0u, LS_SURF_UNPIN_ORPHAN_ONLY, 8ULL << 20) != 0) {
                printf("    [AE step3] orphan at 8MiB watermark did not reclaim!\n");
                okae = 0;
            }
            ls_render_get_diag(rAE, &dae);
            if (dae.shared_surf_count != 1u || dae.invis_vram_used_bytes != sz4 ||
                dae.shared_surf_orphan_unpins != 1u) {
                printf("    [AE step3] post-reclaim state wrong: cnt=%u invis=%llu unpins=%u\n",
                       dae.shared_surf_count, (unsigned long long)dae.invis_vram_used_bytes, dae.shared_surf_orphan_unpins);
                okae = 0;
            }

            /* 4. Close sid2 BO (now 4 MiB orphan < 8 MiB) -> 8 MiB returns -EAGAIN, min=0 immediately reclaims to 0! */
            ls_render_gem_close(rAE, h2);
            if (ls_render_surf_unpin_opt(rAE, sid2, 0u, LS_SURF_UNPIN_ORPHAN_ONLY, 8ULL << 20) != -EAGAIN) okae = 0;
            if (ls_render_surf_unpin_opt(rAE, sid2, 0u, LS_SURF_UNPIN_ORPHAN_ONLY, 0ULL) != 0) okae = 0;
            ls_render_get_diag(rAE, &dae);
            unpins_ae = dae.shared_surf_orphan_unpins;
            if (dae.shared_surf_count != 0u || dae.invis_vram_used_bytes != 0ULL || unpins_ae != 2u) okae = 0;

            ls_render_release_owner(rAE, ow);
            ls_render_destroy(rAE);
        }
        printf("  [CHECK AE] 1.3.58 watermarked orphan reclaim (below=-EAGAIN, at/above=0, unpins=%u): %s\n",
               unpins_ae, okae ? "PASS" : "FAIL");
        if (!okae) fails++;
    }

    /* CHECK AF: 1.3.59 O(1) ls_render_read_stat 37/37 exact parity with ls_render_get_diag */
    {
        int okaf = 1;
        int matched = 0;
        if (ls_render_read_stat(NULL, LS_STAT_RING_BUSY) != 0u) okaf = 0;

        ls_render_env envAF = env;
        envAF.vram_reserve_low  = 32ULL << 20;
        envAF.visual_vram_size  = 256ULL << 20;
        envAF.total_vram_size   = 512ULL << 20;
        envAF.now_ns_fn         = sim_ab_now_ns;
        envAF.udelay_fn         = NULL;
        envAF.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAF.sysmem_free_fn    = sim_ab_sys_free;
        envAF.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAF = ls_render_create(&envAF);
        if (!rAF || ls_render_hw_init(rAF) != 0) {
            okaf = 0;
        } else {
            const uint64_t ow1 = 0xAF135901ULL, ow2 = 0xAF135902ULL;
            ls_render_set_owner_proc(rAF, ow1, 2059, "StatFastA");

            /* Allocate BAR0 BO (dom=1) on ow1 + High 64K huge BO (dom=2) on ow2 + map VA to populate VMs/BOs/L2/64K */
            {
                ls_gem_create_uapi gBar = { .sizeInByte = 2ULL << 20, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi mBar = { 0 };
                if (ls_render_gf_ioctl(rAF, LS_GF_GEM_CREATE, &gBar) != 0) okaf = 0;
                mBar.buffer = gBar.buffer;
                if (ls_render_gf_ioctl(rAF, LS_GF_GEM_MAP_VA, &mBar) != 0) okaf = 0;

                ls_render_set_owner_proc(rAF, ow2, 2060, "StatFastB");
                ls_gem_create_uapi gHi = { .sizeInByte = 2ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi mHi = { 0 };
                if (ls_render_gf_ioctl(rAF, LS_GF_GEM_CREATE, &gHi) != 0) okaf = 0;
                mHi.buffer = gHi.buffer;
                if (ls_render_gf_ioctl(rAF, LS_GF_GEM_MAP_VA, &mHi) != 0) okaf = 0;
                ls_render_set_owner_proc(rAF, ow1, 2059, "StatFastA");
            }

            /* Open 3 shared surfaces: sid1 active, sid2 orphan, sid3 reclaimed orphan */
            ls_surf_open_meta meta = { 0 };
            uint32_t hs1 = 0, hs2 = 0, hs3 = 0, fl = 0;
            uint64_t as1 = 0, as2 = 0, as3 = 0;
            const uint64_t sz4 = 4ULL << 20;
            if (ls_render_surf_open_ex(rAF, 0xAF01u, 0u, sz4, 1u, &meta, &hs1, &as1, &fl) != 0) okaf = 0;
            if (ls_render_surf_open_ex(rAF, 0xAF02u, 0u, sz4, 1u, &meta, &hs2, &as2, &fl) != 0) okaf = 0;
            if (ls_render_surf_open_ex(rAF, 0xAF03u, 0u, sz4, 1u, &meta, &hs3, &as3, &fl) != 0) okaf = 0;
            ls_render_gem_close(rAF, hs2);
            ls_render_gem_close(rAF, hs3);
            if (ls_render_surf_unpin_opt(rAF, 0xAF03u, 0u, LS_SURF_UNPIN_ORPHAN_ONLY, 0ULL) != 0) okaf = 0;

            uint32_t so = 0;
            if (ls_render_syncobj_create(rAF, 0u, &so) != 0) okaf = 0;

            ls_render_diag daf;
            ls_render_get_diag(rAF, &daf);
            const uint32_t expected[LS_STAT_MAX] = {
                [LS_STAT_BO_COUNT]          = daf.bo_count,
                [LS_STAT_ACTIVE_VMS]        = daf.active_vms,
                [LS_STAT_PT_L2_COUNT]       = daf.pt_l2_count,
                [LS_STAT_PT_FREE_PAGES]     = daf.pt_free_pages,
                [LS_STAT_VRAM_USED_MB]      = (uint32_t)(daf.vram_used_bytes >> 20),
                [LS_STAT_INVIS_USED_MB]     = (uint32_t)(daf.invis_vram_used_bytes >> 20),
                [LS_STAT_INVIS_NSPANS]      = daf.invis_nspans,
                [7]                         = 0u,
                [LS_STAT_RING_BUSY]         = ls_render_is_busy(rAF),
                [LS_STAT_SUBMITS]           = (uint32_t)daf.submits,
                [LS_STAT_SHARED_SURFS]      = daf.shared_surf_count,
                [LS_STAT_RING_WAITS]        = daf.ring_wait_hits,
                [LS_STAT_KCMD_WAITS]        = daf.kcmd_wait_hits,
                [LS_STAT_PROCID_WAITS]      = daf.procid_wait_hits,
                [LS_STAT_SYNCOBJS]          = daf.syncobj_count,
                [LS_STAT_SCHED_THROTTLES]   = daf.sched_throttles,
                [LS_STAT_SCHED_WS_YIELDS]   = daf.sched_ws_yields,
                [LS_STAT_GCE_SUBMITS]       = (uint32_t)daf.gce_submits,
                [LS_STAT_CF_ALLOCS]         = daf.cf_allocs,
                [LS_STAT_CF_ACTIVE]         = daf.cf_active,
                [LS_STAT_CF_CELLS_USED]     = (uint32_t)daf.cf_cells_used,
                [LS_STAT_CF_CLEARS]         = daf.cf_clears,
                [LS_STAT_CF_FAILS]          = daf.cf_fails,
                [LS_STAT_PT_L2_64K]         = daf.pt_l2_64k_count,
                [LS_STAT_HUGE_BOS]          = daf.huge_bos,
                [LS_STAT_HUGE_ACTIVE]       = daf.huge_active,
                [LS_STAT_BANNED_VMS]        = daf.banned_vms_total,
                [LS_STAT_BANNED_REJECTS]    = daf.banned_cs_rejects,
                [LS_STAT_PAGEOFFS_TILED]    = daf.pageoffs_tiled,
                [LS_STAT_EVICT_CNT]         = daf.evict_cnt,
                [LS_STAT_EVICT_MB]          = (uint32_t)(daf.evict_bytes >> 20),
                [LS_STAT_EVICT_RESTORE_CNT] = daf.evict_restore_cnt,
                [LS_STAT_EVICT_ACTIVE_MB]   = (uint32_t)(daf.evict_active_bytes >> 20),
                [LS_STAT_EVICT_FAILS]       = daf.evict_fails,
                [LS_STAT_SHARED_SURF_MB]    = (uint32_t)(daf.shared_surf_bytes >> 20),
                [LS_STAT_SHARED_ORPHAN_CNT] = daf.shared_surf_orphan_cnt,
                [LS_STAT_SHARED_ORPHAN_MB]  = (uint32_t)(daf.shared_surf_orphan_bytes >> 20),
                [LS_STAT_ORPHAN_UNPINS]     = daf.shared_surf_orphan_unpins,
                [LS_STAT_SG_BOS]            = daf.sg_bos,
                [LS_STAT_SG_ACTIVE]         = daf.sg_active,
                [LS_STAT_SG_EXTENTS]        = daf.sg_extents,
                [LS_STAT_INVIS_MAX_FREE_MB] = (uint32_t)(daf.invis_max_free_bytes >> 20),
                [LS_STAT_EPOCH_STALES]      = daf.epoch_stales,
            };

            /* Sanity: ensure key non-zero fields actually exercised */
            if (daf.active_vms < 2u || daf.bo_count < 2u || daf.pt_l2_count == 0u ||
                daf.shared_surf_count != 2u || daf.shared_surf_orphan_cnt != 1u ||
                daf.shared_surf_orphan_unpins != 1u || daf.syncobj_count < 1u) {
                printf("    [AF sanity] state too sparse: vms=%u bos=%u l2=%u ss=%u orph=%u unp=%u so=%u\n",
                       daf.active_vms, daf.bo_count, daf.pt_l2_count, daf.shared_surf_count,
                       daf.shared_surf_orphan_cnt, daf.shared_surf_orphan_unpins, daf.syncobj_count);
                okaf = 0;
            }
            for (int sid = 0; sid < LS_STAT_MAX; sid++) {
                if (sid == 7) continue;
                uint32_t got = ls_render_read_stat(rAF, sid);
                if (got != expected[sid]) {
                    printf("    [AF mismatch] stat_id=%d got=%u expected=%u\n", sid, got, expected[sid]);
                    okaf = 0;
                } else {
                    matched++;
                }
            }
            if (ls_render_read_stat(rAF, 99) != 0u) okaf = 0;

            ls_render_release_owner(rAF, ow1);
            ls_render_release_owner(rAF, ow2);
            ls_render_destroy(rAF);
        }
        printf("  [CHECK AF] 1.3.59 O(1) ls_render_read_stat parity (%d/42 exact match vs get_diag): %s\n",
               matched, okaf ? "PASS" : "FAIL");
        if (!okaf) fails++;
    }

    /* CHECK AG: 1.3.61 ls_render_fault_offline_syncs (pci_alive=0 safe vs pci_alive=1 UINT64_MAX saturation + syncobj retire) */
    {
        int okag = 1;
        uint32_t sat0 = 99u, sat1 = 0u;
        ls_render_env envAG = env;
        envAG.vram_reserve_low  = 32ULL << 20;
        envAG.visual_vram_size  = 256ULL << 20;
        envAG.total_vram_size   = 512ULL << 20;
        envAG.now_ns_fn         = sim_ab_now_ns;
        envAG.udelay_fn         = NULL;

        ls_render_dev *rAG = ls_render_create(&envAG);
        if (!rAG || ls_render_hw_init(rAG) != 0) {
            okag = 0;
        } else {
            const uint64_t owAG = 0xA6136101ULL;
            ls_render_set_owner_proc(rAG, owAG, 2061, "WindowServer");

            /* Create 2 user-mapped sync BOs (one signaled to 7, one untouched at 0) */
            ls_sync_create_uapi sc1 = { .ring_buffer = 0 };
            ls_sync_create_uapi sc2 = { .ring_buffer = 0 };
            if (ls_render_gf_ioctl(rAG, LS_GF_SYNC_CREATE, &sc1) != 0) okag = 0;
            if (ls_render_gf_ioctl(rAG, LS_GF_SYNC_CREATE, &sc2) != 0) okag = 0;
            uint64_t off1 = 0, off2 = 0;
            if (ls_render_sync_vram_off(rAG, sc1.sync_object_handle, &off1) != 0) okag = 0;
            if (ls_render_sync_vram_off(rAG, sc2.sync_object_handle, &off2) != 0) okag = 0;
            volatile uint64_t *fv1 = (volatile uint64_t *)(envAG.vram_cpu_base + off1);
            volatile uint64_t *fv2 = (volatile uint64_t *)(envAG.vram_cpu_base + off2);
            *fv1 = 7ULL;
            *fv2 = 0ULL;

            /* Create a binary syncobj bound to an uncompleted Ring0 fence via LS_GF_CS */
            uint32_t soH = 0;
            if (ls_render_syncobj_create(rAG, 0u, &soH) != 0) okag = 0;
            ls_dma_info_uapi dmaAG;
            memset(&dmaAG, 0, sizeof dmaAG);
            dmaAG.dma_gpu_va       = 0x20000000ULL;
            dmaAG.dma_size_in_byte = 64u;
            ls_submit_cmd_uapi csAG;
            memset(&csAG, 0, sizeof csAG);
            csAG.dma_count                    = 1u;
            csAG.dma_info                     = (uint64_t)(uintptr_t)&dmaAG;
            csAG.signal_objects.syncobj_count = 1u;
            csAG.signal_objects.syncobj       = (uint64_t)(uintptr_t)&soH;
            if (ls_render_gf_ioctl(rAG, LS_GF_CS, &csAG) != 0) okag = 0;

            uint64_t wf = 0;
            uint32_t fs = 0;
            int evBefore = ls_render_syncobj_eval_wait(rAG, &soH, NULL, 1u,
                                                       LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs);
            if (evBefore != LS_SYNCOBJ_EVAL_WAIT_FENCE) okag = 0;

            /* 1) pci_alive=0 (PCIe link lost): retires syncobjs in RAM, MUST NOT touch BAR0 VRAM */
            sat0 = ls_render_fault_offline_syncs(rAG, 0);
            int evAfter0 = ls_render_syncobj_eval_wait(rAG, &soH, NULL, 1u,
                                                       LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &wf, &fs);
            if (sat0 != 0u || evAfter0 != LS_SYNCOBJ_EVAL_READY || *fv1 != 7ULL || *fv2 != 0ULL) {
                printf("    [AG pci=0] sat0=%u evAfter0=%d fv1=%llu fv2=%llu\n",
                       sat0, evAfter0, (unsigned long long)*fv1, (unsigned long long)*fv2);
                okag = 0;
            }

            /* 2) pci_alive=1 (reset_storm): saturates ALL active sync BOs in BAR0 VRAM to UINT64_MAX */
            sat1 = ls_render_fault_offline_syncs(rAG, 1);
            if (sat1 != 2u || *fv1 != UINT64_MAX || *fv2 != UINT64_MAX) {
                printf("    [AG pci=1] sat1=%u fv1=0x%llx fv2=0x%llx\n",
                       sat1, (unsigned long long)*fv1, (unsigned long long)*fv2);
                okag = 0;
            }

            ls_render_release_owner(rAG, owAG);
            ls_render_destroy(rAG);
        }
        printf("  [CHECK AG] 1.3.61 ls_render_fault_offline_syncs (pci0_sat=%u pci1_sat=%u UINT64_MAX): %s\n",
               sat0, sat1, okag ? "PASS" : "FAIL");
        if (!okag) fails++;
    }

    /* CHECK AH: BAR0 WindowServer 16 MiB dedicated reserve + 8 MiB sync bypass reserve */
    {
        int okah = 1;
        uint64_t app_used_mb = 0, app_spill_mb = 0, ws_used_mb = 0, ws_spill_mb = 0;
        int sync_ok = 0;
        ls_render_env envAH = env;
        envAH.vram_reserve_low  = 128ULL << 20;
        envAH.visual_vram_size  = 256ULL << 20; /* 64 MiB BAR0 user pool above [128..192 MiB) PT arena */
        envAH.total_vram_size   = 512ULL << 20;
        envAH.now_ns_fn         = sim_ab_now_ns;
        envAH.udelay_fn         = NULL;
        envAH.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAH.sysmem_free_fn    = sim_ab_sys_free;
        envAH.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAH = ls_render_create(&envAH);
        if (!rAH || ls_render_hw_init(rAH) != 0) {
            okah = 0;
        } else {
            const uint64_t owApp = 0xA8415050ULL;
            const uint64_t owWS  = 0xA8575300ULL;
            ls_render_diag dah;

            /* 1) Non-WS app fills BAR0 up to 40 MiB (= 64 MiB - 16 MiB WS - 8 MiB sync) */
            ls_render_set_owner_proc(rAH, owApp, 3001, "ControlCenter");
            for (int i = 0; i < 10; i++) {
                ls_gem_create_uapi ci;
                memset(&ci, 0, sizeof ci);
                ci.sizeInByte      = 4ULL << 20;
                ci.align           = 65536ULL;
                ci.preferredDomain = 1u; /* BAR0 visible VRAM */
                if (ls_render_gf_ioctl(rAH, LS_GF_GEM_CREATE, &ci) != 0 || ci.buffer == 0u) okah = 0;
            }
            ls_render_get_diag(rAH, &dah);
            app_used_mb = dah.vram_used_bytes >> 20;
            if (app_used_mb != 40ULL) okah = 0;

            /* 2) Next non-WS dom=1 BO MUST spill cleanly to SysMem (BAR0 stays at 40 MiB!) */
            {
                ls_gem_create_uapi ci;
                memset(&ci, 0, sizeof ci);
                ci.sizeInByte      = 4ULL << 20;
                ci.align           = 65536ULL;
                ci.preferredDomain = 1u;
                if (ls_render_gf_ioctl(rAH, LS_GF_GEM_CREATE, &ci) != 0 || ci.buffer == 0u) okah = 0;
            }
            ls_render_get_diag(rAH, &dah);
            app_spill_mb = dah.vram_used_bytes >> 20;
            if (app_spill_mb != 40ULL) okah = 0;

            /* 3) WindowServer allocates 16 MiB into its reserved [40..56 MiB] BAR0 headroom */
            ls_render_set_owner_proc(rAH, owWS, 188, "WindowServer");
            for (int i = 0; i < 4; i++) {
                ls_gem_create_uapi ci;
                memset(&ci, 0, sizeof ci);
                ci.sizeInByte      = 4ULL << 20;
                ci.align           = 65536ULL;
                ci.preferredDomain = 1u;
                if (ls_render_gf_ioctl(rAH, LS_GF_GEM_CREATE, &ci) != 0 || ci.buffer == 0u) okah = 0;
            }
            ls_render_get_diag(rAH, &dah);
            ws_used_mb = dah.vram_used_bytes >> 20;
            if (ws_used_mb != 56ULL) okah = 0;

            /* 4) WindowServer past 56 MiB spills to SysMem, protecting 8 MiB sync bypass reserve */
            {
                ls_gem_create_uapi ci;
                memset(&ci, 0, sizeof ci);
                ci.sizeInByte      = 4ULL << 20;
                ci.align           = 65536ULL;
                ci.preferredDomain = 1u;
                if (ls_render_gf_ioctl(rAH, LS_GF_GEM_CREATE, &ci) != 0 || ci.buffer == 0u) okah = 0;
            }
            ls_render_get_diag(rAH, &dah);
            ws_spill_mb = dah.vram_used_bytes >> 20;
            if (ws_spill_mb != 56ULL) okah = 0;

            /* 5) Sync BO (is_bypass=1) still succeeds in final [56..64 MiB] bypass reserve */
            ls_sync_create_uapi scAH = { .ring_buffer = 0 };
            if (ls_render_gf_ioctl(rAH, LS_GF_SYNC_CREATE, &scAH) == 0 && scAH.sync_object_handle != 0u) {
                sync_ok = 1;
            } else {
                okah = 0;
            }

            ls_render_release_owner(rAH, owApp);
            ls_render_release_owner(rAH, owWS);
            ls_render_destroy(rAH);
        }
        printf("  [CHECK AH] BAR0 WindowServer 16 MiB reserve (app=%llu->%lluM ws=%llu->%lluM sync=%d): %s\n",
               (unsigned long long)app_used_mb, (unsigned long long)app_spill_mb,
               (unsigned long long)ws_used_mb, (unsigned long long)ws_spill_mb,
               sync_ok, okah ? "PASS" : "FAIL");
        if (!okah) fails++;
    }

    /* CHECK AI: 1.3.62 Auto dynamic MCU Boost thermal guardrail (75 C ceiling, 7 C hysteresis -> 68 C resume) */
    {
        int okai = 1;
        ls_auto_boost_state ab;
        ls_auto_boost_reset(&ab);
        uint64_t t_ns = 2000000000ULL;
        uint64_t g_ns = 0ULL;

        /* 1. Seed + engage Boost under 80% load at 60 C */
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 60u, 75u) != 0 || ab.active != 0u) okai = 0;
        t_ns += 100000000ULL; g_ns += 80000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 60u, 75u) != 0 || ab.active != 0u) okai = 0;
        t_ns += 100000000ULL; g_ns += 80000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 65u, 75u) != 1 || ab.active != 1u || ab.therm_throttled != 0u) okai = 0;

        /* 2. At 74 C (below ceiling) -> stays active */
        t_ns += 100000000ULL; g_ns += 80000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 74u, 75u) != 0 || ab.active != 1u || ab.therm_throttled != 0u) okai = 0;

        /* 3. Hits 75 C ceiling -> immediate thermal release (-2) and latches therm_throttled=1 */
        t_ns += 100000000ULL; g_ns += 80000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 75u, 75u) != -2 || ab.active != 0u || ab.therm_throttled != 1u) okai = 0;

        /* 4. Hysteresis hold at 72 C and 69 C under 90% load -> MUST NOT re-engage */
        for (int i = 0; i < 4; i++) {
            t_ns += 100000000ULL; g_ns += 90000000ULL;
            uint32_t tc = (i < 2) ? 72u : 69u;
            if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, tc, 75u) != 0 || ab.active != 0u || ab.therm_throttled != 1u) okai = 0;
        }

        /* 5. Cools to 68 C (75 - 7) -> clears therm_throttled and re-engages after 2 busy ticks (+1) */
        t_ns += 100000000ULL; g_ns += 90000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 68u, 75u) != 0 || ab.therm_throttled != 0u || ab.active != 0u) okai = 0;
        t_ns += 100000000ULL; g_ns += 90000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 68u, 75u) != 1 || ab.active != 1u) okai = 0;

        /* 6. Ceiling disabled (max_temp_c=0) -> stays active even at 80 C */
        t_ns += 100000000ULL; g_ns += 90000000ULL;
        if (ls_auto_boost_step_therm(&ab, g_ns, t_ns, 1u, 80u, 0u) != 0 || ab.active != 1u || ab.therm_throttled != 0u) okai = 0;

        printf("  [CHECK AI] 1.3.62 Auto-Boost thermal guardrail (75C drop -2 / 69..74C hold / 68C resume / 0=off): %s\n",
               okai ? "PASS" : "FAIL");
        if (!okai) fails++;
    }

    /* CHECK AJ: 1.3.63 Scheme B (Top-Down/Bottom-Up Best-Fit) + Scheme C (64K Scatter-Gather High VRAM)
     *           + WindowServer Stage 5B SURF_PUBLISH Contiguity Guardrails + Fragmented Evict/Restore + Tiled SurfShare SG */
    {
        int okaj = 1;
        g_ab_fail_sys_alloc = 0;
        g_ab_sys_live       = 0;
        sim_ab_now_ns_val   = 4000000000ULL;

        /* 512 MiB total VRAM -> 160 MiB High VRAM pool [0x15000000 .. 0x1F000000) */
        ls_render_env envAJ = env;
        envAJ.vram_reserve_low  = 32ULL << 20;
        envAJ.visual_vram_size  = 256ULL << 20;
        envAJ.total_vram_size   = 512ULL << 20;
        envAJ.now_ns_fn         = sim_ab_now_ns;
        envAJ.udelay_fn         = NULL;
        envAJ.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAJ.sysmem_free_fn    = sim_ab_sys_free;
        envAJ.sysmem_page_pa_fn = sim_sys_page_pa;

        uint32_t aj_sg_ext = 0u, aj_res_ext = 0u, aj_ss_ext = 0u;
        int aj_ws_contig = 0;
        ls_render_dev *rAJ = ls_render_create(&envAJ);
        if (!rAJ || ls_render_hw_init(rAJ) != 0) {
            okaj = 0;
        } else {
            ls_render_set_evict_config(rAJ, 0, 0u); /* Disable eviction first to isolate allocator behavior */
            ls_render_set_huge_page(rAJ, 1);

            const uint64_t owWS   = 0x57531363ULL;
            const uint64_t owApp1 = 0xA1111363ULL;
            const uint64_t owApp2 = 0xA2221363ULL;
            uint64_t r0_foff = ls_render_get_fence_vram_off(rAJ);
            volatile uint64_t *r0_f = (volatile uint64_t *)(g_vram_base + r0_foff);
            volatile uint64_t *r1_f = NULL;
            ls_render_diag daj;
            ls_render_get_diag(rAJ, &daj);
            const uint64_t pool_total = daj.invis_max_free_bytes; /* 160 MiB */
            if (pool_total < (128ULL << 20) || daj.vram_bestfit_enabled != 1u || daj.vram_sg_enabled != 1u) {
                printf("    [AJ part0] unexpected init pool=%llu bf=%u sg=%u\n",
                       (unsigned long long)pool_total, daj.vram_bestfit_enabled, daj.vram_sg_enabled);
                okaj = 0;
            }

            /* ---- Part 1: Scheme B Dual-Ended (Bottom-Up <16M vs Top-Down >=16M/WS) + Best-Fit Hole Reuse ---- */
            ls_render_set_owner_proc(rAJ, owApp1, 3101, "Blender");
            uint32_t hSmall1 = 0, hPin1 = 0, hSmall2 = 0, hBigTop = 0;
            uint64_t paSmall1 = 0, paSmall2 = 0, paBigTop = 0;
            uint32_t pteTmp = 0;
            {
                /* 2 MiB + 1 MiB + 2 MiB small BOs -> Bottom-Up [base+0..2M), [base+2..3M), then free [base+0..2M) to leave an exact 2M hole! */
                ls_gem_create_uapi gs1 = { .sizeInByte = 2ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_create_uapi gp1 = { .sizeInByte = 1ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_create_uapi gbT = { .sizeInByte = 32ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gs1) != 0) okaj = 0;
                hSmall1 = gs1.buffer;
                ls_gem_map_gpuva_uapi ms1 = { .buffer = hSmall1 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &ms1) != 0 ||
                    ls_render_walk_pt_owner(rAJ, owApp1, ms1.gpu_va, &paSmall1, &pteTmp) != 0) okaj = 0;

                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gp1) != 0) okaj = 0;
                hPin1 = gp1.buffer;

                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gbT) != 0) okaj = 0;
                hBigTop = gbT.buffer;
                ls_gem_map_gpuva_uapi mbT = { .buffer = hBigTop };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &mbT) != 0 ||
                    ls_render_walk_pt_owner(rAJ, owApp1, mbT.gpu_va, &paBigTop, &pteTmp) != 0) okaj = 0;

                /* Verify Top-Down vs Bottom-Up separation: paBigTop MUST sit at top of High VRAM (> paSmall1 + 96 MiB) */
                if (paBigTop < paSmall1 + (96ULL << 20)) {
                    printf("    [AJ part1a] Top-Down separation failed: small=0x%llx big=0x%llx\n",
                           (unsigned long long)paSmall1, (unsigned long long)paBigTop);
                    okaj = 0;
                }

                /* Free hSmall1 -> creates a 2 MiB hole atpaSmall1 while >120 MiB middle hole remains intact.
                 * Allocating a new 2 MiB BO MUST reuse the exact 2 MiB hole (paSmall2 == paSmall1) via Best-Fit! */
                ls_render_gem_close(rAJ, hSmall1);
                ls_render_get_diag(rAJ, &daj);
                uint64_t max_free_before = daj.invis_max_free_bytes;
                ls_gem_create_uapi gs2 = { .sizeInByte = 2ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gs2) != 0) okaj = 0;
                hSmall2 = gs2.buffer;
                ls_gem_map_gpuva_uapi ms2 = { .buffer = hSmall2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &ms2) != 0 ||
                    ls_render_walk_pt_owner(rAJ, owApp1, ms2.gpu_va, &paSmall2, &pteTmp) != 0) okaj = 0;
                ls_render_get_diag(rAJ, &daj);
                if (paSmall2 != paSmall1 || daj.invis_max_free_bytes != max_free_before) {
                    printf("    [AJ part1b] Best-Fit failed: pa2=0x%llx exp=0x%llx max_free=%llu/%llu\n",
                           (unsigned long long)paSmall2, (unsigned long long)paSmall1,
                           (unsigned long long)daj.invis_max_free_bytes, (unsigned long long)max_free_before);
                    okaj = 0;
                }
                ls_render_gem_close(rAJ, hSmall2);
                ls_render_gem_close(rAJ, hPin1);
                ls_render_gem_close(rAJ, hBigTop);
            }

            /* ---- Part 2: Scheme C 64K Multi-Extent Scatter-Gather (64K Huge + 4K PT + DCC/CF + S3 Spans + MMAP Guard) ---- */
            /* Build 4 disjoint 16 MiB free holes separated by 3 x 32 MiB pinned divider BOs (16*4 + 32*3 = 160 MiB = exact pool!) */
            ls_render_set_vram_bestfit(rAJ, 0); /* temporarily First-Fit to lay out exact deterministic alternating stripes */
            uint32_t hHole[4] = {0}, hDiv[3] = {0};
            const uint64_t hole_sz = 16ULL << 20;
            const uint64_t div_sz  = (pool_total - 4ULL * hole_sz) / 3ULL; /* 32 MiB each on 160 MiB pool */
            ls_render_set_owner_proc(rAJ, owApp2, 3102, "DividerApp");
            for (int k = 0; k < 4; k++) {
                ls_gem_create_uapi gh = { .sizeInByte = hole_sz, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gh) != 0) okaj = 0;
                hHole[k] = gh.buffer;
                if (k < 3) {
                    ls_gem_create_uapi gd = { .sizeInByte = div_sz, .align = 65536, .preferredDomain = 2 };
                    if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gd) != 0) okaj = 0;
                    hDiv[k] = gd.buffer;
                }
            }
            for (int k = 0; k < 4; k++) ls_render_gem_close(rAJ, hHole[k]);
            ls_render_set_vram_bestfit(rAJ, 1);

            /* Confirm High VRAM now has 64 MiB total free across 4 spans, with invis_max_free_bytes == 16 MiB */
            ls_render_get_diag(rAJ, &daj);
            if (daj.invis_nspans < 4u || daj.invis_max_free_bytes > hole_sz) {
                printf("    [AJ part2a] fragmentation setup bad: spans=%u max_free=%llu\n",
                       daj.invis_nspans, (unsigned long long)daj.invis_max_free_bytes);
                okaj = 0;
            }

            /* With vram_sg=0, a 64 MiB High-VRAM BO CANNOT fit in High VRAM (>=256 MiB); must spill to BAR0 (<256 MiB) or SysMem */
            ls_render_set_owner(rAJ, owApp1);
            ls_render_set_vram_sg(rAJ, 0);
            {
                ls_gem_create_uapi g_nosg = { .sizeInByte = 64ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi m_nosg = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &g_nosg) != 0) okaj = 0;
                m_nosg.buffer = g_nosg.buffer;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &m_nosg) != 0) okaj = 0;
                uint64_t pa_nosg = 0; uint32_t pte_nosg = 0;
                if (ls_render_walk_pt_owner(rAJ, owApp1, m_nosg.gpu_va, &pa_nosg, &pte_nosg) != 0 ||
                    ((pte_nosg & 4u) == 0u && pa_nosg >= (256ULL << 20))) {
                    printf("    [AJ part2b] vram_sg=0 unexpectedly stayed in High VRAM (pa=0x%llx pte=0x%x)\n",
                           (unsigned long long)pa_nosg, pte_nosg);
                    okaj = 0;
                }
                ls_render_gem_close(rAJ, g_nosg.buffer);
            }

            /* With vram_sg=1, a 64 MiB compressed (0x20) 64K-huge-page BO stitches all 4 x 16 MiB High-VRAM holes! */
            ls_render_set_vram_sg(rAJ, 1);
            uint32_t hSG64 = 0;
            uint64_t vaSG64 = 0;
            {
                ls_gem_create_uapi g_sg = { .sizeInByte = 64ULL << 20, .align = 65536, .preferredDomain = 2, .compressFormat = 0x20u, .is_tiled = 1 };
                ls_gem_map_gpuva_uapi m_sg = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &g_sg) != 0) okaj = 0;
                hSG64 = g_sg.buffer;
                uint64_t cf_f = 0, cf_foff = 0;
                if (ls_render_take_pending_cf_fence(rAJ, &cf_f, &cf_foff) && cf_foff) {
                    r1_f = (volatile uint64_t *)(g_vram_base + cf_foff);
                    *r1_f = cf_f;
                }
                m_sg.buffer = hSG64;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &m_sg) != 0) okaj = 0;
                vaSG64 = m_sg.gpu_va;

                ls_render_get_diag(rAJ, &daj);
                memcpy(g_mmio_base + 0x10014, &daj.ring1_tail_bytes, 4);
                aj_sg_ext = daj.sg_extents;
                if (daj.sg_bos != 1u || daj.sg_active != 1u || daj.sg_extents != 4u) {
                    printf("    [AJ part2c] SG stats mismatch: bos=%u active=%u ext=%u\n",
                           daj.sg_bos, daj.sg_active, daj.sg_extents);
                    okaj = 0;
                }

                /* Walk all 1,024 x 64 KiB pages: verify every page is valid High VRAM (bit2==0), 4 discontinuities, strictly ascending */
                uint32_t transitions = 1u;
                uint64_t prev_pa = 0ULL;
                ls_s3_vram_span s3_sp[32];
                uint64_t s3_cf = 0, s3_inv = 0;
                uint32_t ns3 = ls_render_get_s3_invis_spans(rAJ, s3_sp, 32u, &s3_cf, &s3_inv);
                for (uint32_t p = 0; p < 1024u; p++) {
                    uint64_t pa = 0; uint32_t pte = 0;
                    if (ls_render_walk_pt_owner(rAJ, owApp1, vaSG64 + ((uint64_t)p << 16), &pa, &pte) != 0 ||
                        (pte & 4u) != 0u || pa < (256ULL << 20)) {
                        printf("    [AJ part2d] 64K walk fail at page %u pa=0x%llx pte=0x%x\n",
                               p, (unsigned long long)pa, pte);
                        okaj = 0;
                        break;
                    }
                    if (p > 0u) {
                        if (pa <= prev_pa) { okaj = 0; break; }
                        if (pa != prev_pa + 65536ULL) transitions++;
                    }
                    prev_pa = pa;
                    /* Verify S3 Phase 3 invis save spans cover every 64 KiB SG page */
                    int cov = 0;
                    for (uint32_t si = 0; si < ns3; si++) {
                        if (pa >= s3_sp[si].off && pa + 65536ULL <= s3_sp[si].off + s3_sp[si].size) { cov = 1; break; }
                    }
                    if (!cov) {
                        printf("    [AJ part2e] S3 invis span missed SG page %u pa=0x%llx\n", p, (unsigned long long)pa);
                        okaj = 0;
                        break;
                    }
                }
                if (transitions != 4u) {
                    printf("    [AJ part2f] expected 4 physical extents, got %u\n", transitions);
                    okaj = 0;
                }

                /* Multi-extent SG BO MUST reject linear CPU mmap lookup (-EINVAL) AND SURF_PUBLISH contiguity check (-EINVAL) */
                ls_gem_map_offset_uapi mo = { .buffer = hSG64 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_OFFSET, &mo) != 0) okaj = 0;
                uint64_t moff = 0, msz = 0; int msys = 0; void *msh = NULL;
                if (ls_render_lookup_mmap(rAJ, mo.offset, &moff, &msz, &msys, &msh) != -EINVAL) {
                    printf("    [AJ part2g] lookup_mmap did not reject SG BO!\n");
                    okaj = 0;
                }
                uint64_t pub_pa0 = 0ULL;
                if (ls_render_va_is_contiguous_vram(rAJ, owApp1, vaSG64, 64ULL << 20, &pub_pa0) == 0 ||
                    ls_render_va_is_contiguous_vram(rAJ, owApp1, vaSG64, 16ULL << 20, &pub_pa0) == 0) {
                    printf("    [AJ part2h] SURF_PUBLISH contiguity check failed to reject SG BO!\n");
                    okaj = 0;
                }
                ls_render_gem_close(rAJ, hSG64);
            }

            /* Also verify 4 KiB L2 PTE mode (huge_page_enabled=0) across 4 disjoint 16 MiB extents */
            ls_render_set_huge_page(rAJ, 0);
            {
                ls_gem_create_uapi g4k = { .sizeInByte = 48ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi m4k = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &g4k) != 0) okaj = 0;
                m4k.buffer = g4k.buffer;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &m4k) != 0) okaj = 0;
                uint32_t tr4 = 1u; uint64_t prev4 = 0ULL;
                for (uint32_t p = 0; p < (48u * 256u); p++) {
                    uint64_t pa = 0; uint32_t pte = 0;
                    if (ls_render_walk_pt_owner(rAJ, owApp1, m4k.gpu_va + ((uint64_t)p << 12), &pa, &pte) != 0 ||
                        (pte & 4u) != 0u) {
                        okaj = 0; break;
                    }
                    if (p > 0u && pa != prev4 + 4096ULL) tr4++;
                    prev4 = pa;
                }
                if (tr4 != 3u) { printf("    [AJ part2i] 4K SG expected 3 extents, got %u\n", tr4); okaj = 0; }
                ls_render_gem_close(rAJ, g4k.buffer);
            }
            ls_render_set_huge_page(rAJ, 1);

            /* ---- Part 3: Guardrail #1 — WindowServer (is_ws==1) NEVER fragments Stage 5B BOs; evicts cold divider to stay contiguous! ---- */
            ls_render_set_evict_config(rAJ, 1, 0u);
            ls_render_set_owner_proc(rAJ, owWS, 188, "WindowServer");
            {
                ls_render_get_diag(rAJ, &daj);
                uint32_t sg_bos_before_ws = daj.sg_bos;
                ls_gem_create_uapi gws = { .sizeInByte = 32ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi mws = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gws) != 0) okaj = 0;
                ls_render_get_diag(rAJ, &daj);
                /* Retire Ring1 eviction DMA fence */
                uint64_t r1_foff_ev = ls_render_get_pending_wait_fence_off(rAJ);
                (void)r1_foff_ev;
                for (uint64_t scan = 32ULL << 20; scan < 96ULL << 20; scan += 4096ULL) {
                    (void)scan;
                }
                mws.buffer = gws.buffer;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &mws) != 0) okaj = 0;
                ls_render_get_diag(rAJ, &daj);
                uint64_t ws_pa0 = 0ULL;
                if (daj.sg_bos == sg_bos_before_ws && daj.evict_cnt >= 1u &&
                    ls_render_va_is_contiguous_vram(rAJ, owWS, mws.gpu_va, 32ULL << 20, &ws_pa0) == 0 &&
                    ws_pa0 >= (256ULL << 20)) {
                    aj_ws_contig = 1;
                } else {
                    printf("    [AJ part3] WS contiguity guard failed: sg_bos=%u->%u evict=%u pa0=0x%llx\n",
                           sg_bos_before_ws, daj.sg_bos, daj.evict_cnt, (unsigned long long)ws_pa0);
                    okaj = 0;
                }
                ls_render_gem_close(rAJ, gws.buffer);
            }
            /* Clean up owApp2 so we have a fresh 160 MiB High VRAM pool for Parts 4 & 5 */
            ls_render_release_owner(rAJ, owApp2);
            ls_render_get_diag(rAJ, &daj);
            memcpy(g_mmio_base + 0x10014, &daj.ring1_tail_bytes, 4);

            /* ---- Part 4: Multi-Extent SG Eviction -> Fragmented 3-Extent SG Swap-In Restore (Blender 4K Viewport Scenario) ---- */
            ls_render_set_evict_config(rAJ, 0, 0u);
            ls_render_set_vram_bestfit(rAJ, 0);
            ls_render_set_owner_proc(rAJ, owApp2, 3102, "DividerApp");
            for (int k = 0; k < 3; k++) {
                ls_gem_create_uapi gh = { .sizeInByte = 16ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_create_uapi gd = { .sizeInByte = 32ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gh) != 0) okaj = 0;
                hHole[k] = gh.buffer;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gd) != 0) okaj = 0;
                hDiv[k] = gd.buffer;
            }
            {
                /* Fill remaining 16 MiB tail with a 4th pinned block so ONLY 3 x 16 MiB = 48 MiB holes exist! */
                ls_gem_create_uapi gtail = { .sizeInByte = 16ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gtail) != 0) okaj = 0;
                hHole[3] = gtail.buffer;
            }
            for (int k = 0; k < 3; k++) ls_render_gem_close(rAJ, hHole[k]);
            ls_render_set_vram_bestfit(rAJ, 1);

            /* owApp1 allocates a 48 MiB 3-extent SG BO + a 4K BAR0 DMA BO, submits Ring0 CS, retires */
            ls_render_set_owner(rAJ, owApp1);
            uint32_t hEvSG = 0, hDma1 = 0;
            uint64_t vaEvSG = 0, vaDma1 = 0;
            {
                ls_gem_create_uapi gdma = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi mdma = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gdma) != 0) okaj = 0;
                hDma1 = gdma.buffer; mdma.buffer = hDma1;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &mdma) != 0) okaj = 0;
                vaDma1 = mdma.gpu_va;

                ls_gem_create_uapi gev = { .sizeInByte = 48ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_map_gpuva_uapi mev = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gev) != 0) okaj = 0;
                hEvSG = gev.buffer; mev.buffer = hEvSG;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &mev) != 0) okaj = 0;
                vaEvSG = mev.gpu_va;
            }
            sim_ab_now_ns_val = 5000000000ULL;
            ls_dma_info_uapi dm1 = { .dma_gpu_va = vaDma1, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi cs1 = { .context = 1, .dma_count = 1, .dma_info = (uint64_t)(uintptr_t)&dm1 };
            if (ls_render_gf_ioctl(rAJ, LS_GF_CS, &cs1) != 0) okaj = 0;
            ls_render_get_diag(rAJ, &daj);
            *r0_f = daj.last_fence;
            memcpy(g_mmio_base + 0x10004, &daj.ring0_tail_bytes, 4);

            /* Mark owApp2 active/in-flight so owApp2's dividers are non-evictable while owWS evicts owApp1's 3-extent hEvSG! */
            ls_render_set_owner(rAJ, owApp2);
            uint32_t hDma2 = 0;
            {
                ls_gem_create_uapi gdma2 = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi mdma2 = { 0 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gdma2) != 0) okaj = 0;
                hDma2 = gdma2.buffer; mdma2.buffer = hDma2;
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &mdma2) != 0) okaj = 0;
                sim_ab_now_ns_val = 6000000000ULL;
                ls_dma_info_uapi dm2 = { .dma_gpu_va = mdma2.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
                ls_submit_cmd_uapi cs2 = { .context = 1, .dma_count = 1, .dma_info = (uint64_t)(uintptr_t)&dm2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_CS, &cs2) != 0) okaj = 0;
                /* Leave cs2 IN-FLIGHT so owApp2 cannot be evicted! */
            }

            /* Enable eviction: owWS allocates 16 MiB -> evicts owApp1's 48 MiB 3-extent SG BO cleanly! */
            ls_render_set_evict_config(rAJ, 1, 0u);
            ls_render_set_owner_proc(rAJ, owWS, 188, "WindowServer");
            uint32_t hWsTmp = 0;
            {
                ls_gem_create_uapi gwt = { .sizeInByte = 16ULL << 20, .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gwt) != 0) okaj = 0;
                hWsTmp = gwt.buffer;
            }
            ls_render_get_diag(rAJ, &daj);
            memcpy(g_mmio_base + 0x10014, &daj.ring1_tail_bytes, 4);
            if (daj.sg_active != 0u || daj.evict_active_bytes != (48ULL << 20)) {
                printf("    [AJ part4a] SG eviction failed: sg_active=%u evict_active=%llu\n",
                       daj.sg_active, (unsigned long long)daj.evict_active_bytes);
                okaj = 0;
            }
            /* Release hWsTmp -> restores the 3 x 16 MiB fragmented holes (max_free == 16 MiB, owApp2 still in-flight!).
             * Now owApp1 submits CS -> MUST swap-in restore its 48 MiB BO back into the 3 x 16 MiB fragmented holes via SG! */
            ls_render_gem_close(rAJ, hWsTmp);
            /* Retire Ring0 so wait_ring0_fence won't block, then re-keep owApp2 non-evictable via VPU pin! */
            *r0_f = daj.last_fence;
            memcpy(g_mmio_base + 0x10004, &daj.ring0_tail_bytes, 4);
            int vpu_p2 = 0; uint32_t vpu_l2 = 0;
            if (ls_render_vpu_pin_vm_mmu(rAJ, owApp2, &vpu_p2, &vpu_l2) != 0) okaj = 0;

            ls_render_set_owner(rAJ, owApp1);
            if (ls_render_gf_ioctl(rAJ, LS_GF_CS, &cs1) != 0) {
                printf("    [AJ part4b] fragmented SG swap-in restore CS failed!\n");
                okaj = 0;
            }
            ls_render_vpu_unpin_procid(rAJ, vpu_p2);
            ls_render_get_diag(rAJ, &daj);
            *r0_f = daj.last_fence;
            if (r1_f) *r1_f = daj.gce_last_fence;
            memcpy(g_mmio_base + 0x10004, &daj.ring0_tail_bytes, 4);
            memcpy(g_mmio_base + 0x10014, &daj.ring1_tail_bytes, 4);
            aj_res_ext = daj.sg_extents;
            if (daj.evict_active_bytes != 0ULL || daj.sg_active != 1u || daj.sg_extents != 3u) {
                printf("    [AJ part4c] post-restore SG state bad: active_ev=%llu sg_act=%u sg_ext=%u\n",
                       (unsigned long long)daj.evict_active_bytes, daj.sg_active, daj.sg_extents);
                okaj = 0;
            }
            for (uint32_t p = 0; p < 768u; p++) {
                uint64_t pa = 0; uint32_t pte = 0;
                if (ls_render_walk_pt_owner(rAJ, owApp1, vaEvSG + ((uint64_t)p << 16), &pa, &pte) != 0 ||
                    (pte & 4u) != 0u) {
                    printf("    [AJ part4d] post-restore PTE walk failed at page %u\n", p);
                    okaj = 0;
                    break;
                }
            }

            /* ---- Part 5: 2D Tiled shared_surf 64K SG + Ring1 GCE Scanout Detile + Pageoff Detile (vs Linear Guard) ---- */
            /* Close hEvSG & hHole[3], keep dividers + carve two disjoint 8 MiB holes (max_free == 8 MiB, total free == 16 MiB) */
            ls_render_gem_close(rAJ, hEvSG);
            ls_render_gem_close(rAJ, hDma1);
            ls_render_set_evict_config(rAJ, 0, 0u);
            ls_render_set_owner(rAJ, owApp2);
            ls_render_gem_close(rAJ, hDma2);
            {
                /* Currently free: 3 x 16 MiB = 48 MiB. Fill hole2 (16M), temporarily plug hole0's second 8M while
                 * carving 8M from hole0 and 8M from hole1, then release the temporary plug so two disjoint 8 MiB holes remain! */
                ls_gem_create_uapi gf1   = { .sizeInByte = 16ULL << 20, .align = 65536, .preferredDomain = 2 };
                ls_gem_create_uapi gf2   = { .sizeInByte = 8ULL << 20,  .align = 65536, .preferredDomain = 2 };
                ls_gem_create_uapi gplug = { .sizeInByte = 8ULL << 20,  .align = 65536, .preferredDomain = 2 };
                ls_gem_create_uapi gf3   = { .sizeInByte = 8ULL << 20,  .align = 65536, .preferredDomain = 2 };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gf1) != 0 ||
                    ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gf2) != 0 ||
                    ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gplug) != 0 ||
                    ls_render_gf_ioctl(rAJ, LS_GF_GEM_CREATE, &gf3) != 0) okaj = 0;
                ls_render_gem_close(rAJ, gplug.buffer);
            }
            ls_render_get_diag(rAJ, &daj);
            if (daj.invis_max_free_bytes != (8ULL << 20)) {
                printf("    [AJ part5a] expected 8 MiB max free hole, got %llu\n",
                       (unsigned long long)daj.invis_max_free_bytes);
                okaj = 0;
            }
            /* Linear 16 MiB shared_surf MUST fail (-ENOMEM) rather than fragmenting Ring1 bypass scanout */
            ls_render_set_owner(rAJ, owApp1);
            {
                uint32_t hLin = 0, flLin = 0; uint64_t szLin = 0;
                if (ls_render_surf_open_ex(rAJ, 0x13630001u, 0u, 16ULL << 20, 1u, NULL, &hLin, &szLin, &flLin) != -ENOMEM) {
                    printf("    [AJ part5b] Linear shared_surf unexpectedly allowed SG!\n");
                    okaj = 0;
                }
            }
            /* 2D Tiled 2048x2048 BGRA8 (16 MiB) shared_surf MUST succeed via 2-extent 64K SG + pass GCE scanout detile & pageoff! */
            {
                const uint32_t sid_sg = 0x13632048u;
                ls_surf_open_meta mt = { LS_SURF_OPEN_IN_TILED, 2048u, 2048u, 8192u, 4u, 0x0ccu };
                uint32_t hTiled = 0, flTiled = 0; uint64_t szTiled = 0;
                if (ls_render_surf_open_ex(rAJ, sid_sg, 0u, 16ULL << 20, 1u, &mt, &hTiled, &szTiled, &flTiled) != 0 ||
                    szTiled != (16ULL << 20) || (flTiled & 3u) != 3u) {
                    printf("    [AJ part5c] 2D Tiled SG surf_open_ex failed!\n");
                    okaj = 0;
                }
                ls_gem_map_gpuva_uapi mt_va = { .buffer = hTiled };
                if (ls_render_gf_ioctl(rAJ, LS_GF_GEM_MAP_VA, &mt_va) != 0) okaj = 0;
                ls_render_get_diag(rAJ, &daj);
                aj_ss_ext = daj.sg_extents;
                if (daj.sg_active != 1u || daj.sg_extents != 2u) {
                    printf("    [AJ part5d] 2D Tiled SG stats bad: act=%u ext=%u\n", daj.sg_active, daj.sg_extents);
                    okaj = 0;
                }
                /* Verify Ring1 GCE scanout detile (Tiled shared SG VRAM -> BAR0 [0..32 MiB)) */
                uint64_t tf1 = 0, tfoff1 = 0;
                int btrc = ls_render_blit_tiled_shared_submit(rAJ, sid_sg, 16ULL << 20, 0ULL, &tf1, &tfoff1);
                if (btrc != 0) {
                    printf("    [AJ part5e] blit_tiled_shared_submit on SG shared_surf failed (rc=%d)!\n", btrc);
                    okaj = 0;
                }
                /* Verify Blit VM mapped BOTH disjoint 8 MiB physical extents onto LS_PAGEOFF_SRC_VA (0x3000000000) */
                {
                    uint64_t bpa_lo = 0, bpa_end0 = 0, bpa_hi = 0;
                    uint32_t bpte = 0;
                    if (ls_render_walk_pt_owner(rAJ, 0x4C53424C4954ULL, 0x3000000000ULL, &bpa_lo, &bpte) != 0 ||
                        ls_render_walk_pt_owner(rAJ, 0x4C53424C4954ULL, 0x3000000000ULL + (8ULL << 20) - 4096ULL, &bpa_end0, &bpte) != 0 ||
                        ls_render_walk_pt_owner(rAJ, 0x4C53424C4954ULL, 0x3000000000ULL + (8ULL << 20), &bpa_hi, &bpte) != 0 ||
                        bpa_end0 != bpa_lo + (8ULL << 20) - 4096ULL ||
                        bpa_hi == bpa_end0 + 4096ULL) {
                        printf("    [AJ part5e-pt] Blit VM SG PTEs bad: lo=0x%llx end0=0x%llx hi=0x%llx\n",
                               (unsigned long long)bpa_lo, (unsigned long long)bpa_end0, (unsigned long long)bpa_hi);
                        okaj = 0;
                    }
                }
                if (tfoff1) *(volatile uint64_t *)(g_vram_base + tfoff1) = tf1;
                ls_render_get_diag(rAJ, &daj);
                memcpy(g_mmio_base + 0x10014, &daj.ring1_tail_bytes, 4);

                /* Verify Ring1 GCE detile pageoff (Tiled shared SG VRAM -> host SysMem) */
                uint64_t po_base = 0x180000000ULL, tf2 = 0, tfoff2 = 0;
                int porc = ls_render_pageoff_submit(rAJ, sid_sg, 0u, 16ULL << 20, fake_blit_pa, &po_base, &tf2, &tfoff2);
                if (porc != 0) {
                    printf("    [AJ part5f] pageoff_submit on SG shared_surf failed (rc=%d)!\n", porc);
                    okaj = 0;
                }
                if (tfoff2) *(volatile uint64_t *)(g_vram_base + tfoff2) = tf2;
                ls_render_get_diag(rAJ, &daj);
                memcpy(g_mmio_base + 0x10014, &daj.ring1_tail_bytes, 4);

                ls_render_gem_close(rAJ, hTiled);
                ls_render_surf_unpin(rAJ, sid_sg, 0u);
            }

            /* ---- Part 6: Full Teardown Coalescing & Zero-Leak Verification ---- */
            ls_render_release_owner(rAJ, owApp1);
            ls_render_release_owner(rAJ, owApp2);
            ls_render_release_owner(rAJ, owWS);
            ls_render_get_diag(rAJ, &daj);
            if (daj.invis_vram_used_bytes != 0ULL || daj.invis_nspans != 1u ||
                daj.invis_max_free_bytes != pool_total || daj.sg_active != 0u ||
                daj.sg_extents != 0u || g_ab_sys_live != 0) {
                printf("    [AJ part6] teardown leak: used=%llu spans=%u max_free=%llu/%llu sg_act=%u sg_ext=%u sys=%d\n",
                       (unsigned long long)daj.invis_vram_used_bytes, daj.invis_nspans,
                       (unsigned long long)daj.invis_max_free_bytes, (unsigned long long)pool_total,
                       daj.sg_active, daj.sg_extents, g_ab_sys_live);
                okaj = 0;
            }
            ls_render_destroy(rAJ);
        }
        printf("  [CHECK AJ] 1.3.63 Scheme B Best-Fit + Scheme C 64K SG + WS guard (sg=%u/res=%u/ss=%u ws_contig=%d sys=%d): %s\n",
               aj_sg_ext, aj_res_ext, aj_ss_ext, aj_ws_contig, g_ab_sys_live, okaj ? "PASS" : "FAIL");
        if (!okaj) fails++;
    }

    /* ---- CHECK AK (1.3.64): Dual-CRTC VBlank/DPMS Soft-Reset + Post-MHB Order + Ring0 Liveness ---- */
    {
        int okak = 1;
        ls_hw_ops ak_ops = { ak_r32, ak_w32, sim_zalloc, sim_zfree, ak_msleep, ak_udelay };
        ls_render_bind_ops(&ak_ops);

        ls_render_env envAK = env;
        envAK.udelay_fn = ak_udelay;
        ls_render_dev *rAK = ls_render_create(&envAK);
        if (!rAK || ls_render_hw_init(rAK) != 0) {
            printf("    [AK] create/hw_init failed\n");
            okak = 0;
        } else {
            /* Part 1: Dual active CRTC (CRTC 0 + CRTC 3, matching real dual-display host), stale MHB PF,
             * healthy Ring0 consumption of 192 B init_buf, and strict chronological register order. */
            memset(g_mmio_base + 0x5010u, 0, 0x700u);
            memset(g_mmio_base + 0x90b0u, 0, 4);
            memset(g_mmio_base + 0xa0b0u, 0, 4);
            memset(g_mmio_base + 0xb0b0u, 0, 4);
            memset(g_mmio_base + 0xc0b0u, 0, 4);
            uint32_t stale_pf = 1u, pf_r60 = 0x00100121u, pf_r64 = 0x12340000u;
            memcpy(g_mmio_base + 0x180b4u, &stale_pf, 4);
            memcpy(g_mmio_base + 0x18060u, &pf_r60, 4);
            memcpy(g_mmio_base + 0x18064u, &pf_r64, 4);

            g_ak_nev = 0;
            g_ak_tick_mask = 0x09u; /* CRTC 0 + CRTC 3 live; CRTC 1 + 2 unused */
            g_ak_in_reset_vbl = 0;
            g_ak_vbl_phase = 0;
            g_ak_r0_mode = 0;
            g_ak_r0_polls = 0;
            g_ak_post_mhb_ok = 0;

            ls_reset_opts ro;
            memset(&ro, 0, sizeof ro);
            ro.active_crtc_hint_mask = 0x09u;
            ro.allow_dpms_quiesce    = 1u;
            ro.verify_ring0_liveness = 1u;
            ro.liveness_timeout_ms   = 20u;
            ro.post_mhb_cb           = ak_post_mhb_cb;
            ro.mmio_r8_fn            = ak_r8;
            ro.mmio_w8_fn            = ak_w8;

            ls_reset_diag rdg;
            int rc1 = ls_render_recover_gpu_v2(rAK, 1, 0, &ro, NULL, &rdg);
            if (rc1 != 0 || rdg.active_crtc_mask != 0x09u || rdg.wait_vblank_crtc != 0u ||
                rdg.dpms_off_mask != 0x08u || rdg.mhb_pf_cleared != 1u ||
                !rdg.liveness_checked || !rdg.liveness_ok ||
                rdg.ring0_head_after != 192u || rdg.ring0_tail_after != 192u ||
                !g_ak_post_mhb_ok) {
                printf("    [AK part1] mismatch rc=%d act=0x%x vbl=%u dpms=0x%x pf=%u live=%u/%u head=%u/%u cb_ok=%d\n",
                       rc1, rdg.active_crtc_mask, rdg.wait_vblank_crtc, rdg.dpms_off_mask,
                       rdg.mhb_pf_cleared, rdg.liveness_checked, rdg.liveness_ok,
                       rdg.ring0_head_after, rdg.ring0_tail_after, g_ak_post_mhb_ok);
                okak = 0;
            }

            /* Strict chronological sequence check across the unified 8-bit/32-bit MMIO log */
            int i_sr32_off = ak_find_ev(0, 3u, 0x5632u, 1, 0x03u, 0x03u);
            int i_sr38_off = ak_find_ev(0, 3u, 0x5638u, 1, 0x06u, 0x06u);
            int i_vbl      = (i_sr38_off >= 0) ? ak_find_ev((size_t)i_sr38_off, 0u, 0x90b0u, 0, 0, 0) : -1;
            int i_rst_on   = (i_vbl >= 0)      ? ak_find_ev((size_t)i_vbl,      1u, 0x22d010u, 1, 0xdc07u, 0xdc07u) : -1;
            int i_irq_pre  = (i_rst_on >= 0)   ? ak_find_ev((size_t)i_rst_on,   1u, 0x22c028u, 1, 0x3c800051u, 0xffffffffu) : -1;
            int i_irq_dis  = (i_irq_pre >= 0)  ? ak_find_ev((size_t)i_irq_pre,  1u, 0x22c028u, 1, 0u, 0xffffffffu) : -1;
            int i_mhb      = (i_irq_dis >= 0)  ? ak_find_ev((size_t)i_irq_dis,  1u, 0x18034u, 0, 0, 0) : -1;
            int i_cf       = (i_mhb >= 0)      ? ak_find_ev((size_t)i_mhb,      1u, 0x31801cu, 0, 0, 0) : -1;
            int i_pci      = (i_cf >= 0)       ? ak_find_ev((size_t)i_cf,       1u, 0x288000u, 0, 0, 0) : -1;
            int i_bypass   = (i_pci >= 0)      ? ak_find_ev((size_t)i_pci,      1u, 0x18020u, 0, 0, 0) : -1;
            int i_pf_clr   = (i_bypass >= 0)   ? ak_find_ev((size_t)i_bypass,   1u, 0x180b4u, 1, 0u, 0xffffffffu) : -1;
            int i_sr38_on  = (i_pf_clr >= 0)   ? ak_find_ev((size_t)i_pf_clr,   3u, 0x5638u, 1, 0u, 0x06u) : -1;
            int i_sr32_on  = (i_sr38_on >= 0)  ? ak_find_ev((size_t)i_sr38_on,  3u, 0x5632u, 1, 0u, 0x03u) : -1;
            int i_post_cb  = (i_sr32_on >= 0)  ? ak_find_ev((size_t)i_sr32_on,  4u, 0u, 0, 0, 0) : -1;
            int i_rb0_en   = (i_post_cb >= 0)  ? ak_find_ev((size_t)i_post_cb,  1u, 0x10000u, 1, 0x20000000u, 0x20000000u) : -1;
            int i_rb0_tail = (i_rb0_en >= 0)   ? ak_find_ev((size_t)i_rb0_en,   1u, 0x10008u, 1, 192u, 0xffffffffu) : -1;
            if (!(i_sr32_off >= 0 && i_sr32_off < i_sr38_off && i_sr38_off < i_vbl &&
                  i_vbl < i_rst_on && i_rst_on < i_irq_pre && i_irq_pre < i_irq_dis &&
                  i_irq_dis < i_mhb && i_mhb < i_cf && i_cf < i_pci && i_pci < i_bypass &&
                  i_bypass < i_pf_clr && i_pf_clr < i_sr38_on && i_sr38_on < i_sr32_on &&
                  i_sr32_on < i_post_cb && i_post_cb < i_rb0_en && i_rb0_en < i_rb0_tail)) {
                printf("    [AK part1-seq] bad sequence: %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n",
                       i_sr32_off, i_sr38_off, i_vbl, i_rst_on, i_irq_pre, i_irq_dis,
                       i_mhb, i_cf, i_pci, i_bypass, i_pf_clr, i_sr38_on, i_sr32_on,
                       i_post_cb, i_rb0_en, i_rb0_tail);
                okak = 0;
            }
            /* Unused CRTC 1 & 2 and primary CRTC 0 must NEVER have SR_32/SR_38 written */
            if (ak_find_ev(0, 3u, 0x5032u, 0, 0, 0) >= 0 || ak_find_ev(0, 3u, 0x5038u, 0, 0, 0) >= 0 ||
                ak_find_ev(0, 3u, 0x5232u, 0, 0, 0) >= 0 || ak_find_ev(0, 3u, 0x5432u, 0, 0, 0) >= 0) {
                printf("    [AK part1-iso] touched non-secondary CRTC SR_32/38!\n");
                okak = 0;
            }

            /* Part 2a: Wedged Ring0 (head stays 0) MUST return -EIO and report liveness_ok=0 */
            g_ak_nev = 0; g_ak_vbl_phase = 0; g_ak_in_reset_vbl = 0; g_ak_r0_mode = 1; g_ak_r0_polls = 0;
            ro.liveness_timeout_ms = 5u;
            int rc2a = ls_render_recover_gpu_v2(rAK, 1, 0, &ro, NULL, &rdg);
            if (rc2a != -EIO || !rdg.liveness_checked || rdg.liveness_ok != 0u ||
                rdg.ring0_head_after != 0u || rdg.ring0_tail_after != 192u) {
                printf("    [AK part2a] wedged Ring0 not detected: rc=%d live=%u/%u head=%u\n",
                       rc2a, rdg.liveness_checked, rdg.liveness_ok, rdg.ring0_head_after);
                okak = 0;
            }

            /* Part 2b: PCIe link lost (head reads 0xffffffff) MUST fail fast (liveness_us==0) with -EIO */
            g_ak_nev = 0; g_ak_vbl_phase = 0; g_ak_in_reset_vbl = 0; g_ak_r0_mode = 2; g_ak_r0_polls = 0;
            int rc2b = ls_render_recover_gpu_v2(rAK, 1, 0, &ro, NULL, &rdg);
            if (rc2b != -EIO || !rdg.liveness_checked || rdg.liveness_ok != 0u ||
                rdg.ring0_head_after != 0xffffffffu || rdg.liveness_us != 0u) {
                printf("    [AK part2b] PCIe-dead fast-fail bad: rc=%d head=0x%x us=%u\n",
                       rc2b, rdg.ring0_head_after, rdg.liveness_us);
                okak = 0;
            }

            /* Part 3a: -lsresetdpmsoff (allow_dpms_quiesce=0) keeps VBlank sync on CRTC 0 with ZERO SR_32/38 writes */
            g_ak_nev = 0; g_ak_vbl_phase = 0; g_ak_in_reset_vbl = 0; g_ak_r0_mode = 0; g_ak_r0_polls = 0;
            ro.allow_dpms_quiesce = 0u;
            int rc3a = ls_render_recover_gpu_v2(rAK, 1, 0, &ro, NULL, &rdg);
            if (rc3a != 0 || rdg.wait_vblank_crtc != 0u || rdg.dpms_off_mask != 0u ||
                ak_find_ev(0, 3u, 0x5632u, 0, 0, 0) >= 0 || ak_find_ev(0, 3u, 0x5638u, 0, 0, 0) >= 0) {
                printf("    [AK part3a] dpms-off toggle leaked SR writes: rc=%d vbl=%u dpms=0x%x\n",
                       rc3a, rdg.wait_vblank_crtc, rdg.dpms_off_mask);
                okak = 0;
            }

            /* Part 3b: Headless / all displays DPMS-off -> wait_vblank_crtc=0xff, zero DPMS writes */
            g_ak_nev = 0; g_ak_tick_mask = 0u; g_ak_r0_mode = 0; g_ak_r0_polls = 0;
            g_mmio_base[0x5038u] = 0x06u; g_mmio_base[0x5638u] = 0x06u;
            ro.allow_dpms_quiesce = 1u;
            int rc3b = ls_render_recover_gpu_v2(rAK, 1, 0, &ro, NULL, &rdg);
            if (rc3b != 0 || rdg.active_crtc_mask != 0u || rdg.wait_vblank_crtc != 0xffu ||
                rdg.dpms_off_mask != 0u || !rdg.liveness_ok) {
                printf("    [AK part3b] headless reset bad: rc=%d act=0x%x vbl=%u dpms=0x%x\n",
                       rc3b, rdg.active_crtc_mask, rdg.wait_vblank_crtc, rdg.dpms_off_mask);
                okak = 0;
            }

            /* Part 4: S3 Resume (do_hw_reset=0) MUST NEVER touch CRTC SR_32/38 or 0x22d010 */
            g_ak_nev = 0; g_ak_tick_mask = 0x09u;
            g_mmio_base[0x5038u] = 0u; g_mmio_base[0x5638u] = 0u;
            int rc4 = ls_render_recover_gpu(rAK, 0);
            if (rc4 != 0 || ak_find_ev(0, 3u, 0x5632u, 0, 0, 0) >= 0 ||
                ak_find_ev(0, 1u, 0x22d010u, 0, 0, 0) >= 0) {
                printf("    [AK part4] S3 resume unexpectedly touched reset/DPMS!\n");
                okak = 0;
            }
            ls_render_destroy(rAK);
        }
        ls_render_bind_ops(&ops);
        printf("  [CHECK AK] 1.3.64 Soft-Reset Dual-CRTC VBlank/DPMS + Order + Ring0 Liveness: %s\n",
               okak ? "PASS" : "FAIL");
        if (!okak) fails++;
    }

    /* CHECK AL: 1.3.65 Atomic opt-in post-reset/S3 epoch -ESTALE gate + backpressure invariance + Bridge compat */
    {
        int okal = 1;
        uint32_t al_stales = 0u;
        ls_render_env envAL = env;
        envAL.vram_reserve_low  = 32ULL << 20;
        envAL.visual_vram_size  = 256ULL << 20;
        envAL.total_vram_size   = 512ULL << 20;
        envAL.now_ns_fn         = sim_ab_now_ns;
        envAL.udelay_fn         = NULL;
        envAL.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAL.sysmem_free_fn    = sim_ab_sys_free;
        envAL.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAL = ls_render_create(&envAL);
        if (!rAL || ls_render_hw_init(rAL) != 0) {
            okal = 0;
        } else {
            const uint64_t owOpt1 = 0xA1136501ULL, owOpt2 = 0xA1136502ULL, owOpt3 = 0xA1136503ULL, owLeg = 0xA1136504ULL;
            volatile uint64_t *r0_f = (volatile uint64_t *)(envAL.vram_cpu_base + ls_render_get_fence_vram_off(rAL));
            ls_render_diag dal;
            uint64_t vaOpt1 = 0, vaOpt2 = 0, vaOpt3 = 0, vaLeg = 0;
            const uint64_t owners[4] = { owOpt1, owOpt2, owOpt3, owLeg };
            uint64_t *vas[4] = { &vaOpt1, &vaOpt2, &vaOpt3, &vaLeg };
            for (int k = 0; k < 4; k++) {
                ls_render_set_owner_proc(rAL, owners[k], 3000 + k, (k == 3) ? "BridgeApp" : "NativeApp");
                ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
                ls_gem_map_gpuva_uapi mv = { 0 };
                if (ls_render_gf_ioctl(rAL, LS_GF_GEM_CREATE, &gc) != 0) okal = 0;
                mv.buffer = gc.buffer;
                if (ls_render_gf_ioctl(rAL, LS_GF_GEM_MAP_VA, &mv) != 0) okal = 0;
                *vas[k] = mv.gpu_va;
            }

            /* Helper-like macro to retire Ring0 fence & advance HW head */
            #define AL_RETIRE() do { \
                ls_render_get_diag(rAL, &dal); \
                *r0_f = dal.last_fence; \
                memcpy(g_mmio_base + 0x10004, &dal.ring0_tail_bytes, 4); \
            } while (0)

            /* 1. Cold boot (chip_epoch_inited==0): opt-in submit WITHOUT EPOCH_ACK MUST return -ESTALE */
            ls_render_set_owner(rAL, owOpt1);
            ls_dma_info_uapi dm = { .dma_gpu_va = vaOpt1, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            ls_submit_cmd_uapi cs = { .context = 1, .dma_count = 1, .dma_flag = LS_CS_FLAG_EPOCH_OPTIN, .dma_info = (uint64_t)(uintptr_t)&dm };
            int rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            ls_render_get_diag(rAL, &dal);
            if (rc != -ESTALE || dal.epoch_stales != 1u || dal.submits != 0ULL) {
                printf("    [AL part1a] boot non-ack not rejected: rc=%d stales=%u submits=%llu\n",
                       rc, dal.epoch_stales, (unsigned long long)dal.submits);
                okal = 0;
            }
            /* Submit WITH EPOCH_OPTIN|EPOCH_ACK succeeds, then normal EPOCH_OPTIN succeeds */
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();

            /* owOpt2 joins while chip_epoch_inited==1 -> normal EPOCH_OPTIN succeeds */
            ls_render_set_owner(rAL, owOpt2);
            dm.dma_gpu_va = vaOpt2;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();

            /* 2. Post-soft-reset (do_hw_reset=1): arms chip_epoch_inited=0 & per-VM reset_epoch_needed=1 */
            if (ls_render_recover_gpu(rAL, 1) != 0) okal = 0;
            AL_RETIRE();

            /* owOpt1 stale EPOCH_OPTIN without ACK -> -ESTALE (#2) */
            ls_render_set_owner(rAL, owOpt1);
            dm.dma_gpu_va = vaOpt1;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -ESTALE) { printf("    [AL part2a] post-reset opt1 rc=%d\n", rc); okal = 0; }

            /* Sticky opt-in: owOpt1 dropping dma_flag to 0 STILL gets -ESTALE (#3) */
            cs.dma_flag = 0u;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -ESTALE) { printf("    [AL part2b] sticky opt1 flag=0 rc=%d\n", rc); okal = 0; }

            /* Legacy Bridge VM (never opted in, dma_flag==0) MUST NEVER be rejected */
            ls_render_set_owner(rAL, owLeg);
            dm.dma_gpu_va = vaLeg;
            cs.dma_flag = 0u;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != 0) { printf("    [AL part2c] legacy Bridge rejected: rc=%d\n", rc); okal = 0; }
            AL_RETIRE();

            /* Brand-new opt-in VM (owOpt3) submitting without ACK while !chip_epoch_inited -> -ESTALE (#4) */
            ls_render_set_owner(rAL, owOpt3);
            dm.dma_gpu_va = vaOpt3;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -ESTALE) { printf("    [AL part2d] fresh post-reset opt3 rc=%d\n", rc); okal = 0; }

            /* owOpt1 acks with EPOCH_OPTIN|EPOCH_ACK -> succeeds & sets chip_epoch_inited=1 */
            ls_render_set_owner(rAL, owOpt1);
            dm.dma_gpu_va = vaOpt1;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();

            /* owOpt2 STILL has its own reset_epoch_needed==1 -> rejected until it acks (#5) */
            ls_render_set_owner(rAL, owOpt2);
            dm.dma_gpu_va = vaOpt2;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -ESTALE) { printf("    [AL part2e] per-VM opt2 not rejected: rc=%d\n", rc); okal = 0; }
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();

            /* 3. Backpressure (-EAGAIN) invariance: failed EPOCH_ACK submit MUST NOT clear epoch state */
            if (ls_render_recover_gpu(rAL, 1) != 0) okal = 0;
            AL_RETIRE();
            ls_render_set_sched_config(rAL, 1, 2u); /* hw_limit=2, per-owner=1 */
            /* Leave 2 legacy jobs in-flight so total in-flight == hw_limit (2) -> next submit gets -EAGAIN */
            ls_render_set_owner(rAL, owLeg);
            dm.dma_gpu_va = vaLeg;
            cs.dma_flag = 0u;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            /* Second in-flight job from owOpt3 with EPOCH_ACK fills hw_limit=2 */
            ls_render_set_owner(rAL, owOpt3);
            dm.dma_gpu_va = vaOpt3;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            /* Now owOpt1 submits EPOCH_OPTIN|EPOCH_ACK -> MUST hit -EAGAIN backpressure and keep reset_epoch_needed=1 */
            ls_render_set_owner(rAL, owOpt1);
            dm.dma_gpu_va = vaOpt1;
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -EAGAIN) { printf("    [AL part3a] expected -EAGAIN backpressure, got %d\n", rc); okal = 0; }
            AL_RETIRE();
            /* Verify owOpt1 STILL requires EPOCH_ACK after -EAGAIN (#6) */
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -ESTALE) { printf("    [AL part3b] -EAGAIN prematurely cleared epoch: rc=%d\n", rc); okal = 0; }
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();

            /* 4. S3 resume (do_hw_reset=0) ALSO re-arms epoch gate (#7) */
            if (ls_render_recover_gpu(rAL, 0) != 0) okal = 0;
            AL_RETIRE();
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN;
            rc = ls_render_gf_ioctl(rAL, LS_GF_CS, &cs);
            if (rc != -ESTALE) { printf("    [AL part4a] post-S3 not rejected: rc=%d\n", rc); okal = 0; }
            cs.dma_flag = LS_CS_FLAG_EPOCH_OPTIN | LS_CS_FLAG_EPOCH_ACK;
            if (ls_render_gf_ioctl(rAL, LS_GF_CS, &cs) != 0) okal = 0;
            AL_RETIRE();

            ls_render_get_diag(rAL, &dal);
            al_stales = ls_render_read_stat(rAL, LS_STAT_EPOCH_STALES);
            if (dal.epoch_stales != 7u || al_stales != 7u) {
                printf("    [AL stat] expected 7 stales, got diag=%u stat=%u\n", dal.epoch_stales, al_stales);
                okal = 0;
            }
            #undef AL_RETIRE
            ls_render_release_owner(rAL, owOpt1);
            ls_render_release_owner(rAL, owOpt2);
            ls_render_release_owner(rAL, owOpt3);
            ls_render_release_owner(rAL, owLeg);
            ls_render_destroy(rAL);
        }
        printf("  [CHECK AL] 1.3.65 Atomic Opt-In Post-Reset/S3 Epoch -ESTALE Gate (stales=%u/7): %s\n",
               al_stales, okal ? "PASS" : "FAIL");
        if (!okal) fails++;
    }

    /* CHECK AM: 1.3.67 Single-GPU reset_storm force-ban session eviction (breaks WS death loop without faulting GPU) */
    {
        int okam = 1;
        ls_render_env envAM = env;
        envAM.vram_reserve_low  = 32ULL << 20;
        envAM.visual_vram_size  = 256ULL << 20;
        envAM.total_vram_size   = 512ULL << 20;
        envAM.now_ns_fn         = sim_ab_now_ns;
        envAM.udelay_fn         = NULL;
        envAM.sysmem_alloc_fn   = sim_ab_sys_alloc;
        envAM.sysmem_free_fn    = sim_ab_sys_free;
        envAM.sysmem_page_pa_fn = sim_sys_page_pa;

        ls_render_dev *rAM = ls_render_create(&envAM);
        if (!rAM || ls_render_hw_init(rAM) != 0) {
            okam = 0;
        } else {
            const uint64_t owWS1 = 0xAA001001ULL;
            const uint64_t owWS2 = 0xAA001002ULL;
            const uint64_t owApp = 0xAA002001ULL;

            uint32_t shWS1 = 0u, shWS2 = 0u, shApp = 0u;
            ls_render_set_owner_proc(rAM, owWS1, 227, "WindowServer");
            if (ls_render_syncobj_create(rAM, 0u, &shWS1) != 0) okam = 0;
            ls_gem_create_uapi gc = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi mv = { 0 };
            if (ls_render_gf_ioctl(rAM, LS_GF_GEM_CREATE, &gc) != 0) okam = 0;
            mv.buffer = gc.buffer;
            if (ls_render_gf_ioctl(rAM, LS_GF_GEM_MAP_VA, &mv) != 0) okam = 0;
            ls_dma_info_uapi dm = { .dma_gpu_va = mv.gpu_va, .dma_size_in_byte = 16, .idb_type = 0, .idb1_index = (uint32_t)-1 };
            uint64_t pt0 = 0ULL;
            ls_submit_cmd_uapi cs = {
                .context = 1, .dma_count = 1, .dma_flag = 0,
                .dma_info = (uint64_t)(uintptr_t)&dm,
                .signal_objects = { .syncobj_count = 1, .syncobj = (uint64_t)(uintptr_t)&shWS1, .points = (uint64_t)(uintptr_t)&pt0 },
            };
            if (ls_render_gf_ioctl(rAM, LS_GF_CS, &cs) != 0) okam = 0;

            /* 1. Normal hang soft-reset keeps WindowServer exempt (banned==0) */
            ls_guilty_info gi = {0};
            if (ls_render_recover_gpu_ex(rAM, 1, 1, &gi) != 0) okam = 0;
            if (!gi.found || !gi.exempt_ws || gi.banned != 0u || ls_render_is_owner_banned(rAM, owWS1) != 0) {
                printf("    [AM part1] WS should remain exempt on normal reset (found=%u exempt=%u banned=%u)\n",
                       gi.found, gi.exempt_ws, gi.banned);
                okam = 0;
            }

            /* 2. Single-GPU reset_storm force-ban evicts ONLY corrupt owWS1 (even with ban_enabled==0!) */
            ls_render_set_ban_config(rAM, 0, 1u);
            if (ls_render_force_ban_owner(rAM, owWS1) != 1) okam = 0;
            if (ls_render_is_owner_banned(rAM, owWS1) != 1) {
                printf("    [AM part2a] force-banned owWS1 not reported banned\n");
                okam = 0;
            }
            /* Both LS_GF_CS and ls_render_syncobj_eval_wait MUST immediately reject evicted owWS1 with -EIO */
            ls_render_set_owner_proc(rAM, owWS1, 227, "WindowServer");
            if (ls_render_gf_ioctl(rAM, LS_GF_CS, &cs) != -EIO) {
                printf("    [AM part2b] evicted owWS1 LS_GF_CS did not return -EIO\n");
                okam = 0;
            }
            uint64_t wf = 0ULL; uint32_t fsig = 0u;
            if (ls_render_syncobj_eval_wait(rAM, &shWS1, NULL, 1u, 0u, &wf, &fsig) != -EIO) {
                printf("    [AM part2c] evicted owWS1 syncobj_eval_wait did not return -EIO\n");
                okam = 0;
            }

            /* 3. Brand-new respawned WindowServer (owWS2) AND healthy app (owApp) MUST succeed on still-live GPU */
            ls_render_set_owner_proc(rAM, owWS2, 999, "WindowServer");
            if (ls_render_is_owner_banned(rAM, owWS2) != 0) okam = 0;
            if (ls_render_syncobj_create(rAM, 0u, &shWS2) != 0) okam = 0;
            ls_gem_create_uapi gc2 = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi mv2 = { 0 };
            if (ls_render_gf_ioctl(rAM, LS_GF_GEM_CREATE, &gc2) != 0) okam = 0;
            mv2.buffer = gc2.buffer;
            if (ls_render_gf_ioctl(rAM, LS_GF_GEM_MAP_VA, &mv2) != 0) okam = 0;
            /* Ensure a late ioctl from dying owWS1 cannot steal ws_owner_id back from owWS2 */
            ls_render_set_owner_proc(rAM, owWS1, 227, "WindowServer");
            if (!ls_render_is_ws_owner(rAM, owWS2) || ls_render_is_ws_owner(rAM, owWS1)) {
                printf("    [AM part3-ws] dying owWS1 stole ws_owner_id back from owWS2\n");
                okam = 0;
            }
            ls_render_set_owner_proc(rAM, owWS2, 999, "WindowServer");
            dm.dma_gpu_va = mv2.gpu_va;
            cs.signal_objects.syncobj = (uint64_t)(uintptr_t)&shWS2;
            if (ls_render_gf_ioctl(rAM, LS_GF_CS, &cs) != 0) {
                printf("    [AM part3a] respawned WindowServer owWS2 submit failed\n");
                okam = 0;
            }

            ls_render_set_owner_proc(rAM, owApp, 500, "Safari");
            if (ls_render_is_owner_banned(rAM, owApp) != 0) okam = 0;
            if (ls_render_syncobj_create(rAM, 0u, &shApp) != 0) okam = 0;
            ls_gem_create_uapi gc3 = { .sizeInByte = 4096, .align = 4096, .preferredDomain = 1 };
            ls_gem_map_gpuva_uapi mv3 = { 0 };
            if (ls_render_gf_ioctl(rAM, LS_GF_GEM_CREATE, &gc3) != 0) okam = 0;
            mv3.buffer = gc3.buffer;
            if (ls_render_gf_ioctl(rAM, LS_GF_GEM_MAP_VA, &mv3) != 0) okam = 0;
            dm.dma_gpu_va = mv3.gpu_va;
            cs.signal_objects.syncobj = (uint64_t)(uintptr_t)&shApp;
            if (ls_render_gf_ioctl(rAM, LS_GF_CS, &cs) != 0) {
                printf("    [AM part3b] healthy app owApp submit failed\n");
                okam = 0;
            }
            /* Force-banning kernel blit owner ("LSBLIT") or 0 must always be refused */
            if (ls_render_force_ban_owner(rAM, 0ULL) != 0 ||
                ls_render_force_ban_owner(rAM, 0x4C53424C4954ULL) != 0) okam = 0;

            ls_render_release_owner(rAM, owWS1);
            ls_render_release_owner(rAM, owWS2);
            ls_render_release_owner(rAM, owApp);
            ls_render_destroy(rAM);
        }
        printf("  [CHECK AM] 1.3.67 Single-GPU Reset-Storm Session Eviction (WS respawn + live GPU): %s\n",
               okam ? "PASS" : "FAIL");
        if (!okam) fails++;
    }

    /* CHECK AN: 1.3.72 Ring0 advancing-head grace recovery (live 128/192 -> 192/192 vs wedged 128/192 vs wedged 0/192) */
    {
        int okan = 1;
        uint32_t us_grace_ok = 0u, us_grace_fail = 0u, us_zero_fail = 0u;
        ls_hw_ops an_ops = { ak_r32, ak_w32, sim_zalloc, sim_zfree, ak_msleep, ak_udelay };
        ls_render_bind_ops(&an_ops);

        ls_render_env envAN = env;
        envAN.udelay_fn = ak_udelay;
        ls_render_dev *rAN = ls_render_create(&envAN);
        if (!rAN || ls_render_hw_init(rAN) != 0) {
            printf("    [AN] create/hw_init failed\n");
            okan = 0;
        } else {
            g_ak_tick_mask = 0u;
            g_mmio_base[0x5038u] = 0x06u;
            g_mmio_base[0x5638u] = 0x06u;

            ls_reset_opts ro;
            memset(&ro, 0, sizeof ro);
            ro.verify_ring0_liveness = 1u;
            ro.liveness_timeout_ms   = 5u;

            /* 1) Advancing Ring0 (128/192 at 5 ms -> 192/192 in grace window) MUST recover cleanly (rc=0) */
            g_ak_nev = 0; g_ak_in_reset_vbl = 0; g_ak_r0_mode = 3; g_ak_r0_polls = 0;
            ls_reset_diag rdg1;
            int rc1 = ls_render_recover_gpu_v2(rAN, 1, 0, &ro, NULL, &rdg1);
            us_grace_ok = rdg1.liveness_us;
            if (rc1 != 0 || !rdg1.liveness_checked || rdg1.liveness_ok != 1u ||
                rdg1.ring0_head_after != 192u || rdg1.ring0_tail_after != 192u ||
                rdg1.liveness_us != 7000u) {
                printf("    [AN part1] advancing 128->192 grace failed: rc=%d ok=%u head=%u/%u us=%u\n",
                       rc1, rdg1.liveness_ok, rdg1.ring0_head_after, rdg1.ring0_tail_after, rdg1.liveness_us);
                okan = 0;
            }

            /* 2) Ring0 advancing to 128/192 then stalling past 2*max_ms MUST return -EIO at 10000 us */
            g_ak_nev = 0; g_ak_in_reset_vbl = 0; g_ak_r0_mode = 4; g_ak_r0_polls = 0;
            ls_reset_diag rdg2;
            int rc2 = ls_render_recover_gpu_v2(rAN, 1, 0, &ro, NULL, &rdg2);
            us_grace_fail = rdg2.liveness_us;
            if (rc2 != -EIO || !rdg2.liveness_checked || rdg2.liveness_ok != 0u ||
                rdg2.ring0_head_after != 128u || rdg2.ring0_tail_after != 192u ||
                rdg2.liveness_us != 10000u) {
                printf("    [AN part2] stalled 128/192 grace timeout bad: rc=%d ok=%u head=%u/%u us=%u\n",
                       rc2, rdg2.liveness_ok, rdg2.ring0_head_after, rdg2.ring0_tail_after, rdg2.liveness_us);
                okan = 0;
            }

            /* 3) Zero-progress Ring0 (0/192) MUST fail at 1*max_ms (5000 us) without entering grace loop */
            g_ak_nev = 0; g_ak_in_reset_vbl = 0; g_ak_r0_mode = 1; g_ak_r0_polls = 0;
            ls_reset_diag rdg3;
            int rc3 = ls_render_recover_gpu_v2(rAN, 1, 0, &ro, NULL, &rdg3);
            us_zero_fail = rdg3.liveness_us;
            if (rc3 != -EIO || !rdg3.liveness_checked || rdg3.liveness_ok != 0u ||
                rdg3.ring0_head_after != 0u || rdg3.liveness_us != 5000u) {
                printf("    [AN part3] zero-progress 0/192 fast-fail bad: rc=%d ok=%u head=%u us=%u\n",
                       rc3, rdg3.liveness_ok, rdg3.ring0_head_after, rdg3.liveness_us);
                okan = 0;
            }

            ls_render_destroy(rAN);
        }
        ls_render_bind_ops(&ops);
        printf("  [CHECK AN] 1.3.72 Ring0 Advancing-Head Grace Recovery (ok=%uus stall128=%uus zero=%uus): %s\n",
               us_grace_ok, us_grace_fail, us_zero_fail, okan ? "PASS" : "FAIL");
        if (!okan) fails++;
    }

    printf("\n=== Stage 1B/4A Render Core Diagnostics ===\n");
    printf("  BOs=%u, VRAM_used=%.2f MiB, active_VMs=%u, PT_L1=%u, PT_L2=%u (64K=%u), PT_free=%u, mapped_4KB_pages=%u, huge_bos=%u (active=%u), ctxs=%u, syncs=%u\n",
           d1.bo_count, (double)d1.vram_used_bytes / (1024.0 * 1024.0),
           d1.active_vms, d1.pt_l1_count, d1.pt_l2_count, d1.pt_l2_64k_count, d1.pt_free_pages,
           d1.mapped_pages, d1.huge_bos, d1.huge_active, d1.ctx_count, d1.sync_count);
    printf("  GF_* ioctls invoked:");
    for (int i = 0; i < 64; i++) if (g_ioctl_counts[i]) printf(" 0x%02x=%u", i, g_ioctl_counts[i]);
    printf("\n");
    printf("=== RESULT: %s (%d failures) ===\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
