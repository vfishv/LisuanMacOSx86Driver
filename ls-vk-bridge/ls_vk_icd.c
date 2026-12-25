/*
 * ls_vk_icd.c - macOS Mach-O Vulkan 1.3 ICD wrapper (libvulkan_lisuan.dylib)
 *               hosting Lisuan Linux libvulkan_gf.so + libSC.so via elfhost.
 *
 * Exports standard Khronos Vulkan ICD symbols so BOTH:
 *   1. NullMoth NVMTLDriver.bundle (direct dlopen -> vk_icdGetInstanceProcAddr)
 *   2. Khronos Vulkan Loader (libvulkan.dylib + VK_ICD_FILENAMES=lisuan_icd.json)
 * can load and drive Lisuan 7G100 (4c54:5006) transparently on macOS x86-64.
 */
#include "elfhost.h"
#include "drm_backend.h"
#include "sc_shader_cache.h"

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define VK_EXPORT __attribute__((visibility("default")))

typedef VkResult (VKAPI_PTR *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(uint32_t *pSupportedVersion);
typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_vk_icdGetPhysicalDeviceProcAddr)(VkInstance instance, const char *pName);

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;
static elfhost_module *g_vk_mod = NULL;
static char g_libdir[PATH_MAX];
static int  g_use_linux_cxx = 0;

static PFN_vkGetInstanceProcAddr                   p_gipa = NULL;
static PFN_vk_icdGetPhysicalDeviceProcAddr         p_gpda = NULL;
static PFN_vk_icdNegotiateLoaderICDInterfaceVersion p_neg  = NULL;
static PFN_vkGetDeviceProcAddr                     p_gdpa = NULL;
static PFN_vkCreateShaderModule                    p_csm  = NULL;
static PFN_vkGetPhysicalDeviceProperties2          p_gpdp2 = NULL;
static PFN_vkGetPhysicalDeviceProperties2KHR       p_gpdp2_khr = NULL;
static int                                         g_hw_dp4a_active = 0;

/*
 * SPIR-V 1.3.246 compatibility sanitizer for libvulkan_gf.so + libSC.so:
 *   1. Strips VK_KHR_shader_float_controls2 (OpCapability 6029, SPV_KHR_float_controls2,
 *      OpDecorate FPFastMathMode = 40) which postdates libvulkan_gf.so (Vulkan 1.3.246).
 *   2. Widens scalar 1-bit (bool), 8-bit, and 16-bit integer OpPhi instructions to 32-bit:
 *      libvulkan_gf.so's dxil_nir_lower_upcast_phis(nir, 16) promotes <16-bit phis to
 *      DXIL `phi i16`, which triggers an LLVM verifier abort in libSC.so
 *      (`PHINode should have one entry for each predecessor... %N = phi i16`), while
 *      Disable16BitHP=1 hits an infinite loop in Mesa 22.0.4 nir_lower_bit_size.
 *      Widening only OpPhi to 32-bit in SPIR-V keeps 8/16-bit ALU/storage intact and
 *      prevents `phi i16` from ever reaching libSC.so.
 */
static int spirv_is_terminator(uint32_t op) {
    return (op >= 249 && op <= 255) || op == 4416;
}

typedef struct {
    uint32_t pred_bb;
    uint32_t new_id;
    uint32_t dst_type;
    uint32_t src_val;
    uint8_t  kind; /* 0=UConvert(u8/u16->u32), 1=SConvert(i8/i16->i32), 2=Select(bool->u32) */
} phi_in_fix;

typedef struct {
    uint32_t phi_bb;
    uint32_t orig_res;
    uint32_t orig_type;
    uint32_t phi32_id;
    uint8_t  kind; /* 0=UConvert(u32->u8/u16), 1=SConvert(i32->i8/i16), 2=INotEqual(u32!=0->bool) */
} phi_out_fix;

typedef struct {
    size_t   inst_off;
    uint32_t phi32_id;
    uint32_t phi32_type;
    size_t   in_start;
    size_t   in_count;
} phi_inst_fix;

static uint32_t *spirv_sanitize_for_gf(const uint32_t *w, size_t nw, size_t *out_nw) {
    if (nw < 5 || w[0] != 0x07230203u) return NULL;
    uint32_t bound = w[3];
    if (bound == 0 || bound > (1u << 22)) return NULL;

    int need_fc2 = 0;
    uint8_t *tflag = (uint8_t *)calloc(bound, 1); /* 1=u8/u16, 2=i8/i16, 3=bool */
    if (!tflag) return NULL;

    uint32_t u32_ty = 0, i32_ty = 0, u32_zero = 0, u32_one = 0;
    size_t first_func_off = nw;
    for (size_t i = 5; i < nw; ) {
        uint32_t op = w[i] & 0xffffu, wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;
        if (op == 17 && wc >= 2 && w[i + 1] == 6029) need_fc2 = 1;
        else if (op == 10 && wc >= 2 && strstr((const char *)&w[i + 1], "SPV_KHR_float_controls2")) need_fc2 = 1;
        else if (op == 71 && wc >= 3 && w[i + 2] == 40) need_fc2 = 1;
        else if (op == 20 && wc == 2 && w[i + 1] < bound) tflag[w[i + 1]] = 3; /* OpTypeBool */
        else if (op == 21 && wc == 4 && w[i + 1] < bound) { /* OpTypeInt */
            uint32_t tid = w[i + 1], bits = w[i + 2], sgn = w[i + 3];
            if (bits == 8 || bits == 16) tflag[tid] = sgn ? 2 : 1;
            else if (bits == 32) {
                if (sgn == 0 && !u32_ty) u32_ty = tid;
                if (sgn == 1 && !i32_ty) i32_ty = tid;
            }
        } else if (op == 43 && wc == 4 && u32_ty && w[i + 1] == u32_ty) { /* OpConstant */
            if (w[i + 3] == 0 && !u32_zero) u32_zero = w[i + 2];
            if (w[i + 3] == 1 && !u32_one)  u32_one  = w[i + 2];
        } else if (op == 54 && first_func_off == nw) {
            first_func_off = i;
        }
        i += wc;
    }

    size_t n_phis = 0, n_ins = 0;
    int need_u32 = 0, need_i32 = 0, need_bool_consts = 0;
    for (size_t i = first_func_off; i < nw; ) {
        uint32_t op = w[i] & 0xffffu, wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;
        if (op == 245 && wc >= 5 && w[i + 1] < bound && tflag[w[i + 1]] != 0) {
            uint8_t fl = tflag[w[i + 1]];
            if (fl == 1) need_u32 = 1;
            else if (fl == 2) need_i32 = 1;
            else if (fl == 3) { need_u32 = 1; need_bool_consts = 1; }
            n_phis++;
            n_ins += (wc - 3) / 2;
        }
        i += wc;
    }

    if (!need_fc2 && n_phis == 0) {
        free(tflag);
        return NULL;
    }

    if (n_phis == 0) {
        free(tflag);
        uint32_t *clean = (uint32_t *)malloc(nw * 4);
        if (!clean) return NULL;
        size_t o = 0;
        for (size_t i = 0; i < 5; i++) clean[o++] = w[i];
        for (size_t i = 5; i < nw; ) {
            uint32_t op = w[i] & 0xffffu, wc = w[i] >> 16;
            if (wc == 0 || i + wc > nw) break;
            int drop = (op == 17 && wc >= 2 && w[i + 1] == 6029) ||
                       (op == 10 && wc >= 2 && strstr((const char *)&w[i + 1], "SPV_KHR_float_controls2") != NULL) ||
                       (op == 71 && wc >= 3 && w[i + 2] == 40);
            if (!drop) { memcpy(&clean[o], &w[i], wc * 4); o += wc; }
            i += wc;
        }
        *out_nw = o;
        return clean;
    }

    uint32_t new_bound = bound;
    int emit_u32_ty = 0, emit_i32_ty = 0, emit_u32_zero = 0, emit_u32_one = 0;
    if (need_u32 && !u32_ty) { u32_ty = new_bound++; emit_u32_ty = 1; }
    if (need_i32 && !i32_ty) { i32_ty = new_bound++; emit_i32_ty = 1; }
    if (need_bool_consts && !u32_zero) { u32_zero = new_bound++; emit_u32_zero = 1; }
    if (need_bool_consts && !u32_one)  { u32_one  = new_bound++; emit_u32_one  = 1; }

    phi_inst_fix *pfix = (phi_inst_fix *)calloc(n_phis, sizeof *pfix);
    phi_out_fix  *ofix = (phi_out_fix *)calloc(n_phis, sizeof *ofix);
    phi_in_fix   *ifix = (phi_in_fix *)calloc(n_ins ? n_ins : 1, sizeof *ifix);
    if (!pfix || !ofix || !ifix) {
        free(tflag); free(pfix); free(ofix); free(ifix);
        return NULL;
    }

    size_t pi = 0, ii = 0;
    uint32_t cur_bb = 0;
    for (size_t i = first_func_off; i < nw; ) {
        uint32_t op = w[i] & 0xffffu, wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;
        if (op == 248 && wc >= 2) cur_bb = w[i + 1];
        else if (op == 245 && wc >= 5 && w[i + 1] < bound && tflag[w[i + 1]] != 0) {
            uint8_t fl = tflag[w[i + 1]];
            uint8_t kind = (fl == 1) ? 0 : (fl == 2) ? 1 : 2;
            uint32_t wide_ty = (kind == 1) ? i32_ty : u32_ty;
            uint32_t phi32 = new_bound++;
            pfix[pi].inst_off   = i;
            pfix[pi].phi32_id   = phi32;
            pfix[pi].phi32_type = wide_ty;
            pfix[pi].in_start   = ii;
            pfix[pi].in_count   = (wc - 3) / 2;
            ofix[pi].phi_bb     = cur_bb;
            ofix[pi].orig_res   = w[i + 2];
            ofix[pi].orig_type  = w[i + 1];
            ofix[pi].phi32_id   = phi32;
            ofix[pi].kind       = kind;
            for (size_t k = 3; k + 1 < wc; k += 2) {
                ifix[ii].pred_bb  = w[i + k + 1];
                ifix[ii].new_id   = new_bound++;
                ifix[ii].dst_type = wide_ty;
                ifix[ii].src_val  = w[i + k];
                ifix[ii].kind     = kind;
                ii++;
            }
            pi++;
        }
        i += wc;
    }

    /* Extra words: up to 16 for types/consts + 6 per incoming fix + 5 per outgoing fix */
    size_t max_words = nw + 32 + ii * 6 + pi * 5;
    uint32_t *out = (uint32_t *)malloc(max_words * 4);
    if (!out) {
        free(tflag); free(pfix); free(ofix); free(ifix);
        return NULL;
    }

    size_t o = 0;
    for (size_t i = 0; i < 5; i++) out[o++] = w[i];
    out[3] = new_bound;

    size_t next_pfix = 0;
    cur_bb = 0;
    int pending_out_bb = 0;
    int emitted_in_for_bb = 0;
    int inserted_types = 0;

    for (size_t i = 5; i < nw; ) {
        uint32_t op = w[i] & 0xffffu, wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;

        if (!inserted_types && i == first_func_off) {
            inserted_types = 1;
            if (emit_u32_ty) { out[o++] = (4u << 16) | 21u; out[o++] = u32_ty; out[o++] = 32u; out[o++] = 0u; }
            if (emit_i32_ty) { out[o++] = (4u << 16) | 21u; out[o++] = i32_ty; out[o++] = 32u; out[o++] = 1u; }
            if (emit_u32_zero) { out[o++] = (4u << 16) | 43u; out[o++] = u32_ty; out[o++] = u32_zero; out[o++] = 0u; }
            if (emit_u32_one)  { out[o++] = (4u << 16) | 43u; out[o++] = u32_ty; out[o++] = u32_one;  out[o++] = 1u; }
        }

        if (need_fc2) {
            int drop = (op == 17 && wc >= 2 && w[i + 1] == 6029) ||
                       (op == 10 && wc >= 2 && strstr((const char *)&w[i + 1], "SPV_KHR_float_controls2") != NULL) ||
                       (op == 71 && wc >= 3 && w[i + 2] == 40);
            if (drop) { i += wc; continue; }
        }

        if (op == 248 && wc >= 2) { /* OpLabel */
            cur_bb = w[i + 1];
            emitted_in_for_bb = 0;
            pending_out_bb = 0;
            for (size_t k = 0; k < pi; k++) {
                if (ofix[k].phi_bb == cur_bb) { pending_out_bb = 1; break; }
            }
            memcpy(&out[o], &w[i], wc * 4);
            o += wc;
            i += wc;
            continue;
        }

        /* Emit outgoing trunc/compare conversions right after the block's OpPhi group */
        if (pending_out_bb && op != 245 && op != 8 && op != 317) {
            pending_out_bb = 0;
            for (size_t k = 0; k < pi; k++) {
                if (ofix[k].phi_bb != cur_bb) continue;
                if (ofix[k].kind == 2) {
                    /* OpINotEqual(171) %bool %orig_res %phi32_id %u32_zero */
                    out[o++] = (5u << 16) | 171u;
                    out[o++] = ofix[k].orig_type;
                    out[o++] = ofix[k].orig_res;
                    out[o++] = ofix[k].phi32_id;
                    out[o++] = u32_zero;
                } else {
                    /* OpUConvert(114) or OpSConvert(113) %orig_type %orig_res %phi32_id */
                    out[o++] = (4u << 16) | (ofix[k].kind == 1 ? 113u : 114u);
                    out[o++] = ofix[k].orig_type;
                    out[o++] = ofix[k].orig_res;
                    out[o++] = ofix[k].phi32_id;
                }
            }
        }

        /* Emit incoming widen conversions right before pred_bb's merge or terminator */
        if (!emitted_in_for_bb && cur_bb != 0 && (op == 246 || op == 247 || spirv_is_terminator(op))) {
            emitted_in_for_bb = 1;
            for (size_t k = 0; k < ii; k++) {
                if (ifix[k].pred_bb != cur_bb) continue;
                if (ifix[k].kind == 2) {
                    /* OpSelect(169) %u32 %new_id %src_bool %u32_one %u32_zero */
                    out[o++] = (6u << 16) | 169u;
                    out[o++] = ifix[k].dst_type;
                    out[o++] = ifix[k].new_id;
                    out[o++] = ifix[k].src_val;
                    out[o++] = u32_one;
                    out[o++] = u32_zero;
                } else {
                    /* OpUConvert(114) or OpSConvert(113) %u32/%i32 %new_id %src_val */
                    out[o++] = (4u << 16) | (ifix[k].kind == 1 ? 113u : 114u);
                    out[o++] = ifix[k].dst_type;
                    out[o++] = ifix[k].new_id;
                    out[o++] = ifix[k].src_val;
                }
            }
        }

        /* Rewrite matching OpPhi instruction */
        if (next_pfix < pi && i == pfix[next_pfix].inst_off) {
            const phi_inst_fix *pf = &pfix[next_pfix++];
            out[o++] = w[i];
            out[o++] = pf->phi32_type;
            out[o++] = pf->phi32_id;
            for (size_t k = 0; k < pf->in_count; k++) {
                out[o++] = ifix[pf->in_start + k].new_id;
                out[o++] = ifix[pf->in_start + k].pred_bb;
            }
            i += wc;
            continue;
        }

        memcpy(&out[o], &w[i], wc * 4);
        o += wc;
        i += wc;
    }

    free(tflag); free(pfix); free(ofix); free(ifix);
    *out_nw = o;
    return out;
}

