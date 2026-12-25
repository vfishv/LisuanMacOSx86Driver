/*
 * ls_hw_primitives.c - Verified pure-C hardware register & command-packet primitives for Lisuan 7G100.
 *
 * Every function cites its exact disassembly address in proprietary/{misc.dis,cmds.dis,tlb_inv.dis}
 * and is verified bit-for-bit against gf_hw_misc.o & gf_hw_cmds.o by verify_hw_primitives.c.
 */
#include "ls_hw_primitives.h"

#ifdef KERNEL
#include <string.h>
#else
#include <string.h>
#endif

static ls_hw_ops g_ops;
static uint32_t  g_tlb_seq[8];

static inline uint32_t r32(const uint8_t *base, uint32_t off) { return g_ops.mmio_r32(base + off); }
static inline void     w32(uint8_t *base, uint32_t off, uint32_t v) { g_ops.mmio_w32(base + off, v); }

void ls_hw_set_ops(const ls_hw_ops *ops) {
    if (ops) g_ops = *ops;
}

void ls_gf_reset_tlb_seq(void) {
    memset(g_tlb_seq, 0, sizeof(g_tlb_seq));
}

/* ============================================================================
 * PART 1: Hardware MMIO / MMU / MHB / RingBuffer / IRQ / PTE (misc.dis)
 * ============================================================================ */

/* misc.dis:0x0000 - clock gating registers */
void ls_gf_init_pwm_setting(uint8_t *mmio, bool enable_hw_cg, bool is_virtfn) {
    if (is_virtfn) return;
    w32(mmio, 0x10768u, enable_hw_cg ? 0x01561021u : 0u);
    w32(mmio, 0x1076cu, enable_hw_cg ? 0x00461021u : 0u);
}

/* misc.dis:0x0070 - PCIe memory controller QoS/arbitration & CG setup */
void ls_gf_pci_mem_config_init(uint8_t *mmio, bool enable_hw_cg, bool is_virtfn) {
    static const struct { uint32_t off, val; } kInit[] = {
        { 0x288000u, 0x00000025u }, { 0x288004u, 0x00000000u },
        { 0x288008u, 0x00000012u }, { 0x28800cu, 0x00000000u },
        { 0x288018u, 0x00000025u }, { 0x28801cu, 0x00000000u },
        { 0x288020u, 0x00000007u }, { 0x288024u, 0x00000040u },
        { 0x288028u, 0x00000012u }, { 0x28802cu, 0x00000000u },
        { 0x288038u, 0x00000007u }, { 0x28803cu, 0x00000040u },
        { 0x288040u, 0x00000107u }, { 0x288044u, 0x00000040u },
        { 0x288048u, 0x00000012u }, { 0x28804cu, 0x00000000u },
        { 0x288058u, 0x00000107u }, { 0x28805cu, 0x00000040u },
        { 0x288068u, 0x0000001cu }, { 0x28806cu, 0x00000000u },
        { 0x288078u, 0x00000013u }, { 0x28807cu, 0x00000040u },
        { 0x288080u, 0x00000025u }, { 0x288084u, 0x00000000u },
        { 0x288088u, 0x00000002u }, { 0x28808cu, 0x00000000u },
        { 0x288098u, 0x00000025u }, { 0x28809cu, 0x00000100u },
        { 0x010190u, 0x34fff8f2u },
    };
    for (size_t i = 0; i < sizeof(kInit) / sizeof(kInit[0]); i++) {
        w32(mmio, kInit[i].off, kInit[i].val);
    }
    ls_gf_init_pwm_setting(mmio, enable_hw_cg, is_virtfn);
}

/* misc.dis:0x0290 - MHB/CL base & MHU channel config (MHB_BASE = .data+0x524 = 0x18000) */
int ls_gf_hw_mhb_init(uint8_t *mmio, uint32_t vram_mb, uint32_t cl_base, uint32_t cl_size,
                      uint32_t mhu_disable_mask, int mhb_num, bool is_virtfn) {
    (void)vram_mb;
    w32(mmio, 0x18034u, ((cl_size << 24) & 0x07000000u) | (cl_base & 0x0007ffffu));
    if (is_virtfn) return 0;

    w32(mmio, 0x22cc08u, 0xffffffffu);
    w32(mmio, 0x22cc04u, 0xffffffffu);
    w32(mmio, 0x1803cu, 0u);

    uint32_t mode = (mhb_num == 6 || mhb_num == 3) ? 0x55u : 0x01u;
    uint32_t reg1a8 = (mode << 24) | 0x00020400u | (mhu_disable_mask & 0x3fu);
    w32(mmio, 0x101a8u, reg1a8);
    w32(mmio, 0x101acu, 0x00320032u);
    return 0;
}

/* misc.dis:0x1fa0 - RingBuffer MMIO base/size/head/tail init & enable (bit29) */
int ls_gf_init_rb_hw(int rb_index, uint8_t *mmio, bool is_virtfn,
                     uint64_t rb_va, uint64_t rb_size,
                     uint8_t **start_reg, uint8_t **size_reg,
                     uint8_t **head_reg, uint8_t **tail_reg) {
    uint32_t base_off = 0;
    bool valid = true;
    if (rb_index == 0)      base_off = is_virtfn ? 0x10030u : 0x10000u;
    else if (rb_index == 1) base_off = is_virtfn ? 0x10040u : 0x10010u;
    else if (rb_index == 2) base_off = is_virtfn ? 0x10050u : 0x10020u;
    else valid = false;

    uint8_t *r_start = NULL, *r_head = NULL, *r_tail = NULL, *r_size = NULL;
    if (valid) {
        r_start = mmio + base_off + 0x0u;
        r_head  = mmio + base_off + 0x4u;
        r_tail  = mmio + base_off + 0x8u;
        r_size  = mmio + base_off + 0xcu;
        uint32_t va_low = (uint32_t)(rb_va & 0x0fffffffu);
        g_ops.mmio_w32(r_start, va_low);
        g_ops.mmio_w32(r_size, (uint32_t)rb_size);
        g_ops.mmio_w32(r_head, 0u);
        g_ops.mmio_w32(r_tail, 0u);
        g_ops.mmio_w32(r_start, va_low | 0x20000000u);
    }
    if (start_reg) *start_reg = r_start;
    if (size_reg)  *size_reg  = r_size;
    if (head_reg)  *head_reg  = r_head;
    if (tail_reg)  *tail_reg  = r_tail;
    return 0;
}

/* misc.dis:0x21c0 - MMU_BASE (.data+0x520 = 0x20000) + 0x40 + idx*4 */
void ls_gf_set_mmu_pid_0_entry(uint8_t *mmio, int idx, uint32_t pid0_entry_start) {
    w32(mmio, 0x20040u + (uint32_t)(idx * 4), pid0_entry_start);
}

/* misc.dis:0x21f0 / 0x2220 / 0x2250 - MHB_BASE (.data+0x524 = 0x18000) + 0x20/0x24/0x30 */
void ls_gf_set_mmu_bypass_begin(uint8_t *mmio, uint32_t begin) {
    w32(mmio, 0x18020u, begin & 0x000fffffu);
}
void ls_gf_set_mmu_bypass_end(uint8_t *mmio, uint32_t end) {
    w32(mmio, 0x18024u, end & 0x000fffffu);
}
void ls_gf_mmu_bypass_inv(uint8_t *mmio) {
    w32(mmio, 0x18030u, 0x9u);
}
/* misc.dis:0x2270 - MHB_BASE (0x18000) + 0x140 */
void ls_gf_set_mhb_fb_vf(uint8_t *mmio, uint32_t fb_base, uint32_t fb_size) {
    w32(mmio, 0x18140u, (fb_base << 16) | (fb_size & 0xffffu));
}

/* misc.dis:0x2390 / 0x23d0 / 0x2420 - 3-level TLB PTE bitfield encoders */
void ls_gf_hw_init_tlb_level0_pte(uint32_t *pte, uint32_t valid, uint32_t sec,
                                  uint32_t fb_pcie, uint32_t cpu_snoop, uint32_t addr) {
    *pte = (valid & 1u) | ((sec << 1) & 2u) | ((fb_pcie << 2) & 4u) |
           ((cpu_snoop << 3) & 8u) | (*pte & 0x30u) | (addr << 6);
}
void ls_gf_hw_init_tlb_level1_pte(uint32_t *pte, uint32_t valid, uint32_t sec,
                                  uint32_t fb_pcie, uint32_t cpu_snoop, uint32_t page_block,
                                  uint32_t page_size, uint32_t addr) {
    *pte = (valid & 1u) | ((sec << 1) & 2u) | ((fb_pcie << 2) & 4u) |
           ((cpu_snoop << 3) & 8u) | ((page_block << 4) & 0x10u) |
           ((page_size << 5) & 0x20u) | (addr << 6);
}
void ls_gf_hw_init_tlb_level2_pte(uint32_t *pte, uint32_t valid, uint32_t sec,
                                  uint32_t fb_pcie, uint32_t cpu_snoop, uint32_t addr) {
    *pte = (valid & 1u) | ((sec << 1) & 2u) | ((fb_pcie << 2) & 4u) |
           ((cpu_snoop << 3) & 8u) | (addr << 4);
}

/* misc.dis:0x0440 / 0x03b0 / 0x0510 / 0x17f0 / 0x1870 / 0x18f0 - IRQ & MSI control */
void ls_gf_interrupt_enable_mask(uint8_t *mmio, uint32_t mask1, uint32_t mask2) {
    w32(mmio, 0x22f348u, 0x3u);
    w32(mmio, 0x22c028u, mask1);
    w32(mmio, 0x22c02cu, mask2);
    w32(mmio, 0x22c034u, 0u);
    w32(mmio, 0x22c038u, 0u);
    w32(mmio, 0x22c054u, 0u);
    w32(mmio, 0x22c058u, 0u);
    w32(mmio, 0x22c03cu, 0xffffffffu);
    w32(mmio, 0x22c040u, 0xffffffffu);
    w32(mmio, 0x22c00cu, r32(mmio, 0x22c00cu) | 1u);
}

void ls_gf_interrupt_enable(uint8_t *mmio, uint32_t is_virtfn) {
    uint32_t vf_mask = is_virtfn ? 0x12u : 0u;
    ls_gf_interrupt_enable_mask(mmio, 0x3c800051u, vf_mask);
}

void ls_gf_interrupt_disable(uint8_t *mmio, uint32_t is_virtfn) {
    (void)is_virtfn;
    w32(mmio, 0x22c028u, 0u);
    w32(mmio, 0x22c02cu, 0u);
    w32(mmio, 0x22c054u, 0u);
    w32(mmio, 0x22c03cu, 0xffffffffu);
    w32(mmio, 0x22c058u, 0u);
    w32(mmio, 0x22c040u, 0xffffffffu);
    w32(mmio, 0x22c00cu, r32(mmio, 0x22c00cu) & ~1u);
}

