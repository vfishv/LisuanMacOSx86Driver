/*
 * ls-vpu/ls_va_h264.c — Lisuan 7G100 VC9000D H.264 VA-API hardware decoder
 *
 * Hosts official Linux gf_drv_video.so natively in-process on macOS 15 x86_64
 * via elfhost.c + lnxlibc.c, communicating with LsDRM.kext over sandbox-safe
 * IOAccelLsDRMClient (LsVkAccel 0x4C530001 -> LsDRMDevice -> /dev/dri/renderD128).
 */
#include "ls_va_h264.h"
#include "ls_vpu_simd.h"
#include "elfhost.h"
#include "ls_drm_uapi.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* ---- libva 1.14 ABI types & vtable layout (verified against gf_drv_video.so) ---- */
typedef int VAStatus;
typedef int VAProfile;
typedef int VAEntrypoint;
typedef uint32_t VAConfigID;
typedef uint32_t VAContextID;
typedef uint32_t VASurfaceID;
typedef uint32_t VABufferID;
typedef uint32_t VAImageID;

#define VA_INVALID_ID                    0xffffffffu
#define VA_INVALID_SURFACE               0xffffffffu
#define VA_RT_FORMAT_YUV420              0x00000001u
#define VA_PROGRESSIVE                   0x00000001u

#define VAProfileH264Main                6
#define VAProfileH264High                7
#define VAProfileH264ConstrainedBaseline 13
#define VAEntrypointVLD                  1

#define VAPictureParameterBufferType     0
#define VAIQMatrixBufferType             1
#define VASliceParameterBufferType       4
#define VASliceDataBufferType            5

#define VA_PICTURE_H264_INVALID              0x00000001u
#define VA_PICTURE_H264_TOP_FIELD            0x00000002u
#define VA_PICTURE_H264_BOTTOM_FIELD         0x00000004u
#define VA_PICTURE_H264_SHORT_TERM_REFERENCE 0x00000008u
#define VA_PICTURE_H264_LONG_TERM_REFERENCE  0x00000010u

typedef struct { uint32_t type; uint32_t value; } VAConfigAttrib;

typedef struct {
    uint32_t fourcc;
    uint32_t byte_order;
    uint32_t bits_per_pixel;
    uint32_t depth;
    uint32_t red_mask, green_mask, blue_mask, alpha_mask;
    uint32_t va_reserved[4];
} VAImageFormat;

typedef struct {
    VAImageID image_id;
    VAImageFormat format;
    VABufferID buf;
    uint16_t width;
    uint16_t height;
    uint32_t data_size;
    uint32_t num_planes;
    uint32_t pitches[3];
    uint32_t offsets[3];
    int32_t num_palette_entries;
    int32_t entry_bytes;
    int8_t component_order[4];
    uint32_t va_reserved[4];
} VAImage;

typedef struct {
    VASurfaceID picture_id;
    uint32_t frame_idx;
    uint32_t flags;
    int32_t TopFieldOrderCnt;
    int32_t BottomFieldOrderCnt;
    uint32_t va_reserved[4];
} VAPictureH264;

typedef struct {
    VAPictureH264 CurrPic;
    VAPictureH264 ReferenceFrames[16];
    uint16_t picture_width_in_mbs_minus1;
    uint16_t picture_height_in_mbs_minus1;
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint8_t num_ref_frames;
    union {
        struct {
            uint32_t chroma_format_idc                     : 2;
            uint32_t residual_colour_transform_flag        : 1;
            uint32_t gaps_in_frame_num_value_allowed_flag  : 1;
            uint32_t frame_mbs_only_flag                   : 1;
            uint32_t mb_adaptive_frame_field_flag          : 1;
            uint32_t direct_8x8_inference_flag             : 1;
            uint32_t MinLumaBiPredSize8x8                  : 1;
            uint32_t log2_max_frame_num_minus4             : 4;
            uint32_t pic_order_cnt_type                    : 2;
            uint32_t log2_max_pic_order_cnt_lsb_minus4     : 4;
            uint32_t delta_pic_order_always_zero_flag      : 1;
        } bits;
        uint32_t value;
    } seq_fields;
    uint8_t num_slice_groups_minus1;
    uint8_t slice_group_map_type;
    uint16_t slice_group_change_rate_minus1;
    int8_t pic_init_qp_minus26;
    int8_t pic_init_qs_minus26;
    int8_t chroma_qp_index_offset;
    int8_t second_chroma_qp_index_offset;
    union {
        struct {
            uint32_t entropy_coding_mode_flag              : 1;
            uint32_t weighted_pred_flag                    : 1;
            uint32_t weighted_bipred_idc                   : 2;
            uint32_t transform_8x8_mode_flag               : 1;
            uint32_t field_pic_flag                        : 1;
            uint32_t constrained_intra_pred_flag           : 1;
            uint32_t pic_order_present_flag                : 1;
            uint32_t deblocking_filter_control_present_flag: 1;
            uint32_t redundant_pic_cnt_present_flag        : 1;
            uint32_t reference_pic_flag                    : 1;
        } bits;
        uint32_t value;
    } pic_fields;
    uint16_t frame_num;
    uint32_t va_reserved[8];
} VAPictureParameterBufferH264;

typedef struct {
    uint8_t ScalingList4x4[6][16];
    uint8_t ScalingList8x8[2][64];
    uint32_t va_reserved[4];
} VAIQMatrixBufferH264;

typedef struct {
    uint32_t slice_data_size;
    uint32_t slice_data_offset;
    uint32_t slice_data_flag;
    uint16_t slice_data_bit_offset;
    uint16_t first_mb_in_slice;
    uint8_t slice_type;
    uint8_t direct_spatial_mv_pred_flag;
    uint8_t num_ref_idx_l0_active_minus1;
    uint8_t num_ref_idx_l1_active_minus1;
    uint8_t cabac_init_idc;
    int8_t slice_qp_delta;
    uint8_t disable_deblocking_filter_idc;
    int8_t slice_alpha_c0_offset_div2;
    int8_t slice_beta_offset_div2;
    VAPictureH264 RefPicList0[32];
    VAPictureH264 RefPicList1[32];
    uint8_t luma_log2_weight_denom;
    uint8_t chroma_log2_weight_denom;
    uint8_t luma_weight_l0_flag;
    int16_t luma_weight_l0[32];
    int16_t luma_offset_l0[32];
    uint8_t chroma_weight_l0_flag;
    int16_t chroma_weight_l0[32][2];
    int16_t chroma_offset_l0[32][2];
    uint8_t luma_weight_l1_flag;
    int16_t luma_weight_l1[32];
    int16_t luma_offset_l1[32];
    uint8_t chroma_weight_l1_flag;
    int16_t chroma_weight_l1[32][2];
    int16_t chroma_offset_l1[32][2];
    uint32_t va_reserved[4];
} VASliceParameterBufferH264;

typedef struct { int fd; int auth_type; } ls_drm_state;

typedef struct {
    VAStatus (*vaTerminate)(void *ctx);
    VAStatus (*vaQueryConfigProfiles)(void *ctx, VAProfile *list, int *num);
    VAStatus (*vaQueryConfigEntrypoints)(void *ctx, VAProfile p, VAEntrypoint *list, int *num);
    VAStatus (*vaGetConfigAttributes)(void *ctx, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n);
    VAStatus (*vaCreateConfig)(void *ctx, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n, VAConfigID *id);
    VAStatus (*vaDestroyConfig)(void *ctx, VAConfigID id);
    VAStatus (*vaQueryConfigAttributes)(void *ctx, VAConfigID id, VAProfile *p, VAEntrypoint *e, VAConfigAttrib *a, int *n);
    VAStatus (*vaCreateSurfaces)(void *ctx, int w, int h, int fmt, int num, VASurfaceID *surfs);
    VAStatus (*vaDestroySurfaces)(void *ctx, VASurfaceID *surfs, int num);
    VAStatus (*vaCreateContext)(void *ctx, VAConfigID cfg, int w, int h, int flag, VASurfaceID *rt, int nrt, VAContextID *c);
    VAStatus (*vaDestroyContext)(void *ctx, VAContextID c);
    VAStatus (*vaCreateBuffer)(void *ctx, VAContextID c, int type, uint32_t sz, uint32_t n, void *data, VABufferID *id);
    VAStatus (*vaBufferSetNumElements)(void *ctx, VABufferID id, uint32_t n);
    VAStatus (*vaMapBuffer)(void *ctx, VABufferID id, void **pbuf);
    VAStatus (*vaUnmapBuffer)(void *ctx, VABufferID id);
    VAStatus (*vaDestroyBuffer)(void *ctx, VABufferID id);
    VAStatus (*vaBeginPicture)(void *ctx, VAContextID c, VASurfaceID rt);
    VAStatus (*vaRenderPicture)(void *ctx, VAContextID c, VABufferID *bufs, int nbufs);
    VAStatus (*vaEndPicture)(void *ctx, VAContextID c);
    VAStatus (*vaSyncSurface)(void *ctx, VASurfaceID rt);
    VAStatus (*vaQuerySurfaceStatus)(void *ctx, VASurfaceID rt, int *status);
    void *vaQuerySurfaceError;
    void *vaPutSurface;
    VAStatus (*vaQueryImageFormats)(void *ctx, VAImageFormat *list, int *num);
    VAStatus (*vaCreateImage)(void *ctx, VAImageFormat *fmt, int w, int h, VAImage *img);
    VAStatus (*vaDeriveImage)(void *ctx, VASurfaceID s, VAImage *img);
    VAStatus (*vaDestroyImage)(void *ctx, VAImageID img);
    void *vaSetImagePalette;
    VAStatus (*vaGetImage)(void *ctx, VASurfaceID s, int x, int y, uint32_t w, uint32_t h, VAImageID img);
    void *rest[100];
} ls_va_vtable;

