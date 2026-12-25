/*
 * LsGopFB v1.2.30 - Multi-head macOS 15/26 IOFramebuffer for Lisuan 7G100 (4c54:5006).
 *
 * Adapted from NullMoth Systems NMGopFB (kexts/NMGopFB/gopfb.cpp, nm_gopfb.h)
 *   Copyright (c) 2026 NullMoth Systems.
 *   SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Uses Lisuan's official OS-agnostic DDM display engine (Dual MIT/GPLv2) for:
 *   - 4-port DP detection (DP_A..DP_D) & EDID/DisplayID mode parsing
 *   - Per-port native modesetting (CRTC + PLNS + PLL + DP Link Training) & HiDPI V2 timings
 *   - Per-port DPMS sleep / wake
 *   - 1 Hz HPD hotplug & short-pulse IRQ_HPD link maintenance + Display Sleep hotplug wake
 *   - Pre-reserved idle Head 1 at boot so single-display boots hotplug a 2nd monitor on any DP port
 *   - Non-UEFI-GOP secondary GPU bringup (when UEFI console is on AMD/iGPU): cold DPE PHY init +
 *     idle Head 0/1 hotplug so monitors moved from AMD to 7G100 light up immediately
 *   - Per-head hardware cursor plane (DISP_CURSOR_PLANE, debug.lsgopfb_hwcursor)
 *   - DP Adaptive-Sync / FreeSync VRR (kIORangeSupportsVRR + kIOFBVariableRefreshRate, default OFF)
 *   - DP HDR10 static metadata output (BT.2020/BT.2100 10-bpc VSC SDP + DRM InfoFrame SDP + kIOFBHDRMetaDataAttribute)
 *   - DP / HDMI GPU-side HDAudio (HAU) ELD FIFO + PinSense + DP encoder audio wiring for LsAudio
 *
 * Safety boot-args:
 *   -lsgopfboff      : decline completely
 *   -lsnogopoff      : decline if UEFI GOP console is not on 7G100 (1.2.22 legacy behavior)
 *   -lsmodesetoff    : disable hardware modesetting (stay on boot GOP resolution)
 *   -lshpdoff        : disable 1 Hz DP hotplug poller
 *   -lshpdwakeoff    : disable Display Sleep hotplug wake via IODisplayWrangler
 *   -lsdpmsoff       : disable hardware DPMS sleep/wake register writes
 *   -lsdualoff       : single-head mode only
 *   -lsnoreservehead : do not pre-spawn an idle Head 1 on single-monitor boot
 *   -lsflipoff       : single-buffer mode only
 *   -lshwcursoroff   : disable hardware cursor plane completely
 *   -lsvrroff        : disable DP Adaptive-Sync / FreeSync VRR capability & writes completely
 *   -lshdroff        : disable DP HDR10 capability advertising, modes & SDP output completely
 *   -lsaudiooff      : disable GPU-side HAU/ELD DP audio programming completely
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOCommandGate.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/ndrvsupport/IOMacOSVideo.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/version.h>
#include <mach/kmod.h>
#include <sys/sysctl.h>
#include "ls_ddm_glue.h"
#include "ls_ddm_telemetry_fmt.h"

static int gLsFbVerbose = 0;
#define LSFB_ERR(fmt, ...) IOLog("LsGopFB: " fmt "\n", ##__VA_ARGS__)
#define LSFB_LOG(fmt, ...) do { if (gLsFbVerbose) IOLog("LsGopFB: " fmt "\n", ##__VA_ARGS__); } while (0)

static int    gLsGopVsyncFlip       = 1;  /* RW sysctl debug.lsgopfb_vsync_flip (0 = immediate 1.2.2 behavior) */
static int    gLsGopHwCursor        = 1;  /* RW sysctl debug.lsgopfb_hwcursor (1 = default on, 0 = software cursor) */
static int    gLsGopHpdWake         = 1;  /* RW sysctl debug.lsgopfb_hpd_wake (1 = wake display on HPD replug) */
static int    gLsGopGamma           = 1;  /* RW sysctl debug.lsgopfb_gamma (1 = HW CRTC Gamma LUT on, 0 = live bypass) */
static int    gLsGopSr2fBoot        = -1; /* RO sysctl debug.lsgopfb_sr2f_boot (raw UEFI SR_2F byte on head 0) */
static int    gLsGopVrrOn           = 0;  /* RW sysctl debug.lsgopfb_vrr (1.2.10 default 0 = fixed refresh at boot) */
static int    gLsGopVrrCap          = 0;  /* RO sysctl debug.lsgopfb_vrr_cap (head 0 DPCD+EDID VRR capability) */
static int    gLsGopVrrDpcd         = 0;  /* RO sysctl debug.lsgopfb_vrr_dpcd (head 0 DPCD[0x07] bit 6) */
static int    gLsGopVrrMinHz        = 0;  /* RO sysctl debug.lsgopfb_vrr_min_hz */
static int    gLsGopVrrMaxHz        = 0;  /* RO sysctl debug.lsgopfb_vrr_max_hz */
static int    gLsGopVrrLinsert      = 0;  /* RO sysctl debug.lsgopfb_vrr_linsert (programmed SR_2A/2B Max_Linsert) */
static SInt64 gCntFlipWaits         = 0;  /* RO sysctl debug.lsgopfb_flip_waits */
static SInt64 gCntFlipWaitTimeouts  = 0;  /* RO sysctl debug.lsgopfb_flip_wait_timeouts */
static SInt64 gCntVblLocks          = 0;  /* RO sysctl debug.lsgopfb_vbl_locks */
static SInt64 gCntHwCursorImgs      = 0;  /* RO sysctl debug.lsgopfb_hwcursor_imgs */
static SInt64 gCntHwCursorMoves     = 0;  /* RO sysctl debug.lsgopfb_hwcursor_moves */
static SInt64 gCntHwCursorFallbacks = 0;  /* RO sysctl debug.lsgopfb_hwcursor_fallbacks */
static SInt64 gCntHpdWakes          = 0;  /* RO sysctl debug.lsgopfb_hpd_wakes */
static SInt64 gCntGammaCalls        = 0;  /* RO sysctl debug.lsgopfb_gamma_calls */
static SInt64 gCntGammaBlackIgnored = 0;  /* RO sysctl debug.lsgopfb_gamma_black_ignored */
static int    gLsGopHdrOn           = 0;  /* RW sysctl debug.lsgopfb_hdr (1.2.14 default 0 = SDR at boot) */
static int    gLsGopHdrCap          = 0;  /* RO sysctl debug.lsgopfb_hdr_cap (head 0 EDID ST 2084 cap) */
static int    gLsGopHdrEotf         = 0;  /* RO sysctl debug.lsgopfb_hdr_eotf (head 0 CTA Ext 0x06 EOTF mask) */
static int    gLsGopHdrEdidNits     = 0;  /* RO sysctl debug.lsgopfb_hdr_edid_nits (decoded EDID max cd/m^2) */
static int    gLsGopHdrActive       = 0;  /* RO sysctl debug.lsgopfb_hdr_active (1 = DP VSC+DRM HDR10 live) */
static int    gLsGopHdrMaxNits      = 0;  /* RO sysctl debug.lsgopfb_hdr_max_nits (active mastering max nits) */
static int    gLsGopHdrCll          = 0;  /* RO sysctl debug.lsgopfb_hdr_cll (active MaxCLL cd/m^2) */
static int    gLsGopHdrFall         = 0;  /* RO sysctl debug.lsgopfb_hdr_fall (active MaxFALL cd/m^2) */
static SInt64 gCntHdrMetaUpdates    = 0;  /* RO sysctl debug.lsgopfb_hdr_meta_cnt */
static int    gLsGopAudioMask       = 0;  /* RO sysctl debug.lsgopfb_audio_mask (bit 0..3 = DP_A..DP_D HAU audio enabled) */
static int    gLsGopDpRange         = 0;  /* RW sysctl debug.lsgopfb_dp_range (0 = VESA Full 0-255 default, 1 = CEA Limited 16-235) */
static int    gLsGopHwVsync         = 1;  /* RW sysctl debug.lsgopfb_hw_vsync (1.2.19 default 1 = Vec1 DPE HW VSync + watchdog; -lsnodpeirq/-lsnohwvsync disables) */
static int    gLsGopHwHpd           = 1;  /* RW sysctl debug.lsgopfb_hw_hpd (1.2.19 default 1 = Vec1 DPE HPD instant wake + 5s fallback; -lsnodpeirq/-lsnohwhpd disables) */
static int    gLsGopDpeBound        = 0;  /* RO sysctl debug.lsgopfb_dpe_bound (1 = registered DPE IRQ sink with LsDRMDevice) */
static SInt64 gCntHwVblDeliveries   = 0;  /* RO sysctl debug.lsgopfb_hw_vbl_cnt */
static SInt64 gCntHwHpdEvents       = 0;  /* RO sysctl debug.lsgopfb_hw_hpd_cnt */
static SInt64 gCntVblFallbacks      = 0;  /* RO sysctl debug.lsgopfb_vbl_fallbacks */
static int    gLsGopUefiGop         = 0;  /* RO sysctl debug.lsgopfb_uefi_gop (1=adopted UEFI GOP, 0=non-GOP synthetic BAR0) */
static int    gLsGopDisabled        = 0;  /* RW sysctl debug.lsgopfb_disable (1=soft-disable/detach 7G100 displays in dual-GPU mode) */
static int    gLsGopConnMask        = 0;  /* RO sysctl debug.lsgopfb_conn_mask (bitmask bit 0..3 of currently connected 7G100 heads) */
/* 1.2.26 DHI_MMIO_12 (0xba48) hardware display underflow diagnostics (disp_reg.h:31, DHI_register.h:60,780-815, disp_dhi.c:137-180) */
static SInt64   gCntDhiUnderflow      = 0;
static uint32_t gDhiUnderflowLatched  = 0u;
static uint32_t gDhiUnderflowSeenMask = 0u;
static uint32_t gDhiUnderflowLastRaw  = 0u;
/* 1.2.30 GPU soft-reset quiesce & PCIe 0xFF/0xFFFFFFFF MMIO abort diagnostics */
static SInt64   gCntResetQuiesces     = 0;
static SInt64   gCntMmioAborts        = 0;

static int lsgopfb_sysctl_vrr SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_gamma SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_hdr SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_dp_range SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_verbose SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_disable SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_underflow_raw SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_underflow_cnt SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_underflow_detail SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_underflow_clear SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_dp_link SYSCTL_HANDLER_ARGS;
static int lsgopfb_sysctl_dpcd_dsc SYSCTL_HANDLER_ARGS;

SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vsync_flip, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVsyncFlip, 0, "1 = Enable hardware VSync-edge flip (SR_2F) + pre-blit wait + HW VBL lock");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hwcursor, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHwCursor, 0, "1 = Enable 7G100 hardware cursor plane (DISP_CURSOR_PLANE, default 1)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hpd_wake, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHpdWake, 0, "1 = Wake display from Display Sleep on DP hotplug-in (default 1)");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_gamma, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_gamma, "I", "Enable 7G100 HW CRTC Gamma LUT across all heads (1=on default, 0=live bypass)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_sr2f_boot, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopSr2fBoot, 0, "Raw UEFI boot value of head 0 SR_2F register before LsGopFB init");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_vrr, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_vrr, "I", "Enable DP Adaptive-Sync/FreeSync VRR on head 0 (0=off default, 1=on; -lsvrroff locks OFF)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vrr_cap, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVrrCap, 0, "Head 0 DP Adaptive-Sync/FreeSync VRR capability (DPCD bit6 + EDID range)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vrr_dpcd, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVrrDpcd, 0, "Head 0 DPCD[0x0007] bit 6 (DP_MSA_TIMING_PAR_IGNORED)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vrr_min_hz, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVrrMinHz, 0, "Head 0 EDID VRR minimum vertical refresh rate (Hz)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vrr_max_hz, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVrrMaxHz, 0, "Head 0 EDID VRR maximum vertical refresh rate (Hz)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vrr_linsert, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVrrLinsert, 0, "Head 0 active 7G100 SR_2A/2B Max_Linsert extended VBlank lines");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_flip_waits, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntFlipWaits, "Number of pre-blit waits for hardware Epl0_Sw_Flip_Trig VSync clear");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_flip_wait_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntFlipWaitTimeouts, "Number of LsGopFBWaitFlip 25ms safety timeouts");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_vbl_locks, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntVblLocks, "Number of VBL timer cycles phase-locked to hardware Rback_Vcounter");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hwcursor_imgs, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHwCursorImgs, "Number of hardware cursor image uploads");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hwcursor_moves, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHwCursorMoves, "Number of hardware cursor state/position updates");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hwcursor_fallbacks, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHwCursorFallbacks, "Number of cursor requests fallen back to software cursor");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hpd_wakes, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHpdWakes, "Number of Display Sleep wake requests triggered by DP hotplug-in");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_gamma_calls, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntGammaCalls, "Number of setGammaTable calls received by LsGopFB");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_gamma_black_ignored, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntGammaBlackIgnored, "Number of all-black reconnect/disconnected Gamma LUTs ignored");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_hdr, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_hdr, "I", "Force DP HDR10 (VSC+DRM SDP, 10 bpc BT.2020) on head 0 (0=SDR default, 1=HDR10; -lshdroff locks OFF)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_cap, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrCap, 0, "Head 0 EDID HDR10 (CTA-861 Ext 0x06 SMPTE ST 2084 / PQ) capability");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_eotf, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrEotf, 0, "Head 0 raw EDID CTA-861 Ext 0x06 EOTF bitmask (bit 2 = ST 2084)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_edid_nits, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrEdidNits, 0, "Head 0 decoded EDID max luminance (cd/m^2)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_active, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrActive, 0, "1 when Head 0 DP HDR10 (VSC BT.2020 + DRM InfoFrame ST 2084) is active");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_max_nits, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrMaxNits, 0, "Head 0 last applied HDR10 mastering max luminance (cd/m^2)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_cll, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrCll, 0, "Head 0 last applied HDR10 MaxCLL (cd/m^2)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hdr_fall, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHdrFall, 0, "Head 0 last applied HDR10 MaxFALL (cd/m^2)");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hdr_meta_cnt, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHdrMetaUpdates, "Number of kIOFBHDRMetaDataAttribute updates received from WindowServer");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_audio_mask, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopAudioMask, 0, "Bitmask of DP ports (bit 0..3 = DP_A..DP_D) with GPU HAU ELD audio enabled");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_dp_range, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_dp_range, "I", "DP MSA dynamic range across heads (0=VESA Full 0-255 default, 1=CEA Limited 16-235)");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_verbose, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_verbose, "I", "LsGopFB/DDM verbose kernel logging (0=errors only default, 1=full; -lsverbose sets 1 at boot)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hw_vsync, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHwVsync, 0, "1 = Deliver VBL from LsDRM Vector 1 DPE HW VSync IRQ (with automatic software watchdog fallback)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hw_hpd, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHwHpd, 0, "1 = Trigger immediate HPD poll on LsDRM Vector 1 DPE HPD IRQ (with 5s fallback poll)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_dpe_bound, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopDpeBound, 0, "1 when LsGopFB head 0 is bound to LsDRMDevice Vector 1 DPE IRQ sink");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hw_vbl_cnt, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHwVblDeliveries, "Number of VBL callbacks delivered from hardware DPE VSync IRQ");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_hw_hpd_cnt, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHwHpdEvents, "Number of HPD wakeups triggered by hardware DPE HPD IRQ");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_vbl_fallbacks, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntVblFallbacks, "Number of times HW VSync watchdog seamlessly fell back to software Rback_Vcounter VBL");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_uefi_gop, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopUefiGop, 0, "1 = Head 0 adopted UEFI GOP console on 7G100; 0 = non-GOP secondary/headless BAR0 bringup");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_disable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_disable, "I", "Soft-disable and detach all 7G100 displays in dual-GPU mode (0=active, 1=detached)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_conn_mask, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopConnMask, 0, "Bitmask (bit 0..3) of currently connected 7G100 LsGopFB heads");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_underflow_raw, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_underflow_raw, "IU", "Live read-only Reg_Dhi_Mmio_12 (0xba48) display underflow/acklag status (0 MMIO writes)");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_underflow_cnt, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_underflow_cnt, "Q", "Cumulative count of observed DHI_MMIO_12 display underflow latch events (0 MMIO writes)");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_underflow_detail, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_underflow_detail, "A", "Decoded read-only DHI_MMIO_12 display underflow and acklag status (0 MMIO writes)");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_underflow_clear, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_underflow_clear, "I", "Write 1 for W1C clear of Reg_Dhi_Mmio_12 hardware latch; write 2 to also zero counters");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_reset_quiesces, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntResetQuiesces, "Number of GPU soft-reset BAR2 quiesce cycles coordinated with LsDRM");
SYSCTL_QUAD(_debug, OID_AUTO, lsgopfb_mmio_aborts, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntMmioAborts, "Number of BAR2 MMIO ops aborted safely on PCIe 0xFF/0xFFFFFFFF timeout reads");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_dp_link, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_dp_link, "A", "Read-only per-port DP link rate/lanes, mode/hblank, color/HDR, FEC & DSC runtime state (0 HW writes)");
SYSCTL_PROC(_debug, OID_AUTO, lsgopfb_dpcd_dsc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            nullptr, 0, lsgopfb_sysctl_dpcd_dsc, "A", "Read-only per-port DPCD[0..3], FEC(0x90) & DSC(0x60..0x6F) sink capability telemetry (0 HW writes)");

#define LS_DRM_REG_DPE_SINK_FN    "LsDRMRegisterDpeSink"
#define LS_GOPFB_DPE_IRQ_FN       "LsGopFBDpeIrq"
#define LS_GOPFB_FAULT_OFFLINE_FN "LsGopFBFaultOffline"
#define LS_GOPFB_RESET_QUIESCE_FN "LsGopFBResetQuiesce"
#define LS_DRM_S3_WAIT_READY_FN   "LsDRMS3WaitReady"
#define LS_DRM_S3_FB_RESUMED_FN   "LsDRMS3FbResumed"

static constexpr uint16_t kLisuanVendor    = 0x4c54u;
static constexpr uint16_t kLisuan7G100Min  = 0x5000u;
static constexpr uint16_t kLisuan7G100Max  = 0x500eu;
static inline bool isLisuan7G100DeviceId(uint16_t did) {
    return did >= kLisuan7G100Min && did <= kLisuan7G100Max;
}
static constexpr uint64_t kLsDependentID   = 0x4C53473100000001ULL; /* "LSG1" */
static constexpr uint64_t kGopReserveBytes = 128ULL * 1024ULL * 1024ULL;
static constexpr uint32_t kMaxHeads        = 4u;
static constexpr uint32_t kUnboundPort     = 0xFFFFFFFFu;
static inline char portChar(uint32_t p) { return (p < LS_DDM_MAX_PORTS) ? (char)('A' + (int)p) : '?'; }

/* Scanout query & hardware flip ABI shared with LsAccel */
#define LS_GOPFB_FN_SCANOUT   "LsGopFBScanout"
#define LS_GOPFB_FN_FLIP      "LsGopFBFlip"
#define LS_GOPFB_FN_WAIT_FLIP "LsGopFBWaitFlip"
#define LS_GOPFB_ABI_VERSION   1u
#define LS_GOPFB_ABI_VERSION2  2u
#define LS_GOPFB_ABI_VERSION3  3u
#define LS_GOPFB_ABI_VERSION4  4u

struct LsGopScanoutInfo {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    void    *kva;       /* write-combined kernel virtual address of Buffer A */
    uint64_t phys;      /* physical BAR0 address of Buffer A */
    uint64_t bytes;     /* current mode frame bytes */
    /* version >= 2 (Stage 4B-1 double-buffered hardware page flip) */
    void    *kva_back;  /* Buffer B WC kva (nullptr if single-buffer) */
    uint64_t front_off; /* BAR0 offset of Buffer A */
    uint64_t back_off;  /* BAR0 offset of Buffer B */
    uint32_t flip_ready;
    /* version >= 3 (Stage 5 live per-head detailed timing for AGDC K5) */
    uint32_t hsync_start;
    uint32_t hsync_end;
    uint32_t htotal;
    uint32_t vsync_start;
    uint32_t vsync_end;
    uint32_t vtotal;
    uint32_t pclk_khz;
    uint32_t refresh_hz;
    uint32_t hsync_pos;
    uint32_t vsync_pos;
    uint32_t connected;
    /* version >= 4 (10-bit X2R10G10B10 scanout indicator for LsAccel) */
    uint32_t scanout_30bit;
};

extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.lisuan.LsGopFB, "1.2.33", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

namespace {
IOPMPowerState kPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

struct BarDesc { uint64_t phys, len; };
struct GopGeom { uint64_t phys, bytes, bar_off; uint32_t width, height, pitch, bar; };

bool validateGopGeometry(const PE_Video &v, const BarDesc *bars, unsigned nbars, GopGeom *out) {
    if (v.v_depth != 32 || !v.v_baseAddr || !v.v_width || !v.v_height) return false;
    if (v.v_width > 16384 || v.v_height > 16384 || v.v_rowBytes > (1ULL << 30)) return false;
    if (v.v_rowBytes < v.v_width * 4 || (v.v_rowBytes & 3)) return false;
    const uint64_t bytes = (uint64_t)v.v_rowBytes * (uint64_t)v.v_height;
    if (bytes > (1ULL << 30)) return false;
    const uint64_t phys = ((uint64_t)v.v_baseAddr) & ~3ULL;
    for (unsigned i = 0; i < nbars; i++) {
        if (!bars[i].len || phys < bars[i].phys) continue;
        const uint64_t off = phys - bars[i].phys;
        if (off > bars[i].len || bytes > bars[i].len - off) continue;
        out->phys = phys; out->bytes = bytes; out->bar = i; out->bar_off = off;
        out->width = (uint32_t)v.v_width; out->height = (uint32_t)v.v_height; out->pitch = (uint32_t)v.v_rowBytes;
        return true;
    }
    return false;
}

static LsDdmMode synthesizeTiming(uint32_t w, uint32_t h, uint32_t hz) {
    LsDdmMode m {};
    m.hdisplay    = (uint16_t)w;
    m.hsync_start = (uint16_t)(w + 48u);
    m.hsync_end   = (uint16_t)(w + 80u);
    m.htotal      = (uint16_t)(w + 160u);
    m.vdisplay    = (uint16_t)h;
    m.vsync_start = (uint16_t)(h + 3u);
    m.vsync_end   = (uint16_t)(h + 8u);
    m.vtotal      = (uint16_t)(h + 41u);
    m.vrefresh    = (uint16_t)(hz ? hz : 60u);
    m.clock_khz   = (w == 2560u && h == 1440u && m.vrefresh == 60u)
                    ? 241500u
                    : (uint32_t)(((uint64_t)m.htotal * m.vtotal * m.vrefresh) / 1000ULL);
    m.hsync_pos   = 1u;
    m.vsync_pos   = 0u;
    m.ddm_idx     = 0xFFFFu;
    return m;
}
} // namespace

class LsGopHeadNub : public IOService {
    OSDeclareDefaultStructors(LsGopHeadNub)
};
OSDefineMetaClassAndStructors(LsGopHeadNub, IOService)

class LsGopFB;
static LsGopFB *allocHeadFB();
static LsGopFB *gHead0Fb = nullptr;

class LsGopFB : public IOFramebuffer {
    OSDeclareDefaultStructors(LsGopFB)

    IOPCIDevice      *fPci = nullptr;   /* Head 0 keeps non-owning ref to parent PCI device */
    IOMemoryMap      *fSurfMap = nullptr;
    IOMemoryMap      *fMmioMap = nullptr;
    volatile uint8_t *fMmio = nullptr;
    uint64_t          fMmioLen = 0;
    LsDdmCtx         *fDdm = nullptr;   /* Owned by Head 0, borrowed by Heads 1..3 */
    IOLock           *fStateLock = nullptr;
    /* 1.2.30 Lock hierarchy: fS3ResumeLock > fStateLock > fHwMmioLock > fCursorStateLock.
     * fHwMmioLock (IOLock, IF=1) serializes shared SR_2F + PLNS BAR2 MMIO (cursor/flip/reset)
     * without ever disabling CPU interrupts; fCursorStateLock (IOSimpleLock) protects RAM state ONLY (zero MMIO). */
    IOLock           *fHwMmioLock = nullptr;
    IOSimpleLock     *fCursorStateLock = nullptr;
    thread_call_t     fCursorCall = nullptr;

    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq               fVbl, fConnect;
    thread_call_t     fVblTimer = nullptr;
    thread_call_t     fHpdTimer = nullptr;
    IOService        *fDrmService = nullptr;  /* Head 0 retained ref to LsDRMDevice for Vector 1 DPE IRQ sink */
    volatile uint64_t fLastHwVblNs = 0;       /* uptime ns of last HW DPE VSync delivery on this head */
    volatile bool     fHwVblActive = false;   /* true while HW VSync is actively superseding vblFire() */
    uint64_t          fVblNext = 0;
    uint64_t          fFrameNs = 16666667ULL; /* dynamically updated from exact pixel clock */
    uint32_t          fVdisplay = 0;
    uint32_t          fVtotal = 0;
    bool              fSysctlInstalled = false;
    volatile bool     fStopping = false;
    volatile bool     fVblPaused = false;
    volatile bool     fConnected = true;
    volatile bool     fPoweredOn = true;
    /* 1.2.20 Phase 1 S3 sleep/wake state (NVRMFB nvrm-fb.cpp:5551-5642 + Linux gf_kms.c:2744-2753) */
    volatile bool     fInS3 = false;          /* true ONLY during real System S3 suspend..resume (never plain Display Sleep) */
    bool              fS3Slept = false;       /* set on real System S3 suspend, cleared on S3 wake */
    bool              fS3DdmBootOff = false;  /* -lsnos3ddm skips display_device_hw_init() on S3 wake */
    IOLock           *fS3ResumeLock = nullptr; /* Head 0 only: serializes cross-head S3 DRM wait + DDM hw_init */
    bool              fS3DdmPending = false;  /* Head 0 only: true after S3 suspend until display_device_hw_init runs */
    bool              fS3DdmOk = true;        /* Head 0 only: result of this S3 wake's HW bringup */
    uint32_t          fS3ResumedGen = 0u;     /* Head 0 only (under fS3ResumeLock): last LsDRM wakeGen DDM hw_init completed */
    uint32_t          fLastS3WakeGen = 0u;    /* Per-head: last LsDRM S3 wakeGen observed by this head (1.2.27) */
    thread_call_t     fS3WakeCall = nullptr;  /* 1.2.28/1.2.29: per-head async S3 wake worker (runs off gIOPMWorkLoop) */
    volatile bool     fS3WakePending = false; /* 1.2.29: true while async S3 wake worker is scheduled/running */
    volatile uint32_t fS3WakeEpoch = 0u;      /* 1.2.29: bumped on S3 suspend/power-off/stop to abort stale wake workers */
    uint32_t          fS3WakeScheduledEpoch = 0u; /* 1.2.29: epoch captured when scheduling fS3WakeCall */
    uint32_t          fS3WakeTargetGen = 0u;  /* 1.2.28: LsDRM wakeGen hint captured in setPowerState(1) */
    bool              fS3WakeForceDrmWait = false; /* 1.2.28: true when LsDRM was not yet ready during 1ms probe */
    IOCommandGate    *fWakeGate = nullptr;    /* Attached to IOFramebuffer workloop for familyDidWakeGated() */
    IONotifier       *fSleepTap = nullptr;    /* Tracks kIOFBNotifyWillSleep(false) count for IOGraphicsAccelerator2 */
    volatile SInt32   fWillSleepOff = 0;
    bool              fHpdWakeBootOff = false;
    uint64_t          fPowerOffNs = 0;
    static constexpr uint64_t kHpdWakeGraceNs = 3000000000ULL; /* 3s cooldown against DPMS-entry HPD glitches */
    bool              fHwModeApplied = false;
    bool              fModeSwitchedByDdm = false;
    bool              fModesetEnabled = true;
    bool              fDpmsEnabled = true;
    bool              fGammaEnabled = true;
    bool              fGammaCached = false;
    bool              fGammaIdentity = false;
    uint64_t          fBlackLutDeadlineNs = 0;
    static constexpr uint64_t kBlackLutGraceNs = 15000000000ULL; /* 15s post-hotplug guard against macOS all-black reconnect LUT (nvrm-fb.cpp:2096) */
    uint16_t          fGammaR[256] = {};
    uint16_t          fGammaG[256] = {};
    uint16_t          fGammaB[256] = {};

