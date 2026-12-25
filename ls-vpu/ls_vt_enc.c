/*
 * ls-vpu/ls_vt_enc.c — Lisuan 7G100 VC9000E VideoToolbox hardware video encoder
 *
 * Implements a CoreMedia/VideoToolbox VTVideoEncoder backed by LsVaEnc
 * (official Linux gf_drv_video.so VC9000E hosted via elfhost.c + IOAccelLsDRMClient).
 */
#include "ls_vt_enc.h"
#include "ls_va_enc.h"
#include "ls_vpu_simd.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    pthread_mutex_t lock;
    VTEncoderSessionRef session;
    FourCharCode codec;
    int width;
    int height;

    /* Session properties configured by caller */
    uint32_t bitrate;
    uint32_t fps_num;
    uint32_t gop_size;
    int      profile;        /* VAProfile: 0 = auto (H264Main / HEVCMain / Main10) */
    uint8_t  bit_depth;      /* 0 = auto, 8 = 8-bit NV12, 10 = 10-bit P010 (HEVC Main10) */
    bool     real_time;
    bool     allow_reorder;
    bool     low_latency;

    /* Encoder state */
    LsVaEnc  va;
    bool     va_open;
    bool     failed;
    CMVideoFormatDescriptionRef fmt;
    uint64_t frames_encoded;

    /* Reusable scratch buffers for format conversion */
    uint8_t  *nv12_y;
    uint8_t  *nv12_uv;
    size_t    nv12_cap;
    uint16_t *p010_y;
    uint16_t *p010_uv;
    size_t    p010_cap;
    bool      verbose;
} LsVTEncState;

static LsVTEncState *enc_state(CMBaseObjectRef obj) {
    return *(LsVTEncState **)CMBaseObjectGetDerivedStorage(obj);
}

/* ---- Supported property dictionary ---- */
static CFDictionaryRef make_prop_desc(CFStringRef type, CFStringRef rw) {
    const void *k[] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
    const void *v[] = { type, rw };
    return CFDictionaryCreate(kCFAllocatorDefault, k, v, 2,
                              &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
}

static CFDictionaryRef supported_properties(void) {
    static CFDictionaryRef dict = NULL;
    static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&once_lock);
    if (!dict) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(
            kCFAllocatorDefault, 16,
            &kCFTypeDictionaryKeyCallBacks,
            &kCFTypeDictionaryValueCallBacks);
        CFDictionaryRef num_rw = make_prop_desc(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadWrite);
        CFDictionaryRef bol_rw = make_prop_desc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadWrite);
        CFDictionaryRef bol_ro = make_prop_desc(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly);
        CFDictionaryRef str_rw = make_prop_desc(kVTPropertyType_Enumeration, kVTPropertyReadWriteStatus_ReadWrite);

        CFDictionarySetValue(d, kVTCompressionPropertyKey_AverageBitRate, num_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ConstantBitRate, num_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ExpectedFrameRate, num_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_MaxKeyFrameInterval, num_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, num_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_RealTime, bol_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_AllowFrameReordering, bol_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_ProfileLevel, str_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_H264EntropyMode, str_rw);
        CFDictionarySetValue(d, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, bol_rw);
        CFDictionarySetValue(d, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, bol_ro);

        CFRelease(num_rw);
        CFRelease(bol_rw);
        CFRelease(bol_ro);
        CFRelease(str_rw);
        dict = d;
    }
    pthread_mutex_unlock(&once_lock);
    return dict;
}

/* ---- Format conversion helpers ---- */
static void convert_bgra_to_nv12(const uint8_t *bgra, size_t b_stride,
                                 uint8_t *dst_y, uint8_t *dst_uv,
                                 int w, int h) {
    ls_vpu_bgra_to_nv12(bgra, b_stride, dst_y, dst_uv, w, h);
}

static void convert_nv12_to_p010(const uint8_t *src_y, size_t sy,
                                 const uint8_t *src_uv, size_t suv,
                                 uint16_t *dst_y, uint16_t *dst_uv,
                                 int w, int h) {
    for (int r = 0; r < h; r++) {
        const uint8_t *sr = src_y + (size_t)r * sy;
        uint16_t *dr = dst_y + (size_t)r * (size_t)w;
        for (int c = 0; c < w; c++) dr[c] = (uint16_t)((uint16_t)sr[c] << 8);
    }
    int uv_h = (h + 1) / 2;
    int uv_w = ((w + 1) / 2) * 2;
    for (int r = 0; r < uv_h; r++) {
        const uint8_t *sr = src_uv + (size_t)r * suv;
        uint16_t *dr = dst_uv + (size_t)r * (size_t)uv_w;
        for (int c = 0; c < uv_w; c++) dr[c] = (uint16_t)((uint16_t)sr[c] << 8);
    }
}

static void convert_p010_to_nv12(const uint16_t *src_y, size_t sy,
                                 const uint16_t *src_uv, size_t suv,
                                 uint8_t *dst_y, uint8_t *dst_uv,
                                 int w, int h) {
    const uint8_t *sy_b  = (const uint8_t *)src_y;
    const uint8_t *suv_b = (const uint8_t *)src_uv;
    for (int r = 0; r < h; r++) {
        const uint16_t *sr = (const uint16_t *)(sy_b + (size_t)r * sy);
        uint8_t *dr = dst_y + (size_t)r * (size_t)w;
        for (int c = 0; c < w; c++) {
            uint32_t q = ((uint32_t)sr[c] + 128u) >> 8;
            dr[c] = (uint8_t)(q > 255u ? 255u : q);
        }
    }
    int uv_h = (h + 1) / 2;
    int uv_w = ((w + 1) / 2) * 2;
    for (int r = 0; r < uv_h; r++) {
        const uint16_t *sr = (const uint16_t *)(suv_b + (size_t)r * suv);
        uint8_t *dr = dst_uv + (size_t)r * (size_t)uv_w;
        for (int c = 0; c < uv_w; c++) {
            uint32_t q = ((uint32_t)sr[c] + 128u) >> 8;
            dr[c] = (uint8_t)(q > 255u ? 255u : q);
        }
    }
}

