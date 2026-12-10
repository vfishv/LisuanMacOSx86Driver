/*
 * ls_metal_burn.m — Lisuan LX 7G100 Metal Stress & Performance Profiler.
 *
 * Strictly binds to the Lisuan 7G100 MTLDevice (via MTLCopyAllDevices) so it
 * never stresses AMD/Intel GPUs in dual-GPU configurations.
 *
 * Modes:
 *   --telemetry-header          Print CSV header for 1 Hz kernel telemetry
 *   --telemetry                 Print one CSV sample (sensors + DRM + Accel)
 *   --mode compute --seconds S  FP32 FMA ALU saturation + TFLOPS & latency stats
 *   --mode vram    --seconds S [--vram-mb M]
 *                               GDDR6 STREAM Copy/Triad bandwidth + multi-GB integrity
 *   --mode render  --seconds S  4K (3840x2160) pixel shader fillrate + 2000-draw/frame stress
 *   --mode churn   --seconds S  Mixed-size Buffer/Texture alloc + GPU touch + free churn
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "ls_drm_sensors_abi.h"

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t read_u32_sysctl(const char *name, uint32_t def_val) {
    uint32_t v = def_val;
    size_t sz = sizeof(v);
    if (sysctlbyname(name, &v, &sz, NULL, 0) == 0 && sz == sizeof(v)) return v;
    return def_val;
}

static uint64_t read_u64_sysctl(const char *name, uint64_t def_val) {
    uint64_t v64 = def_val;
    size_t sz = sizeof(v64);
    if (sysctlbyname(name, &v64, &sz, NULL, 0) == 0) {
        if (sz == 8) return v64;
        if (sz == 4) return (uint32_t)v64;
    }
    uint32_t v32 = 0;
    sz = sizeof(v32);
    if (sysctlbyname(name, &v32, &sz, NULL, 0) == 0 && sz == 4) return v32;
    return def_val;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da < db) ? -1 : (da > db ? 1 : 0);
}

typedef struct {
    double *vals;
    size_t  len;
    size_t  cap;
} LatencyVec;

static void lat_push(LatencyVec *v, double ms) {
    if (v->len == v->cap) {
        size_t ncap = v->cap ? v->cap * 2 : 1024;
        double *nv = (double *)realloc(v->vals, ncap * sizeof(double));
        if (!nv) return;
        v->vals = nv;
        v->cap = ncap;
    }
    v->vals[v->len++] = ms;
}

static void lat_percentiles(LatencyVec *v, double *p50, double *p95, double *p99, double *maxv) {
    if (!v->len) {
        *p50 = *p95 = *p99 = *maxv = 0.0;
        return;
    }
    qsort(v->vals, v->len, sizeof(double), cmp_double);
    size_t i50 = (size_t)((double)(v->len - 1) * 0.50);
    size_t i95 = (size_t)((double)(v->len - 1) * 0.95);
    size_t i99 = (size_t)((double)(v->len - 1) * 0.99);
    *p50  = v->vals[i50];
    *p95  = v->vals[i95];
    *p99  = v->vals[i99];
    *maxv = v->vals[v->len - 1];
}

static void lat_free(LatencyVec *v) {
    free(v->vals);
    v->vals = NULL;
    v->len = v->cap = 0;
}

static id<MTLDevice> find_lisuan_device(void) {
    NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
    for (id<MTLDevice> d in devs) {
        if (d.name && ([d.name localizedCaseInsensitiveContainsString:@"Lisuan"] ||
                       [d.name localizedCaseInsensitiveContainsString:@"7G100"])) {
            return d;
        }
    }
    return nil;
}

/* ---- 1 Hz Kernel Telemetry Sampler ---- */
static void print_telemetry_header(void) {
    printf("epoch_s,stage,avg_temp_c,max_temp_c,t0,t1,t2,t3,t4,t5,fan_rpm,"
           "total_w,eng_w,mem_w,eng_mv,soc_mv,gpc_mhz,gl2_mhz,mhb_mhz,cgm_mhz,"
           "vram_used_mb,vram_vis_mb,vram_hi_mb,vram_total_mb,"
           "bos,vms,pt_l2,pt_free,umaps,submits,ring_busy,"
           "resets,mhb_pf,faulted,evict_cnt,evict_mb,evict_restore,evict_fails,"
           "gce_blits,accel_flips,boost_lock,auto_boost,boost_active\n");
    fflush(stdout);
}