/* misc.dis:0x0510..0x06cc (gf_msi_init) - sync 7G100 internal MSI latch (0x22c000..0x22c00c)
 * with PCI Config Space MSI Capability address/data. Unlike Linux's unbounded loop, caps
 * PCI MSI enable-bit toggle retries at 20 (~200 ms) and returns -1 without writing 0x22c00c
 * if hardware fails to latch the expected PCI address_lo/data. */
int ls_gf_msi_sync_mmio(uint8_t *mmio, uint32_t addr_lo, uint16_t data,
                        uint32_t adr_64bit, uint32_t msi_mm_en, uint32_t msi_enable,
                        uint32_t is_virtfn, ls_msi_toggle_fn toggle_msi_cb, void *cb_ctx,
                        uint32_t *latched_addr_hi_out, uint32_t *latched_addr_lo_out,
                        uint32_t *latched_data_out) {
    uint8_t ctrl_val = (uint8_t)(((adr_64bit & 1u) << 7) |
                                 ((msi_mm_en & 7u) << 4) |
                                 (msi_enable & 1u));
    uint32_t hw_addr_lo = r32(mmio, 0x22c004u);
    uint32_t hw_data    = r32(mmio, 0x22c008u);
    uint32_t hw_addr_hi = 0u;

    if (!is_virtfn && ((uint16_t)hw_data != data || hw_addr_lo != addr_lo)) {
        bool matched = false;
        for (uint32_t tries = 0u; tries < 20u; tries++) {
            if (toggle_msi_cb) {
                toggle_msi_cb(cb_ctx, 0);
                toggle_msi_cb(cb_ctx, 1);
            }
            if (g_ops.msleep) g_ops.msleep(10u);
            hw_addr_lo = r32(mmio, 0x22c004u);
            hw_data    = r32(mmio, 0x22c008u);
            if ((uint16_t)hw_data == data && hw_addr_lo == addr_lo) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            if (latched_addr_hi_out) *latched_addr_hi_out = 0u;
            if (latched_addr_lo_out) *latched_addr_lo_out = hw_addr_lo;
            if (latched_data_out)    *latched_data_out    = hw_data & 0xffffu;
            return -1;
        }
    }

    if (ctrl_val & 0x80u) {
        hw_addr_hi = r32(mmio, 0x22c000u);
    }
    w32(mmio, 0x22c00cu, (uint32_t)ctrl_val);
    hw_data = r32(mmio, 0x22c008u);

    if (latched_addr_hi_out) *latched_addr_hi_out = hw_addr_hi;
    if (latched_addr_lo_out) *latched_addr_lo_out = hw_addr_lo;
    if (latched_data_out)    *latched_data_out    = hw_data & 0xffffu;
    return 0;
}

void ls_gf_get_hw_irq(uint8_t *mmio, uint32_t *shadow_reg1, uint32_t *reg1, uint32_t *shadow_reg2) {
    w32(mmio, 0x22c054u, 0u);
    *shadow_reg1 = r32(mmio, 0x22c054u);
    *reg1        = r32(mmio, 0x22c04cu);
    w32(mmio, 0x22c058u, 0u);
    *shadow_reg2 = r32(mmio, 0x22c058u);
}

void ls_gf_clear_hw_irq(uint8_t *mmio, const uint32_t *shadow_reg1, const uint32_t *shadow_reg2, uint32_t is_virtfn) {
    if (((*shadow_reg2) & 0x2u) && is_virtfn) {
        w32(mmio, 0x22e0a0u, 0x3u);
    }
    w32(mmio, 0x22c044u, *shadow_reg1);
    w32(mmio, 0x22c048u, *shadow_reg2);
    w32(mmio, 0x22c03cu, *shadow_reg1);
    w32(mmio, 0x22c040u, *shadow_reg2);
}

void ls_gf_clear_fence_irq(uint8_t *mmio) {
    w32(mmio, 0x22c044u, 0x10u);
}

/* misc.dis:0x07a0..0x07ba (gf_clear_mail_box_irq_flag) */
void ls_gf_clear_mail_box_irq_flag(uint8_t *mmio) {
    w32(mmio, 0x22e084u, 0xffffffffu);
}

/* misc.dis:0x15b0..0x17e3 (gf_handle_mhb_irq) - exact MMIO read/clear sequence for
 * 6x MHB Cl_illegal / PageFault + PHB L0 PageFault. Safe in hard-IRQ context (no logging). */
void ls_gf_handle_mhb_irq(uint8_t *mmio, uint32_t is_virtfn, uint32_t virtfn_id,
                          uint32_t mhb_num, ls_gf_mhb_fault_summary *out) {
    ls_gf_mhb_fault_summary sum;
    memset(&sum, 0, sizeof sum);
    int no_fault = 1;

    for (uint32_t i = 0u; i < mhb_num; i++) {
        const uint32_t base = 0x18000u + (i << 9);
        const uint32_t st = r32(mmio, base + 0xb4u);
        if (st & 0x2u) {
            const uint32_t r74  = r32(mmio, base + 0x74u);
            const uint32_t r154 = r32(mmio, base + 0x154u);
            const uint32_t vfid = r154 & 0x3u;
            if (!is_virtfn || virtfn_id == vfid) {
                sum.cl_ill_count++;
                sum.last_mhb       = i;
                sum.last_engine_id = r74 >> 29;
                sum.last_cl_addr   = r74 & 0x1fffffffu;
                no_fault = 0;
            }
        }
        if (st & 0x1u) {
            const uint32_t r60  = r32(mmio, base + 0x60u);
            const uint32_t r64  = r32(mmio, base + 0x64u);
            const uint32_t vfid = (r60 >> 16) & 0x3u;
            if (!is_virtfn || virtfn_id == vfid) {
                sum.pf_count++;
                sum.last_mhb        = i;
                sum.last_procid     = (r60 >> 4) & 0xfu;
                sum.last_inv_levels = r60 & 0x7u;
                sum.last_engine_id  = (r60 >> 20) & 0xfu;
                sum.last_gpuva      = (((uint64_t)((r60 >> 8) & 0xffu)) << 32) | (uint64_t)r64;
                no_fault = 0;
            }
        }
    }

    const uint32_t phb_st = r32(mmio, 0x18cb4u);
    if (phb_st & 0x1u) {
        const uint32_t r60  = r32(mmio, 0x18c60u);
        const uint32_t r64  = r32(mmio, 0x18c64u);
        const uint32_t vfid = (r60 >> 16) & 0x3u;
        if (!is_virtfn || virtfn_id == vfid) {
            sum.phb_l0_pf_count++;
            sum.pf_count++;
            sum.last_mhb        = 6u; /* MHU_PHB_INDEX */
            sum.last_inv_levels = 1u; /* L0 */
            sum.last_gpuva      = (((uint64_t)((r60 >> 8) & 0xffu)) << 32) | (uint64_t)r64;
            no_fault = 0;
        }
    }

    if (no_fault == 0) {
        w32(mmio, 0x180b4u, 0u);
    }
    if (out) *out = sum;
}

/* disp_reg.h:37 (INTR_OFFSET=0xad20) + disp_intr.c:130,142 (Register_Intr_Mmio_3 W1C at 0xad2c) */
uint32_t ls_gf_dpe_clear_intr_status(uint8_t *mmio) {
    uint32_t st = r32(mmio, 0xad2cu);
    if (st) w32(mmio, 0xad2cu, st);
    return st;
}

/* disp_reg.h:37 + disp_intr.c:95-121,184-194 + gf_irq.c:416-450:
 * Enable/disable PCIe DPE interrupt bits in Register_Intr_Mmio_0 (0xad20) & Mmio_1 (0xad24).
 * Strictly NEVER touches Register_Intr_Mmio_2 (0xad28, MCU mask).
 * When enabling in 2-vector MSI mode, ensures Register_Intr_Mmio_5[0] (En_Multi_Msi) is 0
 * so VSync A..D merge into Vector 1 DPE (0x40), and W1C-clears stale status in 0xad2c. */
void ls_gf_dpe_set_intr_enable(uint8_t *mmio, uint32_t mask, int enable) {
    if (!mmio || mask == 0u) return;
    if (enable) {
        uint32_t m5 = r32(mmio, 0xad34u);
        if (m5 & 1u) {
            w32(mmio, 0xad34u, m5 & ~1u);
        }
        (void)ls_gf_dpe_clear_intr_status(mmio);
        w32(mmio, 0xad20u, r32(mmio, 0xad20u) | mask);
        w32(mmio, 0xad24u, r32(mmio, 0xad24u) | mask);
    } else {
        w32(mmio, 0xad20u, r32(mmio, 0xad20u) & ~mask);
        w32(mmio, 0xad24u, r32(mmio, 0xad24u) & ~mask);
        (void)ls_gf_dpe_clear_intr_status(mmio);
    }
}

/* INTR_register.h:289-321 (Reg_Intr_Mmio_3):
 *   Vsynca..d = bits 4..7  -> vsync_mask bits 0..3
 *   Dpa..d_Hpd = bits 8,12,16,20 -> hpd_mask bits 0..3 */
void ls_gf_dpe_decode_vsync_hpd(uint32_t raw_st, uint32_t *vsync_mask_out, uint32_t *hpd_mask_out) {
    uint32_t v = (raw_st >> 4) & 0xfu;
    uint32_t h = ((raw_st & 0x00000100u) ? 1u : 0u) |
                 ((raw_st & 0x00001000u) ? 2u : 0u) |
                 ((raw_st & 0x00010000u) ? 4u : 0u) |
                 ((raw_st & 0x00100000u) ? 8u : 0u);
    if (vsync_mask_out) *vsync_mask_out = v;
    if (hpd_mask_out)   *hpd_mask_out   = h;
}

/* misc.dis:0x2460 - 64-bit GPU timestamp with rollover guard */
void ls_gf_get_time_stamp(uint8_t *mmio, uint32_t *hi, uint32_t *low) {
    uint32_t h1 = r32(mmio, 0x1026cu);
    uint32_t lo = r32(mmio, 0x10268u);
    uint32_t h2 = r32(mmio, 0x1026cu);
    if (h1 != h2) {
        lo = r32(mmio, 0x10268u);
    }
    if (hi)  *hi  = h2;
    if (low) *low = lo;
}

/* misc.dis:0x1d70 - enable CF buffer bit31 across 6 MHBs (0x31801c .. 0x3b801c step 0x20000) */
void ls_gf_map_cf_buffer(uint8_t *mmio) {
    for (uint32_t off = 0x31801cu; off != 0x3d801cu; off += 0x20000u) {
        w32(mmio, off, r32(mmio, off) | 0x80000000u);
    }
}

