/*
 * LsVkAccel - macOS 15 IOGraphicsAccelerator2 for Lisuan 7G100 (4c54:5006).
 *
 * Supports BOTH:
 *   - Stage 2: App-only Headless Metal 3 (NVMTLDriver -> libvulkan_lisuan.dylib -> LsDRM.kext).
 *              WindowServer stays safely on EFI GOP.
 *   - Stage 3: Full WindowServer Metal 3 desktop via LsVkDisplayPipe -> LsGopFB WC dirty-pixel copy,
 *              armed ONLY on runtime `sudo sysctl -w debug.lsaccelfb=1` (reboot always recovers).
 *
 * Uses NullMoth Systems' reconstructed macOS 15 IOAcceleratorFamily2 headers (`iofam/`, `re/`),
 * pixel conversion (`nv_iop_pixel.h`), and dirty-pixel copy (`nm_hybrid.h`), following NullMoth's
 * NMXAccel/NVAccel pattern (`kexts/NVRM/accel/nvrm-accel.cpp`):
 *   Copyright (c) 2026 NullMoth Systems.
 *   SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 *
 * Safety contract:
 *   - Stage 2 headless mode is enabled by default; immediate kill switch `-lsacceloff` or `lsaccel=0`.
 *   - Stage 3 display pipe is strictly gated behind runtime `sudo sysctl -w debug.lsaccelfb=1` + `LsGopFB`.
 *   - Uses `LsVk*` OSMetaClass names to avoid any collision with legacy `LsGpu.kext`.
 *   - Writes ZERO hardware MMIO registers.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <libkern/version.h>
#include <mach/kmod.h>
#include <sys/sysctl.h>

#include "IOAccelerator.h"
#include "IOGraphicsAccelerator2.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelLegacyDisplayMachine.h"
#include "IOAccelLegacyDisplayPipe.h"
#include "IOAccelLegacySurface.h"
#include "IOAccelTask.h"
#include "IOAccelMemoryMap.h"
#include "IOAccelResource2.h"
#include "IOAccelSysMemory.h"
#include "IOAccelVidMemory.h"
#include "IOAccelGLContext2.h"
#include "IOAccel2DContext2.h"
#include "IOAccelCLContext2.h"
#include "IOAccelVideoContext2.h"
#include "IOAccelSubmitter2.h"
#include "nvres_fields.h"
#include "nv_iop_pixel.h"
#include "nm_hybrid.h"
#include "AppleGraphicsDeviceControl_re.h"
#include "nvrm-agdc-k5.h"
#include "../ls-drm/ls_drm_blit_abi.h"
#include "ls_lograte.h"
#include "ls_surfgpu.h"
#include "ls_copypageoff.h"

extern "C" {   /* kern/clock.h clashes with iofam/ headers; declare required KPIs directly */
void     clock_interval_to_deadline(uint32_t interval, uint32_t scale_factor, uint64_t *result);
uint64_t mach_absolute_time(void);
void     proc_selfname(char *buf, int size);
}

static SInt64 gCntLogDropped = 0;
static int    gLsAccelVerbose = 0;

static bool lsAccelVerbose(void) {
    static int inited = 0;
    if (!inited) {
        if (PE_parse_boot_argn("-lsverbose", nullptr, 0) ||
            PE_parse_boot_argn("-lsaccelverbose", nullptr, 0)) {
            gLsAccelVerbose = 1;
        }
        inited = 1;
    }
    return gLsAccelVerbose != 0;
}

static bool lsAccelLogGate(uint32_t *dropped) {
    static struct LsLogRate gLogRate = {0, 0, 0};
    if (lsAccelVerbose()) { *dropped = 0; return true; }
    uint64_t abstime = 0, ns = 0;
    clock_get_uptime(&abstime);
    absolutetime_to_nanoseconds(abstime, &ns);
    if (lsLogRateAllow(&gLogRate, ns / 1000000ULL, 200u, dropped)) return true;
    OSAddAtomic64(1, &gCntLogDropped);
    return false;
}

#define LSACCEL_ERR(fmt, ...) do { \
    uint32_t _ls_dr = 0; \
    if (lsAccelLogGate(&_ls_dr)) { \
        if (_ls_dr) IOLog("LsVkAccel: %u log lines dropped by rate cap (-lsverbose/-lsaccelverbose lifts it)\n", _ls_dr); \
        IOLog("LsVkAccel: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

#define LSACCEL_LOG(fmt, ...) do { \
    if (lsAccelVerbose()) { \
        IOLog("LsVkAccel: " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

static constexpr uint16_t kLisuanVendor   = 0x4c54u;
static constexpr uint16_t kLisuan7G100Min = 0x5000u;
static constexpr uint16_t kLisuan7G100Max = 0x500eu;
static inline bool isLisuan7G100DeviceId(uint16_t did) {
    return did >= kLisuan7G100Min && did <= kLisuan7G100Max;
}

/* Shared scanout query & hardware flip ABI with LsGopFB.kext */
#define LS_GOPFB_FN_SCANOUT   "LsGopFBScanout"
#define LS_GOPFB_FN_FLIP      "LsGopFBFlip"
#define LS_GOPFB_FN_WAIT_FLIP "LsGopFBWaitFlip"
#define LS_GOPFB_ABI_VERSION  1u
#define LS_GOPFB_ABI_VERSION2 2u
#define LS_GOPFB_ABI_VERSION3 3u
#define LS_GOPFB_ABI_VERSION4 4u
struct LsGopScanoutInfo {
    uint32_t version;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    void    *kva;
    uint64_t phys;
    uint64_t bytes;
    /* version >= 2 (Stage 4B-1 double-buffered hardware page flip) */
    void    *kva_back;
    uint64_t front_off;
    uint64_t back_off;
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
    /* version >= 4 (10-bit X2R10G10B10 scanout indicator from LsGopFB 1.2.6+) */
    uint32_t scanout_30bit;
};

static inline uint32_t ls_bgra_to_x2r10g10b10(uint32_t v) {
    uint32_t r = nv_iop_c8_to_c10((v >> 16) & 0xffu);
    uint32_t g = nv_iop_c8_to_c10((v >>  8) & 0xffu);
    uint32_t b = nv_iop_c8_to_c10( v        & 0xffu);
    return 0xC0000000u | (r << 20) | (g << 10) | b;
}

static void ls_convert_row_x2r10g10b10(volatile uint32_t *dp, const volatile uint32_t *sp,
                                       uint32_t px, uint32_t srcFmt) {
    if (srcFmt == NV_IOP_FMT_L10R) {
        /* Exact bit-for-bit match: l10r == DISP_FB_FMT_X2R10G10B10 (R[29:20] G[19:10] B[9:0]) */
        for (uint32_t i = 0; i < px; i++) dp[i] = sp[i];
    } else if (srcFmt == NV_IOP_FMT_BGRA) {
        for (uint32_t i = 0; i < px; i++) dp[i] = ls_bgra_to_x2r10g10b10(sp[i]);
    } else if (srcFmt == NV_IOP_FMT_RGHA) {
        const volatile uint16_t *h = (const volatile uint16_t *)sp;
        for (uint32_t i = 0; i < px; i++) {
            uint32_t r = nv_iop_half_to_unorm10(h[4 * i]);
            uint32_t g = nv_iop_half_to_unorm10(h[4 * i + 1]);
            uint32_t b = nv_iop_half_to_unorm10(h[4 * i + 2]);
            dp[i] = 0xC0000000u | (r << 20) | (g << 10) | b;
        }
    }
}

static IOReturn queryFbScanout(IOService *fb, LsGopScanoutInfo *out, const OSSymbol *cachedSym = nullptr) {
    if (!fb || !out) return kIOReturnNotReady;
    const OSSymbol *sym = cachedSym ? cachedSym : OSSymbol::withCStringNoCopy(LS_GOPFB_FN_SCANOUT);
    if (!sym) return kIOReturnNoMemory;
    bzero(out, sizeof *out);
    out->version = LS_GOPFB_ABI_VERSION4;
    IOReturn r = fb->callPlatformFunction(sym, false, out, nullptr, nullptr, nullptr);
    if (r == kIOReturnBadArgument) {
        bzero(out, sizeof *out);
        out->version = LS_GOPFB_ABI_VERSION3;
        r = fb->callPlatformFunction(sym, false, out, nullptr, nullptr, nullptr);
    }
    if (r == kIOReturnBadArgument) {
        bzero(out, sizeof *out);
        out->version = LS_GOPFB_ABI_VERSION2;
        r = fb->callPlatformFunction(sym, false, out, nullptr, nullptr, nullptr);
    }
    if (r == kIOReturnBadArgument) {
        bzero(out, sizeof *out);
        out->version = LS_GOPFB_ABI_VERSION;
        r = fb->callPlatformFunction(sym, false, out, nullptr, nullptr, nullptr);
    }
    if (!cachedSym) sym->release();
    return r;
}

static void fillTimingFromScanout(const LsGopScanoutInfo &q, uint32_t t[NVK5_TIMING_WORDS]) {
    bzero(t, sizeof(uint32_t) * NVK5_TIMING_WORDS);
    t[NVK5_T_TAG]  = NVK5_TIMING_TAG;
    t[NVK5_T_HVIS] = q.width;
    t[NVK5_T_VVIS] = q.height;
    if (q.version >= LS_GOPFB_ABI_VERSION3 && q.htotal > q.width && q.vtotal > q.height && q.pclk_khz) {
        t[NVK5_T_HSS]         = q.hsync_start;
        t[NVK5_T_HSE]         = q.hsync_end;
        t[NVK5_T_HTOT]        = q.htotal;
        t[NVK5_T_VSS]         = q.vsync_start;
        t[NVK5_T_VSE]         = q.vsync_end;
        t[NVK5_T_VTOT]        = q.vtotal;
        t[NVK5_T_PCLK]        = q.pclk_khz * 1000u;
        t[NVK5_T_REFRESH_MHZ] = (q.refresh_hz ? q.refresh_hz : 60u) * 1000u;
        t[NVK5_T_HSYNCPOS]    = q.hsync_pos ? 1u : 0u;
        t[NVK5_T_VSYNCPOS]    = q.vsync_pos ? 1u : 0u;
    } else {
        t[NVK5_T_HSS]         = q.width + 48u;
        t[NVK5_T_HSE]         = q.width + 80u;
        t[NVK5_T_HTOT]        = q.width + 160u;
        t[NVK5_T_VSS]         = q.height + 3u;
        t[NVK5_T_VSE]         = q.height + 8u;
        t[NVK5_T_VTOT]        = q.height + 41u;
        t[NVK5_T_PCLK]        = (q.width == 2560u && q.height == 1440u)
                                ? 241500000u
                                : (q.width + 160u) * (q.height + 41u) * 60u;
        t[NVK5_T_REFRESH_MHZ] = 60000u;
        t[NVK5_T_HSYNCPOS]    = 1u;
        t[NVK5_T_VSYNCPOS]    = 0u;
    }
}

/* Minimal IOSurface & DisplayPipeTransaction2 kernel ABI (macOS 15, matches nvrm-accel.cpp:1391-1405) */
class IOSurface {
public:
    IOMemoryDescriptor *getMemoryDescriptor() const;
    unsigned long long  getWidth() const;
    unsigned long long  getHeight() const;
    unsigned long long  getBytesPerRow() const;
    unsigned int        getPixelFormat() const;
    unsigned int        getSurfaceID() const;
    unsigned int        getLockSeed() const;
};
class IOAccelDisplayPipeTransaction2 {
public:
    IOSurface *getPlaneIOSurface(unsigned int, unsigned int) const;
    OSObject  *getPlaneResource(unsigned int, unsigned int) const;
};

class LsVkAccel;
static LsVkAccel *gLsAccel = nullptr;
static int      gLsAccelHeadless = 1;
static int      gLsAccelFb       = 0;
static int      gLsAccelFlip     = 1;
static int      gLsAccelHwBlit   = 1;
static int      gLsAccelCopyPageoff = 1;
static SInt64   gCntFramesOk     = 0;
static SInt64   gCntFramesFail   = 0;
static SInt64   gCntWordsWritten = 0;
static SInt64   gCntWordsSkipped = 0;
static SInt64   gCntFlips        = 0;
static SInt64   gCntHwBlits      = 0;
static SInt64   gCntSurfDirty    = 0;
static SInt64   gCntSurfDirtyRef = 0;
static SInt64   gCntPageoffOk    = 0;
static SInt64   gCntPageoffFail  = 0;
static SInt64   gCntCopyPageoffOk   = 0;
static SInt64   gCntCopyPageoffSkip = 0;
static SInt64   gCntCopyPageoffLockMiss = 0;
static SInt64   gCntCopyPageoffNotFound = 0;
static SInt64   gCntSurfPins     = 0;
static SInt64   gCntSurfUnpins   = 0;
static int      gLsAccelOrphanUnpin        = 0; /* 1.1.22 RW bitmask debug.lsaccel_orphan_unpin (0=OFF; 1=dealloc, 2=pageoff, 4=setPurgeable; -lsnoorphanunpin locks 0) */
static int      gLsAccelOrphanUnpinBootOff = 0;
static SInt64   gCntVmDeallocs             = 0;
static SInt64   gCntOrphanUnpinOk          = 0;
static SInt64   gCntOrphanUnpinBusy        = 0;
static SInt64   gCntPageoffUnpinOk         = 0;
static SInt64   gCntPageoffUnpinBusy       = 0;
static SInt64   gCntPurgeUnpinOk           = 0;
static SInt64   gCntPurgeUnpinBusy         = 0;
static int      gLsAccelGpuUtil  = 0;
static int      gLsAccelProcSubmitters = 0;
static IOService *volatile gLsSurfRoot = nullptr;

/*
 * P1-3 (1.1.15): WindowServer frame-completion tracking off ws_main_thread.
 * Matches NullMoth nvrm-accel.cpp:1757-1843 (nvSurfMark / nvSurfWaitReady / nvSurfGpuEscape).
 * WindowServer marks each IOSurface it renders as pending at commit (GPU_MARK | 1) and ready
 * when the GPU finishes (GPU_MARK | 0). commitAndWaitUntilSubmitted returns via waitUntilScheduled,
 * while LsVkDisplayPipe::performTransaction and LsVkResource::pageoff wait here under dedicated
 * gSurfPendLock (never acquiring IOAccel family lock or LsDRM gLock) with a 100 ms safety bound.
 */
static int                 gSurfGpuOn       = 1;
static SInt64              gCntSurfMarks    = 0;
static SInt64              gCntSurfWaits    = 0;
static SInt64              gCntSurfTimeouts = 0;
static int                 gSurfWaitMaxUs   = 0;
static constexpr uint32_t  kSurfGpuWaitMs   = 100u;
static LsSurfPendingTable  gSurfPend        = {};
static IOLock             *gSurfPendLock    = nullptr;

static IOLock *lsSurfLock() {
    if (!gSurfPendLock) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gSurfPendLock)) {
            IOLockFree(l);
        }
    }
    return gSurfPendLock;
}

/*
 * 1.1.18 Zero-lsFamLock dirty-surface tracker for CPU-fallback display pageoff.
 * Protected by dedicated leaf IOSimpleLock gCopyDirtyLock (<20 ns hold, never sleeps,
 * never nests any other lock). Eliminates the AB-BA lock inversion between
 * IOAccelDisplayPipeUserClient2::transactionEnd (lsFamLock -> fWorkLoop) and
 * LsVkDisplayPipe::performTransaction (fWorkLoop -> lsFamLock).
 */
static LsCopyDirtyTable    gCopyDirty       = {};
static IOSimpleLock       *gCopyDirtyLock   = nullptr;

static IOSimpleLock *lsCopyDirtyLock() {
    if (!gCopyDirtyLock) {
        IOSimpleLock *l = IOSimpleLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, (void *volatile *)&gCopyDirtyLock)) {
            IOSimpleLockFree(l);
        }
    }
    return gCopyDirtyLock;
}

static void lsCopyDirtyMarkLocked(uint32_t sid, uint32_t seed) {
    IOSimpleLock *l = lsCopyDirtyLock();
    if (!l || !sid) return;
    IOSimpleLockLock(l);
    (void)lsCopyDirtyMark(&gCopyDirty, sid, seed);
    IOSimpleLockUnlock(l);
}

static enum LsCopyPageoffAction lsCopyDirtyCheckLocked(uint32_t sid, uint32_t curSeed, uint32_t *outGen) {
    if (outGen) *outGen = 0u;
    IOSimpleLock *l = gCopyDirtyLock;
    if (!l || !sid) return LS_CP_ALREADY_READY;
    IOSimpleLockLock(l);
    const enum LsCopyPageoffAction act = lsCopyDirtyCheck(&gCopyDirty, sid, curSeed, outGen);
    IOSimpleLockUnlock(l);
    return act;
}

static void lsCopyDirtyClearIfGenLocked(uint32_t sid, uint32_t genBefore) {
    IOSimpleLock *l = gCopyDirtyLock;
    if (!l || !sid || !genBefore) return;
    IOSimpleLockLock(l);
    (void)lsCopyDirtyClearIfGen(&gCopyDirty, sid, genBefore);
    IOSimpleLockUnlock(l);
}

static void lsCopyDirtyClearLocked(uint32_t sid) {
    IOSimpleLock *l = gCopyDirtyLock;
    if (!l || !sid) return;
    IOSimpleLockLock(l);
    (void)lsCopyDirtyClear(&gCopyDirty, sid);
    IOSimpleLockUnlock(l);
}