static int print_telemetry_sample(const char *stage) {
    ls_drm_sensors_v1 s;
    memset(&s, 0, sizeof(s));
    size_t sz = sizeof(s);
    int has_s = (sysctlbyname("debug.lsdrm_sensors", &s, &sz, NULL, 0) == 0 &&
                 sz >= sizeof(s) && s.version == LS_DRM_SENSORS_ABI_VERSION);

    double avg_t = 0.0;
    uint32_t max_t = 0;
    if (has_s && (s.valid_mask & LS_SENSOR_VALID_THERM)) {
        uint32_t sum = 0;
        for (int i = 0; i < 6; i++) {
            sum += s.therm[i];
            if (s.therm[i] > max_t) max_t = s.therm[i];
        }
        avg_t = (double)sum / 6.0;
    }

    double vis_mb = (double)s.vram_used_vis_bytes / (1024.0 * 1024.0);
    double hi_mb  = (double)s.vram_used_invis_bytes / (1024.0 * 1024.0);
    double tot_mb = (double)s.vram_total_bytes / (1024.0 * 1024.0);

    uint32_t resets       = read_u32_sysctl("debug.lsdrm_reset_count", 0);
    uint32_t mhb_pf       = read_u32_sysctl("debug.lsdrm_mhb_pf", 0);
    uint32_t faulted      = read_u32_sysctl("debug.lsdrm_faulted", 0);
    uint32_t evict_cnt    = read_u32_sysctl("debug.lsdrm_evict_cnt", 0);
    uint32_t evict_mb     = read_u32_sysctl("debug.lsdrm_evict_mb", 0);
    uint32_t evict_rest   = read_u32_sysctl("debug.lsdrm_evict_restore_cnt", 0);
    uint32_t evict_fails  = read_u32_sysctl("debug.lsdrm_evict_fails", 0);
    uint64_t gce_blits    = read_u64_sysctl("debug.lsdrm_gce_blits", 0);
    uint64_t accel_flips  = read_u64_sysctl("debug.lsaccel_flips", 0);
    uint32_t boost_lock   = read_u32_sysctl("debug.lsdrm_boost", 0);
    uint32_t auto_boost   = read_u32_sysctl("debug.lsdrm_auto_boost", 0);
    uint32_t boost_active = read_u32_sysctl("debug.lsdrm_boost_active", boost_lock);

    printf("%.3f,%s,%.1f,%u,%u,%u,%u,%u,%u,%u,%u,"
           "%u,%u,%u,%u,%u,%u,%u,%u,%u,"
           "%.1f,%.1f,%.1f,%.1f,"
           "%u,%u,%u,%u,%u,%llu,%u,"
           "%u,%u,%u,%u,%u,%u,%u,"
           "%llu,%llu,%u,%u,%u\n",
           (double)time(NULL), stage ? stage : "idle",
           avg_t, max_t,
           s.therm[0], s.therm[1], s.therm[2], s.therm[3], s.therm[4], s.therm[5],
           s.fan_rpm,
           s.total_power_w, s.engine_power_w, s.mem_power_w,
           s.engine_voltage_mv, s.soc_voltage_mv,
           s.gpc_clk_mhz, s.gl2_clk_mhz, s.mhb_clk_mhz, s.cgm_clk_mhz,
           vis_mb + hi_mb, vis_mb, hi_mb, tot_mb,
           s.bo_count, s.active_vms, s.pt_l2_count, s.pt_free_pages, s.umap_count,
           (unsigned long long)s.submits, s.ring_busy,
           resets, mhb_pf, faulted, evict_cnt, evict_mb, evict_rest, evict_fails,
           (unsigned long long)gce_blits, (unsigned long long)accel_flips,
           boost_lock, auto_boost, boost_active);
    fflush(stdout);
    return has_s ? 0 : 1;
}

