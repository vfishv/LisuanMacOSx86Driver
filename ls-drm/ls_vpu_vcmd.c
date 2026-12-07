/*
 * ls_vpu_vcmd.c - Hantro VC9000D + VC9000E VCMD kernel engine for Lisuan LX 7G100.
 *
 * Grounding:
 *   - VC9000D/subsys_cfg.h:57-66 (vdec0=0x50000, vdec1=0x58000, VCMD=+0, AXIFE=+0x400, VCD=+0x800)
 *   - VC9000D/hantro_axife.c:67-70 (AXIFE +0x2C=0, +0x28=2)
 *   - VC9000D/hantro_vcmd.c:2185-2295, 2706-2752, 4118-4285, 4295-4390
 *   - VC9000E/vcx_vcmd_cfg.h:91-118 (venc0=0x60000, cutree=0x62000, VCMD=+0, MAIN=+0x800, AXIFE0=+0x1000)
 *   - VC9000E/vcx_vcmd_driver.c:2412-2462, 2885-2934
 */
#include "ls_vpu_vcmd.h"
#include "ls_hw_primitives.h"
#include <string.h>

#ifndef EINVAL
#define EINVAL    22
#define ENOENT     2
#define ENODEV    19
#define ENOMEM    12
#define ETIMEDOUT 60
#endif

/* VCMD hardware constants (vc9000_common.h, vcmdregistertable.h, subsys.h) */
#define VCMD_HW_ID_PREFIX         0x4342u
#define VCMD_OPCODE_END           (0x02u << 27)
#define VCMD_OPCODE_RREG          (0x16u << 27)
#define VCMD_OPCODE_JMP           (0x19u << 27)
#define VCMD_JMP_IE_1             (1u << 25)
#define VCMD_EXEC_CMDBUF_ID_REG   26u     /* 0x68 */
#define VCMD_RREG_MHB_FLUSH_OP    (VCMD_OPCODE_RREG | (46u << 16) | 0x800u)                 /* 0xb02e0800 */
#define VCMD_RREG_EXEC_ID_OP      (VCMD_OPCODE_RREG | (1u << 16)  | (VCMD_EXEC_CMDBUF_ID_REG * 4u)) /* 0xb0010068 */
#define VCMD_RREG_ALL_REGS_OP     (VCMD_OPCODE_RREG | (27u << 16) | 0x0u)                   /* 0xb01b0000 */
#define VCMD_DEC_RESERVE_OFF      (64u * 1024u) /* 64 KiB slice inside 1 MiB dec reg_bus */
#define VCMD_ENC_RESERVE_OFF      (2u * LS_VPU_ENC_REG_UNIT_SIZE) /* unused reg_pool[2] (+128 KiB) */
#define VCMD_ENC_RT_REG_OFF       0x2000u       /* runtime VCMD regs inside core 64K slice, preserving +0x000..+0x873 init snapshot */
#define VCMD_DEC_MAX_REG_COUNT    768u    /* subsys.h:98 */
#define VCMD_ENC_MAX_REG_COUNT    512u    /* vcx_driver.h:131 */

/* VCMD MMIO register byte offsets (vcmdregistertable.h) */
#define VCMD_REG_HW_ID            0x00u
#define VCMD_REG_EXE_COUNT        0x0cu
#define VCMD_REG_WORK_STATE       0x3cu   /* [2:0]: 0=IDLE,1=WORK,2=STALL,3=PEND,4=ABORT */
#define VCMD_REG_CTRL             0x40u   /* bit0=START, bit1=RESET_ALL, bit5=MASTER_OUT_CLK_GATE_DIS */
#define VCMD_REG_IRQ_STATUS       0x44u   /* bit0=ENDCMD, bit1=BUSERR, bit2=TIMEOUT, bit3=CMDERR, bit4=ABORT, bit6=JMPD, bit7=JMPP */
#define VCMD_REG_IRQ_EN           0x48u
#define VCMD_REG_TIMEOUT          0x4cu
#define VCMD_REG_CMD_ADDR_LO      0x50u
#define VCMD_REG_CMD_ADDR_HI      0x54u
#define VCMD_REG_CMD_LEN          0x58u   /* length in 64-bit words */
#define VCMD_REG_AXI_CFG          0x5cu   /* MAX_BURST_LEN = 0x10 << 16 */
#define VCMD_REG_RDY_COUNT        0x60u
#define VCMD_REG_EXT_INT_GATE     0x64u
#define VCMD_REG_EXEC_ID          0x68u
#define VCMD_REG_ARBITER_CFG      0x70u   /* vcmdswhwregisters.h:100, VCMD_ARBITER_PARAMS = 0x001f011f */
#define VCMD_REG_ARB              0x74u   /* vcmdswhwregisters.h:101 */
#define VCMD_ARBITER_PARAMS_VAL   ((31u << 16) | (1u << 8) | 31u) /* hantrovcmd.h:93 */

/* Exact Linux UAPI structs (hantrovcmd.h & vcx_driver.h) */
typedef struct ls_dec_cmdbuf_mem_param {
    uint64_t virt_cmdbuf_addr;
    uint64_t phy_cmdbuf_addr;
    uint32_t mmu_phy_cmdbuf_addr;
    uint32_t cmdbuf_total_size;
    uint16_t cmdbuf_unit_size;
    uint16_t _pad0[3];
    uint64_t virt_status_cmdbuf_addr;
    uint64_t phy_status_cmdbuf_addr;
    uint32_t mmu_phy_status_cmdbuf_addr;
    uint32_t status_cmdbuf_total_size;
    uint16_t status_cmdbuf_unit_size;
    uint16_t _pad1[3];
    uint64_t base_ddr_addr;
} ls_dec_cmdbuf_mem_param;

typedef struct ls_dec_config_param {
    uint16_t module_type;
    uint16_t vcmd_core_num;
    uint16_t submodule_main_addr;
    uint16_t submodule_dec400_addr;
    uint16_t submodule_MMU_addr;
    uint16_t submodule_MMUWrite_addr;
    uint16_t submodule_axife_addr;
    uint16_t config_status_cmdbuf_id;
    uint32_t vcmd_hw_version_id;
} ls_dec_config_param;

typedef struct ls_dec_exchange_param {
    uint64_t executing_time;
    uint16_t module_type;
    uint16_t cmdbuf_size;
    uint16_t priority;
    uint16_t cmdbuf_id;
    uint16_t core_id;
    uint16_t core_mask;
} ls_dec_exchange_param;

