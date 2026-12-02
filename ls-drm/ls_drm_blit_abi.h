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

typedef struct LsDRMBlitReq {
    uint32_t abi_version;   /* LS_DRM_BLIT_ABI_VERSION */
    uint32_t surface_id;
    uint32_t bytes;
    uint32_t reserved;
    void    *md;            /* IOMemoryDescriptor* (prepared/completed by LsDRM) */
    uint64_t dst_vram_off;  /* Target offset inside BAR0 [0..kGopReserveBytes) */
} LsDRMBlitReq;
