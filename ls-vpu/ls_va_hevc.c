/*
 * ls-vpu/ls_va_hevc.c — Lisuan 7G100 VC9000D HEVC (H.265) 8/10-bit VA-API hardware decoder
 *
 * Shares the global gf_drv_video.so + IOAccelLsDRMClient VA-API context initialized
 * by ls_va_h264.c. Supports VAProfileHEVCMain (8-bit NV12) and VAProfileHEVCMain10 (10-bit P010).
 */
#include "ls_va_hevc.h"
#include "ls_vpu_simd.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern int ls_va_shared_init(void **out_ctx, void **out_vt, pthread_mutex_t **out_lock);

/* ---- libva 1.14 HEVC ABI types (va/va.h + va/va_dec_hevc.h) ---- */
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

#define VAProfileHEVCMain        17
#define VAProfileHEVCMain10      18
#define VAEntrypointVLD          1

#define VAPictureParameterBufferType 0
#define VAIQMatrixBufferType         1
#define VASliceParameterBufferType   4
#define VASliceDataBufferType        5

#define VA_PICTURE_HEVC_INVALID             0x00000001u
#define VA_PICTURE_HEVC_FIELD_PIC           0x00000002u
#define VA_PICTURE_HEVC_BOTTOM_FIELD        0x00000004u
#define VA_PICTURE_HEVC_LONG_TERM_REFERENCE 0x00000008u
#define VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE  0x00000010u
#define VA_PICTURE_HEVC_RPS_ST_CURR_AFTER   0x00000020u
#define VA_PICTURE_HEVC_RPS_LT_CURR         0x00000040u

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
    VASurfaceID picture_id;
    int32_t pic_order_cnt;
    uint32_t flags;
    uint32_t va_reserved[4];
} VAPictureHEVC;

typedef struct {
    VAPictureHEVC CurrPic;
    VAPictureHEVC ReferenceFrames[15];
    uint16_t pic_width_in_luma_samples;
    uint16_t pic_height_in_luma_samples;
    union {
        struct {
            uint32_t chroma_format_idc                         : 2;
            uint32_t separate_colour_plane_flag                : 1;
            uint32_t pcm_enabled_flag                          : 1;
            uint32_t scaling_list_enabled_flag                 : 1;
            uint32_t transform_skip_enabled_flag               : 1;
            uint32_t amp_enabled_flag                          : 1;
            uint32_t strong_intra_smoothing_enabled_flag       : 1;
            uint32_t sign_data_hiding_enabled_flag             : 1;
            uint32_t constrained_intra_pred_flag               : 1;
            uint32_t cu_qp_delta_enabled_flag                  : 1;
            uint32_t weighted_pred_flag                        : 1;
            uint32_t weighted_bipred_flag                      : 1;
            uint32_t transquant_bypass_enabled_flag            : 1;
            uint32_t tiles_enabled_flag                        : 1;
            uint32_t entropy_coding_sync_enabled_flag          : 1;
            uint32_t pps_loop_filter_across_slices_enabled_flag: 1;
            uint32_t loop_filter_across_tiles_enabled_flag     : 1;
            uint32_t pcm_loop_filter_disabled_flag             : 1;
            uint32_t NoPicReorderingFlag                       : 1;
            uint32_t NoBiPredFlag                              : 1;
            uint32_t ReservedBits                              : 11;
        } bits;
        uint32_t value;
    } pic_fields;
    uint8_t sps_max_dec_pic_buffering_minus1;
    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;
    uint8_t pcm_sample_bit_depth_luma_minus1;
    uint8_t pcm_sample_bit_depth_chroma_minus1;
    uint8_t log2_min_luma_coding_block_size_minus3;
    uint8_t log2_diff_max_min_luma_coding_block_size;
    uint8_t log2_min_transform_block_size_minus2;
    uint8_t log2_diff_max_min_transform_block_size;
    uint8_t log2_min_pcm_luma_coding_block_size_minus3;
    uint8_t log2_diff_max_min_pcm_luma_coding_block_size;
    uint8_t max_transform_hierarchy_depth_intra;
    uint8_t max_transform_hierarchy_depth_inter;
    int8_t  init_qp_minus26;
    uint8_t diff_cu_qp_delta_depth;
    int8_t  pps_cb_qp_offset;
    int8_t  pps_cr_qp_offset;
    uint8_t log2_parallel_merge_level_minus2;
    uint8_t num_tile_columns_minus1;
    uint8_t num_tile_rows_minus1;
    uint16_t column_width_minus1[19];
    uint16_t row_height_minus1[21];
    union {
        struct {
            uint32_t lists_modification_present_flag           : 1;
            uint32_t long_term_ref_pics_present_flag           : 1;
            uint32_t sps_temporal_mvp_enabled_flag             : 1;
            uint32_t cabac_init_present_flag                   : 1;
            uint32_t output_flag_present_flag                  : 1;
            uint32_t dependent_slice_segments_enabled_flag     : 1;
            uint32_t pps_slice_chroma_qp_offsets_present_flag  : 1;
            uint32_t sample_adaptive_offset_enabled_flag       : 1;
            uint32_t deblocking_filter_override_enabled_flag   : 1;
            uint32_t pps_disable_deblocking_filter_flag        : 1;
            uint32_t slice_segment_header_extension_present_flag: 1;
            uint32_t RapPicFlag                                : 1;
            uint32_t IdrPicFlag                                : 1;
            uint32_t IntraPicFlag                              : 1;
            uint32_t ReservedBits                              : 18;
        } bits;
        uint32_t value;
    } slice_parsing_fields;
    uint8_t log2_max_pic_order_cnt_lsb_minus4;
    uint8_t num_short_term_ref_pic_sets;
    uint8_t num_long_term_ref_pic_sps;
    uint8_t num_ref_idx_l0_default_active_minus1;
    uint8_t num_ref_idx_l1_default_active_minus1;
    int8_t  pps_beta_offset_div2;
    int8_t  pps_tc_offset_div2;
    uint8_t num_extra_slice_header_bits;
    uint32_t st_rps_bits;
    uint32_t va_reserved[8];
} VAPictureParameterBufferHEVC;

