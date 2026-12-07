/*
 * ls_ddm_glue.h - Persistent XNU kernel bridge for Lisuan G100 OS-agnostic DDM display engine.
 *
 * Supports:
 *   - Zero-CRTC-write SW init & 4-port DP detection (DP_A..DP_D)
 *   - Full EDID/DisplayID mode list extraction with detailed VESA timings
 *   - Per-port atomic modesetting (CRTC + PLNS primary plane + DP encoder + PLL + Link Training)
 *   - Per-port DPMS sleep / wake
 *   - HPD hotplug polling & short-pulse IRQ_HPD link maintenance
 *
 * SPDX-License-Identifier: Dual MIT/GPLv2
 */
#ifndef LS_DDM_GLUE_H
#define LS_DDM_GLUE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_DDM_MAX_PORTS 4
#define LS_DDM_MAX_MODES 128

typedef struct LsDdmMode {
    uint32_t clock_khz;
    uint16_t hdisplay;
    uint16_t hsync_start;
    uint16_t hsync_end;
    uint16_t htotal;
    uint16_t vdisplay;
    uint16_t vsync_start;
    uint16_t vsync_end;
    uint16_t vtotal;
    uint32_t flags;       /* DISP_MODE_FLAG_* */
    uint16_t vrefresh;    /* Hz */
    uint8_t  preferred;   /* 1 if DISP_MODE_TYPE_PREFERRED */
    uint8_t  hsync_pos;   /* 1 if +hsync */
    uint8_t  vsync_pos;   /* 1 if +vsync */
    uint8_t  bpc10;       /* 1 if mode supports RGB444 10-bpc (DISP_COLOR_DEPTH_10) */
    uint8_t  is_vrr;      /* 1.2.12: 1 for dedicated VRR twin mode (vbe > 0), 0 for fixed refresh mode */
    uint8_t  is_hdr;      /* 1.2.14: 1 for HDR10 (PQ/ST2084 + BT.2020 10-bpc) twin mode, 0 for SDR */
    uint16_t ddm_idx;     /* index in conn->mode_list.modes, or 0xFFFF for synthesized GOP mode */
} LsDdmMode;

typedef struct LsDdmHdrStaticMeta {
    uint8_t  eotf;        /* 0=SDR (DISP_EOTF_TRADITIONAL_GAMMA_SDR), 2=ST2084 (DISP_EOTF_SMPTE_ST2084) */
    uint8_t  valid;       /* 1 if mastering primaries/luminance below are populated from OS */
    uint16_t primary_x[3]; /* CIE 1931 primaries x in 0.00002 units (0..50000) */
    uint16_t primary_y[3]; /* CIE 1931 primaries y in 0.00002 units (0..50000) */
    uint16_t white_x;      /* CIE 1931 white point x in 0.00002 units */
    uint16_t white_y;      /* CIE 1931 white point y in 0.00002 units */
    uint16_t max_lum;      /* max display mastering luminance (1 cd/m^2) */
    uint16_t min_lum;      /* min display mastering luminance (0.0001 cd/m^2) */
    uint16_t max_cll;      /* MaxCLL (1 cd/m^2) */
    uint16_t max_fall;     /* MaxFALL (1 cd/m^2) */
} LsDdmHdrStaticMeta;

