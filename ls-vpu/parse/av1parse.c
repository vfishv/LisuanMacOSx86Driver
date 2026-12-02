/*
 * ls-vpu/parse/av1parse.c — AV1 OBU / Sequence Header / Frame Header / Tile Group parser
 */
#include "av1parse.h"
#include <string.h>

typedef struct {
    const uint8_t *buf;
    size_t nbytes;
    size_t bitpos;
    bool err;
} Av1Br;

static void br_init(Av1Br *br, const uint8_t *buf, size_t len) {
    br->buf = buf;
    br->nbytes = len;
    br->bitpos = 0;
    br->err = false;
}

static uint32_t br_u(Av1Br *br, int n) {
    if (n <= 0) return 0;
    if (br->bitpos + (size_t)n > br->nbytes * 8) { br->err = true; return 0; }
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t bp = br->bitpos++;
        v = (v << 1) | ((br->buf[bp >> 3] >> (7 - (bp & 7))) & 1u);
    }
    return v;
}

static void br_skip(Av1Br *br, int n) {
    if (n <= 0) return;
    if (br->bitpos + (size_t)n > br->nbytes * 8) { br->err = true; br->bitpos = br->nbytes * 8; return; }
    br->bitpos += (size_t)n;
}

static uint32_t br_uvlc(Av1Br *br) {
    int lz = 0;
    while (!br->err && br_u(br, 1) == 0) {
        lz++;
        if (lz >= 32) return 0xffffffffu;
    }
    if (lz == 0) return 0;
    return br_u(br, lz) + ((1u << lz) - 1u);
}

static uint32_t br_ns(Av1Br *br, uint32_t n) {
    if (n <= 1) return 0;
    int w = 0;
    uint32_t t = n;
    while (t > 0) { w++; t >>= 1; }
    uint32_t m = (1u << w) - n;
    uint32_t v = br_u(br, w - 1);
    if (v < m) return v;
    return (v << 1) - m + br_u(br, 1);
}

static int32_t br_su(Av1Br *br, int n) {
    uint32_t v = br_u(br, n);
    uint32_t sign_mask = 1u << (n - 1);
    if (v & sign_mask) return (int32_t)(v - (sign_mask << 1));
    return (int32_t)v;
}

static uint64_t read_leb128(const uint8_t *buf, size_t size, size_t *pos, bool *ok) {
    uint64_t val = 0;
    for (int i = 0; i < 8; i++) {
        if (*pos >= size) { *ok = false; return 0; }
        uint8_t b = buf[(*pos)++];
        val |= (uint64_t)(b & 0x7fu) << (i * 7);
        if (!(b & 0x80u)) { *ok = true; return val; }
    }
    *ok = false;
    return 0;
}

static int tile_log2(int blk_size, int target) {
    int k = 0;
    while ((blk_size << k) < target) k++;
    return k;
}

bool av1_next_obu(const uint8_t *buf, size_t size, size_t *pos,
                  uint8_t *obu_type, const uint8_t **payload, size_t *payload_len) {
    if (*pos >= size) return false;
    uint8_t hdr = buf[(*pos)++];
    if (hdr & 0x80u) { *pos = size; return false; } /* obu_forbidden_bit */
    uint8_t type = (hdr >> 3) & 0x0fu;
    bool has_ext  = (hdr & 0x04u) != 0;
    bool has_size = (hdr & 0x02u) != 0;
    if (has_ext) {
        if (*pos >= size) { *pos = size; return false; }
        (*pos)++;
    }
    size_t sz;
    if (has_size) {
        bool ok = false;
        uint64_t v = read_leb128(buf, size, pos, &ok);
        if (!ok || *pos + v > size) { *pos = size; return false; }
        sz = (size_t)v;
    } else {
        sz = size - *pos;
    }
    *obu_type = type;
    *payload = buf + *pos;
    *payload_len = sz;
    *pos += sz;
    return true;
}

