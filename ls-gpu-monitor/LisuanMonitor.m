/*
 * LisuanMonitor.m - Native macOS GPU Monitor & Menu Bar App for Lisuan LX 7G100.
 *
 * Telemetry sources (pure read-only sysctl + IOKit, zero Metal/Vulkan overhead):
 *   - LsDRM.kext v1.2.7+ sysctl "debug.lsdrm_sensors" (MCU mailbox: 6x temp, fan RPM,
 *     power/voltage, 7x module clocks, firmware version, VRAM visible+high, DRM pool stats)
 *   - LsAccel.kext sysctl "debug.lsaccel_gpu_util" (kernel 25 Hz lock-free GPU utilization %)
 *   - LsAccel.kext sysctls "debug.lsaccel_{hwblits,flips,frames_ok}" (live presentation FPS)
 *   - IOKit IOPCIDevice (4c54:5006, cached at startup; zero Metal/Vulkan device initialization)
 */
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "ls_drm_sensors_abi.h"

#define LS_GPU_DISABLED_MARKER "/Library/GPUBundles/ls-gpu-disabled"
#define LS_INSTALLED_ICD_PATH  "/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib"
#define LS_INSTALLED_SCCACHE   "/Library/GPUBundles/nvmtl/sccache"

/* Pure read-only Mach-O header probe (no dlopen, no subprocess, zero Vulkan init) to classify
 * the installed /Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib as Bridge (links libiconv)
 * vs Native (standalone Mach-O ICD). Cached by (mtime, size). */
static const char *detectInstalledIcdTag(void) {
    static time_t sMtime = 0;
    static long   sNsec  = 0;
    static off_t  sSize  = -1;
    static const char *sTag = "None";

    struct stat st;
    if (stat(LS_INSTALLED_ICD_PATH, &st) != 0) {
        sSize = -1;
        sTag  = "None";
        return sTag;
    }
    if (st.st_size == sSize && st.st_mtimespec.tv_sec == sMtime && st.st_mtimespec.tv_nsec == sNsec) {
        return sTag;
    }
    sSize  = st.st_size;
    sMtime = st.st_mtimespec.tv_sec;
    sNsec  = st.st_mtimespec.tv_nsec;
    sTag   = "Native";

    int fd = open(LS_INSTALLED_ICD_PATH, O_RDONLY);
    if (fd < 0) return sTag;
    uint8_t buf[8192];
    ssize_t nr = read(fd, buf, sizeof(buf));
    close(fd);
    if (nr < (ssize_t)sizeof(struct mach_header_64)) return sTag;

    const struct mach_header_64 *mh = (const struct mach_header_64 *)buf;
    if (mh->magic != MH_MAGIC_64) return sTag;
    size_t off = sizeof(struct mach_header_64);
    for (uint32_t i = 0; i < mh->ncmds && off + sizeof(struct load_command) <= (size_t)nr; i++) {
        const struct load_command *lc = (const struct load_command *)(buf + off);
        if (lc->cmdsize < sizeof(struct load_command) || off + lc->cmdsize > (size_t)nr) break;
        if (lc->cmd == LC_LOAD_DYLIB && lc->cmdsize >= sizeof(struct dylib_command)) {
            const struct dylib_command *dc = (const struct dylib_command *)lc;
            uint32_t noff = dc->dylib.name.offset;
            if (noff < lc->cmdsize) {
                const char *name = (const char *)(buf + off + noff);
                size_t maxlen = lc->cmdsize - noff;
                if (memmem(name, maxlen, "libiconv", 8) != NULL) {
                    sTag = "Bridge";
                    break;
                }
            }
        }
        off += lc->cmdsize;
    }
    return sTag;
}

#define HISTORY_LEN 60

/* ---- Theme & Palette (Dark / Light / Follow System) ---- */
typedef NS_ENUM(NSInteger, LisuanThemeMode) {
    LisuanThemeModeSystem = 0,
    LisuanThemeModeDark   = 1,
    LisuanThemeModeLight  = 2,
};

#define LS_PREF_THEME_MODE @"LisuanMonitorThemeMode"

static BOOL gIsDarkTheme = YES;

static BOOL systemIsDarkMode(void) {
    if (NSApp) {
        NSAppearanceName match = [NSApp.effectiveAppearance bestMatchFromAppearancesWithNames:@[
            NSAppearanceNameAqua, NSAppearanceNameDarkAqua
        ]];
        if ([match isEqualToString:NSAppearanceNameDarkAqua]) return YES;
        if ([match isEqualToString:NSAppearanceNameAqua]) return NO;
    }
    NSString *style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
    return (style && [style caseInsensitiveCompare:@"Dark"] == NSOrderedSame);
}

static NSColor *colBG(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.059 green:0.075 blue:0.102 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.945 green:0.953 blue:0.969 alpha:1.0];
}
static NSColor *colCard(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.094 green:0.118 blue:0.161 alpha:1.0]
        : [NSColor colorWithSRGBRed:1.000 green:1.000 blue:1.000 alpha:1.0];
}
static NSColor *colBorder(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.161 green:0.200 blue:0.271 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.847 green:0.875 blue:0.918 alpha:1.0];
}
static NSColor *colWell(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.060 green:0.080 blue:0.110 alpha:0.90]
        : [NSColor colorWithSRGBRed:0.961 green:0.969 blue:0.980 alpha:1.00];
}
static NSColor *colTrack(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.140 green:0.180 blue:0.240 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.886 green:0.910 blue:0.945 alpha:1.0];
}
static NSColor *colRibbonTrack(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.120 green:0.150 blue:0.210 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.906 green:0.925 blue:0.957 alpha:1.0];
}
static NSColor *colSparkGuide(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:1.0 green:1.0 blue:1.0 alpha:0.06]
        : [NSColor colorWithSRGBRed:0.0 green:0.0 blue:0.0 alpha:0.07];
}
static NSColor *colText(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.933 green:0.949 blue:0.976 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.067 green:0.094 blue:0.153 alpha:1.0];
}
static NSColor *colMuted(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.541 green:0.604 blue:0.706 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.369 green:0.416 blue:0.494 alpha:1.0];
}
static NSColor *colCyan(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.220 green:0.741 blue:0.973 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.008 green:0.518 blue:0.780 alpha:1.0];
}
static NSColor *colPurple(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.655 green:0.545 blue:0.980 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.486 green:0.227 blue:0.929 alpha:1.0];
}
static NSColor *colGreen(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.204 green:0.827 blue:0.600 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.020 green:0.588 blue:0.412 alpha:1.0];
}
static NSColor *colAmber(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.961 green:0.620 blue:0.043 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.820 green:0.451 blue:0.020 alpha:1.0];
}
static NSColor *colRed(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.973 green:0.443 blue:0.443 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.863 green:0.149 blue:0.149 alpha:1.0];
}
static NSColor *colBlue(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.376 green:0.647 blue:0.980 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.145 green:0.388 blue:0.922 alpha:1.0];
}
static NSColor *colPink(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.957 green:0.447 blue:0.714 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.859 green:0.153 blue:0.467 alpha:1.0];
}

/* Semantic capsule & banner surfaces */
static NSColor *colPillNeutralBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.16 green:0.19 blue:0.25 alpha:0.95]
        : [NSColor colorWithSRGBRed:0.91 green:0.93 blue:0.96 alpha:1.00];
}
static NSColor *colPillSubtleBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.13 green:0.16 blue:0.22 alpha:0.90]
        : [NSColor colorWithSRGBRed:0.93 green:0.95 blue:0.98 alpha:1.00];
}
static NSColor *colPillNeutralBorder(void) {
    return gIsDarkTheme
        ? [NSColor colorWithWhite:0.32 alpha:0.75]
        : [NSColor colorWithSRGBRed:0.76 green:0.80 blue:0.87 alpha:1.00];
}
static NSColor *colPillNeutralFg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithWhite:0.78 alpha:1.0]
        : [NSColor colorWithSRGBRed:0.22 green:0.27 blue:0.35 alpha:1.0];
}
static NSColor *colPillCyanBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.06 green:0.22 blue:0.28 alpha:0.95]
        : [NSColor colorWithSRGBRed:0.88 green:0.96 blue:1.00 alpha:1.00];
}
static NSColor *colPillAmberBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.30 green:0.19 blue:0.04 alpha:0.98]
        : [NSColor colorWithSRGBRed:1.00 green:0.95 blue:0.84 alpha:1.00];
}
static NSColor *colPillGreenBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.06 green:0.26 blue:0.18 alpha:0.96]
        : [NSColor colorWithSRGBRed:0.86 green:0.98 blue:0.93 alpha:1.00];
}
static NSColor *colPillRedBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.32 green:0.10 blue:0.10 alpha:0.95]
        : [NSColor colorWithSRGBRed:1.00 green:0.91 blue:0.91 alpha:1.00];
}
static NSColor *colPillRedSoftBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.24 green:0.11 blue:0.13 alpha:0.95]
        : [NSColor colorWithSRGBRed:1.00 green:0.93 blue:0.93 alpha:1.00];
}
static NSColor *colPillRedSoftFg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.98 green:0.65 blue:0.65 alpha:1.0]
        : colRed();
}
static NSColor *colBannerWarnBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.25 green:0.17 blue:0.04 alpha:0.90]
        : [NSColor colorWithSRGBRed:1.00 green:0.96 blue:0.86 alpha:1.00];
}
static NSColor *colBannerFaultBg(void) {
    return gIsDarkTheme
        ? [NSColor colorWithSRGBRed:0.30 green:0.09 blue:0.10 alpha:0.92]
        : [NSColor colorWithSRGBRed:1.00 green:0.91 blue:0.91 alpha:1.00];
}

static NSColor *colorForTemp(double t) {
    if (t <= 0 || t >= 125.0) return colMuted();
    if (t < 60)  return colGreen();
    if (t < 78)  return colAmber();
    return colRed();
}

/* ---- Snapshot Model ---- */
typedef struct {
    BOOL hasSensors;
    ls_drm_sensors_v1 s;
    BOOL hasBoostCapSysctl;
    BOOL boostSupported;
    BOOL hasBoost;
    BOOL boostOn;
    BOOL hasAutoBoost;
    BOOL autoBoostOn;
    BOOL boostActive;
    uint32_t autoBoostSwitches;

    /* Ring0 25 Hz busy % & submit rate */
    double gpuUtilPct;
    double jobsPerSec;
    BOOL   hasUtil;

    /* LsAccel presentation telemetry */
    BOOL     hasAccel;
    uint64_t accelBlits;
    uint64_t accelFlips;
    uint64_t accelFramesOk;
    double   blitFps;
    double   flipFps;

    /* IOKit GPU identity & PCIe fallback / supplement (zero Metal init) */
    char     gpuModelName[128];
    char     pciPath[64];
    uint32_t pciVendor;
    uint32_t pciDevice;
    uint64_t pciVramBytes;

    /* Dual-GPU & Fault Containment state */
    BOOL     hasOtherGpu;
    char     otherGpuName[128];
    int      otherOnlineDisplays;
    BOOL     hasDisableCtl;
    BOOL     drmDisabled;
    BOOL     fbDisabled;
    BOOL     markerDisabled;
    BOOL     gpuDisabled;
    BOOL     gpuFaulted;
    uint32_t faultTrips;
    char     faultReason[64];

    /* Extended VRAM partition / CF / HugePage / Eviction telemetry */
    BOOL     hasExtVram;
    uint32_t ptL2Huge64k;
    uint32_t cfEnable;
    uint32_t cfActive;
    uint32_t cfCellsUsed;
    uint32_t hugeActive;
    uint32_t evictEn;
    uint32_t evictReserveMb;
    uint32_t evictCnt;
    uint32_t evictTotalMb;
    uint32_t evictActiveMb;
    uint32_t evictRestoreCnt;
    uint32_t evictFails;
    uint32_t mhbPf;

    /* Driver health, VPU, GCE/Zero-Copy, Display/IRQ & DHI Underflow telemetry (v1.0.7) */
    BOOL     hasHealth;
    uint32_t mhbClIll;
    uint32_t resetCount;
    char     lastGuilty[64];
    uint64_t syncobjTimeouts;
    uint64_t vpuErrResets;
    uint64_t flipWaitTimeouts;
    uint64_t surfGpuTimeouts;

    BOOL     hasUnderflow;
    uint32_t underflowRaw;
    uint64_t underflowCnt;
    char     underflowDetail[256];

    uint64_t vpuDecJobs;
    uint64_t vpuEncJobs;
    double   vpuDecRate;
    double   vpuEncRate;

    uint64_t gceBlits;
    double   gceBlitRate;
    uint64_t zcBlits;
    uint64_t zcBlitsTiled;
    uint64_t pageoffs;

    uint32_t msiVecs;
    uint32_t irqActive;
    uint64_t irqCount;
    double   irqRate;
    uint64_t hwVblCnt;
    double   hwVblHz;
    BOOL     hasHwVbl;
    uint32_t hwCursorOn;
    uint32_t vrrOn;
    uint32_t hdrActive;
    uint32_t audioMask;
    uint32_t connMask;

    uint64_t schedThrottles;
    uint64_t schedWsYields;
} GpuSnapshot;

/* ---- Dynamic Physical VRAM Partition Layout (mirrors ls_render_core.c:2574-2625) ---- */
typedef struct {
    uint64_t totalBytes;
    uint64_t visualBytes;
    uint32_t mhbNum;

    uint64_t gopBase,  gopSize;
    uint64_t ptBase,   ptSize;
    uint64_t bar0Base, bar0Size;
    uint64_t cfBase,   cfSize;
    uint64_t cfLogicalBytes;
    uint32_t cfSlotTotal;
    uint64_t highBase, highSize;
    uint64_t gapBase,  gapSize;
} VramLayout;

static uint64_t alignUp64(uint64_t v, uint64_t a) {
    return (v + (a - 1ULL)) & ~(a - 1ULL);
}

static VramLayout computeVramLayout(uint64_t totalBytes, uint64_t visualBytes, uint32_t mhbNum) {
    VramLayout L;
    memset(&L, 0, sizeof(L));
    uint64_t vramTotal = totalBytes ? totalBytes : (12ULL << 30);
    uint64_t visBytes  = visualBytes ? visualBytes : (256ULL << 20);
    uint32_t mhb       = mhbNum ? mhbNum : 6u;

    uint64_t low = 128ULL << 20;
    uint64_t ptBytes = 64ULL << 20;
    if (low + ptBytes + (16ULL << 20) > visBytes) {
        if (visBytes > low + (16ULL << 20)) {
            ptBytes = (visBytes - low - (16ULL << 20)) & ~((64ULL << 10) - 1ULL);
        } else {
            low = 0;
            if (ptBytes >= visBytes) ptBytes = (visBytes / 2ULL) & ~((64ULL << 10) - 1ULL);
        }
    }
    uint64_t boBase = low + ptBytes;

    uint64_t cfSz = (mhb >= 5u) ? (64ULL << 20) : (mhb == 4u) ? (32ULL << 20)
                  : (mhb == 3u) ? (16ULL << 20) : (8ULL << 20);
    uint32_t cfCellSz = (mhb >= 3u) ? 256u : 128u;

    uint64_t gapSz = 0ULL;
    if (mhb == 6u) {
        gapSz = (((vramTotal * 4ULL / (22ULL * 6ULL)) >> 20) + 1ULL) << 20;
    } else if (mhb == 3u) {
        gapSz = (((vramTotal / (43ULL * 3ULL)) >> 20) + 1ULL) << 20;
    }
    uint64_t usableTop  = (vramTotal > gapSz) ? (vramTotal - gapSz) : vramTotal;
    uint64_t cfOff      = alignUp64(visBytes, 8ULL << 20);
    uint64_t clPhysEnd  = (mhb == 6u)
                        ? (((cfOff + cfSz) * 22ULL + 20ULL) / 21ULL)
                        : (cfOff + cfSz + (cfSz >> 2));
    uint64_t invisStart = alignUp64(clPhysEnd, 8ULL << 20);

    L.totalBytes     = vramTotal;
    L.visualBytes    = visBytes;
    L.mhbNum         = mhb;
    L.gopBase        = 0;
    L.gopSize        = low;
    L.ptBase         = low;
    L.ptSize         = ptBytes;
    L.bar0Base       = boBase;
    L.bar0Size       = (visBytes > boBase) ? (visBytes - boBase) : 0;
    L.cfLogicalBytes = cfSz;
    L.cfSlotTotal    = (uint32_t)(cfSz / (uint64_t)cfCellSz);
    if (usableTop > invisStart) {
        L.cfBase   = cfOff;
        L.cfSize   = invisStart - cfOff;
        L.highBase = invisStart;
        L.highSize = usableTop - invisStart;
    }
    L.gapBase = usableTop;
    L.gapSize = gapSz;
    return L;
}

static NSString *fmtHexAddr(uint64_t addr) {
    if (addr > 0xFFFFFFFFULL) {
        return [NSString stringWithFormat:@"0x%llX_%05llX",
                (unsigned long long)(addr >> 20),
                (unsigned long long)(addr & 0xFFFFFULL)];
    }
    return [NSString stringWithFormat:@"0x%04llX_%04llX",
            (unsigned long long)((addr >> 16) & 0xFFFFULL),
            (unsigned long long)(addr & 0xFFFFULL)];
}

static NSString *fmtCompactBytes(uint64_t bytes) {
    double mib = (double)bytes / (1024.0 * 1024.0);
    if (mib >= 1024.0) {
        return [NSString stringWithFormat:@"%.2fG", mib / 1024.0];
    }
    return [NSString stringWithFormat:@"%.0fM", mib];
}

static NSString *fmtCompactCount(uint64_t n) {
    if (n >= 1000000ULL) {
        return [NSString stringWithFormat:@"%.2fM", (double)n / 1000000.0];
    }
    if (n >= 1000ULL) {
        return [NSString stringWithFormat:@"%.1fk", (double)n / 1000.0];
    }
    return [NSString stringWithFormat:@"%llu", (unsigned long long)n];
}

/* Safe read-only subprocess capture with hard timeout so diagnostics can never hang the UI. */
static NSString *runReadOnlyCommand(NSString *execPath, NSArray<NSString *> *args, double timeoutSec) {
    @autoreleasepool {
        if (!execPath || access(execPath.UTF8String, X_OK) != 0) return @"";
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:execPath];
        task.arguments = args ?: @[];
        NSPipe *outPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = [NSPipe pipe];

        __block NSMutableData *collected = [NSMutableData data];
        dispatch_semaphore_t readDone = dispatch_semaphore_create(0);
        dispatch_semaphore_t exitDone = dispatch_semaphore_create(0);
        task.terminationHandler = ^(NSTask *t) {
            (void)t;
            dispatch_semaphore_signal(exitDone);
        };

        NSError *launchErr = nil;
        if (![task launchAndReturnError:&launchErr]) {
            return @"";
        }
        NSFileHandle *rh = outPipe.fileHandleForReading;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            NSData *d = [rh readDataToEndOfFile];
            if (d.length > 0) {
                /* Cap output to 512 KiB so pathological output cannot spike memory */
                NSUInteger keep = d.length > (512 * 1024) ? (512 * 1024) : d.length;
                [collected appendBytes:d.bytes length:keep];
            }
            dispatch_semaphore_signal(readDone);
        });

        int64_t ns = (int64_t)(timeoutSec * (double)NSEC_PER_SEC);
        if (dispatch_semaphore_wait(exitDone, dispatch_time(DISPATCH_TIME_NOW, ns)) != 0) {
            [task terminate];
            dispatch_semaphore_wait(exitDone, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)));
        }
        dispatch_semaphore_wait(readDone, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.5 * NSEC_PER_SEC)));
        NSString *str = [[NSString alloc] initWithData:collected encoding:NSUTF8StringEncoding];
        return str ?: @"";
    }
}

static NSString *extractUnderflowField(const char *detail) {
    if (!detail || !detail[0]) return @"--";
    const char *p = strstr(detail, "uf=");
    if (!p) return @"--";
    p += 3;
    const char *end = strchr(p, ' ');
    size_t len = end ? (size_t)(end - p) : strlen(p);
    if (len == 0) return @"--";
    return [[NSString alloc] initWithBytes:p length:len encoding:NSUTF8StringEncoding] ?: @"--";
}

static BOOL readSysctlU32(const char *name, uint32_t *out) {
    uint32_t v = 0;
    size_t len = sizeof(v);
    if (sysctlbyname(name, &v, &len, NULL, 0) == 0 && len == sizeof(v)) {
        *out = v;
        return YES;
    }
    return NO;
}

static BOOL readSysctlString(const char *name, char *buf, size_t bufLen) {
    if (!buf || bufLen == 0) return NO;
    size_t len = bufLen - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0) {
        if (len >= bufLen) len = bufLen - 1;
        buf[len] = '\0';
        return YES;
    }
    buf[0] = '\0';
    return NO;
}

static void readCFModelString(io_object_t obj, char *dst, size_t dstLen) {
    if (!dst || dstLen == 0) return;
    dst[0] = '\0';
    CFTypeRef mod = IORegistryEntryCreateCFProperty(obj, CFSTR("model"), kCFAllocatorDefault, 0);
    if (!mod) return;
    if (CFGetTypeID(mod) == CFDataGetTypeID()) {
        CFIndex ml = CFDataGetLength((CFDataRef)mod);
        if (ml > 0) {
            size_t copyLen = (size_t)ml;
            if (copyLen >= dstLen) copyLen = dstLen - 1;
            memcpy(dst, CFDataGetBytePtr((CFDataRef)mod), copyLen);
            dst[copyLen] = '\0';
        }
    } else if (CFGetTypeID(mod) == CFStringGetTypeID()) {
        CFStringGetCString((CFStringRef)mod, dst, (CFIndex)dstLen, kCFStringEncodingUTF8);
    }
    CFRelease(mod);
}

static int countNonLisuanOnlineDisplays(void) {
    int count = 0;
    CFMutableDictionaryRef matching = IOServiceMatching("IOFramebuffer");
    if (!matching) return 0;
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &it) != KERN_SUCCESS) return 0;

    io_object_t fb;
    while ((fb = IOIteratorNext(it)) != 0) {
        if (!IOObjectConformsTo(fb, "LsGopFB") && !IOObjectConformsTo(fb, "IONDRVFramebuffer")) {
            io_iterator_t childIt = 0;
            if (IORegistryEntryGetChildIterator(fb, kIOServicePlane, &childIt) == KERN_SUCCESS) {
                io_object_t child;
                BOOL hasDisp = NO;
                while ((child = IOIteratorNext(childIt)) != 0) {
                    if (IOObjectConformsTo(child, "IODisplayConnect")) {
                        hasDisp = YES;
                    }
                    IOObjectRelease(child);
                    if (hasDisp) break;
                }
                IOObjectRelease(childIt);
                if (hasDisp) count++;
            }
        }
        IOObjectRelease(fb);
    }
    IOObjectRelease(it);
    return count;
}

static BOOL readSysctlU64OrU32(const char *name, uint64_t *out) {
    uint64_t v64 = 0;
    size_t len = sizeof(v64);
    if (sysctlbyname(name, &v64, &len, NULL, 0) == 0) {
        if (len == 8) { *out = v64; return YES; }
        if (len == 4) { *out = (uint32_t)v64; return YES; }
    }
    uint32_t v32 = 0;
    len = sizeof(v32);
    if (sysctlbyname(name, &v32, &len, NULL, 0) == 0 && len == 4) {
        *out = v32;
        return YES;
    }
    return NO;
}

/* Official PCI Device ID -> Lisuan product SKU mapping (LS_Universial64.inf / UMD name table) */
static const char *lisuanOfficialModelForDeviceID(uint32_t vendorId, uint32_t deviceId) {
    if (vendorId != 0x4c54u && vendorId != 0x1fe0u) return NULL;
    switch (deviceId) {
        case 0x5001u: return "Lisuan LX ULTRA";
        case 0x5003u: return "Lisuan LX MAX";
        case 0x5004u: return "Lisuan LX PRO";
        case 0x5005u: return "Lisuan LX LITE";
        case 0x5006u: return "Lisuan LX 7G100";
        case 0x5000u:
        case 0x5002u: return "Lisuan 7G100 Series";
        default:      return NULL;
    }
}

static void formatLisuanOfficialModel(uint32_t vendorId, uint32_t deviceId,
                                      const char *fallback, char *dst, size_t dstLen) {
    if (!dst || dstLen == 0) return;
    const char *official = lisuanOfficialModelForDeviceID(vendorId, deviceId);
    if (official) {
        strlcpy(dst, official, dstLen);
    } else if (fallback && fallback[0]) {
        strlcpy(dst, fallback, dstLen);
    } else if (vendorId != 0u) {
        snprintf(dst, dstLen, "Lisuan 7G100 (%04x:%04x)", vendorId, deviceId);
    } else {
        strlcpy(dst, "Lisuan 7G100 Series", dstLen);
    }
}

