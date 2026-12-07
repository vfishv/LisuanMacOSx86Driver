/*
 * ls-vpu/ls_va_enc.c — Lisuan 7G100 VC9000E VA-API hardware video encoder
 *
 * Shares the global gf_drv_video.so + IOAccelLsDRMClient VA-API context initialized
 * by ls_va_h264.c.
 */
#include "ls_va_enc.h"
#include "ls_vpu_simd.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern int ls_va_shared_init(void **out_ctx, void **out_vt, pthread_mutex_t **out_lock);
extern void ls_va_set_prefer_vram(int enable);

/* ---- libva 1.14 ABI types (va/va.h + va/va_enc_h264.h) ---- */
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
#define VA_RT_FORMAT_YUV420_10           0x00000100u
#define VA_FOURCC_NV12                   0x3231564eu
#define VA_FOURCC_P010                   0x30313050u
#define VA_PROGRESSIVE                   0x00000001u

#define VAProfileH264Main                6
#define VAProfileH264High                7
#define VAProfileH264ConstrainedBaseline 13
#define VAProfileHEVCMain                17
#define VAProfileHEVCMain10              18
#define VAProfileAV1Profile0             32

#define VAEntrypointVLD                  1
#define VAEntrypointEncSlice             6
#define VAEntrypointEncPicture           7
#define VAEntrypointEncSliceLP           8

#define VAConfigAttribRTFormat           0
#define VAConfigAttribRateControl        1

#define VA_RC_NONE                       0x00000001u
#define VA_RC_CBR                        0x00000002u
#define VA_RC_VBR                        0x00000004u
#define VA_RC_CQP                        0x00000010u

#define VAEncCodedBufferType             21
#define VAEncSequenceParameterBufferType 22
#define VAEncPictureParameterBufferType  23
#define VAEncSliceParameterBufferType    24
#define VAEncMiscParameterBufferType     27

#define VAEncMiscParameterTypeFrameRate   0
#define VAEncMiscParameterTypeRateControl 1
#define VAEncMiscParameterTypeHRD         5

#define VA_PICTURE_H264_INVALID              0x00000001u
#define VA_PICTURE_H264_SHORT_TERM_REFERENCE 0x00000008u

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

typedef struct _VACodedBufferSegment {
    uint32_t size;
    uint32_t bit_offset;
    uint32_t status;
    uint32_t reserved;
    void    *buf;
    void    *next;
    uint32_t va_reserved[4];
} VACodedBufferSegment;

typedef struct {
    VASurfaceID picture_id;
    uint32_t frame_idx;
    uint32_t flags;
    int32_t TopFieldOrderCnt;
    int32_t BottomFieldOrderCnt;
    uint32_t va_reserved[4];
} VAPictureH264;

/* libva 1.14 VAEncSequenceParameterBufferH264 */
typedef struct {
    uint8_t  seq_parameter_set_id;
    uint8_t  level_idc;
    uint32_t intra_period;
    uint32_t intra_idr_period;
    uint32_t ip_period;
    uint32_t bits_per_second;
    uint32_t max_num_ref_frames;
    uint16_t picture_width_in_mbs;
    uint16_t picture_height_in_mbs;

    union {
        struct {
            uint32_t chroma_format_idc                     : 2;
            uint32_t frame_mbs_only_flag                   : 1;
            uint32_t mb_adaptive_frame_field_flag          : 1;
            uint32_t seq_scaling_matrix_present_flag       : 1;
            uint32_t direct_8x8_inference_flag             : 1;
            uint32_t log2_max_frame_num_minus4             : 4;
            uint32_t pic_order_cnt_type                    : 2;
            uint32_t log2_max_pic_order_cnt_lsb_minus4     : 4;
            uint32_t delta_pic_order_always_zero_flag      : 1;
        } bits;
        uint32_t value;
    } seq_fields;

    uint8_t bit_depth_luma_minus8;
    uint8_t bit_depth_chroma_minus8;

    uint8_t num_ref_frames_in_pic_order_cnt_cycle;
    int32_t offset_for_non_ref_pic;
    int32_t offset_for_top_to_bottom_field;
    int32_t offset_for_ref_frame[256];

    uint8_t  frame_cropping_flag;
    uint32_t frame_crop_left_offset;
    uint32_t frame_crop_right_offset;
    uint32_t frame_crop_top_offset;
    uint32_t frame_crop_bottom_offset;

    uint8_t vui_parameters_present_flag;
    union {
        struct {
            uint32_t aspect_ratio_info_present_flag          : 1;
            uint32_t timing_info_present_flag                : 1;
            uint32_t bitstream_restriction_flag              : 1;
            uint32_t log2_max_mv_length_horizontal           : 5;
            uint32_t log2_max_mv_length_vertical             : 5;
            uint32_t fixed_frame_rate_flag                   : 1;
            uint32_t low_delay_hrd_flag                      : 1;
            uint32_t motion_vectors_over_pic_boundaries_flag : 1;
            uint32_t reserved                                : 16;
        } bits;
        uint32_t value;
    } vui_fields;
    uint8_t  aspect_ratio_idc;
    uint32_t sar_width;
    uint32_t sar_height;
    uint32_t num_units_in_tick;
    uint32_t time_scale;

    uint32_t va_reserved[4];
} VAEncSequenceParameterBufferH264;

_Static_assert(offsetof(VAEncSequenceParameterBufferH264, num_units_in_tick) == 0x454, "seq num_units_in_tick ABI");
_Static_assert(offsetof(VAEncSequenceParameterBufferH264, time_scale) == 0x458, "seq time_scale ABI");

/* libva 1.14 VAEncPictureParameterBufferH264 */
typedef struct {
    VAPictureH264 CurrPic;
    VAPictureH264 ReferenceFrames[16];
    VABufferID coded_buf;

    uint8_t  pic_parameter_set_id;
    uint8_t  seq_parameter_set_id;
    uint8_t  last_picture;
    uint16_t frame_num;

    uint8_t  pic_init_qp;
    uint8_t  num_ref_idx_l0_active_minus1;
    uint8_t  num_ref_idx_l1_active_minus1;
    int8_t   chroma_qp_index_offset;
    int8_t   second_chroma_qp_index_offset;

    union {
        struct {
            uint32_t idr_pic_flag                             : 1;
            uint32_t reference_pic_flag                       : 2;
            uint32_t entropy_coding_mode_flag                 : 1;
            uint32_t weighted_pred_flag                       : 1;
            uint32_t weighted_bipred_idc                      : 2;
            uint32_t constrained_intra_pred_flag              : 1;
            uint32_t transform_8x8_mode_flag                  : 1;
            uint32_t deblocking_filter_control_present_flag   : 1;
            uint32_t redundant_pic_cnt_present_flag           : 1;
            uint32_t pic_order_present_flag                   : 1;
            uint32_t pic_scaling_matrix_present_flag          : 1;
        } bits;
        uint32_t value;
    } pic_fields;

    uint32_t va_reserved[4];
} VAEncPictureParameterBufferH264;