/* ---- MCU Mailbox Telemetry / Sensors (misc.dis:0x07c0..0x0ed0) ---- */
static int mbox_query_wait(uint8_t *mmio, uint32_t cmd) {
    w32(mmio, 0x22e000u, cmd);
    w32(mmio, 0x22e004u, 0xffu);
    w32(mmio, 0x22e080u, 0x1u);
    uint32_t tries = 0x15eu; /* 350 ms max, matching misc.dis */
    for (;;) {
        uint32_t st = r32(mmio, 0x22e004u) & 0xffu;
        if (st == 0u) return 0;
        if (st == 1u) return -2; /* LSGKMD.sys 0x14000fc33: fast-fail on MCU reject */
        if (g_ops.msleep) g_ops.msleep(1u);
        if (--tries == 0u) return -1;
    }
}

/* misc.dis:0x0e80 */
void ls_gf_get_hw_fm_version(uint8_t *mmio, char buf[32]) {
    if (!mmio || !buf) return;
    char tmp[32];
    memcpy(tmp, mmio + 0x70030u, 32);
    memcpy(buf, tmp, 32);
}

/* misc.dis:0x0bf0 - parses "v%u.%u.%u" from mmio + 0x70030 */
int ls_gf_parse_fm_version(uint8_t *mmio, uint8_t *major, uint8_t *minor, uint8_t *patch) {
    if (!mmio || !major || !minor || !patch) return -22;
    char tmp[33];
    memcpy(tmp, mmio + 0x70030u, 32);
    tmp[32] = '\0';
    if (tmp[0] != 'v') return -22;
    const char *p = tmp + 1;
    uint32_t vals[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++) {
        if (*p < '0' || *p > '9') return -22;
        uint32_t v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (uint32_t)(*p - '0');
            p++;
        }
        vals[k] = v;
        if (k < 2) {
            if (*p != '.') return -22;
            p++;
        }
    }
    *major = (uint8_t)vals[0];
    *minor = (uint8_t)vals[1];
    *patch = (uint8_t)vals[2];
    return 0;
}

/* BAR2+0x070028: static MCU compile-time FM memory code (e.g. 0x00020112) */
uint32_t ls_gf_get_hw_fm_mem_code(uint8_t *mmio) {
    if (!mmio) return 0u;
    uint32_t v = *(const volatile uint32_t *)(mmio + 0x70028u);
    return (v == 0xffffffffu) ? 0u : v;
}

/* BAR2+0x07003E: ASCII MCU build timestamp (e.g. "2026-04-20 16:49:41").
 * Uses 32-bit aligned reads starting at 0x07003C (7 dwords) to avoid unaligned BAR2 MMIO reads. */
void ls_gf_get_hw_fm_build_time(uint8_t *mmio, char buf[32]) {
    if (!buf) return;
    memset(buf, 0, 32);
    if (!mmio) return;
    uint8_t raw[28];
    for (uint32_t i = 0; i < 7u; i++) {
        uint32_t w = *(const volatile uint32_t *)(mmio + 0x7003cu + i * 4u);
        memcpy(raw + i * 4u, &w, 4u);
    }
    const uint8_t *s = raw + 2u; /* BAR2 + 0x07003E */
    size_t n = 0;
    while (n < 24u && s[n] != 0u) {
        uint8_t c = s[n];
        if (c < 0x20u || c > 0x7eu) break;
        buf[n++] = (char)c;
    }
    buf[n] = '\0';
    if (n < 8u || buf[0] < '0' || buf[0] > '9') {
        buf[0] = '\0';
    }
}

/* misc.dis:0x07c0 */
int ls_gf_query_hw_clk(uint8_t *mmio, ls_gf_module_clk *out) {
    if (!mmio) return -1;
    ls_gf_module_clk tmp;
    memset(&tmp, 0, sizeof(tmp));
    int rc = mbox_query_wait(mmio, 0x80042u);
    if (rc != 0) {
        if (out) memset(out, 0, sizeof(*out));
        return rc;
    }
    tmp.cgm_clk  = r32(mmio, 0x22e008u);
    tmp.gl2_clk  = r32(mmio, 0x22e014u);
    tmp.gpc_clk  = r32(mmio, 0x22e020u);
    tmp.vdd0_clk = r32(mmio, 0x22e02cu);
    tmp.vdd1_clk = r32(mmio, 0x22e038u);
    tmp.vem_clk  = r32(mmio, 0x22e044u);
    tmp.mhb_clk  = r32(mmio, 0x22e050u);
    if (out) memcpy(out, &tmp, sizeof(tmp));
    return 0;
}

void ls_gf_get_hw_clk(uint8_t *mmio, ls_gf_module_clk *out) {
    (void)ls_gf_query_hw_clk(mmio, out);
}

/* misc.dis:0x0920 */
int ls_gf_query_hw_voltage(uint8_t *mmio, ls_gf_voltage *out) {
    if (!mmio) return -1;
    ls_gf_voltage tmp;
    memset(&tmp, 0, sizeof(tmp));
    int rc = mbox_query_wait(mmio, 0x80082u);
    if (rc != 0) {
        if (out) memset(out, 0, sizeof(*out));
        return rc;
    }
    tmp.engine_voltage = r32(mmio, 0x22e008u);
    tmp.soc_voltage    = r32(mmio, 0x22e00cu);
    tmp.total_power    = r32(mmio, 0x22e010u);
    tmp.engine_power   = r32(mmio, 0x22e014u);
    tmp.mem_power      = r32(mmio, 0x22e018u);
    if (out) memcpy(out, &tmp, sizeof(tmp));
    return 0;
}

void ls_gf_get_hw_voltage(uint8_t *mmio, ls_gf_voltage *out) {
    (void)ls_gf_query_hw_voltage(mmio, out);
}

/* misc.dis:0x0af0 */
int ls_gf_query_hw_therm_fan_speed(uint8_t *mmio, uint32_t *speed_out) {
    if (!mmio) return -1;
    uint8_t maj = 0, min = 0, pat = 0;
    uint32_t rpm = 0;
    int rc = -2;
    if (ls_gf_parse_fm_version(mmio, &maj, &min, &pat) == 0 && maj > 1u) {
        rc = mbox_query_wait(mmio, 0x80102u);
        if (rc == 0) {
            rpm = r32(mmio, 0x22e008u);
        }
    }
    if (speed_out) *speed_out = rpm;
    return rc;
}

void ls_gf_get_hw_therm_fan_speed(uint8_t *mmio, uint32_t *speed_out) {
    (void)ls_gf_query_hw_therm_fan_speed(mmio, speed_out);
}

/* misc.dis:0x0c80 */
int ls_gf_query_hw_therm(uint8_t *mmio, ls_gf_therm *out) {
    if (!mmio) return -1;
    ls_gf_therm tmp;
    memset(&tmp, 0, sizeof(tmp));
    uint8_t maj = 0, min = 0, pat = 0;
    ls_gf_parse_fm_version(mmio, &maj, &min, &pat);
    int rc = mbox_query_wait(mmio, 0x80002u);
    if (rc != 0) {
        if (out) memset(out, 0, sizeof(*out));
        return rc;
    }
    for (int i = 0; i < 6; i++) {
        tmp.therm[i] = r32(mmio, 0x22e008u + (uint32_t)i * 4u) >> 10;
    }
    if (maj > 1u && mbox_query_wait(mmio, 0x80402u) == 0) {
        for (int i = 0; i < 6; i++) {
            tmp.therm_max_recorded[i] = r32(mmio, 0x22e008u + (uint32_t)i * 4u) >> 10;
        }
        tmp.hit_high_temp_range = r32(mmio, 0x22e020u);
    }
    if (out) memcpy(out, &tmp, sizeof(tmp));
    return 0;
}

void ls_gf_get_hw_therm(uint8_t *mmio, ls_gf_therm *out) {
    (void)ls_gf_query_hw_therm(mmio, out);
}

/* misc.dis:0x0c80 - lightweight single-mailbox current max die temperature (deg C) across 6 sensors */
int ls_gf_get_hw_max_temp_c(uint8_t *mmio, uint32_t *max_temp_c_out) {
    if (!mmio || !max_temp_c_out) return -22;
    int rc = mbox_query_wait(mmio, 0x80002u);
    if (rc != 0) return rc;
    uint32_t mx = 0u;
    for (int i = 0; i < 6; i++) {
        uint32_t tc = r32(mmio, 0x22e008u + (uint32_t)i * 4u) >> 10;
        if (tc >= 1u && tc <= 124u && tc > mx) mx = tc;
    }
    *max_temp_c_out = mx;
    return 0;
}

/* LSGKMD.sys 30.0.2260.896:
 *   fsgk_send_mail_box_req @ 0x14000faec..0x14000fc70
 *   board boost cap query  @ 0x140010d68..0x140010df6 & 0x140014e29..0x140014e75
 * Read-only MCU mailbox request:
 *   Header: unit=0x41, func=0x02, len=(0+2)*4=0x08 -> 0x00080241.
 *   Polls 0x22e004 until byte0 == 0 (success) or byte0 == 1 (MCU reject/unsupported, fast fail).
 *   Reads 6 dwords from 0x22e008..0x22e01c; (words[5] & 1) != 0 indicates hardware Boost support.
 * Returns: 1=supported, 0=unsupported, -2=MCU rejected (status=1), -1=timeout/invalid.
 * Caller holds gMailboxLock and should gate on PCI device_id == 0x5006 per LSGKMD.sys. */
int ls_gf_query_boost_cap(uint8_t *mmio, uint32_t out_words6[6]) {
    if (out_words6) {
        for (int i = 0; i < 6; i++) out_words6[i] = 0u;
    }
    if (!mmio) return -1;
    w32(mmio, 0x22e000u, 0x00080241u);
    w32(mmio, 0x22e004u, 0x000000ffu);
    w32(mmio, 0x22e080u, 0x1u);
    uint32_t tries = 0x15eu; /* 350 ms max */
    for (;;) {
        uint32_t st = r32(mmio, 0x22e004u) & 0xffu;
        if (st == 0u) break;
        if (st == 1u) return -2; /* LSGKMD.sys 0x14000fc33: fast reject */
        if (g_ops.msleep) g_ops.msleep(1u);
        if (--tries == 0u) return -1;
    }
    uint32_t w[6];
    for (int i = 0; i < 6; i++) {
        w[i] = r32(mmio, 0x22e008u + (uint32_t)i * 4u);
        if (out_words6) out_words6[i] = w[i];
    }
    return (w[5] & 1u) ? 1 : 0;
}

/* LSGKMD.sys 30.0.2260.896:
 *   fsgk_send_mail_box_req @ 0x14000faec..0x14000fc1a
 *   escape cmd 0x300 sub=1 @ 0x140027081..0x1400270cb
 *   init/resume reapply    @ 0x140014e52..0x140014ee8
 * Header: byte0=cmd(0x00), byte1=sub(0x01), byte2=len((1+2)*4=0x0C) -> 0x000C0100.
 * Payload arg0: 3 = Boost Lock ON (CGM 1836->1998 MHz, GL2 738->864 MHz, GPC 1809->1998 MHz),
 *               0 = Normal OFF.
 * wait_flag = 0 (fire-and-forget, same as MCU reset notify 0x81300/0x81400); caller holds
 * gMailboxLock and sleeps briefly before subsequent mailbox queries. */
