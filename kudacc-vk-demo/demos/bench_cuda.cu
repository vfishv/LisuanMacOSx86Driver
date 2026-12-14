/*
 * bench_cuda.cu - Standard CUDA compute, bandwidth & LLM quantized kernel suite
 * compiled with kudacc-cc and executed natively on Lisuan 7G100 & AMD RX 6600.
 *
 * Measures:
 *   1. PCIe Host <-> Device transfer bandwidth (cudaMemcpy H2D / D2H, 64 MB)
 *   2. Peak GDDR6 bandwidth (float4 copy & scalar STREAM triad, 64 MB buffers)
 *   3. Peak FP32 ALU compute (8-way independent FMA loop, linear-scaling check)
 *   4. Tuned Warp-32 Q8_0 GEMV (4096x4096, GGUF Q8_0, verified vs CPU ref)
 *   5. FP32 SGEMM 2048^3: scalar reg4x4 vs float4 padded 4x4 vs float4 padded 8x4
 *   6. Kernel launch latency (batched cudaStream_t vs synchronous round-trip)
 *
 * Set KUDA_WARMUP_AUTO=1 to run a ~300 ms sustained GPU warmup before timed
 * benchmarks (triggers LsDRM Auto Boost 1836 -> 1998 MHz / GL2 864 MHz).
 */
#include <cuda_runtime.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

__device__ static inline float fast_h2f(uint32_t h)
{
    uint32_t exp = (h >> 10) & 31u;
    uint32_t frac = h & 1023u;
    uint32_t sign = (h & 32768u) << 16;
    uint32_t nmask = 0u - (uint32_t)(exp != 0u);
    uint32_t wexp = exp + 112u + 112u * (uint32_t)(exp == 31u);
    union { uint32_t u; float f; } val, sub;
    sub.f = (float)frac * 5.9604644775390625e-8f;
    val.u = sign | ((((wexp << 23) | (frac << 13)) & nmask) | (sub.u & ~nmask));
    return val.f;
}

__global__ void bw_copy_f4(const float *src, float *dst, int n4)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n4) {
        const float4 *s4 = (const float4 *)src;
        float4 *d4 = (float4 *)dst;
        d4[i] = s4[i];
    }
}

__global__ void bw_triad_f1(const float *a, const float *b, float *c, float s, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < n) {
        c[i] = a[i] + s * b[i];
    }
}

__global__ void fp32_fma_peak(const float *in, float *out, float mul, float add, int iters, int n)
{
    int i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= n) return;
    float base = in[i];
    float a0 = base + 0.1f;
    float a1 = base + 0.2f;
    float a2 = base + 0.3f;
    float a3 = base + 0.4f;
    float a4 = base + 0.5f;
    float a5 = base + 0.6f;
    float a6 = base + 0.7f;
    float a7 = base + 0.8f;
    for (int k = 0; k < iters; k++) {
        a0 = a0 * mul + add; a1 = a1 * mul + add; a2 = a2 * mul + add; a3 = a3 * mul + add;
        a4 = a4 * mul + add; a5 = a5 * mul + add; a6 = a6 * mul + add; a7 = a7 * mul + add;
        a0 = a0 * mul + add; a1 = a1 * mul + add; a2 = a2 * mul + add; a3 = a3 * mul + add;
        a4 = a4 * mul + add; a5 = a5 * mul + add; a6 = a6 * mul + add; a7 = a7 * mul + add;
        a0 = a0 * mul + add; a1 = a1 * mul + add; a2 = a2 * mul + add; a3 = a3 * mul + add;
        a4 = a4 * mul + add; a5 = a5 * mul + add; a6 = a6 * mul + add; a7 = a7 * mul + add;
        a0 = a0 * mul + add; a1 = a1 * mul + add; a2 = a2 * mul + add; a3 = a3 * mul + add;
        a4 = a4 * mul + add; a5 = a5 * mul + add; a6 = a6 * mul + add; a7 = a7 * mul + add;
    }
    out[i] = (a0 + a1) + (a2 + a3) + (a4 + a5) + (a6 + a7);
}

/*
 * Warp-32 coalesced GGUF Q8_0 GEMV:
 *   - 1 warp (32 lanes) per output row; 4 warps (128 threads) per block.
 *   - 8 lanes per 32-weight Q8_0 block (4 consecutive blocks per step),
 *     each lane reads 4 consecutive int8 weights + 1 float4 activation.
 *   - Hardware __shfl_down_sync reduction across the 32-lane warp.
 */
__global__ void q8_0_gemv_warp32(const uint8_t *W, const float *x, float *y, int N, int K)
{
    int lane = threadIdx.x & 31;
    int warp = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
    if (warp >= N) return;

    int nb = K >> 5;
    int sub = lane >> 3;         /* 0..3: block offset within 4-block group */
    int col = (lane & 7) << 2;   /* 0, 4, ..., 28: 4 weights per lane */
    const uint8_t *row = W + (size_t)warp * (size_t)nb * 34;
    const float4 *x4 = (const float4 *)x;

    float sum = 0.0f;
    for (int b = sub; b < nb; b += 4) {
        const uint8_t *blk = row + (size_t)b * 34;
        uint32_t h = (uint32_t)blk[0] | ((uint32_t)blk[1] << 8);
        float d = fast_h2f(h);
        const int8_t *q = (const int8_t *)(blk + 2 + col);
        float4 v = x4[(b * 32 + col) >> 2];
        float dot = (float)q[0] * v.x + (float)q[1] * v.y +
                    (float)q[2] * v.z + (float)q[3] * v.w;
        sum += d * dot;
    }
    for (int off = 16; off > 0; off >>= 1) {
        sum += __shfl_down_sync(0xffffffffu, sum, off);
    }
    if (lane == 0) {
        y[warp] = sum;
    }
}

/*
 * Packed 32-bit Warp-32 GGUF Q4_K GEMV (exact unmodified 144-byte on-disk layout):
 *   - Each 256-weight super-block = 36 uint32 words:
 *       w[0]     = fp16 d | (fp16 dmin << 16)
 *       w[1..3]  = 12 packed 6-bit scale/min bytes
 *       w[4..35] = 32 uint32 words of qs[128] (1 coalesced word/lane = full 128B warp load!)
 *   - 2 float4 activation loads/lane + hardware subgroupAdd() warp reduction.
 */
__device__ static inline void q4k_sm_w(uint32_t w0, uint32_t w1, uint32_t w2,
                                       int j, float *s, float *m)
{
    uint32_t su, mu;
    if (j < 4) {
        su = (w0 >> (8 * j)) & 63u;
        mu = (w1 >> (8 * j)) & 63u;
    } else {
        int sh = 8 * (j - 4);
        uint32_t bj4 = (w2 >> sh) & 0xffu;
        uint32_t bjm = (w0 >> sh) & 0xffu;
        uint32_t bj  = (w1 >> sh) & 0xffu;
        su = (bj4 & 15u) | ((bjm >> 6) << 4);
        mu = (bj4 >> 4)  | ((bj  >> 6) << 4);
    }
    *s = (float)su;
    *m = (float)mu;
}

__global__ void q4k_gemv_packed(const uint32_t *W32, const float *x, float *y, int N, int K)
{
    int lane = threadIdx.x & 31;
    int warp = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
    if (warp >= N) return;

    int nb = K >> 8;           /* 256 weights per Q4_K super-block */
    int pair = lane >> 3;      /* 0..3: which 32-byte qs pair */
    int col = (lane & 7) << 2; /* 0, 4, ..., 28: 4 bytes within pair */
    int j0 = pair * 2;
    int j1 = j0 + 1;
    int row_base = warp * nb * 36;
    const float4 *x4 = (const float4 *)x;

    float sum = 0.0f;
    for (int b = 0; b < nb; b++) {
        int blk = row_base + b * 36;
        uint32_t hd = W32[blk];
        float d    = fast_h2f(hd & 0xffffu);
        float dmin = fast_h2f(hd >> 16);
        uint32_t sw0 = W32[blk + 1];
        uint32_t sw1 = W32[blk + 2];
        uint32_t sw2 = W32[blk + 3];
        uint32_t qw  = W32[blk + 4 + lane];

        float s0, m0, s1, m1;
        q4k_sm_w(sw0, sw1, sw2, j0, &s0, &m0);
        q4k_sm_w(sw0, sw1, sw2, j1, &s1, &m1);

        int xbase = b * 256;
        float4 v0 = x4[(xbase + j0 * 32 + col) >> 2];
        float4 v1 = x4[(xbase + j1 * 32 + col) >> 2];

        float dot0 = (float)(qw & 15u)         * v0.x
                   + (float)((qw >>  8) & 15u) * v0.y
                   + (float)((qw >> 16) & 15u) * v0.z
                   + (float)((qw >> 24) & 15u) * v0.w;
        float sum0 = v0.x + v0.y + v0.z + v0.w;

        float dot1 = (float)((qw >>  4) & 15u) * v1.x
                   + (float)((qw >> 12) & 15u) * v1.y
                   + (float)((qw >> 20) & 15u) * v1.z
                   + (float)((qw >> 28) & 15u) * v1.w;
        float sum1 = v1.x + v1.y + v1.z + v1.w;

        sum += (d * s0) * dot0 - (dmin * m0) * sum0
             + (d * s1) * dot1 - (dmin * m1) * sum1;
    }
    for (int off = 16; off > 0; off >>= 1) {
        sum += __shfl_down_sync(0xffffffffu, sum, off);
    }
    if (lane == 0) {
        y[warp] = sum;
    }
}

/*
 * Packed 32-bit Warp-32 Q8_0 x Q8_1 GEMV (pure CUDA compiled by kudacc-cc):
 *   - W36 packs each 32-weight block as 9 uint32 words: w[0]=fp16 scale, w[1..8]=32 int8s
 *   - 1 single coalesced uint32 load per 4 weights + 1 uint32 load per 4 int8 activations
 *   - Eliminates 4x byte-extraction traffic -> approaches GDDR6 memory bandwidth ceiling!
 */
__global__ void q8_0_q8_1_gemv_packed(const uint32_t *W36, const uint32_t *xq,
                                      const float *xs, float *y, int N, int K)
{
    int lane = threadIdx.x & 31;
    int warp = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
    if (warp >= N) return;

    int nb = K >> 5;
    int sub = lane >> 3;       /* 0..3: block offset */
    int widx = lane & 7;       /* 0..7: which 4-byte int8 word in block */
    int row_base = warp * nb * 9;

    float sum = 0.0f;
    for (int b = sub; b < nb; b += 4) {
        int bbase = row_base + b * 9;
        uint32_t h = W36[bbase] & 0xffffu;
        float d = fast_h2f(h) * xs[b];
        uint32_t pw = W36[bbase + 1 + widx];
        uint32_t px = xq[(b << 3) + widx];
        int w0 = ((int)(pw << 24)) >> 24;
        int w1 = ((int)(pw << 16)) >> 24;
        int w2 = ((int)(pw <<  8)) >> 24;
        int w3 = ((int)pw) >> 24;
        int x0 = ((int)(px << 24)) >> 24;
        int x1 = ((int)(px << 16)) >> 24;
        int x2 = ((int)(px <<  8)) >> 24;
        int x3 = ((int)px) >> 24;
        int dot = w0 * x0 + w1 * x1 + w2 * x2 + w3 * x3;
        sum += d * (float)dot;
    }
    for (int off = 16; off > 0; off >>= 1) {
        sum += __shfl_down_sync(0xffffffffu, sum, off);
    }
    if (lane == 0) {
        y[warp] = sum;
    }
}

