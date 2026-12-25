/*
 * ls_hw_primitives.h - Pure-C hardware register & command-packet primitives for Lisuan 7G100.
 *
 * Reconstructed from lisuangpu-dkms-262.2.0.56 headers (gf_hw_cmds.h / gf_hw_misc.h,
 * Dual MIT/GPLv2) and verified bit-for-bit offline against gf_hw_cmds.o & gf_hw_misc.o
 * via verify_hw_primitives.c.
 *
 * Compiles identically in macOS kernel (LsDRM.kext) and macOS userspace tests.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* OS abstraction callbacks supplied by either LsDRM.kext or userspace test harness */
typedef struct ls_hw_ops {
    uint32_t (*mmio_r32)(const volatile uint8_t *addr);
    void     (*mmio_w32)(volatile uint8_t *addr, uint32_t val);
    void    *(*zalloc)(size_t bytes);
    void     (*zfree)(void *ptr);
    void     (*msleep)(uint32_t ms); /* optional; used by MCU mailbox sensor polling */
    void     (*udelay)(uint32_t us); /* optional; used by gf_reset_hw microsecond waits */
} ls_hw_ops;

/* Hardware telemetry structs matching gf_hw_misc.h (lisuangpu-dkms-262.2.0.56) */
typedef struct ls_gf_module_clk {
    uint32_t cgm_clk;
    uint32_t gl2_clk;
    uint32_t gpc_clk;
    uint32_t vdd0_clk;
    uint32_t vdd1_clk;
    uint32_t vem_clk;
    uint32_t mhb_clk;
} ls_gf_module_clk;

typedef struct ls_gf_voltage {
    uint32_t engine_voltage;
    uint32_t soc_voltage;
    uint32_t total_power;
    uint32_t engine_power;
    uint32_t mem_power;
} ls_gf_voltage;

typedef struct ls_gf_therm {
    uint32_t therm[6];
    uint32_t therm_max_recorded[6];
    uint32_t hit_high_temp_range;
    uint32_t _pad;
} ls_gf_therm;

void ls_hw_set_ops(const ls_hw_ops *ops);

/* Command types matching gf_hw_cmds.h */
enum ls_gf_cmd_type {
    LS_GF_CMD_TYPE_GFX = 0,
    LS_GF_CMD_TYPE_GCE = 1,
    LS_GF_CMD_TYPE_VEM = 2,
};

/* ---- From gf_hw_misc.o (MMIO / MMU / MHB / RingBuffer / IRQ / PTE) ---- */
void ls_gf_init_pwm_setting(uint8_t *mmio, bool enable_hw_cg, bool is_virtfn);
void ls_gf_pci_mem_config_init(uint8_t *mmio, bool enable_hw_cg, bool is_virtfn);
int  ls_gf_hw_mhb_init(uint8_t *mmio, uint32_t vram_mb, uint32_t cl_base, uint32_t cl_size,
                       uint32_t mhu_disable_mask, int mhb_num, bool is_virtfn);
int  ls_gf_init_rb_hw(int rb_index, uint8_t *mmio, bool is_virtfn,
                      uint64_t rb_va, uint64_t rb_size,
                      uint8_t **start_reg, uint8_t **size_reg,
                      uint8_t **head_reg, uint8_t **tail_reg);
void ls_gf_set_mmu_pid_0_entry(uint8_t *mmio, int idx, uint32_t pid0_entry_start);
void ls_gf_set_mmu_bypass_begin(uint8_t *mmio, uint32_t begin);
void ls_gf_set_mmu_bypass_end(uint8_t *mmio, uint32_t end);
void ls_gf_mmu_bypass_inv(uint8_t *mmio);
void ls_gf_set_mhb_fb_vf(uint8_t *mmio, uint32_t fb_base, uint32_t fb_size);
void ls_gf_hw_init_tlb_level0_pte(uint32_t *pte, uint32_t valid, uint32_t sec,
                                  uint32_t fb_pcie, uint32_t cpu_snoop, uint32_t addr);