static void queryIOKitPCI(GpuSnapshot *snap) {
    snap->pciVendor = 0x4c54;
    snap->pciDevice = 0x5006;
    formatLisuanOfficialModel(snap->pciVendor, snap->pciDevice, NULL,
                              snap->gpuModelName, sizeof(snap->gpuModelName));
    strlcpy(snap->pciPath, "PCIe 4c54:5006", sizeof(snap->pciPath));
    snap->pciVramBytes = 0;
    snap->hasOtherGpu = NO;
    snap->otherGpuName[0] = '\0';

    CFMutableDictionaryRef matching = IOServiceMatching("IOPCIDevice");
    if (!matching) return;
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &it) != KERN_SUCCESS) return;

    io_object_t obj;
    while ((obj = IOIteratorNext(it)) != 0) {
        CFDataRef ven = IORegistryEntryCreateCFProperty(obj, CFSTR("vendor-id"), kCFAllocatorDefault, 0);
        CFDataRef dev = IORegistryEntryCreateCFProperty(obj, CFSTR("device-id"), kCFAllocatorDefault, 0);
        CFDataRef cls = IORegistryEntryCreateCFProperty(obj, CFSTR("class-code"), kCFAllocatorDefault, 0);
        uint32_t v = 0, d = 0, cc = 0;
        if (ven && CFDataGetLength(ven) >= 2) memcpy(&v, CFDataGetBytePtr(ven), 2);
        if (dev && CFDataGetLength(dev) >= 2) memcpy(&d, CFDataGetBytePtr(dev), 2);
        if (cls && CFDataGetLength(cls) >= 3) {
            size_t clen = (size_t)CFDataGetLength(cls);
            memcpy(&cc, CFDataGetBytePtr(cls), clen >= 4 ? 4 : 3);
        }
        if (ven) CFRelease(ven);
        if (dev) CFRelease(dev);
        if (cls) CFRelease(cls);

        if ((v == 0x4c54 || v == 0x1fe0) && ((cc >> 16) & 0xffu) == 0x03u) {
            snap->pciVendor = v;
            snap->pciDevice = d;
            char mname[128] = {0};
            readCFModelString(obj, mname, sizeof(mname));
            formatLisuanOfficialModel(v, d, mname, snap->gpuModelName, sizeof(snap->gpuModelName));
            snprintf(snap->pciPath, sizeof(snap->pciPath), "PCIe %04x:%04x", v, d);
            CFStringRef loc = IORegistryEntryCreateCFProperty(obj, CFSTR("pcidebug"), kCFAllocatorDefault, 0);
            if (loc && CFGetTypeID(loc) == CFStringGetTypeID()) {
                CFStringGetCString(loc, snap->pciPath, sizeof(snap->pciPath), kCFStringEncodingUTF8);
            }
            if (loc) CFRelease(loc);
            CFTypeRef vr = IORegistryEntryCreateCFProperty(obj, CFSTR("VRAM,totalsize"), kCFAllocatorDefault, 0);
            if (vr) {
                if (CFGetTypeID(vr) == CFNumberGetTypeID()) {
                    int64_t val = 0;
                    if (CFNumberGetValue((CFNumberRef)vr, kCFNumberSInt64Type, &val) && val > 0) {
                        snap->pciVramBytes = (uint64_t)val;
                    }
                } else if (CFGetTypeID(vr) == CFDataGetTypeID()) {
                    CFIndex vl = CFDataGetLength((CFDataRef)vr);
                    if (vl == 8) {
                        memcpy(&snap->pciVramBytes, CFDataGetBytePtr((CFDataRef)vr), 8);
                    } else if (vl == 4) {
                        uint32_t v32 = 0;
                        memcpy(&v32, CFDataGetBytePtr((CFDataRef)vr), 4);
                        snap->pciVramBytes = (uint64_t)v32;
                    }
                }
                CFRelease(vr);
            }
        } else if (v != 0 && v != 0xffff && ((cc >> 16) & 0xffu) == 0x03u) {
            snap->hasOtherGpu = YES;
            if (!snap->otherGpuName[0]) {
                readCFModelString(obj, snap->otherGpuName, sizeof(snap->otherGpuName));
                if (!snap->otherGpuName[0]) {
                    const char *vname = (v == 0x1002) ? "AMD Radeon"
                                      : (v == 0x8086) ? "Intel GPU"
                                      : (v == 0x10de) ? "NVIDIA GPU" : "Other GPU";
                    snprintf(snap->otherGpuName, sizeof(snap->otherGpuName), "%s (%04x:%04x)", vname, v, d);
                }
            }
        }
        IOObjectRelease(obj);
    }
    IOObjectRelease(it);
}

/* ---- Sparkline Graph View ---- */
@interface SparklineView : NSView
@property (nonatomic, strong) NSColor *strokeColor;
@property (nonatomic, assign) double maxValue;
- (void)clear;
- (void)pushValue:(double)val;
- (void)pushValue:(double)val redraw:(BOOL)redraw;
@end

@implementation SparklineView {
    double _vals[HISTORY_LEN];
    int    _count;
}
- (instancetype)initWithFrame:(NSRect)frame color:(NSColor *)color maxValue:(double)maxVal {
    self = [super initWithFrame:frame];
    if (self) {
        _strokeColor = color;
        _maxValue = maxVal > 0 ? maxVal : 100.0;
        _count = 0;
        memset(_vals, 0, sizeof(_vals));
    }
    return self;
}
- (void)clear {
    _count = 0;
    memset(_vals, 0, sizeof(_vals));
    [self setNeedsDisplay:YES];
}
- (void)pushValue:(double)val {
    [self pushValue:val redraw:YES];
}
- (void)pushValue:(double)val redraw:(BOOL)redraw {
    if (_count < HISTORY_LEN) {
        _vals[_count++] = val;
    } else {
        memmove(&_vals[0], &_vals[1], sizeof(double) * (HISTORY_LEN - 1));
        _vals[HISTORY_LEN - 1] = val;
    }
    if (redraw) [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    [colWell() setFill];
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:5 yRadius:5];
    [bg fill];

    /* Subtle 50% horizontal guide */
    [colSparkGuide() setStroke];
    NSBezierPath *guide = [NSBezierPath bezierPath];
    [guide moveToPoint:NSMakePoint(2, b.size.height * 0.5)];
    [guide lineToPoint:NSMakePoint(b.size.width - 2, b.size.height * 0.5)];
    [guide setLineWidth:1.0];
    [guide stroke];

    if (_count < 2) return;
    double stepX = (b.size.width - 4.0) / (double)(HISTORY_LEN - 1);
    double startX = 2.0 + (HISTORY_LEN - _count) * stepX;

    NSBezierPath *line = [NSBezierPath bezierPath];
    NSBezierPath *area = [NSBezierPath bezierPath];
    for (int i = 0; i < _count; i++) {
        double ratio = _vals[i] / _maxValue;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        double x = startX + i * stepX;
        double y = 2.0 + ratio * (b.size.height - 6.0);
        if (i == 0) {
            [line moveToPoint:NSMakePoint(x, y)];
            [area moveToPoint:NSMakePoint(x, 2.0)];
            [area lineToPoint:NSMakePoint(x, y)];
        } else {
            [line lineToPoint:NSMakePoint(x, y)];
            [area lineToPoint:NSMakePoint(x, y)];
        }
    }
    double lastX = startX + (_count - 1) * stepX;
    [area lineToPoint:NSMakePoint(lastX, 2.0)];
    [area closePath];

    [[_strokeColor colorWithAlphaComponent:(gIsDarkTheme ? 0.18 : 0.14)] setFill];
    [area fill];

    [_strokeColor setStroke];
    [line setLineWidth:1.6];
    [line setLineJoinStyle:NSLineJoinStyleRound];
    [line stroke];
}
@end

/* ---- Styled Card Container ---- */
@interface CardView : NSView
@end
@implementation CardView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect r = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:r xRadius:10 yRadius:10];
    [colCard() setFill];
    [p fill];
    [colBorder() setStroke];
    [p setLineWidth:1.0];
    [p stroke];
}
@end

/* ---- Progress Bar ---- */
@interface ThinBarView : NSView
@property (nonatomic, assign) double fraction;
@property (nonatomic, strong) NSColor *barColor;
@end
@implementation ThinBarView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    [colTrack() setFill];
    [[NSBezierPath bezierPathWithRoundedRect:b xRadius:3 yRadius:3] fill];
    double f = _fraction < 0 ? 0 : (_fraction > 1 ? 1 : _fraction);
    if (f > 0.001) {
        NSRect fillR = NSMakeRect(0, 0, b.size.width * f, b.size.height);
        [(_barColor ?: colCyan()) setFill];
        [[NSBezierPath bezierPathWithRoundedRect:fillR xRadius:3 yRadius:3] fill];
    }
}
@end

/* ---- Interactive Real-Time Physical VRAM Partition Map View ---- */
@interface VramMapView : NSView
@property (nonatomic, assign) BOOL bar0Zoom;
@property (nonatomic, assign) NSInteger selectedIdx;
@property (nonatomic, assign) NSInteger hoveredIdx;
@property (nonatomic, copy) void (^onSelectionChanged)(void);
- (void)updateWithSnapshot:(const GpuSnapshot *)snap totalBytes:(uint64_t)totalBytes;
- (NSString *)activeDetailText:(NSColor * _Nullable * _Nullable)outColor;
@end

@implementation VramMapView {
    GpuSnapshot     _snap;
    VramLayout      _layout;
    BOOL            _hasData;
    NSRect          _segRects[6];
    NSInteger       _segCount;
    NSTrackingArea *_trackingArea;
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _bar0Zoom = NO;
        _selectedIdx = 4; /* High GPU VRAM selected by default */
        _hoveredIdx = -1;
        _segCount = 6;
        _layout = computeVramLayout(12ULL << 30, 256ULL << 20, 6u);
    }
    return self;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) {
        [self removeTrackingArea:_trackingArea];
        _trackingArea = nil;
    }
    _trackingArea = [[NSTrackingArea alloc] initWithRect:self.bounds
                                                 options:(NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                                          NSTrackingActiveInActiveApp | NSTrackingInVisibleRect)
                                                   owner:self
                                                userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)updateWithSnapshot:(const GpuSnapshot *)snap totalBytes:(uint64_t)totalBytes {
    uint64_t vis = (snap->hasSensors && snap->s.vram_visual_bytes > 0) ? snap->s.vram_visual_bytes : (256ULL << 20);
    uint32_t mhb = (snap->hasSensors && snap->s.mhb_num > 0) ? snap->s.mhb_num : 6u;
    BOOL changed = !_hasData ||
                   _layout.totalBytes != totalBytes ||
                   _layout.visualBytes != vis ||
                   _layout.mhbNum != mhb ||
                   _snap.hasSensors != snap->hasSensors ||
                   _snap.hasExtVram != snap->hasExtVram ||
                   _snap.s.vram_used_vis_bytes != snap->s.vram_used_vis_bytes ||
                   _snap.s.vram_used_invis_bytes != snap->s.vram_used_invis_bytes ||
                   _snap.s.pt_l2_count != snap->s.pt_l2_count ||
                   _snap.s.pt_free_pages != snap->s.pt_free_pages ||
                   _snap.ptL2Huge64k != snap->ptL2Huge64k ||
                   _snap.cfActive != snap->cfActive ||
                   _snap.cfCellsUsed != snap->cfCellsUsed ||
                   _snap.hugeActive != snap->hugeActive ||
                   _snap.evictReserveMb != snap->evictReserveMb ||
                   _snap.evictActiveMb != snap->evictActiveMb ||
                   _snap.mhbPf != snap->mhbPf;
    _snap = *snap;
    _hasData = YES;
    _layout = computeVramLayout(totalBytes, vis, mhb);
    if (changed) [self setNeedsDisplay:YES];
}

- (void)setBar0Zoom:(BOOL)bar0Zoom {
    if (_bar0Zoom != bar0Zoom) {
        _bar0Zoom = bar0Zoom;
        _hoveredIdx = -1;
        _selectedIdx = bar0Zoom ? 3 : 4; /* Default to BAR0 BO pool or High VRAM */
        [self setNeedsDisplay:YES];
        if (self.onSelectionChanged) self.onSelectionChanged();
    }
}

- (NSInteger)activeIdx {
    NSInteger maxIdx = _bar0Zoom ? 3 : 5;
    NSInteger idx = (_hoveredIdx >= 0 && _hoveredIdx <= maxIdx) ? _hoveredIdx : _selectedIdx;
    if (idx < 0 || idx > maxIdx) idx = _bar0Zoom ? 3 : 4;
    return idx;
}

- (void)computeSegmentRects {
    NSRect barR = NSMakeRect(0, 17, self.bounds.size.width, 38);
    if (_bar0Zoom) {
        _segCount = 4;
        CGFloat w = barR.size.width / 4.0;
        for (int i = 0; i < 4; i++) {
            CGFloat x = floor(i * w);
            CGFloat nextX = (i == 3) ? barR.size.width : floor((i + 1) * w);
            _segRects[i] = NSMakeRect(x, barR.origin.y, nextX - x, barR.size.height);
        }
    } else {
        static const double weights[6] = { 11.0, 10.0, 10.0, 10.0, 47.0, 12.0 };
        _segCount = 6;
        double acc = 0.0;
        for (int i = 0; i < 6; i++) {
            CGFloat x = floor(barR.size.width * (acc / 100.0));
            acc += weights[i];
            CGFloat nextX = (i == 5) ? barR.size.width : floor(barR.size.width * (acc / 100.0));
            _segRects[i] = NSMakeRect(x, barR.origin.y, nextX - x, barR.size.height);
        }
    }
}

- (NSInteger)hitIndexAtPoint:(NSPoint)pt {
    [self computeSegmentRects];
    for (NSInteger i = 0; i < _segCount; i++) {
        if (NSPointInRect(pt, _segRects[i])) return i;
    }
    return -1;
}

- (void)mouseMoved:(NSEvent *)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    NSInteger hit = [self hitIndexAtPoint:pt];
    if (hit != _hoveredIdx) {
        _hoveredIdx = hit;
        [self setNeedsDisplay:YES];
        if (self.onSelectionChanged) self.onSelectionChanged();
    }
}

- (void)mouseExited:(NSEvent *)event {
    (void)event;
    if (_hoveredIdx != -1) {
        _hoveredIdx = -1;
        [self setNeedsDisplay:YES];
        if (self.onSelectionChanged) self.onSelectionChanged();
    }
}

- (void)mouseDown:(NSEvent *)event {
    NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    NSInteger hit = [self hitIndexAtPoint:pt];
    if (hit >= 0) {
        _selectedIdx = hit;
        [self setNeedsDisplay:YES];
        if (self.onSelectionChanged) self.onSelectionChanged();
    }
}

- (void)drawHatchInRect:(NSRect)r color:(NSColor *)col {
    [NSGraphicsContext saveGraphicsState];
    [[NSBezierPath bezierPathWithRect:r] addClip];
    [col setStroke];
    NSBezierPath *h = [NSBezierPath bezierPath];
    [h setLineWidth:1.0];
    CGFloat step = 7.0;
    for (CGFloat x = r.origin.x - r.size.height; x < r.origin.x + r.size.width + r.size.height; x += step) {
        [h moveToPoint:NSMakePoint(x, r.origin.y)];
        [h lineToPoint:NSMakePoint(x + r.size.height, r.origin.y + r.size.height)];
    }
    [h stroke];
    [NSGraphicsContext restoreGraphicsState];
}

