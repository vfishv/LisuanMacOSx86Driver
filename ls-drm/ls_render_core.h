/*
 * ls_render_core.h - Kernel-safe, OS-agnostic Stage 1B render engine for Lisuan 7G100.
 *
 * Implements the core render-only KMD path (vram_only=1, CPU 3-level PT updates,
 * GFX Ring0 submission, GEM/VA/Context/Sync management) ported from
 * lisuangpu-dkms-262.2.0.56 (Dual MIT/GPLv2) on top of bit-for-bit verified
 * ls_hw_primitives.{h,c}.
 *
 * Compiles cleanly in both macOS 15 kernel (LsDRM.kext) and macOS userspace
 * offline end-to-end verification harness.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../ls-vk-bridge/ls_drm_uapi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- UAPI ioctl parameter structs (exact match to lisuan_drm.h & umd_kmd_share.h) ---- */
typedef struct ls_gem_create_uapi {
    uint64_t sizeInByte, align;
    uint32_t priority, buffer, compressFormat, is_present, is_tiled, usage_hint, preferredDomain, flags;
} ls_gem_create_uapi;

typedef struct ls_gem_map_gpuva_uapi {
    uint64_t map_offset, map_size, min_addr_hint, max_addr_hint, driver_protection;
    uint32_t protection_flag, buffer;
    uint64_t gpu_va;
} ls_gem_map_gpuva_uapi;

typedef struct ls_gem_free_gpuva_uapi {
    uint64_t map_offset, map_size;
    uint32_t map_buffer, pad;
} ls_gem_free_gpuva_uapi;

typedef struct ls_make_resident_uapi {
    uint32_t flags, buffer;
} ls_make_resident_uapi;

typedef struct ls_gem_map_offset_uapi {
    uint32_t buffer, pad;
    uint64_t offset;
    uint32_t fault_map, premap_num;
} ls_gem_map_offset_uapi;

typedef struct ls_ctx_alloc_uapi {
    uint32_t ring_buffer, gpu_device, priority, type, flag, context;
} ls_ctx_alloc_uapi;

typedef struct ls_ctx_free_uapi {
    uint32_t context, pad;
} ls_ctx_free_uapi;

typedef struct ls_sync_create_uapi {
    uint32_t ring_buffer, sync_object_handle;
    uint64_t gpu_va, virtual_address;
    uint32_t buffer_handle, pad;
} ls_sync_create_uapi;

typedef struct ls_sync_destroy_uapi {
    uint32_t sync_object_handle, buffer_handle;
} ls_sync_destroy_uapi;

typedef struct ls_sync_signal_uapi {
    uint32_t context, sync_object_handle;
    uint64_t fence_value;
} ls_sync_signal_uapi;

typedef struct ls_dma_info_uapi {
    uint64_t dma_gpu_va;
    uint32_t dma_size_in_byte;
    uint32_t idb_type;
    uint32_t idb1_index;
    uint32_t _pad0;
    uint64_t preempt_chip_image_gpu_va;
    uint32_t preempt_chip_image_size_in_byte;
    uint32_t reserved[16];
} ls_dma_info_uapi;

typedef struct ls_job_bo_list_uapi {
    uint32_t bo_count;
    uint32_t pad;
    uint64_t bo_handle_list;
    uint64_t bo_op_list;
} ls_job_bo_list_uapi;

typedef struct ls_syncobj_submit_uapi {
    uint32_t syncobj_count;
    uint32_t pad;
    uint64_t syncobj; /* user/kernel ptr to uint32_t[syncobj_count] */
    uint64_t points;  /* user/kernel ptr to uint64_t[syncobj_count] (optional) */
} ls_syncobj_submit_uapi;

/* 1.3.65 Opt-in atomic post-reset/S3 chip-init epoch gate flags in ls_submit_cmd_uapi.dma_flag.
 * Clients leaving dma_flag==0 (e.g. legacy Bridge ICD) never opt in and keep identical behavior. */
#define LS_CS_FLAG_EPOCH_OPTIN (1u << 30) /* VM opts into kernel post-reset/S3 epoch enforcement */
#define LS_CS_FLAG_EPOCH_ACK   (1u << 31) /* Submit includes cold chip-state init for the current epoch */

