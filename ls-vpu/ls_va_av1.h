/*
 * ls-vpu/ls_va_av1.h — Lisuan 7G100 VC9000D AV1 8/10-bit VA-API hardware decoder
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "parse/av1parse.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LSVA_AV1_MAX_SURFACES 12
#define LSVA_AV1_MAX_TILES    256

typedef struct {
    uint32_t cfg_id;
    uint32_t ctx_id;
    uint32_t surfs[LSVA_AV1_MAX_SURFACES];
    int n_surfs;
    unsigned coded_w, coded_h;
    int bit_depth; /* 8 or 10 */

    Av1ParserState ps;
    int ref_surf[8]; /* index into surfs[], or -1 */

    bool have_pic;
    int cur_surf;
    int cur_w, cur_h;
    double last_hw_ms;
    bool verbose;
} LsVaAv1Dec;

bool ls_va_av1_available(void);
int  ls_va_av1_open(LsVaAv1Dec *d, unsigned coded_w, unsigned coded_h, int bit_depth);
void ls_va_av1_close(LsVaAv1Dec *d);

/* Decode one AV1 Temporal Unit (one or more OBUs).
 * Returns: 1 = displayable picture ready in d->cur_surf, 0 = no displayable frame, -1 = error. */
int  ls_va_av1_decode_tu(LsVaAv1Dec *d, const uint8_t *tu, size_t len);

/* Copy decoded NV12 (8-bit) or P010 (10-bit) frame from hardware surface. */
int  ls_va_av1_copy_frame(LsVaAv1Dec *d, int surf,
                          uint8_t *dst_y, size_t dst_y_stride,
                          uint8_t *dst_uv, size_t dst_uv_stride,
                          unsigned w, unsigned h);

#ifdef __cplusplus
}
#endif
