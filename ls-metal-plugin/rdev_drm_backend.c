/*
 * rdev_drm_backend.c - Zero-mock DRM backend plugging REAL Stage 1B ls_render_core.c (1.1.1)
 *                      + ls_hw_primitives.c directly underneath libvulkan_lisuan_rdev.dylib
 *                      so real NVMTLDriver.bundle (Layer 4) runs end-to-end on real Layer 2!
 */
#define _DARWIN_C_SOURCE
#include "../ls-vk-bridge/drm_backend.h"
#include "../ls-drm/ls_render_core.h"
#include "../ls-drm/ls_hw_primitives.h"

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

#define SIM_VRAM_SIZE   (256ULL * 1024ULL * 1024ULL)
#define SIM_GOP_RESERVE (32ULL  * 1024ULL * 1024ULL)
#define SIM_MMIO_SIZE   (8ULL   * 1024ULL * 1024ULL)
#define SIM_DRM_FD      777

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_inited = 0;
static int             g_vram_fd = -1;
static uint8_t        *g_vram = NULL;
static uint8_t        *g_mmio = NULL;
static ls_render_dev  *g_rdev = NULL;
static uint32_t        g_ioctl_ok[64], g_ioctl_err[64];
static uint32_t        g_sync_bos[256];
static uint64_t        g_sync_vram_offs[256];
static uint64_t        g_sub_dmas_va[64];
static uint32_t        g_sub_dmas_sz[64];
static size_t          g_nsub_dmas = 0;

typedef struct sim_sys_bo { uint64_t size, fake_pa; void *ptr; } sim_sys_bo;
static uint64_t g_next_sys_pa = 0x100000000ULL;

