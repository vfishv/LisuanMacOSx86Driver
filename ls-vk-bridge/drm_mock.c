/*
 * drm_mock.c - Stage 0 mock libdrm + Lisuan GF_* DRM ioctl shim for macOS elfhost.
 *
 * Lets libvulkan_gf.so enumerate a simulated Lisuan 7G100 (4c54:5006) GPU,
 * allocate/map mock GEM buffers, create contexts/sync objects, query all Vulkan
 * capabilities/extensions, and invoke libSC.so to compile SPIR-V -> G100 ISA
 * completely offline in macOS userspace (0 reboots, 0 kernel code).
 */
#include "drm_mock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MOCK_DRM_FD 777

/* ---- Standard Linux libdrm ABI structs (xf86drm.h) ---- */
typedef struct { uint16_t domain; uint8_t bus, dev, func; } l_drmPciBusInfo;
typedef struct { uint16_t vendor_id, device_id, subvendor_id, subdevice_id; uint8_t revision_id; } l_drmPciDeviceInfo;
typedef struct {
    char **nodes;
    int available_nodes;
    int bustype;
    union { l_drmPciBusInfo *pci; void *p; } businfo;
    union { l_drmPciDeviceInfo *pci; void *p; } deviceinfo;
} l_drmDevice;

typedef struct {
    int version_major, version_minor, version_patchlevel;
    int name_len; char *name;
    int date_len; char *date;
    int desc_len; char *desc;
} l_drmVersion;

typedef struct {
    uint64_t dev, ino, nlink;
    uint32_t mode, uid, gid, pad0;
    uint64_t rdev;
    int64_t size, blksize, blocks;
    struct timespec atim, mtim, ctim;
    int64_t reserved[3];
} l_stat_t;

/* ---- Lisuan UAPI structs (exact match to umd_kmd_share.h & lisuan_drm.h) ---- */
typedef struct {
    uint64_t size;
    uint32_t flags;
    uint32_t pad;
} ls_segment_desc;

typedef struct {
    uint32_t device_id;
    uint32_t vendor_id;
    uint32_t chip_id;
    uint32_t driver_model;
    uint64_t pfn_get_cmodel_info;
    uint32_t local_heap_alignment;
    uint32_t pcie_heap_alignment;
    uint32_t seg_count;
    ls_segment_desc seg_descriptors[4];
    uint64_t gpuva_start;
    uint64_t gpuva_size;
    uint64_t gpuva_bypass_start;
    uint64_t gpuva_bypass_size;
    uint32_t dma_buffer_private_data_size;
    uint32_t gpc_slc_mask;
    uint32_t mhb_num;
    uint32_t cl_size;
    uint32_t luid_low;
    uint32_t luid_high;
    uint32_t is_virtual;
    uint32_t virtfn_id;
    uint32_t enable_new_auto_clear;
    uint32_t msaa_2x_enable;
    uint32_t pcie_gen;
    uint32_t pci_domain;
    uint32_t pci_bus;
    uint32_t pci_dev;
    uint32_t pci_func;
    uint32_t reserve[7];
} ls_adapter_info;

typedef struct {
    uint64_t sizeInByte;
    uint64_t align;
    uint32_t priority;
    uint32_t buffer;
    uint32_t compressFormat;
    uint32_t is_present;
    uint32_t is_tiled;
    uint32_t usage_hint;
    uint32_t preferredDomain;
    uint32_t flags;
} ls_gem_create_info;

typedef struct {
    uint64_t map_offset;
    uint64_t map_size;
    uint64_t min_addr_hint;
    uint64_t max_addr_hint;
    uint64_t driver_protection;
    uint32_t protection_flag;
    uint32_t buffer;
    uint64_t gpu_va;
} ls_gem_map_gpuva_info;

typedef struct {
    uint32_t buffer;
    uint32_t pad;
    uint64_t offset;
    uint32_t fault_map;
    uint32_t premap_num;
} ls_gem_map_offset_info;

typedef struct {
    uint32_t ring_buffer;
    uint32_t gpu_device;
    uint32_t priority;
    uint32_t type;
    uint32_t flag;
    uint32_t context;
} ls_ctx_alloc_info;

typedef struct {
    uint32_t ring_buffer;
    uint32_t sync_object_handle;
    uint64_t gpu_va;
    uint64_t virtual_address;
    uint32_t buffer_handle;
    uint32_t pad;
} ls_sync_create_info;

