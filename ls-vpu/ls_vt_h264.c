/*
 * ls-vpu/ls_vt_h264.c — Lisuan 7G100 VC9000D VideoToolbox H.264 hardware decoder plugin
 *
 * Implements a CoreMedia/VideoToolbox VTVideoDecoder backed by LsVaH264Dec
 * (official Linux gf_drv_video.so hosted via elfhost.c + IOAccelLsDRMClient).
 */
#include "ls_vt_h264.h"
#include "ls_va_h264.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    VTVideoDecoderSession session;
    CMVideoFormatDescriptionRef fmt_desc;
    LsVaH264Dec va;
    bool va_open;
    int nal_len_size;
    int width;
    int height;
    int profile_idc;
    uint32_t pixfmt;
    uint64_t frames_decoded;
    bool verbose;
} LsVTDecState;

static int parse_avcc_and_feed(LsVTDecState *st, CFDataRef avcc) {
    const uint8_t *p = CFDataGetBytePtr(avcc);
    CFIndex len = CFDataGetLength(avcc);
    if (!p || len < 7 || p[0] != 1) return -1;

    st->profile_idc  = p[1];
    st->nal_len_size = (p[4] & 0x03) + 1;

    if (ls_va_h264_open(&st->va, (unsigned)st->width, (unsigned)st->height, st->profile_idc) != 0) {
        return -1;
    }
    st->va_open = true;

    CFIndex pos = 5;
    int num_sps = p[pos++] & 0x1f;
    for (int i = 0; i < num_sps; i++) {
        if (pos + 2 > len) return -1;
        uint16_t nlen = ((uint16_t)p[pos] << 8) | p[pos + 1];
        pos += 2;
        if (pos + nlen > len) return -1;
        ls_va_h264_nal(&st->va, p + pos, nlen);
        pos += nlen;
    }

    if (pos >= len) return 0;
    int num_pps = p[pos++];
    for (int i = 0; i < num_pps; i++) {
        if (pos + 2 > len) return -1;
        uint16_t nlen = ((uint16_t)p[pos] << 8) | p[pos + 1];
        pos += 2;
        if (pos + nlen > len) return -1;
        ls_va_h264_nal(&st->va, p + pos, nlen);
        pos += nlen;
    }
    return 0;
}

static bool extract_avcc(CMVideoFormatDescriptionRef fmt_desc, CFDataRef *out_avcc) {
    *out_avcc = NULL;
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        fmt_desc, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return false;
    CFDataRef avcc = (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("avcC"));
    if (!avcc || CFGetTypeID(avcc) != CFDataGetTypeID()) return false;
    *out_avcc = avcc;
    return true;
}

/* ---- CMBaseClass callbacks ---- */
static OSStatus vt_invalidate(CMBaseObjectRef obj) {
    LsVTDecState *st = (LsVTDecState *)CMBaseObjectGetDerivedStorage(obj);
    if (st) {
        if (st->va_open) {
            ls_va_h264_close(&st->va);
            st->va_open = false;
        }
        if (st->fmt_desc) {
            CFRelease(st->fmt_desc);
            st->fmt_desc = NULL;
        }
        st->session = NULL;
    }
    return noErr;
}

static void vt_finalize(CMBaseObjectRef obj) {
    vt_invalidate(obj);
}

static CFStringRef vt_copy_debug_desc(CMBaseObjectRef obj) {
    LsVTDecState *st = (LsVTDecState *)CMBaseObjectGetDerivedStorage(obj);
    return CFStringCreateWithFormat(
        kCFAllocatorDefault, NULL,
        CFSTR("<LsVTH264 %p %dx%d frames=%llu>"),
        (void *)obj, st ? st->width : 0, st ? st->height : 0,
        (unsigned long long)(st ? st->frames_decoded : 0));
}

static OSStatus vt_copy_property(CMBaseObjectRef obj, CFStringRef key,
                                 CFAllocatorRef alloc, void *val_out) {
    (void)obj;
    (void)alloc;
    if (!key || !val_out) return kVTParameterErr;

    if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoDecoder"))) {
        *(CFBooleanRef *)val_out = (CFBooleanRef)CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, CFSTR("RealTime"))) {
        *(CFBooleanRef *)val_out = (CFBooleanRef)CFRetain(kCFBooleanTrue);
        return noErr;
    }
    if (CFEqual(key, CFSTR("ThreadCount"))) {
        int32_t one = 1;
        *(CFNumberRef *)val_out = CFNumberCreate(alloc, kCFNumberSInt32Type, &one);
        return noErr;
    }
    return kCMBaseObjectError_ValueNotAvailable;
}