/* libva 1.14 VAEncSliceParameterBufferH264 */
typedef struct {
    uint32_t macroblock_address;
    uint32_t num_macroblocks;
    uint32_t macroblock_info;
    uint8_t  slice_type;
    uint8_t  pic_parameter_set_id;
    uint16_t idr_pic_id;
    uint16_t pic_order_cnt_lsb;
    int32_t  delta_pic_order_cnt_bottom;
    int32_t  delta_pic_order_cnt[2];
    uint8_t  direct_spatial_mv_pred_flag;
    uint8_t  num_ref_idx_active_override_flag;
    uint8_t  num_ref_idx_l0_active_minus1;
    uint8_t  num_ref_idx_l1_active_minus1;
    VAPictureH264 RefPicList0[32];
    VAPictureH264 RefPicList1[32];
    uint8_t  luma_log2_weight_denom;
    uint8_t  chroma_log2_weight_denom;
    uint8_t  luma_weight_l0_flag;
    int16_t  luma_weight_l0[32];
    int16_t  luma_offset_l0[32];
    uint8_t  chroma_weight_l0_flag;
    int16_t  chroma_weight_l0[32][2];
    int16_t  chroma_offset_l0[32][2];
    uint8_t  luma_weight_l1_flag;
    int16_t  luma_weight_l1[32];
    int16_t  luma_offset_l1[32];
    uint8_t  chroma_weight_l1_flag;
    int16_t  chroma_weight_l1[32][2];
    int16_t  chroma_offset_l1[32][2];
    uint8_t  cabac_init_idc;
    int8_t   slice_qp_delta;
    uint8_t  disable_deblocking_filter_idc;
    int8_t   slice_alpha_c0_offset_div2;
    int8_t   slice_beta_offset_div2;
    uint32_t va_reserved[4];
} VAEncSliceParameterBufferH264;

/* ---- libva 1.14 HEVC Encoder ABI (va/va_enc_hevc.h) ---- */
#define VA_PICTURE_HEVC_INVALID             0x00000001u
#define VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE  0x00000010u

typedef struct {
    VASurfaceID picture_id;
    int32_t     pic_order_cnt;
    uint32_t    flags;
    uint32_t    va_reserved[4];
} VAPictureHEVC;

typedef struct {
    uint8_t  general_profile_idc;
    uint8_t  general_level_idc;
    uint8_t  general_tier_flag;
    uint32_t intra_period;
    uint32_t intra_idr_period;
    uint32_t ip_period;
    uint32_t bits_per_second;
    uint16_t pic_width_in_luma_samples;
    uint16_t pic_height_in_luma_samples;

    union {
        struct {
            uint32_t chroma_format_idc                   : 2;
            uint32_t separate_colour_plane_flag          : 1;
            uint32_t bit_depth_luma_minus8               : 3;
            uint32_t bit_depth_chroma_minus8             : 3;
            uint32_t scaling_list_enable_flag            : 1;
            uint32_t strong_intra_smoothing_enable_flag  : 1;
            uint32_t amp_enabled_flag                    : 1;
            uint32_t sample_adaptive_offset_enabled_flag : 1;
            uint32_t pcm_enabled_flag                    : 1;
            uint32_t pcm_loop_filter_disabled_flag       : 1;
            uint32_t sps_temporal_mvp_enabled_flag       : 1;
            uint32_t low_delay_seq                       : 1;
            uint32_t hierachical_flag                    : 1;
            uint32_t reserved_bits                       : 14;
        } bits;
        uint32_t value;
    } seq_fields;

    uint8_t  log2_min_luma_coding_block_size_minus3;
    uint8_t  log2_diff_max_min_luma_coding_block_size;
    uint8_t  log2_min_transform_block_size_minus2;
    uint8_t  log2_diff_max_min_transform_block_size;
    uint8_t  max_transform_hierarchy_depth_inter;
    uint8_t  max_transform_hierarchy_depth_intra;
    uint32_t pcm_sample_bit_depth_luma_minus1;
    uint32_t pcm_sample_bit_depth_chroma_minus1;
    uint32_t log2_min_pcm_luma_coding_block_size_minus3;
    uint32_t log2_max_pcm_luma_coding_block_size_minus3;

    uint8_t  vui_parameters_present_flag;
    union {
        struct {
            uint32_t aspect_ratio_info_present_flag          : 1;
            uint32_t neutral_chroma_indication_flag          : 1;
            uint32_t field_seq_flag                          : 1;
            uint32_t vui_timing_info_present_flag            : 1;
            uint32_t bitstream_restriction_flag              : 1;
            uint32_t tiles_fixed_structure_flag              : 1;
            uint32_t motion_vectors_over_pic_boundaries_flag : 1;
            uint32_t restricted_ref_pic_lists_flag           : 1;
            uint32_t log2_max_mv_length_horizontal           : 5;
            uint32_t log2_max_mv_length_vertical             : 5;
            uint32_t reserved                                : 14;
        } bits;
        uint32_t value;
    } vui_fields;
    uint8_t  aspect_ratio_idc;
    uint32_t sar_width;
    uint32_t sar_height;
    uint32_t vui_num_units_in_tick;
    uint32_t vui_time_scale;
    uint32_t va_reserved[4];
} VAEncSequenceParameterBufferHEVC;

_Static_assert(offsetof(VAEncSequenceParameterBufferHEVC, seq_fields) == 0x18, "hevc seq_fields ABI");
_Static_assert(offsetof(VAEncSequenceParameterBufferHEVC, vui_num_units_in_tick) == 0x48, "hevc seq tick ABI");
_Static_assert(offsetof(VAEncSequenceParameterBufferHEVC, vui_time_scale) == 0x4c, "hevc seq scale ABI");

typedef struct {
    VAPictureHEVC decoded_curr_pic;
    VAPictureHEVC reference_frames[15];
    VABufferID    coded_buf;
    uint8_t       collocated_ref_pic_index;
    uint8_t       last_picture;
    uint8_t       pic_init_qp;
    int8_t        diff_cu_qp_delta_depth;
    int8_t        pps_cb_qp_offset;
    int8_t        pps_cr_qp_offset;
    uint8_t       num_tile_columns_minus1;
    uint8_t       num_tile_rows_minus1;
    uint8_t       column_width_minus1[19];
    uint8_t       row_height_minus1[21];
    uint8_t       log2_parallel_merge_level_minus2;
    uint8_t       ctu_max_bitsize_allowed;
    uint8_t       num_ref_idx_l0_default_active_minus1;
    uint8_t       num_ref_idx_l1_default_active_minus1;
    uint8_t       slice_pic_parameter_set_id;
    uint8_t       nal_unit_type;

    union {
        struct {
            uint32_t idr_pic_flag                             : 1;
            uint32_t coding_type                              : 2; /* 1=I, 2=P, 3=B */
            uint32_t reference_pic_flag                       : 1;
            uint32_t dependent_slice_segments_enabled_flag    : 1;
            uint32_t sign_data_hiding_enabled_flag            : 1;
            uint32_t constrained_intra_pred_flag              : 1;
            uint32_t transform_skip_enabled_flag              : 1;
            uint32_t cu_qp_delta_enabled_flag                 : 1;
            uint32_t weighted_pred_flag                       : 1;
            uint32_t weighted_bipred_flag                     : 1;
            uint32_t transquant_bypass_enabled_flag           : 1;
            uint32_t tiles_enabled_flag                       : 1;
            uint32_t entropy_coding_sync_enabled_flag         : 1;
            uint32_t loop_filter_across_tiles_enabled_flag    : 1;
            uint32_t pps_loop_filter_across_slices_enabled_flag : 1;
            uint32_t scaling_list_data_present_flag           : 1;
            uint32_t screen_content_flag                      : 1;
            uint32_t enable_gpu_weighted_prediction           : 1;
            uint32_t no_output_of_prior_pics_flag             : 1;
            uint32_t reserved                                 : 12;
        } bits;
        uint32_t value;
    } pic_fields;

    uint32_t va_reserved[4];
} VAEncPictureParameterBufferHEVC;