void ls_gf_hw_init_tlb_level1_pte(uint32_t *pte, uint32_t valid, uint32_t sec,
                                  uint32_t fb_pcie, uint32_t cpu_snoop, uint32_t page_block,
                                  uint32_t page_size, uint32_t addr);
void ls_gf_hw_init_tlb_level2_pte(uint32_t *pte, uint32_t valid, uint32_t sec,
                                  uint32_t fb_pcie, uint32_t cpu_snoop, uint32_t addr);
/* 7G100 IRQ Int_Reg1 bitmask (gf_hw_misc.h:74-113 struct irq_Int_Reg1) */
#define LS_GF_IRQ_BIT_MAILBOX      0x00000001u /* MCU thermal high-temp alert */
#define LS_GF_IRQ_BIT_PHB          0x00000010u /* Ring0/Ring1 EFENCE completion IRQ (Vector 0) */
#define LS_GF_IRQ_BIT_DPE          0x00000040u /* Display Engine IRQ (Vector 1, opt-in) */
#define LS_GF_IRQ_BIT_MHU_PAGEERR  0x00800000u /* 6x MHB + PHB PageFault / Cl_illegal (Vector 1) */
#define LS_GF_IRQ_MASK_VPU         0x3c000000u /* VPU VCMD bits - MUST remain masked (userspace polled) */

/* 7G100 DPE INTR_OFFSET=0xad20 bitmasks (INTR_register.h:88-321, disp_intr.c:95-194) */
#define LS_GF_DPE_MASK_VSYNC       0x000000f0u /* bits 4..7: Int_Vsynca..d */
#define LS_GF_DPE_MASK_HPD         0x00111100u /* bits 8,12,16,20: Int_Dpa..d_Hpd */
#define LS_GF_DPE_MASK_VSYNC_HPD   (LS_GF_DPE_MASK_VSYNC | LS_GF_DPE_MASK_HPD)

typedef struct ls_gf_mhb_fault_summary {
    uint32_t pf_count;
    uint32_t cl_ill_count;
    uint32_t phb_l0_pf_count;
    uint32_t last_mhb;
    uint32_t last_procid;
    uint32_t last_inv_levels; /* bit0=L0, bit1=L1, bit2=L2 */
    uint32_t last_engine_id;
    uint32_t last_cl_addr;
    uint64_t last_gpuva;
} ls_gf_mhb_fault_summary;

typedef void (*ls_msi_toggle_fn)(void *ctx, int enable);

void ls_gf_interrupt_enable(uint8_t *mmio, uint32_t is_virtfn);
void ls_gf_interrupt_enable_mask(uint8_t *mmio, uint32_t mask1, uint32_t mask2);
void ls_gf_interrupt_disable(uint8_t *mmio, uint32_t is_virtfn);
int  ls_gf_msi_sync_mmio(uint8_t *mmio, uint32_t addr_lo, uint16_t data,
                         uint32_t adr_64bit, uint32_t msi_mm_en, uint32_t msi_enable,
                         uint32_t is_virtfn, ls_msi_toggle_fn toggle_msi_cb, void *cb_ctx,
                         uint32_t *latched_addr_hi_out, uint32_t *latched_addr_lo_out,
                         uint32_t *latched_data_out);
void ls_gf_get_hw_irq(uint8_t *mmio, uint32_t *shadow_reg1, uint32_t *reg1, uint32_t *shadow_reg2);
void ls_gf_clear_hw_irq(uint8_t *mmio, const uint32_t *shadow_reg1, const uint32_t *shadow_reg2, uint32_t is_virtfn);
void ls_gf_clear_fence_irq(uint8_t *mmio);
void ls_gf_clear_mail_box_irq_flag(uint8_t *mmio);
void ls_gf_handle_mhb_irq(uint8_t *mmio, uint32_t is_virtfn, uint32_t virtfn_id,
                          uint32_t mhb_num, ls_gf_mhb_fault_summary *out);
