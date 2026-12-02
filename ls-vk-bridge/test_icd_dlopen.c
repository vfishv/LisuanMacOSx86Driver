/*
 * test_icd_dlopen.c - Pure consumer test (mirrors NullMoth NVMTLDriver/nvmtl_vk.c):
 *   Opens libvulkan_lisuan.dylib ONLY via dlopen() + dlsym("vk_icdGetInstanceProcAddr"),
 *   with ZERO knowledge of elfhost, Linux ELF, or DRM internals.
 */
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t kCompSpv[] = {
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

int main(int argc, char **argv) {
    const char *icd_path = (argc > 1) ? argv[1] : "./libvulkan_lisuan.dylib";
    void *lib = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) { fprintf(stderr, "[dlopen-test] dlopen(%s) failed: %s\n", icd_path, dlerror()); return 1; }

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) { fprintf(stderr, "[dlopen-test] missing vk_icdGetInstanceProcAddr\n"); return 2; }

    PFN_vkCreateInstance pCreateInst = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "dlopen-test", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = pCreateInst(&ici, NULL, &inst);
    printf("[dlopen-test] vkCreateInstance -> %d\n", vr);
    if (vr != VK_SUCCESS) return 3;

    PFN_vkEnumeratePhysicalDevices pEnumPD = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pGetProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkCreateDevice pCreateDev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr pGDPA = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");

    uint32_t n = 0;
    vr = pEnumPD(inst, &n, NULL);
    printf("[dlopen-test] vkEnumeratePhysicalDevices -> %d, count=%u (LS_VK_MOCK=%s)\n",
           vr, n, getenv("LS_VK_MOCK") ? getenv("LS_VK_MOCK") : "0");
    if (n == 0) {
        printf("[dlopen-test] 0 devices (expected when real /dev/dri/renderD* is absent and LS_VK_MOCK!=1)\n");
        return 0;
    }

    VkPhysicalDevice pd = VK_NULL_HANDLE;
    n = 1;
    pEnumPD(inst, &n, &pd);
    VkPhysicalDeviceProperties props;
    pGetProps(pd, &props);
    printf("[dlopen-test] GPU: %s (0x%04x:0x%04x) Vulkan %u.%u.%u\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &dqci };
    VkDevice dev = VK_NULL_HANDLE;
    vr = pCreateDev(pd, &dci, NULL, &dev);
    printf("[dlopen-test] vkCreateDevice -> %d\n", vr);
    if (vr != VK_SUCCESS) return 4;

    PFN_vkCreateShaderModule pCSM = (PFN_vkCreateShaderModule)pGDPA(dev, "vkCreateShaderModule");
    PFN_vkCreatePipelineLayout pCPL = (PFN_vkCreatePipelineLayout)pGDPA(dev, "vkCreatePipelineLayout");
    PFN_vkCreateComputePipelines pCCP = (PFN_vkCreateComputePipelines)pGDPA(dev, "vkCreateComputePipelines");

    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof kCompSpv, .pCode = kCompSpv };
    pCSM(dev, &smci, NULL, &sm);
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pCPL(dev, &plci, NULL, &pl);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = pl
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    vr = pCCP(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);
    printf("[dlopen-test] vkCreateComputePipelines -> %d (pipe=%p)\n", vr, (void *)pipe);
    return (vr == VK_SUCCESS && pipe) ? 0 : 5;
}
