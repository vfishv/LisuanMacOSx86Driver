/*
 * LsGopFB v1.2.8 - Multi-head macOS 15 IOFramebuffer for Lisuan 7G100 (4c54:5006).
 *
 * Adapted from NullMoth Systems NMGopFB (kexts/NMGopFB/gopfb.cpp, nm_gopfb.h)
 *   Copyright (c) 2026 NullMoth Systems.
 *   SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Uses Lisuan's official OS-agnostic DDM display engine (Dual MIT/GPLv2) for:
 *   - 4-port DP detection (DP_A..DP_D) & EDID/DisplayID mode parsing
 *   - Per-port native modesetting (CRTC + PLNS + PLL + DP Link Training) & HiDPI V2 timings
 *   - Per-port DPMS sleep / wake
 *   - 1 Hz HPD hotplug & short-pulse IRQ_HPD link maintenance
 *   - Per-head hardware cursor plane (DISP_CURSOR_PLANE, opt-in via debug.lsgopfb_hwcursor)
 *
 * Safety boot-args:
 *   -lsgopfboff    : decline completely
 *   -lsmodesetoff  : disable hardware modesetting (stay on boot GOP resolution)
 *   -lshpdoff      : disable 1 Hz DP hotplug poller
 *   -lsdpmsoff     : disable hardware DPMS sleep/wake register writes
 *   -lsdualoff     : single-head mode only
 *   -lsflipoff     : single-buffer mode only
 *   -lshwcursoroff : disable hardware cursor plane completely
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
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

static int gLsFbVerbose = 0;
#define LSFB_LOG(fmt, ...) do { if (gLsFbVerbose) IOLog("LsGopFB: " fmt "\n", ##__VA_ARGS__); } while (0)

static int    gLsGopVsyncFlip       = 1;  /* RW sysctl debug.lsgopfb_vsync_flip (0 = immediate 1.2.2 behavior) */
static int    gLsGopHwCursor        = 1;  /* RW sysctl debug.lsgopfb_hwcursor (1 = default on, 0 = software cursor) */
static int    gLsGopSr2fBoot        = -1; /* RO sysctl debug.lsgopfb_sr2f_boot (raw UEFI SR_2F byte on head 0) */
static SInt64 gCntFlipWaits         = 0;  /* RO sysctl debug.lsgopfb_flip_waits */
static SInt64 gCntFlipWaitTimeouts  = 0;  /* RO sysctl debug.lsgopfb_flip_wait_timeouts */
static SInt64 gCntVblLocks          = 0;  /* RO sysctl debug.lsgopfb_vbl_locks */
static SInt64 gCntHwCursorImgs      = 0;  /* RO sysctl debug.lsgopfb_hwcursor_imgs */
static SInt64 gCntHwCursorMoves     = 0;  /* RO sysctl debug.lsgopfb_hwcursor_moves */
static SInt64 gCntHwCursorFallbacks = 0;  /* RO sysctl debug.lsgopfb_hwcursor_fallbacks */

SYSCTL_INT(_debug, OID_AUTO, lsgopfb_vsync_flip, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopVsyncFlip, 0, "1 = Enable hardware VSync-edge flip (SR_2F) + pre-blit wait + HW VBL lock");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_hwcursor, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopHwCursor, 0, "1 = Enable 7G100 hardware cursor plane (DISP_CURSOR_PLANE, default 1)");
SYSCTL_INT(_debug, OID_AUTO, lsgopfb_sr2f_boot, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsGopSr2fBoot, 0, "Raw UEFI boot value of head 0 SR_2F register before LsGopFB init");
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

static constexpr uint16_t kLisuanVendor    = 0x4c54u;
static constexpr uint16_t kLisuan7G100     = 0x5006u;
static constexpr uint64_t kLsDependentID   = 0x4C53473100000001ULL; /* "LSG1" */
static constexpr uint64_t kGopReserveBytes = 128ULL * 1024ULL * 1024ULL;
static constexpr uint32_t kMaxHeads        = 4u;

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
extern "C" { KMOD_EXPLICIT_DECL(com.lisuan.LsGopFB, "1.2.8", _start, _stop) }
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

class LsGopFB : public IOFramebuffer {
    OSDeclareDefaultStructors(LsGopFB)