int av1_parse_seq_header(Av1SeqHeader *seq, const uint8_t *payload, size_t len) {
    if (!seq || !payload || len < 2) return -1;
    Av1Br br;
    br_init(&br, payload, len);

    Av1SeqHeader s;
    memset(&s, 0, sizeof s);
    s.seq_profile = (uint8_t)br_u(&br, 3);
    s.still_picture = (uint8_t)br_u(&br, 1);
    s.reduced_still_picture_header = (uint8_t)br_u(&br, 1);

    if (s.reduced_still_picture_header) {
        br_skip(&br, 5); /* seq_level_idx[0] */
    } else {
        uint8_t timing_present = (uint8_t)br_u(&br, 1);
        uint8_t dec_model_present = 0;
        uint8_t buf_delay_len_minus_1 = 0;
        if (timing_present) {
            br_skip(&br, 32 + 32); /* num_units_in_display_tick, time_scale */
            if (br_u(&br, 1)) br_uvlc(&br); /* equal_picture_interval */
            dec_model_present = (uint8_t)br_u(&br, 1);
            if (dec_model_present) {
                buf_delay_len_minus_1 = (uint8_t)br_u(&br, 5);
                br_skip(&br, 32 + 5 + 5);
            }
        }
        uint8_t init_delay_present = (uint8_t)br_u(&br, 1);
        int n_op = (int)br_u(&br, 5) + 1;
        for (int i = 0; i < n_op; i++) {
            br_skip(&br, 12); /* operating_point_idc */
            uint8_t lvl = (uint8_t)br_u(&br, 5);
            if (lvl > 7) br_skip(&br, 1);
            if (dec_model_present) {
                if (br_u(&br, 1)) {
                    int n = buf_delay_len_minus_1 + 1;
                    br_skip(&br, n + n + 1);
                }
            }
            if (init_delay_present) {
                if (br_u(&br, 1)) br_skip(&br, 4);
                else br_skip(&br, 0);
            }
        }
    }

    s.frame_width_bits_minus_1  = (uint8_t)br_u(&br, 4);
    s.frame_height_bits_minus_1 = (uint8_t)br_u(&br, 4);
    s.max_frame_width_minus_1   = br_u(&br, s.frame_width_bits_minus_1 + 1);
    s.max_frame_height_minus_1  = br_u(&br, s.frame_height_bits_minus_1 + 1);

    if (!s.reduced_still_picture_header) {
        s.frame_id_numbers_present_flag = (uint8_t)br_u(&br, 1);
        if (s.frame_id_numbers_present_flag) {
            s.delta_frame_id_length_minus_2      = (uint8_t)br_u(&br, 4);
            s.additional_frame_id_length_minus_1 = (uint8_t)br_u(&br, 3);
        }
    }

    s.use_128x128_superblock   = (uint8_t)br_u(&br, 1);
    s.enable_filter_intra      = (uint8_t)br_u(&br, 1);
    s.enable_intra_edge_filter = (uint8_t)br_u(&br, 1);

    if (s.reduced_still_picture_header) {
        s.seq_force_screen_content_tools = 2; /* SELECT_SCREEN_CONTENT_TOOLS */
        s.seq_force_integer_mv           = 2; /* SELECT_INTEGER_MV */
    } else {
        s.enable_interintra_compound = (uint8_t)br_u(&br, 1);
        s.enable_masked_compound     = (uint8_t)br_u(&br, 1);
        s.enable_warped_motion       = (uint8_t)br_u(&br, 1);
        s.enable_dual_filter         = (uint8_t)br_u(&br, 1);
        s.enable_order_hint          = (uint8_t)br_u(&br, 1);
        if (s.enable_order_hint) {
            s.enable_jnt_comp      = (uint8_t)br_u(&br, 1);
            s.enable_ref_frame_mvs = (uint8_t)br_u(&br, 1);
        }
        if (br_u(&br, 1)) s.seq_force_screen_content_tools = 2;
        else s.seq_force_screen_content_tools = (uint8_t)br_u(&br, 1);

        if (s.seq_force_screen_content_tools > 0) {
            if (br_u(&br, 1)) s.seq_force_integer_mv = 2;
            else s.seq_force_integer_mv = (uint8_t)br_u(&br, 1);
        } else {
            s.seq_force_integer_mv = 2;
        }
        if (s.enable_order_hint)
            s.order_hint_bits_minus_1 = (uint8_t)br_u(&br, 3);
    }

    s.enable_superres    = (uint8_t)br_u(&br, 1);
    s.enable_cdef        = (uint8_t)br_u(&br, 1);
    s.enable_restoration = (uint8_t)br_u(&br, 1);

    /* color_config() */
    uint8_t high_bd = (uint8_t)br_u(&br, 1);
    if (s.seq_profile == 2 && high_bd) {
        uint8_t twelve = (uint8_t)br_u(&br, 1);
        s.bit_depth = twelve ? 12 : 10;
    } else {
        s.bit_depth = high_bd ? 10 : 8;
    }
    if (s.seq_profile != 1) s.mono_chrome = (uint8_t)br_u(&br, 1);

    s.color_primaries          = 2; /* CP_UNSPECIFIED */
    s.transfer_characteristics = 2; /* TC_UNSPECIFIED */
    s.matrix_coefficients      = 2; /* MC_UNSPECIFIED */
    if (br_u(&br, 1)) { /* color_description_present_flag */
        s.color_primaries          = (uint8_t)br_u(&br, 8);
        s.transfer_characteristics = (uint8_t)br_u(&br, 8);
        s.matrix_coefficients      = (uint8_t)br_u(&br, 8);
    }
    if (s.mono_chrome) {
        s.color_range   = (uint8_t)br_u(&br, 1);
        s.subsampling_x = 1;
        s.subsampling_y = 1;
    } else if (s.color_primaries == 1 && s.transfer_characteristics == 13 && s.matrix_coefficients == 0) {
        s.color_range   = 1;
        s.subsampling_x = 0;
        s.subsampling_y = 0;
    } else {
        s.color_range = (uint8_t)br_u(&br, 1);
        if (s.seq_profile == 0) {
            s.subsampling_x = 1;
            s.subsampling_y = 1;
        } else if (s.seq_profile == 1) {
            s.subsampling_x = 0;
            s.subsampling_y = 0;
        } else {
            if (s.bit_depth == 12) {
                s.subsampling_x = (uint8_t)br_u(&br, 1);
                s.subsampling_y = s.subsampling_x ? (uint8_t)br_u(&br, 1) : 0;
            } else {
                s.subsampling_x = 1;
                s.subsampling_y = 0;
            }
        }
        if (s.subsampling_x && s.subsampling_y)
            s.chroma_sample_position = (uint8_t)br_u(&br, 2);
    }
    if (!s.mono_chrome) s.separate_uv_delta_q = (uint8_t)br_u(&br, 1);

    s.film_grain_params_present = (uint8_t)br_u(&br, 1);
    if (br.err) return -1;

    s.valid = true;
    *seq = s;
    return 0;
}

static void init_default_lf_deltas(int8_t ref_deltas[8], int8_t mode_deltas[2]) {
    ref_deltas[0] = 1;  ref_deltas[1] = 0;  ref_deltas[2] = 0;  ref_deltas[3] = 0;
    ref_deltas[4] = -1; ref_deltas[5] = 0;  ref_deltas[6] = -1; ref_deltas[7] = -1;
    mode_deltas[0] = 0; mode_deltas[1] = 0;
}

static void init_default_gm(Av1GlobalMotion gm[7]) {
    for (int i = 0; i < 7; i++) {
        memset(&gm[i], 0, sizeof gm[i]);
        gm[i].wmtype = AV1_GM_IDENTITY;
        gm[i].wmmat[2] = 1 << 16;
        gm[i].wmmat[5] = 1 << 16;
    }
}

static int32_t decode_subexp(Av1Br *br, int num_syms) {
    int i = 0, mk = 0, k = 3;
    for (;;) {
        int b2 = i ? (k + i - 1) : k;
        int a = 1 << b2;
        if (num_syms <= mk + 3 * a)
            return (int32_t)br_ns(br, (uint32_t)(num_syms - mk)) + mk;
        if (br_u(br, 1)) { i++; mk += a; }
        else return (int32_t)br_u(br, b2) + mk;
    }
}

static int32_t inverse_recenter(int r, int v) {
    if (v > 2 * r) return v;
    if (v & 1) return r - ((v + 1) >> 1);
    return r + (v >> 1);
}

static int32_t decode_unsigned_subexp_with_ref(Av1Br *br, int mx, int r) {
    int v = decode_subexp(br, mx);
    if ((r << 1) <= mx) return inverse_recenter(r, v);
    return mx - 1 - inverse_recenter(mx - 1 - r, v);
}

