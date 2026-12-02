/*
 * stage0_test.c - Stage 0 offline validation:
 *   1. Load Lisuan Linux libvulkan_gf.so + libSC.so natively inside macOS x86-64 via elfhost.
 *   2. Enumerate mock 4c54:5006 GPU, query ALL Vulkan 1.1/1.2/1.3 features/properties/extensions
 *      required or probed by NullMoth's NVMTLDriver (plugin/nvmtl_vk.c).
 *   3. Audit ALL INSTANCE_FNS and DEVICE_FNS used by NVMTLDriver.
 *   4. Create VkDevice with NVMTLDriver's exact feature/extension set.
 *   5. Compile BOTH Compute & Graphics (VS+FS) SPIR-V shaders -> libSC.so -> G100 ISA.
 *   6. Record & submit Compute Dispatch and Graphics Draw -> inspect real G100 DMA packets in GF_CS!
 */
#include "elfhost.h"
#include "drm_mock.h"

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>

static void write_str(const char *s) { (void)write(2, s, strlen(s)); }
static void write_hex(uint64_t v) {
    char b[19]; b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) { int d = (int)((v >> (60 - i * 4)) & 0xf); b[2 + i] = (char)(d < 10 ? '0' + d : 'a' + d - 10); }
    b[18] = 0; write_str(b);
}
static void print_frame(int idx, uint64_t pc) {
    size_t off = 0;
    const char *mn = elfhost_find_addr((void *)pc, &off);
    char nbuf[8]; snprintf(nbuf, sizeof nbuf, "  #%d ", idx);
    write_str(nbuf); write_hex(pc);
    if (mn) { write_str("  ["); write_str(mn); write_str(" + "); write_hex(off); write_str("]"); }
    write_str("\n");
}
static void crash_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uint64_t rip = uc->uc_mcontext->__ss.__rip;
    uint64_t rbp = uc->uc_mcontext->__ss.__rbp;
    uint64_t rsp = uc->uc_mcontext->__ss.__rsp;
    write_str("\n=== CRASH sig="); write_hex((uint64_t)sig);
    write_str(" addr="); write_hex((uint64_t)si->si_addr);
    write_str(" rip="); write_hex(rip);
    write_str(" rbp="); write_hex(rbp);
    write_str(" rsp="); write_hex(rsp); write_str(" ===\n");
    print_frame(0, rip);
    uint64_t *sp = (uint64_t *)rsp;
    int hit = 1;
    for (int i = 0; i < 128 && hit < 20; i++) {
        size_t off = 0;
        if (elfhost_find_addr((void *)sp[i], &off)) print_frame(hit++, sp[i]);
    }
    _exit(128 + sig);
}

static const char *get_lib_dir(void) {
    static char buf[512];
    if (!buf[0]) {
        const char *env = getenv("LISUAN_LINUX_LIB_DIR");
        if (env && env[0]) snprintf(buf, sizeof buf, "%s", env);
        else { const char *h = getenv("HOME"); snprintf(buf, sizeof buf, "%s/Downloads/Lisuan/driver-analysis/lib/usr/lib/x86_64-linux-gnu", h ? h : "."); }
    }
    return buf;
}
#define kLibDir (get_lib_dir())

static void *stage0_dlopen_hook(void *ctx, const char *file, int flags) {
    (void)ctx; (void)flags;
    if (!file) return NULL;
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    if (!strcmp(base, "libSC.so")) {
        char path[1024], err[256];
        snprintf(path, sizeof path, "%s/libSC.so", kLibDir);
        fprintf(stderr, "[stage0] loading %s via elfhost...\n", path);
        elfhost_module *sc = elfhost_load(path, NULL, NULL, err, sizeof err);
        if (!sc) fprintf(stderr, "[stage0] FAILED loading libSC.so: %s\n", err);
        else fprintf(stderr, "[stage0] libSC.so loaded! unresolved=%d\n", elfhost_unresolved(sc));
        return sc;
    }
    return NULL;
}

