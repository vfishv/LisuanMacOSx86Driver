/*
 * ls_vpu_vcmd.h - Hantro VC9000D (decoder) + VC9000E (encoder) VCMD kernel engine
 *                 for Lisuan LX 7G100 (macOS LsDRM.kext).
 *
 * Grounding:
 *   - Linux KMD video_codec/VC9000D/{subsys_cfg.h,hantro_axife.c,hantro_vcmd.c}
 *   - Linux KMD video_codec/VC9000E/{vcx_vcmd_cfg.h,vcx_vcmd_driver.c,vcx_vcmd_priv.h}
 *   - Linux KMD include/lisuan_drm.h:439-486 & include/video/{hantrovcmd.h,vcx_driver.h}
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* DRM command numbers (relative to DRM_COMMAND_BASE = 0x40) */
#define LS_VCMD_DEC_GET_CMDBUF_PARAM   0x25u
#define LS_VCMD_DEC_GET_VCMD_PARAM     0x26u
#define LS_VCMD_DEC_RESERVE_CMDBUF     0x27u
#define LS_VCMD_DEC_LINK_RUN_CMDBUF    0x28u
#define LS_VCMD_DEC_WAIT_CMDBUF        0x29u
#define LS_VCMD_DEC_RELEASE_CMDBUF     0x2au
#define LS_VCMD_DEC_POLLING_CMDBUF     0x2bu

#define LS_VCMD_ENC_GET_CMDBUF_PARAM   0x40u
#define LS_VCMD_ENC_GET_VCMD_PARAM     0x41u
#define LS_VCMD_ENC_RESERVE_CMDBUF     0x42u
#define LS_VCMD_ENC_LINK_RUN_CMDBUF    0x43u
#define LS_VCMD_ENC_WAIT_CMDBUF        0x44u
#define LS_VCMD_ENC_RELEASE_CMDBUF     0x45u
#define LS_VCMD_ENC_POLLING_CMDBUF     0x46u
#define LS_VCMD_ENC_GET_VCMD_ENABLE    0x47u
#define LS_VCMD_ENC_GET_MMU_ENABLE     0x48u

/* IOUserClient::clientMemoryForType special memory types for VPU VCMD pools */
#define LS_VPU_MEMTYPE_DEC_POOL        0x7FFF0001u
#define LS_VPU_MEMTYPE_ENC_POOL        0x7FFF0002u

/* Pool geometry (exact match to Linux KMD CMDBUF_MAX_SIZE=8 KiB, 256 slots) */
#define LS_VPU_CMDBUF_UNIT_SIZE        (512u * 4u * 4u)       /* 8 KiB */
#define LS_VPU_CMDBUF_POOL_SIZE        (2u * 1024u * 1024u)   /* 2 MiB (256 slots) */
#define LS_VPU_DEC_REGS_SIZE           (1u * 1024u * 1024u)   /* 1 MiB */
#define LS_VPU_DEC_TOTAL_POOL_SIZE     (LS_VPU_CMDBUF_POOL_SIZE * 2u + LS_VPU_DEC_REGS_SIZE) /* 5 MiB */

#define LS_VPU_ENC_REG_UNIT_SIZE       (64u * 1024u)          /* 64 KiB per core */
#define LS_VPU_ENC_REGS_SIZE           (4u * LS_VPU_ENC_REG_UNIT_SIZE) /* 256 KiB */
#define LS_VPU_ENC_TOTAL_POOL_SIZE     (LS_VPU_CMDBUF_POOL_SIZE * 2u + LS_VPU_ENC_REGS_SIZE) /* 4.25 MiB */

#define LS_VPU_MAX_SLOTS               (LS_VPU_CMDBUF_POOL_SIZE / LS_VPU_CMDBUF_UNIT_SIZE) /* 256 */

