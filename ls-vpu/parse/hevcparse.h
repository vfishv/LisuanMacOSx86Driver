/*
 * ls-vpu/parse/hevcparse.h — ITU-T H.265 / HEVC bitstream parser for VA-API / VideoToolbox
 *
 * Parses Annex-B / length-prefixed NAL units, VPS, SPS (including st_ref_pic_set &
 * scaling_list_data), PPS (including tiles & scaling_list_data), slice segment headers,
 * and Picture Order Count (ITU-T H.265 7.3 / 7.4 / 8.3.1).
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    HEVC_NAL_TRAIL_N    = 0,
    HEVC_NAL_TRAIL_R    = 1,
    HEVC_NAL_TSA_N      = 2,
    HEVC_NAL_TSA_R      = 3,
    HEVC_NAL_STSA_N     = 4,
    HEVC_NAL_STSA_R     = 5,
    HEVC_NAL_RADL_N     = 6,
    HEVC_NAL_RADL_R     = 7,
    HEVC_NAL_RASL_N     = 8,
    HEVC_NAL_RASL_R     = 9,
    HEVC_NAL_BLA_W_LP   = 16,
    HEVC_NAL_BLA_W_RADL = 17,
    HEVC_NAL_BLA_N_LP   = 18,
    HEVC_NAL_IDR_W_RADL = 19,
    HEVC_NAL_IDR_N_LP   = 20,
    HEVC_NAL_CRA_NUT    = 21,
    HEVC_NAL_VPS        = 32,
    HEVC_NAL_SPS        = 33,
    HEVC_NAL_PPS        = 34,
    HEVC_NAL_AUD        = 35,
    HEVC_NAL_EOS        = 36,
    HEVC_NAL_EOB        = 37,
    HEVC_NAL_FD         = 38,
    HEVC_NAL_SEI_PREFIX = 39,
    HEVC_NAL_SEI_SUFFIX = 40,
};

enum {
    HEVC_SLICE_B = 0,
    HEVC_SLICE_P = 1,
    HEVC_SLICE_I = 2,
};

typedef struct {
    int num_negative_pics;
    int num_positive_pics;
    int delta_poc[16];
    uint8_t used[16];
} HevcStRps;

typedef struct {
    bool valid;
    uint8_t sl4x4[6][16];
    uint8_t sl8x8[6][64];
    uint8_t sl16x16[6][64];
    uint8_t sl32x32[2][64];
    uint8_t sl_dc16x16[6];
    uint8_t sl_dc32x32[2];
} HevcScalingList;

typedef struct {
    bool valid;
    int vps_id;
    int max_sub_layers_minus1;
} HevcVps;

typedef struct {
    bool valid;
    int sps_id;
    int vps_id;
    int max_sub_layers_minus1;
    int profile_idc;
    int level_idc;
    int chroma_format_idc;
    int separate_colour_plane_flag;
    int pic_width_in_luma_samples;
    int pic_height_in_luma_samples;
    int conformance_window_flag;
    int conf_win_left, conf_win_right, conf_win_top, conf_win_bottom;
    int width, height;
    int crop_x0, crop_y0;
    int bit_depth_luma_minus8;
    int bit_depth_chroma_minus8;
    int log2_max_pic_order_cnt_lsb_minus4;
    int max_dec_pic_buffering_minus1;
    int max_num_reorder_pics;
    int log2_min_luma_coding_block_size_minus3;
    int log2_diff_max_min_luma_coding_block_size;
    int log2_min_luma_transform_block_size_minus2;
    int log2_diff_max_min_luma_transform_block_size;
    int max_transform_hierarchy_depth_inter;
    int max_transform_hierarchy_depth_intra;
    int scaling_list_enabled_flag;
    int scaling_list_data_present_flag;
    HevcScalingList scaling_list;
    int amp_enabled_flag;
    int sample_adaptive_offset_enabled_flag;
    int pcm_enabled_flag;
    int pcm_sample_bit_depth_luma_minus1;
    int pcm_sample_bit_depth_chroma_minus1;
    int log2_min_pcm_luma_coding_block_size_minus3;
    int log2_diff_max_min_pcm_luma_coding_block_size;
    int pcm_loop_filter_disabled_flag;
    int num_short_term_ref_pic_sets;
    HevcStRps st_rps[65];
    int long_term_ref_pics_present_flag;
    int num_long_term_ref_pics_sps;
    int lt_ref_pic_poc_lsb_sps[32];
    uint8_t used_by_curr_pic_lt_sps_flag[32];
    int sps_temporal_mvp_enabled_flag;
    int strong_intra_smoothing_enabled_flag;
    int vui_present;
    int video_full_range_flag;
} HevcSps;

typedef struct {
    bool valid;
    int pps_id;
    int sps_id;
    int dependent_slice_segments_enabled_flag;
    int output_flag_present_flag;
    int num_extra_slice_header_bits;
    int sign_data_hiding_enabled_flag;
    int cabac_init_present_flag;
    int num_ref_idx_l0_default_active_minus1;
    int num_ref_idx_l1_default_active_minus1;
    int init_qp_minus26;
    int constrained_intra_pred_flag;
    int transform_skip_enabled_flag;
    int cu_qp_delta_enabled_flag;
    int diff_cu_qp_delta_depth;
    int pps_cb_qp_offset;
    int pps_cr_qp_offset;
    int pps_slice_chroma_qp_offsets_present_flag;
    int weighted_pred_flag;
    int weighted_bipred_flag;
    int transquant_bypass_enabled_flag;
    int tiles_enabled_flag;
    int entropy_coding_sync_enabled_flag;
    int num_tile_columns_minus1;
    int num_tile_rows_minus1;
    int uniform_spacing_flag;
    uint16_t column_width_minus1[19];
    uint16_t row_height_minus1[21];
    int loop_filter_across_tiles_enabled_flag;
    int pps_loop_filter_across_slices_enabled_flag;
    int deblocking_filter_control_present_flag;
    int deblocking_filter_override_enabled_flag;
    int pps_deblocking_filter_disabled_flag;
    int pps_beta_offset_div2;
    int pps_tc_offset_div2;
    int pps_scaling_list_data_present_flag;
    HevcScalingList scaling_list;
    int lists_modification_present_flag;
    int log2_parallel_merge_level_minus2;
    int slice_segment_header_extension_present_flag;
} HevcPps;

typedef struct {
    int nal_unit_type;
    int nuh_layer_id;
    int nuh_temporal_id_plus1;
    int first_slice_segment_in_pic_flag;
    int no_output_of_prior_pics_flag;
    int pps_id;
    int dependent_slice_segment_flag;
    int slice_segment_address;
    int slice_type;
    int pic_output_flag;
    int colour_plane_id;
    int slice_pic_order_cnt_lsb;
    int short_term_ref_pic_set_sps_flag;
    int short_term_ref_pic_set_idx;
    HevcStRps st_rps;
    int num_long_term_sps;
    int num_long_term_pics;
    int lt_poc_lsb[16];
    uint8_t lt_used[16];
    uint8_t lt_delta_poc_msb_present[16];
    int lt_delta_poc_msb_cycle[16];
    int slice_temporal_mvp_enabled_flag;
    int slice_sao_luma_flag;
    int slice_sao_chroma_flag;
    int num_ref_idx_l0_active_minus1;
    int num_ref_idx_l1_active_minus1;
    int ref_pic_list_modification_flag_l0;
    int ref_pic_list_modification_flag_l1;
    uint8_t list_entry_l0[16];
    uint8_t list_entry_l1[16];
    int mvd_l1_zero_flag;
    int cabac_init_flag;
    int collocated_from_l0_flag;
    int collocated_ref_idx;
    int luma_log2_weight_denom;
    int delta_chroma_log2_weight_denom;
    int8_t delta_luma_weight_l0[15];
    int8_t luma_offset_l0[15];
    int8_t delta_chroma_weight_l0[15][2];
    int8_t chroma_offset_l0[15][2];
    int8_t delta_luma_weight_l1[15];
    int8_t luma_offset_l1[15];
    int8_t delta_chroma_weight_l1[15][2];
    int8_t chroma_offset_l1[15][2];
    int five_minus_max_num_merge_cand;
    int slice_qp_delta;
    int slice_cb_qp_offset;
    int slice_cr_qp_offset;
    int slice_deblocking_filter_disabled_flag;
    int slice_beta_offset_div2;
    int slice_tc_offset_div2;
    int slice_loop_filter_across_slices_enabled_flag;
    int slice_data_byte_offset; /* byte offset from start of NAL unit (including 2-byte NAL hdr) */
    int num_st_rps_bits;
    int num_lt_rps_bits;
} HevcSlice;

typedef struct {
    HevcVps vps[16];
    HevcSps sps[16];
    HevcPps pps[64];
} HevcParams;

typedef struct {
    int prev_tid0_poc;
    bool initialized;
} HevcPocState;

bool hevc_is_vcl(int nal_type);
bool hevc_is_irap(int nal_type);
bool hevc_is_idr(int nal_type);
bool hevc_is_bla(int nal_type);

bool hevc_next_annexb(const uint8_t *buf, size_t size, size_t *pos, const uint8_t **nal, size_t *len);
bool hevc_next_lenpfx(const uint8_t *buf, size_t size, int n, size_t *pos, const uint8_t **nal, size_t *len);

int hevc_parse_vps(HevcParams *p, const uint8_t *nal, size_t len);
int hevc_parse_sps(HevcParams *p, const uint8_t *nal, size_t len);
int hevc_parse_pps(HevcParams *p, const uint8_t *nal, size_t len);
int hevc_parse_slice_header(const HevcParams *p, const uint8_t *nal, size_t len, HevcSlice *out);

int hevc_poc(HevcPocState *st, const HevcSps *sps, const HevcSlice *sh);
void hevc_default_scaling_list(HevcScalingList *sl);