- (NSString *)activeDetailText:(NSColor * _Nullable * _Nullable)outColor {
    NSInteger idx = [self activeIdx];
    double visUsedMiB   = (_hasData && _snap.hasSensors) ? (double)_snap.s.vram_used_vis_bytes / (1024.0 * 1024.0) : 0.0;
    double highUsedMiB  = (_hasData && _snap.hasSensors) ? (double)_snap.s.vram_used_invis_bytes / (1024.0 * 1024.0) : 0.0;
    double bar0CapMiB   = (double)_layout.bar0Size / (1024.0 * 1024.0);
    double highCapMiB   = (double)_layout.highSize / (1024.0 * 1024.0);
    uint32_t ptCapPages = (uint32_t)(_layout.ptSize / 4096ULL);
    uint32_t l2Cnt      = (_hasData && _snap.hasSensors) ? _snap.s.pt_l2_count : 0;
    uint32_t ptFree     = (_hasData && _snap.hasSensors) ? _snap.s.pt_free_pages : 0;

    if (_bar0Zoom) {
        uint64_t halfGop = _layout.gopSize / 2ULL;
        switch (idx) {
            case 0:
                if (outColor) *outColor = colBlue();
                return [NSString stringWithFormat:@"Head 0 主显示 GOP [%@–%@]  %.0f MiB 固定 · 4K 双缓冲 A/B + 128K 硬件光标 SW_FLIP",
                        fmtHexAddr(0), fmtHexAddr(halfGop), (double)halfGop / (1024.0 * 1024.0)];
            case 1:
                if (outColor) *outColor = colMuted();
                return [NSString stringWithFormat:@"Head 1 副屏/热插拔预留 [%@–%@]  %.0f MiB 保留槽 · 保障双屏与热插拔物理零冲突",
                        fmtHexAddr(halfGop), fmtHexAddr(_layout.gopSize), (double)halfGop / (1024.0 * 1024.0)];
            case 2:
                if (outColor) *outColor = colGreen();
                return [NSString stringWithFormat:@"PT 页表专池 [%@–%@]  L2 %u 页 (64K大页 %u) · 可复用空页 %u / %u 页 (%.0fM)",
                        fmtHexAddr(_layout.ptBase), fmtHexAddr(_layout.ptBase + _layout.ptSize),
                        l2Cnt, _snap.ptL2Huge64k, ptFree, ptCapPages, (double)_layout.ptSize / (1024.0 * 1024.0)];
            default: {
                if (outColor) *outColor = colAmber();
                double pct = (bar0CapMiB > 0) ? (100.0 * visUsedMiB / bar0CapMiB) : 0.0;
                double freeM = (bar0CapMiB > visUsedMiB) ? (bar0CapMiB - visUsedMiB) : 0.0;
                NSString *resHint = (bar0CapMiB >= 48.0) ? @"WS 留 16M + Sync 留 8M"
                                  : (bar0CapMiB > 16.0)  ? @"Sync 留 8M" : @"无保留";
                return [NSString stringWithFormat:@"BAR0 CPU 可见池 (dom=1) [%@–%@]  已用 %.1f / %.0f MiB (%.1f%%) · 剩余 %.1fM (%@) · WC 直写",
                        fmtHexAddr(_layout.bar0Base), fmtHexAddr(_layout.bar0Base + _layout.bar0Size),
                        visUsedMiB, bar0CapMiB, pct, freeM, resHint];
            }
        }
    }

    switch (idx) {
        case 0:
            if (outColor) *outColor = colBlue();
            return [NSString stringWithFormat:@"EFI GOP / 显示扫描区 [%@–%@]  %.0f MiB 固定保留 (Head 0 4K 双缓冲 + Head 1 预留槽)",
                    fmtHexAddr(_layout.gopBase), fmtHexAddr(_layout.gopBase + _layout.gopSize),
                    (double)_layout.gopSize / (1024.0 * 1024.0)];
        case 1:
            if (outColor) *outColor = colGreen();
            return [NSString stringWithFormat:@"PT 页表专池 [%@–%@]  L2 %u 页 (64K大页 %u) · 空页 %u / %u 页 · 含 Ring0/1 与 Fence",
                    fmtHexAddr(_layout.ptBase), fmtHexAddr(_layout.ptBase + _layout.ptSize),
                    l2Cnt, _snap.ptL2Huge64k, ptFree, ptCapPages];
        case 2: {
            if (outColor) *outColor = colAmber();
            double pct = (bar0CapMiB > 0) ? (100.0 * visUsedMiB / bar0CapMiB) : 0.0;
            double freeM = (bar0CapMiB > visUsedMiB) ? (bar0CapMiB - visUsedMiB) : 0.0;
            NSString *resHint = (bar0CapMiB >= 48.0) ? @"WS 留 16M + Sync 留 8M"
                              : (bar0CapMiB > 16.0)  ? @"Sync 留 8M" : @"无保留";
            return [NSString stringWithFormat:@"BAR0 CPU 可见池 (dom=1) [%@–%@]  已用 %.1f / %.0f MiB (%.1f%%) · 剩余 %.1f MiB (%@)",
                    fmtHexAddr(_layout.bar0Base), fmtHexAddr(_layout.bar0Base + _layout.bar0Size),
                    visUsedMiB, bar0CapMiB, pct, freeM, resHint];
        }
        case 3: {
            if (outColor) *outColor = colPink();
            double cfPct = (_layout.cfSlotTotal > 0) ? (100.0 * (double)_snap.cfCellsUsed / (double)_layout.cfSlotTotal) : 0.0;
            return [NSString stringWithFormat:@"硬件 CF/DCC 压缩表 [%@–%@]  %.0fM 对齐保留 · 活跃 %u BO · %u/%u cells (%.1f%%)",
                    fmtHexAddr(_layout.cfBase), fmtHexAddr(_layout.cfBase + _layout.cfSize),
                    (double)_layout.cfSize / (1024.0 * 1024.0), _snap.cfActive, _snap.cfCellsUsed, _layout.cfSlotTotal, cfPct];
        }
        case 5:
            if (outColor) *outColor = colMuted();
            return [NSString stringWithFormat:@"%u-MHB 通道交织死区 [%@–%@]  %.0f MiB 硬件禁区 · 永不映射 · MHB Page Fault = %u",
                    _layout.mhbNum, fmtHexAddr(_layout.gapBase), fmtHexAddr(_layout.totalBytes),
                    (double)_layout.gapSize / (1024.0 * 1024.0), _snap.mhbPf];
        default: {
            if (outColor) *outColor = colPurple();
            double pct = (highCapMiB > 0) ? (100.0 * highUsedMiB / highCapMiB) : 0.0;
            uint32_t evRes = _snap.hasExtVram ? _snap.evictReserveMb : 256u;
            return [NSString stringWithFormat:@"High 主显存 [%@–%@]  %.0f/%.0fM (%.1f%%) · 64K大页 %u BO · 换出余量 %uM (SysMem %uM)",
                    fmtHexAddr(_layout.highBase), fmtHexAddr(_layout.highBase + _layout.highSize),
                    highUsedMiB, highCapMiB, pct, _snap.hugeActive, evRes, _snap.evictActiveMb];
        }
    }
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    [self computeSegmentRects];

    double totalMiB     = (double)_layout.totalBytes / (1024.0 * 1024.0);
    double visUsedMiB   = (_hasData && _snap.hasSensors) ? (double)_snap.s.vram_used_vis_bytes / (1024.0 * 1024.0) : 0.0;
    double highUsedMiB  = (_hasData && _snap.hasSensors) ? (double)_snap.s.vram_used_invis_bytes / (1024.0 * 1024.0) : 0.0;
    double bar0CapMiB   = (double)_layout.bar0Size / (1024.0 * 1024.0);
    double highCapMiB   = (double)_layout.highSize / (1024.0 * 1024.0);
    double evResMiB     = _snap.hasExtVram ? (double)_snap.evictReserveMb : 256.0;
    if (evResMiB > highCapMiB * 0.25) evResMiB = highCapMiB * 0.25;

    double activeUsedMiB = visUsedMiB + highUsedMiB;
    double freeAllocMiB  = ((bar0CapMiB > visUsedMiB) ? (bar0CapMiB - visUsedMiB) : 0.0)
                         + ((highCapMiB > highUsedMiB) ? (highCapMiB - highUsedMiB) : 0.0);

    /* 1. Top Scale Header (y = 72..84) */
    NSDictionary *mutedAttr = @{
        NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:10.0 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: colMuted()
    };
    NSString *leftHdr = _bar0Zoom
        ? [NSString stringWithFormat:@"PCIe BAR0 %.0f MiB 等比例物理分布 (4 × %.0f MiB)",
           (double)_layout.visualBytes / (1024.0 * 1024.0),
           (double)_layout.visualBytes / (4.0 * 1024.0 * 1024.0)]
        : [NSString stringWithFormat:@"真实比例尺 (%.0f MiB) · 点击或悬停下方分区查看详情", totalMiB];
    [leftHdr drawAtPoint:NSMakePoint(0, 71) withAttributes:mutedAttr];

    NSString *rightHdr = _bar0Zoom
        ? [NSString stringWithFormat:@"BAR0 BO 已用 %.1f / %.0f MiB (%.1f%%)",
           visUsedMiB, bar0CapMiB, (bar0CapMiB > 0 ? 100.0 * visUsedMiB / bar0CapMiB : 0.0)]
        : [NSString stringWithFormat:@"已分配 %.0fM (%.1f%%) · 可用 %.0fM",
           activeUsedMiB, (totalMiB > 0 ? 100.0 * activeUsedMiB / totalMiB : 0.0), freeAllocMiB];
    NSSize rSz = [rightHdr sizeWithAttributes:mutedAttr];
    [rightHdr drawAtPoint:NSMakePoint(b.size.width - rSz.width, 71) withAttributes:mutedAttr];

    /* 2. True-Scale Thin Proportional Ribbon (y = 60..68) */
    NSRect ribR = NSMakeRect(0, 60, b.size.width, 8);
    [NSGraphicsContext saveGraphicsState];
    NSBezierPath *ribClip = [NSBezierPath bezierPathWithRoundedRect:ribR xRadius:3.5 yRadius:3.5];
    [ribClip addClip];
    [colRibbonTrack() setFill];
    [ribClip fill];

    if (_bar0Zoom) {
        CGFloat qw = ribR.size.width / 4.0;
        [[colBlue() colorWithAlphaComponent:0.80] setFill];
        NSRectFill(NSMakeRect(0, ribR.origin.y, qw, ribR.size.height));
        [[colMuted() colorWithAlphaComponent:0.35] setFill];
        NSRectFill(NSMakeRect(qw, ribR.origin.y, qw, ribR.size.height));
        [self drawHatchInRect:NSMakeRect(qw, ribR.origin.y, qw, ribR.size.height) color:[colMuted() colorWithAlphaComponent:0.45]];
        double ptFill = (_layout.ptSize > 0 && _hasData && _snap.hasSensors)
                      ? (double)(_snap.s.pt_l2_count + _snap.s.pt_free_pages) / (double)(_layout.ptSize / 4096ULL) : 0.0;
        if (ptFill > 1.0) ptFill = 1.0;
        [[colGreen() colorWithAlphaComponent:0.22] setFill];
        NSRectFill(NSMakeRect(qw * 2.0, ribR.origin.y, qw, ribR.size.height));
        [[colGreen() colorWithAlphaComponent:0.85] setFill];
        NSRectFill(NSMakeRect(qw * 2.0, ribR.origin.y, qw * ptFill, ribR.size.height));
        double boFill = (bar0CapMiB > 0) ? (visUsedMiB / bar0CapMiB) : 0.0;
        if (boFill > 1.0) boFill = 1.0;
        [[colAmber() colorWithAlphaComponent:0.22] setFill];
        NSRectFill(NSMakeRect(qw * 3.0, ribR.origin.y, qw, ribR.size.height));
        [[colAmber() colorWithAlphaComponent:0.90] setFill];
        NSRectFill(NSMakeRect(qw * 3.0, ribR.origin.y, qw * boFill, ribR.size.height));
        /* Reserve watermark guides inside BAR0 BO quarter: 16M WS reserve + 8M sync bypass reserve */
        if (bar0CapMiB > 16.0) {
            CGFloat syncW = qw * (8.0 / bar0CapMiB);
            [[colRed() colorWithAlphaComponent:0.60] setFill];
            NSRectFill(NSMakeRect(qw * 4.0 - syncW, ribR.origin.y, 1.2, ribR.size.height));
            if (bar0CapMiB >= 48.0) {
                CGFloat wsSyncW = qw * (24.0 / bar0CapMiB);
                [[colCyan() colorWithAlphaComponent:0.80] setFill];
                NSRectFill(NSMakeRect(qw * 4.0 - wsSyncW, ribR.origin.y, 1.2, ribR.size.height));
            }
        }
    } else if (totalMiB > 0) {
        double lowReserveMiB = (double)(_layout.gopSize + _layout.ptSize + _layout.bar0Size + _layout.cfSize) / (1024.0 * 1024.0);
        double hiUsedClamped = highUsedMiB > highCapMiB ? highCapMiB : highUsedMiB;
        double hiFreeNoEv = (highCapMiB > hiUsedClamped + evResMiB) ? (highCapMiB - hiUsedClamped - evResMiB) : 0.0;
        double evDrawMiB = (highCapMiB > hiUsedClamped) ? ((highCapMiB - hiUsedClamped < evResMiB) ? (highCapMiB - hiUsedClamped) : evResMiB) : 0.0;

        CGFloat x = 0;
        CGFloat wLow  = b.size.width * (lowReserveMiB / totalMiB);
        CGFloat wUsed = b.size.width * (hiUsedClamped / totalMiB);
        CGFloat wFree = b.size.width * (hiFreeNoEv / totalMiB);
        CGFloat wEv   = b.size.width * (evDrawMiB / totalMiB);
        CGFloat wGap  = b.size.width - (wLow + wUsed + wFree + wEv);

        [[colBlue() colorWithAlphaComponent:0.85] setFill];
        NSRectFill(NSMakeRect(x, ribR.origin.y, wLow, ribR.size.height)); x += wLow;
        [[colPurple() colorWithAlphaComponent:0.95] setFill];
        NSRectFill(NSMakeRect(x, ribR.origin.y, wUsed, ribR.size.height)); x += wUsed;
        [[colPurple() colorWithAlphaComponent:0.18] setFill];
        NSRectFill(NSMakeRect(x, ribR.origin.y, wFree, ribR.size.height)); x += wFree;
        [[colAmber() colorWithAlphaComponent:0.55] setFill];
        NSRectFill(NSMakeRect(x, ribR.origin.y, wEv, ribR.size.height));
        [self drawHatchInRect:NSMakeRect(x, ribR.origin.y, wEv, ribR.size.height) color:[colBG() colorWithAlphaComponent:0.45]];
        x += wEv;
        if (wGap > 0) {
            [[colMuted() colorWithAlphaComponent:0.45] setFill];
            NSRectFill(NSMakeRect(x, ribR.origin.y, wGap, ribR.size.height));
            [self drawHatchInRect:NSMakeRect(x, ribR.origin.y, wGap, ribR.size.height) color:[colBG() colorWithAlphaComponent:0.55]];
        }
    }
    [NSGraphicsContext restoreGraphicsState];
    [[colBorder() colorWithAlphaComponent:0.8] setStroke];
    [ribClip setLineWidth:0.8];
    [ribClip stroke];

    /* 3. Interactive Segmented Partition Bar (y = 17..55) */
    NSRect barR = NSMakeRect(0, 17, b.size.width, 38);
    NSBezierPath *barClip = [NSBezierPath bezierPathWithRoundedRect:barR xRadius:6 yRadius:6];
    [NSGraphicsContext saveGraphicsState];
    [barClip addClip];

    NSInteger active = [self activeIdx];
    double ptFrac = (_layout.ptSize > 0 && _hasData && _snap.hasSensors)
                  ? (double)(_snap.s.pt_l2_count + _snap.s.pt_free_pages) / (double)(_layout.ptSize / 4096ULL) : 0.0;
    if (ptFrac > 1.0) ptFrac = 1.0;
    double bar0Frac = (bar0CapMiB > 0) ? (visUsedMiB / bar0CapMiB) : 0.0;
    if (bar0Frac > 1.0) bar0Frac = 1.0;
    double cfFrac = (_layout.cfSlotTotal > 0) ? ((double)_snap.cfCellsUsed / (double)_layout.cfSlotTotal) : 0.0;
    if (cfFrac > 1.0) cfFrac = 1.0;
    double highFrac = (highCapMiB > 0) ? (highUsedMiB / highCapMiB) : 0.0;
    if (highFrac > 1.0) highFrac = 1.0;

    for (NSInteger i = 0; i < _segCount; i++) {
        NSRect sr = _segRects[i];
        NSColor *c = colPurple();
        NSString *title = @"";
        NSString *sub = @"";
        double fillFrac = 0.0;
        BOOL hasDynamicFill = NO;
        BOOL hatched = NO;
        BOOL hasEvictStripe = NO;
        BOOL hasBar0ReserveStripe = NO;

        if (_bar0Zoom) {
            uint64_t halfGop = _layout.gopSize / 2ULL;
            if (i == 0) {
                c = colBlue(); title = @"Head 0 4K"; sub = fmtCompactBytes(halfGop);
            } else if (i == 1) {
                c = colMuted(); title = @"Head 1 预留"; sub = fmtCompactBytes(halfGop); hatched = YES;
            } else if (i == 2) {
                c = colGreen(); title = @"PT 页表池"; sub = fmtCompactBytes(_layout.ptSize);
                hasDynamicFill = YES; fillFrac = ptFrac;
            } else {
                c = colAmber(); title = @"BAR0 BO (dom=1)"; sub = fmtCompactBytes(_layout.bar0Size);
                hasDynamicFill = YES; fillFrac = bar0Frac; hasBar0ReserveStripe = YES;
            }
        } else {
            if (i == 0) {
                c = colBlue(); title = @"GOP"; sub = fmtCompactBytes(_layout.gopSize);
            } else if (i == 1) {
                c = colGreen(); title = @"PT页表"; sub = fmtCompactBytes(_layout.ptSize);
                hasDynamicFill = YES; fillFrac = ptFrac;
            } else if (i == 2) {
                c = colAmber(); title = @"BAR0"; sub = fmtCompactBytes(_layout.bar0Size);
                hasDynamicFill = YES; fillFrac = bar0Frac;
            } else if (i == 3) {
                c = colPink(); title = @"CF表"; sub = fmtCompactBytes(_layout.cfSize);
                hasDynamicFill = YES; fillFrac = cfFrac;
            } else if (i == 4) {
                c = colPurple(); title = [NSString stringWithFormat:@"High GPU 主显存 (已用 %.1f%%)", highFrac * 100.0];
                sub = fmtCompactBytes(_layout.highSize);
                hasDynamicFill = YES; fillFrac = highFrac; hasEvictStripe = YES;
            } else {
                c = colMuted(); title = @"MHB死区"; sub = fmtCompactBytes(_layout.gapSize); hatched = YES;
            }
        }

        /* Segment base fill */
        CGFloat baseAlpha = hasDynamicFill ? 0.13 : 0.24;
        [[c colorWithAlphaComponent:baseAlpha] setFill];
        NSRectFill(sr);

        /* Inner live occupancy fill */
        if (hasDynamicFill && fillFrac > 0.002) {
            CGFloat fw = sr.size.width * fillFrac;
            if (fw < 2.0) fw = 2.0;
            [[c colorWithAlphaComponent:0.38] setFill];
            NSRectFill(NSMakeRect(sr.origin.x, sr.origin.y, fw, sr.size.height));
            [[c colorWithAlphaComponent:0.95] setFill];
            NSRectFill(NSMakeRect(sr.origin.x + fw - 1.5, sr.origin.y, 1.5, sr.size.height));
        }

        /* Right-edge 256M Ring1 GCE eviction reserve stripe inside High VRAM */
        if (hasEvictStripe && highCapMiB > 0 && evResMiB > 0) {
            CGFloat ew = sr.size.width * (evResMiB / highCapMiB);
            if (ew < 10.0) ew = 10.0;
            NSRect er = NSMakeRect(sr.origin.x + sr.size.width - ew, sr.origin.y, ew, sr.size.height);
            [[colAmber() colorWithAlphaComponent:0.24] setFill];
            NSRectFill(er);
            [self drawHatchInRect:er color:[colAmber() colorWithAlphaComponent:0.45]];
            [[colAmber() colorWithAlphaComponent:0.75] setFill];
            NSRectFill(NSMakeRect(er.origin.x, er.origin.y, 1.0, er.size.height));
        }

        /* Right-edge BAR0 reserve stripes in BAR0 zoom view: 16M WindowServer + 8M sync bypass */
        if (hasBar0ReserveStripe && bar0CapMiB > 16.0) {
            CGFloat syncW = sr.size.width * (8.0 / bar0CapMiB);
            if (syncW < 8.0) syncW = 8.0;
            NSRect syncR = NSMakeRect(sr.origin.x + sr.size.width - syncW, sr.origin.y, syncW, sr.size.height);
            if (bar0CapMiB >= 48.0) {
                CGFloat wsW = sr.size.width * (16.0 / bar0CapMiB);
                NSRect wsR = NSMakeRect(syncR.origin.x - wsW, sr.origin.y, wsW, sr.size.height);
                [[colCyan() colorWithAlphaComponent:0.14] setFill];
                NSRectFill(wsR);
                [[colCyan() colorWithAlphaComponent:0.70] setFill];
                NSRectFill(NSMakeRect(wsR.origin.x, wsR.origin.y, 1.0, wsR.size.height));
            }
            [[colRed() colorWithAlphaComponent:0.18] setFill];
            NSRectFill(syncR);
            [self drawHatchInRect:syncR color:[colRed() colorWithAlphaComponent:0.38]];
            [[colRed() colorWithAlphaComponent:0.75] setFill];
            NSRectFill(NSMakeRect(syncR.origin.x, syncR.origin.y, 1.0, syncR.size.height));
        }

        if (hatched) {
            [self drawHatchInRect:sr color:[colText() colorWithAlphaComponent:0.13]];
        }

        /* Divider line */
        if (i < _segCount - 1) {
            [[colBorder() colorWithAlphaComponent:0.95] setFill];
            NSRectFill(NSMakeRect(NSMaxX(sr) - 1.0, sr.origin.y, 1.0, sr.size.height));
        }

        /* Active/hovered crisp inner frame */
        if (i == active) {
            [[colText() colorWithAlphaComponent:0.88] setStroke];
            NSBezierPath *hl = [NSBezierPath bezierPathWithRect:NSInsetRect(sr, 1.0, 1.0)];
            [hl setLineWidth:1.5];
            [hl stroke];
        }

        /* Centered 2-line label */
        NSDictionary *tAttr = @{
            NSFontAttributeName: [NSFont systemFontOfSize:10.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: colText()
        };
        NSDictionary *sAttr = @{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:9.5 weight:NSFontWeightMedium],
            NSForegroundColorAttributeName: [colText() colorWithAlphaComponent:0.78]
        };
        NSSize ts = [title sizeWithAttributes:tAttr];
        NSSize ss = [sub sizeWithAttributes:sAttr];
        if (ts.width <= sr.size.width - 4) {
            [title drawAtPoint:NSMakePoint(sr.origin.x + (sr.size.width - ts.width) * 0.5, sr.origin.y + 19) withAttributes:tAttr];
        } else {
            /* Compact fallback if label slightly tight */
            NSDictionary *tSmall = @{
                NSFontAttributeName: [NSFont systemFontOfSize:9.5 weight:NSFontWeightSemibold],
                NSForegroundColorAttributeName: colText()
            };
            NSSize ts2 = [title sizeWithAttributes:tSmall];
            [title drawAtPoint:NSMakePoint(sr.origin.x + (sr.size.width - ts2.width) * 0.5, sr.origin.y + 19) withAttributes:tSmall];
        }
        [sub drawAtPoint:NSMakePoint(sr.origin.x + (sr.size.width - ss.width) * 0.5, sr.origin.y + 5) withAttributes:sAttr];
    }

    [NSGraphicsContext restoreGraphicsState];
    [colBorder() setStroke];
    [barClip setLineWidth:1.0];
    [barClip stroke];

    /* 4. Bottom Physical Address Ruler Ticks (y = 0..13) */
    NSDictionary *tickAttr = @{
        NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:9.5 weight:NSFontWeightRegular],
        NSForegroundColorAttributeName: colMuted()
    };
    if (_bar0Zoom) {
        NSArray<NSString *> *ticks = @[
            @"0x0000_0000",
            fmtCompactBytes(_layout.gopSize / 2ULL),
            fmtCompactBytes(_layout.gopSize),
            fmtCompactBytes(_layout.bar0Base),
            [NSString stringWithFormat:@"%@ (BAR0)", fmtCompactBytes(_layout.visualBytes)]
        ];
        for (int i = 0; i < 5; i++) {
            CGFloat x = (i == 4) ? b.size.width : _segRects[i].origin.x;
            NSSize sz = [ticks[i] sizeWithAttributes:tickAttr];
            CGFloat tx = (i == 0) ? 0 : (i == 4 ? b.size.width - sz.width : x - sz.width * 0.5);
            [ticks[i] drawAtPoint:NSMakePoint(tx, 1) withAttributes:tickAttr];
        }
    } else {
        NSArray<NSString *> *ticks = @[
            @"0x0",
            fmtCompactBytes(_layout.gopSize),
            fmtCompactBytes(_layout.bar0Base),
            fmtCompactBytes(_layout.cfBase),
            fmtCompactBytes(_layout.highBase),
            fmtCompactBytes(_layout.gapBase),
            fmtCompactBytes(_layout.totalBytes)
        ];
        for (int i = 0; i < 7; i++) {
            CGFloat x = (i == 6) ? b.size.width : _segRects[i].origin.x;
            NSSize sz = [ticks[i] sizeWithAttributes:tickAttr];
            CGFloat tx = (i == 0) ? 0 : (i == 6 ? b.size.width - sz.width : x - sz.width * 0.5);
            if (tx < 0) tx = 0;
            if (tx + sz.width > b.size.width) tx = b.size.width - sz.width;
            [ticks[i] drawAtPoint:NSMakePoint(tx, 1) withAttributes:tickAttr];
        }
    }
}
@end

/* ---- Helper Label Factory ---- */
static NSTextField *makeLabel(NSRect frame, NSString *text, CGFloat size, NSFontWeight weight, NSColor *color, NSTextAlignment align, BOOL mono) {
    NSTextField *tf = [[NSTextField alloc] initWithFrame:frame];
    tf.stringValue = text ?: @"";
    tf.editable = NO;
    tf.selectable = NO;
    tf.bordered = NO;
    tf.drawsBackground = NO;
    tf.textColor = color;
    tf.alignment = align;
    tf.font = mono ? [NSFont monospacedDigitSystemFontOfSize:size weight:weight]
                   : [NSFont systemFontOfSize:size weight:weight];
    return tf;
}

static void setLabelIfChanged(NSTextField *lbl, NSString *text) {
    if (!lbl) return;
    NSString *s = text ?: @"";
    if (![lbl.stringValue isEqualToString:s]) {
        lbl.stringValue = s;
    }
}

/* ---- Main App Delegate ---- */
@interface LisuanMonitorApp : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation LisuanMonitorApp {
    NSWindow      *_win;
    NSStatusItem  *_statusItem;
    CGFloat        _statusFixedWidth;
    BOOL           _statusUsingFixedWidth;
    NSString      *_lastStatusTitle;
    NSString      *_lastModelMenuTitle;
    NSString      *_lastHealthTitle;
    NSMenuItem    *_modelMenuItem;
    NSMenuItem    *_healthMenuItem;
    NSMenuItem    *_floatItem;
    NSMenuItem    *_themeItems[3];
    NSMenuItem    *_diagMenuItem;
    NSMenuItem    *_rateItems[3];
    NSMenuItem    *_gpuToggleItem;
    NSMenuItem    *_autoBoostItem;
    NSMenuItem    *_boostItem;
    NSButton      *_themeBtn;
    NSButton      *_gpuToggleBtn;
    NSButton      *_autoBoostBtn;
    NSButton      *_boostBtn;
    NSButton      *_diagBtn;
    LisuanThemeMode _themeMode;
    BOOL           _observingAppearance;
    NSMutableArray<NSTextField *> *_primaryLabels;
    NSMutableArray<NSTextField *> *_mutedLabels;
    NSMutableArray<NSView *>      *_dividerViews;
    NSMutableArray<NSView *>      *_subBoxViews;
    BOOL           _boostBusy;
    BOOL           _sheetOpen;
    BOOL           _diagBusy;
    CFAbsoluteTime _lastControlTime;
    NSTimeInterval _refreshInterval;
    NSTimeInterval _activeTimerInterval;

    /* Cached button visual state (avoid recreating NSAttributedString/CALayer every tick) */
    BOOL           _btnStateValid;
    BOOL           _btnPrevHasBoost;
    BOOL           _btnPrevLockOn;
    BOOL           _btnPrevHasAuto;
    BOOL           _btnPrevAutoOn;
    BOOL           _btnPrevHwActive;
    BOOL           _btnPrevLocked;
    BOOL           _btnPrevShowGpu;
    BOOL           _btnPrevFaulted;
    BOOL           _btnPrevDisabled;
    uint32_t       _btnPrevSwitches;
    BOOL           _btnPrevWinVisible;

    /* Header */
    NSTextField   *_hdrTitle;
    NSTextField   *_hdrSub;
    NSTextField   *_hdrBadge;
    NSTextField   *_bannerLbl;
    NSView        *_bannerBox;

    /* 4 KPI cards */
    NSTextField   *_utilVal, *_utilSub;
    SparklineView *_utilSpark;

    NSTextField   *_vramVal, *_vramSub;
    ThinBarView   *_vramBar;
    SparklineView *_vramSpark;

    NSTextField   *_tempVal, *_tempSub;
    SparklineView *_tempSpark;

    NSTextField   *_pwrCardTitle;
    NSTextField   *_pwrVal, *_pwrSub;
    SparklineView *_pwrSpark;
    BOOL           _pwrSparkVoltageMode;

    /* 6-channel Thermal Strip */
    NSTextField   *_tCur[6];
    NSTextField   *_tMax[6];

    /* Clocks card */
    NSTextField   *_clkVal[7];

    /* Power / Voltage / Display card */
    NSTextField   *_pwrDetail[6];

    /* Pool & Visual VRAM Map card */
    NSTextField   *_vramMapTitle;
    NSButton      *_vramFullBtn;
    NSButton      *_vramBar0Btn;
    VramMapView   *_vramMapView;
    NSView        *_vramDetailDot;
    NSTextField   *_vramDetailLbl;
    NSTextField   *_poolLbl;

    /* Row 5: Driver Health & Engine Telemetry card (v1.0.7+) */
    NSTextField   *_healthBadgeLbl;
    NSTextField   *_healthStripLbl;
    NSTextField   *_engVal[4];
    NSTextField   *_engSub[4];

    /* Telemetry state (all counter deltas accessed strictly on _pollQueue) */
    BOOL           _pciCached;
    uint32_t       _cachedPciVendor;
    uint32_t       _cachedPciDevice;
    uint64_t       _cachedPciVramBytes;
    char           _cachedPciPath[64];
    char           _cachedModelName[128];
    BOOL           _cachedHasOtherGpu;
    char           _cachedOtherGpuName[128];

    uint64_t       _prevBlits;
    uint64_t       _prevFlips;
    uint64_t       _prevSubmits;
    uint64_t       _prevVpuDec;
    uint64_t       _prevVpuEnc;
    uint64_t       _prevGceBlits;
    uint64_t       _prevIrqCount;
    uint64_t       _prevHwVbl;
    BOOL           _hasPrevCounters;
    CFAbsoluteTime _prevTime;

    /* Latest snapshot on main thread for instant UI/control responsiveness */
    GpuSnapshot    _lastSnap;
    BOOL           _hasLastSnap;

    /* Serial background polling queue (keeps 65ms MCU mailbox off main thread) */
    dispatch_queue_t _pollQueue;
    BOOL             _pollInFlight;
    NSTimer         *_uiTimer;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _refreshInterval = 1.0;
        _activeTimerInterval = 0.0;
        _pollQueue = dispatch_queue_create("com.lisuan.monitor.poll", DISPATCH_QUEUE_SERIAL);
        _primaryLabels = [NSMutableArray array];
        _mutedLabels   = [NSMutableArray array];
        _dividerViews  = [NSMutableArray array];
        _subBoxViews   = [NSMutableArray array];
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        if ([ud objectForKey:LS_PREF_THEME_MODE] != nil) {
            NSInteger saved = [ud integerForKey:LS_PREF_THEME_MODE];
            _themeMode = (saved >= LisuanThemeModeSystem && saved <= LisuanThemeModeLight)
                       ? (LisuanThemeMode)saved : LisuanThemeModeSystem;
        } else {
            _themeMode = LisuanThemeModeSystem;
        }
        gIsDarkTheme = (_themeMode == LisuanThemeModeDark) ? YES
                     : (_themeMode == LisuanThemeModeLight) ? NO
                     : systemIsDarkMode();
    }
    return self;
}

- (void)dealloc {
    if (_observingAppearance && NSApp) {
        [NSApp removeObserver:self forKeyPath:@"effectiveAppearance"];
        _observingAppearance = NO;
    }
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    (void)object; (void)change; (void)context;
    if ([keyPath isEqualToString:@"effectiveAppearance"] && _themeMode == LisuanThemeModeSystem) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self applyTheme];
        });
    }
}

- (NSTextField *)addThemedLabel:(NSView *)parent frame:(NSRect)frame text:(NSString *)text
                           size:(CGFloat)size weight:(NSFontWeight)weight
                          muted:(BOOL)isMuted align:(NSTextAlignment)align mono:(BOOL)mono {
    NSTextField *tf = makeLabel(frame, text, size, weight, isMuted ? colMuted() : colText(), align, mono);
    [parent addSubview:tf];
    if (isMuted) [_mutedLabels addObject:tf];
    else         [_primaryLabels addObject:tf];
    return tf;
}

static void markSubtreeNeedsDisplay(NSView *v) {
    [v setNeedsDisplay:YES];
    for (NSView *sub in v.subviews) {
        markSubtreeNeedsDisplay(sub);
    }
}

