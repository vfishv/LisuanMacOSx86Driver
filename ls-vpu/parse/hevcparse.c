/*
 * ls-vpu/parse/hevcparse.c — ITU-T H.265 / HEVC bitstream parser
 */
#include "hevcparse.h"
#include <stdlib.h>
#include <string.h>

bool hevc_is_vcl(int t)  { return t >= 0 && t <= 31; }
bool hevc_is_irap(int t) { return t >= 16 && t <= 23; }
bool hevc_is_idr(int t)  { return t == HEVC_NAL_IDR_W_RADL || t == HEVC_NAL_IDR_N_LP; }
bool hevc_is_bla(int t)  { return t >= HEVC_NAL_BLA_W_LP && t <= HEVC_NAL_BLA_N_LP; }

bool hevc_next_annexb(const uint8_t *buf, size_t size, size_t *pos, const uint8_t **nal, size_t *len) {
    size_t i = *pos;
    while (i + 3 <= size) {
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (buf[i + 2] == 1) { i += 3; break; }
            if (i + 4 <= size && buf[i + 2] == 0 && buf[i + 3] == 1) { i += 4; break; }
        }
        i++;
    }
    if (i >= size) { *pos = size; return false; }
    size_t start = i;
    while (i + 3 <= size) {
        if (buf[i] == 0 && buf[i + 1] == 0 &&
            (buf[i + 2] == 1 || (i + 4 <= size && buf[i + 2] == 0 && buf[i + 3] == 1))) {
            break;
        }
        i++;
    }
    if (i + 3 > size) i = size;
    while (i > start && buf[i - 1] == 0) i--;
    *nal = buf + start;
    *len = i - start;
    *pos = i;
    return *len >= 2;
}

bool hevc_next_lenpfx(const uint8_t *buf, size_t size, int n, size_t *pos, const uint8_t **nal, size_t *len) {
    if (n < 1 || n > 4 || *pos + (size_t)n > size) return false;
    uint32_t l = 0;
    for (int i = 0; i < n; i++) l = (l << 8) | buf[*pos + (size_t)i];
    *pos += (size_t)n;
    if (l == 0 || *pos + l > size) { *pos = size; return false; }
    *nal = buf + *pos;
    *len = l;
    *pos += l;
    return *len >= 2;
}

/* ---- RBSP bitreader with emulation prevention tracking ---- */
typedef struct {
    uint8_t *buf;
    size_t *raw_off; /* maps rbsp byte index -> original NAL byte offset (optional) */
    size_t nbytes;
    size_t bitpos;
    bool err;
} HevcBr;

static bool br_init(HevcBr *br, const uint8_t *nal, size_t len, bool track_raw) {
    memset(br, 0, sizeof *br);
    if (len <= 2) { br->err = true; return false; }
    size_t cap = len - 2;
    br->buf = malloc(cap);
    if (!br->buf) { br->err = true; return false; }
    if (track_raw) {
        br->raw_off = malloc((cap + 1) * sizeof(size_t));
        if (!br->raw_off) { free(br->buf); br->buf = NULL; br->err = true; return false; }
    }
    size_t out = 0;
    int zeros = 0;
    for (size_t i = 2; i < len; i++) {
        uint8_t b = nal[i];
        if (zeros == 2 && b == 3) {
            zeros = 0;
            continue;
        }
        if (track_raw) br->raw_off[out] = i;
        br->buf[out++] = b;
        zeros = (b == 0) ? (zeros + 1) : 0;
    }
    if (track_raw) br->raw_off[out] = len;
    br->nbytes = out;
    return true;
}

static void br_free(HevcBr *br) {
    free(br->buf);
    free(br->raw_off);
    br->buf = NULL;
    br->raw_off = NULL;
}

static uint32_t br_u(HevcBr *br, int n) {
    if (n <= 0) return 0;
    if (br->bitpos + (size_t)n > br->nbytes * 8) { br->err = true; return 0; }
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t bp = br->bitpos++;
        v = (v << 1) | ((br->buf[bp >> 3] >> (7 - (bp & 7))) & 1u);
    }
    return v;
}

static void br_skip(HevcBr *br, int n) {
    if (n <= 0) return;
    if (br->bitpos + (size_t)n > br->nbytes * 8) { br->err = true; br->bitpos = br->nbytes * 8; return; }
    br->bitpos += (size_t)n;
}

static uint32_t br_ue(HevcBr *br) {
    int z = 0;
    while (!br->err && br_u(br, 1) == 0) {
        z++;
        if (z > 31) { br->err = true; return 0; }
    }
    if (z == 0) return 0;
    return ((1u << z) - 1u) + br_u(br, z);
}

static int32_t br_se(HevcBr *br) {
    uint32_t v = br_ue(br);
    return (v & 1u) ? (int32_t)((v + 1u) >> 1) : -(int32_t)(v >> 1);
}

static int ceil_log2(int v) {
    int r = 0;
    v--;
    while (v > 0) { r++; v >>= 1; }
    return r;
}