static void lsCopyDirtyClearAllLocked() {
    IOSimpleLock *l = gCopyDirtyLock;
    if (!l) return;
    IOSimpleLockLock(l);
    lsCopyDirtyClearAll(&gCopyDirty);
    IOSimpleLockUnlock(l);
}

static void lsSurfMark(uint32_t id, bool pending) {
    IOLock *l = lsSurfLock();
    if (!l || !id) return;
    IOLockLock(l);
    int wake = lsSurfPendMark(&gSurfPend, id, pending ? 1 : 0);
    if (wake) {
        IOLockWakeup(l, &gSurfPend, false);
    }
    IOLockUnlock(l);
    OSAddAtomic64(1, &gCntSurfMarks);
}

static bool lsSurfWaitReady(uint32_t id) {
    IOLock *l = gSurfPendLock;
    if (!l || !id || !gSurfGpuOn) return true;
    uint64_t start = mach_absolute_time(), deadline = 0;
    clock_interval_to_deadline(kSurfGpuWaitMs, kMillisecondScale, &deadline);
    bool waited = false, ready = true;
    IOLockLock(l);
    for (;;) {
        if (!gSurfGpuOn) break;
        uint32_t i = lsSurfPendFind(&gSurfPend, id);
        if (i >= LS_SURF_PEND_CAP) break;
        if (mach_absolute_time() >= deadline) {
            gSurfPend.slots[i].id = 0u;
            ready = false;
            break;
        }
        waited = true;
        IOLockSleepDeadline(l, &gSurfPend, deadline, THREAD_UNINT);
    }
    IOLockUnlock(l);
    if (waited) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
        int us = (int)(ns / 1000ULL);
        if (us > gSurfWaitMaxUs) gSurfWaitMaxUs = us;
        OSAddAtomic64(1, ready ? &gCntSurfWaits : &gCntSurfTimeouts);
    }
    return ready;
}

/* macOS 15.7.9 KDK verified IOSurface / IOAcceleratorFamily2 symbols (matches nvrm-accel.cpp:1991-2033) */
extern "C" {
void *_ZN13IOSurfaceRoot13lookupSurfaceEjP4task(void *root, unsigned int id, task_t task);
void *_ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej(void *accel, void *surface, unsigned int plane);
void  _ZN16IOAccelVidMemory4wireEv(void *vidmem);
void  _ZN20IOSurfaceDeviceCache10setCurrentEv(void *cache);
void  _ZN22IOGraphicsAccelerator29lock_busyEv(void *accel);
void  _ZN22IOGraphicsAccelerator211unlock_busyEv(void *accel);
}

static inline void lsSetDictU32(OSDictionary *d, const char *key, uint32_t val) {
    if (OSNumber *n = OSNumber::withNumber((unsigned long long)val, 32)) {
        d->setObject(key, n);
        n->release();
    }
}
static inline void lsSetDictU64(OSDictionary *d, const char *key, uint64_t val) {
    if (OSNumber *n = OSNumber::withNumber((unsigned long long)val, 64)) {
        d->setObject(key, n);
        n->release();
    }
}

static int lsaccelfb_sysctl SYSCTL_HANDLER_ARGS;
static int lssurfgpu_sysctl SYSCTL_HANDLER_ARGS;
static int lsorphanunpin_sysctl SYSCTL_HANDLER_ARGS;

SYSCTL_INT(_debug, OID_AUTO, lsaccel_headless, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelHeadless, 0, "1 = Headless Metal 3 for apps only (Stage 2)");
SYSCTL_PROC(_debug, OID_AUTO, lsaccelfb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAccelFb, 0, lsaccelfb_sysctl, "I", "1 = Arm LsGopFB WindowServer display pipe (Stage 3)");
SYSCTL_INT(_debug, OID_AUTO, lsaccelflip, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelFlip, 0, "1 = Enable Stage 4B-1 double-buffered hardware Page Flip");
SYSCTL_INT(_debug, OID_AUTO, lsaccel_hwblit, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelHwBlit, 0, "1 = Enable Stage 5 7G100 hardware DMA raw_blit presentation");
SYSCTL_INT(_debug, OID_AUTO, lsaccel_copy_pageoff, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelCopyPageoff, 0, "1 = Page off dirty shared VRAM to SysMem before CPU display fallback (-lscopypageoffoff)");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_frames_ok, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntFramesOk, "Stage 3 LsVkDisplayPipe frames presented to LsGopFB");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_words_skipped, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntWordsSkipped, "Stage 3 unchanged 32-bit pixels skipped by dirty copy");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_flips, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntFlips, "Stage 4B-1 hardware Page Flips completed");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_hwblits, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntHwBlits, "Stage 5 7G100 hardware DMA Blit frames presented");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surf_dirty, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfDirty, "Cross-process IOSurface shared VRAM dirty marks accepted");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surf_dirty_refused, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfDirtyRef, "Cross-process IOSurface shared VRAM dirty marks refused");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_pageoff_ok, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntPageoffOk, "Cross-process IOSurface VRAM->SysMem hardware pageoffs succeeded");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_pageoff_fail, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntPageoffFail, "Cross-process IOSurface VRAM->SysMem hardware pageoffs failed");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_copy_pageoff_ok, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntCopyPageoffOk, "CPU display-fallback frames whose dirty shared VRAM was paged off to SysMem");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_copy_pageoff_skip, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntCopyPageoffSkip, "CPU display-fallback frames held back while waiting for shared-VRAM pageoff");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_copy_pageoff_lock_miss, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntCopyPageoffLockMiss, "CPU display-fallback frames that timed out acquiring lsFamLock");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_copy_pageoff_notfound, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntCopyPageoffNotFound, "CPU display-fallback frames whose surface had no LsDRM shared-VRAM entry (proceeded directly)");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surf_pins, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfPins, "Cross-process IOSurface kernel-pinned VRAM registrations");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surf_unpins, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfUnpins, "Cross-process IOSurface kernel-pinned VRAM unpins (free + orphan reclaim)");
SYSCTL_PROC(_debug, OID_AUTO, lsaccel_orphan_unpin, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gLsAccelOrphanUnpin, 0, lsorphanunpin_sysctl, "I", "Orphan shared IOSurface VRAM reclaim bitmask (0=OFF default, 1=deallocPhysical, 2=pageoff, 4=setPurgeable(Volatile), 7=all; -lsnoorphanunpin locks 0)");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_vm_deallocs, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntVmDeallocs, "Non-scanout shared-IOSurface LsVkVidMemory::deallocPhysical callbacks observed");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_orphan_unpin_ok, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntOrphanUnpinOk, "Orphan shared IOSurface VRAM reclaims succeeded on deallocPhysical");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_orphan_unpin_busy, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntOrphanUnpinBusy, "Orphan shared IOSurface VRAM reclaims safely skipped on deallocPhysical");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_pageoff_unpin_ok, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntPageoffUnpinOk, "Orphan shared IOSurface VRAM reclaims succeeded after LsVkResource::pageoff");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_pageoff_unpin_busy, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntPageoffUnpinBusy, "Orphan shared IOSurface VRAM reclaims skipped after pageoff (active BO/fence/watermark)");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_purge_unpin_ok, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntPurgeUnpinOk, "Orphan shared IOSurface VRAM reclaims succeeded on setPurgeable(Volatile)->Empty");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_purge_unpin_busy, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntPurgeUnpinBusy, "Orphan shared IOSurface VRAM reclaims skipped on setPurgeable(Volatile) (active BO/fence/watermark)");
SYSCTL_INT(_debug, OID_AUTO, lsaccel_gpu_util, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelGpuUtil, 0, "Real-time 7G100 GPU utilization percent (0-100)");
SYSCTL_INT(_debug, OID_AUTO, lsaccel_proc_submitters, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelProcSubmitters, 0, "Active per-PID IOAccelSubmitter2 nodes for Activity Monitor");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_log_dropped, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntLogDropped, "Kernel error log lines dropped by LsAccel 200/s rate cap (-lsverbose/-lsaccelverbose lifts it)");
SYSCTL_INT(_debug, OID_AUTO, lsaccel_verbose, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gLsAccelVerbose, 0, "LsAccel verbose kernel logging (0=errors only default, 1=full; -lsverbose/-lsaccelverbose sets 1 at boot)");
SYSCTL_PROC(_debug, OID_AUTO, lsaccel_surface_gpu_on, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gSurfGpuOn, 0, lssurfgpu_sysctl, "I", "1 = WindowServer swaps/pageoffs wait for GPU completion here (0 = WS waits in plugin; -lssurfgpuoff)");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surface_gpu_marks, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfMarks, "WindowServer GPU pending/ready surface marks accepted");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surface_gpu_waits, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfWaits, "Swaps/pageoffs that waited in LsAccel for GPU composite completion");
SYSCTL_QUAD(_debug, OID_AUTO, lsaccel_surface_gpu_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
            &gCntSurfTimeouts, "Swaps/pageoffs whose GPU composite did not complete within 100 ms");
SYSCTL_INT(_debug, OID_AUTO, lsaccel_surface_gpu_wait_max_us, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN,
           &gSurfWaitMaxUs, 0, "Longest LsAccel surface GPU completion wait (us)");

extern "C" kern_return_t _start(kmod_info_t *, void *);
extern "C" kern_return_t _stop(kmod_info_t *, void *);
extern "C" { KMOD_EXPLICIT_DECL(com.lisuan.LsAccel, "1.1.23", _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

/* ---- Minimal concrete IOAcceleratorFamily2 helper subclasses ---- */

class LsVkEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(LsVkEventMachine)
public:
    void writeStamp(int, vendevtCommandRec *, unsigned int) APPLE_KEXT_OVERRIDE {}
    void prepareBarrier(vendevtBarrierRec *) APPLE_KEXT_OVERRIDE {}
    void completeBarrier(vendevtBarrierRec *) APPLE_KEXT_OVERRIDE {}
    void writeBarrierElement(vendevtBarrierRec *, int, unsigned int) APPLE_KEXT_OVERRIDE {}
    bool checkGPUProgress() APPLE_KEXT_OVERRIDE { return true; }
    bool checkChannelProgress(int) APPLE_KEXT_OVERRIDE { return true; }
    void *eventTimeout(int) APPLE_KEXT_OVERRIDE { return nullptr; }
};
OSDefineMetaClassAndStructors(LsVkEventMachine, IOAccelEventMachineFast2)

class LsVkDisplayMachine : public IOAccelLegacyDisplayMachine {
    OSDeclareDefaultStructors(LsVkDisplayMachine)
public:
    bool displayModeWillChange() APPLE_KEXT_OVERRIDE { return true; }
    bool displayModeDidChange() APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(LsVkDisplayMachine, IOAccelLegacyDisplayMachine)

class LsVkTask : public IOAccelTask {
    OSDeclareDefaultStructors(LsVkTask)
    uint64_t fNextVa = 0x1000000000ULL;
public:
    unsigned long long allocate(const IOAccelMemoryMap *map) APPLE_KEXT_OVERRIDE {
        uint64_t len = map ? ((IOAccelMemoryMap *)map)->getLength() : 4096ULL;
        if (len < 4096ULL) len = 4096ULL;
        len = (len + 65535ULL) & ~65535ULL;
        uint64_t va = fNextVa;
        fNextVa += len;
        return va;
    }
    void deallocate(const IOAccelMemoryMap *, unsigned long long) APPLE_KEXT_OVERRIDE {}
};
OSDefineMetaClassAndStructors(LsVkTask, IOAccelTask)

class LsVkMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(LsVkMemoryMap)
public:
    bool commitIntoGPUPageTable() APPLE_KEXT_OVERRIDE { return true; }
    void releaseFromGPUPageTable() APPLE_KEXT_OVERRIDE {}
    bool updateGPUPageTable() APPLE_KEXT_OVERRIDE { return true; }
};
OSDefineMetaClassAndStructors(LsVkMemoryMap, IOAccelMemoryMap)

class LsVkResource : public IOAccelResource2 {
    OSDeclareDefaultStructors(LsVkResource)
public:
    void rebuildPagingBuffer() APPLE_KEXT_OVERRIDE {}
    uint64_t getLevelOffset(unsigned char a0, unsigned char a1, int *a2) APPLE_KEXT_OVERRIDE {
        const unsigned char *r = (const unsigned char *)this;
        if (a2) {
            unsigned long long pitch = nvResPitch(r);
            unsigned base = r[kNvResBaseLevel];
            *a2 = (int)(pitch >> ((a1 >= base) ? (unsigned)(a1 - base) : 0u));
        }
        return (unsigned long long)a0 * nvResFaceSize(r);
    }
    uint64_t getBackingLevelOffset(unsigned char a0, unsigned char a1, int *a2) APPLE_KEXT_OVERRIDE {
        const unsigned char *r = (const unsigned char *)this;
        if (a2) {
            unsigned long long pitch = nvResBackingPitch(r);
            unsigned base = r[kNvResBaseLevel];
            *a2 = (int)(pitch >> ((a1 >= base) ? (unsigned)(a1 - base) : 0u));
        }
        return (unsigned long long)a0 * nvResFaceSize(r);
    }
    uint64_t calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *a0, unsigned long long *a1) APPLE_KEXT_OVERRIDE {
        const unsigned char *r = (const unsigned char *)this;
        unsigned long long sz = nvResFaceSize(r);
        if (a0) *a0 = sz;
        if (a1) *a1 = 1;
        return sz;
    }
    IODeviceMemory *fApDesc = nullptr;
    uint32_t        fSharedSurfId = 0;
    bool addToAperture() APPLE_KEXT_OVERRIDE;
    void removeFromAperture() APPLE_KEXT_OVERRIDE {}
    void *getApertureMemoryDescriptor(unsigned long long *a0) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    void pageoff(IOAccelEvent *, bool, bool *out, unsigned long long) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(LsVkResource, IOAccelResource2)

class LsVkSysMemory : public IOAccelSysMemory {
    OSDeclareDefaultStructors(LsVkSysMemory)
};
OSDefineMetaClassAndStructors(LsVkSysMemory, IOAccelSysMemory)

static constexpr unsigned kNvVidMemPhysOff = 0xc8u; /* IOAccelVidMemory physical address field on macOS 15 (nvrm-accel.cpp:41) */

class LsVkVidMemory : public IOAccelVidMemory {
    OSDeclareDefaultStructors(LsVkVidMemory)
public:
    uint64_t fPhys    = 0;
    uint64_t fBytes   = 0;
    bool     fScanout = false;
    bool     fWired   = false;
    bool     fPurgedBySetPurgeable = false;
    uint32_t fSharedSurfId = 0;

    bool allocPhysical() APPLE_KEXT_OVERRIDE {
        fPurgedBySetPurgeable = false;
        if (fScanout && fPhys && fBytes) {
            *(volatile uint64_t *)((uint8_t *)this + kNvVidMemPhysOff) = fPhys;
            fWired = true;
            return true;
        }
        /* Non-scanout IOSurface resources (IOAccelVidMemory::wire 0x5621a):
         * NVMTLDriver renders via LsDRM into IOSurface system memory or shared VRAM,
         * and LsVkResource::pageoff() / LsVkDisplayPipe::performTransaction() read via LsDRM.
         * Returning true lets IOAccelResource2::prepare() and wire() succeed. */
        const uint64_t want = *(const volatile uint64_t *)((const uint8_t *)this + 0x40);
        static SInt32 sNonScanLogs = 0;
        if (OSIncrementAtomic(&sNonScanLogs) < 6) {
            LSACCEL_LOG("LsVkVidMemory::allocPhysical(non-scanout %p): want=%llu B -> %d",
                        this, (unsigned long long)want, want > 0 ? 1 : 0);
        }
        if (want > 0) {
            fWired = true;
            return true;
        }
        return false;
    }
    void setPurgeable(unsigned int state, unsigned int *oldState) APPLE_KEXT_OVERRIDE;
    void deallocPhysical() APPLE_KEXT_OVERRIDE;
    uint64_t getPhysicalSegment(unsigned long long off, unsigned long long *a1) APPLE_KEXT_OVERRIDE {
        if (!fScanout || !fPhys || off >= fBytes) {
            if (a1) *a1 = 0;
            return 0;
        }
        if (a1) *a1 = fBytes - off;
        return fPhys + off;
    }
};
OSDefineMetaClassAndStructors(LsVkVidMemory, IOAccelVidMemory)

static inline LsVkVidMemory *lsvk_res_vidmem(IOAccelResource2 *r) {
    if (!r) return nullptr;
    OSObject *o = *(OSObject **)((uint8_t *)r + kNvResVidMem);
    return OSDynamicCast(LsVkVidMemory, o);
}

bool LsVkResource::addToAperture() {
    LsVkVidMemory *m = lsvk_res_vidmem(this);
    static SInt32 sApLogs = 0;
    const bool ok = (m && m->fPhys && m->fBytes);
    if (OSIncrementAtomic(&sApLogs) < 6) {
        LSACCEL_LOG("LsVkResource::addToAperture -> %d (vidmem=%p phys=0x%llx bytes=%llu)",
                    ok ? 1 : 0, m, m ? (unsigned long long)m->fPhys : 0ULL, m ? (unsigned long long)m->fBytes : 0ULL);
    }
    return ok;
}

void *LsVkResource::getApertureMemoryDescriptor(unsigned long long *a0) {
    if (a0) *a0 = 0;
    if (fApDesc) return fApDesc;
    LsVkVidMemory *m = lsvk_res_vidmem(this);
    if (!m || !m->fPhys || !m->fBytes) return nullptr;
    fApDesc = IODeviceMemory::withRange((IOPhysicalAddress)m->fPhys, (IOPhysicalLength)m->fBytes);
    static SInt32 sMdLogs = 0;
    if (OSIncrementAtomic(&sMdLogs) < 6) {
        LSACCEL_LOG("LsVkResource::getApertureMemoryDescriptor -> %p (phys=0x%llx bytes=%llu)",
                    fApDesc, (unsigned long long)m->fPhys, (unsigned long long)m->fBytes);
    }
    return fApDesc;
}

class LsVkSurface : public IOAccelLegacySurface {
    OSDeclareDefaultStructors(LsVkSurface)
public:
    void setSyncCommand(unsigned int *, unsigned int &, unsigned int &, _AMDSurfaceSwapSyncOptions const &) const APPLE_KEXT_OVERRIDE {}
    void _pure335() APPLE_KEXT_OVERRIDE {}
    bool copyFromBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *, IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) APPLE_KEXT_OVERRIDE { return false; }
    bool copyToBuffer(int, int, int, int, unsigned int, unsigned int, IOAccelEvent *, IOAccelResource2 *, IOAccelSysMemory *, unsigned int, unsigned long long, unsigned int) APPLE_KEXT_OVERRIDE { return false; }
    void submitSwapCopy(IOAccelEvent *, IOAccelResource2 *a1, IOAccelResource2 *a2) APPLE_KEXT_OVERRIDE {
        static SInt32 sSwapLogs = 0;
        if (OSIncrementAtomic(&sSwapLogs) < 6) {
            LSACCEL_LOG("LsVkSurface::submitSwapCopy(a1=%p, a2=%p)", a1, a2);
        }
    }
    void shapeSurface(unsigned int a0, unsigned short w, unsigned short h) APPLE_KEXT_OVERRIDE {
        static SInt32 sShapeLogs = 0;
        if (OSIncrementAtomic(&sShapeLogs) < 6) {
            LSACCEL_LOG("LsVkSurface::shapeSurface(mode=0x%x, %ux%u)", a0, (unsigned)w, (unsigned)h);
        }
    }
    uint32_t getDirtyBufferBitsFromPrivateModeBits(unsigned long long) APPLE_KEXT_OVERRIDE { return 0; }
};
OSDefineMetaClassAndStructors(LsVkSurface, IOAccelLegacySurface)

