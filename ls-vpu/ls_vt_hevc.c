/*
 * ls-vpu/ls_vt_hevc.c — Lisuan 7G100 VC9000D VideoToolbox HEVC (H.265) 8/10-bit HW decoder plugin
 */
#include "ls_vt_hevc.h"
#include "ls_va_hevc.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    VTVideoDecoderSession session;
    CMVideoFormatDescriptionRef fmt_desc;
    LsVaHevcDec va;
    bool va_open;
    int nal_len_size;
    int width;
    int height;
    int bit_depth;
    uint32_t pixfmt;
    uint64_t frames_decoded;
    bool verbose;
} LsVTHevcState;

static int parse_hvcc_and_feed(LsVTHevcState *st, CFDataRef hvcc) {
    const uint8_t *p = CFDataGetBytePtr(hvcc);
    CFIndex len = CFDataGetLength(hvcc);
    if (!p || len < 23 || p[0] != 1) return -1;

    int luma_minus8 = p[17] & 0x07;
    st->bit_depth = (luma_minus8 > 0) ? 10 : 8;
    st->nal_len_size = (p[21] & 0x03) + 1;

    if (ls_va_hevc_open(&st->va, (unsigned)st->width, (unsigned)st->height, st->bit_depth) != 0)
        return -1;
    st->va_open = true;

    int num_arrays = p[22];
    CFIndex pos = 23;
    for (int a = 0; a < num_arrays; a++) {
        if (pos + 3 > len) return -1;
        pos += 1; /* array_completeness + nal_unit_type */
        uint16_t num_nals = ((uint16_t)p[pos] << 8) | p[pos + 1];
        pos += 2;
        for (uint16_t i = 0; i < num_nals; i++) {
            if (pos + 2 > len) return -1;
            uint16_t nlen = ((uint16_t)p[pos] << 8) | p[pos + 1];
            pos += 2;
            if (pos + nlen > len) return -1;
            ls_va_hevc_nal(&st->va, p + pos, nlen);
            pos += nlen;
        }
    }
    return 0;
}

static bool extract_hvcc(CMVideoFormatDescriptionRef fmt_desc, CFDataRef *out_hvcc) {
    *out_hvcc = NULL;
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        fmt_desc, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return false;
    CFDataRef hvcc = (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("hvcC"));
    if (!hvcc || CFGetTypeID(hvcc) != CFDataGetTypeID()) return false;
    *out_hvcc = hvcc;
    return true;
}

static OSStatus hevc_invalidate(CMBaseObjectRef obj) {
    LsVTHevcState *st = (LsVTHevcState *)CMBaseObjectGetDerivedStorage(obj);
    if (st) {
        if (st->va_open) { ls_va_hevc_close(&st->va); st->va_open = false; }
        if (st->fmt_desc) { CFRelease(st->fmt_desc); st->fmt_desc = NULL; }
        st->session = NULL;
    }
    return noErr;
}

static void hevc_finalize(CMBaseObjectRef obj) { hevc_invalidate(obj); }

static CFStringRef hevc_copy_debug_desc(CMBaseObjectRef obj) {
    LsVTHevcState *st = (LsVTHevcState *)CMBaseObjectGetDerivedStorage(obj);
    return CFStringCreateWithFormat(
        kCFAllocatorDefault, NULL,
        CFSTR("<LsVTHEVC %p %dx%d %dbit frames=%llu>"),
        (void *)obj, st ? st->width : 0, st ? st->height : 0,
        st ? st->bit_depth : 0,
        (unsigned long long)(st ? st->frames_decoded : 0));
}