/* ---- Default HEVC scaling lists (ITU-T H.265 Table 7-5 / 7-6, raster/diag order) ---- */
static const uint8_t k_default_8x8_intra[64] = {
    16,16,16,16,17,18,21,24, 16,16,16,16,17,19,22,25,
    16,16,17,18,20,22,25,29, 16,16,18,21,24,27,31,36,
    17,17,20,24,30,35,41,47, 18,19,22,27,35,44,54,65,
    21,22,25,31,41,54,70,88, 24,25,29,36,47,65,88,115
};
static const uint8_t k_default_8x8_inter[64] = {
    16,16,16,16,17,18,20,24, 16,16,16,17,18,20,24,25,
    16,16,17,18,20,24,25,28, 16,17,18,20,24,25,28,33,
    17,18,20,24,25,28,33,41, 18,20,24,25,28,33,41,54,
    20,24,25,28,33,41,54,71, 24,25,28,33,41,54,71,91
};

/* Up-right diagonal scan order for 4x4 and 8x8 -> raster index */
static const uint8_t k_diag4x4[16] = {
    0, 4, 1, 8, 5, 2, 12, 9, 6, 3, 13, 10, 7, 14, 11, 15
};
static const uint8_t k_diag8x8[64] = {
     0,  8,  1, 16,  9,  2, 24, 17, 10,  3, 32, 25, 18, 11,  4, 40,
    33, 26, 19, 12,  5, 48, 41, 34, 27, 20, 13,  6, 56, 49, 42, 35,
    28, 21, 14,  7, 57, 50, 43, 36, 29, 22, 15, 58, 51, 44, 37, 30,
    23, 59, 52, 45, 38, 31, 60, 53, 46, 39, 61, 54, 47, 62, 55, 63
};

void hevc_default_scaling_list(HevcScalingList *sl) {
    memset(sl, 0, sizeof *sl);
    sl->valid = true;
    memset(sl->sl4x4, 16, sizeof sl->sl4x4);
    for (int i = 0; i < 6; i++) {
        const uint8_t *src = (i < 3) ? k_default_8x8_intra : k_default_8x8_inter;
        memcpy(sl->sl8x8[i], src, 64);
        memcpy(sl->sl16x16[i], src, 64);
        sl->sl_dc16x16[i] = 16;
    }
    memcpy(sl->sl32x32[0], k_default_8x8_intra, 64);
    memcpy(sl->sl32x32[1], k_default_8x8_inter, 64);
    sl->sl_dc32x32[0] = 16;
    sl->sl_dc32x32[1] = 16;
}

static void parse_scaling_list_data(HevcBr *br, HevcScalingList *sl) {
    hevc_default_scaling_list(sl);
    for (int size_id = 0; size_id < 4; size_id++) {
        int n_mat = (size_id == 3) ? 2 : 6;
        for (int mat_id = 0; mat_id < n_mat; mat_id++) {
            int pred_mode = (int)br_u(br, 1);
            if (!pred_mode) {
                int delta = (int)br_ue(br);
                if (delta > 0) {
                    int ref_id = mat_id - delta;
                    if (ref_id >= 0) {
                        if (size_id == 0) memcpy(sl->sl4x4[mat_id], sl->sl4x4[ref_id], 16);
                        else if (size_id == 1) memcpy(sl->sl8x8[mat_id], sl->sl8x8[ref_id], 64);
                        else if (size_id == 2) { memcpy(sl->sl16x16[mat_id], sl->sl16x16[ref_id], 64); sl->sl_dc16x16[mat_id] = sl->sl_dc16x16[ref_id]; }
                        else { memcpy(sl->sl32x32[mat_id], sl->sl32x32[ref_id], 64); sl->sl_dc32x32[mat_id] = sl->sl_dc32x32[ref_id]; }
                    }
                }
            } else {
                int next_coef = 8;
                int coef_num = (size_id == 0) ? 16 : 64;
                if (size_id > 1) {
                    int dc = (int)br_se(br) + 8;
                    next_coef = dc;
                    if (size_id == 2) sl->sl_dc16x16[mat_id] = (uint8_t)dc;
                    else sl->sl_dc32x32[mat_id] = (uint8_t)dc;
                }
                for (int i = 0; i < coef_num; i++) {
                    int delta = (int)br_se(br);
                    next_coef = (next_coef + delta + 256) & 255;
                    if (size_id == 0) sl->sl4x4[mat_id][k_diag4x4[i]] = (uint8_t)next_coef;
                    else if (size_id == 1) sl->sl8x8[mat_id][k_diag8x8[i]] = (uint8_t)next_coef;
                    else if (size_id == 2) sl->sl16x16[mat_id][k_diag8x8[i]] = (uint8_t)next_coef;
                    else sl->sl32x32[mat_id][k_diag8x8[i]] = (uint8_t)next_coef;
                }
            }
        }
    }
}