class LsVkGLContext : public IOAccelGLContext2 {
    OSDeclareDefaultStructors(LsVkGLContext)
public:
    void _pure362() APPLE_KEXT_OVERRIDE {}
    void _pure363() APPLE_KEXT_OVERRIDE {}
    void _pure364() APPLE_KEXT_OVERRIDE {}
    void _pure367() APPLE_KEXT_OVERRIDE {}
};
OSDefineMetaClassAndStructors(LsVkGLContext, IOAccelGLContext2)

class LsVk2DContext : public IOAccel2DContext2 {
    OSDeclareDefaultStructors(LsVk2DContext)
public:
    void _pure362() APPLE_KEXT_OVERRIDE {}
    void _pure363() APPLE_KEXT_OVERRIDE {}
};
OSDefineMetaClassAndStructors(LsVk2DContext, IOAccel2DContext2)

class LsVkCLContext : public IOAccelCLContext2 {
    OSDeclareDefaultStructors(LsVkCLContext)
};
OSDefineMetaClassAndStructors(LsVkCLContext, IOAccelCLContext2)

class LsVkVideoContext : public IOAccelVideoContext2 {
    OSDeclareDefaultStructors(LsVkVideoContext)
};
OSDefineMetaClassAndStructors(LsVkVideoContext, IOAccelVideoContext2)

/*
 * Lightweight kernel-owned IOAccelSubmitter2 child publishing per-PID GPU time for
 * macOS 15 Activity Monitor (SafeEjectGPU apps_under_service 0x7ffa0a556859..0x7ffa0a556b2a
 * + KDK 15.7.9 IOAccelSubmitter2::start 0x18820 / stop 0x188b8).
 * Never registers with IOAccelChannel2 / IOAccelFenceMachine / graphics workloop.
 */
class LsVkProcSubmitter : public IOAccelSubmitter2 {
    OSDeclareDefaultStructors(LsVkProcSubmitter)
    OSNumber *fAccumNum = nullptr;
    OSNumber *fLastNum  = nullptr;
    int32_t   fPid      = 0;
    bool      fStarted  = false;
public:
    void *getOwningTask() const APPLE_KEXT_OVERRIDE { return nullptr; }
    void *getGPUTask() const APPLE_KEXT_OVERRIDE { return nullptr; }
    void  getOwningTaskPid() const APPLE_KEXT_OVERRIDE {}
    void  affectedByHardwareReset(bool, unsigned int) APPLE_KEXT_OVERRIDE {}
    void  retireCommandBuffer(IOAccelEventFence *) APPLE_KEXT_OVERRIDE {}
    bool  shouldHardwareCommandNooped() APPLE_KEXT_OVERRIDE { return false; }
    void  setSubmissionError(unsigned int) APPLE_KEXT_OVERRIDE {}
    bool  isOpportunisticWorkload() const APPLE_KEXT_OVERRIDE { return false; }

    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!IOAccelSubmitter2::start(provider)) return false;
        fStarted = true;
        if (OSObject *o = copyProperty("accumulatedGPUTime")) {
            fAccumNum = OSDynamicCast(OSNumber, o);
            if (!fAccumNum) o->release();
        }
        if (OSObject *o = copyProperty("lastSubmittedTime")) {
            fLastNum = OSDynamicCast(OSNumber, o);
            if (!fLastNum) o->release();
        }
        return true;
    }

    void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!fStarted) return;
        fStarted = false;
        OSSafeReleaseNULL(fAccumNum);
        OSSafeReleaseNULL(fLastNum);
        IOAccelSubmitter2::stop(provider);
    }

    void setCreatorInfo(int32_t pid, const char *procName) {
        fPid = pid;
        char buf[96];
        snprintf(buf, sizeof(buf), "pid %d, %s", (int)pid,
                 (procName && procName[0]) ? procName : "unknown");
        setProperty("IOUserClientCreator", buf);
    }

    void updateStats(uint64_t accumulatedNs, uint64_t lastSubmitAbs) {
        if (fAccumNum) fAccumNum->setValue(accumulatedNs);
        else setProperty("accumulatedGPUTime", accumulatedNs, 64);
        if (fLastNum) fLastNum->setValue(lastSubmitAbs);
        else setProperty("lastSubmittedTime", lastSubmitAbs, 64);
    }

    int32_t trackedPid() const { return fPid; }
};
OSDefineMetaClassAndStructors(LsVkProcSubmitter, IOAccelSubmitter2)

/* ---- Stage 3 Display Pipe: WC dirty-pixel copy from IOSurface into LsGopFB ---- */

class LsVkDisplayPipe : public IOAccelLegacyDisplayPipe {
    OSDeclareDefaultStructors(LsVkDisplayPipe)
    enum { kSurfSlots = 4 };
    struct SurfCache { uint32_t id; IOMemoryDescriptor *md; IOMemoryMap *map; };
    SurfCache           fSlots[kSurfSlots] = {};
    uint32_t            fNextSlot = 0;
    struct nmh_shadow   fShadow[2] = {};
    uint32_t           *fShadowBuf[2] = {};
    size_t              fShadowBytes[2] = {};
    uint32_t            fBackIdx = 1; /* Buffer A (0) is live at boot; first flip draws into B (1) */
    uint32_t            fCopyHeld = 0; /* Consecutive CPU-fallback frames held back for shared-VRAM pageoff */
    bool                fFirstLogged = false;

    void dropSurfaces() {
        for (unsigned i = 0; i < kSurfSlots; i++) {
            if (fSlots[i].map) { fSlots[i].map->release(); fSlots[i].map = nullptr; }
            if (fSlots[i].md)  { fSlots[i].md->complete(); fSlots[i].md->release(); fSlots[i].md = nullptr; }
            fSlots[i].id = 0;
        }
    }

    const void *mapSurface(uint32_t id, IOMemoryDescriptor *md, uint64_t need) {
        for (unsigned i = 0; i < kSurfSlots; i++) {
            if (fSlots[i].md == md && fSlots[i].id == id && fSlots[i].map)
                return (fSlots[i].map->getLength() >= need) ? (const void *)fSlots[i].map->getVirtualAddress() : nullptr;
        }
        if (md->getLength() < need) return nullptr;
        SurfCache &e = fSlots[fNextSlot++ % kSurfSlots];
        if (e.map) { e.map->release(); e.map = nullptr; }
        if (e.md)  { e.md->complete(); e.md->release(); e.md = nullptr; }
        e.id = 0;
        if (md->prepare() != kIOReturnSuccess) return nullptr;
        IOMemoryMap *m = md->map(kIOMapReadOnly);
        if (!m) { md->complete(); return nullptr; }
        md->retain(); e.md = md; e.map = m; e.id = id;
        return (const void *)m->getVirtualAddress();
    }

    struct nmh_shadow *ensureShadow(uint32_t idx, uint32_t w, uint32_t h) {
        idx &= 1u;
        size_t need = (size_t)w * (size_t)h * sizeof(uint32_t);
        if (fShadowBuf[idx] && fShadow[idx].w == w && fShadow[idx].h == h) return &fShadow[idx];
        if (fShadowBuf[idx]) { IOFree(fShadowBuf[idx], fShadowBytes[idx]); fShadowBuf[idx] = nullptr; fShadowBytes[idx] = 0; }
        fShadowBuf[idx] = (uint32_t *)IOMalloc(need);
        if (!fShadowBuf[idx]) return nullptr;
        bzero(fShadowBuf[idx], need);
        fShadowBytes[idx] = need;
        fShadow[idx].buf = fShadowBuf[idx]; fShadow[idx].w = w; fShadow[idx].h = h; fShadow[idx].valid = 0;
        return &fShadow[idx];
    }

public:
    LsVkAccel *fAccel = nullptr;

    void free() APPLE_KEXT_OVERRIDE {
        dropSurfaces();
        for (int i = 0; i < 2; i++) {
            if (fShadowBuf[i]) { IOFree(fShadowBuf[i], fShadowBytes[i]); fShadowBuf[i] = nullptr; fShadowBytes[i] = 0; }
        }
        IOAccelLegacyDisplayPipe::free();
    }

    IOAccelMemory *initFramebufferResource(unsigned int index, IOAccelResource2 *res) APPLE_KEXT_OVERRIDE;
    IOReturn validateTransaction(IOAccelDisplayPipeTransaction2 *txn) APPLE_KEXT_OVERRIDE {
        static SInt32 sValLogs = 0;
        if (OSIncrementAtomic(&sValLogs) < 4) {
            LSACCEL_LOG("LsVkDisplayPipe::validateTransaction(txn=%p) -> OK", txn);
        }
        return kIOReturnSuccess;
    }
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *) APPLE_KEXT_OVERRIDE {
        return gLsAccelFb != 0;
    }
    IOReturn performTransaction(IOAccelDisplayPipeTransaction2 *txn) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(LsVkDisplayPipe, IOAccelLegacyDisplayPipe)

/* ---- Stage 3D AGDC service (matches NullMoth kexts/NVRMAGDC/nvrm-agdc.cpp) ---- */

#pragma pack(push, 1)
struct LsAgdcVendorInfo {
    uint32_t version;
    char     vendor[0x20];
    uint32_t vendorID;
    uint32_t vendorClass;
};
struct LsAgdcGpuCapability {
    uint64_t   portMask;
    uint64_t   portFeatureA;
    uint64_t   portFeatureB;
    uint64_t   portFeatureC;
    uint32_t   countA, countB, countC, countD;
    uint32_t   maxFramebuffers;
    IOService *pciDevice;
    IOService *framebuffer[20];
};
#pragma pack(pop)
static_assert(sizeof(LsAgdcVendorInfo) == 0x2c, "AGDCVendorInfo_t must be 0x2c bytes");
static_assert(sizeof(LsAgdcGpuCapability) == 0xdc, "AGDCGPUCapability_t must be 0xdc bytes");

static constexpr unsigned kLsMaxFB = 4u; /* All 4 DP ports (DP_A..DP_D / PLNS_A..PLNS_D) */

class LsVkAgdcControl : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(LsVkAgdcControl)
public:
    IOService *fPci = nullptr;
    IOService *fFBs[kLsMaxFB] = {};
    uint32_t   fFBCount = 0;
    uint32_t   fTiming[NVK5_TIMING_WORDS] = {};
    bool       fHasTiming = false;
    SInt64     f0x980Count = 0;
    SInt32     fK5Logs = 0;
    SInt32     fRefusedLogs = 0;

    using AppleGraphicsDeviceControl::vendor_doDeviceAttribute;
    IOReturn vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize,
                                      unsigned long *out, unsigned long *outSize,
                                      IOExternalMethodArguments *args) APPLE_KEXT_OVERRIDE {
        if (cmd == 1) {
            if (!out || !outSize || *outSize != sizeof(LsAgdcVendorInfo)) return kIOReturnBadArgument;
            auto *v = (LsAgdcVendorInfo *)out;
            bzero(v, sizeof *v);
            v->version = 0x30000u;
            strlcpy(v->vendor, "Lisuan", sizeof v->vendor);
            v->vendorID = kLisuanVendor;
            v->vendorClass = 2u;
            return kIOReturnSuccess;
        }
        if (cmd == 0x980) {
            if (!out || !outSize || *outSize != sizeof(LsAgdcGpuCapability)) return kIOReturnBadArgument;
            auto *c = (LsAgdcGpuCapability *)out;
            bzero(c, sizeof *c);
            uint32_t n = 0;
            for (uint32_t i = 0; i < kLsMaxFB; i++) {
                if (fFBs[i]) c->framebuffer[n++] = fFBs[i];
            }
            if (n == 0) n = 1u;
            c->portMask        = ((1ULL << n) - 1ULL) << 1;
            c->countA = c->countB = c->countC = c->countD = n;
            c->maxFramebuffers = n;
            c->pciDevice       = fPci;
            SInt64 cnt = OSAddAtomic64(1, &f0x980Count);
            if (cnt == 0) LSACCEL_LOG("LsVkAgdcControl: answered 0x980 (pci=%p fbCount=%u fb0=%p fb1=%p fb2=%p fb3=%p)",
                                      fPci, n, fFBs[0], fFBs[1], fFBs[2], fFBs[3]);
            return kIOReturnSuccess;
        }
        if (cmd == NVK5_CMD_LINKCONFIG || cmd == NVK5_CMD_FBCAPEX) {
            uint32_t liveT[kLsMaxFB][NVK5_TIMING_WORDS];
            struct nvk5_head heads[kLsMaxFB];
            uint32_t nh = 0;
            for (uint32_t i = 0; i < kLsMaxFB; i++) {
                if (!fFBs[i]) continue;
                LsGopScanoutInfo q {};
                if (queryFbScanout(fFBs[i], &q) == kIOReturnSuccess && q.width && q.height) {
                    fillTimingFromScanout(q, liveT[nh]);
                    heads[nh].t = liveT[nh];
                    heads[nh].tBytes = sizeof(liveT[nh]);
                } else if (fHasTiming) {
                    heads[nh].t = fTiming;
                    heads[nh].tBytes = sizeof(fTiming);
                } else {
                    heads[nh].t = nullptr;
                    heads[nh].tBytes = 0;
                }
                nh++;
            }
            if (nh == 0 && fHasTiming) { heads[0].t = fTiming; heads[0].tBytes = sizeof(fTiming); nh = 1; }
            if (nh > 0) {
                int why = 0;
                int32_t idx = -1;
                int r = nvk5_answer_heads(cmd, in, inSize, out, outSize ? *outSize : 0, heads, nh, &why, &idx);
                if (r == NVK5_R_LINK || r == NVK5_R_CAPS) {
                    if (OSIncrementAtomic(&fK5Logs) < 20) {
                        uint32_t hw = (idx >= 0 && (uint32_t)idx < nh && heads[idx].t) ? heads[idx].t[NVK5_T_HVIS] : 0;
                        uint32_t hh = (idx >= 0 && (uint32_t)idx < nh && heads[idx].t) ? heads[idx].t[NVK5_T_VVIS] : 0;
                        LSACCEL_LOG("LsVkAgdcControl: answered K5 cmd=0x%x head=%d/%u %ux%u (%s)",
                                    cmd, (int)idx, nh, hw, hh, r == NVK5_R_LINK ? "LINKCONFIG" : "PLANESCALER");
                    }
                    return kIOReturnSuccess;
                }
                if (r != NVK5_R_UNSUPPORTED) {
                    if (OSIncrementAtomic(&fRefusedLogs) < 20) {
                        LSACCEL_LOG("LsVkAgdcControl: K5 cmd=0x%x head=%d/%u refused (r=%d why=0x%x in=%lu out=%lu)",
                                    cmd, (int)idx, nh, r, why, inSize, outSize ? *outSize : 0UL);
                    }
                    return (r == NVK5_R_BADARG) ? kIOReturnBadArgument : kIOReturnNotFound;
                }
            }
        }
        if (OSIncrementAtomic(&fRefusedLogs) < 20) {
            LSACCEL_LOG("LsVkAgdcControl: unsupported cmd=0x%x (in=%lu out=%lu)",
                        cmd, inSize, outSize ? *outSize : 0UL);
        }
        return kIOReturnUnsupported;
    }
};
OSDefineMetaClassAndStructors(LsVkAgdcControl, AppleGraphicsDeviceControl)

/* ---- Main IOGraphicsAccelerator2 subclass ---- */

