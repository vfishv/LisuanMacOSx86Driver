/*
 * ls-vpu/ls_va_av1.c — Lisuan 7G100 VC9000D AV1 8/10-bit VA-API hardware decoder
 *
 * Shares the global gf_drv_video.so + IOAccelLsDRMClient VA-API context initialized
 * by ls_va_h264.c. Supports VAProfileAV1Profile0 (8-bit NV12 & 10-bit P010).
 */
#include "ls_va_av1.h"
#include "ls_vpu_simd.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern int ls_va_shared_init(void **out_ctx, void **out_vt, pthread_mutex_t **out_lock);

/* ---- libva 1.14 AV1 ABI types (va/va.h + va/va_dec_av1.h) ---- */
typedef int VAStatus;
typedef int VAProfile;
typedef int VAEntrypoint;
typedef uint32_t VAConfigID;
typedef uint32_t VAContextID;
typedef uint32_t VASurfaceID;
typedef uint32_t VABufferID;
typedef uint32_t VAImageID;

#define VA_INVALID_ID            0xffffffffu
#define VA_INVALID_SURFACE       0xffffffffu
#define VA_RT_FORMAT_YUV420      0x00000001u
#define VA_RT_FORMAT_YUV420_10   0x00000100u
#define VA_PROGRESSIVE           0x00000001u

#define VAProfileAV1Profile0     32
#define VAEntrypointVLD          1

#define VAPictureParameterBufferType 0
#define VASliceParameterBufferType   4
#define VASliceDataBufferType        5

typedef struct { uint32_t type; uint32_t value; } VAConfigAttrib;

typedef struct {
    uint32_t fourcc, byte_order, bits_per_pixel, depth;
    uint32_t red_mask, green_mask, blue_mask, alpha_mask;
    uint32_t va_reserved[4];
} VAImageFormat;

typedef struct {
    VAImageID image_id;
    VAImageFormat format;
    VABufferID buf;
    uint16_t width, height;
    uint32_t data_size, num_planes;
    uint32_t pitches[3], offsets[3];
    int32_t num_palette_entries, entry_bytes;
    int8_t component_order[4];
    uint32_t va_reserved[4];
} VAImage;

typedef struct {
    union {
        struct {
            uint32_t enabled                : 1;
            uint32_t update_map             : 1;
            uint32_t temporal_update        : 1;
            uint32_t update_data            : 1;
            uint32_t reserved               : 28;
        } bits;
        uint32_t value;
    } segment_info_fields;
    int16_t feature_data[8][8];
    uint8_t feature_mask[8];
    uint32_t va_reserved[4];
} VASegmentationStructAV1;

typedef struct {
    union {
        struct {
            uint32_t apply_grain              : 1;
            uint32_t chroma_scaling_from_luma : 1;
            uint32_t grain_scaling_minus_8    : 2;
            uint32_t ar_coeff_lag             : 2;
            uint32_t ar_coeff_shift_minus_6   : 2;
            uint32_t grain_scale_shift        : 2;
            uint32_t overlap_flag             : 1;
            uint32_t clip_to_restricted_range : 1;
            uint32_t reserved                 : 20;
        } bits;
        uint32_t value;
    } film_grain_info_fields;
    uint16_t grain_seed;
    uint8_t num_y_points;
    uint8_t point_y_value[14];
    uint8_t point_y_scaling[14];
    uint8_t num_cb_points;
    uint8_t point_cb_value[10];
    uint8_t point_cb_scaling[10];
    uint8_t num_cr_points;
    uint8_t point_cr_value[10];
    uint8_t point_cr_scaling[10];
    int8_t  ar_coeffs_y[24];
    int8_t  ar_coeffs_cb[25];
    int8_t  ar_coeffs_cr[25];
    uint8_t cb_mult;
    uint8_t cb_luma_mult;
    uint16_t cb_offset;
    uint8_t cr_mult;
    uint8_t cr_luma_mult;
    uint16_t cr_offset;
    uint32_t va_reserved[4];
} VAFilmGrainStructAV1;

typedef struct {
    uint32_t wmtype;
    int32_t  wmmat[8];
    uint8_t  invalid;
    uint32_t va_reserved[4];
} VAWarpedMotionParamsAV1;

