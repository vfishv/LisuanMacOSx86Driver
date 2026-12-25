/*
 * ls_ddm_telemetry_fmt.h - Standalone pure-C read-only DP link & DSC/FEC DPCD formatter.
 *
 * Shared verbatim between LsGopFB.kext (XNU freestanding C++17, zero external libc symbols)
 * and host-side offline unit tests (test_dp_telemetry_offline.c).
 *
 * SPDX-License-Identifier: Dual MIT/GPLv2
 */
#ifndef LS_DDM_TELEMETRY_FMT_H
#define LS_DDM_TELEMETRY_FMT_H

#include <stddef.h>
#include <stdint.h>
#include "ls_ddm_glue.h"

#ifdef __cplusplus
extern "C" {
#endif

static inline void ls_tel_app_ch(char *buf, size_t cap, size_t *pos, char ch) {
    if (!buf || !pos || cap == 0u || (*pos + 1u) >= cap) return;
    buf[(*pos)++] = ch;
    buf[*pos] = '\0';
}

static inline void ls_tel_app_str(char *buf, size_t cap, size_t *pos, const char *s) {
    if (!buf || !pos || !s || cap == 0u) return;
    while (*s && (*pos + 1u) < cap) {
        buf[(*pos)++] = *s++;
    }
    buf[*pos] = '\0';
}

static inline void ls_tel_app_u32(char *buf, size_t cap, size_t *pos, uint32_t v) {
    char tmp[12];
    unsigned n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < sizeof(tmp));
    while (n > 0u) {
        ls_tel_app_ch(buf, cap, pos, tmp[--n]);
    }
}

static inline void ls_tel_app_i32(char *buf, size_t cap, size_t *pos, int32_t v) {
    if (v < 0) {
        ls_tel_app_ch(buf, cap, pos, '-');
        uint32_t uv = (uint32_t)(-(v + 1)) + 1u;
        ls_tel_app_u32(buf, cap, pos, uv);
    } else {
        ls_tel_app_u32(buf, cap, pos, (uint32_t)v);
    }
}

static inline void ls_tel_app_hex8(char *buf, size_t cap, size_t *pos, uint8_t v) {
    static const char kHex[] = "0123456789abcdef";
    ls_tel_app_ch(buf, cap, pos, kHex[(v >> 4) & 0xFu]);
    ls_tel_app_ch(buf, cap, pos, kHex[v & 0xFu]);
}

static inline const char *ls_tel_link_rate_name(uint8_t rate) {
    switch (rate) {
        case 0x06u: return "RBR";
        case 0x0au: return "HBR";
        case 0x14u: return "HBR2";
        case 0x1eu: return "HBR3";
        case 0x01u: return "UHBR10";
        case 0x04u: return "UHBR13.5";
        case 0x02u: return "UHBR20";
        default:    return NULL;
    }
}

static inline void ls_tel_app_link(char *buf, size_t cap, size_t *pos, uint8_t rate, uint8_t lanes) {
    if (rate == 0u || lanes == 0u) {
        ls_tel_app_str(buf, cap, pos, "none");
        return;
    }
    const char *name = ls_tel_link_rate_name(rate);
    if (name) {
        ls_tel_app_str(buf, cap, pos, name);
    } else {
        ls_tel_app_str(buf, cap, pos, "0x");
        ls_tel_app_hex8(buf, cap, pos, rate);
    }
    ls_tel_app_ch(buf, cap, pos, 'x');
    ls_tel_app_u32(buf, cap, pos, lanes);
}

static inline const char *ls_tel_color_fmt_name(uint8_t fmt) {
    switch (fmt) {
        case 0u: return "RGB444";
        case 1u: return "YUV444";
        case 2u: return "YUV422";
        case 3u: return "YUV420";
        default: return "UNK";
    }
}

static inline const char *ls_tel_colorimetry_name(uint8_t col) {
    switch (col) {
        case 0u:  return "sRGB";
        case 1u:  return "YCC";
        case 2u:  return "BT601";
        case 3u:  return "BT709";
        case 8u:  return "AdobeRGB";
        case 10u: return "YCC2020";
        case 11u: return "BT2020";
        case 12u: return "DCI-P3";
        case 13u: return "DCI-P3-D65";
        default:  return "OTHER";
    }
}