/*
 * Packed 32-bit Warp-32 GGUF Q4_K GEMV (exact unmodified 144-byte on-disk layout):
 *   - Each 256-weight super-block = 36 uint32 words:
 *       w[0]     = fp16 d | (fp16 dmin << 16)
 *       w[1..3]  = 12 packed 6-bit scale/min bytes
 *       w[4..35] = 32 uint32 words of qs[128] (1 coalesced word/lane = full 128B warp load!)
 *   - 2 float4 activation loads/lane + hardware subgroupAdd() warp reduction.
 */
__device__ static inline void q4k_sm_w(uint32_t w0, uint32_t w1, uint32_t w2,
                                       int j, float *s, float *m)
{
    uint32_t su, mu;
    if (j < 4) {
        su = (w0 >> (8 * j)) & 63u;
        mu = (w1 >> (8 * j)) & 63u;
    } else {
        int sh = 8 * (j - 4);
        uint32_t bj4 = (w2 >> sh) & 0xffu;
        uint32_t bjm = (w0 >> sh) & 0xffu;
        uint32_t bj  = (w1 >> sh) & 0xffu;
        su = (bj4 & 15u) | ((bjm >> 6) << 4);
        mu = (bj4 >> 4)  | ((bj  >> 6) << 4);
    }
    *s = (float)su;
    *m = (float)mu;
}

__global__ void q4k_gemv_packed(const uint32_t *W32, const float *x, float *y, int N, int K)
{
    int lane = threadIdx.x & 31;
    int warp = (blockIdx.x * blockDim.x + threadIdx.x) >> 5;
    if (warp >= N) return;

    int nb = K >> 8;           /* 256 weights per Q4_K super-block */
    int pair = lane >> 3;      /* 0..3: which 32-byte qs pair */
    int col = (lane & 7) << 2; /* 0, 4, ..., 28: 4 bytes within pair */
    int j0 = pair * 2;
    int j1 = j0 + 1;
    int row_base = warp * nb * 36;
    const float4 *x4 = (const float4 *)x;

    float sum = 0.0f;
    for (int b = 0; b < nb; b++) {
        int blk = row_base + b * 36;
        uint32_t hd = W32[blk];
        float d    = fast_h2f(hd & 0xffffu);
        float dmin = fast_h2f(hd >> 16);
        uint32_t sw0 = W32[blk + 1];
        uint32_t sw1 = W32[blk + 2];
        uint32_t sw2 = W32[blk + 3];
        uint32_t qw  = W32[blk + 4 + lane];

        float s0, m0, s1, m1;
        q4k_sm_w(sw0, sw1, sw2, j0, &s0, &m0);
        q4k_sm_w(sw0, sw1, sw2, j1, &s1, &m1);

        int xbase = b * 256;
        float4 v0 = x4[(xbase + j0 * 32 + col) >> 2];
        float4 v1 = x4[(xbase + j1 * 32 + col) >> 2];

        float dot0 = (float)(qw & 15u)         * v0.x
                   + (float)((qw >>  8) & 15u) * v0.y
                   + (float)((qw >> 16) & 15u) * v0.z
                   + (float)((qw >> 24) & 15u) * v0.w;
        float sum0 = v0.x + v0.y + v0.z + v0.w;

        float dot1 = (float)((qw >>  4) & 15u) * v1.x
                   + (float)((qw >> 12) & 15u) * v1.y
                   + (float)((qw >> 20) & 15u) * v1.z
                   + (float)((qw >> 28) & 15u) * v1.w;
        float sum1 = v1.x + v1.y + v1.z + v1.w;

        sum += (d * s0) * dot0 - (dmin * m0) * sum0
             + (d * s1) * dot1 - (dmin * m1) * sum1;
    }
    for (int off = 16; off > 0; off >>= 1) {
        sum += __shfl_down_sync(0xffffffffu, sum, off);
    }
    if (lane == 0) {
        y[warp] = sum;
    }
}

/* Baseline scalar register-blocked 64x64 tile per 16x16 block */
__global__ void sgemm_reg4x4(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[1024];
    __shared__ float Bs[1024];
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int bx = blockIdx.x * 64;
    int by = blockIdx.y * 64;

    float c00 = 0.0f, c01 = 0.0f, c02 = 0.0f, c03 = 0.0f;
    float c10 = 0.0f, c11 = 0.0f, c12 = 0.0f, c13 = 0.0f;
    float c20 = 0.0f, c21 = 0.0f, c22 = 0.0f, c23 = 0.0f;
    float c30 = 0.0f, c31 = 0.0f, c32 = 0.0f, c33 = 0.0f;

    for (int t = 0; t < K; t += 16) {
        for (int i = 0; i < 4; i++) {
            int ar = by + ty * 4 + i;
            int ac = t + tx;
            As[(ty * 4 + i) * 16 + tx] = A[ar * K + ac];
            int br = t + ty;
            int bc = bx + tx * 4 + i;
            Bs[ty * 64 + tx * 4 + i] = B[br * N + bc];
        }
        __syncthreads();
        for (int k = 0; k < 16; k++) {
            float a0 = As[(ty * 4 + 0) * 16 + k];
            float a1 = As[(ty * 4 + 1) * 16 + k];
            float a2 = As[(ty * 4 + 2) * 16 + k];
            float a3 = As[(ty * 4 + 3) * 16 + k];
            float b0 = Bs[k * 64 + tx * 4 + 0];
            float b1 = Bs[k * 64 + tx * 4 + 1];
            float b2 = Bs[k * 64 + tx * 4 + 2];
            float b3 = Bs[k * 64 + tx * 4 + 3];
            c00 += a0 * b0; c01 += a0 * b1; c02 += a0 * b2; c03 += a0 * b3;
            c10 += a1 * b0; c11 += a1 * b1; c12 += a1 * b2; c13 += a1 * b3;
            c20 += a2 * b0; c21 += a2 * b1; c22 += a2 * b2; c23 += a2 * b3;
            c30 += a3 * b0; c31 += a3 * b1; c32 += a3 * b2; c33 += a3 * b3;
        }
        __syncthreads();
    }
    int r0 = by + ty * 4;
    int col0 = bx + tx * 4;
    C[(r0 + 0) * N + col0 + 0] = c00; C[(r0 + 0) * N + col0 + 1] = c01;
    C[(r0 + 0) * N + col0 + 2] = c02; C[(r0 + 0) * N + col0 + 3] = c03;
    C[(r0 + 1) * N + col0 + 0] = c10; C[(r0 + 1) * N + col0 + 1] = c11;
    C[(r0 + 1) * N + col0 + 2] = c12; C[(r0 + 1) * N + col0 + 3] = c13;
    C[(r0 + 2) * N + col0 + 0] = c20; C[(r0 + 2) * N + col0 + 1] = c21;
    C[(r0 + 2) * N + col0 + 2] = c22; C[(r0 + 2) * N + col0 + 3] = c23;
    C[(r0 + 3) * N + col0 + 0] = c30; C[(r0 + 3) * N + col0 + 1] = c31;
    C[(r0 + 3) * N + col0 + 2] = c32; C[(r0 + 3) * N + col0 + 3] = c33;
}

/*
 * Tuned SGEMM 4x4 (64x64 tile, 16x16 block):
 *   - Coalesced float4 global loads for both A and B (1 float4 / thread each)
 *   - Transposed As[16 x 68] & Bs[16 x 68] (+4 padding eliminates bank conflicts)
 *   - Strided-16 thread mapping for bank-conflict-free SMEM reads & coalesced C stores
 */
__global__ void sgemm_4x4_vec4(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[1088]; /* 16 x 68 */
    __shared__ float Bs[1088]; /* 16 x 68 */
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int tid = ty * 16 + tx;
    int bx = blockIdx.x * 64;
    int by = blockIdx.y * 64;

    const float4 *A4 = (const float4 *)A;
    const float4 *B4 = (const float4 *)B;

    int ar  = tid >> 2;  /* 0..63 */
    int ac4 = tid & 3;   /* 0..3 */
    int br  = tid >> 4;  /* 0..15 */
    int bc4 = tid & 15;  /* 0..15 */

    float c00 = 0.0f, c01 = 0.0f, c02 = 0.0f, c03 = 0.0f;
    float c10 = 0.0f, c11 = 0.0f, c12 = 0.0f, c13 = 0.0f;
    float c20 = 0.0f, c21 = 0.0f, c22 = 0.0f, c23 = 0.0f;
    float c30 = 0.0f, c31 = 0.0f, c32 = 0.0f, c33 = 0.0f;

    for (int t = 0; t < K; t += 16) {
        float4 va = A4[((by + ar) * K + t + ac4 * 4) >> 2];
        int ak = ac4 * 4;
        As[(ak + 0) * 68 + ar] = va.x;
        As[(ak + 1) * 68 + ar] = va.y;
        As[(ak + 2) * 68 + ar] = va.z;
        As[(ak + 3) * 68 + ar] = va.w;

        float4 vb = B4[((t + br) * N + bx + bc4 * 4) >> 2];
        int bbase = br * 68 + bc4 * 4;
        Bs[bbase + 0] = vb.x;
        Bs[bbase + 1] = vb.y;
        Bs[bbase + 2] = vb.z;
        Bs[bbase + 3] = vb.w;

        __syncthreads();
        for (int k = 0; k < 16; k++) {
            int ko = k * 68;
            float a0 = As[ko + ty + 0];
            float a1 = As[ko + ty + 16];
            float a2 = As[ko + ty + 32];
            float a3 = As[ko + ty + 48];
            float b0 = Bs[ko + tx + 0];
            float b1 = Bs[ko + tx + 16];
            float b2 = Bs[ko + tx + 32];
            float b3 = Bs[ko + tx + 48];
            c00 += a0 * b0; c01 += a0 * b1; c02 += a0 * b2; c03 += a0 * b3;
            c10 += a1 * b0; c11 += a1 * b1; c12 += a1 * b2; c13 += a1 * b3;
            c20 += a2 * b0; c21 += a2 * b1; c22 += a2 * b2; c23 += a2 * b3;
            c30 += a3 * b0; c31 += a3 * b1; c32 += a3 * b2; c33 += a3 * b3;
        }
        __syncthreads();
    }
    int r0 = by + ty;
    int col0 = bx + tx;
    C[(r0 +  0) * N + col0 +  0] = c00; C[(r0 +  0) * N + col0 + 16] = c01;
    C[(r0 +  0) * N + col0 + 32] = c02; C[(r0 +  0) * N + col0 + 48] = c03;
    C[(r0 + 16) * N + col0 +  0] = c10; C[(r0 + 16) * N + col0 + 16] = c11;
    C[(r0 + 16) * N + col0 + 32] = c12; C[(r0 + 16) * N + col0 + 48] = c13;
    C[(r0 + 32) * N + col0 +  0] = c20; C[(r0 + 32) * N + col0 + 16] = c21;
    C[(r0 + 32) * N + col0 + 32] = c22; C[(r0 + 32) * N + col0 + 48] = c23;
    C[(r0 + 48) * N + col0 +  0] = c30; C[(r0 + 48) * N + col0 + 16] = c31;
    C[(r0 + 48) * N + col0 + 32] = c32; C[(r0 + 48) * N + col0 + 48] = c33;
}

