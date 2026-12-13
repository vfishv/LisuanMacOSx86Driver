/*
 * test_surfshare_2proc.m - Cross-process IOSurface shared VRAM zero-copy + CPU pageoff verifier.
 *
 * Tests on Lisuan 7G100 (LsDRM 1.3.9 + LsAccel 1.1.7 + libvulkan_lisuan + NVMTLDriver):
 *   1. 2560x1440 BGRA8 (256B aligned) cross-process Producer (Metal render) -> Consumer (Metal sample)
 *      bit-exact verification directly through shared high VRAM (ZERO CPU lock / ZERO copy-out).
 *   2. CPU IOSurfaceLock(kIOSurfaceLockReadOnly) triggering LsVkResource::pageoff -> Ring0 raw_blit
 *      VRAM->SysMem hardware DMA, verifying 100% bit-exact pixels across all 3,686,400 pixels AND
 *      checking debug.lsaccel_pageoff_ok & debug.lsdrm_pageoffs counters increment.
 *   3. Non-256B aligned fallback (1008x512, row=4032) verifying clean fallback with zero stride corruption.
 *   4. Transient MTLTexture release regression (2560x38 menu-bar geometry): Producer draws & drops
 *      MTLTexture + exits BEFORE Consumer opens; verifies kernel-pinned VRAM survives with 0 pixel errors
 *      across GPU sample, Consumer MTLTexture drop+reopen (NVMTLVramAt fast-path), CPU pageoff, and
 *      clean unpin on IOSurface destruction (debug.lsdrm_unpins / debug.lsaccel_surf_unpins).
 *   5. 60-frame 2560x1440 cross-process Producer -> Consumer throughput benchmark.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/sysctl.h>
#include <time.h>

extern char **environ;

static int64_t read_sysctl_i64(const char *name) {
    int64_t v64 = 0;
    size_t sz = sizeof(v64);
    if (sysctlbyname(name, &v64, &sz, NULL, 0) == 0) {
        if (sz == 4) return (int64_t)(*(int32_t *)&v64);
        return v64;
    }
    return -1;
}

static inline uint32_t expected_bgra(uint32_t x, uint32_t y, uint32_t frame) {
    uint32_t r = ((x ^ y) + frame * 17u) & 0xffu;
    uint32_t g = (x * 3u + 7u + frame * 11u) & 0xffu;
    uint32_t b = (y * 5u + 13u + frame * 23u) & 0xffu;
    return (0xffu << 24) | (r << 16) | (g << 8) | b;
}

static inline uint16_t u8_div256_to_f16(uint32_t v) {
    v &= 0xffu;
    if (!v) return 0u;
    uint32_t msb = 31u - (uint32_t)__builtin_clz(v);
    uint32_t exp = 7u + msb;
    uint32_t man = (v << (10u - msb)) & 0x3ffu;
    return (uint16_t)((exp << 10) | man);
}

static inline uint64_t expected_rgba16f(uint32_t x, uint32_t y, uint32_t frame) {
    uint32_t r = ((x ^ y) + frame * 17u) & 0xffu;
    uint32_t g = (x * 3u + 7u + frame * 11u) & 0xffu;
    uint32_t b = (y * 5u + 13u + frame * 23u) & 0xffu;
    uint64_t hr = u8_div256_to_f16(r);
    uint64_t hg = u8_div256_to_f16(g);
    uint64_t hb = u8_div256_to_f16(b);
    uint64_t ha = 0x3c00ull; /* 1.0h */
    return hr | (hg << 16) | (hb << 32) | (ha << 48);
}

