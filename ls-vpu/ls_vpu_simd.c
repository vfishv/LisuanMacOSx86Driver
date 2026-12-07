/*
 * ls-vpu/ls_vpu_simd.c — Runtime-dispatched x86_64 SIMD helpers for Lisuan 7G100 VPU
 *
 * - ls_vpu_copy_plane_nt(): non-temporal AVX2/SSE2 plane copy + 4-way GCD striping
 *   for >= 2 MiB planes (4K/1080p decode output & VC9000E BAR0 input upload).
 * - ls_vpu_read_wc(): VMOVNTDQA / MOVNTDQA streaming read from WC BAR0 VRAM
 *   (VC9000E coded_buf bitstream readback).
 * - ls_vpu_bgra_to_nv12(): bit-exact single-pass 16-pixel AVX2 BT.709 BGRA -> NV12
 *   conversion + 4-way GCD striping (~9x faster than scalar on 720p/1080p/4K).
 */
#include "ls_vpu_simd.h"

#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
#endif

enum {
    LS_SIMD_NONE   = 0,
    LS_SIMD_SSE2   = 1,
    LS_SIMD_SSE41  = 2,
    LS_SIMD_AVX2   = 3,
};

static int g_simd_level = -1;

static int detect_simd_level(void) {
    int lvl = __atomic_load_n(&g_simd_level, __ATOMIC_ACQUIRE);
    if (lvl >= 0) return lvl;

    if (getenv("LS_VPU_NO_SIMD")) {
        lvl = LS_SIMD_NONE;
    } else {
#if defined(__x86_64__)
        lvl = LS_SIMD_SSE2; /* guaranteed on x86_64 */
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        unsigned int max_leaf = __get_cpuid_max(0, NULL);
        if (max_leaf >= 1 && __get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
            if (ecx & (1u << 19)) lvl = LS_SIMD_SSE41;
            int has_osxsave = (ecx & (1u << 27)) != 0;
            int has_avx     = (ecx & (1u << 28)) != 0;
            if (has_osxsave && has_avx && max_leaf >= 7) {
                uint32_t xcr0_lo = 0, xcr0_hi = 0;
                __asm__ volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
                if ((xcr0_lo & 0x6u) == 0x6u) {
                    __cpuid_count(7, 0, eax, ebx, ecx, edx);
                    if (ebx & (1u << 5)) lvl = LS_SIMD_AVX2;
                }
            }
        }
#else
        lvl = LS_SIMD_NONE;
#endif
    }

    __atomic_store_n(&g_simd_level, lvl, __ATOMIC_RELEASE);
    return lvl;
}

#if defined(__x86_64__)

__attribute__((target("avx2")))
static void copy_row_nt_avx2(uint8_t *dst, const uint8_t *src, size_t n) {
    size_t i = 0;
    uintptr_t mis = (uintptr_t)dst & 31u;
    if (mis) {
        size_t pre = 32u - mis;
        if (pre > n) pre = n;
        memcpy(dst, src, pre);
        i = pre;
    }
    for (; i + 128u <= n; i += 128u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(src + i + 32));
        __m256i v2 = _mm256_loadu_si256((const __m256i *)(src + i + 64));
        __m256i v3 = _mm256_loadu_si256((const __m256i *)(src + i + 96));
        _mm256_stream_si256((__m256i *)(dst + i), v0);
        _mm256_stream_si256((__m256i *)(dst + i + 32), v1);
        _mm256_stream_si256((__m256i *)(dst + i + 64), v2);
        _mm256_stream_si256((__m256i *)(dst + i + 96), v3);
    }
    for (; i + 32u <= n; i += 32u) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(src + i));
        _mm256_stream_si256((__m256i *)(dst + i), v0);
    }
    if (i < n) memcpy(dst + i, src + i, n - i);
}