    /* Physical BAR0 geometry & pre-mapped slot */
    uint64_t          fBar0PhysBase = 0;
    uint64_t          fPhys = 0;        /* BAR0 phys of this head's slot base */
    uint64_t          fBar0Off = 0;     /* BAR0 offset of Buffer A (= slot base) */
    uint64_t          fSlotBytes = 0;   /* pre-mapped WC slot size (64 MiB for 1-2 heads, 32 MiB for 3-4) */
    uint64_t          fBytes = 0;       /* current active frame bytes */
    uint32_t          fWidth = 0, fHeight = 0, fRowBytes = 0;
    uint32_t          fGopWidth = 0, fGopHeight = 0, fGopRowBytes = 0;

    /* Multi-head & double-buffered hardware page flip */
    uint32_t          fHeadIndex = 0;   /* 0..3 */
    uint32_t          fPortIdx = 0;     /* physical DP port 0..3 (DP_A..DP_D), or kUnboundPort when idle */
    bool              fIsSecondary = false;
    bool              fFromUefiGop = false; /* true only when Head 0 adopted the UEFI GOP console on 7G100 */
    volatile bool     fFaultOffline = false; /* true after LsGopFBFaultOffline: skip all MMIO on faulted GPU */
    volatile bool     fInReset = false;      /* 1.2.30: true during LsDRM GPU soft-reset (LsGopFBResetQuiesce) */
    volatile SInt32   fActiveMmioOps = 0;    /* 1.2.30: Dekker-fenced count of unlocked/DDM BAR2 MMIO ops */
    LsGopHeadNub     *fHeadNubs[kMaxHeads] = {};
    LsGopFB          *fHeadFBs[kMaxHeads] = {};
    LsGopFB          *fPortToHead[LS_DDM_MAX_PORTS] = {};
    uint32_t          fActivePlns[4] = {};
    uint32_t          fActivePlnsIdx[4] = {};
    uint32_t          fActivePlnsCount = 0;
    uint32_t          fPlnsOff = 0;
    uint64_t          fBackOff = 0;
    void             *fBackKva = nullptr;
    bool              fFlipReady = false;
    uint64_t          fNextHotplugBarOff = 0;

    /* Hardware cursor plane (DISP_CURSOR_PLANE, PLNS+0x24..0x3c) */
    static constexpr uint32_t kCurMaxDim     = 128u;
    static constexpr uint64_t kCurBufBytes   = (uint64_t)kCurMaxDim * kCurMaxDim * 4ULL; /* 64 KiB */
    static constexpr uint64_t kCurTotalBytes = 2ULL * kCurBufBytes;                       /* 128 KiB ping-pong */
    bool              fHwCursorBootOff = false;
    bool              fCurReady = false;
    bool              fCurHaveImage = false;
    volatile bool     fCurHwEnabled = false;
    bool              fCurVisible = false;
    bool              fCurStateValid = false;
    bool              fCurNeedVramReload = false;
    bool              fCurSr2fSynced = false;
    int8_t            fVsyncFlipCached = -1;
    uint32_t          fCurStateSeq = 0u;
    uint32_t          fCurW = 0, fCurH = 0;
    uint32_t          fCurBufIdx = 0;
    SInt32            fCurX = 0, fCurY = 0;
    uint64_t          fCurOff[2] = {};
    uint32_t         *fCurKva[2] = {};
    uint32_t         *fCurHostImg = nullptr;  /* 1.2.20: 64 KiB host RAM copy of active cursor image for S3 restore */

    /* Stage 4C-1 / Stage 5: EDID & multi-mode table */
    uint8_t           fEdid[512] = {};
    uint32_t          fEdidBlocks = 0;
    LsDdmMode         fModes[LS_DDM_MAX_MODES] = {};
    uint32_t          fModeCount = 0;
    IODisplayModeID   fCurModeId = 1;
    IOIndex           fCurDepth = 0;
    bool              fAllow10Bit = true;
    IODisplayModeID   fDefaultModeId = 1;
    uint8_t           fLastHpdMask = 0;
    volatile uint32_t fPendingHpdIrqMask = 0u;              /* 1.2.27: Vector 1 DPE HPD IRQ edge bits 0..3 (gf_irq.c:139-174) */
    uint8_t           fLastHpdState[LS_DDM_MAX_PORTS] = {}; /* 1.2.27: prior HPD state for edge-triggered IRQ_HPD dispatch */

    /* 1.2.10 DP Adaptive-Sync / FreeSync VRR state (default OFF at boot; -lsvrroff locks OFF) */
    bool              fVrrBootOff = false;
    bool              fVrrDpcd = false;
    bool              fVrrCap = false;
    bool              fVrrOn = false;
    uint32_t          fVrrMinHz = 0u;
    uint32_t          fVrrMaxHz = 0u;
    uint32_t          fVrrLinsert = 0u;

    /* 1.2.14 DP HDR10 static metadata state (default SDR at boot; -lshdroff locks OFF) */
    bool               fHdrBootOff = false;
    bool               fHdrCap = false;
    uint8_t            fHdrEotfMask = 0u;
    uint16_t           fHdrEdidMaxNits = 0u;
    bool               fHdrActive = false;
    bool               fHdrForced = false;
    LsDdmHdrStaticMeta fHdrMeta = {};

    /* 1.2.15 DP/HDMI GPU-side HAU ELD audio state (-lsaudiooff locks OFF) */
    bool               fAudioBootOff = false;

    static constexpr uint32_t kPlnsOffTable[4] = { 0x9000u, 0xa000u, 0xb000u, 0xc000u };
    /* Official Linux disp_reg.h:13-16, SR_register.h:73/648-657, PLNS_register.h:694-1016,1546-1559 */
    static constexpr uint32_t kSrOffTable[4]   = { 0x5010u, 0x5210u, 0x5410u, 0x5610u };
    static constexpr uint32_t kRegSr2fOff      = 0x1fu; /* bit 0 = Epl0_Vsync_On_Flip, bit 2 = Cs_Vsync_On_Flip */
    static constexpr uint32_t kRegPlnsMmio0    = 0x00u; /* bit 2 = Cs_Stop_Req */
    static constexpr uint32_t kRegPlnsMmio1    = 0x04u; /* bit 2 = Cs_Sw_Flip_Trig, bit 18 = Cs_Sw_Flip_En */
    static constexpr uint32_t kRegPlnsMmio9    = 0x24u; /* Cs_En, Cs_Type, Cs_Height, Cs_Width, Cs_Out_Fmt */
    static constexpr uint32_t kRegPlnsMmioA    = 0x28u; /* Cs_Scrn_Ypos, Cs_Scrn_Xpos, Cs_Pos_Load */
    static constexpr uint32_t kRegPlnsMmioB    = 0x2cu; /* Cs_Y, Cs_X, Cs_Rlen */
    static constexpr uint32_t kRegPlnsMmioC    = 0x30u; /* Cs_Base_Adr = vram_off >> 5 */
    static constexpr uint32_t kRegPlnsMmioF    = 0x3cu; /* Cs_Sec, Cs_Snoop, Cs_Fb */
    static constexpr uint32_t kRegPlnsMmio2c   = 0xb0u; /* bits 12:0 = Rback_Vcounter, bit 27 = Rback_Vblk */
    /* Official Linux disp_reg.h:31 (DHI_OFFSET=0xba00) + DHI_register.h:60 (0x12 * 4 = 0x48) */
    static constexpr uint32_t kRegDhiMmio12    = 0xba48u;

    uint8_t mmioR8(uint32_t off) const {
        return *(volatile const uint8_t *)(fMmio + off);
    }
    void mmioW8(uint32_t off, uint8_t val) const {
        *(volatile uint8_t *)(fMmio + off) = val;
    }
    uint32_t mmioR32(uint32_t off) const {
        return *(volatile const uint32_t *)(fMmio + off);
    }
    void mmioW32(uint32_t off, uint32_t val) const {
        *(volatile uint32_t *)(fMmio + off) = val;
    }

    static uint64_t computeFrameNs(const LsDdmMode &m) {
        if (m.htotal > m.hdisplay && m.vtotal > m.vdisplay && m.clock_khz >= 1000u) {
            uint64_t ns = ((uint64_t)m.htotal * (uint64_t)m.vtotal * 1000000ULL) / (uint64_t)m.clock_khz;
            if (ns >= 4000000ULL && ns <= 50000000ULL) return ns; /* 20..250 Hz sanity clamp */
        }
        uint32_t hz = m.vrefresh ? m.vrefresh : 60u;
        return 1000000000ULL / hz;
    }

    void updateTimingLocked(const LsDdmMode &m) {
        fFrameNs  = computeFrameNs(m);
        fVdisplay = m.vdisplay;
        fVtotal   = (m.vtotal > m.vdisplay) ? m.vtotal : 0u;
    }

    bool vrrCapable() const {
        return !fVrrBootOff && fVrrCap && fVrrMinHz > 0u && fVrrMaxHz > fVrrMinHz;
    }

    void syncVrrHead0Sysctls() const {
        if (fIsSecondary) return;
        gLsGopVrrOn      = fVrrOn ? 1 : 0;
        gLsGopVrrCap     = vrrCapable() ? 1 : 0;
        gLsGopVrrDpcd    = fVrrDpcd ? 1 : 0;
        gLsGopVrrMinHz   = (int)fVrrMinHz;
        gLsGopVrrMaxHz   = (int)fVrrMaxHz;
        gLsGopVrrLinsert = (int)fVrrLinsert;
    }

    void updateVrrCapsFromPort(const LsDdmPortInfo &pi) {
        fVrrDpcd  = (pi.vrr_dpcd_support != 0u);
        fVrrCap   = (pi.vrr_supported != 0u);
        fVrrMinHz = pi.vrr_min_hz;
        fVrrMaxHz = pi.vrr_max_hz;
        if (!vrrCapable()) {
            fVrrOn      = false;
            fVrrLinsert = 0u;
        }
        syncVrrHead0Sysctls();
    }

    bool hdrCapable() const {
        return !fHdrBootOff && fAllow10Bit && fModesetEnabled && fHdrCap;
    }

    void syncAudioPort(bool enable) const {
        if (fAudioBootOff || !fDdm || fPortIdx >= LS_DDM_MAX_PORTS) return;
        const bool on = enable && fConnected && fPoweredOn;
        if (ls_ddm_set_audio(fDdm, fPortIdx, on ? 1 : 0) == 0) {
            if (on) {
                gLsGopAudioMask |= (1 << fPortIdx);
            } else {
                gLsGopAudioMask &= ~(1 << fPortIdx);
            }
        }
    }

    void syncHdrHead0Sysctls() const {
        LsGopFB *root = gHead0Fb ? gHead0Fb : (!fIsSecondary ? const_cast<LsGopFB *>(this) : nullptr);
        if (!root) return;
        int capMask = 0;
        int actMask = 0;
        const LsGopFB *best = root;
        const LsGopFB *firstCap = nullptr;
        const LsGopFB *firstAct = nullptr;
        for (uint32_t h = 0; h < kMaxHeads; h++) {
            const LsGopFB *fb = (h == 0u) ? root : root->fHeadFBs[h];
            if (!fb) continue;
            if (fb->hdrCapable()) {
                capMask |= (1 << h);
                if (!firstCap) firstCap = fb;
            }
            if (fb->fHdrActive) {
                actMask |= (1 << h);
                if (!firstAct) firstAct = fb;
            }
        }
        if (firstAct) best = firstAct;
        else if (firstCap) best = firstCap;

        gLsGopHdrOn       = actMask ? 1 : 0;
        gLsGopHdrCap      = capMask;
        gLsGopHdrEotf     = (int)best->fHdrEotfMask;
        gLsGopHdrEdidNits = (int)best->fHdrEdidMaxNits;
        gLsGopHdrActive   = actMask;
        gLsGopHdrMaxNits  = best->fHdrMeta.valid ? (int)best->fHdrMeta.max_lum : (int)best->fHdrEdidMaxNits;
        gLsGopHdrCll      = best->fHdrMeta.valid ? (int)best->fHdrMeta.max_cll : 0;
        gLsGopHdrFall     = best->fHdrMeta.valid ? (int)best->fHdrMeta.max_fall : 0;
    }

    void updateHdrCapsFromPort(const LsDdmPortInfo &pi) {
        fHdrEotfMask    = pi.hdr_eotf_mask;
        fHdrCap         = (pi.hdr_st2084_cap != 0u);
        fHdrEdidMaxNits = pi.hdr_edid_max_nits;
        if (!hdrCapable() && !fHdrForced) {
            fHdrActive = false;
        }
        syncHdrHead0Sysctls();
    }

    /* Publish IODisplayTimingRangeV1 (kIOFBTimingRangeKey) with kIORangeSupportsVRR when panel is VRR-capable.
     * Matches macOS 15 NVRMFB reference (nvrm-fb.cpp:4519-4545); ZERO hardware writes. */
    void publishTimingCaps() {
        IODisplayTimingRangeV1 r;
        bzero(&r, sizeof(r));
        r.minPixelClock          = 25000000ULL;
        r.maxPixelClock          = 2400000000ULL; /* 7G100 1c4p max 2400 MHz */
        r.maxPixelError          = 0;
        r.supportedSyncFlags     = kIORangeSupportsSeparateSyncs | (vrrCapable() ? kIORangeSupportsVRR : 0u);
        r.supportedSignalLevels  = 0;
        r.supportedSignalConfigs = kIODigitalSignal;
        r.minFrameRate           = fVrrMinHz ? fVrrMinHz : 23u;
        r.maxFrameRate           = (fVrrMaxHz > 60u) ? fVrrMaxHz : 240u;
        r.minLineRate            = 10000u;
        r.maxLineRate            = 1000000u;
        r.maxHorizontalTotal     = 16384u;
        r.maxVerticalTotal       = 16384u;
        r.charSizeHorizontalActive      = r.charSizeHorizontalBlanking    = 1;
        r.charSizeHorizontalSyncOffset  = r.charSizeHorizontalSyncPulse   = 1;
        r.charSizeVerticalActive        = r.charSizeVerticalBlanking      = 1;
        r.charSizeVerticalSyncOffset    = r.charSizeVerticalSyncPulse     = 1;
        r.charSizeHorizontalBorderLeft  = r.charSizeHorizontalBorderRight = 1;
        r.charSizeVerticalBorderTop     = r.charSizeVerticalBorderBottom  = 1;
        r.charSizeHorizontalTotal       = r.charSizeVerticalTotal         = 1;
        r.minHorizontalActiveClocks     = 320u;   r.maxHorizontalActiveClocks     = 8192u;
        r.minHorizontalBlankingClocks   = 0u;     r.maxHorizontalBlankingClocks   = 8192u;
        r.minHorizontalSyncOffsetClocks = 0u;     r.maxHorizontalSyncOffsetClocks = 8192u;
        r.minHorizontalPulseWidthClocks = 1u;     r.maxHorizontalPulseWidthClocks = 8192u;
        r.minVerticalActiveClocks       = 200u;   r.maxVerticalActiveClocks       = 8192u;
        r.minVerticalBlankingClocks     = 0u;     r.maxVerticalBlankingClocks     = 8192u;
        r.minVerticalSyncOffsetClocks   = 0u;     r.maxVerticalSyncOffsetClocks   = 8192u;
        r.minVerticalPulseWidthClocks   = 1u;     r.maxVerticalPulseWidthClocks   = 8192u;
        r.maxNumLinks                   = 1u;
        r.minLink0PixelClock            = 25000u;
        r.maxLink0PixelClock            = 2400000u;
        r.supportedPixelEncoding        = kIORangePixelEncodingRGB444;
        r.supportedBitsPerColorComponent = kIORangeBitsPerColorComponent8 |
                                           (fAllow10Bit ? kIORangeBitsPerColorComponent10 : 0u);
        r.supportedColorimetryModes     = kIORangeColorimetryNativeRGB | kIORangeColorimetrysRGB;
        r.supportedDynamicRangeModes    = kIORangeDynamicRangeSDR;
        if (hdrCapable()) {
            r.supportedColorimetryModes  |= kIORangeColorimetryBT2020 | kIORangeColorimetryBT2100;
            r.supportedDynamicRangeModes |= kIORangeDynamicRangeHDR10;
        }
        if (OSData *d = OSData::withBytes(&r, (unsigned int)sizeof(r))) {
            setProperty(kIOFBTimingRangeKey, d);
            d->release();
        }
    }

    uint32_t computeVrrBlankExt(const LsDdmMode &m) const {
        if (!vrrCapable() || !m.clock_khz || m.htotal <= m.hdisplay || m.vtotal <= m.vdisplay) return 0u;
        uint64_t framePx = (uint64_t)m.htotal * (uint64_t)m.vtotal;
        uint32_t hz = (uint32_t)(((uint64_t)m.clock_khz * 1000ULL + framePx / 2ULL) / framePx);
        if (hz < fVrrMinHz + 1u || hz > fVrrMaxHz) return 0u;
        uint64_t stretched = ((uint64_t)m.clock_khz * 1000ULL) / ((uint64_t)m.htotal * (uint64_t)fVrrMinHz);
        uint32_t ext = (stretched > (uint64_t)m.vtotal) ? (uint32_t)(stretched - (uint64_t)m.vtotal) : 0u;
        if (ext > 0x1fffu) ext = 0x1fffu; /* 7G100 13-bit SR_2A/2B Max_Linsert cap */
        return ext;
    }

public:
    IOReturn setVrrEnabled(bool on) {
        if (fVrrBootOff) return on ? kIOReturnNotPermitted : kIOReturnSuccess;
        if (on && !vrrCapable()) return kIOReturnUnsupported;
        if (fInS3) return kIOReturnNotReady;
        if (!fDdm || !fConnected || fPortIdx >= LS_DDM_MAX_PORTS) {
            fVrrOn      = false;
            fVrrLinsert = 0u;
            syncVrrHead0Sysctls();
            return on ? kIOReturnNotReady : kIOReturnSuccess;
        }
        LsDdmMode activeMode {};
        if (fStateLock) IOLockLock(fStateLock);
        if (fCurModeId >= 1 && fCurModeId <= (IODisplayModeID)fModeCount) {
            activeMode = fModes[fCurModeId - 1];
        } else {
            activeMode = synthesizeTiming(fWidth ? fWidth : fGopWidth, fHeight ? fHeight : fGopHeight, 60u);
        }
        if (fStateLock) IOLockUnlock(fStateLock);

        uint32_t linsert = 0u;
        int rc = ls_ddm_set_freesync(fDdm, fPortIdx, &activeMode, on ? 1 : 0, &linsert);
        if (rc != 0) {
            LSFB_ERR("head %u (DP_%c): setVrr(%d) failed rc=%d (mode=%ux%u@%uHz range=%u..%uHz)",
                  fHeadIndex, 'A' + (int)fPortIdx, on ? 1 : 0, rc,
                  activeMode.hdisplay, activeMode.vdisplay, activeMode.vrefresh, fVrrMinHz, fVrrMaxHz);
            return kIOReturnUnsupported;
        }
        if (fStateLock) IOLockLock(fStateLock);
        fVrrOn      = on;
        fVrrLinsert = on ? linsert : 0u;
        syncVrrHead0Sysctls();
        if (fStateLock) IOLockUnlock(fStateLock);
        LSFB_LOG("head %u (DP_%c): VRR %s (mode=%ux%u@%uHz linsert=%u range=%u..%uHz)",
              fHeadIndex, 'A' + (int)fPortIdx, on ? "ON" : "OFF",
              activeMode.hdisplay, activeMode.vdisplay, activeMode.vrefresh,
              fVrrLinsert, fVrrMinHz, fVrrMaxHz);
        return kIOReturnSuccess;
    }

    /* 1.2.14 Live DP HDR10 toggle for head 0 (sysctl debug.lsgopfb_hdr=1/0) */
    IOReturn setHdrEnabled(bool on) {
        if (fHdrBootOff) return on ? kIOReturnNotPermitted : kIOReturnSuccess;
        if (fInS3) return kIOReturnNotReady;
        if (!fDdm || !fModesetEnabled || !fConnected || fPortIdx >= LS_DDM_MAX_PORTS) {
            fHdrActive = false;
            fHdrForced = false;
            syncHdrHead0Sysctls();
            return on ? kIOReturnNotReady : kIOReturnSuccess;
        }
        LsDdmMode m {};
        if (fStateLock) IOLockLock(fStateLock);
        if (fCurModeId >= 1 && fCurModeId <= (IODisplayModeID)fModeCount) {
            m = fModes[fCurModeId - 1];
        } else {
            m = synthesizeTiming(fWidth ? fWidth : fGopWidth, fHeight ? fHeight : fGopHeight, 60u);
        }
        if (fStateLock) IOLockUnlock(fStateLock);

        const uint32_t newPitch = alignPitch(m.hdisplay);
        const uint64_t newBytes = (uint64_t)newPitch * (uint64_t)m.vdisplay;
        if (newBytes > fSlotBytes) return kIOReturnUnsupportedMode;

        hwCursorDisableSafe(true);
        if (fStateLock) IOLockLock(fStateLock);
        fFlipReady = false;
        fVblPaused = true;
        if (fStateLock) IOLockUnlock(fStateLock);
        IODelay(200);

        const uint8_t bpc = (on || fCurDepth == 1) ? 10u : 8u;
        int rc = ls_ddm_set_mode_hdr(fDdm, fPortIdx, &m, fBar0Off, newPitch, bpc,
                                     on ? 1 : 0, on ? &fHdrMeta : nullptr);
        if (rc != 0) {
            if (fStateLock) IOLockLock(fStateLock);
            updateDoubleBufferGeometry(fWidth, fHeight, fRowBytes);
            fVblPaused = false;
            if (fStateLock) IOLockUnlock(fStateLock);
            LSFB_ERR("head %u (DP_%c): setHdr(%d) FAILED rc=%d",
                  fHeadIndex, portChar(fPortIdx), on ? 1 : 0, rc);
            return kIOReturnError;
        }

        if (fStateLock) IOLockLock(fStateLock);
        updateDoubleBufferGeometry(m.hdisplay, m.vdisplay, newPitch);
        fHwModeApplied     = true;
        fModeSwitchedByDdm = true;
        fHdrActive         = on;
        fHdrForced         = on;
        applyVsyncOnFlip(gLsGopVsyncFlip != 0);
        if (!on) reapplyCachedGamma();
        updateTimingLocked(m);
        fVblPaused = false;
        syncHdrHead0Sysctls();
        const bool restoreVrr = fVrrOn && vrrCapable();
        if (fStateLock) IOLockUnlock(fStateLock);

        if (restoreVrr) {
            uint32_t lins = 0u;
            if (ls_ddm_set_freesync(fDdm, fPortIdx, &m, 1, &lins) == 0) {
                fVrrLinsert = lins;
                syncVrrHead0Sysctls();
            }
        }
        syncAudioPort(true);
        LSFB_LOG("head %u (DP_%c): HDR10 %s via sysctl (%ux%u@%uHz %ubpc edid_hdr_cap=%d)",
              fHeadIndex, portChar(fPortIdx), on ? "ON" : "OFF",
              m.hdisplay, m.vdisplay, m.vrefresh, (unsigned)bpc, fHdrCap ? 1 : 0);
        return kIOReturnSuccess;
    }

    LsGopFB *findHdrTargetHead() {
        for (uint32_t h = 0; h < kMaxHeads; h++) {
            LsGopFB *fb = (h == 0u) ? this : fHeadFBs[h];
            if (fb && fb->hdrCapable()) return fb;
        }
        return this;
    }

    /* 1.2.14 kIOFBHDRMetaDataAttribute ('hdrm', IOFBHDRMetaDataV1): cache mastering metadata and
     * push zero-flicker live DP DRM InfoFrame SDP update when HDR10 is active (nvrm-fb.cpp:5332-5359). */
    IOReturn setHdrMeta(const void *meta) {
        if (fHdrBootOff || !meta) return kIOReturnUnsupported;
        const IOFBHDRMetaDataV1 &v = ((const IOFBHDRMetaData *)meta)->v1;
        LsDdmHdrStaticMeta hm {};
        hm.eotf         = 2u; /* DISP_EOTF_SMPTE_ST2084 */
        hm.valid        = 1u;
        hm.primary_x[0] = v.displayPrimary_X0; hm.primary_y[0] = v.displayPrimary_Y0;
        hm.primary_x[1] = v.displayPrimary_X1; hm.primary_y[1] = v.displayPrimary_Y1;
        hm.primary_x[2] = v.displayPrimary_X2; hm.primary_y[2] = v.displayPrimary_Y2;
        hm.white_x      = v.displayPrimary_X;  hm.white_y      = v.displayPrimary_Y;
        hm.max_lum      = v.desiredLuminance_Max;
        hm.min_lum      = v.desiredLuminance_Min;
        hm.max_cll      = v.desiredLightLevel_Max;
        hm.max_fall     = v.desiredLightLevel_Avg;

        if (fStateLock) IOLockLock(fStateLock);
        fHdrMeta = hm;
        const bool pushLive = fHdrActive && fConnected && fPoweredOn && fDdm && fPortIdx < LS_DDM_MAX_PORTS;
        syncHdrHead0Sysctls();
        if (fStateLock) IOLockUnlock(fStateLock);

        SInt64 cnt = OSAddAtomic64(1, &gCntHdrMetaUpdates);
        if (cnt < 16) {
            LSFB_LOG("head %u (DP_%c): kIOFBHDRMetaDataAttribute #%lld max=%u min=%u cll=%u fall=%u live=%d",
                  fHeadIndex, portChar(fPortIdx), (long long)(cnt + 1),
                  (unsigned)hm.max_lum, (unsigned)hm.min_lum,
                  (unsigned)hm.max_cll, (unsigned)hm.max_fall, pushLive ? 1 : 0);
        }
        if (pushLive) {
            int rc = ls_ddm_update_hdr_sdp(fDdm, fPortIdx, &hm);
            return (rc == 0) ? kIOReturnSuccess : kIOReturnError;
        }
        return kIOReturnSuccess;
    }

private:

    bool applyVsyncOnFlipLocked(bool enable, bool force) {
        if (!fMmio || fPortIdx >= 4u || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0) return false;
        const int8_t wantVal = enable ? 1 : 0;
        if (!force && fVsyncFlipCached == wantVal) return true;
        const uint32_t off = kSrOffTable[fPortIdx] + kRegSr2fOff;
        uint8_t cur = mmioR8(off);
        if (cur == 0xFFu) {
            OSAddAtomic64(1, &gCntMmioAborts);
            return false;
        }
        uint8_t want = enable ? (uint8_t)(cur | 0x01u) : (uint8_t)(cur & ~0x01u);
        if (want != cur) mmioW8(off, want);
        fVsyncFlipCached = wantVal;
        return true;
    }

    void applyVsyncOnFlip(bool enable) {
        if (!fMmio || fPortIdx >= 4u) return;
        if (fHwMmioLock) {
            IOLockLock(fHwMmioLock);
            fCurSr2fSynced   = false;
            fVsyncFlipCached = -1;
            applyVsyncOnFlipLocked(enable, /*force=*/true);
            IOLockUnlock(fHwMmioLock);
        } else {
            fCurSr2fSynced   = false;
            fVsyncFlipCached = -1;
            applyVsyncOnFlipLocked(enable, /*force=*/true);
        }
    }

    static uint32_t alignPitch(uint32_t w) {
        return (w * 4u + 255u) & ~255u;
    }

