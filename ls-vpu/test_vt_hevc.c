/*
 * ls-vpu/test_vt_hevc.c — End-to-end macOS VideoToolbox HEVC (8/10-bit) HW decode test
 *
 * Usage:
 *   ./test_vt_hevc input.h265 [oracle.nv12_or_p010]
 */
#include "ls_vt_hevc.h"
#include "parse/hevcparse.h"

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
    int width, height;
    int bit_depth;
    int frame_count;
    int max_y_diff, max_uv_diff;
    uint64_t sum_y_diff, sum_uv_diff;
    uint64_t total_y_px, total_uv_px;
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
        fprintf(stderr, "[VT-HEVC-CB] frame=%d ERROR status=%d\n", tc->frame_count, (int)status);
        return;
    }

    CVPixelBufferRef pb = (CVPixelBufferRef)img_buf;
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    OSType pf = CVPixelBufferGetPixelFormatType(pb);
    IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb);
    if (ios) tc->iosurface_ok++;

    if (tc->frame_count == 0) {
        printf("[VT-HEVC-CB] first frame: %zux%zu pixfmt=0x%08x iosurface=%s\n",
               w, h, (unsigned)pf, ios ? "YES" : "NO");
    }

    if (tc->oracle_fp) {
        size_t bpp = (tc->bit_depth > 8) ? 2 : 1;
        size_t y_sz = w * h * bpp;
        size_t uv_sz = w * (h / 2) * bpp;
        size_t f_sz = y_sz + uv_sz;
        uint8_t *ref = malloc(f_sz);
        if (ref && fseeko(tc->oracle_fp, (off_t)disp_idx * (off_t)f_sz, SEEK_SET) == 0 &&
            fread(ref, 1, f_sz, tc->oracle_fp) == f_sz) {
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *hw_y  = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t y_str         = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            const uint8_t *hw_uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t uv_str        = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

            if (bpp == 1) {
                for (size_t y = 0; y < h; y++)
                    for (size_t x = 0; x < w; x++) {
                        int d = abs((int)hw_y[y * y_str + x] - (int)ref[y * w + x]);
                        if (d > tc->max_y_diff) tc->max_y_diff = d;
                        tc->sum_y_diff += (uint64_t)d;
                    }
                for (size_t y = 0; y < h / 2; y++)
                    for (size_t x = 0; x < w; x++) {
                        int d = abs((int)hw_uv[y * uv_str + x] - (int)ref[y_sz + y * w + x]);
                        if (d > tc->max_uv_diff) tc->max_uv_diff = d;
                        tc->sum_uv_diff += (uint64_t)d;
                    }
            } else {
                const uint16_t *rf_y = (const uint16_t *)ref;
                const uint16_t *rf_uv = (const uint16_t *)(ref + y_sz);
                for (size_t y = 0; y < h; y++) {
                    const uint16_t *hy = (const uint16_t *)(hw_y + y * y_str);
                    for (size_t x = 0; x < w; x++) {
                        int d = abs((int)(hy[x] >> 6) - (int)(rf_y[y * w + x] >> 6));
                        if (d > tc->max_y_diff) tc->max_y_diff = d;
                        tc->sum_y_diff += (uint64_t)d;
                    }
                }
                for (size_t y = 0; y < h / 2; y++) {
                    const uint16_t *huv = (const uint16_t *)(hw_uv + y * uv_str);
                    for (size_t x = 0; x < w; x++) {
                        int d = abs((int)(huv[x] >> 6) - (int)(rf_uv[y * w + x] >> 6));
                        if (d > tc->max_uv_diff) tc->max_uv_diff = d;
                        tc->sum_uv_diff += (uint64_t)d;
                    }
                }
            }
            tc->total_y_px += w * h;
            tc->total_uv_px += w * (h / 2);
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
        free(ref);
    }

    tc->frame_count++;
}

