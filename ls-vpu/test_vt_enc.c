/*
 * ls-vpu/test_vt_enc.c — Phase 2 VideoToolbox H.264 hardware encoder test
 *
 * 1. Registers LsVTEncH264_Register() (VC9000E) + LsVTH264_Register() (VC9000D).
 * 2. Creates a standard macOS VTCompressionSession (1920x1080 H.264).
 * 3. Verifies UsingHardwareAcceleratedVideoEncoder == true.
 * 4. Encodes frames from both NV12 (420v) and BGRA (32BGRA) CVPixelBuffers.
 * 5. Feeds every emitted CMSampleBuffer directly into VTDecompressionSession
 *    to confirm 100% Apple VideoToolbox encode -> decode round-trip!
 */
#include "ls_vt_enc.h"
#include "ls_vt_h264.h"
#include "ls_vt_hevc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    int encoded_count;
    int keyframe_count;
    int decoded_count;
    int expected_profile_idc;  /* 0 = don't check; 1 = HEVC Main; 2 = HEVC Main10 */
    int expected_bit_depth;    /* 0 = don't check; 8 or 10 */
    int hvcc_checked;
    int hvcc_ok;
    OSType dec_pixfmt;
    size_t total_bytes;
    VTDecompressionSessionRef dec_sess;
    /* Optional PSNR verification for P010 ('x420') round-trip */
    bool check_p010_psnr;
    int w, h;
    double psnr_sum;
    int psnr_frames;
    /* Optional Annex-B bitstream dump for external ffprobe/ffmpeg verification */
    FILE *dump_fp;
} TestCtx;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static uint16_t gen_p010_y(int c, int r, int w, int h, int f) {
    (void)r; (void)h;
    /* Smooth 10-bit luma ramp in video range [64..940], MSB-aligned [15:6] */
    int v10 = 64 + ((c * 876 / (w > 1 ? w - 1 : 1) + f * 17) % 876);
    return (uint16_t)(v10 << 6);
}

static void dec_cb(void *refcon, void *srcRefcon, OSStatus status,
                   VTDecodeInfoFlags flags, CVImageBufferRef img,
                   CMTime pts, CMTime dur) {
    (void)srcRefcon; (void)flags; (void)dur;
    TestCtx *tc = (TestCtx *)refcon;
    if (status == noErr && img) {
        tc->dec_pixfmt = CVPixelBufferGetPixelFormatType(img);
        if (tc->check_p010_psnr &&
            (tc->dec_pixfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
             tc->dec_pixfmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange)) {
            int f = (int)pts.value;
            CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
            const uint8_t *py = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0);
            size_t sy = CVPixelBufferGetBytesPerRowOfPlane(img, 0);
            double mse = 0.0;
            int cnt = 0;
            for (int r = 0; r < tc->h; r += 4) {
                const uint16_t *row = (const uint16_t *)(py + (size_t)r * sy);
                for (int c = 0; c < tc->w; c += 4) {
                    int ref10 = (int)(gen_p010_y(c, r, tc->w, tc->h, f) >> 6);
                    int dec10 = (int)(row[c] >> 6);
                    int diff = dec10 - ref10;
                    mse += (double)diff * (double)diff;
                    cnt++;
                }
            }
            CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
            if (cnt > 0) {
                mse /= (double)cnt;
                double psnr = (mse > 1e-9) ? (10.0 * log10((1023.0 * 1023.0) / mse)) : 99.0;
                tc->psnr_sum += psnr;
                tc->psnr_frames++;
            }
        }
        tc->decoded_count++;
    }
}