typedef struct {
    void *pDriverData;
    ls_va_vtable *vtable;
    void *vtable_glx;
    void *vtable_egl;
    void *vtable_tpi;
    void *native_dpy;
    int x11_screen;
    uint32_t version_major;
    uint32_t version_minor;
    uint32_t max_profiles;
    uint32_t max_entrypoints;
    uint32_t max_attributes;
    uint32_t max_image_formats;
    uint32_t max_subpic_formats;
    uint32_t max_display_attributes;
    uint32_t pad_54;
    const char *str_vendor;
    void *handle;
    ls_drm_state *drm_state;
    void *glx;
    uint64_t display_type;
    void *vtable_wayland;
    void *vtable_vpp;
    uint8_t pad_tail[512];
} ls_va_ctx;

/* ---- Global VA-API + DRM singleton ---- */
#define SYNTH_IOKIT_FD 10000

static pthread_mutex_t g_va_lock = PTHREAD_MUTEX_INITIALIZER;
static int             g_va_state = 0; /* 0 = uninit, 1 = ready, -1 = failed */
static int             g_drm_fd = -1;
static io_connect_t    g_iokit_conn = IO_OBJECT_NULL;
static elfhost_module *g_va_mod = NULL;
static ls_va_vtable    g_va_vt;
static uint8_t         g_va_vpp[512];
static ls_drm_state    g_drm_state;
static ls_va_ctx       g_va_ctx;
static int             g_vpu_verbose = 0;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static int ls_vpu_gpu_disabled_or_faulted(void) {
    if (access("/Library/GPUBundles/ls-gpu-disabled", F_OK) == 0) {
        return 1;
    }
    int v = 0;
    size_t sz = sizeof(v);
    if (sysctlbyname("debug.lsdrm_disabled", &v, &sz, NULL, 0) == 0 && v != 0) {
        return 1;
    }
    v = 0;
    sz = sizeof(v);
    if (sysctlbyname("debug.lsdrm_faulted", &v, &sz, NULL, 0) == 0 && v != 0) {
        return 1;
    }
    return 0;
}

static int iokit_open_drm(void) {
    if (ls_vpu_gpu_disabled_or_faulted()) {
        return -1;
    }
    io_connect_t conn = IO_OBJECT_NULL;

    /* 1. Prefer LsVkAccel (IOAccelerator, type 0x4C530001) for Seatbelt sandbox compatibility */
    CFMutableDictionaryRef amatch = IOServiceMatching("LsVkAccel");
    if (amatch) {
        io_service_t asvc = IOServiceGetMatchingService(kIOMainPortDefault, amatch);
        if (asvc) {
            kern_return_t kr = IOServiceOpen(asvc, mach_task_self(), 0x4C530001u, &conn);
            IOObjectRelease(asvc);
            if (kr != KERN_SUCCESS) conn = IO_OBJECT_NULL;
        }
    }

    /* 2. Fallback: direct LsDRMDevice */
    if (conn == IO_OBJECT_NULL) {
        CFMutableDictionaryRef match = IOServiceMatching("LsDRMDevice");
        if (match) {
            io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
            if (svc) {
                kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
                IOObjectRelease(svc);
                if (kr != KERN_SUCCESS) conn = IO_OBJECT_NULL;
            }
        }
    }

    if (conn != IO_OBJECT_NULL) {
        g_iokit_conn = conn;
        g_drm_fd = SYNTH_IOKIT_FD;
        return 0;
    }

    /* 3. Fallback: direct /dev/dri/renderD128 */
    int fd = open("/dev/dri/renderD128", O_RDWR);
    if (fd >= 0) {
        g_drm_fd = fd;
        return 0;
    }
    return -1;
}

static int vpu_darwin_ioctl(unsigned long dreq, void *arg) {
    if (g_iokit_conn != IO_OBJECT_NULL) {
        size_t sz = (size_t)((dreq >> 16) & IOCPARM_MASK);
        uint64_t in_cmd = (uint64_t)dreq;
        uint64_t out_err = 0;
        uint32_t out_cnt = 1;
        size_t out_sz = sz;
        kern_return_t kr = IOConnectCallMethod(
            g_iokit_conn, 0,
            &in_cmd, 1,
            (sz && arg) ? arg : NULL, sz,
            &out_err, &out_cnt,
            (sz && arg) ? arg : NULL, &out_sz);
        if (kr != KERN_SUCCESS) { errno = EIO; return -1; }
        if (out_err != 0) { errno = (int)out_err; return -1; }
        return 0;
    }
    return ioctl(g_drm_fd, dreq, arg);
}

/* ---- libdrm + POSIX shims for gf_drv_video.so ---- */
/* Thread-safe, unbounded chained hash table (gf_drv_video.so calls drmHash*
 * concurrently from both VA caller threads and decode_frames worker threads). */
#define LS_DRM_HASH_BUCKETS 256
typedef struct ls_drm_hash_node {
    unsigned long key;
    void *val;
    struct ls_drm_hash_node *next;
} ls_drm_hash_node;
typedef struct {
    pthread_mutex_t lock;
    ls_drm_hash_node *buckets[LS_DRM_HASH_BUCKETS];
} ls_drm_hash;