/* Matches lisuan_drm.h:205-219 through wait_objects (+0x00..+0x5f = 96 B; full ioctl is 144 B with dec/enc_para) */
typedef struct ls_submit_cmd_uapi {
    uint32_t               context, dma_count, dma_flag, pad;
    uint64_t               dma_info;       /* +0x10: user/kernel ptr to ls_dma_info_uapi[dma_count] */
    ls_job_bo_list_uapi    bo_list_info;   /* +0x18..+0x2f */
    ls_syncobj_submit_uapi signal_objects; /* +0x30..+0x47 */
    ls_syncobj_submit_uapi wait_objects;   /* +0x48..+0x5f */
} ls_submit_cmd_uapi;

typedef struct ls_reserve_gpuva_uapi {
    uint64_t base, min, max, size_in_bytes, driver_protection;
    uint64_t paging_fence_value, virtual_address;
} ls_reserve_gpuva_uapi;

typedef struct ls_query_vram_uapi {
    uint32_t query_segment;
    uint64_t current_usage, budget;
} ls_query_vram_uapi;

typedef struct ls_render_env {
    uint8_t  *mmio_base;
    uint8_t  *vram_cpu_base;    /* CPU-mapped BAR0 visible VRAM (WC) */
    uint64_t  visual_vram_size; /* e.g., 256 MiB */
    uint64_t  total_vram_size;  /* e.g., 12 GiB */
    uint64_t  vram_reserve_low; /* e.g., 32 MiB reserved for GOP framebuffer! */
    uint32_t  slc_mask;
    uint32_t  mhb_num;
    uint32_t  cl_size;
    uint32_t  mhu_disable_mask;
    uint32_t  init_mhb_pci;     /* 1 = run gf_hw_mhb_init + gf_pci_mem_config_init (lisuan_device.c:635-643) */
    struct ls_adapter_info card_info;
    int      (*copyin_fn)(uint64_t uaddr, void *kdst, size_t len);
    int      (*copyout_fn)(const void *ksrc, uint64_t uaddr, size_t len);
    void     (*udelay_fn)(uint32_t us);
    uint64_t (*now_ns_fn)(void);
    /* Optional host system-RAM BO backend (dom=3/4, lisuan_vm_cpu.c:201-211) */
    void    *(*sysmem_alloc_fn)(uint64_t size, void **cpu_ptr_out);
    void     (*sysmem_free_fn)(void *sys_handle);
    uint64_t (*sysmem_page_pa_fn)(void *sys_handle, uint64_t page_index);
} ls_render_env;

typedef struct ls_render_dev ls_render_dev;
struct ls_hw_ops;

void           ls_render_bind_ops(const struct ls_hw_ops *ops);
ls_render_dev *ls_render_create(const ls_render_env *env);
void           ls_render_destroy(ls_render_dev *dev);

/* Submit hardware init sequence (bypass MMU, MHB_FB_VF, Ring0 HW + initial GPU state) */
int ls_render_hw_init(ls_render_dev *dev);
int ls_render_alloc_vram_fixed(ls_render_dev *dev, uint64_t size, uint64_t align,
                               uint64_t *vram_off_out, uint64_t *bypass_va_out);
int ls_render_get_owner_vm_mmu(ls_render_dev *dev, uint64_t owner_id,
                               int *proc_id_out, uint32_t *l0_off_shr9_out);
/* 1.3.37 VPU lock-split procid pin/unpin (always called under gLock):
 * pins hw_pid_vpu_pins[proc_id] so Ring0/Ring1 LRU eviction cannot steal the
 * hardware procid while VC9000D/VC9000E executes outside gLock. */
int  ls_render_vpu_pin_vm_mmu(ls_render_dev *dev, uint64_t owner_id,
                              int *proc_id_out, uint32_t *l0_off_shr9_out);
void ls_render_vpu_unpin_procid(ls_render_dev *dev, int proc_id);

/* Dispatch GF_* ioctls (cmd_idx = 0x00..0x24) */
int ls_render_gf_ioctl(ls_render_dev *dev, uint32_t cmd_idx, void *data);
int ls_render_gem_close(ls_render_dev *dev, uint32_t handle);

