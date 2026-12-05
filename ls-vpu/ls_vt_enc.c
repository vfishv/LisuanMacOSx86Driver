/*
 * ls-vpu/ls_vt_enc.c — Lisuan 7G100 VC9000E VideoToolbox hardware video encoder
 *
 * Implements a CoreMedia/VideoToolbox VTVideoEncoder backed by LsVaEnc
 * (official Linux gf_drv_video.so VC9000E hosted via elfhost.c + IOAccelLsDRMClient).
 */
#include "ls_vt_enc.h"
#include "ls_va_enc.h"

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
    int      profile;        /* VAProfile: 0 = auto (H264Main) */
    bool     real_time;
    bool     allow_reorder;
    bool     low_latency;

    /* Encoder state */
    LsVaEnc  va;
    bool     va_open;
    bool     failed;
    CMVideoFormatDescriptionRef fmt;
    uint64_t frames_encoded;

    /* Reusable scratch NV12 buffer for BGRA -> NV12 conversion */
    uint8_t *nv12_y;
    uint8_t *nv12_uv;
    size_t   nv12_cap;
    bool     verbose;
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

/* ---- BGRA -> NV12 (BT.709 video range) ---- */
static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void convert_bgra_to_nv12(const uint8_t *bgra, size_t b_stride,
                                 uint8_t *dst_y, uint8_t *dst_uv,
                                 int w, int h) {
    for (int r = 0; r < h; r++) {
        const uint8_t *row = bgra + (size_t)r * b_stride;
        uint8_t *yrow = dst_y + (size_t)r * (size_t)w;
        for (int c = 0; c < w; c++) {
            int B = row[c * 4 + 0];
            int G = row[c * 4 + 1];
            int R = row[c * 4 + 2];
            yrow[c] = clamp_u8(((47 * R + 157 * G + 16 * B + 128) >> 8) + 16);
        }
    }
    for (int r = 0; r < h; r += 2) {
        const uint8_t *r0 = bgra + (size_t)r * b_stride;
        const uint8_t *r1 = bgra + (size_t)(r + 1 < h ? r + 1 : r) * b_stride;
        uint8_t *uvrow = dst_uv + (size_t)(r / 2) * (size_t)w;
        for (int c = 0; c < w; c += 2) {
            int c1 = (c + 1 < w) ? c + 1 : c;
            int B = (r0[c * 4 + 0] + r0[c1 * 4 + 0] + r1[c * 4 + 0] + r1[c1 * 4 + 0] + 2) >> 2;
            int G = (r0[c * 4 + 1] + r0[c1 * 4 + 1] + r1[c * 4 + 1] + r1[c1 * 4 + 1] + 2) >> 2;
            int R = (r0[c * 4 + 2] + r0[c1 * 4 + 2] + r1[c * 4 + 2] + r1[c1 * 4 + 2] + 2) >> 2;
            uvrow[c]     = clamp_u8(((-26 * R - 87 * G + 112 * B + 128) >> 8) + 128);
            uvrow[c + 1] = clamp_u8(((112 * R - 102 * G - 10 * B + 128) >> 8) + 128);
        }
    }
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
    return CFStringCreateWithFormat(
        kCFAllocatorDefault, NULL,
        CFSTR("<LsVTEnc %p %dx%d frames=%llu>"),
        (void *)obj, st ? st->width : 0, st ? st->height : 0,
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
            if (st->codec == kCMVideoCodecType_HEVC) {
                st->profile = 17; /* VAProfileHEVCMain */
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

    /* Advertise preferred input pixel formats: NV12 (video/full range) + 32BGRA */
    int32_t fmts[3] = {
        (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
        (int32_t)kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
        (int32_t)kCVPixelFormatType_32BGRA,
    };
    CFNumberRef fn[3];
    for (int i = 0; i < 3; i++) fn[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fmts[i]);
    CFArrayRef fmt_arr = CFArrayCreate(kCFAllocatorDefault, (const void **)fn, 3, &kCFTypeArrayCallBacks);
    const void *ak[] = { kCVPixelBufferPixelFormatTypeKey };
    const void *av[] = { fmt_arr };
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, ak, av, 1,
                                               &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    VTEncoderSessionSetPixelBufferAttributes(session, attrs);
    CFRelease(attrs);
    CFRelease(fmt_arr);
    for (int i = 0; i < 3; i++) CFRelease(fn[i]);

    pthread_mutex_unlock(&st->lock);
    return noErr;
}

static OSStatus ensure_va_open(LsVTEncState *st) {
    if (st->va_open) return noErr;
    LsVaEncConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec   = (st->codec == kCMVideoCodecType_HEVC) ? LSVA_ENC_HEVC : LSVA_ENC_H264;
    cfg.width   = (uint32_t)st->width;
    cfg.height  = (uint32_t)st->height;
    cfg.fps_num = st->fps_num ? st->fps_num : 30;
    cfg.fps_den = 1;
    cfg.bitrate = st->bitrate ? st->bitrate : 4000000;
    cfg.gop_size = st->gop_size ? st->gop_size : (cfg.fps_num * 2u);
    cfg.init_qp = 26;
    cfg.profile = st->profile;
    cfg.verbose = st->verbose;

    if (ls_va_enc_open(&st->va, &cfg) != 0) {
        st->failed = true;
        return kVTVideoEncoderMalfunctionErr;
    }
    st->va_open = true;
    return noErr;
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
    OSType pf = CVPixelBufferGetPixelFormatType(img);
    const uint8_t *src_y = NULL, *src_uv = NULL;
    size_t y_stride = 0, uv_stride = 0;

    if (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        src_y     = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
        y_stride  = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
        src_uv    = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1);
        uv_stride = CVPixelBufferGetBytesPerRowOfPlane(img, 1);
    } else if (pf == kCVPixelFormatType_32BGRA) {
        size_t need = (size_t)st->width * (size_t)st->height;
        if (st->nv12_cap < need) {
            free(st->nv12_y);
            free(st->nv12_uv);
            st->nv12_y  = (uint8_t *)malloc(need);
            st->nv12_uv = (uint8_t *)malloc((size_t)st->width * ((size_t)(st->height + 1) / 2));
            st->nv12_cap = (st->nv12_y && st->nv12_uv) ? need : 0;
        }
        if (st->nv12_cap >= need) {
            const uint8_t *bgra = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
            size_t b_stride = CVPixelBufferGetBytesPerRow(img);
            convert_bgra_to_nv12(bgra, b_stride, st->nv12_y, st->nv12_uv, st->width, st->height);
            src_y = st->nv12_y;
            src_uv = st->nv12_uv;
            y_stride = (size_t)st->width;
            uv_stride = (size_t)st->width;
        }
    }

    uint8_t *annexb = NULL;
    size_t annexb_sz = 0;
    bool is_key = false;
    int erc = -1;
    if (src_y && src_uv) {
        erc = ls_va_enc_encode_nv12(&st->va, src_y, y_stride, src_uv, uv_stride,
                                    force_idr, &annexb, &annexb_sz, &is_key);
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
    OSStatus bst = build_avcc_and_fmt(st, annexb, annexb_sz, &avcc, &avcc_len);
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
    if (codecType != kCMVideoCodecType_H264 && codecType != kCMVideoCodecType_HEVC)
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
    };
    CFArrayRef prof_arr = CFArrayCreate(kCFAllocatorDefault, profs, 1, &kCFTypeArrayCallBacks);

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