static OSStatus feed_au(VTDecompressionSessionRef sess,
                        CMVideoFormatDescriptionRef fmt,
                        const uint8_t *au, size_t au_len, int dts_idx, int disp_idx) {
    CMBlockBufferRef bb = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(
        kCFAllocatorDefault, NULL, au_len, kCFAllocatorDefault,
        NULL, 0, au_len, kCMBlockBufferAssureMemoryNowFlag, &bb);
    if (st != noErr) return st;
    st = CMBlockBufferReplaceDataBytes(au, bb, 0, au_len);
    if (st != noErr) { CFRelease(bb); return st; }

    CMSampleTimingInfo timing = {
        .duration = CMTimeMake(1, 30),
        .presentationTimeStamp = CMTimeMake(disp_idx, 30),
        .decodeTimeStamp = CMTimeMake(dts_idx, 30),
    };
    CMSampleBufferRef sbuf = NULL;
    st = CMSampleBufferCreateReady(kCFAllocatorDefault, bb, fmt, 1, 1, &timing, 1, &au_len, &sbuf);
    CFRelease(bb);
    if (st != noErr) return st;

    VTDecodeInfoFlags info = 0;
    st = VTDecompressionSessionDecodeFrame(sess, sbuf, 0, (void *)(intptr_t)disp_idx, &info);
    CFRelease(sbuf);
    return st;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 2) { fprintf(stderr, "Usage: %s input.h265 [oracle.nv12_or_p010]\n", argv[0]); return 1; }
    const char *h265_path = argv[1];
    const char *ref_path  = (argc > 2) ? argv[2] : NULL;

    FILE *fh = fopen(h265_path, "rb");
    if (!fh) { perror(h265_path); return 1; }
    fseek(fh, 0, SEEK_END);
    long fsz = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    uint8_t *bs = malloc((size_t)fsz);
    if (!bs || fread(bs, 1, (size_t)fsz, fh) != (size_t)fsz) { fclose(fh); free(bs); return 1; }
    fclose(fh);

    OSStatus st = LsVTHEVC_Register();
    printf("[1] LsVTHEVC_Register -> st=%d\n", (int)st);
    if (st != noErr) { free(bs); return 2; }

    const uint8_t *vps_p = NULL, *sps_p = NULL, *pps_p = NULL;
    size_t vps_l = 0, sps_l = 0, pps_l = 0;
    size_t pos = 0;
    const uint8_t *nal = NULL;
    size_t nal_len = 0;
    HevcParams params;
    memset(&params, 0, sizeof params);
    while (hevc_next_annexb(bs, (size_t)fsz, &pos, &nal, &nal_len)) {
        int nt = (nal[0] >> 1) & 0x3f;
        if (nt == HEVC_NAL_VPS && !vps_p) { vps_p = nal; vps_l = nal_len; hevc_parse_vps(&params, nal, nal_len); }
        if (nt == HEVC_NAL_SPS && !sps_p) { sps_p = nal; sps_l = nal_len; hevc_parse_sps(&params, nal, nal_len); }
        if (nt == HEVC_NAL_PPS && !pps_p) { pps_p = nal; pps_l = nal_len; hevc_parse_pps(&params, nal, nal_len); }
    }
    if (!vps_p || !sps_p || !pps_p) { fprintf(stderr, "Missing VPS/SPS/PPS\n"); free(bs); return 3; }

    int bit_depth = 8;
    for (int i = 0; i < 16; i++) if (params.sps[i].valid) { bit_depth = params.sps[i].bit_depth_luma_minus8 + 8; break; }

    const uint8_t *ps_ptrs[3] = { vps_p, sps_p, pps_p };
    size_t ps_lens[3] = { vps_l, sps_l, pps_l };
    CMVideoFormatDescriptionRef fmt = NULL;
    st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(
        kCFAllocatorDefault, 3, ps_ptrs, ps_lens, 4, NULL, &fmt);
    printf("[2] CMVideoFormatDescriptionCreateFromHEVCParameterSets -> st=%d\n", (int)st);
    if (st != noErr || !fmt) { free(bs); return 4; }

    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(fmt);
    printf("    dimensions: %dx%d (%d-bit)\n", dims.width, dims.height, bit_depth);

    const void *spec_k[1] = { kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder };
    const void *spec_v[1] = { kCFBooleanTrue };
    CFDictionaryRef dec_spec = CFDictionaryCreate(
        kCFAllocatorDefault, spec_k, spec_v, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    TestCtx tc;
    memset(&tc, 0, sizeof tc);
    tc.width = dims.width;
    tc.height = dims.height;
    tc.bit_depth = bit_depth;
    if (ref_path) tc.oracle_fp = fopen(ref_path, "rb");

    VTDecompressionOutputCallbackRecord cb = { vt_output_cb, &tc };
    VTDecompressionSessionRef sess = NULL;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, dec_spec, NULL, &cb, &sess);
    CFRelease(dec_spec);
    printf("[3] VTDecompressionSessionCreate(RequireHW=YES) -> st=%d sess=%p\n", (int)st, (void *)sess);
    if (st != noErr || !sess) { if (tc.oracle_fp) fclose(tc.oracle_fp); CFRelease(fmt); free(bs); return 5; }

    HevcPocState poc_st;
    memset(&poc_st, 0, sizeof poc_st);
    HevcSlice prev_sh;
    bool have_prev = false;
    int gop_base = 0;

    uint8_t *au = NULL;
    size_t au_len = 0, au_cap = 0;
    int submitted = 0;

    double t0 = now_ms();
    pos = 0;
    while (hevc_next_annexb(bs, (size_t)fsz, &pos, &nal, &nal_len)) {
        int nt = (nal[0] >> 1) & 0x3f;
        if (nt == HEVC_NAL_VPS) { hevc_parse_vps(&params, nal, nal_len); continue; }
        if (nt == HEVC_NAL_SPS) { hevc_parse_sps(&params, nal, nal_len); continue; }
        if (nt == HEVC_NAL_PPS) { hevc_parse_pps(&params, nal, nal_len); continue; }
        if (!hevc_is_vcl(nt)) continue;

        HevcSlice cur_sh;
        if (hevc_parse_slice_header(&params, nal, nal_len, &cur_sh) != 0) continue;

        if (have_prev && cur_sh.first_slice_segment_in_pic_flag) {
            const HevcPps *pps = &params.pps[prev_sh.pps_id];
            const HevcSps *sps = pps->valid ? &params.sps[pps->sps_id] : NULL;
            int poc = (sps && sps->valid) ? hevc_poc(&poc_st, sps, &prev_sh) : 0;
            if (hevc_is_idr(prev_sh.nal_unit_type)) gop_base = submitted;
            int disp_idx = gop_base + poc;
            feed_au(sess, fmt, au, au_len, submitted++, disp_idx);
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
        const HevcPps *pps = &params.pps[prev_sh.pps_id];
        const HevcSps *sps = pps->valid ? &params.sps[pps->sps_id] : NULL;
        int poc = (sps && sps->valid) ? hevc_poc(&poc_st, sps, &prev_sh) : 0;
        if (hevc_is_idr(prev_sh.nal_unit_type)) gop_base = submitted;
        int disp_idx = gop_base + poc;
        feed_au(sess, fmt, au, au_len, submitted++, disp_idx);
    }

    VTDecompressionSessionWaitForAsynchronousFrames(sess);
    double dt = now_ms() - t0;

    printf("[4] Decoded %d/%d frames in %.2f ms (%.1f FPS), IOSurface=%d/%d\n",
           tc.frame_count, submitted, dt,
           dt > 0.0 ? (tc.frame_count * 1000.0 / dt) : 0.0,
           tc.iosurface_ok, tc.frame_count);

    int exit_code = (tc.frame_count == submitted && tc.frame_count > 0) ? 0 : 6;
    if (tc.oracle_fp) {
        printf("=== VT HEVC HW DECODE vs FFMPEG ORACLE ===\n");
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