static inline unsigned ls_drm_hash_idx(unsigned long k) {
    return (unsigned)((k ^ (k >> 8) ^ (k >> 16)) & (LS_DRM_HASH_BUCKETS - 1));
}
static void *my_drmHashCreate(void) {
    ls_drm_hash *h = calloc(1, sizeof(*h));
    if (h) pthread_mutex_init(&h->lock, NULL);
    return h;
}
static int my_drmHashDestroy(void *t) {
    ls_drm_hash *h = t;
    if (!h) return 0;
    pthread_mutex_lock(&h->lock);
    for (int i = 0; i < LS_DRM_HASH_BUCKETS; i++) {
        ls_drm_hash_node *n = h->buckets[i];
        while (n) { ls_drm_hash_node *nx = n->next; free(n); n = nx; }
        h->buckets[i] = NULL;
    }
    pthread_mutex_unlock(&h->lock);
    pthread_mutex_destroy(&h->lock);
    free(h);
    return 0;
}
static int my_drmHashInsert(void *t, unsigned long k, void *v) {
    ls_drm_hash *h = t;
    if (!h) return -1;
    unsigned b = ls_drm_hash_idx(k);
    pthread_mutex_lock(&h->lock);
    for (ls_drm_hash_node *n = h->buckets[b]; n; n = n->next) {
        if (n->key == k) { n->val = v; pthread_mutex_unlock(&h->lock); return 0; }
    }
    ls_drm_hash_node *n = malloc(sizeof(*n));
    if (!n) { pthread_mutex_unlock(&h->lock); return -1; }
    n->key = k; n->val = v; n->next = h->buckets[b]; h->buckets[b] = n;
    pthread_mutex_unlock(&h->lock);
    return 0;
}
static int my_drmHashDelete(void *t, unsigned long k) {
    ls_drm_hash *h = t;
    if (!h) return -1;
    unsigned b = ls_drm_hash_idx(k);
    pthread_mutex_lock(&h->lock);
    for (ls_drm_hash_node **pp = &h->buckets[b]; *pp; pp = &(*pp)->next) {
        if ((*pp)->key == k) {
            ls_drm_hash_node *n = *pp; *pp = n->next; free(n);
            pthread_mutex_unlock(&h->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&h->lock);
    return -1;
}
static int my_drmHashLookup(void *t, unsigned long k, void **v) {
    ls_drm_hash *h = t;
    if (!h) return -1;
    unsigned b = ls_drm_hash_idx(k);
    pthread_mutex_lock(&h->lock);
    for (ls_drm_hash_node *n = h->buckets[b]; n; n = n->next) {
        if (n->key == k) {
            if (v) *v = n->val;
            pthread_mutex_unlock(&h->lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&h->lock);
    return -1;
}

typedef struct {
    int version_major, version_minor, version_patchlevel;
    int name_len; char *name; int date_len; char *date; int desc_len; char *desc;
} ls_drm_version;
static void *my_drmGetVersion(int fd) {
    (void)fd;
    ls_drm_version *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->version_major = 1; v->name = strdup("lisuan"); v->name_len = 6;
    v->date = strdup("20260507"); v->date_len = 8; v->desc = strdup("Lisuan 7G100"); v->desc_len = 12;
    return v;
}
static void my_drmFreeVersion(void *p) {
    ls_drm_version *v = p;
    if (v) { free(v->name); free(v->date); free(v->desc); free(v); }
}
static int my_drmOpen(const char *n, const char *b) { (void)n; (void)b; return g_drm_fd; }
static int my_drmOpenWithType(const char *n, const char *b, int t) { (void)n; (void)b; (void)t; return g_drm_fd; }
static int my_drmUnmap(void *a, size_t s) { (void)a; (void)s; return 0; }

/* Thread-local domain hint: encoder sets prefer_vram=1 around VA-API allocations
 * so VC9000E surfaces stay in BAR0 VRAM (dom=1), while decoder BOs route dom=2 -> dom=3
 * (cached SysMem) to avoid WC PCIe readback stalls and save ~96-256 MiB BAR0 VRAM. */
static _Thread_local int g_vpu_prefer_vram = 0;
static int g_vpu_dec_dom_cached = -1;

void ls_va_set_prefer_vram(int enable) {
    g_vpu_prefer_vram = enable ? 1 : 0;
}

static uint32_t vpu_dec_dom2_target(void) {
    int v = __atomic_load_n(&g_vpu_dec_dom_cached, __ATOMIC_ACQUIRE);
    if (v < 0) {
        const char *env = getenv("LS_VPU_DEC_DOM");
        v = (env && env[0] == '1') ? 1 : 3;
        __atomic_store_n(&g_vpu_dec_dom_cached, v, __ATOMIC_RELEASE);
    }
    return (uint32_t)v;
}

static int my_drmIoctl(int fd, unsigned long req, void *arg) {
    (void)fd;
    unsigned int nr  = (unsigned int)(req & 0xffu);
    unsigned int sz  = (unsigned int)((req >> 16) & 0x3fffu);
    unsigned int dir = (unsigned int)((req >> 30) & 0x3u);
    if (dir == 0 && sz == 0) return 0;

    unsigned long mac_dir = 0;
    if (dir == 0) mac_dir = 0x20000000UL;
    if (dir & 1u) mac_dir |= 0x80000000UL;
    if (dir & 2u) mac_dir |= 0x40000000UL;
    unsigned long mac_req = mac_dir | ((unsigned long)sz << 16) | ((unsigned long)'d' << 8) | nr;

    if (nr == 0x40 && sz == 48 && arg) {
        /* dom_invisual_vram (2) cannot be CPU-mmapped on macOS without ReBAR:
         * - Encoder (g_vpu_prefer_vram=1): keep dom_visual_vram (1, BAR0) for VC9000E speed.
         * - Decoder (default): route to dom_system (3, cached SysMem) for faster CPU readback
         *   and to avoid stealing 256 MiB BAR0 VRAM from WindowServer/Metal.
         *   Match Linux dom_invisual_vram 64 KiB size rounding (lisuan_gem.c:225-234) when
         *   routing to SysMem so VC9000D tile/burst reads near 4K-aligned tails never hit
         *   unmapped L2 PTEs inside the 64 KiB VA slot. */
        uint32_t *ci = (uint32_t *)arg;
        uint64_t *q  = (uint64_t *)arg;
        if ((ci[10] & 0x1fu) == 2u) {
            uint32_t target = g_vpu_prefer_vram ? 1u : vpu_dec_dom2_target();
            ci[10] = (ci[10] & ~0x1fu) | target;
            if (target == 3u && q[0] > 0ULL && (q[0] >= 0x10000ULL || q[1] >= 0x10000ULL)) {
                q[0] = (q[0] + 0xffffULL) & ~0xffffULL;
            }
        }
    }
    if (nr == 0x46 && sz == 144 && arg) {
        /* GF_CS (0x06): redirect VCMD decode/encode submissions directly to VCMD LINK_RUN_CMDBUF */
        uint32_t dma_count = ((uint32_t *)arg)[1];
        if (dma_count == 0) {
            uint8_t *dec_para = (uint8_t *)arg + 96;
            uint16_t dec_sz = *(uint16_t *)(dec_para + 10);
            if (dec_sz > 0) {
                unsigned long link_req = 0xc0000000UL | (24UL << 16) | ((unsigned long)'d' << 8) | (0x40UL + 0x28UL);
                int lrc = vpu_darwin_ioctl(link_req, dec_para);
                return lrc < 0 ? -errno : 0;
            }
            uint8_t *enc_para = (uint8_t *)arg + 120;
            uint16_t enc_sz = *(uint16_t *)(enc_para + 6);
            if (enc_sz > 0) {
                unsigned long link_req = 0xc0000000UL | (20UL << 16) | ((unsigned long)'d' << 8) | (0x40UL + 0x43UL);
                int lrc = vpu_darwin_ioctl(link_req, enc_para);
                return lrc < 0 ? -errno : 0;
            }
        }
    }

    int rc = vpu_darwin_ioctl(mac_req, arg);
    if (rc == 0 && nr == (0x40u + 0x40u) && sz == 104 && arg) {
        /* LsDRM ls_vpu_vcmd.c stores init MAIN regs at reg_pool + c*64K + 0x004,
         * while gf_drv_video.so EWLGetVcmdParameters reads reg_virt_addr + submodule_main_addr (0x800).
         * Mirror the read-only init register snapshot into a user shadow buffer with both layouts. */
        static uint8_t g_enc_reg_shadow[4u * 65536u];
        static int g_enc_reg_shadow_ready = 0;
        uint64_t *q = (uint64_t *)arg;
        const uint8_t *hw_reg = (const uint8_t *)(uintptr_t)q[9];
        if (hw_reg) {
            if (!g_enc_reg_shadow_ready) {
                memset(g_enc_reg_shadow, 0, sizeof(g_enc_reg_shadow));
                for (unsigned c = 0; c < 2u; c++) {
                    const uint8_t *src = hw_reg + c * 65536u;
                    uint8_t *dst = g_enc_reg_shadow + c * 65536u;
                    /* Preserve +0x000..+0x7ff (status_main_addr=4) and mirror MAIN 512 dwords to +0x800 */
                    memcpy(dst, src, 2048u);
                    memcpy(dst + 0x800u, src + 4u, 2048u);
                    /* AXIFE0 dword at src + 4 + 2048 -> dst + 0x1000 */
                    memcpy(dst + 0x1000u, src + 4u + 2048u, 4u);
                }
                g_enc_reg_shadow_ready = 1;
            }
            q[9] = (uint64_t)(uintptr_t)g_enc_reg_shadow;
        }
    }
    if (rc < 0) return -errno;
    return 0;
}

static int my_drmCommandWriteRead(int fd, unsigned long idx, void *data, unsigned long size) {
    unsigned long req = (3UL << 30) | ((size & 0x3fffUL) << 16) | ((unsigned long)'d' << 8) | (0x40UL + idx);
    return my_drmIoctl(fd, req, data);
}

static void *my_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    if (fd >= 0 && fd == g_drm_fd) {
        struct ls_drm_mmap_bo req = {
            .offset = (uint64_t)off, .size = (uint64_t)len,
            .prot = (uint32_t)prot, .flags = (uint32_t)flags, .user_addr = 0
        };
        if (vpu_darwin_ioctl(LS_DRM_IOCTL_MMAP_BO, &req) != 0 || !req.user_addr)
            return MAP_FAILED;
        return (void *)(uintptr_t)req.user_addr;
    }
    return mmap(addr, len, prot, flags, fd, off);
}

static int my_munmap(void *addr, size_t len) {
    if (g_drm_fd >= 0 && addr) {
        struct ls_drm_munmap_bo req = { .user_addr = (uint64_t)(uintptr_t)addr, .size = (uint64_t)len };
        if (vpu_darwin_ioctl(LS_DRM_IOCTL_MUNMAP_BO, &req) == 0) return 0;
    }
    return munmap(addr, len);
}

static void *my_memalign(size_t align, size_t size) {
    void *p = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    return posix_memalign(&p, align, size) == 0 ? p : NULL;
}

static int my_open(const char *path, int flags, ...) {
    if (getenv("LS_VPU_VERBOSE")) {
        fprintf(stderr, "[ls-vpu-open] path=%s flags=0x%x g_drm_fd=%d\n", path ? path : "(null)", flags, g_drm_fd);
    }
    if (path && strncmp(path, "/dev/dri/", 9) == 0 && g_drm_fd >= 0) {
        return g_drm_fd;
    }
    int mode = 0;
    if (flags & 0x40) { /* Linux O_CREAT */
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    int m = flags & 3;
    if (flags & 0x40)  m |= O_CREAT;
    if (flags & 0x80)  m |= O_EXCL;
    if (flags & 0x200) m |= O_TRUNC;
    if (flags & 0x400) m |= O_APPEND;
    if (flags & 0x800) m |= O_NONBLOCK;
    if (flags & 0x80000) m |= O_CLOEXEC;
    return open(path, m, mode);
}

static int my_close(int fd) {
    if (fd >= 0 && fd == g_drm_fd) return 0;
    return close(fd);
}

static int my_clock_nanosleep(int cid, int fl, const struct timespec *req, struct timespec *rem) {
    (void)cid; (void)fl;
    return nanosleep(req, rem);
}

static void *vpu_resolve(void *ctx, const char *name) {
    (void)ctx;
    if (strcmp(name, "drmIoctl") == 0 || strcmp(name, "ioctl") == 0) return (void *)my_drmIoctl;
    if (strcmp(name, "drmCommandWriteRead") == 0) return (void *)my_drmCommandWriteRead;
    if (strcmp(name, "drmOpen") == 0)             return (void *)my_drmOpen;
    if (strcmp(name, "drmOpenWithType") == 0)     return (void *)my_drmOpenWithType;
    if (strcmp(name, "drmGetVersion") == 0)       return (void *)my_drmGetVersion;
    if (strcmp(name, "drmFreeVersion") == 0)      return (void *)my_drmFreeVersion;
    if (strcmp(name, "drmUnmap") == 0)            return (void *)my_drmUnmap;
    if (strcmp(name, "drmHashCreate") == 0)       return (void *)my_drmHashCreate;
    if (strcmp(name, "drmHashDestroy") == 0)      return (void *)my_drmHashDestroy;
    if (strcmp(name, "drmHashInsert") == 0)       return (void *)my_drmHashInsert;
    if (strcmp(name, "drmHashDelete") == 0)       return (void *)my_drmHashDelete;
    if (strcmp(name, "drmHashLookup") == 0)       return (void *)my_drmHashLookup;
    if (strcmp(name, "open") == 0 || strcmp(name, "open64") == 0) return (void *)my_open;
    if (strcmp(name, "close") == 0)               return (void *)my_close;
    if (strcmp(name, "mmap") == 0 || strcmp(name, "mmap64") == 0) return (void *)my_mmap;
    if (strcmp(name, "munmap") == 0)              return (void *)my_munmap;
    if (strcmp(name, "memalign") == 0)            return (void *)my_memalign;
    if (strcmp(name, "clock_nanosleep") == 0)     return (void *)my_clock_nanosleep;
    return NULL;
}

static int find_va_driver_path(char *out, size_t cap) {
    const char *env = getenv("LS_VPU_DRV");
    if (env && env[0] && access(env, R_OK) == 0) {
        snprintf(out, cap, "%s", env);
        return 0;
    }
    const char *sys_paths[] = {
        "/Library/GPUBundles/nvmtl/linux/gf_drv_video.so",
        "/Library/GPUBundles/nvmtl/gf_drv_video.so",
        "/usr/local/lib/dri/gf_drv_video.so",
    };
    for (size_t i = 0; i < sizeof(sys_paths) / sizeof(sys_paths[0]); i++) {
        if (access(sys_paths[i], R_OK) == 0) {
            snprintf(out, cap, "%s", sys_paths[i]);
            return 0;
        }
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(out, cap, "%s/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu/dri/gf_drv_video.so", home);
        if (access(out, R_OK) == 0) return 0;
    }
    return -1;
}

static int va_global_init_locked(void) {
    if (g_va_state == 1) return 0;
    if (g_va_state < 0)  return -1;

    g_vpu_verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    char so_path[512];
    if (find_va_driver_path(so_path, sizeof so_path) != 0) {
        if (g_vpu_verbose) fprintf(stderr, "[ls-vpu] gf_drv_video.so not found\n");
        g_va_state = -1;
        return -1;
    }

    if (iokit_open_drm() != 0) {
        if (g_vpu_verbose) fprintf(stderr, "[ls-vpu] failed to open LsDRM transport\n");
        g_va_state = -1;
        return -1;
    }

    elfhost_resolver res = { .resolve = vpu_resolve };
    char err[512] = {0};
    g_va_mod = elfhost_load(so_path, &res, NULL, err, sizeof err);
    if (!g_va_mod) {
        if (g_vpu_verbose) fprintf(stderr, "[ls-vpu] elfhost_load(%s) failed: %s\n", so_path, err);
        g_va_state = -1;
        return -1;
    }

    typedef VAStatus (*va_init_fn)(ls_va_ctx *);
    va_init_fn init_fn = (va_init_fn)elfhost_sym(g_va_mod, "__vaDriverInit_1_14");
    if (!init_fn) {
        if (g_vpu_verbose) fprintf(stderr, "[ls-vpu] __vaDriverInit_1_14 missing\n");
        g_va_state = -1;
        return -1;
    }

    uint32_t *ll = (uint32_t *)elfhost_sym_any(g_va_mod, "hantro_log_level");
    if (ll) *ll = g_vpu_verbose ? 4u : 0u;

    memset(&g_va_vt, 0, sizeof g_va_vt);
    memset(g_va_vpp, 0, sizeof g_va_vpp);
    g_drm_state.fd = g_drm_fd;
    g_drm_state.auth_type = 2;
    memset(&g_va_ctx, 0, sizeof g_va_ctx);
    g_va_ctx.vtable = &g_va_vt;
    g_va_ctx.vtable_vpp = g_va_vpp;
    g_va_ctx.display_type = 0x20;
    g_va_ctx.drm_state = &g_drm_state;

    VAStatus st = init_fn(&g_va_ctx);
    if (ll) *ll = g_vpu_verbose ? 4u : 0u;
    if (st != 0) {
        if (g_vpu_verbose) fprintf(stderr, "[ls-vpu] vaDriverInit failed st=%d\n", st);
        g_va_state = -1;
        return -1;
    }

    if (g_vpu_verbose)
        fprintf(stderr, "[ls-vpu] VA-API ready: %s (fd=%d iokit=%u)\n",
                g_va_ctx.str_vendor ? g_va_ctx.str_vendor : "?", g_drm_fd, (unsigned)g_iokit_conn);
    g_va_state = 1;
    return 0;
}

bool ls_va_h264_available(void) {
    pthread_mutex_lock(&g_va_lock);
    int rc = va_global_init_locked();
    pthread_mutex_unlock(&g_va_lock);
    return rc == 0;
}

int ls_va_shared_init(void **out_ctx, void **out_vt, pthread_mutex_t **out_lock) {
    pthread_mutex_lock(&g_va_lock);
    int rc = va_global_init_locked();
    if (rc == 0) {
        if (out_ctx)  *out_ctx  = &g_va_ctx;
        if (out_vt)   *out_vt   = &g_va_vt;
        if (out_lock) *out_lock = &g_va_lock;
    }
    pthread_mutex_unlock(&g_va_lock);
    return rc;
}

static VAProfile map_h264_profile(int profile_idc) {
    switch (profile_idc) {
        case 66:  return VAProfileH264ConstrainedBaseline;
        case 77:  return VAProfileH264Main;
        case 88:
        case 100:
        case 110:
        case 122:
        case 244:
        default:  return VAProfileH264High;
    }
}

int ls_va_h264_open(LsVaH264Dec *d, unsigned coded_w, unsigned coded_h, int profile_idc) {
    if (!d) return -1;
    memset(d, 0, sizeof *d);
    d->cfg_id = VA_INVALID_ID;
    d->ctx_id = VA_INVALID_ID;
    for (int i = 0; i < LSVA_MAX_SURFACES; i++) d->surfs[i] = VA_INVALID_SURFACE;
    d->max_long_term_frame_idx = -1;
    d->prev_ref_frame_num = -1;
    d->last_ref_surf = -1;
    d->cur_surf = -1;
    d->verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    /* Align width to 256 (VC9000D shaper 256B PP stride alignment even after an
     * AV1 session mutates global hw_codec_info->w_align to 16 at 0x605c1). */
    coded_w = (coded_w + 255u) & ~255u;
    coded_h = (coded_h + 63u) & ~63u;
    if (coded_w < 256u) coded_w = 256u;
    if (coded_h < 64u) coded_h = 64u;
    d->coded_w = coded_w;
    d->coded_h = coded_h;
    d->profile = profile_idc;

    pthread_mutex_lock(&g_va_lock);
    if (va_global_init_locked() != 0) {
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }

    VAProfile prof = map_h264_profile(profile_idc);
    VAConfigAttrib attr = { .type = 1 /* VAConfigAttribRTFormat */, .value = VA_RT_FORMAT_YUV420 };
    VAStatus st = g_va_vt.vaCreateConfig(&g_va_ctx, prof, VAEntrypointVLD, &attr, 1, &d->cfg_id);
    if (st != 0 && prof != VAProfileH264High) {
        st = g_va_vt.vaCreateConfig(&g_va_ctx, VAProfileH264High, VAEntrypointVLD, &attr, 1, &d->cfg_id);
    }
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-vpu] vaCreateConfig(prof=%d) failed st=%d\n", prof, st);
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }

    st = g_va_vt.vaCreateSurfaces(&g_va_ctx, (int)coded_w, (int)coded_h,
                                  VA_RT_FORMAT_YUV420, LSVA_MAX_SURFACES, d->surfs);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-vpu] vaCreateSurfaces(%ux%u x %d) failed st=%d\n",
                                coded_w, coded_h, LSVA_MAX_SURFACES, st);
        g_va_vt.vaDestroyConfig(&g_va_ctx, d->cfg_id);
        d->cfg_id = VA_INVALID_ID;
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }
    d->n_surfs = LSVA_MAX_SURFACES;

    st = g_va_vt.vaCreateContext(&g_va_ctx, d->cfg_id, (int)coded_w, (int)coded_h,
                                 VA_PROGRESSIVE, d->surfs, d->n_surfs, &d->ctx_id);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-vpu] vaCreateContext failed st=%d\n", st);
        g_va_vt.vaDestroySurfaces(&g_va_ctx, d->surfs, d->n_surfs);
        g_va_vt.vaDestroyConfig(&g_va_ctx, d->cfg_id);
        d->cfg_id = VA_INVALID_ID;
        d->n_surfs = 0;
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }

    pthread_mutex_unlock(&g_va_lock);
    return 0;
}