/*
 * Tuned SGEMM 8x4 (128x64 tile, 16x16 block, 32 accumulators/thread):
 *   - 2.67 FMAs per shared-memory load, coalesced float4 global loads, padded SMEM
 */
__global__ void sgemm_8x4_vec4(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[2112]; /* 16 x 132 */
    __shared__ float Bs[1088]; /* 16 x 68  */
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int tid = ty * 16 + tx;
    int bx = blockIdx.x * 64;
    int by = blockIdx.y * 128;

    const float4 *A4 = (const float4 *)A;
    const float4 *B4 = (const float4 *)B;

    int ar  = tid >> 2;  /* 0..63 */
    int ac4 = tid & 3;   /* 0..3 */
    int br  = tid >> 4;  /* 0..15 */
    int bc4 = tid & 15;  /* 0..15 */

    float c00 = 0.0f, c01 = 0.0f, c02 = 0.0f, c03 = 0.0f;
    float c10 = 0.0f, c11 = 0.0f, c12 = 0.0f, c13 = 0.0f;
    float c20 = 0.0f, c21 = 0.0f, c22 = 0.0f, c23 = 0.0f;
    float c30 = 0.0f, c31 = 0.0f, c32 = 0.0f, c33 = 0.0f;
    float c40 = 0.0f, c41 = 0.0f, c42 = 0.0f, c43 = 0.0f;
    float c50 = 0.0f, c51 = 0.0f, c52 = 0.0f, c53 = 0.0f;
    float c60 = 0.0f, c61 = 0.0f, c62 = 0.0f, c63 = 0.0f;
    float c70 = 0.0f, c71 = 0.0f, c72 = 0.0f, c73 = 0.0f;

    for (int t = 0; t < K; t += 16) {
        int ak = ac4 * 4;
        float4 va0 = A4[((by + ar) * K + t + ak) >> 2];
        As[(ak + 0) * 132 + ar] = va0.x;
        As[(ak + 1) * 132 + ar] = va0.y;
        As[(ak + 2) * 132 + ar] = va0.z;
        As[(ak + 3) * 132 + ar] = va0.w;

        float4 va1 = A4[((by + ar + 64) * K + t + ak) >> 2];
        As[(ak + 0) * 132 + ar + 64] = va1.x;
        As[(ak + 1) * 132 + ar + 64] = va1.y;
        As[(ak + 2) * 132 + ar + 64] = va1.z;
        As[(ak + 3) * 132 + ar + 64] = va1.w;

        float4 vb = B4[((t + br) * N + bx + bc4 * 4) >> 2];
        int bbase = br * 68 + bc4 * 4;
        Bs[bbase + 0] = vb.x;
        Bs[bbase + 1] = vb.y;
        Bs[bbase + 2] = vb.z;
        Bs[bbase + 3] = vb.w;

        __syncthreads();
        for (int k = 0; k < 16; k++) {
            int ao = k * 132 + ty;
            int bo = k * 68 + tx;
            float b0 = Bs[bo + 0];
            float b1 = Bs[bo + 16];
            float b2 = Bs[bo + 32];
            float b3 = Bs[bo + 48];

            float a0 = As[ao + 0];
            float a1 = As[ao + 16];
            float a2 = As[ao + 32];
            float a3 = As[ao + 48];
            c00 += a0 * b0; c01 += a0 * b1; c02 += a0 * b2; c03 += a0 * b3;
            c10 += a1 * b0; c11 += a1 * b1; c12 += a1 * b2; c13 += a1 * b3;
            c20 += a2 * b0; c21 += a2 * b1; c22 += a2 * b2; c23 += a2 * b3;
            c30 += a3 * b0; c31 += a3 * b1; c32 += a3 * b2; c33 += a3 * b3;

            float a4 = As[ao + 64];
            float a5 = As[ao + 80];
            float a6 = As[ao + 96];
            float a7 = As[ao + 112];
            c40 += a4 * b0; c41 += a4 * b1; c42 += a4 * b2; c43 += a4 * b3;
            c50 += a5 * b0; c51 += a5 * b1; c52 += a5 * b2; c53 += a5 * b3;
            c60 += a6 * b0; c61 += a6 * b1; c62 += a6 * b2; c63 += a6 * b3;
            c70 += a7 * b0; c71 += a7 * b1; c72 += a7 * b2; c73 += a7 * b3;
        }
        __syncthreads();
    }
    int r0 = by + ty;
    int col0 = bx + tx;
    C[(r0 +   0) * N + col0 +  0] = c00; C[(r0 +   0) * N + col0 + 16] = c01;
    C[(r0 +   0) * N + col0 + 32] = c02; C[(r0 +   0) * N + col0 + 48] = c03;
    C[(r0 +  16) * N + col0 +  0] = c10; C[(r0 +  16) * N + col0 + 16] = c11;
    C[(r0 +  16) * N + col0 + 32] = c12; C[(r0 +  16) * N + col0 + 48] = c13;
    C[(r0 +  32) * N + col0 +  0] = c20; C[(r0 +  32) * N + col0 + 16] = c21;
    C[(r0 +  32) * N + col0 + 32] = c22; C[(r0 +  32) * N + col0 + 48] = c23;
    C[(r0 +  48) * N + col0 +  0] = c30; C[(r0 +  48) * N + col0 + 16] = c31;
    C[(r0 +  48) * N + col0 + 32] = c32; C[(r0 +  48) * N + col0 + 48] = c33;
    C[(r0 +  64) * N + col0 +  0] = c40; C[(r0 +  64) * N + col0 + 16] = c41;
    C[(r0 +  64) * N + col0 + 32] = c42; C[(r0 +  64) * N + col0 + 48] = c43;
    C[(r0 +  80) * N + col0 +  0] = c50; C[(r0 +  80) * N + col0 + 16] = c51;
    C[(r0 +  80) * N + col0 + 32] = c52; C[(r0 +  80) * N + col0 + 48] = c53;
    C[(r0 +  96) * N + col0 +  0] = c60; C[(r0 +  96) * N + col0 + 16] = c61;
    C[(r0 +  96) * N + col0 + 32] = c62; C[(r0 +  96) * N + col0 + 48] = c63;
    C[(r0 + 112) * N + col0 +  0] = c70; C[(r0 + 112) * N + col0 + 16] = c71;
    C[(r0 + 112) * N + col0 + 32] = c72; C[(r0 + 112) * N + col0 + 48] = c73;
}

/*
 * Tuned SGEMM 8x8 (128x128 tile, 16x16 block, 64 accumulators/thread):
 *   - 4.0 FMAs per shared-memory load, coalesced float4 loads (2 A + 2 B per thread)
 */