static void copy_row_nt_sse2(uint8_t *dst, const uint8_t *src, size_t n) {
    size_t i = 0;
    uintptr_t mis = (uintptr_t)dst & 15u;
    if (mis) {
        size_t pre = 16u - mis;
        if (pre > n) pre = n;
        memcpy(dst, src, pre);
        i = pre;
    }
    for (; i + 64u <= n; i += 64u) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(src + i));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(src + i + 16));
        __m128i v2 = _mm_loadu_si128((const __m128i *)(src + i + 32));
        __m128i v3 = _mm_loadu_si128((const __m128i *)(src + i + 48));
        _mm_stream_si128((__m128i *)(dst + i), v0);
        _mm_stream_si128((__m128i *)(dst + i + 16), v1);
        _mm_stream_si128((__m128i *)(dst + i + 32), v2);
        _mm_stream_si128((__m128i *)(dst + i + 48), v3);
    }
    for (; i + 16u <= n; i += 16u) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(src + i));
        _mm_stream_si128((__m128i *)(dst + i), v0);
    }
    if (i < n) memcpy(dst + i, src + i, n - i);
}

static void copy_stripe_nt(uint8_t *dst, size_t ds,
                           const uint8_t *src, size_t ss,
                           size_t rb, unsigned y0, unsigned y1, int lvl) {
    if (y0 >= y1) return;
    if (ds == rb && ss == rb) {
        size_t bytes = (size_t)(y1 - y0) * rb;
        if (lvl >= LS_SIMD_AVX2) copy_row_nt_avx2(dst + (size_t)y0 * ds, src + (size_t)y0 * ss, bytes);
        else                     copy_row_nt_sse2(dst + (size_t)y0 * ds, src + (size_t)y0 * ss, bytes);
    } else if (lvl >= LS_SIMD_AVX2) {
        for (unsigned y = y0; y < y1; y++)
            copy_row_nt_avx2(dst + (size_t)y * ds, src + (size_t)y * ss, rb);
    } else {
        for (unsigned y = y0; y < y1; y++)
            copy_row_nt_sse2(dst + (size_t)y * ds, src + (size_t)y * ss, rb);
    }
    _mm_sfence();
}

__attribute__((target("avx2")))
static void read_wc_avx2(uint8_t *dst, const uint8_t *src, size_t n) {
    size_t i = 0;
    uintptr_t mis = (uintptr_t)src & 31u;
    if (mis) {
        size_t pre = 32u - mis;
        if (pre > n) pre = n;
        memcpy(dst, src, pre);
        i = pre;
    }
    for (; i + 128u <= n; i += 128u) {
        __m256i v0 = _mm256_stream_load_si256((const __m256i *)(src + i));
        __m256i v1 = _mm256_stream_load_si256((const __m256i *)(src + i + 32));
        __m256i v2 = _mm256_stream_load_si256((const __m256i *)(src + i + 64));
        __m256i v3 = _mm256_stream_load_si256((const __m256i *)(src + i + 96));
        _mm256_storeu_si256((__m256i *)(dst + i), v0);
        _mm256_storeu_si256((__m256i *)(dst + i + 32), v1);
        _mm256_storeu_si256((__m256i *)(dst + i + 64), v2);
        _mm256_storeu_si256((__m256i *)(dst + i + 96), v3);
    }
    for (; i + 32u <= n; i += 32u) {
        __m256i v0 = _mm256_stream_load_si256((const __m256i *)(src + i));
        _mm256_storeu_si256((__m256i *)(dst + i), v0);
    }
    if (i < n) memcpy(dst + i, src + i, n - i);
}

__attribute__((target("sse4.1")))
static void read_wc_sse41(uint8_t *dst, const uint8_t *src, size_t n) {
    size_t i = 0;
    uintptr_t mis = (uintptr_t)src & 15u;
    if (mis) {
        size_t pre = 16u - mis;
        if (pre > n) pre = n;
        memcpy(dst, src, pre);
        i = pre;
    }
    for (; i + 64u <= n; i += 64u) {
        __m128i v0 = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i));
        __m128i v1 = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i + 16));
        __m128i v2 = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i + 32));
        __m128i v3 = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i + 48));
        _mm_storeu_si128((__m128i *)(dst + i), v0);
        _mm_storeu_si128((__m128i *)(dst + i + 16), v1);
        _mm_storeu_si128((__m128i *)(dst + i + 32), v2);
        _mm_storeu_si128((__m128i *)(dst + i + 48), v3);
    }
    for (; i + 16u <= n; i += 16u) {
        __m128i v0 = _mm_stream_load_si128((__m128i *)(uintptr_t)(src + i));
        _mm_storeu_si128((__m128i *)(dst + i), v0);
    }
    if (i < n) memcpy(dst + i, src + i, n - i);
}