void ls_va_h264_close(LsVaH264Dec *d) {
    if (!d) return;
    pthread_mutex_lock(&g_va_lock);
    if (g_va_state == 1) {
        if (d->ctx_id != VA_INVALID_ID) {
            g_va_vt.vaDestroyContext(&g_va_ctx, d->ctx_id);
            d->ctx_id = VA_INVALID_ID;
        }
        if (d->n_surfs > 0) {
            g_va_vt.vaDestroySurfaces(&g_va_ctx, d->surfs, d->n_surfs);
            d->n_surfs = 0;
        }
        if (d->cfg_id != VA_INVALID_ID) {
            g_va_vt.vaDestroyConfig(&g_va_ctx, d->cfg_id);
            d->cfg_id = VA_INVALID_ID;
        }
    }
    pthread_mutex_unlock(&g_va_lock);
    free(d->au_buf);
    d->au_buf = NULL;
    d->au_len = d->au_cap = 0;
    d->n_slices = 0;
}

/* ---- H.264 DPB & Reference Picture List helpers (ITU-T H.264 8.2.4 / 8.2.5) ---- */

static int frame_num_wrap(int fn, int cur_fn, int max_fn) {
    return (fn > cur_fn) ? (fn - max_fn) : fn;
}

static int alloc_free_surface(const LsVaH264Dec *d) {
    bool in_use[LSVA_MAX_SURFACES] = {0};
    for (int i = 0; i < d->ndpb; i++) {
        int s = d->dpb[i].surf;
        if (s >= 0 && s < d->n_surfs) in_use[s] = true;
    }
    /* Prefer a surface that is neither in DPB nor the immediately previous cur_surf */
    for (int i = 0; i < d->n_surfs; i++) {
        if (!in_use[i] && i != d->cur_surf) return i;
    }
    for (int i = 0; i < d->n_surfs; i++) {
        if (!in_use[i]) return i;
    }
    return 0;
}

