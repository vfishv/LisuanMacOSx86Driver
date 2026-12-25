/*
 * lsdrm.cpp - Stage 1B Render-Only macOS 15 DRM kext (v1.1.0) for Lisuan 7G100 (4c54:5006).
 *
 * Character device / devfs / matching framework adapted from NullMoth nvidia-macos-driver
 * (kexts/NMDRM/nmdrm.cpp, kexts/NMGopFB/gopfb.cpp):
 *   Author: NullMoth Systems (Copyright (c) 2026 NullMoth Systems)
 *   License: PolyForm Noncommercial 1.0.0 (personal / research use only)
 *
 * Render core & hardware primitives ported from Lisuan Linux KMD
 * (lisuangpu-dkms-262.2.0.56, Dual MIT/GPLv2) and verified bit-for-bit against
 * official gf_hw_misc.o & gf_hw_cmds.o.
 *
 * Safety invariants (Stage 1B approval checklist):
 *   - ZERO display / CRTC / PLNS / PLL register writes.
 *   - Bottom 32 MiB of BAR0 VRAM [0 .. 32 MiB) permanently reserved for EFI GOP.
 *   - Lazy hardware init: ZERO MMIO writes during boot or RO enumeration; hardware
 *     init runs only on first render-mutating ioctl when `lsdrm_ro=1` is NOT set.
 *   - Boot-arg `-lsdrmoff` disables attachment completely; `lsdrm_ro=1` forces
 *     Stage 1A read-only probe mode; `lsdrm_mhb_init=1` enables optional MHB/PCIe init.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSByteOrder.h>
#include <libkern/version.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/ioccom.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

#include "../ls-vk-bridge/ls_drm_uapi.h"
#include "ls_hw_primitives.h"
#include "ls_render_core.h"
#include "ls_vpu_vcmd.h"
#include "ls_drm_blit_abi.h"
#include "ls_drm_sensors_abi.h"
#include "ls_drm_admin_abi.h"

extern "C" {
task_t current_task(void);
void   clock_get_uptime(uint64_t *result);
void   absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
void   nanoseconds_to_absolutetime(uint64_t nanoseconds, uint64_t *result);
void   clock_interval_to_deadline(uint32_t interval, uint32_t scale_factor, uint64_t *result);
void   clock_delay_until(uint64_t deadline);
}

static int       gLsDrmVerbose = 0;
static int       gS3InvisEnabled = 1;    /* 1.3.45 RW sysctl debug.lsdrm_s3_invis (1=Phase 3 CF+Invis GCE DMA save/restore, 0=Phase 2 only) */
static int       gS3PageableEnabled = 1; /* 1.3.47 RW sysctl debug.lsdrm_s3_pageable (1=default 16 MiB bounce + 4 MiB IOMallocPageable, 0=16 MiB wired direct DMA; -lss3wired / lss3pageable=0) */
#define LSDRM_ERR(fmt, ...) IOLog("LsDRM: " fmt "\n", ##__VA_ARGS__)
#define LSDRM_LOG(fmt, ...) do { if (gLsDrmVerbose) IOLog("LsDRM: " fmt "\n", ##__VA_ARGS__); } while (0)

static constexpr int      kMaxDevices               = 16;
static constexpr int      kRenderMinorBase          = 128;
static constexpr int      kMaxUserMaps              = 262144;
static constexpr int      kUmapHashBuckets          = 16384; /* power of 2; ~2.3 entries/bucket @ 38k umaps */
static constexpr uint64_t kGopReserveBytes          = 128ULL * 1024ULL * 1024ULL;
static constexpr IOOptionBits kCacheShift           = 28; /* XNU kIOMemoryBufferCacheShift */

static const char kDriverName[] = "gf";
static const char kDriverDate[] = "20261224";
static const char kDriverDesc[] = "Lisuan 7G100 macOS DRM (v1.3.72)";
#ifndef LS_GOPFB_FAULT_OFFLINE_FN
#define LS_GOPFB_FAULT_OFFLINE_FN "LsGopFBFaultOffline"
#endif
#ifndef LS_GOPFB_RESET_QUIESCE_FN
#define LS_GOPFB_RESET_QUIESCE_FN "LsGopFBResetQuiesce"
#endif

/* Lisuan KMD constants (lisuan_device.c, lisuan_drv.c, lisuan_device.h, lisuan_context.h) */
static constexpr uint32_t kHw24gLocalValue          = 0x24242424u;
static constexpr uint32_t kClusterSliceMaskDefault  = 0x00FFFFFFu;
static constexpr uint32_t kDmaBufPrivDataSize       = 0x8000u;
static constexpr uint64_t kBypassRangePcieSpaceSize = 12ULL * 1024 * 1024 * 1024;
static constexpr uint64_t kGpuPageSize              = 4096ULL;
static constexpr uint64_t kGpuHugePageSize          = 65536ULL;
static constexpr uint32_t kRegVfInfo                = 0x22f348u;
static constexpr uint32_t kRegGpcMask               = 0x22ed00u;
static constexpr uint32_t kRegFbCfg                 = 0x22cc2cu;
static constexpr uint32_t kRegMhuDisableMask        = 0x0101a8u;
static constexpr uint64_t kMinMmioLen               = 0x230000ULL;
static constexpr uint64_t kMinSpiMmioLen            = 0x272000ULL;

/* ---- Kernel ls_hw_ops callbacks for ls_hw_primitives & ls_render_core ---- */
static uint32_t k_mmio_r32(const volatile uint8_t *addr) {
    return OSReadLittleInt32((const void *)addr, 0);
}
static void k_mmio_w32(volatile uint8_t *addr, uint32_t val) {
    OSWriteLittleInt32((void *)addr, 0, val);
}
static void *k_zalloc(size_t sz) {
    size_t total = sz + 16;
    uint8_t *raw = (uint8_t *)IOMalloc(total);
    if (!raw) return nullptr;
    bzero(raw, total);
    *(uint64_t *)raw = (uint64_t)total;
    return raw + 16;
}
static void k_zfree(void *ptr) {
    if (!ptr) return;
    uint8_t *raw = (uint8_t *)ptr - 16;
    size_t total = (size_t)(*(uint64_t *)raw);
    IOFree(raw, total);
}
static int k_copyin(uint64_t uaddr, void *kdst, size_t len) {
    return copyin((user_addr_t)uaddr, kdst, len);
}
static int k_copyout(const void *ksrc, uint64_t uaddr, size_t len) {
    return copyout(ksrc, (user_addr_t)uaddr, len);
}
static void k_udelay(uint32_t us) {
    IODelay(us);
}
static void k_msleep(uint32_t ms) {
    IOSleep(ms);
}
static void k_usleep_subms(uint32_t us) {
    uint64_t dl = 0;
    clock_interval_to_deadline(us ? us : 1u, kMicrosecondScale, &dl);
    clock_delay_until(dl);
}
static uint64_t k_now_ns(void) {
    uint64_t ab = 0, ns = 0;
    clock_get_uptime(&ab);
    absolutetime_to_nanoseconds(ab, &ns);
    return ns;
}
static void *k_sysmem_alloc(uint64_t size, void **cpu_ptr_out) {
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, (vm_size_t)size, 4096);
    if (!md) return nullptr;
    if (md->prepare() != kIOReturnSuccess) { md->release(); return nullptr; }
    void *kva = md->getBytesNoCopy();
    if (kva) bzero(kva, (size_t)size);
    if (cpu_ptr_out) *cpu_ptr_out = kva;
    return (void *)md;
}
static void k_sysmem_free(void *handle) {
    auto *md = (IOBufferMemoryDescriptor *)handle;
    if (md) { md->complete(); md->release(); }
}
static uint64_t k_sysmem_page_pa(void *handle, uint64_t page_index) {
    auto *md = (IOBufferMemoryDescriptor *)handle;
    if (!md) return 0;
    IOByteCount segLen = 0;
    addr64_t pa = md->getPhysicalSegment((IOByteCount)(page_index * 4096ULL), &segLen, kIOMemoryMapperNone);
    return (uint64_t)pa;
}

struct UserBoMap {
    bool         used;
    uint32_t     boHandle;
    task_t       task;
    uint64_t     uaddr;
    IOMemoryMap *map;
    int          nextBo;   /* hash chain by (task, boHandle) when used; freelist next when !used */
    int          nextAddr; /* hash chain by (task, uaddr) when used */
};

static constexpr size_t kUserMapsBytes    = sizeof(UserBoMap) * (size_t)kMaxUserMaps;
static constexpr size_t kUmapBucketsBytes = sizeof(int) * (size_t)kUmapHashBuckets;
static constexpr int    kMaxTaskRefs      = 256;

struct TaskRef {
    task_t task;
    int    refs;
};

static constexpr int kMaxScanoutSurfs = 16;

struct ScanoutPtCache {
    bool     valid;
    uint64_t gpuVa;
    uint64_t bytes;
    uint64_t pa0;
};

struct ScanoutVramSurf {
    bool           used;
    uint32_t       surfaceId;
    uint64_t       ownerId;
    uint64_t       gpuVa;
    uint64_t       vramOff;
    uint64_t       bytes;
    uint32_t       surfSeed;
    bool           hasSeed;
    uint8_t        ptNext;
    ScanoutPtCache ptCache[2];
};

static inline void lsdrm_clear_vram_surf_locked(ScanoutVramSurf &e) {
    e.used = false;
    e.gpuVa = 0;
    e.ptNext = 0;
    bzero(e.ptCache, sizeof(e.ptCache));
}

class LsDRMDevice;

struct LsDRMSlot {
    bool             used;
    bool             gone;
    bool             suspended;
    bool             faulted;
    bool             readOnly;
    bool             boostCap;
    bool             initMhbPci;
    bool             hwInited;
    uint32_t         consecResetFails;
    uint32_t         resetBurstCount;
    uint64_t         resetBurstStartNs;
    LsDRMDevice     *dev;
    ls_drm_pciinfo   pci;
    ls_adapter_info  cardInfo;
    char             unique[32];
    void            *cardNode;
    void            *renderNode;
    uint64_t         bar0Phys;
    uint64_t         visualVram;
    uint64_t         totalVram;
    uint32_t         mhuDisableMask;
    IOMemoryMap     *bar0Map;
    IOMemoryMap     *bar2Map;
    ls_render_dev   *rdev;
    ls_vpu_state    *vpu;
    uint64_t         vpuDecOff;
    uint64_t         vpuEncOff;
    uint32_t         nextSyncobj;
    uint32_t         csLogCount;
    uint32_t         umapFullLogs;
    uint32_t         oomLogCount;
    int              umapHighWater;
    int              umapCount;
    int              umapFreeHead;
    UserBoMap       *umaps;
    int             *umapBoBuckets;
    int             *umapAddrBuckets;
    TaskRef          taskRefs[kMaxTaskRefs];
    uint32_t         scanoutSurfIds[kMaxScanoutSurfs];
    int              scanoutSurfCursor;
    ScanoutVramSurf  vramSurfs[kMaxScanoutSurfs];
    IOService       *accelSvc;
    /* 1.3.23 Pre-init VBIOS MMIO snapshot (captured before ls_render_hw_init writes a single bit) */
    bool             preSnapValid;
    uint32_t         preSys1a8;
    uint32_t         preMhb34[6];
    uint32_t         preMhb140[6];
    uint32_t         preDmc1c[6];
    /* 1.3.68 Read-only cached MCU SRAM metadata & Mailbox 0x00080241 GDDR6 MR8 info */
    char             mcuFwVersion[32];
    char             mcuBuildTime[32];
    uint32_t         mcuFmMemCode;
    uint32_t         mcuMboxWords[6];
    int              mcuMboxRc;
    bool             mcuMboxQueried;
};

/* Strict global lock hierarchy (zero ABBA cycles):
 *   gMailboxLock -> gVpuDecLock -> gVpuEncLock -> gLock -> gFenceWaitLock */
static LsDRMSlot gSlots[kMaxDevices];
static IOLock   *gLock = nullptr;
static IOLock   *gMailboxLock = nullptr;
static IOLock   *gVpuDecLock = nullptr;
static IOLock   *gVpuEncLock = nullptr;
static IOLock   *gFenceWaitLock = nullptr;
static int       gFenceWaitChan = 0;
static int       gMajor = -1;
static SInt32    gOpenCount = 0;
static int       gZeroCopyEnabled     = 1; /* default 1 in 1.3.18 (ping-pong+restore+seed coherence verified); -lszerocopyoff / sysctl 0/1 */
static uint32_t  gZeroCopyBlits       = 0; /* RO sysctl debug.lsdrm_zc_blits */
static uint32_t  gZeroCopyTiledBlits  = 0; /* RO sysctl debug.lsdrm_zc_blits_tiled (1.3.48 Ring1 GCE 2D detile shared->BAR0) */
static uint32_t  gZeroCopySeedDrops   = 0; /* RO sysctl debug.lsdrm_zc_seed_drops (stale VRAM caught by IOSurface seed) */
static uint32_t  gZeroCopyUnpublishes = 0; /* RO sysctl debug.lsdrm_zc_unpublishes */
static int       gGceBlitEnabled      = 1; /* RW sysctl debug.lsdrm_gce_blit (1=Ring1 RB_INDEX_GCE bypass blit, 0=Ring0 fallback) */
static int       gGceBootOff          = 0; /* set by boot-arg -lsgceoff */
static int       gCfEnabled           = 1; /* RW sysctl debug.lsdrm_cf_enable (1.3.25 default ON; -lscfoff & live RW 0/1) */
static int       gCfBootOff           = 0; /* set by boot-arg -lscfoff */
static int       gHugePageEnabled     = 1; /* RW sysctl debug.lsdrm_huge_page (1.3.26 default ON; -lsnohugepage & live RW 0/1) */
static int       gHugePageBootOff     = 0; /* set by boot-arg -lsnohugepage */
static int       gBoostLockEnabled    = 0; /* RW sysctl debug.lsdrm_boost (1.3.27 default OFF; lsboost=1 / -lsboostoff) */
static int       gBoostBootOff        = 0; /* set by boot-arg -lsboostoff */
static int       gBoostCap            = 0; /* RO hardware Boost support (1.3.60: dev==0x5006 & MCU 0x00080241 out[5]&1) */
static int       gAutoBoostEnabled    = 0; /* RW sysctl debug.lsdrm_auto_boost (1.3.51 default OFF; lsautoboost=1 / -lsnoautoboost / -lsboostoff) */
static int       gAutoBoostBootOff    = 0; /* set by boot-arg -lsnoautoboost or -lsboostoff */
static volatile SInt32 gBoostHwActive = 0; /* RO sysctl debug.lsdrm_boost_active (0=1836MHz, 1=1998MHz manual or auto) */
static uint32_t  gAutoBoostSwitches   = 0; /* RO sysctl debug.lsdrm_auto_boost_switches (cumulative auto ON/OFF transitions) */
static uint32_t  gBoostMaxTempC       = 75u; /* RW sysctl debug.lsdrm_boost_max_temp_c (1.3.62: 0=off or 55..95 C thermal ceiling, 7 C hysteresis) */
static uint32_t  gBoostThermThrottles = 0; /* RO sysctl debug.lsdrm_boost_therm_throttles (cumulative thermal auto-boost releases) */
static int       gAdminBootOff        = 0; /* set by boot-arg -lsadminoff (1.3.70 M2 kill-switch) */
static int       gFanMode             = 0; /* tracked fan policy: 0=AggrAuto, 1=QuietAuto, 2=Full100, 3=Manual */
static uint32_t  gFanManualPct        = 50u; /* tracked manual fan speed % (20..100 default, <20 requires ALLOW_LOW) */
static uint32_t  gComputeTimeoutMs    = 5000u; /* RW sysctl debug.lsdrm_compute_timeout_ms (1.3.62: 5000..60000 ms non-WS watchdog; WS locked at 5000) */
static int       gBanEnabled          = 1; /* RW sysctl debug.lsdrm_ban_enable (1.3.28 default ON; -lsnoban locks OFF) */
static int       gBanBootOff          = 0; /* set by boot-arg -lsnoban */
static uint32_t  gBanThreshold        = 1; /* RW sysctl debug.lsdrm_ban_threshold (1..16, default 1 hang -> ban) */
static int       gEvictEnabled        = 1; /* RW sysctl debug.lsdrm_evict_en (1.3.53 default ON; -lsevictoff locks OFF) */
static int       gEvictBootOff        = 0; /* set by boot-arg -lsevictoff */
static uint32_t  gEvictReserveMb      = 256u; /* RW sysctl debug.lsdrm_evict_reserve_mb (High VRAM reserve for WindowServer/surfshare) */
static int       gVramBestFitEnabled  = 1; /* RW sysctl debug.lsdrm_vram_bestfit (1.3.63 Scheme B default ON; -lsbestfitoff locks OFF) */
static int       gVramBestFitBootOff  = 0; /* set by boot-arg -lsbestfitoff */
static int       gVramSgEnabled       = 1; /* RW sysctl debug.lsdrm_vram_sg (1.3.63 Scheme C 64K SG default ON; -lsvramsgoff locks OFF) */
static int       gVramSgBootOff       = 0; /* set by boot-arg -lsvramsgoff */
static int64_t   gCfProbeAddr         = -1; /* RW sysctl debug.lsdrm_cf_probe_addr (-1=auto cf_vram_off, >=0 exact VRAM off) */
static int       gCfProbeGl2          = 0;  /* RW sysctl debug.lsdrm_cf_probe_gl2 (0=direct GCE DRAM, 1=pre-GL2-flush 0xb7851004) */
static int64_t   gMmioDumpAddr        = 0x18000; /* RW sysctl debug.lsdrm_mmio_addr (4B-aligned BAR2 RO dump offset) */
static uint32_t  gPubCacheHits        = 0; /* RO sysctl debug.lsdrm_pub_cache_hits (SURF_PUBLISH ping-pong PT cache hits) */
static uint32_t  gPubCacheMisses      = 0; /* RO sysctl debug.lsdrm_pub_cache_misses (SURF_PUBLISH PT cache misses -> PT walk) */
static uint32_t  gPubCacheInvs        = 0; /* RO sysctl debug.lsdrm_pub_cache_invs (exact VA-range overlap PT cache invalidations) */
static int       gSurfShareEnabled = 1; /* RW sysctl debug.lsdrm_surfshare (1.3.36 default 1; -lssurfshareoff locks OFF, live RW 0/1) */
static int       gSurfShareTiledEnabled = 1; /* RW sysctl debug.lsdrm_surfshare_tiled (1=2D Tiled + Ring1 GCE detile, 0=Linear) */
static int       gSurfShareBootOff = 0; /* set by boot-arg -lssurfshareoff */
static uint32_t  gPageoffBlits     = 0; /* RO sysctl debug.lsdrm_pageoffs */
static uint32_t  gSurfUnpins       = 0; /* RO sysctl debug.lsdrm_unpins */
static uint32_t  gOrphanReclaimHiMb = 4096u; /* RW sysctl debug.lsdrm_orphan_reclaim_hi_mb (1.3.58: High-VRAM MiB threshold for watermarked orphan reclaim; 0=always) */
static uint32_t  gOrphanHiSkips     = 0;     /* RO sysctl debug.lsdrm_orphan_hi_skips (orphans kept warm below watermark) */
static int       gFastWaitEnabled    = 1; /* RW sysctl debug.lsdrm_fastwait (1=adaptive 200us+sub-ms, 0=legacy 100us+IOSleep(1)) */
static uint32_t  gWaitSpinHits       = 0; /* RO sysctl debug.lsdrm_wait_spin */
static uint32_t  gWaitUsHits         = 0; /* RO sysctl debug.lsdrm_wait_us */
static uint32_t  gWaitMsHits         = 0; /* RO sysctl debug.lsdrm_wait_ms */
/* 1.3.29/1.3.30/1.3.32 PCIe MSI Fence (Vector 0) + Misc (Vector 1: MHB PF / Thermal / opt-in DPE):
 * default ON (debug.lsdrm_irq_wait=1), live RW toggle to 0 for polling fallback, -lsnoirq / -lsnomiscirq
 * boot-arg kill switches, independent Vector 0/1 storm guards, and VPU VCMD 0x3c000000 always masked. */
static int       gIrqBootOff         = 0; /* set by boot-arg -lsnoirq */
static int       gIrqMiscBootOff     = 0; /* set by boot-arg -lsnomiscirq (force 1.3.31 1-vec mode) */
static int       gIrqDpeBootOff      = 0; /* set by boot-arg -lsnodpeirq (lock DPE VSync/HPD OFF) */
static int       gMsiVecNum          = 0; /* RO sysctl debug.lsdrm_msi_vecs (0/1/2) */
static int       gIrqWaitEnabled     = 1; /* RW sysctl debug.lsdrm_irq_wait (1.3.30 default 1=MSI wakeup, 0=count-only) */
static uint32_t  gIrqSpinUs          = 20u; /* RW sysctl debug.lsdrm_irq_spin_us (1.3.48 default 20 us Stage 1 spin when MSI active; 0..200) */
static int       gIrqActive          = 0; /* RO sysctl debug.lsdrm_irq_active (1=HW MSI armed) */
static uint32_t  gIrqCount           = 0; /* RO sysctl debug.lsdrm_irq_count (total non-spurious HW IRQs) */
static uint32_t  gIrqPhbCount        = 0; /* RO sysctl debug.lsdrm_irq_phb (Phb 0x10 fence IRQs) */
static uint32_t  gIrqSpuriousCount   = 0; /* RO sysctl debug.lsdrm_irq_spurious (s1==0 && s2==0 IRQs on Vec0) */
static int       gIrqStormTripped    = 0; /* RO sysctl debug.lsdrm_irq_storm (0=ok, 1=spurious, 2=rate) */
static uint32_t  gIrqMiscCount       = 0; /* RO sysctl debug.lsdrm_irq_misc (Vector 1 non-spurious IRQs) */
static uint32_t  gIrqMiscSpurious    = 0; /* RO sysctl debug.lsdrm_irq_misc_spurious (Vector 1 spurious IRQs) */
static int       gIrqMiscStorm       = 0; /* RO sysctl debug.lsdrm_irq_misc_storm (0=ok, 1=spurious, 2=rate) */
static uint32_t  gMhbPfCount         = 0; /* RO sysctl debug.lsdrm_mhb_pf (MHB + PHB L0 page faults) */
static uint32_t  gMhbClIllCount      = 0; /* RO sysctl debug.lsdrm_mhb_cl_ill (MHB Cl_illegal faults) */
static ls_gf_mhb_fault_summary gLastMhbFault {}; /* 1.3.67 RO sysctl debug.lsdrm_mhb_last snapshot */
static uint32_t  gLastMhbValid       = 0;
static uint32_t  gIrqThermCount      = 0; /* RO sysctl debug.lsdrm_irq_therm (MCU high-temp MailBox IRQs) */
static uint32_t  gIrqDpeCount        = 0; /* RO sysctl debug.lsdrm_irq_dpe (DPE display IRQs) */
static uint32_t  gIrqDpeVsyncTotal   = 0; /* RO sysctl debug.lsdrm_irq_dpe_vsync (total DPE VSync IRQs) */
static uint32_t  gIrqDpeHpdTotal     = 0; /* RO sysctl debug.lsdrm_irq_dpe_hpd (total DPE HPD IRQs) */
static uint32_t  gIrqDpeVsyncPipe[4] = { 0, 0, 0, 0 }; /* per-pipe VSync A..D IRQ counters */
static uint32_t  gIrqDpeHpdPort[4]   = { 0, 0, 0, 0 }; /* per-port DP_A..D HPD IRQ counters */
static int       gIrqDpeSinkBound    = 0; /* RO sysctl debug.lsdrm_irq_dpe_sink (1=LsGopFB bound) */
static int       gIrqDpeHwArmed      = 0; /* 1=DPE 0xad20/0xad24 VSync+HPD bits currently enabled */
static int       gIrqDpeEnabled      = 1; /* RW sysctl debug.lsdrm_irq_dpe_en (1.3.40 default 1=unmask DPE 0x40 + VSync/HPD; -lsnodpeirq locks OFF) */
static volatile SInt32 gFenceWaiters = 0; /* live count of threads sleeping/entering MSI fence wait */
static uint32_t  gWaitIrqHits        = 0; /* RO sysctl debug.lsdrm_wait_irq (fence waits satisfied in IRQ loop) */
static uint32_t  gWaitIrqWakes       = 0; /* RO sysctl debug.lsdrm_wait_irq_wakes (THREAD_AWAKENED by MSI) */
static uint32_t  gWaitIrqTimeouts    = 0; /* RO sysctl debug.lsdrm_wait_irq_tmo (10 ms safety-cap wakeups) */
/* 1.3.31 Hardware Clock Gating (A1: 0x10768=0x01561021, 0x1076c=0x00461021; misc.dis:0x0000, lisuan_drv.c:84) */
static int       gCgEnabled          = 1; /* RW sysctl debug.lsdrm_cg (1.3.31 default 1 matching Linux; lscg=0 / -lscgoff) */
static int       gCgBootOff          = 0; /* set by boot-arg -lscgoff */
static int       gSyncobjWaitEnabled = 1; /* RW sysctl debug.lsdrm_syncobj_wait (1=real fence wait, 0=immediate-return fallback) */
static uint32_t  gSyncobjWaits       = 0; /* RO sysctl debug.lsdrm_syncobj_waits */
static uint32_t  gSyncobjTimeouts    = 0; /* RO sysctl debug.lsdrm_syncobj_timeouts */
static int       gSchedPrioEnabled   = 1; /* RW sysctl debug.lsdrm_sched_prio (1=WS priority + hw_limit, 0=1.3.15 passthrough) */
static uint32_t  gSchedHwLimit       = 4; /* RW sysctl debug.lsdrm_hw_limit (1.3.26 default 4 -> per_owner_cap=2 per lisuan_ring.c:110; 0=unlimited) */
static uint32_t  gSchedWsAppCap      = 1; /* RW sysctl debug.lsdrm_ws_app_cap (1.3.49 default 1: cap normal app to 1 in-flight Ring0 GFX job while WS active; 0=off) */
static volatile SInt32 gHighPrioWaiters = 0; /* atomic live count of WindowServer / blit submits waiting to enter Ring0 */
static volatile SInt32 gWsPid           = 0; /* cached WindowServer BSD PID for pre-lock high-priority yield */
static int       gAutoResetOnHang    = 1; /* RW sysctl debug.lsdrm_auto_reset (0/1) */
static int       gResetDpmsBootOff   = 0; /* set by boot-arg -lsresetdpmsoff */
static int       gResetDpmsEnabled   = 1; /* RW sysctl debug.lsdrm_reset_dpms (1.3.64 default 1: pause secondary CRTCs during reset) */
static uint32_t  gResetCount      = 0; /* RO sysctl debug.lsdrm_reset_count */
static uint32_t  gWakeCount       = 0; /* RO sysctl debug.lsdrm_wake_count */
/* 1.3.56/1.3.67 Dual-GPU soft-disable & single-GPU-aware fatal-fault circuit breaker */
static int       gUserDisabled        = 0; /* RW sysctl debug.lsdrm_disabled (0=active, 1=soft-disabled for dual-GPU isolation) */
static int       gFaultBreakerBootOff = 0; /* set by boot-arg -lsnofaultbreaker */
static int       gFaultBreakerEnabled = 1; /* RW sysctl debug.lsdrm_fault_breaker (0=off, 1=auto single-GPU safe, 2=strict) */
static int       gSingleGpu           = 1; /* 1.3.69 RO live sysctl debug.lsdrm_single_gpu (1=no other PCI GPU driving an online IODisplay, 0=live secondary display GPU present) */
static int       lsdrm_detect_single_gpu();
static uint32_t  gStormEvictions      = 0; /* 1.3.67 RO sysctl debug.lsdrm_storm_evictions (single-GPU reset_storm VM evictions) */
static int       gGpuFaulted          = 0; /* RO sysctl debug.lsdrm_faulted (1=hardware faulted offline) */
static uint32_t  gFaultTrips          = 0; /* RO sysctl debug.lsdrm_fault_trips */
static char      gFaultReason[64]     = "none"; /* RO sysctl debug.lsdrm_fault_reason */
/* VPU Phase 0 read-only HWID probe (VC9000D/subsys_cfg.h:57-66, VC9000E/vcx_vcmd_cfg.h:91,106) */
static uint32_t  gVpuVdec0Id      = 0; /* BAR2 + 0x50000 VCMD HWID */
static uint32_t  gVpuVdec1Id      = 0; /* BAR2 + 0x58000 VCMD HWID */
static uint32_t  gVpuVenc0Id      = 0; /* BAR2 + 0x60000 VCMD HWID */
static uint32_t  gVpuCutreeId     = 0; /* BAR2 + 0x62000 VCMD HWID */
static uint32_t  gVpuDecAsic      = 0; /* VC9000D main ASIC HWID (from init RREG cmdbuf) */
static uint32_t  gVpuEncAsic      = 0; /* VC9000E main ASIC HWID (from init RREG cmdbuf) */
static int k_vpu_get_vm_mmu(void *ctx, uint64_t owner_id, int *proc_id, uint32_t *l0_off_shr9) {
    return ls_render_get_owner_vm_mmu((ls_render_dev *)ctx, owner_id, proc_id, l0_off_shr9);
}

static uint32_t  gVpuDecJobs         = 0; /* Total completed VC9000D VCMD jobs */
static uint32_t  gVpuEncJobs         = 0; /* Total completed VC9000E VCMD jobs */
static int       gVpuFastWaitEnabled = 1; /* RW sysctl debug.lsdrm_vpu_fastwait (1=200us sub-ms, 0=legacy IOSleep(1)) */
static uint32_t  gVpuWaitSpinHits    = 0; /* RO sysctl debug.lsdrm_vpu_wait_spin */
static uint32_t  gVpuWaitUsHits      = 0; /* RO sysctl debug.lsdrm_vpu_wait_us */
static uint32_t  gVpuWaitMsHits      = 0; /* RO sysctl debug.lsdrm_vpu_wait_ms */
static uint32_t  gVpuParallelHits    = 0; /* RO sysctl debug.lsdrm_vpu_parallel (DEC & ENC executing simultaneously) */
static uint32_t  gVpuErrResets       = 0; /* RO sysctl debug.lsdrm_vpu_err_resets (1.3.50 VCMD timeout/err auto-resets) */
static uint32_t  gVpuActiveMask      = 0; /* bit0=DEC active, bit1=ENC active (atomic lock-free) */

static void k_vpu_note_wait_stage(int stage) {
    if (stage == 0)      OSIncrementAtomic((volatile SInt32 *)&gVpuWaitSpinHits);
    else if (stage == 1) OSIncrementAtomic((volatile SInt32 *)&gVpuWaitUsHits);
    else                 OSIncrementAtomic((volatile SInt32 *)&gVpuWaitMsHits);
}

static void k_vpu_log_err(const char *tag, uint32_t mmio_off, uint32_t cmdbuf_id, uint32_t irq_status, int rc) {
    uint32_t n = (uint32_t)OSIncrementAtomic((volatile SInt32 *)&gVpuErrResets) + 1u;
    if (n <= 16u || (n & (n - 1u)) == 0u) {
        LSDRM_ERR("WARNING: VPU VCMD %s error/reset #%u (mmio=0x%x id=%u irq=0x%x rc=%d)",
                  tag ? tag : "vcmd", n, mmio_off, cmdbuf_id, irq_status, rc);
    }
}

static IOPMPowerState kLsDrmPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

static void lsdrm_wake_fence_waiters(void) {
    if (!gFenceWaitLock) return;
    IOLockLock(gFenceWaitLock);
    IOLockWakeup(gFenceWaitLock, (void *)&gFenceWaitChan, false);
    IOLockUnlock(gFenceWaitLock);
}

static inline bool lsdrm_va_ranges_overlap(uint64_t a0, uint64_t alen, uint64_t b0, uint64_t blen) {
    if (alen == 0ULL || blen == 0ULL) return true;
    const uint64_t a1 = (a0 <= UINT64_MAX - alen) ? (a0 + alen) : UINT64_MAX;
    const uint64_t b1 = (b0 <= UINT64_MAX - blen) ? (b0 + blen) : UINT64_MAX;
    return (a0 < b1) && (b0 < a1);
}

/* 1.3.35 Exact VA-range invalidation hook (always called under gLock from pt_map_bo_range /
 * ls_render_release_owner / ls_render_recover_gpu_ex). Unrelated BO unmaps never evict
 * WindowServer's long-lived scanout ping-pong PT cache entries. */
static void lsdrm_on_va_invalidate_locked(void *ctx, uint64_t ownerId,
                                          uint64_t vaStart, uint64_t vaSize, int isUnmap) {
    LsDRMSlot *sl = (LsDRMSlot *)ctx;
    if (!sl) return;
    for (int i = 0; i < kMaxScanoutSurfs; i++) {
        ScanoutVramSurf &e = sl->vramSurfs[i];
        if (!e.used) continue;
        if (ownerId != 0ULL && e.ownerId != ownerId) continue;
        for (int k = 0; k < 2; k++) {
            if (!e.ptCache[k].valid) continue;
            uint64_t cLen = (e.ptCache[k].bytes + 4095ULL) & ~4095ULL;
            if (vaSize == 0ULL || lsdrm_va_ranges_overlap(e.ptCache[k].gpuVa, cLen, vaStart, vaSize)) {
                bzero(&e.ptCache[k], sizeof(e.ptCache[k]));
                gPubCacheInvs++;
            }
        }
        if (isUnmap && ownerId != 0ULL && vaSize != 0ULL && e.gpuVa != 0ULL) {
            uint64_t eLen = (e.bytes + 4095ULL) & ~4095ULL;
            if (lsdrm_va_ranges_overlap(e.gpuVa, eLen, vaStart, vaSize)) {
                lsdrm_clear_vram_surf_locked(e);
            }
        }
    }
}

static void lsdrm_arm_slot_irq_locked(LsDRMSlot &sl, uint8_t *mmio);
static void lsdrm_disarm_slot_irq_locked(LsDRMSlot &sl, uint8_t *mmio);
static void lsdrm_sync_all_auto_boost_timers();
static bool lsdrm_slot_pci_alive(const LsDRMSlot &sl);
static void lsdrm_retain_device(LsDRMDevice *dev);
static void lsdrm_release_device(LsDRMDevice *dev);
static void lsdrm_notify_device_fault_offline(LsDRMDevice *dev);
static void lsdrm_notify_device_reset_quiesce(LsDRMDevice *dev, bool enter);

/* ---- 1.3.72 Unified Global MCU Telemetry Cache + Zero-Mailbox BAR2 SRAM Sync ----
 * MCU FW v2.7.2 Task THERM (0x87F94..0x87FB4) only executes its periodic 6-diode ADC temperature
 * sample and automatic fan-PWM update when xQueueReceive times out after 1000 ms of zero THERM
 * RPC traffic. Unifying ALL kernel telemetry callers (LS_DRM_GET_TELEMETRY_FN, debug.lsdrm_sensors,
 * and Auto-Boost thermal guard) behind one gMailboxLock-protected 2100 ms minimum Mailbox interval
 * (plus a 2100 ms holdoff after fan-mode RPCs and passive BAR2 SRAM Q10 temperature/power sync)
 * guarantees Task THERM always receives uninterrupted >1000 ms idle timeouts while keeping live
 * kernel thermal/power telemetry fresh with zero Mailbox disturbance. */
static constexpr uint64_t kMcuTelemetryMinIntervalNs    = 2100000000ULL;
static constexpr uint64_t kMcuTelemetryTimeoutBackoffNs = 5000000000ULL;
static constexpr uint64_t kMcuSramFastSyncIntervalNs    = 250000000ULL;
static constexpr uint64_t kMinMcuSramTelemetryLen       = 0x090000ULL; /* BAR2 + 0x08EF84..0x08F294 */

static ls_drm_sensors_v1 gMcuSensorCache {};
static volatile uint64_t gMcuSensorNextPollNs = 0ULL;
static volatile uint64_t gMcuSramNextSyncNs   = 0ULL;
static volatile uint32_t gMcuTelAvgTempC      = 0u;
static volatile uint32_t gMcuTelMaxTempC      = 0u;
static volatile uint32_t gMcuTelFanRpm        = 0u;
static volatile uint32_t gMcuTelValidMask     = 0u;

/* Physical-range check for 6 die thermal diodes (matches Linux lsdrm_hwmon.c 930d32d):
 * rejects stale MCU mailbox SRAM (e.g. 0x20112 >> 10 == 128 C) while allowing valid partial diodes. */
static bool lsdrm_therm_is_valid(const ls_gf_therm &thr) {
    uint32_t validCnt = 0u;
    for (int k = 0; k < 6; k++) {
        if (thr.therm[k] > 124u) return false;
        if (thr.therm[k] >= 1u) validCnt++;
    }
    return validCnt > 0u;
}

static void lsdrm_holdoff_mcu_sensors_locked() {
    const uint64_t holdUntil = k_now_ns() + kMcuTelemetryMinIntervalNs;
    if (gMcuSensorNextPollNs < holdUntil) {
        gMcuSensorNextPollNs = holdUntil;
    }
}

static void lsdrm_publish_mcu_tel_scalars_locked() {
    uint32_t mask = 0u;
    uint32_t avgT = 0u;
    uint32_t maxT = 0u;
    uint32_t rpm  = 0u;
    if (gMcuSensorCache.valid_mask & LS_SENSOR_VALID_THERM) {
        uint32_t tSum = 0u, tCnt = 0u;
        bool bad = false;
        for (int k = 0; k < 6; k++) {
            uint32_t tc = gMcuSensorCache.therm[k];
            if (tc > 124u) { bad = true; break; }
            if (tc >= 1u) {
                tSum += tc;
                tCnt++;
                if (tc > maxT) maxT = tc;
            }
        }
        if (!bad && tCnt > 0u) {
            avgT = (tSum + tCnt / 2u) / tCnt;
            mask |= LS_DRM_TEL_VALID_TEMP;
        }
    }
    if ((gMcuSensorCache.valid_mask & LS_SENSOR_VALID_FAN) && gMcuSensorCache.fan_rpm <= 15000u) {
        rpm   = gMcuSensorCache.fan_rpm;
        mask |= LS_DRM_TEL_VALID_FAN;
    }
    gMcuTelAvgTempC  = avgT;
    gMcuTelMaxTempC  = maxT;
    gMcuTelFanRpm    = rpm;
    gMcuTelValidMask = mask;
}

static void lsdrm_sync_sram_therm_power_locked(uint8_t *mmio, uint64_t bar2Len, const char *fmVerOpt) {
    if (!mmio || bar2Len < kMinMcuSramTelemetryLen) return;
    char fmBuf[32];
    const char *fm = fmVerOpt;
    if (!fm || !fm[0]) {
        ls_gf_get_hw_fm_version(mmio, fmBuf);
        fmBuf[sizeof(fmBuf) - 1] = '\0';
        fm = fmBuf;
    }
    /* Passive zero-Mailbox MCU SRAM thermal/power offsets verified for FW v2.7.2 */
    if (strncmp(fm, "v2.7.2", 6) != 0) return;

    uint32_t curC[6] {};
    uint32_t maxC[6] {};
    uint32_t validCnt = 0u;
    bool badDiode = false;
    for (uint32_t k = 0u; k < 6u; k++) {
        int32_t rawCur = (int32_t)k_mmio_r32(mmio + 0x08F270u + k * 4u);
        int32_t rawMax = (int32_t)k_mmio_r32(mmio + 0x08EF84u + k * 4u);
        if (rawCur > 0) {
            uint32_t tc = (uint32_t)((rawCur + 512) >> 10);
            if (tc > 124u) {
                badDiode = true;
                break;
            }
            curC[k] = tc;
            if (tc >= 1u) validCnt++;
        } else if (rawCur < -40960) {
            badDiode = true;
            break;
        }
        if (rawMax > 0) {
            uint32_t tmax = (uint32_t)((rawMax + 512) >> 10);
            maxC[k] = (tmax <= 124u) ? tmax : 0u;
        }
    }
    if (!badDiode && validCnt > 0u) {
        for (uint32_t k = 0u; k < 6u; k++) {
            gMcuSensorCache.therm[k]     = curC[k];
            gMcuSensorCache.therm_max[k] = maxC[k];
        }
        gMcuSensorCache.hit_high_temp = k_mmio_r32(mmio + 0x08EF9Cu);
        gMcuSensorCache.valid_mask   |= LS_SENSOR_VALID_THERM;
    }

    uint32_t ptot  = k_mmio_r32(mmio + 0x08F288u);
    uint32_t pcore = k_mmio_r32(mmio + 0x08F28Cu);
    uint32_t pmem  = k_mmio_r32(mmio + 0x08F290u);
    if (ptot <= 600u && pcore <= 600u && pmem <= 600u &&
        (ptot > 0u || pcore > 0u || pmem > 0u)) {
        gMcuSensorCache.total_power_w  = ptot;
        gMcuSensorCache.engine_power_w = pcore;
        gMcuSensorCache.mem_power_w    = pmem;
        gMcuSensorCache.valid_mask    |= LS_SENSOR_VALID_POWER;
    }
    gMcuSramNextSyncNs = k_now_ns() + kMcuSramFastSyncIntervalNs;
}

/* Caller MUST hold gMailboxLock (and NOT gLock). */
static void lsdrm_refresh_mcu_sensors_locked(uint8_t *mmio, uint64_t bar2Len,
                                             const char *fmVerOpt, bool forceSram) {
    if (!mmio) return;
    const uint64_t nowNs = k_now_ns();
    bool didMailbox = false;
    if (nowNs >= gMcuSensorNextPollNs) {
        ls_gf_therm thr {};
        ls_gf_voltage vol {};
        ls_gf_module_clk clk {};
        uint32_t rpm = 0u;
        int rcThr = ls_gf_query_hw_therm(mmio, &thr);
        int rcFan = -1, rcVol = -1, rcClk = -1;

        /* If the first MCU telemetry query timed out (rc == -1), short-circuit
         * remaining 0x*2 queries instead of blocking for 4x 350 ms under gMailboxLock. */
        if (rcThr != -1) {
            rcFan = ls_gf_query_hw_therm_fan_speed(mmio, &rpm);
            rcVol = ls_gf_query_hw_voltage(mmio, &vol);
            rcClk = ls_gf_query_hw_clk(mmio, &clk);
        }

        ls_drm_sensors_v1 nextCache {};
        bool anyOk = false;

        if (rcThr == 0 && lsdrm_therm_is_valid(thr)) {
            for (int k = 0; k < 6; k++) {
                nextCache.therm[k]     = thr.therm[k];
                nextCache.therm_max[k] = (thr.therm_max_recorded[k] <= 124u)
                                       ? thr.therm_max_recorded[k] : 0u;
            }
            nextCache.hit_high_temp = thr.hit_high_temp_range;
            nextCache.valid_mask   |= LS_SENSOR_VALID_THERM;
            anyOk = true;
        }

        if (rcFan == 0 && rpm <= 15000u) {
            nextCache.fan_rpm     = rpm;
            nextCache.valid_mask |= LS_SENSOR_VALID_FAN;
            anyOk = true;
        }

        const bool volOk = (rcVol == 0) &&
            vol.engine_voltage <= 2500u && vol.soc_voltage <= 2500u &&
            (vol.engine_voltage >= 100u || vol.soc_voltage >= 100u);
        const bool pwrOk = (rcVol == 0) &&
            vol.total_power <= 600u && vol.engine_power <= 600u && vol.mem_power <= 600u &&
            (vol.total_power > 0u || vol.engine_power > 0u || vol.mem_power > 0u);
        if (volOk) {
            nextCache.engine_voltage_mv = vol.engine_voltage;
            nextCache.soc_voltage_mv    = vol.soc_voltage;
            nextCache.valid_mask       |= LS_SENSOR_VALID_VOLTAGE;
            anyOk = true;
        }
        if (pwrOk) {
            nextCache.total_power_w  = vol.total_power;
            nextCache.engine_power_w = vol.engine_power;
            nextCache.mem_power_w    = vol.mem_power;
            nextCache.valid_mask    |= LS_SENSOR_VALID_POWER;
            anyOk = true;
        }

        const bool clkOk = (rcClk == 0) &&
            clk.cgm_clk <= 5000u && clk.gl2_clk <= 5000u &&
            clk.gpc_clk <= 5000u && clk.mhb_clk <= 5000u &&
            clk.vdd0_clk <= 5000u && clk.vdd1_clk <= 5000u &&
            clk.vem_clk <= 5000u &&
            (clk.gpc_clk > 0u || clk.cgm_clk > 0u || clk.mhb_clk > 0u);
        if (clkOk) {
            nextCache.cgm_clk_mhz  = clk.cgm_clk;
            nextCache.gl2_clk_mhz  = clk.gl2_clk;
            nextCache.gpc_clk_mhz  = clk.gpc_clk;
            nextCache.vdd0_clk_mhz = clk.vdd0_clk;
            nextCache.vdd1_clk_mhz = clk.vdd1_clk;
            nextCache.vem_clk_mhz  = clk.vem_clk;
            nextCache.mhb_clk_mhz  = clk.mhb_clk;
            nextCache.valid_mask  |= LS_SENSOR_VALID_CLK;
            anyOk = true;
        }

        const bool mcuStalled = (!anyOk && rcThr == -1);
        if (mcuStalled) {
            nextCache.valid_mask |= LS_SENSOR_FLAG_MCU_TIMEOUT;
        }
        gMcuSensorCache      = nextCache;
        gMcuSensorNextPollNs = k_now_ns() + (mcuStalled ? kMcuTelemetryTimeoutBackoffNs : kMcuTelemetryMinIntervalNs);
        didMailbox           = true;
    }

    if (didMailbox || forceSram || nowNs >= gMcuSramNextSyncNs) {
        lsdrm_sync_sram_therm_power_locked(mmio, bar2Len, fmVerOpt);
        lsdrm_publish_mcu_tel_scalars_locked();
    }
}

static void lsdrm_trip_fault_locked(LsDRMSlot &sl, const char *reason, uint8_t *mmio, bool pciAlive) {
    sl.faulted = true;
    gGpuFaulted = 1;
    gFaultTrips++;
    strlcpy(gFaultReason, (reason && reason[0]) ? reason : "hw_fault", sizeof(gFaultReason));
    lsdrm_disarm_slot_irq_locked(sl, pciAlive ? mmio : nullptr);
    /* 1.3.61: Saturate all active user-mapped sync BOs to UINT64_MAX (when PCIe link is alive) and
     * retire syncobjs so libvulkan_gf.so os_wait_from_cpu (0x1796c0) cannot spin in usleep(2) for 40s. */
    uint32_t satSyncs = sl.rdev ? ls_render_fault_offline_syncs(sl.rdev, pciAlive ? 1 : 0) : 0u;
    lsdrm_wake_fence_waiters();
    LSDRM_ERR("FAULT CIRCUIT BREAKER TRIPPED #%u (reason=%s, pci_alive=%d, sat_syncs=%u) — 7G100 quarantined offline",
              gFaultTrips, gFaultReason, pciAlive ? 1 : 0, satSyncs);
}

struct LsDrmPostMhbCtx {
    LsDRMSlot *sl;
    uint8_t   *mmio;
};

static void lsdrm_post_mhb_reinit_cb(void *ctx) {
    auto *c = (LsDrmPostMhbCtx *)ctx;
    if (!c || !c->sl) return;
    if (c->sl->vpu) ls_vpu_reinit_hw(c->sl->vpu);
    if (c->mmio) lsdrm_arm_slot_irq_locked(*c->sl, c->mmio);
}

static int lsdrm_do_soft_reset(int slotIdx, const char *reason, bool banGuilty, uint32_t expectedReset) {
    if (slotIdx < 0 || slotIdx >= kMaxDevices || !gMailboxLock || !gVpuDecLock || !gVpuEncLock || !gLock) return ENXIO;
    /* 1.3.69 Refresh live single-GPU topology BEFORE taking any LsDRM lock (IORegistry walk only,
     * zero MMIO, avoids stale boot-time topology or disabled/headless PCI GPU misclassification). */
    const int liveSingleGpu = lsdrm_detect_single_gpu();
    gSingleGpu = liveSingleGpu;
    IOLockLock(gMailboxLock);
    IOLockLock(gVpuDecLock);
    IOLockLock(gVpuEncLock);
    IOLockLock(gLock);
    if (expectedReset != UINT32_MAX && gResetCount != expectedReset) {
        IOLockUnlock(gLock);
        IOLockUnlock(gVpuEncLock);
        IOLockUnlock(gVpuDecLock);
        IOLockUnlock(gMailboxLock);
        return 0; /* another thread already recovered this hang */
    }
    LsDRMSlot &sl = gSlots[slotIdx];
    int rc = 0;
    uint8_t *boostMmio = nullptr;
    LsDRMDevice *faultNotifyDev = nullptr;
    LsDRMDevice *resetQuiesceDev = nullptr;
    ls_guilty_info guilty {};
    ls_reset_diag  rdiag {};
    if (!sl.used || sl.gone || sl.readOnly || sl.suspended || sl.faulted || !sl.hwInited || !sl.rdev) {
        rc = sl.faulted ? ENODEV : EAGAIN;
    } else {
        uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen)
                      ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        const bool breakerOn = (gFaultBreakerEnabled != 0 && gFaultBreakerBootOff == 0);
        bool pciAlive = lsdrm_slot_pci_alive(sl);
        if (!pciAlive && breakerOn) {
            lsdrm_trip_fault_locked(sl, "pcie_link_lost", mmio, false);
            faultNotifyDev = sl.dev;
            if (faultNotifyDev) lsdrm_retain_device(faultNotifyDev);
            rc = -ENODEV;
        } else {
            if (mmio) lsdrm_disarm_slot_irq_locked(sl, mmio);
            /* 1.3.66: Quiesce LsGopFB cursor/flip/HPD BAR2 MMIO across DPMS-off + ls_gf_reset_hw
             * (mirrors Linux lisuan_ring.c:230-243 console_lock). Lock order: gLock -> fDpeSinkLock
             * (released immediately) -> LsGopFB leaf fHwMmioLock. */
            resetQuiesceDev = sl.dev;
            if (resetQuiesceDev) {
                lsdrm_retain_device(resetQuiesceDev);
                lsdrm_notify_device_reset_quiesce(resetQuiesceDev, true);
            }
            uint8_t activeHintMask = 0u;
            for (int ci = 0; ci < 4; ci++) {
                if (gIrqDpeVsyncPipe[ci] != 0u) activeHintMask |= (uint8_t)(1u << ci);
            }
            LsDrmPostMhbCtx postCtx { &sl, mmio };
            ls_reset_opts ropts {};
            ropts.active_crtc_hint_mask = activeHintMask;
            ropts.allow_dpms_quiesce    = (gResetDpmsBootOff == 0 && gResetDpmsEnabled != 0) ? 1u : 0u;
            ropts.verify_ring0_liveness = 1u;
            ropts.liveness_timeout_ms   = 200u;
            ropts.post_mhb_cb           = lsdrm_post_mhb_reinit_cb;
            ropts.post_mhb_ctx          = &postCtx;

            rc = ls_render_recover_gpu_v2(sl.rdev, 1, banGuilty ? 1 : 0, &ropts, &guilty, &rdiag);
            if (rc == 0) {
                sl.consecResetFails = 0;
                for (int i = 0; i < kMaxScanoutSurfs; i++) {
                    bzero(sl.vramSurfs[i].ptCache, sizeof(sl.vramSurfs[i].ptCache));
                    sl.vramSurfs[i].ptNext = 0;
                }
                gResetCount++;
                lsdrm_wake_fence_waiters();
                if (guilty.found) {
                    LSDRM_ERR("GPU soft-reset #%u complete (reason=%s, crtc=%u(act=0x%x,dpms=0x%x), ring0=%u/%u in %uus, mhb_clr=%u/%u, vpu=%d, guilty=%s[pid=%d] fence=%llu hangs=%u banned=%u exempt_ws=%u)",
                              gResetCount, reason ? reason : "manual",
                              (unsigned)rdiag.wait_vblank_crtc, (unsigned)rdiag.active_crtc_mask,
                              (unsigned)rdiag.dpms_off_mask, rdiag.ring0_head_after, rdiag.ring0_tail_after,
                              rdiag.liveness_us, rdiag.mhb_pf_cleared, rdiag.mhb_cl_cleared, sl.vpu ? 1 : 0,
                              guilty.proc_name[0] ? guilty.proc_name : "unknown", guilty.bsd_pid,
                              (unsigned long long)guilty.fence, guilty.hang_count,
                              (unsigned)guilty.banned, (unsigned)guilty.exempt_ws);
                } else {
                    LSDRM_ERR("GPU soft-reset #%u complete (reason=%s, crtc=%u(act=0x%x,dpms=0x%x), ring0=%u/%u in %uus, mhb_clr=%u/%u, vpu=%d, guilty=none)",
                              gResetCount, reason ? reason : "manual",
                              (unsigned)rdiag.wait_vblank_crtc, (unsigned)rdiag.active_crtc_mask,
                              (unsigned)rdiag.dpms_off_mask, rdiag.ring0_head_after, rdiag.ring0_tail_after,
                              rdiag.liveness_us, rdiag.mhb_pf_cleared, rdiag.mhb_cl_cleared, sl.vpu ? 1 : 0);
                }

                /* Sliding 30s reset-storm guard: >= 5 resets in 30s -> quarantine offline */
                const uint64_t nowNs = k_now_ns();
                if (sl.resetBurstStartNs == 0ULL || nowNs < sl.resetBurstStartNs ||
                    (nowNs - sl.resetBurstStartNs) > 30000000000ULL) {
                    sl.resetBurstStartNs = nowNs;
                    sl.resetBurstCount   = 1u;
                } else {
                    sl.resetBurstCount++;
                }
                if (breakerOn && sl.resetBurstCount >= 5u && (!reason || strcmp(reason, "sysctl") != 0)) {
                    const bool forceStrict = (gFaultBreakerEnabled >= 2);
                    if (!forceStrict && liveSingleGpu != 0) {
                        /* 1.3.67 Single-GPU reset_storm protection (pci_alive==1):
                         * NEVER quarantine the sole GPU offline or detach its displays via LsGopFBFaultOffline!
                         * Instead, session-ban ONLY the storm-triggering VM (including a corrupted WindowServer
                         * fd) so it gets -EIO/VK_ERROR_DEVICE_LOST and respawns fresh onto the still-live displays. */
                        int evicted = (guilty.found && sl.rdev)
                                    ? ls_render_force_ban_owner(sl.rdev, guilty.owner_id) : 0;
                        sl.resetBurstCount   = 0u;
                        sl.resetBurstStartNs = 0ULL;
                        gStormEvictions++;
                        LSDRM_ERR("SINGLE-GPU RESET STORM GUARD #%u (pci_alive=1, guilty=%s[pid=%d] exempt_ws=%u evicted=%d) — keeping sole GPU & displays online",
                                  gStormEvictions,
                                  (guilty.found && guilty.proc_name[0]) ? guilty.proc_name : "none",
                                  guilty.found ? guilty.bsd_pid : -1,
                                  guilty.found ? (unsigned)guilty.exempt_ws : 0u,
                                  evicted);
                        if (gBoostLockEnabled && !gBoostBootOff && sl.boostCap && !gUserDisabled && mmio) {
                            boostMmio = mmio;
                        }
                    } else {
                        lsdrm_trip_fault_locked(sl, "reset_storm", mmio, true);
                        faultNotifyDev = sl.dev;
                        if (faultNotifyDev) lsdrm_retain_device(faultNotifyDev);
                    }
                } else {
                    if (gBoostLockEnabled && !gBoostBootOff && sl.boostCap && !gUserDisabled && mmio) {
                        boostMmio = mmio;
                    }
                }
            } else {
                if (mmio) lsdrm_disarm_slot_irq_locked(sl, mmio);
                sl.consecResetFails++;
                pciAlive = lsdrm_slot_pci_alive(sl);
                LSDRM_ERR("GPU soft-reset FAILED rc=%d (consec=%u pci_alive=%d crtc=%u(act=0x%x,dpms=0x%x) ring0=%u/%u in %uus reason=%s)",
                          rc, sl.consecResetFails, pciAlive ? 1 : 0,
                          (unsigned)rdiag.wait_vblank_crtc, (unsigned)rdiag.active_crtc_mask,
                          (unsigned)rdiag.dpms_off_mask, rdiag.ring0_head_after, rdiag.ring0_tail_after,
                          rdiag.liveness_us, reason ? reason : "manual");
                if (breakerOn && (!pciAlive || sl.consecResetFails >= 2u)) {
                    const bool forceStrict = (gFaultBreakerEnabled >= 2);
                    lsdrm_trip_fault_locked(sl, pciAlive ? "reset_failed" : "pcie_link_lost", mmio, pciAlive);
                    /* 1.3.72 Single-GPU reset_failed display keep-alive:
                     * When PCIe & BAR0/BAR2 remain alive on a single-GPU host (default fault_breaker==1),
                     * quarantine 3D/Compute/Blit submits and saturate active syncs/syncobjs, but NEVER
                     * invoke LsGopFBFaultOffline to detach the sole physical display (prevents 41-min
                     * black-screen WindowServer crash loop; LsAccel falls back to CPU BAR0 scanout). */
                    if (!pciAlive || forceStrict || liveSingleGpu == 0) {
                        faultNotifyDev = sl.dev;
                        if (faultNotifyDev) lsdrm_retain_device(faultNotifyDev);
                    } else {
                        LSDRM_ERR("SINGLE-GPU RESET-FAILED DISPLAY KEEP-ALIVE (consec=%u, pci_alive=1) — 3D/Compute quarantined, keeping sole display scanout online",
                                  sl.consecResetFails);
                    }
                }
            }
        }
    }
    IOLockUnlock(gLock);
    IOLockUnlock(gVpuEncLock);
    IOLockUnlock(gVpuDecLock);
    if (boostMmio && !faultNotifyDev) {
        ls_gf_set_boost_lock(boostMmio, 1u);
        IOSleep(10);
        gBoostHwActive = 1;
        LSDRM_LOG("MCU Boost Lock re-applied after GPU soft-reset (arg0=3)");
    } else if (rc == 0 && !gBoostLockEnabled) {
        gBoostHwActive = 0;
    }
    IOLockUnlock(gMailboxLock);
    if (faultNotifyDev) {
        lsdrm_notify_device_fault_offline(faultNotifyDev);
        lsdrm_release_device(faultNotifyDev);
    }
    if (resetQuiesceDev) {
        lsdrm_notify_device_reset_quiesce(resetQuiesceDev, false);
        lsdrm_release_device(resetQuiesceDev);
    }
    if (!faultNotifyDev && rc == 0) {
        lsdrm_sync_all_auto_boost_timers();
    }
    return rc < 0 ? -rc : rc;
}

static void lsdrm_record_scanout_surf_locked(LsDRMSlot &sl, uint32_t sid) {
    if (!sid) return;
    for (int i = 0; i < kMaxScanoutSurfs; i++) {
        if (sl.scanoutSurfIds[i] == sid) return;
    }
    sl.scanoutSurfIds[sl.scanoutSurfCursor % kMaxScanoutSurfs] = sid;
    sl.scanoutSurfCursor = (sl.scanoutSurfCursor + 1) % kMaxScanoutSurfs;
}

static bool lsdrm_is_scanout_surf_locked(const LsDRMSlot &sl, uint32_t sid) {
    if (!sid) return false;
    for (int i = 0; i < kMaxScanoutSurfs; i++) {
        if (sl.scanoutSurfIds[i] == sid) return true;
    }
    return false;
}

static void lsdrm_set_current_owner_locked(ls_render_dev *rdev) {
    if (!rdev) return;
    int pid = proc_selfpid();
    char pname[32];
    pname[0] = '\0';
    if (pid > 0) proc_selfname(pname, (int)sizeof(pname));
    uint64_t oid = (uint64_t)(uintptr_t)current_task();
    ls_render_set_owner_proc(rdev, oid, (int32_t)pid, pname);
    if (pid > 0 && ls_render_is_ws_owner(rdev, oid)) {
        gWsPid = (SInt32)pid;
    }
}

struct HighPrioGuard {
    bool active = false;
    void enter() {
        if (!active) {
            active = true;
            OSIncrementAtomic(&gHighPrioWaiters);
        }
    }
    void leave() {
        if (active) {
            active = false;
            OSDecrementAtomic(&gHighPrioWaiters);
        }
    }
    ~HighPrioGuard() { leave(); }
};

static void lsdrm_try_poll_gpu_time(int slot) {
    if (slot < 0 || slot >= kMaxDevices || !gLock) return;
    if (!IOLockTryLock(gLock)) return;
    LsDRMSlot &sl = gSlots[slot];
    if (sl.used && !sl.gone && !sl.suspended && sl.rdev) {
        ls_render_poll_gpu_time(sl.rdev);
    }
    IOLockUnlock(gLock);
}

static void lsdrm_task_acquire_locked(LsDRMSlot &sl, task_t t) {
    if (!t) return;
    int freeIdx = -1;
    for (int i = 0; i < kMaxTaskRefs; i++) {
        if (sl.taskRefs[i].task == t) { sl.taskRefs[i].refs++; return; }
        if (freeIdx < 0 && sl.taskRefs[i].refs <= 0) freeIdx = i;
    }
    if (freeIdx >= 0) {
        sl.taskRefs[freeIdx].task = t;
        sl.taskRefs[freeIdx].refs = 1;
    }
}

/* Returns true if this was the last open handle for task t (safe to reclaim owner resources). */
static bool lsdrm_task_release_locked(LsDRMSlot &sl, task_t t) {
    if (!t) return true;
    for (int i = 0; i < kMaxTaskRefs; i++) {
        if (sl.taskRefs[i].task == t && sl.taskRefs[i].refs > 0) {
            sl.taskRefs[i].refs--;
            if (sl.taskRefs[i].refs == 0) {
                sl.taskRefs[i].task = TASK_NULL;
                return true;
            }
            return false;
        }
    }
    return true;
}

static int slotForMinor(int minor) {
    if (minor >= kRenderMinorBase) minor -= kRenderMinorBase;
    return (minor >= 0 && minor < kMaxDevices) ? minor : -1;
}

static int ensureRenderInitedLocked(LsDRMSlot &sl) {
    if (sl.readOnly) return ENOTSUP;
    if (sl.hwInited) return 0;
    if (!sl.bar0Map || !sl.bar2Map) {
        LSDRM_ERR("cannot init render core: BAR0/BAR2 not mapped");
        return ENXIO;
    }

    uint8_t *mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
    uint8_t *vram = (uint8_t *)sl.bar0Map->getVirtualAddress();

    /* Log & store pre-init BIOS/GOP register snapshot (read-only) before writing a single bit */
    sl.preSys1a8 = k_mmio_r32(mmio + 0x101a8u);
    for (uint32_t i = 0u; i < 6u; i++) {
        sl.preMhb34[i]  = k_mmio_r32(mmio + 0x18034u + i * 0x200u);
        sl.preMhb140[i] = k_mmio_r32(mmio + 0x18140u + i * 0x200u);
        sl.preDmc1c[i]  = k_mmio_r32(mmio + 0x31801cu + i * 0x20000u);
    }
    sl.preSnapValid = true;
    LSDRM_LOG("pre-init MMIO: bypass=[0x%08x..0x%08x] fb_vf=0x%08x 101a8=0x%08x rb0=[0x%08x h=0x%08x t=0x%08x sz=0x%08x] rb1=[0x%08x h=0x%08x t=0x%08x sz=0x%08x]",
              k_mmio_r32(mmio + 0x18020), k_mmio_r32(mmio + 0x18024), sl.preMhb140[0], sl.preSys1a8,
              k_mmio_r32(mmio + 0x10000), k_mmio_r32(mmio + 0x10004), k_mmio_r32(mmio + 0x10008), k_mmio_r32(mmio + 0x1000c),
              k_mmio_r32(mmio + 0x10010), k_mmio_r32(mmio + 0x10014), k_mmio_r32(mmio + 0x10018), k_mmio_r32(mmio + 0x1001c));
    LSDRM_LOG("pre-init CF MMIO: 18034[0..5]=%08x %08x %08x %08x %08x %08x | 31801c[0..5]=%08x %08x %08x %08x %08x %08x",
              sl.preMhb34[0], sl.preMhb34[1], sl.preMhb34[2], sl.preMhb34[3], sl.preMhb34[4], sl.preMhb34[5],
              sl.preDmc1c[0], sl.preDmc1c[1], sl.preDmc1c[2], sl.preDmc1c[3], sl.preDmc1c[4], sl.preDmc1c[5]);

    ls_render_env env {};
    env.mmio_base        = mmio;
    env.vram_cpu_base    = vram;
    env.visual_vram_size = sl.visualVram;
    env.total_vram_size  = sl.totalVram;
    env.vram_reserve_low = kGopReserveBytes;
    env.slc_mask         = sl.cardInfo.gpc_slc_mask;
    env.mhb_num          = sl.cardInfo.mhb_num;
    env.cl_size          = sl.cardInfo.cl_size;
    env.mhu_disable_mask = sl.mhuDisableMask;
    env.init_mhb_pci     = sl.initMhbPci ? 1u : 0u;
    env.card_info        = sl.cardInfo;
    env.copyin_fn        = k_copyin;
    env.copyout_fn       = k_copyout;
    env.udelay_fn        = k_udelay;
    env.now_ns_fn        = k_now_ns;
    env.sysmem_alloc_fn  = k_sysmem_alloc;
    env.sysmem_free_fn   = k_sysmem_free;
    env.sysmem_page_pa_fn = k_sysmem_page_pa;

    sl.rdev = ls_render_create(&env);
    if (!sl.rdev) {
        LSDRM_ERR("ls_render_create failed");
        return ENOMEM;
    }
    ls_render_bind_high_waiters(sl.rdev, (const volatile int32_t *)&gHighPrioWaiters);
    ls_render_set_sched_config(sl.rdev, gSchedPrioEnabled, gSchedHwLimit);
    ls_render_set_sched_ws_app_cap(sl.rdev, gSchedWsAppCap);
    ls_render_set_gce_blit(sl.rdev, (gGceBootOff == 0) ? gGceBlitEnabled : 0);
    ls_render_set_surfshare_tiled(sl.rdev, gSurfShareTiledEnabled);
    ls_render_set_cf_enable(sl.rdev, (gCfBootOff == 0) ? gCfEnabled : 0);
    ls_render_set_huge_page(sl.rdev, (gHugePageBootOff == 0) ? gHugePageEnabled : 0);
    ls_render_set_ban_config(sl.rdev, (gBanBootOff == 0) ? gBanEnabled : 0, gBanThreshold);
    ls_render_set_cg_enable(sl.rdev, (gCgBootOff == 0) ? gCgEnabled : 0);
    ls_render_set_evict_config(sl.rdev, (gEvictBootOff == 0) ? gEvictEnabled : 0, gEvictReserveMb);
    ls_render_set_vram_bestfit(sl.rdev, (gVramBestFitBootOff == 0) ? gVramBestFitEnabled : 0);
    ls_render_set_vram_sg(sl.rdev, (gVramSgBootOff == 0) ? gVramSgEnabled : 0);
    ls_render_set_va_inv_cb(sl.rdev, lsdrm_on_va_invalidate_locked, &sl);
    int rc = ls_render_hw_init(sl.rdev);
    if (rc != 0) {
        LSDRM_ERR("ls_render_hw_init failed (%d)", rc);
        ls_render_destroy(sl.rdev);
        sl.rdev = nullptr;
        return -rc;
    }
    sl.hwInited = true;

    /* 1.3.29 Arm 7G100 PCIe MSI latch + Phb-only (0x10) fence IRQ mask (count-only by default
     * with debug.lsdrm_irq_wait=0; zero DPE/VPU/MailBox bits enabled). */
    lsdrm_arm_slot_irq_locked(sl, mmio);

    /* Give GPU a tiny settle and report whether Ring0 consumed the initial GPU state packet */
    IODelay(200);
    ls_render_diag dg {};
    ls_render_get_diag(sl.rdev, &dg);
    LSDRM_LOG("Stage 1B HW init OK (mhb_pci=%d): pt_l0=0x%llx ring0_va=0x%llx init_tail=%u -> hw_head=0x%08x hw_tail=0x%08x | cf: gap=%lluMiB off=0x%llx cl_base=0x%x cl_sz=%u mmio_18034=0x%08x mmio_31801c=0x%08x",
              sl.initMhbPci ? 1 : 0, (unsigned long long)dg.pt_l0_vram_off,
              (unsigned long long)dg.ring0_bypass_va, dg.ring0_tail_bytes,
              k_mmio_r32(mmio + 0x10004), k_mmio_r32(mmio + 0x10008),
              (unsigned long long)(dg.cf_gap_size >> 20), (unsigned long long)dg.cf_vram_off,
              dg.cf_cl_base, dg.cf_cl_size,
              k_mmio_r32(mmio + 0x18034), k_mmio_r32(mmio + 0x31801c));

    /* Stage 1B VPU VCMD init (VC9000D + VC9000E): allocate 5 MiB dec + 4.25 MiB enc BAR0 pools */
    if (!sl.vpu) {
        sl.vpu = (ls_vpu_state *)IOMalloc(sizeof(ls_vpu_state));
        if (sl.vpu) {
            uint64_t decOff = 0, encOff = 0, decBypass = 0;
            if (ls_render_alloc_vram_fixed(sl.rdev, LS_VPU_DEC_TOTAL_POOL_SIZE, 65536ULL, &decOff, &decBypass) == 0 &&
                ls_render_alloc_vram_fixed(sl.rdev, LS_VPU_ENC_TOTAL_POOL_SIZE, 65536ULL, &encOff, nullptr) == 0) {
                sl.vpuDecOff = decOff;
                sl.vpuEncOff = encOff;
                ls_vpu_env venv {};
                venv.mmio_base     = mmio;
                venv.vram_cpu_base = (uint8_t *)sl.bar0Map->getVirtualAddress();
                venv.bypass_start  = decBypass - decOff;
                venv.dec_vram_off  = decOff;
                venv.enc_vram_off  = encOff;
                venv.r32           = k_mmio_r32;
                venv.w32           = k_mmio_w32;
                venv.udelay           = k_udelay;
                venv.msleep           = k_msleep;
                venv.usleep_subms     = k_usleep_subms;
                venv.now_ns           = k_now_ns;
                venv.fastwait_enabled = &gVpuFastWaitEnabled;
                venv.note_wait_stage  = k_vpu_note_wait_stage;
                venv.get_vm_mmu       = k_vpu_get_vm_mmu;
                venv.vm_ctx           = sl.rdev;
                venv.mhb_num          = sl.cardInfo.mhb_num;
                venv.log_err          = k_vpu_log_err;
                ls_vpu_init(sl.vpu, &venv);
                gVpuDecAsic = sl.vpu->dec_asic_id;
                gVpuEncAsic = sl.vpu->enc_asic_id[0];
                LSDRM_LOG("VPU VCMD init: dec_cores=%u off=0x%x asic=0x%08x irq=0x%x | enc_cores=%u asic0=0x%08x irq0=0x%x asic1=0x%08x irq1=0x%x",
                          sl.vpu->dec_core_num, sl.vpu->dec_mmio_off, sl.vpu->dec_asic_id, sl.vpu->dec_init_irq,
                          sl.vpu->enc_core_num, sl.vpu->enc_asic_id[0], sl.vpu->enc_init_irq[0],
                          sl.vpu->enc_asic_id[1], sl.vpu->enc_init_irq[1]);
            } else {
                IOFree(sl.vpu, sizeof(ls_vpu_state));
                sl.vpu = nullptr;
                LSDRM_ERR("VPU VCMD init skipped: BAR0 pool alloc failed");
            }
        }
    }
    return 0;
}

static int lsdrm_open(dev_t dev, int flags, int devtype, struct proc *p) {
    int s = slotForMinor(minor((__uint32_t)dev));
    if (s < 0) return ENXIO;
    task_t t = current_task();
    IOLockLock(gLock);
    int err = (gSlots[s].used && !gSlots[s].gone) ? 0 : ENXIO;
    if (!err && (gSlots[s].faulted || gUserDisabled != 0)) {
        err = ENODEV;
    }
    if (!err) {
        lsdrm_task_acquire_locked(gSlots[s], t);
        OSIncrementAtomic(&gOpenCount);
    }
    IOLockUnlock(gLock);
    return err;
}

static inline uint32_t umapHashBo(task_t t, uint32_t boHandle) {
    uint64_t k = ((uint64_t)(uintptr_t)t >> 4) ^ ((uint64_t)boHandle * 2654435761ULL);
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)(k & (uint64_t)(kUmapHashBuckets - 1));
}

static inline uint32_t umapHashAddr(task_t t, uint64_t uaddr) {
    uint64_t k = ((uint64_t)(uintptr_t)t >> 4) ^ ((uaddr >> 12) * 2654435761ULL);
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)(k & (uint64_t)(kUmapHashBuckets - 1));
}

static int umapAllocInsertLocked(LsDRMSlot &sl, uint32_t boHandle, task_t t, uint64_t uva, IOMemoryMap *m) {
    if (!sl.umaps || !sl.umapBoBuckets || !sl.umapAddrBuckets || sl.umapFreeHead < 0) return -1;
    int idx = sl.umapFreeHead;
    sl.umapFreeHead = sl.umaps[idx].nextBo;
    UserBoMap &e = sl.umaps[idx];
    e.used     = true;
    e.boHandle = boHandle;
    e.task     = t;
    e.uaddr    = uva;
    e.map      = m;
    if (boHandle != 0u) {
        uint32_t hb = umapHashBo(t, boHandle);
        e.nextBo            = sl.umapBoBuckets[hb];
        sl.umapBoBuckets[hb] = idx;
    } else {
        e.nextBo = -1;
    }
    uint32_t ha = umapHashAddr(t, uva);
    e.nextAddr             = sl.umapAddrBuckets[ha];
    sl.umapAddrBuckets[ha] = idx;
    sl.umapCount++;
    if (idx + 1 > sl.umapHighWater) sl.umapHighWater = idx + 1;
    return idx;
}

static void umapRemoveLocked(LsDRMSlot &sl, int idx) {
    if (!sl.umaps || idx < 0 || idx >= kMaxUserMaps || !sl.umaps[idx].used) return;
    UserBoMap &e = sl.umaps[idx];
    if (e.boHandle != 0u && sl.umapBoBuckets) {
        uint32_t hb = umapHashBo(e.task, e.boHandle);
        int *pp = &sl.umapBoBuckets[hb];
        while (*pp >= 0) {
            if (*pp == idx) { *pp = e.nextBo; break; }
            pp = &sl.umaps[*pp].nextBo;
        }
    }
    if (sl.umapAddrBuckets) {
        uint32_t ha = umapHashAddr(e.task, e.uaddr);
        int *pp = &sl.umapAddrBuckets[ha];
        while (*pp >= 0) {
            if (*pp == idx) { *pp = e.nextAddr; break; }
            pp = &sl.umaps[*pp].nextAddr;
        }
    }
    e.used     = false;
    e.boHandle = 0;
    e.task     = TASK_NULL;
    e.uaddr    = 0;
    e.map      = nullptr;
    e.nextAddr = -1;
    e.nextBo   = sl.umapFreeHead;
    sl.umapFreeHead = idx;
    if (sl.umapCount > 0) sl.umapCount--;
    if (sl.umapCount == 0) sl.umapHighWater = 0;
}

/* 1.3.29 MSI-driven fence sleep loop (entered ONLY when debug.lsdrm_irq_wait=1 && gIrqActive=1 && !storm).
 * Lock-protected re-check (*fv >= target) closes lost-wakeup races; 2 ms safety deadline guarantees
 * forward progress even if an MSI pulse were ever dropped; returns -1 to seamlessly fall back to
 * adaptive polling if debug.lsdrm_irq_wait is live-toggled back to 0 or storm guard trips. */
static int lsdrm_wait_fence_irq_loop(volatile uint64_t *fv, uint64_t target,
                                     uint64_t effDeadlineNs,
                                     const volatile bool *goneFlag,
                                     const uint32_t *startResetOpt,
                                     bool advanceOnReset) {
    if (!gFenceWaitLock) return -1;
    OSIncrementAtomic(&gFenceWaiters);
    int result = ETIMEDOUT;
    IOLockLock(gFenceWaitLock);
    for (;;) {
        __sync_synchronize();
        if (gGpuFaulted != 0) {
            result = ENODEV;
            break;
        }
        if (*fv >= target) {
            OSIncrementAtomic((volatile SInt32 *)&gWaitIrqHits);
            result = 0;
            break;
        }
        if (startResetOpt && gResetCount != *startResetOpt) {
            if (advanceOnReset && *fv < target) *fv = target;
            result = 0;
            break;
        }
        if (goneFlag && *goneFlag) {
            result = ENXIO;
            break;
        }
        if (gIrqWaitEnabled == 0 || gIrqActive == 0 || gIrqStormTripped != 0) {
            result = -1;
            break;
        }
        uint64_t t = k_now_ns();
        if (t >= effDeadlineNs) {
            result = ETIMEDOUT;
            break;
        }
        uint64_t remUs = (effDeadlineNs - t) / 1000ULL;
        uint32_t capUs = (remUs > 10000ULL) ? 10000u : (remUs > 0ULL ? (uint32_t)remUs : 1u);
        uint64_t dl = 0;
        clock_interval_to_deadline(capUs, kMicrosecondScale, &dl);
        int wr = IOLockSleepDeadline(gFenceWaitLock, (void *)&gFenceWaitChan, dl, THREAD_UNINT);
        if (wr == THREAD_AWAKENED) {
            OSIncrementAtomic((volatile SInt32 *)&gWaitIrqWakes);
        } else if (wr == THREAD_TIMED_OUT) {
            OSIncrementAtomic((volatile SInt32 *)&gWaitIrqTimeouts);
        }
    }
    IOLockUnlock(gFenceWaitLock);
    OSDecrementAtomic(&gFenceWaiters);
    return result;
}

static inline uint32_t lsdrm_effective_spin_us(bool irqReady) {
    if (!irqReady) return 200u;
    uint32_t u = gIrqSpinUs;
    return (u > 200u) ? 200u : u;
}

/* Lock-free 3-stage adaptive GPU fence wait (zero hardware writes; official com.apple.kpi.mach):
 *   Stage 1 (0..spinUs):    IODelay spin — 20 us default when MSI IRQ active (debug.lsdrm_irq_spin_us, 0..200), 200 us when polling
 *   Stage 1.5 (opt-in MSI): when debug.lsdrm_irq_wait=1, sleep on MSI Phb wakeup (10 ms safety cap)
 *   Stage 2 (0.2..4.2 ms):  20 x clock_delay_until(200) — 0% CPU spin, ~200-250 us wakeup (eliminates IOSleep(1) 2.6-3.4 ms cliff)
 *   Stage 3 (>4.2 ms):      IOSleep(1) up to maxMs      — zero overhead on heavy/hang waits
 * Setting debug.lsdrm_fastwait=0 restores the legacy 100 us + IOSleep(1) path live for A/B benchmarking. */
static int lsdrm_wait_fence(volatile uint64_t *fv, uint64_t target, uint32_t maxMs,
                            const volatile bool *goneFlag, const uint32_t *startResetOpt) {
    if (gGpuFaulted != 0) return ENODEV;
    if (*fv >= target) {
        OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits);
        return 0;
    }
    const bool irqReady = (gIrqWaitEnabled != 0 && gIrqActive != 0 && gIrqStormTripped == 0 && maxMs > 0u);
    if (gFastWaitEnabled == 0) {
        for (uint32_t i = 0; i < 4; i++) {
            if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits); return 0; }
            if (goneFlag && *goneFlag) return ENXIO;
            IODelay(25);
        }
        if (irqReady) {
            uint64_t effDeadline = k_now_ns() + (uint64_t)maxMs * 1000000ULL;
            int irc = lsdrm_wait_fence_irq_loop(fv, target, effDeadline, goneFlag, startResetOpt, true);
            if (irc >= 0) return irc;
        }
        for (uint32_t ms = 0; ms < maxMs; ms++) {
            if (gGpuFaulted != 0) return ENODEV;
            if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitMsHits); return 0; }
            if (startResetOpt && gResetCount != *startResetOpt) {
                if (*fv < target) *fv = target;
                return 0;
            }
            if (goneFlag && *goneFlag) return ENXIO;
            IOSleep(1);
        }
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitMsHits); return 0; }
        return ETIMEDOUT;
    }

    const uint32_t spinUs = lsdrm_effective_spin_us(irqReady);
    if (spinUs > 0u) {
        const uint32_t stepUs = (spinUs < 20u) ? spinUs : 20u;
        for (uint32_t elapsed = 0; elapsed < spinUs; elapsed += stepUs) {
            if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits); return 0; }
            if (goneFlag && *goneFlag) return ENXIO;
            uint32_t d = spinUs - elapsed;
            IODelay(d < stepUs ? d : stepUs);
        }
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits); return 0; }
    }
    if (irqReady) {
        uint64_t effDeadline = k_now_ns() + (uint64_t)maxMs * 1000000ULL;
        int irc = lsdrm_wait_fence_irq_loop(fv, target, effDeadline, goneFlag, startResetOpt, true);
        if (irc >= 0) return irc;
    }
    for (uint32_t i = 0; i < 20; i++) {
        if (gGpuFaulted != 0) return ENODEV;
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitUsHits); return 0; }
        if (startResetOpt && gResetCount != *startResetOpt) {
            if (*fv < target) *fv = target;
            return 0;
        }
        if (goneFlag && *goneFlag) return ENXIO;
        uint64_t dl = 0;
        clock_interval_to_deadline(200u, kMicrosecondScale, &dl);
        clock_delay_until(dl);
    }
    for (uint32_t ms = 0; ms < maxMs; ms++) {
        if (gGpuFaulted != 0) return ENODEV;
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitMsHits); return 0; }
        if (startResetOpt && gResetCount != *startResetOpt) {
            if (*fv < target) *fv = target;
            return 0;
        }
        if (goneFlag && *goneFlag) return ENXIO;
        IOSleep(1);
    }
    if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitMsHits); return 0; }
    return ETIMEDOUT;
}

/* 1.3.62 Compute-context independent watchdog cap: WindowServer stays strictly locked at 5000 ms
 * so SkyLight never hits macOS's 40 s watchdog; non-WS compute contexts honor debug.lsdrm_compute_timeout_ms. */
static inline bool lsdrm_is_ws_caller() {
    return (gWsPid > 0 && proc_selfpid() == gWsPid);
}

static inline uint32_t lsdrm_effective_wait_cap_ms(bool isWs) {
    if (isWs) return 5000u;
    uint32_t cap = gComputeTimeoutMs;
    if (cap < 5000u)  cap = 5000u;
    if (cap > 60000u) cap = 60000u;
    return cap;
}

static inline uint64_t lsdrm_hang_reset_threshold_ms(uint32_t capMs) {
    return (capMs > 500u) ? (uint64_t)(capMs - 500u) : 4500ULL;
}

/* Deadline-aware lock-free adaptive GPU fence wait (absolute uptime ns; UINT64_MAX capped by infCapMs).
 * Respects short/sub-ms deadlines without overshooting, while keeping 0% CPU spin >spinUs. */
static int lsdrm_wait_fence_deadline(volatile uint64_t *fv, uint64_t target,
                                     uint64_t deadlineNs, uint32_t infCapMs,
                                     const volatile bool *goneFlag, const uint32_t *startResetOpt) {
    if (gGpuFaulted != 0) return ENODEV;
    if (*fv >= target) {
        OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits);
        return 0;
    }
    uint64_t now = k_now_ns();
    uint64_t effDeadline = (deadlineNs == UINT64_MAX)
                         ? (now + (uint64_t)infCapMs * 1000000ULL)
                         : deadlineNs;
    if (effDeadline <= now) return ETIMEDOUT;

    /* Stage 1 (0..spinUs): 20 us default when MSI IRQ active (debug.lsdrm_irq_spin_us), 200 us when polling */
    const bool irqReady = (gIrqWaitEnabled != 0 && gIrqActive != 0 && gIrqStormTripped == 0);
    const uint32_t spinUs = lsdrm_effective_spin_us(irqReady);
    if (spinUs > 0u) {
        uint64_t spinEnd = now + (uint64_t)spinUs * 1000ULL;
        if (spinEnd > effDeadline) spinEnd = effDeadline;
        const uint32_t stepUs = (spinUs < 20u) ? spinUs : 20u;
        while (k_now_ns() < spinEnd) {
            if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits); return 0; }
            if (goneFlag && *goneFlag) return ENXIO;
            IODelay(stepUs);
        }
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitSpinHits); return 0; }
    }

    /* Stage 1.5 (opt-in MSI wakeup when debug.lsdrm_irq_wait=1) */
    if (irqReady) {
        int irc = lsdrm_wait_fence_irq_loop(fv, target, effDeadline, goneFlag, startResetOpt, false);
        if (irc >= 0) return irc;
    }

    /* Stage 2 (0.2..4.2 ms): 200 us sub-ms sleep (0% CPU spin) */
    if (gFastWaitEnabled != 0) {
        uint64_t usEnd = now + 4200000ULL;
        if (usEnd > effDeadline) usEnd = effDeadline;
        for (;;) {
            if (gGpuFaulted != 0) return ENODEV;
            if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitUsHits); return 0; }
            if (startResetOpt && gResetCount != *startResetOpt) return 0;
            if (goneFlag && *goneFlag) return ENXIO;
            uint64_t t = k_now_ns();
            if (t >= usEnd) break;
            uint64_t remUs = (usEnd - t) / 1000ULL;
            uint32_t stepUs = (remUs > 200ULL) ? 200u : (remUs > 0ULL ? (uint32_t)remUs : 1u);
            uint64_t dl = 0;
            clock_interval_to_deadline(stepUs, kMicrosecondScale, &dl);
            clock_delay_until(dl);
        }
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitUsHits); return 0; }
    }

    /* Stage 3 (>4.2 ms): 1 ms IOSleep up to effDeadline */
    for (;;) {
        if (gGpuFaulted != 0) return ENODEV;
        if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitMsHits); return 0; }
        if (startResetOpt && gResetCount != *startResetOpt) return 0;
        if (goneFlag && *goneFlag) return ENXIO;
        uint64_t t = k_now_ns();
        if (t >= effDeadline) break;
        uint64_t remUs = (effDeadline - t) / 1000ULL;
        if (remUs < 1000ULL) {
            uint64_t dl = 0;
            clock_interval_to_deadline((uint32_t)(remUs ? remUs : 1u), kMicrosecondScale, &dl);
            clock_delay_until(dl);
        } else {
            IOSleep(1);
        }
    }
    if (*fv >= target) { OSIncrementAtomic((volatile SInt32 *)&gWaitMsHits); return 0; }
    return ETIMEDOUT;
}

/* Lock-free backpressure wait called OUTSIDE gLock when ls_render_* returns -EAGAIN
 * (Ring0 head full, kcmd 2048-slot wrap busy, or all 13 hw procids in-flight). */
static int lsdrm_backpressure_wait_unlocked(int s, volatile uint64_t *fv, uint64_t waitFence,
                                            uint64_t budgetEndNs, uint32_t startReset,
                                            bool *didReset) {
    LsDRMSlot &sl = gSlots[s];
    if (sl.gone) return ENXIO;
    if (sl.faulted || gGpuFaulted != 0) return ENODEV;
    uint64_t now = k_now_ns();
    if (now >= budgetEndNs) {
        if (gAutoResetOnHang && !sl.suspended && !sl.faulted && didReset && !(*didReset)) {
            *didReset = true;
            lsdrm_do_soft_reset(s, "submit_backpressure_timeout", true, startReset);
            return sl.faulted ? ENODEV : 0;
        }
        return ETIMEDOUT;
    }
    if (waitFence > 0ULL && fv) {
        int wr = lsdrm_wait_fence_deadline(fv, waitFence, budgetEndNs, 5000u, &sl.gone, &startReset);
        if (wr == ENXIO) return ENXIO;
        if (wr == ENODEV) return ENODEV;
        if (wr == ETIMEDOUT) {
            if (gAutoResetOnHang && !sl.suspended && !sl.faulted && didReset && !(*didReset)) {
                *didReset = true;
                lsdrm_do_soft_reset(s, "submit_backpressure_timeout", true, startReset);
                return sl.faulted ? ENODEV : 0;
            }
            return ETIMEDOUT;
        }
        return 0;
    }
    /* Ring0 head space wait (waitFence == 0): 100 us sub-ms sleep without holding gLock */
    uint64_t dl = 0;
    clock_interval_to_deadline(100u, kMicrosecondScale, &dl);
    clock_delay_until(dl);
    return 0;
}

static void lsdrm_cleanup_task(int s, task_t t) {
    if (s < 0 || s >= kMaxDevices) return;
    IOMemoryMap *batch[64];
    for (;;) {
        int n = 0;
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (sl.umaps) {
            int limit = sl.umapHighWater;
            if (limit > kMaxUserMaps) limit = kMaxUserMaps;
            for (int i = 0; i < limit && n < 64; i++) {
                if (sl.umaps[i].used && sl.umaps[i].task == t) {
                    batch[n++] = sl.umaps[i].map;
                    umapRemoveLocked(sl, i);
                }
            }
        }
        IOLockUnlock(gLock);
        if (n == 0) break;
        for (int i = 0; i < n; i++) if (batch[i]) batch[i]->release();
    }
    /* Strict lock order: gVpuDecLock -> gVpuEncLock -> gLock.
     * Drains any in-flight VC9000D/VC9000E DMA BEFORE releasing this owner's BOs & L0/L1/L2 page tables! */
    if (gVpuDecLock) IOLockLock(gVpuDecLock);
    if (gVpuEncLock) IOLockLock(gVpuEncLock);
    IOLockLock(gLock);
    LsDRMSlot &sl = gSlots[s];
    uint64_t oid = (uint64_t)(uintptr_t)t;
    for (int i = 0; i < kMaxScanoutSurfs; i++) {
        if (sl.vramSurfs[i].used && sl.vramSurfs[i].ownerId == oid) {
            uint32_t sid = sl.vramSurfs[i].surfaceId;
            lsdrm_clear_vram_surf_locked(sl.vramSurfs[i]);
            if (sl.rdev) ls_render_blit_vram_invalidate(sl.rdev, sid);
        }
    }
    if (!sl.faulted) {
        if (sl.vpu)  ls_vpu_cleanup_owner(sl.vpu, oid);
        if (sl.rdev) ls_render_release_owner(sl.rdev, oid);
    }
    IOLockUnlock(gLock);
    if (gVpuEncLock) IOLockUnlock(gVpuEncLock);
    if (gVpuDecLock) IOLockUnlock(gVpuDecLock);
}

static int lsdrm_close(dev_t dev, int flags, int devtype, struct proc *p) {
    int s = slotForMinor(minor((__uint32_t)dev));
    task_t t = current_task();
    bool last = true;
    if (s >= 0 && s < kMaxDevices) {
        IOLockLock(gLock);
        last = lsdrm_task_release_locked(gSlots[s], t);
        IOLockUnlock(gLock);
    }
    if (last) lsdrm_cleanup_task(s, t);
    OSDecrementAtomic(&gOpenCount);
    return 0;
}

static int copyString(const char *s, uint64_t *len, uint64_t uaddr) {
    size_t n = strlen(s);
    int err = 0;
    if (uaddr && *len) err = copyout(s, (user_addr_t)uaddr, (size_t)(*len < n ? *len : n));
    *len = n;
    return err;
}

static IOService *lsdrm_copy_accel_svc(int s) {
    if (s < 0 || s >= kMaxDevices || !gLock) return nullptr;
    IOService *svc = nullptr;
    IOLockLock(gLock);
    if (gSlots[s].used && !gSlots[s].gone && gSlots[s].accelSvc) {
        svc = gSlots[s].accelSvc;
        svc->retain();
    }
    IOLockUnlock(gLock);
    if (svc) return svc;

    OSDictionary *match = IOService::serviceMatching("LsVkAccel");
    if (!match) return nullptr;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return nullptr;
    if (OSObject *obj = it->getNextObject()) {
        svc = OSDynamicCast(IOService, obj);
        if (svc) svc->retain();
    }
    it->release();
    if (!svc) return nullptr;

    IOLockLock(gLock);
    if (gSlots[s].used && !gSlots[s].gone && !gSlots[s].accelSvc) {
        svc->retain();
        gSlots[s].accelSvc = svc;
    }
    IOLockUnlock(gLock);
    return svc;
}

static int lsdrm_handle_surf_dirty(int s, IOService *directAccel, task_t task, ls_drm_surf_dirty *req) {
    req->status = LS_SS_STATUS_OFF;
    /* P1-3 (1.3.52): bit31 = GPU_MARK (WindowServer pending/ready surface tracking in LsAccel).
     * Always forward GPU_MARK to LsVkAccel even if surfshare is disabled, and return immediately
     * afterward without acquiring gLock or passing bit0 (pending flag) as a plane index to note_dirty. */
    const bool isGpuMark = (req->plane & 0x80000000u) != 0u;
    if (!isGpuMark && (!gSurfShareEnabled || gSurfShareBootOff)) return 0;
    IOService *accel = directAccel;
    bool needRelease = false;
    if (!accel) {
        accel = lsdrm_copy_accel_svc(s);
        needRelease = (accel != nullptr);
    }
    if (!accel) return 0;

    /* Lock-order invariant: NEVER hold gLock when calling LsVkAccel (which takes IOAccel family lock). */
    LsAccelSurfDirtyReq dreq {};
    dreq.abi_version = LS_ACCEL_SURF_DIRTY_ABI_VER;
    dreq.surface_id  = req->surface_id;
    dreq.plane       = req->plane;
    dreq.status      = LS_SS_STATUS_OFF;
    accel->callPlatformFunction(LS_ACCEL_SURF_DIRTY_FN_NAME, false,
                                &dreq, (void *)task, nullptr, nullptr);
    req->status = dreq.status;
    if (needRelease) accel->release();
    if (isGpuMark) return 0;
    /* 1.3.49 Record producer VM's latest Ring0 fence on this shared surface (gLock is safe here because
     * LsVkAccel's family lock has already been released above). */
    if (req->surface_id != 0u && gLock && s >= 0 && s < kMaxDevices) {
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (sl.used && !sl.gone && !sl.suspended && sl.rdev) {
            ls_render_surf_note_dirty(sl.rdev, req->surface_id,
                                      req->plane & 0x3fffffffu,
                                      (uint64_t)(uintptr_t)task);
        }
        IOLockUnlock(gLock);
    }
    return 0;
}

static int lsdrm_handle_surf_pin(int s, IOService *directAccel, task_t task,
                                 uint32_t surfaceId, uint32_t plane, uint64_t *surfBytesOut) {
    if (!gSurfShareEnabled || gSurfShareBootOff) return ENOTSUP;
    IOService *accel = directAccel;
    bool needRelease = false;
    if (!accel) {
        accel = lsdrm_copy_accel_svc(s);
        needRelease = (accel != nullptr);
    }
    if (!accel) return ENOTSUP;

    /* Lock-order invariant: NEVER hold gLock when calling LsVkAccel (which takes IOAccel family lock). */
    LsAccelSurfPinReq preq {};
    preq.abi_version = LS_ACCEL_SURF_PIN_ABI_VER;
    preq.surface_id  = surfaceId;
    preq.plane       = plane;
    preq.status      = LS_SS_STATUS_OFF;
    accel->callPlatformFunction(LS_ACCEL_SURF_PIN_FN_NAME, false,
                                &preq, (void *)task, nullptr, nullptr);
    if (needRelease) accel->release();
    if (preq.status != LS_SS_STATUS_OK) return ENOTSUP;
    if (surfBytesOut) *surfBytesOut = preq.surf_bytes;
    return 0;
}

static constexpr uint32_t kMaxSyncobjBatch = 512u;

static int lsdrm_handle_syncobj_ioctl(int s, unsigned nr, u_long cmd, caddr_t data) {
    /* Verify ioctl payload size before dereferencing `data` */
    size_t len = (size_t)IOCPARM_LEN(cmd);
    if (nr == 0xbf && len < sizeof(ls_drm_syncobj_create))         return EINVAL;
    if (nr == 0xc0 && len < sizeof(ls_drm_syncobj_destroy))        return EINVAL;
    if (nr == 0xc3 && len < sizeof(ls_drm_syncobj_wait))           return EINVAL;
    if ((nr == 0xc4 || nr == 0xc5) && len < sizeof(ls_drm_syncobj_array)) return EINVAL;
    if (nr == 0xca && len < sizeof(ls_drm_syncobj_timeline_wait))  return EINVAL;
    if ((nr == 0xcb || nr == 0xcc) && len < sizeof(ls_drm_syncobj_timeline_array)) return EINVAL;

    /* CREATE (0xbf) / DESTROY (0xc0) */
    if (nr == 0xbf || nr == 0xc0) {
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) { IOLockUnlock(gLock); return ENXIO; }
        if (nr == 0xbf && sl.faulted) { IOLockUnlock(gLock); return ENODEV; }
        if (sl.suspended)        { IOLockUnlock(gLock); return EAGAIN; }
        if (sl.readOnly) {
            if (nr == 0xbf) ((ls_drm_syncobj_create *)data)->handle = ++sl.nextSyncobj;
            IOLockUnlock(gLock);
            return 0;
        }
        int initErr = ensureRenderInitedLocked(sl);
        if (initErr != 0) { IOLockUnlock(gLock); return initErr; }
        lsdrm_set_current_owner_locked(sl.rdev);
        int rc = 0;
        if (nr == 0xbf) {
            auto *a = (ls_drm_syncobj_create *)data;
            rc = ls_render_syncobj_create(sl.rdev, a->flags, &a->handle);
        } else {
            auto *a = (ls_drm_syncobj_destroy *)data;
            rc = ls_render_syncobj_destroy(sl.rdev, a->handle);
        }
        IOLockUnlock(gLock);
        return rc < 0 ? -rc : 0;
    }

    /* RESET (0xc4) / SIGNAL (0xc5) */
    if (nr == 0xc4 || nr == 0xc5) {
        auto *a = (ls_drm_syncobj_array *)data;
        if (a->count_handles == 0u) return 0;
        if (a->count_handles > kMaxSyncobjBatch || !a->handles) return EINVAL;
        uint32_t stackH[32];
        uint32_t *handles = stackH;
        size_t hbytes = (size_t)a->count_handles * sizeof(uint32_t);
        if (a->count_handles > 32u) {
            handles = (uint32_t *)IOMalloc(hbytes);
            if (!handles) return ENOMEM;
        }
        int cerr = copyin((user_addr_t)a->handles, handles, hbytes);
        if (cerr != 0) {
            if (handles != stackH) IOFree(handles, hbytes);
            return EFAULT;
        }
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        int err = 0;
        if (!sl.used || sl.gone) err = ENXIO;
        else if (sl.faulted)     err = ENODEV;
        else if (sl.suspended)   err = EAGAIN;
        else if (!sl.readOnly) {
            err = ensureRenderInitedLocked(sl);
            if (err == 0) {
                lsdrm_set_current_owner_locked(sl.rdev);
                int rc = (nr == 0xc4)
                       ? ls_render_syncobj_reset(sl.rdev, handles, a->count_handles)
                       : ls_render_syncobj_signal(sl.rdev, handles, a->count_handles);
                if (rc < 0) err = -rc;
            }
        }
        IOLockUnlock(gLock);
        if (handles != stackH) IOFree(handles, hbytes);
        return err;
    }

    /* QUERY (0xcb) / TIMELINE_SIGNAL (0xcc) */
    if (nr == 0xcb || nr == 0xcc) {
        auto *a = (ls_drm_syncobj_timeline_array *)data;
        if (a->count_handles == 0u) return 0;
        if (a->count_handles > kMaxSyncobjBatch || !a->handles || !a->points) return EINVAL;
        uint32_t stackH[32];
        uint64_t stackP[32];
        uint32_t *handles = stackH;
        uint64_t *points  = stackP;
        size_t hbytes = (size_t)a->count_handles * sizeof(uint32_t);
        size_t pbytes = (size_t)a->count_handles * sizeof(uint64_t);
        if (a->count_handles > 32u) {
            handles = (uint32_t *)IOMalloc(hbytes);
            points  = (uint64_t *)IOMalloc(pbytes);
            if (!handles || !points) {
                if (handles && handles != stackH) IOFree(handles, hbytes);
                if (points  && points  != stackP) IOFree(points,  pbytes);
                return ENOMEM;
            }
        }
        int err = 0;
        if (copyin((user_addr_t)a->handles, handles, hbytes) != 0) err = EFAULT;
        if (err == 0 && nr == 0xcc) {
            if (copyin((user_addr_t)a->points, points, pbytes) != 0) err = EFAULT;
        } else if (err == 0) {
            bzero(points, pbytes);
        }
        if (err == 0) {
            IOLockLock(gLock);
            LsDRMSlot &sl = gSlots[s];
            if (!sl.used || sl.gone) err = ENXIO;
            else if (sl.faulted)     err = ENODEV;
            else if (sl.suspended)   err = EAGAIN;
            else if (!sl.readOnly) {
                err = ensureRenderInitedLocked(sl);
                if (err == 0) {
                    lsdrm_set_current_owner_locked(sl.rdev);
                    int rc = (nr == 0xcb)
                           ? ls_render_syncobj_query(sl.rdev, handles, points, a->count_handles, a->flags)
                           : ls_render_syncobj_timeline_signal(sl.rdev, handles, points, a->count_handles);
                    if (rc < 0) err = -rc;
                }
            }
            IOLockUnlock(gLock);
        }
        if (err == 0 && nr == 0xcb) {
            if (copyout(points, (user_addr_t)a->points, pbytes) != 0) err = EFAULT;
        }
        if (handles != stackH) IOFree(handles, hbytes);
        if (points  != stackP) IOFree(points,  pbytes);
        return err;
    }

    /* WAIT (0xc3) / TIMELINE_WAIT (0xca) */
    bool isTimeline = (nr == 0xca);
    uint64_t uHandles = 0, uPoints = 0;
    int64_t  timeoutNs = 0;
    uint32_t count = 0, flags = 0;
    if (isTimeline) {
        auto *a = (ls_drm_syncobj_timeline_wait *)data;
        uHandles  = a->handles;
        uPoints   = a->points;
        timeoutNs = a->timeout_nsec;
        count     = a->count_handles;
        flags     = a->flags;
        a->first_signaled = 0u;
    } else {
        auto *a = (ls_drm_syncobj_wait *)data;
        uHandles  = a->handles;
        timeoutNs = a->timeout_nsec;
        count     = a->count_handles;
        flags     = a->flags;
        a->first_signaled = 0u;
    }

    OSIncrementAtomic((volatile SInt32 *)&gSyncobjWaits);
    if (count == 0u || gSyncobjWaitEnabled == 0) return 0;
    if (count > kMaxSyncobjBatch || !uHandles) return EINVAL;

    uint32_t stackH[32];
    uint64_t stackP[32];
    uint32_t *handles = stackH;
    uint64_t *points  = nullptr;
    size_t hbytes = (size_t)count * sizeof(uint32_t);
    size_t pbytes = (size_t)count * sizeof(uint64_t);
    if (count > 32u) {
        handles = (uint32_t *)IOMalloc(hbytes);
        if (!handles) return ENOMEM;
    }
    if (isTimeline && uPoints) {
        points = (count > 32u) ? (uint64_t *)IOMalloc(pbytes) : stackP;
        if (!points) {
            if (handles != stackH) IOFree(handles, hbytes);
            return ENOMEM;
        }
    }
    int err = 0;
    if (copyin((user_addr_t)uHandles, handles, hbytes) != 0) err = EFAULT;
    if (err == 0 && points && copyin((user_addr_t)uPoints, points, pbytes) != 0) err = EFAULT;

    /* Compute uptime ns deadline (0 = immediate poll; UINT64_MAX = infinite wait) */
    uint64_t startNs = k_now_ns();
    uint64_t deadlineNs = 0ULL;
    if (flags & LS_DRM_SYNCOBJ_WAIT_FLAGS_REL_TIMEOUT) {
        if (timeoutNs <= 0)             deadlineNs = 0ULL;
        else if (timeoutNs == INT64_MAX) deadlineNs = UINT64_MAX;
        else                             deadlineNs = startNs + (uint64_t)timeoutNs;
    } else {
        if (timeoutNs <= 0)             deadlineNs = 0ULL;
        else if (timeoutNs == INT64_MAX) deadlineNs = UINT64_MAX;
        else                             deadlineNs = (uint64_t)timeoutNs;
    }
    uint32_t coreFlags = flags & ~LS_DRM_SYNCOBJ_WAIT_FLAGS_REL_TIMEOUT;
    uint32_t firstSignaled = 0u;
    uint32_t submitSpins = 0u;
    bool     didWait = false;
    bool     didReset = false;
    bool     loggedWaitSubmit = false;

    while (err == 0) {
        uint64_t waitFence = 0ULL;
        uint64_t fenceOff  = 0ULL;
        const uint8_t *bar0 = nullptr;
        int eval = LS_SYNCOBJ_EVAL_READY;
        uint32_t startReset = gResetCount;

        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) {
            err = ENXIO;
        } else if (sl.faulted) {
            err = ENODEV;
        } else if (sl.suspended) {
            err = EAGAIN;
        } else if (sl.readOnly) {
            eval = LS_SYNCOBJ_EVAL_READY;
        } else {
            err = ensureRenderInitedLocked(sl);
            if (err == 0) {
                lsdrm_set_current_owner_locked(sl.rdev);
                eval = ls_render_syncobj_eval_wait(sl.rdev, handles, points, count, coreFlags,
                                                   &waitFence, &firstSignaled);
                if (eval < 0) {
                    err = -eval;
                } else if (eval == LS_SYNCOBJ_EVAL_WAIT_FENCE) {
                    fenceOff = ls_render_get_fence_vram_off(sl.rdev);
                    bar0 = sl.bar0Map ? (const uint8_t *)sl.bar0Map->getVirtualAddress() : nullptr;
                }
            }
        }
        IOLockUnlock(gLock);

        if (err != 0) break;
        if (eval == LS_SYNCOBJ_EVAL_READY) break;

        /* Immediate poll (timeout == 0): return ETIMEDOUT without blocking or incrementing hang timeout count */
        if (deadlineNs == 0ULL) {
            err = ETIMEDOUT;
            break;
        }

        uint64_t now = k_now_ns();
        if (deadlineNs != UINT64_MAX && now >= deadlineNs) {
            OSIncrementAtomic((volatile SInt32 *)&gSyncobjTimeouts);
            err = ETIMEDOUT;
            break;
        }

        didWait = true;
        if (eval == LS_SYNCOBJ_EVAL_WAIT_FENCE) {
            if (!bar0) { err = ENXIO; break; }
            volatile uint64_t *fv = (volatile uint64_t *)(bar0 + fenceOff);
            const uint32_t waitCapMs = lsdrm_effective_wait_cap_ms(lsdrm_is_ws_caller());
            const uint64_t resetThreshMs = lsdrm_hang_reset_threshold_ms(waitCapMs);
            int wr = lsdrm_wait_fence_deadline(fv, waitFence, deadlineNs, waitCapMs, &gSlots[s].gone, &startReset);
            if (wr == ENXIO || wr == ENODEV) { err = wr; break; }
            if (wr == ETIMEDOUT) {
                uint64_t waitedMs = (k_now_ns() - startNs) / 1000000ULL;
                if ((deadlineNs == UINT64_MAX || waitedMs >= resetThreshMs) &&
                    gAutoResetOnHang && !gSlots[s].suspended && !didReset) {
                    didReset = true;
                    lsdrm_do_soft_reset(s, "syncobj_wait_timeout", true, startReset);
                    continue; /* re-evaluate: reset retired all pending syncobjs */
                }
                OSIncrementAtomic((volatile SInt32 *)&gSyncobjTimeouts);
                err = ETIMEDOUT;
                break;
            }
            continue; /* fence reached -> re-evaluate to latch state & compute first_signaled */
        }

        /* LS_SYNCOBJ_EVAL_WAIT_SUBMIT: wait for another thread to submit fence / CPU-signal */
        if (gSlots[s].gone) { err = ENXIO; break; }
        if (gSlots[s].faulted || gGpuFaulted != 0) { err = ENODEV; break; }
        if (!loggedWaitSubmit && (now - startNs) >= 5000000000ULL) {
            loggedWaitSubmit = true;
            if (!isTimeline) {
                /* Binary syncobj (e.g. vkWaitForFences) stuck >5s without any submitted fence
                 * (e.g. UMD ignored a failed LS_GF_CS): drain Ring0 last_fence up to 2s, mark stuck
                 * binary handle(s) signaled, log, and return 0 so WindowServer never hits 40s watchdog! */
                uint64_t drainTarget = 0ULL;
                uint64_t drainOff    = 0ULL;
                const uint8_t *drainBar0 = nullptr;
                uint32_t drainStartReset = gResetCount;
                IOLockLock(gLock);
                LsDRMSlot &sl1 = gSlots[s];
                if (sl1.used && !sl1.gone && !sl1.readOnly && sl1.rdev) {
                    drainTarget = ls_render_get_last_fence(sl1.rdev);
                    drainOff    = ls_render_get_fence_vram_off(sl1.rdev);
                    drainBar0   = sl1.bar0Map ? (const uint8_t *)sl1.bar0Map->getVirtualAddress() : nullptr;
                }
                IOLockUnlock(gLock);
                int drainRc = 0;
                uint64_t hwCur = 0ULL;
                if (drainTarget > 0ULL && drainBar0) {
                    volatile uint64_t *fv = (volatile uint64_t *)(drainBar0 + drainOff);
                    drainRc = lsdrm_wait_fence(fv, drainTarget, 2000u, &gSlots[s].gone, &drainStartReset);
                    hwCur   = *fv;
                }
                uint32_t sigCnt = (coreFlags & LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) ? count : 1u;
                IOLockLock(gLock);
                LsDRMSlot &sl2 = gSlots[s];
                if (sl2.used && !sl2.gone && !sl2.readOnly && sl2.rdev) {
                    lsdrm_set_current_owner_locked(sl2.rdev);
                    (void)ls_render_syncobj_signal(sl2.rdev, handles, sigCnt);
                }
                IOLockUnlock(gLock);
                LSDRM_ERR("syncobj WAIT_SUBMIT >5s binary fallback (pid=%d count=%u h0=%u flags=0x%x drain_target=%llu hw=%llu drain_rc=%d) -> signaled %u & return 0",
                          proc_selfpid(), count, handles[0], coreFlags,
                          (unsigned long long)drainTarget, (unsigned long long)hwCur, drainRc, sigCnt);
                firstSignaled = 0u;
                err = 0;
                break;
            }
            LSDRM_ERR("syncobj WAIT_SUBMIT >5s (pid=%d count=%u flags=0x%x)", proc_selfpid(), count, coreFlags);
        }
        uint64_t remUs = (deadlineNs == UINT64_MAX) ? 1000ULL : ((deadlineNs - now) / 1000ULL);
        if (submitSpins < 20u || remUs < 1000ULL) {
            uint32_t stepUs = (remUs > 200ULL) ? 200u : (remUs > 0ULL ? (uint32_t)remUs : 1u);
            uint64_t dl = 0;
            clock_interval_to_deadline(stepUs, kMicrosecondScale, &dl);
            clock_delay_until(dl);
            submitSpins++;
        } else {
            IOSleep(1);
        }
    }

    if (err == 0) {
        if (isTimeline) ((ls_drm_syncobj_timeline_wait *)data)->first_signaled = firstSignaled;
        else            ((ls_drm_syncobj_wait *)data)->first_signaled          = firstSignaled;
        if (didWait) lsdrm_try_poll_gpu_time(s);
    }

    if (handles != stackH) IOFree(handles, hbytes);
    if (points && points != stackP) IOFree(points, pbytes);
    return err;
}

/* 1.3.37 Lock-split VPU VCMD ioctl dispatcher (called with ZERO locks held):
 *   - VC9000D (0x25..0x2b, 0x58000) holds ONLY gVpuDecLock;
 *   - VC9000E (0x40..0x48, 0x60000/0x62000) holds ONLY gVpuEncLock;
 *   - gLock is acquired ONLY briefly (~1 us) for lazy init, ban check, hw_pid_vpu_pins
 *     pin/unpin (preventing Ring0/Ring1 LRU eviction of in-flight VPU proc_id), and
 *     accounting — NEVER held across vcmd_exec_sync (0.5-16 ms)!
 *   - Lock order strictly obeys gMailboxLock -> gVpuDecLock -> gVpuEncLock -> gLock. */
static int lsdrm_dispatch_vpu_ioctl(int s, uint32_t gfCmd, void *data, uint64_t ownerId) {
    const bool isDec = (ls_vpu_is_dec_cmd(gfCmd) != 0);
    const bool isEnc = (ls_vpu_is_enc_cmd(gfCmd) != 0);
    if (!isDec && !isEnc) return EINVAL;
    IOLock *vpuLock = isDec ? gVpuDecLock : gVpuEncLock;
    if (!vpuLock || !gLock) return ENXIO;

    const bool isLinkRun  = (gfCmd == LS_VCMD_DEC_LINK_RUN_CMDBUF || gfCmd == LS_VCMD_ENC_LINK_RUN_CMDBUF);
    const bool isGetParam = (gfCmd == LS_VCMD_DEC_GET_CMDBUF_PARAM || gfCmd == LS_VCMD_ENC_GET_CMDBUF_PARAM);

    uint64_t bpBudgetEnd = 0ULL;
    bool     bpDidReset  = false;
    ls_vpu_state *vpu = nullptr;
    ls_vpu_mmu_info mmu {};
    uint64_t mapPhys = 0ULL, mapSz = 0ULL;

    for (;;) {
        IOLockLock(vpuLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) {
            IOLockUnlock(gLock);
            IOLockUnlock(vpuLock);
            return ENXIO;
        }
        if (sl.faulted) {
            IOLockUnlock(gLock);
            IOLockUnlock(vpuLock);
            return ENODEV;
        }
        if (sl.suspended) {
            IOLockUnlock(gLock);
            IOLockUnlock(vpuLock);
            return EAGAIN;
        }
        int initErr = ensureRenderInitedLocked(sl);
        if (initErr != 0) {
            IOLockUnlock(gLock);
            IOLockUnlock(vpuLock);
            return initErr;
        }
        if (!sl.vpu) {
            IOLockUnlock(gLock);
            IOLockUnlock(vpuLock);
            return ENODEV;
        }
        lsdrm_set_current_owner_locked(sl.rdev);

        if (isLinkRun) {
            if (sl.rdev && ls_render_is_owner_banned(sl.rdev, ownerId)) {
                ls_render_note_banned_reject(sl.rdev);
                IOLockUnlock(gLock);
                IOLockUnlock(vpuLock);
                return EIO;
            }
            int procId = 0;
            uint32_t l0Shr9 = 0;
            int mrc = sl.rdev ? ls_render_vpu_pin_vm_mmu(sl.rdev, ownerId, &procId, &l0Shr9) : -ENODEV;
            if (mrc == -EAGAIN) {
                if (bpBudgetEnd == 0ULL) bpBudgetEnd = k_now_ns() + 5000000000ULL;
                uint64_t waitFence = ls_render_get_pending_wait_fence(sl.rdev);
                uint64_t fenceOff  = ls_render_get_fence_vram_off(sl.rdev);
                const uint8_t *bar0 = sl.bar0Map ? (const uint8_t *)sl.bar0Map->getVirtualAddress() : nullptr;
                uint32_t startReset = gResetCount;
                IOLockUnlock(gLock);
                IOLockUnlock(vpuLock);
                volatile uint64_t *fv = bar0 ? (volatile uint64_t *)(bar0 + fenceOff) : nullptr;
                int berr = lsdrm_backpressure_wait_unlocked(s, fv, waitFence, bpBudgetEnd, startReset, &bpDidReset);
                if (berr != 0) return berr;
                continue;
            }
            if (mrc == 0) {
                mmu.valid       = 1;
                mmu.proc_id     = procId;
                mmu.l0_off_shr9 = l0Shr9;
            }
        }
        if (isGetParam) {
            uint64_t vpuOff = isDec ? sl.vpuDecOff : sl.vpuEncOff;
            mapSz   = isDec ? LS_VPU_DEC_TOTAL_POOL_SIZE : LS_VPU_ENC_TOTAL_POOL_SIZE;
            mapPhys = sl.bar0Phys + vpuOff;
        }
        vpu = sl.vpu;
        IOLockUnlock(gLock);
        break;
    }

    const uint32_t myBit    = isDec ? 1u : 2u;
    const uint32_t otherBit = isDec ? 2u : 1u;
    uint64_t tStart = 0ULL;
    if (isLinkRun) {
        tStart = k_now_ns();
        uint32_t prev = __atomic_fetch_or(&gVpuActiveMask, myBit, __ATOMIC_ACQ_REL);
        if (prev & otherBit) {
            OSIncrementAtomic((volatile SInt32 *)&gVpuParallelHits);
        }
    }

    int rc = ls_vpu_ioctl_ex(vpu, gfCmd, data, ownerId, isLinkRun ? &mmu : nullptr);

    uint64_t elapsedNs = 0ULL;
    if (isLinkRun) {
        __atomic_fetch_and(&gVpuActiveMask, ~myBit, __ATOMIC_RELEASE);
        uint64_t tEnd = k_now_ns();
        elapsedNs = (tEnd > tStart) ? (tEnd - tStart) : 200000ULL;
    }

    if (isDec) __atomic_store_n(&gVpuDecJobs, vpu->dec_jobs, __ATOMIC_RELEASE);
    else       __atomic_store_n(&gVpuEncJobs, vpu->enc_jobs, __ATOMIC_RELEASE);

    if (mmu.valid || (isLinkRun && rc == 0)) {
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (sl.used && !sl.gone && sl.rdev) {
            if (mmu.valid) {
                ls_render_vpu_unpin_procid(sl.rdev, mmu.proc_id);
            }
            if (isLinkRun && rc == 0) {
                lsdrm_set_current_owner_locked(sl.rdev);
                ls_render_note_vpu_submit(sl.rdev, ownerId, elapsedNs ? elapsedNs : 200000ULL);
            }
        }
        IOLockUnlock(gLock);
    }

    IOLockUnlock(vpuLock);

    if (rc == 0 && isGetParam) {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            mapPhys, mapSz, kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift), TASK_NULL);
        if (!md) return ENOMEM;
        task_t t = current_task();
        IOMemoryMap *m = md->createMappingInTask(t, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        md->release();
        if (!m) return ENOMEM;
        uint64_t uva = (uint64_t)m->getAddress();
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        int freeSlot = (sl.used && !sl.gone) ? umapAllocInsertLocked(sl, 0u, t, uva, m) : -1;
        if (freeSlot < 0) {
            IOLockUnlock(gLock);
            m->release();
            return ENOMEM;
        }
        IOLockUnlock(gLock);
        /* Fill userspace virtual addresses directly (replaces Linux vm_mmap) */
        uint64_t *q = (uint64_t *)data;
        if (isDec) {
            /* virt_cmdbuf_addr at +0x00, virt_status_cmdbuf_addr at +0x20 */
            q[0] = uva;
            q[4] = uva + LS_VPU_CMDBUF_POOL_SIZE;
        } else {
            /* cmd_virt_addr at +0x00, status_virt_addr at +0x20, reg_virt_addr at +0x48 */
            q[0] = uva;
            q[4] = uva + LS_VPU_CMDBUF_POOL_SIZE;
            q[9] = uva + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        }
        return 0;
    }

    return rc < 0 ? -rc : rc;
}

/* ---- 1.3.70 M2 Root-Only Admin Bridge (/dev/dri/cardN ioctl 0x38 + sysctls) ---- */
static bool lsdrm_bar2_ro_range_ok(uint32_t addr, uint32_t len, uint64_t bar2Len) {
    if (len == 0u || len > LS_DRM_ADMIN_MAX_CHUNK_BYTES) return false;
    if ((addr & 3u) != 0u || (len & 3u) != 0u) return false;
    uint64_t end = (uint64_t)addr + (uint64_t)len;
    if (end > bar2Len) return false;
    /* Whitelisted read-only windows (zero FIFO / write-sensitive / read-clear registers):
     *   1) 0x010000..0x020000: CPIA Ring head/tail, dynamic CG (0x10768..6C), C3D busy (0x1078C), MHU/MHB cfg (0x18000..0x1DF00)
     *   2) 0x070000..0x0B0000: 256 KiB ARM32 MCU SRAM (FW, BoardCfg, runtime globals, stacks)
     *   3) 0x22C000..0x22F400: MSI, DMC/FB config, Mailbox, GPC mask & VF info
     *   4) 0x271000..0x271020: SPI Master Controller status registers
     *   5) 0x280000..0x283000: PCIe DBI, ReBAR cap/ctrl (0x280184..94), LCRC & local link error counters (0x28220C..0x282D04)
     *   6) 0x300000..0x3C0000: 6-channel GDDR6 memory controller status, perf & thermal registers */
    if (addr >= 0x010000u && end <= 0x020000ULL) return true;
    if (addr >= 0x070000u && end <= 0x0B0000ULL) return true;
    if (addr >= 0x22C000u && end <= 0x22F400ULL) return true;
    if (addr >= 0x271000u && end <= 0x271020ULL) return true;
    if (addr >= 0x280000u && end <= 0x283000ULL) return true;
    if (addr >= 0x300000u && end <= 0x3C0000ULL) return true;
    return false;
}

static int lsdrm_handle_admin_ioctl(int s, ls_drm_admin_req *req, bool isCardNode) {
    if (!isCardNode || !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    if (gAdminBootOff != 0) return EPERM;
    if (!req || req->abi_version != LS_DRM_ADMIN_ABI_VERSION) return EINVAL;
    if (s < 0 || s >= kMaxDevices || !gMailboxLock || !gLock) return ENXIO;

    req->hw_rc = 0;

    switch (req->op) {
    case LS_ADMIN_OP_GET_CAPS: {
        IOLockLock(gMailboxLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) {
            IOLockUnlock(gLock);
            IOLockUnlock(gMailboxLock);
            return ENXIO;
        }
        bool ro   = sl.readOnly;
        bool susp = sl.suspended;
        bool flt  = sl.faulted;
        uint64_t bar2Len = sl.bar2Map ? (uint64_t)sl.bar2Map->getLength() : 0ULL;
        uint8_t *mmio    = (sl.bar2Map && bar2Len >= kMinMmioLen)
                         ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        IOLockUnlock(gLock);

        uint32_t caps = 0u;
        uint32_t fanRaw = 0xfeu;
        if (mmio && !flt && !susp) {
            caps |= LS_ADMIN_CAP_BAR2_RO;
            fanRaw = ls_gf_get_hw_fan_mode_raw(mmio);
            if (!ro) {
                caps |= LS_ADMIN_CAP_FAN_CTRL | LS_ADMIN_CAP_PVT18;
                if (bar2Len >= kMinSpiMmioLen) {
                    caps |= LS_ADMIN_CAP_SPI_RO;
                }
            }
        }
        IOLockUnlock(gMailboxLock);

        req->flags    = caps;
        req->arg0     = (uint32_t)gFanMode;
        req->arg1     = ((fanRaw & 0xffu) << 8) | (gFanManualPct & 0xffu);
        req->bar2_len = bar2Len;
        return 0;
    }

    case LS_ADMIN_OP_SET_FAN: {
        uint32_t mode = req->arg0;
        uint32_t pct  = req->arg1;
        if (mode > 3u || pct > 100u) return EINVAL;
        if (mode == 3u && pct < 20u && (req->flags & LS_ADMIN_FAN_ALLOW_LOW) == 0u) {
            return EINVAL;
        }

        IOLockLock(gMailboxLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENXIO; }
        if (sl.readOnly)         { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENOTSUP; }
        if (sl.faulted)          { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENODEV; }
        if (sl.suspended)        { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return EAGAIN; }
        uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen)
                      ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        IOLockUnlock(gLock);
        if (!mmio) { IOLockUnlock(gMailboxLock); return ENXIO; }

        int rc = ls_gf_set_hw_fan_mode(mmio, mode, pct);
        if (rc == 0) {
            gFanMode = (int)mode;
            if (mode == 3u) gFanManualPct = pct;
            lsdrm_holdoff_mcu_sensors_locked();
            IOSleep(5);
        }
        IOLockUnlock(gMailboxLock);

        req->hw_rc = rc;
        IOLog("LsDRM: admin set_fan slot=%d mode=%u pct=%u rc=%d\n", s, mode, pct, rc);
        if (rc == 0)  return 0;
        if (rc == -2) return ENOTSUP;
        return EIO;
    }

    case LS_ADMIN_OP_READ_PVT18: {
        IOLockLock(gMailboxLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENXIO; }
        if (sl.readOnly)         { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENOTSUP; }
        if (sl.faulted)          { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENODEV; }
        if (sl.suspended)        { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return EAGAIN; }
        uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen)
                      ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        IOLockUnlock(gLock);
        if (!mmio) { IOLockUnlock(gMailboxLock); return ENXIO; }

        uint32_t lvt[6], ulvt[6], svt[6];
        int rc = ls_gf_query_hw_pvt18(mmio, lvt, ulvt, svt);
        IOLockUnlock(gMailboxLock);

        req->hw_rc = rc;
        if (rc != 0) return (rc == -2) ? ENOTSUP : EIO;
        for (uint32_t i = 0; i < 6u; i++) {
            req->data[i]       = lvt[i];
            req->data[6u + i]  = ulvt[i];
            req->data[12u + i] = svt[i];
        }
        return 0;
    }

    case LS_ADMIN_OP_BAR2_READ: {
        uint32_t addr = req->addr;
        uint32_t len  = req->len;
        if (req->user_ptr == 0ULL || len == 0u || len > LS_DRM_ADMIN_MAX_CHUNK_BYTES ||
            (addr & 3u) != 0u || (len & 3u) != 0u) {
            return EINVAL;
        }
        uint32_t *kbuf = (uint32_t *)IOMalloc(len);
        if (!kbuf) return ENOMEM;

        IOLockLock(gMailboxLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return ENXIO; }
        if (sl.faulted)          { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return ENODEV; }
        if (sl.suspended)        { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return EAGAIN; }
        uint64_t bar2Len = sl.bar2Map ? (uint64_t)sl.bar2Map->getLength() : 0ULL;
        const volatile uint8_t *mmio = (sl.bar2Map && lsdrm_bar2_ro_range_ok(addr, len, bar2Len))
                                     ? (const volatile uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        IOLockUnlock(gLock);
        if (!mmio) {
            IOLockUnlock(gMailboxLock);
            IOFree(kbuf, len);
            return EINVAL;
        }

        uint32_t nwords = len / 4u;
        for (uint32_t i = 0; i < nwords; i++) {
            kbuf[i] = k_mmio_r32(mmio + addr + i * 4u);
        }
        IOLockUnlock(gMailboxLock);

        int cerr = copyout(kbuf, (user_addr_t)req->user_ptr, len);
        IOFree(kbuf, len);
        return cerr;
    }

    case LS_ADMIN_OP_SPI_JEDEC_ID: {
        IOLockLock(gMailboxLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENXIO; }
        if (sl.readOnly)         { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENOTSUP; }
        if (sl.faulted)          { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return ENODEV; }
        if (sl.suspended)        { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); return EAGAIN; }
        uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinSpiMmioLen)
                      ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        IOLockUnlock(gLock);
        if (!mmio) { IOLockUnlock(gMailboxLock); return ENOTSUP; }

        uint32_t jid = 0u;
        int rc = ls_gf_spi_read_jedec_id(mmio, &jid);
        IOLockUnlock(gMailboxLock);

        req->hw_rc   = rc;
        req->data[0] = jid;
        if (rc == 0)   return 0;
        if (rc == -19) return ENODEV;
        return ETIMEDOUT;
    }

    case LS_ADMIN_OP_SPI_READ: {
        uint32_t addr = req->addr;
        uint32_t len  = req->len;
        if (req->user_ptr == 0ULL || len == 0u || len > LS_DRM_ADMIN_MAX_CHUNK_BYTES ||
            (addr & 3u) != 0u || (len & 3u) != 0u ||
            (uint64_t)addr + (uint64_t)len > 0x1000000ULL) {
            return EINVAL;
        }
        uint32_t *kbuf = (uint32_t *)IOMalloc(len);
        if (!kbuf) return ENOMEM;

        IOLockLock(gMailboxLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[s];
        if (!sl.used || sl.gone) { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return ENXIO; }
        if (sl.readOnly)         { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return ENOTSUP; }
        if (sl.faulted)          { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return ENODEV; }
        if (sl.suspended)        { IOLockUnlock(gLock); IOLockUnlock(gMailboxLock); IOFree(kbuf, len); return EAGAIN; }
        uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinSpiMmioLen)
                      ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        IOLockUnlock(gLock);
        if (!mmio) {
            IOLockUnlock(gMailboxLock);
            IOFree(kbuf, len);
            return ENOTSUP;
        }

        int rc = ls_gf_spi_read_words(mmio, addr, kbuf, len / 4u);
        IOLockUnlock(gMailboxLock);

        req->hw_rc = rc;
        int err = 0;
        if (rc == 0) {
            err = copyout(kbuf, (user_addr_t)req->user_ptr, len);
        } else {
            err = (rc == -19) ? ENODEV : ETIMEDOUT;
        }
        IOFree(kbuf, len);
        return err;
    }

    default:
        return ENOTSUP;
    }
}

static int lsdrm_dispatch_ioctl(int s, u_long cmd, caddr_t data, IOService *directAccel = nullptr, bool isCardNode = false) {
    if (s < 0 || s >= kMaxDevices) return ENXIO;

    const unsigned group = (unsigned)IOCGROUP(cmd);
    const unsigned nr    = (unsigned)(cmd & 0xffu);
    if (group != LS_DRM_IOCTL_BASE) return ENOTTY;

    /* 1.3.70 M2 Root-only Admin Bridge (0x38): card node + euid==0 ONLY, runs OUTSIDE gLock */
    if (nr == LS_DRM_ADMIN_IOCTL_NR) {
        if (IOCPARM_LEN(cmd) < sizeof(ls_drm_admin_req)) return EINVAL;
        return lsdrm_handle_admin_ioctl(s, (ls_drm_admin_req *)data, isCardNode);
    }

    /* Standard DRM syncobj ioctls (0xbf/0xc0/0xc3/0xc4/0xc5/0xca/0xcb/0xcc):
     * copyin/copyout and fence waits run OUTSIDE gLock! */
    if (nr == 0xbf || nr == 0xc0 || nr == 0xc3 || nr == 0xc4 ||
        nr == 0xc5 || nr == 0xca || nr == 0xcb || nr == 0xcc) {
        return lsdrm_handle_syncobj_ioctl(s, nr, cmd, data);
    }

    /* LS_DRM_IOCTL_SURF_DIRTY (0x3c): dispatch OUTSIDE gLock to preserve family-lock -> gLock ordering */
    if (nr == 0x3c) {
        return lsdrm_handle_surf_dirty(s, directAccel, current_task(), (ls_drm_surf_dirty *)data);
    }

    /* LS_DRM_IOCTL_SURF_OPEN (0x3b) / SURF_OPEN_V2 (0x3a): pin IOSurface in LsAccel OUTSIDE gLock first
     * so shared VRAM stays alive until IOSurface destruction (LsVkResource::free).
     * EXISTING_ONLY (WindowServer consumer fast path) skips LsAccel pin completely so non-shared
     * WindowServer scanout/private surfaces return ENOENT in ~1 us with zero pin IPC. */
    uint64_t pinnedSurfBytes = 0;
    if (nr == 0x3a) {
        if (IOCPARM_LEN(cmd) < sizeof(ls_drm_surf_open_v2)) return EINVAL;
        auto *req = (ls_drm_surf_open_v2 *)data;
        if (!gSurfShareEnabled || gSurfShareBootOff) return ENOTSUP;
        if ((req->flags & LS_SURF_OPEN_IN_TILED) && !gSurfShareTiledEnabled) return ENOTSUP;
        if ((req->flags & LS_SURF_OPEN_IN_EXISTING_ONLY) == 0u) {
            int pinErr = lsdrm_handle_surf_pin(s, directAccel, current_task(),
                                               req->surface_id, req->plane, &pinnedSurfBytes);
            if (pinErr != 0) return pinErr;
        }
    } else if (nr == 0x3b) {
        auto *req = (ls_drm_surf_open *)data;
        int pinErr = lsdrm_handle_surf_pin(s, directAccel, current_task(),
                                           req->surface_id, req->plane, &pinnedSurfBytes);
        if (pinErr != 0) return pinErr;
    }

    /* Fast path for read-only metadata ioctls */
    if (nr == 0x00 || nr == 0x01 || nr == 0x0c || nr == 0x15 || nr == (LS_DRM_COMMAND_BASE + LS_GF_QUERY_CARD_INFO)) {
        IOLockLock(gLock);
        bool live = gSlots[s].used && !gSlots[s].gone;
        bool ro   = gSlots[s].readOnly;
        ls_drm_pciinfo pci = gSlots[s].pci;
        ls_adapter_info ai = gSlots[s].cardInfo;
        char uniq[32];
        memcpy(uniq, gSlots[s].unique, sizeof uniq);
        IOLockUnlock(gLock);
        if (!live) return ENXIO;

        switch (nr) {
        case 0x00: { /* LS_DRM_IOCTL_VERSION */
            auto *v = (ls_drm_version *)data;
            v->version_major = 2; v->version_minor = 62; v->version_patchlevel = 0;
            int err = copyString(kDriverName, &v->name_len, v->name);
            if (!err) err = copyString(kDriverDate, &v->date_len, v->date);
            if (!err) err = copyString(kDriverDesc, &v->desc_len, v->desc);
            return err;
        }
        case 0x01: { /* LS_DRM_IOCTL_GET_UNIQUE */
            auto *u = (ls_drm_unique *)data;
            return copyString(uniq, &u->unique_len, u->unique);
        }
        case 0x0c: { /* LS_DRM_IOCTL_GET_CAP */
            auto *c = (ls_drm_get_cap *)data;
            if (ro) { c->value = 0; return 0; }
            c->value = (c->capability == LS_DRM_CAP_SYNCOBJ ||
                        c->capability == LS_DRM_CAP_SYNCOBJ_TIMELINE ||
                        c->capability == LS_DRM_CAP_PRIME) ? 1 : 0;
            return 0;
        }
        case 0x15: /* LS_DRM_IOCTL_GET_PCIINFO */
            *(ls_drm_pciinfo *)data = pci;
            return 0;
        default:   /* LS_GF_QUERY_CARD_INFO */
            *(ls_adapter_info *)data = ai;
            return 0;
        }
    }

    /* 1.3.37 Hantro VC9000D / VC9000E VCMD ioctls (0x25..0x2b dec, 0x40..0x48 enc):
     * dispatch OUTSIDE gLock under independent gVpuDecLock / gVpuEncLock! */
    if (nr >= LS_DRM_COMMAND_BASE && nr <= LS_DRM_COMMAND_BASE + 0x55u) {
        uint32_t gfCmd = nr - LS_DRM_COMMAND_BASE;
        if (ls_vpu_is_vcmd_cmd(gfCmd)) {
            if (IOCPARM_LEN(cmd) == 0) return 0;
            return lsdrm_dispatch_vpu_ioctl(s, gfCmd, (void *)data, (uint64_t)(uintptr_t)current_task());
        }
    }

    /* High-priority yield hint: if WindowServer is entering LS_GF_CS, announce immediately
     * BEFORE acquiring gLock so normal apps (e.g. Chrome WebGL) pause for 100 us to yield Ring0. */
    HighPrioGuard wsCsGuard;
    if (nr == (LS_DRM_COMMAND_BASE + LS_GF_CS) && gWsPid > 0 && proc_selfpid() == gWsPid) {
        wsCsGuard.enter();
    }

    /* Render-mutating / mapping ioctls */
    IOLockLock(gLock);
    LsDRMSlot &sl = gSlots[s];
    if (!sl.used || sl.gone) { IOLockUnlock(gLock); return ENXIO; }
    if (sl.faulted) { IOLockUnlock(gLock); return ENODEV; }
    if (sl.suspended) { IOLockUnlock(gLock); return EAGAIN; }

    int initErr = ensureRenderInitedLocked(sl);
    if (initErr != 0) { IOLockUnlock(gLock); return initErr; }
    lsdrm_set_current_owner_locked(sl.rdev);

    /* LS_DRM_IOCTL_GEM_CLOSE */
    if (nr == 0x09) {
        auto *gc = (ls_drm_gem_close *)data;
        task_t t = current_task();
        IOMemoryMap *stale[16];
        int nStale = 0;
        if (sl.umaps && sl.umapBoBuckets && gc->handle) {
            int cur = sl.umapBoBuckets[umapHashBo(t, gc->handle)];
            while (cur >= 0) {
                int next = sl.umaps[cur].nextBo;
                if (sl.umaps[cur].used && sl.umaps[cur].task == t && sl.umaps[cur].boHandle == gc->handle) {
                    IOMemoryMap *mp = sl.umaps[cur].map;
                    umapRemoveLocked(sl, cur);
                    if (nStale < 16) stale[nStale++] = mp;
                    else if (mp) mp->release();
                }
                cur = next;
            }
        }
        int rc = ls_render_gem_close(sl.rdev, gc->handle);
        IOLockUnlock(gLock);
        for (int i = 0; i < nStale; i++) if (stale[i]) stale[i]->release();
        return rc < 0 ? -rc : 0;
    }

    /* LS_DRM_IOCTL_SURF_OPEN_V2 (0x3a): 2D Tiled / EXISTING_ONLY shared IOSurface VRAM open */
    if (nr == 0x3a) {
        auto *req = (ls_drm_surf_open_v2 *)data;
        if (!gSurfShareEnabled || gSurfShareBootOff) {
            IOLockUnlock(gLock);
            return ENOTSUP;
        }
        if ((req->flags & LS_SURF_OPEN_IN_TILED) && !gSurfShareTiledEnabled) {
            IOLockUnlock(gLock);
            return ENOTSUP;
        }
        ls_surf_open_meta meta {};
        meta.flags       = req->flags;
        meta.width       = req->width;
        meta.height      = req->height;
        meta.row_pitch   = req->row_pitch;
        meta.bpp         = req->bpp;
        meta.pru_gce_fmt = req->pru_gce_fmt;
        uint64_t allocSz = (pinnedSurfBytes > req->size) ? pinnedSurfBytes : req->size;
        uint32_t kpin    = (req->flags & LS_SURF_OPEN_IN_EXISTING_ONLY) ? 0u : 1u;
        uint32_t h = 0, outFlags = 0;
        uint64_t actualSz = 0;
        int rc = ls_render_surf_open_ex(sl.rdev, req->surface_id, req->plane, allocSz,
                                        kpin, &meta, &h, &actualSz, &outFlags);
        if (rc == 0) {
            for (int i = 0; i < kMaxScanoutSurfs; i++) {
                if (sl.vramSurfs[i].used && sl.vramSurfs[i].surfaceId == req->surface_id) {
                    lsdrm_clear_vram_surf_locked(sl.vramSurfs[i]);
                    ls_render_blit_vram_invalidate(sl.rdev, req->surface_id);
                }
            }
        }
        IOLockUnlock(gLock);
        if (rc != 0) return -rc;
        req->handle      = h;
        req->flags       = outFlags;
        req->actual_size = actualSz;
        return 0;
    }

    /* LS_DRM_IOCTL_SURF_OPEN (0x3b): open or create kernel-pinned cross-process high-VRAM IOSurface backing */
    if (nr == 0x3b) {
        auto *req = (ls_drm_surf_open *)data;
        if (!gSurfShareEnabled || gSurfShareBootOff) {
            IOLockUnlock(gLock);
            return ENOTSUP;
        }
        uint64_t allocSz = (pinnedSurfBytes > req->size) ? pinnedSurfBytes : req->size;
        uint32_t h = 0, created = 0;
        uint64_t actualSz = 0;
        int rc = ls_render_surf_open(sl.rdev, req->surface_id, req->plane, allocSz,
                                     1u /* kernel_pin owned by LsVkResource */,
                                     &h, &actualSz, &created);
        if (rc == 0) {
            /* Invalidate any pre-surfshare private scanout entry so LsDRMBlitSurface never blits stale VRAM */
            for (int i = 0; i < kMaxScanoutSurfs; i++) {
                if (sl.vramSurfs[i].used && sl.vramSurfs[i].surfaceId == req->surface_id) {
                    lsdrm_clear_vram_surf_locked(sl.vramSurfs[i]);
                    ls_render_blit_vram_invalidate(sl.rdev, req->surface_id);
                }
            }
        }
        IOLockUnlock(gLock);
        if (rc != 0) return -rc;
        req->handle      = h;
        req->flags       = created ? 1u : 0u;
        req->actual_size = actualSz;
        return 0;
    }

    /* LS_DRM_IOCTL_SURF_PUBLISH: WindowServer zero-copy VRAM scanout surface query/publish/unpublish */
    if (nr == 0x3d) {
        auto *req = (ls_drm_surf_publish *)data;
        uint64_t oid = (uint64_t)(uintptr_t)current_task();
        uint32_t op = req->flags & LS_SURF_PUB_OP_MASK;
        if (op == LS_SURF_PUB_UNPUBLISH) {
            bool dropped = false;
            for (int i = 0; i < kMaxScanoutSurfs; i++) {
                if (sl.vramSurfs[i].used &&
                    sl.vramSurfs[i].surfaceId == req->surface_id &&
                    sl.vramSurfs[i].ownerId == oid) {
                    lsdrm_clear_vram_surf_locked(sl.vramSurfs[i]);
                    dropped = true;
                }
            }
            if (req->surface_id) ls_render_blit_vram_invalidate(sl.rdev, req->surface_id);
            if (dropped) gZeroCopyUnpublishes++;
            req->is_scanout = 0u;
            IOLockUnlock(gLock);
            return 0;
        }
        bool isScan = (gZeroCopyEnabled != 0) && lsdrm_is_scanout_surf_locked(sl, req->surface_id);
        uint32_t pubSeed = req->is_scanout;
        bool     hasSeed = (req->flags & LS_SURF_PUB_FLAG_SEED) != 0u;
        req->is_scanout = isScan ? 1u : 0u;
        if (op == LS_SURF_PUB_QUERY) {
            IOLockUnlock(gLock);
            return 0;
        }
        if (op != LS_SURF_PUB_PUBLISH || !isScan || !req->gpu_va ||
            req->bytes < 4096ULL || (req->gpu_va & 4095ULL) != 0) {
            IOLockUnlock(gLock);
            return EINVAL;
        }
        int dstIdx = -1;
        for (int i = 0; i < kMaxScanoutSurfs; i++) {
            if (sl.vramSurfs[i].used && sl.vramSurfs[i].surfaceId == req->surface_id) { dstIdx = i; break; }
            if (dstIdx < 0 && !sl.vramSurfs[i].used) dstIdx = i;
        }
        if (dstIdx < 0) dstIdx = (int)(req->surface_id % (uint32_t)kMaxScanoutSurfs);

        ScanoutVramSurf &entry = sl.vramSurfs[dstIdx];
        const bool sameSurfOwner = entry.used && entry.surfaceId == req->surface_id && entry.ownerId == oid;
        uint64_t pa0 = 0;
        bool ptCacheHit = false;
        if (sameSurfOwner) {
            for (int k = 0; k < 2; k++) {
                if (entry.ptCache[k].valid &&
                    entry.ptCache[k].gpuVa == req->gpu_va &&
                    entry.ptCache[k].bytes == req->bytes) {
                    pa0 = entry.ptCache[k].pa0;
                    ptCacheHit = true;
                    gPubCacheHits++;
                    break;
                }
            }
        }
        if (!ptCacheHit) {
            gPubCacheMisses++;
            if (ls_render_va_is_contiguous_vram(sl.rdev, oid, req->gpu_va, req->bytes, &pa0) != 0) {
                IOLockUnlock(gLock);
                return EINVAL;
            }
            if (!sameSurfOwner) {
                bzero(entry.ptCache, sizeof(entry.ptCache));
                entry.ptNext = 0;
            }
            uint8_t cslot = entry.ptNext & 1u;
            entry.ptCache[cslot] = { true, req->gpu_va, req->bytes, pa0 };
            entry.ptNext = (uint8_t)(cslot ^ 1u);
        }
        entry.used      = true;
        entry.surfaceId = req->surface_id;
        entry.ownerId   = oid;
        entry.gpuVa     = req->gpu_va;
        entry.vramOff   = pa0;
        entry.bytes     = req->bytes;
        entry.surfSeed  = pubSeed;
        entry.hasSeed   = hasSeed;
        IOLockUnlock(gLock);
        return 0;
    }

    /* LS_DRM_IOCTL_MMAP_BO: map VRAM (WC) or System RAM (cached) BO into caller task */
    if (nr == 0x3e) {
        auto *req = (ls_drm_mmap_bo *)data;
        uint64_t vramOff = 0, boSz = 0;
        int isSysmem = 0;
        void *sysHandle = nullptr;
        int rc = ls_render_lookup_mmap(sl.rdev, req->offset, &vramOff, &boSz, &isSysmem, &sysHandle);
        if (rc != 0) { IOLockUnlock(gLock); return -rc; }
        uint64_t mapSz = req->size ? req->size : boSz;
        if (mapSz > boSz) { IOLockUnlock(gLock); return EINVAL; }

        if (!sl.umaps || sl.umapCount >= kMaxUserMaps) {
            if (sl.umapFullLogs++ < 16)
                LSDRM_ERR("MMAP_BO ENOMEM: umaps full (%d/%d) handle=%u",
                          sl.umapCount, kMaxUserMaps, (uint32_t)(req->offset >> 32));
            IOLockUnlock(gLock);
            return ENOMEM;
        }

        IOMemoryDescriptor *md = nullptr;
        IOOptionBits mapOpts = kIOMapAnywhere;
        if (isSysmem) {
            md = (IOMemoryDescriptor *)sysHandle;
            if (!md) { IOLockUnlock(gLock); return ENOENT; }
            md->retain();
            IOLockUnlock(gLock);
        } else {
            if (vramOff < kGopReserveBytes || vramOff + mapSz > sl.visualVram) {
                IOLockUnlock(gLock);
                return EINVAL;
            }
            uint64_t phys = sl.bar0Phys + vramOff;
            IOLockUnlock(gLock);
            md = IOMemoryDescriptor::withAddressRange(
                phys, mapSz, kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift), TASK_NULL);
            mapOpts |= kIOMapWriteCombineCache;
        }
        if (!md) return ENOMEM;
        task_t t = current_task();
        IOMemoryMap *m = md->createMappingInTask(t, 0, mapOpts);
        md->release();
        if (!m) return ENOMEM;

        uint64_t uva = (uint64_t)m->getAddress();
        uint32_t boHandle = (uint32_t)(req->offset >> 32);
        IOLockLock(gLock);
        int freeSlot = (sl.used && !sl.gone) ? umapAllocInsertLocked(sl, boHandle, t, uva, m) : -1;
        if (freeSlot < 0) {
            IOLockUnlock(gLock);
            m->release();
            return ENOMEM;
        }
        IOLockUnlock(gLock);

        req->user_addr = uva;
        return 0;
    }

    /* LS_DRM_IOCTL_MUNMAP_BO */
    if (nr == 0x3f) {
        auto *req = (ls_drm_munmap_bo *)data;
        task_t t = current_task();
        IOMemoryMap *toRelease = nullptr;
        if (sl.umaps && sl.umapAddrBuckets) {
            int cur = sl.umapAddrBuckets[umapHashAddr(t, req->user_addr)];
            while (cur >= 0) {
                if (sl.umaps[cur].used && sl.umaps[cur].task == t && sl.umaps[cur].uaddr == req->user_addr) {
                    toRelease = sl.umaps[cur].map;
                    umapRemoveLocked(sl, cur);
                    break;
                }
                cur = sl.umaps[cur].nextAddr;
            }
        }
        IOLockUnlock(gLock);
        if (toRelease) toRelease->release();
        return 0;
    }

    /* LS_GF_* ioctls (0x40..0x64) + Hantro VPU VCMD ioctls (0x65..0x88) */
    if (nr >= LS_DRM_COMMAND_BASE && nr <= LS_DRM_COMMAND_BASE + 0x55u) {
        uint32_t gfCmd = nr - LS_DRM_COMMAND_BASE;
        /* Guard against 0-byte _IO() probes (e.g. gf_drv_video.so sending 0x0000644c with size=0)
         * so kernel never overflows the 0-byte XNU ioctl stack buffer! */
        if (IOCPARM_LEN(cmd) == 0) {
            IOLockUnlock(gLock);
            return 0;
        }
        /* GF_CS (0x06) for VDEC/VENC contexts carries dec_para (+96, 24B) / enc_para (+120, 20B)
         * when dma_count == 0 (lisuan_context.c:166-170, gf_hw_cmds.h:13-22: DEC0=3, DEC1=4, ENC=5, IM=6).
         * Guard with context rb_index and sig_cnt==0 so GFX fence-only submits never get hijacked into VPU! */
        if (gfCmd == LS_GF_CS && IOCPARM_LEN(cmd) == 144u && sl.vpu) {
            const auto *csHdr = (const ls_submit_cmd_uapi *)data;
            if (csHdr->dma_count == 0u && csHdr->signal_objects.syncobj_count == 0u) {
                lsdrm_set_current_owner_locked(sl.rdev);
                int ctxRb = ls_render_ctx_rb_index(sl.rdev, csHdr->context);
                bool allowDec = (ctxRb == 3 || ctxRb == 4 || ctxRb < 0);
                bool allowEnc = (ctxRb == 5 || ctxRb == 6 || ctxRb < 0);
                uint8_t *decPara = (uint8_t *)data + 96;
                uint8_t *encPara = (uint8_t *)data + 120;
                uint16_t decSz = *(const uint16_t *)(decPara + 10);
                uint16_t encSz = *(const uint16_t *)(encPara + 6);
                uint64_t ownerId = (uint64_t)(uintptr_t)current_task();
                if ((allowDec && decSz > 0u) || (allowEnc && encSz > 0u)) {
                    if (sl.rdev && ls_render_is_owner_banned(sl.rdev, ownerId)) {
                        ls_render_note_banned_reject(sl.rdev);
                        IOLockUnlock(gLock);
                        return EIO;
                    }
                }
                if (allowDec && decSz > 0u) {
                    uint8_t decCopy[24];
                    memcpy(decCopy, decPara, sizeof(decCopy));
                    IOLockUnlock(gLock);
                    int rc = lsdrm_dispatch_vpu_ioctl(s, LS_VCMD_DEC_LINK_RUN_CMDBUF, decCopy, ownerId);
                    memcpy(decPara, decCopy, sizeof(decCopy));
                    return rc;
                }
                if (allowEnc && encSz > 0u) {
                    uint8_t encCopy[20];
                    memcpy(encCopy, encPara, sizeof(encCopy));
                    IOLockUnlock(gLock);
                    int rc = lsdrm_dispatch_vpu_ioctl(s, LS_VCMD_ENC_LINK_RUN_CMDBUF, encCopy, ownerId);
                    memcpy(encPara, encCopy, sizeof(encCopy));
                    return rc;
                }
            }
        }
        /* Lock-free LS_GF_SYNC_WAIT: never hold gLock while waiting on GPU fence so
         * WindowServer and other processes can submit concurrently without blocking! */
        if (gfCmd == LS_GF_SYNC_WAIT) {
            auto *wi = (ls_sync_signal_uapi *)data;
            uint64_t waitOwner = (uint64_t)(uintptr_t)current_task();
            if (ls_render_is_owner_banned(sl.rdev, waitOwner)) {
                ls_render_note_banned_reject(sl.rdev);
                IOLockUnlock(gLock);
                return EIO;
            }
            uint64_t syncOff = 0;
            int rc = ls_render_sync_vram_off(sl.rdev, wi->sync_object_handle, &syncOff);
            const uint8_t *bar0 = sl.bar0Map ? (const uint8_t *)sl.bar0Map->getVirtualAddress() : nullptr;
            IOLockUnlock(gLock);
            if (rc != 0) return -rc;
            if (!bar0) return ENXIO;
            uint32_t startReset = gResetCount;
            volatile uint64_t *fv = (volatile uint64_t *)(bar0 + syncOff);
            const uint32_t waitCapMs = lsdrm_effective_wait_cap_ms(lsdrm_is_ws_caller());
            int wr = lsdrm_wait_fence(fv, wi->fence_value, waitCapMs, &sl.gone, &startReset);
            if (wr == 0) lsdrm_try_poll_gpu_time(s);
            if (wr == 0 || wr == ENXIO) return wr;
            if (gAutoResetOnHang && !sl.suspended) {
                lsdrm_do_soft_reset(s, "sync_wait_timeout", true, startReset);
                bool nowBanned = false;
                IOLockLock(gLock);
                if (sl.used && !sl.gone && sl.rdev && ls_render_is_owner_banned(sl.rdev, waitOwner)) {
                    ls_render_note_banned_reject(sl.rdev);
                    nowBanned = true;
                }
                IOLockUnlock(gLock);
                if (nowBanned) return EIO;
                if (*fv < wi->fence_value) *fv = wi->fence_value;
                return 0;
            }
            return ETIMEDOUT;
        }

        ls_submit_cmd_uapi csTmp {};
        void *ioData = (void *)data;
        if (gfCmd == LS_GF_CS && (size_t)IOCPARM_LEN(cmd) < sizeof(ls_submit_cmd_uapi)) {
            memcpy(&csTmp, data, (size_t)IOCPARM_LEN(cmd));
            ioData = &csTmp;
        }

        uint64_t bpBudgetEnd = 0ULL;
        bool     bpDidReset  = false;
        int rc = 0;
        for (;;) {
            lsdrm_set_current_owner_locked(sl.rdev);
            rc = ls_render_gf_ioctl(sl.rdev, gfCmd, ioData);
            if (rc != -EAGAIN) break;
            if (bpBudgetEnd == 0ULL) {
                const uint32_t bpCapMs = lsdrm_effective_wait_cap_ms(lsdrm_is_ws_caller());
                bpBudgetEnd = k_now_ns() + (uint64_t)bpCapMs * 1000000ULL;
            }
            uint64_t waitFence = ls_render_get_pending_wait_fence(sl.rdev);
            uint64_t fenceOff  = ls_render_get_fence_vram_off(sl.rdev);
            const uint8_t *bar0 = sl.bar0Map ? (const uint8_t *)sl.bar0Map->getVirtualAddress() : nullptr;
            uint32_t startReset = gResetCount;
            IOLockUnlock(gLock);
            volatile uint64_t *fv = bar0 ? (volatile uint64_t *)(bar0 + fenceOff) : nullptr;
            int berr = lsdrm_backpressure_wait_unlocked(s, fv, waitFence, bpBudgetEnd, startReset, &bpDidReset);
            if (berr != 0) {
                if (gfCmd == LS_GF_CS) {
                    static volatile SInt32 sCsBpErrCount = 0;
                    static uint64_t sLastCsBpErrNs = 0ULL;
                    uint32_t cnt = (uint32_t)(OSIncrementAtomic(&sCsBpErrCount) + 1);
                    uint64_t nowNs = k_now_ns();
                    if (cnt <= 16u || nowNs - sLastCsBpErrNs >= 1000000000ULL) {
                        sLastCsBpErrNs = nowNs;
                        const auto *csE = (const ls_submit_cmd_uapi *)ioData;
                        LSDRM_ERR("LS_GF_CS backpressure err #%u: berr=%d pid=%d ctx=%u dma_count=%u sig_cnt=%u ioc_len=%u",
                                  cnt, berr, proc_selfpid(), csE->context,
                                  csE->dma_count, csE->signal_objects.syncobj_count, (unsigned)IOCPARM_LEN(cmd));
                    }
                }
                return berr;
            }
            IOLockLock(gLock);
            if (!sl.used || sl.gone || !sl.rdev) { IOLockUnlock(gLock); return ENXIO; }
            if (sl.faulted) { IOLockUnlock(gLock); return ENODEV; }
            if (sl.suspended) { IOLockUnlock(gLock); return EAGAIN; }
        }
        if (rc != 0 && rc != -ESTALE && gfCmd == LS_GF_CS) {
            static uint32_t sCsErrCount = 0u;
            static uint64_t sLastCsErrNs = 0ULL;
            uint64_t nowNs = k_now_ns();
            sCsErrCount++;
            if (sCsErrCount <= 32u || nowNs - sLastCsErrNs >= 1000000000ULL) {
                sLastCsErrNs = nowNs;
                const auto *csE = (const ls_submit_cmd_uapi *)ioData;
                LSDRM_ERR("LS_GF_CS err #%u: rc=%d pid=%d ctx=%u dma_count=%u sig_cnt=%u ioc_len=%u",
                          sCsErrCount, rc, proc_selfpid(), csE->context,
                          csE->dma_count, csE->signal_objects.syncobj_count, (unsigned)IOCPARM_LEN(cmd));
            }
        }
        if (rc == -ENOMEM && sl.oomLogCount < 20) {
            sl.oomLogCount++;
            ls_render_diag dg {};
            ls_render_get_diag(sl.rdev, &dg);
            LSDRM_ERR("ENOMEM #%u on cmd=0x%02x: bos=%u vms=%u l1=%u l2=%u pt_arena=%u pt_free=%u vram=%lluMiB(sp=%u) invis=%lluMiB(sp=%u) umaps=%d syncs=%u ctxs=%u",
                      sl.oomLogCount, gfCmd, dg.bo_count, dg.active_vms, dg.pt_l1_count, dg.pt_l2_count,
                      dg.pt_arena_used_pages, dg.pt_free_pages,
                      (unsigned long long)(dg.vram_used_bytes >> 20), dg.vram_nspans,
                      (unsigned long long)(dg.invis_vram_used_bytes >> 20), dg.invis_nspans,
                      sl.umapCount, dg.sync_count, dg.ctx_count);
        }
        if (rc == 0 && (gfCmd == LS_GF_CS || gfCmd == LS_GF_SYNC_SIGNAL) && sl.csLogCount < 12) {
            sl.csLogCount++;
            const uint8_t *mmio = (const uint8_t *)sl.bar2Map->getVirtualAddress();
            ls_render_diag dg {};
            ls_render_get_diag(sl.rdev, &dg);
            IODelay(50);
            LSDRM_LOG("submit #%u (cmd=0x%02x pid=%d): vms=%u bos=%u pt_pages=%u submits=%llu tail=%u -> hw_head=0x%08x hw_tail=0x%08x",
                      sl.csLogCount, gfCmd, ls_render_owner_procid(sl.rdev, (uint64_t)(uintptr_t)current_task()),
                      dg.active_vms, dg.bo_count, dg.mapped_pages,
                      (unsigned long long)dg.submits, dg.ring0_tail_bytes,
                      k_mmio_r32(mmio + 0x10004), k_mmio_r32(mmio + 0x10008));
        }
        uint64_t cfFence = 0ULL, cfFenceOff = 0ULL;
        const uint8_t *cfBar0 = nullptr;
        if (rc == 0 && gfCmd == LS_GF_GEM_CREATE &&
            ls_render_take_pending_cf_fence(sl.rdev, &cfFence, &cfFenceOff) && sl.bar0Map) {
            cfBar0 = (const uint8_t *)sl.bar0Map->getVirtualAddress();
        }
        IOLockUnlock(gLock);
        if (cfFence != 0ULL && cfBar0 != nullptr) {
            volatile uint64_t *fv = (volatile uint64_t *)(cfBar0 + cfFenceOff);
            if (lsdrm_wait_fence(fv, cfFence, 1000u, nullptr, nullptr) != 0) {
                static uint32_t sCfTo = 0;
                if (sCfTo++ < 8) {
                    LSDRM_ERR("CF Ring1 auto_clear TIMEOUT target=%llu cur=%llu",
                              (unsigned long long)cfFence, (unsigned long long)*fv);
                }
            }
        }
        return rc < 0 ? -rc : 0;
    }

    IOLockUnlock(gLock);
    return ENOTSUP;
}

static int lsdrm_ioctl(dev_t dev, u_long cmd, caddr_t data, int fflag, struct proc *p) {
    int m = minor((__uint32_t)dev);
    bool isCardNode = (m >= 0 && m < kRenderMinorBase);
    return lsdrm_dispatch_ioctl(slotForMinor(m), cmd, data, nullptr, isCardNode);
}

static struct cdevsw gCdevsw = {
    .d_open = lsdrm_open,
    .d_close = lsdrm_close,
    .d_read = eno_rdwrt,
    .d_write = eno_rdwrt,
    .d_ioctl = lsdrm_ioctl,
    .d_stop = eno_stop,
    .d_reset = eno_reset,
    .d_ttys = nullptr,
    .d_select = eno_select,
    .d_mmap = eno_mmap,
    .d_strategy = eno_strat,
    .d_reserved_1 = eno_getc,
    .d_reserved_2 = eno_putc,
    .d_type = 0,
};

static uint16_t pciProp16(IOPCIDevice *d, const char *key) {
    auto *data = OSDynamicCast(OSData, d->getProperty(key));
    if (!data || data->getLength() < 2) return 0;
    const uint8_t *b = (const uint8_t *)data->getBytesNoCopy();
    return (uint16_t)(b[0] | (b[1] << 8));
}

static uint32_t pciPropClassBase(IOPCIDevice *d) {
    auto *data = OSDynamicCast(OSData, d->getProperty("class-code"));
    if (!data || data->getLength() < 3) return 0;
    const uint8_t *b = (const uint8_t *)data->getBytesNoCopy();
    return (uint32_t)b[2];
}

/* 1.3.69 Live pure-IORegistry (zero PCIe config MMIO, lock-free safe) detection of whether
 * any non-Lisuan physical PCI Display Controller currently drives an active online monitor.
 * Walking from registered IODisplay (AppleDisplay / AppleBacklightDisplay) up gIOServicePlane
 * excludes: (1) OpenCore-disabled/driverless GPUs still seated in PCIe (bare IOPCIDevice, no
 * IODisplay), (2) enabled secondary GPUs with no monitor attached, and (3) software virtual
 * displays (CGVirtualDisplay / Sidecar, no PCI Display Controller ancestor). */
static int lsdrm_detect_single_gpu() {
    OSDictionary *match = IOService::serviceMatching("IODisplay");
    if (!match) return 1;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return 1;
    uint32_t otherLiveDisplays = 0u;
    while (OSObject *obj = it->getNextObject()) {
        auto *entry = OSDynamicCast(IORegistryEntry, obj);
        if (!entry) continue;
        if (auto *svc = OSDynamicCast(IOService, entry)) {
            if (svc->isInactive()) continue;
        }
        IORegistryEntry *cur = entry->copyParentEntry(gIOServicePlane);
        bool isLisuan   = false;
        bool isOtherPci = false;
        for (int depth = 0; cur && depth < 12; depth++) {
            if (cur->metaCast("LsGopFB") || cur->metaCast("LsAmdGopFB")) {
                isLisuan = true;
                cur->release();
                cur = nullptr;
                break;
            }
            if (auto *pci = OSDynamicCast(IOPCIDevice, cur)) {
                uint16_t vid = pciProp16(pci, "vendor-id");
                if (vid == 0x4c54u) {
                    isLisuan = true;
                } else if (vid != 0u && vid != 0xFFFFu && pciPropClassBase(pci) == 0x03u) {
                    isOtherPci = true;
                }
                cur->release();
                cur = nullptr;
                break;
            }
            IORegistryEntry *next = cur->copyParentEntry(gIOServicePlane);
            cur->release();
            cur = next;
        }
        if (cur) cur->release();
        if (!isLisuan && isOtherPci) {
            otherLiveDisplays++;
            break;
        }
    }
    it->release();
    return (otherLiveDisplays == 0u) ? 1 : 0;
}

static uint64_t alignUp64(uint64_t v, uint64_t a) {
    return (v + a - 1ULL) & ~(a - 1ULL);
}

class LsDRMDevice : public IOService {
    OSDeclareDefaultStructors(LsDRMDevice)
    int                           fSlot = -1;
    IOPCIDevice                  *fPci  = nullptr;
    IOWorkLoop                   *fWorkLoop = nullptr;
    IOFilterInterruptEventSource *fIntSrc = nullptr;
    IOFilterInterruptEventSource *fMiscIntSrc = nullptr;
    int                           fMsiIndex = -1;
    int                           fMsiMiscIndex = -1;
    int                           fMsiVecNum = 0;
    uint32_t                      fMsiCapOff = 0u;
    uint32_t                      fMhbNum = 6u;
    uint8_t                      *fMmioBase = nullptr;
    volatile SInt32               fIrqArmed = 0;
    volatile SInt32               fMiscIrqArmed = 0;
    volatile SInt32               fDpeHwArmed = 0;
    volatile SInt32               fDpeSinkPresent = 0;
    volatile SInt32               fDpeS3Hold = 0;       /* 1.3.41: hold Vec1 DPE IRQ masked across S3 until LsGopFB finishes display_device_hw_init */
    IOLock                       *fS3WaitLock = nullptr; /* Leaf lock only: guards fS3HwState / fS3WakeGen / sleep-wakeup channel */
    int                           fS3WaitChan = 0;
    volatile SInt32               fS3HwState = 1;       /* 1 = ready, 0 = suspended/resuming, -1 = resume failed */
    uint32_t                      fS3WakeGen = 0u;
    uint32_t                      fS3SuspendCount = 0u;
    static constexpr uint32_t kS3Bar0MaxSpans  = 512u;
    static constexpr uint32_t kS3Bar0MaxChunks = 64u;
    static constexpr size_t   kS3Bar0ChunkSize = 4u * 1024u * 1024u; /* 4 MiB per wired chunk (max 256 MiB) */
    struct S3Bar0Backup {
        bool                      valid;
        bool                      ptRequired;
        uint32_t                  spanCount;
        ls_s3_vram_span          *spans;
        uint64_t                  totalBytes;
        uint64_t                  ptBytes;
        uint64_t                  visBytes;
        uint32_t                  chunkCount;
        IOBufferMemoryDescriptor *chunks[kS3Bar0MaxChunks];
        uint32_t                  chunkLens[kS3Bar0MaxChunks];
    } fS3Bar0 = {};

    void releaseS3Bar0Backup();
    bool saveS3Bar0Backup(IOMemoryMap *bar0Map, const ls_s3_vram_span *spans, uint32_t nspans,
                          uint64_t ptBytes, uint64_t visBytes);
    bool restoreS3Bar0Backup(IOMemoryMap *bar0Map);

    static constexpr uint32_t kS3InvisMaxSpans       = 4096u;
    static constexpr uint32_t kS3InvisMaxWiredChunks = 768u;  /* up to 12 GiB @ 16 MiB/chunk (default wired-direct mode) */
    static constexpr size_t   kS3InvisWiredChunkSize = 16u * 1024u * 1024u;
    static constexpr uint32_t kS3InvisMaxPageChunks  = 4096u; /* up to 16 GiB @ 4 MiB/chunk (NVIDIA os-xnu2.cpp:1375 pageable mode) */
    static constexpr size_t   kS3InvisPageChunkSize  = 4u * 1024u * 1024u;
    static constexpr size_t   kS3InvisBounceSize     = 16u * 1024u * 1024u;
    static_assert(kS3InvisWiredChunkSize <= LS_S3_DMA_MAX_CHUNK, "S3 wired chunk exceeds GCE DMA window");
    static_assert(kS3InvisBounceSize <= LS_S3_DMA_MAX_CHUNK, "S3 bounce exceeds GCE DMA window");
    struct S3InvisStats {
        bool     pageableMode;
        uint64_t totalBytes;
        uint64_t cfBytes;
        uint64_t invisBytes;
        uint64_t pageableBytes;
        uint64_t wiredBytes;
        uint32_t bounceBytes;
        uint32_t slices;
        int      err;
    };
    struct S3InvisBackup {
        bool                       valid;
        bool                       pageableMode; /* locked at suspend time so mid-sleep sysctl toggles cannot mismatch restore/free */
        uint32_t                   spanCount;
        uint32_t                   spanCap;
        ls_s3_vram_span           *spans;
        uint64_t                   totalBytes;
        uint64_t                   cfBytes;
        uint64_t                   invisBytes;
        uint64_t                   pageableBytes;
        uint64_t                   wiredBytes;
        uint32_t                   chunkCount;
        uint32_t                   chunkCap;
        IOBufferMemoryDescriptor **wiredMds;   /* pageableMode == false: 16 MiB direct wired DMA chunks */
        void                     **pageChunks; /* pageableMode == true:  4 MiB IOMallocPageable / IOMallocAligned chunks */
        uint8_t                   *chunkIsPg;  /* pageableMode == true:  1=IOFreePageable, 0=IOFreeAligned */
        uint32_t                  *chunkLens;
    } fS3Invis = {};

    void releaseS3InvisBackup();
    bool saveS3InvisBackup(const ls_s3_vram_span *spans, uint32_t nspans,
                           uint64_t cfBytes, uint64_t invisBytes,
                           bool usePageable, S3InvisStats *statsOut);
    bool restoreS3InvisBackup(S3InvisStats *statsOut);

    struct S3PciSave {
        bool     valid;
        uint32_t pmCapOff;
        uint32_t pcieCapOff;
        uint16_t cmd;
        uint16_t pmcsr;
        uint32_t bar[6];
        uint32_t rbOff[6];
        uint32_t rbCtl[6];
        uint32_t rbCount;
        bool     rpValid;
        uint32_t rpWin[6];
        uint16_t rpCmd;
    } fS3PciSave = {};
    volatile SInt32               fPendingDpeVsync = 0;
    volatile SInt32               fPendingDpeHpd = 0;
    volatile uint64_t             fLastDpeTsAbs = 0ULL;
    IOLock                       *fDpeSinkLock = nullptr;
    IOService                    *fDpeSink = nullptr;
    IOService                    *fAudioSink = nullptr;
    volatile SInt32               fInFilterCount = 0; /* 1.3.66: Dekker-fenced in-flight MSI filter count drained before ls_gf_reset_hw */
    volatile SInt32               fStormLogPending = 0;
    volatile SInt32               fMiscStormLogPending = 0;
    volatile SInt32               fMhbLogPending = 0;
    volatile SInt32               fThermLogPending = 0;
    ls_gf_mhb_fault_summary       fLastMhbFault = {};
    uint32_t                      fConsecSpurious = 0u;
    uint32_t                      fRateWinCount = 0u;
    uint64_t                      fRateWinStartAbs = 0ULL;
    uint32_t                      fMiscConsecSpurious = 0u;
    uint32_t                      fMiscRateWinCount = 0u;
    uint64_t                      fMiscRateWinStartAbs = 0ULL;
    uint64_t                      fRateWinDurAbs = 0ULL;

    /* 1.3.51 Auto dynamic MCU Boost governor on dedicated IOWorkLoop (never blocks MSI/DPE fWorkLoop).
     * Lock order: fBoostWorkLoop gate -> gMailboxLock -> gLock (NEVER call timer methods under gLock/gMailboxLock!). */
    static constexpr uint32_t     kAutoBoostTickMs = 100u;
    static constexpr uint32_t     kThermPollTicks  = 10u; /* 1 Hz lightweight 0x80002 probe while loaded/throttled */
    IOWorkLoop                   *fBoostWorkLoop = nullptr;
    IOTimerEventSource           *fBoostTimer = nullptr;
    ls_auto_boost_state           fAutoBoostSt = {};
    volatile SInt32               fAutoBoostResetPending = 0;
    uint32_t                      fThermPollCountdown = 0u;
    uint32_t                      fLastMaxTempC = 0u;

    void onAutoBoostTimer(IOTimerEventSource *sender);
    static void togglePciMsiCb(void *ctx, int enable);
    uint32_t computeActiveIrqMaskLocked() const;
    bool interruptFilter(IOFilterInterruptEventSource *sender);
    void interruptOccurred(IOInterruptEventSource *sender, int count);
    bool miscInterruptFilter(IOFilterInterruptEventSource *sender);
    void miscInterruptOccurred(IOInterruptEventSource *sender, int count);
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long ordinal, IOService *whatDevice) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override;
    bool armHwMsiIrqLocked(uint8_t *mmio, ls_render_dev *rdev);
    void disarmHwMsiIrqLocked(uint8_t *mmio, ls_render_dev *rdev);
    void refreshMiscIrqMaskLocked(uint8_t *mmio);
    void syncAutoBoostTimer();
    void pauseAutoBoostTimer();
    void notifyDpeFaultOffline();
    void notifyDpeResetQuiesce(bool enter);
    int slotIndex() const { return fSlot; }
    IOPCIDevice *pciDevice() const { return fPci; }
};

void LsDRMDevice::notifyDpeFaultOffline() {
    pauseAutoBoostTimer();
    if (!fDpeSinkLock) return;
    IOService *dpeSink = nullptr;
    IOService *audSink = nullptr;
    IOLockLock(fDpeSinkLock);
    dpeSink = fDpeSink;
    audSink = fAudioSink;
    if (dpeSink) dpeSink->retain();
    if (audSink) audSink->retain();
    IOLockUnlock(fDpeSinkLock);
    if (dpeSink) {
        dpeSink->callPlatformFunction(LS_GOPFB_FAULT_OFFLINE_FN, false, nullptr, nullptr, nullptr, nullptr);
        dpeSink->release();
    }
    if (audSink) {
        audSink->callPlatformFunction(LS_AUDIO_FAULT_OFFLINE_FN, false, nullptr, nullptr, nullptr, nullptr);
        audSink->release();
    }
}

void LsDRMDevice::notifyDpeResetQuiesce(bool enter) {
    if (!fDpeSinkLock) return;
    IOService *dpeSink = nullptr;
    IOService *audSink = nullptr;
    IOLockLock(fDpeSinkLock);
    dpeSink = fDpeSink;
    audSink = fAudioSink;
    if (dpeSink) dpeSink->retain();
    if (audSink) audSink->retain();
    IOLockUnlock(fDpeSinkLock);
    if (dpeSink) {
        dpeSink->callPlatformFunction(LS_GOPFB_RESET_QUIESCE_FN, false,
                                      (void *)(uintptr_t)(enter ? 1u : 0u),
                                      nullptr, nullptr, nullptr);
        dpeSink->release();
    }
    if (audSink) {
        audSink->callPlatformFunction(LS_AUDIO_RESET_QUIESCE_FN, false,
                                      (void *)(uintptr_t)(enter ? 1u : 0u),
                                      nullptr, nullptr, nullptr);
        audSink->release();
    }
}

static bool lsdrm_slot_pci_alive(const LsDRMSlot &sl) {
    if (!sl.dev || !sl.dev->pciDevice()) return true;
    uint16_t vid = sl.dev->pciDevice()->configRead16(kIOPCIConfigVendorID);
    return vid == 0x4c54u;
}

static void lsdrm_retain_device(LsDRMDevice *dev) {
    if (dev) dev->retain();
}

static void lsdrm_release_device(LsDRMDevice *dev) {
    if (dev) dev->release();
}

static void lsdrm_notify_device_fault_offline(LsDRMDevice *dev) {
    if (dev) dev->notifyDpeFaultOffline();
}

static void lsdrm_notify_device_reset_quiesce(LsDRMDevice *dev, bool enter) {
    if (dev) dev->notifyDpeResetQuiesce(enter);
}

void LsDRMDevice::pauseAutoBoostTimer() {
    fAutoBoostResetPending = 1;
    if (fBoostTimer) fBoostTimer->cancelTimeout();
}

void LsDRMDevice::syncAutoBoostTimer() {
    fAutoBoostResetPending = 1;
    if (!fBoostTimer) return;
    if (!gBoostBootOff && !gAutoBoostBootOff && gBoostCap != 0 && !gUserDisabled && !gGpuFaulted &&
        gAutoBoostEnabled != 0 && gBoostLockEnabled == 0) {
        fBoostTimer->setTimeoutMS(kAutoBoostTickMs);
    } else {
        fBoostTimer->cancelTimeout();
    }
}

void LsDRMDevice::onAutoBoostTimer(IOTimerEventSource *sender) {
    (void)sender;
    if (gBoostBootOff != 0 || gAutoBoostBootOff != 0 || gBoostCap == 0 || gUserDisabled != 0 || gGpuFaulted != 0 ||
        gAutoBoostEnabled == 0 || gBoostLockEnabled != 0 ||
        fSlot < 0 || fSlot >= kMaxDevices || !gLock || !gMailboxLock) {
        ls_auto_boost_reset(&fAutoBoostSt);
        fThermPollCountdown = 0u;
        fLastMaxTempC = 0u;
        return;
    }
    if (OSCompareAndSwap(1, 0, &fAutoBoostResetPending)) {
        ls_auto_boost_reset(&fAutoBoostSt);
        fThermPollCountdown = 0u;
        fLastMaxTempC = 0u;
    }

    uint64_t gpuNs = 0ULL;
    uint32_t busy  = 0u;
    bool     alive = false;
    IOLockLock(gLock);
    {
        LsDRMSlot &sl = gSlots[fSlot];
        if (sl.used && !sl.gone && !sl.readOnly && !sl.suspended) {
            alive = true;
            if (sl.hwInited && sl.rdev) {
                ls_render_poll_gpu_time(sl.rdev);
                gpuNs = ls_render_get_total_gpu_ns(sl.rdev);
                busy  = ls_render_is_busy(sl.rdev) ? 1u : 0u;
            }
        }
    }
    IOLockUnlock(gLock);

    if (!alive) {
        ls_auto_boost_reset(&fAutoBoostSt);
        fThermPollCountdown = 0u;
        fLastMaxTempC = 0u;
        return;
    }

    /* 1.3.62/1.3.72 Thermal guardrail: sample die max temp at 1 Hz via unified MCU cache + zero-Mailbox SRAM sync */
    const uint32_t maxTempCap = gBoostMaxTempC;
    if (maxTempCap >= 50u && (fAutoBoostSt.active != 0u || fAutoBoostSt.therm_throttled != 0u || busy != 0u)) {
        if (fThermPollCountdown == 0u) {
            IOLockLock(gMailboxLock);
            uint8_t *tmmio = nullptr;
            uint64_t tbar2Len = 0ULL;
            IOLockLock(gLock);
            {
                LsDRMSlot &sl = gSlots[fSlot];
                if (sl.used && !sl.gone && !sl.readOnly && !sl.suspended &&
                    sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                    tmmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
                    tbar2Len = (uint64_t)sl.bar2Map->getLength();
                }
            }
            IOLockUnlock(gLock);
            int thermRc = 0;
            if (tmmio) {
                lsdrm_refresh_mcu_sensors_locked(tmmio, tbar2Len, nullptr, true);
                if (gMcuTelValidMask & LS_DRM_TEL_VALID_TEMP) {
                    fLastMaxTempC = gMcuTelMaxTempC;
                } else if (gMcuSensorCache.valid_mask & LS_SENSOR_FLAG_MCU_TIMEOUT) {
                    thermRc = -1;
                }
            }
            IOLockUnlock(gMailboxLock);
            /* Back off 5 s on MCU mailbox timeout instead of stalling 350 ms every second. */
            fThermPollCountdown = (thermRc == -1) ? (kThermPollTicks * 5u) : kThermPollTicks;
        } else {
            fThermPollCountdown--;
        }
    } else if (maxTempCap == 0u) {
        fThermPollCountdown = 0u;
        fLastMaxTempC = 0u;
    }

    int act = ls_auto_boost_step_therm(&fAutoBoostSt, gpuNs, k_now_ns(), busy, fLastMaxTempC, maxTempCap);
    if (act != 0) {
        IOLockLock(gMailboxLock);
        uint8_t *mmio = nullptr;
        IOLockLock(gLock);
        {
            LsDRMSlot &sl = gSlots[fSlot];
            if (sl.used && !sl.gone && !sl.readOnly && !sl.suspended && sl.boostCap &&
                gBoostBootOff == 0 && gAutoBoostBootOff == 0 && gBoostCap != 0 &&
                gAutoBoostEnabled != 0 && gBoostLockEnabled == 0 &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
            }
        }
        IOLockUnlock(gLock);
        if (mmio) {
            ls_gf_set_boost_lock(mmio, (act > 0) ? 1u : 0u);
            IOSleep(10);
            gBoostHwActive = (act > 0) ? 1 : 0;
            OSIncrementAtomic((volatile SInt32 *)&gAutoBoostSwitches);
            if (act == -2) {
                OSIncrementAtomic((volatile SInt32 *)&gBoostThermThrottles);
                LSDRM_LOG("auto MCU boost -> THERMAL THROTTLE OFF (max_temp=%uC >= %uC, throttles=%u)",
                          fLastMaxTempC, maxTempCap, gBoostThermThrottles);
            } else {
                LSDRM_LOG("auto MCU boost -> %s (arg0=%u, switches=%u)",
                          (act > 0) ? "ON" : "OFF", (act > 0) ? 3u : 0u, gAutoBoostSwitches);
            }
        } else {
            fAutoBoostSt.active = (act > 0) ? 0u : 1u;
        }
        IOLockUnlock(gMailboxLock);
    }

    if (fBoostTimer && gBoostBootOff == 0 && gAutoBoostBootOff == 0 && gBoostCap != 0 &&
        gAutoBoostEnabled != 0 && gBoostLockEnabled == 0) {
        fBoostTimer->setTimeoutMS(kAutoBoostTickMs);
    }
}

static void lsdrm_sync_all_auto_boost_timers() {
    if (!gLock) return;
    LsDRMDevice *devs[kMaxDevices] = {};
    int n = 0;
    IOLockLock(gLock);
    for (int i = 0; i < kMaxDevices; i++) {
        if (gSlots[i].used && !gSlots[i].gone && gSlots[i].dev) {
            gSlots[i].dev->retain();
            devs[n++] = gSlots[i].dev;
        }
    }
    IOLockUnlock(gLock);
    for (int i = 0; i < n; i++) {
        devs[i]->syncAutoBoostTimer();
        devs[i]->release();
    }
}

static inline void lsdrm_atomic_or32(volatile SInt32 *dst, uint32_t bits) {
    if (!bits) return;
    for (;;) {
        UInt32 oldVal = (UInt32)*dst;
        UInt32 newVal = oldVal | bits;
        if (oldVal == newVal) return;
        if (OSCompareAndSwap(oldVal, newVal, dst)) return;
    }
}

static inline uint32_t lsdrm_atomic_xchg0_32(volatile SInt32 *dst) {
    for (;;) {
        UInt32 oldVal = (UInt32)*dst;
        if (oldVal == 0u) return 0u;
        if (OSCompareAndSwap(oldVal, 0u, dst)) return oldVal;
    }
}

void LsDRMDevice::togglePciMsiCb(void *ctx, int enable) {
    auto *self = (LsDRMDevice *)ctx;
    if (!self || !self->fPci || !self->fMsiCapOff) return;
    /* Exact match to gf_pci_msi_set_enable (gf_os_interface.c:445-454) */
    uint16_t ctl = self->fPci->configRead16(self->fMsiCapOff + 0x02u);
    if (enable) ctl |= 0x0001u;
    else        ctl &= (uint16_t)~0x0001u;
    self->fPci->configWrite16(self->fMsiCapOff + 0x02u, ctl);
}

uint32_t LsDRMDevice::computeActiveIrqMaskLocked() const {
    uint32_t mask1 = LS_GF_IRQ_BIT_PHB;
    if (fMsiVecNum >= 2 && fMiscIntSrc != nullptr && gIrqMiscBootOff == 0 && gIrqMiscStorm == 0) {
        mask1 |= LS_GF_IRQ_BIT_MHU_PAGEERR | LS_GF_IRQ_BIT_MAILBOX;
        if (gIrqDpeEnabled != 0 && gIrqDpeBootOff == 0 && fDpeS3Hold == 0) {
            mask1 |= LS_GF_IRQ_BIT_DPE;
        }
    }
    /* VPU VCMD bits (0x3c000000) MUST remain masked because ls-vpu polls VCMD from userspace. */
    mask1 &= ~LS_GF_IRQ_MASK_VPU;
    return mask1;
}

struct LsIrqFilterGuard {
    volatile SInt32 *cnt;
    bool             active;
    LsIrqFilterGuard(volatile SInt32 *c, const volatile SInt32 *armed) : cnt(c), active(false) {
        if (!c || !armed || *armed == 0) return;
        OSIncrementAtomic(c);
        __sync_synchronize();
        if (*armed == 0) {
            OSDecrementAtomic(c);
            return;
        }
        active = true;
    }
    ~LsIrqFilterGuard() {
        if (active && cnt) {
            __sync_synchronize();
            OSDecrementAtomic(cnt);
        }
    }
    explicit operator bool() const { return active; }
};

bool LsDRMDevice::interruptFilter(IOFilterInterruptEventSource *sender) {
    (void)sender;
    LsIrqFilterGuard fg(&fInFilterCount, &fIrqArmed);
    if (!fg) return false;
    uint8_t *mmio = fMmioBase;
    if (!mmio) return false;

    bool gotPhb = false;
    if (fMsiVecNum >= 2) {
        /* 2-vector MSI fast path (gf_irq.c:403-414 gf_irq_handler_fence): Vector 0 is dedicated Phb fence */
        ls_gf_clear_fence_irq(mmio);
        OSIncrementAtomic((volatile SInt32 *)&gIrqCount);
        OSIncrementAtomic((volatile SInt32 *)&gIrqPhbCount);
        gotPhb = true;
    } else {
        uint32_t s1 = 0u, r1 = 0u, s2 = 0u;
        ls_gf_get_hw_irq(mmio, &s1, &r1, &s2);
        if (s1 == 0u && s2 == 0u) {
            OSIncrementAtomic((volatile SInt32 *)&gIrqSpuriousCount);
            fConsecSpurious++;
            if (fConsecSpurious >= 500u) {
                ls_gf_interrupt_disable(mmio, 0u);
                fIrqArmed        = 0;
                fMiscIrqArmed    = 0;
                gIrqActive       = 0;
                gIrqStormTripped = 1;
                fStormLogPending = 1;
                return true;
            }
            return false;
        }
        fConsecSpurious = 0u;
        ls_gf_clear_hw_irq(mmio, &s1, &s2, 0u);
        OSIncrementAtomic((volatile SInt32 *)&gIrqCount);
        if (s1 & LS_GF_IRQ_BIT_PHB) {
            OSIncrementAtomic((volatile SInt32 *)&gIrqPhbCount);
            gotPhb = true;
        }
    }

    /* Rate storm guard: >50,000 IRQs inside a single 100 ms window (>500k IRQ/s) disables HW IRQ */
    uint64_t nowAbs = 0ULL;
    clock_get_uptime(&nowAbs);
    if (fRateWinStartAbs == 0ULL || (nowAbs - fRateWinStartAbs) >= fRateWinDurAbs) {
        fRateWinStartAbs = nowAbs;
        fRateWinCount    = 1u;
    } else {
        fRateWinCount++;
        if (fRateWinCount > 50000u) {
            ls_gf_interrupt_disable(mmio, 0u);
            fIrqArmed        = 0;
            fMiscIrqArmed    = 0;
            gIrqActive       = 0;
            gIrqStormTripped = 2;
            fStormLogPending = 1;
            return true;
        }
    }

    return (gIrqWaitEnabled != 0 && gotPhb && gFenceWaiters > 0);
}

void LsDRMDevice::interruptOccurred(IOInterruptEventSource *sender, int count) {
    (void)sender;
    (void)count;
    if (OSCompareAndSwap(1, 0, &fStormLogPending)) {
        if (gLock && fSlot >= 0 && fSlot < kMaxDevices) {
            IOLockLock(gLock);
            if (gSlots[fSlot].used && !gSlots[fSlot].gone && gSlots[fSlot].rdev) {
                ls_render_set_irq_active(gSlots[fSlot].rdev, 0);
            }
            IOLockUnlock(gLock);
        }
        LSDRM_ERR("WARNING: MSI Vec0 IRQ storm guard tripped (reason=%d irq=%u phb=%u spurious=%u) — HW IRQ disabled, falling back to polling",
                  gIrqStormTripped, gIrqCount, gIrqPhbCount, gIrqSpuriousCount);
    }
    lsdrm_wake_fence_waiters();
}

bool LsDRMDevice::miscInterruptFilter(IOFilterInterruptEventSource *sender) {
    (void)sender;
    LsIrqFilterGuard fg(&fInFilterCount, &fMiscIrqArmed);
    if (!fg) return false;
    uint8_t *mmio = fMmioBase;
    if (!mmio) return false;

    uint32_t s1 = 0u, r1 = 0u, s2 = 0u;
    ls_gf_get_hw_irq(mmio, &s1, &r1, &s2);
    /* Mirror gf_irq.c:338: in 2-vector mode NEVER touch Phb (bit 4) on Vector 1 so Vec0 keeps exclusive ownership */
    s1 &= ~LS_GF_IRQ_BIT_PHB;

    if (s1 == 0u && s2 == 0u) {
        OSIncrementAtomic((volatile SInt32 *)&gIrqMiscSpurious);
        fMiscConsecSpurious++;
        if (fMiscConsecSpurious >= 500u) {
            /* Disarm ONLY misc bits while keeping Vector 0 Phb fence IRQ active */
            k_mmio_w32(mmio + 0x22c028u, LS_GF_IRQ_BIT_PHB);
            if (fDpeHwArmed) {
                ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 0);
                fDpeHwArmed    = 0;
                gIrqDpeHwArmed = 0;
            }
            fMiscIrqArmed        = 0;
            gIrqMiscStorm        = 1;
            fMiscStormLogPending = 1;
            return true;
        }
        return false;
    }

    fMiscConsecSpurious = 0u;
    bool wakeWorkLoop = false;

    if (s1 & LS_GF_IRQ_BIT_MAILBOX) {
        ls_gf_clear_mail_box_irq_flag(mmio);
        OSIncrementAtomic((volatile SInt32 *)&gIrqThermCount);
        fThermLogPending = 1;
        wakeWorkLoop = true;
    }

    if (s1 & LS_GF_IRQ_BIT_DPE) {
        uint32_t dpeSt = ls_gf_dpe_clear_intr_status(mmio);
        OSIncrementAtomic((volatile SInt32 *)&gIrqDpeCount);
        uint32_t vMask = 0u, hMask = 0u;
        ls_gf_dpe_decode_vsync_hpd(dpeSt, &vMask, &hMask);
        if (vMask) {
            OSIncrementAtomic((volatile SInt32 *)&gIrqDpeVsyncTotal);
            for (uint32_t i = 0; i < 4u; i++) {
                if (vMask & (1u << i)) {
                    OSIncrementAtomic((volatile SInt32 *)&gIrqDpeVsyncPipe[i]);
                }
            }
            lsdrm_atomic_or32(&fPendingDpeVsync, vMask);
        }
        if (hMask) {
            OSIncrementAtomic((volatile SInt32 *)&gIrqDpeHpdTotal);
            for (uint32_t i = 0; i < 4u; i++) {
                if (hMask & (1u << i)) {
                    OSIncrementAtomic((volatile SInt32 *)&gIrqDpeHpdPort[i]);
                }
            }
            lsdrm_atomic_or32(&fPendingDpeHpd, hMask);
        }
        if ((vMask || hMask) && fDpeSinkPresent) {
            uint64_t tsAbs = 0ULL;
            clock_get_uptime(&tsAbs);
            fLastDpeTsAbs = tsAbs;
            wakeWorkLoop = true;
        }
    }

    if (s1 & LS_GF_IRQ_BIT_MHU_PAGEERR) {
        ls_gf_mhb_fault_summary sum {};
        ls_gf_handle_mhb_irq(mmio, 0u, 0u, fMhbNum, &sum);
        if (sum.pf_count)     OSAddAtomic((SInt32)sum.pf_count,     (volatile SInt32 *)&gMhbPfCount);
        if (sum.cl_ill_count) OSAddAtomic((SInt32)sum.cl_ill_count, (volatile SInt32 *)&gMhbClIllCount);
        if (sum.pf_count || sum.cl_ill_count) {
            fLastMhbFault  = sum;
            gLastMhbFault  = sum;
            gLastMhbValid  = 1u;
            fMhbLogPending = 1;
            wakeWorkLoop   = true;
        }
    }

    ls_gf_clear_hw_irq(mmio, &s1, &s2, 0u);
    OSIncrementAtomic((volatile SInt32 *)&gIrqCount);
    OSIncrementAtomic((volatile SInt32 *)&gIrqMiscCount);

    /* Independent Vector 1 rate storm guard (>50,000 IRQs in 100 ms disables ONLY misc bits) */
    uint64_t nowAbs = 0ULL;
    clock_get_uptime(&nowAbs);
    if (fMiscRateWinStartAbs == 0ULL || (nowAbs - fMiscRateWinStartAbs) >= fRateWinDurAbs) {
        fMiscRateWinStartAbs = nowAbs;
        fMiscRateWinCount    = 1u;
    } else {
        fMiscRateWinCount++;
        if (fMiscRateWinCount > 50000u) {
            k_mmio_w32(mmio + 0x22c028u, LS_GF_IRQ_BIT_PHB);
            if (fDpeHwArmed) {
                ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 0);
                fDpeHwArmed    = 0;
                gIrqDpeHwArmed = 0;
            }
            fMiscIrqArmed        = 0;
            gIrqMiscStorm        = 2;
            fMiscStormLogPending = 1;
            return true;
        }
    }

    return wakeWorkLoop;
}

void LsDRMDevice::miscInterruptOccurred(IOInterruptEventSource *sender, int count) {
    (void)sender;
    (void)count;
    /* Forward coalesced DPE VSync/HPD events to registered LsGopFB sink on IOWorkLoop thread
     * (never inside primary hardware filter, never holding gLock). */
    uint32_t vMask = lsdrm_atomic_xchg0_32(&fPendingDpeVsync);
    uint32_t hMask = lsdrm_atomic_xchg0_32(&fPendingDpeHpd);
    if ((vMask || hMask) && fDpeSinkLock) {
        uint64_t tsAbs = fLastDpeTsAbs;
        IOService *sink = nullptr;
        IOLockLock(fDpeSinkLock);
        if (fDpeSink) {
            sink = fDpeSink;
            sink->retain();
        }
        IOLockUnlock(fDpeSinkLock);
        if (sink) {
            sink->callPlatformFunction(LS_GOPFB_DPE_IRQ_FN, false,
                                       (void *)(uintptr_t)vMask,
                                       (void *)(uintptr_t)hMask,
                                       (void *)(uintptr_t)tsAbs, nullptr);
            sink->release();
        }
    }
    if (OSCompareAndSwap(1, 0, &fMiscStormLogPending)) {
        LSDRM_ERR("WARNING: MSI Vec1 misc IRQ storm guard tripped (reason=%d misc=%u spurious=%u pf=%u cl_ill=%u dpe=%u) — misc bits masked, Vec0 Phb kept active",
                  gIrqMiscStorm, gIrqMiscCount, gIrqMiscSpurious, gMhbPfCount, gMhbClIllCount, gIrqDpeCount);
    }
    if (OSCompareAndSwap(1, 0, &fThermLogPending)) {
        LSDRM_ERR("WARNING: GPU thermal high-temperature threshold MailBox IRQ #%u", gIrqThermCount);
    }
    if (OSCompareAndSwap(1, 0, &fMhbLogPending)) {
        ls_gf_mhb_fault_summary snap = fLastMhbFault;
        LSDRM_ERR("WARNING: MHB fault IRQ (total pf=%u cl_ill=%u): last mhb=%u procid=%u inv(0,1,2)=%u-%u-%u gpuva=0x%llx eng=0x%x cl_addr=0x%x",
                  gMhbPfCount, gMhbClIllCount, snap.last_mhb, snap.last_procid,
                  snap.last_inv_levels & 1u, (snap.last_inv_levels >> 1) & 1u, (snap.last_inv_levels >> 2) & 1u,
                  (unsigned long long)snap.last_gpuva, snap.last_engine_id, snap.last_cl_addr);
    }
}

bool LsDRMDevice::armHwMsiIrqLocked(uint8_t *mmio, ls_render_dev *rdev) {
    if (gIrqBootOff != 0 || gIrqStormTripped != 0 || !fIntSrc || !fPci || !fMsiCapOff || !mmio) {
        gIrqActive = 0;
        if (rdev) ls_render_set_irq_active(rdev, 0);
        return false;
    }
    fIrqArmed     = 0;
    fMiscIrqArmed = 0;
    __sync_synchronize();
    ls_gf_interrupt_disable(mmio, 0u);

    /* Query PCI Config Space MSI Capability (exact match to lisuan_device.c:686-698) */
    uint16_t msiCtl  = fPci->configRead16(fMsiCapOff + 0x02u);
    uint32_t addrLo  = fPci->configRead32(fMsiCapOff + 0x04u);
    uint32_t addrHi  = 0u;
    uint16_t msiData = 0u;
    uint32_t is64    = (msiCtl & 0x0080u) ? 1u : 0u;
    uint32_t msiEn   = (msiCtl & 0x0001u) ? 1u : 0u;
    uint32_t msiMmEn = (msiCtl & 0x0070u) >> 4;
    if (is64) {
        addrHi  = fPci->configRead32(fMsiCapOff + 0x08u);
        msiData = fPci->configRead16(fMsiCapOff + 0x0cu);
    } else {
        msiData = fPci->configRead16(fMsiCapOff + 0x08u);
    }
    if (!msiEn || addrLo == 0u) {
        LSDRM_LOG("MSI arm skipped: PCI MSI cap@0x%x not enabled (ctl=0x%04x addrLo=0x%08x data=0x%04x)",
                  fMsiCapOff, msiCtl, addrLo, msiData);
        gIrqActive = 0;
        if (rdev) ls_render_set_irq_active(rdev, 0);
        return false;
    }

    uint32_t hwHi = 0u, hwLo = 0u, hwData = 0u;
    int syncRc = ls_gf_msi_sync_mmio(mmio, addrLo, msiData, is64, msiMmEn, msiEn, 0u,
                                     togglePciMsiCb, this, &hwHi, &hwLo, &hwData);
    if (syncRc != 0) {
        LSDRM_ERR("WARNING: MSI MMIO latch timeout (pci=0x%08x_%08x/0x%04x hw=0x%08x/0x%04x) — keeping polling",
                  addrHi, addrLo, msiData, hwLo, hwData);
        gIrqActive = 0;
        if (rdev) ls_render_set_irq_active(rdev, 0);
        return false;
    }

    uint32_t mask1 = computeActiveIrqMaskLocked();
    if (mask1 & LS_GF_IRQ_BIT_DPE) {
        ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 1);
        fDpeHwArmed    = 1;
        gIrqDpeHwArmed = 1;
    } else if (fDpeHwArmed) {
        ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 0);
        fDpeHwArmed    = 0;
        gIrqDpeHwArmed = 0;
    }

    fMmioBase            = mmio;
    fConsecSpurious      = 0u;
    fRateWinCount        = 0u;
    fRateWinStartAbs     = 0ULL;
    fMiscConsecSpurious  = 0u;
    fMiscRateWinCount    = 0u;
    fMiscRateWinStartAbs = 0ULL;
    fIrqArmed            = 1;
    fMiscIrqArmed        = (mask1 != LS_GF_IRQ_BIT_PHB) ? 1 : 0;
    __sync_synchronize();

    ls_gf_interrupt_enable_mask(mmio, mask1, 0u);
    gIrqActive = 1;
    if (rdev) ls_render_set_irq_active(rdev, 1);
    LSDRM_LOG("MSI IRQ armed (vecs=%d vec0=%d vec1=%d cap=0x%x ctl=0x%04x mme=%u 64b=%u pci=0x%08x_%08x/0x%04x hw=0x%08x_%08x/0x%04x mask=0x%08x irq_wait=%d dpe_en=%d)",
              fMsiVecNum, fMsiIndex, fMsiMiscIndex, fMsiCapOff, msiCtl, msiMmEn, is64, addrHi, addrLo, msiData,
              hwHi, hwLo, hwData, mask1, gIrqWaitEnabled, gIrqDpeEnabled);
    return true;
}

void LsDRMDevice::refreshMiscIrqMaskLocked(uint8_t *mmio) {
    if (!mmio || fIrqArmed == 0 || fMsiVecNum < 2 || !fMiscIntSrc || gIrqMiscBootOff != 0 || gIrqMiscStorm != 0) {
        return;
    }
    uint32_t mask1 = computeActiveIrqMaskLocked();
    if (mask1 & LS_GF_IRQ_BIT_DPE) {
        ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 1);
        fDpeHwArmed    = 1;
        gIrqDpeHwArmed = 1;
        k_mmio_w32(mmio + 0x22c028u, mask1);
    } else {
        k_mmio_w32(mmio + 0x22c028u, mask1);
        if (fDpeHwArmed) {
            ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 0);
            fDpeHwArmed    = 0;
            gIrqDpeHwArmed = 0;
        }
    }
    fMiscIrqArmed = (mask1 != LS_GF_IRQ_BIT_PHB) ? 1 : 0;
    __sync_synchronize();
}

void LsDRMDevice::disarmHwMsiIrqLocked(uint8_t *mmio, ls_render_dev *rdev) {
    fIrqArmed     = 0;
    fMiscIrqArmed = 0;
    __sync_synchronize();
    /* 1.3.66: Drain any concurrent MSI Vec0/Vec1 interruptFilter() BAR2 reads before ls_gf_reset_hw(). */
    for (int w = 0; w < 2000 && OSAddAtomic(0, &fInFilterCount) > 0; w++) {
        IODelay(10);
    }
    if (mmio) {
        ls_gf_interrupt_disable(mmio, 0u);
        if (fDpeHwArmed) {
            ls_gf_dpe_set_intr_enable(mmio, LS_GF_DPE_MASK_VSYNC_HPD, 0);
            fDpeHwArmed    = 0;
            gIrqDpeHwArmed = 0;
        }
    }
    gIrqActive = 0;
    if (rdev) ls_render_set_irq_active(rdev, 0);
}

static void lsdrm_arm_slot_irq_locked(LsDRMSlot &sl, uint8_t *mmio) {
    if (sl.dev) sl.dev->armHwMsiIrqLocked(mmio, sl.rdev);
}

static void lsdrm_disarm_slot_irq_locked(LsDRMSlot &sl, uint8_t *mmio) {
    if (sl.dev) sl.dev->disarmHwMsiIrqLocked(mmio, sl.rdev);
}

static uint64_t k_md_page_pa(void *ctx, uint64_t page_index) {
    auto *md = (IOMemoryDescriptor *)ctx;
    if (!md) return 0;
    IOByteCount segLen = 0;
    addr64_t pa = md->getPhysicalSegment((IOByteCount)(page_index * 4096ULL), &segLen, kIOMemoryMapperNone);
    return (uint64_t)pa;
}

/*
 * IOAccelLsDRMClient - Sandbox-safe IOUserClient for WindowServer & ALL sandboxed apps.
 * Hosted either directly on LsDRMDevice or (for Seatbelt sandboxed apps via
 * /System/Library/Sandbox/Profiles/system.sb:213 `(iokit-connection "IOAccelerator")`)
 * on LsVkAccel via LsDRMDevice::callPlatformFunction("LsDRMNewAccelClient").
 */
class IOAccelLsDRMClient : public IOUserClient {
    OSDeclareDefaultStructors(IOAccelLsDRMClient)
    task_t fTask = TASK_NULL;
    int    fSlot = -1;
    int    fBoundSlot = -1;
    bool   fOpened = false;
public:
    void setBoundSlot(int s) { fBoundSlot = s; }

    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override {
        if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
            return false;
        fTask = owningTask;
        return true;
    }
    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        int slot = fBoundSlot;
        if (slot < 0) {
            auto *dev = OSDynamicCast(LsDRMDevice, provider);
            if (!dev || dev->slotIndex() < 0) return false;
            slot = dev->slotIndex();
        }
        fSlot = slot;
        IOLockLock(gLock);
        bool ok = (fSlot >= 0 && fSlot < kMaxDevices && gSlots[fSlot].used && !gSlots[fSlot].gone);
        if (ok) {
            lsdrm_task_acquire_locked(gSlots[fSlot], fTask);
            OSIncrementAtomic(&gOpenCount);
            fOpened = true;
        }
        IOLockUnlock(gLock);
        return ok;
    }
    IOReturn clientClose() override {
        if (fOpened) {
            fOpened = false;
            bool last = true;
            if (fSlot >= 0 && fSlot < kMaxDevices) {
                IOLockLock(gLock);
                last = lsdrm_task_release_locked(gSlots[fSlot], fTask);
                IOLockUnlock(gLock);
            }
            if (last) lsdrm_cleanup_task(fSlot, fTask);
            OSDecrementAtomic(&gOpenCount);
        }
        terminate();
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (selector != 0 || !args || args->scalarInputCount < 1)
            return kIOReturnBadArgument;
        u_long cmd = (u_long)args->scalarInput[0];
        size_t inSz  = args->structureInputSize;
        size_t outSz = args->structureOutputSize;
        size_t maxSz = (inSz > outSz) ? inSz : outSz;
        if (maxSz > 4096) return kIOReturnBadArgument;

        uint8_t stackBuf[512];
        uint8_t *buf = stackBuf;
        bool heap = false;
        if (maxSz > sizeof(stackBuf)) {
            buf = (uint8_t *)IOMalloc(maxSz);
            if (!buf) return kIOReturnNoMemory;
            heap = true;
        }
        if (maxSz > 0) bzero(buf, maxSz);
        if (inSz > 0 && args->structureInput) memcpy(buf, args->structureInput, inSz);

        IOService *directAccel = (fBoundSlot >= 0) ? getProvider() : nullptr;
        int err = lsdrm_dispatch_ioctl(fSlot, cmd, (caddr_t)buf, directAccel);

        if (outSz > 0 && args->structureOutput) memcpy(args->structureOutput, buf, outSz);
        if (heap) IOFree(buf, maxSz);
        if (args->scalarOutput && args->scalarOutputCount >= 1) {
            args->scalarOutput[0] = (uint64_t)(uint32_t)err;
            args->scalarOutputCount = 1;
        }
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(IOAccelLsDRMClient, IOUserClient)
OSDefineMetaClassAndStructors(LsDRMDevice, IOService)

IOReturn LsDRMDevice::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                           void *param1, void *param2, void *param3, void *param4) {
    if (functionName && functionName->isEqualTo(LS_DRM_REG_DPE_SINK_FN)) {
        if (!fDpeSinkLock) return kIOReturnNotReady;
        auto *newSink = (IOService *)param1;
        IOService *oldSink = nullptr;
        IOLockLock(fDpeSinkLock);
        oldSink  = fDpeSink;
        fDpeSink = newSink;
        if (fDpeSink) fDpeSink->retain();
        fDpeSinkPresent  = (fDpeSink != nullptr) ? 1 : 0;
        gIrqDpeSinkBound = fDpeSinkPresent;
        IOLockUnlock(fDpeSinkLock);
        if (oldSink) oldSink->release();
        LSDRM_LOG("DPE IRQ sink %s (dpe_en=%d vecs=%d)",
                  newSink ? "registered" : "unregistered", gIrqDpeEnabled, fMsiVecNum);
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_REG_AUDIO_SINK_FN)) {
        if (!fDpeSinkLock) return kIOReturnNotReady;
        auto *newSink = (IOService *)param1;
        IOService *oldSink = nullptr;
        IOLockLock(fDpeSinkLock);
        oldSink    = fAudioSink;
        fAudioSink = newSink;
        if (fAudioSink) fAudioSink->retain();
        IOLockUnlock(fDpeSinkLock);
        if (oldSink) oldSink->release();
        LSDRM_LOG("Audio reset-quiesce sink %s", newSink ? "registered" : "unregistered");
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_S3_WAIT_READY_FN)) {
        /* 1.3.41 Phase 1 S3 barrier: LsGopFB waits for LsDRM to complete PCI D0 + DMC 0xdeadbeef + MHB/Ring0/VPU */
        uint32_t timeoutMs = (uint32_t)(uintptr_t)param1;
        if (timeoutMs == 0u || timeoutMs > 10000u) timeoutMs = 3000u;
        auto *wakeGenOut = (uint32_t *)param2;
        if (!fS3WaitLock) {
            if (wakeGenOut) *wakeGenOut = fS3WakeGen;
            return kIOReturnSuccess;
        }
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
        IOLockLock(fS3WaitLock);
        while (fS3HwState == 0) {
            int wr = IOLockSleepDeadline(fS3WaitLock, &fS3WaitChan, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) break;
        }
        SInt32 st = fS3HwState;
        uint32_t gen = fS3WakeGen;
        IOLockUnlock(fS3WaitLock);
        if (wakeGenOut) *wakeGenOut = gen;
        return (st > 0) ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_S3_FB_RESUMED_FN)) {
        /* 1.3.41 Phase 1: LsGopFB completed display_device_hw_init() + modeset; safe to unmask Vec1 DPE IRQ (lisuan_drv.c:1127-1128) */
        if (fSlot < 0 || fSlot >= kMaxDevices || !gLock) return kIOReturnNotReady;
        IOLockLock(gLock);
        fDpeS3Hold = 0;
        LsDRMSlot &sl = gSlots[fSlot];
        if (sl.used && !sl.gone && !sl.suspended && sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
            refreshMiscIrqMaskLocked((uint8_t *)sl.bar2Map->getVirtualAddress());
        }
        IOLockUnlock(gLock);
        IOLog("LsDRM: S3 FB resumed: DPE Vec1 IRQ hold released (dpe_en=%d dpe_armed=%d)\n",
              gIrqDpeEnabled, (int)fDpeHwArmed);
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_NEW_ACCEL_CLIENT_FN)) {
        if (!param1 || !param2 || fSlot < 0 || fSlot >= kMaxDevices)
            return kIOReturnBadArgument;
        auto *outClient = (IOUserClient **)param2;
        *outClient = nullptr;
        if (gUserDisabled != 0 || gGpuFaulted != 0 || gSlots[fSlot].faulted)
            return kIOReturnNotReady;
        auto *uc = OSTypeAlloc(IOAccelLsDRMClient);
        if (!uc) return kIOReturnNoMemory;
        uc->setBoundSlot(fSlot);
        if (!uc->initWithTask((task_t)param1, param3, 0, nullptr)) {
            uc->release();
            return kIOReturnError;
        }
        *outClient = uc;
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_GET_TELEMETRY_FN) && param1) {
        auto *req = (LsDRMTelemetry *)param1;
        if (req->abi_version != LS_DRM_TELEMETRY_ABI_VERSION)
            return kIOReturnBadArgument;
        bzero(req, sizeof(*req));
        req->abi_version = LS_DRM_TELEMETRY_ABI_VERSION;
        if (fSlot < 0 || fSlot >= kMaxDevices || !gLock)
            return kIOReturnNotReady;

        bool active = false;
        bool canMailbox = false;
        IOLockLock(gLock);
        {
            LsDRMSlot &sl = gSlots[fSlot];
            if (sl.used && !sl.gone && !sl.suspended) {
                active = true;
                req->vram_total_bytes = sl.totalVram;
                req->vpu_dec_jobs     = gVpuDecJobs;
                req->vpu_enc_jobs     = gVpuEncJobs;
                if (sl.rdev) {
                    ls_render_poll_gpu_time(sl.rdev);
                    ls_render_diag dg {};
                    ls_render_get_diag(sl.rdev, &dg);
                    req->vram_used_bytes = dg.vram_used_bytes + dg.invis_vram_used_bytes;
                    req->submits         = dg.submits;
                    req->ring_busy       = ls_render_is_busy(sl.rdev) ? 1u : 0u;
                    req->valid_mask     |= LS_DRM_TEL_VALID_POOL;
                }
                if (!sl.readOnly && (!sl.faulted || lsdrm_slot_pci_alive(sl)) &&
                    sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                    canMailbox = true;
                }
            }
        }
        IOLockUnlock(gLock);
        if (!active) return kIOReturnNotReady;

        /* 1.3.72 Unified global MCU telemetry cache (2100 ms min Mailbox interval + 4 Hz passive
         * BAR2 SRAM sync, never blocking 25 Hz IOKit callers). Lock order: gMailboxLock -> gLock. */
        if (canMailbox && gMailboxLock) {
            const uint64_t nowNs = k_now_ns();
            if ((nowNs >= gMcuSensorNextPollNs || nowNs >= gMcuSramNextSyncNs) &&
                IOLockTryLock(gMailboxLock)) {
                uint8_t *mmio = nullptr;
                uint64_t bar2Len = 0ULL;
                IOLockLock(gLock);
                LsDRMSlot &sl = gSlots[fSlot];
                if (sl.used && !sl.gone && !sl.suspended && !sl.readOnly &&
                    (!sl.faulted || lsdrm_slot_pci_alive(sl)) &&
                    sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                    mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
                    bar2Len = (uint64_t)sl.bar2Map->getLength();
                }
                IOLockUnlock(gLock);

                if (mmio) {
                    lsdrm_refresh_mcu_sensors_locked(mmio, bar2Len, nullptr, false);
                }
                IOLockUnlock(gMailboxLock);
            }
            req->temp_c      = gMcuTelAvgTempC;
            req->fan_rpm     = gMcuTelFanRpm;
            req->valid_mask |= gMcuTelValidMask;
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_GET_PROC_USAGE_FN) && param1) {
        auto *req = (LsDRMProcUsageReq *)param1;
        if (req->abi_version != LS_DRM_PROC_USAGE_ABI_VER || !req->entries || req->max_entries == 0u)
            return kIOReturnBadArgument;
        req->count = 0u;
        if (fSlot < 0 || fSlot >= kMaxDevices || !gLock)
            return kIOReturnNotReady;
        uint32_t cap = (req->max_entries <= LS_DRM_MAX_PROC_USAGE) ? req->max_entries : LS_DRM_MAX_PROC_USAGE;
        bool active = false;
        IOLockLock(gLock);
        {
            LsDRMSlot &sl = gSlots[fSlot];
            if (sl.used && !sl.gone && !sl.suspended) {
                active = true;
                if (sl.rdev) {
                    static_assert(sizeof(ls_proc_usage) == sizeof(LsDRMProcUsageEntry), "proc usage ABI mismatch");
                    req->count = ls_render_get_proc_usage(sl.rdev, (ls_proc_usage *)req->entries, cap);
                }
            }
        }
        IOLockUnlock(gLock);
        return active ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_BLIT_FN_NAME) && param1) {
        auto *req = (LsDRMBlitReq *)param1;
        if ((req->abi_version != LS_DRM_BLIT_ABI_VERSION && req->abi_version != LS_DRM_BLIT_ABI_VERSION2) ||
            !req->md || !req->bytes)
            return kIOReturnBadArgument;
        auto *md = (IOMemoryDescriptor *)req->md;
        if ((uint64_t)req->bytes > (uint64_t)md->getLength())
            return kIOReturnBadArgument;

        /* Try zero-copy VRAM->BAR0 direct blit first if WindowServer published this scanout surface */
        uint64_t targetFence = 0, fenceOff = 0;
        volatile uint64_t *fencePtr = nullptr;
        int rc = -ENXIO;
        bool usedZeroCopy = false;

        HighPrioGuard blitGuard;
        /* On the independent Ring1 GCE zero-copy path, avoid pulsing gHighPrioWaiters so Ring0 3D apps
         * don't unnecessarily yield 180 times/s; enter only when Ring0 fallback is active. */
        if (gZeroCopyEnabled == 0 || gGceBlitEnabled == 0 || gGceBootOff != 0) {
            blitGuard.enter();
        }

        /* 1.3.49 Zero-copy retry loop: any -EAGAIN from tiled detile or VRAM blit unlocks gLock
         * and waits via MSI IRQ (lsdrm_backpressure_wait_unlocked) instead of busy-waiting under gLock
         * or falling through to sysmem blit. */
        uint64_t zcBudgetEnd = 0ULL;
        bool     zcDidReset  = false;
        for (;;) {
            uint64_t waitFence = 0ULL, wfOff = 0ULL;
            const uint8_t *bar0 = nullptr;
            uint32_t startReset = gResetCount;
            bool retryZc = false;

            IOLockLock(gLock);
            if (fSlot >= 0 && fSlot < kMaxDevices) {
                LsDRMSlot &sl = gSlots[fSlot];
                if (sl.used && !sl.gone && !sl.suspended && !sl.faulted && sl.hwInited && sl.rdev && sl.bar0Map) {
                    lsdrm_set_current_owner_locked(sl.rdev);
                    lsdrm_record_scanout_surf_locked(sl, req->surface_id);
                    if (gZeroCopyEnabled != 0) {
                        /* Prefer live cross-process shared VRAM first when surfshare is active:
                         * linear uses Ring1 bypass raw-blit; 2D tiled uses 1.3.48/1.3.49 Ring1 GCE 2D hardware detile. */
                        if (gSurfShareEnabled != 0 && !gSurfShareBootOff) {
                            uint64_t svOff = 0, svSz = 0;
                            uint8_t  svTiled = 0;
                            if (ls_render_lookup_shared_surf_ex(sl.rdev, req->surface_id, 0, &svOff, &svSz, &svTiled) == 0) {
                                if (!svTiled && svSz >= (uint64_t)req->bytes) {
                                    rc = ls_render_blit_vram_submit(sl.rdev, req->surface_id,
                                                                    svOff, (uint64_t)req->bytes,
                                                                    req->dst_vram_off,
                                                                    &targetFence, &fenceOff);
                                    if (rc == 0) {
                                        fencePtr = (volatile uint64_t *)((uint8_t *)sl.bar0Map->getVirtualAddress() + fenceOff);
                                        usedZeroCopy = true;
                                        gZeroCopyBlits++;
                                    } else if (rc == -EAGAIN) {
                                        waitFence = ls_render_get_pending_wait_fence(sl.rdev);
                                        wfOff     = ls_render_get_pending_wait_fence_off(sl.rdev);
                                        bar0      = (const uint8_t *)sl.bar0Map->getVirtualAddress();
                                        retryZc   = true;
                                    }
                                } else if (svTiled) {
                                    rc = ls_render_blit_tiled_shared_submit(sl.rdev, req->surface_id,
                                                                            (uint64_t)req->bytes,
                                                                            req->dst_vram_off,
                                                                            &targetFence, &fenceOff);
                                    if (rc == 0) {
                                        fencePtr = (volatile uint64_t *)((uint8_t *)sl.bar0Map->getVirtualAddress() + fenceOff);
                                        usedZeroCopy = true;
                                        gZeroCopyBlits++;
                                        gZeroCopyTiledBlits++;
                                    } else if (rc == -EAGAIN) {
                                        waitFence = ls_render_get_pending_wait_fence(sl.rdev);
                                        wfOff     = ls_render_get_pending_wait_fence_off(sl.rdev);
                                        bar0      = (const uint8_t *)sl.bar0Map->getVirtualAddress();
                                        retryZc   = true;
                                    }
                                }
                            }
                        }
                        if (!usedZeroCopy && !retryZc) {
                            for (int i = 0; i < kMaxScanoutSurfs; i++) {
                                if (sl.vramSurfs[i].used &&
                                    sl.vramSurfs[i].surfaceId == req->surface_id &&
                                    sl.vramSurfs[i].bytes >= (uint64_t)req->bytes) {
                                    if (sl.vramSurfs[i].hasSeed &&
                                        req->abi_version >= LS_DRM_BLIT_ABI_VERSION2 &&
                                        sl.vramSurfs[i].surfSeed != req->surf_seed) {
                                        /* CPU IOSurfaceLock wrote newer pixels after last GPU zerocopy publish:
                                         * drop stale VRAM entry immediately and fall through to sysmem DMA blit! */
                                        lsdrm_clear_vram_surf_locked(sl.vramSurfs[i]);
                                        ls_render_blit_vram_invalidate(sl.rdev, req->surface_id);
                                        gZeroCopySeedDrops++;
                                        break;
                                    }
                                    rc = ls_render_blit_vram_submit(sl.rdev, req->surface_id,
                                                                    sl.vramSurfs[i].vramOff,
                                                                    (uint64_t)req->bytes,
                                                                    req->dst_vram_off,
                                                                    &targetFence, &fenceOff);
                                    if (rc == 0) {
                                        fencePtr = (volatile uint64_t *)((uint8_t *)sl.bar0Map->getVirtualAddress() + fenceOff);
                                        usedZeroCopy = true;
                                        gZeroCopyBlits++;
                                    } else if (rc == -EAGAIN) {
                                        waitFence = ls_render_get_pending_wait_fence(sl.rdev);
                                        wfOff     = ls_render_get_pending_wait_fence_off(sl.rdev);
                                        bar0      = (const uint8_t *)sl.bar0Map->getVirtualAddress();
                                        retryZc   = true;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            IOLockUnlock(gLock);
            if (!retryZc) break;
            if (zcBudgetEnd == 0ULL) zcBudgetEnd = k_now_ns() + 2000000000ULL;
            volatile uint64_t *fv = bar0 ? (volatile uint64_t *)(bar0 + wfOff) : nullptr;
            if (lsdrm_backpressure_wait_unlocked(fSlot, fv, waitFence, zcBudgetEnd, startReset, &zcDidReset) != 0) {
                break;
            }
        }

        bool mdPrepared = false;
        if (!usedZeroCopy) {
            blitGuard.enter();
            IOReturn prep = md->prepare(kIODirectionOut);
            if (prep != kIOReturnSuccess) return prep;
            mdPrepared = true;

            uint64_t bpBudgetEnd = 0ULL;
            bool     bpDidReset  = false;
            for (;;) {
                uint64_t waitFence = 0ULL, wfOff = 0ULL;
                const uint8_t *bar0 = nullptr;
                uint32_t startReset = gResetCount;
                IOLockLock(gLock);
                if (fSlot >= 0 && fSlot < kMaxDevices) {
                    LsDRMSlot &sl = gSlots[fSlot];
                    if (sl.used && !sl.gone && !sl.suspended && !sl.faulted && sl.hwInited && sl.rdev && sl.bar0Map) {
                        lsdrm_set_current_owner_locked(sl.rdev);
                        rc = ls_render_blit_submit(sl.rdev, req->surface_id, (uint64_t)req->bytes,
                                                   req->dst_vram_off, k_md_page_pa, md,
                                                   &targetFence, &fenceOff);
                        if (rc == 0) {
                            fencePtr = (volatile uint64_t *)((uint8_t *)sl.bar0Map->getVirtualAddress() + fenceOff);
                        } else if (rc == -EAGAIN) {
                            waitFence = ls_render_get_pending_wait_fence(sl.rdev);
                            wfOff     = ls_render_get_fence_vram_off(sl.rdev);
                            bar0      = (const uint8_t *)sl.bar0Map->getVirtualAddress();
                        }
                    } else {
                        rc = -ENXIO;
                    }
                }
                IOLockUnlock(gLock);
                if (rc != -EAGAIN) break;
                if (bpBudgetEnd == 0ULL) bpBudgetEnd = k_now_ns() + 2000000000ULL;
                volatile uint64_t *fv = bar0 ? (volatile uint64_t *)(bar0 + wfOff) : nullptr;
                if (lsdrm_backpressure_wait_unlocked(fSlot, fv, waitFence, bpBudgetEnd, startReset, &bpDidReset) != 0) {
                    break;
                }
            }
        }

        blitGuard.leave();

        if (rc != 0 || !fencePtr) {
            if (mdPrepared) md->complete(kIODirectionOut);
            return (rc == -EAGAIN) ? kIOReturnNotReady : kIOReturnError;
        }

        /* Lock-free hardware DMA completion wait (3-stage adaptive sub-ms wait) */
        uint32_t blitStartReset = gResetCount;
        bool done = (lsdrm_wait_fence(fencePtr, targetFence, 2000u, nullptr, &blitStartReset) == 0);
        if (mdPrepared) md->complete(kIODirectionOut);
        if (done) lsdrm_try_poll_gpu_time(fSlot);
        if (!done) {
            static uint32_t sBlitTo = 0;
            if (sBlitTo++ < 8) {
                LSDRM_ERR("LsDRMBlitSurface TIMEOUT surf=0x%x bytes=%u target=%llu cur=%llu",
                          req->surface_id, req->bytes,
                          (unsigned long long)targetFence, (unsigned long long)*fencePtr);
            }
            if (gAutoResetOnHang) {
                lsdrm_do_soft_reset(fSlot, "blit_timeout", true, blitStartReset);
            }
            return kIOReturnTimeout;
        }
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_PAGEOFF_FN_NAME) && param1) {
        auto *req = (LsDRMPageoffReq *)param1;
        req->timed_out = 0;
        if (req->abi_version != LS_DRM_PAGEOFF_ABI_VERSION || !req->md || !req->surface_id)
            return kIOReturnBadArgument;
        if (fSlot < 0 || fSlot >= kMaxDevices || !gLock)
            return kIOReturnNotReady;

        auto *md = (IOMemoryDescriptor *)req->md;
        uint64_t ssSize = 0;
        uint8_t  ssTiled = 0;
        int lookRc = -ENOENT;

        IOLockLock(gLock);
        {
            LsDRMSlot &sl = gSlots[fSlot];
            if (sl.used && !sl.gone && !sl.suspended && !sl.faulted && sl.hwInited && sl.rdev && sl.bar0Map) {
                lookRc = ls_render_lookup_shared_surf_ex(sl.rdev, req->surface_id, req->plane, nullptr, &ssSize, &ssTiled);
            } else {
                lookRc = -EAGAIN;
            }
        }
        IOLockUnlock(gLock);

        if (lookRc == -ENOENT) return kIOReturnNotFound;
        if (lookRc != 0)       return kIOReturnNotReady;

        uint64_t mdLen = (uint64_t)md->getLength();
        uint64_t xfer  = req->bytes ? (uint64_t)req->bytes : mdLen;
        if (xfer > mdLen) xfer = mdLen;
        if (!ssTiled && xfer > ssSize) xfer = ssSize;
        xfer &= ~3ULL;
        if (xfer == 0) return kIOReturnSuccess;

        IOReturn prep = md->prepare(kIODirectionIn);
        if (prep != kIOReturnSuccess) return prep;

        uint64_t targetFence = 0, fenceOff = 0;
        volatile uint64_t *fencePtr = nullptr;
        int rc = -ENXIO;
        HighPrioGuard poGuard;
        poGuard.enter();
        uint64_t bpBudgetEnd = 0ULL;
        bool     bpDidReset  = false;
        for (;;) {
            uint64_t waitFence = 0ULL, wfOff = 0ULL;
            const uint8_t *bar0 = nullptr;
            uint32_t startReset = gResetCount;
            IOLockLock(gLock);
            {
                LsDRMSlot &sl = gSlots[fSlot];
                if (sl.used && !sl.gone && !sl.suspended && !sl.faulted && sl.hwInited && sl.rdev && sl.bar0Map) {
                    lsdrm_set_current_owner_locked(sl.rdev);
                    rc = ls_render_pageoff_submit(sl.rdev, req->surface_id, req->plane, xfer,
                                                  k_md_page_pa, md, &targetFence, &fenceOff);
                    if (rc == 0) {
                        fencePtr = (volatile uint64_t *)((uint8_t *)sl.bar0Map->getVirtualAddress() + fenceOff);
                    } else if (rc == -EAGAIN) {
                        waitFence = ls_render_get_pending_wait_fence(sl.rdev);
                        wfOff     = ls_render_get_pending_wait_fence_off(sl.rdev);
                        bar0      = (const uint8_t *)sl.bar0Map->getVirtualAddress();
                    }
                } else {
                    rc = -ENXIO;
                }
            }
            IOLockUnlock(gLock);
            if (rc != -EAGAIN) break;
            if (bpBudgetEnd == 0ULL) bpBudgetEnd = k_now_ns() + 2000000000ULL;
            volatile uint64_t *fv = bar0 ? (volatile uint64_t *)(bar0 + wfOff) : nullptr;
            if (lsdrm_backpressure_wait_unlocked(fSlot, fv, waitFence, bpBudgetEnd, startReset, &bpDidReset) != 0) {
                break;
            }
        }

        poGuard.leave();

        if (rc != 0 || !fencePtr) {
            md->complete(kIODirectionIn);
            if (rc == -ENOENT) return kIOReturnNotFound;
            return (rc == -EAGAIN) ? kIOReturnNotReady : kIOReturnError;
        }

        uint32_t poStartReset = gResetCount;
        bool done = (lsdrm_wait_fence(fencePtr, targetFence, 2000u, nullptr, nullptr) == 0);
        if (!done) {
            /* NEVER unpin host pages while GPU DMA could still be in flight */
            req->timed_out = 1;
            static uint32_t sPoTo = 0;
            if (sPoTo++ < 8) {
                LSDRM_ERR("LsDRMPageoffSurface TIMEOUT surf=0x%x bytes=%llu target=%llu cur=%llu",
                          req->surface_id, (unsigned long long)xfer,
                          (unsigned long long)targetFence, (unsigned long long)*fencePtr);
            }
            if (gAutoResetOnHang) {
                lsdrm_do_soft_reset(fSlot, "pageoff_timeout", true, poStartReset);
            }
            return kIOReturnTimeout;
        }
        md->complete(kIODirectionIn);
        lsdrm_try_poll_gpu_time(fSlot);
        gPageoffBlits++;
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(LS_DRM_UNPIN_FN_NAME) && param1) {
        auto *req = (LsDRMUnpinReq *)param1;
        if (req->abi_version != LS_DRM_UNPIN_ABI_VERSION || !req->surface_id)
            return kIOReturnBadArgument;
        if (fSlot < 0 || fSlot >= kMaxDevices || !gLock)
            return kIOReturnNotReady;
        const bool orphanOnly = (req->flags & LS_DRM_UNPIN_FLAG_ORPHAN_ONLY) != 0u;
        if (orphanOnly && (gGpuFaulted || gUserDisabled))
            return kIOReturnBusy;
        const uint32_t coreFlags = orphanOnly ? LS_SURF_UNPIN_ORPHAN_ONLY : 0u;
        const uint64_t minInvisBytes =
            (orphanOnly && (req->flags & LS_DRM_UNPIN_FLAG_CHECK_WATERMARK) != 0u)
                ? ((uint64_t)gOrphanReclaimHiMb << 20)
                : 0ULL;
        int rc = -ENOENT;
        IOLockLock(gLock);
        {
            LsDRMSlot &sl = gSlots[fSlot];
            if (sl.used && !sl.gone && sl.rdev) {
                bool isScanoutSurf = false;
                if (orphanOnly) {
                    isScanoutSurf = lsdrm_is_scanout_surf_locked(sl, req->surface_id);
                    for (int k = 0; !isScanoutSurf && k < kMaxScanoutSurfs; k++) {
                        if (sl.vramSurfs[k].used && sl.vramSurfs[k].surfaceId == req->surface_id)
                            isScanoutSurf = true;
                    }
                }
                if (isScanoutSurf) {
                    rc = -EBUSY;
                } else {
                    rc = ls_render_surf_unpin_opt(sl.rdev, req->surface_id, req->plane, coreFlags, minInvisBytes);
                    if (rc == 0) gSurfUnpins++;
                    else if (rc == -EAGAIN) gOrphanHiSkips++;
                }
            }
        }
        IOLockUnlock(gLock);
        if (rc == 0) return kIOReturnSuccess;
        return (rc == -EBUSY || rc == -EAGAIN) ? kIOReturnBusy : kIOReturnNotFound;
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOReturn LsDRMDevice::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                    OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (gUserDisabled != 0 || gGpuFaulted != 0 ||
        (fSlot >= 0 && fSlot < kMaxDevices && gSlots[fSlot].faulted)) {
        return kIOReturnNotReady;
    }
    auto *uc = OSTypeAlloc(IOAccelLsDRMClient);
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties) ||
        !uc->attach(this) || !uc->start(this)) {
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

bool LsDRMDevice::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || gMajor < 0) return false;

    /* 1.3.71: Hard primary-ID + Display-class (0x03) guard before touching PCI command or slot 0
     * so HDA Audio function 01:00.1 (4c54:5010, class 0x040300, subsys 4c54:5000) can NEVER attach. */
    const uint16_t checkVid = pciProp16(pci, "vendor-id");
    const uint16_t checkDid = pciProp16(pci, "device-id");
    const uint32_t checkCls = pciPropClassBase(pci);
    if (checkVid != 0x4c54u || checkDid < 0x5000u || checkDid > 0x500eu || checkCls != 0x03u) {
        return false;
    }

    if (PE_parse_boot_argn("-lsdrmoff", nullptr, 0)) {
        LSDRM_LOG("disabled by -lsdrmoff boot-arg");
        return false;
    }
    if (PE_parse_boot_argn("-lssurfshareoff", nullptr, 0)) {
        gSurfShareBootOff = 1;
        gSurfShareEnabled = 0;
        LSDRM_LOG("cross-process surface sharing locked OFF by -lssurfshareoff boot-arg");
    }
    if (PE_parse_boot_argn("-lszerocopyoff", nullptr, 0)) {
        gZeroCopyEnabled = 0;
        LSDRM_LOG("zero-copy scanout disabled by -lszerocopyoff boot-arg");
    }
    if (PE_parse_boot_argn("-lsgceoff", nullptr, 0)) {
        gGceBootOff     = 1;
        gGceBlitEnabled = 0;
        LSDRM_LOG("GCE Ring1 copy engine locked OFF by -lsgceoff boot-arg");
    }
    if (PE_parse_boot_argn("-lscfoff", nullptr, 0)) {
        gCfBootOff = 1;
        gCfEnabled = 0;
        LSDRM_LOG("Hardware DCC/CF compression pool locked OFF by -lscfoff boot-arg");
    }
    if (PE_parse_boot_argn("-lsnohugepage", nullptr, 0)) {
        gHugePageBootOff = 1;
        gHugePageEnabled = 0;
        LSDRM_LOG("64 KiB GPU VRAM huge pages locked OFF by -lsnohugepage boot-arg");
    }
    if (PE_parse_boot_argn("-lsboostoff", nullptr, 0)) {
        gBoostBootOff     = 1;
        gBoostLockEnabled = 0;
        gAutoBoostBootOff = 1;
        gAutoBoostEnabled = 0;
        LSDRM_LOG("MCU Boost Lock & Auto Boost locked OFF by -lsboostoff boot-arg");
    } else {
        if (PE_parse_boot_argn("-lsnoautoboost", nullptr, 0)) {
            gAutoBoostBootOff = 1;
            gAutoBoostEnabled = 0;
            LSDRM_LOG("Auto dynamic MCU Boost locked OFF by -lsnoautoboost boot-arg");
        } else {
            int autoBoostFlag = 0;
            if (PE_parse_boot_argn("lsautoboost", &autoBoostFlag, sizeof autoBoostFlag) && autoBoostFlag != 0) {
                gAutoBoostEnabled = 1;
                LSDRM_LOG("Auto dynamic MCU Boost auto-enabled by lsautoboost=%d boot-arg", autoBoostFlag);
            }
        }
        int boostFlag = 0;
        if (PE_parse_boot_argn("lsboost", &boostFlag, sizeof boostFlag) && boostFlag != 0) {
            gBoostLockEnabled = 1;
            LSDRM_LOG("MCU Boost Lock auto-enabled by lsboost=%d boot-arg", boostFlag);
        }
    }
    if (PE_parse_boot_argn("-lsnoban", nullptr, 0)) {
        gBanBootOff = 1;
        gBanEnabled = 0;
        LSDRM_LOG("Guilty VM fault isolation locked OFF by -lsnoban boot-arg");
    }
    if (PE_parse_boot_argn("-lsevictoff", nullptr, 0)) {
        gEvictBootOff = 1;
        gEvictEnabled = 0;
        LSDRM_LOG("Ring1 GCE inter-VM cold-BO eviction locked OFF by -lsevictoff boot-arg");
    }
    if (PE_parse_boot_argn("-lsbestfitoff", nullptr, 0)) {
        gVramBestFitBootOff = 1;
        gVramBestFitEnabled = 0;
        LSDRM_LOG("Scheme B Top-Down/Bottom-Up Best-Fit VRAM allocator locked OFF by -lsbestfitoff boot-arg");
    }
    if (PE_parse_boot_argn("-lsvramsgoff", nullptr, 0)) {
        gVramSgBootOff = 1;
        gVramSgEnabled = 0;
        LSDRM_LOG("Scheme C 64K multi-extent Scatter-Gather High VRAM locked OFF by -lsvramsgoff boot-arg");
    }
    if (PE_parse_boot_argn("-lsnoirq", nullptr, 0)) {
        gIrqBootOff     = 1;
        gIrqWaitEnabled = 0;
        gIrqDpeBootOff  = 1;
        gIrqDpeEnabled  = 0;
        LSDRM_LOG("PCIe MSI fence IRQ locked OFF by -lsnoirq boot-arg");
    }
    if (PE_parse_boot_argn("-lsnomiscirq", nullptr, 0)) {
        gIrqMiscBootOff = 1;
        gIrqDpeBootOff  = 1;
        gIrqDpeEnabled  = 0;
        LSDRM_LOG("PCIe MSI Vector 1 misc IRQ locked OFF by -lsnomiscirq boot-arg (1-vector mode)");
    } else if (PE_parse_boot_argn("-lsnodpeirq", nullptr, 0)) {
        gIrqDpeBootOff = 1;
        gIrqDpeEnabled = 0;
        LSDRM_LOG("PCIe MSI Vector 1 DPE VSync/HPD IRQ locked OFF by -lsnodpeirq boot-arg");
    }
    if (PE_parse_boot_argn("-lscgoff", nullptr, 0)) {
        gCgBootOff = 1;
        gCgEnabled = 0;
        LSDRM_LOG("Hardware clock gating locked OFF by -lscgoff boot-arg");
    } else {
        int cgFlag = 1;
        if (PE_parse_boot_argn("lscg", &cgFlag, sizeof cgFlag)) {
            gCgEnabled = (cgFlag != 0) ? 1 : 0;
            LSDRM_LOG("Hardware clock gating set to %d by lscg=%d boot-arg", gCgEnabled, cgFlag);
        }
    }
    int roFlag = 0, noMhbFlag = 0;
    PE_parse_boot_argn("lsdrm_ro", &roFlag, sizeof roFlag);
    PE_parse_boot_argn("lsdrm_nomhb", &noMhbFlag, sizeof noMhbFlag);
    int mhbFlag = (noMhbFlag == 0) ? 1 : 0;

    pci->setMemoryEnable(true);
    pci->setBusMasterEnable(true);

    gSingleGpu = lsdrm_detect_single_gpu();
    LSDRM_LOG("GPU topology detected: %s (single_gpu=%d, fault_breaker=%d)",
              gSingleGpu ? "single-GPU (7G100 sole display)" : "multi-GPU (secondary display GPU present)",
              gSingleGpu, gFaultBreakerEnabled);

    ls_drm_pciinfo pinfo = {};
    pinfo.domain       = 0;
    pinfo.bus          = pci->getBusNumber();
    pinfo.dev          = pci->getDeviceNumber();
    pinfo.func         = pci->getFunctionNumber();
    pinfo.vendor_id    = pciProp16(pci, "vendor-id");
    pinfo.device_id    = pciProp16(pci, "device-id");
    pinfo.subvendor_id = pciProp16(pci, "subsystem-vendor-id");
    pinfo.subdevice_id = pciProp16(pci, "subsystem-id");
    pinfo.revision_id  = (uint8_t)pciProp16(pci, "revision-id");

    /* BAR0 = 256 MiB visible VRAM aperture */
    uint64_t bar0Phys   = 0;
    uint64_t visualVram = 256ULL * 1024 * 1024;
    if (IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
        bar0Phys = bar0->getPhysicalAddress();
        if (bar0->getLength() > 0) visualVram = bar0->getLength();
    }

    IOMemoryMap *bar0Map = nullptr;
    if (!roFlag && bar0Phys && visualVram > kGopReserveBytes) {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange(
            bar0Phys, visualVram,
            kIODirectionInOut | kIOMemoryMapperNone | (kIOWriteCombineCache << kCacheShift), TASK_NULL);
        if (md) {
            bar0Map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            md->release();
        }
        if (!bar0Map) LSDRM_ERR("WARNING: BAR0 WC map failed (falling back to RO mode)");
    }

    /* BAR2 = 8 MiB MMIO aperture */
    uint32_t isVirtFn = 0, virtFnId = 0;
    uint32_t gpcReg = 0, gpcMask = 0, fbCfg = 0, mhuDisable = 0;
    uint32_t mhbNum = 6;
    uint64_t maxMhbSize = 2ULL * 1024 * 1024 * 1024;
    uint32_t slcMask = kClusterSliceMaskDefault;
    bool mmioOk = false;

    IOMemoryMap *bar2Map = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2, kIOMapInhibitCache);
    if (bar2Map && bar2Map->getLength() >= kMinMmioLen) {
        const volatile uint8_t *mmio = (const volatile uint8_t *)bar2Map->getVirtualAddress();
        uint32_t vfReg = k_mmio_r32(mmio + kRegVfInfo);
        isVirtFn = (vfReg >> 4) & 0x1u;
        virtFnId = vfReg & 0xfu;
        if (isVirtFn) {
            mhuDisable = k_mmio_r32(mmio + kRegMhuDisableMask) & 0x3fu;
        } else {
            gpcReg  = k_mmio_r32(mmio + kRegGpcMask);
            gpcMask = (gpcReg >> 4) & 0x3fu;
            fbCfg   = k_mmio_r32(mmio + kRegFbCfg);
            maxMhbSize = (fbCfg == kHw24gLocalValue) ? (4ULL << 30) : (2ULL << 30);
        }
        mhbNum = 0;
        for (int i = 0; i < 6; i++) if ((mhuDisable & (1u << i)) == 0) mhbNum++;
        for (int i = 0; i < 6; i++) if (gpcMask & (1u << i)) slcMask &= ~(0xfu << (i * 4));
        /* VPU Phase 0 read-only HWID probe: VC9000D (0x50000/0x58000) + VC9000E (0x60000/0x62000) */
        gVpuVdec0Id  = k_mmio_r32(mmio + 0x50000u);
        uint32_t vdec0Asic = k_mmio_r32(mmio + 0x50800u);
        gVpuVdec1Id  = k_mmio_r32(mmio + 0x58000u);
        uint32_t vdec1Asic = k_mmio_r32(mmio + 0x58800u);
        gVpuVenc0Id  = k_mmio_r32(mmio + 0x60000u);
        uint32_t venc0Main = k_mmio_r32(mmio + 0x60800u);
        gVpuCutreeId = k_mmio_r32(mmio + 0x62000u);
        uint32_t cutreeMain = k_mmio_r32(mmio + 0x62800u);
        LSDRM_LOG("VPU probe (RO): vdec0=0x%08x/asic=0x%08x vdec1=0x%08x/asic=0x%08x venc0=0x%08x/main=0x%08x cutree=0x%08x/main=0x%08x",
                  gVpuVdec0Id, vdec0Asic, gVpuVdec1Id, vdec1Asic,
                  gVpuVenc0Id, venc0Main, gVpuCutreeId, cutreeMain);
        mmioOk = true;
    } else {
        LSDRM_ERR("WARNING: BAR2 map failed or too small, falling back to RO mode");
        OSSafeReleaseNULL(bar2Map);
    }

    bool effectiveRO = (roFlag != 0) || !bar0Map || !bar2Map;
    if (effectiveRO) {
        OSSafeReleaseNULL(bar0Map);
        OSSafeReleaseNULL(bar2Map);
    }

    uint64_t totalVram = (uint64_t)mhbNum * maxMhbSize;
    if (visualVram > totalVram) visualVram = totalVram;
    uint64_t bypassStart = alignUp64(totalVram, 0x100000000ULL) - totalVram;
    uint64_t bypassSize  = totalVram + kBypassRangePcieSpaceSize;
    uint64_t memsize = 0;
    size_t memsizeLen = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &memsizeLen, nullptr, 0) != 0) memsize = 0;
    uint64_t sysMemHalf  = memsize / 2ULL;
    uint64_t sysSegSize  = (sysMemHalf > kBypassRangePcieSpaceSize) ? sysMemHalf : kBypassRangePcieSpaceSize;

    uint64_t cfBytes = (mhbNum >= 5u) ? (64ULL << 20) : (mhbNum == 4u) ? (32ULL << 20)
                     : (mhbNum == 3u) ? (16ULL << 20) : (8ULL << 20);
    uint32_t clSizeCode = (mhbNum >= 5u) ? 4u : (mhbNum == 4u) ? 3u : (mhbNum == 3u) ? 2u : 1u;
    /* 1.3.25 Linux gf.ko exact bottom CF/CL base + 7G100 22/21 full-pool 80 MiB reserve:
     * top 373 MiB gap_size (lisuan_device.c:450-459,607) + bottom CF [0x10000000..0x15000000) (336 MiB). */
    uint64_t gapSize = 0ULL;
    if (mhbNum == 6u) {
        gapSize = (((totalVram * 4ULL / (22ULL * 6ULL)) >> 20) + 1ULL) << 20;
    } else if (mhbNum == 3u) {
        gapSize = (((totalVram / (43ULL * 3ULL)) >> 20) + 1ULL) << 20;
    }
    uint64_t usableTop  = (totalVram > gapSize) ? (totalVram - gapSize) : totalVram;
    uint64_t cfOff      = alignUp64(visualVram, 8ULL << 20);
    uint64_t clPhysEnd  = (mhbNum == 6u)
                        ? (((cfOff + cfBytes) * 22ULL + 20ULL) / 21ULL)
                        : (cfOff + cfBytes + (cfBytes >> 2));
    uint64_t invisStart = alignUp64(clPhysEnd, 8ULL << 20);
    uint64_t invisVram  = (usableTop > invisStart) ? (usableTop - invisStart) : 0ULL;

    ls_adapter_info ai = {};
    ai.vendor_id = pinfo.vendor_id;
    ai.device_id = pinfo.device_id;
    ai.chip_id   = (uint32_t)(pinfo.device_id & 0xFF00u);
    ai.local_heap_alignment = (uint32_t)kGpuHugePageSize;
    ai.pcie_heap_alignment  = (uint32_t)kGpuPageSize;
    ai.seg_count = 3;
    ai.seg_descriptors[0].size  = visualVram > kGopReserveBytes ? (visualVram - kGopReserveBytes) : visualVram;
    ai.seg_descriptors[0].flags = 0x2u; /* cpu_visible */
    ai.seg_descriptors[1].size  = invisVram;
    ai.seg_descriptors[1].flags = 0x0u;
    ai.seg_descriptors[2].size  = sysSegSize;
    ai.seg_descriptors[2].flags = 0x7u;
    ai.gpuva_start        = 0;
    ai.gpuva_size         = 1ULL << 40;
    ai.gpuva_bypass_start = bypassStart;
    ai.gpuva_bypass_size  = bypassSize;
    ai.dma_buffer_private_data_size = kDmaBufPrivDataSize;
    ai.gpc_slc_mask       = slcMask;
    ai.mhb_num            = mhbNum;
    ai.cl_size            = clSizeCode;
    ai.luid_low           = ((uint32_t)pinfo.vendor_id << 16) | pinfo.device_id;
    ai.luid_high          = 1;
    ai.is_virtual         = isVirtFn;
    ai.virtfn_id          = virtFnId;
    ai.msaa_2x_enable     = 1;
    ai.pcie_gen           = 4;
    ai.pci_domain         = pinfo.domain;
    ai.pci_bus            = pinfo.bus;
    ai.pci_dev            = pinfo.dev;
    ai.pci_func           = pinfo.func;

    UserBoMap *umapsBuf = (UserBoMap *)IOMalloc(kUserMapsBytes);
    int *boBuckets      = (int *)IOMalloc(kUmapBucketsBytes);
    int *addrBuckets    = (int *)IOMalloc(kUmapBucketsBytes);
    if (!umapsBuf || !boBuckets || !addrBuckets) {
        if (addrBuckets) IOFree(addrBuckets, kUmapBucketsBytes);
        if (boBuckets)   IOFree(boBuckets, kUmapBucketsBytes);
        if (umapsBuf)    IOFree(umapsBuf, kUserMapsBytes);
        OSSafeReleaseNULL(bar0Map);
        OSSafeReleaseNULL(bar2Map);
        LSDRM_ERR("failed to allocate umaps table/buckets (%zu + 2*%zu bytes)", kUserMapsBytes, kUmapBucketsBytes);
        return false;
    }
    bzero(umapsBuf, kUserMapsBytes);
    for (int i = 0; i < kMaxUserMaps; i++) {
        umapsBuf[i].nextBo   = (i + 1 < kMaxUserMaps) ? (i + 1) : -1;
        umapsBuf[i].nextAddr = -1;
    }
    for (int i = 0; i < kUmapHashBuckets; i++) {
        boBuckets[i]   = -1;
        addrBuckets[i] = -1;
    }

    IOLockLock(gLock);
    int s = -1;
    for (int i = 0; i < kMaxDevices; i++) if (!gSlots[i].used) { s = i; break; }
    if (s >= 0) {
        LsDRMSlot &sl = gSlots[s];
        bzero(&sl, sizeof(sl));
        sl.used           = true;
        sl.readOnly       = effectiveRO;
        sl.initMhbPci     = (mhbFlag != 0);
        sl.pci            = pinfo;
        sl.cardInfo       = ai;
        sl.bar0Phys       = bar0Phys;
        sl.visualVram     = visualVram;
        sl.totalVram      = totalVram;
        sl.mhuDisableMask = mhuDisable;
        sl.bar0Map        = bar0Map;
        sl.bar2Map        = bar2Map;
        sl.umaps          = umapsBuf;
        sl.umapBoBuckets  = boBuckets;
        sl.umapAddrBuckets = addrBuckets;
        sl.umapFreeHead   = 0;
        umapsBuf          = nullptr;
        boBuckets         = nullptr;
        addrBuckets       = nullptr;
        snprintf(sl.unique, sizeof(sl.unique), "pci:%04x:%02x:%02x.%u",
                 pinfo.domain, pinfo.bus, pinfo.dev, pinfo.func);
    }
    IOLockUnlock(gLock);
    if (s < 0) {
        IOFree(addrBuckets, kUmapBucketsBytes);
        IOFree(boBuckets, kUmapBucketsBytes);
        IOFree(umapsBuf, kUserMapsBytes);
        OSSafeReleaseNULL(bar0Map);
        OSSafeReleaseNULL(bar2Map);
        LSDRM_ERR("no free DRM slot");
        return false;
    }

    void *card = devfs_make_node(makedev((__uint32_t)gMajor, (__uint32_t)s),
                                 DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0660, "dri/card%d", s);
    void *render = devfs_make_node(makedev((__uint32_t)gMajor, (__uint32_t)(kRenderMinorBase + s)),
                                   DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "dri/renderD%d", kRenderMinorBase + s);
    if (!card || !render) {
        if (card) devfs_remove(card);
        if (render) devfs_remove(render);
        IOLockLock(gLock);
        UserBoMap *uFree = gSlots[s].umaps;
        int *boFree      = gSlots[s].umapBoBuckets;
        int *adFree      = gSlots[s].umapAddrBuckets;
        gSlots[s].umaps           = nullptr;
        gSlots[s].umapBoBuckets   = nullptr;
        gSlots[s].umapAddrBuckets = nullptr;
        gSlots[s].used = false;
        OSSafeReleaseNULL(gSlots[s].bar0Map);
        OSSafeReleaseNULL(gSlots[s].bar2Map);
        IOLockUnlock(gLock);
        if (adFree) IOFree(adFree, kUmapBucketsBytes);
        if (boFree) IOFree(boFree, kUmapBucketsBytes);
        if (uFree)  IOFree(uFree, kUserMapsBytes);
        LSDRM_ERR("devfs_make_node failed for slot %d", s);
        return false;
    }

    IOLockLock(gLock);
    gSlots[s].cardNode = card;
    gSlots[s].renderNode = render;
    gSlots[s].dev = this;
    IOLockUnlock(gLock);
    fSlot   = s;
    fPci    = pci;
    fMhbNum = (mhbNum > 0u && mhbNum <= 6u) ? mhbNum : 6u;
    fDpeSinkLock = IOLockAlloc();
    fS3WaitLock  = IOLockAlloc();
    fS3HwState   = 1;
    fS3WakeGen   = 0u;
    fDpeS3Hold   = 0;
    nanoseconds_to_absolutetime(100000000ULL, &fRateWinDurAbs); /* 100 ms storm guard window */

    /* 1.3.32 Request 2-vector PCIe MSI via IOPCIDevice::configureInterrupts (BootKC 0xffffff800289a316):
     * allocateDeviceInterrupts appends 2 new MSI specifiers at the tail of IOInterruptSpecifiers when
     * numRequired=2, so take the LAST 2 MSI slots (vec0=Phb fence, vec1=MHB PF / MailBox / opt-in DPE).
     * Automatically falls back to 1.3.31 1-vector mode if -lsnomiscirq is set or configureInterrupts fails. */
    if (!effectiveRO && gIrqBootOff == 0 && bar2Map && bar2Map->getLength() >= kMinMmioLen) {
        IOReturn cfgRc = kIOReturnUnsupported;
        if (gIrqMiscBootOff == 0) {
            cfgRc = pci->configureInterrupts(kIOInterruptTypePCIMessaged, 2u, 2u, 0u);
        }

        int msiSlots[16] = {};
        int msiCount = 0;
        for (int idx = 0; idx < 16 && msiCount < 16; idx++) {
            int intType = 0;
            if (pci->getInterruptType(idx, &intType) != kIOReturnSuccess) break;
            if (intType & kIOInterruptTypePCIMessaged) {
                msiSlots[msiCount++] = idx;
            }
        }

        int vec0Idx = -1;
        int vec1Idx = -1;
        if (cfgRc == kIOReturnSuccess && msiCount >= 2) {
            vec0Idx = msiSlots[msiCount - 2];
            vec1Idx = msiSlots[msiCount - 1];
        } else if (msiCount >= 1) {
            vec0Idx = msiSlots[msiCount - 1];
        }

        IOByteCount capOff = 0;
        if (vec0Idx >= 0 && pci->extendedFindPCICapability(kIOPCIMSICapability, &capOff) != 0 && capOff != 0) {
            fWorkLoop = IOWorkLoop::workLoop();
            if (fWorkLoop) {
                fIntSrc = IOFilterInterruptEventSource::filterInterruptEventSource(
                    this,
                    OSMemberFunctionCast(IOInterruptEventSource::Action, this, &LsDRMDevice::interruptOccurred),
                    OSMemberFunctionCast(IOFilterInterruptEventSource::Filter, this, &LsDRMDevice::interruptFilter),
                    pci, vec0Idx);
                if (fIntSrc && fWorkLoop->addEventSource(fIntSrc) == kIOReturnSuccess) {
                    fMsiIndex  = vec0Idx;
                    fMsiVecNum = 1;
                    fMsiCapOff = (uint32_t)capOff;
                    fMmioBase  = (uint8_t *)bar2Map->getVirtualAddress();
                    fIntSrc->enable();

                    if (vec1Idx >= 0) {
                        fMiscIntSrc = IOFilterInterruptEventSource::filterInterruptEventSource(
                            this,
                            OSMemberFunctionCast(IOInterruptEventSource::Action, this, &LsDRMDevice::miscInterruptOccurred),
                            OSMemberFunctionCast(IOFilterInterruptEventSource::Filter, this, &LsDRMDevice::miscInterruptFilter),
                            pci, vec1Idx);
                        if (fMiscIntSrc && fWorkLoop->addEventSource(fMiscIntSrc) == kIOReturnSuccess) {
                            fMsiMiscIndex = vec1Idx;
                            fMsiVecNum    = 2;
                            fMiscIntSrc->enable();
                        } else {
                            LSDRM_ERR("WARNING: MSI Vec1 IOFilterInterruptEventSource failed (idx=%d) — using 1-vector mode", vec1Idx);
                            OSSafeReleaseNULL(fMiscIntSrc);
                        }
                    }

                    gMsiVecNum = fMsiVecNum;
                    uint16_t ctl = pci->configRead16(fMsiCapOff + 0x02u);
                    LSDRM_LOG("MSI registered (vecs=%d cfgRc=0x%x msiSlots=%d vec0=%d vec1=%d cap=0x%x pci_msi_ctl=0x%04x pre_22c00c=0x%08x; lazy HW arm on render init)",
                              fMsiVecNum, (unsigned)cfgRc, msiCount, fMsiIndex, fMsiMiscIndex, fMsiCapOff, ctl, k_mmio_r32(fMmioBase + 0x22c00cu));
                } else {
                    LSDRM_ERR("WARNING: IOFilterInterruptEventSource init/add failed (vec=%d) — polling only", vec0Idx);
                    OSSafeReleaseNULL(fIntSrc);
                    OSSafeReleaseNULL(fWorkLoop);
                }
            }
        } else {
            LSDRM_LOG("MSI not registered (vec0Idx=%d msiCount=%d cfgRc=0x%x cap=0x%x) — polling only",
                      vec0Idx, msiCount, (unsigned)cfgRc, (unsigned)capOff);
        }
    }

    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, kLsDrmPowerStates, 2);
    changePowerStateTo(1);

    pci->setProperty("lsdrm-claimed", kOSBooleanTrue);
    /* 1.3.68: Read-only MCU SRAM header metadata (zero mailbox writes, safe on all 0x5000..0x500E SKUs)
     * plus one-shot read-only MCU mailbox 0x00080241 for FM / GDDR6 MR8 Real / ClusterMask / Boost cap.
     * Boost Lock capability stays strictly gated on PCI device_id == 0x5006 && (word5 & 1) (LSGKMD.sys). */
    char mcuFwVer[32] = {};
    char mcuBuildTime[32] = {};
    uint32_t mcuFmMemCode = 0u;
    uint8_t fmMaj = 0u, fmMin = 0u, fmPat = 0u;
    bool fmParsed = false;
    {
        uint8_t *sramMmio = nullptr;
        IOLockLock(gLock);
        if (gSlots[s].used && !gSlots[s].gone && !gSlots[s].suspended &&
            gSlots[s].bar2Map && gSlots[s].bar2Map->getLength() >= kMinMmioLen) {
            sramMmio = (uint8_t *)gSlots[s].bar2Map->getVirtualAddress();
        }
        IOLockUnlock(gLock);
        if (sramMmio) {
            char rawFw[32] = {};
            ls_gf_get_hw_fm_version(sramMmio, rawFw);
            size_t n = 0;
            while (n < 31u && rawFw[n] >= 0x20 && rawFw[n] <= 0x7e) {
                mcuFwVer[n] = rawFw[n];
                n++;
            }
            mcuFwVer[n] = '\0';
            ls_gf_get_hw_fm_build_time(sramMmio, mcuBuildTime);
            mcuFmMemCode = ls_gf_get_hw_fm_mem_code(sramMmio);
            fmParsed = (ls_gf_parse_fm_version(sramMmio, &fmMaj, &fmMin, &fmPat) == 0);
        }
    }

    bool slotBoostCap = false;
    uint32_t boostCapWords[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
    int boostCapRc = -99;
    bool didMcuMboxProbe = false;
    const bool mcuMboxAllowed = (pinfo.device_id == 0x5006u) ||
                                (fmParsed && (fmMaj > 2u || (fmMaj == 2u && fmMin >= 5u)));
    if (!effectiveRO && mcuMboxAllowed && gMailboxLock) {
        IOLockLock(gMailboxLock);
        uint8_t *capMmio = nullptr;
        IOLockLock(gLock);
        if (gSlots[s].used && !gSlots[s].gone && !gSlots[s].readOnly && !gSlots[s].suspended &&
            gSlots[s].bar2Map && gSlots[s].bar2Map->getLength() >= kMinMmioLen) {
            capMmio = (uint8_t *)gSlots[s].bar2Map->getVirtualAddress();
        }
        IOLockUnlock(gLock);
        if (capMmio) {
            didMcuMboxProbe = true;
            boostCapRc = ls_gf_query_boost_cap(capMmio, boostCapWords);
            slotBoostCap = (pinfo.device_id == 0x5006u && boostCapRc == 1);
        }
        IOLockUnlock(gMailboxLock);
    }
    IOLockLock(gLock);
    strlcpy(gSlots[s].mcuFwVersion, mcuFwVer, sizeof(gSlots[s].mcuFwVersion));
    strlcpy(gSlots[s].mcuBuildTime, mcuBuildTime, sizeof(gSlots[s].mcuBuildTime));
    gSlots[s].mcuFmMemCode   = mcuFmMemCode;
    memcpy(gSlots[s].mcuMboxWords, boostCapWords, sizeof(gSlots[s].mcuMboxWords));
    gSlots[s].mcuMboxRc      = boostCapRc;
    gSlots[s].mcuMboxQueried = didMcuMboxProbe;
    gSlots[s].boostCap       = slotBoostCap;
    {
        int anyCap = 0;
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && !gSlots[i].readOnly && gSlots[i].boostCap) {
                anyCap = 1;
                break;
            }
        }
        gBoostCap = anyCap;
    }
    IOLockUnlock(gLock);
    if (!gBoostCap) {
        gBoostLockEnabled = 0;
        gAutoBoostEnabled = 0;
        gBoostHwActive    = 0;
    }
    LSDRM_LOG("MCU probe dev=0x%04x fw=%s build=%s sram_fm=0x%08x rc=%d boost_cap=%d words=[0x%x,0x%x,0x%x,0x%x,0x%x,0x%x]",
              (unsigned)pinfo.device_id,
              mcuFwVer[0] ? mcuFwVer : "-",
              mcuBuildTime[0] ? mcuBuildTime : "-",
              mcuFmMemCode, boostCapRc, slotBoostCap ? 1 : 0,
              boostCapWords[0], boostCapWords[1], boostCapWords[2],
              boostCapWords[3], boostCapWords[4], boostCapWords[5]);

    if (!effectiveRO && slotBoostCap && gBoostLockEnabled && !gBoostBootOff && gMailboxLock) {
        IOLockLock(gMailboxLock);
        uint8_t *boostMmio = nullptr;
        IOLockLock(gLock);
        if (gSlots[s].used && !gSlots[s].gone && !gSlots[s].readOnly && !gSlots[s].suspended &&
            gSlots[s].boostCap && gSlots[s].bar2Map && gSlots[s].bar2Map->getLength() >= kMinMmioLen) {
            boostMmio = (uint8_t *)gSlots[s].bar2Map->getVirtualAddress();
        }
        IOLockUnlock(gLock);
        if (boostMmio) {
            ls_gf_set_boost_lock(boostMmio, 1u);
            IOSleep(10);
            gBoostHwActive = 1;
            LSDRM_LOG("MCU Boost Lock applied at attach (lsboost=1, arg0=3)");
        }
        IOLockUnlock(gMailboxLock);
    }
    if (!effectiveRO && slotBoostCap && !gBoostBootOff) {
        fBoostWorkLoop = IOWorkLoop::workLoop();
        if (fBoostWorkLoop) {
            fBoostTimer = IOTimerEventSource::timerEventSource(
                this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &LsDRMDevice::onAutoBoostTimer));
            if (fBoostTimer && fBoostWorkLoop->addEventSource(fBoostTimer) == kIOReturnSuccess) {
                syncAutoBoostTimer();
            } else {
                OSSafeReleaseNULL(fBoostTimer);
                OSSafeReleaseNULL(fBoostWorkLoop);
            }
        }
    }
    LSDRM_LOG("Stage 5 v1.3.0 attached %04x:%04x at %s -> /dev/dri/renderD%d + IOAccelLsDRMClient + LsDRMBlitSurface + S3 PM + GPU soft-reset (mode=%s, mhb_pci=%d, 128 VMs/13 procid LRU, per-VM 64k BOs, 262k O(1) umaps, zero-copy VRAM->BAR0, boost_cap=%d, boot_mmio_writes=%d)",
              pinfo.vendor_id, pinfo.device_id, gSlots[s].unique, kRenderMinorBase + s,
              effectiveRO ? "RO" : "RENDER_LAZY", mhbFlag ? 1 : 0,
              slotBoostCap ? 1 : 0,
              (didMcuMboxProbe ? 3 : 0) + ((!effectiveRO && slotBoostCap && gBoostLockEnabled && !gBoostBootOff) ? 4 : 0));
    LSDRM_LOG("straps(mmio=%d): bar0=0x%llx (%llu MiB, GOP reserve %llu MiB) vf=%u/%u gpc=0x%08x fbCfg=0x%08x slc=0x%06x mhb=%u vram=%llu MiB",
              mmioOk ? 1 : 0, (unsigned long long)bar0Phys, (unsigned long long)(visualVram >> 20),
              (unsigned long long)(kGopReserveBytes >> 20),
              isVirtFn, virtFnId, gpcReg, fbCfg, slcMask, mhbNum, (unsigned long long)(totalVram >> 20));
    registerService();
    return true;
}

static uint32_t lsdrm_quiet_pci_siblings(IOPCIDevice *self, IOPCIDevice *sibs[4], uint16_t sibCmds[4]) {
    if (!self) return 0u;
    IOService *pp = self->getProvider();
    OSIterator *kids = pp ? pp->getChildIterator(gIOServicePlane) : nullptr;
    if (!kids) return 0u;
    const UInt8 sb = self->getBusNumber(), sd = self->getDeviceNumber(), sf = self->getFunctionNumber();
    uint32_t n = 0u;
    while (OSObject *e = kids->getNextObject()) {
        IOPCIDevice *d = OSDynamicCast(IOPCIDevice, e);
        if (!d || d == self || n >= 4u) continue;
        if (d->getBusNumber() != sb || d->getDeviceNumber() != sd || d->getFunctionNumber() == sf) continue;
        d->retain();
        uint16_t c = d->configRead16(kIOPCIConfigCommand);
        d->configWrite16(kIOPCIConfigCommand, (uint16_t)(c & ~0x0007u)); /* I/O + Mem + BusMaster off (NVRM.cpp:668) */
        sibs[n]    = d;
        sibCmds[n] = c;
        n++;
    }
    kids->release();
    return n;
}

static void lsdrm_restore_pci_siblings(IOPCIDevice *sibs[4], const uint16_t sibCmds[4], uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) {
        if (!sibs[i]) continue;
        uint16_t cur = sibs[i]->configRead16(kIOPCIConfigCommand);
        sibs[i]->configWrite16(kIOPCIConfigCommand, (uint16_t)((cur & ~0x0007u) | (sibCmds[i] & 0x0007u)));
        sibs[i]->release();
        sibs[i] = nullptr;
    }
}

void LsDRMDevice::releaseS3Bar0Backup() {
    for (uint32_t i = 0u; i < kS3Bar0MaxChunks; i++) {
        OSSafeReleaseNULL(fS3Bar0.chunks[i]);
        fS3Bar0.chunkLens[i] = 0u;
    }
    if (fS3Bar0.spans) {
        IOFree(fS3Bar0.spans, (size_t)fS3Bar0.spanCount * sizeof(ls_s3_vram_span));
        fS3Bar0.spans = nullptr;
    }
    fS3Bar0.valid      = false;
    fS3Bar0.ptRequired = false;
    fS3Bar0.spanCount  = 0u;
    fS3Bar0.totalBytes = 0ULL;
    fS3Bar0.ptBytes    = 0ULL;
    fS3Bar0.visBytes   = 0ULL;
    fS3Bar0.chunkCount = 0u;
}

bool LsDRMDevice::saveS3Bar0Backup(IOMemoryMap *bar0Map, const ls_s3_vram_span *spans, uint32_t nspans,
                                   uint64_t ptBytes, uint64_t visBytes) {
    releaseS3Bar0Backup();
    fS3Bar0.ptRequired = (ptBytes > 0ULL);
    if (!bar0Map || !spans || nspans == 0u) {
        fS3Bar0.valid = !fS3Bar0.ptRequired;
        return fS3Bar0.valid;
    }

    const uint8_t *vramBase = (const uint8_t *)bar0Map->getVirtualAddress();
    const uint64_t vramLen  = (uint64_t)bar0Map->getLength();
    if (!vramBase || vramLen == 0ULL) return false;

    uint64_t total = 0ULL;
    for (uint32_t i = 0u; i < nspans; i++) {
        if (spans[i].size == 0ULL || spans[i].off > vramLen || spans[i].size > vramLen - spans[i].off) {
            return false;
        }
        total += spans[i].size;
    }
    if (total == 0ULL) {
        fS3Bar0.valid = true;
        return true;
    }
    if (total > (uint64_t)kS3Bar0MaxChunks * (uint64_t)kS3Bar0ChunkSize) return false;

    fS3Bar0.spans = (ls_s3_vram_span *)IOMalloc((size_t)nspans * sizeof(ls_s3_vram_span));
    if (!fS3Bar0.spans) return false;
    memcpy(fS3Bar0.spans, spans, (size_t)nspans * sizeof(ls_s3_vram_span));
    fS3Bar0.spanCount  = nspans;
    fS3Bar0.totalBytes = total;
    fS3Bar0.ptBytes    = ptBytes;
    fS3Bar0.visBytes   = visBytes;

    /* Allocate chunked wired non-contiguous host RAM (4 MiB/chunk avoids kernel VA fragmentation) */
    uint64_t remAlloc = total;
    uint32_t nc = 0u;
    while (remAlloc > 0ULL && nc < kS3Bar0MaxChunks) {
        size_t clen = (remAlloc > (uint64_t)kS3Bar0ChunkSize) ? kS3Bar0ChunkSize : (size_t)remAlloc;
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, (vm_size_t)clen, 4096);
        if (!md || !md->getBytesNoCopy()) {
            OSSafeReleaseNULL(md);
            bool req = fS3Bar0.ptRequired;
            releaseS3Bar0Backup();
            fS3Bar0.ptRequired = req;
            return false;
        }
        fS3Bar0.chunks[nc]    = md;
        fS3Bar0.chunkLens[nc] = (uint32_t)clen;
        remAlloc -= (uint64_t)clen;
        nc++;
    }
    fS3Bar0.chunkCount = nc;

    /* Stream-copy every span from WC BAR0 VRAM into wired host RAM chunks */
    uint32_t ci = 0u;
    size_t   co = 0u;
    for (uint32_t i = 0u; i < nspans; i++) {
        const uint8_t *src = vramBase + spans[i].off;
        uint64_t left = spans[i].size;
        while (left > 0ULL && ci < nc) {
            size_t avail = (size_t)fS3Bar0.chunkLens[ci] - co;
            size_t take  = (left < (uint64_t)avail) ? (size_t)left : avail;
            uint8_t *dst = (uint8_t *)fS3Bar0.chunks[ci]->getBytesNoCopy() + co;
            memcpy(dst, src, take);
            src  += take;
            left -= (uint64_t)take;
            co   += take;
            if (co >= (size_t)fS3Bar0.chunkLens[ci]) { ci++; co = 0u; }
        }
    }
    fS3Bar0.valid = true;
    return true;
}

bool LsDRMDevice::restoreS3Bar0Backup(IOMemoryMap *bar0Map) {
    if (!fS3Bar0.valid) {
        bool ok = !fS3Bar0.ptRequired;
        releaseS3Bar0Backup();
        return ok;
    }
    if (fS3Bar0.totalBytes == 0ULL) {
        releaseS3Bar0Backup();
        return true;
    }
    if (!bar0Map || !bar0Map->getVirtualAddress()) {
        releaseS3Bar0Backup();
        return false;
    }
    uint8_t *vramBase      = (uint8_t *)bar0Map->getVirtualAddress();
    const uint64_t vramLen = (uint64_t)bar0Map->getLength();
    uint32_t ci = 0u;
    size_t   co = 0u;
    for (uint32_t i = 0u; i < fS3Bar0.spanCount; i++) {
        uint64_t off  = fS3Bar0.spans[i].off;
        uint64_t left = fS3Bar0.spans[i].size;
        if (off > vramLen || left > vramLen - off) {
            releaseS3Bar0Backup();
            return false;
        }
        uint8_t *dst = vramBase + off;
        while (left > 0ULL && ci < fS3Bar0.chunkCount) {
            size_t avail = (size_t)fS3Bar0.chunkLens[ci] - co;
            size_t take  = (left < (uint64_t)avail) ? (size_t)left : avail;
            const uint8_t *src = (const uint8_t *)fS3Bar0.chunks[ci]->getBytesNoCopy() + co;
            memcpy(dst, src, take);
            dst  += take;
            left -= (uint64_t)take;
            co   += take;
            if (co >= (size_t)fS3Bar0.chunkLens[ci]) { ci++; co = 0u; }
        }
    }
    __asm__ __volatile__("sfence" ::: "memory");
    releaseS3Bar0Backup();
    return true;
}

struct S3ChunkPageCtx {
    IOBufferMemoryDescriptor *md;
    uint64_t                  baseOff;
};

static uint64_t s3_chunk_page_pa(void *ctx, uint64_t page_index) {
    const auto *c = (const S3ChunkPageCtx *)ctx;
    if (!c || !c->md) return 0ULL;
    IOByteCount segLen = 0;
    addr64_t pa = c->md->getPhysicalSegment((IOByteCount)(c->baseOff + (page_index << 12)),
                                            &segLen, kIOMemoryMapperNone);
    return (uint64_t)pa;
}

struct S3DmaBounce {
    IOBufferMemoryDescriptor *md;
    uint8_t                  *vaddr;
    uint64_t                 *pagePAs;
    size_t                    len;
    uint32_t                  pageCount;
};

static void s3_bounce_free(S3DmaBounce *b) {
    if (!b) return;
    if (b->pagePAs && b->pageCount > 0u) {
        IOFree(b->pagePAs, (size_t)b->pageCount * sizeof(uint64_t));
        b->pagePAs = nullptr;
    }
    if (b->md) {
        b->md->complete(kIODirectionInOut);
        b->md->release();
        b->md = nullptr;
    }
    b->vaddr     = nullptr;
    b->len       = 0u;
    b->pageCount = 0u;
}

static bool s3_bounce_alloc(S3DmaBounce *b, uint64_t totalBytes, size_t maxBytes) {
    if (!b || totalBytes == 0ULL || maxBytes < 4096u) return false;
    *b = {};
    size_t want = (totalBytes < (uint64_t)maxBytes) ? (size_t)totalBytes : maxBytes;
    want &= ~(size_t)0xfffu;
    if (want < 4096u) return false;

    /* Step down 16 MiB -> 8 MiB -> 4 MiB on tight kernel VA/RAM */
    size_t tryLen = want;
    for (int attempt = 0; attempt < 3; attempt++) {
        IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, kIODirectionInOut, (vm_size_t)tryLen, 4096);
        if (md) {
            uint8_t *va = (uint8_t *)md->getBytesNoCopy();
            if (va && md->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                uint32_t npages = (uint32_t)(tryLen >> 12);
                uint64_t *pas = (uint64_t *)IOMalloc((size_t)npages * sizeof(uint64_t));
                bool paOk = (pas != nullptr);
                if (paOk) {
                    uint32_t p = 0u;
                    while (p < npages) {
                        IOByteCount segLen = 0;
                        addr64_t pa = md->getPhysicalSegment((IOByteCount)((uint64_t)p << 12),
                                                             &segLen, kIOMemoryMapperNone);
                        if (!pa || (pa & 0xfffULL) != 0ULL || segLen < 4096u || (segLen & 0xfffu) != 0u) {
                            paOk = false;
                            break;
                        }
                        uint32_t run = (uint32_t)(segLen >> 12);
                        if (run > npages - p) run = npages - p;
                        for (uint32_t r = 0u; r < run; r++) {
                            uint64_t pagePa = (uint64_t)pa + ((uint64_t)r << 12);
                            if ((pagePa >> 40) != 0ULL) { paOk = false; break; }
                            pas[p + r] = pagePa;
                        }
                        if (!paOk) break;
                        p += run;
                    }
                }
                if (paOk) {
                    b->md        = md;
                    b->vaddr     = va;
                    b->pagePAs   = pas;
                    b->len       = tryLen;
                    b->pageCount = npages;
                    return true;
                }
                if (pas) IOFree(pas, (size_t)npages * sizeof(uint64_t));
                md->complete(kIODirectionInOut);
            }
            md->release();
        }
        if (tryLen <= 4u * 1024u * 1024u) break;
        tryLen >>= 1;
        tryLen &= ~(size_t)0xfffu;
    }
    return false;
}

static uint64_t s3_bounce_page_pa(void *ctx, uint64_t page_index) {
    const auto *b = (const S3DmaBounce *)ctx;
    if (!b || !b->pagePAs || page_index >= (uint64_t)b->pageCount) return 0ULL;
    return b->pagePAs[page_index];
}

void LsDRMDevice::releaseS3InvisBackup() {
    if (fS3Invis.wiredMds) {
        for (uint32_t i = 0u; i < fS3Invis.chunkCount; i++) {
            if (fS3Invis.wiredMds[i]) {
                fS3Invis.wiredMds[i]->complete(kIODirectionInOut);
                fS3Invis.wiredMds[i]->release();
                fS3Invis.wiredMds[i] = nullptr;
            }
        }
        IOFree(fS3Invis.wiredMds, (size_t)fS3Invis.chunkCap * sizeof(IOBufferMemoryDescriptor *));
        fS3Invis.wiredMds = nullptr;
    }
    if (fS3Invis.pageChunks) {
        for (uint32_t i = 0u; i < fS3Invis.chunkCount; i++) {
            if (fS3Invis.pageChunks[i]) {
                vm_size_t clen = fS3Invis.chunkLens ? (vm_size_t)fS3Invis.chunkLens[i] : 0u;
                bool isPg = fS3Invis.chunkIsPg ? (fS3Invis.chunkIsPg[i] != 0u) : false;
                if (clen > 0u) {
                    if (isPg) IOFreePageable(fS3Invis.pageChunks[i], clen);
                    else      IOFreeAligned(fS3Invis.pageChunks[i], clen);
                }
                fS3Invis.pageChunks[i] = nullptr;
            }
        }
        IOFree(fS3Invis.pageChunks, (size_t)fS3Invis.chunkCap * sizeof(void *));
        fS3Invis.pageChunks = nullptr;
    }
    if (fS3Invis.chunkIsPg) {
        IOFree(fS3Invis.chunkIsPg, (size_t)fS3Invis.chunkCap * sizeof(uint8_t));
        fS3Invis.chunkIsPg = nullptr;
    }
    if (fS3Invis.chunkLens) {
        IOFree(fS3Invis.chunkLens, (size_t)fS3Invis.chunkCap * sizeof(uint32_t));
        fS3Invis.chunkLens = nullptr;
    }
    if (fS3Invis.spans) {
        IOFree(fS3Invis.spans, (size_t)fS3Invis.spanCap * sizeof(ls_s3_vram_span));
        fS3Invis.spans = nullptr;
    }
    fS3Invis.valid         = false;
    fS3Invis.pageableMode  = false;
    fS3Invis.spanCount     = 0u;
    fS3Invis.spanCap       = 0u;
    fS3Invis.totalBytes    = 0ULL;
    fS3Invis.cfBytes       = 0ULL;
    fS3Invis.invisBytes    = 0ULL;
    fS3Invis.pageableBytes = 0ULL;
    fS3Invis.wiredBytes    = 0ULL;
    fS3Invis.chunkCount    = 0u;
    fS3Invis.chunkCap      = 0u;
}

bool LsDRMDevice::saveS3InvisBackup(const ls_s3_vram_span *spans, uint32_t nspans,
                                    uint64_t cfBytes, uint64_t invisBytes,
                                    bool usePageable, S3InvisStats *statsOut) {
    if (statsOut) {
        *statsOut = {};
        statsOut->pageableMode = usePageable;
        statsOut->cfBytes      = cfBytes;
        statsOut->invisBytes   = invisBytes;
    }
    releaseS3InvisBackup();
    if (!spans || nspans == 0u) {
        fS3Invis.valid = true;
        return true;
    }

    uint64_t total = 0ULL;
    for (uint32_t i = 0u; i < nspans; i++) {
        if (spans[i].size == 0ULL || (spans[i].off & 0xfffULL) != 0ULL ||
            (spans[i].size & 0xfffULL) != 0ULL) {
            if (statsOut) statsOut->err = -EINVAL;
            return false;
        }
        total += spans[i].size;
    }
    if (statsOut) statsOut->totalBytes = total;
    if (total == 0ULL) {
        fS3Invis.valid = true;
        return true;
    }

    if (!usePageable) {
        /* Default fast path (1.3.45): direct Ring1 GCE DMA into 16 MiB wired non-contiguous chunks */
        if (total > (uint64_t)kS3InvisMaxWiredChunks * (uint64_t)kS3InvisWiredChunkSize) {
            if (statsOut) statsOut->err = -E2BIG;
            return false;
        }
        uint32_t needChunks = (uint32_t)((total + (uint64_t)kS3InvisWiredChunkSize - 1ULL) / (uint64_t)kS3InvisWiredChunkSize);
        fS3Invis.spans     = (ls_s3_vram_span *)IOMalloc((size_t)nspans * sizeof(ls_s3_vram_span));
        fS3Invis.wiredMds  = (IOBufferMemoryDescriptor **)IOMalloc((size_t)needChunks * sizeof(IOBufferMemoryDescriptor *));
        fS3Invis.chunkLens = (uint32_t *)IOMalloc((size_t)needChunks * sizeof(uint32_t));
        if (!fS3Invis.spans || !fS3Invis.wiredMds || !fS3Invis.chunkLens) {
            if (fS3Invis.spans)     { IOFree(fS3Invis.spans,     (size_t)nspans * sizeof(ls_s3_vram_span)); fS3Invis.spans = nullptr; }
            if (fS3Invis.wiredMds)  { IOFree(fS3Invis.wiredMds,  (size_t)needChunks * sizeof(IOBufferMemoryDescriptor *)); fS3Invis.wiredMds = nullptr; }
            if (fS3Invis.chunkLens) { IOFree(fS3Invis.chunkLens, (size_t)needChunks * sizeof(uint32_t)); fS3Invis.chunkLens = nullptr; }
            if (statsOut) statsOut->err = -ENOMEM;
            return false;
        }
        fS3Invis.pageableMode  = false;
        fS3Invis.spanCap       = nspans;
        fS3Invis.spanCount     = nspans;
        fS3Invis.chunkCap      = needChunks;
        fS3Invis.totalBytes    = total;
        fS3Invis.cfBytes       = cfBytes;
        fS3Invis.invisBytes    = invisBytes;
        fS3Invis.pageableBytes = 0ULL;
        fS3Invis.wiredBytes    = 0ULL;
        memcpy(fS3Invis.spans, spans, (size_t)nspans * sizeof(ls_s3_vram_span));
        bzero(fS3Invis.wiredMds,  (size_t)needChunks * sizeof(IOBufferMemoryDescriptor *));
        bzero(fS3Invis.chunkLens, (size_t)needChunks * sizeof(uint32_t));

        uint64_t remAlloc = total;
        uint32_t nc = 0u;
        while (remAlloc > 0ULL && nc < needChunks) {
            size_t clen = (remAlloc > (uint64_t)kS3InvisWiredChunkSize) ? kS3InvisWiredChunkSize : (size_t)remAlloc;
            IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, kIODirectionInOut, (vm_size_t)clen, 4096);
            if (!md || md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                OSSafeReleaseNULL(md);
                releaseS3InvisBackup();
                if (statsOut) statsOut->err = -ENOMEM;
                return false;
            }
            fS3Invis.wiredMds[nc]  = md;
            fS3Invis.chunkLens[nc] = (uint32_t)clen;
            fS3Invis.chunkCount    = nc + 1u;
            fS3Invis.wiredBytes   += (uint64_t)clen;
            remAlloc -= (uint64_t)clen;
            nc++;
        }

        uint32_t ci = 0u;
        uint64_t co = 0ULL;
        uint32_t sliceIdx = 0u;
        for (uint32_t i = 0u; i < nspans; i++) {
            uint64_t voff = spans[i].off;
            uint64_t left = spans[i].size;
            while (left > 0ULL && ci < nc) {
                uint64_t avail = (uint64_t)fS3Invis.chunkLens[ci] - co;
                uint64_t take  = (left < avail) ? left : avail;
                if (take > LS_S3_DMA_MAX_CHUNK) take = LS_S3_DMA_MAX_CHUNK;
                S3ChunkPageCtx pctx = { fS3Invis.wiredMds[ci], co };
                int rc = -ENODEV;
                IOLockLock(gLock);
                if (fSlot >= 0 && fSlot < kMaxDevices) {
                    LsDRMSlot &sl = gSlots[fSlot];
                    if (sl.used && !sl.gone && sl.suspended && sl.hwInited && sl.rdev && !sl.readOnly) {
                        rc = ls_render_s3_dma_chunk(sl.rdev, voff, take,
                                                    1 /* VRAM -> SysMem */,
                                                    (sliceIdx == 0u) ? 1 : 0 /* pre-GL2 flush once */,
                                                    0, s3_chunk_page_pa, &pctx);
                    }
                }
                IOLockUnlock(gLock);
                if (rc != 0) {
                    IOLog("LsDRM: WARNING S3 suspend invis DMA failed at slice=%u voff=0x%llx len=%lluKiB rc=%d — falling back to Phase 2\n",
                          sliceIdx, (unsigned long long)voff, (unsigned long long)(take >> 10), rc);
                    releaseS3InvisBackup();
                    if (statsOut) { statsOut->slices = sliceIdx; statsOut->err = rc; }
                    return false;
                }
                voff += take;
                left -= take;
                co   += take;
                sliceIdx++;
                if (co >= (uint64_t)fS3Invis.chunkLens[ci]) { ci++; co = 0ULL; }
            }
        }

        if (statsOut) {
            statsOut->wiredBytes = fS3Invis.wiredBytes;
            statsOut->slices     = sliceIdx;
        }
        fS3Invis.valid = true;
        return true;
    }

    /* Default memory-saving path (debug.lsdrm_s3_pageable=1 default; -lss3wired / lss3pageable=0 opts out, NVIDIA os-xnu2.cpp:1375-1457):
     * Single transient <=16 MiB wired DMA bounce buffer + lazy 4 MiB IOMallocPageable chunks (auto-fallback IOMallocAligned).
     * Bounce buffer is freed immediately when save completes so S3 sleep holds 0 MiB of wired DMA bounce RAM. */
    if (total > (uint64_t)kS3InvisMaxPageChunks * (uint64_t)kS3InvisPageChunkSize) {
        if (statsOut) statsOut->err = -E2BIG;
        return false;
    }

    S3DmaBounce bounce = {};
    if (!s3_bounce_alloc(&bounce, total, kS3InvisBounceSize)) {
        IOLog("LsDRM: WARNING S3 suspend invis bounce alloc failed (total=%lluMiB) — falling back to Phase 2\n",
              (unsigned long long)(total >> 20));
        if (statsOut) statsOut->err = -ENOMEM;
        return false;
    }
    if (statsOut) statsOut->bounceBytes = (uint32_t)bounce.len;

    uint32_t needChunks = (uint32_t)((total + (uint64_t)kS3InvisPageChunkSize - 1ULL) / (uint64_t)kS3InvisPageChunkSize);
    fS3Invis.spans      = (ls_s3_vram_span *)IOMalloc((size_t)nspans * sizeof(ls_s3_vram_span));
    fS3Invis.pageChunks = (void **)IOMalloc((size_t)needChunks * sizeof(void *));
    fS3Invis.chunkIsPg  = (uint8_t *)IOMalloc((size_t)needChunks * sizeof(uint8_t));
    fS3Invis.chunkLens  = (uint32_t *)IOMalloc((size_t)needChunks * sizeof(uint32_t));
    if (!fS3Invis.spans || !fS3Invis.pageChunks || !fS3Invis.chunkIsPg || !fS3Invis.chunkLens) {
        if (fS3Invis.spans)      { IOFree(fS3Invis.spans,      (size_t)nspans * sizeof(ls_s3_vram_span)); fS3Invis.spans = nullptr; }
        if (fS3Invis.pageChunks) { IOFree(fS3Invis.pageChunks, (size_t)needChunks * sizeof(void *)); fS3Invis.pageChunks = nullptr; }
        if (fS3Invis.chunkIsPg)  { IOFree(fS3Invis.chunkIsPg,  (size_t)needChunks * sizeof(uint8_t)); fS3Invis.chunkIsPg = nullptr; }
        if (fS3Invis.chunkLens)  { IOFree(fS3Invis.chunkLens,  (size_t)needChunks * sizeof(uint32_t)); fS3Invis.chunkLens = nullptr; }
        s3_bounce_free(&bounce);
        if (statsOut) statsOut->err = -ENOMEM;
        return false;
    }
    fS3Invis.pageableMode  = true;
    fS3Invis.spanCap       = nspans;
    fS3Invis.spanCount     = nspans;
    fS3Invis.chunkCap      = needChunks;
    fS3Invis.totalBytes    = total;
    fS3Invis.cfBytes       = cfBytes;
    fS3Invis.invisBytes    = invisBytes;
    fS3Invis.pageableBytes = 0ULL;
    fS3Invis.wiredBytes    = 0ULL;
    memcpy(fS3Invis.spans, spans, (size_t)nspans * sizeof(ls_s3_vram_span));
    bzero(fS3Invis.pageChunks, (size_t)needChunks * sizeof(void *));
    bzero(fS3Invis.chunkIsPg,  (size_t)needChunks * sizeof(uint8_t));
    bzero(fS3Invis.chunkLens,  (size_t)needChunks * sizeof(uint32_t));

    uint32_t ci = 0u;
    uint64_t co = 0ULL;
    uint32_t sliceIdx = 0u;
    for (uint32_t i = 0u; i < nspans; i++) {
        uint64_t voff = spans[i].off;
        uint64_t left = spans[i].size;
        while (left > 0ULL) {
            uint64_t take = (left < (uint64_t)bounce.len) ? left : (uint64_t)bounce.len;
            int rc = -ENODEV;
            IOLockLock(gLock);
            if (fSlot >= 0 && fSlot < kMaxDevices) {
                LsDRMSlot &sl = gSlots[fSlot];
                if (sl.used && !sl.gone && sl.suspended && sl.hwInited && sl.rdev && !sl.readOnly) {
                    rc = ls_render_s3_dma_chunk(sl.rdev, voff, take,
                                                1 /* VRAM -> bounce */,
                                                (sliceIdx == 0u) ? 1 : 0 /* pre-GL2 flush once */,
                                                0, s3_bounce_page_pa, &bounce);
                }
            }
            IOLockUnlock(gLock);
            if (rc != 0) {
                IOLog("LsDRM: WARNING S3 suspend invis DMA (pageable) failed at slice=%u voff=0x%llx len=%lluKiB rc=%d — falling back to Phase 2\n",
                      sliceIdx, (unsigned long long)voff, (unsigned long long)(take >> 10), rc);
                s3_bounce_free(&bounce);
                releaseS3InvisBackup();
                if (statsOut) { statsOut->slices = sliceIdx; statsOut->err = rc; }
                return false;
            }

            /* Strictly outside gLock: lazy-allocate 4 MiB pageable (or wired fallback) chunks and copy from bounce */
            const uint8_t *src = bounce.vaddr;
            uint64_t remCopy = take;
            while (remCopy > 0ULL) {
                if (ci >= needChunks) { rc = -ENOSPC; break; }
                if (!fS3Invis.pageChunks[ci]) {
                    uint64_t bytesBefore = (uint64_t)ci * (uint64_t)kS3InvisPageChunkSize;
                    uint64_t remTotal    = (total > bytesBefore) ? (total - bytesBefore) : 0ULL;
                    size_t   clen        = (remTotal > (uint64_t)kS3InvisPageChunkSize) ? kS3InvisPageChunkSize : (size_t)remTotal;
                    if (clen == 0u) { rc = -ENOSPC; break; }
                    void *c = IOMallocPageable((vm_size_t)clen, PAGE_SIZE);
                    bool isPg = (c != nullptr);
                    if (!c) c = IOMallocAligned((vm_size_t)clen, PAGE_SIZE);
                    if (!c) {
                        IOLog("LsDRM: WARNING S3 suspend invis pageable OOM at chunk %u/%u (pg=%lluMiB wired=%lluMiB) — falling back to Phase 2\n",
                              ci, needChunks,
                              (unsigned long long)(fS3Invis.pageableBytes >> 20),
                              (unsigned long long)(fS3Invis.wiredBytes >> 20));
                        rc = -ENOMEM;
                        break;
                    }
                    fS3Invis.pageChunks[ci] = c;
                    fS3Invis.chunkIsPg[ci]  = isPg ? 1u : 0u;
                    fS3Invis.chunkLens[ci]  = (uint32_t)clen;
                    if (ci + 1u > fS3Invis.chunkCount) fS3Invis.chunkCount = ci + 1u;
                    if (isPg) fS3Invis.pageableBytes += (uint64_t)clen;
                    else      fS3Invis.wiredBytes    += (uint64_t)clen;
                }
                uint64_t avail = (uint64_t)fS3Invis.chunkLens[ci] - co;
                uint64_t n     = (remCopy < avail) ? remCopy : avail;
                memcpy((uint8_t *)fS3Invis.pageChunks[ci] + co, src, (size_t)n);
                src     += n;
                remCopy -= n;
                co      += n;
                if (co >= (uint64_t)fS3Invis.chunkLens[ci]) { ci++; co = 0ULL; }
            }
            if (rc != 0) {
                s3_bounce_free(&bounce);
                releaseS3InvisBackup();
                if (statsOut) { statsOut->slices = sliceIdx; statsOut->err = rc; }
                return false;
            }

            voff += take;
            left -= take;
            sliceIdx++;
        }
    }

    s3_bounce_free(&bounce);
    if (statsOut) {
        statsOut->pageableBytes = fS3Invis.pageableBytes;
        statsOut->wiredBytes    = fS3Invis.wiredBytes;
        statsOut->slices        = sliceIdx;
    }
    fS3Invis.valid = true;
    return true;
}

bool LsDRMDevice::restoreS3InvisBackup(S3InvisStats *statsOut) {
    if (statsOut) *statsOut = {};

    if (!fS3Invis.valid || fS3Invis.totalBytes == 0ULL) {
        releaseS3InvisBackup();
        return true;
    }

    if (statsOut) {
        statsOut->pageableMode  = fS3Invis.pageableMode;
        statsOut->totalBytes    = fS3Invis.totalBytes;
        statsOut->cfBytes       = fS3Invis.cfBytes;
        statsOut->invisBytes    = fS3Invis.invisBytes;
        statsOut->pageableBytes = fS3Invis.pageableBytes;
        statsOut->wiredBytes    = fS3Invis.wiredBytes;
    }

    if (!fS3Invis.pageableMode) {
        /* Default wired-direct path (1.3.45): count exact DMA slices first so final slice emits full GL2 flush + GCE drain */
        uint32_t totalSlices = 0u;
        {
            uint32_t ci = 0u;
            uint64_t co = 0ULL;
            for (uint32_t i = 0u; i < fS3Invis.spanCount; i++) {
                uint64_t left = fS3Invis.spans[i].size;
                while (left > 0ULL && ci < fS3Invis.chunkCount) {
                    uint64_t avail = (uint64_t)fS3Invis.chunkLens[ci] - co;
                    uint64_t take  = (left < avail) ? left : avail;
                    if (take > LS_S3_DMA_MAX_CHUNK) take = LS_S3_DMA_MAX_CHUNK;
                    left -= take;
                    co   += take;
                    totalSlices++;
                    if (co >= (uint64_t)fS3Invis.chunkLens[ci]) { ci++; co = 0ULL; }
                }
            }
        }

        bool ok = true;
        uint32_t ci = 0u;
        uint64_t co = 0ULL;
        uint32_t sliceIdx = 0u;
        for (uint32_t i = 0u; i < fS3Invis.spanCount && ok; i++) {
            uint64_t voff = fS3Invis.spans[i].off;
            uint64_t left = fS3Invis.spans[i].size;
            while (left > 0ULL && ci < fS3Invis.chunkCount) {
                uint64_t avail = (uint64_t)fS3Invis.chunkLens[ci] - co;
                uint64_t take  = (left < avail) ? left : avail;
                if (take > LS_S3_DMA_MAX_CHUNK) take = LS_S3_DMA_MAX_CHUNK;
                int isLast = (sliceIdx + 1u == totalSlices) ? 1 : 0;
                S3ChunkPageCtx pctx = { fS3Invis.wiredMds[ci], co };
                int rc = -ENODEV;
                IOLockLock(gLock);
                if (fSlot >= 0 && fSlot < kMaxDevices) {
                    LsDRMSlot &sl = gSlots[fSlot];
                    if (sl.used && !sl.gone && sl.suspended && sl.hwInited && sl.rdev && !sl.readOnly) {
                        rc = ls_render_s3_dma_chunk(sl.rdev, voff, take,
                                                    0 /* SysMem -> VRAM */,
                                                    0, isLast /* final GL2 flush+drain */,
                                                    s3_chunk_page_pa, &pctx);
                    }
                }
                IOLockUnlock(gLock);
                if (rc != 0) {
                    IOLog("LsDRM: WARNING S3 resume invis DMA failed at slice=%u/%u voff=0x%llx len=%lluKiB rc=%d\n",
                          sliceIdx, totalSlices, (unsigned long long)voff, (unsigned long long)(take >> 10), rc);
                    if (statsOut) statsOut->err = rc;
                    ok = false;
                    break;
                }
                voff += take;
                left -= take;
                co   += take;
                sliceIdx++;
                if (co >= (uint64_t)fS3Invis.chunkLens[ci]) { ci++; co = 0ULL; }
            }
        }

        if (statsOut) statsOut->slices = sliceIdx;
        releaseS3InvisBackup();
        return ok;
    }

    /* Opt-in pageable restore path: transient <=16 MiB wired bounce + streaming-free of each 4 MiB chunk as consumed */
    S3DmaBounce bounce = {};
    if (!s3_bounce_alloc(&bounce, fS3Invis.totalBytes, kS3InvisBounceSize)) {
        IOLog("LsDRM: WARNING S3 resume invis bounce alloc failed (total=%lluMiB)\n",
              (unsigned long long)(fS3Invis.totalBytes >> 20));
        if (statsOut) statsOut->err = -ENOMEM;
        releaseS3InvisBackup();
        return false;
    }
    if (statsOut) statsOut->bounceBytes = (uint32_t)bounce.len;

    uint32_t totalSlices = 0u;
    for (uint32_t i = 0u; i < fS3Invis.spanCount; i++) {
        uint64_t sz = fS3Invis.spans[i].size;
        totalSlices += (uint32_t)((sz + (uint64_t)bounce.len - 1ULL) / (uint64_t)bounce.len);
    }

    bool ok = true;
    uint32_t ci = 0u;
    uint64_t co = 0ULL;
    uint32_t sliceIdx = 0u;
    for (uint32_t i = 0u; i < fS3Invis.spanCount && ok; i++) {
        uint64_t voff = fS3Invis.spans[i].off;
        uint64_t left = fS3Invis.spans[i].size;
        while (left > 0ULL) {
            uint64_t take = (left < (uint64_t)bounce.len) ? left : (uint64_t)bounce.len;
            int isLast = (sliceIdx + 1u == totalSlices) ? 1 : 0;

            /* Strictly outside gLock: read 4 MiB pageable/wired chunks into bounce and immediately free completed chunks */
            uint8_t *dst = bounce.vaddr;
            uint64_t remCopy = take;
            int copyErr = 0;
            while (remCopy > 0ULL) {
                if (ci >= fS3Invis.chunkCount || !fS3Invis.pageChunks || !fS3Invis.pageChunks[ci]) {
                    copyErr = -EFAULT;
                    break;
                }
                uint64_t avail = (uint64_t)fS3Invis.chunkLens[ci] - co;
                uint64_t n     = (remCopy < avail) ? remCopy : avail;
                memcpy(dst, (const uint8_t *)fS3Invis.pageChunks[ci] + co, (size_t)n);
                dst     += n;
                remCopy -= n;
                co      += n;
                if (co >= (uint64_t)fS3Invis.chunkLens[ci]) {
                    if (fS3Invis.chunkIsPg[ci]) {
                        IOFreePageable(fS3Invis.pageChunks[ci], (vm_size_t)fS3Invis.chunkLens[ci]);
                    } else {
                        IOFreeAligned(fS3Invis.pageChunks[ci], (vm_size_t)fS3Invis.chunkLens[ci]);
                    }
                    fS3Invis.pageChunks[ci] = nullptr;
                    ci++;
                    co = 0ULL;
                }
            }
            if (copyErr != 0) {
                IOLog("LsDRM: WARNING S3 resume invis pageable copy failed at slice=%u/%u chunk=%u rc=%d\n",
                      sliceIdx, totalSlices, ci, copyErr);
                if (statsOut) statsOut->err = copyErr;
                ok = false;
                break;
            }

            int rc = -ENODEV;
            IOLockLock(gLock);
            if (fSlot >= 0 && fSlot < kMaxDevices) {
                LsDRMSlot &sl = gSlots[fSlot];
                if (sl.used && !sl.gone && sl.suspended && sl.hwInited && sl.rdev && !sl.readOnly) {
                    rc = ls_render_s3_dma_chunk(sl.rdev, voff, take,
                                                0 /* bounce -> VRAM */,
                                                0, isLast /* final GL2 flush+drain */,
                                                s3_bounce_page_pa, &bounce);
                }
            }
            IOLockUnlock(gLock);
            if (rc != 0) {
                IOLog("LsDRM: WARNING S3 resume invis DMA (pageable) failed at slice=%u/%u voff=0x%llx len=%lluKiB rc=%d\n",
                      sliceIdx, totalSlices, (unsigned long long)voff, (unsigned long long)(take >> 10), rc);
                if (statsOut) statsOut->err = rc;
                ok = false;
                break;
            }
            voff += take;
            left -= take;
            sliceIdx++;
        }
    }

    s3_bounce_free(&bounce);
    if (statsOut) statsOut->slices = sliceIdx;
    releaseS3InvisBackup();
    return ok;
}

static void lsdrm_log_s3_mmio_snapshot(const char *tag, int slot, const uint8_t *mmio) {
    if (!mmio) return;
    uint32_t r04   = k_mmio_r32(mmio + 0x22cc04u);
    uint32_t r08   = k_mmio_r32(mmio + 0x22cc08u);
    uint32_t r28   = k_mmio_r32(mmio + 0x22cc28u);
    uint32_t r2c   = k_mmio_r32(mmio + 0x22cc2cu);
    uint32_t r30   = k_mmio_r32(mmio + 0x22cc30u);
    uint32_t r80   = k_mmio_r32(mmio + 0x22cc80u);
    uint32_t dmc0  = k_mmio_r32(mmio + 0x31801cu);
    uint32_t mhb   = k_mmio_r32(mmio + 0x0101a8u);
    uint32_t mb0   = k_mmio_r32(mmio + 0x22e000u);
    uint32_t mb4   = k_mmio_r32(mmio + 0x22e004u);
    uint32_t fwW[4];
    char fwAsc[17];
    for (int i = 0; i < 4; i++) {
        fwW[i] = k_mmio_r32(mmio + 0x70030u + (uint32_t)i * 4u);
        for (int b = 0; b < 4; b++) {
            unsigned char ch = (unsigned char)((fwW[i] >> (b * 8)) & 0xffu);
            fwAsc[i * 4 + b] = (ch >= 0x20u && ch <= 0x7eu) ? (char)ch : '.';
        }
    }
    fwAsc[16] = '\0';
    IOLog("LsDRM: S3 snap[%s] slot %d: 22cc04=%08x 22cc08=%08x 22cc28=%08x 22cc2c=%08x 22cc30=%08x 22cc80=%08x | dmc0=%08x mhb=%08x mb=%08x/%08x | fw70030=%08x/%08x \"%s\"\n",
          tag, slot, r04, r08, r28, r2c, r30, r80, dmc0, mhb, mb0, mb4, fwW[0], fwW[1], fwAsc);
}

IOReturn LsDRMDevice::setPowerState(unsigned long ordinal, IOService *whatDevice) {
    (void)whatDevice;
    if (fSlot < 0 || fSlot >= kMaxDevices || !gLock || !gMailboxLock || !gVpuDecLock || !gVpuEncLock) return kIOPMAckImplied;

    if (ordinal == 0) {
        /* S3 Suspend (D0 -> D3): quiesce Ring0 + Ring1(GCE) + VPU, disarm HW MSI/DPE IRQ, disable OS MSI sources,
         * Phase 3 Ring1 GCE DMA save of CF/CL (80 MiB) + active Invisible VRAM FIRST (lisuan_drv.c:962),
         * then Phase 2 CPU save of PT Arena (including blit_vm's L2 pages!) + BAR0 BO pool LAST (lisuan_drv.c:965),
         * then save PCI/ReBAR/RP config (NVRM.cpp:2455). */
        bool didSuspend = false;
        uint32_t suspNum = 0u;
        IOMemoryMap *bar0SnapMap = nullptr;
        ls_s3_vram_span *invisSpans = gS3InvisEnabled
                                    ? (ls_s3_vram_span *)IOMalloc((size_t)kS3InvisMaxSpans * sizeof(ls_s3_vram_span))
                                    : nullptr;
        ls_s3_vram_span *bar0Spans  = (ls_s3_vram_span *)IOMalloc((size_t)kS3Bar0MaxSpans * sizeof(ls_s3_vram_span));
        uint32_t nInvisSpans = 0u, nBar0Spans = 0u;
        uint64_t cfBytes = 0ULL, invisBytes = 0ULL;
        uint64_t ptBytes = 0ULL, visBytes = 0ULL;
        IOLockLock(gMailboxLock);
        IOLockLock(gVpuDecLock);
        IOLockLock(gVpuEncLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[fSlot];
        if (sl.used && !sl.gone && !sl.suspended) {
            sl.suspended = true;
            if (fDpeSinkPresent != 0) {
                fDpeS3Hold = 1; /* Hold Vec1 DPE IRQ masked until LsGopFB completes display_device_hw_init() */
            }
            if (fS3WaitLock) {
                IOLockLock(fS3WaitLock);
                fS3HwState = 0;
                IOLockUnlock(fS3WaitLock);
            }
            if (sl.hwInited && sl.rdev) {
                ls_render_drain_idle(sl.rdev, 200u); /* drains both Ring0 GFX and Ring1 GCE */
                if (invisSpans && !sl.readOnly) {
                    nInvisSpans = ls_render_get_s3_invis_spans(sl.rdev, invisSpans, kS3InvisMaxSpans, &cfBytes, &invisBytes);
                }
            }
            uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen)
                          ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
            disarmHwMsiIrqLocked(mmio, sl.rdev);
            fS3SuspendCount++;
            suspNum    = fS3SuspendCount;
            didSuspend = true;
        }
        IOLockUnlock(gLock);
        IOLockUnlock(gVpuEncLock);
        IOLockUnlock(gVpuDecLock);
        IOLockUnlock(gMailboxLock);
        if (didSuspend) {
            pauseAutoBoostTimer();
            gBoostHwActive = 0;
            lsdrm_wake_fence_waiters();
            /* Disable OS interrupt sources outside gLock (prevents fWorkLoop lock inversion, NVRM.cpp:2338) */
            if (fMiscIntSrc) fMiscIntSrc->disable();
            if (fIntSrc)     fIntSrc->disable();

            /* Phase 3 FIRST: Ring1 GCE DMA save of CF/CL (80 MiB) + active Invisible VRAM -> Host RAM */
            uint64_t i0Abs = 0ULL, i1Abs = 0ULL, iDurNs = 0ULL;
            S3InvisStats invisSaveSt = {};
            bool usePageable = (gS3PageableEnabled != 0);
            bool invisSaved = false;
            clock_get_uptime(&i0Abs);
            if (gS3InvisEnabled && invisSpans && nInvisSpans > 0u) {
                invisSaved = saveS3InvisBackup(invisSpans, nInvisSpans, cfBytes, invisBytes, usePageable, &invisSaveSt);
            } else {
                releaseS3InvisBackup();
                invisSaveSt.pageableMode = usePageable;
                invisSaved = true;
            }
            clock_get_uptime(&i1Abs);
            absolutetime_to_nanoseconds(i1Abs - i0Abs, &iDurNs);

            /* Phase 2 LAST: query BAR0 spans AFTER Phase 3 DMA so pt_arena_cur includes blit_vm's L2 pages! */
            IOLockLock(gLock);
            {
                LsDRMSlot &sl2 = gSlots[fSlot];
                if (sl2.used && !sl2.gone && sl2.hwInited && sl2.rdev && bar0Spans && sl2.bar0Map && !sl2.readOnly) {
                    nBar0Spans  = ls_render_get_s3_bar0_spans(sl2.rdev, bar0Spans, kS3Bar0MaxSpans, &ptBytes, &visBytes);
                    bar0SnapMap = sl2.bar0Map;
                    bar0SnapMap->retain();
                }
            }
            IOLockUnlock(gLock);

            uint64_t b0Abs = 0ULL, b1Abs = 0ULL, bDurNs = 0ULL;
            clock_get_uptime(&b0Abs);
            bool bar0Saved = saveS3Bar0Backup(bar0SnapMap, bar0Spans, nBar0Spans, ptBytes, visBytes);
            clock_get_uptime(&b1Abs);
            absolutetime_to_nanoseconds(b1Abs - b0Abs, &bDurNs);

            /* Save PCI command/BAR/PMCSR + ReBAR ExtCap 0x15 + upstream Root Port windows (NVRM.cpp:2455-2481) */
            fS3PciSave = {};
            if (fPci) {
                IOByteCount pmOff = 0, pcieOff = 0;
                if (fPci->extendedFindPCICapability(kIOPCIPowerManagementCapability, &pmOff) != 0)
                    fS3PciSave.pmCapOff = (uint32_t)pmOff;
                if (fPci->extendedFindPCICapability(kIOPCIPCIExpressCapability, &pcieOff) != 0)
                    fS3PciSave.pcieCapOff = (uint32_t)pcieOff;
                fS3PciSave.cmd   = fPci->configRead16(kIOPCIConfigCommand);
                fS3PciSave.pmcsr = fS3PciSave.pmCapOff ? fPci->configRead16(fS3PciSave.pmCapOff + 4u) : 0u;
                for (int i = 0; i < 6; i++) {
                    fS3PciSave.bar[i] = fPci->configRead32(0x10u + (uint32_t)i * 4u);
                }
                for (uint32_t off = 0x100u, n = 0u; off >= 0x100u && off < 0x1000u && n < 64u; n++) {
                    uint32_t h = fPci->extendedConfigRead32(off);
                    if (h == 0u || h == 0xffffffffu) break;
                    if ((h & 0xffffu) == 0x15u) { /* Resizable BAR Extended Capability (PCIe 7.8.6) */
                        uint32_t nbars = (fPci->extendedConfigRead32(off + 8u) >> 5) & 7u;
                        if (nbars > 6u) nbars = 6u;
                        for (uint32_t i = 0u; i < nbars; i++) {
                            fS3PciSave.rbOff[i] = off + 8u + i * 8u;
                            fS3PciSave.rbCtl[i] = fPci->extendedConfigRead32(fS3PciSave.rbOff[i]);
                        }
                        fS3PciSave.rbCount = nbars;
                        break;
                    }
                    off = (h >> 20) & 0xfffu;
                }
                IOService *pp = fPci->getProvider();
                IOPCIDevice *rp = pp ? OSDynamicCast(IOPCIDevice, pp->getProvider()) : nullptr;
                if (rp) {
                    fS3PciSave.rpCmd = rp->configRead16(kIOPCIConfigCommand);
                    for (int i = 0; i < 6; i++) {
                        fS3PciSave.rpWin[i] = rp->configRead32(0x18u + (uint32_t)i * 4u);
                    }
                    fS3PciSave.rpValid = true;
                }
                fS3PciSave.valid = true;
            }
            IOLog("LsDRM: S3 suspend #%u: slot %d drained, invis save ok=%d (en=%d mode=%s cf=%lluMiB invis=%lluMiB pg=%lluMiB wired=%lluMiB bounce=%uMiB spans=%u slices=%u rc=%d in %llu ms), BAR0 save ok=%d (pt=%lluKiB vis=%lluKiB spans=%u in %llu ms) pci[cmd=%04x pm@%x=%04x bar0=%08x/%08x bar2=%08x/%08x rebar=%u(%x:%08x,%x:%08x) rp=%d(%08x)]\n",
                  suspNum, fSlot, invisSaved ? 1 : 0, gS3InvisEnabled,
                  invisSaveSt.pageableMode ? "pageable" : "wired",
                  (unsigned long long)(cfBytes >> 20), (unsigned long long)(invisBytes >> 20),
                  (unsigned long long)(invisSaveSt.pageableBytes >> 20),
                  (unsigned long long)(invisSaveSt.wiredBytes >> 20),
                  (unsigned)(invisSaveSt.bounceBytes >> 20),
                  nInvisSpans, invisSaveSt.slices, invisSaveSt.err, (unsigned long long)(iDurNs / 1000000ULL),
                  bar0Saved ? 1 : 0,
                  (unsigned long long)(ptBytes >> 10), (unsigned long long)(visBytes >> 10),
                  nBar0Spans, (unsigned long long)(bDurNs / 1000000ULL),
                  fS3PciSave.cmd, fS3PciSave.pmCapOff, fS3PciSave.pmcsr,
                  fS3PciSave.bar[1], fS3PciSave.bar[0], fS3PciSave.bar[3], fS3PciSave.bar[2],
                  fS3PciSave.rbCount,
                  fS3PciSave.rbCount > 0 ? fS3PciSave.rbOff[0] : 0u,
                  fS3PciSave.rbCount > 0 ? fS3PciSave.rbCtl[0] : 0u,
                  fS3PciSave.rbCount > 1 ? fS3PciSave.rbOff[1] : 0u,
                  fS3PciSave.rbCount > 1 ? fS3PciSave.rbCtl[1] : 0u,
                  fS3PciSave.rpValid ? 1 : 0,
                  fS3PciSave.rpValid ? fS3PciSave.rpWin[3] : 0u);
        }
        OSSafeReleaseNULL(bar0SnapMap);
        if (invisSpans) IOFree(invisSpans, (size_t)kS3InvisMaxSpans * sizeof(ls_s3_vram_span));
        if (bar0Spans)  IOFree(bar0Spans,  (size_t)kS3Bar0MaxSpans  * sizeof(ls_s3_vram_span));
    } else {
        /* S3 Resume (D3 -> D0): verify PCI VID == 0x4c54, quiet sibling HDAU@0,1 during RP/ReBAR/BAR restore (NVRM.cpp:652,2497),
         * force PMCSR -> D0 (lisuan_drv.c:1075), wait DMC 0xdeadbeef up to 3000 ms, CPU-restore PT Arena + BAR0 BO pool
         * BEFORE ls_render_recover_gpu & BEFORE sl.suspended=false (prevents 0xffffffff PTE wild PCIe DMA!), then VPU/MSI/FB barrier. */
        bool needResume = false;
        IOLockLock(gLock);
        {
            LsDRMSlot &sl = gSlots[fSlot];
            needResume = (sl.used && !sl.gone && sl.suspended);
        }
        IOLockUnlock(gLock);
        if (!needResume) return kIOPMAckImplied;

        uint64_t t0Abs = 0ULL;
        clock_get_uptime(&t0Abs);

        /* Phase A: verify card is alive on PCIe, ensure D0 + RP windows + ReBAR ExtCap 0x15 + saved BARs */
        uint16_t vid = fPci ? fPci->configRead16(kIOPCIConfigVendorID) : 0u;
        uint16_t cmd = fPci ? fPci->configRead16(kIOPCIConfigCommand) : 0u;
        if (vid != 0x4c54u) {
            IOLog("LsDRM: ERROR S3 resume: slot %d PCI VID=0x%04x cmd=0x%04x (GPU not answering on bus) — aborting HW restore\n",
                  fSlot, vid, cmd);
            releaseS3Bar0Backup();
            releaseS3InvisBackup();
            if (fS3WaitLock) {
                IOLockLock(fS3WaitLock);
                fS3HwState = -1;
                IOLockWakeup(fS3WaitLock, &fS3WaitChan, false);
                IOLockUnlock(fS3WaitLock);
            }
            return kIOPMAckImplied;
        }

        if (fPci) {
            uint32_t pmOff   = fS3PciSave.pmCapOff;
            uint32_t pcieOff = fS3PciSave.pcieCapOff;
            if (!pmOff) {
                IOByteCount off = 0;
                if (fPci->extendedFindPCICapability(kIOPCIPowerManagementCapability, &off) != 0) pmOff = (uint32_t)off;
            }
            if (!pcieOff) {
                IOByteCount off = 0;
                if (fPci->extendedFindPCICapability(kIOPCIPCIExpressCapability, &off) != 0) pcieOff = (uint32_t)off;
            }
            uint16_t pmcsr  = pmOff   ? fPci->configRead16(pmOff + 4u)     : 0u;
            uint16_t lnksta = pcieOff ? fPci->configRead16(pcieOff + 0x12u) : 0u;

            IOService *pp = fPci->getProvider();
            IOPCIDevice *rp = (fS3PciSave.valid && fS3PciSave.rpValid && pp)
                            ? OSDynamicCast(IOPCIDevice, pp->getProvider()) : nullptr;
            bool winDiff = false;
            if (rp) {
                for (int i = 0; i < 6; i++) {
                    uint32_t mask = (i == 1) ? 0x0000ffffu : 0xffffffffu; /* upper 16b of 0x1c is Secondary Status W1C */
                    uint32_t cur = rp->configRead32(0x18u + (uint32_t)i * 4u);
                    if (((cur ^ fS3PciSave.rpWin[i]) & mask) != 0u) winDiff = true;
                }
            }

            uint32_t curBar[6] = {};
            uint32_t curRb[6]  = {};
            bool barDiff = false;
            bool rbDiff  = false;
            for (int i = 0; i < 6; i++) {
                curBar[i] = fPci->configRead32(0x10u + (uint32_t)i * 4u);
                if (fS3PciSave.valid && curBar[i] != fS3PciSave.bar[i]) barDiff = true;
            }
            for (uint32_t i = 0u; i < fS3PciSave.rbCount && i < 6u; i++) {
                curRb[i] = fPci->extendedConfigRead32(fS3PciSave.rbOff[i]);
                if (((curRb[i] ^ fS3PciSave.rbCtl[i]) & 0x3f00u) != 0u) rbDiff = true;
            }
            IOLog("LsDRM: S3 resume pci: slot %d vid=%04x cmd=%04x pm@%x=%04x lnksta=%04x bar0=%08x/%08x bar2=%08x/%08x rebar=%u(%08x->%08x) winDiff=%d rbDiff=%d barDiff=%d\n",
                  fSlot, vid, cmd, pmOff, pmcsr, lnksta, curBar[1], curBar[0], curBar[3], curBar[2],
                  fS3PciSave.rbCount,
                  fS3PciSave.rbCount > 0 ? curRb[0] : 0u,
                  fS3PciSave.rbCount > 0 ? fS3PciSave.rbCtl[0] : 0u,
                  winDiff ? 1 : 0, rbDiff ? 1 : 0, barDiff ? 1 : 0);

            /* Step A1: explicit PMCSR -> D0 if IOPCIFamily left device in D1/D2/D3hot (lisuan_drv.c:1075) */
            if (pmOff && (pmcsr & 0x3u) != 0u) {
                uint16_t d0 = (uint16_t)(pmcsr & ~0x3u);
                fPci->configWrite16(pmOff + 4u, d0);
                IOSleep(10);
                uint16_t pmAfter = fPci->configRead16(pmOff + 4u);
                IOLog("LsDRM: S3 resume: forced PCI PMCSR D%u->D0 (0x%04x -> 0x%04x)\n",
                      (unsigned)(pmcsr & 0x3u), pmcsr, pmAfter);
            }

            /* Step A2: PCIe 7.8.6 & NVRM.cpp:652-682,2499-2542 — quiet sibling HDAU + GFX0 Mem decode OFF before RP/ReBAR/BAR writes */
            if (fS3PciSave.valid && (winDiff || rbDiff || barDiff)) {
                IOPCIDevice *sibs[4] = {};
                uint16_t sibCmds[4]  = {};
                uint32_t sibN = lsdrm_quiet_pci_siblings(fPci, sibs, sibCmds);

                uint16_t curCmd = fPci->configRead16(kIOPCIConfigCommand);
                fPci->configWrite16(kIOPCIConfigCommand, (uint16_t)(curCmd & ~0x2u));

                if (rp && winDiff) {
                    rp->configWrite32(0x18u, fS3PciSave.rpWin[0]);
                    rp->configWrite16(0x1cu, (uint16_t)fS3PciSave.rpWin[1]);
                    rp->configWrite32(0x20u, fS3PciSave.rpWin[2]);
                    rp->configWrite32(0x24u, 0x0000fff0u);
                    rp->configWrite32(0x28u, fS3PciSave.rpWin[4]);
                    rp->configWrite32(0x2cu, fS3PciSave.rpWin[5]);
                    rp->configWrite32(0x24u, fS3PciSave.rpWin[3]);
                    IOLog("LsDRM: S3 resume: restored Root Port %s windows (mem=%08x pref=%08x)\n",
                          rp->getName(), fS3PciSave.rpWin[2], fS3PciSave.rpWin[3]);
                }
                if (rp) {
                    uint16_t rc = rp->configRead16(kIOPCIConfigCommand);
                    if ((rc & 0x6u) != (fS3PciSave.rpCmd & 0x6u)) {
                        rp->configWrite16(kIOPCIConfigCommand, (uint16_t)(rc | (fS3PciSave.rpCmd & 0x6u)));
                    }
                }
                if (rbDiff || barDiff) {
                    for (uint32_t i = 0u; i < fS3PciSave.rbCount && i < 6u; i++) {
                        fPci->extendedConfigWrite32(fS3PciSave.rbOff[i], fS3PciSave.rbCtl[i]);
                    }
                    for (int i = 0; i < 6; i++) {
                        fPci->configWrite32(0x10u + (uint32_t)i * 4u, fS3PciSave.bar[i]);
                    }
                }

                fPci->setMemoryEnable(true);
                fPci->setBusMasterEnable(true);
                lsdrm_restore_pci_siblings(sibs, sibCmds, sibN);

                /* Read back & verify ReBAR + BAR0..5 truly latched (serializes config writes before MMIO!) */
                bool verifyOk = true;
                uint32_t rbVer0 = 0u;
                for (uint32_t i = 0u; i < fS3PciSave.rbCount && i < 6u; i++) {
                    uint32_t v = fPci->extendedConfigRead32(fS3PciSave.rbOff[i]);
                    if (i == 0u) rbVer0 = v;
                    if (((v ^ fS3PciSave.rbCtl[i]) & 0x3f00u) != 0u) verifyOk = false;
                }
                uint32_t vBar[6] = {};
                for (int i = 0; i < 6; i++) {
                    vBar[i] = fPci->configRead32(0x10u + (uint32_t)i * 4u);
                    if (vBar[i] != fS3PciSave.bar[i]) verifyOk = false;
                }
                IOLog("LsDRM: S3 resume: ReBAR+BAR0..5 restore verify ok=%d sibs=%u rb0=%08x bar0=%08x/%08x bar2=%08x/%08x cmd=%04x\n",
                      verifyOk ? 1 : 0, sibN, rbVer0, vBar[1], vBar[0], vBar[3], vBar[2],
                      fPci->configRead16(kIOPCIConfigCommand));
            } else {
                fPci->setMemoryEnable(true);
                fPci->setBusMasterEnable(true);
            }
        }

        uint32_t dmcMs = 0u;
        uint32_t lastDmc = 0u;
        uint32_t fbCfg = 0u;
        bool dmcReady = false;
        bool dmcFallback = false;
        IOMemoryMap *bar0RestMap = nullptr;
        IOLockLock(gLock);
        const uint8_t *dmcMmio = (gSlots[fSlot].used && !gSlots[fSlot].gone &&
                                  gSlots[fSlot].bar2Map && gSlots[fSlot].bar2Map->getLength() >= kMinMmioLen)
                               ? (const uint8_t *)gSlots[fSlot].bar2Map->getVirtualAddress() : nullptr;
        if (gSlots[fSlot].used && !gSlots[fSlot].gone && gSlots[fSlot].bar0Map) {
            bar0RestMap = gSlots[fSlot].bar0Map;
            bar0RestMap->retain();
        }
        IOLockUnlock(gLock);
        if (dmcMmio) {
            lsdrm_log_s3_mmio_snapshot("pre-poll", fSlot, dmcMmio);
            for (dmcMs = 0u; dmcMs < 3000u; dmcMs++) {
                lastDmc = k_mmio_r32(dmcMmio + 0x22cc28u);
                if (lastDmc == 0xdeadbeefu) { dmcReady = true; break; }
                IOSleep(1);
            }
            fbCfg = k_mmio_r32(dmcMmio + 0x22cc2cu);
            if (!dmcReady) {
                lsdrm_log_s3_mmio_snapshot("post-3000ms", fSlot, dmcMmio);
                if (fbCfg == 0x12121212u || fbCfg == 0x24242424u) {
                    IOLog("LsDRM: WARNING S3 resume: slot %d DMC 0x22cc28=0x%08x timeout after %u ms, but 0x22cc2c=0x%08x valid — proceeding with HW restore\n",
                          fSlot, lastDmc, dmcMs, fbCfg);
                    dmcReady = true;
                    dmcFallback = true;
                }
            }
        }
        if (!dmcReady) {
            IOLog("LsDRM: ERROR S3 resume: slot %d vid=0x%04x DMC 0x22cc28=0x%08x fbCfg=0x%08x timeout after %u ms — aborting HW restore\n",
                  fSlot, vid, lastDmc, fbCfg, dmcMs);
            OSSafeReleaseNULL(bar0RestMap);
            releaseS3Bar0Backup();
            releaseS3InvisBackup();
            if (fS3WaitLock) {
                IOLockLock(fS3WaitLock);
                fS3HwState = -1;
                IOLockWakeup(fS3WaitLock, &fS3WaitChan, false);
                IOLockUnlock(fS3WaitLock);
            }
            return kIOPMAckImplied;
        }

        /* Phase A4: CPU-restore PT Arena [128..160 MiB) + BAR0 visible BO pool [160..256 MiB) STRICTLY BEFORE
         * ls_render_recover_gpu() and BEFORE sl.suspended=false (lisuan_drv.c:985,1132; LSGKMD.sys:0x140017b91).
         * Without this, wiped 0xffffffff PTEs have valid=1 + fb_pcie=1 -> wild host PCIe DMA! */
        uint64_t restBytes = fS3Bar0.totalBytes;
        uint64_t restPtB   = fS3Bar0.ptBytes;
        uint64_t restVisB  = fS3Bar0.visBytes;
        uint64_t r0Abs = 0ULL, r1Abs = 0ULL, rDurNs = 0ULL;
        clock_get_uptime(&r0Abs);
        bool bar0RestOk = restoreS3Bar0Backup(bar0RestMap);
        clock_get_uptime(&r1Abs);
        absolutetime_to_nanoseconds(r1Abs - r0Abs, &rDurNs);
        OSSafeReleaseNULL(bar0RestMap);
        if (!bar0RestOk) {
            IOLog("LsDRM: ERROR S3 resume: slot %d PT+BAR0 restore FAILED — refusing to run against wiped 0xffffffff PTEs\n", fSlot);
            releaseS3InvisBackup();
            if (fS3WaitLock) {
                IOLockLock(fS3WaitLock);
                fS3HwState = -1;
                IOLockWakeup(fS3WaitLock, &fS3WaitChan, false);
                IOLockUnlock(fS3WaitLock);
            }
            return kIOPMAckImplied;
        }
        IOLog("LsDRM: S3 resume: restored PT+BAR0 (%llu KiB: pt=%lluKiB vis=%lluKiB in %llu ms)\n",
              (unsigned long long)(restBytes >> 10), (unsigned long long)(restPtB >> 10),
              (unsigned long long)(restVisB >> 10), (unsigned long long)(rDurNs / 1000000ULL));

        /* Phase B: re-enable OS MSI event sources outside gLock BEFORE armHwMsiIrqLocked reads PCI MSI cap (NVRM.cpp:2354).
         * fIrqArmed/fMiscIrqArmed are still 0 so filters safely ignore any early edge. */
        if (fIntSrc)     fIntSrc->enable();
        if (fMiscIntSrc) fMiscIntSrc->enable();

        /* Phase C1: reinit MHB + CF mapping + PCIe + MMU + Ring0 + Ring1 while sl.suspended is still true
         * (matches Linux lisuan_drv.c:1132-1142: CPU PT restore -> GPU/Ring reinit -> Ring1 GCE resident_all!) */
        bool gpuReadyForInvis = false;
        IOLockLock(gLock);
        {
            LsDRMSlot &sl1 = gSlots[fSlot];
            if (sl1.used && !sl1.gone && sl1.suspended && sl1.hwInited && sl1.rdev && !sl1.readOnly) {
                ls_render_recover_gpu(sl1.rdev, 0 /* S3 resume: full MHB+CF+PCIe+MMU+Ring0+Ring1 reinit */);
                gpuReadyForInvis = true;
            }
        }
        IOLockUnlock(gLock);

        /* Phase C2: Ring1 GCE DMA restore of CF/CL (80 MiB) FIRST, then active Invisible VRAM spans -> GDDR6,
         * then immediately release temporary host RAM chunks before waking WindowServer / displays! */
        S3InvisStats invisRestSt = {};
        bool invisRestOk = true;
        uint64_t ir0Abs = 0ULL, ir1Abs = 0ULL, irDurNs = 0ULL;
        clock_get_uptime(&ir0Abs);
        if (gpuReadyForInvis) {
            invisRestOk = restoreS3InvisBackup(&invisRestSt);
        } else {
            releaseS3InvisBackup();
        }
        clock_get_uptime(&ir1Abs);
        absolutetime_to_nanoseconds(ir1Abs - ir0Abs, &irDurNs);
        if (invisRestSt.totalBytes > 0ULL || !invisRestOk) {
            IOLog("LsDRM: S3 resume: restored invis ok=%d (mode=%s %llu MiB: cf=%lluMiB invis=%lluMiB pg=%lluMiB wired=%lluMiB bounce=%uMiB slices=%u rc=%d in %llu ms)\n",
                  invisRestOk ? 1 : 0, invisRestSt.pageableMode ? "pageable" : "wired",
                  (unsigned long long)(invisRestSt.totalBytes >> 20),
                  (unsigned long long)(invisRestSt.cfBytes >> 20),
                  (unsigned long long)(invisRestSt.invisBytes >> 20),
                  (unsigned long long)(invisRestSt.pageableBytes >> 20),
                  (unsigned long long)(invisRestSt.wiredBytes >> 20),
                  (unsigned)(invisRestSt.bounceBytes >> 20),
                  invisRestSt.slices, invisRestSt.err, (unsigned long long)(irDurNs / 1000000ULL));
        }

        /* Phase C3: VPU/MSI HW restore, un-suspend slot, wake LsGopFB barrier */
        IOLockLock(gMailboxLock);
        IOLockLock(gVpuDecLock);
        IOLockLock(gVpuEncLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[fSlot];
        uint8_t *boostMmio = nullptr;
        bool msiArmed = false;
        uint32_t wakeGen = 0u;
        if (sl.used && !sl.gone && sl.suspended) {
            if (sl.hwInited && sl.rdev && !sl.readOnly) {
                if (sl.vpu) ls_vpu_reinit_hw(sl.vpu);
                if (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                    msiArmed = armHwMsiIrqLocked((uint8_t *)sl.bar2Map->getVirtualAddress(), sl.rdev);
                }
            }
            sl.suspended = false;
            if (gBoostLockEnabled && !gBoostBootOff && sl.boostCap && !sl.readOnly &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                boostMmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
            }
            gWakeCount++;
            wakeGen = gWakeCount;
            if (fS3WaitLock) {
                IOLockLock(fS3WaitLock);
                fS3WakeGen = wakeGen;
                fS3HwState = 1;
                IOLockWakeup(fS3WaitLock, &fS3WaitChan, false);
                IOLockUnlock(fS3WaitLock);
            }
        }
        IOLockUnlock(gLock);
        IOLockUnlock(gVpuEncLock);
        IOLockUnlock(gVpuDecLock);
        if (boostMmio) {
            ls_gf_set_boost_lock(boostMmio, 1u);
            IOSleep(10);
            gBoostHwActive = 1;
        } else {
            gBoostHwActive = 0;
        }
        gFanMode = 0; /* MCU resets to stock aggressive auto curve after S3 wake */
        IOLockUnlock(gMailboxLock);
        syncAutoBoostTimer();

        uint64_t t1Abs = 0ULL, durNs = 0ULL;
        clock_get_uptime(&t1Abs);
        absolutetime_to_nanoseconds(t1Abs - t0Abs, &durNs);
        IOLog("LsDRM: S3 resume #%u: slot %d vid=0x%04x dmc=%s(%u ms, fb=%08x) invisOk=%d total=%llu ms msi=%d dpe_hold=%d boost=%d\n",
              wakeGen, fSlot, vid, dmcFallback ? "fbcfg-fallback" : "ready", dmcMs, fbCfg,
              invisRestOk ? 1 : 0, (unsigned long long)(durNs / 1000000ULL),
              msiArmed ? 1 : 0, (int)fDpeS3Hold, boostMmio ? 1 : 0);
    }
    return kIOPMAckImplied;
}

void LsDRMDevice::stop(IOService *provider) {
    PMstop();
    releaseS3Bar0Backup();
    releaseS3InvisBackup();
    IOMemoryMap *bar2ToFree = nullptr;
    ls_vpu_state *vpuFree = nullptr;
    if (fSlot >= 0) {
        if (gMailboxLock) IOLockLock(gMailboxLock);
        if (gVpuDecLock)  IOLockLock(gVpuDecLock);
        if (gVpuEncLock)  IOLockLock(gVpuEncLock);
        IOLockLock(gLock);
        LsDRMSlot &sl = gSlots[fSlot];
        uint8_t *mmio = (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen)
                      ? (uint8_t *)sl.bar2Map->getVirtualAddress() : nullptr;
        disarmHwMsiIrqLocked(mmio, sl.rdev);
        void *card = sl.cardNode, *render = sl.renderNode;
        UserBoMap *uFree = sl.umaps;
        int *boFree      = sl.umapBoBuckets;
        int *adFree      = sl.umapAddrBuckets;
        IOService *accelFree = sl.accelSvc;
        vpuFree          = sl.vpu;
        sl.vpu           = nullptr;
        sl.cardNode = sl.renderNode = nullptr;
        sl.umaps           = nullptr;
        sl.umapBoBuckets   = nullptr;
        sl.umapAddrBuckets = nullptr;
        sl.accelSvc = nullptr;
        sl.dev      = nullptr;
        sl.boostCap = false;
        sl.gone = true;
        {
            int anyCap = 0;
            for (int i = 0; i < kMaxDevices; i++) {
                if (gSlots[i].used && !gSlots[i].gone && !gSlots[i].readOnly && gSlots[i].boostCap) {
                    anyCap = 1;
                    break;
                }
            }
            gBoostCap = anyCap;
        }
        if (sl.rdev) { ls_render_destroy(sl.rdev); sl.rdev = nullptr; }
        OSSafeReleaseNULL(sl.bar0Map);
        /* Defer bar2Map release until AFTER fIntSrc is disabled & removed from fWorkLoop */
        bar2ToFree = sl.bar2Map;
        sl.bar2Map = nullptr;
        IOLockUnlock(gLock);
        if (gVpuEncLock)  IOLockUnlock(gVpuEncLock);
        if (gVpuDecLock)  IOLockUnlock(gVpuDecLock);
        if (gMailboxLock) IOLockUnlock(gMailboxLock);
        if (fBoostTimer) {
            fBoostTimer->cancelTimeout();
            fBoostTimer->disable();
            if (fBoostWorkLoop) fBoostWorkLoop->removeEventSource(fBoostTimer);
            OSSafeReleaseNULL(fBoostTimer);
        }
        OSSafeReleaseNULL(fBoostWorkLoop);
        if (vpuFree) IOFree(vpuFree, sizeof(ls_vpu_state));
        lsdrm_wake_fence_waiters();
        if (fMiscIntSrc) {
            fMiscIntSrc->disable();
            if (fWorkLoop) fWorkLoop->removeEventSource(fMiscIntSrc);
            OSSafeReleaseNULL(fMiscIntSrc);
        }
        if (fIntSrc) {
            fIntSrc->disable();
            if (fWorkLoop) fWorkLoop->removeEventSource(fIntSrc);
            OSSafeReleaseNULL(fIntSrc);
        }
        fMsiVecNum = 0;
        gMsiVecNum = 0;
        OSSafeReleaseNULL(fWorkLoop);
        if (fS3WaitLock) {
            IOLockLock(fS3WaitLock);
            fS3HwState = -1;
            IOLockWakeup(fS3WaitLock, &fS3WaitChan, false);
            IOLockUnlock(fS3WaitLock);
            IOLockFree(fS3WaitLock);
            fS3WaitLock = nullptr;
        }
        if (fDpeSinkLock) {
            IOService *oldSink = nullptr;
            IOService *oldAud  = nullptr;
            IOLockLock(fDpeSinkLock);
            oldSink          = fDpeSink;
            fDpeSink         = nullptr;
            oldAud           = fAudioSink;
            fAudioSink       = nullptr;
            fDpeSinkPresent  = 0;
            gIrqDpeSinkBound = 0;
            IOLockUnlock(fDpeSinkLock);
            if (oldSink) oldSink->release();
            if (oldAud)  oldAud->release();
            IOLockFree(fDpeSinkLock);
            fDpeSinkLock = nullptr;
        }
        fMmioBase = nullptr;
        OSSafeReleaseNULL(bar2ToFree);
        if (accelFree) accelFree->release();
        if (adFree) IOFree(adFree, kUmapBucketsBytes);
        if (boFree) IOFree(boFree, kUmapBucketsBytes);
        if (uFree) {
            for (int i = 0; i < kMaxUserMaps; i++) {
                if (uFree[i].used && uFree[i].map) uFree[i].map->release();
            }
            IOFree(uFree, kUserMapsBytes);
        }
        if (card) devfs_remove(card);
        if (render) devfs_remove(render);
        LSDRM_LOG("slot %d detached", fSlot);
        fSlot = -1;
    }
    IOService::stop(provider);
}

static int lsdrm_sysctl_stat SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1;
    uint32_t val = 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (!gSlots[i].used || gSlots[i].gone) continue;
            if (arg2 == 7) {
                val = (uint32_t)gSlots[i].umapCount;
            } else if (gSlots[i].rdev) {
                val = ls_render_read_stat(gSlots[i].rdev, arg2);
            }
            break;
        }
        IOLockUnlock(gLock);
    }
    return sysctl_handle_int(oidp, &val, 0, req);
}

/* MCU Mailbox + BAR2 SRAM + VRAM/Pool telemetry snapshot (gf_debugfs.c:638-751, misc.dis:0x7c0..0xed0) */
static int lsdrm_sysctl_sensors SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    ls_drm_sensors_v1 s;
    bzero(&s, sizeof(s));
    s.version = LS_DRM_SENSORS_ABI_VERSION;

    if (gMailboxLock && gLock) {
        /* Hold gMailboxLock across BAR2 MMIO mailbox queries; hold gLock only briefly for slot snapshot */
        IOLockLock(gMailboxLock);
        uint8_t *mmio = nullptr;
        uint64_t bar2Len = 0ULL;
        bool allowMailbox = false;
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (!sl.used || sl.gone) continue;
            s.vram_total_bytes  = sl.totalVram;
            s.vram_visual_bytes = sl.visualVram;
            s.vendor_id         = sl.cardInfo.vendor_id;
            s.device_id         = sl.cardInfo.device_id;
            s.gpc_slc_mask      = sl.cardInfo.gpc_slc_mask;
            s.mhb_num           = sl.cardInfo.mhb_num;
            s.umap_count        = (uint32_t)sl.umapCount;
            strlcpy(s.pci_unique, sl.unique, sizeof(s.pci_unique));
            if (sl.rdev) {
                ls_render_diag dg {};
                ls_render_get_diag(sl.rdev, &dg);
                s.vram_used_vis_bytes   = dg.vram_used_bytes;
                s.vram_used_invis_bytes = dg.invis_vram_used_bytes;
                s.submits               = dg.submits;
                s.bo_count              = dg.bo_count;
                s.active_vms            = dg.active_vms;
                s.pt_l2_count           = dg.pt_l2_count;
                s.pt_free_pages         = dg.pt_free_pages;
                s.ring_busy             = ls_render_is_busy(sl.rdev);
                s.valid_mask           |= LS_SENSOR_VALID_POOL;
            }
            if (!sl.suspended && (!sl.faulted || lsdrm_slot_pci_alive(sl)) &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
                bar2Len = (uint64_t)sl.bar2Map->getLength();
                allowMailbox = !sl.readOnly;
            }
            break;
        }
        IOLockUnlock(gLock);

        if (mmio) {
            ls_gf_get_hw_fm_version(mmio, s.fm_version);
            s.fm_version[sizeof(s.fm_version) - 1] = '\0';
            s.valid_mask |= LS_SENSOR_VALID_FM;

            if (allowMailbox) {
                lsdrm_refresh_mcu_sensors_locked(mmio, bar2Len, s.fm_version, true);

                if (gMcuSensorCache.valid_mask & LS_SENSOR_VALID_THERM) {
                    for (int k = 0; k < 6; k++) {
                        s.therm[k]     = gMcuSensorCache.therm[k];
                        s.therm_max[k] = gMcuSensorCache.therm_max[k];
                    }
                    s.hit_high_temp = gMcuSensorCache.hit_high_temp;
                    s.valid_mask   |= LS_SENSOR_VALID_THERM;
                }
                if (gMcuSensorCache.valid_mask & LS_SENSOR_VALID_FAN) {
                    s.fan_rpm     = gMcuSensorCache.fan_rpm;
                    s.valid_mask |= LS_SENSOR_VALID_FAN;
                }
                if (gMcuSensorCache.valid_mask & LS_SENSOR_VALID_VOLTAGE) {
                    s.engine_voltage_mv = gMcuSensorCache.engine_voltage_mv;
                    s.soc_voltage_mv    = gMcuSensorCache.soc_voltage_mv;
                    s.valid_mask       |= LS_SENSOR_VALID_VOLTAGE;
                }
                if (gMcuSensorCache.valid_mask & LS_SENSOR_VALID_POWER) {
                    s.total_power_w  = gMcuSensorCache.total_power_w;
                    s.engine_power_w = gMcuSensorCache.engine_power_w;
                    s.mem_power_w    = gMcuSensorCache.mem_power_w;
                    s.valid_mask    |= LS_SENSOR_VALID_POWER;
                }
                if (gMcuSensorCache.valid_mask & LS_SENSOR_VALID_CLK) {
                    s.cgm_clk_mhz  = gMcuSensorCache.cgm_clk_mhz;
                    s.gl2_clk_mhz  = gMcuSensorCache.gl2_clk_mhz;
                    s.gpc_clk_mhz  = gMcuSensorCache.gpc_clk_mhz;
                    s.vdd0_clk_mhz = gMcuSensorCache.vdd0_clk_mhz;
                    s.vdd1_clk_mhz = gMcuSensorCache.vdd1_clk_mhz;
                    s.vem_clk_mhz  = gMcuSensorCache.vem_clk_mhz;
                    s.mhb_clk_mhz  = gMcuSensorCache.mhb_clk_mhz;
                    s.valid_mask  |= LS_SENSOR_VALID_CLK;
                }
                if (gMcuSensorCache.valid_mask & LS_SENSOR_FLAG_MCU_TIMEOUT) {
                    s.valid_mask |= LS_SENSOR_FLAG_MCU_TIMEOUT;
                }
            }
        }
        IOLockUnlock(gMailboxLock);
    }
    return SYSCTL_OUT(req, &s, sizeof(s));
}

SYSCTL_PROC(_debug, OID_AUTO, lsdrm_bos,         CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_stat, "IU", "LsDRM active BOs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_vms,         CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 1, lsdrm_sysctl_stat, "IU", "LsDRM active VMs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_pt_l2,       CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 2, lsdrm_sysctl_stat, "IU", "LsDRM active L2 PT pages");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_pt_free,     CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 3, lsdrm_sysctl_stat, "IU", "LsDRM free PT pages stack");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_vram_mb,     CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 4, lsdrm_sysctl_stat, "IU", "LsDRM BAR0 visible VRAM used MiB");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_invis_mb,    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 5, lsdrm_sysctl_stat, "IU", "LsDRM high VRAM used MiB");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_invis_spans, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 6, lsdrm_sysctl_stat, "IU", "LsDRM high VRAM span count");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_umaps,       CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 7, lsdrm_sysctl_stat, "IU", "LsDRM active user BO maps");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_ring_busy,   CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 8, lsdrm_sysctl_stat, "IU", "LsDRM Ring0 GPU busy flag (0/1)");
static int lsdrm_sysctl_gpu_reset SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int trig = 0;
    int err = sysctl_handle_int(oidp, &trig, 0, req);
    if (err || !req->newptr || trig == 0) return err;
    for (int i = 0; i < kMaxDevices; i++) {
        if (gSlots[i].used && !gSlots[i].gone) {
            return lsdrm_do_soft_reset(i, "sysctl", false, UINT32_MAX);
        }
    }
    return ENXIO;
}

static int lsdrm_sysctl_surfshare SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gSurfShareBootOff != 0) ? 0 : gSurfShareEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gSurfShareBootOff != 0 && val != 0) return EPERM;
    gSurfShareEnabled = (val != 0) ? 1 : 0;
    LSDRM_LOG("debug.lsdrm_surfshare set to %d", gSurfShareEnabled);
    return 0;
}

static int lsdrm_sysctl_surfshare_tiled SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gSurfShareTiledEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    gSurfShareTiledEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_surfshare_tiled(gSlots[i].rdev, gSurfShareTiledEnabled);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_surfshare_tiled set to %d", gSurfShareTiledEnabled);
    return 0;
}

static int lsdrm_sysctl_sched SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1;
    int val = (arg2 == 0) ? gSchedPrioEnabled : ((arg2 == 1) ? (int)gSchedHwLimit : (int)gSchedWsAppCap);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (arg2 == 0) {
        gSchedPrioEnabled = (val != 0) ? 1 : 0;
    } else if (arg2 == 1) {
        if (val < 0) val = 0;
        if (val > 16) val = 16;
        gSchedHwLimit = (uint32_t)val;
    } else {
        if (val < 0) val = 0;
        if (val > 4) val = 4;
        gSchedWsAppCap = (uint32_t)val;
    }
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_sched_config(gSlots[i].rdev, gSchedPrioEnabled, gSchedHwLimit);
                ls_render_set_sched_ws_app_cap(gSlots[i].rdev, gSchedWsAppCap);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("sched config updated: prio=%d hw_limit=%u ws_app_cap=%u", gSchedPrioEnabled, gSchedHwLimit, gSchedWsAppCap);
    return 0;
}

static int lsdrm_sysctl_gce_blit SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gGceBootOff != 0) ? 0 : gGceBlitEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gGceBootOff != 0 && val != 0) return EPERM;
    gGceBlitEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_gce_blit(gSlots[i].rdev, gGceBlitEnabled);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_gce_blit set to %d", gGceBlitEnabled);
    return 0;
}

static int lsdrm_sysctl_cf_enable SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gCfBootOff != 0) ? 0 : gCfEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gCfBootOff != 0 && val != 0) return EPERM;
    gCfEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_cf_enable(gSlots[i].rdev, gCfEnabled);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_cf_enable set to %d", gCfEnabled);
    return 0;
}

static int lsdrm_sysctl_huge_page SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gHugePageBootOff != 0) ? 0 : gHugePageEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gHugePageBootOff != 0 && val != 0) return EPERM;
    gHugePageEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_huge_page(gSlots[i].rdev, gHugePageEnabled);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_huge_page set to %d", gHugePageEnabled);
    return 0;
}

static int lsdrm_sysctl_boost_cap SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gBoostBootOff != 0) ? 0 : gBoostCap;
    return sysctl_handle_int(oidp, &val, 0, req);
}

static int lsdrm_sysctl_boost SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gBoostBootOff != 0 || gBoostCap == 0) ? 0 : gBoostLockEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gBoostBootOff != 0 && val != 0) return EPERM;
    if (gBoostCap == 0 && val != 0) return ENOTSUP;
    int want = (val != 0) ? 1 : 0;
    if (!gMailboxLock || !gLock) return ENXIO;
    IOLockLock(gMailboxLock);
    uint8_t *mmios[kMaxDevices];
    int nMmio = 0;
    bool sawAny = false, sawRO = false, sawSusp = false, sawNoCap = false;
    IOLockLock(gLock);
    for (int i = 0; i < kMaxDevices; i++) {
        LsDRMSlot &sl = gSlots[i];
        if (!sl.used || sl.gone) continue;
        sawAny = true;
        if (sl.readOnly) { sawRO = true; continue; }
        if (sl.faulted) {
            IOLockUnlock(gLock);
            IOLockUnlock(gMailboxLock);
            return ENODEV;
        }
        if (sl.suspended) { sawSusp = true; continue; }
        if (!sl.boostCap) { sawNoCap = true; continue; }
        if (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
            mmios[nMmio++] = (uint8_t *)sl.bar2Map->getVirtualAddress();
        }
    }
    IOLockUnlock(gLock);
    if (nMmio == 0) {
        IOLockUnlock(gMailboxLock);
        if (!sawAny) return ENXIO;
        return sawSusp ? EAGAIN : ((sawRO || sawNoCap) ? ENOTSUP : ENXIO);
    }
    for (int i = 0; i < nMmio; i++) {
        ls_gf_set_boost_lock(mmios[i], (uint32_t)want);
    }
    IOSleep(10);
    gBoostLockEnabled = want;
    gBoostHwActive    = want;
    IOLockUnlock(gMailboxLock);
    lsdrm_sync_all_auto_boost_timers();
    LSDRM_LOG("debug.lsdrm_boost set to %d (applied to %d GPU%s, arg0=%u)",
              gBoostLockEnabled, nMmio, nMmio == 1 ? "" : "s", want ? 3u : 0u);
    return 0;
}

static int lsdrm_sysctl_auto_boost SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gBoostBootOff != 0 || gAutoBoostBootOff != 0 || gBoostCap == 0) ? 0 : gAutoBoostEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if ((gBoostBootOff != 0 || gAutoBoostBootOff != 0) && val != 0) return EPERM;
    if (gBoostCap == 0 && val != 0) return ENOTSUP;
    int want = (val != 0) ? 1 : 0;
    if (!gMailboxLock || !gLock) return ENXIO;

    IOLockLock(gMailboxLock);
    gAutoBoostEnabled = want;
    /* If disabling auto boost while hardware is currently boosted by auto mode (not manual lock),
     * drop hardware immediately back to normal 1836 MHz clocks. */
    if (want == 0 && gBoostLockEnabled == 0 && gBoostHwActive != 0) {
        uint8_t *mmios[kMaxDevices];
        int nMmio = 0;
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (sl.used && !sl.gone && !sl.readOnly && !sl.suspended && sl.boostCap &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                mmios[nMmio++] = (uint8_t *)sl.bar2Map->getVirtualAddress();
            }
        }
        IOLockUnlock(gLock);
        for (int i = 0; i < nMmio; i++) {
            ls_gf_set_boost_lock(mmios[i], 0u);
        }
        if (nMmio > 0) IOSleep(10);
        gBoostHwActive = 0;
    }
    IOLockUnlock(gMailboxLock);
    lsdrm_sync_all_auto_boost_timers();
    LSDRM_LOG("debug.lsdrm_auto_boost set to %d (boost_active=%d)", gAutoBoostEnabled, (int)gBoostHwActive);
    return 0;
}

static int lsdrm_sysctl_boost_max_temp SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (int)gBoostMaxTempC;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val <= 0) {
        gBoostMaxTempC = 0u;
    } else {
        if (val < 55) val = 55;
        if (val > 95) val = 95;
        gBoostMaxTempC = (uint32_t)val;
    }
    LSDRM_LOG("debug.lsdrm_boost_max_temp_c set to %u", gBoostMaxTempC);
    return 0;
}

static int lsdrm_sysctl_compute_timeout SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (int)gComputeTimeoutMs;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 5000)  val = 5000;
    if (val > 60000) val = 60000;
    gComputeTimeoutMs = (uint32_t)val;
    LSDRM_LOG("debug.lsdrm_compute_timeout_ms set to %u (WS locked at 5000)", gComputeTimeoutMs);
    return 0;
}

static int lsdrm_sysctl_ban_enable SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gBanBootOff != 0) ? 0 : gBanEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gBanBootOff != 0 && val != 0) return EPERM;
    gBanEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_ban_config(gSlots[i].rdev, gBanEnabled, gBanThreshold);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_ban_enable set to %d", gBanEnabled);
    return 0;
}

static int lsdrm_sysctl_ban_threshold SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (int)gBanThreshold;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 1) val = 1;
    if (val > 16) val = 16;
    gBanThreshold = (uint32_t)val;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_ban_config(gSlots[i].rdev, (gBanBootOff == 0) ? gBanEnabled : 0, gBanThreshold);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_ban_threshold set to %u", gBanThreshold);
    return 0;
}

static int lsdrm_sysctl_evict_en SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gEvictBootOff != 0) ? 0 : gEvictEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gEvictBootOff != 0 && val != 0) return EPERM;
    gEvictEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_evict_config(gSlots[i].rdev, gEvictEnabled, gEvictReserveMb);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_evict_en set to %d", gEvictEnabled);
    return 0;
}

static int lsdrm_sysctl_evict_reserve_mb SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (int)gEvictReserveMb;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0) val = 0;
    if (val > 2048) val = 2048;
    gEvictReserveMb = (uint32_t)val;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_evict_config(gSlots[i].rdev, (gEvictBootOff == 0) ? gEvictEnabled : 0, gEvictReserveMb);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_evict_reserve_mb set to %u", gEvictReserveMb);
    return 0;
}

static int lsdrm_sysctl_vram_bestfit SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gVramBestFitBootOff != 0) ? 0 : gVramBestFitEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gVramBestFitBootOff != 0 && val != 0) return EPERM;
    gVramBestFitEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_vram_bestfit(gSlots[i].rdev, gVramBestFitEnabled);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_vram_bestfit set to %d", gVramBestFitEnabled);
    return 0;
}

static int lsdrm_sysctl_vram_sg SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gVramSgBootOff != 0) ? 0 : gVramSgEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gVramSgBootOff != 0 && val != 0) return EPERM;
    gVramSgEnabled = (val != 0) ? 1 : 0;
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_render_set_vram_sg(gSlots[i].rdev, gVramSgEnabled);
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_vram_sg set to %d", gVramSgEnabled);
    return 0;
}

static int lsdrm_sysctl_orphan_hi_mb SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (int)gOrphanReclaimHiMb;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0) val = 0;
    if (val > 16384) val = 16384;
    gOrphanReclaimHiMb = (uint32_t)val;
    LSDRM_LOG("debug.lsdrm_orphan_reclaim_hi_mb set to %u", gOrphanReclaimHiMb);
    return 0;
}

static int lsdrm_sysctl_cg SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gCgBootOff != 0) ? 0 : gCgEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gCgBootOff != 0 && val != 0) return EPERM;
    int newVal = (val != 0) ? 1 : 0;
    uint32_t r10768 = 0u, r1076c = 0u;
    bool applied = false;
    if (gLock) {
        if (gVpuDecLock) IOLockLock(gVpuDecLock);
        if (gVpuEncLock) IOLockLock(gVpuEncLock);
        IOLockLock(gLock);
        gCgEnabled = newVal;
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (!sl.used || sl.gone || sl.readOnly || sl.suspended) continue;
            if (sl.rdev) {
                ls_render_set_cg_enable(sl.rdev, newVal);
                if (sl.hwInited) ls_render_drain_idle(sl.rdev, 50u);
            }
            if (sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                uint8_t *mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
                ls_gf_init_pwm_setting(mmio, newVal != 0, false);
                r10768 = k_mmio_r32(mmio + 0x10768u);
                r1076c = k_mmio_r32(mmio + 0x1076cu);
                applied = true;
            }
        }
        IOLockUnlock(gLock);
        if (gVpuEncLock) IOLockUnlock(gVpuEncLock);
        if (gVpuDecLock) IOLockUnlock(gVpuDecLock);
    } else {
        gCgEnabled = newVal;
    }
    LSDRM_LOG("debug.lsdrm_cg set to %d (applied=%d 0x10768=0x%08x 0x1076c=0x%08x)",
              gCgEnabled, applied ? 1 : 0, r10768, r1076c);
    return 0;
}

static int lsdrm_sysctl_cg_regs SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[96];
    strlcpy(buf, "unavailable", sizeof(buf));
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (sl.used && !sl.gone && !sl.suspended && sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                const uint8_t *mmio = (const uint8_t *)sl.bar2Map->getVirtualAddress();
                uint32_t r68 = k_mmio_r32(mmio + 0x10768u);
                uint32_t r6c = k_mmio_r32(mmio + 0x1076cu);
                snprintf(buf, sizeof(buf), "0x10768=0x%08x 0x1076c=0x%08x (cg=%d)", r68, r6c, gCgEnabled);
                break;
            }
        }
        IOLockUnlock(gLock);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int lsdrm_sysctl_irq_wait SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gIrqBootOff != 0 || gIrqStormTripped != 0) ? 0 : gIrqWaitEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0) {
        if (gIrqBootOff != 0) return EPERM;
        if (gIrqStormTripped != 0) return EIO;
        if (gIrqActive == 0) return ENODEV;
        gIrqWaitEnabled = 1;
    } else {
        gIrqWaitEnabled = 0;
        lsdrm_wake_fence_waiters();
    }
    LSDRM_LOG("debug.lsdrm_irq_wait set to %d (active=%d irq=%u phb=%u spurious=%u storm=%d)",
              gIrqWaitEnabled, gIrqActive, gIrqCount, gIrqPhbCount, gIrqSpuriousCount, gIrqStormTripped);
    return 0;
}

static int lsdrm_sysctl_irq_dpe_en SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gIrqBootOff != 0 || gIrqMiscBootOff != 0 || gIrqDpeBootOff != 0 || gIrqMiscStorm != 0) ? 0 : gIrqDpeEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val != 0) {
        if (gIrqBootOff != 0 || gIrqMiscBootOff != 0 || gIrqDpeBootOff != 0) return EPERM;
        if (gIrqMiscStorm != 0) return EIO;
        if (gMsiVecNum < 2 || gIrqActive == 0) return ENODEV;
        gIrqDpeEnabled = 1;
    } else {
        gIrqDpeEnabled = 0;
    }
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (sl.used && !sl.gone && !sl.suspended && sl.dev &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                sl.dev->refreshMiscIrqMaskLocked((uint8_t *)sl.bar2Map->getVirtualAddress());
            }
        }
        IOLockUnlock(gLock);
    }
    LSDRM_LOG("debug.lsdrm_irq_dpe_en set to %d (vecs=%d dpe=%u vsync=%u hpd=%u sink=%d armed=%d misc=%u misc_storm=%d)",
              gIrqDpeEnabled, gMsiVecNum, gIrqDpeCount, gIrqDpeVsyncTotal, gIrqDpeHpdTotal,
              gIrqDpeSinkBound, gIrqDpeHwArmed, gIrqMiscCount, gIrqMiscStorm);
    return 0;
}

static int lsdrm_sysctl_irq_dpe_detail SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[160];
    snprintf(buf, sizeof(buf), "vsync=%u/%u/%u/%u hpd=%u/%u/%u/%u sink=%d armed=%d",
             gIrqDpeVsyncPipe[0], gIrqDpeVsyncPipe[1], gIrqDpeVsyncPipe[2], gIrqDpeVsyncPipe[3],
             gIrqDpeHpdPort[0], gIrqDpeHpdPort[1], gIrqDpeHpdPort[2], gIrqDpeHpdPort[3],
             gIrqDpeSinkBound, gIrqDpeHwArmed);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int lsdrm_sysctl_last_guilty SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[160];
    strlcpy(buf, "none", sizeof(buf));
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone && gSlots[i].rdev) {
                ls_guilty_info gi {};
                ls_render_get_last_guilty(gSlots[i].rdev, &gi);
                if (gi.found) {
                    snprintf(buf, sizeof(buf), "%s pid=%d fence=%llu hangs=%u banned=%u exempt_ws=%u",
                             gi.proc_name[0] ? gi.proc_name : "unknown", gi.bsd_pid,
                             (unsigned long long)gi.fence, gi.hang_count,
                             (unsigned)gi.banned, (unsigned)gi.exempt_ws);
                }
                break;
            }
        }
        IOLockUnlock(gLock);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* 1.3.68 Read-only cached MCU SRAM & Mailbox 0x00080241 diagnostics (zero runtime MMIO/mailbox traffic). */
static int lsdrm_sysctl_mcu_info SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[256];
    strlcpy(buf, "none", sizeof(buf));
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            if (gSlots[i].used && !gSlots[i].gone) {
                const LsDRMSlot &sl = gSlots[i];
                char buildTok[32];
                strlcpy(buildTok, sl.mcuBuildTime[0] ? sl.mcuBuildTime : "-", sizeof(buildTok));
                for (size_t k = 0; buildTok[k]; k++) {
                    if (buildTok[k] == ' ') buildTok[k] = '_';
                }
                const uint32_t sramFm  = sl.mcuFmMemCode;
                const uint32_t fmCode  = (sl.mcuMboxRc >= 0 && sl.mcuMboxWords[0] != 0u)
                                       ? sl.mcuMboxWords[0] : sramFm;
                const uint32_t mr8Code = (sl.mcuMboxRc >= 0) ? sl.mcuMboxWords[1] : 0u;
                snprintf(buf, sizeof(buf),
                         "fw=%s build=%s sram_fm=0x%08x fm=0x%08x mr8=0x%08x rc=%d w=0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x",
                         sl.mcuFwVersion[0] ? sl.mcuFwVersion : "-",
                         buildTok, sramFm, fmCode, mr8Code, sl.mcuMboxRc,
                         sl.mcuMboxWords[0], sl.mcuMboxWords[1], sl.mcuMboxWords[2],
                         sl.mcuMboxWords[3], sl.mcuMboxWords[4], sl.mcuMboxWords[5]);
                break;
            }
        }
        IOLockUnlock(gLock);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

/* 1.3.22 Read-only CF/DCC diagnostic probe:
 * Dumps all 6 DMC Reg_Bs_Mask_Reg_Base (0x31801c..0x3b801c), verified MHB/MMU/CL/RB registers,
 * last 4 CF BO alloc + L0/L1/L2 PTE records, and 512 B raw VRAM snapshot via Ring1 GCE bypass blit. */
static int lsdrm_sysctl_cf_probe SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const size_t kBufSz = 8192u;
    if (!req->oldptr) {
        return SYSCTL_OUT(req, nullptr, kBufSz);
    }
    char *out = (char *)k_zalloc(kBufSz);
    if (!out) return ENOMEM;

    ls_render_diag dg;
    bzero(&dg, sizeof(dg));
    ls_cf_trace_entry trace[LS_CF_TRACE_CAP];
    bzero(trace, sizeof(trace));
    uint32_t traceSeq = 0u;
    uint32_t mhb[5] = {}, sysr[6] = {}, dmc[6] = {}, rb0[4] = {}, rb1[4] = {};
    uint32_t mhbCh[6][7];
    bzero(mhbCh, sizeof(mhbCh));
    uint32_t phb[3] = {};
    bool     preValid = false;
    uint32_t pre1a8 = 0u, pre34[6] = {}, pre140[6] = {}, preDmc[6] = {};
    uint32_t dump[128];
    for (uint32_t i = 0u; i < 128u; i++) dump[i] = 0xDEADDEADu;

    int slotIdx = -1;
    int probeRc = -ENODEV;
    int waitRc  = -1;
    int useGl2  = (gCfProbeGl2 != 0) ? 1 : 0;
    uint64_t probeAddr   = 0ULL;
    uint64_t pFence      = 0ULL;
    uint64_t pFenceOff   = 0ULL;
    uint64_t pScratchOff = 0ULL;
    uint64_t hwFenceAfter = 0ULL;
    const uint8_t *bar0Ptr = nullptr;

    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (!sl.used || sl.gone || !sl.rdev) continue;
            slotIdx = i;
            ls_render_get_diag(sl.rdev, &dg);
            ls_render_get_cf_trace(sl.rdev, trace, &traceSeq);
            preValid = sl.preSnapValid;
            pre1a8   = sl.preSys1a8;
            memcpy(pre34,  sl.preMhb34,  sizeof(pre34));
            memcpy(pre140, sl.preMhb140, sizeof(pre140));
            memcpy(preDmc, sl.preDmc1c,  sizeof(preDmc));
            if (sl.bar2Map) {
                const uint8_t *mmio = (const uint8_t *)sl.bar2Map->getVirtualAddress();
                mhb[0]  = k_mmio_r32(mmio + 0x18020u);
                mhb[1]  = k_mmio_r32(mmio + 0x18024u);
                mhb[2]  = k_mmio_r32(mmio + 0x18034u);
                mhb[3]  = k_mmio_r32(mmio + 0x1803cu);
                mhb[4]  = k_mmio_r32(mmio + 0x18140u);
                /* 1.3.23: All 6 MHBs (misc.dis:0x15b0..0x17e3 gf_handle_mhb_irq: +0xb4 Cl_illegal/PF, +0x74 Cl_Acc_Addr, +0x154 vfid) */
                for (uint32_t m = 0u; m < 6u; m++) {
                    uint32_t b = 0x18000u + m * 0x200u;
                    mhbCh[m][0] = k_mmio_r32(mmio + b + 0x34u);
                    mhbCh[m][1] = k_mmio_r32(mmio + b + 0xb4u);
                    mhbCh[m][2] = k_mmio_r32(mmio + b + 0x74u);
                    mhbCh[m][3] = k_mmio_r32(mmio + b + 0x154u);
                    mhbCh[m][4] = k_mmio_r32(mmio + b + 0x60u);
                    mhbCh[m][5] = k_mmio_r32(mmio + b + 0x64u);
                    mhbCh[m][6] = k_mmio_r32(mmio + b + 0x140u);
                }
                phb[0] = k_mmio_r32(mmio + 0x18cb4u);
                phb[1] = k_mmio_r32(mmio + 0x18c60u);
                phb[2] = k_mmio_r32(mmio + 0x18c64u);
                sysr[0] = k_mmio_r32(mmio + 0x10190u);
                sysr[1] = k_mmio_r32(mmio + 0x101a8u);
                sysr[2] = k_mmio_r32(mmio + 0x101acu);
                sysr[3] = k_mmio_r32(mmio + 0x10724u);
                sysr[4] = k_mmio_r32(mmio + 0x22cc2cu);
                sysr[5] = k_mmio_r32(mmio + 0x22ed00u);
                for (uint32_t c = 0u; c < 6u; c++) {
                    dmc[c] = k_mmio_r32(mmio + 0x31801cu + c * 0x20000u);
                }
                for (uint32_t r = 0u; r < 4u; r++) {
                    rb0[r] = k_mmio_r32(mmio + 0x10000u + r * 4u);
                    rb1[r] = k_mmio_r32(mmio + 0x10010u + r * 4u);
                }
            }
            probeAddr = (gCfProbeAddr < 0) ? dg.cf_vram_off : ((uint64_t)gCfProbeAddr & ~0xffULL);
            if (!sl.readOnly && sl.bar0Map) {
                bar0Ptr = (const uint8_t *)sl.bar0Map->getVirtualAddress();
                probeRc = ls_render_cf_probe_read(sl.rdev, probeAddr, 512u, useGl2,
                                                  &pFence, &pFenceOff, &pScratchOff);
            }
            break;
        }
        IOLockUnlock(gLock);
    }

    if (probeRc == 0 && bar0Ptr && pFence > 0ULL) {
        volatile uint64_t *fv = (volatile uint64_t *)(bar0Ptr + pFenceOff);
        waitRc = lsdrm_wait_fence(fv, pFence, 500u, nullptr, nullptr);
        hwFenceAfter = *fv;
        if (gLock && slotIdx >= 0) {
            IOLockLock(gLock);
            LsDRMSlot &sl = gSlots[slotIdx];
            if (sl.used && !sl.gone && sl.bar0Map) {
                const volatile uint32_t *src =
                    (const volatile uint32_t *)((const uint8_t *)sl.bar0Map->getVirtualAddress() + pScratchOff);
                __sync_synchronize();
                for (uint32_t i = 0u; i < 128u; i++) dump[i] = src[i];
            }
            IOLockUnlock(gLock);
        }
    }

    size_t pos = 0u;
#define APPEND_FMT(...) do { \
        if (pos + 1u < kBufSz) { \
            size_t rem = kBufSz - pos; \
            int n = snprintf(out + pos, rem, __VA_ARGS__); \
            if (n > 0) pos += ((size_t)n < rem) ? (size_t)n : (rem - 1u); \
        } \
    } while (0)

    APPEND_FMT("\nLsDRM 1.3.26 CF RO-Probe: addr=0x%llx (cf_off=0x%llx gap=%lluMiB cl_base=0x%x cl_sz=%u cf_en=%u) gl2=%d rc=%d wait=%d f=%llu/%llu\n",
               (unsigned long long)probeAddr, (unsigned long long)dg.cf_vram_off,
               (unsigned long long)(dg.cf_gap_size >> 20), dg.cf_cl_base, dg.cf_cl_size, dg.cf_enabled,
               useGl2, probeRc, waitRc, (unsigned long long)hwFenceAfter, (unsigned long long)pFence);
    if (preValid) {
        APPEND_FMT("PRE_INIT: 101a8=%08x | 18034[0..5]=%08x %08x %08x %08x %08x %08x\n",
                   pre1a8, pre34[0], pre34[1], pre34[2], pre34[3], pre34[4], pre34[5]);
        APPEND_FMT("PRE_INIT: 31801c[0..5]=%08x %08x %08x %08x %08x %08x | 18140[0..5]=%08x %08x %08x %08x %08x %08x\n",
                   preDmc[0], preDmc[1], preDmc[2], preDmc[3], preDmc[4], preDmc[5],
                   pre140[0], pre140[1], pre140[2], pre140[3], pre140[4], pre140[5]);
    }
    APPEND_FMT("MHB: 18020=%08x 18024=%08x 18034=%08x 1803c=%08x 18140=%08x | PHB: 18cb4=%08x 18c60=%08x 18c64=%08x\n",
               mhb[0], mhb[1], mhb[2], mhb[3], mhb[4], phb[0], phb[1], phb[2]);
    for (uint32_t m = 0u; m < 6u; m++) {
        APPEND_FMT("MHB[%u](%05x): 34=%08x b4=%08x(cl_ill=%u,pf=%u) 74=%08x(eng=%u,addr=0x%x) 154=%08x 60=%08x 64=%08x 140=%08x\n",
                   m, 0x18000u + m * 0x200u,
                   mhbCh[m][0], mhbCh[m][1], (mhbCh[m][1] >> 1) & 1u, mhbCh[m][1] & 1u,
                   mhbCh[m][2], (mhbCh[m][2] >> 29) & 7u, mhbCh[m][2] & 0x1fffffffu,
                   mhbCh[m][3], mhbCh[m][4], mhbCh[m][5], mhbCh[m][6]);
    }
    APPEND_FMT("SYS: 10190=%08x 101a8=%08x 101ac=%08x 10724=%08x 22cc2c=%08x 22ed00=%08x\n",
               sysr[0], sysr[1], sysr[2], sysr[3], sysr[4], sysr[5]);
    APPEND_FMT("DMC[0..5] 31801c..3b801c: %08x %08x %08x %08x %08x %08x\n",
               dmc[0], dmc[1], dmc[2], dmc[3], dmc[4], dmc[5]);
    APPEND_FMT("RB0: %08x/%08x/%08x/%08x  RB1: %08x/%08x/%08x/%08x\n",
               rb0[0], rb0[1], rb0[2], rb0[3], rb1[0], rb1[1], rb1[2], rb1[3]);
    APPEND_FMT("CF_IOCTL: get_cell=%u alloc_cell=%u kmdfmt=%u last_cell=0x%x last_fmt=%u\n",
               dg.cf_get_cell_cnt, dg.cf_alloc_cell_cnt, dg.cf_kmdfmt_cnt,
               dg.cf_last_cell_idx, dg.cf_last_alloc_fmt);
    APPEND_FMT("CF_TRACE (seq=%u allocs=%u active=%u clears=%u fails=%u defer=%u):\n",
               traceSeq, dg.cf_allocs, dg.cf_active, dg.cf_clears, dg.cf_fails, dg.cf_defer_count);
    for (int i = 0; i < LS_CF_TRACE_CAP; i++) {
        if (!trace[i].valid) continue;
        APPEND_FMT("  [%d] pid=%d bo=%u fmt=%u pa=0x%llx sz=0x%llx cell=%u+%u dpa=0x%llx..0x%llx(len=%llu) va=0x%llx pte=%08x/%08x/%08x\n",
                   i, trace[i].pid, trace[i].bo_handle, trace[i].compress_fmt,
                   (unsigned long long)trace[i].bo_vram_off, (unsigned long long)trace[i].bo_size,
                   trace[i].cell_start, trace[i].cell_count,
                   (unsigned long long)trace[i].s_dpa, (unsigned long long)trace[i].e_dpa,
                   (unsigned long long)trace[i].fill_len, (unsigned long long)trace[i].gpu_va,
                   trace[i].pte_l0, trace[i].pte_l1, trace[i].pte_l2);
    }
    APPEND_FMT("VRAM[0x%llx + 0..511]:\n", (unsigned long long)probeAddr);
    for (uint32_t row = 0u; row < 32u; row++) {
        uint32_t base = row * 4u;
        APPEND_FMT("  %03x: %08x %08x %08x %08x\n",
                   row * 16u, dump[base + 0u], dump[base + 1u], dump[base + 2u], dump[base + 3u]);
    }
#undef APPEND_FMT

    out[pos] = '\0';
    int err = SYSCTL_OUT(req, out, pos + 1u);
    k_zfree(out);
    return err;
}

static int lsdrm_sysctl_mmio_dump SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const size_t kBufSz = 2048u;
    if (!req->oldptr) {
        return SYSCTL_OUT(req, nullptr, kBufSz);
    }
    char *out = (char *)k_zalloc(kBufSz);
    if (!out) return ENOMEM;

    uint32_t vals[64];
    for (uint32_t i = 0u; i < 64u; i++) vals[i] = 0xDEADDEADu;
    uint64_t bar2Len = 0ULL;
    uint64_t off     = (gMmioDumpAddr >= 0) ? ((uint64_t)gMmioDumpAddr & ~3ULL) : 0ULL;
    int      rc      = -ENODEV;

    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (!sl.used || sl.gone || !sl.bar2Map) continue;
            bar2Len = (uint64_t)sl.bar2Map->getLength();
            if (gMmioDumpAddr < 0 || off + 256ULL > bar2Len) {
                rc = -EINVAL;
            } else {
                const uint8_t *mmio = (const uint8_t *)sl.bar2Map->getVirtualAddress();
                for (uint32_t w = 0u; w < 64u; w++) {
                    vals[w] = k_mmio_r32(mmio + off + (uint64_t)w * 4ULL);
                }
                rc = 0;
            }
            break;
        }
        IOLockUnlock(gLock);
    }

    size_t pos = 0u;
#define APPEND_M(...) do { \
        if (pos + 1u < kBufSz) { \
            size_t rem = kBufSz - pos; \
            int n = snprintf(out + pos, rem, __VA_ARGS__); \
            if (n > 0) pos += ((size_t)n < rem) ? (size_t)n : (rem - 1u); \
        } \
    } while (0)

    APPEND_M("\nLsDRM 1.3.26 MMIO RO-Dump: off=0x%llx..0x%llx (bar2_len=0x%llx) rc=%d\n",
             (unsigned long long)off, (unsigned long long)(off + 255ULL),
             (unsigned long long)bar2Len, rc);
    if (rc == 0) {
        for (uint32_t row = 0u; row < 16u; row++) {
            uint32_t base = row * 4u;
            APPEND_M("  +%02x (0x%06llx): %08x %08x %08x %08x\n",
                     row * 16u, (unsigned long long)(off + row * 16u),
                     vals[base + 0u], vals[base + 1u], vals[base + 2u], vals[base + 3u]);
        }
    }
#undef APPEND_M

    out[pos] = '\0';
    int err = SYSCTL_OUT(req, out, pos + 1u);
    k_zfree(out);
    return err;
}

/* 1.3.44 read-only PCIe / ReBAR / Root Port / Sibling / S3 BAR0 save estimate diagnostic */
static int lsdrm_sysctl_pci_diag SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const size_t kBufSz = 2048u;
    if (!req->oldptr) {
        return SYSCTL_OUT(req, nullptr, kBufSz);
    }
    char *out = (char *)k_zalloc(kBufSz);
    if (!out) return ENOMEM;

    IOPCIDevice *pci = nullptr;
    uint32_t estSpans = 0u, estInvisSpans = 0u;
    uint64_t estPt = 0ULL, estVis = 0ULL;
    uint64_t estCf = 0ULL, estInvis = 0ULL;
    char uniq[32] = "";
    if (gLock) {
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (!sl.used || sl.gone || !sl.dev) continue;
            pci = sl.dev->pciDevice();
            if (pci) pci->retain();
            strlcpy(uniq, sl.unique, sizeof(uniq));
            if (sl.rdev) {
                estSpans      = ls_render_get_s3_bar0_spans(sl.rdev, nullptr, 0u, &estPt, &estVis);
                estInvisSpans = ls_render_get_s3_invis_spans(sl.rdev, nullptr, 0u, &estCf, &estInvis);
            }
            break;
        }
        IOLockUnlock(gLock);
    }

    size_t pos = 0u;
#define APPEND_P(...) do { \
        if (pos + 1u < kBufSz) { \
            size_t rem = kBufSz - pos; \
            int n = snprintf(out + pos, rem, __VA_ARGS__); \
            if (n > 0) pos += ((size_t)n < rem) ? (size_t)n : (rem - 1u); \
        } \
    } while (0)

    if (!pci) {
        APPEND_P("\nLsDRM PCI RO-Diag: no active device\n");
    } else {
        IOByteCount pmOff = 0, pcieOff = 0;
        pci->extendedFindPCICapability(kIOPCIPowerManagementCapability, &pmOff);
        pci->extendedFindPCICapability(kIOPCIPCIExpressCapability, &pcieOff);
        uint16_t vid    = pci->configRead16(kIOPCIConfigVendorID);
        uint16_t did    = pci->configRead16(kIOPCIConfigDeviceID);
        uint16_t cmd    = pci->configRead16(kIOPCIConfigCommand);
        uint16_t pmcsr  = pmOff   ? pci->configRead16(pmOff + 4u)     : 0u;
        uint16_t lnksta = pcieOff ? pci->configRead16(pcieOff + 0x12u) : 0u;
        uint32_t bar[6] = {};
        for (int i = 0; i < 6; i++) bar[i] = pci->configRead32(0x10u + (uint32_t)i * 4u);
        uint32_t romBar = pci->configRead32(0x30u);

        APPEND_P("\nLsDRM 1.3.50 PCI RO-Diag (%s): vid=%04x did=%04x cmd=%04x pm@%x=%04x lnksta=%04x\n",
                 uniq, vid, did, cmd, (unsigned)pmOff, pmcsr, lnksta);
        APPEND_P("  BAR0=%08x/%08x BAR2=%08x/%08x BAR4=%08x/%08x ROM=%08x\n",
                 bar[1], bar[0], bar[3], bar[2], bar[5], bar[4], romBar);

        uint32_t rbOff[6] = {}, rbCap[6] = {}, rbCtl[6] = {}, rbCount = 0u;
        for (uint32_t off = 0x100u, n = 0u; off >= 0x100u && off < 0x1000u && n < 64u; n++) {
            uint32_t h = pci->extendedConfigRead32(off);
            if (h == 0u || h == 0xffffffffu) break;
            if ((h & 0xffffu) == 0x15u) {
                uint32_t nbars = (pci->extendedConfigRead32(off + 8u) >> 5) & 7u;
                if (nbars > 6u) nbars = 6u;
                for (uint32_t i = 0u; i < nbars; i++) {
                    rbOff[i] = off + 8u + i * 8u;
                    rbCap[i] = pci->extendedConfigRead32(off + 4u + i * 8u);
                    rbCtl[i] = pci->extendedConfigRead32(rbOff[i]);
                }
                rbCount = nbars;
                break;
            }
            off = (h >> 20) & 0xfffu;
        }
        APPEND_P("  ReBAR(n=%u):", rbCount);
        for (uint32_t i = 0u; i < rbCount; i++) {
            uint32_t szExp = (rbCtl[i] >> 8) & 0x3fu;
            uint32_t szMb  = (szExp < 20u) ? (1u << szExp) : 0u;
            APPEND_P(" @%x=%08x(BAR%u=%uMiB,cap=%08x)", rbOff[i], rbCtl[i], rbCtl[i] & 7u, szMb, rbCap[i]);
        }
        APPEND_P("\n");

        IOService *pp = pci->getProvider();
        IOPCIDevice *rp = pp ? OSDynamicCast(IOPCIDevice, pp->getProvider()) : nullptr;
        if (rp) {
            uint32_t w[6] = {};
            for (int i = 0; i < 6; i++) w[i] = rp->configRead32(0x18u + (uint32_t)i * 4u);
            APPEND_P("  RootPort %s cmd=%04x win18..2c=%08x %08x %08x %08x %08x %08x\n",
                     rp->getName(), rp->configRead16(kIOPCIConfigCommand),
                     w[0], w[1], w[2], w[3], w[4], w[5]);
        } else {
            APPEND_P("  RootPort: (none)\n");
        }

        APPEND_P("  Siblings:");
        OSIterator *kids = pp ? pp->getChildIterator(gIOServicePlane) : nullptr;
        int sibCnt = 0;
        if (kids) {
            const UInt8 sb = pci->getBusNumber(), sd = pci->getDeviceNumber(), sf = pci->getFunctionNumber();
            while (OSObject *e = kids->getNextObject()) {
                IOPCIDevice *d = OSDynamicCast(IOPCIDevice, e);
                if (!d || d == pci) continue;
                if (d->getBusNumber() != sb || d->getDeviceNumber() != sd || d->getFunctionNumber() == sf) continue;
                APPEND_P(" %s(%u:%u:%u %04x:%04x cmd=%04x)",
                         d->getName(), d->getBusNumber(), d->getDeviceNumber(), d->getFunctionNumber(),
                         d->configRead16(kIOPCIConfigVendorID), d->configRead16(kIOPCIConfigDeviceID),
                         d->configRead16(kIOPCIConfigCommand));
                sibCnt++;
            }
            kids->release();
        }
        if (sibCnt == 0) APPEND_P(" (none)");
        APPEND_P("\n  S3 BAR0 save est: pt=%llu KiB + vis=%llu KiB = %llu KiB (%u spans)\n",
                 (unsigned long long)(estPt >> 10), (unsigned long long)(estVis >> 10),
                 (unsigned long long)((estPt + estVis) >> 10), estSpans);
        APPEND_P("  S3 invis save est: cf=%llu MiB + invis=%llu MiB = %llu MiB (%u spans, s3_invis=%d, s3_pageable=%d)\n",
                 (unsigned long long)(estCf >> 20), (unsigned long long)(estInvis >> 20),
                 (unsigned long long)((estCf + estInvis) >> 20), estInvisSpans, gS3InvisEnabled, gS3PageableEnabled);
        pci->release();
    }
#undef APPEND_P

    out[pos] = '\0';
    int err = SYSCTL_OUT(req, out, pos + 1u);
    k_zfree(out);
    return err;
}

SYSCTL_PROC(_debug, OID_AUTO, lsdrm_submits,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 9,  lsdrm_sysctl_stat, "IU", "LsDRM total Ring0 submits");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_shared_surfs,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 10, lsdrm_sysctl_stat, "IU", "LsDRM active cross-process shared VRAM IOSurfaces");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_shared_surf_mb,    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 34, lsdrm_sysctl_stat, "IU", "LsDRM active shared VRAM IOSurfaces total MiB");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_shared_orphan_cnt, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 35, lsdrm_sysctl_stat, "IU", "LsDRM kernel-pinned shared IOSurfaces with zero VM BO refs (refcount==1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_shared_orphan_mb,  CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 36, lsdrm_sysctl_stat, "IU", "LsDRM kernel-pinned orphan shared IOSurfaces total MiB (refcount==1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_orphan_unpins,     CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 37, lsdrm_sysctl_stat, "IU", "LsDRM non-blocking orphan shared IOSurface VRAM reclaims");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_orphan_reclaim_hi_mb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_orphan_hi_mb, "I", "High-VRAM MiB watermark for watermarked orphan shared IOSurface reclaim (0=always, default 4096)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_orphan_hi_skips,   CTLFLAG_RD | CTLFLAG_LOCKED, &gOrphanHiSkips, 0, "LsDRM orphan shared IOSurfaces kept warm because High VRAM was below watermark");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_ring_waits,   CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 11, lsdrm_sysctl_stat, "IU", "LsDRM Ring0 head space backpressure waits");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_kcmd_waits,   CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 12, lsdrm_sysctl_stat, "IU", "LsDRM kcmd slot retirement waits");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_procid_waits, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 13, lsdrm_sysctl_stat, "IU", "LsDRM hw procid eviction fence waits");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_syncobjs,     CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 14, lsdrm_sysctl_stat, "IU", "LsDRM active DRM syncobjs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sched_throttles, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 15, lsdrm_sysctl_stat, "IU", "LsDRM normal submits paced by hw_limit/contention");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sched_ws_yields, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 16, lsdrm_sysctl_stat, "IU", "LsDRM normal submits yielded to WindowServer/blit");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sched_prio,   CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_sched, "I", "Enable WindowServer priority & Ring0 hw_limit scheduler (0/1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_hw_limit,     CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 1,  lsdrm_sysctl_sched, "IU", "Max concurrent in-flight GFX jobs in Ring0 (default 4, 0=unlimited)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_ws_app_cap,   CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 2,  lsdrm_sysctl_sched, "IU", "Per-app in-flight Ring0 GFX cap while WindowServer is active (default 1, 0=off)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_surfshare,       CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_surfshare,       "I",  "Enable cross-process IOSurface VRAM zero-copy sharing (0/1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_surfshare_tiled, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_surfshare_tiled, "I",  "Enable 2D Tiled shared IOSurface VRAM + Ring1 GCE detile pageoff (1=tiled, 0=linear)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_pageoffs,        CTLFLAG_RD | CTLFLAG_LOCKED, &gPageoffBlits,   0, "LsDRM VRAM->SysMem hardware DMA pageoffs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_pageoffs_tiled,  CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 28, lsdrm_sysctl_stat,            "IU", "LsDRM Ring1 GCE 2D hardware detile pageoffs");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_unpins,       CTLFLAG_RD | CTLFLAG_LOCKED, &gSurfUnpins,     0, "LsDRM kernel-pinned shared IOSurface unpins");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_fastwait,     CTLFLAG_RW | CTLFLAG_LOCKED, &gFastWaitEnabled, 0, "Enable adaptive 200us+sub-ms fence wait (1=adaptive, 0=legacy IOSleep(1))");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wait_spin,    CTLFLAG_RD | CTLFLAG_LOCKED, &gWaitSpinHits,   0, "LsDRM fence waits completed in fast spin");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wait_us,      CTLFLAG_RD | CTLFLAG_LOCKED, &gWaitUsHits,     0, "LsDRM fence waits completed in 200us sub-ms sleep");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wait_ms,      CTLFLAG_RD | CTLFLAG_LOCKED, &gWaitMsHits,     0, "LsDRM fence waits completed in 1ms sleep");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_syncobj_wait, CTLFLAG_RW | CTLFLAG_LOCKED, &gSyncobjWaitEnabled, 0, "Enable real DRM syncobj GPU fence wait (1=real wait, 0=immediate-return fallback)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_syncobj_waits,    CTLFLAG_RD | CTLFLAG_LOCKED, &gSyncobjWaits,    0, "LsDRM total DRM syncobj wait ioctls");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_syncobj_timeouts, CTLFLAG_RD | CTLFLAG_LOCKED, &gSyncobjTimeouts, 0, "LsDRM DRM syncobj waits that timed out (timeout > 0)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_zerocopy,       CTLFLAG_RW | CTLFLAG_LOCKED, &gZeroCopyEnabled,     0, "Enable VRAM->BAR0 zero-copy scanout blit (0/1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_zc_blits,       CTLFLAG_RD | CTLFLAG_LOCKED, &gZeroCopyBlits,       0, "LsDRM zero-copy VRAM->BAR0 blits");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_zc_blits_tiled, CTLFLAG_RD | CTLFLAG_LOCKED, &gZeroCopyTiledBlits,  0, "LsDRM zero-copy 2D Tiled shared VRAM->BAR0 GCE detile blits");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_zc_seed_drops,  CTLFLAG_RD | CTLFLAG_LOCKED, &gZeroCopySeedDrops,   0, "LsDRM stale zero-copy VRAM entries dropped on IOSurface seed change");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_zc_unpublishes, CTLFLAG_RD | CTLFLAG_LOCKED, &gZeroCopyUnpublishes, 0, "LsDRM explicit zero-copy scanout unpublishes");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_gce_blit,       CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_gce_blit, "I",  "Offload zero-copy VRAM->BAR0 blits to GCE Ring1 (1=Ring1, 0=Ring0 fallback)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_gce_blits,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 17, lsdrm_sysctl_stat,     "IU", "LsDRM total GCE Ring1 (RB_INDEX_GCE) blit submits");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_enable,      CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_cf_enable,"I",  "Enable 7G100 hardware DCC/CF compression pool (0/1, default 1, -lscfoff overrides)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_allocs,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 18, lsdrm_sysctl_stat,     "IU", "LsDRM cumulative CF compression nodes allocated");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_active,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 19, lsdrm_sysctl_stat,     "IU", "LsDRM live CF compression nodes held");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_cells_used,  CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 20, lsdrm_sysctl_stat,     "IU", "LsDRM live 256B CF compression cells used (out of 262144)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_clears,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 21, lsdrm_sysctl_stat,     "IU", "LsDRM completed Ring1 CF auto_clear jobs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_fails,       CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 22, lsdrm_sysctl_stat,     "IU", "LsDRM CF compression alloc/clear failures (graceful fallback)");
SYSCTL_QUAD(_debug, OID_AUTO, lsdrm_cf_probe_addr,  CTLFLAG_RW | CTLFLAG_LOCKED, &gCfProbeAddr, "CF RO-probe VRAM byte offset (-1=auto cf_vram_off, >=0 exact 256B-aligned offset)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_cf_probe_gl2,   CTLFLAG_RW | CTLFLAG_LOCKED, &gCfProbeGl2, 0, "CF RO-probe pre-GL2 flush toggle (0=direct GCE DRAM, 1=0xb7851004 GL2 flush + GCE)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cf_probe,       CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_cf_probe, "A", "LsDRM 1.3.26 read-only 6-MHB+Cl_illegal+DMC+PTE+512B VRAM probe");
SYSCTL_QUAD(_debug, OID_AUTO, lsdrm_mmio_addr,      CTLFLAG_RW | CTLFLAG_LOCKED, &gMmioDumpAddr, "Generic BAR2 MMIO RO-dump 4B-aligned byte offset");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_mmio_dump,      CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_mmio_dump, "A", "LsDRM 1.3.26 read-only 256B BAR2 MMIO dumper");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_pci_diag,       CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_pci_diag,  "A", "LsDRM 1.3.47 read-only PCIe/ReBAR/RootPort/S3-save diagnostic");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_s3_invis,       CTLFLAG_RW | CTLFLAG_LOCKED, &gS3InvisEnabled,    0, "Enable S3 Phase 3 Ring1 GCE DMA save/restore of CF/CL + Invisible VRAM (1=on, 0=Phase 2 only)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_s3_pageable,    CTLFLAG_RW | CTLFLAG_LOCKED, &gS3PageableEnabled, 0, "Use 16 MiB DMA bounce + 4 MiB IOMallocPageable (VM-compressible) for S3 Phase 3 (1=pageable default, 0=wired direct; -lss3wired / lss3pageable=0)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_huge_page,      CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_huge_page,"I",  "Enable 7G100 64 KiB VRAM huge pages (0/1, default 1, -lsnohugepage overrides)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_pt_l2_64k,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 23, lsdrm_sysctl_stat,     "IU", "LsDRM active 64 KiB huge-page L2 PT pages");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_huge_bos,       CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 24, lsdrm_sysctl_stat,     "IU", "LsDRM cumulative VRAM BOs mapped with 64 KiB huge pages");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_huge_active,    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 25, lsdrm_sysctl_stat,     "IU", "LsDRM currently mapped 64 KiB huge-page VRAM BOs");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_pub_cache_hits, CTLFLAG_RD | CTLFLAG_LOCKED, &gPubCacheHits,        0, "LsDRM SURF_PUBLISH ping-pong PT cache hits");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_pub_cache_misses, CTLFLAG_RD | CTLFLAG_LOCKED, &gPubCacheMisses,    0, "LsDRM SURF_PUBLISH ping-pong PT cache misses (full 3-point PT walk)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_pub_cache_invs, CTLFLAG_RD | CTLFLAG_LOCKED, &gPubCacheInvs,        0, "LsDRM SURF_PUBLISH PT cache entries invalidated by overlapping VA unmap/remap/reset");
static int lsdrm_sysctl_reset_dpms SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gResetDpmsBootOff != 0) ? 0 : gResetDpmsEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gResetDpmsBootOff != 0 && val != 0) return EPERM;
    gResetDpmsEnabled = (val != 0) ? 1 : 0;
    return 0;
}

SYSCTL_PROC(_debug, OID_AUTO, lsdrm_gpu_reset,   CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_gpu_reset,  "I", "Write 1 to trigger GPU hardware soft-reset");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_auto_reset,  CTLFLAG_RW | CTLFLAG_LOCKED, &gAutoResetOnHang, 0, "Auto soft-reset GPU on fence/blit hang timeout (0/1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_reset_dpms,  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_reset_dpms, "I", "Pause secondary active CRTCs via SR_32/SR_38 during GPU soft-reset (1.3.64 default 1; -lsresetdpmsoff locks OFF)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_reset_count, CTLFLAG_RD | CTLFLAG_LOCKED, &gResetCount,      0, "LsDRM total GPU soft-resets");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wake_count,  CTLFLAG_RD | CTLFLAG_LOCKED, &gWakeCount,       0, "LsDRM total S3 resume recoveries");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_vdec0,   CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuVdec0Id,      0, "VPU VC9000D core 0 VCMD HWID (BAR2+0x50000)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_vdec1,   CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuVdec1Id,      0, "VPU VC9000D core 1 VCMD HWID (BAR2+0x58000)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_venc0,   CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuVenc0Id,      0, "VPU VC9000E encoder VCMD HWID (BAR2+0x60000)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_cutree,  CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuCutreeId,     0, "VPU VC9000E cutree VCMD HWID (BAR2+0x62000)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_dec_asic,CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuDecAsic,      0, "VPU VC9000D main ASIC HWID");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_enc_asic,CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuEncAsic,      0, "VPU VC9000E main ASIC HWID");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_dec_jobs,  CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuDecJobs,        0, "VPU VC9000D completed VCMD jobs");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_enc_jobs,  CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuEncJobs,        0, "VPU VC9000E completed VCMD jobs");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_vpu_fastwait,  CTLFLAG_RW | CTLFLAG_LOCKED, &gVpuFastWaitEnabled,0, "Enable adaptive 200us sub-ms VPU VCMD wait (1=200us sub-ms, 0=legacy IOSleep(1))");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_wait_spin, CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuWaitSpinHits,   0, "VPU VCMD jobs completed in 200us fast spin");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_wait_us,   CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuWaitUsHits,     0, "VPU VCMD jobs completed in 200us sub-ms sleep");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_wait_ms,   CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuWaitMsHits,     0, "VPU VCMD jobs completed in 1ms IOSleep");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_parallel,  CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuParallelHits,   0, "VPU VC9000D+VC9000E simultaneous parallel hardware executions");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_vpu_err_resets,CTLFLAG_RD | CTLFLAG_LOCKED, &gVpuErrResets,      0, "VPU VCMD timeout/BUSERR/CMDERR auto-resets");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sensors,     CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_sensors, "S,ls_drm_sensors_v1", "LsDRM hardware telemetry snapshot");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_mcu_info,    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_mcu_info, "A", "Cached 7G100 MCU firmware version, build time, and GDDR6 FM/MR8 codes");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_boost_cap,          CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_boost_cap, "I", "7G100 hardware MCU Boost support (0=unsupported/-lsboostoff, 1=supported per dev==0x5006 & MCU 0x00080241)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_boost,              CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_boost, "I", "7G100 MCU Boost Lock mode (0=normal 1836MHz, 1=boost 1998MHz; -lsboostoff locks OFF)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_auto_boost,         CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_auto_boost, "I", "7G100 Auto Dynamic MCU Boost (default 0=OFF; 1=auto 1998MHz on load >=50% 200ms / idle <25% 2.5s; lsautoboost=1 / -lsnoautoboost)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_boost_active,          CTLFLAG_RD | CTLFLAG_LOCKED, (int *)&gBoostHwActive,   0, "7G100 current active hardware MCU Boost state (0=1836MHz, 1=1998MHz via manual or auto)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_auto_boost_switches,   CTLFLAG_RD | CTLFLAG_LOCKED, &gAutoBoostSwitches,      0, "7G100 cumulative auto dynamic MCU Boost ON/OFF transitions");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_boost_max_temp_c,      CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_boost_max_temp, "I", "7G100 Auto-Boost thermal ceiling in deg C (0=off, 55..95, default 75, 7 C hysteresis)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_boost_therm_throttles, CTLFLAG_RD | CTLFLAG_LOCKED, &gBoostThermThrottles,    0, "7G100 cumulative Auto-Boost thermal throttle releases");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_compute_timeout_ms,    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_compute_timeout, "I", "Non-WindowServer compute fence watchdog timeout in ms (5000..60000, default 5000; WindowServer locked at 5000)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_ban_enable,    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_ban_enable, "I", "Quarantine guilty non-WindowServer VM on GPU hang reset (0/1, default 1, -lsnoban overrides)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_ban_threshold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_ban_threshold, "I", "GPU hang strikes before banning a non-WindowServer VM (1..16, default 1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_banned_vms,    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 26, lsdrm_sysctl_stat, "IU", "LsDRM cumulative non-WindowServer VMs banned after GPU hangs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_banned_rejects,CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 27, lsdrm_sysctl_stat, "IU", "LsDRM cumulative CS/SYNC/VPU submits rejected from banned VMs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_last_guilty,   CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_last_guilty, "A", "Last GPU hang guilty VM summary");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_irq_wait,      CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_irq_wait, "I", "Enable PCIe MSI Phb fence wakeup (1=MSI wakeup default, 0=count-only; -lsnoirq locks OFF)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_spin_us,   CTLFLAG_RW | CTLFLAG_LOCKED, &gIrqSpinUs, 0, "LsDRM Stage 1 IODelay spin budget in us when MSI IRQ wakeup is active (0..200, default 20)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_msi_vecs,      CTLFLAG_RD | CTLFLAG_LOCKED, &gMsiVecNum,        0, "LsDRM active PCIe MSI vector count (1=Phb-only, 2=Phb+Misc)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_irq_active,    CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqActive,        0, "LsDRM PCIe MSI hardware IRQ armed (0/1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_count,     CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqCount,         0, "LsDRM total non-spurious PCIe MSI hardware IRQs");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_phb,       CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqPhbCount,      0, "LsDRM Phb (0x10) fence completion MSI IRQs (Vec0)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_spurious,  CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqSpuriousCount, 0, "LsDRM spurious PCIe MSI IRQs on Vec0");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_irq_storm,     CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqStormTripped,  0, "LsDRM MSI Vec0 IRQ storm guard state (0=ok, 1=spurious, 2=rate)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_misc,          CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqMiscCount,     0, "LsDRM MSI Vec1 misc non-spurious hardware IRQs");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_misc_spurious, CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqMiscSpurious,  0, "LsDRM MSI Vec1 misc spurious IRQs");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_irq_misc_storm,    CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqMiscStorm,     0, "LsDRM MSI Vec1 misc IRQ storm guard state (0=ok, 1=spurious, 2=rate)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_mhb_pf,            CTLFLAG_RD | CTLFLAG_LOCKED, &gMhbPfCount,       0, "LsDRM MHB + PHB L0 MMU page fault IRQs (Vec1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_mhb_cl_ill,        CTLFLAG_RD | CTLFLAG_LOCKED, &gMhbClIllCount,    0, "LsDRM MHB Cl_illegal fault IRQs (Vec1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_therm,         CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqThermCount,    0, "LsDRM MCU high-temperature MailBox IRQs (Vec1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_dpe,           CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqDpeCount,      0, "LsDRM Display Engine (DPE) IRQs (Vec1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_dpe_vsync,     CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqDpeVsyncTotal, 0, "LsDRM DPE VSync IRQs across pipes A..D (Vec1)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_irq_dpe_hpd,       CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqDpeHpdTotal,   0, "LsDRM DPE HPD IRQs across DP_A..D (Vec1)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_irq_dpe_sink,      CTLFLAG_RD | CTLFLAG_LOCKED, &gIrqDpeSinkBound,  0, "LsDRM DPE IRQ sink bound to LsGopFB (0/1)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_irq_dpe_detail,    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_irq_dpe_detail, "A", "LsDRM DPE per-pipe VSync & per-port HPD IRQ breakdown");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_irq_dpe_en,        CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_irq_dpe_en, "I", "Enable DPE VSync+HPD (0xad20/0xad24) & unmask DPE (0x40) on MSI Vec1 (1.3.40 default 1; -lsnodpeirq locks OFF)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wait_irq,      CTLFLAG_RD | CTLFLAG_LOCKED, &gWaitIrqHits,      0, "LsDRM fence waits satisfied via MSI IRQ sleep loop");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wait_irq_wakes,CTLFLAG_RD | CTLFLAG_LOCKED, &gWaitIrqWakes,     0, "LsDRM fence wait sleeps woken by MSI THREAD_AWAKENED");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_wait_irq_tmo,  CTLFLAG_RD | CTLFLAG_LOCKED, &gWaitIrqTimeouts,  0, "LsDRM fence wait sleeps hitting 10 ms safety cap");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cg,            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_cg, "I", "Enable 7G100 hardware clock gating 0x10768/0x1076c (1=Linux default ON, 0=off; lscg=0 / -lscgoff)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_cg_regs,       CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_cg_regs, "A", "LsDRM live BAR2 clock gating register readback (0x10768/0x1076c)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_en,         CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_evict_en, "I", "Enable Ring1 GCE inter-VM cold-BO eviction (1.3.53 default 1; -lsevictoff locks OFF)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_reserve_mb, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_evict_reserve_mb, "I", "High-VRAM headroom MiB reserved for WindowServer/surfshare before non-WS allocs trigger eviction (0..2048, default 256)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_cnt,        CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 29, lsdrm_sysctl_stat, "IU", "LsDRM cumulative cold BOs evicted from High VRAM to SysMem via Ring1 GCE");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_mb,         CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 30, lsdrm_sysctl_stat, "IU", "LsDRM cumulative MiB evicted from High VRAM to SysMem via Ring1 GCE");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_restore_cnt,CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 31, lsdrm_sysctl_stat, "IU", "LsDRM cumulative evicted BOs restored on-submit via Ring1 GCE");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_active_mb,  CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 32, lsdrm_sysctl_stat, "IU", "LsDRM currently evicted BO MiB resident in SysMem");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_evict_fails,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 33, lsdrm_sysctl_stat, "IU", "LsDRM Ring1 GCE eviction or swap-in restore failures");
static int lsdrm_sysctl_disabled SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gUserDisabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    int want = (val != 0) ? 1 : 0;
    if (want == gUserDisabled) return 0;

    if (want != 0) {
        gUserDisabled = 1;
        /* Drop boost clocks to idle immediately when soft-disabling 7G100 in dual-GPU mode */
        if (gMailboxLock && gLock) {
            IOLockLock(gMailboxLock);
            uint8_t *mmios[kMaxDevices];
            int nMmio = 0;
            IOLockLock(gLock);
            for (int i = 0; i < kMaxDevices; i++) {
                LsDRMSlot &sl = gSlots[i];
                if (sl.used && !sl.gone && !sl.readOnly && !sl.suspended && !sl.faulted &&
                    sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                    mmios[nMmio++] = (uint8_t *)sl.bar2Map->getVirtualAddress();
                }
            }
            IOLockUnlock(gLock);
            if ((gBoostLockEnabled || gBoostHwActive) && nMmio > 0) {
                for (int i = 0; i < nMmio; i++) {
                    ls_gf_set_boost_lock(mmios[i], 0u);
                }
                IOSleep(10);
            }
            gBoostLockEnabled = 0;
            gAutoBoostEnabled = 0;
            gBoostHwActive    = 0;
            IOLockUnlock(gMailboxLock);
        }
        lsdrm_sync_all_auto_boost_timers();
        IOLog("LsDRM: debug.lsdrm_disabled -> 1 (7G100 soft-disabled for new clients, clocks dropped to idle)\n");
    } else {
        gUserDisabled = 0;
        lsdrm_sync_all_auto_boost_timers();
        IOLog("LsDRM: debug.lsdrm_disabled -> 0 (7G100 re-enabled for new clients)\n");
    }
    return 0;
}

static int lsdrm_sysctl_fault_breaker SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (gFaultBreakerBootOff != 0) ? 0 : gFaultBreakerEnabled;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gFaultBreakerBootOff != 0 && val != 0) return EPERM;
    if (val <= 0)      gFaultBreakerEnabled = 0;
    else if (val >= 2) gFaultBreakerEnabled = 2;
    else               gFaultBreakerEnabled = 1;
    return 0;
}

static int lsdrm_sysctl_single_gpu SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = lsdrm_detect_single_gpu();
    gSingleGpu = val;
    return sysctl_handle_int(oidp, &val, 0, req);
}

static int lsdrm_sysctl_mhb_last SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[128];
    if (!gLastMhbValid) {
        strlcpy(buf, "none", sizeof(buf));
    } else {
        ls_gf_mhb_fault_summary snap = gLastMhbFault;
        snprintf(buf, sizeof(buf),
                 "mhb=%u procid=%u inv=%u-%u-%u gpuva=0x%llx eng=0x%x cl=0x%x",
                 snap.last_mhb, snap.last_procid,
                 snap.last_inv_levels & 1u, (snap.last_inv_levels >> 1) & 1u, (snap.last_inv_levels >> 2) & 1u,
                 (unsigned long long)snap.last_gpuva, snap.last_engine_id, snap.last_cl_addr);
    }
    return sysctl_handle_string(oidp, buf, sizeof(buf), req);
}

static int lsdrm_sysctl_fault_clear SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int trig = 0;
    int err = sysctl_handle_int(oidp, &trig, 0, req);
    if (err || !req->newptr || trig == 0) return err;
    if (!gLock) return ENXIO;
    IOLockLock(gLock);
    for (int i = 0; i < kMaxDevices; i++) {
        LsDRMSlot &sl = gSlots[i];
        if (!sl.used || sl.gone) continue;
        sl.faulted           = false;
        sl.consecResetFails  = 0;
        sl.resetBurstCount   = 0;
        sl.resetBurstStartNs = 0ULL;
    }
    gGpuFaulted = 0;
    strlcpy(gFaultReason, "none", sizeof(gFaultReason));
    IOLockUnlock(gLock);
    lsdrm_sync_all_auto_boost_timers();
    IOLog("LsDRM: fault circuit breaker state cleared via sysctl\n");
    return 0;
}

static int lsdrm_sysctl_fault_reason SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char buf[64];
    strlcpy(buf, gFaultReason, sizeof(buf));
    return sysctl_handle_string(oidp, buf, sizeof(buf), req);
}

/* 1.3.70 M2 convenience sysctls (root-gated, -lsadminoff disables all writes & SPI/PVT) */
static int lsdrm_sysctl_fan_mode SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = gFanMode;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gAdminBootOff != 0) return EPERM;
    if (val < 0 || val > 3) return EINVAL;
    if (!gMailboxLock || !gLock) return ENXIO;

    IOLockLock(gMailboxLock);
    uint8_t *mmios[kMaxDevices];
    int nMmio = 0;
    IOLockLock(gLock);
    for (int i = 0; i < kMaxDevices; i++) {
        LsDRMSlot &sl = gSlots[i];
        if (sl.used && !sl.gone && !sl.readOnly && (!sl.faulted || lsdrm_slot_pci_alive(sl)) && !sl.suspended &&
            sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
            mmios[nMmio++] = (uint8_t *)sl.bar2Map->getVirtualAddress();
        }
    }
    IOLockUnlock(gLock);
    if (nMmio == 0) {
        IOLockUnlock(gMailboxLock);
        return ENXIO;
    }
    int lastRc = 0;
    for (int i = 0; i < nMmio; i++) {
        int rc = ls_gf_set_hw_fan_mode(mmios[i], (uint32_t)val, gFanManualPct);
        if (rc != 0) lastRc = rc;
    }
    if (lastRc == 0) {
        gFanMode = val;
        lsdrm_holdoff_mcu_sensors_locked();
        IOSleep(5);
    }
    IOLockUnlock(gMailboxLock);
    IOLog("LsDRM: sysctl fan_mode=%d pct=%u rc=%d\n", val, gFanManualPct, lastRc);
    return (lastRc == 0) ? 0 : ((lastRc == -2) ? ENOTSUP : EIO);
}

static int lsdrm_sysctl_fan_pct SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    int val = (int)gFanManualPct;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (gAdminBootOff != 0) return EPERM;
    if (val < 20 || val > 100) return EINVAL; /* safety floor 20% via sysctl; <20% requires ioctl ALLOW_LOW */
    gFanManualPct = (uint32_t)val;
    if (gFanMode == 3 && gMailboxLock && gLock) {
        IOLockLock(gMailboxLock);
        uint8_t *mmios[kMaxDevices];
        int nMmio = 0;
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (sl.used && !sl.gone && !sl.readOnly && (!sl.faulted || lsdrm_slot_pci_alive(sl)) && !sl.suspended &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                mmios[nMmio++] = (uint8_t *)sl.bar2Map->getVirtualAddress();
            }
        }
        IOLockUnlock(gLock);
        for (int i = 0; i < nMmio; i++) {
            (void)ls_gf_set_hw_fan_mode(mmios[i], 3u, gFanManualPct);
        }
        if (nMmio > 0) {
            lsdrm_holdoff_mcu_sensors_locked();
            IOSleep(5);
        }
        IOLockUnlock(gMailboxLock);
    }
    return 0;
}

static int lsdrm_sysctl_pvt SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (!kauth_cred_issuser(kauth_cred_get()) || gAdminBootOff != 0) return EPERM;
    char buf[256];
    strlcpy(buf, "unavailable", sizeof(buf));
    if (gMailboxLock && gLock) {
        IOLockLock(gMailboxLock);
        uint8_t *mmio = nullptr;
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (sl.used && !sl.gone && !sl.readOnly && !sl.faulted && !sl.suspended &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinMmioLen) {
                mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
                break;
            }
        }
        IOLockUnlock(gLock);
        if (mmio) {
            uint32_t lvt[6], ulvt[6], svt[6];
            int rc = ls_gf_query_hw_pvt18(mmio, lvt, ulvt, svt);
            if (rc == 0) {
                snprintf(buf, sizeof(buf),
                         "lvt=%u,%u,%u,%u,%u,%u ulvt=%u,%u,%u,%u,%u,%u svt=%u,%u,%u,%u,%u,%u",
                         lvt[0], lvt[1], lvt[2], lvt[3], lvt[4], lvt[5],
                         ulvt[0], ulvt[1], ulvt[2], ulvt[3], ulvt[4], ulvt[5],
                         svt[0], svt[1], svt[2], svt[3], svt[4], svt[5]);
            } else {
                snprintf(buf, sizeof(buf), "error=%d", rc);
            }
        }
        IOLockUnlock(gMailboxLock);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

static int lsdrm_sysctl_spi_id SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (!kauth_cred_issuser(kauth_cred_get()) || gAdminBootOff != 0) return EPERM;
    char buf[64];
    strlcpy(buf, "unavailable", sizeof(buf));
    if (gMailboxLock && gLock) {
        IOLockLock(gMailboxLock);
        uint8_t *mmio = nullptr;
        IOLockLock(gLock);
        for (int i = 0; i < kMaxDevices; i++) {
            LsDRMSlot &sl = gSlots[i];
            if (sl.used && !sl.gone && !sl.readOnly && !sl.faulted && !sl.suspended &&
                sl.bar2Map && sl.bar2Map->getLength() >= kMinSpiMmioLen) {
                mmio = (uint8_t *)sl.bar2Map->getVirtualAddress();
                break;
            }
        }
        IOLockUnlock(gLock);
        if (mmio) {
            uint32_t jid = 0u;
            int rc = ls_gf_spi_read_jedec_id(mmio, &jid);
            if (rc == 0) {
                snprintf(buf, sizeof(buf), "0x%08x", jid);
            } else {
                snprintf(buf, sizeof(buf), "error=%d", rc);
            }
        }
        IOLockUnlock(gMailboxLock);
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

SYSCTL_PROC(_debug, OID_AUTO, lsdrm_disabled,      CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_disabled, "I", "Soft-disable 7G100 for new clients & drop clocks to idle (0=active, 1=disabled)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_fault_breaker, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_fault_breaker, "I", "7G100 fault circuit breaker mode (0=off, 1=auto single-GPU safe default, 2=strict offline on reset_storm; -lsnofaultbreaker locks OFF)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_single_gpu,    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_single_gpu, "I", "1 when no non-Lisuan PCI GPU drives an online IODisplay (live; reset_storm keeps display online & evicts storm VM)");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_storm_evictions, CTLFLAG_RD | CTLFLAG_LOCKED, &gStormEvictions, 0, "Cumulative single-GPU reset_storm targeted VM evictions");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_mhb_last,      CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_mhb_last, "A", "Last MHB/PHB page-fault / Cl_illegal summary (gpuva, eng, procid)");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_faulted,       CTLFLAG_RD | CTLFLAG_LOCKED, &gGpuFaulted, 0, "1 when 7G100 fatal-fault circuit breaker has quarantined GPU offline");
SYSCTL_UINT(_debug, OID_AUTO, lsdrm_fault_trips,   CTLFLAG_RD | CTLFLAG_LOCKED, &gFaultTrips, 0, "Cumulative 7G100 fatal-fault circuit breaker trips");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_fault_reason,  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_fault_reason, "A", "Reason for last 7G100 fatal-fault circuit breaker trip");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_fault_clear,   CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_fault_clear, "I", "Write 1 to clear 7G100 fault circuit breaker offline state");
SYSCTL_INT (_debug, OID_AUTO, lsdrm_verbose,       CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, &gLsDrmVerbose, 0, "LsDRM verbose kernel logging (0=errors/warnings only default, 1=full; -lsverbose sets 1 at boot)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_vram_bestfit,      CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_vram_bestfit, "I",  "Enable 1.3.63 Scheme B Top-Down/Bottom-Up Best-Fit VRAM allocator (1=default ON; -lsbestfitoff locks OFF)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_vram_sg,           CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_vram_sg,      "I",  "Enable 1.3.63 Scheme C 64K multi-extent Scatter-Gather High VRAM (1=default ON; -lsvramsgoff locks OFF)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sg_bos,            CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 38, lsdrm_sysctl_stat,         "IU", "LsDRM cumulative High-VRAM BOs/shared_surfs allocated via 64K Scatter-Gather");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sg_active,         CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 39, lsdrm_sysctl_stat,         "IU", "LsDRM currently active High-VRAM BOs/shared_surfs backed by 64K Scatter-Gather");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_sg_extents,        CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 40, lsdrm_sysctl_stat,         "IU", "LsDRM live physical High-VRAM extents owned by active 64K Scatter-Gather BOs");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_invis_max_free_mb, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 41, lsdrm_sysctl_stat,         "IU", "LsDRM largest single contiguous free span in High VRAM (MiB)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_epoch_stales,      CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 42, lsdrm_sysctl_stat,         "IU", "LsDRM 1.3.65 opt-in post-reset/S3 stale LS_GF_CS rejections (-ESTALE)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_fan_mode,          CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_fan_mode,     "I",  "7G100 MCU fan policy (0=AggrAuto, 1=QuietAuto, 2=Full100, 3=Manual; -lsadminoff disables)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_fan_pct,           CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0,  lsdrm_sysctl_fan_pct,      "I",  "7G100 MCU manual fan speed % (20..100, active when lsdrm_fan_mode=3)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_pvt,               CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_pvt,        "A",  "7G100 on-demand 18-ch PVT ring oscillators (root-only, MCU 0x00080302)");
SYSCTL_PROC(_debug, OID_AUTO, lsdrm_spi_id,            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, nullptr, 0, lsdrm_sysctl_spi_id,     "A",  "7G100 read-only SPI NOR Flash JEDEC ID probe (root-only, BAR2+0x271000 opcode 0x9F)");

static bool gSysctlRegistered = false;

extern "C" kern_return_t lsdrm_kmod_start(kmod_info_t *, void *) {
    if (version_major != 24 && version_major != 25) return KERN_FAILURE;
    if (PE_parse_boot_argn("-lsverbose", nullptr, 0)) gLsDrmVerbose = 1;
    if (PE_parse_boot_argn("-lsadminoff", nullptr, 0)) gAdminBootOff = 1;
    if (PE_parse_boot_argn("-lsnofaultbreaker", nullptr, 0)) {
        gFaultBreakerBootOff = 1;
        gFaultBreakerEnabled = 0;
    }
    if (PE_parse_boot_argn("-lsresetdpmsoff", nullptr, 0)) {
        gResetDpmsBootOff = 1;
        gResetDpmsEnabled = 0;
    }
    if (PE_parse_boot_argn("-lss3wired", nullptr, 0)) {
        gS3PageableEnabled = 0;
    } else if (PE_parse_boot_argn("-lss3pageable", nullptr, 0)) {
        gS3PageableEnabled = 1;
    } else {
        int pgFlag = 1;
        if (PE_parse_boot_argn("lss3pageable", &pgFlag, sizeof pgFlag)) {
            gS3PageableEnabled = (pgFlag != 0) ? 1 : 0;
        }
    }
    gLock = IOLockAlloc();
    gMailboxLock = IOLockAlloc();
    gVpuDecLock = IOLockAlloc();
    gVpuEncLock = IOLockAlloc();
    gFenceWaitLock = IOLockAlloc();
    if (!gLock || !gMailboxLock || !gVpuDecLock || !gVpuEncLock || !gFenceWaitLock) {
        if (gFenceWaitLock) { IOLockFree(gFenceWaitLock); gFenceWaitLock = nullptr; }
        if (gVpuEncLock)    { IOLockFree(gVpuEncLock);    gVpuEncLock = nullptr; }
        if (gVpuDecLock)    { IOLockFree(gVpuDecLock);    gVpuDecLock = nullptr; }
        if (gMailboxLock)   { IOLockFree(gMailboxLock);   gMailboxLock = nullptr; }
        if (gLock)          { IOLockFree(gLock);          gLock = nullptr; }
        return KERN_FAILURE;
    }
    ls_hw_ops ops = { k_mmio_r32, k_mmio_w32, k_zalloc, k_zfree, k_msleep, k_udelay };
    ls_render_bind_ops(&ops);
    gMajor = cdevsw_add(-1, &gCdevsw);
    if (gMajor < 0) {
        IOLockFree(gFenceWaitLock); gFenceWaitLock = nullptr;
        IOLockFree(gVpuEncLock);    gVpuEncLock = nullptr;
        IOLockFree(gVpuDecLock);    gVpuDecLock = nullptr;
        IOLockFree(gMailboxLock);   gMailboxLock = nullptr;
        IOLockFree(gLock);          gLock = nullptr;
        LSDRM_ERR("cdevsw_add failed");
        return KERN_FAILURE;
    }
    if (!gSysctlRegistered) {
        sysctl_register_oid(&sysctl__debug_lsdrm_bos);
        sysctl_register_oid(&sysctl__debug_lsdrm_vms);
        sysctl_register_oid(&sysctl__debug_lsdrm_pt_l2);
        sysctl_register_oid(&sysctl__debug_lsdrm_pt_free);
        sysctl_register_oid(&sysctl__debug_lsdrm_vram_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_invis_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_invis_spans);
        sysctl_register_oid(&sysctl__debug_lsdrm_umaps);
        sysctl_register_oid(&sysctl__debug_lsdrm_ring_busy);
        sysctl_register_oid(&sysctl__debug_lsdrm_submits);
        sysctl_register_oid(&sysctl__debug_lsdrm_shared_surfs);
        sysctl_register_oid(&sysctl__debug_lsdrm_shared_surf_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_shared_orphan_cnt);
        sysctl_register_oid(&sysctl__debug_lsdrm_shared_orphan_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_orphan_unpins);
        sysctl_register_oid(&sysctl__debug_lsdrm_orphan_reclaim_hi_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_orphan_hi_skips);
        sysctl_register_oid(&sysctl__debug_lsdrm_ring_waits);
        sysctl_register_oid(&sysctl__debug_lsdrm_kcmd_waits);
        sysctl_register_oid(&sysctl__debug_lsdrm_procid_waits);
        sysctl_register_oid(&sysctl__debug_lsdrm_syncobjs);
        sysctl_register_oid(&sysctl__debug_lsdrm_sched_throttles);
        sysctl_register_oid(&sysctl__debug_lsdrm_sched_ws_yields);
        sysctl_register_oid(&sysctl__debug_lsdrm_sched_prio);
        sysctl_register_oid(&sysctl__debug_lsdrm_hw_limit);
        sysctl_register_oid(&sysctl__debug_lsdrm_ws_app_cap);
        sysctl_register_oid(&sysctl__debug_lsdrm_surfshare);
        sysctl_register_oid(&sysctl__debug_lsdrm_surfshare_tiled);
        sysctl_register_oid(&sysctl__debug_lsdrm_pageoffs);
        sysctl_register_oid(&sysctl__debug_lsdrm_pageoffs_tiled);
        sysctl_register_oid(&sysctl__debug_lsdrm_unpins);
        sysctl_register_oid(&sysctl__debug_lsdrm_fastwait);
        sysctl_register_oid(&sysctl__debug_lsdrm_wait_spin);
        sysctl_register_oid(&sysctl__debug_lsdrm_wait_us);
        sysctl_register_oid(&sysctl__debug_lsdrm_wait_ms);
        sysctl_register_oid(&sysctl__debug_lsdrm_syncobj_wait);
        sysctl_register_oid(&sysctl__debug_lsdrm_syncobj_waits);
        sysctl_register_oid(&sysctl__debug_lsdrm_syncobj_timeouts);
        sysctl_register_oid(&sysctl__debug_lsdrm_zerocopy);
        sysctl_register_oid(&sysctl__debug_lsdrm_zc_blits);
        sysctl_register_oid(&sysctl__debug_lsdrm_zc_blits_tiled);
        sysctl_register_oid(&sysctl__debug_lsdrm_zc_seed_drops);
        sysctl_register_oid(&sysctl__debug_lsdrm_zc_unpublishes);
        sysctl_register_oid(&sysctl__debug_lsdrm_gce_blit);
        sysctl_register_oid(&sysctl__debug_lsdrm_gce_blits);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_enable);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_allocs);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_active);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_cells_used);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_clears);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_fails);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_probe_addr);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_probe_gl2);
        sysctl_register_oid(&sysctl__debug_lsdrm_cf_probe);
        sysctl_register_oid(&sysctl__debug_lsdrm_mmio_addr);
        sysctl_register_oid(&sysctl__debug_lsdrm_mmio_dump);
        sysctl_register_oid(&sysctl__debug_lsdrm_pci_diag);
        sysctl_register_oid(&sysctl__debug_lsdrm_s3_invis);
        sysctl_register_oid(&sysctl__debug_lsdrm_s3_pageable);
        sysctl_register_oid(&sysctl__debug_lsdrm_huge_page);
        sysctl_register_oid(&sysctl__debug_lsdrm_pt_l2_64k);
        sysctl_register_oid(&sysctl__debug_lsdrm_huge_bos);
        sysctl_register_oid(&sysctl__debug_lsdrm_huge_active);
        sysctl_register_oid(&sysctl__debug_lsdrm_pub_cache_hits);
        sysctl_register_oid(&sysctl__debug_lsdrm_pub_cache_misses);
        sysctl_register_oid(&sysctl__debug_lsdrm_pub_cache_invs);
        sysctl_register_oid(&sysctl__debug_lsdrm_gpu_reset);
        sysctl_register_oid(&sysctl__debug_lsdrm_auto_reset);
        sysctl_register_oid(&sysctl__debug_lsdrm_reset_dpms);
        sysctl_register_oid(&sysctl__debug_lsdrm_reset_count);
        sysctl_register_oid(&sysctl__debug_lsdrm_wake_count);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_vdec0);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_vdec1);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_venc0);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_cutree);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_dec_asic);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_enc_asic);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_dec_jobs);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_enc_jobs);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_fastwait);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_wait_spin);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_wait_us);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_wait_ms);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_parallel);
        sysctl_register_oid(&sysctl__debug_lsdrm_vpu_err_resets);
        sysctl_register_oid(&sysctl__debug_lsdrm_sensors);
        sysctl_register_oid(&sysctl__debug_lsdrm_mcu_info);
        sysctl_register_oid(&sysctl__debug_lsdrm_boost_cap);
        sysctl_register_oid(&sysctl__debug_lsdrm_boost);
        sysctl_register_oid(&sysctl__debug_lsdrm_auto_boost);
        sysctl_register_oid(&sysctl__debug_lsdrm_boost_active);
        sysctl_register_oid(&sysctl__debug_lsdrm_auto_boost_switches);
        sysctl_register_oid(&sysctl__debug_lsdrm_boost_max_temp_c);
        sysctl_register_oid(&sysctl__debug_lsdrm_boost_therm_throttles);
        sysctl_register_oid(&sysctl__debug_lsdrm_compute_timeout_ms);
        sysctl_register_oid(&sysctl__debug_lsdrm_ban_enable);
        sysctl_register_oid(&sysctl__debug_lsdrm_ban_threshold);
        sysctl_register_oid(&sysctl__debug_lsdrm_banned_vms);
        sysctl_register_oid(&sysctl__debug_lsdrm_banned_rejects);
        sysctl_register_oid(&sysctl__debug_lsdrm_last_guilty);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_wait);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_spin_us);
        sysctl_register_oid(&sysctl__debug_lsdrm_msi_vecs);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_active);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_count);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_phb);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_spurious);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_storm);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_misc);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_misc_spurious);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_misc_storm);
        sysctl_register_oid(&sysctl__debug_lsdrm_mhb_pf);
        sysctl_register_oid(&sysctl__debug_lsdrm_mhb_cl_ill);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_therm);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_dpe);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_dpe_vsync);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_dpe_hpd);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_dpe_sink);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_dpe_detail);
        sysctl_register_oid(&sysctl__debug_lsdrm_irq_dpe_en);
        sysctl_register_oid(&sysctl__debug_lsdrm_wait_irq);
        sysctl_register_oid(&sysctl__debug_lsdrm_wait_irq_wakes);
        sysctl_register_oid(&sysctl__debug_lsdrm_wait_irq_tmo);
        sysctl_register_oid(&sysctl__debug_lsdrm_cg);
        sysctl_register_oid(&sysctl__debug_lsdrm_cg_regs);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_en);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_reserve_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_cnt);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_restore_cnt);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_active_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_evict_fails);
        sysctl_register_oid(&sysctl__debug_lsdrm_disabled);
        sysctl_register_oid(&sysctl__debug_lsdrm_fault_breaker);
        sysctl_register_oid(&sysctl__debug_lsdrm_single_gpu);
        sysctl_register_oid(&sysctl__debug_lsdrm_storm_evictions);
        sysctl_register_oid(&sysctl__debug_lsdrm_mhb_last);
        sysctl_register_oid(&sysctl__debug_lsdrm_faulted);
        sysctl_register_oid(&sysctl__debug_lsdrm_fault_trips);
        sysctl_register_oid(&sysctl__debug_lsdrm_fault_reason);
        sysctl_register_oid(&sysctl__debug_lsdrm_fault_clear);
        sysctl_register_oid(&sysctl__debug_lsdrm_verbose);
        sysctl_register_oid(&sysctl__debug_lsdrm_vram_bestfit);
        sysctl_register_oid(&sysctl__debug_lsdrm_vram_sg);
        sysctl_register_oid(&sysctl__debug_lsdrm_sg_bos);
        sysctl_register_oid(&sysctl__debug_lsdrm_sg_active);
        sysctl_register_oid(&sysctl__debug_lsdrm_sg_extents);
        sysctl_register_oid(&sysctl__debug_lsdrm_invis_max_free_mb);
        sysctl_register_oid(&sysctl__debug_lsdrm_epoch_stales);
        sysctl_register_oid(&sysctl__debug_lsdrm_fan_mode);
        sysctl_register_oid(&sysctl__debug_lsdrm_fan_pct);
        sysctl_register_oid(&sysctl__debug_lsdrm_pvt);
        sysctl_register_oid(&sysctl__debug_lsdrm_spi_id);
        gSysctlRegistered = true;
    }
    LSDRM_LOG("loaded (1.3.72 UnifiedMcuCache2100ms+SramSync + SingleGPU-ResetFailed-DisplayKeepAlive+Ring0AdvGrace + AdminBar2Ro6Win + PrimaryPciClassGuard + M2-AdminBridge(card0+root+Fan+PVT18+SpiRO,-lsadminoff=%d) + LiveIODisplaySingleGPU + All15PciIDs+McuInfoMR8 + SingleGPU-ResetStorm-Evict+MhbLast + ResetDualQuiesce(FB+Audio+IrqFilter) + EpochStaleGate + ResetVBlankDPMS+Ring0Liveness(dpms=%d,-lsresetdpmsoff=%d) + VramBestFit=%d(-lsbestfitoff=%d)+VramSG64K=%d(-lsvramsgoff=%d)+WSScanoutContigGuard + ComputeWatchdog(tmo=%ums)+AutoBoostThermGuard(maxT=%uC) + FaultSyncSat+SyncobjFaultFastFail + BoostCapProbe + StatFastPath + OrphanReclaim-Watermark(hi=%uMB)+ScanoutGuard + DualGPU-Disable+FaultBreaker(en=%d,-lsnofaultbreaker=%d) + PT-Arena-64MiB+L2Hash+4KSysMemVA + Ring1-GCE-Eviction+CF evict_en=%d(res=%uMB,-lsevictoff=%d) + GPU-Mark-FastPath + Auto-MCU-Boost auto_boost=%d + VPU-MHBFlush+SysMem64K + LockFree-TiledScanout+WSAppCap ws_app_cap=%u + MSI-IrqSpinUs irq_spin_us=%u + Tiled-Shared-Scanout-Detile + S3-Pageable=%d + DPE-VSync/HPD-Default-ON + -lsverbose-silent + VPU-LockSplit+SubMsFastWait vpu_fastwait=%d + SurfShare-Default-ON surfshare=%d(tiled=%d,-lssurfshareoff=%d) + MSI-2Vec irq_wait=%d(-lsnoirq=%d,-lsnomiscirq=%d,dpe_en=%d,-lsnodpeirq=%d) + HW-CG cg=%d(-lscgoff=%d) + guilty-vm-ban=%d(thr=%u) + MCU-boost=%d + 64K-hugepage=%d + hw_limit=%u + CF cf_enable=%d + GCE gce_blit=%d + zerocopy=%d, sched_prio=%d, syncobj_wait=%d, cdev major=%d)",
              gAdminBootOff, gResetDpmsEnabled, gResetDpmsBootOff, gVramBestFitEnabled, gVramBestFitBootOff, gVramSgEnabled, gVramSgBootOff, gComputeTimeoutMs, gBoostMaxTempC, gOrphanReclaimHiMb, gFaultBreakerEnabled, gFaultBreakerBootOff, gEvictEnabled, gEvictReserveMb, gEvictBootOff, gAutoBoostEnabled, gSchedWsAppCap, gIrqSpinUs, gS3PageableEnabled, gVpuFastWaitEnabled, gSurfShareEnabled, gSurfShareTiledEnabled, gSurfShareBootOff, gIrqWaitEnabled, gIrqBootOff, gIrqMiscBootOff, gIrqDpeEnabled, gIrqDpeBootOff, gCgEnabled, gCgBootOff, gBanEnabled, gBanThreshold, gBoostLockEnabled, gHugePageEnabled, gSchedHwLimit, gCfEnabled, gGceBlitEnabled, gZeroCopyEnabled, gSchedPrioEnabled, gSyncobjWaitEnabled, gMajor);
    return KERN_SUCCESS;
}

extern "C" kern_return_t lsdrm_kmod_stop(kmod_info_t *, void *) {
    if (gOpenCount > 0) return KERN_FAILURE;
    for (int i = 0; i < kMaxDevices; i++) {
        if (gSlots[i].used && !gSlots[i].gone) return KERN_FAILURE;
    }
    if (gSysctlRegistered) {
        sysctl_unregister_oid(&sysctl__debug_lsdrm_bos);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vms);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pt_l2);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pt_free);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vram_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_invis_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_invis_spans);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_umaps);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_ring_busy);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_submits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_shared_surfs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_shared_surf_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_shared_orphan_cnt);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_shared_orphan_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_orphan_unpins);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_orphan_reclaim_hi_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_orphan_hi_skips);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_ring_waits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_kcmd_waits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_procid_waits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_syncobjs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sched_throttles);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sched_ws_yields);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sched_prio);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_hw_limit);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_ws_app_cap);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_surfshare);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_surfshare_tiled);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pageoffs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pageoffs_tiled);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_unpins);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fastwait);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wait_spin);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wait_us);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wait_ms);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_syncobj_wait);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_syncobj_waits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_syncobj_timeouts);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_zerocopy);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_zc_blits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_zc_blits_tiled);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_zc_seed_drops);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_zc_unpublishes);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_gce_blit);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_gce_blits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_enable);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_allocs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_active);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_cells_used);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_clears);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_fails);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_probe_addr);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_probe_gl2);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cf_probe);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_mmio_addr);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_mmio_dump);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pci_diag);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_s3_invis);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_s3_pageable);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_huge_page);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pt_l2_64k);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_huge_bos);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_huge_active);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pub_cache_hits);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pub_cache_misses);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pub_cache_invs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_gpu_reset);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_auto_reset);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_reset_dpms);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_reset_count);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wake_count);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_vdec0);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_vdec1);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_venc0);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_cutree);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_dec_asic);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_enc_asic);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_dec_jobs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_enc_jobs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_fastwait);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_wait_spin);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_wait_us);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_wait_ms);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_parallel);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vpu_err_resets);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sensors);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_mcu_info);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_boost_cap);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_boost);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_auto_boost);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_boost_active);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_auto_boost_switches);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_boost_max_temp_c);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_boost_therm_throttles);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_compute_timeout_ms);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_ban_enable);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_ban_threshold);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_banned_vms);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_banned_rejects);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_last_guilty);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_wait);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_spin_us);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_msi_vecs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_active);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_count);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_phb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_spurious);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_storm);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_misc);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_misc_spurious);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_misc_storm);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_mhb_pf);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_mhb_cl_ill);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_therm);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_dpe);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_dpe_vsync);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_dpe_hpd);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_dpe_sink);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_dpe_detail);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_irq_dpe_en);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wait_irq);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wait_irq_wakes);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_wait_irq_tmo);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cg);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_cg_regs);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_en);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_reserve_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_cnt);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_restore_cnt);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_active_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_evict_fails);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_disabled);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fault_breaker);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_single_gpu);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_storm_evictions);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_mhb_last);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_faulted);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fault_trips);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fault_reason);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fault_clear);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_verbose);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vram_bestfit);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_vram_sg);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sg_bos);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sg_active);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_sg_extents);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_invis_max_free_mb);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_epoch_stales);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fan_mode);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_fan_pct);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_pvt);
        sysctl_unregister_oid(&sysctl__debug_lsdrm_spi_id);
        gSysctlRegistered = false;
    }
    if (gMajor >= 0) cdevsw_remove(gMajor, &gCdevsw);
    gMajor = -1;
    if (gFenceWaitLock) { IOLockFree(gFenceWaitLock); gFenceWaitLock = nullptr; }
    if (gVpuEncLock)    { IOLockFree(gVpuEncLock);    gVpuEncLock = nullptr; }
    if (gVpuDecLock)    { IOLockFree(gVpuDecLock);    gVpuDecLock = nullptr; }
    if (gMailboxLock)   { IOLockFree(gMailboxLock);   gMailboxLock = nullptr; }
    if (gLock)          { IOLockFree(gLock);          gLock = nullptr; }
    return KERN_SUCCESS;
}

extern "C" { KMOD_EXPLICIT_DECL(com.lisuan.driver.LsDRM, "1.3.72", lsdrm_kmod_start, lsdrm_kmod_stop) }
