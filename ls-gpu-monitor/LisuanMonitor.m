/*
 * LisuanMonitor.m - Native macOS GPU Monitor & Menu Bar App for Lisuan LX 7G100.
 *
 * Telemetry sources:
 *   - LsDRM.kext v1.2.7+ sysctl "debug.lsdrm_sensors" (MCU mailbox: 6x temp, fan RPM,
 *     power/voltage, 7x module clocks, firmware version, VRAM visible+high, DRM pool stats)
 *   - LsDRM.kext v1.2.7+ sysctl "debug.lsdrm_ring_busy" (25 Hz lock-free Ring0 busy sampler)
 *   - LsAccel.kext sysctls "debug.lsaccel_{hwblits,flips,frames_ok}" (live presentation FPS)
 *   - Metal (MTLCreateSystemDefaultDevice) & IOKit IOPCIDevice (4c54:5006)
 */
#import <Cocoa/Cocoa.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <sys/sysctl.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "ls_drm_sensors_abi.h"

#define LS_GPU_DISABLED_MARKER "/Library/GPUBundles/ls-gpu-disabled"

#define HISTORY_LEN 60

/* ---- Palette ---- */
static NSColor *colBG(void)      { return [NSColor colorWithSRGBRed:0.059 green:0.075 blue:0.102 alpha:1.0]; }
static NSColor *colCard(void)    { return [NSColor colorWithSRGBRed:0.094 green:0.118 blue:0.161 alpha:1.0]; }
static NSColor *colBorder(void)  { return [NSColor colorWithSRGBRed:0.161 green:0.200 blue:0.271 alpha:1.0]; }
static NSColor *colText(void)    { return [NSColor colorWithSRGBRed:0.933 green:0.949 blue:0.976 alpha:1.0]; }
static NSColor *colMuted(void)   { return [NSColor colorWithSRGBRed:0.541 green:0.604 blue:0.706 alpha:1.0]; }
static NSColor *colCyan(void)    { return [NSColor colorWithSRGBRed:0.220 green:0.741 blue:0.973 alpha:1.0]; }
static NSColor *colPurple(void)  { return [NSColor colorWithSRGBRed:0.655 green:0.545 blue:0.980 alpha:1.0]; }
static NSColor *colGreen(void)   { return [NSColor colorWithSRGBRed:0.204 green:0.827 blue:0.600 alpha:1.0]; }
static NSColor *colAmber(void)   { return [NSColor colorWithSRGBRed:0.961 green:0.620 blue:0.043 alpha:1.0]; }
static NSColor *colRed(void)     { return [NSColor colorWithSRGBRed:0.973 green:0.443 blue:0.443 alpha:1.0]; }
static NSColor *colBlue(void)    { return [NSColor colorWithSRGBRed:0.376 green:0.647 blue:0.980 alpha:1.0]; }
static NSColor *colPink(void)    { return [NSColor colorWithSRGBRed:0.957 green:0.447 blue:0.714 alpha:1.0]; }

static NSColor *colorForTemp(double t) {
    if (t <= 0)  return colMuted();
    if (t < 60)  return colGreen();
    if (t < 78)  return colAmber();
    return colRed();
}