typedef struct {
    uint8_t profile;
    uint8_t order_hint_bits_minus_1;
    uint8_t bit_depth_idx;
    uint8_t matrix_coefficients;
    union {
        struct {
            uint32_t still_picture              : 1;
            uint32_t use_128x128_superblock     : 1;
            uint32_t enable_filter_intra        : 1;
            uint32_t enable_intra_edge_filter   : 1;
            uint32_t enable_interintra_compound : 1;
            uint32_t enable_masked_compound     : 1;
            uint32_t enable_dual_filter         : 1;
            uint32_t enable_order_hint          : 1;
            uint32_t enable_jnt_comp            : 1;
            uint32_t enable_cdef                : 1;
            uint32_t mono_chrome                : 1;
            uint32_t color_range                : 1;
            uint32_t subsampling_x              : 1;
            uint32_t subsampling_y              : 1;
            uint32_t chroma_sample_position     : 2;
            uint32_t film_grain_params_present  : 1;
            uint32_t reserved                   : 15;
        } fields;
        uint32_t value;
    } seq_info_fields;

    VASurfaceID current_frame;
    uint32_t current_display_picture;
    uint32_t anchor_frames_num;
    VASurfaceID *anchor_frames_list;

    uint16_t frame_width_minus1;
    uint16_t frame_height_minus1;
    uint16_t output_frame_width_in_tiles_minus_1;
    uint16_t output_frame_height_in_tiles_minus_1;

    VASurfaceID ref_frame_map[8];
    uint8_t ref_frame_idx[7];
    uint8_t primary_ref_frame;
    uint8_t order_hint;

    VASegmentationStructAV1 seg_info;
    VAFilmGrainStructAV1    film_grain_info;

    uint8_t  tile_cols;
    uint8_t  tile_rows;
    uint16_t width_in_sbs_minus_1[63];
    uint16_t height_in_sbs_minus_1[63];
    uint16_t tile_count_minus_1;
    uint16_t context_update_tile_id;

    union {
        struct {
            uint32_t frame_type                   : 2;
            uint32_t show_frame                   : 1;
            uint32_t showable_frame               : 1;
            uint32_t error_resilient_mode         : 1;
            uint32_t disable_cdf_update           : 1;
            uint32_t allow_screen_content_tools   : 1;
            uint32_t force_integer_mv             : 1;
            uint32_t allow_intrabc                : 1;
            uint32_t use_superres                 : 1;
            uint32_t allow_high_precision_mv      : 1;
            uint32_t is_motion_mode_switchable    : 1;
            uint32_t use_ref_frame_mvs            : 1;
            uint32_t disable_frame_end_update_cdf : 1;
            uint32_t uniform_tile_spacing_flag    : 1;
            uint32_t allow_warped_motion          : 1;
            uint32_t large_scale_tile             : 1;
            uint32_t reserved                     : 15;
        } bits;
        uint32_t value;
    } pic_info_fields;

    uint8_t superres_scale_denominator;
    uint8_t interp_filter;
    uint8_t filter_level[2];
    uint8_t filter_level_u;
    uint8_t filter_level_v;

    union {
        struct {
            uint8_t sharpness_level         : 3;
            uint8_t mode_ref_delta_enabled  : 1;
            uint8_t mode_ref_delta_update   : 1;
            uint8_t reserved                : 3;
        } bits;
        uint8_t value;
    } loop_filter_info_fields;

    int8_t  ref_deltas[8];
    int8_t  mode_deltas[2];
    uint8_t base_qindex;
    int8_t  y_dc_delta_q;
    int8_t  u_dc_delta_q;
    int8_t  u_ac_delta_q;
    int8_t  v_dc_delta_q;
    int8_t  v_ac_delta_q;

    union {
        struct {
            uint16_t using_qmatrix : 1;
            uint16_t qm_y          : 4;
            uint16_t qm_u          : 4;
            uint16_t qm_v          : 4;
            uint16_t reserved      : 3;
        } bits;
        uint16_t value;
    } qmatrix_fields;

    union {
        struct {
            uint32_t delta_q_present_flag  : 1;
            uint32_t log2_delta_q_res      : 2;
            uint32_t delta_lf_present_flag : 1;
            uint32_t log2_delta_lf_res     : 2;
            uint32_t delta_lf_multi        : 1;
            uint32_t tx_mode               : 2;
            uint32_t reference_select      : 1;
            uint32_t reduced_tx_set_used   : 1;
            uint32_t skip_mode_present     : 1;
            uint32_t reserved              : 20;
        } bits;
        uint32_t value;
    } mode_control_fields;

    uint8_t cdef_damping_minus_3;
    uint8_t cdef_bits;
    uint8_t cdef_y_strengths[8];
    uint8_t cdef_uv_strengths[8];

    union {
        struct {
            uint16_t yframe_restoration_type  : 2;
            uint16_t cbframe_restoration_type : 2;
            uint16_t crframe_restoration_type : 2;
            uint16_t lr_unit_shift            : 2;
            uint16_t lr_uv_shift              : 1;
            uint16_t reserved                 : 7;
        } bits;
        uint16_t value;
    } loop_restoration_fields;

    VAWarpedMotionParamsAV1 wm[7];
    uint32_t va_reserved[8];
} VADecPictureParameterBufferAV1;

typedef struct {
    uint32_t slice_data_size;
    uint32_t slice_data_offset;
    uint32_t slice_data_flag;
    uint16_t tile_row;
    uint16_t tile_column;
    uint16_t tg_start;
    uint16_t tg_end;
    uint8_t  anchor_frame_idx;
    uint16_t tile_idx_in_tile_list;
    uint32_t va_reserved[4];
} VASliceParameterBufferAV1;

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
    uint32_t type;
    uint32_t flags;
    struct {
        uint32_t type;
        uint32_t pad;
        union { int32_t i; float f; void *p; } value;
    } value;
} VASurfaceAttrib;