/* ---- Embedded Metal Shading Language Kernels ---- */
static NSString *const kBurnMSL = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"\n"
"/* 1. FP32 FMA ALU saturation kernel: 8 float4 accumulators x 256 iters = 16,384 FLOPs/thread */\n"
"kernel void fp32_fma_burn(device float4 *out [[buffer(0)]],\n"
"                          constant uint &iters [[buffer(1)]],\n"
"                          uint gid [[thread_position_in_grid]]) {\n"
"    float s = float(gid & 1023u) * 0.0009765625f + 0.25f;\n"
"    float4 a0 = float4(s, s + 0.1f, s + 0.2f, s + 0.3f);\n"
"    float4 a1 = float4(s + 0.4f, s + 0.5f, s + 0.6f, s + 0.7f);\n"
"    float4 a2 = float4(s + 0.8f, s + 0.9f, s + 0.15f, s + 0.25f);\n"
"    float4 a3 = float4(s + 0.35f, s + 0.45f, s + 0.55f, s + 0.65f);\n"
"    float4 a4 = float4(s + 0.75f, s + 0.85f, s + 0.95f, s + 0.05f);\n"
"    float4 a5 = float4(s + 0.12f, s + 0.22f, s + 0.32f, s + 0.42f);\n"
"    float4 a6 = float4(s + 0.52f, s + 0.62f, s + 0.72f, s + 0.82f);\n"
"    float4 a7 = float4(s + 0.92f, s + 0.02f, s + 0.18f, s + 0.28f);\n"
"    const float4 k = float4(0.9999991f, 0.9999987f, 0.9999983f, 0.9999979f);\n"
"    const float4 c = float4(0.0000013f, 0.0000017f, 0.0000019f, 0.0000023f);\n"
"    for (uint i = 0; i < iters; i++) {\n"
"        a0 = fma(a0, k, c);\n"
"        a1 = fma(a1, k, c);\n"
"        a2 = fma(a2, k, c);\n"
"        a3 = fma(a3, k, c);\n"
"        a4 = fma(a4, k, c);\n"
"        a5 = fma(a5, k, c);\n"
"        a6 = fma(a6, k, c);\n"
"        a7 = fma(a7, k, c);\n"
"    }\n"
"    out[gid] = (a0 + a1) + (a2 + a3) + (a4 + a5) + (a6 + a7);\n"
"}\n"
"\n"
"/* 2a. VRAM STREAM Copy (16B/thread, beats L2 cache on >=256 MiB buffers) */\n"
"kernel void vram_stream_copy(device const float4 *src [[buffer(0)]],\n"
"                             device float4 *dst [[buffer(1)]],\n"
"                             uint gid [[thread_position_in_grid]]) {\n"
"    dst[gid] = src[gid];\n"
"}\n"
"\n"
"/* 2b. VRAM STREAM Triad: c = a + scalar * b (48B/thread) */\n"
"kernel void vram_stream_triad(device const float4 *a [[buffer(0)]],\n"
"                              device const float4 *b [[buffer(1)]],\n"
"                              device float4 *c [[buffer(2)]],\n"
"                              constant float &scalar [[buffer(3)]],\n"
"                              uint gid [[thread_position_in_grid]]) {\n"
"    c[gid] = fma(b[gid], float4(scalar), a[gid]);\n"
"}\n"
"\n"
"/* 2c. VRAM deterministic pattern fill & full GPU verification */\n"
"kernel void vram_pattern_fill(device uint4 *dst [[buffer(0)]],\n"
"                              constant uint &seed [[buffer(1)]],\n"
"                              uint gid [[thread_position_in_grid]]) {\n"
"    uint b = gid * 4u;\n"
"    uint x0 = (b + 0u) ^ seed ^ 0xA5A55A5Au;\n"
"    uint x1 = (b + 1u) ^ (seed * 2654435761u) ^ 0x3C3CC3C3u;\n"
"    uint x2 = (b + 2u) ^ (seed * 2246822519u) ^ 0x55AA00FFu;\n"
"    uint x3 = (b + 3u) ^ (seed * 3266489917u) ^ 0xF00F0FF0u;\n"
"    dst[gid] = uint4(x0, x1, x2, x3);\n"
"}\n"
"\n"
"kernel void vram_pattern_verify(device const uint4 *src [[buffer(0)]],\n"
"                                device atomic_uint *err_cnt [[buffer(1)]],\n"
"                                constant uint &seed [[buffer(2)]],\n"
"                                uint gid [[thread_position_in_grid]]) {\n"
"    uint b = gid * 4u;\n"
"    uint4 exp = uint4((b + 0u) ^ seed ^ 0xA5A55A5Au,\n"
"                      (b + 1u) ^ (seed * 2654435761u) ^ 0x3C3CC3C3u,\n"
"                      (b + 2u) ^ (seed * 2246822519u) ^ 0x55AA00FFu,\n"
"                      (b + 3u) ^ (seed * 3266489917u) ^ 0xF00F0FF0u);\n"
"    uint4 got = src[gid];\n"
"    if (any(got != exp)) {\n"
"        atomic_fetch_add_explicit(err_cnt, 1u, memory_order_relaxed);\n"
"    }\n"
"}\n"
"\n"
"/* 3. Tiny GPU touch kernel for BO / Texture churn so hardware PT/L2 pages populate */\n"
"kernel void churn_touch_buf(device uint *buf [[buffer(0)]],\n"
"                            constant uint &tag [[buffer(1)]],\n"
"                            uint gid [[thread_position_in_grid]]) {\n"
"    buf[gid * 1024u] = tag ^ gid;\n"
"}\n"
"\n"
"kernel void churn_touch_tex(texture2d<float, access::write> tex [[texture(0)]],\n"
"                            constant uint &tag [[buffer(0)]],\n"
"                            uint2 gid [[thread_position_in_grid]]) {\n"
"    if (gid.x < tex.get_width() && gid.y < tex.get_height()) {\n"
"        float v = float((gid.x + gid.y + tag) & 255u) / 255.0f;\n"
"        tex.write(float4(v, 1.0f - v, 0.5f, 1.0f), gid);\n"
"    }\n"
"}\n"
"\n"
"/* 4. 4K Render Fillrate & High Draw-Call Shaders */\n"
"struct VSOut {\n"
"    float4 pos [[position]];\n"
"    float2 uv;\n"
"};\n"
"\n"
"vertex VSOut vs_fullscreen(uint vid [[vertex_id]]) {\n"
"    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);\n"
"    VSOut o;\n"
"    o.pos = float4(p, 0.0f, 1.0f);\n"
"    o.uv  = p * 0.5f + 0.5f;\n"
"    return o;\n"
"}\n"
"\n"
"fragment float4 fs_heavy_4k(VSOut in [[stage_in]], constant float &t [[buffer(0)]]) {\n"
"    float2 p = in.uv * 6.2831853f;\n"
"    float3 col = float3(0.0f);\n"
"    for (int i = 0; i < 8; i++) {\n"
"        float fi = float(i) + 1.0f;\n"
"        float2 q = p * fi + float2(t * 0.3f * fi, -t * 0.2f * fi);\n"
"        col.r += sin(q.x) * cos(q.y);\n"
"        col.g += cos(q.x + q.y) * sin(q.x - q.y);\n"
"        col.b += sin(q.y * 1.3f + t) * cos(q.x * 0.7f);\n"
"    }\n"
"    col = col * 0.0625f + 0.5f;\n"
"    return float4(saturate(col), 1.0f);\n"
"}\n"
"\n"
"struct DrawConst {\n"
"    float4 rect; /* x, y, sx, sy */\n"
"    float4 color;\n"
"};\n"
"\n"
"vertex VSOut vs_drawcall(uint vid [[vertex_id]], constant DrawConst &dc [[buffer(0)]]) {\n"
"    const float2 tri[3] = { float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.5f, 1.0f) };\n"
"    float2 p = dc.rect.xy + tri[vid] * dc.rect.zw;\n"
"    VSOut o;\n"
"    o.pos = float4(p, 0.0f, 1.0f);\n"
"    o.uv  = tri[vid];\n"
"    return o;\n"
"}\n"
"\n"
"fragment float4 fs_drawcall(VSOut in [[stage_in]], constant DrawConst &dc [[buffer(0)]]) {\n"
"    return float4(dc.color.rgb * (0.5f + 0.5f * in.uv.x), 1.0f);\n"
"}\n";

static id<MTLLibrary> compile_library(id<MTLDevice> dev) {
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kBurnMSL options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[ERROR] MSL compile failed: %s\n", err.localizedDescription.UTF8String);
    }
    return lib;
}

static id<MTLComputePipelineState> make_cps(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) {
        fprintf(stderr, "[ERROR] missing MSL function %s\n", name.UTF8String);
        return nil;
    }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) {
        fprintf(stderr, "[ERROR] compute pipeline %s failed: %s\n",
                name.UTF8String, err.localizedDescription.UTF8String);
    }
    return cps;
}