static int32_t decode_signed_subexp_with_ref(Av1Br *br, int low, int high, int r) {
    int x = decode_unsigned_subexp_with_ref(br, high - low, r - low);
    return x + low;
}

static int32_t read_global_param(Av1Br *br, int type, int idx, int32_t prev_val, bool high_prec) {
    int abs_bits = 12; /* GM_ABS_ALPHA_BITS */
    int prec_bits = 15; /* GM_ALPHA_PREC_BITS */
    if (idx < 2) {
        if (type == AV1_GM_TRANSLATION) {
            abs_bits  = 9 - (!high_prec ? 1 : 0);
            prec_bits = 3 - (!high_prec ? 1 : 0);
        } else {
            abs_bits  = 12;
            prec_bits = 6;
        }
    }
    int prec_diff = 16 - prec_bits;
    int round = (idx % 3 == 2) ? (1 << 16) : 0;
    int sub = (idx % 3 == 2) ? (1 << prec_bits) : 0;
    int mx = 1 << abs_bits;
    int r = (prev_val >> prec_diff) - sub;
    int val = decode_signed_subexp_with_ref(br, -mx, mx + 1, r);
    return (val << prec_diff) + round;
}

static int get_rel_dist(const Av1SeqHeader *seq, int a, int b) {
    if (!seq->enable_order_hint) return 0;
    int diff = a - b;
    int m = 1 << seq->order_hint_bits_minus_1;
    return (diff & (m - 1)) - (diff & m);
}

static int find_latest_backward(const int shifted[8], const bool used[8], int cur_hint) {
    int ref = -1, latest = 0;
    for (int i = 0; i < 8; i++) {
        if (!used[i] && shifted[i] >= cur_hint && (ref < 0 || shifted[i] >= latest)) {
            ref = i; latest = shifted[i];
        }
    }
    return ref;
}
static int find_earliest_backward(const int shifted[8], const bool used[8], int cur_hint) {
    int ref = -1, earliest = 0;
    for (int i = 0; i < 8; i++) {
        if (!used[i] && shifted[i] >= cur_hint && (ref < 0 || shifted[i] < earliest)) {
            ref = i; earliest = shifted[i];
        }
    }
    return ref;
}
static int find_latest_forward(const int shifted[8], const bool used[8], int cur_hint) {
    int ref = -1, latest = 0;
    for (int i = 0; i < 8; i++) {
        if (!used[i] && shifted[i] < cur_hint && (ref < 0 || shifted[i] >= latest)) {
            ref = i; latest = shifted[i];
        }
    }
    return ref;
}

static void set_frame_refs_7_8(const Av1ParserState *ps, Av1FrameHeader *fh,
                               uint8_t last_idx, uint8_t gold_idx) {
    const Av1SeqHeader *seq = &ps->seq;
    for (int i = 0; i < 7; i++) fh->ref_frame_idx[i] = 0xff;
    fh->ref_frame_idx[0] = last_idx; /* LAST_FRAME */
    fh->ref_frame_idx[3] = gold_idx; /* GOLDEN_FRAME */

    bool used[8] = {0};
    used[last_idx] = true;
    used[gold_idx] = true;

    int cur_hint = 1 << seq->order_hint_bits_minus_1;
    int shifted[8];
    for (int i = 0; i < 8; i++) {
        shifted[i] = cur_hint + get_rel_dist(seq, ps->refs[i].order_hint, fh->order_hint);
    }
    int last_hint = shifted[last_idx];
    int gold_hint = shifted[gold_idx];

    int ref = find_latest_backward(shifted, used, cur_hint);
    if (ref >= 0) { fh->ref_frame_idx[6] = (uint8_t)ref; used[ref] = true; } /* ALTREF_FRAME */

    ref = find_earliest_backward(shifted, used, cur_hint);
    if (ref >= 0) { fh->ref_frame_idx[4] = (uint8_t)ref; used[ref] = true; } /* BWDREF_FRAME */

    ref = find_earliest_backward(shifted, used, cur_hint);
    if (ref >= 0) { fh->ref_frame_idx[5] = (uint8_t)ref; used[ref] = true; } /* ALTREF2_FRAME */

    static const int ref_order[5] = { 1, 2, 4, 5, 6 }; /* LAST2, LAST3, BWDREF, ALTREF2, ALTREF */
    for (int k = 0; k < 5; k++) {
        int slot = ref_order[k];
        if (fh->ref_frame_idx[slot] == 0xff) {
            ref = find_latest_forward(shifted, used, cur_hint);
            if (ref >= 0) { fh->ref_frame_idx[slot] = (uint8_t)ref; used[ref] = true; }
        }
    }

    int earliest = -1, earliest_hint = 0;
    for (int i = 0; i < 8; i++) {
        if (earliest < 0 || shifted[i] < earliest_hint) { earliest = i; earliest_hint = shifted[i]; }
    }
    for (int i = 0; i < 7; i++) {
        if (fh->ref_frame_idx[i] == 0xff) fh->ref_frame_idx[i] = (uint8_t)(earliest >= 0 ? earliest : last_idx);
    }
    (void)last_hint; (void)gold_hint;
}