typedef VAStatus (*PFN_vaCreateSurfaces2)(
    void *ctx, unsigned int format, unsigned int width, unsigned int height,
    VASurfaceID *surfaces, unsigned int num_surfaces,
    VASurfaceAttrib *attrib_list, unsigned int num_attribs);

static void *g_ctx = NULL;
static ls_va_vtable *g_vt = NULL;
static pthread_mutex_t *g_lock = NULL;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static bool ensure_va(void) {
    if (g_ctx && g_vt && g_lock) return true;
    void *c = NULL, *v = NULL;
    pthread_mutex_t *l = NULL;
    if (ls_va_shared_init(&c, &v, &l) != 0) return false;
    g_ctx = c;
    g_vt = (ls_va_vtable *)v;
    g_lock = l;
    return true;
}

bool ls_va_av1_available(void) {
    return ensure_va();
}

int ls_va_av1_open(LsVaAv1Dec *d, unsigned coded_w, unsigned coded_h, int bit_depth) {
    if (!d) return -1;
    memset(d, 0, sizeof *d);
    d->cfg_id = VA_INVALID_ID;
    d->ctx_id = VA_INVALID_ID;
    for (int i = 0; i < LSVA_AV1_MAX_SURFACES; i++) d->surfs[i] = VA_INVALID_SURFACE;
    for (int i = 0; i < 8; i++) d->ref_surf[i] = -1;
    d->cur_surf = -1;
    d->bit_depth = (bit_depth > 8) ? 10 : 8;
    d->verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    /* Align width to 256 and height to 128:
     * gf_drv_video.so's hantro_driver_data_init (0x2871c) initializes global
     * hw_codec_info->w_align (+0x8c) = 256 and h_align (+0x90) = 64, but on
     * the first AV1 frame hantro_decoder_av1_decode_picture (0x60583..0x605c1,
     * inlined get_align 0x60950) overwrites global w_align = 16, h_align = 1.
     * Subsequent vaCreateSurfaces2 calls allocate BOs with 16B stride while
     * set_default_ppcfg (0x4b1d6, shaper) still requires 256B PP stride.
     * If surface->bo_size < needed_pp_size, hantro_decoder_ensure_pp_data
     * (0x4a5ce -> 0x4a6a8 -> 0x4a6b7) calls hantro_enter_surface_domain() on
     * a surface already locked at 0x60154 -> permanent self-deadlock.
     * Aligning coded_w to 256 guarantees coded_w*bpp >= ALIGN(w*bpp, 256)
     * for both 8-bit NV12 and 10-bit P010 regardless of global w_align. */
    coded_w = (coded_w + 255u) & ~255u;
    coded_h = (coded_h + 127u) & ~127u;
    if (coded_w < 256u) coded_w = 256u;
    if (coded_h < 128u) coded_h = 128u;
    d->coded_w = coded_w;
    d->coded_h = coded_h;

    if (!ensure_va()) return -1;

    uint32_t rt_fmt = (d->bit_depth > 8) ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    VAConfigAttrib attr = { .type = 1, .value = rt_fmt };

    pthread_mutex_lock(g_lock);
    VAStatus st = g_vt->vaCreateConfig(g_ctx, VAProfileAV1Profile0, VAEntrypointVLD, &attr, 1, &d->cfg_id);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-av1] vaCreateConfig(fmt=0x%x) failed st=%d\n", rt_fmt, st);
        pthread_mutex_unlock(g_lock);
        return -1;
    }

    PFN_vaCreateSurfaces2 fn_cs2 = (PFN_vaCreateSurfaces2)(((void **)g_vt)[0x168 / 8]);
    if (fn_cs2) {
        VASurfaceAttrib sa;
        memset(&sa, 0, sizeof sa);
        sa.type = 1;  /* VASurfaceAttribPixelFormat */
        sa.flags = 2; /* VA_SURFACE_ATTRIB_SETTABLE */
        sa.value.type = 1; /* VAGenericValueTypeInteger */
        sa.value.value.i = (d->bit_depth > 8) ? 0x30313050 /* P010 */ : 0x3231564e /* NV12 */;
        st = fn_cs2(g_ctx, rt_fmt, coded_w, coded_h, d->surfs, LSVA_AV1_MAX_SURFACES, &sa, 1);
    } else {
        st = g_vt->vaCreateSurfaces(g_ctx, (int)coded_w, (int)coded_h, (int)rt_fmt,
                                    LSVA_AV1_MAX_SURFACES, d->surfs);
    }
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-av1] vaCreateSurfaces(%ux%u fmt=0x%x) failed st=%d\n", coded_w, coded_h, rt_fmt, st);
        g_vt->vaDestroyConfig(g_ctx, d->cfg_id);
        d->cfg_id = VA_INVALID_ID;
        pthread_mutex_unlock(g_lock);
        return -1;
    }
    d->n_surfs = LSVA_AV1_MAX_SURFACES;

    st = g_vt->vaCreateContext(g_ctx, d->cfg_id, (int)coded_w, (int)coded_h,
                               VA_PROGRESSIVE, d->surfs, d->n_surfs, &d->ctx_id);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-av1] vaCreateContext failed st=%d\n", st);
        g_vt->vaDestroySurfaces(g_ctx, d->surfs, d->n_surfs);
        g_vt->vaDestroyConfig(g_ctx, d->cfg_id);
        d->cfg_id = VA_INVALID_ID;
        d->n_surfs = 0;
        pthread_mutex_unlock(g_lock);
        return -1;
    }

    pthread_mutex_unlock(g_lock);
    return 0;
}

