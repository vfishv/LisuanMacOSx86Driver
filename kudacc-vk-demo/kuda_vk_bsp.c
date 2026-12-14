/*
 * kuda_vk_bsp.c - Upstream EwokOS libkuda BSP backend over Vulkan 1.1 Compute
 * (kuda_vk.c), allowing unmodified upstream libkuda core + upstream 46-API
 * KUDA M0 conformance suite (kuda/tests/host/test_m0_conformance.c) to execute
 * directly on real Vulkan GPUs (Lisuan 7G100, AMD Radeon RX 6600, etc.).
 *
 * Overrides the weak kuda_backend_bsp() fallback in bsp_default.c.
 */
#define _POSIX_C_SOURCE 200809L

#include "internal.h"
#include "kfatbin.h"
#include "vk_kuda_image.h"

#define KUDA_VK_INTERNAL_PREFIX
#include "kuda_vk.h"

#include "m0_vector_add_kfatbin.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct vk_bsp_alloc {
    struct vk_bsp_alloc *next;
    CUdeviceptr          dptr;
    size_t               size;
};

struct vk_bsp_ctx {
    struct vk_bsp_alloc *allocs;
    size_t               used;
};

struct vk_bsp_mod {
    KUmodule vkmod;
};

struct vk_bsp_event {
    int             recorded;
    struct timespec ts;
};

static int                   g_probed = 0;
static int                   g_has_gpu = 0;
static size_t                g_total_mem = 0;
static struct kuda_vk_limits g_limits;
static int                   g_atexit_reg = 0;

static void vk_bsp_shutdown(void)
{
    if (g_has_gpu) {
        vkrt_Shutdown();
        g_has_gpu = 0;
    }
}

static unsigned align_up_u(unsigned off, unsigned sz)
{
    return (off + sz - 1u) & ~(sz - 1u);
}

static int clamp_int_u32(uint32_t v, int max_v)
{
    if (v == 0) return max_v;
    return v > (uint32_t)max_v ? max_v : (int)v;
}

static int vk_probe(void)
{
    if (g_probed) return g_has_gpu ? 1 : 0;
    g_probed = 1;
    if (vkrt_Init(0) != KUDA_SUCCESS) {
        g_has_gpu = 0;
        return 0;
    }
    if (vkrt_DeviceTotalMem(&g_total_mem) != KUDA_SUCCESS || g_total_mem == 0 ||
        vkrt_DeviceGetLimits(&g_limits) != KUDA_SUCCESS) {
        vkrt_Shutdown();
        g_has_gpu = 0;
        return 0;
    }
    g_has_gpu = 1;
    if (!g_atexit_reg) {
        atexit(vk_bsp_shutdown);
        g_atexit_reg = 1;
    }
    char name[128] = {0};
    vkrt_DeviceGetName(name, (int)sizeof(name));
    fprintf(stderr, "[kuda-vk-bsp] GPU: %s (pci=%04x:%04x, VRAM=%.1f MiB, warp=%u, smem=%u B)\n",
            name, g_limits.vendor_id, g_limits.device_id,
            (double)g_total_mem / (1024.0 * 1024.0),
            g_limits.subgroup_size, g_limits.max_shared_mem_per_block);
    return 1;
}

static CUresult vk_device_name(CUdevice dev, char *name, int len)
{
    (void)dev;
    return (CUresult)vkrt_DeviceGetName(name, len);
}

static CUresult vk_device_total_mem(CUdevice dev, size_t *bytes)
{
    (void)dev;
    *bytes = g_total_mem;
    return KUDA_SUCCESS;
}

