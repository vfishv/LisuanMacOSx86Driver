/*
 * prewarm_vt_cache.m - Pre-warm VideoToolbox Metal compute/transfer shaders
 * (default.metallib: VTMTSComputeFunction variants, AIR text, idx2, lk1, fc1,
 * variant1, refl1) into NVMTL_AIRCACHE/.. so sandboxed VTDecoderXPCService and
 * WallpaperVideoExtension hit the read-only shared cache in <1 ms instead of
 * paying 5-10 s cold SPIR-V translation on first video frame.
 */
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static int run_one(OSType srcFmt, OSType dstFmt, int sw, int sh, int dw, int dh, const char *label) {
    CVPixelBufferRef src = NULL, dst = NULL;
    NSDictionary *attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
    if (CVPixelBufferCreate(kCFAllocatorDefault, sw, sh, srcFmt, (__bridge CFDictionaryRef)attrs, &src) != kCVReturnSuccess ||
        CVPixelBufferCreate(kCFAllocatorDefault, dw, dh, dstFmt, (__bridge CFDictionaryRef)attrs, &dst) != kCVReturnSuccess) {
        fprintf(stderr, "  [prewarm] %s: CVPixelBufferCreate skipped\n", label);
        if (src) CFRelease(src);
        if (dst) CFRelease(dst);
        return 0;
    }
    VTPixelTransferSessionRef sess = NULL;
    OSStatus st = VTPixelTransferSessionCreate(kCFAllocatorDefault, &sess);
    double t0 = now_ms();
    if (st == noErr && sess) {
        st = VTPixelTransferSessionTransferImage(sess, src, dst);
        VTPixelTransferSessionInvalidate(sess);
        CFRelease(sess);
    }
    double t1 = now_ms();
    printf("  [prewarm] %-24s st=%d (%.1f ms)\n", label, (int)st, t1 - t0);
    CFRelease(src);
    CFRelease(dst);
    return (st == noErr) ? 0 : 1;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "[prewarm] No Metal device available\n");
            return 1;
        }
        printf("[prewarm] Metal device: %s\n", dev.name.UTF8String);
        int fail = 0;
        fail += run_one(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,  kCVPixelFormatType_32BGRA, 1920, 1080, 1920, 1080, "NV12->BGRA 1080p");
        fail += run_one(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,  kCVPixelFormatType_32BGRA, 3840, 2160, 1920, 1080, "NV12->BGRA 4K->1080p");
        fail += run_one(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,   kCVPixelFormatType_32BGRA, 1920, 1080, 1920, 1080, "NV12F->BGRA 1080p");
        fail += run_one(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, kCVPixelFormatType_32BGRA, 1920, 1080, 1920, 1080, "P010->BGRA 1080p");
        fail += run_one(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, kCVPixelFormatType_32BGRA, 3840, 2160, 1920, 1080, "P010->BGRA 4K->1080p");
        fail += run_one(kCVPixelFormatType_32BGRA, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,  1920, 1080, 1920, 1080, "BGRA->NV12 1080p");
        /* Let nvmtl.cache-io background serial queue drain cleanly via atexit() */
        printf("[prewarm] Done (failures=%d)\n", fail);
        return fail ? 2 : 0;
    }
}