class LsVkAccel : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(LsVkAccel)

    IOBufferMemoryDescriptor *fStamps = nullptr;
    IORangeAllocator         *fRanges[32] = {};
    LsVkDisplayMachine       *fDM = nullptr;
    IOPCIDevice              *fPCI = nullptr;
    IOService                *fFBs[kLsMaxFB] = {};
    IOService                *fDRM = nullptr;
    LsVkAgdcControl          *fAgdc = nullptr;
    IONotifier               *fFBNote = nullptr;
    IONotifier               *fDRMNote = nullptr;
    IOLock                   *fLock = nullptr;
    uint32_t                  fFBRegisteredMask = 0;
    bool                      fSysctlInstalled = false;
    bool                      fDisplayPipeBootOff = false;

    /* Pre-cached platform-function OSSymbols (avoids ~750 pool lookup+retain/release ops/s at 120Hz+60Hz) */
    const OSSymbol           *fSymScanout   = nullptr;
    const OSSymbol           *fSymWaitFlip  = nullptr;
    const OSSymbol           *fSymFlip      = nullptr;
    const OSSymbol           *fSymBlit      = nullptr;
    const OSSymbol           *fSymPageoff   = nullptr;
    const OSSymbol           *fSymUnpin     = nullptr;
    const OSSymbol           *fSymTelemetry = nullptr;
    const OSSymbol           *fSymProcUsage = nullptr;
    const OSSymbol           *fSymNewClient = nullptr;

    void initCachedSymbols() {
        if (!fSymScanout)   fSymScanout   = OSSymbol::withCStringNoCopy(LS_GOPFB_FN_SCANOUT);
        if (!fSymWaitFlip)  fSymWaitFlip  = OSSymbol::withCStringNoCopy(LS_GOPFB_FN_WAIT_FLIP);
        if (!fSymFlip)      fSymFlip      = OSSymbol::withCStringNoCopy(LS_GOPFB_FN_FLIP);
        if (!fSymBlit)      fSymBlit      = OSSymbol::withCStringNoCopy(LS_DRM_BLIT_FN_NAME);
        if (!fSymPageoff)   fSymPageoff   = OSSymbol::withCStringNoCopy(LS_DRM_PAGEOFF_FN_NAME);
        if (!fSymUnpin)     fSymUnpin     = OSSymbol::withCStringNoCopy(LS_DRM_UNPIN_FN_NAME);
        if (!fSymTelemetry) fSymTelemetry = OSSymbol::withCStringNoCopy(LS_DRM_GET_TELEMETRY_FN);
        if (!fSymProcUsage) fSymProcUsage = OSSymbol::withCStringNoCopy(LS_DRM_GET_PROC_USAGE_FN);
        if (!fSymNewClient) fSymNewClient = OSSymbol::withCStringNoCopy(LS_DRM_NEW_ACCEL_CLIENT_FN);
    }

    void releaseCachedSymbols() {
        OSSafeReleaseNULL(fSymScanout);
        OSSafeReleaseNULL(fSymWaitFlip);
        OSSafeReleaseNULL(fSymFlip);
        OSSafeReleaseNULL(fSymBlit);
        OSSafeReleaseNULL(fSymPageoff);
        OSSafeReleaseNULL(fSymUnpin);
        OSSafeReleaseNULL(fSymTelemetry);
        OSSafeReleaseNULL(fSymProcUsage);
        OSSafeReleaseNULL(fSymNewClient);
    }

    /* Dedicated telemetry workloop (mirrors nvrm-accel.cpp:1003-1131; never touches graphics WL) */
    static constexpr uint32_t kUtilRingN         = 25u; /* 25 x 40 ms = 1.0 s window (4% steps) */
    static constexpr uint32_t kUtilIntervalMs    = 40u; /* 25 Hz Ring0 busy sampling */
    static constexpr uint32_t kUtilPublishStride = 6u;  /* ~240 ms PerformanceStatistics refresh */
    IOWorkLoop               *fUtilWL            = nullptr;
    IOTimerEventSource       *fUtilTimer         = nullptr;
    uint8_t                   fBusyRing[kUtilRingN] = {};
    uint32_t                  fBusyIdx           = 0;
    uint32_t                  fBusyCount         = 0;
    uint32_t                  fUtilTicks         = 0;
    uint64_t                  fLastSubmits       = 0;
    uint32_t                  fLastDecJobs       = 0;
    uint32_t                  fLastEncJobs       = 0;
    bool                      fHavePrevJobs      = false;
    bool                      fSubmitsRecent     = false;
    bool                      fUtilValid         = false;
    bool                      fUtilLogged        = false;
    uint32_t                  fGpuUtilPct        = 0;
    uint32_t                  fMemUtilPct        = 0;
    uint32_t                  fDecUtilPct        = 0;
    uint32_t                  fEncUtilPct        = 0;
    uint32_t                  fTempC             = 0;
    uint32_t                  fFanRpm            = 0;
    uint64_t                  fVramUsed          = 0;
    uint64_t                  fVramTotal         = 0;
    uint64_t                  fDetectedVramBytes = 12ULL << 30;

    /* Per-process IOAccelSubmitter2 table for Activity Monitor (owned solely by fUtilWL) */
    struct ProcStatSlot {
        int32_t            pid;
        uint64_t           lastGpuNs;
        uint64_t           lastSubmitAbs;
        LsVkProcSubmitter *sub;
    };
    ProcStatSlot              fProcSlots[LS_DRM_MAX_PROC_USAGE] = {};
    LsDRMProcUsageEntry       fProcSnap[LS_DRM_MAX_PROC_USAGE]  = {};
    bool                      fProcStatsEnabled  = true;
    bool                      fProcStatsLogged   = false;

    void destroyProcSubmitter(LsVkProcSubmitter *&sub) {
        if (!sub) return;
        sub->terminate(kIOServiceRequired | kIOServiceSynchronous);
        if (sub->getProvider() == this) {
            sub->stop(this);
            sub->detach(this);
        }
        sub->release();
        sub = nullptr;
    }

    void teardownAllProcSubmitters() {
        for (uint32_t i = 0; i < LS_DRM_MAX_PROC_USAGE; i++) {
            if (fProcSlots[i].sub) destroyProcSubmitter(fProcSlots[i].sub);
            fProcSlots[i].pid           = 0;
            fProcSlots[i].lastGpuNs     = 0;
            fProcSlots[i].lastSubmitAbs = 0;
        }
        gLsAccelProcSubmitters = 0;
    }

    void syncProcStats(IOService *drm) {
        if (!fProcStatsEnabled || !drm || drm->isInactive()) return;
        const OSSymbol *sym = fSymProcUsage ? fSymProcUsage : OSSymbol::withCStringNoCopy(LS_DRM_GET_PROC_USAGE_FN);
        if (!sym) return;
        LsDRMProcUsageReq req {};
        req.abi_version = LS_DRM_PROC_USAGE_ABI_VER;
        req.max_entries = LS_DRM_MAX_PROC_USAGE;
        req.entries     = fProcSnap;
        IOReturn r = drm->callPlatformFunction(sym, false, &req, nullptr, nullptr, nullptr);
        if (sym != fSymProcUsage) sym->release();
        if (r != kIOReturnSuccess) return;

        const uint32_t n = (req.count <= LS_DRM_MAX_PROC_USAGE) ? req.count : LS_DRM_MAX_PROC_USAGE;
        bool matched[LS_DRM_MAX_PROC_USAGE];
        bzero(matched, sizeof(matched));

        /* Pass 1: update live slots and retire exited PIDs */
        for (uint32_t i = 0; i < LS_DRM_MAX_PROC_USAGE; i++) {
            if (!fProcSlots[i].sub) continue;
            uint32_t hit = n;
            for (uint32_t k = 0; k < n; k++) {
                if (!matched[k] && fProcSnap[k].pid == fProcSlots[i].pid) {
                    hit = k;
                    break;
                }
            }
            if (hit >= n) {
                destroyProcSubmitter(fProcSlots[i].sub);
                fProcSlots[i].pid           = 0;
                fProcSlots[i].lastGpuNs     = 0;
                fProcSlots[i].lastSubmitAbs = 0;
                continue;
            }
            matched[hit] = true;
            uint64_t gns = fProcSnap[hit].accumulated_gpu_ns;
            uint64_t lts = fProcSnap[hit].last_submit_abs;
            if (gns < fProcSlots[i].lastGpuNs)     gns = fProcSlots[i].lastGpuNs;
            if (lts < fProcSlots[i].lastSubmitAbs) lts = fProcSlots[i].lastSubmitAbs;
            if (gns != fProcSlots[i].lastGpuNs || lts != fProcSlots[i].lastSubmitAbs) {
                fProcSlots[i].sub->updateStats(gns, lts);
                fProcSlots[i].lastGpuNs     = gns;
                fProcSlots[i].lastSubmitAbs = lts;
            }
        }

        /* Pass 2: spawn IOAccelSubmitter2 child for newly active PIDs */
        for (uint32_t k = 0; k < n; k++) {
            if (matched[k] || fProcSnap[k].pid <= 0) continue;
            if (fProcSnap[k].accumulated_gpu_ns == 0ULL && fProcSnap[k].last_submit_abs == 0ULL) continue;
            uint32_t freeIdx = LS_DRM_MAX_PROC_USAGE;
            for (uint32_t i = 0; i < LS_DRM_MAX_PROC_USAGE; i++) {
                if (!fProcSlots[i].sub) { freeIdx = i; break; }
            }
            if (freeIdx >= LS_DRM_MAX_PROC_USAGE) break;
            LsVkProcSubmitter *sub = OSTypeAlloc(LsVkProcSubmitter);
            if (!sub) break;
            if (!sub->init(nullptr)) { sub->release(); continue; }
            sub->setCreatorInfo(fProcSnap[k].pid, fProcSnap[k].proc_name);
            if (!sub->attach(this)) { sub->release(); continue; }
            if (!sub->start(this)) { sub->detach(this); sub->release(); continue; }
            sub->updateStats(fProcSnap[k].accumulated_gpu_ns, fProcSnap[k].last_submit_abs);
            fProcSlots[freeIdx].pid           = fProcSnap[k].pid;
            fProcSlots[freeIdx].lastGpuNs     = fProcSnap[k].accumulated_gpu_ns;
            fProcSlots[freeIdx].lastSubmitAbs = fProcSnap[k].last_submit_abs;
            fProcSlots[freeIdx].sub           = sub;
        }

        int active = 0;
        for (uint32_t i = 0; i < LS_DRM_MAX_PROC_USAGE; i++) {
            if (fProcSlots[i].sub) active++;
        }
        gLsAccelProcSubmitters = active;
        if (!fProcStatsLogged && active > 0) {
            fProcStatsLogged = true;
            LSACCEL_LOG("per-process GPU stats online (active IOAccelSubmitter2 nodes=%d)", active);
        }
    }

    static void utilTimerFired(OSObject *owner, IOTimerEventSource *sender) {
        auto *me = (LsVkAccel *)owner;
        if (!me) return;
        me->sampleTelemetry();
        if (sender) sender->setTimeoutMS(kUtilIntervalMs);
    }

    void startTelemetry() {
        if (fUtilWL) return;
        fUtilWL = IOWorkLoop::workLoop();
        fUtilTimer = IOTimerEventSource::timerEventSource(
            kIOTimerEventSourceOptionsPriorityWorkLoop, this, &LsVkAccel::utilTimerFired);
        if (!fUtilWL || !fUtilTimer || fUtilWL->addEventSource(fUtilTimer) != kIOReturnSuccess) {
            LSACCEL_ERR("telemetry: failed to create dedicated workloop/timer");
            stopTelemetry();
            return;
        }
        fUtilTimer->setTimeoutMS(250u);
    }

    void stopTelemetry() {
        if (fUtilTimer) {
            fUtilTimer->cancelTimeout();
            if (fUtilWL && fUtilTimer->getWorkLoop()) fUtilWL->removeEventSource(fUtilTimer);
            fUtilTimer->cancelTimeout();
            fUtilTimer->release();
            fUtilTimer = nullptr;
        }
        if (fUtilWL) { fUtilWL->release(); fUtilWL = nullptr; }
        teardownAllProcSubmitters();
        fUtilValid = false;
        gLsAccelGpuUtil = 0;
    }

    void publishPerformanceStatistics() {
        /* Read-copy-modify-write: IOGraphicsAccelerator2 replaces PerformanceStatistics wholesale
         * every 0.25-2 s, so copy current dictionary and merge our live GPU keys. */
        OSObject *property = copyProperty("PerformanceStatistics");
        OSDictionary *cur = OSDynamicCast(OSDictionary, property);
        OSDictionary *d = cur ? OSDynamicCast(OSDictionary, cur->copyCollection()) : nullptr;
        if (property) property->release();
        if (!d) { d = OSDictionary::withCapacity(12); if (!d) return; }

        static const char *const kUtilKeys[5] = {
            "Device Utilization %",
            "GPU Core Utilization %",
            "GPU Memory Utilization %",
            "GPU Video Engine Utilization %",
            "GPU Video Decode Utilization %",
        };
        const uint32_t utilVals[5] = {
            fGpuUtilPct,
            fGpuUtilPct,
            fMemUtilPct,
            fEncUtilPct,
            fDecUtilPct,
        };
        for (unsigned i = 0; i < 5u; i++) {
            if (fUtilValid) lsSetDictU32(d, kUtilKeys[i], utilVals[i]);
            else d->removeObject(kUtilKeys[i]);
        }
        if (fUtilValid && fVramTotal > 0ULL) {
            const uint64_t used = (fVramUsed <= fVramTotal) ? fVramUsed : fVramTotal;
            lsSetDictU64(d, "vramUsedBytes", used);
            lsSetDictU64(d, "vramFreeBytes", fVramTotal - used);
        } else {
            d->removeObject("vramUsedBytes");
            d->removeObject("vramFreeBytes");
        }
        if (fUtilValid && fTempC > 0u) lsSetDictU32(d, "Temperature(C)", fTempC);
        else d->removeObject("Temperature(C)");
        if (fUtilValid && fFanRpm > 0u) lsSetDictU32(d, "Fan Speed(RPM)", fFanRpm);
        else d->removeObject("Fan Speed(RPM)");

        setProperty("PerformanceStatistics", d);
        d->release();
    }

    void sampleTelemetry() {
        IOService *drm = nullptr;
        if (fLock) IOLockLock(fLock);
        drm = fDRM;
        if (drm) drm->retain();
        if (fLock) IOLockUnlock(fLock);

        if (!drm) {
            IOService *found = locateDRM();
            if (found) {
                if (fLock) IOLockLock(fLock);
                drm = fDRM;
                if (drm) drm->retain();
                if (fLock) IOLockUnlock(fLock);
            }
        }

        fUtilTicks++;
        bool ok = false;
        LsDRMTelemetry tel {};
        if (drm && !drm->isInactive()) {
            const OSSymbol *sym = fSymTelemetry ? fSymTelemetry : OSSymbol::withCStringNoCopy(LS_DRM_GET_TELEMETRY_FN);
            if (sym) {
                tel.abi_version = LS_DRM_TELEMETRY_ABI_VERSION;
                IOReturn r = drm->callPlatformFunction(sym, false, &tel, nullptr, nullptr, nullptr);
                if (sym != fSymTelemetry) sym->release();
                if (r == kIOReturnSuccess && (tel.valid_mask & LS_DRM_TEL_VALID_POOL)) {
                    ok = true;
                }
            }
        }
        if (ok && (fUtilTicks == 1u || (fUtilTicks % kUtilPublishStride) == 0u)) {
            syncProcStats(drm);
        }
        if (drm) drm->release();

        if (!ok) {
            fUtilValid = false;
            gLsAccelGpuUtil = 0;
            if ((fUtilTicks % kUtilPublishStride) == 0u) publishPerformanceStatistics();
            return;
        }

        fBusyRing[fBusyIdx] = tel.ring_busy ? 1u : 0u;
        fBusyIdx = (fBusyIdx + 1u) % kUtilRingN;
        if (fBusyCount < kUtilRingN) fBusyCount++;
        uint32_t busySum = 0;
        for (uint32_t i = 0; i < fBusyCount; i++) busySum += fBusyRing[i];
        uint32_t busyPct = (busySum * 100u + fBusyCount / 2u) / fBusyCount;

        if (!fHavePrevJobs) {
            fLastSubmits  = tel.submits;
            fLastDecJobs  = tel.vpu_dec_jobs;
            fLastEncJobs  = tel.vpu_enc_jobs;
            fHavePrevJobs = true;
            fSubmitsRecent = false;
        } else {
            if (tel.submits > fLastSubmits) fSubmitsRecent = true;
            if ((fUtilTicks % kUtilRingN) == 0u) {
                const uint64_t subDelta = (tel.submits >= fLastSubmits) ? (tel.submits - fLastSubmits) : 0ULL;
                const uint32_t decDelta = (tel.vpu_dec_jobs >= fLastDecJobs) ? (tel.vpu_dec_jobs - fLastDecJobs) : 0u;
                const uint32_t encDelta = (tel.vpu_enc_jobs >= fLastEncJobs) ? (tel.vpu_enc_jobs - fLastEncJobs) : 0u;
                fLastSubmits   = tel.submits;
                fLastDecJobs   = tel.vpu_dec_jobs;
                fLastEncJobs   = tel.vpu_enc_jobs;
                fSubmitsRecent = (subDelta > 0ULL);

                uint32_t dp = (decDelta * 100u) / 60u;
                if (decDelta > 0u && dp == 0u) dp = 1u;
                if (dp > 100u) dp = 100u;
                fDecUtilPct = dp;

                uint32_t ep = (encDelta * 100u) / 60u;
                if (encDelta > 0u && ep == 0u) ep = 1u;
                if (ep > 100u) ep = 100u;
                fEncUtilPct = ep;
            }
        }
        if (busyPct == 0u && fSubmitsRecent) busyPct = 1u;
        if (busyPct > 100u) busyPct = 100u;

        fGpuUtilPct     = busyPct;
        gLsAccelGpuUtil = (int)busyPct;
        fVramUsed       = tel.vram_used_bytes;
        fVramTotal      = tel.vram_total_bytes;
        if (fVramTotal > 0ULL) {
            uint64_t mp = (fVramUsed * 100ULL) / fVramTotal;
            fMemUtilPct = (mp > 100ULL) ? 100u : (uint32_t)mp;
        } else {
            fMemUtilPct = 0u;
        }
        fTempC  = (tel.valid_mask & LS_DRM_TEL_VALID_TEMP) ? tel.temp_c  : 0u;
        fFanRpm = (tel.valid_mask & LS_DRM_TEL_VALID_FAN)  ? tel.fan_rpm : 0u;
        fUtilValid = true;

        if (!fUtilLogged) {
            fUtilLogged = true;
            LSACCEL_LOG("telemetry online: gpu=%u%% vram=%llu/%llu MiB temp=%uC fan=%uRPM",
                        fGpuUtilPct,
                        (unsigned long long)(fVramUsed >> 20),
                        (unsigned long long)(fVramTotal >> 20),
                        fTempC, fFanRpm);
        }

        if (fUtilTicks == 1u || (fUtilTicks % kUtilPublishStride) == 0u) {
            publishPerformanceStatistics();
        }
    }

    OSObject *makeGPUTask() {
        for (unsigned i = 0; i < 32; i++) {
            if (!fRanges[i]) {
                fRanges[i] = IORangeAllocator::withRange(1ULL << 40, 4096);
                if (fRanges[i]) fRanges[i]->allocateRange(0, 0x100000);
            }
        }
        LsVkTask *t = OSTypeAlloc(LsVkTask);
        if (t && !t->init(this, 1, fRanges)) { t->release(); return nullptr; }
        return t;
    }

    static bool fbPublished(void *target, void *, IOService *svc, IONotifier *) {
        auto *me = (LsVkAccel *)target;
        if (!me || !svc) return true;
        uint32_t idx = 0;
        if (OSNumber *num = OSDynamicCast(OSNumber, svc->getProperty("IOFBDependentIndex"))) {
            idx = num->unsigned32BitValue();
        }
        if (idx >= kLsMaxFB) return true;
        bool shouldArm = false;
        if (me->fLock) IOLockLock(me->fLock);
        if (!me->fFBs[idx]) {
            svc->retain();
            me->fFBs[idx] = svc;
            if (me->fAgdc) {
                me->fAgdc->fFBs[idx] = svc;
                uint32_t cnt = 0;
                for (uint32_t i = 0; i < kLsMaxFB; i++) if (me->fFBs[i]) cnt++;
                me->fAgdc->fFBCount = cnt;
            }
            shouldArm = !me->fDisplayPipeBootOff;
            LSACCEL_LOG("observed LsGopFB head %u (%p) (auto-arm=%d)", idx, svc, shouldArm ? 1 : 0);
        }
        if (me->fLock) IOLockUnlock(me->fLock);
        if (shouldArm && me->fDM) {
            gLsAccelFb = 1;
            me->armDisplayPipe();
        }
        return true;
    }

    static bool drmPublished(void *target, void *, IOService *svc, IONotifier *) {
        auto *me = (LsVkAccel *)target;
        if (!me || !svc) return true;
        if (me->fPCI && svc->getProvider() != me->fPCI) return true;
        if (me->fLock) IOLockLock(me->fLock);
        if (!me->fDRM) {
            svc->retain();
            me->fDRM = svc;
            LSACCEL_LOG("bound LsDRMDevice (%p) for Stage 5 HW DMA Blit presentation", svc);
        }
        if (me->fLock) IOLockUnlock(me->fLock);
        return true;
    }

