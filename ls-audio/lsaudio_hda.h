/*
 * lsaudio_hda.h - Pure C Intel HDA Rev 1.0a & DSP helpers for Lisuan 7G100 (4c54:5010).
 *
 * Zero kernel headers and zero floating-point instructions so:
 *   1. Kernel kext compiles cleanly under -mno-sse -mno-sse2 -mkernel (zero XMM/x87 usage).
 *   2. Host-side unit tests (test_lsaudio_offline.c) verify every encoder/parser/clipper bit-for-bit.
 *
 * Grounded in:
 *   - Intel High Definition Audio Specification Rev 1.0a (§3.3, §3.6, §3.7.1, §7.3.3)
 *   - Lisuan Linux KMD display/hdaudio/disp_codec.h:114-142, disp_codec.c:242-292,457-508
 *   - Lisuan Linux KMD display/connector/disp_edid.c:4165-4259 (ELD v2 layout)
 *   - Linux ALSA sound/pci/hda/patch_hdmi.c (DP/HDMI Audio InfoFrame DIP + ASP slot map)
 *   - NullMoth Systems NMHDA nmhda_gain.h (cubic Q16 volume gain curve)
 *
 * SPDX-License-Identifier: Dual MIT/GPLv2
 */
#ifndef LSAUDIO_HDA_H
#define LSAUDIO_HDA_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Lisuan 7G100 HDA PCI & Codec IDs ---- */
#define LSAUDIO_PCI_VENDOR_ID       0x4c54u
#define LSAUDIO_PCI_DEVICE_ID       0x5010u
#define LSAUDIO_CODEC_VENDOR_ID     0x4c545020u

/* ---- Intel HDA Controller MMIO Register Offsets (HDA Spec §3.3) ---- */
#define HDA_REG_GCAP                0x00u /* 16-bit */
#define HDA_REG_VMIN                0x02u /* 8-bit */
#define HDA_REG_VMAJ                0x03u /* 8-bit */
#define HDA_REG_OUTPAY              0x04u /* 16-bit */
#define HDA_REG_INPAY               0x06u /* 16-bit */
#define HDA_REG_GCTL                0x08u /* 32-bit */
#define HDA_REG_WAKEEN              0x0Cu /* 16-bit */
#define HDA_REG_STATESTS            0x0Eu /* 16-bit W1C */
#define HDA_REG_GSTS                0x10u /* 16-bit */
#define HDA_REG_INTCTL              0x20u /* 32-bit */
#define HDA_REG_INTSTS              0x24u /* 32-bit */
#define HDA_REG_WALCLK              0x30u /* 32-bit */
#define HDA_REG_SSYNC               0x38u /* 32-bit */

#define HDA_REG_CORBLBASE           0x40u /* 32-bit */
#define HDA_REG_CORBUBASE           0x44u /* 32-bit */
#define HDA_REG_CORBWP              0x48u /* 16-bit */
#define HDA_REG_CORBRP              0x4Au /* 16-bit */
#define HDA_REG_CORBCTL             0x4Cu /* 8-bit */
#define HDA_REG_CORBSTS             0x4Du /* 8-bit */
#define HDA_REG_CORBSIZE            0x4Eu /* 8-bit */

#define HDA_REG_RIRBLBASE           0x50u /* 32-bit */
#define HDA_REG_RIRBUBASE           0x54u /* 32-bit */
#define HDA_REG_RIRBWP              0x58u /* 16-bit */
#define HDA_REG_RINTCNT             0x5Au /* 16-bit */
#define HDA_REG_RIRBCTL             0x5Cu /* 8-bit */
#define HDA_REG_RIRBSTS             0x5Du /* 8-bit */
#define HDA_REG_RIRBSIZE            0x5Eu /* 8-bit */

#define HDA_REG_ICW                 0x60u /* 32-bit Immediate Command Write */
#define HDA_REG_IRR                 0x64u /* 32-bit Immediate Response Read */
#define HDA_REG_ICS                 0x68u /* 16-bit Immediate Command Status */
#define HDA_REG_DPLBASE             0x70u /* 32-bit */
#define HDA_REG_DPUBASE             0x74u /* 32-bit */