uint32_t ls_gf_dpe_clear_intr_status(uint8_t *mmio);
void ls_gf_dpe_set_intr_enable(uint8_t *mmio, uint32_t mask, int enable);
void ls_gf_dpe_decode_vsync_hpd(uint32_t raw_st, uint32_t *vsync_mask_out, uint32_t *hpd_mask_out);
void ls_gf_get_time_stamp(uint8_t *mmio, uint32_t *hi, uint32_t *low);
void ls_gf_map_cf_buffer(uint8_t *mmio);

/* ---- From gf_hw_misc.o (MCU Mailbox Telemetry / Sensors: misc.dis:0x7c0..0xed0) ---- */
void     ls_gf_get_hw_fm_version(uint8_t *mmio, char buf[32]);
int      ls_gf_parse_fm_version(uint8_t *mmio, uint8_t *major, uint8_t *minor, uint8_t *patch);
uint32_t ls_gf_get_hw_fm_mem_code(uint8_t *mmio);
void     ls_gf_get_hw_fm_build_time(uint8_t *mmio, char buf[32]);
int  ls_gf_query_hw_clk(uint8_t *mmio, ls_gf_module_clk *out);
int  ls_gf_query_hw_voltage(uint8_t *mmio, ls_gf_voltage *out);
int  ls_gf_query_hw_therm_fan_speed(uint8_t *mmio, uint32_t *speed_out);
int  ls_gf_query_hw_therm(uint8_t *mmio, ls_gf_therm *out);
void ls_gf_get_hw_clk(uint8_t *mmio, ls_gf_module_clk *out);
void ls_gf_get_hw_voltage(uint8_t *mmio, ls_gf_voltage *out);
void ls_gf_get_hw_therm_fan_speed(uint8_t *mmio, uint32_t *speed_out);
void ls_gf_get_hw_therm(uint8_t *mmio, ls_gf_therm *out);
int  ls_gf_get_hw_max_temp_c(uint8_t *mmio, uint32_t *max_temp_c_out);
int  ls_gf_query_boost_cap(uint8_t *mmio, uint32_t out_words6[6]);
void ls_gf_set_boost_lock(uint8_t *mmio, uint32_t enable);
/* 1.3.70 M2 Admin primitives (fan control, 18-channel PVT telemetry, read-only SPI probe) */
int      ls_gf_set_hw_fan_mode(uint8_t *mmio, uint32_t mode, uint32_t speed_pct);
uint32_t ls_gf_get_hw_fan_mode_raw(uint8_t *mmio);
int      ls_gf_query_hw_pvt18(uint8_t *mmio, uint32_t lvt[6], uint32_t ulvt[6], uint32_t svt[6]);
int      ls_gf_spi_read_jedec_id(uint8_t *mmio, uint32_t *jedec_out);
int      ls_gf_spi_read_words(uint8_t *mmio, uint32_t addr24, uint32_t *dst_words, uint32_t nwords);
void ls_gf_reset_hw(uint8_t *mmio, uint32_t is_virtfn, uint32_t virtfn_id, uint8_t crtc_index);

/* ---- From gf_hw_cmds.o (RingBuffer command packet emitters) ---- */
void     ls_gf_init_cmd_template(void **p_tmpl, uint32_t slc_mask);
void     ls_gf_deinit_cmd_template(void **p_tmpl);
int      ls_gf_hw_init_save_restore_cmds(uint32_t rb_index, void **save, void **restore, uint64_t dummy_gpuva);
void     ls_gf_hw_get_init_gpu_state_cmds(uint32_t **p_rb_tail, void *cmd_tmpl, bool is_virtfn, bool en_new_cl_clr);
uint32_t ls_gf_hw_get_job_run_rb_size(uint32_t job_dma_count, bool is_virtfn, enum ls_gf_cmd_type cmd_type);
void     ls_gf_hw_get_job_run_begin_cmds(uint8_t **p_rb_space, int job_procid, void *cmd_tmpl, enum ls_gf_cmd_type cmd_type);
void     ls_gf_hw_get_job_run_dma_cmds(uint8_t **p_rb_space, int dma_idb1_index, uint32_t dma_idb_type,
                                       uint32_t dma_size_in_byte, uint64_t dma_gpu_va, bool is_virtfn, void *cmd_tmpl);