static NSString *const kShaderSrc = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct FrameUniform { uint width; uint height; uint frame; uint is_f16; };\n"
"struct VOut { float4 pos [[position]]; };\n"
"vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
"    float2 pts[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
"    VOut o; o.pos = float4(pts[vid], 0.0, 1.0); return o;\n"
"}\n"
"fragment float4 fs_pattern(VOut in [[stage_in]], constant FrameUniform &u [[buffer(0)]]) {\n"
"    uint x = uint(in.pos.x);\n"
"    uint y = uint(in.pos.y);\n"
"    uint r = ((x ^ y) + u.frame * 17u) & 0xffu;\n"
"    uint g = (x * 3u + 7u + u.frame * 11u) & 0xffu;\n"
"    uint b = (y * 5u + 13u + u.frame * 23u) & 0xffu;\n"
"    float denom = u.is_f16 ? 256.0f : 255.0f;\n"
"    return float4(float(r)/denom, float(g)/denom, float(b)/denom, 1.0f);\n"
"}\n"
"kernel void cs_sample(texture2d<float, access::read> tex [[texture(0)]],\n"
"                      device uint *outBuf [[buffer(0)]],\n"
"                      constant FrameUniform &u [[buffer(1)]],\n"
"                      uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x >= 64u || gid.y >= 64u) return;\n"
"    uint sx = (gid.x * (u.width - 1u)) / 63u;\n"
"    uint sy = (gid.y * (u.height - 1u)) / 63u;\n"
"    float4 c = tex.read(uint2(sx, sy));\n"
"    float scale = u.is_f16 ? 256.0f : 255.0f;\n"
"    uint r = uint(round(clamp(c.r, 0.0f, 1.0f) * scale));\n"
"    uint g = uint(round(clamp(c.g, 0.0f, 1.0f) * scale));\n"
"    uint b = uint(round(clamp(c.b, 0.0f, 1.0f) * scale));\n"
"    uint a = uint(round(clamp(c.a, 0.0f, 1.0f) * 255.0f));\n"
"    outBuf[gid.y * 64u + gid.x] = (a << 24) | (r << 16) | (g << 8) | b;\n"
"}\n";

typedef struct { uint32_t width, height, frame, is_f16; } FrameUniform;

static int run_producer(uint32_t sid, uint32_t w, uint32_t h, uint32_t is_f16) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "[producer] no Metal device\n"); return 10; }
        IOSurfaceRef surf = IOSurfaceLookup(sid);
        if (!surf) { fprintf(stderr, "[producer] IOSurfaceLookup(%u) failed\n", sid); return 11; }

        MTLPixelFormat pixFmt = is_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
        if (!lib) { fprintf(stderr, "[producer] shader err: %s\n", err.localizedDescription.UTF8String); return 12; }
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction   = [lib newFunctionWithName:@"vs_quad"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_pattern"];
        rpd.colorAttachments[0].pixelFormat = pixFmt;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) { fprintf(stderr, "[producer] pso err: %s\n", err.localizedDescription.UTF8String); return 13; }
        id<MTLCommandQueue> q = [dev newCommandQueue];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixFmt
                                                                                      width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
        if (!tex) { fprintf(stderr, "[producer] newTextureWithDescriptor failed\n"); return 14; }

        char line[128];
        while (fgets(line, sizeof line, stdin)) {
            if (!strncmp(line, "QUIT", 4)) break;
            if (!strncmp(line, "DROP_TEX", 8)) {
                tex = nil;
                printf("DROPPED\n");
                fflush(stdout);
                continue;
            }
            if (!strncmp(line, "DRAW ", 5)) {
                uint32_t frame = (uint32_t)strtoul(line + 5, NULL, 10);
                @autoreleasepool {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture     = tex;
                    rp.colorAttachments[0].loadAction  = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[0].clearColor  = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:pso];
                    FrameUniform u = { w, h, frame, is_f16 };
                    [enc setFragmentBytes:&u length:sizeof u atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                }
                printf("DONE %u\n", frame);
                fflush(stdout);
            }
        }
        tex = nil;
        CFRelease(surf);
    }
    return 0;
}