static VkResult VKAPI_CALL icd_CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *pCreateInfo,
                                                  const VkAllocationCallbacks *pAllocator, VkShaderModule *pShaderModule) {
    if (!p_csm) return VK_ERROR_INITIALIZATION_FAILED;
    if (pCreateInfo && pCreateInfo->pCode && pCreateInfo->codeSize >= 20 && (pCreateInfo->codeSize & 3) == 0) {
        size_t nw = pCreateInfo->codeSize / 4;
        size_t new_nw = 0;
        uint32_t *clean = spirv_sanitize_for_gf(pCreateInfo->pCode, nw, &new_nw);
        if (clean) {
            VkShaderModuleCreateInfo copy = *pCreateInfo;
            copy.codeSize = new_nw * 4;
            copy.pCode = clean;
            VkResult vr = p_csm(device, &copy, pAllocator, pShaderModule);
            free(clean);
            return vr;
        }
    }
    return p_csm(device, pCreateInfo, pAllocator, pShaderModule);
}

#ifdef LS_RDEV_API_TRACE
#include "vk_api_trace.h"
#endif

static PFN_vkVoidFunction VKAPI_CALL icd_GetDeviceProcAddr(VkDevice device, const char *pName) {
    if (!p_gdpa) return NULL;
    PFN_vkVoidFunction fn = p_gdpa(device, pName);
    if (fn && pName && !strcmp(pName, "vkCreateShaderModule")) {
        p_csm = (PFN_vkCreateShaderModule)fn;
        return (PFN_vkVoidFunction)icd_CreateShaderModule;
    }
#ifdef LS_RDEV_API_TRACE
    return vt_wrap(pName, fn);
#else
    return fn;
#endif
}

static int file_readable(const char *path) {
    return path && path[0] && access(path, R_OK) == 0;
}

static void pick_libdir(void) {
    const char *env = getenv("LS_VK_LIBDIR");
    if (env && env[0]) {
        char probe[PATH_MAX];
        snprintf(probe, sizeof probe, "%s/libvulkan_gf.so", env);
        if (file_readable(probe)) { snprintf(g_libdir, sizeof g_libdir, "%s", env); return; }
    }
    Dl_info di;
    if (dladdr((const void *)pick_libdir, &di) && di.dli_fname) {
        char dir[PATH_MAX], probe[PATH_MAX];
        snprintf(dir, sizeof dir, "%s", di.dli_fname);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            snprintf(probe, sizeof probe, "%s/linux/libvulkan_gf.so", dir);
            if (file_readable(probe)) { snprintf(g_libdir, sizeof g_libdir, "%s/linux", dir); return; }
        }
    }
    char home_fallback[PATH_MAX] = "";
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(home_fallback, sizeof home_fallback, "%s/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu", home);
    }
    const char *kFallbacks[] = {
        "/Library/GPUBundles/lisuan/linux",
        home_fallback[0] ? home_fallback : NULL,
    };
    for (size_t i = 0; i < sizeof kFallbacks / sizeof kFallbacks[0]; i++) {
        if (!kFallbacks[i]) continue;
        char probe[PATH_MAX];
        snprintf(probe, sizeof probe, "%s/libvulkan_gf.so", kFallbacks[i]);
        if (file_readable(probe)) { snprintf(g_libdir, sizeof g_libdir, "%s", kFallbacks[i]); return; }
    }
}

/*
 * libSC.so LLVM SelectionDAG infinite-loop fix (G100TargetLowering::isTypeDesirableForOp):
 *   G100TargetLowering puts MVT::i8 (3) in I32CrfRegClass (so isTypeLegal(i8) == true),
 *   sets SHL(0xa9)/SRA(0xaa)/SRL(0xab) on i8 to Custom (LowerShl/Sra/Srl widen to i32 and
 *   truncate back to i8), and sets ADD(0x3a)/SUB(0x3b)/MUL(0x3d)/AND(0xa5)/OR(0xa6)/XOR(0xa7)
 *   on i8 to Promote to i32 — without overriding TargetLowering::isTypeDesirableForOp().
 *   Because the inherited default returns isTypeLegal(VT) == true for MVT::i8, LLVM's
 *   TargetLowering::SimplifyDemandedBits (case ISD::TRUNCATE) narrows truncate(srl(zext(i8), c))
 *   back into i8 srl after LegalizeDAG, causing an infinite loop with G100TargetLowering::LowerSrl
 *   (100% reproduced on iTerm2's iTermBlockVertexShader: `(u8 >> 1) & 1`, spinning CPU at 100%).
 *   Replacing the inherited slot in G100TargetLowering's vtable with this hook returns false for
 *   non-legal MVT::i8 ALU/shift ops while forwarding everything else to the original method.
 */
typedef uint8_t (*pfn_is_type_desirable_t)(const void *tli, uint32_t op, uint32_t vt_lo, const void *vt_hi);
static pfn_is_type_desirable_t g_orig_is_type_desirable = NULL;

static uint8_t g100_is_type_desirable_for_op(const void *tli, uint32_t op,
                                             uint32_t vt_lo, const void *vt_hi) {
    if ((vt_lo & 0xffu) == 3u && vt_hi == NULL) { /* MVT::i8 simple value type */
        switch (op) {
        case 0x3au: /* ISD::ADD */
        case 0x3bu: /* ISD::SUB */
        case 0x3du: /* ISD::MUL */
        case 0xa5u: /* ISD::AND */
        case 0xa6u: /* ISD::OR  */
        case 0xa7u: /* ISD::XOR */
        case 0xa9u: /* ISD::SHL */
        case 0xaau: /* ISD::SRA */
        case 0xabu: /* ISD::SRL */
            return 0;
        default:
            break;
        }
    }
    return g_orig_is_type_desirable(tli, op, vt_lo, vt_hi);
}

static void patch_libsc_i8_desirable(void *vt, size_t vt_sz, void *orig) {
    if (!vt || !orig || vt_sz < 24 || (vt_sz & 7u) != 0) return;

    uint64_t *slots = (uint64_t *)vt;
    size_t nslots = vt_sz / 8;
    size_t match_idx = 0, matches = 0;
    uint64_t want = (uint64_t)(uintptr_t)orig;
    for (size_t i = 2; i < nslots; i++) {
        if (slots[i] == want) {
            match_idx = i;
            matches++;
        }
    }
    if (matches != 1) return;

    __atomic_store_n(&g_orig_is_type_desirable, (pfn_is_type_desirable_t)orig, __ATOMIC_RELEASE);
    __atomic_store_n(&slots[match_idx], (uint64_t)(uintptr_t)g100_is_type_desirable_for_op, __ATOMIC_RELEASE);
    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] hooked G100TargetLowering::isTypeDesirableForOp (vtable slot %zu)\n", match_idx);
    }
}

/*
 * libSC.so G100PreRATrivials::optH2FInsts() missing SubReg copy fix:
 *   In libSC.so, G100PreRATrivials::runOnMachineFunction collects H2F_16to32_SPOS1_HH_V1 (0x781)
 *   into H2FInsts and calls optH2FInsts() (0x5ce56c) to fold away redundant zero-offset
 *   Bfei_U16_V1 (0x2dc) producers:
 *     H2F->getOperand(1).setReg(DefMI->getOperand(1).getReg());
 *   Unlike optBfeiInsts() (which guards against non-zero SubReg via `testl $0xfff00, 0x28(%rax)`
 *   at 0x5d649f), optH2FInsts() neither skips nor copies bits [19:8] (SubReg) of MachineOperand.
 *   Whenever Bfei_U16_V1 reads a vector-load subregister (e.g. %5.ssub1 from LD_V2I32_1D for
 *   half4/uint2 loads, or %32.ssub{1,2,3} from SMRD_v4i16 for threadgroup half4), the folded
 *   H2F_16to32_SPOS1_HH_V1 drops SubReg to 0 and reads the base lane ($r0) instead of $r1/$r2/$r3
 *   (e.g. half4(1,2,4,8) -> (1,2,1,8), threadgroup half4 -> (x,x,x,x), and VideoToolbox
 *   VTMTSComputeFunction 420f NV12->BGRA reads Y in place of V -> pink/green Memoji).
 *   Pre-hooking G100PreRATrivials::runOnMachineFunction() via _ZTV17G100PreRATrivials folds
 *   SubReg != 0 Bfei_U16_V1 -> H2F_16to32_SPOS1_HH_V1 pairs BEFORE stock optH2FInsts() runs,
 *   copying both Reg and SubReg (both opcodes share identical op[1] RegClass=512 in G100Insts).
 *   Exact ABI fingerprint bytes are verified in optH2FInsts() and runOnMachineFunction() before
 *   installing the hook so any future libSC.so build with different layout is skipped safely.
 */