static OSStatus vt_set_property(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val) {
    (void)obj; (void)key; (void)val;
    return noErr;
}

/* ---- LsVTDecoderClass callbacks ---- */
static OSStatus vt_start_session(VTVideoDecoderRef dec,
                                 VTVideoDecoderSession session,
                                 CMVideoFormatDescriptionRef fmt_desc) {
    LsVTDecState *st = (LsVTDecState *)CMBaseObjectGetDerivedStorage(dec);
    if (!st || !session || !fmt_desc) return kVTParameterErr;

    if (st->va_open) {
        ls_va_h264_close(&st->va);
        st->va_open = false;
    }
    if (st->fmt_desc) {
        CFRelease(st->fmt_desc);
        st->fmt_desc = NULL;
    }

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt_desc);
    if (dims.width <= 0 || dims.height <= 0) return kVTVideoDecoderUnsupportedDataFormatErr;

    st->session = session;
    st->fmt_desc = (CMVideoFormatDescriptionRef)CFRetain(fmt_desc);
    st->width = dims.width;
    st->height = dims.height;
    st->nal_len_size = 4;
    st->profile_idc = 100;

    CFDataRef avcc = NULL;
    if (extract_avcc(fmt_desc, &avcc)) {
        if (parse_avcc_and_feed(st, avcc) != 0) {
            if (st->verbose) fprintf(stderr, "[ls-vt] parse_avcc_and_feed failed\n");
            return kVTVideoDecoderBadDataErr;
        }
    } else {
        if (ls_va_h264_open(&st->va, (unsigned)st->width, (unsigned)st->height, st->profile_idc) != 0) {
            return kVTVideoDecoderNotAvailableNowErr;
        }
        st->va_open = true;
    }

    /* Check VUI full-range flag from first valid SPS */
    bool full_range = false;
    for (int i = 0; i < 32; i++) {
        if (st->va.params.sps[i].valid) {
            full_range = (st->va.params.sps[i].vui_present && st->va.params.sps[i].video_full_range_flag);
            break;
        }
    }
    st->pixfmt = full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

    /* Declare output pixel buffer attributes so VideoToolbox creates an IOSurface-backed NV12 pool */
    int32_t w = st->width, h = st->height;
    int32_t pf = (int32_t)st->pixfmt;
    CFNumberRef cf_w  = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w);
    CFNumberRef cf_h  = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h);
    CFNumberRef cf_pf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
    CFDictionaryRef empty_io = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    const void *keys[4] = {
        kCVPixelBufferPixelFormatTypeKey,
        kCVPixelBufferWidthKey,
        kCVPixelBufferHeightKey,
        kCVPixelBufferIOSurfacePropertiesKey,
    };
    const void *vals[4] = { cf_pf, cf_w, cf_h, empty_io };
    CFDictionaryRef attrs = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    OSStatus err = VTDecoderSessionSetPixelBufferAttributes(session, attrs);

    CFRelease(attrs);
    CFRelease(empty_io);
    CFRelease(cf_pf);
    CFRelease(cf_h);
    CFRelease(cf_w);

    if (st->verbose) {
        fprintf(stderr, "[ls-vt] startSession %dx%d profile=%d nal_len=%d pixfmt=0x%08x -> %d\n",
                st->width, st->height, st->profile_idc, st->nal_len_size, st->pixfmt, (int)err);
    }
    return err;
}

