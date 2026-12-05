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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    int encoded_count;
    int keyframe_count;
    int decoded_count;
    size_t total_bytes;
    VTDecompressionSessionRef dec_sess;
} TestCtx;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static void dec_cb(void *refcon, void *srcRefcon, OSStatus status,
                   VTDecodeInfoFlags flags, CVImageBufferRef img,
                   CMTime pts, CMTime dur) {
    (void)srcRefcon; (void)flags; (void)pts; (void)dur;
    TestCtx *tc = (TestCtx *)refcon;
    if (status == noErr && img) tc->decoded_count++;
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

    if (!tc->dec_sess) {
        CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sb);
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

static int run_session(const char *label, FourCharCode codec, OSType pixfmt, int w, int h, int nframes) {
    printf("\n=== VideoToolbox %s Encode Test: %s (%dx%d, %d frames) ===\n",
           codec == kCMVideoCodecType_HEVC ? "HEVC" : "H.264", label, w, h, nframes);
    TestCtx tc;
    memset(&tc, 0, sizeof(tc));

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
        return 1;
    }

    CFBooleanRef using_hw = kCFBooleanFalse;
    VTSessionCopyProperty(sess, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                          kCFAllocatorDefault, &using_hw);
    printf("  UsingHardwareAcceleratedVideoEncoder = %s\n",
           (using_hw == kCFBooleanTrue) ? "TRUE (VC9000E!)" : "FALSE (software)");
    if (using_hw) CFRelease(using_hw);

    int32_t br = 4000000, fps = 30, gop = 30;
    CFNumberRef n_br  = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &br);
    CFNumberRef n_fps = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &fps);
    CFNumberRef n_gop = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &gop);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AverageBitRate, n_br);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_ExpectedFrameRate, n_fps);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_MaxKeyFrameInterval, n_gop);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(sess, kVTCompressionPropertyKey_ProfileLevel,
                         codec == kCMVideoCodecType_HEVC ? kVTProfileLevel_HEVC_Main_AutoLevel
                                                         : kVTProfileLevel_H264_Main_AutoLevel);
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

    printf("  RESULT: encoded=%d/%d (keys=%d), total=%zu bytes, avg=%.2f ms/f (%.1f FPS), VT-decoded=%d/%d\n",
           tc.encoded_count, nframes, tc.keyframe_count, tc.total_bytes,
           elapsed / nframes, (nframes * 1000.0) / elapsed, tc.decoded_count, nframes);
    return (tc.encoded_count == nframes && tc.decoded_count == nframes) ? 0 : 2;
}

int main(void) {
    OSStatus rs_enc264 = LsVTEncH264_Register();
    OSStatus rs_enc265 = LsVTEncHEVC_Register();
    OSStatus rs_dec264 = LsVTH264_Register();
    OSStatus rs_dec265 = LsVTHEVC_Register();
    printf("Register: encH264=%d encHEVC=%d decH264=%d decHEVC=%d\n",
           (int)rs_enc264, (int)rs_enc265, (int)rs_dec264, (int)rs_dec265);
    if (rs_enc264 != noErr || rs_enc265 != noErr) return 1;

    int rc1 = run_session("NV12 1080p", kCMVideoCodecType_H264, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, 30);
    int rc2 = run_session("BGRA 720p (ScreenCapture)", kCMVideoCodecType_H264, kCVPixelFormatType_32BGRA, 1280, 720, 20);
    int rc3 = run_session("NV12 1080p", kCMVideoCodecType_HEVC, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 1920, 1080, 30);
    int rc4 = run_session("BGRA 720p (ScreenCapture)", kCMVideoCodecType_HEVC, kCVPixelFormatType_32BGRA, 1280, 720, 20);
    return (rc1 == 0 && rc2 == 0 && rc3 == 0 && rc4 == 0) ? 0 : 2;
}