static OSStatus hevc_copy_property(CMBaseObjectRef obj, CFStringRef key,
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

static OSStatus hevc_set_property(CMBaseObjectRef obj, CFStringRef key, CFTypeRef val) {
    (void)obj; (void)key; (void)val;
    return noErr;
}

static OSStatus hevc_start_session(VTVideoDecoderRef dec,
                                   VTVideoDecoderSession session,
                                   CMVideoFormatDescriptionRef fmt_desc) {
    LsVTHevcState *st = (LsVTHevcState *)CMBaseObjectGetDerivedStorage(dec);
    if (!st || !session || !fmt_desc) return kVTParameterErr;

    if (st->va_open) { ls_va_hevc_close(&st->va); st->va_open = false; }
    if (st->fmt_desc) { CFRelease(st->fmt_desc); st->fmt_desc = NULL; }

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt_desc);
    if (dims.width <= 0 || dims.height <= 0) return kVTVideoDecoderUnsupportedDataFormatErr;

    st->session = session;
    st->fmt_desc = (CMVideoFormatDescriptionRef)CFRetain(fmt_desc);
    st->width = dims.width;
    st->height = dims.height;
    st->nal_len_size = 4;
    st->bit_depth = 8;

    CFDataRef hvcc = NULL;
    if (extract_hvcc(fmt_desc, &hvcc)) {
        if (parse_hvcc_and_feed(st, hvcc) != 0) {
            if (st->verbose) fprintf(stderr, "[ls-vt-hevc] parse_hvcc_and_feed failed\n");
            return kVTVideoDecoderBadDataErr;
        }
    } else {
        if (ls_va_hevc_open(&st->va, (unsigned)st->width, (unsigned)st->height, 8) != 0)
            return kVTVideoDecoderNotAvailableNowErr;
        st->va_open = true;
    }

    bool full_range = false;
    for (int i = 0; i < 16; i++) {
        if (st->va.params.sps[i].valid) {
            full_range = (st->va.params.sps[i].vui_present && st->va.params.sps[i].video_full_range_flag);
            break;
        }
    }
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
        fprintf(stderr, "[ls-vt-hevc] startSession %dx%d %dbit nal_len=%d pixfmt=0x%08x -> %d\n",
                st->width, st->height, st->bit_depth, st->nal_len_size, st->pixfmt, (int)err);
    }
    return err;
}

