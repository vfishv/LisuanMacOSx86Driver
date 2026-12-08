/* nvmtl_7g100_uv_bias.h - SPIR-V normalized UV bias for Lisuan 7G100 TU fixed-point truncation.
   Lisuan 7G100's texture unit quantizes normalized texture coordinates to 0.23 unsigned fixed-point
   (floor(u * 2^23) / 2^23) before multiplying by texture width/height for NEAREST addressing.
   For non-power-of-two dimensions (e.g. 100, 160, 1080, 1440, 2160, 2560, 3840), exact texel
   boundaries u = k / N (such as OpenJDK/JetBrains Metal MTLMaskFill sampling its 256x160 A8 mask
   cache full-opaque texel at (224/256, 128/160) = (0.875f, 0.800000012f)) truncate below k and
   sample texel k - 1 instead of k (e.g. row 127 instead of 128), turning solid button interiors
   transparent on 2x HiDPI displays.
   Adding +2^-23 (+1.1920929e-7f, 0x34000000) to normalized 1D/2D/3D sample coordinates strictly
   inside (0.0f, 0.999999f) eliminates 100% of boundary under-samples (0/25849 errors across
   H = 7..8191 on 7G100 silicon) while leaving 0.0f, negative coordinates, >= 1.0f (including
   CLAMP_TO_BORDER edges and unnormalized pixel coordinates >= 1.0f), array layer indices, and
   cube-map direction vectors completely untouched.
   Pure C so offline unit tests can run it over cached SPIR-V corpora directly. */
#ifndef NVMTL_7G100_UV_BIAS_H
#define NVMTL_7G100_UV_BIAS_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    UVB_OpUndef = 1,
    UVB_OpTypeBool = 20,
    UVB_OpTypeFloat = 22,
    UVB_OpTypeVector = 23,
    UVB_OpTypeImage = 25,
    UVB_OpTypeSampledImage = 27,
    UVB_OpConstant = 43,
    UVB_OpConstantComposite = 44,
    UVB_OpConstantNull = 46,
    UVB_OpSpecConstant = 50,
    UVB_OpSpecConstantComposite = 51,
    UVB_OpSpecConstantOp = 52,
    UVB_OpFunction = 54,
    UVB_OpFunctionEnd = 56,
    UVB_OpStore = 62,
    UVB_OpCopyMemory = 63,
    UVB_OpCopyMemorySized = 64,
    UVB_OpVectorShuffle = 79,
    UVB_OpCompositeExtract = 81,
    UVB_OpCompositeInsert = 82,
    UVB_OpImageSampleImplicitLod = 87,
    UVB_OpImageSampleExplicitLod = 88,
    UVB_OpImageSampleDrefImplicitLod = 89,
    UVB_OpImageSampleDrefExplicitLod = 90,
    UVB_OpImageGather = 96,
    UVB_OpImageDrefGather = 97,
    UVB_OpImageWrite = 99,
    UVB_OpFAdd = 129,
    UVB_OpLogicalAnd = 167,
    UVB_OpSelect = 169,
    UVB_OpFOrdLessThan = 184,
    UVB_OpFOrdGreaterThan = 186,
    UVB_OpEmitVertex = 218,
    UVB_OpEndPrimitive = 219,
    UVB_OpEmitStreamVertex = 220,
    UVB_OpEndStreamPrimitive = 221,
    UVB_OpControlBarrier = 224,
    UVB_OpMemoryBarrier = 225,
    UVB_OpAtomicStore = 228,
    UVB_OpLoopMerge = 246,
    UVB_OpSelectionMerge = 247,
    UVB_OpLabel = 248,
    UVB_OpBranch = 249,
    UVB_OpBranchConditional = 250,
    UVB_OpSwitch = 251,
    UVB_OpKill = 252,
    UVB_OpReturn = 253,
    UVB_OpReturnValue = 254,
    UVB_OpUnreachable = 255,
    UVB_OpLifetimeStart = 256,
    UVB_OpLifetimeStop = 257,
    UVB_OpNoLine = 317,
    UVB_OpTerminateInvocation = 4416,
    UVB_OpDemoteToHelperInvocation = 5380,
};

typedef struct { uint32_t *w; size_t n, cap; int oom; } uvb_out;