void ls_va_av1_close(LsVaAv1Dec *d) {
    if (!d) return;
    if (g_ctx && g_vt && g_lock) {
        pthread_mutex_lock(g_lock);
        if (d->ctx_id != VA_INVALID_ID) { g_vt->vaDestroyContext(g_ctx, d->ctx_id); d->ctx_id = VA_INVALID_ID; }
        if (d->n_surfs > 0) { g_vt->vaDestroySurfaces(g_ctx, d->surfs, d->n_surfs); d->n_surfs = 0; }
        if (d->cfg_id != VA_INVALID_ID) { g_vt->vaDestroyConfig(g_ctx, d->cfg_id); d->cfg_id = VA_INVALID_ID; }
        pthread_mutex_unlock(g_lock);
    }
}

static int alloc_free_surf(const LsVaAv1Dec *d) {
    bool used[LSVA_AV1_MAX_SURFACES] = {0};
    for (int i = 0; i < 8; i++) {
        if (d->ref_surf[i] >= 0 && d->ref_surf[i] < d->n_surfs)
            used[d->ref_surf[i]] = true;
    }
    for (int i = 0; i < d->n_surfs; i++) if (!used[i] && i != d->cur_surf) return i;
    for (int i = 0; i < d->n_surfs; i++) if (!used[i]) return i;
    return 0;
}

