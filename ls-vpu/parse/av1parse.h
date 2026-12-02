/*
 * ls-vpu/parse/av1parse.h — AV1 OBU / Sequence Header / Frame Header / Tile Group parser
 *
 * Implements ITU/AOM AV1 bitstream parsing for VA-API VADecPictureParameterBufferAV1
 * and VASliceParameterBufferAV1 (Profile 0, 8-bit & 10-bit).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    AV1_OBU_SEQUENCE_HEADER        = 1,
    AV1_OBU_TEMPORAL_DELIMITER     = 2,
    AV1_OBU_FRAME_HEADER           = 3,
    AV1_OBU_TILE_GROUP             = 4,
    AV1_OBU_METADATA               = 5,
    AV1_OBU_FRAME                  = 6,
    AV1_OBU_REDUNDANT_FRAME_HEADER = 7,
    AV1_OBU_PADDING                = 15,
};

enum {
    AV1_KEY_FRAME        = 0,
    AV1_INTER_FRAME      = 1,
    AV1_INTRA_ONLY_FRAME = 2,
    AV1_SWITCH_FRAME     = 3,
};

enum {
    AV1_GM_IDENTITY    = 0,
    AV1_GM_TRANSLATION = 1,
    AV1_GM_ROTZOOM     = 2,
    AV1_GM_AFFINE      = 3,
};

typedef struct {
    bool valid;
    uint8_t seq_profile;
    uint8_t still_picture;
    uint8_t reduced_still_picture_header;
    uint8_t frame_width_bits_minus_1;
    uint8_t frame_height_bits_minus_1;
    uint32_t max_frame_width_minus_1;
    uint32_t max_frame_height_minus_1;
    uint8_t frame_id_numbers_present_flag;
    uint8_t delta_frame_id_length_minus_2;
    uint8_t additional_frame_id_length_minus_1;
    uint8_t use_128x128_superblock;
    uint8_t enable_filter_intra;
    uint8_t enable_intra_edge_filter;
    uint8_t enable_interintra_compound;
    uint8_t enable_masked_compound;
    uint8_t enable_warped_motion;
    uint8_t enable_dual_filter;
    uint8_t enable_order_hint;
    uint8_t enable_jnt_comp;
    uint8_t enable_ref_frame_mvs;
    uint8_t seq_force_screen_content_tools;
    uint8_t seq_force_integer_mv;
    uint8_t order_hint_bits_minus_1;
    uint8_t enable_superres;
    uint8_t enable_cdef;
    uint8_t enable_restoration;
    uint8_t bit_depth;        /* 8, 10, or 12 */
    uint8_t mono_chrome;
    uint8_t color_primaries;
    uint8_t transfer_characteristics;
    uint8_t matrix_coefficients;
    uint8_t color_range;
    uint8_t subsampling_x;
    uint8_t subsampling_y;
    uint8_t chroma_sample_position;
    uint8_t separate_uv_delta_q;
    uint8_t film_grain_params_present;
} Av1SeqHeader;

typedef struct {
    uint8_t enabled;
    uint8_t update_map;
    uint8_t temporal_update;
    uint8_t update_data;
    int16_t feature_data[8][8];
    uint8_t feature_mask[8];
} Av1SegParams;

typedef struct {
    uint8_t apply_grain;
    uint16_t grain_seed;
    uint8_t update_grain;
    uint8_t film_grain_params_ref_idx;
    uint8_t num_y_points;
    uint8_t point_y_value[14];
    uint8_t point_y_scaling[14];
    uint8_t chroma_scaling_from_luma;
    uint8_t num_cb_points;
    uint8_t point_cb_value[10];
    uint8_t point_cb_scaling[10];
    uint8_t num_cr_points;
    uint8_t point_cr_value[10];
    uint8_t point_cr_scaling[10];
    uint8_t grain_scaling_minus_8;
    uint8_t ar_coeff_lag;
    int8_t  ar_coeffs_y[24];
    int8_t  ar_coeffs_cb[25];
    int8_t  ar_coeffs_cr[25];
    uint8_t ar_coeff_shift_minus_6;
    uint8_t grain_scale_shift;
    uint8_t cb_mult, cb_luma_mult;
    uint16_t cb_offset;
    uint8_t cr_mult, cr_luma_mult;
    uint16_t cr_offset;
    uint8_t overlap_flag;
    uint8_t clip_to_restricted_range;
} Av1FilmGrain;

typedef struct {
    uint8_t wmtype;
    int32_t wmmat[8];
    uint8_t invalid;
} Av1GlobalMotion;

typedef struct {
    uint32_t data_offset; /* byte offset into the tile group/frame buffer */
    uint32_t data_size;
    uint16_t tile_row;
    uint16_t tile_col;
} Av1TileDesc;