/* ---- Snapshot Model ---- */
typedef struct {
    BOOL hasSensors;
    ls_drm_sensors_v1 s;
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

    /* Metal & IOKit fallback / supplement */
    char     metalName[128];
    uint64_t metalMaxWorkingSet;
    uint64_t metalCurAllocated;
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
    uint32_t mhbPf;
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

static id<MTLDevice> findLisuanMetalDevice(void) {
    NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
    for (id<MTLDevice> d in devs) {
        if (d.name && ([d.name localizedCaseInsensitiveContainsString:@"Lisuan"] ||
                       [d.name localizedCaseInsensitiveContainsString:@"7G100"])) {
            return d;
        }
    }
    return nil;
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

static void queryIOKitPCI(GpuSnapshot *snap) {
    snap->pciVendor = 0x4c54;
    snap->pciDevice = 0x5006;
    strlcpy(snap->pciPath, "PCIe 4c54:5006", sizeof(snap->pciPath));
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

        if (v == 0x4c54 && ((cc >> 16) & 0xffu) == 0x03u) {
            snap->pciVendor = v;
            snap->pciDevice = d;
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
                CFTypeRef mod = IORegistryEntryCreateCFProperty(obj, CFSTR("model"), kCFAllocatorDefault, 0);
                if (mod) {
                    if (CFGetTypeID(mod) == CFDataGetTypeID()) {
                        CFIndex ml = CFDataGetLength((CFDataRef)mod);
                        if (ml > 0) {
                            size_t copyLen = (size_t)ml;
                            if (copyLen >= sizeof(snap->otherGpuName)) copyLen = sizeof(snap->otherGpuName) - 1;
                            memcpy(snap->otherGpuName, CFDataGetBytePtr((CFDataRef)mod), copyLen);
                            snap->otherGpuName[copyLen] = '\0';
                        }
                    } else if (CFGetTypeID(mod) == CFStringGetTypeID()) {
                        CFStringGetCString((CFStringRef)mod, snap->otherGpuName, sizeof(snap->otherGpuName), kCFStringEncodingUTF8);
                    }
                    CFRelease(mod);
                }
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
- (void)pushValue:(double)val;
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
- (void)pushValue:(double)val {
    if (_count < HISTORY_LEN) {
        _vals[_count++] = val;
    } else {
        memmove(&_vals[0], &_vals[1], sizeof(double) * (HISTORY_LEN - 1));
        _vals[HISTORY_LEN - 1] = val;
    }
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    [[NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.11 alpha:0.9] setFill];
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:5 yRadius:5];
    [bg fill];

    /* Subtle 50% horizontal guide */
    [[NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:0.06] setStroke];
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

    [[_strokeColor colorWithAlphaComponent:0.18] setFill];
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
    [[NSColor colorWithSRGBRed:0.14 green:0.18 blue:0.24 alpha:1.0] setFill];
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
    _snap = *snap;
    _hasData = YES;
    uint64_t vis = (snap->hasSensors && snap->s.vram_visual_bytes > 0) ? snap->s.vram_visual_bytes : (256ULL << 20);
    uint32_t mhb = (snap->hasSensors && snap->s.mhb_num > 0) ? snap->s.mhb_num : 6u;
    _layout = computeVramLayout(totalBytes, vis, mhb);
    [self setNeedsDisplay:YES];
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
                return [NSString stringWithFormat:@"BAR0 CPU 可见池 (dom=1) [%@–%@]  已用 %.1f / %.0f MiB (%.1f%%) · 剩余 %.1fM · WC 直写",
                        fmtHexAddr(_layout.bar0Base), fmtHexAddr(_layout.bar0Base + _layout.bar0Size),
                        visUsedMiB, bar0CapMiB, pct, freeM];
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
            return [NSString stringWithFormat:@"BAR0 CPU 可见池 (dom=1) [%@–%@]  已用 %.1f / %.0f MiB (%.1f%%) · 剩余 %.1f MiB",
                    fmtHexAddr(_layout.bar0Base), fmtHexAddr(_layout.bar0Base + _layout.bar0Size),
                    visUsedMiB, bar0CapMiB, pct, freeM];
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
    [[NSColor colorWithSRGBRed:0.12 green:0.15 blue:0.21 alpha:1.0] setFill];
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
                hasDynamicFill = YES; fillFrac = bar0Frac;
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

/* ---- Main App Delegate ---- */
@interface LisuanMonitorApp : NSObject <NSApplicationDelegate, NSWindowDelegate>
@end

@implementation LisuanMonitorApp {
    NSWindow      *_win;
    NSStatusItem  *_statusItem;
    NSMenuItem    *_floatItem;
    NSMenuItem    *_gpuToggleItem;
    NSMenuItem    *_autoBoostItem;
    NSMenuItem    *_boostItem;
    NSButton      *_gpuToggleBtn;
    NSButton      *_autoBoostBtn;
    NSButton      *_boostBtn;
    BOOL           _boostBusy;

    /* Header */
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

    NSTextField   *_pwrVal, *_pwrSub;
    SparklineView *_pwrSpark;

    /* 6-channel Thermal Strip */
    NSTextField   *_tCur[6];
    NSTextField   *_tMax[6];
    ThinBarView   *_tBar[6];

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

    /* Telemetry state */
    id<MTLDevice>  _mtlDev;
    uint64_t       _prevBlits;
    uint64_t       _prevFlips;
    uint64_t       _prevSubmits;
    BOOL           _hasPrevCounters;
    CFAbsoluteTime _prevTime;

    /* 25 Hz Ring0 busy ring buffer */
    dispatch_source_t _fastTimer;
    NSTimer          *_uiTimer;
    uint32_t          _busySamples[25];
    int               _busyIdx;
    int               _busyCount;
    BOOL              _busyAvailable;
}

- (GpuSnapshot)collectSnapshot {
    GpuSnapshot snap;
    memset(&snap, 0, sizeof(snap));

    /* 1. Metal */
    if (_mtlDev) {
        strlcpy(snap.metalName, _mtlDev.name.UTF8String ?: "Lisuan 7G100", sizeof(snap.metalName));
        snap.metalMaxWorkingSet = _mtlDev.recommendedMaxWorkingSetSize;
        snap.metalCurAllocated  = _mtlDev.currentAllocatedSize;
    } else {
        strlcpy(snap.metalName, "Lisuan LX 7G100", sizeof(snap.metalName));
        snap.metalMaxWorkingSet = 0;
    }

    /* 2. IOKit PCIe & Dual-GPU / Fault state */
    queryIOKitPCI(&snap);
    snap.otherOnlineDisplays = countNonLisuanOnlineDisplays();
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
    if (readSysctlU32("debug.lsdrm_fault_trips", &fTrips)) {
        snap.faultTrips = fTrips;
    }
    if (!readSysctlString("debug.lsdrm_fault_reason", snap.faultReason, sizeof(snap.faultReason)) || !snap.faultReason[0]) {
        strlcpy(snap.faultReason, "none", sizeof(snap.faultReason));
    }

    /* 3. LsDRM 1.2.7+ MCU & Pool Sensors + 1.3.27 Boost Lock + 1.3.51 Auto Dynamic Boost */
    size_t sz = sizeof(snap.s);
    if (sysctlbyname("debug.lsdrm_sensors", &snap.s, &sz, NULL, 0) == 0 &&
        sz >= sizeof(snap.s) && snap.s.version == LS_DRM_SENSORS_ABI_VERSION) {
        snap.hasSensors = YES;
    }
    /* Extended VRAM partition / CF / HugePage / Eviction counters (LsDRM 1.3.25+) */
    snap.evictReserveMb = 256u;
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
        readSysctlU32("debug.lsdrm_mhb_pf", &snap.mhbPf);
    }
    uint32_t boostVal = 0;
    if (readSysctlU32("debug.lsdrm_boost", &boostVal)) {
        snap.hasBoost = YES;
        snap.boostOn  = (boostVal != 0);
    }
    uint32_t autoVal = 0, activeVal = 0, swVal = 0;
    if (readSysctlU32("debug.lsdrm_auto_boost", &autoVal)) {
        snap.hasAutoBoost = YES;
        snap.autoBoostOn  = (autoVal != 0);
        if (readSysctlU32("debug.lsdrm_boost_active", &activeVal)) {
            snap.boostActive = (activeVal != 0);
        } else {
            snap.boostActive = snap.boostOn;
        }
        if (readSysctlU32("debug.lsdrm_auto_boost_switches", &swVal)) {
            snap.autoBoostSwitches = swVal;
        }
    } else {
        snap.boostActive = snap.boostOn;
    }

    /* 4. LsAccel live presentation counters */
    uint64_t blits = 0, flips = 0, framesOk = 0;
    if (readSysctlU64OrU32("debug.lsaccel_hwblits", &blits)) {
        snap.hasAccel = YES;
        snap.accelBlits = blits;
        readSysctlU64OrU32("debug.lsaccel_flips", &flips);
        readSysctlU64OrU32("debug.lsaccel_frames_ok", &framesOk);
        snap.accelFlips = flips;
        snap.accelFramesOk = framesOk;
    }

    /* 5. Deltas (FPS & jobs/sec) */
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (_hasPrevCounters && now > _prevTime + 0.05) {
        double dt = now - _prevTime;
        if (snap.hasAccel && snap.accelBlits >= _prevBlits)
            snap.blitFps = (double)(snap.accelBlits - _prevBlits) / dt;
        if (snap.hasAccel && snap.accelFlips >= _prevFlips)
            snap.flipFps = (double)(snap.accelFlips - _prevFlips) / dt;
        if (snap.hasSensors && snap.s.submits >= _prevSubmits)
            snap.jobsPerSec = (double)(snap.s.submits - _prevSubmits) / dt;
    }
    _prevTime = now;
    if (snap.hasAccel)   { _prevBlits = snap.accelBlits; _prevFlips = snap.accelFlips; }
    if (snap.hasSensors) { _prevSubmits = snap.s.submits; }
    _hasPrevCounters = YES;

    /* 6. GPU Utilization % from 25 Hz Ring0 busy ring buffer */
    if (_busyAvailable && _busyCount > 0) {
        int busySum = 0;
        for (int i = 0; i < _busyCount; i++) busySum += _busySamples[i];
        snap.gpuUtilPct = (100.0 * (double)busySum) / (double)_busyCount;
        snap.hasUtil = YES;
    } else if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POOL)) {
        snap.gpuUtilPct = snap.s.ring_busy ? 100.0 : 0.0;
        snap.hasUtil = YES;
    }
    return snap;
}

- (void)setupMenuBar {
    _statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    _statusItem.button.font = [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightMedium];
    _statusItem.button.title = @"7G100 …";

    NSMenu *menu = [[NSMenu alloc] initWithTitle:@"LisuanMonitor"];
    [menu addItemWithTitle:@"显示监控窗口" action:@selector(showWindowAction:) keyEquivalent:@"o"];
    _floatItem = [menu addItemWithTitle:@"窗口置顶" action:@selector(toggleFloatAction:) keyEquivalent:@"t"];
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

- (void)showWindowAction:(id)sender {
    (void)sender;
    [_win makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)toggleFloatAction:(id)sender {
    (void)sender;
    BOOL isFloating = (_win.level == NSFloatingWindowLevel);
    _win.level = isFloating ? NSNormalWindowLevel : NSFloatingWindowLevel;
    _floatItem.state = isFloating ? NSControlStateValueOff : NSControlStateValueOn;
}

- (void)updateBoostButtons:(const GpuSnapshot *)snap {
    BOOL hasBoost = snap->hasBoost && !snap->gpuDisabled && !snap->gpuFaulted;
    BOOL lockOn   = snap->boostOn;
    BOOL hasAuto  = snap->hasAutoBoost && !snap->gpuDisabled && !snap->gpuFaulted;
    BOOL autoOn   = snap->autoBoostOn;
    BOOL hwActive = snap->boostActive;

    BOOL showGpuToggle = (snap->hasOtherGpu || snap->gpuDisabled || snap->gpuFaulted);
    _gpuToggleBtn.hidden  = !showGpuToggle;
    _gpuToggleItem.hidden = !showGpuToggle;
    if (showGpuToggle) {
        _gpuToggleBtn.enabled  = !_boostBusy;
        _gpuToggleItem.enabled = !_boostBusy;
        NSString *otherName = snap->otherGpuName[0]
                            ? [NSString stringWithUTF8String:snap->otherGpuName]
                            : @"其他显卡";
        NSString *gTitle = nil;
        NSColor *gFg = nil;
        CGColorRef gBg = NULL;
        CGColorRef gBorder = NULL;
        if (_boostBusy) {
            gTitle  = @"切换中…";
            gFg     = colMuted();
            gBg     = [NSColor colorWithSRGBRed:0.16 green:0.19 blue:0.25 alpha:0.95].CGColor;
            gBorder = [NSColor colorWithWhite:0.32 alpha:0.75].CGColor;
        } else if (snap->gpuFaulted) {
            gTitle  = @"↻ 恢复 7G100";
            gFg     = colRed();
            gBg     = [NSColor colorWithSRGBRed:0.32 green:0.10 blue:0.10 alpha:0.95].CGColor;
            gBorder = [colRed() colorWithAlphaComponent:0.85].CGColor;
            _gpuToggleItem.title = @"↻ 解除 7G100 故障离线状态";
            _gpuToggleBtn.toolTip = [NSString stringWithFormat:
                @"7G100 故障熔断已触发（原因：%s），点击尝试解除离线状态；若硬件已掉线请冷重启",
                snap->faultReason];
        } else if (snap->gpuDisabled) {
            gTitle  = @"▶ 启用 7G100";
            gFg     = colGreen();
            gBg     = [NSColor colorWithSRGBRed:0.06 green:0.26 blue:0.18 alpha:0.96].CGColor;
            gBorder = [colGreen() colorWithAlphaComponent:0.85].CGColor;
            _gpuToggleItem.title = @"▶ 重新启用 Lisuan 7G100";
            _gpuToggleBtn.toolTip = @"重新启用 7G100：恢复显示输出（自动重探 DP 热插拔）与新应用 Metal/Vulkan/VPU 加速";
        } else {
            gTitle  = @"⏻ 停用 7G100";
            gFg     = [NSColor colorWithSRGBRed:0.98 green:0.65 blue:0.65 alpha:1.0];
            gBg     = [NSColor colorWithSRGBRed:0.24 green:0.11 blue:0.13 alpha:0.95].CGColor;
            gBorder = [colRed() colorWithAlphaComponent:0.65].CGColor;
            _gpuToggleItem.title = [NSString stringWithFormat:@"⏻ 停用 Lisuan 7G100 (保留 %@)", otherName];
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
    _boostItem.hidden     = !hasBoost;
    _autoBoostBtn.hidden  = !hasAuto;
    _autoBoostItem.hidden = !hasAuto;

    if (hasBoost) {
        _boostItem.state   = lockOn ? NSControlStateValueOn : NSControlStateValueOff;
        _boostBtn.enabled  = !_boostBusy;
        _boostItem.enabled = !_boostBusy;
        NSString *title = _boostBusy ? @"切换中…"
                        : (hasAuto ? (lockOn ? @"🔒 Lock ON" : @"🔒 Lock OFF")
                                   : (lockOn ? @"⚡ Boost ON" : @"⚡ Boost OFF"));
        NSColor *fg = _boostBusy ? colMuted() : (lockOn ? colAmber() : [NSColor colorWithWhite:0.78 alpha:1.0]);
        NSAttributedString *at = [[NSAttributedString alloc] initWithString:title attributes:@{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: fg,
        }];
        _boostBtn.attributedTitle = at;
        _boostBtn.layer.backgroundColor = lockOn
            ? [NSColor colorWithSRGBRed:0.30 green:0.19 blue:0.04 alpha:0.98].CGColor
            : [NSColor colorWithSRGBRed:0.16 green:0.19 blue:0.25 alpha:0.95].CGColor;
        _boostBtn.layer.borderColor = lockOn
            ? [colAmber() colorWithAlphaComponent:0.85].CGColor
            : [NSColor colorWithWhite:0.32 alpha:0.75].CGColor;
    }

    if (hasAuto) {
        _autoBoostItem.state   = autoOn ? NSControlStateValueOn : NSControlStateValueOff;
        _autoBoostBtn.enabled  = !_boostBusy;
        _autoBoostItem.enabled = !_boostBusy;
        BOOL autoEngaged = (autoOn && !lockOn && hwActive);
        NSString *aTitle = _boostBusy ? @"切换中…"
                         : (autoOn ? (lockOn ? @"⚡ Auto(已锁)"
                                             : (autoEngaged ? @"⚡ Auto·1998" : @"⚡ Auto ON"))
                                   : @"Auto OFF");
        NSColor *aFg = _boostBusy ? colMuted()
                     : (autoEngaged ? colAmber()
                                    : (autoOn ? colCyan() : [NSColor colorWithWhite:0.72 alpha:1.0]));
        NSAttributedString *aat = [[NSAttributedString alloc] initWithString:aTitle attributes:@{
            NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:11.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: aFg,
        }];
        _autoBoostBtn.attributedTitle = aat;
        _autoBoostBtn.layer.backgroundColor = autoEngaged
            ? [NSColor colorWithSRGBRed:0.30 green:0.19 blue:0.04 alpha:0.98].CGColor
            : (autoOn ? [NSColor colorWithSRGBRed:0.06 green:0.22 blue:0.27 alpha:0.95].CGColor
                      : [NSColor colorWithSRGBRed:0.16 green:0.19 blue:0.25 alpha:0.95].CGColor);
        _autoBoostBtn.layer.borderColor = autoEngaged
            ? [colAmber() colorWithAlphaComponent:0.85].CGColor
            : (autoOn ? [colCyan() colorWithAlphaComponent:0.75].CGColor
                      : [NSColor colorWithWhite:0.32 alpha:0.75].CGColor);
        _autoBoostBtn.toolTip = [NSString stringWithFormat:
            @"自动动态 MCU Boost（负载 ≥50%% 持续 200ms 自动 1998 MHz，空闲 <25%% 持续 2.5s 自动回落 1836 MHz；累计切换 %u 次）",
            snap->autoBoostSwitches];
    }
}

- (void)applySysctlToggle:(const char *)oid target:(int)target failTitle:(NSString *)failTitle {
    if (_boostBusy) return;
    _boostBusy = YES;
    GpuSnapshot curSnap = [self collectSnapshot];
    [self updateBoostButtons:&curSnap];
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
            [self refreshUI];
            if (!ok && !cancelled && errMsg.length > 0) {
                NSAlert *al = [[NSAlert alloc] init];
                al.messageText = failTitle;
                al.informativeText = errMsg;
                al.alertStyle = NSAlertStyleWarning;
                if (self->_win.isVisible) [al beginSheetModalForWindow:self->_win completionHandler:nil];
                else [al runModal];
            }
        });
    });
}

- (void)toggleBoostAction:(id)sender {
    (void)sender;
    uint32_t cur = 0;
    if (!readSysctlU32("debug.lsdrm_boost", &cur)) return;
    [self applySysctlToggle:"debug.lsdrm_boost" target:(cur ? 0 : 1) failTitle:@"切换 Boost Lock 失败"];
}

- (void)toggleAutoBoostAction:(id)sender {
    (void)sender;
    uint32_t cur = 0;
    if (!readSysctlU32("debug.lsdrm_auto_boost", &cur)) return;
    [self applySysctlToggle:"debug.lsdrm_auto_boost" target:(cur ? 0 : 1) failTitle:@"切换自动动态 Boost 失败"];
}

- (void)runAdminShellCommand:(NSString *)shellCmd failTitle:(NSString *)failTitle {
    if (_boostBusy) return;
    _boostBusy = YES;
    GpuSnapshot curSnap = [self collectSnapshot];
    [self updateBoostButtons:&curSnap];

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
            self->_mtlDev = findLisuanMetalDevice();
            [self refreshUI];
            if (!ok && !cancelled && errMsg.length > 0) {
                NSAlert *al = [[NSAlert alloc] init];
                al.messageText = failTitle;
                al.informativeText = errMsg;
                al.alertStyle = NSAlertStyleWarning;
                if (self->_win.isVisible) [al beginSheetModalForWindow:self->_win completionHandler:nil];
                else [al runModal];
            }
        });
    });
}