typedef struct {
    uint64_t base, min, max, size_in_bytes, driver_protection;
    uint64_t paging_fence_value;
    uint64_t virtual_address;
} ls_reserve_gpuva;

typedef struct {
    uint32_t query_segment;
    uint64_t current_usage;
    uint64_t budget;
} ls_query_vram_info;

/* ---- Mock GEM/VA/Sync state ---- */
#define MAX_MOCK_BOS 2048
typedef struct {
    int used;
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    uint64_t mmap_off;
    void    *cpu_ptr;
} mock_bo;

static mock_bo g_bos[MAX_MOCK_BOS];
static uint32_t g_next_handle = 1;
static uint32_t g_next_ctx    = 1;
static uint32_t g_next_sync   = 1;
static uint32_t g_next_sobj   = 1;
static uint64_t g_next_gpuva  = 0x100000000ULL;
static uint64_t g_next_moff   = 0x10000000ULL;
static uint64_t g_ioctl_counts[128];
static int g_verbose = -1;

#define DLOG(...) do { \
    if (g_verbose < 0) g_verbose = getenv("DRM_MOCK_TRACE") != NULL; \
    if (g_verbose) fprintf(stderr, "[drm_mock] " __VA_ARGS__); \
} while (0)

static mock_bo *find_bo(uint32_t h) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) if (g_bos[i].used && g_bos[i].handle == h) return &g_bos[i];
    return NULL;
}
static mock_bo *find_bo_by_off(uint64_t off) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) if (g_bos[i].used && g_bos[i].mmap_off == off) return &g_bos[i];
    return NULL;
}
static mock_bo *alloc_bo(uint64_t size) {
    if (size < 4096) size = 4096;
    size = (size + 4095ULL) & ~4095ULL;
    for (int i = 0; i < MAX_MOCK_BOS; i++) {
        if (!g_bos[i].used) {
            mock_bo *b = &g_bos[i];
            memset(b, 0, sizeof *b);
            b->used = 1;
            b->handle = g_next_handle++;
            b->size = size;
            b->mmap_off = g_next_moff;
            g_next_moff += (size + 0xffffULL) & ~0xffffULL;
            b->cpu_ptr = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (b->cpu_ptr == MAP_FAILED) b->cpu_ptr = calloc(1, (size_t)size);
            return b;
        }
    }
    return NULL;
}

static uint64_t alloc_va(uint64_t size, uint64_t min_hint) {
    if (size < 4096) size = 4096;
    size = (size + 65535ULL) & ~65535ULL;
    if (min_hint > g_next_gpuva) g_next_gpuva = (min_hint + 65535ULL) & ~65535ULL;
    uint64_t va = g_next_gpuva;
    g_next_gpuva += size;
    return va;
}

static mock_bo *find_bo_by_va(uint64_t va, uint64_t *off_out) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) {
        if (g_bos[i].used && g_bos[i].gpu_va && va >= g_bos[i].gpu_va && va < g_bos[i].gpu_va + g_bos[i].size) {
            if (off_out) *off_out = va - g_bos[i].gpu_va;
            return &g_bos[i];
        }
    }
    return NULL;
}

typedef struct {
    uint64_t gpu_va;
    uint32_t size;
    uint32_t idb1_index;
} ls_dma_info;

typedef struct {
    uint32_t context;
    uint32_t dma_count;
    uint32_t dma_flag;
    uint32_t pad;
    uint64_t dma_info;
} ls_submit_cmd_head;