typedef struct {
    bool valid;
    uint8_t show_existing_frame;
    uint8_t frame_to_show_map_idx;
    uint8_t frame_type;
    uint8_t show_frame;
    uint8_t showable_frame;
    uint8_t error_resilient_mode;
    uint8_t disable_cdf_update;
    uint8_t allow_screen_content_tools;
    uint8_t force_integer_mv;
    uint32_t current_frame_id;
    uint8_t order_hint;
    uint8_t primary_ref_frame;
    uint8_t refresh_frame_flags;

    uint32_t frame_width;
    uint32_t frame_height;
    uint32_t upscaled_width;
    uint32_t render_width;
    uint32_t render_height;
    uint8_t use_superres;
    uint8_t superres_denom;

    uint8_t ref_frame_idx[7];
    uint8_t allow_high_precision_mv;
    uint8_t interp_filter;
    uint8_t is_motion_mode_switchable;
    uint8_t use_ref_frame_mvs;
    uint8_t disable_frame_end_update_cdf;
    uint8_t allow_intrabc;

    /* Tiles */
    uint8_t uniform_tile_spacing_flag;
    uint8_t tile_cols;
    uint8_t tile_rows;
    uint8_t tile_cols_log2;
    uint8_t tile_rows_log2;
    uint16_t width_in_sbs_minus_1[64];
    uint16_t height_in_sbs_minus_1[64];
    uint16_t context_update_tile_id;
    uint8_t tile_size_bytes;

    /* Quantization */
    uint8_t base_q_idx;
    int8_t  y_dc_delta_q;
    int8_t  u_dc_delta_q, u_ac_delta_q;
    int8_t  v_dc_delta_q, v_ac_delta_q;
    uint8_t using_qmatrix;
    uint8_t qm_y, qm_u, qm_v;
    uint8_t coded_lossless;

    /* Segmentation */
    Av1SegParams seg;

    /* Delta Q / LF */
    uint8_t delta_q_present;
    uint8_t delta_q_res;
    uint8_t delta_lf_present;
    uint8_t delta_lf_res;
    uint8_t delta_lf_multi;

    /* Loop filter */
    uint8_t lf_level[2];
    uint8_t lf_level_u, lf_level_v;
    uint8_t lf_sharpness;
    uint8_t lf_delta_enabled;
    uint8_t lf_delta_update;
    int8_t  ref_deltas[8];
    int8_t  mode_deltas[2];

    /* CDEF */
    uint8_t cdef_damping_minus_3;
    uint8_t cdef_bits;
    uint8_t cdef_y_pri[8], cdef_y_sec[8];
    uint8_t cdef_uv_pri[8], cdef_uv_sec[8];

    /* Loop restoration */
    uint8_t lr_type[3];
    uint8_t lr_unit_shift;
    uint8_t lr_uv_shift;

    /* Mode / TX / Warp */
    uint8_t tx_mode;
    uint8_t reference_select;
    uint8_t skip_mode_present;
    uint8_t allow_warped_motion;
    uint8_t reduced_tx_set;

    Av1GlobalMotion gm[7];
    Av1FilmGrain fg;
} Av1FrameHeader;

/* Per-reference-slot state needed for primary_ref_frame inheritance & frame_refs_short_signaling */
typedef struct {
    bool valid;
    uint8_t order_hint;
    uint32_t frame_width;
    uint32_t frame_height;
    uint32_t upscaled_width;
    uint32_t render_width;
    uint32_t render_height;
    Av1SegParams seg;
    int8_t ref_deltas[8];
    int8_t mode_deltas[2];
    Av1GlobalMotion gm[7];
    Av1FilmGrain fg;
} Av1RefSlotState;

typedef struct {
    Av1SeqHeader seq;
    Av1RefSlotState refs[8];
    bool seen_frame_header;
    Av1FrameHeader cur_fh;
} Av1ParserState;

/* Iterate next OBU in a byte buffer. Returns false at end. */
bool av1_next_obu(const uint8_t *buf, size_t size, size_t *pos,
                  uint8_t *obu_type, const uint8_t **payload, size_t *payload_len);

/* Parse Sequence Header OBU payload. */
int av1_parse_seq_header(Av1SeqHeader *seq, const uint8_t *payload, size_t len);

/* Parse Frame Header OBU (or header portion of OBU_FRAME).
 * On OBU_FRAME, *header_bytes_out receives byte offset where tile_group starts. */
int av1_parse_frame_header(Av1ParserState *ps, const uint8_t *payload, size_t len,
                           Av1FrameHeader *fh, size_t *header_bytes_out);

/* Parse Tile Group OBU (or tile group tail of OBU_FRAME) into tiles[].
 * base_offset is added to each tile's data_offset. Returns number of tiles parsed, or -1. */
int av1_parse_tile_group(const Av1FrameHeader *fh, const uint8_t *payload, size_t len,
                         uint32_t base_offset, Av1TileDesc *tiles, int max_tiles);

/* Update ps->refs[0..7] according to fh->refresh_frame_flags after decoding a frame. */
void av1_update_ref_slots(Av1ParserState *ps, const Av1FrameHeader *fh);