_Static_assert(offsetof(VAEncPictureParameterBufferHEVC, coded_buf) == 0x1c0, "hevc pic coded_buf ABI");
_Static_assert(offsetof(VAEncPictureParameterBufferHEVC, pic_fields) == 0x1fc, "hevc pic pic_fields ABI");

typedef struct {
    uint32_t      slice_segment_address;
    uint32_t      num_ctu_in_slice;
    uint8_t       slice_type; /* 0=B, 1=P, 2=I */
    uint8_t       slice_pic_parameter_set_id;
    uint8_t       num_ref_idx_l0_active_minus1;
    uint8_t       num_ref_idx_l1_active_minus1;
    VAPictureHEVC ref_pic_list0[15];
    VAPictureHEVC ref_pic_list1[15];
    uint8_t       luma_log2_weight_denom;
    int8_t        delta_chroma_log2_weight_denom;
    int8_t        delta_luma_weight_l0[15];
    int8_t        luma_offset_l0[15];
    int8_t        delta_chroma_weight_l0[15][2];
    int8_t        chroma_offset_l0[15][2];
    int8_t        delta_luma_weight_l1[15];
    int8_t        luma_offset_l1[15];
    int8_t        delta_chroma_weight_l1[15][2];
    int8_t        chroma_offset_l1[15][2];
    uint8_t       max_num_merge_cand;
    int8_t        slice_qp_delta;
    int8_t        slice_cb_qp_offset;
    int8_t        slice_cr_qp_offset;
    int8_t        slice_beta_offset_div2;
    int8_t        slice_tc_offset_div2;

    union {
        struct {
            uint32_t last_slice_of_pic_flag                  : 1;
            uint32_t dependent_slice_segment_flag            : 1;
            uint32_t colour_plane_id                         : 2;
            uint32_t slice_temporal_mvp_enabled_flag         : 1;
            uint32_t slice_sao_luma_flag                     : 1;
            uint32_t slice_sao_chroma_flag                   : 1;
            uint32_t num_ref_idx_active_override_flag        : 1;
            uint32_t mvd_l1_zero_flag                        : 1;
            uint32_t cabac_init_flag                         : 1;
            uint32_t slice_deblocking_filter_disabled_flag   : 1;
            uint32_t slice_loop_filter_across_slices_enabled_flag : 1;
            uint32_t collocated_from_l0_flag                 : 1;
            uint32_t reserved                                : 19;
        } bits;
        uint32_t value;
    } slice_fields;

    uint32_t va_reserved[4];
} VAEncSliceParameterBufferHEVC;

/* Must match ls_va_vtable in ls_va_h264.c */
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
    VAStatus (*vaPutImage)(void *ctx, VASurfaceID s, VAImageID img,
                           int sx, int sy, uint32_t sw, uint32_t sh,
                           int dx, int dy, uint32_t dw, uint32_t dh);
    void *rest[99];
} enc_va_vtable;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static const char *prof_name(int p) {
    switch (p) {
    case 6:  return "H264Main";
    case 7:  return "H264High";
    case 13: return "H264ConstrainedBaseline";
    case 14: return "JPEGBaseline";
    case 17: return "HEVCMain";
    case 18: return "HEVCMain10";
    case 32: return "AV1Profile0";
    case 33: return "AV1Profile1";
    default: return "Other";
    }
}

bool ls_va_enc_probe(bool verbose) {
    void *ctx = NULL, *vtp = NULL;
    pthread_mutex_t *lock = NULL;
    if (ls_va_shared_init(&ctx, &vtp, &lock) != 0) return false;
    enc_va_vtable *vt = (enc_va_vtable *)vtp;

    bool found = false;
    pthread_mutex_lock(lock);
    VAProfile profs[64];
    int nprof = 0;
    if (vt->vaQueryConfigProfiles && vt->vaQueryConfigProfiles(ctx, profs, &nprof) == 0) {
        for (int i = 0; i < nprof && i < 64; i++) {
            VAEntrypoint eps[16];
            int nep = 0;
            if (vt->vaQueryConfigEntrypoints &&
                vt->vaQueryConfigEntrypoints(ctx, profs[i], eps, &nep) == 0) {
                for (int j = 0; j < nep; j++) {
                    if (eps[j] == VAEntrypointEncSlice || eps[j] == VAEntrypointEncSliceLP) {
                        found = true;
                        if (verbose) {
                            fprintf(stderr, "[ls-va-enc] ENC profile=%d (%s) entrypoint=%d\n",
                                    profs[i], prof_name(profs[i]), eps[j]);
                        }
                    }
                }
            }
        }
    }
    pthread_mutex_unlock(lock);
    return found;
}

static int upload_nv12(void *ctx, enc_va_vtable *vt, VASurfaceID surf,
                       uint32_t w, uint32_t h, uint32_t coded_w, uint32_t coded_h,
                       const uint8_t *src_y, size_t y_stride,
                       const uint8_t *src_uv, size_t uv_stride) {
    VAImage img;
    memset(&img, 0, sizeof(img));
    bool derived = false;

    VAStatus st = vt->vaDeriveImage(ctx, surf, &img);
    if (st == 0) {
        derived = true;
    } else {
        /* Standard libva upload path: vaQueryImageFormats(NV12) -> vaCreateImage -> vaPutImage */
        VAImageFormat fmts[32];
        int nfmt = 0;
        if (!vt->vaQueryImageFormats || vt->vaQueryImageFormats(ctx, fmts, &nfmt) != 0 || nfmt <= 0) {
            fprintf(stderr, "[ls-va-enc] vaQueryImageFormats failed\n");
            return -1;
        }
        int nv12_idx = -1;
        for (int i = 0; i < nfmt && i < 32; i++) {
            if (fmts[i].fourcc == 0x3231564eu) { /* 'NV12' */
                nv12_idx = i;
                break;
            }
        }
        if (nv12_idx < 0) {
            fprintf(stderr, "[ls-va-enc] NV12 VAImageFormat not found\n");
            return -1;
        }
        st = vt->vaCreateImage(ctx, &fmts[nv12_idx], (int)coded_w, (int)coded_h, &img);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateImage(NV12 %ux%u) failed st=%d\n", coded_w, coded_h, st);
            return -1;
        }
    }

    void *ptr = NULL;
    st = vt->vaMapBuffer(ctx, img.buf, &ptr);
    if (st != 0 || !ptr) {
        fprintf(stderr, "[ls-va-enc] vaMapBuffer(input) failed st=%d\n", st);
        vt->vaDestroyImage(ctx, img.image_id);
        return -1;
    }
    uint8_t *dst_y  = (uint8_t *)ptr + img.offsets[0];
    uint8_t *dst_uv = (uint8_t *)ptr + img.offsets[1];
    uint32_t dp_y   = img.pitches[0];
    uint32_t dp_uv  = img.pitches[1];

    /* Stream NV12 planes into WC BAR0 VRAM with 4-way non-temporal AVX2/SSE2 stores;
     * pad edge rows directly from cached src_y/src_uv (never read back from WC BAR0!). */
    ls_vpu_copy_plane_nt(dst_y, dp_y, src_y, y_stride, w, h);
    if (dp_y > w && w > 0) {
        for (uint32_t r = 0; r < h; r++) {
            memset(dst_y + (size_t)r * dp_y + w, src_y[(size_t)r * y_stride + w - 1], dp_y - w);
        }
    }
    if (h > 0 && img.height > h) {
        const uint8_t *last_y = src_y + (size_t)(h - 1u) * y_stride;
        uint8_t last_px = (w > 0) ? last_y[w - 1u] : 0;
        for (uint32_t r = h; r < img.height; r++) {
            memcpy(dst_y + (size_t)r * dp_y, last_y, w);
            if (dp_y > w && w > 0) memset(dst_y + (size_t)r * dp_y + w, last_px, dp_y - w);
        }
    }

    uint32_t uv_h = (h + 1u) / 2u;
    uint32_t img_uv_h = (img.height + 1u) / 2u;
    ls_vpu_copy_plane_nt(dst_uv, dp_uv, src_uv, uv_stride, w, uv_h);
    if (uv_h > 0 && img_uv_h > uv_h) {
        const uint8_t *last_uv = src_uv + (size_t)(uv_h - 1u) * uv_stride;
        for (uint32_t r = uv_h; r < img_uv_h; r++) {
            memcpy(dst_uv + (size_t)r * dp_uv, last_uv, w);
        }
    }

    vt->vaUnmapBuffer(ctx, img.buf);
    if (!derived) {
        st = vt->vaPutImage(ctx, surf, img.image_id, 0, 0, coded_w, coded_h, 0, 0, coded_w, coded_h);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaPutImage failed st=%d\n", st);
            vt->vaDestroyImage(ctx, img.image_id);
            return -1;
        }
    }
    vt->vaDestroyImage(ctx, img.image_id);
    return 0;
}