public:
    IOService *primaryFB() const { return fFBs[0]; }
    bool hasDRMBlit() const { return fDRM != nullptr; }

    IOService *locateDRM() {
        if (fDRM) return fDRM;
        if (OSDictionary *dm = serviceMatching("LsDRMDevice")) {
            if (OSIterator *it = getMatchingServices(dm)) {
                while (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
                    if (!fPCI || svc->getProvider() == fPCI) {
                        if (fLock) IOLockLock(fLock);
                        if (!fDRM) {
                            svc->retain();
                            fDRM = svc;
                        }
                        if (fLock) IOLockUnlock(fLock);
                        break;
                    }
                }
                it->release();
            }
            dm->release();
        }
        return fDRM;
    }

    IOReturn blitSurface(uint32_t surfID, uint32_t surfSeed, IOMemoryDescriptor *md, uint64_t dstVramOff, uint32_t bytes) {
        IOService *drm = fDRM;
        if (!drm || !md || !bytes) return kIOReturnNotReady;
        const OSSymbol *sym = fSymBlit ? fSymBlit : OSSymbol::withCStringNoCopy(LS_DRM_BLIT_FN_NAME);
        if (!sym) return kIOReturnNoMemory;
        LsDRMBlitReq req {};
        req.abi_version  = LS_DRM_BLIT_ABI_VERSION2;
        req.surface_id   = surfID;
        req.bytes        = bytes;
        req.surf_seed    = surfSeed;
        req.md           = md;
        req.dst_vram_off = dstVramOff;
        IOReturn r = drm->callPlatformFunction(sym, false, &req, nullptr, nullptr, nullptr);
        if (sym != fSymBlit) sym->release();
        return r;
    }

    IOReturn pageoffSurface(uint32_t surfID, uint32_t plane, IOMemoryDescriptor *md,
                            uint32_t bytes, uint32_t *timedOut) {
        IOService *drm = locateDRM();
        if (!drm || !md || !surfID) return kIOReturnNotReady;
        const OSSymbol *sym = fSymPageoff ? fSymPageoff : OSSymbol::withCStringNoCopy(LS_DRM_PAGEOFF_FN_NAME);
        if (!sym) return kIOReturnNoMemory;
        LsDRMPageoffReq req {};
        req.abi_version = LS_DRM_PAGEOFF_ABI_VERSION;
        req.surface_id  = surfID;
        req.plane       = plane;
        req.bytes       = bytes;
        req.md          = md;
        IOReturn r = drm->callPlatformFunction(sym, false, &req, nullptr, nullptr, nullptr);
        if (sym != fSymPageoff) sym->release();
        if (timedOut) *timedOut = req.timed_out;
        return r;
    }

    IOReturn unpinSharedSurfEx(uint32_t surfID, uint32_t plane, uint32_t flags) {
        if (!surfID) return kIOReturnBadArgument;
        IOService *drm = nullptr;
        if (fLock) IOLockLock(fLock);
        drm = fDRM;
        if (drm) drm->retain();
        if (fLock) IOLockUnlock(fLock);
        if (!drm) return kIOReturnNotReady;
        IOReturn r = kIOReturnNotReady;
        if (!drm->isInactive()) {
            const OSSymbol *sym = fSymUnpin ? fSymUnpin : OSSymbol::withCStringNoCopy(LS_DRM_UNPIN_FN_NAME);
            if (sym) {
                LsDRMUnpinReq req {};
                req.abi_version = LS_DRM_UNPIN_ABI_VERSION;
                req.surface_id  = surfID;
                req.plane       = plane;
                req.flags       = flags;
                r = drm->callPlatformFunction(sym, false, &req, nullptr, nullptr, nullptr);
                if (sym != fSymUnpin) sym->release();
                if (r == kIOReturnSuccess) {
                    OSAddAtomic64(1, &gCntSurfUnpins);
                }
            }
        }
        drm->release();
        return r;
    }

    void unpinSharedSurf(uint32_t surfID, uint32_t plane) {
        (void)unpinSharedSurfEx(surfID, plane, 0u);
    }

    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;

    IOReturn queryScanout(IOService *fb, LsGopScanoutInfo *out) {
        if (!fb) fb = fFBs[0];
        return queryFbScanout(fb, out, fSymScanout);
    }

    void waitFlipReady(IOService *fb) {
        if (!fb) fb = fFBs[0];
        if (!fb) return;
        const OSSymbol *sym = fSymWaitFlip ? fSymWaitFlip : OSSymbol::withCStringNoCopy(LS_GOPFB_FN_WAIT_FLIP);
        if (!sym) return;
        (void)fb->callPlatformFunction(sym, false, nullptr, nullptr, nullptr, nullptr);
        if (sym != fSymWaitFlip) sym->release();
    }

    IOReturn flipScanout(IOService *fb, uint64_t vramOff) {
        if (!fb) fb = fFBs[0];
        if (!fb) return kIOReturnNotReady;
        const OSSymbol *sym = fSymFlip ? fSymFlip : OSSymbol::withCStringNoCopy(LS_GOPFB_FN_FLIP);
        if (!sym) return kIOReturnNoMemory;
        IOReturn r = fb->callPlatformFunction(sym, false, &vramOff, nullptr, nullptr, nullptr);
        if (sym != fSymFlip) sym->release();
        return r;
    }

    void setDisplayPipeCapabilities(bool enable) {
        if (enable) {
            if (OSDictionary *caps = OSDictionary::withCapacity(2)) {
                caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
                caps->setObject("TransactionsSupported", kOSBooleanTrue);
                setProperty("IOAccelDisplayPipeCapabilities", caps);
                caps->release();
            }
        } else {
            removeProperty("IOAccelDisplayPipeCapabilities");
        }
    }

    void reportPipeGates(const char *when) {
        const uint8_t accelFlags = *(const volatile uint8_t *)((const uint8_t *)this + 0xc78u);
        if (!fDM) {
            LSACCEL_LOG("GATES %s: accel+0xc78=0x%02x (no fDM)", when, accelFlags);
            return;
        }
        const uint8_t *dm = (const uint8_t *)fDM;
        const uint32_t n = *(const volatile uint32_t *)(dm + 0x108u);
        if (n == 0 || n > 8) {
            LSACCEL_LOG("GATES %s: accel+0xc78=0x%02x pipes=%u", when, accelFlags, n);
            return;
        }
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *p = *(const uint8_t *const volatile *)(dm + 0x88u + 8u * i);
            if (!p) {
                LSACCEL_LOG("GATES %s: accel+0xc78=0x%02x pipe %u = NULL", when, accelFlags, i);
                continue;
            }
            LSACCEL_LOG("GATES %s: accel+0xc78=0x%02x pipe %u active(+0x298)=%u wsaaDefer(+0x282)=%u",
                        when, accelFlags, i,
                        *(const volatile uint8_t *)(p + 0x298u),
                        *(const volatile uint8_t *)(p + 0x282u));
        }
    }

    IOReturn armDisplayPipe() {
        if (fLock) IOLockLock(fLock);
        if (!fFBs[0] || !fDM) {
            if (fLock) IOLockUnlock(fLock);
            LSACCEL_LOG("armDisplayPipe: LsGopFB[0] (%p) or DisplayMachine (%p) not ready", fFBs[0], fDM);
            return kIOReturnNotReady;
        }
        bool addedAny = false;
        for (uint32_t i = 0; i < kLsMaxFB; i++) {
            if (!fFBs[i] || (fFBRegisteredMask & (1u << i))) continue;
            unsigned before = fDM->getFramebufferCount();
            fDM->found_framebuffer((IOFramebuffer *)fFBs[i]);
            unsigned after = fDM->getFramebufferCount();
            fDM->display_mode_will_change(i);
            fDM->display_mode_did_change(i);
            fFBRegisteredMask |= (1u << i);
            addedAny = true;
            LSACCEL_LOG("Stage 4C-2 armed: head %u (%p) attached to LsVkDisplayPipe (fbCount %u->%u)",
                        i, fFBs[i], before, after);
        }
        if (addedAny) {
            gLsAccelHeadless = 0;
            setProperty("LsAccelHeadless", kOSBooleanFalse);
            if (!getProperty("IOGLBundleName")) setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
            setDisplayPipeCapabilities(true);
            if (!fAgdc && fPCI && fFBs[0]) {
                LsVkAgdcControl *agdc = OSTypeAlloc(LsVkAgdcControl);
                if (agdc) {
                    if (agdc->init(nullptr)) {
                        agdc->fPci = fPCI;
                        uint32_t cnt = 0;
                        for (uint32_t i = 0; i < kLsMaxFB; i++) {
                            agdc->fFBs[i] = fFBs[i];
                            if (fFBs[i]) cnt++;
                        }
                        agdc->fFBCount = cnt;
                        LsGopScanoutInfo q {};
                        if (queryScanout(fFBs[0], &q) == kIOReturnSuccess && q.width && q.height) {
                            agdc->fTiming[NVK5_T_TAG]         = NVK5_TIMING_TAG;
                            agdc->fTiming[NVK5_T_HVIS]        = q.width;
                            agdc->fTiming[NVK5_T_HSS]         = q.width + 48u;
                            agdc->fTiming[NVK5_T_HSE]         = q.width + 80u;
                            agdc->fTiming[NVK5_T_HTOT]        = q.width + 160u;
                            agdc->fTiming[NVK5_T_VVIS]        = q.height;
                            agdc->fTiming[NVK5_T_VSS]         = q.height + 3u;
                            agdc->fTiming[NVK5_T_VSE]         = q.height + 8u;
                            agdc->fTiming[NVK5_T_VTOT]        = q.height + 41u;
                            agdc->fTiming[NVK5_T_PCLK]        = (q.width == 2560u && q.height == 1440u)
                                                                ? 241500000u
                                                                : (q.width + 160u) * (q.height + 41u) * 60u;
                            agdc->fTiming[NVK5_T_REFRESH_MHZ] = 60000u;
                            agdc->fTiming[NVK5_T_HSYNCPOS]    = 1u;
                            agdc->fTiming[NVK5_T_VSYNCPOS]    = 0u;
                            agdc->fHasTiming                  = true;
                        }
                        if (agdc->attach(fPCI)) {
                            if (agdc->start(fPCI)) {
                                fAgdc = agdc;
                                LSACCEL_LOG("LsVkAgdcControl: UP on %s (fbCount=%u)", fPCI->getName(), cnt);
                            } else {
                                LSACCEL_ERR("LsVkAgdcControl: start() failed");
                                agdc->detach(fPCI);
                                agdc->release();
                            }
                        } else {
                            LSACCEL_ERR("LsVkAgdcControl: attach() failed");
                            agdc->release();
                        }
                    } else {
                        agdc->release();
                    }
                }
            }
            enableAccelerator();
            reportPipeGates("after armDisplayPipe");
        }
        if (fLock) IOLockUnlock(fLock);
        return kIOReturnSuccess;
    }

    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE {
        if (version_major != 24 && version_major != 25) return nullptr;
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci) return nullptr;
        if (PE_parse_boot_argn("-lsacceloff", nullptr, 0)) return nullptr;
        int on = 1;
        if (PE_parse_boot_argn("lsaccel", &on, sizeof on) && !on) return nullptr;
        uint16_t vid = pci->configRead16(kIOPCIConfigVendorID);
        uint16_t did = pci->configRead16(kIOPCIConfigDeviceID);
        if (vid != kLisuanVendor || !isLisuan7G100DeviceId(did)) return nullptr;
        return IOGraphicsAccelerator2::probe(provider, score);
    }

    /* Read-only hardware VRAM capacity probe (Linux lisuan_device.c:378-440 & lsdrm.cpp:3852-3890).
     * Reuses PCI "VRAM,totalsize" if already published by LsGopFB/OpenCore; otherwise reads
     * BAR2 MMIO (VfInfo 0x22f348, MhuDisable 0x0101a8, FbCfg 0x22cc2c) without any register writes. */
    static uint64_t probeHardwareVramBytes(IOPCIDevice *pci) {
        static constexpr uint64_t kFallbackVramBytes = 12ULL << 30;
        if (!pci) return kFallbackVramBytes;

        if (OSObject *prop = pci->getProperty("VRAM,totalsize")) {
            uint64_t existing = 0ULL;
            if (OSNumber *num = OSDynamicCast(OSNumber, prop)) {
                existing = num->unsigned64BitValue();
            } else if (OSData *data = OSDynamicCast(OSData, prop)) {
                if (data->getLength() == 8u) {
                    memcpy(&existing, data->getBytesNoCopy(), 8u);
                } else if (data->getLength() == 4u) {
                    uint32_t v32 = 0u;
                    memcpy(&v32, data->getBytesNoCopy(), 4u);
                    existing = (uint64_t)v32;
                }
            }
            if (existing >= (256ULL << 20)) return existing;
        }

        static constexpr uint32_t kRegVfInfo         = 0x22f348u;
        static constexpr uint32_t kRegFbCfg          = 0x22cc2cu;
        static constexpr uint32_t kRegMhuDisableMask = 0x0101a8u;
        static constexpr uint32_t kHw24gLocalValue   = 0x24242424u;
        static constexpr uint64_t kMinVramProbeLen   = 0x230000ULL;

        uint64_t detected = kFallbackVramBytes;
        pci->setMemoryEnable(true);
        if (IOMemoryMap *bar2Map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2, kIOMapInhibitCache)) {
            if (bar2Map->getLength() >= kMinVramProbeLen) {
                const volatile uint8_t *mmio = (const volatile uint8_t *)bar2Map->getVirtualAddress();
                const uint32_t vfReg = *(const volatile uint32_t *)(mmio + kRegVfInfo);
                const bool isVirtFn = (((vfReg >> 4) & 0x1u) != 0u);
                uint32_t mhuDisable = 0u;
                uint64_t maxMhbSize = 2ULL << 30;
                if (isVirtFn) {
                    mhuDisable = *(const volatile uint32_t *)(mmio + kRegMhuDisableMask) & 0x3fu;
                } else {
                    const uint32_t fbCfg = *(const volatile uint32_t *)(mmio + kRegFbCfg);
                    maxMhbSize = (fbCfg == kHw24gLocalValue) ? (4ULL << 30) : (2ULL << 30);
                }
                uint32_t mhbNum = 0u;
                for (int i = 0; i < 6; i++) {
                    if ((mhuDisable & (1u << i)) == 0u) mhbNum++;
                }
                if (mhbNum == 0u) mhbNum = 6u;
                detected = (uint64_t)mhbNum * maxMhbSize;
            }
            bar2Map->release();
        }
        if (!pci->getProperty("VRAM,totalsize"))
            pci->setProperty("VRAM,totalsize", detected, 64);
        if (!pci->getProperty("VRAM,totalMB"))
            pci->setProperty("VRAM,totalMB", (UInt64)(detected >> 20), 32);
        return detected;
    }

    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
        if (!pci) return false;
        fPCI = pci;
        fDetectedVramBytes = probeHardwareVramBytes(pci);
        fVramTotal         = fDetectedVramBytes;
        const bool drmReady = (pci->getProperty("lsdrm-claimed") == kOSBooleanTrue);
        int gopOn = 1;
        fDisplayPipeBootOff = PE_parse_boot_argn("-lsaccelfboff", nullptr, 0) ||
                              PE_parse_boot_argn("-lsgopfboff", nullptr, 0) ||
                              (PE_parse_boot_argn("lsgopfb", &gopOn, sizeof gopOn) && !gopOn);
        /* Pre-probe LsGopFB BEFORE IOGraphicsAccelerator2::start(). Even if LsGopFB is still
         * running cold DPE PHY init / DP AUX detection on another thread, configIsHeadless()
         * returns fDisplayPipeBootOff so IOGraphicsAccelerator2 still allocates fDM and
         * fbPublished() can arm LsVkDisplayPipe as soon as LsGopFB publishes (matches nvrm-accel.cpp). */
        if (!fDisplayPipeBootOff) {
            if (OSDictionary *gm0 = serviceMatching("LsGopFB")) {
                if (OSIterator *it = getMatchingServices(gm0)) {
                    if (it->getNextObject() != nullptr) {
                        gLsAccelHeadless = 0;
                        gLsAccelFb = 1;
                    }
                    it->release();
                }
                gm0->release();
            }
        }
        fLock = IOLockAlloc();
        initCachedSymbols();
        if (!IOGraphicsAccelerator2::start(provider)) {
            releaseCachedSymbols();
            if (fLock) { IOLockFree(fLock); fLock = nullptr; }
            return false;
        }

        if (!getProperty("IOAccelRevision")) setProperty("IOAccelRevision", 2ULL, 32);
        if (!getProperty("IOVARendererID"))  setProperty("IOVARendererID", 0x01024c54ULL, 32);
        setProperty("LsAccelHeadless", kOSBooleanTrue);

        if (PE_parse_boot_argn("-lshwblitoff", nullptr, 0)) gLsAccelHwBlit = 0;
        if (PE_parse_boot_argn("-lscopypageoffoff", nullptr, 0)) gLsAccelCopyPageoff = 0;
        if (PE_parse_boot_argn("-lssurfgpuoff", nullptr, 0)) gSurfGpuOn = 0;
        if (PE_parse_boot_argn("-lsnoorphanunpin", nullptr, 0)) {
            gLsAccelOrphanUnpinBootOff = 1;
            gLsAccelOrphanUnpin = 0;
        }
        if (gSurfGpuOn) setProperty("NVAccelSurfaceWait", 1ULL, 32);

        gLsAccel = this;
        if (!fSysctlInstalled) {
            sysctl_register_oid(&sysctl__debug_lsaccel_headless);
            sysctl_register_oid(&sysctl__debug_lsaccelfb);
            sysctl_register_oid(&sysctl__debug_lsaccelflip);
            sysctl_register_oid(&sysctl__debug_lsaccel_hwblit);
            sysctl_register_oid(&sysctl__debug_lsaccel_copy_pageoff);
            sysctl_register_oid(&sysctl__debug_lsaccel_frames_ok);
            sysctl_register_oid(&sysctl__debug_lsaccel_words_skipped);
            sysctl_register_oid(&sysctl__debug_lsaccel_flips);
            sysctl_register_oid(&sysctl__debug_lsaccel_hwblits);
            sysctl_register_oid(&sysctl__debug_lsaccel_surf_dirty);
            sysctl_register_oid(&sysctl__debug_lsaccel_surf_dirty_refused);
            sysctl_register_oid(&sysctl__debug_lsaccel_pageoff_ok);
            sysctl_register_oid(&sysctl__debug_lsaccel_pageoff_fail);
            sysctl_register_oid(&sysctl__debug_lsaccel_copy_pageoff_ok);
            sysctl_register_oid(&sysctl__debug_lsaccel_copy_pageoff_skip);
            sysctl_register_oid(&sysctl__debug_lsaccel_copy_pageoff_lock_miss);
            sysctl_register_oid(&sysctl__debug_lsaccel_copy_pageoff_notfound);
            sysctl_register_oid(&sysctl__debug_lsaccel_surf_pins);
            sysctl_register_oid(&sysctl__debug_lsaccel_surf_unpins);
            sysctl_register_oid(&sysctl__debug_lsaccel_orphan_unpin);
            sysctl_register_oid(&sysctl__debug_lsaccel_vm_deallocs);
            sysctl_register_oid(&sysctl__debug_lsaccel_orphan_unpin_ok);
            sysctl_register_oid(&sysctl__debug_lsaccel_orphan_unpin_busy);
            sysctl_register_oid(&sysctl__debug_lsaccel_pageoff_unpin_ok);
            sysctl_register_oid(&sysctl__debug_lsaccel_pageoff_unpin_busy);
            sysctl_register_oid(&sysctl__debug_lsaccel_purge_unpin_ok);
            sysctl_register_oid(&sysctl__debug_lsaccel_purge_unpin_busy);
            sysctl_register_oid(&sysctl__debug_lsaccel_gpu_util);
            sysctl_register_oid(&sysctl__debug_lsaccel_proc_submitters);
            sysctl_register_oid(&sysctl__debug_lsaccel_log_dropped);
            sysctl_register_oid(&sysctl__debug_lsaccel_verbose);
            sysctl_register_oid(&sysctl__debug_lsaccel_surface_gpu_on);
            sysctl_register_oid(&sysctl__debug_lsaccel_surface_gpu_marks);
            sysctl_register_oid(&sysctl__debug_lsaccel_surface_gpu_waits);
            sysctl_register_oid(&sysctl__debug_lsaccel_surface_gpu_timeouts);
            sysctl_register_oid(&sysctl__debug_lsaccel_surface_gpu_wait_max_us);
            fSysctlInstalled = true;
        }

        if (OSDictionary *gm = serviceMatching("LsGopFB")) {
            fFBNote = addMatchingNotification(gIOFirstPublishNotification, gm, &LsVkAccel::fbPublished, this, nullptr, 0);
            gm->release();
        }
        if (OSDictionary *dm = serviceMatching("LsDRMDevice")) {
            fDRMNote = addMatchingNotification(gIOFirstPublishNotification, dm, &LsVkAccel::drmPublished, this, nullptr, 0);
            dm->release();
        }

        (void)lsCopyDirtyLock();
        enableAccelerator();
        if (fFBs[0] && !fDisplayPipeBootOff) {
            gLsAccelFb = 1;
            armDisplayPipe();
        }
        const bool utilOn = !PE_parse_boot_argn("-lsutiloff", nullptr, 0);
        fProcStatsEnabled = !PE_parse_boot_argn("-lsprocstatsoff", nullptr, 0);
        if (utilOn) startTelemetry();
        registerService();
        LSACCEL_LOG("started v1.1.22 on 4c54:5006 (vram=%lluMiB, headless=%d, lsaccelfb=%d, lsaccelflip=%d, hwblit=%d, copypageoff=%d, agdc=%d, maxfb=%u, live-k5=1, lsdrm-claimed=%d, drm-proxy=0x%x, util=%d, procstats=%d, surfshare=1-pinned, orphan_unpin=0x%x(-lsnoorphanunpin=%d), surfgpu=%d, vsync-wait=1, zc-seed=1, symcache=1, verbose=%d)",
                    (unsigned long long)(fDetectedVramBytes >> 20), gLsAccelHeadless, gLsAccelFb, gLsAccelFlip, gLsAccelHwBlit, gLsAccelCopyPageoff, fAgdc ? 1 : 0, kLsMaxFB, drmReady ? 1 : 0, (unsigned)LS_DRM_ACCEL_CLIENT_TYPE, utilOn ? 1 : 0, fProcStatsEnabled ? 1 : 0, gLsAccelOrphanUnpin, gLsAccelOrphanUnpinBootOff, gSurfGpuOn, lsAccelVerbose() ? 1 : 0);
        return true;
    }

    void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        stopTelemetry();
        if (fFBNote)  { fFBNote->remove();  fFBNote = nullptr; }
        if (fDRMNote) { fDRMNote->remove(); fDRMNote = nullptr; }
        if (fAgdc) {
            fAgdc->terminate(kIOServiceRequired | kIOServiceSynchronous);
            OSSafeReleaseNULL(fAgdc);
        }
        if (fSysctlInstalled) {
            sysctl_unregister_oid(&sysctl__debug_lsaccel_headless);
            sysctl_unregister_oid(&sysctl__debug_lsaccelfb);
            sysctl_unregister_oid(&sysctl__debug_lsaccelflip);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_hwblit);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_copy_pageoff);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_frames_ok);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_words_skipped);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_flips);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_hwblits);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surf_dirty);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surf_dirty_refused);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_pageoff_ok);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_pageoff_fail);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_copy_pageoff_ok);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_copy_pageoff_skip);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_copy_pageoff_lock_miss);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_copy_pageoff_notfound);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surf_pins);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surf_unpins);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_orphan_unpin);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_vm_deallocs);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_orphan_unpin_ok);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_orphan_unpin_busy);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_pageoff_unpin_ok);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_pageoff_unpin_busy);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_purge_unpin_ok);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_purge_unpin_busy);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_gpu_util);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_proc_submitters);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_log_dropped);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_verbose);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surface_gpu_on);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surface_gpu_marks);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surface_gpu_waits);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surface_gpu_timeouts);
            sysctl_unregister_oid(&sysctl__debug_lsaccel_surface_gpu_wait_max_us);
            fSysctlInstalled = false;
        }
        gSurfGpuOn = 0;
        lsCopyDirtyClearAllLocked();
        if (gSurfPendLock) {
            IOLockLock(gSurfPendLock);
            lsSurfPendClearAll(&gSurfPend);
            IOLockWakeup(gSurfPendLock, &gSurfPend, false);
            IOLockUnlock(gSurfPendLock);
        }
        if (gLsAccel == this) gLsAccel = nullptr;
        for (unsigned i = 0; i < kLsMaxFB; i++) OSSafeReleaseNULL(fFBs[i]);
        OSSafeReleaseNULL(fDRM);
        OSSafeReleaseNULL(fStamps);
        for (unsigned i = 0; i < 32; i++) OSSafeReleaseNULL(fRanges[i]);
        releaseCachedSymbols();
        if (fLock) { IOLockFree(fLock); fLock = nullptr; }
        IOGraphicsAccelerator2::stop(provider);
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) APPLE_KEXT_OVERRIDE {
        if (type == LS_DRM_ACCEL_CLIENT_TYPE) {
            if (!handler) return kIOReturnBadArgument;
            *handler = nullptr;
            IOService *drm = locateDRM();
            if (!drm) {
                LSACCEL_ERR("newUserClient(0x%x): LsDRMDevice not ready", (unsigned)type);
                return kIOReturnNotReady;
            }
            const OSSymbol *sym = fSymNewClient ? fSymNewClient : OSSymbol::withCStringNoCopy(LS_DRM_NEW_ACCEL_CLIENT_FN);
            if (!sym) return kIOReturnNoMemory;
            IOUserClient *uc = nullptr;
            IOReturn r = drm->callPlatformFunction(sym, false, (void *)owningTask, &uc, securityID, nullptr);
            if (sym != fSymNewClient) sym->release();
            if (r != kIOReturnSuccess || !uc) {
                LSACCEL_ERR("newUserClient(0x%x): LsDRMNewAccelClient failed (0x%x)", (unsigned)type, (unsigned)r);
                return (r != kIOReturnSuccess) ? r : kIOReturnNoResources;
            }
            if (!uc->attach(this)) {
                uc->release();
                return kIOReturnInternalError;
            }
            if (!uc->start(this)) {
                uc->detach(this);
                uc->release();
                return kIOReturnInternalError;
            }
            *handler = uc;
            static SInt32 sDrmUcLogs = 0;
            if (OSIncrementAtomic(&sDrmUcLogs) < 20) {
                LSACCEL_LOG("newUserClient(0x%x) -> IOAccelLsDRMClient on LsVkAccel (sandbox-safe)", (unsigned)type);
            }
            return kIOReturnSuccess;
        }
        IOReturn fr = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler);
        static SInt32 sUcLogs = 0;
        if (OSIncrementAtomic(&sUcLogs) < 40) {
            LSACCEL_LOG("newUserClient(type=%u/0x%x) -> 0x%x client=%s",
                        (unsigned)type, (unsigned)type, (unsigned)fr,
                        (handler && *handler) ? (*handler)->getMetaClass()->getClassName() : "(none)");
        }
        return fr;
    }

    /* ---- 17 required IOGraphicsAccelerator2 pure virtuals + DisplayPipe factory ---- */
    uint64_t getStampMemory(unsigned int *p) APPLE_KEXT_OVERRIDE {
        if (!fStamps) {
            fStamps = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, 16384, 4096);
            if (fStamps) { fStamps->prepare(); bzero(fStamps->getBytesNoCopy(), 16384); }
        }
        if (p) *p = fStamps ? 4096 : 0;
        return (uint64_t)fStamps;
    }
    OSObject *newEventMachine() APPLE_KEXT_OVERRIDE     { return OSTypeAlloc(LsVkEventMachine); }
    OSObject *createUserGPUTask() APPLE_KEXT_OVERRIDE   { return makeGPUTask(); }
    OSObject *createKernelGPUTask() APPLE_KEXT_OVERRIDE { return makeGPUTask(); }

    void populateAccelConfig(IOAccelConfig *c) APPLE_KEXT_OVERRIDE {
        uint8_t *p = reinterpret_cast<uint8_t *>(c);
        if (!p || (((uintptr_t)p & 0xFFFu) + 0x70u > 0x1000u)) return;
        *(uint64_t *)(p + 0x00) = (uint64_t)(uintptr_t)"LisuanAccelerator";
        *(uint32_t *)(p + 0x08) = 0x30844300u;
        *(uint32_t *)(p + 0x0c) = 15u;
        *(uint32_t *)(p + 0x18) = 8u;
        *(uint64_t *)(p + 0x20) = fDetectedVramBytes; /* accel+0xca8 -> accel+0x358 (fVideoMemorySize) dynamic from HW (KDK 0x3a84e/0x3c1d9) */
        *(uint32_t *)(p + 0x28) = kLsMaxFB; /* maxfb: 2 GOP framebuffer slots (nvrm-accel.cpp:304) */
        *(uint32_t *)(p + 0x30) = 0x40004000u;
        *(uint32_t *)(p + 0x34) = 0x00008000u;
        *(uint32_t *)(p + 0x38) = 0x00008000u;
        *(uint8_t  *)(p + 0x44) = 0;
        *(uint8_t  *)(p + 0x46) = 1;
        *(uint8_t  *)(p + 0x47) = 1;
        *(uint64_t *)(p + 0x48) = 0x0000001F0000000FULL;
        *(uint64_t *)(p + 0x50) = 0x7FFFFFFF0000001FULL;
        *(uint64_t *)(p + 0x58) = 0x0000000C00000000ULL;
        *(uint32_t *)(p + 0x64) = 0x4Bu;
    }

    bool configureDevice(IOPCIDevice *) APPLE_KEXT_OVERRIDE { return true; }
    void teardownDevice(IOPCIDevice *) APPLE_KEXT_OVERRIDE  {}
    bool configIsHeadless() APPLE_KEXT_OVERRIDE             { return fDisplayPipeBootOff; }
    uint64_t tmpTotalVRAM() APPLE_KEXT_OVERRIDE             { return fDetectedVramBytes; }
    uint64_t totalTextureMemory() APPLE_KEXT_OVERRIDE       { return fDetectedVramBytes; }

    OSObject *newDisplayMachine() APPLE_KEXT_OVERRIDE {
        fDM = OSTypeAlloc(LsVkDisplayMachine);
        return fDM;
    }
    OSObject *newDisplayPipe() APPLE_KEXT_OVERRIDE {
        LsVkDisplayPipe *p = OSTypeAlloc(LsVkDisplayPipe);
        if (p) p->fAccel = this;
        LSACCEL_LOG("newDisplayPipe -> %p", p);
        return p;
    }
    OSObject *newGLContext() APPLE_KEXT_OVERRIDE      { return OSTypeAlloc(LsVkGLContext); }
    OSObject *newCLContext() APPLE_KEXT_OVERRIDE      { return OSTypeAlloc(LsVkCLContext); }
    OSObject *newSurface() APPLE_KEXT_OVERRIDE        { return OSTypeAlloc(LsVkSurface); }
    OSObject *new2DContext() APPLE_KEXT_OVERRIDE      { return OSTypeAlloc(LsVk2DContext); }
    OSObject *newVideoContext() APPLE_KEXT_OVERRIDE   { return OSTypeAlloc(LsVkVideoContext); }
    OSObject *newSysMemory() APPLE_KEXT_OVERRIDE      { return OSTypeAlloc(LsVkSysMemory); }
    OSObject *newVidMemory() APPLE_KEXT_OVERRIDE      { return OSTypeAlloc(LsVkVidMemory); }
    OSObject *newResource() APPLE_KEXT_OVERRIDE       { return OSTypeAlloc(LsVkResource); }
    OSObject *newMemoryMap() APPLE_KEXT_OVERRIDE      { return OSTypeAlloc(LsVkMemoryMap); }
};

