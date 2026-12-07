/*
 * ls-vpu/ls_vpu_simd.h — Runtime-dispatched x86_64 SIMD pixel/buffer helpers
 *
 * Uses unprivileged CPUID + XGETBV (sandbox-safe, zero syscalls) to dispatch
 * AVX2 / SSE4.1 / SSE2 / scalar paths at runtime so portable -arch x86_64
 * builds run optimally on every Intel Mac.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Copy a 2D plane using non-temporal streaming stores (AVX2 VMOVNTDQ / SSE2 MOVNTDQ)
 * and 4-way GCD striping for large planes (>= 2 MiB), avoiding RFO cache thrashing
 * on IOSurface CVPixelBuffers and maximizing PCIe WC write-combining throughput.
 * Set LS_VPU_NO_SIMD=1 to force scalar memcpy for A/B testing. */
void ls_vpu_copy_plane_nt(uint8_t *dst, size_t dst_stride,
                          const uint8_t *src, size_t src_stride,
                          size_t row_bytes, unsigned height);

/* Read from Write-Combining (WC) BAR0 VRAM into cached host RAM using
 * VMOVNTDQA (AVX2) / MOVNTDQA (SSE4.1) streaming loads with memcpy fallback. */
void ls_vpu_read_wc(uint8_t *dst, const uint8_t *src, size_t len);

/* Convert 32BGRA to NV12 (BT.709 video range, 2x2 box-filtered chroma).
 * Single-pass 16-pixel planar AVX2 (bit-exact with scalar reference) with
 * 4-way GCD striping for >= 512x512 frames and scalar fallback on older CPUs. */
void ls_vpu_bgra_to_nv12(const uint8_t *bgra, size_t b_stride,
                         uint8_t *dst_y, uint8_t *dst_uv,
                         int w, int h);

/* Convert 32BGRA (8-bit RGB) to P010 (10-bit MSB-aligned BT.709 video range)
 * with 4-way GCD striping for >= 512x512 frames.
 * dst_y has w uint16_t/row; dst_uv has ((w + 1) / 2) * 2 uint16_t/row. */
void ls_vpu_bgra_to_p010(const uint8_t *bgra, size_t b_stride,
                         uint16_t *dst_y, uint16_t *dst_uv,
                         int w, int h);

/* Convert ARGB2101010LEPacked ('l10r', 10-bit RGB) to P010 (10-bit MSB-aligned
 * BT.709 video range) with 4-way GCD striping for >= 512x512 frames.
 * dst_y has w uint16_t/row; dst_uv has ((w + 1) / 2) * 2 uint16_t/row. */
void ls_vpu_l10r_to_p010(const uint8_t *l10r, size_t stride,
                         uint16_t *dst_y, uint16_t *dst_uv,
                         int w, int h);

#ifdef __cplusplus
}
#endif