    void updateDoubleBufferGeometry(uint32_t w, uint32_t h, uint32_t pitch) {
        fWidth    = w;
        fHeight   = h;
        fRowBytes = pitch;
        fBytes    = (uint64_t)pitch * (uint64_t)h;
        const uint64_t slice = (fBytes + 0xFFFFFULL) & ~0xFFFFFULL;
        if (!PE_parse_boot_argn("-lsflipoff", nullptr, 0) &&
            fSurfMap && fPlnsOff && (2ULL * slice <= fSlotBytes)) {
            fBackOff   = fBar0Off + slice;
            fBackKva   = (uint8_t *)fSurfMap->getVirtualAddress() + slice;
            fFlipReady = true;
        } else {
            fBackOff   = 0;
            fBackKva   = nullptr;
            fFlipReady = false;
        }

        /* Carve 128 KiB (2x64 KiB ping-pong, 32-byte aligned) at tail of this head's VRAM slot
         * only when strictly disjoint from active front/back framebuffers (4K 2x31.64 MiB leaves 368 KiB). */
        const uint64_t activeEnd = (fFlipReady ? (fBackOff - fBar0Off) : 0ULL) + fBytes;
        if (fSurfMap && fPlnsOff && !fHwCursorBootOff &&
            fSlotBytes >= kCurTotalBytes && activeEnd <= (fSlotBytes - kCurTotalBytes)) {
            const uint64_t rel0 = (fSlotBytes - kCurTotalBytes) & ~31ULL;
            const uint64_t rel1 = rel0 + kCurBufBytes;
            fCurOff[0] = fBar0Off + rel0;
            fCurOff[1] = fBar0Off + rel1;
            fCurKva[0] = (uint32_t *)((uint8_t *)fSurfMap->getVirtualAddress() + rel0);
            fCurKva[1] = (uint32_t *)((uint8_t *)fSurfMap->getVirtualAddress() + rel1);
            fCurReady  = true;
        } else {
            fCurOff[0] = fCurOff[1] = 0;
            fCurKva[0] = fCurKva[1] = nullptr;
            fCurReady  = false;
        }
    }

    /* Hardware cursor register helpers (1.2.30: caller holds fHwMmioLock with IF=1; ZERO MMIO under spinlocks).
     * Basis: disp_plane.c:250-255,277-278,423-446; disp_crtc.c:500-505; disp_pipe.c:71,383-384;
     *        PLNS_register.h:458-489,694-761,900-1016; SR_register.h:648-657; gf_kms.c:1094-1114;
     *        NVRMFB nvrm-fb.cpp:696-705,2953-2965. */
    void hwCursorDisableLocked() {
        if (!fMmio || !fPlnsOff || fInS3 || fInReset || fFaultOffline) {
            fCurHwEnabled = false;
            return;
        }
        uint32_t r0 = mmioR32(fPlnsOff + kRegPlnsMmio0);
        if (r0 == 0xFFFFFFFFu) {
            OSAddAtomic64(1, &gCntMmioAborts);
            fCurHwEnabled = false;
            return;
        }
        mmioW32(fPlnsOff + kRegPlnsMmio0, r0 | (1u << 2)); /* Cs_Stop_Req = 1 */
        mmioW32(fPlnsOff + kRegPlnsMmio9, 0u);             /* Cs_En = 0 */
        /* Preserve pending low-16 trigger bits (e.g. bit 0 Epl0_Sw_Flip_Trig, bit 7 Gam_Sw_Flip_Trig)
         * matching Linux disp_pipe.c:383-384 crtc_write_field / disp_reg.h:47-53. */
        uint32_t r1 = mmioR32(fPlnsOff + kRegPlnsMmio1);
        if (r1 == 0xFFFFFFFFu) {
            OSAddAtomic64(1, &gCntMmioAborts);
            fCurHwEnabled = false;
            return;
        }
        mmioW32(fPlnsOff + kRegPlnsMmio1, r1 | (1u << 18) | (1u << 2));
        fCurHwEnabled = false;
    }