static void fill_va_pic_invalid(VAPictureH264 *vp) {
    memset(vp, 0, sizeof *vp);
    vp->picture_id = VA_INVALID_SURFACE;
    vp->flags = VA_PICTURE_H264_INVALID;
}

static void fill_va_pic_from_dpb(const LsVaH264Dec *d, const LsVaDpbRef *r, VAPictureH264 *vp) {
    memset(vp, 0, sizeof *vp);
    vp->picture_id = d->surfs[r->surf];
    vp->frame_idx  = (r->ref == 2) ? (uint32_t)r->long_term_frame_idx : (uint32_t)r->frame_num;
    vp->flags      = (r->ref == 2) ? VA_PICTURE_H264_LONG_TERM_REFERENCE : VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    vp->TopFieldOrderCnt    = r->top_poc;
    vp->BottomFieldOrderCnt = r->bot_poc;
}

static int ref_poc(const LsVaDpbRef *r) {
    return r->top_poc < r->bot_poc ? r->top_poc : r->bot_poc;
}

/* Build initial RefPicList0 / RefPicList1 and apply RPLM (ITU-T H.264 8.2.4.2 & 8.2.4.3) */
static void build_ref_lists(const LsVaH264Dec *d, const H264Sps *sps, const H264Slice *sh,
                            int cur_poc, VAPictureH264 out_l0[32], VAPictureH264 out_l1[32]) {
    for (int i = 0; i < 32; i++) {
        fill_va_pic_invalid(&out_l0[i]);
        fill_va_pic_invalid(&out_l1[i]);
    }
    if (sh->slice_type == H264_SLICE_I || sh->slice_type == H264_SLICE_SI) return;

    int max_fn = 1 << (sps->log2_max_frame_num_minus4 + 4);
    int st_idx[16], n_st = 0;
    int lt_idx[16], n_lt = 0;
    for (int i = 0; i < d->ndpb; i++) {
        if (d->dpb[i].nonexist) continue;
        if (d->dpb[i].ref == 1) st_idx[n_st++] = i;
        else if (d->dpb[i].ref == 2) lt_idx[n_lt++] = i;
    }

    /* Sort long-term refs by long_term_frame_idx ascending */
    for (int i = 0; i < n_lt; i++) {
        for (int j = i + 1; j < n_lt; j++) {
            if (d->dpb[lt_idx[j]].long_term_frame_idx < d->dpb[lt_idx[i]].long_term_frame_idx) {
                int tmp = lt_idx[i]; lt_idx[i] = lt_idx[j]; lt_idx[j] = tmp;
            }
        }
    }

    int l0[32], n_l0 = 0;
    int l1[32], n_l1 = 0;

    if (sh->slice_type == H264_SLICE_P || sh->slice_type == H264_SLICE_SP) {
        /* Sort short-term refs by FrameNumWrap descending */
        for (int i = 0; i < n_st; i++) {
            for (int j = i + 1; j < n_st; j++) {
                int wi = frame_num_wrap(d->dpb[st_idx[i]].frame_num, sh->frame_num, max_fn);
                int wj = frame_num_wrap(d->dpb[st_idx[j]].frame_num, sh->frame_num, max_fn);
                if (wj > wi) { int tmp = st_idx[i]; st_idx[i] = st_idx[j]; st_idx[j] = tmp; }
            }
        }
        for (int i = 0; i < n_st; i++) l0[n_l0++] = st_idx[i];
        for (int i = 0; i < n_lt; i++) l0[n_l0++] = lt_idx[i];
    } else if (sh->slice_type == H264_SLICE_B) {
        /* Split short-term refs by POC < cur_poc and POC >= cur_poc */
        int lt_cur[16], n_lt_cur = 0;
        int ge_cur[16], n_ge_cur = 0;
        for (int i = 0; i < n_st; i++) {
            if (ref_poc(&d->dpb[st_idx[i]]) < cur_poc) lt_cur[n_lt_cur++] = st_idx[i];
            else ge_cur[n_ge_cur++] = st_idx[i];
        }
        /* lt_cur: descending POC */
        for (int i = 0; i < n_lt_cur; i++)
            for (int j = i + 1; j < n_lt_cur; j++)
                if (ref_poc(&d->dpb[lt_cur[j]]) > ref_poc(&d->dpb[lt_cur[i]])) {
                    int t = lt_cur[i]; lt_cur[i] = lt_cur[j]; lt_cur[j] = t;
                }
        /* ge_cur: ascending POC */
        for (int i = 0; i < n_ge_cur; i++)
            for (int j = i + 1; j < n_ge_cur; j++)
                if (ref_poc(&d->dpb[ge_cur[j]]) < ref_poc(&d->dpb[ge_cur[i]])) {
                    int t = ge_cur[i]; ge_cur[i] = ge_cur[j]; ge_cur[j] = t;
                }
        /* L0: lt_cur (desc), ge_cur (asc), long-term (asc) */
        for (int i = 0; i < n_lt_cur; i++) l0[n_l0++] = lt_cur[i];
        for (int i = 0; i < n_ge_cur; i++) l0[n_l0++] = ge_cur[i];
        for (int i = 0; i < n_lt;     i++) l0[n_l0++] = lt_idx[i];

        /* L1: ge_cur (asc, strictly > first if equal), lt_cur (desc), long-term (asc) */
        for (int i = 0; i < n_ge_cur; i++) l1[n_l1++] = ge_cur[i];
        for (int i = 0; i < n_lt_cur; i++) l1[n_l1++] = lt_cur[i];
        for (int i = 0; i < n_lt;     i++) l1[n_l1++] = lt_idx[i];

        /* 8.2.4.2.3: if L1 has >1 entry and is identical to L0, swap L1[0] and L1[1] */
        if (n_l1 > 1 && n_l1 == n_l0) {
            bool same = true;
            for (int i = 0; i < n_l0; i++) if (l0[i] != l1[i]) { same = false; break; }
            if (same) { int t = l1[0]; l1[0] = l1[1]; l1[1] = t; }
        }
    }

    /* Apply RPLM for list 0 and (for B-slice) list 1 */
    int num_lists = (sh->slice_type == H264_SLICE_B) ? 2 : 1;
    for (int list = 0; list < num_lists; list++) {
        int *arr = (list == 0) ? l0 : l1;
        int *cnt = (list == 0) ? &n_l0 : &n_l1;
        int max_active = (list == 0 ? sh->num_ref_idx_l0_active_minus1 : sh->num_ref_idx_l1_active_minus1) + 1;
        if (max_active > 32) max_active = 32;

        int pic_num_pred = sh->frame_num;
        int ref_idx = 0;
        for (int k = 0; k < sh->rplm_n[list] && ref_idx < max_active; k++) {
            int idc = sh->rplm[list][k].idc;
            uint32_t val = sh->rplm[list][k].val;
            int found = -1;
            if (idc == 0 || idc == 1) {
                int diff = (int)(val + 1u);
                int target = (idc == 0) ? (pic_num_pred - diff) : (pic_num_pred + diff);
                target &= (max_fn - 1);
                pic_num_pred = target;
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 1 && !d->dpb[i].nonexist && d->dpb[i].frame_num == target) {
                        found = i;
                        break;
                    }
                }
            } else if (idc == 2) {
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 2 && !d->dpb[i].nonexist && d->dpb[i].long_term_frame_idx == (int)val) {
                        found = i;
                        break;
                    }
                }
            }
            if (found >= 0) {
                int limit = (*cnt < max_active) ? *cnt : (max_active - 1);
                for (int j = limit; j > ref_idx; j--) arr[j] = arr[j - 1];
                arr[ref_idx] = found;
                if (*cnt < max_active) (*cnt)++;
                /* Remove any duplicate after ref_idx */
                int out_n = ref_idx + 1;
                for (int j = ref_idx + 1; j < *cnt; j++) {
                    if (arr[j] != found) arr[out_n++] = arr[j];
                }
                *cnt = out_n;
                ref_idx++;
            }
        }

        int active = (*cnt < max_active) ? *cnt : max_active;
        VAPictureH264 *dst = (list == 0) ? out_l0 : out_l1;
        for (int i = 0; i < active; i++) {
            fill_va_pic_from_dpb(d, &d->dpb[arr[i]], &dst[i]);
        }
    }
}