static int upload_p010(void *ctx, enc_va_vtable *vt, VASurfaceID surf,
                       uint32_t w, uint32_t h, uint32_t coded_w, uint32_t coded_h,
                       const uint16_t *src_y, size_t y_stride,
                       const uint16_t *src_uv, size_t uv_stride) {
    VAImage img;
    memset(&img, 0, sizeof(img));
    bool derived = false;

    VAStatus st = vt->vaDeriveImage(ctx, surf, &img);
    if (st == 0) {
        derived = true;
    } else {
        VAImageFormat fmts[32];
        int nfmt = 0;
        if (!vt->vaQueryImageFormats || vt->vaQueryImageFormats(ctx, fmts, &nfmt) != 0 || nfmt <= 0) {
            fprintf(stderr, "[ls-va-enc] vaQueryImageFormats(P010) failed\n");
            return -1;
        }
        int p010_idx = -1;
        for (int i = 0; i < nfmt && i < 32; i++) {
            if (fmts[i].fourcc == VA_FOURCC_P010) {
                p010_idx = i;
                break;
            }
        }
        if (p010_idx < 0) {
            fprintf(stderr, "[ls-va-enc] P010 VAImageFormat not found\n");
            return -1;
        }
        st = vt->vaCreateImage(ctx, &fmts[p010_idx], (int)coded_w, (int)coded_h, &img);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateImage(P010 %ux%u) failed st=%d\n", coded_w, coded_h, st);
            return -1;
        }
    }

    void *ptr = NULL;
    st = vt->vaMapBuffer(ctx, img.buf, &ptr);
    if (st != 0 || !ptr) {
        fprintf(stderr, "[ls-va-enc] vaMapBuffer(input P010) failed st=%d\n", st);
        vt->vaDestroyImage(ctx, img.image_id);
        return -1;
    }

    uint8_t *dst_y  = (uint8_t *)ptr + img.offsets[0];
    uint8_t *dst_uv = (uint8_t *)ptr + img.offsets[1];
    uint32_t dp_y   = img.pitches[0];
    uint32_t dp_uv  = img.pitches[1];

    const uint8_t *sy_bytes  = (const uint8_t *)src_y;
    const uint8_t *suv_bytes = (const uint8_t *)src_uv;
    size_t row_bytes_y  = (size_t)w * 2u;
    size_t row_bytes_uv = ((size_t)(w + 1u) / 2u) * 4u;
    if (row_bytes_y > dp_y) row_bytes_y = dp_y;
    if (row_bytes_uv > dp_uv) row_bytes_uv = dp_uv;

    /* Stream P010 Y plane (2 bytes/pixel, MSB-aligned 10-bit) into WC BAR0 VRAM;
     * pad right/bottom edges strictly from cached host memory (never read WC BAR0). */
    ls_vpu_copy_plane_nt(dst_y, dp_y, sy_bytes, y_stride, row_bytes_y, h);
    if (dp_y > row_bytes_y && w > 0) {
        size_t pad_px = (dp_y - row_bytes_y) / 2u;
        for (uint32_t r = 0; r < h; r++) {
            const uint16_t *srow = (const uint16_t *)(sy_bytes + (size_t)r * y_stride);
            uint16_t last_px = srow[w - 1u];
            uint16_t *dpad = (uint16_t *)(dst_y + (size_t)r * dp_y + row_bytes_y);
            for (size_t p = 0; p < pad_px; p++) dpad[p] = last_px;
        }
    }
    if (h > 0 && img.height > h) {
        const uint8_t *last_y_row = sy_bytes + (size_t)(h - 1u) * y_stride;
        uint16_t last_px = (w > 0) ? ((const uint16_t *)last_y_row)[w - 1u] : 0;
        size_t pad_px = (dp_y > row_bytes_y) ? ((dp_y - row_bytes_y) / 2u) : 0;
        for (uint32_t r = h; r < img.height; r++) {
            uint8_t *drow = dst_y + (size_t)r * dp_y;
            memcpy(drow, last_y_row, row_bytes_y);
            uint16_t *dpad = (uint16_t *)(drow + row_bytes_y);
            for (size_t p = 0; p < pad_px; p++) dpad[p] = last_px;
        }
    }

    uint32_t uv_h = (h + 1u) / 2u;
    uint32_t img_uv_h = (img.height + 1u) / 2u;
    ls_vpu_copy_plane_nt(dst_uv, dp_uv, suv_bytes, uv_stride, row_bytes_uv, uv_h);
    if (dp_uv > row_bytes_uv && row_bytes_uv >= 4u) {
        size_t pad_pairs = (dp_uv - row_bytes_uv) / 4u;
        for (uint32_t r = 0; r < uv_h; r++) {
            const uint8_t *srow = suv_bytes + (size_t)r * uv_stride;
            uint32_t last_uv;
            memcpy(&last_uv, srow + row_bytes_uv - 4u, 4u);
            uint32_t *dpad = (uint32_t *)(dst_uv + (size_t)r * dp_uv + row_bytes_uv);
            for (size_t p = 0; p < pad_pairs; p++) dpad[p] = last_uv;
        }
    }
    if (uv_h > 0 && img_uv_h > uv_h) {
        const uint8_t *last_uv_row = suv_bytes + (size_t)(uv_h - 1u) * uv_stride;
        uint32_t last_uv = 0;
        if (row_bytes_uv >= 4u) memcpy(&last_uv, last_uv_row + row_bytes_uv - 4u, 4u);
        size_t pad_pairs = (dp_uv > row_bytes_uv) ? ((dp_uv - row_bytes_uv) / 4u) : 0;
        for (uint32_t r = uv_h; r < img_uv_h; r++) {
            uint8_t *drow = dst_uv + (size_t)r * dp_uv;
            memcpy(drow, last_uv_row, row_bytes_uv);
            uint32_t *dpad = (uint32_t *)(drow + row_bytes_uv);
            for (size_t p = 0; p < pad_pairs; p++) dpad[p] = last_uv;
        }
    }

    vt->vaUnmapBuffer(ctx, img.buf);
    if (!derived) {
        st = vt->vaPutImage(ctx, surf, img.image_id, 0, 0, coded_w, coded_h, 0, 0, coded_w, coded_h);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaPutImage(P010) failed st=%d\n", st);
            vt->vaDestroyImage(ctx, img.image_id);
            return -1;
        }
    }
    vt->vaDestroyImage(ctx, img.image_id);
    return 0;
}