- (void)updateThemeButtonState {
    for (int i = 0; i < 3; i++) {
        if (_themeItems[i]) {
            _themeItems[i].state = (_themeItems[i].tag == (NSInteger)_themeMode)
                                 ? NSControlStateValueOn : NSControlStateValueOff;
        }
    }
    if (!_themeBtn) return;
    NSString *title = gIsDarkTheme ? @"☾ 深色" : @"☀ 浅色";
    NSColor *fg = gIsDarkTheme ? colPillNeutralFg() : colAmber();
    _themeBtn.attributedTitle = [[NSAttributedString alloc] initWithString:title attributes:@{
        NSFontAttributeName: [NSFont systemFontOfSize:11.0 weight:NSFontWeightSemibold],
        NSForegroundColorAttributeName: fg,
    }];
    _themeBtn.layer.backgroundColor = gIsDarkTheme ? colPillNeutralBg().CGColor : colPillAmberBg().CGColor;
    _themeBtn.layer.borderColor     = gIsDarkTheme ? colPillNeutralBorder().CGColor : [colAmber() colorWithAlphaComponent:0.55].CGColor;
    NSString *modeDesc = (_themeMode == LisuanThemeModeSystem) ? @"跟随系统"
                       : (_themeMode == LisuanThemeModeDark)   ? @"深色模式" : @"浅色模式";
    _themeBtn.toolTip = [NSString stringWithFormat:
        @"外观主题：%@（点击立即切换深色 / 浅色；菜单栏可设为跟随系统）", modeDesc];
}

- (void)applyTheme {
    gIsDarkTheme = (_themeMode == LisuanThemeModeDark) ? YES
                 : (_themeMode == LisuanThemeModeLight) ? NO
                 : systemIsDarkMode();
    if (_win) {
        _win.appearance = [NSAppearance appearanceNamed:(gIsDarkTheme ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua)];
        _win.backgroundColor = colBG();
        if (_win.contentView.layer) {
            _win.contentView.layer.backgroundColor = colBG().CGColor;
        }
    }
    for (NSTextField *lbl in _primaryLabels) lbl.textColor = colText();
    for (NSTextField *lbl in _mutedLabels)   lbl.textColor = colMuted();
    for (NSView *dv in _dividerViews) {
        dv.layer.backgroundColor = [colBorder() colorWithAlphaComponent:0.65].CGColor;
    }
    for (NSView *bx in _subBoxViews) {
        bx.layer.backgroundColor = colWell().CGColor;
        bx.layer.borderColor     = [colBorder() colorWithAlphaComponent:0.75].CGColor;
    }

    if (_utilVal)   _utilVal.textColor = colCyan();
    if (_utilSpark) _utilSpark.strokeColor = colCyan();
    if (_vramVal)   _vramVal.textColor = colPurple();
    if (_vramBar)   _vramBar.barColor = colPurple();
    if (_vramSpark) _vramSpark.strokeColor = colPurple();
    NSColor *pwrCol = _pwrSparkVoltageMode ? colPurple() : colAmber();
    if (_pwrVal)    _pwrVal.textColor = pwrCol;
    if (_pwrSpark)  _pwrSpark.strokeColor = pwrCol;
    if (_clkVal[0]) _clkVal[0].textColor = colCyan();
    for (int i = 1; i < 7; i++) {
        if (_clkVal[i]) _clkVal[i].textColor = colText();
    }
    for (int i = 0; i < 6; i++) {
        if (_pwrDetail[i]) _pwrDetail[i].textColor = colText();
    }

    _btnStateValid = NO;
    [self updateThemeButtonState];
    [self updateDiagButtonState];
    [self updateVramModeButtons];
    [self refreshVramDetailLine];

    if (_hasLastSnap) {
        [self applySnapshot:&_lastSnap];
    } else if (_bannerBox) {
        _bannerBox.layer.backgroundColor = colBannerWarnBg().CGColor;
        _bannerBox.layer.borderColor     = [colAmber() colorWithAlphaComponent:0.50].CGColor;
        _bannerLbl.textColor             = colAmber();
    }
    if (_win && _win.contentView) {
        markSubtreeNeedsDisplay(_win.contentView);
    }
}

- (void)setThemeModeAndPersist:(LisuanThemeMode)mode {
    _themeMode = mode;
    [[NSUserDefaults standardUserDefaults] setInteger:(NSInteger)mode forKey:LS_PREF_THEME_MODE];
    [self applyTheme];
}

- (void)toggleThemeButtonAction:(id)sender {
    (void)sender;
    [self setThemeModeAndPersist:(gIsDarkTheme ? LisuanThemeModeLight : LisuanThemeModeDark)];
}

- (void)changeThemeModeAction:(id)sender {
    NSMenuItem *item = (NSMenuItem *)sender;
    NSInteger tag = item.tag;
    if (tag < LisuanThemeModeSystem || tag > LisuanThemeModeLight) tag = LisuanThemeModeSystem;
    [self setThemeModeAndPersist:(LisuanThemeMode)tag];
}

- (GpuSnapshot)collectSnapshotFull:(BOOL)fullDetail refreshPCI:(BOOL)refreshPCI {
    GpuSnapshot snap;
    memset(&snap, 0, sizeof(snap));

    /* 1. Cached static IOKit PCIe identity (zero Metal/Vulkan init; avoids walking IORegistry every 1s) */
    if (!_pciCached || refreshPCI) {
        GpuSnapshot pciTmp;
        memset(&pciTmp, 0, sizeof(pciTmp));
        queryIOKitPCI(&pciTmp);
        _cachedPciVendor    = pciTmp.pciVendor;
        _cachedPciDevice    = pciTmp.pciDevice;
        _cachedPciVramBytes = pciTmp.pciVramBytes;
        strlcpy(_cachedPciPath, pciTmp.pciPath, sizeof(_cachedPciPath));
        strlcpy(_cachedModelName, pciTmp.gpuModelName, sizeof(_cachedModelName));
        _cachedHasOtherGpu  = pciTmp.hasOtherGpu;
        strlcpy(_cachedOtherGpuName, pciTmp.otherGpuName, sizeof(_cachedOtherGpuName));
        _pciCached = YES;
    }
    snap.pciVendor    = _cachedPciVendor;
    snap.pciDevice    = _cachedPciDevice;
    snap.pciVramBytes = _cachedPciVramBytes;
    strlcpy(snap.pciPath, _cachedPciPath, sizeof(snap.pciPath));
    strlcpy(snap.gpuModelName, _cachedModelName, sizeof(snap.gpuModelName));
    snap.hasOtherGpu  = _cachedHasOtherGpu;
    strlcpy(snap.otherGpuName, _cachedOtherGpuName, sizeof(snap.otherGpuName));

    if (refreshPCI) {
        snap.otherOnlineDisplays = countNonLisuanOnlineDisplays();
    }

    /* 2. Dual-GPU / Fault state (all lock-free simple sysctls) */
    snap.markerDisabled = (access(LS_GPU_DISABLED_MARKER, F_OK) == 0);
    uint32_t drmDis = 0, fbDis = 0, faultVal = 0, fTrips = 0;
    if (readSysctlU32("debug.lsdrm_disabled", &drmDis)) {
        snap.hasDisableCtl = YES;
        snap.drmDisabled = (drmDis != 0);
    }
    if (readSysctlU32("debug.lsgopfb_disable", &fbDis)) {
        snap.hasDisableCtl = YES;
        snap.fbDisabled = (fbDis != 0);
    }
    snap.gpuDisabled = (snap.markerDisabled || snap.drmDisabled || snap.fbDisabled);
    if (readSysctlU32("debug.lsdrm_faulted", &faultVal) && faultVal != 0) {
        snap.gpuFaulted = YES;
    }
    if (fullDetail) {
        if (readSysctlU32("debug.lsdrm_fault_trips", &fTrips)) {
            snap.faultTrips = fTrips;
        }
        if (!readSysctlString("debug.lsdrm_fault_reason", snap.faultReason, sizeof(snap.faultReason)) || !snap.faultReason[0]) {
            strlcpy(snap.faultReason, "none", sizeof(snap.faultReason));
        }
    } else {
        strlcpy(snap.faultReason, "none", sizeof(snap.faultReason));
    }

    /* 3. LsDRM 1.2.7+ MCU & Pool Sensors */
    size_t sz = sizeof(snap.s);
    if (sysctlbyname("debug.lsdrm_sensors", &snap.s, &sz, NULL, 0) == 0 &&
        sz >= sizeof(snap.s) && snap.s.version == LS_DRM_SENSORS_ABI_VERSION) {
        snap.hasSensors = YES;
    }

    /* Lock-free health counters needed by menu bar even when window is hidden */
    if (readSysctlU32("debug.lsdrm_reset_count", &snap.resetCount)) {
        snap.hasHealth = YES;
        readSysctlU32("debug.lsdrm_mhb_pf", &snap.mhbPf);
        readSysctlU32("debug.lsdrm_mhb_cl_ill", &snap.mhbClIll);
        readSysctlU64OrU32("debug.lsdrm_syncobj_timeouts", &snap.syncobjTimeouts);
        readSysctlU64OrU32("debug.lsdrm_vpu_err_resets", &snap.vpuErrResets);
        readSysctlU64OrU32("debug.lsdrm_vpu_dec_jobs", &snap.vpuDecJobs);
        readSysctlU64OrU32("debug.lsdrm_vpu_enc_jobs", &snap.vpuEncJobs);
        if (fullDetail) {
            if (!readSysctlString("debug.lsdrm_last_guilty", snap.lastGuilty, sizeof(snap.lastGuilty)) || !snap.lastGuilty[0]) {
                strlcpy(snap.lastGuilty, "none", sizeof(snap.lastGuilty));
            }
            readSysctlU64OrU32("debug.lsdrm_gce_blits", &snap.gceBlits);
            readSysctlU64OrU32("debug.lsdrm_zc_blits", &snap.zcBlits);
            readSysctlU64OrU32("debug.lsdrm_zc_blits_tiled", &snap.zcBlitsTiled);
            readSysctlU64OrU32("debug.lsdrm_pageoffs", &snap.pageoffs);
            readSysctlU32("debug.lsdrm_msi_vecs", &snap.msiVecs);
            readSysctlU32("debug.lsdrm_irq_active", &snap.irqActive);
            readSysctlU64OrU32("debug.lsdrm_irq_count", &snap.irqCount);
            readSysctlU64OrU32("debug.lsdrm_sched_throttles", &snap.schedThrottles);
            readSysctlU64OrU32("debug.lsdrm_sched_ws_yields", &snap.schedWsYields);
        } else {
            strlcpy(snap.lastGuilty, "none", sizeof(snap.lastGuilty));
        }
    } else {
        strlcpy(snap.lastGuilty, "none", sizeof(snap.lastGuilty));
    }

    readSysctlU64OrU32("debug.lsgopfb_flip_wait_timeouts", &snap.flipWaitTimeouts);
    readSysctlU64OrU32("debug.lsaccel_surface_gpu_timeouts", &snap.surfGpuTimeouts);
    if (readSysctlU32("debug.lsgopfb_underflow_raw", &snap.underflowRaw)) {
        snap.hasUnderflow = YES;
        readSysctlU64OrU32("debug.lsgopfb_underflow_cnt", &snap.underflowCnt);
        if (fullDetail) {
            readSysctlString("debug.lsgopfb_underflow_detail", snap.underflowDetail, sizeof(snap.underflowDetail));
        }
    }

    /* Extended window-only sysctls (skip completely when window is closed/minimized to avoid gLock scans) */
    snap.evictReserveMb = 256u;
    if (fullDetail) {
        if (readSysctlU32("debug.lsdrm_cf_enable", &snap.cfEnable)) {
            snap.hasExtVram = YES;
            readSysctlU32("debug.lsdrm_cf_active", &snap.cfActive);
            readSysctlU32("debug.lsdrm_cf_cells_used", &snap.cfCellsUsed);
            readSysctlU32("debug.lsdrm_pt_l2_64k", &snap.ptL2Huge64k);
            readSysctlU32("debug.lsdrm_huge_active", &snap.hugeActive);
            readSysctlU32("debug.lsdrm_evict_en", &snap.evictEn);
            readSysctlU32("debug.lsdrm_evict_reserve_mb", &snap.evictReserveMb);
            readSysctlU32("debug.lsdrm_evict_cnt", &snap.evictCnt);
            readSysctlU32("debug.lsdrm_evict_mb", &snap.evictTotalMb);
            readSysctlU32("debug.lsdrm_evict_active_mb", &snap.evictActiveMb);
            readSysctlU32("debug.lsdrm_evict_restore_cnt", &snap.evictRestoreCnt);
            readSysctlU32("debug.lsdrm_evict_fails", &snap.evictFails);
            readSysctlU32("debug.lsdrm_mhb_pf", &snap.mhbPf);
        }
        if (readSysctlU64OrU32("debug.lsgopfb_hw_vbl_cnt", &snap.hwVblCnt)) {
            snap.hasHwVbl = YES;
        }
        readSysctlU32("debug.lsgopfb_hwcursor", &snap.hwCursorOn);
        readSysctlU32("debug.lsgopfb_vrr", &snap.vrrOn);
        readSysctlU32("debug.lsgopfb_hdr_active", &snap.hdrActive);
        readSysctlU32("debug.lsgopfb_audio_mask", &snap.audioMask);
        readSysctlU32("debug.lsgopfb_conn_mask", &snap.connMask);
    }

    uint32_t boostCapVal = 0;
    if (readSysctlU32("debug.lsdrm_boost_cap", &boostCapVal)) {
        snap.hasBoostCapSysctl = YES;
        snap.boostSupported    = (boostCapVal != 0);
    } else {
        /* Backward-compatible fallback for LsDRM <= 1.3.59 (LSGKMD.sys first gate: PCI device_id == 0x5006) */
        uint32_t devId = snap.hasSensors ? snap.s.device_id : snap.pciDevice;
        snap.boostSupported = (devId == 0x5006u);
    }

    uint32_t boostVal = 0;
    if (snap.boostSupported && readSysctlU32("debug.lsdrm_boost", &boostVal)) {
        snap.hasBoost = YES;
        snap.boostOn  = (boostVal != 0);
    }
    uint32_t autoVal = 0, activeVal = 0, swVal = 0;
    if (snap.boostSupported && readSysctlU32("debug.lsdrm_auto_boost", &autoVal)) {
        snap.hasAutoBoost = YES;
        snap.autoBoostOn  = (autoVal != 0);
        if (readSysctlU32("debug.lsdrm_boost_active", &activeVal)) {
            snap.boostActive = (activeVal != 0);
        } else {
            snap.boostActive = snap.boostOn;
        }
        if (fullDetail && readSysctlU32("debug.lsdrm_auto_boost_switches", &swVal)) {
            snap.autoBoostSwitches = swVal;
        }
    } else {
        snap.boostActive = snap.boostOn;
    }

    /* 4. LsAccel live presentation counters (needed in full mode or sensorless fallback) */
    if (fullDetail || !snap.hasSensors) {
        uint64_t blits = 0, flips = 0, framesOk = 0;
        if (readSysctlU64OrU32("debug.lsaccel_hwblits", &blits)) {
            snap.hasAccel = YES;
            snap.accelBlits = blits;
            readSysctlU64OrU32("debug.lsaccel_flips", &flips);
            readSysctlU64OrU32("debug.lsaccel_frames_ok", &framesOk);
            snap.accelFlips = flips;
            snap.accelFramesOk = framesOk;
        }
    }

    /* 5. Deltas (FPS, jobs/sec, VPU/GCE/IRQ/VBL rates) */
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (_hasPrevCounters && now > _prevTime + 0.05) {
        double dt = now - _prevTime;
        if (snap.hasAccel && snap.accelBlits >= _prevBlits)
            snap.blitFps = (double)(snap.accelBlits - _prevBlits) / dt;
        if (snap.hasAccel && snap.accelFlips >= _prevFlips)
            snap.flipFps = (double)(snap.accelFlips - _prevFlips) / dt;
        if (snap.hasSensors && snap.s.submits >= _prevSubmits)
            snap.jobsPerSec = (double)(snap.s.submits - _prevSubmits) / dt;
        if (snap.hasHealth && snap.vpuDecJobs >= _prevVpuDec)
            snap.vpuDecRate = (double)(snap.vpuDecJobs - _prevVpuDec) / dt;
        if (snap.hasHealth && snap.vpuEncJobs >= _prevVpuEnc)
            snap.vpuEncRate = (double)(snap.vpuEncJobs - _prevVpuEnc) / dt;
        if (fullDetail && snap.hasHealth && snap.gceBlits >= _prevGceBlits)
            snap.gceBlitRate = (double)(snap.gceBlits - _prevGceBlits) / dt;
        if (fullDetail && snap.hasHealth && snap.irqCount >= _prevIrqCount)
            snap.irqRate = (double)(snap.irqCount - _prevIrqCount) / dt;
        if (fullDetail && snap.hasHwVbl && snap.hwVblCnt >= _prevHwVbl)
            snap.hwVblHz = (double)(snap.hwVblCnt - _prevHwVbl) / dt;
    }
    _prevTime = now;
    if (snap.hasAccel)   { _prevBlits = snap.accelBlits; _prevFlips = snap.accelFlips; }
    if (snap.hasSensors) { _prevSubmits = snap.s.submits; }
    if (snap.hasHealth)  {
        _prevVpuDec = snap.vpuDecJobs;
        _prevVpuEnc = snap.vpuEncJobs;
        if (fullDetail) {
            _prevGceBlits = snap.gceBlits;
            _prevIrqCount = snap.irqCount;
        }
    }
    if (fullDetail && snap.hasHwVbl) { _prevHwVbl = snap.hwVblCnt; }
    _hasPrevCounters = YES;

    /* 6. GPU Utilization % from kernel lock-free 25 Hz sampler (LsAccel debug.lsaccel_gpu_util)
     *    Eliminates user-space 25 Hz timer hammering LsDRM global gLock. */
    uint32_t accelUtil = 0;
    if (readSysctlU32("debug.lsaccel_gpu_util", &accelUtil)) {
        snap.gpuUtilPct = (double)(accelUtil > 100u ? 100u : accelUtil);
        snap.hasUtil = YES;
    } else if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POOL)) {
        snap.gpuUtilPct = snap.s.ring_busy ? 100.0 : 0.0;
        snap.hasUtil = YES;
    }
    return snap;
}

- (void)setupMenuBar {
    NSFont *mbFont = [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightMedium];
    NSSize maxSz = [@"7G100⚡ 99°C · 100% · 12.0G" sizeWithAttributes:@{ NSFontAttributeName: mbFont }];
    _statusFixedWidth = ceil(maxSz.width) + 12.0;
    _statusUsingFixedWidth = NO;
    _statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    _statusItem.button.font = mbFont;
    _statusItem.button.alignment = NSTextAlignmentCenter;
    _statusItem.button.title = @"7G100 …";
    _lastStatusTitle = @"7G100 …";

    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"LisuanMonitor"];
    _modelMenuItem = [[NSMenuItem alloc] initWithTitle:@"Lisuan LX 7G100 (PCI 4c54:5006)" action:nil keyEquivalent:@""];
    _modelMenuItem.enabled = NO;
    _lastModelMenuTitle = _modelMenuItem.title;
    [menu addItem:_modelMenuItem];
    _healthMenuItem = [[NSMenuItem alloc] initWithTitle:@"健康: 采集中…" action:nil keyEquivalent:@""];
    _healthMenuItem.enabled = NO;
    _lastHealthTitle = _healthMenuItem.title;
    [menu addItem:_healthMenuItem];
    [menu addItem:[NSMenuItem separatorItem]];

    [menu addItemWithTitle:@"显示监控窗口" action:@selector(showWindowAction:) keyEquivalent:@"o"];
    _floatItem = [menu addItemWithTitle:@"窗口置顶" action:@selector(toggleFloatAction:) keyEquivalent:@"t"];

    NSMenuItem *themeRoot = [[NSMenuItem alloc] initWithTitle:@"外观主题" action:nil keyEquivalent:@""];
    NSMenu *themeMenu = [[NSMenu alloc] initWithTitle:@"外观主题"];
    NSArray<NSString *> *themeTitles = @[@"跟随系统", @"深色模式", @"浅色模式"];
    for (int i = 0; i < 3; i++) {
        NSMenuItem *ti = [[NSMenuItem alloc] initWithTitle:themeTitles[i]
                                                    action:@selector(changeThemeModeAction:)
                                             keyEquivalent:@""];
        ti.tag = i;
        ti.target = self;
        ti.state = ((NSInteger)_themeMode == i) ? NSControlStateValueOn : NSControlStateValueOff;
        [themeMenu addItem:ti];
        _themeItems[i] = ti;
    }
    themeRoot.submenu = themeMenu;
    [menu addItem:themeRoot];

    _diagMenuItem = [menu addItemWithTitle:@"导出完整诊断报告…" action:@selector(exportDiagnosticAction:) keyEquivalent:@"e"];

    NSMenuItem *rateRoot = [[NSMenuItem alloc] initWithTitle:@"刷新频率" action:nil keyEquivalent:@""];
    NSMenu *rateMenu = [[NSMenu alloc] initWithTitle:@"刷新频率"];
    NSArray<NSString *> *rateTitles = @[@"1 秒 (默认)", @"2 秒 (节能)", @"5 秒 (低占)"];
    static const NSInteger kRateTags[3] = { 1, 2, 5 };
    for (int i = 0; i < 3; i++) {
        NSMenuItem *ri = [[NSMenuItem alloc] initWithTitle:rateTitles[i]
                                                    action:@selector(changeRefreshRateAction:)
                                             keyEquivalent:@""];
        ri.tag = kRateTags[i];
        ri.target = self;
        ri.state = (i == 0) ? NSControlStateValueOn : NSControlStateValueOff;
        [rateMenu addItem:ri];
        _rateItems[i] = ri;
    }
    rateRoot.submenu = rateMenu;
    [menu addItem:rateRoot];

    [menu addItem:[NSMenuItem separatorItem]];
    _gpuToggleItem = [menu addItemWithTitle:@"⏻ 停用 Lisuan 7G100 (双卡)" action:@selector(toggleGpuDisableAction:) keyEquivalent:@"d"];
    _gpuToggleItem.hidden = YES;
    _autoBoostItem = [menu addItemWithTitle:@"⚡ 自动动态 Boost (负载自动 1998 MHz)" action:@selector(toggleAutoBoostAction:) keyEquivalent:@"a"];
    _autoBoostItem.hidden = YES;
    _boostItem = [menu addItemWithTitle:@"🔒 手动锁定 Boost Lock (1998 MHz)" action:@selector(toggleBoostAction:) keyEquivalent:@"b"];
    _boostItem.hidden = YES;
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItemWithTitle:@"退出 LisuanMonitor" action:@selector(terminate:) keyEquivalent:@"q"];
    _statusItem.menu = menu;
}

- (NSTimeInterval)effectivePollIntervalForVisible:(BOOL)visible {
    if (visible) return _refreshInterval;
    return (_refreshInterval < 3.0) ? 3.0 : _refreshInterval;
}

- (void)rescheduleTimerForVisible:(BOOL)visible {
    NSTimeInterval want = [self effectivePollIntervalForVisible:visible];
    if (_uiTimer && fabs(_activeTimerInterval - want) < 0.01) return;
    if (_uiTimer) {
        [_uiTimer invalidate];
        _uiTimer = nil;
    }
    _activeTimerInterval = want;
    _uiTimer = [NSTimer scheduledTimerWithTimeInterval:want
                                                target:self
                                              selector:@selector(timerTick)
                                              userInfo:nil
                                               repeats:YES];
    _uiTimer.tolerance = want * 0.2;
    [[NSRunLoop mainRunLoop] addTimer:_uiTimer forMode:NSRunLoopCommonModes];
}

- (void)requestRefreshFull:(BOOL)fullDetail refreshPCI:(BOOL)refreshPCI {
    if (_pollInFlight) return;
    _pollInFlight = YES;
    __weak typeof(self) weakSelf = self;
    dispatch_async(_pollQueue, ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        GpuSnapshot snap = [s collectSnapshotFull:fullDetail refreshPCI:refreshPCI];
        dispatch_async(dispatch_get_main_queue(), ^{
            s->_pollInFlight = NO;
            [s applySnapshot:&snap];
        });
    });
}

- (void)timerTick {
    BOOL winVisible = (_win != nil && _win.isVisible && !_win.isMiniaturized);
    [self rescheduleTimerForVisible:winVisible];
    [self requestRefreshFull:winVisible refreshPCI:NO];
}