/* Per-process ownership for automatic cleanup on close() + Activity Monitor GPU time attribution */
void ls_render_set_owner(ls_render_dev *dev, uint64_t owner_id);
void ls_render_set_owner_proc(ls_render_dev *dev, uint64_t owner_id, int32_t bsd_pid, const char *proc_name);
void ls_render_release_owner(ls_render_dev *dev, uint64_t owner_id);

/* Per-PID GPU execution time accounting (for macOS Activity Monitor via IOAccelSubmitter2) */
typedef struct ls_proc_usage {
    int32_t  pid;
    uint32_t reserved;
    uint64_t accumulated_gpu_ns;
    uint64_t last_submit_abs;
    char     proc_name[32];
} ls_proc_usage;

void     ls_render_poll_gpu_time(ls_render_dev *dev);
uint64_t ls_render_get_total_gpu_ns(const ls_render_dev *dev);
void     ls_render_note_vpu_submit(ls_render_dev *dev, uint64_t owner_id, uint64_t duration_ns);
uint32_t ls_render_get_proc_usage(ls_render_dev *dev, ls_proc_usage *out, uint32_t max_entries);

/* 1.3.51 / 1.3.62 Auto dynamic MCU Boost hysteresis governor (100 ms sample ticks):
 * - util >= 50% for 2 consecutive ticks (>= 200 ms) -> returns +1 (engage Boost 1998 MHz)
 * - util <  25% and !ring_busy for 25 ticks (2.5 s) -> returns -1 (release Boost 1836 MHz)
 * - 1.3.62 thermal guardrail: if max_temp_c >= 50 and temp_c >= max_temp_c, suppresses engage
 *   or releases active Boost immediately (returns -2) until cooled to <= max_temp_c - 7 C.
 * - otherwise returns 0 (no HW state change). */
typedef struct ls_auto_boost_state {
    uint64_t prev_gpu_ns;
    uint64_t prev_wall_ns;
    uint32_t busy_ticks;
    uint32_t idle_ticks;
    uint8_t  active;
    uint8_t  inited;
    uint8_t  therm_throttled;
    uint8_t  pad_;
} ls_auto_boost_state;

void ls_auto_boost_reset(ls_auto_boost_state *st);
int  ls_auto_boost_step(ls_auto_boost_state *st, uint64_t total_gpu_ns, uint64_t wall_ns, uint32_t ring_busy);
int  ls_auto_boost_step_therm(ls_auto_boost_state *st, uint64_t total_gpu_ns, uint64_t wall_ns,
                              uint32_t ring_busy, uint32_t temp_c, uint32_t max_temp_c);

/* Lookup BO VRAM/sysmem backing & size by mmap cookie (for LS_DRM_IOCTL_MMAP_BO) */
int ls_render_lookup_mmap(ls_render_dev *dev, uint64_t cookie, uint64_t *vram_off_out,
                          uint64_t *size_out, int *is_sysmem_out, void **sys_handle_out);

/* Lookup sync BO BAR0 VRAM offset for lock-free LS_GF_SYNC_WAIT polling */
int ls_render_sync_vram_off(const ls_render_dev *dev, uint32_t sync_handle, uint64_t *vram_off_out);

/* Ring0 hardware fence offset & backpressure wait hint (for lock-free -EAGAIN retries in lsdrm.cpp) */
uint64_t ls_render_get_fence_vram_off(const ls_render_dev *dev);
uint64_t ls_render_get_last_fence(const ls_render_dev *dev);
uint64_t ls_render_get_pending_wait_fence(const ls_render_dev *dev);
uint64_t ls_render_get_pending_wait_fence_off(const ls_render_dev *dev);
int      ls_render_ctx_rb_index(const ls_render_dev *dev, uint32_t ctx_handle);

/* 1.3.16 WindowServer high-priority gate & Ring0 hw_submission_limit scheduler
 * (lisuan_ring.c:110 hw_submission_limit=2, lisuan_sched_main.c:608-648) */
void ls_render_set_sched_config(ls_render_dev *dev, int prio_enabled, uint32_t hw_limit);
void ls_render_set_sched_ws_app_cap(ls_render_dev *dev, uint32_t ws_app_cap);
void ls_render_bind_high_waiters(ls_render_dev *dev, const volatile int32_t *waiters_ptr);
void ls_render_set_high_waiters(ls_render_dev *dev, int32_t waiters);
int  ls_render_is_ws_owner(const ls_render_dev *dev, uint64_t owner_id);