static int submit_av1_frame(LsVaAv1Dec *d, const Av1FrameHeader *fh,
                            const uint8_t *data, size_t data_len,
                            const Av1TileDesc *tiles, int n_tiles) {
    if (!d->ps.seq.valid || !fh || !fh->valid || n_tiles <= 0) return -1;
    const Av1SeqHeader *seq = &d->ps.seq;

    /* Dynamic resolution / superres / bit-depth growth: reopen surfaces BEFORE
     * submitting so gf_drv_video.so never enters hantro_decoder_ensure_pp_data
     * (0x4a6a8). Per build_dec_reso (0x60998..0x609f5) and decode_frames
     * (0x61bb1..0x61be7), PP sizing and pic.frame_width_minus1 use upscaled_width. */
    int req_bd = (seq->bit_depth > 8) ? 10 : 8;
    unsigned req_w = (fh->upscaled_width > fh->frame_width) ? fh->upscaled_width : fh->frame_width;
    if (req_w > d->coded_w || fh->frame_height > d->coded_h || req_bd != d->bit_depth) {
        Av1ParserState saved_ps = d->ps;
        ls_va_av1_close(d);
        if (ls_va_av1_open(d, req_w, fh->frame_height, req_bd) != 0) return -1;
        d->ps = saved_ps;
        seq = &d->ps.seq;
    }

    int surf_idx = alloc_free_surf(d);
    VASurfaceID surf_id = d->surfs[surf_idx];

    VADecPictureParameterBufferAV1 pic;
    memset(&pic, 0, sizeof pic);

    pic.profile                 = seq->seq_profile;
    pic.order_hint_bits_minus_1 = seq->order_hint_bits_minus_1;
    pic.bit_depth_idx           = (seq->bit_depth == 12) ? 2 : (seq->bit_depth == 10 ? 1 : 0);
    pic.matrix_coefficients     = seq->matrix_coefficients;

    pic.seq_info_fields.fields.still_picture              = seq->still_picture;
    pic.seq_info_fields.fields.use_128x128_superblock     = seq->use_128x128_superblock;
    pic.seq_info_fields.fields.enable_filter_intra        = seq->enable_filter_intra;
    pic.seq_info_fields.fields.enable_intra_edge_filter   = seq->enable_intra_edge_filter;
    pic.seq_info_fields.fields.enable_interintra_compound = seq->enable_interintra_compound;
    pic.seq_info_fields.fields.enable_masked_compound     = seq->enable_masked_compound;
    pic.seq_info_fields.fields.enable_dual_filter         = seq->enable_dual_filter;
    pic.seq_info_fields.fields.enable_order_hint          = seq->enable_order_hint;
    pic.seq_info_fields.fields.enable_jnt_comp            = seq->enable_jnt_comp;
    pic.seq_info_fields.fields.enable_cdef                = seq->enable_cdef;
    pic.seq_info_fields.fields.mono_chrome                = seq->mono_chrome;
    pic.seq_info_fields.fields.color_range                = seq->color_range;
    pic.seq_info_fields.fields.subsampling_x              = seq->subsampling_x;
    pic.seq_info_fields.fields.subsampling_y              = seq->subsampling_y;
    pic.seq_info_fields.fields.chroma_sample_position     = seq->chroma_sample_position;
    pic.seq_info_fields.fields.film_grain_params_present  = seq->film_grain_params_present;

    pic.current_frame           = surf_id;
    pic.current_display_picture = surf_id;
    pic.frame_width_minus1      = (uint16_t)(req_w - 1);
    pic.frame_height_minus1     = (uint16_t)(fh->frame_height - 1);

    for (int i = 0; i < 8; i++) {
        pic.ref_frame_map[i] = (d->ref_surf[i] >= 0) ? d->surfs[d->ref_surf[i]] : VA_INVALID_SURFACE;
    }
    memcpy(pic.ref_frame_idx, fh->ref_frame_idx, 7);
    pic.primary_ref_frame = fh->primary_ref_frame;
    pic.order_hint        = fh->order_hint;

    pic.seg_info.segment_info_fields.bits.enabled         = fh->seg.enabled;
    pic.seg_info.segment_info_fields.bits.update_map      = fh->seg.update_map;
    pic.seg_info.segment_info_fields.bits.temporal_update = fh->seg.temporal_update;
    pic.seg_info.segment_info_fields.bits.update_data     = fh->seg.update_data;
    memcpy(pic.seg_info.feature_data, fh->seg.feature_data, sizeof pic.seg_info.feature_data);
    memcpy(pic.seg_info.feature_mask, fh->seg.feature_mask, sizeof pic.seg_info.feature_mask);

    if (fh->fg.apply_grain) {
        pic.film_grain_info.film_grain_info_fields.bits.apply_grain              = 1;
        pic.film_grain_info.film_grain_info_fields.bits.chroma_scaling_from_luma = fh->fg.chroma_scaling_from_luma;
        pic.film_grain_info.film_grain_info_fields.bits.grain_scaling_minus_8    = fh->fg.grain_scaling_minus_8;
        pic.film_grain_info.film_grain_info_fields.bits.ar_coeff_lag             = fh->fg.ar_coeff_lag;
        pic.film_grain_info.film_grain_info_fields.bits.ar_coeff_shift_minus_6   = fh->fg.ar_coeff_shift_minus_6;
        pic.film_grain_info.film_grain_info_fields.bits.grain_scale_shift        = fh->fg.grain_scale_shift;
        pic.film_grain_info.film_grain_info_fields.bits.overlap_flag             = fh->fg.overlap_flag;
        pic.film_grain_info.film_grain_info_fields.bits.clip_to_restricted_range = fh->fg.clip_to_restricted_range;
        pic.film_grain_info.grain_seed    = fh->fg.grain_seed;
        pic.film_grain_info.num_y_points  = fh->fg.num_y_points;
        memcpy(pic.film_grain_info.point_y_value,    fh->fg.point_y_value,    14);
        memcpy(pic.film_grain_info.point_y_scaling,  fh->fg.point_y_scaling,  14);
        pic.film_grain_info.num_cb_points = fh->fg.num_cb_points;
        memcpy(pic.film_grain_info.point_cb_value,   fh->fg.point_cb_value,   10);
        memcpy(pic.film_grain_info.point_cb_scaling, fh->fg.point_cb_scaling, 10);
        pic.film_grain_info.num_cr_points = fh->fg.num_cr_points;
        memcpy(pic.film_grain_info.point_cr_value,   fh->fg.point_cr_value,   10);
        memcpy(pic.film_grain_info.point_cr_scaling, fh->fg.point_cr_scaling, 10);
        memcpy(pic.film_grain_info.ar_coeffs_y,      fh->fg.ar_coeffs_y,      24);
        memcpy(pic.film_grain_info.ar_coeffs_cb,     fh->fg.ar_coeffs_cb,     25);
        memcpy(pic.film_grain_info.ar_coeffs_cr,     fh->fg.ar_coeffs_cr,     25);
        pic.film_grain_info.cb_mult      = fh->fg.cb_mult;
        pic.film_grain_info.cb_luma_mult = fh->fg.cb_luma_mult;
        pic.film_grain_info.cb_offset    = fh->fg.cb_offset;
        pic.film_grain_info.cr_mult      = fh->fg.cr_mult;
        pic.film_grain_info.cr_luma_mult = fh->fg.cr_luma_mult;
        pic.film_grain_info.cr_offset    = fh->fg.cr_offset;
    }

    pic.tile_cols = fh->tile_cols;
    pic.tile_rows = fh->tile_rows;
    for (int i = 0; i < 63; i++) {
        pic.width_in_sbs_minus_1[i]  = fh->width_in_sbs_minus_1[i];
        pic.height_in_sbs_minus_1[i] = fh->height_in_sbs_minus_1[i];
    }
    pic.tile_count_minus_1     = (uint16_t)(n_tiles - 1);
    pic.context_update_tile_id = fh->context_update_tile_id;

    pic.pic_info_fields.bits.frame_type                   = fh->frame_type;
    pic.pic_info_fields.bits.show_frame                   = fh->show_frame;
    pic.pic_info_fields.bits.showable_frame               = fh->showable_frame;
    pic.pic_info_fields.bits.error_resilient_mode         = fh->error_resilient_mode;
    pic.pic_info_fields.bits.disable_cdf_update           = fh->disable_cdf_update;
    pic.pic_info_fields.bits.allow_screen_content_tools   = fh->allow_screen_content_tools;
    pic.pic_info_fields.bits.force_integer_mv             = fh->force_integer_mv;
    pic.pic_info_fields.bits.allow_intrabc                = fh->allow_intrabc;
    pic.pic_info_fields.bits.use_superres                 = fh->use_superres;
    pic.pic_info_fields.bits.allow_high_precision_mv      = fh->allow_high_precision_mv;
    pic.pic_info_fields.bits.is_motion_mode_switchable    = fh->is_motion_mode_switchable;
    pic.pic_info_fields.bits.use_ref_frame_mvs            = fh->use_ref_frame_mvs;
    pic.pic_info_fields.bits.disable_frame_end_update_cdf = fh->disable_frame_end_update_cdf;
    pic.pic_info_fields.bits.uniform_tile_spacing_flag    = fh->uniform_tile_spacing_flag;
    pic.pic_info_fields.bits.allow_warped_motion          = fh->allow_warped_motion;

    pic.superres_scale_denominator = fh->superres_denom;
    pic.interp_filter              = fh->interp_filter;
    pic.filter_level[0]            = fh->lf_level[0];
    pic.filter_level[1]            = fh->lf_level[1];
    pic.filter_level_u             = fh->lf_level_u;
    pic.filter_level_v             = fh->lf_level_v;

    pic.loop_filter_info_fields.bits.sharpness_level        = fh->lf_sharpness;
    pic.loop_filter_info_fields.bits.mode_ref_delta_enabled = fh->lf_delta_enabled;
    pic.loop_filter_info_fields.bits.mode_ref_delta_update  = fh->lf_delta_update;
    memcpy(pic.ref_deltas,  fh->ref_deltas,  8);
    memcpy(pic.mode_deltas, fh->mode_deltas, 2);

    pic.base_qindex  = fh->base_q_idx;
    pic.y_dc_delta_q = fh->y_dc_delta_q;
    pic.u_dc_delta_q = fh->u_dc_delta_q;
    pic.u_ac_delta_q = fh->u_ac_delta_q;
    pic.v_dc_delta_q = fh->v_dc_delta_q;
    pic.v_ac_delta_q = fh->v_ac_delta_q;

    pic.qmatrix_fields.bits.using_qmatrix = fh->using_qmatrix;
    pic.qmatrix_fields.bits.qm_y          = fh->qm_y;
    pic.qmatrix_fields.bits.qm_u          = fh->qm_u;
    pic.qmatrix_fields.bits.qm_v          = fh->qm_v;

    pic.mode_control_fields.bits.delta_q_present_flag  = fh->delta_q_present;
    pic.mode_control_fields.bits.log2_delta_q_res      = fh->delta_q_res;
    pic.mode_control_fields.bits.delta_lf_present_flag = fh->delta_lf_present;
    pic.mode_control_fields.bits.log2_delta_lf_res     = fh->delta_lf_res;
    pic.mode_control_fields.bits.delta_lf_multi        = fh->delta_lf_multi;
    pic.mode_control_fields.bits.tx_mode               = fh->tx_mode;
    pic.mode_control_fields.bits.reference_select      = fh->reference_select;
    pic.mode_control_fields.bits.reduced_tx_set_used   = fh->reduced_tx_set;
    pic.mode_control_fields.bits.skip_mode_present     = fh->skip_mode_present;

    pic.cdef_damping_minus_3 = fh->cdef_damping_minus_3;
    pic.cdef_bits            = fh->cdef_bits;
    for (int i = 0; i < 8; i++) {
        pic.cdef_y_strengths[i]  = (uint8_t)((fh->cdef_y_pri[i] << 2) | (fh->cdef_y_sec[i] & 3u));
        pic.cdef_uv_strengths[i] = (uint8_t)((fh->cdef_uv_pri[i] << 2) | (fh->cdef_uv_sec[i] & 3u));
    }

    pic.loop_restoration_fields.bits.yframe_restoration_type  = fh->lr_type[0];
    pic.loop_restoration_fields.bits.cbframe_restoration_type = fh->lr_type[1];
    pic.loop_restoration_fields.bits.crframe_restoration_type = fh->lr_type[2];
    pic.loop_restoration_fields.bits.lr_unit_shift            = fh->lr_unit_shift;
    pic.loop_restoration_fields.bits.lr_uv_shift              = fh->lr_uv_shift;

    for (int i = 0; i < 7; i++) {
        pic.wm[i].wmtype = fh->gm[i].wmtype;
        memcpy(pic.wm[i].wmmat, fh->gm[i].wmmat, sizeof pic.wm[i].wmmat);
        pic.wm[i].invalid = fh->gm[i].invalid;
    }

    VASliceParameterBufferAV1 *sl = calloc((size_t)n_tiles, sizeof(*sl));
    if (!sl) return -1;
    for (int i = 0; i < n_tiles; i++) {
        sl[i].slice_data_size   = tiles[i].data_size;
        sl[i].slice_data_offset = tiles[i].data_offset;
        sl[i].slice_data_flag   = 0; /* VA_SLICE_DATA_FLAG_ALL */
        sl[i].tile_row          = tiles[i].tile_row;
        sl[i].tile_column       = tiles[i].tile_col;
        sl[i].tg_start          = 0;
        sl[i].tg_end            = (uint16_t)(n_tiles - 1);
    }

    double t0 = now_ms();
    pthread_mutex_lock(g_lock);

    VABufferID bufs[3] = { VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID };
    VAStatus st = 0;
    st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VAPictureParameterBufferType, sizeof pic, 1, &pic, &bufs[0]);
    st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VASliceParameterBufferType, sizeof(*sl), (uint32_t)n_tiles, sl, &bufs[1]);
    st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VASliceDataBufferType, (uint32_t)data_len, 1, (void *)data, &bufs[2]);

    if (st == 0) st = g_vt->vaBeginPicture(g_ctx, d->ctx_id, surf_id);
    if (st == 0) st = g_vt->vaRenderPicture(g_ctx, d->ctx_id, bufs, 3);
    if (st == 0) st = g_vt->vaEndPicture(g_ctx, d->ctx_id);
    if (st == 0 && !fh->show_frame) g_vt->vaSyncSurface(g_ctx, surf_id);

    for (int i = 0; i < 3; i++) {
        if (bufs[i] != VA_INVALID_ID) g_vt->vaDestroyBuffer(g_ctx, bufs[i]);
    }
    pthread_mutex_unlock(g_lock);
    free(sl);

    d->last_hw_ms = now_ms() - t0;
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-av1] submit_av1_frame failed st=%d\n", st);
        return -1;
    }

    for (int i = 0; i < 8; i++) {
        if (fh->refresh_frame_flags & (1u << i)) d->ref_surf[i] = surf_idx;
    }
    av1_update_ref_slots(&d->ps, fh);

    if (fh->show_frame) {
        d->have_pic = true;
        d->cur_surf = surf_idx;
        d->cur_w    = (int)fh->upscaled_width;
        d->cur_h    = (int)fh->frame_height;
    }
    if (d->verbose) {
        fprintf(stderr, "[ls-av1] decoded surf=%d (%ux%u %dbit) type=%u oh=%u show=%u tiles=%d q=%u pr=%u ridx=%u,%u,%u,%u,%u,%u,%u rsel=%u skip=%u warp=%u mvs=%u lr=%u,%u,%u seg=%u gm=%u,%u,%u %.2fms\n",
                surf_idx, fh->frame_width, fh->frame_height, d->bit_depth,
                fh->frame_type, fh->order_hint, fh->show_frame, n_tiles,
                fh->base_q_idx, fh->primary_ref_frame,
                fh->ref_frame_idx[0], fh->ref_frame_idx[1], fh->ref_frame_idx[2], fh->ref_frame_idx[3],
                fh->ref_frame_idx[4], fh->ref_frame_idx[5], fh->ref_frame_idx[6],
                fh->reference_select, fh->skip_mode_present, fh->allow_warped_motion, fh->use_ref_frame_mvs,
                fh->lr_type[0], fh->lr_type[1], fh->lr_type[2], fh->seg.enabled,
                fh->gm[0].wmtype, fh->gm[1].wmtype, fh->gm[2].wmtype, d->last_hw_ms);
    }
    return fh->show_frame ? 1 : 0;
}