static int run_case(const char *selfPath, const char *label, uint32_t w, uint32_t h,
                    uint32_t rowBytes, uint32_t is_f16, int expectShared, int expectTiledPo, int benchFrames) {
    printf("\n=== [%s] %ux%u (%s, row=%u, expectShared=%d, expectTiledPo=%d) ===\n",
           label, w, h, is_f16 ? "RGBA16F" : "BGRA8", rowBytes, expectShared, expectTiledPo);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sample"] error:&err];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> sampleBuf = [dev newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];

    int64_t ssBase      = read_sysctl_i64("debug.lsdrm_shared_surfs");
    int64_t dirtyBase   = read_sysctl_i64("debug.lsaccel_surf_dirty");
    int64_t poOkBase    = read_sysctl_i64("debug.lsaccel_pageoff_ok");
    int64_t drmPoBase   = read_sysctl_i64("debug.lsdrm_pageoffs");
    int64_t tiledPoBase = read_sysctl_i64("debug.lsdrm_pageoffs_tiled");

    MTLPixelFormat pixFmt = is_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: is_f16 ? @8 : @4,
        (id)kIOSurfaceBytesPerRow: @(rowBytes),
        (id)kIOSurfacePixelFormat: is_f16 ? @(0x52476841) : @(0x42475241), /* 'RGhA' / 'BGRA' */
        (id)kIOSurfaceIsGlobal: @YES,
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) { fprintf(stderr, "IOSurfaceCreate failed\n"); return 1; }
    uint32_t sid = IOSurfaceGetID(surf);

    /* Fill host SysMem with poison sentinel BEFORE producer renders */
    IOSurfaceLock(surf, 0, NULL);
    uint8_t *base0 = (uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t actualRow = IOSurfaceGetBytesPerRow(surf);
    printf("  [IOSurface] sid=%u actualRow=%zu (mod256=%zu sub256=%zu)\n",
           sid, actualRow, actualRow & 255u, (actualRow >> 5) & 7u);
    if (actualRow != rowBytes) {
        printf("  !!! WARN: macOS rounded bytesPerRow %u -> %zu (test target not exercised!)\n", rowBytes, actualRow);
        IOSurfaceUnlock(surf, 0, NULL);
        CFRelease(surf);
        return 1;
    }
    for (uint32_t y = 0; y < h; y++) {
        if (is_f16) {
            uint64_t *rp = (uint64_t *)(base0 + y * actualRow);
            for (uint32_t x = 0; x < w; x++) rp[x] = 0x1122334455667788ull;
        } else {
            uint32_t *rp = (uint32_t *)(base0 + y * actualRow);
            for (uint32_t x = 0; x < w; x++) rp[x] = 0x11223344u;
        }
    }
    IOSurfaceUnlock(surf, 0, NULL);

    /* Spawn independent Producer child process */
    int toChild[2], fromChild[2];
    pipe(toChild); pipe(fromChild);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, toChild[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, fromChild[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, toChild[0]);
    posix_spawn_file_actions_addclose(&fa, toChild[1]);
    posix_spawn_file_actions_addclose(&fa, fromChild[0]);
    posix_spawn_file_actions_addclose(&fa, fromChild[1]);

    char sSid[32], sW[32], sH[32], sF16[8];
    snprintf(sSid, sizeof sSid, "%u", sid);
    snprintf(sW, sizeof sW, "%u", w);
    snprintf(sH, sizeof sH, "%u", h);
    snprintf(sF16, sizeof sF16, "%u", is_f16);
    char *cargv[] = { (char *)selfPath, "--producer", sSid, sW, sH, sF16, NULL };
    pid_t cpid = 0;
    if (posix_spawn(&cpid, selfPath, &fa, NULL, cargv, environ) != 0) {
        fprintf(stderr, "posix_spawn failed\n");
        return 1;
    }
    posix_spawn_file_actions_destroy(&fa);
    close(toChild[0]); close(fromChild[1]);
    FILE *fw = fdopen(toChild[1], "w");
    FILE *fr = fdopen(fromChild[0], "r");

    /* Step 1: Producer draws frame 1 */
    fprintf(fw, "DRAW 1\n"); fflush(fw);
    char resp[128] = {0};
    if (!fgets(resp, sizeof resp, fr) || strncmp(resp, "DONE 1", 6) != 0) {
        fprintf(stderr, "producer failed: '%s'\n", resp);
        return 1;
    }

    int64_t ssAfterDraw    = read_sysctl_i64("debug.lsdrm_shared_surfs");
    int64_t dirtyAfterDraw = read_sysctl_i64("debug.lsaccel_surf_dirty");

    /* Step 2: Consumer opens the SAME IOSurface in Metal & samples directly on GPU (NO IOSurfaceLock!) */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixFmt
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> ctex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!ctex) { fprintf(stderr, "consumer newTextureWithDescriptor failed\n"); return 1; }

    {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:ctex atIndex:0];
        [ce setBuffer:sampleBuf offset:0 atIndex:0];
        FrameUniform u = { w, h, 1, is_f16 };
        [ce setBytes:&u length:sizeof u atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    const uint32_t *gotGpu = (const uint32_t *)sampleBuf.contents;
    int gpuBad = 0;
    for (uint32_t gy = 0; gy < 64; gy++) {
        for (uint32_t gx = 0; gx < 64; gx++) {
            uint32_t sx = (gx * (w - 1u)) / 63u;
            uint32_t sy = (gy * (h - 1u)) / 63u;
            uint32_t exp = expected_bgra(sx, sy, 1);
            uint32_t got = gotGpu[gy * 64 + gx];
            if (got != exp) {
                if (gpuBad < 5) printf("  GPU MISMATCH (%u,%u): got=0x%08x exp=0x%08x\n", sx, sy, got, exp);
                gpuBad++;
            }
        }
    }
    printf("  [GPU->GPU 跨进程采样] %s (4096/4096 像素核验, bad=%d | shared_surfs: %lld->%lld, surf_dirty: %lld->%lld)\n",
           gpuBad == 0 ? "PASS" : "FAIL", gpuBad,
           (long long)ssBase, (long long)ssAfterDraw,
           (long long)dirtyBase, (long long)dirtyAfterDraw);

    /* Step 3: CPU IOSurfaceLock triggers LsVkResource::pageoff -> Ring1 GCE 2D detile (or Ring0 linear) DMA! */
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    int64_t poOkAfter    = read_sysctl_i64("debug.lsaccel_pageoff_ok");
    int64_t drmPoAfter   = read_sysctl_i64("debug.lsdrm_pageoffs");
    int64_t tiledPoAfter = read_sysctl_i64("debug.lsdrm_pageoffs_tiled");
    const uint8_t *cpuBase = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    int cpuBad = 0;
    for (uint32_t y = 0; y < h; y++) {
        if (is_f16) {
            const uint64_t *rp = (const uint64_t *)(cpuBase + y * actualRow);
            for (uint32_t x = 0; x < w; x++) {
                uint64_t exp = expected_rgba16f(x, y, 1);
                if (rp[x] != exp) {
                    if (cpuBad < 5) printf("  CPU PAGEOFF F16 MISMATCH (%u,%u): got=0x%016llx exp=0x%016llx\n",
                                           x, y, (unsigned long long)rp[x], (unsigned long long)exp);
                    cpuBad++;
                }
            }
        } else {
            const uint32_t *rp = (const uint32_t *)(cpuBase + y * actualRow);
            for (uint32_t x = 0; x < w; x++) {
                uint32_t exp = expected_bgra(x, y, 1);
                if (rp[x] != exp) {
                    if (cpuBad < 5) printf("  CPU PAGEOFF MISMATCH (%u,%u): got=0x%08x exp=0x%08x\n", x, y, rp[x], exp);
                    cpuBad++;
                }
            }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    printf("  [CPU IOSurfaceLock pageoff] %s (%u/%u 全像素核验, bad=%d | pageoff_ok: %lld->%lld, lsdrm_pageoffs: %lld->%lld, tiled_pageoffs: %lld->%lld)\n",
           cpuBad == 0 ? "PASS" : "FAIL", w * h, w * h, cpuBad,
           (long long)poOkBase, (long long)poOkAfter,
           (long long)drmPoBase, (long long)drmPoAfter,
           (long long)tiledPoBase, (long long)tiledPoAfter);

    /* Optional Step 4: 60-frame cross-process Producer -> Consumer throughput benchmark */
    if (benchFrames > 0) {
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        int benchBad = 0;
        for (int f = 2; f < 2 + benchFrames; f++) {
            fprintf(fw, "DRAW %d\n", f); fflush(fw);
            if (!fgets(resp, sizeof resp, fr)) { benchBad++; break; }
            @autoreleasepool {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cps];
                [ce setTexture:ctex atIndex:0];
                [ce setBuffer:sampleBuf offset:0 atIndex:0];
                FrameUniform u = { w, h, (uint32_t)f, is_f16 };
                [ce setBytes:&u length:sizeof u atIndex:1];
                [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
            }
            if (((const uint32_t *)sampleBuf.contents)[0] != expected_bgra(0, 0, (uint32_t)f)) benchBad++;
        }
        uint64_t t1 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        double sec = (double)(t1 - t0) / 1e9;
        printf("  [双进程 %d 帧吞吐] %.1f FPS (%.2f ms/frame, verify_bad=%d)\n",
               benchFrames, (double)benchFrames / sec, sec * 1000.0 / (double)benchFrames, benchBad);
        if (benchBad) gpuBad += benchBad;
    }

    /* Cleanup and check refcount leak */
    fprintf(fw, "QUIT\n"); fflush(fw);
    fclose(fw); fclose(fr);
    int st = 0; waitpid(cpid, &st, 0);
    ctex = nil;
    CFRelease(surf);
    usleep(100000);
    int64_t ssFinal = read_sysctl_i64("debug.lsdrm_shared_surfs");
    printf("  [引用计数回收] shared_surfs=%lld (baseline=%lld)\n", (long long)ssFinal, (long long)ssBase);

    int ok = (gpuBad == 0 && cpuBad == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (expectShared) {
        if (dirtyAfterDraw <= dirtyBase) { printf("  !!! WARN: debug.lsaccel_surf_dirty did not increment!\n"); ok = 0; }
        if (poOkAfter <= poOkBase)       { printf("  !!! WARN: debug.lsaccel_pageoff_ok did not increment!\n"); ok = 0; }
        if (drmPoAfter <= drmPoBase)     { printf("  !!! WARN: debug.lsdrm_pageoffs did not increment!\n"); ok = 0; }
        if (expectTiledPo && tiledPoBase >= 0 && tiledPoAfter <= tiledPoBase) {
            printf("  !!! WARN: debug.lsdrm_pageoffs_tiled did not increment!\n");
            ok = 0;
        }
    } else if (expectShared == 0 && ssBase >= 0 && ssAfterDraw > ssBase) {
        printf("  !!! WARN: expected private fallback but shared_surfs incremented (%lld -> %lld)!\n",
               (long long)ssBase, (long long)ssAfterDraw);
        ok = 0;
    }
    return ok ? 0 : 1;
}

static int run_transient_release_case(const char *selfPath, int expectShared) {
    const uint32_t w = 2560, h = 38, rowBytes = 10240; /* Exact 2560x38 menu-bar geometry */
    printf("\n=== [瞬态 MTLTexture 释放保活回归 (菜单栏 2560x38)] expectShared=%d ===\n", expectShared);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sample"] error:&err];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> sampleBuf = [dev newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];

    int64_t ssBase      = read_sysctl_i64("debug.lsdrm_shared_surfs");
    int64_t drmUnpBase  = read_sysctl_i64("debug.lsdrm_unpins");
    int64_t accPinBase  = read_sysctl_i64("debug.lsaccel_surf_pins");
    int64_t accUnpBase  = read_sysctl_i64("debug.lsaccel_surf_unpins");

    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(rowBytes),
        (id)kIOSurfacePixelFormat: @(0x42475241),
        (id)kIOSurfaceIsGlobal: @YES,
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) { fprintf(stderr, "IOSurfaceCreate failed\n"); return 1; }
    uint32_t sid = IOSurfaceGetID(surf);

    /* Fill host SysMem with poison sentinel 0xDEADBEEF before producer draws */
    IOSurfaceLock(surf, 0, NULL);
    uint8_t *base0 = (uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t actualRow = IOSurfaceGetBytesPerRow(surf);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *rp = (uint32_t *)(base0 + y * actualRow);
        for (uint32_t x = 0; x < w; x++) rp[x] = 0xDEADBEEFu;
    }
    IOSurfaceUnlock(surf, 0, NULL);

    /* Spawn Producer, draw frame 7, DROP_TEX, and completely EXIT Producer BEFORE Consumer opens! */
    int toChild[2], fromChild[2];
    pipe(toChild); pipe(fromChild);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, toChild[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&fa, fromChild[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, toChild[0]);
    posix_spawn_file_actions_addclose(&fa, toChild[1]);
    posix_spawn_file_actions_addclose(&fa, fromChild[0]);
    posix_spawn_file_actions_addclose(&fa, fromChild[1]);

    char sSid[32], sW[32], sH[32];
    snprintf(sSid, sizeof sSid, "%u", sid);
    snprintf(sW, sizeof sW, "%u", w);
    snprintf(sH, sizeof sH, "%u", h);
    char *cargv[] = { (char *)selfPath, "--producer", sSid, sW, sH, "0", NULL };
    pid_t cpid = 0;
    if (posix_spawn(&cpid, selfPath, &fa, NULL, cargv, environ) != 0) return 1;
    posix_spawn_file_actions_destroy(&fa);
    close(toChild[0]); close(fromChild[1]);
    FILE *fw = fdopen(toChild[1], "w");
    FILE *fr = fdopen(fromChild[0], "r");

    char resp[128] = {0};
    fprintf(fw, "DRAW 7\n"); fflush(fw);
    if (!fgets(resp, sizeof resp, fr) || strncmp(resp, "DONE 7", 6) != 0) return 1;
    fprintf(fw, "DROP_TEX\n"); fflush(fw);
    if (!fgets(resp, sizeof resp, fr) || strncmp(resp, "DROPPED", 7) != 0) return 1;
    fprintf(fw, "QUIT\n"); fflush(fw);
    fclose(fw); fclose(fr);
    int st = 0; waitpid(cpid, &st, 0);
    usleep(50000); /* Give kernel task cleanup time to run */

    int64_t ssAfterProducerExit = read_sysctl_i64("debug.lsdrm_shared_surfs");

    /* Consumer opens IOSurface TWICE (releasing MTLTexture in between!) to prove NVMTLVramAt fast-path
     * stays 100% valid across transient MTLTexture destruction while IOSurface is alive. */
    int gpuBad = 0;
    for (int pass = 0; pass < 2; pass++) {
        @autoreleasepool {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:w height:h mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> ctex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            if (!ctex) { fprintf(stderr, "consumer pass %d newTextureWithDescriptor failed\n", pass); return 1; }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setTexture:ctex atIndex:0];
            [ce setBuffer:sampleBuf offset:0 atIndex:0];
            FrameUniform u = { w, h, 7, 0 };
            [ce setBytes:&u length:sizeof u atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t *gotGpu = (const uint32_t *)sampleBuf.contents;
            for (uint32_t gy = 0; gy < 64; gy++) {
                for (uint32_t gx = 0; gx < 64; gx++) {
                    uint32_t sx = (gx * (w - 1u)) / 63u;
                    uint32_t sy = (gy * (h - 1u)) / 63u;
                    uint32_t exp = expected_bgra(sx, sy, 7);
                    uint32_t got = gotGpu[gy * 64 + gx];
                    if (got != exp) {
                        if (gpuBad < 5) printf("  PASS%d MISMATCH (%u,%u): got=0x%08x exp=0x%08x\n", pass, sx, sy, got, exp);
                        gpuBad++;
                    }
                }
            }
            ctex = nil;
        }
        usleep(20000);
    }

    /* Now CPU IOSurfaceLock AFTER all MTLTextures are gone -> kernel pageoff MUST still succeed bit-exact! */
    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *cpuBase = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
    int cpuBad = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint32_t *rp = (const uint32_t *)(cpuBase + y * actualRow);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t exp = expected_bgra(x, y, 7);
            if (rp[x] != exp) {
                if (cpuBad < 5) printf("  CPU PAGEOFF MISMATCH (%u,%u): got=0x%08x exp=0x%08x\n", x, y, rp[x], exp);
                cpuBad++;
            }
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);

    /* Release IOSurface -> triggers LsVkResource::free() -> LsDRMUnpinSurface -> VRAM freed! */
    CFRelease(surf);
    usleep(100000);
    int64_t ssFinal     = read_sysctl_i64("debug.lsdrm_shared_surfs");
    int64_t drmUnpAfter = read_sysctl_i64("debug.lsdrm_unpins");
    int64_t accPinAfter = read_sysctl_i64("debug.lsaccel_surf_pins");
    int64_t accUnpAfter = read_sysctl_i64("debug.lsaccel_surf_unpins");

    printf("  [Producer退出后双轮重开采样] %s (8192/8192 核验, bad=%d | shared_surfs: base=%lld -> afterProdExit=%lld -> afterRelease=%lld)\n",
           gpuBad == 0 ? "PASS" : "FAIL", gpuBad,
           (long long)ssBase, (long long)ssAfterProducerExit, (long long)ssFinal);
    printf("  [零MTLTexture存活期 CPU pageoff] %s (%u/%u 核验, bad=%d | pins:%lld->%lld unpins:%lld->%lld drm_unpins:%lld->%lld)\n",
           cpuBad == 0 ? "PASS" : "FAIL", w * h, w * h, cpuBad,
           (long long)accPinBase, (long long)accPinAfter,
           (long long)accUnpBase, (long long)accUnpAfter,
           (long long)drmUnpBase, (long long)drmUnpAfter);

    int ok = (gpuBad == 0 && cpuBad == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    if (expectShared && drmUnpBase >= 0) {
        if (drmUnpAfter <= drmUnpBase) { printf("  !!! WARN: debug.lsdrm_unpins did not increment!\n"); ok = 0; }
        if (accUnpBase >= 0 && accUnpAfter <= accUnpBase) { printf("  !!! WARN: debug.lsaccel_surf_unpins did not increment!\n"); ok = 0; }
    }
    return ok ? 0 : 1;
}

/*
 * Case 7 (Stage 0 stale NVMTLVramAt guard):
 * Simulate an IOSurface whose previous kernel-pinned shared VRAM was reclaimed by LsDRM,
 * leaving a stale NVMTLVramAt:p0 { magic=0x564d5634, seed=S, gen=42 } on the IOSurface while
 * valid pixels live in SysMem at seed S.
 * When opened as a Metal texture, SURF_OPEN_V2 allocates fresh VRAM (LS_SURF_OPEN_OUT_CREATED);
 * NVMTLDriver MUST NOT false-hit the stale NVMTLVramAt tag and MUST upload SysMem bit-exact,
 * while monotonically bumping gen (42 -> 43) and keeping subsequent re-opens zero-upload.
 */
static int run_stale_tag_recreate_case(int expectShared) {
    const uint32_t w = 512, h = 512, row = 2048;
    const uint32_t frame = 77;
    printf("\n=== [Stage0 孤立回收重开防假命中回归 (stale NVMTLVramAt:p0)] %ux%u (expectShared=%d) ===\n",
           w, h, expectShared);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sample"] error:&err];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLBuffer> sampleBuf = [dev newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];

    NSDictionary *props = @{
        (id)kIOSurfaceWidth:           @(w),
        (id)kIOSurfaceHeight:          @(h),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow:     @(row),
        (id)kIOSurfaceAllocSize:       @((size_t)row * h),
        (id)kIOSurfacePixelFormat:     @(0x42475241), /* 'BGRA' */
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) { fprintf(stderr, "IOSurfaceCreate failed\n"); return 1; }

    /* 1. Write known non-zero pattern into SysMem via CPU IOSurfaceLock */
    uint32_t seed = 0;
    IOSurfaceLock(surf, 0, NULL);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(surf);
    size_t actualRow = IOSurfaceGetBytesPerRow(surf);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t *rp = (uint32_t *)(base + y * actualRow);
        for (uint32_t x = 0; x < w; x++) {
            rp[x] = expected_bgra(x, y, frame);
        }
    }
    IOSurfaceUnlock(surf, 0, &seed);

    /* 2. Inject a stale NVMTLVramAt:p0 tag matching current seed (simulating post-unpin state) */
    struct { uint32_t magic, seed, gen; } staleTag = { 0x564d5634u, seed, 42u };
    CFDataRef tagData = CFDataCreate(NULL, (const UInt8 *)&staleTag, sizeof staleTag);
    IOSurfaceSetValue(surf, CFSTR("NVMTLVramAt:p0"), tagData);
    CFRelease(tagData);

    /* 3. Open as MTLTexture (SURF_OPEN_V2 freshly allocates High VRAM -> LS_SURF_OPEN_OUT_CREATED)
     *    and sample all 64x64 points on GPU. Pass 0 = newly created; Pass 1 = existing cache/VRAM hit. */
    int badPass[2] = { 0, 0 };
    uint32_t postGen = 0;
    for (int pass = 0; pass < 2; pass++) {
        @autoreleasepool {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:w height:h mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
            if (!tex) { fprintf(stderr, "stale-tag pass %d newTextureWithDescriptor failed\n", pass); CFRelease(surf); return 1; }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setTexture:tex atIndex:0];
            [ce setBuffer:sampleBuf offset:0 atIndex:0];
            FrameUniform u = { w, h, frame, 0 };
            [ce setBytes:&u length:sizeof u atIndex:1];
            [ce dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            const uint32_t *gotGpu = (const uint32_t *)sampleBuf.contents;
            for (uint32_t gy = 0; gy < 64; gy++) {
                for (uint32_t gx = 0; gx < 64; gx++) {
                    uint32_t sx = (gx * (w - 1u)) / 63u;
                    uint32_t sy = (gy * (h - 1u)) / 63u;
                    uint32_t exp = expected_bgra(sx, sy, frame);
                    uint32_t got = gotGpu[gy * 64 + gx];
                    if (got != exp) {
                        if (badPass[pass] < 4)
                            printf("  STALE-TAG PASS%d MISMATCH (%u,%u): got=0x%08x exp=0x%08x\n", pass, sx, sy, got, exp);
                        badPass[pass]++;
                    }
                }
            }
            if (pass == 0) {
                CFTypeRef v = IOSurfaceCopyValue(surf, CFSTR("NVMTLVramAt:p0"));
                if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == (CFIndex)sizeof staleTag) {
                    struct { uint32_t magic, seed, gen; } cur = { 0, 0, 0 };
                    memcpy(&cur, CFDataGetBytePtr((CFDataRef)v), sizeof cur);
                    postGen = cur.gen;
                }
                if (v) CFRelease(v);
            }
            tex = nil;
        }
    }
    CFRelease(surf);

    int genOk = (!expectShared || postGen >= 43u);
    printf("  [首次新分配强制同步] %s (4096/4096, bad=%d | NVMTLVramAt gen: 42 -> %u %s)\n",
           badPass[0] == 0 ? "PASS" : "FAIL", badPass[0], postGen, genOk ? "monotonic" : "STALE!");
    printf("  [二次重开复用采样]   %s (4096/4096, bad=%d)\n",
           badPass[1] == 0 ? "PASS" : "FAIL", badPass[1]);
    return (badPass[0] == 0 && badPass[1] == 0 && genOk) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc >= 5 && !strcmp(argv[1], "--producer")) {
        uint32_t is_f16 = (argc >= 6) ? (uint32_t)strtoul(argv[5], NULL, 10) : 0u;
        return run_producer((uint32_t)strtoul(argv[2], NULL, 10),
                            (uint32_t)strtoul(argv[3], NULL, 10),
                            (uint32_t)strtoul(argv[4], NULL, 10),
                            is_f16);
    }
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        int64_t ssOn    = read_sysctl_i64("debug.lsdrm_surfshare");
        int64_t tiledOn = read_sysctl_i64("debug.lsdrm_surfshare_tiled");
        printf("Device: %s | debug.lsdrm_surfshare=%lld | debug.lsdrm_surfshare_tiled=%lld\n",
               dev ? dev.name.UTF8String : "(none)", (long long)ssOn, (long long)tiledOn);

        int expectShared = (ssOn == 1);
        int expectTiled  = (ssOn == 1 && tiledOn == 1);

        int rc1  = run_case(argv[0], "2560x1440 BGRA8 跨进程零拷贝+GCE解块",     2560, 1440, 10240, 0, expectShared, expectTiled, 60);
        int rc2  = run_case(argv[0], "777x555 BGRA8 奇数尺寸+256B对齐GCE解块",     777,  555,  3328, 0, expectShared, expectTiled, 0);
        int rc3  = run_case(argv[0], "512x256 RGBA16F 8BPP 跨进程+GCE解块",       512,  256,  4096, 1, expectShared, expectTiled, 0);
        /* 1.3.35: All 7 non-zero dst_sub256 remainders (+32..+224 mod 256) in 2D Tiled GCE detile */
        int rc4a = run_case(argv[0], "1.3.35 32B对齐 sub256=1 (+32B, row=4128)",  1032,  256,  4128, 0, expectTiled,  expectTiled, 0);
        int rc4b = run_case(argv[0], "1.3.35 32B对齐 sub256=2 (+64B, row=4160)",  1040,  256,  4160, 0, expectTiled,  expectTiled, 0);
        int rc4c = run_case(argv[0], "1.3.35 32B对齐 sub256=3 (+96B, row=4192)",  1048,  256,  4192, 0, expectTiled,  expectTiled, 0);
        int rc4d = run_case(argv[0], "1.3.35 32B对齐 sub256=4 (+128B, row=4224)", 1056,  256,  4224, 0, expectTiled,  expectTiled, 0);
        int rc4e = run_case(argv[0], "1.3.35 32B对齐 sub256=5 (+160B, row=4256)", 1064,  256,  4256, 0, expectTiled,  expectTiled, 0);
        int rc4f = run_case(argv[0], "1.3.35 32B对齐 sub256=6 (+192B, row=4032)", 1008,  512,  4032, 0, expectTiled,  expectTiled, 0);
        int rc4g = run_case(argv[0], "1.3.35 32B对齐 sub256=7 (+224B, row=4320)", 1080,  256,  4320, 0, expectTiled,  expectTiled, 0);
        int rc4h = run_case(argv[0], "非32B对齐自动回退 (row=4016, mod32=16)",    1004,  512,  4016, 0, 0,            0,           0);
        int rc5  = run_case(argv[0], "小尺寸门控回退(<256KiB)",                    128,  128,   512, 0, 0,            0,           0);
        int rc6  = run_transient_release_case(argv[0], expectShared);
        int rc7  = run_stale_tag_recreate_case(expectShared);

        int all_ok = (rc1 == 0 && rc2 == 0 && rc3 == 0 &&
                      rc4a == 0 && rc4b == 0 && rc4c == 0 && rc4d == 0 &&
                      rc4e == 0 && rc4f == 0 && rc4g == 0 && rc4h == 0 &&
                      rc5 == 0 && rc6 == 0 && rc7 == 0);
        printf("\n=== 总结：%s ===\n", all_ok ? "ALL PASS" : "FAILED");
        return all_ok ? 0 : 1;
    }
}