/* 1.3.19 Independent GCE Copy Ring1 (RB_INDEX_GCE) toggle & per-VM VA unmap generation
 * 1.3.35 Exact VA-range invalidation callback (va_size==0 -> full-owner or owner_id==0 global reset) */
typedef void (*ls_va_inv_cb)(void *ctx, uint64_t owner_id, uint64_t va_start, uint64_t va_size, int is_unmap);
void     ls_render_set_gce_blit(ls_render_dev *dev, int enabled);
uint64_t ls_render_owner_va_gen(const ls_render_dev *dev, uint64_t owner_id);
void     ls_render_set_va_inv_cb(ls_render_dev *dev, ls_va_inv_cb fn, void *ctx);

/* 1.3.20 Hardware DCC/CF compression pool toggle & pending Ring1 auto_clear fence handoff
 * (lisuan_vm.c:662-763, lisuan_gem.c:247-266,807-924, gf_trans.c:16-72) */
void     ls_render_set_cf_enable(ls_render_dev *dev, int enabled);
void     ls_render_set_huge_page(ls_render_dev *dev, int enabled);
void     ls_render_set_irq_active(ls_render_dev *dev, int active);
void     ls_render_set_cg_enable(ls_render_dev *dev, int enabled);
/* 1.3.53 Ring1 GCE inter-VM cold-BO eviction toggle & High-VRAM reserve headroom for WindowServer/surfshare */
void     ls_render_set_evict_config(ls_render_dev *dev, int enabled, uint32_t reserve_mb);
/* 1.3.63 High-VRAM Dual-Ended (Top-Down/Bottom-Up) Best-Fit + 64 KiB Multi-Extent Scatter-Gather
 * (lisuan_gem.c:225-234,1710 DRM_MM_INSERT_LOW/HIGH + lisuan_vm_cpu.c:61,108,202-210 MEM_TYPE_64KB L2 PTEs) */
void     ls_render_set_vram_bestfit(ls_render_dev *dev, int enabled);
void     ls_render_set_vram_sg(ls_render_dev *dev, int enabled);
int      ls_render_va_is_contiguous_vram(const ls_render_dev *dev, uint64_t owner_id,
                                         uint64_t gpu_va, uint64_t bytes, uint64_t *pa0_out);
int      ls_render_take_pending_cf_fence(ls_render_dev *dev, uint64_t *fence_out, uint64_t *fence_vram_off_out);

/* 1.3.22/1.3.23 Read-only CF/DCC hardware probe (Ring1 GCE 1:1 bypass read -> 4 KiB BAR0 scratch page)
 * + passive 8-slot trace ring of recent compressed BO allocations & L0/L1/L2 PTEs */
#define LS_CF_TRACE_CAP 8
typedef struct ls_cf_trace_entry {
    uint64_t bo_vram_off;
    uint64_t bo_size;
    uint64_t gpu_va;
    uint64_t s_dpa;
    uint64_t e_dpa;
    uint64_t fill_len;
    uint64_t cf_fence;
    int32_t  pid;
    uint32_t bo_handle;
    uint32_t compress_fmt;
    uint32_t cell_start;
    uint32_t cell_count;
    uint32_t pte_l0;
    uint32_t pte_l1;
    uint32_t pte_l2;
    uint32_t valid;
} ls_cf_trace_entry;

int  ls_render_cf_probe_read(ls_render_dev *dev, uint64_t src_vram_off, uint32_t bytes,
                             int pre_gl2_flush,
                             uint64_t *target_fence_out, uint64_t *fence_vram_off_out,
                             uint64_t *scratch_vram_off_out);
void ls_render_get_cf_trace(const ls_render_dev *dev, ls_cf_trace_entry out[LS_CF_TRACE_CAP],
                            uint32_t *seq_out);

/* Real DRM syncobj lifecycle & wait evaluation (LsDRM 1.3.15, Linux drm_syncobj.c + lisuan_sync.c:514-616) */
#define LS_SYNCOBJ_EVAL_READY       0
#define LS_SYNCOBJ_EVAL_WAIT_FENCE  1
#define LS_SYNCOBJ_EVAL_WAIT_SUBMIT 2

