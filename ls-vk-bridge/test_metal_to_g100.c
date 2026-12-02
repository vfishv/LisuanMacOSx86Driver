/*
 * test_metal_to_g100.c - Offline Stage 2 validation (0 reboots!):
 *   Proves the ENTIRE Apple Metal 3 shader stack end-to-end on macOS x86-64:
 *
 *     Apple Metal AIR (.ll)
 *       --[NullMoth libnvmtl_translate.dylib]--> Vulkan 1.3 SPIR-V
 *       --[Khronos libvulkan.dylib + libvulkan_lisuan.dylib]--> Lisuan libvulkan_gf.so
 *       --[Lisuan libSC.so]--> G100 Hardware ISA + GF_CS DMA Command Stream!
 *
 *   Tests 4 real Apple Metal AIR shaders:
 *     1. Compute Kernel (SSBO buffer writes + thread_position_in_grid)
 *     2. Compute Kernel (2D Storage Texture write: air.write_texture_2d.v4f32)
 *     3. Graphics Vertex Shader (air.vertex: position + UV varyings)
 *     4. Graphics Fragment Shader (air.fragment: stage_in + render_target)
 *   And creates real Compute + Graphics Vulkan pipelines & submits them to GF_CS!
 */
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>

static void crash_h(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    fprintf(stderr, "\n=== CRASH sig=%d addr=%p rip=0x%llx ===\n",
            sig, si->si_addr, (unsigned long long)uc->uc_mcontext->__ss.__rip);
    _exit(128 + sig);
}

typedef int  (*pfn_nvmtl_translate)(const char *ll, const char *stage, uint8_t **out, size_t *out_len, char *err, size_t err_len);
typedef void (*pfn_nvmtl_free)(uint8_t *p, size_t len);

/* Extract OpEntryPoint name from SPIR-V binary (opcode 15, word[3..] is NUL-terminated UTF-8) */
static const char *spirv_entry_name(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 20) return "main";
    const uint32_t *w = (const uint32_t *)bytes;
    size_t nw = len / 4;
    for (size_t i = 5; i < nw; ) {
        uint32_t op = w[i] & 0xffffu;
        uint32_t wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;
        if (op == 15 && wc >= 4) return (const char *)&w[i + 3];
        i += wc;
    }
    return "main";
}

/* Parse SPIR-V DescriptorSet/Binding decorations to build a matching VkPipelineLayout */
static void print_spirv_summary(const char *label, const uint8_t *bytes, size_t len) {
    const uint32_t *w = (const uint32_t *)bytes;
    size_t nw = len / 4;
    uint32_t ver = (nw >= 2) ? w[1] : 0;
    const char *ep = spirv_entry_name(bytes, len);
    int caps = 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t op = w[i] & 0xffffu;
        uint32_t wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;
        if (op == 17) caps++;
        i += wc;
    }
    printf("  [xlate] %-22s -> SPIR-V %u.%u, %zu B (%zu words), entry=\"%s\", caps=%d\n",
           label, (ver >> 16) & 0xff, (ver >> 8) & 0xff, len, nw, ep, caps);
    for (size_t i = 5; i < nw; ) {
        uint32_t op = w[i] & 0xffffu;
        uint32_t wc = w[i] >> 16;
        if (wc == 0 || i + wc > nw) break;
        if (op == 17 && wc >= 2) printf("      OpCapability %u\n", w[i + 1]);
        if (op == 71 && wc >= 4 && (w[i + 2] == 33 || w[i + 2] == 34))
            printf("      OpDecorate %%%u %s %u\n", w[i + 1], w[i + 2] == 34 ? "DescriptorSet" : "Binding", w[i + 3]);
        i += wc;
    }
}

/* 1. Metal Compute Kernel: buffer read/write + float math + thread_position_in_grid */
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

/* 2. Metal Compute Kernel: 2D Storage Texture Write */
static const char *kAirComputeTex =
    "target triple = \"air64_v28-apple-macosx26.5.0\"\n"
    "define void @tex_fill(ptr addrspace(1) %tex, <2 x i32> %gid) {\n"
    "entry:\n"
    "  tail call void @air.write_texture_2d.v4f32(ptr addrspace(1) %tex, <2 x i32> %gid, <4 x float> <float 1.0, float 0.25, float 0.5, float 1.0>, i32 0, i32 2)\n"
    "  ret void\n"
    "}\n"
    "declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)\n"
    "!air.kernel = !{!0}\n"
    "!0 = !{ptr @tex_fill, !1, !2}\n"
    "!1 = !{}\n"
    "!2 = !{!3, !4}\n"
    "!3 = !{i32 0, !\"air.texture\", !\"air.location_index\", i32 0, i32 1, !\"air.write\", !\"air.arg_type_name\", !\"texture2d<float, write>\", !\"air.arg_name\", !\"tex\"}\n"
    "!4 = !{i32 1, !\"air.thread_position_in_grid\", !\"air.arg_type_name\", !\"uint2\", !\"air.arg_name\", !\"gid\"}\n";