OSDefineMetaClassAndStructors(LsVkAccel, IOGraphicsAccelerator2)

/* IOAcceleratorFamily2 family lock helpers (macOS 15.7.9, matches nvrm-accel.cpp:2008-2033) */
static bool lsFamLock(LsVkAccel *a, bool tryOnly) {
    unsigned char *b = (unsigned char *)a;
    IOLock *lk = *(IOLock *volatile *)(b + 0x88);
    if (!lk) return false;
    if (tryOnly) {
        if (!IOLockTryLock(lk)) return false;
    } else {
        OSIncrementAtomic((volatile SInt32 *)(b + 0x90));
        IOLockLock(lk);
        OSDecrementAtomic((volatile SInt32 *)(b + 0x90));
    }
    _ZN22IOGraphicsAccelerator29lock_busyEv(a);
    a->acceleratorDidLock("", 0);
    return true;
}

static void lsFamUnlock(LsVkAccel *a) {
    a->acceleratorWillUnlock("", 0);
    _ZN22IOGraphicsAccelerator211unlock_busyEv(a);
    IOLockUnlock(*(IOLock *volatile *)((unsigned char *)a + 0x88));
}

static IOService *lsGetSurfRoot() {
    IOService *root = gLsSurfRoot;
    if (root) return root;
    OSDictionary *m = IOService::serviceMatching("IOSurfaceRoot");
    if (!m) return nullptr;
    OSIterator *it = IOService::getMatchingServices(m);
    m->release();
    if (!it) return nullptr;
    IOService *found = OSDynamicCast(IOService, it->getNextObject());
    if (found) {
        found->retain();
        if (!OSCompareAndSwapPtr(nullptr, found, (void *volatile *)&gLsSurfRoot)) {
            found->release();
        }
    }
    it->release();
    return gLsSurfRoot;
}