/* ---- Stage 1: FP32 FMA Compute Burn ---- */
static int run_compute_burn(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, double seconds) {
    id<MTLComputePipelineState> cps = make_cps(dev, lib, @"fp32_fma_burn");
    if (!cps) return 1;

    const uint32_t threads = 524288u; /* 512K threads */
    const uint32_t iters   = 2048u;   /* 8 float4 FMAs * 2048 = 131,072 FLOPs/thread -> 68.72 GFLOPs/dispatch */
    const double flops_per_dispatch = (double)threads * (double)iters * 8.0 * 4.0 * 2.0;

    id<MTLBuffer> outBuf = [dev newBufferWithLength:(size_t)threads * 16u options:MTLResourceStorageModeShared];
    if (!outBuf) { fprintf(stderr, "[ERROR] compute buffer alloc failed\n"); return 1; }

    NSUInteger tgW = cps.threadExecutionWidth;
    if (tgW == 0) tgW = 64;
    if (tgW > cps.maxTotalThreadsPerThreadgroup) tgW = cps.maxTotalThreadsPerThreadgroup;
    MTLSize tgSize = MTLSizeMake(tgW, 1, 1);
    MTLSize gridSize = MTLSizeMake(threads, 1, 1);

    /* Warmup */
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setBuffer:outBuf offset:0 atIndex:0];
        [enc setBytes:&iters length:sizeof(iters) atIndex:1];
        [enc dispatchThreads:gridSize threadsPerThreadgroup:tgSize];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "[ERROR] compute warmup failed status=%lu\n", (unsigned long)cb.status);
            return 1;
        }
    }

    /* Triple-buffered in-flight loop to saturate all 48 CUs + track 1s peak vs tail TFLOPS */
    LatencyVec lats = {0};
    id<MTLCommandBuffer> ring[3] = {nil, nil, nil};
    double ringStart[3] = {0.0, 0.0, 0.0};
    uint64_t dispatches = 0, submitted = 0, lastSecDone = 0;
    uint64_t errors = 0;
    double peak1sTflops = 0.0, min1sTflops = 1e9;
    const double t0 = now_sec();
    double lastSecT = t0;
    const double deadline = t0 + seconds;

    while (!g_stop && now_sec() < deadline) {
        @autoreleasepool {
            double ds = now_sec();
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cps];
            [enc setBuffer:outBuf offset:0 atIndex:0];
            [enc setBytes:&iters length:sizeof(iters) atIndex:1];
            [enc dispatchThreads:gridSize threadsPerThreadgroup:tgSize];
            [enc endEncoding];
            [cb commit];

            size_t slot = (size_t)(submitted % 3u);
            if (ring[slot]) {
                [ring[slot] waitUntilCompleted];
                double dt_ms = (now_sec() - ringStart[slot]) * 1000.0;
                lat_push(&lats, dt_ms);
                if (ring[slot].status != MTLCommandBufferStatusCompleted) errors++;
                dispatches++;
            }
            ring[slot] = cb;
            ringStart[slot] = ds;
            submitted++;

            double now = now_sec();
            if (now - lastSecT >= 1.0 && dispatches > lastSecDone) {
                double instTf = (double)(dispatches - lastSecDone) * flops_per_dispatch / (now - lastSecT) / 1e12;
                if (instTf > peak1sTflops) peak1sTflops = instTf;
                if (instTf < min1sTflops)  min1sTflops  = instTf;
                lastSecT = now;
                lastSecDone = dispatches;
            }
        }
    }
    for (int s = 0; s < 3; s++) {
        if (ring[s]) {
            [ring[s] waitUntilCompleted];
            double dt_ms = (now_sec() - ringStart[s]) * 1000.0;
            lat_push(&lats, dt_ms);
            if (ring[s].status != MTLCommandBufferStatusCompleted) errors++;
            dispatches++;
        }
    }
    const double elapsed = now_sec() - t0;

    /* Sanity check output: zero NaN/Inf and non-zero values */
    const float *fptr = (const float *)outBuf.contents;
    uint32_t bad_vals = 0;
    uint32_t nonzero = 0;
    for (uint32_t i = 0; i < threads * 4u; i += 64u) {
        float v = fptr[i];
        if (!isfinite(v)) bad_vals++;
        if (v != 0.0f) nonzero++;
    }
    if (nonzero == 0) bad_vals++;

    double p50 = 0, p95 = 0, p99 = 0, maxv = 0;
    lat_percentiles(&lats, &p50, &p95, &p99, &maxv);
    double gflops = (elapsed > 0.0) ? ((double)dispatches * flops_per_dispatch / elapsed / 1e9) : 0.0;
    double tflops = gflops / 1000.0;
    if (peak1sTflops <= 0.0) peak1sTflops = tflops;
    if (min1sTflops > peak1sTflops) min1sTflops = tflops;

    printf("[COMPUTE] elapsed=%.2fs dispatches=%llu peak_1s=%.3f TFLOPS min_1s=%.3f TFLOPS sustained=%.3f TFLOPS "
           "lat_ms(p50=%.2f p95=%.2f p99=%.2f max=%.2f) cb_err=%llu bad_fp=%u\n",
           elapsed, (unsigned long long)dispatches, peak1sTflops, min1sTflops, tflops,
           p50, p95, p99, maxv, (unsigned long long)errors, bad_vals);
    printf("METRIC compute_elapsed_s=%.3f\n", elapsed);
    printf("METRIC compute_dispatches=%llu\n", (unsigned long long)dispatches);
    printf("METRIC compute_peak_tflops=%.4f\n", peak1sTflops);
    printf("METRIC compute_min_tflops=%.4f\n", min1sTflops);
    printf("METRIC compute_tflops=%.4f\n", tflops);
    printf("METRIC compute_gflops=%.2f\n", gflops);
    printf("METRIC compute_p50_ms=%.3f\n", p50);
    printf("METRIC compute_p95_ms=%.3f\n", p95);
    printf("METRIC compute_p99_ms=%.3f\n", p99);
    printf("METRIC compute_errors=%llu\n", (unsigned long long)(errors + bad_vals));
    fflush(stdout);

    lat_free(&lats);
    return (errors == 0 && bad_vals == 0) ? 0 : 1;
}

