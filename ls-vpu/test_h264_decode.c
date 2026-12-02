/*
 * ls-vpu/test_h264_decode.c — VPU Phase 1 Stage 1C:
 *   End-to-end REAL hardware H.264 128x128 IDR decode on Lisuan LX 7G100 (VC9000D)
 *   via official Linux gf_drv_video.so hosted natively on macOS 15 x86_64.
 *   Compares hardware-decoded NV12 output pixel-by-pixel against FFmpeg software oracle!
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include "elfhost.h"
#include "ls_drm_uapi.h"

/* ---- libva 1.14 ABI types & exact vtable layout (verified from __vaDriverInit_1_14) ---- */
typedef int VAStatus;
typedef int VAProfile;
typedef int VAEntrypoint;
typedef uint32_t VAConfigID;
typedef uint32_t VAContextID;
typedef uint32_t VASurfaceID;
typedef uint32_t VABufferID;
typedef uint32_t VAImageID;

#define VA_INVALID_ID                 0xffffffffu
#define VA_INVALID_SURFACE            0xffffffffu
#define VA_RT_FORMAT_YUV420           0x00000001u
#define VA_PROGRESSIVE                0x00000001u
#define VAProfileH264ConstrainedBaseline 13
#define VAEntrypointVLD               1

#define VAPictureParameterBufferType  0
#define VAIQMatrixBufferType          1
#define VASliceParameterBufferType    4
#define VASliceDataBufferType         5

#define VA_PICTURE_H264_INVALID       0x00000001u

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
    VAStatus (*vaTerminate)(void *ctx);                                                                 /* +0x00 */
    VAStatus (*vaQueryConfigProfiles)(void *ctx, VAProfile *list, int *num);                            /* +0x08 */
    VAStatus (*vaQueryConfigEntrypoints)(void *ctx, VAProfile p, VAEntrypoint *list, int *num);         /* +0x10 */
    VAStatus (*vaGetConfigAttributes)(void *ctx, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n);/* +0x18 */
    VAStatus (*vaCreateConfig)(void *ctx, VAProfile p, VAEntrypoint e, VAConfigAttrib *a, int n, VAConfigID *id); /* +0x20 */
    VAStatus (*vaDestroyConfig)(void *ctx, VAConfigID id);                                              /* +0x28 */
    VAStatus (*vaQueryConfigAttributes)(void *ctx, VAConfigID id, VAProfile *p, VAEntrypoint *e, VAConfigAttrib *a, int *n); /* +0x30 */
    VAStatus (*vaCreateSurfaces)(void *ctx, int w, int h, int fmt, int num, VASurfaceID *surfs);        /* +0x38 */
    VAStatus (*vaDestroySurfaces)(void *ctx, VASurfaceID *surfs, int num);                              /* +0x40 */
    VAStatus (*vaCreateContext)(void *ctx, VAConfigID cfg, int w, int h, int flag, VASurfaceID *rt, int nrt, VAContextID *c); /* +0x48 */
    VAStatus (*vaDestroyContext)(void *ctx, VAContextID c);                                             /* +0x50 */
    VAStatus (*vaCreateBuffer)(void *ctx, VAContextID c, int type, uint32_t sz, uint32_t n, void *data, VABufferID *id); /* +0x58 */
    VAStatus (*vaBufferSetNumElements)(void *ctx, VABufferID id, uint32_t n);                           /* +0x60 */
    VAStatus (*vaMapBuffer)(void *ctx, VABufferID id, void **pbuf);                                     /* +0x68 */
    VAStatus (*vaUnmapBuffer)(void *ctx, VABufferID id);                                                /* +0x70 */
    VAStatus (*vaDestroyBuffer)(void *ctx, VABufferID id);                                              /* +0x78 */
    VAStatus (*vaBeginPicture)(void *ctx, VAContextID c, VASurfaceID rt);                               /* +0x80 */
    VAStatus (*vaRenderPicture)(void *ctx, VAContextID c, VABufferID *bufs, int nbufs);                 /* +0x88 */
    VAStatus (*vaEndPicture)(void *ctx, VAContextID c);                                                 /* +0x90 */
    VAStatus (*vaSyncSurface)(void *ctx, VASurfaceID rt);                                               /* +0x98 */
    VAStatus (*vaQuerySurfaceStatus)(void *ctx, VASurfaceID rt, int *status);                           /* +0xa0 */
    void *vaQuerySurfaceError;                                                                          /* +0xa8 */
    void *vaPutSurface;                                                                                 /* +0xb0 */
    VAStatus (*vaQueryImageFormats)(void *ctx, VAImageFormat *list, int *num);                          /* +0xb8 */
    VAStatus (*vaCreateImage)(void *ctx, VAImageFormat *fmt, int w, int h, VAImage *img);               /* +0xc0 */
    VAStatus (*vaDeriveImage)(void *ctx, VASurfaceID s, VAImage *img);                                  /* +0xc8 */
    VAStatus (*vaDestroyImage)(void *ctx, VAImageID img);                                               /* +0xd0 */
    void *vaSetImagePalette;                                                                            /* +0xd8 */
    VAStatus (*vaGetImage)(void *ctx, VASurfaceID s, int x, int y, uint32_t w, uint32_t h, VAImageID img); /* +0xe0 */
    void *rest[100];
} ls_va_vtable;