static void parse_tile_info(Av1Br *br, const Av1SeqHeader *seq, Av1FrameHeader *fh) {
    int mi_cols = 2 * (((int)fh->frame_width + 7) >> 3);
    int mi_rows = 2 * (((int)fh->frame_height + 7) >> 3);
    int sb_cols = seq->use_128x128_superblock ? ((mi_cols + 31) >> 5) : ((mi_cols + 15) >> 4);
    int sb_rows = seq->use_128x128_superblock ? ((mi_rows + 31) >> 5) : ((mi_rows + 15) >> 4);
    int sb_shift = seq->use_128x128_superblock ? 5 : 4;
    int max_tile_w_sb = 4096 >> (sb_shift + 2);
    int max_tile_area_sb = (4096 * 2304) >> (2 * (sb_shift + 2));

    int min_log2_cols = tile_log2(max_tile_w_sb, sb_cols);
    int max_log2_cols = tile_log2(1, sb_cols < 64 ? sb_cols : 64);
    int max_log2_rows = tile_log2(1, sb_rows < 64 ? sb_rows : 64);
    int min_log2_tiles = tile_log2(max_tile_area_sb, sb_cols * sb_rows);
    if (min_log2_cols > min_log2_tiles) min_log2_tiles = min_log2_cols;

    uint8_t uniform = (uint8_t)br_u(br, 1);
    fh->uniform_tile_spacing_flag = uniform;
    if (uniform) {
        int lc = min_log2_cols;
        while (lc < max_log2_cols && br_u(br, 1)) lc++;
        int tile_w_sb = (sb_cols + (1 << lc) - 1) >> lc;
        int n = 0;
        for (int start = 0; start < sb_cols && n < 64; start += tile_w_sb) {
            int w = (start + tile_w_sb <= sb_cols) ? tile_w_sb : (sb_cols - start);
            fh->width_in_sbs_minus_1[n++] = (uint16_t)(w - 1);
        }
        fh->tile_cols = (uint8_t)n;
        fh->tile_cols_log2 = (uint8_t)lc;

        int min_log2_rows = (min_log2_tiles > lc) ? (min_log2_tiles - lc) : 0;
        int lr = min_log2_rows;
        while (lr < max_log2_rows && br_u(br, 1)) lr++;
        int tile_h_sb = (sb_rows + (1 << lr) - 1) >> lr;
        n = 0;
        for (int start = 0; start < sb_rows && n < 64; start += tile_h_sb) {
            int h = (start + tile_h_sb <= sb_rows) ? tile_h_sb : (sb_rows - start);
            fh->height_in_sbs_minus_1[n++] = (uint16_t)(h - 1);
        }
        fh->tile_rows = (uint8_t)n;
        fh->tile_rows_log2 = (uint8_t)lr;
    } else {
        int widest = 0, start = 0, n = 0;
        while (start < sb_cols && n < 64) {
            int max_w = (sb_cols - start < max_tile_w_sb) ? (sb_cols - start) : max_tile_w_sb;
            int w = (int)br_ns(br, (uint32_t)max_w) + 1;
            fh->width_in_sbs_minus_1[n++] = (uint16_t)(w - 1);
            if (w > widest) widest = w;
            start += w;
        }
        fh->tile_cols = (uint8_t)n;
        fh->tile_cols_log2 = (uint8_t)tile_log2(1, n);

        int max_h_sb = (min_log2_tiles > 0) ? (max_tile_area_sb / (widest > 0 ? widest : 1)) : sb_rows;
        if (max_h_sb < 1) max_h_sb = 1;
        start = 0; n = 0;
        while (start < sb_rows && n < 64) {
            int max_h = (sb_rows - start < max_h_sb) ? (sb_rows - start) : max_h_sb;
            int h = (int)br_ns(br, (uint32_t)max_h) + 1;
            fh->height_in_sbs_minus_1[n++] = (uint16_t)(h - 1);
            start += h;
        }
        fh->tile_rows = (uint8_t)n;
        fh->tile_rows_log2 = (uint8_t)tile_log2(1, n);
    }

    if (fh->tile_cols_log2 > 0 || fh->tile_rows_log2 > 0) {
        fh->context_update_tile_id = (uint16_t)br_u(br, fh->tile_cols_log2 + fh->tile_rows_log2);
        fh->tile_size_bytes = (uint8_t)br_u(br, 2) + 1;
    } else {
        fh->context_update_tile_id = 0;
        fh->tile_size_bytes = 0;
    }
}

static void parse_film_grain(Av1Br *br, const Av1ParserState *ps, Av1FrameHeader *fh) {
    memset(&fh->fg, 0, sizeof fh->fg);
    if (!ps->seq.film_grain_params_present || (!fh->show_frame && !fh->showable_frame)) return;
    fh->fg.apply_grain = (uint8_t)br_u(br, 1);
    if (!fh->fg.apply_grain) return;

    fh->fg.grain_seed = (uint16_t)br_u(br, 16);
    fh->fg.update_grain = (fh->frame_type == AV1_INTER_FRAME) ? (uint8_t)br_u(br, 1) : 1;
    if (!fh->fg.update_grain) {
        int ref_idx = (int)br_u(br, 3);
        uint16_t seed = fh->fg.grain_seed;
        if (ps->refs[ref_idx].valid) fh->fg = ps->refs[ref_idx].fg;
        fh->fg.apply_grain = 1;
        fh->fg.grain_seed = seed;
        fh->fg.update_grain = 0;
        fh->fg.film_grain_params_ref_idx = (uint8_t)ref_idx;
        return;
    }

    fh->fg.num_y_points = (uint8_t)br_u(br, 4);
    for (int i = 0; i < fh->fg.num_y_points && i < 14; i++) {
        fh->fg.point_y_value[i]   = (uint8_t)br_u(br, 8);
        fh->fg.point_y_scaling[i] = (uint8_t)br_u(br, 8);
    }
    if (!ps->seq.mono_chrome) fh->fg.chroma_scaling_from_luma = (uint8_t)br_u(br, 1);
    if (ps->seq.mono_chrome || fh->fg.chroma_scaling_from_luma ||
        (ps->seq.subsampling_x == 1 && ps->seq.subsampling_y == 1 && fh->fg.num_y_points == 0)) {
        fh->fg.num_cb_points = 0;
        fh->fg.num_cr_points = 0;
    } else {
        fh->fg.num_cb_points = (uint8_t)br_u(br, 4);
        for (int i = 0; i < fh->fg.num_cb_points && i < 10; i++) {
            fh->fg.point_cb_value[i]   = (uint8_t)br_u(br, 8);
            fh->fg.point_cb_scaling[i] = (uint8_t)br_u(br, 8);
        }
        fh->fg.num_cr_points = (uint8_t)br_u(br, 4);
        for (int i = 0; i < fh->fg.num_cr_points && i < 10; i++) {
            fh->fg.point_cr_value[i]   = (uint8_t)br_u(br, 8);
            fh->fg.point_cr_scaling[i] = (uint8_t)br_u(br, 8);
        }
    }
    fh->fg.grain_scaling_minus_8 = (uint8_t)br_u(br, 2);
    fh->fg.ar_coeff_lag = (uint8_t)br_u(br, 2);
    int num_pos_luma = 2 * fh->fg.ar_coeff_lag * (fh->fg.ar_coeff_lag + 1);
    int num_pos_chroma = num_pos_luma + (fh->fg.num_y_points > 0 ? 1 : 0);
    if (fh->fg.num_y_points > 0) {
        for (int i = 0; i < num_pos_luma && i < 24; i++)
            fh->fg.ar_coeffs_y[i] = (int8_t)((int)br_u(br, 8) - 128);
    }
    if (fh->fg.chroma_scaling_from_luma || fh->fg.num_cb_points > 0) {
        for (int i = 0; i < num_pos_chroma && i < 25; i++)
            fh->fg.ar_coeffs_cb[i] = (int8_t)((int)br_u(br, 8) - 128);
    }
    if (fh->fg.chroma_scaling_from_luma || fh->fg.num_cr_points > 0) {
        for (int i = 0; i < num_pos_chroma && i < 25; i++)
            fh->fg.ar_coeffs_cr[i] = (int8_t)((int)br_u(br, 8) - 128);
    }
    fh->fg.ar_coeff_shift_minus_6 = (uint8_t)br_u(br, 2);
    fh->fg.grain_scale_shift      = (uint8_t)br_u(br, 2);
    if (fh->fg.num_cb_points > 0) {
        fh->fg.cb_mult      = (uint8_t)br_u(br, 8);
        fh->fg.cb_luma_mult = (uint8_t)br_u(br, 8);
        fh->fg.cb_offset    = (uint16_t)br_u(br, 9);
    }
    if (fh->fg.num_cr_points > 0) {
        fh->fg.cr_mult      = (uint8_t)br_u(br, 8);
        fh->fg.cr_luma_mult = (uint8_t)br_u(br, 8);
        fh->fg.cr_offset    = (uint16_t)br_u(br, 9);
    }
    fh->fg.overlap_flag            = (uint8_t)br_u(br, 1);
    fh->fg.clip_to_restricted_range = (uint8_t)br_u(br, 1);
}