static void dump_hvcc_ps_and_nals(TestCtx *tc, CMFormatDescriptionRef fmt, CMSampleBufferRef sb, bool is_key) {
    if (!tc->dump_fp) return;
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    if (is_key) {
        size_t count = 0;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, NULL, NULL, &count, NULL) == noErr) {
            for (size_t i = 0; i < count; i++) {
                const uint8_t *ps = NULL;
                size_t ps_len = 0;
                if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ps, &ps_len, NULL, NULL) == noErr && ps && ps_len > 0) {
                    fwrite(sc, 1, 4, tc->dump_fp);
                    fwrite(ps, 1, ps_len, tc->dump_fp);
                }
            }
        }
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    size_t len = bb ? CMBlockBufferGetDataLength(bb) : 0;
    if (len > 4) {
        uint8_t *tmp = (uint8_t *)malloc(len);
        if (tmp && CMBlockBufferCopyDataBytes(bb, 0, len, tmp) == noErr) {
            size_t pos = 0;
            while (pos + 4 <= len) {
                uint32_t nl = ((uint32_t)tmp[pos] << 24) | ((uint32_t)tmp[pos + 1] << 16) |
                              ((uint32_t)tmp[pos + 2] << 8) | (uint32_t)tmp[pos + 3];
                pos += 4;
                if (nl == 0 || pos + nl > len) break;
                fwrite(sc, 1, 4, tc->dump_fp);
                fwrite(tmp + pos, 1, nl, tc->dump_fp);
                pos += nl;
            }
        }
        free(tmp);
    }
}

static void check_hvcc(TestCtx *tc, CMFormatDescriptionRef fmt) {
    if (tc->hvcc_checked || !tc->expected_profile_idc) return;
    tc->hvcc_checked = 1;
    CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
        fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) return;
    CFDataRef hvcc = (CFDataRef)CFDictionaryGetValue(atoms, CFSTR("hvcC"));
    if (!hvcc || CFGetTypeID(hvcc) != CFDataGetTypeID() || CFDataGetLength(hvcc) < 23) return;
    const uint8_t *p = CFDataGetBytePtr(hvcc);
    int prof_idc = p[1] & 0x1f;
    int bit_luma = (p[17] & 0x07) + 8;
    int bit_chroma = (p[18] & 0x07) + 8;
    printf("  hvcC: general_profile_idc=%d bit_depth_luma=%d bit_depth_chroma=%d\n",
           prof_idc, bit_luma, bit_chroma);
    if (prof_idc == tc->expected_profile_idc &&
        bit_luma == tc->expected_bit_depth &&
        bit_chroma == tc->expected_bit_depth) {
        tc->hvcc_ok = 1;
    }
}