typedef uint8_t (*pfn_prera_run_t)(void *pass, void *mf);
typedef void   *(*pfn_mri_get_vreg_def_t)(const void *mri, uint32_t reg);
typedef void   *(*pfn_mri_use_begin_t)(const void *mri, uint32_t reg);
typedef void    (*pfn_mo_set_reg_t)(void *mo, uint32_t reg);
typedef void    (*pfn_mi_erase_t)(void *mi);

static pfn_prera_run_t        g_orig_prera_run   = NULL;
static pfn_mri_get_vreg_def_t g_mri_get_vreg_def = NULL;
static pfn_mri_use_begin_t    g_mri_use_begin    = NULL;
static pfn_mo_set_reg_t       g_mo_set_reg       = NULL;
static pfn_mi_erase_t         g_mi_erase         = NULL;

static uint8_t g100_prera_run_hook(void *pass, void *mf) {
    uint8_t pre_changed = 0;
    if (mf && g_mri_get_vreg_def && g_mri_use_begin && g_mo_set_reg && g_mi_erase) {
        const void *mri = *(const void *const *)((const uint8_t *)mf + 0x28);
        const void *mbb_end = (const uint8_t *)mf + 0x158;
        void *mbb = *(void **)((uint8_t *)mf + 0x160);
        while (mri && mbb && mbb != mbb_end) {
            const void *mi_end = (const uint8_t *)mbb + 0x18;
            void *mi = *(void **)((uint8_t *)mbb + 0x20);
            while (mi && mi != mi_end) {
                void *next_mi = *(void **)((uint8_t *)mi + 0x08);
                const uint16_t *mcid = *(const uint16_t *const *)((const uint8_t *)mi + 0x10);
                if (mcid && *mcid == 0x781u) { /* H2F_16to32_SPOS1_HH_V1 */
                    uint8_t *ops = *(uint8_t **)((uint8_t *)mi + 0x20);
                    if (ops) {
                        uint8_t *h2f_src = ops + 0x28; /* op[1] */
                        uint32_t h2f_meta = *(const uint32_t *)h2f_src;
                        if ((h2f_meta & 0xffu) == 0u && (h2f_meta & 0xfff00u) == 0u) {
                            uint32_t src_reg = *(const uint32_t *)(h2f_src + 0x08);
                            if (src_reg & 0x80000000u) {
                                void *def_mi = g_mri_get_vreg_def(mri, src_reg);
                                if (def_mi) {
                                    const uint16_t *def_mcid = *(const uint16_t *const *)((const uint8_t *)def_mi + 0x10);
                                    uint8_t *def_ops = *(uint8_t **)((uint8_t *)def_mi + 0x20);
                                    if (def_mcid && *def_mcid == 0x2dcu && def_ops) { /* Bfei_U16_V1 */
                                        int64_t imm = *(const int64_t *)(def_ops + 0x68);
                                        uint8_t *bfei_src = def_ops + 0x28;
                                        uint32_t bfei_meta = *(const uint32_t *)bfei_src;
                                        uint32_t bfei_sub = bfei_meta & 0xfff00u;
                                        uint32_t bfei_reg = *(const uint32_t *)(bfei_src + 0x08);
                                        if (imm == 0 && (bfei_meta & 0xffu) == 0u &&
                                            bfei_sub != 0u && (bfei_reg & 0x80000000u)) {
                                            g_mo_set_reg(h2f_src, bfei_reg);
                                            uint32_t cur = *(uint32_t *)h2f_src;
                                            *(uint32_t *)h2f_src = (cur & 0xfff000ffu) | bfei_sub;
                                            pre_changed = 1;
                                            if (def_mi != next_mi && g_mri_use_begin(mri, src_reg) == NULL) {
                                                g_mi_erase(def_mi);
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                mi = next_mi;
            }
            mbb = *(void **)((uint8_t *)mbb + 0x08);
        }
    }
    uint8_t orig_changed = g_orig_prera_run(pass, mf);
    return (uint8_t)(orig_changed | pre_changed);
}

static void patch_libsc_h2f_subreg(void *vt, size_t vt_sz, void *orig, size_t run_sz,
                                   void *opth2f, size_t h2f_sz, void *getdef,
                                   void *usebeg, void *setreg, void *erase) {
    if (!vt || !orig || !opth2f || !getdef || !usebeg || !setreg || !erase ||
        vt_sz < 24 || (vt_sz & 7u) != 0 || h2f_sz < 0x80 || run_sz < 0x120) {
        return;
    }

    /* Fingerprint exact ABI offsets in optH2FInsts() and runOnMachineFunction(). */
    const uint8_t *hc = (const uint8_t *)opth2f;
    const uint8_t *rc = (const uint8_t *)orig;
    static const uint8_t k_cmp_bfei[5] = { 0x66, 0x81, 0x38, 0xdc, 0x02 };             /* cmpw $0x2dc, (%rax) */
    static const uint8_t k_cmp_imm[5]  = { 0x48, 0x83, 0x78, 0x68, 0x00 };             /* cmpq $0x0, 0x68(%rax) */
    static const uint8_t k_mov_reg[3]  = { 0x8b, 0x70, 0x30 };                         /* mov 0x30(%rax), %esi */
    static const uint8_t k_add_op1[4]  = { 0x48, 0x83, 0xc7, 0x28 };                   /* add $0x28, %rdi */
    static const uint8_t k_mf_mri[4]   = { 0x48, 0x8b, 0x40, 0x28 };                   /* mov 0x28(%rax), %rax */
    static const uint8_t k_mf_mbb[7]   = { 0x48, 0x8b, 0x80, 0x60, 0x01, 0x00, 0x00 }; /* mov 0x160(%rax), %rax */
    if (memcmp(hc + 0x5d, k_cmp_bfei, sizeof k_cmp_bfei) != 0 ||
        memcmp(hc + 0x69, k_cmp_imm,  sizeof k_cmp_imm)  != 0 ||
        memcmp(hc + 0x74, k_mov_reg,  sizeof k_mov_reg)  != 0 ||
        memcmp(hc + 0x7a, k_add_op1,  sizeof k_add_op1)  != 0 ||
        memcmp(rc + 0x108, k_mf_mri,  sizeof k_mf_mri)   != 0 ||
        memcmp(rc + 0x118, k_mf_mbb,  sizeof k_mf_mbb)   != 0) {
        return;
    }

    uint64_t *slots = (uint64_t *)vt;
    size_t nslots = vt_sz / 8;
    size_t match_idx = 0, matches = 0;
    uint64_t want = (uint64_t)(uintptr_t)orig;
    for (size_t i = 2; i < nslots; i++) {
        if (slots[i] == want) {
            match_idx = i;
            matches++;
        }
    }
    if (matches != 1) return;

    __atomic_store_n(&g_mri_get_vreg_def, (pfn_mri_get_vreg_def_t)getdef, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mri_use_begin,    (pfn_mri_use_begin_t)usebeg,    __ATOMIC_RELEASE);
    __atomic_store_n(&g_mo_set_reg,       (pfn_mo_set_reg_t)setreg,       __ATOMIC_RELEASE);
    __atomic_store_n(&g_mi_erase,         (pfn_mi_erase_t)erase,          __ATOMIC_RELEASE);
    __atomic_store_n(&g_orig_prera_run,   (pfn_prera_run_t)orig,          __ATOMIC_RELEASE);
    __atomic_store_n(&slots[match_idx],   (uint64_t)(uintptr_t)g100_prera_run_hook, __ATOMIC_RELEASE);
    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] hooked G100PreRATrivials::runOnMachineFunction (vtable slot %zu)\n", match_idx);
    }
}

/*
 * libSC.so G100MapDxilIntrinsics::tryMapDp4aX2Rpt3Pattern() crash & miscompile fix:
 *   When a shader contains enough signed DP4A calls (dx.op.dot4AddI8Packed, opcode 0xa3) to
 *   trigger tryMapDp4aX2Rpt3Pattern (0x5abe50), its 4-step chain matcher has two bugs:
 *     1. At +0x1b6 (0x5ac006), after verifying the next user CallInst starts with "dx.op.",
 *        it checks `getOperand(0) == 0xa3` on the chain head `0x20(%rsp)` instead of the next
 *        user `%r12` (`mov 0x20(%rsp),%rdi` instead of `mov %r12,%rdi`). Any `dx.op.*` user
 *        (e.g. `dx.op.bufferStore` or `dx.op.dot4AddU8Packed`) is falsely accepted into the chain:
 *        - for void `dx.op.bufferStore`, the next iteration reads `r12->UseList == NULL` and
 *          dereferences `0x18(%rax)` at +0x149 (0x5abf99) -> SIGSEGV at addr 0x18;
 *        - for non-void `dx.op.*` intrinsics, it risks silently miscompiling into DP4A_X2_RPT3.
 *     2. At +0x144 (0x5abf94), `r12->UseList` (`0x8(%r12)`) is dereferenced unconditionally
 *        without checking `use_empty()`, so any dead DP4A CallInst also SIGSEGVs at 0x18(%rax).
 *   We verify exact ABI fingerprints at +0x144, +0x1b6, and `_fini`, then:
 *     - patch +0x1b6 to `mov %r12,%rdi; nop; nop` so the opcode 0xa3 check inspects `%r12`;
 *     - detour +0x144..+0x14c through a 27-byte RX guard stub in the verified all-zero tail cave
 *       after `_fini` (`_fini + 0x14`, page offset 0xe40) that checks `UseList != NULL` and
 *       bails identically to `dyn_cast == NULL` (`xor %r12d,%r12d; jmp +0x15a`) when empty.
 *   Instant rollback via `LS_VK_DISABLE_DP4A_X2_GUARD=1`.
 */
static void patch_libsc_dp4a_x2_nullcheck(void *fn_addr, size_t fn_size, void *fini_addr) {
    const char *dis = getenv("LS_VK_DISABLE_DP4A_X2_GUARD");
    if (dis && strcmp(dis, "1") == 0) return;
    if (!fn_addr || !fini_addr || fn_size < 0x200u) return;

    uint8_t *fn    = (uint8_t *)fn_addr;
    uint8_t *site  = fn + 0x144u; /* 0x5abf94: mov 0x8(%r12),%rax; mov 0x18(%rax),%rdi; call dyn_cast */
    uint8_t *site2 = fn + 0x1b6u; /* 0x5ac006: mov 0x20(%rsp),%rdi; xor %esi,%esi; call getOperand */
    uint8_t *fini  = (uint8_t *)fini_addr;

    static const uint8_t k_site_head[10] = {
        0x49, 0x8b, 0x44, 0x24, 0x08, /* mov 0x8(%r12), %rax  */
        0x48, 0x8b, 0x78, 0x18,       /* mov 0x18(%rax), %rdi */
        0xe8                          /* call dyn_cast        */
    };
    static const uint8_t k_site_tail[12] = {
        0x49, 0x89, 0xc4,             /* mov %rax, %r12       */
        0x48, 0x85, 0xc0,             /* test %rax, %rax      */
        0x75, 0x04,                   /* jne +4               */
        0x31, 0xdb,                   /* xor %ebx, %ebx       */
        0xeb, 0x7d                    /* jmp 0x5ac02b         */
    };
    static const uint8_t k_site2[8] = {
        0x48, 0x8b, 0x7c, 0x24, 0x20, /* mov 0x20(%rsp), %rdi */
        0x31, 0xf6,                   /* xor %esi, %esi       */
        0xe8                          /* call getOperand      */
    };
    static const uint8_t k_fini[13] = {
        0xf3, 0x0f, 0x1e, 0xfa,       /* endbr64              */
        0x48, 0x83, 0xec, 0x08,       /* sub $8, %rsp         */
        0x48, 0x83, 0xc4, 0x08,       /* add $8, %rsp         */
        0xc3                          /* ret                  */
    };
    if (memcmp(site,      k_site_head, sizeof k_site_head) != 0 ||
        memcmp(site + 14, k_site_tail, sizeof k_site_tail) != 0 ||
        memcmp(site2,     k_site2,     sizeof k_site2)     != 0 ||
        memcmp(fini,      k_fini,      sizeof k_fini)      != 0) {
        return;
    }

    uint8_t *cave = fini + 0x14u; /* VA 0xd40e40 (page offset 0xe40), 7 bytes past .fini end */
    if (((uintptr_t)cave & 0xfffu) != 0xe40u) return;
    for (size_t i = 0; i < 32; i++) {
        if (cave[i] != 0u) return;
    }

    int64_t rel_to_cave = (int64_t)(cave - (site + 5));
    int64_t rel_ok      = (int64_t)((site + 9)  - (cave + 19));
    int64_t rel_bail    = (int64_t)((site + 22) - (cave + 27));
    if (rel_to_cave < INT32_MIN || rel_to_cave > INT32_MAX ||
        rel_ok      < INT32_MIN || rel_ok      > INT32_MAX ||
        rel_bail    < INT32_MIN || rel_bail    > INT32_MAX) {
        return;
    }

    uintptr_t fn_pg0   = (uintptr_t)site & ~(uintptr_t)0xfffu;
    uintptr_t fn_pg1   = ((uintptr_t)(site2 + 4)) & ~(uintptr_t)0xfffu;
    size_t    fn_plen  = (fn_pg1 - fn_pg0) + 0x1000u;
    uintptr_t cave_pg  = (uintptr_t)cave & ~(uintptr_t)0xfffu;
    int       same_pg  = (cave_pg >= fn_pg0 && cave_pg < fn_pg0 + fn_plen);

    if (mprotect((void *)fn_pg0, fn_plen, PROT_READ | PROT_WRITE) != 0) return;
    if (!same_pg && mprotect((void *)cave_pg, 0x1000u, PROT_READ | PROT_WRITE) != 0) {
        mprotect((void *)fn_pg0, fn_plen, PROT_READ | PROT_EXEC);
        return;
    }

    /* 27-byte UseList NULL guard stub in .fini RX tail cave:
     *   +0:  mov 0x8(%r12), %rax
     *   +5:  test %rax, %rax
     *   +8:  je +9 (.bail at +19)
     *   +10: mov 0x18(%rax), %rdi
     *   +14: jmp site+9 (call dyn_cast)
     *   +19: xor %r12d, %r12d
     *   +22: jmp site+22 (xor %ebx,%ebx; jmp 0x5ac02b) */
    uint8_t stub[27] = {
        0x49, 0x8b, 0x44, 0x24, 0x08,
        0x48, 0x85, 0xc0,
        0x74, 0x09,
        0x48, 0x8b, 0x78, 0x18,
        0xe9, 0x00, 0x00, 0x00, 0x00,
        0x45, 0x31, 0xe4,
        0xe9, 0x00, 0x00, 0x00, 0x00
    };
    int32_t r_ok   = (int32_t)rel_ok;
    int32_t r_bail = (int32_t)rel_bail;
    int32_t r_cave = (int32_t)rel_to_cave;
    memcpy(stub + 15, &r_ok,   4);
    memcpy(stub + 23, &r_bail, 4);
    memcpy(cave, stub, sizeof stub);

    /* Detour site (+0x144, 9 bytes): jmp cave; nop*4 */
    uint8_t detour[9] = { 0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90 };
    memcpy(detour + 1, &r_cave, 4);
    memcpy(site, detour, sizeof detour);

    /* Fix wrong operand check at site2 (+0x1b6, 5 bytes): mov %r12,%rdi; nop; nop */
    static const uint8_t k_fix_site2[5] = { 0x4c, 0x89, 0xe7, 0x90, 0x90 };
    memcpy(site2, k_fix_site2, sizeof k_fix_site2);

    if (!same_pg) mprotect((void *)cave_pg, 0x1000u, PROT_READ | PROT_EXEC);
    mprotect((void *)fn_pg0, fn_plen, PROT_READ | PROT_EXEC);

    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] patched libSC tryMapDp4aX2Rpt3Pattern (+0x144 UseList NULL guard via _fini+0x14, +0x1b6 next-CallInst opcode check)\n");
    }
}

/*
 * Opt-in libSC.so gScConfig runtime overrides (100% disabled by default):
 *   libSC.so populates PossibleConfigsSet (_Z18PossibleConfigsSetB5cxx11, 0x38B std::unordered_map)
 *   during DT_INIT_ARRAY, then copies it into gScConfig (_ZL9gScConfig, +0x08 map, +0x00 init flag)
 *   on first SCConfigInit() (0x197321). Because lnxlibc.c stubs std::ifstream with failbit,
 *   /var/sc_config.txt is ignored.
 *
 *   Supported opt-in env vars (verified offline + live on 7G100 4c54:5006, zero resets):
 *     - LS_VK_SC_MAX_CRF=<64..222>: overrides "MaxCrf" (default 190). 129..256 CRFs share 1-warp
 *       occupancy and r0..r223 are physical CRFs; 222 eliminates heavy spill cliffs (2.15x-6.65x)
 *       with zero effect on shaders <= 190 CRFs.
 *     - LS_VK_SC_OPT_ALLOCA_SM=<0|1>: overrides "EnableOptAllocaBySM" (default 0). Promotes
 *       dynamically indexed private local arrays to bank-conflict-free SOA shared memory (~22.7x
 *       on hot dynamic arrays). Kept opt-in because G100PostIRProcess::optAllocaBySM (0x6131d0)
 *       budgets from a 128 KiB (0x20000) CU pool, which can exceed Vulkan's 32 KiB limit for
 *       large workgroups (e.g. local_size >= 128).
 *
 *   Safety: touches zero memory when env vars are unset; requires exact ABI fingerprint
 *   (node count == _M_element_count, "MaxCrf" == 190, "EnableOptAllocaBySM" == 0) before writing.
 */
static int sc_parse_u32_env(const char *name, uint32_t min_v, uint32_t max_v, uint32_t *out_v) {
    const char *s = getenv(name);
    if (!s || !s[0]) return 0;
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (!end || *end != '\0') return 0;
    if (v < (unsigned long)min_v || v > (unsigned long)max_v) return 0;
    *out_v = (uint32_t)v;
    return 1;
}

static void patch_libsc_sc_config(void *possible_cfg, size_t possible_sz,
                                  void *g_cfg, size_t g_cfg_sz) {
    uint32_t want_max_crf = 0u, want_opt_alloca = 0u;
    int set_max_crf    = sc_parse_u32_env("LS_VK_SC_MAX_CRF", 64u, 222u, &want_max_crf);
    int set_opt_alloca = sc_parse_u32_env("LS_VK_SC_OPT_ALLOCA_SM", 0u, 1u, &want_opt_alloca);
    if (!set_max_crf && !set_opt_alloca) return;

    if (!possible_cfg || possible_sz != 0x38u || !g_cfg || g_cfg_sz != 0x40u) return;

    /* Walk PossibleConfigsSet (and gScConfig+0x08 only if already initialized). */
    void *maps[2] = { possible_cfg, NULL };
    int nmaps = 1;
    if (*(const uint8_t *)g_cfg != 0u) {
        maps[nmaps++] = (uint8_t *)g_cfg + 0x08u;
    }

    for (int m = 0; m < nmaps; m++) {
        uint8_t *ht = (uint8_t *)maps[m];
        uint8_t *node = *(uint8_t **)(ht + 0x10u);        /* _M_before_begin._M_nxt */
        size_t   nelem = *(const size_t *)(ht + 0x18u);   /* _M_element_count       */
        if (!node || nelem < 64u || nelem > 1024u) return;

        uint32_t *slot_max_crf    = NULL;
        uint32_t *slot_opt_alloca = NULL;
        size_t walked = 0u;

        while (node && walked <= nelem) {
            const char *kptr = *(const char *const *)(node + 0x08u);
            size_t      klen = *(const size_t *)(node + 0x10u);
            uint32_t   *vptr = (uint32_t *)(node + 0x28u);
            if (!kptr || klen == 0u || klen > 128u) return;

            if (klen == 6u && memcmp(kptr, "MaxCrf", 6u) == 0) {
                slot_max_crf = vptr;
            } else if (klen == 19u && memcmp(kptr, "EnableOptAllocaBySM", 19u) == 0) {
                slot_opt_alloca = vptr;
            }
            node = *(uint8_t **)(node + 0x00u);
            walked++;
        }

        /* Strict ABI & sentinel check before mutating anything. */
        if (walked != nelem || !slot_max_crf || !slot_opt_alloca) return;
        if (*slot_max_crf != 190u || *slot_opt_alloca != 0u) return;

        if (set_max_crf) {
            __atomic_store_n(slot_max_crf, want_max_crf, __ATOMIC_RELEASE);
        }
        if (set_opt_alloca) {
            __atomic_store_n(slot_opt_alloca, want_opt_alloca, __ATOMIC_RELEASE);
        }
    }

    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] libSC gScConfig override applied:");
        if (set_max_crf)    fprintf(stderr, " MaxCrf=%u", want_max_crf);
        if (set_opt_alloca) fprintf(stderr, " EnableOptAllocaBySM=%u", want_opt_alloca);
        fprintf(stderr, "\n");
    }
}

static void patch_libsc_all(elfhost_module *sc) {
    static const char *const kNames[13] = {
        "_ZTVN4llvm18G100TargetLoweringE",
        "_ZNK4llvm14TargetLowering20isTypeDesirableForOpEjNS_3EVTE",
        "_ZTV17G100PreRATrivials",
        "_ZN17G100PreRATrivials20runOnMachineFunctionERN4llvm15MachineFunctionE",
        "_ZN17G100PreRATrivials11optH2FInstsEv",
        "_ZNK4llvm19MachineRegisterInfo10getVRegDefENS_8RegisterE",
        "_ZNK4llvm19MachineRegisterInfo9use_beginENS_8RegisterE",
        "_ZN4llvm14MachineOperand6setRegENS_8RegisterE",
        "_ZN4llvm12MachineInstr15eraseFromParentEv",
        "_ZN21G100MapDxilIntrinsics23tryMapDp4aX2Rpt3PatternERN4llvm8DenseMapIPNS0_8CallInstEbNS0_12DenseMapInfoIS3_vEENS0_6detail12DenseMapPairIS3_bEEEE",
        "_fini",
        "_Z18PossibleConfigsSetB5cxx11",
        "_ZL9gScConfig",
    };
    void *addrs[13];
    size_t sizes[13];
    elfhost_symtab_syms(sc, kNames, addrs, sizes, 13);
    patch_libsc_i8_desirable(addrs[0], sizes[0], addrs[1]);
    patch_libsc_h2f_subreg(addrs[2], sizes[2], addrs[3], sizes[3],
                           addrs[4], sizes[4], addrs[5], addrs[6], addrs[7], addrs[8]);
    patch_libsc_dp4a_x2_nullcheck(addrs[9], sizes[9], addrs[10]);
    patch_libsc_sc_config(addrs[11], sizes[11], addrs[12], sizes[12]);
}

/*
 * libvulkan_gf.so GPU hang blind-spot fix (pil::device_icdlinux_c::os_wait_from_cpu @ 0x1796c0):
 *   The stock implementation polls `*(*(sync_obj + 0x30)) >= target` in a `usleep(2)` loop timed
 *   by `clock()` (process CPU time, not monotonic wall-clock) and NEVER calls `LS_GF_SYNC_WAIT`
 *   (ioctl 0x09). All 8 PIL internal callers (wait_last_submission_fence, gpu_memory_c::wait_on_gpu,
 *   cmd_chunk_c::is_idle_on_gpu, cmd_queue_c::destroy, etc.) pass `timeout = UINT64_MAX`. On a GPU
 *   hang, the thread spins at ~11,000 wakes/s forever without ever reaching LsDRM's 5s soft-reset
 *   + guilty-VM isolation path.
 *   Verified layout from libvulkan_gf.so disassembly:
 *     - _ZTVN3pil17device_icdlinux_cE slot 0x6e1578 (+0x78 from vptr): sole dispatch path (0 direct calls)
 *     - device_icdlinux_c+0x78: int drm_fd (0x17992b / 0x17a418)
 *     - signal_wait_arg_s: +0x00 count (u32), +0x08 sync_objs (void**), +0x10 values (u64*),
 *                          +0x18 wait_all (u8), +0x20 timeout (u64, us or UINT64_MAX)
 *     - sync_object_icdlinux_c: +0x30 volatile uint64_t *cpu_va (0x17acd7), +0x50 u32 sync_handle (0x17ace6)
 *     - return value (map_ntstatus_to_result / CSWTCH.11 @ 0x44e280): 0 = OK, 4 = TIMEOUT/ERROR
 */
typedef struct {
    uint32_t        count;
    uint32_t        _pad0;
    void *const    *sync_objs;
    const uint64_t *values;
    uint8_t         wait_all;
    uint8_t         _pad1[7];
    uint64_t        timeout;
} ls_pil_signal_wait_arg;

typedef int (*pfn_os_wait_from_cpu_t)(void *dev, const ls_pil_signal_wait_arg *arg);
typedef int (*pfn_sync_wait_io_t)(int fd, uint32_t sync_handle, uint64_t fence_value);
static pfn_os_wait_from_cpu_t g_orig_os_wait_from_cpu = NULL;

static uint64_t icd_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ULL;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int pil_sync_wait_satisfied(const ls_pil_signal_wait_arg *arg) {
    if (!arg || arg->count == 0u) return 1;
    if (!arg->sync_objs || !arg->values) return 0;
    if (arg->wait_all) {
        for (uint32_t i = 0u; i < arg->count; i++) {
            const uint8_t *so = (const uint8_t *)arg->sync_objs[i];
            if (!so) return 0;
            const volatile uint64_t *cpu_va = *(const volatile uint64_t *const *)(so + 0x30);
            if (!cpu_va || *cpu_va < arg->values[i]) return 0;
        }
        return 1;
    } else {
        for (uint32_t i = 0u; i < arg->count; i++) {
            const uint8_t *so = (const uint8_t *)arg->sync_objs[i];
            if (!so) continue;
            const volatile uint64_t *cpu_va = *(const volatile uint64_t *const *)(so + 0x30);
            if (cpu_va && *cpu_va >= arg->values[i]) return 1;
        }
        return 0;
    }
}

static int g100_os_wait_from_cpu_impl(void *dev, const ls_pil_signal_wait_arg *arg,
                                      pfn_sync_wait_io_t sync_wait_fn) {
    /* Stage 0: lockless instant check (0 syscalls on already-retired fences) */
    if (!arg || arg->count == 0u) return 0;
    if (pil_sync_wait_satisfied(arg)) return 0;
    if (arg->timeout == 0ULL) return 4;

    const uint64_t start_ns = icd_monotonic_ns();
    const int finite_tmo = (arg->timeout != UINT64_MAX && arg->timeout < (UINT64_MAX / 1000ULL));
    const uint64_t tmo_ns = finite_tmo ? (arg->timeout * 1000ULL) : 0ULL;
    const uint64_t deadline_ns = finite_tmo ? (start_ns + tmo_ns) : (start_ns + 5000000000ULL);
    const uint64_t stage1_ns = (finite_tmo && tmo_ns < 200000ULL) ? tmo_ns : 200000ULL;

    /* Stage 1: short monotonic wall-clock spin/yield (<= 200 us) keeps fast submits zero-ioctl */
    for (unsigned iter = 0u; ; iter++) {
        if (iter < 8u) sched_yield();
        else           usleep(25u);
        if (pil_sync_wait_satisfied(arg)) return 0;
        uint64_t elapsed = icd_monotonic_ns() - start_ns;
        if (elapsed >= stage1_ns) {
            if (finite_tmo && elapsed >= tmo_ns) return 4;
            break;
        }
    }

    /* Stage 2: for >= 5s or infinite waits (all PIL internal waits pass UINT64_MAX),
     * escalate wait_all / single-object waits to kernel LS_GF_SYNC_WAIT (MSI IRQ + 5s auto soft-reset). */
    const int drm_fd = dev ? *(const int *)((const uint8_t *)dev + 0x78) : -1;
    const int allow_kernel_wait = (!finite_tmo || tmo_ns >= 5000000000ULL);
    if (allow_kernel_wait && sync_wait_fn && drm_fd >= 0 && (arg->wait_all || arg->count == 1u) &&
        arg->sync_objs && arg->values) {
        int fallback_needed = 0;
        for (uint32_t i = 0u; i < arg->count; i++) {
            const uint8_t *so = (const uint8_t *)arg->sync_objs[i];
            if (!so) { fallback_needed = 1; break; }
            const volatile uint64_t *cpu_va = *(const volatile uint64_t *const *)(so + 0x30);
            const uint64_t target = arg->values[i];
            if (cpu_va && *cpu_va >= target) continue;
            const uint32_t sync_handle = *(const uint32_t *)(so + 0x50);
            if (sync_handle == 0u) { fallback_needed = 1; break; }

            errno = 0;
            int rc = sync_wait_fn(drm_fd, sync_handle, target);
            if (rc != 0) {
                int err = errno;
                if (err == EIO || err == ETIMEDOUT || err == ENXIO || err == ENODEV) {
                    return 4; /* Guilty-VM banned, timed out, faulted, or device detached: exit cleanly */
                }
                fallback_needed = 1;
                break;
            }
        }
        if (!fallback_needed) {
            if (pil_sync_wait_satisfied(arg)) return 0;
            /* Kernel returned 0 (e.g. post-reset), fall through to bounded check */
        }
    }

    /* Bounded monotonic backoff fallback (short finite timeouts, multi-object wait_any, or untracked handle) */
    uint32_t sleep_us = 50u;
    for (;;) {
        if (pil_sync_wait_satisfied(arg)) return 0;
        uint64_t now = icd_monotonic_ns();
        if (now >= deadline_ns) return 4;
        uint64_t rem_us = (deadline_ns - now) / 1000ULL;
        uint32_t dur = (rem_us < (uint64_t)sleep_us) ? (uint32_t)(rem_us ? rem_us : 1u) : sleep_us;
        usleep(dur);
        if (sleep_us < 1000u) sleep_us = (sleep_us < 200u) ? 200u : 1000u;
    }
}

static int g100_os_wait_from_cpu_hook(void *dev, const ls_pil_signal_wait_arg *arg) {
    return g100_os_wait_from_cpu_impl(dev, arg, drm_backend_gf_sync_wait);
}

static void patch_libvulkan_os_wait_from_cpu(void *vt, size_t vt_sz, void *orig) {
    if (getenv("LS_NO_SYNC_WAIT_HOOK")) return;
    if (!vt || !orig || vt_sz < 24 || (vt_sz & 7u) != 0) return;

    uint64_t *slots = (uint64_t *)vt;
    size_t nslots = vt_sz / 8;
    size_t match_idx = 0, matches = 0;
    uint64_t want = (uint64_t)(uintptr_t)orig;
    for (size_t i = 2; i < nslots; i++) {
        if (slots[i] == want) {
            match_idx = i;
            matches++;
        }
    }
    if (matches != 1) return;

    __atomic_store_n(&g_orig_os_wait_from_cpu, (pfn_os_wait_from_cpu_t)orig, __ATOMIC_RELEASE);
    __atomic_store_n(&slots[match_idx], (uint64_t)(uintptr_t)g100_os_wait_from_cpu_hook, __ATOMIC_RELEASE);
    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] hooked device_icdlinux_c::os_wait_from_cpu (vtable slot %zu)\n", match_idx);
    }
}

