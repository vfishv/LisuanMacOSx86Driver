/*
 * test_dp_telemetry_offline.c - Host-side offline unit tests for LsGopFB 1.2.33
 * read-only DP link & DSC/FEC DPCD telemetry formatter (ls_ddm_telemetry_fmt.h).
 *
 * Build & run:
 *   clang -Wall -Wextra -Werror -std=c11 -O2 -I. test_dp_telemetry_offline.c -o build/test_dp_telemetry_offline
 *   ./build/test_dp_telemetry_offline
 *
 * SPDX-License-Identifier: Dual MIT/GPLv2
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ls_ddm_telemetry_fmt.h"

static void check_substr(const char *hay, const char *needle, const char *ctx) {
    if (!strstr(hay, needle)) {
        fprintf(stderr, "FAIL [%s]: expected substring '%s' in:\n  %s\n", ctx, needle, hay);
        exit(1);
    }
}

static void test_null_and_truncation(void) {
    char buf[16];
    assert(ls_ddm_format_dp_link(NULL, NULL, 16) == 0u);
    assert(ls_ddm_format_dp_link(NULL, buf, 0) == 0u);
    assert(ls_ddm_format_dpcd_dsc(NULL, NULL, 16) == 0u);
    assert(ls_ddm_format_dpcd_dsc(NULL, buf, 0) == 0u);

    size_t n1 = ls_ddm_format_dp_link(NULL, buf, sizeof(buf));
    assert(strcmp(buf, "state=offline") == 0 && n1 == strlen(buf));
    size_t n2 = ls_ddm_format_dpcd_dsc(NULL, buf, sizeof(buf));
    assert(strcmp(buf, "state=offline") == 0 && n2 == strlen(buf));

    /* Canary boundary check for tight truncation capacities */
    LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS];
    memset(ports, 0, sizeof(ports));
    ports[0].connected = 1u;
    ports[0].active_link_rate = 0x1eu;
    ports[0].active_lane_count = 4u;
    ports[0].dsc_engine = 0;

    const size_t caps[] = { 1u, 2u, 5u, 12u, 32u, 64u };
    for (size_t ci = 0; ci < sizeof(caps) / sizeof(caps[0]); ci++) {
        size_t cap = caps[ci];
        unsigned char raw[80];
        memset(raw, 0xA5, sizeof(raw));
        size_t w1 = ls_ddm_format_dp_link(ports, (char *)raw, cap);
        assert(w1 < cap);
        assert(raw[w1] == '\0');
        for (size_t k = cap; k < sizeof(raw); k++) assert(raw[k] == 0xA5);

        memset(raw, 0x5A, sizeof(raw));
        size_t w2 = ls_ddm_format_dpcd_dsc(ports, (char *)raw, cap);
        assert(w2 < cap);
        assert(raw[w2] == '\0');
        for (size_t k = cap; k < sizeof(raw); k++) assert(raw[k] == 0x5A);
    }
}

static void test_all_disconnected(void) {
    LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS];
    memset(ports, 0, sizeof(ports));
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) {
        ports[i].port = (uint8_t)i;
        ports[i].dsc_engine = -1;
    }

    char lbuf[256], dbuf[256];
    size_t ln = ls_ddm_format_dp_link(ports, lbuf, sizeof(lbuf));
    size_t dn = ls_ddm_format_dpcd_dsc(ports, dbuf, sizeof(dbuf));
    assert(ln == strlen(lbuf) && strcmp(lbuf, "DP_A:off; DP_B:off; DP_C:off; DP_D:off") == 0);
    assert(dn == strlen(dbuf) && strcmp(dbuf, "DP_A:off; DP_B:off; DP_C:off; DP_D:off") == 0);
}

