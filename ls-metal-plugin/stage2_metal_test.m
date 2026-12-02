/*
 * stage2_metal_test.m - Native macOS Metal.framework acceptance test for Stage 2.
 *
 * Tests BOTH Compute & Graphics on Lisuan 7G100 (or any GPU with `--any` for self-check):
 *   1. Metal Compute: vec_add  out[i] = (a[i] + b[i]) * 2.0f across 1024 floats (exact check)
 *   2. Metal Graphics: 256x256 BGRA8 offscreen red triangle on dark-blue background + readback check
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static NSString *const kShaderSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void vec_add(device const float *a [[buffer(0)]],\n"
"                    device const float *b [[buffer(1)]],\n"
"                    device float *out     [[buffer(2)]],\n"
"                    uint gid              [[thread_position_in_grid]]) {\n"
"    out[gid] = (a[gid] + b[gid]) * 2.0f;\n"
"}\n"
"struct VSOut { float4 pos [[position]]; };\n"
"vertex VSOut tri_vs(uint vid [[vertex_id]]) {\n"
"    float2 pts[3] = { float2(0.0, 0.5), float2(-0.5, -0.5), float2(0.5, -0.5) };\n"
"    VSOut o; o.pos = float4(pts[vid], 0.0, 1.0); return o;\n"
"}\n"
"vertex VSOut tri_vs_branch(uint vid [[vertex_id]]) {\n"
"    float2 p = (vid == 0) ? float2(0.0, 0.5) : ((vid == 1) ? float2(-0.5, -0.5) : float2(0.5, -0.5));\n"
"    VSOut o; o.pos = float4(p, 0.0, 1.0); return o;\n"
"}\n"
"fragment float4 tri_fs(VSOut in [[stage_in]]) {\n"
"    return float4(1.0, 0.0, 0.0, 1.0);\n"
"}\n";

static NSString *const kWsShaderSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct QuadUniforms {\n"
"    float4 rect;   /* x0, y0, x1, y1 in NDC [-1, 1] */\n"
"    float4 color;  /* RGBA */\n"
"};\n"
"struct QuadOut {\n"
"    float4 pos [[position]];\n"
"    float2 uv;\n"
"};\n"
"vertex QuadOut ws_quad_vs(uint vid [[vertex_id]],\n"
"                          constant QuadUniforms &u [[buffer(0)]]) {\n"
"    float2 corners[6] = {\n"
"        float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0),\n"
"        float2(1.0, 0.0), float2(1.0, 1.0), float2(0.0, 1.0)\n"
"    };\n"
"    float2 c = corners[vid];\n"
"    float2 p = mix(u.rect.xy, u.rect.zw, c);\n"
"    QuadOut o;\n"
"    o.pos = float4(p, 0.0, 1.0);\n"
"    o.uv  = float2(c.x, 1.0 - c.y);\n"
"    return o;\n"
"}\n"
"fragment float4 ws_tex_fs(QuadOut in [[stage_in]],\n"
"                          texture2d<float> tex [[texture(0)]],\n"
"                          sampler samp [[sampler(0)]],\n"
"                          constant QuadUniforms &u [[buffer(0)]]) {\n"
"    return tex.sample(samp, in.uv) * u.color;\n"
"}\n"
"fragment float4 ws_solid_fs(QuadOut in [[stage_in]],\n"
"                            constant QuadUniforms &u [[buffer(0)]]) {\n"
"    return u.color;\n"
"}\n"
"kernel void ws_blur_h(texture2d<float, access::read>  inTex  [[texture(0)]],\n"
"                      texture2d<float, access::write> outTex [[texture(1)]],\n"
"                      uint2 gid [[thread_position_in_grid]]) {\n"
"    uint w = outTex.get_width(), h = outTex.get_height();\n"
"    if (gid.x >= w || gid.y >= h) return;\n"
"    const float wt[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };\n"
"    float4 acc = float4(0.0);\n"
"    for (int k = -2; k <= 2; k++) {\n"
"        uint sx = (uint)clamp((int)gid.x + k, 0, (int)w - 1);\n"
"        acc += inTex.read(uint2(sx, gid.y)) * wt[k + 2];\n"
"    }\n"
"    outTex.write(acc, gid);\n"
"}\n"
"struct MeshVIn {\n"
"    float2 pos   [[attribute(0)]];\n"
"    float4 color [[attribute(1)]];\n"
"};\n"
"struct MeshVOut {\n"
"    float4 pos [[position]];\n"
"    float4 color;\n"
"};\n"
"vertex MeshVOut ws_mesh_vs(MeshVIn in [[stage_in]]) {\n"
"    MeshVOut o; o.pos = float4(in.pos, 0.0, 1.0); o.color = in.color; return o;\n"
"}\n"
"fragment float4 ws_mesh_fs(MeshVOut in [[stage_in]]) {\n"
"    return in.color;\n"
"}\n"
"kernel void bench_fma(device float4 *out [[buffer(0)]],\n"
"                      uint gid [[thread_position_in_grid]]) {\n"
"    float4 a = float4(0.51f, 0.52f, 0.53f, 0.54f) + float4((float)(gid & 15) * 1e-4f);\n"
"    float4 b = float4(0.21f, 0.22f, 0.23f, 0.24f);\n"
"    float4 c = float4(0.15f, 0.16f, 0.17f, 0.18f);\n"
"    float4 d = float4(0.11f, 0.12f, 0.13f, 0.14f);\n"
"    for (int i = 0; i < 1024; i++) {\n"
"        a = fma(a, b, c);\n"
"        c = fma(c, b, d);\n"
"        d = fma(d, b, a * 0.25f);\n"
"        b = fma(b, float4(0.25f), float4(0.15f));\n"
"    }\n"
"    out[gid] = a + c + d;\n"
"}\n"
"kernel void bench_bw(device const float4 *src [[buffer(0)]],\n"
"                     device float4 *dst       [[buffer(1)]],\n"
"                     uint gid [[thread_position_in_grid]]) {\n"
"    dst[gid] = src[gid] * 1.0001f + float4(0.5f);\n"
"}\n"
"struct GridVOut {\n"
"    float4 pos [[position]];\n"
"    float3 nrm;\n"
"    float2 uv;\n"
"};\n"
"vertex GridVOut bench_grid_vs(uint vid [[vertex_id]],\n"
"                              constant uint &gridN [[buffer(0)]],\n"
"                              constant float &phase [[buffer(1)]]) {\n"
"    uint quadId = vid / 6;\n"
"    uint corner = vid % 6;\n"
"    uint qx = quadId % gridN;\n"
"    uint qy = quadId / gridN;\n"
"    uint dx[6] = { 0, 1, 0, 1, 1, 0 };\n"
"    uint dy[6] = { 0, 0, 1, 0, 1, 1 };\n"
"    float u = (float)(qx + dx[corner]) / (float)gridN;\n"
"    float v = (float)(qy + dy[corner]) / (float)gridN;\n"
"    float x = u * 2.0f - 1.0f;\n"
"    float y = v * 2.0f - 1.0f;\n"
"    float z = 0.5f + 0.2f * sin(u * 12.0f + phase) * cos(v * 12.0f - phase);\n"
"    GridVOut o;\n"
"    o.pos = float4(x, y, z, 1.0f);\n"
"    o.nrm = normalize(float3(cos(u * 12.0f + phase), sin(v * 12.0f - phase), 2.5f));\n"
"    o.uv  = float2(u, v);\n"
"    return o;\n"
"}\n"
"fragment float4 bench_grid_fs(GridVOut in [[stage_in]]) {\n"
"    float3 N = normalize(in.nrm);\n"
"    float3 L = normalize(float3(0.4f, 0.6f, 0.7f));\n"
"    float3 V = float3(0.0f, 0.0f, 1.0f);\n"
"    float3 H = normalize(L + V);\n"
"    float diff = max(dot(N, L), 0.0f);\n"
"    float spec = pow(max(dot(N, H), 0.0f), 32.0f);\n"
"    float3 base = float3(in.uv.x, in.uv.y, 1.0f - in.uv.x);\n"
"    float3 col = base * (0.15f + 0.75f * diff) + float3(0.5f) * spec;\n"
"    return float4(col, 1.0f);\n"
"}\n";

