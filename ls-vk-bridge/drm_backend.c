/*
 * drm_backend.c - Dual-mode libdrm & POSIX fd interceptor for libvulkan_lisuan.dylib.
 *
 * Mode 1 (default): Real macOS /dev/dri/renderD* passthrough to LsDRM.kext / NMDRM.
 *   - Discovers real PCI GPUs via /dev/dri/renderD128..143 + LS_DRM_IOCTL_GET_PCIINFO
 *   - Translates Linux x86-64 _IOC encodings <-> Darwin BSD _IOC encodings
 *   - Maps GEM buffers via LS_DRM_IOCTL_MMAP_BO / LS_DRM_IOCTL_MUNMAP_BO
 *   - Synthesizes Linux DRM major 226 in stat/fstat st_rdev for DRI device nodes
 *
 * Mode 2 (opt-in LS_VK_MOCK=1): Offline simulated Lisuan 7G100 (4c54:5006) backend
 *   for zero-reboot Vulkan ICD / shader compiler testing on macOS.
 */
#include "drm_backend.h"
#include "ls_drm_uapi.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

#define MOCK_DRM_FD 777

/* ---- Standard Linux x86-64 libdrm ABI structs (xf86drm.h) ---- */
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

/* ---- Lisuan UAPI structs (mock mode) ---- */
typedef struct { uint64_t size; uint32_t flags, pad; } ls_segment_desc;
typedef struct {
    uint32_t device_id, vendor_id, chip_id, driver_model;
    uint64_t pfn_get_cmodel_info;
    uint32_t local_heap_alignment, pcie_heap_alignment, seg_count;
    ls_segment_desc seg_descriptors[4];
    uint64_t gpuva_start, gpuva_size, gpuva_bypass_start, gpuva_bypass_size;
    uint32_t dma_buffer_private_data_size, gpc_slc_mask, mhb_num, cl_size;
    uint32_t luid_low, luid_high, is_virtual, virtfn_id;
    uint32_t enable_new_auto_clear, msaa_2x_enable, pcie_gen;
    uint32_t pci_domain, pci_bus, pci_dev, pci_func;
    uint32_t reserve[7];
} ls_adapter_info;

typedef struct {
    uint64_t sizeInByte, align;
    uint32_t priority, buffer, compressFormat, is_present, is_tiled, usage_hint, preferredDomain, flags;
} ls_gem_create_info;

typedef struct {
    uint64_t map_offset, map_size, min_addr_hint, max_addr_hint, driver_protection;
    uint32_t protection_flag, buffer;
    uint64_t gpu_va;
} ls_gem_map_gpuva_info;

typedef struct { uint32_t buffer, pad; uint64_t offset; uint32_t fault_map, premap_num; } ls_gem_map_offset_info;
typedef struct { uint32_t ring_buffer, gpu_device, priority, type, flag, context; } ls_ctx_alloc_info;
typedef struct { uint32_t ring_buffer, sync_object_handle; uint64_t gpu_va, virtual_address; uint32_t buffer_handle, pad; } ls_sync_create_info;
typedef struct { uint64_t base, min, max, size_in_bytes, driver_protection, paging_fence_value, virtual_address; } ls_reserve_gpuva;
typedef struct { uint32_t query_segment; uint64_t current_usage, budget; } ls_query_vram_info;
typedef struct { uint64_t gpu_va; uint32_t size, idb1_index; } ls_dma_info;
typedef struct { uint32_t context, dma_count, dma_flag, pad; uint64_t dma_info; } ls_submit_cmd_head;

/* ---- Global state ---- */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_trace = -1;

int drm_backend_is_mock(void) {
    const char *e = getenv("LS_VK_MOCK");
    return (e && e[0] == '1') ? 1 : 0;
}

#define DLOG(...) do { \
    if (g_trace < 0) g_trace = getenv("LS_VK_DRM_TRACE") != NULL; \
    if (g_trace) fprintf(stderr, "[ls-drm] " __VA_ARGS__); \
} while (0)

/* ---- Real DRM fd & mapping tracking ---- */
#define MAX_REAL_FDS 64
typedef struct {
    int used;
    int fd;
    int minor; /* 0..15 for cardN, 128..143 for renderDN */
} real_drm_fd;

#define REAL_MAPS_INIT_CAP 4096
typedef struct {
    int used;
    int fd;
    void *addr;
    size_t size;
} real_drm_map;

static real_drm_fd   g_real_fds[MAX_REAL_FDS];
static real_drm_map *g_real_maps = NULL;
static size_t        g_real_maps_cap = 0;

static void real_maps_record_locked(int fd, void *addr, size_t size) {
    for (size_t i = 0; i < g_real_maps_cap; i++) {
        if (!g_real_maps[i].used) {
            g_real_maps[i].used = 1;
            g_real_maps[i].fd   = fd;
            g_real_maps[i].addr = addr;
            g_real_maps[i].size = size;
            return;
        }
    }
    size_t new_cap = g_real_maps_cap ? (g_real_maps_cap * 2) : REAL_MAPS_INIT_CAP;
    real_drm_map *nb = (real_drm_map *)realloc(g_real_maps, new_cap * sizeof(real_drm_map));
    if (!nb) return;
    memset(nb + g_real_maps_cap, 0, (new_cap - g_real_maps_cap) * sizeof(real_drm_map));
    size_t idx = g_real_maps_cap;
    g_real_maps     = nb;
    g_real_maps_cap = new_cap;
    g_real_maps[idx].used = 1;
    g_real_maps[idx].fd   = fd;
    g_real_maps[idx].addr = addr;
    g_real_maps[idx].size = size;
}

/* ---- Sandbox-safe IOKit IOAccelLsDRMClient synthetic fd transport ---- */
#define IOKIT_DRM_FD_BASE 10000
#define MAX_IOKIT_CONNS   16
#define MAX_IOKIT_FDS     64
typedef struct {
    int          used;
    int          refs;
    int          minor;
    io_connect_t conn;
} iokit_drm_conn;
typedef struct {
    int used;
    int conn_idx;
} iokit_drm_fd;

static iokit_drm_conn g_iokit_conns[MAX_IOKIT_CONNS];
static iokit_drm_fd   g_iokit_fds[MAX_IOKIT_FDS];

static int is_iokit_fd(int fd) {
    return fd >= IOKIT_DRM_FD_BASE && fd < IOKIT_DRM_FD_BASE + MAX_IOKIT_FDS;
}

