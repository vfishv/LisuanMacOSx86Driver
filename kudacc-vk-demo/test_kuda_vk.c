/*
 * test_kuda_vk.c - Comprehensive 15-kernel CUDA LLM parity & KUstream GDDR6
 * bandwidth benchmark suite for kudacc --target lisuan/vulkan.
 *
 * Loads the REAL EwokOS ops_vk.kfatbin (46 CUDA kernels compiled directly from
 * unmodified kuda/libs/kuda/ops/ via kudacc -> kudacc-vk -> Vulkan 1.1 SPIR-V)
 * and verifies 15 diverse LLM operators against exact CPU reference, then
 * measures batched KUstream GPU bandwidth (GB/s) and per-op latency (us).
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "kuda_vk.h"

static double now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec * 1000.0 + (double)tv.tv_usec / 1000.0;
}

static uint8_t *load_file(const char *path, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "read err\n"); exit(1); }
    fclose(f);
    *out_n = (size_t)n;
    return b;
}

static float max_abs_diff(const float *a, const float *b, int n)
{
    float m = 0.0f;
    for (int i = 0; i < n; i++) {
        if (isnan(a[i]) || isnan(b[i])) return 1e9f;
        float d = fabsf(a[i] - b[i]);
        if (d > m) m = d;
    }
    return m;
}

/* Exact FP16 & GGUF quant helpers matching ewokos quant.h */
static float cpu_h2f(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp  = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t x;
    if (exp == 0) {
        if (mant == 0) x = sign;
        else {
            exp = 127 - 15 + 1;
            while (!(mant & 0x400u)) { mant <<= 1; exp--; }
            mant &= 0x3ffu;
            x = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 0x1f) {
        x = sign | 0x7f800000u | (mant << 13);
    } else {
        x = sign | ((exp - 15 + 127) << 23) | (mant << 13);
    }
    union { uint32_t u; float f; } c;
    c.u = x;
    return c.f;
}

static uint16_t cpu_rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static void cpu_scale_min(const uint8_t *sc, int j, float *s, float *m)
{
    uint32_t su, mu;
    if (j < 4) {
        su = sc[j] & 63;
        mu = sc[j + 4] & 63;
    } else {
        su = (sc[j + 4] & 0xF) | ((sc[j - 4] >> 6) << 4);
        mu = (sc[j + 4] >> 4)  | ((sc[j] >> 6) << 4);
    }
    *s = (float)su;
    *m = (float)mu;
}

static int cpu_q6q(const uint8_t *ql, const uint8_t *qh, int l, int slot)
{
    uint8_t byte = ql[l + (slot & 1) * 32];
    int v = (slot >> 1) ? (byte >> 4) : (byte & 0xF);
    v |= ((qh[l] >> (2 * slot)) & 3) << 4;
    return v - 32;
}

/* Fill deterministic bytes with valid normal FP16 scales */
static void fill_rand_bytes(uint8_t *buf, size_t n, uint32_t seed)
{
    uint32_t x = seed;
    for (size_t i = 0; i < n; i++) {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
}

static void wr_fp16(uint8_t *p, uint16_t h)
{
    p[0] = (uint8_t)(h & 0xffu);
    p[1] = (uint8_t)(h >> 8);
}

#define CHECK(expr) do { \
    KUresult _r = (expr); \
    if (_r != KUDA_SUCCESS) { \
        fprintf(stderr, "FAIL %s:%d: %s returned %d\n", __FILE__, __LINE__, #expr, _r); \
        return 1; \
    } \
} while (0)

int main(int argc, char **argv)
{
    const char *kfat_path = argc > 1 ? argv[1] : "ops_vk.kfatbin";
    int total_tests = 0, failures = 0;

    CHECK(kuInit(0));
    kuDevicePrintInfo();

    size_t img_n = 0;
    uint8_t *img = load_file(kfat_path, &img_n);
    KUmodule mod = NULL;
    CHECK(kuModuleLoadData(&mod, img, img_n));
    free(img);
    printf("[kuda-vk] Loaded %s (%zu bytes, %u compiled CUDA kernels)\n\n",
           kfat_path, img_n, kuModuleGetKernelCount(mod));

    printf("=== Part 1: 15-Kernel CUDA LLM Numerical Parity Suite ===\n");

    /* 1. vec_add */
    {
        total_tests++;
        int n = 16384;
        float *ha = malloc(n * 4), *hb = malloc(n * 4), *hc = malloc(n * 4), *ref = malloc(n * 4);
        for (int i = 0; i < n; i++) {
            ha[i] = sinf(i * 0.013f);
            hb[i] = cosf(i * 0.029f);
            ref[i] = ha[i] + hb[i];
        }
        KUdeviceptr da, db, dc;
        CHECK(kuMemAlloc(&da, n * 4)); CHECK(kuMemAlloc(&db, n * 4)); CHECK(kuMemAlloc(&dc, n * 4));
        CHECK(kuMemcpyHtoD(da, ha, n * 4)); CHECK(kuMemcpyHtoD(db, hb, n * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "vec_add"));
        void *args[] = { &da, &db, &dc, &n };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, 64, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hc, dc, n * 4));
        float err = max_abs_diff(hc, ref, n);
        int ok = err < 1e-5f;
        printf("[%s]  1. vec_add            (n=%d)                    max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", n, err, dt);
        if (!ok) failures++;
        kuMemFree(da); kuMemFree(db); kuMemFree(dc);
        free(ha); free(hb); free(hc); free(ref);
    }

    /* 2. silu_mul */
    {
        total_tests++;
        int n = 16384;
        float *hg = malloc(n * 4), *hu = malloc(n * 4), *hh = malloc(n * 4), *ref = malloc(n * 4);
        for (int i = 0; i < n; i++) {
            hg[i] = ((i % 97) - 48) * 0.1f;
            hu[i] = ((i % 53) - 26) * 0.08f;
            ref[i] = (hg[i] / (1.0f + expf(-hg[i]))) * hu[i];
        }
        KUdeviceptr dg, du, dh;
        CHECK(kuMemAlloc(&dg, n * 4)); CHECK(kuMemAlloc(&du, n * 4)); CHECK(kuMemAlloc(&dh, n * 4));
        CHECK(kuMemcpyHtoD(dg, hg, n * 4)); CHECK(kuMemcpyHtoD(du, hu, n * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "silu_mul"));
        void *args[] = { &dg, &du, &dh, &n };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (n + 127) / 128, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hh, dh, n * 4));
        float err = max_abs_diff(hh, ref, n);
        int ok = err < 1e-4f;
        printf("[%s]  2. silu_mul           (n=%d)                    max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", n, err, dt);
        if (!ok) failures++;
        kuMemFree(dg); kuMemFree(du); kuMemFree(dh);
        free(hg); free(hu); free(hh); free(ref);
    }

    /* 3. rmsnorm */
    {
        total_tests++;
        int rows = 16, cols = 2048;
        float eps = 1e-6f;
        float *hx = malloc((size_t)rows * cols * 4), *hg = malloc((size_t)cols * 4);
        float *hy = malloc((size_t)rows * cols * 4), *ref = malloc((size_t)rows * cols * 4);
        for (int c = 0; c < cols; c++) hg[c] = 0.5f + 0.5f * cosf(c * 0.03f);
        for (int r = 0; r < rows; r++) {
            float ss = 0.0f;
            for (int c = 0; c < cols; c++) {
                float v = sinf((r * cols + c) * 0.017f) * 2.0f;
                hx[r * cols + c] = v; ss += v * v;
            }
            float inv = 1.0f / sqrtf(ss / (float)cols + eps);
            for (int c = 0; c < cols; c++) ref[r * cols + c] = hx[r * cols + c] * hg[c] * inv;
        }
        KUdeviceptr dx, dg, dy;
        CHECK(kuMemAlloc(&dx, (size_t)rows * cols * 4));
        CHECK(kuMemAlloc(&dg, (size_t)cols * 4));
        CHECK(kuMemAlloc(&dy, (size_t)rows * cols * 4));
        CHECK(kuMemcpyHtoD(dx, hx, (size_t)rows * cols * 4));
        CHECK(kuMemcpyHtoD(dg, hg, (size_t)cols * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "rmsnorm"));
        void *args[] = { &dx, &dg, &dy, &rows, &cols, &eps };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, rows, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)rows * cols * 4));
        float err = max_abs_diff(hy, ref, rows * cols);
        int ok = err < 1e-4f;
        printf("[%s]  3. rmsnorm            (%dx%d, shfl+shared)        max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", rows, cols, err, dt);
        if (!ok) failures++;
        kuMemFree(dx); kuMemFree(dg); kuMemFree(dy);
        free(hx); free(hg); free(hy); free(ref);
    }

    /* 4. add_rmsnorm_rows (fused residual + RMSNorm) */
    {
        total_tests++;
        int rows = 16, cols = 2048;
        float eps = 1e-6f;
        size_t sz = (size_t)rows * cols * 4;
        float *ha = malloc(sz), *hb = malloc(sz), *hs = malloc(sz), *hy = malloc(sz);
        float *hg = malloc((size_t)cols * 4), *ref_s = malloc(sz), *ref_y = malloc(sz);
        for (int c = 0; c < cols; c++) hg[c] = 0.7f + 0.3f * sinf(c * 0.05f);
        for (int r = 0; r < rows; r++) {
            float ss = 0.0f;
            for (int c = 0; c < cols; c++) {
                int idx = r * cols + c;
                ha[idx] = sinf(idx * 0.011f);
                hb[idx] = cosf(idx * 0.019f) * 0.5f;
                ref_s[idx] = ha[idx] + hb[idx];
                ss += ref_s[idx] * ref_s[idx];
            }
            float inv = 1.0f / sqrtf(ss / (float)cols + eps);
            for (int c = 0; c < cols; c++) {
                int idx = r * cols + c;
                ref_y[idx] = hg[c] * ref_s[idx] * inv;
            }
        }
        KUdeviceptr da, db, ds, dg, dy;
        CHECK(kuMemAlloc(&da, sz)); CHECK(kuMemAlloc(&db, sz));
        CHECK(kuMemAlloc(&ds, sz)); CHECK(kuMemAlloc(&dg, (size_t)cols * 4));
        CHECK(kuMemAlloc(&dy, sz));
        CHECK(kuMemcpyHtoD(da, ha, sz)); CHECK(kuMemcpyHtoD(db, hb, sz));
        CHECK(kuMemcpyHtoD(dg, hg, (size_t)cols * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "add_rmsnorm_rows"));
        void *args[] = { &da, &db, &ds, &dg, &dy, &cols, &eps };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, rows, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hs, ds, sz)); CHECK(kuMemcpyDtoH(hy, dy, sz));
        float err = fmaxf(max_abs_diff(hs, ref_s, rows * cols), max_abs_diff(hy, ref_y, rows * cols));
        int ok = err < 1e-4f;
        printf("[%s]  4. add_rmsnorm_rows   (%dx%d, fused residual)     max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", rows, cols, err, dt);
        if (!ok) failures++;
        kuMemFree(da); kuMemFree(db); kuMemFree(ds); kuMemFree(dg); kuMemFree(dy);
        free(ha); free(hb); free(hs); free(hy); free(hg); free(ref_s); free(ref_y);
    }

    /* 5. softmax */
    {
        total_tests++;
        int rows = 16, cols = 1024;
        float *hx = malloc((size_t)rows * cols * 4), *hy = malloc((size_t)rows * cols * 4), *ref = malloc((size_t)rows * cols * 4);
        for (int r = 0; r < rows; r++) {
            float mx = -1e30f;
            for (int c = 0; c < cols; c++) {
                float v = sinf((r * 31 + c) * 0.05f) * 3.0f;
                hx[r * cols + c] = v; if (v > mx) mx = v;
            }
            float sum = 0.0f;
            for (int c = 0; c < cols; c++) { ref[r * cols + c] = expf(hx[r * cols + c] - mx); sum += ref[r * cols + c]; }
            for (int c = 0; c < cols; c++) ref[r * cols + c] /= sum;
        }
        KUdeviceptr dx, dy;
        CHECK(kuMemAlloc(&dx, (size_t)rows * cols * 4)); CHECK(kuMemAlloc(&dy, (size_t)rows * cols * 4));
        CHECK(kuMemcpyHtoD(dx, hx, (size_t)rows * cols * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "softmax"));
        void *args[] = { &dx, &dy, &rows, &cols };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, rows, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)rows * cols * 4));
        float err = max_abs_diff(hy, ref, rows * cols);
        int ok = err < 1e-5f;
        printf("[%s]  5. softmax            (%dx%d, shfl+shared)        max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", rows, cols, err, dt);
        if (!ok) failures++;
        kuMemFree(dx); kuMemFree(dy);
        free(hx); free(hy); free(ref);
    }

    /* 6 & 7. gemv (no bias / + bias) */
    {
        int N = 512, K = 1024;
        float *hW = malloc((size_t)N * K * 4), *hx = malloc((size_t)K * 4), *hb = malloc((size_t)N * 4);
        float *hy = malloc((size_t)N * 4), *ref0 = malloc((size_t)N * 4), *ref1 = malloc((size_t)N * 4);
        for (int k = 0; k < K; k++) hx[k] = sinf(k * 0.023f) * 0.5f;
        for (int i = 0; i < N; i++) {
            hb[i] = cosf(i * 0.11f) * 0.3f;
            float acc = 0.0f;
            for (int k = 0; k < K; k++) { float w = sinf((i * 13 + k) * 0.011f) * 0.25f; hW[i * K + k] = w; acc += w * hx[k]; }
            ref0[i] = acc; ref1[i] = acc + hb[i];
        }
        KUdeviceptr dW, dx, db, dy, dnull = 0;
        CHECK(kuMemAlloc(&dW, (size_t)N * K * 4)); CHECK(kuMemAlloc(&dx, (size_t)K * 4));
        CHECK(kuMemAlloc(&db, (size_t)N * 4));     CHECK(kuMemAlloc(&dy, (size_t)N * 4));
        CHECK(kuMemcpyHtoD(dW, hW, (size_t)N * K * 4)); CHECK(kuMemcpyHtoD(dx, hx, (size_t)K * 4)); CHECK(kuMemcpyHtoD(db, hb, (size_t)N * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "gemv"));
        unsigned int grid = (unsigned int)((N + 3) / 4);

        total_tests++;
        void *args0[] = { &dW, &dx, &dnull, &dy, &N, &K };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, grid, 1, 1, 128, 1, 1, 0, NULL, args0, NULL));
        double dt0 = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)N * 4));
        float err0 = max_abs_diff(hy, ref0, N);
        int ok0 = err0 < 1e-3f;
        printf("[%s]  6. gemv (no bias)     (%dx%d, null_mask+shfl)   max_err=%.2e  %.2f ms\n", ok0?"PASS":"FAIL", N, K, err0, dt0);
        if (!ok0) failures++;

        total_tests++;
        void *args1[] = { &dW, &dx, &db, &dy, &N, &K };
        double t1 = now_ms();
        CHECK(kuLaunchKernel(fn, grid, 1, 1, 128, 1, 1, 0, NULL, args1, NULL));
        double dt1 = now_ms() - t1;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)N * 4));
        float err1 = max_abs_diff(hy, ref1, N);
        int ok1 = err1 < 1e-3f;
        printf("[%s]  7. gemv (+ bias)      (%dx%d, vec4+shfl)        max_err=%.2e  %.2f ms\n", ok1?"PASS":"FAIL", N, K, err1, dt1);
        if (!ok1) failures++;

        kuMemFree(dW); kuMemFree(dx); kuMemFree(db); kuMemFree(dy);
        free(hW); free(hx); free(hb); free(hy); free(ref0); free(ref1);
    }

    /* 8. rope_neox */
    {
        total_tests++;
        int heads = 16, seq = 8, rows = heads * seq, cols = 128, pos0 = 7;
        float base = 10000.0f;
        float *hx = malloc((size_t)rows * cols * 4), *hy = malloc((size_t)rows * cols * 4), *ref = malloc((size_t)rows * cols * 4);
        for (int i = 0; i < rows * cols; i++) { hx[i] = sinf(i * 0.031f); ref[i] = hx[i]; }
        int half = cols / 2;
        for (int r = 0; r < rows; r++) {
            int pos = pos0 + r / heads;
            float *p = ref + r * cols;
            for (int j = 0; j < half; j++) {
                float ang = (float)pos * powf(base, -(float)(2 * j) / (float)cols);
                float c = cosf(ang), s = sinf(ang), x0 = p[j], x1 = p[j + half];
                p[j] = x0 * c - x1 * s; p[j + half] = x0 * s + x1 * c;
            }
        }
        KUdeviceptr dx;
        CHECK(kuMemAlloc(&dx, (size_t)rows * cols * 4));
        CHECK(kuMemcpyHtoD(dx, hx, (size_t)rows * cols * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "rope_neox"));
        void *args[] = { &dx, &rows, &cols, &heads, &pos0, &base };
        unsigned int tot = (unsigned int)(rows * half);
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (tot + 127) / 128, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dx, (size_t)rows * cols * 4));
        float err = max_abs_diff(hy, ref, rows * cols);
        int ok = err < 1e-4f;
        printf("[%s]  8. rope_neox          (%dx%d, in-place)         max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", rows, cols, err, dt);
        if (!ok) failures++;
        kuMemFree(dx);
        free(hx); free(hy); free(ref);
    }

    /* 9. argmax_f32 (1024-thread shared-memory tree reduction) */
    {
        total_tests++;
        int n = 151936; /* Qwen vocab size! */
        float *hx = malloc((size_t)n * 4);
        int ref_idx = 0;
        float ref_max = -1e30f;
        for (int i = 0; i < n; i++) {
            hx[i] = sinf(i * 0.0073f) * 5.0f;
            if (i == 98765) hx[i] = 12.345f;
            if (hx[i] > ref_max) { ref_max = hx[i]; ref_idx = i; }
        }
        KUdeviceptr dx, dout;
        CHECK(kuMemAlloc(&dx, (size_t)n * 4)); CHECK(kuMemAlloc(&dout, 16));
        CHECK(kuMemcpyHtoD(dx, hx, (size_t)n * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "argmax_f32"));
        void *args[] = { &dx, &n, &dout };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, 1, 1, 1, 1024, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        int gpu_idx = -1;
        CHECK(kuMemcpyDtoH(&gpu_idx, dout, 4));
        int ok = (gpu_idx == ref_idx);
        printf("[%s]  9. argmax_f32         (vocab=%d, 1024-th tree)  got=%d ref=%d  %.2f ms\n",
               ok?"PASS":"FAIL", n, gpu_idx, ref_idx, dt);
        if (!ok) failures++;
        kuMemFree(dx); kuMemFree(dout); free(hx);
    }

    /* 10. q8_0_gemv (GGUF Q8_0 quantized matvec) */
    {
        total_tests++;
        int N = 512, K = 1024, nb = K / 32;
        size_t wbytes = (size_t)N * nb * 34;
        uint8_t *hW = malloc(wbytes);
        fill_rand_bytes(hW, wbytes, 0x80123456u);
        for (int r = 0; r < N; r++)
            for (int b = 0; b < nb; b++)
                wr_fp16(hW + ((size_t)r * nb + b) * 34, (uint16_t)(0x2800 + ((r + b) & 0x3ff))); /* ~0.01..0.05 */
        float *hx = malloc((size_t)K * 4), *hy = malloc((size_t)N * 4), *ref = malloc((size_t)N * 4);
        for (int k = 0; k < K; k++) hx[k] = sinf(k * 0.037f);
        for (int r = 0; r < N; r++) {
            float sum = 0.0f;
            for (int b = 0; b < nb; b++) {
                const uint8_t *blk = hW + ((size_t)r * nb + b) * 34;
                float d = cpu_h2f(cpu_rd16(blk));
                const int8_t *q = (const int8_t *)(blk + 2);
                for (int c = 0; c < 32; c++) sum += (d * q[c]) * hx[b * 32 + c];
            }
            ref[r] = sum;
        }
        KUdeviceptr dW, dx, dy;
        CHECK(kuMemAlloc(&dW, wbytes)); CHECK(kuMemAlloc(&dx, (size_t)K * 4)); CHECK(kuMemAlloc(&dy, (size_t)N * 4));
        CHECK(kuMemcpyHtoD(dW, hW, wbytes)); CHECK(kuMemcpyHtoD(dx, hx, (size_t)K * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "q8_0_gemv"));
        void *args[] = { &dW, &dx, &dy, &N, &K };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (N + 3) / 4, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)N * 4));
        float err = max_abs_diff(hy, ref, N);
        int ok = err < 1e-2f;
        printf("[%s] 10. q8_0_gemv          (%dx%d, GGUF Q8_0)        max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", N, K, err, dt);
        if (!ok) failures++;
        kuMemFree(dW); kuMemFree(dx); kuMemFree(dy);
        free(hW); free(hx); free(hy); free(ref);
    }

    /* 11. q4k_row (GGUF Q4_K 144B super-block dequantization) */
    {
        total_tests++;
        int rows = 8, K = 4096, nb = K / 256, row = 5;
        size_t wbytes = (size_t)rows * nb * 144;
        uint8_t *hW = malloc(wbytes);
        fill_rand_bytes(hW, wbytes, 0x44001122u);
        for (int r = 0; r < rows; r++)
            for (int b = 0; b < nb; b++) {
                uint8_t *blk = hW + ((size_t)r * nb + b) * 144;
                wr_fp16(blk,     (uint16_t)(0x2c00 + ((r * 7 + b) & 0x3ff)));
                wr_fp16(blk + 2, (uint16_t)(0x2800 + ((r * 3 + b) & 0x3ff)));
            }
        float *hy = malloc((size_t)K * 4), *ref = malloc((size_t)K * 4);
        for (int b = 0; b < nb; b++) {
            const uint8_t *blk = hW + ((size_t)row * nb + b) * 144;
            float d = cpu_h2f(cpu_rd16(blk)), dmin = cpu_h2f(cpu_rd16(blk + 2));
            const uint8_t *sc = blk + 4, *qs = blk + 16;
            for (int j = 0; j < 8; j++) {
                float s, m; cpu_scale_min(sc, j, &s, &m);
                const uint8_t *q = qs + (j / 2) * 32;
                for (int l = 0; l < 32; l++) {
                    int qv = (j & 1) ? (q[l] >> 4) : (q[l] & 0xF);
                    ref[b * 256 + j * 32 + l] = d * s * (float)qv - dmin * m;
                }
            }
        }
        KUdeviceptr dW, dy;
        CHECK(kuMemAlloc(&dW, wbytes)); CHECK(kuMemAlloc(&dy, (size_t)K * 4));
        CHECK(kuMemcpyHtoD(dW, hW, wbytes));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "q4k_row"));
        void *args[] = { &dW, &dy, &row, &K };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (nb + 127) / 128, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)K * 4));
        float err = max_abs_diff(hy, ref, K);
        int ok = err < 1e-4f;
        printf("[%s] 11. q4k_row            (K=%d, GGUF Q4_K)          max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", K, err, dt);
        if (!ok) failures++;
        kuMemFree(dW); kuMemFree(dy); free(hW); free(hy); free(ref);
    }

    /* 12. q6k_row (GGUF Q6_K 210B super-block dequantization) */
    {
        total_tests++;
        int rows = 8, K = 4096, nb = K / 256, row = 3;
        size_t wbytes = (size_t)rows * nb * 210;
        uint8_t *hW = malloc(wbytes);
        fill_rand_bytes(hW, wbytes, 0x66003344u);
        for (int r = 0; r < rows; r++)
            for (int b = 0; b < nb; b++)
                wr_fp16(hW + ((size_t)r * nb + b) * 210 + 208, (uint16_t)(0x2c00 + ((r * 5 + b) & 0x3ff)));
        float *hy = malloc((size_t)K * 4), *ref = malloc((size_t)K * 4);
        for (int b = 0; b < nb; b++) {
            const uint8_t *blk = hW + ((size_t)row * nb + b) * 210;
            float d = cpu_h2f(cpu_rd16(blk + 208));
            float *yb = ref + b * 256;
            for (int n = 0; n < 256; n += 128) {
                const uint8_t *ql = blk + n / 2;
                const uint8_t *qh = blk + 128 + n / 4;
                const int8_t  *sc = (const int8_t *)(blk + 192) + n / 16;
                for (int l = 0; l < 32; l++) {
                    int is = l / 16;
                    yb[n + l]      = d * (float)sc[is]     * (float)cpu_q6q(ql, qh, l, 0);
                    yb[n + l + 32] = d * (float)sc[is + 2] * (float)cpu_q6q(ql, qh, l, 1);
                    yb[n + l + 64] = d * (float)sc[is + 4] * (float)cpu_q6q(ql, qh, l, 2);
                    yb[n + l + 96] = d * (float)sc[is + 6] * (float)cpu_q6q(ql, qh, l, 3);
                }
            }
        }
        KUdeviceptr dW, dy;
        CHECK(kuMemAlloc(&dW, wbytes)); CHECK(kuMemAlloc(&dy, (size_t)K * 4));
        CHECK(kuMemcpyHtoD(dW, hW, wbytes));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "q6k_row"));
        void *args[] = { &dW, &dy, &row, &K };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (nb + 127) / 128, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, (size_t)K * 4));
        float err = max_abs_diff(hy, ref, K);
        int ok = err < 1e-4f;
        printf("[%s] 12. q6k_row            (K=%d, GGUF Q6_K)          max_err=%.2e  %.2f ms\n", ok?"PASS":"FAIL", K, err, dt);
        if (!ok) failures++;
        kuMemFree(dW); kuMemFree(dy); free(hW); free(hy); free(ref);
    }

    /* 13. attention_decode_gqa (block-per-head GQA with float4 + shared softmax) */
    {
        total_tests++;
        int heads = 16, kv_heads = 4, hd = 64, plen = 256, maxpos = 512;
        float scale = 1.0f / sqrtf((float)hd);
        size_t qsz = (size_t)heads * hd * 4;
        size_t kvsz = (size_t)plen * kv_heads * hd * 4;
        float *hq = malloc(qsz), *hK = malloc(kvsz), *hV = malloc(kvsz);
        float *ho = malloc(qsz), *ref = malloc(qsz);
        for (int i = 0; i < heads * hd; i++) hq[i] = sinf(i * 0.041f);
        for (int i = 0; i < plen * kv_heads * hd; i++) {
            hK[i] = cosf(i * 0.013f) * 0.6f;
            hV[i] = sinf(i * 0.017f) * 0.6f;
        }
        for (int h = 0; h < heads; h++) {
            int kvh = h * kv_heads / heads;
            const float *qh = hq + h * hd;
            float m = -1e30f;
            for (int p = 0; p < plen; p++) {
                const float *kp = hK + ((size_t)p * kv_heads + kvh) * hd;
                float s = 0.0f;
                for (int d = 0; d < hd; d++) s += kp[d] * qh[d];
                s *= scale;
                if (s > m) m = s;
            }
            float sum = 0.0f;
            float *oh = ref + h * hd;
            memset(oh, 0, (size_t)hd * 4);
            for (int p = 0; p < plen; p++) {
                const float *kp = hK + ((size_t)p * kv_heads + kvh) * hd;
                const float *vp = hV + ((size_t)p * kv_heads + kvh) * hd;
                float s = 0.0f;
                for (int d = 0; d < hd; d++) s += kp[d] * qh[d];
                float w = expf(s * scale - m);
                sum += w;
                for (int d = 0; d < hd; d++) oh[d] += w * vp[d];
            }
            for (int d = 0; d < hd; d++) oh[d] /= sum;
        }
        KUdeviceptr dq, dK, dV, dout;
        CHECK(kuMemAlloc(&dq, qsz)); CHECK(kuMemAlloc(&dK, kvsz));
        CHECK(kuMemAlloc(&dV, kvsz)); CHECK(kuMemAlloc(&dout, qsz));
        CHECK(kuMemcpyHtoD(dq, hq, qsz)); CHECK(kuMemcpyHtoD(dK, hK, kvsz)); CHECK(kuMemcpyHtoD(dV, hV, kvsz));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "attention_decode_gqa"));
        void *args[] = { &dq, &dK, &dV, &dout, &heads, &kv_heads, &hd, &plen, &maxpos, &scale };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, heads, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(ho, dout, qsz));
        float err = max_abs_diff(ho, ref, heads * hd);
        int ok = err < 1e-4f;
        printf("[%s] 13. attention_decode_gqa(H=%d/%d, hd=%d, plen=%d)  max_err=%.2e  %.2f ms\n",
               ok?"PASS":"FAIL", heads, kv_heads, hd, plen, err, dt);
        if (!ok) failures++;
        kuMemFree(dq); kuMemFree(dK); kuMemFree(dV); kuMemFree(dout);
        free(hq); free(hK); free(hV); free(ho); free(ref);
    }

    /* 14. ssm_conv_silu (Qwen3.5/4 linear-attn depthwise conv1d + SiLU) */
    {
        total_tests++;
        int T = 4, C = 2048, K = 4, km = K - 1;
        size_t xsz = (size_t)T * C * 4, ssz = (size_t)C * km * 4, wsz = (size_t)C * K * 4;
        float *hx = malloc(xsz), *hs = malloc(ssz), *hw = malloc(wsz);
        float *hy = malloc(xsz), *hs_out = malloc(ssz), *ref_y = malloc(xsz), *ref_s = malloc(ssz);
        for (int i = 0; i < T * C; i++) hx[i] = sinf(i * 0.019f);
        for (int i = 0; i < C * km; i++) hs[i] = cosf(i * 0.023f) * 0.5f;
        for (int i = 0; i < C * K; i++) hw[i] = sinf(i * 0.071f) * 0.4f;
        for (int c = 0; c < C; c++) {
            float win[16];
            for (int k = 0; k < km; k++) win[k] = hs[c * km + k];
            for (int t = 0; t < T; t++) win[km + t] = hx[t * C + c];
            for (int t = 0; t < T; t++) {
                float s = 0.0f;
                for (int k = 0; k < K; k++) s += win[t + k] * hw[c * K + k];
                ref_y[t * C + c] = s / (1.0f + expf(-s));
            }
            for (int k = 0; k < km; k++) ref_s[c * km + k] = win[T + k];
        }
        KUdeviceptr dx, ds, dw, dy, dnull = 0;
        CHECK(kuMemAlloc(&dx, xsz)); CHECK(kuMemAlloc(&ds, ssz));
        CHECK(kuMemAlloc(&dw, wsz)); CHECK(kuMemAlloc(&dy, xsz));
        CHECK(kuMemcpyHtoD(dx, hx, xsz)); CHECK(kuMemcpyHtoD(ds, hs, ssz)); CHECK(kuMemcpyHtoD(dw, hw, wsz));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "ssm_conv_silu"));
        void *args[] = { &dx, &ds, &dw, &dy, &dnull, &T, &C, &K };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (C + 127) / 128, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hy, dy, xsz)); CHECK(kuMemcpyDtoH(hs_out, ds, ssz));
        float err = fmaxf(max_abs_diff(hy, ref_y, T * C), max_abs_diff(hs_out, ref_s, C * km));
        int ok = err < 1e-4f;
        printf("[%s] 14. ssm_conv_silu      (T=%d, C=%d, K=%d)         max_err=%.2e  %.2f ms\n",
               ok?"PASS":"FAIL", T, C, K, err, dt);
        if (!ok) failures++;
        kuMemFree(dx); kuMemFree(ds); kuMemFree(dw); kuMemFree(dy);
        free(hx); free(hs); free(hw); free(hy); free(hs_out); free(ref_y); free(ref_s);
    }

    /* 15. gdn_step (Qwen3.5/4 Gated DeltaNet state recurrence!) */
    {
        total_tests++;
        int T = 4, Hk = 4, Hv = 8, S = 64;
        float eps = 1e-6f;
        int C = (2 * Hk + Hv) * S;
        size_t qkv_sz = (size_t)T * C * 4;
        size_t ab_sz  = (size_t)T * Hv * 4;
        size_t da_sz  = (size_t)Hv * 4;
        size_t st_sz  = (size_t)Hv * S * S * 4;
        size_t out_sz = (size_t)T * Hv * S * 4;
        float *hqkv = malloc(qkv_sz), *halpha = malloc(ab_sz), *hbeta = malloc(ab_sz);
        float *hdt = malloc(da_sz), *ha = malloc(da_sz);
        float *hst = malloc(st_sz), *hst_gpu = malloc(st_sz), *hout_gpu = malloc(out_sz);
        float *ref_st = malloc(st_sz), *ref_out = malloc(out_sz);
        for (int i = 0; i < T * C; i++) hqkv[i] = sinf(i * 0.017f) * 0.5f;
        for (int i = 0; i < T * Hv; i++) { halpha[i] = cosf(i * 0.13f) * 0.3f; hbeta[i] = sinf(i * 0.21f); }
        for (int i = 0; i < Hv; i++) { hdt[i] = -0.2f + 0.05f * i; ha[i] = -0.5f; }
        for (int i = 0; i < Hv * S * S; i++) { hst[i] = sinf(i * 0.007f) * 0.1f; ref_st[i] = hst[i]; }
        float scale = 1.0f / sqrtf((float)S);
        for (int id = 0; id < Hv * S; id++) {
            int h = id / S, j = id % S, hk = h % Hk;
            float *col = ref_st + (size_t)id * S;
            for (int t = 0; t < T; t++) {
                const float *q = hqkv + (size_t)t * C + hk * S;
                const float *k = q + Hk * S;
                float v = hqkv[(size_t)t * C + 2 * Hk * S + h * S + j];
                float qq = 0.0f, kk = 0.0f;
                for (int i = 0; i < S; i++) { qq += q[i] * q[i]; kk += k[i] * k[i]; }
                float qn = 1.0f / sqrtf(qq + eps), kn = 1.0f / sqrtf(kk + eps);
                float x = halpha[t * Hv + h] + hdt[h];
                float sp = x > 20.0f ? x : logf(1.0f + expf(x));
                float decay = expf(sp * ha[h]);
                float b = 1.0f / (1.0f + expf(-hbeta[t * Hv + h]));
                float sk = 0.0f;
                for (int i = 0; i < S; i++) { col[i] *= decay; sk += col[i] * (k[i] * kn); }
                float d = (v - sk) * b, o = 0.0f;
                for (int i = 0; i < S; i++) { col[i] += (k[i] * kn) * d; o += col[i] * (q[i] * qn); }
                ref_out[(size_t)t * Hv * S + id] = o * scale;
            }
        }
        KUdeviceptr dqkv, dalpha, dbeta, ddt, da, dst, dout, dnull = 0;
        CHECK(kuMemAlloc(&dqkv, qkv_sz)); CHECK(kuMemAlloc(&dalpha, ab_sz)); CHECK(kuMemAlloc(&dbeta, ab_sz));
        CHECK(kuMemAlloc(&ddt, da_sz));   CHECK(kuMemAlloc(&da, da_sz));     CHECK(kuMemAlloc(&dst, st_sz));
        CHECK(kuMemAlloc(&dout, out_sz));
        CHECK(kuMemcpyHtoD(dqkv, hqkv, qkv_sz)); CHECK(kuMemcpyHtoD(dalpha, halpha, ab_sz));
        CHECK(kuMemcpyHtoD(dbeta, hbeta, ab_sz)); CHECK(kuMemcpyHtoD(ddt, hdt, da_sz));
        CHECK(kuMemcpyHtoD(da, ha, da_sz)); CHECK(kuMemcpyHtoD(dst, hst, st_sz));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "gdn_step"));
        void *args[] = { &dqkv, &dalpha, &dbeta, &ddt, &da, &dst, &dout, &dnull, &T, &Hk, &Hv, &S, &eps };
        double t0 = now_ms();
        CHECK(kuLaunchKernel(fn, (Hv * S + 127) / 128, 1, 1, 128, 1, 1, 0, NULL, args, NULL));
        double dt = now_ms() - t0;
        CHECK(kuMemcpyDtoH(hout_gpu, dout, out_sz)); CHECK(kuMemcpyDtoH(hst_gpu, dst, st_sz));
        float err = fmaxf(max_abs_diff(hout_gpu, ref_out, T * Hv * S), max_abs_diff(hst_gpu, ref_st, Hv * S * S));
        int ok = err < 1e-4f;
        printf("[%s] 15. gdn_step           (T=%d, H=%d/%d, S=%d, GDN)    max_err=%.2e  %.2f ms\n",
               ok?"PASS":"FAIL", T, Hk, Hv, S, err, dt);
        if (!ok) failures++;
        kuMemFree(dqkv); kuMemFree(dalpha); kuMemFree(dbeta); kuMemFree(ddt);
        kuMemFree(da); kuMemFree(dst); kuMemFree(dout);
        free(hqkv); free(halpha); free(hbeta); free(hdt); free(ha);
        free(hst); free(hst_gpu); free(hout_gpu); free(ref_st); free(ref_out);
    }

    printf("\n=== Part 2: KUstream Batched GDDR6 Bandwidth & Latency Benchmarks ===\n");
    KUstream stream = NULL;
    CHECK(kuStreamCreate(&stream, 0));

    /* Benchmark A: FP32 gemv 4096x4096 (67.1 MB/op) batched x20 */
    {
        int N = 4096, K = 4096, iters = 20;
        size_t wbytes = (size_t)N * K * 4;
        KUdeviceptr dW, dx, dy, dnull = 0;
        CHECK(kuMemAlloc(&dW, wbytes)); CHECK(kuMemAlloc(&dx, (size_t)K * 4)); CHECK(kuMemAlloc(&dy, (size_t)N * 4));
        CHECK(kuMemsetD8(dW, 0x3b, wbytes)); CHECK(kuMemsetD8(dx, 0x3c, (size_t)K * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "gemv"));
        unsigned int grid = (unsigned int)((N + 3) / 4);
        void *args[] = { &dW, &dx, &dnull, &dy, &N, &K };
        /* Warmup */
        CHECK(kuLaunchKernel(fn, grid, 1, 1, 128, 1, 1, 0, stream, args, NULL));
        CHECK(kuStreamSynchronize(stream));
        double t0 = now_ms();
        for (int i = 0; i < iters; i++)
            CHECK(kuLaunchKernel(fn, grid, 1, 1, 128, 1, 1, 0, stream, args, NULL));
        CHECK(kuStreamSynchronize(stream));
        double dt = now_ms() - t0;
        double ms_per = dt / iters;
        double gbps = ((double)(wbytes + (size_t)K * 4 + (size_t)N * 4) / 1e9) / (ms_per / 1e3);
        double gflops = (2.0 * (double)N * (double)K / 1e9) / (ms_per / 1e3);
        printf("[BENCH] gemv FP32     4096x4096 (x%d KUstream): %.3f ms/op  | %.1f GB/s  | %.1f GFLOPS\n",
               iters, ms_per, gbps, gflops);
        kuMemFree(dW); kuMemFree(dx); kuMemFree(dy);
    }

    /* Benchmark B: Q8_0 gemv 4096x4096 (17.8 MB/op) batched x20 */
    {
        int N = 4096, K = 4096, nb = K / 32, iters = 20;
        size_t wbytes = (size_t)N * nb * 34;
        KUdeviceptr dW, dx, dy;
        CHECK(kuMemAlloc(&dW, wbytes)); CHECK(kuMemAlloc(&dx, (size_t)K * 4)); CHECK(kuMemAlloc(&dy, (size_t)N * 4));
        CHECK(kuMemsetD8(dW, 0x28, wbytes)); CHECK(kuMemsetD8(dx, 0x3c, (size_t)K * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "q8_0_gemv"));
        unsigned int grid = (unsigned int)((N + 3) / 4);
        void *args[] = { &dW, &dx, &dy, &N, &K };
        CHECK(kuLaunchKernel(fn, grid, 1, 1, 128, 1, 1, 0, stream, args, NULL));
        CHECK(kuStreamSynchronize(stream));
        double t0 = now_ms();
        for (int i = 0; i < iters; i++)
            CHECK(kuLaunchKernel(fn, grid, 1, 1, 128, 1, 1, 0, stream, args, NULL));
        CHECK(kuStreamSynchronize(stream));
        double dt = now_ms() - t0;
        double ms_per = dt / iters;
        double gbps = ((double)(wbytes + (size_t)K * 4 + (size_t)N * 4) / 1e9) / (ms_per / 1e3);
        double gflops = (2.0 * (double)N * (double)K / 1e9) / (ms_per / 1e3);
        printf("[BENCH] q8_0_gemv     4096x4096 (x%d KUstream): %.3f ms/op  | %.1f GB/s  | %.1f GFLOPS\n",
               iters, ms_per, gbps, gflops);
        kuMemFree(dW); kuMemFree(dx); kuMemFree(dy);
    }

    /* Benchmark C: rmsnorm 64x4096 batched x50 (measures launch overhead elimination!) */
    {
        int rows = 64, cols = 4096, iters = 50;
        float eps = 1e-6f;
        size_t sz = (size_t)rows * cols * 4;
        KUdeviceptr dx, dg, dy;
        CHECK(kuMemAlloc(&dx, sz)); CHECK(kuMemAlloc(&dg, (size_t)cols * 4)); CHECK(kuMemAlloc(&dy, sz));
        CHECK(kuMemsetD8(dx, 0x3c, sz)); CHECK(kuMemsetD8(dg, 0x3f, (size_t)cols * 4));
        KUfunction fn = NULL; CHECK(kuModuleGetFunction(&fn, mod, "rmsnorm"));
        void *args[] = { &dx, &dg, &dy, &rows, &cols, &eps };
        CHECK(kuLaunchKernel(fn, rows, 1, 1, 128, 1, 1, 0, stream, args, NULL));
        CHECK(kuStreamSynchronize(stream));
        double t0 = now_ms();
        for (int i = 0; i < iters; i++)
            CHECK(kuLaunchKernel(fn, rows, 1, 1, 128, 1, 1, 0, stream, args, NULL));
        CHECK(kuStreamSynchronize(stream));
        double dt = now_ms() - t0;
        double us_per = (dt * 1000.0) / iters;
        double gbps = ((double)(2 * sz + (size_t)cols * 4) / 1e9) / (us_per / 1e6);
        printf("[BENCH] rmsnorm       64x4096   (x%d KUstream): %.1f us/op  | %.1f GB/s\n",
               iters, us_per, gbps);
        kuMemFree(dx); kuMemFree(dg); kuMemFree(dy);
    }

    kuStreamDestroy(stream);
    kuModuleUnload(mod);
    kuShutdown();

    printf("\n=== SUMMARY: %d/%d CUDA LLM kernels PASSED ===\n", total_tests - failures, total_tests);
    return failures ? 1 : 0;
}