typedef struct ls_enc_cmdbuf_mem_param {
    uint64_t cmd_virt_addr;
    uint64_t cmd_phy_addr;
    uint64_t cmd_hw_addr;
    uint32_t cmd_total_size;
    uint16_t cmd_unit_size;
    uint16_t _pad0;
    uint64_t status_virt_addr;
    uint64_t status_phy_addr;
    uint64_t status_hw_addr;
    uint32_t status_total_size;
    uint16_t status_unit_size;
    uint16_t _pad1;
    uint64_t base_ddr_addr;
    uint64_t reg_virt_addr;
    uint64_t reg_phy_addr;
    uint64_t reg_hw_addr;
    uint32_t reg_total_size;
    uint32_t reg_unit_size;
} ls_enc_cmdbuf_mem_param;

typedef struct ls_enc_config_param {
    uint16_t module_type;
    uint16_t vcmd_core_num;
    uint16_t submodule_main_addr;
    uint16_t status_main_addr;
    uint16_t submodule_dec400_addr;
    uint16_t status_dec400_addr;
    uint16_t submodule_L2Cache_addr;
    uint16_t status_L2Cache_addr;
    uint16_t submodule_MMU_addr[2];
    uint16_t status_MMU_addr[2];
    uint16_t submodule_axife_addr[2];
    uint16_t status_axife_addr[2];
    uint16_t submodule_ufbc_addr;
    uint16_t status_ufbc_addr;
    uint32_t vcmd_hw_version_id;
    uint32_t vcmd_priority[4];
} ls_enc_config_param;

typedef struct ls_enc_exchange_param {
    uint32_t interrupt_ctrl;
    uint16_t module_type;
    uint16_t cmdbuf_size;
    uint16_t priority;
    uint16_t cmdbuf_id;
    uint16_t core_id;
    uint16_t core_mask;
    uint16_t has_end_cmd;
} ls_enc_exchange_param;

static inline uint32_t v_r32(const ls_vpu_state *v, uint32_t off) {
    return v->env.r32(v->env.mmio_base + off);
}
static inline void v_w32(const ls_vpu_state *v, uint32_t off, uint32_t val) {
    v->env.w32(v->env.mmio_base + off, val);
}

/* Exact port of hantro_vcmd.c:3698-3751 / vcx_vcmd_driver.c:2204-2260 (reduce_xor + get_addr_2k).
 * Operates in 256-byte (2048-bit = "2k") stripe units (base_2k = reserve_bus >> 8) so all 12
 * addresses hit all 6 MHB partitions x 2 channels while landing strictly inside
 * [reserve_bus, reserve_bus + 64 KiB) with zero 32-bit shift truncation. */
#define VPU_GET_BITS(val, start, end) \
    (((uint64_t)(val) >> (start)) & ((1ULL << ((end) - (start) + 1u)) - 1ULL))

static uint32_t vpu_reduce_xor(uint32_t x) {
    uint32_t ret = 0u;
    for (uint32_t i = 0u; i < 32u; i++) {
        ret ^= (x & 1u);
        x >>= 1;
    }
    return ret;
}

void ls_vpu_compute_reserve_offsets(uint64_t reserve_bus, uint32_t mhb_num, uint64_t out[12]) {
    uint32_t ch_num      = (mhb_num == 6u || mhb_num == 3u || mhb_num == 4u || mhb_num == 1u) ? mhb_num : 6u;
    uint32_t ch_mask     = (ch_num == 6u || ch_num == 3u) ? 0x550204u : 0x010204u;
    uint32_t set_mask_0  = (ch_num == 6u || ch_num == 3u) ? 0x200802u : 0x10u;
    uint32_t set_mask_1  = (ch_num == 6u || ch_num == 3u) ? 0x401004u : 0x20u;
    uint32_t set_mask_10 = 0xaaaau;
    uint64_t base_2k     = reserve_bus >> 8;
    uint32_t idx         = 0u;

    for (uint32_t aim_ptn = 0u; aim_ptn < 6u; aim_ptn++) {
        for (uint32_t aim_ch = 0u; aim_ch < 2u; aim_ch++) {
            uint64_t found = reserve_bus + (uint64_t)idx * 256ULL;
            uint32_t want_ptn = (ch_num == 6u) ? aim_ptn : (aim_ptn % ch_num);
            for (uint32_t i = 0u; i < 0x100u; i++) {
                uint64_t addr_2k64 = base_2k + (uint64_t)i;
                uint32_t addr_2k   = (uint32_t)addr_2k64;
                uint32_t ptn;
                if (ch_num == 6u) {
                    ptn = (uint32_t)(VPU_GET_BITS(addr_2k, 1u, 7u) % 6u);
                } else if (ch_num == 3u) {
                    ptn = (uint32_t)(VPU_GET_BITS(addr_2k, 1u, 7u) % 3u);
                } else if (ch_num == 4u) {
                    uint32_t b0 = vpu_reduce_xor((uint32_t)(VPU_GET_BITS(addr_2k, 0u, 7u) & VPU_GET_BITS(ch_mask, 0u, 7u)));
                    uint32_t b1 = vpu_reduce_xor((uint32_t)(VPU_GET_BITS(addr_2k, 0u, 7u) & VPU_GET_BITS(ch_mask, 8u, 15u)));
                    ptn = (b0 << 1) | b1;
                } else {
                    ptn = 0u;
                }
                uint32_t ch = vpu_reduce_xor((uint32_t)(VPU_GET_BITS(addr_2k, 0u, 7u) & VPU_GET_BITS(ch_mask, 16u, 23u)));
                uint32_t bits_value;
                if (ch_num == 6u) {
                    bits_value = (uint32_t)(VPU_GET_BITS(addr_2k, 8u, 31u) * 22ULL + (VPU_GET_BITS(addr_2k, 1u, 7u) / 6ULL));
                } else if (ch_num == 3u) {
                    bits_value = (uint32_t)(VPU_GET_BITS(addr_2k, 8u, 31u) * 43ULL + (VPU_GET_BITS(addr_2k, 1u, 7u) / 3ULL));
                } else {
                    bits_value = addr_2k;
                }
                uint32_t core_id = vpu_reduce_xor(bits_value & set_mask_0) ^ vpu_reduce_xor(addr_2k & set_mask_10);
                uint32_t req_id  = vpu_reduce_xor(bits_value & set_mask_1);
                if (core_id == 0u && req_id == 0u && want_ptn == ptn && aim_ch == ch) {
                    uint64_t candidate = addr_2k64 << 8;
                    if (candidate >= reserve_bus && candidate + 256ULL <= reserve_bus + 65536ULL) {
                        found = candidate;
                    }
                    break;
                }
            }
            out[idx++] = found;
        }
    }
}