static int iokit_lookup_fd(int fd, io_connect_t *conn_out, int *minor_out) {
    if (!is_iokit_fd(fd)) return 0;
    int idx = fd - IOKIT_DRM_FD_BASE;
    int found = 0;
    pthread_mutex_lock(&g_lock);
    if (g_iokit_fds[idx].used) {
        int ci = g_iokit_fds[idx].conn_idx;
        if (ci >= 0 && ci < MAX_IOKIT_CONNS && g_iokit_conns[ci].used) {
            if (conn_out)  *conn_out  = g_iokit_conns[ci].conn;
            if (minor_out) *minor_out = g_iokit_conns[ci].minor;
            found = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

static int ls_drm_marker_disabled(void) {
    return access("/Library/GPUBundles/ls-gpu-disabled", F_OK) == 0;
}

static int iokit_open_lsdrm(int minor) {
    if (ls_drm_marker_disabled()) {
        errno = ENODEV;
        return -1;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    const char *via = NULL;

    /* 1. Prefer LsVkAccel (IOAccelerator) with type 0x4C530001u so ALL macOS Seatbelt
     *    sandboxed apps (Safari, WeChat, NotificationCenter, WallpaperVideoExtension, etc.)
     *    are permitted by /System/Library/Sandbox/Profiles/system.sb:213 (iokit-connection "IOAccelerator"). */
    CFMutableDictionaryRef amatch = IOServiceMatching("LsVkAccel");
    if (amatch) {
        io_service_t asvc = IOServiceGetMatchingService(kIOMainPortDefault, amatch);
        if (asvc) {
            kern_return_t kr = IOServiceOpen(asvc, mach_task_self(), 0x4C530001u, &conn);
            IOObjectRelease(asvc);
            if (kr == KERN_SUCCESS && conn != IO_OBJECT_NULL) {
                via = "LsVkAccel(IOAccelerator)";
            } else {
                conn = IO_OBJECT_NULL;
                DLOG("IOServiceOpen(LsVkAccel, 0x4C530001) failed kr=0x%x, falling back to LsDRMDevice\n", (unsigned)kr);
            }
        }
    }

    /* 2. Fallback: direct LsDRMDevice (unsandboxed processes or older LsAccel/LsDRM) */
    if (conn == IO_OBJECT_NULL) {
        CFMutableDictionaryRef match = IOServiceMatching("LsDRMDevice");
        if (!match) { errno = ENOENT; return -1; }
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
        if (!svc) { errno = ENOENT; return -1; }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
            DLOG("IOServiceOpen(LsDRMDevice) failed kr=0x%x\n", (unsigned)kr);
            errno = EACCES;
            return -1;
        }
        via = "LsDRMDevice";
    }

    int fd_out = -1;
    pthread_mutex_lock(&g_lock);
    int ci = -1, fi = -1;
    for (int i = 0; i < MAX_IOKIT_CONNS; i++) if (!g_iokit_conns[i].used) { ci = i; break; }
    for (int i = 0; i < MAX_IOKIT_FDS;   i++) if (!g_iokit_fds[i].used)   { fi = i; break; }
    if (ci >= 0 && fi >= 0) {
        g_iokit_conns[ci] = (iokit_drm_conn){ 1, 1, minor >= 0 ? minor : 128, conn };
        g_iokit_fds[fi]   = (iokit_drm_fd){ 1, ci };
        fd_out = IOKIT_DRM_FD_BASE + fi;
    }
    pthread_mutex_unlock(&g_lock);
    if (fd_out < 0) { IOServiceClose(conn); errno = EMFILE; return -1; }
    DLOG("open via %s -> IOAccelLsDRMClient synth fd=%d minor=%d\n", via, fd_out, minor);
    return fd_out;
}

static int iokit_dup_fd(int fd) {
    if (!is_iokit_fd(fd)) { errno = EBADF; return -1; }
    int idx = fd - IOKIT_DRM_FD_BASE;
    int fd_out = -1;
    pthread_mutex_lock(&g_lock);
    if (g_iokit_fds[idx].used) {
        int ci = g_iokit_fds[idx].conn_idx;
        if (ci >= 0 && ci < MAX_IOKIT_CONNS && g_iokit_conns[ci].used) {
            for (int i = 0; i < MAX_IOKIT_FDS; i++) {
                if (!g_iokit_fds[i].used) {
                    g_iokit_fds[i] = (iokit_drm_fd){ 1, ci };
                    g_iokit_conns[ci].refs++;
                    fd_out = IOKIT_DRM_FD_BASE + i;
                    break;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (fd_out < 0) errno = EMFILE;
    return fd_out;
}

static int iokit_close_fd(int fd) {
    if (!is_iokit_fd(fd)) { errno = EBADF; return -1; }
    int idx = fd - IOKIT_DRM_FD_BASE;
    io_connect_t to_close = IO_OBJECT_NULL;
    pthread_mutex_lock(&g_lock);
    if (g_iokit_fds[idx].used) {
        int ci = g_iokit_fds[idx].conn_idx;
        g_iokit_fds[idx].used = 0;
        if (ci >= 0 && ci < MAX_IOKIT_CONNS && g_iokit_conns[ci].used) {
            if (--g_iokit_conns[ci].refs <= 0) {
                to_close = g_iokit_conns[ci].conn;
                g_iokit_conns[ci].used = 0;
            }
        }
    }
    for (size_t i = 0; i < g_real_maps_cap; i++) {
        if (g_real_maps[i].used && g_real_maps[i].fd == fd) g_real_maps[i].used = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if (to_close != IO_OBJECT_NULL) IOServiceClose(to_close);
    return 0;
}

static int iokit_ioctl(io_connect_t conn, unsigned long dreq, void *arg) {
    size_t sz = (size_t)((dreq >> 16) & IOCPARM_MASK);
    uint64_t in_cmd = (uint64_t)dreq;
    uint64_t out_err = 0;
    uint32_t out_cnt = 1;
    size_t out_sz = sz;
    kern_return_t kr = IOConnectCallMethod(conn, 0,
                                           &in_cmd, 1,
                                           (sz && arg) ? arg : NULL, sz,
                                           &out_err, &out_cnt,
                                           (sz && arg) ? arg : NULL, &out_sz);
    if (kr != KERN_SUCCESS) {
        errno = EIO;
        return -1;
    }
    if (out_err != 0) {
        errno = (int)out_err;
        return -1;
    }
    return 0;
}

static int parse_dri_minor(const char *path) {
    if (!path || strncmp(path, "/dev/dri/", 9)) return -1;
    const char *base = path + 9;
    if (!strncmp(base, "renderD", 7)) return atoi(base + 7);
    if (!strncmp(base, "card", 4))    return atoi(base + 4);
    return -1;
}

static void track_real_fd(int fd, int minor) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REAL_FDS; i++) {
        if (!g_real_fds[i].used || g_real_fds[i].fd == fd) {
            g_real_fds[i].used = 1;
            g_real_fds[i].fd = fd;
            g_real_fds[i].minor = minor;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static int lookup_real_fd(int fd, int *minor_out) {
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REAL_FDS; i++) {
        if (g_real_fds[i].used && g_real_fds[i].fd == fd) {
            if (minor_out) *minor_out = g_real_fds[i].minor;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

static void untrack_real_fd(int fd) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_REAL_FDS; i++) {
        if (g_real_fds[i].used && g_real_fds[i].fd == fd) g_real_fds[i].used = 0;
    }
    for (size_t i = 0; i < g_real_maps_cap; i++) {
        if (g_real_maps[i].used && g_real_maps[i].fd == fd) g_real_maps[i].used = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

/* Translate Linux x86-64 _IOC(dir, type, nr, size) -> Darwin BSD _IOC(dir, group, num, len) */
static unsigned long linux_ioc_to_darwin(unsigned long lreq) {
    unsigned ldir  = (unsigned)((lreq >> 30) & 3u);
    unsigned lsize = (unsigned)((lreq >> 16) & 0x3fffu);
    unsigned ltype = (unsigned)((lreq >> 8) & 0xffu);
    unsigned lnr   = (unsigned)(lreq & 0xffu);
    unsigned long ddir;
    switch (ldir) {
    case 0:  ddir = IOC_VOID;  break; /* Linux _IOC_NONE  -> Darwin IOC_VOID  */
    case 1:  ddir = IOC_IN;    break; /* Linux _IOC_WRITE -> Darwin IOC_IN    */
    case 2:  ddir = IOC_OUT;   break; /* Linux _IOC_READ  -> Darwin IOC_OUT   */
    default: ddir = IOC_INOUT; break; /* Linux _IOC_RW    -> Darwin IOC_INOUT */
    }
    return ddir | (((unsigned long)(lsize & IOCPARM_MASK)) << 16) | ((unsigned long)ltype << 8) | (unsigned long)lnr;
}

static int darwin_ioctl_retry(int fd, unsigned long dreq, void *arg) {
    io_connect_t conn = IO_OBJECT_NULL;
    if (iokit_lookup_fd(fd, &conn, NULL)) {
        int ret;
        do {
            ret = iokit_ioctl(conn, dreq, arg);
        } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
        return ret;
    }
    int ret;
    do {
        ret = ioctl(fd, dreq, arg);
    } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
    return ret;
}

/* ---- Mock GEM/VA/Sync state (active only when LS_VK_MOCK=1) ---- */
#define MAX_MOCK_BOS 2048
typedef struct {
    int used;
    uint32_t handle;
    uint64_t size;
    uint64_t gpu_va;
    uint64_t mmap_off;
    void    *cpu_ptr;
} mock_bo;

static mock_bo  g_bos[MAX_MOCK_BOS];
static uint32_t g_next_handle = 1;
static uint32_t g_next_ctx    = 1;
static uint32_t g_next_sync   = 1;
static uint32_t g_next_sobj   = 1;
#define MAX_MOCK_SYNCS 128
static struct { uint32_t handle; uint32_t bo_handle; } g_mock_syncs[MAX_MOCK_SYNCS];
static uint64_t g_next_gpuva  = 0x100000000ULL;
static uint64_t g_next_moff   = 0x10000000ULL;
static uint64_t g_ioctl_counts[128];

static mock_bo *mock_find_bo_locked(uint32_t h) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) if (g_bos[i].used && g_bos[i].handle == h) return &g_bos[i];
    return NULL;
}
static mock_bo *mock_find_bo_by_off_locked(uint64_t off) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) if (g_bos[i].used && g_bos[i].mmap_off == off) return &g_bos[i];
    return NULL;
}
static mock_bo *mock_find_bo_by_va_locked(uint64_t va, uint64_t *off_out) {
    for (int i = 0; i < MAX_MOCK_BOS; i++) {
        if (g_bos[i].used && g_bos[i].gpu_va && va >= g_bos[i].gpu_va && va < g_bos[i].gpu_va + g_bos[i].size) {
            if (off_out) *off_out = va - g_bos[i].gpu_va;
            return &g_bos[i];
        }
    }
    return NULL;
}
static mock_bo *mock_alloc_bo_locked(uint64_t size) {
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
static uint64_t mock_alloc_va_locked(uint64_t size, uint64_t min_hint) {
    if (size < 4096) size = 4096;
    size = (size + 65535ULL) & ~65535ULL;
    if (min_hint > g_next_gpuva) g_next_gpuva = (min_hint + 65535ULL) & ~65535ULL;
    uint64_t va = g_next_gpuva;
    g_next_gpuva += size;
    return va;
}

static int mock_handle_gf_ioctl(unsigned nr, void *arg) {
    pthread_mutex_lock(&g_lock);
    if (nr < 128) g_ioctl_counts[nr]++;
    int rc = 0;
    switch (nr) {
    case LS_GF_QUERY_CARD_INFO: {
        ls_adapter_info *ai = (ls_adapter_info *)arg;
        memset(ai, 0, sizeof *ai);
        ai->vendor_id = 0x4c54; ai->device_id = 0x5006; ai->chip_id = 0x5000;
        ai->local_heap_alignment = 64 * 1024;
        ai->pcie_heap_alignment  = 4096;
        ai->seg_count = 3;
        ai->seg_descriptors[0].size  = 256ULL * 1024 * 1024;
        ai->seg_descriptors[0].flags = 0x2;
        ai->seg_descriptors[1].size  = (12ULL * 1024 - 256ULL) * 1024 * 1024;
        ai->seg_descriptors[1].flags = 0x0;
        ai->seg_descriptors[2].size  = 16ULL * 1024 * 1024 * 1024;
        ai->seg_descriptors[2].flags = 0x7;
        ai->gpuva_start        = 0;
        ai->gpuva_size         = 1ULL << 40;
        ai->gpuva_bypass_start = 0x300000000ULL;
        ai->gpuva_bypass_size  = 12ULL * 1024 * 1024 * 1024;
        ai->dma_buffer_private_data_size = 0x8000;
        ai->gpc_slc_mask = 0xFFFFFF; ai->mhb_num = 6; ai->cl_size = 3;
        ai->luid_low = 0x4c545006; ai->luid_high = 1;
        ai->msaa_2x_enable = 1; ai->pcie_gen = 4; ai->pci_bus = 1;
        break;
    }
    case LS_GF_GEM_CREATE: {
        ls_gem_create_info *ci = (ls_gem_create_info *)arg;
        mock_bo *b = mock_alloc_bo_locked(ci->sizeInByte);
        if (!b) { errno = ENOMEM; rc = -1; }
        else { ci->buffer = b->handle; DLOG("MOCK GEM_CREATE sz=%llu dom=0x%x -> h=%u\n", (unsigned long long)ci->sizeInByte, ci->preferredDomain, ci->buffer); }
        break;
    }
    case LS_GF_GEM_MAP_VA: {
        ls_gem_map_gpuva_info *mi = (ls_gem_map_gpuva_info *)arg;
        mock_bo *b = mock_find_bo_locked(mi->buffer);
        uint64_t sz = mi->map_size ? (mi->map_size * 4096ULL) : (b ? b->size : 65536ULL);
        uint64_t va = mock_alloc_va_locked(sz, mi->min_addr_hint);
        if (b) b->gpu_va = va;
        mi->gpu_va = va;
        break;
    }
    case LS_GF_CTX_ALLOC: {
        ls_ctx_alloc_info *ca = (ls_ctx_alloc_info *)arg;
        ca->context = g_next_ctx++;
        break;
    }
    case LS_GF_SYNC_CREATE: {
        ls_sync_create_info *sc = (ls_sync_create_info *)arg;
        mock_bo *b = mock_alloc_bo_locked(4096);
        sc->sync_object_handle = g_next_sync++;
        sc->buffer_handle = b ? b->handle : 0;
        sc->gpu_va = mock_alloc_va_locked(4096, 0);
        sc->virtual_address = (uint64_t)(uintptr_t)(b ? b->cpu_ptr : NULL);
        for (int i = 0; i < MAX_MOCK_SYNCS; i++) {
            if (!g_mock_syncs[i].handle) {
                g_mock_syncs[i].handle = sc->sync_object_handle;
                g_mock_syncs[i].bo_handle = sc->buffer_handle;
                break;
            }
        }
        break;
    }
    case LS_GF_SYNC_WAIT: {
        struct { uint32_t context, sync_object_handle; uint64_t fence_value; } *sw = arg;
        if (sw) {
            for (int i = 0; i < MAX_MOCK_SYNCS; i++) {
                if (g_mock_syncs[i].handle == sw->sync_object_handle) {
                    mock_bo *b = mock_find_bo_locked(g_mock_syncs[i].bo_handle);
                    if (b && b->cpu_ptr && *(volatile uint64_t *)b->cpu_ptr < sw->fence_value) {
                        *(volatile uint64_t *)b->cpu_ptr = sw->fence_value;
                    }
                    break;
                }
            }
        }
        break;
    }
    case LS_GF_SYNC_SIGNAL: {
        struct { uint32_t context, sync_object_handle; uint64_t fence_value; } *ss = arg;
        if (ss) {
            for (int i = 0; i < MAX_MOCK_SYNCS; i++) {
                if (g_mock_syncs[i].handle == ss->sync_object_handle) {
                    mock_bo *b = mock_find_bo_locked(g_mock_syncs[i].bo_handle);
                    if (b && b->cpu_ptr) *(volatile uint64_t *)b->cpu_ptr = ss->fence_value;
                    break;
                }
            }
        }
        break;
    }
    case LS_GF_CS: {
        ls_submit_cmd_head *cs = (ls_submit_cmd_head *)arg;
        const ls_dma_info *dmas = (const ls_dma_info *)(uintptr_t)cs->dma_info;
        DLOG("MOCK GF_CS ctx=%u dma_count=%u flag=0x%x\n", cs->context, cs->dma_count, cs->dma_flag);
        for (uint32_t i = 0; i < cs->dma_count && i < 8 && dmas; i++) {
            uint64_t off = 0;
            mock_bo *b = mock_find_bo_by_va_locked(dmas[i].gpu_va, &off);
            if (b && b->cpu_ptr && off + 4 <= b->size) {
                const uint32_t *dw = (const uint32_t *)((const uint8_t *)b->cpu_ptr + off);
                DLOG("  dma[%u] va=0x%llx sz=%u dw0=%08x dw1=%08x dw2=%08x dw3=%08x\n",
                     i, (unsigned long long)dmas[i].gpu_va, dmas[i].size,
                     dw[0], dmas[i].size >= 8 ? dw[1] : 0, dmas[i].size >= 12 ? dw[2] : 0, dmas[i].size >= 16 ? dw[3] : 0);
            }
        }
        break;
    }
    case LS_GF_GEM_MAP_OFFSET: {
        ls_gem_map_offset_info *mo = (ls_gem_map_offset_info *)arg;
        mock_bo *b = mock_find_bo_locked(mo->buffer);
        if (!b) { errno = ENOENT; rc = -1; }
        else mo->offset = b->mmap_off;
        break;
    }
    case LS_GF_RESERVE_GPUVA: {
        ls_reserve_gpuva *rv = (ls_reserve_gpuva *)arg;
        rv->virtual_address = rv->base ? rv->base : mock_alloc_va_locked(rv->size_in_bytes, rv->min);
        rv->paging_fence_value = 1;
        break;
    }
    case LS_GF_QUERY_VRAM_INFO: {
        ls_query_vram_info *vi = (ls_query_vram_info *)arg;
        vi->current_usage = 64ULL * 1024 * 1024;
        vi->budget = 11ULL * 1024 * 1024 * 1024;
        break;
    }
    case LS_GF_QUERY_CLOCK_CALIBRATION: {
        uint64_t *p = (uint64_t *)arg;
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
        p[1] = ns / 10; p[2] = ns; p[3] = ns;
        break;
    }
    default:
        break;
    }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

/* ---- Build Linux drmDevice struct ---- */
static l_drmDevice *build_drm_device(const char *card_path, const char *render_path, const struct ls_drm_pciinfo *pi) {
    l_drmDevice *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->nodes = calloc(3, sizeof(char *));
    if (card_path)   { d->nodes[0] = strdup(card_path);   d->available_nodes |= (1 << 0); }
    if (render_path) { d->nodes[2] = strdup(render_path); d->available_nodes |= (1 << 2); }
    d->bustype = 0; /* DRM_BUS_PCI */
    d->businfo.pci = calloc(1, sizeof(l_drmPciBusInfo));
    d->businfo.pci->domain = pi->domain;
    d->businfo.pci->bus    = pi->bus;
    d->businfo.pci->dev    = pi->dev;
    d->businfo.pci->func   = pi->func;
    d->deviceinfo.pci = calloc(1, sizeof(l_drmPciDeviceInfo));
    d->deviceinfo.pci->vendor_id    = pi->vendor_id;
    d->deviceinfo.pci->device_id    = pi->device_id;
    d->deviceinfo.pci->subvendor_id = pi->subvendor_id;
    d->deviceinfo.pci->subdevice_id = pi->subdevice_id;
    d->deviceinfo.pci->revision_id  = pi->revision_id;
    return d;
}

static l_drmDevice *make_mock_device(void) {
    struct ls_drm_pciinfo pi = {
        .domain = 0, .bus = 1, .dev = 0, .func = 0,
        .vendor_id = 0x4c54, .device_id = 0x5006,
        .subvendor_id = 0x4c54, .subdevice_id = 0x5006, .revision_id = 1
    };
    return build_drm_device("/dev/dri/card0", "/dev/dri/renderD128", &pi);
}

/* ---- libdrm API shims ---- */
static int b_drmGetDevices2(uint32_t flags, l_drmDevice **devices, int max_devices) {
    (void)flags;
    if (drm_backend_is_mock()) {
        DLOG("drmGetDevices2 -> MOCK 1 device (4c54:5006)\n");
        if (!devices || max_devices <= 0) return 1;
        devices[0] = make_mock_device();
        return 1;
    }
    if (ls_drm_marker_disabled()) {
        return 0;
    }
    int found = 0;
    int force_devfs = (getenv("LS_DRM_FORCE_DEVFS") != NULL);
    if (!force_devfs) {
        /* Prefer IOAccelLsDRMClient for enumeration too: opening /dev/dri/renderD128 increments
         * LsDRM's per-task refcount in d_open() without a matching d_close() while other processes
         * hold the cdev open, which would pin taskRefs >= 1 across process exit! */
        int ifd = iokit_open_lsdrm(128);
        if (ifd >= 0) {
            struct ls_drm_pciinfo pi;
            memset(&pi, 0, sizeof pi);
            int ok = (darwin_ioctl_retry(ifd, LS_DRM_IOCTL_GET_PCIINFO, &pi) == 0);
            iokit_close_fd(ifd);
            if (ok) {
                if (devices && found < max_devices) {
                    devices[found] = build_drm_device("/dev/dri/card0", "/dev/dri/renderD128", &pi);
                }
                found++;
            }
        }
    }
    if (found == 0 && getenv("LS_DRM_FORCE_IOKIT") == NULL) {
        for (int i = 0; i < 16; i++) {
            char rpath[64], cpath[64];
            snprintf(rpath, sizeof rpath, "/dev/dri/renderD%d", 128 + i);
            snprintf(cpath, sizeof cpath, "/dev/dri/card%d", i);
            int fd = open(rpath, O_RDWR | O_CLOEXEC);
            if (fd < 0) fd = open(cpath, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;
            struct ls_drm_pciinfo pi;
            memset(&pi, 0, sizeof pi);
            int ok = (darwin_ioctl_retry(fd, LS_DRM_IOCTL_GET_PCIINFO, &pi) == 0);
            close(fd);
            if (!ok) continue;
            if (devices && found < max_devices) {
                const char *cp = (access(cpath, F_OK) == 0) ? cpath : NULL;
                const char *rp = (access(rpath, F_OK) == 0) ? rpath : NULL;
                devices[found] = build_drm_device(cp, rp, &pi);
            }
            found++;
        }
    }
    DLOG("drmGetDevices2(real) -> %d device(s)\n", found);
    return found;
}

static int b_drmGetDevice2(int fd, uint32_t flags, l_drmDevice **device) {
    (void)flags;
    if (fd == MOCK_DRM_FD) {
        if (device) *device = make_mock_device();
        return 0;
    }
    struct ls_drm_pciinfo pi;
    memset(&pi, 0, sizeof pi);
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_GET_PCIINFO, &pi) != 0) return -errno;
    int minor = 128;
    if (!iokit_lookup_fd(fd, NULL, &minor)) lookup_real_fd(fd, &minor);
    int idx = (minor >= 128) ? (minor - 128) : minor;
    char cpath[64], rpath[64];
    snprintf(cpath, sizeof cpath, "/dev/dri/card%d", idx);
    snprintf(rpath, sizeof rpath, "/dev/dri/renderD%d", 128 + idx);
    if (device) *device = build_drm_device(access(cpath, F_OK) == 0 ? cpath : NULL,
                                           access(rpath, F_OK) == 0 ? rpath : NULL, &pi);
    return 0;
}

static void b_drmFreeDevice(l_drmDevice **dp) {
    if (!dp || !*dp) return;
    l_drmDevice *d = *dp;
    if (d->nodes) { free(d->nodes[0]); free(d->nodes[1]); free(d->nodes[2]); free(d->nodes); }
    free(d->businfo.pci); free(d->deviceinfo.pci); free(d);
    *dp = NULL;
}

static void b_drmFreeDevices(l_drmDevice **devs, int count) {
    for (int i = 0; i < count; i++) b_drmFreeDevice(&devs[i]);
}

static l_drmVersion *b_drmGetVersion(int fd) {
    if (fd == MOCK_DRM_FD) {
        l_drmVersion *v = calloc(1, sizeof *v);
        v->version_major = 2; v->version_minor = 62; v->version_patchlevel = 0;
        v->name = strdup("gf"); v->name_len = 2;
        v->date = strdup("20260507"); v->date_len = 8;
        v->desc = strdup("Lisuan G100 Mock DRM"); v->desc_len = 20;
        return v;
    }
    struct ls_drm_version dv;
    memset(&dv, 0, sizeof dv);
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_VERSION, &dv) != 0) return NULL;
    char *name = calloc(1, (size_t)dv.name_len + 1);
    char *date = calloc(1, (size_t)dv.date_len + 1);
    char *desc = calloc(1, (size_t)dv.desc_len + 1);
    dv.name = (uint64_t)(uintptr_t)name;
    dv.date = (uint64_t)(uintptr_t)date;
    dv.desc = (uint64_t)(uintptr_t)desc;
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_VERSION, &dv) != 0) {
        free(name); free(date); free(desc);
        return NULL;
    }
    l_drmVersion *v = calloc(1, sizeof *v);
    v->version_major = dv.version_major;
    v->version_minor = dv.version_minor;
    v->version_patchlevel = dv.version_patchlevel;
    v->name_len = (int)dv.name_len; v->name = name;
    v->date_len = (int)dv.date_len; v->date = date;
    v->desc_len = (int)dv.desc_len; v->desc = desc;
    return v;
}

static void b_drmFreeVersion(l_drmVersion *v) {
    if (!v) return;
    free(v->name); free(v->date); free(v->desc); free(v);
}

static int b_drmGetCap(int fd, uint64_t cap, uint64_t *val) {
    if (fd == MOCK_DRM_FD) {
        if (val) *val = (cap == LS_DRM_CAP_SYNCOBJ || cap == LS_DRM_CAP_SYNCOBJ_TIMELINE || cap == LS_DRM_CAP_PRIME) ? 1 : 0;
        return 0;
    }
    struct ls_drm_get_cap c = { .capability = cap, .value = 0 };
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_GET_CAP, &c) != 0) return -errno;
    if (val) *val = c.value;
    return 0;
}

static int b_drmIoctl(int fd, unsigned long lreq, void *arg) {
    if (fd == MOCK_DRM_FD) {
        unsigned type = (unsigned)((lreq >> 8) & 0xff);
        unsigned nr   = (unsigned)(lreq & 0xff);
        if (type == 'd' && nr >= LS_DRM_COMMAND_BASE) return mock_handle_gf_ioctl(nr - LS_DRM_COMMAND_BASE, arg);
        if (type == 'd' && nr == 0x09) {
            uint32_t h = arg ? *(uint32_t *)arg : 0;
            pthread_mutex_lock(&g_lock);
            mock_bo *b = mock_find_bo_locked(h);
            if (b) { if (b->cpu_ptr) munmap(b->cpu_ptr, (size_t)b->size); b->used = 0; }
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        return 0;
    }
    unsigned long dreq = linux_ioc_to_darwin(lreq);
    int r = darwin_ioctl_retry(fd, dreq, arg);
    DLOG("real drmIoctl lreq=0x%lx dreq=0x%lx nr=0x%02lx -> %d (errno=%d)\n", lreq, dreq, lreq & 0xffUL, r, r ? errno : 0);
    return r;
}

static __thread struct {
    int      valid;
    uint32_t version;
    uint32_t surf_id;
    uint32_t plane;
    uint32_t flags;
    uint64_t size;
    uint32_t width;
    uint32_t height;
    uint32_t row_pitch;
    uint32_t bpp;
    uint32_t pru_gce_fmt;
} g_staged_imp = { 0 };

static __thread struct {
    int      fd;
    uint64_t size;
    int      failed;
} g_imp_fd_size = { -1, 0, 0 };

static __thread uint32_t g_last_imp_out_flags = 0u;

static int b_drmCommandWriteRead(int fd, unsigned long cmd_idx, void *data, unsigned long size) {
    if (fd == MOCK_DRM_FD) return mock_handle_gf_ioctl((unsigned)cmd_idx, data);
    unsigned long dreq = IOC_INOUT | ((size & IOCPARM_MASK) << 16) | ((unsigned long)LS_DRM_IOCTL_BASE << 8) | (LS_DRM_COMMAND_BASE + cmd_idx);
    int r = darwin_ioctl_retry(fd, dreq, data);
    if (cmd_idx == LS_GF_GEM_QUERY_INFOS && r != 0 && g_imp_fd_size.fd >= 0) {
        g_imp_fd_size.failed = 1;
    }
    if (cmd_idx == 0x00 && data) {
        const ls_gem_create_info *ci = (const ls_gem_create_info *)data;
        DLOG("real GEM_CREATE sz=%llu (%.2f MiB) align=%llu dom=0x%x flags=0x%x -> %d (h=%u errno=%d)\n",
             (unsigned long long)ci->sizeInByte, (double)ci->sizeInByte / (1024.0*1024.0),
             (unsigned long long)ci->align, ci->preferredDomain, ci->flags, r, ci->buffer, r ? errno : 0);
    } else if (cmd_idx == 0x01 && data) {
        const ls_gem_map_gpuva_info *mi = (const ls_gem_map_gpuva_info *)data;
        DLOG("real GEM_MAP_VA h=%u gpu_va=0x%llx -> %d (errno=%d)\n",
             mi->buffer, (unsigned long long)mi->gpu_va, r, r ? errno : 0);
    } else {
        DLOG("real drmCmdWR cmd=0x%02lx sz=%lu -> %d (errno=%d)\n", cmd_idx, size, r, r ? errno : 0);
    }
    return r;
}
static int b_drmCommandWrite(int fd, unsigned long cmd_idx, void *data, unsigned long size) {
    if (fd == MOCK_DRM_FD) return mock_handle_gf_ioctl((unsigned)cmd_idx, data);
    unsigned long dreq = IOC_IN | ((size & IOCPARM_MASK) << 16) | ((unsigned long)LS_DRM_IOCTL_BASE << 8) | (LS_DRM_COMMAND_BASE + cmd_idx);
    int r = darwin_ioctl_retry(fd, dreq, data);
    DLOG("real drmCmdW  cmd=0x%02lx sz=%lu -> %d (errno=%d)\n", cmd_idx, size, r, r ? errno : 0);
    return r;
}
static int b_drmCommandRead(int fd, unsigned long cmd_idx, void *data, unsigned long size) {
    if (fd == MOCK_DRM_FD) return mock_handle_gf_ioctl((unsigned)cmd_idx, data);
    unsigned long dreq = IOC_OUT | ((size & IOCPARM_MASK) << 16) | ((unsigned long)LS_DRM_IOCTL_BASE << 8) | (LS_DRM_COMMAND_BASE + cmd_idx);
    int r = darwin_ioctl_retry(fd, dreq, data);
    DLOG("real drmCmdR  cmd=0x%02lx sz=%lu -> %d (errno=%d)\n", cmd_idx, size, r, r ? errno : 0);
    return r;
}
static int b_drmCommandNone(int fd, unsigned long cmd_idx) {
    if (fd == MOCK_DRM_FD) return mock_handle_gf_ioctl((unsigned)cmd_idx, NULL);
    unsigned long dreq = IOC_VOID | ((unsigned long)LS_DRM_IOCTL_BASE << 8) | (LS_DRM_COMMAND_BASE + cmd_idx);
    return darwin_ioctl_retry(fd, dreq, NULL);
}

/* Syncobj helpers: mock in mock mode; real DRM syncobj ioctls (0xbf/0xc0/0xc3..0xcc) on real fd.
 * Linux libvulkan_gf.so checks *__errno_location() == 0x3e (62, Linux ETIME) on wait timeout
 * (verified at libvulkan_gf.so:0x14046c & 0x14066d). Darwin ETIMEDOUT=60 / ETIME=101 must be
 * translated to 62 so Mesa maps fence poll timeouts to VK_TIMEOUT instead of VK_ERROR_UNKNOWN. */
#define LS_LINUX_ETIME 62

static int64_t syncobj_abs_to_rel_ns(int64_t abs_timeout_ns) {
    if (abs_timeout_ns <= 0) return 0;
    if (abs_timeout_ns == INT64_MAX) return INT64_MAX;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return INT64_MAX;
    int64_t now_ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
    if (abs_timeout_ns <= now_ns) return 0;
    return abs_timeout_ns - now_ns;
}

static int b_drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle) {
    if (fd == MOCK_DRM_FD) {
        pthread_mutex_lock(&g_lock);
        if (handle) *handle = g_next_sobj++;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    struct ls_drm_syncobj_create a = { 0, flags };
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_CREATE, &a) != 0) return -errno;
    if (handle) *handle = a.handle;
    return 0;
}
static int b_drmSyncobjDestroy(int fd, uint32_t handle) {
    if (fd == MOCK_DRM_FD) return 0;
    struct ls_drm_syncobj_destroy a = { handle, 0 };
    return darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_DESTROY, &a) == 0 ? 0 : -errno;
}
static int b_drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count) {
    if (fd == MOCK_DRM_FD || handle_count == 0u) return 0;
    struct ls_drm_syncobj_array a = { (uint64_t)(uintptr_t)handles, handle_count, 0 };
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_RESET, &a) != 0) {
        if (errno == ENOTSUP) return 0; /* graceful pre-reboot fallback on LsDRM <= 1.3.14 */
        return -errno;
    }
    return 0;
}
static int b_drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count) {
    if (fd == MOCK_DRM_FD || handle_count == 0u) return 0;
    struct ls_drm_syncobj_array a = { (uint64_t)(uintptr_t)handles, handle_count, 0 };
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_SIGNAL, &a) != 0) {
        if (errno == ENOTSUP) return 0;
        return -errno;
    }
    return 0;
}
static int b_drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count) {
    if (fd == MOCK_DRM_FD || handle_count == 0u) return 0;
    struct ls_drm_syncobj_timeline_array a = {
        (uint64_t)(uintptr_t)handles, (uint64_t)(uintptr_t)points, handle_count, 0
    };
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a) != 0) {
        if (errno == ENOTSUP) return 0;
        return -errno;
    }
    return 0;
}
static int b_drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count) {
    if (handle_count == 0u) return 0;
    if (fd == MOCK_DRM_FD) {
        if (points) for (uint32_t i = 0; i < handle_count; i++) points[i] = 1;
        return 0;
    }
    struct ls_drm_syncobj_timeline_array a = {
        (uint64_t)(uintptr_t)handles, (uint64_t)(uintptr_t)points, handle_count, 0
    };
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_QUERY, &a) != 0) {
        if (errno == ENOTSUP) {
            if (points) for (uint32_t i = 0; i < handle_count; i++) points[i] = 0;
            return 0;
        }
        return -errno;
    }
    return 0;
}
static int b_drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles,
                            int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled) {
    if (fd == MOCK_DRM_FD || num_handles == 0u) {
        if (first_signaled) *first_signaled = 0;
        return 0;
    }
    struct ls_drm_syncobj_wait a;
    memset(&a, 0, sizeof a);
    a.handles       = (uint64_t)(uintptr_t)handles;
    a.timeout_nsec  = syncobj_abs_to_rel_ns(timeout_nsec);
    a.count_handles = (uint32_t)num_handles;
    a.flags         = (uint32_t)flags | LS_DRM_SYNCOBJ_WAIT_FLAGS_REL_TIMEOUT;
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_WAIT, &a) != 0) {
        if (errno == ENOTSUP) {
            if (first_signaled) *first_signaled = 0;
            return 0;
        }
        if (errno == ETIMEDOUT || errno == ETIME) {
            errno = LS_LINUX_ETIME;
            return -LS_LINUX_ETIME;
        }
        return -errno;
    }
    if (first_signaled) *first_signaled = a.first_signaled;
    return 0;
}
static int b_drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points,
                                    unsigned num_handles, int64_t timeout_nsec,
                                    unsigned flags, uint32_t *first_signaled) {
    if (fd == MOCK_DRM_FD || num_handles == 0u) {
        if (first_signaled) *first_signaled = 0;
        return 0;
    }
    struct ls_drm_syncobj_timeline_wait a;
    memset(&a, 0, sizeof a);
    a.handles       = (uint64_t)(uintptr_t)handles;
    a.points        = (uint64_t)(uintptr_t)points;
    a.timeout_nsec  = syncobj_abs_to_rel_ns(timeout_nsec);
    a.count_handles = (uint32_t)num_handles;
    a.flags         = (uint32_t)flags | LS_DRM_SYNCOBJ_WAIT_FLAGS_REL_TIMEOUT;
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &a) != 0) {
        if (errno == ENOTSUP) {
            if (first_signaled) *first_signaled = 0;
            return 0;
        }
        if (errno == ETIMEDOUT || errno == ETIME) {
            errno = LS_LINUX_ETIME;
            return -LS_LINUX_ETIME;
        }
        return -errno;
    }
    if (first_signaled) *first_signaled = a.first_signaled;
    return 0;
}
static int b_drmSyncobjZero(void) { return 0; }

