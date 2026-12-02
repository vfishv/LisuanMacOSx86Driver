/*
 * ls-vpu/test_enc_h264.c — Phase 1 standalone VC9000E H.264 hardware encode test
 *
 * 1. Probes VA-API encoder profiles/entrypoints via gf_drv_video.so.
 * 2. Generates N synthetic NV12 frames (moving color bar / gradient).
 * 3. Encodes via VC9000E (LsVaEnc), writes /tmp/ls_enc_test.h264, dumps NAL types.
 * 4. Decodes back via VC9000D (LsVaH264Dec) to verify end-to-end bitstream validity.
 */
#include "ls_va_enc.h"
#include "ls_va_h264.h"
#include "elfhost.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>

static void segv_handler(int sig, siginfo_t *si, void *ucv) {
    ucontext_t *uc = (ucontext_t *)ucv;
    uint64_t rip = uc->uc_mcontext->__ss.__rip;
    size_t off = 0;
    const char *mod = elfhost_find_addr((void *)rip, &off);
    fprintf(stderr, "CRASH sig=%d addr=%p rip=0x%llx (%s + 0x%zx)\n",
            sig, si->si_addr, (unsigned long long)rip, mod ? mod : "?", off);
    _exit(139);
}

static void gen_nv12_frame(uint8_t *y, uint8_t *uv, uint32_t w, uint32_t h, uint32_t fidx) {
    for (uint32_t r = 0; r < h; r++) {
        for (uint32_t c = 0; c < w; c++) {
            uint8_t v = (uint8_t)((c * 255u / w + fidx * 8u) & 0xffu);
            if (((r / 32u + c / 32u + fidx) & 1u) == 0) v = (uint8_t)(v / 2u + 64u);
            y[r * w + c] = v;
        }
    }
    for (uint32_t r = 0; r < h / 2u; r++) {
        for (uint32_t c = 0; c < w; c += 2u) {
            uv[r * w + c]     = (uint8_t)(64u + (c * 128u / w));
            uv[r * w + c + 1] = (uint8_t)(64u + (r * 128u / (h / 2u)));
        }
    }
}

static void dump_nals(const uint8_t *buf, size_t len, uint32_t fidx) {
    printf("  frame[%u] %zu bytes, NALs:", fidx, len);
    size_t i = 0;
    int count = 0;
    while (i + 4 < len) {
        size_t sc = 0;
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) sc = 3;
        else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) sc = 4;
        if (sc) {
            uint8_t nt = buf[i + sc] & 0x1fu;
            printf(" %u", nt);
            count++;
            i += sc + 1;
        } else {
            i++;
        }
    }
    if (count == 0) {
        printf(" (none! head=%02x %02x %02x %02x %02x %02x %02x %02x)",
               len > 0 ? buf[0] : 0, len > 1 ? buf[1] : 0, len > 2 ? buf[2] : 0, len > 3 ? buf[3] : 0,
               len > 4 ? buf[4] : 0, len > 5 ? buf[5] : 0, len > 6 ? buf[6] : 0, len > 7 ? buf[7] : 0);
    }
    printf("\n");
}

int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = segv_handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);

    uint32_t w = (argc > 1) ? (uint32_t)atoi(argv[1]) : 640;
    uint32_t h = (argc > 2) ? (uint32_t)atoi(argv[2]) : 360;
    uint32_t nframes = (argc > 3) ? (uint32_t)atoi(argv[3]) : 10;

    printf("=== VC9000E Phase 1: VA-API Encoder Probe ===\n");
    bool ok = ls_va_enc_probe(true);
    printf("ls_va_enc_probe -> %s\n", ok ? "AVAILABLE" : "NOT AVAILABLE");
    if (!ok) return 1;

    LsVaEncConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.codec = LSVA_ENC_H264;
    cfg.width = w;
    cfg.height = h;
    cfg.fps_num = 30;
    cfg.fps_den = 1;
    cfg.bitrate = 2000000;
    cfg.gop_size = 30;
    cfg.init_qp = 26;
    cfg.verbose = true;

    LsVaEnc enc;
    if (ls_va_enc_open(&enc, &cfg) != 0) {
        fprintf(stderr, "ls_va_enc_open FAILED\n");
        return 2;
    }

    uint8_t *y  = (uint8_t *)malloc((size_t)w * h);
    uint8_t *uv = (uint8_t *)malloc((size_t)w * (h / 2u));
    FILE *fp = fopen("/tmp/ls_enc_test.h264", "wb");

    size_t total_bytes = 0;
    double total_ms = 0.0;
    for (uint32_t f = 0; f < nframes; f++) {
        gen_nv12_frame(y, uv, w, h, f);
        uint8_t *out = NULL;
        size_t out_sz = 0;
        bool is_key = false;
        if (ls_va_enc_encode_nv12(&enc, y, w, uv, w, f == 0, &out, &out_sz, &is_key) != 0) {
            fprintf(stderr, "encode frame %u FAILED\n", f);
            ls_va_enc_close(&enc);
            return 3;
        }
        dump_nals(out, out_sz, f);
        if (fp && out_sz > 0) fwrite(out, 1, out_sz, fp);
        total_bytes += out_sz;
        total_ms += enc.last_hw_ms;
        free(out);
    }
    if (fp) fclose(fp);
    ls_va_enc_close(&enc);

    printf("=== Encode DONE: %u frames (%ux%u), total=%zu bytes, avg=%.2f ms/frame (%.1f FPS) ===\n",
           nframes, w, h, total_bytes, total_ms / nframes, (nframes * 1000.0) / total_ms);

    /* Loopback decode verification using VC9000D */
    FILE *rfp = fopen("/tmp/ls_enc_test.h264", "rb");
    if (rfp) {
        fseek(rfp, 0, SEEK_END);
        long fsz = ftell(rfp);
        fseek(rfp, 0, SEEK_SET);
        uint8_t *bs = (uint8_t *)malloc((size_t)fsz);
        if (bs && fread(bs, 1, (size_t)fsz, rfp) == (size_t)fsz) {
            LsVaH264Dec dec;
            if (ls_va_h264_open(&dec, w, h, 77) == 0) {
                int decoded = 0;
                size_t pos = 0;
                while (pos + 4 < (size_t)fsz) {
                    size_t sc = 0;
                    if (bs[pos] == 0 && bs[pos + 1] == 0 && bs[pos + 2] == 1) sc = 3;
                    else if (bs[pos] == 0 && bs[pos + 1] == 0 && bs[pos + 2] == 0 && bs[pos + 3] == 1) sc = 4;
                    if (!sc) { pos++; continue; }
                    size_t start = pos + sc;
                    size_t end = start;
                    while (end + 3 < (size_t)fsz) {
                        if (bs[end] == 0 && bs[end + 1] == 0 &&
                            (bs[end + 2] == 1 || (bs[end + 2] == 0 && bs[end + 3] == 1)))
                            break;
                        end++;
                    }
                    if (end + 3 >= (size_t)fsz) end = (size_t)fsz;
                    int r = ls_va_h264_nal(&dec, bs + start, end - start);
                    if (r == 1) decoded++;
                    pos = end;
                }
                if (ls_va_h264_flush(&dec) == 1) decoded++;
                printf("=== VC9000D Loopback Decode: %d/%u frames decoded ===\n", decoded, nframes);
                ls_va_h264_close(&dec);
            }
        }
        free(bs);
        fclose(rfp);
    }

    free(y);
    free(uv);
    return 0;
}