/* Minimal valid SPIR-V 1.0 compute shader */
static const uint32_t kMinimalCompSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x00000006, 0x00000000,
    0x00020011, 0x00000001,
    0x0003000e, 0x00000000, 0x00000001,
    0x0005000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000,
    0x00060010, 0x00000004, 0x00000011, 1, 1, 1,
    0x00020013, 0x00000002,
    0x00030021, 0x00000003, 0x00000002,
    0x00050036, 0x00000002, 0x00000004, 0x00000000, 0x00000003,
    0x000200f8, 0x00000005,
    0x000100fd,
    0x00010038,
};

/* Minimal valid SPIR-V 1.0 vertex shader: gl_Position = vec4(0, 0, 0, 1) */
static const uint32_t kMinimalVertSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x00000010, 0x00000000,
    0x00020011, 0x00000001,
    0x0003000e, 0x00000000, 0x00000001,
    0x0006000f, 0x00000000, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000b,
    0x00040047, 0x0000000b, 11, 0,
    0x00020013, 2,
    0x00030021, 3, 2,
    0x00030016, 6, 32,
    0x00040017, 7, 6, 4,
    0x00040020, 8, 3, 7,
    0x0004002b, 6, 9, 0x00000000,
    0x0004002b, 6, 10, 0x3f800000,
    0x0007002c, 7, 12, 9, 9, 9, 10,
    0x0004003b, 8, 11, 3,
    0x00050036, 2, 4, 0, 3,
    0x000200f8, 5,
    0x0003003e, 11, 12,
    0x000100fd,
    0x00010038,
};

/* Minimal valid SPIR-V 1.0 fragment shader: outColor = vec4(1, 0, 0, 1) */
static const uint32_t kMinimalFragSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x00000010, 0x00000000,
    0x00020011, 0x00000001,
    0x0003000e, 0x00000000, 0x00000001,
    0x0006000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000b,
    0x00030010, 4, 7,
    0x00040047, 0x0000000b, 30, 0,
    0x00020013, 2,
    0x00030021, 3, 2,
    0x00030016, 6, 32,
    0x00040017, 7, 6, 4,
    0x00040020, 8, 3, 7,
    0x0004002b, 6, 9, 0x00000000,
    0x0004002b, 6, 10, 0x3f800000,
    0x0007002c, 7, 12, 10, 9, 9, 10,
    0x0004003b, 8, 11, 3,
    0x00050036, 2, 4, 0, 3,
    0x000200f8, 5,
    0x0003003e, 11, 12,
    0x000100fd,
    0x00010038,
};

static const char *kNvmtlInstFns[] = {
    "vkEnumeratePhysicalDevices", "vkGetPhysicalDeviceProperties", "vkGetPhysicalDeviceFeatures",
    "vkEnumerateDeviceExtensionProperties", "vkGetPhysicalDeviceQueueFamilyProperties",
    "vkGetPhysicalDeviceMemoryProperties", "vkGetPhysicalDeviceMemoryProperties2",
    "vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceFeatures2",
    "vkGetPhysicalDeviceFormatProperties", "vkGetPhysicalDeviceImageFormatProperties",
    "vkCreateDevice", "vkGetDeviceProcAddr", NULL
};