IOReturn LsVkAccel::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                         void *param1, void *param2, void *param3, void *param4) {
    if (functionName && functionName->isEqualTo(LS_ACCEL_SURF_DIRTY_FN_NAME) && param1) {
        auto *req = (LsAccelSurfDirtyReq *)param1;
        if (req->abi_version != LS_ACCEL_SURF_DIRTY_ABI_VER) {
            req->status = LS_SS_STATUS_OFF;
            return kIOReturnBadArgument;
        }
        /* P1-3 (1.1.15): WindowServer GPU_MARK bit31 (matches nvrm-accel.cpp:2133-2148).
         * Only WindowServer's marks are accepted so no other process can hold display swaps.
         * surface_id == 0 is a probe answered with LS_SS_STATUS_OK when enabled, LS_SS_STATUS_OFF when disabled. */
        if (req->plane & 0x80000000u) {
            if (!gSurfGpuOn) {
                req->status = LS_SS_STATUS_OFF;
                return kIOReturnSuccess;
            }
            char nm[32] = { 0 };
            proc_selfname(nm, sizeof nm);
            if (strcmp(nm, "WindowServer") != 0) {
                req->status = LS_SS_STATUS_OFF;
                return kIOReturnSuccess;
            }
            if (req->surface_id != 0u) {
                lsSurfMark(req->surface_id, (req->plane & 1u) != 0u);
            }
            req->status = LS_SS_STATUS_OK;
            return kIOReturnSuccess;
        }
        const bool tryOnly = (req->plane & 0x40000000u) != 0u;
        const uint32_t plane = req->plane & 0x3fffffffu;
        task_t task = (task_t)param2;
        if (!task || !req->surface_id || plane != 0u) {
            req->status = LS_SS_STATUS_NO_CACHE;
            OSAddAtomic64(1, &gCntSurfDirtyRef);
            return kIOReturnSuccess;
        }
        IOService *root = lsGetSurfRoot();
        if (!root) {
            req->status = LS_SS_STATUS_OFF;
            OSAddAtomic64(1, &gCntSurfDirtyRef);
            return kIOReturnSuccess;
        }
        void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, req->surface_id, task);
        if (!surf) {
            req->status = LS_SS_STATUS_NO_SURFACE;
            OSAddAtomic64(1, &gCntSurfDirtyRef);
            return kIOReturnSuccess;
        }
        if (!lsFamLock(this, tryOnly)) {
            if (tryOnly) {
                /* 1.1.18: GPU already wrote shared VRAM (nvmtlSurfaceOutDirtied:YES);
                 * record dirty in gCopyDirty even when lsFamLock trylock is momentarily busy. */
                lsCopyDirtyMarkLocked(req->surface_id, ((const IOSurface *)surf)->getLockSeed());
            }
            ((OSObject *)surf)->release();
            req->status = tryOnly ? LS_SS_STATUS_BUSY : LS_SS_STATUS_OFF;
            OSAddAtomic64(1, &gCntSurfDirtyRef);
            return kIOReturnSuccess;
        }
        void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)this, surf, plane);
        OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
        LsVkResource *res = OSDynamicCast(LsVkResource, ctx);
        LsVkVidMemory *vm = res ? lsvk_res_vidmem(res) : nullptr;
        if (vm && !vm->fWired && !vm->fScanout) {
            _ZN16IOAccelVidMemory4wireEv(vm);
        }
        uint32_t st = LS_SS_STATUS_NO_CACHE;
        if (cache && res && vm && vm->fWired && !vm->fScanout) {
            volatile unsigned char *r = (volatile unsigned char *)res;
            unsigned char type = r[kNvResType];
            unsigned int fl = *(volatile unsigned int *)(r + kNvResFlags);
            volatile unsigned short *valid = *(unsigned short *volatile *)(r + kNvResValid);
            if (type == 0xc0u && !(fl & 0x8000u) && valid && plane <= 15u) {
                _ZN20IOSurfaceDeviceCache10setCurrentEv(cache);
                valid[6] |= (unsigned short)(1u << plane);
                valid[0] &= (unsigned short)~(1u << plane);
                lsCopyDirtyMarkLocked(req->surface_id, ((const IOSurface *)surf)->getLockSeed());
                st = LS_SS_STATUS_OK;
            }
        }
        if (cache) ((OSObject *)cache)->release();
        lsFamUnlock(this);
        ((OSObject *)surf)->release();
        req->status = st;
        if (st == LS_SS_STATUS_OK) {
            SInt64 n = OSAddAtomic64(1, &gCntSurfDirty);
            if (n < 6 || (n & 4095) == 0) {
                LSACCEL_LOG("surfshare dirty: surf=0x%x plane=%u -> OK (dirty=%lld refused=%lld)",
                            req->surface_id, plane, (long long)(n + 1), (long long)gCntSurfDirtyRef);
            }
        } else {
            SInt64 nr = OSAddAtomic64(1, &gCntSurfDirtyRef);
            if (nr < 8 || (nr & 4095) == 0) {
                LSACCEL_LOG("surfshare dirty: surf=0x%x plane=%u -> 0x%x (dirty=%lld refused=%lld)",
                            req->surface_id, plane, st, (long long)gCntSurfDirty, (long long)(nr + 1));
            }
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_ACCEL_SURF_PIN_FN_NAME) && param1) {
        auto *req = (LsAccelSurfPinReq *)param1;
        req->newly_pinned = 0;
        req->surf_bytes   = 0;
        if (req->abi_version != LS_ACCEL_SURF_PIN_ABI_VER) {
            req->status = LS_SS_STATUS_OFF;
            return kIOReturnBadArgument;
        }
        task_t task = (task_t)param2;
        if (!task || !req->surface_id || req->plane != 0u) {
            req->status = LS_SS_STATUS_NO_CACHE;
            return kIOReturnSuccess;
        }
        IOService *root = lsGetSurfRoot();
        if (!root) {
            req->status = LS_SS_STATUS_OFF;
            return kIOReturnSuccess;
        }
        void *surf = _ZN13IOSurfaceRoot13lookupSurfaceEjP4task(root, req->surface_id, task);
        if (!surf) {
            req->status = LS_SS_STATUS_NO_SURFACE;
            return kIOReturnSuccess;
        }
        IOMemoryDescriptor *md = ((const IOSurface *)surf)->getMemoryDescriptor();
        const uint64_t fullLen = md ? (uint64_t)md->getLength() : 0ULL;
        if (!lsFamLock(this, false)) {
            ((OSObject *)surf)->release();
            req->status = LS_SS_STATUS_OFF;
            return kIOReturnSuccess;
        }
        void *cache = _ZN22IOGraphicsAccelerator223deviceCacheForIOSurfaceEP9IOSurfacej((void *)this, surf, req->plane);
        OSObject *ctx = cache ? *(OSObject *volatile *)((unsigned char *)cache + 0x20) : nullptr;
        LsVkResource *res = OSDynamicCast(LsVkResource, ctx);
        LsVkVidMemory *vm = res ? lsvk_res_vidmem(res) : nullptr;
        if (vm && !vm->fWired && !vm->fScanout) {
            _ZN16IOAccelVidMemory4wireEv(vm);
        }
        uint32_t st = LS_SS_STATUS_NO_CACHE;
        if (cache && res && vm && vm->fWired && !vm->fScanout) {
            volatile unsigned char *r = (volatile unsigned char *)res;
            unsigned char type = r[kNvResType];
            unsigned int fl = *(volatile unsigned int *)(r + kNvResFlags);
            volatile unsigned short *valid = *(unsigned short *volatile *)(r + kNvResValid);
            if (type == 0xc0u && !(fl & 0x8000u) && valid) {
                if (vm->fSharedSurfId == 0u) vm->fSharedSurfId = req->surface_id;
                if (res->fSharedSurfId == 0u) {
                    res->fSharedSurfId = req->surface_id;
                    req->newly_pinned  = 1u;
                    SInt64 n = OSAddAtomic64(1, &gCntSurfPins);
                    if (n < 6 || (n & 4095) == 0) {
                        LSACCEL_LOG("surfshare pin: surf=0x%x bytes=%llu -> PINNED (pins=%lld unpins=%lld)",
                                    req->surface_id, (unsigned long long)fullLen,
                                    (long long)(n + 1), (long long)gCntSurfUnpins);
                    }
                }
                req->surf_bytes = fullLen;
                st = LS_SS_STATUS_OK;
            }
        }
        if (cache) ((OSObject *)cache)->release();
        lsFamUnlock(this);
        ((OSObject *)surf)->release();
        req->status = st;
        return kIOReturnSuccess;
    }
    return IOGraphicsAccelerator2::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void LsVkVidMemory::setPurgeable(unsigned int state, unsigned int *oldState) {
    /* 1.1.22 Stage 2 (bit 2 = 4): Reclaim orphan shared IOSurface High VRAM on Volatile (3).
     * Grounded in macOS 26.7.3 IOAcceleratorFamily2 disassembly:
     *   - IOSurface::setPurgeable(Volatile) -> deviceCacheControl(cmd=7, 3) -> setPurgeableIOSurface(3)
     *     -> LsVkVidMemory::setPurgeable(3, &old) [0x14b8af35 tests %eax == 0!].
     *   - Only reclaim when wired (vmFlags & 2), non-fixed-phys (!(vmFlags & 8)), prepareCount == 0
     *     (offset +0x10 == 0 && mapping count +0x5a <= 0), and LsDRM ORPHAN_ONLY | CHECK_WATERMARK succeeds.
     *   - On success, promote state 3 -> 4 (EMPTY) and tail-call IOAccelVidMemory::setPurgeable(4, oldState),
     *     which saves *oldState, marks EMPTY, runs unwire() (skipping pageoff & clearing valid[6]=0/wired),
     *     and returns 0 in %eax. */
    if (state == 3u && !fScanout && fSharedSurfId && fWired &&
        (gLsAccelOrphanUnpin & 4) && !gLsAccelOrphanUnpinBootOff && gLsAccel) {
        const uint32_t vmFlags = *(const volatile uint32_t *)((const uint8_t *)this + 0x0cu);
        const uint32_t prepCnt = *(const volatile uint32_t *)((const uint8_t *)this + 0x10u);
        const int16_t  mapCnt  = *(const volatile int16_t  *)((const uint8_t *)this + 0x5au);
        if ((vmFlags & 0x2u) != 0u && (vmFlags & 0x8u) == 0u && prepCnt == 0u && mapCnt <= 0) {
            IOReturn r = gLsAccel->unpinSharedSurfEx(
                fSharedSurfId, 0u,
                LS_DRM_UNPIN_FLAG_ORPHAN_ONLY | LS_DRM_UNPIN_FLAG_CHECK_WATERMARK);
            if (r == kIOReturnSuccess) {
                OSAddAtomic64(1, &gCntPurgeUnpinOk);
                fPurgedBySetPurgeable = true;
                state = 4u; /* kIOAccelPurgeableEmpty */
            } else if (r == kIOReturnBusy) {
                OSAddAtomic64(1, &gCntPurgeUnpinBusy);
            }
        }
    }
    IOAccelVidMemory::setPurgeable(state, oldState);
}

void LsVkVidMemory::deallocPhysical() {
    fWired = false;
    if (fPurgedBySetPurgeable) {
        fPurgedBySetPurgeable = false;
        return;
    }
    if (!fScanout && fSharedSurfId) {
        OSAddAtomic64(1, &gCntVmDeallocs);
        if ((gLsAccelOrphanUnpin & 1) && !gLsAccelOrphanUnpinBootOff && gLsAccel) {
            IOReturn r = gLsAccel->unpinSharedSurfEx(fSharedSurfId, 0u, LS_DRM_UNPIN_FLAG_ORPHAN_ONLY);
            if (r == kIOReturnSuccess) OSAddAtomic64(1, &gCntOrphanUnpinOk);
            else if (r == kIOReturnBusy) OSAddAtomic64(1, &gCntOrphanUnpinBusy);
        }
    }
}

void LsVkResource::free() {
    if (fSharedSurfId) {
        uint32_t sid = fSharedSurfId;
        fSharedSurfId = 0;
        lsCopyDirtyClearLocked(sid);
        if (gLsAccel) gLsAccel->unpinSharedSurf(sid, 0u);
    }
    if (fApDesc) { fApDesc->release(); fApDesc = nullptr; }
    IOAccelResource2::free();
}