/* Controller bit definitions */
#define HDA_GCTL_CRST               (1u << 0)
#define HDA_GCTL_FCNTRL             (1u << 1)
#define HDA_GCTL_UNSOL              (1u << 8)

#define HDA_INTCTL_GIE              (1u << 31)
#define HDA_INTCTL_CIE              (1u << 30)
#define HDA_INTSTS_GIS              (1u << 31)
#define HDA_INTSTS_CIS              (1u << 30)

#define HDA_CORBCTL_CMEIE           (1u << 0)
#define HDA_CORBCTL_RUN             (1u << 1)
#define HDA_CORBRP_RST              (1u << 15)

#define HDA_RIRBCTL_INTCTL          (1u << 0)
#define HDA_RIRBCTL_DMAEN           (1u << 1)
#define HDA_RIRBCTL_OIC             (1u << 2)
#define HDA_RIRBSTS_INTFL           (1u << 0)
#define HDA_RIRBSTS_OIS             (1u << 2)
#define HDA_RIRBWP_RST              (1u << 15)
#define HDA_RIRB_EX_UNSOL           (1u << 4)

#define HDA_ICS_ICB                 (1u << 0)
#define HDA_ICS_IRV                 (1u << 1)

/* Stream Descriptor Registers: base = 0x80 + sd_idx * 0x20 */
#define HDA_SD_BASE(sd_idx)         (0x80u + (uint32_t)(sd_idx) * 0x20u)
#define HDA_SD_CTL                  0x00u /* 24-bit (low 24 bits of 32-bit dword) */
#define HDA_SD_STS                  0x03u /* 8-bit W1C */
#define HDA_SD_LPIB                 0x04u /* 32-bit */
#define HDA_SD_CBL                  0x08u /* 32-bit */
#define HDA_SD_LVI                  0x0Cu /* 16-bit */
#define HDA_SD_FIFOS                0x10u /* 16-bit */
#define HDA_SD_FMT                  0x12u /* 16-bit */
#define HDA_SD_BDPL                 0x18u /* 32-bit */
#define HDA_SD_BDPU                 0x1Cu /* 32-bit */

#define HDA_SD_CTL_SRST             (1u << 0)
#define HDA_SD_CTL_RUN              (1u << 1)
#define HDA_SD_CTL_IOCE             (1u << 2)
#define HDA_SD_CTL_FEIE             (1u << 3)
#define HDA_SD_CTL_DEIE             (1u << 4)
#define HDA_SD_CTL_STRM_SHIFT       20u

#define HDA_SD_STS_BCIS             (1u << 2)
#define HDA_SD_STS_FIFOE            (1u << 3)
#define HDA_SD_STS_DESE             (1u << 4)
#define HDA_SD_STS_FIFORDY          (1u << 5)
#define HDA_SD_STS_W1C_MASK         (HDA_SD_STS_BCIS | HDA_SD_STS_FIFOE | HDA_SD_STS_DESE)

/* ---- Intel HDA Verb Construction (HDA Spec §7.3.3) ---- */
#define HDA_CMD12(cad, nid, verb12, param8) \
    ((((uint32_t)(cad) & 0xFu) << 28) | (((uint32_t)(nid) & 0x7Fu) << 20) | \
     (((uint32_t)(verb12) & 0xFFFu) << 8) | ((uint32_t)(param8) & 0xFFu))

#define HDA_CMD4(cad, nid, verb4, param16) \
    ((((uint32_t)(cad) & 0xFu) << 28) | (((uint32_t)(nid) & 0x7Fu) << 20) | \
     (((uint32_t)(verb4) & 0xFu) << 16) | ((uint32_t)(param16) & 0xFFFFu))