/* Opcode-checked VCMD cmdbuf patcher for both VC9000D and VC9000E:
 *   - cb[18..65]: 12x 0xb02e0800 (RREG 46 dw @ 0x800) -> 12-bank MHB flush reserve_offsets[0..11]
 *   - cb[66..69]: 0xb0010068 (RREG 1 dw @ 0x68)       -> exec_id_dst (legacy cb[18] fallback)
 *   - tail RREG : 0xb01b0000 (RREG 27 dw @ 0x000)     -> tail_reg_dst
 *   - tail JMP  : RDY=0, IE=1, cmdbuf_id=id
 * Grounding: hantro_vcmd.c:2151-2152,2236-2278 & vcx_vcmd_driver.c:962-992,2003-2004
 *            + live pre-patch VC9000D (874 dw) & VC9000E (606 dw) captures. */
static void vcmd_patch_rreg_and_jmp(uint32_t *cb, uint32_t nwords, uint16_t id,
                                    const uint64_t reserve_offsets[12],
                                    uint64_t exec_id_dst, uint64_t tail_reg_dst) {
    if (nwords >= 70u && reserve_offsets) {
        for (uint32_t i = 0u; i < 12u; i++) {
            uint32_t off = 18u + i * 4u;
            if (cb[off] == VCMD_RREG_MHB_FLUSH_OP) {
                cb[off + 1u] = (uint32_t)(reserve_offsets[i] & 0xffffffffULL);
                cb[off + 2u] = (uint32_t)(reserve_offsets[i] >> 32);
            }
        }
    }
    if (nwords >= 70u && cb[66u] == VCMD_RREG_EXEC_ID_OP) {
        cb[66u + 1u] = (uint32_t)(exec_id_dst & 0xffffffffULL);
        cb[66u + 2u] = (uint32_t)(exec_id_dst >> 32);
    } else if (nwords >= 24u && cb[18u] == VCMD_RREG_EXEC_ID_OP) {
        cb[18u + 1u] = (uint32_t)(exec_id_dst & 0xffffffffULL);
        cb[18u + 2u] = (uint32_t)(exec_id_dst >> 32);
    }
    if (nwords >= 10u && (cb[nwords - 4u] & 0xf8000000u) == VCMD_OPCODE_JMP &&
        cb[nwords - 10u] == VCMD_RREG_ALL_REGS_OP) {
        cb[nwords - 9u] = (uint32_t)(tail_reg_dst & 0xffffffffULL);
        cb[nwords - 8u] = (uint32_t)(tail_reg_dst >> 32);
    } else if (nwords >= 8u && (cb[nwords - 2u] & 0xf8000000u) == VCMD_OPCODE_END &&
               cb[nwords - 8u] == VCMD_RREG_ALL_REGS_OP) {
        cb[nwords - 7u] = (uint32_t)(tail_reg_dst & 0xffffffffULL);
        cb[nwords - 6u] = (uint32_t)(tail_reg_dst >> 32);
    }
    if (nwords >= 4u && (cb[nwords - 4u] & 0xf8000000u) == VCMD_OPCODE_JMP) {
        cb[nwords - 4u] = (cb[nwords - 4u] & ~(1u << 26)) | VCMD_JMP_IE_1;
        cb[nwords - 3u] = 0u;
        cb[nwords - 2u] = 0u;
        cb[nwords - 1u] = id;
    }
}

/* Exact port of hantro_vcmd.c:5689-5725 (vcmd_reset_asic): reset core, clear regs, enable APB arbiter */
static void vcmd_reset_core(const ls_vpu_state *v, uint32_t vcmd_off) {
    v_w32(v, vcmd_off + VCMD_REG_IRQ_EN, 0x0000u);
    v_w32(v, vcmd_off + VCMD_REG_CTRL, 0x0004u); /* RESET_CORE */
    uint32_t st = v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS);
    v_w32(v, vcmd_off + VCMD_REG_IRQ_STATUS, st);
    v_w32(v, vcmd_off + VCMD_REG_EXE_COUNT, 0x0000u);
    for (uint32_t off = VCMD_REG_CTRL; off < 0x70u; off += 4u) {
        v_w32(v, vcmd_off + off, 0x0000u);
    }
    v_w32(v, vcmd_off + VCMD_REG_IRQ_EN, 0xffffffffu);
    v_w32(v, vcmd_off + VCMD_REG_EXT_INT_GATE, 0xffffffffu);
    v_w32(v, vcmd_off + VCMD_REG_ARB, 0x0u);
    v_w32(v, vcmd_off + VCMD_REG_ARBITER_CFG, VCMD_ARBITER_PARAMS_VAL);
    if (v->env.udelay) v->env.udelay(50);
}

void ls_vpu_reinit_hw(ls_vpu_state *v) {
    if (!v || !v->inited || !v->env.mmio_base) return;
    if (v->dec_core_num > 0 && v->dec_mmio_off) {
        v_w32(v, v->dec_mmio_off + 0x400u + 0x2cu, 0x0u);
        v_w32(v, v->dec_mmio_off + 0x400u + 0x28u, 0x2u);
        vcmd_reset_core(v, v->dec_mmio_off);
    }
    for (uint32_t i = 0; i < v->enc_core_num && i < 2u; i++) {
        if (v->enc_mmio_off[i]) {
            v_w32(v, v->enc_mmio_off[i] + 0x1000u + 0x2cu, 0x0u);
            v_w32(v, v->enc_mmio_off[i] + 0x1000u + 0x28u, 0x2u);
            vcmd_reset_core(v, v->enc_mmio_off[i]);
        }
    }
}

/* Execute one VCMD command buffer synchronously on `vcmd_off` with polling (no IRQ needed).
 * Matches hantro_vcmd.c:4118-4285 (vcmd_start). On timeout or BUSERR|TIMEOUT|CMDERR, resets
 * the VCMD core cleanly back to IDLE and reports via env.log_err. */