static const char *kNvmtlDevFns[] = {
    "vkGetDeviceQueue", "vkCreateBuffer", "vkGetBufferMemoryRequirements", "vkAllocateMemory",
    "vkGetImageMemoryRequirements2", "vkBindBufferMemory", "vkMapMemory", "vkUnmapMemory",
    "vkCreateImage", "vkGetImageMemoryRequirements", "vkBindImageMemory", "vkCreateImageView",
    "vkCreateRenderPass", "vkCreateFramebuffer", "vkCreateShaderModule", "vkDestroyShaderModule",
    "vkCreatePipelineLayout", "vkDestroyPipelineLayout", "vkDestroyPipeline", "vkDestroyRenderPass",
    "vkCreateGraphicsPipelines", "vkCreateComputePipelines", "vkCmdDispatch", "vkCmdPushConstants",
    "vkCreateCommandPool", "vkAllocateCommandBuffers", "vkBeginCommandBuffer", "vkCmdBeginRenderPass",
    "vkCmdBindPipeline", "vkCmdDraw", "vkCmdEndRenderPass", "vkEndCommandBuffer", "vkQueueSubmit",
    "vkQueueBindSparse", "vkGetImageSparseMemoryRequirements", "vkCreateFence", "vkWaitForFences",
    "vkResetFences", "vkDestroyFence", "vkCmdCopyImageToBuffer", "vkCmdCopyBufferToImage",
    "vkCmdCopyBuffer", "vkCmdPipelineBarrier", "vkCmdClearColorImage", "vkCmdClearDepthStencilImage",
    "vkDeviceWaitIdle", "vkFreeCommandBuffers", "vkCmdSetViewport", "vkCmdSetScissor",
    "vkCmdSetPrimitiveTopology", "vkCmdSetPrimitiveRestartEnable", "vkCmdBindVertexBuffers",
    "vkCreateDescriptorSetLayout", "vkCreateDescriptorPool", "vkDestroyDescriptorPool",
    "vkDestroyDescriptorSetLayout", "vkAllocateDescriptorSets", "vkUpdateDescriptorSets",
    "vkCmdBindDescriptorSets", "vkCreateSampler", "vkDestroySampler", "vkFreeDescriptorSets",
    "vkCmdSetBlendConstants", "vkCmdSetStencilReference", "vkCmdSetDepthBias", "vkCmdFillBuffer",
    "vkCmdBindIndexBuffer", "vkCmdDrawIndexed", "vkCmdCopyImage", "vkCmdBlitImage",
    "vkGetBufferDeviceAddress", "vkCmdWriteTimestamp", "vkCreateQueryPool", "vkCmdResetQueryPool",
    "vkCmdBeginQuery", "vkCmdEndQuery", "vkCmdCopyQueryPoolResults", "vkGetQueryPoolResults",
    "vkDestroyQueryPool", "vkResetQueryPool", "vkCmdDrawIndirect", "vkCmdDrawIndexedIndirect",
    "vkCmdDispatchIndirect", "vkCmdSetCullMode", "vkCmdSetFrontFace", "vkCmdSetDepthTestEnable",
    "vkCmdSetDepthWriteEnable", "vkCmdSetDepthCompareOp", "vkDestroyBuffer", "vkFreeMemory",
    "vkDestroyImage", "vkDestroyImageView", "vkDestroyFramebuffer", "vkDestroyCommandPool",
    "vkCmdSetStencilTestEnable", "vkCmdSetStencilOp", "vkCmdSetStencilCompareMask",
    "vkCmdSetStencilWriteMask", "vkCmdSetDepthBiasEnable", "vkCmdSetDepthBoundsTestEnable",
    "vkCmdSetDepthBounds", "vkCmdBindVertexBuffers2", "vkCreateRenderPass2",
    "vkCreateBufferView", "vkDestroyBufferView", "vkCmdBeginRendering", "vkCmdEndRendering",
    NULL
};

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler; sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    alarm(10);

    const char *host_libs[] = {
        "/usr/local/opt/gcc/lib/gcc/current/libstdc++.6.dylib",
        "/usr/local/opt/gcc/lib/gcc/current/libgcc_s.1.1.dylib",
        "/usr/local/opt/expat/lib/libexpat.1.dylib",
    };
    for (size_t i = 0; i < sizeof host_libs / sizeof host_libs[0]; i++)
        dlopen(host_libs[i], RTLD_NOW | RTLD_GLOBAL);

    char vkpath[1024], err[256];
    snprintf(vkpath, sizeof vkpath, "%s/libvulkan_gf.so", kLibDir);
    elfhost_resolver res = { drm_mock_resolve, stage0_dlopen_hook, NULL };
    elfhost_module *vk = elfhost_load(vkpath, &res, NULL, err, sizeof err);
    if (!vk) { fprintf(stderr, "FAIL elfhost_load: %s\n", err); return 1; }
    printf("[stage0] libvulkan_gf.so LOADED! unresolved=%d\n", elfhost_unresolved(vk));

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)elfhost_sym(vk, "vk_icdGetInstanceProcAddr");
    PFN_vkCreateInstance pCreateInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "stage0", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = pCreateInstance(&ici, NULL, &inst);
    printf("[stage0] vkCreateInstance -> %d\n", vr);
    if (vr != VK_SUCCESS) return 2;

    /* Audit NVMTL INSTANCE_FNS */
    int inst_miss = 0;
    for (int i = 0; kNvmtlInstFns[i]; i++) {
        if (!gipa(inst, kNvmtlInstFns[i])) { printf("  [MISS INST FN] %s\n", kNvmtlInstFns[i]); inst_miss++; }
    }
    printf("[stage0] NVMTL INSTANCE_FNS audit: missing=%d\n", inst_miss);

    PFN_vkEnumeratePhysicalDevices pEnumPD = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pGetProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceProperties2 pGetProps2 = (PFN_vkGetPhysicalDeviceProperties2)gipa(inst, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceFeatures2 pGetFeats2 = (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
    PFN_vkEnumerateDeviceExtensionProperties pEnumDevExts = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceFormatProperties pGetFmtProps = (PFN_vkGetPhysicalDeviceFormatProperties)gipa(inst, "vkGetPhysicalDeviceFormatProperties");
    PFN_vkCreateDevice pCreateDev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr pGDPA = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");

    uint32_t pd_count = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    vr = pEnumPD(inst, &pd_count, &pd);
    if (vr != VK_SUCCESS || !pd) { fprintf(stderr, "no pd\n"); return 3; }

    VkPhysicalDeviceProperties props;
    pGetProps(pd, &props);
    printf("[stage0] GPU: %s (0x%04x:0x%04x) Vulkan %u.%u.%u\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    /* Query Vulkan 1.1 / 1.2 / 1.3 features exactly as nvmtl_vk.c does */
    VkPhysicalDeviceVulkan13Features q13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features q12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &q13 };
    VkPhysicalDeviceVulkan11Features q11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &q12 };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &q11 };
    pGetFeats2(pd, &f2);

    printf("\n=== NVMTL Feature Compatibility Audit ===\n");
    printf("  [CORE-REQ] shaderInt64                       = %u\n", f2.features.shaderInt64);
    printf("  [CORE-REQ] bufferDeviceAddress (v12)         = %u\n", q12.bufferDeviceAddress);
    printf("  [BINDLESS] descriptorIndexing                = %u\n", q12.descriptorIndexing);
    printf("  [BINDLESS] runtimeDescriptorArray            = %u\n", q12.runtimeDescriptorArray);
    printf("  [BINDLESS] sampledImageNonUniform            = %u\n", q12.shaderSampledImageArrayNonUniformIndexing);
    printf("  [BINDLESS] storageImageNonUniform            = %u\n", q12.shaderStorageImageArrayNonUniformIndexing);
    printf("  [BINDLESS] uniformTexelBufNonUniform         = %u\n", q12.shaderUniformTexelBufferArrayNonUniformIndexing);
    printf("  [BINDLESS] storageTexelBufNonUniform         = %u\n", q12.shaderStorageTexelBufferArrayNonUniformIndexing);
    printf("  [BINDLESS] partiallyBound                    = %u\n", q12.descriptorBindingPartiallyBound);
    printf("  [BINDLESS] sampledImageUpdateAfterBind       = %u\n", q12.descriptorBindingSampledImageUpdateAfterBind);
    printf("  [BINDLESS] storageImageUpdateAfterBind       = %u\n", q12.descriptorBindingStorageImageUpdateAfterBind);
    printf("  [BINDLESS] uniformTexelUpdateAfterBind       = %u\n", q12.descriptorBindingUniformTexelBufferUpdateAfterBind);
    printf("  [BINDLESS] storageTexelUpdateAfterBind       = %u\n", q12.descriptorBindingStorageTexelBufferUpdateAfterBind);
    printf("  [BINDLESS] updateUnusedWhilePending          = %u\n", q12.descriptorBindingUpdateUnusedWhilePending);
    printf("  [VK1.3]    dynamicRendering                  = %u\n", q13.dynamicRendering);
    printf("  [VK1.3]    synchronization2                  = %u\n", q13.synchronization2);
    printf("  [VK1.2]    scalarBlockLayout                 = %u\n", q12.scalarBlockLayout);
    printf("  [VK1.2]    hostQueryReset                    = %u\n", q12.hostQueryReset);
    printf("  [VK1.2]    timelineSemaphore                 = %u\n", q12.timelineSemaphore);
    printf("  [VK1.2]    shaderFloat16                     = %u\n", q12.shaderFloat16);
    printf("  [VK1.2]    shaderInt8                        = %u\n", q12.shaderInt8);
    printf("  [VK1.2]    vulkanMemoryModel / DeviceScope   = %u / %u\n", q12.vulkanMemoryModel, q12.vulkanMemoryModelDeviceScope);
    printf("  [VK1.2]    shaderBufferInt64Atomics / Shared = %u / %u\n", q12.shaderBufferInt64Atomics, q12.shaderSharedInt64Atomics);
    printf("  [VK1.2]    samplerMirrorClampToEdge          = %u\n", q12.samplerMirrorClampToEdge);
    printf("  [VK1.2]    shaderOutputLayer / ViewportIdx   = %u / %u\n", q12.shaderOutputLayer, q12.shaderOutputViewportIndex);
    printf("  [VK1.1]    multiview                         = %u\n", q11.multiview);
    printf("  [VK1.1]    shaderDrawParameters              = %u\n", q11.shaderDrawParameters);
    printf("  [VK1.1]    storageBuf16 / uniformStorage16   = %u / %u\n", q11.storageBuffer16BitAccess, q11.uniformAndStorageBuffer16BitAccess);
    printf("  [VK1.0]    robustBufferAccess                = %u\n", f2.features.robustBufferAccess);
    printf("  [VK1.0]    independentBlend / dualSrcBlend   = %u / %u\n", f2.features.independentBlend, f2.features.dualSrcBlend);
    printf("  [VK1.0]    sampleRateShading / depthBounds   = %u / %u\n", f2.features.sampleRateShading, f2.features.depthBounds);
    printf("  [VK1.0]    tessellation / wideLines          = %u / %u\n", f2.features.tessellationShader, f2.features.wideLines);
    printf("  [VK1.0]    samplerAnisotropy / imageCubeArr  = %u / %u\n", f2.features.samplerAnisotropy, f2.features.imageCubeArray);
    printf("  [VK1.0]    sparseBinding / sparseImg2D       = %u / %u\n", f2.features.sparseBinding, f2.features.sparseResidencyImage2D);
    printf("  [VK1.0]    vertexPipelineStoresAndAtomics    = %u\n", f2.features.vertexPipelineStoresAndAtomics);

    VkPhysicalDeviceDepthStencilResolveProperties dsp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES };
    VkPhysicalDeviceProperties2 pp2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dsp };
    pGetProps2(pd, &pp2);
    printf("  [PROPS]    depthResolve=0x%x stencilResolve=0x%x maxPushConst=%u\n",
           dsp.supportedDepthResolveModes, dsp.supportedStencilResolveModes, props.limits.maxPushConstantsSize);

    VkFormatProperties fp_bgra; pGetFmtProps(pd, VK_FORMAT_B8G8R8A8_UNORM, &fp_bgra);
    VkFormatProperties fp_f32;  pGetFmtProps(pd, VK_FORMAT_R32G32B32A32_SFLOAT, &fp_f32);
    printf("  [FMT]      B8G8R8A8_UNORM optimal=0x%x  R32G32B32A32_SFLOAT optimal=0x%x\n",
           fp_bgra.optimalTilingFeatures, fp_f32.optimalTilingFeatures);

    /* Create VkDevice with NVMTLDriver's matching optional extensions + Vulkan 1.1/1.2/1.3 features */
    static const char *kWant[17] = {
        "VK_EXT_extended_dynamic_state3", "VK_EXT_depth_clip_enable", "VK_EXT_memory_budget",
        "VK_KHR_acceleration_structure", "VK_KHR_ray_query", "VK_KHR_deferred_host_operations",
        "VK_EXT_external_memory_host", "VK_EXT_image_drm_format_modifier", "VK_KHR_external_memory_fd",
        "VK_EXT_mutable_descriptor_type", "VK_KHR_cooperative_matrix", "VK_EXT_calibrated_timestamps",
        "VK_EXT_sample_locations", "VK_KHR_pipeline_executable_properties", "VK_EXT_provoking_vertex",
        "VK_KHR_vertex_attribute_divisor", "VK_EXT_pipeline_robustness"
    };
    uint32_t ext_n = 0; pEnumDevExts(pd, NULL, &ext_n, NULL);
    VkExtensionProperties *all_exts = calloc(ext_n, sizeof *all_exts);
    pEnumDevExts(pd, NULL, &ext_n, all_exts);
    const char *en_exts[17]; uint32_t en_n = 0;
    for (int w = 0; w < 17; w++) {
        for (uint32_t i = 0; i < ext_n; i++) {
            if (!strcmp(all_exts[i].extensionName, kWant[w])) { en_exts[en_n++] = kWant[w]; break; }
        }
    }
    free(all_exts);
    printf("\n[stage0] Enabling %u/17 NVMTL optional extensions + Vulkan 1.1/1.2/1.3 features...\n", en_n);

    VkPhysicalDeviceVulkan13Features e13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                             .dynamicRendering = q13.dynamicRendering, .synchronization2 = q13.synchronization2 };
    VkPhysicalDeviceVulkan12Features e12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &e13 };
    e12.bufferDeviceAddress = q12.bufferDeviceAddress;
    e12.scalarBlockLayout = q12.scalarBlockLayout;
    e12.hostQueryReset = q12.hostQueryReset;
    e12.shaderFloat16 = q12.shaderFloat16;
    e12.shaderInt8 = q12.shaderInt8;
    e12.descriptorIndexing = q12.descriptorIndexing;
    e12.runtimeDescriptorArray = q12.runtimeDescriptorArray;
    e12.shaderSampledImageArrayNonUniformIndexing = q12.shaderSampledImageArrayNonUniformIndexing;
    e12.shaderStorageImageArrayNonUniformIndexing = q12.shaderStorageImageArrayNonUniformIndexing;
    e12.descriptorBindingPartiallyBound = q12.descriptorBindingPartiallyBound;
    e12.descriptorBindingSampledImageUpdateAfterBind = q12.descriptorBindingSampledImageUpdateAfterBind;
    e12.descriptorBindingStorageImageUpdateAfterBind = q12.descriptorBindingStorageImageUpdateAfterBind;
    e12.descriptorBindingUpdateUnusedWhilePending = q12.descriptorBindingUpdateUnusedWhilePending;
    VkPhysicalDeviceVulkan11Features e11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &e12 };
    e11.shaderDrawParameters = q11.shaderDrawParameters;
    e11.storageBuffer16BitAccess = q11.storageBuffer16BitAccess;
    e11.uniformAndStorageBuffer16BitAccess = q11.uniformAndStorageBuffer16BitAccess;
    VkPhysicalDeviceFeatures e10 = {0};
    e10.shaderInt64 = f2.features.shaderInt64;
    e10.robustBufferAccess = f2.features.robustBufferAccess;
    e10.independentBlend = f2.features.independentBlend;
    e10.samplerAnisotropy = f2.features.samplerAnisotropy;
    e10.sampleRateShading = f2.features.sampleRateShading;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &e11,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &dqci,
        .enabledExtensionCount = en_n, .ppEnabledExtensionNames = en_exts,
        .pEnabledFeatures = &e10
    };
    VkDevice dev = VK_NULL_HANDLE;
    vr = pCreateDev(pd, &dci, NULL, &dev);
    printf("[stage0] vkCreateDevice (full NVMTL feature set) -> %d (dev=%p)\n", vr, (void *)dev);
    if (vr != VK_SUCCESS || !dev) return 4;

    /* Audit ALL NVMTL DEVICE_FNS */
    int dev_miss = 0, dev_total = 0;
    for (int i = 0; kNvmtlDevFns[i]; i++) {
        dev_total++;
        if (!pGDPA(dev, kNvmtlDevFns[i])) { printf("  [MISS DEV FN] %s\n", kNvmtlDevFns[i]); dev_miss++; }
    }
    printf("[stage0] NVMTL DEVICE_FNS audit: %d/%d resolved (missing=%d)\n", dev_total - dev_miss, dev_total, dev_miss);

    /* Load device procs for compute + graphics compile & command submission */