static inline const char *ls_tel_bpp_inc_name(uint8_t code) {
    switch (code) {
        case 0u: return "1/16";
        case 1u: return "1/8";
        case 2u: return "1/4";
        case 3u: return "1/2";
        case 4u: return "1";
        default: return "?";
    }
}

/* Format per-port active DP link, mode, hblank vs A0 1056 limit, color/HDR, FEC & DSC state.
 * Returns number of characters written (excluding trailing NUL). */
static inline size_t ls_ddm_format_dp_link(const LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS],
                                           char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0u;
    size_t pos = 0u;
    buf[0] = '\0';
    if (!ports) {
        ls_tel_app_str(buf, cap, &pos, "state=offline");
        return pos;
    }

    for (uint32_t i = 0u; i < LS_DDM_MAX_PORTS; i++) {
        const LsDdmLinkTelemetry *t = &ports[i];
        if (i > 0u) ls_tel_app_str(buf, cap, &pos, "; ");
        ls_tel_app_str(buf, cap, &pos, "DP_");
        ls_tel_app_ch(buf, cap, &pos, (char)('A' + (int)i));
        ls_tel_app_ch(buf, cap, &pos, ':');

        if (!t->connected) {
            ls_tel_app_str(buf, cap, &pos, "off");
            continue;
        }

        ls_tel_app_str(buf, cap, &pos, "act=");
        ls_tel_app_link(buf, cap, &pos, t->active_link_rate, t->active_lane_count);
        if (t->policy_link_rate != t->active_link_rate || t->policy_lane_count != t->active_lane_count) {
            ls_tel_app_str(buf, cap, &pos, " pol=");
            ls_tel_app_link(buf, cap, &pos, t->policy_link_rate, t->policy_lane_count);
        }
        ls_tel_app_str(buf, cap, &pos, " max=");
        ls_tel_app_link(buf, cap, &pos, t->max_link_rate, t->max_lane_count);

        if (t->mode_w > 0u && t->mode_h > 0u) {
            ls_tel_app_str(buf, cap, &pos, t->mode_active ? " mode=" : " nat=");
            ls_tel_app_u32(buf, cap, &pos, t->mode_w);
            ls_tel_app_ch(buf, cap, &pos, 'x');
            ls_tel_app_u32(buf, cap, &pos, t->mode_h);
            ls_tel_app_ch(buf, cap, &pos, '@');
            ls_tel_app_u32(buf, cap, &pos, t->mode_hz);
            ls_tel_app_str(buf, cap, &pos, "Hz");
            if (t->mode_pclk_khz > 0u) {
                ls_tel_app_str(buf, cap, &pos, " pclk=");
                ls_tel_app_u32(buf, cap, &pos, t->mode_pclk_khz);
            }
            ls_tel_app_str(buf, cap, &pos, " hb=");
            ls_tel_app_u32(buf, cap, &pos, t->mode_hblank);
            ls_tel_app_ch(buf, cap, &pos, '(');
            int32_t delta = (int32_t)t->mode_hblank - (int32_t)LS_DDM_DSC_MIN_HBLANK;
            if (delta >= 0) ls_tel_app_ch(buf, cap, &pos, '+');
            ls_tel_app_i32(buf, cap, &pos, delta);
            ls_tel_app_ch(buf, cap, &pos, ')');
        }

        ls_tel_app_str(buf, cap, &pos, " out=");
        ls_tel_app_str(buf, cap, &pos, ls_tel_color_fmt_name(t->color_format));
        ls_tel_app_ch(buf, cap, &pos, '/');
        ls_tel_app_u32(buf, cap, &pos, t->bpc);
        ls_tel_app_str(buf, cap, &pos, "bpc/");
        ls_tel_app_str(buf, cap, &pos, ls_tel_colorimetry_name(t->colorimetry));
        ls_tel_app_ch(buf, cap, &pos, '/');
        ls_tel_app_str(buf, cap, &pos, t->range_type ? "CEA" : "VESA");
        if (t->hdr_on) ls_tel_app_str(buf, cap, &pos, "/HDR");
        if (t->vrr_on) ls_tel_app_str(buf, cap, &pos, "/VRR");

        ls_tel_app_str(buf, cap, &pos, " fec=");
        ls_tel_app_u32(buf, cap, &pos, t->fec_on);
        if (t->fec_policy != t->fec_on) {
            ls_tel_app_str(buf, cap, &pos, "(pol=");
            ls_tel_app_u32(buf, cap, &pos, t->fec_policy);
            ls_tel_app_ch(buf, cap, &pos, ')');
        }

        ls_tel_app_str(buf, cap, &pos, " dsc=");
        if (t->dsc_engine >= 0) {
            ls_tel_app_ch(buf, cap, &pos, (char)('A' + (int)t->dsc_engine));
            ls_tel_app_ch(buf, cap, &pos, ':');
            ls_tel_app_u32(buf, cap, &pos, t->dsc_on);
            if (t->dsc_on || t->dsc_policy) {
                ls_tel_app_str(buf, cap, &pos, "(bpp=");
                ls_tel_app_u32(buf, cap, &pos, t->dsc_bpp);
                if (t->dsc_bpp_frac16 != 0u) {
                    ls_tel_app_ch(buf, cap, &pos, '+');
                    ls_tel_app_u32(buf, cap, &pos, t->dsc_bpp_frac16);
                    ls_tel_app_str(buf, cap, &pos, "/16");
                }
                ls_tel_app_str(buf, cap, &pos, ",sl=");
                ls_tel_app_u32(buf, cap, &pos, t->dsc_slice_h);
                ls_tel_app_ch(buf, cap, &pos, 'x');
                ls_tel_app_u32(buf, cap, &pos, t->dsc_slice_v);
                ls_tel_app_ch(buf, cap, &pos, ')');
            }
        } else {
            ls_tel_app_str(buf, cap, &pos, "unbound");
        }
        if (t->dfp_branch) ls_tel_app_str(buf, cap, &pos, " dfp=1");
    }
    return pos;
}