void ls_gf_set_boost_lock(uint8_t *mmio, uint32_t enable) {
    if (!mmio) return;
    w32(mmio, 0x22e000u, 0x000c0100u);
    w32(mmio, 0x22e004u, 0x000000ffu);
    w32(mmio, 0x22e008u, enable ? 3u : 0u);
    w32(mmio, 0x22e080u, 0x1u);
}

/* ---- 1.3.70 M2 Admin Primitives ---- */

/* Thermal / fan control mailbox RPC (unit=0x02, func=0x02).
 * mode: 0=Aggressive Auto (35..100%), 1=Quiet Auto (5..70..100%), 2=Full 100%, 3=Manual speed_pct (0..100).
 * Caller MUST hold gMailboxLock (NEVER hold gLock). Returns 0=OK, -2=MCU reject, -1=timeout, -22=bad arg. */
int ls_gf_set_hw_fan_mode(uint8_t *mmio, uint32_t mode, uint32_t speed_pct) {
    if (!mmio || mode > 3u) return -22;
    uint32_t pct = (speed_pct > 100u) ? 100u : speed_pct;
    w32(mmio, 0x22e008u, mode);
    w32(mmio, 0x22e00cu, pct);
    return mbox_query_wait(mmio, 0x00100202u);
}

/* Read-only MCU fan mode state (@ BAR2+0x08EFA4, 4B aligned):
 * byte0: 0x00=Aggressive Auto, 0xFF=Quiet Auto, 0x01=Full/Manual. Returns 0xFE on NULL. */
uint32_t ls_gf_get_hw_fan_mode_raw(uint8_t *mmio) {
    if (!mmio) return 0xfeu;
    return r32(mmio, 0x08efa4u) & 0xffu;
}

/* On-demand 18-channel PVT ring-oscillator mailbox RPC (unit=0x02, func=0x03).
 * Samples 6 GPC x 3 threshold flavors = 18 PVT ring oscillators (~75-100 ms on MCU: 18 x 4 ms).
 * Caller MUST hold gMailboxLock (NEVER hold gLock) and only call on-demand. */
int ls_gf_query_hw_pvt18(uint8_t *mmio, uint32_t lvt[6], uint32_t ulvt[6], uint32_t svt[6]) {
    if (!mmio || !lvt || !ulvt || !svt) return -22;
    memset(lvt,  0, 6u * sizeof(uint32_t));
    memset(ulvt, 0, 6u * sizeof(uint32_t));
    memset(svt,  0, 6u * sizeof(uint32_t));
    int rc = mbox_query_wait(mmio, 0x00080302u);
    if (rc != 0) return rc;
    for (uint32_t i = 0; i < 6u; i++) {
        lvt[i]  = r32(mmio, 0x22e008u + i * 4u);
        ulvt[i] = r32(mmio, 0x22e020u + i * 4u);
        svt[i]  = r32(mmio, 0x22e038u + i * 4u);
    }
    return 0;
}

/* SPI NOR Flash Master Controller @ BAR2 + 0x271000.
 * Strictly READ-ONLY in M2 (Opcodes 0x9F Read JEDEC ID and 0x03 Read Data ONLY; zero erase/write).
 * Caller MUST verify bar2_len >= 0x272000 and hold gMailboxLock (NEVER hold gLock). */
#define LS_GF_SPI_CMD_OPCODE   0x271000u
#define LS_GF_SPI_DATA_LEN     0x271004u
#define LS_GF_SPI_DIRECTION    0x271008u
#define LS_GF_SPI_FLASH_ADDR24 0x27100cu
#define LS_GF_SPI_ADDR_ENABLE  0x271010u
#define LS_GF_SPI_CTRL_BUSY    0x271014u
#define LS_GF_SPI_RX_DATA      0x27101cu

static int spi_wait_idle(uint8_t *mmio) {
    for (uint32_t tries = 0; tries < 1000u; tries++) {
        uint32_t st = r32(mmio, LS_GF_SPI_CTRL_BUSY);
        if (st == 0xffffffffu) return -19; /* -ENODEV: unmapped / bus-gated / GPU offline */
        if ((st & 1u) == 0u) return 0;
        if (g_ops.udelay) g_ops.udelay(10u);
    }
    return -1; /* timeout (~10 ms) */
}

/* Opcode 0x9F Read JEDEC ID (4 bytes raw rx_data, read-only) */
int ls_gf_spi_read_jedec_id(uint8_t *mmio, uint32_t *jedec_out) {
    if (!mmio || !jedec_out) return -22;
    *jedec_out = 0u;
    int rc = spi_wait_idle(mmio);
    if (rc != 0) return rc;

    w32(mmio, LS_GF_SPI_CMD_OPCODE,  (r32(mmio, LS_GF_SPI_CMD_OPCODE)  & ~0xffu) | 0x9fu);
    w32(mmio, LS_GF_SPI_DATA_LEN,    (r32(mmio, LS_GF_SPI_DATA_LEN)    & ~0x7u)  | 4u);
    w32(mmio, LS_GF_SPI_ADDR_ENABLE,  r32(mmio, LS_GF_SPI_ADDR_ENABLE) & ~1u);
    w32(mmio, LS_GF_SPI_DIRECTION,    r32(mmio, LS_GF_SPI_DIRECTION)   & ~1u);
    w32(mmio, LS_GF_SPI_CTRL_BUSY,    r32(mmio, LS_GF_SPI_CTRL_BUSY)   | 1u);

    rc = spi_wait_idle(mmio);
    if (rc != 0) return rc;
    *jedec_out = r32(mmio, LS_GF_SPI_RX_DATA);
    return 0;
}

/* Opcode 0x03 Read 4-byte words from 24-bit SPI Flash address (read-only) */
int ls_gf_spi_read_words(uint8_t *mmio, uint32_t addr24, uint32_t *dst_words, uint32_t nwords) {
    if (!mmio || !dst_words || nwords == 0u) return -22;
    if ((uint64_t)addr24 + (uint64_t)nwords * 4ULL > 0x1000000ULL) return -22;

    int rc = spi_wait_idle(mmio);
    if (rc != 0) return rc;

    for (uint32_t i = 0; i < nwords; i++) {
        uint32_t cur_addr = (addr24 + i * 4u) & 0x00ffffffu;
        w32(mmio, LS_GF_SPI_CMD_OPCODE,   (r32(mmio, LS_GF_SPI_CMD_OPCODE)   & ~0xffu) | 0x03u);
        w32(mmio, LS_GF_SPI_FLASH_ADDR24, (r32(mmio, LS_GF_SPI_FLASH_ADDR24) & 0xff000000u) | cur_addr);
        w32(mmio, LS_GF_SPI_DATA_LEN,     (r32(mmio, LS_GF_SPI_DATA_LEN)     & ~0x7u) | 4u);
        w32(mmio, LS_GF_SPI_ADDR_ENABLE,   r32(mmio, LS_GF_SPI_ADDR_ENABLE)  | 1u);
        w32(mmio, LS_GF_SPI_DIRECTION,     r32(mmio, LS_GF_SPI_DIRECTION)    & ~1u);
        w32(mmio, LS_GF_SPI_CTRL_BUSY,     r32(mmio, LS_GF_SPI_CTRL_BUSY)    | 1u);

        rc = spi_wait_idle(mmio);
        if (rc != 0) return rc;
        dst_words[i] = r32(mmio, LS_GF_SPI_RX_DATA);
    }
    return 0;
}

/* misc.dis:0x1240..0x15ab - GPU hardware soft reset (preserving display CRTC via crtc_index=0xff or vblank sync) */
void ls_gf_reset_hw(uint8_t *mmio, uint32_t is_virtfn, uint32_t virtfn_id, uint8_t crtc_index) {
    if (!mmio) return;
    /* 1. Notify MCU reset start */
    w32(mmio, 0x22e000u, 0x81300u);
    w32(mmio, 0x22e004u, 0xffu);
    w32(mmio, 0x22e080u, 0x1u);

    /* 2. Disable GPU interrupts */
    ls_gf_interrupt_disable(mmio, is_virtfn);

    /* 3. Compute reset masks from 0x10724 */
    uint32_t r724 = r32(mmio, 0x10724u);
    uint32_t bit8 = (r724 >> 8) & 1u;
    uint32_t bit7 = (r724 >> 7) & 1u;
    uint32_t mask0 = (bit8 << 18) | 0xdc07u;
    if (bit7) mask0 |= 0x300u;

    uint32_t mask1 = 0x8u;
    if (!is_virtfn) {
        mask0 |= 0x10000u;
        mask1 = 0xfu;
        if (virtfn_id == 0u) mask1 |= 0x1110u;
    } else {
        if      (virtfn_id == 0u) mask1 = 0x1118u;
        else if (virtfn_id == 1u) mask1 = 0x2228u;
        else if (virtfn_id == 2u) mask1 = 0x4448u;
        else if (virtfn_id == 3u) mask1 = 0x8888u;
    }

    /* 4. Save & prepare 0x22cd64 / 0x22cd60 */
    uint32_t orig64 = r32(mmio, 0x22cd64u);
    uint32_t orig60 = r32(mmio, 0x22cd60u);
    uint32_t mod64  = (orig64 & 0xfff0ffffu) | 0x00040000u;
    uint32_t mod60  = (orig60 & 0xffff0fffu) | 0x00002000u;

    /* 5. Optional VBlank sync (crtc_index 0..3; 0xff skips) */
    if (crtc_index <= 3u) {
        uint32_t vb_off = 0x90b0u + ((uint32_t)crtc_index << 12);
        for (uint32_t t = 0x20000u; t > 0u; t--) {
            if ((r32(mmio, vb_off) & 0x08000000u) == 0u) break;
        }
        for (uint32_t t = 0x20000u; t > 0u; t--) {
            if ((r32(mmio, vb_off) & 0x08000000u) != 0u) break;
        }
    }

    /* 6. Assert reset */
    w32(mmio, 0x22cd64u, mod64);
    w32(mmio, 0x22cd60u, mod60);
    if (g_ops.udelay) g_ops.udelay(10u);

    w32(mmio, 0x22d010u, mask0);
    w32(mmio, 0x22d014u, mask1);
    if (g_ops.udelay) g_ops.udelay(200u);

    w32(mmio, 0x22cd04u, 0x01f80400u | (bit8 << 9) | bit7);
    uint32_t v70 = r32(mmio, 0x22cd70u);
    w32(mmio, 0x22cd70u, v70 & ~2u);
    w32(mmio, 0x22cd00u, 0x8u);
    if (g_ops.udelay) g_ops.udelay(10u);

    w32(mmio, 0x22d010u, 0u);
    w32(mmio, 0x22d014u, 0u);
    if (g_ops.udelay) g_ops.udelay(20u);

    /* 7. Deassert & restore */
    uint32_t v08 = r32(mmio, 0x22cc08u) | 0x01f80400u;
    if (bit8) v08 |= (1u << 9);
    if (bit7) v08 |= 1u;
    w32(mmio, 0x22cc08u, v08);

    v70 = r32(mmio, 0x22cd70u);
    w32(mmio, 0x22cd70u, v70 | 2u);
    uint32_t v04 = r32(mmio, 0x22cc04u);
    w32(mmio, 0x22cc04u, v04 | 8u);

    w32(mmio, 0x22cd60u, orig60);
    w32(mmio, 0x22cd64u, orig64);

    ls_gf_interrupt_enable(mmio, is_virtfn);

    /* 8. Notify MCU reset finish */
    w32(mmio, 0x22e000u, 0x81400u);
    w32(mmio, 0x22e004u, 0xffu);
    w32(mmio, 0x22e080u, 0x1u);
}