    IOPCIDevice      *fPci = nullptr;   /* Head 0 keeps non-owning ref to parent PCI device */
    IOMemoryMap      *fSurfMap = nullptr;
    IOMemoryMap      *fMmioMap = nullptr;
    volatile uint8_t *fMmio = nullptr;
    LsDdmCtx         *fDdm = nullptr;   /* Owned by Head 0, borrowed by Heads 1..3 */
    IOLock           *fStateLock = nullptr;
    IOSimpleLock     *fCursorLock = nullptr;

    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq               fVbl, fConnect;
    thread_call_t     fVblTimer = nullptr;
    thread_call_t     fHpdTimer = nullptr;
    uint64_t          fVblNext = 0;
    uint64_t          fFrameNs = 16666667ULL; /* dynamically updated from exact pixel clock */
    uint32_t          fVdisplay = 0;
    uint32_t          fVtotal = 0;
    bool              fSysctlInstalled = false;
    volatile bool     fStopping = false;
    volatile bool     fVblPaused = false;
    volatile bool     fConnected = true;
    volatile bool     fPoweredOn = true;
    bool              fHwModeApplied = false;
    bool              fModeSwitchedByDdm = false;
    bool              fModesetEnabled = true;
    bool              fDpmsEnabled = true;
    bool              fGammaEnabled = true;
    bool              fGammaCached = false;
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
    uint32_t          fPortIdx = 0;     /* physical DP port 0..3 (DP_A..DP_D) */
    bool              fIsSecondary = false;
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
    bool              fCurHwEnabled = false;
    bool              fCurVisible = false;
    uint32_t          fCurW = 0, fCurH = 0;
    uint32_t          fCurBufIdx = 0;
    SInt32            fCurX = 0, fCurY = 0;
    uint64_t          fCurOff[2] = {};
    uint32_t         *fCurKva[2] = {};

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

    void applyVsyncOnFlip(bool enable) const {
        if (!fMmio || fPortIdx >= 4u) return;
        const uint32_t off = kSrOffTable[fPortIdx] + kRegSr2fOff;
        uint8_t cur  = mmioR8(off);
        uint8_t want = enable ? (uint8_t)(cur | 0x01u) : (uint8_t)(cur & ~0x01u);
        if (want != cur) mmioW8(off, want);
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

    /* Hardware cursor register helpers (interrupt-safe, caller holds fCursorLock).
     * Basis: disp_plane.c:250-255,277-278,423-446; disp_crtc.c:500-505; disp_pipe.c:71,383-384;
     *        PLNS_register.h:458-489,694-761,900-1016; SR_register.h:648-657; gf_kms.c:1094-1114. */
    void hwCursorDisableLocked() {
        if (!fMmio || !fPlnsOff) {
            fCurHwEnabled = false;
            return;
        }
        uint32_t r0 = mmioR32(fPlnsOff + kRegPlnsMmio0);
        mmioW32(fPlnsOff + kRegPlnsMmio0, r0 | (1u << 2)); /* Cs_Stop_Req = 1 */
        mmioW32(fPlnsOff + kRegPlnsMmio9, 0u);             /* Cs_En = 0 */
        uint32_t r1 = mmioR32(fPlnsOff + kRegPlnsMmio1);
        mmioW32(fPlnsOff + kRegPlnsMmio1, (r1 & 0xFFFF0000u) | (1u << 18) | (1u << 2));
        fCurHwEnabled = false;
    }

    void hwCursorDisableSafe(bool dropImage) {
        if (!fCursorLock) {
            if (dropImage) fCurHaveImage = false;
            return;
        }
        IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorLock);
        if (dropImage) fCurHaveImage = false;
        if (fCurHwEnabled) hwCursorDisableLocked();
        IOSimpleLockUnlockEnableInterrupt(fCursorLock, st);
    }

    void hwCursorProgramLocked() {
        if (!fCurReady || !fCurHaveImage || !fCurVisible || !fConnected || !fPoweredOn ||
            fVblPaused || !fMmio || !fPlnsOff || gLsGopHwCursor == 0 || fHwCursorBootOff) {
            if (fCurHwEnabled) hwCursorDisableLocked();
            return;
        }
        const SInt32 cw = (SInt32)fCurW;
        const SInt32 ch = (SInt32)fCurH;
        if (cw <= 0 || ch <= 0 ||
            fCurX >= (SInt32)fWidth || fCurY >= (SInt32)fHeight ||
            fCurX + cw <= 0 || fCurY + ch <= 0) {
            if (fCurHwEnabled) hwCursorDisableLocked();
            return;
        }
        const uint32_t srcX  = (fCurX < 0) ? (uint32_t)(-fCurX) : 0u;
        const uint32_t srcY  = (fCurY < 0) ? (uint32_t)(-fCurY) : 0u;
        const uint32_t scrnX = (fCurX > 0) ? (uint32_t)fCurX : 0u;
        const uint32_t scrnY = (fCurY > 0) ? (uint32_t)fCurY : 0u;

        /* Immediate cursor flip (Cs_Vsync_On_Flip = 0, gf_kms.c:1114 / disp_crtc.c:503-504) */
        if (fPortIdx < 4u) {
            const uint32_t sr2fOff = kSrOffTable[fPortIdx] + kRegSr2fOff;
            uint8_t cur = mmioR8(sr2fOff);
            if (cur & 0x04u) mmioW8(sr2fOff, (uint8_t)(cur & ~0x04u));
        }
        /* Clear Cs_Stop_Req before enabling (disp_plane.c:277-278) */
        uint32_t r0 = mmioR32(fPlnsOff + kRegPlnsMmio0);
        if (r0 & (1u << 2)) mmioW32(fPlnsOff + kRegPlnsMmio0, r0 & ~(1u << 2));

        const uint32_t r9 = 1u | (4u << 1) | ((fCurH & 0x1FFu) << 4) |
                            ((fCurW & 0x1FFu) << 16) | (0u << 28);
        const uint32_t rA = (scrnY & 0x1FFFu) | ((scrnX & 0x3FFFu) << 16);
        const uint32_t rB = (srcY & 0xFFu) | ((srcX & 0xFFu) << 8) | (3u << 16);
        const uint32_t rC = (uint32_t)((fCurOff[fCurBufIdx] >> 5) & 0x7FFFFFFFu);
        const uint32_t rF = (1u << 2); /* Cs_Sec=0, Cs_Snoop=0, Cs_Fb=1 */

        mmioW32(fPlnsOff + kRegPlnsMmio9, r9);
        mmioW32(fPlnsOff + kRegPlnsMmioA, rA);
        mmioW32(fPlnsOff + kRegPlnsMmioB, rB);
        mmioW32(fPlnsOff + kRegPlnsMmioC, rC);
        mmioW32(fPlnsOff + kRegPlnsMmioF, rF);

        uint32_t r1 = mmioR32(fPlnsOff + kRegPlnsMmio1);
        mmioW32(fPlnsOff + kRegPlnsMmio1, (r1 & 0xFFFF0000u) | (1u << 18) | (1u << 2));
        fCurHwEnabled = true;
    }