int ls_render_syncobj_create(ls_render_dev *dev, uint32_t flags, uint32_t *handle_out);
int ls_render_syncobj_destroy(ls_render_dev *dev, uint32_t handle);
int ls_render_syncobj_reset(ls_render_dev *dev, const uint32_t *handles, uint32_t count);
int ls_render_syncobj_signal(ls_render_dev *dev, const uint32_t *handles, uint32_t count);
int ls_render_syncobj_timeline_signal(ls_render_dev *dev, const uint32_t *handles,
                                      const uint64_t *points, uint32_t count);
int ls_render_syncobj_query(ls_render_dev *dev, const uint32_t *handles,
                            uint64_t *points_out, uint32_t count, uint32_t flags);
int ls_render_syncobj_eval_wait(ls_render_dev *dev, const uint32_t *handles,
                                const uint64_t *points, uint32_t count, uint32_t flags,
                                uint64_t *wait_fence_out, uint32_t *first_signaled_out);

/* Stage 5 Hardware DMA Blit: copy host sysmem surface pages -> BAR0 scanout VRAM [0..reserve_low)
 * via GFX Ring0 raw_blit + ifence_wait. Caller waits lock-free on *fence_vram_off_out >= *target_fence_out. */
typedef uint64_t (*ls_page_pa_cb)(void *ctx, uint64_t page_index);
int ls_render_blit_submit(ls_render_dev *dev, uint32_t surf_id, uint64_t bytes, uint64_t dst_vram_off,
                          ls_page_pa_cb page_pa_fn, void *page_ctx,
                          uint64_t *target_fence_out, uint64_t *fence_vram_off_out);
/* Stage 5B Zero-Copy VRAM->BAR0 DMA Blit: copy contiguous high-VRAM scanout buffer -> BAR0 GOP scanout */
int ls_render_blit_vram_submit(ls_render_dev *dev, uint32_t surf_id, uint64_t src_vram_off,
                               uint64_t bytes, uint64_t dst_vram_off,
                               uint64_t *target_fence_out, uint64_t *fence_vram_off_out);
/* 1.3.48 Ring1 GCE 2D Hardware Detile: 2D Tiled shared VRAM surface -> linear BAR0 GOP scanout */
int ls_render_blit_tiled_shared_submit(ls_render_dev *dev, uint32_t surf_id, uint64_t bytes,
                                       uint64_t dst_vram_off,
                                       uint64_t *target_fence_out, uint64_t *fence_vram_off_out);
/* Drain & drop cached VRAM blit PTE slots for surf_id before unpublish / buffer destruction */
void ls_render_blit_vram_invalidate(ls_render_dev *dev, uint32_t surf_id);

/* Cross-process IOSurface shared high-VRAM pool + kernel pin/unpin + VRAM->SysMem hardware DMA pageoff */
typedef struct ls_surf_open_meta {
    uint32_t flags;       /* LS_SURF_OPEN_IN_TILED | LS_SURF_OPEN_IN_EXISTING_ONLY */
    uint32_t width;
    uint32_t height;
    uint32_t row_pitch;
    uint32_t bpp;
    uint32_t pru_gce_fmt;
} ls_surf_open_meta;

void ls_render_set_surfshare_tiled(ls_render_dev *dev, int enabled);
int ls_render_surf_open_ex(ls_render_dev *dev, uint32_t surface_id, uint32_t plane, uint64_t req_size,
                           uint32_t kernel_pin, const ls_surf_open_meta *meta,
                           uint32_t *handle_out, uint64_t *actual_size_out, uint32_t *out_flags_out);
int ls_render_surf_open(ls_render_dev *dev, uint32_t surface_id, uint32_t plane, uint64_t req_size,
                        uint32_t kernel_pin, uint32_t *handle_out, uint64_t *actual_size_out, uint32_t *created_out);