/* ---- Stage 2: VRAM Bandwidth (STREAM Copy + Triad) & Multi-GB Integrity ---- */
static int run_vram_stress(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                           double seconds, uint32_t vram_mb) {
    id<MTLComputePipelineState> cpsCopy   = make_cps(dev, lib, @"vram_stream_copy");
    id<MTLComputePipelineState> cpsTriad  = make_cps(dev, lib, @"vram_stream_triad");
    id<MTLComputePipelineState> cpsFill   = make_cps(dev, lib, @"vram_pattern_fill");
    id<MTLComputePipelineState> cpsVerify = make_cps(dev, lib, @"vram_pattern_verify");
    if (!cpsCopy || !cpsTriad || !cpsFill || !cpsVerify) return 1;

    /* Part A: Pure Device-Local GDDR6 STREAM Copy & Triad (3 x 256 MiB Private = 768 MiB >> 1 MiB L2) */
    const size_t streamBytes = 256ULL * 1024ULL * 1024ULL;
    const uint32_t streamVec4 = (uint32_t)(streamBytes / 16ULL);
    id<MTLBuffer> bufA = [dev newBufferWithLength:streamBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufB = [dev newBufferWithLength:streamBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufC = [dev newBufferWithLength:streamBytes options:MTLResourceStorageModePrivate];
    if (!bufA || !bufB || !bufC) {
        fprintf(stderr, "[ERROR] STREAM private buffer alloc failed\n");
        return 1;
    }

    NSUInteger tgW = 256;
    if (tgW > cpsCopy.maxTotalThreadsPerThreadgroup) tgW = cpsCopy.maxTotalThreadsPerThreadgroup;
    MTLSize tgSize = MTLSizeMake(tgW, 1, 1);
    MTLSize gridSize = MTLSizeMake(streamVec4, 1, 1);

    /* Initialize A & B on GPU */
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        uint32_t s1 = 0x11223344u, s2 = 0x55667788u;
        [enc setComputePipelineState:cpsFill];
        [enc setBuffer:bufA offset:0 atIndex:0];
        [enc setBytes:&s1 length:sizeof(s1) atIndex:1];
        [enc dispatchThreads:gridSize threadsPerThreadgroup:tgSize];
        [enc setBuffer:bufB offset:0 atIndex:0];
        [enc setBytes:&s2 length:sizeof(s2) atIndex:1];
        [enc dispatchThreads:gridSize threadsPerThreadgroup:tgSize];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    double bwTime = seconds * 0.45;
    if (bwTime < 4.0) bwTime = 4.0;

    /* STREAM Copy: 2 * 256 MiB = 512 MiB traffic per pass */
    uint64_t copyPasses = 0;
    double tCopy0 = now_sec();
    while (!g_stop && (now_sec() - tCopy0) < bwTime * 0.5) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cpsCopy];
            for (int r = 0; r < 4; r++) {
                [enc setBuffer:(r & 1) ? bufC : bufA offset:0 atIndex:0];
                [enc setBuffer:(r & 1) ? bufA : bufC offset:0 atIndex:1];
                [enc dispatchThreads:gridSize threadsPerThreadgroup:tgSize];
                copyPasses++;
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }
    double copyDt = now_sec() - tCopy0;
    double copyGBs = (copyDt > 0.0) ? ((double)copyPasses * 2.0 * (double)streamBytes / copyDt / 1e9) : 0.0;

    /* STREAM Triad: 3 * 256 MiB = 768 MiB traffic per pass */
    uint64_t triadPasses = 0;
    const float scalar = 1.0001f;
    double tTriad0 = now_sec();
    while (!g_stop && (now_sec() - tTriad0) < bwTime * 0.5) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cpsTriad];
            for (int r = 0; r < 4; r++) {
                [enc setBuffer:bufA offset:0 atIndex:0];
                [enc setBuffer:bufB offset:0 atIndex:1];
                [enc setBuffer:bufC offset:0 atIndex:2];
                [enc setBytes:&scalar length:sizeof(scalar) atIndex:3];
                [enc dispatchThreads:gridSize threadsPerThreadgroup:tgSize];
                triadPasses++;
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
        }
    }
    double triadDt = now_sec() - tTriad0;
    double triadGBs = (triadDt > 0.0) ? ((double)triadPasses * 3.0 * (double)streamBytes / triadDt / 1e9) : 0.0;

    /* Release STREAM buffers before multi-GB sweep */
    bufA = nil; bufB = nil; bufC = nil;

    /* Part B: Multi-GB VRAM Capacity & Bit-Exact Integrity Sweep */
    if (vram_mb < 512u) vram_mb = 512u;
    const size_t chunkBytes = 256ULL * 1024ULL * 1024ULL;
    const uint32_t chunkVec4 = (uint32_t)(chunkBytes / 16ULL);
    uint32_t nChunks = vram_mb / 256u;
    if (nChunks < 2u) nChunks = 2u;

    NSMutableArray<id<MTLBuffer>> *chunks = [NSMutableArray arrayWithCapacity:nChunks];
    for (uint32_t i = 0; i < nChunks; i++) {
        id<MTLBuffer> b = [dev newBufferWithLength:chunkBytes options:MTLResourceStorageModePrivate];
        if (!b) {
            fprintf(stderr, "[VRAM] stopped allocating at chunk %u/%u (%u MiB)\n", i, nChunks, i * 256u);
            break;
        }
        [chunks addObject:b];
    }
    uint32_t actualChunks = (uint32_t)chunks.count;
    uint32_t actualMB = actualChunks * 256u;

    id<MTLBuffer> errBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> readbackBuf = [dev newBufferWithLength:(4u * 1024u * 1024u) options:MTLResourceStorageModeShared];

    uint64_t totalErrors = 0;
    uint64_t totalVerifiedBytes = 0;
    uint32_t sweepRounds = 0;
    double tSweep0 = now_sec();
    double sweepBudget = seconds * 0.55;
    if (sweepBudget < 4.0) sweepBudget = 4.0;

    while (!g_stop && (sweepRounds == 0 || (now_sec() - tSweep0) < sweepBudget)) {
        @autoreleasepool {
            uint32_t roundSalt = 0x71000000u + sweepRounds * 0x01010101u;
            /* Fill all chunks first so every byte must survive in VRAM simultaneously */
            for (uint32_t i = 0; i < actualChunks && !g_stop; i++) {
                uint32_t seed = roundSalt ^ (i * 0x9E3779B9u);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:cpsFill];
                [enc setBuffer:chunks[i] offset:0 atIndex:0];
                [enc setBytes:&seed length:sizeof(seed) atIndex:1];
                [enc dispatchThreads:MTLSizeMake(chunkVec4, 1, 1) threadsPerThreadgroup:tgSize];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) totalErrors++;
            }

            /* Verify every uint32 across all chunks on GPU */
            *(uint32_t *)errBuf.contents = 0u;
            for (uint32_t i = 0; i < actualChunks && !g_stop; i++) {
                uint32_t seed = roundSalt ^ (i * 0x9E3779B9u);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:cpsVerify];
                [enc setBuffer:chunks[i] offset:0 atIndex:0];
                [enc setBuffer:errBuf offset:0 atIndex:1];
                [enc setBytes:&seed length:sizeof(seed) atIndex:2];
                [enc dispatchThreads:MTLSizeMake(chunkVec4, 1, 1) threadsPerThreadgroup:tgSize];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted) totalErrors++;
                totalVerifiedBytes += chunkBytes;
            }
            uint32_t gpuMismatches = *(const uint32_t *)errBuf.contents;
            totalErrors += gpuMismatches;

            /* CPU spot-readback of last chunk's first 4 MiB via BlitCommandEncoder */
            if (actualChunks > 0 && readbackBuf && !g_stop) {
                uint32_t lastIdx = actualChunks - 1u;
                uint32_t seed = roundSalt ^ (lastIdx * 0x9E3779B9u);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:chunks[lastIdx] sourceOffset:0
                            toBuffer:readbackBuf destinationOffset:0
                                size:(4u * 1024u * 1024u)];
                [blit endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                const uint32_t *p = (const uint32_t *)readbackBuf.contents;
                for (uint32_t g = 0; g < (4u * 1024u * 1024u) / 16u; g++) {
                    uint32_t b = g * 4u;
                    if (p[b + 0] != ((b + 0u) ^ seed ^ 0xA5A55A5Au) ||
                        p[b + 1] != ((b + 1u) ^ (seed * 2654435761u) ^ 0x3C3CC3C3u) ||
                        p[b + 2] != ((b + 2u) ^ (seed * 2246822519u) ^ 0x55AA00FFu) ||
                        p[b + 3] != ((b + 3u) ^ (seed * 3266489917u) ^ 0xF00F0FF0u)) {
                        totalErrors++;
                        break;
                    }
                }
            }
            sweepRounds++;
        }
    }
    double sweepDt = now_sec() - tSweep0;

    printf("[VRAM] stream_copy=%.1f GB/s stream_triad=%.1f GB/s | "
           "sweep=%u MiB x %u rounds (%.2f GiB verified in %.2fs) mismatches=%llu\n",
           copyGBs, triadGBs, actualMB, sweepRounds,
           (double)totalVerifiedBytes / (1024.0 * 1024.0 * 1024.0), sweepDt,
           (unsigned long long)totalErrors);
    printf("METRIC vram_copy_gbs=%.2f\n", copyGBs);
    printf("METRIC vram_triad_gbs=%.2f\n", triadGBs);
    printf("METRIC vram_sweep_mb=%u\n", actualMB);
    printf("METRIC vram_verified_gib=%.2f\n", (double)totalVerifiedBytes / (1024.0 * 1024.0 * 1024.0));
    printf("METRIC vram_errors=%llu\n", (unsigned long long)totalErrors);
    fflush(stdout);
    return (totalErrors == 0) ? 0 : 1;
}