#endif /* __x86_64__ */

void ls_vpu_copy_plane_nt(uint8_t *dst, size_t dst_stride,
                          const uint8_t *src, size_t src_stride,
                          size_t row_bytes, unsigned height) {
    if (!dst || !src || row_bytes == 0 || height == 0) return;

    int lvl = detect_simd_level();
    size_t total = row_bytes * (size_t)height;

#if defined(__x86_64__)
    if (lvl >= LS_SIMD_SSE2 && total >= 256u * 1024u) {
        if (total >= 2u * 1024u * 1024u && height >= 16u) {
            dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
            dispatch_apply(4, q, ^(size_t idx) {
                unsigned y0 = (unsigned)((uint64_t)height * idx / 4u);
                unsigned y1 = (unsigned)((uint64_t)height * (idx + 1u) / 4u);
                copy_stripe_nt(dst, dst_stride, src, src_stride, row_bytes, y0, y1, lvl);
            });
        } else {
            copy_stripe_nt(dst, dst_stride, src, src_stride, row_bytes, 0, height, lvl);
        }
        return;
    }
#endif

    if (dst_stride == row_bytes && src_stride == row_bytes) {
        memcpy(dst, src, total);
    } else {
        for (unsigned y = 0; y < height; y++) {
            memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * src_stride, row_bytes);
        }
    }
}

void ls_vpu_read_wc(uint8_t *dst, const uint8_t *src, size_t len) {
    if (!dst || !src || len == 0) return;
#if defined(__x86_64__)
    int lvl = detect_simd_level();
    if (len >= 64u) {
        if (lvl >= LS_SIMD_AVX2) {
            read_wc_avx2(dst, src, len);
            return;
        }
        if (lvl >= LS_SIMD_SSE41) {
            read_wc_sse41(dst, src, len);
            return;
        }
    }
#endif
    memcpy(dst, src, len);
}