/* Grounding: libvulkan_gf.so _ZN3pil8device_c21driver_assert_controlEv (0x17d0c0)
 * clears g_pil_runtime_assert_enabled (0x6e56eb) and g_driver_runtime_assert_enabled (0x6e56ea)
 * to 0 when Lisuan's disable_driver_assert option is active. Clearing them on load prevents
 * transient allocation/sync/OOM failures from calling __assert_fail -> abort() (SIGABRT) inside
 * WindowServer or user apps; instead PIL returns VkResult errors cleanly.
 * Set LS_ENABLE_PIL_ASSERT=1 to restore upstream debug abort() behavior for diagnostics. */
static void disable_libvulkan_runtime_asserts(void *f0, size_t sz0, void *f1, size_t sz1) {
    const char *env = getenv("LS_ENABLE_PIL_ASSERT");
    if (env && strcmp(env, "1") == 0) return;

    void *flags[2] = { f0, f1 };
    size_t sizes[2] = { sz0, sz1 };
    int cleared = 0;
    for (size_t i = 0; i < 2; i++) {
        uint8_t *flag = (uint8_t *)flags[i];
        if (flag && sizes[i] == 1u) {
            __atomic_store_n(flag, (uint8_t)0u, __ATOMIC_RELEASE);
            cleared++;
        }
    }
    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] disabled libvulkan_gf runtime assert traps (%d/2 flags cleared)\n", cleared);
    }
}