int ls_va_enc_open(LsVaEnc *e, const LsVaEncConfig *cfg) {
    if (!e || !cfg || cfg->width < 64 || cfg->height < 64) return -1;
    memset(e, 0, sizeof(*e));
    e->cfg = *cfg;
    if (e->cfg.fps_num == 0) e->cfg.fps_num = 30;
    if (e->cfg.fps_den == 0) e->cfg.fps_den = 1;
    if (e->cfg.gop_size == 0) e->cfg.gop_size = 60;
    if (e->cfg.init_qp == 0) e->cfg.init_qp = 26;
    e->cfg_id = VA_INVALID_ID;
    e->ctx_id = VA_INVALID_ID;
    e->in_surf = VA_INVALID_SURFACE;
    e->coded_buf = VA_INVALID_ID;
    e->last_ref_surf = VA_INVALID_SURFACE;
    for (int i = 0; i < 4; i++) e->recon_surfs[i] = VA_INVALID_SURFACE;

    if (e->cfg.codec != LSVA_ENC_H264 && e->cfg.codec != LSVA_ENC_HEVC) {
        fprintf(stderr, "[ls-va-enc] unsupported codec=%d (VC9000E supports H.264 / HEVC)\n", e->cfg.codec);
        return -1;
    }
    if (e->cfg.bit_depth > 8 && e->cfg.codec != LSVA_ENC_HEVC) {
        fprintf(stderr, "[ls-va-enc] 10-bit encoding is only supported for HEVC Main10\n");
        return -1;
    }

    bool is_10bit = (e->cfg.codec == LSVA_ENC_HEVC) &&
                    (e->cfg.bit_depth > 8 || e->cfg.profile == VAProfileHEVCMain10);
    e->bit_depth = is_10bit ? 10 : 8;

    void *ctx = NULL, *vtp = NULL;
    pthread_mutex_t *lock = NULL;
    if (ls_va_shared_init(&ctx, &vtp, &lock) != 0) return -1;
    enc_va_vtable *vt = (enc_va_vtable *)vtp;

    /* Align coded dimensions: 16 for H.264 MB, 8 for HEVC min CU (64 for CTU surface safety) */
    uint32_t align = (e->cfg.codec == LSVA_ENC_HEVC) ? 8u : 16u;
    e->coded_w = (e->cfg.width  + align - 1u) & ~(align - 1u);
    e->coded_h = (e->cfg.height + align - 1u) & ~(align - 1u);

    VAProfile prof = e->cfg.profile;
    if (is_10bit) prof = VAProfileHEVCMain10;
    else if (!prof) prof = (e->cfg.codec == LSVA_ENC_HEVC) ? VAProfileHEVCMain : VAProfileH264Main;
    uint32_t rc_mode = (e->cfg.bitrate > 0) ? VA_RC_CBR : VA_RC_CQP;
    uint32_t rt_fmt  = is_10bit ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    uint32_t fourcc  = is_10bit ? VA_FOURCC_P010 : VA_FOURCC_NV12;

    pthread_mutex_lock(lock);
    ls_va_set_prefer_vram(1);

    VAConfigAttrib attribs[2] = {
        { VAConfigAttribRateControl, rc_mode },
        { VAConfigAttribRTFormat,    rt_fmt  },
    };
    VAStatus st = vt->vaCreateConfig(ctx, prof, VAEntrypointEncSlice, attribs, 2, &e->cfg_id);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaCreateConfig(prof=%d, rt=0x%x, rc=0x%x) failed st=%d\n",
                prof, rt_fmt, rc_mode, st);
        goto fail;
    }

typedef struct {
    int type;       /* VAGenericValueTypeInteger = 1 */
    union {
        int32_t i;
        float   f;
        void   *p;
        void  (*fn)(void);
    } value;
} VAGenericValue;

typedef struct {
    int            type;   /* VASurfaceAttribPixelFormat = 1 */
    uint32_t       flags;  /* VA_SURFACE_ATTRIB_SETTABLE = 2 */
    VAGenericValue value;
} VASurfaceAttrib;

typedef VAStatus (*vaCreateSurfaces2_fn)(void *ctx, uint32_t fmt, uint32_t w, uint32_t h,
                                         VASurfaceID *surfs, uint32_t nsurfs,
                                         VASurfaceAttrib *attribs, uint32_t nattribs);

    /* Create 1 input surface + 2 recon surfaces with explicit NV12 or P010 pixel format */
    VASurfaceID all_surfs[3] = { VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE };
    vaCreateSurfaces2_fn create_surfs2 = (vaCreateSurfaces2_fn)(((void **)vt)[0x168 / 8]);
    if (create_surfs2) {
        VASurfaceAttrib sattr;
        memset(&sattr, 0, sizeof(sattr));
        sattr.type = 1;           /* VASurfaceAttribPixelFormat */
        sattr.flags = 2;          /* VA_SURFACE_ATTRIB_SETTABLE */
        sattr.value.type = 1;     /* VAGenericValueTypeInteger */
        sattr.value.value.i = (int32_t)fourcc;
        st = create_surfs2(ctx, rt_fmt, e->coded_w, e->coded_h, all_surfs, 3, &sattr, 1);
    } else {
        st = vt->vaCreateSurfaces(ctx, (int)e->coded_w, (int)e->coded_h, (int)rt_fmt, 3, all_surfs);
    }
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaCreateSurfaces2(%s %ux%u) failed st=%d\n",
                is_10bit ? "P010" : "NV12", e->coded_w, e->coded_h, st);
        goto fail;
    }
    e->in_surf = all_surfs[0];
    e->recon_surfs[0] = all_surfs[1];
    e->recon_surfs[1] = all_surfs[2];
    e->n_recon = 2;

    st = vt->vaCreateContext(ctx, e->cfg_id, (int)e->coded_w, (int)e->coded_h,
                             VA_PROGRESSIVE, all_surfs, 3, &e->ctx_id);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaCreateContext failed st=%d\n", st);
        goto fail;
    }

    e->coded_buf_size = is_10bit ? (e->coded_w * e->coded_h * 2u)
                                 : (e->coded_w * e->coded_h * 3u / 2u);
    uint32_t min_coded = is_10bit ? (512u * 1024u) : (256u * 1024u);
    if (e->coded_buf_size < min_coded) e->coded_buf_size = min_coded;
    st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncCodedBufferType,
                            e->coded_buf_size, 1, NULL, &e->coded_buf);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaCreateBuffer(coded_buf) failed st=%d\n", st);
        goto fail;
    }

    if (e->cfg.verbose) {
        fprintf(stderr, "[ls-va-enc] opened %s %s %ux%u (coded %ux%u) fps=%u/%u bitrate=%u qp=%u gop=%u\n",
                e->cfg.codec == LSVA_ENC_HEVC ? (is_10bit ? "HEVC-Main10" : "HEVC-Main") : "H.264",
                is_10bit ? "P010" : "NV12",
                e->cfg.width, e->cfg.height, e->coded_w, e->coded_h,
                e->cfg.fps_num, e->cfg.fps_den, e->cfg.bitrate, e->cfg.init_qp, e->cfg.gop_size);
    }

    ls_va_set_prefer_vram(0);
    pthread_mutex_unlock(lock);
    return 0;