/* ---- BGRA -> NV12 (BT.709 video range, exact match to scalar formula) ---- */
static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void bgra_to_nv12_scalar_rows(const uint8_t *bgra, size_t b_stride,
                                     uint8_t *dst_y, uint8_t *dst_uv,
                                     int w, int h, int r_start, int r_end) {
    for (int r = r_start; r < r_end; r += 2) {
        int r1_idx = (r + 1 < h) ? (r + 1) : r;
        const uint8_t *r0 = bgra + (size_t)r * b_stride;
        const uint8_t *r1 = bgra + (size_t)r1_idx * b_stride;
        uint8_t *y0 = dst_y + (size_t)r * (size_t)w;
        uint8_t *y1 = (r + 1 < h) ? (dst_y + (size_t)(r + 1) * (size_t)w) : NULL;
        uint8_t *uv = dst_uv + (size_t)(r / 2) * (size_t)w;

        for (int c = 0; c < w; c += 2) {
            int c1 = (c + 1 < w) ? (c + 1) : c;
            int b00 = r0[c  * 4 + 0], g00 = r0[c  * 4 + 1], r00 = r0[c  * 4 + 2];
            int b01 = r0[c1 * 4 + 0], g01 = r0[c1 * 4 + 1], r01 = r0[c1 * 4 + 2];
            int b10 = r1[c  * 4 + 0], g10 = r1[c  * 4 + 1], r10 = r1[c  * 4 + 2];
            int b11 = r1[c1 * 4 + 0], g11 = r1[c1 * 4 + 1], r11 = r1[c1 * 4 + 2];

            y0[c] = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
            if (c1 != c) y0[c1] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
            if (y1) {
                y1[c] = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
                if (c1 != c) y1[c1] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);
            }

            int B = (b00 + b01 + b10 + b11 + 2) >> 2;
            int G = (g00 + g01 + g10 + g11 + 2) >> 2;
            int R = (r00 + r01 + r10 + r11 + 2) >> 2;
            uv[c] = clamp_u8(((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128);
            if (c + 1 < w) uv[c + 1] = clamp_u8(((112 * R - 102 * G - 10 * B + 128) >> 8) + 128);
        }
    }
}

#if defined(__x86_64__)

__attribute__((target("avx2")))
static void bgra_to_nv12_avx2_rows(const uint8_t *bgra, size_t b_stride,
                                   uint8_t *dst_y, uint8_t *dst_uv,
                                   int w, int h, int r_start, int r_end) {
    /* Extract B, G, R into 16x uint16 lanes from 64 BGRA bytes (16 pixels):
     * lo128 = [px0..3, px8..11], hi128 = [px4..7, px12..15].
     * All Y intermediates fit in uint16_t (max 56,228 <= 65,535), and all
     * U/V intermediates fit in int16_t ([-28,687..+28,688]) -> bit-exact! */
    const __m256i shuf_b_lo = _mm256_setr_epi8(
        0,-1, 4,-1, 8,-1, 12,-1, -1,-1,-1,-1,-1,-1,-1,-1,
        0,-1, 4,-1, 8,-1, 12,-1, -1,-1,-1,-1,-1,-1,-1,-1);
    const __m256i shuf_g_lo = _mm256_setr_epi8(
        1,-1, 5,-1, 9,-1, 13,-1, -1,-1,-1,-1,-1,-1,-1,-1,
        1,-1, 5,-1, 9,-1, 13,-1, -1,-1,-1,-1,-1,-1,-1,-1);
    const __m256i shuf_r_lo = _mm256_setr_epi8(
        2,-1, 6,-1, 10,-1, 14,-1, -1,-1,-1,-1,-1,-1,-1,-1,
        2,-1, 6,-1, 10,-1, 14,-1, -1,-1,-1,-1,-1,-1,-1,-1);
    const __m256i shuf_b_hi = _mm256_setr_epi8(
        -1,-1,-1,-1,-1,-1,-1,-1, 0,-1, 4,-1, 8,-1, 12,-1,
        -1,-1,-1,-1,-1,-1,-1,-1, 0,-1, 4,-1, 8,-1, 12,-1);
    const __m256i shuf_g_hi = _mm256_setr_epi8(
        -1,-1,-1,-1,-1,-1,-1,-1, 1,-1, 5,-1, 9,-1, 13,-1,
        -1,-1,-1,-1,-1,-1,-1,-1, 1,-1, 5,-1, 9,-1, 13,-1);
    const __m256i shuf_r_hi = _mm256_setr_epi8(
        -1,-1,-1,-1,-1,-1,-1,-1, 2,-1, 6,-1, 10,-1, 14,-1,
        -1,-1,-1,-1,-1,-1,-1,-1, 2,-1, 6,-1, 10,-1, 14,-1);

    const __m256i c16_u16  = _mm256_set1_epi16(16);
    const __m256i c47_u16  = _mm256_set1_epi16(47);
    const __m256i c157_u16 = _mm256_set1_epi16(157);
    const __m256i c128_u16 = _mm256_set1_epi16(128);
    const __m256i c112_i16 = _mm256_set1_epi16(112);
    const __m256i c87_i16  = _mm256_set1_epi16(87);
    const __m256i c26_i16  = _mm256_set1_epi16(26);
    const __m256i c102_i16 = _mm256_set1_epi16(102);
    const __m256i c10_i16  = _mm256_set1_epi16(10);
    const __m256i c1_i16   = _mm256_set1_epi16(1);
    const __m256i c2_i32   = _mm256_set1_epi32(2);
    const __m256i perm_ord = _mm256_setr_epi32(0, 4, 1, 5, 2, 6, 3, 7);

    for (int r = r_start; r < r_end; r += 2) {
        int r1_idx = (r + 1 < h) ? (r + 1) : r;
        const uint8_t *row0 = bgra + (size_t)r * b_stride;
        const uint8_t *row1 = bgra + (size_t)r1_idx * b_stride;
        uint8_t *y0 = dst_y + (size_t)r * (size_t)w;
        uint8_t *y1 = (r + 1 < h) ? (dst_y + (size_t)(r + 1) * (size_t)w) : NULL;
        uint8_t *uv = dst_uv + (size_t)(r / 2) * (size_t)w;

        int c = 0;
        for (; c + 16 <= w; c += 16) {
            __m256i a0 = _mm256_loadu_si256((const __m256i *)(row0 + c * 4));
            __m256i b0 = _mm256_loadu_si256((const __m256i *)(row0 + c * 4 + 32));
            __m256i B0 = _mm256_or_si256(_mm256_shuffle_epi8(a0, shuf_b_lo), _mm256_shuffle_epi8(b0, shuf_b_hi));
            __m256i G0 = _mm256_or_si256(_mm256_shuffle_epi8(a0, shuf_g_lo), _mm256_shuffle_epi8(b0, shuf_g_hi));
            __m256i R0 = _mm256_or_si256(_mm256_shuffle_epi8(a0, shuf_r_lo), _mm256_shuffle_epi8(b0, shuf_r_hi));

            __m256i Y0_16 = _mm256_add_epi16(
                _mm256_srli_epi16(
                    _mm256_add_epi16(
                        _mm256_add_epi16(_mm256_slli_epi16(B0, 4), _mm256_mullo_epi16(G0, c157_u16)),
                        _mm256_add_epi16(_mm256_mullo_epi16(R0, c47_u16), c128_u16)),
                    8),
                c16_u16);

            __m256i a1 = _mm256_loadu_si256((const __m256i *)(row1 + c * 4));
            __m256i b1 = _mm256_loadu_si256((const __m256i *)(row1 + c * 4 + 32));
            __m256i B1 = _mm256_or_si256(_mm256_shuffle_epi8(a1, shuf_b_lo), _mm256_shuffle_epi8(b1, shuf_b_hi));
            __m256i G1 = _mm256_or_si256(_mm256_shuffle_epi8(a1, shuf_g_lo), _mm256_shuffle_epi8(b1, shuf_g_hi));
            __m256i R1 = _mm256_or_si256(_mm256_shuffle_epi8(a1, shuf_r_lo), _mm256_shuffle_epi8(b1, shuf_r_hi));

            __m256i Y1_16 = _mm256_add_epi16(
                _mm256_srli_epi16(
                    _mm256_add_epi16(
                        _mm256_add_epi16(_mm256_slli_epi16(B1, 4), _mm256_mullo_epi16(G1, c157_u16)),
                        _mm256_add_epi16(_mm256_mullo_epi16(R1, c47_u16), c128_u16)),
                    8),
                c16_u16);

            __m256i Y01 = _mm256_permutevar8x32_epi32(_mm256_packus_epi16(Y0_16, Y1_16), perm_ord);
            _mm_storeu_si128((__m128i *)(y0 + c), _mm256_castsi256_si128(Y01));
            if (y1) _mm_storeu_si128((__m128i *)(y1 + c), _mm256_extracti128_si256(Y01, 1));

            __m256i Bs = _mm256_srli_epi32(_mm256_add_epi32(_mm256_madd_epi16(_mm256_add_epi16(B0, B1), c1_i16), c2_i32), 2);
            __m256i Gs = _mm256_srli_epi32(_mm256_add_epi32(_mm256_madd_epi16(_mm256_add_epi16(G0, G1), c1_i16), c2_i32), 2);
            __m256i Rs = _mm256_srli_epi32(_mm256_add_epi32(_mm256_madd_epi16(_mm256_add_epi16(R0, R1), c1_i16), c2_i32), 2);
            __m256i Ba = _mm256_packs_epi32(Bs, Bs);
            __m256i Ga = _mm256_packs_epi32(Gs, Gs);
            __m256i Ra = _mm256_packs_epi32(Rs, Rs);

            __m256i U16 = _mm256_add_epi16(
                _mm256_srai_epi16(
                    _mm256_add_epi16(
                        _mm256_sub_epi16(_mm256_mullo_epi16(Ba, c112_i16), _mm256_mullo_epi16(Ga, c87_i16)),
                        _mm256_sub_epi16(c128_u16, _mm256_mullo_epi16(Ra, c26_i16))),
                    8),
                c128_u16);
            __m256i V16 = _mm256_add_epi16(
                _mm256_srai_epi16(
                    _mm256_add_epi16(
                        _mm256_sub_epi16(_mm256_mullo_epi16(Ra, c112_i16), _mm256_mullo_epi16(Ga, c102_i16)),
                        _mm256_sub_epi16(c128_u16, _mm256_mullo_epi16(Ba, c10_i16))),
                    8),
                c128_u16);

            __m256i U8 = _mm256_packus_epi16(U16, U16);
            __m256i V8 = _mm256_packus_epi16(V16, V16);
            __m256i UV = _mm256_permutevar8x32_epi32(_mm256_unpacklo_epi8(U8, V8), perm_ord);
            _mm_storeu_si128((__m128i *)(uv + c), _mm256_castsi256_si128(UV));
        }

        /* Remaining tail (< 16 columns) */
        for (; c < w; c += 2) {
            int c1 = (c + 1 < w) ? (c + 1) : c;
            int b00 = row0[c  * 4 + 0], g00 = row0[c  * 4 + 1], r00 = row0[c  * 4 + 2];
            int b01 = row0[c1 * 4 + 0], g01 = row0[c1 * 4 + 1], r01 = row0[c1 * 4 + 2];
            int b10 = row1[c  * 4 + 0], g10 = row1[c  * 4 + 1], r10 = row1[c  * 4 + 2];
            int b11 = row1[c1 * 4 + 0], g11 = row1[c1 * 4 + 1], r11 = row1[c1 * 4 + 2];

            y0[c] = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16);
            if (c1 != c) y0[c1] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16);
            if (y1) {
                y1[c] = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16);
                if (c1 != c) y1[c1] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16);
            }

            int B = (b00 + b01 + b10 + b11 + 2) >> 2;
            int G = (g00 + g01 + g10 + g11 + 2) >> 2;
            int R = (r00 + r01 + r10 + r11 + 2) >> 2;
            uv[c] = clamp_u8(((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128);
            if (c + 1 < w) uv[c + 1] = clamp_u8(((112 * R - 102 * G - 10 * B + 128) >> 8) + 128);
        }
    }
}