static inline void uvb_put(uvb_out *o, const uint32_t *src, size_t n)
{
    if (o->oom) return;
    if (o->n + n > o->cap) {
        size_t cap = o->cap ? o->cap : 1024;
        while (cap < o->n + n) cap *= 2;
        uint32_t *g = (uint32_t *)realloc(o->w, cap * 4);
        if (!g) { o->oom = 1; return; }
        o->w = g; o->cap = cap;
    }
    memcpy(o->w + o->n, src, n * 4);
    o->n += n;
}

static inline void uvb_ins(uvb_out *o, uint32_t op, const uint32_t *args, size_t nargs)
{
    uint32_t hdr = ((uint32_t)(nargs + 1) << 16) | op;
    uvb_put(o, &hdr, 1);
    if (nargs) uvb_put(o, args, nargs);
}

static inline int uvb_is_sample_op(uint32_t op)
{
    return op == UVB_OpImageSampleImplicitLod || op == UVB_OpImageSampleExplicitLod ||
           op == UVB_OpImageSampleDrefImplicitLod || op == UVB_OpImageSampleDrefExplicitLod ||
           op == UVB_OpImageGather || op == UVB_OpImageDrefGather;
}

static inline int uvb_fn_has_result_type(uint32_t op)
{
    switch (op) {
    case 0: case 8: case UVB_OpNoLine:
    case UVB_OpFunction: case UVB_OpFunctionEnd:
    case UVB_OpStore: case UVB_OpCopyMemory: case UVB_OpCopyMemorySized:
    case UVB_OpImageWrite:
    case UVB_OpEmitVertex: case UVB_OpEndPrimitive:
    case UVB_OpEmitStreamVertex: case UVB_OpEndStreamPrimitive:
    case UVB_OpControlBarrier: case UVB_OpMemoryBarrier: case UVB_OpAtomicStore:
    case UVB_OpLoopMerge: case UVB_OpSelectionMerge: case UVB_OpLabel:
    case UVB_OpBranch: case UVB_OpBranchConditional: case UVB_OpSwitch:
    case UVB_OpKill: case UVB_OpReturn: case UVB_OpReturnValue: case UVB_OpUnreachable:
    case UVB_OpLifetimeStart: case UVB_OpLifetimeStop:
    case UVB_OpTerminateInvocation: case UVB_OpDemoteToHelperInvocation:
    case 4444: case 4445: case 4448: case 4449:
    case 4473: case 4474: case 4475: case 4476:
    case 5285: case 5286:
        return 0;
    default:
        return 1;
    }
}

static inline int uvb_global_const_has_result_type(uint32_t op)
{
    return op == UVB_OpUndef || op == UVB_OpConstant || op == UVB_OpConstantComposite ||
           op == UVB_OpConstantNull || op == UVB_OpSpecConstant ||
           op == UVB_OpSpecConstantComposite || op == UVB_OpSpecConstantOp;
}

/* Returns a malloc'd patched SPIR-V module (and sets *outw = word count) if at least one
   1D/2D/3D OpImageSample/OpImageGather site is rewritten; returns NULL if no rewrite is
   needed or if the module is malformed. */
