/*
 * test_nvmtl_live.c - Full offline end-to-end verification of:
 *   Layer 4: Real compiled NVMTLDriver.bundle (12,000-line nvmtl_vk.c + Metal 3 backend)
 *            + Real compiled libnvmtl_translate.dylib (Rust Apple AIR -> SPIR-V)
 *   Layer 3: Real compiled libvulkan_lisuan.dylib (elfhost + lnxlibc + drm_backend)
 *            + Official Linux libvulkan_gf.so + libSC.so (SPIR-V -> G100 ISA + DMA)
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/nvmtl_vk.h"

static const char *kAirComputeBuf =
    "target triple = \"air64_v28-apple-macosx26.5.0\"\n"
    "define void @vec_add(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %gid) {\n"
    "entry:\n"
    "  %idx = zext i32 %gid to i64\n"
    "  %pa = getelementptr inbounds float, ptr addrspace(1) %a, i64 %idx\n"
    "  %pb = getelementptr inbounds float, ptr addrspace(1) %b, i64 %idx\n"
    "  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %idx\n"
    "  %va = load float, ptr addrspace(1) %pa, align 4\n"
    "  %vb = load float, ptr addrspace(1) %pb, align 4\n"
    "  %sum = fadd float %va, %vb\n"
    "  %scaled = fmul float %sum, 2.000000e+00\n"
    "  store float %scaled, ptr addrspace(1) %po, align 4\n"
    "  ret void\n"
    "}\n"
    "!air.kernel = !{!0}\n"
    "!0 = !{ptr @vec_add, !1, !2}\n"
    "!1 = !{}\n"
    "!2 = !{!3, !4, !5, !6}\n"
    "!3 = !{i32 0, !\"air.buffer\", !\"air.location_index\", i32 0, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"float\", !\"air.arg_name\", !\"a\"}\n"
    "!4 = !{i32 1, !\"air.buffer\", !\"air.location_index\", i32 1, i32 1, !\"air.read\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"float\", !\"air.arg_name\", !\"b\"}\n"
    "!5 = !{i32 2, !\"air.buffer\", !\"air.location_index\", i32 2, i32 1, !\"air.read_write\", !\"air.address_space\", i32 1, !\"air.arg_type_size\", i32 4, !\"air.arg_type_align_size\", i32 4, !\"air.arg_type_name\", !\"float\", !\"air.arg_name\", !\"out\"}\n"
    "!6 = !{i32 3, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", !\"uint\", !\"air.arg_name\", !\"gid\"}\n";

static const char *kAirVertex =
    "target triple = \"air64_v28-apple-macosx26.5.0\"\n"
    "define <{ <4 x float>, <2 x float> }> @tri_vs(<4 x float> %p, <2 x float> %uv) {\n"
    "entry:\n"
    "  %r0 = insertvalue <{ <4 x float>, <2 x float> }> undef, <4 x float> %p, 0\n"
    "  %r1 = insertvalue <{ <4 x float>, <2 x float> }> %r0, <2 x float> %uv, 1\n"
    "  ret <{ <4 x float>, <2 x float> }> %r1\n"
    "}\n"
    "!air.vertex = !{!0}\n"
    "!0 = !{ptr @tri_vs, !1, !4}\n"
    "!1 = !{!2, !3}\n"
    "!2 = !{!\"air.position\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"position\"}\n"
    "!3 = !{!\"air.vertex_output\", !\"generated(uv)\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n"
    "!4 = !{!5, !6}\n"
    "!5 = !{i32 0, !\"air.vertex_input\", !\"air.location_index\", i32 0, !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"p\"}\n"
    "!6 = !{i32 1, !\"air.vertex_input\", !\"air.location_index\", i32 1, !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n";

static const char *kAirFragment =
    "target triple = \"air64_v28-apple-macosx26.5.0\"\n"
    "define <4 x float> @tri_fs(<4 x float> %pos, <2 x float> %uv) {\n"
    "entry:\n"
    "  %x = extractelement <2 x float> %uv, i32 0\n"
    "  %y = extractelement <2 x float> %uv, i32 1\n"
    "  %v0 = insertelement <4 x float> undef, float %x, i32 0\n"
    "  %v1 = insertelement <4 x float> %v0, float %y, i32 1\n"
    "  %v2 = insertelement <4 x float> %v1, float 2.500000e-01, i32 2\n"
    "  %v3 = insertelement <4 x float> %v2, float 1.000000e+00, i32 3\n"
    "  ret <4 x float> %v3\n"
    "}\n"
    "!air.fragment = !{!0}\n"
    "!0 = !{ptr @tri_fs, !1, !3}\n"
    "!1 = !{!2}\n"
    "!2 = !{!\"air.render_target\", i32 0, i32 0, !\"air.arg_type_name\", !\"float4\"}\n"
    "!3 = !{!4, !5}\n"
    "!4 = !{i32 0, !\"air.position\", !\"air.center\", !\"air.arg_type_name\", !\"float4\", !\"air.arg_name\", !\"pos\"}\n"
    "!5 = !{i32 1, !\"air.fragment_input\", !\"generated(uv)\", !\"air.center\", !\"air.arg_type_name\", !\"float2\", !\"air.arg_name\", !\"uv\"}\n";

typedef int  (*PFN_translate)(const char *ll, const char *stage, uint8_t **out, size_t *out_len, char *err, size_t err_len);
typedef void (*PFN_translate_free)(uint8_t *ptr, size_t len);

#define LOAD_SYM(h, name) \
    typeof(&name) p_##name = (typeof(&name))dlsym(h, #name); \
    if (!p_##name) { fprintf(stderr, "Missing symbol in NVMTLDriver: %s\n", #name); return 1; }

int main(void) {
    setenv("NVMTL_VENDOR", "0x4c54", 0);
    setenv("NVMTL_ICD_LIB", "../ls-vk-bridge/libvulkan_lisuan.dylib", 0);

    printf("=== LIVE Layer 4 (NVMTLDriver.bundle) -> Layer 3 (libvulkan_lisuan.dylib -> libvulkan_gf.so) ===\n");

    const char *bundle_path = "./build/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver";
    void *hb = dlopen(bundle_path, RTLD_NOW | RTLD_LOCAL);
    if (!hb) { fprintf(stderr, "dlopen NVMTLDriver failed: %s\n", dlerror()); return 1; }

    const char *xlate_path = "../ls-vk-bridge/xlate-target/release/libnvmtl_translate.dylib";
    void *hx = dlopen(xlate_path, RTLD_NOW | RTLD_LOCAL);
    if (!hx) { fprintf(stderr, "dlopen libnvmtl_translate failed: %s\n", dlerror()); return 1; }
    PFN_translate p_xlate = (PFN_translate)dlsym(hx, "nvmtl_translate");
    PFN_translate_free p_xlate_free = (PFN_translate_free)dlsym(hx, "nvmtl_translate_free");

    LOAD_SYM(hb, nvmtl_vk_vendor);
    LOAD_SYM(hb, nvmtl_vk_init);
    LOAD_SYM(hb, nvmtl_vk_device_name);
    LOAD_SYM(hb, nvmtl_vk_vram_bytes);
    LOAD_SYM(hb, nvmtl_vk_limits);
    LOAD_SYM(hb, nvmtl_vk_pubcaps);
    LOAD_SYM(hb, nvmtl_vk_buffer_create);
    LOAD_SYM(hb, nvmtl_vk_image_create_fmt);
    LOAD_SYM(hb, nvmtl_vk_compute_pipeline_create);
    LOAD_SYM(hb, nvmtl_vk_pipeline_create_fmt);
    LOAD_SYM(hb, nvmtl_vk_queue_create);
    LOAD_SYM(hb, nvmtl_vk_cmd_begin);
    LOAD_SYM(hb, nvmtl_vk_bind_buffer);
    LOAD_SYM(hb, nvmtl_vk_cmd_dispatch);
    LOAD_SYM(hb, nvmtl_vk_cmd_begin_render);
    LOAD_SYM(hb, nvmtl_vk_cmd_set_viewport);
    LOAD_SYM(hb, nvmtl_vk_cmd_set_scissor);
    LOAD_SYM(hb, nvmtl_vk_cmd_draw);
    LOAD_SYM(hb, nvmtl_vk_cmd_end_render);
    LOAD_SYM(hb, nvmtl_vk_submit_wait_at);

    uint16_t ven = p_nvmtl_vk_vendor();
    printf("[1] nvmtl_vk_vendor() = 0x%04x\n", ven);
    if (ven != 0x4c54) { fprintf(stderr, "FAIL: expected 0x4c54\n"); return 1; }

    int rc = p_nvmtl_vk_init();
    printf("[2] nvmtl_vk_init() -> %d\n", rc);
    if (rc != 0) { fprintf(stderr, "FAIL: nvmtl_vk_init returned %d\n", rc); return 1; }

    const char *name = p_nvmtl_vk_device_name();
    uint64_t vram = p_nvmtl_vk_vram_bytes();
    uint32_t layers=0, shared=0, wg[3]={0}, wgi=0, sm=0;
    p_nvmtl_vk_limits(&layers, &shared, wg, &wgi, &sm);
    uint32_t csamp=0, dsamp=0; uint64_t maxsb=0, lalign=0;
    p_nvmtl_vk_pubcaps(&csamp, &dsamp, &maxsb, &lalign);
    printf("    Device: %s (VRAM=%.2f GiB, layers=%u, shared=%u B, wg=%ux%ux%u/%u, csamp=0x%x dsamp=0x%x)\n",
           name ? name : "(null)", (double)vram / (1024.0*1024.0*1024.0),
           layers, shared, wg[0], wg[1], wg[2], wgi, csamp, dsamp);

    /* 3. Buffer + 256x256 BGRA8 Image creation through NullMoth's real Vulkan allocator */
    nvk_buffer buf; memset(&buf, 0, sizeof buf);
    rc = p_nvmtl_vk_buffer_create(65536, 1, &buf);
    printf("[3] nvmtl_vk_buffer_create(64KB, host_visible=1) -> %d (buf=%p map=%p)\n", rc, buf.buf, buf.map);
    if (rc != 0) return 1;

    nvk_image img; memset(&img, 0, sizeof img);
    rc = p_nvmtl_vk_image_create_fmt(256, 256, 1 /* BGRA */, &img);
    printf("[4] nvmtl_vk_image_create_fmt(256x256 BGRA8) -> %d (img=%p view=%p)\n", rc, img.img, img.view);
    if (rc != 0) return 1;

    /* 4. Translate real Apple Metal AIR Compute + Vertex + Fragment shaders -> NullMoth pipelines! */
    uint8_t *spv_c = NULL, *spv_v = NULL, *spv_f = NULL;
    size_t   len_c = 0,     len_v = 0,     len_f = 0;
    char err[512] = {0};

    if (p_xlate(kAirComputeBuf, "kernel", &spv_c, &len_c, err, sizeof err) != 0) {
        fprintf(stderr, "translate compute failed: %s\n", err); return 1;
    }
    if (p_xlate(kAirVertex, "vertex", &spv_v, &len_v, err, sizeof err) != 0) {
        fprintf(stderr, "translate vertex failed: %s\n", err); return 1;
    }
    if (p_xlate(kAirFragment, "fragment", &spv_f, &len_f, err, sizeof err) != 0) {
        fprintf(stderr, "translate fragment failed: %s\n", err); return 1;
    }
    printf("[5] Translated Apple Metal AIR -> SPIR-V: comp=%zu B, vert=%zu B, frag=%zu B\n", len_c, len_v, len_f);

    nvk_pipeline cpipe; memset(&cpipe, 0, sizeof cpipe);
    rc = p_nvmtl_vk_compute_pipeline_create(spv_c, len_c, &cpipe);
    printf("[6] nvmtl_vk_compute_pipeline_create(Metal AIR->SPIR-V->G100 ISA) -> %d (pipe=%p layout=%p)\n", rc, cpipe.pipe, cpipe.layout);
    if (rc != 0) return 1;

    nvk_pipeline gpipe; memset(&gpipe, 0, sizeof gpipe);
    rc = p_nvmtl_vk_pipeline_create_fmt(spv_v, len_v, spv_f, len_f, 1 /* BGRA */, &gpipe);
    printf("[7] nvmtl_vk_pipeline_create_fmt(Metal AIR VS+FS->SPIR-V->G100 ISA) -> %d (pipe=%p rp=%p)\n", rc, gpipe.pipe, gpipe.rp);
    if (rc != 0) return 1;

    /* 5. Queue + CommandBuffer: Dispatch Compute + RenderPass Triangle Draw + Submit! */
    nvk_queue q; memset(&q, 0, sizeof q);
    rc = p_nvmtl_vk_queue_create(&q);
    printf("[8] nvmtl_vk_queue_create -> %d\n", rc);
    if (rc != 0) return 1;

    nvk_cmdbuf cb; memset(&cb, 0, sizeof cb);
    rc = p_nvmtl_vk_cmd_begin(&q, &cb);
    if (rc != 0) { fprintf(stderr, "cmd_begin failed %d\n", rc); return 1; }
    p_nvmtl_vk_bind_buffer(&cb, 0, 0, &buf, 0);
    p_nvmtl_vk_bind_buffer(&cb, 0, 1, &buf, 4096);
    p_nvmtl_vk_bind_buffer(&cb, 0, 2, &buf, 8192);
    p_nvmtl_vk_cmd_dispatch(&cb, &cpipe, 1, 1, 1);

    float clear[4] = { 0.0f, 0.0f, 0.25f, 1.0f };
    rc = p_nvmtl_vk_cmd_begin_render(&cb, &img, &gpipe, clear);
    if (rc != 0) { fprintf(stderr, "begin_render failed %d\n", rc); return 1; }
    p_nvmtl_vk_cmd_set_viewport(&cb, 0, 0, 256, 256, 0.0f, 1.0f);
    p_nvmtl_vk_cmd_set_scissor(&cb, 0, 0, 256, 256);
    p_nvmtl_vk_cmd_draw(&cb, 0, 3, 1, 0);
    p_nvmtl_vk_cmd_end_render(&cb);

    rc = p_nvmtl_vk_submit_wait_at(&cb, "test_nvmtl_live");
    printf("[9] nvmtl_vk_submit_wait_at (Compute + Graphics RenderPass) -> %d\n", rc);
    if (rc != 0) return 1;

    p_xlate_free(spv_c, len_c);
    p_xlate_free(spv_v, len_v);
    p_xlate_free(spv_f, len_f);

    printf("=== RESULT: FULL LAYER 4 -> LAYER 3 LIVE SMOKE TEST PASSED! ===\n");
    return 0;
}