#endif /* __x86_64__ */

void ls_vpu_bgra_to_nv12(const uint8_t *bgra, size_t b_stride,
                         uint8_t *dst_y, uint8_t *dst_uv,
                         int w, int h) {
    if (!bgra || !dst_y || !dst_uv || w <= 0 || h <= 0) return;

    int lvl = detect_simd_level();
    int pairs = (h + 1) / 2;
    int use_mt = ((size_t)w * (size_t)h >= 512u * 512u && pairs >= 8);

#if defined(__x86_64__)
    if (lvl >= LS_SIMD_AVX2) {
        if (use_mt) {
            dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
            dispatch_apply(4, q, ^(size_t i) {
                int r0 = (int)((uint64_t)pairs * i / 4u) * 2;
                int r1 = (int)((uint64_t)pairs * (i + 1u) / 4u) * 2;
                if (r1 > h) r1 = h;
                bgra_to_nv12_avx2_rows(bgra, b_stride, dst_y, dst_uv, w, h, r0, r1);
            });
        } else {
            bgra_to_nv12_avx2_rows(bgra, b_stride, dst_y, dst_uv, w, h, 0, h);
        }
        return;
    }
#endif

    if (use_mt && lvl != LS_SIMD_NONE) {
        dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
        dispatch_apply(4, q, ^(size_t i) {
            int r0 = (int)((uint64_t)pairs * i / 4u) * 2;
            int r1 = (int)((uint64_t)pairs * (i + 1u) / 4u) * 2;
            if (r1 > h) r1 = h;
            bgra_to_nv12_scalar_rows(bgra, b_stride, dst_y, dst_uv, w, h, r0, r1);
        });
    } else {
        bgra_to_nv12_scalar_rows(bgra, b_stride, dst_y, dst_uv, w, h, 0, h);
    }
}