typedef struct {
    uint8_t ScalingList4x4[6][16];
    uint8_t ScalingList8x8[6][64];
    uint8_t ScalingList16x16[6][64];
    uint8_t ScalingList32x32[2][64];
    uint8_t ScalingListDC16x16[6];
    uint8_t ScalingListDC32x32[2];
    uint32_t va_reserved[4];
} VAIQMatrixBufferHEVC;

typedef struct {
    uint32_t slice_data_size;
    uint32_t slice_data_offset;
    uint32_t slice_data_flag;
    uint32_t slice_data_byte_offset;
    uint32_t slice_segment_address;
    uint8_t  RefPicList[2][15];
    union {
        struct {
            uint32_t LastSliceOfPic                            : 1;
            uint32_t dependent_slice_segment_flag              : 1;
            uint32_t slice_type                                : 2;
            uint32_t color_plane_id                            : 2;
            uint32_t slice_sao_luma_flag                       : 1;
            uint32_t slice_sao_chroma_flag                     : 1;
            uint32_t mvd_l1_zero_flag                          : 1;
            uint32_t cabac_init_flag                           : 1;
            uint32_t slice_temporal_mvp_enabled_flag           : 1;
            uint32_t slice_deblocking_filter_disabled_flag     : 1;
            uint32_t collocated_from_l0_flag                   : 1;
            uint32_t slice_loop_filter_across_slices_enabled_flag : 1;
            uint32_t reserved                                  : 18;
        } fields;
        uint32_t value;
    } LongSliceFlags;
    uint8_t collocated_ref_idx;
    uint8_t num_ref_idx_l0_active_minus1;
    uint8_t num_ref_idx_l1_active_minus1;
    int8_t  slice_qp_delta;
    int8_t  slice_cb_qp_offset;
    int8_t  slice_cr_qp_offset;
    int8_t  slice_beta_offset_div2;
    int8_t  slice_tc_offset_div2;
    uint8_t luma_log2_weight_denom;
    int8_t  delta_chroma_log2_weight_denom;
    int8_t  delta_luma_weight_l0[15];
    int8_t  luma_offset_l0[15];
    int8_t  delta_chroma_weight_l0[15][2];
    int8_t  chroma_offset_l0[15][2];
    int8_t  delta_luma_weight_l1[15];
    int8_t  luma_offset_l1[15];
    int8_t  delta_chroma_weight_l1[15][2];
    int8_t  chroma_offset_l1[15][2];
    uint8_t five_minus_max_num_merge_cand;
    uint16_t num_entry_point_offsets;
    uint16_t entry_offset_to_subset_array;
    uint16_t slice_data_num_emu_prevn_bytes;
    uint32_t va_reserved[6];
} VASliceParameterBufferHEVC;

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

bool ls_va_hevc_available(void) {
    return ensure_va();
}