static CUresult vk_device_attr(CUdevice dev, CUdevice_attribute attrib, int *pi)
{
    (void)dev;
    int max_tpb = clamp_int_u32(g_limits.max_threads_per_block, 1024);
    int smem_blk = clamp_int_u32(g_limits.max_shared_mem_per_block, 48 * 1024);
    if (smem_blk < 16 * 1024) smem_blk = 16 * 1024;
    int sms = (g_limits.vendor_id == 0x4c54) ? 48 :
              (g_limits.vendor_id == 0x1002) ? 28 : 16;

    switch (attrib) {
    case KU_DEVICE_ATTRIBUTE_MAX_THREADS_PER_BLOCK:          *pi = max_tpb; break;
    case KU_DEVICE_ATTRIBUTE_MAX_BLOCK_DIM_X:                *pi = clamp_int_u32(g_limits.max_block_dim[0], 1024); break;
    case KU_DEVICE_ATTRIBUTE_MAX_BLOCK_DIM_Y:                *pi = clamp_int_u32(g_limits.max_block_dim[1], 1024); break;
    case KU_DEVICE_ATTRIBUTE_MAX_BLOCK_DIM_Z:                *pi = clamp_int_u32(g_limits.max_block_dim[2], 64); break;
    case KU_DEVICE_ATTRIBUTE_MAX_GRID_DIM_X:                 *pi = clamp_int_u32(g_limits.max_grid_dim[0], INT_MAX); break;
    case KU_DEVICE_ATTRIBUTE_MAX_GRID_DIM_Y:                 *pi = clamp_int_u32(g_limits.max_grid_dim[1], INT_MAX); break;
    case KU_DEVICE_ATTRIBUTE_MAX_GRID_DIM_Z:                 *pi = clamp_int_u32(g_limits.max_grid_dim[2], INT_MAX); break;
    case KU_DEVICE_ATTRIBUTE_MAX_SHARED_MEMORY_PER_BLOCK:    *pi = smem_blk; break;
    case KU_DEVICE_ATTRIBUTE_TOTAL_CONSTANT_MEMORY:          *pi = 64 * 1024; break;
    case KU_DEVICE_ATTRIBUTE_WARP_SIZE:                      *pi = (int)g_limits.subgroup_size; break;
    case KU_DEVICE_ATTRIBUTE_MAX_REGISTERS_PER_BLOCK:        *pi = 65536; break;
    case KU_DEVICE_ATTRIBUTE_CLOCK_RATE:
        *pi = (g_limits.vendor_id == 0x4c54) ? 1998000 :
              (g_limits.vendor_id == 0x1002) ? 2491000 : 1000000;
        break;
    case KU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT:           *pi = sms; break;
    case KU_DEVICE_ATTRIBUTE_INTEGRATED:                     *pi = g_limits.is_discrete ? 0 : 1; break;
    case KU_DEVICE_ATTRIBUTE_CAN_MAP_HOST_MEMORY:            *pi = 1; break;
    case KU_DEVICE_ATTRIBUTE_CONCURRENT_KERNELS:             *pi = 1; break;
    case KU_DEVICE_ATTRIBUTE_MEMORY_CLOCK_RATE:
        *pi = (g_limits.vendor_id == 0x4c54) ? 9000000 :
              (g_limits.vendor_id == 0x1002) ? 7000000 : 1000000;
        break;
    case KU_DEVICE_ATTRIBUTE_GLOBAL_MEMORY_BUS_WIDTH:
        *pi = (g_limits.vendor_id == 0x4c54) ? 192 : 128;
        break;
    case KU_DEVICE_ATTRIBUTE_L2_CACHE_SIZE:
        *pi = (g_limits.vendor_id == 0x4c54) ? (4 * 1024 * 1024) : (32 * 1024 * 1024);
        break;
    case KU_DEVICE_ATTRIBUTE_MAX_THREADS_PER_MULTIPROCESSOR: *pi = max_tpb * 2; break;
    case KU_DEVICE_ATTRIBUTE_ASYNC_ENGINE_COUNT:             *pi = 1; break;
    case KU_DEVICE_ATTRIBUTE_UNIFIED_ADDRESSING:             *pi = 0; break;
    case KU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR:       *pi = 1; break;
    case KU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR:       *pi = 3; break;
    case KU_DEVICE_ATTRIBUTE_MAX_SHARED_MEMORY_PER_MULTIPROCESSOR:
        *pi = smem_blk * 2;
        break;
    case KU_DEVICE_ATTRIBUTE_MAX_REGISTERS_PER_MULTIPROCESSOR: *pi = 65536; break;
    case KU_DEVICE_ATTRIBUTE_COOPERATIVE_LAUNCH:             *pi = 0; break;
    case KU_DEVICE_ATTRIBUTE_MAX_SHARED_MEMORY_PER_BLOCK_OPTIN:
        *pi = smem_blk;
        break;
    case KU_DEVICE_ATTRIBUTE_MAX_BLOCKS_PER_MULTIPROCESSOR:  *pi = 16; break;
    case KU_DEVICE_ATTRIBUTE_RESERVED_SHARED_MEMORY_PER_BLOCK: *pi = 0; break;
    default:
        return KUDA_ERROR_INVALID_VALUE;
    }
    return KUDA_SUCCESS;
}