typedef struct LsDdmPortInfo {
    uint8_t   connected;
    uint8_t   edid_blocks;
    uint16_t  mode_count;
    uint16_t  native_w;
    uint16_t  native_h;
    uint16_t  native_hz;
    uint32_t  native_clock_khz;
    uint16_t  edid_mfg;
    uint16_t  edid_prod;
    uint8_t   width_cm;
    uint8_t   height_cm;
    uint8_t   vrr_dpcd_support;  /* 1 if DPCD[0x0007] bit 6 (DP_MSA_TIMING_PAR_IGNORED) */
    uint8_t   vrr_supported;     /* 1 if vrr_dpcd_support && vrr_min_hz > 0 && vrr_max_hz > vrr_min_hz */
    uint16_t  vrr_min_hz;        /* EDID monitor_range.min_vfreq */
    uint16_t  vrr_max_hz;        /* EDID monitor_range.max_vfreq */
    uint8_t   hdr_eotf_mask;     /* 1.2.14: CTA-861 Ext 0x06 EOTF bitmask (bit 2 = SMPTE ST 2084 / PQ) */
    uint8_t   hdr_st2084_cap;    /* 1.2.14: 1 if EDID advertises SMPTE ST 2084 / HDR10 */
    uint8_t   hdr_max_lum_code;  /* 1.2.14: CTA-861 Ext 0x06 Desired Content Max Luminance code */
    uint8_t   hdr_max_fall_code; /* 1.2.14: CTA-861 Ext 0x06 Desired Content Max Frame-average Luminance code */
    uint16_t  hdr_edid_max_nits; /* 1.2.14: decoded 50 * 2^(hdr_max_lum_code / 32) cd/m^2 */
    uint8_t   edid[512];
} LsDdmPortInfo;

typedef struct LsDdmProbeResult {
    uint8_t       detected_mask; /* bit 0=DP_A .. bit 3=DP_D */
    uint8_t       connected_count;
    LsDdmPortInfo ports[LS_DDM_MAX_PORTS];
} LsDdmProbeResult;

typedef struct LsDdmCtx LsDdmCtx;

/* 1.2.17 Control DDM glue verbosity (0=DDM_ERROR & hard failures only default, 1=full verbose). */
void ls_ddm_set_verbose(int verbose);

/* Create persistent DDM context (disp_device_sw_init only — ZERO hardware writes!) */
LsDdmCtx *ls_ddm_create(volatile uint8_t *mmio, uint32_t mmio_len);
void      ls_ddm_destroy(LsDdmCtx *ctx);

/* Detect connectors (port_mask: bit 0=DP_A .. bit 3=DP_D; e.g. 0x0F for all 4).
 * Reads HPD + DPCD + EDID over DP AUX only (ZERO CRTC/PLL/PHY writes). */
int ls_ddm_detect_ports(LsDdmCtx *ctx, uint8_t port_mask, LsDdmProbeResult *out);

/* Extract filtered progressive modes (<= max_w x max_h, <= max_fb_bytes) for a detected port.
 * Returns number of modes written into modes_out (up to max_modes). */
uint32_t ls_ddm_get_port_modes(LsDdmCtx *ctx, uint32_t port,
                               LsDdmMode *modes_out, uint32_t max_modes,
                               uint32_t max_w, uint32_t max_h, uint64_t max_fb_bytes);

/* Per-port atomic hardware modeset: programs ONLY `port` (CRTC + PLNS + DP Encoder + PLL + LT).
 * NEVER touches other ports. Re-arms Epl0_Sw_Flip_En for atomic page flipping.
 * bpc: 8 (X8R8G8B8, 8 bpc) or 10 (X2R10G10B10, 10 bpc). */
int ls_ddm_set_mode(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                    uint64_t fb_vram_off, uint32_t fb_pitch, uint8_t bpc);

/* 1.2.14 HDR10-aware per-port atomic hardware modeset.
 * Grounded in disp_crtc.c:398-409, disp_dp_encoder.c:89-95,303-312,685-710,774-843,883-891,2090,
 *             disp_hdmi_encoder.c:547-582,620-652:
 *   hdr_enable=1: forces 10 bpc (X2R10G10B10), DISP_COLORIMETRY_RGB_BT2020, VESA full range,
 *                 MSA MISC1[6]=1 (msa_ref_vsc), DP VSC SDP (BT.2020 RGB 10 bpc) +
 *                 DP DRM InfoFrame SDP (0x87 v1.3, EOTF=2 ST2084, Static Metadata Type 1).
 *   hdr_enable=0: sets DISP_COLORIMETRY_SRGB, hdr_mode=0, EOTF=0 SDR DRM InfoFrame (clean HDR exit). */
int ls_ddm_set_mode_hdr(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                        uint64_t fb_vram_off, uint32_t fb_pitch, uint8_t bpc,
                        int hdr_enable, const LsDdmHdrStaticMeta *hdr_meta);