/* 12-bit verbs */
#define HDA_VERB_GET_PARAM          0xF00u
#define HDA_VERB_GET_CONNECT_SEL    0xF01u
#define HDA_VERB_SET_CONNECT_SEL    0x701u
#define HDA_VERB_GET_CONNECT_LIST   0xF02u
#define HDA_VERB_SET_POWER_STATE    0x705u
#define HDA_VERB_GET_POWER_STATE    0xF05u
#define HDA_VERB_SET_CHAN_STREAMID  0x706u
#define HDA_VERB_SET_PIN_CTL        0x707u
#define HDA_VERB_SET_UNSOL_ENABLE   0x708u
#define HDA_VERB_GET_PIN_SENSE      0xF09u
#define HDA_VERB_SET_DIGI_CONV_1    0x70Du
#define HDA_VERB_SET_DIGI_CONV_2    0x70Eu
#define HDA_VERB_GET_CONFIG_DEF     0xF1Cu
#define HDA_VERB_SET_CVT_CHAN_CNT   0x72Du
#define HDA_VERB_GET_DIP_SIZE       0xF2Eu
#define HDA_VERB_GET_ELDD           0xF2Fu
#define HDA_VERB_SET_DIP_INDEX      0x730u
#define HDA_VERB_SET_DIP_DATA       0x731u
#define HDA_VERB_SET_DIP_XMIT       0x732u
#define HDA_VERB_SET_ASP_CHAN_MAP   0x734u

/* 4-bit verbs */
#define HDA_VERB4_SET_STREAM_FMT    0x2u
#define HDA_VERB4_SET_AMP_GAIN_MUTE 0x3u
#define HDA_VERB4_GET_STREAM_FMT    0xAu

/* Parameter IDs for HDA_VERB_GET_PARAM */
#define HDA_PARAM_VENDOR_ID         0x00u
#define HDA_PARAM_REV_ID            0x02u
#define HDA_PARAM_SUB_NODE_CNT      0x04u
#define HDA_PARAM_FN_GROUP_TYPE     0x05u
#define HDA_PARAM_WIDGET_CAP        0x09u
#define HDA_PARAM_PCM_SIZE_RATE     0x0Au
#define HDA_PARAM_PIN_CAP           0x0Cu
#define HDA_PARAM_CONN_LIST_LEN     0x0Eu
#define HDA_PARAM_AMP_OUT_CAP       0x12u

/* Widget / Pin Capability fields */
#define HDA_WTYPE_AUDIO_OUT         0x0u
#define HDA_WTYPE_PIN               0x4u
#define HDA_WCAP_OUT_AMP            (1u << 2)
#define HDA_WCAP_CONN_LIST          (1u << 8)
#define HDA_WCAP_DIGITAL            (1u << 9)
#define HDA_WCAP_POWER              (1u << 10)
#define HDA_PINCAP_OUT              (1u << 4)
#define HDA_PINCAP_HDMI             (1u << 7)
#define HDA_PINCAP_DP               (1u << 24)
#define HDA_PINCTL_OUT_EN           0x40u
#define HDA_DIG1_ENABLE             0x01u
#define HDA_DIP_XMIT_DISABLE        0x00u
#define HDA_DIP_XMIT_BEST           0xC0u
#define HDA_AMP_SET_OUT_LR_UNMUTE   0xB000u /* Output + Left + Right, mute=0, gain=0 */

/* Buffer Descriptor List (BDL) Entry (16 bytes, HDA Spec §3.6.3) */
typedef struct LsHdaBdlEntry {
    uint64_t addr;
    uint32_t len;
    uint32_t ioc; /* bit 0: Interrupt on Completion */
} LsHdaBdlEntry;

/* RIRB Entry (8 bytes, HDA Spec §3.6.2) */
typedef struct LsHdaRirbEntry {
    uint32_t resp;
    uint32_t resp_ex;
} LsHdaRirbEntry;

/*
 * Encode Intel HDA 16-bit Stream Format word (HDA Spec §3.7.1, Lisuan disp_codec.h:133-142).
 * Returns 0 on unsupported parameters.
 */