/* ---- Cross-process IOSurface shared VRAM import & dirty hooks (for NVMTLDriver) ---- */
typedef struct {
    uint32_t version, surfaceID, plane, pad;
    uint64_t size_B;
} ls_vram_stage_rec;

typedef struct {
    uint32_t version, surfaceID, plane, flags;
    uint64_t size_B;
    uint32_t width, height, row_pitch, bpp;
    uint32_t pru_gce_fmt, reserved;
} ls_vram_stage_rec_v4;

static int find_active_drm_fd(void) {
    int fd = -1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_IOKIT_FDS; i++) {
        if (g_iokit_fds[i].used) {
            int ci = g_iokit_fds[i].conn_idx;
            if (ci >= 0 && ci < MAX_IOKIT_CONNS && g_iokit_conns[ci].used) {
                fd = IOKIT_DRM_FD_BASE + i;
                break;
            }
        }
    }
    if (fd < 0) {
        for (int i = 0; i < MAX_REAL_FDS; i++) {
            if (g_real_fds[i].used) {
                fd = g_real_fds[i].fd;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);
    return fd;
}

__attribute__((visibility("default")))
void ls_nvk_stage_import(const void *rec_ptr) {
    memset(&g_staged_imp, 0, sizeof g_staged_imp);
    g_imp_fd_size.fd     = -1;
    g_imp_fd_size.size   = 0;
    g_imp_fd_size.failed = 0;
    if (!rec_ptr) return;
    g_last_imp_out_flags = 0u;
    const ls_vram_stage_rec *r = (const ls_vram_stage_rec *)rec_ptr;
    g_staged_imp.valid   = (r->version >= 1u && r->surfaceID != 0u && r->size_B > 0u) ? 1 : 0;
    g_staged_imp.version = r->version;
    g_staged_imp.surf_id = r->surfaceID;
    g_staged_imp.plane   = r->plane;
    g_staged_imp.size    = r->size_B;
    if (r->version >= 4u) {
        const ls_vram_stage_rec_v4 *r4 = (const ls_vram_stage_rec_v4 *)rec_ptr;
        g_staged_imp.flags       = r4->flags;
        g_staged_imp.width       = r4->width;
        g_staged_imp.height      = r4->height;
        g_staged_imp.row_pitch   = r4->row_pitch;
        g_staged_imp.bpp         = r4->bpp;
        g_staged_imp.pru_gce_fmt = r4->pru_gce_fmt;
    }
}

__attribute__((visibility("default")))
uint32_t ls_nvk_last_import_flags(void) {
    return g_last_imp_out_flags;
}

__attribute__((visibility("default")))
uint32_t ls_nvk_surface_dirty(void *dev, uint32_t surfaceID, uint32_t plane_and_flags) {
    (void)dev;
    /* P1-3: allow surfaceID == 0 probe when bit31 (GPU_MARK) is set so nvmtl_ws_kernel_waits() can probe LsAccel. */
    const int is_gpu_mark = (plane_and_flags & 0x80000000u) != 0u;
    if ((!surfaceID && !is_gpu_mark) || drm_backend_is_mock()) return 0x80000002u;
    int fd = find_active_drm_fd();
    if (fd < 0) return 0x80000002u;
    struct ls_drm_surf_dirty req;
    memset(&req, 0, sizeof req);
    req.surface_id = surfaceID;
    req.plane      = plane_and_flags;
    req.status     = 0x80000002u;
    if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_SURF_DIRTY, &req) != 0) {
        return 0x80000002u;
    }
    return req.status;
}