__global__ void sgemm_8x8_vec4(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[2112]; /* 16 x 132 */
    __shared__ float Bs[2112]; /* 16 x 132 */
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int tid = ty * 16 + tx;
    int bx = blockIdx.x * 128;
    int by = blockIdx.y * 128;

    const float4 *A4 = (const float4 *)A;
    const float4 *B4 = (const float4 *)B;

    int ar  = tid >> 2;  /* 0..63 */
    int ac4 = tid & 3;   /* 0..3 */
    int br  = tid >> 4;  /* 0..15 */
    int bc4 = tid & 15;  /* 0..15 */

    float c00=0,c01=0,c02=0,c03=0,c04=0,c05=0,c06=0,c07=0;
    float c10=0,c11=0,c12=0,c13=0,c14=0,c15=0,c16=0,c17=0;
    float c20=0,c21=0,c22=0,c23=0,c24=0,c25=0,c26=0,c27=0;
    float c30=0,c31=0,c32=0,c33=0,c34=0,c35=0,c36=0,c37=0;
    float c40=0,c41=0,c42=0,c43=0,c44=0,c45=0,c46=0,c47=0;
    float c50=0,c51=0,c52=0,c53=0,c54=0,c55=0,c56=0,c57=0;
    float c60=0,c61=0,c62=0,c63=0,c64=0,c65=0,c66=0,c67=0;
    float c70=0,c71=0,c72=0,c73=0,c74=0,c75=0,c76=0,c77=0;

    for (int t = 0; t < K; t += 16) {
        int ak = ac4 * 4;
        float4 va0 = A4[((by + ar) * K + t + ak) >> 2];
        As[(ak + 0) * 132 + ar] = va0.x;
        As[(ak + 1) * 132 + ar] = va0.y;
        As[(ak + 2) * 132 + ar] = va0.z;
        As[(ak + 3) * 132 + ar] = va0.w;

        float4 va1 = A4[((by + ar + 64) * K + t + ak) >> 2];
        As[(ak + 0) * 132 + ar + 64] = va1.x;
        As[(ak + 1) * 132 + ar + 64] = va1.y;
        As[(ak + 2) * 132 + ar + 64] = va1.z;
        As[(ak + 3) * 132 + ar + 64] = va1.w;

        float4 vb0 = B4[((t + br) * N + bx + bc4 * 4) >> 2];
        int bb0 = br * 132 + bc4 * 4;
        Bs[bb0 + 0] = vb0.x; Bs[bb0 + 1] = vb0.y; Bs[bb0 + 2] = vb0.z; Bs[bb0 + 3] = vb0.w;

        float4 vb1 = B4[((t + br) * N + bx + 64 + bc4 * 4) >> 2];
        int bb1 = bb0 + 64;
        Bs[bb1 + 0] = vb1.x; Bs[bb1 + 1] = vb1.y; Bs[bb1 + 2] = vb1.z; Bs[bb1 + 3] = vb1.w;

        __syncthreads();
        for (int k = 0; k < 16; k++) {
            int ao = k * 132 + ty;
            int bo = k * 132 + tx;
            float b0 = Bs[bo +   0], b1 = Bs[bo +  16], b2 = Bs[bo +  32], b3 = Bs[bo +  48];
            float b4 = Bs[bo +  64], b5 = Bs[bo +  80], b6 = Bs[bo +  96], b7 = Bs[bo + 112];
            float a0 = As[ao +   0], a1 = As[ao +  16], a2 = As[ao +  32], a3 = As[ao +  48];
            float a4 = As[ao +  64], a5 = As[ao +  80], a6 = As[ao +  96], a7 = As[ao + 112];
            c00+=a0*b0; c01+=a0*b1; c02+=a0*b2; c03+=a0*b3; c04+=a0*b4; c05+=a0*b5; c06+=a0*b6; c07+=a0*b7;
            c10+=a1*b0; c11+=a1*b1; c12+=a1*b2; c13+=a1*b3; c14+=a1*b4; c15+=a1*b5; c16+=a1*b6; c17+=a1*b7;
            c20+=a2*b0; c21+=a2*b1; c22+=a2*b2; c23+=a2*b3; c24+=a2*b4; c25+=a2*b5; c26+=a2*b6; c27+=a2*b7;
            c30+=a3*b0; c31+=a3*b1; c32+=a3*b2; c33+=a3*b3; c34+=a3*b4; c35+=a3*b5; c36+=a3*b6; c37+=a3*b7;
            c40+=a4*b0; c41+=a4*b1; c42+=a4*b2; c43+=a4*b3; c44+=a4*b4; c45+=a4*b5; c46+=a4*b6; c47+=a4*b7;
            c50+=a5*b0; c51+=a5*b1; c52+=a5*b2; c53+=a5*b3; c54+=a5*b4; c55+=a5*b5; c56+=a5*b6; c57+=a5*b7;
            c60+=a6*b0; c61+=a6*b1; c62+=a6*b2; c63+=a6*b3; c64+=a6*b4; c65+=a6*b5; c66+=a6*b6; c67+=a6*b7;
            c70+=a7*b0; c71+=a7*b1; c72+=a7*b2; c73+=a7*b3; c74+=a7*b4; c75+=a7*b5; c76+=a7*b6; c77+=a7*b7;
        }
        __syncthreads();
    }
    int r0 = by + ty;
    int col0 = bx + tx;
    C[(r0 +   0)*N + col0 +   0]=c00; C[(r0 +   0)*N + col0 +  16]=c01; C[(r0 +   0)*N + col0 +  32]=c02; C[(r0 +   0)*N + col0 +  48]=c03;
    C[(r0 +   0)*N + col0 +  64]=c04; C[(r0 +   0)*N + col0 +  80]=c05; C[(r0 +   0)*N + col0 +  96]=c06; C[(r0 +   0)*N + col0 + 112]=c07;
    C[(r0 +  16)*N + col0 +   0]=c10; C[(r0 +  16)*N + col0 +  16]=c11; C[(r0 +  16)*N + col0 +  32]=c12; C[(r0 +  16)*N + col0 +  48]=c13;
    C[(r0 +  16)*N + col0 +  64]=c14; C[(r0 +  16)*N + col0 +  80]=c15; C[(r0 +  16)*N + col0 +  96]=c16; C[(r0 +  16)*N + col0 + 112]=c17;
    C[(r0 +  32)*N + col0 +   0]=c20; C[(r0 +  32)*N + col0 +  16]=c21; C[(r0 +  32)*N + col0 +  32]=c22; C[(r0 +  32)*N + col0 +  48]=c23;
    C[(r0 +  32)*N + col0 +  64]=c24; C[(r0 +  32)*N + col0 +  80]=c25; C[(r0 +  32)*N + col0 +  96]=c26; C[(r0 +  32)*N + col0 + 112]=c27;
    C[(r0 +  48)*N + col0 +   0]=c30; C[(r0 +  48)*N + col0 +  16]=c31; C[(r0 +  48)*N + col0 +  32]=c32; C[(r0 +  48)*N + col0 +  48]=c33;
    C[(r0 +  48)*N + col0 +  64]=c34; C[(r0 +  48)*N + col0 +  80]=c35; C[(r0 +  48)*N + col0 +  96]=c36; C[(r0 +  48)*N + col0 + 112]=c37;
    C[(r0 +  64)*N + col0 +   0]=c40; C[(r0 +  64)*N + col0 +  16]=c41; C[(r0 +  64)*N + col0 +  32]=c42; C[(r0 +  64)*N + col0 +  48]=c43;
    C[(r0 +  64)*N + col0 +  64]=c44; C[(r0 +  64)*N + col0 +  80]=c45; C[(r0 +  64)*N + col0 +  96]=c46; C[(r0 +  64)*N + col0 + 112]=c47;
    C[(r0 +  80)*N + col0 +   0]=c50; C[(r0 +  80)*N + col0 +  16]=c51; C[(r0 +  80)*N + col0 +  32]=c52; C[(r0 +  80)*N + col0 +  48]=c53;
    C[(r0 +  80)*N + col0 +  64]=c54; C[(r0 +  80)*N + col0 +  80]=c55; C[(r0 +  80)*N + col0 +  96]=c56; C[(r0 +  80)*N + col0 + 112]=c57;
    C[(r0 +  96)*N + col0 +   0]=c60; C[(r0 +  96)*N + col0 +  16]=c61; C[(r0 +  96)*N + col0 +  32]=c62; C[(r0 +  96)*N + col0 +  48]=c63;
    C[(r0 +  96)*N + col0 +  64]=c64; C[(r0 +  96)*N + col0 +  80]=c65; C[(r0 +  96)*N + col0 +  96]=c66; C[(r0 +  96)*N + col0 + 112]=c67;
    C[(r0 + 112)*N + col0 +   0]=c70; C[(r0 + 112)*N + col0 +  16]=c71; C[(r0 + 112)*N + col0 +  32]=c72; C[(r0 + 112)*N + col0 +  48]=c73;
    C[(r0 + 112)*N + col0 +  64]=c74; C[(r0 + 112)*N + col0 +  80]=c75; C[(r0 + 112)*N + col0 +  96]=c76; C[(r0 + 112)*N + col0 + 112]=c77;
}

/*
 * Double-Buffered Ping-Pong SGEMM 8x8 (128x128 tile, K-step=8, 16x16 block):
 *   - Fits in 16.9 KB shared memory (2x 8x132 As + 2x 8x132 Bs -> 2 WG/CU on 32 KB SMEM)
 *   - Prefetches next K-tile into registers BEFORE computing 512 FMAs of current tile
 *   - Cuts __syncthreads() barriers in half (1 per K-step) + vectorized float4 C stores!
 */
__global__ void sgemm_8x8_db8(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[2112]; /* 2 x 8 x 132 */
    __shared__ float Bs[2112]; /* 2 x 8 x 132 */
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int tid = ty * 16 + tx;
    int bx = blockIdx.x * 128;
    int by = blockIdx.y * 128;

    const float4 *A4 = (const float4 *)A;
    const float4 *B4 = (const float4 *)B;
    float4 *C4 = (float4 *)C;

    int ar  = tid >> 1;  /* 0..127 */
    int ac4 = tid & 1;   /* 0..1 (ak = 0 or 4) */
    int br  = tid >> 5;  /* 0..7 */
    int bc4 = tid & 31;  /* 0..31 (bc = 0..124 step 4) */

    float c00=0,c01=0,c02=0,c03=0,c04=0,c05=0,c06=0,c07=0;
    float c10=0,c11=0,c12=0,c13=0,c14=0,c15=0,c16=0,c17=0;
    float c20=0,c21=0,c22=0,c23=0,c24=0,c25=0,c26=0,c27=0;
    float c30=0,c31=0,c32=0,c33=0,c34=0,c35=0,c36=0,c37=0;
    float c40=0,c41=0,c42=0,c43=0,c44=0,c45=0,c46=0,c47=0;
    float c50=0,c51=0,c52=0,c53=0,c54=0,c55=0,c56=0,c57=0;
    float c60=0,c61=0,c62=0,c63=0,c64=0,c65=0,c66=0,c67=0;
    float c70=0,c71=0,c72=0,c73=0,c74=0,c75=0,c76=0,c77=0;

    /* Prologue: load tile 0 into ping-pong buffer 0 */
    {
        int ak = ac4 * 4;
        float4 va = A4[((by + ar) * K + ak) >> 2];
        As[(ak + 0) * 132 + ar] = va.x;
        As[(ak + 1) * 132 + ar] = va.y;
        As[(ak + 2) * 132 + ar] = va.z;
        As[(ak + 3) * 132 + ar] = va.w;

        int bc = bc4 * 4;
        float4 vb = B4[(br * N + bx + bc) >> 2];
        int bb = br * 132 + bc;
        Bs[bb + 0] = vb.x; Bs[bb + 1] = vb.y; Bs[bb + 2] = vb.z; Bs[bb + 3] = vb.w;
    }
    __syncthreads();

    int cur_off = 0;
    for (int t = 0; t < K; t += 8) {
        /* Issue next tile global float4 loads BEFORE computing 512 FMAs (latency hiding!) */
        int nt = t + 8;
        float4 nva = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        float4 nvb = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (nt < K) {
            nva = A4[((by + ar) * K + nt + ac4 * 4) >> 2];
            nvb = B4[((nt + br) * N + bx + bc4 * 4) >> 2];
        }

        for (int k = 0; k < 8; k++) {
            int ao = cur_off + k * 132 + ty;
            int bo = cur_off + k * 132 + tx * 4;
            float b0 = Bs[bo +  0], b1 = Bs[bo +  1], b2 = Bs[bo +  2], b3 = Bs[bo +  3];
            float b4 = Bs[bo + 64], b5 = Bs[bo + 65], b6 = Bs[bo + 66], b7 = Bs[bo + 67];
            float a0 = As[ao +   0], a1 = As[ao +  16], a2 = As[ao +  32], a3 = As[ao +  48];
            float a4 = As[ao +  64], a5 = As[ao +  80], a6 = As[ao +  96], a7 = As[ao + 112];
            c00+=a0*b0; c01+=a0*b1; c02+=a0*b2; c03+=a0*b3; c04+=a0*b4; c05+=a0*b5; c06+=a0*b6; c07+=a0*b7;
            c10+=a1*b0; c11+=a1*b1; c12+=a1*b2; c13+=a1*b3; c14+=a1*b4; c15+=a1*b5; c16+=a1*b6; c17+=a1*b7;
            c20+=a2*b0; c21+=a2*b1; c22+=a2*b2; c23+=a2*b3; c24+=a2*b4; c25+=a2*b5; c26+=a2*b6; c27+=a2*b7;
            c30+=a3*b0; c31+=a3*b1; c32+=a3*b2; c33+=a3*b3; c34+=a3*b4; c35+=a3*b5; c36+=a3*b6; c37+=a3*b7;
            c40+=a4*b0; c41+=a4*b1; c42+=a4*b2; c43+=a4*b3; c44+=a4*b4; c45+=a4*b5; c46+=a4*b6; c47+=a4*b7;
            c50+=a5*b0; c51+=a5*b1; c52+=a5*b2; c53+=a5*b3; c54+=a5*b4; c55+=a5*b5; c56+=a5*b6; c57+=a5*b7;
            c60+=a6*b0; c61+=a6*b1; c62+=a6*b2; c63+=a6*b3; c64+=a6*b4; c65+=a6*b5; c66+=a6*b6; c67+=a6*b7;
            c70+=a7*b0; c71+=a7*b1; c72+=a7*b2; c73+=a7*b3; c74+=a7*b4; c75+=a7*b5; c76+=a7*b6; c77+=a7*b7;
        }

        if (nt < K) {
            int nxt_off = 1056 - cur_off;
            int ak = ac4 * 4;
            As[nxt_off + (ak + 0) * 132 + ar] = nva.x;
            As[nxt_off + (ak + 1) * 132 + ar] = nva.y;
            As[nxt_off + (ak + 2) * 132 + ar] = nva.z;
            As[nxt_off + (ak + 3) * 132 + ar] = nva.w;
            int bb = nxt_off + br * 132 + bc4 * 4;
            Bs[bb + 0] = nvb.x; Bs[bb + 1] = nvb.y; Bs[bb + 2] = nvb.z; Bs[bb + 3] = nvb.w;
            __syncthreads();
            cur_off = nxt_off;
        }
    }

    int r0 = by + ty;
    int col4_0 = (bx + tx * 4) >> 2;
    int col4_1 = (bx + 64 + tx * 4) >> 2;
    int n4 = N >> 2;
    C4[(r0 +   0) * n4 + col4_0] = make_float4(c00, c01, c02, c03);
    C4[(r0 +   0) * n4 + col4_1] = make_float4(c04, c05, c06, c07);
    C4[(r0 +  16) * n4 + col4_0] = make_float4(c10, c11, c12, c13);
    C4[(r0 +  16) * n4 + col4_1] = make_float4(c14, c15, c16, c17);
    C4[(r0 +  32) * n4 + col4_0] = make_float4(c20, c21, c22, c23);
    C4[(r0 +  32) * n4 + col4_1] = make_float4(c24, c25, c26, c27);
    C4[(r0 +  48) * n4 + col4_0] = make_float4(c30, c31, c32, c33);
    C4[(r0 +  48) * n4 + col4_1] = make_float4(c34, c35, c36, c37);
    C4[(r0 +  64) * n4 + col4_0] = make_float4(c40, c41, c42, c43);
    C4[(r0 +  64) * n4 + col4_1] = make_float4(c44, c45, c46, c47);
    C4[(r0 +  80) * n4 + col4_0] = make_float4(c50, c51, c52, c53);
    C4[(r0 +  80) * n4 + col4_1] = make_float4(c54, c55, c56, c57);
    C4[(r0 +  96) * n4 + col4_0] = make_float4(c60, c61, c62, c63);
    C4[(r0 +  96) * n4 + col4_1] = make_float4(c64, c65, c66, c67);
    C4[(r0 + 112) * n4 + col4_0] = make_float4(c70, c71, c72, c73);
    C4[(r0 + 112) * n4 + col4_1] = make_float4(c74, c75, c76, c77);
}