    void hwCursorDisableSafe(bool dropImage) {
        if (dropImage && fCursorStateLock) {
            IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
            fCurHaveImage      = false;
            fCurNeedVramReload = false;
            fCurStateSeq++;
            IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st);
        } else if (dropImage) {
            fCurHaveImage = false;
        }
        if (!fHwMmioLock) return;
        IOLockLock(fHwMmioLock);
        if (fCurHwEnabled) hwCursorDisableLocked();
        IOLockUnlock(fHwMmioLock);
    }

    void hwCursorProgramLocked(SInt32 cx, SInt32 cy, bool cvis, bool chav,
                               uint32_t cwU, uint32_t chU, uint32_t cidx) {
        if (!fCurReady || !chav || !cvis || !fConnected || !fPoweredOn ||
            fInS3 || fInReset || fFaultOffline || fVblPaused || !fMmio || !fPlnsOff ||
            gLsGopHwCursor == 0 || fHwCursorBootOff || gLsGopDisabled != 0) {
            if (fCurHwEnabled && !fInS3 && !fInReset && !fFaultOffline) hwCursorDisableLocked();
            else if (fInS3 || fInReset || fFaultOffline) fCurHwEnabled = false;
            return;
        }
        const SInt32 cw = (SInt32)cwU;
        const SInt32 ch = (SInt32)chU;
        if (cw <= 0 || ch <= 0 ||
            cx >= (SInt32)fWidth || cy >= (SInt32)fHeight ||
            cx + cw <= 0 || cy + ch <= 0) {
            if (fCurHwEnabled) hwCursorDisableLocked();
            return;
        }
        const uint32_t srcX  = (cx < 0) ? (uint32_t)(-cx) : 0u;
        const uint32_t srcY  = (cy < 0) ? (uint32_t)(-cy) : 0u;
        const uint32_t scrnX = (cx > 0) ? (uint32_t)cx : 0u;
        const uint32_t scrnY = (cy > 0) ? (uint32_t)cy : 0u;

        /* Immediate cursor flip (Cs_Vsync_On_Flip = 0, gf_kms.c:1114 / disp_crtc.c:503-504).
         * Cached via fCurSr2fSynced to avoid uncached SR_2F reads on every mouse move;
         * invalidated on modeset / DPMS / S3 / hotplug / GPU soft-reset. */
        if (fPortIdx < 4u && !fCurSr2fSynced) {
            const uint32_t sr2fOff = kSrOffTable[fPortIdx] + kRegSr2fOff;
            uint8_t cur = mmioR8(sr2fOff);
            if (cur == 0xFFu) {
                OSAddAtomic64(1, &gCntMmioAborts);
                return;
            }
            if (cur & 0x04u) mmioW8(sr2fOff, (uint8_t)(cur & ~0x04u));
            fCurSr2fSynced = true;
        }
        /* Clear Cs_Stop_Req before enabling (disp_plane.c:277-278) */
        uint32_t r0 = mmioR32(fPlnsOff + kRegPlnsMmio0);
        if (r0 == 0xFFFFFFFFu) {
            OSAddAtomic64(1, &gCntMmioAborts);
            return;
        }
        if (r0 & (1u << 2)) mmioW32(fPlnsOff + kRegPlnsMmio0, r0 & ~(1u << 2));

        const uint32_t r9 = 1u | (4u << 1) | ((chU & 0x1FFu) << 4) |
                            ((cwU & 0x1FFu) << 16) | (0u << 28);
        const uint32_t rA = (scrnY & 0x1FFFu) | ((scrnX & 0x3FFFu) << 16);
        const uint32_t rB = (srcY & 0xFFu) | ((srcX & 0xFFu) << 8) | (3u << 16);
        const uint32_t rC = (uint32_t)((fCurOff[cidx & 1u] >> 5) & 0x7FFFFFFFu);
        const uint32_t rF = (1u << 2); /* Cs_Sec=0, Cs_Snoop=0, Cs_Fb=1 */

        mmioW32(fPlnsOff + kRegPlnsMmio9, r9);
        mmioW32(fPlnsOff + kRegPlnsMmioA, rA);
        mmioW32(fPlnsOff + kRegPlnsMmioB, rB);
        mmioW32(fPlnsOff + kRegPlnsMmioC, rC);
        mmioW32(fPlnsOff + kRegPlnsMmioF, rF);

        /* Preserve pending low-16 trigger bits (especially bit 0 Epl0_Sw_Flip_Trig):
         * Linux disp_crtc.c:566 proves writing 0 clears bit 0 and disp_pipe.c:383-384 uses
         * crtc_write_field RMW. Masking with 0xFFFF0000u wiped Epl0_Sw_Flip_Trig on every cursor
         * move, causing waitFlipReady() to return early and overwrite the active frontbuffer. */
        uint32_t r1 = mmioR32(fPlnsOff + kRegPlnsMmio1);
        if (r1 == 0xFFFFFFFFu) {
            OSAddAtomic64(1, &gCntMmioAborts);
            return;
        }
        mmioW32(fPlnsOff + kRegPlnsMmio1, r1 | (1u << 18) | (1u << 2));
        fCurHwEnabled = true;
    }

    static void cursorFire(thread_call_param_t p0, thread_call_param_t) {
        LsGopFB *me = (LsGopFB *)p0;
        if (!me || me->fStopping) return;
        me->cursorApply();
    }

    void cursorApply() {
        if (!fHwMmioLock || !fCursorStateLock) return;
        IOLockLock(fHwMmioLock);
        for (int iter = 0; iter < 4; iter++) {
            if (fStopping || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0) {
                if (fInS3 || fInReset || fFaultOffline) fCurHwEnabled = false;
                break;
            }
            IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
            const SInt32   cx      = fCurX;
            const SInt32   cy      = fCurY;
            const bool     cvis    = fCurVisible;
            const bool     chav    = fCurHaveImage;
            const uint32_t cwU     = fCurW;
            const uint32_t chU     = fCurH;
            const uint32_t cidx    = fCurBufIdx & 1u;
            const uint32_t snapSeq = fCurStateSeq;
            const bool     reload  = fCurNeedVramReload;
            IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st);

            if (reload && chav && fCurHostImg && fCurKva[cidx]) {
                memcpy(fCurKva[cidx], fCurHostImg, (size_t)kCurBufBytes);
                __asm__ __volatile__("sfence" ::: "memory");
                IOInterruptState st2 = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
                if (fCurStateSeq == snapSeq) fCurNeedVramReload = false;
                IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st2);
            }

            hwCursorProgramLocked(cx, cy, cvis, chav, cwU, chU, cidx);

            IOInterruptState st3 = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
            const bool more = (fCurStateSeq != snapSeq);
            IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st3);
            if (!more) break;
            if (iter == 3 && !fStopping && !fInS3 && !fInReset && fCursorCall) {
                thread_call_enter(fCursorCall);
            }
        }
        IOLockUnlock(fHwMmioLock);
    }

    /* Build fModes[0..fModeCount-1]: mode ID 1 is startup/GOP mode, 2..N are EDID modes from DDM */
    void rebuildModeList(uint32_t bootW, uint32_t bootH) {
        if (fStateLock) IOLockLock(fStateLock);
        fModeCount     = 0;
        fDefaultModeId = 1;

        LsDdmMode edidModes[LS_DDM_MAX_MODES] = {};
        uint32_t nEdid = 0;
        if (fDdm && fModesetEnabled && fConnected && fPortIdx < LS_DDM_MAX_PORTS) {
            const uint64_t maxFb = (fSlotBytes >= (64ULL << 20)) ? (32ULL << 20) : fSlotBytes;
            nEdid = ls_ddm_get_port_modes(fDdm, fPortIdx, edidModes, LS_DDM_MAX_MODES - 1u,
                                          3840u, 2160u, maxFb);
        }

        /* Mode 1 (index 0): exact boot/GOP resolution (use EDID timing if found, else synthesized) */
        int bootMatch = -1;
        for (uint32_t i = 0; i < nEdid; i++) {
            if (edidModes[i].hdisplay == bootW && edidModes[i].vdisplay == bootH &&
                edidModes[i].vrefresh >= 59 && edidModes[i].vrefresh <= 61) {
                bootMatch = (int)i;
                break;
            }
        }
        if (bootMatch < 0) {
            for (uint32_t i = 0; i < nEdid; i++) {
                if (edidModes[i].hdisplay == bootW && edidModes[i].vdisplay == bootH) {
                    bootMatch = (int)i;
                    break;
                }
            }
        }
        if (bootMatch >= 0) {
            fModes[0] = edidModes[bootMatch];
        } else {
            fModes[0] = synthesizeTiming(bootW, bootH, 60u);
        }
        fModeCount = 1;

        /* Append all remaining distinct fixed-refresh EDID modes (is_vrr=0 -> fixed 120/60/50/30/25/24 Hz preserved!) */
        for (uint32_t i = 0; i < nEdid && fModeCount < LS_DDM_MAX_MODES; i++) {
            if ((int)i == bootMatch) continue;
            fModes[fModeCount] = edidModes[i];
            fModes[fModeCount].is_vrr = 0u;
            fModes[fModeCount].is_hdr = 0u;
            if (edidModes[i].preferred && fDefaultModeId == 1) {
                fDefaultModeId = (IODisplayModeID)(fModeCount + 1u);
            }
            fModeCount++;
        }
        fModes[0].is_vrr = 0u;
        fModes[0].is_hdr = 0u;
        if (fModes[0].preferred) {
            fDefaultModeId = 1;
        }

        /* 1.2.12: When panel supports VRR, append ONE dedicated VRR twin mode (is_vrr=1) at the highest
         * VRR-capable refresh rate per distinct resolution so macOS System Settings lists BOTH
         * "Variable (48-120 Hz)" AND fixed "120 Hz" / "60 Hz" / "50 Hz" simultaneously. */
        const uint32_t baseCount = fModeCount;
        if (vrrCapable()) {
            for (uint32_t i = 0; i < baseCount && fModeCount < LS_DDM_MAX_MODES; i++) {
                const uint16_t w = fModes[i].hdisplay;
                const uint16_t h = fModes[i].vdisplay;
                /* Skip if we already handled resolution (w, h) at an earlier index */
                bool seenRes = false;
                for (uint32_t p = 0; p < i; p++) {
                    if (fModes[p].hdisplay == w && fModes[p].vdisplay == h) { seenRes = true; break; }
                }
                if (seenRes) continue;
                int bestIdx = -1;
                uint32_t bestHz = 0u;
                for (uint32_t j = i; j < baseCount; j++) {
                    if (fModes[j].hdisplay != w || fModes[j].vdisplay != h) continue;
                    if (computeVrrBlankExt(fModes[j]) == 0u) continue;
                    uint32_t hz = fModes[j].vrefresh;
                    if (hz > bestHz) { bestHz = hz; bestIdx = (int)j; }
                }
                if (bestIdx >= 0) {
                    LsDdmMode vrrTwin = fModes[bestIdx];
                    vrrTwin.is_vrr    = 1u;
                    vrrTwin.is_hdr    = 0u;
                    vrrTwin.preferred = 0u;
                    fModes[fModeCount++] = vrrTwin;
                }
            }
        }

        /* 1.2.14: When panel advertises EDID CTA-861 Ext 0x06 ST 2084 / PQ, append HDR10 twin modes
         * (is_hdr=1, BT.2100 10-bpc) alongside the SDR modes so macOS System Settings can offer HDR. */
        const uint32_t sdrCount = fModeCount;
        if (hdrCapable()) {
            for (uint32_t i = 0; i < sdrCount && fModeCount < LS_DDM_MAX_MODES; i++) {
                if (!modeSupports10Bit(fModes[i])) continue;
                LsDdmMode hdrTwin = fModes[i];
                hdrTwin.is_hdr    = 1u;
                hdrTwin.preferred = 0u;
                fModes[fModeCount++] = hdrTwin;
            }
        }
        fCurModeId = 1;
        updateTimingLocked(fModes[0]);

        LSFB_LOG("head %u (DP_%c): mode list built (%u modes: %u fixed + %u VRR + %u HDR10, startup=%ux%u@%uHz, default_id=%u=%ux%u@%uHz)",
                 fHeadIndex, portChar(fPortIdx), fModeCount, baseCount, sdrCount - baseCount, fModeCount - sdrCount,
                 fModes[0].hdisplay, fModes[0].vdisplay, fModes[0].vrefresh,
                 (unsigned)fDefaultModeId,
                 fModes[fDefaultModeId - 1].hdisplay, fModes[fDefaultModeId - 1].vdisplay,
                 fModes[fDefaultModeId - 1].vrefresh);
        if (fStateLock) IOLockUnlock(fStateLock);
    }

    /* 1.2.30 Dekker-fenced in-flight BAR2 MMIO gate for unlocked/DDM readers (waitFlipReady, vblFire,
     * hpdPollFire, DHI underflow) so handleResetQuiesce(true) drains EVERY BAR2 reader before ls_gf_reset_hw(). */
    struct FbMmioGuard {
        const LsGopFB *fb;
        bool           active;
        explicit FbMmioGuard(const LsGopFB *f) : fb(f), active(false) {
            if (!f || !f->fMmio || f->fStopping || f->fInS3 || f->fInReset || f->fFaultOffline || gLsGopDisabled != 0)
                return;
            OSIncrementAtomic(const_cast<volatile SInt32 *>(&f->fActiveMmioOps));
            __sync_synchronize();
            if (f->fStopping || f->fInS3 || f->fInReset || f->fFaultOffline || gLsGopDisabled != 0) {
                OSDecrementAtomic(const_cast<volatile SInt32 *>(&f->fActiveMmioOps));
                return;
            }
            active = true;
        }
        ~FbMmioGuard() {
            if (active && fb) {
                __sync_synchronize();
                OSDecrementAtomic(const_cast<volatile SInt32 *>(&fb->fActiveMmioOps));
            }
        }
        explicit operator bool() const { return active; }
    };

    uint32_t readPlns1Guarded() const {
        FbMmioGuard mg(this);
        if (!mg || !fPlnsOff) return 0u;
        uint32_t v = mmioR32(fPlnsOff + 0x04u);
        if (v == 0xFFFFFFFFu) {
            OSAddAtomic64(1, &gCntMmioAborts);
            return 0u;
        }
        return v;
    }

    IOReturn waitFlipReady() const {
        if (fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0 || !fFlipReady || !fMmio || !fPlnsOff || !fPoweredOn || !gLsGopVsyncFlip)
            return kIOReturnSuccess;
        /* Reg_Plns_Mmio_1 bit 0 (Epl0_Sw_Flip_Trig) stays 1 while pending and auto-clears to 0
         * when hardware latches the new buffer at the VSync rising edge (disp_crtc.c:552-562). */
        if ((readPlns1Guarded() & 1u) == 0u) return kIOReturnSuccess;
        OSAddAtomic64(1, &gCntFlipWaits);
        for (int i = 0; i < 4; i++) {
            if (fStopping || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0) return kIOReturnSuccess;
            if ((readPlns1Guarded() & 1u) == 0u) return kIOReturnSuccess;
            IODelay(50);
        }
        for (int ms = 0; ms < 25; ms++) {
            if (fStopping || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0 || !fPoweredOn || !gLsGopVsyncFlip) return kIOReturnSuccess;
            if ((readPlns1Guarded() & 1u) == 0u) return kIOReturnSuccess;
            IOSleep(1);
        }
        if (!fInS3 && !fInReset && !fFaultOffline && gLsGopDisabled == 0 && (readPlns1Guarded() & 1u)) {
            OSAddAtomic64(1, &gCntFlipWaitTimeouts);
        }
        return kIOReturnSuccess;
    }

    IOReturn flipToOffset(uint64_t vramOff) {
        if (fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0 || !fFlipReady || !fMmio || !fPlnsOff || !fPoweredOn) return kIOReturnUnsupported;
        if (vramOff != fBar0Off && vramOff != fBackOff) return kIOReturnBadArgument;
        /* 1.2.30: Serialize shared SR_2F + Reg_Plns_Mmio_1 RMW with open-interrupt IOLock fHwMmioLock
         * (never disable CPU interrupts across PCIe BAR2 MMIO). */
        if (fHwMmioLock) IOLockLock(fHwMmioLock);
        IOReturn ret = kIOReturnSuccess;
        if (fStopping || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0 || !fFlipReady || !fMmio || !fPlnsOff || !fPoweredOn) {
            ret = kIOReturnNotReady;
        } else if (!applyVsyncOnFlipLocked(gLsGopVsyncFlip != 0, /*force=*/false)) {
            ret = kIOReturnNotReady;
        } else {
            mmioW32(fPlnsOff + 0x44u, (uint32_t)((vramOff >> 5) & 0x7fffffffu));
            uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
            if (r1 == 0xFFFFFFFFu) {
                OSAddAtomic64(1, &gCntMmioAborts);
                ret = kIOReturnNotReady;
            } else {
                mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16) | 1u);
            }
        }
        if (fHwMmioLock) IOLockUnlock(fHwMmioLock);
        return ret;
    }

    void discoverActivePlns() {
        fActivePlnsCount = 0;
        if (!fMmio) return;
        for (int i = 0; i < 4; i++) {
            uint32_t r10 = mmioR32(kPlnsOffTable[i] + 0x40u);
            uint32_t r11 = mmioR32(kPlnsOffTable[i] + 0x44u);
            uint32_t en = r10 & 1u;
            uint32_t stride = ((r10 >> 12) & 0xfffu) * 32u;
            uint32_t comp = (r10 >> 27) & 1u;
            uint64_t base = (uint64_t)(r11 & 0x7fffffffu) << 5;
            if (en && !comp && stride == fGopRowBytes && base == fBar0Off) {
                fActivePlns[fActivePlnsCount]    = kPlnsOffTable[i];
                fActivePlnsIdx[fActivePlnsCount] = (uint32_t)i;
                fActivePlnsCount++;
            }
        }
    }

    bool spawnHeadForPort(uint32_t headIdx, uint32_t portIdx, uint64_t slotBaseOff, uint64_t slotBytes,
                          const LsDdmPortInfo &portInfo, bool alreadyLitByUefi) {
        if (!fPci || !fMmioMap || !fMmio || !fDdm || headIdx == 0 || headIdx >= kMaxHeads || portIdx >= LS_DDM_MAX_PORTS)
            return false;
        if (slotBaseOff + slotBytes > kGopReserveBytes) {
            LSFB_LOG("head %u (DP_%c): slot 0x%llx + %llu MiB exceeds 128 MiB GOP reserve",
                     headIdx, 'A' + (int)portIdx, (unsigned long long)slotBaseOff,
                     (unsigned long long)(slotBytes >> 20));
            return false;
        }

        const uint64_t hPhys = fBar0PhysBase + slotBaseOff;
        const IOOptionBits kCacheShift = 28;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            hPhys, slotBytes,
            kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift),
            TASK_NULL);
        IOMemoryMap *hMap = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (md) md->release();
        if (!hMap) {
            LSFB_LOG("head %u (DP_%c): WC map failed for 0x%llx (%llu B)",
                     headIdx, 'A' + (int)portIdx, (unsigned long long)hPhys, (unsigned long long)slotBytes);
            return false;
        }

        uint32_t initW = alreadyLitByUefi ? fGopWidth : (portInfo.native_w ? portInfo.native_w : 1920u);
        uint32_t initH = alreadyLitByUefi ? fGopHeight : (portInfo.native_h ? portInfo.native_h : 1080u);
        uint32_t initPitch = alreadyLitByUefi ? fGopRowBytes : alignPitch(initW);
        uint64_t initBytes = (uint64_t)initPitch * initH;
        if (initBytes > slotBytes) {
            initW = 1920u; initH = 1080u; initPitch = alignPitch(initW); initBytes = (uint64_t)initPitch * initH;
        }

        if (alreadyLitByUefi && fSurfMap && initBytes <= fGopRowBytes * (uint64_t)fGopHeight) {
            memcpy((void *)hMap->getVirtualAddress(), (const void *)fSurfMap->getVirtualAddress(), (size_t)initBytes);
        } else {
            bzero((void *)hMap->getVirtualAddress(), (size_t)initBytes);
        }
        __sync_synchronize();

        LsGopHeadNub *nub = OSTypeAlloc(LsGopHeadNub);
        if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); hMap->release(); return false; }
        nub->setProperty("ls-head-index", (UInt64)headIdx, 32);
        nub->setProperty("ls-port-index", (UInt64)portIdx, 32);
        if (!nub->attach(fPci)) { nub->release(); hMap->release(); return false; }

        LsGopFB *fb = allocHeadFB();
        if (!fb || !fb->init()) {
            OSSafeReleaseNULL(fb);
            nub->detach(fPci); nub->release();
            hMap->release();
            return false;
        }
        fb->fIsSecondary     = true;
        fb->fHeadIndex       = headIdx;
        fb->fPortIdx         = portIdx;
        fb->fDdm             = fDdm;
        fb->fBar0PhysBase    = fBar0PhysBase;
        fb->fSurfMap         = hMap;
        fMmioMap->retain();
        fb->fMmioMap         = fMmioMap;
        fb->fMmio            = fMmio;
        fb->fPhys            = hPhys;
        fb->fBar0Off         = slotBaseOff;
        fb->fSlotBytes       = slotBytes;
        fb->fGopWidth        = initW;
        fb->fGopHeight       = initH;
        fb->fGopRowBytes     = initPitch;
        fb->fPlnsOff         = kPlnsOffTable[portIdx];
        fb->fConnected       = true;
        fb->fPoweredOn       = true;
        fb->fModesetEnabled  = fModesetEnabled;
        fb->fDpmsEnabled     = fDpmsEnabled;
        fb->fGammaEnabled    = fGammaEnabled;
        fb->fHwCursorBootOff = fHwCursorBootOff;
        fb->fHpdWakeBootOff  = fHpdWakeBootOff;
        fb->fVrrBootOff      = fVrrBootOff;
        fb->fHdrBootOff      = fHdrBootOff;
        fb->fAudioBootOff    = fAudioBootOff;
        fb->fLastS3WakeGen   = fLastS3WakeGen;

        if (portInfo.connected && portInfo.edid_blocks > 0) {
            fb->fEdidBlocks = portInfo.edid_blocks;
            memcpy(fb->fEdid, portInfo.edid, (size_t)fb->fEdidBlocks * 128u);
        }
        fb->updateVrrCapsFromPort(portInfo);
        fb->updateHdrCapsFromPort(portInfo);

        fb->updateDoubleBufferGeometry(initW, initH, initPitch);
        fb->rebuildModeList(initW, initH);

        if (alreadyLitByUefi) {
            /* Zero CRTC/PLL write: switch this port's PLNS to its independent VRAM slot */
            fb->applyVsyncOnFlip(gLsGopVsyncFlip != 0);
            uint32_t r1 = mmioR32(fb->fPlnsOff + 0x04u);
            mmioW32(fb->fPlnsOff + 0x04u, r1 | (1u << 16));
            mmioW32(fb->fPlnsOff + 0x44u, (uint32_t)((slotBaseOff >> 5) & 0x7fffffffu));
            mmioW32(fb->fPlnsOff + 0x04u, r1 | (1u << 16) | 1u);
        } else if (fModesetEnabled) {
            /* Newly hotplugged port not lit by UEFI: bring up via DDM modeset! */
            int rc = ls_ddm_set_mode(fDdm, portIdx, &fb->fModes[0], slotBaseOff, initPitch, 8u);
            fb->fHwModeApplied = (rc == 0);
            fb->fModeSwitchedByDdm = (rc == 0);
        }

        if (!fb->attach(nub) || !fb->start(nub)) {
            LSFB_LOG("head %u (DP_%c): attach/start FAILED", headIdx, 'A' + (int)portIdx);
            fb->detach(nub); fb->release();
            nub->detach(fPci); nub->release();
            return false;
        }
        fb->registerService();
        nub->registerService();
        fHeadNubs[headIdx]   = nub;
        fHeadFBs[headIdx]    = fb;
        fPortToHead[portIdx] = fb;
        fb->syncAudioPort(true);
        if (fDdm) ls_ddm_set_dp_range(fDdm, portIdx, gLsGopDpRange != 0 ? 1 : 0);
        syncHdrHead0Sysctls();
        LSFB_LOG("head %u: PUBLISHED on DP_%c/PLNS_%c (0x%x) slot=0x%llx (%llu MiB) %ux%u (edid=%u blk, modes=%u, double=%d, uefi=%d)",
                 headIdx, 'A' + (int)portIdx, 'A' + (int)portIdx, fb->fPlnsOff,
                 (unsigned long long)slotBaseOff, (unsigned long long)(slotBytes >> 20),
                 fb->fWidth, fb->fHeight, fb->fEdidBlocks, fb->fModeCount,
                 fb->fFlipReady ? 1 : 0, alreadyLitByUefi ? 1 : 0);
        return true;
    }

    /* Pre-spawn an unbound idle secondary head at boot so WindowServer opens it and registers
     * kIOFBConnectInterruptType (fConnect.proc) upfront. Zero hardware MMIO writes while unbound;
     * when a 2nd monitor is hotplugged on any free DP port, hpdPollFire binds that port here. */
    bool spawnIdleHead(uint32_t headIdx, uint64_t slotBaseOff, uint64_t slotBytes) {
        if (!fPci || !fMmioMap || !fMmio || !fDdm || headIdx == 0 || headIdx >= kMaxHeads)
            return false;
        if (slotBaseOff + slotBytes > kGopReserveBytes)
            return false;

        const uint64_t hPhys = fBar0PhysBase + slotBaseOff;
        const IOOptionBits kCacheShift = 28;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            hPhys, slotBytes,
            kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift),
            TASK_NULL);
        IOMemoryMap *hMap = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (md) md->release();
        if (!hMap) {
            LSFB_LOG("head %u (idle): WC map failed for 0x%llx (%llu B)",
                     headIdx, (unsigned long long)hPhys, (unsigned long long)slotBytes);
            return false;
        }

        const uint32_t initW = 1920u, initH = 1080u;
        const uint32_t initPitch = alignPitch(initW);
        bzero((void *)hMap->getVirtualAddress(), (size_t)((uint64_t)initPitch * initH));
        __sync_synchronize();

        LsGopHeadNub *nub = OSTypeAlloc(LsGopHeadNub);
        if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); hMap->release(); return false; }
        nub->setProperty("ls-head-index", (UInt64)headIdx, 32);
        nub->setProperty("ls-port-index", (UInt64)kUnboundPort, 32);
        if (!nub->attach(fPci)) { nub->release(); hMap->release(); return false; }

        LsGopFB *fb = allocHeadFB();
        if (!fb || !fb->init()) {
            OSSafeReleaseNULL(fb);
            nub->detach(fPci); nub->release();
            hMap->release();
            return false;
        }
        fb->fIsSecondary     = true;
        fb->fHeadIndex       = headIdx;
        fb->fPortIdx         = kUnboundPort;
        fb->fDdm             = fDdm;
        fb->fBar0PhysBase    = fBar0PhysBase;
        fb->fSurfMap         = hMap;
        fMmioMap->retain();
        fb->fMmioMap         = fMmioMap;
        fb->fMmio            = fMmio;
        fb->fPhys            = hPhys;
        fb->fBar0Off         = slotBaseOff;
        fb->fSlotBytes       = slotBytes;
        fb->fGopWidth        = initW;
        fb->fGopHeight       = initH;
        fb->fGopRowBytes     = initPitch;
        fb->fPlnsOff         = 0;
        fb->fConnected       = false;
        fb->fPoweredOn       = true;
        fb->fModesetEnabled  = fModesetEnabled;
        fb->fDpmsEnabled     = fDpmsEnabled;
        fb->fGammaEnabled    = fGammaEnabled;
        fb->fHwCursorBootOff = fHwCursorBootOff;
        fb->fHpdWakeBootOff  = fHpdWakeBootOff;
        fb->fVrrBootOff      = fVrrBootOff;
        fb->fHdrBootOff      = fHdrBootOff;
        fb->fAudioBootOff    = fAudioBootOff;
        fb->fLastS3WakeGen   = fLastS3WakeGen;

        fb->updateDoubleBufferGeometry(initW, initH, initPitch);
        fb->rebuildModeList(initW, initH);

        if (!fb->attach(nub) || !fb->start(nub)) {
            LSFB_LOG("head %u (idle): attach/start FAILED", headIdx);
            fb->detach(nub); fb->release();
            nub->detach(fPci); nub->release();
            return false;
        }
        fb->registerService();
        nub->registerService();
        fHeadNubs[headIdx] = nub;
        fHeadFBs[headIdx]  = fb;
        LSFB_LOG("v1.2.19 head %u: pre-reserved IDLE hotplug head (slot=0x%llx, %llu MiB, connected=0)",
              headIdx, (unsigned long long)slotBaseOff, (unsigned long long)(slotBytes >> 20));
        return true;
    }

    void syncConnMask() {
        if (fIsSecondary) {
            if (gHead0Fb) gHead0Fb->syncConnMask();
            return;
        }
        int mask = 0;
        for (uint32_t h = 0; h < kMaxHeads; h++) {
            LsGopFB *fb = (h == 0u) ? this : fHeadFBs[h];
            if (fb && fb->fConnected) mask |= (1 << h);
        }
        gLsGopConnMask = mask;
    }

    /* ---- Stage 5: Hotplug event handlers ---- */
    void onHotplugOut(bool skipHwMmio = false) {
        const uint32_t port = fPortIdx;
        LSFB_LOG("head %u (DP_%c): HOTPLUG OUT -> blanking & notifying macOS (skip_mmio=%d)",
                 fHeadIndex, portChar(port), skipHwMmio ? 1 : 0);
        fConnected          = false;
        fEdidBlocks         = 0;
        fGammaCached        = false;
        fGammaIdentity      = false;
        fBlackLutDeadlineNs = 0;
        fVrrOn              = false;
        fVrrCap     = false;
        fVrrDpcd    = false;
        fVrrMinHz   = 0u;
        fVrrMaxHz   = 0u;
        fVrrLinsert = 0u;
        syncVrrHead0Sysctls();
        fHdrActive      = false;
        fHdrForced      = false;
        fHdrCap         = false;
        fHdrEotfMask    = 0u;
        fHdrEdidMaxNits = 0u;
        syncHdrHead0Sysctls();
        if (!skipHwMmio) {
            hwCursorDisableSafe(true);
            syncAudioPort(false);
            if (fDdm && fDpmsEnabled && port < LS_DDM_MAX_PORTS) {
                ls_ddm_dpms(fDdm, port, 0);
            }
        } else {
            fCurVisible   = false;
            fCurHwEnabled = false;
            if (port < LS_DDM_MAX_PORTS) gLsGopAudioMask &= ~(1 << port);
        }
        if (fIsSecondary || !fFromUefiGop) {
            if (fStateLock) IOLockLock(fStateLock);
            fPortIdx       = kUnboundPort;
            fPlnsOff       = 0;
            fFlipReady     = false;
            fCurReady      = false;
            fHwModeApplied = false;
            if (fStateLock) IOLockUnlock(fStateLock);
        }
        syncConnMask();
        if (fConnect.proc) {
            fConnect.proc(fConnect.target, fConnect.ref);
        }
    }

    static uint64_t nowUptimeNs() {
        uint64_t nowAbs = mach_absolute_time();
        uint64_t nowNs  = 0;
        absolutetime_to_nanoseconds(nowAbs, &nowNs);
        return nowNs;
    }

    void requestDisplayWake() {
        if (gLsGopHpdWake == 0 || fHpdWakeBootOff) return;
        const uint64_t nowNs = nowUptimeNs();
        if (fPowerOffNs != 0 && nowNs > fPowerOffNs && (nowNs - fPowerOffNs) < kHpdWakeGraceNs) {
            LSFB_LOG("head %u (DP_%c): ignoring HPD wake within 3s DPMS-entry grace window",
                     fHeadIndex, portChar(fPortIdx));
            return;
        }
        if (OSDictionary *match = IOService::serviceMatching("IODisplayWrangler")) {
            if (IOService *wrangler = IOService::copyMatchingService(match)) {
                wrangler->activityTickle(kIOPMSuperclassPolicy1, 4);
                wrangler->release();
                OSAddAtomic64(1, &gCntHpdWakes);
                LSFB_LOG("head %u (DP_%c): HPD-in requested Display Sleep wake via IODisplayWrangler",
                         fHeadIndex, portChar(fPortIdx));
            }
            match->release();
        }
    }

    void onHotplugIn() {
        if (fPortIdx >= LS_DDM_MAX_PORTS) return;
        LSFB_LOG("head %u (DP_%c): HOTPLUG IN -> probing EDID/modes & notifying macOS", fHeadIndex, portChar(fPortIdx));
        uint32_t prefW = fWidth ? fWidth : fGopWidth;
        uint32_t prefH = fHeight ? fHeight : fGopHeight;
        LsDdmProbeResult res {};
        if (fDdm) {
            ls_ddm_detect_ports(fDdm, (uint8_t)(1u << fPortIdx), &res);
            const LsDdmPortInfo &pi = res.ports[fPortIdx];
            if (pi.connected && pi.edid_blocks > 0) {
                fEdidBlocks = pi.edid_blocks;
                memcpy(fEdid, pi.edid, (size_t)fEdidBlocks * 128u);
                if (pi.native_w && pi.native_h && pi.native_w <= 3840u && pi.native_h <= 2160u) {
                    const uint64_t natBytes = (uint64_t)alignPitch(pi.native_w) * (uint64_t)pi.native_h;
                    if (natBytes <= fSlotBytes) {
                        prefW = pi.native_w;
                        prefH = pi.native_h;
                    }
                }
            }
            updateVrrCapsFromPort(pi);
            updateHdrCapsFromPort(pi);
        }
        fConnected          = true;
        fHwModeApplied      = false; /* force re-apply on next setDisplayMode or wake */
        fGammaCached        = false; /* drop stale/idle LUT; stay Gam_En=0 until valid non-black table arrives */
        fGammaIdentity      = false;
        fBlackLutDeadlineNs = nowUptimeNs() + kBlackLutGraceNs;
        fGopWidth           = prefW;
        fGopHeight          = prefH;
        fGopRowBytes        = alignPitch(prefW);
        rebuildModeList(prefW, prefH);
        publishTimingCaps();
        if (fDdm && fModesetEnabled && fPoweredOn && fModeCount > 0) {
            /* Re-light immediately at preferred/default mode so display wakes smoothly */
            IODisplayModeID target = (fDefaultModeId >= 1 && fDefaultModeId <= fModeCount) ? fDefaultModeId : 1;
            const LsDdmMode &m = fModes[target - 1];
            uint32_t pitch = alignPitch(m.hdisplay);
            uint64_t bytes = (uint64_t)pitch * (uint64_t)m.vdisplay;
            if (bytes <= fSlotBytes) {
                if (fSurfMap) {
                    const uint64_t slice = (bytes + 0xFFFFFULL) & ~0xFFFFFULL;
                    const uint64_t clearBytes = (2ULL * slice <= fSlotBytes) ? (2ULL * slice) : bytes;
                    bzero((void *)fSurfMap->getVirtualAddress(), (size_t)clearBytes);
                    __sync_synchronize();
                }
                if (ls_ddm_set_mode(fDdm, fPortIdx, &m, fBar0Off, pitch, 8u) == 0) {
                    if (fStateLock) IOLockLock(fStateLock);
                    updateDoubleBufferGeometry(m.hdisplay, m.vdisplay, pitch);
                    fCurModeId = target;
                    fCurDepth  = 0;
                    fHwModeApplied = true;
                    fModeSwitchedByDdm = true;
                    applyVsyncOnFlip(gLsGopVsyncFlip != 0);
                    updateTimingLocked(m);
                    if (fStateLock) IOLockUnlock(fStateLock);
                }
            }
        }
        if (fDdm && fConnected && fPortIdx < LS_DDM_MAX_PORTS) {
            ls_ddm_set_dp_range(fDdm, fPortIdx, gLsGopDpRange != 0 ? 1 : 0);
        }
        syncAudioPort(true);
        syncHdrHead0Sysctls();
        syncConnMask();
        if (fConnect.proc) {
            fConnect.proc(fConnect.target, fConnect.ref);
        }
        if (!fPoweredOn) {
            requestDisplayWake();
        }
    }

    void handleFaultOffline() {
        if (fIsSecondary) {
            if (gHead0Fb) gHead0Fb->handleFaultOffline();
            return;
        }
        IOLog("LsGopFB: received LsGopFBFaultOffline from LsDRM -> detaching all 7G100 displays (no MMIO)\n");
        gLsGopDisabled = 1;
        fFaultOffline  = true;
        for (uint32_t h = 1; h < kMaxHeads; h++) {
            if (fHeadFBs[h]) fHeadFBs[h]->fFaultOffline = true;
        }
        __sync_synchronize();
        if (fHpdTimer && !fStopping && !fInS3) {
            thread_call_enter_delayed(fHpdTimer, mach_absolute_time());
        }
    }

    /* 1.2.30 GPU soft-reset BAR2 quiesce (aligned with Linux lisuan_ring.c:230-243 console_lock).
     * Called by LsDRM before/after ls_render_recover_gpu_v2():
     *   enter=true : mark fInReset on all heads and drain every head's fHwMmioLock (leaf IOLock)
     *                so no cursor/flip BAR2 MMIO overlaps ls_crtc_dpms_set / ls_gf_reset_hw.
     *   enter=false: clear fInReset on all heads and asynchronously re-apply hardware cursor state. */
    void handleResetQuiesce(bool enter) {
        if (fIsSecondary) {
            if (gHead0Fb) gHead0Fb->handleResetQuiesce(enter);
            return;
        }
        if (enter) {
            OSAddAtomic64(1, &gCntResetQuiesces);
            for (uint32_t h = 0; h < kMaxHeads; h++) {
                LsGopFB *head = (h == 0u) ? this : fHeadFBs[h];
                if (head) head->fInReset = true;
            }
            __sync_synchronize();
            for (uint32_t h = 0; h < kMaxHeads; h++) {
                LsGopFB *head = (h == 0u) ? this : fHeadFBs[h];
                if (!head || head->fStopping) continue;
                if (head->fHwMmioLock) {
                    IOLockLock(head->fHwMmioLock);
                    head->fCurSr2fSynced   = false;
                    head->fVsyncFlipCached = -1;
                    head->fCurHwEnabled    = false;
                    IOLockUnlock(head->fHwMmioLock);
                } else {
                    head->fCurSr2fSynced   = false;
                    head->fVsyncFlipCached = -1;
                    head->fCurHwEnabled    = false;
                }
                /* Also drain every unlocked/DDM BAR2 reader (waitFlipReady, vblFire, hpdPollFire, DHI) */
                for (int w = 0; w < 2000 && OSAddAtomic(0, &head->fActiveMmioOps) > 0; w++) {
                    IODelay(50);
                }
            }
        } else {
            for (uint32_t h = 0; h < kMaxHeads; h++) {
                LsGopFB *head = (h == 0u) ? this : fHeadFBs[h];
                if (head) head->fInReset = false;
            }
            __sync_synchronize();
            for (uint32_t h = 0; h < kMaxHeads; h++) {
                LsGopFB *head = (h == 0u) ? this : fHeadFBs[h];
                if (!head || head->fStopping || head->fInS3 || head->fFaultOffline || gLsGopDisabled != 0) continue;
                if (head->fCurReady && head->fCursorCall) {
                    thread_call_enter(head->fCursorCall);
                }
            }
        }
    }

    static void hpdPollFire(thread_call_param_t p0, thread_call_param_t) {
        LsGopFB *me = (LsGopFB *)p0;
        if (!me || me->fStopping || me->fInS3 || !me->fDdm) return;

        if (me->fInReset) {
            if (!me->fStopping && !me->fInS3 && me->fHpdTimer) {
                uint64_t d = 0;
                clock_interval_to_deadline(200u, kMillisecondScale, &d);
                thread_call_enter_delayed(me->fHpdTimer, d);
            }
            return;
        }

        if (!me->fDrmService && me->fS3ResumeLock) {
            IOLockLock(me->fS3ResumeLock);
            if (!me->fDrmService) me->tryBindDpeSink();
            IOLockUnlock(me->fS3ResumeLock);
        }

        if (gLsGopDisabled != 0 || me->fFaultOffline) {
            bool anyDetached = false;
            for (uint32_t h = 0; h < kMaxHeads; h++) {
                LsGopFB *head = (h == 0u) ? me : me->fHeadFBs[h];
                if (!head || !head->fConnected) continue;
                const uint32_t oldPort = head->fPortIdx;
                head->onHotplugOut(me->fFaultOffline);
                if ((head->fIsSecondary || !head->fFromUefiGop) &&
                    oldPort < LS_DDM_MAX_PORTS && me->fPortToHead[oldPort] == head) {
                    me->fPortToHead[oldPort] = nullptr;
                    if (head->fIsSecondary && head->fHeadIndex < kMaxHeads && me->fHeadNubs[head->fHeadIndex]) {
                        me->fHeadNubs[head->fHeadIndex]->setProperty("ls-port-index", (UInt64)kUnboundPort, 32);
                    }
                }
                anyDetached = true;
            }
            me->fLastHpdMask = 0u;
            (void)__sync_lock_test_and_set(&me->fPendingHpdIrqMask, 0u);
            bzero(me->fLastHpdState, sizeof(me->fLastHpdState));
            me->syncConnMask();
            if (anyDetached) {
                IOLog("LsGopFB: detached 7G100 display(s) (disable=%d fault=%d)\n",
                      gLsGopDisabled, me->fFaultOffline ? 1 : 0);
            }
            if (!me->fStopping && !me->fInS3 && me->fHpdTimer) {
                uint64_t d = 0;
                clock_interval_to_deadline(5000u, kMillisecondScale, &d);
                thread_call_enter_delayed(me->fHpdTimer, d);
            }
            return;
        }

        const uint32_t pendingIrqMask = __sync_lock_test_and_set(&me->fPendingHpdIrqMask, 0u);
        uint8_t states[LS_DDM_MAX_PORTS] = {};
        uint8_t mask = 0u;
        {
            FbMmioGuard mg(me);
            if (!mg) {
                if (!me->fStopping && !me->fInS3 && me->fHpdTimer) {
                    uint64_t d = 0;
                    clock_interval_to_deadline(200u, kMillisecondScale, &d);
                    thread_call_enter_delayed(me->fHpdTimer, d);
                }
                return;
            }
            mask = ls_ddm_poll_hpd(me->fDdm, states);
        }

        for (uint32_t p = 0; p < LS_DDM_MAX_PORTS; p++) {
            if (me->fInReset || me->fFaultOffline || gLsGopDisabled != 0) break;
            const bool nowConn = (states[p] == 1u || states[p] == 2u);
            const bool wasConn = ((me->fLastHpdMask & (1u << p)) != 0);
            const uint8_t prevState = me->fLastHpdState[p];
            me->fLastHpdState[p] = states[p];

            /* 1.2.27: Edge-triggered short-pulse IRQ_HPD (Linux gf_irq.c:139-174).
             * DPT_REG29.Hpd_Sts_O stays latched at 2 when a sink raises DP_CP_IRQ
             * (disp_dp_connector.c:1608-1644); only dispatch on a fresh HW DPE HPD IRQ
             * bit or a state transition into 2 in fallback poll mode. */
            const bool hpdEventEdge = ((pendingIrqMask & (1u << p)) != 0u) || (prevState != 2u);
            if (states[p] == 2u && wasConn && hpdEventEdge && me->fPortToHead[p] && me->fPortToHead[p]->fPoweredOn) {
                /* Short-pulse IRQ_HPD: DP sink link maintenance */
                FbMmioGuard mgIrq(me);
                if (mgIrq) ls_ddm_irq_hpd(me->fDdm, p);
            }
            if (nowConn == wasConn) continue;

            if (LsGopFB *head = me->fPortToHead[p]) {
                if (!nowConn) {
                    head->onHotplugOut();
                    if (head->fIsSecondary || !head->fFromUefiGop) {
                        me->fPortToHead[p] = nullptr;
                        if (head->fIsSecondary && head->fHeadIndex < kMaxHeads && me->fHeadNubs[head->fHeadIndex]) {
                            me->fHeadNubs[head->fHeadIndex]->setProperty("ls-port-index", (UInt64)kUnboundPort, 32);
                        }
                    }
                } else {
                    head->onHotplugIn();
                }
            } else if (nowConn) {
                const bool dualOff = PE_parse_boot_argn("-lsdualoff", nullptr, 0);
                /* Prefer binding to a pre-reserved idle head already opened by WindowServer at boot
                 * (including idle Head 0 when 7G100 booted headless with UEFI console on another GPU). */
                LsGopFB *idleHead = nullptr;
                const uint32_t maxSearch = dualOff ? 1u : kMaxHeads;
                for (uint32_t h = 0; h < maxSearch; h++) {
                    LsGopFB *cand = (h == 0u) ? me : me->fHeadFBs[h];
                    if (cand && !cand->fConnected && cand->fPortIdx >= LS_DDM_MAX_PORTS) {
                        idleHead = cand;
                        break;
                    }
                }
                if (idleHead) {
                    if (idleHead->fStateLock) IOLockLock(idleHead->fStateLock);
                    idleHead->fPortIdx = p;
                    idleHead->fPlnsOff = kPlnsOffTable[p];
                    if (idleHead->fStateLock) IOLockUnlock(idleHead->fStateLock);
                    if (idleHead->fIsSecondary && idleHead->fHeadIndex < kMaxHeads && me->fHeadNubs[idleHead->fHeadIndex]) {
                        me->fHeadNubs[idleHead->fHeadIndex]->setProperty("ls-port-index", (UInt64)p, 32);
                    }
                    me->fPortToHead[p] = idleHead;
                    LSFB_LOG("bound hotplugged DP_%c onto pre-reserved head %u (fConnect=%s)",
                          portChar(p), idleHead->fHeadIndex, idleHead->fConnect.proc ? "registered" : "none");
                    idleHead->onHotplugIn();
                    if (!me->fPoweredOn) me->requestDisplayWake();
                } else if (!dualOff) {
                    /* Fallback: dynamically spawn a new head if all pre-reserved heads are in use */
                    uint32_t freeHead = 0;
                    for (uint32_t h = 1; h < kMaxHeads; h++) {
                        if (!me->fHeadFBs[h]) { freeHead = h; break; }
                    }
                    if (freeHead > 0 && me->fNextHotplugBarOff + (32ULL << 20) <= kGopReserveBytes) {
                        LsDdmProbeResult res {};
                        ls_ddm_detect_ports(me->fDdm, (uint8_t)(1u << p), &res);
                        if (res.ports[p].connected) {
                            uint64_t avail = kGopReserveBytes - me->fNextHotplugBarOff;
                            uint64_t slotSz = (avail >= (64ULL << 20) && freeHead == 1) ? (64ULL << 20) : (32ULL << 20);
                            if (me->spawnHeadForPort(freeHead, p, me->fNextHotplugBarOff, slotSz, res.ports[p], false)) {
                                me->fNextHotplugBarOff += slotSz;
                                if (!me->fPoweredOn) me->requestDisplayWake();
                            }
                        }
                    }
                }
            }
        }
        me->fLastHpdMask = mask;
        me->syncConnMask();

        if (!me->fStopping && !me->fInS3 && me->fHpdTimer) {
            uint64_t d = 0;
            uint32_t periodMs = (gLsGopHwHpd != 0 && gLsGopDpeBound != 0) ? 5000u : 1000u;
            clock_interval_to_deadline(periodMs, kMillisecondScale, &d);
            thread_call_enter_delayed(me->fHpdTimer, d);
        }
    }

    void tryBindDpeSink() {
        if (fIsSecondary || fStopping || fDrmService) return;
        OSDictionary *match = IOService::serviceMatching("LsDRMDevice");
        if (!match) return;
        IOService *drm = IOService::copyMatchingService(match);
        match->release();
        if (!drm) return;
        IOReturn r = drm->callPlatformFunction(LS_DRM_REG_DPE_SINK_FN, false, (void *)this, nullptr, nullptr, nullptr);
        if (r == kIOReturnSuccess) {
            fDrmService    = drm;
            gLsGopDpeBound = 1;
            LSFB_LOG("bound Vector 1 DPE IRQ sink to LsDRMDevice (hw_vsync=%d hw_hpd=%d)",
                     gLsGopHwVsync, gLsGopHwHpd);
            return;
        }
        drm->release();
    }

    void unbindDpeSink() {
        IOService *drm = nullptr;
        if (fS3ResumeLock) {
            IOLockLock(fS3ResumeLock);
            drm = fDrmService;
            fDrmService = nullptr;
            IOLockUnlock(fS3ResumeLock);
        } else {
            drm = fDrmService;
            fDrmService = nullptr;
        }
        if (!drm) return;
        gLsGopDpeBound = 0;
        drm->callPlatformFunction(LS_DRM_REG_DPE_SINK_FN, false, nullptr, nullptr, nullptr, nullptr);
        drm->release();
    }

    void handleDpeIrq(uint32_t vsyncMask, uint32_t hpdMask) {
        if (fIsSecondary || fStopping || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0) return;
        if (vsyncMask && gLsGopHwVsync != 0) {
            const uint64_t nowNs = nowUptimeNs();
            for (uint32_t p = 0; p < LS_DDM_MAX_PORTS; p++) {
                if ((vsyncMask & (1u << p)) == 0u) continue;
                LsGopFB *head = fPortToHead[p];
                if (!head || head->fStopping || !head->fConnected || !head->fPoweredOn || head->fVblPaused) continue;
                head->fLastHwVblNs = nowNs;
                OSAddAtomic64(1, &gCntHwVblDeliveries);
                Irq vbl = head->fVbl;
                if (vbl.proc) {
                    vbl.proc(vbl.target, vbl.ref);
                }
            }
        }
        if (hpdMask && gLsGopHwHpd != 0) {
            (void)__sync_fetch_and_or(&fPendingHpdIrqMask, (uint32_t)(hpdMask & 0x0Fu));
            OSAddAtomic64(1, &gCntHwHpdEvents);
            if (fHpdTimer) {
                thread_call_enter_delayed(fHpdTimer, mach_absolute_time());
            }
        }
    }

    void armHpdPoller() {
        if (fIsSecondary || !fDdm || PE_parse_boot_argn("-lshpdoff", nullptr, 0)) return;
        fHpdTimer = thread_call_allocate(hpdPollFire, this);
        if (fHpdTimer) {
            uint64_t d = 0;
            clock_interval_to_deadline(2000, kMillisecondScale, &d); /* first poll 2s after boot */
            thread_call_enter_delayed(fHpdTimer, d);
            LSFB_LOG("HPD hotplug poller armed (1 Hz, initial mask=0x%x)", fLastHpdMask);
        }
    }

    void rearmHpdPoller() {
        if (fIsSecondary || fStopping || fInS3 || !fHpdTimer) return;
        (void)__sync_lock_test_and_set(&fPendingHpdIrqMask, 0u);
        bzero(fLastHpdState, sizeof(fLastHpdState));
        uint64_t d = 0;
        clock_interval_to_deadline(2000, kMillisecondScale, &d);
        thread_call_enter_delayed(fHpdTimer, d);
    }

    void rearmVblTimer() {
        if (fStopping || fInS3 || !fVblTimer) return;
        uint64_t d = 0;
        const uint64_t frameNs = fFrameNs ? fFrameNs : 16666667ULL;
        clock_interval_to_deadline((uint32_t)(frameNs / 1000ULL), kMicrosecondScale, &d);
        fVblNext = d;
        thread_call_enter_delayed(fVblTimer, d);
    }

    /* 1.2.20 / 1.2.27 / 1.2.29 Phase 1 S3 sleep/wake helpers (NVRMFB nvrm-fb.cpp:5532-5642 + Linux lisuan_drv.c:1075-1156) */
    void enterS3Suspend(const char *reason) {
        if (fStateLock) IOLockLock(fStateLock);
        fS3WakeEpoch++;
        if (fS3WakeCall && thread_call_cancel(fS3WakeCall)) {
            fS3WakePending = false;
        }
        if (fStateLock) IOLockUnlock(fStateLock);
        if (fInS3) return;
        fInS3          = true;
        fS3Slept       = true;
        fHwModeApplied = false;
        fVblPaused     = true;
        __sync_synchronize();
        if (gHead0Fb) gHead0Fb->markS3SuspendPending();
        if (!fIsSecondary && fHpdTimer) thread_call_cancel(fHpdTimer);
        if (fVblTimer) thread_call_cancel(fVblTimer);
        hwCursorDisableSafe(false);
        IOLog("LsGopFB: head %u (DP_%c): S3 suspend [%s] (timers paused, hwcur off, willSleepOff=%d paging=%d)\n",
              fHeadIndex, portChar(fPortIdx), reason ? reason : "pm", (int)fWillSleepOff, pagingState ? 1 : 0);
    }

    static IOReturn sleepTap(OSObject *self, void *, IOFramebuffer *, IOIndex event, void *info) {
        LsGopFB *fb = OSDynamicCast(LsGopFB, self);
        if (!fb || info) return kIOReturnSuccess;
        if (event == kIOFBNotifyWillSleep) {
            OSIncrementAtomic(&fb->fWillSleepOff);
            /* 1.2.27: Quiesce timers & mark real S3 on kIOFBNotifyWillSleep so both direct S3
             * and Display-Sleep-then-S3 enter S3 cleanly before PCI D3 (NVRMFB nvrm-fb.cpp:5613). */
            fb->enterS3Suspend("WillSleep");
        } else if (event == kIOFBNotifyDidWake && fb->fWillSleepOff > 0) {
            SInt32 prev = OSDecrementAtomic(&fb->fWillSleepOff);
            if (prev <= 1 && fb->fInS3 && fb->fPoweredOn) {
                /* System sleep vetoed/aborted before setPowerState(0): restore live timers & cursor */
                fb->fInS3      = false;
                fb->fS3Slept   = false;
                fb->fVblPaused = false;
                __sync_synchronize();
                fb->rearmVblTimer();
                if (!fb->fIsSecondary) fb->rearmHpdPoller();
                fb->restoreHwCursorAfterDpms();
                IOLog("LsGopFB: head %u (DP_%c): S3 aborted before power-off, timers restored\n",
                      fb->fHeadIndex, portChar(fb->fPortIdx));
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn familyDidWakeGated(void *, void *, void *, void *) {
        const SInt32 owed = fWillSleepOff;
        IOReturn r1 = deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)true);
        IOReturn r2 = deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)false);
        for (SInt32 i = 1; i < owed; ++i) {
            r2 = deliverFramebufferNotification(kIOFBNotifyDidWake, (void *)false);
        }
        IOReturn r3 = deliverFramebufferNotification(kIOFBNotifyDidPowerOn, (void *)false);
        pagingState = true;
        fWakeGate->commandWakeup(&fServerConnect, false);
        IOLog("LsGopFB: head %u S3 familyDidWake: DidWake(true)=0x%x DidWake(false)x%d=0x%x DidPowerOn=0x%x paging=1 WindowServer woken\n",
              fHeadIndex, (unsigned)r1, owed > 1 ? (int)owed : 1, (unsigned)r2, (unsigned)r3);
        fWillSleepOff = 0;
        return kIOReturnSuccess;
    }

    void familyDidWake() {
        IOWorkLoop *wl = getWorkLoop();
        if (!fWakeGate && wl) {
            fWakeGate = IOCommandGate::commandGate(this);
            if (fWakeGate && wl->addEventSource(fWakeGate) != kIOReturnSuccess) {
                OSSafeReleaseNULL(fWakeGate);
            }
        }
        if (!fWakeGate) {
            IOLog("LsGopFB: head %u WARNING: no IOCommandGate on framebuffer workloop — WindowServer may stay waiting for pagingState\n",
                  fHeadIndex);
            return;
        }
        fWakeGate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &LsGopFB::familyDidWakeGated));
    }

    void markS3SuspendPending() {
        if (fIsSecondary) return;
        if (fS3ResumeLock) IOLockLock(fS3ResumeLock);
        fS3DdmPending = true;
        fS3DdmOk      = false;
        if (fS3ResumeLock) IOLockUnlock(fS3ResumeLock);
    }

    void queryDrmS3WakeGen(uint32_t *wakeGenOut, bool *drmPresentOut, bool *drmReadyOut) {
        if (fIsSecondary) {
            if (gHead0Fb) {
                gHead0Fb->queryDrmS3WakeGen(wakeGenOut, drmPresentOut, drmReadyOut);
            } else {
                if (drmPresentOut) *drmPresentOut = false;
                if (drmReadyOut)   *drmReadyOut   = true;
            }
            return;
        }
        IOService *drm = nullptr;
        if (fS3ResumeLock) {
            IOLockLock(fS3ResumeLock);
            if (!fDrmService && !fPoweredOn) tryBindDpeSink();
            drm = fDrmService;
            if (drm) drm->retain();
            IOLockUnlock(fS3ResumeLock);
        }
        if (!drm) {
            if (drmPresentOut) *drmPresentOut = false;
            if (drmReadyOut)   *drmReadyOut   = true;
            return;
        }
        uint32_t gen = 0u;
        /* 1.2.28: Use 1 ms non-blocking probe on gIOPMWorkLoop (never block 5000 ms on the
         * single PM thread where LsDRMDevice::setPowerState(1) may be queued behind us!).
         * When LsDRM is already ready (normal DPMS wake or post-LsDRM S3), returns in <5 us;
         * when LsDRM has not resumed yet (fS3HwState==0), returns kIOReturnNotReady in 1 ms. */
        IOReturn wr = drm->callPlatformFunction(LS_DRM_S3_WAIT_READY_FN, false,
                                                (void *)(uintptr_t)1u,
                                                &gen, nullptr, nullptr);
        drm->release();
        if (wakeGenOut)    *wakeGenOut    = gen;
        if (drmPresentOut) *drmPresentOut = true;
        if (drmReadyOut)   *drmReadyOut   = (wr == kIOReturnSuccess);
    }

    bool ensureS3HardwareResumed(uint32_t triggerWakeGen = 0u, bool forceDrmWait = false, uint32_t *resumedGenOut = nullptr) {
        if (fIsSecondary) return gHead0Fb ? gHead0Fb->ensureS3HardwareResumed(triggerWakeGen, forceDrmWait, resumedGenOut) : false;
        if (!fS3ResumeLock) return true;
        IOLockLock(fS3ResumeLock);
        const bool needGenResume = (triggerWakeGen != 0u && triggerWakeGen != fS3ResumedGen);
        if (!fS3DdmPending && !needGenResume && !forceDrmWait) {
            bool ok = fS3DdmOk;
            if (resumedGenOut) *resumedGenOut = fS3ResumedGen;
            IOLockUnlock(fS3ResumeLock);
            return ok;
        }

        uint64_t t0Abs = 0ULL;
        clock_get_uptime(&t0Abs);
        uint32_t wakeGen = 0u;
        bool drmReady = false;
        if (!fDrmService) tryBindDpeSink();
        if (fDrmService) {
            /* 1.2.29: Runs off gIOPMWorkLoop on fS3WakeCall thread (after kIOPMAckImplied unblocked
             * sibling LsDRMDevice::setPowerState(1) under IOPMStrictTreeOrder=Yes). Wait up to
             * 2 x 10s (LsDRM 1.3.62 cap=10s/call) for huge High-VRAM restores while failing fast
             * if LsDRM aborts early (fS3HwState=-1). */
            IOReturn wr = kIOReturnNotReady;
            for (int attempt = 0; attempt < 2 && !fStopping; attempt++) {
                uint64_t a0 = 0ULL, a1 = 0ULL, aDurNs = 0ULL;
                clock_get_uptime(&a0);
                wr = fDrmService->callPlatformFunction(LS_DRM_S3_WAIT_READY_FN, false,
                                                       (void *)(uintptr_t)10000u,
                                                       &wakeGen, nullptr, nullptr);
                clock_get_uptime(&a1);
                absolutetime_to_nanoseconds(a1 - a0, &aDurNs);
                if (wr == kIOReturnSuccess) {
                    drmReady = true;
                    break;
                }
                if ((aDurNs / 1000000ULL) < 9000ULL) {
                    break; /* LsDRM explicitly aborted (fS3HwState < 0); don't burn another 10s */
                }
            }
            if (!drmReady) {
                IOLog("LsGopFB: S3 wake WARNING: LsDRM wait returned 0x%x (gen=%u)\n", (unsigned)wr, wakeGen);
            }
        } else {
            /* Standalone LsGopFB fallback (no LsDRM loaded): enable PCI Memory & poll DMC 0x22cc28 directly */
            if (fPci && fPci->configRead16(kIOPCIConfigVendorID) == kLisuanVendor) {
                fPci->setMemoryEnable(true);
                if (fMmio) {
                    for (uint32_t ms = 0u; ms < 3000u; ms++) {
                        if (mmioR32(0x22cc28u) == 0xdeadbeefu) { drmReady = true; break; }
                        IOSleep(1);
                    }
                    if (!drmReady) {
                        uint32_t fbCfg = mmioR32(0x22cc2cu);
                        if (fbCfg == 0x12121212u || fbCfg == 0x24242424u) drmReady = true;
                    }
                }
            }
        }

        /* 1.2.28: If a sibling head already completed ls_ddm_resume_hw() for this fresh wakeGen
         * while both heads entered asynchronously with forceDrmWait=true, reuse its result! */
        if (!fS3DdmPending && drmReady && wakeGen != 0u && wakeGen == fS3ResumedGen && fS3DdmOk) {
            if (resumedGenOut) *resumedGenOut = fS3ResumedGen;
            IOLockUnlock(fS3ResumeLock);
            return true;
        }

        uint16_t vid   = fPci ? fPci->configRead16(kIOPCIConfigVendorID) : 0u;
        uint32_t dmc   = (vid == kLisuanVendor && fMmio) ? mmioR32(0x22cc28u) : 0u;
        uint32_t fbCfg = (vid == kLisuanVendor && fMmio) ? mmioR32(0x22cc2cu) : 0u;
        /* Trust LsDRM barrier authority when LsDRM is present; standalone checks dmc/fbCfg directly */
        bool ok = fDrmService ? (vid == kLisuanVendor && drmReady)
                              : (vid == kLisuanVendor && (dmc == 0xdeadbeefu || fbCfg == 0x12121212u || fbCfg == 0x24242424u));
        int ddmRc = 0;
        if (ok && fDdm && !fS3DdmBootOff) {
            ddmRc = ls_ddm_resume_hw(fDdm);
            if (ddmRc != 0) ok = false;
        }
        fS3DdmOk      = ok;
        fS3DdmPending = false;
        if (drmReady && wakeGen != 0u) {
            fS3ResumedGen = wakeGen;
        } else if (triggerWakeGen != 0u) {
            fS3ResumedGen = triggerWakeGen;
        }
        if (resumedGenOut) *resumedGenOut = fS3ResumedGen;

        uint64_t t1Abs = 0ULL, durNs = 0ULL;
        clock_get_uptime(&t1Abs);
        absolutetime_to_nanoseconds(t1Abs - t0Abs, &durNs);
        IOLog("LsGopFB: S3 HW resume barrier done in %llu ms (drm=%d gen=%u vid=0x%04x dmc=0x%08x fb=0x%08x ddm_hw_init=%d skip=%d -> ok=%d)\n",
              (unsigned long long)(durNs / 1000000ULL), drmReady ? 1 : 0, wakeGen, vid, dmc, fbCfg, ddmRc,
              fS3DdmBootOff ? 1 : 0, ok ? 1 : 0);
        IOLockUnlock(fS3ResumeLock);
        return ok;
    }

    void completeS3Wake(uint32_t targetGen, bool forceDrmWait, uint32_t wakeEpoch, bool hasEpoch) {
        uint32_t resumedGen = targetGen;
        const bool hwOk = gHead0Fb
            ? gHead0Fb->ensureS3HardwareResumed(targetGen, forceDrmWait, &resumedGen)
            : true;
        if (hasEpoch) {
            bool aborted = false;
            if (fStateLock) IOLockLock(fStateLock);
            if (fStopping || wakeEpoch != fS3WakeEpoch) {
                if (fS3WakeScheduledEpoch == wakeEpoch) fS3WakePending = false;
                aborted = true;
            }
            if (fStateLock) IOLockUnlock(fStateLock);
            if (aborted) {
                IOLog("LsGopFB: head %u (DP_%c): S3 wake aborted (stopping=%d epoch=%u cur=%u)\n",
                      fHeadIndex, portChar(fPortIdx), fStopping ? 1 : 0, wakeEpoch, fS3WakeEpoch);
                return;
            }
        }
        if (resumedGen != 0u) {
            fLastS3WakeGen = resumedGen;
        }
        fInS3 = false;
        __sync_synchronize();
        if (hwOk) {
            /* 1.2.28: Serialize cross-head DDM modeset + HW cursor restore (fDdm has no internal lock).
             * Lock order: fS3ResumeLock -> fStateLock (never held across notifyDrmFbResumed or familyDidWake). */
            IOLock *ddmLock = gHead0Fb ? gHead0Fb->fS3ResumeLock : nullptr;
            if (ddmLock) IOLockLock(ddmLock);
            applyPowerState(true, /*forceS3Modeset=*/true);
            restoreHwCursorAfterS3();
            if (ddmLock) IOLockUnlock(ddmLock);
        }
        rearmVblTimer();
        if (!fIsSecondary && hwOk) {
            rearmHpdPoller();
            notifyDrmFbResumed();
        }
        fS3Slept = false;
        if (!pagingState) {
            familyDidWake();
        } else {
            handleEvent(kIOFBNotifyDidPowerOn);
        }
        IOLog("LsGopFB: head %u (DP_%c): S3 wake complete (hwOk=%d powered=%d paging=%d gen=%u async=%d)\n",
              fHeadIndex, portChar(fPortIdx), hwOk ? 1 : 0, fPoweredOn ? 1 : 0,
              pagingState ? 1 : 0, fLastS3WakeGen, hasEpoch ? 1 : 0);
        if (hasEpoch) {
            if (fStateLock) IOLockLock(fStateLock);
            if (fS3WakeScheduledEpoch == wakeEpoch) fS3WakePending = false;
            if (fStateLock) IOLockUnlock(fStateLock);
        }
    }

    static void s3WakeFire(thread_call_param_t p0, thread_call_param_t) {
        LsGopFB *me = (LsGopFB *)p0;
        if (!me) return;
        uint32_t targetGen = 0u;
        bool forceDrmWait  = false;
        uint32_t myEpoch   = 0u;
        bool skip          = false;
        if (me->fStateLock) IOLockLock(me->fStateLock);
        targetGen    = me->fS3WakeTargetGen;
        forceDrmWait = me->fS3WakeForceDrmWait;
        myEpoch      = me->fS3WakeScheduledEpoch;
        if (me->fStopping || myEpoch != me->fS3WakeEpoch) {
            if (me->fS3WakeScheduledEpoch == myEpoch) me->fS3WakePending = false;
            skip = true;
        }
        if (me->fStateLock) IOLockUnlock(me->fStateLock);
        if (skip) return;
        me->completeS3Wake(targetGen, forceDrmWait, myEpoch, /*hasEpoch=*/true);
    }

    void notifyDrmFbResumed() {
        if (fIsSecondary) return;
        IOService *drm = nullptr;
        if (fS3ResumeLock) {
            IOLockLock(fS3ResumeLock);
            drm = fDrmService;
            if (drm) drm->retain();
            IOLockUnlock(fS3ResumeLock);
        }
        if (!drm) return;
        drm->callPlatformFunction(LS_DRM_S3_FB_RESUMED_FN, false, nullptr, nullptr, nullptr, nullptr);
        drm->release();
    }

    void restoreHwCursorAfterDpms() {
        if (gLsGopHwCursor == 0 || fHwCursorBootOff || !fCurReady || !fHwMmioLock) return;
        if (fInS3 || fInReset || fFaultOffline) return;
        IOLockLock(fHwMmioLock);
        fCurSr2fSynced   = false;
        fVsyncFlipCached = -1;
        IOLockUnlock(fHwMmioLock);
        cursorApply();
    }

    void restoreHwCursorAfterS3() {
        if (gLsGopHwCursor == 0 || fHwCursorBootOff || !fCurReady || !fHwMmioLock || !fCursorStateLock) return;
        if (!fCurHostImg || fInS3 || fInReset || fFaultOffline) return;
        IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
        const bool haveImg = fCurHaveImage;
        if (haveImg) {
            fCurNeedVramReload = true;
            fCurStateSeq++;
        }
        IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st);
        if (!haveImg) return;
        IOLockLock(fHwMmioLock);
        fCurSr2fSynced   = false;
        fVsyncFlipCached = -1;
        IOLockUnlock(fHwMmioLock);
        cursorApply();
    }

    /* ---- Stage 5: Sleep / Wake DPMS & Phase 1 S3 ---- */
    void applyPowerState(bool on, bool forceS3Modeset = false) {
        if (on == fPoweredOn && !forceS3Modeset) return;
        fPoweredOn = on;
        if (!on) {
            fVblPaused  = true;
            fPowerOffNs = nowUptimeNs();
        } else {
            fPowerOffNs = 0;
        }
        if (fFaultOffline || gLsGopDisabled != 0 || !fDdm || !fDpmsEnabled || fPortIdx >= LS_DDM_MAX_PORTS) {
            if (on) fVblPaused = false;
            return;
        }
        if (on && !fConnected) {
            fVblPaused = false;
            return;
        }

        if (!on) {
            LSFB_LOG("head %u (DP_%c): power OFF (DPMS sleep)", fHeadIndex, portChar(fPortIdx));
            hwCursorDisableSafe(false);
            syncAudioPort(false);
            ls_ddm_dpms(fDdm, fPortIdx, 0);
        } else {
            LSFB_LOG("head %u (DP_%c): power ON (%s)", fHeadIndex, portChar(fPortIdx),
                     forceS3Modeset ? "S3 wake" : "DPMS wake");
            if (forceS3Modeset) {
                fBlackLutDeadlineNs = nowUptimeNs() + kBlackLutGraceNs;
            }
            const bool plnsAlive = (!forceS3Modeset && fMmio && fPlnsOff)
                                 ? ((mmioR32(fPlnsOff + 0x40u) & 1u) != 0) : false;
            /* 1.2.27: On plain Display Sleep wake, prefer lightweight DPMS ON (Linux
             * disp_crtc.c:184-202 + disp_dp_encoder.c:1732-1804) when DDM already owns the mode
             * and PLNS is intact. Fall back to full modeset on real S3, dead PLNS, first UEFI-GOP
             * wake (!fModeSwitchedByDdm), or DPMS error. */
            bool needFullModeset = forceS3Modeset || !plnsAlive || !fModeSwitchedByDdm;
            if (!needFullModeset) {
                int dpmsRc = ls_ddm_dpms(fDdm, fPortIdx, 1);
                if (dpmsRc == 0) {
                    applyVsyncOnFlip(gLsGopVsyncFlip != 0);
                    if (fMmio && fPlnsOff) {
                        uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
                        mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16));
                    }
                } else {
                    LSFB_ERR("head %u (DP_%c): DPMS wake rc=%d, falling back to full modeset",
                             fHeadIndex, portChar(fPortIdx), dpmsRc);
                    needFullModeset = true;
                }
            }
            if (needFullModeset && fModesetEnabled && fCurModeId >= 1 && fCurModeId <= (IODisplayModeID)fModeCount) {
                const LsDdmMode &m = fModes[fCurModeId - 1];
                const uint32_t pitch = alignPitch(m.hdisplay);
                const uint64_t bytes = (uint64_t)pitch * (uint64_t)m.vdisplay;
                if (bytes <= fSlotBytes) {
                    if (fSurfMap && (forceS3Modeset || !plnsAlive || fWidth != m.hdisplay || fHeight != m.vdisplay || fRowBytes != pitch)) {
                        const uint64_t slice = (bytes + 0xFFFFFULL) & ~0xFFFFFULL;
                        const uint64_t clearBytes = (2ULL * slice <= fSlotBytes) ? (2ULL * slice) : bytes;
                        bzero((void *)fSurfMap->getVirtualAddress(), (size_t)clearBytes);
                        __sync_synchronize();
                    }
                    int msRc = ls_ddm_set_mode_hdr(fDdm, fPortIdx, &m, fBar0Off, pitch,
                                                   (fHdrActive || fCurDepth == 1) ? 10u : 8u,
                                                   fHdrActive ? 1 : 0, fHdrActive ? &fHdrMeta : nullptr);
                    if (msRc == 0) {
                        if (fStateLock) IOLockLock(fStateLock);
                        updateDoubleBufferGeometry(m.hdisplay, m.vdisplay, pitch);
                        fHwModeApplied = true;
                        fModeSwitchedByDdm = true;
                        applyVsyncOnFlip(gLsGopVsyncFlip != 0);
                        updateTimingLocked(m);
                        if (fStateLock) IOLockUnlock(fStateLock);
                    }
                    if (forceS3Modeset) {
                        IOLog("LsGopFB: head %u (DP_%c): S3 modeset %ux%u@%uHz -> rc=%d\n",
                              fHeadIndex, portChar(fPortIdx), m.hdisplay, m.vdisplay, m.vrefresh, msRc);
                    }
                }
            } else if (needFullModeset) {
                ls_ddm_dpms(fDdm, fPortIdx, 1);
                applyVsyncOnFlip(gLsGopVsyncFlip != 0);
                if (fMmio && fPlnsOff) {
                    uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
                    mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16));
                }
            }
            fVblPaused = false;
            if (forceS3Modeset) {
                ls_ddm_set_dp_range(fDdm, fPortIdx, gLsGopDpRange != 0 ? 1 : 0);
            }
            reapplyCachedGamma();
            if (fVrrOn && vrrCapable() && fCurModeId >= 1 && fCurModeId <= (IODisplayModeID)fModeCount) {
                uint32_t lins = 0u;
                if (ls_ddm_set_freesync(fDdm, fPortIdx, &fModes[fCurModeId - 1], 1, &lins) == 0) {
                    fVrrLinsert = lins;
                    syncVrrHead0Sysctls();
                }
            }
            syncAudioPort(true);
            if (!forceS3Modeset) {
                restoreHwCursorAfterDpms();
            }
        }
    }

    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        LsGopFB *me = (LsGopFB *)p0;
        if (me->fStopping || me->fInS3) return;
        const uint64_t frameNs = me->fFrameNs ? me->fFrameNs : 16666667ULL;
        const uint64_t wdCand  = (frameNs * 5ULL) / 2ULL;
        const uint64_t watchdogNs = (wdCand > 50000000ULL) ? wdCand : 50000000ULL;
        const uint64_t nowNs = nowUptimeNs();
        const uint64_t lastHw = me->fLastHwVblNs;
        if (gLsGopHwVsync != 0 && !me->fVblPaused && me->fPoweredOn &&
            lastHw != 0ULL && nowNs >= lastHw && (nowNs - lastHw) < watchdogNs) {
            /* Hardware Vector 1 DPE VSync is healthy: skip software VBL to avoid double-fire
             * and sleep at lightweight watchdog cadence (auto-recovers within <= 2.5 frames if IRQ stops). */
            me->fHwVblActive = true;
            uint64_t wdDelta = 0;
            nanoseconds_to_absolutetime(watchdogNs / 2ULL, &wdDelta);
            me->fVblNext = mach_absolute_time() + wdDelta;
            thread_call_enter_delayed(me->fVblTimer, me->fVblNext);
            return;
        }
        if (me->fHwVblActive) {
            me->fHwVblActive = false;
            if (gLsGopHwVsync != 0 && !me->fVblPaused && me->fPoweredOn) {
                OSAddAtomic64(1, &gCntVblFallbacks);
            }
        }
        if (!me->fVblPaused && me->fVbl.proc) {
            me->fVbl.proc(me->fVbl.target, me->fVbl.ref);
        }
        uint64_t nextDelayNs = frameNs;
        if (gLsGopVsyncFlip != 0 && !me->fVrrOn && !me->fVblPaused && me->fPoweredOn &&
            !me->fInReset && !me->fFaultOffline && gLsGopDisabled == 0 &&
            me->fMmio && me->fPlnsOff && me->fVtotal > me->fVdisplay && me->fVdisplay > 0u) {
            /* Phase-lock VBL timer to live hardware vertical scanline Rback_Vcounter (PLNS+0xb0,
             * gf_kms.c:1611: [0..vdisplay-1] active, [vdisplay..vtotal-1] VBlank). */
            uint32_t r2c = 0xFFFFFFFFu;
            {
                FbMmioGuard mg(me);
                if (mg) r2c = me->mmioR32(me->fPlnsOff + kRegPlnsMmio2c);
            }
            const uint32_t vcnt  = (r2c == 0xFFFFFFFFu) ? me->fVtotal : (r2c & 0x1fffu);
            const uint32_t vdisp = me->fVdisplay;
            const uint32_t vtot  = me->fVtotal;
            if (vcnt < vtot) {
                uint32_t lines = (vcnt < vdisp) ? (vdisp - vcnt) : ((vtot - vcnt) + vdisp);
                if (lines < (vtot / 2u)) lines += vtot;
                uint64_t estNs = (frameNs * (uint64_t)lines) / (uint64_t)vtot;
                if (estNs >= frameNs / 2ULL && estNs <= (frameNs * 3ULL) / 2ULL) {
                    nextDelayNs = estNs;
                    OSAddAtomic64(1, &gCntVblLocks);
                }
            }
        }
        uint64_t delta = 0;
        nanoseconds_to_absolutetime(nextDelayNs, &delta);
        uint64_t now = mach_absolute_time();
        me->fVblNext = now + delta;
        thread_call_enter_delayed(me->fVblTimer, me->fVblNext);
    }

    void armVbl() {
        fVblTimer = thread_call_allocate(vblFire, this);
        if (fVblTimer) {
            uint64_t d = 0;
            clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
            fVblNext = d;
            thread_call_enter_delayed(fVblTimer, d);
        }
    }

    bool probeFirmwareGop(IOPCIDevice *pci, GopGeom *out, uint64_t *bar0PhysOut) {
        PE_Video v {};
        if (IOService::getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess) {
            LSFB_LOG("no console info - UEFI GOP not on this GPU");
            return false;
        }
        BarDesc bars[6];
        unsigned n = 0;
        static const uint8_t kRegs[6] = {
            kIOPCIConfigBaseAddress0, kIOPCIConfigBaseAddress1, kIOPCIConfigBaseAddress2,
            kIOPCIConfigBaseAddress3, kIOPCIConfigBaseAddress4, kIOPCIConfigBaseAddress5
        };
        for (uint8_t r : kRegs) {
            if (IODeviceMemory *m = pci->getDeviceMemoryWithRegister(r)) {
                bars[n].phys = m->getPhysicalAddress();
                bars[n].len  = m->getLength();
                n++;
            }
        }
        if (!validateGopGeometry(v, bars, n, out)) {
            LSFB_LOG("console 0x%llx %lux%lu pitch=%lu bpp=%lu is not in 7G100 BAR0",
                     (unsigned long long)v.v_baseAddr, v.v_width, v.v_height, v.v_rowBytes, v.v_depth);
            return false;
        }
        if (bar0PhysOut) {
            *bar0PhysOut = (out->bar == 0) ? bars[0].phys : out->phys;
        }
        return true;
    }

    bool mapFirmwareFramebuffer(const GopGeom &g, uint64_t bar0Phys, uint64_t desiredSlotBytes) {
        fBar0PhysBase = bar0Phys;
        uint64_t mapBytes = g.bytes;
        if (g.bar == 0 && g.bar_off == 0) {
            if (desiredSlotBytes >= g.bytes && desiredSlotBytes <= kGopReserveBytes) {
                mapBytes = desiredSlotBytes;
            }
        }
        const IOOptionBits kCacheShift = 28;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            g.phys, mapBytes,
            kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift),
            TASK_NULL);
        fSurfMap = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (md) md->release();
        if (!fSurfMap) {
            LSFB_LOG("WC map failed for 0x%llx (%llu B)", (unsigned long long)g.phys, (unsigned long long)mapBytes);
            return false;
        }
        fPhys = g.phys; fBytes = g.bytes; fBar0Off = g.bar_off; fSlotBytes = mapBytes;
        fWidth = fGopWidth = g.width;
        fHeight = fGopHeight = g.height;
        fRowBytes = fGopRowBytes = g.pitch;
        fFromUefiGop = true;
        LSFB_LOG("adopted GOP %ux%u pitch=%u at 0x%llx (BAR%u +0x%llx, pre-mapped %llu MiB WC)",
                 fWidth, fHeight, fRowBytes, (unsigned long long)fPhys, g.bar,
                 (unsigned long long)g.bar_off, (unsigned long long)(mapBytes >> 20));
        return true;
    }

    /* Non-UEFI-GOP secondary/headless GPU bringup (UEFI console lives on AMD/iGPU):
     * LsDRM unconditionally reserves BAR0 [0..128 MiB) (kGopReserveBytes) for display scanout,
     * so Head 0 safely maps BAR0 [0..slotSize) WC directly without touching the primary GPU console. */
    bool adoptSyntheticBar0Framebuffer(IOPCIDevice *pci, uint64_t slotBytes, uint32_t initW, uint32_t initH) {
        IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
        if (!bar0) {
            LSFB_ERR("non-GOP bringup failed: BAR0 unavailable");
            return false;
        }
        const uint64_t bar0Phys = bar0->getPhysicalAddress();
        const uint64_t bar0Len  = bar0->getLength();
        if (!bar0Phys || slotBytes == 0 || slotBytes > kGopReserveBytes || bar0Len < slotBytes) {
            LSFB_ERR("non-GOP bringup failed: BAR0 phys=0x%llx len=%llu < slot=%llu",
                     (unsigned long long)bar0Phys, (unsigned long long)bar0Len, (unsigned long long)slotBytes);
            return false;
        }
        if (initW == 0u || initH == 0u || initW > 3840u || initH > 2160u ||
            (uint64_t)alignPitch(initW) * (uint64_t)initH > slotBytes) {
            initW = 1920u;
            initH = 1080u;
        }
        const uint32_t initPitch = alignPitch(initW);
        const uint64_t initBytes = (uint64_t)initPitch * (uint64_t)initH;

        const IOOptionBits kCacheShift = 28;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            bar0Phys, slotBytes,
            kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift),
            TASK_NULL);
        fSurfMap = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (md) md->release();
        if (!fSurfMap) {
            LSFB_ERR("non-GOP WC map failed for BAR0 0x%llx (%llu B)",
                     (unsigned long long)bar0Phys, (unsigned long long)slotBytes);
            return false;
        }
        const uint64_t slice = (initBytes + 0xFFFFFULL) & ~0xFFFFFULL;
        const uint64_t clearBytes = (2ULL * slice <= slotBytes) ? (2ULL * slice) : initBytes;
        bzero((void *)fSurfMap->getVirtualAddress(), (size_t)clearBytes);
        __sync_synchronize();

        fBar0PhysBase = bar0Phys;
        fPhys         = bar0Phys;
        fBar0Off      = 0ULL;
        fSlotBytes    = slotBytes;
        fBytes        = initBytes;
        fWidth = fGopWidth = initW;
        fHeight = fGopHeight = initH;
        fRowBytes = fGopRowBytes = initPitch;
        fFromUefiGop  = false;
        IOLog("LsGopFB: non-GOP bringup mapped BAR0 0x%llx (%llu MiB WC, init=%ux%u pitch=%u)\n",
              (unsigned long long)fPhys, (unsigned long long)(slotBytes >> 20),
              fWidth, fHeight, fRowBytes);
        return true;
    }