int ls_va_av1_decode_tu(LsVaAv1Dec *d, const uint8_t *tu, size_t len) {
    if (!d || !tu || len == 0) return -1;
    d->have_pic = false;

    size_t pos = 0;
    uint8_t obu_type = 0;
    const uint8_t *payload = NULL;
    size_t plen = 0;

    Av1TileDesc tiles[LSVA_AV1_MAX_TILES];
    int n_tiles = 0;
    int got_display = 0;

    while (av1_next_obu(tu, len, &pos, &obu_type, &payload, &plen)) {
        if (obu_type == AV1_OBU_SEQUENCE_HEADER) {
            if (av1_parse_seq_header(&d->ps.seq, payload, plen) != 0) return -1;
        } else if (obu_type == AV1_OBU_FRAME_HEADER || obu_type == AV1_OBU_REDUNDANT_FRAME_HEADER) {
            if (obu_type == AV1_OBU_REDUNDANT_FRAME_HEADER && d->ps.seen_frame_header) continue;
            Av1FrameHeader fh;
            if (av1_parse_frame_header(&d->ps, payload, plen, &fh, NULL) != 0) return -1;
            if (fh.show_existing_frame) {
                int s = d->ref_surf[fh.frame_to_show_map_idx];
                if (s >= 0) {
                    d->cur_surf = s;
                    d->cur_w = (int)d->ps.refs[fh.frame_to_show_map_idx].upscaled_width;
                    d->cur_h = (int)d->ps.refs[fh.frame_to_show_map_idx].frame_height;
                    d->have_pic = true;
                    got_display = 1;
                    if (d->verbose)
                        fprintf(stderr, "[ls-av1] show_existing_frame slot=%u -> surf=%d\n",
                                fh.frame_to_show_map_idx, s);
                }
                d->ps.seen_frame_header = false;
            } else {
                d->ps.cur_fh = fh;
                d->ps.seen_frame_header = true;
                n_tiles = 0;
            }
        } else if (obu_type == AV1_OBU_TILE_GROUP) {
            if (!d->ps.seen_frame_header) continue;
            int cnt = av1_parse_tile_group(&d->ps.cur_fh, payload, plen,
                                           (uint32_t)(payload - tu), tiles + n_tiles,
                                           LSVA_AV1_MAX_TILES - n_tiles);
            if (cnt < 0) return -1;
            n_tiles += cnt;
            int total_tiles = (int)d->ps.cur_fh.tile_cols * (int)d->ps.cur_fh.tile_rows;
            if (n_tiles >= total_tiles) {
                int r = submit_av1_frame(d, &d->ps.cur_fh, tu, len, tiles, n_tiles);
                d->ps.seen_frame_header = false;
                n_tiles = 0;
                if (r < 0) return -1;
                if (r > 0) got_display = 1;
            }
        } else if (obu_type == AV1_OBU_FRAME) {
            Av1FrameHeader fh;
            size_t hdr_bytes = 0;
            if (av1_parse_frame_header(&d->ps, payload, plen, &fh, &hdr_bytes) != 0) return -1;
            if (fh.show_existing_frame) {
                int s = d->ref_surf[fh.frame_to_show_map_idx];
                if (s >= 0) {
                    d->cur_surf = s;
                    d->cur_w = (int)d->ps.refs[fh.frame_to_show_map_idx].upscaled_width;
                    d->cur_h = (int)d->ps.refs[fh.frame_to_show_map_idx].frame_height;
                    d->have_pic = true;
                    got_display = 1;
                }
            } else {
                if (hdr_bytes > plen) return -1;
                int cnt = av1_parse_tile_group(&fh, payload + hdr_bytes, plen - hdr_bytes,
                                               (uint32_t)((payload + hdr_bytes) - tu),
                                               tiles, LSVA_AV1_MAX_TILES);
                if (cnt < 0) return -1;
                int r = submit_av1_frame(d, &fh, tu, len, tiles, cnt);
                if (r < 0) return -1;
                if (r > 0) got_display = 1;
            }
        }
    }
    return got_display;
}

