/*
 * ls-vpu/test_vt_h264.c — End-to-end macOS VideoToolbox H.264 hardware decode test
 *
 * Registers Lisuan 7G100 VC9000D H.264 decoder via LsVTH264_Register(), creates a
 * standard VTDecompressionSession with RequireHardwareAcceleratedVideoDecoder=YES,
 * decodes an Annex-B H.264 bitstream (single IDR or multi-frame GOP), and optionally
 * compares every decoded NV12 frame bit-by-bit against an FFmpeg software oracle.
 *
 * Usage:
 *   ./test_vt_h264 [input.h264 [oracle.nv12]]
 */
#include "ls_vt_h264.h"
#include "parse/h264parse.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    FILE *oracle_fp;
    int width;
    int height;
    int frame_count;
    int max_y_diff;
    int max_uv_diff;
    uint64_t sum_y_diff;
    uint64_t sum_uv_diff;
    uint64_t total_y_px;
    uint64_t total_uv_px;
    int iosurface_ok;
} TestCtx;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static void vt_output_cb(void *refcon, void *src_refcon, OSStatus status,
                         VTDecodeInfoFlags info_flags, CVImageBufferRef img_buf,
                         CMTime pts, CMTime dur) {
    (void)info_flags; (void)pts; (void)dur;
    TestCtx *tc = (TestCtx *)refcon;
    intptr_t disp_idx = (intptr_t)src_refcon;
    if (status != noErr || !img_buf) {
        fprintf(stderr, "[VT-CB] frame=%d ERROR status=%d img=%p\n",
                tc->frame_count, (int)status, (void *)img_buf);
        return;
    }

    CVPixelBufferRef pb = (CVPixelBufferRef)img_buf;
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    OSType pf = CVPixelBufferGetPixelFormatType(pb);
    IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb);
    if (ios) tc->iosurface_ok++;

    if (tc->frame_count == 0) {
        printf("[VT-CB] first frame: %zux%zu pixfmt=0x%08x iosurface=%s\n",
               w, h, (unsigned)pf, ios ? "YES" : "NO");
    }

    if (tc->oracle_fp) {
        size_t y_sz = w * h;
        size_t uv_sz = w * (h / 2);
        size_t f_sz = y_sz + uv_sz;
        uint8_t *ref = malloc(f_sz);
        if (ref && fseeko(tc->oracle_fp, (off_t)disp_idx * (off_t)f_sz, SEEK_SET) == 0 &&
            fread(ref, 1, f_sz, tc->oracle_fp) == f_sz) {
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *hw_y = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t y_str = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            const uint8_t *hw_uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t uv_str = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

            for (size_t y = 0; y < h; y++) {
                for (size_t x = 0; x < w; x++) {
                    int d = abs((int)hw_y[y * y_str + x] - (int)ref[y * w + x]);
                    if (d > tc->max_y_diff) tc->max_y_diff = d;
                    tc->sum_y_diff += (uint64_t)d;
                }
            }
            for (size_t y = 0; y < h / 2; y++) {
                for (size_t x = 0; x < w; x++) {
                    int d = abs((int)hw_uv[y * uv_str + x] - (int)ref[y_sz + y * w + x]);
                    if (d > tc->max_uv_diff) tc->max_uv_diff = d;
                    tc->sum_uv_diff += (uint64_t)d;
                }
            }
            tc->total_y_px += y_sz;
            tc->total_uv_px += uv_sz;
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
        free(ref);
    }

    tc->frame_count++;
}