static inline uint16_t lsaudio_encode_fmt(uint32_t rate_hz, uint32_t bits, uint32_t channels) {
    if (channels < 1u || channels > 8u) return 0u;
    uint16_t fmt = (uint16_t)((channels - 1u) & 0x0Fu);

    switch (bits) {
    case 16u: fmt |= (1u << 4); break;
    case 20u: fmt |= (2u << 4); break;
    case 24u: fmt |= (3u << 4); break;
    case 32u: fmt |= (4u << 4); break;
    default:  return 0u;
    }

    switch (rate_hz) {
    case 48000u:  break;                               /* base=0 (48k), mult=0 (x1), div=0 (/1) */
    case 44100u:  fmt |= (1u << 14); break;            /* base=1 (44.1k) */
    case 88200u:  fmt |= (1u << 14) | (1u << 11); break;
    case 96000u:  fmt |= (1u << 11); break;            /* base=0, mult=1 (x2) */
    case 176400u: fmt |= (1u << 14) | (3u << 11); break;
    case 192000u: fmt |= (3u << 11); break;            /* base=0, mult=3 (x4) */
    default:      return 0u;
    }
    return fmt;
}

/*
 * Build CEA-861 Audio InfoFrame DIP payload for Intel HDA HDMI/DP pin widget
 * (HDA Spec §7.3.3.39, Linux ALSA sound/pci/hda/patch_hdmi.c).
 *   is_dp != 0 : 13-byte DisplayPort Audio InfoFrame DIP (0x84, 0x1B, 0x44, DB1..DB10)
 *   is_dp == 0 : 14-byte HDMI Audio InfoFrame DIP (0x84, 0x01, 0x0A, checksum, DB1..DB10)
 * Returns byte length written to out[16].
 */
static inline uint32_t lsaudio_build_audio_infoframe(int is_dp, uint32_t channels, uint8_t out[16]) {
    memset(out, 0, 16u);
    uint8_t cc = (channels >= 1u && channels <= 8u) ? (uint8_t)(channels - 1u) : 1u;
    if (is_dp) {
        out[0] = 0x84u; /* Audio InfoFrame Type */
        out[1] = 0x1Bu; /* Data byte count - 1 (28 - 1 = 27) */
        out[2] = 0x44u; /* DP v1.1 << 2 (matches ALSA patch_hdmi.c dp_audio_infoframe) */
        out[3] = cc;    /* DB1: CT=0 (refer to stream header), CC=channels-1 */
        out[6] = 0x00u; /* DB4: CA=0x00 (FR/FL stereo) */
        return 13u;
    } else {
        out[0] = 0x84u; /* Type */
        out[1] = 0x01u; /* Version */
        out[2] = 0x0Au; /* Length = 10 */
        out[4] = cc;    /* DB1: CT=0, CC=channels-1 */
        out[7] = 0x00u; /* DB4: CA=0x00 (FR/FL stereo) */
        uint32_t sum = 0u;
        for (uint32_t i = 0u; i < 14u; i++) {
            if (i != 3u) sum += out[i];
        }
        out[3] = (uint8_t)(0u - (sum & 0xFFu));
        return 14u;
    }
}

/* ---- Parsed ELD Summary (HDA Spec §7.3.3.36, disp_edid.c:4165-4259) ---- */
typedef struct LsEldInfo {
    uint8_t  valid;
    uint8_t  conn_type;        /* 0 = HDMI, 1 = DisplayPort */
    uint8_t  sad_count;
    uint8_t  lpcm_max_ch;      /* max LPCM channels (0 if no LPCM SAD) */
    uint8_t  lpcm_rates_mask;  /* CEA-861 SAD byte 1 bitmask (bit1=44.1k, 2=48k, 4=96k, 6=192k) */
    uint8_t  lpcm_bits_mask;   /* CEA-861 SAD byte 2 bitmask (bit0=16, 1=20, 2=24) */
    char     monitor_name[20]; /* NUL-terminated trimmed ASCII monitor name */
} LsEldInfo;

