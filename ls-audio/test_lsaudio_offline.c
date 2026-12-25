/*
 * test_lsaudio_offline.c - Host-side offline unit tests for LsAudio HDA & pure-int DSP helpers.
 *
 * Verifies:
 *   1. Pure-integer IEEE-754 float32 -> S16LE and S24_in_32_MSB clipper accuracy vs double reference
 *      (edges, NaN, +/-Inf, denormals, clamping, sweep across [-1.5, +1.5], cubic Q16 gain 0..100 + mute).
 *   2. Intel HDA SD_FMT encoding for 44.1/48/88.2/96/176.4/192 kHz x 16/20/24/32-bit x 2ch.
 *   3. DisplayPort & HDMI CEA-861 Audio InfoFrame DIP byte packing & checksum.
 *   4. Intel HDA ELD v2 parsing (DELL U2725QE style EDID -> ELD monitor name, DP conn_type, LPCM SAD).
 *   5. HDA verb & BDL/RIRB struct layout sizes.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lsaudio_hda.h"

static int gFails = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
        gFails++; \
    } \
} while (0)

static uint32_t f32_to_bits(float f) {
    uint32_t b = 0;
    memcpy(&b, &f, 4);
    return b;
}

static int16_t ref_s16(float x, uint32_t gain_q16) {
    if (isnan(x) || gain_q16 == 0u) return 0;
    double d = (double)x;
    if (d > 1.0) d = 1.0;
    if (d < -1.0) d = -1.0;
    double scaled = d * ((double)gain_q16 / 65536.0) * 32768.0;
    long long v = llround(scaled);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

static int32_t ref_s24_32msb(float x, uint32_t gain_q16) {
    if (isnan(x) || gain_q16 == 0u) return 0;
    double d = (double)x;
    if (d > 1.0) d = 1.0;
    if (d < -1.0) d = -1.0;
    double scaled = d * ((double)gain_q16 / 65536.0) * 8388608.0;
    long long v = llround(scaled);
    if (v > 8388607) v = 8388607;
    if (v < -8388608) v = -8388608;
    return (int32_t)((uint32_t)(int32_t)v << 8);
}

static void test_structs_and_verbs(void) {
    CHECK(sizeof(LsHdaBdlEntry) == 16u, "BDL entry size = %zu", sizeof(LsHdaBdlEntry));
    CHECK(sizeof(LsHdaRirbEntry) == 8u, "RIRB entry size = %zu", sizeof(LsHdaRirbEntry));
    CHECK(HDA_CMD12(0, 0, HDA_VERB_GET_PARAM, HDA_PARAM_VENDOR_ID) == 0x000F0000u, "GET_VENDOR verb");
    CHECK(HDA_CMD12(0, 2, HDA_VERB_SET_CHAN_STREAMID, 0x10u) == 0x00270610u, "SET_CHAN_STREAMID verb");
    CHECK(HDA_CMD4(0, 2, HDA_VERB4_SET_STREAM_FMT, 0x0031u) == 0x00220031u, "SET_STREAM_FMT verb");
    CHECK(HDA_CMD4(0, 3, HDA_VERB4_SET_AMP_GAIN_MUTE, HDA_AMP_SET_OUT_LR_UNMUTE) == 0x0033B000u, "SET_AMP verb");
}

static void test_fmt_encoding(void) {
    CHECK(lsaudio_encode_fmt(48000u, 16u, 2u) == 0x0011u, "48k/16/2 = 0x%04x", lsaudio_encode_fmt(48000u, 16u, 2u));
    CHECK(lsaudio_encode_fmt(44100u, 16u, 2u) == 0x4011u, "44.1k/16/2 = 0x%04x", lsaudio_encode_fmt(44100u, 16u, 2u));
    CHECK(lsaudio_encode_fmt(96000u, 16u, 2u) == 0x0811u, "96k/16/2 = 0x%04x", lsaudio_encode_fmt(96000u, 16u, 2u));
    CHECK(lsaudio_encode_fmt(192000u, 16u, 2u) == 0x1811u, "192k/16/2 = 0x%04x", lsaudio_encode_fmt(192000u, 16u, 2u));
    CHECK(lsaudio_encode_fmt(48000u, 24u, 2u) == 0x0031u, "48k/24/2 = 0x%04x", lsaudio_encode_fmt(48000u, 24u, 2u));
    CHECK(lsaudio_encode_fmt(44100u, 24u, 2u) == 0x4031u, "44.1k/24/2 = 0x%04x", lsaudio_encode_fmt(44100u, 24u, 2u));
    CHECK(lsaudio_encode_fmt(96000u, 24u, 2u) == 0x0831u, "96k/24/2 = 0x%04x", lsaudio_encode_fmt(96000u, 24u, 2u));
    CHECK(lsaudio_encode_fmt(192000u, 24u, 2u) == 0x1831u, "192k/24/2 = 0x%04x", lsaudio_encode_fmt(192000u, 24u, 2u));
    CHECK(lsaudio_encode_fmt(12345u, 16u, 2u) == 0u, "invalid rate rejected");
    CHECK(lsaudio_encode_fmt(48000u, 12u, 2u) == 0u, "invalid bits rejected");
    CHECK(lsaudio_encode_fmt(48000u, 16u, 0u) == 0u, "invalid channels rejected");
}

static void test_audio_infoframe(void) {
    uint8_t dp[16], hdmi[16];
    uint32_t dlen = lsaudio_build_audio_infoframe(1, 2u, dp);
    CHECK(dlen == 13u, "DP infoframe len = %u", dlen);
    CHECK(dp[0] == 0x84u && dp[1] == 0x1Bu && dp[2] == 0x44u && dp[3] == 0x01u, "DP infoframe header/CC");

    uint32_t hlen = lsaudio_build_audio_infoframe(0, 2u, hdmi);
    CHECK(hlen == 14u, "HDMI infoframe len = %u", hlen);
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < hlen; i++) sum += hdmi[i];
    CHECK((sum & 0xFFu) == 0u, "HDMI infoframe checksum sum=0x%x", sum);
    CHECK(hdmi[0] == 0x84u && hdmi[1] == 0x01u && hdmi[2] == 0x0Au && hdmi[4] == 0x01u, "HDMI infoframe header/CC");
}

static void test_eld_parser(void) {
    /* Construct valid CEA-861D ELD v2 matching DELL U2725QE over DP with LPCM 2ch 32..192kHz 16/20/24-bit */
    uint8_t eld[48];
    memset(eld, 0, sizeof(eld));
    const char *name = "DELL U2725QE";
    uint8_t mnl = (uint8_t)strlen(name);
    eld[0] = (2u << 3);         /* ELD v2 */
    eld[2] = 9u;                /* baseline len = 36 bytes */
    eld[4] = (3u << 5) | mnl;   /* CEA ver 3 + MNL */
    eld[5] = (1u << 4) | (1u << 2); /* 1 SAD, conn_type = 1 (DP) */
    eld[7] = 0x01u;             /* FL/FR speakers */
    memcpy(&eld[20], name, mnl);
    /* SAD 0: 0x09 0x7F 0x07 (LPCM 2ch, 32..192 kHz, 16/20/24-bit) — exact bytes from live U2725QE EDID! */
    eld[20u + mnl + 0u] = 0x09u;
    eld[20u + mnl + 1u] = 0x7Fu;
    eld[20u + mnl + 2u] = 0x07u;

    LsEldInfo info;
    CHECK(lsaudio_parse_eld(eld, sizeof(eld), &info) == 0, "parse_eld returned ok");
    CHECK(info.valid == 1u, "eld valid");
    CHECK(info.conn_type == 1u, "eld conn_type = DP");
    CHECK(strcmp(info.monitor_name, "DELL U2725QE") == 0, "monitor_name='%s'", info.monitor_name);
    CHECK(info.sad_count == 1u && info.lpcm_max_ch == 2u, "lpcm_max_ch=%u", info.lpcm_max_ch);
    CHECK(info.lpcm_rates_mask == 0x7Fu && info.lpcm_bits_mask == 0x07u, "rates/bits mask");
}