static void dpb_remove_at(LsVaH264Dec *d, int idx) {
    if (idx < 0 || idx >= d->ndpb) return;
    for (int i = idx; i + 1 < d->ndpb; i++) d->dpb[i] = d->dpb[i + 1];
    d->ndpb--;
}

static void dpb_update(LsVaH264Dec *d, const H264Sps *sps, const H264Slice *s0,
                       int surf_idx, int top_poc, int bot_poc) {
    if (s0->nal_ref_idc == 0) return;

    int max_fn = 1 << (sps->log2_max_frame_num_minus4 + 4);
    int cur_fn = s0->frame_num;
    int cur_ref_type = 1; /* short-term */
    int cur_lt_idx = 0;

    if (s0->idr) {
        d->ndpb = 0;
        if (s0->long_term_reference_flag) {
            cur_ref_type = 2;
            cur_lt_idx = 0;
            d->max_long_term_frame_idx = 0;
        } else {
            d->max_long_term_frame_idx = -1;
        }
    } else if (s0->adaptive_ref_pic_marking_mode_flag) {
        for (int k = 0; k < s0->n_mmco; k++) {
            const H264Mmco *m = &s0->mmco[k];
            if (m->op == 1) {
                int target = (cur_fn - (m->difference_of_pic_nums_minus1 + 1)) & (max_fn - 1);
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 1 && d->dpb[i].frame_num == target) {
                        dpb_remove_at(d, i);
                        break;
                    }
                }
            } else if (m->op == 2) {
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 2 && d->dpb[i].long_term_frame_idx == m->long_term_pic_num) {
                        dpb_remove_at(d, i);
                        break;
                    }
                }
            } else if (m->op == 3) {
                int target = (cur_fn - (m->difference_of_pic_nums_minus1 + 1)) & (max_fn - 1);
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 2 && d->dpb[i].long_term_frame_idx == m->long_term_frame_idx) {
                        dpb_remove_at(d, i);
                        break;
                    }
                }
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 1 && d->dpb[i].frame_num == target) {
                        d->dpb[i].ref = 2;
                        d->dpb[i].long_term_frame_idx = m->long_term_frame_idx;
                        break;
                    }
                }
            } else if (m->op == 4) {
                d->max_long_term_frame_idx = m->max_long_term_frame_idx_plus1 - 1;
                for (int i = d->ndpb - 1; i >= 0; i--) {
                    if (d->dpb[i].ref == 2 && d->dpb[i].long_term_frame_idx > d->max_long_term_frame_idx) {
                        dpb_remove_at(d, i);
                    }
                }
            } else if (m->op == 5) {
                d->ndpb = 0;
                d->max_long_term_frame_idx = -1;
                cur_fn = 0;
                int mp = top_poc < bot_poc ? top_poc : bot_poc;
                top_poc -= mp;
                bot_poc -= mp;
            } else if (m->op == 6) {
                for (int i = 0; i < d->ndpb; i++) {
                    if (d->dpb[i].ref == 2 && d->dpb[i].long_term_frame_idx == m->long_term_frame_idx) {
                        dpb_remove_at(d, i);
                        break;
                    }
                }
                cur_ref_type = 2;
                cur_lt_idx = m->long_term_frame_idx;
            }
        }
    } else {
        /* Sliding window reference picture marking (8.2.5.3) */
        int max_refs = sps->max_num_ref_frames > 0 ? sps->max_num_ref_frames : 1;
        while (d->ndpb >= max_refs) {
            int oldest = -1;
            int oldest_wrap = 0x7fffffff;
            for (int i = 0; i < d->ndpb; i++) {
                if (d->dpb[i].ref == 1) {
                    int w = frame_num_wrap(d->dpb[i].frame_num, cur_fn, max_fn);
                    if (w < oldest_wrap) { oldest_wrap = w; oldest = i; }
                }
            }
            if (oldest < 0) oldest = 0;
            dpb_remove_at(d, oldest);
        }
    }

    if (d->ndpb >= 16) dpb_remove_at(d, 0);
    LsVaDpbRef *nr = &d->dpb[d->ndpb++];
    memset(nr, 0, sizeof *nr);
    nr->surf = surf_idx;
    nr->frame_num = cur_fn;
    nr->long_term_frame_idx = cur_lt_idx;
    nr->top_poc = top_poc;
    nr->bot_poc = bot_poc;
    nr->ref = cur_ref_type;
    nr->mark[0] = nr->mark[1] = cur_ref_type;
    d->prev_ref_frame_num = cur_fn;
    d->last_ref_surf = surf_idx;
    d->last_top_poc = top_poc;
    d->last_bot_poc = bot_poc;
}