static void parse_ptl(HevcBr *br, int max_sub_layers_minus1, int *profile_idc, int *level_idc) {
    br_skip(br, 2); /* general_profile_space */
    br_skip(br, 1); /* general_tier_flag */
    int prof = (int)br_u(br, 5);
    if (profile_idc) *profile_idc = prof;
    br_skip(br, 32); /* general_profile_compatibility_flag */
    br_skip(br, 48); /* constraint_indicator_flags + reserved */
    int lvl = (int)br_u(br, 8);
    if (level_idc) *level_idc = lvl;

    uint8_t sub_prof[8] = {0}, sub_lvl[8] = {0};
    for (int i = 0; i < max_sub_layers_minus1; i++) {
        sub_prof[i] = (uint8_t)br_u(br, 1);
        sub_lvl[i]  = (uint8_t)br_u(br, 1);
    }
    if (max_sub_layers_minus1 > 0) {
        for (int i = max_sub_layers_minus1; i < 8; i++) br_skip(br, 2);
    }
    for (int i = 0; i < max_sub_layers_minus1; i++) {
        if (sub_prof[i]) br_skip(br, 88);
        if (sub_lvl[i])  br_skip(br, 8);
    }
}

static int parse_st_rps(HevcBr *br, HevcStRps *rps_arr, int idx, int num_sps_rps, HevcStRps *out) {
    memset(out, 0, sizeof *out);
    int inter_pred = (idx != 0) ? (int)br_u(br, 1) : 0;
    if (inter_pred) {
        int delta_idx_minus1 = (idx == num_sps_rps) ? (int)br_ue(br) : 0;
        int ref_idx = idx - (delta_idx_minus1 + 1);
        if (ref_idx < 0 || ref_idx >= idx) return -1;
        const HevcStRps *ref = &rps_arr[ref_idx];
        int delta_rps_sign = (int)br_u(br, 1);
        int abs_delta_rps_minus1 = (int)br_ue(br);
        int delta_rps = (1 - 2 * delta_rps_sign) * (abs_delta_rps_minus1 + 1);

        int ref_total = ref->num_negative_pics + ref->num_positive_pics;
        uint8_t used_by_curr[17] = {0};
        uint8_t use_delta[17] = {0};
        for (int j = 0; j <= ref_total; j++) {
            used_by_curr[j] = (uint8_t)br_u(br, 1);
            use_delta[j] = used_by_curr[j] ? 1 : (uint8_t)br_u(br, 1);
        }

        int i = 0;
        for (int j = ref->num_positive_pics - 1; j >= 0; j--) {
            int rj = ref->num_negative_pics + j;
            int dp = ref->delta_poc[rj] + delta_rps;
            if (dp < 0 && use_delta[rj] && i < 16) {
                out->delta_poc[i] = dp;
                out->used[i] = used_by_curr[rj];
                i++;
            }
        }
        if (delta_rps < 0 && use_delta[ref_total] && i < 16) {
            out->delta_poc[i] = delta_rps;
            out->used[i] = used_by_curr[ref_total];
            i++;
        }
        for (int j = 0; j < ref->num_negative_pics; j++) {
            int dp = ref->delta_poc[j] + delta_rps;
            if (dp < 0 && use_delta[j] && i < 16) {
                out->delta_poc[i] = dp;
                out->used[i] = used_by_curr[j];
                i++;
            }
        }
        out->num_negative_pics = i;

        int k = i;
        for (int j = ref->num_negative_pics - 1; j >= 0; j--) {
            int dp = ref->delta_poc[j] + delta_rps;
            if (dp > 0 && use_delta[j] && k < 16) {
                out->delta_poc[k] = dp;
                out->used[k] = used_by_curr[j];
                k++;
            }
        }
        if (delta_rps > 0 && use_delta[ref_total] && k < 16) {
            out->delta_poc[k] = delta_rps;
            out->used[k] = used_by_curr[ref_total];
            k++;
        }
        for (int j = 0; j < ref->num_positive_pics; j++) {
            int rj = ref->num_negative_pics + j;
            int dp = ref->delta_poc[rj] + delta_rps;
            if (dp > 0 && use_delta[rj] && k < 16) {
                out->delta_poc[k] = dp;
                out->used[k] = used_by_curr[rj];
                k++;
            }
        }
        out->num_positive_pics = k - i;
    } else {
        int n_neg = (int)br_ue(br);
        int n_pos = (int)br_ue(br);
        if (n_neg + n_pos > 16) return -1;
        out->num_negative_pics = n_neg;
        out->num_positive_pics = n_pos;
        int prev = 0;
        for (int i = 0; i < n_neg; i++) {
            prev -= (int)br_ue(br) + 1;
            out->delta_poc[i] = prev;
            out->used[i] = (uint8_t)br_u(br, 1);
        }
        prev = 0;
        for (int i = 0; i < n_pos; i++) {
            prev += (int)br_ue(br) + 1;
            out->delta_poc[n_neg + i] = prev;
            out->used[n_neg + i] = (uint8_t)br_u(br, 1);
        }
    }
    return br->err ? -1 : 0;
}

int hevc_parse_vps(HevcParams *p, const uint8_t *nal, size_t len) {
    HevcBr br;
    if (!br_init(&br, nal, len, false)) return -1;
    int vps_id = (int)br_u(&br, 4);
    br_skip(&br, 2 + 6);
    int max_sub = (int)br_u(&br, 3);
    br_free(&br);
    if (br.err || vps_id < 0 || vps_id >= 16) return -1;
    p->vps[vps_id].valid = true;
    p->vps[vps_id].vps_id = vps_id;
    p->vps[vps_id].max_sub_layers_minus1 = max_sub;
    return 0;
}