/* ---- 10-bit P010 (MSB-aligned [15:6]) BT.709 video-range converters ---- */
static inline uint16_t clamp_p010(int v) {
    if (v < 0) v = 0;
    else if (v > 1023) v = 1023;
    return (uint16_t)(v << 6);
}

static inline uint16_t rgb10_to_y_p010(int r, int g, int b) {
    /* BT.709 video range: Y in [64..940], exact 16-bit fixed-point scaling */
    return clamp_p010(((11931 * r + 40136 * g + 4052 * b + 32768) >> 16) + 64);
}

static inline uint16_t rgb10_to_u_p010(int r, int g, int b) {
    /* BT.709 video range: Cb in [64..960], neutral gray = 512 */
    return clamp_p010(((-6577 * r - 22126 * g + 28703 * b + 32768) >> 16) + 512);
}

static inline uint16_t rgb10_to_v_p010(int r, int g, int b) {
    /* BT.709 video range: Cr in [64..960], neutral gray = 512 */
    return clamp_p010(((28703 * r - 26071 * g - 2632 * b + 32768) >> 16) + 512);
}

static void bgra_to_p010_rows(const uint8_t *bgra, size_t b_stride,
                              uint16_t *dst_y, uint16_t *dst_uv,
                              int w, int h, int r_start, int r_end) {
    size_t uv_w = (size_t)((w + 1) / 2) * 2u;
    for (int r = r_start; r < r_end; r += 2) {
        int r1_idx = (r + 1 < h) ? (r + 1) : r;
        const uint8_t *r0 = bgra + (size_t)r * b_stride;
        const uint8_t *r1 = bgra + (size_t)r1_idx * b_stride;
        uint16_t *y0 = dst_y + (size_t)r * (size_t)w;
        uint16_t *y1 = (r + 1 < h) ? (dst_y + (size_t)(r + 1) * (size_t)w) : NULL;
        uint16_t *uv = dst_uv + (size_t)(r / 2) * uv_w;

        for (int c = 0; c < w; c += 2) {
            int c1 = (c + 1 < w) ? (c + 1) : c;
            int b00 = (r0[c  * 4 + 0] << 2) | (r0[c  * 4 + 0] >> 6);
            int g00 = (r0[c  * 4 + 1] << 2) | (r0[c  * 4 + 1] >> 6);
            int r00 = (r0[c  * 4 + 2] << 2) | (r0[c  * 4 + 2] >> 6);
            int b01 = (r0[c1 * 4 + 0] << 2) | (r0[c1 * 4 + 0] >> 6);
            int g01 = (r0[c1 * 4 + 1] << 2) | (r0[c1 * 4 + 1] >> 6);
            int r01 = (r0[c1 * 4 + 2] << 2) | (r0[c1 * 4 + 2] >> 6);
            int b10 = (r1[c  * 4 + 0] << 2) | (r1[c  * 4 + 0] >> 6);
            int g10 = (r1[c  * 4 + 1] << 2) | (r1[c  * 4 + 1] >> 6);
            int r10 = (r1[c  * 4 + 2] << 2) | (r1[c  * 4 + 2] >> 6);
            int b11 = (r1[c1 * 4 + 0] << 2) | (r1[c1 * 4 + 0] >> 6);
            int g11 = (r1[c1 * 4 + 1] << 2) | (r1[c1 * 4 + 1] >> 6);
            int r11 = (r1[c1 * 4 + 2] << 2) | (r1[c1 * 4 + 2] >> 6);

            y0[c] = rgb10_to_y_p010(r00, g00, b00);
            if (c1 != c) y0[c1] = rgb10_to_y_p010(r01, g01, b01);
            if (y1) {
                y1[c] = rgb10_to_y_p010(r10, g10, b10);
                if (c1 != c) y1[c1] = rgb10_to_y_p010(r11, g11, b11);
            }

            int B = (b00 + b01 + b10 + b11 + 2) >> 2;
            int G = (g00 + g01 + g10 + g11 + 2) >> 2;
            int R = (r00 + r01 + r10 + r11 + 2) >> 2;
            uv[c]     = rgb10_to_u_p010(R, G, B);
            uv[c + 1] = rgb10_to_v_p010(R, G, B);
        }
    }
}