static int handle_gf_ioctl(unsigned nr, void *arg) {
    if (nr < 128) g_ioctl_counts[nr]++;
    switch (nr) {
    case 0x0c: { /* GF_QUERY_CARD_INFO */
        ls_adapter_info *ai = (ls_adapter_info *)arg;
        memset(ai, 0, sizeof *ai);
        ai->vendor_id = 0x4c54;
        ai->device_id = 0x5006;
        ai->chip_id   = 0x5000;
        ai->local_heap_alignment = 64 * 1024;
        ai->pcie_heap_alignment  = 4096;
        ai->seg_count = 3;
        /* seg 0: cpu-visible VRAM (256 MiB) */
        ai->seg_descriptors[0].size  = 256ULL * 1024 * 1024;
        ai->seg_descriptors[0].flags = 0x2; /* cpu_visible */
        /* seg 1: non-cpu-visible VRAM (11.75 GiB) */
        ai->seg_descriptors[1].size  = (12ULL * 1024 - 256ULL) * 1024 * 1024;
        ai->seg_descriptors[1].flags = 0x0;
        /* seg 2: PCIe system memory (16 GiB) */
        ai->seg_descriptors[2].size  = 16ULL * 1024 * 1024 * 1024;
        ai->seg_descriptors[2].flags = 0x7; /* aperture | cpu_visible | cache_coherent */
        ai->gpuva_start        = 0;
        ai->gpuva_size         = 1ULL << 40;
        ai->gpuva_bypass_start = 0x300000000ULL;
        ai->gpuva_bypass_size  = 12ULL * 1024 * 1024 * 1024;
        ai->dma_buffer_private_data_size = 0x8000;
        ai->gpc_slc_mask = 0xFFFFFF;
        ai->mhb_num      = 6;
        ai->cl_size      = 3;
        ai->luid_low     = 0x4c545006;
        ai->luid_high    = 0x00000001;
        ai->msaa_2x_enable = 1;
        ai->pcie_gen     = 4;
        ai->pci_domain   = 0;
        ai->pci_bus      = 1;
        ai->pci_dev      = 0;
        ai->pci_func     = 0;
        DLOG("GF_QUERY_CARD_INFO -> 4c54:5006 chip=0x5000 slc=0xFFFFFF mhb=6\n");
        return 0;
    }
    case 0x00: { /* GF_GEM_CREATE */
        ls_gem_create_info *ci = (ls_gem_create_info *)arg;
        mock_bo *b = alloc_bo(ci->sizeInByte);
        if (!b) { errno = ENOMEM; return -1; }
        ci->buffer = b->handle;
        DLOG("GF_GEM_CREATE size=%llu -> handle=%u\n", (unsigned long long)ci->sizeInByte, b->handle);
        return 0;
    }
    case 0x01: { /* GF_GEM_MAP_VA (map_size is in 4K pages!) */
        ls_gem_map_gpuva_info *mi = (ls_gem_map_gpuva_info *)arg;
        mock_bo *b = find_bo(mi->buffer);
        uint64_t sz = mi->map_size ? (mi->map_size * 4096ULL) : (b ? b->size : 65536ULL);
        uint64_t va = alloc_va(sz, mi->min_addr_hint);
        if (b) b->gpu_va = va;
        mi->gpu_va = va;
        DLOG("GF_GEM_MAP_VA handle=%u pages=%llu (%llu B) -> va=0x%llx\n", mi->buffer, (unsigned long long)mi->map_size, (unsigned long long)sz, (unsigned long long)va);
        return 0;
    }
    case 0x08: /* GF_GEM_FREE_VA */
    case 0x02: /* GF_GEM_MAKE_RESIDENT */
    case 0x04: /* GF_CTX_FREE */
    case 0x07: /* GF_SYNC_SIGNAL */
    case 0x09: /* GF_SYNC_WAIT */
    case 0x0a: /* GF_SYNC_DESTROY */
    case 0x10: /* GF_UPDATE_GPUVA */
        DLOG("GF_IOCTL 0x%02x -> ok (stub)\n", nr);
        return 0;
    case 0x06: { /* GF_CS - real G100 command submission! */
        ls_submit_cmd_head *cs = (ls_submit_cmd_head *)arg;
        const ls_dma_info *dmas = (const ls_dma_info *)(uintptr_t)cs->dma_info;
        printf("[drm_mock] >>> GF_CS submit: ctx=%u dma_count=%u flag=0x%x\n",
               cs->context, cs->dma_count, cs->dma_flag);
        for (uint32_t i = 0; i < cs->dma_count && i < 8 && dmas; i++) {
            uint64_t off = 0;
            mock_bo *b = find_bo_by_va(dmas[i].gpu_va, &off);
            printf("[drm_mock]     dma[%u]: gpu_va=0x%llx size=%u B idb1=%u",
                   i, (unsigned long long)dmas[i].gpu_va, dmas[i].size, dmas[i].idb1_index);
            if (b && b->cpu_ptr && off + 4 <= b->size) {
                const uint32_t *dw = (const uint32_t *)((const uint8_t *)b->cpu_ptr + off);
                uint32_t n = dmas[i].size / 4;
                if (n > 8) n = 8;
                printf("  first_dwords:");
                for (uint32_t k = 0; k < n; k++) printf(" %08x", dw[k]);
            }
            printf("\n");
        }
        return 0;
    }
    case 0x03: { /* GF_CTX_ALLOC */
        ls_ctx_alloc_info *ca = (ls_ctx_alloc_info *)arg;
        ca->context = g_next_ctx++;
        DLOG("GF_CTX_ALLOC rb=%u -> ctx=%u\n", ca->ring_buffer, ca->context);
        return 0;
    }
    case 0x05: { /* GF_SYNC_CREATE */
        ls_sync_create_info *sc = (ls_sync_create_info *)arg;
        mock_bo *b = alloc_bo(4096);
        sc->sync_object_handle = g_next_sync++;
        sc->buffer_handle = b ? b->handle : 0;
        sc->gpu_va = alloc_va(4096, 0);
        sc->virtual_address = (uint64_t)(uintptr_t)(b ? b->cpu_ptr : NULL);
        DLOG("GF_SYNC_CREATE rb=%u -> sync=%u buf=%u\n", sc->ring_buffer, sc->sync_object_handle, sc->buffer_handle);
        return 0;
    }
    case 0x0b: { /* GF_GEM_MAP_OFFSET */
        ls_gem_map_offset_info *mo = (ls_gem_map_offset_info *)arg;
        mock_bo *b = find_bo(mo->buffer);
        if (!b) { errno = ENOENT; return -1; }
        mo->offset = b->mmap_off;
        DLOG("GF_GEM_MAP_OFFSET handle=%u -> off=0x%llx\n", mo->buffer, (unsigned long long)mo->offset);
        return 0;
    }
    case 0x0f: { /* GF_RESERVE_GPUVA */
        ls_reserve_gpuva *rv = (ls_reserve_gpuva *)arg;
        rv->virtual_address = rv->base ? rv->base : alloc_va(rv->size_in_bytes, rv->min);
        rv->paging_fence_value = 1;
        DLOG("GF_RESERVE_GPUVA sz=%llu -> va=0x%llx\n", (unsigned long long)rv->size_in_bytes, (unsigned long long)rv->virtual_address);
        return 0;
    }
    case 0x13: { /* GF_QUERY_VRAM_INFO */
        ls_query_vram_info *vi = (ls_query_vram_info *)arg;
        vi->current_usage = 64ULL * 1024 * 1024;
        vi->budget = 11ULL * 1024 * 1024 * 1024;
        return 0;
    }
    case 0x11: { /* GF_QUERY_CLOCK_CALIBRATION */
        uint64_t *p = (uint64_t *)arg;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        p[1] = ns / 10; p[2] = ns; p[3] = ns;
        return 0;
    }
    case 0x0d: /* GF_GET_CELLINDEX */
    case 0x0e: /* GF_GEM_QUERY_INFOS */
    case 0x12: /* GF_GET_KMDFMT */
    case 0x14: /* GF_GEM_IS_BUSY */
    case 0x15: /* GF_ALLOC_CELL_INDEX */
        DLOG("GF_IOCTL 0x%02x -> 0\n", nr);
        return 0;
    default:
        DLOG("GF_IOCTL UNKNOWN 0x%02x -> 0\n", nr);
        return 0;
    }
}