#define LS_SURF_UNPIN_ORPHAN_ONLY (1u << 0) /* non-blocking: unpin ONLY if kernel_pinned==1 && refcount==1 && fences retired */
int ls_render_surf_unpin_opt(ls_render_dev *dev, uint32_t surface_id, uint32_t plane, uint32_t flags, uint64_t min_invis_bytes);
int ls_render_surf_unpin_ex(ls_render_dev *dev, uint32_t surface_id, uint32_t plane, uint32_t flags);
int ls_render_surf_unpin(ls_render_dev *dev, uint32_t surface_id, uint32_t plane);
void ls_render_surf_note_dirty(ls_render_dev *dev, uint32_t surface_id, uint32_t plane, uint64_t owner_id);
int ls_render_lookup_shared_surf_ex(const ls_render_dev *dev, uint32_t surface_id, uint32_t plane,
                                    uint64_t *vram_off_out, uint64_t *size_out, uint8_t *is_tiled_out);
int ls_render_lookup_shared_surf(const ls_render_dev *dev, uint32_t surface_id, uint32_t plane,
                                 uint64_t *vram_off_out, uint64_t *size_out);
int ls_render_pageoff_submit(ls_render_dev *dev, uint32_t surf_id, uint32_t plane, uint64_t bytes,
                             ls_page_pa_cb page_pa_fn, void *page_ctx,
                             uint64_t *target_fence_out, uint64_t *fence_vram_off_out);

/* Diagnostic / offline verification inspection */
typedef struct ls_render_diag {
    uint32_t bo_count, mapped_pages, pt_l1_count, pt_l2_count;
    uint32_t ctx_count, sync_count, syncobj_count;
    uint32_t active_vms, pt_free_pages;
    uint32_t vram_nspans, invis_nspans, pt_arena_used_pages, shared_surf_count;
    uint32_t ring_wait_hits, kcmd_wait_hits, procid_wait_hits;
    uint32_t sched_throttles, sched_ws_yields;
    uint64_t vram_used_bytes, invis_vram_used_bytes, submits, last_fence;
    uint32_t ring0_tail_bytes;
    uint64_t ring0_bypass_va;
    uint64_t pt_l0_vram_off;
    uint64_t gce_submits, gce_last_fence;
    uint32_t ring1_tail_bytes;
    uint64_t ring1_bypass_va;
    uint32_t cf_enabled, cf_allocs, cf_active, cf_clears, cf_fails, cf_nspans;
    uint32_t cf_cl_base, cf_cl_size, cf_defer_count, cf_pad;
    uint32_t cf_get_cell_cnt, cf_alloc_cell_cnt, cf_kmdfmt_cnt, cf_last_cell_idx, cf_last_alloc_fmt, cf_pad2;
    uint64_t cf_cells_used, cf_slot_num, cf_vram_off, cf_gap_size;
    uint32_t huge_page_enabled, pt_l2_64k_count, huge_bos, huge_active;
    uint32_t ban_enabled, ban_threshold, banned_vms_total, banned_cs_rejects;
    uint32_t surfshare_tiled_enabled, pageoffs_tiled;
    uint32_t evict_enabled, evict_reserve_mb, evict_cnt, evict_restore_cnt, evict_fails, evict_pad;
    uint64_t evict_bytes, evict_restore_bytes, evict_active_bytes;
    uint32_t shared_surf_orphan_cnt, shared_surf_orphan_unpins;
    uint64_t shared_surf_bytes, shared_surf_orphan_bytes;
    uint32_t vram_bestfit_enabled, vram_sg_enabled;
    uint32_t sg_bos, sg_active, sg_extents, sg_pad;
    uint64_t invis_max_free_bytes;
    uint32_t epoch_stales, epoch_pad;
} ls_render_diag;

/* 1.3.28 Guilty VM fault isolation on GPU hang soft-reset */
typedef struct ls_guilty_info {
    uint64_t owner_id;
    uint64_t fence;
    int32_t  bsd_pid;
    uint32_t hang_count;
    uint8_t  found;
    uint8_t  banned;
    uint8_t  exempt_ws;
    uint8_t  pad;
    char     proc_name[32];
} ls_guilty_info;

void ls_render_set_ban_config(ls_render_dev *dev, int enabled, uint32_t threshold);
int  ls_render_is_owner_banned(const ls_render_dev *dev, uint64_t owner_id);
int  ls_render_force_ban_owner(ls_render_dev *dev, uint64_t owner_id);
void ls_render_note_banned_reject(ls_render_dev *dev);
void ls_render_get_last_guilty(const ls_render_dev *dev, ls_guilty_info *out);

