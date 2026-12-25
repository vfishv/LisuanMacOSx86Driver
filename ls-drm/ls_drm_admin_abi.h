/*
 * ls_drm_admin_abi.h - Root-only administrative bridge ABI (LsDRM 1.3.70+ M2).
 *
 * Strictly restricted to /dev/dri/cardN (0660 root:wheel) + kernel root credential
 * (kauth_cred_issuser(kauth_cred_get()) != 0). Rejected on /dev/dri/renderD* and
 * IOAccelLsDRMClient, and completely disabled by boot-arg `-lsadminoff`.
 *
 * SPI NOR Flash operations in M2 are STRICTLY READ-ONLY (JEDEC ID 0x9F + Read 0x03).
 */
#pragma once

#include <stdint.h>
#include <sys/ioccom.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LS_DRM_ADMIN_ABI_VERSION     1u
#define LS_DRM_ADMIN_IOCTL_NR        0x38u
#define LS_DRM_ADMIN_MAX_CHUNK_BYTES 4096u

/* Admin capability flags returned by LS_ADMIN_OP_GET_CAPS */
#define LS_ADMIN_CAP_FAN_CTRL        (1u << 0)
#define LS_ADMIN_CAP_PVT18           (1u << 1)
#define LS_ADMIN_CAP_BAR2_RO         (1u << 2)
#define LS_ADMIN_CAP_SPI_RO          (1u << 3)

/* Admin operation codes */
enum ls_drm_admin_op {
    LS_ADMIN_OP_GET_CAPS     = 0, /* out: flags=caps, arg0=fan_mode, arg1=(fan_raw<<8)|fan_pct, bar2_len */
    LS_ADMIN_OP_SET_FAN      = 1, /* in: arg0=mode(0..3), arg1=pct(0..100), flags */
    LS_ADMIN_OP_READ_PVT18   = 2, /* out: data[0..5]=lvt, data[6..11]=ulvt, data[12..17]=svt */
    LS_ADMIN_OP_BAR2_READ    = 3, /* in: addr=bar2_off, len<=4096 (4B aligned), user_ptr -> copyout */
    LS_ADMIN_OP_SPI_JEDEC_ID = 4, /* out: data[0]=raw 32-bit JEDEC rx_data */
    LS_ADMIN_OP_SPI_READ     = 5  /* in: addr=spi_addr24, len<=4096 (4B aligned), user_ptr -> copyout */
};

/* Flags for LS_ADMIN_OP_SET_FAN */
#define LS_ADMIN_FAN_ALLOW_LOW       (1u << 0) /* explicitly permit manual speed < 20% */

typedef struct ls_drm_admin_req {
    uint32_t abi_version;   /* [in/out] LS_DRM_ADMIN_ABI_VERSION (1) */
    uint32_t op;            /* [in]     enum ls_drm_admin_op */
    uint32_t flags;         /* [in/out] op-specific flags / caps mask */
    uint32_t arg0;          /* [in/out] fan_mode */
    uint32_t arg1;          /* [in/out] fan_pct (or (fan_raw<<8)|fan_pct on GET_CAPS) */
    uint32_t addr;          /* [in]     BAR2 offset or 24-bit SPI Flash byte offset */
    uint32_t len;           /* [in/out] byte length (<= 4096, 4B aligned) */
    int32_t  hw_rc;         /* [out]    raw hardware/MCU return code (0=OK, -2=reject, -1=timeout, -19=offline) */
    uint64_t user_ptr;      /* [in]     userspace output buffer for OP_BAR2_READ / OP_SPI_READ */
    uint64_t bar2_len;      /* [out]    mapped BAR2 length in bytes (OP_GET_CAPS) */
    uint32_t data[18];      /* [out]    PVT18 (6 LVT + 6 ULVT + 6 SVT) or JEDEC ID in data[0] */
} ls_drm_admin_req;

#define LS_DRM_IOCTL_ADMIN _IOWR('d', LS_DRM_ADMIN_IOCTL_NR, ls_drm_admin_req)

#ifdef __cplusplus
}
#endif