static void l10r_to_p010_rows(const uint8_t *l10r, size_t stride,
                              uint16_t *dst_y, uint16_t *dst_uv,
                              int w, int h, int r_start, int r_end) {
    size_t uv_w = (size_t)((w + 1) / 2) * 2u;
    for (int r = r_start; r < r_end; r += 2) {
        int r1_idx = (r + 1 < h) ? (r + 1) : r;
        const uint32_t *r0 = (const uint32_t *)(l10r + (size_t)r * stride);
        const uint32_t *r1 = (const uint32_t *)(l10r + (size_t)r1_idx * stride);
        uint16_t *y0 = dst_y + (size_t)r * (size_t)w;
        uint16_t *y1 = (r + 1 < h) ? (dst_y + (size_t)(r + 1) * (size_t)w) : NULL;
        uint16_t *uv = dst_uv + (size_t)(r / 2) * uv_w;

        for (int c = 0; c < w; c += 2) {
            int c1 = (c + 1 < w) ? (c + 1) : c;
            uint32_t p00 = r0[c],  p01 = r0[c1];
            uint32_t p10 = r1[c],  p11 = r1[c1];
            int b00 = (int)(p00 & 0x3ffu), g00 = (int)((p00 >> 10) & 0x3ffu), r00 = (int)((p00 >> 20) & 0x3ffu);
            int b01 = (int)(p01 & 0x3ffu), g01 = (int)((p01 >> 10) & 0x3ffu), r01 = (int)((p01 >> 20) & 0x3ffu);
            int b10 = (int)(p10 & 0x3ffu), g10 = (int)((p10 >> 10) & 0x3ffu), r10 = (int)((p10 >> 20) & 0x3ffu);
            int b11 = (int)(p11 & 0x3ffu), g11 = (int)((p11 >> 10) & 0x3ffu), r11 = (int)((p11 >> 20) & 0x3ffu);

            y0[c] = rgb10_to_y_p010(r00, g00, b00);
            if (c1 != c) y0[c1] = rgb10_to_y_p010(r01, g01, b01);
            if (y1) {
                y1[c] = rgb10_to_y_p010(r10, g10, b10);
                if (c1 != c) y1[c1] = rgb10_to_y_p010(r11, g11, b11);
            }

            int B = (b00 + b01 + b10 + b11 + 2) >> 2;
            int G = (g00 + g01 + g10 + g11 + 2) >> 2;
            int R = (r00 + r01 + r10 + r11 + 2) >> 2;
            uv[c]     = rgb10_to_u_p010(R, G, B);
            uv[c + 1] = rgb10_to_v_p010(R, G, B);
        }
    }
}