public:
    IOService *probe(IOService *provider, SInt32 *score) override {
        if (version_major != 24 && version_major != 25) return nullptr;
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci) return nullptr;
        if (PE_parse_boot_argn("-lsgopfboff", nullptr, 0)) return nullptr;
        int on = 1;
        if (PE_parse_boot_argn("lsgopfb", &on, sizeof on) && !on) return nullptr;
        uint16_t vid = pci->configRead16(kIOPCIConfigVendorID);
        uint16_t did = pci->configRead16(kIOPCIConfigDeviceID);
        if (vid != kLisuanVendor || !isLisuan7G100DeviceId(did)) return nullptr;
        return IOFramebuffer::probe(provider, score);
    }

    /* Read-only hardware VRAM capacity probe (Linux lisuan_device.c:378-440 & lsdrm.cpp:3852-3890):
     *   - BAR2 + 0x22f348 (VfInfo bit 4 = VF mode)
     *   - BAR2 + 0x0101a8 (MhuDisableMask bits [5:0] on VF)
     *   - BAR2 + 0x22cc2c (FbCfg: 0x24242424 = 4 GiB/MHB 24G SKU, else 2 GiB/MHB 12G SKU) */
    static uint64_t probeHardwareVramBytes(const volatile uint8_t *mmio, uint64_t mmioLen,
                                           uint32_t *fbCfgOut = nullptr, uint32_t *mhbNumOut = nullptr) {
        static constexpr uint32_t kRegVfInfo         = 0x22f348u;
        static constexpr uint32_t kRegFbCfg          = 0x22cc2cu;
        static constexpr uint32_t kRegMhuDisableMask = 0x0101a8u;
        static constexpr uint32_t kHw24gLocalValue   = 0x24242424u;
        static constexpr uint64_t kMinVramProbeLen   = 0x230000ULL;

        uint32_t fbCfg = 0u;
        uint32_t mhbNum = 6u;
        uint64_t maxMhbSize = 2ULL << 30;
        if (mmio && mmioLen >= kMinVramProbeLen) {
            const uint32_t vfReg = *(const volatile uint32_t *)(mmio + kRegVfInfo);
            const bool isVirtFn = (((vfReg >> 4) & 0x1u) != 0u);
            uint32_t mhuDisable = 0u;
            if (isVirtFn) {
                mhuDisable = *(const volatile uint32_t *)(mmio + kRegMhuDisableMask) & 0x3fu;
            } else {
                fbCfg = *(const volatile uint32_t *)(mmio + kRegFbCfg);
                maxMhbSize = (fbCfg == kHw24gLocalValue) ? (4ULL << 30) : (2ULL << 30);
            }
            uint32_t activeMhb = 0u;
            for (int i = 0; i < 6; i++) {
                if ((mhuDisable & (1u << i)) == 0u) activeMhb++;
            }
            if (activeMhb > 0u) mhbNum = activeMhb;
        }
        if (fbCfgOut)  *fbCfgOut  = fbCfg;
        if (mhbNumOut) *mhbNumOut = mhbNum;
        return (uint64_t)mhbNum * maxMhbSize;
    }

    bool start(IOService *provider) override {
        if (PE_parse_boot_argn("-lsverbose", nullptr, 0)) gLsFbVerbose = 1;
        ls_ddm_set_verbose(gLsFbVerbose);
        fStateLock       = IOLockAlloc();
        fHwMmioLock      = IOLockAlloc();
        fCursorStateLock = IOSimpleLockAlloc();
        fCursorCall      = thread_call_allocate(cursorFire, this);
        if (fIsSecondary) {
            setProperty("IOFBDependentID", kLsDependentID, 64);
            setProperty("IOFBDependentIndex", (UInt64)fHeadIndex, 32);
            publishTimingCaps();
            if (!IOFramebuffer::start(provider)) {
                OSSafeReleaseNULL(fMmioMap);
                fMmio = nullptr;
                OSSafeReleaseNULL(fSurfMap);
                if (fCursorCall) { thread_call_free(fCursorCall); fCursorCall = nullptr; }
                if (fCursorStateLock) { IOSimpleLockFree(fCursorStateLock); fCursorStateLock = nullptr; }
                if (fHwMmioLock) { IOLockFree(fHwMmioLock); fHwMmioLock = nullptr; }
                if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
                return false;
            }
            fSleepTap = addFramebufferNotification(&LsGopFB::sleepTap, this, nullptr);
            armVbl();
            fS3WakeCall = thread_call_allocate(s3WakeFire, this);
            registerPowerDriver(this, kPowerStates, 2);
            LSFB_LOG("v1.2.30 head %u (DP_%c) started %ux%u (conn=%d edid=%u modes=%u flip=%d hwcur=%d vsync_flip=%d vrr_cap=%d hdr_cap=%d)",
                     fHeadIndex, portChar(fPortIdx), fWidth, fHeight, fConnected ? 1 : 0,
                     fEdidBlocks, fModeCount, fFlipReady ? 1 : 0, fCurReady ? 1 : 0, gLsGopVsyncFlip,
                     vrrCapable() ? 1 : 0, hdrCapable() ? 1 : 0);
            return true;
        }

        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci || (pci->configRead32(kIOPCIConfigRevisionID) >> 24) != 0x03u) {
            if (fCursorCall) { thread_call_free(fCursorCall); fCursorCall = nullptr; }
            if (fCursorStateLock) { IOSimpleLockFree(fCursorStateLock); fCursorStateLock = nullptr; }
            if (fHwMmioLock) { IOLockFree(fHwMmioLock); fHwMmioLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            return false;
        }
        fPci = pci;
        fModesetEnabled  = !PE_parse_boot_argn("-lsmodesetoff", nullptr, 0);
        fAllow10Bit      = !PE_parse_boot_argn("-lsno10bit", nullptr, 0);
        fDpmsEnabled     = !PE_parse_boot_argn("-lsdpmsoff", nullptr, 0);
        fGammaEnabled    = !PE_parse_boot_argn("-lsnogamma", nullptr, 0);
        if (!fGammaEnabled) gLsGopGamma = 0;
        fHwCursorBootOff = PE_parse_boot_argn("-lshwcursoroff", nullptr, 0);
        fHpdWakeBootOff  = PE_parse_boot_argn("-lshpdwakeoff", nullptr, 0);
        fVrrBootOff      = PE_parse_boot_argn("-lsvrroff", nullptr, 0);
        fHdrBootOff      = PE_parse_boot_argn("-lshdroff", nullptr, 0);
        fAudioBootOff    = PE_parse_boot_argn("-lsaudiooff", nullptr, 0);
        fS3DdmBootOff    = PE_parse_boot_argn("-lsnos3ddm", nullptr, 0);
        fS3ResumeLock    = IOLockAlloc();
        if (PE_parse_boot_argn("-lsvsyncoff", nullptr, 0)) gLsGopVsyncFlip = 0;
        if (PE_parse_boot_argn("-lsnodpeirq", nullptr, 0) ||
            PE_parse_boot_argn("-lsnomiscirq", nullptr, 0) ||
            PE_parse_boot_argn("-lsnoirq", nullptr, 0)) {
            gLsGopHwVsync = 0;
            gLsGopHwHpd   = 0;
        }
        if (PE_parse_boot_argn("-lsnohwvsync", nullptr, 0)) gLsGopHwVsync = 0;
        if (PE_parse_boot_argn("-lsnohwhpd", nullptr, 0))   gLsGopHwHpd   = 0;

        pci->setMemoryEnable(true);

        /* Publish PCI display model identity if not already overridden via OpenCore DeviceProperties */
        static const char kModel[] = "Lisuan 7G100";
        if (!pci->getProperty("model"))
            pci->setProperty("model", (void *)kModel, (unsigned)sizeof(kModel));

        /* Probe whether UEFI GOP console lives on 7G100 BEFORE touching any display registers:
         *   - UEFI GOP on 7G100: zero display_device_hw_init (preserves seamless boot screen).
         *   - UEFI GOP on another GPU (e.g. AMD RX 6600): cold-init 7G100 DPE/DP AUX+HPD PHYs
         *     (Linux gf_kms_dm.c:69 -> disp_device.c:173 -> disp_dp_phy.c:2650-2725) so monitors
         *     connected now OR hotplugged later on any DP port wake up cleanly. */
        GopGeom uefiGeom {};
        uint64_t uefiBar0Phys = 0ULL;
        const bool hasUefiGop = probeFirmwareGop(pci, &uefiGeom, &uefiBar0Phys);
        if (!hasUefiGop && PE_parse_boot_argn("-lsnogopoff", nullptr, 0)) {
            if (fCursorCall) { thread_call_free(fCursorCall); fCursorCall = nullptr; }
            if (fCursorStateLock) { IOSimpleLockFree(fCursorStateLock); fCursorStateLock = nullptr; }
            if (fHwMmioLock) { IOLockFree(fHwMmioLock); fHwMmioLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            if (fS3ResumeLock) { IOLockFree(fS3ResumeLock); fS3ResumeLock = nullptr; }
            return false;
        }

        /* Pre-map BAR2 MMIO first so we can probe hardware VRAM capacity (kRegFbCfg / MHB)
         * and active heads before publishing VRAM properties or choosing 64 MiB vs 32 MiB slots */
        LsDdmProbeResult ddmRes {};
        uint64_t bar2Len = 0ULL;
        if (IODeviceMemory *bar2 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2)) {
            bar2Len = bar2->getLength();
            fMmioMap = bar2->map(kIOMapInhibitCache);
            if (fMmioMap) {
                fMmio = (volatile uint8_t *)fMmioMap->getVirtualAddress();
                fMmioLen = bar2Len;
                if (!PE_parse_boot_argn("-lsddmoff", nullptr, 0)) {
                    fDdm = ls_ddm_create(fMmio, (uint32_t)bar2Len);
                    if (fDdm) {
                        if (!hasUefiGop) {
                            int hwRc = ls_ddm_resume_hw(fDdm);
                            IOLog("LsGopFB: non-GOP cold boot display_device_hw_init -> rc=%d\n", hwRc);
                        }
                        ls_ddm_detect_ports(fDdm, 0x0Fu, &ddmRes);
                        fLastHpdMask = ddmRes.detected_mask;
                    }
                }
            }
        }

        /* Publish dynamically probed hardware VRAM capacity for System Information / About This Mac */
        uint32_t hwFbCfg = 0u, hwMhbNum = 6u;
        const uint64_t hwVramBytes = probeHardwareVramBytes(fMmio, bar2Len, &hwFbCfg, &hwMhbNum);
        if (!pci->getProperty("VRAM,totalsize"))
            pci->setProperty("VRAM,totalsize", hwVramBytes, 64);
        if (!pci->getProperty("VRAM,totalMB"))
            pci->setProperty("VRAM,totalMB", (UInt64)(hwVramBytes >> 20), 32);

        /* 0-2 monitors -> 64 MiB/head (dual 4K double-buffered!); 3-4 monitors -> 32 MiB/head */
        const uint64_t slotSize = (ddmRes.connected_count <= 2u) ? (64ULL << 20) : (32ULL << 20);
        bool mapped = false;
        uint32_t firstNonGopPort = kUnboundPort;
        if (hasUefiGop) {
            mapped = mapFirmwareFramebuffer(uefiGeom, uefiBar0Phys, slotSize);
        } else if (fDdm) {
            uint32_t initW = 1920u, initH = 1080u;
            for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) {
                if (ddmRes.ports[i].connected) {
                    firstNonGopPort = i;
                    if (ddmRes.ports[i].native_w && ddmRes.ports[i].native_h) {
                        initW = ddmRes.ports[i].native_w;
                        initH = ddmRes.ports[i].native_h;
                    }
                    break;
                }
            }
            mapped = adoptSyntheticBar0Framebuffer(pci, slotSize, initW, initH);
        }
        if (!mapped) {
            if (fDdm) { ls_ddm_destroy(fDdm); fDdm = nullptr; }
            OSSafeReleaseNULL(fMmioMap); fMmio = nullptr;
            if (fCursorCall) { thread_call_free(fCursorCall); fCursorCall = nullptr; }
            if (fCursorStateLock) { IOSimpleLockFree(fCursorStateLock); fCursorStateLock = nullptr; }
            if (fHwMmioLock) { IOLockFree(fHwMmioLock); fHwMmioLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            if (fS3ResumeLock) { IOLockFree(fS3ResumeLock); fS3ResumeLock = nullptr; }
            return false;
        }
        gLsGopUefiGop = fFromUefiGop ? 1 : 0;
        pci->setProperty("lsgopfb-claimed", kOSBooleanTrue);

        if (fFromUefiGop) {
            fConnected = true;
            discoverActivePlns();
            if (fActivePlnsCount > 0) {
                fPlnsOff = fActivePlns[0];
                fPortIdx = fActivePlnsIdx[0];
            } else {
                /* Pick first connected DP port if PLNS wasn't matched */
                for (uint32_t i = 0; i < LS_DDM_MAX_PORTS; i++) {
                    if (ddmRes.ports[i].connected) { fPortIdx = i; fPlnsOff = kPlnsOffTable[i]; break; }
                }
            }
            if (fPortIdx < LS_DDM_MAX_PORTS) {
                fPortToHead[fPortIdx] = this;
            }
        } else if (firstNonGopPort < LS_DDM_MAX_PORTS) {
            fConnected = true;
            fPortIdx   = firstNonGopPort;
            fPlnsOff   = kPlnsOffTable[firstNonGopPort];
            fPortToHead[fPortIdx] = this;
        } else {
            /* Headless 7G100 boot (all monitors on AMD/iGPU): publish idle Head 0 ready for instant hotplug */
            fConnected = false;
            fPortIdx   = kUnboundPort;
            fPlnsOff   = 0;
        }

        if (fConnected && fPortIdx < LS_DDM_MAX_PORTS && ddmRes.ports[fPortIdx].connected) {
            if (ddmRes.ports[fPortIdx].edid_blocks > 0) {
                fEdidBlocks = ddmRes.ports[fPortIdx].edid_blocks;
                memcpy(fEdid, ddmRes.ports[fPortIdx].edid, (size_t)fEdidBlocks * 128u);
            }
            updateVrrCapsFromPort(ddmRes.ports[fPortIdx]);
            updateHdrCapsFromPort(ddmRes.ports[fPortIdx]);
        }

        updateDoubleBufferGeometry(fGopWidth, fGopHeight, fGopRowBytes);
        if (fMmio && fConnected && fPortIdx < 4u) {
            gLsGopSr2fBoot = (int)mmioR8(kSrOffTable[fPortIdx] + kRegSr2fOff);
            if (gLsGopVsyncFlip != 0) applyVsyncOnFlip(true);
            LSFB_LOG("v1.2.30 head 0 (DP_%c) boot SR_2F=0x%02x -> vsync_flip=%d | VRR cap=%d(dpcd=%d range=%u..%uHz boot_off=%d) | HDR cap=%d(eotf=0x%02x edid_nits=%u boot_off=%d, default=SDR) | audio_off=%d | dp_range=VESA | s3ddm=%d",
                  portChar(fPortIdx), gLsGopSr2fBoot, gLsGopVsyncFlip,
                  vrrCapable() ? 1 : 0, fVrrDpcd ? 1 : 0, fVrrMinHz, fVrrMaxHz, fVrrBootOff ? 1 : 0,
                  hdrCapable() ? 1 : 0, (unsigned)fHdrEotfMask, (unsigned)fHdrEdidMaxNits, fHdrBootOff ? 1 : 0,
                  fAudioBootOff ? 1 : 0, fS3DdmBootOff ? 0 : 1);
        }
        if (fFlipReady && fMmio && fPlnsOff && fFromUefiGop) {
            uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
            mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16));
        }
        rebuildModeList(fGopWidth, fGopHeight);

        /* Non-GOP boot with a monitor already plugged into 7G100: bring up Head 0 via DDM modeset now */
        if (!fFromUefiGop && fConnected && fPortIdx < LS_DDM_MAX_PORTS && fDdm && fModesetEnabled && fModeCount > 0) {
            int rc = ls_ddm_set_mode(fDdm, fPortIdx, &fModes[0], fBar0Off, fGopRowBytes, 8u);
            fHwModeApplied     = (rc == 0);
            fModeSwitchedByDdm = (rc == 0);
            if (rc == 0) {
                updateDoubleBufferGeometry(fModes[0].hdisplay, fModes[0].vdisplay, fGopRowBytes);
                applyVsyncOnFlip(gLsGopVsyncFlip != 0);
                updateTimingLocked(fModes[0]);
            }
            IOLog("LsGopFB: v1.2.30 non-GOP head 0 (DP_%c) initial modeset %ux%u@%uHz -> rc=%d\n",
                  portChar(fPortIdx), fModes[0].hdisplay, fModes[0].vdisplay, fModes[0].vrefresh, rc);
        }

        setProperty("IOFBDependentID", kLsDependentID, 64);
        setProperty("IOFBDependentIndex", 0ULL, 32);
        publishTimingCaps();
        if (!IOFramebuffer::start(provider)) {
            pci->removeProperty("lsgopfb-claimed");
            if (fDdm) { ls_ddm_destroy(fDdm); fDdm = nullptr; }
            OSSafeReleaseNULL(fMmioMap); fMmio = nullptr;
            OSSafeReleaseNULL(fSurfMap);
            if (fCursorCall) { thread_call_free(fCursorCall); fCursorCall = nullptr; }
            if (fCursorStateLock) { IOSimpleLockFree(fCursorStateLock); fCursorStateLock = nullptr; }
            if (fHwMmioLock) { IOLockFree(fHwMmioLock); fHwMmioLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            if (fS3ResumeLock) { IOLockFree(fS3ResumeLock); fS3ResumeLock = nullptr; }
            return false;
        }
        gHead0Fb = this;
        fSleepTap = addFramebufferNotification(&LsGopFB::sleepTap, this, nullptr);
        if (!fSysctlInstalled) {
            sysctl_register_oid(&sysctl__debug_lsgopfb_vsync_flip);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hpd_wake);
            sysctl_register_oid(&sysctl__debug_lsgopfb_gamma);
            sysctl_register_oid(&sysctl__debug_lsgopfb_sr2f_boot);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vrr);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vrr_cap);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vrr_dpcd);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vrr_min_hz);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vrr_max_hz);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vrr_linsert);
            sysctl_register_oid(&sysctl__debug_lsgopfb_flip_waits);
            sysctl_register_oid(&sysctl__debug_lsgopfb_flip_wait_timeouts);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vbl_locks);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor_imgs);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor_moves);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor_fallbacks);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hpd_wakes);
            sysctl_register_oid(&sysctl__debug_lsgopfb_gamma_calls);
            sysctl_register_oid(&sysctl__debug_lsgopfb_gamma_black_ignored);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_cap);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_eotf);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_edid_nits);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_active);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_max_nits);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_cll);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_fall);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hdr_meta_cnt);
            sysctl_register_oid(&sysctl__debug_lsgopfb_audio_mask);
            sysctl_register_oid(&sysctl__debug_lsgopfb_dp_range);
            sysctl_register_oid(&sysctl__debug_lsgopfb_verbose);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hw_vsync);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hw_hpd);
            sysctl_register_oid(&sysctl__debug_lsgopfb_dpe_bound);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hw_vbl_cnt);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hw_hpd_cnt);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vbl_fallbacks);
            sysctl_register_oid(&sysctl__debug_lsgopfb_uefi_gop);
            sysctl_register_oid(&sysctl__debug_lsgopfb_disable);
            sysctl_register_oid(&sysctl__debug_lsgopfb_conn_mask);
            sysctl_register_oid(&sysctl__debug_lsgopfb_underflow_raw);
            sysctl_register_oid(&sysctl__debug_lsgopfb_underflow_cnt);
            sysctl_register_oid(&sysctl__debug_lsgopfb_underflow_detail);
            sysctl_register_oid(&sysctl__debug_lsgopfb_underflow_clear);
            sysctl_register_oid(&sysctl__debug_lsgopfb_reset_quiesces);
            sysctl_register_oid(&sysctl__debug_lsgopfb_mmio_aborts);
            sysctl_register_oid(&sysctl__debug_lsgopfb_dp_link);
            sysctl_register_oid(&sysctl__debug_lsgopfb_dpcd_dsc);
            fSysctlInstalled = true;
        }
        armVbl();
        fS3WakeCall = thread_call_allocate(s3WakeFire, this);
        registerPowerDriver(this, kPowerStates, 2);
        syncAudioPort(true);
        if (fDdm && fConnected && fPortIdx < LS_DDM_MAX_PORTS) {
            ls_ddm_set_dp_range(fDdm, fPortIdx, gLsGopDpRange != 0 ? 1 : 0);
        }
        LSFB_LOG("v1.2.30 head 0 (DP_%c) started %ux%u slot=%lluMiB vram=%lluMiB(fbCfg=0x%08x,mhb=%u) (uefi=%d conn=%d edid=%u modes=%u flip=%d hwcur=%d vsync=%d hw_vsync=%d hw_hpd=%d vrr_cap=%d hdr_cap=%d frameNs=%llu active_plns=%u modeset=%d dpms=%d 10bit=%d)",
                 portChar(fPortIdx), fWidth, fHeight, (unsigned long long)(fSlotBytes >> 20),
                 (unsigned long long)(hwVramBytes >> 20), hwFbCfg, hwMhbNum,
                 fFromUefiGop ? 1 : 0, fConnected ? 1 : 0,
                 fEdidBlocks, fModeCount, fFlipReady ? 1 : 0, fCurReady ? 1 : 0, gLsGopVsyncFlip,
                 gLsGopHwVsync, gLsGopHwHpd,
                 vrrCapable() ? 1 : 0, hdrCapable() ? 1 : 0,
                 (unsigned long long)fFrameNs, fActivePlnsCount,
                 fModesetEnabled ? 1 : 0, fDpmsEnabled ? 1 : 0, fAllow10Bit ? 1 : 0);

        /* Spawn secondary heads for all remaining UEFI-lit OR DDM-connected DP ports */
        fNextHotplugBarOff = fSlotBytes;
        if (!PE_parse_boot_argn("-lsdualoff", nullptr, 0)) {
            uint32_t nextHead = 1;
            /* First: UEFI-lit planes (zero flicker switch to independent VRAM) */
            for (uint32_t i = 1; i < fActivePlnsCount && nextHead < kMaxHeads; i++) {
                uint32_t p = fActivePlnsIdx[i];
                if (fPortToHead[p]) continue;
                if (spawnHeadForPort(nextHead, p, fNextHotplugBarOff, slotSize, ddmRes.ports[p], true)) {
                    fNextHotplugBarOff += slotSize;
                    nextHead++;
                }
            }
            /* Second: any additional DP monitors detected by DDM that UEFI didn't light */
            for (uint32_t p = 0; p < LS_DDM_MAX_PORTS && nextHead < kMaxHeads; p++) {
                if (fPortToHead[p] || !ddmRes.ports[p].connected) continue;
                if (spawnHeadForPort(nextHead, p, fNextHotplugBarOff, slotSize, ddmRes.ports[p], false)) {
                    fNextHotplugBarOff += slotSize;
                    nextHead++;
                }
            }
            /* Third: on single-monitor boot, pre-reserve 1 idle Head 1 (64 MiB slot, connected=0)
             * so WindowServer opens it at boot and registers kIOFBConnectInterruptType for instant hotplug. */
            if (!PE_parse_boot_argn("-lsnoreservehead", nullptr, 0) &&
                nextHead == 1u && (fNextHotplugBarOff + slotSize <= kGopReserveBytes)) {
                if (spawnIdleHead(nextHead, fNextHotplugBarOff, slotSize)) {
                    fNextHotplugBarOff += slotSize;
                    nextHead++;
                }
            }
        }

        syncConnMask();
        tryBindDpeSink();
        armHpdPoller();
        return true;
    }

    void stop(IOService *provider) override {
        fStopping = true;
        if (fStateLock) IOLockLock(fStateLock);
        fS3WakeEpoch++;
        if (fStateLock) IOLockUnlock(fStateLock);
        if (!fIsSecondary) {
            unbindDpeSink();
        }
        if (fS3WakeCall) {
            thread_call_cancel(fS3WakeCall);
            while (!thread_call_free(fS3WakeCall)) { thread_call_cancel(fS3WakeCall); IOSleep(5); }
            fS3WakeCall = nullptr;
            fS3WakePending = false;
        }
        if (fHpdTimer) {
            thread_call_cancel(fHpdTimer);
            while (!thread_call_free(fHpdTimer)) { thread_call_cancel(fHpdTimer); IOSleep(5); }
            fHpdTimer = nullptr;
        }
        if (!fIsSecondary) {
            for (uint32_t h = 1; h < kMaxHeads; h++) {
                if (fHeadFBs[h]) {
                    fHeadFBs[h]->terminate(kIOServiceRequired | kIOServiceSynchronous);
                    OSSafeReleaseNULL(fHeadFBs[h]);
                }
                if (fHeadNubs[h]) {
                    fHeadNubs[h]->terminate(kIOServiceRequired | kIOServiceSynchronous);
                    OSSafeReleaseNULL(fHeadNubs[h]);
                }
            }
        }
        if (fVblTimer) {
            thread_call_cancel(fVblTimer);
            while (!thread_call_free(fVblTimer)) { thread_call_cancel(fVblTimer); IOSleep(5); }
            fVblTimer = nullptr;
        }
        if (fCursorCall) {
            thread_call_cancel(fCursorCall);
            while (!thread_call_free(fCursorCall)) { thread_call_cancel(fCursorCall); IOSleep(5); }
            fCursorCall = nullptr;
        }
        if (!fIsSecondary && fSysctlInstalled) {
            if (gHead0Fb == this) gHead0Fb = nullptr;
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vsync_flip);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hpd_wake);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_gamma);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_sr2f_boot);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vrr);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vrr_cap);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vrr_dpcd);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vrr_min_hz);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vrr_max_hz);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vrr_linsert);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_flip_waits);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_flip_wait_timeouts);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vbl_locks);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor_imgs);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor_moves);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor_fallbacks);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hpd_wakes);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_gamma_calls);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_gamma_black_ignored);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_cap);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_eotf);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_edid_nits);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_active);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_max_nits);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_cll);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_fall);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hdr_meta_cnt);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_audio_mask);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_dp_range);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_verbose);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hw_vsync);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hw_hpd);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_dpe_bound);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hw_vbl_cnt);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hw_hpd_cnt);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vbl_fallbacks);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_uefi_gop);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_disable);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_conn_mask);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_underflow_raw);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_underflow_cnt);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_underflow_detail);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_underflow_clear);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_reset_quiesces);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_mmio_aborts);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_dp_link);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_dpcd_dsc);
            fSysctlInstalled = false;
        }
        if (!fIsSecondary && fPci) {
            fPci->removeProperty("lsgopfb-claimed");
        }
        hwCursorDisableSafe(true);
        if (fSleepTap) {
            fSleepTap->remove();
            fSleepTap = nullptr;
        }
        if (fWakeGate) {
            if (IOWorkLoop *wl = getWorkLoop()) wl->removeEventSource(fWakeGate);
            OSSafeReleaseNULL(fWakeGate);
        }
        if (fCurHostImg) {
            IOFree(fCurHostImg, (vm_size_t)kCurBufBytes);
            fCurHostImg = nullptr;
        }
        if (!fIsSecondary && fS3ResumeLock) {
            IOLockFree(fS3ResumeLock);
            fS3ResumeLock = nullptr;
        }
        if (!fIsSecondary && fDdm) {
            ls_ddm_destroy(fDdm);
            fDdm = nullptr;
        }
        fFlipReady = false;
        fCurReady  = false;
        fMmio = nullptr;
        fMmioLen = 0;
        OSSafeReleaseNULL(fMmioMap);
        OSSafeReleaseNULL(fSurfMap);
        if (fCursorStateLock) { IOSimpleLockFree(fCursorStateLock); fCursorStateLock = nullptr; }
        if (fHwMmioLock) { IOLockFree(fHwMmioLock); fHwMmioLock = nullptr; }
        if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
        IOFramebuffer::stop(provider);
    }

    IOReturn enableController() override { return kIOReturnSuccess; }
    bool isConsoleDevice() override { return fHeadIndex == 0 && fFromUefiGop; }
    IODeviceMemory *getApertureRange(IOPixelAperture ap) override {
        if (ap != kIOFBSystemAperture) return nullptr;
        return IODeviceMemory::withRange(fPhys, (IOPhysicalLength)(fSlotBytes ? fSlotBytes : fBytes));
    }
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    bool modeSupports10Bit(const LsDdmMode &m) const {
        return fAllow10Bit && fModesetEnabled && fDdm && m.bpc10 != 0u;
    }

    const char *getPixelFormats() override {
        return fAllow10Bit ? (IO32BitDirectPixels "\0" kIO30BitDirectPixels "\0")
                           : (IO32BitDirectPixels "\0");
    }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }

    IOItemCount getDisplayModeCount() override {
        return fModeCount ? (IOItemCount)fModeCount : 1;
    }

    IOReturn getDisplayModes(IODisplayModeID *modes) override {
        if (!modes) return kIOReturnBadArgument;
        uint32_t n = fModeCount ? fModeCount : 1;
        for (uint32_t i = 0; i < n; i++) modes[i] = (IODisplayModeID)(i + 1u);
        return kIOReturnSuccess;
    }

    IOReturn getCurrentDisplayMode(IODisplayModeID *m, IOIndex *d) override {
        if (m) *m = fCurModeId;
        if (d) *d = fCurDepth;
        return kIOReturnSuccess;
    }

    IOReturn getStartupDisplayMode(IODisplayModeID *m, IOIndex *d) override {
        /* Boot safely on Mode 1 depth 0 (UEFI GOP 8-bit), then let macOS switch to preferred mode/depth */
        if (m) *m = 1;
        if (d) *d = 0;
        return kIOReturnSuccess;
    }

    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        if (mode < 1 || mode > (IODisplayModeID)fModeCount)
            return kIOReturnUnsupportedMode;
        const LsDdmMode m = fModes[mode - 1];
        const IOIndex maxDepth = modeSupports10Bit(m) ? 1 : 0;
        if (depth < 0 || depth > maxDepth)
            return kIOReturnUnsupportedMode;
        if (fInS3) return kIOReturnNotReady;
        if (!fConnected || fPortIdx >= LS_DDM_MAX_PORTS || fFaultOffline || gLsGopDisabled != 0) {
            return (mode == 1 && depth == 0) ? kIOReturnSuccess : kIOReturnUnsupportedMode;
        }
        if (mode == fCurModeId && depth == fCurDepth && fHwModeApplied && !fHdrForced) return kIOReturnSuccess;
        if (mode == 1 && depth == 0 && !fHwModeApplied && !fHdrActive &&
            fFromUefiGop && !fIsSecondary && fWidth == m.hdisplay && fHeight == m.vdisplay &&
            fRowBytes == alignPitch(m.hdisplay)) {
            fHwModeApplied = true;
            return kIOReturnSuccess; /* already live on UEFI GOP mode 1 (8-bit) */
        }
        if (!fModesetEnabled || !fDdm) {
            return (mode == fCurModeId && depth == fCurDepth) ? kIOReturnSuccess : kIOReturnUnsupportedMode;
        }

        /* 1.2.12 Zero-flicker fast path: switching between a VRR twin mode ("Variable 48-120 Hz") and
         * its identical fixed twin ("120 Hz") at the same timing, depth & HDR state toggles hardware
         * FreeSync directly without blanking or retraining the DP link! */
        if (fHwModeApplied && depth == fCurDepth && !fHdrForced &&
            fCurModeId >= 1 && fCurModeId <= (IODisplayModeID)fModeCount) {
            const LsDdmMode &cur = fModes[fCurModeId - 1];
            if (cur.hdisplay == m.hdisplay && cur.vdisplay == m.vdisplay &&
                cur.htotal == m.htotal && cur.vtotal == m.vtotal &&
                cur.clock_khz == m.clock_khz && cur.is_hdr == m.is_hdr && cur.is_vrr != m.is_vrr) {
                if (fStateLock) IOLockLock(fStateLock);
                fCurModeId = mode;
                if (fStateLock) IOLockUnlock(fStateLock);
                IOReturn vr = setVrrEnabled(m.is_vrr != 0u);
                LSFB_LOG("head %u (DP_%c): fast-switched %ux%u@%uHz VRR %s (no modeset, rc=0x%x)",
                      fHeadIndex, 'A' + (int)fPortIdx, m.hdisplay, m.vdisplay, m.vrefresh,
                      m.is_vrr ? "ON" : "OFF", (unsigned)vr);
                return kIOReturnSuccess;
            }
        }

        const uint32_t newPitch = alignPitch(m.hdisplay);
        const uint64_t newBytes = (uint64_t)newPitch * (uint64_t)m.vdisplay;
        if (newBytes > fSlotBytes) {
            LSFB_LOG("head %u: setDisplayMode(%u=%ux%u) exceeds slot (%llu > %llu)",
                     fHeadIndex, (unsigned)mode, m.hdisplay, m.vdisplay,
                     (unsigned long long)newBytes, (unsigned long long)fSlotBytes);
            return kIOReturnUnsupportedMode;
        }

        /* Quiesce concurrent LsAccel flips, HW cursor & VBL while DDM resets PIPE/PLNS and retrains DP link
         * (prevents race where flipToOffset or cursor writes old-geometry PLNS registers mid-modeset). */
        hwCursorDisableSafe(true);
        if (fStateLock) IOLockLock(fStateLock);
        fFlipReady = false;
        fVblPaused = true;
        if (fStateLock) IOLockUnlock(fStateLock);
        IODelay(200);

        if (fSurfMap) {
            const uint64_t slice = (newBytes + 0xFFFFFULL) & ~0xFFFFFULL;
            const uint64_t clearBytes = (2ULL * slice <= fSlotBytes) ? (2ULL * slice) : newBytes;
            bzero((void *)fSurfMap->getVirtualAddress(), (size_t)clearBytes);
            __sync_synchronize();
        }
        const bool wantHdr = (m.is_hdr != 0u) && hdrCapable();
        const uint8_t bpc = (wantHdr || depth == 1) ? 10u : 8u;
        int rc = ls_ddm_set_mode_hdr(fDdm, fPortIdx, &m, fBar0Off, newPitch, bpc,
                                     wantHdr ? 1 : 0, wantHdr ? &fHdrMeta : nullptr);
        if (rc != 0) {
            if (fStateLock) IOLockLock(fStateLock);
            updateDoubleBufferGeometry(fWidth, fHeight, fRowBytes);
            fVblPaused = false;
            if (fStateLock) IOLockUnlock(fStateLock);
            LSFB_LOG("head %u (DP_%c): setDisplayMode(%u=%ux%u@%uHz %ubpc hdr=%d) FAILED rc=%d",
                     fHeadIndex, 'A' + (int)fPortIdx, (unsigned)mode,
                     m.hdisplay, m.vdisplay, m.vrefresh, (unsigned)bpc, wantHdr ? 1 : 0, rc);
            return kIOReturnError;
        }

        if (fStateLock) IOLockLock(fStateLock);
        updateDoubleBufferGeometry(m.hdisplay, m.vdisplay, newPitch);
        fCurModeId = mode;
        fCurDepth  = depth;
        fHwModeApplied = true;
        fModeSwitchedByDdm = true;
        fHdrActive = wantHdr;
        fHdrForced = false;
        applyVsyncOnFlip(gLsGopVsyncFlip != 0);
        if (!fHdrActive) reapplyCachedGamma();
        updateTimingLocked(m);
        bool wantVrr = (m.is_vrr != 0u) && vrrCapable();
        bool wasVrr  = fVrrOn;
        fVblPaused = false;
        uint32_t hz = m.vrefresh ? m.vrefresh : 60u;
        syncHdrHead0Sysctls();
        if (fStateLock) IOLockUnlock(fStateLock);

        if (wantVrr) {
            uint32_t lins = 0u;
            if (ls_ddm_set_freesync(fDdm, fPortIdx, &m, 1, &lins) == 0) {
                fVrrOn      = true;
                fVrrLinsert = lins;
            } else {
                ls_ddm_set_freesync(fDdm, fPortIdx, nullptr, 0, nullptr);
                fVrrOn      = false;
                fVrrLinsert = 0u;
            }
            syncVrrHead0Sysctls();
        } else if (wasVrr) {
            ls_ddm_set_freesync(fDdm, fPortIdx, nullptr, 0, nullptr);
            fVrrOn      = false;
            fVrrLinsert = 0u;
            syncVrrHead0Sysctls();
        }
        syncAudioPort(true);

        LSFB_LOG("head %u (DP_%c): switched to mode %u = %ux%u@%uHz %ubpc (pitch=%u, double=%d)",
                 fHeadIndex, 'A' + (int)fPortIdx, (unsigned)mode,
                 fWidth, fHeight, hz, (unsigned)bpc, fRowBytes, fFlipReady ? 1 : 0);
        return kIOReturnSuccess;
    }

    IOItemCount getConnectionCount() override { return 1; }

    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        if (!info || mode < 1 || mode > (IODisplayModeID)fModeCount) return kIOReturnBadArgument;
        const LsDdmMode &m = fModes[mode - 1];
        bzero(info, sizeof *info);
        info->maxDepthIndex = modeSupports10Bit(m) ? 1 : 0;
        info->nominalWidth  = m.hdisplay;
        info->nominalHeight = m.vdisplay;
        info->refreshRate   = ((UInt32)(m.vrefresh ? m.vrefresh : 60u)) << 16;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag;
        if (mode == fDefaultModeId) info->flags |= kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }

    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture ap, IOPixelInformation *pi) override {
        if (ap != kIOFBSystemAperture || !pi || mode < 1 || mode > (IODisplayModeID)fModeCount)
            return kIOReturnUnsupportedMode;
        const LsDdmMode &m = fModes[mode - 1];
        if (depth < 0 || depth > (modeSupports10Bit(m) ? 1 : 0))
            return kIOReturnUnsupportedMode;
        const uint32_t pitch = (mode == 1 && depth == 0 && !fModeSwitchedByDdm) ? fGopRowBytes : alignPitch(m.hdisplay);
        bzero(pi, sizeof *pi);
        pi->bytesPerRow = pitch; pi->bitsPerPixel = 32; pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3;
        if (depth == 1) {
            pi->bitsPerComponent = 10;
            pi->componentMasks[0] = 0x3FF00000; pi->componentMasks[1] = 0x000FFC00; pi->componentMasks[2] = 0x000003FF;
            strlcpy(pi->pixelFormat, kIO30BitDirectPixels, sizeof pi->pixelFormat);
        } else {
            pi->bitsPerComponent = 8;
            pi->componentMasks[0] = 0x00FF0000; pi->componentMasks[1] = 0x0000FF00; pi->componentMasks[2] = 0x000000FF;
            strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof pi->pixelFormat);
        }
        pi->activeWidth = m.hdisplay; pi->activeHeight = m.vdisplay;
        return kIOReturnSuccess;
    }

    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        if (!info || mode < 1 || mode > (IODisplayModeID)fModeCount) return kIOReturnUnsupportedMode;
        const LsDdmMode &m = fModes[mode - 1];
        bzero(info, sizeof *info);
        info->appleTimingID = kIOTimingIDInvalid;
        if (m.clock_khz && m.htotal > m.hdisplay && m.vtotal > m.vdisplay) {
            info->flags = kIODetailedTimingValid;
            auto &v2 = info->detailedInfo.v2;
            const uint64_t pclk = (uint64_t)m.clock_khz * 1000ULL;
            v2.pixelClock               = pclk;
            v2.minPixelClock            = pclk;
            v2.maxPixelClock            = pclk;
            v2.horizontalActive         = m.hdisplay;
            v2.horizontalBlanking       = m.htotal - m.hdisplay;
            v2.horizontalSyncOffset     = (m.hsync_start > m.hdisplay) ? (m.hsync_start - m.hdisplay) : 48u;
            v2.horizontalSyncPulseWidth = (m.hsync_end > m.hsync_start) ? (m.hsync_end - m.hsync_start) : 32u;
            v2.verticalActive           = m.vdisplay;
            v2.verticalBlanking         = m.vtotal - m.vdisplay;
            v2.verticalSyncOffset       = (m.vsync_start > m.vdisplay) ? (m.vsync_start - m.vdisplay) : 3u;
            v2.verticalSyncPulseWidth   = (m.vsync_end > m.vsync_start) ? (m.vsync_end - m.vsync_start) : 5u;
            v2.horizontalSyncConfig     = m.hsync_pos ? kIOSyncPositivePolarity : 0;
            v2.verticalSyncConfig       = m.vsync_pos ? kIOSyncPositivePolarity : 0;
            v2.verticalBlankingExtension = m.is_vrr ? computeVrrBlankExt(m) : 0u;
            v2.pixelEncoding            = kIOPixelEncodingRGB444;
            if (m.is_hdr && hdrCapable()) {
                v2.bitsPerColorComponent = kIOBitsPerColorComponent10;
                v2.colorimetry           = kIOColorimetryBT2100;
                v2.dynamicRange          = kIODynamicRangeHDR10;
            } else {
                v2.bitsPerColorComponent = modeSupports10Bit(m) ? kIOBitsPerColorComponent10 : kIOBitsPerColorComponent8;
                v2.colorimetry           = kIOColorimetrysRGB;
                v2.dynamicRange          = kIODynamicRangeSDR;
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **iref) override {
        if (type == kIOFBVBLInterruptType)     { fVbl = { proc, target, ref }; if (iref) *iref = &fVbl; return kIOReturnSuccess; }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *) override { return kIOReturnSuccess; }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    void reapplyCachedGamma() {
        if (fHdrActive || fGammaIdentity || !fGammaEnabled || gLsGopGamma == 0 || !fGammaCached || !fDdm || !fConnected || !fPoweredOn || fPortIdx >= LS_DDM_MAX_PORTS) return;
        ls_ddm_set_gamma(fDdm, fPortIdx, fGammaR, fGammaG, fGammaB, 1);
    }

    void requestDisableState(bool disable) {
        if (fIsSecondary) {
            if (gHead0Fb) gHead0Fb->requestDisableState(disable);
            return;
        }
        gLsGopDisabled = disable ? 1 : 0;
        if (!disable) {
            fFaultOffline = false;
            for (uint32_t h = 1; h < kMaxHeads; h++) {
                if (fHeadFBs[h]) fHeadFBs[h]->fFaultOffline = false;
            }
        }
        __sync_synchronize();
        IOLog("LsGopFB: debug.lsgopfb_disable -> %d (waking HPD poller)\n", gLsGopDisabled);
        if (fHpdTimer && !fStopping && !fInS3) {
            thread_call_enter_delayed(fHpdTimer, mach_absolute_time());
        }
    }

    void setGlobalDpRange(bool ceaLimited) {
        gLsGopDpRange = ceaLimited ? 1 : 0;
        if (gLsGopDisabled != 0 || fFaultOffline) return;
        for (uint32_t h = 0; h < kMaxHeads; h++) {
            LsGopFB *fb = (h == 0u) ? this : fHeadFBs[h];
            if (!fb || fb->fFaultOffline || !fb->fDdm || !fb->fConnected || !fb->fPoweredOn || fb->fPortIdx >= LS_DDM_MAX_PORTS) continue;
            ls_ddm_set_dp_range(fb->fDdm, fb->fPortIdx, ceaLimited ? 1 : 0);
        }
    }

    /* 1.2.26 Pure read-only DHI_MMIO_12 (0xba48) underflow/acklag probe (ZERO MMIO writes).
     * Grounded in disp_reg.h:31, DHI_register.h:60,780-815, disp_dhi.c:137-180. */
    bool readDhiUnderflow(uint32_t *rawOut, uint32_t *seenOut, SInt64 *cntOut) {
        bool hwOk = false;
        uint32_t raw = 0u;
        uint32_t seen = 0u;
        SInt64 cnt = 0;
        if (fStateLock) IOLockLock(fStateLock);
        if (!fStopping && !fInS3 && !fInReset && !fFaultOffline && gLsGopDisabled == 0 &&
            fMmio && fMmioLen >= (uint64_t)(kRegDhiMmio12 + 4u)) {
            FbMmioGuard mg(this);
            if (!mg) {
                raw = gDhiUnderflowLastRaw;
            } else {
                raw = mmioR32(kRegDhiMmio12);
                if (raw == 0xFFFFFFFFu) {
                    OSAddAtomic64(1, &gCntMmioAborts);
                    raw = gDhiUnderflowLastRaw;
                } else {
                    gDhiUnderflowLastRaw = raw;
                    uint32_t uf = raw & 0xFFFFu;
                    uint32_t newlySet = uf & ~gDhiUnderflowLatched;
                    if (newlySet != 0u) {
                        gCntDhiUnderflow += (SInt64)__builtin_popcount(newlySet);
                        gDhiUnderflowLatched |= uf;
                        gDhiUnderflowSeenMask |= uf;
                    }
                    hwOk = true;
                }
            }
        } else {
            raw = gDhiUnderflowLastRaw;
        }
        seen = gDhiUnderflowSeenMask;
        cnt  = gCntDhiUnderflow;
        if (fStateLock) IOLockUnlock(fStateLock);
        if (rawOut)  *rawOut  = raw;
        if (seenOut) *seenOut = seen;
        if (cntOut)  *cntOut  = cnt;
        return hwOk;
    }

    /* 1.2.33 Pure in-memory read-only DP link & DSC/FEC DPCD telemetry (0 MMIO/AUX ops). */
    bool readLinkTelemetry(LsDdmLinkTelemetry out[LS_DDM_MAX_PORTS]) {
        if (!out) return false;
        bool ok = false;
        if (fStateLock) IOLockLock(fStateLock);
        if (!fStopping && !fInS3 && !fInReset && fDdm) {
            ok = (ls_ddm_get_link_telemetry(fDdm, out) == 0);
        }
        if (fStateLock) IOLockUnlock(fStateLock);
        return ok;
    }

    /* 1.2.26 Explicit admin-only W1C clear of Reg_Dhi_Mmio_12 (disp_dhi.c:144).
     * mode=1: W1C clear hardware latch only; mode=2: W1C clear latch + reset software counters. */
    int clearDhiUnderflow(int mode) {
        if (mode != 1 && mode != 2) return EINVAL;
        int rc = 0;
        if (fStateLock) IOLockLock(fStateLock);
        if (!fStopping && !fInS3 && !fInReset && !fFaultOffline && gLsGopDisabled == 0 &&
            fMmio && fMmioLen >= (uint64_t)(kRegDhiMmio12 + 4u)) {
            FbMmioGuard mg(this);
            if (!mg) {
                rc = EAGAIN;
            } else {
                uint32_t raw = mmioR32(kRegDhiMmio12);
                if (raw == 0xFFFFFFFFu) {
                    OSAddAtomic64(1, &gCntMmioAborts);
                    rc = EIO;
                } else {
                    if (mode == 1) {
                        uint32_t uf = raw & 0xFFFFu;
                        uint32_t newlySet = uf & ~gDhiUnderflowLatched;
                        if (newlySet != 0u) {
                            gCntDhiUnderflow += (SInt64)__builtin_popcount(newlySet);
                            gDhiUnderflowSeenMask |= uf;
                        }
                    }
                    if (raw != 0u) {
                        mmioW32(kRegDhiMmio12, raw);
                    }
                    uint32_t after = mmioR32(kRegDhiMmio12);
                    if (after != 0xFFFFFFFFu) gDhiUnderflowLastRaw = after;
                    gDhiUnderflowLatched = 0u;
                    if (mode == 2) {
                        gCntDhiUnderflow      = 0;
                        gDhiUnderflowSeenMask = 0u;
                    }
                }
            }
        } else {
            rc = ENODEV;
        }
        if (fStateLock) IOLockUnlock(fStateLock);
        return rc;
    }

    void setGlobalGammaEnabled(bool on) {
        gLsGopGamma = on ? 1 : 0;
        if (gLsGopDisabled != 0 || fFaultOffline) return;
        for (uint32_t h = 0; h < kMaxHeads; h++) {
            LsGopFB *fb = (h == 0u) ? this : fHeadFBs[h];
            if (!fb || fb->fFaultOffline || !fb->fDdm || !fb->fConnected || !fb->fPoweredOn || fb->fPortIdx >= LS_DDM_MAX_PORTS) continue;
            if (on && !fb->fHdrActive && !fb->fGammaIdentity && fb->fGammaEnabled && fb->fGammaCached) {
                ls_ddm_set_gamma(fb->fDdm, fb->fPortIdx, fb->fGammaR, fb->fGammaG, fb->fGammaB, 1);
            } else {
                ls_ddm_set_gamma(fb->fDdm, fb->fPortIdx, nullptr, nullptr, nullptr, 0);
            }
            LSFB_LOG("head %u (DP_%c): debug.lsgopfb_gamma -> %d (cached=%d id=%d hdr=%d)",
                  fb->fHeadIndex, portChar(fb->fPortIdx), on ? 1 : 0,
                  fb->fGammaCached ? 1 : 0, fb->fGammaIdentity ? 1 : 0, fb->fHdrActive ? 1 : 0);
        }
    }

    static bool isAllBlackGamma(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, const void *data) {
        const uint32_t chN = (channelCount == 3u) ? 3u : 1u;
        const size_t total = (size_t)chN * (size_t)dataCount;
        if (dataWidth <= 8u) {
            const uint8_t *p = (const uint8_t *)data;
            for (size_t i = 0; i < total; i++) {
                if (p[i] != 0u) return false;
            }
        } else {
            const uint16_t *p = (const uint16_t *)data;
            for (size_t i = 0; i < total; i++) {
                if (p[i] != 0u) return false;
            }
        }
        return true;
    }

    static uint16_t sampleGamma10(const void *ch, UInt32 count, UInt32 width, uint32_t outIdx) {
        const uint32_t maxIn = (width >= 16u) ? 65535u : ((1u << width) - 1u);
        if (maxIn == 0u) return 0u;
        const uint64_t pos = ((uint64_t)outIdx * (uint64_t)(count - 1u) * 65536ULL) / 255ULL;
        const uint32_t k   = (uint32_t)(pos >> 16);
        const uint32_t f   = (uint32_t)(pos & 0xFFFFu);
        const uint32_t k1  = (k + 1u < count) ? (k + 1u) : k;
        uint32_t a = 0u, b = 0u;
        if (width <= 8u) {
            const uint8_t *p = (const uint8_t *)ch;
            a = p[k];
            b = p[k1];
        } else {
            const uint16_t *p = (const uint16_t *)ch;
            a = p[k];
            b = p[k1];
        }
        uint64_t v = ((uint64_t)a * (65536ULL - f) + (uint64_t)b * f) >> 16;
        if (v > maxIn) v = maxIn;
        return (uint16_t)((v * 1023ULL + (maxIn / 2u)) / maxIn);
    }

    IOReturn applyGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, const void *data) {
        OSAddAtomic64(1, &gCntGammaCalls);
        if (!data || dataCount < 2u || dataCount > 4096u) return kIOReturnBadArgument;
        if (channelCount != 1u && channelCount != 3u) return kIOReturnUnsupported;
        if (dataWidth < 1u || dataWidth > 16u) return kIOReturnUnsupported;

        const bool allBlack = isAllBlackGamma(channelCount, dataCount, dataWidth, data);
        if (allBlack && (!fConnected || (fBlackLutDeadlineNs != 0 && nowUptimeNs() < fBlackLutDeadlineNs))) {
            SInt64 ign = OSAddAtomic64(1, &gCntGammaBlackIgnored);
            if (ign < 12) {
                LSFB_LOG("head %u (DP_%c): ignored all-black reconnect/idle Gamma LUT (ch=%u n=%u w=%u conn=%d)",
                      fHeadIndex, portChar(fPortIdx), (unsigned)channelCount, (unsigned)dataCount,
                      (unsigned)dataWidth, fConnected ? 1 : 0);
            }
            return kIOReturnSuccess;
        }
        if (!allBlack) {
            fBlackLutDeadlineNs = 0;
        }

        size_t elemBytes = (dataWidth <= 8u) ? 1u : 2u;
        const uint8_t *base = (const uint8_t *)data;
        const void *chR = base;
        const void *chG = (channelCount == 3u) ? (base + (size_t)dataCount * elemBytes) : chR;
        const void *chB = (channelCount == 3u) ? (base + (size_t)dataCount * elemBytes * 2u) : chR;

        bool isIdent = true;
        for (uint32_t i = 0; i < 256u; i++) {
            fGammaR[i] = sampleGamma10(chR, dataCount, dataWidth, i);
            fGammaG[i] = sampleGamma10(chG, dataCount, dataWidth, i);
            fGammaB[i] = sampleGamma10(chB, dataCount, dataWidth, i);
            const uint32_t exp = (i * 1023u + 127u) / 255u;
            if ((fGammaR[i] > exp + 1u) || (fGammaR[i] + 1u < exp) ||
                (fGammaG[i] > exp + 1u) || (fGammaG[i] + 1u < exp) ||
                (fGammaB[i] > exp + 1u) || (fGammaB[i] + 1u < exp)) {
                isIdent = false;
            }
        }
        fGammaCached   = true;
        fGammaIdentity = isIdent;

        const bool wantHwGam = !fHdrActive && !fGammaIdentity && fGammaEnabled && gLsGopGamma != 0 &&
                               fDdm && fConnected && fPoweredOn && fPortIdx < LS_DDM_MAX_PORTS;
        static SInt32 sGammaLogs = 0;
        if (OSIncrementAtomic(&sGammaLogs) < 12) {
            LSFB_LOG("head %u (DP_%c): setGammaTable(ch=%u n=%u w=%u) -> r[0,128,255]=(%u,%u,%u) ident=%d hw=%d",
                  fHeadIndex, portChar(fPortIdx), (unsigned)channelCount, (unsigned)dataCount, (unsigned)dataWidth,
                  (unsigned)fGammaR[0], (unsigned)fGammaR[128], (unsigned)fGammaR[255],
                  fGammaIdentity ? 1 : 0, wantHwGam ? 1 : 0);
        }

        if (!fFaultOffline && gLsGopDisabled == 0 && fDdm && fConnected && fPoweredOn && !fInS3 && fPortIdx < LS_DDM_MAX_PORTS) {
            if (wantHwGam) {
                ls_ddm_set_gamma(fDdm, fPortIdx, fGammaR, fGammaG, fGammaB, 1);
            } else if (fGammaIdentity) {
                /* 1.2.16: Bypass 8-bit-indexed CRTC Gamma FIFO (disp_pipe.c:734 Gam_Interp=DISABLE)
                 * on linear identity LUTs to preserve full lossless 10-bit (X2R10G10B10) gradation. */
                ls_ddm_set_gamma(fDdm, fPortIdx, nullptr, nullptr, nullptr, 0);
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data) override {
        return applyGammaTable(channelCount, dataCount, dataWidth, data);
    }
    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, void *data, bool) override {
        return applyGammaTable(channelCount, dataCount, dataWidth, data);
    }
    IOReturn setCursorImage(void *cursorImage) override {
        if (fInS3 || fFaultOffline || gLsGopDisabled != 0) return kIOReturnUnsupported;
        if (gLsGopHwCursor == 0 || fHwCursorBootOff || !fCurReady || !fCursorStateLock || !fHwMmioLock ||
            !fConnected || !fPoweredOn || fVblPaused) {
            hwCursorDisableSafe(true);
            OSAddAtomic64(1, &gCntHwCursorFallbacks);
            return kIOReturnUnsupported;
        }

        UInt32 *staging = (UInt32 *)IOMalloc((vm_size_t)kCurBufBytes);
        if (!staging) {
            hwCursorDisableSafe(true);
            OSAddAtomic64(1, &gCntHwCursorFallbacks);
            return kIOReturnNoMemory;
        }
        bzero(staging, (size_t)kCurBufBytes);

        IOHardwareCursorDescriptor desc;
        bzero(&desc, sizeof desc);
        desc.majorVersion              = kHardwareCursorDescriptorMajorVersion;
        desc.minorVersion              = kHardwareCursorDescriptorMinorVersion;
        desc.width                     = kCurMaxDim;
        desc.height                    = kCurMaxDim;
        desc.bitDepth                  = 32;
        desc.supportedSpecialEncodings = kTransparentEncodedPixel;

        IOHardwareCursorInfo ci;
        bzero(&ci, sizeof ci);
        ci.majorVersion       = kHardwareCursorInfoMajorVersion;
        ci.minorVersion       = kHardwareCursorInfoMinorVersion;
        ci.hardwareCursorData = (UInt8 *)staging;

        const bool converted = convertCursorImage(cursorImage, &desc, &ci);
        const uint32_t w = ci.cursorWidth;
        const uint32_t h = ci.cursorHeight;
        if (!converted || w == 0u || h == 0u || w > kCurMaxDim || h > kCurMaxDim) {
            IOFree(staging, (vm_size_t)kCurBufBytes);
            hwCursorDisableSafe(true);
            OSAddAtomic64(1, &gCntHwCursorFallbacks);
            return kIOReturnUnsupported;
        }

        /* Pad cursor width to 8-pixel (32-byte) row boundary for DMA burst alignment; right pad is transparent (0). */
        const uint32_t hwW = (w + 7u) & ~7u;
        if (!fCurKva[0] || !fCurKva[1]) {
            IOFree(staging, (vm_size_t)kCurBufBytes);
            hwCursorDisableSafe(true);
            OSAddAtomic64(1, &gCntHwCursorFallbacks);
            return kIOReturnUnsupported;
        }

        uint32_t *newHostImg = nullptr;
        if (!fCurHostImg) {
            newHostImg = (uint32_t *)IOMalloc((vm_size_t)kCurBufBytes);
        }

        /* Serialize fCurHostImg + BAR0 cursor VRAM upload against cursorApply() and handleResetQuiesce()
         * under open-interrupt fHwMmioLock (IF=1), preventing BAR0 writes during GPU MHB soft-reset. */
        IOLockLock(fHwMmioLock);
        if (!fCurHostImg && newHostImg) {
            fCurHostImg = newHostImg;
            newHostImg  = nullptr;
        }
        const uint32_t nextIdx = (fCurBufIdx ^ 1u) & 1u;
        uint32_t *dst = fCurKva[nextIdx];
        const bool skipBar0Now = fStopping || fInS3 || fInReset || fFaultOffline || gLsGopDisabled != 0;
        if (skipBar0Now && !fCurHostImg) {
            IOLockUnlock(fHwMmioLock);
            if (newHostImg) IOFree(newHostImg, (vm_size_t)kCurBufBytes);
            IOFree(staging, (vm_size_t)kCurBufBytes);
            OSAddAtomic64(1, &gCntHwCursorFallbacks);
            return kIOReturnUnsupported;
        }
        if (fCurHostImg) {
            bzero(fCurHostImg, (size_t)kCurBufBytes);
        }
        for (uint32_t y = 0; y < h; y++) {
            const UInt32 *srcRow = staging + (size_t)y * w;
            if (!skipBar0Now && dst) {
                uint32_t *dstRow = dst + (size_t)y * hwW;
                memcpy(dstRow, srcRow, (size_t)w * sizeof(uint32_t));
                if (hwW > w) {
                    bzero(dstRow + w, (size_t)(hwW - w) * sizeof(uint32_t));
                }
            }
            if (fCurHostImg) {
                memcpy(fCurHostImg + (size_t)y * hwW, srcRow, (size_t)w * sizeof(uint32_t));
            }
        }
        if (!skipBar0Now) {
            __asm__ __volatile__("sfence" ::: "memory");
        }

        IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
        fCurBufIdx         = nextIdx;
        fCurW              = hwW;
        fCurH              = h;
        fCurHaveImage      = true;
        fCurNeedVramReload = skipBar0Now;
        fCurStateSeq++;
        const SInt32 cx   = fCurX;
        const SInt32 cy   = fCurY;
        const bool   cvis = fCurVisible;
        IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st);

        if (!skipBar0Now) {
            hwCursorProgramLocked(cx, cy, cvis, true, hwW, h, nextIdx);
        }
        IOLockUnlock(fHwMmioLock);

        if (newHostImg) IOFree(newHostImg, (vm_size_t)kCurBufBytes);
        IOFree(staging, (vm_size_t)kCurBufBytes);

        OSAddAtomic64(1, &gCntHwCursorImgs);
        return kIOReturnSuccess;
    }

    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (fFaultOffline || gLsGopDisabled != 0) return kIOReturnUnsupported;
        if (gLsGopHwCursor == 0 || fHwCursorBootOff || !fCurReady || !fCursorStateLock || !fCursorCall) {
            if (fCurHwEnabled && fCursorCall && !fStopping && !fInS3 && !fInReset) {
                thread_call_enter(fCursorCall);
            }
            return kIOReturnUnsupported;
        }

        /* 1.2.30: NEVER perform PCIe BAR2 MMIO inside IOSimpleLockLockDisableInterrupt (IF=0).
         * Record target cursor state in RAM (~10ns) and offload register writes to fCursorCall (IF=1,
         * fHwMmioLock), matching NVRMFB (nvrm-fb.cpp:696-705,2953-2965) so a slow BAR2 transaction can
         * never stall pmap_flush_tlbs IPIs or trigger an NMIPI timeout panic. */
        IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorStateLock);
        const bool changed = (!fCurStateValid || x != fCurX || y != fCurY || visible != fCurVisible);
        fCurX          = x;
        fCurY          = y;
        fCurVisible    = visible;
        fCurStateValid = true;
        if (changed) fCurStateSeq++;
        IOSimpleLockUnlockEnableInterrupt(fCursorStateLock, st);

        const bool needApply = changed || (visible && !fCurHwEnabled) || (!visible && fCurHwEnabled);
        if (!fStopping && !fInS3 && !fInReset && needApply) {
            thread_call_enter(fCursorCall);
        }

        OSAddAtomic64(1, &gCntHwCursorMoves);
        return kIOReturnSuccess;
    }

    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }

    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        if (ordinal) {
            uint32_t wakeGen = fLastS3WakeGen;
            bool drmPresent = false;
            bool drmReady   = true;
            if (gHead0Fb) {
                gHead0Fb->queryDrmS3WakeGen(&wakeGen, &drmPresent, &drmReady);
            }
            const bool drmSawS3 = drmPresent && (!drmReady || wakeGen != fLastS3WakeGen);
            const bool isRealS3 = fS3Slept || (fWillSleepOff > 0) || drmSawS3;
            if (isRealS3) {
                const uint32_t targetGen = drmSawS3 ? wakeGen : 0u;
                const bool forceDrmWait  = drmPresent && !drmReady;
                if (fS3WakeCall) {
                    /* 1.2.29: Under PEGP@0, IOFramebuffer sets IOPMStrictTreeOrder=Yes, so XNU IOPM
                     * serializes sibling power-up (head 0 -> head 1 -> LsDRMDevice) and waits for
                     * setPowerState(1) ack on each child before invoking the next sibling. Returning
                     * an async timeout in 1.2.28 starved sibling LsDRMDevice for 20s (2x10s timeout).
                     * Match NVRMFB (nvrm-fb.cpp:5532-5583): return kIOPMAckImplied immediately so
                     * LsDRMDevice::setPowerState(1) runs at t+2ms, while fInS3=true + pagingState=false
                     * keep MMIO & WindowServer gated until fS3WakeCall finishes LsDRM + DDM + modeset. */
                    bool shouldSchedule = false;
                    uint32_t schedEpoch = 0u;
                    if (fStateLock) IOLockLock(fStateLock);
                    if (!fS3WakePending || fS3WakeScheduledEpoch != fS3WakeEpoch) {
                        fS3WakeTargetGen      = targetGen;
                        fS3WakeForceDrmWait   = forceDrmWait;
                        fS3WakeScheduledEpoch = fS3WakeEpoch;
                        schedEpoch            = fS3WakeEpoch;
                        fS3WakePending        = true;
                        shouldSchedule        = true;
                    }
                    if (fStateLock) IOLockUnlock(fStateLock);
                    if (shouldSchedule) {
                        IOLog("LsGopFB: head %u (DP_%c): S3 wake scheduled async (ack-immediate, drmPresent=%d drmReady=%d gen=%u lastGen=%u epoch=%u)\n",
                              fHeadIndex, portChar(fPortIdx), drmPresent ? 1 : 0, drmReady ? 1 : 0, wakeGen, fLastS3WakeGen, schedEpoch);
                        thread_call_enter(fS3WakeCall);
                    }
                    return kIOPMAckImplied;
                }
                completeS3Wake(targetGen, forceDrmWait, 0u, /*hasEpoch=*/false);
            } else {
                fInS3 = false;
                __sync_synchronize();
                applyPowerState(true, /*forceS3Modeset=*/false);
                handleEvent(kIOFBNotifyDidPowerOn);
            }
        } else {
            /* 1.2.27/1.2.29: Separate real System S3 (kIOFBNotifyWillSleep) from plain Display Sleep (DPMS).
             * Plain Display Sleep keeps PCI in D0, preserves CRTC/VRAM/timers, and avoids
             * display_device_hw_init() + full modeset + Cs/Epl_Underflow on display wake. */
            if (fStateLock) IOLockLock(fStateLock);
            fS3WakeEpoch++;
            if (fS3WakeCall && thread_call_cancel(fS3WakeCall)) {
                fS3WakePending = false;
            }
            if (fStateLock) IOLockUnlock(fStateLock);
            const bool isS3 = fInS3 || (fWillSleepOff > 0);
            if (isS3) {
                enterS3Suspend("setPowerState");
                handleEvent(kIOFBNotifyWillPowerOff);
                applyPowerState(false, false);
            } else {
                handleEvent(kIOFBNotifyWillPowerOff);
                applyPowerState(false, false);
            }
        }
        return kIOPMAckImplied;
    }

    IOReturn setAttribute(IOSelect attr, uintptr_t val) override {
        if (attr == kIOFBVariableRefreshRate) return setVrrEnabled(val != 0);
        if (attr == kIOFBHDRMetaDataAttribute) {
            return (val > 0x1000u) ? setHdrMeta((const void *)val) : kIOReturnBadArgument;
        }
        if (attr == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
        if (attr == kIOPowerAttribute) {
            if (val) {
                if (!fInS3) applyPowerState(true, false);
                IOReturn r = IOFramebuffer::setAttribute(attr, val);
                if (!fInS3) handleEvent(kIOFBNotifyDidPowerOn);
                return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
            }
            handleEvent(kIOFBNotifyWillPowerOff);
            if (!fInS3) applyPowerState(false, false);
            IOReturn r = IOFramebuffer::setAttribute(attr, val);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attr, val);
    }

    IOReturn getAttribute(IOSelect attr, uintptr_t *val) override {
        if (attr == kIOFBVariableRefreshRate) {
            if (!vrrCapable()) return kIOReturnUnsupported;
            if (val) *val = fVrrOn ? 1 : 0;
            return kIOReturnSuccess;
        }
        if (attr == kIOWindowServerActiveAttribute) { if (val) *val = 1; return kIOReturnSuccess; }
        if (attr == kIOHardwareCursorAttribute) {
            const bool canCur = fCurReady || (!fConnected && fSurfMap && fSlotBytes >= kCurTotalBytes);
            if (val) *val = (gLsGopHwCursor != 0 && !fHwCursorBootOff && canCur) ? 1 : 0;
            return kIOReturnSuccess;
        }
        return IOFramebuffer::getAttribute(attr, val);
    }

    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t val) override {
        if (attr == kConnectionPower) {
            if (!fInS3) applyPowerState(val != 0, false);
            return kIOReturnSuccess;
        }
        switch (attr) {
        case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default: return IOFramebuffer::setAttributeForConnection(idx, attr, val);
        }
    }

    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *val) override {
        if (idx != 0) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable:
            if (val) *val = fConnected ? 1 : 0;
            return kIOReturnSuccess;
        case kConnectionFlags: case kConnectionDisplayFlags:
            if (val) *val = 0;
            return kIOReturnSuccess;
        case kConnectionColorModesSupported: case kConnectionColorMode:
            if (val) *val = 1;
            return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerDepthsSupported:
            if (val) *val = fAllow10Bit
                            ? (kIODisplayRGBColorComponentBits8 | kIODisplayRGBColorComponentBits10)
                            : kIODisplayRGBColorComponentBits8;
            return kIOReturnSuccess;
        case kConnectionControllerColorDepth:
            if (val) *val = (fCurDepth == 1 || fHdrActive)
                            ? kIODisplayRGBColorComponentBits10
                            : kIODisplayRGBColorComponentBits8;
            return kIOReturnSuccess;
        case kConnectionSupportsHLDDCSense:
            return (fConnected && fEdidBlocks > 0) ? kIOReturnSuccess : kIOReturnUnsupported;
        case kConnectionSupportsAppleSense: case kConnectionSupportsLLDDCSense:
        case kConnectionDisplayParameterCount: case kConnectionDisplayParameters:
            return kIOReturnUnsupported;
        default: return IOFramebuffer::getAttributeForConnection(idx, attr, val);
        }
    }

    IOReturn connectFlags(IOIndex, IODisplayModeID mode, IOOptionBits *flags) override {
        if (!flags) return kIOReturnBadArgument;
        IOOptionBits fl = kDisplayModeValidFlag | kDisplayModeSafeFlag;
        if (mode == fDefaultModeId) fl |= kDisplayModeDefaultFlag;
        *flags = fl;
        return kIOReturnSuccess;
    }

    bool hasDDCConnect(IOIndex connectIndex) override {
        return (connectIndex == 0 && fConnected && fEdidBlocks > 0);
    }

    IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType,
                         IOOptionBits, UInt8 *data, IOByteCount *length) override {
        if (connectIndex != 0 || blockType != kIODDCBlockTypeEDID) return kIOReturnUnsupported;
        if (!fConnected || fEdidBlocks == 0 || blockNumber < 1 || blockNumber > fEdidBlocks) return kIOReturnNoDevice;
        if (!data || !length || *length < 128) return kIOReturnBadArgument;
        memcpy(data, fEdid + (blockNumber - 1u) * 128u, 128);
        *length = 128;
        return kIOReturnSuccess;
    }

    IOReturn getAppleSense(IOIndex, UInt32 *, UInt32 *, UInt32 *, UInt32 *) override { return kIOReturnUnsupported; }

    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (fn && fn->isEqualTo(LS_GOPFB_FN_SCANOUT)) {
            auto *r = (LsGopScanoutInfo *)p1;
            if (!r || (r->version != LS_GOPFB_ABI_VERSION &&
                       r->version != LS_GOPFB_ABI_VERSION2 &&
                       r->version != LS_GOPFB_ABI_VERSION3 &&
                       r->version != LS_GOPFB_ABI_VERSION4))
                return kIOReturnBadArgument;
            if (!fSurfMap) return kIOReturnNotReady;
            if (fStateLock) IOLockLock(fStateLock);
            r->kva    = (void *)fSurfMap->getVirtualAddress();
            r->phys   = fPhys;
            r->bytes  = fBytes;
            r->width  = fWidth;
            r->height = fHeight;
            r->pitch  = fRowBytes;
            if (r->version >= LS_GOPFB_ABI_VERSION2) {
                r->kva_back   = fBackKva;
                r->front_off  = fBar0Off;
                r->back_off   = fBackOff;
                r->flip_ready = fFlipReady ? 1u : 0u;
            }
            if (r->version >= LS_GOPFB_ABI_VERSION3) {
                const LsDdmMode &m = (fCurModeId >= 1 && fCurModeId <= (IODisplayModeID)fModeCount)
                                     ? fModes[fCurModeId - 1]
                                     : synthesizeTiming(fWidth, fHeight, 60u);
                r->hsync_start = m.hsync_start;
                r->hsync_end   = m.hsync_end;
                r->htotal      = m.htotal;
                r->vsync_start = m.vsync_start;
                r->vsync_end   = m.vsync_end;
                r->vtotal      = m.vtotal;
                r->pclk_khz    = m.clock_khz;
                r->refresh_hz  = m.vrefresh ? m.vrefresh : 60u;
                r->hsync_pos   = m.hsync_pos;
                r->vsync_pos   = m.vsync_pos;
                r->connected   = fConnected ? 1u : 0u;
            }
            if (r->version >= LS_GOPFB_ABI_VERSION4) {
                r->scanout_30bit = (fCurDepth == 1 || fHdrActive) ? 1u : 0u;
            }
            if (fStateLock) IOLockUnlock(fStateLock);
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(LS_GOPFB_FN_FLIP)) {
            auto *off = (const uint64_t *)p1;
            if (!off) return kIOReturnBadArgument;
            return flipToOffset(*off);
        }
        if (fn && fn->isEqualTo(LS_GOPFB_FN_WAIT_FLIP)) {
            return waitFlipReady();
        }
        if (fn && fn->isEqualTo(LS_GOPFB_DPE_IRQ_FN)) {
            handleDpeIrq((uint32_t)(uintptr_t)p1, (uint32_t)(uintptr_t)p2);
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(LS_GOPFB_FAULT_OFFLINE_FN)) {
            handleFaultOffline();
            return kIOReturnSuccess;
        }
        if (fn && fn->isEqualTo(LS_GOPFB_RESET_QUIESCE_FN)) {
            handleResetQuiesce(p1 != nullptr);
            return kIOReturnSuccess;
        }
        return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }
};