- (void)showWindowAction:(id)sender {
    (void)sender;
    [_win makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [self rescheduleTimerForVisible:YES];
    [self requestRefreshFull:YES refreshPCI:NO];
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    [self rescheduleTimerForVisible:NO];
}

- (void)windowDidMiniaturize:(NSNotification *)notification {
    (void)notification;
    [self rescheduleTimerForVisible:NO];
}

- (void)windowDidDeminiaturize:(NSNotification *)notification {
    (void)notification;
    [self rescheduleTimerForVisible:YES];
    [self requestRefreshFull:YES refreshPCI:NO];
}

- (void)changeRefreshRateAction:(id)sender {
    NSMenuItem *item = (NSMenuItem *)sender;
    NSInteger sec = item.tag;
    if (sec != 1 && sec != 2 && sec != 5) sec = 1;
    _refreshInterval = (NSTimeInterval)sec;
    for (int i = 0; i < 3; i++) {
        _rateItems[i].state = (_rateItems[i].tag == sec) ? NSControlStateValueOn : NSControlStateValueOff;
    }
    BOOL winVisible = (_win != nil && _win.isVisible && !_win.isMiniaturized);
    [self rescheduleTimerForVisible:winVisible];
    [self requestRefreshFull:winVisible refreshPCI:NO];
}

- (void)toggleFloatAction:(id)sender {
    (void)sender;
    BOOL isFloating = (_win.level == NSFloatingWindowLevel);
    _win.level = isFloating ? NSNormalWindowLevel : NSFloatingWindowLevel;
    _floatItem.state = isFloating ? NSControlStateValueOff : NSControlStateValueOn;
}

- (void)updateBoostButtons:(const GpuSnapshot *)snap winVisible:(BOOL)winVisible {
    BOOL hasBoost = snap->hasBoost && !snap->gpuDisabled && !snap->gpuFaulted;
    BOOL lockOn   = snap->boostOn;
    BOOL hasAuto  = snap->hasAutoBoost && !snap->gpuDisabled && !snap->gpuFaulted;
    BOOL autoOn   = snap->autoBoostOn;
    BOOL hwActive = snap->boostActive;

    BOOL controlsLocked = (_boostBusy || _sheetOpen);
    BOOL showGpuToggle = (snap->hasOtherGpu || snap->gpuDisabled || snap->gpuFaulted);

    if (_btnStateValid &&
        _btnPrevHasBoost == hasBoost &&
        _btnPrevLockOn == lockOn &&
        _btnPrevHasAuto == hasAuto &&
        _btnPrevAutoOn == autoOn &&
        _btnPrevHwActive == hwActive &&
        _btnPrevLocked == controlsLocked &&
        _btnPrevShowGpu == showGpuToggle &&
        _btnPrevFaulted == snap->gpuFaulted &&
        _btnPrevDisabled == snap->gpuDisabled &&
        _btnPrevSwitches == snap->autoBoostSwitches &&
        (!winVisible || _btnPrevWinVisible)) {
        return;
    }
    _btnStateValid     = YES;
    _btnPrevHasBoost   = hasBoost;
    _btnPrevLockOn     = lockOn;
    _btnPrevHasAuto    = hasAuto;
    _btnPrevAutoOn     = autoOn;
    _btnPrevHwActive   = hwActive;
    _btnPrevLocked     = controlsLocked;
    _btnPrevShowGpu    = showGpuToggle;
    _btnPrevFaulted    = snap->gpuFaulted;
    _btnPrevDisabled   = snap->gpuDisabled;
    _btnPrevSwitches   = snap->autoBoostSwitches;
    _btnPrevWinVisible = winVisible;

    _gpuToggleItem.hidden = !showGpuToggle;
    _boostItem.hidden     = !hasBoost;
    _autoBoostItem.hidden = !hasAuto;
    NSString *otherName = snap->otherGpuName[0]
                        ? [NSString stringWithUTF8String:snap->otherGpuName]
                        : @"其他显卡";
    if (showGpuToggle) {
        _gpuToggleItem.enabled = !controlsLocked;
        if (snap->gpuFaulted) {
            _gpuToggleItem.title = @"↻ 解除 7G100 故障离线状态";
        } else if (snap->gpuDisabled) {
            _gpuToggleItem.title = @"▶ 重新启用 Lisuan 7G100";
        } else {
            _gpuToggleItem.title = [NSString stringWithFormat:@"⏻ 停用 Lisuan 7G100 (保留 %@)", otherName];
        }
    }
    if (hasBoost) {
        _boostItem.state   = lockOn ? NSControlStateValueOn : NSControlStateValueOff;
        _boostItem.enabled = !controlsLocked;
    }
    if (hasAuto) {
        _autoBoostItem.state   = autoOn ? NSControlStateValueOn : NSControlStateValueOff;
        _autoBoostItem.enabled = !controlsLocked;
    }

    if (!winVisible) return;

    _gpuToggleBtn.hidden  = !showGpuToggle;
    if (showGpuToggle) {
        _gpuToggleBtn.enabled  = !controlsLocked;
        NSString *gTitle = nil;
        NSColor *gFg = nil;
        CGColorRef gBg = NULL;
        CGColorRef gBorder = NULL;
        if (_boostBusy) {
            gTitle  = @"切换中…";
            gFg     = colMuted();
            gBg     = colPillNeutralBg().CGColor;
            gBorder = colPillNeutralBorder().CGColor;
        } else if (snap->gpuFaulted) {
            gTitle  = @"↻ 恢复 7G100";
            gFg     = colRed();
            gBg     = colPillRedBg().CGColor;
            gBorder = [colRed() colorWithAlphaComponent:0.85].CGColor;
            _gpuToggleBtn.toolTip = [NSString stringWithFormat:
                @"7G100 故障熔断已触发（原因：%s），点击尝试解除离线状态；若硬件已掉线请冷重启",
                snap->faultReason];
        } else if (snap->gpuDisabled) {
            gTitle  = @"▶ 启用 7G100";
            gFg     = colGreen();
            gBg     = colPillGreenBg().CGColor;
            gBorder = [colGreen() colorWithAlphaComponent:0.85].CGColor;
            _gpuToggleBtn.toolTip = @"重新启用 7G100：恢复显示输出（自动重探 DP 热插拔）与新应用 Metal/Vulkan/VPU 加速";
        } else {
            gTitle  = @"⏻ 停用 7G100";
            gFg     = colPillRedSoftFg();
            gBg     = colPillRedSoftBg().CGColor;
            gBorder = [colRed() colorWithAlphaComponent:0.65].CGColor;
            _gpuToggleBtn.toolTip = [NSString stringWithFormat:
                @"双卡模式（检测到 %@）：软停用 7G100（断开 7G100 显示输出、降频待机、新应用改用 %@；不强杀已运行进程）",
                otherName, otherName];
        }
        NSAttributedString *gat = [[NSAttributedString alloc] initWithString:gTitle attributes:@{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: gFg,
        }];
        _gpuToggleBtn.attributedTitle = gat;
        _gpuToggleBtn.layer.backgroundColor = gBg;
        _gpuToggleBtn.layer.borderColor = gBorder;
    }

    _boostBtn.hidden      = !hasBoost;
    _autoBoostBtn.hidden  = !hasAuto;

    /* Dynamically right-align visible header capsule buttons so hiding Boost leaves zero empty gap */
    {
        CGFloat rightX = _win.contentView.bounds.size.width - 20.0;
        CGFloat btnY   = _themeBtn.frame.origin.y;
        {
            NSRect f = NSMakeRect(rightX - 66.0, btnY, 66.0, 22.0);
            if (!NSEqualRects(_themeBtn.frame, f)) _themeBtn.frame = f;
            rightX -= 74.0;
        }
        if (hasBoost) {
            NSRect f = NSMakeRect(rightX - 110.0, btnY, 110.0, 22.0);
            if (!NSEqualRects(_boostBtn.frame, f)) _boostBtn.frame = f;
            rightX -= 118.0;
        }
        if (hasAuto) {
            NSRect f = NSMakeRect(rightX - 114.0, btnY, 114.0, 22.0);
            if (!NSEqualRects(_autoBoostBtn.frame, f)) _autoBoostBtn.frame = f;
            rightX -= 122.0;
        }
        if (showGpuToggle) {
            NSRect f = NSMakeRect(rightX - 126.0, btnY, 126.0, 22.0);
            if (!NSEqualRects(_gpuToggleBtn.frame, f)) _gpuToggleBtn.frame = f;
        }
    }

    if (hasBoost) {
        _boostBtn.enabled  = !controlsLocked;
        NSString *title = _boostBusy ? @"切换中…"
                        : (hasAuto ? (lockOn ? @"🔒 Lock ON" : @"🔒 Lock OFF")
                                   : (lockOn ? @"⚡ Boost ON" : @"⚡ Boost OFF"));
        NSColor *fg = _boostBusy ? colMuted() : (lockOn ? colAmber() : colPillNeutralFg());
        NSAttributedString *at = [[NSAttributedString alloc] initWithString:title attributes:@{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: fg,
        }];
        _boostBtn.attributedTitle = at;
        _boostBtn.layer.backgroundColor = lockOn ? colPillAmberBg().CGColor : colPillNeutralBg().CGColor;
        _boostBtn.layer.borderColor = lockOn
            ? [colAmber() colorWithAlphaComponent:0.85].CGColor
            : colPillNeutralBorder().CGColor;
    }

    if (hasAuto) {
        _autoBoostBtn.enabled  = !controlsLocked;
        BOOL autoEngaged = (autoOn && !lockOn && hwActive);
        NSString *aTitle = _boostBusy ? @"切换中…"
                         : (autoOn ? (lockOn ? @"⚡ Auto(已锁)"
                                             : (autoEngaged ? @"⚡ Auto·1998" : @"⚡ Auto ON"))
                                   : @"Auto OFF");
        NSColor *aFg = _boostBusy ? colMuted()
                     : (autoEngaged ? colAmber()
                                    : (autoOn ? colCyan() : colPillNeutralFg()));
        NSAttributedString *aat = [[NSAttributedString alloc] initWithString:aTitle attributes:@{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: aFg,
        }];
        _autoBoostBtn.attributedTitle = aat;
        _autoBoostBtn.layer.backgroundColor = autoEngaged
            ? colPillAmberBg().CGColor
            : (autoOn ? colPillCyanBg().CGColor : colPillNeutralBg().CGColor);
        _autoBoostBtn.layer.borderColor = autoEngaged
            ? [colAmber() colorWithAlphaComponent:0.85].CGColor
            : (autoOn ? [colCyan() colorWithAlphaComponent:0.75].CGColor
                      : colPillNeutralBorder().CGColor);
        _autoBoostBtn.toolTip = [NSString stringWithFormat:
            @"自动动态 MCU Boost（负载 ≥50%% 持续 200ms 自动 1998 MHz，空闲 <25%% 持续 2.5s 自动回落 1836 MHz；累计切换 %u 次）",
            snap->autoBoostSwitches];
    }
}

- (BOOL)canTriggerControlAction {
    if (_boostBusy || _sheetOpen || _win.attachedSheet != nil) return NO;
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (now - _lastControlTime < 0.4) return NO;
    return YES;
}

- (void)presentSafeAlert:(NSAlert *)al completion:(void (^ _Nullable)(NSModalResponse))handler {
    if (_sheetOpen || _win.attachedSheet != nil) {
        if (handler) handler(NSModalResponseCancel);
        return;
    }
    _sheetOpen = YES;
    if (_win.isVisible && !_win.isMiniaturized) {
        [al beginSheetModalForWindow:_win completionHandler:^(NSModalResponse resp) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self->_sheetOpen = NO;
                if (handler) handler(resp);
            });
        }];
    } else {
        NSModalResponse resp = [al runModal];
        _sheetOpen = NO;
        if (handler) handler(resp);
    }
}

- (void)applySysctlToggle:(const char *)oid target:(int)target failTitle:(NSString *)failTitle {
    if (![self canTriggerControlAction]) return;
    _boostBusy = YES;
    _lastControlTime = CFAbsoluteTimeGetCurrent();
    BOOL winVisible = (_win != nil && _win.isVisible && !_win.isMiniaturized);
    if (_hasLastSnap) [self updateBoostButtons:&_lastSnap winVisible:winVisible];
    NSString *oidStr = [NSString stringWithUTF8String:oid];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        BOOL ok = NO;
        BOOL cancelled = NO;
        NSString *errMsg = nil;
        int newVal = target;
        if (sysctlbyname(oidStr.UTF8String, NULL, NULL, &newVal, sizeof(newVal)) == 0) {
            ok = YES;
        } else {
            NSTask *task = [[NSTask alloc] init];
            task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
            NSString *script = [NSString stringWithFormat:
                @"do shell script \"/usr/sbin/sysctl -w %@=%d\" with administrator privileges",
                oidStr, target];
            task.arguments = @[ @"-e", script ];
            NSPipe *errPipe = [NSPipe pipe];
            task.standardError = errPipe;
            task.standardOutput = [NSPipe pipe];
            NSError *launchErr = nil;
            if ([task launchAndReturnError:&launchErr]) {
                [task waitUntilExit];
                if (task.terminationStatus == 0) {
                    ok = YES;
                } else {
                    NSData *ed = [errPipe.fileHandleForReading readDataToEndOfFile];
                    NSString *es = [[NSString alloc] initWithData:ed encoding:NSUTF8StringEncoding] ?: @"";
                    if ([es containsString:@"-128"] || [es containsString:@"User canceled"] || [es containsString:@"用户已取消"]) {
                        cancelled = YES;
                    } else {
                        errMsg = [es stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                    }
                }
            } else {
                errMsg = launchErr.localizedDescription;
            }
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            self->_boostBusy = NO;
            self->_lastControlTime = CFAbsoluteTimeGetCurrent();
            BOOL vis = (self->_win != nil && self->_win.isVisible && !self->_win.isMiniaturized);
            [self requestRefreshFull:vis refreshPCI:NO];
            if (!ok && !cancelled && errMsg.length > 0) {
                NSAlert *al = [[NSAlert alloc] init];
                al.messageText = failTitle;
                al.informativeText = errMsg;
                al.alertStyle = NSAlertStyleWarning;
                [self presentSafeAlert:al completion:nil];
            }
        });
    });
}

- (void)toggleBoostAction:(id)sender {
    (void)sender;
    if (![self canTriggerControlAction]) return;
    if (_hasLastSnap && !_lastSnap.boostSupported) return;
    uint32_t cap = 0;
    if (readSysctlU32("debug.lsdrm_boost_cap", &cap) && cap == 0) return;
    uint32_t cur = 0;
    if (!readSysctlU32("debug.lsdrm_boost", &cur)) return;
    [self applySysctlToggle:"debug.lsdrm_boost" target:(cur ? 0 : 1) failTitle:@"切换 Boost Lock 失败"];
}

- (void)toggleAutoBoostAction:(id)sender {
    (void)sender;
    if (![self canTriggerControlAction]) return;
    if (_hasLastSnap && !_lastSnap.boostSupported) return;
    uint32_t cap = 0;
    if (readSysctlU32("debug.lsdrm_boost_cap", &cap) && cap == 0) return;
    uint32_t cur = 0;
    if (!readSysctlU32("debug.lsdrm_auto_boost", &cur)) return;
    [self applySysctlToggle:"debug.lsdrm_auto_boost" target:(cur ? 0 : 1) failTitle:@"切换自动动态 Boost 失败"];
}