int av1_parse_frame_header(Av1ParserState *ps, const uint8_t *payload, size_t len,
                           Av1FrameHeader *fh, size_t *header_bytes_out) {
    if (!ps || !ps->seq.valid || !payload || !fh) return -1;
    const Av1SeqHeader *seq = &ps->seq;

    Av1Br br;
    br_init(&br, payload, len);
    memset(fh, 0, sizeof *fh);
    fh->primary_ref_frame = 7; /* PRIMARY_REF_NONE */
    fh->superres_denom = 8;
    init_default_lf_deltas(fh->ref_deltas, fh->mode_deltas);
    init_default_gm(fh->gm);

    int id_len = seq->frame_id_numbers_present_flag
        ? (seq->additional_frame_id_length_minus_1 + seq->delta_frame_id_length_minus_2 + 3) : 0;

    bool frame_is_intra = false;
    if (seq->reduced_still_picture_header) {
        fh->frame_type = AV1_KEY_FRAME;
        fh->show_frame = 1;
        frame_is_intra = true;
    } else {
        fh->show_existing_frame = (uint8_t)br_u(&br, 1);
        if (fh->show_existing_frame) {
            fh->frame_to_show_map_idx = (uint8_t)br_u(&br, 3);
            if (seq->frame_id_numbers_present_flag) br_skip(&br, id_len);
            fh->show_frame = 1;
            fh->valid = !br.err;
            if (header_bytes_out) *header_bytes_out = (br.bitpos + 7) >> 3;
            return br.err ? -1 : 0;
        }
        fh->frame_type = (uint8_t)br_u(&br, 2);
        frame_is_intra = (fh->frame_type == AV1_KEY_FRAME || fh->frame_type == AV1_INTRA_ONLY_FRAME);
        fh->show_frame = (uint8_t)br_u(&br, 1);
        if (fh->show_frame) {
            fh->showable_frame = (fh->frame_type != AV1_KEY_FRAME) ? 1 : 0;
        } else {
            fh->showable_frame = (uint8_t)br_u(&br, 1);
        }
        if (fh->frame_type == AV1_SWITCH_FRAME || (fh->frame_type == AV1_KEY_FRAME && fh->show_frame)) {
            fh->error_resilient_mode = 1;
        } else {
            fh->error_resilient_mode = (uint8_t)br_u(&br, 1);
        }
    }

    fh->disable_cdf_update = (uint8_t)br_u(&br, 1);
    if (seq->seq_force_screen_content_tools == 2)
        fh->allow_screen_content_tools = (uint8_t)br_u(&br, 1);
    else
        fh->allow_screen_content_tools = seq->seq_force_screen_content_tools;

    if (fh->allow_screen_content_tools) {
        if (seq->seq_force_integer_mv == 2)
            fh->force_integer_mv = (uint8_t)br_u(&br, 1);
        else
            fh->force_integer_mv = seq->seq_force_integer_mv;
    } else {
        fh->force_integer_mv = 0;
    }
    if (frame_is_intra) fh->force_integer_mv = 1;

    if (seq->frame_id_numbers_present_flag)
        fh->current_frame_id = br_u(&br, id_len);

    uint8_t frame_size_override = 0;
    if (fh->frame_type == AV1_SWITCH_FRAME) frame_size_override = 1;
    else if (!seq->reduced_still_picture_header) frame_size_override = (uint8_t)br_u(&br, 1);

    if (seq->enable_order_hint)
        fh->order_hint = (uint8_t)br_u(&br, seq->order_hint_bits_minus_1 + 1);

    if (!frame_is_intra && !fh->error_resilient_mode)
        fh->primary_ref_frame = (uint8_t)br_u(&br, 3);

    if (fh->frame_type == AV1_SWITCH_FRAME || (fh->frame_type == AV1_KEY_FRAME && fh->show_frame)) {
        fh->refresh_frame_flags = 0xff;
    } else {
        fh->refresh_frame_flags = (uint8_t)br_u(&br, 8);
    }

    if ((!frame_is_intra || fh->refresh_frame_flags != 0xff) && fh->error_resilient_mode && seq->enable_order_hint) {
        for (int i = 0; i < 8; i++) br_skip(&br, seq->order_hint_bits_minus_1 + 1);
    }

    /* Frame size & refs */
    bool found_ref_size = false;
    if (frame_is_intra) {
        if (frame_size_override) {
            fh->frame_width  = br_u(&br, seq->frame_width_bits_minus_1 + 1) + 1;
            fh->frame_height = br_u(&br, seq->frame_height_bits_minus_1 + 1) + 1;
        } else {
            fh->frame_width  = seq->max_frame_width_minus_1 + 1;
            fh->frame_height = seq->max_frame_height_minus_1 + 1;
        }
        fh->upscaled_width = fh->frame_width;
        if (seq->enable_superres) {
            fh->use_superres = (uint8_t)br_u(&br, 1);
            if (fh->use_superres) {
                fh->superres_denom = (uint8_t)br_u(&br, 3) + 9;
                fh->frame_width = (fh->upscaled_width * 8 + (fh->superres_denom / 2)) / fh->superres_denom;
            }
        }
        if (br_u(&br, 1)) {
            fh->render_width  = br_u(&br, 16) + 1;
            fh->render_height = br_u(&br, 16) + 1;
        } else {
            fh->render_width  = fh->upscaled_width;
            fh->render_height = fh->frame_height;
        }
        if (fh->allow_screen_content_tools && fh->upscaled_width == fh->frame_width)
            fh->allow_intrabc = (uint8_t)br_u(&br, 1);
    } else {
        uint8_t short_sig = seq->enable_order_hint ? (uint8_t)br_u(&br, 1) : 0;
        if (short_sig) {
            uint8_t last_idx = (uint8_t)br_u(&br, 3);
            uint8_t gold_idx = (uint8_t)br_u(&br, 3);
            set_frame_refs_7_8(ps, fh, last_idx, gold_idx);
        } else {
            for (int i = 0; i < 7; i++) {
                fh->ref_frame_idx[i] = (uint8_t)br_u(&br, 3);
                if (seq->frame_id_numbers_present_flag)
                    br_skip(&br, seq->delta_frame_id_length_minus_2 + 2);
            }
        }

        if (frame_size_override && !fh->error_resilient_mode) {
            for (int i = 0; i < 7; i++) {
                if (br_u(&br, 1)) {
                    int s = fh->ref_frame_idx[i];
                    if (ps->refs[s].valid) {
                        fh->upscaled_width = ps->refs[s].upscaled_width;
                        fh->frame_width    = ps->refs[s].upscaled_width;
                        fh->frame_height   = ps->refs[s].frame_height;
                        fh->render_width   = ps->refs[s].render_width;
                        fh->render_height  = ps->refs[s].render_height;
                    }
                    found_ref_size = true;
                    break;
                }
            }
        }
        if (!found_ref_size) {
            if (frame_size_override) {
                fh->frame_width  = br_u(&br, seq->frame_width_bits_minus_1 + 1) + 1;
                fh->frame_height = br_u(&br, seq->frame_height_bits_minus_1 + 1) + 1;
            } else {
                fh->frame_width  = seq->max_frame_width_minus_1 + 1;
                fh->frame_height = seq->max_frame_height_minus_1 + 1;
            }
            fh->upscaled_width = fh->frame_width;
        }
        if (seq->enable_superres) {
            fh->use_superres = (uint8_t)br_u(&br, 1);
            if (fh->use_superres) {
                fh->superres_denom = (uint8_t)br_u(&br, 3) + 9;
                fh->frame_width = (fh->upscaled_width * 8 + (fh->superres_denom / 2)) / fh->superres_denom;
            }
        }
        if (!found_ref_size) {
            if (br_u(&br, 1)) {
                fh->render_width  = br_u(&br, 16) + 1;
                fh->render_height = br_u(&br, 16) + 1;
            } else {
                fh->render_width  = fh->upscaled_width;
                fh->render_height = fh->frame_height;
            }
        }

        fh->allow_high_precision_mv = fh->force_integer_mv ? 0 : (uint8_t)br_u(&br, 1);
        if (br_u(&br, 1)) fh->interp_filter = 4; /* SWITCHABLE */
        else fh->interp_filter = (uint8_t)br_u(&br, 2);
        fh->is_motion_mode_switchable = (uint8_t)br_u(&br, 1);
        if (!fh->error_resilient_mode && seq->enable_ref_frame_mvs)
            fh->use_ref_frame_mvs = (uint8_t)br_u(&br, 1);
    }

    if (!seq->reduced_still_picture_header && !fh->disable_cdf_update)
        fh->disable_frame_end_update_cdf = (uint8_t)br_u(&br, 1);

    /* Tile info */
    parse_tile_info(&br, seq, fh);

    /* Quantization params */
    fh->base_q_idx = (uint8_t)br_u(&br, 8);
    fh->y_dc_delta_q = br_u(&br, 1) ? (int8_t)br_su(&br, 7) : 0;
    uint8_t diff_uv_delta = 0;
    if (!seq->mono_chrome) {
        if (seq->separate_uv_delta_q) diff_uv_delta = (uint8_t)br_u(&br, 1);
        fh->u_dc_delta_q = br_u(&br, 1) ? (int8_t)br_su(&br, 7) : 0;
        fh->u_ac_delta_q = br_u(&br, 1) ? (int8_t)br_su(&br, 7) : 0;
        if (diff_uv_delta) {
            fh->v_dc_delta_q = br_u(&br, 1) ? (int8_t)br_su(&br, 7) : 0;
            fh->v_ac_delta_q = br_u(&br, 1) ? (int8_t)br_su(&br, 7) : 0;
        } else {
            fh->v_dc_delta_q = fh->u_dc_delta_q;
            fh->v_ac_delta_q = fh->u_ac_delta_q;
        }
    }
    fh->using_qmatrix = (uint8_t)br_u(&br, 1);
    if (fh->using_qmatrix) {
        fh->qm_y = (uint8_t)br_u(&br, 4);
        fh->qm_u = (uint8_t)br_u(&br, 4);
        fh->qm_v = seq->separate_uv_delta_q ? (uint8_t)br_u(&br, 4) : fh->qm_u;
    } else {
        fh->qm_y = fh->qm_u = fh->qm_v = 15;
    }

    /* Segmentation params */
    if (fh->primary_ref_frame != 7 && ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].valid) {
        fh->seg = ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].seg;
    }
    fh->seg.enabled = (uint8_t)br_u(&br, 1);
    if (fh->seg.enabled) {
        if (fh->primary_ref_frame == 7) {
            fh->seg.update_map = 1;
            fh->seg.temporal_update = 0;
            fh->seg.update_data = 1;
        } else {
            fh->seg.update_map = (uint8_t)br_u(&br, 1);
            fh->seg.temporal_update = fh->seg.update_map ? (uint8_t)br_u(&br, 1) : 0;
            fh->seg.update_data = (uint8_t)br_u(&br, 1);
        }
        if (fh->seg.update_data) {
            static const int seg_bits[8] = { 8, 6, 6, 6, 6, 3, 0, 0 };
            static const int seg_sign[8] = { 1, 1, 1, 1, 1, 0, 0, 0 };
            memset(fh->seg.feature_data, 0, sizeof fh->seg.feature_data);
            memset(fh->seg.feature_mask, 0, sizeof fh->seg.feature_mask);
            for (int i = 0; i < 8; i++) {
                for (int j = 0; j < 8; j++) {
                    if (br_u(&br, 1)) {
                        fh->seg.feature_mask[i] |= (uint8_t)(1u << j);
                        if (seg_bits[j] > 0) {
                            fh->seg.feature_data[i][j] = seg_sign[j]
                                ? (int16_t)br_su(&br, seg_bits[j] + 1)
                                : (int16_t)br_u(&br, seg_bits[j]);
                        }
                    }
                }
            }
        }
    } else {
        memset(&fh->seg, 0, sizeof fh->seg);
    }

    fh->coded_lossless = (fh->base_q_idx == 0 && fh->y_dc_delta_q == 0 &&
                          fh->u_dc_delta_q == 0 && fh->u_ac_delta_q == 0 &&
                          fh->v_dc_delta_q == 0 && fh->v_ac_delta_q == 0 && !fh->seg.enabled) ? 1 : 0;

    /* Delta Q & Delta LF params */
    if (fh->base_q_idx > 0) {
        fh->delta_q_present = (uint8_t)br_u(&br, 1);
        if (fh->delta_q_present) fh->delta_q_res = (uint8_t)br_u(&br, 2);
    }
    if (fh->delta_q_present && !fh->allow_intrabc) {
        fh->delta_lf_present = (uint8_t)br_u(&br, 1);
        if (fh->delta_lf_present) {
            fh->delta_lf_res   = (uint8_t)br_u(&br, 2);
            fh->delta_lf_multi = (uint8_t)br_u(&br, 1);
        }
    }

    /* Loop filter params */
    if (fh->primary_ref_frame != 7 && ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].valid) {
        memcpy(fh->ref_deltas,  ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].ref_deltas,  8);
        memcpy(fh->mode_deltas, ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].mode_deltas, 2);
    }
    if (!fh->coded_lossless && !fh->allow_intrabc) {
        fh->lf_level[0] = (uint8_t)br_u(&br, 6);
        fh->lf_level[1] = (uint8_t)br_u(&br, 6);
        if (!seq->mono_chrome && (fh->lf_level[0] || fh->lf_level[1])) {
            fh->lf_level_u = (uint8_t)br_u(&br, 6);
            fh->lf_level_v = (uint8_t)br_u(&br, 6);
        }
        fh->lf_sharpness = (uint8_t)br_u(&br, 3);
        fh->lf_delta_enabled = (uint8_t)br_u(&br, 1);
        if (fh->lf_delta_enabled) {
            fh->lf_delta_update = (uint8_t)br_u(&br, 1);
            if (fh->lf_delta_update) {
                for (int i = 0; i < 8; i++)
                    if (br_u(&br, 1)) fh->ref_deltas[i] = (int8_t)br_su(&br, 7);
                for (int i = 0; i < 2; i++)
                    if (br_u(&br, 1)) fh->mode_deltas[i] = (int8_t)br_su(&br, 7);
            }
        }
    }

    /* CDEF params */
    if (!fh->coded_lossless && !fh->allow_intrabc && seq->enable_cdef) {
        fh->cdef_damping_minus_3 = (uint8_t)br_u(&br, 2);
        fh->cdef_bits = (uint8_t)br_u(&br, 2);
        int n_cdef = 1 << fh->cdef_bits;
        for (int i = 0; i < n_cdef; i++) {
            fh->cdef_y_pri[i] = (uint8_t)br_u(&br, 4);
            fh->cdef_y_sec[i] = (uint8_t)br_u(&br, 2);
            if (!seq->mono_chrome) {
                fh->cdef_uv_pri[i] = (uint8_t)br_u(&br, 4);
                fh->cdef_uv_sec[i] = (uint8_t)br_u(&br, 2);
            }
        }
    }

    /* Loop restoration params */
    if (!fh->coded_lossless && !fh->allow_intrabc && seq->enable_restoration) {
        static const uint8_t remap_lr_type[4] = { 0, 3, 1, 2 }; /* NONE, SWITCHABLE, WIENER, SGRPROJ */
        bool uses_lr = false, uses_chroma_lr = false;
        int n_planes = seq->mono_chrome ? 1 : 3;
        for (int i = 0; i < n_planes; i++) {
            fh->lr_type[i] = remap_lr_type[br_u(&br, 2)];
            if (fh->lr_type[i] != 0) {
                uses_lr = true;
                if (i > 0) uses_chroma_lr = true;
            }
        }
        if (uses_lr) {
            if (seq->use_128x128_superblock) {
                fh->lr_unit_shift = (uint8_t)br_u(&br, 1) + 1;
            } else {
                fh->lr_unit_shift = (uint8_t)br_u(&br, 1);
                if (fh->lr_unit_shift) fh->lr_unit_shift += (uint8_t)br_u(&br, 1);
            }
            if (seq->subsampling_x && seq->subsampling_y && uses_chroma_lr)
                fh->lr_uv_shift = (uint8_t)br_u(&br, 1);
        }
    }

    /* TX mode */
    fh->tx_mode = fh->coded_lossless ? 0 : (br_u(&br, 1) ? 2 : 1);

    /* Frame reference mode */
    fh->reference_select = frame_is_intra ? 0 : (uint8_t)br_u(&br, 1);

    /* Skip mode params */
    if (!frame_is_intra && fh->reference_select && seq->enable_order_hint) {
        int fwd_idx = -1, bwd_idx = -1;
        int fwd_hint = 0, bwd_hint = 0;
        for (int i = 0; i < 7; i++) {
            int r = fh->ref_frame_idx[i];
            if (!ps->refs[r].valid) continue;
            int rh = ps->refs[r].order_hint;
            int d = get_rel_dist(seq, rh, fh->order_hint);
            if (d < 0) {
                if (fwd_idx < 0 || get_rel_dist(seq, rh, fwd_hint) > 0) { fwd_idx = i; fwd_hint = rh; }
            } else if (d > 0) {
                if (bwd_idx < 0 || get_rel_dist(seq, rh, bwd_hint) < 0) { bwd_idx = i; bwd_hint = rh; }
            }
        }
        bool skip_allowed = (fwd_idx >= 0 && bwd_idx >= 0);
        if (!skip_allowed && fwd_idx >= 0) {
            int second_idx = -1, second_hint = 0;
            for (int i = 0; i < 7; i++) {
                int r = fh->ref_frame_idx[i];
                if (!ps->refs[r].valid) continue;
                int rh = ps->refs[r].order_hint;
                if (get_rel_dist(seq, rh, fwd_hint) < 0) {
                    if (second_idx < 0 || get_rel_dist(seq, rh, second_hint) > 0) { second_idx = i; second_hint = rh; }
                }
            }
            if (second_idx >= 0) skip_allowed = true;
        }
        if (skip_allowed) fh->skip_mode_present = (uint8_t)br_u(&br, 1);
    }

    if (!frame_is_intra && !fh->error_resilient_mode && seq->enable_warped_motion)
        fh->allow_warped_motion = (uint8_t)br_u(&br, 1);

    fh->reduced_tx_set = (uint8_t)br_u(&br, 1);

    /* Global motion params */
    if (!frame_is_intra) {
        const Av1GlobalMotion *prev_gm = NULL;
        if (fh->primary_ref_frame != 7 && ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].valid)
            prev_gm = ps->refs[fh->ref_frame_idx[fh->primary_ref_frame]].gm;
        for (int r = 0; r < 7; r++) {
            uint8_t type = AV1_GM_IDENTITY;
            if (br_u(&br, 1)) {
                if (br_u(&br, 1)) type = AV1_GM_ROTZOOM;
                else type = br_u(&br, 1) ? AV1_GM_TRANSLATION : AV1_GM_AFFINE;
            }
            fh->gm[r].wmtype = type;
            int32_t pmat[6] = { 0, 0, 1 << 16, 0, 0, 1 << 16 };
            if (prev_gm && prev_gm[r].wmtype == type) memcpy(pmat, prev_gm[r].wmmat, sizeof pmat);
            if (type >= AV1_GM_ROTZOOM) {
                fh->gm[r].wmmat[2] = read_global_param(&br, type, 2, pmat[2], fh->allow_high_precision_mv);
                fh->gm[r].wmmat[3] = read_global_param(&br, type, 3, pmat[3], fh->allow_high_precision_mv);
                if (type == AV1_GM_AFFINE) {
                    fh->gm[r].wmmat[4] = read_global_param(&br, type, 4, pmat[4], fh->allow_high_precision_mv);
                    fh->gm[r].wmmat[5] = read_global_param(&br, type, 5, pmat[5], fh->allow_high_precision_mv);
                } else {
                    fh->gm[r].wmmat[4] = -fh->gm[r].wmmat[3];
                    fh->gm[r].wmmat[5] =  fh->gm[r].wmmat[2];
                }
            }
            if (type >= AV1_GM_TRANSLATION) {
                fh->gm[r].wmmat[0] = read_global_param(&br, type, 0, pmat[0], fh->allow_high_precision_mv);
                fh->gm[r].wmmat[1] = read_global_param(&br, type, 1, pmat[1], fh->allow_high_precision_mv);
            }
        }
    }

    /* Film grain params */
    parse_film_grain(&br, ps, fh);

    /* Byte-align to end of frame header (for OBU_FRAME) */
    size_t hdr_bytes = (br.bitpos + 7) >> 3;
    if (header_bytes_out) *header_bytes_out = hdr_bytes;

    fh->valid = !br.err;
    return br.err ? -1 : 0;
}