/*
 * Native Lisuan 7G100 hardware DP4A lowering in libvulkan_gf.so (Mesa 22.0.4 NIR -> DXIL):
 *   libvulkan_gf.so's vtn_handle_integer_dot (0x25bdb0) already lowers SPIR-V OpSDot / OpUDot
 *   (both PackedVectorFormat4x8Bit and 4x i8/u8 vectors via pack_32_4x8) to nir_op_sdot_4x8_iadd
 *   (0x14d) / nir_op_udot_4x8_uadd (0x168) and OpSDotAccSat / OpUDotAccSat to 0x14e / 0x169.
 *   Because nir_options.22 (0x6e3de0, size 0xa0) has has_sdot_4x8 (+0x6f) = 0 and has_udot_4x8
 *   (+0x70) = 0, nir_opt_algebraic (0x2835a0, cond_idx 10/11) expands them into ~14 scalar
 *   extract+imul+iadd instructions (~3.2 TOPS), while emit_alu (0x38d500) falls through to default.
 *   Meanwhile, libSC.so's G100MapDxilIntrinsics::runOnFunction (0x5b3828..0x5b3936) already maps
 *   any dx.op.* call with opcode 163 (Dot4AddI8Packed) or 164 (Dot4AddU8Packed) and signature
 *   (opcode, acc, a, b) directly to llvm.g100.dp4a.i8/u8 -> hardware DP4A.s1.s0.x1 / DP4A.u1.u0.x1
 *   (~38.1 TOPS @ 1836 MHz, 11.8x faster).
 *
 *   Patch strategy (100% ABI-fingerprinted, strict W^X, zero collision with bitfieldExtract,
 *   instant rollback via LS_VK_DISABLE_HW_DP4A=1):
 *     1. Resolve internal NIR/DXIL helpers from libvulkan_gf.so .symtab.
 *     2. Verify exact ABI fingerprint bytes at emit_cf_list.isra.0 + 0x7f0 (sole call site of
 *        emit_alu), emit_alu prologue, nir_options.22 flags, and zero tail padding at the end
 *        of the .text PT_LOAD page (+0x1cae0 from emit_alu, page offset 0xfe0).
 *     3. Install a 12-byte trampoline in that RX tail padding and redirect emit_cf_list's single
 *        `call emit_alu` to g100_emit_alu_hook, then immediately restore PROT_READ|PROT_EXEC.
 *     4. Enable nir_options.22 has_sdot_4x8 (+0x6f = 1) and has_udot_4x8 (+0x70 = 1) so Mesa's
 *        nir_opt_algebraic preserves sdot_4x8_iadd / udot_4x8_uadd and fuses `acc += dot4(...)`.
 *     5. Report integerDotProduct4x8BitPacked{Signed,Unsigned}Accelerated = VK_TRUE (and
 *        integerDotProduct8Bit{Signed,Unsigned}Accelerated = VK_TRUE; MixedSignedness = VK_FALSE)
 *        in vkGetPhysicalDeviceProperties2 / KHR so apps like llama.cpp unlock MMQ DP4A paths.
 */