/* ============================================================================
 * PART 2: RingBuffer Command Packet Emitters (cmds.dis / tlb_inv.dis)
 * ============================================================================ */

/* cmds.dis:0x03d0 / 0x0470 */
void ls_gf_init_cmd_template(void **p_tmpl, uint32_t slc_mask) {
    uint8_t *t = (uint8_t *)g_ops.zalloc(0x64);
    if (!t) return;
    *p_tmpl = t;
    uint32_t d0;
    memcpy(&d0, t + 0x00, 4);
    d0 = (d0 & 0x3fff8u) | 0xb0040001u;
    memcpy(t + 0x00, &d0, 4);
    memcpy(t + 0x04, &slc_mask, 4);
    t[0x12] |= 0x80u;
    t[0x4e] |= 0x80u;
    t[0x0b] = (uint8_t)((t[0x0b] & 3u) | 0x54u);
    t[0x1b] = (uint8_t)((t[0x1b] & 3u) | 0x50u);
    t[0x47] = (uint8_t)((t[0x47] & 3u) | 0x58u);
    uint32_t d30 = 0x20001454u;
    memcpy(t + 0x30, &d30, 4);
    uint32_t d54;
    memcpy(&d54, t + 0x54, 4);
    d54 = (d54 & 0x3fff8u) | 0xb0000001u;
    memcpy(t + 0x54, &d54, 4);
    memcpy(t + 0x58, &slc_mask, 4);
    uint32_t d5c = 0x000a0001u;
    memcpy(t + 0x5c, &d5c, 4);
}

void ls_gf_deinit_cmd_template(void **p_tmpl) {
    if (!p_tmpl) return;
    if (*p_tmpl) {
        g_ops.zfree(*p_tmpl);
        *p_tmpl = NULL;
    }
}

/* cmds.dis:0x0000 */
int ls_gf_hw_init_save_restore_cmds(uint32_t rb_index, void **save, void **restore, uint64_t dummy_gpuva) {
    if (!save || !restore) return -1;
    if (rb_index != 0 && rb_index != 1) return 0;

    uint8_t *s = (uint8_t *)(*save);
    uint64_t noop2 = 0x0000000100000001ULL;
    memcpy(s, &noop2, 8);
    *save = s + 8;

    uint8_t *r = (uint8_t *)(*restore);
    uint64_t hdr = (rb_index == 0) ? 0x0000f0f02a581101ULL : 0x0000f0f12ab01101ULL;
    uint32_t sub = 0x1001be02u;
    uint32_t dlo = (uint32_t)dummy_gpuva;
    uint32_t c200 = 0x200u;
    uint64_t endw = (rb_index == 0) ? 0x3a01f0f03a00f0f0ULL : 0x3a81f0f13a80f0f1ULL;
    memcpy(r + 0x00, &hdr, 8);
    memcpy(r + 0x08, &sub, 4);
    memcpy(r + 0x0c, &dlo, 4);
    memcpy(r + 0x10, &c200, 4);
    r[0x13] = (uint8_t)(dummy_gpuva >> 32);
    memcpy(r + 0x14, &endw, 8);
    *restore = r + 0x1c;
    return 0;
}

/* cmds.dis:0x07d0 */
void ls_gf_hw_get_init_gpu_state_cmds(uint32_t **p_rb_tail, void *cmd_tmpl, bool is_virtfn, bool en_new_cl_clr) {
    const uint8_t *t = (const uint8_t *)cmd_tmpl;
    uint8_t *p = (uint8_t *)(*p_rb_tail);
    memcpy(p + 0x00, t + 0x00, 4);
    memcpy(p + 0x04, t + 0x04, 4);
    uint64_t w8 = 0xffffffff1001dc01ULL;
    memcpy(p + 0x08, &w8, 8);
    uint32_t w10 = 0x1001e401u;
    uint32_t w14 = 0x00202020u | ((is_virtfn ? 1u : 0u) << 24);
    memcpy(p + 0x10, &w10, 4);
    memcpy(p + 0x14, &w14, 4);
    if (is_virtfn) {
        uint64_t w18 = 0x0000bc001001b482ULL;
        uint32_t w20 = 0x000ffc00u;
        memcpy(p + 0x18, &w18, 8);
        memcpy(p + 0x20, &w20, 4);
        p += 0x24;
    } else {
        p += 0x18;
    }
    if (en_new_cl_clr) {
        uint32_t c0  = 0x1800c009u;
        uint64_t c28 = 0x0000000218011001ULL;
        uint32_t c30 = 0x10090009u;
        uint64_t c58 = c28 - 0x07f7c000ULL;
        memcpy(p + 0x00, &c0, 4);
        memcpy(p + 0x28, &c28, 8);
        memcpy(p + 0x30, &c30, 4);
        memcpy(p + 0x58, &c58, 8);
        p += 0x60;
    }
    memcpy(p + 0x00, t + 0x54, 4);
    memcpy(p + 0x04, t + 0x58, 4);
    p += 0x08;
    *p_rb_tail = (uint32_t *)p;
}

/* cmds.dis:0x1560 */
uint32_t ls_gf_hw_get_job_run_rb_size(uint32_t job_dma_count, bool is_virtfn, enum ls_gf_cmd_type cmd_type) {
    uint32_t bytes = (cmd_type == LS_GF_CMD_TYPE_VEM) ? (job_dma_count + 0x124u) : ((job_dma_count << 5) + 0x124u);
    if (is_virtfn) bytes += 0x20u;
    uint32_t dwords = bytes >> 2;
    return (dwords + 0xfu) & ~0xfu;
}

/* cmds.dis:0x15a0 */
void ls_gf_hw_get_job_run_begin_cmds(uint8_t **p_rb_space, int job_procid, void *cmd_tmpl, enum ls_gf_cmd_type cmd_type) {
    uint8_t *p = *p_rb_space;
    memcpy(p, cmd_tmpl, 8);
    p[0] = (uint8_t)((p[0] & 0x87u) | (((uint32_t)job_procid & 0xfu) << 3));
    if (cmd_type == LS_GF_CMD_TYPE_GFX)      p[2] = (uint8_t)((p[2] & 0xf3u) | 0x04u);
    else if (cmd_type == LS_GF_CMD_TYPE_GCE) p[2] = (uint8_t)((p[2] & 0xf3u) | 0x08u);
    else if (cmd_type == LS_GF_CMD_TYPE_VEM) p[2] = (uint8_t)(p[2] | 0x0cu);
    *p_rb_space = p + 8;
}

/* cmds.dis:0x16a0 */
void ls_gf_hw_get_job_run_dma_cmds(uint8_t **p_rb_space, int dma_idb1_index, uint32_t dma_idb_type,
                                   uint32_t dma_size_in_byte, uint64_t dma_gpu_va, bool is_virtfn, void *cmd_tmpl) {
    const uint8_t *t = (const uint8_t *)cmd_tmpl;
    uint8_t *p = *p_rb_space;
    if (dma_idb1_index != -1 && !is_virtfn) {
        memcpy(p, t + 0x5c, 8);
        uint32_t idx = (uint32_t)dma_idb1_index;
        memcpy(p + 4, &idx, 4);
        p += 8;
    }
    uint32_t dw_cnt = (dma_size_in_byte >> 2) & 0x3ffffu;
    uint32_t va_lo = (uint32_t)dma_gpu_va;
    uint8_t  va_hi = (uint8_t)(dma_gpu_va >> 32);
    if (dma_idb_type != 0) {
        uint32_t t08;
        memcpy(&t08, t + 0x08, 4);
        memcpy(p + 0x08, t + 0x10, 8);
        memcpy(p + 0x04, &va_lo, 4);
        uint32_t p0c;
        memcpy(&p0c, p + 0x0c, 4);
        p0c &= 0xfu;
        memcpy(p + 0x0c, &p0c, 4);
        uint32_t w0 = (t08 & 0xfffc0000u) | dw_cnt;
        memcpy(p + 0x00, &w0, 4);
        p[0x03] = (uint8_t)((((t08 & 0xfffc0000u) >> 24) & 0xf3u) | ((dma_idb_type & 3u) << 2));
        p[0x0b] = va_hi;
        p += 0x10;
    } else {
        memcpy(p + 0x00, t + 0x18, 8);
        memcpy(p + 0x04, &va_lo, 4);
        memcpy(p + 0x08, t + 0x20, 4);
        uint32_t d0;
        memcpy(&d0, p + 0x00, 4);
        uint32_t w0 = (d0 & 0xfffc0000u) | dw_cnt;
        memcpy(p + 0x00, &w0, 4);
        p[0x03] = (uint8_t)(((d0 & 0xfffc0000u) >> 24) & 0xf3u);
        p[0x0b] = va_hi;
        p += 0x0c;
    }
    *p_rb_space = p;
}

/* cmds.dis:0x1760 */
void ls_gf_hw_get_job_run_fence_cmds(uint8_t **p_rb_space, bool fill_cmd_only, uint64_t fence_va,
                                     uint64_t ring_fence_value, void *cmd_tmpl, enum ls_gf_cmd_type cmd_type) {
    const uint8_t *t = (const uint8_t *)cmd_tmpl;
    uint8_t *p = *p_rb_space;
    memcpy(p + 0x00, t + 0x30, 8);
    memcpy(p + 0x08, t + 0x38, 8);
    uint32_t va_lo = (uint32_t)fence_va;
    uint32_t fv_lo = (uint32_t)ring_fence_value;
    uint32_t fv_hi = (uint32_t)((ring_fence_value >> 32) & 0xffu);
    memcpy(p + 0x04, &va_lo, 4);
    p[0x0b] = (uint8_t)(fence_va >> 32);
    memcpy(p + 0x0c, &fv_lo, 4);
    memcpy(p + 0x10, &fv_hi, 4);
    uint32_t sel = (cmd_type == LS_GF_CMD_TYPE_VEM) ? 0xau : 0u;
    p[0x02] = (uint8_t)((p[0x02] & 0x87u) | (sel << 3));
    if (!fill_cmd_only) *p_rb_space = p + 0x14;
}

