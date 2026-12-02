/*
 * ls-vpu/test_vt_av1.c — End-to-end macOS VideoToolbox AV1 (8/10-bit) HW decode test
 *
 * Reads an IVF AV1 stream, registers Lisuan 7G100 VC9000D AV1 decoder via LsVTAV1_Register(),
 * decodes every temporal unit through VTDecompressionSession(RequireHW=YES), and optionally
 * compares every pixel against an FFmpeg NV12 / P010LE software oracle.
 *
 * Usage:
 *   ./test_vt_av1 input.ivf [oracle.nv12_or_p010]
 */
#include "ls_vt_av1.h"
#include "parse/av1parse.h"
#include "elfhost.h"
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

static void av1_segv(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = ucv;
    uint64_t rip = uc->uc_mcontext->__ss.__rip;
    size_t off = 0;
    const char *mod = elfhost_find_addr((void *)rip, &off);
    fprintf(stderr, "CRASH sig=%d addr=%p rip=0x%llx (%s + 0x%zx)\n",
            sig, si->si_addr, (unsigned long long)rip, mod ? mod : "?", off);
    _exit(139);
}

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

static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void vt_output_cb(void *refcon, void *src_refcon, OSStatus status,
                         VTDecodeInfoFlags info_flags, CVImageBufferRef img_buf,
                         CMTime pts, CMTime dur) {
    (void)src_refcon; (void)info_flags; (void)pts; (void)dur;
    TestCtx *tc = (TestCtx *)refcon;
    if (status != noErr || !img_buf) {
        if (status != noErr)
            fprintf(stderr, "[VT-AV1-CB] frame=%d ERROR status=%d\n", tc->frame_count, (int)status);
        return;
    }

    CVPixelBufferRef pb = (CVPixelBufferRef)img_buf;
    size_t w = CVPixelBufferGetWidth(pb);
    size_t h = CVPixelBufferGetHeight(pb);
    OSType pf = CVPixelBufferGetPixelFormatType(pb);
    IOSurfaceRef ios = CVPixelBufferGetIOSurface(pb);
    if (ios) tc->iosurface_ok++;

    if (tc->frame_count == 0) {
        printf("[VT-AV1-CB] first frame: %zux%zu pixfmt=0x%08x iosurface=%s\n",
               w, h, (unsigned)pf, ios ? "YES" : "NO");
    }

    if (tc->oracle_fp) {
        size_t bpp = (tc->bit_depth > 8) ? 2 : 1;
        size_t y_sz = w * h * bpp;
        size_t uv_sz = w * (h / 2) * bpp;
        size_t f_sz = y_sz + uv_sz;
        uint8_t *ref = malloc(f_sz);
        if (ref && fread(ref, 1, f_sz, tc->oracle_fp) == f_sz) {
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const uint8_t *hw_y  = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t y_str         = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            const uint8_t *hw_uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t uv_str        = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

            int f_my = 0;
            if (bpp == 1) {
                for (size_t y = 0; y < h; y++)
                    for (size_t x = 0; x < w; x++) {
                        int d = abs((int)hw_y[y * y_str + x] - (int)ref[y * w + x]);
                        if (d > f_my) f_my = d;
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
                        if (d > f_my) f_my = d;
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
            if (f_my > 0 && getenv("LS_VPU_VERBOSE"))
                fprintf(stderr, "[DIFF] frame #%d y_max_diff=%d\n", tc->frame_count, f_my);
            tc->total_y_px += w * h;
            tc->total_uv_px += w * (h / 2);
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
        free(ref);
    }

    tc->frame_count++;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = av1_segv; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    if (argc < 2) { fprintf(stderr, "Usage: %s input.ivf [oracle.nv12_or_p010]\n", argv[0]); return 1; }
    const char *ivf_path = argv[1];
    const char *ref_path = (argc > 2) ? argv[2] : NULL;

    FILE *fh = fopen(ivf_path, "rb");
    if (!fh) { perror(ivf_path); return 1; }
    fseek(fh, 0, SEEK_END);
    long fsz = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    if (fsz < 44) { fclose(fh); return 1; }
    uint8_t *buf = malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, fh) != (size_t)fsz) { fclose(fh); free(buf); return 1; }
    fclose(fh);

    if (memcmp(buf, "DKIF", 4) != 0) { fprintf(stderr, "Not an IVF file\n"); free(buf); return 1; }
    int width  = rd_le16(buf + 12);
    int height = rd_le16(buf + 14);

    OSStatus st = LsVTAV1_Register();
    printf("[1] LsVTAV1_Register -> st=%d\n", (int)st);
    if (st != noErr) { free(buf); return 2; }

    /* Scan first IVF packet for OBU_SEQUENCE_HEADER to build av1C */
    size_t pos = 32;
    uint32_t first_sz = rd_le32(buf + pos);
    const uint8_t *first_tu = buf + pos + 12;
    Av1SeqHeader seq;
    memset(&seq, 0, sizeof seq);
    size_t opos = 0;
    uint8_t otype = 0;
    const uint8_t *opl = NULL;
    size_t opl_len = 0;
    while (av1_next_obu(first_tu, first_sz, &opos, &otype, &opl, &opl_len)) {
        if (otype == AV1_OBU_SEQUENCE_HEADER) { av1_parse_seq_header(&seq, opl, opl_len); break; }
    }
    int bit_depth = seq.valid ? seq.bit_depth : 8;

    uint8_t av1c_bytes[4] = {
        0x81,
        (uint8_t)((seq.seq_profile << 5) | 8u),
        (uint8_t)((bit_depth > 8 ? 0x40u : 0x00u) | (seq.subsampling_x << 3) | (seq.subsampling_y << 2)),
        0x00,
    };
    CFDataRef av1c_data = CFDataCreate(kCFAllocatorDefault, av1c_bytes, 4);
    const void *ak = CFSTR("av1C"), *av = av1c_data;
    CFDictionaryRef atoms = CFDictionaryCreate(
        kCFAllocatorDefault, &ak, &av, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *ek = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, *ev = atoms;
    CFDictionaryRef exts = CFDictionaryCreate(
        kCFAllocatorDefault, &ek, &ev, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    CMVideoFormatDescriptionRef fmt = NULL;
    st = CMVideoFormatDescriptionCreate(
        kCFAllocatorDefault, kCMVideoCodecType_AV1, width, height, exts, &fmt);
    CFRelease(exts); CFRelease(atoms); CFRelease(av1c_data);
    printf("[2] CMVideoFormatDescriptionCreate(av01 %dx%d %d-bit) -> st=%d\n", width, height, bit_depth, (int)st);
    if (st != noErr || !fmt) { free(buf); return 3; }

    const void *spec_k[1] = { kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder };
    const void *spec_v[1] = { kCFBooleanTrue };
    CFDictionaryRef dec_spec = CFDictionaryCreate(
        kCFAllocatorDefault, spec_k, spec_v, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    TestCtx tc;
    memset(&tc, 0, sizeof tc);
    tc.width = width;
    tc.height = height;
    tc.bit_depth = bit_depth;
    if (ref_path) tc.oracle_fp = fopen(ref_path, "rb");

    VTDecompressionOutputCallbackRecord cb = { vt_output_cb, &tc };
    VTDecompressionSessionRef sess = NULL;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, fmt, dec_spec, NULL, &cb, &sess);
    CFRelease(dec_spec);
    printf("[3] VTDecompressionSessionCreate(RequireHW=YES) -> st=%d sess=%p\n", (int)st, (void *)sess);
    if (st != noErr || !sess) { if (tc.oracle_fp) fclose(tc.oracle_fp); CFRelease(fmt); free(buf); return 4; }

    double t0 = now_ms();
    int submitted = 0;
    pos = 32;
    while (pos + 12 <= (size_t)fsz) {
        uint32_t f_sz = rd_le32(buf + pos);
        pos += 12;
        if (pos + f_sz > (size_t)fsz) break;

        CMBlockBufferRef bb = NULL;
        if (CMBlockBufferCreateWithMemoryBlock(
                kCFAllocatorDefault, NULL, f_sz, kCFAllocatorDefault,
                NULL, 0, f_sz, kCMBlockBufferAssureMemoryNowFlag, &bb) == noErr) {
            CMBlockBufferReplaceDataBytes(buf + pos, bb, 0, f_sz);
            CMSampleTimingInfo timing = {
                .duration = CMTimeMake(1, 30),
                .presentationTimeStamp = CMTimeMake(submitted, 30),
                .decodeTimeStamp = CMTimeMake(submitted, 30),
            };
            size_t sample_sz = f_sz;
            CMSampleBufferRef sbuf = NULL;
            if (CMSampleBufferCreateReady(kCFAllocatorDefault, bb, fmt, 1, 1, &timing, 1, &sample_sz, &sbuf) == noErr) {
                VTDecodeInfoFlags info = 0;
                VTDecompressionSessionDecodeFrame(sess, sbuf, 0, NULL, &info);
                CFRelease(sbuf);
            }
            CFRelease(bb);
        }
        submitted++;
        pos += f_sz;
    }

    VTDecompressionSessionWaitForAsynchronousFrames(sess);
    double dt = now_ms() - t0;

    printf("[4] Decoded %d/%d TUs in %.2f ms (%.1f FPS), IOSurface=%d/%d\n",
           tc.frame_count, submitted, dt,
           dt > 0.0 ? (tc.frame_count * 1000.0 / dt) : 0.0,
           tc.iosurface_ok, tc.frame_count);

    int exit_code = (tc.frame_count > 0 && tc.frame_count == submitted) ? 0 : 5;
    if (tc.oracle_fp) {
        printf("=== VT AV1 HW DECODE vs FFMPEG ORACLE ===\n");
        printf("  Y  plane: max_diff=%d, mean_diff=%.4f\n",
               tc.max_y_diff, tc.total_y_px ? (double)tc.sum_y_diff / (double)tc.total_y_px : -1.0);
        printf("  UV plane: max_diff=%d, mean_diff=%.4f\n",
               tc.max_uv_diff, tc.total_uv_px ? (double)tc.sum_uv_diff / (double)tc.total_uv_px : -1.0);
        if (tc.max_y_diff > 0 || tc.max_uv_diff > 0) exit_code = 6;
        fclose(tc.oracle_fp);
    }

    VTDecompressionSessionInvalidate(sess);
    CFRelease(sess);
    CFRelease(fmt);
    free(buf);
    printf("RESULT: %s\n", exit_code == 0 ? "PASS" : "FAIL");
    return exit_code;
}