OSDefineMetaClassAndStructors(LsGopFB, IOFramebuffer)

/*
 * macOS 15 CoreDisplay::GetGPUVendorForFramebufferService() checks IOObjectCopyClass(fb)
 * against case-insensitive substrings {"Intel", "AMD", "AppleParavirt", "NVDA"}.
 * In single-GPU mode (no AMD/Intel card in slot), a class name without one of those
 * substrings leaves gSystemGPUVendors == 0, causing CoreDisplay::EnableWSAA() and
 * UseIOPresentment() to return false and disabling IOAccelDisplayPipe transactions.
 * Exposing LsAmdGopFB as a thin subclass of LsGopFB satisfies both CoreDisplay ("AMD" -> 0x4,
 * EnableWSAA=1, UseIOPresentment=1) and LsAccel's serviceMatching("LsGopFB") inheritance match.
 */
class LsAmdGopFB : public LsGopFB {
    OSDeclareDefaultStructors(LsAmdGopFB)
};
OSDefineMetaClassAndStructors(LsAmdGopFB, LsGopFB)

static LsGopFB *allocHeadFB() {
    return OSTypeAlloc(LsAmdGopFB);
}

static int lsgopfb_sysctl_vrr SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gLsGopVrrOn;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    LsGopFB *fb = gHead0Fb;
    if (!fb) return ENODEV;
    IOReturn r = fb->setVrrEnabled(val != 0);
    if (r == kIOReturnSuccess) return 0;
    if (r == kIOReturnNotPermitted) return EPERM;
    if (r == kIOReturnUnsupported) return ENOTSUP;
    return EIO;
}