int ls_va_hevc_open(LsVaHevcDec *d, unsigned coded_w, unsigned coded_h, int bit_depth) {
    if (!d) return -1;
    memset(d, 0, sizeof *d);
    d->cfg_id = VA_INVALID_ID;
    d->ctx_id = VA_INVALID_ID;
    for (int i = 0; i < LSVA_HEVC_MAX_SURFACES; i++) d->surfs[i] = VA_INVALID_SURFACE;
    d->cur_surf = -1;
    d->bit_depth = (bit_depth > 8) ? 10 : 8;
    d->verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    /* Align width to 256 (VC9000D shaper 256B PP stride alignment even after an
     * AV1 session mutates global hw_codec_info->w_align to 16 at 0x605c1). */
    coded_w = (coded_w + 255u) & ~255u;
    coded_h = (coded_h + 63u) & ~63u;
    if (coded_w < 256u) coded_w = 256u;
    if (coded_h < 64u) coded_h = 64u;
    d->coded_w = coded_w;
    d->coded_h = coded_h;

    if (!ensure_va()) return -1;

    VAProfile prof = (d->bit_depth > 8) ? VAProfileHEVCMain10 : VAProfileHEVCMain;
    uint32_t rt_fmt = (d->bit_depth > 8) ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    VAConfigAttrib attr = { .type = 1 /* VAConfigAttribRTFormat */, .value = rt_fmt };

    pthread_mutex_lock(g_lock);
    VAStatus st = g_vt->vaCreateConfig(g_ctx, prof, VAEntrypointVLD, &attr, 1, &d->cfg_id);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-hevc] vaCreateConfig(prof=%d fmt=0x%x) failed st=%d\n", prof, rt_fmt, st);
        pthread_mutex_unlock(g_lock);
        return -1;
    }

    st = g_vt->vaCreateSurfaces(g_ctx, (int)coded_w, (int)coded_h, (int)rt_fmt,
                                LSVA_HEVC_MAX_SURFACES, d->surfs);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-hevc] vaCreateSurfaces(%ux%u fmt=0x%x) failed st=%d\n", coded_w, coded_h, rt_fmt, st);
        g_vt->vaDestroyConfig(g_ctx, d->cfg_id);
        d->cfg_id = VA_INVALID_ID;
        pthread_mutex_unlock(g_lock);
        return -1;
    }
    d->n_surfs = LSVA_HEVC_MAX_SURFACES;

    st = g_vt->vaCreateContext(g_ctx, d->cfg_id, (int)coded_w, (int)coded_h,
                               VA_PROGRESSIVE, d->surfs, d->n_surfs, &d->ctx_id);
    if (st != 0) {
        if (d->verbose) fprintf(stderr, "[ls-hevc] vaCreateContext failed st=%d\n", st);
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

void ls_va_hevc_close(LsVaHevcDec *d) {
    if (!d) return;
    if (g_ctx && g_vt && g_lock) {
        pthread_mutex_lock(g_lock);
        if (d->ctx_id != VA_INVALID_ID) { g_vt->vaDestroyContext(g_ctx, d->ctx_id); d->ctx_id = VA_INVALID_ID; }
        if (d->n_surfs > 0) { g_vt->vaDestroySurfaces(g_ctx, d->surfs, d->n_surfs); d->n_surfs = 0; }
        if (d->cfg_id != VA_INVALID_ID) { g_vt->vaDestroyConfig(g_ctx, d->cfg_id); d->cfg_id = VA_INVALID_ID; }
        pthread_mutex_unlock(g_lock);
    }
    free(d->au_buf);
    d->au_buf = NULL;
    d->au_len = d->au_cap = 0;
    d->n_slices = 0;
}

/* ---- HEVC DPB & RPS management (ITU-T H.265 8.3.2 & 8.3.4) ---- */
static int find_dpb_by_poc(const LsVaHevcDec *d, int poc) {
    for (int i = 0; i < d->ndpb; i++) {
        if (d->dpb[i].valid && d->dpb[i].poc == poc) return i;
    }
    return -1;
}

static int find_dpb_by_poc_lsb(const LsVaHevcDec *d, int poc_lsb, int lsb_mask) {
    for (int i = 0; i < d->ndpb; i++) {
        if (d->dpb[i].valid && (d->dpb[i].poc & lsb_mask) == poc_lsb) return i;
    }
    return -1;
}

static int alloc_free_surf(const LsVaHevcDec *d) {
    bool used[LSVA_HEVC_MAX_SURFACES] = {0};
    for (int i = 0; i < d->ndpb; i++) {
        if (d->dpb[i].valid && d->dpb[i].surf >= 0 && d->dpb[i].surf < d->n_surfs)
            used[d->dpb[i].surf] = true;
    }
    for (int i = 0; i < d->n_surfs; i++) if (!used[i] && i != d->cur_surf) return i;
    for (int i = 0; i < d->n_surfs; i++) if (!used[i]) return i;
    return 0;
}

static int submit_picture(LsVaHevcDec *d) {
    if (d->n_slices <= 0) return 0;

    const HevcSlice *s0 = &d->slices[0].hdr;
    const HevcPps *pps = &d->params.pps[s0->pps_id];
    if (!pps->valid) { d->n_slices = 0; d->au_len = 0; return -1; }
    const HevcSps *sps = &d->params.sps[pps->sps_id];
    if (!sps->valid) { d->n_slices = 0; d->au_len = 0; return -1; }

    int cur_poc = hevc_poc(&d->poc, sps, s0);

    /* Clear DPB on IDR/BLA */
    if (hevc_is_idr(s0->nal_unit_type) || hevc_is_bla(s0->nal_unit_type)) {
        d->ndpb = 0;
    }

    /* Build RPS sets & map to ReferenceFrames[0..14] */
    int st_before[16], n_st_before = 0;
    int st_after[16],  n_st_after = 0;
    int lt_curr[16],   n_lt_curr = 0;
    bool keep_dpb[16] = {0};

    VAPictureParameterBufferHEVC pic;
    memset(&pic, 0, sizeof pic);
    for (int i = 0; i < 15; i++) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    int ref_dpb_idx[15];
    int n_refs = 0;

    if (!hevc_is_idr(s0->nal_unit_type)) {
        const HevcStRps *rps = &s0->st_rps;
        for (int i = 0; i < rps->num_negative_pics; i++) {
            int rpoc = cur_poc + rps->delta_poc[i];
            int di = find_dpb_by_poc(d, rpoc);
            if (di >= 0) {
                keep_dpb[di] = true;
                int slot = n_refs;
                if (slot < 15) {
                    ref_dpb_idx[slot] = di;
                    pic.ReferenceFrames[slot].picture_id = d->surfs[d->dpb[di].surf];
                    pic.ReferenceFrames[slot].pic_order_cnt = d->dpb[di].poc;
                    pic.ReferenceFrames[slot].flags = rps->used[i] ? VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE : 0u;
                    if (rps->used[i]) st_before[n_st_before++] = slot;
                    n_refs++;
                }
            }
        }
        for (int i = 0; i < rps->num_positive_pics; i++) {
            int idx = rps->num_negative_pics + i;
            int rpoc = cur_poc + rps->delta_poc[idx];
            int di = find_dpb_by_poc(d, rpoc);
            if (di >= 0) {
                keep_dpb[di] = true;
                int slot = n_refs;
                if (slot < 15) {
                    ref_dpb_idx[slot] = di;
                    pic.ReferenceFrames[slot].picture_id = d->surfs[d->dpb[di].surf];
                    pic.ReferenceFrames[slot].pic_order_cnt = d->dpb[di].poc;
                    pic.ReferenceFrames[slot].flags = rps->used[idx] ? VA_PICTURE_HEVC_RPS_ST_CURR_AFTER : 0u;
                    if (rps->used[idx]) st_after[n_st_after++] = slot;
                    n_refs++;
                }
            }
        }
        int max_lsb = 1 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
        int delta_msb_cycle = 0;
        int total_lt = s0->num_long_term_sps + s0->num_long_term_pics;
        for (int i = 0; i < total_lt && i < 16; i++) {
            if (i == 0 || i == s0->num_long_term_sps) delta_msb_cycle = 0;
            delta_msb_cycle += s0->lt_delta_poc_msb_cycle[i];
            int di;
            if (s0->lt_delta_poc_msb_present[i]) {
                int rpoc = cur_poc - delta_msb_cycle * max_lsb - (cur_poc & (max_lsb - 1)) + s0->lt_poc_lsb[i];
                di = find_dpb_by_poc(d, rpoc);
            } else {
                di = find_dpb_by_poc_lsb(d, s0->lt_poc_lsb[i], max_lsb - 1);
            }
            if (di >= 0) {
                keep_dpb[di] = true;
                int slot = n_refs;
                if (slot < 15) {
                    ref_dpb_idx[slot] = di;
                    pic.ReferenceFrames[slot].picture_id = d->surfs[d->dpb[di].surf];
                    pic.ReferenceFrames[slot].pic_order_cnt = d->dpb[di].poc;
                    pic.ReferenceFrames[slot].flags = VA_PICTURE_HEVC_LONG_TERM_REFERENCE |
                        (s0->lt_used[i] ? VA_PICTURE_HEVC_RPS_LT_CURR : 0u);
                    if (s0->lt_used[i]) lt_curr[n_lt_curr++] = slot;
                    n_refs++;
                }
            }
        }
        (void)ref_dpb_idx;

        /* Evict DPB entries no longer referenced by current RPS */
        int new_n = 0;
        for (int i = 0; i < d->ndpb; i++) {
            if (keep_dpb[i]) d->dpb[new_n++] = d->dpb[i];
        }
        d->ndpb = new_n;
    }

    int surf_idx = alloc_free_surf(d);
    VASurfaceID surf_id = d->surfs[surf_idx];

    pic.CurrPic.picture_id = surf_id;
    pic.CurrPic.pic_order_cnt = cur_poc;
    pic.CurrPic.flags = 0;

    pic.pic_width_in_luma_samples  = (uint16_t)sps->pic_width_in_luma_samples;
    pic.pic_height_in_luma_samples = (uint16_t)sps->pic_height_in_luma_samples;

    pic.pic_fields.bits.chroma_format_idc                          = (uint32_t)sps->chroma_format_idc;
    pic.pic_fields.bits.separate_colour_plane_flag                 = (uint32_t)sps->separate_colour_plane_flag;
    pic.pic_fields.bits.pcm_enabled_flag                           = (uint32_t)sps->pcm_enabled_flag;
    pic.pic_fields.bits.scaling_list_enabled_flag                  = (uint32_t)sps->scaling_list_enabled_flag;
    pic.pic_fields.bits.transform_skip_enabled_flag                = (uint32_t)pps->transform_skip_enabled_flag;
    pic.pic_fields.bits.amp_enabled_flag                           = (uint32_t)sps->amp_enabled_flag;
    pic.pic_fields.bits.strong_intra_smoothing_enabled_flag        = (uint32_t)sps->strong_intra_smoothing_enabled_flag;
    pic.pic_fields.bits.sign_data_hiding_enabled_flag              = (uint32_t)pps->sign_data_hiding_enabled_flag;
    pic.pic_fields.bits.constrained_intra_pred_flag                = (uint32_t)pps->constrained_intra_pred_flag;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag                   = (uint32_t)pps->cu_qp_delta_enabled_flag;
    pic.pic_fields.bits.weighted_pred_flag                         = (uint32_t)pps->weighted_pred_flag;
    pic.pic_fields.bits.weighted_bipred_flag                       = (uint32_t)pps->weighted_bipred_flag;
    pic.pic_fields.bits.transquant_bypass_enabled_flag             = (uint32_t)pps->transquant_bypass_enabled_flag;
    pic.pic_fields.bits.tiles_enabled_flag                         = (uint32_t)pps->tiles_enabled_flag;
    pic.pic_fields.bits.entropy_coding_sync_enabled_flag           = (uint32_t)pps->entropy_coding_sync_enabled_flag;
    pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = (uint32_t)pps->pps_loop_filter_across_slices_enabled_flag;
    pic.pic_fields.bits.loop_filter_across_tiles_enabled_flag      = (uint32_t)pps->loop_filter_across_tiles_enabled_flag;
    pic.pic_fields.bits.pcm_loop_filter_disabled_flag              = (uint32_t)sps->pcm_loop_filter_disabled_flag;
    pic.pic_fields.bits.NoPicReorderingFlag                        = (sps->max_num_reorder_pics == 0) ? 1u : 0u;
    pic.pic_fields.bits.NoBiPredFlag                               = 0;

    pic.sps_max_dec_pic_buffering_minus1             = (uint8_t)sps->max_dec_pic_buffering_minus1;
    pic.bit_depth_luma_minus8                        = (uint8_t)sps->bit_depth_luma_minus8;
    pic.bit_depth_chroma_minus8                      = (uint8_t)sps->bit_depth_chroma_minus8;
    pic.pcm_sample_bit_depth_luma_minus1             = (uint8_t)sps->pcm_sample_bit_depth_luma_minus1;
    pic.pcm_sample_bit_depth_chroma_minus1           = (uint8_t)sps->pcm_sample_bit_depth_chroma_minus1;
    pic.log2_min_luma_coding_block_size_minus3       = (uint8_t)sps->log2_min_luma_coding_block_size_minus3;
    pic.log2_diff_max_min_luma_coding_block_size     = (uint8_t)sps->log2_diff_max_min_luma_coding_block_size;
    pic.log2_min_transform_block_size_minus2         = (uint8_t)sps->log2_min_luma_transform_block_size_minus2;
    pic.log2_diff_max_min_transform_block_size       = (uint8_t)sps->log2_diff_max_min_luma_transform_block_size;
    pic.log2_min_pcm_luma_coding_block_size_minus3   = (uint8_t)sps->log2_min_pcm_luma_coding_block_size_minus3;
    pic.log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)sps->log2_diff_max_min_pcm_luma_coding_block_size;
    pic.max_transform_hierarchy_depth_intra          = (uint8_t)sps->max_transform_hierarchy_depth_intra;
    pic.max_transform_hierarchy_depth_inter          = (uint8_t)sps->max_transform_hierarchy_depth_inter;
    pic.init_qp_minus26                              = (int8_t)pps->init_qp_minus26;
    pic.diff_cu_qp_delta_depth                       = (uint8_t)pps->diff_cu_qp_delta_depth;
    pic.pps_cb_qp_offset                             = (int8_t)pps->pps_cb_qp_offset;
    pic.pps_cr_qp_offset                             = (int8_t)pps->pps_cr_qp_offset;
    pic.log2_parallel_merge_level_minus2             = (uint8_t)pps->log2_parallel_merge_level_minus2;
    pic.num_tile_columns_minus1                      = (uint8_t)pps->num_tile_columns_minus1;
    pic.num_tile_rows_minus1                         = (uint8_t)pps->num_tile_rows_minus1;

    if (pps->tiles_enabled_flag) {
        if (pps->uniform_spacing_flag) {
            int ctb_size = 1 << (sps->log2_min_luma_coding_block_size_minus3 + 3 + sps->log2_diff_max_min_luma_coding_block_size);
            int pic_w_ctbs = (sps->pic_width_in_luma_samples + ctb_size - 1) / ctb_size;
            int pic_h_ctbs = (sps->pic_height_in_luma_samples + ctb_size - 1) / ctb_size;
            int nc = pps->num_tile_columns_minus1 + 1;
            int nr = pps->num_tile_rows_minus1 + 1;
            for (int i = 0; i < nc && i < 19; i++)
                pic.column_width_minus1[i] = (uint16_t)(((i + 1) * pic_w_ctbs) / nc - (i * pic_w_ctbs) / nc - 1);
            for (int i = 0; i < nr && i < 21; i++)
                pic.row_height_minus1[i] = (uint16_t)(((i + 1) * pic_h_ctbs) / nr - (i * pic_h_ctbs) / nr - 1);
        } else {
            memcpy(pic.column_width_minus1, pps->column_width_minus1, sizeof pic.column_width_minus1);
            memcpy(pic.row_height_minus1,   pps->row_height_minus1,   sizeof pic.row_height_minus1);
        }
    }

    pic.slice_parsing_fields.bits.lists_modification_present_flag           = (uint32_t)pps->lists_modification_present_flag;
    pic.slice_parsing_fields.bits.long_term_ref_pics_present_flag           = (uint32_t)sps->long_term_ref_pics_present_flag;
    pic.slice_parsing_fields.bits.sps_temporal_mvp_enabled_flag             = (uint32_t)sps->sps_temporal_mvp_enabled_flag;
    pic.slice_parsing_fields.bits.cabac_init_present_flag                   = (uint32_t)pps->cabac_init_present_flag;
    pic.slice_parsing_fields.bits.output_flag_present_flag                  = (uint32_t)pps->output_flag_present_flag;
    pic.slice_parsing_fields.bits.dependent_slice_segments_enabled_flag     = (uint32_t)pps->dependent_slice_segments_enabled_flag;
    pic.slice_parsing_fields.bits.pps_slice_chroma_qp_offsets_present_flag  = (uint32_t)pps->pps_slice_chroma_qp_offsets_present_flag;
    pic.slice_parsing_fields.bits.sample_adaptive_offset_enabled_flag       = (uint32_t)sps->sample_adaptive_offset_enabled_flag;
    pic.slice_parsing_fields.bits.deblocking_filter_override_enabled_flag   = (uint32_t)pps->deblocking_filter_override_enabled_flag;
    pic.slice_parsing_fields.bits.pps_disable_deblocking_filter_flag        = (uint32_t)pps->pps_deblocking_filter_disabled_flag;
    pic.slice_parsing_fields.bits.slice_segment_header_extension_present_flag = (uint32_t)pps->slice_segment_header_extension_present_flag;
    pic.slice_parsing_fields.bits.RapPicFlag                                = hevc_is_irap(s0->nal_unit_type) ? 1u : 0u;
    pic.slice_parsing_fields.bits.IdrPicFlag                                = hevc_is_idr(s0->nal_unit_type) ? 1u : 0u;
    pic.slice_parsing_fields.bits.IntraPicFlag                              = (s0->slice_type == HEVC_SLICE_I) ? 1u : 0u;

    pic.log2_max_pic_order_cnt_lsb_minus4     = (uint8_t)sps->log2_max_pic_order_cnt_lsb_minus4;
    pic.num_short_term_ref_pic_sets           = (uint8_t)sps->num_short_term_ref_pic_sets;
    pic.num_long_term_ref_pic_sps             = (uint8_t)sps->num_long_term_ref_pics_sps;
    pic.num_ref_idx_l0_default_active_minus1  = (uint8_t)pps->num_ref_idx_l0_default_active_minus1;
    pic.num_ref_idx_l1_default_active_minus1  = (uint8_t)pps->num_ref_idx_l1_default_active_minus1;
    pic.pps_beta_offset_div2                  = (int8_t)pps->pps_beta_offset_div2;
    pic.pps_tc_offset_div2                    = (int8_t)pps->pps_tc_offset_div2;
    pic.num_extra_slice_header_bits           = (uint8_t)pps->num_extra_slice_header_bits;
    pic.st_rps_bits                           = (uint32_t)s0->num_st_rps_bits;

    /* Scaling list buffer (if enabled) */
    VAIQMatrixBufferHEVC iq;
    memset(&iq, 0, sizeof iq);
    const HevcScalingList *sl_src = pps->pps_scaling_list_data_present_flag ? &pps->scaling_list : &sps->scaling_list;
    if (sl_src->valid) {
        memcpy(iq.ScalingList4x4,     sl_src->sl4x4,     sizeof iq.ScalingList4x4);
        memcpy(iq.ScalingList8x8,     sl_src->sl8x8,     sizeof iq.ScalingList8x8);
        memcpy(iq.ScalingList16x16,   sl_src->sl16x16,   sizeof iq.ScalingList16x16);
        memcpy(iq.ScalingList32x32,   sl_src->sl32x32,   sizeof iq.ScalingList32x32);
        memcpy(iq.ScalingListDC16x16, sl_src->sl_dc16x16, sizeof iq.ScalingListDC16x16);
        memcpy(iq.ScalingListDC32x32, sl_src->sl_dc32x32, sizeof iq.ScalingListDC32x32);
    }

    /* Build per-slice parameter buffers */
    VASliceParameterBufferHEVC *sl_params = calloc((size_t)d->n_slices, sizeof(*sl_params));
    if (!sl_params) { d->n_slices = 0; d->au_len = 0; return -1; }

    /* Prepare initial RefPicListTemp0 and RefPicListTemp1 (H.265 8.3.4) */
    uint8_t temp_l0[32], temp_l1[32];
    int n_tl0 = 0, n_tl1 = 0;
    for (int i = 0; i < n_st_before; i++) temp_l0[n_tl0++] = (uint8_t)st_before[i];
    for (int i = 0; i < n_st_after;  i++) temp_l0[n_tl0++] = (uint8_t)st_after[i];
    for (int i = 0; i < n_lt_curr;   i++) temp_l0[n_tl0++] = (uint8_t)lt_curr[i];

    for (int i = 0; i < n_st_after;  i++) temp_l1[n_tl1++] = (uint8_t)st_after[i];
    for (int i = 0; i < n_st_before; i++) temp_l1[n_tl1++] = (uint8_t)st_before[i];
    for (int i = 0; i < n_lt_curr;   i++) temp_l1[n_tl1++] = (uint8_t)lt_curr[i];

    for (int i = 0; i < d->n_slices; i++) {
        const LsVaHevcSliceRec *rec = &d->slices[i];
        const HevcSlice *sh = &rec->hdr;
        VASliceParameterBufferHEVC *sp = &sl_params[i];

        sp->slice_data_size        = (uint32_t)rec->size;
        sp->slice_data_offset      = (uint32_t)rec->offset;
        sp->slice_data_flag        = 0; /* VA_SLICE_DATA_FLAG_ALL */
        sp->slice_data_byte_offset = (uint32_t)sh->slice_data_byte_offset;
        sp->slice_segment_address  = (uint32_t)sh->slice_segment_address;

        memset(sp->RefPicList, 0xff, sizeof sp->RefPicList);
        if (sh->slice_type == HEVC_SLICE_P || sh->slice_type == HEVC_SLICE_B) {
            int n_l0 = sh->num_ref_idx_l0_active_minus1 + 1;
            if (n_l0 > 15) n_l0 = 15;
            if (n_tl0 > 0) {
                for (int r = 0; r < n_l0; r++) {
                    int idx = sh->ref_pic_list_modification_flag_l0 ? sh->list_entry_l0[r] : r;
                    sp->RefPicList[0][r] = temp_l0[idx % n_tl0];
                }
            }
            if (sh->slice_type == HEVC_SLICE_B) {
                int n_l1 = sh->num_ref_idx_l1_active_minus1 + 1;
                if (n_l1 > 15) n_l1 = 15;
                if (n_tl1 > 0) {
                    for (int r = 0; r < n_l1; r++) {
                        int idx = sh->ref_pic_list_modification_flag_l1 ? sh->list_entry_l1[r] : r;
                        sp->RefPicList[1][r] = temp_l1[idx % n_tl1];
                    }
                }
            }
        }

        sp->LongSliceFlags.fields.LastSliceOfPic                            = (i == d->n_slices - 1) ? 1u : 0u;
        sp->LongSliceFlags.fields.dependent_slice_segment_flag              = (uint32_t)sh->dependent_slice_segment_flag;
        sp->LongSliceFlags.fields.slice_type                                = (uint32_t)sh->slice_type;
        sp->LongSliceFlags.fields.color_plane_id                            = (uint32_t)sh->colour_plane_id;
        sp->LongSliceFlags.fields.slice_sao_luma_flag                       = (uint32_t)sh->slice_sao_luma_flag;
        sp->LongSliceFlags.fields.slice_sao_chroma_flag                     = (uint32_t)sh->slice_sao_chroma_flag;
        sp->LongSliceFlags.fields.mvd_l1_zero_flag                          = (uint32_t)sh->mvd_l1_zero_flag;
        sp->LongSliceFlags.fields.cabac_init_flag                           = (uint32_t)sh->cabac_init_flag;
        sp->LongSliceFlags.fields.slice_temporal_mvp_enabled_flag           = (uint32_t)sh->slice_temporal_mvp_enabled_flag;
        sp->LongSliceFlags.fields.slice_deblocking_filter_disabled_flag     = (uint32_t)sh->slice_deblocking_filter_disabled_flag;
        sp->LongSliceFlags.fields.collocated_from_l0_flag                   = (uint32_t)sh->collocated_from_l0_flag;
        sp->LongSliceFlags.fields.slice_loop_filter_across_slices_enabled_flag = (uint32_t)sh->slice_loop_filter_across_slices_enabled_flag;

        sp->collocated_ref_idx             = (uint8_t)sh->collocated_ref_idx;
        sp->num_ref_idx_l0_active_minus1   = (uint8_t)sh->num_ref_idx_l0_active_minus1;
        sp->num_ref_idx_l1_active_minus1   = (uint8_t)sh->num_ref_idx_l1_active_minus1;
        sp->slice_qp_delta                 = (int8_t)sh->slice_qp_delta;
        sp->slice_cb_qp_offset             = (int8_t)sh->slice_cb_qp_offset;
        sp->slice_cr_qp_offset             = (int8_t)sh->slice_cr_qp_offset;
        sp->slice_beta_offset_div2         = (int8_t)sh->slice_beta_offset_div2;
        sp->slice_tc_offset_div2           = (int8_t)sh->slice_tc_offset_div2;
        sp->luma_log2_weight_denom         = (uint8_t)sh->luma_log2_weight_denom;
        sp->delta_chroma_log2_weight_denom = (int8_t)sh->delta_chroma_log2_weight_denom;
        memcpy(sp->delta_luma_weight_l0,   sh->delta_luma_weight_l0,   sizeof sp->delta_luma_weight_l0);
        memcpy(sp->luma_offset_l0,         sh->luma_offset_l0,         sizeof sp->luma_offset_l0);
        memcpy(sp->delta_chroma_weight_l0, sh->delta_chroma_weight_l0, sizeof sp->delta_chroma_weight_l0);
        memcpy(sp->chroma_offset_l0,       sh->chroma_offset_l0,       sizeof sp->chroma_offset_l0);
        memcpy(sp->delta_luma_weight_l1,   sh->delta_luma_weight_l1,   sizeof sp->delta_luma_weight_l1);
        memcpy(sp->luma_offset_l1,         sh->luma_offset_l1,         sizeof sp->luma_offset_l1);
        memcpy(sp->delta_chroma_weight_l1, sh->delta_chroma_weight_l1, sizeof sp->delta_chroma_weight_l1);
        memcpy(sp->chroma_offset_l1,       sh->chroma_offset_l1,       sizeof sp->chroma_offset_l1);
        sp->five_minus_max_num_merge_cand  = (uint8_t)sh->five_minus_max_num_merge_cand;
    }

    double t0 = now_ms();
    pthread_mutex_lock(g_lock);

    VABufferID bufs[4] = { VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID };
    int nbufs = 0;
    VAStatus st = 0;
    st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VAPictureParameterBufferType, sizeof pic, 1, &pic, &bufs[nbufs++]);
    if (sps->scaling_list_enabled_flag) {
        st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VAIQMatrixBufferType, sizeof iq, 1, &iq, &bufs[nbufs++]);
    }
    st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VASliceParameterBufferType,
                               sizeof(*sl_params), (uint32_t)d->n_slices, sl_params, &bufs[nbufs++]);
    st |= g_vt->vaCreateBuffer(g_ctx, d->ctx_id, VASliceDataBufferType,
                               (uint32_t)d->au_len, 1, d->au_buf, &bufs[nbufs++]);

    if (st == 0) st = g_vt->vaBeginPicture(g_ctx, d->ctx_id, surf_id);
    if (st == 0) st = g_vt->vaRenderPicture(g_ctx, d->ctx_id, bufs, nbufs);
    if (st == 0) st = g_vt->vaEndPicture(g_ctx, d->ctx_id);

    for (int i = 0; i < nbufs; i++) {
        if (bufs[i] != VA_INVALID_ID) g_vt->vaDestroyBuffer(g_ctx, bufs[i]);
    }
    pthread_mutex_unlock(g_lock);
    free(sl_params);

    d->last_hw_ms = now_ms() - t0;

    if (st == 0) {
        /* Add current picture to DPB */
        if (d->ndpb >= 16) {
            memmove(&d->dpb[0], &d->dpb[1], 15 * sizeof(d->dpb[0]));
            d->ndpb = 15;
        }
        d->dpb[d->ndpb++] = (LsVaHevcDpbRef){ .surf = surf_idx, .poc = cur_poc, .valid = true, .is_lt = false };
        d->have_pic = true;
        d->cur_surf = surf_idx;
        d->cur_w = sps->width;
        d->cur_h = sps->height;
        d->cur_x0 = sps->crop_x0;
        d->cur_y0 = sps->crop_y0;
        d->cur_poc = cur_poc;
        if (d->verbose) {
            fprintf(stderr, "[ls-hevc] decoded surf=%d (%dx%d %dbit) type=%d poc=%d ndpb=%d %.2fms\n",
                    surf_idx, sps->width, sps->height, d->bit_depth, s0->slice_type, cur_poc, d->ndpb, d->last_hw_ms);
        }
    } else if (d->verbose) {
        fprintf(stderr, "[ls-hevc] submit_picture failed st=%d\n", st);
    }

    d->n_slices = 0;
    d->au_len = 0;
    return st == 0 ? 1 : -1;
}