static void test_dual_monitor_hdr_and_dsc(void) {
    LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS];
    memset(ports, 0, sizeof(ports));
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) {
        ports[i].port = (uint8_t)i;
        ports[i].dsc_engine = -1;
    }

    /* DP_A: 2560x1440@60Hz 8-bit SDR on HBR2x4, DSC_A bound but OFF, sink has no DSC */
    ports[0].connected         = 1u;
    ports[0].dpcd[0]           = 0x12u;
    ports[0].dpcd[1]           = 0x14u;
    ports[0].dpcd[2]           = 0xc4u;
    ports[0].dpcd[3]           = 0x01u;
    ports[0].max_link_rate     = 0x14u;
    ports[0].max_lane_count    = 4u;
    ports[0].policy_link_rate  = 0x14u;
    ports[0].policy_lane_count = 4u;
    ports[0].active_link_rate  = 0x14u;
    ports[0].active_lane_count = 4u;
    ports[0].mode_active       = 1u;
    ports[0].mode_w            = 2560u;
    ports[0].mode_h            = 1440u;
    ports[0].mode_hz           = 60u;
    ports[0].mode_hblank       = 160u;
    ports[0].mode_pclk_khz     = 241500u;
    ports[0].color_format      = 0u; /* RGB444 */
    ports[0].bpc               = 8u;
    ports[0].colorimetry       = 0u; /* sRGB */
    ports[0].range_type        = 0u; /* VESA */
    ports[0].dsc_engine        = 0;  /* DSC_A */

    /* DP_C: Active DSC 1.2b + FEC + VRR on DSC_B with hblank >= 1056 */
    ports[2].connected         = 1u;
    ports[2].dfp_branch        = 1u;
    ports[2].dpcd[0]           = 0x14u;
    ports[2].dpcd[1]           = 0x1eu;
    ports[2].dpcd[2]           = 0xc4u;
    ports[2].dpcd[3]           = 0x01u;
    ports[2].fec_capable_raw   = 0x01u;
    ports[2].dsc_dpcd[0]       = 0x01u;
    ports[2].dsc_dpcd[1]       = 0x12u;
    ports[2].sink_fec_cap      = 1u;
    ports[2].sink_dsc_cap      = 1u;
    ports[2].sink_dsc_ver_minor = 2u;
    ports[2].sink_max_slice_w  = 5120u;
    ports[2].sink_slice_mask   = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 4); /* 1/2/4/8 */
    ports[2].sink_bpc_mask     = (1u << 0) | (1u << 1) | (1u << 2); /* 8/10/12 */
    ports[2].sink_fmt_mask     = (1u << 0) | (1u << 1) | (1u << 3); /* RGB/Y444/N422 */
    ports[2].sink_linebuf_depth = 13u;
    ports[2].sink_rc_buf_kb    = 64u;
    ports[2].sink_mps_mode0    = 400u;
    ports[2].sink_mps_mode1    = 400u;
    ports[2].sink_block_pred   = 1u;
    ports[2].sink_bpp_inc_code = 0u; /* 1/16 */
    ports[2].max_link_rate     = 0x1eu;
    ports[2].max_lane_count    = 4u;
    ports[2].policy_link_rate  = 0x1eu;
    ports[2].policy_lane_count = 4u;
    ports[2].active_link_rate  = 0x1eu;
    ports[2].active_lane_count = 4u;
    ports[2].mode_active       = 1u;
    ports[2].mode_w            = 3840u;
    ports[2].mode_h            = 2160u;
    ports[2].mode_hz           = 120u;
    ports[2].mode_hblank       = 1120u; /* +64 above 1056 */
    ports[2].mode_pclk_khz     = 1330000u;
    ports[2].color_format      = 0u;
    ports[2].bpc               = 10u;
    ports[2].colorimetry       = 11u; /* BT2020 */
    ports[2].range_type        = 0u;
    ports[2].hdr_on            = 1u;
    ports[2].vrr_on            = 1u;
    ports[2].fec_policy        = 1u;
    ports[2].fec_on            = 1u;
    ports[2].dsc_engine        = 1; /* DSC_B */
    ports[2].dsc_policy        = 1u;
    ports[2].dsc_on            = 1u;
    ports[2].dsc_bpp           = 12u;
    ports[2].dsc_bpp_frac16    = 8u; /* 12.5 bpp */
    ports[2].dsc_slice_h       = 4u;
    ports[2].dsc_slice_v       = 1u;

    /* DP_D: Dell U2725QE 4K@60Hz 10-bit HDR10 on HBR3x4, unbound DSC engine, hb=160 (-896) */
    ports[3].connected         = 1u;
    ports[3].dpcd[0]           = 0x14u;
    ports[3].dpcd[1]           = 0x1eu;
    ports[3].dpcd[2]           = 0xc4u;
    ports[3].dpcd[3]           = 0x01u;
    ports[3].fec_capable_raw   = 0x01u;
    ports[3].dsc_dpcd[0]       = 0x01u;
    ports[3].dsc_dpcd[1]       = 0x12u;
    ports[3].sink_fec_cap      = 1u;
    ports[3].sink_dsc_cap      = 1u;
    ports[3].sink_dsc_ver_minor = 2u;
    ports[3].sink_max_slice_w  = 5120u;
    ports[3].sink_slice_mask   = (1u << 0) | (1u << 1) | (1u << 2); /* 1/2/4 */
    ports[3].sink_bpc_mask     = (1u << 0) | (1u << 1); /* 8/10 */
    ports[3].sink_fmt_mask     = (1u << 0); /* RGB */
    ports[3].sink_linebuf_depth = 13u;
    ports[3].sink_rc_buf_kb    = 16u;
    ports[3].sink_mps_mode0    = 600u;
    ports[3].sink_mps_mode1    = 340u;
    ports[3].sink_block_pred   = 1u;
    ports[3].sink_bpp_inc_code = 1u; /* 1/8 */
    ports[3].max_link_rate     = 0x1eu;
    ports[3].max_lane_count    = 4u;
    ports[3].policy_link_rate  = 0x1eu;
    ports[3].policy_lane_count = 4u;
    ports[3].active_link_rate  = 0x1eu;
    ports[3].active_lane_count = 4u;
    ports[3].mode_active       = 1u;
    ports[3].mode_w            = 3840u;
    ports[3].mode_h            = 2160u;
    ports[3].mode_hz           = 60u;
    ports[3].mode_hblank       = 160u; /* -896 below 1056 */
    ports[3].mode_pclk_khz     = 533250u;
    ports[3].color_format      = 0u;
    ports[3].bpc               = 10u;
    ports[3].colorimetry       = 11u;
    ports[3].range_type        = 0u;
    ports[3].hdr_on            = 1u;
    ports[3].dsc_engine        = -1;

    char lbuf[1024], dbuf[1536];
    size_t ln = ls_ddm_format_dp_link(ports, lbuf, sizeof(lbuf));
    size_t dn = ls_ddm_format_dpcd_dsc(ports, dbuf, sizeof(dbuf));
    assert(ln == strlen(lbuf) && ln < sizeof(lbuf) - 1u);
    assert(dn == strlen(dbuf) && dn < sizeof(dbuf) - 1u);

    check_substr(lbuf, "DP_A:act=HBR2x4 max=HBR2x4 mode=2560x1440@60Hz pclk=241500 hb=160(-896) out=RGB444/8bpc/sRGB/VESA fec=0 dsc=A:0", "DP_A link");
    check_substr(lbuf, "DP_B:off", "DP_B off");
    check_substr(lbuf, "DP_C:act=HBR3x4 max=HBR3x4 mode=3840x2160@120Hz pclk=1330000 hb=1120(+64) out=RGB444/10bpc/BT2020/VESA/HDR/VRR fec=1 dsc=B:1(bpp=12+8/16,sl=4x1) dfp=1", "DP_C DSC");
    check_substr(lbuf, "DP_D:act=HBR3x4 max=HBR3x4 mode=3840x2160@60Hz pclk=533250 hb=160(-896) out=RGB444/10bpc/BT2020/VESA/HDR fec=0 dsc=unbound", "DP_D HDR");

    check_substr(dbuf, "DP_A:dpcd=12,14,c4,01 fec90=0x00(cap=0) dsc60=00000000000000000000000000000000 dec=none", "DP_A dpcd");
    check_substr(dbuf, "DP_C:dpcd=14,1e,c4,01 fec90=0x01(cap=1) dsc60=01120000000000000000000000000000 dec=v1.2(sw=5120,sl=1/2/4/8,bpc=8/10/12,fmt=RGB/Y444/N422,lb=13,rc=64KB,mps=400/400,bp=1,inc=1/16)", "DP_C dpcd");
    check_substr(dbuf, "DP_D:dpcd=14,1e,c4,01 fec90=0x01(cap=1) dsc60=01120000000000000000000000000000 dec=v1.2(sw=5120,sl=1/2/4,bpc=8/10,fmt=RGB,lb=13,rc=16KB,mps=600/340,bp=1,inc=1/8)", "DP_D dpcd");

    printf("Sample dp_link  (%zu B):\n  %s\n", ln, lbuf);
    printf("Sample dpcd_dsc (%zu B):\n  %s\n", dn, dbuf);
}