static int vcmd_exec_sync(const ls_vpu_state *v, const char *tag, uint32_t vcmd_off,
                          uint32_t axife_off, uint64_t cmd_bus_addr, uint32_t cmd_size,
                          uint32_t cmdbuf_id, uint32_t timeout_ms,
                          uint32_t *irq_status_out) {
    /* Ensure VCMD is in clean IDLE state before launching */
    uint32_t st = v_r32(v, vcmd_off + VCMD_REG_WORK_STATE) & 0x7u;
    if (st != 0u) {
        /* Stop / abort previous PEND state cleanly */
        v_w32(v, vcmd_off + VCMD_REG_CTRL, 0x20u); /* START=0, MASTER_OUT_CLK_GATE_DISABLE=1 */
        for (uint32_t i = 0; i < 100u; i++) {
            if ((v_r32(v, vcmd_off + VCMD_REG_WORK_STATE) & 0x7u) == 0u) break;
            if (v->env.udelay) v->env.udelay(10);
        }
    }

    __sync_synchronize();

    /* Program VCMD registers (hantro_vcmd.c:4234-4283) */
    v_w32(v, vcmd_off + VCMD_REG_EXEC_ID, cmdbuf_id);
    v_w32(v, vcmd_off + VCMD_REG_IRQ_STATUS, v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS));
    v_w32(v, vcmd_off + VCMD_REG_CTRL, 0x20u);           /* MASTER_OUT_CLK_GATE_DISABLE=1, START=0 */
    v_w32(v, vcmd_off + VCMD_REG_IRQ_EN, 0x00dfu);       /* JMPP|JMPD|ABORT|CMDERR|TIMEOUT|BUSERR|ENDCMD */
    v_w32(v, vcmd_off + VCMD_REG_TIMEOUT, 0x9dcd6500u);  /* TIMEOUT_EN=1, 500M cycles */
    v_w32(v, vcmd_off + VCMD_REG_CMD_ADDR_LO, (uint32_t)(cmd_bus_addr & 0xffffffffULL));
    v_w32(v, vcmd_off + VCMD_REG_CMD_ADDR_HI, (uint32_t)(cmd_bus_addr >> 32));
    v_w32(v, vcmd_off + VCMD_REG_CMD_LEN, (cmd_size + 7u) / 8u);
    v_w32(v, vcmd_off + VCMD_REG_AXI_CFG, 0x00100000u);  /* MAX_BURST_LEN=16 */
    v_w32(v, vcmd_off + VCMD_REG_RDY_COUNT, 1u);
    v_w32(v, vcmd_off + VCMD_REG_EXT_INT_GATE, 0xffffffffu); /* do not interrupt CPU */
    v_w32(v, vcmd_off + VCMD_REG_EXE_COUNT, 0u);

    /* Trigger execution */
    v_w32(v, vcmd_off + VCMD_REG_CTRL, 0x21u);           /* MASTER_OUT_CLK_GATE_DISABLE=1, START=1 */

    /* 1.3.37 3-stage adaptive wait (zero HW/IRQ changes; matches lsdrm_wait_fence_deadline):
     *   Stage 1 (0..200 us):    20 x udelay(10)       — covers init cmdbufs & tiny slices
     *   Stage 2 (0.2..40 ms):   clock_delay_until(200) — 0% CPU spin, ~200 us wakeup (eliminates IOSleep(1) 1.5-3.4 ms cliff)
     *   Stage 3 (>40 ms):       IOSleep(1) to deadline — zero overhead on abnormal/hang waits */
    uint32_t irq = 0;
    for (uint32_t i = 0; i < 20u; i++) {
        irq = v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS);
        if (irq != 0u) {
            if (v->env.note_wait_stage) v->env.note_wait_stage(0);
            break;
        }
        if (v->env.udelay) v->env.udelay(10);
    }
    if (irq == 0u) {
        irq = v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS);
        if (irq != 0u && v->env.note_wait_stage) v->env.note_wait_stage(0);
    }
    if (irq == 0u && timeout_ms > 0u) {
        int fastwait = (!v->env.fastwait_enabled || *v->env.fastwait_enabled != 0) &&
                       (v->env.usleep_subms != NULL);
        if (v->env.now_ns) {
            uint64_t t0       = v->env.now_ns();
            uint64_t deadline = t0 + (uint64_t)timeout_ms * 1000000ULL;
            if (fastwait) {
                uint64_t us_end = t0 + 40000000ULL; /* 40 ms covers 1080p/4K/8K frames */
                if (us_end > deadline) us_end = deadline;
                for (;;) {
                    uint64_t now = v->env.now_ns();
                    if (now >= us_end) break;
                    uint64_t rem_us = (us_end - now) / 1000ULL;
                    uint32_t step_us = (rem_us > 200ULL) ? 200u : (rem_us > 0ULL ? (uint32_t)rem_us : 1u);
                    v->env.usleep_subms(step_us);
                    irq = v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS);
                    if (irq != 0u) {
                        if (v->env.note_wait_stage) v->env.note_wait_stage(1);
                        break;
                    }
                }
            }
            while (irq == 0u && v->env.now_ns() < deadline) {
                if (v->env.msleep) v->env.msleep(1);
                else if (v->env.udelay) v->env.udelay(1000);
                irq = v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS);
                if (irq != 0u) {
                    if (v->env.note_wait_stage) v->env.note_wait_stage(2);
                    break;
                }
            }
        } else {
            for (uint32_t ms = 0; irq == 0u && ms < timeout_ms; ms++) {
                if (v->env.msleep) v->env.msleep(1);
                else if (v->env.udelay) v->env.udelay(1000);
                irq = v_r32(v, vcmd_off + VCMD_REG_IRQ_STATUS);
                if (irq != 0u && v->env.note_wait_stage) v->env.note_wait_stage(2);
            }
        }
    }

    /* Acknowledge IRQ and return VCMD to IDLE */
    if (irq != 0u) {
        v_w32(v, vcmd_off + VCMD_REG_IRQ_STATUS, irq);
    }
    v_w32(v, vcmd_off + VCMD_REG_CTRL, 0x20u); /* clear START_TRIGGER -> IDLE */
    __sync_synchronize();

    if (irq_status_out) *irq_status_out = irq;
    int rc = 0;
    if (irq == 0u) rc = -ETIMEDOUT;
    else if (irq & 0x0eu) rc = -EINVAL; /* BUSERR | TIMEOUT | CMDERR */
    if (rc != 0) {
        if (axife_off != 0u) {
            v_w32(v, vcmd_off + axife_off + 0x2cu, 0x0u);
            v_w32(v, vcmd_off + axife_off + 0x28u, 0x2u);
        }
        vcmd_reset_core(v, vcmd_off);
        if (v->env.log_err) {
            v->env.log_err(tag ? tag : "vcmd", vcmd_off, cmdbuf_id, irq, rc);
        }
    }
    return rc;
}

