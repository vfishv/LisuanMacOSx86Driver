/*
 * test_metal4.m - Metal 4 regression gate, Opt A/B A/B micro-benchmark,
 *                 and Apple native MetalFX (Spatial + Temporal, Metal 3 & Metal 4)
 *                 end-to-end GPU verification for Lisuan 7G100 on macOS 26+.
 *
 * Build:
 *   xcrun clang -arch x86_64 -O2 -fobjc-arc \
 *     -framework Foundation -framework Metal -framework MetalFX \
 *     ls-metal-plugin/test_metal4.m -o ls-metal-plugin/test_metal4
 *
 * Run:
 *   ./ls-metal-plugin/test_metal4          # full functional suite + benchmarks
 *   NVMTL_M4_OPT=0 ./ls-metal-plugin/test_metal4 --bench   # baseline A/B
 *   NVMTL_M4_OPT=1 ./ls-metal-plugin/test_metal4 --bench   # optimized A/B
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

static int g_pass = 0, g_fail = 0, g_skip = 0;

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e6;
}

#define CHECK(cond, fmt, ...) do { \
    if (cond) { \
        g_pass++; \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__); \
    } else { \
        g_fail++; \
        printf("  [FAIL] " fmt "\n", ##__VA_ARGS__); \
    } \
} while (0)

#define SKIP(fmt, ...) do { \
    g_skip++; \
    printf("  [SKIP] " fmt "\n", ##__VA_ARGS__); \
} while (0)

static NSString *const kTestMSL = @"\n"
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"\n"
"constant uint kScale [[function_constant(0)]];\n"
"\n"
"struct RingParam { uint addVal; uint outIdx; uint pad0; uint pad1; };\n"
"\n"
"kernel void k_ring_compute(\n"
"    constant RingParam &p [[buffer(0)]],\n"
"    device const uint *inBuf [[buffer(1)]],\n"
"    device uint *outBuf [[buffer(2)]],\n"
"    texture2d<float, access::sample> tex [[texture(0)]],\n"
"    sampler samp [[sampler(0)]],\n"
"    uint tid [[thread_position_in_grid]])\n"
"{\n"
"    if (tid == 0) {\n"
"        float4 c = tex.sample(samp, float2(0.5, 0.5));\n"
"        uint tval = (uint)(c.r * 255.0 + 0.5);\n"
"        outBuf[p.outIdx] = inBuf[p.outIdx] + p.addVal + tval;\n"
"    }\n"
"}\n"
"\n"
"kernel void k_specialized(\n"
"    device const uint *inBuf [[buffer(0)]],\n"
"    device uint *outBuf [[buffer(1)]],\n"
"    uint tid [[thread_position_in_grid]])\n"
"{\n"
"    outBuf[tid] = inBuf[tid] * kScale;\n"
"}\n"
"\n"
"kernel void k_tg_sum(\n"
"    device const uint *inBuf [[buffer(0)]],\n"
"    device uint *outBuf [[buffer(1)]],\n"
"    threadgroup uint *tg [[threadgroup(0)]],\n"
"    uint tid [[thread_position_in_threadgroup]])\n"
"{\n"
"    tg[tid] = inBuf[tid];\n"
"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"    if (tid == 0) {\n"
"        uint s = 0;\n"
"        for (uint i = 0; i < 16; i++) s += tg[i];\n"
"        outBuf[0] = s;\n"
"    }\n"
"}\n"
"\n"
"kernel void k_write_sentinel(\n"
"    device uint *outBuf [[buffer(0)]],\n"
"    uint tid [[thread_position_in_grid]])\n"
"{\n"
"    if (tid == 0) outBuf[0] = 0x5A17E101u;\n"
"}\n"
"\n"
"kernel void k_noop(\n"
"    constant uint *u0 [[buffer(0)]],\n"
"    device uint *outBuf [[buffer(1)]],\n"
"    uint tid [[thread_position_in_grid]])\n"
"{\n"
"    if (tid == 0) outBuf[0] = u0[0];\n"
"}\n"
"\n"
"struct VIn { float2 pos; float4 col; };\n"
"struct VOut { float4 pos [[position]]; float4 col; };\n"
"struct DrawTint { float4 tint; };\n"
"\n"
"vertex VOut v_tri(\n"
"    device const VIn *verts [[buffer(0)]],\n"
"    constant DrawTint &u [[buffer(1)]],\n"
"    uint vid [[vertex_id]])\n"
"{\n"
"    VOut o;\n"
"    o.pos = float4(verts[vid].pos, 0.0, 1.0);\n"
"    o.col = verts[vid].col * u.tint;\n"
"    return o;\n"
"}\n"
"\n"
"fragment float4 f_tri(VOut in [[stage_in]], constant DrawTint &u [[buffer(0)]])\n"
"{\n"
"    return in.col * u.tint;\n"
"}\n";

static id<MTLTexture> make_rgba_tex(id<MTLDevice> dev, NSUInteger w, NSUInteger h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    if (!t) return nil;
    size_t n = w * h * 4;
    uint8_t *px = malloc(n);
    for (size_t i = 0; i < w * h; i++) {
        px[i * 4 + 0] = r; px[i * 4 + 1] = g; px[i * 4 + 2] = b; px[i * 4 + 3] = a;
    }
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 4];
    free(px);
    return t;
}

static void sync_m4_queue(id<MTLDevice> dev, id<MTL4CommandQueue> q, id<MTLSharedEvent> ev, uint64_t *seq) {
    (void)dev;
    uint64_t v = ++(*seq);
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    MTLSharedEventListener *l = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
    [ev notifyListener:l atValue:v block:^(id<MTLSharedEvent> e, uint64_t val) {
        (void)e; (void)val;
        dispatch_semaphore_signal(sem);
    }];
    [q signalEvent:ev value:v];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
}

#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000

static void run_functional_tests(id<MTLDevice> dev) {
    NSError *err = nil;

    printf("\n=== [1/8] Metal 4 Device & Allocator allocatedSize / reset ===\n");
    BOOL m4 = [dev supportsFamily:MTLGPUFamilyMetal4];
    CHECK(m4, "supportsFamily(MTLGPUFamilyMetal4) == YES");
    if (!m4) return;

    MTL4CommandQueueDescriptor *qd = [MTL4CommandQueueDescriptor new];
    qd.label = @"test_m4_queue";
    id<MTL4CommandQueue> q = [dev newMTL4CommandQueueWithDescriptor:qd error:&err];
    CHECK(q != nil && err == nil, "newMTL4CommandQueueWithDescriptor");

    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    MTL4CompilerDescriptor *cd = [MTL4CompilerDescriptor new];
    cd.label = @"test_m4_compiler";
    id<MTL4Compiler> comp = [dev newCompilerWithDescriptor:cd error:&err];
    CHECK(alloc && cb && comp && !err, "allocator / commandBuffer / compiler created");

    const char *optEnv = getenv("NVMTL_M4_OPT");
    BOOL optOn = !(optEnv && optEnv[0] == '0');
    uint64_t s0 = alloc.allocatedSize;
    [cb beginCommandBufferWithAllocator:alloc];
    id<MTL4ComputeCommandEncoder> dummyEnc = [cb computeCommandEncoder];
    [dummyEnc endEncoding];
    [cb endCommandBuffer];
    uint64_t s1 = alloc.allocatedSize;
    [alloc reset];
    uint64_t s2 = alloc.allocatedSize;
    if (optOn) {
        CHECK(s0 == 0 && s1 > 0 && s2 == 0, "MTL4CommandAllocator allocatedSize: %llu -> %llu -> reset %llu",
              (unsigned long long)s0, (unsigned long long)s1, (unsigned long long)s2);
    } else {
        CHECK(s0 == 0 && s2 == 0, "MTL4CommandAllocator baseline (NVMTL_M4_OPT=0): %llu -> %llu -> %llu",
              (unsigned long long)s0, (unsigned long long)s1, (unsigned long long)s2);
    }

    id<MTLSharedEvent> syncEv = [dev newSharedEvent];
    uint64_t syncSeq = 0;

    printf("\n=== [2/8] MTL4Compiler Sync + Async Task + Specialized Functions ===\n");
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kTestMSL;
    ld.name = @"test_m4_lib";
    id<MTLLibrary> lib = [comp newLibraryWithDescriptor:ld error:&err];
    CHECK(lib != nil && err == nil, "MTL4Compiler newLibraryWithDescriptor:error:");
    if (!lib) return;

    // Async compute pipeline build via MTL4CompilerTask
    MTL4LibraryFunctionDescriptor *fnRing = [MTL4LibraryFunctionDescriptor new];
    fnRing.library = lib; fnRing.name = @"k_ring_compute";
    MTL4ComputePipelineDescriptor *cpdRing = [MTL4ComputePipelineDescriptor new];
    cpdRing.computeFunctionDescriptor = fnRing;
    cpdRing.label = @"pso_ring";
    __block id<MTLComputePipelineState> psoRing = nil;
    __block NSError *asyncErr = nil;
    dispatch_semaphore_t compSem = dispatch_semaphore_create(0);
    id<MTL4CompilerTask> task = [comp newComputePipelineStateWithDescriptor:cpdRing
                                                        compilerTaskOptions:nil
                                                          completionHandler:^(id<MTLComputePipelineState> p, NSError *e) {
        psoRing = p; asyncErr = e;
        dispatch_semaphore_signal(compSem);
    }];
    [task waitUntilCompleted];
    dispatch_semaphore_wait(compSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    CHECK(psoRing != nil && asyncErr == nil && task.status == MTL4CompilerTaskStatusFinished,
          "Async MTL4CompilerTask compute PSO (status=%ld)", (long)task.status);

    // Specialized function constant pipeline (kScale = 7)
    MTL4LibraryFunctionDescriptor *fnSpecBase = [MTL4LibraryFunctionDescriptor new];
    fnSpecBase.library = lib; fnSpecBase.name = @"k_specialized";
    MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
    uint32_t scaleVal = 7;
    [fcv setConstantValue:&scaleVal type:MTLDataTypeUInt atIndex:0];
    MTL4SpecializedFunctionDescriptor *fnSpec = [MTL4SpecializedFunctionDescriptor new];
    fnSpec.functionDescriptor = fnSpecBase;
    fnSpec.constantValues = fcv;
    MTL4ComputePipelineDescriptor *cpdSpec = [MTL4ComputePipelineDescriptor new];
    cpdSpec.computeFunctionDescriptor = fnSpec;
    id<MTLComputePipelineState> psoSpec = [comp newComputePipelineStateWithDescriptor:cpdSpec compilerTaskOptions:nil error:&err];
    CHECK(psoSpec != nil && err == nil, "MTL4SpecializedFunctionDescriptor compute PSO");

    // Verify specialized shader actually executes with kScale == 7
    {
        id<MTLBuffer> bIn = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        uint32_t *pin = bIn.contents; uint32_t *pout = bOut.contents;
        for (uint32_t i = 0; i < 16; i++) { pin[i] = i + 1; pout[i] = 0; }
        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 4;
        id<MTL4ArgumentTable> tab = [dev newArgumentTableWithDescriptor:atd error:&err];
        [tab setAddress:bIn.gpuAddress atIndex:0];
        [tab setAddress:bOut.gpuAddress atIndex:1];

        [cb beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoSpec];
        [ce setArgumentTable:tab];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb endCommandBuffer];
        [q commit:&cb count:1];
        sync_m4_queue(dev, q, syncEv, &syncSeq);

        BOOL ok = YES;
        for (uint32_t i = 0; i < 16; i++) if (pout[i] != (i + 1) * 7) ok = NO;
        CHECK(ok, "Specialized function constant execution (expected 7*(i+1), got out[0]=%u out[15]=%u)", pout[0], pout[15]);
        [alloc reset];
    }

    printf("\n=== [3/8] MTL4ArgumentTable Delta Push, Ring Offsets, Table Switch & 4-Thread Sharing ===\n");
    {
        const uint32_t N = 16;
        id<MTLBuffer> bRing = [dev newBufferWithLength:N * 256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bInA = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bInB = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
        id<MTLTexture> texA = make_rgba_tex(dev, 8, 8, 100, 0, 0, 255);
        id<MTLTexture> texB = make_rgba_tex(dev, 8, 8, 200, 0, 0, 255);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

        uint32_t *inA = bInA.contents, *inB = bInB.contents, *outP = bOut.contents;
        for (uint32_t i = 0; i < N; i++) {
            uint32_t *rp = (uint32_t *)((uint8_t *)bRing.contents + i * 256);
            rp[0] = 1000 + i * 10; rp[1] = i; rp[2] = 0; rp[3] = 0;
            inA[i] = i + 1;
            inB[i] = (i + 1) * 10;
            outP[i] = 0;
        }

        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 16; atd.maxTextureBindCount = 32; atd.maxSamplerStateBindCount = 8;
        id<MTL4ArgumentTable> tabA = [dev newArgumentTableWithDescriptor:atd error:&err];
        id<MTL4ArgumentTable> tabB = [dev newArgumentTableWithDescriptor:atd error:&err];
        [tabA setAddress:bInA.gpuAddress atIndex:1];
        [tabA setAddress:bOut.gpuAddress atIndex:2];
        [tabA setTexture:texA.gpuResourceID atIndex:0];
        [tabA setSamplerState:samp.gpuResourceID atIndex:0];
        // Populate extra slots to exercise bitmask skipping on unchanged slots
        for (NSUInteger s = 3; s < 12; s++) [tabA setAddress:bInA.gpuAddress atIndex:s];
        for (NSUInteger s = 1; s < 16; s++) [tabA setTexture:texA.gpuResourceID atIndex:s];

        [tabB setAddress:bRing.gpuAddress + 15 * 256 atIndex:0];
        [tabB setAddress:bInB.gpuAddress atIndex:1];
        [tabB setAddress:bOut.gpuAddress atIndex:2];
        [tabB setTexture:texB.gpuResourceID atIndex:0];
        [tabB setSamplerState:samp.gpuResourceID atIndex:0];

        [cb beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoRing];
        [ce setArgumentTable:tabA];
        // 15 incremental ring-buffer slot-0 updates + redundant setArgumentTable:tabA
        for (uint32_t i = 0; i < 15; i++) {
            [tabA setAddress:bRing.gpuAddress + i * 256 atIndex:0];
            [ce setArgumentTable:tabA];   // same table rebind must NOT corrupt delta tracking
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        // Switch to tabB for index 15, then switch back to tabA for index 0 rewrite check
        [ce setArgumentTable:tabB];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb endCommandBuffer];
        [q commit:&cb count:1];
        sync_m4_queue(dev, q, syncEv, &syncSeq);

        BOOL deltaOk = YES;
        for (uint32_t i = 0; i < 15; i++) {
            uint32_t exp = (i + 1) + (1000 + i * 10) + 100;
            if (outP[i] != exp) { printf("    mismatch idx %u: got %u exp %u\n", i, outP[i], exp); deltaOk = NO; }
        }
        uint32_t exp15 = 160 + (1000 + 150) + 200;
        if (outP[15] != exp15) { printf("    mismatch idx 15 (tabB): got %u exp %u\n", outP[15], exp15); deltaOk = NO; }
        CHECK(deltaOk, "Delta ring-offset push (0..14) + table switch tabA->tabB (idx 15=%u)", outP[15]);
        [alloc reset];

        // 4-thread concurrent read-only sharing of ONE static MTL4ArgumentTable
        MTL4ArgumentTableDescriptor *std = [MTL4ArgumentTableDescriptor new];
        std.maxBufferBindCount = 4; std.maxTextureBindCount = 4; std.maxSamplerStateBindCount = 2;
        id<MTL4ArgumentTable> sharedTab = [dev newArgumentTableWithDescriptor:std error:&err];
        id<MTLBuffer> shOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(shOut.contents, 0, 64);
        [sharedTab setAddress:bRing.gpuAddress atIndex:0];
        [sharedTab setAddress:bInA.gpuAddress atIndex:1];
        [sharedTab setAddress:shOut.gpuAddress atIndex:2];
        [sharedTab setTexture:texA.gpuResourceID atIndex:0];
        [sharedTab setSamplerState:samp.gpuResourceID atIndex:0];

        id<MTL4CommandBuffer> cbs[4];
        id<MTL4CommandAllocator> als[4];
        for (int t = 0; t < 4; t++) { als[t] = [dev newCommandAllocator]; cbs[t] = [dev newCommandBuffer]; }
        dispatch_group_t grp = dispatch_group_create();
        for (int t = 0; t < 4; t++) {
            id<MTL4CommandBuffer> lcb = cbs[t];
            id<MTL4CommandAllocator> lal = als[t];
            dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                [lcb beginCommandBufferWithAllocator:lal];
                id<MTL4ComputeCommandEncoder> lce = [lcb computeCommandEncoder];
                [lce setComputePipelineState:psoRing];
                [lce setArgumentTable:sharedTab];
                for (int k = 0; k < 50; k++)
                    [lce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [lce endEncoding];
                [lcb endCommandBuffer];
            });
        }
        dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
        [q commit:cbs count:4];
        sync_m4_queue(dev, q, syncEv, &syncSeq);
        uint32_t shVal = ((uint32_t *)shOut.contents)[0];
        CHECK(shVal == 1 + 1000 + 100, "4-thread concurrent read-only MTL4ArgumentTable recording (val=%u)", shVal);
    }

    printf("\n=== [4/8] Unified Compute+Blit Interleaving + Threadgroup Memory ===\n");
    {
        MTL4LibraryFunctionDescriptor *fnTg = [MTL4LibraryFunctionDescriptor new];
        fnTg.library = lib; fnTg.name = @"k_tg_sum";
        MTL4ComputePipelineDescriptor *cpdTg = [MTL4ComputePipelineDescriptor new];
        cpdTg.computeFunctionDescriptor = fnTg;
        id<MTLComputePipelineState> psoTg = [comp newComputePipelineStateWithDescriptor:cpdTg compilerTaskOptions:nil error:&err];
        id<MTLBuffer> bSrc = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bMid = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut1 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut2 = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        for (uint32_t i = 0; i < 16; i++) ((uint32_t *)bSrc.contents)[i] = i + 1; // sum = 136
        memset(bOut1.contents, 0, 16); memset(bOut2.contents, 0, 16);

        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 4;
        id<MTL4ArgumentTable> tab = [dev newArgumentTableWithDescriptor:atd error:&err];
        [tab setAddress:bMid.gpuAddress atIndex:0];
        [tab setAddress:bOut1.gpuAddress atIndex:1];

        [cb beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce fillBuffer:bMid range:NSMakeRange(0, 64) value:0];
        [ce copyFromBuffer:bSrc sourceOffset:0 toBuffer:bMid destinationOffset:0 size:64];
        [ce setComputePipelineState:psoTg];
        [ce setThreadgroupMemoryLength:64 atIndex:0];
        [ce setArgumentTable:tab];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        // Interleave a Blit copy in the middle, then dispatch again (verifies _tgLen survives Blit!)
        [ce copyFromBuffer:bOut1 sourceOffset:0 toBuffer:bOut2 destinationOffset:4 size:4];
        [tab setAddress:bOut2.gpuAddress atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb endCommandBuffer];
        [q commit:&cb count:1];
        sync_m4_queue(dev, q, syncEv, &syncSeq);

        uint32_t v1 = ((uint32_t *)bOut1.contents)[0];
        uint32_t v2 = ((uint32_t *)bOut2.contents)[0];
        uint32_t vCopy = ((uint32_t *)bOut2.contents)[1];
        CHECK(v1 == 136 && v2 == 136 && vCopy == 136,
              "Unified Blit+Compute+TGMem+Blit+Compute (out1=%u out2=%u copied=%u, exp=136)", v1, v2, vCopy);
        [alloc reset];
    }

    printf("\n=== [5/8] Render Pass + Indexed Draws + Suspending/Resuming + CommitFeedback ===\n");
    {
        MTL4LibraryFunctionDescriptor *fv = [MTL4LibraryFunctionDescriptor new]; fv.library = lib; fv.name = @"v_tri";
        MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new]; ff.library = lib; ff.name = @"f_tri";
        MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
        rpd.vertexFunctionDescriptor = fv; rpd.fragmentFunctionDescriptor = ff;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [comp newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];
        CHECK(rpso != nil && err == nil, "MTL4RenderPipelineDescriptor built");

        if (rpso) {
            // Match MSL struct VIn { float2 pos; float4 col; } alignment (16-byte aligned float4 -> 32 bytes/vertex)
            typedef struct { float x, y, pad0, pad1; float r, g, b, a; } V;
            V verts[9] = {
                // Left red triangle
                {-1.0f, -1.0f, 0,0, 1,0,0,1}, {-0.34f, -1.0f, 0,0, 1,0,0,1}, {-0.67f, 1.0f, 0,0, 1,0,0,1},
                // Center green triangle
                {-0.33f, -1.0f, 0,0, 0,1,0,1}, { 0.33f, -1.0f, 0,0, 0,1,0,1}, { 0.00f, 1.0f, 0,0, 0,1,0,1},
                // Right blue triangle
                { 0.34f, -1.0f, 0,0, 0,0,1,1}, { 1.00f, -1.0f, 0,0, 0,0,1,1}, { 0.67f, 1.0f, 0,0, 0,0,1,1},
            };
            uint16_t indices[12] = { 0,1,2, 0, 3,4,5, 0, 6,7,8, 0 }; // 8-byte stride per tri (offsets 0, 8, 16)
            float white[4] = { 1, 1, 1, 1 };

            id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ub = [dev newBufferWithBytes:white length:sizeof(white) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_rgba_tex(dev, 96, 32, 0, 0, 0, 255);

            MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
            atd.maxBufferBindCount = 4;
            id<MTL4ArgumentTable> vt = [dev newArgumentTableWithDescriptor:atd error:&err];
            id<MTL4ArgumentTable> ft = [dev newArgumentTableWithDescriptor:atd error:&err];
            [vt setAddress:vb.gpuAddress atIndex:0];
            [vt setAddress:ub.gpuAddress atIndex:1];
            [ft setAddress:ub.gpuAddress atIndex:0];

            MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
            pass.colorAttachments[0].texture = rt;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

            id<MTL4CommandBuffer> cbs[3];
            MTL4RenderEncoderOptions opts[3] = {
                MTL4RenderEncoderOptionSuspending,
                MTL4RenderEncoderOptionResuming | MTL4RenderEncoderOptionSuspending,
                MTL4RenderEncoderOptionResuming
            };
            for (int k = 0; k < 3; k++) {
                cbs[k] = [dev newCommandBuffer];
                [cbs[k] beginCommandBufferWithAllocator:alloc];
                id<MTL4RenderCommandEncoder> re = [cbs[k] renderCommandEncoderWithDescriptor:pass options:opts[k]];
                [re setRenderPipelineState:rpso];
                [re setArgumentTable:vt atStages:MTLRenderStageVertex];
                [re setArgumentTable:ft atStages:MTLRenderStageFragment];
                [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                              indexBuffer:ib.gpuAddress + (uint64_t)k * 8 indexBufferLength:6];
                [re endEncoding];
                [cbs[k] endCommandBuffer];
            }

            __block BOOL fbFired = NO;
            __block NSError *fbErr = nil;
            dispatch_semaphore_t fbSem = dispatch_semaphore_create(0);
            MTL4CommitOptions *co = [MTL4CommitOptions new];
            [co addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
                fbFired = YES; fbErr = fb.error;
                dispatch_semaphore_signal(fbSem);
            }];
            [q commit:cbs count:3 options:co];
            dispatch_semaphore_wait(fbSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
            sync_m4_queue(dev, q, syncEv, &syncSeq);

            uint8_t px[96 * 32 * 4] = {0};
            [rt getBytes:px bytesPerRow:96 * 4 fromRegion:MTLRegionMake2D(0, 0, 96, 32) mipmapLevel:0];
            uint8_t *pL = &px[(24 * 96 + 16) * 4];
            uint8_t *pC = &px[(24 * 96 + 48) * 4];
            uint8_t *pR = &px[(24 * 96 + 80) * 4];
            CHECK(fbFired && fbErr == nil, "MTL4CommitOptions feedback fired cleanly");
            CHECK(pL[0] > 200 && pL[1] < 20 && pC[1] > 200 && pC[0] < 20 && pR[2] > 200 && pR[0] < 20,
                  "3-part Suspending/Resuming indexed render (L=%u,%u,%u C=%u,%u,%u R=%u,%u,%u)",
                  pL[0], pL[1], pL[2], pC[0], pC[1], pC[2], pR[0], pR[1], pR[2]);
            [alloc reset];
        }
    }

    printf("\n=== [6/8] Queue waitForEvent Coalescing (Single, Multi-Wait FIFO, Wait->Signal) ===\n");
    {
        MTL4LibraryFunctionDescriptor *fnSent = [MTL4LibraryFunctionDescriptor new];
        fnSent.library = lib; fnSent.name = @"k_write_sentinel";
        MTL4ComputePipelineDescriptor *cpdSent = [MTL4ComputePipelineDescriptor new];
        cpdSent.computeFunctionDescriptor = fnSent;
        id<MTLComputePipelineState> psoSent = [comp newComputePipelineStateWithDescriptor:cpdSent compilerTaskOptions:nil error:&err];

        id<MTLBuffer> bSent = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        ((uint32_t *)bSent.contents)[0] = 0;
        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 2;
        id<MTL4ArgumentTable> tab = [dev newArgumentTableWithDescriptor:atd error:&err];
        [tab setAddress:bSent.gpuAddress atIndex:0];

        id<MTLSharedEvent> evA = [dev newSharedEvent];
        id<MTLSharedEvent> evB = [dev newSharedEvent];
        id<MTLSharedEvent> evDone = [dev newSharedEvent];

        [cb beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoSent];
        [ce setArgumentTable:tab];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb endCommandBuffer];

        // Enqueue TWO waits before commit (coalesced onto cb's head), then signal evDone=1
        [q waitForEvent:evA value:1];
        [q waitForEvent:evB value:1];
        [q commit:&cb count:1];
        [q signalEvent:evDone value:1];

        // Verify GPU has NOT run before evA & evB are signaled
        usleep(15000);
        uint32_t beforeVal = ((uint32_t *)bSent.contents)[0];
        evA.signaledValue = 1;
        usleep(15000);
        uint32_t midVal = ((uint32_t *)bSent.contents)[0];

        dispatch_semaphore_t doneSem = dispatch_semaphore_create(0);
        MTLSharedEventListener *l = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
        [evDone notifyListener:l atValue:1 block:^(id<MTLSharedEvent> e, uint64_t val) {
            (void)e; (void)val;
            dispatch_semaphore_signal(doneSem);
        }];
        evB.signaledValue = 1;
        long timedOut = dispatch_semaphore_wait(doneSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        uint32_t afterVal = ((uint32_t *)bSent.contents)[0];
        CHECK(beforeVal == 0 && midVal == 0 && timedOut == 0 && afterVal == 0x5A17E101u,
              "Multi-waitForEvent coalescing FIFO (before=0x%x afterA=0x%x afterB=0x%x)", beforeVal, midVal, afterVal);

        // Wait -> Signal directly without commit in between (must flush pending waits & not deadlock!)
        id<MTLSharedEvent> evC = [dev newSharedEvent];
        id<MTLSharedEvent> evD = [dev newSharedEvent];
        [q waitForEvent:evC value:1];
        [q signalEvent:evD value:1];
        usleep(10000);
        uint64_t dBefore = evD.signaledValue;
        dispatch_semaphore_t dSem = dispatch_semaphore_create(0);
        [evD notifyListener:l atValue:1 block:^(id<MTLSharedEvent> e, uint64_t val) {
            (void)e; (void)val;
            dispatch_semaphore_signal(dSem);
        }];
        evC.signaledValue = 1;
        long dTo = dispatch_semaphore_wait(dSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        CHECK(dBefore == 0 && dTo == 0 && evD.signaledValue == 1,
              "Queue waitForEvent -> signalEvent (no commit) flush (before=%llu after=%llu)",
              (unsigned long long)dBefore, (unsigned long long)evD.signaledValue);
        [alloc reset];
    }

    printf("\n=== [7/8] MTL4CounterHeap Timestamps & Resolve ===\n");
    {
        MTL4CounterHeapDescriptor *chd = [MTL4CounterHeapDescriptor new];
        chd.type = MTL4CounterHeapTypeTimestamp;
        chd.count = 4;
        id<MTL4CounterHeap> heap = [dev newCounterHeapWithDescriptor:chd error:&err];
        if (!heap) {
            SKIP("newCounterHeapWithDescriptor refused: %s", err ? err.localizedDescription.UTF8String : "nil");
        } else {
            id<MTLBuffer> bTs = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
            memset(bTs.contents, 0, 64);
            id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
            MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
            atd.maxBufferBindCount = 2;
            id<MTL4ArgumentTable> tab = [dev newArgumentTableWithDescriptor:atd error:&err];
            [tab setAddress:bOut.gpuAddress atIndex:0];
            [tab setAddress:bOut.gpuAddress atIndex:1];

            [cb beginCommandBufferWithAllocator:alloc];
            [cb writeTimestampIntoHeap:heap atIndex:0];
            id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoSpec];
            [ce setArgumentTable:tab];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding];
            [cb writeTimestampIntoHeap:heap atIndex:1];
            [cb resolveCounterHeap:heap withRange:NSMakeRange(0, 2)
                        intoBuffer:MTL4BufferRangeMake(bTs.gpuAddress, 16)
                         waitFence:nil updateFence:nil];
            [cb endCommandBuffer];
            // resolveCounterHeap: copies resolved timestamps inside cb's completedHandler;
            // waiting on MTL4CommitOptions feedback (registered after resolveCounterHeap:)
            // guarantees the CPU memcpy has landed before we inspect bTs.contents.
            dispatch_semaphore_t tsSem = dispatch_semaphore_create(0);
            MTL4CommitOptions *tco = [MTL4CommitOptions new];
            [tco addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
                (void)fb;
                dispatch_semaphore_signal(tsSem);
            }];
            [q commit:&cb count:1 options:tco];
            dispatch_semaphore_wait(tsSem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));

            uint64_t *ts = bTs.contents;
            CHECK(ts[0] > 0 && ts[1] >= ts[0], "MTL4CounterHeap timestamps resolved (t0=%llu t1=%llu dt=%llu)",
                  (unsigned long long)ts[0], (unsigned long long)ts[1], (unsigned long long)(ts[1] - ts[0]));
            [alloc reset];
        }
    }

    printf("\n=== [8/8] Apple Native MetalFX (Spatial + Temporal, Metal 3 & Metal 4) ===\n");
    {
        const NSUInteger inW = 640, inH = 360, outW = 1280, outH = 720;
        id<MTLCommandQueue> q3 = [dev newCommandQueue];

        // Input texture: solid teal-blue-red gradient (BGRA8Unorm)
        MTLTextureDescriptor *inTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:inW height:inH mipmapped:NO];
        inTd.storageMode = MTLStorageModeShared;
        inTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> inColor = [dev newTextureWithDescriptor:inTd];
        uint8_t *inPx = malloc(inW * inH * 4);
        for (NSUInteger y = 0; y < inH; y++) {
            for (NSUInteger x = 0; x < inW; x++) {
                size_t o = (y * inW + x) * 4;
                inPx[o + 0] = (uint8_t)(40 + (x * 180) / inW);  // B
                inPx[o + 1] = (uint8_t)(60 + (y * 160) / inH);  // G
                inPx[o + 2] = 200;                               // R
                inPx[o + 3] = 255;                               // A
            }
        }
        [inColor replaceRegion:MTLRegionMake2D(0, 0, inW, inH) mipmapLevel:0 withBytes:inPx bytesPerRow:inW * 4];
        free(inPx);

        MTLTextureDescriptor *outTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:outW height:outH mipmapped:NO];
        outTd.storageMode = MTLStorageModeShared;
        outTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        id<MTLTexture> outColor = [dev newTextureWithDescriptor:outTd];

        // 8a. Metal 3 Native MTLFXSpatialScaler
        MTLFXSpatialScalerDescriptor *ssd = [MTLFXSpatialScalerDescriptor new];
        ssd.inputWidth = inW; ssd.inputHeight = inH;
        ssd.outputWidth = outW; ssd.outputHeight = outH;
        ssd.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
        ssd.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
        ssd.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        id<MTLFXSpatialScaler> ss3 = [ssd newSpatialScalerWithDevice:dev];
        if (!ss3) {
            CHECK(NO, "MTLFXSpatialScaler (Metal 3) creation");
        } else {
            ss3.colorTexture = inColor;
            ss3.outputTexture = outColor;
            // Warmup + timed 10-frame run
            id<MTLCommandBuffer> wcb = [q3 commandBuffer];
            [ss3 encodeToCommandBuffer:wcb];
            [wcb commit]; [wcb waitUntilCompleted];

            double t0 = now_ms();
            for (int f = 0; f < 10; f++) {
                id<MTLCommandBuffer> fcb = [q3 commandBuffer];
                [ss3 encodeToCommandBuffer:fcb];
                [fcb commit];
                if (f == 9) [fcb waitUntilCompleted];
            }
            double ms = (now_ms() - t0) / 10.0;
            uint8_t px[4] = {0};
            [outColor getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(outW / 2, outH / 2, 1, 1) mipmapLevel:0];
            // At center: B ~ 130, G ~ 140, R ~ 200
            BOOL ok = (wcb.error == nil) && abs((int)px[0] - 130) < 25 && abs((int)px[1] - 140) < 25 && abs((int)px[2] - 200) < 25;
            CHECK(ok, "Native MTLFXSpatialScaler 640x360->1280x720 (center BGRA=%u,%u,%u,%u, %.2f ms/frame)",
                  px[0], px[1], px[2], px[3], ms);
        }

        // 8b. Metal 3 Native MTLFXTemporalScaler
        MTLTextureDescriptor *depthTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:inW height:inH mipmapped:NO];
        depthTd.storageMode = MTLStorageModePrivate;
        depthTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> inDepth = [dev newTextureWithDescriptor:depthTd];

        MTLTextureDescriptor *motTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float width:inW height:inH mipmapped:NO];
        motTd.storageMode = MTLStorageModeShared;
        motTd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> inMotion = [dev newTextureWithDescriptor:motTd];
        void *zeros = calloc(inW * inH, 4);
        [inMotion replaceRegion:MTLRegionMake2D(0, 0, inW, inH) mipmapLevel:0 withBytes:zeros bytesPerRow:inW * 4];
        free(zeros);

        // Clear depth texture via render pass
        {
            id<MTLCommandBuffer> ccb = [q3 commandBuffer];
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.depthAttachment.texture = inDepth;
            rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.storeAction = MTLStoreActionStore;
            rpd.depthAttachment.clearDepth = 0.5;
            id<MTLRenderCommandEncoder> re = [ccb renderCommandEncoderWithDescriptor:rpd];
            [re endEncoding];
            [ccb commit]; [ccb waitUntilCompleted];
        }

        MTLFXTemporalScalerDescriptor *tsd = [MTLFXTemporalScalerDescriptor new];
        tsd.inputWidth = inW; tsd.inputHeight = inH;
        tsd.outputWidth = outW; tsd.outputHeight = outH;
        tsd.colorTextureFormat = MTLPixelFormatBGRA8Unorm;
        tsd.depthTextureFormat = MTLPixelFormatDepth32Float;
        tsd.motionTextureFormat = MTLPixelFormatRG16Float;
        tsd.outputTextureFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLFXTemporalScaler> ts3 = [tsd newTemporalScalerWithDevice:dev];
        if (!ts3) {
            CHECK(NO, "MTLFXTemporalScaler (Metal 3) creation");
        } else {
            id<MTLTexture> outTemp = [dev newTextureWithDescriptor:outTd];
            ts3.colorTexture = inColor;
            ts3.depthTexture = inDepth;
            ts3.motionTexture = inMotion;
            ts3.outputTexture = outTemp;
            ts3.motionVectorScaleX = 1.0f; ts3.motionVectorScaleY = 1.0f;

            // Warmup 2 frames (frame 0 reset=YES, frame 1 steady)
            NSError *tsErr = nil;
            for (int f = 0; f < 2; f++) {
                ts3.reset = (f == 0);
                id<MTLCommandBuffer> wcb = [q3 commandBuffer];
                [ts3 encodeToCommandBuffer:wcb];
                [wcb commit]; [wcb waitUntilCompleted];
                if (wcb.error) tsErr = wcb.error;
            }
            double t0 = now_ms();
            for (int f = 0; f < 10; f++) {
                ts3.reset = NO;
                id<MTLCommandBuffer> fcb = [q3 commandBuffer];
                [ts3 encodeToCommandBuffer:fcb];
                [fcb commit];
                if (f == 9) { [fcb waitUntilCompleted]; if (fcb.error) tsErr = fcb.error; }
            }
            double ms = (now_ms() - t0) / 10.0;
            uint8_t px[4] = {0};
            [outTemp getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(outW / 2, outH / 2, 1, 1) mipmapLevel:0];
            BOOL ok = (tsErr == nil) && abs((int)px[0] - 130) < 30 && abs((int)px[1] - 140) < 30 && abs((int)px[2] - 200) < 30;
            CHECK(ok, "Native MTLFXTemporalScaler 640x360->1280x720 (center BGRA=%u,%u,%u,%u, %.2f ms/frame)",
                  px[0], px[1], px[2], px[3], ms);
        }

        // 8c. Metal 4 Native MTL4FXSpatialScaler (compiler: entry point)
        if ([ssd respondsToSelector:@selector(newSpatialScalerWithDevice:compiler:)]) {
            id<MTL4FXSpatialScaler> ss4 = [ssd newSpatialScalerWithDevice:dev compiler:comp];
            if (!ss4) {
                SKIP("MTL4FXSpatialScaler (newSpatialScalerWithDevice:compiler:) returned nil on this OS/driver");
            } else {
                id<MTLTexture> out4 = [dev newTextureWithDescriptor:outTd];
                ss4.colorTexture = inColor;
                ss4.outputTexture = out4;
                [cb beginCommandBufferWithAllocator:alloc];
                [ss4 encodeToCommandBuffer:cb];
                [cb endCommandBuffer];
                [q commit:&cb count:1];
                sync_m4_queue(dev, q, syncEv, &syncSeq);
                uint8_t px[4] = {0};
                [out4 getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(outW / 2, outH / 2, 1, 1) mipmapLevel:0];
                BOOL ok = abs((int)px[0] - 130) < 25 && abs((int)px[1] - 140) < 25 && abs((int)px[2] - 200) < 25;
                CHECK(ok, "Native MTL4FXSpatialScaler (Metal 4 compiler+CB, center BGRA=%u,%u,%u,%u)",
                      px[0], px[1], px[2], px[3]);
                [alloc reset];
            }
        }

        // 8d. Metal 4 Native MTL4FXTemporalScaler (compiler: entry point)
        if ([tsd respondsToSelector:@selector(newTemporalScalerWithDevice:compiler:)]) {
            id<MTL4FXTemporalScaler> ts4 = [tsd newTemporalScalerWithDevice:dev compiler:comp];
            if (!ts4) {
                SKIP("MTL4FXTemporalScaler (newTemporalScalerWithDevice:compiler:) returned nil on this OS/driver");
            } else {
                id<MTLTexture> outT4 = [dev newTextureWithDescriptor:outTd];
                ts4.colorTexture = inColor;
                ts4.depthTexture = inDepth;
                ts4.motionTexture = inMotion;
                ts4.outputTexture = outT4;
                ts4.motionVectorScaleX = 1.0f; ts4.motionVectorScaleY = 1.0f;
                for (int f = 0; f < 3; f++) {
                    ts4.reset = (f == 0);
                    [cb beginCommandBufferWithAllocator:alloc];
                    [ts4 encodeToCommandBuffer:cb];
                    [cb endCommandBuffer];
                    [q commit:&cb count:1];
                }
                sync_m4_queue(dev, q, syncEv, &syncSeq);
                uint8_t px[4] = {0};
                [outT4 getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(outW / 2, outH / 2, 1, 1) mipmapLevel:0];
                BOOL ok = abs((int)px[0] - 130) < 30 && abs((int)px[1] - 140) < 30 && abs((int)px[2] - 200) < 30;
                CHECK(ok, "Native MTL4FXTemporalScaler (Metal 4 compiler+CB, center BGRA=%u,%u,%u,%u)",
                      px[0], px[1], px[2], px[3]);
                [alloc reset];
            }
        }
    }
}

static void run_benchmarks(id<MTLDevice> dev) {
    NSError *err = nil;
    const char *optEnv = getenv("NVMTL_M4_OPT");
    printf("\n=== Metal 4 Micro-Benchmarks (NVMTL_M4_OPT=%s) ===\n", optEnv ? optEnv : "default(1)");

    id<MTL4CommandQueue> q = [dev newMTL4CommandQueue];
    id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    id<MTL4Compiler> comp = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
    MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
    ld.source = kTestMSL;
    id<MTLLibrary> lib = [comp newLibraryWithDescriptor:ld error:&err];
    if (!lib) { printf("  [BENCH FAIL] library compile failed\n"); return; }

    MTL4LibraryFunctionDescriptor *fnNoop = [MTL4LibraryFunctionDescriptor new];
    fnNoop.library = lib; fnNoop.name = @"k_noop";
    MTL4ComputePipelineDescriptor *cpd = [MTL4ComputePipelineDescriptor new];
    cpd.computeFunctionDescriptor = fnNoop;
    id<MTLComputePipelineState> psoNoop = [comp newComputePipelineStateWithDescriptor:cpd compilerTaskOptions:nil error:&err];

    // Bench 1: 20,000 Compute dispatches with 16 buffers + 32 textures + 8 samplers bound,
    // changing ONLY slot 0 (ring buffer offset) per dispatch — pure CPU encode time!
    {
        const int kDispatches = 20000;
        id<MTLBuffer> ring = [dev newBufferWithLength:256 * 256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        NSMutableArray<id<MTLBuffer>> *extraBufs = [NSMutableArray new];
        for (int i = 0; i < 14; i++) [extraBufs addObject:[dev newBufferWithLength:256 options:MTLResourceStorageModeShared]];
        NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray new];
        for (int i = 0; i < 32; i++) [texs addObject:make_rgba_tex(dev, 4, 4, (uint8_t)i, 0, 0, 255)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 64; atd.maxTextureBindCount = 256; atd.maxSamplerStateBindCount = 64;
        id<MTL4ArgumentTable> tab = [dev newArgumentTableWithDescriptor:atd error:&err];
        [tab setAddress:ring.gpuAddress atIndex:0];
        [tab setAddress:outB.gpuAddress atIndex:1];
        for (int i = 0; i < 14; i++) [tab setAddress:extraBufs[i].gpuAddress atIndex:2 + i];
        for (int i = 0; i < 32; i++) [tab setTexture:texs[i].gpuResourceID atIndex:i];
        for (int i = 0; i < 8; i++)  [tab setSamplerState:samp.gpuResourceID atIndex:i];

        // Warmup 100
        [cb beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:psoNoop];
        [ce setArgumentTable:tab];
        for (int i = 0; i < 100; i++) {
            [tab setAddress:ring.gpuAddress + (uint64_t)(i & 255) * 256 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [ce endEncoding]; [cb endCommandBuffer]; [alloc reset];

        // Timed encode (not committed so we measure pure CPU encoding overhead cleanly)
        id<MTL4CommandBuffer> bcb = [dev newCommandBuffer];
        [bcb beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> bce = [bcb computeCommandEncoder];
        [bce setComputePipelineState:psoNoop];
        [bce setArgumentTable:tab];
        double t0 = now_ms();
        for (int i = 0; i < kDispatches; i++) {
            [tab setAddress:ring.gpuAddress + (uint64_t)(i & 255) * 256 atIndex:0];
            [bce setArgumentTable:tab];
            [bce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        double elapsedMs = now_ms() - t0;
        [bce endEncoding]; [bcb endCommandBuffer]; [alloc reset];
        printf("  [BENCH 1] Compute ArgTable delta push (%d dispatches, 16B+32T+8S): %.2f ms total (%.2f us/dispatch)\n",
               kDispatches, elapsedMs, elapsedMs * 1000.0 / kDispatches);
    }

    // Bench 2: 10,000 Render Indexed Draws with Vertex+Fragment tables (16B+16T+4S each),
    // updating 1 uniform ring slot per draw — pure CPU encode time!
    {
        const int kDraws = 10000;
        MTL4LibraryFunctionDescriptor *fv = [MTL4LibraryFunctionDescriptor new]; fv.library = lib; fv.name = @"v_tri";
        MTL4LibraryFunctionDescriptor *ff = [MTL4LibraryFunctionDescriptor new]; ff.library = lib; ff.name = @"f_tri";
        MTL4RenderPipelineDescriptor *rpd = [MTL4RenderPipelineDescriptor new];
        rpd.vertexFunctionDescriptor = fv; rpd.fragmentFunctionDescriptor = ff;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [comp newRenderPipelineStateWithDescriptor:rpd compilerTaskOptions:nil error:&err];

        id<MTLBuffer> vb = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        id<MTLBuffer> uRing = [dev newBufferWithLength:256 * 256 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rgba_tex(dev, 64, 64, 0, 0, 0, 255);
        id<MTLTexture> st = make_rgba_tex(dev, 4, 4, 255, 0, 0, 255);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 32; atd.maxTextureBindCount = 64; atd.maxSamplerStateBindCount = 16;
        id<MTL4ArgumentTable> vt = [dev newArgumentTableWithDescriptor:atd error:&err];
        id<MTL4ArgumentTable> ft = [dev newArgumentTableWithDescriptor:atd error:&err];
        [vt setAddress:vb.gpuAddress atIndex:0];
        [vt setAddress:uRing.gpuAddress atIndex:1];
        for (int i = 2; i < 16; i++) [vt setAddress:uRing.gpuAddress + i * 256 atIndex:i];
        for (int i = 0; i < 16; i++) [vt setTexture:st.gpuResourceID atIndex:i];
        [ft setAddress:uRing.gpuAddress atIndex:0];
        for (int i = 1; i < 16; i++) [ft setAddress:uRing.gpuAddress + i * 256 atIndex:i];
        for (int i = 0; i < 16; i++) [ft setTexture:st.gpuResourceID atIndex:i];
        for (int i = 0; i < 4; i++)  [ft setSamplerState:samp.gpuResourceID atIndex:i];

        MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
        pass.colorAttachments[0].texture = rt;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTL4CommandBuffer> rcb = [dev newCommandBuffer];
        [rcb beginCommandBufferWithAllocator:alloc];
        id<MTL4RenderCommandEncoder> re = [rcb renderCommandEncoderWithDescriptor:pass];
        [re setRenderPipelineState:rpso];
        [re setArgumentTable:vt atStages:MTLRenderStageVertex];
        [re setArgumentTable:ft atStages:MTLRenderStageFragment];
        double t0 = now_ms();
        for (int i = 0; i < kDraws; i++) {
            uint64_t uaddr = uRing.gpuAddress + (uint64_t)(i & 255) * 256;
            [vt setAddress:uaddr atIndex:1];
            [ft setAddress:uaddr atIndex:0];
            [re setArgumentTable:vt atStages:MTLRenderStageVertex];
            [re setArgumentTable:ft atStages:MTLRenderStageFragment];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                          indexBuffer:ib.gpuAddress + (uint64_t)(i & 255) * 16 indexBufferLength:6];
        }
        double elapsedMs = now_ms() - t0;
        [re endEncoding]; [rcb endCommandBuffer]; [alloc reset];
        printf("  [BENCH 2] Render indexed draw + V/F ArgTable delta (%d draws, 32B+32T+4S): %.2f ms total (%.2f us/draw)\n",
               kDraws, elapsedMs, elapsedMs * 1000.0 / kDraws);
    }

    // Bench 3: 300 Queue waitForEvent -> commit cycles (pre-signaled event, tests empty-CB elimination!)
    {
        const int kCycles = 300;
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        ev.signaledValue = 1;
        id<MTLSharedEvent> doneEv = [dev newSharedEvent];
        uint64_t doneSeq = 0;

        id<MTLBuffer> bIn = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
        atd.maxBufferBindCount = 2;
        id<MTL4ArgumentTable> tab = [dev newArgumentTableWithDescriptor:atd error:&err];
        [tab setAddress:bIn.gpuAddress atIndex:0];
        [tab setAddress:bOut.gpuAddress atIndex:1];

        double t0 = now_ms();
        for (int i = 0; i < kCycles; i++) {
            [cb beginCommandBufferWithAllocator:alloc];
            id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoNoop];
            [ce setArgumentTable:tab];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            [cb endCommandBuffer];
            [q waitForEvent:ev value:1];
            [q commit:&cb count:1];
        }
        sync_m4_queue(dev, q, doneEv, &doneSeq);
        double elapsedMs = now_ms() - t0;
        [alloc reset];
        printf("  [BENCH 3a] Queue waitForEvent(signaled)+commit (%d GPU cycles): %.2f ms total (%.2f ms/cycle)\n",
               kCycles, elapsedMs, elapsedMs / kCycles);

        // Bench 3b: 200 unsignaled GPU-to-GPU signalEvent -> waitForEvent -> commit cycles
        const int kChain = 200;
        id<MTLSharedEvent> chainEv = [dev newSharedEvent];
        double t1 = now_ms();
        for (int i = 0; i < kChain; i++) {
            if (i > 0) [q waitForEvent:chainEv value:(uint64_t)i];
            [cb beginCommandBufferWithAllocator:alloc];
            id<MTL4ComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:psoNoop];
            [ce setArgumentTable:tab];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            [cb endCommandBuffer];
            [q commit:&cb count:1];
            [q signalEvent:chainEv value:(uint64_t)(i + 1)];
        }
        sync_m4_queue(dev, q, doneEv, &doneSeq);
        double chainMs = now_ms() - t1;
        [alloc reset];
        printf("  [BENCH 3b] Queue GPU-to-GPU signal->wait->commit (%d cycles): %.2f ms total (%.2f ms/cycle)\n",
               kChain, chainMs, chainMs / kChain);
    }
}

#endif

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL benchOnly = (argc > 1 && strcmp(argv[1], "--bench") == 0);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("ERROR: MTLCreateSystemDefaultDevice returned nil\n"); return 1; }
        printf("Device: %s\n", dev.name.UTF8String);
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        if (@available(macOS 26.0, *)) {
            if (!benchOnly) run_functional_tests(dev);
            run_benchmarks(dev);
        } else {
            printf("Metal 4 requires macOS 26.0+\n");
            return 0;
        }
#else
        printf("Built with SDK < 26.0; skipping Metal 4 tests\n");
        return 0;
#endif
        if (!benchOnly) {
            printf("\n=== SUMMARY: %d PASS, %d FAIL, %d SKIP ===\n", g_pass, g_fail, g_skip);
        }
        return g_fail ? 1 : 0;
    }
}