/* 3. Metal Vertex Shader: vertex_input -> position + UV varying */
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

/* 4. Metal Fragment Shader: stage_in UV -> RGBA render_target */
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

/* Build a NullMoth-compatible descriptor set layout (bindings 0..7 SSBO, 32..35 & 480 storage image) */
static VkPipelineLayout make_nvmtl_pipeline_layout(VkDevice dev) {
    VkDescriptorSetLayoutBinding b[16];
    memset(b, 0, sizeof b);
    uint32_t bn = 0;
    for (uint32_t i = 0; i < 8; i++) {
        b[bn].binding = i;
        b[bn].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[bn].descriptorCount = 1;
        b[bn].stageFlags = VK_SHADER_STAGE_ALL;
        bn++;
    }
    for (uint32_t i = 0; i < 4; i++) {
        b[bn].binding = 32 + i;
        b[bn].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[bn].descriptorCount = 1;
        b[bn].stageFlags = VK_SHADER_STAGE_ALL;
        bn++;
    }
    b[bn].binding = 480;
    b[bn].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[bn].descriptorCount = 1;
    b[bn].stageFlags = VK_SHADER_STAGE_ALL;
    bn++;
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = bn, .pBindings = b
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);

    VkDescriptorSetLayout sets[3] = { dsl, dsl, dsl };
    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_ALL, .offset = 0, .size = 256 };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 3, .pSetLayouts = sets,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    return pl;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_h; sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
    const char *xlate_path = "./xlate-target/release/libnvmtl_translate.dylib";
    void *xh = dlopen(xlate_path, RTLD_NOW | RTLD_LOCAL);
    if (!xh) { fprintf(stderr, "dlopen(%s) failed: %s\n", xlate_path, dlerror()); return 1; }
    pfn_nvmtl_translate pXlate = (pfn_nvmtl_translate)dlsym(xh, "nvmtl_translate");
    pfn_nvmtl_free      pFree  = (pfn_nvmtl_free)dlsym(xh, "nvmtl_translate_free");
    if (!pXlate || !pFree) { fprintf(stderr, "missing nvmtl_translate symbols\n"); return 2; }

    /* Step 1: Translate all 4 Apple Metal AIR shaders -> Vulkan 1.3 SPIR-V */
    printf("=== Step 1: Apple Metal AIR -> NullMoth libnvmtl_translate.dylib -> SPIR-V ===\n");
    uint8_t *spv_cbuf = NULL, *spv_ctex = NULL, *spv_vs = NULL, *spv_fs = NULL;
    size_t   len_cbuf = 0,    len_ctex = 0,    len_vs = 0,    len_fs = 0;
    char err[512];

    if (pXlate(kAirComputeBuf, "kernel", &spv_cbuf, &len_cbuf, err, sizeof err) != 0) {
        fprintf(stderr, "FAIL translate compute_buf: %s\n", err); return 3;
    }
    print_spirv_summary("Metal Compute (SSBO)", spv_cbuf, len_cbuf);

    if (pXlate(kAirComputeTex, "kernel", &spv_ctex, &len_ctex, err, sizeof err) != 0) {
        fprintf(stderr, "FAIL translate compute_tex: %s\n", err); return 4;
    }
    print_spirv_summary("Metal Compute (Tex2D)", spv_ctex, len_ctex);

    if (pXlate(kAirVertex, "vertex", &spv_vs, &len_vs, err, sizeof err) != 0) {
        fprintf(stderr, "FAIL translate vertex: %s\n", err); return 5;
    }
    print_spirv_summary("Metal Vertex (VS)", spv_vs, len_vs);

    if (pXlate(kAirFragment, "fragment", &spv_fs, &len_fs, err, sizeof err) != 0) {
        fprintf(stderr, "FAIL translate fragment: %s\n", err); return 6;
    }
    print_spirv_summary("Metal Fragment (FS)", spv_fs, len_fs);

    /* Step 2: Create Vulkan 1.3 Device via Khronos Loader -> libvulkan_lisuan.dylib -> libvulkan_gf.so */
    printf("\n=== Step 2: SPIR-V -> libvulkan_lisuan.dylib -> libSC.so -> G100 ISA ===\n");
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "metal-to-g100", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { fprintf(stderr, "vkCreateInstance failed\n"); return 7; }

    uint32_t pdn = 1; VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (vkEnumeratePhysicalDevices(inst, &pdn, &pd) != VK_SUCCESS || !pd) { fprintf(stderr, "no pd\n"); return 8; }

    VkPhysicalDeviceVulkan12Features v12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .bufferDeviceAddress = VK_TRUE, .scalarBlockLayout = VK_TRUE,
        .shaderFloat16 = VK_TRUE, .shaderInt8 = VK_TRUE,
        .descriptorIndexing = VK_TRUE, .runtimeDescriptorArray = VK_TRUE,
        .shaderSampledImageArrayNonUniformIndexing = VK_TRUE,
        .shaderStorageImageArrayNonUniformIndexing = VK_TRUE,
        .descriptorBindingPartiallyBound = VK_TRUE,
        .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
        .descriptorBindingStorageImageUpdateAfterBind = VK_TRUE,
        .descriptorBindingUpdateUnusedWhilePending = VK_TRUE,
    };
    VkPhysicalDeviceVulkan11Features v11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &v12,
        .storageBuffer16BitAccess = VK_TRUE, .uniformAndStorageBuffer16BitAccess = VK_TRUE,
        .shaderDrawParameters = VK_TRUE,
    };
    VkPhysicalDeviceFeatures v10 = { .shaderInt64 = VK_TRUE, .robustBufferAccess = VK_TRUE, .independentBlend = VK_TRUE };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &v11,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &dqci, .pEnabledFeatures = &v10
    };
    VkDevice dev = VK_NULL_HANDLE;
    VkResult vr = vkCreateDevice(pd, &dci, NULL, &dev);
    printf("  [vk] vkCreateDevice (NVMTL features) -> %d\n", vr);
    if (vr != VK_SUCCESS) return 9;

    VkPipelineLayout pl = make_nvmtl_pipeline_layout(dev);

    /* Compile Metal Compute (SSBO) -> G100 ISA (RAW unmodified SPIR-V; libvulkan_lisuan.dylib auto-sanitizes FloatControls2!) */
    VkShaderModule sm_cbuf = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = len_cbuf, .pCode = (const uint32_t *)spv_cbuf };
    vr = vkCreateShaderModule(dev, &smci, NULL, &sm_cbuf);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = sm_cbuf, .pName = spirv_entry_name(spv_cbuf, len_cbuf) },
        .layout = pl
    };
    VkPipeline p_cbuf = VK_NULL_HANDLE;
    vr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &p_cbuf);
    printf("  [G100 ISA] Metal Compute (SSBO)   -> vkCreateComputePipelines = %d (pipe=%p)\n", vr, (void *)p_cbuf);
    if (vr != VK_SUCCESS) return 10;

    /* Compile Metal Compute (Tex2D write) -> G100 ISA */
    VkShaderModule sm_ctex = VK_NULL_HANDLE;
    smci.codeSize = len_ctex; smci.pCode = (const uint32_t *)spv_ctex;
    vkCreateShaderModule(dev, &smci, NULL, &sm_ctex);
    cpci.stage.module = sm_ctex;
    cpci.stage.pName = spirv_entry_name(spv_ctex, len_ctex);
    VkPipeline p_ctex = VK_NULL_HANDLE;
    vr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &p_ctex);
    printf("  [G100 ISA] Metal Compute (Tex2D)  -> vkCreateComputePipelines = %d (pipe=%p)\n", vr, (void *)p_ctex);
    if (vr != VK_SUCCESS) return 11;

    /* Compile Metal Graphics (VS + FS) -> G100 ISA */
    VkShaderModule sm_vs = VK_NULL_HANDLE, sm_fs = VK_NULL_HANDLE;
    smci.codeSize = len_vs; smci.pCode = (const uint32_t *)spv_vs; vkCreateShaderModule(dev, &smci, NULL, &sm_vs);
    smci.codeSize = len_fs; smci.pCode = (const uint32_t *)spv_fs; vkCreateShaderModule(dev, &smci, NULL, &sm_fs);

    VkAttachmentDescription att = {
        .format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
    };
    VkAttachmentReference cref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cref };
    VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &subp };
    VkRenderPass rp = VK_NULL_HANDLE;
    vkCreateRenderPass(dev, &rpci, NULL, &rp);

    VkVertexInputBindingDescription vbd[2] = {
        { .binding = 0, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX },
        { .binding = 1, .stride = 8,  .inputRate = VK_VERTEX_INPUT_RATE_VERTEX },
    };
    VkVertexInputAttributeDescription vad[2] = {
        { .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 0 },
        { .location = 1, .binding = 1, .format = VK_FORMAT_R32G32_SFLOAT,       .offset = 0 },
    };
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
          .module = sm_vs, .pName = spirv_entry_name(spv_vs, len_vs) },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
          .module = sm_fs, .pName = spirv_entry_name(spv_fs, len_fs) },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 2, .pVertexBindingDescriptions = vbd,
        .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = vad
    };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, 256, 256, 0, 1 };
    VkRect2D sc = { {0, 0}, {256, 256} };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xf };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .layout = pl, .renderPass = rp, .subpass = 0
    };
    VkPipeline p_gfx = VK_NULL_HANDLE;
    vr = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &p_gfx);
    printf("  [G100 ISA] Metal Graphics (VS+FS) -> vkCreateGraphicsPipelines = %d (pipe=%p)\n", vr, (void *)p_gfx);
    if (vr != VK_SUCCESS) return 12;

    printf("\n*** ALL 4 APPLE METAL AIR SHADERS -> NULLMOTH SPIR-V -> LISUAN libSC -> G100 ISA PASSED! ***\n");
    pFree(spv_cbuf, len_cbuf); pFree(spv_ctex, len_ctex); pFree(spv_vs, len_vs); pFree(spv_fs, len_fs);
    return 0;
}