int hevc_parse_sps(HevcParams *p, const uint8_t *nal, size_t len) {
    HevcBr br;
    if (!br_init(&br, nal, len, false)) return -1;

    HevcSps s;
    memset(&s, 0, sizeof s);
    s.vps_id = (int)br_u(&br, 4);
    s.max_sub_layers_minus1 = (int)br_u(&br, 3);
    br_skip(&br, 1); /* sps_temporal_id_nesting_flag */
    parse_ptl(&br, s.max_sub_layers_minus1, &s.profile_idc, &s.level_idc);

    s.sps_id = (int)br_ue(&br);
    if (s.sps_id < 0 || s.sps_id >= 16) { br_free(&br); return -1; }

    s.chroma_format_idc = (int)br_ue(&br);
    if (s.chroma_format_idc == 3) s.separate_colour_plane_flag = (int)br_u(&br, 1);

    s.pic_width_in_luma_samples  = (int)br_ue(&br);
    s.pic_height_in_luma_samples = (int)br_ue(&br);

    s.conformance_window_flag = (int)br_u(&br, 1);
    if (s.conformance_window_flag) {
        s.conf_win_left   = (int)br_ue(&br);
        s.conf_win_right  = (int)br_ue(&br);
        s.conf_win_top    = (int)br_ue(&br);
        s.conf_win_bottom = (int)br_ue(&br);
    }

    int sub_w = (s.chroma_format_idc == 1 || s.chroma_format_idc == 2) ? 2 : 1;
    int sub_h = (s.chroma_format_idc == 1) ? 2 : 1;
    s.crop_x0 = s.conf_win_left * sub_w;
    s.crop_y0 = s.conf_win_top * sub_h;
    s.width   = s.pic_width_in_luma_samples  - (s.conf_win_left + s.conf_win_right) * sub_w;
    s.height  = s.pic_height_in_luma_samples - (s.conf_win_top + s.conf_win_bottom) * sub_h;

    s.bit_depth_luma_minus8   = (int)br_ue(&br);
    s.bit_depth_chroma_minus8 = (int)br_ue(&br);
    s.log2_max_pic_order_cnt_lsb_minus4 = (int)br_ue(&br);

    int sub_order = (int)br_u(&br, 1);
    for (int i = sub_order ? 0 : s.max_sub_layers_minus1; i <= s.max_sub_layers_minus1; i++) {
        s.max_dec_pic_buffering_minus1 = (int)br_ue(&br);
        s.max_num_reorder_pics         = (int)br_ue(&br);
        (void)br_ue(&br); /* max_latency_increase_plus1 */
    }

    s.log2_min_luma_coding_block_size_minus3       = (int)br_ue(&br);
    s.log2_diff_max_min_luma_coding_block_size     = (int)br_ue(&br);
    s.log2_min_luma_transform_block_size_minus2    = (int)br_ue(&br);
    s.log2_diff_max_min_luma_transform_block_size  = (int)br_ue(&br);
    s.max_transform_hierarchy_depth_inter          = (int)br_ue(&br);
    s.max_transform_hierarchy_depth_intra          = (int)br_ue(&br);

    s.scaling_list_enabled_flag = (int)br_u(&br, 1);
    if (s.scaling_list_enabled_flag) {
        s.scaling_list_data_present_flag = (int)br_u(&br, 1);
        if (s.scaling_list_data_present_flag) parse_scaling_list_data(&br, &s.scaling_list);
        else hevc_default_scaling_list(&s.scaling_list);
    }

    s.amp_enabled_flag = (int)br_u(&br, 1);
    s.sample_adaptive_offset_enabled_flag = (int)br_u(&br, 1);

    s.pcm_enabled_flag = (int)br_u(&br, 1);
    if (s.pcm_enabled_flag) {
        s.pcm_sample_bit_depth_luma_minus1   = (int)br_u(&br, 4);
        s.pcm_sample_bit_depth_chroma_minus1 = (int)br_u(&br, 4);
        s.log2_min_pcm_luma_coding_block_size_minus3   = (int)br_ue(&br);
        s.log2_diff_max_min_pcm_luma_coding_block_size = (int)br_ue(&br);
        s.pcm_loop_filter_disabled_flag = (int)br_u(&br, 1);
    }

    s.num_short_term_ref_pic_sets = (int)br_ue(&br);
    if (s.num_short_term_ref_pic_sets > 64) { br_free(&br); return -1; }
    for (int i = 0; i < s.num_short_term_ref_pic_sets; i++) {
        if (parse_st_rps(&br, s.st_rps, i, s.num_short_term_ref_pic_sets, &s.st_rps[i]) != 0) {
            br_free(&br);
            return -1;
        }
    }

    s.long_term_ref_pics_present_flag = (int)br_u(&br, 1);
    if (s.long_term_ref_pics_present_flag) {
        s.num_long_term_ref_pics_sps = (int)br_ue(&br);
        int poc_bits = s.log2_max_pic_order_cnt_lsb_minus4 + 4;
        for (int i = 0; i < s.num_long_term_ref_pics_sps && i < 32; i++) {
            s.lt_ref_pic_poc_lsb_sps[i]       = (int)br_u(&br, poc_bits);
            s.used_by_curr_pic_lt_sps_flag[i] = (uint8_t)br_u(&br, 1);
        }
    }

    s.sps_temporal_mvp_enabled_flag     = (int)br_u(&br, 1);
    s.strong_intra_smoothing_enabled_flag = (int)br_u(&br, 1);

    s.vui_present = (int)br_u(&br, 1);
    if (s.vui_present && !br.err) {
        if (br_u(&br, 1)) { /* aspect_ratio_info_present_flag */
            if (br_u(&br, 8) == 255) br_skip(&br, 32);
        }
        if (br_u(&br, 1)) br_skip(&br, 1); /* overscan_info */
        if (br_u(&br, 1)) { /* video_signal_type_present_flag */
            br_skip(&br, 3); /* video_format */
            s.video_full_range_flag = (int)br_u(&br, 1);
        }
    }

    bool ok = !br.err;
    br_free(&br);
    if (!ok) return -1;

    s.valid = true;
    p->sps[s.sps_id] = s;
    return 0;
}