int ls_vpu_init(ls_vpu_state *v, const ls_vpu_env *env) {
    if (!v || !env || !env->mmio_base || !env->vram_cpu_base || !env->r32 || !env->w32) return -EINVAL;
    memset(v, 0, sizeof(*v));
    v->env = *env;

    /* 1. Probe VC9000D decoder cores (0x50000, 0x58000) — subsys_cfg.h:57-58 */
    static const uint32_t kDecBases[2] = { 0x50000u, 0x58000u };
    for (int i = 0; i < 2; i++) {
        uint32_t id = v_r32(v, kDecBases[i] + VCMD_REG_HW_ID);
        if (((id >> 16) & 0xffffu) == VCMD_HW_ID_PREFIX) {
            v->dec_mmio_off  = kDecBases[i];
            v->dec_vcmd_hwid = id;
            v->dec_core_num  = 1u;
            break;
        }
    }

    /* 2. Probe VC9000E encoder + cutree cores (0x60000, 0x62000) — vcx_vcmd_cfg.h:91,106 */
    static const uint32_t kEncBases[2] = { 0x60000u, 0x62000u };
    for (int i = 0; i < 2; i++) {
        uint32_t id = v_r32(v, kEncBases[i] + VCMD_REG_HW_ID);
        if (((id >> 16) & 0xffffu) == VCMD_HW_ID_PREFIX) {
            v->enc_mmio_off[i]  = kEncBases[i];
            v->enc_vcmd_hwid[i] = id;
            v->enc_core_num++;
        }
    }

    /* 3. Initialize VC9000D decoder core & dump main registers into status_pool[0] + 0x400 */
    if (v->dec_core_num > 0 && env->dec_vram_off != 0) {
        /* Enable AXIFE non-secure mode (hantro_axife.c:67-70) + reset VCMD & enable APB arbiter */
        v_w32(v, v->dec_mmio_off + 0x400u + 0x2cu, 0x0u);
        v_w32(v, v->dec_mmio_off + 0x400u + 0x28u, 0x2u);
        vcmd_reset_core(v, v->dec_mmio_off);

        uint8_t *pool_cpu = env->vram_cpu_base + env->dec_vram_off;
        memset(pool_cpu, 0, LS_VPU_DEC_TOTAL_POOL_SIZE);
        uint64_t pool_bus   = env->bypass_start + env->dec_vram_off;
        uint64_t status_bus = pool_bus + LS_VPU_CMDBUF_POOL_SIZE + 0x400u; /* + submodule_main_addr/2 */
        uint64_t reg_bus    = pool_bus + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        ls_vpu_compute_reserve_offsets(reg_bus + VCMD_DEC_RESERVE_OFF, env->mhb_num, v->dec_reserve_offsets);

        /* Build init cmdbuf[0] (exact match to hantro_vcmd.c:4329-4390) */
        uint32_t *cb = (uint32_t *)pool_cpu;
        /* [0..3] RREG 1 dword executing_cmdbuf_id -> reg_bus + 27*4 */
        uint64_t exec_id_dst = reg_bus + (VCMD_EXEC_CMDBUF_ID_REG + 1u) * 4u;
        cb[0]  = VCMD_OPCODE_RREG | (1u << 16) | (VCMD_EXEC_CMDBUF_ID_REG * 4u);
        cb[1]  = (uint32_t)(exec_id_dst & 0xffffffffULL);
        cb[2]  = (uint32_t)(exec_id_dst >> 32);
        cb[3]  = 0u;
        /* [4..7] RREG 768 dwords from HW_VCD (0x800) -> status_bus */
        cb[4]  = VCMD_OPCODE_RREG | (VCMD_DEC_MAX_REG_COUNT << 16) | 0x800u;
        cb[5]  = (uint32_t)(status_bus & 0xffffffffULL);
        cb[6]  = (uint32_t)(status_bus >> 32);
        cb[7]  = 0u;
        /* [8..11] RREG 27 dwords from VCMD (0x000) -> reg_bus */
        cb[8]  = VCMD_OPCODE_RREG | (27u << 16) | 0x0u;
        cb[9]  = (uint32_t)(reg_bus & 0xffffffffULL);
        cb[10] = (uint32_t)(reg_bus >> 32);
        cb[11] = 0u;
        /* [12..15] JMP RDY=0 IE=1 cmdbuf_id=0 */
        cb[12] = VCMD_OPCODE_JMP | VCMD_JMP_IE_1;
        cb[13] = 0u;
        cb[14] = 0u;
        cb[15] = 0u;

        v->dec_slots[0].used = 1; /* slot 0 reserved for config_status_cmdbuf_id */
        vcmd_exec_sync(v, "dec_init", v->dec_mmio_off, 0x400u, pool_bus, 16u * 4u, 0u, 200u, &v->dec_init_irq);
        const volatile uint32_t *st_regs = (const volatile uint32_t *)(pool_cpu + LS_VPU_CMDBUF_POOL_SIZE + 0x400u);
        v->dec_asic_id = st_regs[0];
    }

    /* 4. Initialize VC9000E encoder + cutree cores & dump main registers into reg_pool[core] */
    if (v->enc_core_num > 0 && env->enc_vram_off != 0) {
        uint8_t *pool_cpu = env->vram_cpu_base + env->enc_vram_off;
        memset(pool_cpu, 0, LS_VPU_ENC_TOTAL_POOL_SIZE);
        uint64_t pool_bus = env->bypass_start + env->enc_vram_off;
        uint64_t regs_bus = pool_bus + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        ls_vpu_compute_reserve_offsets(regs_bus + VCMD_ENC_RESERVE_OFF, env->mhb_num, v->enc_reserve_offsets);

        for (int c = 0; c < 2; c++) {
            if (!v->enc_mmio_off[c]) continue;
            /* Enable AXIFE0 non-secure mode (+0x1000) + reset VCMD & enable APB arbiter */
            v_w32(v, v->enc_mmio_off[c] + 0x1000u + 0x2cu, 0x0u);
            v_w32(v, v->enc_mmio_off[c] + 0x1000u + 0x28u, 0x2u);
            vcmd_reset_core(v, v->enc_mmio_off[c]);

            uint64_t dst = regs_bus + (uint64_t)c * LS_VPU_ENC_REG_UNIT_SIZE;
            uint32_t *cb = (uint32_t *)pool_cpu;
            /* Exact match to vcx_vcmd_driver.c:2434-2460 */
            /* RREG 1 dword reg26 -> dst + 0 */
            cb[0]  = VCMD_OPCODE_RREG | (1u << 16) | (VCMD_EXEC_CMDBUF_ID_REG * 4u);
            cb[1]  = (uint32_t)(dst & 0xffffffffULL);
            cb[2]  = (uint32_t)(dst >> 32);
            cb[3]  = 0u;
            dst += 4u;
            /* RREG 512 dwords MAIN (0x800) -> dst */
            cb[4]  = VCMD_OPCODE_RREG | (VCMD_ENC_MAX_REG_COUNT << 16) | 0x800u;
            cb[5]  = (uint32_t)(dst & 0xffffffffULL);
            cb[6]  = (uint32_t)(dst >> 32);
            cb[7]  = 0u;
            dst += VCMD_ENC_MAX_REG_COUNT * 4u;
            /* RREG 1 dword AXIFE0 (0x1000) -> dst */
            cb[8]  = VCMD_OPCODE_RREG | (1u << 16) | 0x1000u;
            cb[9]  = (uint32_t)(dst & 0xffffffffULL);
            cb[10] = (uint32_t)(dst >> 32);
            cb[11] = 0u;
            dst += 4u;
            /* RREG 27 dwords VCMD (0x000) -> dst */
            cb[12] = VCMD_OPCODE_RREG | (27u << 16) | 0x0u;
            cb[13] = (uint32_t)(dst & 0xffffffffULL);
            cb[14] = (uint32_t)(dst >> 32);
            cb[15] = 0u;
            /* OPCODE_END */
            cb[16] = VCMD_OPCODE_END;
            cb[17] = 0u;

            vcmd_exec_sync(v, "enc_init", v->enc_mmio_off[c], 0x1000u, pool_bus, 18u * 4u, 0u, 200u, &v->enc_init_irq[c]);
            const volatile uint32_t *er = (const volatile uint32_t *)(pool_cpu + LS_VPU_CMDBUF_POOL_SIZE * 2u + (uint64_t)c * LS_VPU_ENC_REG_UNIT_SIZE);
            v->enc_asic_id[c] = er[1]; /* [0]=exec_id, [1]=MAIN reg0 HWID */
        }
        v->enc_slots[0].used = 1;
    }

    v->inited = 1;
    return 0;
}

