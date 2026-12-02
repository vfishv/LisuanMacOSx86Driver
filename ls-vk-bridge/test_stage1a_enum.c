/*
 * test_stage1a_enum.c - Stage 1A real-hardware verification tool.
 *   1. Probes /dev/dri/renderD128 directly via Darwin ioctls (if present) and dumps
 *      VERSION, PCIINFO, and GF_QUERY_CARD_INFO read from real 7G100 BAR2 straps.
 *   2. Calls official Khronos Vulkan Loader (libvulkan.dylib) through lisuan_icd.json
 *      to enumerate physical devices, properties, heaps, queues, Vulkan 1.1/1.2/1.3
 *      features, and all device extensions (no vkCreateDevice, matching Stage 1A RO scope).
 */
#include "ls_drm_uapi.h"
#include <vulkan/vulkan.h>

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void probe_raw_drm(void) {
    const char *node = "/dev/dri/renderD128";
    int fd = open(node, O_RDWR);
    if (fd < 0) {
        printf("[stage1a] raw %s: open failed (%s)\n", node, strerror(errno));
        return;
    }
    char name[32] = {0}, date[32] = {0}, desc[128] = {0};
    struct ls_drm_version v = {
        .name_len = sizeof(name) - 1, .name = (uint64_t)(uintptr_t)name,
        .date_len = sizeof(date) - 1, .date = (uint64_t)(uintptr_t)date,
        .desc_len = sizeof(desc) - 1, .desc = (uint64_t)(uintptr_t)desc,
    };
    if (ioctl(fd, LS_DRM_IOCTL_VERSION, &v) == 0) {
        printf("[stage1a] raw DRM VERSION : %s %d.%d.%d (%s) - %s\n",
               name, v.version_major, v.version_minor, v.version_patchlevel, date, desc);
    } else {
        printf("[stage1a] raw DRM VERSION : ioctl failed (%s)\n", strerror(errno));
    }
    struct ls_drm_pciinfo pi = {0};
    if (ioctl(fd, LS_DRM_IOCTL_GET_PCIINFO, &pi) == 0) {
        printf("[stage1a] raw DRM PCIINFO : %04x:%02x:%02x.%u  %04x:%04x (sub %04x:%04x rev %02x)\n",
               pi.domain, pi.bus, pi.dev, pi.func,
               pi.vendor_id, pi.device_id, pi.subvendor_id, pi.subdevice_id, pi.revision_id);
    }
    struct ls_adapter_info ai = {0};
    if (ioctl(fd, LS_DRM_IOCTL_GF_QUERY_CARD_INFO, &ai) == 0) {
        printf("[stage1a] raw GF_QUERY_CARD_INFO:\n");
        printf("    vendor=0x%04x device=0x%04x chip=0x%04x slc=0x%06x mhb=%u vf=%u/%u\n",
               ai.vendor_id, ai.device_id, ai.chip_id, ai.gpc_slc_mask, ai.mhb_num, ai.is_virtual, ai.virtfn_id);
        for (uint32_t i = 0; i < ai.seg_count && i < 4; i++) {
            printf("    seg[%u]: %llu MiB flags=0x%x\n",
                   i, (unsigned long long)(ai.seg_descriptors[i].size >> 20), ai.seg_descriptors[i].flags);
        }
    } else {
        printf("[stage1a] raw GF_QUERY_CARD_INFO: ioctl failed (%s)\n", strerror(errno));
    }
    close(fd);
}

int main(void) {
    probe_raw_drm();

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "stage1a-enum",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = vkCreateInstance(&ici, NULL, &inst);
    printf("\n[stage1a] vkCreateInstance -> %d\n", vr);
    if (vr != VK_SUCCESS) return 1;

    uint32_t count = 0;
    vr = vkEnumeratePhysicalDevices(inst, &count, NULL);
    printf("[stage1a] vkEnumeratePhysicalDevices -> %d, count=%u\n", vr, count);
    if (vr != VK_SUCCESS || count == 0) {
        fprintf(stderr, "[stage1a] FAIL: no Lisuan physical device enumerated\n");
        return 2;
    }

    VkPhysicalDevice pds[8];
    if (count > 8) count = 8;
    vkEnumeratePhysicalDevices(inst, &count, pds);
    VkPhysicalDevice pd = pds[0];

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    printf("[stage1a] GPU: %s (0x%04x:0x%04x) Vulkan %u.%u.%u driver=0x%x\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
           VK_API_VERSION_PATCH(props.apiVersion), props.driverVersion);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    printf("[stage1a] Memory heaps (%u):\n", mp.memoryHeapCount);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        printf("    heap[%u]: %llu MiB flags=0x%x\n",
               i, (unsigned long long)(mp.memoryHeaps[i].size >> 20), mp.memoryHeaps[i].flags);
    }

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, NULL);
    VkQueueFamilyProperties qps[8];
    if (qn > 8) qn = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qps);
    printf("[stage1a] Queue families (%u):\n", qn);
    for (uint32_t i = 0; i < qn; i++) {
        printf("    qf[%u]: flags=0x%x count=%u\n", i, qps[i].queueFlags, qps[i].queueCount);
    }

    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13 };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12 };
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    printf("[stage1a] Key features: int64=%u bda=%u descIdx=%u dynRender=%u sync2=%u scalar=%u\n",
           f2.features.shaderInt64, f12.bufferDeviceAddress, f12.descriptorIndexing,
           f13.dynamicRendering, f13.synchronization2, f12.scalarBlockLayout);

    uint32_t ext_n = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &ext_n, NULL);
    printf("[stage1a] Device extensions count: %u\n", ext_n);

    int pass = (props.vendorID == 0x4c54 && props.deviceID == 0x5006 && ext_n >= 90 &&
                f2.features.shaderInt64 && f12.bufferDeviceAddress);
    printf("[stage1a] *** RESULT: %s ***\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 3;
}