int ls_va_hevc_nal(LsVaHevcDec *d, const uint8_t *nal, size_t len) {
    if (!d || !nal || len < 2) return 0;

    int nt = (nal[0] >> 1) & 0x3f;
    if (nt == HEVC_NAL_VPS) return hevc_parse_vps(&d->params, nal, len) == 0 ? 0 : -1;
    if (nt == HEVC_NAL_SPS) return hevc_parse_sps(&d->params, nal, len) == 0 ? 0 : -1;
    if (nt == HEVC_NAL_PPS) return hevc_parse_pps(&d->params, nal, len) == 0 ? 0 : -1;
    if (!hevc_is_vcl(nt))   return 0;

    HevcSlice sh;
    if (hevc_parse_slice_header(&d->params, nal, len, &sh) != 0) return -1;

    int decoded = 0;
    if (d->n_slices > 0 && sh.first_slice_segment_in_pic_flag) {
        decoded = submit_picture(d);
        if (decoded < 0) return -1;
    }

    if (d->n_slices >= LSVA_HEVC_MAX_SLICES) return -1;
    if (d->au_len + len > d->au_cap) {
        size_t ncap = d->au_cap ? d->au_cap * 2 : 65536;
        while (ncap < d->au_len + len) ncap *= 2;
        uint8_t *nb = realloc(d->au_buf, ncap);
        if (!nb) return -1;
        d->au_buf = nb;
        d->au_cap = ncap;
    }

    LsVaHevcSliceRec *rec = &d->slices[d->n_slices++];
    rec->hdr = sh;
    rec->offset = d->au_len;
    rec->size = len;
    memcpy(d->au_buf + d->au_len, nal, len);
    d->au_len += len;
    return decoded;
}

int ls_va_hevc_flush(LsVaHevcDec *d) {
    if (!d) return -1;
    if (d->n_slices <= 0) return 0;
    return submit_picture(d);
}

int ls_va_hevc_copy_frame(LsVaHevcDec *d, int surf,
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
    unsigned x0 = (unsigned)(d->cur_x0 > 0 ? d->cur_x0 : 0);
    unsigned y0 = (unsigned)(d->cur_y0 > 0 ? d->cur_y0 : 0);
    unsigned copy_w = w;
    unsigned copy_h = h;
    if (x0 + copy_w > img.width)  copy_w = img.width > x0 ? img.width - x0 : 0;
    if (y0 + copy_h > img.height) copy_h = img.height > y0 ? img.height - y0 : 0;
    size_t row_bytes = (size_t)copy_w * bpp;

    const uint8_t *src_y = ptr + img.offsets[0] + (size_t)y0 * img.pitches[0] + (size_t)x0 * bpp;
    unsigned uv_h = copy_h / 2;
    const uint8_t *src_uv = ptr + img.offsets[1] + (size_t)(y0 / 2) * img.pitches[1] + (size_t)(x0 & ~1u) * bpp;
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