void ls_render_get_diag(const ls_render_dev *dev, ls_render_diag *out);
/* 1.3.59 O(1) per-stat fast reader for lsdrm_sysctl_stat (avoids 29,312-slot full scan under gLock) */
enum {
    LS_STAT_BO_COUNT           = 0,
    LS_STAT_ACTIVE_VMS         = 1,
    LS_STAT_PT_L2_COUNT        = 2,
    LS_STAT_PT_FREE_PAGES      = 3,
    LS_STAT_VRAM_USED_MB       = 4,
    LS_STAT_INVIS_USED_MB      = 5,
    LS_STAT_INVIS_NSPANS       = 6,
    /* 7 = slot umapCount (handled directly in lsdrm.cpp) */
    LS_STAT_RING_BUSY          = 8,
    LS_STAT_SUBMITS            = 9,
    LS_STAT_SHARED_SURFS       = 10,
    LS_STAT_RING_WAITS         = 11,
    LS_STAT_KCMD_WAITS         = 12,
    LS_STAT_PROCID_WAITS       = 13,
    LS_STAT_SYNCOBJS           = 14,
    LS_STAT_SCHED_THROTTLES    = 15,
    LS_STAT_SCHED_WS_YIELDS    = 16,
    LS_STAT_GCE_SUBMITS        = 17,
    LS_STAT_CF_ALLOCS          = 18,
    LS_STAT_CF_ACTIVE          = 19,
    LS_STAT_CF_CELLS_USED      = 20,
    LS_STAT_CF_CLEARS          = 21,
    LS_STAT_CF_FAILS           = 22,
    LS_STAT_PT_L2_64K          = 23,
    LS_STAT_HUGE_BOS           = 24,
    LS_STAT_HUGE_ACTIVE        = 25,
    LS_STAT_BANNED_VMS         = 26,
    LS_STAT_BANNED_REJECTS     = 27,
    LS_STAT_PAGEOFFS_TILED     = 28,
    LS_STAT_EVICT_CNT          = 29,
    LS_STAT_EVICT_MB           = 30,
    LS_STAT_EVICT_RESTORE_CNT  = 31,
    LS_STAT_EVICT_ACTIVE_MB    = 32,
    LS_STAT_EVICT_FAILS        = 33,
    LS_STAT_SHARED_SURF_MB     = 34,
    LS_STAT_SHARED_ORPHAN_CNT  = 35,
    LS_STAT_SHARED_ORPHAN_MB   = 36,
    LS_STAT_ORPHAN_UNPINS      = 37,
    LS_STAT_SG_BOS             = 38,
    LS_STAT_SG_ACTIVE          = 39,
    LS_STAT_SG_EXTENTS         = 40,
    LS_STAT_INVIS_MAX_FREE_MB  = 41,
    LS_STAT_EPOCH_STALES       = 42,
    LS_STAT_MAX                = 43
};
uint32_t ls_render_read_stat(const ls_render_dev *dev, int stat_id);
uint32_t ls_render_is_busy(const ls_render_dev *dev);
/* 1.3.64 GPU soft-reset options & post-reset diagnostics
 * Grounded in Linux gf.ko lisuan_ring.c:216-264, disp_crtc.c:169-203,
 * lsdrm_sched.c:296-355, lsdrm_drv.c:115-135, and misc.dis:0x1240..0x17e3. */
typedef struct ls_reset_opts {
    uint8_t  active_crtc_hint_mask; /* optional bitmask (bits 0..3) from DPE VSync counters */
    uint8_t  allow_dpms_quiesce;    /* 1 = briefly SR_32/SR_38 DPMS-off secondary active CRTCs */
    uint8_t  verify_ring0_liveness; /* 1 = poll ring0_mmio_head >= 192 B after init_buf (-EIO if wedged) */
    uint8_t  pad_;
    uint32_t liveness_timeout_ms;   /* default 200 ms if 0 */
    void   (*post_mhb_cb)(void *ctx); /* optional hook AFTER MHB/CF/PCI/bypass/DPMS-ON & BEFORE Ring0/Ring1 reinit */
    void    *post_mhb_ctx;
    uint8_t (*mmio_r8_fn)(const volatile uint8_t *addr);
    void    (*mmio_w8_fn)(volatile uint8_t *addr, uint8_t val);
} ls_reset_opts;