int hevc_parse_pps(HevcParams *p, const uint8_t *nal, size_t len) {
    HevcBr br;
    if (!br_init(&br, nal, len, false)) return -1;

    HevcPps q;
    memset(&q, 0, sizeof q);
    q.pps_id = (int)br_ue(&br);
    q.sps_id = (int)br_ue(&br);
    if (q.pps_id < 0 || q.pps_id >= 64 || q.sps_id < 0 || q.sps_id >= 16) {
        br_free(&br);
        return -1;
    }

    q.dependent_slice_segments_enabled_flag = (int)br_u(&br, 1);
    q.output_flag_present_flag              = (int)br_u(&br, 1);
    q.num_extra_slice_header_bits           = (int)br_u(&br, 3);
    q.sign_data_hiding_enabled_flag         = (int)br_u(&br, 1);
    q.cabac_init_present_flag               = (int)br_u(&br, 1);
    q.num_ref_idx_l0_default_active_minus1  = (int)br_ue(&br);
    q.num_ref_idx_l1_default_active_minus1  = (int)br_ue(&br);
    q.init_qp_minus26                       = (int)br_se(&br);
    q.constrained_intra_pred_flag           = (int)br_u(&br, 1);
    q.transform_skip_enabled_flag           = (int)br_u(&br, 1);

    q.cu_qp_delta_enabled_flag = (int)br_u(&br, 1);
    if (q.cu_qp_delta_enabled_flag) q.diff_cu_qp_delta_depth = (int)br_ue(&br);

    q.pps_cb_qp_offset = (int)br_se(&br);
    q.pps_cr_qp_offset = (int)br_se(&br);
    q.pps_slice_chroma_qp_offsets_present_flag = (int)br_u(&br, 1);
    q.weighted_pred_flag   = (int)br_u(&br, 1);
    q.weighted_bipred_flag = (int)br_u(&br, 1);
    q.transquant_bypass_enabled_flag = (int)br_u(&br, 1);
    q.tiles_enabled_flag             = (int)br_u(&br, 1);
    q.entropy_coding_sync_enabled_flag = (int)br_u(&br, 1);

    if (q.tiles_enabled_flag) {
        q.num_tile_columns_minus1 = (int)br_ue(&br);
        q.num_tile_rows_minus1    = (int)br_ue(&br);
        q.uniform_spacing_flag    = (int)br_u(&br, 1);
        if (!q.uniform_spacing_flag) {
            for (int i = 0; i < q.num_tile_columns_minus1 && i < 19; i++)
                q.column_width_minus1[i] = (uint16_t)br_ue(&br);
            for (int i = 0; i < q.num_tile_rows_minus1 && i < 21; i++)
                q.row_height_minus1[i] = (uint16_t)br_ue(&br);
        }
        q.loop_filter_across_tiles_enabled_flag = (int)br_u(&br, 1);
    } else {
        q.loop_filter_across_tiles_enabled_flag = 1;
    }

    q.pps_loop_filter_across_slices_enabled_flag = (int)br_u(&br, 1);
    q.deblocking_filter_control_present_flag     = (int)br_u(&br, 1);
    if (q.deblocking_filter_control_present_flag) {
        q.deblocking_filter_override_enabled_flag = (int)br_u(&br, 1);
        q.pps_deblocking_filter_disabled_flag     = (int)br_u(&br, 1);
        if (!q.pps_deblocking_filter_disabled_flag) {
            q.pps_beta_offset_div2 = (int)br_se(&br);
            q.pps_tc_offset_div2   = (int)br_se(&br);
        }
    }

    q.pps_scaling_list_data_present_flag = (int)br_u(&br, 1);
    if (q.pps_scaling_list_data_present_flag) {
        parse_scaling_list_data(&br, &q.scaling_list);
    }

    q.lists_modification_present_flag = (int)br_u(&br, 1);
    q.log2_parallel_merge_level_minus2 = (int)br_ue(&br);
    q.slice_segment_header_extension_present_flag = (int)br_u(&br, 1);

    bool ok = !br.err;
    br_free(&br);
    if (!ok) return -1;

    q.valid = true;
    p->pps[q.pps_id] = q;
    return 0;
}

