/*
 * ls_drm_uapi.h - Shared macOS LsDRM.kext <-> ls-vk-bridge DRM UAPI definitions.
 *
 * Core DRM ioctl layouts match libdrm (MIT) and NullMoth NMDRM (nmdrm.cpp,
 * Copyright (c) 2026 NullMoth Systems, PolyForm Noncommercial 1.0.0).
 * Lisuan GF_* ioctl numbers & structs match lisuangpu-dkms-262.2.0.56
 * (include/lisuan_drm.h & include/umd_kmd_share.h, Dual MIT/GPLv2).
 */
#pragma once

#ifdef KERNEL
#include <sys/types.h>
#include <sys/ioccom.h>
#else
#include <stdint.h>
#include <sys/ioccom.h>
#endif

/* ---- Core DRM ioctls (identical to NMDRM / OpenBSD & Darwin libdrm) ---- */
struct ls_drm_version {
    int32_t  version_major, version_minor, version_patchlevel;
    uint32_t pad0;
    uint64_t name_len, name;
    uint64_t date_len, date;
    uint64_t desc_len, desc;
};

struct ls_drm_unique {
    uint64_t unique_len;
    uint64_t unique;
};

struct ls_drm_gem_close {
    uint32_t handle;
    uint32_t pad;
};

struct ls_drm_get_cap {
    uint64_t capability;
    uint64_t value;
};

struct ls_drm_pciinfo {
    uint16_t domain;
    uint8_t  bus, dev, func;
    uint16_t vendor_id, device_id, subvendor_id, subdevice_id;
    uint8_t  revision_id;
    uint8_t  pad;
};

/* ---- macOS-native BO mapping ioctls (via IOMemoryDescriptor::createMappingInTask) ---- */
struct ls_drm_mmap_bo {
    uint64_t offset;    /* [in]  cookie returned by GF_GEM_MAP_OFFSET */
    uint64_t size;      /* [in]  requested mapping size in bytes */
    uint32_t prot;      /* [in]  POSIX PROT_READ/PROT_WRITE */
    uint32_t flags;     /* [in]  reserved */
    uint64_t user_addr; /* [out] mapped VA in caller's Mach task */
};

struct ls_drm_munmap_bo {
    uint64_t user_addr; /* [in]  VA returned by LS_DRM_IOCTL_MMAP_BO */
    uint64_t size;      /* [in]  mapping size */
};

/* Private macOS-only ioctls: Cross-process App <-> WindowServer shared IOSurface VRAM */
struct ls_drm_surf_open {
    uint32_t surface_id;    /* [in]  IOSurfaceGetID() */
    uint32_t plane;         /* [in]  IOSurface plane (0) */
    uint64_t size;          /* [in]  required byte size */
    uint32_t handle;        /* [out] GEM handle in caller's VM backed by shared VRAM */
    uint32_t flags;         /* [out] bit0=newly_allocated */
    uint64_t actual_size;   /* [out] aligned byte size of shared VRAM backing */
};

/* V2 shared IOSurface open (LsDRM 1.3.33+): supports 2D Tiled uncompressed layout + EXISTING_ONLY */
#define LS_SURF_OPEN_IN_TILED         (1u << 0) /* request/expect 2D Tiled uncompressed VRAM layout */
#define LS_SURF_OPEN_IN_EXISTING_ONLY (1u << 1) /* open ONLY if already shared; never allocate or pin */
#define LS_SURF_OPEN_OUT_CREATED      (1u << 0) /* newly allocated shared VRAM backing */
#define LS_SURF_OPEN_OUT_TILED        (1u << 1) /* backing uses 2D Tiled uncompressed layout */

struct ls_drm_surf_open_v2 {
    uint32_t surface_id;    /* [in]  IOSurfaceGetID() */
    uint32_t plane;         /* [in]  IOSurface plane (0) */
    uint64_t size;          /* [in]  required byte size (align_up(max(linear, tiled mr.size), 64K)) */
    uint32_t handle;        /* [out] GEM handle in caller's VM backed by shared VRAM */
    uint32_t flags;         /* [in]  LS_SURF_OPEN_IN_*  /  [out] LS_SURF_OPEN_OUT_* */
    uint64_t actual_size;   /* [out] aligned byte size of shared VRAM backing */
    uint32_t width;         /* [in]  surface width in pixels */
    uint32_t height;        /* [in]  surface height in pixels */
    uint32_t row_pitch;     /* [in]  linear IOSurface bytesPerRow (256B aligned) */
    uint32_t bpp;           /* [in]  bytes per pixel (1, 2, 4, 8, 16) */
    uint32_t pru_gce_fmt;   /* [in]  7G100 map_rt_fmt_to_pru_gce_fmt() code */
    uint32_t reserved;      /* [in]  must be 0 */
};