static OSStatus vt_decode_frame(VTVideoDecoderRef dec,
                                VTVideoDecoderFrame frame,
                                CMSampleBufferRef sbuf,
                                VTDecodeFrameFlags flags,
                                VTDecodeInfoFlags *info_flags_out) {
    LsVTDecState *st = (LsVTDecState *)CMBaseObjectGetDerivedStorage(dec);
    if (!st || !st->va_open || !sbuf) return kVTParameterErr;
    if (info_flags_out) *info_flags_out = 0;

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sbuf);
    if (!bb) return kVTVideoDecoderBadDataErr;

    size_t total_len = CMBlockBufferGetDataLength(bb);
    if (total_len == 0) return kVTVideoDecoderBadDataErr;

    char *raw_ptr = NULL;
    size_t len_at_off = 0;
    uint8_t *heap_buf = NULL;
    const uint8_t *data = NULL;

    OSStatus st_bb = CMBlockBufferGetDataPointer(bb, 0, &len_at_off, NULL, &raw_ptr);
    if (st_bb == kCMBlockBufferNoErr && len_at_off >= total_len && raw_ptr) {
        data = (const uint8_t *)raw_ptr;
    } else {
        heap_buf = malloc(total_len);
        if (!heap_buf) return kVTAllocationFailedErr;
        if (CMBlockBufferCopyDataBytes(bb, 0, total_len, heap_buf) != kCMBlockBufferNoErr) {
            free(heap_buf);
            return kVTVideoDecoderBadDataErr;
        }
        data = heap_buf;
    }

    /* Feed all length-prefixed NALUs in this sample buffer */
    size_t pos = 0;
    const uint8_t *nal = NULL;
    size_t nal_len = 0;
    int got_pic = 0;
    while (h264_next_lenpfx(data, total_len, st->nal_len_size, &pos, &nal, &nal_len)) {
        int r = ls_va_h264_nal(&st->va, nal, nal_len);
        if (r < 0) {
            free(heap_buf);
            VTDecoderSessionEmitDecodedFrame(st->session, frame, kVTVideoDecoderBadDataErr, 0, NULL);
            return kVTVideoDecoderBadDataErr;
        }
        if (r > 0) got_pic = 1;
    }
    free(heap_buf);

    int fr = ls_va_h264_flush(&st->va);
    if (fr < 0) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
        return kVTVideoDecoderMalfunctionErr;
    }
    if (fr > 0) got_pic = 1;

    if (!got_pic || !st->va.have_pic) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, noErr, kVTDecodeInfo_FrameDropped, NULL);
        return noErr;
    }

    st->frames_decoded++;

    if (flags & kVTDecodeFrame_DoNotOutputFrame) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, noErr, kVTDecodeInfo_FrameDropped, NULL);
        return noErr;
    }

    /* Allocate NV12 CVPixelBuffer from VideoToolbox session pool */
    CVPixelBufferRef pb = NULL;
    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(st->session);
    CVReturn cvr = kCVReturnError;
    if (pool) {
        cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
    }
    if (cvr != kCVReturnSuccess || !pb) {
        CFDictionaryRef empty_io = CFDictionaryCreate(
            kCFAllocatorDefault, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k = kCVPixelBufferIOSurfacePropertiesKey;
        const void *v = empty_io;
        CFDictionaryRef pb_attrs = CFDictionaryCreate(
            kCFAllocatorDefault, &k, &v, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)st->width, (size_t)st->height,
                                  st->pixfmt, pb_attrs, &pb);
        CFRelease(pb_attrs);
        CFRelease(empty_io);
    }
    if (cvr != kCVReturnSuccess || !pb) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, kVTAllocationFailedErr, 0, NULL);
        return kVTAllocationFailedErr;
    }

    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *dst_y  = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t   y_str  = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *dst_uv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t   uv_str = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

    int copy_rc = ls_va_h264_copy_nv12(&st->va, st->va.cur_surf,
                                       dst_y, y_str, dst_uv, uv_str,
                                       (unsigned)st->width, (unsigned)st->height);
    CVPixelBufferUnlockBaseAddress(pb, 0);

    if (copy_rc != 0) {
        CVPixelBufferRelease(pb);
        VTDecoderSessionEmitDecodedFrame(st->session, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
        return kVTVideoDecoderMalfunctionErr;
    }

    OSStatus emit_err = VTDecoderSessionEmitDecodedFrame(st->session, frame, noErr, 0, pb);
    CVPixelBufferRelease(pb);
    return emit_err;
}