int ls_vpu_is_dec_cmd(uint32_t gf_cmd) {
    return (gf_cmd >= LS_VCMD_DEC_GET_CMDBUF_PARAM && gf_cmd <= LS_VCMD_DEC_POLLING_CMDBUF);
}

int ls_vpu_is_enc_cmd(uint32_t gf_cmd) {
    return (gf_cmd >= LS_VCMD_ENC_GET_CMDBUF_PARAM && gf_cmd <= LS_VCMD_ENC_GET_MMU_ENABLE);
}

int ls_vpu_is_vcmd_cmd(uint32_t gf_cmd) {
    return ls_vpu_is_dec_cmd(gf_cmd) || ls_vpu_is_enc_cmd(gf_cmd);
}

static int alloc_slot(ls_vpu_slot *slots, uint64_t owner_id, uint16_t core_id, uint16_t *id_out) {
    for (uint32_t i = 1; i < LS_VPU_MAX_SLOTS; i++) {
        if (!slots[i].used) {
            slots[i].used       = 1;
            slots[i].done       = 0;
            slots[i].core_id    = core_id;
            slots[i].irq_status = 0;
            slots[i].owner_id   = owner_id;
            *id_out = (uint16_t)i;
            return 0;
        }
    }
    return -ENOMEM;
}

