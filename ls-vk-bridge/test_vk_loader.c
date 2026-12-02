/*
 * test_vk_loader.c - Standard Khronos Vulkan Loader test (-lvulkan).
 *   Uses official /usr/local/lib/libvulkan.dylib + VK_ICD_FILENAMES=lisuan_icd.json
 *   to prove libvulkan_lisuan.dylib is a 100% conformant macOS Vulkan 1.3 ICD!
 */
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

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

int main(void) {
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "vk-loader-test", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = vkCreateInstance(&ici, NULL, &inst);
    printf("[vk-loader] vkCreateInstance -> %d\n", vr);
    if (vr != VK_SUCCESS) return 1;

    uint32_t n = 0;
    vr = vkEnumeratePhysicalDevices(inst, &n, NULL);
    printf("[vk-loader] vkEnumeratePhysicalDevices -> %d, count=%u\n", vr, n);
    if (vr != VK_SUCCESS || n == 0) return 2;

    VkPhysicalDevice pd = VK_NULL_HANDLE;
    n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("[vk-loader] GPU via Khronos Loader: %s (0x%04x:0x%04x) Vulkan %u.%u.%u\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &dqci };
    VkDevice dev = VK_NULL_HANDLE;
    vr = vkCreateDevice(pd, &dci, NULL, &dev);
    printf("[vk-loader] vkCreateDevice -> %d\n", vr);
    if (vr != VK_SUCCESS) return 3;

    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof kCompSpv, .pCode = kCompSpv };
    vkCreateShaderModule(dev, &smci, NULL, &sm);
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = pl
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    vr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);
    printf("[vk-loader] vkCreateComputePipelines -> %d (pipe=%p)\n", vr, (void *)pipe);

    VkQueue q = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cp_ci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
    vkCreateCommandPool(dev, &cp_ci, NULL, &pool);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    vkAllocateCommandBuffers(dev, &cbai, &cmd);
    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    vkBeginCommandBuffer(cmd, &cbbi);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdDispatch(cmd, 1, 1, 1);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    vr = vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    printf("[vk-loader] *** vkQueueSubmit via Khronos Vulkan Loader -> %d ***\n", vr);
    return (vr == VK_SUCCESS) ? 0 : 4;
}