static void convert_l10r_to_nv12(const uint8_t *l10r, size_t stride,
                                 uint8_t *dst_y, uint8_t *dst_uv,
                                 int w, int h) {
    for (int r = 0; r < h; r += 2) {
        int r1_idx = (r + 1 < h) ? (r + 1) : r;
        const uint32_t *r0 = (const uint32_t *)(l10r + (size_t)r * stride);
        const uint32_t *r1 = (const uint32_t *)(l10r + (size_t)r1_idx * stride);
        uint8_t *y0 = dst_y + (size_t)r * (size_t)w;
        uint8_t *y1 = (r + 1 < h) ? (dst_y + (size_t)(r + 1) * (size_t)w) : NULL;
        uint8_t *uv = dst_uv + (size_t)(r / 2) * (size_t)w;

        for (int c = 0; c < w; c += 2) {
            int c1 = (c + 1 < w) ? (c + 1) : c;
            uint32_t p00 = r0[c], p01 = r0[c1], p10 = r1[c], p11 = r1[c1];
            int b00 = (int)((p00 >> 2) & 0xffu), g00 = (int)((p00 >> 12) & 0xffu), r00 = (int)((p00 >> 22) & 0xffu);
            int b01 = (int)((p01 >> 2) & 0xffu), g01 = (int)((p01 >> 12) & 0xffu), r01 = (int)((p01 >> 22) & 0xffu);
            int b10 = (int)((p10 >> 2) & 0xffu), g10 = (int)((p10 >> 12) & 0xffu), r10 = (int)((p10 >> 22) & 0xffu);
            int b11 = (int)((p11 >> 2) & 0xffu), g11 = (int)((p11 >> 12) & 0xffu), r11 = (int)((p11 >> 22) & 0xffu);

            int yv00 = ((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16;
            y0[c] = (uint8_t)(yv00 < 0 ? 0 : (yv00 > 255 ? 255 : yv00));
            if (c1 != c) {
                int yv01 = ((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16;
                y0[c1] = (uint8_t)(yv01 < 0 ? 0 : (yv01 > 255 ? 255 : yv01));
            }
            if (y1) {
                int yv10 = ((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16;
                y1[c] = (uint8_t)(yv10 < 0 ? 0 : (yv10 > 255 ? 255 : yv10));
                if (c1 != c) {
                    int yv11 = ((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16;
                    y1[c1] = (uint8_t)(yv11 < 0 ? 0 : (yv11 > 255 ? 255 : yv11));
                }
            }
            int B = (b00 + b01 + b10 + b11 + 2) >> 2;
            int G = (g00 + g01 + g10 + g11 + 2) >> 2;
            int R = (r00 + r01 + r10 + r11 + 2) >> 2;
            int u = ((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128;
            int v = ((112 * R - 102 * G - 10 * B + 128) >> 8) + 128;
            uv[c] = (uint8_t)(u < 0 ? 0 : (u > 255 ? 255 : u));
            if (c + 1 < w) uv[c + 1] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
    }
}

static void update_pixel_buffer_attributes(LsVTEncState *st) {
    if (!st || !st->session) return;
    int32_t fmts[6];
    int nfmts = 0;
    if (st->codec == kCMVideoCodecType_HEVC) {
        if (st->bit_depth > 8 || st->profile == 18) {
            /* Main10 selected: prefer 10-bit P010 ('x420') first for VT pixel buffer pools */
            fmts[0] = (int32_t)kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            fmts[1] = (int32_t)kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
            fmts[2] = (int32_t)kCVPixelFormatType_ARGB2101010LEPacked;
            fmts[3] = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            fmts[4] = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            fmts[5] = (int32_t)kCVPixelFormatType_32BGRA;
        } else {
            /* Default HEVC: keep 8-bit NV12 first while accepting 10-bit inputs directly */
            fmts[0] = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
            fmts[1] = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
            fmts[2] = (int32_t)kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            fmts[3] = (int32_t)kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
            fmts[4] = (int32_t)kCVPixelFormatType_32BGRA;
            fmts[5] = (int32_t)kCVPixelFormatType_ARGB2101010LEPacked;
        }
        nfmts = 6;
    } else {
        fmts[0] = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        fmts[1] = (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        fmts[2] = (int32_t)kCVPixelFormatType_32BGRA;
        nfmts = 3;
    }
    CFNumberRef fn[6];
    for (int i = 0; i < nfmts; i++)
        fn[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmts[i]);
    CFArrayRef fmt_arr = CFArrayCreate(kCFAllocatorDefault, (const void **)fn, nfmts, &kCFTypeArrayCallBacks);
    const void *ak[] = { kCVPixelBufferPixelFormatTypeKey };
    const void *av[] = { fmt_arr };
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, ak, av, 1,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    VTEncoderSessionSetPixelBufferAttributes(st->session, attrs);
    CFRelease(attrs);
    CFRelease(fmt_arr);
    for (int i = 0; i < nfmts; i++) CFRelease(fn[i]);
}

/* Optional backend hook: native pure-C shim overrides this to report VC9000E AV1 HW encode.
 * Legacy elfhost/gf_drv_video.so does not expose AV1 encode, so weak default returns false. */
__attribute__((weak))
bool ls_va_enc_has_av1(void) {
    return false;
}

/* ---- AV1 OBU parser + ISO-BMFF av1C FormatDescription builder ---- */
static bool av1_read_uleb128(const uint8_t *buf, size_t len, size_t *pos, uint32_t *out) {
    uint32_t val = 0;
    for (int i = 0; i < 8; i++) {
        if (*pos >= len) return false;
        uint8_t b = buf[(*pos)++];
        val |= (uint32_t)(b & 0x7fu) << (i * 7);
        if (!(b & 0x80u)) {
            *out = val;
            return true;
        }
    }
    return false;
}

static OSStatus build_av1_and_fmt(LsVTEncState *st,
                                  const uint8_t *raw_obu, size_t len,
                                  uint8_t **out_pkt, size_t *out_len) {
    uint8_t *pkt = (uint8_t *)malloc(len + 16);
    if (!pkt) return kVTVideoEncoderMalfunctionErr;
    size_t wpos = 0;

    const uint8_t *seq_obu = NULL;
    size_t seq_obu_len = 0;
    const uint8_t *seq_pl = NULL;
    size_t seq_pl_len = 0;

    size_t pos = 0;
    while (pos < len) {
        size_t obu_start = pos;
        uint8_t hdr = raw_obu[pos++];
        if (hdr & 0x80u) break; /* forbidden bit must be 0 */
        uint8_t obu_type = (hdr >> 3) & 0x0fu;
        bool has_ext  = (hdr & 0x04u) != 0;
        bool has_size = (hdr & 0x02u) != 0;
        if (has_ext) {
            if (pos >= len) break;
            pos++;
        }
        size_t pl_start = pos;
        size_t pl_len = 0;
        if (has_size) {
            uint32_t sz = 0;
            if (!av1_read_uleb128(raw_obu, len, &pos, &sz)) break;
            pl_start = pos;
            if (sz > len - pos) {
                pl_len = len - pos;
                pos = len;
            } else {
                pl_len = sz;
                pos += sz;
            }
        } else {
            pl_len = len - pos;
            pos = len;
        }
        size_t obu_len = pos - obu_start;

        if (obu_type == 1u && !seq_obu) { /* OBU_SEQUENCE_HEADER */
            seq_obu     = raw_obu + obu_start;
            seq_obu_len = obu_len;
            seq_pl      = raw_obu + pl_start;
            seq_pl_len  = pl_len;
        }
        /* ISO-BMFF AV1 §2.4: omit OBU_TEMPORAL_DELIMITER (type 2) inside MP4/CoreMedia samples */
        if (obu_type == 2u) continue;

        memcpy(pkt + wpos, raw_obu + obu_start, obu_len);
        wpos += obu_len;
    }

    if (!st->fmt && seq_obu && seq_obu_len > 0) {
        uint8_t seq_profile = 0u;
        uint8_t seq_level   = ((uint64_t)st->width * (uint64_t)st->height > 1920ULL * 1088ULL) ? 12u :
                              (((uint64_t)st->width * (uint64_t)st->height > 1280ULL * 720ULL) ? 8u : 4u);
        uint8_t seq_tier    = (seq_level > 7u) ? 1u : 0u;
        if (seq_pl && seq_pl_len >= 4) {
            seq_profile = (seq_pl[0] >> 5) & 0x07u;
            /* Fast parse when still_picture=0, reduced=0, timing=0, delay=0, op_cnt=0 (VC9000E layout) */
            if ((seq_pl[0] & 0x1fu) == 0u && (seq_pl[1] & 0xf0u) == 0u) {
                seq_level = (seq_pl[3] >> 3) & 0x1fu;
                seq_tier  = (seq_level > 7u) ? ((seq_pl[3] >> 2) & 0x01u) : 0u;
            }
        }

        size_t av1c_len = 4u + seq_obu_len;
        uint8_t *av1c = (uint8_t *)malloc(av1c_len);
        if (!av1c) {
            free(pkt);
            return kVTVideoEncoderMalfunctionErr;
        }
        av1c[0] = 0x81u; /* marker=1, version=1 */
        av1c[1] = (uint8_t)((seq_profile << 5) | (seq_level & 0x1fu));
        /* tier | high_bd=0 | twelve_bit=0 | mono=0 | sub_x=1 | sub_y=1 | csp=1 (CSP_VERTICAL) */
        av1c[2] = (uint8_t)((seq_tier << 7) | 0x0du);
        av1c[3] = 0x00u;
        memcpy(av1c + 4u, seq_obu, seq_obu_len);

        CFDataRef av1c_data = CFDataCreate(kCFAllocatorDefault, av1c, (CFIndex)av1c_len);
        free(av1c);
        if (!av1c_data) {
            free(pkt);
            return kVTVideoEncoderMalfunctionErr;
        }
        const void *ak = CFSTR("av1C"), *av = av1c_data;
        CFDictionaryRef atoms = CFDictionaryCreate(
            kCFAllocatorDefault, &ak, &av, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *ek = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, *ev = atoms;
        CFDictionaryRef exts = CFDictionaryCreate(
            kCFAllocatorDefault, &ek, &ev, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

        OSStatus fst = CMVideoFormatDescriptionCreate(
            kCFAllocatorDefault, kCMVideoCodecType_AV1,
            st->width, st->height, exts, &st->fmt);

        CFRelease(exts);
        CFRelease(atoms);
        CFRelease(av1c_data);
        if (fst != noErr) {
            free(pkt);
            return fst;
        }
    }

    if (!st->fmt || wpos == 0) {
        free(pkt);
        return kVTVideoEncoderMalfunctionErr;
    }

    *out_pkt = pkt;
    *out_len = wpos;
    return noErr;
}

/* ---- Annex-B -> AVCC/HVCC + H.264/HEVC FormatDescription builder ---- */
static OSStatus build_avcc_and_fmt(LsVTEncState *st,
                                   const uint8_t *annexb, size_t len,
                                   uint8_t **out_avcc, size_t *out_len) {
    bool is_hevc = (st->codec == kCMVideoCodecType_HEVC);
    const uint8_t *vps = NULL, *sps = NULL, *pps = NULL;
    size_t vps_len = 0, sps_len = 0, pps_len = 0;

    /* Worst case output size is <= len + 64 */
    uint8_t *avcc = (uint8_t *)malloc(len + 64);
    if (!avcc) return kVTVideoEncoderMalfunctionErr;
    size_t wpos = 0;

    size_t pos = 0;
    while (pos + 3 < len) {
        size_t sc = 0;
        if (annexb[pos] == 0 && annexb[pos + 1] == 0 && annexb[pos + 2] == 1) sc = 3;
        else if (pos + 4 <= len && annexb[pos] == 0 && annexb[pos + 1] == 0 &&
                 annexb[pos + 2] == 0 && annexb[pos + 3] == 1) sc = 4;
        if (!sc) { pos++; continue; }

        size_t nstart = pos + sc;
        size_t nend = nstart;
        while (nend + 3 < len) {
            if (annexb[nend] == 0 && annexb[nend + 1] == 0 &&
                (annexb[nend + 2] == 1 || (annexb[nend + 2] == 0 && annexb[nend + 3] == 1)))
                break;
            nend++;
        }
        if (nend + 3 >= len) nend = len;
        size_t nlen = nend - nstart;
        if (nlen > 0) {
            bool is_ps = false;
            if (is_hevc) {
                uint8_t ntype = (annexb[nstart] >> 1) & 0x3fu;
                if (ntype == 32) { vps = annexb + nstart; vps_len = nlen; is_ps = true; }
                else if (ntype == 33) { sps = annexb + nstart; sps_len = nlen; is_ps = true; }
                else if (ntype == 34) { pps = annexb + nstart; pps_len = nlen; is_ps = true; }
            } else {
                uint8_t ntype = annexb[nstart] & 0x1fu;
                if (ntype == 7) { sps = annexb + nstart; sps_len = nlen; is_ps = true; }
                else if (ntype == 8) { pps = annexb + nstart; pps_len = nlen; is_ps = true; }
            }
            if (!is_ps) {
                uint32_t l = (uint32_t)nlen;
                avcc[wpos + 0] = (uint8_t)(l >> 24);
                avcc[wpos + 1] = (uint8_t)(l >> 16);
                avcc[wpos + 2] = (uint8_t)(l >> 8);
                avcc[wpos + 3] = (uint8_t)(l);
                memcpy(avcc + wpos + 4, annexb + nstart, nlen);
                wpos += 4 + nlen;
            }
        }
        pos = nend;
    }

    if (!st->fmt) {
        if (is_hevc && vps && sps && pps && vps_len > 0 && sps_len > 0 && pps_len > 0) {
            const uint8_t *ps[3] = { vps, sps, pps };
            size_t pl[3] = { vps_len, sps_len, pps_len };
            OSStatus fst = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                kCFAllocatorDefault, 3, ps, pl, 4, NULL, &st->fmt);
            if (fst != noErr) {
                free(avcc);
                return fst;
            }
        } else if (!is_hevc && sps && pps && sps_len > 0 && pps_len > 0) {
            const uint8_t *ps[2] = { sps, pps };
            size_t pl[2] = { sps_len, pps_len };
            OSStatus fst = CMVideoFormatDescriptionCreateFromH264ParameterSets(
                kCFAllocatorDefault, 2, ps, pl, 4, &st->fmt);
            if (fst != noErr) {
                free(avcc);
                return fst;
            }
        }
    }

    if (!st->fmt || wpos == 0) {
        free(avcc);
        return kVTVideoEncoderMalfunctionErr;
    }

    *out_avcc = avcc;
    *out_len = wpos;
    return noErr;
}

/* ---- CMBaseClass callbacks ---- */
static OSStatus b_invalidate(CMBaseObjectRef obj) {
    LsVTEncState *st = enc_state(obj);
    if (!st) return noErr;
    pthread_mutex_lock(&st->lock);
    if (st->va_open) {
        ls_va_enc_close(&st->va);
        st->va_open = false;
    }
    if (st->fmt) {
        CFRelease(st->fmt);
        st->fmt = NULL;
    }
    free(st->nv12_y);  st->nv12_y = NULL;
    free(st->nv12_uv); st->nv12_uv = NULL;
    st->nv12_cap = 0;
    free(st->p010_y);  st->p010_y = NULL;
    free(st->p010_uv); st->p010_uv = NULL;
    st->p010_cap = 0;
    st->session = NULL;
    pthread_mutex_unlock(&st->lock);
    return noErr;
}

static void b_finalize(CMBaseObjectRef obj) {
    LsVTEncState *st = enc_state(obj);
    if (!st) return;
    b_invalidate(obj);
    pthread_mutex_destroy(&st->lock);
    free(st);
    *(LsVTEncState **)CMBaseObjectGetDerivedStorage(obj) = NULL;
}

static CFStringRef b_copy_debug_desc(CMBaseObjectRef obj) {
    LsVTEncState *st = enc_state(obj);
    int bd = st ? (st->va_open ? st->va.bit_depth : (st->bit_depth ? st->bit_depth : 8)) : 0;
    return CFStringCreateWithFormat(
        kCFAllocatorDefault, NULL,
        CFSTR("<LsVTEnc %p %dx%d %dbit frames=%llu>"),
        (void *)obj, st ? st->width : 0, st ? st->height : 0, bd,
        (unsigned long long)(st ? st->frames_encoded : 0));
}

static OSStatus b_set_property(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val) {
    LsVTEncState *st = enc_state(obj);
    if (!st || !key) return kVTParameterErr;

    pthread_mutex_lock(&st->lock);
    if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate) ||
        CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate)) {
        int32_t v = 0;
        if (val && CFGetTypeID(val) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &v) && v > 0) {
            st->bitrate = (uint32_t)v;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        double v = 0;
        if (val && CFGetTypeID(val) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)val, kCFNumberDoubleType, &v) && v >= 1.0) {
            st->fps_num = (uint32_t)(v + 0.5);
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
        int32_t v = 0;
        if (val && CFGetTypeID(val) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)val, kCFNumberSInt32Type, &v) && v > 0) {
            st->gop_size = (uint32_t)v;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) {
        double secs = 0;
        if (val && CFGetTypeID(val) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)val, kCFNumberDoubleType, &secs) && secs > 0.0) {
            uint32_t fps = st->fps_num ? st->fps_num : 30;
            st->gop_size = (uint32_t)(secs * fps + 0.5);
            if (st->gop_size < 1) st->gop_size = 1;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        st->real_time = (val == kCFBooleanTrue);
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        st->allow_reorder = (val == kCFBooleanTrue);
    } else if (CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) {
        st->low_latency = (val == kCFBooleanTrue);
    } else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
            CFStringRef s = (CFStringRef)val;
            if (st->codec == kCMVideoCodecType_AV1) {
                st->profile = 32; /* VAProfileAV1Profile0 (8-bit Main) */
                st->bit_depth = 8;
            } else if (st->codec == kCMVideoCodecType_HEVC) {
                if (CFStringFind(s, CFSTR("Main10"), 0).location != kCFNotFound) {
                    st->profile = 18; /* VAProfileHEVCMain10 */
                    st->bit_depth = 10;
                } else {
                    st->profile = 17; /* VAProfileHEVCMain */
                    st->bit_depth = 8;
                }
                if (st->session && !st->va_open) {
                    update_pixel_buffer_attributes(st);
                }
            } else if (CFStringFind(s, CFSTR("Baseline"), 0).location != kCFNotFound)
                st->profile = 13; /* VAProfileH264ConstrainedBaseline */
            else if (CFStringFind(s, CFSTR("High"), 0).location != kCFNotFound)
                st->profile = 7;  /* VAProfileH264High */
            else
                st->profile = 6;  /* VAProfileH264Main */
        }
    }
    pthread_mutex_unlock(&st->lock);
    return noErr;
}

static OSStatus b_copy_property(CMBaseObjectRef obj, CFStringRef key,
                                CFAllocatorRef alloc, void *val_out) {
    LsVTEncState *st = enc_state(obj);
    if (!st || !key || !val_out) return kVTParameterErr;

    if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
        *(CFBooleanRef *)val_out = (CFBooleanRef)CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        *(CFBooleanRef *)val_out = (CFBooleanRef)CFRetain(st->real_time ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        *(CFBooleanRef *)val_out = (CFBooleanRef)CFRetain(kCFBooleanFalse); /* IPPP low latency */
        return noErr;
    }
    if (CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) {
        *(CFBooleanRef *)val_out = (CFBooleanRef)CFRetain(st->low_latency ? kCFBooleanTrue : kCFBooleanFalse);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
        int32_t v = (int32_t)(st->bitrate ? st->bitrate : 4000000);
        *(CFNumberRef *)val_out = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        int32_t v = (int32_t)(st->fps_num ? st->fps_num : 30);
        *(CFNumberRef *)val_out = CFNumberCreate(alloc, kCFNumberSInt32Type, &v);
        return noErr;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (st->codec == kCMVideoCodecType_AV1) {
            return kCMBaseObjectError_ValueNotAvailable;
        }
        CFStringRef p = NULL;
        if (st->codec == kCMVideoCodecType_HEVC) {
            p = (st->profile == 18 || st->bit_depth > 8)
                ? kVTProfileLevel_HEVC_Main10_AutoLevel
                : kVTProfileLevel_HEVC_Main_AutoLevel;
        } else if (st->profile == 13) {
            p = kVTProfileLevel_H264_Baseline_AutoLevel;
        } else if (st->profile == 7) {
            p = kVTProfileLevel_H264_High_AutoLevel;
        } else {
            p = kVTProfileLevel_H264_Main_AutoLevel;
        }
        *(CFStringRef *)val_out = (CFStringRef)CFRetain(p);
        return noErr;
    }
    return kCMBaseObjectError_ValueNotAvailable;
}

/* ---- VTVideoEncoder callbacks ---- */
static OSStatus e_start_session(VTVideoEncoderRef enc, VTEncoderSessionRef session,
                                CMVideoDimensions dims) {
    LsVTEncState *st = enc_state(enc);
    if (!st || dims.width < 64 || dims.height < 64) return kVTParameterErr;

    pthread_mutex_lock(&st->lock);
    st->session = session;
    st->width   = dims.width;
    st->height  = dims.height;

    update_pixel_buffer_attributes(st);

    pthread_mutex_unlock(&st->lock);
    return noErr;
}

static OSStatus ensure_va_open(LsVTEncState *st) {
    if (st->va_open) return noErr;
    LsVaEncConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec     = (st->codec == kCMVideoCodecType_HEVC) ? LSVA_ENC_HEVC :
                    ((st->codec == kCMVideoCodecType_AV1) ? LSVA_ENC_AV1 : LSVA_ENC_H264);
    cfg.width     = (uint32_t)st->width;
    cfg.height    = (uint32_t)st->height;
    cfg.fps_num   = st->fps_num ? st->fps_num : 30;
    cfg.fps_den   = 1;
    cfg.bitrate   = st->bitrate ? st->bitrate : 4000000;
    cfg.gop_size  = st->gop_size ? st->gop_size : (cfg.fps_num * 2u);
    cfg.init_qp   = (st->codec == kCMVideoCodecType_AV1) ? 28u : 26u;
    cfg.profile   = st->profile;
    cfg.bit_depth = st->bit_depth;
    cfg.verbose   = st->verbose;

    if (ls_va_enc_open(&st->va, &cfg) != 0) {
        st->failed = true;
        return kVTVideoEncoderMalfunctionErr;
    }
    st->va_open = true;
    return noErr;
}

static bool ensure_nv12_scratch(LsVTEncState *st) {
    size_t need = (size_t)st->width * (size_t)st->height;
    if (st->nv12_cap >= need) return true;
    free(st->nv12_y);
    free(st->nv12_uv);
    size_t uv_w = (size_t)((st->width + 1) / 2) * 2u;
    size_t uv_h = (size_t)((st->height + 1) / 2);
    st->nv12_y  = (uint8_t *)malloc(need);
    st->nv12_uv = (uint8_t *)malloc(uv_w * uv_h);
    st->nv12_cap = (st->nv12_y && st->nv12_uv) ? need : 0;
    return st->nv12_cap >= need;
}

static bool ensure_p010_scratch(LsVTEncState *st) {
    size_t need = (size_t)st->width * (size_t)st->height;
    if (st->p010_cap >= need) return true;
    free(st->p010_y);
    free(st->p010_uv);
    size_t uv_w = (size_t)((st->width + 1) / 2) * 2u;
    size_t uv_h = (size_t)((st->height + 1) / 2);
    st->p010_y  = (uint16_t *)malloc(need * sizeof(uint16_t));
    st->p010_uv = (uint16_t *)malloc(uv_w * uv_h * sizeof(uint16_t));
    st->p010_cap = (st->p010_y && st->p010_uv) ? need : 0;
    return st->p010_cap >= need;
}

static OSStatus e_encode_frame(VTVideoEncoderRef enc, VTEncoderFrameRef frame,
                               CVImageBufferRef img, CMTime pts, CMTime dur,
                               CFDictionaryRef frameProps, VTEncodeInfoFlags *infoOut) {
    LsVTEncState *st = enc_state(enc);
    if (!st || !img) return kVTParameterErr;

    pthread_mutex_lock(&st->lock);
    if (st->failed) {
        pthread_mutex_unlock(&st->lock);
        VTEncoderSessionEmitEncodedFrame(st->session, frame, kVTVideoEncoderMalfunctionErr, 0, NULL);
        return kVTVideoEncoderMalfunctionErr;
    }

    if (st->fps_num == 0 && CMTIME_IS_VALID(dur) && dur.value > 0 && dur.timescale > 0) {
        double f = (double)dur.timescale / (double)dur.value;
        if (f >= 1.0 && f <= 240.0) st->fps_num = (uint32_t)(f + 0.5);
    }

    OSType pf = CVPixelBufferGetPixelFormatType(img);
    bool is_10bit_input = (pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                           pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ||
                           pf == kCVPixelFormatType_ARGB2101010LEPacked);
    /* Auto-upgrade HEVC to Main10 when caller didn't pin an 8-bit profile and feeds 10-bit pixels */
    if (!st->va_open && st->codec == kCMVideoCodecType_HEVC && st->profile == 0 && is_10bit_input) {
        st->profile = 18; /* VAProfileHEVCMain10 */
        st->bit_depth = 10;
    }

    OSStatus ost = ensure_va_open(st);
    if (ost != noErr) {
        pthread_mutex_unlock(&st->lock);
        VTEncoderSessionEmitEncodedFrame(st->session, frame, ost, 0, NULL);
        return ost;
    }

    bool force_idr = false;
    if (frameProps) {
        CFTypeRef fk = CFDictionaryGetValue(frameProps, kVTEncodeFrameOptionKey_ForceKeyFrame);
        if (fk == kCFBooleanTrue) force_idr = true;
    }

    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);

    uint8_t *annexb = NULL;
    size_t annexb_sz = 0;
    bool is_key = false;
    int erc = -1;

    if (st->va.bit_depth > 8) {
        /* 10-bit HEVC Main10 (P010) pipeline */
        const uint16_t *src_y = NULL, *src_uv = NULL;
        size_t y_stride = 0, uv_stride = 0;

        if (pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
            pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
            src_y     = (const uint16_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
            y_stride  = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
            src_uv    = (const uint16_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
            uv_stride = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
        } else if (pf == kCVPixelFormatType_ARGB2101010LEPacked && ensure_p010_scratch(st)) {
            const uint8_t *l10r = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            size_t stride = CVPixelBufferGetBytesPerRow(img);
            ls_vpu_l10r_to_p010(l10r, stride, st->p010_y, st->p010_uv, st->width, st->height);
            src_y     = st->p010_y;
            src_uv    = st->p010_uv;
            y_stride  = (size_t)st->width * sizeof(uint16_t);
            uv_stride = (size_t)((st->width + 1) / 2) * 4u;
        } else if (pf == kCVPixelFormatType_32BGRA && ensure_p010_scratch(st)) {
            const uint8_t *bgra = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            size_t b_stride = CVPixelBufferGetBytesPerRow(img);
            ls_vpu_bgra_to_p010(bgra, b_stride, st->p010_y, st->p010_uv, st->width, st->height);
            src_y     = st->p010_y;
            src_uv    = st->p010_uv;
            y_stride  = (size_t)st->width * sizeof(uint16_t);
            uv_stride = (size_t)((st->width + 1) / 2) * 4u;
        } else if ((pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                    pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) &&
                   ensure_p010_scratch(st)) {
            const uint8_t *y8  = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
            size_t sy8         = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
            const uint8_t *uv8 = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
            size_t suv8        = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
            convert_nv12_to_p010(y8, sy8, uv8, suv8, st->p010_y, st->p010_uv, st->width, st->height);
            src_y     = st->p010_y;
            src_uv    = st->p010_uv;
            y_stride  = (size_t)st->width * sizeof(uint16_t);
            uv_stride = (size_t)((st->width + 1) / 2) * 4u;
        }

        if (src_y && src_uv) {
            erc = ls_va_enc_encode_p010(&st->va, src_y, y_stride, src_uv, uv_stride,
                                        force_idr, &annexb, &annexb_sz, &is_key);
        }
    } else {
        /* 8-bit H.264 / HEVC Main (NV12) pipeline */
        const uint8_t *src_y = NULL, *src_uv = NULL;
        size_t y_stride = 0, uv_stride = 0;

        if (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
            pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
            src_y     = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
            y_stride  = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
            src_uv    = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
            uv_stride = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
        } else if (pf == kCVPixelFormatType_32BGRA && ensure_nv12_scratch(st)) {
            const uint8_t *bgra = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            size_t b_stride = CVPixelBufferGetBytesPerRow(img);
            convert_bgra_to_nv12(bgra, b_stride, st->nv12_y, st->nv12_uv, st->width, st->height);
            src_y     = st->nv12_y;
            src_uv    = st->nv12_uv;
            y_stride  = (size_t)st->width;
            uv_stride = (size_t)((st->width + 1) / 2) * 2u;
        } else if ((pf == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                    pf == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) &&
                   ensure_nv12_scratch(st)) {
            const uint16_t *y10  = (const uint16_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
            size_t sy10          = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
            const uint16_t *uv10 = (const uint16_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
            size_t suv10         = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
            convert_p010_to_nv12(y10, sy10, uv10, suv10, st->nv12_y, st->nv12_uv, st->width, st->height);
            src_y     = st->nv12_y;
            src_uv    = st->nv12_uv;
            y_stride  = (size_t)st->width;
            uv_stride = (size_t)((st->width + 1) / 2) * 2u;
        } else if (pf == kCVPixelFormatType_ARGB2101010LEPacked && ensure_nv12_scratch(st)) {
            const uint8_t *l10r = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            size_t stride = CVPixelBufferGetBytesPerRow(img);
            convert_l10r_to_nv12(l10r, stride, st->nv12_y, st->nv12_uv, st->width, st->height);
            src_y     = st->nv12_y;
            src_uv    = st->nv12_uv;
            y_stride  = (size_t)st->width;
            uv_stride = (size_t)((st->width + 1) / 2) * 2u;
        }

        if (src_y && src_uv) {
            erc = ls_va_enc_encode_nv12(&st->va, src_y, y_stride, src_uv, uv_stride,
                                        force_idr, &annexb, &annexb_sz, &is_key);
        }
    }
    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);

    if (erc != 0 || !annexb || annexb_sz == 0) {
        free(annexb);
        pthread_mutex_unlock(&st->lock);
        VTEncoderSessionEmitEncodedFrame(st->session, frame, kVTVideoEncoderMalfunctionErr, 0, NULL);
        return kVTVideoEncoderMalfunctionErr;
    }

    uint8_t *avcc = NULL;
    size_t avcc_len = 0;
    OSStatus bst = (st->codec == kCMVideoCodecType_AV1)
                   ? build_av1_and_fmt(st, annexb, annexb_sz, &avcc, &avcc_len)
                   : build_avcc_and_fmt(st, annexb, annexb_sz, &avcc, &avcc_len);
    free(annexb);

    if (bst != noErr) {
        pthread_mutex_unlock(&st->lock);
        VTEncoderSessionEmitEncodedFrame(st->session, frame, bst, 0, NULL);
        return bst;
    }

    CMBlockBufferRef bb = NULL;
    CMSampleBufferRef sb = NULL;
    OSStatus cst = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, avcc, avcc_len, kCFAllocatorMalloc,
        NULL, 0, avcc_len, 0, &bb);
    if (cst != noErr) {
        free(avcc);
    } else {
        CMSampleTimingInfo ti = {
            .duration = dur,
            .presentationTimeStamp = pts,
            .decodeTimeStamp = pts, /* IPPP: DTS == PTS */
        };
        cst = CMSampleBufferCreateReady(kCFAllocatorDefault, bb, st->fmt,
                                        1, 1, &ti, 1, &avcc_len, &sb);
        if (cst == noErr && sb) {
            CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, true);
            CFMutableDictionaryRef a = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0);
            /* Match Apple VT encoders (#388): omit kCMSampleAttachmentKey_NotSync on IDR keyframes
             * (clients checking !CFDictionaryContainsKey(a, NotSync) otherwise miss keyframes). */
            if (!is_key) CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
            CFDictionarySetValue(a, kCMSampleAttachmentKey_DependsOnOthers, is_key ? kCFBooleanFalse : kCFBooleanTrue);
        }
    }

    st->frames_encoded++;
    VTEncoderSessionRef sess = st->session;
    pthread_mutex_unlock(&st->lock);

    if (infoOut) *infoOut = 0;
    VTEncoderSessionEmitEncodedFrame(sess, frame, cst, 0, cst == noErr ? sb : NULL);
    if (sb) CFRelease(sb);
    if (bb) CFRelease(bb);
    return cst;
}

static OSStatus e_complete_frames(VTVideoEncoderRef enc, CMTime until) {
    (void)enc; (void)until;
    return noErr; /* Synchronous IPPP pipeline: no buffered frames */
}

static OSStatus e_copy_supported(VTVideoEncoderRef enc, CFDictionaryRef *out) {
    (void)enc;
    if (!out) return kVTParameterErr;
    *out = (CFDictionaryRef)CFRetain(supported_properties());
    return noErr;
}

/* Aligned wrappers keep function pointers 8-byte aligned inside packed CoreMedia vtables */
static const struct { uint32_t pad; CMBaseClass c; } __attribute__((aligned(8))) g_enc_base_held = {
    0, {
        .version = kCMBaseObject_ClassVersion_1,
        .derivedStorageSize = sizeof(void *),
        .invalidate = b_invalidate,
        .finalize = b_finalize,
        .copyDebugDescription = b_copy_debug_desc,
        .copyProperty = b_copy_property,
        .setProperty = b_set_property,
    }
};

static const struct { uint32_t pad; LsVTEncoderClass c; } __attribute__((aligned(8))) g_enc_cls_held = {
    0, {
        .version = 1,
        .startSession = e_start_session,
        .encodeFrame = e_encode_frame,
        .completeFrames = e_complete_frames,
        .copySupportedPropertyDictionary = e_copy_supported,
    }
};

static const LsVTEncoderVTable g_vt_enc_vtable = {
    .base = { NULL, &g_enc_base_held.c },
    .encoderClass = &g_enc_cls_held.c,
};

__attribute__((visibility("default")))
OSStatus LsVTEnc_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator, VTVideoEncoderRef *out) {
    if (codecType != kCMVideoCodecType_H264 &&
        codecType != kCMVideoCodecType_HEVC &&
        codecType != kCMVideoCodecType_AV1)
        return kVTCouldNotFindVideoEncoderErr;
    if (codecType == kCMVideoCodecType_AV1 && !ls_va_enc_has_av1())
        return kVTCouldNotFindVideoEncoderErr;
    CMBaseObjectRef obj = NULL;
    OSStatus st = CMDerivedObjectCreate(allocator, &g_vt_enc_vtable.base, VTVideoEncoderGetClassID(), &obj);
    if (st != noErr) return st;

    LsVTEncState *s = (LsVTEncState *)calloc(1, sizeof(*s));
    if (!s) { CFRelease(obj); return kVTVideoEncoderMalfunctionErr; }
    pthread_mutex_init(&s->lock, NULL);
    s->codec = codecType;
    s->verbose = (getenv("LS_VPU_VERBOSE") != NULL);
    *(LsVTEncState **)CMBaseObjectGetDerivedStorage(obj) = s;
    *out = obj;
    return noErr;
}

__attribute__((visibility("default")))
OSStatus LsVTEncH264_Register(void) {
    if (getenv("LS_NO_VPU_ENC")) return noErr;
    if (!ls_va_enc_probe(false)) return kVTCouldNotFindVideoEncoderErr;

    typedef OSStatus (*RegFn)(FourCharCode, CFDictionaryRef, void *);
    RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
    if (!reg) return kVTCouldNotFindVideoEncoderErr;

    int32_t rating = 1000;
    CFNumberRef r = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);

    const void *profs[] = {
        kVTProfileLevel_H264_Baseline_AutoLevel,
        kVTProfileLevel_H264_Main_AutoLevel,
        kVTProfileLevel_H264_High_AutoLevel,
        kVTProfileLevel_H264_Baseline_4_1,
        kVTProfileLevel_H264_Main_4_1,
        kVTProfileLevel_H264_High_4_1,
        kVTProfileLevel_H264_High_5_1,
    };
    CFArrayRef prof_arr = CFArrayCreate(kCFAllocatorDefault, profs, 7, &kCFTypeArrayCallBacks);

    const void *llv[] = { kCFBooleanTrue, kCFBooleanFalse };
    CFArrayRef llrc = CFArrayCreate(kCFAllocatorDefault, llv, 2, &kCFTypeArrayCallBacks);

    const void *sk[] = {
        kVTCompressionPropertyKey_ProfileLevel,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
    };
    const void *sv[] = { prof_arr, llrc };
    CFDictionaryRef sel = CFDictionaryCreate(kCFAllocatorDefault, sk, sv, 2,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);

    const void *k[] = {
        CFSTR("CMClassImplementationID"),
        CFSTR("CMClassImplementationName"),
        CFSTR("VTRating"),
        CFSTR("VTIsHardwareAccelerated"),
        kVTVideoEncoderList_SupportedSelectionProperties,
    };
    const void *v[] = {
        CFSTR("com.lisuan.videoencoder.avc.vc9000e"),
        CFSTR("Lisuan 7G100 VC9000E H.264"),
        r,
        kCFBooleanTrue,
        sel,
    };
    CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, k, v, 5,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    OSStatus st = reg(kCMVideoCodecType_H264, info, (void *)LsVTEnc_CreateInstance);
    CFRelease(info);
    CFRelease(sel);
    CFRelease(llrc);
    CFRelease(prof_arr);
    CFRelease(r);
    return st;
}

__attribute__((visibility("default")))
OSStatus LsVTEncHEVC_Register(void) {
    if (getenv("LS_NO_VPU_ENC")) return noErr;
    if (!ls_va_enc_probe(false)) return kVTCouldNotFindVideoEncoderErr;

    typedef OSStatus (*RegFn)(FourCharCode, CFDictionaryRef, void *);
    RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
    if (!reg) return kVTCouldNotFindVideoEncoderErr;

    int32_t rating = 1000;
    CFNumberRef r = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);

    const void *profs[] = {
        kVTProfileLevel_HEVC_Main_AutoLevel,
        kVTProfileLevel_HEVC_Main10_AutoLevel,
    };
    CFArrayRef prof_arr = CFArrayCreate(kCFAllocatorDefault, profs, 2, &kCFTypeArrayCallBacks);

    const void *llv[] = { kCFBooleanTrue, kCFBooleanFalse };
    CFArrayRef llrc = CFArrayCreate(kCFAllocatorDefault, llv, 2, &kCFTypeArrayCallBacks);

    const void *sk[] = {
        kVTCompressionPropertyKey_ProfileLevel,
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
    };
    const void *sv[] = { prof_arr, llrc };
    CFDictionaryRef sel = CFDictionaryCreate(kCFAllocatorDefault, sk, sv, 2,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);

    const void *k[] = {
        CFSTR("CMClassImplementationID"),
        CFSTR("CMClassImplementationName"),
        CFSTR("VTRating"),
        CFSTR("VTIsHardwareAccelerated"),
        kVTVideoEncoderList_SupportedSelectionProperties,
    };
    const void *v[] = {
        CFSTR("com.lisuan.videoencoder.hevc.vc9000e"),
        CFSTR("Lisuan 7G100 VC9000E HEVC"),
        r,
        kCFBooleanTrue,
        sel,
    };
    CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, k, v, 5,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    OSStatus st = reg(kCMVideoCodecType_HEVC, info, (void *)LsVTEnc_CreateInstance);
    CFRelease(info);
    CFRelease(sel);
    CFRelease(llrc);
    CFRelease(prof_arr);
    CFRelease(r);
    return st;
}

__attribute__((visibility("default")))
OSStatus LsVTEncAV1_Register(void) {
    if (getenv("LS_NO_VPU_ENC")) return noErr;
    if (!ls_va_enc_has_av1()) return kVTCouldNotFindVideoEncoderErr;

    typedef OSStatus (*RegFn)(FourCharCode, CFDictionaryRef, void *);
    RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoEncoderWithInfo");
    if (!reg) return kVTCouldNotFindVideoEncoderErr;

    int32_t rating = 1000;
    CFNumberRef r = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);

    const void *llv[] = { kCFBooleanTrue, kCFBooleanFalse };
    CFArrayRef llrc = CFArrayCreate(kCFAllocatorDefault, llv, 2, &kCFTypeArrayCallBacks);

    const void *sk[] = {
        kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
    };
    const void *sv[] = { llrc };
    CFDictionaryRef sel = CFDictionaryCreate(kCFAllocatorDefault, sk, sv, 1,
                                             &kCFTypeDictionaryKeyCallBacks,
                                             &kCFTypeDictionaryValueCallBacks);

    const void *k[] = {
        CFSTR("CMClassImplementationID"),
        CFSTR("CMClassImplementationName"),
        CFSTR("VTRating"),
        CFSTR("VTIsHardwareAccelerated"),
        kVTVideoEncoderList_SupportedSelectionProperties,
    };
    const void *v[] = {
        CFSTR("com.lisuan.videoencoder.av1.vc9000e"),
        CFSTR("Lisuan 7G100 VC9000E AV1"),
        r,
        kCFBooleanTrue,
        sel,
    };
    CFDictionaryRef info = CFDictionaryCreate(kCFAllocatorDefault, k, v, 5,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    OSStatus st = reg(kCMVideoCodecType_AV1, info, (void *)LsVTEnc_CreateInstance);
    CFRelease(info);
    CFRelease(sel);
    CFRelease(llrc);
    CFRelease(r);
    return st;
}

/* Auto-register encoders (and decoders) when injected into CLI tools like ffmpeg
 * via DYLD_INSERT_LIBRARIES=/Library/GPUBundles/nvmtl/liblsvt_h264.dylib. */
__attribute__((constructor))
static void ls_vt_enc_auto_register(void) {
    const char *ins = getenv("DYLD_INSERT_LIBRARIES");
    if (!ins || !strstr(ins, "liblsvt_h264")) return;
    if (getenv("LS_NO_VPU")) return;
    typedef OSStatus (*RegFn)(void);
    RegFn f264 = (RegFn)dlsym(RTLD_SELF, "LsVTH264_Register");
    RegFn f265 = (RegFn)dlsym(RTLD_SELF, "LsVTHEVC_Register");
    RegFn fav1 = (RegFn)dlsym(RTLD_SELF, "LsVTAV1_Register");
    if (f264) (void)f264();
    if (f265) (void)f265();
    if (fav1) (void)fav1();
}