typedef struct ls_reset_diag {
    uint8_t  active_crtc_mask;  /* detected live scanning CRTCs (bits 0..3) */
    uint8_t  wait_vblank_crtc;  /* CRTC index passed to ls_gf_reset_hw (0..3, or 0xff if none) */
    uint8_t  dpms_off_mask;     /* secondary active CRTCs paused via SR_32/SR_38 during reset */
    uint8_t  liveness_checked;  /* 1 if post-reset ring0_mmio_head poll ran */
    uint8_t  liveness_ok;       /* 1 if ring0_mmio_head advanced to expected init_buf bytes */
    uint8_t  pad_[3];
    uint32_t ring0_head_after;  /* observed ring0_mmio_head after init_buf */
    uint32_t ring0_tail_after;  /* expected ring0_tail (192 B) */
    uint32_t liveness_us;       /* elapsed microseconds until ring0_mmio_head >= expected */
    uint32_t mhb_pf_cleared;    /* stale MHB/PHB page-fault latches cleared post-reset */
    uint32_t mhb_cl_cleared;    /* stale MHB Cl_illegal latches cleared post-reset */
} ls_reset_diag;

void ls_render_drain_idle(ls_render_dev *dev, uint32_t max_ms);
int  ls_render_recover_gpu_v2(ls_render_dev *dev, int do_hw_reset, int ban_guilty,
                              const ls_reset_opts *opts, ls_guilty_info *guilty_out,
                              ls_reset_diag *diag_out);
int  ls_render_recover_gpu_ex(ls_render_dev *dev, int do_hw_reset, int ban_guilty, ls_guilty_info *guilty_out);
int  ls_render_recover_gpu(ls_render_dev *dev, int do_hw_reset);
/* 1.3.61: Saturate all active BAR0 sync BOs to UINT64_MAX (when pci_alive) and retire syncobjs on circuit-breaker trip
 * so libvulkan_gf.so os_wait_from_cpu (0x1796c0) exits immediately instead of spinning in usleep(2) for 40s watchdog. */
uint32_t ls_render_fault_offline_syncs(ls_render_dev *dev, int pci_alive);

/* 1.3.44 Phase 2 S3: enumerate live BAR0 ranges (pt_arena + allocated BAR0 BO spans) for CPU save/restore */
typedef struct ls_s3_vram_span {
    uint64_t off;
    uint64_t size;
} ls_s3_vram_span;

uint32_t ls_render_get_s3_bar0_spans(const ls_render_dev *dev,
                                     ls_s3_vram_span *out_spans, uint32_t max_spans,
                                     uint64_t *pt_bytes_out, uint64_t *vis_bytes_out);

/* 1.3.45 Phase 3 S3: enumerate CF/CL table + active Invisible VRAM spans & Ring1 GCE DMA transfer */
#define LS_S3_DMA_MAX_CHUNK (16ULL << 20) /* 16 MiB per synchronous Ring1 GCE DMA slice */
uint32_t ls_render_get_s3_invis_spans(const ls_render_dev *dev,
                                      ls_s3_vram_span *out_spans, uint32_t max_spans,
                                      uint64_t *cf_bytes_out, uint64_t *invis_bytes_out);
int ls_render_s3_dma_chunk(ls_render_dev *dev, uint64_t vram_off, uint64_t bytes,
                           int vram_to_sys, int pre_gl2_flush, int post_gl2_flush,
                           ls_page_pa_cb page_pa_fn, void *page_ctx);

/* Offline helper: read back a 4KB GPUVA's translated L0->L1->L2 VRAM physical offset */
int ls_render_walk_pt(const ls_render_dev *dev, uint64_t gpu_va, uint64_t *vram_pa_out, uint32_t *pte_out);
int ls_render_walk_pt_owner(const ls_render_dev *dev, uint64_t owner_id, uint64_t gpu_va,
                            uint64_t *vram_pa_out, uint32_t *pte_out);
int ls_render_owner_procid(const ls_render_dev *dev, uint64_t owner_id);

#ifdef __cplusplus
}
#endif
