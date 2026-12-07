/*
 * ls-vpu/ls_vt_av1.c — Lisuan 7G100 VC9000D VideoToolbox AV1 8/10-bit HW decoder plugin
 */
#include "ls_vt_av1.h"
#include "ls_va_av1.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    VTVideoDecoderSession session;
    CMVideoFormatDescriptionRef fmt_desc;
    LsVaAv1Dec va;
    bool va_open;
    int width;
    int height;
    int bit_depth;
    uint32_t pixfmt;
    uint64_t frames_decoded;
    bool verbose;
} LsVTAv1State;

static bool extract_av1c(CMVideoFormatDescriptionRef fmt_desc, CFDataRef *out_av1c) {
    *out_av1c = NULL;
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        fmt_desc, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return false;
    CFDataRef av1c = (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("av1C"));
    if (!av1c || CFGetTypeID(av1c) != CFDataGetTypeID()) return false;
    *out_av1c = av1c;
    return true;
}

static OSStatus av1_invalidate(CMBaseObjectRef obj) {
    LsVTAv1State *st = (LsVTAv1State *)CMBaseObjectGetDerivedStorage(obj);
    if (st) {
        if (st->va_open) { ls_va_av1_close(&st->va); st->va_open = false; }
        if (st->fmt_desc) { CFRelease(st->fmt_desc); st->fmt_desc = NULL; }
        st->session = NULL;
    }
    return noErr;
}

static void av1_finalize(CMBaseObjectRef obj) { av1_invalidate(obj); }

static CFStringRef av1_copy_debug_desc(CMBaseObjectRef obj) {
    LsVTAv1State *st = (LsVTAv1State *)CMBaseObjectGetDerivedStorage(obj);
    return CFStringCreateWithFormat(
        kCFAllocatorDefault, NULL,
        CFSTR("<LsVTAV1 %p %dx%d %dbit frames=%llu>"),
        (void *)obj, st ? st->width : 0, st ? st->height : 0,
        st ? st->bit_depth : 0,
        (unsigned long long)(st ? st->frames_decoded : 0));
}

static OSStatus av1_copy_property(CMBaseObjectRef obj, CFStringRef key,
                                  CFAllocatorRef alloc, void *val_out) {
    (void)obj; (void)alloc;
    if (!key || !val_out) return kVTParameterErr;
    if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoDecoder")) ||
        CFEqual(key, CFSTR("RealTime"))) {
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

static OSStatus av1_set_property(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val) {
    (void)obj; (void)key; (void)val;
    return noErr;
}

static OSStatus av1_start_session(VTVideoDecoderRef dec,
                                  VTVideoDecoderSession session,
                                  CMVideoFormatDescriptionRef fmt_desc) {
    LsVTAv1State *st = (LsVTAv1State *)CMBaseObjectGetDerivedStorage(dec);
    if (!st || !session || !fmt_desc) return kVTParameterErr;

    if (st->va_open) { ls_va_av1_close(&st->va); st->va_open = false; }
    if (st->fmt_desc) { CFRelease(st->fmt_desc); st->fmt_desc = NULL; }

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt_desc);
    if (dims.width <= 0 || dims.height <= 0) return kVTVideoDecoderUnsupportedDataFormatErr;

    st->session = session;
    st->fmt_desc = (CMVideoFormatDescriptionRef)CFRetain(fmt_desc);
    st->width = dims.width;
    st->height = dims.height;
    st->bit_depth = 8;

    CFDataRef av1c = NULL;
    const uint8_t *cfg_obus = NULL;
    size_t cfg_obus_len = 0;
    if (extract_av1c(fmt_desc, &av1c)) {
        const uint8_t *p = CFDataGetBytePtr(av1c);
        CFIndex len = CFDataGetLength(av1c);
        if (p && len >= 4 && (p[0] & 0x80u)) {
            bool high_bd = (p[2] & 0x40u) != 0;
            st->bit_depth = high_bd ? 10 : 8;
            if (len > 4) { cfg_obus = p + 4; cfg_obus_len = (size_t)(len - 4); }
        }
    }

    if (ls_va_av1_open(&st->va, (unsigned)st->width, (unsigned)st->height, st->bit_depth) != 0)
        return kVTVideoDecoderNotAvailableNowErr;
    st->va_open = true;

    if (cfg_obus && cfg_obus_len > 0) {
        ls_va_av1_decode_tu(&st->va, cfg_obus, cfg_obus_len);
    }

    bool full_range = (st->va.ps.seq.valid && st->va.ps.seq.color_range);
    if (st->bit_depth > 8) {
        st->pixfmt = full_range ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                                : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    } else {
        st->pixfmt = full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }

    int32_t w = st->width, h = st->height, pf = (int32_t)st->pixfmt;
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
        fprintf(stderr, "[ls-vt-av1] startSession %dx%d %dbit pixfmt=0x%08x -> %d\n",
                st->width, st->height, st->bit_depth, st->pixfmt, (int)err);
    }
    return err;
}