/* cmds.dis:0x1630 */
void ls_gf_hw_get_job_run_end_cmds(uint8_t **p_rb_space, int job_procid, uint8_t *rb_space_orig,
                                   uint32_t rb_size, void *cmd_tmpl) {
    const uint8_t *t = (const uint8_t *)cmd_tmpl;
    uint8_t *endp = rb_space_orig + ((size_t)rb_size << 2) - 8;
    memcpy(endp, t + 0x54, 8);
    endp[0] = (uint8_t)((endp[0] & 0x87u) | (((uint32_t)job_procid & 0xfu) << 3));
    *p_rb_space = endp;
}

/* cmds.dis:0x17e0 */
void ls_gf_send_skip_cmd(char **p_rb_ptr, uint32_t skip_size, uint32_t rb_index,
                         uint64_t ksave_va, uint64_t ksave_size,
                         uint64_t krestore_va, uint64_t krestore_size, void *cmd_tmpl) {
    const uint8_t *t = (const uint8_t *)cmd_tmpl;
    uint8_t *p = (uint8_t *)(*p_rb_ptr);
    memcpy(p, t + 0x00, 8);
    uint32_t sel = (rb_index == 0) ? 1u : (rb_index == 1 ? 2u : 3u);
    p[0x02] = (uint8_t)((p[0x02] & 0xf3u) | ((sel & 3u) << 2));

    memcpy(p + 0x08, t + 0x44, 16);
    uint32_t d8;
    memcpy(&d8, p + 0x08, 4);
    uint32_t rlo = (uint32_t)krestore_va;
    memcpy(p + 0x0c, &rlo, 4);
    uint32_t p14;
    memcpy(&p14, p + 0x14, 4);
    p14 &= 0xfu;
    memcpy(p + 0x14, &p14, 4);
    p[0x13] = (uint8_t)(krestore_va >> 32);
    uint32_t w8 = (d8 & 0xf3fc0000u) | 0x08000000u | (uint32_t)((krestore_size >> 2) & 0x3ffffu);
    memcpy(p + 0x08, &w8, 4);

    uint8_t *tail = p + skip_size - 0x18;
    memcpy(tail, t + 0x08, 16);
    uint32_t dt0;
    memcpy(&dt0, tail + 0x00, 4);
    uint32_t slo = (uint32_t)ksave_va;
    memcpy(tail + 0x04, &slo, 4);
    uint32_t tc;
    memcpy(&tc, tail + 0x0c, 4);
    tc &= 0xfu;
    memcpy(tail + 0x0c, &tc, 4);
    tail[0x0b] = (uint8_t)(ksave_va >> 32);
    uint32_t wt0 = (dt0 & 0xf3fc0000u) | 0x04000000u | (uint32_t)((ksave_size >> 2) & 0x3ffffu);
    memcpy(tail + 0x00, &wt0, 4);

    memcpy(tail + 0x10, t + 0x54, 8);
    *p_rb_ptr = (char *)(tail + 0x10);
}

/* tlb_inv.dis:0x00f0 */
int ls_gf_get_tlb_inv_cmd(uint32_t **dma_ptr, uint32_t rb_index, int procid,
                          uint64_t vm_node_offset, uint64_t dummy_vm_node_offset,
                          uint32_t cur_vm_L0_dirty, uint32_t cur_vm_L1_dirty,
                          uint32_t cur_vm_L2_dirty, uint32_t bypass_L2_dirty) {
    (void)dummy_vm_node_offset;
    uint8_t *p = (uint8_t *)(*dma_ptr);
    if (rb_index > 2) return -1;
    uint32_t seq = (g_tlb_seq[rb_index] + 1u) & 0xffu;
    g_tlb_seq[rb_index] = seq;

    uint32_t tag = seq + 1u;
    uint32_t r11 = 0, r12 = 0, bx = 0;
    if (rb_index == 0) {
        uint64_t q = 0x2b801101ULL; memcpy(p, &q, 8);
        uint16_t t16 = (uint16_t)tag, op = 0x3b82u;
        memcpy(p + 4, &t16, 2); memcpy(p + 8, &t16, 2); memcpy(p + 10, &op, 2);
        p += 12; r11 = 0x17u; r12 = 0x14u; bx = 0u;
    } else if (rb_index == 1) {
        uint64_t q = 0x2c001101ULL; memcpy(p, &q, 8);
        uint16_t t16 = (uint16_t)tag, op = 0x3c02u;
        memcpy(p + 4, &t16, 2); memcpy(p + 8, &t16, 2); memcpy(p + 10, &op, 2);
        p += 12; r11 = 0x18u; r12 = 0x15u; bx = 0u;
    } else {
        uint64_t q = 0x2b501101ULL; memcpy(p, &q, 8);
        uint16_t t16 = (uint16_t)tag, op0 = 0x3b00u, op1 = 0x3b01u;
        memcpy(p + 4, &t16, 2); memcpy(p + 8, &t16, 2); memcpy(p + 10, &op0, 2);
        memcpy(p + 12, &t16, 2); memcpy(p + 14, &op1, 2);
        p += 16; r11 = 0x19u; r12 = 0x16u; bx = 0xau;
    }

    if (bypass_L2_dirty) {
        uint64_t w0 = 0xb8005002ULL; uint32_t z = 0;
        memcpy(p, &w0, 8); memcpy(p + 8, &z, 4);
        p += 12;
    }
    uint32_t pidbits = ((uint32_t)procid << 15) & 0x78000u;
    if (cur_vm_L1_dirty) {
        uint32_t cmd = pidbits | (cur_vm_L2_dirty ? 0xb8005002u : 0xb8002002u);
        uint32_t z = 0;
        memcpy(p, &cmd, 4); memcpy(p + 4, &z, 4); memcpy(p + 8, &z, 4);
        p += 12;
    } else if (cur_vm_L2_dirty) {
        uint32_t cmd = pidbits | 0xb8003002u;
        uint32_t z = 0;
        memcpy(p, &cmd, 4); memcpy(p + 4, &z, 4); memcpy(p + 8, &z, 4);
        p += 12;
    }
    if (cur_vm_L0_dirty) {
        uint32_t w0 = 0x19000001u | (((uint32_t)procid << 10) & 0x7ffc00u);
        uint32_t w1 = (uint32_t)(vm_node_offset >> 9);
        memcpy(p, &w0, 4); memcpy(p + 4, &w1, 4);
        p += 8;
    }

    uint32_t h1101 = 0x00001101u;
    memcpy(p, &h1101, 4);
    p[2] = (uint8_t)(bx << 3);
    uint16_t tag2 = (uint16_t)(tag + 1u);
    if (rb_index != 2) {
        uint16_t cx; memcpy(&cx, p + 2, 2);
        cx = (uint16_t)((cx & 0xf07fu) | (r11 << 7));
        memcpy(p + 2, &cx, 2);
        p[3] = (uint8_t)(((cx >> 8) & 0xfu) | 0x20u);
        uint32_t z = 0; memcpy(p + 4, &z, 4);
        memcpy(p + 4, &tag2, 2);
        memcpy(p + 8, &tag2, 2);
        uint16_t endop = (uint16_t)((r11 << 7) | 0x3002u);
        memcpy(p + 10, &endop, 2);
        p += 12;
    } else {
        p[0] |= 0x20u;
        uint16_t b16; memcpy(&b16, p + 2, 2);
        uint16_t c16 = (uint16_t)(r12 << 7);
        b16 = (uint16_t)((b16 & 0xf07fu) | c16);
        memcpy(p + 2, &b16, 2);
        p[3] = (uint8_t)(((b16 >> 8) & 0xfu) | 0x20u);
        uint32_t z = 0; memcpy(p + 4, &z, 4);
        memcpy(p + 4, &tag2, 2);
        memcpy(p + 8, &tag2, 2);
        memcpy(p + 10, &c16, 2);
        p[11] = (uint8_t)((c16 >> 8) | 0x30u);
        memcpy(p + 12, &tag2, 2);
        uint16_t endop = (uint16_t)(c16 | 0x3001u);
        memcpy(p + 14, &endop, 2);
        p += 16;
    }
    *dma_ptr = (uint32_t *)p;
    return 0;
}

/* cmds.dis:0x17c0..0x17da + .rodata[0..2] = { 80, 64, 88 } */
uint32_t ls_gf_hw_get_gce_cmd_size(uint32_t kind) {
    static const uint32_t kSizes[3] = { 0x50u, 0x40u, 0x58u };
    return (kind <= 2u) ? kSizes[kind] : 0u;
}

/* cmds.dis:0x06f0..0x07c8 - populate 88-byte (0x58) GCE 2D raw-blit command template */
void ls_gf_hw_init_gce_blt_cmds(void **p_gce_blt) {
    if (!p_gce_blt || !*p_gce_blt) return;
    uint8_t *b = (uint8_t *)(*p_gce_blt);
    uint64_t q00 = 0x18800001b0600000ULL;
    uint64_t q08 = 0x1880180600000010ULL;
    memcpy(b + 0x00, &q00, 8);
    memcpy(b + 0x08, &q08, 8);

    uint64_t q15, q31;
    memcpy(&q15, b + 0x15, 8);
    memcpy(&q31, b + 0x31, 8);
    q15 = (q15 & 0x00fc000000c0007fULL) | 0x0000004000000080ULL;
    q31 = (q31 & 0x00fc000000c0007fULL) | 0x0000004000000080ULL;
    memcpy(b + 0x15, &q15, 8);
    memcpy(b + 0x31, &q31, 8);

    uint64_t q1d, q39;
    memcpy(&q1d, b + 0x1d, 8);
    memcpy(&q39, b + 0x39, 8);
    q1d = (q1d & 0x7f00000000000000ULL) | 0x800000000000003cULL;
    q39 = (q39 & 0x7f00000000000000ULL) | 0x800000000000003cULL;
    memcpy(b + 0x1d, &q1d, 8);
    memcpy(b + 0x39, &q39, 8);

    uint32_t d25;
    memcpy(&d25, b + 0x25, 4);
    d25 = (d25 & 0x00ffff00u) | 0x06000000u;
    memcpy(b + 0x25, &d25, 4);

    uint16_t w29 = 0x8030u;
    memcpy(b + 0x29, &w29, 2);
    b[0x2b] = 0x18u;

    uint64_t q41;
    memcpy(&q41, b + 0x41, 8);
    q41 = (q41 & 0xff00000000ffff00ULL) | 0x00b8820003000000ULL;
    memcpy(b + 0x41, &q41, 8);

    uint64_t z64 = 0ULL;
    uint32_t z32 = 0u;
    uint16_t w56 = 0xb070u;
    memcpy(b + 0x4a, &z64, 8);
    memcpy(b + 0x52, &z32, 4);
    memcpy(b + 0x56, &w56, 2);
}