/* ---- Stage 3: 4K Offscreen Fillrate + High Draw-Call Render Stress ---- */
static int run_render_stress(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, double seconds) {
    NSError *err = nil;

    /* 4K Render Target (BGRA8 Private, exercises DCC/CF + ROPs) */
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:3840
                                                                                 height:2160
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> rt4k = [dev newTextureWithDescriptor:td];
    if (!rt4k) { fprintf(stderr, "[ERROR] 4K RT creation failed\n"); return 1; }

    /* Pipeline A: Heavy 4K full-screen fragment shader */
    MTLRenderPipelineDescriptor *rpdA = [[MTLRenderPipelineDescriptor alloc] init];
    rpdA.vertexFunction   = [lib newFunctionWithName:@"vs_fullscreen"];
    rpdA.fragmentFunction = [lib newFunctionWithName:@"fs_heavy_4k"];
    rpdA.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rps4k = [dev newRenderPipelineStateWithDescriptor:rpdA error:&err];
    if (!rps4k) {
        fprintf(stderr, "[ERROR] 4K render pipeline failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }

    /* Pipeline B: High Draw-Call submission (2000 draws/frame) */
    MTLRenderPipelineDescriptor *rpdB = [[MTLRenderPipelineDescriptor alloc] init];
    rpdB.vertexFunction   = [lib newFunctionWithName:@"vs_drawcall"];
    rpdB.fragmentFunction = [lib newFunctionWithName:@"fs_drawcall"];
    rpdB.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpsDC = [dev newRenderPipelineStateWithDescriptor:rpdB error:&err];
    if (!rpsDC) {
        fprintf(stderr, "[ERROR] drawcall pipeline failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }

    const uint32_t kDrawsPerFrame = 2000u;
    typedef struct { float rect[4]; float color[4]; } DrawConst;
    id<MTLBuffer> dcBuf = [dev newBufferWithLength:(size_t)kDrawsPerFrame * 256u options:MTLResourceStorageModeShared];
    if (!dcBuf) { fprintf(stderr, "[ERROR] drawconst buffer alloc failed\n"); return 1; }
    uint8_t *dcPtr = (uint8_t *)dcBuf.contents;
    for (uint32_t i = 0; i < kDrawsPerFrame; i++) {
        DrawConst *dc = (DrawConst *)(dcPtr + (size_t)i * 256u);
        uint32_t gx = i % 50u;
        uint32_t gy = i / 50u;
        dc->rect[0]  = -0.98f + (float)gx * 0.039f;
        dc->rect[1]  = -0.98f + (float)gy * 0.048f;
        dc->rect[2]  = 0.035f;
        dc->rect[3]  = 0.042f;
        dc->color[0] = (float)((i * 37u) & 255u) / 255.0f;
        dc->color[1] = (float)((i * 73u) & 255u) / 255.0f;
        dc->color[2] = (float)((i * 113u) & 255u) / 255.0f;
        dc->color[3] = 1.0f;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = rt4k;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.12, 1.0);

    double halfSec = seconds * 0.5;
    if (halfSec < 3.0) halfSec = 3.0;

    /* Part A: 4K Heavy Fillrate */
    LatencyVec lat4k = {0};
    uint64_t frames4k = 0, errs = 0;
    id<MTLCommandBuffer> prev = nil;
    double prevT = 0.0;
    double tA0 = now_sec();
    while (!g_stop && (now_sec() - tA0) < halfSec) {
        @autoreleasepool {
            double fs = now_sec();
            float tf = (float)(fs - tA0);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:rps4k];
            [enc setFragmentBytes:&tf length:sizeof(tf) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            if (prev) {
                [prev waitUntilCompleted];
                lat_push(&lat4k, (now_sec() - prevT) * 1000.0);
                if (prev.status != MTLCommandBufferStatusCompleted) errs++;
                frames4k++;
            }
            prev = cb;
            prevT = fs;
        }
    }
    if (prev) {
        [prev waitUntilCompleted];
        lat_push(&lat4k, (now_sec() - prevT) * 1000.0);
        if (prev.status != MTLCommandBufferStatusCompleted) errs++;
        frames4k++;
        prev = nil;
    }
    double dtA = now_sec() - tA0;
    double fps4k = (dtA > 0.0) ? ((double)frames4k / dtA) : 0.0;
    double gpixs = fps4k * (3840.0 * 2160.0) / 1e9;
    double p50 = 0, p95 = 0, p99 = 0, maxv = 0;
    lat_percentiles(&lat4k, &p50, &p95, &p99, &maxv);

    /* Part B: High Draw-Call (2000 draws/frame) */
    uint64_t framesDC = 0;
    double tB0 = now_sec();
    while (!g_stop && (now_sec() - tB0) < halfSec) {
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:rpsDC];
            [enc setVertexBuffer:dcBuf offset:0 atIndex:0];
            [enc setFragmentBuffer:dcBuf offset:0 atIndex:0];
            for (uint32_t i = 0; i < kDrawsPerFrame; i++) {
                NSUInteger off = (NSUInteger)i * 256u;
                [enc setVertexBufferOffset:off atIndex:0];
                [enc setFragmentBufferOffset:off atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            [cb commit];
            if (prev) {
                [prev waitUntilCompleted];
                if (prev.status != MTLCommandBufferStatusCompleted) errs++;
                framesDC++;
            }
            prev = cb;
        }
    }
    if (prev) {
        [prev waitUntilCompleted];
        if (prev.status != MTLCommandBufferStatusCompleted) errs++;
        framesDC++;
    }
    double dtB = now_sec() - tB0;
    double fpsDC = (dtB > 0.0) ? ((double)framesDC / dtB) : 0.0;
    double kdrawsPerSec = (dtB > 0.0) ? ((double)framesDC * (double)kDrawsPerFrame / dtB / 1000.0) : 0.0;

    printf("[RENDER] 4K_heavy=%.1f FPS (%.2f GPix/s, p50=%.2f p95=%.2f p99=%.2f ms) | "
           "drawcall_2k=%.1f FPS (%.1f kDraws/s) err=%llu\n",
           fps4k, gpixs, p50, p95, p99, fpsDC, kdrawsPerSec, (unsigned long long)errs);
    printf("METRIC render_4k_fps=%.2f\n", fps4k);
    printf("METRIC render_4k_gpixs=%.3f\n", gpixs);
    printf("METRIC render_4k_p50_ms=%.3f\n", p50);
    printf("METRIC render_4k_p95_ms=%.3f\n", p95);
    printf("METRIC render_4k_p99_ms=%.3f\n", p99);
    printf("METRIC render_dc_fps=%.2f\n", fpsDC);
    printf("METRIC render_kdraws_s=%.2f\n", kdrawsPerSec);
    printf("METRIC render_errors=%llu\n", (unsigned long long)errs);
    fflush(stdout);

    lat_free(&lat4k);
    return (errs == 0) ? 0 : 1;
}

/* ---- Stage 4: Mixed-Size BO + Texture + L2 Page-Table Churn ---- */
static int run_churn_stress(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib, double seconds) {
    id<MTLComputePipelineState> cpsBuf = make_cps(dev, lib, @"churn_touch_buf");
    id<MTLComputePipelineState> cpsTex = make_cps(dev, lib, @"churn_touch_tex");
    if (!cpsBuf || !cpsTex) return 1;

    const size_t kBufSizes[4] = { 4096u, 65536u, 1048576u, 16777216u };
    const uint32_t kTexDims[2] = { 256u, 1024u };
    const uint32_t kBatch = 16u;

    uint64_t totalAllocs = 0, totalBytes = 0, errs = 0;
    uint32_t wave = 0;
    double t0 = now_sec();
    while (!g_stop && (now_sec() - t0) < seconds) {
        @autoreleasepool {
            NSMutableArray<id<MTLBuffer>> *bufs = [NSMutableArray arrayWithCapacity:kBatch];
            NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray arrayWithCapacity:4];
            for (uint32_t i = 0; i < kBatch; i++) {
                size_t sz = kBufSizes[(wave + i) & 3u];
                MTLResourceOptions opt = (i & 1u) ? MTLResourceStorageModePrivate : MTLResourceStorageModeShared;
                id<MTLBuffer> b = [dev newBufferWithLength:sz options:opt];
                if (b) {
                    [bufs addObject:b];
                    totalAllocs++;
                    totalBytes += sz;
                } else {
                    errs++;
                }
            }
            for (uint32_t i = 0; i < 4u; i++) {
                uint32_t dim = kTexDims[(wave + i) & 1u];
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:dim height:dim mipmapped:NO];
                td.usage = MTLTextureUsageShaderWrite;
                td.storageMode = MTLStorageModePrivate;
                id<MTLTexture> tx = [dev newTextureWithDescriptor:td];
                if (tx) {
                    [texs addObject:tx];
                    totalAllocs++;
                    totalBytes += (uint64_t)dim * (uint64_t)dim * 4ULL;
                } else {
                    errs++;
                }
            }

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            uint32_t tag = wave;
            [enc setComputePipelineState:cpsBuf];
            for (id<MTLBuffer> b in bufs) {
                uint32_t nPages = (uint32_t)(b.length / 4096u);
                if (nPages == 0) nPages = 1;
                if (nPages > 256u) nPages = 256u;
                [enc setBuffer:b offset:0 atIndex:0];
                [enc setBytes:&tag length:sizeof(tag) atIndex:1];
                [enc dispatchThreads:MTLSizeMake(nPages, 1, 1)
               threadsPerThreadgroup:MTLSizeMake(nPages < 64u ? nPages : 64u, 1, 1)];
            }
            [enc setComputePipelineState:cpsTex];
            for (id<MTLTexture> tx in texs) {
                [enc setTexture:tx atIndex:0];
                [enc setBytes:&tag length:sizeof(tag) atIndex:0];
                [enc dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) errs++;
            wave++;
        }
    }
    double dt = now_sec() - t0;
    double opsPerSec = (dt > 0.0) ? ((double)totalAllocs / dt) : 0.0;
    double gibPerSec = (dt > 0.0) ? ((double)totalBytes / dt / (1024.0 * 1024.0 * 1024.0)) : 0.0;

    printf("[CHURN] waves=%u allocs=%llu (%.1f alloc+touch+free/s, %.2f GiB/s churn) err=%llu\n",
           wave, (unsigned long long)totalAllocs, opsPerSec, gibPerSec, (unsigned long long)errs);
    printf("METRIC churn_allocs=%llu\n", (unsigned long long)totalAllocs);
    printf("METRIC churn_ops_s=%.2f\n", opsPerSec);
    printf("METRIC churn_gibs=%.3f\n", gibPerSec);
    printf("METRIC churn_errors=%llu\n", (unsigned long long)errs);
    fflush(stdout);
    return (errs == 0) ? 0 : 1;
}

int main(int argc, const char *argv[]) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    const char *mode = NULL;
    const char *stage = "idle";
    double seconds = 15.0;
    uint32_t vram_mb = 4096u;
    int tel_hdr = 0, tel_once = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--telemetry-header")) { tel_hdr = 1; }
        else if (!strcmp(argv[i], "--telemetry")) { tel_once = 1; }
        else if (!strcmp(argv[i], "--stage") && i + 1 < argc) { stage = argv[++i]; }
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) { mode = argv[++i]; }
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) { seconds = atof(argv[++i]); }
        else if (!strcmp(argv[i], "--vram-mb") && i + 1 < argc) { vram_mb = (uint32_t)strtoul(argv[++i], NULL, 10); }
    }

    if (tel_hdr) {
        print_telemetry_header();
        return 0;
    }
    if (tel_once) {
        return print_telemetry_sample(stage);
    }

    if (!mode) {
        fprintf(stderr, "Usage: %s --mode <compute|vram|render|churn> --seconds <S> [--vram-mb <M>]\n", argv[0]);
        return 2;
    }

    @autoreleasepool {
        id<MTLDevice> dev = find_lisuan_device();
        if (!dev) {
            fprintf(stderr, "[ERROR] Lisuan 7G100 Metal device not found (is 7G100 disabled or offline?)\n");
            return 3;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLLibrary> lib = compile_library(dev);
        if (!q || !lib) return 1;

        if (!strcmp(mode, "compute")) return run_compute_burn(dev, q, lib, seconds);
        if (!strcmp(mode, "vram"))    return run_vram_stress(dev, q, lib, seconds, vram_mb);
        if (!strcmp(mode, "render"))  return run_render_stress(dev, q, lib, seconds);
        if (!strcmp(mode, "churn"))   return run_churn_stress(dev, q, lib, seconds);

        fprintf(stderr, "[ERROR] unknown mode: %s\n", mode);
        return 2;
    }
}