static IOSurfaceRef createBGRA8Surface(uint32_t w, uint32_t h) {
    uint32_t bpr = (w * 4 + 63) & ~63u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth:           @(w),
        (id)kIOSurfaceHeight:          @(h),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow:     @(bpr),
        (id)kIOSurfaceAllocSize:       @((size_t)bpr * h),
        (id)kIOSurfacePixelFormat:     @((uint32_t)'BGRA'),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static int pxNear(const uint8_t *p, int b, int g, int r, int a, int tol) {
    return abs((int)p[0] - b) <= tol && abs((int)p[1] - g) <= tol &&
           abs((int)p[2] - r) <= tol && abs((int)p[3] - a) <= tol;
}

typedef struct {
    float rect[4];
    float color[4];
} QuadUniforms;

static int runWindowServerPreflight(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n=== WindowServer / CoreAnimation Metal 3 Preflight Suite ===\n");
    NSError *err = nil;
    id<MTLLibrary> wsLib = [dev newLibraryWithSource:kWsShaderSrc options:nil error:&err];
    if (!wsLib) {
        fprintf(stderr, "[WS-PREFLIGHT] newLibraryWithSource FAILED: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }

    id<MTLFunction> vsQuad  = [wsLib newFunctionWithName:@"ws_quad_vs"];
    id<MTLFunction> fsTex   = [wsLib newFunctionWithName:@"ws_tex_fs"];
    id<MTLFunction> fsSolid = [wsLib newFunctionWithName:@"ws_solid_fs"];
    id<MTLFunction> fnBlur  = [wsLib newFunctionWithName:@"ws_blur_h"];

    /* Pipeline 1: Opaque textured quad (BGRA8Unorm) */
    MTLRenderPipelineDescriptor *rpdTex = [[MTLRenderPipelineDescriptor alloc] init];
    rpdTex.vertexFunction = vsQuad;
    rpdTex.fragmentFunction = fsTex;
    rpdTex.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpsTex = [dev newRenderPipelineStateWithDescriptor:rpdTex error:&err];
    if (!rpsTex) { fprintf(stderr, "[WS-PREFLIGHT] rpsTex FAILED: %s\n", err.localizedDescription.UTF8String); return 1; }

    /* Pipeline 2: Alpha-blended solid overlay (BGRA8Unorm, SrcAlpha / OneMinusSrcAlpha) */
    MTLRenderPipelineDescriptor *rpdBlend = [[MTLRenderPipelineDescriptor alloc] init];
    rpdBlend.vertexFunction = vsQuad;
    rpdBlend.fragmentFunction = fsSolid;
    rpdBlend.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    rpdBlend.colorAttachments[0].blendingEnabled = YES;
    rpdBlend.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    rpdBlend.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpdBlend.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    rpdBlend.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    rpdBlend.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpdBlend.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    id<MTLRenderPipelineState> rpsBlend = [dev newRenderPipelineStateWithDescriptor:rpdBlend error:&err];
    if (!rpsBlend) { fprintf(stderr, "[WS-PREFLIGHT] rpsBlend FAILED: %s\n", err.localizedDescription.UTF8String); return 1; }

    /* Linear ClampToEdge sampler */
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> sampLinear = [dev newSamplerStateWithDescriptor:sd];
    if (!sampLinear) { fprintf(stderr, "[WS-PREFLIGHT] newSamplerState FAILED\n"); return 1; }

    int totalFail = 0;

    /* ---- WS-1 & WS-2: 2560x1440 IOSurface Compositing + Linear Sampler + Alpha Blend + Scissor ---- */
    const uint32_t SW = 256, SH = 256;
    const uint32_t DW = 2560, DH = 1440;
    IOSurfaceRef srcSurf = createBGRA8Surface(SW, SH);
    IOSurfaceRef dstSurf = createBGRA8Surface(DW, DH);
    if (!srcSurf || !dstSurf) { fprintf(stderr, "[WS-1] IOSurfaceCreate FAILED\n"); return 1; }

    /* Fill source IOSurface: left half green (B=0,G=200,R=0,A=255), right half blue (B=200,G=0,R=0,A=255) */
    IOSurfaceLock(srcSurf, 0, NULL);
    uint8_t *sBase = (uint8_t *)IOSurfaceGetBaseAddress(srcSurf);
    size_t sBpr = IOSurfaceGetBytesPerRow(srcSurf);
    for (uint32_t y = 0; y < SH; y++) {
        uint8_t *row = sBase + y * sBpr;
        for (uint32_t x = 0; x < SW; x++) {
            row[x*4+0] = (x < SW/2) ? 0   : 200; /* B */
            row[x*4+1] = (x < SW/2) ? 200 : 0;   /* G */
            row[x*4+2] = 0;                      /* R */
            row[x*4+3] = 255;                    /* A */
        }
    }
    IOSurfaceUnlock(srcSurf, 0, NULL);

    MTLTextureDescriptor *srcTD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:SW height:SH mipmapped:NO];
    srcTD.usage = MTLTextureUsageShaderRead;
    srcTD.storageMode = MTLStorageModeManaged;
    id<MTLTexture> srcTex = [dev newTextureWithDescriptor:srcTD iosurface:srcSurf plane:0];

    MTLTextureDescriptor *dstTD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:DW height:DH mipmapped:NO];
    dstTD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    dstTD.storageMode = MTLStorageModeManaged;
    id<MTLTexture> dstTex = [dev newTextureWithDescriptor:dstTD iosurface:dstSurf plane:0];
    if (!srcTex || !dstTex) {
        fprintf(stderr, "[WS-1] newTextureWithDescriptor:iosurface: FAILED (src=%p dst=%p)\n", srcTex, dstTex);
        return 1;
    }

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dstTex;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    /* Clear BGRA=(32, 64, 96, 255) -> RGBA=(96/255, 64/255, 32/255, 1.0) */
    rp.colorAttachments[0].clearColor = MTLClearColorMake(96.0/255.0, 64.0/255.0, 32.0/255.0, 1.0);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];

    /* Layer 1: Textured quad in NDC [-0.5, -0.5]..[0.5, 0.5] -> pixels [640..1920, 360..1080] */
    QuadUniforms u1 = { { -0.5f, -0.5f, 0.5f, 0.5f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
    [re setRenderPipelineState:rpsTex];
    [re setVertexBytes:&u1 length:sizeof(u1) atIndex:0];
    [re setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
    [re setFragmentTexture:srcTex atIndex:0];
    [re setFragmentSamplerState:sampLinear atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    /* Layer 2: Alpha=0.5 red overlay covering whole screen, clipped by Scissor [1000..1560, 500..900] */
    MTLScissorRect sc = { 1000, 500, 560, 400 };
    [re setScissorRect:sc];
    QuadUniforms u2 = { { -1.0f, -1.0f, 1.0f, 1.0f }, { 1.0f, 0.0f, 0.0f, 0.5f } };
    [re setRenderPipelineState:rpsBlend];
    [re setVertexBytes:&u2 length:sizeof(u2) atIndex:0];
    [re setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    IOSurfaceLock(dstSurf, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *dBase = (const uint8_t *)IOSurfaceGetBaseAddress(dstSurf);
    size_t dBpr = IOSurfaceGetBytesPerRow(dstSurf);
    /* Sample 4 key points:
     *  P0 (100, 100):   Background clear outside quad & scissor -> expect BGRA (32, 64, 96, 255)
     *  P1 (800, 720):   Layer 1 green half, outside scissor     -> expect BGRA (0, 200, 0, 255)
     *  P2 (1100, 720):  Layer 1 green + 0.5 red INSIDE scissor  -> expect BGRA (0, 100, 128, 255)
     *  P3 (1400, 720):  Layer 1 blue  + 0.5 red INSIDE scissor  -> expect BGRA (100, 0, 128, 255)
     */
    const uint8_t *p0 = dBase + 100 * dBpr + 100 * 4;
    const uint8_t *p1 = dBase + 720 * dBpr + 800 * 4;
    const uint8_t *p2 = dBase + 720 * dBpr + 1100 * 4;
    const uint8_t *p3 = dBase + 720 * dBpr + 1400 * 4;
    int ws12Ok = pxNear(p0, 32, 64, 96, 255, 2) &&
                 pxNear(p1, 0, 200, 0, 255, 2) &&
                 pxNear(p2, 0, 100, 128, 255, 3) &&
                 pxNear(p3, 100, 0, 128, 255, 3);
    printf("[WS-1/2] 2560x1440 IOSurface + LinearSampler + AlphaBlend + Scissor: %s\n", ws12Ok ? "PASS" : "FAIL");
    printf("         bg(100,100)=(%u,%u,%u,%u) [32,64,96,255]\n", p0[0], p0[1], p0[2], p0[3]);
    printf("         tex(800,720)=(%u,%u,%u,%u) [0,200,0,255]\n", p1[0], p1[1], p1[2], p1[3]);
    printf("         blendG(1100,720)=(%u,%u,%u,%u) [0,100,128,255]\n", p2[0], p2[1], p2[2], p2[3]);
    printf("         blendB(1400,720)=(%u,%u,%u,%u) [100,0,128,255]\n", p3[0], p3[1], p3[2], p3[3]);
    IOSurfaceUnlock(dstSurf, kIOSurfaceLockReadOnly, NULL);
    if (!ws12Ok) totalFail++;

    /* ---- WS-3: RGBA16Float HDR Intermediate -> BGRA8Unorm_sRGB Output ---- */
    MTLRenderPipelineDescriptor *rpdHdr = [[MTLRenderPipelineDescriptor alloc] init];
    rpdHdr.vertexFunction = vsQuad;
    rpdHdr.fragmentFunction = fsSolid;
    rpdHdr.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> rpsHdr = [dev newRenderPipelineStateWithDescriptor:rpdHdr error:&err];

    MTLRenderPipelineDescriptor *rpdSrgb = [[MTLRenderPipelineDescriptor alloc] init];
    rpdSrgb.vertexFunction = vsQuad;
    rpdSrgb.fragmentFunction = fsTex;
    rpdSrgb.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    id<MTLRenderPipelineState> rpsSrgb = [dev newRenderPipelineStateWithDescriptor:rpdSrgb error:&err];
    if (!rpsHdr || !rpsSrgb) {
        fprintf(stderr, "[WS-3] HDR/sRGB pipeline FAILED: %s\n", err.localizedDescription.UTF8String);
        totalFail++;
    } else {
        const uint32_t HW = 128, HH = 128;
        MTLTextureDescriptor *tdHdr = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:HW height:HH mipmapped:NO];
        tdHdr.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        tdHdr.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texHdr = [dev newTextureWithDescriptor:tdHdr];

        MTLTextureDescriptor *tdSrgb = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:HW height:HH mipmapped:NO];
        tdSrgb.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        tdSrgb.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texSrgb = [dev newTextureWithDescriptor:tdSrgb];
        id<MTLBuffer> rbSrgb = [dev newBufferWithLength:HW * HH * 4 options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb3 = [q commandBuffer];
        /* Pass 1: linear (R=0.5, G=0.25, B=0.75, A=1.0) into RGBA16Float */
        MTLRenderPassDescriptor *rpH = [MTLRenderPassDescriptor renderPassDescriptor];
        rpH.colorAttachments[0].texture = texHdr;
        rpH.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpH.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> reH = [cb3 renderCommandEncoderWithDescriptor:rpH];
        QuadUniforms uH = { { -1.0f, -1.0f, 1.0f, 1.0f }, { 0.5f, 0.25f, 0.75f, 1.0f } };
        [reH setRenderPipelineState:rpsHdr];
        [reH setVertexBytes:&uH length:sizeof(uH) atIndex:0];
        [reH setFragmentBytes:&uH length:sizeof(uH) atIndex:0];
        [reH drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [reH endEncoding];

        /* Pass 2: sample RGBA16Float -> BGRA8Unorm_sRGB (hardware linear->sRGB encoding) */
        MTLRenderPassDescriptor *rpS = [MTLRenderPassDescriptor renderPassDescriptor];
        rpS.colorAttachments[0].texture = texSrgb;
        rpS.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpS.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> reS = [cb3 renderCommandEncoderWithDescriptor:rpS];
        QuadUniforms uS = { { -1.0f, -1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
        [reS setRenderPipelineState:rpsSrgb];
        [reS setVertexBytes:&uS length:sizeof(uS) atIndex:0];
        [reS setFragmentBytes:&uS length:sizeof(uS) atIndex:0];
        [reS setFragmentTexture:texHdr atIndex:0];
        [reS setFragmentSamplerState:sampLinear atIndex:0];
        [reS drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [reS endEncoding];

        id<MTLBlitCommandEncoder> be3 = [cb3 blitCommandEncoder];
        [be3 copyFromTexture:texSrgb sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                  sourceSize:MTLSizeMake(HW,HH,1) toBuffer:rbSrgb destinationOffset:0
          destinationBytesPerRow:HW * 4 destinationBytesPerImage:HW * HH * 4];
        [be3 endEncoding];
        [cb3 commit];
        [cb3 waitUntilCompleted];

        /* Exact sRGB encode: 0.75->225 (B), 0.25->137 (G), 0.50->188 (R), A=255 */
        const uint8_t *ps = (const uint8_t *)rbSrgb.contents + (64 * HW + 64) * 4;
        int ws3Ok = pxNear(ps, 225, 137, 188, 255, 3);
        printf("[WS-3] RGBA16Float -> BGRA8Unorm_sRGB: %s (got BGRA=%u,%u,%u,%u expect ~225,137,188,255)\n",
               ws3Ok ? "PASS" : "FAIL", ps[0], ps[1], ps[2], ps[3]);
        if (!ws3Ok) totalFail++;
    }

    /* ---- WS-4: Compute Blur (texture2d read/write) -> Render Pass Interop ---- */
    id<MTLComputePipelineState> cpsBlur = [dev newComputePipelineStateWithFunction:fnBlur error:&err];
    if (!cpsBlur) {
        fprintf(stderr, "[WS-4] cpsBlur FAILED: %s\n", err.localizedDescription.UTF8String);
        totalFail++;
    } else {
        MTLTextureDescriptor *tdBlur = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:SW height:SH mipmapped:NO];
        tdBlur.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        tdBlur.storageMode = MTLStorageModePrivate;
        id<MTLTexture> blurTex = [dev newTextureWithDescriptor:tdBlur];
        id<MTLBuffer> rbBlur = [dev newBufferWithLength:SW * SH * 4 options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb4 = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce4 = [cb4 computeCommandEncoder];
        [ce4 setComputePipelineState:cpsBlur];
        [ce4 setTexture:srcTex atIndex:0];
        [ce4 setTexture:blurTex atIndex:1];
        [ce4 dispatchThreads:MTLSizeMake(SW, SH, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce4 endEncoding];

        id<MTLBlitCommandEncoder> be4 = [cb4 blitCommandEncoder];
        [be4 copyFromTexture:blurTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                  sourceSize:MTLSizeMake(SW,SH,1) toBuffer:rbBlur destinationOffset:0
          destinationBytesPerRow:SW * 4 destinationBytesPerImage:SW * SH * 4];
        [be4 endEncoding];
        [cb4 commit];
        [cb4 waitUntilCompleted];

        /* At x=127 (green/blue step edge): 0.0625+0.25+0.375=0.6875 green (138), 0.3125 blue (63) */
        const uint8_t *pb = (const uint8_t *)rbBlur.contents + (128 * SW + 127) * 4;
        int ws4Ok = pxNear(pb, 63, 138, 0, 255, 4);
        printf("[WS-4] Compute Blur (texture2d read/write): %s (edge BGRA=%u,%u,%u,%u expect ~63,138,0,255)\n",
               ws4Ok ? "PASS" : "FAIL", pb[0], pb[1], pb[2], pb[3]);
        if (!ws4Ok) totalFail++;
    }

    /* ---- WS-5: 60-Frame Sustained 2560x1440 Double-Buffered IOSurface Compositing ---- */
    IOSurfaceRef dstSurf2 = createBGRA8Surface(DW, DH);
    id<MTLTexture> dstTex2 = [dev newTextureWithDescriptor:dstTD iosurface:dstSurf2 plane:0];
    id<MTLTexture> ringTex[2] = { dstTex, dstTex2 };
    IOSurfaceRef ringSurf[2] = { dstSurf, dstSurf2 };
    const uint32_t kWsFrames = 60;
    double t0 = CFAbsoluteTimeGetCurrent();
    for (uint32_t f = 0; f < kWsFrames; f++) {
        id<MTLCommandBuffer> fcb = [q commandBuffer];
        MTLRenderPassDescriptor *frp = [MTLRenderPassDescriptor renderPassDescriptor];
        frp.colorAttachments[0].texture = ringTex[f & 1];
        frp.colorAttachments[0].loadAction = MTLLoadActionClear;
        frp.colorAttachments[0].storeAction = MTLStoreActionStore;
        frp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
        id<MTLRenderCommandEncoder> fre = [fcb renderCommandEncoderWithDescriptor:frp];
        float dx = ((float)(f % 20) - 10.0f) * 0.02f;
        QuadUniforms fu1 = { { -0.5f + dx, -0.5f, 0.5f + dx, 0.5f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
        [fre setRenderPipelineState:rpsTex];
        [fre setVertexBytes:&fu1 length:sizeof(fu1) atIndex:0];
        [fre setFragmentBytes:&fu1 length:sizeof(fu1) atIndex:0];
        [fre setFragmentTexture:srcTex atIndex:0];
        [fre setFragmentSamplerState:sampLinear atIndex:0];
        [fre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [fre endEncoding];
        [fcb commit];
        [fcb waitUntilCompleted];
    }
    double dt = CFAbsoluteTimeGetCurrent() - t0;
    IOSurfaceLock(ringSurf[(kWsFrames - 1) & 1], kIOSurfaceLockReadOnly, NULL);
    const uint8_t *lastBase = (const uint8_t *)IOSurfaceGetBaseAddress(ringSurf[(kWsFrames - 1) & 1]);
    size_t lastBpr = IOSurfaceGetBytesPerRow(ringSurf[(kWsFrames - 1) & 1]);
    /* Frame 59: dx = (19-10)*0.02 = +0.18, center x=1280 is in left green half of shifted quad */
    const uint8_t *lp = lastBase + 720 * lastBpr + 1280 * 4;
    int ws5Ok = pxNear(lp, 0, 200, 0, 255, 2);
    IOSurfaceUnlock(ringSurf[(kWsFrames - 1) & 1], kIOSurfaceLockReadOnly, NULL);
    printf("[WS-5] 60-Frame 2560x1440 Double-Buffered IOSurface Composite: %s (%.3fs, %.1f FPS, center=%u,%u,%u,%u)\n",
           ws5Ok ? "PASS" : "FAIL", dt, (double)kWsFrames / dt, lp[0], lp[1], lp[2], lp[3]);
    if (!ws5Ok) totalFail++;

    /* ---- WS-6: Depth32Float_Stencil8 Clipping Mask ---- */
    {
        const uint32_t MW = 128, MH = 128;
        MTLRenderPipelineDescriptor *rpdSt = [[MTLRenderPipelineDescriptor alloc] init];
        rpdSt.vertexFunction = vsQuad;
        rpdSt.fragmentFunction = fsSolid;
        rpdSt.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpdSt.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpdSt.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> rpsSt = [dev newRenderPipelineStateWithDescriptor:rpdSt error:&err];

        MTLDepthStencilDescriptor *dsWrite = [[MTLDepthStencilDescriptor alloc] init];
        dsWrite.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsWrite.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsWrite.backFaceStencil = dsWrite.frontFaceStencil;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsWrite];

        MTLDepthStencilDescriptor *dsTest = [[MTLDepthStencilDescriptor alloc] init];
        dsTest.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsTest.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        dsTest.backFaceStencil = dsTest.frontFaceStencil;
        id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:dsTest];

        MTLTextureDescriptor *tdC = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:MW height:MH mipmapped:NO];
        tdC.usage = MTLTextureUsageRenderTarget; tdC.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texC = [dev newTextureWithDescriptor:tdC];

        MTLTextureDescriptor *tdDS = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:MW height:MH mipmapped:NO];
        tdDS.usage = MTLTextureUsageRenderTarget; tdDS.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texDS = [dev newTextureWithDescriptor:tdDS];
        id<MTLBuffer> rbSt = [dev newBufferWithLength:MW * MH * 4 options:MTLResourceStorageModeShared];

        if (!rpsSt || !dssWrite || !dssTest || !texDS) {
            fprintf(stderr, "[WS-6] Stencil setup FAILED: %s\n", err.localizedDescription.UTF8String);
            totalFail++;
        } else {
            id<MTLCommandBuffer> cb6 = [q commandBuffer];
            MTLRenderPassDescriptor *rp6 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp6.colorAttachments[0].texture = texC;
            rp6.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp6.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp6.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
            rp6.depthAttachment.texture = texDS;
            rp6.depthAttachment.loadAction = MTLLoadActionClear;
            rp6.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp6.depthAttachment.clearDepth = 1.0;
            rp6.stencilAttachment.texture = texDS;
            rp6.stencilAttachment.loadAction = MTLLoadActionClear;
            rp6.stencilAttachment.storeAction = MTLStoreActionDontCare;
            rp6.stencilAttachment.clearStencil = 0;

            id<MTLRenderCommandEncoder> re6 = [cb6 renderCommandEncoderWithDescriptor:rp6];
            [re6 setRenderPipelineState:rpsSt];
            /* Write stencil=1 on center quad [-0.5..0.5], draw dark blue */
            [re6 setDepthStencilState:dssWrite];
            [re6 setStencilReferenceValue:1];
            QuadUniforms uMask = { { -0.5f, -0.5f, 0.5f, 0.5f }, { 0.0f, 0.0f, 0.5f, 1.0f } };
            [re6 setVertexBytes:&uMask length:sizeof(uMask) atIndex:0];
            [re6 setFragmentBytes:&uMask length:sizeof(uMask) atIndex:0];
            [re6 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

            /* Fullscreen yellow quad ONLY where stencil == 1 */
            [re6 setDepthStencilState:dssTest];
            [re6 setStencilReferenceValue:1];
            QuadUniforms uFill = { { -1.0f, -1.0f, 1.0f, 1.0f }, { 1.0f, 1.0f, 0.0f, 1.0f } };
            [re6 setVertexBytes:&uFill length:sizeof(uFill) atIndex:0];
            [re6 setFragmentBytes:&uFill length:sizeof(uFill) atIndex:0];
            [re6 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re6 endEncoding];

            id<MTLBlitCommandEncoder> be6 = [cb6 blitCommandEncoder];
            [be6 copyFromTexture:texC sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(MW,MH,1) toBuffer:rbSt destinationOffset:0
              destinationBytesPerRow:MW * 4 destinationBytesPerImage:MW * MH * 4];
            [be6 endEncoding];
            [cb6 commit];
            [cb6 waitUntilCompleted];

            const uint8_t *pOut = (const uint8_t *)rbSt.contents + (8 * MW + 8) * 4;
            const uint8_t *pIn  = (const uint8_t *)rbSt.contents + (64 * MW + 64) * 4;
            int ws6Ok = pxNear(pOut, 0, 0, 0, 255, 2) && pxNear(pIn, 0, 255, 255, 255, 2);
            printf("[WS-6] Depth32Float_Stencil8 Clipping Mask: %s (out=%u,%u,%u,%u [0,0,0,255] in=%u,%u,%u,%u [0,255,255,255])\n",
                   ws6Ok ? "PASS" : "FAIL", pOut[0], pOut[1], pOut[2], pOut[3], pIn[0], pIn[1], pIn[2], pIn[3]);
            if (!ws6Ok) totalFail++;
        }
    }

    /* ---- WS-7: MTLVertexDescriptor + Indexed Draw (UInt16) ---- */
    {
        const uint32_t VW = 128, VH = 128;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4;
        vd.attributes[1].offset = 8;
        vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

        MTLRenderPipelineDescriptor *rpdM = [[MTLRenderPipelineDescriptor alloc] init];
        rpdM.vertexFunction = [wsLib newFunctionWithName:@"ws_mesh_vs"];
        rpdM.fragmentFunction = [wsLib newFunctionWithName:@"ws_mesh_fs"];
        rpdM.vertexDescriptor = vd;
        rpdM.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rpsM = [dev newRenderPipelineStateWithDescriptor:rpdM error:&err];
        if (!rpsM) {
            fprintf(stderr, "[WS-7] VertexDescriptor pipeline FAILED: %s\n", err.localizedDescription.UTF8String);
            totalFail++;
        } else {
            typedef struct { float x, y; float r, g, b, a; } MeshVtx;
            MeshVtx verts[4] = {
                { -0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
                {  0.5f, -0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
                {  0.5f,  0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
                { -0.5f,  0.5f, 0.0f, 1.0f, 1.0f, 1.0f },
            };
            uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };
            id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];

            MTLTextureDescriptor *tdM = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:VW height:VH mipmapped:NO];
            tdM.usage = MTLTextureUsageRenderTarget; tdM.storageMode = MTLStorageModePrivate;
            id<MTLTexture> texM = [dev newTextureWithDescriptor:tdM];
            id<MTLBuffer> rbM = [dev newBufferWithLength:VW * VH * 4 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb7 = [q commandBuffer];
            MTLRenderPassDescriptor *rp7 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp7.colorAttachments[0].texture = texM;
            rp7.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp7.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp7.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> re7 = [cb7 renderCommandEncoderWithDescriptor:rp7];
            [re7 setRenderPipelineState:rpsM];
            [re7 setVertexBuffer:vb offset:0 atIndex:0];
            [re7 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
            [re7 endEncoding];

            id<MTLBlitCommandEncoder> be7 = [cb7 blitCommandEncoder];
            [be7 copyFromTexture:texM sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(VW,VH,1) toBuffer:rbM destinationOffset:0
              destinationBytesPerRow:VW * 4 destinationBytesPerImage:VW * VH * 4];
            [be7 endEncoding];
            [cb7 commit];
            [cb7 waitUntilCompleted];

            const uint8_t *pm = (const uint8_t *)rbM.contents + (64 * VW + 64) * 4;
            int ws7Ok = pxNear(pm, 255, 255, 0, 255, 2);
            printf("[WS-7] MTLVertexDescriptor + Indexed Draw (UInt16): %s (center=%u,%u,%u,%u [255,255,0,255])\n",
                   ws7Ok ? "PASS" : "FAIL", pm[0], pm[1], pm[2], pm[3]);
            if (!ws7Ok) totalFail++;
        }
    }

    /* ---- WS-8: 10-Bit Wide Color (MTLPixelFormatBGR10A2Unorm) ---- */
    {
        const uint32_t W10 = 128, H10 = 128;
        MTLRenderPipelineDescriptor *rpd10 = [[MTLRenderPipelineDescriptor alloc] init];
        rpd10.vertexFunction = vsQuad;
        rpd10.fragmentFunction = fsSolid;
        rpd10.colorAttachments[0].pixelFormat = MTLPixelFormatBGR10A2Unorm;
        id<MTLRenderPipelineState> rps10 = [dev newRenderPipelineStateWithDescriptor:rpd10 error:&err];
        if (!rps10) {
            fprintf(stderr, "[WS-8] BGR10A2Unorm pipeline FAILED: %s\n", err.localizedDescription.UTF8String);
            totalFail++;
        } else {
            MTLTextureDescriptor *td10 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm width:W10 height:H10 mipmapped:NO];
            td10.usage = MTLTextureUsageRenderTarget; td10.storageMode = MTLStorageModePrivate;
            id<MTLTexture> tex10 = [dev newTextureWithDescriptor:td10];
            id<MTLBuffer> rb10 = [dev newBufferWithLength:W10 * H10 * 4 options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb8 = [q commandBuffer];
            MTLRenderPassDescriptor *rp8 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp8.colorAttachments[0].texture = tex10;
            rp8.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp8.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re8 = [cb8 renderCommandEncoderWithDescriptor:rp8];
            QuadUniforms u10 = { { -1.0f, -1.0f, 1.0f, 1.0f }, { 0.5f, 0.25f, 1.0f, 1.0f } };
            [re8 setRenderPipelineState:rps10];
            [re8 setVertexBytes:&u10 length:sizeof(u10) atIndex:0];
            [re8 setFragmentBytes:&u10 length:sizeof(u10) atIndex:0];
            [re8 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re8 endEncoding];

            id<MTLBlitCommandEncoder> be8 = [cb8 blitCommandEncoder];
            [be8 copyFromTexture:tex10 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(W10,H10,1) toBuffer:rb10 destinationOffset:0
              destinationBytesPerRow:W10 * 4 destinationBytesPerImage:W10 * H10 * 4];
            [be8 endEncoding];
            [cb8 commit];
            [cb8 waitUntilCompleted];

            uint32_t word = ((const uint32_t *)rb10.contents)[64 * W10 + 64];
            /* BGR10A2Unorm: B[9:0], G[19:10], R[29:20], A[31:30] */
            int b10 = (word >> 0) & 0x3FF;
            int g10 = (word >> 10) & 0x3FF;
            int r10 = (word >> 20) & 0x3FF;
            int a2  = (word >> 30) & 0x3;
            int ws8Ok = abs(b10 - 1023) <= 4 && abs(g10 - 256) <= 4 && abs(r10 - 512) <= 4 && a2 == 3;
            printf("[WS-8] 10-Bit Wide Color (BGR10A2Unorm): %s (B=%d G=%d R=%d A=%d expect ~1023,256,512,3)\n",
                   ws8Ok ? "PASS" : "FAIL", b10, g10, r10, a2);
            if (!ws8Ok) totalFail++;
        }
    }

    /* ---- WS-9: Pipelined Async Submission (3 CommandBuffers in Flight) ---- */
    {
        id<MTLCommandBuffer> cbs[3];
        for (int k = 0; k < 3; k++) {
            cbs[k] = [q commandBuffer];
            MTLRenderPassDescriptor *rpk = [MTLRenderPassDescriptor renderPassDescriptor];
            rpk.colorAttachments[0].texture = ringTex[k & 1];
            rpk.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpk.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpk.colorAttachments[0].clearColor = MTLClearColorMake(0.2 * (k + 1), 0.1, 0.3, 1.0);
            id<MTLRenderCommandEncoder> rek = [cbs[k] renderCommandEncoderWithDescriptor:rpk];
            QuadUniforms uk = { { -0.5f, -0.5f, 0.5f, 0.5f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
            [rek setRenderPipelineState:rpsTex];
            [rek setVertexBytes:&uk length:sizeof(uk) atIndex:0];
            [rek setFragmentBytes:&uk length:sizeof(uk) atIndex:0];
            [rek setFragmentTexture:srcTex atIndex:0];
            [rek setFragmentSamplerState:sampLinear atIndex:0];
            [rek drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [rek endEncoding];
            [cbs[k] commit]; /* commit without waiting! */
        }
        [cbs[2] waitUntilCompleted];
        IOSurfaceLock(ringSurf[0], kIOSurfaceLockReadOnly, NULL);
        const uint8_t *p9 = (const uint8_t *)IOSurfaceGetBaseAddress(ringSurf[0]) + 100 * IOSurfaceGetBytesPerRow(ringSurf[0]) + 100 * 4;
        /* Frame k=2 (ringSurf[0]) cleared to R=0.6 (153), G=0.1 (26), B=0.3 (77) */
        int ws9Ok = pxNear(p9, 77, 26, 153, 255, 3);
        IOSurfaceUnlock(ringSurf[0], kIOSurfaceLockReadOnly, NULL);
        printf("[WS-9] Pipelined Async 3-CB In-Flight: %s (bg=%u,%u,%u,%u [77,26,153,255])\n",
               ws9Ok ? "PASS" : "FAIL", p9[0], p9[1], p9[2], p9[3]);
        if (!ws9Ok) totalFail++;
    }

    CFRelease(srcSurf);
    CFRelease(dstSurf);
    CFRelease(dstSurf2);
    printf("=== WS PREFLIGHT RESULT: %s (failures=%d) ===\n", totalFail == 0 ? "ALL PASS" : "FAIL", totalFail);
    return totalFail == 0 ? 0 : 1;
}

static int runMetal3Benchmark(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    printf("\n=== Metal 3 Capabilities & Performance Benchmark (%s) ===\n", dev.name.UTF8String);
    printf("  recommendedMaxWorkingSetSize : %.1f MiB\n", (double)dev.recommendedMaxWorkingSetSize / (1024.0 * 1024.0));
    printf("  maxBufferLength              : %.1f MiB\n", (double)dev.maxBufferLength / (1024.0 * 1024.0));
    printf("  maxThreadsPerThreadgroup     : %lux%lux%lu\n",
           (unsigned long)dev.maxThreadsPerThreadgroup.width,
           (unsigned long)dev.maxThreadsPerThreadgroup.height,
           (unsigned long)dev.maxThreadsPerThreadgroup.depth);
    printf("  hasUnifiedMemory=%d  argumentBuffersTier=%ld  32bitFloatFilter=%d  BC=%d  raytracing=%d\n",
           dev.hasUnifiedMemory, (long)dev.argumentBuffersSupport,
           dev.supports32BitFloatFiltering, dev.supportsBCTextureCompression, dev.supportsRaytracing);
    printf("  GPUFamily: Common1=%d Common2=%d Common3=%d Mac2=%d Metal3=%d\n",
           [dev supportsFamily:MTLGPUFamilyCommon1], [dev supportsFamily:MTLGPUFamilyCommon2],
           [dev supportsFamily:MTLGPUFamilyCommon3], [dev supportsFamily:MTLGPUFamilyMac2],
           [dev supportsFamily:MTLGPUFamilyMetal3]);

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kWsShaderSrc options:nil error:&err];
    if (!lib) { fprintf(stderr, "[BENCH] library compile failed: %s\n", err.localizedDescription.UTF8String); return 1; }

    /* Bench 1: FP32 ALU Throughput (FMA) */
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"bench_fma"] error:&err];
        if (!cps) { fprintf(stderr, "[BENCH-1] cps failed: %s\n", err.localizedDescription.UTF8String); return 1; }
        const uint32_t kThreads = 262144;
        const uint32_t kIters = 100;
        /* 1024 loop iters * 4 fma(float4) * 4 lanes * 2 FLOPs = 32768 FLOPs/thread */
        const double kFlopsPerDispatch = (double)kThreads * 32768.0;
        id<MTLBuffer> outBuf = [dev newBufferWithLength:kThreads * 16 options:MTLResourceStorageModeShared];

        /* Warmup */
        id<MTLCommandBuffer> wcb = [q commandBuffer];
        id<MTLComputeCommandEncoder> wce = [wcb computeCommandEncoder];
        [wce setComputePipelineState:cps];
        [wce setBuffer:outBuf offset:0 atIndex:0];
        [wce dispatchThreads:MTLSizeMake(kThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [wce endEncoding];
        [wcb commit]; [wcb waitUntilCompleted];

        double t0 = CFAbsoluteTimeGetCurrent();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:outBuf offset:0 atIndex:0];
        for (uint32_t i = 0; i < kIters; i++) {
            [ce dispatchThreads:MTLSizeMake(kThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        double dt = CFAbsoluteTimeGetCurrent() - t0;
        double gflops = (kFlopsPerDispatch * kIters) / (dt * 1e9);
        const float *p = (const float *)outBuf.contents;
        printf("[BENCH-1] FP32 Compute FMA (%u dispatches x 256K threads): %.3fs -> %.1f GFLOPS (%.2f TFLOPS) [chk=%.3f]\n",
               kIters, dt, gflops, gflops / 1000.0, p[0]);
    }

    /* Bench 2: VRAM Private Memory Bandwidth (32 MiB R + 32 MiB W = 64 MiB/dispatch) */
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"bench_bw"] error:&err];
        if (!cps) { fprintf(stderr, "[BENCH-2] cps failed: %s\n", err.localizedDescription.UTF8String); return 1; }
        const uint32_t kElems = 2 * 1024 * 1024; /* 2M float4 = 32 MiB */
        const uint32_t kIters = 100;
        id<MTLBuffer> bSrc = [dev newBufferWithLength:(size_t)kElems * 16 options:MTLResourceStorageModePrivate];
        id<MTLBuffer> bDst = [dev newBufferWithLength:(size_t)kElems * 16 options:MTLResourceStorageModePrivate];

        /* Warmup */
        id<MTLCommandBuffer> wcb = [q commandBuffer];
        id<MTLComputeCommandEncoder> wce = [wcb computeCommandEncoder];
        [wce setComputePipelineState:cps];
        [wce setBuffer:bSrc offset:0 atIndex:0];
        [wce setBuffer:bDst offset:0 atIndex:1];
        [wce dispatchThreads:MTLSizeMake(kElems, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [wce endEncoding];
        [wcb commit]; [wcb waitUntilCompleted];

        double t0 = CFAbsoluteTimeGetCurrent();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (uint32_t i = 0; i < kIters; i++) {
            [ce setBuffer:(i & 1) ? bDst : bSrc offset:0 atIndex:0];
            [ce setBuffer:(i & 1) ? bSrc : bDst offset:0 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(kElems, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        }
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        double dt = CFAbsoluteTimeGetCurrent() - t0;
        double gb = ((double)kElems * 32.0 * kIters) / 1e9;
        printf("[BENCH-2] Private VRAM Bandwidth (32 MiB ping-pong x %u): %.3fs -> %.1f GB/s\n",
               kIters, dt, gb / dt);
    }

    /* Bench 3: 3D Graphics Geometry + Depth + Lighting (1920x1080, 32,768 triangles/frame, 30 frames) */
    {
        const uint32_t W = 1920, H = 1080, gridN = 128, kFrames = 120;
        const uint32_t kVerts = gridN * gridN * 6; /* 32,768 triangles */
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction = [lib newFunctionWithName:@"bench_grid_vs"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"bench_grid_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rps) { fprintf(stderr, "[BENCH-3] rps failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        MTLDepthStencilDescriptor *dsd = [[MTLDepthStencilDescriptor alloc] init];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *tdC = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        tdC.usage = MTLTextureUsageRenderTarget; tdC.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texC = [dev newTextureWithDescriptor:tdC];

        MTLTextureDescriptor *tdD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        tdD.usage = MTLTextureUsageRenderTarget; tdD.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texD = [dev newTextureWithDescriptor:tdD];

        /* Warmup */
        id<MTLCommandBuffer> wcb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = texC;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = texD;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> wre = [wcb renderCommandEncoderWithDescriptor:rp];
        float ph0 = 0.0f;
        [wre setRenderPipelineState:rps]; [wre setDepthStencilState:dss];
        [wre setVertexBytes:&gridN length:sizeof(gridN) atIndex:0];
        [wre setVertexBytes:&ph0 length:sizeof(ph0) atIndex:1];
        [wre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:kVerts];
        [wre endEncoding];
        [wcb commit]; [wcb waitUntilCompleted];

        double t0 = CFAbsoluteTimeGetCurrent();
        for (uint32_t f = 0; f < kFrames; f++) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            float ph = (float)f * 0.1f;
            [re setRenderPipelineState:rps]; [re setDepthStencilState:dss];
            [re setVertexBytes:&gridN length:sizeof(gridN) atIndex:0];
            [re setVertexBytes:&ph length:sizeof(ph) atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:kVerts];
            [re endEncoding];
            [cb commit];
            if (f == kFrames - 1) [cb waitUntilCompleted];
        }
        double dt = CFAbsoluteTimeGetCurrent() - t0;
        /* Verify rendered pixel is non-black */
        id<MTLBuffer> rbChk = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cbc = [q commandBuffer];
        id<MTLBlitCommandEncoder> bec = [cbc blitCommandEncoder];
        [bec copyFromTexture:texC sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(W/2, H/2, 0)
                  sourceSize:MTLSizeMake(1, 1, 1) toBuffer:rbChk destinationOffset:0
          destinationBytesPerRow:256 destinationBytesPerImage:256];
        [bec endEncoding];
        [cbc commit]; [cbc waitUntilCompleted];
        const uint8_t *cp = (const uint8_t *)rbChk.contents;
        double fps = (double)kFrames / dt;
        double mtri = (fps * (double)(gridN * gridN * 2)) / 1e6;
        double gpix = (fps * (double)W * H) / 1e9;
        printf("[BENCH-3] 3D 1080p Mesh (32K tris + Depth + Phong x %u frames): %.3fs -> %.1f FPS (%.1f Mtri/s, %.2f Gpix/s) [px=%u,%u,%u,%u]\n",
               kFrames, dt, fps, mtri, gpix, cp[0], cp[1], cp[2], cp[3]);
    }

    printf("=== METAL 3 BENCHMARK DONE ===\n");
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    @autoreleasepool {
        BOOL allowAny = NO, forceAmd = NO, noArrayVS = NO, noBlit = NO, computeOnly = NO, gfxOnly = NO, stress = NO, wsPreflight = NO, bench = NO;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--any")) allowAny = YES;
            else if (!strcmp(argv[i], "--amd")) forceAmd = YES;
            else if (!strcmp(argv[i], "--no-array-vs")) noArrayVS = YES;
            else if (!strcmp(argv[i], "--no-blit")) noBlit = YES;
            else if (!strcmp(argv[i], "--compute-only")) computeOnly = YES;
            else if (!strcmp(argv[i], "--gfx-only")) gfxOnly = YES;
            else if (!strcmp(argv[i], "--stress")) stress = YES;
            else if (!strcmp(argv[i], "--ws-preflight")) wsPreflight = YES;
            else if (!strcmp(argv[i], "--bench")) bench = YES;
        }
        NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
        printf("[stage2-mtl] MTLCopyAllDevices() found %lu device(s):\n", (unsigned long)devs.count);
        id<MTLDevice> dev = nil;
        for (id<MTLDevice> d in devs) {
            printf("  - %s (registryID=0x%llx, headless=%d, lowPower=%d)\n",
                   d.name.UTF8String, (unsigned long long)d.registryID, d.isHeadless, d.isLowPower);
            if (forceAmd) {
                if ([d.name.uppercaseString containsString:@"AMD"] || [d.name.uppercaseString containsString:@"RADEON"])
                    dev = d;
            } else {
                if ([d.name.uppercaseString containsString:@"LISUAN"] || [d.name.uppercaseString containsString:@"7G100"])
                    dev = d;
            }
        }
        if (!dev && allowAny && devs.count > 0) dev = devs[0];
        if (!dev) {
            fprintf(stderr, "[stage2-mtl] Lisuan Metal device not found (pass --any to self-test on default GPU)\n");
            return 1;
        }
        printf("[stage2-mtl] Selected device: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
        if (!lib) { fprintf(stderr, "newLibraryWithSource failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "newCommandQueue failed\n"); return 1; }

        if (wsPreflight) {
            return runWindowServerPreflight(dev, q);
        }
        if (bench) {
            return runMetal3Benchmark(dev, q);
        }

        /* ---- Test 1: Metal Compute (vec_add) ---- */
        uint32_t badComp = 0;
        if (!gfxOnly) {
        const uint32_t N = 1024;
        id<MTLFunction> fnComp = [lib newFunctionWithName:@"vec_add"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fnComp error:&err];
        if (!cps) { fprintf(stderr, "newComputePipelineState failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        id<MTLBuffer> ba = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        float *pa = (float *)ba.contents, *pb = (float *)bb.contents, *po = (float *)bo.contents;
        for (uint32_t i = 0; i < N; i++) { pa[i] = (float)i * 0.5f; pb[i] = 1.5f; po[i] = -1.0f; }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:ba offset:0 atIndex:0];
        [ce setBuffer:bb offset:0 atIndex:1];
        [ce setBuffer:bo offset:0 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        for (uint32_t i = 0; i < N; i++) {
            float exp = (pa[i] + pb[i]) * 2.0f;
            if (fabsf(po[i] - exp) > 1e-4f) badComp++;
        }
        printf("[stage2-mtl] Test 1 Compute vec_add (%u floats): %s (mismatches=%u, out[0]=%.2f out[10]=%.2f)\n",
               N, badComp == 0 ? "PASS" : "FAIL", badComp, po[0], po[10]);
        if (computeOnly) return (badComp == 0) ? 0 : 1;
        }

        /* ---- Test 2: Metal Graphics (256x256 BGRA8 Red Triangle) ---- */
        const uint32_t W = 256, H = 256;
        MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
        rpd.vertexFunction   = [lib newFunctionWithName:(noArrayVS ? @"tri_vs_branch" : @"tri_vs")];
        rpd.fragmentFunction = [lib newFunctionWithName:@"tri_fs"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!rps) { fprintf(stderr, "newRenderPipelineState failed: %s\n", err.localizedDescription.UTF8String); return 1; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> rb = [dev newBufferWithLength:(size_t)W * H * 4 options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> gcb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(16.0/255.0, 32.0/255.0, 64.0/255.0, 1.0);
        id<MTLRenderCommandEncoder> re = [gcb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rps];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        if (!noBlit) {
            id<MTLBlitCommandEncoder> be = [gcb blitCommandEncoder];
            [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                     sourceSize:MTLSizeMake(W,H,1) toBuffer:rb destinationOffset:0
             destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
            [be endEncoding];
        }
        [gcb commit];
        [gcb waitUntilCompleted];
        if (noBlit) {
            printf("[stage2-mtl] Test 2 Graphics (--no-blit): submitted & completed!\n");
            return (badComp == 0) ? 0 : 1;
        }

        const uint8_t *px = (const uint8_t *)rb.contents;
        const uint8_t *c0 = px + (4 * W + 4) * 4;     /* corner BGRA */
        const uint8_t *cc = px + (128 * W + 128) * 4; /* center BGRA */
        int gfxOk = (c0[0] == 64 && c0[1] == 32 && c0[2] == 16 && c0[3] == 255) &&
                    (cc[0] == 0  && cc[1] == 0  && cc[2] == 255 && cc[3] == 255);
        printf("[stage2-mtl] Test 2 Graphics 256x256 Triangle: %s\n", gfxOk ? "PASS" : "FAIL");
        printf("             corner(4,4)    BGRA=(%u,%u,%u,%u) [expect 64,32,16,255]\n", c0[0], c0[1], c0[2], c0[3]);
        printf("             center(128,128) BGRA=(%u,%u,%u,%u) [expect 0,0,255,255]\n", cc[0], cc[1], cc[2], cc[3]);

        if (stress) {
            /* Stress A: 100 consecutive frames (~83 KB Ring0 > 64 KB => forces real Ring0 wraparound!) */
            const uint32_t kFrames = 100;
            uint32_t sBad = 0;
            double t0 = CFAbsoluteTimeGetCurrent();
            for (uint32_t f = 0; f < kFrames; f++) {
                id<MTLCommandBuffer> scb = [q commandBuffer];
                MTLRenderPassDescriptor *srp = [MTLRenderPassDescriptor renderPassDescriptor];
                srp.colorAttachments[0].texture = tex;
                srp.colorAttachments[0].loadAction = MTLLoadActionClear;
                srp.colorAttachments[0].storeAction = MTLStoreActionStore;
                srp.colorAttachments[0].clearColor = MTLClearColorMake(16.0/255.0, 32.0/255.0, 64.0/255.0, 1.0);
                id<MTLRenderCommandEncoder> sre = [scb renderCommandEncoderWithDescriptor:srp];
                [sre setRenderPipelineState:rps];
                [sre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [sre endEncoding];
                if (f == kFrames - 1) {
                    id<MTLBlitCommandEncoder> sbe = [scb blitCommandEncoder];
                    [sbe copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                              sourceSize:MTLSizeMake(W,H,1) toBuffer:rb destinationOffset:0
                      destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
                    [sbe endEncoding];
                }
                [scb commit];
                [scb waitUntilCompleted];
            }
            double dt = CFAbsoluteTimeGetCurrent() - t0;
            const uint8_t *sc0 = px + (4 * W + 4) * 4, *scc = px + (128 * W + 128) * 4;
            if (!(sc0[0] == 64 && sc0[1] == 32 && sc0[2] == 16 && sc0[3] == 255 &&
                  scc[0] == 0  && scc[1] == 0  && scc[2] == 255 && scc[3] == 255)) sBad++;
            printf("[stage2-mtl] Stress A (100 frames, Ring0 64KB wrap): %s (%.3fs, %.1f FPS)\n",
                   sBad == 0 ? "PASS" : "FAIL", dt, (double)kFrames / dt);

            /* Stress B: 4K 3840x2160 BGRA8 3D Render + Blit Readback (33.2 MiB RT) */
            const uint32_t W4 = 3840, H4 = 2160;
            MTLTextureDescriptor *td4 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                           width:W4 height:H4 mipmapped:NO];
            td4.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td4.storageMode = MTLStorageModePrivate;
            id<MTLTexture> tex4 = [dev newTextureWithDescriptor:td4];
            id<MTLBuffer> rb4 = [dev newBufferWithLength:(size_t)W4 * H4 * 4 options:MTLResourceStorageModeShared];
            double t4 = CFAbsoluteTimeGetCurrent();
            id<MTLCommandBuffer> cb4 = [q commandBuffer];
            MTLRenderPassDescriptor *rp4 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp4.colorAttachments[0].texture = tex4;
            rp4.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp4.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp4.colorAttachments[0].clearColor = MTLClearColorMake(16.0/255.0, 32.0/255.0, 64.0/255.0, 1.0);
            id<MTLRenderCommandEncoder> re4 = [cb4 renderCommandEncoderWithDescriptor:rp4];
            [re4 setRenderPipelineState:rps];
            [re4 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re4 endEncoding];
            id<MTLBlitCommandEncoder> be4 = [cb4 blitCommandEncoder];
            [be4 copyFromTexture:tex4 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                      sourceSize:MTLSizeMake(W4,H4,1) toBuffer:rb4 destinationOffset:0
              destinationBytesPerRow:W4 * 4 destinationBytesPerImage:W4 * H4 * 4];
            [be4 endEncoding];
            [cb4 commit];
            [cb4 waitUntilCompleted];
            double dt4 = CFAbsoluteTimeGetCurrent() - t4;
            const uint8_t *px4 = (const uint8_t *)rb4.contents;
            const uint8_t *k0 = px4 + (4 * W4 + 4) * 4;
            const uint8_t *kc = px4 + ((H4 / 2) * W4 + (W4 / 2)) * 4;
            int ok4 = (k0[0] == 64 && k0[1] == 32 && k0[2] == 16 && k0[3] == 255) &&
                      (kc[0] == 0  && kc[1] == 0  && kc[2] == 255 && kc[3] == 255);
            printf("[stage2-mtl] Stress B (4K 3840x2160 Render+Blit): %s (%.3fs, corner=%u,%u,%u,%u center=%u,%u,%u,%u)\n",
                   ok4 ? "PASS" : "FAIL", dt4, k0[0], k0[1], k0[2], k0[3], kc[0], kc[1], kc[2], kc[3]);
            if (sBad || !ok4) return 1;
        }

        printf("=== STAGE 2 METAL TEST RESULT: %s ===\n", (badComp == 0 && gfxOk) ? "PASS" : "FAIL");
        return (badComp == 0 && gfxOk) ? 0 : 1;
    }
}