/* 7G100 64 KiB 2D tile dimensions (libvulkan_gf.so:0x18fc00, 0x18fcb0, tile_info@0x453940) */
int ls_gf_hw_tile_2d_dims(uint32_t bpp, uint32_t *tw_out, uint32_t *th_out) {
    uint32_t tw = 0u, th = 0u;
    switch (bpp) {
    case 1u:  tw = 256u; th = 256u; break;
    case 2u:  tw = 256u; th = 128u; break;
    case 4u:  tw = 128u; th = 128u; break;
    case 8u:  tw = 128u; th =  64u; break;
    case 16u: tw =  64u; th =  64u; break;
    default:  return -1;
    }
    if (tw_out) *tw_out = tw;
    if (th_out) *th_out = th;
    return 0;
}

static uint32_t ls_next_pow2_u32(uint32_t v) {
    if (v <= 1u) return 1u;
    uint32_t p = 1u;
    while (p < v && p < 0x80000000u) p <<= 1;
    return p;
}

/* Exact port of pil::gf::resource_c::init_layout_tiled_planes (libvulkan_gf.so:0x191ac0..0x191fe0),
 * get_unit_width (0x190050), and get_unit_height (0x1900b0) for single-mip MSAA=1 2D Tiled images:
 *   - Macro-tile (64 KiB): when next_pow2(w) >= tile_w && next_pow2(h) >= tile_h ->
 *       aligned_w = align_up(w, tile_w), aligned_h = align_up(h, tile_h).
 *   - Square sub-tile (small-dimension strip, e.g. 2560x38 menu bar): when either dim <= tile/2 ->
 *       ew = max(unit_w, next_pow2(w)), eh = max(unit_h, next_pow2(h));
 *       if (eh < ew) { aligned_h = eh; aligned_w = align_up(w, eh); }
 *       else         { aligned_w = ew; aligned_h = align_up(h, ew); }
 * Verified 170/170 byte-exact against real libvulkan_gf.so Ring1 GCE captures. */
int ls_gf_hw_tile_2d_aligned_dims(uint32_t width, uint32_t height, uint32_t bpp,
                                  uint32_t *src_tw_out, uint32_t *src_th_out) {
    if (width == 0u || height == 0u || width > 16384u || height > 16384u) return -1;
    uint32_t tile_w = 0u, tile_h = 0u, unit_w = 0u, unit_h = 0u;
    switch (bpp) {
    case 1u:  tile_w = 256u; tile_h = 256u; unit_w = 16u; unit_h = 16u; break;
    case 2u:  tile_w = 256u; tile_h = 128u; unit_w = 16u; unit_h =  8u; break;
    case 4u:  tile_w = 128u; tile_h = 128u; unit_w =  8u; unit_h =  8u; break;
    case 8u:  tile_w = 128u; tile_h =  64u; unit_w =  8u; unit_h =  4u; break;
    case 16u: tile_w =  64u; tile_h =  64u; unit_w =  4u; unit_h =  4u; break;
    default:  return -1;
    }
    uint32_t pw = ls_next_pow2_u32(width);
    uint32_t ph = ls_next_pow2_u32(height);
    uint32_t aw, ah;
    if (pw >= tile_w && ph >= tile_h) {
        aw = (width  + tile_w - 1u) & ~(tile_w - 1u);
        ah = (height + tile_h - 1u) & ~(tile_h - 1u);
    } else {
        uint32_t ew = (pw > unit_w) ? pw : unit_w;
        uint32_t eh = (ph > unit_h) ? ph : unit_h;
        if (eh < ew) {
            aw = (width  + eh - 1u) & ~(eh - 1u);
            ah = eh;
        } else {
            aw = ew;
            ah = (height + ew - 1u) & ~(ew - 1u);
        }
    }
    if (src_tw_out) *src_tw_out = aw;
    if (src_th_out) *src_th_out = ah;
    return 0;
}

/* Fixed-function GCE 2D hardware detile packet (112 B = 28 dwords):
 *   SRC = 2D Tiled uncompressed (is_tiled=1, cf=0) at src_va
 *   DST = 2D Linear (is_tiled=0, cf=0, dst_row_bytes pitch) at dst_va
 * Grounded in libvulkan_gf.so:0x197150 (hw_gce_copy), 0x191ac0 (init_layout_tiled_planes),
 * and offline-verified 112/112 B exact across 170 real Ring1 GCE captures. */
int ls_gf_hw_get_gce_2d_detile_cmds(uint32_t **ppCmd, uint64_t src_va, uint64_t dst_va,
                                    uint32_t width, uint32_t height, uint32_t bpp,
                                    uint32_t pru_gce_fmt, uint32_t dst_row_bytes,
                                    bool dst_l2_stream) {
    if (!ppCmd || !*ppCmd) return -1;
    if (((src_va | dst_va) & 0xffULL) != 0ULL) return -1;
    if ((src_va >> 40) != 0ULL || (dst_va >> 40) != 0ULL) return -1;
    if (width == 0u || height == 0u || width > 16384u || height > 16384u) return -1;
    if (pru_gce_fmt == 0u || pru_gce_fmt > 0x1ffu) return -1;

    uint32_t src_tw = 0u, src_th = 0u;
    if (ls_gf_hw_tile_2d_aligned_dims(width, height, bpp, &src_tw, &src_th) != 0) return -1;
    if (dst_row_bytes < width * bpp || (dst_row_bytes % bpp) != 0u || (dst_row_bytes & 31u) != 0u) return -1;

    uint32_t dst_stride_px = dst_row_bytes / bpp;
    if (dst_stride_px > 0x7fffu || src_tw > 0x7fffu || src_th > 0x7fffu) return -1;

    uint32_t dst_sub256 = ((dst_row_bytes >> 5) & 7u) << 7;
    uint32_t dst_flags  = 0x01003c40u | (dst_l2_stream ? 0x20u : 0u) | dst_sub256;
    uint32_t src_flags  = 0x01003c40u;
    uint32_t fmt_field  = (pru_gce_fmt & 0x1ffu) << 7;

    uint32_t dw[28] = {
        0xb0600000u,
        0x18800001u,
        0x00000000u,
        0x18801806u,
        (uint32_t)((dst_va >> 8) & 0xffffffffULL),
        ((height & 0x7fffu) << 15) | (dst_stride_px & 0x7fffu),
        0x00004000u,
        dst_flags,
        0x00000000u,
        fmt_field,
        0x18803006u,
        (uint32_t)((src_va >> 8) & 0xffffffffULL),
        ((src_th & 0x7fffu) << 15) | (src_tw & 0x7fffu),
        0x00004000u,
        src_flags,
        0x00000000u,
        fmt_field | 0x40u,
        0x18801401u,
        0x00000000u,
        0x18800c01u,
        0x00000000u,
        0x18801001u,
        0x00000000u,
        0xb8820003u,
        (width - 1u) & 0xffffu,
        (height - 1u) & 0xffffu,
        0x00000000u,
        0xb0700000u,
    };
    memcpy(*ppCmd, dw, sizeof dw);
    *ppCmd += 28;
    return 0;
}

/* gf_hw_get_raw_blit_cmds (cmds.dis:0x11d0..0x14da):
 *   - rb_index=0 (RB_INDEX_GFX): 20 B per <= 0x1fffffc (~32 MiB) linear DMA copy chunk
 *   - rb_index=1 (RB_INDEX_GCE): 88 B per 2D DMA block (256 MiB / rows*16 KiB / 1..16383 B tail);
 *                                requires 256-byte aligned src_va & dst_va and 88 B gce_blt template */
void ls_gf_hw_get_raw_blit_cmds(uint32_t **ppCmd, uint32_t rb_index,
                                uint64_t src_va, uint64_t dst_va,
                                uint32_t size, void *gce_blt, bool enable_gl2) {
    if (!ppCmd || !*ppCmd || size == 0) return;
    uint8_t *p = (uint8_t *)(*ppCmd);

    if (rb_index == 0) {
        uint32_t rem = size;
        while (rem > 0) {
            uint32_t chunk = (rem > 0x1fffffcu) ? 0x1fffffcu : rem;
            uint32_t dw0 = 0x80000000u | (chunk & 0x01ffffffu);
            uint32_t dw1 = (uint32_t)(src_va & 0xffffffffu);
            uint32_t dw2 = ((uint32_t)(enable_gl2 ? 1u : 0u) << 23) |
                           (((uint32_t)(src_va >> 32) & 0xffu) << 24);
            uint32_t dw3 = (uint32_t)(dst_va & 0xffffffffu);
            uint32_t dw4 = (((uint32_t)(dst_va >> 32) & 0xffu) << 24);
            memcpy(p + 0,  &dw0, 4);
            memcpy(p + 4,  &dw1, 4);
            memcpy(p + 8,  &dw2, 4);
            memcpy(p + 12, &dw3, 4);
            memcpy(p + 16, &dw4, 4);
            p += 20;
            src_va += chunk;
            dst_va += chunk;
            rem    -= chunk;
        }
        *ppCmd = (uint32_t *)p;
        return;
    }

    if (rb_index != 1 || !gce_blt || (((src_va | dst_va) & 0xffULL) != 0ULL)) return;

    uint32_t rem = size;
    while (rem > 0x10000000u) {
        memcpy(p, gce_blt, 0x58);
        uint32_t d14, d30;
        uint16_t w24, w40;
        uint64_t q48;
        memcpy(&d14, p + 0x14, 4);
        d14 = (d14 & 0xc0000000u) | 0x20004000u;
        memcpy(p + 0x14, &d14, 4);
        memcpy(&w24, p + 0x24, 2);
        w24 = (uint16_t)((w24 & 0x7fu) | 0x80u);
        memcpy(p + 0x24, &w24, 2);
        memcpy(&d30, p + 0x30, 4);
        d30 = (d30 & 0xc0000000u) | 0x20004000u;
        memcpy(p + 0x30, &d30, 4);
        memcpy(&q48, p + 0x48, 8);
        q48 = (q48 & 0xffff0000ffff0000ULL) | 0x00003fff00003fffULL;
        memcpy(p + 0x48, &q48, 8);
        memcpy(&w40, p + 0x40, 2);
        w40 = (uint16_t)((w40 & 0x7fu) | 0x80u);
        memcpy(p + 0x40, &w40, 2);
        uint32_t src_sh = (uint32_t)(src_va >> 8);
        uint32_t dst_sh = (uint32_t)(dst_va >> 8);
        memcpy(p + 0x2c, &src_sh, 4);
        memcpy(p + 0x10, &dst_sh, 4);
        p      += 0x58;
        src_va += 0x10000000ULL;
        dst_va += 0x10000000ULL;
        rem    -= 0x10000000u;
    }

    if (rem > 0x3fffu) {
        uint32_t rows = rem >> 14;
        uint32_t rbits = (rows & 0x7fffu) << 15;
        memcpy(p, gce_blt, 0x58);
        uint32_t d14, d30;
        uint16_t w24, w40;
        uint16_t w48 = 0x3fffu;
        uint16_t w4c = (uint16_t)(rows - 1u);
        memcpy(&d14, p + 0x14, 4);
        d14 = (d14 & 0xc0000000u) | 0x4000u | rbits;
        memcpy(p + 0x14, &d14, 4);
        memcpy(&w24, p + 0x24, 2);
        w24 = (uint16_t)((w24 & 0x7fu) | 0x80u);
        memcpy(p + 0x24, &w24, 2);
        memcpy(&d30, p + 0x30, 4);
        d30 = (d30 & 0xc0000000u) | 0x4000u | rbits;
        memcpy(p + 0x30, &d30, 4);
        memcpy(p + 0x48, &w48, 2);
        memcpy(p + 0x4c, &w4c, 2);
        memcpy(&w40, p + 0x40, 2);
        w40 = (uint16_t)((w40 & 0x7fu) | 0x80u);
        memcpy(p + 0x40, &w40, 2);
        uint32_t src_sh = (uint32_t)(src_va >> 8);
        uint32_t dst_sh = (uint32_t)(dst_va >> 8);
        memcpy(p + 0x2c, &src_sh, 4);
        memcpy(p + 0x10, &dst_sh, 4);
        p += 0x58;
        uint32_t adv = rem & 0xffffc000u;
        src_va += adv;
        dst_va += adv;
        rem    &= 0x3fffu;
    }

    if (rem > 0u) {
        memcpy(p, gce_blt, 0x58);
        uint32_t src_sh = (uint32_t)(src_va >> 8);
        uint32_t dst_sh = (uint32_t)(dst_va >> 8);
        uint16_t w14, w24, w30, w40;
        uint16_t w48 = (uint16_t)(rem - 1u);
        uint16_t r15 = (uint16_t)(rem & 0x7fffu);
        memcpy(p + 0x10, &dst_sh, 4);
        memcpy(p + 0x2c, &src_sh, 4);
        memcpy(p + 0x48, &w48, 2);
        memcpy(&w14, p + 0x14, 2);
        w14 = (uint16_t)((w14 & 0x8000u) | r15);
        memcpy(p + 0x14, &w14, 2);
        memcpy(&w24, p + 0x24, 2);
        w24 = (uint16_t)((w24 & 0x7fu) | 0x80u);
        memcpy(p + 0x24, &w24, 2);
        memcpy(&w30, p + 0x30, 2);
        w30 = (uint16_t)((w30 & 0x8000u) | r15);
        memcpy(p + 0x30, &w30, 2);
        memcpy(&w40, p + 0x40, 2);
        w40 = (uint16_t)((w40 & 0x7fu) | 0x80u);
        memcpy(p + 0x40, &w40, 2);
        p += 0x58;
    }

    *ppCmd = (uint32_t *)p;
}