/*
 * Probe live LsDRM surfshare flags via the sandbox-safe IOAccelLsDRMClient / DRM fd,
 * avoiding sysctlbyname("debug.*") which Chrome / Electron / Safari GPU sandboxes reject (EPERM).
 * Grounding: lsdrm.cpp:1460-1469,1561-1597 & ls_render_core.c:4162:
 *   LS_DRM_IOCTL_SURF_OPEN_V2 (0x3a) with surface_id=0 + EXISTING_ONLY skips surf_pin and returns
 *   ENOTSUP when gSurfShareEnabled/gSurfShareTiledEnabled is off, or EINVAL immediately when on.
 * Return bitmask: bit 0 = surfshare, bit 1 = surfshare_tiled, bit 2 = probe valid.
 */
__attribute__((visibility("default")))
uint32_t ls_nvk_surfshare_caps(void) {
    if (drm_backend_is_mock()) return 0u;
    int fd = find_active_drm_fd();
    if (fd < 0) return 0u;

    struct ls_drm_surf_open_v2 req;
    memset(&req, 0, sizeof req);
    req.surface_id = 0u;
    req.flags      = LS_SURF_OPEN_IN_EXISTING_ONLY | LS_SURF_OPEN_IN_TILED;
    int r = darwin_ioctl_retry(fd, LS_DRM_IOCTL_SURF_OPEN_V2, &req);
    if (r == -1 && errno == EINVAL) {
        return 0x7u; /* valid | share=1 | tiled=1 */
    }
    if (r == -1 && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
        memset(&req, 0, sizeof req);
        req.surface_id = 0u;
        req.flags      = LS_SURF_OPEN_IN_EXISTING_ONLY;
        r = darwin_ioctl_retry(fd, LS_DRM_IOCTL_SURF_OPEN_V2, &req);
        if (r == -1 && errno == EINVAL) {
            return 0x5u; /* valid | share=1 | tiled=0 */
        }
        if (r == -1 && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
            return 0x4u; /* valid | share=0 | tiled=0 */
        }
    }
    return 0u; /* ENOTTY (older LsDRM < 1.3.33), ENXIO, etc. -> fall back to sysctl */
}