/*
 * Swizzled Double-Buffered SGEMM 8x8 (K=8, 16.9 KB SMEM -> 2 WG/CU + 4-wide L2 Swizzle)
 */
__global__ void sgemm_8x8_db8_swz(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[2112]; /* 2 x 8 x 132 */
    __shared__ float Bs[2112]; /* 2 x 8 x 132 */
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int tid = ty * 16 + tx;

    /* 4-column L2 stripe swizzle so concurrent WGs share A & B tiles in GL2 */
    int lin = blockIdx.y * gridDim.x + blockIdx.x;
    int stripe_blks = gridDim.y * 4;
    int stripe = lin / stripe_blks;
    int rem = lin - stripe * stripe_blks;
    int bx = (stripe * 4 + (rem & 3)) * 128;
    int by = (rem >> 2) * 128;

    const float4 *A4 = (const float4 *)A;
    const float4 *B4 = (const float4 *)B;
    float4 *C4 = (float4 *)C;

    int ar  = tid >> 1;
    int ac4 = tid & 1;
    int br  = tid >> 5;
    int bc4 = tid & 31;

    float c00=0,c01=0,c02=0,c03=0,c04=0,c05=0,c06=0,c07=0;
    float c10=0,c11=0,c12=0,c13=0,c14=0,c15=0,c16=0,c17=0;
    float c20=0,c21=0,c22=0,c23=0,c24=0,c25=0,c26=0,c27=0;
    float c30=0,c31=0,c32=0,c33=0,c34=0,c35=0,c36=0,c37=0;
    float c40=0,c41=0,c42=0,c43=0,c44=0,c45=0,c46=0,c47=0;
    float c50=0,c51=0,c52=0,c53=0,c54=0,c55=0,c56=0,c57=0;
    float c60=0,c61=0,c62=0,c63=0,c64=0,c65=0,c66=0,c67=0;
    float c70=0,c71=0,c72=0,c73=0,c74=0,c75=0,c76=0,c77=0;

    {
        int ak = ac4 * 4;
        float4 va = A4[((by + ar) * K + ak) >> 2];
        As[(ak + 0) * 132 + ar] = va.x; As[(ak + 1) * 132 + ar] = va.y;
        As[(ak + 2) * 132 + ar] = va.z; As[(ak + 3) * 132 + ar] = va.w;
        int bc = bc4 * 4;
        float4 vb = B4[(br * N + bx + bc) >> 2];
        int bb = br * 132 + bc;
        Bs[bb + 0] = vb.x; Bs[bb + 1] = vb.y; Bs[bb + 2] = vb.z; Bs[bb + 3] = vb.w;
    }
    __syncthreads();

    int cur_off = 0;
    for (int t = 0; t < K; t += 8) {
        int nt = t + 8;
        float4 nva = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        float4 nvb = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (nt < K) {
            nva = A4[((by + ar) * K + nt + ac4 * 4) >> 2];
            nvb = B4[((nt + br) * N + bx + bc4 * 4) >> 2];
        }
        for (int k = 0; k < 8; k++) {
            int ao = cur_off + k * 132 + ty;
            int bo = cur_off + k * 132 + tx * 4;
            float b0 = Bs[bo +  0], b1 = Bs[bo +  1], b2 = Bs[bo +  2], b3 = Bs[bo +  3];
            float b4 = Bs[bo + 64], b5 = Bs[bo + 65], b6 = Bs[bo + 66], b7 = Bs[bo + 67];
            float a0 = As[ao +   0], a1 = As[ao +  16], a2 = As[ao +  32], a3 = As[ao +  48];
            float a4 = As[ao +  64], a5 = As[ao +  80], a6 = As[ao +  96], a7 = As[ao + 112];
            c00+=a0*b0; c01+=a0*b1; c02+=a0*b2; c03+=a0*b3; c04+=a0*b4; c05+=a0*b5; c06+=a0*b6; c07+=a0*b7;
            c10+=a1*b0; c11+=a1*b1; c12+=a1*b2; c13+=a1*b3; c14+=a1*b4; c15+=a1*b5; c16+=a1*b6; c17+=a1*b7;
            c20+=a2*b0; c21+=a2*b1; c22+=a2*b2; c23+=a2*b3; c24+=a2*b4; c25+=a2*b5; c26+=a2*b6; c27+=a2*b7;
            c30+=a3*b0; c31+=a3*b1; c32+=a3*b2; c33+=a3*b3; c34+=a3*b4; c35+=a3*b5; c36+=a3*b6; c37+=a3*b7;
            c40+=a4*b0; c41+=a4*b1; c42+=a4*b2; c43+=a4*b3; c44+=a4*b4; c45+=a4*b5; c46+=a4*b6; c47+=a4*b7;
            c50+=a5*b0; c51+=a5*b1; c52+=a5*b2; c53+=a5*b3; c54+=a5*b4; c55+=a5*b5; c56+=a5*b6; c57+=a5*b7;
            c60+=a6*b0; c61+=a6*b1; c62+=a6*b2; c63+=a6*b3; c64+=a6*b4; c65+=a6*b5; c66+=a6*b6; c67+=a6*b7;
            c70+=a7*b0; c71+=a7*b1; c72+=a7*b2; c73+=a7*b3; c74+=a7*b4; c75+=a7*b5; c76+=a7*b6; c77+=a7*b7;
        }
        if (nt < K) {
            int nxt_off = 1056 - cur_off;
            int ak = ac4 * 4;
            As[nxt_off + (ak + 0) * 132 + ar] = nva.x; As[nxt_off + (ak + 1) * 132 + ar] = nva.y;
            As[nxt_off + (ak + 2) * 132 + ar] = nva.z; As[nxt_off + (ak + 3) * 132 + ar] = nva.w;
            int bb = nxt_off + br * 132 + bc4 * 4;
            Bs[bb + 0] = nvb.x; Bs[bb + 1] = nvb.y; Bs[bb + 2] = nvb.z; Bs[bb + 3] = nvb.w;
            __syncthreads();
            cur_off = nxt_off;
        }
    }
    int r0 = by + ty;
    int col4_0 = (bx + tx * 4) >> 2;
    int col4_1 = (bx + 64 + tx * 4) >> 2;
    int n4 = N >> 2;
    C4[(r0 +   0) * n4 + col4_0] = make_float4(c00, c01, c02, c03);
    C4[(r0 +   0) * n4 + col4_1] = make_float4(c04, c05, c06, c07);
    C4[(r0 +  16) * n4 + col4_0] = make_float4(c10, c11, c12, c13);
    C4[(r0 +  16) * n4 + col4_1] = make_float4(c14, c15, c16, c17);
    C4[(r0 +  32) * n4 + col4_0] = make_float4(c20, c21, c22, c23);
    C4[(r0 +  32) * n4 + col4_1] = make_float4(c24, c25, c26, c27);
    C4[(r0 +  48) * n4 + col4_0] = make_float4(c30, c31, c32, c33);
    C4[(r0 +  48) * n4 + col4_1] = make_float4(c34, c35, c36, c37);
    C4[(r0 +  64) * n4 + col4_0] = make_float4(c40, c41, c42, c43);
    C4[(r0 +  64) * n4 + col4_1] = make_float4(c44, c45, c46, c47);
    C4[(r0 +  80) * n4 + col4_0] = make_float4(c50, c51, c52, c53);
    C4[(r0 +  80) * n4 + col4_1] = make_float4(c54, c55, c56, c57);
    C4[(r0 +  96) * n4 + col4_0] = make_float4(c60, c61, c62, c63);
    C4[(r0 +  96) * n4 + col4_1] = make_float4(c64, c65, c66, c67);
    C4[(r0 + 112) * n4 + col4_0] = make_float4(c70, c71, c72, c73);
    C4[(r0 + 112) * n4 + col4_1] = make_float4(c74, c75, c76, c77);
}

/*
 * Double-Buffered K=16 SGEMM 8x8 + 4-wide L2 Swizzle (exact 32,768 B SMEM):
 *   - Cuts __syncthreads() in half vs db8 (128 barriers total for K=2048!)
 *   - 1024 FMAs/thread overlap 4 prefetched float4 global loads + float4 C stores
 */