/* Format per-port raw DPCD[0..3], FEC cap (0x90), DSC DPCD[0..15] (0x60..0x6F) & decoded caps.
 * Returns number of characters written (excluding trailing NUL). */
static inline size_t ls_ddm_format_dpcd_dsc(const LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS],
                                            char *buf, size_t cap) {
    static const uint8_t kSliceVals[10] = { 1u, 2u, 4u, 6u, 8u, 10u, 12u, 16u, 20u, 24u };
    static const char *const kFmtNames[5] = { "RGB", "Y444", "S422", "N422", "N420" };
    static const uint8_t kBpcVals[4] = { 8u, 10u, 12u, 16u };

    if (!buf || cap == 0u) return 0u;
    size_t pos = 0u;
    buf[0] = '\0';
    if (!ports) {
        ls_tel_app_str(buf, cap, &pos, "state=offline");
        return pos;
    }

    for (uint32_t i = 0u; i < LS_DDM_MAX_PORTS; i++) {
        const LsDdmLinkTelemetry *t = &ports[i];
        if (i > 0u) ls_tel_app_str(buf, cap, &pos, "; ");
        ls_tel_app_str(buf, cap, &pos, "DP_");
        ls_tel_app_ch(buf, cap, &pos, (char)('A' + (int)i));
        ls_tel_app_ch(buf, cap, &pos, ':');

        if (!t->connected) {
            ls_tel_app_str(buf, cap, &pos, "off");
            continue;
        }

        ls_tel_app_str(buf, cap, &pos, "dpcd=");
        for (uint32_t k = 0u; k < 4u; k++) {
            if (k > 0u) ls_tel_app_ch(buf, cap, &pos, ',');
            ls_tel_app_hex8(buf, cap, &pos, t->dpcd[k]);
        }
        if (t->dpcd_get_failed) ls_tel_app_str(buf, cap, &pos, "(FAIL)");

        ls_tel_app_str(buf, cap, &pos, " fec90=0x");
        ls_tel_app_hex8(buf, cap, &pos, t->fec_capable_raw);
        ls_tel_app_str(buf, cap, &pos, "(cap=");
        ls_tel_app_u32(buf, cap, &pos, t->sink_fec_cap);
        ls_tel_app_ch(buf, cap, &pos, ')');

        ls_tel_app_str(buf, cap, &pos, " dsc60=");
        for (uint32_t k = 0u; k < 16u; k++) {
            ls_tel_app_hex8(buf, cap, &pos, t->dsc_dpcd[k]);
        }
        if (t->dpcd_get_dsc_failed) ls_tel_app_str(buf, cap, &pos, "(partial)");

        ls_tel_app_str(buf, cap, &pos, " dec=");
        if (!t->sink_dsc_cap) {
            ls_tel_app_str(buf, cap, &pos, "none");
            continue;
        }
        ls_tel_app_str(buf, cap, &pos, "v1.");
        ls_tel_app_u32(buf, cap, &pos, t->sink_dsc_ver_minor);
        ls_tel_app_str(buf, cap, &pos, "(sw=");
        ls_tel_app_u32(buf, cap, &pos, t->sink_max_slice_w);
        ls_tel_app_str(buf, cap, &pos, ",sl=");
        int first = 1;
        for (uint32_t b = 0u; b < 10u; b++) {
            if ((t->sink_slice_mask & (1u << b)) == 0u) continue;
            if (!first) ls_tel_app_ch(buf, cap, &pos, '/');
            ls_tel_app_u32(buf, cap, &pos, kSliceVals[b]);
            first = 0;
        }
        if (first) ls_tel_app_ch(buf, cap, &pos, '0');

        ls_tel_app_str(buf, cap, &pos, ",bpc=");
        first = 1;
        for (uint32_t b = 0u; b < 4u; b++) {
            if ((t->sink_bpc_mask & (1u << b)) == 0u) continue;
            if (!first) ls_tel_app_ch(buf, cap, &pos, '/');
            ls_tel_app_u32(buf, cap, &pos, kBpcVals[b]);
            first = 0;
        }
        if (first) ls_tel_app_ch(buf, cap, &pos, '0');

        ls_tel_app_str(buf, cap, &pos, ",fmt=");
        first = 1;
        for (uint32_t b = 0u; b < 5u; b++) {
            if ((t->sink_fmt_mask & (1u << b)) == 0u) continue;
            if (!first) ls_tel_app_ch(buf, cap, &pos, '/');
            ls_tel_app_str(buf, cap, &pos, kFmtNames[b]);
            first = 0;
        }
        if (first) ls_tel_app_str(buf, cap, &pos, "none");

        ls_tel_app_str(buf, cap, &pos, ",lb=");
        ls_tel_app_u32(buf, cap, &pos, t->sink_linebuf_depth);
        ls_tel_app_str(buf, cap, &pos, ",rc=");
        ls_tel_app_u32(buf, cap, &pos, t->sink_rc_buf_kb);
        ls_tel_app_str(buf, cap, &pos, "KB,mps=");
        ls_tel_app_u32(buf, cap, &pos, t->sink_mps_mode0);
        ls_tel_app_ch(buf, cap, &pos, '/');
        ls_tel_app_u32(buf, cap, &pos, t->sink_mps_mode1);
        ls_tel_app_str(buf, cap, &pos, ",bp=");
        ls_tel_app_u32(buf, cap, &pos, t->sink_block_pred);
        ls_tel_app_str(buf, cap, &pos, ",inc=");
        ls_tel_app_str(buf, cap, &pos, ls_tel_bpp_inc_name(t->sink_bpp_inc_code));
        ls_tel_app_ch(buf, cap, &pos, ')');
    }
    return pos;
}

#ifdef __cplusplus
}
#endif

#endif /* LS_DDM_TELEMETRY_FMT_H */