- (void)toggleGpuDisableAction:(id)sender {
    (void)sender;
    if (_boostBusy) return;
    GpuSnapshot snap = [self collectSnapshot];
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
        if (_win.isVisible) [al beginSheetModalForWindow:_win completionHandler:nil];
        else [al runModal];
        return;
    }

    if (snap.otherOnlineDisplays <= 0) {
        NSAlert *al = [[NSAlert alloc] init];
        al.messageText = @"无法停用 Lisuan 7G100（防黑屏保护）";
        al.informativeText = [NSString stringWithFormat:
            @"未检测到 %@ 上有已点亮的在线显示器。\n\n为防止停用 7G100 后整个系统黑屏，请先将至少一台显示器接入 %@ 并确认显示正常，再执行停用。",
            otherName, otherName];
        al.alertStyle = NSAlertStyleWarning;
        if (_win.isVisible) [al beginSheetModalForWindow:_win completionHandler:nil];
        else [al runModal];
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

    void (^proceedBlock)(NSModalResponse) = ^(NSModalResponse resp) {
        if (resp != NSAlertFirstButtonReturn) return;
        NSString *cmd = @"/usr/bin/touch /Library/GPUBundles/ls-gpu-disabled && "
                        @"/bin/chmod 644 /Library/GPUBundles/ls-gpu-disabled && "
                        @"(/usr/sbin/sysctl -w debug.lsgopfb_disable=1 >/dev/null 2>&1 || true) && "
                        @"(/usr/sbin/sysctl -w debug.lsdrm_disabled=1 >/dev/null 2>&1 || true)";
        [self runAdminShellCommand:cmd failTitle:@"停用 Lisuan 7G100 失败"];
    };
    if (_win.isVisible) {
        [confirm beginSheetModalForWindow:_win completionHandler:proceedBlock];
    } else {
        proceedBlock([confirm runModal]);
    }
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
            ? [NSColor colorWithSRGBRed:0.06 green:0.22 blue:0.28 alpha:0.95].CGColor
            : [NSColor colorWithSRGBRed:0.13 green:0.16 blue:0.22 alpha:0.90].CGColor;
        b.layer.borderColor = active
            ? [colCyan() colorWithAlphaComponent:0.75].CGColor
            : [colBorder() colorWithAlphaComponent:0.85].CGColor;
    }
}