static int lsgopfb_sysctl_gamma SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gLsGopGamma;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    LsGopFB *fb = gHead0Fb;
    if (!fb) return ENODEV;
    fb->setGlobalGammaEnabled(val != 0);
    return 0;
}

static int lsgopfb_sysctl_hdr SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gLsGopHdrOn;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    LsGopFB *root = gHead0Fb;
    if (!root) return ENODEV;
    LsGopFB *fb = root->findHdrTargetHead();
    IOReturn r = fb->setHdrEnabled(val != 0);
    if (r == kIOReturnSuccess) return 0;
    if (r == kIOReturnNotPermitted) return EPERM;
    if (r == kIOReturnUnsupported || r == kIOReturnUnsupportedMode) return ENOTSUP;
    if (r == kIOReturnNotReady) return EAGAIN;
    return EIO;
}

static int lsgopfb_sysctl_dp_range SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gLsGopDpRange;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    LsGopFB *root = gHead0Fb;
    if (!root) return ENODEV;
    root->setGlobalDpRange(val != 0);
    return 0;
}

static int lsgopfb_sysctl_verbose SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gLsFbVerbose;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    gLsFbVerbose = val ? 1 : 0;
    ls_ddm_set_verbose(gLsFbVerbose);
    return 0;
}

static int lsgopfb_sysctl_disable SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gLsGopDisabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    LsGopFB *root = gHead0Fb;
    if (!root) {
        gLsGopDisabled = val ? 1 : 0;
        return 0;
    }
    root->requestDisableState(val != 0);
    return 0;
}