typedef uint8_t (*pfn_emit_alu_t)(void *ctx, void *alu);
typedef uint8_t (*pfn_emit_tertiary_t)(void *ctx, void *alu, uint32_t intr,
                                       const void *op0, const void *op1, const void *op2);
typedef const void *(*pfn_get_src_t)(void *ctx, const void *src, uint32_t chan, uint32_t alu_type);
typedef void (*pfn_store_dest_t)(void *ctx, const void *dest, uint32_t chan,
                                 const void *val, uint32_t alu_type);
typedef const void *(*pfn_dxil_get_fn_t)(void *mod, const char *name, uint32_t overload);
typedef const void *(*pfn_dxil_i32_const_t)(void *mod, int32_t val);
typedef const void *(*pfn_dxil_emit_call_t)(void *mod, const void *fn, const void **args, size_t nargs);
typedef const void *(*pfn_dxil_emit_binop_t)(void *mod, uint32_t opcode,
                                             const void *op0, const void *op1, uint32_t flags);
typedef const void *(*pfn_dxil_emit_cmp_t)(void *mod, uint32_t pred,
                                           const void *op0, const void *op1);
typedef const void *(*pfn_dxil_emit_select_t)(void *mod, const void *sel,
                                              const void *val0, const void *val1);
typedef const void *(*pfn_dxil_emit_cast_t)(void *mod, uint32_t opcode,
                                            const void *dst_type, const void *val);
typedef const void *(*pfn_dxil_int_type_t)(void *mod, uint32_t bit_size);

static pfn_emit_alu_t         g_orig_emit_alu         = NULL;
static pfn_emit_tertiary_t    g_emit_tertiary_intin   = NULL;
static pfn_get_src_t          g_ntd_get_src           = NULL;
static pfn_store_dest_t       g_ntd_store_dest        = NULL;
static pfn_dxil_get_fn_t      g_dxil_get_function     = NULL;
static pfn_dxil_i32_const_t   g_dxil_i32_const        = NULL;
static pfn_dxil_emit_call_t   g_dxil_emit_call        = NULL;
static pfn_dxil_emit_binop_t  g_dxil_emit_binop       = NULL;
static pfn_dxil_emit_cmp_t    g_dxil_emit_cmp         = NULL;
static pfn_dxil_emit_select_t g_dxil_emit_select      = NULL;
static pfn_dxil_emit_cast_t   g_dxil_emit_cast        = NULL;
static pfn_dxil_int_type_t    g_dxil_int_type         = NULL;
static const uint8_t         *g_nir_op_infos          = NULL;

static uint8_t g100_emit_dp4a_sat(void *ctx, void *alu, uint32_t intr,
                                  const void *a, const void *b, const void *acc, int is_signed) {
    void *mod = (uint8_t *)ctx + 0x18;
    const void *fn = g_dxil_get_function(mod, "dx.op.tertiary", 3u /* DXIL_I32 */);
    const void *c_op = g_dxil_i32_const(mod, (int32_t)intr);
    const void *c_zero = g_dxil_i32_const(mod, 0);
    if (!fn || !c_op || !c_zero) return 0;

    /* 4x8-bit dot fits in 32 bits without overflow: [-65024, +65536] signed, [0, 260100] unsigned */
    const void *args[4] = { c_op, c_zero, a, b };
    const void *dot = g_dxil_emit_call(mod, fn, args, 4u);
    if (!dot) return 0;

    const void *sum = g_dxil_emit_binop(mod, 0u /* DXIL_BINOP_ADD */, dot, acc, 0u);
    if (!sum) return 0;

    const void *res = NULL;
    if (is_signed) {
        const void *c_31   = g_dxil_i32_const(mod, 31);
        const void *c_imax = g_dxil_i32_const(mod, 0x7fffffff);
        if (!c_31 || !c_imax) return 0;
        const void *x1  = g_dxil_emit_binop(mod, 0xcu /* XOR  */, sum, dot, 0u);
        const void *x2  = g_dxil_emit_binop(mod, 0xcu /* XOR  */, sum, acc, 0u);
        const void *ovm = (x1 && x2) ? g_dxil_emit_binop(mod, 0xau /* AND  */, x1, x2, 0u) : NULL;
        const void *ovf = ovm ? g_dxil_emit_cmp(mod, 0x28u /* ICMP_SLT */, ovm, c_zero) : NULL;
        const void *sgn = g_dxil_emit_binop(mod, 0x9u /* ASHR */, dot, c_31, 0u);
        const void *sat = sgn ? g_dxil_emit_binop(mod, 0xcu /* XOR  */, sgn, c_imax, 0u) : NULL;
        res = (ovf && sat) ? g_dxil_emit_select(mod, ovf, sat, sum) : NULL;
    } else {
        const void *c_umax = g_dxil_i32_const(mod, -1 /* 0xffffffff */);
        if (!c_umax) return 0;
        const void *ovf = g_dxil_emit_cmp(mod, 0x24u /* ICMP_ULT */, sum, dot);
        res = ovf ? g_dxil_emit_select(mod, ovf, c_umax, sum) : NULL;
    }
    if (!res) return 0;

    g_ntd_store_dest(ctx, (const uint8_t *)alu + 0x38, 0u, res, is_signed ? 0x22u : 0x24u);
    return 1;
}

/*
 * libSC.so G100HpCvt i16 shl miscompilation fix (G100HpCvt::doHpCvtOnFunc @ 0x57001c):
 *   G100HpCvt promotes `shl i16 %x, %amt` to `shl i32 (sext i16 %x), %amt` and records the
 *   resulting i32 in its (Value*, SEXT) cache WITHOUT truncating/re-sign-extending from bit 15.
 *   When a consumer executes `ashr i16 %shl, 8` (e.g. Mesa dxil_nir_lower_8bit_conv lowering
 *   `i2f32(unpack8(u16).x)` in llama.cpp Q6_K MMQ), G100HpCvt reuses that dirty i32 directly,
 *   turning `ashr(shl(i16, 8), 8)` into `ashr(shl(sext_i16, 8), 8) == sext_i16` (BFEI 0,16
 *   instead of BFEI 0,8 -> scales.x off by 256x!).
 *   Emitting `ishl i16` via `trunc i32 (shl i32 (zext i16), (zext amt)) to i16` keeps the
 *   result as a DXIL `trunc` (not in G100HpCvt's SEXT cache), so downstream `ashr`/`sext`/`sitofp`
 *   emits an authentic 16-bit sign-extension (`BFEI.s.ogl 0, 8`).
 */
static uint32_t nir_src_bit_size(const uint8_t *src) {
    const uint8_t *p = *(const uint8_t *const *)(src + 0x18);
    if (!p) return 0u;
    return src[0x30] ? (uint32_t)p[0x2d] : (uint32_t)p[0x18];
}

static uint32_t nir_dest_bit_size(const uint8_t *alu) {
    if (alu[0x68]) return (uint32_t)alu[0x65];
    const uint8_t *reg = *(const uint8_t *const *)(alu + 0x50);
    return reg ? (uint32_t)reg[0x18] : 0u;
}

static uint8_t g100_emit_ishl_i16(void *ctx, void *alu) {
    const uint8_t *a8 = (const uint8_t *)alu;
    const uint8_t *s0 = a8 + 0x78u;
    const uint8_t *s1 = a8 + 0xc8u;
    const void *v0 = g_ntd_get_src(ctx, s0, s0[0x3a], 0x02u /* nir_type_int */);
    const void *v1 = g_ntd_get_src(ctx, s1, s1[0x3a], 0x24u /* nir_type_uint32 */);
    if (!v0 || !v1) return 0;

    void *mod = (uint8_t *)ctx + 0x18;
    const void *i32_ty = g_dxil_int_type(mod, 32u);
    const void *i16_ty = g_dxil_int_type(mod, 16u);
    if (!i32_ty || !i16_ty) return 0;

    const void *x32 = g_dxil_emit_cast(mod, 1u /* ZEXT */, i32_ty, v0);
    uint32_t amt_bits = nir_src_bit_size(s1);
    const void *amt32 = (amt_bits == 32u) ? v1
                      : g_dxil_emit_cast(mod, amt_bits < 32u ? 1u /* ZEXT */ : 0u /* TRUNC */, i32_ty, v1);
    if (!x32 || !amt32) return 0;

    const void *shl32 = g_dxil_emit_binop(mod, 7u /* DXIL_BINOP_SHL */, x32, amt32, 0u);
    if (!shl32) return 0;
    const void *res16 = g_dxil_emit_cast(mod, 0u /* TRUNC */, i16_ty, shl32);
    if (!res16) return 0;

    g_ntd_store_dest(ctx, a8 + 0x38, 0u, res16, 0x02u /* nir_type_int */);
    return 1;
}

static uint8_t g100_emit_alu_hook(void *ctx, void *alu) {
    if (alu) {
        const uint8_t *a8 = (const uint8_t *)alu;
        uint32_t op = *(const uint32_t *)(a8 + 0x30);
        if (op == 0x132u && nir_dest_bit_size(a8) == 16u && nir_src_bit_size(a8 + 0x78u) == 16u) {
            return g100_emit_ishl_i16(ctx, alu);
        }
        if (op == 0x14du || op == 0x168u || op == 0x14eu || op == 0x169u) {
            const uint8_t *info = g_nir_op_infos + (size_t)op * 0x38u;
            const void *srcs[3];
            for (uint32_t i = 0; i < 3; i++) {
                const uint8_t *s = a8 + 0x78u + (size_t)i * 0x50u;
                uint32_t swiz = s[0x3a];
                uint32_t ty = info[0x1bu + i];
                srcs[i] = g_ntd_get_src(ctx, s, swiz, ty);
                if (!srcs[i]) return 0;
            }
            /* NIR operand order: (a=src0, b=src1, acc=src2)
             * DXIL Dot4Add{I,U}8Packed (163/164) order in libSC mapDotAddPackInst: (acc, a, b) */
            if (op == 0x14du) { /* nir_op_sdot_4x8_iadd */
                return g_emit_tertiary_intin(ctx, alu, 163u, srcs[2], srcs[0], srcs[1]);
            }
            if (op == 0x168u) { /* nir_op_udot_4x8_uadd */
                return g_emit_tertiary_intin(ctx, alu, 164u, srcs[2], srcs[0], srcs[1]);
            }
            if (op == 0x14eu) { /* nir_op_sdot_4x8_iadd_sat */
                return g100_emit_dp4a_sat(ctx, alu, 163u, srcs[0], srcs[1], srcs[2], 1);
            }
            if (op == 0x169u) { /* nir_op_udot_4x8_uadd_sat */
                return g100_emit_dp4a_sat(ctx, alu, 164u, srcs[0], srcs[1], srcs[2], 0);
            }
        }
    }
    return g_orig_emit_alu(ctx, alu);
}