    /* Build fModes[0..fModeCount-1]: mode ID 1 is startup/GOP mode, 2..N are EDID modes from DDM */
    void rebuildModeList(uint32_t bootW, uint32_t bootH) {
        if (fStateLock) IOLockLock(fStateLock);
        fModeCount     = 0;
        fDefaultModeId = 1;

        LsDdmMode edidModes[LS_DDM_MAX_MODES] = {};
        uint32_t nEdid = 0;
        if (fDdm && fModesetEnabled && fConnected) {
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

        /* Append all remaining distinct EDID modes (including 3840x2160@60Hz & high refresh!) */
        for (uint32_t i = 0; i < nEdid && fModeCount < LS_DDM_MAX_MODES; i++) {
            if ((int)i == bootMatch) continue;
            fModes[fModeCount] = edidModes[i];
            if (edidModes[i].preferred && fDefaultModeId == 1) {
                fDefaultModeId = (IODisplayModeID)(fModeCount + 1u);
            }
            fModeCount++;
        }
        if (fModes[0].preferred) {
            fDefaultModeId = 1;
        }
        fCurModeId = 1;
        updateTimingLocked(fModes[0]);

        LSFB_LOG("head %u (DP_%c): mode list built (%u modes, startup=%ux%u@%uHz, default_id=%u=%ux%u@%uHz)",
                 fHeadIndex, 'A' + (int)fPortIdx, fModeCount,
                 fModes[0].hdisplay, fModes[0].vdisplay, fModes[0].vrefresh,
                 (unsigned)fDefaultModeId,
                 fModes[fDefaultModeId - 1].hdisplay, fModes[fDefaultModeId - 1].vdisplay,
                 fModes[fDefaultModeId - 1].vrefresh);
        if (fStateLock) IOLockUnlock(fStateLock);
    }

    IOReturn waitFlipReady() const {
        if (!fFlipReady || !fMmio || !fPlnsOff || !fPoweredOn || !gLsGopVsyncFlip)
            return kIOReturnSuccess;
        /* Reg_Plns_Mmio_1 bit 0 (Epl0_Sw_Flip_Trig) stays 1 while pending and auto-clears to 0
         * when hardware latches the new buffer at the VSync rising edge (disp_crtc.c:552-562). */
        if ((mmioR32(fPlnsOff + 0x04u) & 1u) == 0u) return kIOReturnSuccess;
        OSAddAtomic64(1, &gCntFlipWaits);
        for (int i = 0; i < 4 && (mmioR32(fPlnsOff + 0x04u) & 1u); i++) {
            IODelay(50);
        }
        for (int ms = 0; ms < 25 && (mmioR32(fPlnsOff + 0x04u) & 1u); ms++) {
            if (fStopping || !fPoweredOn || !gLsGopVsyncFlip) return kIOReturnSuccess;
            IOSleep(1);
        }
        if (mmioR32(fPlnsOff + 0x04u) & 1u) {
            OSAddAtomic64(1, &gCntFlipWaitTimeouts);
        }
        return kIOReturnSuccess;
    }

    IOReturn flipToOffset(uint64_t vramOff) {
        if (!fFlipReady || !fMmio || !fPlnsOff || !fPoweredOn) return kIOReturnUnsupported;
        if (vramOff != fBar0Off && vramOff != fBackOff) return kIOReturnBadArgument;
        applyVsyncOnFlip(gLsGopVsyncFlip != 0);
        mmioW32(fPlnsOff + 0x44u, (uint32_t)((vramOff >> 5) & 0x7fffffffu));
        uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
        mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16) | 1u);
        return kIOReturnSuccess;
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