static int b_drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle) {
    if (!handle) { errno = EINVAL; return -1; }
    if (fd == MOCK_DRM_FD || !g_staged_imp.valid) {
        g_imp_fd_size.fd     = prime_fd;
        g_imp_fd_size.size   = 0;
        g_imp_fd_size.failed = 1;
        errno = ENOTSUP;
        return -1;
    }
    const uint32_t st_ver     = g_staged_imp.version;
    const uint32_t st_sid     = g_staged_imp.surf_id;
    const uint32_t st_plane   = g_staged_imp.plane;
    const uint32_t st_flags   = g_staged_imp.flags;
    const uint64_t st_size    = g_staged_imp.size;
    const uint32_t st_w       = g_staged_imp.width;
    const uint32_t st_h       = g_staged_imp.height;
    const uint32_t st_row     = g_staged_imp.row_pitch;
    const uint32_t st_bpp     = g_staged_imp.bpp;
    const uint32_t st_gce_fmt = g_staged_imp.pru_gce_fmt;
    g_staged_imp.valid = 0;

    if (st_ver >= 4u) {
        struct ls_drm_surf_open_v2 req2;
        memset(&req2, 0, sizeof req2);
        req2.surface_id  = st_sid;
        req2.plane       = st_plane;
        req2.size        = st_size;
        req2.flags       = st_flags;
        req2.width       = st_w;
        req2.height      = st_h;
        req2.row_pitch   = st_row;
        req2.bpp         = st_bpp;
        req2.pru_gce_fmt = st_gce_fmt;
        int r2 = darwin_ioctl_retry(fd, LS_DRM_IOCTL_SURF_OPEN_V2, &req2);
        if (r2 == 0 && req2.handle != 0u && req2.actual_size != 0u) {
            *handle = req2.handle;
            g_imp_fd_size.fd     = prime_fd;
            g_imp_fd_size.size   = req2.actual_size;
            g_imp_fd_size.failed = 0;
            g_last_imp_out_flags = req2.flags;
            DLOG("PrimeFDToHandle(v2) surf=%u plane=%u sz=%llu in_fl=0x%x %ux%u row=%u bpp=%u fmt=0x%x -> handle=%u actual=%llu out_fl=0x%x\n",
                 st_sid, st_plane, (unsigned long long)st_size, st_flags,
                 st_w, st_h, st_row, st_bpp, st_gce_fmt,
                 req2.handle, (unsigned long long)req2.actual_size, req2.flags);
            return 0;
        }
        int saved_errno = (r2 == 0) ? EIO : errno;
        if (!(r2 != 0 && saved_errno == ENOTTY &&
              (st_flags & (LS_SURF_OPEN_IN_TILED | LS_SURF_OPEN_IN_EXISTING_ONLY)) == 0u)) {
            DLOG("PrimeFDToHandle(v2) surf=%u plane=%u sz=%llu in_fl=0x%x -> FAILED (r=%d errno=%d)\n",
                 st_sid, st_plane, (unsigned long long)st_size, st_flags, r2, saved_errno);
            g_imp_fd_size.fd     = prime_fd;
            g_imp_fd_size.size   = 0;
            g_imp_fd_size.failed = 1;
            errno = saved_errno;
            return -1;
        }
        /* Older LsDRM (< 1.3.33) without SURF_OPEN_V2: fall back only for linear non-existing-only opens */
    }

    struct ls_drm_surf_open req;
    memset(&req, 0, sizeof req);
    req.surface_id = st_sid;
    req.plane      = st_plane;
    req.size       = st_size;
    int r = darwin_ioctl_retry(fd, LS_DRM_IOCTL_SURF_OPEN, &req);
    if (r != 0 || req.handle == 0u || req.actual_size == 0u) {
        DLOG("PrimeFDToHandle surf=%u plane=%u sz=%llu -> FAILED (r=%d errno=%d)\n",
             req.surface_id, req.plane, (unsigned long long)req.size, r, r ? errno : 0);
        g_imp_fd_size.fd     = prime_fd;
        g_imp_fd_size.size   = 0;
        g_imp_fd_size.failed = 1;
        if (r == 0) errno = EIO;
        return -1;
    }
    *handle = req.handle;
    g_imp_fd_size.fd     = prime_fd;
    g_imp_fd_size.size   = req.actual_size;
    g_imp_fd_size.failed = 0;
    g_last_imp_out_flags = req.flags & LS_SURF_OPEN_OUT_CREATED;
    DLOG("PrimeFDToHandle surf=%u plane=%u sz=%llu -> handle=%u actual=%llu created=%u\n",
         req.surface_id, req.plane, (unsigned long long)req.size,
         req.handle, (unsigned long long)req.actual_size, req.flags & 1u);
    return 0;
}