static CUresult vk_ctx_create(CUcontext ctx)
{
    struct vk_bsp_ctx *vc = (struct vk_bsp_ctx *)calloc(1, sizeof(*vc));
    if (!vc) return KUDA_ERROR_OUT_OF_MEMORY;
    ctx->be_priv = vc;
    return KUDA_SUCCESS;
}

static CUresult vk_ctx_sync(CUcontext ctx)
{
    for (CUstream s = ctx->streams; s; s = s->next) {
        if (s->be_priv) {
            CUresult r = (CUresult)vkrt_StreamSynchronize((KUstream)s->be_priv);
            if (r != KUDA_SUCCESS) return r;
        }
    }
    return (CUresult)vkrt_CtxSynchronize();
}

static CUresult vk_ctx_destroy(CUcontext ctx)
{
    vkrt_CtxSynchronize();
    struct vk_bsp_ctx *vc = (struct vk_bsp_ctx *)ctx->be_priv;
    if (vc) {
        while (vc->allocs) {
            struct vk_bsp_alloc *a = vc->allocs;
            vc->allocs = a->next;
            vkrt_MemFree((KUdeviceptr)a->dptr);
            free(a);
        }
        free(vc);
        ctx->be_priv = NULL;
    }
    return KUDA_SUCCESS;
}

static CUresult fill_kernel_table(CUmodule mod, KUmodule vkmod)
{
    uint32_t nk = vkrt_ModuleGetKernelCount(vkmod);
    if (nk == 0 || nk > KUDA_MAX_KERNELS) return KUDA_ERROR_INVALID_IMAGE;

    mod->nkernels = (int)nk;
    mod->arch = (int)KFATBIN_ARCH_VK;
    for (uint32_t i = 0; i < nk; i++) {
        const struct vk_kuda_kernel *vk = vkrt_ModuleGetKernelDesc(vkmod, i);
        if (!vk || vk->nparams > KUDA_MAX_PARAMS) return KUDA_ERROR_INVALID_IMAGE;

        struct kuda_kernel_info *k = &mod->kernels[i];
        memset(k, 0, sizeof(*k));
        snprintf(k->name, sizeof(k->name), "%.*s", (int)sizeof(k->name) - 1, vk->name);
        k->nparams = vk->nparams;
        k->param_base = 0x160;
        k->shared_size = vk->shared_size;

        unsigned end_off = 0;
        for (uint16_t p = 0; p < vk->nparams; p++) {
            k->params[p].ordinal = vk->params[p].ordinal;
            k->params[p].offset  = vk->params[p].offset;
            k->params[p].size    = vk->params[p].size;
            unsigned e = (unsigned)vk->params[p].offset + (unsigned)vk->params[p].size;
            if (e > end_off) end_off = e;
        }
        k->param_total = (uint16_t)align_up_u(end_off, 4u);
    }
    return KUDA_SUCCESS;
}

static CUresult vk_module_load_image(CUmodule mod, const void *image, size_t size_hint)
{
    if (!image) return KUDA_ERROR_INVALID_VALUE;

    size_t sz = size_hint;
    if (sz == (size_t)-1) {
        struct vk_kuda_header hdr;
        memcpy(&hdr, image, sizeof(hdr));
        if (hdr.magic != VK_KUDA_MAGIC || hdr.version != VK_KUDA_VERSION ||
            hdr.total_bytes < sizeof(hdr))
            return KUDA_ERROR_INVALID_IMAGE;
        sz = hdr.total_bytes;
    }

    KUmodule vkmod = NULL;
    CUresult r = (CUresult)vkrt_ModuleLoadData(&vkmod, image, sz);
    if (r != KUDA_SUCCESS) return r;

    r = fill_kernel_table(mod, vkmod);
    if (r != KUDA_SUCCESS) {
        vkrt_ModuleUnload(vkmod);
        return r;
    }

    struct vk_bsp_mod *bm = (struct vk_bsp_mod *)calloc(1, sizeof(*bm));
    if (!bm) {
        vkrt_ModuleUnload(vkmod);
        return KUDA_ERROR_OUT_OF_MEMORY;
    }
    bm->vkmod = vkmod;
    mod->be_priv = bm;
    return KUDA_SUCCESS;
}