typedef struct {
    void *pDriverData;          /* +0x00 */
    ls_va_vtable *vtable;       /* +0x08 */
    void *vtable_glx;           /* +0x10 */
    void *vtable_egl;           /* +0x18 */
    void *vtable_tpi;           /* +0x20 */
    void *native_dpy;           /* +0x28 */
    int x11_screen;             /* +0x30 */
    uint32_t version_major;     /* +0x34 */
    uint32_t version_minor;     /* +0x38 */
    uint32_t max_profiles;      /* +0x3c */
    uint32_t max_entrypoints;   /* +0x40 */
    uint32_t max_attributes;    /* +0x44 */
    uint32_t max_image_formats; /* +0x48 */
    uint32_t max_subpic_formats;/* +0x4c */
    uint32_t max_display_attributes; /* +0x50 */
    uint32_t pad_54;            /* +0x54 */
    const char *str_vendor;     /* +0x58 */
    void *handle;               /* +0x60 */
    ls_drm_state *drm_state;    /* +0x68 */
    void *glx;                  /* +0x70 */
    uint64_t display_type;      /* +0x78 */
    void *vtable_wayland;       /* +0x80 */
    void *vtable_vpp;           /* +0x88 */
    uint8_t pad_tail[512];
} ls_va_ctx;

/* ---- DRM + POSIX bridge for gf_drv_video.so ---- */
static int g_drm_fd = -1;

typedef struct { unsigned long keys[1024]; void *vals[1024]; int used[1024]; } ls_drm_hash;
static void *my_drmHashCreate(void) { return calloc(1, sizeof(ls_drm_hash)); }
static int my_drmHashDestroy(void *t) { free(t); return 0; }
static int my_drmHashInsert(void *t, unsigned long k, void *v) {
    ls_drm_hash *h = t;
    for (int i = 0; i < 1024; i++) if (h->used[i] && h->keys[i] == k) { h->vals[i] = v; return 0; }
    for (int i = 0; i < 1024; i++) if (!h->used[i]) { h->used[i] = 1; h->keys[i] = k; h->vals[i] = v; return 0; }
    return -1;
}
static int my_drmHashDelete(void *t, unsigned long k) {
    ls_drm_hash *h = t;
    for (int i = 0; i < 1024; i++) if (h->used[i] && h->keys[i] == k) { h->used[i] = 0; return 0; }
    return -1;
}
static int my_drmHashLookup(void *t, unsigned long k, void **v) {
    ls_drm_hash *h = t;
    for (int i = 0; i < 1024; i++) if (h->used[i] && h->keys[i] == k) { if (v) *v = h->vals[i]; return 0; }
    return -1;
}
typedef struct {
    int version_major, version_minor, version_patchlevel;
    int name_len; char *name; int date_len; char *date; int desc_len; char *desc;
} ls_drm_version;
static void *my_drmGetVersion(int fd) {
    (void)fd;
    ls_drm_version *v = calloc(1, sizeof(*v));
    v->version_major = 1; v->name = strdup("lisuan"); v->name_len = 6;
    v->date = strdup("20260507"); v->date_len = 8; v->desc = strdup("Lisuan 7G100"); v->desc_len = 12;
    return v;
}
static void my_drmFreeVersion(void *p) { ls_drm_version *v = p; if (v) { free(v->name); free(v->date); free(v->desc); free(v); } }
static int my_drmOpen(const char *n, const char *b) { (void)n; (void)b; return g_drm_fd; }
static int my_drmOpenWithType(const char *n, const char *b, int t) { (void)n; (void)b; (void)t; return g_drm_fd; }
static int my_drmUnmap(void *a, size_t s) { (void)a; (void)s; return 0; }