static void test_untrained_and_dpcd_fail(void) {
    LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS];
    memset(ports, 0, sizeof(ports));
    for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) ports[i].dsc_engine = -1;

    ports[1].connected           = 1u;
    ports[1].dpcd_get_failed     = 1u;
    ports[1].dpcd_get_dsc_failed = 1u;
    ports[1].max_link_rate       = 0x1eu;
    ports[1].max_lane_count      = 4u;
    ports[1].policy_link_rate    = 0x14u;
    ports[1].policy_lane_count   = 4u;
    ports[1].active_link_rate    = 0u; /* not yet trained by DDM */
    ports[1].active_lane_count   = 0u;
    ports[1].mode_active         = 0u; /* native mode only */
    ports[1].mode_w              = 3840u;
    ports[1].mode_h              = 2160u;
    ports[1].mode_hz             = 120u;
    ports[1].mode_hblank         = 560u; /* -496 below 1056 */
    ports[1].color_format        = 2u;   /* YUV422 */
    ports[1].bpc                 = 8u;
    ports[1].range_type          = 1u;   /* CEA */
    ports[1].fec_policy          = 1u;
    ports[1].fec_on              = 0u;

    char lbuf[1024], dbuf[1536];
    ls_ddm_format_dp_link(ports, lbuf, sizeof(lbuf));
    ls_ddm_format_dpcd_dsc(ports, dbuf, sizeof(dbuf));

    check_substr(lbuf, "DP_B:act=none pol=HBR2x4 max=HBR3x4 nat=3840x2160@120Hz hb=560(-496) out=YUV422/8bpc/sRGB/CEA fec=0(pol=1) dsc=unbound", "untrained link");
    check_substr(dbuf, "DP_B:dpcd=00,00,00,00(FAIL) fec90=0x00(cap=0) dsc60=00000000000000000000000000000000(partial) dec=none", "dpcd fail");
}

int main(void) {
    test_null_and_truncation();
    test_all_disconnected();
    test_dual_monitor_hdr_and_dsc();
    test_untrained_and_dpcd_fail();
    printf("test_dp_telemetry_offline: ALL 4 SUITES PASS\n");
    return 0;
}