/* ---- Submit accumulated slices as one VA-API picture ---- */
static int submit_picture(LsVaH264Dec *d) {
    if (d->n_slices <= 0) return 0;

    const H264Slice *s0 = &d->slices[0].hdr;
    const H264Pps *pps = &d->params.pps[s0->pps_id];
    if (!pps->valid) { d->n_slices = 0; d->au_len = 0; return -1; }
    const H264Sps *sps = &d->params.sps[pps->sps_id];
    if (!sps->valid) { d->n_slices = 0; d->au_len = 0; return -1; }

    int top_poc = 0, bot_poc = 0;
    h264_poc(&d->poc, sps, s0, &top_poc, &bot_poc);
    int cur_poc = top_poc < bot_poc ? top_poc : bot_poc;

    int surf_idx = alloc_free_surface(d);
    VASurfaceID surf_id = d->surfs[surf_idx];

    VAPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof pic);
    pic.CurrPic.picture_id = surf_id;
    pic.CurrPic.frame_idx = (uint32_t)s0->frame_num;
    pic.CurrPic.flags = s0->field_pic_flag
        ? (s0->bottom_field_flag ? VA_PICTURE_H264_BOTTOM_FIELD : VA_PICTURE_H264_TOP_FIELD)
        : 0u;
    pic.CurrPic.TopFieldOrderCnt = top_poc;
    pic.CurrPic.BottomFieldOrderCnt = bot_poc;

    for (int i = 0; i < 16; i++) {
        if (i < d->ndpb && !d->dpb[i].nonexist) {
            fill_va_pic_from_dpb(d, &d->dpb[i], &pic.ReferenceFrames[i]);
        } else {
            fill_va_pic_invalid(&pic.ReferenceFrames[i]);
        }
    }

    pic.picture_width_in_mbs_minus1 = (uint16_t)sps->pic_width_in_mbs_minus1;
    pic.picture_height_in_mbs_minus1 = (uint16_t)((2 - sps->frame_mbs_only_flag) *
                                                   (sps->pic_height_in_map_units_minus1 + 1) - 1);
    pic.bit_depth_luma_minus8   = (uint8_t)sps->bit_depth_luma_minus8;
    pic.bit_depth_chroma_minus8 = (uint8_t)sps->bit_depth_chroma_minus8;
    pic.num_ref_frames          = (uint8_t)sps->max_num_ref_frames;

    pic.seq_fields.bits.chroma_format_idc                    = (uint32_t)sps->chroma_format_idc;
    pic.seq_fields.bits.residual_colour_transform_flag       = (uint32_t)sps->separate_colour_plane_flag;
    pic.seq_fields.bits.gaps_in_frame_num_value_allowed_flag = (uint32_t)sps->gaps_in_frame_num_value_allowed_flag;
    pic.seq_fields.bits.frame_mbs_only_flag                  = (uint32_t)sps->frame_mbs_only_flag;
    pic.seq_fields.bits.mb_adaptive_frame_field_flag         = (uint32_t)sps->mb_adaptive_frame_field_flag;
    pic.seq_fields.bits.direct_8x8_inference_flag            = (uint32_t)sps->direct_8x8_inference_flag;
    pic.seq_fields.bits.MinLumaBiPredSize8x8                 = (sps->level_idc >= 31) ? 1u : 0u;
    pic.seq_fields.bits.log2_max_frame_num_minus4            = (uint32_t)sps->log2_max_frame_num_minus4;
    pic.seq_fields.bits.pic_order_cnt_type                   = (uint32_t)sps->pic_order_cnt_type;
    pic.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4    = (uint32_t)sps->log2_max_pic_order_cnt_lsb_minus4;
    pic.seq_fields.bits.delta_pic_order_always_zero_flag     = (uint32_t)sps->delta_pic_order_always_zero_flag;

    pic.num_slice_groups_minus1         = (uint8_t)pps->num_slice_groups_minus1;
    pic.pic_init_qp_minus26             = (int8_t)pps->pic_init_qp_minus26;
    pic.pic_init_qs_minus26             = (int8_t)pps->pic_init_qs_minus26;
    pic.chroma_qp_index_offset          = (int8_t)pps->chroma_qp_index_offset;
    pic.second_chroma_qp_index_offset   = (int8_t)pps->second_chroma_qp_index_offset;

    pic.pic_fields.bits.entropy_coding_mode_flag               = (uint32_t)pps->entropy_coding_mode_flag;
    pic.pic_fields.bits.weighted_pred_flag                     = (uint32_t)pps->weighted_pred_flag;
    pic.pic_fields.bits.weighted_bipred_idc                    = (uint32_t)pps->weighted_bipred_idc;
    pic.pic_fields.bits.transform_8x8_mode_flag                = (uint32_t)pps->transform_8x8_mode_flag;
    pic.pic_fields.bits.field_pic_flag                         = (uint32_t)s0->field_pic_flag;
    pic.pic_fields.bits.constrained_intra_pred_flag            = (uint32_t)pps->constrained_intra_pred_flag;
    pic.pic_fields.bits.pic_order_present_flag                 = (uint32_t)pps->bottom_field_pic_order_in_frame_present_flag;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = (uint32_t)pps->deblocking_filter_control_present_flag;
    pic.pic_fields.bits.redundant_pic_cnt_present_flag         = (uint32_t)pps->redundant_pic_cnt_present_flag;
    pic.pic_fields.bits.reference_pic_flag                     = (s0->nal_ref_idc != 0) ? 1u : 0u;
    pic.frame_num = (uint16_t)s0->frame_num;

    VAIQMatrixBufferH264 iq;
    memset(&iq, 0, sizeof iq);
    memcpy(iq.ScalingList4x4, pps->scaling4x4, sizeof iq.ScalingList4x4);
    memcpy(iq.ScalingList8x8[0], pps->scaling8x8[0], 64);
    memcpy(iq.ScalingList8x8[1], pps->scaling8x8[1], 64);

    /* Build per-slice parameter buffers */
    VASliceParameterBufferH264 *sl_params = calloc((size_t)d->n_slices, sizeof(*sl_params));
    if (!sl_params) { d->n_slices = 0; d->au_len = 0; return -1; }

    for (int i = 0; i < d->n_slices; i++) {
        const LsVaSliceRec *rec = &d->slices[i];
        const H264Slice *sh = &rec->hdr;
        VASliceParameterBufferH264 *sp = &sl_params[i];

        sp->slice_data_size       = (uint32_t)rec->size;
        sp->slice_data_offset     = (uint32_t)rec->offset;
        sp->slice_data_flag       = 0; /* VA_SLICE_DATA_FLAG_ALL */
        sp->slice_data_bit_offset = (uint16_t)sh->slice_data_bit_offset;
        sp->first_mb_in_slice     = (uint16_t)sh->first_mb_in_slice;
        sp->slice_type            = (uint8_t)sh->slice_type;
        sp->direct_spatial_mv_pred_flag    = (uint8_t)sh->direct_spatial_mv_pred_flag;
        sp->num_ref_idx_l0_active_minus1   = (uint8_t)sh->num_ref_idx_l0_active_minus1;
        sp->num_ref_idx_l1_active_minus1   = (uint8_t)sh->num_ref_idx_l1_active_minus1;
        sp->cabac_init_idc                 = (uint8_t)sh->cabac_init_idc;
        sp->slice_qp_delta                 = (int8_t)sh->slice_qp_delta;
        sp->disable_deblocking_filter_idc  = (uint8_t)sh->disable_deblocking_filter_idc;
        sp->slice_alpha_c0_offset_div2     = (int8_t)sh->slice_alpha_c0_offset_div2;
        sp->slice_beta_offset_div2         = (int8_t)sh->slice_beta_offset_div2;

        build_ref_lists(d, sps, sh, cur_poc, sp->RefPicList0, sp->RefPicList1);

        sp->luma_log2_weight_denom   = (uint8_t)sh->luma_log2_weight_denom;
        sp->chroma_log2_weight_denom = (uint8_t)sh->chroma_log2_weight_denom;
        sp->luma_weight_l0_flag      = (uint8_t)sh->luma_weight_flag[0];
        sp->chroma_weight_l0_flag    = (uint8_t)sh->chroma_weight_flag[0];
        sp->luma_weight_l1_flag      = (uint8_t)sh->luma_weight_flag[1];
        sp->chroma_weight_l1_flag    = (uint8_t)sh->chroma_weight_flag[1];
        memcpy(sp->luma_weight_l0,   sh->luma_weight[0],   sizeof sp->luma_weight_l0);
        memcpy(sp->luma_offset_l0,   sh->luma_offset[0],   sizeof sp->luma_offset_l0);
        memcpy(sp->chroma_weight_l0, sh->chroma_weight[0], sizeof sp->chroma_weight_l0);
        memcpy(sp->chroma_offset_l0, sh->chroma_offset[0], sizeof sp->chroma_offset_l0);
        memcpy(sp->luma_weight_l1,   sh->luma_weight[1],   sizeof sp->luma_weight_l1);
        memcpy(sp->luma_offset_l1,   sh->luma_offset[1],   sizeof sp->luma_offset_l1);
        memcpy(sp->chroma_weight_l1, sh->chroma_weight[1], sizeof sp->chroma_weight_l1);
        memcpy(sp->chroma_offset_l1, sh->chroma_offset[1], sizeof sp->chroma_offset_l1);
    }

    double t0 = now_ms();
    pthread_mutex_lock(&g_va_lock);

    VABufferID bufs[4] = { VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID };
    VAStatus st = 0;
    st |= g_va_vt.vaCreateBuffer(&g_va_ctx, d->ctx_id, VAPictureParameterBufferType, sizeof pic, 1, &pic, &bufs[0]);
    st |= g_va_vt.vaCreateBuffer(&g_va_ctx, d->ctx_id, VAIQMatrixBufferType, sizeof iq, 1, &iq, &bufs[1]);
    st |= g_va_vt.vaCreateBuffer(&g_va_ctx, d->ctx_id, VASliceParameterBufferType,
                                 sizeof(*sl_params), (uint32_t)d->n_slices, sl_params, &bufs[2]);
    st |= g_va_vt.vaCreateBuffer(&g_va_ctx, d->ctx_id, VASliceDataBufferType,
                                 (uint32_t)d->au_len, 1, d->au_buf, &bufs[3]);

    if (st == 0) st = g_va_vt.vaBeginPicture(&g_va_ctx, d->ctx_id, surf_id);
    if (st == 0) st = g_va_vt.vaRenderPicture(&g_va_ctx, d->ctx_id, bufs, 4);
    if (st == 0) st = g_va_vt.vaEndPicture(&g_va_ctx, d->ctx_id);

    for (int i = 0; i < 4; i++) {
        if (bufs[i] != VA_INVALID_ID) g_va_vt.vaDestroyBuffer(&g_va_ctx, bufs[i]);
    }
    pthread_mutex_unlock(&g_va_lock);
    free(sl_params);

    d->last_hw_ms = now_ms() - t0;

    if (st == 0) {
        dpb_update(d, sps, s0, surf_idx, top_poc, bot_poc);
        d->have_pic = true;
        d->cur_surf = surf_idx;
        d->cur_w = sps->width;
        d->cur_h = sps->height;
        d->cur_x0 = sps->crop_x0;
        d->cur_y0 = sps->crop_y0;
        d->cur_top_poc = top_poc;
        d->cur_bot_poc = bot_poc;
        if (d->verbose) {
            fprintf(stderr, "[ls-vpu] decoded surf=%d (%dx%d) type=%d fn=%d poc=%d/%d ndpb=%d %.2fms\n",
                    surf_idx, sps->width, sps->height, s0->slice_type, s0->frame_num,
                    top_poc, bot_poc, d->ndpb, d->last_hw_ms);
        }
    } else if (d->verbose) {
        fprintf(stderr, "[ls-vpu] submit_picture failed st=%d\n", st);
    }

    d->n_slices = 0;
    d->au_len = 0;
    return st == 0 ? 1 : -1;
}

