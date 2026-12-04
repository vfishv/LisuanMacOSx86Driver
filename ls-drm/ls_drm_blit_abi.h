/*
 * ls_drm_blit_abi.h - In-kernel ABI between LsAccel.kext and LsDRM.kext
 *                     for Stage 5 hardware DMA presentation (IOSurface -> BAR0 scanout).
 */
#pragma once

#include <stdint.h>

#define LS_DRM_BLIT_ABI_VERSION      1u
#define LS_DRM_BLIT_FN_NAME          "LsDRMBlitSurface"
#define LS_DRM_NEW_ACCEL_CLIENT_FN   "LsDRMNewAccelClient"
#define LS_DRM_ACCEL_CLIENT_TYPE     0x4C530001u /* 'LS' userclient type on LsVkAccel (IOAccelerator) */
#define LS_DRM_TELEMETRY_ABI_VERSION 1u
#define LS_DRM_GET_TELEMETRY_FN      "LsDRMGetTelemetry"

#define LS_DRM_TEL_VALID_POOL        (1u << 0)
#define LS_DRM_TEL_VALID_TEMP        (1u << 1)
#define LS_DRM_TEL_VALID_FAN         (1u << 2)

typedef struct LsDRMBlitReq {
    uint32_t abi_version;   /* LS_DRM_BLIT_ABI_VERSION */
    uint32_t surface_id;
    uint32_t bytes;
    uint32_t reserved;
    void    *md;            /* IOMemoryDescriptor* (prepared/completed by LsDRM) */
    uint64_t dst_vram_off;  /* Target offset inside BAR0 [0..kGopReserveBytes) */
} LsDRMBlitReq;

typedef struct LsDRMTelemetry {
    uint32_t abi_version;       /* input: LS_DRM_TELEMETRY_ABI_VERSION */
    uint32_t ring_busy;         /* 0 or 1 (Ring0 HW head != tail) */
    uint64_t submits;           /* cumulative Ring0 submits */
    uint64_t vram_used_bytes;   /* vis + invis VRAM allocated */
    uint64_t vram_total_bytes;  /* total device VRAM */
    uint32_t vpu_dec_jobs;      /* cumulative VC9000D VCMD jobs */
    uint32_t vpu_enc_jobs;      /* cumulative VC9000E VCMD jobs */
    uint32_t temp_c;            /* core temperature in Celsius (0 if unavailable) */
    uint32_t fan_rpm;           /* fan speed in RPM (0 if unavailable) */
    uint32_t valid_mask;        /* LS_DRM_TEL_VALID_* */
    uint32_t reserved;
} LsDRMTelemetry;