int av1_parse_tile_group(const Av1FrameHeader *fh, const uint8_t *payload, size_t len,
                         uint32_t base_offset, Av1TileDesc *tiles, int max_tiles) {
    if (!fh || !fh->valid || !payload || !tiles || max_tiles <= 0) return -1;
    int num_tiles = (int)fh->tile_cols * (int)fh->tile_rows;
    if (num_tiles <= 0) return -1;

    Av1Br br;
    br_init(&br, payload, len);
    int tg_start = 0, tg_end = num_tiles - 1;
    if (num_tiles > 1) {
        if (br_u(&br, 1)) { /* tile_start_and_end_present_flag */
            int tile_bits = fh->tile_cols_log2 + fh->tile_rows_log2;
            tg_start = (int)br_u(&br, tile_bits);
            tg_end   = (int)br_u(&br, tile_bits);
        }
    }
    size_t pos = (br.bitpos + 7) >> 3;
    if (br.err || pos > len) return -1;

    int count = 0;
    for (int t = tg_start; t <= tg_end && count < max_tiles; t++) {
        uint32_t tsz;
        if (t == tg_end) {
            if (pos > len) return -1;
            tsz = (uint32_t)(len - pos);
        } else {
            if (pos + fh->tile_size_bytes > len) return -1;
            uint32_t v = 0;
            for (int b = 0; b < fh->tile_size_bytes; b++)
                v |= (uint32_t)payload[pos + (size_t)b] << (8 * b);
            pos += fh->tile_size_bytes;
            tsz = v + 1;
            if (pos + tsz > len) return -1;
        }
        tiles[count].data_offset = base_offset + (uint32_t)pos;
        tiles[count].data_size   = tsz;
        tiles[count].tile_row    = (uint16_t)(t / fh->tile_cols);
        tiles[count].tile_col    = (uint16_t)(t % fh->tile_cols);
        pos += tsz;
        count++;
    }
    return count;
}

void av1_update_ref_slots(Av1ParserState *ps, const Av1FrameHeader *fh) {
    if (!ps || !fh || !fh->valid || fh->show_existing_frame) return;
    for (int i = 0; i < 8; i++) {
        if (fh->refresh_frame_flags & (1u << i)) {
            Av1RefSlotState *r = &ps->refs[i];
            r->valid          = true;
            r->order_hint     = fh->order_hint;
            r->frame_width    = fh->frame_width;
            r->frame_height   = fh->frame_height;
            r->upscaled_width = fh->upscaled_width;
            r->render_width   = fh->render_width;
            r->render_height  = fh->render_height;
            r->seg            = fh->seg;
            memcpy(r->ref_deltas,  fh->ref_deltas,  8);
            memcpy(r->mode_deltas, fh->mode_deltas, 2);
            memcpy(r->gm,          fh->gm,          sizeof r->gm);
            r->fg             = fh->fg;
        }
    }
}