int ls_va_h264_nal(LsVaH264Dec *d, const uint8_t *nal, size_t len) {
    if (!d || !nal || len < 1) return 0;

    int nal_type = nal[0] & 0x1f;
    if (nal_type == H264_NAL_SPS) {
        return h264_parse_sps(&d->params, nal, len) == 0 ? 0 : -1;
    }
    if (nal_type == H264_NAL_PPS) {
        return h264_parse_pps(&d->params, nal, len) == 0 ? 0 : -1;
    }
    if (nal_type != H264_NAL_SLICE && nal_type != H264_NAL_IDR) {
        return 0; /* SEI / AUD / filler / etc. */
    }

    H264Slice sh;
    if (h264_parse_slice_header(&d->params, nal, len, &sh) != 0) {
        return -1;
    }

    int decoded = 0;
    if (d->n_slices > 0 && h264_new_picture(&d->params, &d->slices[d->n_slices - 1].hdr, &sh)) {
        decoded = submit_picture(d);
        if (decoded < 0) return -1;
    }

    if (d->n_slices >= LSVA_MAX_SLICES) return -1;
    if (d->au_len + len > d->au_cap) {
        size_t ncap = d->au_cap ? d->au_cap * 2 : 65536;
        while (ncap < d->au_len + len) ncap *= 2;
        uint8_t *nb = realloc(d->au_buf, ncap);
        if (!nb) return -1;
        d->au_buf = nb;
        d->au_cap = ncap;
    }

    LsVaSliceRec *rec = &d->slices[d->n_slices++];
    rec->hdr = sh;
    rec->offset = d->au_len;
    rec->size = len;
    memcpy(d->au_buf + d->au_len, nal, len);
    d->au_len += len;
    return decoded;
}

int ls_va_h264_flush(LsVaH264Dec *d) {
    if (!d) return -1;
    if (d->n_slices <= 0) return 0;
    return submit_picture(d);
}

int ls_va_h264_copy_nv12(LsVaH264Dec *d, int surf,
                         uint8_t *dst_y, size_t dst_y_stride,
                         uint8_t *dst_uv, size_t dst_uv_stride,
                         unsigned w, unsigned h) {
    if (!d || surf < 0 || surf >= d->n_surfs || !dst_y || !dst_uv) return -1;

    VASurfaceID sid = d->surfs[surf];
    pthread_mutex_lock(&g_va_lock);
    VAStatus st = g_va_vt.vaSyncSurface(&g_va_ctx, sid);
    if (st != 0) {
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }

    VAImage img;
    memset(&img, 0, sizeof img);
    st = g_va_vt.vaDeriveImage(&g_va_ctx, sid, &img);
    if (st != 0) {
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }

    uint8_t *ptr = NULL;
    st = g_va_vt.vaMapBuffer(&g_va_ctx, img.buf, (void **)&ptr);
    if (st != 0 || !ptr) {
        g_va_vt.vaDestroyImage(&g_va_ctx, img.image_id);
        pthread_mutex_unlock(&g_va_lock);
        return -1;
    }

    unsigned x0 = (unsigned)(d->cur_x0 > 0 ? d->cur_x0 : 0);
    unsigned y0 = (unsigned)(d->cur_y0 > 0 ? d->cur_y0 : 0);
    unsigned copy_w = w;
    unsigned copy_h = h;
    if (x0 + copy_w > img.width)  copy_w = img.width > x0 ? img.width - x0 : 0;
    if (y0 + copy_h > img.height) copy_h = img.height > y0 ? img.height - y0 : 0;

    const uint8_t *src_y = ptr + img.offsets[0] + (size_t)y0 * img.pitches[0] + x0;
    unsigned uv_h = copy_h / 2;
    const uint8_t *src_uv = ptr + img.offsets[1] + (size_t)(y0 / 2) * img.pitches[1] + (x0 & ~1u);
    uint32_t src_y_pitch  = img.pitches[0];
    uint32_t src_uv_pitch = img.pitches[1];

    /* Release global VA-API lock during pure CPU pixel transfer so concurrent
     * decode/encode sessions are never blocked by frame readback. */
    pthread_mutex_unlock(&g_va_lock);
    ls_vpu_copy_plane_nt(dst_y, dst_y_stride, src_y, src_y_pitch, copy_w, copy_h);
    ls_vpu_copy_plane_nt(dst_uv, dst_uv_stride, src_uv, src_uv_pitch, copy_w, uv_h);
    pthread_mutex_lock(&g_va_lock);

    g_va_vt.vaUnmapBuffer(&g_va_ctx, img.buf);
    g_va_vt.vaDestroyImage(&g_va_ctx, img.image_id);
    pthread_mutex_unlock(&g_va_lock);
    return 0;
}
