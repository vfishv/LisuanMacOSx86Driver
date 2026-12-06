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
#define LS_DDM_MAX_MODES 96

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
    uint16_t ddm_idx;     /* index in conn->mode_list.modes, or 0xFFFF for synthesized GOP mode */
} LsDdmMode;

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
    uint8_t   edid[512];
} LsDdmPortInfo;

typedef struct LsDdmProbeResult {
    uint8_t       detected_mask; /* bit 0=DP_A .. bit 3=DP_D */
    uint8_t       connected_count;
    LsDdmPortInfo ports[LS_DDM_MAX_PORTS];
} LsDdmProbeResult;

typedef struct LsDdmCtx LsDdmCtx;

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

/* Per-port DPMS power control (enable=0: sleep/blank, enable=1: wake/re-train). */
int ls_ddm_dpms(LsDdmCtx *ctx, uint32_t port, int enable);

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

#ifdef __cplusplus
}
#endif

#endif /* LS_DDM_GLUE_H */