struct ls_drm_surf_dirty {
    uint32_t surface_id;    /* [in]  IOSurfaceGetID() */
    uint32_t plane;         /* [in]  plane (bit30=TRYLOCK, bit31=GPU_MARK) */
    uint32_t flags;         /* [in]  reserved */
    uint32_t status;        /* [out] 0=ok, 0x80000007=BUSY, else refused */
};

/* Private macOS-only ioctl: WindowServer zero-copy VRAM scanout surface query/publish/unpublish */
#define LS_SURF_PUB_QUERY         0u
#define LS_SURF_PUB_PUBLISH       1u
#define LS_SURF_PUB_UNPUBLISH     2u
#define LS_SURF_PUB_OP_MASK       0xffu
#define LS_SURF_PUB_FLAG_SEED     (1u << 8) /* publish passes IOSurfaceGetSeed() in is_scanout */

struct ls_drm_surf_publish {
    uint32_t surface_id;    /* [in]  IOSurfaceGetID() */
    uint32_t flags;         /* [in]  low 8b: 0=query, 1=publish, 2=unpublish; bit8=has_seed */
    uint64_t gpu_va;        /* [in]  caller VM GPUVA of contiguous linear VRAM buffer */
    uint64_t bytes;         /* [in]  buffer byte size */
    uint32_t row_bytes;     /* [in]  linear bytesPerRow */
    uint32_t is_scanout;    /* [in]  surf_seed when PUBLISH|FLAG_SEED; [out] 1 if active scanout & zerocopy enabled */
};

#define LS_DRM_IOCTL_BASE         'd'
#define LS_DRM_COMMAND_BASE       0x40

#define LS_DRM_IOCTL_VERSION      _IOWR(LS_DRM_IOCTL_BASE, 0x00, struct ls_drm_version)
#define LS_DRM_IOCTL_GET_UNIQUE   _IOWR(LS_DRM_IOCTL_BASE, 0x01, struct ls_drm_unique)
#define LS_DRM_IOCTL_GEM_CLOSE    _IOW (LS_DRM_IOCTL_BASE, 0x09, struct ls_drm_gem_close)
#define LS_DRM_IOCTL_GET_CAP      _IOWR(LS_DRM_IOCTL_BASE, 0x0c, struct ls_drm_get_cap)
#define LS_DRM_IOCTL_GET_PCIINFO  _IOR (LS_DRM_IOCTL_BASE, 0x15, struct ls_drm_pciinfo)

#define LS_DRM_IOCTL_SURF_OPEN_V2 _IOWR(LS_DRM_IOCTL_BASE, 0x3a, struct ls_drm_surf_open_v2)
#define LS_DRM_IOCTL_SURF_OPEN    _IOWR(LS_DRM_IOCTL_BASE, 0x3b, struct ls_drm_surf_open)
#define LS_DRM_IOCTL_SURF_DIRTY   _IOWR(LS_DRM_IOCTL_BASE, 0x3c, struct ls_drm_surf_dirty)
#define LS_DRM_IOCTL_SURF_PUBLISH _IOWR(LS_DRM_IOCTL_BASE, 0x3d, struct ls_drm_surf_publish)
#define LS_DRM_IOCTL_MMAP_BO      _IOWR(LS_DRM_IOCTL_BASE, 0x3e, struct ls_drm_mmap_bo)
#define LS_DRM_IOCTL_MUNMAP_BO    _IOW (LS_DRM_IOCTL_BASE, 0x3f, struct ls_drm_munmap_bo)

/* ---- Standard DRM syncobj ioctls (Linux include/uapi/drm/drm.h) ---- */
#define LS_DRM_SYNCOBJ_CREATE_SIGNALED            (1u << 0)
#define LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL        (1u << 0)
#define LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (1u << 1)
#define LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE  (1u << 2)
/* Private bit31 flag: timeout_nsec is relative nanoseconds computed against
 * userspace CLOCK_MONOTONIC (avoids any userspace/kernel clock-epoch drift). */
#define LS_DRM_SYNCOBJ_WAIT_FLAGS_REL_TIMEOUT     (1u << 31)
#define LS_DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED (1u << 0)