fail:
    ls_va_set_prefer_vram(0);
    pthread_mutex_unlock(lock);
    ls_va_enc_close(e);
    return -1;
}

void ls_va_enc_close(LsVaEnc *e) {
    if (!e) return;
    void *ctx = NULL, *vtp = NULL;
    pthread_mutex_t *lock = NULL;
    if (ls_va_shared_init(&ctx, &vtp, &lock) != 0) return;
    enc_va_vtable *vt = (enc_va_vtable *)vtp;

    pthread_mutex_lock(lock);
    if (e->coded_buf != VA_INVALID_ID) {
        vt->vaDestroyBuffer(ctx, e->coded_buf);
        e->coded_buf = VA_INVALID_ID;
    }
    if (e->ctx_id != VA_INVALID_ID) {
        vt->vaDestroyContext(ctx, e->ctx_id);
        e->ctx_id = VA_INVALID_ID;
    }
    VASurfaceID to_free[5];
    int nf = 0;
    if (e->in_surf != VA_INVALID_SURFACE) {
        to_free[nf++] = e->in_surf;
        e->in_surf = VA_INVALID_SURFACE;
    }
    for (int i = 0; i < e->n_recon; i++) {
        if (e->recon_surfs[i] != VA_INVALID_SURFACE) {
            to_free[nf++] = e->recon_surfs[i];
            e->recon_surfs[i] = VA_INVALID_SURFACE;
        }
    }
    if (nf > 0) vt->vaDestroySurfaces(ctx, to_free, nf);
    if (e->cfg_id != VA_INVALID_ID) {
        vt->vaDestroyConfig(ctx, e->cfg_id);
        e->cfg_id = VA_INVALID_ID;
    }
    pthread_mutex_unlock(lock);
}