void     ls_gf_hw_get_job_run_fence_cmds(uint8_t **p_rb_space, bool fill_cmd_only, uint64_t fence_va,
                                         uint64_t ring_fence_value, void *cmd_tmpl, enum ls_gf_cmd_type cmd_type);
void     ls_gf_hw_get_job_run_end_cmds(uint8_t **p_rb_space, int job_procid, uint8_t *rb_space_orig,
                                       uint32_t rb_size, void *cmd_tmpl);
void     ls_gf_send_skip_cmd(char **p_rb_ptr, uint32_t skip_size, uint32_t rb_index,
                             uint64_t ksave_va, uint64_t ksave_size,
                             uint64_t krestore_va, uint64_t krestore_size, void *cmd_tmpl);
int      ls_gf_get_tlb_inv_cmd(uint32_t **dma_ptr, uint32_t rb_index, int procid,
                               uint64_t vm_node_offset, uint64_t dummy_vm_node_offset,
                               uint32_t cur_vm_L0_dirty, uint32_t cur_vm_L1_dirty,
                               uint32_t cur_vm_L2_dirty, uint32_t bypass_L2_dirty);
void     ls_gf_reset_tlb_seq(void);
enum ls_gf_gce_cmd_kind {
    LS_GF_GCE_HOST_DATA_UPLOAD = 0,
    LS_GF_GCE_CLR_CMDS         = 1,
    LS_GF_GCE_BLT_CMDS         = 2,
};

uint32_t ls_gf_hw_get_gce_cmd_size(uint32_t kind);
void     ls_gf_hw_init_gce_blt_cmds(void **p_gce_blt);
int      ls_gf_hw_tile_2d_dims(uint32_t bpp, uint32_t *tw_out, uint32_t *th_out);
int      ls_gf_hw_tile_2d_aligned_dims(uint32_t width, uint32_t height, uint32_t bpp,
                                       uint32_t *src_tw_out, uint32_t *src_th_out);
int      ls_gf_hw_get_gce_2d_detile_cmds(uint32_t **ppCmd, uint64_t src_va, uint64_t dst_va,
                                         uint32_t width, uint32_t height, uint32_t bpp,
                                         uint32_t pru_gce_fmt, uint32_t dst_row_bytes,
                                         bool dst_l2_stream);
void     ls_gf_hw_get_raw_blit_cmds(uint32_t **ppCmd, uint32_t rb_index,
                                    uint64_t src_va, uint64_t dst_va,
                                    uint32_t size, void *gce_blt, bool enable_gl2);
void     ls_gf_hw_get_ifence_wait_cmds(uint32_t **dma_ptr, uint32_t rb_index,
                                       uint64_t dummy_va, bool enable_gl2);
void     ls_gf_hw_get_do_auto_clear_cmds(uint32_t **ppCmd, uint64_t dummy_va,
                                         uint64_t start_addr_in_dpa, uint64_t end_addr_in_dpa,
                                         int fill_size);
void     ls_gf_reset_ifence_seq(void);
void     ls_gf_hw_get_vcmd_fill_indicator_and_end_cmds(uint32_t **p_cmd_va, uint32_t cmd_size,
                                                       int proc_id, uint32_t vm_node_offset,
                                                       uint64_t fence_va, uint64_t fence_value);

#ifdef __cplusplus
}
#endif