static void patch_libvulkan_hw_dp4a(void *const *addrs, const size_t *sizes) {
    const char *dis = getenv("LS_VK_DISABLE_HW_DP4A");
    if (dis && strcmp(dis, "1") == 0) return;

    /* addrs[0..16]: emit_cf_list.isra.0, emit_alu, emit_tertiary_intin, get_src, store_dest,
     *               dxil_get_function, dxil_module_get_int32_const, dxil_emit_call,
     *               dxil_emit_binop, dxil_emit_cmp, dxil_emit_select, nir_op_infos, nir_options.22,
     *               vk_device_extensions, gf_device_extensions_supported,
     *               dxil_emit_cast, dxil_module_get_int_type */
    for (size_t i = 0; i < 17; i++) {
        if (!addrs[i]) return;
    }
    if (sizes[0] < 0x800u || sizes[1] < 0x20u || sizes[11] < (size_t)0x170u * 0x38u || sizes[12] != 0xa0u ||
        sizes[14] == 0u || sizes[13] < sizes[14] * sizeof(VkExtensionProperties)) {
        return;
    }

    uint8_t *cf_fn    = (uint8_t *)addrs[0];
    uint8_t *alu_fn   = (uint8_t *)addrs[1];
    uint8_t *nir_opts = (uint8_t *)addrs[12];

    /* Verify exact ABI fingerprint bytes before touching any code or options:
     *   - emit_cf_list + 0x7f0: mov %rbp,%rsi; mov %r12,%rdi; call emit_alu; jmp ...
     *   - emit_alu prologue: push %r15..%rbx
     *   - nir_options.22: has_sdot_4x8 (+0x6f) == 0, has_udot_4x8 (+0x70) == 0,
     *                     has_sudot_4x8 (+0x71) == 0, has_dot_2x16 (+0x72) == 0, +0x73 == 1 */
    static const uint8_t k_cf_call[7] = { 0x48, 0x89, 0xee, 0x4c, 0x89, 0xe7, 0xe8 };
    static const uint8_t k_alu_pro[16] = {
        0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
        0x49, 0x89, 0xfc, 0x55, 0x48, 0x89, 0xf5, 0x53
    };
    uint8_t *call_site = cf_fn + 0x7f0u;
    if (memcmp(call_site, k_cf_call, sizeof k_cf_call) != 0) return;
    int32_t orig_rel = 0;
    memcpy(&orig_rel, call_site + 7, 4);
    if ((call_site + 11) + (ptrdiff_t)orig_rel != alu_fn) return;
    if (memcmp(alu_fn, k_alu_pro, sizeof k_alu_pro) != 0) return;
    if (nir_opts[0x6f] != 0u || nir_opts[0x70] != 0u ||
        nir_opts[0x71] != 0u || nir_opts[0x72] != 0u || nir_opts[0x73] != 1u) {
        return;
    }

    /* Place 12-byte absolute jump trampoline in the zero-filled tail padding of the same
     * RX PT_LOAD page (VA 0x3a9fe0 = emit_alu + 0x1cae0, page offset 0xfe0). */
    uint8_t *stub = alu_fn + (0x3a9fe0u - 0x38d500u);
    if (((uintptr_t)stub & 0xfffu) != 0xfe0u) return;
    for (size_t i = 0; i < 32; i++) {
        if (stub[i] != 0u) return;
    }
    int64_t new_rel64 = (int64_t)(stub - (call_site + 11));
    if (new_rel64 < INT32_MIN || new_rel64 > INT32_MAX) return;
    int32_t new_rel = (int32_t)new_rel64;

    __atomic_store_n(&g_orig_emit_alu,       (pfn_emit_alu_t)addrs[1],          __ATOMIC_RELEASE);
    __atomic_store_n(&g_emit_tertiary_intin, (pfn_emit_tertiary_t)addrs[2],     __ATOMIC_RELEASE);
    __atomic_store_n(&g_ntd_get_src,         (pfn_get_src_t)addrs[3],           __ATOMIC_RELEASE);
    __atomic_store_n(&g_ntd_store_dest,      (pfn_store_dest_t)addrs[4],        __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_get_function,   (pfn_dxil_get_fn_t)addrs[5],       __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_i32_const,      (pfn_dxil_i32_const_t)addrs[6],    __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_emit_call,      (pfn_dxil_emit_call_t)addrs[7],    __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_emit_binop,     (pfn_dxil_emit_binop_t)addrs[8],   __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_emit_cmp,       (pfn_dxil_emit_cmp_t)addrs[9],     __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_emit_select,    (pfn_dxil_emit_select_t)addrs[10], __ATOMIC_RELEASE);
    __atomic_store_n(&g_nir_op_infos,        (const uint8_t *)addrs[11],        __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_emit_cast,      (pfn_dxil_emit_cast_t)addrs[15],   __ATOMIC_RELEASE);
    __atomic_store_n(&g_dxil_int_type,       (pfn_dxil_int_type_t)addrs[16],    __ATOMIC_RELEASE);

    void *stub_pg = (void *)((uintptr_t)stub & ~(uintptr_t)0xfffu);
    void *call_pg = (void *)((uintptr_t)(call_site + 6) & ~(uintptr_t)0xfffu);
    if (mprotect(stub_pg, 0x1000u, PROT_READ | PROT_WRITE) != 0) return;
    if (call_pg != stub_pg && mprotect(call_pg, 0x1000u, PROT_READ | PROT_WRITE) != 0) {
        mprotect(stub_pg, 0x1000u, PROT_READ | PROT_EXEC);
        return;
    }

    /* movabs $g100_emit_alu_hook, %rax; jmp *%rax */
    uint64_t dst = (uint64_t)(uintptr_t)g100_emit_alu_hook;
    stub[0] = 0x48u;
    stub[1] = 0xb8u;
    memcpy(stub + 2, &dst, 8);
    stub[10] = 0xffu;
    stub[11] = 0xe0u;

    /* Redirect `call emit_alu` (at call_site + 6) -> `call stub` */
    memcpy(call_site + 7, &new_rel, 4);

    if (call_pg != stub_pg) mprotect(call_pg, 0x1000u, PROT_READ | PROT_EXEC);
    mprotect(stub_pg, 0x1000u, PROT_READ | PROT_EXEC);

    /* Enable Mesa NIR integer dot preservation & dot+add fusion */
    __atomic_store_n(&nir_opts[0x6f], (uint8_t)1u, __ATOMIC_RELEASE); /* has_sdot_4x8 */
    __atomic_store_n(&nir_opts[0x70], (uint8_t)1u, __ATOMIC_RELEASE); /* has_udot_4x8 */

    /* Expose VK_KHR_shader_integer_dot_product in gf_device_extensions_supported so apps
     * checking the KHR extension name (e.g. llama.cpp) enable MMQ hardware DP4A paths. */
    const VkExtensionProperties *exts = (const VkExtensionProperties *)addrs[13];
    uint8_t *ext_sup = (uint8_t *)addrs[14];
    for (size_t i = 0; i < sizes[14]; i++) {
        if (strcmp(exts[i].extensionName, VK_KHR_SHADER_INTEGER_DOT_PRODUCT_EXTENSION_NAME) == 0) {
            __atomic_store_n(&ext_sup[i], (uint8_t)1u, __ATOMIC_RELEASE);
            break;
        }
    }

    __atomic_store_n(&g_hw_dp4a_active, 1, __ATOMIC_RELEASE);
    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] enabled native 7G100 hardware DP4A (has_sdot_4x8=1, has_udot_4x8=1, VK_KHR_shader_integer_dot_product=1)\n");
    }
}

/*
 * Force nir_to_dxil's call to dxil_nir_lower_upcast_phis(nir, min_bit_size) to use
 * min_bit_size = 32 instead of 16 while keeping Disable16BitHP=0 (native 16-bit ALU/storage).
 *
 * Why: SPIR-V shaders with Function-scope 8/16-bit variables (e.g. Blender EEVEE
 * `_eevee_shadow_tilemap_bounds_comp`) contain no explicit 8/16-bit OpPhi in SPIR-V,
 * so the SPIR-V sanitizer cannot see them; Mesa's nir_lower_vars_to_ssa later synthesizes
 * 8/16-bit NIR phis which dxil_nir_lower_upcast_phis(nir, 16) promotes to DXIL `phi i16`,
 * triggering an LLVM verifier abort in libSC.so (`PHINode should have one entry ... %N = phi i16`).
 * Passing min_bit_size=32 upcasts every 8- and 16-bit NIR phi (scalar or vector, explicit or
 * synthesized) to `phi i32` right before DXIL emission, with instant rollback via
 * LS_VK_DISABLE_PHI32_UPCAST=1.
 */
static void patch_libvulkan_upcast_phis32(void *nir_to_dxil_addr, size_t nir_to_dxil_size,
                                          void *upcast_fn_addr) {
    const char *dis = getenv("LS_VK_DISABLE_PHI32_UPCAST");
    if (dis && strcmp(dis, "1") == 0) return;
    if (!nir_to_dxil_addr || !upcast_fn_addr || nir_to_dxil_size < 0x3c8u) return;

    uint8_t *site = (uint8_t *)nir_to_dxil_addr + 0x3b1u;
    static const uint8_t k_upcast_seq[14] = {
        0x41, 0x80, 0x7d, 0x01, 0x01, /* cmpb $0x1, 0x1(%r13)  */
        0x19, 0xf6,                   /* sbb  %esi, %esi       */
        0x83, 0xe6, 0xf0,             /* and  $0xfffffff0,%esi */
        0x83, 0xc6, 0x20,             /* add  $0x20, %esi      */
        0xe8                          /* call rel32            */
    };
    if (memcmp(site, k_upcast_seq, sizeof k_upcast_seq) != 0) return;
    int32_t rel = 0;
    memcpy(&rel, site + 14, 4);
    if ((site + 18) + (ptrdiff_t)rel != (uint8_t *)upcast_fn_addr) return;

    uintptr_t pg0 = (uintptr_t)site & ~(uintptr_t)0xfffu;
    uintptr_t pg1 = ((uintptr_t)(site + 12)) & ~(uintptr_t)0xfffu;
    size_t plen = (pg1 - pg0) + 0x1000u;
    if (mprotect((void *)pg0, plen, PROT_READ | PROT_WRITE) != 0) return;

    static const uint8_t k_force_32[13] = {
        0xbe, 0x20, 0x00, 0x00, 0x00, /* mov  $0x20, %esi */
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90
    };
    memcpy(site, k_force_32, sizeof k_force_32);
    mprotect((void *)pg0, plen, PROT_READ | PROT_EXEC);

    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] patched nir_to_dxil+0x3b1 -> dxil_nir_lower_upcast_phis(nir, 32)\n");
    }
}

static void icd_patch_dp4a_props(VkPhysicalDeviceProperties2 *pProperties) {
    if (!pProperties || !__atomic_load_n(&g_hw_dp4a_active, __ATOMIC_ACQUIRE)) return;
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)pProperties->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_PROPERTIES) {
            VkPhysicalDeviceShaderIntegerDotProductProperties *dp =
                (VkPhysicalDeviceShaderIntegerDotProductProperties *)s;
            dp->integerDotProduct8BitUnsignedAccelerated               = VK_TRUE;
            dp->integerDotProduct8BitSignedAccelerated                 = VK_TRUE;
            dp->integerDotProduct8BitMixedSignednessAccelerated        = VK_FALSE;
            dp->integerDotProduct4x8BitPackedUnsignedAccelerated       = VK_TRUE;
            dp->integerDotProduct4x8BitPackedSignedAccelerated         = VK_TRUE;
            dp->integerDotProduct4x8BitPackedMixedSignednessAccelerated = VK_FALSE;
        } else if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES) {
            VkPhysicalDeviceVulkan13Properties *p13 = (VkPhysicalDeviceVulkan13Properties *)s;
            p13->integerDotProduct8BitUnsignedAccelerated               = VK_TRUE;
            p13->integerDotProduct8BitSignedAccelerated                 = VK_TRUE;
            p13->integerDotProduct8BitMixedSignednessAccelerated        = VK_FALSE;
            p13->integerDotProduct4x8BitPackedUnsignedAccelerated       = VK_TRUE;
            p13->integerDotProduct4x8BitPackedSignedAccelerated         = VK_TRUE;
            p13->integerDotProduct4x8BitPackedMixedSignednessAccelerated = VK_FALSE;
        }
    }
}