static int encode_frame_common(LsVaEnc *e,
                               bool is_p010,
                               const void *src_y, size_t y_stride,
                               const void *src_uv, size_t uv_stride,
                               bool force_idr,
                               uint8_t **out_data, size_t *out_size,
                               bool *out_is_keyframe) {
    if (!e || e->ctx_id == VA_INVALID_ID || !src_y || !src_uv || !out_data || !out_size) return -1;
    if (is_p010 != (e->bit_depth > 8)) {
        fprintf(stderr, "[ls-va-enc] format mismatch: session is %u-bit, input is %s\n",
                e->bit_depth, is_p010 ? "P010" : "NV12");
        return -1;
    }
    *out_data = NULL;
    *out_size = 0;

    void *ctx = NULL, *vtp = NULL;
    pthread_mutex_t *lock = NULL;
    if (ls_va_shared_init(&ctx, &vtp, &lock) != 0) return -1;
    enc_va_vtable *vt = (enc_va_vtable *)vtp;

    bool is_idr = force_idr || !e->seq_sent || (e->frame_num >= e->cfg.gop_size);
    if (is_idr) {
        e->frame_num = 0;
        e->pic_order_cnt = 0;
    }
    if (out_is_keyframe) *out_is_keyframe = is_idr;

    uint32_t mb_w = e->coded_w / 16u;
    uint32_t mb_h = e->coded_h / 16u;
    VASurfaceID recon = e->recon_surfs[e->recon_idx % e->n_recon];
    e->recon_idx++;

    pthread_mutex_lock(lock);
    ls_va_set_prefer_vram(1);
    double t0 = now_ms();

    /* 1. Upload NV12 or P010 pixels to input surface */
    int up_rc = is_p010
        ? upload_p010(ctx, vt, e->in_surf, e->cfg.width, e->cfg.height, e->coded_w, e->coded_h,
                      (const uint16_t *)src_y, y_stride, (const uint16_t *)src_uv, uv_stride)
        : upload_nv12(ctx, vt, e->in_surf, e->cfg.width, e->cfg.height, e->coded_w, e->coded_h,
                      (const uint8_t *)src_y, y_stride, (const uint8_t *)src_uv, uv_stride);
    if (up_rc != 0) {
        ls_va_set_prefer_vram(0);
        pthread_mutex_unlock(lock);
        return -1;
    }

    VABufferID bufs[8];
    int nbufs = 0;
    VAStatus st = 0;

    /* 2. Sequence parameters first (initializes layers), then Misc (FrameRate / RateControl) */
    if (!e->seq_sent || is_idr) {
        VABufferID seq_buf = VA_INVALID_ID;
        if (e->cfg.codec == LSVA_ENC_HEVC) {
            VAEncSequenceParameterBufferHEVC hseq;
            memset(&hseq, 0, sizeof(hseq));
            hseq.general_profile_idc = (e->bit_depth > 8) ? 2 : 1; /* Main10 / Main */
            hseq.general_level_idc = (e->coded_w > 1920 || e->coded_h > 1088) ? 153 : 123; /* 5.1 / 4.1 */
            hseq.general_tier_flag = 0;
            hseq.intra_period = e->cfg.gop_size;
            hseq.intra_idr_period = e->cfg.gop_size;
            hseq.ip_period = 1;
            hseq.bits_per_second = e->cfg.bitrate;
            hseq.pic_width_in_luma_samples = (uint16_t)e->coded_w;
            hseq.pic_height_in_luma_samples = (uint16_t)e->coded_h;
            hseq.seq_fields.bits.chroma_format_idc = 1;
            hseq.seq_fields.bits.bit_depth_luma_minus8 = (e->bit_depth > 8) ? 2u : 0u;
            hseq.seq_fields.bits.bit_depth_chroma_minus8 = (e->bit_depth > 8) ? 2u : 0u;
            hseq.seq_fields.bits.strong_intra_smoothing_enable_flag = 1;
            hseq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1;
            hseq.seq_fields.bits.low_delay_seq = 1;
            hseq.log2_min_luma_coding_block_size_minus3 = 0;    /* 8x8 */
            hseq.log2_diff_max_min_luma_coding_block_size = 3;  /* 64x64 CTU */
            hseq.log2_min_transform_block_size_minus2 = 0;      /* 4x4 */
            hseq.log2_diff_max_min_transform_block_size = 3;    /* 32x32 */
            hseq.max_transform_hierarchy_depth_inter = 2;
            hseq.max_transform_hierarchy_depth_intra = 2;
            hseq.vui_parameters_present_flag = 1;
            hseq.vui_fields.bits.vui_timing_info_present_flag = 1;
            hseq.vui_num_units_in_tick = e->cfg.fps_den;
            hseq.vui_time_scale = e->cfg.fps_num;

            st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncSequenceParameterBufferType,
                                    sizeof(hseq), 1, &hseq, &seq_buf);
        } else {
            VAEncSequenceParameterBufferH264 seq;
            memset(&seq, 0, sizeof(seq));
            seq.seq_parameter_set_id = 0;
            seq.level_idc = 41; /* Level 4.1 (up to 1080p@30 / 720p@60) */
            if (e->coded_w > 1920 || e->coded_h > 1088) seq.level_idc = 51;
            seq.intra_period = e->cfg.gop_size;
            seq.intra_idr_period = e->cfg.gop_size;
            seq.ip_period = 1; /* IPPP (no B-frames for low latency) */
            seq.bits_per_second = e->cfg.bitrate;
            seq.max_num_ref_frames = 1;
            seq.picture_width_in_mbs = (uint16_t)mb_w;
            seq.picture_height_in_mbs = (uint16_t)mb_h;
            seq.seq_fields.bits.chroma_format_idc = 1; /* 4:2:0 */
            seq.seq_fields.bits.frame_mbs_only_flag = 1;
            seq.seq_fields.bits.direct_8x8_inference_flag = 1;
            seq.seq_fields.bits.log2_max_frame_num_minus4 = 4; /* max_frame_num = 256 */
            seq.seq_fields.bits.pic_order_cnt_type = 0;
            seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
            if (e->coded_w > e->cfg.width || e->coded_h > e->cfg.height) {
                seq.frame_cropping_flag = 1;
                seq.frame_crop_right_offset  = (e->coded_w - e->cfg.width) / 2u;
                seq.frame_crop_bottom_offset = (e->coded_h - e->cfg.height) / 2u;
            }
            seq.vui_parameters_present_flag = 1;
            seq.vui_fields.bits.timing_info_present_flag = 1;
            seq.vui_fields.bits.fixed_frame_rate_flag = 1;
            seq.num_units_in_tick = e->cfg.fps_den;
            seq.time_scale = e->cfg.fps_num * 2u;

            st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncSequenceParameterBufferType,
                                    sizeof(seq), 1, &seq, &seq_buf);
        }
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateBuffer(seq) failed st=%d\n", st);
            goto fail_unlock;
        }
        bufs[nbufs++] = seq_buf;

        struct {
            uint32_t type;
            uint32_t framerate;
            uint32_t framerate_flags;
            uint32_t va_reserved[4];
        } fr_misc;
        memset(&fr_misc, 0, sizeof(fr_misc));
        fr_misc.type = VAEncMiscParameterTypeFrameRate;
        fr_misc.framerate = (e->cfg.fps_num & 0xffffu) | ((e->cfg.fps_den & 0xffffu) << 16);
        VABufferID fr_buf = VA_INVALID_ID;
        st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncMiscParameterBufferType,
                                sizeof(fr_misc), 1, &fr_misc, &fr_buf);
        if (st == 0 && fr_buf != VA_INVALID_ID) bufs[nbufs++] = fr_buf;

        if (e->cfg.bitrate > 0) {
            struct {
                uint32_t type;
                uint32_t bits_per_second;
                uint32_t target_percentage;
                uint32_t window_size;
                uint32_t initial_qp;
                uint32_t min_qp;
                uint32_t basic_unit_size;
                uint32_t rc_flags;
                uint32_t ICQ_quality_factor;
                uint32_t max_qp;
                uint32_t quality_factor;
                double   target_frame_size;
                uint32_t va_reserved[4];
            } rc_misc;
            memset(&rc_misc, 0, sizeof(rc_misc));
            rc_misc.type = VAEncMiscParameterTypeRateControl;
            rc_misc.bits_per_second = e->cfg.bitrate;
            rc_misc.target_percentage = 95;
            rc_misc.window_size = 1000;
            rc_misc.initial_qp = e->cfg.init_qp;
            rc_misc.min_qp = 10;
            rc_misc.max_qp = 51;
            VABufferID rc_buf = VA_INVALID_ID;
            st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncMiscParameterBufferType,
                                    sizeof(rc_misc), 1, &rc_misc, &rc_buf);
            if (st == 0 && rc_buf != VA_INVALID_ID) bufs[nbufs++] = rc_buf;
        }
    }

    /* 3. Picture & 4. Slice parameters */
    VABufferID pic_buf = VA_INVALID_ID;
    VABufferID sl_buf  = VA_INVALID_ID;
    if (e->cfg.codec == LSVA_ENC_HEVC) {
        VAEncPictureParameterBufferHEVC hpic;
        memset(&hpic, 0, sizeof(hpic));
        hpic.decoded_curr_pic.picture_id = recon;
        hpic.decoded_curr_pic.pic_order_cnt = (int32_t)e->frame_num;
        hpic.decoded_curr_pic.flags = 0;
        for (int i = 0; i < 15; i++) {
            hpic.reference_frames[i].picture_id = VA_INVALID_SURFACE;
            hpic.reference_frames[i].flags = VA_PICTURE_HEVC_INVALID;
        }
        if (!is_idr && e->last_ref_surf != VA_INVALID_SURFACE) {
            hpic.reference_frames[0].picture_id = e->last_ref_surf;
            hpic.reference_frames[0].pic_order_cnt = (int32_t)e->last_ref_frame_num;
            hpic.reference_frames[0].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
        }
        hpic.coded_buf = e->coded_buf;
        hpic.collocated_ref_pic_index = 0xffu;
        hpic.pic_init_qp = (uint8_t)e->cfg.init_qp;
        hpic.nal_unit_type = is_idr ? 19u : 1u; /* IDR_W_RADL / TRAIL_R */
        hpic.pic_fields.bits.idr_pic_flag = is_idr ? 1u : 0u;
        hpic.pic_fields.bits.coding_type = is_idr ? 1u : 2u; /* 1=I, 2=P */
        hpic.pic_fields.bits.reference_pic_flag = 1u;
        hpic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1u;
        hpic.pic_fields.bits.loop_filter_across_tiles_enabled_flag = 1u;

        st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncPictureParameterBufferType,
                                sizeof(hpic), 1, &hpic, &pic_buf);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateBuffer(hevc pic) failed st=%d\n", st);
            goto fail_unlock;
        }
        bufs[nbufs++] = pic_buf;

        VAEncSliceParameterBufferHEVC hsl;
        memset(&hsl, 0, sizeof(hsl));
        hsl.slice_segment_address = 0;
        hsl.num_ctu_in_slice = ((e->coded_w + 63u) / 64u) * ((e->coded_h + 63u) / 64u);
        hsl.slice_type = is_idr ? 2u : 1u; /* HEVC: 2=I, 1=P, 0=B */
        hsl.max_num_merge_cand = 5;
        for (int i = 0; i < 15; i++) {
            hsl.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
            hsl.ref_pic_list0[i].flags = VA_PICTURE_HEVC_INVALID;
            hsl.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
            hsl.ref_pic_list1[i].flags = VA_PICTURE_HEVC_INVALID;
        }
        if (!is_idr && e->last_ref_surf != VA_INVALID_SURFACE) {
            hsl.ref_pic_list0[0] = hpic.reference_frames[0];
        }
        hsl.slice_fields.bits.last_slice_of_pic_flag = 1u;
        hsl.slice_fields.bits.slice_sao_luma_flag = 1u;
        hsl.slice_fields.bits.slice_sao_chroma_flag = 1u;
        hsl.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1u;

        st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncSliceParameterBufferType,
                                sizeof(hsl), 1, &hsl, &sl_buf);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateBuffer(hevc slice) failed st=%d\n", st);
            goto fail_unlock;
        }
        bufs[nbufs++] = sl_buf;
    } else {
        VAEncPictureParameterBufferH264 pic;
        memset(&pic, 0, sizeof(pic));
        pic.CurrPic.picture_id = recon;
        pic.CurrPic.frame_idx = e->frame_num;
        pic.CurrPic.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        pic.CurrPic.TopFieldOrderCnt = (int32_t)e->pic_order_cnt;
        pic.CurrPic.BottomFieldOrderCnt = (int32_t)e->pic_order_cnt;
        for (int i = 0; i < 16; i++) {
            pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
            pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
        }
        if (!is_idr && e->last_ref_surf != VA_INVALID_SURFACE) {
            pic.ReferenceFrames[0].picture_id = e->last_ref_surf;
            pic.ReferenceFrames[0].frame_idx = e->last_ref_frame_num;
            pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
            pic.ReferenceFrames[0].TopFieldOrderCnt = (int32_t)e->last_ref_poc;
            pic.ReferenceFrames[0].BottomFieldOrderCnt = (int32_t)e->last_ref_poc;
        }
        pic.coded_buf = e->coded_buf;
        pic.pic_parameter_set_id = 0;
        pic.seq_parameter_set_id = 0;
        pic.frame_num = (uint16_t)e->frame_num;
        pic.pic_init_qp = (uint8_t)e->cfg.init_qp;
        pic.num_ref_idx_l0_active_minus1 = 0;
        pic.num_ref_idx_l1_active_minus1 = 0;
        pic.pic_fields.bits.idr_pic_flag = is_idr ? 1u : 0u;
        pic.pic_fields.bits.reference_pic_flag = 1u;
        pic.pic_fields.bits.entropy_coding_mode_flag = 1u; /* CABAC for Main/High */
        pic.pic_fields.bits.deblocking_filter_control_present_flag = 1u;

        st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncPictureParameterBufferType,
                                sizeof(pic), 1, &pic, &pic_buf);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateBuffer(pic) failed st=%d\n", st);
            goto fail_unlock;
        }
        bufs[nbufs++] = pic_buf;

        VAEncSliceParameterBufferH264 sl;
        memset(&sl, 0, sizeof(sl));
        sl.macroblock_address = 0;
        sl.num_macroblocks = mb_w * mb_h;
        sl.macroblock_info = VA_INVALID_ID;
        sl.slice_type = is_idr ? 2u : 0u; /* 2=I, 0=P */
        sl.pic_parameter_set_id = 0;
        sl.idr_pic_id = (uint16_t)e->idr_pic_id;
        sl.pic_order_cnt_lsb = (uint16_t)(e->pic_order_cnt & 0xffu);
        for (int i = 0; i < 32; i++) {
            sl.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
            sl.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
            sl.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
            sl.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
        }
        if (!is_idr && e->last_ref_surf != VA_INVALID_SURFACE) {
            sl.RefPicList0[0] = pic.ReferenceFrames[0];
        }
        sl.disable_deblocking_filter_idc = 0;

        st = vt->vaCreateBuffer(ctx, e->ctx_id, VAEncSliceParameterBufferType,
                                sizeof(sl), 1, &sl, &sl_buf);
        if (st != 0) {
            fprintf(stderr, "[ls-va-enc] vaCreateBuffer(slice) failed st=%d\n", st);
            goto fail_unlock;
        }
        bufs[nbufs++] = sl_buf;
    }

    /* 5. Submit to VC9000E */
    st = vt->vaBeginPicture(ctx, e->ctx_id, e->in_surf);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaBeginPicture failed st=%d\n", st);
        goto fail_unlock;
    }
    st = vt->vaRenderPicture(ctx, e->ctx_id, bufs, nbufs);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaRenderPicture failed st=%d\n", st);
        goto fail_unlock;
    }
    st = vt->vaEndPicture(ctx, e->ctx_id);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaEndPicture failed st=%d\n", st);
        goto fail_unlock;
    }
    st = vt->vaSyncSurface(ctx, e->in_surf);
    if (st != 0) {
        fprintf(stderr, "[ls-va-enc] vaSyncSurface failed st=%d\n", st);
        goto fail_unlock;
    }

    /* 6. Read back encoded bitstream from coded_buf */
    VACodedBufferSegment *seg = NULL;
    st = vt->vaMapBuffer(ctx, e->coded_buf, (void **)&seg);
    if (st != 0 || !seg) {
        fprintf(stderr, "[ls-va-enc] vaMapBuffer(coded_buf) failed st=%d\n", st);
        goto fail_unlock;
    }

    size_t total = 0;
    for (VACodedBufferSegment *s = seg; s; s = (VACodedBufferSegment *)s->next) {
        total += s->size;
    }
    uint8_t *out = (uint8_t *)malloc(total > 0 ? total : 1);
    if (!out) {
        vt->vaUnmapBuffer(ctx, e->coded_buf);
        goto fail_unlock;
    }
    size_t off = 0;
    for (VACodedBufferSegment *s = seg; s; s = (VACodedBufferSegment *)s->next) {
        if (s->size > 0 && s->buf) {
            ls_vpu_read_wc(out + off, (const uint8_t *)s->buf, s->size);
            off += s->size;
        }
    }
    vt->vaUnmapBuffer(ctx, e->coded_buf);

    for (int i = 0; i < nbufs; i++) vt->vaDestroyBuffer(ctx, bufs[i]);

    e->last_hw_ms = now_ms() - t0;
    e->seq_sent = true;
    e->last_ref_surf = recon;
    e->last_ref_frame_num = e->frame_num;
    e->last_ref_poc = e->pic_order_cnt;
    if (is_idr) e->idr_pic_id++;
    e->frame_num++;
    e->pic_order_cnt += 2u;

    *out_data = out;
    *out_size = total;
    if (e->cfg.verbose) {
        fprintf(stderr, "[ls-va-enc] frame #%u %s -> %zu bytes (%.2f ms)\n",
                e->frame_num - 1, is_idr ? "IDR" : "P", total, e->last_hw_ms);
    }

    ls_va_set_prefer_vram(0);
    pthread_mutex_unlock(lock);
    return 0;

fail_unlock:
    for (int i = 0; i < nbufs; i++) vt->vaDestroyBuffer(ctx, bufs[i]);
    ls_va_set_prefer_vram(0);
    pthread_mutex_unlock(lock);
    return -1;
}

int ls_va_enc_encode_nv12(LsVaEnc *e,
                          const uint8_t *src_y, size_t y_stride,
                          const uint8_t *src_uv, size_t uv_stride,
                          bool force_idr,
                          uint8_t **out_data, size_t *out_size,
                          bool *out_is_keyframe) {
    return encode_frame_common(e, false, src_y, y_stride, src_uv, uv_stride,
                               force_idr, out_data, out_size, out_is_keyframe);
}

int ls_va_enc_encode_p010(LsVaEnc *e,
                          const uint16_t *src_y, size_t y_stride,
                          const uint16_t *src_uv, size_t uv_stride,
                          bool force_idr,
                          uint8_t **out_data, size_t *out_size,
                          bool *out_is_keyframe) {
    return encode_frame_common(e, true, src_y, y_stride, src_uv, uv_stride,
                               force_idr, out_data, out_size, out_is_keyframe);
}