- (void)runAdminShellCommand:(NSString *)shellCmd failTitle:(NSString *)failTitle {
    // Callers (toggleGpuDisableAction:) already passed canTriggerControlAction and stamped
    // _lastControlTime before the async snapshot/confirmation step; re-checking the 0.4s
    // debounce here swallowed immediate re-enable clicks (~5ms later) and fast sheet confirms.
    if (_boostBusy) return;
    _boostBusy = YES;
    _lastControlTime = CFAbsoluteTimeGetCurrent();
    BOOL winVisible = (_win != nil && _win.isVisible && !_win.isMiniaturized);
    if (_hasLastSnap) [self updateBoostButtons:&_lastSnap winVisible:winVisible];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        BOOL ok = NO;
        BOOL cancelled = NO;
        NSString *errMsg = nil;

        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
        NSString *escaped = [shellCmd stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
        escaped = [escaped stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
        NSString *script = [NSString stringWithFormat:@"do shell script \"%@\" with administrator privileges", escaped];
        task.arguments = @[ @"-e", script ];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardError = errPipe;
        task.standardOutput = [NSPipe pipe];
        NSError *launchErr = nil;
        if ([task launchAndReturnError:&launchErr]) {
            [task waitUntilExit];
            if (task.terminationStatus == 0) {
                ok = YES;
            } else {
                NSData *ed = [errPipe.fileHandleForReading readDataToEndOfFile];
                NSString *es = [[NSString alloc] initWithData:ed encoding:NSUTF8StringEncoding] ?: @"";
                if ([es containsString:@"-128"] || [es containsString:@"User canceled"] || [es containsString:@"用户已取消"]) {
                    cancelled = YES;
                } else {
                    errMsg = [es stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                }
            }
        } else {
            errMsg = launchErr.localizedDescription;
        }

        dispatch_async(dispatch_get_main_queue(), ^{
            self->_boostBusy = NO;
            self->_lastControlTime = CFAbsoluteTimeGetCurrent();
            BOOL vis = (self->_win != nil && self->_win.isVisible && !self->_win.isMiniaturized);
            [self requestRefreshFull:vis refreshPCI:YES];
            if (!ok && !cancelled && errMsg.length > 0) {
                NSAlert *al = [[NSAlert alloc] init];
                al.messageText = failTitle;
                al.informativeText = errMsg;
                al.alertStyle = NSAlertStyleWarning;
                [self presentSafeAlert:al completion:nil];
            }
        });
    });
}

- (void)toggleGpuDisableAction:(id)sender {
    (void)sender;
    if (![self canTriggerControlAction]) return;
    _lastControlTime = CFAbsoluteTimeGetCurrent();

    dispatch_async(_pollQueue, ^{
        GpuSnapshot snap;
        memset(&snap, 0, sizeof(snap));
        queryIOKitPCI(&snap);
        snap.otherOnlineDisplays = countNonLisuanOnlineDisplays();
        snap.markerDisabled = (access(LS_GPU_DISABLED_MARKER, F_OK) == 0);
        uint32_t drmDis = 0, fbDis = 0, faultVal = 0;
        if (readSysctlU32("debug.lsdrm_disabled", &drmDis)) snap.drmDisabled = (drmDis != 0);
        if (readSysctlU32("debug.lsgopfb_disable", &fbDis)) snap.fbDisabled = (fbDis != 0);
        snap.gpuDisabled = (snap.markerDisabled || snap.drmDisabled || snap.fbDisabled);
        if (readSysctlU32("debug.lsdrm_faulted", &faultVal) && faultVal != 0) snap.gpuFaulted = YES;

        dispatch_async(dispatch_get_main_queue(), ^{
            NSString *otherName = snap.otherGpuName[0]
                                ? [NSString stringWithUTF8String:snap.otherGpuName]
                                : @"其他显卡";

            if (snap.gpuDisabled || snap.gpuFaulted) {
                NSString *cmd = @"/bin/rm -f /Library/GPUBundles/ls-gpu-disabled && "
                                @"(/usr/sbin/sysctl -w debug.lsdrm_fault_clear=1 >/dev/null 2>&1 || true) && "
                                @"(/usr/sbin/sysctl -w debug.lsdrm_disabled=0 >/dev/null 2>&1 || true) && "
                                @"(/usr/sbin/sysctl -w debug.lsgopfb_disable=0 >/dev/null 2>&1 || true)";
                [self runAdminShellCommand:cmd failTitle:@"重新启用 Lisuan 7G100 失败"];
                return;
            }

            if (!snap.hasOtherGpu) {
                NSAlert *al = [[NSAlert alloc] init];
                al.messageText = @"当前为单显卡环境，无法停用 7G100";
                al.informativeText = @"仅当系统同时存在其他独立/集成显卡时，才允许单独关闭 Lisuan 7G100。";
                al.alertStyle = NSAlertStyleWarning;
                [self presentSafeAlert:al completion:nil];
                return;
            }

            if (snap.otherOnlineDisplays <= 0) {
                NSAlert *al = [[NSAlert alloc] init];
                al.messageText = @"无法停用 Lisuan 7G100（防黑屏保护）";
                al.informativeText = [NSString stringWithFormat:
                    @"未检测到 %@ 上有已点亮的在线显示器。\n\n为防止停用 7G100 后整个系统黑屏，请先将至少一台显示器接入 %@ 并确认显示正常，再执行停用。",
                    otherName, otherName];
                al.alertStyle = NSAlertStyleWarning;
                [self presentSafeAlert:al completion:nil];
                return;
            }

            NSAlert *confirm = [[NSAlert alloc] init];
            confirm.messageText = @"停用 Lisuan 7G100 独立显卡？";
            confirm.informativeText = [NSString stringWithFormat:
                @"已检测到 %@ 上有 %d 台在线显示器。\n\n停用后将立即：\n• 断开 7G100 的显示输出（窗口自动移至 %@）\n• 将 7G100 降频至待机状态\n• 阻止新启动的 Metal / Vulkan / VPU 任务使用 7G100（改用 %@）\n\n不会强杀已运行的进程，可随时点击「启用 7G100」立即恢复。",
                otherName, snap.otherOnlineDisplays, otherName, otherName];
            confirm.alertStyle = NSAlertStyleInformational;
            [confirm addButtonWithTitle:@"停用 7G100"];
            [confirm addButtonWithTitle:@"取消"];

            [self presentSafeAlert:confirm completion:^(NSModalResponse resp) {
                if (resp != NSAlertFirstButtonReturn) return;
                NSString *cmd = @"/usr/bin/touch /Library/GPUBundles/ls-gpu-disabled && "
                                @"/bin/chmod 644 /Library/GPUBundles/ls-gpu-disabled && "
                                @"(/usr/sbin/sysctl -w debug.lsgopfb_disable=1 >/dev/null 2>&1 || true) && "
                                @"(/usr/sbin/sysctl -w debug.lsdrm_disabled=1 >/dev/null 2>&1 || true)";
                [self runAdminShellCommand:cmd failTitle:@"停用 Lisuan 7G100 失败"];
            }];
        });
    });
}

- (void)updateDiagButtonState {
    if (_diagBtn) {
        _diagBtn.enabled = !_diagBusy;
        NSString *title = _diagBusy ? @"采集中…" : @"导出诊断";
        NSColor *fg = _diagBusy ? colMuted() : colCyan();
        _diagBtn.attributedTitle = [[NSAttributedString alloc] initWithString:title attributes:@{
            NSFontAttributeName: [NSFont systemFontOfSize:10.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: fg,
        }];
        _diagBtn.layer.backgroundColor = _diagBusy
            ? colPillSubtleBg().CGColor
            : colPillCyanBg().CGColor;
        _diagBtn.layer.borderColor = _diagBusy
            ? [colBorder() colorWithAlphaComponent:0.85].CGColor
            : [colCyan() colorWithAlphaComponent:0.75].CGColor;
    }
    if (_diagMenuItem) {
        _diagMenuItem.enabled = !_diagBusy;
        _diagMenuItem.title = _diagBusy ? @"正在采集诊断报告…" : @"导出完整诊断报告…";
    }
}

+ (NSString *)buildDiagnosticReportWithSnapshot:(const GpuSnapshot *)snap {
    NSMutableString *out = [NSMutableString stringWithCapacity:16384];
    NSDateFormatter *df = [[NSDateFormatter alloc] init];
    df.dateFormat = @"yyyy-MM-dd HH:mm:ss Z";
    NSString *nowStr = [df stringFromDate:[NSDate date]];
    NSString *appVer = [[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"1.0.8";

    [out appendFormat:@"====================================================================\n"];
    [out appendFormat:@"Lisuan LX 7G100 macOS Driver Diagnostic Report (LisuanMonitor %@)\n", appVer];
    [out appendFormat:@"Captured : %@\n", nowStr];
    [out appendFormat:@"====================================================================\n\n"];

    [out appendString:@"[1] System & Kernel\n"];
    NSString *swv = [runReadOnlyCommand(@"/usr/bin/sw_vers", @[], 3.0)
                     stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    NSString *una = [runReadOnlyCommand(@"/usr/bin/uname", @[@"-a"], 3.0)
                     stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
    if (swv.length > 0) [out appendFormat:@"%@\n", swv];
    if (una.length > 0) [out appendFormat:@"uname: %@\n", una];
    [out appendString:@"\n"];

    [out appendString:@"[2] Loaded Lisuan Kernel Extensions (kmutil showloaded)\n"];
    NSString *km = runReadOnlyCommand(@"/usr/bin/kmutil", @[@"showloaded", @"--list-only"], 4.0);
    BOOL foundKext = NO;
    for (NSString *line in [km componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        if ([line containsString:@"com.lisuan."]) {
            [out appendFormat:@"%@\n", line];
            foundKext = YES;
        }
    }
    if (!foundKext) [out appendString:@"(none detected or kmutil unavailable)\n"];
    [out appendString:@"\n"];

    [out appendString:@"[3] User-Space GPU Bundles (/Library/GPUBundles)\n"];
    NSArray<NSString *> *bins = @[
        @"/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver",
        @"/Library/GPUBundles/nvmtl/libnvmtl_translate.dylib",
        @"/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib",
        @"/Library/GPUBundles/nvmtl/liblsvt_h264.dylib",
    ];
    for (NSString *path in bins) {
        if (access(path.UTF8String, R_OK) != 0) {
            [out appendFormat:@"  %-58s : (missing)\n", path.lastPathComponent.UTF8String];
            continue;
        }
        NSString *ot = runReadOnlyCommand(@"/usr/bin/otool", @[@"-l", path], 3.0);
        NSString *uuid = @"(unknown)";
        for (NSString *line in [ot componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
            NSString *tr = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
            if ([tr hasPrefix:@"uuid "]) {
                uuid = [tr substringFromIndex:5];
                break;
            }
        }
        [out appendFormat:@"  %-28s : UUID=%@\n", path.lastPathComponent.UTF8String, uuid];
    }
    [out appendString:@"\n"];

    [out appendString:@"[4] Hardware, Sensors & Health Summary\n"];
    uint64_t repVram = (snap->hasSensors && snap->s.vram_total_bytes > 0) ? snap->s.vram_total_bytes : snap->pciVramBytes;
    [out appendFormat:@"  GPU Device   : %s (VRAM=%.2f GiB, pure sysctl/IOKit mode)\n",
     snap->gpuModelName[0] ? snap->gpuModelName : "Lisuan 7G100 Series",
     (double)repVram / (1024.0 * 1024.0 * 1024.0)];
    [out appendFormat:@"  PCIe Device  : %04x:%04x (%s)  DualGPU=%s (%s, otherDisplays=%d)\n",
     snap->pciVendor, snap->pciDevice, snap->pciPath,
     snap->hasOtherGpu ? "YES" : "NO",
     snap->otherGpuName[0] ? snap->otherGpuName : "none",
     snap->otherOnlineDisplays];
    [out appendFormat:@"  7G100 State  : %s (faulted=%d reason=%s trips=%u disabled=%d)\n",
     snap->gpuFaulted ? "FAULTED_OFFLINE" : (snap->gpuDisabled ? "SOFT_DISABLED" : "ACTIVE"),
     snap->gpuFaulted ? 1 : 0, snap->faultReason, snap->faultTrips, snap->gpuDisabled ? 1 : 0];
    if (snap->hasSensors) {
        BOOL mcuTmo = ((snap->s.valid_mask & LS_SENSOR_FLAG_MCU_TIMEOUT) != 0u);
        uint32_t tSum = 0u, tCnt = 0u;
        BOOL badDiode = NO;
        for (int k = 0; k < 6; k++) {
            uint32_t t = snap->s.therm[k];
            if (t >= 125u) { badDiode = YES; break; }
            if (t >= 1u) { tSum += t; tCnt++; }
        }
        uint32_t avg = (!mcuTmo && !badDiode && tCnt > 0u) ? ((tSum + tCnt / 2u) / tCnt) : 0u;
        [out appendFormat:@"  Firmware     : %s%s\n", snap->s.fm_version, mcuTmo ? "  [MCU_TIMEOUT]" : ""];
        [out appendFormat:@"  Thermal      : Avg %u C (valid=%u/6) [T0=%u T1=%u T2=%u T3=%u T4=%u T5=%u] Max=%u/%u/%u/%u/%u/%u\n",
         avg, (!mcuTmo && !badDiode) ? tCnt : 0u,
         snap->s.therm[0], snap->s.therm[1], snap->s.therm[2],
         snap->s.therm[3], snap->s.therm[4], snap->s.therm[5],
         snap->s.therm_max[0], snap->s.therm_max[1], snap->s.therm_max[2],
         snap->s.therm_max[3], snap->s.therm_max[4], snap->s.therm_max[5]];
        [out appendFormat:@"  Power / Fan  : Total %u W (Eng %u W, Mem %u W) · %u/%u mV · %u RPM\n",
         snap->s.total_power_w, snap->s.engine_power_w, snap->s.mem_power_w,
         snap->s.engine_voltage_mv, snap->s.soc_voltage_mv, snap->s.fan_rpm];
        [out appendFormat:@"  Clocks (MHz) : GPC=%u CGM=%u GL2=%u MHB=%u VEM=%u VDD0=%u VDD1=%u\n",
         snap->s.gpc_clk_mhz, snap->s.cgm_clk_mhz, snap->s.gl2_clk_mhz,
         snap->s.mhb_clk_mhz, snap->s.vem_clk_mhz, snap->s.vdd0_clk_mhz, snap->s.vdd1_clk_mhz];
        [out appendFormat:@"  VRAM         : Vis %.1f MiB + High %.1f MiB / %.2f GiB (MHB=%u)\n",
         (double)snap->s.vram_used_vis_bytes / (1024.0 * 1024.0),
         (double)snap->s.vram_used_invis_bytes / (1024.0 * 1024.0),
         (double)snap->s.vram_total_bytes / (1024.0 * 1024.0 * 1024.0),
         snap->s.mhb_num];
    }
    [out appendFormat:@"  Health       : mhb_pf=%u mhb_cl_ill=%u reset_count=%u (last_guilty=%s) syncobj_tmo=%llu flip_tmo=%llu surf_gpu_tmo=%llu vpu_err=%llu\n",
     snap->mhbPf, snap->mhbClIll, snap->resetCount, snap->lastGuilty,
     (unsigned long long)snap->syncobjTimeouts,
     (unsigned long long)snap->flipWaitTimeouts,
     (unsigned long long)snap->surfGpuTimeouts,
     (unsigned long long)snap->vpuErrResets];
    if (snap->hasUnderflow) {
        [out appendFormat:@"  Underflow    : %s\n", snap->underflowDetail[0] ? snap->underflowDetail : "(empty)"];
    } else {
        [out appendString:@"  Underflow    : (requires LsGopFB 1.2.26+)\n"];
    }
    [out appendString:@"\n"];

    [out appendString:@"[5] Full Read-Only Kernel Sysctl Snapshot (debug.lsdrm_* / lsaccel_* / lsgopfb_*)\n"];
    NSString *allSysctl = runReadOnlyCommand(@"/usr/sbin/sysctl", @[@"debug"], 4.0);
    NSMutableArray<NSString *> *matched = [NSMutableArray array];
    for (NSString *line in [allSysctl componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        if ([line hasPrefix:@"debug.lsdrm_"] ||
            [line hasPrefix:@"debug.lsaccel_"] ||
            [line hasPrefix:@"debug.lsgopfb_"]) {
            /* Exclude raw struct/large diagnostic probe nodes that are blank or noisy */
            if ([line hasPrefix:@"debug.lsdrm_sensors:"] ||
                [line hasPrefix:@"debug.lsdrm_cf_probe:"] ||
                [line hasPrefix:@"debug.lsdrm_mmio_dump:"] ||
                [line hasPrefix:@"debug.lsdrm_pci_diag:"]) {
                continue;
            }
            [matched addObject:line];
        }
    }
    [matched sortUsingSelector:@selector(compare:)];
    for (NSString *line in matched) {
        [out appendFormat:@"  %@\n", line];
    }
    if (matched.count == 0) [out appendString:@"  (no Lisuan sysctls visible)\n"];
    return out;
}

- (void)exportDiagnosticAction:(id)sender {
    (void)sender;
    if (_diagBusy || _sheetOpen || _win.attachedSheet != nil) return;
    _diagBusy = YES;
    [self updateDiagButtonState];

    dispatch_async(_pollQueue, ^{
        GpuSnapshot snap = [self collectSnapshotFull:YES refreshPCI:YES];
        NSString *report = [LisuanMonitorApp buildDiagnosticReportWithSnapshot:&snap];
        dispatch_async(dispatch_get_main_queue(), ^{
            NSDateFormatter *df = [[NSDateFormatter alloc] init];
            df.dateFormat = @"yyyyMMdd-HHmmss";
            NSString *fname = [NSString stringWithFormat:@"Lisuan7G100-Diag-%@.txt", [df stringFromDate:[NSDate date]]];

            NSSavePanel *panel = [NSSavePanel savePanel];
            panel.title = @"导出 Lisuan 7G100 完整诊断报告";
            panel.nameFieldStringValue = fname;
            panel.canCreateDirectories = YES;
            NSString *desk = [NSSearchPathForDirectoriesInDomains(NSDesktopDirectory, NSUserDomainMask, YES) firstObject];
            if (desk.length > 0) panel.directoryURL = [NSURL fileURLWithPath:desk];

            void (^finishSave)(NSModalResponse) = ^(NSModalResponse resp) {
                NSURL *chosenURL = panel.URL;
                dispatch_async(dispatch_get_main_queue(), ^{
                    self->_sheetOpen = NO;
                    self->_diagBusy = NO;
                    [self updateDiagButtonState];
                    if (resp != NSModalResponseOK || !chosenURL) return;

                    NSError *wErr = nil;
                    BOOL ok = [report writeToURL:chosenURL atomically:YES encoding:NSUTF8StringEncoding error:&wErr];
                    NSAlert *al = [[NSAlert alloc] init];
                    if (ok) {
                        al.messageText = @"诊断报告已导出";
                        al.informativeText = [NSString stringWithFormat:@"纯只读采集已完成，已保存至：\n%@", chosenURL.path];
                        al.alertStyle = NSAlertStyleInformational;
                        [al addButtonWithTitle:@"好"];
                        [al addButtonWithTitle:@"在访达中显示"];
                        [self presentSafeAlert:al completion:^(NSModalResponse r2) {
                            if (r2 == NSAlertSecondButtonReturn) {
                                [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[chosenURL]];
                            }
                        }];
                    } else {
                        al.messageText = @"导出诊断报告失败";
                        al.informativeText = wErr.localizedDescription ?: @"无法写入目标文件";
                        al.alertStyle = NSAlertStyleWarning;
                        [self presentSafeAlert:al completion:nil];
                    }
                });
            };

            self->_sheetOpen = YES;
            if (self->_win.isVisible && !self->_win.isMiniaturized) {
                [panel beginSheetModalForWindow:self->_win completionHandler:finishSave];
            } else {
                [NSApp activateIgnoringOtherApps:YES];
                finishSave([panel runModal]);
            }
        });
    });
}

- (void)updateVramModeButtons {
    BOOL isBar0 = _vramMapView.bar0Zoom;
    NSArray<NSButton *> *btns = @[_vramFullBtn, _vramBar0Btn];
    NSArray<NSString *> *titles = @[@"全景分布", @"BAR0 256M"];
    for (NSUInteger i = 0; i < 2; i++) {
        BOOL active = (i == 0) ? !isBar0 : isBar0;
        NSButton *b = btns[i];
        NSColor *fg = active ? colCyan() : colMuted();
        b.attributedTitle = [[NSAttributedString alloc] initWithString:titles[i] attributes:@{
            NSFontAttributeName: [NSFont systemFontOfSize:10.5 weight:(active ? NSFontWeightSemibold : NSFontWeightMedium)],
            NSForegroundColorAttributeName: fg,
        }];
        b.layer.backgroundColor = active
            ? colPillCyanBg().CGColor
            : colPillSubtleBg().CGColor;
        b.layer.borderColor = active
            ? [colCyan() colorWithAlphaComponent:0.75].CGColor
            : [colBorder() colorWithAlphaComponent:0.85].CGColor;
    }
}

- (void)refreshVramDetailLine {
    NSColor *dotCol = colPurple();
    NSString *txt = [_vramMapView activeDetailText:&dotCol] ?: @"";
    if (![_vramDetailLbl.stringValue isEqualToString:txt]) {
        _vramDetailLbl.stringValue = txt;
    }
    CGColorRef wantCol = (dotCol ?: colPurple()).CGColor;
    if (!_vramDetailDot.layer.backgroundColor || !CGColorEqualToColor(_vramDetailDot.layer.backgroundColor, wantCol)) {
        _vramDetailDot.layer.backgroundColor = wantCol;
    }
}

- (void)vramModeFullAction:(id)sender {
    (void)sender;
    _vramMapView.bar0Zoom = NO;
    [self updateVramModeButtons];
    [self refreshVramDetailLine];
}

- (void)vramModeBar0Action:(id)sender {
    (void)sender;
    _vramMapView.bar0Zoom = YES;
    [self updateVramModeButtons];
    [self refreshVramDetailLine];
}

- (void)buildUI {
    const CGFloat W = 680.0, H = 874.0;
    NSRect frame = NSMakeRect(0, 0, W, H);
    _win = [[NSWindow alloc] initWithContentRect:frame
                                       styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
                                         backing:NSBackingStoreBuffered
                                           defer:NO];
    _win.title = @"Lisuan LX 7G100 — GPU 实时监控";
    _win.releasedWhenClosed = NO;
    _win.backgroundColor = colBG();
    _win.appearance = [NSAppearance appearanceNamed:(gIsDarkTheme ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua)];
    _win.titlebarAppearsTransparent = YES;
    _win.delegate = self;
    [_win center];

    NSView *root = _win.contentView;
    root.wantsLayer = YES;
    root.layer.backgroundColor = colBG().CGColor;

    CGFloat y = H - 54.0;

    /* ---- Header ---- */
    _hdrTitle = [self addThemedLabel:root frame:NSMakeRect(20, y + 18, 196, 24) text:@"Lisuan LX 7G100" size:19 weight:NSFontWeightBold muted:NO align:NSTextAlignmentLeft mono:NO];
    _hdrSub = [self addThemedLabel:root frame:NSMakeRect(20, y - 2, 435, 18) text:@"PCI 4c54:5006 · 48 CU · -- GiB GDDR6" size:11.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:NO];

    _gpuToggleBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 460, y + 19, 126, 22)];
    _gpuToggleBtn.bordered = NO;
    _gpuToggleBtn.bezelStyle = NSBezelStyleInline;
    _gpuToggleBtn.wantsLayer = YES;
    _gpuToggleBtn.layer.cornerRadius = 11.0;
    _gpuToggleBtn.layer.borderWidth = 1.0;
    _gpuToggleBtn.target = self;
    _gpuToggleBtn.action = @selector(toggleGpuDisableAction:);
    _gpuToggleBtn.hidden = YES;
    [root addSubview:_gpuToggleBtn];

    _autoBoostBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 326, y + 19, 114, 22)];
    _autoBoostBtn.bordered = NO;
    _autoBoostBtn.bezelStyle = NSBezelStyleInline;
    _autoBoostBtn.wantsLayer = YES;
    _autoBoostBtn.layer.cornerRadius = 11.0;
    _autoBoostBtn.layer.borderWidth = 1.0;
    _autoBoostBtn.target = self;
    _autoBoostBtn.action = @selector(toggleAutoBoostAction:);
    _autoBoostBtn.toolTip = @"自动动态 MCU Boost（负载自动 1998 MHz / 空闲自动回落 1836 MHz）";
    _autoBoostBtn.hidden = YES;
    [root addSubview:_autoBoostBtn];

    _boostBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 204, y + 19, 110, 22)];
    _boostBtn.bordered = NO;
    _boostBtn.bezelStyle = NSBezelStyleInline;
    _boostBtn.wantsLayer = YES;
    _boostBtn.layer.cornerRadius = 11.0;
    _boostBtn.layer.borderWidth = 1.0;
    _boostBtn.target = self;
    _boostBtn.action = @selector(toggleBoostAction:);
    _boostBtn.toolTip = @"手动常驻 7G100 MCU Boost Lock（锁定 1998 MHz / GL2 864 MHz，优先级高于 Auto）";
    _boostBtn.hidden = YES;
    [root addSubview:_boostBtn];

    _themeBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 86, y + 19, 66, 22)];
    _themeBtn.bordered = NO;
    _themeBtn.bezelStyle = NSBezelStyleInline;
    _themeBtn.wantsLayer = YES;
    _themeBtn.layer.cornerRadius = 11.0;
    _themeBtn.layer.borderWidth = 1.0;
    _themeBtn.target = self;
    _themeBtn.action = @selector(toggleThemeButtonAction:);
    [root addSubview:_themeBtn];
    [self updateThemeButtonState];

    _hdrBadge = makeLabel(NSMakeRect(W - 220, y - 2, 200, 18), @"FW: --", 11.5, NSFontWeightMedium, colCyan(), NSTextAlignmentRight, YES);
    [root addSubview:_hdrBadge];

    /* ---- Notice Banner (visible only when LsDRM < 1.2.7) ---- */
    y -= 34.0;
    _bannerBox = [[NSView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 26)];
    _bannerBox.wantsLayer = YES;
    _bannerBox.layer.cornerRadius = 6;
    _bannerBox.layer.backgroundColor = colBannerWarnBg().CGColor;
    _bannerBox.layer.borderWidth = 1.0;
    _bannerBox.layer.borderColor = [colAmber() colorWithAlphaComponent:0.5].CGColor;
    _bannerLbl = makeLabel(NSMakeRect(10, 4, W - 60, 18),
                           @"等待 LsDRM 1.2.7 传感器接口（安装 LsDRM 1.2.7 并冷启动后自动显示温度 / 风扇 / 功耗 / 频率）",
                           11, NSFontWeightMedium, colAmber(), NSTextAlignmentLeft, NO);
    [_bannerBox addSubview:_bannerLbl];
    [root addSubview:_bannerBox];

    /* ---- Row 1: 4 Hero KPI Cards ---- */
    y -= 142.0;
    CGFloat gap = 12.0;
    CGFloat cw = (W - 40.0 - gap * 3.0) / 4.0;
    CGFloat ch = 132.0;

    /* Card 1: GPU Utilization */
    CardView *c1 = [[CardView alloc] initWithFrame:NSMakeRect(20, y, cw, ch)];
    [self addThemedLabel:c1 frame:NSMakeRect(12, ch - 24, cw - 24, 16) text:@"GPU 占用率" size:11 weight:NSFontWeightSemibold muted:YES align:NSTextAlignmentLeft mono:NO];
    _utilVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- %", 22, NSFontWeightBold, colCyan(), NSTextAlignmentLeft, YES);
    _utilSub = [self addThemedLabel:c1 frame:NSMakeRect(12, ch - 74, cw - 24, 15) text:@"Ring0: -- jobs/s" size:10.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
    _utilSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 40) color:colCyan() maxValue:100.0];
    [c1 addSubview:_utilVal]; [c1 addSubview:_utilSpark];
    [root addSubview:c1];

    /* Card 2: VRAM */
    CardView *c2 = [[CardView alloc] initWithFrame:NSMakeRect(20 + (cw + gap), y, cw, ch)];
    [self addThemedLabel:c2 frame:NSMakeRect(12, ch - 24, cw - 24, 16) text:@"显存占用 (VRAM)" size:11 weight:NSFontWeightSemibold muted:YES align:NSTextAlignmentLeft mono:NO];
    _vramVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- GiB", 22, NSFontWeightBold, colPurple(), NSTextAlignmentLeft, YES);
    _vramSub = [self addThemedLabel:c2 frame:NSMakeRect(12, ch - 74, cw - 24, 15) text:@"总计 -- GiB" size:10.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
    _vramBar = [[ThinBarView alloc] initWithFrame:NSMakeRect(10, 52, cw - 20, 5)];
    _vramBar.barColor = colPurple();
    _vramSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 36) color:colPurple() maxValue:12288.0];
    [c2 addSubview:_vramVal]; [c2 addSubview:_vramBar]; [c2 addSubview:_vramSpark];
    [root addSubview:c2];

    /* Card 3: Core Temp */
    CardView *c3 = [[CardView alloc] initWithFrame:NSMakeRect(20 + (cw + gap) * 2, y, cw, ch)];
    [self addThemedLabel:c3 frame:NSMakeRect(12, ch - 24, cw - 24, 16) text:@"核心温度 (均温)" size:11 weight:NSFontWeightSemibold muted:YES align:NSTextAlignmentLeft mono:NO];
    _tempVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- °C", 22, NSFontWeightBold, colGreen(), NSTextAlignmentLeft, YES);
    _tempSub = [self addThemedLabel:c3 frame:NSMakeRect(12, ch - 74, cw - 24, 15) text:@"峰值: -- °C" size:10.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
    _tempSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 40) color:colGreen() maxValue:100.0];
    [c3 addSubview:_tempVal]; [c3 addSubview:_tempSpark];
    [root addSubview:c3];

    /* Card 4: Power & Fan */
    CardView *c4 = [[CardView alloc] initWithFrame:NSMakeRect(20 + (cw + gap) * 3, y, cw, ch)];
    _pwrCardTitle = [self addThemedLabel:c4 frame:NSMakeRect(12, ch - 24, cw - 24, 16) text:@"功耗 & 风扇" size:11 weight:NSFontWeightSemibold muted:YES align:NSTextAlignmentLeft mono:NO];
    _pwrVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- W", 22, NSFontWeightBold, colAmber(), NSTextAlignmentLeft, YES);
    _pwrSub = [self addThemedLabel:c4 frame:NSMakeRect(12, ch - 74, cw - 24, 15) text:@"风扇: -- RPM" size:10.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
    _pwrSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 40) color:colAmber() maxValue:250.0];
    [c4 addSubview:_pwrVal]; [c4 addSubview:_pwrSpark];
    [root addSubview:c4];

    /* ---- Row 2: 6-Channel Die Thermal Strip (clean numeric readout without progress bars) ---- */
    y -= 82.0;
    CardView *thermCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 70)];
    [self addThemedLabel:thermCard frame:NSMakeRect(14, 46, 320, 18) text:@"片上 6 路温度传感器 (Die Thermal Zones)" size:12 weight:NSFontWeightSemibold muted:NO align:NSTextAlignmentLeft mono:NO];
    CGFloat tw = (W - 40 - 28 - 5 * 10.0) / 6.0;
    for (int i = 0; i < 6; i++) {
        CGFloat tx = 14.0 + i * (tw + 10.0);
        _tCur[i] = makeLabel(NSMakeRect(tx, 22, tw, 22), @"--°C", 15, NSFontWeightBold, colGreen(), NSTextAlignmentLeft, YES);
        [thermCard addSubview:_tCur[i]];
        _tMax[i] = [self addThemedLabel:thermCard frame:NSMakeRect(tx, 7, tw, 13) text:@"Max --°" size:9.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
    }
    [root addSubview:thermCard];

    /* ---- Row 3: Two-Column Detail Cards (Clocks | Power/Voltage/Display) ---- */
    y -= 224.0;
    CGFloat halfW = (W - 40.0 - 12.0) / 2.0;
    CGFloat dH = 212.0;

    CardView *clkCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, halfW, dH)];
    [self addThemedLabel:clkCard frame:NSMakeRect(14, dH - 28, halfW - 28, 18) text:@"模块频率 (Module Clocks)" size:12 weight:NSFontWeightSemibold muted:NO align:NSTextAlignmentLeft mono:NO];
    NSArray *clkNames = @[@"GPC (Engine 引擎)", @"CGM (全局时钟)", @"GL2 (L2 缓存)", @"MHB (显存控制器)", @"VEM (视频编码)", @"VDD0 (视频解码0)", @"VDD1 (视频解码1)"];
    for (int i = 0; i < 7; i++) {
        CGFloat ry = dH - 56.0 - i * 23.0;
        [self addThemedLabel:clkCard frame:NSMakeRect(14, ry, 150, 18) text:clkNames[i] size:11.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:NO];
        _clkVal[i] = makeLabel(NSMakeRect(halfW - 124, ry, 110, 18), @"-- MHz", 12, NSFontWeightSemibold, (i == 0 ? colCyan() : colText()), NSTextAlignmentRight, YES);
        [clkCard addSubview:_clkVal[i]];
    }
    [root addSubview:clkCard];

    CardView *pwrCard = [[CardView alloc] initWithFrame:NSMakeRect(20 + halfW + 12.0, y, halfW, dH)];
    [self addThemedLabel:pwrCard frame:NSMakeRect(14, dH - 28, halfW - 28, 18) text:@"供电 / 电压 & 显示合成引擎" size:12 weight:NSFontWeightSemibold muted:NO align:NSTextAlignmentLeft mono:NO];
    NSArray *pwrNames = @[@"整卡 / 核心 / 显存功耗", @"核心 / SoC 电压", @"散热风扇转速", @"LsAccel HW-BLIT 帧率", @"LsAccel Flip 帧率", @"累计合成帧数"];
    for (int i = 0; i < 6; i++) {
        CGFloat ry = dH - 58.0 - i * 26.0;
        [self addThemedLabel:pwrCard frame:NSMakeRect(14, ry, 145, 18) text:pwrNames[i] size:11.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:NO];
        _pwrDetail[i] = makeLabel(NSMakeRect(halfW - 164, ry, 150, 18), @"--", 12, NSFontWeightSemibold, colText(), NSTextAlignmentRight, YES);
        [pwrCard addSubview:_pwrDetail[i]];
    }
    [root addSubview:pwrCard];

    /* ---- Row 4: Real-Time Visual VRAM Partition Map & LsDRM Kernel Pool Card ---- */
    y -= 182.0;
    CardView *poolCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 170)];
    _vramMapTitle = [self addThemedLabel:poolCard frame:NSMakeRect(14, 144, 420, 18) text:@"显存物理分区实时分布 (12 GiB GDDR6 · 6×MHB)" size:12 weight:NSFontWeightSemibold muted:NO align:NSTextAlignmentLeft mono:NO];

    _vramFullBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 40 - 166, 143, 68, 20)];
    _vramFullBtn.bordered = NO;
    _vramFullBtn.bezelStyle = NSBezelStyleInline;
    _vramFullBtn.wantsLayer = YES;
    _vramFullBtn.layer.cornerRadius = 10.0;
    _vramFullBtn.layer.borderWidth = 1.0;
    _vramFullBtn.target = self;
    _vramFullBtn.action = @selector(vramModeFullAction:);
    [poolCard addSubview:_vramFullBtn];

    _vramBar0Btn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 40 - 92, 143, 78, 20)];
    _vramBar0Btn.bordered = NO;
    _vramBar0Btn.bezelStyle = NSBezelStyleInline;
    _vramBar0Btn.wantsLayer = YES;
    _vramBar0Btn.layer.cornerRadius = 10.0;
    _vramBar0Btn.layer.borderWidth = 1.0;
    _vramBar0Btn.target = self;
    _vramBar0Btn.action = @selector(vramModeBar0Action:);
    [poolCard addSubview:_vramBar0Btn];

    _vramMapView = [[VramMapView alloc] initWithFrame:NSMakeRect(14, 52, W - 68, 86)];
    __weak typeof(self) weakSelf = self;
    _vramMapView.onSelectionChanged = ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (s) [s refreshVramDetailLine];
    };
    [poolCard addSubview:_vramMapView];
    [self updateVramModeButtons];

    /* Selected / Hovered Zone Detail Strip */
    _vramDetailDot = [[NSView alloc] initWithFrame:NSMakeRect(14, 34, 8, 8)];
    _vramDetailDot.wantsLayer = YES;
    _vramDetailDot.layer.cornerRadius = 2.0;
    _vramDetailDot.layer.backgroundColor = colPurple().CGColor;
    [poolCard addSubview:_vramDetailDot];

    _vramDetailLbl = [self addThemedLabel:poolCard frame:NSMakeRect(27, 30, W - 82, 16) text:@"等待内核显存布局遥测…" size:10.8 weight:NSFontWeightMedium muted:NO align:NSTextAlignmentLeft mono:YES];

    /* Subtle Divider */
    NSView *poolDiv = [[NSView alloc] initWithFrame:NSMakeRect(14, 25, W - 68, 1)];
    poolDiv.wantsLayer = YES;
    poolDiv.layer.backgroundColor = [colBorder() colorWithAlphaComponent:0.65].CGColor;
    [poolCard addSubview:poolDiv];
    [_dividerViews addObject:poolDiv];

    _poolLbl = [self addThemedLabel:poolCard frame:NSMakeRect(14, 6, W - 68, 16) text:@"等待内核连接…" size:10.8 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
    [root addSubview:poolCard];

    /* ---- Row 5: Driver Health, VPU, GCE/Zero-Copy, Display/IRQ & Underflow Card (v1.0.7) ---- */
    y -= 140.0;
    CardView *healthCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 128)];
    [self addThemedLabel:healthCard frame:NSMakeRect(14, 102, 166, 18) text:@"驱动健康 & 引擎子系统" size:12 weight:NSFontWeightSemibold muted:NO align:NSTextAlignmentLeft mono:NO];
    _healthBadgeLbl = makeLabel(NSMakeRect(184, 102, 352, 18), @"● 检测中…", 11, NSFontWeightSemibold, colMuted(), NSTextAlignmentLeft, YES);
    [healthCard addSubview:_healthBadgeLbl];

    _diagBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 40 - 96, 101, 82, 20)];
    _diagBtn.bordered = NO;
    _diagBtn.bezelStyle = NSBezelStyleInline;
    _diagBtn.wantsLayer = YES;
    _diagBtn.layer.cornerRadius = 10.0;
    _diagBtn.layer.borderWidth = 1.0;
    _diagBtn.target = self;
    _diagBtn.action = @selector(exportDiagnosticAction:);
    _diagBtn.toolTip = @"纯只读采集系统/驱动/sysctl 完整诊断报告并保存（不修改任何硬件状态）";
    [healthCard addSubview:_diagBtn];
    [self updateDiagButtonState];

    _healthStripLbl = makeLabel(NSMakeRect(14, 77, W - 68, 16),
                                @"PF --  ·  CL非法 --  ·  Reset --  ·  超时 --  ·  VPU错 --  ·  Underflow --",
                                10.5, NSFontWeightMedium, colMuted(), NSTextAlignmentLeft, YES);
    [healthCard addSubview:_healthStripLbl];

    NSView *hDiv = [[NSView alloc] initWithFrame:NSMakeRect(14, 71, W - 68, 1)];
    hDiv.wantsLayer = YES;
    hDiv.layer.backgroundColor = [colBorder() colorWithAlphaComponent:0.65].CGColor;
    [healthCard addSubview:hDiv];
    [_dividerViews addObject:hDiv];

    NSArray<NSString *> *engTitles = @[@"VPU 编解码 (VC9000)", @"零拷贝 & Ring1 GCE", @"显示 & MSI 中断", @"显存换出 & 调度"];
    CGFloat eGap = 8.0;
    CGFloat eW = (W - 68.0 - 3.0 * eGap) / 4.0;
    for (int i = 0; i < 4; i++) {
        CGFloat ex = 14.0 + i * (eW + eGap);
        NSView *box = [[NSView alloc] initWithFrame:NSMakeRect(ex, 10, eW, 54)];
        box.wantsLayer = YES;
        box.layer.cornerRadius = 6.0;
        box.layer.backgroundColor = colWell().CGColor;
        box.layer.borderWidth = 0.8;
        box.layer.borderColor = [colBorder() colorWithAlphaComponent:0.75].CGColor;
        [_subBoxViews addObject:box];

        [self addThemedLabel:box frame:NSMakeRect(7, 37, eW - 14, 13) text:engTitles[i] size:9.5 weight:NSFontWeightSemibold muted:YES align:NSTextAlignmentLeft mono:NO];
        _engVal[i] = makeLabel(NSMakeRect(7, 19, eW - 14, 16), @"--", 11.5, NSFontWeightBold, colText(), NSTextAlignmentLeft, YES);
        [box addSubview:_engVal[i]];
        _engSub[i] = [self addThemedLabel:box frame:NSMakeRect(7, 4, eW - 14, 13) text:@"--" size:9.5 weight:NSFontWeightRegular muted:YES align:NSTextAlignmentLeft mono:YES];
        [healthCard addSubview:box];
    }
    [root addSubview:healthCard];
}