/* ---- libdrm shims ---- */
static l_drmDevice *make_mock_device(void) {
    l_drmDevice *d = calloc(1, sizeof *d);
    d->nodes = calloc(3, sizeof(char *));
    d->nodes[0] = strdup("/dev/dri/card0");
    d->nodes[2] = strdup("/dev/dri/renderD128");
    d->available_nodes = (1 << 0) | (1 << 2); /* PRIMARY | RENDER */
    d->bustype = 0; /* DRM_BUS_PCI */
    d->businfo.pci = calloc(1, sizeof(l_drmPciBusInfo));
    d->businfo.pci->domain = 0; d->businfo.pci->bus = 1; d->businfo.pci->dev = 0; d->businfo.pci->func = 0;
    d->deviceinfo.pci = calloc(1, sizeof(l_drmPciDeviceInfo));
    d->deviceinfo.pci->vendor_id = 0x4c54;
    d->deviceinfo.pci->device_id = 0x5006;
    d->deviceinfo.pci->subvendor_id = 0x4c54;
    d->deviceinfo.pci->subdevice_id = 0x5006;
    d->deviceinfo.pci->revision_id = 0x01;
    return d;
}

static int m_drmGetDevices2(uint32_t flags, l_drmDevice **devices, int max_devices) {
    (void)flags;
    DLOG("drmGetDevices2(max=%d) -> 1 (4c54:5006)\n", max_devices);
    if (!devices || max_devices <= 0) return 1;
    devices[0] = make_mock_device();
    return 1;
}
static int m_drmGetDevice2(int fd, uint32_t flags, l_drmDevice **device) {
    (void)fd; (void)flags;
    DLOG("drmGetDevice2(fd=%d) -> 0\n", fd);
    if (device) *device = make_mock_device();
    return 0;
}
static void m_drmFreeDevice(l_drmDevice **dp) {
    if (!dp || !*dp) return;
    l_drmDevice *d = *dp;
    if (d->nodes) { free(d->nodes[0]); free(d->nodes[1]); free(d->nodes[2]); free(d->nodes); }
    free(d->businfo.pci); free(d->deviceinfo.pci); free(d);
    *dp = NULL;
}
static void m_drmFreeDevices(l_drmDevice **devs, int count) {
    for (int i = 0; i < count; i++) m_drmFreeDevice(&devs[i]);
}
static l_drmVersion *m_drmGetVersion(int fd) {
    (void)fd;
    l_drmVersion *v = calloc(1, sizeof *v);
    v->version_major = 2; v->version_minor = 62; v->version_patchlevel = 0;
    v->name = strdup("gf"); v->name_len = 2;
    v->date = strdup("20260507"); v->date_len = 8;
    v->desc = strdup("Lisuan G100 Mock DRM"); v->desc_len = 20;
    DLOG("drmGetVersion(fd=%d) -> gf 2.62.0\n", fd);
    return v;
}
static void m_drmFreeVersion(l_drmVersion *v) {
    if (!v) return;
    free(v->name); free(v->date); free(v->desc); free(v);
}
static int m_drmGetCap(int fd, uint64_t cap, uint64_t *val) {
    (void)fd;
    /* DRM_CAP_SYNCOBJ=0x13, DRM_CAP_SYNCOBJ_TIMELINE=0x14, DRM_CAP_PRIME=0x5 */
    if (val) *val = (cap == 0x13 || cap == 0x14 || cap == 0x5) ? 1 : 0;
    DLOG("drmGetCap(cap=0x%llx) -> %llu\n", (unsigned long long)cap, val ? (unsigned long long)*val : 0ULL);
    return 0;
}
static int m_drmIoctl(int fd, unsigned long req, void *arg) {
    unsigned type = (unsigned)((req >> 8) & 0xff);
    unsigned nr   = (unsigned)(req & 0xff);
    if (type == 'd' && nr >= 0x40) return handle_gf_ioctl(nr - 0x40, arg);
    if (type == 'd' && nr == 0x09) { /* DRM_IOCTL_GEM_CLOSE */
        uint32_t h = arg ? *(uint32_t *)arg : 0;
        mock_bo *b = find_bo(h);
        if (b) { if (b->cpu_ptr) munmap(b->cpu_ptr, (size_t)b->size); b->used = 0; }
        return 0;
    }
    DLOG("drmIoctl(fd=%d, type='%c', nr=0x%02x) -> 0\n", fd, (char)type, nr);
    return 0;
}
static int m_drmCommandWriteRead(int fd, unsigned long cmd_idx, void *data, unsigned long size) {
    (void)fd; (void)size;
    return handle_gf_ioctl((unsigned)cmd_idx, data);
}
static int m_drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    (void)fd; (void)flags; if (handle) *handle = g_next_sobj++; return 0;
}
static int m_drmSyncobjDestroy(int fd, uint32_t handle) { (void)fd; (void)handle; return 0; }
static int m_drmSyncobjZero(void) { return 0; }