static int64_t b_lseek64(int fd, int64_t offset, int whence) {
    if (fd >= 0 && fd == g_imp_fd_size.fd) {
        if (whence == SEEK_END) return (int64_t)g_imp_fd_size.size;
        if (whence == SEEK_SET) return offset;
        return 0;
    }
    return (int64_t)lseek(fd, (off_t)offset, whence);
}

/* ---- POSIX fd interceptors (open/close/ioctl/mmap/munmap/stat/fstat/fcntl) ---- */
static int b_open(const char *p, int fl, ...) {
    va_list ap; va_start(ap, fl); int mode = (fl & 0x40) ? va_arg(ap, int) : 0; va_end(ap);
    int minor = parse_dri_minor(p);
    if (minor >= 0 && drm_backend_is_mock()) {
        DLOG("open(%s) -> MOCK_DRM_FD (%d)\n", p, MOCK_DRM_FD);
        return MOCK_DRM_FD;
    }
    int m = fl & 3;
    if (fl & 0x40)    m |= O_CREAT;
    if (fl & 0x80)    m |= O_EXCL;
    if (fl & 0x200)   m |= O_TRUNC;
    if (fl & 0x400)   m |= O_APPEND;
    if (fl & 0x800)   m |= O_NONBLOCK;
    if (fl & 0x80000) m |= O_CLOEXEC;
    /* Prefer IOAccelLsDRMClient (IOUserClient) for ALL processes (sandboxed AND unsandboxed):
     * XNU cdevsw d_close() on /dev/dri/renderD128 only fires when the LAST process system-wide
     * closes the node, leaking VMs/BOs/umaps on every unsandboxed app exit or logout.
     * IOUserClient::clientDied()/clientClose() fires reliably for every individual process exit.
     * Set LS_DRM_FORCE_DEVFS=1 to opt back into /dev/dri/renderD128. */
    if (minor >= 0 && getenv("LS_DRM_FORCE_DEVFS") == NULL) {
        int ifd = iokit_open_lsdrm(minor);
        if (ifd >= 0) return ifd;
    }
    int fd = open(p, m, mode);
    if (fd < 0 && minor >= 0 && (errno == EPERM || errno == EACCES)) {
        return iokit_open_lsdrm(minor);
    }
    if (fd >= 0 && minor >= 0) {
        track_real_fd(fd, minor);
        DLOG("open(%s) -> real fd=%d minor=%d\n", p, fd, minor);
    }
    return fd;
}