static inline int lsaudio_parse_eld(const uint8_t *eld, size_t len, LsEldInfo *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!eld || len < 20u) return -1;

    uint8_t ver = (uint8_t)((eld[0] >> 3) & 0x1Fu);
    if (ver != 2u) return -1; /* CEA-861D ELD v2 */

    uint32_t base_len = (uint32_t)eld[2] * 4u;
    if (base_len < 16u) return -1;

    uint32_t mnl = (uint32_t)(eld[4] & 0x1Fu);
    if (mnl > 16u) mnl = 16u;
    if (20u + mnl > len) mnl = (len > 20u) ? (uint32_t)(len - 20u) : 0u;

    out->valid     = 1u;
    out->sad_count = (uint8_t)((eld[5] >> 4) & 0x0Fu);
    out->conn_type = (uint8_t)((eld[5] >> 2) & 0x03u);

    uint32_t n = 0u;
    for (uint32_t i = 0u; i < mnl && n < sizeof(out->monitor_name) - 1u; i++) {
        uint8_t ch = eld[20u + i];
        if (ch == 0u || ch == '\r' || ch == '\n') break;
        if (ch >= 0x20u && ch <= 0x7Eu) {
            out->monitor_name[n++] = (char)ch;
        }
    }
    while (n > 0u && out->monitor_name[n - 1u] == ' ') n--;
    out->monitor_name[n] = '\0';

    size_t sad_off = 20u + mnl;
    for (uint32_t s = 0u; s < out->sad_count; s++) {
        if (sad_off + (size_t)s * 3u + 3u > len) break;
        const uint8_t *sad = eld + sad_off + (size_t)s * 3u;
        uint8_t fmt = (uint8_t)((sad[0] >> 3) & 0x0Fu);
        if (fmt == 1u) { /* LPCM */
            uint8_t ch = (uint8_t)((sad[0] & 0x07u) + 1u);
            if (ch > out->lpcm_max_ch) out->lpcm_max_ch = ch;
            out->lpcm_rates_mask |= (uint8_t)(sad[1] & 0x7Fu);
            out->lpcm_bits_mask  |= (uint8_t)(sad[2] & 0x07u);
        }
    }
    return 0;
}

/* ---- Pure-Integer Cubic Q16 Volume Gain & IEEE-754 Float32 PCM Clipper ---- */
#define LSAUDIO_LEVEL_MIN   0
#define LSAUDIO_LEVEL_MAX   100
#define LSAUDIO_UNITY_Q16   65536u

/*
 * Cubic perceptual gain curve in 16.16 fixed point (matches NMHDA nmhda_gain.h:20-28):
 *   level = 0   or muted -> 0 (exact silence)
 *   level = 50           -> 8192 (-18 dB)
 *   level = 100          -> 65536 (exact unity, 0 dB)
 */
static inline uint32_t lsaudio_gain_q16(int level, int muted) {
    if (muted || level <= LSAUDIO_LEVEL_MIN) return 0u;
    if (level >= LSAUDIO_LEVEL_MAX) return LSAUDIO_UNITY_Q16;
    uint64_t l = (uint64_t)level;
    return (uint32_t)((l * l * l * (uint64_t)LSAUDIO_UNITY_Q16 + 500000ULL) / 1000000ULL);
}

/*
 * Decode raw IEEE-754 binary32 bits (WITHOUT touching SSE/AVX/x87!) to unsigned Q31 magnitude
 * in [0, 0x80000000], clamped to |x| <= 1.0, scaled by gain_q16 in [0, 65536].
 * Outputs sign (0 = positive, 1 = negative) in *sign_out.
 */
static inline uint64_t lsaudio_f32bits_to_scaled_q31(uint32_t bits, uint32_t gain_q16, uint32_t *sign_out) {
    uint32_t sign = bits >> 31;
    uint32_t exp  = (bits >> 23) & 0xFFu;
    uint32_t frac = bits & 0x7FFFFFu;
    *sign_out = sign;

    if (gain_q16 == 0u || exp == 0u) return 0ULL;
    if (exp == 0xFFu) {
        if (frac != 0u) return 0ULL; /* NaN -> silence */
        /* +/-Inf -> full scale * gain */
        return ((0x80000000ULL * (uint64_t)gain_q16) + 32768ULL) >> 16;
    }

    uint64_t mag_q31;
    if (exp >= 127u) {
        /* |x| >= 1.0 -> clamp to 1.0 (0x80000000 in Q31) */
        mag_q31 = 0x80000000ULL;
    } else {
        uint64_t mant = (1ULL << 23) | (uint64_t)frac; /* value = mant * 2^(exp - 150) */
        /* mag_q31 = mant * 2^(exp - 119) */
        if (exp > 119u) {
            mag_q31 = mant << (exp - 119u);
        } else if (exp == 119u) {
            mag_q31 = mant;
        } else {
            uint32_t rshift = 119u - exp;
            if (rshift > 31u) {
                return 0ULL;
            }
            mag_q31 = (mant + (1ULL << (rshift - 1u))) >> rshift;
        }
    }

    if (gain_q16 >= LSAUDIO_UNITY_Q16) return mag_q31;
    return (mag_q31 * (uint64_t)gain_q16 + 32768ULL) >> 16;
}