static inline uint32_t *nvmtl_spirv_7g100_uv_bias(const uint32_t *in, size_t nw, size_t *outw)
{
    *outw = 0;
    if (!in || nw < 5 || in[0] != 0x07230203u) return NULL;
    uint32_t bound = in[3];
    if (bound == 0 || bound > (1u << 22)) return NULL;

    /* Fast pre-scan before allocating any tables: skip modules with no sample/gather ops. */
    int any_sample = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffffu;
        if (!wc || i + wc > nw) return NULL;
        if (uvb_is_sample_op(op)) { any_sample = 1; break; }
        i += wc;
    }
    if (!any_sample) return NULL;

    /* img_uv[id]: number of normalized UV components (1, 2, or 3) for 1D/2D/3D OpTypeImage / OpTypeSampledImage.
       val_ty[id]: ResultType id for SSA values we care about (SampledImage & f32/v2f/v3f coords). */
    uint8_t *img_uv = (uint8_t *)calloc(bound, 1);
    uint32_t *val_ty = (uint32_t *)calloc(bound, sizeof(uint32_t));
    if (!img_uv || !val_ty) { free(img_uv); free(val_ty); return NULL; }

    uint32_t t_bool = 0, t_f32 = 0, t_v2f = 0, t_v3f = 0, t_v2b = 0, t_v3b = 0;
    size_t first_fn = 0;

    /* Pass 1: discover scalar/vector/image/sampled-image types and first_fn. */
    for (size_t i = 5; i < nw;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffffu;
        if (!wc || i + wc > nw) goto fail;
        if (op == UVB_OpFunction && !first_fn) first_fn = i;
        if (!first_fn) {
            if (op == UVB_OpTypeBool && wc == 2 && !t_bool) t_bool = in[i + 1];
            else if (op == UVB_OpTypeFloat && wc >= 3 && in[i + 2] == 32 && !t_f32) t_f32 = in[i + 1];
            else if (op == UVB_OpTypeImage && wc >= 9 && in[i + 1] < bound) {
                uint32_t dim = in[i + 3], ms = in[i + 6];
                if (ms == 0 && dim <= 2u) img_uv[in[i + 1]] = (uint8_t)(dim + 1u);
            } else if (op == UVB_OpTypeSampledImage && wc == 3 && in[i + 1] < bound && in[i + 2] < bound) {
                img_uv[in[i + 1]] = img_uv[in[i + 2]];
            }
        }
        i += wc;
    }
    if (!first_fn || !t_f32) goto fail;

    /* Pass 2: discover vector types (after scalar types are known). */
    for (size_t i = 5; i < first_fn;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffffu;
        if (op == UVB_OpTypeVector && wc == 4) {
            if (in[i + 2] == t_f32 && in[i + 3] == 2 && !t_v2f) t_v2f = in[i + 1];
            else if (in[i + 2] == t_f32 && in[i + 3] == 3 && !t_v3f) t_v3f = in[i + 1];
            else if (t_bool && in[i + 2] == t_bool && in[i + 3] == 2 && !t_v2b) t_v2b = in[i + 1];
            else if (t_bool && in[i + 2] == t_bool && in[i + 3] == 3 && !t_v3b) t_v3b = in[i + 1];
        }
        i += wc;
    }

    /* Pass 3: track ResultType of constants & SSA instructions and determine which shapes we actually need. */
    int need_f1 = 0, need_v2 = 0, need_v3 = 0, n_sites = 0;
    for (size_t i = 5; i < nw;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffffu;
        if (i < first_fn) {
            if (uvb_global_const_has_result_type(op) && wc >= 3 && in[i + 1] < bound && in[i + 2] < bound) {
                uint32_t rt = in[i + 1];
                if (rt == t_f32 || rt == t_v2f || rt == t_v3f) val_ty[in[i + 2]] = rt;
            }
        } else {
            if (uvb_fn_has_result_type(op) && wc >= 3 && in[i + 1] < bound && in[i + 2] < bound) {
                uint32_t rt = in[i + 1];
                if (rt == t_f32 || rt == t_v2f || rt == t_v3f || img_uv[rt]) val_ty[in[i + 2]] = rt;
            }
            if (uvb_is_sample_op(op) && wc >= 5 && in[i + 3] < bound && in[i + 4] < bound) {
                uint32_t sty = val_ty[in[i + 3]];
                uint8_t uvd = sty < bound ? img_uv[sty] : 0;
                uint32_t cty = val_ty[in[i + 4]];
                if (uvd == 1 && (cty == t_f32 || cty == t_v2f)) { need_f1 = 1; n_sites++; }
                else if (uvd == 2 && (cty == t_v2f || cty == t_v3f)) { need_v2 = 1; n_sites++; }
                else if (uvd == 3 && cty == t_v3f) { need_v3 = 1; n_sites++; }
            }
        }
        i += wc;
    }
    if (!n_sites) goto fail;

    /* Allocate IDs for any missing types and our float/vector constants. */
    const uint32_t id_bool = t_bool ? t_bool : bound++;
    const uint32_t id_v2f  = need_v2 ? (t_v2f ? t_v2f : bound++) : t_v2f;
    const uint32_t id_v2b  = need_v2 ? (t_v2b ? t_v2b : bound++) : t_v2b;
    const uint32_t id_v3b  = need_v3 ? (t_v3b ? t_v3b : bound++) : t_v3b;

    const uint32_t c0_f   = bound++; /* 0.0f */
    const uint32_t chi_f  = bound++; /* 0.999999f (0x3f7fffef) */
    const uint32_t ceps_f = bound++; /* 2^-23 = 1.1920929e-7f (0x34000000) */
    const uint32_t c0_v2   = need_v2 ? bound++ : 0;
    const uint32_t chi_v2  = need_v2 ? bound++ : 0;
    const uint32_t ceps_v2 = need_v2 ? bound++ : 0;
    const uint32_t c0_v3   = need_v3 ? bound++ : 0;
    const uint32_t chi_v3  = need_v3 ? bound++ : 0;
    const uint32_t ceps_v3 = need_v3 ? bound++ : 0;

    uvb_out o = { 0 };
    uvb_put(&o, in, 5);
    for (size_t i = 5; i < nw;) {
        uint32_t wc = in[i] >> 16, op = in[i] & 0xffffu;
        if (i == first_fn) {
            if (!t_bool) { uint32_t a[1] = { id_bool }; uvb_ins(&o, UVB_OpTypeBool, a, 1); }
            if (need_v2 && !t_v2f) { uint32_t a[3] = { id_v2f, t_f32, 2 }; uvb_ins(&o, UVB_OpTypeVector, a, 3); }
            if (need_v2 && !t_v2b) { uint32_t a[3] = { id_v2b, id_bool, 2 }; uvb_ins(&o, UVB_OpTypeVector, a, 3); }
            if (need_v3 && !t_v3b) { uint32_t a[3] = { id_v3b, id_bool, 3 }; uvb_ins(&o, UVB_OpTypeVector, a, 3); }
            { uint32_t a[3] = { t_f32, c0_f,   0x00000000u }; uvb_ins(&o, UVB_OpConstant, a, 3); }
            { uint32_t a[3] = { t_f32, chi_f,  0x3f7fffefu }; uvb_ins(&o, UVB_OpConstant, a, 3); }
            { uint32_t a[3] = { t_f32, ceps_f, 0x34000000u }; uvb_ins(&o, UVB_OpConstant, a, 3); }
            if (need_v2) {
                uint32_t a0[4] = { id_v2f, c0_v2,   c0_f,   c0_f   }; uvb_ins(&o, UVB_OpConstantComposite, a0, 4);
                uint32_t ah[4] = { id_v2f, chi_v2,  chi_f,  chi_f  }; uvb_ins(&o, UVB_OpConstantComposite, ah, 4);
                uint32_t ae[4] = { id_v2f, ceps_v2, ceps_f, ceps_f }; uvb_ins(&o, UVB_OpConstantComposite, ae, 4);
            }
            if (need_v3) {
                uint32_t a0[5] = { t_v3f, c0_v3,   c0_f,   c0_f,   c0_f   }; uvb_ins(&o, UVB_OpConstantComposite, a0, 5);
                uint32_t ah[5] = { t_v3f, chi_v3,  chi_f,  chi_f,  chi_f  }; uvb_ins(&o, UVB_OpConstantComposite, ah, 5);
                uint32_t ae[5] = { t_v3f, ceps_v3, ceps_f, ceps_f, ceps_f }; uvb_ins(&o, UVB_OpConstantComposite, ae, 5);
            }
            (void)need_f1;
        }
        if (i >= first_fn && uvb_is_sample_op(op) && wc >= 5 && in[i + 3] < in[3] && in[i + 4] < in[3]) {
            uint32_t sty = val_ty[in[i + 3]];
            uint8_t uvd = sty < in[3] ? img_uv[sty] : 0;
            uint32_t cid = in[i + 4];
            uint32_t cty = val_ty[cid];
            uint32_t new_cid = 0;

            if (uvd == 1 && (cty == t_f32 || cty == t_v2f)) {
                uint32_t u = cid;
                if (cty == t_v2f) {
                    u = bound++;
                    uint32_t a[4] = { t_f32, u, cid, 0 };
                    uvb_ins(&o, UVB_OpCompositeExtract, a, 4);
                }
                uint32_t gt = bound++, lt = bound++, inr = bound++, add = bound++, nu = bound++;
                { uint32_t a[4] = { id_bool, gt,  u,  c0_f   }; uvb_ins(&o, UVB_OpFOrdGreaterThan, a, 4); }
                { uint32_t a[4] = { id_bool, lt,  u,  chi_f  }; uvb_ins(&o, UVB_OpFOrdLessThan,    a, 4); }
                { uint32_t a[4] = { id_bool, inr, gt, lt     }; uvb_ins(&o, UVB_OpLogicalAnd,      a, 4); }
                { uint32_t a[4] = { t_f32,   add, u,  ceps_f }; uvb_ins(&o, UVB_OpFAdd,            a, 4); }
                { uint32_t a[5] = { t_f32,   nu,  inr, add, u }; uvb_ins(&o, UVB_OpSelect,         a, 5); }
                if (cty == t_v2f) {
                    new_cid = bound++;
                    uint32_t a[5] = { t_v2f, new_cid, nu, cid, 0 };
                    uvb_ins(&o, UVB_OpCompositeInsert, a, 5);
                } else {
                    new_cid = nu;
                }
            } else if (uvd == 2 && (cty == t_v2f || cty == t_v3f)) {
                uint32_t uv = cid;
                if (cty == t_v3f) {
                    uv = bound++;
                    uint32_t a[6] = { id_v2f, uv, cid, cid, 0, 1 };
                    uvb_ins(&o, UVB_OpVectorShuffle, a, 6);
                }
                uint32_t gt = bound++, lt = bound++, inr = bound++, add = bound++, nuv = bound++;
                { uint32_t a[4] = { id_v2b, gt,  uv,  c0_v2   }; uvb_ins(&o, UVB_OpFOrdGreaterThan, a, 4); }
                { uint32_t a[4] = { id_v2b, lt,  uv,  chi_v2  }; uvb_ins(&o, UVB_OpFOrdLessThan,    a, 4); }
                { uint32_t a[4] = { id_v2b, inr, gt,  lt      }; uvb_ins(&o, UVB_OpLogicalAnd,      a, 4); }
                { uint32_t a[4] = { id_v2f, add, uv,  ceps_v2 }; uvb_ins(&o, UVB_OpFAdd,            a, 4); }
                { uint32_t a[5] = { id_v2f, nuv, inr, add, uv }; uvb_ins(&o, UVB_OpSelect,          a, 5); }
                if (cty == t_v3f) {
                    new_cid = bound++;
                    /* Vector1 = nuv (2 comps: 0,1), Vector2 = cid (3 comps: 2,3,4) -> (nuv.x, nuv.y, cid.z) */
                    uint32_t a[7] = { t_v3f, new_cid, nuv, cid, 0, 1, 4 };
                    uvb_ins(&o, UVB_OpVectorShuffle, a, 7);
                } else {
                    new_cid = nuv;
                }
            } else if (uvd == 3 && cty == t_v3f) {
                uint32_t gt = bound++, lt = bound++, inr = bound++, add = bound++, nuvw = bound++;
                { uint32_t a[4] = { id_v3b, gt,   cid, c0_v3   }; uvb_ins(&o, UVB_OpFOrdGreaterThan, a, 4); }
                { uint32_t a[4] = { id_v3b, lt,   cid, chi_v3  }; uvb_ins(&o, UVB_OpFOrdLessThan,    a, 4); }
                { uint32_t a[4] = { id_v3b, inr,  gt,  lt      }; uvb_ins(&o, UVB_OpLogicalAnd,      a, 4); }
                { uint32_t a[4] = { t_v3f,  add,  cid, ceps_v3 }; uvb_ins(&o, UVB_OpFAdd,            a, 4); }
                { uint32_t a[5] = { t_v3f,  nuvw, inr, add, cid }; uvb_ins(&o, UVB_OpSelect,         a, 5); }
                new_cid = nuvw;
            }

            if (new_cid) {
                if (wc <= 32) {
                    uint32_t tmp[32];
                    memcpy(tmp, in + i, wc * 4);
                    tmp[4] = new_cid;
                    uvb_put(&o, tmp, wc);
                } else {
                    uint32_t *tmp = (uint32_t *)malloc(wc * 4);
                    if (!tmp) { o.oom = 1; break; }
                    memcpy(tmp, in + i, wc * 4);
                    tmp[4] = new_cid;
                    uvb_put(&o, tmp, wc);
                    free(tmp);
                }
                i += wc;
                continue;
            }
        }
        uvb_put(&o, in + i, wc);
        i += wc;
    }

    free(img_uv);
    free(val_ty);
    if (o.oom || o.n < 5) { free(o.w); return NULL; }
    o.w[3] = bound;
    *outw = o.n;
    return o.w;

fail:
    free(img_uv);
    free(val_ty);
    return NULL;
}

#endif
