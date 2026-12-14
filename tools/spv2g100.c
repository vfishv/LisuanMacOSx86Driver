/*
 * spv2g100.c - 100% offline SPIR-V -> Lisuan 7G100 native 128-bit ISA binary extractor.
 *
 * Runs libvulkan_lisuan.dylib in LS_DRM_MOCK=1 mode (ZERO GPU / kernel ioctls)
 * and queries VK_KHR_pipeline_executable_properties to extract the raw 128-bit
 * TrueGPU machine code emitted by libvulkan_gf.so + libSC.so.
 *
 * Build:
 *   clang -O2 -I/usr/local/Cellar/vulkan-headers/1.4.363.0/include tools/spv2g100.c -o tools/build/spv2g100
 * Usage:
 *   spv2g100 <in.spv> <out.bin> [nbindings=4] [pc_bytes=64] [spec_bx,by,bz] [entry=main]
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static uint8_t *read_all(const char *p, size_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    if (n <= 0) { fclose(f); return NULL; }
    uint8_t *b = malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    fclose(f);
    *sz = (size_t)n;
    return b;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <in.spv> <out.bin> [nbindings=4] [pc_bytes=64] [spec_bx,by,bz] [entry=main]\n", argv[0]);
        return 2;
    }
    const char *in_spv   = argv[1];
    const char *out_bin  = argv[2];
    uint32_t    nbind    = (argc >= 4) ? (uint32_t)atoi(argv[3]) : 4u;
    uint32_t    pc_bytes = (argc >= 5) ? (uint32_t)atoi(argv[4]) : 64u;
    uint32_t    spec[16] = {0};
    uint32_t    nspec    = 0;
    if (argc >= 6 && argv[5][0]) {
        const char *p = argv[5];
        while (*p && nspec < 16) {
            char *end = NULL;
            unsigned long v = strtoul(p, &end, 0);
            if (end == p) break;
            spec[nspec++] = (uint32_t)v;
            if (*end == ',') p = end + 1;
            else break;
        }
    }
    const char *entry    = (argc >= 7) ? argv[6] : "main";

    setenv("LS_DRM_MOCK", "1", 1);
    setenv("LS_VK_LIBDIR", "/Library/GPUBundles/nvmtl/linux", 0);

    const char *icd_path = getenv("LS_VK_ICD_DYLIB");
    if (!icd_path || !*icd_path) icd_path = "/Library/GPUBundles/nvmtl/libvulkan_lisuan.dylib";

    void *icd = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
    if (!icd) { fprintf(stderr, "dlopen(%s) failed: %s\n", icd_path, dlerror()); return 1; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    if (!gipa) { fprintf(stderr, "vk_icdGetInstanceProcAddr missing\n"); return 1; }

    PFN_vkCreateInstance pCreateInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "g100-isa-dump",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = pCreateInstance(&ici, NULL, &inst);
    if (vr != VK_SUCCESS) { fprintf(stderr, "vkCreateInstance -> %d\n", vr); return 1; }

#define GI(fn) PFN_##fn p_##fn = (PFN_##fn)gipa(inst, #fn)
    GI(vkEnumeratePhysicalDevices);
    GI(vkEnumerateDeviceExtensionProperties);
    GI(vkGetPhysicalDeviceFeatures2);
    GI(vkCreateDevice);
    GI(vkGetDeviceProcAddr);
#undef GI

    uint32_t n_pd = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (p_vkEnumeratePhysicalDevices(inst, &n_pd, &pd) != VK_SUCCESS || !pd) {
        fprintf(stderr, "no physical device\n"); return 1;
    }

    uint32_t nexts = 0;
    p_vkEnumerateDeviceExtensionProperties(pd, NULL, &nexts, NULL);
    VkExtensionProperties *eprops = calloc(nexts ? nexts : 1, sizeof(*eprops));
    if (nexts) p_vkEnumerateDeviceExtensionProperties(pd, NULL, &nexts, eprops);

    const char *want_exts[] = {
        "VK_KHR_pipeline_executable_properties",
        "VK_KHR_shader_float16_int8",
        "VK_KHR_8bit_storage",
        "VK_KHR_16bit_storage",
        "VK_KHR_shader_integer_dot_product",
        "VK_KHR_buffer_device_address",
        "VK_KHR_push_descriptor",
    };
    const char *exts[16];
    uint32_t en_cnt = 0;
    for (size_t i = 0; i < sizeof(want_exts) / sizeof(want_exts[0]); i++) {
        for (uint32_t j = 0; j < nexts; j++) {
            if (strcmp(want_exts[i], eprops[j].extensionName) == 0) {
                exts[en_cnt++] = want_exts[i];
                break;
            }
        }
    }
    free(eprops);

    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pep = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &pep,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
    };
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &f12,
    };
    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f11,
    };
    p_vkGetPhysicalDeviceFeatures2(pd, &f2);
    pep.pipelineExecutableInfo = VK_TRUE;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f2,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = en_cnt,
        .ppEnabledExtensionNames = exts,
    };
    VkDevice dev = VK_NULL_HANDLE;
    vr = p_vkCreateDevice(pd, &dci, NULL, &dev);
    if (vr != VK_SUCCESS) { fprintf(stderr, "vkCreateDevice -> %d\n", vr); return 1; }

#define GD(fn) PFN_##fn p_##fn = (PFN_##fn)p_vkGetDeviceProcAddr(dev, #fn)
    GD(vkCreateShaderModule);
    GD(vkCreateDescriptorSetLayout);
    GD(vkCreatePipelineLayout);
    GD(vkCreateComputePipelines);
    GD(vkGetPipelineExecutablePropertiesKHR);
    GD(vkGetPipelineExecutableStatisticsKHR);
    GD(vkGetPipelineExecutableInternalRepresentationsKHR);
#undef GD

    size_t spv_sz = 0;
    uint8_t *spv = read_all(in_spv, &spv_sz);
    if (!spv) { fprintf(stderr, "read %s failed\n", in_spv); return 1; }

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv_sz, .pCode = (const uint32_t *)spv,
    };
    VkShaderModule sm = VK_NULL_HANDLE;
    vr = p_vkCreateShaderModule(dev, &smci, NULL, &sm);
    if (vr != VK_SUCCESS) { fprintf(stderr, "vkCreateShaderModule -> %d\n", vr); return 1; }

    VkDescriptorSetLayoutBinding binds[32];
    if (nbind > 32) nbind = 32;
    for (uint32_t i = 0; i < nbind; i++) {
        binds[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = nbind, .pBindings = binds,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    p_vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);

    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = pc_bytes };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nbind ? 1u : 0u, .pSetLayouts = nbind ? &dsl : NULL,
        .pushConstantRangeCount = pc_bytes ? 1u : 0u, .pPushConstantRanges = pc_bytes ? &pcr : NULL,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    p_vkCreatePipelineLayout(dev, &plci, NULL, &pl);

    VkSpecializationMapEntry sentries[16];
    for (uint32_t i = 0; i < nspec; i++) {
        sentries[i] = (VkSpecializationMapEntry){ i, i * 4u, 4u };
    }
    VkSpecializationInfo sinfo = {
        .mapEntryCount = nspec, .pMapEntries = sentries,
        .dataSize = nspec * 4u, .pData = spec,
    };
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR |
                 VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = entry,
            .pSpecializationInfo = (nspec > 0) ? &sinfo : NULL,
        },
        .layout = pl,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    vr = p_vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);
    if (vr != VK_SUCCESS) { fprintf(stderr, "vkCreateComputePipelines -> %d\n", vr); return 1; }

    VkPipelineInfoKHR pinfo = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipe };
    uint32_t nexec = 0;
    p_vkGetPipelineExecutablePropertiesKHR(dev, &pinfo, &nexec, NULL);
    VkPipelineExecutablePropertiesKHR execs[8];
    memset(execs, 0, sizeof execs);
    for (uint32_t i = 0; i < 8; i++) execs[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR;
    if (nexec > 8) nexec = 8;
    p_vkGetPipelineExecutablePropertiesKHR(dev, &pinfo, &nexec, execs);

    VkPipelineExecutableInfoKHR einfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR,
        .pipeline = pipe, .executableIndex = 0,
    };
    uint32_t nstat = 0;
    p_vkGetPipelineExecutableStatisticsKHR(dev, &einfo, &nstat, NULL);
    if (nstat > 0 && nstat <= 16) {
        VkPipelineExecutableStatisticKHR stats[16];
        memset(stats, 0, sizeof stats);
        for (uint32_t i = 0; i < nstat; i++) stats[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
        p_vkGetPipelineExecutableStatisticsKHR(dev, &einfo, &nstat, stats);
        for (uint32_t i = 0; i < nstat; i++) {
            fprintf(stderr, "[spv2g100] %s = %llu\n", stats[i].name, (unsigned long long)stats[i].value.u64);
        }
    }

    uint32_t nrep = 0;
    p_vkGetPipelineExecutableInternalRepresentationsKHR(dev, &einfo, &nrep, NULL);
    if (nrep == 0) { fprintf(stderr, "no internal representations returned\n"); return 1; }
    VkPipelineExecutableInternalRepresentationKHR rep;
    memset(&rep, 0, sizeof rep);
    rep.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INTERNAL_REPRESENTATION_KHR;
    uint32_t one = 1;
    p_vkGetPipelineExecutableInternalRepresentationsKHR(dev, &einfo, &one, &rep);

    /* libvulkan_gf.so writes rep.pData directly to the driver's code buffer. */
    const void *code_ptr = rep.pData;
    size_t code_sz = rep.dataSize;
    uint8_t *tmp = NULL;
    if (!code_ptr && code_sz > 0) {
        tmp = malloc(code_sz);
        rep.pData = tmp;
        p_vkGetPipelineExecutableInternalRepresentationsKHR(dev, &einfo, &one, &rep);
        code_ptr = tmp;
    }
    if (!code_ptr || code_sz == 0) { fprintf(stderr, "empty ISA code\n"); return 1; }

    FILE *of = fopen(out_bin, "wb");
    if (!of) { perror("fopen out"); return 1; }
    fwrite(code_ptr, 1, code_sz, of);
    fclose(of);
    fprintf(stderr, "[spv2g100] wrote %zu bytes (%zu x 128-bit 7G100 insns) -> %s\n",
            code_sz, code_sz / 16, out_bin);
    free(tmp);
    return 0;
}