static void VKAPI_CALL icd_GetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice,
                                                        VkPhysicalDeviceProperties2 *pProperties) {
    PFN_vkGetPhysicalDeviceProperties2 fn = __atomic_load_n(&p_gpdp2, __ATOMIC_ACQUIRE);
    if (!fn) return;
    fn(physicalDevice, pProperties);
    icd_patch_dp4a_props(pProperties);
}

static void VKAPI_CALL icd_GetPhysicalDeviceProperties2KHR(VkPhysicalDevice physicalDevice,
                                                           VkPhysicalDeviceProperties2 *pProperties) {
    PFN_vkGetPhysicalDeviceProperties2KHR fn = __atomic_load_n(&p_gpdp2_khr, __ATOMIC_ACQUIRE);
    if (!fn) return;
    fn(physicalDevice, pProperties);
    icd_patch_dp4a_props(pProperties);
}

static void patch_libvulkan_all(elfhost_module *vk) {
    static const char *const kNames[23] = {
        "_ZTVN3pil17device_icdlinux_cE",
        "_ZN3pil17device_icdlinux_c16os_wait_from_cpuEPNS_17signal_wait_arg_sE",
        "g_pil_runtime_assert_enabled",
        "g_driver_runtime_assert_enabled",
        "emit_cf_list.isra.0",
        "emit_alu",
        "emit_tertiary_intin",
        "get_src",
        "store_dest",
        "dxil_get_function",
        "dxil_module_get_int32_const",
        "dxil_emit_call",
        "dxil_emit_binop",
        "dxil_emit_cmp",
        "dxil_emit_select",
        "nir_op_infos",
        "nir_options.22",
        "vk_device_extensions",
        "gf_device_extensions_supported",
        "dxil_emit_cast",
        "dxil_module_get_int_type",
        "nir_to_dxil",
        "dxil_nir_lower_upcast_phis",
    };
    void *addrs[23];
    size_t sizes[23];
    elfhost_symtab_syms(vk, kNames, addrs, sizes, 23);
    patch_libvulkan_os_wait_from_cpu(addrs[0], sizes[0], addrs[1]);
    disable_libvulkan_runtime_asserts(addrs[2], sizes[2], addrs[3], sizes[3]);
    patch_libvulkan_hw_dp4a(&addrs[4], &sizes[4]);
    patch_libvulkan_upcast_phis32(addrs[21], sizes[21], addrs[22]);
}

static pthread_mutex_t g_sc_load_mtx = PTHREAD_MUTEX_INITIALIZER;
static elfhost_module *g_sc_mod      = NULL;
static int             g_sc_tag      = 0;

static void *icd_dlsym_hook(void *ctx, void *handle, const char *name) {
    (void)ctx;
    if (handle == (void *)&g_sc_tag && g_sc_mod && name) {
        void *orig = elfhost_sym(g_sc_mod, name);
        if (orig && strcmp(name, "SCCompileShader") == 0) {
            return (void *)ls_sccache_compile_hook;
        }
        if (orig && strcmp(name, "SCFreeShaderInfo") == 0) {
            return (void *)ls_sccache_free_info_hook;
        }
        return orig;
    }
    return NULL;
}

static void *icd_dlopen_hook(void *ctx, const char *file, int flags) {
    (void)ctx; (void)flags;
    if (!file || !g_libdir[0]) return NULL;
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    if (!strcmp(base, "libSC.so")) {
        pthread_mutex_lock(&g_sc_load_mtx);
        if (!g_sc_mod) {
            char path[PATH_MAX], err[256];
            snprintf(path, sizeof path, "%s/libSC.so", g_libdir);
            elfhost_module *sc = elfhost_load(path, NULL, NULL, err, sizeof err);
            if (!sc) {
                fprintf(stderr, "[ls-vk-icd] FAILED loading %s: %s\n", path, err);
                pthread_mutex_unlock(&g_sc_load_mtx);
                return NULL;
            }
            patch_libsc_all(sc);
            ls_sccache_init(
                path,
                (pfn_sc_compile_t)elfhost_sym(sc, "SCCompileShader"),
                (pfn_sc_free_info_t)elfhost_sym(sc, "SCFreeShaderInfo"),
                (pfn_sc_gen_cache_t)elfhost_sym(sc, "SCGenShaderCache"),
                (pfn_sc_load_cache_t)elfhost_sym(sc, "SCLoadShaderCache"),
                (pfn_sc_free_cache_t)elfhost_sym(sc, "SCFreeShaderCache"),
                (pfn_sc_free_cache_info_t)elfhost_sym(sc, "SCFreeCacheShaderInfo")
            );
            g_sc_mod = sc;
        }
        pthread_mutex_unlock(&g_sc_load_mtx);
        return (void *)&g_sc_tag;
    }
    return NULL;
}

static void preload_runtime(void) {
    /* Prefer real Linux x86-64 libgcc_s.so.1 + libstdc++.so.6 if placed alongside libvulkan_gf.so */
    char p_gcc[PATH_MAX], p_cxx[PATH_MAX], err[256];
    snprintf(p_gcc, sizeof p_gcc, "%s/libgcc_s.so.1", g_libdir);
    snprintf(p_cxx, sizeof p_cxx, "%s/libstdc++.so.6", g_libdir);
    if (file_readable(p_gcc) && file_readable(p_cxx)) {
        elfhost_module *mg = elfhost_load(p_gcc, NULL, NULL, err, sizeof err);
        elfhost_module *mc = mg ? elfhost_load(p_cxx, NULL, NULL, err, sizeof err) : NULL;
        if (mg && mc) {
            g_use_linux_cxx = 1;
            return;
        }
    }
    /* Otherwise preload macOS GNU libstdc++.6.dylib + libgcc_s + libexpat (at most ONE copy of each!) */
    void *h_gcc = NULL, *h_cxx = NULL, *h_expat = NULL;
    char sib_dir[PATH_MAX] = {0};
    Dl_info di;
    if (dladdr((const void *)preload_runtime, &di) && di.dli_fname) {
        snprintf(sib_dir, sizeof sib_dir, "%s", di.dli_fname);
        char *slash = strrchr(sib_dir, '/');
        if (slash) *slash = '\0'; else sib_dir[0] = '\0';
    }
    const char *dirs[] = {
        sib_dir[0] ? sib_dir : NULL,
        "/Library/GPUBundles/nvmtl",
        "/Library/GPUBundles/lisuan",
        "/usr/local/opt/gcc/lib/gcc/current",
        "/usr/local/opt/expat/lib",
    };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        if (!dirs[i]) continue;
        char p[PATH_MAX];
        if (!h_gcc) {
            snprintf(p, sizeof p, "%s/libgcc_s.1.1.dylib", dirs[i]);
            if (file_readable(p)) h_gcc = dlopen(p, RTLD_NOW | RTLD_GLOBAL);
        }
        if (!h_cxx) {
            snprintf(p, sizeof p, "%s/libstdc++.6.dylib", dirs[i]);
            if (file_readable(p)) h_cxx = dlopen(p, RTLD_NOW | RTLD_GLOBAL);
        }
        if (!h_expat) {
            snprintf(p, sizeof p, "%s/libexpat.1.dylib", dirs[i]);
            if (file_readable(p)) h_expat = dlopen(p, RTLD_NOW | RTLD_GLOBAL);
        }
    }
    elfhost_set_rt_handles(h_cxx, h_gcc, NULL, h_expat);
}

static void icd_init_once(void) {
    pick_libdir();
    if (!g_libdir[0]) {
        fprintf(stderr, "[ls-vk-icd] libvulkan_gf.so not found (set LS_VK_LIBDIR)\n");
        return;
    }
    preload_runtime();

    char vkpath[PATH_MAX], err[256];
    snprintf(vkpath, sizeof vkpath, "%s/libvulkan_gf.so", g_libdir);
    elfhost_resolver res = { drm_backend_resolve, icd_dlopen_hook, icd_dlsym_hook };
    g_vk_mod = elfhost_load(vkpath, &res, NULL, err, sizeof err);
    if (!g_vk_mod) {
        fprintf(stderr, "[ls-vk-icd] elfhost_load(%s) failed: %s\n", vkpath, err);
        return;
    }
    patch_libvulkan_all(g_vk_mod);
    p_gipa = (PFN_vkGetInstanceProcAddr)elfhost_sym(g_vk_mod, "vk_icdGetInstanceProcAddr");
    p_gpda = (PFN_vk_icdGetPhysicalDeviceProcAddr)elfhost_sym(g_vk_mod, "vk_icdGetPhysicalDeviceProcAddr");
    p_neg  = (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)elfhost_sym(g_vk_mod, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (getenv("LS_VK_TRACE")) {
        fprintf(stderr, "[ls-vk-icd] loaded %s (mode=%s, cxx=%s, unresolved=%d)\n",
                vkpath, drm_backend_is_mock() ? "mock" : "real-drm",
                g_use_linux_cxx ? "linux-elf" : "macos-gnu", elfhost_unresolved(g_vk_mod));
    }
}

static void ensure_init(void) {
    pthread_once(&g_init_once, icd_init_once);
}

VK_EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    ensure_init();
    if (p_neg) return p_neg(pSupportedVersion);
    if (!pSupportedVersion) return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (*pSupportedVersion > 5) *pSupportedVersion = 5;
    return VK_SUCCESS;
}

VK_EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) {
    ensure_init();
    if (!p_gipa) return NULL;
    PFN_vkVoidFunction fn = p_gipa(instance, pName);
    if (fn && pName && !strcmp(pName, "vkGetDeviceProcAddr")) {
        p_gdpa = (PFN_vkGetDeviceProcAddr)fn;
        return (PFN_vkVoidFunction)icd_GetDeviceProcAddr;
    }
    if (fn && pName && !strcmp(pName, "vkCreateShaderModule")) {
        p_csm = (PFN_vkCreateShaderModule)fn;
        return (PFN_vkVoidFunction)icd_CreateShaderModule;
    }
    if (fn && pName && !strcmp(pName, "vkGetPhysicalDeviceProperties2")) {
        __atomic_store_n(&p_gpdp2, (PFN_vkGetPhysicalDeviceProperties2)fn, __ATOMIC_RELEASE);
        return (PFN_vkVoidFunction)icd_GetPhysicalDeviceProperties2;
    }
    if (fn && pName && !strcmp(pName, "vkGetPhysicalDeviceProperties2KHR")) {
        __atomic_store_n(&p_gpdp2_khr, (PFN_vkGetPhysicalDeviceProperties2KHR)fn, __ATOMIC_RELEASE);
        return (PFN_vkVoidFunction)icd_GetPhysicalDeviceProperties2KHR;
    }
    return fn;
}

VK_EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    ensure_init();
    if (!p_gpda) return NULL;
    PFN_vkVoidFunction fn = p_gpda(instance, pName);
    if (fn && pName && !strcmp(pName, "vkGetPhysicalDeviceProperties2")) {
        __atomic_store_n(&p_gpdp2, (PFN_vkGetPhysicalDeviceProperties2)fn, __ATOMIC_RELEASE);
        return (PFN_vkVoidFunction)icd_GetPhysicalDeviceProperties2;
    }
    if (fn && pName && !strcmp(pName, "vkGetPhysicalDeviceProperties2KHR")) {
        __atomic_store_n(&p_gpdp2_khr, (PFN_vkGetPhysicalDeviceProperties2KHR)fn, __ATOMIC_RELEASE);
        return (PFN_vkVoidFunction)icd_GetPhysicalDeviceProperties2KHR;
    }
    return fn;
}

VK_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}
