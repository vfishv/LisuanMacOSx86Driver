/*
 * ls-vpu/ls_va_hevc.h — Lisuan 7G100 VC9000D HEVC (H.265) 8/10-bit VA-API hardware decoder
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "parse/hevcparse.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LSVA_HEVC_MAX_SURFACES 18
#define LSVA_HEVC_MAX_SLICES   256

typedef struct {
    int surf;
    int poc;
    bool valid;
    bool is_lt;
} LsVaHevcDpbRef;

typedef struct {
    HevcSlice hdr;
    size_t offset;
    size_t size;
} LsVaHevcSliceRec;

typedef struct {
    uint32_t cfg_id;
    uint32_t ctx_id;
    uint32_t surfs[LSVA_HEVC_MAX_SURFACES];
    int n_surfs;
    unsigned coded_w, coded_h;
    int bit_depth; /* 8 or 10 */

    HevcParams params;
    HevcPocState poc;

    LsVaHevcDpbRef dpb[16];
    int ndpb;

    uint8_t *au_buf;
    size_t au_len, au_cap;
    LsVaHevcSliceRec slices[LSVA_HEVC_MAX_SLICES];
    int n_slices;

    bool have_pic;
    int cur_surf;
    int cur_w, cur_h;
    int cur_x0, cur_y0;
    int cur_poc;
    double last_hw_ms;
    bool verbose;
} LsVaHevcDec;

bool ls_va_hevc_available(void);
int  ls_va_hevc_open(LsVaHevcDec *d, unsigned coded_w, unsigned coded_h, int bit_depth);
void ls_va_hevc_close(LsVaHevcDec *d);

int  ls_va_hevc_nal(LsVaHevcDec *d, const uint8_t *nal, size_t len);
int  ls_va_hevc_flush(LsVaHevcDec *d);

/* Copy decoded NV12 (8-bit, 1 byte/sample) or P010 (10-bit, 2 bytes/sample) with crop. */
int  ls_va_hevc_copy_frame(LsVaHevcDec *d, int surf,
                           uint8_t *dst_y, size_t dst_y_stride,
                           uint8_t *dst_uv, size_t dst_uv_stride,
                           unsigned w, unsigned h);

#ifdef __cplusplus
}
#endif