void ls_vpu_bgra_to_p010(const uint8_t *bgra, size_t b_stride,
                         uint16_t *dst_y, uint16_t *dst_uv,
                         int w, int h) {
    if (!bgra || !dst_y || !dst_uv || w <= 0 || h <= 0) return;
    int pairs = (h + 1) / 2;
    if ((size_t)w * (size_t)h >= 512u * 512u && pairs >= 8 && detect_simd_level() != LS_SIMD_NONE) {
        dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
        dispatch_apply(4, q, ^(size_t i) {
            int r0 = (int)((uint64_t)pairs * i / 4u) * 2;
            int r1 = (int)((uint64_t)pairs * (i + 1u) / 4u) * 2;
            if (r1 > h) r1 = h;
            bgra_to_p010_rows(bgra, b_stride, dst_y, dst_uv, w, h, r0, r1);
        });
    } else {
        bgra_to_p010_rows(bgra, b_stride, dst_y, dst_uv, w, h, 0, h);
    }
}

void ls_vpu_l10r_to_p010(const uint8_t *l10r, size_t stride,
                         uint16_t *dst_y, uint16_t *dst_uv,
                         int w, int h) {
    if (!l10r || !dst_y || !dst_uv || w <= 0 || h <= 0) return;
    int pairs = (h + 1) / 2;
    if ((size_t)w * (size_t)h >= 512u * 512u && pairs >= 8 && detect_simd_level() != LS_SIMD_NONE) {
        dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
        dispatch_apply(4, q, ^(size_t i) {
            int r0 = (int)((uint64_t)pairs * i / 4u) * 2;
            int r1 = (int)((uint64_t)pairs * (i + 1u) / 4u) * 2;
            if (r1 > h) r1 = h;
            l10r_to_p010_rows(l10r, stride, dst_y, dst_uv, w, h, r0, r1);
        });
    } else {
        l10r_to_p010_rows(l10r, stride, dst_y, dst_uv, w, h, 0, h);
    }
}