static inline int16_t lsaudio_clip_sample_s16(uint32_t f32_bits, uint32_t gain_q16) {
    uint32_t sign = 0u;
    uint64_t q31  = lsaudio_f32bits_to_scaled_q31(f32_bits, gain_q16, &sign);
    uint64_t q15  = (q31 + 32768ULL) >> 16;
    if (sign) {
        return (q15 >= 32768ULL) ? (int16_t)-32768 : (int16_t)-(int32_t)q15;
    }
    return (q15 >= 32767ULL) ? (int16_t)32767 : (int16_t)q15;
}

/*
 * Intel HDA 24-bit PCM in 32-bit DMA container (HDA Spec §3.7.1):
 * MSB-aligned in bits [31:8], low byte [7:0] = 0x00.
 * Matches CoreAudio kIOAudioStreamAlignmentHighByte (fBitDepth=24, fBitWidth=32).
 */
static inline int32_t lsaudio_clip_sample_s24_32msb(uint32_t f32_bits, uint32_t gain_q16) {
    uint32_t sign = 0u;
    uint64_t q31  = lsaudio_f32bits_to_scaled_q31(f32_bits, gain_q16, &sign);
    uint64_t q23  = (q31 + 128ULL) >> 8;
    int32_t  s24;
    if (sign) {
        s24 = (q23 >= 8388608ULL) ? -8388608 : -(int32_t)q23;
    } else {
        s24 = (q23 >= 8388607ULL) ? 8388607 : (int32_t)q23;
    }
    return (int32_t)((uint32_t)s24 << 8);
}

static inline void lsaudio_clip_f32_to_s16(const uint32_t *src_bits, int16_t *dst,
                                           uint32_t first_frame, uint32_t num_frames,
                                           uint32_t channels, uint32_t gain_q16) {
    const uint64_t start = (uint64_t)first_frame * (uint64_t)channels;
    const uint64_t count = (uint64_t)num_frames  * (uint64_t)channels;
    if (gain_q16 == 0u) {
        memset(dst + start, 0, (size_t)(count * sizeof(int16_t)));
        return;
    }
    for (uint64_t i = 0u; i < count; i++) {
        dst[start + i] = lsaudio_clip_sample_s16(src_bits[start + i], gain_q16);
    }
}

static inline void lsaudio_clip_f32_to_s24_32msb(const uint32_t *src_bits, int32_t *dst,
                                                 uint32_t first_frame, uint32_t num_frames,
                                                 uint32_t channels, uint32_t gain_q16) {
    const uint64_t start = (uint64_t)first_frame * (uint64_t)channels;
    const uint64_t count = (uint64_t)num_frames  * (uint64_t)channels;
    if (gain_q16 == 0u) {
        memset(dst + start, 0, (size_t)(count * sizeof(int32_t)));
        return;
    }
    for (uint64_t i = 0u; i < count; i++) {
        dst[start + i] = lsaudio_clip_sample_s24_32msb(src_bits[start + i], gain_q16);
    }
}

/* 1.0.7 Hotplug GET_PIN_SENSE transient verb-timeout state machine:
 * Never unpublish monitor audio engines on a single post-reset CORB/codec timeout;
 * return 1 to trigger recoverControllerRuntime() only after `threshold` consecutive failed polls. */
static inline int lsaudio_hotplug_on_verb_timeout(uint32_t *consec_fails, uint32_t threshold) {
    if (!consec_fails) return 0;
    if (threshold == 0u) threshold = 1u;
    (*consec_fails)++;
    if (*consec_fails >= threshold) {
        *consec_fails = 0u;
        return 1;
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* LSAUDIO_HDA_H */