int ls_vpu_ioctl_ex(ls_vpu_state *v, uint32_t gf_cmd, void *data,
                    uint64_t owner_id, const ls_vpu_mmu_info *mmu) {
    if (!v || !v->inited || !data) return -ENODEV;

    switch (gf_cmd) {
    /* ==================== VC9000D Decoder VCMD (0x25..0x2b) ==================== */
    case LS_VCMD_DEC_GET_CMDBUF_PARAM: {
        if (!v->dec_core_num || !v->env.dec_vram_off) return -ENODEV;
        ls_dec_cmdbuf_mem_param *p = (ls_dec_cmdbuf_mem_param *)data;
        memset(p, 0, sizeof(*p));
        uint64_t pool_bus = v->env.bypass_start + v->env.dec_vram_off;
        p->phy_cmdbuf_addr          = pool_bus;
        p->cmdbuf_total_size        = LS_VPU_CMDBUF_POOL_SIZE;
        p->cmdbuf_unit_size         = LS_VPU_CMDBUF_UNIT_SIZE;
        p->phy_status_cmdbuf_addr   = pool_bus + LS_VPU_CMDBUF_POOL_SIZE;
        p->status_cmdbuf_total_size = LS_VPU_CMDBUF_POOL_SIZE;
        p->status_cmdbuf_unit_size  = LS_VPU_CMDBUF_UNIT_SIZE;
        p->base_ddr_addr            = 0; /* phy - base_ddr == bypass_va directly! */
        return 0;
    }
    case LS_VCMD_DEC_GET_VCMD_PARAM: {
        ls_dec_config_param *p = (ls_dec_config_param *)data;
        uint16_t mt = p->module_type;
        memset(p, 0, sizeof(*p));
        p->module_type = mt;
        /* module_type: 2 = VCD (VC9000D) */
        if (mt == 2u && v->dec_core_num > 0) {
            p->vcmd_core_num           = (uint16_t)v->dec_core_num;
            p->submodule_main_addr     = 0x800u;
            p->submodule_dec400_addr   = 0xffffu;
            p->submodule_MMU_addr      = 0xffffu;
            p->submodule_MMUWrite_addr = 0xffffu;
            p->submodule_axife_addr    = 0x400u;
            p->config_status_cmdbuf_id = 0u;
            p->vcmd_hw_version_id      = v->dec_vcmd_hwid;
        }
        return 0;
    }
    case LS_VCMD_DEC_RESERVE_CMDBUF: {
        if (!v->dec_core_num) return -ENODEV;
        ls_dec_exchange_param *p = (ls_dec_exchange_param *)data;
        uint16_t id = 0;
        int rc = alloc_slot(v->dec_slots, owner_id, 0u, &id);
        if (rc != 0) return rc;
        p->cmdbuf_id   = id;
        p->cmdbuf_size = LS_VPU_CMDBUF_UNIT_SIZE;
        p->core_id     = 0u;
        return 0;
    }
    case LS_VCMD_DEC_LINK_RUN_CMDBUF: {
        if (!v->dec_core_num) return -ENODEV;
        ls_dec_exchange_param *p = (ls_dec_exchange_param *)data;
        uint16_t id = p->cmdbuf_id;
        if (id == 0 || id >= LS_VPU_MAX_SLOTS || !v->dec_slots[id].used) return -EINVAL;
        if (p->cmdbuf_size < 16u || p->cmdbuf_size > LS_VPU_CMDBUF_UNIT_SIZE) return -EINVAL;

        uint64_t pool_bus = v->env.bypass_start + v->env.dec_vram_off;
        uint64_t reg_bus  = pool_bus + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        uint64_t cb_bus   = pool_bus + (uint64_t)id * LS_VPU_CMDBUF_UNIT_SIZE;
        uint32_t *cb      = (uint32_t *)(v->env.vram_cpu_base + v->env.dec_vram_off + (uint64_t)id * LS_VPU_CMDBUF_UNIT_SIZE);
        uint32_t nwords   = p->cmdbuf_size / 4u;

        /* Fill GPU MMU indicator (proc_id + L0 page table >> 9) + end fence (hantro_vcmd.c:2148) */
        if (nwords >= 24u) {
            int proc_id = 1;
            uint32_t l0_shr9 = 0;
            int has_mmu = 0;
            if (mmu) {
                if (mmu->valid) {
                    proc_id = mmu->proc_id;
                    l0_shr9 = mmu->l0_off_shr9;
                    has_mmu = 1;
                }
            } else if (v->env.get_vm_mmu &&
                       v->env.get_vm_mmu(v->env.vm_ctx, owner_id, &proc_id, &l0_shr9) == 0) {
                has_mmu = 1;
            }
            if (has_mmu) {
                uint32_t *cb_ptr = cb;
                uint64_t fence_bus = reg_bus + 4096u;
                ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds(&cb_ptr, p->cmdbuf_size,
                                                              proc_id, l0_shr9,
                                                              fence_bus, ++v->dec_fence_seq);
            }
        }

        /* Patch 12-bank MHB flush (cb[18..65]), exec_id RREG (cb[66]), tail RREG (cb[nwords-10]), and JMP */
        {
            uint64_t exec_id_dst = reg_bus + (VCMD_EXEC_CMDBUF_ID_REG + 1u) * 4u;
            vcmd_patch_rreg_and_jmp(cb, nwords, id, v->dec_reserve_offsets, exec_id_dst, reg_bus);
        }

        uint32_t irq = 0;
        int rc = vcmd_exec_sync(v, "dec", v->dec_mmio_off, 0x400u, cb_bus, p->cmdbuf_size, id, 2000u, &irq);
        v->dec_slots[id].done       = 1;
        v->dec_slots[id].irq_status = irq;
        p->core_id = 0u;
        if (rc == 0) v->dec_jobs++;
        else v->dec_err_resets++;
        return rc;
    }
    case LS_VCMD_DEC_WAIT_CMDBUF:
    case LS_VCMD_DEC_POLLING_CMDBUF: {
        uint16_t *pid = (uint16_t *)data;
        uint16_t id = *pid;
        if (id == 0xffffu) {
            for (uint32_t i = 1; i < LS_VPU_MAX_SLOTS; i++) {
                if (v->dec_slots[i].used && v->dec_slots[i].owner_id == owner_id && v->dec_slots[i].done) {
                    *pid = (uint16_t)i;
                    return 0;
                }
            }
            return -ENOENT;
        }
        if (id >= LS_VPU_MAX_SLOTS || !v->dec_slots[id].used) return -EINVAL;
        return 0;
    }
    case LS_VCMD_DEC_RELEASE_CMDBUF: {
        uint16_t id = *(uint16_t *)data;
        if (id == 0 || id >= LS_VPU_MAX_SLOTS) return -EINVAL;
        v->dec_slots[id].used = 0;
        v->dec_slots[id].done = 0;
        return 0;
    }

    /* ==================== VC9000E Encoder VCMD (0x40..0x48) ==================== */
    case LS_VCMD_ENC_GET_VCMD_ENABLE: {
        *(uint32_t *)data = (v->enc_core_num > 0) ? 1u : 0u;
        return 0;
    }
    case LS_VCMD_ENC_GET_MMU_ENABLE: {
        *(uint32_t *)data = 0u;
        return 0;
    }
    case LS_VCMD_ENC_GET_CMDBUF_PARAM: {
        if (!v->enc_core_num || !v->env.enc_vram_off) return -ENODEV;
        ls_enc_cmdbuf_mem_param *p = (ls_enc_cmdbuf_mem_param *)data;
        memset(p, 0, sizeof(*p));
        uint64_t pool_bus = v->env.bypass_start + v->env.enc_vram_off;
        p->cmd_phy_addr      = pool_bus;
        p->cmd_hw_addr       = pool_bus;
        p->cmd_total_size    = LS_VPU_CMDBUF_POOL_SIZE;
        p->cmd_unit_size     = LS_VPU_CMDBUF_UNIT_SIZE;
        p->status_phy_addr   = pool_bus + LS_VPU_CMDBUF_POOL_SIZE;
        p->status_hw_addr    = pool_bus + LS_VPU_CMDBUF_POOL_SIZE;
        p->status_total_size = LS_VPU_CMDBUF_POOL_SIZE;
        p->status_unit_size  = LS_VPU_CMDBUF_UNIT_SIZE;
        p->base_ddr_addr     = 0;
        p->reg_phy_addr      = pool_bus + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        p->reg_hw_addr       = pool_bus + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        p->reg_total_size    = LS_VPU_ENC_REGS_SIZE;
        p->reg_unit_size     = LS_VPU_ENC_REG_UNIT_SIZE;
        return 0;
    }
    case LS_VCMD_ENC_GET_VCMD_PARAM: {
        ls_enc_config_param *p = (ls_enc_config_param *)data;
        uint16_t mt = p->module_type;
        memset(p, 0, sizeof(*p));
        p->module_type = mt;
        /* module_type: 0=VCE (venc0), 1=CUTREE (cutree) */
        if (mt < 2u && v->enc_mmio_off[mt] != 0) {
            p->vcmd_core_num          = 1u;
            p->submodule_main_addr    = 0x800u;
            p->status_main_addr       = 4u; /* after 1-dword exec_id */
            p->submodule_dec400_addr  = 0xffffu;
            p->submodule_L2Cache_addr = 0xffffu;
            p->submodule_MMU_addr[0]  = 0xffffu;
            p->submodule_MMU_addr[1]  = 0xffffu;
            p->submodule_axife_addr[0]= 0x1000u;
            p->status_axife_addr[0]   = 4u + VCMD_ENC_MAX_REG_COUNT * 4u;
            p->submodule_axife_addr[1]= 0xffffu;
            p->submodule_ufbc_addr    = 0xffffu;
            p->vcmd_hw_version_id     = v->enc_vcmd_hwid[mt];
        }
        return 0;
    }
    case LS_VCMD_ENC_RESERVE_CMDBUF: {
        if (!v->enc_core_num) return -ENODEV;
        ls_enc_exchange_param *p = (ls_enc_exchange_param *)data;
        uint16_t core = (p->module_type < 2u && v->enc_mmio_off[p->module_type]) ? p->module_type : 0u;
        uint16_t id = 0;
        int rc = alloc_slot(v->enc_slots, owner_id, core, &id);
        if (rc != 0) return rc;
        p->cmdbuf_id   = id;
        p->cmdbuf_size = LS_VPU_CMDBUF_UNIT_SIZE;
        p->core_id     = core;
        return 0;
    }
    case LS_VCMD_ENC_LINK_RUN_CMDBUF: {
        if (!v->enc_core_num) return -ENODEV;
        ls_enc_exchange_param *p = (ls_enc_exchange_param *)data;
        uint16_t id = p->cmdbuf_id;
        if (id == 0 || id >= LS_VPU_MAX_SLOTS || !v->enc_slots[id].used) return -EINVAL;
        if (p->cmdbuf_size < 8u || p->cmdbuf_size > LS_VPU_CMDBUF_UNIT_SIZE) return -EINVAL;
        uint16_t core = v->enc_slots[id].core_id;
        if (core >= 2u || !v->enc_mmio_off[core]) return -ENODEV;

        uint64_t pool_bus = v->env.bypass_start + v->env.enc_vram_off;
        uint64_t reg_bus  = pool_bus + LS_VPU_CMDBUF_POOL_SIZE * 2u;
        uint64_t cb_bus   = pool_bus + (uint64_t)id * LS_VPU_CMDBUF_UNIT_SIZE;
        uint32_t *cb      = (uint32_t *)(v->env.vram_cpu_base + v->env.enc_vram_off + (uint64_t)id * LS_VPU_CMDBUF_UNIT_SIZE);
        uint32_t nwords   = p->cmdbuf_size / 4u;
        if (p->cmdbuf_size >= 96u) {
            int proc_id = 1;
            uint32_t l0_shr9 = 0;
            int has_mmu = 0;
            if (mmu) {
                if (mmu->valid) {
                    proc_id = mmu->proc_id;
                    l0_shr9 = mmu->l0_off_shr9;
                    has_mmu = 1;
                }
            } else if (v->env.get_vm_mmu &&
                       v->env.get_vm_mmu(v->env.vm_ctx, owner_id, &proc_id, &l0_shr9) == 0) {
                has_mmu = 1;
            }
            if (has_mmu) {
                uint32_t *cb_ptr = cb;
                uint64_t fence_bus = reg_bus + 4096u;
                ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds(&cb_ptr, p->cmdbuf_size,
                                                              proc_id, l0_shr9,
                                                              fence_bus, ++v->enc_fence_seq);
            }
        }
        /* Patch 12-bank MHB flush (cb[18..65]), exec_id RREG (cb[66]), tail RREG (cb[nwords-10]), and JMP.
         * Route runtime VCMD register dumps to core_reg_bus + VCMD_ENC_RT_REG_OFF (+8 KiB) so
         * reg_pool[0..1] +0x000..+0x873 init register snapshots (read by new processes) are never clobbered. */
        {
            uint64_t rt_reg_bus  = reg_bus + (uint64_t)core * LS_VPU_ENC_REG_UNIT_SIZE + VCMD_ENC_RT_REG_OFF;
            uint64_t exec_id_dst = rt_reg_bus + (VCMD_EXEC_CMDBUF_ID_REG + 1u) * 4u;
            vcmd_patch_rreg_and_jmp(cb, nwords, id, v->enc_reserve_offsets, exec_id_dst, rt_reg_bus);
        }
        uint32_t irq = 0;
        int rc = vcmd_exec_sync(v, "enc", v->enc_mmio_off[core], 0x1000u, cb_bus, p->cmdbuf_size, id, 2000u, &irq);
        v->enc_slots[id].done       = 1;
        v->enc_slots[id].irq_status = irq;
        p->core_id = core;
        if (rc == 0) v->enc_jobs++;
        else v->enc_err_resets++;
        return rc;
    }
    case LS_VCMD_ENC_WAIT_CMDBUF:
    case LS_VCMD_ENC_POLLING_CMDBUF: {
        uint16_t *pid = (uint16_t *)data;
        uint16_t id = *pid;
        if (id == 0xffffu) {
            for (uint32_t i = 1; i < LS_VPU_MAX_SLOTS; i++) {
                if (v->enc_slots[i].used && v->enc_slots[i].owner_id == owner_id && v->enc_slots[i].done) {
                    *pid = (uint16_t)i;
                    return 0;
                }
            }
            return -ENOENT;
        }
        if (id >= LS_VPU_MAX_SLOTS || !v->enc_slots[id].used) return -EINVAL;
        return 0;
    }
    case LS_VCMD_ENC_RELEASE_CMDBUF: {
        uint16_t id = *(uint16_t *)data;
        if (id == 0 || id >= LS_VPU_MAX_SLOTS) return -EINVAL;
        v->enc_slots[id].used = 0;
        v->enc_slots[id].done = 0;
        return 0;
    }
    default:
        return -EINVAL;
    }
}

int ls_vpu_ioctl(ls_vpu_state *v, uint32_t gf_cmd, void *data, uint64_t owner_id) {
    return ls_vpu_ioctl_ex(v, gf_cmd, data, owner_id, NULL);
}

void ls_vpu_cleanup_owner(ls_vpu_state *v, uint64_t owner_id) {
    if (!v || !v->inited) return;
    for (uint32_t i = 1; i < LS_VPU_MAX_SLOTS; i++) {
        if (v->dec_slots[i].used && v->dec_slots[i].owner_id == owner_id) {
            v->dec_slots[i].used = 0;
            v->dec_slots[i].done = 0;
        }
        if (v->enc_slots[i].used && v->enc_slots[i].owner_id == owner_id) {
            v->enc_slots[i].used = 0;
            v->enc_slots[i].done = 0;
        }
    }
}