/* 1.2.14 Zero-flicker live DP DRM InfoFrame SDP update while HDR10 is active.
 * Writes Reg_Dpt_Reg10..Reg18 + Reg_Dpt_Reg0d into an alternate SDP FIFO slot in the active group
 * and clears the previous DRM slot; never blanks, never touches VSC SDP or DP Link Training. */
int ls_ddm_update_hdr_sdp(LsDdmCtx *ctx, uint32_t port, const LsDdmHdrStaticMeta *hdr_meta);

/* Per-port DPMS power control (enable=0: sleep/blank, enable=1: wake/re-train). */
int ls_ddm_dpms(LsDdmCtx *ctx, uint32_t port, int enable);

/* 1.2.20 Phase 1 S3 cold hardware resume (gf_kms.c:2744-2753 gf_kms_resume -> disp_device.c:173-221):
 * Runs display_device_hw_init() (register unlock + DHI + 4x CRTC/Encoder + HAU Codec), preserves
 * VESA/CEA range_type & FreeSync preferences, and refreshes cached init/SDP-slot flags after D3cold. */
int ls_ddm_resume_hw(LsDdmCtx *ctx);

/* Read current HPD state for all 4 DP ports (zero writes).
 * hpd_states[i]: 0=unplugged, 1=plugged, 2=IRQ_HPD event. Returns bitmask of connected ports. */
uint8_t ls_ddm_poll_hpd(LsDdmCtx *ctx, uint8_t hpd_states[LS_DDM_MAX_PORTS]);

/* Handle short-pulse IRQ_HPD (link maintenance / re-training) on a single port. */
int ls_ddm_irq_hpd(LsDdmCtx *ctx, uint32_t port);

/* Program per-port 256-entry 10-bit hardware CRTC Gamma LUT (disp_pipe_set_lut + Gam_Sw_Flip_Trig).
 * enable=1 programs r10/g10/b10 (0..1023 each); enable=0 bypasses hardware gamma. */
int ls_ddm_set_gamma(LsDdmCtx *ctx, uint32_t port,
                     const uint16_t *r10, const uint16_t *g10, const uint16_t *b10,
                     int enable);

/* 1.2.10 Enable or disable DP Adaptive-Sync / FreeSync (VRR) on a port.
 * Grounded in disp_dp_encoder.c:846-881, disp_encoder.c:188-206, disp_dp_connector.c:990-1012:
 *   enable=1: writes DPCD 0x107 bit 7 (DP_MSA_TIMING_PAR_IGNORE_EN), SR_2A/2B (Max_Linsert + Dynfr_En=1),
 *             DPT_REG0 (Adaptive_En=1, Spec_Version=0, Pos=0); returns programmed Max_Linsert in *linsert_out.
 *   enable=0: clears Dynfr_En=0, Adaptive_En=0, and DPCD 0x107 bit 7. */
int ls_ddm_set_freesync(LsDdmCtx *ctx, uint32_t port, const LsDdmMode *mode,
                        int enable, uint32_t *linsert_out);

/* 1.2.15 Program Lisuan 7G100 GPU-side HDAudio (HAU) ELD FIFO, pin sense, DP encoder audio regs,
 * and 2ch ASP 8-slot map (0x01010101) for a DP port.
 * Grounded in disp_codec.c:242-292, disp_dp_encoder.c:1016-1058,1771, gf_kms_dm.c:87,218-245. */
int ls_ddm_set_audio(LsDdmCtx *ctx, uint32_t port, int enable);

/* 1.2.16 Live DP MSA MISC0[3] dynamic range control (zero blanking / zero link retrain).
 * cea_limited=0: DISP_RANGE_TYPE_VESA (RGB Full Range 0..255 / 0..1023, MISC0[3]=0, default).
 * cea_limited=1: DISP_RANGE_TYPE_CEA  (RGB Limited Range 16..235 / 64..940, MISC0[3]=1).
 * Grounded in disp_dp_encoder.c:95,310,2090, disp_pipe.c:751-795, DP_register.h:1143-1148. */
int ls_ddm_set_dp_range(LsDdmCtx *ctx, uint32_t port, int cea_limited);

#ifdef __cplusplus
}
#endif

#endif /* LS_DDM_GLUE_H */