struct ls_drm_syncobj_create {
    uint32_t handle;
    uint32_t flags;
};

struct ls_drm_syncobj_destroy {
    uint32_t handle;
    uint32_t pad;
};

struct ls_drm_syncobj_wait {
    uint64_t handles;
    int64_t  timeout_nsec;
    uint32_t count_handles;
    uint32_t flags;
    uint32_t first_signaled;
    uint32_t pad;
};

struct ls_drm_syncobj_array {
    uint64_t handles;
    uint32_t count_handles;
    uint32_t pad;
};

struct ls_drm_syncobj_timeline_wait {
    uint64_t handles;
    uint64_t points;
    int64_t  timeout_nsec;
    uint32_t count_handles;
    uint32_t flags;
    uint32_t first_signaled;
    uint32_t pad;
};

struct ls_drm_syncobj_timeline_array {
    uint64_t handles;
    uint64_t points;
    uint32_t count_handles;
    uint32_t flags;
};

#define LS_DRM_IOCTL_SYNCOBJ_CREATE          _IOWR(LS_DRM_IOCTL_BASE, 0xbf, struct ls_drm_syncobj_create)
#define LS_DRM_IOCTL_SYNCOBJ_DESTROY         _IOWR(LS_DRM_IOCTL_BASE, 0xc0, struct ls_drm_syncobj_destroy)
#define LS_DRM_IOCTL_SYNCOBJ_WAIT            _IOWR(LS_DRM_IOCTL_BASE, 0xc3, struct ls_drm_syncobj_wait)
#define LS_DRM_IOCTL_SYNCOBJ_RESET           _IOWR(LS_DRM_IOCTL_BASE, 0xc4, struct ls_drm_syncobj_array)
#define LS_DRM_IOCTL_SYNCOBJ_SIGNAL          _IOWR(LS_DRM_IOCTL_BASE, 0xc5, struct ls_drm_syncobj_array)
#define LS_DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT   _IOWR(LS_DRM_IOCTL_BASE, 0xca, struct ls_drm_syncobj_timeline_wait)
#define LS_DRM_IOCTL_SYNCOBJ_QUERY           _IOWR(LS_DRM_IOCTL_BASE, 0xcb, struct ls_drm_syncobj_timeline_array)
#define LS_DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL _IOWR(LS_DRM_IOCTL_BASE, 0xcc, struct ls_drm_syncobj_timeline_array)

/* ---- DRM capabilities ---- */
#define LS_DRM_CAP_PRIME            0x05
#define LS_DRM_CAP_SYNCOBJ          0x13
#define LS_DRM_CAP_SYNCOBJ_TIMELINE 0x14

/* ---- Lisuan GF_* command indices (added to LS_DRM_COMMAND_BASE = 0x40) ---- */
#define LS_GF_GEM_CREATE              0x00
#define LS_GF_GEM_MAP_VA              0x01
#define LS_GF_GEM_MAKE_RESIDENT       0x02
#define LS_GF_CTX_ALLOC               0x03
#define LS_GF_CTX_FREE                0x04
#define LS_GF_SYNC_CREATE             0x05
#define LS_GF_CS                      0x06
#define LS_GF_SYNC_SIGNAL             0x07
#define LS_GF_GEM_FREE_VA             0x08
#define LS_GF_SYNC_WAIT               0x09
#define LS_GF_SYNC_DESTROY            0x0a
#define LS_GF_GEM_MAP_OFFSET          0x0b
#define LS_GF_QUERY_CARD_INFO         0x0c
#define LS_GF_GET_CELLINDEX           0x0d
#define LS_GF_GEM_QUERY_INFOS         0x0e
#define LS_GF_RESERVE_GPUVA           0x0f
#define LS_GF_UPDATE_GPUVA            0x10
#define LS_GF_QUERY_CLOCK_CALIBRATION 0x11
#define LS_GF_GET_KMDFMT              0x12
#define LS_GF_QUERY_VRAM_INFO         0x13
#define LS_GF_GEM_IS_BUSY             0x14
#define LS_GF_ALLOC_CELL_INDEX        0x15
#define LS_GF_GET_VEM_INFO            0x24

/* ---- Lisuan adapter_info_s (exact layout from umd_kmd_share.h:347-385) ---- */
struct ls_segment_desc {
    uint64_t size;
    uint32_t flags; /* bit0=aperture, bit1=cpu_visible, bit2=cache_coherent */
    uint32_t pad;
};