static void parse_pred_weight_table(HevcBr *br, const HevcSps *sps, HevcSlice *sh) {
    sh->luma_log2_weight_denom = (int)br_ue(br);
    if (sps->chroma_format_idc != 0)
        sh->delta_chroma_log2_weight_denom = (int)br_se(br);

    int n_l0 = sh->num_ref_idx_l0_active_minus1 + 1;
    if (n_l0 > 15) n_l0 = 15;
    uint8_t luma_f0[15] = {0}, chroma_f0[15] = {0};
    for (int i = 0; i < n_l0; i++) luma_f0[i] = (uint8_t)br_u(br, 1);
    if (sps->chroma_format_idc != 0)
        for (int i = 0; i < n_l0; i++) chroma_f0[i] = (uint8_t)br_u(br, 1);
    for (int i = 0; i < n_l0; i++) {
        if (luma_f0[i]) {
            sh->delta_luma_weight_l0[i] = (int8_t)br_se(br);
            sh->luma_offset_l0[i]       = (int8_t)br_se(br);
        }
        if (chroma_f0[i]) {
            for (int j = 0; j < 2; j++) {
                sh->delta_chroma_weight_l0[i][j] = (int8_t)br_se(br);
                sh->chroma_offset_l0[i][j]       = (int8_t)br_se(br);
            }
        }
    }

    if (sh->slice_type == HEVC_SLICE_B) {
        int n_l1 = sh->num_ref_idx_l1_active_minus1 + 1;
        if (n_l1 > 15) n_l1 = 15;
        uint8_t luma_f1[15] = {0}, chroma_f1[15] = {0};
        for (int i = 0; i < n_l1; i++) luma_f1[i] = (uint8_t)br_u(br, 1);
        if (sps->chroma_format_idc != 0)
            for (int i = 0; i < n_l1; i++) chroma_f1[i] = (uint8_t)br_u(br, 1);
        for (int i = 0; i < n_l1; i++) {
            if (luma_f1[i]) {
                sh->delta_luma_weight_l1[i] = (int8_t)br_se(br);
                sh->luma_offset_l1[i]       = (int8_t)br_se(br);
            }
            if (chroma_f1[i]) {
                for (int j = 0; j < 2; j++) {
                    sh->delta_chroma_weight_l1[i][j] = (int8_t)br_se(br);
                    sh->chroma_offset_l1[i][j]       = (int8_t)br_se(br);
                }
            }
        }
    }
}