        if (portInfo.connected && portInfo.edid_blocks > 0) {
            fb->fEdidBlocks = portInfo.edid_blocks;
            memcpy(fb->fEdid, portInfo.edid, (size_t)fb->fEdidBlocks * 128u);
        }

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
        LSFB_LOG("head %u: PUBLISHED on DP_%c/PLNS_%c (0x%x) slot=0x%llx (%llu MiB) %ux%u (edid=%u blk, modes=%u, double=%d, uefi=%d)",
                 headIdx, 'A' + (int)portIdx, 'A' + (int)portIdx, fb->fPlnsOff,
                 (unsigned long long)slotBaseOff, (unsigned long long)(slotBytes >> 20),
                 fb->fWidth, fb->fHeight, fb->fEdidBlocks, fb->fModeCount,
                 fb->fFlipReady ? 1 : 0, alreadyLitByUefi ? 1 : 0);
        return true;
    }

    /* ---- Stage 5: Hotplug event handlers ---- */
    void onHotplugOut() {
        LSFB_LOG("head %u (DP_%c): HOTPLUG OUT -> blanking & notifying macOS", fHeadIndex, 'A' + (int)fPortIdx);
        fConnected = false;
        fEdidBlocks = 0;
        hwCursorDisableSafe(true);
        if (fDdm && fDpmsEnabled) {
            ls_ddm_dpms(fDdm, fPortIdx, 0);
        }
        if (fConnect.proc) {
            fConnect.proc(fConnect.target, fConnect.ref);
        }
    }

    void onHotplugIn() {
        LSFB_LOG("head %u (DP_%c): HOTPLUG IN -> probing EDID/modes & notifying macOS", fHeadIndex, 'A' + (int)fPortIdx);
        LsDdmProbeResult res {};
        if (fDdm) {
            ls_ddm_detect_ports(fDdm, (uint8_t)(1u << fPortIdx), &res);
            const LsDdmPortInfo &pi = res.ports[fPortIdx];
            if (pi.connected && pi.edid_blocks > 0) {
                fEdidBlocks = pi.edid_blocks;
                memcpy(fEdid, pi.edid, (size_t)fEdidBlocks * 128u);
            }
        }
        fConnected = true;
        fHwModeApplied = false; /* force re-apply on next setDisplayMode or wake */
        rebuildModeList(fWidth ? fWidth : fGopWidth, fHeight ? fHeight : fGopHeight);
        if (fDdm && fModesetEnabled && fPoweredOn && fModeCount > 0) {
            /* Re-light immediately at current/startup mode so display wakes smoothly */
            IODisplayModeID target = (fDefaultModeId >= 1 && fDefaultModeId <= fModeCount) ? fDefaultModeId : 1;
            const LsDdmMode &m = fModes[target - 1];
            uint32_t pitch = alignPitch(m.hdisplay);
            if ((uint64_t)pitch * m.vdisplay <= fSlotBytes) {
                if (ls_ddm_set_mode(fDdm, fPortIdx, &m, fBar0Off, pitch, 8u) == 0) {
                    updateDoubleBufferGeometry(m.hdisplay, m.vdisplay, pitch);
                    fCurModeId = target;
                    fHwModeApplied = true;
                    fModeSwitchedByDdm = true;
                    fFrameNs = 1000000000ULL / (m.vrefresh ? m.vrefresh : 60u);
                }
            }
        }
        if (fConnect.proc) {
            fConnect.proc(fConnect.target, fConnect.ref);
        }
    }

    static void hpdPollFire(thread_call_param_t p0, thread_call_param_t) {
        LsGopFB *me = (LsGopFB *)p0;
        if (!me || me->fStopping || !me->fDdm) return;

        uint8_t states[LS_DDM_MAX_PORTS] = {};
        uint8_t mask = ls_ddm_poll_hpd(me->fDdm, states);

        for (uint32_t p = 0; p < LS_DDM_MAX_PORTS; p++) {
            const bool nowConn = (states[p] == 1u || states[p] == 2u);
            const bool wasConn = ((me->fLastHpdMask & (1u << p)) != 0);

            if (states[p] == 2u && wasConn && me->fPortToHead[p] && me->fPortToHead[p]->fPoweredOn) {
                /* Short-pulse IRQ_HPD: DP sink link maintenance */
                ls_ddm_irq_hpd(me->fDdm, p);
            }
            if (nowConn == wasConn) continue;

            if (LsGopFB *head = me->fPortToHead[p]) {
                if (!nowConn) head->onHotplugOut();
                else          head->onHotplugIn();
            } else if (nowConn && !PE_parse_boot_argn("-lsdualoff", nullptr, 0)) {
                /* Newly hotplugged port that had no head at boot */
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
                        }
                    }
                }
            }
        }
        me->fLastHpdMask = mask;

        if (!me->fStopping && me->fHpdTimer) {
            uint64_t d = 0;
            clock_interval_to_deadline(1000, kMillisecondScale, &d);
            thread_call_enter_delayed(me->fHpdTimer, d);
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

    /* ---- Stage 5: Sleep / Wake DPMS ---- */
    void applyPowerState(bool on) {
        if (on == fPoweredOn) return;
        fPoweredOn = on;
        fVblPaused = !on;
        if (!fDdm || !fDpmsEnabled) return;

        if (!on) {
            LSFB_LOG("head %u (DP_%c): power OFF (DPMS sleep)", fHeadIndex, 'A' + (int)fPortIdx);
            hwCursorDisableSafe(false);
            ls_ddm_dpms(fDdm, fPortIdx, 0);
        } else {
            LSFB_LOG("head %u (DP_%c): power ON (DPMS wake)", fHeadIndex, 'A' + (int)fPortIdx);
            bool plnsAlive = (fMmio && fPlnsOff) ? ((mmioR32(fPlnsOff + 0x40u) & 1u) != 0) : false;
            if ((!plnsAlive || fModeSwitchedByDdm) && fModesetEnabled && fCurModeId >= 1 && fCurModeId <= fModeCount) {
                const LsDdmMode &m = fModes[fCurModeId - 1];
                ls_ddm_set_mode(fDdm, fPortIdx, &m, fBar0Off, fRowBytes, (fCurDepth == 1) ? 10u : 8u);
                fHwModeApplied = true;
            } else {
                ls_ddm_dpms(fDdm, fPortIdx, 1);
                applyVsyncOnFlip(gLsGopVsyncFlip != 0);
                if (fMmio && fPlnsOff) {
                    uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
                    mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16));
                }
            }
            reapplyCachedGamma();
        }
    }

    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        LsGopFB *me = (LsGopFB *)p0;
        if (me->fStopping) return;
        if (!me->fVblPaused && me->fVbl.proc) {
            me->fVbl.proc(me->fVbl.target, me->fVbl.ref);
        }
        const uint64_t frameNs = me->fFrameNs ? me->fFrameNs : 16666667ULL;
        uint64_t nextDelayNs = frameNs;
        if (gLsGopVsyncFlip != 0 && !me->fVblPaused && me->fPoweredOn &&
            me->fMmio && me->fPlnsOff && me->fVtotal > me->fVdisplay && me->fVdisplay > 0u) {
            /* Phase-lock VBL timer to live hardware vertical scanline Rback_Vcounter (PLNS+0xb0,
             * gf_kms.c:1611: [0..vdisplay-1] active, [vdisplay..vtotal-1] VBlank). */
            const uint32_t r2c   = me->mmioR32(me->fPlnsOff + kRegPlnsMmio2c);
            const uint32_t vcnt  = r2c & 0x1fffu;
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

    bool adoptFirmwareFramebuffer(IOPCIDevice *pci, uint64_t desiredSlotBytes) {
        PE_Video v {};
        if (IOService::getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess) {
            LSFB_LOG("no console info - leaving firmware screen");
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
        GopGeom g {};
        if (!validateGopGeometry(v, bars, n, &g)) {
            LSFB_LOG("console 0x%llx %lux%lu pitch=%lu bpp=%lu failed geometry/BAR check",
                     (unsigned long long)v.v_baseAddr, v.v_width, v.v_height, v.v_rowBytes, v.v_depth);
            return false;
        }
        fBar0PhysBase = (g.bar == 0) ? bars[0].phys : g.phys;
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
        LSFB_LOG("adopted GOP %ux%u pitch=%u at 0x%llx (BAR%u +0x%llx, pre-mapped %llu MiB WC)",
                 fWidth, fHeight, fRowBytes, (unsigned long long)fPhys, g.bar,
                 (unsigned long long)g.bar_off, (unsigned long long)(mapBytes >> 20));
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
        if (vid != kLisuanVendor || did != kLisuan7G100) return nullptr;
        return IOFramebuffer::probe(provider, score);
    }

    bool start(IOService *provider) override {
        if (PE_parse_boot_argn("-lsverbose", nullptr, 0)) gLsFbVerbose = 1;
        fStateLock  = IOLockAlloc();
        fCursorLock = IOSimpleLockAlloc();
        if (fIsSecondary) {
            setProperty("IOFBDependentID", kLsDependentID, 64);
            setProperty("IOFBDependentIndex", (UInt64)fHeadIndex, 32);
            if (!IOFramebuffer::start(provider)) {
                OSSafeReleaseNULL(fMmioMap);
                fMmio = nullptr;
                OSSafeReleaseNULL(fSurfMap);
                if (fCursorLock) { IOSimpleLockFree(fCursorLock); fCursorLock = nullptr; }
                if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
                return false;
            }
            armVbl();
            registerPowerDriver(this, kPowerStates, 2);
            LSFB_LOG("v1.2.8 head %u (DP_%c) started %ux%u (edid=%u modes=%u flip=%d hwcur=%d vsync_flip=%d)",
                     fHeadIndex, 'A' + (int)fPortIdx, fWidth, fHeight,
                     fEdidBlocks, fModeCount, fFlipReady ? 1 : 0, fCurReady ? 1 : 0, gLsGopVsyncFlip);
            return true;
        }

        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci) {
            if (fCursorLock) { IOSimpleLockFree(fCursorLock); fCursorLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            return false;
        }
        fPci = pci;
        fModesetEnabled  = !PE_parse_boot_argn("-lsmodesetoff", nullptr, 0);
        fAllow10Bit      = !PE_parse_boot_argn("-lsno10bit", nullptr, 0);
        fDpmsEnabled     = !PE_parse_boot_argn("-lsdpmsoff", nullptr, 0);
        fGammaEnabled    = !PE_parse_boot_argn("-lsnogamma", nullptr, 0);
        fHwCursorBootOff = PE_parse_boot_argn("-lshwcursoroff", nullptr, 0);
        if (PE_parse_boot_argn("-lsvsyncoff", nullptr, 0)) gLsGopVsyncFlip = 0;

        pci->setMemoryEnable(true);

        /* Publish PCI display identity & 12 GiB VRAM for System Information / About This Mac */
        static const char kModel[] = "Lisuan 7G100";
        static constexpr uint64_t kVramBytes = 12ULL << 30;
        if (!pci->getProperty("model"))
            pci->setProperty("model", (void *)kModel, (unsigned)sizeof(kModel));
        if (!pci->getProperty("VRAM,totalsize"))
            pci->setProperty("VRAM,totalsize", kVramBytes, 64);
        if (!pci->getProperty("VRAM,totalMB"))
            pci->setProperty("VRAM,totalMB", (UInt64)(kVramBytes >> 20), 32);

        /* Pre-map BAR2 MMIO first so we know how many heads are active before choosing 64 MiB vs 32 MiB slot */
        LsDdmProbeResult ddmRes {};
        if (IODeviceMemory *bar2 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2)) {
            fMmioMap = bar2->map(kIOMapInhibitCache);
            if (fMmioMap) {
                fMmio = (volatile uint8_t *)fMmioMap->getVirtualAddress();
                if (!PE_parse_boot_argn("-lsddmoff", nullptr, 0)) {
                    fDdm = ls_ddm_create(fMmio, (uint32_t)bar2->getLength());
                    if (fDdm) {
                        ls_ddm_detect_ports(fDdm, 0x0Fu, &ddmRes);
                        fLastHpdMask = ddmRes.detected_mask;
                    }
                }
            }
        }

        /* 1-2 monitors -> 64 MiB/head (dual 4K double-buffered!); 3-4 monitors -> 32 MiB/head */
        const uint64_t slotSize = (ddmRes.connected_count <= 2u) ? (64ULL << 20) : (32ULL << 20);
        if (!adoptFirmwareFramebuffer(pci, slotSize)) {
            if (fDdm) { ls_ddm_destroy(fDdm); fDdm = nullptr; }
            OSSafeReleaseNULL(fMmioMap); fMmio = nullptr;
            if (fCursorLock) { IOSimpleLockFree(fCursorLock); fCursorLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            return false;
        }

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
        fPortToHead[fPortIdx] = this;

        if (fPortIdx < LS_DDM_MAX_PORTS && ddmRes.ports[fPortIdx].connected && ddmRes.ports[fPortIdx].edid_blocks > 0) {
            fEdidBlocks = ddmRes.ports[fPortIdx].edid_blocks;
            memcpy(fEdid, ddmRes.ports[fPortIdx].edid, (size_t)fEdidBlocks * 128u);
        }

        updateDoubleBufferGeometry(fGopWidth, fGopHeight, fGopRowBytes);
        if (fMmio && fPortIdx < 4u) {
            gLsGopSr2fBoot = (int)mmioR8(kSrOffTable[fPortIdx] + kRegSr2fOff);
            if (gLsGopVsyncFlip != 0) applyVsyncOnFlip(true);
            IOLog("LsGopFB: v1.2.3 head 0 (DP_%c) boot SR_2F=0x%02x (Epl0_Vsync_On_Flip=%u) -> vsync_flip=%d\n",
                  'A' + (int)fPortIdx, gLsGopSr2fBoot, (unsigned)(gLsGopSr2fBoot & 1), gLsGopVsyncFlip);
        }
        if (fFlipReady && fMmio && fPlnsOff) {
            uint32_t r1 = mmioR32(fPlnsOff + 0x04u);
            mmioW32(fPlnsOff + 0x04u, r1 | (1u << 16));
        }
        rebuildModeList(fGopWidth, fGopHeight);

        setProperty("IOFBDependentID", kLsDependentID, 64);
        setProperty("IOFBDependentIndex", 0ULL, 32);
        if (!IOFramebuffer::start(provider)) {
            if (fDdm) { ls_ddm_destroy(fDdm); fDdm = nullptr; }
            OSSafeReleaseNULL(fMmioMap); fMmio = nullptr;
            OSSafeReleaseNULL(fSurfMap);
            if (fCursorLock) { IOSimpleLockFree(fCursorLock); fCursorLock = nullptr; }
            if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
            return false;
        }
        if (!fSysctlInstalled) {
            sysctl_register_oid(&sysctl__debug_lsgopfb_vsync_flip);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor);
            sysctl_register_oid(&sysctl__debug_lsgopfb_sr2f_boot);
            sysctl_register_oid(&sysctl__debug_lsgopfb_flip_waits);
            sysctl_register_oid(&sysctl__debug_lsgopfb_flip_wait_timeouts);
            sysctl_register_oid(&sysctl__debug_lsgopfb_vbl_locks);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor_imgs);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor_moves);
            sysctl_register_oid(&sysctl__debug_lsgopfb_hwcursor_fallbacks);
            fSysctlInstalled = true;
        }
        armVbl();
        registerPowerDriver(this, kPowerStates, 2);
        LSFB_LOG("v1.2.8 head 0 (DP_%c) started %ux%u slot=%lluMiB (edid=%u modes=%u flip=%d hwcur=%d vsync=%d frameNs=%llu active_plns=%u modeset=%d dpms=%d 10bit=%d)",
                 'A' + (int)fPortIdx, fWidth, fHeight, (unsigned long long)(fSlotBytes >> 20),
                 fEdidBlocks, fModeCount, fFlipReady ? 1 : 0, fCurReady ? 1 : 0, gLsGopVsyncFlip,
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
        }

        armHpdPoller();
        return true;
    }

    void stop(IOService *provider) override {
        fStopping = true;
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
        if (!fIsSecondary && fSysctlInstalled) {
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vsync_flip);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_sr2f_boot);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_flip_waits);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_flip_wait_timeouts);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_vbl_locks);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor_imgs);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor_moves);
            sysctl_unregister_oid(&sysctl__debug_lsgopfb_hwcursor_fallbacks);
            fSysctlInstalled = false;
        }
        hwCursorDisableSafe(true);
        if (!fIsSecondary && fDdm) {
            ls_ddm_destroy(fDdm);
            fDdm = nullptr;
        }
        fFlipReady = false;
        fCurReady  = false;
        fMmio = nullptr;
        OSSafeReleaseNULL(fMmioMap);
        OSSafeReleaseNULL(fSurfMap);
        if (fCursorLock) { IOSimpleLockFree(fCursorLock); fCursorLock = nullptr; }
        if (fStateLock) { IOLockFree(fStateLock); fStateLock = nullptr; }
        IOFramebuffer::stop(provider);
    }

    IOReturn enableController() override { return kIOReturnSuccess; }
    bool isConsoleDevice() override { return fHeadIndex == 0; }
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
        if (mode == fCurModeId && depth == fCurDepth && fHwModeApplied) return kIOReturnSuccess;
        if (mode == 1 && depth == 0 && !fHwModeApplied) {
            fHwModeApplied = true;
            return kIOReturnSuccess; /* already live on UEFI GOP mode 1 (8-bit) */
        }
        if (!fModesetEnabled || !fDdm) {
            return (mode == fCurModeId && depth == fCurDepth) ? kIOReturnSuccess : kIOReturnUnsupportedMode;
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
        const uint8_t bpc = (depth == 1) ? 10u : 8u;
        int rc = ls_ddm_set_mode(fDdm, fPortIdx, &m, fBar0Off, newPitch, bpc);
        if (rc != 0) {
            if (fStateLock) IOLockLock(fStateLock);
            updateDoubleBufferGeometry(fWidth, fHeight, fRowBytes);
            fVblPaused = false;
            if (fStateLock) IOLockUnlock(fStateLock);
            LSFB_LOG("head %u (DP_%c): setDisplayMode(%u=%ux%u@%uHz %ubpc) FAILED rc=%d",
                     fHeadIndex, 'A' + (int)fPortIdx, (unsigned)mode,
                     m.hdisplay, m.vdisplay, m.vrefresh, (unsigned)bpc, rc);
            return kIOReturnError;
        }

        if (fStateLock) IOLockLock(fStateLock);
        updateDoubleBufferGeometry(m.hdisplay, m.vdisplay, newPitch);
        fCurModeId = mode;
        fCurDepth  = depth;
        fHwModeApplied = true;
        fModeSwitchedByDdm = true;
        applyVsyncOnFlip(gLsGopVsyncFlip != 0);
        reapplyCachedGamma();
        updateTimingLocked(m);
        fVblPaused = false;
        uint32_t hz = m.vrefresh ? m.vrefresh : 60u;
        if (fStateLock) IOLockUnlock(fStateLock);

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
        if (!fGammaEnabled || !fGammaCached || !fDdm || !fConnected || !fPoweredOn) return;
        ls_ddm_set_gamma(fDdm, fPortIdx, fGammaR, fGammaG, fGammaB, 1);
    }

    static uint16_t sampleGamma10(const void *ch, UInt32 count, UInt32 width, uint32_t outIdx) {
        uint32_t num = outIdx * (count - 1u);
        uint32_t idx = num / 255u;
        uint32_t rem = num % 255u;
        uint32_t v0 = 0, v1 = 0;
        if (width == 16u) {
            const uint16_t *p = (const uint16_t *)ch;
            v0 = p[idx];
            v1 = (idx + 1u < count) ? p[idx + 1u] : v0;
            uint32_t v16 = (uint32_t)((int32_t)v0 + ((int32_t)(v1 - v0) * (int32_t)rem) / 255);
            return (uint16_t)(v16 >> 6);
        } else {
            const uint8_t *p = (const uint8_t *)ch;
            v0 = p[idx];
            v1 = (idx + 1u < count) ? p[idx + 1u] : v0;
            uint32_t v8 = (uint32_t)((int32_t)v0 + ((int32_t)(v1 - v0) * (int32_t)rem) / 255);
            return (uint16_t)(((v8 & 0xFFu) << 2) | ((v8 & 0xC0u) >> 6));
        }
    }

    IOReturn applyGammaTable(UInt32 channelCount, UInt32 dataCount, UInt32 dataWidth, const void *data) {
        if (!data || dataCount < 2u || dataCount > 4096u) return kIOReturnBadArgument;
        if (channelCount != 1u && channelCount != 3u) return kIOReturnUnsupported;
        if (dataWidth != 8u && dataWidth != 16u) return kIOReturnUnsupported;

        size_t elemBytes = (dataWidth == 16u) ? 2u : 1u;
        const uint8_t *base = (const uint8_t *)data;
        const void *chR = base;
        const void *chG = (channelCount == 3u) ? (base + (size_t)dataCount * elemBytes) : chR;
        const void *chB = (channelCount == 3u) ? (base + (size_t)dataCount * elemBytes * 2u) : chR;

        for (uint32_t i = 0; i < 256u; i++) {
            fGammaR[i] = sampleGamma10(chR, dataCount, dataWidth, i);
            fGammaG[i] = sampleGamma10(chG, dataCount, dataWidth, i);
            fGammaB[i] = sampleGamma10(chB, dataCount, dataWidth, i);
        }
        fGammaCached = true;

        if (fGammaEnabled && fDdm && fConnected && fPoweredOn) {
            ls_ddm_set_gamma(fDdm, fPortIdx, fGammaR, fGammaG, fGammaB, 1);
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
        if (gLsGopHwCursor == 0 || fHwCursorBootOff || !fCurReady || !fCursorLock ||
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
        const uint32_t nextIdx = fCurBufIdx ^ 1u;
        uint32_t *dst = fCurKva[nextIdx];
        if (!dst) {
            IOFree(staging, (vm_size_t)kCurBufBytes);
            hwCursorDisableSafe(true);
            OSAddAtomic64(1, &gCntHwCursorFallbacks);
            return kIOReturnUnsupported;
        }

        for (uint32_t y = 0; y < h; y++) {
            uint32_t *dstRow = dst + (size_t)y * hwW;
            const UInt32 *srcRow = staging + (size_t)y * w;
            memcpy(dstRow, srcRow, (size_t)w * sizeof(uint32_t));
            if (hwW > w) {
                bzero(dstRow + w, (size_t)(hwW - w) * sizeof(uint32_t));
            }
        }
        __asm__ __volatile__("sfence" ::: "memory");
        IOFree(staging, (vm_size_t)kCurBufBytes);

        IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorLock);
        fCurBufIdx    = nextIdx;
        fCurW         = hwW;
        fCurH         = h;
        fCurHaveImage = true;
        hwCursorProgramLocked();
        IOSimpleLockUnlockEnableInterrupt(fCursorLock, st);

        OSAddAtomic64(1, &gCntHwCursorImgs);
        return kIOReturnSuccess;
    }

    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override {
        if (gLsGopHwCursor == 0 || fHwCursorBootOff || !fCurReady || !fCursorLock) {
            if (fCurHwEnabled) hwCursorDisableSafe(false);
            return kIOReturnUnsupported;
        }

        IOInterruptState st = IOSimpleLockLockDisableInterrupt(fCursorLock);
        fCurX       = x;
        fCurY       = y;
        fCurVisible = visible;
        hwCursorProgramLocked();
        IOSimpleLockUnlockEnableInterrupt(fCursorLock, st);

        OSAddAtomic64(1, &gCntHwCursorMoves);
        return kIOReturnSuccess;
    }

    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }

    IOReturn setPowerState(unsigned long ordinal, IOService *) override {
        if (ordinal) {
            applyPowerState(true);
            handleEvent(kIOFBNotifyDidPowerOn);
        } else {
            handleEvent(kIOFBNotifyWillPowerOff);
            applyPowerState(false);
        }
        return kIOPMAckImplied;
    }

    IOReturn setAttribute(IOSelect attr, uintptr_t val) override {
        if (attr == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
        if (attr == kIOPowerAttribute) {
            if (val) {
                applyPowerState(true);
                IOReturn r = IOFramebuffer::setAttribute(attr, val);
                handleEvent(kIOFBNotifyDidPowerOn);
                return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
            }
            handleEvent(kIOFBNotifyWillPowerOff);
            applyPowerState(false);
            IOReturn r = IOFramebuffer::setAttribute(attr, val);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attr, val);
    }

    IOReturn getAttribute(IOSelect attr, uintptr_t *val) override {
        if (attr == kIOWindowServerActiveAttribute) { if (val) *val = 1; return kIOReturnSuccess; }
        if (attr == kIOHardwareCursorAttribute) {
            if (val) *val = (gLsGopHwCursor != 0 && !fHwCursorBootOff && fCurReady) ? 1 : 0;
            return kIOReturnSuccess;
        }
        return IOFramebuffer::getAttribute(attr, val);
    }

    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t val) override {
        if (attr == kConnectionPower) {
            applyPowerState(val != 0);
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
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            if (val) *val = 2;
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
                r->scanout_30bit = (fCurDepth == 1) ? 1u : 0u;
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