static int my_drmIoctl(int fd, unsigned long req, void *arg) {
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
        /* Force dom_visual_vram (1) so CPU can mmap BAR0 VRAM BOs */
        uint32_t *ci = (uint32_t *)arg;
        fprintf(stderr, "[GEM_CREATE] sz=%llu align=%llu is_pres=%u dom=%u flags=0x%x\n",
                (unsigned long long)*(uint64_t *)arg, (unsigned long long)*((uint64_t *)arg + 1),
                ci[7], ci[10], ci[11]);
        if ((ci[10] & 0x1fu) == 2u) ci[10] = (ci[10] & ~0x1fu) | 1u;
    }
    if (nr == 0x46 && sz == 144 && arg) {
        /* GF_CS (0x06): if dma_count==0 and dec_para (offset +96, 24 B) has cmdbuf_size>0,
         * dispatch directly to HANTRO_VCMD_IOCH_LINK_RUN_CMDBUF (0x28)! (lisuan_context.c:119-120) */
        uint32_t dma_count = ((uint32_t *)arg)[1];
        uint8_t *dec_para = (uint8_t *)arg + 96;
        uint16_t cmdbuf_size = *(uint16_t *)(dec_para + 10);
        uint16_t cmdbuf_id   = *(uint16_t *)(dec_para + 14);
        if (dma_count == 0 && cmdbuf_size > 0) {
            unsigned long link_req = 0xc0000000UL | (24UL << 16) | ((unsigned long)'d' << 8) | (0x40UL + 0x28UL);
            int lrc = ioctl(fd, link_req, dec_para);
            fprintf(stderr, "[VCMD REDIRECT GF_CS -> LINK_RUN] cmdbuf_id=%u size=%u -> rc=%d errno=%d\n",
                    cmdbuf_id, cmdbuf_size, lrc, lrc < 0 ? errno : 0);
            return lrc < 0 ? -errno : 0;
        }
    }
    int rc = ioctl(fd, mac_req, arg);
    if (nr == 0x41 && sz == 56 && arg && rc == 0) {
        fprintf(stderr, "[GEM_MAP_VA] buf=%u -> gpu_va=0x%llx\n",
                ((uint32_t *)arg)[11], (unsigned long long)*((uint64_t *)arg + 6));
    }
    fprintf(stderr, "[drmIoctl] fd=%d nr=0x%02x gf_cmd=0x%02x sz=%u -> rc=%d errno=%d\n",
            fd, nr, nr >= 0x40 ? nr - 0x40 : 0, sz, rc, rc < 0 ? errno : 0);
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
        if (ioctl(fd, LS_DRM_IOCTL_MMAP_BO, &req) != 0 || !req.user_addr) {
            fprintf(stderr, "[mmap_bo ERR] off=0x%llx len=%zu errno=%d\n", (unsigned long long)off, len, errno);
            return MAP_FAILED;
        }
        return (void *)(uintptr_t)req.user_addr;
    }
    return mmap(addr, len, prot, flags, fd, off);
}
static int my_munmap(void *addr, size_t len) {
    if (g_drm_fd >= 0 && addr) {
        struct ls_drm_munmap_bo req = { .user_addr = (uint64_t)(uintptr_t)addr, .size = (uint64_t)len };
        if (ioctl(g_drm_fd, LS_DRM_IOCTL_MUNMAP_BO, &req) == 0) return 0;
    }
    return munmap(addr, len);
}
static void *my_memalign(size_t align, size_t size) {
    void *p = NULL;
    if (align < sizeof(void *)) align = sizeof(void *);
    return posix_memalign(&p, align, size) == 0 ? p : NULL;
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
    if (strcmp(name, "mmap") == 0 || strcmp(name, "mmap64") == 0) return (void *)my_mmap;
    if (strcmp(name, "munmap") == 0)              return (void *)my_munmap;
    if (strcmp(name, "memalign") == 0)            return (void *)my_memalign;
    if (strcmp(name, "clock_nanosleep") == 0)     return (void *)my_clock_nanosleep;
    return NULL;
}