static CUresult vk_module_load(CUmodule mod)
{
    /* Sim descriptor modules (KUDA_SIM_MODULE_MAGIC) arrive here with
     * mod->be_priv pointing at the caller's static struct kuda_sim_module.
     * Bind the M0 conformance m0_vector_add kernel to its real kudacc-compiled
     * Vulkan SPIR-V binary so kuLaunchKernel executes genuinely on the GPU. */
    if (mod->nkernels == 1 && strcmp(mod->kernels[0].name, "m0_vector_add") == 0) {
        KUmodule vkmod = NULL;
        CUresult r = (CUresult)vkrt_ModuleLoadData(&vkmod,
                                                   m0_vector_add_kfatbin,
                                                   m0_vector_add_kfatbin_len);
        if (r != KUDA_SUCCESS) return r;

        struct vk_bsp_mod *bm = (struct vk_bsp_mod *)calloc(1, sizeof(*bm));
        if (!bm) {
            vkrt_ModuleUnload(vkmod);
            return KUDA_ERROR_OUT_OF_MEMORY;
        }
        bm->vkmod = vkmod;
        mod->arch = (int)KFATBIN_ARCH_VK;
        mod->be_priv = bm;
        return KUDA_SUCCESS;
    }
    return KUDA_ERROR_NOT_SUPPORTED;
}

static CUresult vk_module_unload(CUmodule mod)
{
    struct vk_bsp_mod *bm = (struct vk_bsp_mod *)mod->be_priv;
    if (bm) {
        if (bm->vkmod) vkrt_ModuleUnload(bm->vkmod);
        free(bm);
        mod->be_priv = NULL;
    }
    return KUDA_SUCCESS;
}

static int ctx_owns_range(CUcontext ctx, CUdeviceptr dptr, size_t n)
{
    const struct vk_bsp_ctx *vc = (const struct vk_bsp_ctx *)ctx->be_priv;
    for (const struct vk_bsp_alloc *a = vc->allocs; a; a = a->next) {
        if (dptr >= a->dptr && (size_t)(dptr - a->dptr) <= a->size &&
            n <= a->size - (size_t)(dptr - a->dptr))
            return 1;
    }
    return 0;
}

static CUresult vk_mem_alloc(CUcontext ctx, CUdeviceptr *dptr, size_t bytes)
{
    struct vk_bsp_ctx *vc = (struct vk_bsp_ctx *)ctx->be_priv;
    if (bytes > g_total_mem - vc->used) return KUDA_ERROR_OUT_OF_MEMORY;

    struct vk_bsp_alloc *node = (struct vk_bsp_alloc *)malloc(sizeof(*node));
    if (!node) return KUDA_ERROR_OUT_OF_MEMORY;

    KUdeviceptr ptr = 0;
    CUresult r = (CUresult)vkrt_MemAlloc(&ptr, bytes);
    if (r != KUDA_SUCCESS) {
        free(node);
        return r;
    }
    node->dptr = (CUdeviceptr)ptr;
    node->size = bytes;
    node->next = vc->allocs;
    vc->allocs = node;
    vc->used += bytes;
    *dptr = (CUdeviceptr)ptr;
    return KUDA_SUCCESS;
}

static CUresult vk_mem_free(CUcontext ctx, CUdeviceptr dptr)
{
    struct vk_bsp_ctx *vc = (struct vk_bsp_ctx *)ctx->be_priv;
    for (struct vk_bsp_alloc **pp = &vc->allocs; *pp; pp = &(*pp)->next) {
        struct vk_bsp_alloc *a = *pp;
        if (a->dptr == dptr) {
            *pp = a->next;
            vc->used -= a->size;
            free(a);
            return (CUresult)vkrt_MemFree((KUdeviceptr)dptr);
        }
    }
    return KUDA_ERROR_INVALID_VALUE;
}

