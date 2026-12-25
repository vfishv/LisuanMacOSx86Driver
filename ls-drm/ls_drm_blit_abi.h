/*
 * ls_drm_blit_abi.h - In-kernel ABI between LsAccel.kext and LsDRM.kext
 *                     for Stage 5 hardware DMA presentation (IOSurface -> BAR0 scanout).
 */
#pragma once

#include <stdint.h>

#define LS_DRM_BLIT_ABI_VERSION      1u
#define LS_DRM_BLIT_ABI_VERSION2     2u /* surf_seed carries IOSurface::getLockSeed() for zerocopy coherence */
#define LS_DRM_BLIT_FN_NAME          "LsDRMBlitSurface"
#define LS_DRM_NEW_ACCEL_CLIENT_FN   "LsDRMNewAccelClient"
#define LS_DRM_ACCEL_CLIENT_TYPE     0x4C530001u /* 'LS' userclient type on LsVkAccel (IOAccelerator) */
#define LS_DRM_TELEMETRY_ABI_VERSION 1u
#define LS_DRM_GET_TELEMETRY_FN      "LsDRMGetTelemetry"
#define LS_DRM_PROC_USAGE_ABI_VER    1u
#define LS_DRM_GET_PROC_USAGE_FN     "LsDRMGetProcUsage"
#define LS_DRM_MAX_PROC_USAGE        64u
#define LS_DRM_PAGEOFF_ABI_VERSION   1u
#define LS_DRM_PAGEOFF_FN_NAME       "LsDRMPageoffSurface"
#define LS_DRM_UNPIN_ABI_VERSION     1u
#define LS_DRM_UNPIN_FN_NAME         "LsDRMUnpinSurface"
#define LS_DRM_UNPIN_FLAG_ORPHAN_ONLY     (1u << 0) /* 1.3.57: unpin ONLY if kernel_pinned==1 && refcount==1 && all fences retired */
#define LS_DRM_UNPIN_FLAG_CHECK_WATERMARK (1u << 1) /* 1.3.58: with ORPHAN_ONLY, skip (-EAGAIN->kIOReturnBusy) while High VRAM < watermark */
#define LS_ACCEL_SURF_DIRTY_ABI_VER  1u
#define LS_ACCEL_SURF_DIRTY_FN_NAME  "LsAccelSurfDirty"
#define LS_ACCEL_SURF_PIN_ABI_VER    1u
#define LS_ACCEL_SURF_PIN_FN_NAME    "LsAccelSurfPin"
#define LS_DRM_REG_DPE_SINK_FN       "LsDRMRegisterDpeSink"
#define LS_GOPFB_DPE_IRQ_FN          "LsGopFBDpeIrq"
#define LS_GOPFB_FAULT_OFFLINE_FN    "LsGopFBFaultOffline"
#define LS_GOPFB_RESET_QUIESCE_FN    "LsGopFBResetQuiesce"
#define LS_DRM_REG_AUDIO_SINK_FN     "LsDRMRegisterAudioSink"
#define LS_AUDIO_FAULT_OFFLINE_FN    "LsAudioFaultOffline"
#define LS_AUDIO_RESET_QUIESCE_FN    "LsAudioResetQuiesce"
#define LS_DRM_S3_WAIT_READY_FN      "LsDRMS3WaitReady"
#define LS_DRM_S3_FB_RESUMED_FN      "LsDRMS3FbResumed"

#define LS_SS_STATUS_OK              0u
#define LS_SS_STATUS_OFF             0x80000002u
#define LS_SS_STATUS_NO_SURFACE      0x80000003u
#define LS_SS_STATUS_NO_CACHE        0x80000004u
#define LS_SS_STATUS_BUSY            0x80000007u

#define LS_DRM_TEL_VALID_POOL        (1u << 0)
#define LS_DRM_TEL_VALID_TEMP        (1u << 1)
#define LS_DRM_TEL_VALID_FAN         (1u << 2)

typedef struct LsDRMBlitReq {
    uint32_t abi_version;   /* LS_DRM_BLIT_ABI_VERSION (1) or LS_DRM_BLIT_ABI_VERSION2 (2) */
    uint32_t surface_id;
    uint32_t bytes;
    uint32_t surf_seed;     /* IOSurface::getLockSeed() when abi_version >= 2 (0 in v1) */
    void    *md;            /* IOMemoryDescriptor* (prepared/completed by LsDRM) */
    uint64_t dst_vram_off;  /* Target offset inside BAR0 [0..kGopReserveBytes) */
} LsDRMBlitReq;

typedef struct LsDRMPageoffReq {
    uint32_t abi_version;   /* LS_DRM_PAGEOFF_ABI_VERSION */
    uint32_t surface_id;
    uint32_t plane;
    uint32_t bytes;         /* requested byte length (clamped to shared VRAM size) */
    void    *md;            /* IOMemoryDescriptor* (prepared/completed by LsDRM unless timed_out) */
    uint32_t timed_out;     /* [out] 1 if DMA timed out (pages left wired for safety) */
    uint32_t reserved;
} LsDRMPageoffReq;

typedef struct LsDRMUnpinReq {
    uint32_t abi_version;   /* LS_DRM_UNPIN_ABI_VERSION */
    uint32_t surface_id;
    uint32_t plane;
    uint32_t flags;         /* 0 = forced unpin (resource free), LS_DRM_UNPIN_FLAG_ORPHAN_ONLY = non-blocking orphan reclaim */
} LsDRMUnpinReq;

typedef struct LsAccelSurfDirtyReq {
    uint32_t abi_version;   /* LS_ACCEL_SURF_DIRTY_ABI_VER */
    uint32_t surface_id;
    uint32_t plane;         /* low bits = plane; bit30 = TRYLOCK */
    uint32_t status;        /* [out] LS_SS_STATUS_* */
} LsAccelSurfDirtyReq;

typedef struct LsAccelSurfPinReq {
    uint32_t abi_version;   /* LS_ACCEL_SURF_PIN_ABI_VER */
    uint32_t surface_id;
    uint32_t plane;
    uint32_t newly_pinned;  /* [out] 1 if LsVkResource newly acquired kernel pin; 0 if already pinned */
    uint64_t surf_bytes;    /* [out] full IOSurface IOMemoryDescriptor::getLength() */
    uint32_t status;        /* [out] LS_SS_STATUS_* */
    uint32_t reserved;
} LsAccelSurfPinReq;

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

typedef struct LsDRMProcUsageEntry {
    int32_t  pid;                   /* BSD PID (> 0) */
    uint32_t reserved;
    uint64_t accumulated_gpu_ns;    /* monotonic accumulated GPU time (mach_absolute_time ticks == ns on x86_64) */
    uint64_t last_submit_abs;       /* last GPU submission timestamp (mach_absolute_time ticks) */
    char     proc_name[32];         /* BSD p_comm for IOUserClientCreator ("pid %d, %s") */
} LsDRMProcUsageEntry;

typedef struct LsDRMProcUsageReq {
    uint32_t abi_version;           /* input: LS_DRM_PROC_USAGE_ABI_VER */
    uint32_t max_entries;           /* input: caller array capacity (<= LS_DRM_MAX_PROC_USAGE) */
    uint32_t count;                 /* output: number of entries populated */
    uint32_t reserved;
    LsDRMProcUsageEntry *entries;   /* caller buffer (kept on heap/member, never kernel stack) */
} LsDRMProcUsageReq;