static int b_close(int fd) {
    if (fd >= 0 && fd == g_imp_fd_size.fd) {
        int was_failed = g_imp_fd_size.failed;
        g_imp_fd_size.fd     = -1;
        g_imp_fd_size.size   = 0;
        g_imp_fd_size.failed = 0;
        if (was_failed) {
            /* os_import_fd_cb closes prime_fd even on failure, while Vulkan spec says caller retains
             * ownership on failed vkAllocateMemory (nvmtl_vk_surface_vram closes imp.fd). Avoid double-close! */
            return 0;
        }
    }
    if (fd == MOCK_DRM_FD) return 0;
    if (is_iokit_fd(fd)) return iokit_close_fd(fd);
    if (lookup_real_fd(fd, NULL)) untrack_real_fd(fd);
    return close(fd);
}

static int b_ioctl(int fd, unsigned long lreq, ...) {
    va_list ap; va_start(ap, lreq); void *arg = va_arg(ap, void *); va_end(ap);
    if (fd == MOCK_DRM_FD || is_iokit_fd(fd) || lookup_real_fd(fd, NULL)) return b_drmIoctl(fd, lreq, arg);
    errno = ENOTTY;
    return -1;
}

static void *b_mmap(void *a, size_t l, int prot, int fl, int fd, off_t off) {
    if (fd == MOCK_DRM_FD) {
        pthread_mutex_lock(&g_lock);
        mock_bo *b = mock_find_bo_by_off_locked((uint64_t)off);
        void *ptr = (b && b->cpu_ptr) ? b->cpu_ptr : NULL;
        pthread_mutex_unlock(&g_lock);
        if (ptr) return ptr;
        return mmap(a, l, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
    }
    if (fd >= 0 && (is_iokit_fd(fd) || lookup_real_fd(fd, NULL))) {
        struct ls_drm_mmap_bo req = {
            .offset = (uint64_t)off, .size = (uint64_t)l,
            .prot = (uint32_t)prot, .flags = (uint32_t)fl, .user_addr = 0
        };
        if (darwin_ioctl_retry(fd, LS_DRM_IOCTL_MMAP_BO, &req) != 0 || !req.user_addr) {
            DLOG("real mmap_bo off=0x%llx sz=%zu FAILED (errno=%d)\n", (unsigned long long)off, l, errno);
            return MAP_FAILED;
        }
        DLOG("real mmap_bo off=0x%llx sz=%zu -> %p\n", (unsigned long long)off, l, (void *)(uintptr_t)req.user_addr);
        void *ptr = (void *)(uintptr_t)req.user_addr;
        pthread_mutex_lock(&g_lock);
        real_maps_record_locked(fd, ptr, l);
        pthread_mutex_unlock(&g_lock);
        return ptr;
    }
    int m = fl & (MAP_SHARED | MAP_PRIVATE | MAP_FIXED);
    if (fl & 0x20)   m |= MAP_ANON;
    if (fl & 0x4000) m |= MAP_NORESERVE;
    return mmap(a, l, prot, m, fd, off);
}

static int b_munmap(void *a, size_t l) {
    if (drm_backend_is_mock()) {
        int is_mock = 0;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_MOCK_BOS; i++) if (g_bos[i].used && g_bos[i].cpu_ptr == a) { is_mock = 1; break; }
        pthread_mutex_unlock(&g_lock);
        if (is_mock) return 0;
    }
    int map_fd = -1;
    pthread_mutex_lock(&g_lock);
    for (size_t i = 0; i < g_real_maps_cap; i++) {
        if (g_real_maps[i].used && g_real_maps[i].addr == a) {
            map_fd = g_real_maps[i].fd;
            g_real_maps[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (map_fd >= 0) {
        struct ls_drm_munmap_bo ureq = { .user_addr = (uint64_t)(uintptr_t)a, .size = (uint64_t)l };
        (void)darwin_ioctl_retry(map_fd, LS_DRM_IOCTL_MUNMAP_BO, &ureq);
        return 0;
    }
    return munmap(a, l);
}

static void convert_stat(const struct stat *s, l_stat_t *o) {
    memset(o, 0, sizeof *o);
    o->dev = (uint64_t)s->st_dev; o->ino = s->st_ino; o->nlink = s->st_nlink; o->mode = s->st_mode;
    o->uid = s->st_uid; o->gid = s->st_gid; o->rdev = (uint64_t)s->st_rdev; o->size = s->st_size;
    o->blksize = s->st_blksize; o->blocks = s->st_blocks;
    o->atim = s->st_atimespec; o->mtim = s->st_mtimespec; o->ctim = s->st_ctimespec;
}

static int b_stat_common(const char *p, l_stat_t *o) {
    int minor = parse_dri_minor(p);
    if (minor >= 0 && drm_backend_is_mock()) {
        memset(o, 0, sizeof *o);
        o->mode = S_IFCHR | 0666;
        o->rdev = (226ULL << 8) | (uint64_t)minor;
        return 0;
    }
    struct stat s;
    if (stat(p, &s)) return -1;
    convert_stat(&s, o);
    if (minor >= 0) o->rdev = (226ULL << 8) | (uint64_t)minor; /* Linux DRM major 226 */
    return 0;
}
static int b_xstat(int v, const char *p, l_stat_t *o) { (void)v; return b_stat_common(p, o); }

static int b_fstat_common(int fd, l_stat_t *o) {
    if (fd == MOCK_DRM_FD) {
        memset(o, 0, sizeof *o);
        o->mode = S_IFCHR | 0666;
        o->rdev = (226ULL << 8) | 128ULL;
        return 0;
    }
    int iminor = 128;
    if (iokit_lookup_fd(fd, NULL, &iminor)) {
        memset(o, 0, sizeof *o);
        o->mode = S_IFCHR | 0666;
        o->rdev = (226ULL << 8) | (uint64_t)iminor;
        return 0;
    }
    struct stat s;
    if (fstat(fd, &s)) return -1;
    convert_stat(&s, o);
    int minor = 0;
    if (lookup_real_fd(fd, &minor)) o->rdev = (226ULL << 8) | (uint64_t)minor;
    return 0;
}
static int b_fxstat(int v, int fd, l_stat_t *o) { (void)v; return b_fstat_common(fd, o); }

static int b_fcntl(int fd, int cmd, ...) {
    va_list ap; va_start(ap, cmd); long arg = va_arg(ap, long); va_end(ap);
    if (fd == MOCK_DRM_FD) {
        if (cmd == 1030 || cmd == 0) return MOCK_DRM_FD;
        return 0;
    }
    if (is_iokit_fd(fd)) {
        if (cmd == 1030 || cmd == 0) return iokit_dup_fd(fd);
        return 0;
    }
    int minor = 0;
    int is_drm = lookup_real_fd(fd, &minor);
    int rc = 0;
    switch (cmd) {
    case 0:    rc = fcntl(fd, F_DUPFD, (int)arg); break;
    case 1:    rc = fcntl(fd, F_GETFD); break;
    case 2:    rc = fcntl(fd, F_SETFD, (int)arg); break;
    case 3:    rc = fcntl(fd, F_GETFL); break;
    case 1030: rc = fcntl(fd, F_DUPFD_CLOEXEC, (int)arg); break;
    default:   return 0;
    }
    if (is_drm && (cmd == 0 || cmd == 1030) && rc >= 0) track_real_fd(rc, minor);
    return rc;
}

static intptr_t wsi_stub(void) { return 0; }

static const struct { const char *name; void *addr; } g_syms[] = {
    {"open", (void *)b_open}, {"open64", (void *)b_open}, {"close", (void *)b_close},
    {"lseek", (void *)b_lseek64}, {"lseek64", (void *)b_lseek64},
    {"ioctl", (void *)b_ioctl}, {"mmap", (void *)b_mmap}, {"mmap64", (void *)b_mmap}, {"munmap", (void *)b_munmap},
    {"stat", (void *)b_stat_common}, {"stat64", (void *)b_stat_common},
    {"__xstat", (void *)b_xstat}, {"__xstat64", (void *)b_xstat},
    {"fstat", (void *)b_fstat_common}, {"fstat64", (void *)b_fstat_common},
    {"__fxstat", (void *)b_fxstat}, {"__fxstat64", (void *)b_fxstat},
    {"fcntl", (void *)b_fcntl}, {"fcntl64", (void *)b_fcntl},
    {"drmGetDevices2", (void *)b_drmGetDevices2}, {"drmGetDevice2", (void *)b_drmGetDevice2},
    {"drmFreeDevice", (void *)b_drmFreeDevice}, {"drmFreeDevices", (void *)b_drmFreeDevices},
    {"drmGetVersion", (void *)b_drmGetVersion}, {"drmFreeVersion", (void *)b_drmFreeVersion},
    {"drmGetCap", (void *)b_drmGetCap}, {"drmIoctl", (void *)b_drmIoctl},
    {"drmCommandWriteRead", (void *)b_drmCommandWriteRead},
    {"drmCommandWrite", (void *)b_drmCommandWrite},
    {"drmCommandRead", (void *)b_drmCommandRead},
    {"drmCommandNone", (void *)b_drmCommandNone},
    {"drmSyncobjCreate", (void *)b_drmSyncobjCreate}, {"drmSyncobjDestroy", (void *)b_drmSyncobjDestroy},
    {"drmSyncobjWait", (void *)b_drmSyncobjWait}, {"drmSyncobjReset", (void *)b_drmSyncobjReset},
    {"drmSyncobjSignal", (void *)b_drmSyncobjSignal}, {"drmSyncobjQuery", (void *)b_drmSyncobjQuery},
    {"drmSyncobjTimelineWait", (void *)b_drmSyncobjTimelineWait}, {"drmSyncobjTimelineSignal", (void *)b_drmSyncobjTimelineSignal},
    {"drmSyncobjFDToHandle", (void *)b_drmSyncobjZero}, {"drmSyncobjHandleToFD", (void *)b_drmSyncobjZero},
    {"drmSyncobjImportSyncFile", (void *)b_drmSyncobjZero}, {"drmSyncobjExportSyncFile", (void *)b_drmSyncobjZero},
    {"drmPrimeFDToHandle", (void *)b_drmPrimeFDToHandle}, {"drmPrimeHandleToFD", (void *)b_drmSyncobjZero},
    {"drmAuthMagic", (void *)b_drmSyncobjZero},
};

#define DRM_HT_SIZE 128u
#define DRM_HT_MASK (DRM_HT_SIZE - 1u)
static uint16_t g_drm_ht[DRM_HT_SIZE];
static pthread_once_t g_drm_ht_once = PTHREAD_ONCE_INIT;

static uint32_t drm_fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static void drm_ht_init(void) {
    _Static_assert(sizeof g_syms / sizeof g_syms[0] < DRM_HT_SIZE, "DRM_HT_SIZE too small");
    for (size_t i = 0; i < sizeof g_syms / sizeof g_syms[0]; i++) {
        size_t slot = drm_fnv1a(g_syms[i].name) & DRM_HT_MASK;
        while (g_drm_ht[slot]) slot = (slot + 1) & DRM_HT_MASK;
        g_drm_ht[slot] = (uint16_t)(i + 1);
    }
}

void *drm_backend_resolve(void *ctx, const char *name) {
    (void)ctx;
    if (name[0] == '_' && name[1] == 'Z') return NULL;
    pthread_once(&g_drm_ht_once, drm_ht_init);
    size_t slot = drm_fnv1a(name) & DRM_HT_MASK;
    for (;;) {
        uint16_t idx = g_drm_ht[slot];
        if (!idx) break;
        if (!strcmp(g_syms[idx - 1].name, name)) return g_syms[idx - 1].addr;
        slot = (slot + 1) & DRM_HT_MASK;
    }
    switch (name[0]) {
    case 'x':
        if (!strncmp(name, "xcb_", 4) || !strncmp(name, "xshmfence_", 10)) return (void *)wsi_stub;
        break;
    case 'w':
        if (!strncmp(name, "wl_", 3)) return (void *)wsi_stub;
        break;
    case 'X':
        if (!strncmp(name, "XGet", 4)) return (void *)wsi_stub;
        break;
    case 'd':
        if (!strncmp(name, "drmMode", 7) || !strncmp(name, "drmCrtc", 7) || !strcmp(name, "drmHandleEvent"))
            return (void *)wsi_stub;
        break;
    default:
        break;
    }
    return NULL;
}

void drm_backend_stats(void) {
    printf("=== Mock GF_* ioctl hit counts ===\n");
    for (unsigned i = 0; i < 64; i++)
        if (g_ioctl_counts[i]) printf("  GF_IOCTL 0x%02x : %llu calls\n", i, (unsigned long long)g_ioctl_counts[i]);
}

int drm_backend_gf_sync_wait(int fd, uint32_t sync_handle, uint64_t fence_value) {
    struct {
        uint32_t context;
        uint32_t sync_object_handle;
        uint64_t fence_value;
    } wi;
    wi.context            = 0u;
    wi.sync_object_handle = sync_handle;
    wi.fence_value        = fence_value;
    if (fd == MOCK_DRM_FD) {
        return mock_handle_gf_ioctl(LS_GF_SYNC_WAIT, &wi);
    }
    unsigned long dreq = _IOWR(LS_DRM_IOCTL_BASE, LS_DRM_COMMAND_BASE + LS_GF_SYNC_WAIT, wi);
    return darwin_ioctl_retry(fd, dreq, &wi);
}