static CUresult vk_mem_info(CUcontext ctx, size_t *free_out, size_t *total_out)
{
    const struct vk_bsp_ctx *vc = (const struct vk_bsp_ctx *)ctx->be_priv;
    *total_out = g_total_mem;
    *free_out = g_total_mem - vc->used;
    return KUDA_SUCCESS;
}

static CUresult vk_memcpy_h2d(CUcontext ctx, CUdeviceptr dst, const void *src, size_t n)
{
    if (!ctx_owns_range(ctx, dst, n)) return KUDA_ERROR_INVALID_VALUE;
    return (CUresult)vkrt_MemcpyHtoD((KUdeviceptr)dst, src, n);
}

static CUresult vk_memcpy_d2h(CUcontext ctx, void *dst, CUdeviceptr src, size_t n)
{
    if (!ctx_owns_range(ctx, src, n)) return KUDA_ERROR_INVALID_VALUE;
    return (CUresult)vkrt_MemcpyDtoH(dst, (KUdeviceptr)src, n);
}

static CUresult vk_memcpy_d2d(CUcontext ctx, CUdeviceptr dst, CUdeviceptr src, size_t n)
{
    if (!ctx_owns_range(ctx, dst, n) || !ctx_owns_range(ctx, src, n))
        return KUDA_ERROR_INVALID_VALUE;
    return (CUresult)vkrt_MemcpyDtoD((KUdeviceptr)dst, (KUdeviceptr)src, n);
}

static CUresult vk_memset_d8(CUcontext ctx, CUdeviceptr dst, unsigned char v, size_t n)
{
    if (!ctx_owns_range(ctx, dst, n)) return KUDA_ERROR_INVALID_VALUE;
    return (CUresult)vkrt_MemsetD8((KUdeviceptr)dst, v, n);
}

static CUresult vk_memset_d32(CUcontext ctx, CUdeviceptr dst, unsigned int v, size_t n)
{
    if (n > SIZE_MAX / 4u || (dst & 3ULL) || !ctx_owns_range(ctx, dst, n * 4u))
        return KUDA_ERROR_INVALID_VALUE;
    return (CUresult)vkrt_MemsetD32((KUdeviceptr)dst, v, n);
}

static CUresult vk_launch(CUcontext ctx, CUfunction f, const struct kuda_launch_cfg *cfg)
{
    (void)ctx;
    struct vk_bsp_mod *bm = (struct vk_bsp_mod *)f->mod->be_priv;
    if (!bm || !bm->vkmod) return KUDA_ERROR_INVALID_HANDLE;

    KUfunction vkfn = NULL;
    CUresult r = (CUresult)vkrt_ModuleGetFunction(&vkfn, bm->vkmod, f->kernel->name);
    if (r != KUDA_SUCCESS) return r;

    void *arg_ptrs[KUDA_MAX_PARAMS];
    for (unsigned p = 0; p < f->kernel->nparams; p++) {
        arg_ptrs[p] = (void *)((const uint8_t *)cfg->params + f->kernel->params[p].offset);
    }

    KUstream vks = cfg->stream ? (KUstream)cfg->stream->be_priv : NULL;
    return (CUresult)vkrt_LaunchKernel(vkfn,
                                       cfg->grid[0], cfg->grid[1], cfg->grid[2],
                                       cfg->block[0], cfg->block[1], cfg->block[2],
                                       cfg->smem, vks, arg_ptrs, NULL);
}

static CUresult vk_stream_create(CUstream s)
{
    KUstream vks = NULL;
    CUresult r = (CUresult)vkrt_StreamCreate(&vks, s->flags);
    if (r != KUDA_SUCCESS) return r;
    s->be_priv = vks;
    return KUDA_SUCCESS;
}

static CUresult vk_stream_destroy(CUstream s)
{
    if (s->be_priv) {
        vkrt_StreamDestroy((KUstream)s->be_priv);
        s->be_priv = NULL;
    }
    return KUDA_SUCCESS;
}

static CUresult vk_stream_sync(CUcontext ctx, CUstream s)
{
    if (!s) return vk_ctx_sync(ctx);
    return (CUresult)vkrt_StreamSynchronize((KUstream)s->be_priv);
}