#define GD(name) PFN_##name p_##name = (PFN_##name)pGDPA(dev, #name)
    GD(vkGetDeviceQueue); GD(vkCreateShaderModule); GD(vkCreatePipelineLayout);
    GD(vkCreateComputePipelines); GD(vkCreateGraphicsPipelines);
    GD(vkCreateRenderPass); GD(vkCreateImage); GD(vkGetImageMemoryRequirements);
    GD(vkAllocateMemory); GD(vkBindImageMemory); GD(vkCreateImageView); GD(vkCreateFramebuffer);
    GD(vkCreateCommandPool); GD(vkAllocateCommandBuffers); GD(vkBeginCommandBuffer);
    GD(vkCmdBindPipeline); GD(vkCmdDispatch); GD(vkCmdBeginRenderPass); GD(vkCmdDraw);
    GD(vkCmdEndRenderPass); GD(vkEndCommandBuffer); GD(vkQueueSubmit);

    VkQueue q = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(dev, 0, 0, &q);

    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    p_vkCreatePipelineLayout(dev, &plci, NULL, &pl);

    /* 1. Compute Pipeline */
    VkShaderModule sm_c = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci_c = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(kMinimalCompSpv), .pCode = kMinimalCompSpv };
    p_vkCreateShaderModule(dev, &smci_c, NULL, &sm_c);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm_c, .pName = "main" },
        .layout = pl
    };
    VkPipeline cpipe = VK_NULL_HANDLE;
    vr = p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &cpipe);
    printf("[stage0] *** Compute Pipeline (SPIR-V -> G100 ISA) -> %d (pipe=%p) ***\n", vr, (void *)cpipe);

    /* 2. Graphics Pipeline (VS + FS -> G100 ISA) + Offscreen RenderPass + Framebuffer */
    VkShaderModule sm_v = VK_NULL_HANDLE, sm_f = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci_v = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(kMinimalVertSpv), .pCode = kMinimalVertSpv };
    VkShaderModuleCreateInfo smci_f = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(kMinimalFragSpv), .pCode = kMinimalFragSpv };
    p_vkCreateShaderModule(dev, &smci_v, NULL, &sm_v);
    p_vkCreateShaderModule(dev, &smci_f, NULL, &sm_f);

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
    vr = p_vkCreateRenderPass(dev, &rpci, NULL, &rp);
    printf("[stage0] vkCreateRenderPass -> %d\n", vr);

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = sm_v, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = sm_f, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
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
    VkPipeline gpipe = VK_NULL_HANDLE;
    vr = p_vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &gpipe);
    printf("[stage0] *** Graphics Pipeline (VS+FS SPIR-V -> G100 ISA) -> %d (pipe=%p) ***\n", vr, (void *)gpipe);

    /* 3. Create 256x256 BGRA8 Render Target + Record & Submit Triangle Draw + Compute Dispatch */
    VkImageCreateInfo ici_img = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {256, 256, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    VkImage img = VK_NULL_HANDLE;
    p_vkCreateImage(dev, &ici_img, NULL, &img);
    VkMemoryRequirements mr; p_vkGetImageMemoryRequirements(dev, img, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = 0 };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    p_vkAllocateMemory(dev, &mai, NULL, &mem);
    p_vkBindImageMemory(dev, img, mem, 0);
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    VkImageView iv = VK_NULL_HANDLE;
    p_vkCreateImageView(dev, &ivci, NULL, &iv);
    VkFramebufferCreateInfo fbci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1, .pAttachments = &iv, .width = 256, .height = 256, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    p_vkCreateFramebuffer(dev, &fbci, NULL, &fb);

    VkCommandPoolCreateInfo cp_ci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
    VkCommandPool pool = VK_NULL_HANDLE;
    p_vkCreateCommandPool(dev, &cp_ci, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    p_vkAllocateCommandBuffers(dev, &cbai, &cmd);

    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    p_vkBeginCommandBuffer(cmd, &cbbi);
    if (cpipe) {
        p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cpipe);
        p_vkCmdDispatch(cmd, 1, 1, 1);
    }
    if (gpipe && fb) {
        VkClearValue cv = { .color = { .float32 = {0.1f, 0.2f, 0.3f, 1.0f} } };
        VkRenderPassBeginInfo rpbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb, .renderArea = {{0,0},{256,256}}, .clearValueCount = 1, .pClearValues = &cv };
        p_vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        p_vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gpipe);
        p_vkCmdDraw(cmd, 3, 1, 0, 0);
        p_vkCmdEndRenderPass(cmd);
    }
    vr = p_vkEndCommandBuffer(cmd);
    printf("[stage0] vkEndCommandBuffer -> %d\n", vr);

    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    vr = p_vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    printf("[stage0] *** vkQueueSubmit (Compute + Triangle Draw -> GF_CS) -> %d ***\n", vr);

    drm_mock_stats();
    return 0;
}