- (void)refreshVramDetailLine {
    NSColor *dotCol = colPurple();
    NSString *txt = [_vramMapView activeDetailText:&dotCol];
    _vramDetailDot.layer.backgroundColor = (dotCol ?: colPurple()).CGColor;
    _vramDetailLbl.stringValue = txt ?: @"";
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
    const CGFloat W = 680.0, H = 772.0;
    NSRect frame = NSMakeRect(0, 0, W, H);
    _win = [[NSWindow alloc] initWithContentRect:frame
                                       styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
                                         backing:NSBackingStoreBuffered
                                           defer:NO];
    _win.title = @"Lisuan LX 7G100 — GPU 实时监控";
    _win.releasedWhenClosed = NO;
    _win.backgroundColor = colBG();
    _win.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _win.titlebarAppearsTransparent = YES;
    _win.delegate = self;
    [_win center];

    NSView *root = _win.contentView;
    root.wantsLayer = YES;
    root.layer.backgroundColor = colBG().CGColor;

    CGFloat y = H - 54.0;

    /* ---- Header ---- */
    [root addSubview:makeLabel(NSMakeRect(20, y + 18, 260, 24), @"Lisuan LX 7G100", 19, NSFontWeightBold, colText(), NSTextAlignmentLeft, NO)];
    _hdrSub = makeLabel(NSMakeRect(20, y - 2, 420, 18), @"48 CU (3072 FP32) · -- GiB GDDR6 · PCIe 4c54:5006", 11.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, NO);
    [root addSubview:_hdrSub];

    _gpuToggleBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 386, y + 19, 126, 22)];
    _gpuToggleBtn.bordered = NO;
    _gpuToggleBtn.bezelStyle = NSBezelStyleInline;
    _gpuToggleBtn.wantsLayer = YES;
    _gpuToggleBtn.layer.cornerRadius = 11.0;
    _gpuToggleBtn.layer.borderWidth = 1.0;
    _gpuToggleBtn.target = self;
    _gpuToggleBtn.action = @selector(toggleGpuDisableAction:);
    _gpuToggleBtn.hidden = YES;
    [root addSubview:_gpuToggleBtn];

    _autoBoostBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 252, y + 19, 114, 22)];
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

    _boostBtn = [[NSButton alloc] initWithFrame:NSMakeRect(W - 130, y + 19, 110, 22)];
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

    _hdrBadge = makeLabel(NSMakeRect(W - 220, y - 2, 200, 18), @"FW: --", 11.5, NSFontWeightMedium, colCyan(), NSTextAlignmentRight, YES);
    [root addSubview:_hdrBadge];

    /* ---- Notice Banner (visible only when LsDRM < 1.2.7) ---- */
    y -= 34.0;
    _bannerBox = [[NSView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 26)];
    _bannerBox.wantsLayer = YES;
    _bannerBox.layer.cornerRadius = 6;
    _bannerBox.layer.backgroundColor = [NSColor colorWithSRGBRed:0.25 green:0.17 blue:0.04 alpha:0.9].CGColor;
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
    [c1 addSubview:makeLabel(NSMakeRect(12, ch - 24, cw - 24, 16), @"GPU 占用率", 11, NSFontWeightSemibold, colMuted(), NSTextAlignmentLeft, NO)];
    _utilVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- %", 22, NSFontWeightBold, colCyan(), NSTextAlignmentLeft, YES);
    _utilSub = makeLabel(NSMakeRect(12, ch - 74, cw - 24, 15), @"Ring0: -- jobs/s", 10.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, YES);
    _utilSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 40) color:colCyan() maxValue:100.0];
    [c1 addSubview:_utilVal]; [c1 addSubview:_utilSub]; [c1 addSubview:_utilSpark];
    [root addSubview:c1];

    /* Card 2: VRAM */
    CardView *c2 = [[CardView alloc] initWithFrame:NSMakeRect(20 + (cw + gap), y, cw, ch)];
    [c2 addSubview:makeLabel(NSMakeRect(12, ch - 24, cw - 24, 16), @"显存占用 (VRAM)", 11, NSFontWeightSemibold, colMuted(), NSTextAlignmentLeft, NO)];
    _vramVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- GiB", 22, NSFontWeightBold, colPurple(), NSTextAlignmentLeft, YES);
    _vramSub = makeLabel(NSMakeRect(12, ch - 74, cw - 24, 15), @"总计 -- GiB", 10.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, YES);
    _vramBar = [[ThinBarView alloc] initWithFrame:NSMakeRect(10, 52, cw - 20, 5)];
    _vramBar.barColor = colPurple();
    _vramSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 36) color:colPurple() maxValue:12288.0];
    [c2 addSubview:_vramVal]; [c2 addSubview:_vramSub]; [c2 addSubview:_vramBar]; [c2 addSubview:_vramSpark];
    [root addSubview:c2];

    /* Card 3: Core Temp */
    CardView *c3 = [[CardView alloc] initWithFrame:NSMakeRect(20 + (cw + gap) * 2, y, cw, ch)];
    [c3 addSubview:makeLabel(NSMakeRect(12, ch - 24, cw - 24, 16), @"核心温度 (均温)", 11, NSFontWeightSemibold, colMuted(), NSTextAlignmentLeft, NO)];
    _tempVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- °C", 22, NSFontWeightBold, colGreen(), NSTextAlignmentLeft, YES);
    _tempSub = makeLabel(NSMakeRect(12, ch - 74, cw - 24, 15), @"峰值: -- °C", 10.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, YES);
    _tempSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 40) color:colGreen() maxValue:100.0];
    [c3 addSubview:_tempVal]; [c3 addSubview:_tempSub]; [c3 addSubview:_tempSpark];
    [root addSubview:c3];

    /* Card 4: Power & Fan */
    CardView *c4 = [[CardView alloc] initWithFrame:NSMakeRect(20 + (cw + gap) * 3, y, cw, ch)];
    [c4 addSubview:makeLabel(NSMakeRect(12, ch - 24, cw - 24, 16), @"功耗 & 风扇", 11, NSFontWeightSemibold, colMuted(), NSTextAlignmentLeft, NO)];
    _pwrVal = makeLabel(NSMakeRect(12, ch - 56, cw - 24, 28), @"-- W", 22, NSFontWeightBold, colAmber(), NSTextAlignmentLeft, YES);
    _pwrSub = makeLabel(NSMakeRect(12, ch - 74, cw - 24, 15), @"风扇: -- RPM", 10.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, YES);
    _pwrSpark = [[SparklineView alloc] initWithFrame:NSMakeRect(10, 10, cw - 20, 40) color:colAmber() maxValue:250.0];
    [c4 addSubview:_pwrVal]; [c4 addSubview:_pwrSub]; [c4 addSubview:_pwrSpark];
    [root addSubview:c4];

    /* ---- Row 2: 6-Channel Die Thermal Heatmap ---- */
    y -= 116.0;
    CardView *thermCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 104)];
    [thermCard addSubview:makeLabel(NSMakeRect(14, 78, 300, 18), @"片上 6 路温度传感器 (Die Thermal Zones T0–T5)", 12, NSFontWeightSemibold, colText(), NSTextAlignmentLeft, NO)];
    CGFloat tw = (W - 40 - 28 - 5 * 10.0) / 6.0;
    for (int i = 0; i < 6; i++) {
        CGFloat tx = 14.0 + i * (tw + 10.0);
        [thermCard addSubview:makeLabel(NSMakeRect(tx, 54, tw, 15), [NSString stringWithFormat:@"T%d", i], 11, NSFontWeightSemibold, colMuted(), NSTextAlignmentLeft, YES)];
        _tCur[i] = makeLabel(NSMakeRect(tx, 30, tw, 22), @"--°C", 15, NSFontWeightBold, colGreen(), NSTextAlignmentLeft, YES);
        _tBar[i] = [[ThinBarView alloc] initWithFrame:NSMakeRect(tx, 22, tw, 5)];
        _tBar[i].barColor = colGreen();
        _tMax[i] = makeLabel(NSMakeRect(tx, 6, tw, 13), @"Max --°", 9.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, YES);
        [thermCard addSubview:_tCur[i]];
        [thermCard addSubview:_tBar[i]];
        [thermCard addSubview:_tMax[i]];
    }
    [root addSubview:thermCard];

    /* ---- Row 3: Two-Column Detail Cards (Clocks | Power/Voltage/Display) ---- */
    y -= 224.0;
    CGFloat halfW = (W - 40.0 - 12.0) / 2.0;
    CGFloat dH = 212.0;

    CardView *clkCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, halfW, dH)];
    [clkCard addSubview:makeLabel(NSMakeRect(14, dH - 28, halfW - 28, 18), @"模块频率 (Module Clocks)", 12, NSFontWeightSemibold, colText(), NSTextAlignmentLeft, NO)];
    NSArray *clkNames = @[@"GPC (Engine 引擎)", @"CGM (全局时钟)", @"GL2 (L2 缓存)", @"MHB (显存控制器)", @"VEM (视频编码)", @"VDD0 (视频解码0)", @"VDD1 (视频解码1)"];
    for (int i = 0; i < 7; i++) {
        CGFloat ry = dH - 56.0 - i * 23.0;
        [clkCard addSubview:makeLabel(NSMakeRect(14, ry, 150, 18), clkNames[i], 11.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, NO)];
        _clkVal[i] = makeLabel(NSMakeRect(halfW - 124, ry, 110, 18), @"-- MHz", 12, NSFontWeightSemibold, (i == 0 ? colCyan() : colText()), NSTextAlignmentRight, YES);
        [clkCard addSubview:_clkVal[i]];
    }
    [root addSubview:clkCard];

    CardView *pwrCard = [[CardView alloc] initWithFrame:NSMakeRect(20 + halfW + 12.0, y, halfW, dH)];
    [pwrCard addSubview:makeLabel(NSMakeRect(14, dH - 28, halfW - 28, 18), @"供电 / 电压 & 显示合成引擎", 12, NSFontWeightSemibold, colText(), NSTextAlignmentLeft, NO)];
    NSArray *pwrNames = @[@"整卡 / 核心 / 显存功耗", @"核心 / SoC 电压", @"散热风扇转速", @"LsAccel HW-BLIT 帧率", @"LsAccel Flip 帧率", @"累计合成帧数"];
    for (int i = 0; i < 6; i++) {
        CGFloat ry = dH - 58.0 - i * 26.0;
        [pwrCard addSubview:makeLabel(NSMakeRect(14, ry, 145, 18), pwrNames[i], 11.5, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, NO)];
        _pwrDetail[i] = makeLabel(NSMakeRect(halfW - 164, ry, 150, 18), @"--", 12, NSFontWeightSemibold, colText(), NSTextAlignmentRight, YES);
        [pwrCard addSubview:_pwrDetail[i]];
    }
    [root addSubview:pwrCard];

    /* ---- Row 4: Real-Time Visual VRAM Partition Map & LsDRM Kernel Pool Card ---- */
    y -= 182.0;
    CardView *poolCard = [[CardView alloc] initWithFrame:NSMakeRect(20, y, W - 40, 170)];
    _vramMapTitle = makeLabel(NSMakeRect(14, 144, 420, 18), @"显存物理分区实时分布 (12 GiB GDDR6 · 6×MHB)", 12, NSFontWeightSemibold, colText(), NSTextAlignmentLeft, NO);
    [poolCard addSubview:_vramMapTitle];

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

    _vramDetailLbl = makeLabel(NSMakeRect(27, 30, W - 82, 16), @"等待内核显存布局遥测…", 10.8, NSFontWeightMedium, colText(), NSTextAlignmentLeft, YES);
    [poolCard addSubview:_vramDetailLbl];

    /* Subtle Divider */
    NSView *poolDiv = [[NSView alloc] initWithFrame:NSMakeRect(14, 25, W - 68, 1)];
    poolDiv.wantsLayer = YES;
    poolDiv.layer.backgroundColor = [colBorder() colorWithAlphaComponent:0.65].CGColor;
    [poolCard addSubview:poolDiv];

    _poolLbl = makeLabel(NSMakeRect(14, 6, W - 68, 16), @"等待内核连接…", 10.8, NSFontWeightRegular, colMuted(), NSTextAlignmentLeft, YES);
    [poolCard addSubview:_poolLbl];
    [root addSubview:poolCard];
}

