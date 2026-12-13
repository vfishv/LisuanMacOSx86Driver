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

static void patch_libsc_all(elfhost_module *sc) {
    static const char *const kNames[9] = {
        "_ZTVN4llvm18G100TargetLoweringE",
        "_ZNK4llvm14TargetLowering20isTypeDesirableForOpEjNS_3EVTE",
        "_ZTV17G100PreRATrivials",
        "_ZN17G100PreRATrivials20runOnMachineFunctionERN4llvm15MachineFunctionE",
        "_ZN17G100PreRATrivials11optH2FInstsEv",
        "_ZNK4llvm19MachineRegisterInfo10getVRegDefENS_8RegisterE",
        "_ZNK4llvm19MachineRegisterInfo9use_beginENS_8RegisterE",
        "_ZN4llvm14MachineOperand6setRegENS_8RegisterE",
        "_ZN4llvm12MachineInstr15eraseFromParentEv",
    };
    void *addrs[9];
    size_t sizes[9];
    elfhost_symtab_syms(sc, kNames, addrs, sizes, 9);
    patch_libsc_i8_desirable(addrs[0], sizes[0], addrs[1]);
    patch_libsc_h2f_subreg(addrs[2], sizes[2], addrs[3], sizes[3],
                           addrs[4], sizes[4], addrs[5], addrs[6], addrs[7], addrs[8]);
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

static void patch_libvulkan_all(elfhost_module *vk) {
    static const char *const kNames[4] = {
        "_ZTVN3pil17device_icdlinux_cE",
        "_ZN3pil17device_icdlinux_c16os_wait_from_cpuEPNS_17signal_wait_arg_sE",
        "g_pil_runtime_assert_enabled",
        "g_driver_runtime_assert_enabled",
    };
    void *addrs[4];
    size_t sizes[4];
    elfhost_symtab_syms(vk, kNames, addrs, sizes, 4);
    patch_libvulkan_os_wait_from_cpu(addrs[0], sizes[0], addrs[1]);
    disable_libvulkan_runtime_asserts(addrs[2], sizes[2], addrs[3], sizes[3]);
}

static void *icd_dlopen_hook(void *ctx, const char *file, int flags) {
    (void)ctx; (void)flags;
    if (!file || !g_libdir[0]) return NULL;
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    if (!strcmp(base, "libSC.so")) {
        char path[PATH_MAX], err[256];
        snprintf(path, sizeof path, "%s/libSC.so", g_libdir);
        elfhost_module *sc = elfhost_load(path, NULL, NULL, err, sizeof err);
        if (!sc) fprintf(stderr, "[ls-vk-icd] FAILED loading %s: %s\n", path, err);
        else patch_libsc_all(sc);
        return sc;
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
    elfhost_resolver res = { drm_backend_resolve, icd_dlopen_hook, NULL };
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
    return fn;
}

VK_EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    ensure_init();
    if (!p_gpda) return NULL;
    return p_gpda(instance, pName);
}

VK_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}