- (void)applySnapshot:(const GpuSnapshot *)snapPtr {
    if (!snapPtr) return;
    GpuSnapshot snap = *snapPtr;
    _lastSnap = snap;
    _hasLastSnap = YES;
    BOOL winVisible = (_win != nil && _win.isVisible && !_win.isMiniaturized);

    /* Total VRAM (dynamic: LsDRM HW sensor -> PCI VRAM,totalsize) */
    uint64_t totalVramBytes = (snap.hasSensors && snap.s.vram_total_bytes > 0) ? snap.s.vram_total_bytes
                            : snap.pciVramBytes;
    double totalGiB = (double)totalVramBytes / (1024.0 * 1024.0 * 1024.0);
    if (totalGiB < 1.0) totalGiB = 12.0;

    double usedBytes = (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POOL))
                     ? (double)(snap.s.vram_used_vis_bytes + snap.s.vram_used_invis_bytes)
                     : 0.0;
    double usedMiB = usedBytes / (1024.0 * 1024.0);
    double usedGiB = usedBytes / (1024.0 * 1024.0 * 1024.0);

    BOOL mcuTimeout = NO;
    if (snap.hasSensors) {
        if (snap.s.valid_mask & LS_SENSOR_FLAG_MCU_TIMEOUT) {
            mcuTimeout = YES;
        } else if (!snap.gpuFaulted && !snap.gpuDisabled &&
                   (snap.s.valid_mask & LS_SENSOR_VALID_FM) &&
                   !(snap.s.valid_mask & (LS_SENSOR_VALID_THERM | LS_SENSOR_VALID_FAN |
                                          LS_SENSOR_VALID_POWER | LS_SENSOR_VALID_VOLTAGE |
                                          LS_SENSOR_VALID_CLK))) {
            /* Backwards-compat with older LsDRM.kext: FM readable but all 0x*2 MCU domains empty */
            mcuTimeout = YES;
        }
    }

    double avgTemp = 0.0;
    uint32_t maxCur = 0, maxRec = 0, validTempCnt = 0;
    BOOL hasValidTherm = NO;
    if (snap.hasSensors && !mcuTimeout && (snap.s.valid_mask & LS_SENSOR_VALID_THERM)) {
        uint32_t sum = 0;
        BOOL badDiode = NO;
        for (int i = 0; i < 6; i++) {
            uint32_t t = snap.s.therm[i];
            uint32_t m = snap.s.therm_max[i];
            if (t >= 125u) {
                badDiode = YES;
                break;
            }
            if (t >= 1u) {
                sum += t;
                validTempCnt++;
                if (t > maxCur) maxCur = t;
            }
            if (m >= 1u && m <= 124u && m > maxRec) maxRec = m;
        }
        if (!badDiode && validTempCnt > 0u) {
            avgTemp = (double)sum / (double)validTempCnt;
            hasValidTherm = YES;
        }
    }

    uint32_t engMv = snap.s.engine_voltage_mv;
    uint32_t socMv = snap.s.soc_voltage_mv;
    uint32_t totW  = snap.s.total_power_w;
    uint32_t engW  = snap.s.engine_power_w;
    uint32_t memW  = snap.s.mem_power_w;
    BOOL hasVoltMask = snap.hasSensors && !mcuTimeout &&
                       ((snap.s.valid_mask & (LS_SENSOR_VALID_VOLTAGE | LS_SENSOR_VALID_POWER)) != 0u);
    BOOL evOk  = hasVoltMask && (engMv >= 100u && engMv <= 2500u);
    BOOL svOk  = hasVoltMask && (socMv >= 100u && socMv <= 2500u);
    BOOL pwrOk = snap.hasSensors && !mcuTimeout &&
                 ((snap.s.valid_mask & LS_SENSOR_VALID_POWER) != 0u) &&
                 (totW <= 600u && engW <= 600u && memW <= 600u) &&
                 (totW > 0u || engW > 0u || memW > 0u);
    BOOL fanOk = snap.hasSensors && !mcuTimeout &&
                 ((snap.s.valid_mask & LS_SENSOR_VALID_FAN) != 0u) &&
                 (snap.s.fan_rpm <= 15000u);
    BOOL clkOk = snap.hasSensors && !mcuTimeout &&
                 ((snap.s.valid_mask & LS_SENSOR_VALID_CLK) != 0u);

    /* Health summary (only touch menu item when string actually changes) */
    uint64_t totalTimeouts = snap.syncobjTimeouts + snap.flipWaitTimeouts + snap.surfGpuTimeouts;
    BOOL ufAlert = (snap.hasUnderflow && (snap.underflowCnt > 0 || (snap.underflowRaw & 0xFFFFu) != 0));
    BOOL hasAnyErr = (snap.mhbPf > 0 || snap.mhbClIll > 0 || snap.resetCount > 0 ||
                      totalTimeouts > 0 || snap.vpuErrResets > 0 || ufAlert || snap.gpuFaulted);
    NSString *ufField = snap.hasUnderflow ? extractUnderflowField(snap.underflowDetail) : @"--";

    uint32_t vid = snap.pciVendor ? snap.pciVendor : 0x4c54u;
    uint32_t did = (snap.hasSensors && snap.s.device_id) ? snap.s.device_id : snap.pciDevice;
    char officialModel[128] = {0};
    formatLisuanOfficialModel(vid, did, snap.gpuModelName, officialModel, sizeof(officialModel));
    NSString *modelStr = [NSString stringWithUTF8String:officialModel];
    if (_modelMenuItem) {
        NSString *newModelTitle = [NSString stringWithFormat:@"%@  (PCI %04x:%04x)", modelStr, vid, did];
        if (![_lastModelMenuTitle isEqualToString:newModelTitle]) {
            _lastModelMenuTitle = newModelTitle;
            _modelMenuItem.title = newModelTitle;
        }
    }

    if (_healthMenuItem) {
        NSString *newHealth = nil;
        if (!snap.hasHealth) {
            newHealth = @"健康: 等待 LsDRM 内核驱动";
        } else if (!hasAnyErr) {
            NSString *ufTag = snap.hasUnderflow ? @"0 UF" : @"UF --";
            newHealth = [NSString stringWithFormat:@"● 健康: 0 PF · 0 Reset · %@ · VPU %@",
                         ufTag, fmtCompactCount(snap.vpuDecJobs + snap.vpuEncJobs)];
        } else {
            newHealth = [NSString stringWithFormat:@"⚠ 异常: PF=%u Reset=%u TMO=%llu UF=%llu",
                         snap.mhbPf, snap.resetCount,
                         (unsigned long long)totalTimeouts,
                         (unsigned long long)snap.underflowCnt];
        }
        if (![_lastHealthTitle isEqualToString:newHealth]) {
            _lastHealthTitle = newHealth;
            _healthMenuItem.title = newHealth;
        }
    }

    /* Menu Bar Title: use fixed width in normal mode + diff-check string so AppKit never
     * fires _adjustLength / FBSScene resize / multi-display WindowServer replicant redraws. */
    BOOL wantFixedWidth = NO;
    NSString *newStatusTitle = nil;
    if (snap.gpuFaulted) {
        newStatusTitle = @"7G100 ⚠离线";
    } else if (snap.gpuDisabled) {
        newStatusTitle = @"7G100 ⏸已停用";
    } else if (hasValidTherm) {
        wantFixedWidth = YES;
        newStatusTitle = [NSString stringWithFormat:@"7G100%s %2.0f°C · %2.0f%% · %.1fG",
                          ((snap.hasBoost || snap.hasAutoBoost) && snap.boostActive) ? "⚡" : "",
                          avgTemp, snap.gpuUtilPct, usedGiB];
    } else if (snap.hasAccel) {
        newStatusTitle = [NSString stringWithFormat:@"7G100 · %.0ffps", snap.blitFps];
    } else {
        newStatusTitle = @"7G100";
    }
    if (wantFixedWidth != _statusUsingFixedWidth) {
        _statusUsingFixedWidth = wantFixedWidth;
        _statusItem.length = wantFixedWidth ? _statusFixedWidth : NSVariableStatusItemLength;
    }
    if (![_lastStatusTitle isEqualToString:newStatusTitle]) {
        _lastStatusTitle = newStatusTitle;
        _statusItem.button.title = newStatusTitle;
    }

    /* Keep sparkline ring-buffers continuous even when window is hidden/minimized without redrawing */
    if (snap.hasUtil) [_utilSpark pushValue:snap.gpuUtilPct redraw:winVisible];
    _vramSpark.maxValue = totalGiB * 1024.0;
    [_vramSpark pushValue:usedMiB redraw:winVisible];
    if (hasValidTherm) {
        [_tempSpark pushValue:avgTemp redraw:winVisible];
    }
    if (pwrOk) {
        if (_pwrSparkVoltageMode) {
            [_pwrSpark clear];
            _pwrSparkVoltageMode = NO;
        }
        _pwrSpark.maxValue = 250.0;
        _pwrSpark.strokeColor = colAmber();
        [_pwrSpark pushValue:(double)totW redraw:winVisible];
    } else if (evOk || svOk) {
        if (!_pwrSparkVoltageMode) {
            [_pwrSpark clear];
            _pwrSparkVoltageMode = YES;
        }
        _pwrSpark.maxValue = 1200.0;
        _pwrSpark.strokeColor = colPurple();
        [_pwrSpark pushValue:(double)(evOk ? engMv : socMv) redraw:winVisible];
    }

    [self updateBoostButtons:&snap winVisible:winVisible];
    if (!winVisible) return;

    /* Banner visibility & dynamic status */
    NSString *otherName = snap.otherGpuName[0]
                        ? [NSString stringWithUTF8String:snap.otherGpuName]
                        : @"其他显卡";
    if (snap.gpuFaulted) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = colBannerFaultBg().CGColor;
        _bannerBox.layer.borderColor = [colRed() colorWithAlphaComponent:0.65].CGColor;
        _bannerLbl.textColor = colRed();
        setLabelIfChanged(_bannerLbl, [NSString stringWithFormat:
            @"⚠ 7G100 故障熔断已触发（原因：%s · 累计 %u 次）— 已隔离离线，系统由 %@ 接管",
            snap.faultReason, snap.faultTrips, otherName]);
    } else if (snap.gpuDisabled) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = colBannerWarnBg().CGColor;
        _bannerBox.layer.borderColor = [colAmber() colorWithAlphaComponent:0.55].CGColor;
        _bannerLbl.textColor = colAmber();
        setLabelIfChanged(_bannerLbl, [NSString stringWithFormat:
            @"⏸ 7G100 已停用（显示已断开，时钟待机，新应用改用 %@）— 点击「启用 7G100」随时恢复",
            otherName]);
    } else if (mcuTimeout) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = colBannerWarnBg().CGColor;
        _bannerBox.layer.borderColor = [colAmber() colorWithAlphaComponent:0.55].CGColor;
        _bannerLbl.textColor = colAmber();
        setLabelIfChanged(_bannerLbl, @"⚠ 7G100 MCU 传感器邮箱响应超时 — 利用率、显存与显示合成正常；断电冷启可恢复温度 / 风扇 / 功耗 / 频率");
    } else if (!snap.hasSensors) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = colBannerWarnBg().CGColor;
        _bannerBox.layer.borderColor = [colAmber() colorWithAlphaComponent:0.50].CGColor;
        _bannerLbl.textColor = colAmber();
        setLabelIfChanged(_bannerLbl, @"等待 LsDRM 1.2.7 传感器接口（安装 LsDRM 1.2.7 并冷启动后自动显示温度 / 风扇 / 功耗 / 频率）");
    } else if (!_bannerBox.hidden) {
        _bannerBox.hidden = YES;
    }

    /* Header */
    setLabelIfChanged(_hdrTitle, modelStr);
    NSString *winTitle = [NSString stringWithFormat:@"%@ (%04x:%04x) — GPU 实时监控", modelStr, vid, did];
    if (![_win.title isEqualToString:winTitle]) _win.title = winTitle;

    NSString *pciStr = snap.hasSensors && snap.s.pci_unique[0]
                     ? [NSString stringWithUTF8String:snap.s.pci_unique]
                     : [NSString stringWithUTF8String:snap.pciPath];
    uint32_t mhb = (snap.hasSensors && snap.s.mhb_num) ? snap.s.mhb_num : 6;
    NSString *pciIdTag = [NSString stringWithFormat:@"%04x:%04x", vid, did];
    NSString *subText = (pciStr.length > 0 && ![pciStr containsString:pciIdTag])
                      ? [NSString stringWithFormat:@"PCI %@ · 48 CU · %u×MHB · %.0f GiB GDDR6 · %@", pciIdTag, mhb, totalGiB, pciStr]
                      : [NSString stringWithFormat:@"PCI %@ · 48 CU · %u×MHB · %.0f GiB GDDR6", pciIdTag, mhb, totalGiB];
    setLabelIfChanged(_hdrSub, subText);

    if (snap.gpuFaulted) {
        setLabelIfChanged(_hdrBadge, @"● 已熔断离线");
        _hdrBadge.textColor = colRed();
    } else if (snap.gpuDisabled) {
        setLabelIfChanged(_hdrBadge, @"● 已停用 (双卡)");
        _hdrBadge.textColor = colAmber();
    } else if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_FM) && snap.s.fm_version[0]) {
        setLabelIfChanged(_hdrBadge, [NSString stringWithFormat:@"● FW %s", snap.s.fm_version]);
        _hdrBadge.textColor = colGreen();
    } else if (snap.hasAccel) {
        setLabelIfChanged(_hdrBadge, @"● LsAccel 在线");
        _hdrBadge.textColor = colAmber();
    } else {
        setLabelIfChanged(_hdrBadge, @"● 基础模式");
        _hdrBadge.textColor = colMuted();
    }

    /* 1. GPU Utilization */
    if (snap.hasUtil) {
        setLabelIfChanged(_utilVal, [NSString stringWithFormat:@"%.0f %%", snap.gpuUtilPct]);
        setLabelIfChanged(_utilSub, [NSString stringWithFormat:@"Ring0: %.0f jobs/s", snap.jobsPerSec]);
    } else {
        setLabelIfChanged(_utilVal, @"-- %");
        setLabelIfChanged(_utilSub, snap.hasAccel ? [NSString stringWithFormat:@"BLIT: %.0f fps", snap.blitFps] : @"需 LsDRM 1.2.7");
    }

    /* 2. VRAM */
    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POOL)) {
        double visMiB = (double)snap.s.vram_used_vis_bytes / (1024.0 * 1024.0);
        double hiMiB  = (double)snap.s.vram_used_invis_bytes / (1024.0 * 1024.0);
        setLabelIfChanged(_vramSub, [NSString stringWithFormat:@"Vis %.0fM + Hi %.0fM / %.0fG", visMiB, hiMiB, totalGiB]);
    } else {
        setLabelIfChanged(_vramSub, [NSString stringWithFormat:@"PCIe / %.1f GiB 总显存", totalGiB]);
    }
    if (usedMiB >= 1024.0) {
        setLabelIfChanged(_vramVal, [NSString stringWithFormat:@"%.2f GiB", usedGiB]);
    } else {
        setLabelIfChanged(_vramVal, [NSString stringWithFormat:@"%.0f MiB", usedMiB]);
    }
    double newVramFrac = usedGiB / totalGiB;
    if (fabs(_vramBar.fraction - newVramFrac) > 0.0005) {
        _vramBar.fraction = newVramFrac;
        [_vramBar setNeedsDisplay:YES];
    }

    /* 3. Temperatures (6 sensors) */
    if (hasValidTherm) {
        for (int i = 0; i < 6; i++) {
            uint32_t t = snap.s.therm[i];
            uint32_t m = snap.s.therm_max[i];
            if (t >= 1u && t <= 124u) {
                NSColor *tc = colorForTemp((double)t);
                setLabelIfChanged(_tCur[i], [NSString stringWithFormat:@"%u°C", t]);
                _tCur[i].textColor = tc;
            } else {
                setLabelIfChanged(_tCur[i], @"--°C");
                _tCur[i].textColor = colMuted();
            }
            if (m >= 1u && m <= 124u) {
                setLabelIfChanged(_tMax[i], [NSString stringWithFormat:@"Max %u°", m]);
            } else {
                setLabelIfChanged(_tMax[i], @"Max --°");
            }
        }
        NSColor *ac = colorForTemp(avgTemp);
        setLabelIfChanged(_tempVal, [NSString stringWithFormat:@"%.1f °C", avgTemp]);
        _tempVal.textColor = ac;
        if (maxRec > 0u) {
            setLabelIfChanged(_tempSub, [NSString stringWithFormat:@"热点 %u°C · 峰值 %u°C", maxCur, maxRec]);
        } else {
            setLabelIfChanged(_tempSub, [NSString stringWithFormat:@"热点 %u°C · %u/6 通道", maxCur, validTempCnt]);
        }
        _tempSpark.strokeColor = ac;
    } else {
        setLabelIfChanged(_tempVal, @"-- °C");
        _tempVal.textColor = colMuted();
        setLabelIfChanged(_tempSub, mcuTimeout ? @"MCU 邮箱超时 (冷启恢复)" : @"需 LsDRM 1.2.7");
        for (int i = 0; i < 6; i++) {
            setLabelIfChanged(_tCur[i], @"--°C");
            _tCur[i].textColor = colMuted();
            setLabelIfChanged(_tMax[i], @"Max --°");
        }
    }

    /* 4. Power & Fan (promote live engine/SoC voltage when MCU power reads 0 W) */
    if (pwrOk) {
        setLabelIfChanged(_pwrCardTitle, @"功耗 & 风扇");
        setLabelIfChanged(_pwrVal, [NSString stringWithFormat:@"%u W", totW]);
        _pwrVal.textColor = colAmber();
        setLabelIfChanged(_pwrDetail[0], [NSString stringWithFormat:@"%u / %u / %u W", totW, engW, memW]);
        if (evOk || svOk) {
            setLabelIfChanged(_pwrDetail[1], [NSString stringWithFormat:@"%u / %u mV", engMv, socMv]);
        } else {
            setLabelIfChanged(_pwrDetail[1], @"--");
        }
        if (fanOk) {
            setLabelIfChanged(_pwrSub, [NSString stringWithFormat:@"风扇: %u RPM", snap.s.fan_rpm]);
        } else {
            setLabelIfChanged(_pwrSub, @"风扇: -- RPM");
        }
    } else if (evOk || svOk) {
        setLabelIfChanged(_pwrCardTitle, evOk ? @"核心电压 · 功耗未上报" : @"SoC 电压 · 功耗未上报");
        setLabelIfChanged(_pwrVal, [NSString stringWithFormat:@"%u mV", evOk ? engMv : socMv]);
        _pwrVal.textColor = colPurple();
        setLabelIfChanged(_pwrDetail[0], @"未上报 (冷启恢复)");
        setLabelIfChanged(_pwrDetail[1], [NSString stringWithFormat:@"%u / %u mV", engMv, socMv]);
        if (evOk && svOk && fanOk) {
            setLabelIfChanged(_pwrSub, [NSString stringWithFormat:@"SoC %u mV · %u RPM", socMv, snap.s.fan_rpm]);
        } else if (evOk && svOk) {
            setLabelIfChanged(_pwrSub, [NSString stringWithFormat:@"SoC %u mV · 冷启恢复功耗", socMv]);
        } else if (fanOk) {
            setLabelIfChanged(_pwrSub, [NSString stringWithFormat:@"冷启恢复功耗 · %u RPM", snap.s.fan_rpm]);
        } else {
            setLabelIfChanged(_pwrSub, @"功耗未上报 (冷启恢复)");
        }
    } else {
        setLabelIfChanged(_pwrCardTitle, @"功耗 & 风扇");
        setLabelIfChanged(_pwrVal, @"-- W");
        _pwrVal.textColor = mcuTimeout ? colMuted() : colAmber();
        setLabelIfChanged(_pwrDetail[0], mcuTimeout ? @"MCU 超时" : @"--");
        setLabelIfChanged(_pwrDetail[1], mcuTimeout ? @"MCU 超时" : @"--");
        if (mcuTimeout) {
            setLabelIfChanged(_pwrSub, @"MCU 邮箱超时 (冷启恢复)");
        } else if (fanOk) {
            setLabelIfChanged(_pwrSub, [NSString stringWithFormat:@"风扇: %u RPM", snap.s.fan_rpm]);
        } else {
            setLabelIfChanged(_pwrSub, @"风扇: -- RPM");
        }
    }
    if (fanOk) {
        setLabelIfChanged(_pwrDetail[2], [NSString stringWithFormat:@"%u RPM", snap.s.fan_rpm]);
    } else {
        setLabelIfChanged(_pwrDetail[2], mcuTimeout ? @"MCU 超时" : @"--");
    }

    /* 5. Clocks */
    if (clkOk) {
        uint32_t clks[7] = {
            snap.s.gpc_clk_mhz, snap.s.cgm_clk_mhz, snap.s.gl2_clk_mhz,
            snap.s.mhb_clk_mhz, snap.s.vem_clk_mhz, snap.s.vdd0_clk_mhz, snap.s.vdd1_clk_mhz
        };
        for (int i = 0; i < 7; i++) {
            setLabelIfChanged(_clkVal[i], [NSString stringWithFormat:@"%u MHz", clks[i]]);
        }
    } else {
        for (int i = 0; i < 7; i++) setLabelIfChanged(_clkVal[i], @"-- MHz");
    }

    /* 6. LsAccel Presentation */
    if (snap.hasAccel) {
        setLabelIfChanged(_pwrDetail[3], [NSString stringWithFormat:@"%.1f fps", snap.blitFps]);
        _pwrDetail[3].textColor = colGreen();
        setLabelIfChanged(_pwrDetail[4], [NSString stringWithFormat:@"%.1f fps", snap.flipFps]);
        _pwrDetail[4].textColor = colCyan();
        setLabelIfChanged(_pwrDetail[5], [NSString stringWithFormat:@"%llu 帧", (unsigned long long)snap.accelFramesOk]);
    } else {
        setLabelIfChanged(_pwrDetail[3], @"--");
        setLabelIfChanged(_pwrDetail[4], @"--");
        setLabelIfChanged(_pwrDetail[5], @"--");
    }

    /* 7. Visual VRAM Map & LsDRM Pool Bar */
    setLabelIfChanged(_vramMapTitle, [NSString stringWithFormat:@"显存物理分区实时分布 (%.0f GiB GDDR6 · %u×MHB)", totalGiB, mhb]);
    uint64_t mapTotalBytes = totalVramBytes ? totalVramBytes : (uint64_t)(totalGiB * 1024.0 * 1024.0 * 1024.0);
    [_vramMapView updateWithSnapshot:&snap totalBytes:mapTotalBytes];
    [self refreshVramDetailLine];

    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POOL)) {
        NSString *boostTag = @"";
        if (snap.hasBoost || snap.hasAutoBoost) {
            if (snap.boostOn) {
                boostTag = @"  ·  Boost: LOCK";
            } else if (snap.hasAutoBoost && snap.autoBoostOn) {
                boostTag = snap.boostActive ? @"  ·  Boost: AUTO(1998)" : @"  ·  Boost: AUTO(IDLE)";
            } else {
                boostTag = @"  ·  Boost: OFF";
            }
        }
        NSString *pfTag = snap.hasExtVram ? [NSString stringWithFormat:@"  ·  PF: %u", snap.mhbPf] : @"";
        const char *icdTag = detectInstalledIcdTag();
        NSString *perVmUmap = (snap.s.active_vms > 0)
            ? [NSString stringWithFormat:@" (%.0f/VM)", (double)snap.s.umap_count / (double)snap.s.active_vms]
            : @"";
        setLabelIfChanged(_poolLbl, [NSString stringWithFormat:
            @"BOs: %u  ·  VMs: %u  ·  L2 PT: %u (Free %u)  ·  Umaps: %u%@  ·  ICD: %s  ·  Submits: %llu%@%@",
            snap.s.bo_count, snap.s.active_vms, snap.s.pt_l2_count,
            snap.s.pt_free_pages, snap.s.umap_count, perVmUmap, icdTag,
            (unsigned long long)snap.s.submits, pfTag, boostTag]);
    } else {
        setLabelIfChanged(_poolLbl, [NSString stringWithFormat:
            @"GPU: %s  ·  总显存: %.1f GiB  ·  安装 LsDRM 1.2.7 后显示内核池水位",
            snap.gpuModelName, totalGiB]);
    }

    /* 8. Row 5: Driver Health & Engine Subsystems */
    if (!snap.hasHealth) {
        setLabelIfChanged(_healthBadgeLbl, @"● 等待内核健康计数器");
        _healthBadgeLbl.textColor = colMuted();
        setLabelIfChanged(_healthStripLbl, @"未检测到 LsDRM 健康计数 sysctl");
        _healthStripLbl.textColor = colMuted();
        for (int i = 0; i < 4; i++) {
            setLabelIfChanged(_engVal[i], @"--");
            _engVal[i].textColor = colMuted();
            setLabelIfChanged(_engSub[i], @"--");
        }
    } else {
        if (!hasAnyErr) {
            setLabelIfChanged(_healthBadgeLbl, snap.hasUnderflow ? @"● 全链路健康 · 0 错" : @"● 全链路健康 · 0 错 (Underflow 需 FB 1.2.26)");
            _healthBadgeLbl.textColor = colGreen();
        } else {
            NSMutableArray<NSString *> *issues = [NSMutableArray array];
            if (snap.gpuFaulted) [issues addObject:@"熔断"];
            if (snap.mhbPf > 0) [issues addObject:[NSString stringWithFormat:@"PF=%u", snap.mhbPf]];
            if (snap.mhbClIll > 0) [issues addObject:[NSString stringWithFormat:@"CL=%u", snap.mhbClIll]];
            if (snap.resetCount > 0) [issues addObject:[NSString stringWithFormat:@"Reset=%u", snap.resetCount]];
            if (totalTimeouts > 0) [issues addObject:[NSString stringWithFormat:@"TMO=%llu", (unsigned long long)totalTimeouts]];
            if (snap.vpuErrResets > 0) [issues addObject:[NSString stringWithFormat:@"VPU=%llu", (unsigned long long)snap.vpuErrResets]];
            if (ufAlert) [issues addObject:[NSString stringWithFormat:@"UF=%@", ufField]];
            setLabelIfChanged(_healthBadgeLbl, [NSString stringWithFormat:@"⚠ %@", [issues componentsJoinedByString:@" · "]]);
            _healthBadgeLbl.textColor = (snap.gpuFaulted || snap.mhbPf > 0 || snap.mhbClIll > 0) ? colRed() : colAmber();
        }

        NSString *resetStr = (snap.resetCount > 0 && strcmp(snap.lastGuilty, "none") != 0)
                           ? [NSString stringWithFormat:@"%u(%s)", snap.resetCount, snap.lastGuilty]
                           : [NSString stringWithFormat:@"%u", snap.resetCount];
        NSString *ufStr = snap.hasUnderflow
                        ? (ufAlert ? [NSString stringWithFormat:@"%llu (%@)", (unsigned long long)snap.underflowCnt, ufField]
                                   : [NSString stringWithFormat:@"%llu (正常)", (unsigned long long)snap.underflowCnt])
                        : @"-- (需 FB 1.2.26)";
        setLabelIfChanged(_healthStripLbl, [NSString stringWithFormat:
            @"PF %u  ·  CL非法 %u  ·  Reset %@  ·  超时 %llu  ·  VPU错 %llu  ·  Underflow %@",
            snap.mhbPf, snap.mhbClIll, resetStr,
            (unsigned long long)totalTimeouts,
            (unsigned long long)snap.vpuErrResets,
            ufStr]);
        _healthStripLbl.textColor = hasAnyErr ? colAmber() : colText();
        _healthStripLbl.toolTip = snap.hasUnderflow && snap.underflowDetail[0]
                                ? [NSString stringWithFormat:@"DHI_MMIO_12 (0xba48): %s", snap.underflowDetail]
                                : @"内核硬件健康与显示欠载状态（纯只读采集）";

        /* Cell 0: VPU Decode / Encode */
        double vpuRate = snap.vpuDecRate + snap.vpuEncRate;
        setLabelIfChanged(_engVal[0], [NSString stringWithFormat:@"D %@ · E %@",
                                       fmtCompactCount(snap.vpuDecJobs), fmtCompactCount(snap.vpuEncJobs)]);
        _engVal[0].textColor = (vpuRate > 0.5) ? colCyan() : colText();
        setLabelIfChanged(_engSub[0], [NSString stringWithFormat:@"实时 %.0f/s · 错 %llu",
                                       vpuRate, (unsigned long long)snap.vpuErrResets]);

        /* Cell 1: Zero-Copy & Ring1 GCE */
        if (snap.hasAccel && snap.accelBlits > 0) {
            double zcPct = 100.0 * (double)snap.zcBlitsTiled / (double)snap.accelBlits;
            if (zcPct > 100.0) zcPct = 100.0;
            setLabelIfChanged(_engVal[1], [NSString stringWithFormat:@"ZC %.1f%%", zcPct]);
            _engVal[1].textColor = (zcPct >= 95.0) ? colGreen() : colAmber();
        } else {
            setLabelIfChanged(_engVal[1], [NSString stringWithFormat:@"GCE %@", fmtCompactCount(snap.gceBlits)]);
            _engVal[1].textColor = colText();
        }
        setLabelIfChanged(_engSub[1], [NSString stringWithFormat:@"GCE %.0f/s · PO %@",
                                       snap.gceBlitRate, fmtCompactCount(snap.pageoffs)]);

        /* Cell 2: Display VSync & MSI IRQ */
        if (snap.hasHwVbl && snap.hwVblHz >= 1.0) {
            setLabelIfChanged(_engVal[2], [NSString stringWithFormat:@"%.1fHz · %uMSI", snap.hwVblHz, snap.msiVecs]);
            _engVal[2].textColor = snap.irqActive ? colCyan() : colAmber();
        } else {
            setLabelIfChanged(_engVal[2], [NSString stringWithFormat:@"%u MSI · %s",
                                           snap.msiVecs, snap.irqActive ? "IRQ" : "Poll"]);
            _engVal[2].textColor = snap.irqActive ? colGreen() : colAmber();
        }
        NSMutableArray<NSString *> *dFlags = [NSMutableArray array];
        if (snap.hwCursorOn) [dFlags addObject:@"Cur"];
        if (snap.vrrOn)      [dFlags addObject:@"VRR"];
        if (snap.hdrActive)  [dFlags addObject:@"HDR"];
        if (snap.audioMask)  [dFlags addObject:@"音频"];
        NSString *dFlagStr = dFlags.count > 0 ? [dFlags componentsJoinedByString:@" "] : @"基础";
        setLabelIfChanged(_engSub[2], [NSString stringWithFormat:@"%.0f IRQ/s · %@", snap.irqRate, dFlagStr]);

        /* Cell 3: Ring1 GCE Eviction & Scheduler */
        NSString *evAmt = (snap.evictTotalMb >= 1024u)
                        ? [NSString stringWithFormat:@"%.1fG", (double)snap.evictTotalMb / 1024.0]
                        : [NSString stringWithFormat:@"%uM", snap.evictTotalMb];
        setLabelIfChanged(_engVal[3], [NSString stringWithFormat:@"%u 次 · %@", snap.evictCnt, evAmt]);
        _engVal[3].textColor = (snap.evictFails > 0) ? colAmber() : (snap.evictActiveMb > 0 ? colPurple() : colText());
        setLabelIfChanged(_engSub[3], [NSString stringWithFormat:@"Sys %uM · 限流 %@",
                                       snap.evictActiveMb, fmtCompactCount(snap.schedThrottles)]);
    }
}