static size_t lsFbStrLen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static void lsFbAppendStr(char *buf, size_t cap, size_t *pos, const char *s) {
    if (!buf || !pos || !s || cap == 0) return;
    while (*s && (*pos + 1u) < cap) {
        buf[(*pos)++] = *s++;
    }
    buf[*pos] = '\0';
}

static void lsFbAppendChar(char *buf, size_t cap, size_t *pos, char ch) {
    if (!buf || !pos || cap == 0 || (*pos + 1u) >= cap) return;
    buf[(*pos)++] = ch;
    buf[*pos] = '\0';
}

static void lsFbAppendHex(char *buf, size_t cap, size_t *pos, uint32_t v, unsigned digits) {
    static const char kHex[] = "0123456789abcdef";
    for (unsigned i = digits; i > 0u; i--) {
        lsFbAppendChar(buf, cap, pos, kHex[(v >> ((i - 1u) * 4u)) & 0xFu]);
    }
}

static void lsFbAppendS64(char *buf, size_t cap, size_t *pos, SInt64 v) {
    uint64_t uv = 0;
    if (v < 0) {
        lsFbAppendChar(buf, cap, pos, '-');
        uv = (uint64_t)(-(v + 1)) + 1ULL;
    } else {
        uv = (uint64_t)v;
    }
    char tmp[24];
    unsigned n = 0;
    do {
        tmp[n++] = (char)('0' + (uv % 10ULL));
        uv /= 10ULL;
    } while (uv != 0ULL && n < sizeof(tmp));
    while (n > 0u) {
        lsFbAppendChar(buf, cap, pos, tmp[--n]);
    }
}

/* Decode 16-bit half of Reg_Dhi_Mmio_12 (DHI_register.h:780-815):
 *   nibble 0..3 -> pipes D, C, B, A; bits 0..3 -> Cs, Epl1, Epl0, Vga (acklag uses bits 0..2). */
static void formatDhiHalfMask(uint32_t mask16, bool isAcklag, char *buf, size_t cap) {
    static const char kPipes[4] = { 'D', 'C', 'B', 'A' };
    static const char *const kFields[4] = { "Cs", "Epl1", "Epl0", "Vga" };
    const uint32_t maxBit = isAcklag ? 3u : 4u;
    size_t pos = 0;
    bool first = true;
    buf[0] = '\0';
    for (uint32_t p = 0; p < 4u; p++) {
        uint32_t nib = (mask16 >> (p * 4u)) & 0xFu;
        for (uint32_t b = 0; b < maxBit; b++) {
            if ((nib & (1u << b)) == 0u) continue;
            if (!first) lsFbAppendChar(buf, cap, &pos, ',');
            lsFbAppendChar(buf, cap, &pos, kPipes[p]);
            lsFbAppendChar(buf, cap, &pos, ':');
            lsFbAppendStr(buf, cap, &pos, kFields[b]);
            first = false;
        }
    }
    if (first) {
        strlcpy(buf, "none", cap);
    }
}

static int lsgopfb_sysctl_underflow_raw SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    uint32_t raw = gDhiUnderflowLastRaw;
    LsGopFB *root = gHead0Fb;
    if (root) {
        root->readDhiUnderflow(&raw, nullptr, nullptr);
    }
    return SYSCTL_OUT(req, &raw, sizeof(raw));
}

static int lsgopfb_sysctl_underflow_cnt SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    SInt64 cnt = gCntDhiUnderflow;
    LsGopFB *root = gHead0Fb;
    if (root) {
        root->readDhiUnderflow(nullptr, nullptr, &cnt);
    }
    return SYSCTL_OUT(req, &cnt, sizeof(cnt));
}

static int lsgopfb_sysctl_underflow_detail SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    uint32_t raw = gDhiUnderflowLastRaw;
    uint32_t seen = gDhiUnderflowSeenMask;
    SInt64 cnt = gCntDhiUnderflow;
    bool hwOk = false;
    LsGopFB *root = gHead0Fb;
    if (root) {
        hwOk = root->readDhiUnderflow(&raw, &seen, &cnt);
    }
    char ufStr[96];
    char ackStr[96];
    formatDhiHalfMask(raw & 0xFFFFu, false, ufStr, sizeof(ufStr));
    formatDhiHalfMask((raw >> 16) & 0xFFFFu, true, ackStr, sizeof(ackStr));
    char buf[256];
    size_t pos = 0;
    buf[0] = '\0';
    lsFbAppendStr(buf, sizeof(buf), &pos, "raw=0x");
    lsFbAppendHex(buf, sizeof(buf), &pos, raw, 8u);
    lsFbAppendStr(buf, sizeof(buf), &pos, " uf=");
    lsFbAppendStr(buf, sizeof(buf), &pos, ufStr);
    lsFbAppendStr(buf, sizeof(buf), &pos, " acklag=");
    lsFbAppendStr(buf, sizeof(buf), &pos, ackStr);
    lsFbAppendStr(buf, sizeof(buf), &pos, " cnt=");
    lsFbAppendS64(buf, sizeof(buf), &pos, cnt);
    lsFbAppendStr(buf, sizeof(buf), &pos, " seen=0x");
    lsFbAppendHex(buf, sizeof(buf), &pos, seen & 0xFFFFu, 4u);
    if (!hwOk) {
        lsFbAppendStr(buf, sizeof(buf), &pos, " state=offline");
    }
    return SYSCTL_OUT(req, buf, lsFbStrLen(buf) + 1u);
}

static int lsgopfb_sysctl_underflow_clear SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr || val == 0) return err;
    if (val != 1 && val != 2) return EINVAL;
    LsGopFB *root = gHead0Fb;
    if (!root) return ENODEV;
    return root->clearDhiUnderflow(val);
}

static int lsgopfb_sysctl_dp_link SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS];
    LsGopFB *root = gHead0Fb;
    bool ok = (root != nullptr) && root->readLinkTelemetry(ports);
    char buf[1024];
    size_t len = ls_ddm_format_dp_link(ok ? ports : nullptr, buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, len + 1u);
}

static int lsgopfb_sysctl_dpcd_dsc SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    LsDdmLinkTelemetry ports[LS_DDM_MAX_PORTS];
    LsGopFB *root = gHead0Fb;
    bool ok = (root != nullptr) && root->readLinkTelemetry(ports);
    char buf[1536];
    size_t len = ls_ddm_format_dpcd_dsc(ok ? ports : nullptr, buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, len + 1u);
}