__global__ void sgemm_8x8_db16_swz(const float *A, const float *B, float *C, int M, int N, int K)
{
    __shared__ float As[4096]; /* 2 x 16 x 128 = 16,384 B */
    __shared__ float Bs[4096]; /* 2 x 16 x 128 = 16,384 B (total 32,768 B exact) */
    int tx = threadIdx.x;
    int ty = threadIdx.y;
    int tid = ty * 16 + tx;

    int lin = blockIdx.y * gridDim.x + blockIdx.x;
    int stripe_blks = gridDim.y * 4;
    int stripe = lin / stripe_blks;
    int rem = lin - stripe * stripe_blks;
    int bx = (stripe * 4 + (rem & 3)) * 128;
    int by = (rem >> 2) * 128;

    const float4 *A4 = (const float4 *)A;
    const float4 *B4 = (const float4 *)B;
    float4 *C4 = (float4 *)C;

    int ar  = tid >> 2; /* 0..63 */
    int ac4 = tid & 3;  /* 0..3 (ak = 0,4,8,12) */
    int br  = tid >> 4; /* 0..15 */
    int bc4 = tid & 15; /* 0..15 (bc = 0..60 step 4) */

    float c00=0,c01=0,c02=0,c03=0,c04=0,c05=0,c06=0,c07=0;
    float c10=0,c11=0,c12=0,c13=0,c14=0,c15=0,c16=0,c17=0;
    float c20=0,c21=0,c22=0,c23=0,c24=0,c25=0,c26=0,c27=0;
    float c30=0,c31=0,c32=0,c33=0,c34=0,c35=0,c36=0,c37=0;
    float c40=0,c41=0,c42=0,c43=0,c44=0,c45=0,c46=0,c47=0;
    float c50=0,c51=0,c52=0,c53=0,c54=0,c55=0,c56=0,c57=0;
    float c60=0,c61=0,c62=0,c63=0,c64=0,c65=0,c66=0,c67=0;
    float c70=0,c71=0,c72=0,c73=0,c74=0,c75=0,c76=0,c77=0;

    {
        int ak = ac4 * 4;
        float4 va0 = A4[((by + ar) * K + ak) >> 2];
        float4 va1 = A4[((by + ar + 64) * K + ak) >> 2];
        As[(ak + 0) * 128 + ar] = va0.x;      As[(ak + 1) * 128 + ar] = va0.y;
        As[(ak + 2) * 128 + ar] = va0.z;      As[(ak + 3) * 128 + ar] = va0.w;
        As[(ak + 0) * 128 + ar + 64] = va1.x; As[(ak + 1) * 128 + ar + 64] = va1.y;
        As[(ak + 2) * 128 + ar + 64] = va1.z; As[(ak + 3) * 128 + ar + 64] = va1.w;

        int bc = bc4 * 4;
        float4 vb0 = B4[(br * N + bx + bc) >> 2];
        float4 vb1 = B4[(br * N + bx + 64 + bc) >> 2];
        int bb = br * 128 + bc;
        Bs[bb +  0] = vb0.x; Bs[bb +  1] = vb0.y; Bs[bb +  2] = vb0.z; Bs[bb +  3] = vb0.w;
        Bs[bb + 64] = vb1.x; Bs[bb + 65] = vb1.y; Bs[bb + 66] = vb1.z; Bs[bb + 67] = vb1.w;
    }
    __syncthreads();

    int cur_off = 0;
    for (int t = 0; t < K; t += 16) {
        int nt = t + 16;
        float4 nva0 = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        float4 nva1 = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        float4 nvb0 = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        float4 nvb1 = make_float4(0.0f, 0.0f, 0.0f, 0.0f);
        if (nt < K) {
            int ak = ac4 * 4;
            nva0 = A4[((by + ar) * K + nt + ak) >> 2];
            nva1 = A4[((by + ar + 64) * K + nt + ak) >> 2];
            int bc = bc4 * 4;
            nvb0 = B4[((nt + br) * N + bx + bc) >> 2];
            nvb1 = B4[((nt + br) * N + bx + 64 + bc) >> 2];
        }

        for (int k = 0; k < 16; k++) {
            int ao = cur_off + k * 128 + ty;
            int bo = cur_off + k * 128 + tx * 4;
            float b0 = Bs[bo +  0], b1 = Bs[bo +  1], b2 = Bs[bo +  2], b3 = Bs[bo +  3];
            float b4 = Bs[bo + 64], b5 = Bs[bo + 65], b6 = Bs[bo + 66], b7 = Bs[bo + 67];
            float a0 = As[ao +   0], a1 = As[ao +  16], a2 = As[ao +  32], a3 = As[ao +  48];
            float a4 = As[ao +  64], a5 = As[ao +  80], a6 = As[ao +  96], a7 = As[ao + 112];
            c00+=a0*b0; c01+=a0*b1; c02+=a0*b2; c03+=a0*b3; c04+=a0*b4; c05+=a0*b5; c06+=a0*b6; c07+=a0*b7;
            c10+=a1*b0; c11+=a1*b1; c12+=a1*b2; c13+=a1*b3; c14+=a1*b4; c15+=a1*b5; c16+=a1*b6; c17+=a1*b7;
            c20+=a2*b0; c21+=a2*b1; c22+=a2*b2; c23+=a2*b3; c24+=a2*b4; c25+=a2*b5; c26+=a2*b6; c27+=a2*b7;
            c30+=a3*b0; c31+=a3*b1; c32+=a3*b2; c33+=a3*b3; c34+=a3*b4; c35+=a3*b5; c36+=a3*b6; c37+=a3*b7;
            c40+=a4*b0; c41+=a4*b1; c42+=a4*b2; c43+=a4*b3; c44+=a4*b4; c45+=a4*b5; c46+=a4*b6; c47+=a4*b7;
            c50+=a5*b0; c51+=a5*b1; c52+=a5*b2; c53+=a5*b3; c54+=a5*b4; c55+=a5*b5; c56+=a5*b6; c57+=a5*b7;
            c60+=a6*b0; c61+=a6*b1; c62+=a6*b2; c63+=a6*b3; c64+=a6*b4; c65+=a6*b5; c66+=a6*b6; c67+=a6*b7;
            c70+=a7*b0; c71+=a7*b1; c72+=a7*b2; c73+=a7*b3; c74+=a7*b4; c75+=a7*b5; c76+=a7*b6; c77+=a7*b7;
        }

        if (nt < K) {
            int nxt_off = 2048 - cur_off;
            int ak = ac4 * 4;
            As[nxt_off + (ak + 0) * 128 + ar]      = nva0.x; As[nxt_off + (ak + 1) * 128 + ar]      = nva0.y;
            As[nxt_off + (ak + 2) * 128 + ar]      = nva0.z; As[nxt_off + (ak + 3) * 128 + ar]      = nva0.w;
            As[nxt_off + (ak + 0) * 128 + ar + 64] = nva1.x; As[nxt_off + (ak + 1) * 128 + ar + 64] = nva1.y;
            As[nxt_off + (ak + 2) * 128 + ar + 64] = nva1.z; As[nxt_off + (ak + 3) * 128 + ar + 64] = nva1.w;
            int bb = nxt_off + br * 128 + bc4 * 4;
            Bs[bb +  0] = nvb0.x; Bs[bb +  1] = nvb0.y; Bs[bb +  2] = nvb0.z; Bs[bb +  3] = nvb0.w;
            Bs[bb + 64] = nvb1.x; Bs[bb + 65] = nvb1.y; Bs[bb + 66] = nvb1.z; Bs[bb + 67] = nvb1.w;
            __syncthreads();
            cur_off = nxt_off;
        }
    }

    int r0 = by + ty;
    int col4_0 = (bx + tx * 4) >> 2;
    int col4_1 = (bx + 64 + tx * 4) >> 2;
    int n4 = N >> 2;
    C4[(r0 +   0) * n4 + col4_0] = make_float4(c00, c01, c02, c03);
    C4[(r0 +   0) * n4 + col4_1] = make_float4(c04, c05, c06, c07);
    C4[(r0 +  16) * n4 + col4_0] = make_float4(c10, c11, c12, c13);
    C4[(r0 +  16) * n4 + col4_1] = make_float4(c14, c15, c16, c17);
    C4[(r0 +  32) * n4 + col4_0] = make_float4(c20, c21, c22, c23);
    C4[(r0 +  32) * n4 + col4_1] = make_float4(c24, c25, c26, c27);
    C4[(r0 +  48) * n4 + col4_0] = make_float4(c30, c31, c32, c33);
    C4[(r0 +  48) * n4 + col4_1] = make_float4(c34, c35, c36, c37);
    C4[(r0 +  64) * n4 + col4_0] = make_float4(c40, c41, c42, c43);
    C4[(r0 +  64) * n4 + col4_1] = make_float4(c44, c45, c46, c47);
    C4[(r0 +  80) * n4 + col4_0] = make_float4(c50, c51, c52, c53);
    C4[(r0 +  80) * n4 + col4_1] = make_float4(c54, c55, c56, c57);
    C4[(r0 +  96) * n4 + col4_0] = make_float4(c60, c61, c62, c63);
    C4[(r0 +  96) * n4 + col4_1] = make_float4(c64, c65, c66, c67);
    C4[(r0 + 112) * n4 + col4_0] = make_float4(c70, c71, c72, c73);
    C4[(r0 + 112) * n4 + col4_1] = make_float4(c74, c75, c76, c77);
}

__global__ void noop_kernel(float *out, int val)
{
    if (blockIdx.x == 0 && threadIdx.x == 0) {
        out[0] = (float)val;
    }
}