static OSStatus vt_copy_supported_props(VTVideoDecoderRef dec, CFDictionaryRef *out_dict) {
    (void)dec;
    if (!out_dict) return kVTParameterErr;
    *out_dict = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

static OSStatus vt_set_properties(VTVideoDecoderRef dec, CFDictionaryRef props) {
    (void)dec; (void)props;
    return noErr;
}

static OSStatus vt_copy_serializable_props(VTVideoDecoderRef dec, CFAllocatorRef alloc, CFDictionaryRef *out_dict) {
    (void)dec;
    if (!out_dict) return kVTParameterErr;
    *out_dict = CFDictionaryCreate(
        alloc ? alloc : kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

static Boolean vt_can_accept_fmt(VTVideoDecoderRef dec, CMFormatDescriptionRef fmt_desc) {
    (void)dec;
    if (!fmt_desc) return false;
    return CMFormatDescriptionGetMediaSubType(fmt_desc) == kCMVideoCodecType_H264;
}

static OSStatus vt_finish_delayed(VTVideoDecoderRef dec) {
    LsVTDecState *st = (LsVTDecState *)CMBaseObjectGetDerivedStorage(dec);
    if (st && st->va_open) {
        ls_va_h264_flush(&st->va);
    }
    return noErr;
}

/* ---- CoreMedia / VideoToolbox vtables (4B pad keeps packed pointers 8B-aligned for chained fixups) ---- */
static const struct { uint32_t pad; CMBaseClass c; } __attribute__((aligned(8))) g_vt_base_held = {
    0, {
        .version              = kCMBaseObject_ClassVersion_1,
        .derivedStorageSize   = sizeof(LsVTDecState),
        .equal                = NULL,
        .invalidate           = vt_invalidate,
        .finalize             = vt_finalize,
        .copyDebugDescription = vt_copy_debug_desc,
        .copyProperty         = vt_copy_property,
        .setProperty          = vt_set_property,
        .notificationBarrier  = NULL,
        .protocolTable        = NULL,
    }
};

static const struct { uint32_t pad; LsVTDecoderClass c; } __attribute__((aligned(8))) g_vt_dec_held = {
    0, {
        .version                         = 1,
        .startSession                    = vt_start_session,
        .decodeFrame                     = vt_decode_frame,
        .copySupportedPropertyDictionary = vt_copy_supported_props,
        .setProperties                   = vt_set_properties,
        .copySerializableProperties      = vt_copy_serializable_props,
        .canAcceptFormatDescription      = vt_can_accept_fmt,
        .finishDelayedFrames             = vt_finish_delayed,
        .reserved                        = { NULL, NULL, NULL },
    }
};

static const LsVTDecoderVTable g_vt_vtable = {
    .base = {
        .reserved  = NULL,
        .baseClass = &g_vt_base_held.c,
    },
    .decoderClass = &g_vt_dec_held.c,
};

OSStatus LsVTH264_CreateInstance(
    CMVideoCodecType codecType,
    CFDictionaryRef decoderSpec,
    VTVideoDecoderRef *decoderOut)
{
    (void)decoderSpec;
    if (!decoderOut) return kVTParameterErr;
    *decoderOut = NULL;
    if (codecType != kCMVideoCodecType_H264) return kVTCouldNotFindVideoDecoderErr;

    if (!ls_va_h264_available()) return kVTVideoDecoderNotAvailableNowErr;

    CMBaseObjectRef obj = NULL;
    OSStatus err = CMDerivedObjectCreate(
        kCFAllocatorDefault,
        &g_vt_vtable.base,
        VTVideoDecoderGetClassID(),
        &obj);
    if (getenv("LS_VPU_VERBOSE")) {
        fprintf(stderr, "[ls-vt] CreateInstance('avc1') -> CMDerivedObjectCreate err=%d obj=%p\n",
                (int)err, (void *)obj);
    }
    if (err != noErr || !obj) return err ? err : kVTAllocationFailedErr;

    LsVTDecState *st = (LsVTDecState *)CMBaseObjectGetDerivedStorage(obj);
    memset(st, 0, sizeof *st);
    st->verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    *decoderOut = obj;
    return noErr;
}

OSStatus LsVTH264_Register(void) {
    if (!ls_va_h264_available()) return kVTVideoDecoderNotAvailableNowErr;

    typedef OSStatus (*RegFn)(uint32_t, CFDictionaryRef, void *);
    RegFn reg = (RegFn)dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo");
    if (!reg) return kVTCouldNotFindVideoDecoderErr;

    int32_t rating = 1000;
    CFNumberRef cf_rating = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &rating);
    const void *keys[4] = {
        CFSTR("CMClassImplementationID"),
        CFSTR("CMClassImplementationName"),
        CFSTR("VTRating"),
        CFSTR("VTIsHardwareAccelerated"),
    };
    const void *vals[4] = {
        CFSTR("com.lisuan.videodecoder.avc.vc9000d"),
        CFSTR("Lisuan 7G100 VC9000D H.264 Decoder"),
        cf_rating,
        kCFBooleanTrue,
    };
    CFDictionaryRef info = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    OSStatus err = reg(kCMVideoCodecType_H264, info, (void *)LsVTH264_CreateInstance);
    CFRelease(info);
    CFRelease(cf_rating);

    /* Also register VC9000E hardware encoders (H.264 + HEVC + AV1) unless disabled via LS_NO_VPU_ENC=1 */
    if (!getenv("LS_NO_VPU_ENC")) {
        static bool enc_registered = false;
        if (!enc_registered) {
            enc_registered = true;
            typedef OSStatus (*EncRegFn)(void);
            EncRegFn enc264 = (EncRegFn)dlsym(RTLD_SELF, "LsVTEncH264_Register");
            EncRegFn enc265 = (EncRegFn)dlsym(RTLD_SELF, "LsVTEncHEVC_Register");
            EncRegFn encav1 = (EncRegFn)dlsym(RTLD_SELF, "LsVTEncAV1_Register");
            if (enc264) (void)enc264();
            if (enc265) (void)enc265();
            if (encav1) (void)encav1();
        }
    }
    return err;
}