- (void)refreshUI {
    GpuSnapshot snap = [self collectSnapshot];

    /* Banner visibility & dynamic status */
    NSString *otherName = snap.otherGpuName[0]
                        ? [NSString stringWithUTF8String:snap.otherGpuName]
                        : @"其他显卡";
    if (snap.gpuFaulted) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = [NSColor colorWithSRGBRed:0.30 green:0.09 blue:0.10 alpha:0.92].CGColor;
        _bannerBox.layer.borderColor = [colRed() colorWithAlphaComponent:0.65].CGColor;
        _bannerLbl.textColor = colRed();
        _bannerLbl.stringValue = [NSString stringWithFormat:
            @"⚠ 7G100 故障熔断已触发（原因：%s · 累计 %u 次）— 已隔离离线，系统由 %@ 接管",
            snap.faultReason, snap.faultTrips, otherName];
    } else if (snap.gpuDisabled) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = [NSColor colorWithSRGBRed:0.25 green:0.17 blue:0.04 alpha:0.90].CGColor;
        _bannerBox.layer.borderColor = [colAmber() colorWithAlphaComponent:0.55].CGColor;
        _bannerLbl.textColor = colAmber();
        _bannerLbl.stringValue = [NSString stringWithFormat:
            @"⏸ 7G100 已停用（显示已断开，时钟待机，新应用改用 %@）— 点击「启用 7G100」随时恢复",
            otherName];
    } else if (!snap.hasSensors) {
        _bannerBox.hidden = NO;
        _bannerBox.layer.backgroundColor = [NSColor colorWithSRGBRed:0.25 green:0.17 blue:0.04 alpha:0.90].CGColor;
        _bannerBox.layer.borderColor = [colAmber() colorWithAlphaComponent:0.50].CGColor;
        _bannerLbl.textColor = colAmber();
        _bannerLbl.stringValue = @"等待 LsDRM 1.2.7 传感器接口（安装 LsDRM 1.2.7 并冷启动后自动显示温度 / 风扇 / 功耗 / 频率）";
    } else {
        _bannerBox.hidden = YES;
    }

    /* Total VRAM (dynamic: LsDRM HW sensor -> PCI VRAM,totalsize -> Metal workingSet) */
    uint64_t totalVramBytes = (snap.hasSensors && snap.s.vram_total_bytes > 0) ? snap.s.vram_total_bytes
                            : (snap.pciVramBytes > 0) ? snap.pciVramBytes
                            : snap.metalMaxWorkingSet;
    double totalGiB = (double)totalVramBytes / (1024.0 * 1024.0 * 1024.0);
    if (totalGiB < 1.0) totalGiB = 12.0;

    /* Header */
    [self updateBoostButtons:&snap];
    NSString *pciStr = snap.hasSensors && snap.s.pci_unique[0]
                     ? [NSString stringWithUTF8String:snap.s.pci_unique]
                     : [NSString stringWithUTF8String:snap.pciPath];
    uint32_t mhb = (snap.hasSensors && snap.s.mhb_num) ? snap.s.mhb_num : 6;
    _hdrSub.stringValue = [NSString stringWithFormat:@"48 CU (3072 FP32) · %u×MHB · %.0f GiB GDDR6 · %@", mhb, totalGiB, pciStr];

    if (snap.gpuFaulted) {
        _hdrBadge.stringValue = @"● 已熔断离线";
        _hdrBadge.textColor = colRed();
    } else if (snap.gpuDisabled) {
        _hdrBadge.stringValue = @"● 已停用 (双卡)";
        _hdrBadge.textColor = colAmber();
    } else if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_FM) && snap.s.fm_version[0]) {
        _hdrBadge.stringValue = [NSString stringWithFormat:@"● FW %s", snap.s.fm_version];
        _hdrBadge.textColor = colGreen();
    } else if (snap.hasAccel) {
        _hdrBadge.stringValue = @"● Metal + LsAccel 在线";
        _hdrBadge.textColor = colAmber();
    } else {
        _hdrBadge.stringValue = @"● 基础模式";
        _hdrBadge.textColor = colMuted();
    }

    /* 1. GPU Utilization */
    if (snap.hasUtil) {
        _utilVal.stringValue = [NSString stringWithFormat:@"%.0f %%", snap.gpuUtilPct];
        _utilSub.stringValue = [NSString stringWithFormat:@"Ring0: %.0f jobs/s", snap.jobsPerSec];
        [_utilSpark pushValue:snap.gpuUtilPct];
    } else {
        _utilVal.stringValue = @"-- %";
        _utilSub.stringValue = snap.hasAccel ? [NSString stringWithFormat:@"BLIT: %.0f fps", snap.blitFps] : @"需 LsDRM 1.2.7";
    }

    /* 2. VRAM */
    double usedBytes = 0;
    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POOL)) {
        usedBytes = (double)(snap.s.vram_used_vis_bytes + snap.s.vram_used_invis_bytes);
        double visMiB = (double)snap.s.vram_used_vis_bytes / (1024.0 * 1024.0);
        double hiMiB  = (double)snap.s.vram_used_invis_bytes / (1024.0 * 1024.0);
        _vramSub.stringValue = [NSString stringWithFormat:@"Vis %.0fM + Hi %.0fM / %.0fG", visMiB, hiMiB, totalGiB];
    } else {
        usedBytes = (double)snap.metalCurAllocated;
        _vramSub.stringValue = [NSString stringWithFormat:@"Metal / %.1f GiB 总显存", totalGiB];
    }
    double usedMiB = usedBytes / (1024.0 * 1024.0);
    double usedGiB = usedBytes / (1024.0 * 1024.0 * 1024.0);
    if (usedMiB >= 1024.0) {
        _vramVal.stringValue = [NSString stringWithFormat:@"%.2f GiB", usedGiB];
    } else {
        _vramVal.stringValue = [NSString stringWithFormat:@"%.0f MiB", usedMiB];
    }
    _vramBar.fraction = usedGiB / totalGiB;
    [_vramBar setNeedsDisplay:YES];
    _vramSpark.maxValue = totalGiB * 1024.0;
    [_vramSpark pushValue:usedMiB];

    /* 3. Temperatures (6 sensors) */
    double avgTemp = 0.0;
    uint32_t maxCur = 0, maxRec = 0;
    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_THERM)) {
        uint32_t sum = 0;
        for (int i = 0; i < 6; i++) {
            uint32_t t = snap.s.therm[i];
            uint32_t m = snap.s.therm_max[i];
            sum += t;
            if (t > maxCur) maxCur = t;
            if (m > maxRec) maxRec = m;

            NSColor *tc = colorForTemp((double)t);
            _tCur[i].stringValue = [NSString stringWithFormat:@"%u°C", t];
            _tCur[i].textColor = tc;
            _tBar[i].fraction = (double)t / 100.0;
            _tBar[i].barColor = tc;
            [_tBar[i] setNeedsDisplay:YES];
            _tMax[i].stringValue = [NSString stringWithFormat:@"Max %u°", m];
        }
        avgTemp = (double)sum / 6.0;
        NSColor *ac = colorForTemp(avgTemp);
        _tempVal.stringValue = [NSString stringWithFormat:@"%.1f °C", avgTemp];
        _tempVal.textColor = ac;
        _tempSub.stringValue = [NSString stringWithFormat:@"热点 %u°C · 历史峰值 %u°C", maxCur, maxRec];
        _tempSpark.strokeColor = ac;
        [_tempSpark pushValue:avgTemp];
    } else {
        _tempVal.stringValue = @"-- °C";
        _tempSub.stringValue = @"需 LsDRM 1.2.7";
        for (int i = 0; i < 6; i++) {
            _tCur[i].stringValue = @"--°C";
            _tCur[i].textColor = colMuted();
            _tBar[i].fraction = 0;
            [_tBar[i] setNeedsDisplay:YES];
            _tMax[i].stringValue = @"Max --°";
        }
    }

    /* 4. Power & Fan */
    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_POWER)) {
        _pwrVal.stringValue = [NSString stringWithFormat:@"%u W", snap.s.total_power_w];
        [_pwrSpark pushValue:(double)snap.s.total_power_w];
        _pwrDetail[0].stringValue = [NSString stringWithFormat:@"%u / %u / %u W",
                                     snap.s.total_power_w, snap.s.engine_power_w, snap.s.mem_power_w];
        _pwrDetail[1].stringValue = [NSString stringWithFormat:@"%u / %u mV",
                                     snap.s.engine_voltage_mv, snap.s.soc_voltage_mv];
    } else {
        _pwrVal.stringValue = @"-- W";
        _pwrDetail[0].stringValue = @"--";
        _pwrDetail[1].stringValue = @"--";
    }
    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_FAN)) {
        _pwrSub.stringValue = [NSString stringWithFormat:@"风扇: %u RPM", snap.s.fan_rpm];
        _pwrDetail[2].stringValue = [NSString stringWithFormat:@"%u RPM", snap.s.fan_rpm];
    } else {
        _pwrSub.stringValue = @"风扇: -- RPM";
        _pwrDetail[2].stringValue = @"--";
    }

    /* 5. Clocks */
    if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_CLK)) {
        uint32_t clks[7] = {
            snap.s.gpc_clk_mhz, snap.s.cgm_clk_mhz, snap.s.gl2_clk_mhz,
            snap.s.mhb_clk_mhz, snap.s.vem_clk_mhz, snap.s.vdd0_clk_mhz, snap.s.vdd1_clk_mhz
        };
        for (int i = 0; i < 7; i++) {
            _clkVal[i].stringValue = [NSString stringWithFormat:@"%u MHz", clks[i]];
        }
    } else {
        for (int i = 0; i < 7; i++) _clkVal[i].stringValue = @"-- MHz";
    }

    /* 6. LsAccel Presentation */
    if (snap.hasAccel) {
        _pwrDetail[3].stringValue = [NSString stringWithFormat:@"%.1f fps", snap.blitFps];
        _pwrDetail[3].textColor = colGreen();
        _pwrDetail[4].stringValue = [NSString stringWithFormat:@"%.1f fps", snap.flipFps];
        _pwrDetail[4].textColor = colCyan();
        _pwrDetail[5].stringValue = [NSString stringWithFormat:@"%llu 帧", (unsigned long long)snap.accelFramesOk];
    } else {
        _pwrDetail[3].stringValue = @"--";
        _pwrDetail[4].stringValue = @"--";
        _pwrDetail[5].stringValue = @"--";
    }

    /* 7. Visual VRAM Map & LsDRM Pool Bar */
    _vramMapTitle.stringValue = [NSString stringWithFormat:@"显存物理分区实时分布 (%.0f GiB GDDR6 · %u×MHB)", totalGiB, mhb];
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
        _poolLbl.stringValue = [NSString stringWithFormat:
            @"BOs: %u  ·  VMs: %u  ·  L2 PT: %u (Free %u)  ·  Umaps: %u  ·  Submits: %llu%@%@",
            snap.s.bo_count, snap.s.active_vms, snap.s.pt_l2_count,
            snap.s.pt_free_pages, snap.s.umap_count, (unsigned long long)snap.s.submits, pfTag, boostTag];
    } else {
        _poolLbl.stringValue = [NSString stringWithFormat:
            @"Metal: %s  ·  总显存: %.1f GiB  ·  安装 LsDRM 1.2.7 后显示内核池水位",
            snap.metalName, totalGiB];
    }

    /* 8. Menu Bar Title */
    if (snap.gpuFaulted) {
        _statusItem.button.title = @"7G100 ⚠离线";
    } else if (snap.gpuDisabled) {
        _statusItem.button.title = @"7G100 ⏸已停用";
    } else if (snap.hasSensors && (snap.s.valid_mask & LS_SENSOR_VALID_THERM)) {
        _statusItem.button.title = [NSString stringWithFormat:@"7G100%s %.0f°C · %.0f%% · %.1fG",
                                    ((snap.hasBoost || snap.hasAutoBoost) && snap.boostActive) ? "⚡" : "",
                                    avgTemp, snap.gpuUtilPct, usedGiB];
    } else if (snap.hasAccel) {
        _statusItem.button.title = [NSString stringWithFormat:@"7G100 · %.0ffps", snap.blitFps];
    } else {
        _statusItem.button.title = @"7G100";
    }
}