- (void)startTimers {
    [self rescheduleTimerForVisible:YES];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    if (NSApp && !_observingAppearance) {
        [NSApp addObserver:self forKeyPath:@"effectiveAppearance" options:NSKeyValueObservingOptionNew context:NULL];
        _observingAppearance = YES;
    }
    [self setupMenuBar];
    [self buildUI];
    [self applyTheme];
    [_win makeKeyAndOrderFront:nil];
    [self requestRefreshFull:YES refreshPCI:YES];
    [self startTimers];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    if (!flag) [_win makeKeyAndOrderFront:nil];
    [self rescheduleTimerForVisible:YES];
    [self requestRefreshFull:YES refreshPCI:NO];
    return YES;
}
@end

static int runCliOnce(void) {
    @autoreleasepool {
        LisuanMonitorApp *app = [[LisuanMonitorApp alloc] init];
        GpuSnapshot snap = [app collectSnapshotFull:YES refreshPCI:YES];
        uint64_t cliVram = (snap.hasSensors && snap.s.vram_total_bytes > 0) ? snap.s.vram_total_bytes : snap.pciVramBytes;
        printf("=== Lisuan LX 7G100 Monitor (CLI) ===\n");
        printf("GPU Device   : %s (VRAM=%.2f GiB, pure sysctl/IOKit)\n",
               snap.gpuModelName[0] ? snap.gpuModelName : "Lisuan 7G100 Series",
               (double)cliVram / (1024.0*1024.0*1024.0));
        printf("PCIe Device  : %04x:%04x (%s)\n", snap.pciVendor, snap.pciDevice, snap.pciPath);
        printf("Dual-GPU     : %s%s%s (non-Lisuan online displays=%d)\n",
               snap.hasOtherGpu ? "YES — " : "NO",
               snap.hasOtherGpu ? snap.otherGpuName : "",
               snap.hasOtherGpu ? "" : "",
               snap.otherOnlineDisplays);
        printf("7G100 State  : %s (marker=%d drm_dis=%d fb_dis=%d faulted=%d reason=%s trips=%u)\n",
               snap.gpuFaulted ? "FAULTED_OFFLINE" : (snap.gpuDisabled ? "SOFT_DISABLED" : "ACTIVE"),
               snap.markerDisabled ? 1 : 0, snap.drmDisabled ? 1 : 0, snap.fbDisabled ? 1 : 0,
               snap.gpuFaulted ? 1 : 0, snap.faultReason, snap.faultTrips);
        if (snap.hasAccel) {
            printf("LsAccel      : hwblits=%llu flips=%llu frames_ok=%llu\n",
                   (unsigned long long)snap.accelBlits,
                   (unsigned long long)snap.accelFlips,
                   (unsigned long long)snap.accelFramesOk);
        }
        if (snap.hasSensors) {
            BOOL mcuTmo = ((snap.s.valid_mask & LS_SENSOR_FLAG_MCU_TIMEOUT) != 0u);
            uint32_t tSum = 0u, tCnt = 0u;
            BOOL badDiode = NO;
            for (int k = 0; k < 6; k++) {
                uint32_t t = snap.s.therm[k];
                if (t >= 125u) { badDiode = YES; break; }
                if (t >= 1u) { tSum += t; tCnt++; }
            }
            uint32_t avg = (!mcuTmo && !badDiode && tCnt > 0u) ? ((tSum + tCnt / 2u) / tCnt) : 0u;
            printf("Firmware     : %s%s\n", snap.s.fm_version, mcuTmo ? "  [MCU_TIMEOUT]" : "");
            if (!mcuTmo && !badDiode && tCnt > 0u && (snap.s.valid_mask & LS_SENSOR_VALID_THERM)) {
                printf("Temperature  : Avg %u C  [T0=%u T1=%u T2=%u T3=%u T4=%u T5=%u] (Max: %u/%u/%u/%u/%u/%u)\n",
                       avg, snap.s.therm[0], snap.s.therm[1], snap.s.therm[2], snap.s.therm[3], snap.s.therm[4], snap.s.therm[5],
                       snap.s.therm_max[0], snap.s.therm_max[1], snap.s.therm_max[2], snap.s.therm_max[3], snap.s.therm_max[4], snap.s.therm_max[5]);
            } else {
                printf("Temperature  : %s\n", mcuTmo ? "MCU_TIMEOUT" : "N/A");
            }
            if (!mcuTmo && (snap.s.valid_mask & LS_SENSOR_VALID_FAN) && snap.s.fan_rpm <= 15000u) {
                printf("Fan Speed    : %u RPM\n", snap.s.fan_rpm);
            } else {
                printf("Fan Speed    : %s\n", mcuTmo ? "MCU_TIMEOUT" : "N/A");
            }
            BOOL pwrOkCli = !mcuTmo && ((snap.s.valid_mask & LS_SENSOR_VALID_POWER) != 0u) &&
                            (snap.s.total_power_w <= 600u && snap.s.engine_power_w <= 600u && snap.s.mem_power_w <= 600u) &&
                            (snap.s.total_power_w > 0u || snap.s.engine_power_w > 0u || snap.s.mem_power_w > 0u);
            if (pwrOkCli) {
                printf("Power        : Total %u W (Engine %u W, Mem %u W)\n",
                       snap.s.total_power_w, snap.s.engine_power_w, snap.s.mem_power_w);
            } else {
                printf("Power        : %s\n", mcuTmo ? "MCU_TIMEOUT" : "N/A (0 W; cold-boot to recover)");
            }
            BOOL voltOkCli = !mcuTmo && ((snap.s.valid_mask & (LS_SENSOR_VALID_VOLTAGE | LS_SENSOR_VALID_POWER)) != 0u) &&
                             (snap.s.engine_voltage_mv <= 2500u && snap.s.soc_voltage_mv <= 2500u) &&
                             (snap.s.engine_voltage_mv >= 100u || snap.s.soc_voltage_mv >= 100u);
            if (voltOkCli) {
                printf("Voltage      : Engine %u mV, SoC %u mV\n",
                       snap.s.engine_voltage_mv, snap.s.soc_voltage_mv);
            } else {
                printf("Voltage      : %s\n", mcuTmo ? "MCU_TIMEOUT" : "N/A");
            }
            const char *boostCli = "";
            if (!snap.boostSupported) {
                boostCli = " [Boost=N/A]";
            } else if (snap.hasBoost || snap.hasAutoBoost) {
                if (snap.boostOn) boostCli = " [Boost=LOCK]";
                else if (snap.hasAutoBoost && snap.autoBoostOn) boostCli = snap.boostActive ? " [Boost=AUTO:ON]" : " [Boost=AUTO:IDLE]";
                else boostCli = " [Boost=OFF]";
            }
            printf("Clocks (MHz) : GPC=%u CGM=%u GL2=%u MHB=%u VEM=%u VDD0=%u VDD1=%u%s\n",
                   snap.s.gpc_clk_mhz, snap.s.cgm_clk_mhz, snap.s.gl2_clk_mhz,
                   snap.s.mhb_clk_mhz, snap.s.vem_clk_mhz, snap.s.vdd0_clk_mhz, snap.s.vdd1_clk_mhz,
                   boostCli);
            printf("VRAM         : Vis %.1f MiB + High %.1f MiB / %.2f GiB\n",
                   (double)snap.s.vram_used_vis_bytes / (1024.0*1024.0),
                   (double)snap.s.vram_used_invis_bytes / (1024.0*1024.0),
                   (double)snap.s.vram_total_bytes / (1024.0*1024.0*1024.0));
            VramLayout vl = computeVramLayout(snap.s.vram_total_bytes, snap.s.vram_visual_bytes, snap.s.mhb_num);
            printf("VRAM Layout  : GOP=%.0fM PT=%.0fM BAR0=%.0fM CF=%.0fM High=%.0fM Gap=%.0fM (MHB=%u)\n",
                   (double)vl.gopSize/(1024.0*1024.0), (double)vl.ptSize/(1024.0*1024.0),
                   (double)vl.bar0Size/(1024.0*1024.0), (double)vl.cfSize/(1024.0*1024.0),
                   (double)vl.highSize/(1024.0*1024.0), (double)vl.gapSize/(1024.0*1024.0), vl.mhbNum);
            if (snap.hasExtVram) {
                printf("VRAM Detail  : CF=%u BO (%u/%u cells) Huge64K=%u BO (L2_64K=%u) EvictRes=%uM SysMem=%uM PF=%u\n",
                       snap.cfActive, snap.cfCellsUsed, vl.cfSlotTotal, snap.hugeActive,
                       snap.ptL2Huge64k, snap.evictReserveMb, snap.evictActiveMb, snap.mhbPf);
            }
            printf("DRM Pool     : BOs=%u VMs=%u L2_PT=%u PT_Free=%u Umaps=%u (%.1f/VM) Submits=%llu RingBusy=%u ICD=%s sccache=%s\n",
                   snap.s.bo_count, snap.s.active_vms, snap.s.pt_l2_count,
                   snap.s.pt_free_pages, snap.s.umap_count,
                   snap.s.active_vms ? (double)snap.s.umap_count / (double)snap.s.active_vms : 0.0,
                   (unsigned long long)snap.s.submits, snap.s.ring_busy,
                   detectInstalledIcdTag(),
                   (access(LS_INSTALLED_SCCACHE, R_OK | X_OK) == 0) ? "ON" : "OFF");
        } else {
            printf("Sensors      : debug.lsdrm_sensors not available yet (install LsDRM 1.2.7 + cold reboot)\n");
        }
        if (snap.hasHealth) {
            printf("Health       : mhb_pf=%u mhb_cl_ill=%u resets=%u (guilty=%s) syncobj_tmo=%llu flip_tmo=%llu surf_tmo=%llu vpu_err=%llu\n",
                   snap.mhbPf, snap.mhbClIll, snap.resetCount, snap.lastGuilty,
                   (unsigned long long)snap.syncobjTimeouts,
                   (unsigned long long)snap.flipWaitTimeouts,
                   (unsigned long long)snap.surfGpuTimeouts,
                   (unsigned long long)snap.vpuErrResets);
            printf("VPU / GCE    : vpu_dec=%llu vpu_enc=%llu gce_blits=%llu zc_tiled=%llu pageoffs=%llu evict=%u(%uM,res=%uM,fail=%u)\n",
                   (unsigned long long)snap.vpuDecJobs, (unsigned long long)snap.vpuEncJobs,
                   (unsigned long long)snap.gceBlits, (unsigned long long)snap.zcBlitsTiled,
                   (unsigned long long)snap.pageoffs,
                   snap.evictCnt, snap.evictTotalMb, snap.evictActiveMb, snap.evictFails);
            printf("Display/IRQ  : msi=%u irq_active=%u irq_cnt=%llu hw_vbl=%llu hwcur=%u vrr=%u hdr=%u audio=0x%x conn=0x%x\n",
                   snap.msiVecs, snap.irqActive, (unsigned long long)snap.irqCount,
                   (unsigned long long)snap.hwVblCnt,
                   snap.hwCursorOn, snap.vrrOn, snap.hdrActive, snap.audioMask, snap.connMask);
        }
        if (snap.hasUnderflow) {
            printf("Underflow    : %s\n", snap.underflowDetail[0] ? snap.underflowDetail : "(empty)");
        } else {
            printf("Underflow    : N/A (install LsGopFB 1.2.26 + cold reboot)\n");
        }
    }
    return 0;
}

static int runCliDiag(void) {
    @autoreleasepool {
        LisuanMonitorApp *app = [[LisuanMonitorApp alloc] init];
        GpuSnapshot snap = [app collectSnapshotFull:YES refreshPCI:YES];
        NSString *rep = [LisuanMonitorApp buildDiagnosticReportWithSnapshot:&snap];
        fputs(rep.UTF8String ?: "", stdout);
    }
    return 0;
}

int main(int argc, const char *argv[]) {
    /* Pure CPU 2D CoreAnimation backing: prevents CoreAnimation from initializing Metal
     * shader pipelines (CA::CG::MetalContext) inside this lightweight monitor app, saving
     * ~550 MB RAM, avoiding the 8s startup CPU spike, and keeping 7G100 GPU load at 0.00 ms/s. */
    setenv("CA_NO_ACCEL", "1", 0);
    setenv("CA_ACCEL_BACKING", "0", 0);
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0 || strcmp(argv[i], "--cli") == 0) {
            return runCliOnce();
        }
        if (strcmp(argv[i], "--diag") == 0) {
            return runCliDiag();
        }
    }
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSString *icnsPath = [[NSBundle mainBundle] pathForResource:@"LisuanMonitor" ofType:@"icns"];
        if (icnsPath) {
            NSImage *appIcon = [[NSImage alloc] initWithContentsOfFile:icnsPath];
            if (appIcon) [app setApplicationIconImage:appIcon];
        }
        LisuanMonitorApp *delegate = [[LisuanMonitorApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