/* ---- Mock fd interceptors for open/close/ioctl/mmap/fstat ---- */
static int m_open(const char *p, int fl, ...) {
    if (p && !strncmp(p, "/dev/dri/", 9)) {
        DLOG("open(%s) -> MOCK_DRM_FD (%d)\n", p, MOCK_DRM_FD);
        return MOCK_DRM_FD;
    }
    va_list ap; va_start(ap, fl); int mode = (fl & 0x40) ? va_arg(ap, int) : 0; va_end(ap);
    int m = fl & 3;
    if (fl & 0x40) m |= O_CREAT;
    if (fl & 0x80) m |= O_EXCL;
    if (fl & 0x200) m |= O_TRUNC;
    if (fl & 0x400) m |= O_APPEND;
    if (fl & 0x800) m |= O_NONBLOCK;
    if (fl & 0x80000) m |= O_CLOEXEC;
    return open(p, m, mode);
}
static int m_close(int fd) {
    if (fd == MOCK_DRM_FD) return 0;
    return close(fd);
}
static int m_ioctl(int fd, unsigned long req, ...) {
    va_list ap; va_start(ap, req); void *arg = va_arg(ap, void *); va_end(ap);
    if (fd == MOCK_DRM_FD) return m_drmIoctl(fd, req, arg);
    errno = ENOTTY; return -1;
}
static void *m_mmap(void *a, size_t l, int prot, int fl, int fd, off_t off) {
    if (fd == MOCK_DRM_FD) {
        mock_bo *b = find_bo_by_off((uint64_t)off);
        if (b && b->cpu_ptr) {
            DLOG("mmap(MOCK_DRM_FD, off=0x%llx, len=%zu) -> %p\n", (unsigned long long)off, l, b->cpu_ptr);
            return b->cpu_ptr;
        }
        return mmap(a, l, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    }
    int m = fl & (MAP_SHARED | MAP_PRIVATE | MAP_FIXED);
    if (fl & 0x20) m |= MAP_ANON;
    if (fl & 0x4000) m |= MAP_NORESERVE;
    return mmap(a, l, prot, m, fd, off);
}
static int m_munmap(void *a, size_t l) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) if (g_bos[i].used && g_bos[i].cpu_ptr == a) return 0;
    return munmap(a, l);
}
static int m_stat_common(const char *p, l_stat_t *o) {
    if (p && !strncmp(p, "/dev/dri/", 9)) {
        memset(o, 0, sizeof *o);
        o->mode = S_IFCHR | 0666;
        o->rdev = (226ULL << 8) | (strstr(p, "renderD") ? 128ULL : 0ULL);
        DLOG("stat(%s) -> mock chr 226:%llu\n", p, (unsigned long long)(o->rdev & 0xff));
        return 0;
    }
    struct stat s;
    if (stat(p, &s)) return -1;
    memset(o, 0, sizeof *o);
    o->dev = (uint64_t)s.st_dev; o->ino = s.st_ino; o->nlink = s.st_nlink; o->mode = s.st_mode;
    o->uid = s.st_uid; o->gid = s.st_gid; o->rdev = (uint64_t)s.st_rdev; o->size = s.st_size;
    o->blksize = s.st_blksize; o->blocks = s.st_blocks;
    o->atim = s.st_atimespec; o->mtim = s.st_mtimespec; o->ctim = s.st_ctimespec;
    return 0;
}
static int m_xstat(int v, const char *p, l_stat_t *o) { (void)v; return m_stat_common(p, o); }
static int m_fstat_common(int fd, l_stat_t *o) {
    if (fd == MOCK_DRM_FD) {
        memset(o, 0, sizeof *o);
        o->mode = S_IFCHR | 0666;
        o->rdev = (226ULL << 8) | 128ULL; /* Linux DRM major 226, renderD128 */
        return 0;
    }
    struct stat s;
    if (fstat(fd, &s)) return -1;
    memset(o, 0, sizeof *o);
    o->dev = (uint64_t)s.st_dev; o->ino = s.st_ino; o->nlink = s.st_nlink; o->mode = s.st_mode;
    o->uid = s.st_uid; o->gid = s.st_gid; o->rdev = (uint64_t)s.st_rdev; o->size = s.st_size;
    o->blksize = s.st_blksize; o->blocks = s.st_blocks;
    o->atim = s.st_atimespec; o->mtim = s.st_mtimespec; o->ctim = s.st_ctimespec;
    return 0;
}
static int m_fxstat(int v, int fd, l_stat_t *o) { (void)v; return m_fstat_common(fd, o); }
static int m_fcntl(int fd, int cmd, ...) {
    va_list ap; va_start(ap, cmd); long arg = va_arg(ap, long); va_end(ap);
    if (fd == MOCK_DRM_FD) {
        if (cmd == 1030 || cmd == 0) return MOCK_DRM_FD; /* F_DUPFD_CLOEXEC / F_DUPFD */
        return 0;
    }
    switch (cmd) {
    case 1: case 2: return fcntl(fd, cmd, (int)arg);
    case 3: return fcntl(fd, F_GETFL);
    case 1030: return fcntl(fd, F_DUPFD_CLOEXEC, (int)arg);
    default: return 0;
    }
}