- (void)startTimers {
    /* 25 Hz (40 ms) lock-free Ring0 busy sampler */
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    _fastTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    dispatch_source_set_timer(_fastTimer, dispatch_time(DISPATCH_TIME_NOW, 0), 40 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
    __weak typeof(self) weakSelf = self;
    dispatch_source_set_event_handler(_fastTimer, ^{
        __strong typeof(weakSelf) s = weakSelf;
        if (!s) return;
        uint32_t busy = 0;
        if (readSysctlU32("debug.lsdrm_ring_busy", &busy)) {
            s->_busyAvailable = YES;
            s->_busySamples[s->_busyIdx] = busy ? 1u : 0u;
            s->_busyIdx = (s->_busyIdx + 1) % 25;
            if (s->_busyCount < 25) s->_busyCount++;
        } else {
            s->_busyAvailable = NO;
        }
    });
    dispatch_resume(_fastTimer);

    /* 1 Hz UI + MCU mailbox refresh */
    _uiTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                target:self
                                              selector:@selector(refreshUI)
                                              userInfo:nil
                                               repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:_uiTimer forMode:NSRunLoopCommonModes];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    _mtlDev = findLisuanMetalDevice();
    [self setupMenuBar];
    [self buildUI];
    [self refreshUI];
    [self startTimers];
    [_win makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;
    if (!flag) [_win makeKeyAndOrderFront:nil];
    return YES;
}
@end

static int runCliOnce(void) {
    @autoreleasepool {
        LisuanMonitorApp *app = [[LisuanMonitorApp alloc] init];
        /* Populate Metal device directly */
        id<MTLDevice> dev = findLisuanMetalDevice();
        GpuSnapshot snap = [app collectSnapshot];
        printf("=== Lisuan LX 7G100 Monitor (CLI) ===\n");
        printf("Metal Device : %s (workingSet=%.2f GiB, curAlloc=%.1f MiB)\n",
               dev ? dev.name.UTF8String : "N/A",
               dev ? (double)dev.recommendedMaxWorkingSetSize / (1024.0*1024.0*1024.0) : 0.0,
               dev ? (double)dev.currentAllocatedSize / (1024.0*1024.0) : 0.0);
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
            uint32_t avg = (snap.s.therm[0]+snap.s.therm[1]+snap.s.therm[2]+snap.s.therm[3]+snap.s.therm[4]+snap.s.therm[5])/6;
            printf("Firmware     : %s\n", snap.s.fm_version);
            printf("Temperature  : Avg %u C  [T0=%u T1=%u T2=%u T3=%u T4=%u T5=%u] (Max: %u/%u/%u/%u/%u/%u)\n",
                   avg, snap.s.therm[0], snap.s.therm[1], snap.s.therm[2], snap.s.therm[3], snap.s.therm[4], snap.s.therm[5],
                   snap.s.therm_max[0], snap.s.therm_max[1], snap.s.therm_max[2], snap.s.therm_max[3], snap.s.therm_max[4], snap.s.therm_max[5]);
            printf("Fan Speed    : %u RPM\n", snap.s.fan_rpm);
            printf("Power        : Total %u W (Engine %u W, Mem %u W)\n",
                   snap.s.total_power_w, snap.s.engine_power_w, snap.s.mem_power_w);
            printf("Voltage      : Engine %u mV, SoC %u mV\n",
                   snap.s.engine_voltage_mv, snap.s.soc_voltage_mv);
            const char *boostCli = "";
            if (snap.hasBoost || snap.hasAutoBoost) {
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
            printf("DRM Pool     : BOs=%u VMs=%u L2_PT=%u PT_Free=%u Umaps=%u Submits=%llu RingBusy=%u\n",
                   snap.s.bo_count, snap.s.active_vms, snap.s.pt_l2_count,
                   snap.s.pt_free_pages, snap.s.umap_count, (unsigned long long)snap.s.submits, snap.s.ring_busy);
        } else {
            printf("Sensors      : debug.lsdrm_sensors not available yet (install LsDRM 1.2.7 + cold reboot)\n");
        }
    }
    return 0;
}

int main(int argc, const char *argv[]) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--once") == 0 || strcmp(argv[i], "--cli") == 0) {
            return runCliOnce();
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