typedef struct ls_vpu_env {
    uint8_t  *mmio_base;        /* BAR2 MMIO virtual base */
    uint8_t  *vram_cpu_base;    /* BAR0 visible VRAM CPU base */
    uint64_t  bypass_start;     /* GPU MMU bypass window start */
    uint64_t  dec_vram_off;     /* BAR0 offset of 5 MiB decoder VCMD pool */
    uint64_t  enc_vram_off;     /* BAR0 offset of 4.25 MiB encoder VCMD pool */
    uint32_t (*r32)(const volatile uint8_t *addr);
    void     (*w32)(volatile uint8_t *addr, uint32_t val);
    void     (*udelay)(uint32_t us);
    void     (*msleep)(uint32_t ms);
    void     (*usleep_subms)(uint32_t us); /* 1.3.37 non-spinning sub-ms sleep (clock_delay_until) */
    uint64_t (*now_ns)(void);              /* 1.3.37 monotonic uptime ns for exact timeout deadlines */
    const volatile int *fastwait_enabled;  /* 1.3.37 RW toggle (debug.lsdrm_vpu_fastwait) */
    void     (*note_wait_stage)(int stage);/* 1.3.37 wait stage telemetry: 0=spin, 1=200us, 2=1ms */
    int      (*get_vm_mmu)(void *ctx, uint64_t owner_id, int *proc_id, uint32_t *l0_off_shr9);
    void     *vm_ctx;
    uint32_t  mhb_num;                     /* 1.3.50 MHB partition count (0 -> 6 on 7G100) for get_addr_2k */
    void     (*log_err)(const char *tag, uint32_t mmio_off, uint32_t cmdbuf_id, uint32_t irq_status, int rc);
} ls_vpu_env;

typedef struct ls_vpu_mmu_info {
    int      valid;
    int      proc_id;
    uint32_t l0_off_shr9;
} ls_vpu_mmu_info;

typedef struct ls_vpu_slot {
    uint8_t   used;
    uint8_t   done;
    uint16_t  core_id;
    uint32_t  irq_status;
    uint64_t  owner_id;
} ls_vpu_slot;

typedef struct ls_vpu_state {
    ls_vpu_env env;
    int        inited;

    /* Active decoder VCMD core (vdec1 @ 0x58000 on LX 7G100 FE) — guarded by gVpuDecLock */
    uint32_t   dec_core_num;
    uint32_t   dec_mmio_off;    /* 0x50000 or 0x58000 */
    uint32_t   dec_vcmd_hwid;   /* 0x43421506 */
    uint32_t   dec_asic_id;     /* VC9000D main HWID read by init cmdbuf */
    uint32_t   dec_init_irq;    /* IRQ status from init cmdbuf */
    uint32_t   dec_jobs;        /* total completed decoder cmdbufs */
    uint32_t   dec_err_resets;  /* 1.3.50 VCMD error/timeout auto-resets */
    uint64_t   dec_fence_seq;   /* 1.3.37 dedicated DEC fence sequence (zero cross-talk with ENC) */
    uint64_t   dec_reserve_offsets[12]; /* 1.3.50 6 MHB x 2 ch flush dsts (hantro_vcmd.c:3707) */
    ls_vpu_slot dec_slots[LS_VPU_MAX_SLOTS];

    /* Active encoder VCMD cores: [0]=venc0 @ 0x60000, [1]=cutree @ 0x62000 — guarded by gVpuEncLock */
    uint32_t   enc_core_num;
    uint32_t   enc_mmio_off[2];
    uint32_t   enc_vcmd_hwid[2];
    uint32_t   enc_asic_id[2];
    uint32_t   enc_init_irq[2];
    uint32_t   enc_jobs;
    uint32_t   enc_err_resets;  /* 1.3.50 VCMD error/timeout auto-resets */
    uint64_t   enc_fence_seq;   /* 1.3.37 dedicated ENC fence sequence (zero cross-talk with DEC) */
    uint64_t   enc_reserve_offsets[12]; /* 1.3.50 6 MHB x 2 ch flush dsts (vcx_vcmd_driver.c:2216) */
    ls_vpu_slot enc_slots[LS_VPU_MAX_SLOTS];
} ls_vpu_state;

void ls_vpu_compute_reserve_offsets(uint64_t reserve_bus, uint32_t mhb_num, uint64_t out[12]);
int  ls_vpu_init(ls_vpu_state *v, const ls_vpu_env *env);
void ls_vpu_reinit_hw(ls_vpu_state *v);
int  ls_vpu_is_dec_cmd(uint32_t gf_cmd);
int  ls_vpu_is_enc_cmd(uint32_t gf_cmd);
int  ls_vpu_is_vcmd_cmd(uint32_t gf_cmd);
int  ls_vpu_ioctl_ex(ls_vpu_state *v, uint32_t gf_cmd, void *data,
                     uint64_t owner_id, const ls_vpu_mmu_info *mmu);
int  ls_vpu_ioctl(ls_vpu_state *v, uint32_t gf_cmd, void *data, uint64_t owner_id);
void ls_vpu_cleanup_owner(ls_vpu_state *v, uint64_t owner_id);

#ifdef __cplusplus
}
#endif