static void segv_handler(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = ucv;
    uint64_t rip = uc->uc_mcontext->__ss.__rip;
    size_t off = 0;
    const char *mod = elfhost_find_addr((void *)rip, &off);
    fprintf(stderr, "CRASH sig=%d addr=%p rip=0x%llx (%s + 0x%zx)\n",
            sig, si->si_addr, (unsigned long long)rip, mod ? mod : "?", off);
    _exit(139);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(10);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);

    /* Load test H.264 IDR slice (NALU 3 at offset 664+3 = 667, len 1909) and NV12 oracle */
    FILE *fh = fopen("/tmp/ls_test_128x128.h264", "rb");
    FILE *fr = fopen("/tmp/ls_test_128x128_ref.nv12", "rb");
    if (!fh || !fr) { fprintf(stderr, "Missing /tmp/ls_test_128x128.{h264,_ref.nv12}\n"); return 1; }
    uint8_t h264[4096], ref_nv12[128 * 128 * 3 / 2];
    size_t h264_len = fread(h264, 1, sizeof h264, fh);
    size_t ref_len  = fread(ref_nv12, 1, sizeof ref_nv12, fr);
    fclose(fh); fclose(fr);
    if (h264_len < 670 || ref_len != sizeof(ref_nv12)) { fprintf(stderr, "Bad test file sizes\n"); return 1; }
    const uint8_t *slice_nal = h264 + 667;
    uint32_t slice_len = (uint32_t)(h264_len - 667);

    g_drm_fd = open("/dev/dri/renderD128", O_RDWR);
    if (g_drm_fd < 0) { perror("open /dev/dri/renderD128"); return 2; }

    elfhost_resolver res = { .resolve = vpu_resolve };
    char err[512] = {0};
    const char *home = getenv("HOME");
    char so_path[512];
    snprintf(so_path, sizeof so_path, "%s/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu/dri/gf_drv_video.so", home ? home : ".");
    elfhost_module *m = elfhost_load(so_path,
                                     &res, NULL, err, sizeof err);
    if (!m) { fprintf(stderr, "elfhost_load failed: %s\n", err); return 3; }

    typedef VAStatus (*va_init_fn)(ls_va_ctx *);
    va_init_fn init_fn = (va_init_fn)elfhost_sym(m, "__vaDriverInit_1_14");
    uint32_t *ll = (uint32_t *)elfhost_sym_any(m, "hantro_log_level");
    if (ll) *ll = 9;

    ls_va_vtable vt; memset(&vt, 0, sizeof vt);
    uint8_t vpp[512]; memset(vpp, 0, sizeof vpp);
    ls_drm_state dstate = { .fd = g_drm_fd, .auth_type = 2 };
    ls_va_ctx ctx; memset(&ctx, 0, sizeof ctx);
    ctx.vtable = &vt; ctx.vtable_vpp = vpp; ctx.display_type = 0x20; ctx.drm_state = &dstate;

    VAStatus st = init_fn(&ctx);
    if (ll) *ll = 9;
    printf("[1] vaDriverInit -> st=%d (%s)\n", st, ctx.str_vendor ? ctx.str_vendor : "?");
    if (st != 0) return 4;

    VAConfigID cfg = VA_INVALID_ID;
    VAConfigAttrib attr = { .type = 1 /* VAConfigAttribRTFormat */, .value = VA_RT_FORMAT_YUV420 };
    st = vt.vaCreateConfig(&ctx, VAProfileH264ConstrainedBaseline, VAEntrypointVLD, &attr, 1, &cfg);
    printf("[2] vaCreateConfig(H264CBP, VLD) -> st=%d cfg=0x%x\n", st, cfg);
    if (st != 0) return 5;

    VASurfaceID surf = VA_INVALID_SURFACE;
    st = vt.vaCreateSurfaces(&ctx, 128, 128, VA_RT_FORMAT_YUV420, 1, &surf);
    printf("[3] vaCreateSurfaces(128x128) -> st=%d surf=0x%x\n", st, surf);
    if (st != 0) return 6;

    VAContextID vctx = VA_INVALID_ID;
    st = vt.vaCreateContext(&ctx, cfg, 128, 128, VA_PROGRESSIVE, &surf, 1, &vctx);
    printf("[4] vaCreateContext -> st=%d vctx=0x%x\n", st, vctx);
    if (st != 0) return 7;

    /* Fill exact H.264 PictureParameter, IQMatrix, SliceParameter, SliceData */
    VAPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof pic);
    pic.CurrPic.picture_id = surf;
    pic.CurrPic.frame_idx = 0;
    pic.CurrPic.flags = 0;
    pic.CurrPic.TopFieldOrderCnt = 0;
    pic.CurrPic.BottomFieldOrderCnt = 0;
    for (int i = 0; i < 16; i++) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    pic.picture_width_in_mbs_minus1  = 7;
    pic.picture_height_in_mbs_minus1 = 7;
    pic.num_ref_frames = 1;
    pic.seq_fields.bits.chroma_format_idc = 1;
    pic.seq_fields.bits.frame_mbs_only_flag = 1;
    pic.seq_fields.bits.direct_8x8_inference_flag = 1;
    pic.seq_fields.bits.log2_max_frame_num_minus4 = 0;
    pic.seq_fields.bits.pic_order_cnt_type = 2;
    pic.pic_init_qp_minus26 = -3;
    pic.pic_init_qs_minus26 = 0;
    pic.chroma_qp_index_offset = -2;
    pic.second_chroma_qp_index_offset = -2;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    pic.pic_fields.bits.reference_pic_flag = 1;
    pic.frame_num = 0;

    VAIQMatrixBufferH264 iq;
    memset(&iq, 16, sizeof iq); /* default flat scaling list = 16 */

    VASliceParameterBufferH264 sl;
    memset(&sl, 0, sizeof sl);
    sl.slice_data_size = slice_len;
    sl.slice_data_offset = 0;
    sl.slice_data_flag = 0; /* VA_SLICE_DATA_FLAG_ALL */
    sl.slice_data_bit_offset = 36;
    sl.first_mb_in_slice = 0;
    sl.slice_type = 7; /* I-slice */
    sl.slice_qp_delta = 11;
    sl.disable_deblocking_filter_idc = 0;
    for (int i = 0; i < 32; i++) {
        sl.RefPicList0[i].picture_id = VA_INVALID_SURFACE; sl.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
        sl.RefPicList1[i].picture_id = VA_INVALID_SURFACE; sl.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }

    VABufferID bufs[4];
    st  = vt.vaCreateBuffer(&ctx, vctx, VAPictureParameterBufferType, sizeof pic, 1, &pic, &bufs[0]);
    st |= vt.vaCreateBuffer(&ctx, vctx, VAIQMatrixBufferType,         sizeof iq,  1, &iq,  &bufs[1]);
    st |= vt.vaCreateBuffer(&ctx, vctx, VASliceParameterBufferType,   sizeof sl,  1, &sl,  &bufs[2]);
    st |= vt.vaCreateBuffer(&ctx, vctx, VASliceDataBufferType,        slice_len,  1, (void *)slice_nal, &bufs[3]);
    printf("[5] vaCreateBuffer x4 -> st=%d\n", st);
    if (st != 0) return 8;

    st = vt.vaBeginPicture(&ctx, vctx, surf);
    printf("[6] vaBeginPicture -> st=%d\n", st);
    st = vt.vaRenderPicture(&ctx, vctx, bufs, 4);
    printf("[7] vaRenderPicture -> st=%d\n", st);
    st = vt.vaEndPicture(&ctx, vctx);
    printf("[8] vaEndPicture -> st=%d\n", st);
    if (st != 0) return 9;
    st = vt.vaSyncSurface(&ctx, surf);
    printf("[9] vaSyncSurface -> st=%d\n", st);

    VAImage img;
    memset(&img, 0, sizeof img);
    st = vt.vaDeriveImage(&ctx, surf, &img);
    printf("[10] vaDeriveImage -> st=%d img=0x%x %ux%u fourcc=0x%08x pitches=%u,%u offsets=%u,%u\n",
           st, img.image_id, img.width, img.height, img.format.fourcc,
           img.pitches[0], img.pitches[1], img.offsets[0], img.offsets[1]);
    if (st == 0) {
        uint8_t *ptr = NULL;
        st = vt.vaMapBuffer(&ctx, img.buf, (void **)&ptr);
        printf("[11] vaMapBuffer -> st=%d ptr=%p\n", st, (void *)ptr);
        if (st == 0 && ptr) {
            int max_y_diff = 0, max_uv_diff = 0;
            uint64_t sum_y_diff = 0, sum_uv_diff = 0;
            for (int y = 0; y < 128; y++) {
                const uint8_t *hw = ptr + img.offsets[0] + y * img.pitches[0];
                const uint8_t *rf = ref_nv12 + y * 128;
                for (int x = 0; x < 128; x++) {
                    int d = abs((int)hw[x] - (int)rf[x]);
                    if (d > max_y_diff) max_y_diff = d;
                    sum_y_diff += (uint64_t)d;
                }
            }
            for (int y = 0; y < 64; y++) {
                const uint8_t *hw = ptr + img.offsets[1] + y * img.pitches[1];
                const uint8_t *rf = ref_nv12 + 128 * 128 + y * 128;
                for (int x = 0; x < 128; x++) {
                    int d = abs((int)hw[x] - (int)rf[x]);
                    if (d > max_uv_diff) max_uv_diff = d;
                    sum_uv_diff += (uint64_t)d;
                }
            }
            printf("=== HW DECODE PIXEL COMPARE vs FFMPEG ORACLE ===\n");
            printf("  Y  plane: max_diff=%d, mean_diff=%.4f  (first 8 HW: %02x %02x %02x %02x %02x %02x %02x %02x | REF: %02x %02x %02x %02x %02x %02x %02x %02x)\n",
                   max_y_diff, (double)sum_y_diff / (128.0 * 128.0),
                   ptr[img.offsets[0]+0], ptr[img.offsets[0]+1], ptr[img.offsets[0]+2], ptr[img.offsets[0]+3],
                   ptr[img.offsets[0]+4], ptr[img.offsets[0]+5], ptr[img.offsets[0]+6], ptr[img.offsets[0]+7],
                   ref_nv12[0], ref_nv12[1], ref_nv12[2], ref_nv12[3], ref_nv12[4], ref_nv12[5], ref_nv12[6], ref_nv12[7]);
            printf("  UV plane: max_diff=%d, mean_diff=%.4f\n",
                   max_uv_diff, (double)sum_uv_diff / (128.0 * 64.0));
            vt.vaUnmapBuffer(&ctx, img.buf);
        }
        vt.vaDestroyImage(&ctx, img.image_id);
    }

    for (int i = 0; i < 4; i++) vt.vaDestroyBuffer(&ctx, bufs[i]);
    vt.vaDestroyContext(&ctx, vctx);
    vt.vaDestroySurfaces(&ctx, &surf, 1);
    vt.vaDestroyConfig(&ctx, cfg);
    vt.vaTerminate(&ctx);
    close(g_drm_fd);
    return 0;
}