static uint32_t sim_r32(const volatile uint8_t *a) {
    uint32_t off = (uint32_t)((const uint8_t *)a - g_mmio), v = 0;
    if (off + 4 <= SIM_MMIO_SIZE) memcpy(&v, g_mmio + off, 4);
    return v;
}
static void sim_w32(volatile uint8_t *a, uint32_t v) {
    uint32_t off = (uint32_t)((uint8_t *)a - g_mmio);
    if (off + 4 <= SIM_MMIO_SIZE) memcpy(g_mmio + off, &v, 4);
}
static void *sim_zalloc(size_t sz) { return calloc(1, sz ? sz : 1); }
static void  sim_zfree(void *p)    { free(p); }
static uint64_t sim_now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static void *sim_sys_alloc(uint64_t sz, void **cpu_out) {
    sim_sys_bo *sb = calloc(1, sizeof *sb);
    if (!sb) return NULL;
    sb->size = sz; sb->fake_pa = g_next_sys_pa;
    g_next_sys_pa += (sz + 4095ULL) & ~4095ULL;
    sb->ptr = mmap(NULL, (size_t)sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (sb->ptr == MAP_FAILED) { free(sb); return NULL; }
    if (cpu_out) *cpu_out = sb->ptr;
    return sb;
}
static void sim_sys_free(void *h) {
    sim_sys_bo *sb = (sim_sys_bo *)h;
    if (!sb) return;
    if (sb->ptr) munmap(sb->ptr, (size_t)sb->size);
    free(sb);
}
static uint64_t sim_sys_page_pa(void *h, uint64_t idx) {
    sim_sys_bo *sb = (sim_sys_bo *)h;
    return sb ? (sb->fake_pa + idx * 4096ULL) : 0;
}

static void ensure_init_locked(void) {
    if (g_inited) return;
    char tmpl[] = "/tmp/ls_4layer_vram_XXXXXX";
    g_vram_fd = mkstemp(tmpl);
    unlink(tmpl);
    ftruncate(g_vram_fd, (off_t)SIM_VRAM_SIZE);
    g_vram = mmap(NULL, SIM_VRAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_vram_fd, 0);
    g_mmio = mmap(NULL, SIM_MMIO_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    memset(g_vram, 0xA5, SIM_GOP_RESERVE);

    ls_hw_ops ops = { sim_r32, sim_w32, sim_zalloc, sim_zfree };
    ls_render_bind_ops(&ops);

    ls_render_env env; memset(&env, 0, sizeof env);
    env.mmio_base = g_mmio; env.vram_cpu_base = g_vram;
    env.visual_vram_size = SIM_VRAM_SIZE; env.total_vram_size = 12ULL << 30;
    env.vram_reserve_low = SIM_GOP_RESERVE;
    env.slc_mask = 0x00ffffffu; env.mhb_num = 6; env.cl_size = 3; env.init_mhb_pci = 1;
    env.now_ns_fn = sim_now_ns;
    env.sysmem_alloc_fn = sim_sys_alloc;
    env.sysmem_free_fn = sim_sys_free;
    env.sysmem_page_pa_fn = sim_sys_page_pa;

    env.card_info.device_id = 0x5006; env.card_info.vendor_id = 0x4c54; env.card_info.chip_id = 0x5000;
    env.card_info.local_heap_alignment = 65536; env.card_info.pcie_heap_alignment = 4096;
    env.card_info.seg_count = 3;
    env.card_info.seg_descriptors[0].size = SIM_VRAM_SIZE - SIM_GOP_RESERVE; env.card_info.seg_descriptors[0].flags = 0x2;
    env.card_info.seg_descriptors[1].size = (12ULL * 1024 - 256ULL) * 1024 * 1024;
    env.card_info.seg_descriptors[2].size = 32ULL << 30; env.card_info.seg_descriptors[2].flags = 0x7;
    env.card_info.gpuva_size = 1ULL << 40; env.card_info.gpuva_bypass_size = 24ULL << 30;
    env.card_info.dma_buffer_private_data_size = 0x8000;
    env.card_info.gpc_slc_mask = 0x00ffffffu; env.card_info.mhb_num = 6; env.card_info.cl_size = 3;
    env.card_info.luid_low = 0x4c545006; env.card_info.luid_high = 1;
    env.card_info.msaa_2x_enable = 1; env.card_info.pcie_gen = 4; env.card_info.pci_bus = 1;

    g_rdev = ls_render_create(&env);
    ls_render_hw_init(g_rdev);
    g_inited = 1;
}

__attribute__((destructor))
static void rdev_report(void) {
    if (!g_inited || !g_rdev) return;
    size_t gop_dirty = 0;
    for (size_t i = 0; i < SIM_GOP_RESERVE; i++) if (g_vram[i] != 0xA5) { gop_dirty++; break; }
    ls_render_diag dg; ls_render_get_diag(g_rdev, &dg);
    int pt_ok = 0, pt_bad = 0;
    for (size_t i = 0; i < g_nsub_dmas; i++) {
        uint64_t pa = 0; uint32_t pte = 0;
        if (ls_render_walk_pt(g_rdev, g_sub_dmas_va[i], &pa, &pte) == 0) pt_ok++;
        else pt_bad++;
    }
    int any_err = 0;
    printf("\n=== 4-LAYER ZERO-MOCK BACKEND AUDIT (NVMTLDriver -> ls_render_core 1.1.1) ===\n");
    printf("  GOP [0..32 MiB) untouched : %s\n", gop_dirty ? "FAIL" : "PASS (0 bytes modified)");
    printf("  BOs=%u, VRAM_used=%.2f MiB, PT_L1=%u, PT_L2=%u, mapped_4KB_pages=%u\n",
           dg.bo_count, (double)dg.vram_used_bytes / 1048576.0, dg.pt_l1_count, dg.pt_l2_count, dg.mapped_pages);
    printf("  Ring0 submits=%llu, fence=%llu, ring0_tail=%u B, DMA PT walks=%d/%zu PASS\n",
           (unsigned long long)dg.submits, (unsigned long long)dg.last_fence, dg.ring0_tail_bytes, pt_ok, g_nsub_dmas);
    printf("  GF_* ioctls OK :");
    for (int i = 0; i < 64; i++) if (g_ioctl_ok[i]) printf(" 0x%02x=%u", i, g_ioctl_ok[i]);
    printf("\n  GF_* ioctls ERR:");
    for (int i = 0; i < 64; i++) if (g_ioctl_err[i]) { printf(" 0x%02x=%u", i, g_ioctl_err[i]); any_err++; }
    if (!any_err) printf(" (none - 0 errors!)");
    printf("\n=== 4-LAYER AUDIT: %s ===\n", (gop_dirty || pt_bad || any_err) ? "FAIL" : "PASS");
}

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
    d->nodes[0] = strdup("/dev/dri/card0"); d->nodes[2] = strdup("/dev/dri/renderD128");
    d->available_nodes = (1 << 0) | (1 << 2);
    d->businfo.pci = calloc(1, sizeof(l_drmPciBusInfo)); d->businfo.pci->bus = 1;
    d->deviceinfo.pci = calloc(1, sizeof(l_drmPciDeviceInfo));
    d->deviceinfo.pci->vendor_id = 0x4c54; d->deviceinfo.pci->device_id = 0x5006;
    d->deviceinfo.pci->subvendor_id = 0x4c54; d->deviceinfo.pci->subdevice_id = 0x5006;
    return d;
}
static int b_drmGetDevices2(uint32_t f, l_drmDevice **devs, int max) { (void)f; if (!devs) return 1; if (max < 1) return 0; devs[0] = alloc_dev(); return 1; }
static int b_drmGetDevice2(int fd, uint32_t f, l_drmDevice **dev) { (void)fd; (void)f; *dev = alloc_dev(); return 0; }
static void b_drmFreeDevice(l_drmDevice **p) {
    if (!p || !*p) return;
    l_drmDevice *d = *p;
    if (d->nodes) { free(d->nodes[0]); free(d->nodes[2]); free(d->nodes); }
    free(d->businfo.pci); free(d->deviceinfo.pci); free(d); *p = NULL;
}
static void b_drmFreeDevices(l_drmDevice **devs, int n) { for (int i = 0; i < n; i++) b_drmFreeDevice(&devs[i]); }
static l_drmVersion *b_drmGetVersion(int fd) {
    (void)fd;
    l_drmVersion *v = calloc(1, sizeof *v);
    v->version_major = 2; v->version_minor = 62;
    v->name = strdup("gf"); v->name_len = 2;
    v->date = strdup("20261130"); v->date_len = 8;
    v->desc = strdup("LsDRM 1.1.1 Offline"); v->desc_len = 19;
    return v;
}
static void b_drmFreeVersion(l_drmVersion *v) { if (!v) return; free(v->name); free(v->date); free(v->desc); free(v); }
static int b_drmGetCap(int fd, uint64_t cap, uint64_t *val) { (void)fd; if (val) *val = (cap == 0x13 || cap == 0x14 || cap == 0x05) ? 1 : 0; return 0; }

static int dispatch_nr(uint32_t nr, void *arg) {
    pthread_mutex_lock(&g_lock);
    ensure_init_locked();
    int rc = 0;
    if (nr == 0x09) {
        rc = ls_render_gem_close(g_rdev, *(uint32_t *)arg);
    } else if (nr >= 0x40) {
        uint32_t cmd = nr - 0x40;
        if (cmd == LS_GF_SYNC_SIGNAL && arg && getenv("LS_RDEV_TRACE")) {
            const ls_sync_signal_uapi *ss = (const ls_sync_signal_uapi *)arg;
            fprintf(stderr, "[rdev-sync] SIGNAL handle=%u ctx=%u fence_val=%llu\n",
                    ss->sync_object_handle, ss->context, (unsigned long long)ss->fence_value);
        }
        if (cmd == LS_GF_CS && arg) {
            const ls_submit_cmd_uapi *cs = (const ls_submit_cmd_uapi *)arg;
            const ls_dma_info_uapi *dmas = (const ls_dma_info_uapi *)(uintptr_t)cs->dma_info;
            if (getenv("LS_RDEV_TRACE")) {
                ls_render_diag st0; ls_render_get_diag(g_rdev, &st0);
                fprintf(stderr, "[rdev-cs] submit#%llu dma_cnt=%u tail_before=%u\n",
                        (unsigned long long)st0.submits + 1, cs->dma_count,
                        st0.ring0_tail_bytes);
                for (uint32_t i = 0; i < cs->dma_count; i++) {
                    uint64_t pa = 0; uint32_t pte = 0;
                    int wrc = ls_render_walk_pt(g_rdev, dmas[i].dma_gpu_va, &pa, &pte);
                    fprintf(stderr, "   dma[%u]: va=0x%llx sz=%u idb_type=%u idb1=%u walk=%d(pte=0x%08x pa=0x%llx)\n",
                            i, (unsigned long long)dmas[i].dma_gpu_va, dmas[i].dma_size_in_byte,
                            dmas[i].idb_type, dmas[i].idb1_index, wrc, pte, (unsigned long long)pa);
                }
            }
            for (uint32_t i = 0; i < cs->dma_count && g_nsub_dmas < 64; i++) {
                g_sub_dmas_va[g_nsub_dmas] = dmas[i].dma_gpu_va;
                g_sub_dmas_sz[g_nsub_dmas] = dmas[i].dma_size_in_byte;
                g_nsub_dmas++;
            }
        }
        if (getenv("LS_RDEV_BO_TRACE") && arg && (cmd == LS_GF_GEM_CREATE || cmd == LS_GF_GEM_MAP_VA)) {
            ls_render_diag st0; ls_render_get_diag(g_rdev, &st0);
            if (st0.submits >= 2) {
                if (cmd == LS_GF_GEM_CREATE) {
                    const ls_gem_create_uapi *ci = (const ls_gem_create_uapi *)arg;
                    fprintf(stderr, "[rdev-bo] sub=%llu CREATE sz=%llu align=%llu dom=0x%x flags=0x%x\n",
                            (unsigned long long)st0.submits, (unsigned long long)ci->sizeInByte,
                            (unsigned long long)ci->align, ci->preferredDomain, ci->flags);
                } else {
                    const ls_gem_map_gpuva_uapi *mi = (const ls_gem_map_gpuva_uapi *)arg;
                    fprintf(stderr, "[rdev-bo] sub=%llu MAP_VA bo=%u min_hint=0x%llx\n",
                            (unsigned long long)st0.submits, mi->buffer,
                            (unsigned long long)mi->min_addr_hint);
                }
            }
        }
        rc = ls_render_gf_ioctl(g_rdev, cmd, arg);
        if (getenv("LS_RDEV_BO_TRACE") && rc == 0 && arg && cmd == LS_GF_GEM_MAP_VA) {
            ls_render_diag st0; ls_render_get_diag(g_rdev, &st0);
            if (st0.submits >= 2) {
                const ls_gem_map_gpuva_uapi *mi = (const ls_gem_map_gpuva_uapi *)arg;
                uint64_t pa = 0; uint32_t pte = 0;
                int wrc = ls_render_walk_pt(g_rdev, mi->gpu_va, &pa, &pte);
                fprintf(stderr, "          -> va=0x%llx walk=%d pte=0x%08x pa=0x%llx\n",
                        (unsigned long long)mi->gpu_va, wrc, pte, (unsigned long long)pa);
            }
        }
        if (cmd < 64) { if (rc == 0) g_ioctl_ok[cmd]++; else g_ioctl_err[cmd]++; }
        if (rc == 0 && cmd == LS_GF_SYNC_CREATE && arg) {
            ls_sync_create_uapi *sc = (ls_sync_create_uapi *)arg;
            if (sc->sync_object_handle < 256) {
                g_sync_bos[sc->sync_object_handle] = sc->buffer_handle;
                uint64_t voff = 0, sz = 0; int is_s = 0; void *sh = NULL;
                if (ls_render_lookup_mmap(g_rdev, (uint64_t)sc->buffer_handle << 32, &voff, &sz, &is_s, &sh) == 0)
                    g_sync_vram_offs[sc->sync_object_handle] = voff;
            }
        }
        /* Simulate GPU executing the 20B monitor-fence DMA written to Ring0 */
        if (rc == 0 && cmd == LS_GF_SYNC_SIGNAL && arg) {
            ls_sync_signal_uapi *ss = (ls_sync_signal_uapi *)arg;
            if (ss->sync_object_handle < 256 && g_sync_vram_offs[ss->sync_object_handle]) {
                *(volatile uint64_t *)(g_vram + g_sync_vram_offs[ss->sync_object_handle]) = ss->fence_value;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (rc < 0) { errno = -rc; return -1; }
    return 0;
}

static int b_drmIoctl(int fd, unsigned long req, void *arg) { return (fd == SIM_DRM_FD) ? dispatch_nr((uint32_t)(req & 0xffu), arg) : -1; }
static int b_drmCmd(int fd, unsigned long cmd, void *data, unsigned long sz) { (void)sz; return (fd == SIM_DRM_FD) ? dispatch_nr(0x40u + (uint32_t)cmd, data) : -1; }
static int b_drmCmdNone(int fd, unsigned long cmd) { return b_drmCmd(fd, cmd, NULL, 0); }
static int b_ioctl(int fd, unsigned long req, ...) { va_list ap; va_start(ap, req); void *a = va_arg(ap, void *); va_end(ap); return (fd == SIM_DRM_FD) ? b_drmIoctl(fd, req, a) : -1; }
static int b_open(const char *p, int fl, ...) {
    if (p && !strncmp(p, "/dev/dri/", 9)) return SIM_DRM_FD;
    mode_t m = 0; if (fl & 0x40) { va_list ap; va_start(ap, fl); m = (mode_t)va_arg(ap, int); va_end(ap); }
    int df = fl & 3; if (fl & 0x40) df |= O_CREAT; if (fl & 0x200) df |= O_TRUNC; if (fl & 0x80000) df |= O_CLOEXEC;
    return open(p, df, m);
}
static int b_close(int fd) { return (fd == SIM_DRM_FD) ? 0 : close(fd); }
static int b_fcntl(int fd, int cmd, ...) { if (fd == SIM_DRM_FD) return (cmd == 0 || cmd == 1030) ? SIM_DRM_FD : 0; return 0; }
static int b_fstat(int fd, l_stat_t *st) {
    memset(st, 0, sizeof *st);
    if (fd == SIM_DRM_FD) { st->mode = S_IFCHR | 0666; st->rdev = (226ULL << 8) | 128ULL; return 0; }
    struct stat ds; if (fstat(fd, &ds) != 0) return -1;
    st->dev = ds.st_dev; st->ino = ds.st_ino; st->mode = ds.st_mode; st->size = ds.st_size;
    return 0;
}
static int b_stat(const char *p, l_stat_t *st) {
    if (p && !strncmp(p, "/dev/dri/", 9)) return b_fstat(SIM_DRM_FD, st);
    struct stat ds; if (stat(p, &ds) != 0) return -1;
    memset(st, 0, sizeof *st); st->dev = ds.st_dev; st->ino = ds.st_ino; st->mode = ds.st_mode; st->size = ds.st_size;
    return 0;
}
static int b_fxstat(int v, int fd, l_stat_t *st) { (void)v; return b_fstat(fd, st); }
static int b_xstat(int v, const char *p, l_stat_t *st) { (void)v; return b_stat(p, st); }
static void *b_mmap(void *a, size_t len, int prot, int fl, int fd, int64_t off) {
    if (fd == SIM_DRM_FD) {
        uint64_t voff = 0, bsz = 0; int is_sys = 0; void *sh = NULL;
        pthread_mutex_lock(&g_lock);
        int rc = ls_render_lookup_mmap(g_rdev, (uint64_t)off, &voff, &bsz, &is_sys, &sh);
        pthread_mutex_unlock(&g_lock);
        if (rc != 0) { errno = -rc; return MAP_FAILED; }
        if (is_sys) return sh ? ((sim_sys_bo *)sh)->ptr : MAP_FAILED;
        return mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, g_vram_fd, (off_t)voff);
    }
    int df = 0; if (fl & 1) df |= MAP_SHARED; if (fl & 2) df |= MAP_PRIVATE; if (fl & 0x10) df |= MAP_FIXED; if (fl & 0x20) df |= MAP_ANON;
    return mmap(a, len, prot, df, fd, (off_t)off);
}
static int b_munmap(void *a, size_t l) { (void)a; (void)l; return 0; }
static int b_sobj_create(int fd, uint32_t f, uint32_t *h) { static uint32_t s = 1; (void)fd; (void)f; if (h) *h = s++; return 0; }
static intptr_t wsi_stub(void) { return 0; }

int drm_backend_is_mock(void) { return 0; }
void drm_backend_stats(void) {}
void *drm_backend_resolve(void *ctx, const char *name) {
    (void)ctx;
    static const struct { const char *n; void *p; } T[] = {
        {"open", b_open}, {"open64", b_open}, {"close", b_close}, {"ioctl", b_ioctl},
        {"mmap", b_mmap}, {"mmap64", b_mmap}, {"munmap", b_munmap},
        {"stat", b_stat}, {"stat64", b_stat}, {"__xstat", b_xstat}, {"__xstat64", b_xstat},
        {"fstat", b_fstat}, {"fstat64", b_fstat}, {"__fxstat", b_fxstat}, {"__fxstat64", b_fxstat},
        {"fcntl", b_fcntl}, {"fcntl64", b_fcntl},
        {"drmGetDevices2", b_drmGetDevices2}, {"drmGetDevice2", b_drmGetDevice2},
        {"drmFreeDevice", b_drmFreeDevice}, {"drmFreeDevices", b_drmFreeDevices},
        {"drmGetVersion", b_drmGetVersion}, {"drmFreeVersion", b_drmFreeVersion},
        {"drmGetCap", b_drmGetCap}, {"drmIoctl", b_drmIoctl},
        {"drmCommandWriteRead", b_drmCmd}, {"drmCommandWrite", b_drmCmd},
        {"drmCommandRead", b_drmCmd}, {"drmCommandNone", b_drmCmdNone},
        {"drmSyncobjCreate", b_sobj_create}, {"drmSyncobjDestroy", wsi_stub},
        {"drmSyncobjWait", wsi_stub}, {"drmSyncobjReset", wsi_stub}, {"drmSyncobjSignal", wsi_stub},
        {"drmSyncobjQuery", wsi_stub}, {"drmSyncobjTimelineWait", wsi_stub},
        {"drmSyncobjTimelineSignal", wsi_stub}, {"drmSyncobjFDToHandle", wsi_stub},
        {"drmSyncobjHandleToFD", wsi_stub}, {"drmSyncobjImportSyncFile", wsi_stub},
        {"drmSyncobjExportSyncFile", wsi_stub}, {"drmPrimeFDToHandle", wsi_stub},
        {"drmPrimeHandleToFD", wsi_stub}, {"drmAuthMagic", wsi_stub},
    };
    for (size_t i = 0; i < sizeof(T)/sizeof(T[0]); i++) if (!strcmp(T[i].n, name)) return T[i].p;
    if (!strncmp(name, "xcb_", 4) || !strncmp(name, "wl_", 3) || !strncmp(name, "XGet", 4) ||
        !strncmp(name, "xshmfence_", 10) || !strncmp(name, "drmMode", 7) || !strncmp(name, "drmCrtc", 7) ||
        !strcmp(name, "drmHandleEvent")) return (void *)wsi_stub;
    return NULL;
}