static void enc_cb(void *refcon, void *srcRefcon, OSStatus status,
                   VTEncodeInfoFlags infoFlags, CMSampleBufferRef sb) {
    (void)srcRefcon; (void)infoFlags;
    TestCtx *tc = (TestCtx *)refcon;
    if (status != noErr || !sb) {
        fprintf(stderr, "  [enc_cb] ERROR status=%d sb=%p\n", (int)status, (void *)sb);
        return;
    }
    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
    size_t sz = bb ? CMBlockBufferGetDataLength(bb) : 0;
    tc->encoded_count++;
    tc->total_bytes += sz;

    bool is_key = true;
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (att && CFArrayGetCount(att) > 0) {
        CFDictionaryRef d = (CFDictionaryRef)CFArrayGetValueAtIndex(att, 0);
        if (CFDictionaryContainsKey(d, kCMSampleAttachmentKey_NotSync)) {
            if (CFDictionaryGetValue(d, kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue) {
                is_key = false;
            } else {
                fprintf(stderr, "  [enc_cb] FAIL: keyframe unexpectedly carries kCMSampleAttachmentKey_NotSync=false\n");
                is_key = false;
            }
        }
    }
    if (is_key) tc->keyframe_count++;

    CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
    check_hvcc(tc, fmt);
    dump_hvcc_ps_and_nals(tc, fmt, sb, is_key);

    if (!tc->dec_sess) {
        VTDecompressionOutputCallbackRecord rec = { dec_cb, tc };
        OSStatus dst = VTDecompressionSessionCreate(
            kCFAllocatorDefault, fmt, NULL, NULL, &rec, &tc->dec_sess);
        if (dst != noErr) {
            fprintf(stderr, "  [enc_cb] VTDecompressionSessionCreate failed st=%d\n", (int)dst);
        }
    }
    if (tc->dec_sess) {
        VTDecodeInfoFlags df = 0;
        VTDecompressionSessionDecodeFrame(tc->dec_sess, sb, 0, NULL, &df);
    }
}

static int run_session(const char *label, FourCharCode codec, CFStringRef profile_level,
                       OSType pixfmt, int w, int h, int nframes,
                       int expect_prof_idc, int expect_bd, const char *dump_path) {
    printf("\n=== VideoToolbox %s Encode Test: %s (%dx%d, %d frames) ===\n",
           codec == kCMVideoCodecType_HEVC ? "HEVC" : "H.264", label, w, h, nframes);
    TestCtx tc;
    memset(&tc, 0, sizeof(tc));
    tc.expected_profile_idc = expect_prof_idc;
    tc.expected_bit_depth = expect_bd;
    tc.w = w;
    tc.h = h;
    tc.check_p010_psnr = (pixfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                          pixfmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange);
    if (dump_path) tc.dump_fp = fopen(dump_path, "wb");

    const void *sk[] = { kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder };
    const void *sv[] = { kCFBooleanTrue };
    CFDictionaryRef spec = CFDictionaryCreate(kCFAllocatorDefault, sk, sv, 1,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);

    VTCompressionSessionRef sess = NULL;
    OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, w, h, codec,
        spec, NULL, kCFAllocatorDefault, enc_cb, &tc, &sess);
    CFRelease(spec);
    if (st != noErr || !sess) {
        fprintf(stderr, "VTCompressionSessionCreate FAILED st=%d\n", (int)st);
        if (tc.dump_fp) fclose(tc.dump_fp);
        return 1;
    }

    CFBooleanRef using_hw = kCFBooleanFalse;
    VTSessionCopyProperty(sess, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                          kCFAllocatorDefault, &using_hw);
    bool is_hw = (using_hw == kCFBooleanTrue);
    printf("  UsingHardwareAcceleratedVideoEncoder = %s\n",
           is_hw ? "TRUE (VC9000E!)" : "FALSE (software)");
    if (using_hw) CFRelease(using_hw);

    int32_t br = (w >= 3840) ? 16000000 : ((w >= 1920) ? 8000000 : 4000000);
    int32_t fps = 30, gop = 30;
    CFNumberRef n_br  = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br);
    CFNumberRef n_fps = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps);
    CFNumberRef n_gop = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &gop);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AverageBitRate, n_br);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_ExpectedFrameRate, n_fps);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameInterval, n_gop);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    if (profile_level) {
        VTSessionSetProperty(sess, kVTCompressionPropertyKey_ProfileLevel, profile_level);
    }
    CFRelease(n_br); CFRelease(n_fps); CFRelease(n_gop);

    VTCompressionSessionPrepareToEncodeFrames(sess);

    double t0 = now_ms();
    for (int f = 0; f < nframes; f++) {
        CVPixelBufferRef pb = NULL;
        CVReturn cvr = CVPixelBufferCreate(kCFAllocatorDefault, (size_t)w, (size_t)h, pixfmt, NULL, &pb);
        if (cvr != kCVReturnSuccess || !pb) {
            fprintf(stderr, "CVPixelBufferCreate failed %d\n", (int)cvr);
            break;
        }
        CVPixelBufferLockBaseAddress(pb, 0);
        if (pixfmt == kCVPixelFormatType_32BGRA) {
            uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
            size_t stride = CVPixelBufferGetBytesPerRow(pb);
            for (int r = 0; r < h; r++) {
                uint8_t *row = p + (size_t)r * stride;
                for (int c = 0; c < w; c++) {
                    row[c * 4 + 0] = (uint8_t)((c + f * 6) & 0xff);
                    row[c * 4 + 1] = (uint8_t)((r + f * 4) & 0xff);
                    row[c * 4 + 2] = (uint8_t)(((c + r) / 2 + f * 3) & 0xff);
                    row[c * 4 + 3] = 255;
                }
            }
        } else if (pixfmt == kCVPixelFormatType_ARGB2101010LEPacked) {
            uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
            size_t stride = CVPixelBufferGetBytesPerRow(pb);
            for (int r = 0; r < h; r++) {
                uint32_t *row = (uint32_t *)(p + (size_t)r * stride);
                for (int c = 0; c < w; c++) {
                    uint32_t r10 = (uint32_t)((c * 1023 / (w - 1) + f * 12) & 0x3ff);
                    uint32_t g10 = (uint32_t)((r * 1023 / (h - 1) + f * 8) & 0x3ff);
                    uint32_t b10 = (uint32_t)(((c + r) * 511 / (w + h) + f * 6) & 0x3ff);
                    row[c] = (3u << 30) | (r10 << 20) | (g10 << 10) | b10;
                }
            }
        } else if (pixfmt == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                   pixfmt == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) {
            uint8_t *py = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t sy = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            uint8_t *puv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t suv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            for (int r = 0; r < h; r++) {
                uint16_t *row = (uint16_t *)(py + (size_t)r * sy);
                for (int c = 0; c < w; c++) {
                    row[c] = gen_p010_y(c, r, w, h, f);
                }
            }
            for (int r = 0; r < h / 2; r++) {
                uint16_t *row = (uint16_t *)(puv + (size_t)r * suv);
                for (int c = 0; c < w; c += 2) {
                    int u10 = 256 + (c * 512 / w);
                    int v10 = 256 + (r * 512 / (h / 2));
                    row[c]     = (uint16_t)(u10 << 6);
                    row[c + 1] = (uint16_t)(v10 << 6);
                }
            }
        } else {
            uint8_t *py = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t sy = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            uint8_t *puv = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t suv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            for (int r = 0; r < h; r++) {
                for (int c = 0; c < w; c++) {
                    py[(size_t)r * sy + c] = (uint8_t)((c * 255 / w + f * 8) & 0xff);
                }
            }
            for (int r = 0; r < h / 2; r++) {
                for (int c = 0; c < w; c += 2) {
                    puv[(size_t)r * suv + c] = (uint8_t)(64 + c * 128 / w);
                    puv[(size_t)r * suv + c + 1] = (uint8_t)(64 + r * 128 / (h / 2));
                }
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);

        CMTime pts = CMTimeMake(f, fps);
        CMTime dur = CMTimeMake(1, fps);
        VTEncodeInfoFlags flags = 0;
        st = VTCompressionSessionEncodeFrame(sess, pb, pts, dur, NULL, NULL, &flags);
        CFRelease(pb);
        if (st != noErr) {
            fprintf(stderr, "  EncodeFrame #%d FAILED st=%d\n", f, (int)st);
            break;
        }
    }

    VTCompressionSessionCompleteFrames(sess, kCMTimeInvalid);
    double elapsed = now_ms() - t0;
    if (tc.dec_sess) {
        VTDecompressionSessionWaitForAsynchronousFrames(tc.dec_sess);
        VTDecompressionSessionInvalidate(tc.dec_sess);
        CFRelease(tc.dec_sess);
    }
    VTCompressionSessionInvalidate(sess);
    CFRelease(sess);
    if (tc.dump_fp) fclose(tc.dump_fp);

    char dec_pf[5] = {
        (char)((tc.dec_pixfmt >> 24) & 0xff), (char)((tc.dec_pixfmt >> 16) & 0xff),
        (char)((tc.dec_pixfmt >> 8) & 0xff),  (char)(tc.dec_pixfmt & 0xff), 0
    };
    printf("  RESULT: encoded=%d/%d (keys=%d), total=%zu bytes, avg=%.2f ms/f (%.1f FPS), VT-decoded=%d/%d (pf='%s')",
           tc.encoded_count, nframes, tc.keyframe_count, tc.total_bytes,
           elapsed / nframes, (nframes * 1000.0) / elapsed, tc.decoded_count, nframes, dec_pf);
    if (tc.psnr_frames > 0) {
        printf(", Y-PSNR=%.2f dB", tc.psnr_sum / tc.psnr_frames);
    }
    printf("\n");

    bool ok = is_hw && (tc.encoded_count == nframes) && (tc.decoded_count == nframes);
    if (expect_prof_idc && !tc.hvcc_ok) {
        fprintf(stderr, "  FAIL: hvcC mismatch (expected profile=%d bit_depth=%d)\n", expect_prof_idc, expect_bd);
        ok = false;
    }
    if (tc.psnr_frames > 0 && (tc.psnr_sum / tc.psnr_frames) < 35.0) {
        fprintf(stderr, "  FAIL: 10-bit round-trip PSNR too low (%.2f dB)\n", tc.psnr_sum / tc.psnr_frames);
        ok = false;
    }
    return ok ? 0 : 2;
}