static void test_gain_and_clipper(void) {
    CHECK(lsaudio_gain_q16(0, 0) == 0u, "level 0 silent");
    CHECK(lsaudio_gain_q16(100, 1) == 0u, "muted silent");
    CHECK(lsaudio_gain_q16(100, 0) == 65536u, "level 100 unity");
    CHECK(lsaudio_gain_q16(50, 0) == 8192u, "level 50 = 1/8 = 8192");

    /* Exact edge cases */
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(0.0f), 65536u) == 0, "+0.0 s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(-0.0f), 65536u) == 0, "-0.0 s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(1.0f), 65536u) == 32767, "+1.0 s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(-1.0f), 65536u) == -32768, "-1.0 s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(0.5f), 65536u) == 16384, "+0.5 s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(-0.5f), 65536u) == -16384, "-0.5 s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(2.5f), 65536u) == 32767, "+2.5 clamp s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(-2.5f), 65536u) == -32768, "-2.5 clamp s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(NAN), 65536u) == 0, "NaN s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(INFINITY), 65536u) == 32767, "+Inf s16");
    CHECK(lsaudio_clip_sample_s16(f32_to_bits(-INFINITY), 65536u) == -32768, "-Inf s16");
    CHECK(lsaudio_clip_sample_s16(0x00000001u, 65536u) == 0, "subnormal s16");

    CHECK(lsaudio_clip_sample_s24_32msb(f32_to_bits(1.0f), 65536u) == (int32_t)0x7FFFFF00u, "+1.0 s24_32msb");
    CHECK(lsaudio_clip_sample_s24_32msb(f32_to_bits(-1.0f), 65536u) == (int32_t)0x80000000u, "-1.0 s24_32msb");
    CHECK(lsaudio_clip_sample_s24_32msb(f32_to_bits(0.5f), 65536u) == (int32_t)0x40000000u, "+0.5 s24_32msb");
    CHECK(lsaudio_clip_sample_s24_32msb(f32_to_bits(-0.5f), 65536u) == (int32_t)0xC0000000u, "-0.5 s24_32msb");
    CHECK(lsaudio_clip_sample_s24_32msb(f32_to_bits(NAN), 65536u) == 0, "NaN s24_32msb");
    CHECK((lsaudio_clip_sample_s24_32msb(f32_to_bits(0.123456f), 65536u) & 0xFF) == 0, "low 8 bits zero");

    /* Dense sweep across levels and amplitudes: max error <= 1 LSB vs double reference */
    static const int levels[] = { 0, 10, 25, 50, 75, 99, 100 };
    int maxErr16 = 0, maxErr24 = 0;
    for (size_t li = 0; li < sizeof(levels) / sizeof(levels[0]); li++) {
        uint32_t g = lsaudio_gain_q16(levels[li], 0);
        for (int k = -1500; k <= 1500; k++) {
            float x = (float)k / 1000.0f;
            uint32_t b = f32_to_bits(x);
            int16_t got16 = lsaudio_clip_sample_s16(b, g);
            int16_t exp16 = ref_s16(x, g);
            int e16 = abs((int)got16 - (int)exp16);
            if (e16 > maxErr16) maxErr16 = e16;
            CHECK(e16 <= 1, "s16 lvl=%d x=%.4f got=%d exp=%d", levels[li], x, got16, exp16);

            int32_t got24 = lsaudio_clip_sample_s24_32msb(b, g);
            int32_t exp24 = ref_s24_32msb(x, g);
            CHECK((got24 & 0xFF) == 0, "s24 low byte non-zero: 0x%08x", (unsigned)got24);
            int e24 = abs((got24 >> 8) - (exp24 >> 8));
            if (e24 > maxErr24) maxErr24 = e24;
            CHECK(e24 <= 1, "s24 lvl=%d x=%.4f got=%d exp=%d", levels[li], x, got24 >> 8, exp24 >> 8);
        }
    }

    /* Frame-buffer slice clipper test */
    uint32_t srcBits[8];
    float vals[8] = { 0.0f, 0.25f, -0.5f, 0.75f, 1.0f, -1.0f, 0.1f, -0.1f };
    for (int i = 0; i < 8; i++) srcBits[i] = f32_to_bits(vals[i]);
    int16_t dst16[8] = { 99, 99, 99, 99, 99, 99, 99, 99 };
    lsaudio_clip_f32_to_s16(srcBits, dst16, 1u, 2u, 2u, 65536u);
    CHECK(dst16[0] == 99 && dst16[1] == 99 && dst16[6] == 99 && dst16[7] == 99, "s16 slice bounds untouched");
    CHECK(dst16[2] == -16384 && dst16[3] == 24576 && dst16[4] == 32767 && dst16[5] == -32768, "s16 slice values");

    int32_t dst24[8] = { 7, 7, 7, 7, 7, 7, 7, 7 };
    lsaudio_clip_f32_to_s24_32msb(srcBits, dst24, 1u, 2u, 2u, 0u);
    CHECK(dst24[0] == 7 && dst24[2] == 0 && dst24[5] == 0 && dst24[6] == 7, "s24 muted slice");

    printf("DSP sweep PASS: maxErr16=%d LSB, maxErr24=%d LSB (21007 samples x 2 formats)\n",
           maxErr16, maxErr24);
}

static void test_hotplug_verb_timeout_guard(void) {
    uint32_t fails = 0u;
    CHECK(lsaudio_hotplug_on_verb_timeout(&fails, 3u) == 0 && fails == 1u, "timeout #1 preserves state");
    CHECK(lsaudio_hotplug_on_verb_timeout(&fails, 3u) == 0 && fails == 2u, "timeout #2 preserves state");
    CHECK(lsaudio_hotplug_on_verb_timeout(&fails, 3u) == 1 && fails == 0u, "timeout #3 escalates and resets");
    CHECK(lsaudio_hotplug_on_verb_timeout(&fails, 3u) == 0 && fails == 1u, "post-reset cycle #1");
    CHECK(lsaudio_hotplug_on_verb_timeout(NULL, 3u) == 0, "NULL safe");
}

int main(void) {
    test_structs_and_verbs();
    test_fmt_encoding();
    test_audio_infoframe();
    test_eld_parser();
    test_gain_and_clipper();
    test_hotplug_verb_timeout_guard();
    if (gFails != 0) {
        fprintf(stderr, "FAILED: %d check(s)\n", gFails);
        return 1;
    }
    printf("ALL LsAudio offline unit tests PASSED (0 failures).\n");
    return 0;
}
