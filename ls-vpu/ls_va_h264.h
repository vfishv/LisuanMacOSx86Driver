/*
 * ls-vpu/ls_va_h264.h — Lisuan 7G100 VC9000D H.264 VA-API hardware decoder
 *
 * Wraps the official Linux gf_drv_video.so (hosted via elfhost.c + lnxlibc.c)
 * over sandbox-safe IOAccelLsDRMClient (with /dev/dri/renderD128 fallback)
 * to decode H.264 NAL units into NV12 frames.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "parse/h264parse.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LSVA_MAX_SURFACES 18
#define LSVA_MAX_SLICES   256

typedef struct {
    int surf;
    int frame_num;
    int long_term_frame_idx;
    int top_poc, bot_poc;
    int mark[2];      /* 0=unused, 1=short-term, 2=long-term (top/bot) */
    int ref;          /* 0=unused, 1=short-term, 2=long-term */
    bool fields;
    bool nonexist;
} LsVaDpbRef;

typedef struct {
    H264Slice hdr;
    size_t offset;
    size_t size;
} LsVaSliceRec;

typedef struct {
    uint32_t cfg_id;
    uint32_t ctx_id;
    uint32_t surfs[LSVA_MAX_SURFACES];
    int n_surfs;
    unsigned coded_w, coded_h;
    int profile;

    H264Params params;
    H264PocState poc;

    LsVaDpbRef dpb[16];
    int ndpb;
    int max_long_term_frame_idx;
    int prev_ref_frame_num;
    int last_ref_surf;
    int last_top_poc, last_bot_poc;

    /* Pending access unit (slices for current picture) */
    uint8_t *au_buf;
    size_t au_len, au_cap;
    LsVaSliceRec slices[LSVA_MAX_SLICES];
    int n_slices;

    /* Most recently decoded surface */
    bool have_pic;
    int cur_surf;
    int cur_w, cur_h;
    int cur_x0, cur_y0;
    int cur_top_poc, cur_bot_poc;
    double last_hw_ms;
    bool verbose;
} LsVaH264Dec;

/* Check whether Lisuan 7G100 VPU hardware + gf_drv_video.so are available. */
bool ls_va_h264_available(void);

/* Open a new H.264 VA-API decode session for the given coded dimensions & profile_idc. */
int ls_va_h264_open(LsVaH264Dec *d, unsigned coded_w, unsigned coded_h, int profile_idc);

/* Close session and free VA-API config/context/surfaces (keeps global VA context alive). */
void ls_va_h264_close(LsVaH264Dec *d);

/* Feed one H.264 NAL unit (without Annex-B start code or length prefix).
 * Returns: 0 = ok (no picture ready yet), 1 = picture decoded, -1 = error. */
int ls_va_h264_nal(LsVaH264Dec *d, const uint8_t *nal, size_t len);

/* Flush any pending slices in the current access unit and decode the picture.
 * Returns: 0 = nothing pending, 1 = picture decoded, -1 = error. */
int ls_va_h264_flush(LsVaH264Dec *d);

/* Copy decoded NV12 frame (with SPS crop) from hardware surface into caller buffers. */
int ls_va_h264_copy_nv12(LsVaH264Dec *d, int surf,
                         uint8_t *dst_y, size_t dst_y_stride,
                         uint8_t *dst_uv, size_t dst_uv_stride,
                         unsigned w, unsigned h);

#ifdef __cplusplus
}
#endif