void LsVkResource::pageoff(IOAccelEvent *ev, bool a1, bool *out, unsigned long long a3) {
    volatile unsigned char *r = (volatile unsigned char *)this;
    void *cache = *(void *volatile *)(r + kNvResCache);
    LsVkVidMemory *vm = lsvk_res_vidmem(this);
    IOSurface *surf = (r[kNvResType] == 0xc0u && cache)
                    ? *(IOSurface *volatile *)((unsigned char *)cache + 0x10)
                    : nullptr;
    if (!surf || !gLsAccel || (vm && vm->fScanout)) {
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    const uint32_t sid = surf->getSurfaceID();
    IOMemoryDescriptor *md = surf->getMemoryDescriptor();
    if (!sid || !md) {
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    /* P1-3 (1.1.15): Wait for WindowServer's in-flight GPU write when shared VRAM was
     * marked newest at commit (valid[6] & 1), before DMA pageoff copies VRAM -> SysMem. */
    volatile unsigned short *valid = *(unsigned short *volatile *)(r + kNvResValid);
    if (valid && (valid[6] & 1u)) {
        lsSurfWaitReady(sid);
    }
    uint32_t timedOut = 0;
    IOReturn ret = gLsAccel->pageoffSurface(sid, 0u, md, (uint32_t)md->getLength(), &timedOut);
    if (ret == kIOReturnNotFound) {
        /* Not a shared-VRAM surface: standard family pageoff fallback */
        lsCopyDirtyClearLocked(sid);
        IOAccelResource2::pageoff(ev, a1, out, a3);
        return;
    }
    if (ret == kIOReturnSuccess) {
        valid = *(unsigned short *volatile *)(r + kNvResValid);
        if (valid) valid[0] |= 1u;
        lsCopyDirtyClearLocked(sid);
        /* 1.1.22 Stage 2 (bit 1 = 2): SysMem now holds bit-exact pixels; reclaim High VRAM if orphan
         * (refcount==1 && fences retired && High VRAM >= watermark). Active textures return -EBUSY. */
        if ((gLsAccelOrphanUnpin & 2) && !gLsAccelOrphanUnpinBootOff && fSharedSurfId) {
            IOReturn ur = gLsAccel->unpinSharedSurfEx(
                sid, 0u,
                LS_DRM_UNPIN_FLAG_ORPHAN_ONLY | LS_DRM_UNPIN_FLAG_CHECK_WATERMARK);
            if (ur == kIOReturnSuccess) {
                if (valid) valid[6] &= (unsigned short)~1u;
                OSAddAtomic64(1, &gCntPageoffUnpinOk);
            } else if (ur == kIOReturnBusy) {
                OSAddAtomic64(1, &gCntPageoffUnpinBusy);
            }
        }
        SInt64 n = OSAddAtomic64(1, &gCntPageoffOk);
        if (n < 8 || (n & 1023) == 0) {
            LSACCEL_LOG("surfshare pageoff: surf=0x%x %llu B -> OK (ok=%lld fail=%lld)",
                        sid, (unsigned long long)md->getLength(), (long long)(n + 1), (long long)gCntPageoffFail);
        }
        if (out) *out = true;
    } else {
        SInt64 nf = OSAddAtomic64(1, &gCntPageoffFail);
        if (nf < 8 || (nf & 1023) == 0) {
            LSACCEL_ERR("surfshare pageoff: surf=0x%x %llu B -> ERR 0x%x timedOut=%u (ok=%lld fail=%lld)",
                        sid, (unsigned long long)md->getLength(), (unsigned)ret, timedOut,
                        (long long)gCntPageoffOk, (long long)(nf + 1));
        }
        if (out) *out = false;
    }
}

bool LsVkDisplayMachine::displayModeDidChange() {
    static SInt32 sDmLogs = 0;
    if (gLsAccel) {
        gLsAccel->enableAccelerator();
        if (OSIncrementAtomic(&sDmLogs) < 8) {
            gLsAccel->reportPipeGates("displayModeDidChange");
        }
    }
    return true;
}

IOAccelMemory *LsVkDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res) {
    LsVkAccel *a = fAccel ? fAccel : gLsAccel;
    if (!a || !res) {
        LSACCEL_ERR("initFramebufferResource(idx=%u): no accel/res", index);
        return nullptr;
    }
    /* IOAccelDisplayPipe+0x98 holds the IOFramebuffer* bound to this pipe (nvrm-accel.cpp:658) */
    IOService *fb = *(IOService *const volatile *)((const uint8_t *)this + 0x98u);
    LsGopScanoutInfo q {};
    IOReturn ret = a->queryScanout(fb, &q);
    if (ret != kIOReturnSuccess || !q.phys || !q.bytes) {
        LSACCEL_ERR("initFramebufferResource(idx=%u fb=%p): queryScanout failed (0x%x phys=0x%llx bytes=%llu)",
                    index, fb, (unsigned)ret, (unsigned long long)q.phys, (unsigned long long)q.bytes);
        return nullptr;
    }
    OSObject *o = a->createVidMemory(nullptr, res, q.bytes, nullptr);
    LsVkVidMemory *m = OSDynamicCast(LsVkVidMemory, o);
    if (!m) {
        LSACCEL_ERR("initFramebufferResource(idx=%u): createVidMemory returned %p", index, o);
        if (o) o->release();
        return nullptr;
    }
    m->fScanout = true;
    m->fPhys    = q.phys;
    m->fBytes   = q.bytes;
    *(volatile uint64_t *)((uint8_t *)m + kNvVidMemPhysOff) = q.phys;
    LSACCEL_LOG("initFramebufferResource(idx=%u fb=%p): scanout vidmem %p phys=0x%llx %ux%u pitch=%u (%llu B)",
                index, fb, m, (unsigned long long)q.phys, q.width, q.height, q.pitch, (unsigned long long)q.bytes);
    return (IOAccelMemory *)m;
}

/* Ensure IOSurface SysMem holds the newest pixels before CPU-fallback presentation
 * (e.g., 10-bit l10r login/lock screen on 8-bit scanout, BGRA on 10-bit scanout, RGhA HDR,
 * or pitch mismatch).
 *
 * 1.1.18 Zero-lsFamLock protocol (eliminates AB-BA lock inversion proven in KDK 26.7.3_25G342):
 *   - IOAccelDisplayPipeUserClient2::transactionEnd holds lsFamLock (accel+0x88) while blocking
 *     on pipe->fWorkLoop, whereas performTransaction() runs INSIDE pipe->fWorkLoop.
 *   - Therefore performTransaction() MUST NEVER touch lsFamLock.
 *   - Phase 1 (<20 ns under leaf gCopyDirtyLock): check gCopyDirty for (sid, curSeed) -> genBefore.
 *     Not dirty or CPU seed advanced -> return true immediately (0 locks, 0 DMA).
 *   - Phase 2 (unlocked): call a->pageoffSurface(sid, 0, md, len) directly (lsSurfWaitReady()
 *     already completed in performTransaction).
 *   - Phase 3 (<20 ns under leaf gCopyDirtyLock): clear sid ONLY if gen == genBefore (if a
 *     concurrent newer SURF_DIRTY arrived during DMA, sid stays dirty for the next frame). */
static bool lsAccelSurfCopyReady(LsVkAccel *a, IOSurface *s, IOMemoryDescriptor *md, uint32_t *heldCount) {
    if (!gLsAccelCopyPageoff || !a || !s || !md || !a->hasDRMBlit()) {
        if (heldCount) *heldCount = 0u;
        return true;
    }
    const uint32_t sid = s->getSurfaceID();
    if (!sid) {
        if (heldCount) *heldCount = 0u;
        return true;
    }

    uint32_t genBefore = 0u;
    const enum LsCopyPageoffAction act = lsCopyDirtyCheckLocked(sid, s->getLockSeed(), &genBefore);
    if (act == LS_CP_ALREADY_READY) {
        if (heldCount) *heldCount = 0u;
        return true;
    }

    uint32_t timedOut = 0;
    const IOReturn ret = a->pageoffSurface(sid, 0u, md, (uint32_t)md->getLength(), &timedOut);
    enum LsCopyPageoffOutcome outcome = LS_CPO_ERROR;
    if (ret == kIOReturnSuccess) {
        __sync_synchronize();
        lsCopyDirtyClearIfGenLocked(sid, genBefore);
        OSAddAtomic64(1, &gCntPageoffOk);
        SInt64 n = OSAddAtomic64(1, &gCntCopyPageoffOk);
        if (n < 8 || (n & 1023) == 0) {
            LSACCEL_LOG("copy-fallback pageoff: surf=0x%x %llu B -> OK (ok=%lld skip=%lld lock_miss=%lld nf=%lld)",
                        sid, (unsigned long long)md->getLength(), (long long)(n + 1),
                        (long long)gCntCopyPageoffSkip, (long long)gCntCopyPageoffLockMiss,
                        (long long)gCntCopyPageoffNotFound);
        }
        outcome = LS_CPO_OK;
    } else if (ret == kIOReturnNotFound) {
        lsCopyDirtyClearIfGenLocked(sid, genBefore);
        OSAddAtomic64(1, &gCntCopyPageoffNotFound);
        outcome = LS_CPO_NOT_FOUND;
    } else {
        SInt64 nf = OSAddAtomic64(1, &gCntPageoffFail);
        if (nf < 8 || (nf & 1023) == 0) {
            LSACCEL_ERR("copy-fallback pageoff: surf=0x%x %llu B -> ERR 0x%x timedOut=%u (ok=%lld fail=%lld)",
                        sid, (unsigned long long)md->getLength(), (unsigned)ret, timedOut,
                        (long long)gCntPageoffOk, (long long)(nf + 1));
        }
        outcome = LS_CPO_ERROR;
    }

    if (lsCopyPageoffStep(lsCopyPageoffReadyFromOutcome(outcome), heldCount, LS_COPY_PAGEOFF_MAX_HELD)) {
        return true;
    }
    OSAddAtomic64(1, &gCntCopyPageoffSkip);
    return false;
}

IOReturn LsVkDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *txn) {
    static SInt32 sTxLogs = 0;
    if (!gLsAccelFb) return kIOReturnUnsupported;
    if (!txn) { OSAddAtomic64(1, &gCntFramesFail); return kIOReturnBadArgument; }
    LsVkAccel *a = fAccel ? fAccel : gLsAccel;
    if (!a) { OSAddAtomic64(1, &gCntFramesFail); return kIOReturnNotAttached; }

    IOSurface *s = txn->getPlaneIOSurface(0, 0);
    if (!s) {
        if (OSIncrementAtomic(&sTxLogs) < 6) LSACCEL_LOG("performTransaction: empty plane 0 (no IOSurface)");
        return kIOReturnSuccess; /* empty cursor/blank transaction */
    }

    const uint32_t fmt = s->getPixelFormat();
    const bool from10  = (fmt == NV_IOP_FMT_L10R);
    if (fmt != NV_IOP_FMT_BGRA && !from10 && fmt != NV_IOP_FMT_RGHA) {
        SInt64 nf = OSAddAtomic64(1, &gCntFramesFail);
        if (nf < 6) LSACCEL_ERR("performTransaction: unsupported fmt=0x%08x id=0x%x", fmt, s->getSurfaceID());
        return kIOReturnUnsupported;
    }
    const uint64_t bpp = NV_IOP_BYTES_PER_PIXEL(fmt);
    const uint64_t W = s->getWidth(), H = s->getHeight(), P = s->getBytesPerRow();
    if (!W || !H || P < bpp * W || (P & 3) || W > 16384 || H > 16384) {
        SInt64 nf = OSAddAtomic64(1, &gCntFramesFail);
        if (nf < 6) LSACCEL_ERR("performTransaction: bad geom %llux%llu P=%llu fmt=0x%08x", W, H, P, fmt);
        return kIOReturnBadArgument;
    }
    IOMemoryDescriptor *md = s->getMemoryDescriptor();
    if (!md) {
        SInt64 nf = OSAddAtomic64(1, &gCntFramesFail);
        if (nf < 6) LSACCEL_ERR("performTransaction: no MemoryDescriptor for surf 0x%x", s->getSurfaceID());
        return kIOReturnNoMemory;
    }
    IOService *fb = *(IOService *const volatile *)((const uint8_t *)this + 0x98u);
    LsGopScanoutInfo q {};
    if (a->queryScanout(fb, &q) != kIOReturnSuccess || !q.kva || q.width != W || q.height != H || q.pitch < 4u * W) {
        SInt64 nf = OSAddAtomic64(1, &gCntFramesFail);
        if (nf < 6) LSACCEL_ERR("performTransaction: scanout mismatch/not-ready (fb=%p surf %llux%llu fmt=0x%08x vs gop %ux%u kva=%p)",
                                fb, W, H, fmt, q.width, q.height, q.kva);
        return kIOReturnNotReady;
    }

    const bool useFlip = (gLsAccelFlip != 0 && q.flip_ready != 0 && q.kva_back != nullptr);
    const uint32_t targetIdx = useFlip ? (fBackIdx & 1u) : 0u;
    volatile uint32_t *dst = (volatile uint32_t *)((targetIdx == 1u) ? q.kva_back : q.kva);
    const uint64_t flipOff = (targetIdx == 1u) ? q.back_off : q.front_off;

    /* Ensure the previous hardware VSync flip has latched before DMA/CPU writes to targetIdx,
     * so we never overwrite a buffer that is still being scanned out (prevents horizontal tearing). */
    if (useFlip) a->waitFlipReady(fb);

    /* P1-3 (1.1.15): Wait for WindowServer's GPU composite on this IOSurface before HW-BLIT or
     * CPU copy reads it (commitAndWaitUntilSubmitted returned via waitUntilScheduled). */
    lsSurfWaitReady(s->getSurfaceID());

    /* Stage 5 fast path: 7G100 hardware DMA raw_blit (IOSurface sysmem -> BAR0 scanout)
     * Zero CPU surface map, zero CPU shadow diff, zero CPU WC pixel copy!
     * Exact pixel-layout match:
     *   - 8-bit scanout  (X8R8G8B8)    <-> BGRA
     *   - 10-bit scanout (X2R10G10B10) <-> l10r (ARGB2101010) */
    const bool dst30 = (q.scanout_30bit != 0u);
    const bool rawMatch = dst30 ? (fmt == NV_IOP_FMT_L10R) : (fmt == NV_IOP_FMT_BGRA);
    if (gLsAccelHwBlit != 0 && rawMatch && P == q.pitch && a->hasDRMBlit()) {
        uint64_t frameBytes = H * P;
        if (frameBytes > 0 && frameBytes <= 0x04000000ULL) {
            IOReturn br = a->blitSurface(s->getSurfaceID(), s->getLockSeed(), md, flipOff, (uint32_t)frameBytes);
            if (br == kIOReturnSuccess) {
                fShadow[0].valid = 0;
                fShadow[1].valid = 0;
                if (useFlip) {
                    if (a->flipScanout(fb, flipOff) == kIOReturnSuccess) {
                        fBackIdx = targetIdx ^ 1u;
                        OSAddAtomic64(1, &gCntFlips);
                    }
                }
                OSAddAtomic64(1, &gCntHwBlits);
                OSAddAtomic64(1, &gCntFramesOk);
                if (!fFirstLogged) {
                    fFirstLogged = true;
                    LSACCEL_LOG("LsVkDisplayPipe: first frame presented (HW-BLIT) fb=%p phys=0x%llx %ux%u off=0x%llx flip=%d",
                                fb, (unsigned long long)q.phys, (unsigned)W, (unsigned)H,
                                (unsigned long long)flipOff, useFlip ? 1 : 0);
                }
                return kIOReturnSuccess;
            }
        }
    }

    if (!lsAccelSurfCopyReady(a, s, md, &fCopyHeld)) {
        return kIOReturnSuccess; /* hold previous frame while shared VRAM pageoff catches up */
    }

    const volatile uint32_t *src = (const volatile uint32_t *)mapSurface(s->getSurfaceID(), md, H * P);
    if (!src) {
        SInt64 nf = OSAddAtomic64(1, &gCntFramesFail);
        if (nf < 6) LSACCEL_ERR("performTransaction: mapSurface failed for surf 0x%x (%llux%llu P=%llu mdLen=%llu)",
                                s->getSurfaceID(), W, H, P, (unsigned long long)md->getLength());
        return kIOReturnVMError;
    }

    if (!dst30 && (fmt == NV_IOP_FMT_BGRA || from10)) {
        struct nmh_shadow *sh = ensureShadow(targetIdx, (uint32_t)W, (uint32_t)H);
        if (sh) {
            struct nmh_stats st {};
            if (nmh_present(sh, src, (uint32_t)W, (uint32_t)H, (uint32_t)P, from10 ? 1 : 0, dst, q.pitch, &st) == 0) {
                if (useFlip) {
                    __sync_synchronize(); /* flush WC writes before hardware flip */
                    if (a->flipScanout(fb, flipOff) == kIOReturnSuccess) {
                        fBackIdx = targetIdx ^ 1u;
                        OSAddAtomic64(1, &gCntFlips);
                    }
                }
                OSAddAtomic64(st.words, &gCntWordsWritten);
                OSAddAtomic64((SInt64)((W * H) - st.words), &gCntWordsSkipped);
                OSAddAtomic64(1, &gCntFramesOk);
                if (!fFirstLogged) {
                    fFirstLogged = true;
                    LSACCEL_LOG("LsVkDisplayPipe: first frame presented fb=%p phys=0x%llx %ux%u fmt=0x%08x rows=%u words=%u flip=%d",
                                fb, (unsigned long long)q.phys, (unsigned)W, (unsigned)H, fmt, st.rows, st.words, useFlip ? 1 : 0);
                }
                return kIOReturnSuccess;
            }
        }
    }
    /* Converted copy path (30-bit X2R10G10B10 widening/passthrough, HDR RGhA, or shadow fallback) */
    const uint32_t spr = (uint32_t)(P / 4), dpr = q.pitch / 4;
    if (dst30) {
        fShadow[0].valid = 0;
        fShadow[1].valid = 0;
        for (uint32_t y = 0; y < (uint32_t)H; y++) {
            ls_convert_row_x2r10g10b10(dst + (size_t)y * dpr, src + (size_t)y * spr, (uint32_t)W, fmt);
        }
    } else {
        for (uint32_t y = 0; y < (uint32_t)H; y++) {
            (void)nv_iop_convert_row(dst + (size_t)y * dpr, src + (size_t)y * spr, (uint32_t)W, fmt, 0);
        }
    }
    if (useFlip) {
        __sync_synchronize();
        if (a->flipScanout(fb, flipOff) == kIOReturnSuccess) {
            fBackIdx = targetIdx ^ 1u;
            OSAddAtomic64(1, &gCntFlips);
        }
    }
    OSAddAtomic64((SInt64)(W * H), &gCntWordsWritten);
    SInt64 ok = OSAddAtomic64(1, &gCntFramesOk);
    if (ok == 0) LSACCEL_LOG("LsVkDisplayPipe: first frame presented (fallback) %ux%u fmt=0x%08x flip=%d",
                             (unsigned)W, (unsigned)H, fmt, useFlip ? 1 : 0);
    return kIOReturnSuccess;
}

static int lsaccelfb_sysctl SYSCTL_HANDLER_ARGS {
    int v = gLsAccelFb;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    gLsAccelFb = v ? 1 : 0;
    if (gLsAccel) {
        if (gLsAccelFb) {
            gLsAccel->armDisplayPipe();
            gLsAccel->setDisplayPipeCapabilities(true);
        } else {
            gLsAccel->setDisplayPipeCapabilities(false);
        }
    }
    return 0;
}

static int lssurfgpu_sysctl SYSCTL_HANDLER_ARGS {
    int v = gSurfGpuOn;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    const int next = v ? 1 : 0;
    gSurfGpuOn = next;
    if (!next && gSurfPendLock) {
        IOLockLock(gSurfPendLock);
        lsSurfPendClearAll(&gSurfPend);
        IOLockWakeup(gSurfPendLock, &gSurfPend, false);
        IOLockUnlock(gSurfPendLock);
    }
    return 0;
}

static int lsorphanunpin_sysctl SYSCTL_HANDLER_ARGS {
    int v = gLsAccelOrphanUnpin;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (gLsAccelOrphanUnpinBootOff) {
        gLsAccelOrphanUnpin = 0;
        return 0;
    }
    gLsAccelOrphanUnpin = v & 0x7;
    return 0;
}