static OSStatus feed_au(VTDecompressionSessionRef sess,
                        CMVideoFormatDescriptionRef fmt,
                        const uint8_t *au_avcc, size_t au_len, int dts_idx, int disp_idx) {
    CMBlockBufferRef bb = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, NULL, au_len, kCFAllocatorDefault,
        NULL, 0, au_len, kCMBlockBufferAssureMemoryNowFlag, &bb);
    if (st != noErr) return st;

    st = CMBlockBufferReplaceDataBytes(au_avcc, bb, 0, au_len);
    if (st != noErr) { CFRelease(bb); return st; }

    CMSampleTimingInfo timing = {
        .duration = CMTimeMake(1, 30),
        .presentationTimeStamp = CMTimeMake(disp_idx, 30),
        .decodeTimeStamp = CMTimeMake(dts_idx, 30),
    };
    CMSampleBufferRef sbuf = NULL;
    st = CMSampleBufferCreateReady(
        kCFAllocatorDefault, bb, fmt, 1, 1, &timing, 1, &au_len, &sbuf);
    CFRelease(bb);
    if (st != noErr) return st;

    VTDecodeInfoFlags info = 0;
    st = VTDecompressionSessionDecodeFrame(sess, sbuf, 0, (void *)(intptr_t)disp_idx, &info);
    CFRelease(sbuf);
    return st;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *h264_path = (argc > 1) ? argv[1] : "/tmp/ls_test_128x128.h264";
    const char *ref_path  = (argc > 2) ? argv[2] : (argc == 1 ? "/tmp/ls_test_128x128_ref.nv12" : NULL);

    FILE *fh = fopen(h264_path, "rb");
    if (!fh) { perror(h264_path); return 1; }
    fseek(fh, 0, SEEK_END);
    long fsz = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    if (fsz <= 0) { fclose(fh); return 1; }
    uint8_t *bs = malloc((size_t)fsz);
    if (!bs || fread(bs, 1, (size_t)fsz, fh) != (size_t)fsz) { fclose(fh); free(bs); return 1; }
    fclose(fh);

    /* 1. Register Lisuan 7G100 VC9000D H.264 decoder with VideoToolbox */
    OSStatus st = LsVTH264_Register();
    printf("[1] LsVTH264_Register -> st=%d\n", (int)st);
    if (st != noErr) { free(bs); return 2; }

    /* 2. Extract SPS & PPS from Annex-B stream */
    const uint8_t *sps_ptr = NULL, *pps_ptr = NULL;
    size_t sps_len = 0, pps_len = 0;
    size_t pos = 0;
    const uint8_t *nal = NULL;
    size_t nal_len = 0;
    while (h264_next_annexb(bs, (size_t)fsz, &pos, &nal, &nal_len)) {
        int nt = nal[0] & 0x1f;
        if (nt == H264_NAL_SPS && !sps_ptr) { sps_ptr = nal; sps_len = nal_len; }
        if (nt == H264_NAL_PPS && !pps_ptr) { pps_ptr = nal; pps_len = nal_len; }
    }
    if (!sps_ptr || !pps_ptr) {
        fprintf(stderr, "Missing SPS or PPS in %s\n", h264_path);
        free(bs);
        return 3;
    }

    const uint8_t *ps_ptrs[2] = { sps_ptr, pps_ptr };
    size_t ps_lens[2] = { sps_len, pps_len };
    CMVideoFormatDescriptionRef fmt = NULL;
    st = CMVideoFormatDescriptionCreateFromH264ParameterSets(
        kCFAllocatorDefault, 2, ps_ptrs, ps_lens, 4, &fmt);
    printf("[2] CMVideoFormatDescriptionCreateFromH264ParameterSets -> st=%d\n", (int)st);
    if (st != noErr || !fmt) { free(bs); return 4; }

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    printf("    dimensions: %dx%d\n", dims.width, dims.height);

    /* 3. Create VTDecompressionSession requiring hardware acceleration */
    const void *spec_k[1] = { kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder };
    const void *spec_v[1] = { kCFBooleanTrue };
    CFDictionaryRef dec_spec = CFDictionaryCreate(
        kCFAllocatorDefault, spec_k, spec_v, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    TestCtx tc;
    memset(&tc, 0, sizeof tc);
    tc.width = dims.width;
    tc.height = dims.height;
    if (ref_path) tc.oracle_fp = fopen(ref_path, "rb");

    VTDecompressionOutputCallbackRecord cb = {
        .decompressionOutputCallback = vt_output_cb,
        .decompressionOutputRefCon = &tc,
    };

    VTDecompressionSessionRef sess = NULL;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, dec_spec, NULL, &cb, &sess);
    CFRelease(dec_spec);
    printf("[3] VTDecompressionSessionCreate(RequireHW=YES) -> st=%d sess=%p\n", (int)st, (void *)sess);
    if (st != noErr || !sess) {
        if (tc.oracle_fp) fclose(tc.oracle_fp);
        CFRelease(fmt);
        free(bs);
        return 5;
    }

    CFBooleanRef using_hw = NULL;
    VTSessionCopyProperty(sess, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                          kCFAllocatorDefault, &using_hw);
    printf("[4] UsingHardwareAcceleratedVideoDecoder = %s\n",
           (using_hw && CFBooleanGetValue(using_hw)) ? "YES" : "NO");
    if (using_hw) CFRelease(using_hw);

    /* 4. Group NALUs into access units (length-prefixed) and decode */
    H264Params params;
    memset(&params, 0, sizeof params);
    H264PocState poc_st;
    memset(&poc_st, 0, sizeof poc_st);
    H264Slice prev_sh;
    bool have_prev = false;
    int gop_base = 0;

    uint8_t *au = NULL;
    size_t au_len = 0, au_cap = 0;
    int submitted = 0;

    double t0 = now_ms();
    pos = 0;
    while (h264_next_annexb(bs, (size_t)fsz, &pos, &nal, &nal_len)) {
        int nt = nal[0] & 0x1f;
        if (nt == H264_NAL_SPS) { h264_parse_sps(&params, nal, nal_len); continue; }
        if (nt == H264_NAL_PPS) { h264_parse_pps(&params, nal, nal_len); continue; }
        if (nt != H264_NAL_SLICE && nt != H264_NAL_IDR) continue;

        H264Slice cur_sh;
        if (h264_parse_slice_header(&params, nal, nal_len, &cur_sh) != 0) continue;

        if (have_prev && h264_new_picture(&params, &prev_sh, &cur_sh)) {
            const H264Pps *pps = &params.pps[prev_sh.pps_id];
            const H264Sps *sps = pps->valid ? &params.sps[pps->sps_id] : NULL;
            int top_poc = 0, bot_poc = 0;
            if (sps && sps->valid) h264_poc(&poc_st, sps, &prev_sh, &top_poc, &bot_poc);
            if (prev_sh.idr) gop_base = submitted;
            int disp_idx = gop_base + (top_poc / 2);
            st = feed_au(sess, fmt, au, au_len, submitted++, disp_idx);
            if (st != noErr) fprintf(stderr, "[WARN] feed_au #%d -> %d\n", submitted - 1, (int)st);
            au_len = 0;
        }

        if (au_len + 4 + nal_len > au_cap) {
            size_t ncap = au_cap ? au_cap * 2 : 65536;
            while (ncap < au_len + 4 + nal_len) ncap *= 2;
            au = realloc(au, ncap);
            au_cap = ncap;
        }
        uint32_t be_len = (uint32_t)nal_len;
        au[au_len + 0] = (uint8_t)(be_len >> 24);
        au[au_len + 1] = (uint8_t)(be_len >> 16);
        au[au_len + 2] = (uint8_t)(be_len >> 8);
        au[au_len + 3] = (uint8_t)(be_len);
        memcpy(au + au_len + 4, nal, nal_len);
        au_len += 4 + nal_len;
        prev_sh = cur_sh;
        have_prev = true;
    }
    if (au_len > 0) {
        const H264Pps *pps = &params.pps[prev_sh.pps_id];
        const H264Sps *sps = pps->valid ? &params.sps[pps->sps_id] : NULL;
        int top_poc = 0, bot_poc = 0;
        if (sps && sps->valid) h264_poc(&poc_st, sps, &prev_sh, &top_poc, &bot_poc);
        if (prev_sh.idr) gop_base = submitted;
        int disp_idx = gop_base + (top_poc / 2);
        st = feed_au(sess, fmt, au, au_len, submitted++, disp_idx);
        if (st != noErr) fprintf(stderr, "[WARN] feed_au #%d -> %d\n", submitted - 1, (int)st);
    }

    VTDecompressionSessionWaitForAsynchronousFrames(sess);
    double dt = now_ms() - t0;

    printf("[5] Decoded %d/%d frames in %.2f ms (%.1f FPS), IOSurface=%d/%d\n",
           tc.frame_count, submitted, dt,
           dt > 0.0 ? (tc.frame_count * 1000.0 / dt) : 0.0,
           tc.iosurface_ok, tc.frame_count);

    int exit_code = (tc.frame_count == submitted && tc.frame_count > 0) ? 0 : 6;
    if (tc.oracle_fp) {
        printf("=== VT HW DECODE vs FFMPEG ORACLE ===\n");
        printf("  Y  plane: max_diff=%d, mean_diff=%.4f\n",
               tc.max_y_diff, tc.total_y_px ? (double)tc.sum_y_diff / (double)tc.total_y_px : -1.0);
        printf("  UV plane: max_diff=%d, mean_diff=%.4f\n",
               tc.max_uv_diff, tc.total_uv_px ? (double)tc.sum_uv_diff / (double)tc.total_uv_px : -1.0);
        if (tc.max_y_diff > 0 || tc.max_uv_diff > 0) exit_code = 7;
        fclose(tc.oracle_fp);
    }

    VTDecompressionSessionInvalidate(sess);
    CFRelease(sess);
    CFRelease(fmt);
    free(au);
    free(bs);
    printf("RESULT: %s\n", exit_code == 0 ? "PASS" : "FAIL");
    return exit_code;
}