int hevc_parse_slice_header(const HevcParams *p, const uint8_t *nal, size_t len, HevcSlice *out) {
    if (!p || !nal || len < 3 || !out) return -1;
    memset(out, 0, sizeof *out);

    out->nal_unit_type = (nal[0] >> 1) & 0x3f;
    out->nuh_layer_id  = ((nal[0] & 1) << 5) | ((nal[1] >> 3) & 0x1f);
    out->nuh_temporal_id_plus1 = nal[1] & 7;

    HevcBr br;
    if (!br_init(&br, nal, len, true)) return -1;

    out->first_slice_segment_in_pic_flag = (int)br_u(&br, 1);
    if (hevc_is_irap(out->nal_unit_type)) {
        out->no_output_of_prior_pics_flag = (int)br_u(&br, 1);
    }
    out->pps_id = (int)br_ue(&br);
    if (out->pps_id < 0 || out->pps_id >= 64 || !p->pps[out->pps_id].valid) {
        br_free(&br);
        return -1;
    }
    const HevcPps *pps = &p->pps[out->pps_id];
    if (pps->sps_id < 0 || pps->sps_id >= 16 || !p->sps[pps->sps_id].valid) {
        br_free(&br);
        return -1;
    }
    const HevcSps *sps = &p->sps[pps->sps_id];

    int ctb_log2 = sps->log2_min_luma_coding_block_size_minus3 + 3 + sps->log2_diff_max_min_luma_coding_block_size;
    int ctb_size = 1 << ctb_log2;
    int pic_w_ctbs = (sps->pic_width_in_luma_samples  + ctb_size - 1) / ctb_size;
    int pic_h_ctbs = (sps->pic_height_in_luma_samples + ctb_size - 1) / ctb_size;
    int pic_ctbs   = pic_w_ctbs * pic_h_ctbs;

    if (!out->first_slice_segment_in_pic_flag) {
        if (pps->dependent_slice_segments_enabled_flag)
            out->dependent_slice_segment_flag = (int)br_u(&br, 1);
        int addr_bits = ceil_log2(pic_ctbs);
        if (addr_bits > 0) out->slice_segment_address = (int)br_u(&br, addr_bits);
    }

    if (!out->dependent_slice_segment_flag) {
        if (pps->num_extra_slice_header_bits > 0)
            br_skip(&br, pps->num_extra_slice_header_bits);
        out->slice_type = (int)br_ue(&br);
        out->pic_output_flag = pps->output_flag_present_flag ? (int)br_u(&br, 1) : 1;
        if (sps->separate_colour_plane_flag)
            out->colour_plane_id = (int)br_u(&br, 2);

        if (!hevc_is_idr(out->nal_unit_type)) {
            int poc_bits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
            out->slice_pic_order_cnt_lsb = (int)br_u(&br, poc_bits);

            out->short_term_ref_pic_set_sps_flag = (int)br_u(&br, 1);
            if (!out->short_term_ref_pic_set_sps_flag) {
                size_t st_start = br.bitpos;
                HevcStRps tmp_arr[65];
                memcpy(tmp_arr, sps->st_rps, (size_t)sps->num_short_term_ref_pic_sets * sizeof(HevcStRps));
                if (parse_st_rps(&br, tmp_arr, sps->num_short_term_ref_pic_sets,
                                 sps->num_short_term_ref_pic_sets, &out->st_rps) != 0) {
                    br_free(&br);
                    return -1;
                }
                out->num_st_rps_bits = (int)(br.bitpos - st_start);
            } else {
                int rps_idx = 0;
                if (sps->num_short_term_ref_pic_sets > 1)
                    rps_idx = (int)br_u(&br, ceil_log2(sps->num_short_term_ref_pic_sets));
                out->short_term_ref_pic_set_idx = rps_idx;
                if (rps_idx < sps->num_short_term_ref_pic_sets)
                    out->st_rps = sps->st_rps[rps_idx];
                out->num_st_rps_bits = 0;
            }

            size_t lt_start = br.bitpos;
            if (sps->long_term_ref_pics_present_flag) {
                if (sps->num_long_term_ref_pics_sps > 0)
                    out->num_long_term_sps = (int)br_ue(&br);
                out->num_long_term_pics = (int)br_ue(&br);
                int total_lt = out->num_long_term_sps + out->num_long_term_pics;
                for (int i = 0; i < total_lt && i < 16; i++) {
                    if (i < out->num_long_term_sps) {
                        int idx = (sps->num_long_term_ref_pics_sps > 1)
                            ? (int)br_u(&br, ceil_log2(sps->num_long_term_ref_pics_sps)) : 0;
                        out->lt_poc_lsb[i] = sps->lt_ref_pic_poc_lsb_sps[idx];
                        out->lt_used[i]    = sps->used_by_curr_pic_lt_sps_flag[idx];
                    } else {
                        out->lt_poc_lsb[i] = (int)br_u(&br, poc_bits);
                        out->lt_used[i]    = (uint8_t)br_u(&br, 1);
                    }
                    out->lt_delta_poc_msb_present[i] = (uint8_t)br_u(&br, 1);
                    if (out->lt_delta_poc_msb_present[i])
                        out->lt_delta_poc_msb_cycle[i] = (int)br_ue(&br);
                }
            }
            out->num_lt_rps_bits = (int)(br.bitpos - lt_start);

            if (sps->sps_temporal_mvp_enabled_flag)
                out->slice_temporal_mvp_enabled_flag = (int)br_u(&br, 1);
        }

        if (sps->sample_adaptive_offset_enabled_flag) {
            out->slice_sao_luma_flag = (int)br_u(&br, 1);
            if (sps->chroma_format_idc != 0)
                out->slice_sao_chroma_flag = (int)br_u(&br, 1);
        }

        out->num_ref_idx_l0_active_minus1 = pps->num_ref_idx_l0_default_active_minus1;
        out->num_ref_idx_l1_active_minus1 = pps->num_ref_idx_l1_default_active_minus1;
        out->collocated_from_l0_flag = 1;

        if (out->slice_type == HEVC_SLICE_P || out->slice_type == HEVC_SLICE_B) {
            int override_flag = (int)br_u(&br, 1);
            if (override_flag) {
                out->num_ref_idx_l0_active_minus1 = (int)br_ue(&br);
                if (out->slice_type == HEVC_SLICE_B)
                    out->num_ref_idx_l1_active_minus1 = (int)br_ue(&br);
            }

            /* Count NumPicTotalCurr for list modification bit width */
            int num_curr = 0;
            for (int i = 0; i < out->st_rps.num_negative_pics + out->st_rps.num_positive_pics; i++)
                if (out->st_rps.used[i]) num_curr++;
            for (int i = 0; i < out->num_long_term_sps + out->num_long_term_pics; i++)
                if (out->lt_used[i]) num_curr++;

            if (pps->lists_modification_present_flag && num_curr > 1) {
                int mbits = ceil_log2(num_curr);
                out->ref_pic_list_modification_flag_l0 = (int)br_u(&br, 1);
                if (out->ref_pic_list_modification_flag_l0) {
                    for (int i = 0; i <= out->num_ref_idx_l0_active_minus1 && i < 16; i++)
                        out->list_entry_l0[i] = (uint8_t)br_u(&br, mbits);
                }
                if (out->slice_type == HEVC_SLICE_B) {
                    out->ref_pic_list_modification_flag_l1 = (int)br_u(&br, 1);
                    if (out->ref_pic_list_modification_flag_l1) {
                        for (int i = 0; i <= out->num_ref_idx_l1_active_minus1 && i < 16; i++)
                            out->list_entry_l1[i] = (uint8_t)br_u(&br, mbits);
                    }
                }
            }

            if (out->slice_type == HEVC_SLICE_B)
                out->mvd_l1_zero_flag = (int)br_u(&br, 1);
            if (pps->cabac_init_present_flag)
                out->cabac_init_flag = (int)br_u(&br, 1);
            if (out->slice_temporal_mvp_enabled_flag) {
                if (out->slice_type == HEVC_SLICE_B)
                    out->collocated_from_l0_flag = (int)br_u(&br, 1);
                if ((out->collocated_from_l0_flag && out->num_ref_idx_l0_active_minus1 > 0) ||
                    (!out->collocated_from_l0_flag && out->num_ref_idx_l1_active_minus1 > 0)) {
                    out->collocated_ref_idx = (int)br_ue(&br);
                }
            }
            if ((pps->weighted_pred_flag && out->slice_type == HEVC_SLICE_P) ||
                (pps->weighted_bipred_flag && out->slice_type == HEVC_SLICE_B)) {
                parse_pred_weight_table(&br, sps, out);
            }
            out->five_minus_max_num_merge_cand = (int)br_ue(&br);
        }

        out->slice_qp_delta = (int)br_se(&br);
        if (pps->pps_slice_chroma_qp_offsets_present_flag) {
            out->slice_cb_qp_offset = (int)br_se(&br);
            out->slice_cr_qp_offset = (int)br_se(&br);
        }

        out->slice_deblocking_filter_disabled_flag = pps->pps_deblocking_filter_disabled_flag;
        out->slice_beta_offset_div2 = pps->pps_beta_offset_div2;
        out->slice_tc_offset_div2   = pps->pps_tc_offset_div2;
        if (pps->deblocking_filter_override_enabled_flag) {
            if (br_u(&br, 1)) {
                out->slice_deblocking_filter_disabled_flag = (int)br_u(&br, 1);
                if (!out->slice_deblocking_filter_disabled_flag) {
                    out->slice_beta_offset_div2 = (int)br_se(&br);
                    out->slice_tc_offset_div2   = (int)br_se(&br);
                }
            }
        }
        out->slice_loop_filter_across_slices_enabled_flag = pps->pps_loop_filter_across_slices_enabled_flag;
        if (pps->pps_loop_filter_across_slices_enabled_flag &&
            (out->slice_sao_luma_flag || out->slice_sao_chroma_flag || !out->slice_deblocking_filter_disabled_flag)) {
            out->slice_loop_filter_across_slices_enabled_flag = (int)br_u(&br, 1);
        }
    }

    if (pps->tiles_enabled_flag || pps->entropy_coding_sync_enabled_flag) {
        int num_entries = (int)br_ue(&br);
        if (num_entries > 0) {
            int offset_len_minus1 = (int)br_ue(&br);
            for (int i = 0; i < num_entries; i++) br_skip(&br, offset_len_minus1 + 1);
        }
    }
    if (pps->slice_segment_header_extension_present_flag) {
        int ext_len = (int)br_ue(&br);
        br_skip(&br, ext_len * 8);
    }

    /* byte_alignment(): 1 bit followed by 0s to next byte boundary */
    br_u(&br, 1);
    while (br.bitpos & 7) br_u(&br, 1);

    size_t rbsp_byte = br.bitpos >> 3;
    if (rbsp_byte <= br.nbytes)
        out->slice_data_byte_offset = (int)br.raw_off[rbsp_byte];
    else
        out->slice_data_byte_offset = (int)len;

    bool ok = !br.err;
    br_free(&br);
    return ok ? 0 : -1;
}