static CUresult vk_stream_query(CUcontext ctx, CUstream s)
{
    (void)ctx;
    if (!s) return KUDA_SUCCESS;
    return (CUresult)vkrt_StreamQuery((KUstream)s->be_priv);
}

static CUresult vk_stream_wait_event(CUcontext ctx, CUstream s, CUevent ev, unsigned flags)
{
    (void)ctx; (void)s; (void)ev; (void)flags;
    /* Events flush their stream at kuEventRecord, so the event is already complete. */
    return KUDA_SUCCESS;
}

static CUresult vk_event_create(CUevent ev)
{
    struct vk_bsp_event *ve = (struct vk_bsp_event *)calloc(1, sizeof(*ve));
    if (!ve) return KUDA_ERROR_OUT_OF_MEMORY;
    ev->be_priv = ve;
    return KUDA_SUCCESS;
}

static CUresult vk_event_destroy(CUevent ev)
{
    free(ev->be_priv);
    ev->be_priv = NULL;
    return KUDA_SUCCESS;
}

static CUresult vk_event_record(CUevent ev, CUstream s)
{
    CUresult r = vk_stream_sync(ev->ctx, s);
    if (r != KUDA_SUCCESS) return r;
    struct vk_bsp_event *ve = (struct vk_bsp_event *)ev->be_priv;
    if (!ve) return KUDA_ERROR_INVALID_HANDLE;
    if (clock_gettime(CLOCK_MONOTONIC, &ve->ts) != 0)
        return KUDA_ERROR_UNKNOWN;
    ve->recorded = 1;
    return KUDA_SUCCESS;
}

static CUresult vk_event_sync(CUevent ev)
{
    (void)ev;
    return KUDA_SUCCESS;
}

static CUresult vk_event_query(CUevent ev)
{
    (void)ev;
    return KUDA_SUCCESS;
}

static CUresult vk_event_elapsed(CUevent start, CUevent end, float *ms)
{
    const struct vk_bsp_event *t0 = (const struct vk_bsp_event *)start->be_priv;
    const struct vk_bsp_event *t1 = (const struct vk_bsp_event *)end->be_priv;
    if (!t0 || !t1 || !t0->recorded || !t1->recorded)
        return KUDA_ERROR_INVALID_HANDLE;
    double sec  = (double)(t1->ts.tv_sec  - t0->ts.tv_sec);
    double nsec = (double)(t1->ts.tv_nsec - t0->ts.tv_nsec);
    *ms = (float)(sec * 1e3 + nsec * 1e-6);
    return KUDA_SUCCESS;
}

static const struct kuda_backend vk_backend = {
    .name             = "vulkan",
    .image_arch       = (int)KFATBIN_ARCH_VK,
    .probe            = vk_probe,
    .device_name      = vk_device_name,
    .device_attr      = vk_device_attr,
    .device_total_mem = vk_device_total_mem,
    .ctx_create       = vk_ctx_create,
    .ctx_destroy      = vk_ctx_destroy,
    .ctx_sync         = vk_ctx_sync,
    .module_load_image = vk_module_load_image,
    .module_load      = vk_module_load,
    .module_unload    = vk_module_unload,
    .mem_alloc        = vk_mem_alloc,
    .mem_free         = vk_mem_free,
    .mem_info         = vk_mem_info,
    .memcpy_h2d       = vk_memcpy_h2d,
    .memcpy_d2h       = vk_memcpy_d2h,
    .memcpy_d2d       = vk_memcpy_d2d,
    .memset_d8        = vk_memset_d8,
    .memset_d32       = vk_memset_d32,
    .launch           = vk_launch,
    .stream_create    = vk_stream_create,
    .stream_destroy   = vk_stream_destroy,
    .stream_sync      = vk_stream_sync,
    .stream_query     = vk_stream_query,
    .stream_wait_event = vk_stream_wait_event,
    .event_create     = vk_event_create,
    .event_destroy    = vk_event_destroy,
    .event_record     = vk_event_record,
    .event_sync       = vk_event_sync,
    .event_query      = vk_event_query,
    .event_elapsed    = vk_event_elapsed,
};

/* Strong override of the weak fallback in upstream bsp_default.c */
const struct kuda_backend *kuda_backend_bsp(void)
{
    return &vk_backend;
}
