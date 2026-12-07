/*
 * ls-vpu/ls_va_enc.h — Lisuan 7G100 VC9000E VA-API hardware video encoder
 *
 * Shares the global gf_drv_video.so + IOAccelLsDRMClient VA-API context initialized
 * by ls_va_h264.c. Supports H.264 (Phase 1), with HEVC / AV1 planned in Phase 3.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LSVA_ENC_H264 = 0,
    LSVA_ENC_HEVC = 1,
    LSVA_ENC_AV1  = 2,
} LsVaEncCodec;

typedef struct {
    LsVaEncCodec codec;
    uint32_t width;
    uint32_t height;
    uint32_t fps_num;      /* default 30 */
    uint32_t fps_den;      /* default 1 */
    uint32_t bitrate;      /* bps; 0 = CQP mode */
    uint32_t gop_size;     /* keyframe interval; default 60 */
    uint32_t init_qp;      /* initial / CQP QP; default 26 */
    int profile;           /* 0 = default (H264Main / HEVCMain) */
    uint8_t bit_depth;     /* 0 or 8 = 8-bit NV12; 10 = 10-bit P010 (HEVC Main10) */
    bool verbose;
} LsVaEncConfig;

typedef struct {
    LsVaEncConfig cfg;
    uint8_t bit_depth;     /* effective bit depth: 8 or 10 */
    uint32_t cfg_id;
    uint32_t ctx_id;
    uint32_t coded_w, coded_h;
    uint32_t in_surf;
    uint32_t recon_surfs[4];
    int n_recon;
    int recon_idx;
    uint32_t coded_buf;
    uint32_t coded_buf_size;
    uint32_t frame_num;
    uint32_t pic_order_cnt;
    uint32_t idr_pic_id;
    uint32_t last_ref_surf;
    uint32_t last_ref_frame_num;
    uint32_t last_ref_poc;
    bool seq_sent;
    double last_hw_ms;
} LsVaEnc;

/* Probe VA-API encoder profiles/entrypoints. If verbose, prints full capability list.
 * Returns true if at least one VAEntrypointEncSlice profile is available. */
bool ls_va_enc_probe(bool verbose);

/* Open a hardware encode session. Returns 0 on success, -1 on error. */
int ls_va_enc_open(LsVaEnc *e, const LsVaEncConfig *cfg);

/* Close session and free VA-API resources. */
void ls_va_enc_close(LsVaEnc *e);

/* Encode one NV12 frame (8-bit session). Caller must free(*out_data).
 * Returns 0 on success, -1 on error. */
int ls_va_enc_encode_nv12(LsVaEnc *e,
                          const uint8_t *src_y, size_t y_stride,
                          const uint8_t *src_uv, size_t uv_stride,
                          bool force_idr,
                          uint8_t **out_data, size_t *out_size,
                          bool *out_is_keyframe);

/* Encode one P010 frame (10-bit MSB-aligned YUV420 bi-planar, HEVC Main10).
 * y_stride and uv_stride are in bytes. Caller must free(*out_data).
 * Returns 0 on success, -1 on error. */
int ls_va_enc_encode_p010(LsVaEnc *e,
                          const uint16_t *src_y, size_t y_stride,
                          const uint16_t *src_uv, size_t uv_stride,
                          bool force_idr,
                          uint8_t **out_data, size_t *out_size,
                          bool *out_is_keyframe);

#ifdef __cplusplus
}
#endif