static uint32_t g_ifence_seq[3] = { 0, 0, 0 };
void ls_gf_reset_ifence_seq(void) {
    g_ifence_seq[0] = g_ifence_seq[1] = g_ifence_seq[2] = 0;
}

/* gf_hw_get_ifence_wait_cmds (cmds.dis:0x08e0..0x0de8):
 *   - rb_index=0, enable_gl2=false: 14 dwords (56 B) GFX pipe-drain internal fence
 *   - rb_index=1, enable_gl2=false: 28 dwords (112 B) GCE 4-stage pipe-drain internal fence
 *   - rb_index=1, enable_gl2=true : 47 dwords (188 B) GCE GL2 flush (0xb7851004) + 4-stage pipe-drain */
void ls_gf_hw_get_ifence_wait_cmds(uint32_t **dma_ptr, uint32_t rb_index,
                                   uint64_t dummy_va, bool enable_gl2) {
    if (!dma_ptr || !*dma_ptr) return;
    uint8_t  hi   = (uint8_t)((dummy_va >> 32) & 0xffu);
    uint32_t lo   = (uint32_t)(dummy_va & 0xffffffffu);
    uint32_t w_hi = 0x00000200u | ((uint32_t)hi << 24);

    if (rb_index == 0 && !enable_gl2) {
        g_ifence_seq[0] = (g_ifence_seq[0] + 1u) & 0xffu;
        uint16_t t1 = (uint16_t)(0x200u + g_ifence_seq[0] + 1u);
        uint16_t t2 = (uint16_t)(0x200u + g_ifence_seq[0] + 2u);
        uint32_t dw[14] = {
            0x2a001101u, (uint32_t)t1, 0x1001be02u, lo, w_hi,
            (uint32_t)t1 | (0x3a00u << 16), (uint32_t)t1 | (0x3a01u << 16),
            0x2a001101u, (uint32_t)t2, 0x1001be02u, lo, w_hi,
            (uint32_t)t2 | (0x3a00u << 16), (uint32_t)t2 | (0x3a01u << 16),
        };
        memcpy(*dma_ptr, dw, sizeof dw);
        *dma_ptr += 14;
        return;
    }

    if (rb_index == 1) {
        g_ifence_seq[1] = (g_ifence_seq[1] + 1u) & 0xffu;
        uint32_t base = 0x200u + g_ifence_seq[1];
        uint32_t *out = *dma_ptr;

        if (enable_gl2) {
            uint16_t g0 = (uint16_t)base;
            uint16_t g1 = (uint16_t)(base + 1u);
            uint32_t gl2_dw[19] = {
                0x1001be02u, lo, w_hi,
                0x2ab01101u, (uint32_t)g0,
                (uint32_t)g0 | (0x3a80u << 16), (uint32_t)g0 | (0x3a81u << 16),
                0xb7851004u, 0u, 0u, 0xffffffffu, 0u,
                0x1001be02u, lo, w_hi,
                0x2ab01101u, (uint32_t)g1,
                (uint32_t)g1 | (0x3a80u << 16), (uint32_t)g1 | (0x3a81u << 16),
            };
            memcpy(out, gl2_dw, sizeof gl2_dw);
            out  += 19;
            base += 2u;
        }

        uint16_t t1 = (uint16_t)(base + 1u);
        uint16_t t2 = (uint16_t)(base + 2u);
        uint16_t t3 = (uint16_t)(base + 3u);
        uint16_t t4 = (uint16_t)(base + 4u);
        uint32_t dw[28] = {
            0x2ab01101u, (uint32_t)t1, 0x1001be02u, lo, w_hi,
            (uint32_t)t1 | (0x3a80u << 16), (uint32_t)t1 | (0x3a81u << 16),
            0x2ab01101u, (uint32_t)t2, 0x1001be02u, lo, w_hi,
            (uint32_t)t2 | (0x3a80u << 16), (uint32_t)t2 | (0x3a81u << 16),
            0x2a801101u, (uint32_t)t3, 0x1001be02u, lo, w_hi,
            (uint32_t)t3 | (0x3a80u << 16), (uint32_t)t3 | (0x3a81u << 16),
            0x2a801101u, (uint32_t)t4, 0x1001be02u, lo, w_hi,
            (uint32_t)t4 | (0x3a80u << 16), (uint32_t)t4 | (0x3a81u << 16),
        };
        memcpy(out, dw, sizeof dw);
        out += 28;
        *dma_ptr = out;
    }
}

/* gf_hw_get_do_auto_clear_cmds (cmds.dis:0x0df0..0x0f32):
 * Clears [start_addr_in_dpa .. end_addr_in_dpa) in the hardware CF/CL table (fill_size bytes).
 * Emits 24 dwords (96 B) preamble + 4 dwords (16 B) per <= 0x1ffff-byte fill chunk. */
void ls_gf_hw_get_do_auto_clear_cmds(uint32_t **ppCmd, uint64_t dummy_va,
                                     uint64_t start_addr_in_dpa, uint64_t end_addr_in_dpa,
                                     int fill_size) {
    if (!ppCmd || !*ppCmd) return;
    uint32_t *out = *ppCmd;
    uint32_t s6   = (uint32_t)(start_addr_in_dpa >> 6);
    uint32_t e6   = (uint32_t)(end_addr_in_dpa >> 6);
    uint32_t dlo  = (uint32_t)dummy_va;
    uint32_t dhi  = 0x00000200u | (((uint32_t)(dummy_va >> 32) & 0xffu) << 24);

    uint32_t hdr[24] = {
        0xb8001004u, s6,  0u,          e6,
        0u,          0xb8000004u, s6,  0u,
        e6,          0u,  0x1001be02u, dlo,
        dhi,         0x2a001101u, 0x00005000u, 0x3a005000u,
        0x3a015000u, 0x1001be02u, dlo, dhi,
        0x2a001101u, 0x00005001u, 0x3a005001u, 0x3a015001u,
    };
    memcpy(out, hdr, sizeof hdr);
    out += 24;

    uint64_t addr = start_addr_in_dpa;
    int rem = fill_size;
    while (rem > 0) {
        int chunk = (rem > 0x1fffe) ? 0x1ffff : rem;
        rem -= chunk;
        uint32_t w0 = 0xb0300003u | (((uint32_t)chunk & 0x1ffffu) << 3);
        uint32_t w1 = (uint32_t)addr;
        uint32_t w2 = 0x00a00000u | (((uint32_t)(addr >> 32) & 0xffu) << 24);
        uint32_t w3 = 0u;
        out[0] = w0; out[1] = w1; out[2] = w2; out[3] = w3;
        out += 4;
        addr += (uint64_t)(int64_t)chunk;
    }
    *ppCmd = out;
}

/* Exact port of gf_hw_cmds.o:0x1920..0x1a34 (gf_hw_get_vcmd_fill_indicator_and_end_cmds) */
void ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds(uint32_t **p_cmd_va, uint32_t cmd_size,
                                                   int proc_id, uint32_t vm_node_offset,
                                                   uint64_t fence_va, uint64_t fence_value) {
    uint32_t *cb = *p_cmd_va;
    uint32_t nwords = cmd_size >> 2;

    uint32_t p4 = (uint32_t)proc_id & 0xfu;
    uint32_t shifted = p4 << 15;
    uint32_t d0 = shifted | 0xb8005004u;
    uint8_t  b2 = (uint8_t)((shifted >> 16) | 0x20u);
    d0 = (d0 & 0xff00ffffu) | ((uint32_t)b2 << 16);

    cb[0] |= 0x1800u;
    cb[1]  = d0;
    cb[2]  = 0u;
    cb[3]  = 0u;
    cb[4]  = vm_node_offset;
    cb[5]  = ((uint32_t)(((uint32_t)proc_id << 4) & 0xffu)) << 24;

    cb[6] |= 0x1814u;
    cb[7]  = 0u;
    cb[8]  = 0u;
    cb[9]  = 0u;
    cb[10] = 0u;
    cb[11] = 0u;

    cb[12] |= 0x1828u;
    cb[13]  = 0x20481054u;
    cb[14]  = (uint32_t)(fence_va & 0xffffffffULL);
    cb[15]  = ((uint32_t)((fence_va >> 32) & 0xffULL)) << 24;
    cb[16]  = (uint32_t)(fence_value & 0xffffffffULL);
    cb[17]  = (uint32_t)(fence_value >> 32);

    cb[nwords - 6] |= 0x183cu;
    cb[nwords - 5]  = 0x1u;
}