/* Safe WSI stub (should never be called during offscreen Vulkan) */
static intptr_t wsi_stub(void) { return 0; }

static const struct { const char *name; void *addr; } g_drm[] = {
    {"open", (void *)m_open}, {"open64", (void *)m_open}, {"close", (void *)m_close},
    {"ioctl", (void *)m_ioctl}, {"mmap", (void *)m_mmap}, {"mmap64", (void *)m_mmap}, {"munmap", (void *)m_munmap},
    {"stat", (void *)m_stat_common}, {"stat64", (void *)m_stat_common},
    {"__xstat", (void *)m_xstat}, {"__xstat64", (void *)m_xstat},
    {"fstat", (void *)m_fstat_common}, {"fstat64", (void *)m_fstat_common},
    {"__fxstat", (void *)m_fxstat}, {"__fxstat64", (void *)m_fxstat},
    {"fcntl", (void *)m_fcntl}, {"fcntl64", (void *)m_fcntl},
    {"drmGetDevices2", (void *)m_drmGetDevices2}, {"drmGetDevice2", (void *)m_drmGetDevice2},
    {"drmFreeDevice", (void *)m_drmFreeDevice}, {"drmFreeDevices", (void *)m_drmFreeDevices},
    {"drmGetVersion", (void *)m_drmGetVersion}, {"drmFreeVersion", (void *)m_drmFreeVersion},
    {"drmGetCap", (void *)m_drmGetCap}, {"drmIoctl", (void *)m_drmIoctl},
    {"drmCommandWriteRead", (void *)m_drmCommandWriteRead},
    {"drmSyncobjCreate", (void *)m_drmSyncobjCreate}, {"drmSyncobjDestroy", (void *)m_drmSyncobjDestroy},
    {"drmSyncobjWait", (void *)m_drmSyncobjZero}, {"drmSyncobjReset", (void *)m_drmSyncobjZero},
    {"drmSyncobjSignal", (void *)m_drmSyncobjZero}, {"drmSyncobjQuery", (void *)m_drmSyncobjZero},
    {"drmSyncobjTimelineWait", (void *)m_drmSyncobjZero}, {"drmSyncobjTimelineSignal", (void *)m_drmSyncobjZero},
    {"drmSyncobjFDToHandle", (void *)m_drmSyncobjZero}, {"drmSyncobjHandleToFD", (void *)m_drmSyncobjZero},
    {"drmSyncobjImportSyncFile", (void *)m_drmSyncobjZero}, {"drmSyncobjExportSyncFile", (void *)m_drmSyncobjZero},
    {"drmPrimeFDToHandle", (void *)m_drmSyncobjZero}, {"drmPrimeHandleToFD", (void *)m_drmSyncobjZero},
    {"drmAuthMagic", (void *)m_drmSyncobjZero},
};

void *drm_mock_resolve(void *ctx, const char *name) {
    (void)ctx;
    for (size_t i = 0; i < sizeof g_drm / sizeof g_drm[0]; i++)
        if (!strcmp(g_drm[i].name, name)) return g_drm[i].addr;
    /* Stub Linux X11/Wayland/KMS-WSI symbols (unused in offscreen Metal-over-Vulkan) */
    if (!strncmp(name, "xcb_", 4) || !strncmp(name, "wl_", 3) ||
        !strncmp(name, "XGet", 4) || !strncmp(name, "xshmfence_", 10) ||
        !strncmp(name, "drmMode", 7) || !strncmp(name, "drmCrtc", 7) ||
        !strcmp(name, "drmHandleEvent")) {
        return (void *)wsi_stub;
    }
    return NULL;
}

void drm_mock_stats(void) {
    printf("=== Mock GF_* ioctl hit counts ===\n");
    for (unsigned i = 0; i < 64; i++)
        if (g_ioctl_counts[i]) printf("  GF_IOCTL 0x%02x : %llu calls\n", i, (unsigned long long)g_ioctl_counts[i]);
}