int main(void) {
    OSStatus rs_enc264 = LsVTEncH264_Register();
    OSStatus rs_enc265 = LsVTEncHEVC_Register();
    OSStatus rs_dec264 = LsVTH264_Register();
    OSStatus rs_dec265 = LsVTHEVC_Register();
    printf("Register: encH264=%d encHEVC=%d decH264=%d decHEVC=%d\n",
           (int)rs_enc264, (int)rs_enc265, (int)rs_dec264, (int)rs_dec265);
    if (rs_enc264 != noErr || rs_enc265 != noErr) return 1;

    const char *dump_path = getenv("LS_DUMP_MAIN10");
    int fail = 0;
    /* Existing 8-bit regression tests */
    fail |= run_session("NV12 1080p (8-bit)", kCMVideoCodecType_H264, kVTProfileLevel_H264_Main_AutoLevel,
                        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, 30, 0, 0, NULL);
    fail |= run_session("BGRA 720p (8-bit)", kCMVideoCodecType_H264, kVTProfileLevel_H264_Main_AutoLevel,
                        kCVPixelFormatType_32BGRA, 1280, 720, 20, 0, 0, NULL);
    fail |= run_session("NV12 1080p Main (8-bit)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main_AutoLevel,
                        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, 30, 1, 8, NULL);
    fail |= run_session("BGRA 720p Main (8-bit)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main_AutoLevel,
                        kCVPixelFormatType_32BGRA, 1280, 720, 20, 1, 8, NULL);

    /* New HEVC Main10 (10-bit) tests: 720p / 1080p / 4K + l10r + BGRA->Main10 + auto-upgrade */
    fail |= run_session("P010 720p Main10 (10-bit)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main10_AutoLevel,
                        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 1280, 720, 30, 2, 10, NULL);
    fail |= run_session("P010 1080p Main10 (10-bit)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main10_AutoLevel,
                        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 1920, 1080, 30, 2, 10, dump_path);
    fail |= run_session("P010 4K Main10 (10-bit)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main10_AutoLevel,
                        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 3840, 2160, 20, 2, 10, NULL);
    fail |= run_session("P010 720p Auto-Main10 (no ProfileLevel)", kCMVideoCodecType_HEVC, NULL,
                        kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, 1280, 720, 15, 2, 10, NULL);
    fail |= run_session("l10r 720p Main10 (10-bit RGB)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main10_AutoLevel,
                        kCVPixelFormatType_ARGB2101010LEPacked, 1280, 720, 15, 2, 10, NULL);
    fail |= run_session("BGRA 720p Main10 (8->10-bit)", kCMVideoCodecType_HEVC, kVTProfileLevel_HEVC_Main10_AutoLevel,
                        kCVPixelFormatType_32BGRA, 1280, 720, 15, 2, 10, NULL);

    printf("\nOVERALL: %s\n", fail == 0 ? "ALL PASS" : "FAILED");
    return fail ? 2 : 0;
}