static OSStatus hevc_decode_frame(VTVideoDecoderRef dec,
                                  VTVideoDecoderFrame frame,
                                  CMSampleBufferRef sbuf,
                                  VTDecodeFrameFlags flags,
                                  VTDecodeInfoFlags *info_flags_out) {
    LsVTHevcState *st = (LsVTHevcState *)CMBaseObjectGetDerivedStorage(dec);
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

    size_t pos = 0;
    const uint8_t *nal = NULL;
    size_t nal_len = 0;
    int got_pic = 0;
    while (hevc_next_lenpfx(data, total_len, st->nal_len_size, &pos, &nal, &nal_len)) {
        int r = ls_va_hevc_nal(&st->va, nal, nal_len);
        if (r < 0) {
            free(heap_buf);
            VTDecoderSessionEmitDecodedFrame(st->session, frame, kVTVideoDecoderBadDataErr, 0, NULL);
            return kVTVideoDecoderBadDataErr;
        }
        if (r > 0) got_pic = 1;
    }
    free(heap_buf);

    int fr = ls_va_hevc_flush(&st->va);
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

    CVPixelBufferRef pb = NULL;
    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(st->session);
    CVReturn cvr = kCVReturnError;
    if (pool) cvr = CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pb);
    if (cvr != kCVReturnSuccess || !pb) {
        CFDictionaryRef empty_io = CFDictionaryCreate(
            kCFAllocatorDefault, NULL, NULL, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *k = kCVPixelBufferIOSurfacePropertiesKey, *v = empty_io;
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

    int copy_rc = ls_va_hevc_copy_frame(&st->va, st->va.cur_surf,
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

static OSStatus hevc_copy_supported_props(VTVideoDecoderRef dec, CFDictionaryRef *out_dict) {
    (void)dec;
    if (!out_dict) return kVTParameterErr;
    *out_dict = CFDictionaryCreate(
        kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

static OSStatus hevc_set_properties(VTVideoDecoderRef dec, CFDictionaryRef props) {
    (void)dec; (void)props;
    return noErr;
}

static OSStatus hevc_copy_serializable_props(VTVideoDecoderRef dec, CFAllocatorRef alloc, CFDictionaryRef *out_dict) {
    (void)dec;
    if (!out_dict) return kVTParameterErr;
    *out_dict = CFDictionaryCreate(
        alloc ? alloc : kCFAllocatorDefault, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    return noErr;
}

#ifndef kLsCodecType_HEV1
#define kLsCodecType_HEV1 ((CMVideoCodecType)'hev1')
#endif

static Boolean hevc_can_accept_fmt(VTVideoDecoderRef dec, CMFormatDescriptionRef fmt_desc) {
    (void)dec;
    if (!fmt_desc) return false;
    CMVideoCodecType st = CMFormatDescriptionGetMediaSubType(fmt_desc);
    return st == kCMVideoCodecType_HEVC || st == kLsCodecType_HEV1;
}

static OSStatus hevc_finish_delayed(VTVideoDecoderRef dec) {
    LsVTHevcState *st = (LsVTHevcState *)CMBaseObjectGetDerivedStorage(dec);
    if (st && st->va_open) ls_va_hevc_flush(&st->va);
    return noErr;
}

/* Aligned wrappers keep function pointers 8-byte aligned inside packed CoreMedia vtables */
static const struct { uint32_t pad; CMBaseClass c; } __attribute__((aligned(8))) g_hevc_base_held = {
    0, {
        .version              = kCMBaseObject_ClassVersion_1,
        .derivedStorageSize   = sizeof(LsVTHevcState),
        .equal                = NULL,
        .invalidate           = hevc_invalidate,
        .finalize             = hevc_finalize,
        .copyDebugDescription = hevc_copy_debug_desc,
        .copyProperty         = hevc_copy_property,
        .setProperty          = hevc_set_property,
        .notificationBarrier  = NULL,
        .protocolTable        = NULL,
    }
};

static const struct { uint32_t pad; LsVTDecoderClass c; } __attribute__((aligned(8))) g_hevc_dec_held = {
    0, {
        .version                         = 1,
        .startSession                    = hevc_start_session,
        .decodeFrame                     = hevc_decode_frame,
        .copySupportedPropertyDictionary = hevc_copy_supported_props,
        .setProperties                   = hevc_set_properties,
        .copySerializableProperties      = hevc_copy_serializable_props,
        .canAcceptFormatDescription      = hevc_can_accept_fmt,
        .finishDelayedFrames             = hevc_finish_delayed,
        .reserved                        = { NULL, NULL, NULL },
    }
};

static const LsVTDecoderVTable g_hevc_vtable = {
    .base = {
        .reserved  = NULL,
        .baseClass = &g_hevc_base_held.c,
    },
    .decoderClass = &g_hevc_dec_held.c,
};

OSStatus LsVTHEVC_CreateInstance(
    CMVideoCodecType codecType,
    CFDictionaryRef decoderSpec,
    VTVideoDecoderRef *decoderOut)
{
    (void)decoderSpec;
    if (!decoderOut) return kVTParameterErr;
    *decoderOut = NULL;
    if (codecType != kCMVideoCodecType_HEVC && codecType != kLsCodecType_HEV1)
        return kVTCouldNotFindVideoDecoderErr;
    if (!ls_va_hevc_available()) return kVTVideoDecoderNotAvailableNowErr;

    CMBaseObjectRef obj = NULL;
    OSStatus err = CMDerivedObjectCreate(
        kCFAllocatorDefault, &g_hevc_vtable.base, VTVideoDecoderGetClassID(), &obj);
    if (err != noErr || !obj) return err ? err : kVTAllocationFailedErr;

    LsVTHevcState *st = (LsVTHevcState *)CMBaseObjectGetDerivedStorage(obj);
    memset(st, 0, sizeof *st);
    st->verbose = (getenv("LS_VPU_VERBOSE") != NULL);

    *decoderOut = obj;
    return noErr;
}

OSStatus LsVTHEVC_Register(void) {
    if (!ls_va_hevc_available()) return kVTVideoDecoderNotAvailableNowErr;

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
        CFSTR("com.lisuan.videodecoder.hevc.vc9000d"),
        CFSTR("Lisuan 7G100 VC9000D HEVC Decoder"),
        cf_rating,
        kCFBooleanTrue,
    };
    CFDictionaryRef info = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    OSStatus err = reg(kCMVideoCodecType_HEVC, info, (void *)LsVTHEVC_CreateInstance);
    CFRelease(info);

    /* Also register 'hev1' (in-band parameter sets, commonly used by Bilibili / MSE / FFmpeg MP4) */
    const void *vals_hev1[4] = {
        CFSTR("com.lisuan.videodecoder.hev1.vc9000d"),
        CFSTR("Lisuan 7G100 VC9000D HEVC (hev1) Decoder"),
        cf_rating,
        kCFBooleanTrue,
    };
    CFDictionaryRef info_hev1 = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals_hev1, 4,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    (void)reg(kLsCodecType_HEV1, info_hev1, (void *)LsVTHEVC_CreateInstance);
    CFRelease(info_hev1);
    CFRelease(cf_rating);
    return err;
}