int ls_va_av1_copy_frame(LsVaAv1Dec *d, int surf,
                         uint8_t *dst_y, size_t dst_y_stride,
                         uint8_t *dst_uv, size_t dst_uv_stride,
                         unsigned w, unsigned h) {
    if (!d || surf < 0 || surf >= d->n_surfs || !dst_y || !dst_uv) return -1;
    if (!g_ctx || !g_vt || !g_lock) return -1;

    VASurfaceID sid = d->surfs[surf];
    pthread_mutex_lock(g_lock);
    VAStatus st = g_vt->vaSyncSurface(g_ctx, sid);
    if (st != 0) { pthread_mutex_unlock(g_lock); return -1; }

    VAImage img;
    memset(&img, 0, sizeof img);
    st = g_vt->vaDeriveImage(g_ctx, sid, &img);
    if (st != 0) { pthread_mutex_unlock(g_lock); return -1; }

    uint8_t *ptr = NULL;
    st = g_vt->vaMapBuffer(g_ctx, img.buf, (void **)&ptr);
    if (st != 0 || !ptr) {
        g_vt->vaDestroyImage(g_ctx, img.image_id);
        pthread_mutex_unlock(g_lock);
        return -1;
    }

    unsigned bpp = (d->bit_depth > 8) ? 2u : 1u;
    unsigned copy_w = (w < img.width)  ? w : img.width;
    unsigned copy_h = (h < img.height) ? h : img.height;
    size_t row_bytes = (size_t)copy_w * bpp;

    const uint8_t *src_y = ptr + img.offsets[0];
    unsigned uv_h = copy_h / 2;
    const uint8_t *src_uv = ptr + img.offsets[1];
    uint32_t src_y_pitch  = img.pitches[0];
    uint32_t src_uv_pitch = img.pitches[1];

    /* Release global VA-API lock during pure CPU pixel transfer */
    pthread_mutex_unlock(g_lock);
    ls_vpu_copy_plane_nt(dst_y, dst_y_stride, src_y, src_y_pitch, row_bytes, copy_h);
    ls_vpu_copy_plane_nt(dst_uv, dst_uv_stride, src_uv, src_uv_pitch, row_bytes, uv_h);
    pthread_mutex_lock(g_lock);

    g_vt->vaUnmapBuffer(g_ctx, img.buf);
    g_vt->vaDestroyImage(g_ctx, img.image_id);
    pthread_mutex_unlock(g_lock);
    return 0;
}