struct ls_adapter_info {
    uint32_t device_id;
    uint32_t vendor_id;
    uint32_t chip_id;
    uint32_t driver_model;
    uint64_t pfn_get_cmodel_info;
    uint32_t local_heap_alignment;
    uint32_t pcie_heap_alignment;
    uint32_t seg_count;
    uint32_t _pad_seg;
    struct ls_segment_desc seg_descriptors[4];
    uint64_t gpuva_start;
    uint64_t gpuva_size;
    uint64_t gpuva_bypass_start;
    uint64_t gpuva_bypass_size;
    uint32_t dma_buffer_private_data_size;
    uint32_t gpc_slc_mask;
    uint32_t mhb_num;
    uint32_t cl_size;
    uint32_t luid_low;
    uint32_t luid_high;
    uint32_t is_virtual;
    uint32_t virtfn_id;
    uint32_t enable_new_auto_clear;
    uint32_t msaa_2x_enable;
    uint32_t pcie_gen;
    uint32_t pci_domain;
    uint32_t pci_bus;
    uint32_t pci_dev;
    uint32_t pci_func;
    uint32_t reserve[7];
};

#define LS_DRM_IOCTL_GF_QUERY_CARD_INFO \
    _IOWR(LS_DRM_IOCTL_BASE, LS_DRM_COMMAND_BASE + LS_GF_QUERY_CARD_INFO, struct ls_adapter_info)

#if defined(__cplusplus)
static_assert(sizeof(ls_drm_version) == 64, "ls_drm_version layout");
static_assert(sizeof(ls_drm_pciinfo) == 16, "ls_drm_pciinfo layout");
static_assert(sizeof(ls_drm_mmap_bo) == 32, "ls_drm_mmap_bo layout");
static_assert(sizeof(ls_drm_surf_open) == 32, "ls_drm_surf_open layout");
static_assert(sizeof(ls_drm_surf_open_v2) == 56, "ls_drm_surf_open_v2 layout");
static_assert(sizeof(ls_drm_surf_open) == 32, "ls_drm_surf_open layout");
static_assert(sizeof(ls_drm_surf_dirty) == 16, "ls_drm_surf_dirty layout");
static_assert(sizeof(ls_drm_syncobj_create) == 8, "ls_drm_syncobj_create layout");
static_assert(sizeof(ls_drm_syncobj_destroy) == 8, "ls_drm_syncobj_destroy layout");
static_assert(sizeof(ls_drm_syncobj_wait) == 32, "ls_drm_syncobj_wait layout");
static_assert(sizeof(ls_drm_syncobj_array) == 16, "ls_drm_syncobj_array layout");
static_assert(sizeof(ls_drm_syncobj_timeline_wait) == 40, "ls_drm_syncobj_timeline_wait layout");
static_assert(sizeof(ls_drm_syncobj_timeline_array) == 24, "ls_drm_syncobj_timeline_array layout");
static_assert(sizeof(ls_adapter_info) == 224, "ls_adapter_info layout");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ls_drm_version) == 64, "ls_drm_version layout");
_Static_assert(sizeof(struct ls_drm_pciinfo) == 16, "ls_drm_pciinfo layout");
_Static_assert(sizeof(struct ls_drm_mmap_bo) == 32, "ls_drm_mmap_bo layout");
_Static_assert(sizeof(struct ls_drm_surf_open) == 32, "ls_drm_surf_open layout");
_Static_assert(sizeof(struct ls_drm_surf_dirty) == 16, "ls_drm_surf_dirty layout");
_Static_assert(sizeof(struct ls_drm_syncobj_create) == 8, "ls_drm_syncobj_create layout");
_Static_assert(sizeof(struct ls_drm_syncobj_destroy) == 8, "ls_drm_syncobj_destroy layout");
_Static_assert(sizeof(struct ls_drm_syncobj_wait) == 32, "ls_drm_syncobj_wait layout");
_Static_assert(sizeof(struct ls_drm_syncobj_array) == 16, "ls_drm_syncobj_array layout");
_Static_assert(sizeof(struct ls_drm_syncobj_timeline_wait) == 40, "ls_drm_syncobj_timeline_wait layout");
_Static_assert(sizeof(struct ls_drm_syncobj_timeline_array) == 24, "ls_drm_syncobj_timeline_array layout");
_Static_assert(sizeof(struct ls_adapter_info) == 224, "ls_adapter_info layout");
#endif
