/*
 * ls_render_core.c - Stage 1B kernel-safe render engine for Lisuan 7G100 (4c54:5006).
 *
 * Ported from lisuangpu-dkms-262.2.0.56 (Dual MIT/GPLv2):
 *   - lisuan_device.c:580-650 (bypass range, VRAM domains)
 *   - lisuan_vm.c:576-578, 776-858 & lisuan_vm_cpu.c:17-224 (3-level 40-bit PT: 8/10/10/12)
 *   - gf_ringbuffer.c:17-255 & gf_job.c:181-350 (GFX Ring0 packet build & tail push)
 *   - lisuan_sync.c:155-350 (monitor fence BO + signal DMA + wait)
 */
#include "ls_render_core.h"
#include "ls_hw_primitives.h"

#include <string.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#ifndef EEXIST
#define ENOMEM    12
#define EFAULT    14
#define EINVAL    22
#define ENOENT    2
#define EAGAIN    35
#define ETIMEDOUT 60
#define ENOTSUP   45
#endif
#ifndef EAGAIN
#define EAGAIN    35
#endif
#ifndef EACCES
#define EACCES    13
#endif

#define LS_PAGE_SIZE            4096ULL
#define LS_PAGE_SHIFT           12u
#define LS_HUGE_PAGE_SIZE       65536ULL /* lisuan_device.h:61 GPU_HUGE_PAGE_SIZE (MEM_TYPE_64KB) */
#define LS_HUGE_PAGE_SHIFT      16u      /* lisuan_device.h:60 GPU_HUGE_PAGE_SHIFT */
#define LS_VA4K_BASE            0x1000000000ULL /* [64 GiB .. 128 GiB) 4 KiB per-VM recyclable VA pool */
#define LS_VA4K_SIZE            (64ULL << 30)
#define LS_VA64K_BASE           0x2000000000ULL /* [128 GiB .. 192 GiB) pure 64 KiB per-VM recyclable VA pool */
#define LS_VA64K_SIZE           (64ULL << 30)
#define LS_VA_BUMP_BASE         0x3000000000ULL /* [192 GiB .. 1 TiB) overflow / explicit hint cursor (4 KiB) */
#define LS_RING_SIZE            (64u * 1024u)
#define LS_KCMD_SIZE            (64u * 1024u) /* 16 pages = 2048 x 32B fence-signal slots (lisuan_ring.c:72) */
#define LS_KCMD_SLOT_SIZE       32u
#define LS_KCMD_SLOTS           (LS_KCMD_SIZE / LS_KCMD_SLOT_SIZE)
#define LS_GCE_CMD_SLOT_SIZE    512u          /* 16 x 512 B GCE IDB slots (max 2*88B raw_blit + 188B ifence = 364 B) */
#define LS_GCE_CMD_SLOTS        16u
#define LS_GCE_CMD_SIZE         (LS_GCE_CMD_SLOTS * LS_GCE_CMD_SLOT_SIZE)
#define LS_HW_PROCID_MAX        13   /* Hardware procid 1..13 (lisuan_procid.h:13 GFGPU_NUM_PROCID=14, 0=KMD) */
#define LS_MAX_VMS              128  /* Software per-process VMs multiplexed onto 13 hw procids via LRU */
#define LS_PT_ARENA_BYTES       (64ULL * 1024ULL * 1024ULL) /* Dedicated [128..192 MiB) kernel/PT arena (16384 pages = 64 GiB live VA) */
#define LS_PT_MAX_FREE          16384

#define LS_MAX_VRAM_SPANS       16384
#define LS_VRAM_TOP_THRESH      (16ULL << 20) /* 1.3.63: >=16 MiB BOs, WS BOs & shared_surfs allocate Top-Down Best-Fit */
#define LS_MAX_VRAM_SG_EXTENTS  128u          /* 1.3.63: max 64 KiB Scatter-Gather physical extents per High-VRAM BO */
#define LS_MAX_VM_VA_SPANS      16384
#define LS_MAX_CF_SPANS         4096u
#define LS_CF_COMPRESS_SHIFT    9u     /* E_COMPRESS_RATE = 9 (lisuan_device.h:27, 512:1 metadata) */
#define LS_CF_DEFER_CAP         1024u  /* Power-of-2 Ring0-fence-gated CF cell retire FIFO */
#define LS_VM_BO_INIT_CAP       2048u  /* Per-VM initial BO table (2048 slots; grows dynamically up to 65536) */
#define LS_VM_BO_MAX_CAP        65536u /* Per-VM compact handle range [1..65536] matching Linux drm_file idr */
#define LS_MAX_CTXS             512
#define LS_MAX_SYNCS            4096
#define LS_SYNC_HASH_BUCKETS    4096u
#define LS_MAX_SYNCOBJS         4096u
#define LS_SYNCOBJ_HASH_BUCKETS 4096u
#define LS_MAX_CS_SYNCOBJS      256u
#define LS_SYNCOBJ_TL_MAX       8u
#define LS_MAX_PT_L1            4096
#define LS_MAX_PT_L2            16384
#define LS_PT_L2_HASH_BUCKETS   16384u
#define LS_MAX_DMA_PER_CS       1000  /* Max single-packet Ring0 DMAs (rb_bytes<=32320 < 32768=LS_RING_SIZE/2 -> zero wrap livelock) */

#define LS_BLIT_OWNER_ID     0x4C53424C4954ULL /* "LSBLIT" dedicated kernel Blit VM */
#define LS_BLIT_SLOTS        16
#define LS_BLIT_SLOT_STRIDE  (64ULL << 20)     /* 64 MiB VA stride per cached IOSurface */
#define LS_BLIT_SRC_BASE_VA  0x1000000000ULL   /* [64 GiB .. 65 GiB) cached IOSurface / ping-pong VRAM scanout pages */
#define LS_BLIT_DST_BASE_VA  0x2000000000ULL   /* [128 GiB .. 128.125 GiB) BAR0 GOP scanout reserve */
#define LS_MAX_SHARED_SURFS  4096
#define LS_SURF_HASH_BUCKETS 4096u
#define LS_PAGEOFF_MAX_BYTES (128ULL << 20)    /* up to 128 MiB single pageoff DMA */
#define LS_PAGEOFF_SRC_VA    0x3000000000ULL   /* [192 GiB .. 192.125 GiB) shared high-VRAM source */
#define LS_PAGEOFF_DST_VA    0x3008000000ULL   /* [192.125 GiB .. 192.25 GiB) host SysMem dest */

/* Per-process Ring0 GPU execution time accounting (for macOS Activity Monitor) */
#define LS_GPU_JOB_Q_CAP           64u
#define LS_GFX_FLIGHT_CAP          16u
#define LS_SCHED_CONTEND_WIN_NS    250000000ULL /* 250 ms multi-process contention window */
#define LS_GPU_JOB_GFX             0u
#define LS_GPU_JOB_SYNC            1u
#define LS_GPU_JOB_BLIT            2u
#define LS_GPU_UNOBS_GFX_CAP_NS    500000ULL    /* 500 us max for unobserved quick GFX submit */
#define LS_GPU_UNOBS_SYNC_CAP_NS   50000ULL     /* 50 us max for unobserved bare SYNC_SIGNAL */
#define LS_GPU_UNOBS_BLIT_CAP_NS   1000000ULL   /* 1 ms max for unobserved display blit/pageoff */
#define LS_GPU_UNOBS_BATCH_MAX_NS  50000000ULL  /* 50 ms cap for unobserved batch sum */
#define LS_GPU_BUSY_TAIL_CAP_NS    20000000ULL  /* 20 ms half-tick cap after seen_busy on idle */
#define LS_GPU_MAX_STEP_NS         500000000ULL /* 500 ms sanity ceiling (guards S3 sleep jump) */

/* Global ops copy from ls_hw_primitives (we keep a local helper pointer via env/ops) */
static ls_hw_ops g_core_ops;

void ls_render_bind_ops(const ls_hw_ops *ops) {
    if (ops) {
        g_core_ops = *ops;
        ls_hw_set_ops(ops);
    }
}

/* ---- Free-list VRAM allocator inside CPU-visible BAR0 & High VRAM ---- */
typedef struct vram_span {
    uint64_t off;
    uint64_t size;
    int      free;
} vram_span;

typedef struct ls_vram_extent {
    uint64_t off;
    uint64_t size;
} ls_vram_extent;

typedef struct ls_cf_defer_entry {
    uint32_t cell_start;
    uint32_t cell_count;
    uint64_t retire_fence;
} ls_cf_defer_entry;

typedef struct ls_bo {
    int      used;
    uint32_t handle;
    uint64_t owner_id;
    uint64_t vram_off;
    uint64_t size;
    uint64_t gpu_va;
    uint64_t mapped_size;
    int      is_bypass;
    int      is_sysmem;
    int      is_invis;
    int      va_from_pool; /* 0 = bump next_gpuva, 1 = 4K va_spans, 2 = 64K va64_spans */
    uint8_t  vm_idx;
    uint8_t  mapped_64k;   /* 1 = mapped via MEM_TYPE_64KB (L1 bit5=0x20, 6-bit L2 index) */
    uint16_t shared_slot; /* 0 = private BO; 1..LS_MAX_SHARED_SURFS = index+1 into shared_surfs[] */
    uint16_t vram_nextents;/* 1.3.63: 0 = single contiguous extent at vram_off; >=2 = vram_extents[] */
    uint32_t compress_fmt;  /* 0 = uncompressed; 0xFF = deferred; >0 = HW DCC/CF format */
    uint32_t cf_cell_start; /* starting cell index in CF/CL pool when cf_has_node != 0 */
    uint32_t cf_cell_count; /* number of CF cells owned by this BO */
    uint8_t  cf_has_node;   /* 1 = owns [cf_cell_start .. cf_cell_start + cf_cell_count) */
    uint8_t  is_tiled;      /* from LS_GF_GEM_CREATE */
    uint8_t  is_evicted;    /* 1.3.53: 1 = High VRAM freed, contents in evict_sys_handle, PTEs unmapped, gpu_va held */
    uint32_t va_align;      /* 1.3.55: GPUVA alignment (4 KiB for small SysMem BOs, >=64 KiB for VRAM/VPU; lisuan_gem.c:225-234) */
    ls_vram_extent *vram_extents; /* 1.3.63: dynamically allocated [vram_nextents] when vram_nextents >= 2 */
    void    *sys_handle;
    void    *sys_cpu_ptr;
    void    *evict_sys_handle;
} ls_bo;

/* Cross-process IOSurface shared high-VRAM backing entry */
typedef struct ls_shared_surf {
    int      used;
    uint32_t surface_id;
    uint32_t plane;
    uint64_t vram_off;
    uint64_t size;
    uint32_t refcount;      /* open GEM handles + (kernel_pinned ? 1 : 0) */
    uint8_t  kernel_pinned; /* 1 = LsVkResource owns 1 pin ref until IOSurface destruction */
    uint8_t  in_hash;       /* 1 = linked in shared_surf_buckets[]; 0 = detached or free */
    int16_t  hash_next;     /* bucket chain next when in_hash; freelist next when !used */
    uint8_t  is_tiled;      /* 1 = 2D Tiled uncompressed (TILE_NONECOMPRESS); 0 = Linear */
    uint8_t  bpp;           /* bytes per pixel (1, 2, 4, 8, 16) when is_tiled */
    uint16_t pru_gce_fmt;   /* 7G100 map_rt_fmt_to_pru_gce_fmt() code when is_tiled */
    uint16_t vram_nextents; /* 1.3.63: 0 = single contiguous extent; >=2 = 64K SG extents (2D Tiled only) */
    uint32_t width;         /* surface width in pixels */
    uint32_t height;        /* surface height in pixels */
    uint32_t row_pitch;     /* linear IOSurface bytesPerRow (256B aligned) */
    uint64_t last_writer_fence; /* 1.3.49 producer VM's Ring0 fence at last SURF_DIRTY */
    ls_vram_extent *vram_extents;
} ls_shared_surf;

typedef struct ls_ctx {
    int      used;
    uint32_t handle;
    uint64_t owner_id;
    uint32_t rb_index;
} ls_ctx;

typedef struct ls_sync {
    int      used;
    uint32_t handle;
    uint64_t owner_id;
    uint32_t bo_handle;
    uint64_t vram_off;
    uint64_t bypass_va;
    uint32_t rb_index;
    uint64_t last_signaled_val;
    int16_t  hash_next;     /* bucket chain next when used; freelist next when !used */
} ls_sync;

/* Real DRM syncobj entry (binary + timeline semaphore/fence tracking, per owner_id) */
typedef struct ls_syncobj {
    int      used;
    uint32_t handle;
    uint64_t owner_id;
    uint8_t  signaled;
    uint8_t  has_fence;
    uint16_t pad;
    uint64_t target_fence;
    uint64_t signaled_point;
    uint64_t tl_points[LS_SYNCOBJ_TL_MAX];
    uint64_t tl_fences[LS_SYNCOBJ_TL_MAX];
    uint32_t tl_count;
    int16_t  hash_next;     /* O(1) hash bucket chain when used; freelist next when !used */
} ls_syncobj;

typedef struct ls_pt_l2 {
    int      used;
    uint8_t  vm_idx;
    uint8_t  is_64k;   /* 0 = MEM_TYPE_4KB (1024 PTEs), 1 = MEM_TYPE_64KB (64 PTEs, L1 bit5=0x20) */
    uint16_t l0_idx;
    uint16_t l1_idx;
    uint16_t live_ptes;
    int32_t  hash_next; /* O(1) hash bucket chain when used; freelist next when !used */
    uint64_t vram_off;
} ls_pt_l2;

typedef struct ls_pt_l1 {
    int      used;
    uint8_t  vm_idx;
    uint16_t l0_idx;
    uint64_t vram_off;
} ls_pt_l1;

/* Cached IOSurface sysmem mapping slot inside the dedicated Blit VM */
typedef struct ls_blit_slot {
    int      used;
    uint32_t surf_id;
    uint64_t bytes;
    uint64_t first_pa;
    uint64_t last_pa;
    uint64_t last_fence;
    uint64_t lru_tick;
} ls_blit_slot;

/* Per-process software VM (up to 128 active, multiplexed onto hw procid 1..13 via LRU) */
typedef struct ls_vm {
    int        used;
    int        procid;          /* 0 = unbound, 1..LS_HW_PROCID_MAX = bound hw procid */
    uint64_t   owner_id;
    int32_t    bsd_pid;         /* BSD PID (> 0 for user processes; 0 for kernel/unset) */
    char       proc_name[32];   /* BSD p_comm for IOUserClientCreator */
    uint64_t   gpu_time_ns;     /* monotonic accumulated GPU time (mach_absolute_time ticks / ns) */
    uint64_t   last_submit_abs; /* last GPU submit timestamp (mach_absolute_time ticks / ns) */
    uint64_t   last_ring0_fence;/* 1.3.49 latest Ring0 GFX fence submitted by this VM */
    uint64_t   pt_l0_vram_off;
    vram_span *va_spans;        /* dynamically allocated [LS_MAX_VM_VA_SPANS] per active VM (4 KiB pool) */
    uint32_t   va_nspans;
    uint64_t   va_used;
    vram_span *va64_spans;      /* lazily allocated [LS_MAX_VM_VA_SPANS] pure 64 KiB VA pool */
    uint32_t   va64_nspans;
    uint64_t   va64_used;
    uint64_t   next_gpuva;
    ls_bo     *bos;             /* per-VM dynamically grown BO table [2048 .. 65536] */
    uint32_t   bo_cap;
    uint32_t   bo_count;
    uint32_t   bo_alloc_cursor;
    uint32_t   evicted_bo_count; /* 1.3.53: count of BOs in bos[] currently evicted to host SysMem */
    uint64_t   va_unmap_gen;    /* incremented on any VA unmap / VM reset (invalidates SURF_PUBLISH PT cache) */
    uint32_t   hang_count;      /* 1.3.28 GPU hangs attributed to this VM */
    uint8_t    banned;          /* 1.3.28 1 = quarantined after hang_count >= ban_threshold */
    uint8_t    dirty_l0, dirty_l1, dirty_l2, dirty_bypass;
    uint8_t    epoch_guard_optin;  /* 1.3.65 1 = VM opted into atomic post-reset/S3 epoch gate */
    uint8_t    reset_epoch_needed; /* 1.3.65 1 = VM must submit LS_CS_FLAG_EPOCH_ACK before normal GFX */
} ls_vm;

typedef struct ls_gpu_job {
    uint64_t fence;        /* Ring0 fence value for this submission */
    uint64_t submit_abs;   /* timestamp when pushed to Ring0 */
    uint64_t owner_id;     /* owning VM owner_id (or LS_BLIT_OWNER_ID -> WindowServer) */
    uint32_t weight;       /* weighted DMA bytes (>= 64) for multi-job batch split */
    uint8_t  kind;         /* LS_GPU_JOB_GFX / SYNC / BLIT */
    uint8_t  seen_busy;    /* 1 if hw_fence < fence was observed after submit */
    uint16_t pad;
} ls_gpu_job;

typedef struct ls_gfx_flight {
    uint64_t fence;
    uint64_t owner_id;
} ls_gfx_flight;

struct ls_render_dev {
    ls_render_env env;
    uint64_t      bypass_start;
    uint64_t      bypass_end;

    /* Dedicated kernel/PT arena [vram_reserve_low .. +64 MiB) + recyclable 4KB page stack */
    uint64_t      pt_arena_cur;
    uint64_t      pt_arena_end;
    uint64_t     *pt_free_pages;
    uint32_t      pt_free_count;
    uint64_t      cur_owner_id;

    /* VRAM free-list (BAR0 CPU-visible BO pool above PT arena) */
    vram_span     spans[LS_MAX_VRAM_SPANS];
    uint32_t      nspans;
    uint64_t      vram_used;

    /* Invisible VRAM free-list [cf_vram_off + cf_reserve .. vram_total - gap_size) for dom_invisual_vram (dom=2) */
    vram_span     invis_spans[LS_MAX_VRAM_SPANS];
    uint32_t      invis_nspans;
    uint64_t      invis_vram_base;
    uint64_t      invis_vram_size;
    uint64_t      invis_vram_used;

    /* 1.3.53 Ring1 GCE inter-VM cold-BO eviction state (lisuan_gem.c:1973-2180) */
    int           evict_enabled;
    uint64_t      evict_reserve_bytes;
    uint32_t      evict_cnt;
    uint32_t      evict_restore_cnt;
    uint32_t      evict_fails;
    uint64_t      evict_bytes;
    uint64_t      evict_restore_bytes;
    uint64_t      evict_active_bytes;

    /* 1.3.63 High-VRAM Dual-Ended Best-Fit + 64 KiB Multi-Extent Scatter-Gather state */
    int           vram_bestfit_enabled;
    int           vram_sg_enabled;
    uint32_t      sg_bos;
    uint32_t      sg_active;
    uint32_t      sg_extents;
    ls_vram_extent sg_scratch[LS_MAX_VRAM_SG_EXTENTS];

    /* Hardware compression table (CF/CL) reserved below MHB gap_size (lisuan_device.c:450-459,607, lisuan_vm.c:662-763) */
    uint64_t      cf_gap_size;
    uint64_t      cf_vram_off;
    uint64_t      cf_vram_size;
    uint32_t      cf_cl_base;
    uint32_t      cf_cl_size;
    uint32_t      cf_cell_size;
    uint32_t      cf_slot_num;
    vram_span    *cf_spans;
    uint32_t      cf_nspans;
    uint64_t      cf_cells_used;
    ls_cf_defer_entry cf_defer[LS_CF_DEFER_CAP];
    uint32_t      cf_defer_head;
    uint32_t      cf_defer_count;
    int           cf_enabled;
    uint32_t      cf_allocs;
    uint32_t      cf_active;
    uint32_t      cf_clears;
    uint32_t      cf_fails;
    uint32_t      cf_get_cell_cnt;
    uint32_t      cf_alloc_cell_cnt;
    uint32_t      cf_kmdfmt_cnt;
    uint32_t      cf_last_cell_idx;
    uint32_t      cf_last_alloc_fmt;
    uint64_t      pending_cf_fence;
    uint64_t      pending_cf_fence_off;
    uint64_t      probe_vram_off;
    uint64_t      probe_bypass_va;
    ls_cf_trace_entry cf_trace[LS_CF_TRACE_CAP];
    uint32_t      cf_trace_seq;

    /* Context & Sync handles (BO handles are per-VM inside d->vms[i].bos) */
    uint32_t      bo_gen;
    ls_ctx        ctxs[LS_MAX_CTXS];
    uint32_t      next_ctx_handle;
    ls_sync       syncs[LS_MAX_SYNCS];
    int16_t       sync_buckets[LS_SYNC_HASH_BUCKETS];
    int16_t       sync_free_head;
    uint32_t      next_sync_handle;

    /* Per-process VMs (0..127) + 13 hardware procid LRU state + shared L1/L2 PT pools */
    ls_vm         vms[LS_MAX_VMS];
    int           hw_pid_vm[LS_HW_PROCID_MAX + 1];
    uint64_t      hw_pid_fence[LS_HW_PROCID_MAX + 1];
    uint64_t      hw_pid_fence_gce[LS_HW_PROCID_MAX + 1];
    uint32_t      hw_pid_vpu_pins[LS_HW_PROCID_MAX + 1]; /* 1.3.37 active VC9000D/VC9000E DMA pins (lisuan_procid.c:103-112) */
    uint64_t      hw_pid_lru[LS_HW_PROCID_MAX + 1];
    uint64_t      hw_pid_tick;
    ls_pt_l1      pt_l1[LS_MAX_PT_L1];
    ls_pt_l2     *pt_l2;
    int32_t      *pt_l2_buckets;   /* LS_PT_L2_HASH_BUCKETS O(1) lookup buckets (-1 = empty) */
    int32_t       pt_l2_free_head; /* O(1) freelist head into pt_l2[] (-1 = full) */
    uint32_t      mapped_pages;
    int           huge_page_enabled; /* 1.3.26: 64 KiB VRAM huge pages (lisuan_drv.c:310, default 1) */
    uint32_t      huge_bos;          /* cumulative VRAM BOs mapped via MEM_TYPE_64KB */
    uint32_t      huge_active;       /* currently mapped MEM_TYPE_64KB VRAM BOs */
    ls_va_inv_cb  va_inv_cb;         /* 1.3.35 exact VA-range invalidation hook for SURF_PUBLISH PT cache */
    void         *va_inv_ctx;

    /* Dedicated kernel Blit VM surface cache + 16x256B command ring */
    int           blit_vm_ready;
    uint8_t       blit_vm_idx;
    ls_blit_slot  blit_slots[LS_BLIT_SLOTS];
    uint64_t      blit_lru_tick;
    uint64_t      blit_cmd_vram_off;
    uint64_t      blit_cmd_bypass_va;
    uint32_t      blit_cmd_slot;

    /* Cross-process IOSurface shared VRAM table (dynamically allocated [LS_MAX_SHARED_SURFS]) + O(1) hash */
    ls_shared_surf *shared_surfs;
    int16_t        *shared_surf_buckets;
    int16_t         shared_surf_free_head;
    uint32_t        shared_surf_count;
    uint32_t        shared_surf_orphan_unpins;
    uint64_t        pageoff_last_fence;
    uint64_t        pageoff_gce_last_fence;
    int             surfshare_tiled_enabled;
    uint32_t        pageoffs_tiled;

    /* Real DRM syncobj table (dynamically allocated [LS_MAX_SYNCOBJS]) + O(1) hash */
    ls_syncobj     *syncobjs;
    int16_t        *syncobj_buckets;
    int16_t         syncobj_free_head;
    uint32_t        syncobj_count;
    uint32_t        next_syncobj_handle;

    /* GFX Ring0 & hardware command state */
    void         *cmd_tmpl;
    uint64_t      ring0_vram_off;
    uint64_t      ring0_bypass_va;
    uint32_t      ring0_tail; /* in bytes, 0..LS_RING_SIZE-4 */
    uint8_t      *ring0_mmio_start;
    uint8_t      *ring0_mmio_size;
    uint8_t      *ring0_mmio_head;
    uint8_t      *ring0_mmio_tail;

    uint64_t      fence_vram_off;
    uint64_t      fence_bypass_va;
    uint64_t      last_fence;

    /* GCE Copy Ring1 (RB_INDEX_GCE, 0x10010..0x1001c; gf_ringbuffer.c:86-166, gf_job.c:353-434, gf_trans.c:93-160) */
    void         *gce_blt_tmpl;
    uint64_t      ring1_vram_off;
    uint64_t      ring1_bypass_va;
    uint32_t      ring1_tail; /* in bytes, 0..LS_RING_SIZE-4 */
    uint8_t      *ring1_mmio_start;
    uint8_t      *ring1_mmio_size;
    uint8_t      *ring1_mmio_head;
    uint8_t      *ring1_mmio_tail;
    uint64_t      gce_fence_vram_off;
    uint64_t      gce_fence_bypass_va;
    uint64_t      gce_last_fence;
    uint64_t      gce_cmd_vram_off;
    uint64_t      gce_cmd_bypass_va;
    uint32_t      gce_cmd_slot;
    uint64_t      gce_cmd_slot_fence[LS_GCE_CMD_SLOTS];
    uint64_t      gce_submits;
    int           gce_blit_enabled;
    int           gce_inited;

    uint64_t      dummy_vram_off;
    uint64_t      dummy_bypass_va;

    uint64_t      kcmd_vram_off;
    uint64_t      kcmd_bypass_va;
    uint32_t      kcmd_cursor; /* rotating offset inside 64 KiB kcmd ring (2048 x 32 B slots) */
    uint64_t     *kcmd_slot_fence; /* [LS_KCMD_SLOTS] Ring0 fence that retires each 32 B slot */

    /* Backpressure hint & telemetry for lock-free -EAGAIN retries in lsdrm.cpp */
    uint64_t      pending_wait_fence;
    uint8_t       pending_wait_is_gce; /* 1.3.49 1 = wait on gce_fence_vram_off (Ring1), 0 = fence_vram_off (Ring0) */
    uint32_t      ring_wait_hits;
    uint32_t      kcmd_wait_hits;
    uint32_t      procid_wait_hits;

    /* 1.3.16 WindowServer priority & hw_submission_limit scheduler
     * (lisuan_ring.c:110 hw_submission_limit=2, lisuan_sched_main.c:608-648) */
    ls_gfx_flight gfx_flight[LS_GFX_FLIGHT_CAP];
    uint32_t      gfx_flight_pos;
    int           sched_prio_enabled;
    uint32_t      sched_hw_limit;
    uint32_t      sched_ws_app_cap; /* 1.3.49 per-app Ring0 cap while WindowServer is active (default 1, 0=off) */
    const volatile int32_t *sched_high_waiters_ptr;
    int32_t       sched_high_waiters_local;
    uint64_t      sched_recent_owner[2];
    uint64_t      sched_recent_ts[2];
    uint32_t      sched_throttles;
    uint32_t      sched_ws_yields;

    uint64_t      submits;
    int           hw_inited;

    /* Per-process GPU time accounting state (strictly monotonic Ring0 execution cursor) */
    ls_gpu_job    job_q[LS_GPU_JOB_Q_CAP];
    uint32_t      job_q_head;
    uint32_t      job_q_count;
    uint64_t      gpu_cursor_abs;
    uint64_t      total_gpu_ns;
    int32_t       cur_bsd_pid;
    char          cur_proc_name[32];
    uint64_t      ws_owner_id;
    uint64_t      ws_last_fence;     /* 1.3.49 WindowServer's latest Ring0 fence */
    uint64_t      ws_last_submit_ts; /* 1.3.49 timestamp of WindowServer's latest Ring0 submit */

    /* 1.3.28 Guilty VM fault isolation on GPU hang soft-reset */
    int           ban_enabled;
    uint32_t      ban_threshold;
    uint32_t      banned_vms_total;
    uint32_t      banned_cs_rejects;
    ls_guilty_info last_guilty;

    /* 1.3.29 PCIe MSI Phb fence IRQ active flag (skip pre-doorbell clear_fence_irq when ISR owns 0x22c044) */
    int           irq_active;

    /* 1.3.30 Hardware clock gating (A1: 0x10768=0x01561021, 0x1076c=0x00461021; default 0 at boot) */
    int           cg_enabled;

    /* 1.3.65 Atomic opt-in post-reset/S3 chip-init epoch gate (0 at boot/reset/S3 until first EPOCH_ACK) */
    uint8_t       chip_epoch_inited;
    uint32_t      epoch_stales;
};

static void copy_proc_name(char dst[32], const char *src) {
    if (!dst) return;
    if (!src || !src[0]) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    for (; i < 31u && src[i] != '\0'; i++) dst[i] = src[i];
    dst[i] = '\0';
}

static int is_windowserver_name(const char *s) {
    static const char kWS[] = "WindowServer";
    if (!s) return 0;
    for (size_t i = 0; kWS[i] != '\0'; i++) {
        if (s[i] != kWS[i]) return 0;
    }
    return s[sizeof(kWS) - 1u] == '\0';
}

static inline uint64_t core_now_abs(const ls_render_dev *d) {
    return (d && d->env.now_ns_fn) ? d->env.now_ns_fn() : 0ULL;
}

static uint64_t align_up(uint64_t v, uint64_t a) {
    if (a <= 1ULL) return v;
    if ((a & (a - 1ULL)) == 0ULL) return (v + a - 1ULL) & ~(a - 1ULL);
    uint64_t rem = v % a;
    return rem ? (v + (a - rem)) : v;
}

static uint64_t align_down(uint64_t v, uint64_t a) {
    if (a <= 1ULL) return v;
    if ((a & (a - 1ULL)) == 0ULL) return v & ~(a - 1ULL);
    return v - (v % a);
}

/* ---- O(1) intrusive hash helpers for syncs[] and shared_surfs[] ---- */
static inline uint32_t sync_hash_idx(uint32_t h) {
    return ((h * 2654435761u) >> 20) & (LS_SYNC_HASH_BUCKETS - 1u);
}

static int16_t sync_find_slot(const ls_render_dev *d, uint32_t handle) {
    if (!d || !handle) return -1;
    int16_t cur = d->sync_buckets[sync_hash_idx(handle)];
    while (cur >= 0) {
        if (d->syncs[cur].used && d->syncs[cur].handle == handle) return cur;
        cur = d->syncs[cur].hash_next;
    }
    return -1;
}

static int16_t sync_alloc_insert(ls_render_dev *d, uint32_t handle) {
    int16_t slot = d->sync_free_head;
    if (slot < 0) return -1;
    d->sync_free_head = d->syncs[slot].hash_next;
    uint32_t b = sync_hash_idx(handle);
    d->syncs[slot].used      = 1;
    d->syncs[slot].handle    = handle;
    d->syncs[slot].hash_next = d->sync_buckets[b];
    d->sync_buckets[b]       = slot;
    return slot;
}

static void sync_unlink_and_free(ls_render_dev *d, int16_t slot) {
    if (!d || slot < 0 || slot >= (int16_t)LS_MAX_SYNCS || !d->syncs[slot].used) return;
    uint32_t b = sync_hash_idx(d->syncs[slot].handle);
    int16_t *pp = &d->sync_buckets[b];
    while (*pp >= 0) {
        if (*pp == slot) {
            *pp = d->syncs[slot].hash_next;
            break;
        }
        pp = &d->syncs[*pp].hash_next;
    }
    d->syncs[slot].used      = 0;
    d->syncs[slot].handle    = 0;
    d->syncs[slot].hash_next = d->sync_free_head;
    d->sync_free_head        = slot;
}

static inline uint64_t ls_hw_fence_now(const ls_render_dev *d) {
    if (!d || !d->hw_inited || !d->env.vram_cpu_base) return d ? d->last_fence : 0ULL;
    return *(volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off);
}

/* ---- O(1) intrusive hash helpers for real DRM syncobjs[] (per owner_id + handle) ---- */
static inline uint32_t syncobj_hash_idx(uint64_t owner_id, uint32_t handle) {
    uint64_t k = (owner_id >> 4) ^ ((uint64_t)handle * 2654435761ULL);
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)(k & (uint64_t)(LS_SYNCOBJ_HASH_BUCKETS - 1u));
}

static int16_t syncobj_find_slot(const ls_render_dev *d, uint64_t owner_id, uint32_t handle) {
    if (!d || !d->syncobjs || !d->syncobj_buckets || !handle) return -1;
    int16_t cur = d->syncobj_buckets[syncobj_hash_idx(owner_id, handle)];
    while (cur >= 0) {
        const ls_syncobj *so = &d->syncobjs[cur];
        if (so->used && so->owner_id == owner_id && so->handle == handle) return cur;
        cur = so->hash_next;
    }
    return -1;
}

static int16_t syncobj_alloc_insert(ls_render_dev *d, uint64_t owner_id, uint32_t handle) {
    if (!d || !d->syncobjs || !d->syncobj_buckets || d->syncobj_free_head < 0) return -1;
    int16_t slot = d->syncobj_free_head;
    d->syncobj_free_head = d->syncobjs[slot].hash_next;
    ls_syncobj *so = &d->syncobjs[slot];
    memset(so, 0, sizeof *so);
    uint32_t b = syncobj_hash_idx(owner_id, handle);
    so->used      = 1;
    so->handle    = handle;
    so->owner_id  = owner_id;
    so->hash_next = d->syncobj_buckets[b];
    d->syncobj_buckets[b] = slot;
    d->syncobj_count++;
    return slot;
}

static void syncobj_unlink_and_free(ls_render_dev *d, int16_t slot) {
    if (!d || !d->syncobjs || !d->syncobj_buckets ||
        slot < 0 || slot >= (int16_t)LS_MAX_SYNCOBJS || !d->syncobjs[slot].used) return;
    ls_syncobj *so = &d->syncobjs[slot];
    uint32_t b = syncobj_hash_idx(so->owner_id, so->handle);
    int16_t *pp = &d->syncobj_buckets[b];
    while (*pp >= 0) {
        if (*pp == slot) {
            *pp = so->hash_next;
            break;
        }
        pp = &d->syncobjs[*pp].hash_next;
    }
    so->used      = 0;
    so->handle    = 0;
    so->owner_id  = 0;
    so->hash_next = d->syncobj_free_head;
    d->syncobj_free_head = slot;
    if (d->syncobj_count > 0u) d->syncobj_count--;
}

static void syncobj_retire_locked(ls_syncobj *so, uint64_t hw_f) {
    if (!so || !so->used) return;
    if (so->has_fence && hw_f >= so->target_fence) {
        so->signaled     = 1;
        so->has_fence    = 0;
        so->target_fence = 0;
    }
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < so->tl_count; i++) {
        if (hw_f >= so->tl_fences[i]) {
            if (so->tl_points[i] > so->signaled_point) so->signaled_point = so->tl_points[i];
        } else {
            if (w != i) {
                so->tl_points[w] = so->tl_points[i];
                so->tl_fences[w] = so->tl_fences[i];
            }
            w++;
        }
    }
    so->tl_count = w;
}

static void syncobj_bind_signal_batch(ls_render_dev *d, uint64_t owner_id,
                                      const uint32_t *handles, const uint64_t *points,
                                      uint32_t count, uint64_t submit_fence) {
    if (!d || !d->syncobjs || !handles || count == 0u) return;
    uint64_t hw_f = ls_hw_fence_now(d);
    for (uint32_t i = 0u; i < count; i++) {
        int16_t slot = syncobj_find_slot(d, owner_id, handles[i]);
        if (slot < 0) continue;
        ls_syncobj *so = &d->syncobjs[slot];
        syncobj_retire_locked(so, hw_f);
        uint64_t pt = points ? points[i] : 0ULL;
        if (pt == 0ULL) {
            /* Binary syncobj (lisuan_sync.c:604 drm_syncobj_replace_fence) */
            if (submit_fence == 0ULL || hw_f >= submit_fence) {
                so->signaled     = 1;
                so->has_fence    = 0;
                so->target_fence = 0;
            } else {
                so->signaled     = 0;
                so->has_fence    = 1;
                so->target_fence = submit_fence;
            }
        } else {
            /* Timeline syncobj (lisuan_sync.c:602 drm_syncobj_add_point) */
            if (submit_fence == 0ULL || hw_f >= submit_fence) {
                if (pt > so->signaled_point) so->signaled_point = pt;
            } else {
                if (so->tl_count < LS_SYNCOBJ_TL_MAX) {
                    so->tl_points[so->tl_count] = pt;
                    so->tl_fences[so->tl_count] = submit_fence;
                    so->tl_count++;
                } else {
                    /* Queue full (>8 in-flight points on one syncobj): fold oldest two conservatively */
                    if (so->tl_points[1] > so->tl_points[0]) so->tl_points[0] = so->tl_points[1];
                    if (so->tl_fences[1] > so->tl_fences[0]) so->tl_fences[0] = so->tl_fences[1];
                    for (uint32_t k = 1u; k + 1u < LS_SYNCOBJ_TL_MAX; k++) {
                        so->tl_points[k] = so->tl_points[k + 1u];
                        so->tl_fences[k] = so->tl_fences[k + 1u];
                    }
                    so->tl_points[LS_SYNCOBJ_TL_MAX - 1u] = pt;
                    so->tl_fences[LS_SYNCOBJ_TL_MAX - 1u] = submit_fence;
                }
            }
        }
    }
}

static void syncobj_retire_all_on_reset(ls_render_dev *d) {
    if (!d || !d->syncobjs) return;
    for (uint32_t i = 0u; i < LS_MAX_SYNCOBJS; i++) {
        ls_syncobj *so = &d->syncobjs[i];
        if (!so->used) continue;
        if (so->has_fence) {
            so->signaled     = 1;
            so->has_fence    = 0;
            so->target_fence = 0;
        }
        for (uint32_t k = 0u; k < so->tl_count; k++) {
            if (so->tl_points[k] > so->signaled_point) so->signaled_point = so->tl_points[k];
        }
        so->tl_count = 0u;
    }
}

static inline uint32_t surf_hash_idx(uint32_t surface_id, uint32_t plane) {
    uint32_t k = surface_id ^ (plane * 0x9e3779b1u);
    return ((k * 2654435761u) >> 20) & (LS_SURF_HASH_BUCKETS - 1u);
}

static int shared_surf_find_slot(const ls_render_dev *d, uint32_t surface_id, uint32_t plane) {
    if (!d || !d->shared_surfs || !d->shared_surf_buckets || !surface_id) return -1;
    int16_t cur = d->shared_surf_buckets[surf_hash_idx(surface_id, plane)];
    while (cur >= 0) {
        const ls_shared_surf *ss = &d->shared_surfs[cur];
        if (ss->used && ss->surface_id == surface_id && ss->plane == plane) return (int)cur;
        cur = ss->hash_next;
    }
    return -1;
}

static void shared_surf_hash_insert(ls_render_dev *d, int16_t slot) {
    ls_shared_surf *ss = &d->shared_surfs[slot];
    if (ss->in_hash) return;
    uint32_t b = surf_hash_idx(ss->surface_id, ss->plane);
    ss->hash_next             = d->shared_surf_buckets[b];
    d->shared_surf_buckets[b] = slot;
    ss->in_hash               = 1;
}

static void shared_surf_hash_remove(ls_render_dev *d, int16_t slot) {
    ls_shared_surf *ss = &d->shared_surfs[slot];
    if (!ss->in_hash || !d->shared_surf_buckets) return;
    uint32_t b = surf_hash_idx(ss->surface_id, ss->plane);
    int16_t *pp = &d->shared_surf_buckets[b];
    while (*pp >= 0) {
        if (*pp == slot) {
            *pp = ss->hash_next;
            break;
        }
        pp = &d->shared_surfs[*pp].hash_next;
    }
    ss->hash_next = -1;
    ss->in_hash   = 0;
}

static int16_t shared_surf_alloc_slot(ls_render_dev *d) {
    int16_t slot = d->shared_surf_free_head;
    if (slot < 0) return -1;
    d->shared_surf_free_head        = d->shared_surfs[slot].hash_next;
    d->shared_surfs[slot].hash_next = -1;
    d->shared_surfs[slot].in_hash   = 0;
    return slot;
}

static void shared_surf_free_slot(ls_render_dev *d, int16_t slot) {
    d->shared_surfs[slot].used      = 0;
    d->shared_surfs[slot].in_hash   = 0;
    d->shared_surfs[slot].hash_next = d->shared_surf_free_head;
    d->shared_surf_free_head        = slot;
}

/* ---- Generic VRAM/VA free-only sorted extent allocator (O(free holes), no cap on live BOs) ---- */
enum {
    LS_SPAN_FIRST_FIT_LOW = 0,
    LS_SPAN_BEST_FIT_LOW  = 1,
    LS_SPAN_BEST_FIT_HIGH = 2
};

static int span_carve_at(vram_span *spans, uint32_t *nspans, uint32_t max_spans,
                         uint64_t *used, uint32_t idx, uint64_t a_off, uint64_t size) {
    if (idx >= *nspans) return -EINVAL;
    uint64_t s_off = spans[idx].off;
    uint64_t s_end = s_off + spans[idx].size;
    if (a_off < s_off || a_off > s_end || (s_end - a_off) < size) return -EINVAL;

    uint64_t lead  = a_off - s_off;
    uint64_t trail = (s_end - a_off) - size;
    if (lead && trail) {
        if (*nspans >= max_spans) return -ENOMEM;
        memmove(&spans[idx + 2u], &spans[idx + 1u], (*nspans - idx - 1u) * sizeof(vram_span));
        spans[idx]      = (vram_span){ s_off, lead, 1 };
        spans[idx + 1u] = (vram_span){ a_off + size, trail, 1 };
        (*nspans)++;
    } else if (lead) {
        spans[idx] = (vram_span){ s_off, lead, 1 };
    } else if (trail) {
        spans[idx] = (vram_span){ a_off + size, trail, 1 };
    } else {
        memmove(&spans[idx], &spans[idx + 1u], (*nspans - idx - 1u) * sizeof(vram_span));
        (*nspans)--;
    }
    *used += size;
    return 0;
}

static int span_alloc_policy(vram_span *spans, uint32_t *nspans, uint32_t max_spans, uint64_t *used,
                             uint64_t size, uint64_t align, int policy, uint64_t *off_out) {
    if (size < LS_PAGE_SIZE) size = LS_PAGE_SIZE;
    if (align < LS_PAGE_SIZE) align = LS_PAGE_SIZE;
    size = align_up(size, LS_PAGE_SIZE);

    if (policy == LS_SPAN_FIRST_FIT_LOW) {
        for (uint32_t i = 0; i < *nspans; i++) {
            uint64_t s_off = spans[i].off;
            uint64_t s_sz  = spans[i].size;
            if (s_sz < size) continue;
            uint64_t s_end = s_off + s_sz;
            uint64_t a_off = align_up(s_off, align);
            if (a_off < s_off || a_off > s_end || (s_end - a_off) < size) continue;
            if (a_off > s_off && (s_end - a_off) > size && *nspans >= max_spans) continue;
            if (span_carve_at(spans, nspans, max_spans, used, i, a_off, size) != 0) continue;
            *off_out = a_off;
            return 0;
        }
        return -ENOMEM;
    }

    uint32_t best_i  = *nspans;
    uint64_t best_sz = ~0ULL;
    uint64_t best_a  = 0ULL;
    if (policy == LS_SPAN_BEST_FIT_HIGH) {
        for (uint32_t r = *nspans; r > 0u; r--) {
            uint32_t i     = r - 1u;
            uint64_t s_off = spans[i].off;
            uint64_t s_sz  = spans[i].size;
            if (s_sz < size) continue;
            uint64_t s_end = s_off + s_sz;
            uint64_t a_off = align_down(s_end - size, align);
            if (a_off < s_off) continue;
            if (a_off > s_off && (s_end - a_off) > size && *nspans >= max_spans) continue;
            if (s_sz < best_sz) {
                best_sz = s_sz;
                best_i  = i;
                best_a  = a_off;
                if (s_sz == size) break; /* exact fit at highest address */
            }
        }
    } else {
        for (uint32_t i = 0; i < *nspans; i++) {
            uint64_t s_off = spans[i].off;
            uint64_t s_sz  = spans[i].size;
            if (s_sz < size) continue;
            uint64_t s_end = s_off + s_sz;
            uint64_t a_off = align_up(s_off, align);
            if (a_off < s_off || a_off > s_end || (s_end - a_off) < size) continue;
            if (a_off > s_off && (s_end - a_off) > size && *nspans >= max_spans) continue;
            if (s_sz < best_sz) {
                best_sz = s_sz;
                best_i  = i;
                best_a  = a_off;
                if (s_sz == size) break; /* exact fit at lowest address */
            }
        }
    }
    if (best_i >= *nspans) return -ENOMEM;
    int rc = span_carve_at(spans, nspans, max_spans, used, best_i, best_a, size);
    if (rc == 0) *off_out = best_a;
    return rc;
}

static int span_alloc(vram_span *spans, uint32_t *nspans, uint32_t max_spans, uint64_t *used,
                      uint64_t size, uint64_t align, uint64_t *off_out) {
    return span_alloc_policy(spans, nspans, max_spans, used, size, align, LS_SPAN_FIRST_FIT_LOW, off_out);
}

static void span_free(vram_span *spans, uint32_t *nspans, uint32_t max_spans,
                      uint64_t *used, uint64_t off, uint64_t size) {
    if (size < LS_PAGE_SIZE) size = LS_PAGE_SIZE;
    size = align_up(size, LS_PAGE_SIZE);

    /* Binary search first free span with spans[pos].off >= off */
    uint32_t lo = 0, hi = *nspans;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (spans[mid].off < off) lo = mid + 1;
        else hi = mid;
    }
    uint32_t pos = lo;

    /* Guard against double-free overlap */
    if (pos > 0 && spans[pos - 1].off + spans[pos - 1].size > off) return;
    if (pos < *nspans && off + size > spans[pos].off) return;

    *used = (*used >= size) ? (*used - size) : 0ULL;

    int merge_prev = (pos > 0 && spans[pos - 1].off + spans[pos - 1].size == off);
    int merge_next = (pos < *nspans && off + size == spans[pos].off);
    if (merge_prev && merge_next) {
        spans[pos - 1].size += size + spans[pos].size;
        memmove(&spans[pos], &spans[pos + 1], (*nspans - pos - 1) * sizeof(vram_span));
        (*nspans)--;
    } else if (merge_prev) {
        spans[pos - 1].size += size;
    } else if (merge_next) {
        spans[pos].off   = off;
        spans[pos].size += size;
    } else if (*nspans < max_spans) {
        memmove(&spans[pos + 1], &spans[pos], (*nspans - pos) * sizeof(vram_span));
        spans[pos] = (vram_span){ off, size, 1 };
        (*nspans)++;
    }
}

static int vram_alloc(ls_render_dev *d, uint64_t size, uint64_t align, uint64_t *off_out) {
    int pol = (d && d->vram_bestfit_enabled) ? LS_SPAN_BEST_FIT_LOW : LS_SPAN_FIRST_FIT_LOW;
    return span_alloc_policy(d->spans, &d->nspans, LS_MAX_VRAM_SPANS, &d->vram_used, size, align, pol, off_out);
}
static void vram_free(ls_render_dev *d, uint64_t off, uint64_t size) {
    span_free(d->spans, &d->nspans, LS_MAX_VRAM_SPANS, &d->vram_used, off, size);
}
static int invis_vram_alloc_dir(ls_render_dev *d, uint64_t size, uint64_t align, int prefer_high, uint64_t *off_out) {
    int pol = LS_SPAN_FIRST_FIT_LOW;
    if (d && d->vram_bestfit_enabled) {
        pol = prefer_high ? LS_SPAN_BEST_FIT_HIGH : LS_SPAN_BEST_FIT_LOW;
    }
    return span_alloc_policy(d->invis_spans, &d->invis_nspans, LS_MAX_VRAM_SPANS, &d->invis_vram_used,
                             size, align, pol, off_out);
}
static void invis_vram_free(ls_render_dev *d, uint64_t off, uint64_t size) {
    span_free(d->invis_spans, &d->invis_nspans, LS_MAX_VRAM_SPANS, &d->invis_vram_used, off, size);
}

static uint64_t invis_vram_max_free_bytes(const ls_render_dev *d) {
    if (!d || d->invis_vram_size == 0ULL) return 0ULL;
    uint64_t mx = 0ULL;
    for (uint32_t i = 0; i < d->invis_nspans; i++) {
        if (d->invis_spans[i].free && d->invis_spans[i].size > mx) {
            mx = d->invis_spans[i].size;
        }
    }
    return mx;
}

/* 1.3.63 Scheme C: check if top-128 largest 64 KiB-aligned High-VRAM fragments sum to >= size within reserve.
 * Uses d->sg_scratch (under gLock) so zero large arrays are placed on XNU's 16 KiB kernel stack. */
static int invis_sg_can_fit(ls_render_dev *d, uint64_t size, uint64_t reserve) {
    if (!d || !d->vram_sg_enabled || d->invis_vram_size == 0ULL) return 0;
    if (size < (2ULL * LS_HUGE_PAGE_SIZE) || (size & (LS_HUGE_PAGE_SIZE - 1ULL)) != 0ULL) return 0;
    if (reserve > 0ULL && (size + reserve > d->invis_vram_size ||
                           d->invis_vram_used + size + reserve > d->invis_vram_size)) {
        return 0;
    }
    uint16_t top_cnt = 0u;
    uint16_t min_idx = 0u;
    uint64_t sum     = 0ULL;
    for (uint32_t i = 0; i < d->invis_nspans; i++) {
        if (!d->invis_spans[i].free) continue;
        uint64_t s_off = d->invis_spans[i].off;
        uint64_t s_end = s_off + d->invis_spans[i].size;
        uint64_t a_off = align_up(s_off, LS_HUGE_PAGE_SIZE);
        uint64_t a_end = align_down(s_end, LS_HUGE_PAGE_SIZE);
        if (a_end <= a_off) continue;
        uint64_t usz = a_end - a_off;
        if (a_off > s_off && a_end < s_end && d->invis_nspans >= LS_MAX_VRAM_SPANS) continue;
        if (top_cnt < LS_MAX_VRAM_SG_EXTENTS) {
            d->sg_scratch[top_cnt].size = usz;
            if (top_cnt == 0u || usz < d->sg_scratch[min_idx].size) min_idx = top_cnt;
            top_cnt++;
            sum += usz;
            if (sum >= size) return 1;
        } else if (usz > d->sg_scratch[min_idx].size) {
            sum += usz - d->sg_scratch[min_idx].size;
            d->sg_scratch[min_idx].size = usz;
            if (sum >= size) return 1;
            min_idx = 0u;
            for (uint16_t k = 1u; k < LS_MAX_VRAM_SG_EXTENTS; k++) {
                if (d->sg_scratch[k].size < d->sg_scratch[min_idx].size) min_idx = k;
            }
        }
    }
    return 0;
}

/* 1.3.63 Scheme C: stitch up to LS_MAX_VRAM_SG_EXTENTS 64 KiB-aligned High-VRAM chunks (largest-first)
 * into an ascending-address extent list. Atomic rollback leaves invis_spans untouched on any failure. */
static int invis_vram_alloc_sg(ls_render_dev *d, uint64_t size, uint64_t reserve,
                               uint64_t *single_off_out, ls_vram_extent **exts_out, uint16_t *nextents_out) {
    if (!d || !d->vram_sg_enabled || d->invis_vram_size == 0ULL ||
        !single_off_out || !exts_out || !nextents_out) {
        return -EINVAL;
    }
    *single_off_out = 0ULL;
    *exts_out       = NULL;
    *nextents_out   = 0u;
    if (!invis_sg_can_fit(d, size, reserve)) return -ENOMEM;

    uint64_t rem = size;
    uint16_t cnt = 0u;
    while (rem > 0ULL && cnt < LS_MAX_VRAM_SG_EXTENTS) {
        uint32_t best_i   = d->invis_nspans;
        uint64_t best_usz = 0ULL;
        uint64_t best_end = 0ULL;
        for (uint32_t i = 0; i < d->invis_nspans; i++) {
            if (!d->invis_spans[i].free) continue;
            uint64_t s_off = d->invis_spans[i].off;
            uint64_t s_end = s_off + d->invis_spans[i].size;
            uint64_t a_off = align_up(s_off, LS_HUGE_PAGE_SIZE);
            uint64_t a_end = align_down(s_end, LS_HUGE_PAGE_SIZE);
            if (a_end <= a_off) continue;
            uint64_t usz    = a_end - a_off;
            uint64_t take_i = (usz > rem) ? rem : usz;
            uint64_t c_off  = a_end - take_i;
            if (c_off > s_off && a_end < s_end && d->invis_nspans >= LS_MAX_VRAM_SPANS) continue;
            if (usz > best_usz) {
                best_usz = usz;
                best_i   = i;
                best_end = a_end;
            }
        }
        if (best_i >= d->invis_nspans || best_usz < LS_HUGE_PAGE_SIZE) break;
        uint64_t take      = (best_usz > rem) ? rem : best_usz;
        uint64_t carve_off = best_end - take;
        if (span_carve_at(d->invis_spans, &d->invis_nspans, LS_MAX_VRAM_SPANS,
                          &d->invis_vram_used, best_i, carve_off, take) != 0) {
            break;
        }
        d->sg_scratch[cnt].off  = carve_off;
        d->sg_scratch[cnt].size = take;
        cnt++;
        rem -= take;
    }
    if (rem != 0ULL || cnt == 0u) {
        for (uint16_t k = 0u; k < cnt; k++) {
            invis_vram_free(d, d->sg_scratch[k].off, d->sg_scratch[k].size);
        }
        return -ENOMEM;
    }

    /* Sort ascending by physical offset and coalesce any adjacent extents */
    for (uint16_t i = 1u; i < cnt; i++) {
        ls_vram_extent key = d->sg_scratch[i];
        uint16_t j = i;
        while (j > 0u && d->sg_scratch[j - 1u].off > key.off) {
            d->sg_scratch[j] = d->sg_scratch[j - 1u];
            j--;
        }
        d->sg_scratch[j] = key;
    }
    uint16_t mcnt = 0u;
    for (uint16_t i = 0u; i < cnt; i++) {
        if (mcnt > 0u &&
            d->sg_scratch[mcnt - 1u].off + d->sg_scratch[mcnt - 1u].size == d->sg_scratch[i].off) {
            d->sg_scratch[mcnt - 1u].size += d->sg_scratch[i].size;
        } else {
            d->sg_scratch[mcnt++] = d->sg_scratch[i];
        }
    }
    if (mcnt == 1u) {
        *single_off_out = d->sg_scratch[0].off;
        return 0;
    }
    ls_vram_extent *arr = (ls_vram_extent *)g_core_ops.zalloc((size_t)mcnt * sizeof(ls_vram_extent));
    if (!arr) {
        for (uint16_t k = 0u; k < mcnt; k++) {
            invis_vram_free(d, d->sg_scratch[k].off, d->sg_scratch[k].size);
        }
        return -ENOMEM;
    }
    memcpy(arr, d->sg_scratch, (size_t)mcnt * sizeof(ls_vram_extent));
    *single_off_out = arr[0].off;
    *exts_out       = arr;
    *nextents_out   = mcnt;
    return 0;
}

static const ls_vram_extent *bo_get_extents(const ls_render_dev *d, const ls_bo *b,
                                            uint16_t *nextents_out, uint64_t *base_off_out) {
    if (nextents_out) *nextents_out = 0u;
    if (base_off_out) *base_off_out = b ? b->vram_off : 0ULL;
    if (!b) return NULL;
    if (d && d->shared_surfs && b->shared_slot > 0u && b->shared_slot <= LS_MAX_SHARED_SURFS) {
        const ls_shared_surf *ss = &d->shared_surfs[b->shared_slot - 1u];
        if (base_off_out) *base_off_out = ss->vram_off;
        if (ss->vram_nextents >= 2u && ss->vram_extents) {
            if (nextents_out) *nextents_out = ss->vram_nextents;
            return ss->vram_extents;
        }
        return NULL;
    }
    if (b->vram_nextents >= 2u && b->vram_extents) {
        if (nextents_out) *nextents_out = b->vram_nextents;
        return b->vram_extents;
    }
    return NULL;
}

static void bo_attach_invis_vram(ls_render_dev *d, ls_bo *b,
                                 uint64_t off, ls_vram_extent *exts, uint16_t nextents) {
    b->vram_off      = off;
    b->vram_extents  = (nextents >= 2u) ? exts : NULL;
    b->vram_nextents = (nextents >= 2u && exts) ? nextents : 0u;
    b->is_invis      = 1;
    if (b->vram_nextents >= 2u && d) {
        d->sg_bos++;
        d->sg_active++;
        d->sg_extents += (uint32_t)b->vram_nextents;
    }
}

static void bo_free_invis_vram(ls_render_dev *d, ls_bo *b) {
    if (!d || !b) return;
    if (b->vram_nextents >= 2u && b->vram_extents) {
        for (uint16_t k = 0u; k < b->vram_nextents; k++) {
            invis_vram_free(d, b->vram_extents[k].off, b->vram_extents[k].size);
        }
        if (d->sg_active > 0u) d->sg_active--;
        d->sg_extents = (d->sg_extents >= (uint32_t)b->vram_nextents)
                      ? (d->sg_extents - (uint32_t)b->vram_nextents) : 0u;
        g_core_ops.zfree(b->vram_extents);
    } else if (b->size > 0ULL) {
        invis_vram_free(d, b->vram_off, b->size);
    }
    b->vram_extents  = NULL;
    b->vram_nextents = 0u;
    b->vram_off      = 0ULL;
}

static void invis_raw_free(ls_render_dev *d, uint64_t off, uint64_t size,
                           ls_vram_extent *exts, uint16_t nextents) {
    if (!d) return;
    if (nextents >= 2u && exts) {
        for (uint16_t k = 0u; k < nextents; k++) {
            invis_vram_free(d, exts[k].off, exts[k].size);
        }
        g_core_ops.zfree(exts);
    } else if (size > 0ULL) {
        invis_vram_free(d, off, size);
    }
}

static void ss_attach_invis_vram(ls_render_dev *d, ls_shared_surf *ss,
                                 uint64_t off, ls_vram_extent *exts, uint16_t nextents) {
    ss->vram_off      = off;
    ss->vram_extents  = (nextents >= 2u) ? exts : NULL;
    ss->vram_nextents = (nextents >= 2u && exts) ? nextents : 0u;
    if (ss->vram_nextents >= 2u && d) {
        d->sg_bos++;
        d->sg_active++;
        d->sg_extents += (uint32_t)ss->vram_nextents;
    }
}

static void ss_free_invis_vram(ls_render_dev *d, ls_shared_surf *ss) {
    if (!d || !ss) return;
    if (ss->vram_nextents >= 2u && ss->vram_extents) {
        for (uint16_t k = 0u; k < ss->vram_nextents; k++) {
            invis_vram_free(d, ss->vram_extents[k].off, ss->vram_extents[k].size);
        }
        if (d->sg_active > 0u) d->sg_active--;
        d->sg_extents = (d->sg_extents >= (uint32_t)ss->vram_nextents)
                      ? (d->sg_extents - (uint32_t)ss->vram_nextents) : 0u;
        g_core_ops.zfree(ss->vram_extents);
    } else if (ss->size > 0ULL) {
        invis_vram_free(d, ss->vram_off, ss->size);
    }
    ss->vram_extents  = NULL;
    ss->vram_nextents = 0u;
    ss->vram_off      = 0ULL;
}
static int va_alloc_vm(ls_vm *vm, uint64_t size, uint64_t align, uint64_t *va_out) {
    return span_alloc(vm->va_spans, &vm->va_nspans, LS_MAX_VM_VA_SPANS, &vm->va_used, size, align, va_out);
}
static void va_free_vm(ls_vm *vm, uint64_t va, uint64_t size) {
    span_free(vm->va_spans, &vm->va_nspans, LS_MAX_VM_VA_SPANS, &vm->va_used, va, size);
}
static int va64_alloc_vm(ls_vm *vm, uint64_t size, uint64_t align, uint64_t *va_out) {
    if (!vm->va64_spans) {
        vram_span *sp = (vram_span *)g_core_ops.zalloc(sizeof(vram_span) * LS_MAX_VM_VA_SPANS);
        if (!sp) return -ENOMEM;
        vm->va64_spans    = sp;
        vm->va64_spans[0] = (vram_span){ LS_VA64K_BASE, LS_VA64K_SIZE, 1 };
        vm->va64_nspans   = 1u;
        vm->va64_used     = 0ULL;
    }
    return span_alloc(vm->va64_spans, &vm->va64_nspans, LS_MAX_VM_VA_SPANS, &vm->va64_used, size, align, va_out);
}
static void va64_free_vm(ls_vm *vm, uint64_t va, uint64_t size) {
    if (!vm->va64_spans) return;
    span_free(vm->va64_spans, &vm->va64_nspans, LS_MAX_VM_VA_SPANS, &vm->va64_used, va, size);
}

/* ---- Hardware CF/CL cell-level free-only sorted extent allocator (lisuan_vm.c:662-701) ---- */
static void wait_ring0_fence(ls_render_dev *d, uint64_t target);
static void cf_pool_free(ls_render_dev *d, uint32_t cell_start, uint32_t cells);

static void cf_defer_drain_locked(ls_render_dev *d, int force_all) {
    if (!d || d->cf_defer_count == 0u) return;
    uint64_t hw_f = force_all ? 0ULL : ls_hw_fence_now(d);
    while (d->cf_defer_count > 0u) {
        ls_cf_defer_entry *e = &d->cf_defer[d->cf_defer_head];
        if (!force_all && hw_f < e->retire_fence) break;
        cf_pool_free(d, e->cell_start, e->cell_count);
        d->cf_defer_head = (d->cf_defer_head + 1u) & (LS_CF_DEFER_CAP - 1u);
        d->cf_defer_count--;
    }
}

static void cf_defer_enqueue_locked(ls_render_dev *d, uint32_t cell_start, uint32_t cells) {
    if (!d || cells == 0u) return;
    cf_defer_drain_locked(d, 0);
    if (!d->hw_inited || d->last_fence == 0ULL || ls_hw_fence_now(d) >= d->last_fence) {
        cf_pool_free(d, cell_start, cells);
        return;
    }
    if (d->cf_defer_count >= LS_CF_DEFER_CAP) {
        uint64_t oldest_f = d->cf_defer[d->cf_defer_head].retire_fence;
        wait_ring0_fence(d, oldest_f);
        cf_defer_drain_locked(d, 0);
        if (d->cf_defer_count >= LS_CF_DEFER_CAP) {
            ls_cf_defer_entry *e = &d->cf_defer[d->cf_defer_head];
            cf_pool_free(d, e->cell_start, e->cell_count);
            d->cf_defer_head = (d->cf_defer_head + 1u) & (LS_CF_DEFER_CAP - 1u);
            d->cf_defer_count--;
        }
    }
    uint32_t tail = (d->cf_defer_head + d->cf_defer_count) & (LS_CF_DEFER_CAP - 1u);
    d->cf_defer[tail].cell_start   = cell_start;
    d->cf_defer[tail].cell_count   = cells;
    d->cf_defer[tail].retire_fence = d->last_fence;
    d->cf_defer_count++;
}

static int cf_pool_alloc(ls_render_dev *d, uint32_t cells, uint32_t *cell_start_out) {
    if (!d || !d->cf_spans || cells == 0u || !cell_start_out) return -EINVAL;
    cf_defer_drain_locked(d, 0);
    for (int attempt = 0; attempt < 2; attempt++) {
        for (uint32_t i = 0; i < d->cf_nspans; i++) {
            if (d->cf_spans[i].size < (uint64_t)cells) continue;
            uint64_t start = d->cf_spans[i].off;
            uint64_t trail = d->cf_spans[i].size - (uint64_t)cells;
            if (trail > 0ULL) {
                d->cf_spans[i].off  = start + (uint64_t)cells;
                d->cf_spans[i].size = trail;
            } else {
                memmove(&d->cf_spans[i], &d->cf_spans[i + 1], (d->cf_nspans - i - 1u) * sizeof(vram_span));
                d->cf_nspans--;
            }
            d->cf_cells_used += (uint64_t)cells;
            *cell_start_out = (uint32_t)start;
            return 0;
        }
        if (attempt == 0 && d->cf_defer_count > 0u) {
            uint64_t oldest_f = d->cf_defer[d->cf_defer_head].retire_fence;
            wait_ring0_fence(d, oldest_f);
            cf_defer_drain_locked(d, 0);
        } else {
            break;
        }
    }
    return -ENOMEM;
}

static void cf_pool_free(ls_render_dev *d, uint32_t cell_start, uint32_t cells) {
    if (!d || !d->cf_spans || cells == 0u) return;
    uint64_t off = (uint64_t)cell_start;
    uint64_t sz  = (uint64_t)cells;
    uint32_t lo = 0, hi = d->cf_nspans;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (d->cf_spans[mid].off < off) lo = mid + 1;
        else hi = mid;
    }
    uint32_t pos = lo;
    if (pos > 0 && d->cf_spans[pos - 1].off + d->cf_spans[pos - 1].size > off) return;
    if (pos < d->cf_nspans && off + sz > d->cf_spans[pos].off) return;

    d->cf_cells_used = (d->cf_cells_used >= sz) ? (d->cf_cells_used - sz) : 0ULL;

    int merge_prev = (pos > 0 && d->cf_spans[pos - 1].off + d->cf_spans[pos - 1].size == off);
    int merge_next = (pos < d->cf_nspans && off + sz == d->cf_spans[pos].off);
    if (merge_prev && merge_next) {
        d->cf_spans[pos - 1].size += sz + d->cf_spans[pos].size;
        memmove(&d->cf_spans[pos], &d->cf_spans[pos + 1], (d->cf_nspans - pos - 1u) * sizeof(vram_span));
        d->cf_nspans--;
    } else if (merge_prev) {
        d->cf_spans[pos - 1].size += sz;
    } else if (merge_next) {
        d->cf_spans[pos].off   = off;
        d->cf_spans[pos].size += sz;
    } else if (d->cf_nspans < LS_MAX_CF_SPANS) {
        memmove(&d->cf_spans[pos + 1], &d->cf_spans[pos], (d->cf_nspans - pos) * sizeof(vram_span));
        d->cf_spans[pos] = (vram_span){ off, sz, 1 };
        d->cf_nspans++;
    }
}

/* Exact port of gf_calc_cl_dpa (gf_trans.c:16-32) for 6-MHB / 3-MHB channel-interleaved CL DPA */
static uint64_t gf_calc_cl_dpa(uint64_t start_addr, uint32_t mhb_num) {
    if (mhb_num == 6u) {
        uint64_t pa_rm = (start_addr >> 7) * 22ULL + ((start_addr & 0x7fULL) / 6ULL);
        return pa_rm * 6ULL + ((start_addr & 0x7fULL) % 6ULL);
    } else if (mhb_num == 3u) {
        uint64_t pa_rm = (start_addr >> 7) * 43ULL + ((start_addr & 0x7fULL) / 3ULL);
        return pa_rm * 3ULL + ((start_addr & 0x7fULL) % 3ULL);
    }
    return start_addr;
}

/* ---- Dedicated kernel/PT arena allocator [32..48 MiB) + 4KB page recycling ---- */
static int pt_arena_alloc(ls_render_dev *d, uint64_t size, uint64_t align, uint64_t *off_out) {
    if (size < LS_PAGE_SIZE) size = LS_PAGE_SIZE;
    if (align < LS_PAGE_SIZE) align = LS_PAGE_SIZE;
    size = align_up(size, LS_PAGE_SIZE);
    uint64_t a = align_up(d->pt_arena_cur, align);
    if (a + size > d->pt_arena_end) return -ENOMEM;
    d->pt_arena_cur = a + size;
    *off_out = a;
    return 0;
}

static int pt_page_alloc(ls_render_dev *d, uint64_t *off_out) {
    if (d->pt_free_pages && d->pt_free_count > 0) {
        *off_out = d->pt_free_pages[--d->pt_free_count];
        return 0;
    }
    return pt_arena_alloc(d, LS_PAGE_SIZE, LS_PAGE_SIZE, off_out);
}

static void pt_page_free(ls_render_dev *d, uint64_t off) {
    if (d->pt_free_pages && d->pt_free_count < LS_PT_MAX_FREE) {
        d->pt_free_pages[d->pt_free_count++] = off;
    }
}

/* ---- Per-process hardware VM (procid 1..13) management ---- */
static const ls_vm *vm_find_const(const ls_render_dev *d, uint64_t owner_id, uint8_t *idx_out) {
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        if (d->vms[i].used && d->vms[i].owner_id == owner_id) {
            if (idx_out) *idx_out = i;
            return &d->vms[i];
        }
    }
    return NULL;
}

static void wait_ring0_fence(ls_render_dev *d, uint64_t target) {
    if (!d || !d->hw_inited || target == 0 || !d->env.udelay_fn || !d->env.vram_cpu_base) return;
    volatile uint64_t *fp = (volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off);
    for (uint32_t tries = 0; tries < 5000 && *fp < target; tries++) {
        d->env.udelay_fn(100);
    }
}

static inline uint64_t ls_gce_fence_now(const ls_render_dev *d) {
    if (!d || !d->gce_inited || !d->env.vram_cpu_base) return 0ULL;
    return *(volatile uint64_t *)(d->env.vram_cpu_base + d->gce_fence_vram_off);
}

static void wait_ring1_fence(ls_render_dev *d, uint64_t target) {
    if (!d || !d->gce_inited || target == 0 || !d->env.udelay_fn || !d->env.vram_cpu_base) return;
    volatile uint64_t *fp = (volatile uint64_t *)(d->env.vram_cpu_base + d->gce_fence_vram_off);
    for (uint32_t tries = 0; tries < 5000 && *fp < target; tries++) {
        d->env.udelay_fn(100);
    }
}

static int vm_acquire_hw_procid(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx) {
    if (vm->procid >= 1 && vm->procid <= LS_HW_PROCID_MAX &&
        d->hw_pid_vm[vm->procid] == (int)vm_idx) {
        d->hw_pid_lru[vm->procid] = ++d->hw_pid_tick;
        return vm->procid;
    }
    int chosen = -1;
    for (int pid = 1; pid <= LS_HW_PROCID_MAX; pid++) {
        if (d->hw_pid_vm[pid] < 0) { chosen = pid; break; }
    }
    if (chosen < 0) {
        /* Evict an ALREADY-IDLE least-recently-used hw procid (lisuan_procid.c:159-203).
         * NEVER busy-wait under gLock and NEVER steal an in-flight hw procid: if all 13
         * slots are still executing on GPU, return -EAGAIN + earliest in-flight fence so
         * caller waits lock-free outside gLock and retries. */
        uint64_t hw_f  = ls_hw_fence_now(d);
        uint64_t hw_f1 = ls_gce_fence_now(d);
        int idle_pid = -1;
        uint64_t idle_lru = ~0ULL;
        int earliest_pid = -1;
        uint64_t earliest_fence = 0ULL;
        for (int pid = 1; pid <= LS_HW_PROCID_MAX; pid++) {
            uint64_t pf  = d->hw_pid_fence[pid];
            uint64_t pf1 = d->hw_pid_fence_gce[pid];
            int r0_idle  = (pf == 0ULL || hw_f >= pf);
            int r1_idle  = (!d->gce_inited || pf1 == 0ULL || hw_f1 >= pf1);
            int vpu_idle = (d->hw_pid_vpu_pins[pid] == 0u);
            if (r0_idle && r1_idle && vpu_idle) {
                if (idle_pid < 0 || d->hw_pid_lru[pid] < idle_lru) {
                    idle_pid = pid;
                    idle_lru = d->hw_pid_lru[pid];
                }
            } else if (!r0_idle && (earliest_pid < 0 || pf < earliest_fence)) {
                earliest_fence = pf;
                earliest_pid = pid;
            }
        }
        if (idle_pid < 0) {
            d->procid_wait_hits++;
            d->pending_wait_fence  = (earliest_pid >= 0) ? d->hw_pid_fence[earliest_pid] : 0ULL;
            d->pending_wait_is_gce = 0u;
            return -EAGAIN;
        }
        chosen = idle_pid;
        int old_vm = d->hw_pid_vm[chosen];
        if (old_vm >= 0 && old_vm < LS_MAX_VMS && d->vms[old_vm].used && d->vms[old_vm].procid == chosen) {
            d->vms[old_vm].procid = 0;
        }
    }
    d->hw_pid_vm[chosen]        = (int)vm_idx;
    d->hw_pid_fence[chosen]     = 0;
    d->hw_pid_fence_gce[chosen] = 0;
    d->hw_pid_lru[chosen]   = ++d->hw_pid_tick;
    vm->procid              = chosen;
    /* Rebinding a hw procid to a different L0 root MUST flush L0/L1/L2 TLB */
    vm->dirty_l0            = 1;
    vm->dirty_l1            = 1;
    vm->dirty_l2            = 1;
    return chosen;
}

static ls_vm *vm_get_or_alloc(ls_render_dev *d, uint64_t owner_id, uint8_t *idx_out) {
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        if (d->vms[i].used && d->vms[i].owner_id == owner_id) {
            if (idx_out) *idx_out = i;
            return &d->vms[i];
        }
    }
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        if (!d->vms[i].used) {
            vram_span *va_sp = (vram_span *)g_core_ops.zalloc(sizeof(vram_span) * LS_MAX_VM_VA_SPANS);
            if (!va_sp) return NULL;
            uint64_t l0_off = 0;
            if (pt_page_alloc(d, &l0_off) != 0) {
                g_core_ops.zfree(va_sp);
                return NULL;
            }
            memset(d->env.vram_cpu_base + l0_off, 0, LS_PAGE_SIZE);
            ls_vm *vm = &d->vms[i];
            memset(vm, 0, sizeof *vm);
            vm->used           = 1;
            vm->procid         = 0; /* bound lazily or immediately if a hw procid is free */
            vm->owner_id       = owner_id;
            if (owner_id == d->cur_owner_id && d->cur_bsd_pid > 0) {
                vm->bsd_pid = d->cur_bsd_pid;
                copy_proc_name(vm->proc_name, d->cur_proc_name);
                if (is_windowserver_name(vm->proc_name) && vm->banned < 2u) d->ws_owner_id = owner_id;
            }
            vm->pt_l0_vram_off = l0_off;
            vm->va_spans       = va_sp;
            vm->va_spans[0]    = (vram_span){ LS_VA4K_BASE, LS_VA4K_SIZE, 1 };
            vm->va_nspans      = 1;
            vm->va_used        = 0;
            vm->va64_spans     = NULL;
            vm->va64_nspans    = 0;
            vm->va64_used      = 0;
            vm->next_gpuva     = LS_VA_BUMP_BASE;
            vm->va_unmap_gen   = 1ULL;
            /* First submit on this procid loads L0 base & flushes any stale TLB from prior tenant */
            vm->dirty_l0       = 1;
            vm->dirty_l1       = 1;
            vm->dirty_l2       = 1;
            vm->dirty_bypass   = 1;
            for (int pid = 1; pid <= LS_HW_PROCID_MAX; pid++) {
                if (d->hw_pid_vm[pid] < 0) {
                    d->hw_pid_vm[pid]  = (int)i;
                    d->hw_pid_lru[pid] = ++d->hw_pid_tick;
                    vm->procid         = pid;
                    break;
                }
            }
            if (idx_out) *idx_out = i;
            return vm;
        }
    }
    return NULL;
}

/* ---- 3-level CPU Page Table management (8/10/10/12 = 40-bit VA, per-VM) ---- */
static uint32_t *vram_u32_ptr(const ls_render_dev *d, uint64_t vram_off) {
    return (uint32_t *)(d->env.vram_cpu_base + vram_off);
}

static ls_pt_l1 *get_or_alloc_l1(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx, uint16_t l0_idx) {
    for (uint32_t i = 0; i < LS_MAX_PT_L1; i++) {
        if (d->pt_l1[i].used && d->pt_l1[i].vm_idx == vm_idx && d->pt_l1[i].l0_idx == l0_idx)
            return &d->pt_l1[i];
    }
    for (uint32_t i = 0; i < LS_MAX_PT_L1; i++) {
        if (!d->pt_l1[i].used) {
            uint64_t off = 0;
            if (pt_page_alloc(d, &off) != 0) return NULL;
            memset(d->env.vram_cpu_base + off, 0, LS_PAGE_SIZE);
            d->pt_l1[i].used     = 1;
            d->pt_l1[i].vm_idx   = vm_idx;
            d->pt_l1[i].l0_idx   = l0_idx;
            d->pt_l1[i].vram_off = off;

            /* Write L0 PDE pointing to this L1 table (lisuan_vm_cpu.c:52) */
            uint32_t pte = 0;
            ls_gf_hw_init_tlb_level0_pte(&pte, 1, 0, 0, 0, (uint32_t)(off >> LS_PAGE_SHIFT));
            vram_u32_ptr(d, vm->pt_l0_vram_off)[l0_idx] = pte;
            vm->dirty_l0 = 1;
            return &d->pt_l1[i];
        }
    }
    return NULL;
}

static ls_pt_l1 *find_l1(ls_render_dev *d, uint8_t vm_idx, uint16_t l0_idx) {
    for (uint32_t i = 0; i < LS_MAX_PT_L1; i++) {
        if (d->pt_l1[i].used && d->pt_l1[i].vm_idx == vm_idx && d->pt_l1[i].l0_idx == l0_idx)
            return &d->pt_l1[i];
    }
    return NULL;
}

static inline uint32_t pt_l2_hash(uint8_t vm_idx, uint16_t l0_idx, uint16_t l1_idx) {
    uint32_t k = ((uint32_t)vm_idx << 18) | (((uint32_t)l0_idx & 0xffu) << 10) | ((uint32_t)l1_idx & 0x3ffu);
    k ^= k >> 16;
    k *= 0x7feb352du;
    k ^= k >> 15;
    return k & (LS_PT_L2_HASH_BUCKETS - 1u);
}

static ls_pt_l2 *find_l2(ls_render_dev *d, uint8_t vm_idx, uint16_t l0_idx, uint16_t l1_idx) {
    if (!d || !d->pt_l2 || !d->pt_l2_buckets) return NULL;
    uint32_t bkt = pt_l2_hash(vm_idx, l0_idx, l1_idx);
    int32_t cur = d->pt_l2_buckets[bkt];
    while (cur >= 0) {
        ls_pt_l2 *e = &d->pt_l2[cur];
        if (e->used && e->vm_idx == vm_idx && e->l0_idx == l0_idx && e->l1_idx == l1_idx)
            return e;
        cur = e->hash_next;
    }
    return NULL;
}

static void pt_l2_unlink_and_free(ls_render_dev *d, int32_t idx) {
    if (!d || !d->pt_l2 || !d->pt_l2_buckets || idx < 0 || idx >= LS_MAX_PT_L2) return;
    ls_pt_l2 *e = &d->pt_l2[idx];
    if (!e->used) return;
    uint32_t bkt = pt_l2_hash(e->vm_idx, e->l0_idx, e->l1_idx);
    int32_t *pp = &d->pt_l2_buckets[bkt];
    while (*pp >= 0) {
        if (*pp == idx) {
            *pp = e->hash_next;
            break;
        }
        pp = &d->pt_l2[*pp].hash_next;
    }
    pt_page_free(d, e->vram_off);
    e->used      = 0;
    e->is_64k    = 0;
    e->live_ptes = 0;
    e->vram_off  = 0;
    e->hash_next = d->pt_l2_free_head;
    d->pt_l2_free_head = idx;
}

static void maybe_reclaim_l2(ls_render_dev *d, ls_vm *vm, ls_pt_l2 *pt2) {
    if (!pt2 || !pt2->used || pt2->live_ptes > 0) return;
    if (vm->owner_id == LS_BLIT_OWNER_ID) return; /* kernel blit VM keeps static L2 pages */
    ls_pt_l1 *l1 = find_l1(d, pt2->vm_idx, pt2->l0_idx);
    if (l1) {
        vram_u32_ptr(d, l1->vram_off)[pt2->l1_idx] = 0;
        vm->dirty_l1 = 1;
    }
    pt_l2_unlink_and_free(d, (int32_t)(pt2 - d->pt_l2));
}

static ls_pt_l2 *get_or_alloc_l2(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx,
                                 uint16_t l0_idx, uint16_t l1_idx, int is_64k) {
    uint8_t want_64k = is_64k ? 1u : 0u;
    ls_pt_l2 *existing = find_l2(d, vm_idx, l0_idx, l1_idx);
    if (existing) {
        if (existing->is_64k != want_64k) return NULL; /* segregated arenas prevent 4K/64K clash */
        return existing;
    }
    if (d->pt_l2_free_head < 0) return NULL;
    ls_pt_l1 *l1 = get_or_alloc_l1(d, vm, vm_idx, l0_idx);
    if (!l1) return NULL;
    uint64_t off = 0;
    if (pt_page_alloc(d, &off) != 0) return NULL;
    memset(d->env.vram_cpu_base + off, 0, LS_PAGE_SIZE);

    int32_t idx = d->pt_l2_free_head;
    ls_pt_l2 *e = &d->pt_l2[idx];
    d->pt_l2_free_head = e->hash_next;

    e->used      = 1;
    e->vm_idx    = vm_idx;
    e->is_64k    = want_64k;
    e->l0_idx    = l0_idx;
    e->l1_idx    = l1_idx;
    e->live_ptes = 0;
    e->vram_off  = off;
    uint32_t bkt = pt_l2_hash(vm_idx, l0_idx, l1_idx);
    e->hash_next = d->pt_l2_buckets[bkt];
    d->pt_l2_buckets[bkt] = idx;

    /* Write L1 PDE pointing to this L2 table (lisuan_vm_cpu.c:61; page_size=1 sets bit5=0x20 for MEM_TYPE_64KB) */
    uint32_t pte = 0;
    ls_gf_hw_init_tlb_level1_pte(&pte, 1, 0, 0, 0, 0, want_64k, (uint32_t)(off >> LS_PAGE_SHIFT));
    vram_u32_ptr(d, l1->vram_off)[l1_idx] = pte;
    vm->dirty_l1 = 1;
    return e;
}

static inline void notify_va_inv(ls_render_dev *d, uint64_t owner_id,
                                 uint64_t va_start, uint64_t va_size, int is_unmap) {
    if (d && d->va_inv_cb) {
        d->va_inv_cb(d->va_inv_ctx, owner_id, va_start, va_size, is_unmap);
    }
}

static int pt_map_bo_range(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx,
                           uint64_t gpu_va, const ls_bo *b, uint64_t size, int is_64k, int unmap) {
    uint16_t ext_cnt = 0u;
    uint64_t base_vram_off = 0ULL;
    const ls_vram_extent *exts = (!b->is_sysmem) ? bo_get_extents(d, b, &ext_cnt, &base_vram_off) : NULL;
    if (!unmap && exts) {
        uint64_t ext_sum = 0ULL;
        for (uint16_t k = 0u; k < ext_cnt; k++) {
            if (exts[k].size == 0ULL ||
                ((exts[k].off | exts[k].size) & (LS_HUGE_PAGE_SIZE - 1ULL)) != 0ULL) {
                return -EINVAL;
            }
            ext_sum += exts[k].size;
        }
        if (ext_sum < size) return -EINVAL;
    }

    if (is_64k) {
        if (b->is_sysmem || size < LS_HUGE_PAGE_SIZE ||
            (gpu_va & (LS_HUGE_PAGE_SIZE - 1ULL)) != 0ULL ||
            (base_vram_off & (LS_HUGE_PAGE_SIZE - 1ULL)) != 0ULL ||
            (size & (LS_HUGE_PAGE_SIZE - 1ULL)) != 0ULL) {
            return -EINVAL;
        }
        uint64_t npages  = size >> LS_HUGE_PAGE_SHIFT;
        uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
        uint16_t ext_i   = 0u;
        uint64_t ext_pos = 0ULL;
        ls_pt_l2 *pt2    = NULL;
        for (uint64_t p = 0; p < npages; p++) {
            uint64_t va = gpu_va + (p << LS_HUGE_PAGE_SHIFT);
            uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
            uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
            uint16_t l2 = (uint16_t)((va >> LS_HUGE_PAGE_SHIFT) & 0x3fu); /* lisuan_vm.c:578: 6-bit L2 index (64 PTEs) */
            if (l0 != prev_l0 || l1 != prev_l1) {
                if (unmap && pt2) maybe_reclaim_l2(d, vm, pt2);
                pt2 = unmap ? find_l2(d, vm_idx, l0, l1) : get_or_alloc_l2(d, vm, vm_idx, l0, l1, 1);
                prev_l0 = l0;
                prev_l1 = l1;
                if (!pt2) {
                    if (unmap) continue;
                    if (p > 0ULL) {
                        pt_map_bo_range(d, vm, vm_idx, gpu_va, b, p << LS_HUGE_PAGE_SHIFT, 1, 1);
                    }
                    return -ENOMEM;
                }
                if (unmap && !pt2->is_64k) {
                    pt2 = NULL;
                    continue;
                }
            }
            if (!pt2) continue;

            uint32_t *slot = &vram_u32_ptr(d, pt2->vram_off)[l2];
            uint32_t old_pte = *slot;
            uint32_t pte = 0;
            if (!unmap) {
                /* Exact 64 KiB VRAM L2 encoding from lisuan_vm_cpu.c:108,202-210 & lisuan_vm_gpu.c:233,317-325 */
                uint64_t phys_byte = exts ? (exts[ext_i].off + ext_pos)
                                          : (base_vram_off + (p << LS_HUGE_PAGE_SHIFT));
                uint64_t pfn64 = phys_byte >> LS_HUGE_PAGE_SHIFT;
                uint32_t pa_enc = (uint32_t)((pfn64 << 2) & 0x7FFFFFCu);
                ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* vram */, 0 /* snoop */, pa_enc);
                if (!(old_pte & 1u)) {
                    d->mapped_pages += 16u;
                    if (pt2->live_ptes < 64u) pt2->live_ptes++;
                }
                if (exts) {
                    ext_pos += LS_HUGE_PAGE_SIZE;
                    if (ext_pos >= exts[ext_i].size && (uint32_t)(ext_i + 1u) < (uint32_t)ext_cnt) {
                        ext_i++;
                        ext_pos = 0ULL;
                    }
                }
            } else {
                if (old_pte & 1u) {
                    d->mapped_pages = (d->mapped_pages >= 16u) ? (d->mapped_pages - 16u) : 0u;
                    if (pt2->live_ptes) pt2->live_ptes--;
                }
            }
            *slot = pte;
            vm->dirty_l2 = 1;
        }
        if (unmap && pt2) maybe_reclaim_l2(d, vm, pt2);
        if (unmap) {
            vm->va_unmap_gen++;
            if (vm->va_unmap_gen == 0ULL) vm->va_unmap_gen = 1ULL;
        }
        notify_va_inv(d, vm->owner_id, gpu_va, size, unmap);
        return 0;
    }

    uint64_t npages  = (size + LS_PAGE_SIZE - 1ULL) / LS_PAGE_SIZE;
    uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
    uint16_t ext_i   = 0u;
    uint64_t ext_pos = 0ULL;
    ls_pt_l2 *pt2    = NULL;
    for (uint64_t p = 0; p < npages; p++) {
        uint64_t va = gpu_va + p * LS_PAGE_SIZE;
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (l0 != prev_l0 || l1 != prev_l1) {
            if (unmap && pt2) maybe_reclaim_l2(d, vm, pt2);
            pt2 = unmap ? find_l2(d, vm_idx, l0, l1) : get_or_alloc_l2(d, vm, vm_idx, l0, l1, 0);
            prev_l0 = l0;
            prev_l1 = l1;
            if (!pt2) {
                if (unmap) continue;
                if (p > 0ULL) {
                    pt_map_bo_range(d, vm, vm_idx, gpu_va, b, p * LS_PAGE_SIZE, 0, 1);
                }
                return -ENOMEM;
            }
            if (unmap && pt2->is_64k) {
                pt2 = NULL;
                continue;
            }
        }
        if (!pt2) continue;

        uint32_t *slot = &vram_u32_ptr(d, pt2->vram_off)[l2];
        uint32_t old_pte = *slot;
        uint32_t pte = 0;
        if (!unmap) {
            if (b->is_sysmem) {
                /* Exact host system-RAM L2 encoding from lisuan_vm_cpu.c:201-211 */
                uint64_t pa = d->env.sysmem_page_pa_fn(b->sys_handle, p);
                if (!pa) {
                    if (p > 0ULL) notify_va_inv(d, vm->owner_id, gpu_va, p * LS_PAGE_SIZE, 0);
                    return -EFAULT;
                }
                uint64_t pfn = pa >> LS_PAGE_SHIFT;
                ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 1 /* sysmem */, 1 /* snoop */,
                                             (uint32_t)(pfn & 0xFFFFFFFu));
            } else {
                /* Exact VRAM L2 shift from lisuan_vm_cpu.c:202-210 */
                uint64_t phys_byte = exts ? (exts[ext_i].off + ext_pos)
                                          : (base_vram_off + p * LS_PAGE_SIZE);
                uint64_t pfn = phys_byte >> LS_PAGE_SHIFT;
                uint32_t pa_enc = (uint32_t)((pfn << 2) & 0x7FFFFFCu);
                ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* vram */, 0 /* snoop */, pa_enc);
                if (exts) {
                    ext_pos += LS_PAGE_SIZE;
                    if (ext_pos >= exts[ext_i].size && (uint32_t)(ext_i + 1u) < (uint32_t)ext_cnt) {
                        ext_i++;
                        ext_pos = 0ULL;
                    }
                }
            }
            if (!(old_pte & 1u)) {
                d->mapped_pages++;
                if (pt2->live_ptes < 1024u) pt2->live_ptes++;
            }
        } else {
            if (old_pte & 1u) {
                if (d->mapped_pages) d->mapped_pages--;
                if (pt2->live_ptes)  pt2->live_ptes--;
            }
        }
        *slot = pte;
        vm->dirty_l2 = 1;
    }
    if (unmap && pt2) maybe_reclaim_l2(d, vm, pt2);
    if (unmap) {
        vm->va_unmap_gen++;
        if (vm->va_unmap_gen == 0ULL) vm->va_unmap_gen = 1ULL;
    }
    notify_va_inv(d, vm->owner_id, gpu_va, npages * LS_PAGE_SIZE, unmap);
    return 0;
}

int ls_render_walk_pt_owner(const ls_render_dev *d, uint64_t owner_id, uint64_t gpu_va,
                            uint64_t *vram_pa_out, uint32_t *pte_out) {
    if (!d || !d->env.vram_cpu_base) return -EINVAL;
    const ls_vm *vm = vm_find_const(d, owner_id, NULL);
    if (!vm) return -ENOENT;
    uint16_t l0 = (uint16_t)((gpu_va >> 32) & 0xffu);
    uint16_t l1 = (uint16_t)((gpu_va >> 22) & 0x3ffu);

    if (vm->pt_l0_vram_off + LS_PAGE_SIZE > d->env.visual_vram_size) return -EFAULT;
    uint32_t e0 = vram_u32_ptr(d, vm->pt_l0_vram_off)[l0];
    if (!(e0 & 1u)) return -ENOENT;
    uint64_t l1_off = (uint64_t)(e0 >> 6) << LS_PAGE_SHIFT;
    if (l1_off + LS_PAGE_SIZE > d->env.visual_vram_size) return -EFAULT;

    uint32_t e1 = vram_u32_ptr(d, l1_off)[l1];
    if (!(e1 & 1u)) return -ENOENT;
    uint64_t l2_off = (uint64_t)(e1 >> 6) << LS_PAGE_SHIFT;
    if (l2_off + LS_PAGE_SIZE > d->env.visual_vram_size) return -EFAULT;

    int is_64k = (e1 & 0x20u) != 0u; /* L1 PDE bit5 = Page_size (MEM_TYPE_64KB, lisuan_vm_cpu.c:61) */
    uint16_t l2 = is_64k ? (uint16_t)((gpu_va >> LS_HUGE_PAGE_SHIFT) & 0x3fu)
                         : (uint16_t)((gpu_va >> LS_PAGE_SHIFT) & 0x3ffu);

    uint32_t e2 = vram_u32_ptr(d, l2_off)[l2];
    if (!(e2 & 1u)) return -ENOENT;
    /* Reverse L2 encoding: bit2=sysmem (0=VRAM pfn<<2, 1=sysmem raw pfn) */
    uint64_t pfn = (e2 & 4u) ? (uint64_t)(e2 >> 4) : (uint64_t)((e2 >> 4) >> 2);
    if (vram_pa_out) {
        *vram_pa_out = is_64k
            ? ((pfn << LS_HUGE_PAGE_SHIFT) | (gpu_va & (LS_HUGE_PAGE_SIZE - 1ULL)))
            : ((pfn << LS_PAGE_SHIFT)      | (gpu_va & (LS_PAGE_SIZE - 1ULL)));
    }
    if (pte_out) *pte_out = e2;
    return 0;
}

int ls_render_walk_pt(const ls_render_dev *d, uint64_t gpu_va, uint64_t *vram_pa_out, uint32_t *pte_out) {
    if (!d) return -EINVAL;
    return ls_render_walk_pt_owner(d, d->cur_owner_id, gpu_va, vram_pa_out, pte_out);
}

/* 1.3.63 SURF_PUBLISH physical-contiguity verifier (protects Stage 5B Ring1 bypass linear scanout):
 *   1. If an owning ls_bo exists in vm->bos[], rejects SysMem, evicted, cross-BO ranges, and ANY
 *      multi-extent Scatter-Gather BO (vram_nextents != 0) immediately (eliminating 3-point false positives);
 *   2. Walks L0->L1->L2 PTEs at start, midpoint, and end to verify non-sysmem VRAM contiguity. */
int ls_render_va_is_contiguous_vram(const ls_render_dev *d, uint64_t owner_id,
                                    uint64_t gpu_va, uint64_t bytes, uint64_t *pa0_out) {
    if (pa0_out) *pa0_out = 0ULL;
    if (!d || !d->env.vram_cpu_base || bytes == 0ULL || (gpu_va & (LS_PAGE_SIZE - 1ULL)) != 0ULL)
        return -EINVAL;
    uint64_t aligned_bytes = (bytes + 4095ULL) & ~4095ULL;
    if (aligned_bytes < bytes || gpu_va + aligned_bytes < gpu_va) return -EINVAL;

    const ls_vm *vm = vm_find_const(d, owner_id, NULL);
    if (!vm) return -ENOENT;

    const ls_bo *owner_bo = NULL;
    uint64_t owner_base_off = 0ULL;
    if (vm->bos) {
        for (uint32_t i = 0u; i < vm->bo_cap; i++) {
            const ls_bo *b = &vm->bos[i];
            if (!b->used || b->gpu_va == 0ULL || b->mapped_size == 0ULL) continue;
            if (gpu_va >= b->gpu_va && (gpu_va - b->gpu_va) < b->mapped_size) {
                owner_bo = b;
                break;
            }
        }
    }
    if (owner_bo) {
        if (owner_bo->is_sysmem || owner_bo->is_evicted) return -EINVAL;
        uint16_t ext_cnt = 0u;
        if (bo_get_extents(d, owner_bo, &ext_cnt, &owner_base_off) != NULL || ext_cnt != 0u) {
            return -EINVAL;
        }
        uint64_t sub_off = gpu_va - owner_bo->gpu_va;
        uint64_t bo_cov  = align_up(owner_bo->size, LS_PAGE_SIZE);
        if (sub_off > bo_cov || aligned_bytes > bo_cov - sub_off) return -EINVAL;
    }

    uint64_t pa0 = 0ULL, pa_mid = 0ULL, pa_end = 0ULL;
    uint32_t pte0 = 0u, pte_mid = 0u, pte_end = 0u;
    uint64_t mid_off = (aligned_bytes / 2ULL) & ~4095ULL;
    uint64_t end_off = aligned_bytes - 4096ULL;
    if (ls_render_walk_pt_owner(d, owner_id, gpu_va, &pa0, &pte0) != 0 ||
        ls_render_walk_pt_owner(d, owner_id, gpu_va + mid_off, &pa_mid, &pte_mid) != 0 ||
        ls_render_walk_pt_owner(d, owner_id, gpu_va + end_off, &pa_end, &pte_end) != 0 ||
        (pte0 & 0x4u) != 0u || (pte_mid & 0x4u) != 0u || (pte_end & 0x4u) != 0u ||
        pa_mid != pa0 + mid_off || pa_end != pa0 + end_off) {
        return -EINVAL;
    }
    if (owner_bo && pa0 != owner_base_off + (gpu_va - owner_bo->gpu_va)) {
        return -EINVAL;
    }
    if (pa0_out) *pa0_out = pa0;
    return 0;
}

int ls_render_owner_procid(const ls_render_dev *d, uint64_t owner_id) {
    if (!d) return -EINVAL;
    const ls_vm *vm = vm_find_const(d, owner_id, NULL);
    return vm ? vm->procid : -ENOENT;
}

uint64_t ls_render_owner_va_gen(const ls_render_dev *d, uint64_t owner_id) {
    if (!d) return 0ULL;
    const ls_vm *vm = vm_find_const(d, owner_id, NULL);
    return vm ? vm->va_unmap_gen : 0ULL;
}

void ls_render_set_va_inv_cb(ls_render_dev *d, ls_va_inv_cb fn, void *ctx) {
    if (!d) return;
    d->va_inv_cb  = fn;
    d->va_inv_ctx = ctx;
}

/* ---- Ring0 free-space check & tail push (gf_ringbuffer.c:263-310) ---- */
static int ring0_check_space(ls_render_dev *d, uint32_t bytes) {
    if (bytes > LS_RING_SIZE - 64u) return -EINVAL;
    if (!d->hw_inited || !d->ring0_mmio_head) return 0;
    uint32_t head = g_core_ops.mmio_r32(d->ring0_mmio_head);
    if (head >= LS_RING_SIZE) head %= LS_RING_SIZE;
    if (d->ring0_tail + bytes >= LS_RING_SIZE) {
        /* Wrap-to-zero requires head <= tail AND strictly bytes < head (gf_ringbuffer.c:272-278)
         * so we never overwrite unread tail bytes nor land on tail == head (empty). */
        if (head > d->ring0_tail || bytes >= head) {
            d->ring_wait_hits++;
            d->pending_wait_fence  = 0ULL;
            d->pending_wait_is_gce = 0u;
            return -EAGAIN;
        }
    } else {
        /* Linear advance must never reach or lap head when head > tail (gf_ringbuffer.c:301-306). */
        if (head > d->ring0_tail && d->ring0_tail + bytes >= head) {
            d->ring_wait_hits++;
            d->pending_wait_fence  = 0ULL;
            d->pending_wait_is_gce = 0u;
            return -EAGAIN;
        }
    }
    return 0;
}

static void ring0_push_bytes(ls_render_dev *d, const uint8_t *pkt, uint32_t bytes) {
    if (bytes > LS_RING_SIZE - 64u) return;
    /* Wrap-to-zero when packet reaches or exceeds ring end (matches gf_ringbuffer.c:272 >=) */
    if (d->ring0_tail + bytes >= LS_RING_SIZE) {
        uint32_t rem = LS_RING_SIZE - d->ring0_tail;
        if (rem >= 4u) {
            uint32_t *p = (uint32_t *)(d->env.vram_cpu_base + d->ring0_vram_off + d->ring0_tail);
            for (uint32_t i = 0; i < rem / 4u; i++) p[i] = 0x00000001u; /* NOP */
        }
        d->ring0_tail = 0;
    }
    memcpy(d->env.vram_cpu_base + d->ring0_vram_off + d->ring0_tail, pkt, bytes);
    d->ring0_tail += bytes;
    if (d->ring0_tail >= LS_RING_SIZE) d->ring0_tail = 0;
    /* Full multi-channel MHB write-flush barrier (barrier_rw_local in lisuan_ring.h:76-89, gf_job.c:343) */
    uint32_t mhb = d->env.mhb_num ? d->env.mhb_num : 1u;
    if (mhb > 16u) mhb = 16u; /* 16 * 0x100 = 4096 B fits inside dummy_vram_off 4KB page */
    uint64_t wait_val = d->last_fence ? d->last_fence : 0xFFULL;
    for (uint32_t ch = 0; ch < mhb; ch++) {
        volatile uint64_t *p = (volatile uint64_t *)(d->env.vram_cpu_base + d->dummy_vram_off + (uint64_t)ch * 0x100ULL);
        __sync_synchronize();
        *p = wait_val;
        for (uint32_t sp = 0; sp < 1000000u && *p != wait_val; sp++) {}
        __sync_synchronize();
    }
    /* Clear any latched fence IRQ before ringing doorbell ONLY when MSI ISR is inactive;
     * when MSI IRQ is active, the ISR clears 0x22c044 (gf_irq.c:411) so submits cannot swallow
     * an in-flight completion IRQ from an earlier job. */
    if (d->env.mmio_base && !d->irq_active) ls_gf_clear_fence_irq(d->env.mmio_base);
    /* Push hardware tail register in BYTES (gf_job.c:340-345) */
    if (d->ring0_mmio_tail) g_core_ops.mmio_w32(d->ring0_mmio_tail, d->ring0_tail);
}

/* ---- GCE Ring1 (RB_INDEX_GCE) free-space check & tail push (gf_ringbuffer.c:263-310, gf_job.c:413-430) ---- */
static int ring1_check_space(ls_render_dev *d, uint32_t bytes) {
    if (bytes > LS_RING_SIZE - 64u) return -EINVAL;
    if (!d->gce_inited || !d->ring1_mmio_head) return 0;
    uint32_t head = g_core_ops.mmio_r32(d->ring1_mmio_head);
    if (head >= LS_RING_SIZE) head %= LS_RING_SIZE;
    if (d->ring1_tail + bytes >= LS_RING_SIZE) {
        if (head > d->ring1_tail || bytes >= head) return -EAGAIN;
    } else {
        if (head > d->ring1_tail && d->ring1_tail + bytes >= head) return -EAGAIN;
    }
    return 0;
}

static void ring1_push_bytes(ls_render_dev *d, const uint8_t *pkt, uint32_t bytes) {
    if (bytes > LS_RING_SIZE - 64u) return;
    if (d->ring1_tail + bytes >= LS_RING_SIZE) {
        uint32_t rem = LS_RING_SIZE - d->ring1_tail;
        if (rem >= 4u) {
            uint32_t *p = (uint32_t *)(d->env.vram_cpu_base + d->ring1_vram_off + d->ring1_tail);
            for (uint32_t i = 0; i < rem / 4u; i++) p[i] = 0x00000001u; /* NOP */
        }
        d->ring1_tail = 0;
    }
    memcpy(d->env.vram_cpu_base + d->ring1_vram_off + d->ring1_tail, pkt, bytes);
    d->ring1_tail += bytes;
    if (d->ring1_tail >= LS_RING_SIZE) d->ring1_tail = 0;
    /* MHB write-flush barrier with engine_offset = RB_INDEX_GCE = 1 -> +8 B/channel (lisuan_ring.h:79, gf_job.c:428) */
    uint32_t mhb = d->env.mhb_num ? d->env.mhb_num : 1u;
    if (mhb > 16u) mhb = 16u;
    uint64_t wait_val = d->gce_last_fence ? d->gce_last_fence : 0xFFULL;
    for (uint32_t ch = 0; ch < mhb; ch++) {
        volatile uint64_t *p = (volatile uint64_t *)(d->env.vram_cpu_base + d->dummy_vram_off + 8ULL + (uint64_t)ch * 0x100ULL);
        __sync_synchronize();
        *p = wait_val;
        for (uint32_t sp = 0; sp < 1000000u && *p != wait_val; sp++) {}
        __sync_synchronize();
    }
    if (d->env.mmio_base && !d->irq_active) ls_gf_clear_fence_irq(d->env.mmio_base);
    if (d->ring1_mmio_tail) g_core_ops.mmio_w32(d->ring1_mmio_tail, d->ring1_tail);
}

/* Submit a 1:1 bypass VRAM->VRAM blit onto Ring1 (RB_INDEX_GCE, procid=0; gf_trans.c:93-160, gf_job.c:353-434).
 * Zero blit_vm PT updates, zero TLB invalidations, zero Ring0/procid contention! */
static int ring1_submit_gce_bypass_blit(ls_render_dev *d, uint64_t src_vram_off,
                                        uint64_t dst_vram_off, uint64_t bytes,
                                        uint64_t *target_fence_out, uint64_t *fence_vram_off_out) {
    if (!d || !d->gce_inited || !d->gce_blt_tmpl || !d->gce_blit_enabled) return -ENOTSUP;
    if (bytes == 0ULL || bytes > (256ULL << 20)) return -EINVAL;
    uint64_t src_va = d->bypass_start + src_vram_off;
    uint64_t dst_va = d->bypass_start + dst_vram_off;
    if (((src_va | dst_va) & 0xffULL) != 0ULL) return -EINVAL; /* cmds.dis:0x129a requires 256B align */

    uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(1u, false, LS_GF_CMD_TYPE_GCE);
    uint32_t rb_bytes  = rb_dwords * 4u;
    if (rb_bytes > 512u) return -EINVAL;
    int sp_rc = ring1_check_space(d, rb_bytes);
    if (sp_rc != 0) return sp_rc;

    uint32_t slot = d->gce_cmd_slot & (LS_GCE_CMD_SLOTS - 1u);
    if (d->gce_cmd_slot_fence[slot] > 0ULL && ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) {
        return -EAGAIN;
    }

    uint32_t cmd_off = slot * LS_GCE_CMD_SLOT_SIZE;
    uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->gce_cmd_vram_off + cmd_off);
    uint32_t *cp0 = cp;
    /* Linux default enable_gl2=0 (lisuan_drv.c:124, gf_trans.c:52,103); Ring0 producer already flushed GL2. */
    ls_gf_hw_get_raw_blit_cmds(&cp, 1u, src_va, dst_va, (uint32_t)bytes, d->gce_blt_tmpl, false);
    ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, false);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);
    if (cmd_bytes == 0u || cmd_bytes > LS_GCE_CMD_SLOT_SIZE) return -EINVAL;

    uint8_t buf[512];
    memset(buf, 0, rb_bytes);
    uint8_t *p = buf;
    ls_gf_hw_get_job_run_begin_cmds(&p, 0 /* KMD procid=0 */, d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    ls_gf_hw_get_job_run_dma_cmds(&p, -1, 0u, cmd_bytes, d->gce_cmd_bypass_va + cmd_off, false, d->cmd_tmpl);
    d->gce_last_fence++;
    ls_gf_hw_get_job_run_fence_cmds(&p, false, d->gce_fence_bypass_va, d->gce_last_fence,
                                    d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    ls_gf_hw_get_job_run_end_cmds(&p, 0, buf, rb_dwords, d->cmd_tmpl);

    ring1_push_bytes(d, buf, rb_bytes);
    d->gce_cmd_slot_fence[slot] = d->gce_last_fence;
    d->gce_cmd_slot = (slot + 1u) & (LS_GCE_CMD_SLOTS - 1u);
    d->gce_submits++;
    if (target_fence_out)   *target_fence_out   = d->gce_last_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->gce_fence_vram_off;
    return 0;
}

/* Submit hardware CF/CL metadata auto_clear onto Ring1 (RB_INDEX_GCE, procid=0;
 * matches Linux lisuan_gem.c:255-265, gf_trans.c:55-72,152-159, lisuan_drv.c:112 paging_rb=1).
 * Splits > 16*0x1ffff B (~2 MiB CF = 1 GiB BO) into sequential <= 464 B IDB slots cleanly. */
static int ring1_submit_cf_auto_clear(ls_render_dev *d, uint32_t cell_start, uint32_t cell_count,
                                      uint64_t *target_fence_out, uint64_t *fence_vram_off_out) {
    if (!d || cell_count == 0u || d->cf_cell_size == 0u) return -EINVAL;
    if (!d->hw_inited) {
        /* Pre-hw_init offline unit tests: count clear without touching hardware rings */
        d->cf_clears++;
        if (target_fence_out)   *target_fence_out   = 0ULL;
        if (fence_vram_off_out) *fence_vram_off_out = 0ULL;
        return 0;
    }
    if (!d->gce_inited || !d->cmd_tmpl || !d->env.vram_cpu_base) return -ENOTSUP;

    uint32_t mhb = d->env.mhb_num ? d->env.mhb_num : 6u;
    uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(1u, false, LS_GF_CMD_TYPE_GCE);
    uint32_t rb_bytes  = rb_dwords * 4u;
    if (rb_bytes > 512u) return -EINVAL;

    uint64_t cur_addr = (uint64_t)cell_start * (uint64_t)d->cf_cell_size;
    uint64_t rem_bytes = (uint64_t)cell_count * (uint64_t)d->cf_cell_size;
    /* 6-MHB DPA expands by 132/128 (+3.125%): cap logical batch at 0x1dff00 B (256 B aligned) so
     * fill_len = e_dpa - s_dpa <= 0x1eeef8 B <= 16*0x1ffff B (96 + 16*16 + 112 = 464 B <= 512 B IDB slot). */
    const uint64_t kMaxBatchBytes = 0x1dff00ULL;

    while (rem_bytes > 0ULL) {
        uint64_t batch = (rem_bytes > kMaxBatchBytes) ? kMaxBatchBytes : rem_bytes;
        uint32_t slot = d->gce_cmd_slot & (LS_GCE_CMD_SLOTS - 1u);
        if (d->gce_cmd_slot_fence[slot] > 0ULL && ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) {
            wait_ring1_fence(d, d->gce_cmd_slot_fence[slot]);
            if (ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) return -EAGAIN;
        }
        int sp_rc = ring1_check_space(d, rb_bytes);
        if (sp_rc != 0) {
            if (d->gce_last_fence > 0ULL) wait_ring1_fence(d, d->gce_last_fence);
            sp_rc = ring1_check_space(d, rb_bytes);
            if (sp_rc != 0) return sp_rc;
        }

        uint64_t s_dpa    = gf_calc_cl_dpa(cur_addr, mhb);
        uint64_t e_dpa    = gf_calc_cl_dpa(cur_addr + batch, mhb);
        /* Match libvulkan_gf.so:0x33b218 (resource_c::auto_clear_cmd): fill full DPA span (e_dpa - s_dpa) */
        uint64_t fill_len = (e_dpa > s_dpa) ? (e_dpa - s_dpa) : batch;

        uint32_t cmd_off = slot * LS_GCE_CMD_SLOT_SIZE;
        uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->gce_cmd_vram_off + cmd_off);
        uint32_t *cp0 = cp;
        ls_gf_hw_get_do_auto_clear_cmds(&cp, d->dummy_bypass_va, s_dpa, e_dpa, (int)fill_len);
        ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, false);
        uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);
        if (cmd_bytes == 0u || cmd_bytes > LS_GCE_CMD_SLOT_SIZE) return -EINVAL;

        uint8_t buf[512];
        memset(buf, 0, rb_bytes);
        uint8_t *p = buf;
        ls_gf_hw_get_job_run_begin_cmds(&p, 0 /* KMD procid=0 */, d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
        ls_gf_hw_get_job_run_dma_cmds(&p, -1, 0u, cmd_bytes, d->gce_cmd_bypass_va + cmd_off, false, d->cmd_tmpl);
        d->gce_last_fence++;
        ls_gf_hw_get_job_run_fence_cmds(&p, false, d->gce_fence_bypass_va, d->gce_last_fence,
                                        d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
        ls_gf_hw_get_job_run_end_cmds(&p, 0, buf, rb_dwords, d->cmd_tmpl);

        ring1_push_bytes(d, buf, rb_bytes);
        d->gce_cmd_slot_fence[slot] = d->gce_last_fence;
        d->gce_cmd_slot = (slot + 1u) & (LS_GCE_CMD_SLOTS - 1u);
        d->gce_submits++;

        cur_addr  += batch;
        rem_bytes -= batch;
    }

    d->cf_clears++;
    if (target_fence_out)   *target_fence_out   = d->gce_last_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->gce_fence_vram_off;
    return 0;
}

static ls_vm *find_vm_by_owner(ls_render_dev *d, uint64_t owner_id);

static uint64_t job_unobs_cap_ns(uint8_t kind) {
    if (kind == LS_GPU_JOB_SYNC) return LS_GPU_UNOBS_SYNC_CAP_NS;
    if (kind == LS_GPU_JOB_BLIT) return LS_GPU_UNOBS_BLIT_CAP_NS;
    return LS_GPU_UNOBS_GFX_CAP_NS;
}

static ls_vm *resolve_acct_vm(ls_render_dev *d, uint64_t owner_id) {
    if (!d) return NULL;
    ls_vm *vm = (owner_id != 0ULL && owner_id != LS_BLIT_OWNER_ID)
              ? find_vm_by_owner(d, owner_id) : NULL;
    if (!vm && owner_id == LS_BLIT_OWNER_ID && d->ws_owner_id != 0ULL) {
        vm = find_vm_by_owner(d, d->ws_owner_id);
    }
    return (vm && vm->bsd_pid > 0) ? vm : NULL;
}

static void credit_owner_gpu_time(ls_render_dev *d, uint64_t owner_id, uint64_t dt_ns, uint64_t ts_abs) {
    if (!d || dt_ns == 0ULL) return;
    ls_vm *vm = resolve_acct_vm(d, owner_id);
    if (vm) {
        vm->gpu_time_ns += dt_ns;
        if (ts_abs > vm->last_submit_abs) vm->last_submit_abs = ts_abs;
    }
    d->total_gpu_ns += dt_ns;
}

static void ls_gpu_time_retire(ls_render_dev *d) {
    if (!d || d->job_q_count == 0u) return;
    uint64_t now = core_now_abs(d);
    if (now == 0ULL) return;

    uint64_t hw_fence = (d->hw_inited && d->env.vram_cpu_base)
                      ? *(volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off)
                      : d->last_fence;

    uint32_t done_cnt = 0u;
    while (done_cnt < d->job_q_count) {
        const ls_gpu_job *j = &d->job_q[(d->job_q_head + done_cnt) % LS_GPU_JOB_Q_CAP];
        if (j->fence <= hw_fence) done_cnt++;
        else break;
    }

    /* Phase A: retire completed Ring0 jobs as one contiguous execution window [win_start, win_end] */
    if (done_cnt > 0u) {
        const ls_gpu_job *j0    = &d->job_q[d->job_q_head];
        const ls_gpu_job *jlast = &d->job_q[(d->job_q_head + done_cnt - 1u) % LS_GPU_JOB_Q_CAP];
        uint64_t win_start = (j0->submit_abs > d->gpu_cursor_abs) ? j0->submit_abs : d->gpu_cursor_abs;
        uint64_t win_end   = now;

        /* If Ring0 drained completely idle before this poll, cap unobserved idle tail */
        if (done_cnt == d->job_q_count) {
            if (!jlast->seen_busy) {
                uint64_t cap_ns = 0ULL;
                for (uint32_t k = 0u; k < done_cnt; k++) {
                    const ls_gpu_job *jk = &d->job_q[(d->job_q_head + k) % LS_GPU_JOB_Q_CAP];
                    cap_ns += job_unobs_cap_ns(jk->kind);
                    if (cap_ns >= LS_GPU_UNOBS_BATCH_MAX_NS) {
                        cap_ns = LS_GPU_UNOBS_BATCH_MAX_NS;
                        break;
                    }
                }
                uint64_t base = (jlast->submit_abs > win_start) ? jlast->submit_abs : win_start;
                uint64_t max_end = base + cap_ns;
                if (win_end > max_end) win_end = max_end;
            } else {
                uint64_t max_end = win_start + LS_GPU_BUSY_TAIL_CAP_NS;
                if (win_end > max_end) win_end = max_end;
            }
        }

        if (win_end > win_start) {
            uint64_t win_dt = win_end - win_start;
            if (win_dt > LS_GPU_MAX_STEP_NS) win_dt = LS_GPU_MAX_STEP_NS;

            if (done_cnt == 1u) {
                credit_owner_gpu_time(d, j0->owner_id, win_dt, win_end);
            } else {
                uint64_t total_w = 0ULL;
                for (uint32_t k = 0u; k < done_cnt; k++) {
                    total_w += d->job_q[(d->job_q_head + k) % LS_GPU_JOB_Q_CAP].weight;
                }
                uint64_t distributed = 0ULL;
                for (uint32_t k = 0u; k < done_cnt; k++) {
                    const ls_gpu_job *jk = &d->job_q[(d->job_q_head + k) % LS_GPU_JOB_Q_CAP];
                    uint64_t share = (k + 1u == done_cnt)
                                   ? (win_dt - distributed)
                                   : ((total_w > 0ULL) ? ((win_dt * (uint64_t)jk->weight) / total_w) : 0ULL);
                    distributed += share;
                    credit_owner_gpu_time(d, jk->owner_id, share, win_end);
                }
            }
        }
        if (win_end > d->gpu_cursor_abs) d->gpu_cursor_abs = win_end;
        d->job_q_head   = (d->job_q_head + done_cnt) % LS_GPU_JOB_Q_CAP;
        d->job_q_count -= done_cnt;
    }

    /* Phase B: if Ring0 is still executing the head job, credit live active time up to now */
    if (d->job_q_count > 0u) {
        ls_gpu_job *cur = &d->job_q[d->job_q_head];
        cur->seen_busy = 1u;
        uint64_t active_start = (cur->submit_abs > d->gpu_cursor_abs) ? cur->submit_abs : d->gpu_cursor_abs;
        if (now > active_start) {
            uint64_t dt = now - active_start;
            if (dt > LS_GPU_MAX_STEP_NS) dt = LS_GPU_MAX_STEP_NS;
            credit_owner_gpu_time(d, cur->owner_id, dt, now);
            d->gpu_cursor_abs = now;
        }
    }
}

static void ls_gpu_time_enqueue(ls_render_dev *d, uint64_t fence, uint64_t owner_id,
                                uint32_t weight, uint8_t kind) {
    if (!d) return;
    uint64_t now = core_now_abs(d);
    if (now == 0ULL) return;

    ls_gpu_time_retire(d);

    /* Immediately mark submitting VM active so lastSubmittedTime reflects live activity */
    ls_vm *acct_vm = resolve_acct_vm(d, owner_id);
    if (acct_vm && now > acct_vm->last_submit_abs) {
        acct_vm->last_submit_abs = now;
    }

    /* If queue is saturated (64 in-flight Ring0 jobs), drop oldest slot (already credited via Phase B) */
    if (d->job_q_count >= LS_GPU_JOB_Q_CAP) {
        d->job_q_head = (d->job_q_head + 1u) % LS_GPU_JOB_Q_CAP;
        d->job_q_count--;
    }
    uint32_t tail = (d->job_q_head + d->job_q_count) % LS_GPU_JOB_Q_CAP;
    ls_gpu_job *slot = &d->job_q[tail];
    slot->fence      = fence;
    slot->submit_abs = now;
    slot->owner_id   = owner_id;
    slot->weight     = (weight >= 64u) ? weight : 64u;
    slot->kind       = kind;
    slot->seen_busy  = 0u;
    slot->pad        = 0u;
    d->job_q_count++;
}

/* 1.3.16 GFX Ring0 priority & hw_submission_limit admission (lisuan_ring.c:110, lisuan_sched_main.c:608-648).
 * - High-priority jobs (WindowServer GFX, kernel scanout blits/pageoffs, bare 20B SYNC_SIGNAL) ALWAYS bypass.
 * - Normal GFX jobs yield immediately when WindowServer/blit high_waiters > 0, cap global in-flight GFX to
 *   sched_hw_limit (default 2), and cap any single normal process to 1 in-flight GFX job while another
 *   process or WindowServer is active within LS_SCHED_CONTEND_WIN_NS (250 ms). */
static int ring0_sched_admit(ls_render_dev *d, uint64_t owner_id, uint8_t job_kind) {
    if (!d || !d->hw_inited || !d->sched_prio_enabled) return 0;
    if (job_kind != LS_GPU_JOB_GFX) return 0;
    if (d->ws_owner_id != 0ULL && owner_id == d->ws_owner_id) return 0;

    int32_t hw = d->sched_high_waiters_ptr ? *d->sched_high_waiters_ptr : d->sched_high_waiters_local;
    if (hw > 0) {
        d->sched_ws_yields++;
        d->pending_wait_fence  = 0ULL;
        d->pending_wait_is_gce = 0u;
        return -EAGAIN;
    }

    uint32_t limit = d->sched_hw_limit;
    if (limit == 0u) return 0;

    uint64_t hw_f = ls_hw_fence_now(d);
    uint32_t n_inflight = 0u, n_mine = 0u;
    uint64_t oldest_any = ~0ULL, oldest_mine = ~0ULL;
    for (uint32_t i = 0u; i < LS_GFX_FLIGHT_CAP; i++) {
        uint64_t f = d->gfx_flight[i].fence;
        if (f > hw_f) {
            n_inflight++;
            if (f < oldest_any) oldest_any = f;
            if (d->gfx_flight[i].owner_id == owner_id) {
                n_mine++;
                if (f < oldest_mine) oldest_mine = f;
            }
        }
    }

    uint64_t now = core_now_abs(d);
    int other_active = (n_inflight > n_mine) ? 1 : 0;
    if (!other_active) {
        for (int k = 0; k < 2; k++) {
            uint64_t ro = d->sched_recent_owner[k];
            if (ro != 0ULL && ro != owner_id) {
                if (now == 0ULL || (now >= d->sched_recent_ts[k] && (now - d->sched_recent_ts[k]) <= LS_SCHED_CONTEND_WIN_NS)) {
                    other_active = 1;
                    break;
                }
            }
        }
    }

    /* 1.3.49 While WindowServer is actively compositing (submitted within LS_SCHED_CONTEND_WIN_NS),
     * cap each normal process to sched_ws_app_cap (default 1) in-flight Ring0 GFX job so heavy WebGL/3D
     * apps cannot queue 2 back-to-back draws ahead of WindowServer on the single GFX FIFO. */
    int ws_active = 0;
    if (d->ws_owner_id != 0ULL && d->ws_last_fence != 0ULL) {
        if (now == 0ULL || (now >= d->ws_last_submit_ts && (now - d->ws_last_submit_ts) <= LS_SCHED_CONTEND_WIN_NS)) {
            ws_active = 1;
        }
    }

    uint32_t per_owner_cap = (limit > 1u) ? (limit / 2u) : 1u;
    if (ws_active && d->sched_ws_app_cap > 0u && d->sched_ws_app_cap < per_owner_cap) {
        per_owner_cap = d->sched_ws_app_cap;
    }
    if ((other_active || ws_active) && n_mine >= per_owner_cap) {
        d->sched_throttles++;
        d->pending_wait_fence  = (oldest_mine != ~0ULL) ? oldest_mine : 0ULL;
        d->pending_wait_is_gce = 0u;
        return -EAGAIN;
    }
    if (n_inflight >= limit) {
        d->sched_throttles++;
        d->pending_wait_fence  = (oldest_any != ~0ULL) ? oldest_any : 0ULL;
        d->pending_wait_is_gce = 0u;
        return -EAGAIN;
    }
    return 0;
}

static void ring0_sched_note_submit(ls_render_dev *d, uint64_t fence, uint64_t owner_id, uint8_t job_kind) {
    if (!d) return;
    if (job_kind == LS_GPU_JOB_GFX) {
        d->gfx_flight[d->gfx_flight_pos].fence    = fence;
        d->gfx_flight[d->gfx_flight_pos].owner_id = owner_id;
        d->gfx_flight_pos = (d->gfx_flight_pos + 1u) % LS_GFX_FLIGHT_CAP;
    }
    if ((job_kind == LS_GPU_JOB_GFX || job_kind == LS_GPU_JOB_BLIT) && owner_id != 0ULL) {
        uint64_t now = core_now_abs(d);
        if (d->ws_owner_id != 0ULL && owner_id == d->ws_owner_id) {
            d->ws_last_fence     = fence;
            d->ws_last_submit_ts = now;
        }
        if (d->sched_recent_owner[0] == owner_id) {
            d->sched_recent_ts[0] = now;
        } else if (d->sched_recent_owner[1] == owner_id) {
            d->sched_recent_owner[1] = d->sched_recent_owner[0];
            d->sched_recent_ts[1]    = d->sched_recent_ts[0];
            d->sched_recent_owner[0] = owner_id;
            d->sched_recent_ts[0]    = now;
        } else {
            d->sched_recent_owner[1] = d->sched_recent_owner[0];
            d->sched_recent_ts[1]    = d->sched_recent_ts[0];
            d->sched_recent_owner[0] = owner_id;
            d->sched_recent_ts[0]    = now;
        }
    }
}

static int ring0_submit_dmas_ex(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx,
                                const ls_dma_info_uapi *dmas, uint32_t dma_count,
                                uint64_t acct_owner_id, uint8_t job_kind, uint32_t weight_override) {
    if (!vm) return -EINVAL;
    int sch_rc = ring0_sched_admit(d, acct_owner_id, job_kind);
    if (sch_rc != 0) return sch_rc;
    uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(dma_count, false, LS_GF_CMD_TYPE_GFX);
    uint32_t rb_bytes  = rb_dwords * 4u;
    int sp_rc = ring0_check_space(d, rb_bytes);
    if (sp_rc != 0) return sp_rc;
    int pid = vm_acquire_hw_procid(d, vm, vm_idx);
    if (pid < 0) return pid;
    uint8_t stack_buf[1024];
    uint8_t *buf = (rb_bytes <= sizeof(stack_buf)) ? stack_buf : (uint8_t *)g_core_ops.zalloc(rb_bytes);
    if (!buf) return -ENOMEM;
    if (buf == stack_buf) memset(buf, 0, rb_bytes);

    uint8_t *p = buf;
    ls_gf_hw_get_job_run_begin_cmds(&p, pid, d->cmd_tmpl, LS_GF_CMD_TYPE_GFX);

    if (vm->dirty_l0 || vm->dirty_l1 || vm->dirty_l2 || vm->dirty_bypass) {
        uint32_t *dp = (uint32_t *)p;
        ls_gf_get_tlb_inv_cmd(&dp, 0, pid,
                              vm->pt_l0_vram_off, d->dummy_bypass_va,
                              vm->dirty_l0, vm->dirty_l1, vm->dirty_l2, vm->dirty_bypass);
        p = (uint8_t *)dp;
        vm->dirty_l0 = vm->dirty_l1 = vm->dirty_l2 = vm->dirty_bypass = 0;
    }

    uint64_t dma_bytes_sum = 0ULL;
    for (uint32_t i = 0; i < dma_count; i++) {
        dma_bytes_sum += dmas[i].dma_size_in_byte;
        ls_gf_hw_get_job_run_dma_cmds(&p, (int)dmas[i].idb1_index, dmas[i].idb_type,
                                      dmas[i].dma_size_in_byte, dmas[i].dma_gpu_va,
                                      false, d->cmd_tmpl);
    }

    d->last_fence++;
    ls_gf_hw_get_job_run_fence_cmds(&p, false, d->fence_bypass_va, d->last_fence,
                                    d->cmd_tmpl, LS_GF_CMD_TYPE_GFX);
    ls_gf_hw_get_job_run_end_cmds(&p, pid, buf, rb_dwords, d->cmd_tmpl);

    ring0_push_bytes(d, buf, rb_bytes);
    if (buf != stack_buf) g_core_ops.zfree(buf);
    d->hw_pid_fence[pid] = d->last_fence;
    if (job_kind == LS_GPU_JOB_GFX) {
        vm->last_ring0_fence = d->last_fence;
    }
    d->submits++;
    ring0_sched_note_submit(d, d->last_fence, acct_owner_id, job_kind);

    uint32_t weight = weight_override;
    if (weight == 0u) {
        if (dma_bytes_sum < 64ULL) weight = 64u;
        else if (dma_bytes_sum > (16ULL << 20)) weight = (16u << 20);
        else weight = (uint32_t)dma_bytes_sum;
    }
    ls_gpu_time_enqueue(d, d->last_fence, acct_owner_id, weight, job_kind);
    return 0;
}

static int ring0_submit_dmas(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx,
                             const ls_dma_info_uapi *dmas, uint32_t dma_count) {
    return ring0_submit_dmas_ex(d, vm, vm_idx, dmas, dma_count,
                                vm ? vm->owner_id : 0ULL, LS_GPU_JOB_GFX, 0u);
}

/* ---- Per-VM BO handle helpers (O(1) direct slot indexing, compact 1..65536 per process,
 * matching Linux drm_file->object_idr).
 * CRITICAL: libvulkan_gf.so:0x17ab50 (_Z19handle_table_insertP12handle_tablejPv) indexes a flat void*
 * array directly by GEM handle and calls realloc(table, align_up(handle + 1, 512) * 8), and
 * os_create_sync_object (0x17accd) passes ((uint64_t)handle << 32) as signed off_t to mmap.
 * Keeping per-VM handles starting at 1..65536 eliminates the global 65,536 BO ceiling across
 * 128 processes AND keeps each process's userspace handle_table tiny (~16 KiB). */
static ls_vm *find_vm_by_owner(ls_render_dev *d, uint64_t owner_id) {
    if (!d) return NULL;
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        if (d->vms[i].used && d->vms[i].owner_id == owner_id) return &d->vms[i];
    }
    return NULL;
}

static int vm_grow_bos(ls_vm *vm) {
    if (!vm || !g_core_ops.zalloc || !g_core_ops.zfree) return -ENOMEM;
    uint32_t new_cap = vm->bo_cap ? (vm->bo_cap * 2u) : LS_VM_BO_INIT_CAP;
    if (new_cap > LS_VM_BO_MAX_CAP) new_cap = LS_VM_BO_MAX_CAP;
    if (new_cap <= vm->bo_cap) return -ENOMEM;
    ls_bo *nb = (ls_bo *)g_core_ops.zalloc(sizeof(ls_bo) * (size_t)new_cap);
    if (!nb) return -ENOMEM;
    if (vm->bos && vm->bo_cap > 0) {
        memcpy(nb, vm->bos, sizeof(ls_bo) * (size_t)vm->bo_cap);
        g_core_ops.zfree(vm->bos);
    }
    vm->bo_alloc_cursor = vm->bo_cap;
    vm->bos             = nb;
    vm->bo_cap          = new_cap;
    return 0;
}

static ls_bo *find_bo(ls_render_dev *d, uint32_t h) {
    if (!d || !h) return NULL;
    ls_vm *vm = find_vm_by_owner(d, d->cur_owner_id);
    if (!vm || !vm->bos || h > vm->bo_cap) return NULL;
    ls_bo *b = &vm->bos[h - 1u];
    return b->used ? b : NULL;
}

/* ---- 1.3.53/1.3.54 Ring1 GCE inter-VM cold-BO eviction & on-submit swap-in ----
 * Grounded in Linux lisuan_gem.c:532,656,1313,1973-2180, gf_trans.c:93-159, and ls_render_s3_dma_chunk().
 * Policy:
 *   - Only evict idle, non-pinned, non-WindowServer, non-VPU-pinned other VMs (LRU by last_submit_abs).
 *   - Only evict non-shared (shared_slot==0), non-bypass High-VRAM BOs >= 1 MiB.
 *   - 1.3.54: CF-attached BOs (cf_has_node==1, incl. libvulkan_gf.so default compressFormat=0xFF) ARE evictable:
 *     keep [cf_cell_start..+cf_cell_count) pinned in the 80 MiB CF/CL pool (decoupled from vram_off) and
 *     copy raw GDDR6 payload via Ring1 GCE with GL2 flush (gf_trans.c:138-145); never promote CF BOs to SysMem.
 *   - Preserve b->gpu_va / mapped_size / mapped_64k while unmapping L2 PTEs and freeing High VRAM.
 *   - Restore all evicted BOs of a VM transparently before its next Ring0 CS, unmapped MAP_VA, or VPU pin. */
#define LS_EVICT_MIN_BO_BYTES    (1ULL << 20)
#define LS_EVICT_MAX_BOS_PER_TRY 8u

typedef struct {
    ls_render_dev *d;
    void          *sys_handle;
    uint64_t       base_page;
} ls_evict_pa_ctx;

static uint64_t evict_sysmem_page_pa_cb(void *ctx, uint64_t page_idx) {
    const ls_evict_pa_ctx *ec = (const ls_evict_pa_ctx *)ctx;
    return ec->d->env.sysmem_page_pa_fn(ec->sys_handle, ec->base_page + page_idx);
}

static int invis_vram_can_fit(const ls_render_dev *d, uint64_t size, uint64_t align, uint64_t reserve) {
    if (!d || d->invis_vram_size == 0ULL) return 0;
    if (size < LS_PAGE_SIZE) size = LS_PAGE_SIZE;
    size = align_up(size, LS_PAGE_SIZE);
    if (align < LS_PAGE_SIZE) align = LS_PAGE_SIZE;
    if (reserve > 0ULL && (size + reserve > d->invis_vram_size ||
                           d->invis_vram_used + size + reserve > d->invis_vram_size)) {
        return 0;
    }
    for (uint32_t i = 0; i < d->invis_nspans; i++) {
        if (!d->invis_spans[i].free) continue;
        uint64_t s_off = d->invis_spans[i].off;
        uint64_t s_end = s_off + d->invis_spans[i].size;
        uint64_t a_off = align_up(s_off, align);
        if (a_off >= s_off && a_off + size <= s_end) return 1;
    }
    return 0;
}

static int evict_dma_bo_extents_locked(ls_render_dev *d, uint64_t single_off,
                                       const ls_vram_extent *exts, uint16_t nextents,
                                       void *sys_handle, uint64_t total_size, int vram_to_sys) {
    if (!d || !sys_handle || total_size == 0ULL) return -EINVAL;
    ls_vram_extent one = { single_off, total_size };
    const ls_vram_extent *list = (nextents >= 2u && exts) ? exts : &one;
    uint16_t cnt = (nextents >= 2u && exts) ? nextents : 1u;

    uint64_t cum_bytes = 0ULL;
    for (uint16_t e = 0u; e < cnt; e++) {
        uint64_t e_off  = list[e].off;
        uint64_t e_size = list[e].size;
        uint64_t off    = 0ULL;
        while (off < e_size) {
            uint64_t chunk = e_size - off;
            if (chunk > LS_S3_DMA_MAX_CHUNK) chunk = LS_S3_DMA_MAX_CHUNK;
            int pre_flush  = (vram_to_sys && e == 0u && off == 0ULL) ? 1 : 0;
            int post_flush = (!vram_to_sys && (uint32_t)(e + 1u) == (uint32_t)cnt && (off + chunk >= e_size)) ? 1 : 0;
            ls_evict_pa_ctx ctx;
            ctx.d          = d;
            ctx.sys_handle = sys_handle;
            ctx.base_page  = (cum_bytes + off) >> LS_PAGE_SHIFT;
            int rc = ls_render_s3_dma_chunk(d, e_off + off, chunk, vram_to_sys,
                                            pre_flush, post_flush, evict_sysmem_page_pa_cb, &ctx);
            if (rc != 0) return rc;
            off += chunk;
        }
        cum_bytes += e_size;
    }
    return 0;
}

static int bo_is_evictable_locked(const ls_bo *b) {
    if (!b || !b->used) return 0;
    if (!b->is_invis || b->is_evicted || b->is_sysmem || b->is_bypass) return 0;
    if (b->shared_slot != 0u) return 0;
    if (b->size < LS_EVICT_MIN_BO_BYTES) return 0;
    return 1;
}

static int vm_is_evictable_locked(const ls_render_dev *d, uint8_t vm_idx,
                                  uint64_t exclude_owner_id, uint64_t hw_f, uint64_t hw_f1) {
    const ls_vm *vm = &d->vms[vm_idx];
    if (!vm->used || !vm->bos || vm->bo_count == 0u) return 0;
    if (vm->owner_id == 0ULL || vm->owner_id == exclude_owner_id) return 0;
    if (vm->owner_id == LS_BLIT_OWNER_ID) return 0;
    if (d->ws_owner_id != 0ULL && vm->owner_id == d->ws_owner_id) return 0;
    if (is_windowserver_name(vm->proc_name)) return 0;
    if (vm->procid >= 1 && vm->procid <= LS_HW_PROCID_MAX) {
        if (d->hw_pid_vpu_pins[vm->procid] > 0u) return 0;
        if (d->gce_inited && d->hw_pid_fence_gce[vm->procid] > hw_f1) return 0;
    }
    if (vm->last_ring0_fence > hw_f) return 0;
    return 1;
}

static int evict_one_bo_locked(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx, ls_bo *b) {
    if (!d || !vm || !b || !bo_is_evictable_locked(b)) return -EINVAL;
    if (!d->hw_inited || !d->gce_inited ||
        !d->env.sysmem_alloc_fn || !d->env.sysmem_free_fn || !d->env.sysmem_page_pa_fn) {
        return -ENOTSUP;
    }
    void *cpu_ptr = NULL;
    void *sh = d->env.sysmem_alloc_fn(b->size, &cpu_ptr);
    if (!sh) {
        d->evict_fails++;
        return -ENOMEM;
    }
    int rc = evict_dma_bo_extents_locked(d, b->vram_off, b->vram_extents, b->vram_nextents,
                                         sh, b->size, 1 /* vram_to_sys */);
    if (rc != 0) {
        d->env.sysmem_free_fn(sh);
        d->evict_fails++;
        return rc;
    }
    if (b->gpu_va && b->mapped_size) {
        uint64_t unmap_bytes = b->mapped_64k ? b->size : align_up(b->size, LS_PAGE_SIZE);
        pt_map_bo_range(d, vm, vm_idx, b->gpu_va, b, unmap_bytes, b->mapped_64k ? 1 : 0, 1 /* unmap */);
        vm->dirty_l1 = 1;
        vm->dirty_l2 = 1;
        vm->va_unmap_gen++;
        if (b->mapped_64k && d->huge_active > 0u) d->huge_active--;
    }
    bo_free_invis_vram(d, b);
    b->is_evicted       = 1u;
    b->evict_sys_handle = sh;
    vm->evicted_bo_count++;
    d->evict_cnt++;
    d->evict_bytes        += b->size;
    d->evict_active_bytes += b->size;
    return 0;
}

static int evict_cold_vram_locked_ex(ls_render_dev *d, uint64_t need_size, uint64_t need_align,
                                     uint64_t exclude_owner_id, uint64_t reserve, int allow_sg) {
    if (!d || !d->evict_enabled || !d->hw_inited || !d->gce_inited || d->invis_vram_size == 0ULL) return 0;
    if (!d->env.sysmem_alloc_fn || !d->env.sysmem_free_fn || !d->env.sysmem_page_pa_fn) return 0;
    if (invis_vram_can_fit(d, need_size, need_align, reserve) ||
        (allow_sg && invis_sg_can_fit(d, need_size, reserve))) {
        return 1;
    }

    uint64_t hw_f  = ls_hw_fence_now(d);
    uint64_t hw_f1 = ls_gce_fence_now(d);
    int evicted_any = 0;

    for (uint32_t step = 0u; step < LS_EVICT_MAX_BOS_PER_TRY; step++) {
        uint8_t  best_vm_idx = LS_MAX_VMS;
        uint64_t best_lru    = ~0ULL;
        ls_bo   *best_bo     = NULL;

        for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
            if (!vm_is_evictable_locked(d, i, exclude_owner_id, hw_f, hw_f1)) continue;
            ls_vm *vm = &d->vms[i];
            if (vm->last_submit_abs > best_lru) continue;
            /* Pick the largest evictable BO in the coldest idle VM */
            ls_bo *cand = NULL;
            for (uint32_t j = 0; j < vm->bo_cap; j++) {
                ls_bo *b = &vm->bos[j];
                if (!bo_is_evictable_locked(b)) continue;
                if (!cand || b->size > cand->size) cand = b;
            }
            if (cand && (best_vm_idx >= LS_MAX_VMS || vm->last_submit_abs < best_lru ||
                         (vm->last_submit_abs == best_lru && cand->size > best_bo->size))) {
                best_vm_idx = i;
                best_lru    = vm->last_submit_abs;
                best_bo     = cand;
            }
        }
        if (best_vm_idx >= LS_MAX_VMS || !best_bo) break;
        if (evict_one_bo_locked(d, &d->vms[best_vm_idx], best_vm_idx, best_bo) != 0) break;
        evicted_any = 1;
        if (invis_vram_can_fit(d, need_size, need_align, reserve) ||
            (allow_sg && invis_sg_can_fit(d, need_size, reserve))) {
            return 1;
        }
        hw_f  = ls_hw_fence_now(d);
        hw_f1 = ls_gce_fence_now(d);
    }
    return evicted_any && (invis_vram_can_fit(d, need_size, need_align, reserve) ||
                           (allow_sg && invis_sg_can_fit(d, need_size, reserve)));
}

static int restore_bo_from_sysmem_locked(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx, ls_bo *b) {
    if (!d || !vm || !b || !b->used || !b->is_evicted) return 0;
    if (!b->evict_sys_handle) {
        d->evict_fails++;
        return -EFAULT;
    }

    int is_ws_r = (d->ws_owner_id != 0ULL && vm->owner_id == d->ws_owner_id) ||
                  is_windowserver_name(vm->proc_name);
    int prefer_high = is_ws_r || (b->size >= LS_VRAM_TOP_THRESH);
    uint64_t align   = b->mapped_64k ? LS_HUGE_PAGE_SIZE : LS_PAGE_SIZE;
    int can_sg       = (!is_ws_r && d->vram_sg_enabled &&
                        b->size >= (2ULL * LS_HUGE_PAGE_SIZE) &&
                        (b->size & (LS_HUGE_PAGE_SIZE - 1ULL)) == 0ULL);
    uint64_t new_off        = 0ULL;
    ls_vram_extent *sg_exts = NULL;
    uint16_t sg_nextents    = 0u;
    int got_invis           = 0;
    int got_bar0            = 0;

    if (invis_vram_alloc_dir(d, b->size, align, prefer_high, &new_off) == 0) {
        got_invis = 1;
    } else if (can_sg && invis_vram_alloc_sg(d, b->size, 0ULL, &new_off, &sg_exts, &sg_nextents) == 0) {
        got_invis = 1;
    } else {
        /* Evict other idle VMs first (never this VM itself) */
        evict_cold_vram_locked_ex(d, b->size, align, vm->owner_id, 0ULL, can_sg);
        if (invis_vram_alloc_dir(d, b->size, align, prefer_high, &new_off) == 0) {
            got_invis = 1;
        } else if (can_sg && invis_vram_alloc_sg(d, b->size, 0ULL, &new_off, &sg_exts, &sg_nextents) == 0) {
            got_invis = 1;
        } else if (d->last_fence > ls_hw_fence_now(d)) {
            /* Brief drain of in-flight Ring0 frames so another process's BOs become evictable */
            wait_ring0_fence(d, d->last_fence);
            evict_cold_vram_locked_ex(d, b->size, align, vm->owner_id, 0ULL, can_sg);
            if (invis_vram_alloc_dir(d, b->size, align, prefer_high, &new_off) == 0) {
                got_invis = 1;
            } else if (can_sg && invis_vram_alloc_sg(d, b->size, 0ULL, &new_off, &sg_exts, &sg_nextents) == 0) {
                got_invis = 1;
            }
        }
    }

    if (!got_invis) {
        if (!b->mapped_64k && !b->cf_has_node) {
            /* Uncompressed 4K BO fallback: promote directly to live SysMem backing in-place (zero DMA, zero failure).
             * CF-attached BOs must NEVER promote to SysMem — restore to High VRAM or BAR0 only (lisuan_gem.c:2079-2087). */
            b->is_sysmem        = 1;
            b->is_invis         = 0;
            b->sys_handle       = b->evict_sys_handle;
            b->evict_sys_handle = NULL;
            b->sys_cpu_ptr      = NULL;
            b->is_evicted       = 0u;
            if (b->gpu_va && b->mapped_size) {
                uint64_t map_bytes = align_up(b->size, LS_PAGE_SIZE);
                int mrc = pt_map_bo_range(d, vm, vm_idx, b->gpu_va, b, map_bytes, 0, 0 /* map */);
                if (mrc != 0) {
                    b->is_sysmem        = 0;
                    b->is_invis         = 1;
                    b->evict_sys_handle = b->sys_handle;
                    b->sys_handle       = NULL;
                    b->is_evicted       = 1u;
                    d->evict_fails++;
                    return mrc;
                }
                vm->dirty_l1 = 1;
                vm->dirty_l2 = 1;
            }
            if (vm->evicted_bo_count > 0u) vm->evicted_bo_count--;
            if (d->evict_active_bytes >= b->size) d->evict_active_bytes -= b->size;
            else d->evict_active_bytes = 0ULL;
            d->evict_restore_cnt++;
            d->evict_restore_bytes += b->size;
            return 0;
        }
        /* 64K or CF-attached BO fallback: try BAR0 with 8 MiB bypass reserve (+ 16 MiB WindowServer reserve for non-WS) */
        uint64_t bar0_pool = (d->env.visual_vram_size > d->pt_arena_end)
                           ? (d->env.visual_vram_size - d->pt_arena_end) : 0ULL;
        uint64_t bar0_res  = (bar0_pool > (16ULL << 20)) ? (8ULL << 20) : 0ULL;
        if (!is_ws_r && bar0_pool >= (48ULL << 20)) bar0_res += (16ULL << 20);
        if (d->vram_used + b->size + bar0_res <= bar0_pool &&
            vram_alloc(d, b->size, align, &new_off) == 0) {
            got_bar0 = 1;
        } else {
            d->evict_fails++;
            return -ENOMEM;
        }
    }

    int rc = evict_dma_bo_extents_locked(d, new_off, sg_exts, sg_nextents,
                                         b->evict_sys_handle, b->size, 0 /* sys_to_vram */);
    if (rc != 0) {
        if (got_invis) invis_raw_free(d, new_off, b->size, sg_exts, sg_nextents);
        else if (got_bar0) vram_free(d, new_off, b->size);
        d->evict_fails++;
        return rc;
    }

    if (got_invis) {
        bo_attach_invis_vram(d, b, new_off, sg_exts, sg_nextents);
    } else {
        b->vram_off      = new_off;
        b->vram_extents  = NULL;
        b->vram_nextents = 0u;
        b->is_invis      = 0;
    }
    if (b->gpu_va && b->mapped_size) {
        uint64_t map_bytes = b->mapped_64k ? b->size : align_up(b->size, LS_PAGE_SIZE);
        int mrc = pt_map_bo_range(d, vm, vm_idx, b->gpu_va, b, map_bytes, b->mapped_64k ? 1 : 0, 0 /* map */);
        if (mrc != 0) {
            if (got_invis) bo_free_invis_vram(d, b);
            else if (got_bar0) vram_free(d, new_off, b->size);
            b->vram_off = 0ULL;
            b->is_invis = 1;
            d->evict_fails++;
            return mrc;
        }
        vm->dirty_l1 = 1;
        vm->dirty_l2 = 1;
        if (b->mapped_64k) d->huge_active++;
    }

    void *sh = b->evict_sys_handle;
    b->evict_sys_handle = NULL;
    b->is_evicted       = 0u;
    if (sh && d->env.sysmem_free_fn) d->env.sysmem_free_fn(sh);
    if (vm->evicted_bo_count > 0u) vm->evicted_bo_count--;
    if (d->evict_active_bytes >= b->size) d->evict_active_bytes -= b->size;
    else d->evict_active_bytes = 0ULL;
    d->evict_restore_cnt++;
    d->evict_restore_bytes += b->size;
    return 0;
}

static int restore_vm_evicted_bos_locked(ls_render_dev *d, ls_vm *vm, uint8_t vm_idx) {
    if (!d || !vm || vm->evicted_bo_count == 0u || !vm->bos) return 0;
    for (uint32_t i = 0; i < vm->bo_cap && vm->evicted_bo_count > 0u; i++) {
        ls_bo *b = &vm->bos[i];
        if (b->used && b->is_evicted) {
            int rc = restore_bo_from_sysmem_locked(d, vm, vm_idx, b);
            if (rc != 0) return rc;
        }
    }
    return 0;
}

/* want_dom: 0=BAR0 visual VRAM, 1=sysmem, 2=invisual high VRAM [256 MiB..top-CF) */
static ls_bo *alloc_bo_slot(ls_render_dev *d, uint64_t size, uint64_t align, int is_bypass, int want_dom) {
    uint8_t vm_idx = 0;
    ls_vm *vm = vm_get_or_alloc(d, d->cur_owner_id, &vm_idx);
    if (!vm) return NULL;
    if (!vm->bos && vm_grow_bos(vm) != 0) return NULL;

    if (size < LS_PAGE_SIZE) size = LS_PAGE_SIZE;
    size = align_up(size, LS_PAGE_SIZE);

    uint32_t slot = vm->bo_cap;
    uint32_t start = (vm->bo_alloc_cursor < vm->bo_cap) ? vm->bo_alloc_cursor : 0u;
    for (uint32_t idx = start; idx < vm->bo_cap; idx++) {
        if (!vm->bos[idx].used) { slot = idx; break; }
    }
    if (slot >= vm->bo_cap && start > 0u) {
        for (uint32_t idx = 0; idx < start; idx++) {
            if (!vm->bos[idx].used) { slot = idx; break; }
        }
    }
    if (slot >= vm->bo_cap) {
        uint32_t old_cap = vm->bo_cap;
        if (vm_grow_bos(vm) != 0) return NULL;
        slot = old_cap;
    }
    vm->bo_alloc_cursor = (slot + 1u < vm->bo_cap) ? (slot + 1u) : 0u;
    ls_bo *b = &vm->bos[slot];
    memset(b, 0, sizeof *b);

    /* Reserve 8 MiB (2,048 4KB pages) of BAR0 visible pool exclusively for is_bypass=1
     * (LS_GF_SYNC_CREATE), plus an additional 16 MiB watermark exclusively for WindowServer
     * when bar0_pool >= 48 MiB and SysMem fallback is available. Non-WS user BOs spill cleanly
     * to SysMem once BAR0 reaches bar0_pool - 24 MiB, guaranteeing WindowServer + sync BOs
     * never starve under 50+ concurrent desktop processes. */
    int is_ws = (d->cur_owner_id != 0ULL && d->ws_owner_id != 0ULL && d->cur_owner_id == d->ws_owner_id) ||
                is_windowserver_name(vm->proc_name);
    uint64_t bar0_pool = (d->env.visual_vram_size > d->pt_arena_end)
                       ? (d->env.visual_vram_size - d->pt_arena_end) : 0;
    uint64_t bar0_bypass_reserve = (bar0_pool > (16ULL << 20)) ? (8ULL << 20) : 0;
    uint64_t bar0_ws_reserve     = (!is_ws && bar0_pool >= (48ULL << 20) &&
                                    d->env.sysmem_alloc_fn && d->env.sysmem_page_pa_fn)
                                 ? (16ULL << 20) : 0;
    uint64_t bar0_user_reserve   = bar0_bypass_reserve + bar0_ws_reserve;
    int bar0_ok_for_user = (d->vram_used + size + bar0_user_reserve <= bar0_pool);

    int use_sys = (!is_bypass && want_dom == 1 && d->env.sysmem_alloc_fn && d->env.sysmem_page_pa_fn);
    if (use_sys) {
        void *cpu_ptr = NULL;
        void *sh = d->env.sysmem_alloc_fn(size, &cpu_ptr);
        if (!sh) return NULL;
        b->is_sysmem   = 1;
        b->sys_handle  = sh;
        b->sys_cpu_ptr = cpu_ptr;
    } else if (!is_bypass && want_dom == 2 && d->invis_vram_size > 0) {
        /* 1.3.63 Scheme B + C:
         *   - WindowServer (is_ws==1) private BOs stay strictly single-extent Top-Down contiguous
         *     so Stage 5B linear zero-copy scanout (SURF_PUBLISH + Ring1 bypass blit) never fragments.
         *   - Non-WS private BOs allocate Top-Down (>=16 MiB) / Bottom-Up (<16 MiB) Best-Fit first,
         *     then stitch already-free 64 KiB fragments via Scatter-Gather (zero PCIe eviction!),
         *     and only evict cold idle VMs if total usable 64 KiB High VRAM is insufficient. */
        uint64_t off      = 0ULL;
        uint64_t req_align = align ? align : LS_PAGE_SIZE;
        uint64_t reserve   = is_ws ? 0ULL : d->evict_reserve_bytes;
        int prefer_high    = is_ws || (size >= LS_VRAM_TOP_THRESH);
        int can_sg         = (!is_ws && d->vram_sg_enabled &&
                              size >= (2ULL * LS_HUGE_PAGE_SIZE) &&
                              (size & (LS_HUGE_PAGE_SIZE - 1ULL)) == 0ULL);
        ls_vram_extent *sg_exts = NULL;
        uint16_t sg_nextents    = 0u;
        int within_reserve = (reserve == 0ULL) ||
                             (size + reserve <= d->invis_vram_size &&
                              d->invis_vram_used + size + reserve <= d->invis_vram_size);
        int got_invis = 0;
        if (within_reserve && invis_vram_alloc_dir(d, size, req_align, prefer_high, &off) == 0) {
            got_invis = 1;
        } else if (within_reserve && can_sg &&
                   invis_vram_alloc_sg(d, size, reserve, &off, &sg_exts, &sg_nextents) == 0) {
            got_invis = 1;
        } else if (d->evict_enabled) {
            evict_cold_vram_locked_ex(d, size, req_align, d->cur_owner_id, reserve, can_sg);
            within_reserve = (reserve == 0ULL) ||
                             (size + reserve <= d->invis_vram_size &&
                              d->invis_vram_used + size + reserve <= d->invis_vram_size);
            if (within_reserve && invis_vram_alloc_dir(d, size, req_align, prefer_high, &off) == 0) {
                got_invis = 1;
            } else if (within_reserve && can_sg &&
                       invis_vram_alloc_sg(d, size, reserve, &off, &sg_exts, &sg_nextents) == 0) {
                got_invis = 1;
            }
        }
        if (got_invis) {
            bo_attach_invis_vram(d, b, off, sg_exts, sg_nextents);
        } else if (bar0_ok_for_user && vram_alloc(d, size, req_align, &off) == 0) {
            b->vram_off = off;
            memset(d->env.vram_cpu_base + off, 0, (size_t)size);
        } else if (d->env.sysmem_alloc_fn && d->env.sysmem_page_pa_fn) {
            void *cpu_ptr = NULL;
            void *sh = d->env.sysmem_alloc_fn(size, &cpu_ptr);
            if (!sh) return NULL;
            b->is_sysmem   = 1;
            b->sys_handle  = sh;
            b->sys_cpu_ptr = cpu_ptr;
        } else {
            return NULL;
        }
    } else {
        uint64_t off = 0;
        int got_bar0 = (is_bypass || bar0_ok_for_user) &&
                       (vram_alloc(d, size, align ? align : LS_PAGE_SIZE, &off) == 0);
        if (!got_bar0) {
            /* Graceful fallback to system RAM for non-bypass user BOs when BAR0 is full */
            if (!is_bypass && d->env.sysmem_alloc_fn && d->env.sysmem_page_pa_fn) {
                void *cpu_ptr = NULL;
                void *sh = d->env.sysmem_alloc_fn(size, &cpu_ptr);
                if (!sh) return NULL;
                b->is_sysmem   = 1;
                b->sys_handle  = sh;
                b->sys_cpu_ptr = cpu_ptr;
            } else {
                return NULL;
            }
        } else {
            b->vram_off = off;
            if (is_bypass) b->gpu_va = d->bypass_start + off;
            memset(d->env.vram_cpu_base + off, 0, (size_t)size);
        }
    }

    b->used      = 1;
    b->handle    = slot + 1u;
    b->owner_id  = d->cur_owner_id;
    b->size      = size;
    b->is_bypass = is_bypass;
    b->vm_idx    = vm_idx;
    vm->bo_count++;
    return b;
}

/* ---- Lifecycle ---- */
ls_render_dev *ls_render_create(const ls_render_env *env) {
    if (!env || !env->vram_cpu_base || !g_core_ops.zalloc) return NULL;
    ls_render_dev *d = (ls_render_dev *)g_core_ops.zalloc(sizeof(ls_render_dev));
    if (!d) return NULL;
    d->pt_l2 = (ls_pt_l2 *)g_core_ops.zalloc(sizeof(ls_pt_l2) * LS_MAX_PT_L2);
    d->pt_l2_buckets = (int32_t *)g_core_ops.zalloc(sizeof(int32_t) * LS_PT_L2_HASH_BUCKETS);
    d->pt_free_pages = (uint64_t *)g_core_ops.zalloc(sizeof(uint64_t) * LS_PT_MAX_FREE);
    if (!d->pt_l2 || !d->pt_l2_buckets || !d->pt_free_pages) {
        if (d->pt_free_pages) g_core_ops.zfree(d->pt_free_pages);
        if (d->pt_l2_buckets) g_core_ops.zfree(d->pt_l2_buckets);
        if (d->pt_l2)         g_core_ops.zfree(d->pt_l2);
        g_core_ops.zfree(d);
        return NULL;
    }
    for (uint32_t i = 0; i < LS_PT_L2_HASH_BUCKETS; i++) d->pt_l2_buckets[i] = -1;
    for (int32_t i = 0; i < LS_MAX_PT_L2; i++) {
        d->pt_l2[i].hash_next = (i + 1 < LS_MAX_PT_L2) ? (i + 1) : -1;
    }
    d->pt_l2_free_head = 0;

    d->shared_surfs = (ls_shared_surf *)g_core_ops.zalloc(sizeof(ls_shared_surf) * LS_MAX_SHARED_SURFS);
    if (!d->shared_surfs) {
        g_core_ops.zfree(d->pt_free_pages);
        g_core_ops.zfree(d->pt_l2_buckets);
        g_core_ops.zfree(d->pt_l2);
        g_core_ops.zfree(d);
        return NULL;
    }
    d->shared_surf_buckets = (int16_t *)g_core_ops.zalloc(sizeof(int16_t) * LS_SURF_HASH_BUCKETS);
    if (!d->shared_surf_buckets) {
        g_core_ops.zfree(d->shared_surfs);
        g_core_ops.zfree(d->pt_free_pages);
        g_core_ops.zfree(d->pt_l2_buckets);
        g_core_ops.zfree(d->pt_l2);
        g_core_ops.zfree(d);
        return NULL;
    }
    d->syncobjs = (ls_syncobj *)g_core_ops.zalloc(sizeof(ls_syncobj) * LS_MAX_SYNCOBJS);
    d->syncobj_buckets = (int16_t *)g_core_ops.zalloc(sizeof(int16_t) * LS_SYNCOBJ_HASH_BUCKETS);
    d->kcmd_slot_fence = (uint64_t *)g_core_ops.zalloc(sizeof(uint64_t) * LS_KCMD_SLOTS);
    d->cf_spans = (vram_span *)g_core_ops.zalloc(sizeof(vram_span) * LS_MAX_CF_SPANS);
    if (!d->syncobjs || !d->syncobj_buckets || !d->kcmd_slot_fence || !d->cf_spans) {
        if (d->cf_spans)        g_core_ops.zfree(d->cf_spans);
        if (d->kcmd_slot_fence) g_core_ops.zfree(d->kcmd_slot_fence);
        if (d->syncobj_buckets) g_core_ops.zfree(d->syncobj_buckets);
        if (d->syncobjs)        g_core_ops.zfree(d->syncobjs);
        g_core_ops.zfree(d->shared_surf_buckets);
        g_core_ops.zfree(d->shared_surfs);
        g_core_ops.zfree(d->pt_free_pages);
        g_core_ops.zfree(d->pt_l2_buckets);
        g_core_ops.zfree(d->pt_l2);
        g_core_ops.zfree(d);
        return NULL;
    }
    for (uint32_t i = 0; i < LS_SYNCOBJ_HASH_BUCKETS; i++) d->syncobj_buckets[i] = -1;
    for (uint32_t i = 0; i < LS_MAX_SYNCOBJS; i++) {
        d->syncobjs[i].hash_next = (i + 1u < LS_MAX_SYNCOBJS) ? (int16_t)(i + 1u) : -1;
    }
    d->syncobj_free_head   = 0;
    d->next_syncobj_handle = 1u;
    for (uint32_t i = 0; i < LS_SURF_HASH_BUCKETS; i++) d->shared_surf_buckets[i] = -1;
    for (uint32_t i = 0; i < LS_MAX_SHARED_SURFS; i++) {
        d->shared_surfs[i].hash_next = (i + 1u < LS_MAX_SHARED_SURFS) ? (int16_t)(i + 1u) : -1;
    }
    d->shared_surf_free_head = 0;

    for (uint32_t i = 0; i < LS_SYNC_HASH_BUCKETS; i++) d->sync_buckets[i] = -1;
    for (uint32_t i = 0; i < LS_MAX_SYNCS; i++) {
        d->syncs[i].hash_next = (i + 1u < LS_MAX_SYNCS) ? (int16_t)(i + 1u) : -1;
    }
    d->sync_free_head = 0;
    d->env = *env;

    /* Compute bypass window exactly as lisuan_device.c:582-585 */
    uint64_t vram_total = env->total_vram_size ? env->total_vram_size : (12ULL << 30);
    d->bypass_start = align_up(vram_total, 0x100000000ULL) - vram_total;
    d->bypass_end   = d->bypass_start + vram_total + (12ULL << 30);

    /* Layout:
     *   [0 .. low)              EFI GOP scanout reserve (32 MiB, NEVER touched)
     *   [low .. low+4 MiB)      Dedicated PT/kernel arena
     *   [low+4 MiB .. visual)       BAR0 CPU-visible VRAM BO pool (dom=1)
     *   [visual .. visual+80 MiB)   Hardware CF/CL compression table (64 MiB logical -> [268.19..335.24 MiB) 22/21 span, 8 MiB aligned)
     *   [visual+80 MiB .. vram-gap) Invisible GPU-only VRAM BO pool (dom=2, ~11.31 GiB)
     *   [vram-gap .. vram)          6-MHB / 3-MHB non-power-of-two channel-interleave dead zone (373 MiB)
     */
    uint64_t low = align_up(env->vram_reserve_low, 65536ULL);
    uint64_t pt_bytes = LS_PT_ARENA_BYTES;
    if (low + pt_bytes + (16ULL << 20) > env->visual_vram_size) {
        if (env->visual_vram_size > low + (16ULL << 20)) {
            pt_bytes = (env->visual_vram_size - low - (16ULL << 20)) & ~(LS_HUGE_PAGE_SIZE - 1ULL);
        } else {
            low = 0;
            if (pt_bytes >= env->visual_vram_size) pt_bytes = (env->visual_vram_size / 2ULL) & ~(LS_HUGE_PAGE_SIZE - 1ULL);
        }
    }
    d->pt_arena_cur = low;
    d->pt_arena_end = low + pt_bytes;
    uint64_t bo_base = d->pt_arena_end;
    d->spans[0] = (vram_span){ bo_base, env->visual_vram_size - bo_base, 1 };
    d->nspans = 1;

    uint32_t mhb = env->mhb_num ? env->mhb_num : 6u;
    uint64_t cf_sz = (mhb >= 5u) ? (64ULL << 20) : (mhb == 4u) ? (32ULL << 20)
                   : (mhb == 3u) ? (16ULL << 20) : (8ULL << 20);
    uint32_t cf_cell_sz = (mhb >= 3u) ? 256u : 128u; /* lisuan_vm.c:728,733,738,744 */
    uint32_t cl_sz_code = (mhb >= 5u) ? 4u : (mhb == 4u) ? 3u : (mhb == 3u) ? 2u : 1u;
    /* 1.3.25 Linux gf.ko exact bottom CF/CL base + exact 7G100 22/21 upper-bound reserve
     * (lisuan_gem.c:1710 DRM_MM_INSERT_LOW, lisuan_device.c:450-459,499,593,607,632-678):
     *   - Reserve top 6-MHB / 3-MHB dead zone: gap_sz = 373 MiB (0x17500000), usable_top = 0x2E8B00000.
     *   - Allocate CF/CL table at BOTTOM of dom_invisual_vram: cf_off = 0x10000000 (cl_base = 0x00800, 0x18034 = 0x04000800).
     *   - 7G100 silicon measurement: PA_linear(cf_off, cell) = (cf_off + cell*256) * 22/21,
     *     so all 262,144 cells occupy [0x10c30c30 .. 0x14f3cf3c) ([268.19 .. 335.24 MiB)).
     *     Rounding up to 8 MiB gives invis_start = 0x15000000 (336 MiB, 80 MiB reserve) -> 100% enclosed! */
    uint64_t gap_sz = 0ULL;
    if (mhb == 6u) {
        gap_sz = (((vram_total * 4ULL / (22ULL * 6ULL)) >> 20) + 1ULL) << 20;
    } else if (mhb == 3u) {
        gap_sz = (((vram_total / (43ULL * 3ULL)) >> 20) + 1ULL) << 20;
    }
    uint64_t usable_top  = (vram_total > gap_sz) ? (vram_total - gap_sz) : vram_total;
    uint64_t cf_off      = align_up(env->visual_vram_size, 8ULL << 20);
    uint64_t cl_phys_end = (mhb == 6u)
                         ? (((cf_off + cf_sz) * 22ULL + 20ULL) / 21ULL)
                         : (cf_off + cf_sz + (cf_sz >> 2));
    uint64_t invis_start = align_up(cl_phys_end, 8ULL << 20);
    d->cf_gap_size = gap_sz;
    if (usable_top > invis_start) {
        d->cf_vram_off     = cf_off;
        d->cf_vram_size    = cf_sz;
        d->cf_cl_base      = (uint32_t)(cf_off >> 17); /* 128 KiB units (lisuan_device.c:673 -> 0x00800) */
        d->cf_cl_size      = cl_sz_code;
        d->cf_cell_size    = cf_cell_sz;
        d->cf_slot_num     = (uint32_t)(cf_sz / (uint64_t)cf_cell_sz);
        d->cf_spans[0]     = (vram_span){ 0ULL, (uint64_t)d->cf_slot_num, 1 };
        d->cf_nspans       = 1u;
        d->invis_vram_base = invis_start;
        d->invis_vram_size = usable_top - invis_start;
        d->invis_spans[0]  = (vram_span){ invis_start, d->invis_vram_size, 1 };
        d->invis_nspans    = 1;
    } else {
        d->cf_vram_off     = 0;
        d->cf_vram_size    = 0;
        d->cf_cl_base      = 0;
        d->cf_cl_size      = env->cl_size ? env->cl_size : 3u;
        d->cf_cell_size    = cf_cell_sz;
        d->cf_slot_num     = 0;
        d->cf_nspans       = 0;
        d->invis_vram_base = 0;
        d->invis_vram_size = 0;
        d->invis_nspans    = 0;
    }

    d->bo_gen             = 1;
    d->next_ctx_handle    = 1;
    d->next_sync_handle   = 1;
    d->sched_prio_enabled = 1;
    d->sched_hw_limit     = 4u; /* 1.3.26: default 4 (per_owner_cap = limit/2 = 2 matching lisuan_ring.c:110) */
    d->sched_ws_app_cap   = 1u; /* 1.3.49: cap each normal app to 1 in-flight Ring0 GFX job while WS is active */
    d->gce_blit_enabled        = 1;
    d->surfshare_tiled_enabled = 1; /* 1.3.33: 2D Tiled shared VRAM + Ring1 GCE detile pageoff */
    d->cf_enabled         = 1; /* 1.3.25: hardware DCC/CF ON by default (-lscfoff & live RW sysctl override) */
    d->huge_page_enabled  = 1; /* 1.3.26: 64 KiB VRAM huge pages ON by default (-lsnohugepage & live RW sysctl override) */
    d->ban_enabled        = 1; /* 1.3.28: guilty VM isolation ON by default (-lsnoban & live RW sysctl override) */
    d->ban_threshold      = 1u;
    d->evict_enabled      = 1; /* 1.3.53: Ring1 GCE inter-VM cold-BO eviction ON by default (-lsevictoff & RW sysctl) */
    d->evict_reserve_bytes = (d->invis_vram_size > (512ULL << 20)) ? (256ULL << 20) : 0ULL;
    d->vram_bestfit_enabled = 1; /* 1.3.63: Scheme B Top-Down/Bottom-Up + Best-Fit ON by default (-lsbestfitoff & RW sysctl) */
    d->vram_sg_enabled      = 1; /* 1.3.63: Scheme C 64 KiB Multi-Extent Scatter-Gather ON by default (-lsvramsgoff & RW sysctl) */
    for (int pid = 0; pid <= LS_HW_PROCID_MAX; pid++) {
        d->hw_pid_vm[pid]        = -1;
        d->hw_pid_fence[pid]     = 0;
        d->hw_pid_fence_gce[pid] = 0;
        d->hw_pid_vpu_pins[pid]  = 0;
        d->hw_pid_lru[pid]       = 0;
    }
    return d;
}

void ls_render_destroy(ls_render_dev *d) {
    if (!d) return;
    if (d->pt_free_pages) {
        g_core_ops.zfree(d->pt_free_pages);
        d->pt_free_pages = NULL;
    }
    if (d->pt_l2_buckets) {
        g_core_ops.zfree(d->pt_l2_buckets);
        d->pt_l2_buckets = NULL;
    }
    if (d->pt_l2) {
        g_core_ops.zfree(d->pt_l2);
        d->pt_l2 = NULL;
    }
    if (d->shared_surf_buckets) {
        g_core_ops.zfree(d->shared_surf_buckets);
        d->shared_surf_buckets = NULL;
    }
    if (d->shared_surfs) {
        for (uint32_t k = 0u; k < LS_MAX_SHARED_SURFS; k++) {
            if (d->shared_surfs[k].vram_extents) {
                g_core_ops.zfree(d->shared_surfs[k].vram_extents);
                d->shared_surfs[k].vram_extents = NULL;
            }
        }
        g_core_ops.zfree(d->shared_surfs);
        d->shared_surfs = NULL;
    }
    if (d->kcmd_slot_fence) {
        g_core_ops.zfree(d->kcmd_slot_fence);
        d->kcmd_slot_fence = NULL;
    }
    if (d->syncobj_buckets) {
        g_core_ops.zfree(d->syncobj_buckets);
        d->syncobj_buckets = NULL;
    }
    if (d->syncobjs) {
        g_core_ops.zfree(d->syncobjs);
        d->syncobjs = NULL;
    }
    if (d->cf_spans) {
        g_core_ops.zfree(d->cf_spans);
        d->cf_spans = NULL;
    }
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        if (d->vms[i].bos) {
            for (uint32_t j = 0; j < d->vms[i].bo_cap; j++) {
                if (d->vms[i].bos[j].vram_extents) {
                    g_core_ops.zfree(d->vms[i].bos[j].vram_extents);
                    d->vms[i].bos[j].vram_extents  = NULL;
                    d->vms[i].bos[j].vram_nextents = 0u;
                }
                if (d->vms[i].bos[j].used && d->vms[i].bos[j].is_sysmem &&
                    d->vms[i].bos[j].sys_handle && d->env.sysmem_free_fn) {
                    d->env.sysmem_free_fn(d->vms[i].bos[j].sys_handle);
                }
                if (d->vms[i].bos[j].used && d->vms[i].bos[j].is_evicted &&
                    d->vms[i].bos[j].evict_sys_handle && d->env.sysmem_free_fn) {
                    d->env.sysmem_free_fn(d->vms[i].bos[j].evict_sys_handle);
                }
            }
            g_core_ops.zfree(d->vms[i].bos);
            d->vms[i].bos = NULL;
            d->vms[i].bo_cap = 0;
            d->vms[i].bo_count = 0;
        }
        if (d->vms[i].va_spans) {
            g_core_ops.zfree(d->vms[i].va_spans);
            d->vms[i].va_spans = NULL;
        }
        if (d->vms[i].va64_spans) {
            g_core_ops.zfree(d->vms[i].va64_spans);
            d->vms[i].va64_spans = NULL;
        }
    }
    if (d->gce_blt_tmpl) {
        g_core_ops.zfree(d->gce_blt_tmpl);
        d->gce_blt_tmpl = NULL;
    }
    if (d->cmd_tmpl) ls_gf_deinit_cmd_template(&d->cmd_tmpl);
    g_core_ops.zfree(d);
}

int ls_render_alloc_vram_fixed(ls_render_dev *d, uint64_t size, uint64_t align,
                               uint64_t *vram_off_out, uint64_t *bypass_va_out) {
    if (!d || !vram_off_out) return -EINVAL;
    uint64_t off = 0;
    int rc = vram_alloc(d, size, align ? align : 65536ULL, &off);
    if (rc != 0) return rc;
    *vram_off_out = off;
    if (bypass_va_out) *bypass_va_out = d->bypass_start + off;
    return 0;
}

int ls_render_get_owner_vm_mmu(ls_render_dev *d, uint64_t owner_id,
                               int *proc_id_out, uint32_t *l0_off_shr9_out) {
    if (!d || !proc_id_out || !l0_off_shr9_out) return -EINVAL;
    uint8_t vm_idx = 0;
    ls_vm *vm = vm_get_or_alloc(d, owner_id, &vm_idx);
    if (!vm) return -ENOMEM;
    int pid = vm_acquire_hw_procid(d, vm, vm_idx);
    if (pid < 0) return pid;
    *proc_id_out     = pid;
    *l0_off_shr9_out = (uint32_t)(vm->pt_l0_vram_off >> 9);
    return 0;
}

int ls_render_vpu_pin_vm_mmu(ls_render_dev *d, uint64_t owner_id,
                             int *proc_id_out, uint32_t *l0_off_shr9_out) {
    if (!d || !proc_id_out || !l0_off_shr9_out) return -EINVAL;
    uint8_t vm_idx = 0;
    ls_vm *vm = vm_get_or_alloc(d, owner_id, &vm_idx);
    if (!vm) return -ENOMEM;
    if (vm->evicted_bo_count > 0u) {
        int rrc = restore_vm_evicted_bos_locked(d, vm, vm_idx);
        if (rrc != 0) return rrc;
    }
    int pid = vm_acquire_hw_procid(d, vm, vm_idx);
    if (pid < 0) return pid;
    d->hw_pid_vpu_pins[pid]++;
    *proc_id_out     = pid;
    *l0_off_shr9_out = (uint32_t)(vm->pt_l0_vram_off >> 9);
    return 0;
}

void ls_render_vpu_unpin_procid(ls_render_dev *d, int proc_id) {
    if (!d || proc_id < 1 || proc_id > LS_HW_PROCID_MAX) return;
    if (d->hw_pid_vpu_pins[proc_id] > 0u) {
        d->hw_pid_vpu_pins[proc_id]--;
    }
}

int ls_render_hw_init(ls_render_dev *d) {
    if (!d || d->hw_inited) return 0;

    /* 1. Allocate fixed internal kernel pages from dedicated PT arena [128..160 MiB) */
    if (pt_arena_alloc(d, LS_RING_SIZE, 65536ULL,     &d->ring0_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_PAGE_SIZE, LS_PAGE_SIZE, &d->fence_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_PAGE_SIZE, LS_PAGE_SIZE, &d->dummy_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_KCMD_SIZE, LS_PAGE_SIZE, &d->kcmd_vram_off)  != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_PAGE_SIZE, LS_PAGE_SIZE, &d->blit_cmd_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_RING_SIZE, 65536ULL,     &d->ring1_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_PAGE_SIZE, LS_PAGE_SIZE, &d->gce_fence_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_GCE_CMD_SIZE, LS_PAGE_SIZE, &d->gce_cmd_vram_off) != 0) return -ENOMEM;
    if (pt_arena_alloc(d, LS_PAGE_SIZE, LS_PAGE_SIZE, &d->probe_vram_off)      != 0) return -ENOMEM;

    memset(d->env.vram_cpu_base + d->ring0_vram_off, 0, LS_RING_SIZE);
    memset(d->env.vram_cpu_base + d->fence_vram_off, 0, LS_PAGE_SIZE);
    memset(d->env.vram_cpu_base + d->dummy_vram_off, 0, LS_PAGE_SIZE);
    memset(d->env.vram_cpu_base + d->kcmd_vram_off,  0, LS_KCMD_SIZE);
    memset(d->env.vram_cpu_base + d->blit_cmd_vram_off, 0, LS_PAGE_SIZE);
    memset(d->env.vram_cpu_base + d->ring1_vram_off, 0, LS_RING_SIZE);
    memset(d->env.vram_cpu_base + d->gce_fence_vram_off, 0, LS_PAGE_SIZE);
    memset(d->env.vram_cpu_base + d->gce_cmd_vram_off, 0, LS_GCE_CMD_SIZE);
    memset(d->env.vram_cpu_base + d->probe_vram_off, 0, LS_PAGE_SIZE);

    d->ring0_bypass_va     = d->bypass_start + d->ring0_vram_off;
    d->fence_bypass_va     = d->bypass_start + d->fence_vram_off;
    d->dummy_bypass_va     = d->bypass_start + d->dummy_vram_off;
    d->kcmd_bypass_va      = d->bypass_start + d->kcmd_vram_off;
    d->blit_cmd_bypass_va  = d->bypass_start + d->blit_cmd_vram_off;
    d->ring1_bypass_va     = d->bypass_start + d->ring1_vram_off;
    d->gce_fence_bypass_va = d->bypass_start + d->gce_fence_vram_off;
    d->gce_cmd_bypass_va   = d->bypass_start + d->gce_cmd_vram_off;
    d->probe_bypass_va     = d->bypass_start + d->probe_vram_off;

    /* 2. Build 100-byte RB command template (cmds.dis:0x3d0) + 88-byte GCE blit template (cmds.dis:0x6f0) */
    ls_gf_init_cmd_template(&d->cmd_tmpl, d->env.slc_mask ? d->env.slc_mask : 0x00FFFFFFu);
    if (!d->cmd_tmpl) return -ENOMEM;
    d->gce_blt_tmpl = g_core_ops.zalloc(ls_gf_hw_get_gce_cmd_size(LS_GF_GCE_BLT_CMDS));
    if (!d->gce_blt_tmpl) return -ENOMEM;
    ls_gf_hw_init_gce_blt_cmds(&d->gce_blt_tmpl);

    /* 3. MHB + PCIe memory controller init (lisuan_gem.c:1710, lisuan_device.c:450-459,607,635-643,673-674)
     *    CRITICAL: cl_base MUST match Linux gf.ko bottom dom_invisual_vram CF pool (0x10000000 >> 17 = 0x00800),
     *    NEVER 0 (collides with [0..32 MiB) live EFI GOP) and NEVER high-VRAM 0x17240 (wraps into 0x01f08e400). */
    if (d->env.init_mhb_pci) {
        ls_gf_hw_mhb_init(d->env.mmio_base,
                          (uint32_t)(d->env.total_vram_size >> 20),
                          d->cf_cl_base, d->cf_cl_size,
                          d->env.mhu_disable_mask,
                          (int)(d->env.mhb_num ? d->env.mhb_num : 6),
                          false);
        ls_gf_map_cf_buffer(d->env.mmio_base); /* lisuan_drv.c:482: enable MHB CF map bit31 at boot */
        ls_gf_pci_mem_config_init(d->env.mmio_base, d->cg_enabled != 0, false);
    }

    /* 4. Program bypass window & VF0 FB limit (lisuan_vm.c:843-855) — ZERO display touches! */
    ls_gf_set_mmu_bypass_begin(d->env.mmio_base, (uint32_t)(d->bypass_start >> 20));
    ls_gf_set_mmu_bypass_end(d->env.mmio_base, (uint32_t)((d->bypass_end >> 20) - 1ULL));
    ls_gf_mmu_bypass_inv(d->env.mmio_base);
    ls_gf_set_mhb_fb_vf(d->env.mmio_base, 0, (uint32_t)(d->env.total_vram_size >> 20));

    /* 4. Initialize GFX Ring0 & GCE Copy Ring1 hardware registers (gf_ringbuffer.c:249) */
    ls_gf_init_rb_hw(0, d->env.mmio_base, false,
                     d->ring0_bypass_va >> LS_PAGE_SHIFT, LS_RING_SIZE,
                     &d->ring0_mmio_start, &d->ring0_mmio_size,
                     &d->ring0_mmio_head, &d->ring0_mmio_tail);

    ls_gf_init_rb_hw(1, d->env.mmio_base, false,
                     d->ring1_bypass_va >> LS_PAGE_SHIFT, LS_RING_SIZE,
                     &d->ring1_mmio_start, &d->ring1_mmio_size,
                     &d->ring1_mmio_head, &d->ring1_mmio_tail);
    d->gce_inited = 1;

    /* 5. Emit initial GPU state packet into Ring0 ONLY padded to 48 dwords = 192 B (gf_ringbuffer.c:318-333, lisuan_ring.c:262) */
    uint32_t init_buf[48];
    memset(init_buf, 0, sizeof init_buf);
    uint32_t *ip = init_buf;
    ls_gf_hw_get_init_gpu_state_cmds(&ip, d->cmd_tmpl, false, false);
    ring0_push_bytes(d, (const uint8_t *)init_buf, (uint32_t)sizeof(init_buf));

    d->hw_inited = 1;
    return 0;
}

/* ---- GF_* ioctl dispatcher ---- */
int ls_render_gf_ioctl(ls_render_dev *d, uint32_t cmd_idx, void *data) {
    if (!d) return -EINVAL;
    switch (cmd_idx) {
    case LS_GF_QUERY_CARD_INFO:
        memcpy(data, &d->env.card_info, sizeof(struct ls_adapter_info));
        return 0;

    case LS_GF_GEM_CREATE: {
        ls_gem_create_uapi *ci = (ls_gem_create_uapi *)data;
        d->pending_cf_fence     = 0ULL;
        d->pending_cf_fence_off = 0ULL;
        if (ci->sizeInByte > (64ULL << 30) || ci->align > (1ULL << 30)) return -ENOMEM;
        uint32_t dom0 = ci->preferredDomain & 0x1fu;
        /* dom_visual_vram=1 -> BAR0 (0), dom_invisual_vram=2 -> high VRAM (2), dom_system=3/4 -> sysmem (1).
         * Note: preferredDomain packs 6-bit fallback domains (e.g. 0x42 = dom0:2, dom1:1); never force 0x40 into BAR0! */
        int want_dom = (dom0 == 3u || dom0 == 4u) ? 1 : (dom0 == 2u ? 2 : 0);
        uint64_t bo_size  = ci->sizeInByte;
        uint64_t bo_align = ci->align;
        /* lisuan_gem.c:225-234: align & size-round VRAM BOs to 64 KiB for compressed BOs and
         * (>= 64 KiB) local huge-page candidates; keep < 64 KiB BOs at 4 KiB to avoid wasting 256 MiB BAR0.
         * 1.3.50: Also round SysMem BOs up to 64 KiB when caller requests >= 64 KiB alignment and
         * size >= 64 KiB (e.g. VC9000D reference frames redirected from dom_invisual_vram to SysMem),
         * so the entire 64 KiB-aligned GPUVA slot has backed L2 PTEs and tile/burst reads near
         * non-64K-aligned tails cannot trigger MHB L2 page faults. */
        if (want_dom != 1 && (ci->compressFormat != 0u || (d->huge_page_enabled && bo_size >= LS_HUGE_PAGE_SIZE))) {
            if (bo_align < LS_HUGE_PAGE_SIZE) bo_align = LS_HUGE_PAGE_SIZE;
            bo_size = align_up(bo_size ? bo_size : LS_HUGE_PAGE_SIZE, LS_HUGE_PAGE_SIZE);
        } else if (want_dom == 1 && bo_align >= LS_HUGE_PAGE_SIZE && bo_size >= LS_HUGE_PAGE_SIZE) {
            bo_size = align_up(bo_size, LS_HUGE_PAGE_SIZE);
        }
        ls_bo *b = alloc_bo_slot(d, bo_size, bo_align, 0, want_dom);
        if (!b) return -ENOMEM;
        b->is_tiled = ci->is_tiled ? 1u : 0u;
        {
            uint64_t req_a = bo_align;
            if (!b->is_sysmem) {
                if (req_a < LS_HUGE_PAGE_SIZE) req_a = LS_HUGE_PAGE_SIZE;
            } else {
                if (req_a < LS_PAGE_SIZE) req_a = LS_PAGE_SIZE;
            }
            uint32_t va_a = (uint32_t)LS_PAGE_SIZE;
            while (va_a < (2u << 20) && (uint64_t)va_a < req_a) va_a <<= 1u;
            b->va_align = va_a;
        }
        /* Hardware DCC/CF cell allocation + Ring1 auto_clear (lisuan_gem.c:247-266, lisuan_vm.c:673-700) */
        if (d->cf_enabled && !b->is_sysmem && ci->compressFormat != 0u &&
            d->cf_spans && d->cf_slot_num > 0u && d->cf_cell_size > 0u) {
            uint64_t unit = (uint64_t)d->cf_cell_size << LS_CF_COMPRESS_SHIFT;
            uint64_t cells64 = align_up(b->size, unit) / unit;
            if (cells64 == 0ULL) cells64 = 1ULL;
            if (cells64 <= (uint64_t)d->cf_slot_num) {
                uint32_t cell_start = 0u;
                uint32_t cells = (uint32_t)cells64;
                if (cf_pool_alloc(d, cells, &cell_start) == 0) {
                    uint64_t cf_fence = 0ULL, cf_foff = 0ULL;
                    if (ring1_submit_cf_auto_clear(d, cell_start, cells, &cf_fence, &cf_foff) == 0) {
                        b->compress_fmt         = ci->compressFormat;
                        b->cf_cell_start        = cell_start;
                        b->cf_cell_count        = cells;
                        b->cf_has_node          = 1u;
                        d->cf_allocs++;
                        d->cf_active++;
                        d->pending_cf_fence     = cf_fence;
                        d->pending_cf_fence_off = cf_foff;
                        {
                            uint32_t mhb = d->env.mhb_num ? d->env.mhb_num : 6u;
                            uint64_t l_start = (uint64_t)cell_start * (uint64_t)d->cf_cell_size;
                            uint64_t l_bytes = (uint64_t)cells * (uint64_t)d->cf_cell_size;
                            uint64_t s_dpa   = gf_calc_cl_dpa(l_start, mhb);
                            uint64_t e_dpa   = gf_calc_cl_dpa(l_start + l_bytes, mhb);
                            ls_cf_trace_entry *tr = &d->cf_trace[d->cf_trace_seq & (LS_CF_TRACE_CAP - 1u)];
                            memset(tr, 0, sizeof(*tr));
                            tr->bo_vram_off  = b->vram_off;
                            tr->bo_size      = b->size;
                            tr->s_dpa        = s_dpa;
                            tr->e_dpa        = e_dpa;
                            tr->fill_len     = (e_dpa > s_dpa) ? (e_dpa - s_dpa) : l_bytes;
                            tr->cf_fence     = cf_fence;
                            tr->pid          = d->cur_bsd_pid;
                            tr->bo_handle    = b->handle;
                            tr->compress_fmt = b->compress_fmt;
                            tr->cell_start   = cell_start;
                            tr->cell_count   = cells;
                            tr->valid        = 1u;
                            d->cf_trace_seq++;
                        }
                    } else {
                        cf_pool_free(d, cell_start, cells);
                        d->cf_fails++;
                    }
                } else {
                    d->cf_fails++;
                }
            } else {
                d->cf_fails++;
            }
        }
        ci->buffer = b->handle;
        return 0;
    }

    case LS_GF_GEM_MAP_VA: {
        ls_gem_map_gpuva_uapi *mi = (ls_gem_map_gpuva_uapi *)data;
        ls_bo *b = find_bo(d, mi->buffer);
        if (!b) return -ENOENT;
        /* lisuan_gem.c:462-483: remapping an already-mapped BO returns existing GPUVA */
        if (b->gpu_va) {
            mi->gpu_va = b->gpu_va;
            return 0;
        }
        uint8_t vm_idx = 0;
        ls_vm *vm = vm_get_or_alloc(d, d->cur_owner_id, &vm_idx);
        if (!vm) return -ENOMEM;
        if (b->is_evicted) {
            int rrc = restore_bo_from_sysmem_locked(d, vm, vm_idx, b);
            if (rrc != 0) return rrc;
        }

        /* 1.3.55 (lisuan_gem.c:225-234): keep VRAM BOs and >=64K-aligned SysMem BOs (e.g. VPU ref frames)
         * at >=64 KiB GPUVA alignment, while packing small 4 KiB-aligned SysMem BOs at 4 KiB in LS_VA4K_BASE
         * so ~1,000 small per-VM host buffers do not bloat L2 page tables by up to 16x.
         * Use segregated pure-64K VA arena [LS_VA64K_BASE..+64GiB) for eligible VRAM BOs (MEM_TYPE_64KB),
         * keeping 4K BOs strictly in [LS_VA4K_BASE..+64GiB) so L1 PDEs never mix 4K & 64K. */
        uint64_t va_align = (b->va_align >= LS_PAGE_SIZE) ? (uint64_t)b->va_align
                          : (b->is_sysmem ? LS_PAGE_SIZE : LS_HUGE_PAGE_SIZE);
        uint64_t va = 0;
        int from_pool = 0; /* 0 = bump next_gpuva, 1 = 4K va_spans, 2 = 64K va64_spans */
        int use_64k   = 0;
        int can_64k   = (d->huge_page_enabled && !b->is_sysmem && !b->is_bypass &&
                         b->size >= LS_HUGE_PAGE_SIZE &&
                         (b->vram_off & (LS_HUGE_PAGE_SIZE - 1ULL)) == 0ULL &&
                         (b->size & (LS_HUGE_PAGE_SIZE - 1ULL)) == 0ULL &&
                         mi->min_addr_hint < LS_VA4K_BASE);
        uint64_t alloc_align = can_64k
                             ? ((va_align > LS_HUGE_PAGE_SIZE) ? va_align : LS_HUGE_PAGE_SIZE)
                             : va_align;
        uint64_t sz = align_up(b->size, alloc_align);
        if (can_64k && va64_alloc_vm(vm, sz, alloc_align, &va) == 0) {
            from_pool = 2;
            use_64k   = 1;
        } else {
            uint64_t a4k = va_align;
            sz = align_up(b->size, a4k);
            if (mi->min_addr_hint < LS_VA4K_BASE && va_alloc_vm(vm, sz, a4k, &va) == 0) {
                from_pool = 1;
            } else {
                va = mi->min_addr_hint ? align_up(mi->min_addr_hint, a4k) : align_up(vm->next_gpuva, a4k);
                if (va < vm->next_gpuva) va = align_up(vm->next_gpuva, a4k);
                vm->next_gpuva = align_up(va + sz, a4k);
            }
        }

        uint64_t map_bytes = use_64k ? b->size : align_up(b->size, LS_PAGE_SIZE);
        int rc = pt_map_bo_range(d, vm, vm_idx, va, b, map_bytes, use_64k, 0);
        if (rc != 0) {
            if (from_pool == 2) va64_free_vm(vm, va, sz);
            else if (from_pool == 1) va_free_vm(vm, va, sz);
            return rc;
        }
        b->gpu_va       = va;
        b->mapped_size  = sz;
        b->va_from_pool = from_pool;
        b->mapped_64k   = use_64k ? 1u : 0u;
        b->vm_idx       = vm_idx;
        if (use_64k) {
            d->huge_bos++;
            d->huge_active++;
        }
        if (b->cf_has_node && d->env.vram_cpu_base) {
            uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
            uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
            uint16_t l2 = use_64k ? (uint16_t)((va >> LS_HUGE_PAGE_SHIFT) & 0x3fu)
                                  : (uint16_t)((va >> LS_PAGE_SHIFT) & 0x3ffu);
            uint32_t e0 = vram_u32_ptr(d, vm->pt_l0_vram_off)[l0];
            uint32_t e1 = (e0 & 1u) ? vram_u32_ptr(d, (uint64_t)(e0 >> 6) << LS_PAGE_SHIFT)[l1] : 0u;
            uint32_t e2 = (e1 & 1u) ? vram_u32_ptr(d, (uint64_t)(e1 >> 6) << LS_PAGE_SHIFT)[l2] : 0u;
            for (int ti = 0; ti < LS_CF_TRACE_CAP; ti++) {
                ls_cf_trace_entry *tr = &d->cf_trace[ti];
                if (tr->valid && tr->bo_handle == b->handle &&
                    tr->bo_vram_off == b->vram_off && tr->pid == d->cur_bsd_pid) {
                    tr->gpu_va = va;
                    tr->pte_l0 = e0;
                    tr->pte_l1 = e1;
                    tr->pte_l2 = e2;
                    break;
                }
            }
        }
        mi->gpu_va      = va;
        return 0;
    }

    case LS_GF_GEM_FREE_VA: {
        ls_gem_free_gpuva_uapi *fi = (ls_gem_free_gpuva_uapi *)data;
        ls_bo *b = find_bo(d, fi->map_buffer);
        if (b && b->gpu_va && b->mapped_size && b->vm_idx < LS_MAX_VMS && d->vms[b->vm_idx].used) {
            ls_vm *vm = &d->vms[b->vm_idx];
            if (!b->is_evicted) {
                uint64_t unmap_bytes = b->mapped_64k ? b->size : align_up(b->size, LS_PAGE_SIZE);
                pt_map_bo_range(d, vm, b->vm_idx, b->gpu_va, b, unmap_bytes, b->mapped_64k ? 1 : 0, 1);
                if (b->mapped_64k && d->huge_active > 0u) d->huge_active--;
            }
            if (b->va_from_pool == 2) va64_free_vm(vm, b->gpu_va, b->mapped_size);
            else if (b->va_from_pool == 1) va_free_vm(vm, b->gpu_va, b->mapped_size);
            b->gpu_va       = 0;
            b->mapped_size  = 0;
            b->va_from_pool = 0;
            b->mapped_64k   = 0;
        }
        return 0;
    }

    case LS_GF_GEM_MAKE_RESIDENT:
        return 0; /* vram_only=1: all BOs are already resident in BAR0 VRAM */

    case LS_GF_GEM_MAP_OFFSET: {
        ls_gem_map_offset_uapi *mo = (ls_gem_map_offset_uapi *)data;
        ls_bo *b = find_bo(d, mo->buffer);
        if (!b) return -ENOENT;
        /* Cookie encodes BO handle + 1-page-aligned offset */
        mo->offset = ((uint64_t)b->handle << 32);
        return 0;
    }

    case LS_GF_CTX_ALLOC: {
        ls_ctx_alloc_uapi *ca = (ls_ctx_alloc_uapi *)data;
        for (uint32_t i = 0; i < LS_MAX_CTXS; i++) {
            if (!d->ctxs[i].used) {
                d->ctxs[i].used = 1;
                d->ctxs[i].handle = d->next_ctx_handle++;
                d->ctxs[i].owner_id = d->cur_owner_id;
                d->ctxs[i].rb_index = ca->ring_buffer;
                ca->context = d->ctxs[i].handle;
                return 0;
            }
        }
        return -ENOMEM;
    }

    case LS_GF_CTX_FREE: {
        ls_ctx_free_uapi *cf = (ls_ctx_free_uapi *)data;
        for (uint32_t i = 0; i < LS_MAX_CTXS; i++) {
            if (d->ctxs[i].used && d->ctxs[i].handle == cf->context) d->ctxs[i].used = 0;
        }
        return 0;
    }

    case LS_GF_SYNC_CREATE: {
        ls_sync_create_uapi *sc = (ls_sync_create_uapi *)data;
        ls_bo *b = alloc_bo_slot(d, LS_PAGE_SIZE, LS_PAGE_SIZE, 1, 0);
        if (!b) return -ENOMEM;
        uint32_t sh = d->next_sync_handle++;
        if (sh == 0u) sh = d->next_sync_handle++;
        int16_t slot = sync_alloc_insert(d, sh);
        if (slot < 0) {
            ls_render_gem_close(d, b->handle);
            return -ENOMEM;
        }
        ls_sync *sy = &d->syncs[slot];
        sy->owner_id          = d->cur_owner_id;
        sy->bo_handle         = b->handle;
        sy->vram_off          = b->vram_off;
        sy->bypass_va         = b->gpu_va;
        sy->rb_index          = sc->ring_buffer;
        sy->last_signaled_val = 0;
        sc->sync_object_handle = sy->handle;
        sc->buffer_handle      = b->handle;
        sc->gpu_va             = b->gpu_va;
        sc->virtual_address    = 0;
        return 0;
    }

    case LS_GF_SYNC_SIGNAL: {
        ls_sync_signal_uapi *si = (ls_sync_signal_uapi *)data;
        if (ls_render_is_owner_banned(d, d->cur_owner_id)) {
            d->banned_cs_rejects++;
            return -EIO;
        }
        int16_t slot = sync_find_slot(d, si->sync_object_handle);
        if (slot < 0) return -ENOENT;
        ls_sync *sy = &d->syncs[slot];
        /* Emit 20-byte monitor-fence write packet into 64 KiB kcmd ring (2048 x 32 B slots)
         * with per-slot Ring0 retirement check (lisuan_ring.c:72, lisuan_sync.c:248-291). */
        uint32_t cur = d->kcmd_cursor;
        if (cur + LS_KCMD_SLOT_SIZE > LS_KCMD_SIZE) cur = 0u;
        uint32_t kslot = cur / LS_KCMD_SLOT_SIZE;
        if (d->kcmd_slot_fence && d->kcmd_slot_fence[kslot] > 0ULL) {
            uint64_t hw_f = ls_hw_fence_now(d);
            if (hw_f < d->kcmd_slot_fence[kslot]) {
                d->kcmd_wait_hits++;
                d->pending_wait_fence  = d->kcmd_slot_fence[kslot];
                d->pending_wait_is_gce = 0u;
                return -EAGAIN;
            }
        }
        uint8_t *kptr = d->env.vram_cpu_base + d->kcmd_vram_off + cur;
        uint8_t *kp = kptr;
        ls_gf_hw_get_job_run_fence_cmds(&kp, true, sy->bypass_va, si->fence_value,
                                        d->cmd_tmpl, LS_GF_CMD_TYPE_GFX);
        ls_dma_info_uapi dma;
        memset(&dma, 0, sizeof dma);
        dma.dma_gpu_va = d->kcmd_bypass_va + cur;
        dma.dma_size_in_byte = 20;
        dma.idb_type = 0;
        dma.idb1_index = (uint32_t)-1;
        uint8_t vm_idx = 0;
        ls_vm *vm = vm_get_or_alloc(d, d->cur_owner_id, &vm_idx);
        if (!vm) return -ENOMEM;
        int rc = ring0_submit_dmas_ex(d, vm, vm_idx, &dma, 1, vm->owner_id, LS_GPU_JOB_SYNC, 64u);
        if (rc != 0) return rc;
        if (si->fence_value > sy->last_signaled_val) sy->last_signaled_val = si->fence_value;
        if (d->kcmd_slot_fence) d->kcmd_slot_fence[kslot] = d->last_fence;
        d->kcmd_cursor = (cur + LS_KCMD_SLOT_SIZE >= LS_KCMD_SIZE) ? 0u : (cur + LS_KCMD_SLOT_SIZE);
        return 0;
    }

    case LS_GF_SYNC_WAIT: {
        ls_sync_signal_uapi *wi = (ls_sync_signal_uapi *)data;
        int16_t slot = sync_find_slot(d, wi->sync_object_handle);
        if (slot < 0) return -ENOENT;
        ls_sync *sy = &d->syncs[slot];
        volatile uint64_t *fv = (volatile uint64_t *)(d->env.vram_cpu_base + sy->vram_off);
        for (uint32_t tries = 0; tries < 50000; tries++) {
            if (*fv >= wi->fence_value) return 0;
            if (d->env.udelay_fn) d->env.udelay_fn(100);
            else break; /* offline harness without GPU hardware */
        }
        return (*fv >= wi->fence_value) ? 0 : -ETIMEDOUT;
    }

    case LS_GF_SYNC_DESTROY: {
        ls_sync_destroy_uapi *sd = (ls_sync_destroy_uapi *)data;
        int16_t slot = sync_find_slot(d, sd->sync_object_handle);
        if (slot >= 0) {
            uint32_t bh = d->syncs[slot].bo_handle;
            sync_unlink_and_free(d, slot);
            ls_render_gem_close(d, bh);
        }
        return 0;
    }

    case LS_GF_CS: {
        ls_submit_cmd_uapi *cs = (ls_submit_cmd_uapi *)data;
        uint32_t sig_cnt = cs->signal_objects.syncobj_count;
        if (cs->dma_count > LS_MAX_DMA_PER_CS) return -EINVAL;
        if (sig_cnt > LS_MAX_CS_SYNCOBJS) return -EINVAL;
        if (ls_render_is_owner_banned(d, d->cur_owner_id)) {
            d->banned_cs_rejects++;
            return -EIO;
        }
        if (cs->dma_count == 0u && sig_cnt == 0u) return 0;

        uint32_t sig_h_stack[16];
        uint64_t sig_p_stack[16];
        ls_dma_info_uapi dmas_stack[16];
        uint32_t *sig_handles = sig_h_stack;
        uint64_t *sig_points  = sig_p_stack;
        ls_dma_info_uapi *dmas = dmas_stack;
        int rc = 0;

        if (sig_cnt > 0u) {
            if (!cs->signal_objects.syncobj) { rc = -EINVAL; goto cs_done; }
            if (sig_cnt > 16u) {
                sig_handles = (uint32_t *)g_core_ops.zalloc((size_t)sig_cnt * sizeof(uint32_t));
                sig_points  = (uint64_t *)g_core_ops.zalloc((size_t)sig_cnt * sizeof(uint64_t));
                if (!sig_handles || !sig_points) { rc = -ENOMEM; goto cs_done; }
            }
            size_t hbytes = (size_t)sig_cnt * sizeof(uint32_t);
            if (d->env.copyin_fn) {
                if (d->env.copyin_fn(cs->signal_objects.syncobj, sig_handles, hbytes) != 0) { rc = -EFAULT; goto cs_done; }
            } else {
                memcpy(sig_handles, (const void *)(uintptr_t)cs->signal_objects.syncobj, hbytes);
            }
            if (cs->signal_objects.points) {
                size_t pbytes = (size_t)sig_cnt * sizeof(uint64_t);
                if (d->env.copyin_fn) {
                    if (d->env.copyin_fn(cs->signal_objects.points, sig_points, pbytes) != 0) { rc = -EFAULT; goto cs_done; }
                } else {
                    memcpy(sig_points, (const void *)(uintptr_t)cs->signal_objects.points, pbytes);
                }
            } else {
                memset(sig_points, 0, (size_t)sig_cnt * sizeof(uint64_t));
            }
        }

        if (cs->dma_count > 0u) {
            if (!cs->dma_info) { rc = -EINVAL; goto cs_done; }
            if (cs->dma_count > 16u) {
                dmas = (ls_dma_info_uapi *)g_core_ops.zalloc((size_t)cs->dma_count * sizeof(ls_dma_info_uapi));
                if (!dmas) { rc = -ENOMEM; goto cs_done; }
            }
            size_t bytes = (size_t)cs->dma_count * sizeof(ls_dma_info_uapi);
            if (d->env.copyin_fn) {
                if (d->env.copyin_fn(cs->dma_info, dmas, bytes) != 0) { rc = -EFAULT; goto cs_done; }
            } else {
                memcpy(dmas, (const void *)(uintptr_t)cs->dma_info, bytes);
            }
            uint8_t vm_idx = 0;
            ls_vm *vm = vm_get_or_alloc(d, d->cur_owner_id, &vm_idx);
            if (!vm) { rc = -ENOMEM; goto cs_done; }
            /* 1.3.65 Atomic opt-in post-reset/S3 epoch gate:
             * Clients setting LS_CS_FLAG_EPOCH_OPTIN must carry LS_CS_FLAG_EPOCH_ACK on their
             * first submit after boot, GPU soft-reset, or S3 resume. Stale submits racing a reset
             * (or waking from lsdrm.cpp backpressure sleep across a reset) are rejected with
             * -ESTALE so Ring0 never receives a normal 3D frame on uninitialized hardware.
             * Legacy clients (dma_flag == 0) never opt in and keep identical behavior. */
            if (cs->dma_flag & LS_CS_FLAG_EPOCH_OPTIN) {
                vm->epoch_guard_optin = 1u;
            }
            int epoch_ack_pending = 0;
            if (vm->epoch_guard_optin && (vm->reset_epoch_needed || !d->chip_epoch_inited)) {
                if ((cs->dma_flag & LS_CS_FLAG_EPOCH_ACK) == 0u) {
                    d->epoch_stales++;
                    rc = -ESTALE;
                    goto cs_done;
                }
                epoch_ack_pending = 1;
            }
            if (vm->evicted_bo_count > 0u) {
                rc = restore_vm_evicted_bos_locked(d, vm, vm_idx);
                if (rc != 0) goto cs_done;
            }
            rc = ring0_submit_dmas(d, vm, vm_idx, dmas, cs->dma_count);
            if (rc != 0) goto cs_done;
            if (epoch_ack_pending) {
                vm->reset_epoch_needed = 0u;
                d->chip_epoch_inited   = 1u;
            }
        }

        if (sig_cnt > 0u) {
            /* Bind signal_objects (lisuan_context.c:226, lisuan_sync.c:558-616) to Ring0 fence.
             * Also handles dma_count==0 fence-only vkQueueSubmit cleanly against prior Ring0 FIFO. */
            syncobj_bind_signal_batch(d, d->cur_owner_id, sig_handles, sig_points, sig_cnt, d->last_fence);
        }

    cs_done:
        if (dmas && dmas != dmas_stack) g_core_ops.zfree(dmas);
        if (sig_points && sig_points != sig_p_stack) g_core_ops.zfree(sig_points);
        if (sig_handles && sig_handles != sig_h_stack) g_core_ops.zfree(sig_handles);
        return rc;
    }

    case LS_GF_RESERVE_GPUVA: {
        ls_reserve_gpuva_uapi *rv = (ls_reserve_gpuva_uapi *)data;
        ls_vm *vm = vm_get_or_alloc(d, d->cur_owner_id, NULL);
        if (!vm) return -ENOMEM;
        uint64_t sz = align_up(rv->size_in_bytes ? rv->size_in_bytes : LS_PAGE_SIZE, 65536ULL);
        uint64_t va = rv->base ? rv->base : (rv->min > vm->next_gpuva ? align_up(rv->min, 65536ULL) : vm->next_gpuva);
        if (!rv->base) vm->next_gpuva = align_up(va + sz, 65536ULL);
        rv->virtual_address = va;
        rv->paging_fence_value = 1;
        return 0;
    }

    case LS_GF_QUERY_VRAM_INFO: {
        ls_query_vram_uapi *vi = (ls_query_vram_uapi *)data;
        vi->current_usage = d->vram_used + d->invis_vram_used;
        uint64_t vis_avail = (d->env.visual_vram_size > d->pt_arena_end)
                           ? (d->env.visual_vram_size - d->pt_arena_end) : 0;
        vi->budget = d->invis_vram_size + vis_avail;
        return 0;
    }

    case LS_GF_QUERY_CLOCK_CALIBRATION: {
        uint64_t *p = (uint64_t *)data;
        uint32_t hi = 0, lo = 0;
        ls_gf_get_time_stamp(d->env.mmio_base, &hi, &lo);
        p[1] = ((uint64_t)hi << 32) | lo;
        uint64_t now = d->env.now_ns_fn ? d->env.now_ns_fn() : 0;
        p[2] = now;
        p[3] = now;
        return 0;
    }

    case LS_GF_GET_CELLINDEX: {
        /* lisuan_gem.c:807-880 + lisuan_drm.h:235-241 + libvulkan_gf.so:0x1794d8..0x179511 */
        typedef struct { uint32_t buffer, cellindex, should_map, pad; uint64_t umd_cpu_va; } ls_get_cell_uapi;
        ls_get_cell_uapi *ci = (ls_get_cell_uapi *)data;
        ls_bo *b = find_bo(d, ci->buffer);
        if (!b) return -ENOENT;
        if (b->cf_has_node && b->compress_fmt != 0u) {
            ci->cellindex = b->cf_cell_start;
            ci->pad       = b->cf_cell_count * d->cf_cell_size;
        } else {
            ci->cellindex = 0xFFFFFFFFu;
            ci->pad       = 0u;
        }
        d->cf_get_cell_cnt++;
        d->cf_last_cell_idx = ci->cellindex;
        ci->umd_cpu_va = 0ULL;
        /* CF pool resides in invisible VRAM (lisuan_device.c:499); CPU mmap returns -EACCES (lisuan_gem.c:837,862) */
        if (ci->should_map != 0u) return -EACCES;
        return 0;
    }

    case LS_GF_ALLOC_CELL_INDEX: {
        /* lisuan_gem.c:900-924 + lisuan_drm.h:248-253 + libvulkan_gf.so:0x179555..0x17959c */
        typedef struct { uint32_t buffer, size, compress_fmt, cell_index; } ls_alloc_cell_uapi;
        ls_alloc_cell_uapi *ai = (ls_alloc_cell_uapi *)data;
        ls_bo *b = find_bo(d, ai->buffer);
        if (!b) {
            ai->cell_index = 0xFFFFFFFFu;
            return 0;
        }
        if (b->cf_has_node) {
            if (b->compress_fmt == 0xFFu) b->compress_fmt = ai->compress_fmt;
            ai->cell_index = b->cf_cell_start;
        } else {
            b->compress_fmt = 0u;
            ai->cell_index  = 0xFFFFFFFFu;
        }
        d->cf_alloc_cell_cnt++;
        d->cf_last_cell_idx  = ai->cell_index;
        d->cf_last_alloc_fmt = ai->compress_fmt;
        return 0;
    }

    case LS_GF_GET_KMDFMT: {
        /* lisuan_gem.c:883-898 + lisuan_drm.h:243-246 + libvulkan_gf.so:0x179519..0x179549 */
        typedef struct { uint32_t buffer, kmd_fmt; } ls_get_kmdfmt_uapi;
        ls_get_kmdfmt_uapi *fi = (ls_get_kmdfmt_uapi *)data;
        ls_bo *b = find_bo(d, fi->buffer);
        fi->kmd_fmt = (b && b->cf_has_node) ? b->compress_fmt : 0u;
        d->cf_kmdfmt_cnt++;
        return 0;
    }

    case LS_GF_GEM_QUERY_INFOS: {
        /* lisuan_gem.c:1293-1324, lisuan_drm.h:255-260, umd_kmd_share.h:170-203 (200 B allocation_info_s) */
        typedef struct {
            uint32_t handle;
            uint32_t data_size;
            uint64_t data_ptr;
        } ls_gem_query_infos_uapi;
        ls_gem_query_infos_uapi *qi = (ls_gem_query_infos_uapi *)data;
        ls_bo *b = find_bo(d, qi->handle);
        if (!b) return -ENOENT;
        if (!qi->data_ptr || qi->data_size < 0xc8u) return -EINVAL;
        uint8_t info[200];
        memset(info, 0, sizeof info);
        if (d->env.copyin_fn) {
            if (d->env.copyin_fn(qi->data_ptr, info, sizeof info) != 0) return -EFAULT;
        } else {
            memcpy(info, (const void *)(uintptr_t)qi->data_ptr, sizeof info);
        }
        uint64_t sz  = b->size;
        uint64_t al  = 65536ULL;
        uint32_t dom = b->is_sysmem ? 3u : (b->is_invis ? 2u : 1u);
        uint32_t cf  = (b->cf_has_node && b->compress_fmt) ? b->compress_fmt : 0u;
        uint32_t ci  = (b->cf_has_node && b->compress_fmt) ? b->cf_cell_start : 0u;
        memcpy(info + 0x00, &sz,  sizeof sz);
        memcpy(info + 0x08, &al,  sizeof al);
        memcpy(info + 0x18, &dom, sizeof dom);
        memcpy(info + 0x40, &cf,  sizeof cf);
        memcpy(info + 0x44, &ci,  sizeof ci);
        info[0x6c] = b->is_tiled ? 1u : 0u;
        if (d->env.copyout_fn) {
            if (d->env.copyout_fn(info, qi->data_ptr, sizeof info) != 0) return -EFAULT;
        } else {
            memcpy((void *)(uintptr_t)qi->data_ptr, info, sizeof info);
        }
        return 0;
    }

    case LS_GF_UPDATE_GPUVA:
    case LS_GF_GEM_IS_BUSY:
        return 0;

    default:
        return -ENOTSUP;
    }
}

void ls_render_set_owner(ls_render_dev *d, uint64_t owner_id) {
    if (!d) return;
    d->cur_owner_id     = owner_id;
    d->cur_bsd_pid      = 0;
    d->cur_proc_name[0] = '\0';
}

void ls_render_set_owner_proc(ls_render_dev *d, uint64_t owner_id, int32_t bsd_pid, const char *proc_name) {
    if (!d) return;
    d->cur_owner_id = owner_id;
    d->cur_bsd_pid  = bsd_pid;
    copy_proc_name(d->cur_proc_name, proc_name);
    if (bsd_pid > 0) {
        ls_vm *vm = find_vm_by_owner(d, owner_id);
        if (vm) {
            vm->bsd_pid = bsd_pid;
            if (!vm->proc_name[0] && proc_name && proc_name[0]) {
                copy_proc_name(vm->proc_name, proc_name);
            }
            if (is_windowserver_name(vm->proc_name) && vm->banned < 2u) d->ws_owner_id = owner_id;
        }
    }
}

void ls_render_poll_gpu_time(ls_render_dev *d) {
    ls_gpu_time_retire(d);
}

uint64_t ls_render_get_total_gpu_ns(const ls_render_dev *d) {
    return d ? d->total_gpu_ns : 0ULL;
}

void ls_auto_boost_reset(ls_auto_boost_state *st) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
}

int ls_auto_boost_step_therm(ls_auto_boost_state *st, uint64_t total_gpu_ns, uint64_t wall_ns,
                             uint32_t ring_busy, uint32_t temp_c, uint32_t max_temp_c) {
    if (!st) return 0;
    if (!st->inited || wall_ns <= st->prev_wall_ns || total_gpu_ns < st->prev_gpu_ns) {
        st->prev_gpu_ns  = total_gpu_ns;
        st->prev_wall_ns = wall_ns;
        st->busy_ticks   = 0u;
        st->idle_ticks   = 0u;
        st->inited       = 1u;
        return 0;
    }
    uint64_t dt_wall = wall_ns - st->prev_wall_ns;
    uint64_t dt_gpu  = total_gpu_ns - st->prev_gpu_ns;
    st->prev_gpu_ns  = total_gpu_ns;
    st->prev_wall_ns = wall_ns;

    /* Ignore huge wall-clock jumps (e.g. timer restart or S3 resume) */
    if (dt_wall > 2000000000ULL) {
        st->busy_ticks      = 0u;
        st->idle_ticks      = 0u;
        st->therm_throttled = 0u;
        return 0;
    }

    /* 1.3.62 Thermal guardrail with 7 C hysteresis (prevents sustained-load thermal wall / GPC/2 cliff) */
    if (max_temp_c >= 50u && temp_c > 0u) {
        uint32_t resume_c = (max_temp_c > 7u) ? (max_temp_c - 7u) : 45u;
        if (!st->therm_throttled && temp_c >= max_temp_c) {
            st->therm_throttled = 1u;
            st->busy_ticks      = 0u;
            st->idle_ticks      = 0u;
            if (st->active) {
                st->active = 0u;
                return -2;
            }
            return 0;
        }
        if (st->therm_throttled) {
            if (temp_c <= resume_c) {
                st->therm_throttled = 0u;
            } else {
                st->busy_ticks = 0u;
                st->idle_ticks = 0u;
                return 0;
            }
        }
    } else if (max_temp_c == 0u) {
        st->therm_throttled = 0u;
    }

    uint32_t util_pct = (dt_wall > 0ULL) ? (uint32_t)((dt_gpu * 100ULL) / dt_wall) : 0u;
    if (util_pct > 100u) util_pct = 100u;

    if (!st->active) {
        if (util_pct >= 50u) {
            st->busy_ticks++;
            if (st->busy_ticks >= 2u) {
                st->active     = 1u;
                st->busy_ticks = 0u;
                st->idle_ticks = 0u;
                return 1;
            }
        } else {
            st->busy_ticks = 0u;
        }
    } else {
        if (util_pct < 25u && ring_busy == 0u) {
            st->idle_ticks++;
            if (st->idle_ticks >= 25u) {
                st->active     = 0u;
                st->idle_ticks = 0u;
                st->busy_ticks = 0u;
                return -1;
            }
        } else {
            st->idle_ticks = 0u;
        }
    }
    return 0;
}

int ls_auto_boost_step(ls_auto_boost_state *st, uint64_t total_gpu_ns, uint64_t wall_ns, uint32_t ring_busy) {
    return ls_auto_boost_step_therm(st, total_gpu_ns, wall_ns, ring_busy, 0u, 0u);
}

void ls_render_note_vpu_submit(ls_render_dev *d, uint64_t owner_id, uint64_t duration_ns) {
    if (!d) return;
    uint64_t now = core_now_abs(d);
    if (now == 0ULL) return;
    ls_vm *vm = find_vm_by_owner(d, owner_id);
    if (!vm && owner_id == d->cur_owner_id && d->cur_bsd_pid > 0) {
        vm = vm_get_or_alloc(d, owner_id, NULL);
    }
    if (vm && vm->bsd_pid > 0) {
        if (duration_ns > 0ULL) vm->gpu_time_ns += duration_ns;
        if (now > vm->last_submit_abs) vm->last_submit_abs = now;
    }
}

uint32_t ls_render_get_proc_usage(ls_render_dev *d, ls_proc_usage *out, uint32_t max_entries) {
    if (!d || !out || max_entries == 0u) return 0u;
    ls_gpu_time_retire(d);

    uint32_t count = 0u;
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        const ls_vm *vm = &d->vms[i];
        if (!vm->used || vm->bsd_pid <= 0) continue;
        if (vm->gpu_time_ns == 0ULL && vm->last_submit_abs == 0ULL) continue;

        /* Aggregate by BSD PID in case multiple VMs ever map to the same PID */
        uint32_t found = count;
        for (uint32_t j = 0u; j < count; j++) {
            if (out[j].pid == vm->bsd_pid) { found = j; break; }
        }
        if (found < count) {
            out[found].accumulated_gpu_ns += vm->gpu_time_ns;
            if (vm->last_submit_abs > out[found].last_submit_abs) {
                out[found].last_submit_abs = vm->last_submit_abs;
            }
            if (!out[found].proc_name[0] && vm->proc_name[0]) {
                copy_proc_name(out[found].proc_name, vm->proc_name);
            }
        } else if (count < max_entries) {
            memset(&out[count], 0, sizeof(out[count]));
            out[count].pid                = vm->bsd_pid;
            out[count].accumulated_gpu_ns = vm->gpu_time_ns;
            out[count].last_submit_abs    = vm->last_submit_abs;
            copy_proc_name(out[count].proc_name, vm->proc_name);
            count++;
        }
    }
    return count;
}

static void shared_surf_release_ref(ls_render_dev *d, ls_shared_surf *ss) {
    if (!d || !ss || !ss->used || ss->refcount == 0u) return;
    ss->refcount--;
    if (ss->refcount == 0u) {
        int16_t slot = (int16_t)(ss - d->shared_surfs);
        /* Wait for any in-flight pageoff or scanout blit (Ring0 or Ring1 GCE) touching this VRAM before freeing */
        if (d->pageoff_last_fence > 0u) wait_ring0_fence(d, d->pageoff_last_fence);
        if (d->pageoff_gce_last_fence > 0u) wait_ring1_fence(d, d->pageoff_gce_last_fence);
        if (d->gce_inited && d->gce_last_fence > 0u) wait_ring1_fence(d, d->gce_last_fence);
        uint32_t vkey = ss->surface_id | 0x80000000u;
        for (int k = 0; k < LS_BLIT_SLOTS; k++) {
            if (d->blit_slots[k].used && d->blit_slots[k].surf_id == vkey) {
                wait_ring0_fence(d, d->blit_slots[k].last_fence);
                d->blit_slots[k].used = 0;
            }
        }
        shared_surf_hash_remove(d, slot);
        ss_free_invis_vram(d, ss);
        ss->kernel_pinned = 0;
        shared_surf_free_slot(d, slot);
        if (d->shared_surf_count > 0u) d->shared_surf_count--;
    }
}

static void gem_close_bo_in_vm(ls_render_dev *d, ls_vm *vm, uint32_t handle) {
    if (!d || !vm || !vm->bos || !handle || handle > vm->bo_cap) return;
    ls_bo *b = &vm->bos[handle - 1u];
    if (!b->used) return;
    if (!b->is_bypass && b->gpu_va && b->mapped_size && b->vm_idx < LS_MAX_VMS && d->vms[b->vm_idx].used) {
        ls_vm *mvm = &d->vms[b->vm_idx];
        if (!b->is_evicted) {
            uint64_t unmap_bytes = b->mapped_64k ? b->size : align_up(b->size, LS_PAGE_SIZE);
            pt_map_bo_range(d, mvm, b->vm_idx, b->gpu_va, b, unmap_bytes, b->mapped_64k ? 1 : 0, 1);
            if (b->mapped_64k && d->huge_active > 0u) d->huge_active--;
        }
        if (b->va_from_pool == 2) va64_free_vm(mvm, b->gpu_va, b->mapped_size);
        else if (b->va_from_pool == 1) va_free_vm(mvm, b->gpu_va, b->mapped_size);
        b->gpu_va       = 0;
        b->mapped_size  = 0;
        b->va_from_pool = 0;
        b->mapped_64k   = 0;
    }
    if (b->cf_has_node) {
        cf_defer_enqueue_locked(d, b->cf_cell_start, b->cf_cell_count);
        if (d->cf_active > 0u) d->cf_active--;
        b->cf_has_node   = 0u;
        b->cf_cell_start = 0u;
        b->cf_cell_count = 0u;
        b->compress_fmt  = 0u;
    }
    b->is_tiled = 0u;
    if (b->is_evicted) {
        if (b->vram_extents) {
            g_core_ops.zfree(b->vram_extents);
            b->vram_extents  = NULL;
            b->vram_nextents = 0u;
        }
        if (b->evict_sys_handle && d->env.sysmem_free_fn) d->env.sysmem_free_fn(b->evict_sys_handle);
        b->evict_sys_handle = NULL;
        b->is_evicted       = 0u;
        if (vm->evicted_bo_count > 0u) vm->evicted_bo_count--;
        if (d->evict_active_bytes >= b->size) d->evict_active_bytes -= b->size;
        else d->evict_active_bytes = 0ULL;
    } else if (d->shared_surfs && b->shared_slot > 0u && b->shared_slot <= LS_MAX_SHARED_SURFS) {
        shared_surf_release_ref(d, &d->shared_surfs[b->shared_slot - 1u]);
        b->shared_slot = 0;
    } else if (b->is_sysmem) {
        if (b->sys_handle && d->env.sysmem_free_fn) d->env.sysmem_free_fn(b->sys_handle);
    } else if (b->is_invis) {
        bo_free_invis_vram(d, b);
    } else {
        vram_free(d, b->vram_off, b->size);
    }
    b->used = 0;
    if (vm->bo_count > 0) vm->bo_count--;
    if ((handle - 1u) < vm->bo_alloc_cursor) {
        vm->bo_alloc_cursor = handle - 1u;
    }
}

void ls_render_release_owner(ls_render_dev *d, uint64_t owner_id) {
    if (!d) return;
    for (int k = 0; k < 2; k++) {
        if (d->sched_recent_owner[k] == owner_id) {
            d->sched_recent_owner[k] = 0ULL;
            d->sched_recent_ts[k]    = 0ULL;
        }
    }
    if (d->syncobjs) {
        for (uint32_t i = 0; i < LS_MAX_SYNCOBJS; i++) {
            if (d->syncobjs[i].used && d->syncobjs[i].owner_id == owner_id) {
                syncobj_unlink_and_free(d, (int16_t)i);
            }
        }
    }
    for (uint32_t i = 0; i < LS_MAX_SYNCS; i++) {
        if (d->syncs[i].used && d->syncs[i].owner_id == owner_id) {
            sync_unlink_and_free(d, (int16_t)i);
        }
    }
    for (uint32_t i = 0; i < LS_MAX_CTXS; i++) {
        if (d->ctxs[i].used && d->ctxs[i].owner_id == owner_id) {
            d->ctxs[i].used = 0;
        }
    }
    /* Reclaim per-process BO table, hardware VM (procid 1..13), and all its L0/L1/L2 PT pages */
    for (uint8_t idx = 0; idx < LS_MAX_VMS; idx++) {
        ls_vm *vm = &d->vms[idx];
        if (!vm->used || vm->owner_id != owner_id) continue;
        /* Drain any in-flight Ring0 & Ring1 GCE jobs before recycling BOs & PT pages */
        if (d->hw_inited && d->last_fence > 0 && d->env.udelay_fn && d->env.vram_cpu_base) {
            volatile uint64_t *fp = (volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off);
            for (uint32_t tries = 0; tries < 2000 && *fp < d->last_fence; tries++) {
                d->env.udelay_fn(100);
            }
        }
        if (d->gce_inited && d->gce_last_fence > 0) {
            wait_ring1_fence(d, d->gce_last_fence);
        }
        ls_gpu_time_retire(d);
        if (d->ws_owner_id == owner_id) {
            d->ws_owner_id       = 0ULL;
            d->ws_last_fence     = 0ULL;
            d->ws_last_submit_ts = 0ULL;
        }
        if (vm->bos) {
            for (uint32_t i = 0; i < vm->bo_cap; i++) {
                if (vm->bos[i].used) gem_close_bo_in_vm(d, vm, i + 1u);
            }
            cf_defer_drain_locked(d, 0);
            g_core_ops.zfree(vm->bos);
            vm->bos             = NULL;
            vm->bo_cap          = 0;
            vm->bo_count        = 0;
            vm->bo_alloc_cursor = 0;
        }
        for (int32_t i = 0; i < LS_MAX_PT_L2; i++) {
            if (d->pt_l2[i].used && d->pt_l2[i].vm_idx == idx) {
                pt_l2_unlink_and_free(d, i);
            }
        }
        for (uint32_t i = 0; i < LS_MAX_PT_L1; i++) {
            if (d->pt_l1[i].used && d->pt_l1[i].vm_idx == idx) {
                pt_page_free(d, d->pt_l1[i].vram_off);
                d->pt_l1[i].used = 0;
            }
        }
        pt_page_free(d, vm->pt_l0_vram_off);
        if (vm->va_spans) {
            g_core_ops.zfree(vm->va_spans);
            vm->va_spans = NULL;
        }
        if (vm->va64_spans) {
            g_core_ops.zfree(vm->va64_spans);
            vm->va64_spans = NULL;
        }
        if (vm->procid >= 1 && vm->procid <= LS_HW_PROCID_MAX && d->hw_pid_vm[vm->procid] == (int)idx) {
            d->hw_pid_vm[vm->procid]        = -1;
            d->hw_pid_fence[vm->procid]     = 0;
            d->hw_pid_fence_gce[vm->procid] = 0;
            d->hw_pid_vpu_pins[vm->procid]  = 0;
        }
        notify_va_inv(d, owner_id, 0ULL, 0ULL, 1);
        vm->procid     = 0;
        vm->hang_count = 0;
        vm->banned     = 0;
        vm->used       = 0;
        vm->owner_id   = 0;
        break;
    }
}

int ls_render_gem_close(ls_render_dev *d, uint32_t handle) {
    if (!d || !handle) return 0;
    ls_vm *vm = find_vm_by_owner(d, d->cur_owner_id);
    if (!vm) return 0;
    gem_close_bo_in_vm(d, vm, handle);
    return 0;
}

int ls_render_sync_vram_off(const ls_render_dev *d, uint32_t sync_handle, uint64_t *vram_off_out) {
    if (!d || !vram_off_out) return -EINVAL;
    int16_t slot = sync_find_slot(d, sync_handle);
    if (slot < 0) return -ENOENT;
    *vram_off_out = d->syncs[slot].vram_off;
    return 0;
}

uint64_t ls_render_get_fence_vram_off(const ls_render_dev *d) {
    return d ? d->fence_vram_off : 0ULL;
}

uint64_t ls_render_get_last_fence(const ls_render_dev *d) {
    return d ? d->last_fence : 0ULL;
}

uint64_t ls_render_get_pending_wait_fence(const ls_render_dev *d) {
    return d ? d->pending_wait_fence : 0ULL;
}

uint64_t ls_render_get_pending_wait_fence_off(const ls_render_dev *d) {
    if (!d) return 0ULL;
    return d->pending_wait_is_gce ? d->gce_fence_vram_off : d->fence_vram_off;
}

int ls_render_ctx_rb_index(const ls_render_dev *d, uint32_t ctx_handle) {
    if (!d || !ctx_handle) return -ENOENT;
    for (uint32_t i = 0; i < LS_MAX_CTXS; i++) {
        if (d->ctxs[i].used && d->ctxs[i].handle == ctx_handle && d->ctxs[i].owner_id == d->cur_owner_id) {
            return (int)d->ctxs[i].rb_index;
        }
    }
    return -ENOENT;
}

void ls_render_set_sched_config(ls_render_dev *d, int prio_enabled, uint32_t hw_limit) {
    if (!d) return;
    d->sched_prio_enabled = prio_enabled ? 1 : 0;
    d->sched_hw_limit     = (hw_limit > LS_GFX_FLIGHT_CAP) ? LS_GFX_FLIGHT_CAP : hw_limit;
}

void ls_render_set_sched_ws_app_cap(ls_render_dev *d, uint32_t ws_app_cap) {
    if (!d) return;
    d->sched_ws_app_cap = (ws_app_cap > LS_GFX_FLIGHT_CAP) ? LS_GFX_FLIGHT_CAP : ws_app_cap;
}

void ls_render_bind_high_waiters(ls_render_dev *d, const volatile int32_t *waiters_ptr) {
    if (!d) return;
    d->sched_high_waiters_ptr = waiters_ptr;
}

void ls_render_set_high_waiters(ls_render_dev *d, int32_t waiters) {
    if (!d) return;
    d->sched_high_waiters_local = (waiters > 0) ? waiters : 0;
}

int ls_render_is_ws_owner(const ls_render_dev *d, uint64_t owner_id) {
    return (d && d->ws_owner_id != 0ULL && owner_id == d->ws_owner_id) ? 1 : 0;
}

void ls_render_set_gce_blit(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->gce_blit_enabled = enabled ? 1 : 0;
}

void ls_render_set_surfshare_tiled(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->surfshare_tiled_enabled = enabled ? 1 : 0;
}

void ls_render_set_cf_enable(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->cf_enabled = enabled ? 1 : 0;
}

void ls_render_set_huge_page(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->huge_page_enabled = enabled ? 1 : 0;
}

void ls_render_set_irq_active(ls_render_dev *d, int active) {
    if (!d) return;
    d->irq_active = active ? 1 : 0;
}

void ls_render_set_cg_enable(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->cg_enabled = enabled ? 1 : 0;
}

void ls_render_set_evict_config(ls_render_dev *d, int enabled, uint32_t reserve_mb) {
    if (!d) return;
    d->evict_enabled = enabled ? 1 : 0;
    uint64_t req = (uint64_t)reserve_mb << 20;
    if (d->invis_vram_size > 0ULL && req > d->invis_vram_size / 2ULL) {
        req = d->invis_vram_size / 2ULL;
    }
    d->evict_reserve_bytes = req;
}

void ls_render_set_vram_bestfit(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->vram_bestfit_enabled = enabled ? 1 : 0;
}

void ls_render_set_vram_sg(ls_render_dev *d, int enabled) {
    if (!d) return;
    d->vram_sg_enabled = enabled ? 1 : 0;
}

void ls_render_set_ban_config(ls_render_dev *d, int enabled, uint32_t threshold) {
    if (!d) return;
    d->ban_enabled = enabled ? 1 : 0;
    if (threshold == 0u) threshold = 1u;
    if (threshold > 16u) threshold = 16u;
    d->ban_threshold = threshold;
}

int ls_render_is_owner_banned(const ls_render_dev *d, uint64_t owner_id) {
    if (!d || owner_id == 0ULL || owner_id == LS_BLIT_OWNER_ID) return 0;
    const ls_vm *vm = vm_find_const(d, owner_id, NULL);
    if (!vm || !vm->banned) return 0;
    /* 1.3.67 Single-GPU reset-storm session eviction (banned >= 2): unconditionally reject this
     * corrupted session (even WindowServer / when ban_enabled==0) with -EIO so it drops its broken
     * VkDevice and respawns with a brand-new owner_id onto the still-online GPU & displays. */
    if (vm->banned >= 2u) return 1;
    if (!d->ban_enabled) return 0;
    if (d->ws_owner_id != 0ULL && owner_id == d->ws_owner_id) return 0;
    if (is_windowserver_name(vm->proc_name)) return 0;
    return 1;
}

int ls_render_force_ban_owner(ls_render_dev *d, uint64_t owner_id) {
    if (!d || owner_id == 0ULL || owner_id == LS_BLIT_OWNER_ID) return 0;
    ls_vm *vm = find_vm_by_owner(d, owner_id);
    if (!vm) return 0;
    if (vm->banned == 0u) {
        d->banned_vms_total++;
    }
    vm->banned = 2u;
    if (d->ws_owner_id == owner_id) {
        d->ws_owner_id = 0ULL;
    }
    return 1;
}

void ls_render_note_banned_reject(ls_render_dev *d) {
    if (!d) return;
    d->banned_cs_rejects++;
}

void ls_render_get_last_guilty(const ls_render_dev *d, ls_guilty_info *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!d) return;
    *out = d->last_guilty;
}

int ls_render_take_pending_cf_fence(ls_render_dev *d, uint64_t *fence_out, uint64_t *fence_vram_off_out) {
    if (!d || d->pending_cf_fence == 0ULL) return 0;
    if (fence_out)          *fence_out          = d->pending_cf_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->pending_cf_fence_off;
    d->pending_cf_fence     = 0ULL;
    d->pending_cf_fence_off = 0ULL;
    return 1;
}

/* 1.3.22 Pure read-only CF/DCC hardware probe:
 * Copies [src_vram_off .. src_vram_off + bytes) into private 4 KiB BAR0 scratch page
 * (d->probe_vram_off) via Ring1 GCE 1:1 bypass raw-blit (procid=0; cmds.dis:0x1289..0x14da),
 * optionally preceded by 0xb7851004 GL2 flush (cmds.dis:0x09f9..0x0bf2).
 * Touches ZERO page tables, ZERO WindowServer/Ring0 state, ZERO business VRAM. */
int ls_render_cf_probe_read(ls_render_dev *d, uint64_t src_vram_off, uint32_t bytes,
                            int pre_gl2_flush,
                            uint64_t *target_fence_out, uint64_t *fence_vram_off_out,
                            uint64_t *scratch_vram_off_out) {
    if (!d || !d->hw_inited || !d->gce_inited || !d->gce_blt_tmpl || !d->cmd_tmpl ||
        !d->env.vram_cpu_base || d->probe_vram_off == 0ULL) return -ENOTSUP;
    if (bytes < 256u || bytes > LS_PAGE_SIZE || (bytes & 0xffu) != 0u) return -EINVAL;
    if ((src_vram_off & 0xffULL) != 0ULL) return -EINVAL;
    if (src_vram_off >= d->env.total_vram_size ||
        (uint64_t)bytes > (d->env.total_vram_size - src_vram_off)) return -EINVAL;

    uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(1u, false, LS_GF_CMD_TYPE_GCE);
    uint32_t rb_bytes  = rb_dwords * 4u;
    if (rb_bytes > 512u) return -EINVAL;

    uint32_t slot = d->gce_cmd_slot & (LS_GCE_CMD_SLOTS - 1u);
    if (d->gce_cmd_slot_fence[slot] > 0ULL && ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) {
        wait_ring1_fence(d, d->gce_cmd_slot_fence[slot]);
        if (ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) return -EAGAIN;
    }
    int sp_rc = ring1_check_space(d, rb_bytes);
    if (sp_rc != 0) {
        if (d->gce_last_fence > 0ULL) wait_ring1_fence(d, d->gce_last_fence);
        for (uint32_t rw = 0u; rw < 100u && sp_rc == -EAGAIN; rw++) {
            if (d->env.udelay_fn) d->env.udelay_fn(10u);
            sp_rc = ring1_check_space(d, rb_bytes);
        }
        if (sp_rc != 0) return sp_rc;
    }

    /* Sentinel-fill scratch page before DMA so CPU readback distinguishes DMA-written zeros vs no-DMA */
    uint32_t *sc = vram_u32_ptr(d, d->probe_vram_off);
    for (uint32_t i = 0u; i < (bytes >> 2); i++) sc[i] = 0xA5A5A5A5u;
    __sync_synchronize();

    uint64_t src_va  = d->bypass_start + src_vram_off;
    uint32_t cmd_off = slot * LS_GCE_CMD_SLOT_SIZE;
    uint32_t *cp     = (uint32_t *)(d->env.vram_cpu_base + d->gce_cmd_vram_off + cmd_off);
    uint32_t *cp0    = cp;
    if (pre_gl2_flush != 0) {
        ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, true);
    }
    ls_gf_hw_get_raw_blit_cmds(&cp, 1u, src_va, d->probe_bypass_va, bytes, d->gce_blt_tmpl, false);
    ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, false);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);
    if (cmd_bytes == 0u || cmd_bytes > LS_GCE_CMD_SLOT_SIZE) return -EINVAL;

    uint8_t buf[512];
    memset(buf, 0, rb_bytes);
    uint8_t *p = buf;
    ls_gf_hw_get_job_run_begin_cmds(&p, 0 /* KMD procid=0 */, d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    ls_gf_hw_get_job_run_dma_cmds(&p, -1, 0u, cmd_bytes, d->gce_cmd_bypass_va + cmd_off, false, d->cmd_tmpl);
    d->gce_last_fence++;
    ls_gf_hw_get_job_run_fence_cmds(&p, false, d->gce_fence_bypass_va, d->gce_last_fence,
                                    d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    ls_gf_hw_get_job_run_end_cmds(&p, 0, buf, rb_dwords, d->cmd_tmpl);

    ring1_push_bytes(d, buf, rb_bytes);
    d->gce_cmd_slot_fence[slot] = d->gce_last_fence;
    d->gce_cmd_slot = (slot + 1u) & (LS_GCE_CMD_SLOTS - 1u);
    d->gce_submits++;
    if (target_fence_out)     *target_fence_out     = d->gce_last_fence;
    if (fence_vram_off_out)   *fence_vram_off_out   = d->gce_fence_vram_off;
    if (scratch_vram_off_out) *scratch_vram_off_out = d->probe_vram_off;
    return 0;
}

void ls_render_get_cf_trace(const ls_render_dev *d, ls_cf_trace_entry out[LS_CF_TRACE_CAP],
                            uint32_t *seq_out) {
    if (!out) return;
    memset(out, 0, sizeof(ls_cf_trace_entry) * LS_CF_TRACE_CAP);
    if (seq_out) *seq_out = 0u;
    if (!d) return;
    memcpy(out, d->cf_trace, sizeof(ls_cf_trace_entry) * LS_CF_TRACE_CAP);
    if (seq_out) *seq_out = d->cf_trace_seq;
}

int ls_render_syncobj_create(ls_render_dev *d, uint32_t flags, uint32_t *handle_out) {
    if (!d || !handle_out) return -EINVAL;
    uint32_t h = d->next_syncobj_handle++;
    if (h == 0u) h = d->next_syncobj_handle++;
    int16_t slot = syncobj_alloc_insert(d, d->cur_owner_id, h);
    if (slot < 0) return -ENOMEM;
    ls_syncobj *so = &d->syncobjs[slot];
    if (flags & LS_DRM_SYNCOBJ_CREATE_SIGNALED) {
        so->signaled = 1;
    }
    *handle_out = h;
    return 0;
}

int ls_render_syncobj_destroy(ls_render_dev *d, uint32_t handle) {
    if (!d) return -EINVAL;
    if (!handle) return 0;
    int16_t slot = syncobj_find_slot(d, d->cur_owner_id, handle);
    if (slot >= 0) syncobj_unlink_and_free(d, slot);
    return 0;
}

int ls_render_syncobj_reset(ls_render_dev *d, const uint32_t *handles, uint32_t count) {
    if (!d) return -EINVAL;
    if (count == 0u) return 0;
    if (!handles) return -EINVAL;
    for (uint32_t i = 0u; i < count; i++) {
        int16_t slot = syncobj_find_slot(d, d->cur_owner_id, handles[i]);
        if (slot < 0) return -ENOENT;
        ls_syncobj *so = &d->syncobjs[slot];
        so->signaled       = 0;
        so->has_fence      = 0;
        so->target_fence   = 0;
        so->signaled_point = 0;
        so->tl_count       = 0;
    }
    return 0;
}

int ls_render_syncobj_signal(ls_render_dev *d, const uint32_t *handles, uint32_t count) {
    if (!d) return -EINVAL;
    if (count == 0u) return 0;
    if (!handles) return -EINVAL;
    for (uint32_t i = 0u; i < count; i++) {
        int16_t slot = syncobj_find_slot(d, d->cur_owner_id, handles[i]);
        if (slot < 0) return -ENOENT;
        ls_syncobj *so = &d->syncobjs[slot];
        so->signaled     = 1;
        so->has_fence    = 0;
        so->target_fence = 0;
    }
    return 0;
}

int ls_render_syncobj_timeline_signal(ls_render_dev *d, const uint32_t *handles,
                                      const uint64_t *points, uint32_t count) {
    if (!d) return -EINVAL;
    if (count == 0u) return 0;
    if (!handles || !points) return -EINVAL;
    uint64_t hw_f = ls_hw_fence_now(d);
    for (uint32_t i = 0u; i < count; i++) {
        int16_t slot = syncobj_find_slot(d, d->cur_owner_id, handles[i]);
        if (slot < 0) return -ENOENT;
        ls_syncobj *so = &d->syncobjs[slot];
        syncobj_retire_locked(so, hw_f);
        uint64_t pt = points[i];
        if (pt == 0ULL) {
            so->signaled     = 1;
            so->has_fence    = 0;
            so->target_fence = 0;
        } else {
            if (pt > so->signaled_point) so->signaled_point = pt;
            /* Prune any pending entries now covered by signaled_point */
            uint32_t w = 0u;
            for (uint32_t k = 0u; k < so->tl_count; k++) {
                if (so->tl_points[k] > so->signaled_point) {
                    if (w != k) {
                        so->tl_points[w] = so->tl_points[k];
                        so->tl_fences[w] = so->tl_fences[k];
                    }
                    w++;
                }
            }
            so->tl_count = w;
        }
    }
    return 0;
}

int ls_render_syncobj_query(ls_render_dev *d, const uint32_t *handles,
                            uint64_t *points_out, uint32_t count, uint32_t flags) {
    if (!d) return -EINVAL;
    if (count == 0u) return 0;
    if (!handles || !points_out) return -EINVAL;
    uint64_t hw_f = ls_hw_fence_now(d);
    int want_submitted = (flags & LS_DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) ? 1 : 0;
    for (uint32_t i = 0u; i < count; i++) {
        int16_t slot = syncobj_find_slot(d, d->cur_owner_id, handles[i]);
        if (slot < 0) return -ENOENT;
        ls_syncobj *so = &d->syncobjs[slot];
        syncobj_retire_locked(so, hw_f);
        uint64_t val = so->signaled_point;
        if (want_submitted) {
            for (uint32_t k = 0u; k < so->tl_count; k++) {
                if (so->tl_points[k] > val) val = so->tl_points[k];
            }
        }
        points_out[i] = val;
    }
    return 0;
}

int ls_render_syncobj_eval_wait(ls_render_dev *d, const uint32_t *handles,
                                const uint64_t *points, uint32_t count, uint32_t flags,
                                uint64_t *wait_fence_out, uint32_t *first_signaled_out) {
    if (!d) return -EINVAL;
    if (wait_fence_out)     *wait_fence_out     = 0ULL;
    if (first_signaled_out) *first_signaled_out = 0u;
    if (count == 0u) return LS_SYNCOBJ_EVAL_READY;
    if (!handles) return -EINVAL;
    if (ls_render_is_owner_banned(d, d->cur_owner_id)) {
        d->banned_cs_rejects++;
        return -EIO;
    }

    uint64_t hw_f = ls_hw_fence_now(d);
    int wait_all        = (flags & LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL)        ? 1 : 0;
    int wait_for_submit = (flags & LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) ? 1 : 0;
    int wait_available  = (flags & LS_DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)  ? 1 : 0;

    int      any_unsubmitted = 0;
    int      any_pending     = 0;
    uint64_t max_fence       = 0ULL;
    uint64_t min_fence       = ~0ULL;
    uint32_t min_idx         = 0u;
    uint32_t ready_cnt       = 0u;
    int      first_ready     = -1;

    for (uint32_t i = 0u; i < count; i++) {
        int16_t slot = syncobj_find_slot(d, d->cur_owner_id, handles[i]);
        if (slot < 0) return -ENOENT;
        ls_syncobj *so = &d->syncobjs[slot];
        syncobj_retire_locked(so, hw_f);

        uint64_t req_pt = points ? points[i] : 0ULL;
        int      is_ready = 0;
        int      has_pending = 0;
        uint64_t need_fence = 0ULL;

        if (req_pt == 0ULL) {
            /* Binary syncobj check */
            if (wait_available) {
                is_ready = (so->signaled || so->has_fence) ? 1 : 0;
            } else if (so->signaled) {
                is_ready = 1;
            } else if (so->has_fence) {
                has_pending = 1;
                need_fence  = so->target_fence;
            }
        } else {
            /* Timeline syncobj check at point req_pt */
            if (so->signaled_point >= req_pt) {
                is_ready = 1;
            } else {
                uint64_t best_f = ~0ULL;
                for (uint32_t k = 0u; k < so->tl_count; k++) {
                    if (so->tl_points[k] >= req_pt && so->tl_fences[k] < best_f) {
                        best_f = so->tl_fences[k];
                    }
                }
                if (best_f != ~0ULL) {
                    if (wait_available) {
                        is_ready = 1;
                    } else {
                        has_pending = 1;
                        need_fence  = best_f;
                    }
                }
            }
        }

        if (is_ready) {
            ready_cnt++;
            if (first_ready < 0) first_ready = (int)i;
        } else if (has_pending) {
            any_pending = 1;
            if (need_fence > max_fence) max_fence = need_fence;
            if (need_fence < min_fence) {
                min_fence = need_fence;
                min_idx   = i;
            }
        } else {
            any_unsubmitted = 1;
        }
    }

    if (wait_all) {
        if (ready_cnt == count) {
            if (first_signaled_out) *first_signaled_out = 0u;
            return LS_SYNCOBJ_EVAL_READY;
        }
        if (any_unsubmitted) {
            return wait_for_submit ? LS_SYNCOBJ_EVAL_WAIT_SUBMIT : -EINVAL;
        }
        if (wait_fence_out) *wait_fence_out = max_fence;
        return LS_SYNCOBJ_EVAL_WAIT_FENCE;
    } else {
        if (first_ready >= 0) {
            if (first_signaled_out) *first_signaled_out = (uint32_t)first_ready;
            return LS_SYNCOBJ_EVAL_READY;
        }
        if (any_pending) {
            if (wait_fence_out)     *wait_fence_out     = min_fence;
            if (first_signaled_out) *first_signaled_out = min_idx;
            return LS_SYNCOBJ_EVAL_WAIT_FENCE;
        }
        return wait_for_submit ? LS_SYNCOBJ_EVAL_WAIT_SUBMIT : -EINVAL;
    }
}

int ls_render_lookup_mmap(ls_render_dev *d, uint64_t cookie, uint64_t *vram_off_out,
                          uint64_t *size_out, int *is_sysmem_out, void **sys_handle_out) {
    uint32_t h = (uint32_t)(cookie >> 32);
    ls_bo *b = find_bo(d, h);
    if (!b) return -ENOENT;
    if (b->is_evicted) return -EACCES;
    uint16_t ext_cnt = 0u;
    if (!b->is_sysmem && (bo_get_extents(d, b, &ext_cnt, NULL) != NULL || ext_cnt != 0u)) {
        return -EINVAL;
    }
    if (vram_off_out)   *vram_off_out   = b->vram_off;
    if (size_out)       *size_out       = b->size;
    if (is_sysmem_out)  *is_sysmem_out  = b->is_sysmem;
    if (sys_handle_out) *sys_handle_out = b->sys_handle;
    return 0;
}

void ls_render_get_diag(const ls_render_dev *d, ls_render_diag *out) {
    if (!d || !out) return;
    memset(out, 0, sizeof *out);
    for (uint32_t i = 0; i < LS_MAX_CTXS; i++)  if (d->ctxs[i].used)  out->ctx_count++;
    for (uint32_t i = 0; i < LS_MAX_SYNCS; i++) if (d->syncs[i].used) out->sync_count++;
    for (uint32_t i = 0; i < LS_MAX_PT_L1; i++) if (d->pt_l1[i].used) out->pt_l1_count++;
    for (uint32_t i = 0; i < LS_MAX_PT_L2; i++) {
        if (d->pt_l2[i].used) {
            out->pt_l2_count++;
            if (d->pt_l2[i].is_64k) out->pt_l2_64k_count++;
        }
    }
    for (uint32_t i = 0; i < LS_MAX_VMS; i++) {
        if (d->vms[i].used) {
            out->active_vms++;
            out->bo_count += d->vms[i].bo_count;
            if (!out->pt_l0_vram_off) out->pt_l0_vram_off = d->vms[i].pt_l0_vram_off;
        }
    }
    out->pt_free_pages       = d->pt_free_count;
    out->syncobj_count       = d->syncobj_count;
    out->ring_wait_hits      = d->ring_wait_hits;
    out->kcmd_wait_hits      = d->kcmd_wait_hits;
    out->procid_wait_hits    = d->procid_wait_hits;
    out->sched_throttles     = d->sched_throttles;
    out->sched_ws_yields     = d->sched_ws_yields;
    out->mapped_pages        = d->mapped_pages;
    out->vram_nspans         = d->nspans;
    out->invis_nspans        = d->invis_nspans;
    out->pt_arena_used_pages = (d->pt_arena_cur > d->env.vram_reserve_low)
                             ? (uint32_t)((d->pt_arena_cur - d->env.vram_reserve_low) >> LS_PAGE_SHIFT) : 0u;
    out->shared_surf_count   = d->shared_surf_count;
    out->vram_used_bytes     = d->vram_used;
    out->invis_vram_used_bytes = d->invis_vram_used;
    out->submits             = d->submits;
    out->last_fence       = d->last_fence;
    out->ring0_tail_bytes = d->ring0_tail;
    out->ring0_bypass_va  = d->ring0_bypass_va;
    out->gce_submits      = d->gce_submits;
    out->gce_last_fence   = d->gce_last_fence;
    out->ring1_tail_bytes = d->ring1_tail;
    out->ring1_bypass_va  = d->ring1_bypass_va;
    out->cf_enabled       = (uint32_t)(d->cf_enabled ? 1 : 0);
    out->cf_allocs        = d->cf_allocs;
    out->cf_active        = d->cf_active;
    out->cf_clears        = d->cf_clears;
    out->cf_fails         = d->cf_fails;
    out->cf_nspans        = d->cf_nspans;
    out->cf_cl_base       = d->cf_cl_base;
    out->cf_cl_size       = d->cf_cl_size;
    out->cf_defer_count   = d->cf_defer_count;
    out->cf_pad           = 0u;
    out->cf_get_cell_cnt   = d->cf_get_cell_cnt;
    out->cf_alloc_cell_cnt = d->cf_alloc_cell_cnt;
    out->cf_kmdfmt_cnt     = d->cf_kmdfmt_cnt;
    out->cf_last_cell_idx  = d->cf_last_cell_idx;
    out->cf_last_alloc_fmt = d->cf_last_alloc_fmt;
    out->cf_pad2           = 0u;
    out->cf_cells_used    = d->cf_cells_used;
    out->cf_slot_num      = (uint64_t)d->cf_slot_num;
    out->cf_vram_off      = d->cf_vram_off;
    out->cf_gap_size      = d->cf_gap_size;
    out->huge_page_enabled = (uint32_t)(d->huge_page_enabled ? 1u : 0u);
    out->huge_bos          = d->huge_bos;
    out->huge_active       = d->huge_active;
    out->ban_enabled       = (uint32_t)(d->ban_enabled ? 1u : 0u);
    out->ban_threshold     = d->ban_threshold;
    out->banned_vms_total  = d->banned_vms_total;
    out->banned_cs_rejects = d->banned_cs_rejects;
    out->surfshare_tiled_enabled = (uint32_t)(d->surfshare_tiled_enabled ? 1u : 0u);
    out->pageoffs_tiled          = d->pageoffs_tiled;
    out->evict_enabled           = (uint32_t)(d->evict_enabled ? 1u : 0u);
    out->evict_reserve_mb        = (uint32_t)(d->evict_reserve_bytes >> 20);
    out->evict_cnt               = d->evict_cnt;
    out->evict_restore_cnt       = d->evict_restore_cnt;
    out->evict_fails             = d->evict_fails;
    out->evict_pad               = 0u;
    out->evict_bytes             = d->evict_bytes;
    out->evict_restore_bytes     = d->evict_restore_bytes;
    out->evict_active_bytes      = d->evict_active_bytes;
    {
        uint32_t orphan_cnt   = 0u;
        uint64_t ss_bytes     = 0ULL;
        uint64_t orphan_bytes = 0ULL;
        if (d->shared_surfs && d->shared_surf_count > 0u) {
            for (uint32_t i = 0u; i < LS_MAX_SHARED_SURFS; i++) {
                const ls_shared_surf *ss = &d->shared_surfs[i];
                if (!ss->used) continue;
                ss_bytes += ss->size;
                if (ss->kernel_pinned && ss->refcount == 1u) {
                    orphan_cnt++;
                    orphan_bytes += ss->size;
                }
            }
        }
        out->shared_surf_orphan_cnt    = orphan_cnt;
        out->shared_surf_orphan_unpins = d->shared_surf_orphan_unpins;
        out->shared_surf_bytes         = ss_bytes;
        out->shared_surf_orphan_bytes  = orphan_bytes;
    }
    out->vram_bestfit_enabled = (uint32_t)(d->vram_bestfit_enabled ? 1u : 0u);
    out->vram_sg_enabled      = (uint32_t)(d->vram_sg_enabled ? 1u : 0u);
    out->sg_bos               = d->sg_bos;
    out->sg_active            = d->sg_active;
    out->sg_extents           = d->sg_extents;
    out->sg_pad               = 0u;
    out->invis_max_free_bytes = invis_vram_max_free_bytes(d);
    out->epoch_stales         = d->epoch_stales;
    out->epoch_pad            = 0u;
}

uint32_t ls_render_is_busy(const ls_render_dev *d) {
    if (!d || !d->hw_inited || !d->env.vram_cpu_base) return 0u;
    if (d->last_fence > 0u) {
        volatile uint64_t *fp = (volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off);
        if (*fp < d->last_fence) return 1u;
    }
    if (d->gce_inited && d->gce_last_fence > 0u) {
        volatile uint64_t *gp = (volatile uint64_t *)(d->env.vram_cpu_base + d->gce_fence_vram_off);
        if (*gp < d->gce_last_fence) return 1u;
    }
    return 0u;
}

uint32_t ls_render_read_stat(const ls_render_dev *d, int stat_id) {
    if (!d) return 0u;
    switch (stat_id) {
    case LS_STAT_BO_COUNT: {
        uint32_t cnt = 0u;
        for (uint32_t i = 0u; i < LS_MAX_VMS; i++) {
            if (d->vms[i].used) cnt += d->vms[i].bo_count;
        }
        return cnt;
    }
    case LS_STAT_ACTIVE_VMS: {
        uint32_t cnt = 0u;
        for (uint32_t i = 0u; i < LS_MAX_VMS; i++) {
            if (d->vms[i].used) cnt++;
        }
        return cnt;
    }
    case LS_STAT_PT_L2_COUNT: {
        uint32_t cnt = 0u;
        for (uint32_t i = 0u; i < LS_MAX_PT_L2; i++) {
            if (d->pt_l2[i].used) cnt++;
        }
        return cnt;
    }
    case LS_STAT_PT_FREE_PAGES:     return d->pt_free_count;
    case LS_STAT_VRAM_USED_MB:      return (uint32_t)(d->vram_used >> 20);
    case LS_STAT_INVIS_USED_MB:     return (uint32_t)(d->invis_vram_used >> 20);
    case LS_STAT_INVIS_NSPANS:      return d->invis_nspans;
    case LS_STAT_RING_BUSY:         return ls_render_is_busy(d);
    case LS_STAT_SUBMITS:           return (uint32_t)d->submits;
    case LS_STAT_SHARED_SURFS:      return d->shared_surf_count;
    case LS_STAT_RING_WAITS:        return d->ring_wait_hits;
    case LS_STAT_KCMD_WAITS:        return d->kcmd_wait_hits;
    case LS_STAT_PROCID_WAITS:      return d->procid_wait_hits;
    case LS_STAT_SYNCOBJS:          return d->syncobj_count;
    case LS_STAT_SCHED_THROTTLES:   return d->sched_throttles;
    case LS_STAT_SCHED_WS_YIELDS:   return d->sched_ws_yields;
    case LS_STAT_GCE_SUBMITS:       return (uint32_t)d->gce_submits;
    case LS_STAT_CF_ALLOCS:         return d->cf_allocs;
    case LS_STAT_CF_ACTIVE:         return d->cf_active;
    case LS_STAT_CF_CELLS_USED:     return (uint32_t)d->cf_cells_used;
    case LS_STAT_CF_CLEARS:         return d->cf_clears;
    case LS_STAT_CF_FAILS:          return d->cf_fails;
    case LS_STAT_PT_L2_64K: {
        uint32_t cnt = 0u;
        for (uint32_t i = 0u; i < LS_MAX_PT_L2; i++) {
            if (d->pt_l2[i].used && d->pt_l2[i].is_64k) cnt++;
        }
        return cnt;
    }
    case LS_STAT_HUGE_BOS:          return d->huge_bos;
    case LS_STAT_HUGE_ACTIVE:       return d->huge_active;
    case LS_STAT_BANNED_VMS:        return d->banned_vms_total;
    case LS_STAT_BANNED_REJECTS:    return d->banned_cs_rejects;
    case LS_STAT_PAGEOFFS_TILED:    return d->pageoffs_tiled;
    case LS_STAT_EVICT_CNT:         return d->evict_cnt;
    case LS_STAT_EVICT_MB:          return (uint32_t)(d->evict_bytes >> 20);
    case LS_STAT_EVICT_RESTORE_CNT: return d->evict_restore_cnt;
    case LS_STAT_EVICT_ACTIVE_MB:   return (uint32_t)(d->evict_active_bytes >> 20);
    case LS_STAT_EVICT_FAILS:       return d->evict_fails;
    case LS_STAT_SHARED_SURF_MB: {
        uint64_t bytes = 0ULL;
        if (d->shared_surfs && d->shared_surf_count > 0u) {
            for (uint32_t i = 0u; i < LS_MAX_SHARED_SURFS; i++) {
                if (d->shared_surfs[i].used) bytes += d->shared_surfs[i].size;
            }
        }
        return (uint32_t)(bytes >> 20);
    }
    case LS_STAT_SHARED_ORPHAN_CNT: {
        uint32_t cnt = 0u;
        if (d->shared_surfs && d->shared_surf_count > 0u) {
            for (uint32_t i = 0u; i < LS_MAX_SHARED_SURFS; i++) {
                const ls_shared_surf *ss = &d->shared_surfs[i];
                if (ss->used && ss->kernel_pinned && ss->refcount == 1u) cnt++;
            }
        }
        return cnt;
    }
    case LS_STAT_SHARED_ORPHAN_MB: {
        uint64_t bytes = 0ULL;
        if (d->shared_surfs && d->shared_surf_count > 0u) {
            for (uint32_t i = 0u; i < LS_MAX_SHARED_SURFS; i++) {
                const ls_shared_surf *ss = &d->shared_surfs[i];
                if (ss->used && ss->kernel_pinned && ss->refcount == 1u) bytes += ss->size;
            }
        }
        return (uint32_t)(bytes >> 20);
    }
    case LS_STAT_ORPHAN_UNPINS:     return d->shared_surf_orphan_unpins;
    case LS_STAT_SG_BOS:            return d->sg_bos;
    case LS_STAT_SG_ACTIVE:         return d->sg_active;
    case LS_STAT_SG_EXTENTS:        return d->sg_extents;
    case LS_STAT_INVIS_MAX_FREE_MB: return (uint32_t)(invis_vram_max_free_bytes(d) >> 20);
    case LS_STAT_EPOCH_STALES:      return d->epoch_stales;
    default:                        return 0u;
    }
}

void ls_render_drain_idle(ls_render_dev *d, uint32_t max_ms) {
    if (!d || !d->hw_inited || !d->env.vram_cpu_base) return;
    volatile uint64_t *fp = (volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off);
    volatile uint64_t *gp = d->gce_inited
                          ? (volatile uint64_t *)(d->env.vram_cpu_base + d->gce_fence_vram_off)
                          : NULL;
    for (uint32_t ms = 0; ms < max_ms; ms++) {
        int r0_busy = (d->last_fence > 0u && *fp < d->last_fence);
        int r1_busy = (gp != NULL && d->gce_last_fence > 0u && *gp < d->gce_last_fence);
        if (!r0_busy && !r1_busy) break;
        if (g_core_ops.msleep) g_core_ops.msleep(1u);
        else if (d->env.udelay_fn) d->env.udelay_fn(1000u);
        else break;
    }
}

/*
 * GPU Hang Soft-Reset & S3 Wake Hardware Re-Initialization.
 * Grounded directly in Linux KMD:
 *   - lisuan_ring.c:209-264 (lisuan_sched_recover_gpu: gf_reset_hw -> mhb -> bypass -> ring -> init_state)
 *   - lisuan_drv.c:1086-1145 (lisuan_pm_resume: mhb -> cf -> pci_mem_config -> bypass -> ring -> init_state -> dirty VMs)
 */
/* Identify & optionally ban the non-WindowServer VM owning the oldest uncompleted Ring0 job.
 * Must run BEFORE ls_render_drain_idle / ls_gf_reset_hw / clearing job_q & gfx_flight. */
static void ls_render_blame_guilty_locked(ls_render_dev *d, ls_guilty_info *guilty_out) {
    ls_guilty_info info;
    memset(&info, 0, sizeof info);
    if (!d || !d->hw_inited || !d->env.vram_cpu_base) {
        if (guilty_out) *guilty_out = info;
        return;
    }

    uint64_t hw_f = ls_hw_fence_now(d);
    if (hw_f >= d->last_fence) {
        if (guilty_out) *guilty_out = info;
        return;
    }

    uint64_t guilty_owner = 0ULL;
    uint64_t guilty_fence = 0ULL;

    /* Pass 1: strictly FIFO oldest uncompleted Ring0 job in job_q[] (the exact head stalling Ring0) */
    for (uint32_t i = 0u; i < d->job_q_count; i++) {
        const ls_gpu_job *j = &d->job_q[(d->job_q_head + i) % LS_GPU_JOB_Q_CAP];
        if (j->fence > hw_f && j->owner_id != 0ULL) {
            guilty_owner = j->owner_id;
            guilty_fence = j->fence;
            break;
        }
    }
    /* Pass 2: fallback to gfx_flight[] (covers harnesses without now_ns_fn or >64 queued jobs) */
    if (guilty_owner == 0ULL) {
        uint64_t best_f = ~0ULL;
        for (uint32_t i = 0u; i < LS_GFX_FLIGHT_CAP; i++) {
            uint64_t f = d->gfx_flight[i].fence;
            uint64_t o = d->gfx_flight[i].owner_id;
            if (f > hw_f && o != 0ULL && f < best_f) {
                best_f       = f;
                guilty_owner = o;
                guilty_fence = f;
            }
        }
    }

    if (guilty_owner != 0ULL) {
        int exempt = (guilty_owner == LS_BLIT_OWNER_ID ||
                      (d->ws_owner_id != 0ULL && guilty_owner == d->ws_owner_id)) ? 1 : 0;
        ls_vm *vm = find_vm_by_owner(d, guilty_owner);
        if (vm && is_windowserver_name(vm->proc_name)) exempt = 1;

        info.found     = 1u;
        info.owner_id  = guilty_owner;
        info.fence     = guilty_fence;
        info.exempt_ws = (uint8_t)exempt;
        if (vm) {
            info.bsd_pid = vm->bsd_pid;
            copy_proc_name(info.proc_name, vm->proc_name);
        } else if (guilty_owner == LS_BLIT_OWNER_ID) {
            copy_proc_name(info.proc_name, "kernel_blit");
        }
        if (!exempt && vm) {
            vm->hang_count++;
            info.hang_count = vm->hang_count;
            if (d->ban_enabled && d->ban_threshold > 0u && vm->hang_count >= d->ban_threshold) {
                if (!vm->banned) {
                    vm->banned = 1u;
                    d->banned_vms_total++;
                }
                info.banned = 1u;
            }
            d->last_guilty = info;
        } else if (exempt) {
            d->last_guilty = info;
        }
    }
    if (guilty_out) *guilty_out = info;
}

/* Official Linux disp_reg.h:13-16, SR_register.h:76-77/716-738, PLNS_register.h:1546-1556 */
static const uint32_t k_ls_sr_off[4] = { 0x5010u, 0x5210u, 0x5410u, 0x5610u };
#define LS_REG_SR_32_OFF        0x22u /* bit0=Epl0_Rst, bit1=Epl1_Rst */
#define LS_REG_SR_38_OFF        0x28u /* bit1=Vga_Scrn_Off, bit2=Vga_Std_Scrnoff */
#define LS_SR_32_EPL_RST_MASK   0x03u
#define LS_SR_38_SCRN_OFF_MASK  0x06u
#define LS_REG_PLNS_2C_BASE     0x90b0u /* + (crtc << 12), bits 24:0 = Rback_Hcounter/Rback_Vcounter */
#define LS_PLNS_2C_HV_MASK      0x01ffffffu

static uint8_t ls_default_mmio_r8(const volatile uint8_t *addr) {
    return *addr;
}
static void ls_default_mmio_w8(volatile uint8_t *addr, uint8_t val) {
    *addr = val;
}

static inline void ls_reset_udelay(const ls_render_dev *d, uint32_t us) {
    if (d->env.udelay_fn) d->env.udelay_fn(us);
    else if (g_core_ops.udelay) g_core_ops.udelay(us);
}

/* Exact match to Linux disp_crtc.c:184-203 (G100 A0 patch: SR_32->SR_38 on OFF, SR_38->SR_32 on ON). */
static void ls_crtc_dpms_set(uint8_t *mmio, uint32_t crtc_idx, int enable,
                             uint8_t (*r8)(const volatile uint8_t *),
                             void (*w8)(volatile uint8_t *, uint8_t)) {
    if (!mmio || crtc_idx >= 4u) return;
    uint32_t off32 = k_ls_sr_off[crtc_idx] + LS_REG_SR_32_OFF;
    uint32_t off38 = k_ls_sr_off[crtc_idx] + LS_REG_SR_38_OFF;
    uint8_t sr38 = r8(mmio + off38);
    uint8_t sr32 = r8(mmio + off32);
    if (!enable) {
        sr32 |= LS_SR_32_EPL_RST_MASK;
        sr38 |= LS_SR_38_SCRN_OFF_MASK;
        w8(mmio + off32, sr32);
        w8(mmio + off38, sr38);
    } else {
        sr38 &= (uint8_t)~LS_SR_38_SCRN_OFF_MASK;
        sr32 &= (uint8_t)~LS_SR_32_EPL_RST_MASK;
        w8(mmio + off38, sr38);
        w8(mmio + off32, sr32);
    }
}

/* Read-only detection of live scanning CRTCs (0..3):
 * Requires SR_38 screen-on ((sr38 & 0x06) == 0) AND PLNS_2C H/V scanout counter ticking over 40 us
 * (with a 60 us retry if hint_mask suggests the pipe was recently active). Never stalls on off/unused pipes. */
static uint8_t ls_detect_active_crtcs(const ls_render_dev *d, uint8_t hint_mask,
                                      uint8_t (*r8)(const volatile uint8_t *)) {
    if (!d || !d->env.mmio_base || !g_core_ops.mmio_r32) return 0u;
    uint8_t *mmio = d->env.mmio_base;
    uint8_t  sr38[4];
    uint32_t hv0[4];
    uint8_t  cand_mask = 0u;

    for (uint32_t i = 0u; i < 4u; i++) {
        sr38[i] = r8(mmio + k_ls_sr_off[i] + LS_REG_SR_38_OFF);
        hv0[i]  = g_core_ops.mmio_r32(mmio + LS_REG_PLNS_2C_BASE + (i << 12));
        if (sr38[i] == 0xffu || hv0[i] == 0xffffffffu) continue;
        if ((sr38[i] & LS_SR_38_SCRN_OFF_MASK) == 0u) {
            cand_mask |= (uint8_t)(1u << i);
        }
    }
    if (cand_mask == 0u) return 0u;

    ls_reset_udelay(d, 40u);
    uint8_t active_mask = 0u;
    uint8_t retry_mask  = 0u;
    for (uint32_t i = 0u; i < 4u; i++) {
        if ((cand_mask & (1u << i)) == 0u) continue;
        uint32_t hv1 = g_core_ops.mmio_r32(mmio + LS_REG_PLNS_2C_BASE + (i << 12));
        if (hv1 == 0xffffffffu) continue;
        if (((hv1 ^ hv0[i]) & LS_PLNS_2C_HV_MASK) != 0u) {
            active_mask |= (uint8_t)(1u << i);
        } else if (hint_mask & (1u << i)) {
            retry_mask |= (uint8_t)(1u << i);
        }
    }
    if (retry_mask != 0u) {
        ls_reset_udelay(d, 60u);
        for (uint32_t i = 0u; i < 4u; i++) {
            if ((retry_mask & (1u << i)) == 0u) continue;
            uint32_t hv2 = g_core_ops.mmio_r32(mmio + LS_REG_PLNS_2C_BASE + (i << 12));
            if (hv2 != 0xffffffffu && (((hv2 ^ hv0[i]) & LS_PLNS_2C_HV_MASK) != 0u)) {
                active_mask |= (uint8_t)(1u << i);
            }
        }
    }
    return active_mask;
}

int ls_render_recover_gpu_v2(ls_render_dev *d, int do_hw_reset, int ban_guilty,
                             const ls_reset_opts *opts, ls_guilty_info *guilty_out,
                             ls_reset_diag *diag_out) {
    ls_reset_diag diag;
    memset(&diag, 0, sizeof diag);
    diag.wait_vblank_crtc = 0xffu;

    if (guilty_out) memset(guilty_out, 0, sizeof *guilty_out);
    if (!d || !d->hw_inited || !d->env.mmio_base || !d->env.vram_cpu_base) {
        if (diag_out) *diag_out = diag;
        return 0;
    }

    uint8_t (*r8)(const volatile uint8_t *) = (opts && opts->mmio_r8_fn) ? opts->mmio_r8_fn : ls_default_mmio_r8;
    void    (*w8)(volatile uint8_t *, uint8_t) = (opts && opts->mmio_w8_fn) ? opts->mmio_w8_fn : ls_default_mmio_w8;

    if (do_hw_reset && ban_guilty) {
        ls_render_blame_guilty_locked(d, guilty_out);
    }

    /* 0. Drain any in-flight Ring0 jobs cleanly before resetting (short 20 ms cap on hang timeout;
     *    full 200 ms on manual/S3 reset). */
    ls_render_drain_idle(d, (do_hw_reset && ban_guilty) ? 20u : 200u);

    uint8_t dpms_off_mask = 0u;
    if (do_hw_reset) {
        /* 1.3.64 Match Linux lisuan_ring.c:216-232:
         * Keep first live CRTC active for VBlank-synced reset; briefly DPMS-off any secondary live CRTCs
         * so dual-display scanout bursts cannot collide with MHB/engine reset (0x22cd60/64, 0x22d010/14). */
        uint8_t active_mask = ls_detect_active_crtcs(d, opts ? opts->active_crtc_hint_mask : 0u, r8);
        uint8_t wait_crtc   = 0xffu;
        for (uint32_t ci = 0u; ci < 4u; ci++) {
            if ((active_mask & (1u << ci)) == 0u) continue;
            if (wait_crtc == 0xffu) {
                wait_crtc = (uint8_t)ci;
            } else if (opts && opts->allow_dpms_quiesce) {
                ls_crtc_dpms_set(d->env.mmio_base, ci, 0, r8, w8);
                dpms_off_mask |= (uint8_t)(1u << ci);
            }
        }
        diag.active_crtc_mask = active_mask;
        diag.wait_vblank_crtc = wait_crtc;
        diag.dpms_off_mask    = dpms_off_mask;

        ls_gf_reset_hw(d->env.mmio_base, 0u, 0u, wait_crtc);
        /* Undo ls_gf_reset_hw's premature ls_gf_interrupt_enable(0x3c800051, incl. VPU bits)
         * until MHB/bypass/VPU/MSI reinit completes cleanly (lsdrm_drv.c:115-135). */
        ls_gf_interrupt_disable(d->env.mmio_base, 0u);
    }

    uint32_t vram_mb = (uint32_t)((d->env.total_vram_size ? d->env.total_vram_size : (12ULL << 30)) >> 20);
    uint32_t mhb_num = d->env.mhb_num ? d->env.mhb_num : 6u;
    ls_gf_hw_mhb_init(d->env.mmio_base, vram_mb,
                      d->cf_cl_base, d->cf_cl_size,
                      d->env.mhu_disable_mask,
                      (int)mhb_num, false);
    ls_gf_map_cf_buffer(d->env.mmio_base);
    if (!do_hw_reset || d->env.init_mhb_pci) {
        ls_gf_pci_mem_config_init(d->env.mmio_base, d->cg_enabled != 0, false);
    }

    /* Program bypass window & VF0 FB limit — EXACT match to ls_render_hw_init:972-975 */
    ls_gf_set_mmu_bypass_begin(d->env.mmio_base, (uint32_t)(d->bypass_start >> 20));
    ls_gf_set_mmu_bypass_end(d->env.mmio_base, (uint32_t)((d->bypass_end >> 20) - 1ULL));
    ls_gf_mmu_bypass_inv(d->env.mmio_base);
    ls_gf_set_mhb_fb_vf(d->env.mmio_base, 0, vram_mb);

    if (do_hw_reset) {
        /* Clear any stale MHB/PHB page-fault latches before restoring display & re-arming IRQs */
        ls_gf_mhb_fault_summary mhb_sum;
        ls_gf_handle_mhb_irq(d->env.mmio_base, 0u, 0u, mhb_num, &mhb_sum);
        diag.mhb_pf_cleared = mhb_sum.pf_count;
        diag.mhb_cl_cleared = mhb_sum.cl_ill_count;

        /* Restore secondary active CRTCs immediately after MHB + bypass are live (lisuan_ring.c:247-250) */
        for (uint32_t ci = 0u; ci < 4u; ci++) {
            if (dpms_off_mask & (1u << ci)) {
                ls_crtc_dpms_set(d->env.mmio_base, ci, 1, r8, w8);
            }
        }
    }

    /* Unbind all hw_pid_vm slots so next submit cleanly re-binds L0 PTE + full TLB invalidate */
    for (int pid = 1; pid <= LS_HW_PROCID_MAX; pid++) {
        int vm_idx = d->hw_pid_vm[pid];
        if (vm_idx >= 0 && vm_idx < LS_MAX_VMS && d->vms[vm_idx].used) {
            d->vms[vm_idx].procid = 0;
        }
        d->hw_pid_vm[pid]        = -1;
        d->hw_pid_fence[pid]     = 0;
        d->hw_pid_fence_gce[pid] = 0;
        d->hw_pid_vpu_pins[pid]  = 0;
        d->hw_pid_lru[pid]       = 0;
    }
    d->chip_epoch_inited = 0u;
    for (uint8_t i = 0; i < LS_MAX_VMS; i++) {
        if (d->vms[i].used) {
            d->vms[i].dirty_l0     = 1;
            d->vms[i].dirty_l1     = 1;
            d->vms[i].dirty_l2     = 1;
            d->vms[i].dirty_bypass = 1;
            if (d->vms[i].owner_id != LS_BLIT_OWNER_ID) {
                d->vms[i].reset_epoch_needed = 1u;
            }
            d->vms[i].va_unmap_gen++;
            if (d->vms[i].va_unmap_gen == 0ULL) d->vms[i].va_unmap_gen = 1ULL;
        }
    }
    notify_va_inv(d, 0ULL, 0ULL, 0ULL, 1);

    /* 1.3.64 Optional post-MHB hook (VPU reinit + MSI sync/arm) BEFORE Ring0/Ring1 reinit
     * (matches lsdrm_drv.c:125-135 & lsdrm_sched.c:308-351). */
    if (opts && opts->post_mhb_cb) {
        opts->post_mhb_cb(opts->post_mhb_ctx);
    }

    /* Re-init GFX Ring0 & GCE Copy Ring1 (lisuan_ring.c:259-262, gf_ringbuffer.c:257-261) */
    memset(d->env.vram_cpu_base + d->ring0_vram_off, 0, LS_RING_SIZE);
    __sync_synchronize();
    d->ring0_tail = 0;
    ls_gf_reset_tlb_seq();
    ls_gf_reset_ifence_seq();
    ls_gf_init_rb_hw(0, d->env.mmio_base, false,
                     d->ring0_bypass_va >> LS_PAGE_SHIFT, LS_RING_SIZE,
                     &d->ring0_mmio_start, &d->ring0_mmio_size,
                     &d->ring0_mmio_head,  &d->ring0_mmio_tail);

    if (d->gce_inited) {
        memset(d->env.vram_cpu_base + d->ring1_vram_off, 0, LS_RING_SIZE);
        __sync_synchronize();
        d->ring1_tail = 0;
        ls_gf_init_rb_hw(1, d->env.mmio_base, false,
                         d->ring1_bypass_va >> LS_PAGE_SHIFT, LS_RING_SIZE,
                         &d->ring1_mmio_start, &d->ring1_mmio_size,
                         &d->ring1_mmio_head,  &d->ring1_mmio_tail);
        *(volatile uint64_t *)(d->env.vram_cpu_base + d->gce_fence_vram_off) = d->gce_last_fence;
        d->gce_cmd_slot = 0u;
        memset(d->gce_cmd_slot_fence, 0, sizeof d->gce_cmd_slot_fence);
    }

    if (d->cmd_tmpl) {
        uint32_t init_buf[48];
        memset(init_buf, 0, sizeof init_buf);
        uint32_t *ip = init_buf;
        ls_gf_hw_get_init_gpu_state_cmds(&ip, d->cmd_tmpl, false, false);
        ring0_push_bytes(d, (const uint8_t *)init_buf, (uint32_t)sizeof(init_buf));
    }

    /* 1.3.64 Post-reset Ring0 liveness verification: prove Ring0 actually fetched init_buf (192 B)
     * before declaring rc=0; if Ring0 remains wedged, return -EIO so callers never falsely blame
     * innocent apps 5 s later. */
    if (do_hw_reset && opts && opts->verify_ring0_liveness &&
        d->cmd_tmpl && d->ring0_mmio_head && g_core_ops.mmio_r32) {
        uint32_t expect_tail = d->ring0_tail;
        uint32_t max_ms      = opts->liveness_timeout_ms ? opts->liveness_timeout_ms : 200u;
        uint32_t elapsed_us  = 0u;
        uint32_t head        = g_core_ops.mmio_r32(d->ring0_mmio_head);
        uint8_t  alive       = (head >= expect_tail && head < LS_RING_SIZE) ? 1u : 0u;
        if (!alive && head != 0xffffffffu) {
            /* Fast 50 us poll up to 2 ms (typical silicon consumes 192 B in <100 us) */
            for (uint32_t i = 0u; i < 40u; i++) {
                ls_reset_udelay(d, 50u);
                elapsed_us += 50u;
                head = g_core_ops.mmio_r32(d->ring0_mmio_head);
                if (head == 0xffffffffu) break;
                if (head >= expect_tail && head < LS_RING_SIZE) { alive = 1u; break; }
            }
            /* Slow 1 ms poll up to max_ms */
            uint32_t rem_ms = (max_ms > 2u) ? (max_ms - 2u) : 0u;
            for (uint32_t ms = 0u; !alive && head != 0xffffffffu && ms < rem_ms; ms++) {
                if (g_core_ops.msleep) g_core_ops.msleep(1u);
                else ls_reset_udelay(d, 1000u);
                elapsed_us += 1000u;
                head = g_core_ops.mmio_r32(d->ring0_mmio_head);
                if (head == 0xffffffffu) break;
                if (head >= expect_tail && head < LS_RING_SIZE) { alive = 1u; break; }
            }
            /* 1.3.72 Advancing-head grace window: if Ring0 head made forward progress (> 0)
             * into init_buf [1..expect_tail-1] during the initial max_ms window (e.g. live
             * 128/192 B while MHB/GL2 finishes post-fault drain), grant one extra max_ms window
             * rather than cutting off an actively-recovering Ring0 and causing a cascading reset. */
            if (!alive && head != 0xffffffffu && head > 0u && head < expect_tail) {
                for (uint32_t ms = 0u; !alive && head != 0xffffffffu && ms < max_ms; ms++) {
                    if (g_core_ops.msleep) g_core_ops.msleep(1u);
                    else ls_reset_udelay(d, 1000u);
                    elapsed_us += 1000u;
                    head = g_core_ops.mmio_r32(d->ring0_mmio_head);
                    if (head == 0xffffffffu) break;
                    if (head >= expect_tail && head < LS_RING_SIZE) { alive = 1u; break; }
                }
            }
        }
        diag.liveness_checked = 1u;
        diag.liveness_ok      = alive;
        diag.ring0_head_after = head;
        diag.ring0_tail_after = expect_tail;
        diag.liveness_us      = elapsed_us;
        if (!alive) {
            if (diag_out) *diag_out = diag;
            return -EIO;
        }
    }

    /* Mark Ring0 fence caught up so subsequent waits/blits proceed cleanly */
    *(volatile uint64_t *)(d->env.vram_cpu_base + d->fence_vram_off) = d->last_fence;
    d->kcmd_cursor = 0u;
    if (d->kcmd_slot_fence) memset(d->kcmd_slot_fence, 0, sizeof(uint64_t) * LS_KCMD_SLOTS);
    memset(d->gfx_flight, 0, sizeof d->gfx_flight);
    d->gfx_flight_pos = 0u;
    d->sched_recent_owner[0] = 0ULL;
    d->sched_recent_owner[1] = 0ULL;
    d->sched_recent_ts[0]    = 0ULL;
    d->sched_recent_ts[1]    = 0ULL;
    d->pending_wait_fence    = 0ULL;
    d->pending_wait_is_gce   = 0u;
    d->ws_last_fence         = 0ULL;
    d->ws_last_submit_ts     = 0ULL;
    ls_gpu_time_retire(d);
    d->job_q_head  = 0u;
    d->job_q_count = 0u;
    cf_defer_drain_locked(d, 1);

    /* Advance all pending user sync objects & DRM syncobjs so waiters (e.g. WindowServer / Vulkan)
     * unblock immediately after GPU soft-reset instead of hitting a 40s watchdog timeout. */
    syncobj_retire_all_on_reset(d);
    for (uint32_t i = 0; i < LS_MAX_SYNCS; i++) {
        if (d->syncs[i].used && d->syncs[i].last_signaled_val > 0) {
            volatile uint64_t *fv = (volatile uint64_t *)(d->env.vram_cpu_base + d->syncs[i].vram_off);
            if (*fv < d->syncs[i].last_signaled_val) {
                *fv = d->syncs[i].last_signaled_val;
            }
        }
    }
    __sync_synchronize();
    if (diag_out) *diag_out = diag;
    return 0;
}

int ls_render_recover_gpu_ex(ls_render_dev *d, int do_hw_reset, int ban_guilty, ls_guilty_info *guilty_out) {
    return ls_render_recover_gpu_v2(d, do_hw_reset, ban_guilty, NULL, guilty_out, NULL);
}

int ls_render_recover_gpu(ls_render_dev *d, int do_hw_reset) {
    return ls_render_recover_gpu_v2(d, do_hw_reset, 0, NULL, NULL, NULL);
}

uint32_t ls_render_fault_offline_syncs(ls_render_dev *d, int pci_alive) {
    if (!d) return 0u;
    syncobj_retire_all_on_reset(d);
    uint32_t saturated = 0u;
    if (pci_alive && d->env.vram_cpu_base) {
        for (uint32_t i = 0u; i < LS_MAX_SYNCS; i++) {
            if (!d->syncs[i].used) continue;
            volatile uint64_t *fv = (volatile uint64_t *)(d->env.vram_cpu_base + d->syncs[i].vram_off);
            *fv = UINT64_MAX;
            d->syncs[i].last_signaled_val = UINT64_MAX;
            saturated++;
        }
        __sync_synchronize();
    }
    return saturated;
}

/* ---- Stage 5 Hardware DMA Blit Engine (IOSurface host RAM -> BAR0 GOP scanout) ---- */
static int blit_ensure_vm(ls_render_dev *d) {
    if (d->blit_vm_ready) return 0;
    uint8_t vm_idx = 0;
    ls_vm *vm = vm_get_or_alloc(d, LS_BLIT_OWNER_ID, &vm_idx);
    if (!vm) return -ENOMEM;

    /* Map entire BAR0 GOP scanout reserve [0 .. vram_reserve_low) ONCE at LS_BLIT_DST_BASE_VA */
    uint64_t dst_bytes = align_up(d->env.vram_reserve_low, LS_PAGE_SIZE);
    if (dst_bytes == 0 || dst_bytes > d->env.visual_vram_size) dst_bytes = d->env.visual_vram_size;
    ls_bo dst_bo;
    memset(&dst_bo, 0, sizeof dst_bo);
    dst_bo.vram_off = 0;
    dst_bo.size     = dst_bytes;
    int rc = pt_map_bo_range(d, vm, vm_idx, LS_BLIT_DST_BASE_VA, &dst_bo, dst_bytes, 0, 0);
    if (rc != 0) return rc;

    d->blit_vm_idx   = vm_idx;
    d->blit_vm_ready = 1;
    return 0;
}

int ls_render_blit_submit(ls_render_dev *d, uint32_t surf_id, uint64_t bytes, uint64_t dst_vram_off,
                          ls_page_pa_cb page_pa_fn, void *page_ctx,
                          uint64_t *target_fence_out, uint64_t *fence_vram_off_out) {
    if (!d || !d->hw_inited || !bytes || (bytes & 3u) || bytes > LS_BLIT_SLOT_STRIDE || !page_pa_fn)
        return -EINVAL;
    uint64_t dst_limit = d->env.vram_reserve_low ? d->env.vram_reserve_low : d->env.visual_vram_size;
    if (dst_vram_off + bytes > dst_limit) return -EINVAL;

    int rc = blit_ensure_vm(d);
    if (rc != 0) return rc;

    uint64_t npages = (bytes + LS_PAGE_SIZE - 1ULL) / LS_PAGE_SIZE;
    uint64_t first_pa = page_pa_fn(page_ctx, 0);
    uint64_t last_pa  = page_pa_fn(page_ctx, npages - 1ULL);
    if (!first_pa || !last_pa || (first_pa >> 40) || (last_pa >> 40)) return -EFAULT;

    ls_vm *vm = &d->vms[d->blit_vm_idx];
    int hit = -1;
    for (int i = 0; i < LS_BLIT_SLOTS; i++) {
        ls_blit_slot *s = &d->blit_slots[i];
        if (s->used && s->surf_id == surf_id && s->bytes == bytes &&
            s->first_pa == first_pa && s->last_pa == last_pa) {
            hit = i;
            break;
        }
    }

    int slot_idx = hit;
    if (slot_idx < 0) {
        /* Prefer unused slot, else LRU slot (wait for its last_fence before remapping) */
        for (int i = 0; i < LS_BLIT_SLOTS; i++) {
            if (!d->blit_slots[i].used) { slot_idx = i; break; }
        }
        if (slot_idx < 0) {
            slot_idx = 0;
            uint64_t best = d->blit_slots[0].lru_tick;
            for (int i = 1; i < LS_BLIT_SLOTS; i++) {
                if (d->blit_slots[i].lru_tick < best) {
                    best = d->blit_slots[i].lru_tick;
                    slot_idx = i;
                }
            }
            wait_ring0_fence(d, d->blit_slots[slot_idx].last_fence);
        }

        uint64_t slot_va = LS_BLIT_SRC_BASE_VA + (uint64_t)slot_idx * LS_BLIT_SLOT_STRIDE;
        uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
        ls_pt_l2 *pt2 = NULL;
        for (uint64_t p = 0; p < npages; p++) {
            uint64_t pa = page_pa_fn(page_ctx, p);
            if (!pa || (pa >> 40)) {
                d->blit_slots[slot_idx].used = 0;
                return -EFAULT;
            }
            uint64_t va = slot_va + p * LS_PAGE_SIZE;
            uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
            uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
            uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
            if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
                pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
                if (!pt2) {
                    d->blit_slots[slot_idx].used = 0;
                    return -ENOMEM;
                }
                prev_l0 = l0;
                prev_l1 = l1;
            }
            uint32_t pte = 0;
            ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 1 /* sysmem */, 1 /* snoop */,
                                         (uint32_t)((pa >> LS_PAGE_SHIFT) & 0xFFFFFFFu));
            vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
        }
        vm->dirty_l2 = 1;
        d->blit_slots[slot_idx].used     = 1;
        d->blit_slots[slot_idx].surf_id  = surf_id;
        d->blit_slots[slot_idx].bytes    = bytes;
        d->blit_slots[slot_idx].first_pa = first_pa;
        d->blit_slots[slot_idx].last_pa  = last_pa;
    }

    d->blit_slots[slot_idx].lru_tick = ++d->blit_lru_tick;
    uint64_t src_va = LS_BLIT_SRC_BASE_VA + (uint64_t)slot_idx * LS_BLIT_SLOT_STRIDE;
    uint64_t dst_va = LS_BLIT_DST_BASE_VA + dst_vram_off;

    /* Emit 20..40 B raw_blit + 56 B ifence_wait into rotating 256 B slot in blit_cmd_vram_off */
    uint32_t cmd_off = (d->blit_cmd_slot & 15u) * 256u;
    d->blit_cmd_slot = (d->blit_cmd_slot + 1u) & 15u;
    uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->blit_cmd_vram_off + cmd_off);
    uint32_t *cp0 = cp;
    ls_gf_hw_get_raw_blit_cmds(&cp, 0, src_va, dst_va, (uint32_t)bytes, NULL, false);
    ls_gf_hw_get_ifence_wait_cmds(&cp, 0, d->dummy_bypass_va, false);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);

    ls_dma_info_uapi dma;
    memset(&dma, 0, sizeof dma);
    dma.dma_gpu_va       = d->blit_cmd_bypass_va + cmd_off;
    dma.dma_size_in_byte = cmd_bytes;
    dma.idb_type         = 0;
    dma.idb1_index       = (uint32_t)-1;

    uint64_t acct_owner = (d->cur_bsd_pid > 0 && d->cur_owner_id != 0ULL && find_vm_by_owner(d, d->cur_owner_id))
                        ? d->cur_owner_id : LS_BLIT_OWNER_ID;
    rc = ring0_submit_dmas_ex(d, vm, d->blit_vm_idx, &dma, 1, acct_owner, LS_GPU_JOB_BLIT, 4096u);
    if (rc != 0) return rc;

    d->blit_slots[slot_idx].last_fence = d->last_fence;
    if (target_fence_out)   *target_fence_out   = d->last_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->fence_vram_off;
    return 0;
}

int ls_render_blit_vram_submit(ls_render_dev *d, uint32_t surf_id, uint64_t src_vram_off,
                               uint64_t bytes, uint64_t dst_vram_off,
                               uint64_t *target_fence_out, uint64_t *fence_vram_off_out) {
    if (!d || !d->hw_inited || bytes == 0 || bytes > LS_BLIT_SLOT_STRIDE) return -EINVAL;
    if ((src_vram_off & (LS_PAGE_SIZE - 1u)) != 0) return -EINVAL;
    uint64_t total_vram = d->env.total_vram_size ? d->env.total_vram_size : (12ULL << 30);
    if (src_vram_off + bytes > total_vram) return -EINVAL;
    if (dst_vram_off + bytes > d->env.vram_reserve_low) return -EINVAL;

    /* 1.3.19 Fast path: offload VRAM->BAR0 scanout copy onto independent hardware GCE Copy Ring1
     * (RB_INDEX_GCE, procid=0, 1:1 bypass VAs) — runs in full hardware parallel with Ring0 3D/Compute! */
    if (d->gce_blit_enabled && d->gce_inited && (((src_vram_off | dst_vram_off) & 0xffULL) == 0ULL)) {
        if (ring1_submit_gce_bypass_blit(d, src_vram_off, dst_vram_off, bytes,
                                         target_fence_out, fence_vram_off_out) == 0) {
            return 0;
        }
    }

    int rc = blit_ensure_vm(d);
    if (rc != 0) return rc;
    ls_vm *vm = &d->vms[d->blit_vm_idx];

    uint64_t npages   = (bytes + LS_PAGE_SIZE - 1u) >> LS_PAGE_SHIFT;
    uint64_t first_pa = src_vram_off;
    uint64_t last_pa  = src_vram_off + (npages - 1u) * LS_PAGE_SIZE;
    uint32_t vkey     = surf_id | 0x80000000u; /* distinct from sysmem surf_id key */

    int slot_idx = -1;
    for (int i = 0; i < LS_BLIT_SLOTS; i++) {
        if (d->blit_slots[i].used &&
            d->blit_slots[i].surf_id == vkey &&
            d->blit_slots[i].bytes == bytes &&
            d->blit_slots[i].first_pa == first_pa &&
            d->blit_slots[i].last_pa == last_pa) {
            slot_idx = i;
            break;
        }
    }

    if (slot_idx < 0) {
        for (int i = 0; i < LS_BLIT_SLOTS; i++) {
            if (!d->blit_slots[i].used) { slot_idx = i; break; }
        }
        if (slot_idx < 0) {
            slot_idx = 0;
            uint64_t best = d->blit_slots[0].lru_tick;
            for (int i = 1; i < LS_BLIT_SLOTS; i++) {
                if (d->blit_slots[i].lru_tick < best) {
                    best = d->blit_slots[i].lru_tick;
                    slot_idx = i;
                }
            }
            wait_ring0_fence(d, d->blit_slots[slot_idx].last_fence);
        }

        uint64_t slot_va = LS_BLIT_SRC_BASE_VA + (uint64_t)slot_idx * LS_BLIT_SLOT_STRIDE;
        uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
        ls_pt_l2 *pt2 = NULL;
        for (uint64_t p = 0; p < npages; p++) {
            uint64_t pa = src_vram_off + p * LS_PAGE_SIZE;
            uint64_t va = slot_va + p * LS_PAGE_SIZE;
            uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
            uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
            uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
            if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
                pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
                if (!pt2) {
                    d->blit_slots[slot_idx].used = 0;
                    return -ENOMEM;
                }
                prev_l0 = l0;
                prev_l1 = l1;
            }
            uint32_t pte = 0;
            uint64_t pfn = pa >> LS_PAGE_SHIFT;
            uint32_t pa_enc = (uint32_t)((pfn << 2) & 0x7FFFFFCu); /* VRAM L2 PTE encoding (line 576) */
            ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* VRAM */, 0 /* no snoop */, pa_enc);
            vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
        }
        vm->dirty_l2 = 1;
        d->blit_slots[slot_idx].used     = 1;
        d->blit_slots[slot_idx].surf_id  = vkey;
        d->blit_slots[slot_idx].bytes    = bytes;
        d->blit_slots[slot_idx].first_pa = first_pa;
        d->blit_slots[slot_idx].last_pa  = last_pa;
    }

    d->blit_slots[slot_idx].lru_tick = ++d->blit_lru_tick;
    uint64_t src_va = LS_BLIT_SRC_BASE_VA + (uint64_t)slot_idx * LS_BLIT_SLOT_STRIDE;
    uint64_t dst_va = LS_BLIT_DST_BASE_VA + dst_vram_off;

    uint32_t cmd_off = (d->blit_cmd_slot & 15u) * 256u;
    d->blit_cmd_slot = (d->blit_cmd_slot + 1u) & 15u;
    uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->blit_cmd_vram_off + cmd_off);
    uint32_t *cp0 = cp;
    ls_gf_hw_get_raw_blit_cmds(&cp, 0, src_va, dst_va, (uint32_t)bytes, NULL, true);
    /* Pass enable_gl2=false so the 56B hardware pipe-drain ifence_wait actually emits before Ring0 fence! */
    ls_gf_hw_get_ifence_wait_cmds(&cp, 0, d->dummy_bypass_va, false);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);

    ls_dma_info_uapi dma;
    memset(&dma, 0, sizeof dma);
    dma.dma_gpu_va       = d->blit_cmd_bypass_va + cmd_off;
    dma.dma_size_in_byte = cmd_bytes;
    dma.idb_type         = 0;
    dma.idb1_index       = (uint32_t)-1;

    uint64_t acct_owner = (d->cur_bsd_pid > 0 && d->cur_owner_id != 0ULL && find_vm_by_owner(d, d->cur_owner_id))
                        ? d->cur_owner_id : LS_BLIT_OWNER_ID;
    rc = ring0_submit_dmas_ex(d, vm, d->blit_vm_idx, &dma, 1, acct_owner, LS_GPU_JOB_BLIT, 4096u);
    if (rc != 0) return rc;

    d->blit_slots[slot_idx].last_fence = d->last_fence;
    if (target_fence_out)   *target_fence_out   = d->last_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->fence_vram_off;
    return 0;
}

/* 1.3.48 Ring1 GCE 2D Hardware Detile: 2D Tiled shared VRAM surface -> linear BAR0 GOP scanout.
 * Reuses the verified Stage 2A GCE 2D detile path (libvulkan_gf.so:0x197150, gf_job.c:353-434,
 * ls_render_pageoff_submit) with VRAM L2 PTEs on both LS_PAGEOFF_SRC_VA and LS_PAGEOFF_DST_VA,
 * guaranteeing zero black-screen fallback if any 2D Tiled surfshare surface is presented to scanout. */
int ls_render_blit_tiled_shared_submit(ls_render_dev *d, uint32_t surf_id, uint64_t bytes,
                                       uint64_t dst_vram_off,
                                       uint64_t *target_fence_out, uint64_t *fence_vram_off_out) {
    if (!d || !d->hw_inited || !d->gce_inited || !d->cmd_tmpl || !d->env.vram_cpu_base)
        return -ENOTSUP;
    if (!surf_id || bytes == 0ULL || (bytes & 3u) || bytes > LS_PAGEOFF_MAX_BYTES)
        return -EINVAL;
    if ((dst_vram_off & (LS_PAGE_SIZE - 1u)) != 0ULL || dst_vram_off + bytes > d->env.vram_reserve_low)
        return -EINVAL;

    int ss_idx = shared_surf_find_slot(d, surf_id, 0u);
    if (ss_idx < 0) return -ENOENT;
    const ls_shared_surf ss_copy = d->shared_surfs[ss_idx];
    if (!ss_copy.is_tiled || !ss_copy.width || !ss_copy.height || !ss_copy.bpp ||
        !ss_copy.row_pitch || !ss_copy.pru_gce_fmt)
        return -EINVAL;
    uint64_t ss_size = ss_copy.size;
    if (ss_size == 0ULL || ss_size > LS_PAGEOFF_MAX_BYTES) return -EINVAL;
    if ((uint64_t)ss_copy.row_pitch * (uint64_t)ss_copy.height != bytes) return -EINVAL;

    int rc = blit_ensure_vm(d);
    if (rc != 0) return rc;
    ls_vm *vm = &d->vms[d->blit_vm_idx];

    /* 1.3.49 Lock-free producer/pageoff fence checks: wait ONLY on this surface's recorded
     * producer fence (or WindowServer's own latest Ring0 fence), NEVER on global d->last_fence
     * (which would stall scanout blits behind unrelated heavy WebGL/3D Ring0 submits while holding gLock!).
     * Any unretired fence returns -EAGAIN so lsdrm.cpp unlocks gLock and sleeps via MSI IRQ. */
    uint64_t need_r0 = ss_copy.last_writer_fence ? ss_copy.last_writer_fence : d->ws_last_fence;
    if (need_r0 > 0ULL && ls_hw_fence_now(d) < need_r0) {
        d->pending_wait_fence  = need_r0;
        d->pending_wait_is_gce = 0u;
        return -EAGAIN;
    }
    if (d->pageoff_last_fence > 0ULL && ls_hw_fence_now(d) < d->pageoff_last_fence) {
        d->pending_wait_fence  = d->pageoff_last_fence;
        d->pending_wait_is_gce = 0u;
        return -EAGAIN;
    }
    if (d->pageoff_gce_last_fence > 0ULL && ls_gce_fence_now(d) < d->pageoff_gce_last_fence) {
        d->pending_wait_fence  = d->pageoff_gce_last_fence;
        d->pending_wait_is_gce = 1u;
        return -EAGAIN;
    }

    int pid = vm_acquire_hw_procid(d, vm, d->blit_vm_idx);
    if (pid < 0) return pid;

    uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(1u, false, LS_GF_CMD_TYPE_GCE);
    uint32_t rb_bytes  = rb_dwords * 4u;
    if (rb_bytes > 512u) return -EINVAL;

    uint32_t slot = d->gce_cmd_slot & (LS_GCE_CMD_SLOTS - 1u);
    if (d->gce_cmd_slot_fence[slot] > 0ULL && ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) {
        d->pending_wait_fence  = d->gce_cmd_slot_fence[slot];
        d->pending_wait_is_gce = 1u;
        return -EAGAIN;
    }
    int sp_rc = ring1_check_space(d, rb_bytes);
    if (sp_rc != 0) {
        if (sp_rc == -EAGAIN) {
            uint64_t gf = (d->gce_last_fence > 0ULL && ls_gce_fence_now(d) < d->gce_last_fence) ? d->gce_last_fence : 0ULL;
            d->pending_wait_fence  = gf;
            d->pending_wait_is_gce = (gf > 0ULL) ? 1u : 0u;
        }
        return sp_rc;
    }

    /* Map 2D Tiled shared VRAM source -> LS_PAGEOFF_SRC_VA (supports single-extent & 64K SG extents) */
    uint64_t src_npages = (ss_size + LS_PAGE_SIZE - 1ULL) >> LS_PAGE_SHIFT;
    uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
    const ls_vram_extent *ss_exts = (ss_copy.vram_nextents >= 2u) ? ss_copy.vram_extents : NULL;
    uint16_t ext_i = 0u;
    uint64_t ext_pos = 0ULL;
    ls_pt_l2 *pt2 = NULL;
    for (uint64_t p = 0; p < src_npages; p++) {
        uint64_t pa = ss_exts ? (ss_exts[ext_i].off + ext_pos) : (ss_copy.vram_off + p * LS_PAGE_SIZE);
        uint64_t va = LS_PAGEOFF_SRC_VA + p * LS_PAGE_SIZE;
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
            pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
            if (!pt2) return -ENOMEM;
            prev_l0 = l0;
            prev_l1 = l1;
        }
        uint32_t pte = 0;
        uint32_t pa_enc = (uint32_t)(((pa >> LS_PAGE_SHIFT) << 2) & 0x7FFFFFCu);
        ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* VRAM */, 0 /* no snoop */, pa_enc);
        vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
        if (ss_exts) {
            ext_pos += LS_PAGE_SIZE;
            if (ext_pos >= ss_exts[ext_i].size && (uint32_t)(ext_i + 1u) < (uint32_t)ss_copy.vram_nextents) {
                ext_i++;
                ext_pos = 0ULL;
            }
        }
    }

    /* Map linear BAR0 scanout VRAM destination -> LS_PAGEOFF_DST_VA */
    uint64_t dst_npages = (bytes + LS_PAGE_SIZE - 1ULL) >> LS_PAGE_SHIFT;
    prev_l0 = 0xFFFFu;
    prev_l1 = 0xFFFFu;
    pt2 = NULL;
    for (uint64_t p = 0; p < dst_npages; p++) {
        uint64_t pa = dst_vram_off + p * LS_PAGE_SIZE;
        uint64_t va = LS_PAGEOFF_DST_VA + p * LS_PAGE_SIZE;
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
            pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
            if (!pt2) return -ENOMEM;
            prev_l0 = l0;
            prev_l1 = l1;
        }
        uint32_t pte = 0;
        uint32_t pa_enc = (uint32_t)(((pa >> LS_PAGE_SHIFT) << 2) & 0x7FFFFFCu);
        ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* VRAM */, 0 /* no snoop */, pa_enc);
        vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
    }
    vm->dirty_l2 = 1;

    uint32_t cmd_off = slot * LS_GCE_CMD_SLOT_SIZE;
    uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->gce_cmd_vram_off + cmd_off);
    uint32_t *cp0 = cp;
    if (ls_gf_hw_get_gce_2d_detile_cmds(&cp, LS_PAGEOFF_SRC_VA, LS_PAGEOFF_DST_VA,
                                        ss_copy.width, ss_copy.height, ss_copy.bpp,
                                        ss_copy.pru_gce_fmt, ss_copy.row_pitch, false) != 0) {
        return -EINVAL;
    }
    ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, true);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);
    if (cmd_bytes == 0u || cmd_bytes > LS_GCE_CMD_SLOT_SIZE) return -EINVAL;

    uint8_t buf[512];
    memset(buf, 0, rb_bytes);
    uint8_t *p = buf;
    ls_gf_hw_get_job_run_begin_cmds(&p, pid, d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    {
        uint32_t *dp = (uint32_t *)p;
        ls_gf_get_tlb_inv_cmd(&dp, 1u /* RB_INDEX_GCE */, pid,
                              vm->pt_l0_vram_off, d->dummy_bypass_va,
                              1u, 1u, 1u, 0u);
        p = (uint8_t *)dp;
    }
    ls_gf_hw_get_job_run_dma_cmds(&p, -1, 0u, cmd_bytes, d->gce_cmd_bypass_va + cmd_off, false, d->cmd_tmpl);
    d->gce_last_fence++;
    ls_gf_hw_get_job_run_fence_cmds(&p, false, d->gce_fence_bypass_va, d->gce_last_fence,
                                    d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    ls_gf_hw_get_job_run_end_cmds(&p, pid, buf, rb_dwords, d->cmd_tmpl);

    ring1_push_bytes(d, buf, rb_bytes);
    d->gce_cmd_slot_fence[slot] = d->gce_last_fence;
    d->gce_cmd_slot = (slot + 1u) & (LS_GCE_CMD_SLOTS - 1u);
    d->hw_pid_fence_gce[pid]  = d->gce_last_fence;
    d->pageoff_gce_last_fence = d->gce_last_fence;
    d->gce_submits++;
    if (target_fence_out)   *target_fence_out   = d->gce_last_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->gce_fence_vram_off;
    return 0;
}

void ls_render_blit_vram_invalidate(ls_render_dev *d, uint32_t surf_id) {
    if (!d || !surf_id) return;
    if (d->gce_inited && d->gce_last_fence > 0u) wait_ring1_fence(d, d->gce_last_fence);
    uint32_t vkey = surf_id | 0x80000000u;
    for (int k = 0; k < LS_BLIT_SLOTS; k++) {
        if (d->blit_slots[k].used && d->blit_slots[k].surf_id == vkey) {
            if (d->blit_slots[k].last_fence > 0u) wait_ring0_fence(d, d->blit_slots[k].last_fence);
            d->blit_slots[k].used = 0;
        }
    }
}

/* ---- Cross-Process IOSurface Shared High-VRAM Backing & Hardware DMA Pageoff ---- */
int ls_render_surf_open_ex(ls_render_dev *d, uint32_t surface_id, uint32_t plane, uint64_t req_size,
                           uint32_t kernel_pin, const ls_surf_open_meta *meta,
                           uint32_t *handle_out, uint64_t *actual_size_out, uint32_t *out_flags_out) {
    if (!d || !d->shared_surfs || !surface_id || !req_size || !handle_out) return -EINVAL;
    if (d->invis_vram_size == 0) return -ENOMEM;

    uint8_t want_tiled    = (meta && (meta->flags & LS_SURF_OPEN_IN_TILED)) ? 1u : 0u;
    uint8_t existing_only = (meta && (meta->flags & LS_SURF_OPEN_IN_EXISTING_ONLY)) ? 1u : 0u;
    if (want_tiled && !d->surfshare_tiled_enabled) return -ENOTSUP;

    uint64_t aligned_sz = align_up(req_size, 65536ULL);
    if (aligned_sz > LS_PAGEOFF_MAX_BYTES) return -EINVAL;

    if (want_tiled) {
        uint32_t tiled_w = 0u, tiled_h = 0u;
        if (!meta || meta->width == 0u || meta->height == 0u ||
            meta->width > 16384u || meta->height > 16384u ||
            ls_gf_hw_tile_2d_aligned_dims(meta->width, meta->height, meta->bpp, &tiled_w, &tiled_h) != 0 ||
            meta->pru_gce_fmt == 0u || meta->pru_gce_fmt > 0x1ffu ||
            meta->row_pitch < meta->width * meta->bpp ||
            (meta->row_pitch % meta->bpp) != 0u || (meta->row_pitch & 31u) != 0u) {
            return -EINVAL;
        }
        uint64_t tiled_bytes = (uint64_t)tiled_w * (uint64_t)tiled_h * (uint64_t)meta->bpp;
        uint64_t lin_bytes   = (uint64_t)meta->row_pitch * (uint64_t)meta->height;
        uint64_t min_need    = (tiled_bytes > lin_bytes) ? tiled_bytes : lin_bytes;
        if (aligned_sz < min_need) {
            aligned_sz = align_up(min_need, 65536ULL);
            if (aligned_sz > LS_PAGEOFF_MAX_BYTES) return -EINVAL;
        }
    }

    int ss_idx = shared_surf_find_slot(d, surface_id, plane);
    int newly_created = 0;
    uint64_t vram_off = 0, ss_size = 0;
    ls_vram_extent *sg_exts = NULL;
    uint16_t sg_nextents    = 0u;
    if (ss_idx >= 0) {
        const ls_shared_surf *ss = &d->shared_surfs[ss_idx];
        if (aligned_sz > ss->size) return -EINVAL;
        if (ss->is_tiled != want_tiled) return -EINVAL;
        if (ss->is_tiled) {
            if (!meta || ss->width != meta->width || ss->height != meta->height ||
                ss->bpp != meta->bpp || ss->row_pitch != meta->row_pitch) {
                return -EINVAL;
            }
        }
        vram_off = ss->vram_off;
        ss_size  = ss->size;
    } else {
        if (existing_only) return -ENOENT;
        int16_t free_ss = shared_surf_alloc_slot(d);
        if (free_ss < 0) return -ENOMEM;
        /* 1.3.63: shared surfaces allocate Top-Down Best-Fit; 2D Tiled shared surfaces (want_tiled==1)
         * may stitch 64 KiB Scatter-Gather extents when fragmented, while Linear shared surfaces stay
         * strictly single-extent contiguous for Ring1 bypass raw-blit (lsdrm.cpp:3520). */
        int allow_sg = (want_tiled != 0u && d->vram_sg_enabled && aligned_sz >= (2ULL * LS_HUGE_PAGE_SIZE));
        int got_ss   = 0;
        if (invis_vram_alloc_dir(d, aligned_sz, 65536ULL, 1 /* Top-Down */, &vram_off) == 0) {
            got_ss = 1;
        } else if (allow_sg && invis_vram_alloc_sg(d, aligned_sz, 0ULL, &vram_off, &sg_exts, &sg_nextents) == 0) {
            got_ss = 1;
        } else if (d->evict_enabled) {
            evict_cold_vram_locked_ex(d, aligned_sz, 65536ULL, d->cur_owner_id, 0ULL, allow_sg);
            if (invis_vram_alloc_dir(d, aligned_sz, 65536ULL, 1 /* Top-Down */, &vram_off) == 0) {
                got_ss = 1;
            } else if (allow_sg && invis_vram_alloc_sg(d, aligned_sz, 0ULL, &vram_off, &sg_exts, &sg_nextents) == 0) {
                got_ss = 1;
            }
        }
        if (!got_ss) {
            shared_surf_free_slot(d, free_ss);
            return -ENOMEM;
        }
        ss_idx        = (int)free_ss;
        ss_size       = aligned_sz;
        newly_created = 1;
    }

    uint8_t vm_idx = 0;
    ls_vm *vm = vm_get_or_alloc(d, d->cur_owner_id, &vm_idx);
    if (!vm || (!vm->bos && vm_grow_bos(vm) != 0)) {
        if (newly_created) {
            invis_raw_free(d, vram_off, ss_size, sg_exts, sg_nextents);
            shared_surf_free_slot(d, (int16_t)ss_idx);
        }
        return -ENOMEM;
    }

    uint32_t slot = vm->bo_cap;
    uint32_t start = (vm->bo_alloc_cursor < vm->bo_cap) ? vm->bo_alloc_cursor : 0u;
    for (uint32_t idx = start; idx < vm->bo_cap; idx++) {
        if (!vm->bos[idx].used) { slot = idx; break; }
    }
    if (slot >= vm->bo_cap && start > 0u) {
        for (uint32_t idx = 0; idx < start; idx++) {
            if (!vm->bos[idx].used) { slot = idx; break; }
        }
    }
    if (slot >= vm->bo_cap) {
        uint32_t old_cap = vm->bo_cap;
        if (vm_grow_bos(vm) != 0) {
            if (newly_created) {
                invis_raw_free(d, vram_off, ss_size, sg_exts, sg_nextents);
                shared_surf_free_slot(d, (int16_t)ss_idx);
            }
            return -ENOMEM;
        }
        slot = old_cap;
    }
    vm->bo_alloc_cursor = (slot + 1u < vm->bo_cap) ? (slot + 1u) : 0u;

    if (newly_created) {
        ls_shared_surf *ss = &d->shared_surfs[ss_idx];
        ss->used          = 1;
        ss->surface_id    = surface_id;
        ss->plane         = plane;
        ss->size          = ss_size;
        ss_attach_invis_vram(d, ss, vram_off, sg_exts, sg_nextents);
        ss->kernel_pinned = kernel_pin ? 1u : 0u;
        ss->refcount      = 1u + (kernel_pin ? 1u : 0u);
        ss->is_tiled      = want_tiled;
        if (want_tiled && meta) {
            ss->bpp         = (uint8_t)meta->bpp;
            ss->pru_gce_fmt = (uint16_t)meta->pru_gce_fmt;
            ss->width       = meta->width;
            ss->height      = meta->height;
            ss->row_pitch   = meta->row_pitch;
        } else {
            ss->bpp         = 0u;
            ss->pru_gce_fmt = 0u;
            ss->width       = 0u;
            ss->height      = 0u;
            ss->row_pitch   = 0u;
        }
        ss->last_writer_fence = 0ULL;
        shared_surf_hash_insert(d, (int16_t)ss_idx);
        d->shared_surf_count++;
    } else {
        if (kernel_pin && !d->shared_surfs[ss_idx].kernel_pinned) {
            d->shared_surfs[ss_idx].kernel_pinned = 1u;
            d->shared_surfs[ss_idx].refcount++;
        }
        d->shared_surfs[ss_idx].refcount++;
    }

    ls_bo *b = &vm->bos[slot];
    memset(b, 0, sizeof *b);
    b->used        = 1;
    b->handle      = slot + 1u;
    b->owner_id    = d->cur_owner_id;
    b->vram_off    = vram_off;
    b->size        = ss_size;
    b->is_invis    = 1;
    b->is_tiled    = d->shared_surfs[ss_idx].is_tiled;
    b->vm_idx      = vm_idx;
    b->shared_slot = (uint16_t)(ss_idx + 1);
    b->va_align    = (uint32_t)LS_HUGE_PAGE_SIZE;
    vm->bo_count++;

    *handle_out = b->handle;
    if (actual_size_out) *actual_size_out = ss_size;
    if (out_flags_out) {
        *out_flags_out = (newly_created ? LS_SURF_OPEN_OUT_CREATED : 0u) |
                         (d->shared_surfs[ss_idx].is_tiled ? LS_SURF_OPEN_OUT_TILED : 0u);
    }
    return 0;
}

int ls_render_surf_open(ls_render_dev *d, uint32_t surface_id, uint32_t plane, uint64_t req_size,
                        uint32_t kernel_pin, uint32_t *handle_out, uint64_t *actual_size_out, uint32_t *created_out) {
    uint32_t out_flags = 0u;
    int rc = ls_render_surf_open_ex(d, surface_id, plane, req_size, kernel_pin, NULL,
                                    handle_out, actual_size_out, &out_flags);
    if (rc == 0 && created_out) *created_out = (out_flags & LS_SURF_OPEN_OUT_CREATED) ? 1u : 0u;
    return rc;
}

int ls_render_surf_unpin_opt(ls_render_dev *d, uint32_t surface_id, uint32_t plane,
                             uint32_t flags, uint64_t min_invis_bytes) {
    int i = shared_surf_find_slot(d, surface_id, plane);
    if (i < 0) return -ENOENT;
    ls_shared_surf *ss = &d->shared_surfs[i];
    if (!ss->kernel_pinned) return 0;
    if (flags & LS_SURF_UNPIN_ORPHAN_ONLY) {
        /* 1.3.57/1.3.58 non-blocking orphan-only reclaim:
         * 1. Zero VMs may hold a BO / GPUVA mapping to this VRAM (refcount == 1).
         * 2. Optional High-VRAM watermark: keep warm below threshold (-EAGAIN) to avoid needless repaints.
         * 3. All GPU fences that could touch this VRAM must already be retired (no wait under lsFamLock). */
        if (ss->refcount != 1u) return -EBUSY;
        if (min_invis_bytes > 0ULL && d->invis_vram_used < min_invis_bytes) return -EAGAIN;
        if (d->hw_inited) {
            uint64_t hw_f = ls_hw_fence_now(d);
            if (ss->last_writer_fence > hw_f) return -EBUSY;
            if (d->pageoff_last_fence > hw_f) return -EBUSY;
            uint32_t vkey = ss->surface_id | 0x80000000u;
            for (int k = 0; k < LS_BLIT_SLOTS; k++) {
                if (d->blit_slots[k].used && d->blit_slots[k].surf_id == vkey &&
                    d->blit_slots[k].last_fence > hw_f) {
                    return -EBUSY;
                }
            }
        }
        if (d->gce_inited) {
            uint64_t hw_f1 = ls_gce_fence_now(d);
            if (d->pageoff_gce_last_fence > hw_f1) return -EBUSY;
            if (d->gce_last_fence > hw_f1) return -EBUSY;
        }
    }
    ss->kernel_pinned = 0;
    shared_surf_release_ref(d, ss);
    if (flags & LS_SURF_UNPIN_ORPHAN_ONLY) {
        d->shared_surf_orphan_unpins++;
        return 0;
    }
    if (ss->used) {
        /* Kernel IOSurface died while a dying GEM BO still holds a ref:
         * flush cached scanout blit slot (Ring0 & Ring1) and detach from hash + clear surface_id so a recycled ID cannot collide. */
        if (d->gce_inited && d->gce_last_fence > 0u) wait_ring1_fence(d, d->gce_last_fence);
        uint32_t vkey = ss->surface_id | 0x80000000u;
        for (int k = 0; k < LS_BLIT_SLOTS; k++) {
            if (d->blit_slots[k].used && d->blit_slots[k].surf_id == vkey) {
                wait_ring0_fence(d, d->blit_slots[k].last_fence);
                d->blit_slots[k].used = 0;
            }
        }
        shared_surf_hash_remove(d, (int16_t)i);
        ss->surface_id = 0;
    }
    return 0;
}

int ls_render_surf_unpin_ex(ls_render_dev *d, uint32_t surface_id, uint32_t plane, uint32_t flags) {
    return ls_render_surf_unpin_opt(d, surface_id, plane, flags, 0ULL);
}

int ls_render_surf_unpin(ls_render_dev *d, uint32_t surface_id, uint32_t plane) {
    return ls_render_surf_unpin_opt(d, surface_id, plane, 0u, 0ULL);
}

void ls_render_surf_note_dirty(ls_render_dev *d, uint32_t surface_id, uint32_t plane, uint64_t owner_id) {
    if (!d || !surface_id) return;
    int i = shared_surf_find_slot(d, surface_id, plane);
    if (i < 0) return;
    ls_vm *vm = find_vm_by_owner(d, owner_id);
    if (vm && vm->last_ring0_fence > 0ULL) {
        d->shared_surfs[i].last_writer_fence = vm->last_ring0_fence;
    }
}

int ls_render_lookup_shared_surf_ex(const ls_render_dev *d, uint32_t surface_id, uint32_t plane,
                                    uint64_t *vram_off_out, uint64_t *size_out, uint8_t *is_tiled_out) {
    int i = shared_surf_find_slot(d, surface_id, plane);
    if (i < 0) return -ENOENT;
    if (vram_off_out) *vram_off_out = d->shared_surfs[i].vram_off;
    if (size_out)     *size_out     = d->shared_surfs[i].size;
    if (is_tiled_out) *is_tiled_out = d->shared_surfs[i].is_tiled;
    return 0;
}

int ls_render_lookup_shared_surf(const ls_render_dev *d, uint32_t surface_id, uint32_t plane,
                                 uint64_t *vram_off_out, uint64_t *size_out) {
    return ls_render_lookup_shared_surf_ex(d, surface_id, plane, vram_off_out, size_out, NULL);
}

int ls_render_pageoff_submit(ls_render_dev *d, uint32_t surf_id, uint32_t plane, uint64_t bytes,
                             ls_page_pa_cb page_pa_fn, void *page_ctx,
                             uint64_t *target_fence_out, uint64_t *fence_vram_off_out) {
    if (!d || !d->hw_inited || !surf_id || !bytes || (bytes & 3u) ||
        bytes > LS_PAGEOFF_MAX_BYTES || !page_pa_fn)
        return -EINVAL;

    int ss_idx = shared_surf_find_slot(d, surf_id, plane);
    if (ss_idx < 0) return -ENOENT;
    const ls_shared_surf ss_copy = d->shared_surfs[ss_idx];
    uint64_t src_vram_off = ss_copy.vram_off;
    uint64_t ss_size      = ss_copy.size;

    int rc = blit_ensure_vm(d);
    if (rc != 0) return rc;
    ls_vm *vm = &d->vms[d->blit_vm_idx];

    if (ss_copy.is_tiled) {
        /* 1.3.33 Stage 2A: Hardware 2D Tiled -> Linear detile pageoff on Ring1 (RB_INDEX_GCE)
         * Grounded in libvulkan_gf.so:0x197150 (hw_gce_copy, 112 B) + gf_job.c:353-434 (gf_gce_job_run
         * with non-zero procid & per-ring gf_tlb_inv) + gf_trans.c:159 (188 B GL2 flush + GCE drain). */
        if (!d->gce_inited || !d->cmd_tmpl || !d->env.vram_cpu_base) return -ENOTSUP;
        if (!ss_copy.width || !ss_copy.height || !ss_copy.bpp || !ss_copy.row_pitch || !ss_copy.pru_gce_fmt)
            return -EINVAL;
        if (ss_size == 0ULL || ss_size > LS_PAGEOFF_MAX_BYTES) return -EINVAL;
        uint64_t dst_need = (uint64_t)ss_copy.row_pitch * (uint64_t)ss_copy.height;
        if (bytes < dst_need) return -EINVAL;

        /* 1.3.49 Lock-free fence checks: scope Ring0 dependency to this surface's writer when recorded,
         * and return -EAGAIN on any unretired Ring0/Ring1 fence so lsdrm.cpp waits outside gLock. */
        uint64_t need_r0 = ss_copy.last_writer_fence ? ss_copy.last_writer_fence : d->last_fence;
        if (need_r0 > 0ULL && ls_hw_fence_now(d) < need_r0) {
            d->pending_wait_fence  = need_r0;
            d->pending_wait_is_gce = 0u;
            return -EAGAIN;
        }
        if (d->pageoff_last_fence > 0ULL && ls_hw_fence_now(d) < d->pageoff_last_fence) {
            d->pending_wait_fence  = d->pageoff_last_fence;
            d->pending_wait_is_gce = 0u;
            return -EAGAIN;
        }
        if (d->pageoff_gce_last_fence > 0ULL && ls_gce_fence_now(d) < d->pageoff_gce_last_fence) {
            d->pending_wait_fence  = d->pageoff_gce_last_fence;
            d->pending_wait_is_gce = 1u;
            return -EAGAIN;
        }

        int pid = vm_acquire_hw_procid(d, vm, d->blit_vm_idx);
        if (pid < 0) return pid;

        uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(1u, false, LS_GF_CMD_TYPE_GCE);
        uint32_t rb_bytes  = rb_dwords * 4u;
        if (rb_bytes > 512u) return -EINVAL;

        uint32_t slot = d->gce_cmd_slot & (LS_GCE_CMD_SLOTS - 1u);
        if (d->gce_cmd_slot_fence[slot] > 0ULL && ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) {
            d->pending_wait_fence  = d->gce_cmd_slot_fence[slot];
            d->pending_wait_is_gce = 1u;
            return -EAGAIN;
        }
        int sp_rc = ring1_check_space(d, rb_bytes);
        if (sp_rc != 0) {
            if (sp_rc == -EAGAIN) {
                uint64_t gf = (d->gce_last_fence > 0ULL && ls_gce_fence_now(d) < d->gce_last_fence) ? d->gce_last_fence : 0ULL;
                d->pending_wait_fence  = gf;
                d->pending_wait_is_gce = (gf > 0ULL) ? 1u : 0u;
            }
            return sp_rc;
        }

        /* Map full 2D Tiled VRAM backing -> LS_PAGEOFF_SRC_VA (supports single-extent & 64K SG extents) */
        uint64_t src_npages = (ss_size + LS_PAGE_SIZE - 1ULL) >> LS_PAGE_SHIFT;
        uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
        const ls_vram_extent *ss_exts = (ss_copy.vram_nextents >= 2u) ? ss_copy.vram_extents : NULL;
        uint16_t ext_i = 0u;
        uint64_t ext_pos = 0ULL;
        ls_pt_l2 *pt2 = NULL;
        for (uint64_t p = 0; p < src_npages; p++) {
            uint64_t pa = ss_exts ? (ss_exts[ext_i].off + ext_pos) : (src_vram_off + p * LS_PAGE_SIZE);
            uint64_t va = LS_PAGEOFF_SRC_VA + p * LS_PAGE_SIZE;
            uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
            uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
            uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
            if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
                pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
                if (!pt2) return -ENOMEM;
                prev_l0 = l0;
                prev_l1 = l1;
            }
            uint32_t pte = 0;
            uint32_t pa_enc = (uint32_t)(((pa >> LS_PAGE_SHIFT) << 2) & 0x7FFFFFCu);
            ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* VRAM */, 0 /* no snoop */, pa_enc);
            vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
            if (ss_exts) {
                ext_pos += LS_PAGE_SIZE;
                if (ext_pos >= ss_exts[ext_i].size && (uint32_t)(ext_i + 1u) < (uint32_t)ss_copy.vram_nextents) {
                    ext_i++;
                    ext_pos = 0ULL;
                }
            }
        }

        /* Map linear destination host SysMem pages -> LS_PAGEOFF_DST_VA */
        uint64_t dst_npages = (bytes + LS_PAGE_SIZE - 1ULL) >> LS_PAGE_SHIFT;
        prev_l0 = 0xFFFFu;
        prev_l1 = 0xFFFFu;
        pt2 = NULL;
        for (uint64_t p = 0; p < dst_npages; p++) {
            uint64_t pa = page_pa_fn(page_ctx, p);
            if (!pa || (pa >> 40)) return -EFAULT;
            uint64_t va = LS_PAGEOFF_DST_VA + p * LS_PAGE_SIZE;
            uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
            uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
            uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
            if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
                pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
                if (!pt2) return -ENOMEM;
                prev_l0 = l0;
                prev_l1 = l1;
            }
            uint32_t pte = 0;
            ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 1 /* sysmem */, 1 /* snoop */,
                                         (uint32_t)((pa >> LS_PAGE_SHIFT) & 0xFFFFFFFu));
            vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
        }
        vm->dirty_l2 = 1;

        /* Emit 112 B GCE 2D detile + 188 B GL2 flush & 4-stage GCE drain = 300 B <= 512 B slot */
        uint32_t cmd_off = slot * LS_GCE_CMD_SLOT_SIZE;
        uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->gce_cmd_vram_off + cmd_off);
        uint32_t *cp0 = cp;
        if (ls_gf_hw_get_gce_2d_detile_cmds(&cp, LS_PAGEOFF_SRC_VA, LS_PAGEOFF_DST_VA,
                                            ss_copy.width, ss_copy.height, ss_copy.bpp,
                                            ss_copy.pru_gce_fmt, ss_copy.row_pitch, false) != 0) {
            return -EINVAL;
        }
        ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, true);
        uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);
        if (cmd_bytes == 0u || cmd_bytes > LS_GCE_CMD_SLOT_SIZE) return -EINVAL;

        uint8_t buf[512];
        memset(buf, 0, rb_bytes);
        uint8_t *p = buf;
        ls_gf_hw_get_job_run_begin_cmds(&p, pid, d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
        {
            uint32_t *dp = (uint32_t *)p;
            ls_gf_get_tlb_inv_cmd(&dp, 1u /* RB_INDEX_GCE */, pid,
                                  vm->pt_l0_vram_off, d->dummy_bypass_va,
                                  1u, 1u, 1u, 0u);
            p = (uint8_t *)dp;
        }
        ls_gf_hw_get_job_run_dma_cmds(&p, -1, 0u, cmd_bytes, d->gce_cmd_bypass_va + cmd_off, false, d->cmd_tmpl);
        d->gce_last_fence++;
        ls_gf_hw_get_job_run_fence_cmds(&p, false, d->gce_fence_bypass_va, d->gce_last_fence,
                                        d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
        ls_gf_hw_get_job_run_end_cmds(&p, pid, buf, rb_dwords, d->cmd_tmpl);

        ring1_push_bytes(d, buf, rb_bytes);
        d->gce_cmd_slot_fence[slot] = d->gce_last_fence;
        d->gce_cmd_slot = (slot + 1u) & (LS_GCE_CMD_SLOTS - 1u);
        d->hw_pid_fence_gce[pid]  = d->gce_last_fence;
        d->pageoff_gce_last_fence = d->gce_last_fence;
        d->gce_submits++;
        d->pageoffs_tiled++;
        if (target_fence_out)   *target_fence_out   = d->gce_last_fence;
        if (fence_vram_off_out) *fence_vram_off_out = d->gce_fence_vram_off;
        return 0;
    }

    if (bytes > ss_size) bytes = ss_size;
    bytes &= ~3ULL;
    if (bytes == 0) return -EINVAL;

    /* 1.3.49 Lock-free wait for prior pageoff DMA (Ring0 or Ring1) before overwriting dedicated pageoff VA PTEs */
    if (d->pageoff_last_fence > 0ULL && ls_hw_fence_now(d) < d->pageoff_last_fence) {
        d->pending_wait_fence  = d->pageoff_last_fence;
        d->pending_wait_is_gce = 0u;
        return -EAGAIN;
    }
    if (d->pageoff_gce_last_fence > 0ULL && ls_gce_fence_now(d) < d->pageoff_gce_last_fence) {
        d->pending_wait_fence  = d->pageoff_gce_last_fence;
        d->pending_wait_is_gce = 1u;
        return -EAGAIN;
    }

    uint64_t npages = (bytes + LS_PAGE_SIZE - 1ULL) >> LS_PAGE_SHIFT;

    /* Map shared high VRAM -> LS_PAGEOFF_SRC_VA */
    uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
    ls_pt_l2 *pt2 = NULL;
    for (uint64_t p = 0; p < npages; p++) {
        uint64_t pa = src_vram_off + p * LS_PAGE_SIZE;
        uint64_t va = LS_PAGEOFF_SRC_VA + p * LS_PAGE_SIZE;
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
            pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
            if (!pt2) return -ENOMEM;
            prev_l0 = l0;
            prev_l1 = l1;
        }
        uint32_t pte = 0;
        uint32_t pa_enc = (uint32_t)(((pa >> LS_PAGE_SHIFT) << 2) & 0x7FFFFFCu);
        ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* VRAM */, 0 /* no snoop */, pa_enc);
        vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
    }

    /* Map destination host SysMem pages -> LS_PAGEOFF_DST_VA */
    prev_l0 = 0xFFFFu;
    prev_l1 = 0xFFFFu;
    pt2 = NULL;
    for (uint64_t p = 0; p < npages; p++) {
        uint64_t pa = page_pa_fn(page_ctx, p);
        if (!pa || (pa >> 40)) return -EFAULT;
        uint64_t va = LS_PAGEOFF_DST_VA + p * LS_PAGE_SIZE;
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
            pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
            if (!pt2) return -ENOMEM;
            prev_l0 = l0;
            prev_l1 = l1;
        }
        uint32_t pte = 0;
        ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 1 /* sysmem */, 1 /* snoop */,
                                     (uint32_t)((pa >> LS_PAGE_SHIFT) & 0xFFFFFFFu));
        vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
    }
    vm->dirty_l2 = 1;

    /* Emit GL2-coherent VRAM->SysMem raw_blit + pipe-drain ifence_wait (enable_gl2=false so 56B drain emits!) */
    uint32_t cmd_off = (d->blit_cmd_slot & 15u) * 256u;
    d->blit_cmd_slot = (d->blit_cmd_slot + 1u) & 15u;
    uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->blit_cmd_vram_off + cmd_off);
    uint32_t *cp0 = cp;
    ls_gf_hw_get_raw_blit_cmds(&cp, 0, LS_PAGEOFF_SRC_VA, LS_PAGEOFF_DST_VA, (uint32_t)bytes, NULL, true);
    ls_gf_hw_get_ifence_wait_cmds(&cp, 0, d->dummy_bypass_va, false);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);

    ls_dma_info_uapi dma;
    memset(&dma, 0, sizeof dma);
    dma.dma_gpu_va       = d->blit_cmd_bypass_va + cmd_off;
    dma.dma_size_in_byte = cmd_bytes;
    dma.idb_type         = 0;
    dma.idb1_index       = (uint32_t)-1;

    uint64_t acct_owner = (d->cur_bsd_pid > 0 && d->cur_owner_id != 0ULL && find_vm_by_owner(d, d->cur_owner_id))
                        ? d->cur_owner_id : LS_BLIT_OWNER_ID;
    rc = ring0_submit_dmas_ex(d, vm, d->blit_vm_idx, &dma, 1, acct_owner, LS_GPU_JOB_BLIT, 4096u);
    if (rc != 0) return rc;

    d->pageoff_last_fence = d->last_fence;
    if (target_fence_out)   *target_fence_out   = d->last_fence;
    if (fence_vram_off_out) *fence_vram_off_out = d->fence_vram_off;
    return 0;
}

uint32_t ls_render_get_s3_bar0_spans(const ls_render_dev *d,
                                     ls_s3_vram_span *out_spans, uint32_t max_spans,
                                     uint64_t *pt_bytes_out, uint64_t *vis_bytes_out) {
    if (pt_bytes_out)  *pt_bytes_out  = 0ULL;
    if (vis_bytes_out) *vis_bytes_out = 0ULL;
    if (!d || !d->hw_inited) return 0u;

    uint32_t count     = 0u;
    uint64_t pt_bytes  = 0ULL;
    uint64_t vis_bytes = 0ULL;

    /* 1. PT Arena [vram_reserve_low .. pt_arena_cur) — mandatory L0/L1/L2 page tables & Ring0/Ring1 buffers */
    uint64_t pt_off = d->env.vram_reserve_low;
    uint64_t pt_lim = d->pt_arena_end;
    if (pt_lim > d->env.visual_vram_size) pt_lim = d->env.visual_vram_size;
    uint64_t pt_cur = d->pt_arena_cur;
    if (pt_cur > pt_lim) pt_cur = pt_lim;
    if (pt_cur > pt_off) {
        pt_bytes = pt_cur - pt_off;
        if (out_spans) {
            if (count < max_spans) {
                out_spans[count].off  = pt_off;
                out_spans[count].size = pt_bytes;
                count++;
            }
        } else {
            count++;
        }
    }

    /* 2. BAR0 CPU-visible BO pool [pt_arena_end .. visual_vram_size): exact complement of free-list d->spans[] */
    uint64_t pool_lo = d->pt_arena_end;
    uint64_t pool_hi = d->env.visual_vram_size;
    if (pool_hi > pool_lo) {
        uint64_t last_used_end = pool_lo;
        uint64_t cur = pool_lo;
        for (uint32_t i = 0u; i < d->nspans; i++) {
            uint64_t f_off = d->spans[i].off;
            uint64_t f_end = f_off + d->spans[i].size;
            if (f_off < cur)     f_off = cur;
            if (f_off > pool_hi) f_off = pool_hi;
            if (f_off > cur)     last_used_end = f_off;
            if (f_end > cur)     cur = f_end;
            if (cur >= pool_hi)  break;
        }
        if (cur < pool_hi) last_used_end = pool_hi;

        cur = pool_lo;
        for (uint32_t i = 0u; i < d->nspans; i++) {
            uint64_t f_off = d->spans[i].off;
            uint64_t f_end = f_off + d->spans[i].size;
            if (f_off < cur)     f_off = cur;
            if (f_off > pool_hi) f_off = pool_hi;
            if (f_off > cur) {
                uint64_t len = f_off - cur;
                if (out_spans && max_spans > 0u) {
                    if (count + 1u < max_spans) {
                        out_spans[count].off  = cur;
                        out_spans[count].size = len;
                        count++;
                        vis_bytes += len;
                    } else if (count < max_spans) {
                        /* Overflow fallback: merge remaining active spans into one bounding span so zero live bytes drop */
                        uint64_t tail_len = (last_used_end > cur) ? (last_used_end - cur) : len;
                        out_spans[count].off  = cur;
                        out_spans[count].size = tail_len;
                        count++;
                        vis_bytes += tail_len;
                        cur = last_used_end;
                        break;
                    }
                } else {
                    count++;
                    vis_bytes += len;
                }
            }
            if (f_end > cur)    cur = f_end;
            if (cur >= pool_hi) break;
        }
        if (cur < last_used_end) {
            uint64_t len = last_used_end - cur;
            if (out_spans) {
                if (count < max_spans) {
                    out_spans[count].off  = cur;
                    out_spans[count].size = len;
                    count++;
                    vis_bytes += len;
                }
            } else {
                count++;
                vis_bytes += len;
            }
        }
    }

    if (pt_bytes_out)  *pt_bytes_out  = pt_bytes;
    if (vis_bytes_out) *vis_bytes_out = vis_bytes;
    return count;
}

uint32_t ls_render_get_s3_invis_spans(const ls_render_dev *d,
                                      ls_s3_vram_span *out_spans, uint32_t max_spans,
                                      uint64_t *cf_bytes_out, uint64_t *invis_bytes_out) {
    if (cf_bytes_out)    *cf_bytes_out    = 0ULL;
    if (invis_bytes_out) *invis_bytes_out = 0ULL;
    if (!d || !d->hw_inited) return 0u;

    uint32_t count       = 0u;
    uint64_t cf_bytes    = 0ULL;
    uint64_t invis_bytes = 0ULL;

    /* 1. Hardware CF/CL DCC compression region [cf_vram_off .. invis_vram_base) (80 MiB on 6-MHB 7G100:
     *    100% encloses all 262,144 22/21-interleaved CF cells in [0x10c30c30..0x14f3cf3c)).
     *    Always emitted FIRST so resume restores CF/CL metadata before any compressed BO is read
     *    (matches Linux lisuan_drv.c:1030-1046 bypass-first order). */
    if (d->cf_vram_size > 0ULL && d->invis_vram_base > d->cf_vram_off) {
        cf_bytes = d->invis_vram_base - d->cf_vram_off;
        if (out_spans) {
            if (count < max_spans) {
                out_spans[count].off  = d->cf_vram_off;
                out_spans[count].size = cf_bytes;
                count++;
            }
        } else {
            count++;
        }
    }

    /* 2. Active Invisible VRAM pool [invis_vram_base .. invis_vram_base + invis_vram_size):
     *    exact complement of free-list d->invis_spans[] with tail-merge overflow protection. */
    uint64_t pool_lo = d->invis_vram_base;
    uint64_t pool_hi = d->invis_vram_base + d->invis_vram_size;
    if (pool_hi > pool_lo) {
        uint64_t last_used_end = pool_lo;
        uint64_t cur = pool_lo;
        for (uint32_t i = 0u; i < d->invis_nspans; i++) {
            uint64_t f_off = d->invis_spans[i].off;
            uint64_t f_end = f_off + d->invis_spans[i].size;
            if (f_off < cur)     f_off = cur;
            if (f_off > pool_hi) f_off = pool_hi;
            if (f_off > cur)     last_used_end = f_off;
            if (f_end > cur)     cur = f_end;
            if (cur >= pool_hi)  break;
        }
        if (cur < pool_hi) last_used_end = pool_hi;

        cur = pool_lo;
        for (uint32_t i = 0u; i < d->invis_nspans; i++) {
            uint64_t f_off = d->invis_spans[i].off;
            uint64_t f_end = f_off + d->invis_spans[i].size;
            if (f_off < cur)     f_off = cur;
            if (f_off > pool_hi) f_off = pool_hi;
            if (f_off > cur) {
                uint64_t len = f_off - cur;
                if (out_spans && max_spans > 0u) {
                    if (count + 1u < max_spans) {
                        out_spans[count].off  = cur;
                        out_spans[count].size = len;
                        count++;
                        invis_bytes += len;
                    } else if (count < max_spans) {
                        uint64_t tail_len = (last_used_end > cur) ? (last_used_end - cur) : len;
                        out_spans[count].off  = cur;
                        out_spans[count].size = tail_len;
                        count++;
                        invis_bytes += tail_len;
                        cur = last_used_end;
                        break;
                    }
                } else {
                    count++;
                    invis_bytes += len;
                }
            }
            if (f_end > cur)    cur = f_end;
            if (cur >= pool_hi) break;
        }
        if (cur < last_used_end) {
            uint64_t len = last_used_end - cur;
            if (out_spans) {
                if (count < max_spans) {
                    out_spans[count].off  = cur;
                    out_spans[count].size = len;
                    count++;
                    invis_bytes += len;
                }
            } else {
                count++;
                invis_bytes += len;
            }
        }
    }

    if (cf_bytes_out)    *cf_bytes_out    = cf_bytes;
    if (invis_bytes_out) *invis_bytes_out = invis_bytes;
    return count;
}

/* 1.3.45 Phase 3 S3: synchronous <=16 MiB Ring1 GCE DMA copy between raw GDDR6 (CF/CL or Invisible VRAM)
 * and non-contiguous host SysMem pages via blit_vm's dedicated LS_PAGEOFF_{SRC,DST}_VA windows.
 * Grounded in Linux lisuan_gem.c:1973-2150, gf_trans.c:93-159, and ls_render_pageoff_submit (Ring1 GCE + non-zero pid). */
int ls_render_s3_dma_chunk(ls_render_dev *d, uint64_t vram_off, uint64_t bytes,
                           int vram_to_sys, int pre_gl2_flush, int post_gl2_flush,
                           ls_page_pa_cb page_pa_fn, void *page_ctx) {
    if (!d || !d->hw_inited || !d->gce_inited || !d->gce_blt_tmpl || !d->cmd_tmpl ||
        !d->env.vram_cpu_base || !page_pa_fn) {
        return -ENOTSUP;
    }
    if (bytes == 0ULL || (bytes & (LS_PAGE_SIZE - 1ULL)) != 0ULL ||
        bytes > LS_S3_DMA_MAX_CHUNK || bytes > LS_PAGEOFF_MAX_BYTES) {
        return -EINVAL;
    }
    if ((vram_off & (LS_PAGE_SIZE - 1ULL)) != 0ULL) return -EINVAL;
    uint64_t vram_lim = d->env.total_vram_size ? d->env.total_vram_size : (12ULL << 30);
    if (vram_off > vram_lim || bytes > vram_lim - vram_off) return -EINVAL;

    int rc = blit_ensure_vm(d);
    if (rc != 0) return rc;
    ls_vm *vm = &d->vms[d->blit_vm_idx];

    /* Drain any prior pageoff / Ring1 work before rewriting LS_PAGEOFF_{SRC,DST}_VA PTEs */
    if (d->pageoff_last_fence > 0ULL) wait_ring0_fence(d, d->pageoff_last_fence);
    if (d->pageoff_gce_last_fence > 0ULL) wait_ring1_fence(d, d->pageoff_gce_last_fence);

    int pid = vm_acquire_hw_procid(d, vm, d->blit_vm_idx);
    if (pid == -EAGAIN) {
        if (d->last_fence > 0ULL) wait_ring0_fence(d, d->last_fence);
        if (d->gce_last_fence > 0ULL) wait_ring1_fence(d, d->gce_last_fence);
        pid = vm_acquire_hw_procid(d, vm, d->blit_vm_idx);
    }
    if (pid < 0) return pid;

    uint32_t rb_dwords = ls_gf_hw_get_job_run_rb_size(1u, false, LS_GF_CMD_TYPE_GCE);
    uint32_t rb_bytes  = rb_dwords * 4u;
    if (rb_bytes > 512u) return -EINVAL;

    uint32_t slot = d->gce_cmd_slot & (LS_GCE_CMD_SLOTS - 1u);
    if (d->gce_cmd_slot_fence[slot] > 0ULL && ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) {
        wait_ring1_fence(d, d->gce_cmd_slot_fence[slot]);
        if (ls_gce_fence_now(d) < d->gce_cmd_slot_fence[slot]) return -ETIMEDOUT;
    }
    int sp_rc = ring1_check_space(d, rb_bytes);
    if (sp_rc != 0) {
        if (d->gce_last_fence > 0ULL) wait_ring1_fence(d, d->gce_last_fence);
        for (uint32_t rw = 0u; rw < 100u && sp_rc == -EAGAIN; rw++) {
            if (d->env.udelay_fn) d->env.udelay_fn(10u);
            sp_rc = ring1_check_space(d, rb_bytes);
        }
        if (sp_rc != 0) return sp_rc;
    }

    uint64_t npages = bytes >> LS_PAGE_SHIFT;

    /* Map raw GDDR6 VRAM slice -> LS_PAGEOFF_SRC_VA (4 KiB VRAM PTEs, fb_pcie=0, snoop=0) */
    uint16_t prev_l0 = 0xFFFFu, prev_l1 = 0xFFFFu;
    ls_pt_l2 *pt2 = NULL;
    for (uint64_t p = 0ULL; p < npages; p++) {
        uint64_t pa = vram_off + (p << LS_PAGE_SHIFT);
        uint64_t va = LS_PAGEOFF_SRC_VA + (p << LS_PAGE_SHIFT);
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
            pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
            if (!pt2) return -ENOMEM;
            prev_l0 = l0;
            prev_l1 = l1;
        }
        uint32_t pte = 0u;
        uint32_t pa_enc = (uint32_t)(((pa >> LS_PAGE_SHIFT) << 2) & 0x7FFFFFCu);
        ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 0 /* VRAM */, 0 /* no snoop */, pa_enc);
        vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
    }

    /* Map non-contiguous Host SysMem pages -> LS_PAGEOFF_DST_VA (4 KiB SysMem PTEs, fb_pcie=1, snoop=1) */
    prev_l0 = 0xFFFFu;
    prev_l1 = 0xFFFFu;
    pt2 = NULL;
    for (uint64_t p = 0ULL; p < npages; p++) {
        uint64_t pa = page_pa_fn(page_ctx, p);
        if (!pa || (pa & (LS_PAGE_SIZE - 1ULL)) != 0ULL || (pa >> 40) != 0ULL) return -EFAULT;
        uint64_t va = LS_PAGEOFF_DST_VA + (p << LS_PAGE_SHIFT);
        uint16_t l0 = (uint16_t)((va >> 32) & 0xffu);
        uint16_t l1 = (uint16_t)((va >> 22) & 0x3ffu);
        uint16_t l2 = (uint16_t)((va >> 12) & 0x3ffu);
        if (!pt2 || l0 != prev_l0 || l1 != prev_l1) {
            pt2 = get_or_alloc_l2(d, vm, d->blit_vm_idx, l0, l1, 0);
            if (!pt2) return -ENOMEM;
            prev_l0 = l0;
            prev_l1 = l1;
        }
        uint32_t pte = 0u;
        ls_gf_hw_init_tlb_level2_pte(&pte, 1, 0, 1 /* sysmem */, 1 /* snoop */,
                                     (uint32_t)((pa >> LS_PAGE_SHIFT) & 0xFFFFFFFu));
        vram_u32_ptr(d, pt2->vram_off)[l2] = pte;
    }
    vm->dirty_l2 = 1;

    /* Emit GCE raw_blit IDB inside <= 512 B slot:
     *   - pre_gl2_flush + raw_blit (<=176 B) + ifence(false, 112 B) <= 476 B <= 512 B
     *   - raw_blit (<=176 B) + ifence(true, 188 B) <= 364 B <= 512 B */
    if (pre_gl2_flush && post_gl2_flush) post_gl2_flush = 0;
    uint32_t cmd_off = slot * LS_GCE_CMD_SLOT_SIZE;
    uint32_t *cp  = (uint32_t *)(d->env.vram_cpu_base + d->gce_cmd_vram_off + cmd_off);
    uint32_t *cp0 = cp;
    if (pre_gl2_flush) {
        ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, true);
    }
    uint64_t src_va = vram_to_sys ? LS_PAGEOFF_SRC_VA : LS_PAGEOFF_DST_VA;
    uint64_t dst_va = vram_to_sys ? LS_PAGEOFF_DST_VA : LS_PAGEOFF_SRC_VA;
    ls_gf_hw_get_raw_blit_cmds(&cp, 1u, src_va, dst_va, (uint32_t)bytes, d->gce_blt_tmpl, false);
    ls_gf_hw_get_ifence_wait_cmds(&cp, 1u, d->dummy_bypass_va, post_gl2_flush != 0);
    uint32_t cmd_bytes = (uint32_t)((uint8_t *)cp - (uint8_t *)cp0);
    if (cmd_bytes == 0u || cmd_bytes > LS_GCE_CMD_SLOT_SIZE) return -EINVAL;

    uint8_t buf[512];
    memset(buf, 0, rb_bytes);
    uint8_t *p = buf;
    ls_gf_hw_get_job_run_begin_cmds(&p, pid, d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    {
        uint32_t *dp = (uint32_t *)p;
        ls_gf_get_tlb_inv_cmd(&dp, 1u /* RB_INDEX_GCE */, pid,
                              vm->pt_l0_vram_off, d->dummy_bypass_va,
                              1u, 1u, 1u, 0u);
        p = (uint8_t *)dp;
    }
    ls_gf_hw_get_job_run_dma_cmds(&p, -1, 0u, cmd_bytes, d->gce_cmd_bypass_va + cmd_off, false, d->cmd_tmpl);
    d->gce_last_fence++;
    uint64_t target = d->gce_last_fence;
    ls_gf_hw_get_job_run_fence_cmds(&p, false, d->gce_fence_bypass_va, target,
                                    d->cmd_tmpl, LS_GF_CMD_TYPE_GCE);
    ls_gf_hw_get_job_run_end_cmds(&p, pid, buf, rb_dwords, d->cmd_tmpl);

    ring1_push_bytes(d, buf, rb_bytes);
    d->gce_cmd_slot_fence[slot] = target;
    d->gce_cmd_slot = (slot + 1u) & (LS_GCE_CMD_SLOTS - 1u);
    d->hw_pid_fence_gce[pid]  = target;
    d->pageoff_gce_last_fence = target;
    d->gce_submits++;

    /* Synchronously wait for Ring1 GCE completion (10 us fast poll up to 5 ms, then 100 us up to 500 ms) */
    volatile uint64_t *fp = (volatile uint64_t *)(d->env.vram_cpu_base + d->gce_fence_vram_off);
    if (d->env.udelay_fn) {
        for (uint32_t tries = 0u; tries < 500u && *fp < target; tries++) {
            d->env.udelay_fn(10u);
        }
        for (uint32_t tries = 0u; tries < 5000u && *fp < target; tries++) {
            d->env.udelay_fn(100u);
        }
        if (*fp < target) return -ETIMEDOUT;
    }
    return 0;
}