int hevc_poc(HevcPocState *st, const HevcSps *sps, const HevcSlice *sh) {
    if (hevc_is_idr(sh->nal_unit_type)) {
        st->prev_tid0_poc = 0;
        st->initialized = true;
        return 0;
    }

    int max_lsb = 1 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
    int poc_lsb = sh->slice_pic_order_cnt_lsb;
    int prev_msb = 0, prev_lsb = 0;

    if (st->initialized && !hevc_is_bla(sh->nal_unit_type)) {
        prev_lsb = st->prev_tid0_poc & (max_lsb - 1);
        prev_msb = st->prev_tid0_poc - prev_lsb;
    }

    int poc_msb;
    if (poc_lsb < prev_lsb && (prev_lsb - poc_lsb) >= (max_lsb / 2))
        poc_msb = prev_msb + max_lsb;
    else if (poc_lsb > prev_lsb && (poc_lsb - prev_lsb) > (max_lsb / 2))
        poc_msb = prev_msb - max_lsb;
    else
        poc_msb = prev_msb;

    if (hevc_is_bla(sh->nal_unit_type)) poc_msb = 0;

    int poc = poc_msb + poc_lsb;

    /* Update prev_tid0_poc for TemporalId == 0 non-RASL/RADL/SLNR pictures */
    int tid = sh->nuh_temporal_id_plus1 - 1;
    int nt = sh->nal_unit_type;
    if (tid == 0 && nt != HEVC_NAL_TRAIL_N && nt != HEVC_NAL_TSA_N &&
        nt != HEVC_NAL_STSA_N && nt != HEVC_NAL_RADL_N && nt != HEVC_NAL_RADL_R &&
        nt != HEVC_NAL_RASL_N && nt != HEVC_NAL_RASL_R) {
        st->prev_tid0_poc = poc;
        st->initialized = true;
    }
    return poc;
}