static float host_fp16_to_f32(uint16_t h)
{
    uint32_t exp = (h >> 10) & 31u;
    uint32_t frac = h & 1023u;
    uint32_t sign = (uint32_t)(h & 32768u) << 16;
    uint32_t u;
    if (exp == 0) {
        return (sign ? -1.0f : 1.0f) * (float)frac * 5.9604644775390625e-8f;
    } else if (exp == 31) {
        u = sign | 0x7f800000u | (frac << 13);
    } else {
        u = sign | ((exp + 112u) << 23) | (frac << 13);
    }
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

int main(void)
{
    cudaDeviceProp prop;
    if (cudaGetDeviceProperties(&prop, 0) != cudaSuccess) {
        fprintf(stderr, "Failed to initialize GPU\n");
        return 1;
    }
    printf("=== CUDA Compute & Memory Benchmark: %s (warpSize=%d) ===\n", prop.name, prop.warpSize);

    cudaStream_t stream = nullptr;
    cudaStreamCreate(&stream);

    /* Optional ~350 ms sustained warmup to trigger LsDRM Auto Boost (1836 -> 1998 MHz) */
    if (getenv("KUDA_WARMUP_AUTO")) {
        const int WN = 262144;
        float *di = nullptr, *dout = nullptr;
        cudaMalloc(&di, (size_t)WN * sizeof(float));
        cudaMalloc(&dout, (size_t)WN * sizeof(float));
        float mul = 0.99999f, add = 0.00001f;
        double wt0 = now_ms();
        while (now_ms() - wt0 < 350.0) {
            for (int r = 0; r < 20; r++)
                fp32_fma_peak<<<WN / 256, 256, 0, stream>>>(di, dout, mul, add, 1024, WN);
            cudaStreamSynchronize(stream);
        }
        printf("[AUTO ] Sustained GPU warmup complete (%.0f ms)\n", now_ms() - wt0);
        cudaFree(di);
        cudaFree(dout);
    }

    /* 1. PCIe H2D / D2H + 2. GDDR6 Bandwidth (64 MB buffers) */
    {
        const int N = 16 * 1024 * 1024; /* 64 MB */
        const size_t bytes = (size_t)N * sizeof(float);
        float *hbuf = (float *)malloc(bytes);
        for (int i = 0; i < N; i++) hbuf[i] = (float)(i & 255) * 0.01f;

        float *da = nullptr, *db = nullptr, *dc = nullptr;
        cudaMalloc(&da, bytes);
        cudaMalloc(&db, bytes);
        cudaMalloc(&dc, bytes);

        /* Warmup + H2D (now reuses persistent staging pool!) */
        cudaMemcpy(da, hbuf, bytes, cudaMemcpyHostToDevice);
        double t0 = now_ms();
        for (int i = 0; i < 8; i++) cudaMemcpy(da, hbuf, bytes, cudaMemcpyHostToDevice);
        double h2d_ms = (now_ms() - t0) / 8.0;
        printf("[PCIe ] H2D 64 MB (pooled)       : %6.2f ms  | %6.2f GB/s\n",
               h2d_ms, ((double)bytes / 1e9) / (h2d_ms / 1e3));

        /* D2H */
        cudaMemcpy(hbuf, da, bytes, cudaMemcpyDeviceToHost);
        t0 = now_ms();
        for (int i = 0; i < 8; i++) cudaMemcpy(hbuf, da, bytes, cudaMemcpyDeviceToHost);
        double d2h_ms = (now_ms() - t0) / 8.0;
        printf("[PCIe ] D2H 64 MB (pooled)       : %6.2f ms  | %6.2f GB/s\n",
               d2h_ms, ((double)bytes / 1e9) / (d2h_ms / 1e3));

        cudaMemcpy(db, hbuf, bytes, cudaMemcpyHostToDevice);

        /* float4 copy: 128 MB RW */
        const int N4 = N / 4;
        const int iters = 20;
        bw_copy_f4<<<(N4 + 255) / 256, 256, 0, stream>>>(da, dc, N4);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int i = 0; i < iters; i++)
            bw_copy_f4<<<(N4 + 255) / 256, 256, 0, stream>>>(da, dc, N4);
        cudaStreamSynchronize(stream);
        double ms = (now_ms() - t0) / iters;
        printf("[VRAM ] float4 Copy (128 MB RW)  : %6.3f ms  | %6.1f GB/s\n",
               ms, ((double)(2 * bytes) / 1e9) / (ms / 1e3));

        /* scalar STREAM triad: 192 MB RW */
        float alpha = 2.0f;
        bw_triad_f1<<<(N + 255) / 256, 256, 0, stream>>>(da, db, dc, alpha, N);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int i = 0; i < iters; i++)
            bw_triad_f1<<<(N + 255) / 256, 256, 0, stream>>>(da, db, dc, alpha, N);
        cudaStreamSynchronize(stream);
        ms = (now_ms() - t0) / iters;
        printf("[VRAM ] float1 Triad (192 MB RW) : %6.3f ms  | %6.1f GB/s\n",
               ms, ((double)(3 * bytes) / 1e9) / (ms / 1e3));

        cudaFree(da); cudaFree(db); cudaFree(dc);
        free(hbuf);
    }

    /* 3. Peak FP32 ALU FMA TFLOPS (verify linear scaling: inner=512 vs 1024) */
    {
        const int N = 262144; /* 1024 blocks x 256 threads */
        const int runs = 10;
        float *hi = (float *)malloc((size_t)N * sizeof(float));
        float *ho = (float *)malloc((size_t)N * sizeof(float));
        for (int i = 0; i < N; i++) hi[i] = 0.5f + (float)(i & 15) * 0.01f;
        float *di = nullptr, *dout = nullptr;
        cudaMalloc(&di, (size_t)N * sizeof(float));
        cudaMalloc(&dout, (size_t)N * sizeof(float));
        cudaMemcpy(di, hi, (size_t)N * sizeof(float), cudaMemcpyHostToDevice);

        float mul = 0.99999f, add = 0.00001f;
        for (int pass = 0; pass < 2; pass++) {
            int inner = (pass == 0) ? 512 : 1024;
            fp32_fma_peak<<<N / 256, 256, 0, stream>>>(di, dout, mul, add, inner, N);
            cudaStreamSynchronize(stream);
            double t0 = now_ms();
            for (int r = 0; r < runs; r++)
                fp32_fma_peak<<<N / 256, 256, 0, stream>>>(di, dout, mul, add, inner, N);
            cudaStreamSynchronize(stream);
            double ms = (now_ms() - t0) / runs;
            cudaMemcpy(ho, dout, 16 * sizeof(float), cudaMemcpyDeviceToHost);

            double flops = (double)N * (double)inner * 64.0;
            double tflops = (flops / 1e12) / (ms / 1e3);
            printf("[ALU  ] FP32 FMA Peak (%5.2f GF) : %6.3f ms  | %6.2f TFLOPS  (out[0]=%.4f)\n",
                   flops / 1e9, ms, tflops, ho[0]);
        }

        cudaFree(di); cudaFree(dout);
        free(hi); free(ho);
    }

    /* 4. Tuned Warp-32 GGUF Q8_0 GEMV 4096x4096 (17.83 MB/op) */
    {
        const int N = 4096, K = 4096, nb = K / 32;
        const size_t wbytes = (size_t)N * nb * 34;
        uint8_t *hW = (uint8_t *)malloc(wbytes);
        float *hx = (float *)malloc((size_t)K * sizeof(float));
        float *hy = (float *)malloc((size_t)N * sizeof(float));
        const uint16_t scales[4] = { 0x2c00, 0x2e00, 0x3000, 0x3200 }; /* ~0.0625..0.1875 */
        for (int r = 0; r < N; r++) {
            for (int b = 0; b < nb; b++) {
                uint8_t *blk = hW + ((size_t)r * nb + b) * 34;
                uint16_t sc = scales[(r + b) & 3];
                blk[0] = (uint8_t)(sc & 0xff);
                blk[1] = (uint8_t)(sc >> 8);
                for (int q = 0; q < 32; q++) {
                    int8_t v = (int8_t)(((r * 7 + b * 13 + q * 5) & 255) - 128);
                    blk[2 + q] = (uint8_t)v;
                }
            }
        }
        for (int i = 0; i < K; i++) hx[i] = sinf(i * 0.017f) * 0.25f;

        /* CPU reference for spot-check rows 0, 123, 4095 */
        int check_rows[3] = { 0, 123, 4095 };
        float ref_y[3] = { 0, 0, 0 };
        for (int ci = 0; ci < 3; ci++) {
            int r = check_rows[ci];
            double acc = 0.0;
            for (int b = 0; b < nb; b++) {
                const uint8_t *blk = hW + ((size_t)r * nb + b) * 34;
                uint16_t sc = (uint16_t)(blk[0] | (blk[1] << 8));
                float d = host_fp16_to_f32(sc);
                const int8_t *q = (const int8_t *)(blk + 2);
                double dot = 0.0;
                for (int j = 0; j < 32; j++) dot += (double)q[j] * (double)hx[b * 32 + j];
                acc += (double)d * dot;
            }
            ref_y[ci] = (float)acc;
        }

        uint8_t *dW = nullptr;
        float *dx = nullptr, *dy = nullptr;
        cudaMalloc(&dW, wbytes);
        cudaMalloc(&dx, (size_t)K * sizeof(float));
        cudaMalloc(&dy, (size_t)N * sizeof(float));
        cudaMemcpy(dW, hW, wbytes, cudaMemcpyHostToDevice);
        cudaMemcpy(dx, hx, (size_t)K * sizeof(float), cudaMemcpyHostToDevice);

        const int iters = 30;
        const int blocks = (N + 3) / 4; /* 4 warps/block = 128 threads/block */
        q8_0_gemv_warp32<<<blocks, 128, 0, stream>>>(dW, dx, dy, N, K);
        cudaStreamSynchronize(stream);
        double t0 = now_ms();
        for (int i = 0; i < iters; i++)
            q8_0_gemv_warp32<<<blocks, 128, 0, stream>>>(dW, dx, dy, N, K);
        cudaStreamSynchronize(stream);
        double ms = (now_ms() - t0) / iters;
        cudaMemcpy(hy, dy, (size_t)N * sizeof(float), cudaMemcpyDeviceToHost);

        float max_err = 0.0f;
        for (int ci = 0; ci < 3; ci++) {
            float e = fabsf(hy[check_rows[ci]] - ref_y[ci]);
            if (e > max_err) max_err = e;
        }
        double gbps = ((double)(wbytes + (size_t)(K + N) * 4) / 1e9) / (ms / 1e3);
        double gflops = (2.0 * (double)N * (double)K / 1e9) / (ms / 1e3);
        printf("[LLM  ] Q8_0 GEMV warp32 4096^2  : %6.3f ms  | %6.1f GB/s | %5.1f GF err=%.1e\n",
               ms, gbps, gflops, max_err);

        /* 4b. Packed uint32 Q8_0 x Q8_1 (pure CUDA compiled by kudacc-cc!) */
        {
            const size_t w36_bytes = (size_t)N * nb * 36;
            uint32_t *hW36 = (uint32_t *)calloc(1, w36_bytes);
            int8_t *hxq = (int8_t *)malloc((size_t)K);
            float *hxs = (float *)malloc((size_t)nb * sizeof(float));
            for (int r = 0; r < N; r++) {
                for (int b = 0; b < nb; b++) {
                    const uint8_t *src = hW + ((size_t)r * nb + b) * 34;
                    uint8_t *dst = (uint8_t *)hW36 + ((size_t)r * nb + b) * 36;
                    dst[0] = src[0]; dst[1] = src[1];
                    memcpy(dst + 4, src + 2, 32);
                }
            }
            float ref_q81[3] = { 0, 0, 0 };
            for (int b = 0; b < nb; b++) {
                hxs[b] = 0.01f * (1.0f + (float)(b & 3));
                for (int j = 0; j < 32; j++) hxq[b * 32 + j] = (int8_t)(((b * 11 + j * 9) & 127) - 64);
            }
            for (int ci = 0; ci < 3; ci++) {
                int r = check_rows[ci]; double acc = 0.0;
                for (int b = 0; b < nb; b++) {
                    const uint8_t *blk = hW + ((size_t)r * nb + b) * 34;
                    float d = host_fp16_to_f32((uint16_t)(blk[0] | (blk[1] << 8))) * hxs[b];
                    const int8_t *qw = (const int8_t *)(blk + 2);
                    int dot = 0;
                    for (int j = 0; j < 32; j++) dot += (int)qw[j] * (int)hxq[b * 32 + j];
                    acc += (double)d * (double)dot;
                }
                ref_q81[ci] = (float)acc;
            }
            uint32_t *dW36 = nullptr, *dxq = nullptr;
            float *dxs = nullptr;
            cudaMalloc(&dW36, w36_bytes);
            cudaMalloc(&dxq, (size_t)K);
            cudaMalloc(&dxs, (size_t)nb * sizeof(float));
            cudaMemcpy(dW36, hW36, w36_bytes, cudaMemcpyHostToDevice);
            cudaMemcpy(dxq, hxq, (size_t)K, cudaMemcpyHostToDevice);
            cudaMemcpy(dxs, hxs, (size_t)nb * sizeof(float), cudaMemcpyHostToDevice);

            q8_0_q8_1_gemv_packed<<<blocks, 128, 0, stream>>>(dW36, dxq, dxs, dy, N, K);
            cudaStreamSynchronize(stream);
            double tp0 = now_ms();
            for (int i = 0; i < iters; i++)
                q8_0_q8_1_gemv_packed<<<blocks, 128, 0, stream>>>(dW36, dxq, dxs, dy, N, K);
            cudaStreamSynchronize(stream);
            double msp = (now_ms() - tp0) / iters;
            cudaMemcpy(hy, dy, (size_t)N * sizeof(float), cudaMemcpyDeviceToHost);
            float perr = 0.0f;
            for (int ci = 0; ci < 3; ci++) {
                float e = fabsf(hy[check_rows[ci]] - ref_q81[ci]);
                if (e > perr) perr = e;
            }
            double pgbps = ((double)(w36_bytes + (size_t)K + (size_t)(nb + N) * 4) / 1e9) / (msp / 1e3);
            double pgf = (2.0 * (double)N * (double)K / 1e9) / (msp / 1e3);
            printf("[LLM  ] Q8_0xQ8_1 packed 4096^2  : %6.3f ms  | %6.1f GB/s | %5.1f GF err=%.1e\n",
                   msp, pgbps, pgf, perr);

            cudaFree(dW36); cudaFree(dxq); cudaFree(dxs);
            free(hW36); free(hxq); free(hxs);
        }

        /* 4c. Packed 32-bit GGUF Q4_K GEMV 4096x4096 (exact 144B disk layout, 9.44 MB/op) */
        {
            const int nb4 = K / 256;
            const size_t w4_bytes = (size_t)N * nb4 * 144;
            uint8_t *hW4 = (uint8_t *)malloc(w4_bytes);
            for (int r = 0; r < N; r++) {
                for (int b = 0; b < nb4; b++) {
                    uint8_t *blk = hW4 + ((size_t)r * nb4 + b) * 144;
                    uint16_t d = scales[(r + b) & 3];
                    uint16_t dm = scales[(r + b + 1) & 3];
                    blk[0] = (uint8_t)(d & 0xff);  blk[1] = (uint8_t)(d >> 8);
                    blk[2] = (uint8_t)(dm & 0xff); blk[3] = (uint8_t)(dm >> 8);
                    for (int s = 0; s < 12; s++) blk[4 + s] = (uint8_t)((r * 5 + b * 7 + s * 11) & 0xff);
                    for (int q = 0; q < 128; q++) blk[16 + q] = (uint8_t)((r * 13 + b * 3 + q * 9) & 0xff);
                }
            }
            float ref_q4k[3] = { 0, 0, 0 };
            for (int ci = 0; ci < 3; ci++) {
                int r = check_rows[ci]; double acc = 0.0;
                for (int b = 0; b < nb4; b++) {
                    const uint8_t *blk = hW4 + ((size_t)r * nb4 + b) * 144;
                    float d = host_fp16_to_f32((uint16_t)(blk[0] | (blk[1] << 8)));
                    float dm = host_fp16_to_f32((uint16_t)(blk[2] | (blk[3] << 8)));
                    const uint8_t *sc = blk + 4;
                    const uint8_t *qs = blk + 16;
                    for (int j = 0; j < 8; j++) {
                        uint32_t su, mu;
                        if (j < 4) { su = sc[j] & 63u; mu = sc[j + 4] & 63u; }
                        else {
                            su = (sc[j + 4] & 15u) | ((sc[j - 4] >> 6) << 4);
                            mu = (sc[j + 4] >> 4)  | ((sc[j]     >> 6) << 4);
                        }
                        const uint8_t *qp = qs + (j / 2) * 32;
                        for (int l = 0; l < 32; l++) {
                            uint32_t qv = (j & 1) ? (qp[l] >> 4) : (qp[l] & 15u);
                            acc += ((double)(d * (float)su) * (double)qv - (double)(dm * (float)mu))
                                 * (double)hx[b * 256 + j * 32 + l];
                        }
                    }
                }
                ref_q4k[ci] = (float)acc;
            }
            uint32_t *dW4 = nullptr;
            cudaMalloc(&dW4, w4_bytes);
            cudaMemcpy(dW4, hW4, w4_bytes, cudaMemcpyHostToDevice);

            q4k_gemv_packed<<<blocks, 128, 0, stream>>>(dW4, dx, dy, N, K);
            cudaStreamSynchronize(stream);
            double t40 = now_ms();
            for (int i = 0; i < iters; i++)
                q4k_gemv_packed<<<blocks, 128, 0, stream>>>(dW4, dx, dy, N, K);
            cudaStreamSynchronize(stream);
            double ms4 = (now_ms() - t40) / iters;
            cudaMemcpy(hy, dy, (size_t)N * sizeof(float), cudaMemcpyDeviceToHost);
            float err4 = 0.0f;
            for (int ci = 0; ci < 3; ci++) {
                float e = fabsf(hy[check_rows[ci]] - ref_q4k[ci]);
                if (e > err4) err4 = e;
            }
            double gbps4 = ((double)(w4_bytes + (size_t)(K + N) * 4) / 1e9) / (ms4 / 1e3);
            double gf4   = (2.0 * (double)N * (double)K / 1e9) / (ms4 / 1e3);
            printf("[LLM  ] Q4_K GEMV packed 4096^2  : %6.3f ms  | %6.1f GB/s | %5.1f GF err=%.1e\n",
                   ms4, gbps4, gf4, err4);

            cudaFree(dW4);
            free(hW4);
        }

        cudaFree(dW); cudaFree(dx); cudaFree(dy);
        free(hW); free(hx); free(hy);
    }

    /* 5. SGEMM 2048^3 comparison (17.18 GFLOPs/op) */
    {
        const int M = 2048, N = 2048, K = 2048;
        const size_t sz = (size_t)M * N * sizeof(float);
        float *hA = (float *)malloc(sz);
        float *hB = (float *)malloc(sz);
        float *hC = (float *)malloc(sz);
        for (int i = 0; i < M * K; i++) hA[i] = sinf(i * 0.013f) * 0.1f;
        for (int i = 0; i < K * N; i++) hB[i] = cosf(i * 0.017f) * 0.1f;

        double ref0 = 0.0, ref1 = 0.0;
        for (int k = 0; k < K; k++) {
            ref0 += (double)hA[0 * K + k] * (double)hB[k * N + 0];
            ref1 += (double)hA[1357 * K + k] * (double)hB[k * N + 911];
        }

        float *dA = nullptr, *dB = nullptr, *dC = nullptr;
        cudaMalloc(&dA, sz); cudaMalloc(&dB, sz); cudaMalloc(&dC, sz);
        cudaMemcpy(dA, hA, sz, cudaMemcpyHostToDevice);
        cudaMemcpy(dB, hB, sz, cudaMemcpyHostToDevice);

        const int runs = 6;
        const double gflops_per_op = 2.0 * (double)M * (double)N * (double)K / 1e9;
        dim3 b16(16, 16, 1);

        /* 5a. Baseline scalar reg4x4 */
        dim3 g64(N / 64, M / 64, 1);
        sgemm_reg4x4<<<g64, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_reg4x4<<<g64, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms0 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err0 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 base 4x4    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms0, gflops_per_op / (ms0 / 1e3), (gflops_per_op / 1e3) / (ms0 / 1e3), err0);

        /* 5b. Tuned float4 + padded SMEM 4x4 */
        sgemm_4x4_vec4<<<g64, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_4x4_vec4<<<g64, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms1 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err1 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 vec4 4x4    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms1, gflops_per_op / (ms1 / 1e3), (gflops_per_op / 1e3) / (ms1 / 1e3), err1);

        /* 5c. Tuned float4 + padded SMEM 8x4 */
        dim3 g128(N / 64, M / 128, 1);
        sgemm_8x4_vec4<<<g128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_8x4_vec4<<<g128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms2 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err2 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 vec4 8x4    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms2, gflops_per_op / (ms2 / 1e3), (gflops_per_op / 1e3) / (ms2 / 1e3), err2);

        /* 5d. Tuned float4 + padded SMEM 8x8 */
        dim3 g128x128(N / 128, M / 128, 1);
        sgemm_8x8_vec4<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_8x8_vec4<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms3 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err3 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 vec4 8x8    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms3, gflops_per_op / (ms3 / 1e3), (gflops_per_op / 1e3) / (ms3 / 1e3), err3);

        /* 5e. Ping-pong double-buffered 8x8 + float4 C stores */
        sgemm_8x8_db8<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_8x8_db8<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms4 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err4 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 db8  8x8    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms4, gflops_per_op / (ms4 / 1e3), (gflops_per_op / 1e3) / (ms4 / 1e3), err4);

        /* 5f. Swizzled db8 8x8 (16.9 KB SMEM, 2 WG/CU + 4-wide L2 Swizzle) */
        sgemm_8x8_db8_swz<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_8x8_db8_swz<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms5 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err5 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 db8  swz    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms5, gflops_per_op / (ms5 / 1e3), (gflops_per_op / 1e3) / (ms5 / 1e3), err5);

        /* 5g. Swizzled db16 8x8 (exact 32 KB SMEM, half barriers + 4-wide L2 Swizzle) */
        sgemm_8x8_db16_swz<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        t0 = now_ms();
        for (int r = 0; r < runs; r++)
            sgemm_8x8_db16_swz<<<g128x128, b16, 0, stream>>>(dA, dB, dC, M, N, K);
        cudaStreamSynchronize(stream);
        double ms6 = (now_ms() - t0) / runs;
        cudaMemcpy(hC, dC, sz, cudaMemcpyDeviceToHost);
        double err6 = fmax(fabs(hC[0] - ref0), fabs(hC[1357 * N + 911] - ref1));
        printf("[GEMM ] SGEMM 2048^3 db16 swz    : %6.3f ms  | %6.1f GFLOPS (%4.2f TF) err=%.1e\n",
               ms6, gflops_per_op / (ms6 / 1e3), (gflops_per_op / 1e3) / (ms6 / 1e3), err6);

        cudaFree(dA); cudaFree(dB); cudaFree(dC);
        free(hA); free(hB); free(hC);
    }

    /* 6. Launch latency */
    {
        float *dout = nullptr;
        cudaMalloc(&dout, 64);
        noop_kernel<<<1, 32, 0, stream>>>(dout, 1);
        cudaStreamSynchronize(stream);

        double t0 = now_ms();
        for (int i = 0; i < 200; i++)
            noop_kernel<<<1, 32, 0, stream>>>(dout, i);
        cudaStreamSynchronize(stream);
        double batch_us = (now_ms() - t0) * 1000.0 / 200.0;

        t0 = now_ms();
        for (int i = 0; i < 20; i++) {
            noop_kernel<<<1, 32>>>(dout, i);
            cudaDeviceSynchronize();
        }
        double sync_us = (now_ms() - t0) * 1000.0 / 20.0;

        printf("[LAT  ] Kernel launch (batched)  : %6.1f us/op\n", batch_us);
        printf("[LAT  ] Kernel launch (sync RT)  : %6.1f us/op\n", sync_us);
        cudaFree(dout);
    }

    cudaStreamDestroy(stream);
    return 0;
}