static OSStatus av1_decode_frame(VTVideoDecoderRef dec,
                                 VTVideoDecoderFrame frame,
                                 CMSampleBufferRef sbuf,
                                 VTDecodeFrameFlags flags,
                                 VTDecodeInfoFlags *info_flags_out) {
    LsVTAv1State *st = (LsVTAv1State *)CMBaseObjectGetDerivedStorage(dec);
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

    if (CMBlockBufferGetDataPointer(bb, 0, &len_at_off, NULL, &raw_ptr) == kCMBlockBufferNoErr &&
        len_at_off >= total_len && raw_ptr) {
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

    int r = ls_va_av1_decode_tu(&st->va, data, total_len);
    free(heap_buf);
    if (r < 0) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, kVTVideoDecoderMalfunctionErr, 0, NULL);
        return kVTVideoDecoderMalfunctionErr;
    }
    if (r == 0 || !st->va.have_pic) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, noErr, kVTDecodeInfo_FrameDropped, NULL);
        return noErr;
    }

    st->frames_decoded++;
    if (flags & kVTDecodeFrame_DoNotOutputFrame) {
        VTDecoderSessionEmitDecodedFrame(st->session, frame, noErr, kVTDecodeInfo_FrameDropped, NULL);
        return noErr;
    }

    unsigned out_w = (st->va.cur_w > 0) ? (unsigned)st->va.cur_w : (unsigned)st->width;
    unsigned out_h = (st->va.cur_h > 0) ? (unsigned)st->va.cur_h : (unsigned)st->height;
    bool full_range = (st->va.ps.seq.valid && st->va.ps.seq.color_range);
    uint32_t out_pf = (st->va.bit_depth > 8)
        ? (full_range ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                      : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
        : (full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                      : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);

    CVPixelBufferRef pb = NULL;
    CVReturn cvr = kCVReturnError;
    if (out_w == (unsigned)st->width && out_h == (unsigned)st->height && out_pf == st->pixfmt) {
        CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(st->session);
        if (pool) cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
    }
    if (cvr != kCVReturnSuccess || !pb) {
        CFDictionaryRef empty_io = CFDictionaryCreate(
            kCFAllocatorDefault, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k = kCVPixelBufferIOSurfacePropertiesKey, *v = empty_io;
        CFDictionaryRef pb_attrs = CFDictionaryCreate(
            kCFAllocatorDefault, &k, &v, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)out_w, (size_t)out_h,
                                  out_pf, pb_attrs, &pb);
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

    int copy_rc = ls_va_av1_copy_frame(&st->va, st->va.cur_surf,
                                       dst_y, y_str, dst_uv, uv_str,
                                       out_w, out_h);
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

static OSStatus av1_copy_supported_props(VTVideoDecoderRef dec, CFDictionaryRef *out_dict) {
    (void)dec;
    if (!out_dict) return kVTParameterErr;
    *out_dict = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

static OSStatus av1_set_properties(VTVideoDecoderRef dec, CFDictionaryRef props) {
    (void)dec; (void)props;
    return noErr;
}

static OSStatus av1_copy_serializable_props(VTVideoDecoderRef dec, CFAllocatorRef alloc, CFDictionaryRef *out_dict) {
    (void)dec;
    if (!out_dict) return kVTParameterErr;
    *out_dict = CFDictionaryCreate(
        alloc ? alloc : kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

static Boolean av1_can_accept_fmt(VTVideoDecoderRef dec, CMFormatDescriptionRef fmt_desc) {
    (void)dec;
    if (!fmt_desc) return false;
    return CMFormatDescriptionGetMediaSubType(fmt_desc) == kCMVideoCodecType_AV1;
}

static OSStatus av1_finish_delayed(VTVideoDecoderRef dec) {
    (void)dec;
    return noErr;
}

/* Aligned wrappers keep function pointers 8-byte aligned inside packed CoreMedia vtables */
static const struct { uint32_t pad; CMBaseClass c; } __attribute__((aligned(8))) g_av1_base_held = {
    0, {
        .version              = kCMBaseObject_ClassVersion_1,
        .derivedStorageSize   = sizeof(LsVTAv1State),
        .equal                = NULL,
        .invalidate           = av1_invalidate,
        .finalize             = av1_finalize,
        .copyDebugDescription = av1_copy_debug_desc,
        .copyProperty         = av1_copy_property,
        .setProperty          = av1_set_property,
        .notificationBarrier  = NULL,
        .protocolTable        = NULL,
    }
};

static const struct { uint32_t pad; LsVTDecoderClass c; } __attribute__((aligned(8))) g_av1_dec_held = {
    0, {
        .version                         = 1,
        .startSession                    = av1_start_session,
        .decodeFrame                     = av1_decode_frame,
        .copySupportedPropertyDictionary = av1_copy_supported_props,
        .setProperties                   = av1_set_properties,
        .copySerializableProperties      = av1_copy_serializable_props,
        .canAcceptFormatDescription      = av1_can_accept_fmt,
        .finishDelayedFrames             = av1_finish_delayed,
        .reserved                        = { NULL, NULL, NULL },
    }
};

static const LsVTDecoderVTable g_av1_vtable = {
    .base = {
        .reserved  = NULL,
        .baseClass = &g_av1_base_held.c,
    },
    .decoderClass = &g_av1_dec_held.c,
};

OSStatus LsVTAV1_CreateInstance(
    CMVideoCodecType codecType,
    CFDictionaryRef decoderSpec,
    VTVideoDecoderRef *decoderOut)
{
    (void)decoderSpec;
    if (!decoderOut) return kVTParameterErr;
    *decoderOut = NULL;
    if (codecType != kCMVideoCodecType_AV1) return kVTCouldNotFindVideoDecoderErr;
    if (!ls_va_av1_available()) return kVTVideoDecoderNotAvailableNowErr;

    CMBaseObjectRef obj = NULL;
    OSStatus err = CMDerivedObjectCreate(
        kCFAllocatorDefault, &g_av1_vtable.base, VTVideoDecoderGetClassID(), &obj);
    if (err != noErr || !obj) return err ? err : kVTAllocationFailedErr;

    LsVTAv1State *st = (LsVTAv1State *)CMBaseObjectGetDerivedStorage(obj);
    memset(st, 0, sizeof *st);
    st->verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    *decoderOut = obj;
    return noErr;
}

OSStatus LsVTAV1_Register(void) {
    if (!ls_va_av1_available()) return kVTVideoDecoderNotAvailableNowErr;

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
        CFSTR("com.lisuan.videodecoder.av1.vc9000d"),
        CFSTR("Lisuan 7G100 VC9000D AV1 Decoder"),
        cf_rating,
        kCFBooleanTrue,
    };
    CFDictionaryRef info = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    OSStatus err = reg(kCMVideoCodecType_AV1, info, (void *)LsVTAV1_CreateInstance);
    CFRelease(info);
    CFRelease(cf_rating);
    return err;
}
