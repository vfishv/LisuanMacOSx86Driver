/*
 * kuda_vk.c - KUDA Driver API runtime over Vulkan 1.1 Compute.
 *
 * Features:
 *   - Runs cleanly on Lisuan 7G100 (macOS ls-vk-bridge / Linux libvulkan_gf.so),
 *     AMD Radeon RX 6600 (MoltenVK), and any Vulkan 1.1 compute GPU.
 *   - DEVICE_LOCAL VRAM allocations with automatic staging transfers.
 *   - KUstream batched command-buffer recording with compute memory barriers
 *     (eliminates per-kernel submit/fence round-trip overhead).
 *   - Per-(kernel, blockDim) VkPipeline cache via specialization constants.
 *   - Automatic 64-byte dummy SSBO + u_null_mask bit setting for NULL pointers.
 */
#include "kuda_vk.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "kfatbin.h"
#include "vk_kuda_image.h"

#define MAX_ALLOCS      512
#define MAX_PIPE_CACHE  8
#define STREAM_MAX_OPS  512

struct vk_alloc {
    int            used;
    KUdeviceptr    va_base;
    size_t         size;
    VkBuffer       buf;
    VkDeviceMemory mem;
    int            host_visible;
};

struct vk_pipe_entry {
    uint32_t   bx, by, bz;
    VkPipeline pipeline;
};

struct kuda_vk_function {
    struct kuda_vk_module *mod;
    struct vk_kuda_kernel  rec;
    const uint8_t         *spv_ptr;
    VkShaderModule         shader;
    VkDescriptorSetLayout  ds_layout;
    VkPipelineLayout       pipe_layout;
    struct vk_pipe_entry   pipes[MAX_PIPE_CACHE];
    int                    npipes;
};

struct kuda_vk_module {
    uint8_t                 *kvk_copy;
    size_t                   kvk_size;
    uint32_t                 nfuncs;
    struct kuda_vk_function *funcs;
};

struct kuda_vk_stream {
    VkCommandPool    cmd_pool;
    VkCommandBuffer  cmd_buf;
    VkDescriptorPool desc_pool;
    VkFence          fence;
    int              recording;
    uint32_t         pending_ops;
};

static struct {
    int                               inited;
    VkInstance                        inst;
    VkPhysicalDevice                  phys;
    VkDevice                          dev;
    VkQueue                           queue;
    uint32_t                          qfam;
    VkCommandPool                     cmd_pool;
    VkCommandBuffer                   copy_cb;
    VkFence                           copy_fence;
    VkCommandBuffer                   pipe_cb[2];
    VkFence                           pipe_fence[2];
    VkDescriptorPool                  desc_pool;
    VkPipelineCache                   pipe_cache;
    char                              pipe_cache_path[256];
    int                               pipe_cache_dirty;
    int                               use_push_desc;
    PFN_vkCmdPushDescriptorSetKHR     pfn_push_desc;
    VkPhysicalDeviceProperties        props;
    VkPhysicalDeviceMemoryProperties  mem_props;
    VkPhysicalDeviceSubgroupProperties sub_props;
    VkBuffer                          dummy_buf;
    VkDeviceMemory                    dummy_mem;
    VkBuffer                          stg_up_buf;
    VkDeviceMemory                    stg_up_mem;
    void                             *stg_up_ptr;
    size_t                            stg_up_size;
    VkBuffer                          stg_dn_buf;
    VkDeviceMemory                    stg_dn_mem;
    void                             *stg_dn_ptr;
    size_t                            stg_dn_size;
    struct vk_alloc                   allocs[MAX_ALLOCS];
    uint64_t                          next_va;
} g_vk;

static int stristr_match(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0) return 1;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int find_mem_type_ex(uint32_t type_bits, VkMemoryPropertyFlags req,
                            VkMemoryPropertyFlags forbid)
{
    for (uint32_t i = 0; i < g_vk.mem_props.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = g_vk.mem_props.memoryTypes[i].propertyFlags;
        if ((type_bits & (1u << i)) &&
            (f & req) == req &&
            (f & forbid) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int create_vk_buffer_ex(size_t size, VkBufferUsageFlags usage,
                               VkMemoryPropertyFlags req_flags,
                               VkMemoryPropertyFlags forbid_flags,
                               VkBuffer *out_buf, VkDeviceMemory *out_mem)
{
    VkBufferCreateInfo bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size ? size : 64;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_vk.dev, &bci, NULL, out_buf) != VK_SUCCESS)
        return -1;

    VkMemoryRequirements mr = {0};
    vkGetBufferMemoryRequirements(g_vk.dev, *out_buf, &mr);
    int mt = find_mem_type_ex(mr.memoryTypeBits, req_flags, forbid_flags);
    if (mt < 0) {
        vkDestroyBuffer(g_vk.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return -1;
    }

    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = (uint32_t)mt;
    if (vkAllocateMemory(g_vk.dev, &mai, NULL, out_mem) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return -1;
    }
    if (vkBindBufferMemory(g_vk.dev, *out_buf, *out_mem, 0) != VK_SUCCESS) {
        vkFreeMemory(g_vk.dev, *out_mem, NULL);
        vkDestroyBuffer(g_vk.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        *out_mem = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static int create_vk_buffer(size_t size, VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags req_flags,
                            VkBuffer *out_buf, VkDeviceMemory *out_mem)
{
    return create_vk_buffer_ex(size, usage, req_flags, 0, out_buf, out_mem);
}

static int submit_copy_async(int slot, VkBuffer src, VkDeviceSize src_off,
                             VkBuffer dst, VkDeviceSize dst_off,
                             VkDeviceSize size)
{
    vkResetCommandBuffer(g_vk.pipe_cb[slot], 0);
    vkResetFences(g_vk.dev, 1, &g_vk.pipe_fence[slot]);

    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(g_vk.pipe_cb[slot], &bi) != VK_SUCCESS) return -1;

    VkBufferCopy region = { src_off, dst_off, size };
    vkCmdCopyBuffer(g_vk.pipe_cb[slot], src, dst, 1, &region);
    if (vkEndCommandBuffer(g_vk.pipe_cb[slot]) != VK_SUCCESS) return -1;

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vk.pipe_cb[slot];
    return vkQueueSubmit(g_vk.queue, 1, &si, g_vk.pipe_fence[slot]) == VK_SUCCESS ? 0 : -1;
}

static int wait_copy_slot(int slot)
{
    return vkWaitForFences(g_vk.dev, 1, &g_vk.pipe_fence[slot], VK_TRUE, 10000000000ULL)
           == VK_SUCCESS ? 0 : -1;
}

#define STAGING_PIPE_CHUNK  (8u * 1024u * 1024u)
#define STAGING_PIPE_TOTAL  (16u * 1024u * 1024u) /* 2 x 8 MiB ping-pong slots */
#define STAGING_MAX_CHUNK   (64u * 1024u * 1024u) /* single-shot cap for Lisuan 0x4c54 */

static int ensure_staging_up(size_t need)
{
    if (need > STAGING_MAX_CHUNK) need = STAGING_MAX_CHUNK;
    if (g_vk.stg_up_buf && g_vk.stg_up_size >= need) return 0;
    if (g_vk.stg_up_ptr) { vkUnmapMemory(g_vk.dev, g_vk.stg_up_mem); g_vk.stg_up_ptr = NULL; }
    if (g_vk.stg_up_buf) { vkDestroyBuffer(g_vk.dev, g_vk.stg_up_buf, NULL); g_vk.stg_up_buf = VK_NULL_HANDLE; }
    if (g_vk.stg_up_mem) { vkFreeMemory(g_vk.dev, g_vk.stg_up_mem, NULL); g_vk.stg_up_mem = VK_NULL_HANDLE; }
    g_vk.stg_up_size = 0;

    size_t alloc_sz = need < (4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : need;
    if (alloc_sz > STAGING_MAX_CHUNK) alloc_sz = STAGING_MAX_CHUNK;

    if (create_vk_buffer_ex(alloc_sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            &g_vk.stg_up_buf, &g_vk.stg_up_mem) != 0 &&
        create_vk_buffer(alloc_sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         &g_vk.stg_up_buf, &g_vk.stg_up_mem) != 0)
        return -1;

    if (vkMapMemory(g_vk.dev, g_vk.stg_up_mem, 0, alloc_sz, 0, &g_vk.stg_up_ptr) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, g_vk.stg_up_buf, NULL);
        vkFreeMemory(g_vk.dev, g_vk.stg_up_mem, NULL);
        g_vk.stg_up_buf = VK_NULL_HANDLE;
        g_vk.stg_up_mem = VK_NULL_HANDLE;
        return -1;
    }
    g_vk.stg_up_size = alloc_sz;
    return 0;
}

static int ensure_staging_dn(size_t need)
{
    if (need > STAGING_MAX_CHUNK) need = STAGING_MAX_CHUNK;
    if (g_vk.stg_dn_buf && g_vk.stg_dn_size >= need) return 0;
    if (g_vk.stg_dn_ptr) { vkUnmapMemory(g_vk.dev, g_vk.stg_dn_mem); g_vk.stg_dn_ptr = NULL; }
    if (g_vk.stg_dn_buf) { vkDestroyBuffer(g_vk.dev, g_vk.stg_dn_buf, NULL); g_vk.stg_dn_buf = VK_NULL_HANDLE; }
    if (g_vk.stg_dn_mem) { vkFreeMemory(g_vk.dev, g_vk.stg_dn_mem, NULL); g_vk.stg_dn_mem = VK_NULL_HANDLE; }
    g_vk.stg_dn_size = 0;

    size_t alloc_sz = need < (4u * 1024u * 1024u) ? (4u * 1024u * 1024u) : need;
    if (alloc_sz > STAGING_MAX_CHUNK) alloc_sz = STAGING_MAX_CHUNK;

    if (create_vk_buffer_ex(alloc_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            &g_vk.stg_dn_buf, &g_vk.stg_dn_mem) != 0 &&
        create_vk_buffer_ex(alloc_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            &g_vk.stg_dn_buf, &g_vk.stg_dn_mem) != 0 &&
        create_vk_buffer(alloc_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         &g_vk.stg_dn_buf, &g_vk.stg_dn_mem) != 0)
        return -1;

    if (vkMapMemory(g_vk.dev, g_vk.stg_dn_mem, 0, alloc_sz, 0, &g_vk.stg_dn_ptr) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk.dev, g_vk.stg_dn_buf, NULL);
        vkFreeMemory(g_vk.dev, g_vk.stg_dn_mem, NULL);
        g_vk.stg_dn_buf = VK_NULL_HANDLE;
        g_vk.stg_dn_mem = VK_NULL_HANDLE;
        return -1;
    }
    g_vk.stg_dn_size = alloc_sz;
    return 0;
}

KUresult kuInit(unsigned int flags)
{
    (void)flags;
    if (g_vk.inited) return KUDA_SUCCESS;
    memset(&g_vk, 0, sizeof g_vk);
    g_vk.next_va = 0x10000000ULL;

    uint32_t ext_n = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &ext_n, NULL);
    int has_portability_enum = 0;
    if (ext_n > 0) {
        VkExtensionProperties *exts = (VkExtensionProperties *)calloc(ext_n, sizeof(*exts));
        vkEnumerateInstanceExtensionProperties(NULL, &ext_n, exts);
        for (uint32_t i = 0; i < ext_n; i++) {
            if (!strcmp(exts[i].extensionName, "VK_KHR_portability_enumeration"))
                has_portability_enum = 1;
        }
        free(exts);
    }

    uint32_t inst_ver = VK_API_VERSION_1_1;
#ifdef VK_API_VERSION_1_3
    {
        uint32_t loader_ver = 0;
        if (vkEnumerateInstanceVersion(&loader_ver) == VK_SUCCESS &&
            loader_ver >= VK_API_VERSION_1_3)
            inst_ver = VK_API_VERSION_1_3;
    }
#endif

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "kuda-vk";
    app.apiVersion = inst_ver;

    const char *inst_exts[1] = { "VK_KHR_portability_enumeration" };
    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
#ifdef VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
    if (has_portability_enum) {
        ici.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        ici.enabledExtensionCount = 1;
        ici.ppEnabledExtensionNames = inst_exts;
    }
#else
    (void)has_portability_enum;
    (void)inst_exts;
#endif
    if (vkCreateInstance(&ici, NULL, &g_vk.inst) != VK_SUCCESS)
        return KUDA_ERROR_NO_DEVICE;

    uint32_t dev_n = 0;
    vkEnumeratePhysicalDevices(g_vk.inst, &dev_n, NULL);
    if (dev_n == 0) {
        vkDestroyInstance(g_vk.inst, NULL);
        return KUDA_ERROR_NO_DEVICE;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)calloc(dev_n, sizeof(*devs));
    vkEnumeratePhysicalDevices(g_vk.inst, &dev_n, devs);

    const char *want = getenv("KUDA_VK_DEVICE");
    int chosen = -1;
    if (want && want[0]) {
        char *end = NULL;
        long idx = strtol(want, &end, 10);
        if (end && *end == '\0' && idx >= 0 && (uint32_t)idx < dev_n) {
            chosen = (int)idx;
        } else {
            for (uint32_t i = 0; i < dev_n; i++) {
                VkPhysicalDeviceProperties p = {0};
                vkGetPhysicalDeviceProperties(devs[i], &p);
                if (stristr_match(p.deviceName, want)) { chosen = (int)i; break; }
            }
        }
    }
    if (chosen < 0) chosen = 0;
    g_vk.phys = devs[chosen];
    free(devs);

    VkPhysicalDeviceProperties2 p2 = {0};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    g_vk.sub_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    p2.pNext = &g_vk.sub_props;
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    g_vk.props = p2.properties;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &g_vk.mem_props);

    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &qn, NULL);
    VkQueueFamilyProperties *qprops = (VkQueueFamilyProperties *)calloc(qn, sizeof(*qprops));
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &qn, qprops);
    int qfam = -1;
    for (uint32_t i = 0; i < qn; i++) {
        if (qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfam = (int)i; break; }
    }
    free(qprops);
    if (qfam < 0) {
        vkDestroyInstance(g_vk.inst, NULL);
        return KUDA_ERROR_NO_DEVICE;
    }
    g_vk.qfam = (uint32_t)qfam;

    uint32_t dext_n = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &dext_n, NULL);
    int has_portability_subset = 0;
    int has_push_desc = 0;
    if (dext_n > 0) {
        VkExtensionProperties *dexts = (VkExtensionProperties *)calloc(dext_n, sizeof(*dexts));
        vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &dext_n, dexts);
        for (uint32_t i = 0; i < dext_n; i++) {
            if (!strcmp(dexts[i].extensionName, "VK_KHR_portability_subset"))
                has_portability_subset = 1;
            if (!strcmp(dexts[i].extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME))
                has_push_desc = 1;
        }
        free(dexts);
    }
    /* On Lisuan 7G100 (0x4c54), pre-allocated DescriptorPool is ~6 us faster on tiny
     * dispatches than vkCmdPushDescriptorSetKHR; keep push_descriptor opt-in via env. */
    if (g_vk.props.vendorID == 0x4c54 && !getenv("KUDA_VK_PUSH_DESC")) has_push_desc = 0;
    if (getenv("KUDA_VK_NO_PUSH_DESC")) has_push_desc = 0;

    /* Query & enable Vulkan 1.1/1.2/1.3 compute features if the physical device supports them */
#ifdef VK_API_VERSION_1_3
    VkPhysicalDeviceVulkan13Features f13_sup = {0}, f13_en = {0};
#endif
    VkPhysicalDeviceVulkan12Features f12_sup = {0}, f12_en = {0};
    VkPhysicalDeviceVulkan11Features f11_sup = {0}, f11_en = {0};
    VkPhysicalDeviceFeatures2 f2_sup = {0}, f2_en = {0};
    void *dci_pnext = NULL;

    if (g_vk.props.apiVersion >= VK_API_VERSION_1_2) {
        f2_sup.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f11_sup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        f12_sup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        f2_sup.pNext  = &f11_sup;
        f11_sup.pNext = &f12_sup;
#ifdef VK_API_VERSION_1_3
        if (g_vk.props.apiVersion >= VK_API_VERSION_1_3) {
            f13_sup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            f12_sup.pNext = &f13_sup;
        }
#endif
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2_sup);

        f2_en.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f11_en.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        f12_en.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        f11_en.storageBuffer16BitAccess = f11_sup.storageBuffer16BitAccess;
        f12_en.shaderFloat16            = f12_sup.shaderFloat16;
        f12_en.shaderInt8               = f12_sup.shaderInt8;
        f12_en.storageBuffer8BitAccess  = f12_sup.storageBuffer8BitAccess;
        f2_en.pNext  = &f11_en;
        f11_en.pNext = &f12_en;
#ifdef VK_API_VERSION_1_3
        if (g_vk.props.apiVersion >= VK_API_VERSION_1_3) {
            f13_en.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            f13_en.shaderIntegerDotProduct = f13_sup.shaderIntegerDotProduct;
            f12_en.pNext = &f13_en;
        }
#endif
        dci_pnext = &f2_en;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {0};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = g_vk.qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char *dev_exts[4];
    uint32_t ndev_exts = 0;
    if (has_portability_subset) dev_exts[ndev_exts++] = "VK_KHR_portability_subset";
    if (has_push_desc)          dev_exts[ndev_exts++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;

    VkDeviceCreateInfo dci = {0};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = dci_pnext;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = ndev_exts;
    dci.ppEnabledExtensionNames = ndev_exts ? dev_exts : NULL;
    if (vkCreateDevice(g_vk.phys, &dci, NULL, &g_vk.dev) != VK_SUCCESS) {
        /* Fallback without pNext feature chain if driver rejects optional VK1.3 features */
        dci.pNext = NULL;
        if (vkCreateDevice(g_vk.phys, &dci, NULL, &g_vk.dev) != VK_SUCCESS) {
            vkDestroyInstance(g_vk.inst, NULL);
            return KUDA_ERROR_NO_DEVICE;
        }
    }
    if (has_push_desc) {
        g_vk.pfn_push_desc = (PFN_vkCmdPushDescriptorSetKHR)
            vkGetDeviceProcAddr(g_vk.dev, "vkCmdPushDescriptorSetKHR");
        if (g_vk.pfn_push_desc) g_vk.use_push_desc = 1;
    }
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);

    VkCommandPoolCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = g_vk.qfam;
    if (vkCreateCommandPool(g_vk.dev, &cpci, NULL, &g_vk.cmd_pool) != VK_SUCCESS)
        return KUDA_ERROR_NO_DEVICE;

    {
        VkCommandBufferAllocateInfo cbai = {0};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = g_vk.cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(g_vk.dev, &cbai, &g_vk.copy_cb) != VK_SUCCESS)
            return KUDA_ERROR_NO_DEVICE;
        cbai.commandBufferCount = 2;
        if (vkAllocateCommandBuffers(g_vk.dev, &cbai, g_vk.pipe_cb) != VK_SUCCESS)
            return KUDA_ERROR_NO_DEVICE;
        VkFenceCreateInfo fci = {0};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (vkCreateFence(g_vk.dev, &fci, NULL, &g_vk.copy_fence) != VK_SUCCESS)
            return KUDA_ERROR_NO_DEVICE;
        for (int s = 0; s < 2; s++) {
            if (vkCreateFence(g_vk.dev, &fci, NULL, &g_vk.pipe_fence[s]) != VK_SUCCESS)
                return KUDA_ERROR_NO_DEVICE;
        }
    }

    /* Optional disk-backed VkPipelineCache (speeds up cold start shader compile) */
    if (!getenv("KUDA_VK_NO_PIPE_CACHE")) {
        snprintf(g_vk.pipe_cache_path, sizeof g_vk.pipe_cache_path,
                 "/tmp/kuda_vk_pc_%04x_%04x_%02x%02x%02x%02x.bin",
                 g_vk.props.vendorID, g_vk.props.deviceID,
                 g_vk.props.pipelineCacheUUID[0], g_vk.props.pipelineCacheUUID[1],
                 g_vk.props.pipelineCacheUUID[2], g_vk.props.pipelineCacheUUID[3]);
        uint8_t *blob = NULL;
        size_t blob_sz = 0;
        FILE *fp = fopen(g_vk.pipe_cache_path, "rb");
        if (fp) {
            if (fseek(fp, 0, SEEK_END) == 0) {
                long sz = ftell(fp);
                if (sz > 0 && sz <= (16L << 20) && fseek(fp, 0, SEEK_SET) == 0) {
                    blob = (uint8_t *)malloc((size_t)sz);
                    if (blob && fread(blob, 1, (size_t)sz, fp) == (size_t)sz)
                        blob_sz = (size_t)sz;
                    else { free(blob); blob = NULL; }
                }
            }
            fclose(fp);
        }
        VkPipelineCacheCreateInfo pcci = {0};
        pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        pcci.initialDataSize = blob_sz;
        pcci.pInitialData = blob;
        if (vkCreatePipelineCache(g_vk.dev, &pcci, NULL, &g_vk.pipe_cache) != VK_SUCCESS)
            g_vk.pipe_cache = VK_NULL_HANDLE;
        free(blob);
    }

    VkDescriptorPoolSize pool_sz = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024 };
    VkDescriptorPoolCreateInfo dpci = {0};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpci.maxSets = 256;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &pool_sz;
    if (vkCreateDescriptorPool(g_vk.dev, &dpci, NULL, &g_vk.desc_pool) != VK_SUCCESS)
        return KUDA_ERROR_NO_DEVICE;

    if (create_vk_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         &g_vk.dummy_buf, &g_vk.dummy_mem) != 0) {
        create_vk_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                         &g_vk.dummy_buf, &g_vk.dummy_mem);
    }

    g_vk.inited = 1;
    return KUDA_SUCCESS;
}

void kuShutdown(void)
{
    if (!g_vk.inited) return;
    vkDeviceWaitIdle(g_vk.dev);
    for (int i = 0; i < MAX_ALLOCS; i++) {
        if (g_vk.allocs[i].used) {
            vkDestroyBuffer(g_vk.dev, g_vk.allocs[i].buf, NULL);
            vkFreeMemory(g_vk.dev, g_vk.allocs[i].mem, NULL);
            g_vk.allocs[i].used = 0;
        }
    }
    if (g_vk.pipe_cache) {
        if (g_vk.pipe_cache_dirty && g_vk.pipe_cache_path[0]) {
            size_t sz = 0;
            if (vkGetPipelineCacheData(g_vk.dev, g_vk.pipe_cache, &sz, NULL) == VK_SUCCESS &&
                sz > 0 && sz <= (16u << 20)) {
                uint8_t *blob = (uint8_t *)malloc(sz);
                if (blob &&
                    vkGetPipelineCacheData(g_vk.dev, g_vk.pipe_cache, &sz, blob) == VK_SUCCESS) {
                    char tmp_path[280];
                    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", g_vk.pipe_cache_path);
                    FILE *fp = fopen(tmp_path, "wb");
                    if (fp) {
                        if (fwrite(blob, 1, sz, fp) == sz) {
                            fclose(fp);
                            rename(tmp_path, g_vk.pipe_cache_path);
                        } else {
                            fclose(fp);
                            remove(tmp_path);
                        }
                    }
                }
                free(blob);
            }
        }
        vkDestroyPipelineCache(g_vk.dev, g_vk.pipe_cache, NULL);
    }
    if (g_vk.stg_up_ptr) vkUnmapMemory(g_vk.dev, g_vk.stg_up_mem);
    if (g_vk.stg_up_buf) vkDestroyBuffer(g_vk.dev, g_vk.stg_up_buf, NULL);
    if (g_vk.stg_up_mem) vkFreeMemory(g_vk.dev, g_vk.stg_up_mem, NULL);
    if (g_vk.stg_dn_ptr) vkUnmapMemory(g_vk.dev, g_vk.stg_dn_mem);
    if (g_vk.stg_dn_buf) vkDestroyBuffer(g_vk.dev, g_vk.stg_dn_buf, NULL);
    if (g_vk.stg_dn_mem) vkFreeMemory(g_vk.dev, g_vk.stg_dn_mem, NULL);
    if (g_vk.copy_fence) vkDestroyFence(g_vk.dev, g_vk.copy_fence, NULL);
    for (int s = 0; s < 2; s++)
        if (g_vk.pipe_fence[s]) vkDestroyFence(g_vk.dev, g_vk.pipe_fence[s], NULL);
    if (g_vk.dummy_buf) vkDestroyBuffer(g_vk.dev, g_vk.dummy_buf, NULL);
    if (g_vk.dummy_mem) vkFreeMemory(g_vk.dev, g_vk.dummy_mem, NULL);
    if (g_vk.desc_pool) vkDestroyDescriptorPool(g_vk.dev, g_vk.desc_pool, NULL);
    if (g_vk.cmd_pool)  vkDestroyCommandPool(g_vk.dev, g_vk.cmd_pool, NULL);
    vkDestroyDevice(g_vk.dev, NULL);
    vkDestroyInstance(g_vk.inst, NULL);
    memset(&g_vk, 0, sizeof g_vk);
}

KUresult kuDeviceGetName(char *name, int len)
{
    if (!g_vk.inited || !name || len <= 0) return KUDA_ERROR_INVALID_VALUE;
    snprintf(name, (size_t)len, "%s", g_vk.props.deviceName);
    return KUDA_SUCCESS;
}

KUresult kuDeviceTotalMem(size_t *bytes)
{
    if (!g_vk.inited || !bytes) return KUDA_ERROR_INVALID_VALUE;
    uint64_t vram = 0;
    for (uint32_t i = 0; i < g_vk.mem_props.memoryHeapCount; i++) {
        if (g_vk.mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            vram += g_vk.mem_props.memoryHeaps[i].size;
    }
    if (vram == 0) {
        for (uint32_t i = 0; i < g_vk.mem_props.memoryHeapCount; i++) {
            if (g_vk.mem_props.memoryHeaps[i].size > vram)
                vram = g_vk.mem_props.memoryHeaps[i].size;
        }
    }
    *bytes = (vram > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)vram;
    return KUDA_SUCCESS;
}

KUresult kuDeviceGetLimits(struct kuda_vk_limits *out)
{
    if (!g_vk.inited || !out) return KUDA_ERROR_INVALID_VALUE;
    out->vendor_id = g_vk.props.vendorID;
    out->device_id = g_vk.props.deviceID;
    out->subgroup_size = g_vk.sub_props.subgroupSize ? g_vk.sub_props.subgroupSize : 32u;
    out->max_threads_per_block = g_vk.props.limits.maxComputeWorkGroupInvocations;
    for (int i = 0; i < 3; i++) {
        out->max_block_dim[i] = g_vk.props.limits.maxComputeWorkGroupSize[i];
        out->max_grid_dim[i]  = g_vk.props.limits.maxComputeWorkGroupCount[i];
    }
    out->max_shared_mem_per_block = g_vk.props.limits.maxComputeSharedMemorySize;
    out->is_discrete = (g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 1 : 0;
    return KUDA_SUCCESS;
}

void kuDevicePrintInfo(void)
{
    if (!g_vk.inited) return;
    uint64_t vram = 0;
    for (uint32_t i = 0; i < g_vk.mem_props.memoryHeapCount; i++) {
        if (g_vk.mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            vram += g_vk.mem_props.memoryHeaps[i].size;
    }
    printf("[kuda-vk] Device: %s (Vulkan %u.%u.%u, VRAM=%.1f MiB)\n",
           g_vk.props.deviceName,
           VK_API_VERSION_MAJOR(g_vk.props.apiVersion),
           VK_API_VERSION_MINOR(g_vk.props.apiVersion),
           VK_API_VERSION_PATCH(g_vk.props.apiVersion),
           (double)vram / (1024.0 * 1024.0));
    printf("[kuda-vk] Subgroup: size=%u, shuffle=%d, shuffle_rel=%d, pushDesc=%d, maxPushConst=%u B\n",
           g_vk.sub_props.subgroupSize,
           (g_vk.sub_props.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_BIT) ? 1 : 0,
           (g_vk.sub_props.supportedOperations & VK_SUBGROUP_FEATURE_SHUFFLE_RELATIVE_BIT) ? 1 : 0,
           g_vk.use_push_desc,
           g_vk.props.limits.maxPushConstantsSize);
}

static struct vk_alloc *find_alloc(KUdeviceptr ptr, size_t *out_off)
{
    for (int i = 0; i < MAX_ALLOCS; i++) {
        if (g_vk.allocs[i].used &&
            ptr >= g_vk.allocs[i].va_base &&
            ptr <  g_vk.allocs[i].va_base + g_vk.allocs[i].size) {
            if (out_off) *out_off = (size_t)(ptr - g_vk.allocs[i].va_base);
            return &g_vk.allocs[i];
        }
    }
    return NULL;
}

KUresult kuMemAlloc(KUdeviceptr *dptr, size_t bytesize)
{
    if (!g_vk.inited || !dptr) return KUDA_ERROR_INVALID_VALUE;
    if (bytesize == 0) bytesize = 64;
    int slot = -1;
    for (int i = 0; i < MAX_ALLOCS; i++) {
        if (!g_vk.allocs[i].used) { slot = i; break; }
    }
    if (slot < 0) return KUDA_ERROR_OUT_OF_MEMORY;

    VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    int host_vis = 0;

    /* Prefer pure DEVICE_LOCAL (dedicated GDDR6 VRAM, excluding small BAR1
     * apertures or slow host-visible pools), just like real cudaMalloc.
     * Fall back to DEVICE_LOCAL|HOST_VISIBLE (unified iGPUs) then HOST_VISIBLE. */
    if (create_vk_buffer_ex(bytesize, usage,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                            &buf, &mem) == 0) {
        host_vis = 0;
    } else if (create_vk_buffer(bytesize, usage,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                &buf, &mem) == 0) {
        host_vis = 1;
    } else if (create_vk_buffer(bytesize, usage,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                &buf, &mem) == 0) {
        host_vis = 0;
    } else if (create_vk_buffer(bytesize, usage,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                &buf, &mem) == 0) {
        host_vis = 1;
    } else {
        return KUDA_ERROR_OUT_OF_MEMORY;
    }

    uint64_t va = g_vk.next_va;
    g_vk.next_va += ((bytesize + 65535ULL) & ~65535ULL) + 65536ULL;

    g_vk.allocs[slot].used = 1;
    g_vk.allocs[slot].va_base = va;
    g_vk.allocs[slot].size = bytesize;
    g_vk.allocs[slot].buf = buf;
    g_vk.allocs[slot].mem = mem;
    g_vk.allocs[slot].host_visible = host_vis;
    *dptr = va;
    return KUDA_SUCCESS;
}

KUresult kuMemFree(KUdeviceptr dptr)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    if (dptr == 0) return KUDA_SUCCESS;
    size_t off = 0;
    struct vk_alloc *a = find_alloc(dptr, &off);
    if (!a || off != 0) return KUDA_ERROR_INVALID_VALUE;
    vkDestroyBuffer(g_vk.dev, a->buf, NULL);
    vkFreeMemory(g_vk.dev, a->mem, NULL);
    a->used = 0;
    return KUDA_SUCCESS;
}

KUresult kuMemsetD8(KUdeviceptr dst, unsigned char value, size_t bytesize)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    size_t off = 0;
    struct vk_alloc *a = find_alloc(dst, &off);
    if (!a || off + bytesize > a->size) return KUDA_ERROR_INVALID_VALUE;
    if (bytesize == 0) return KUDA_SUCCESS;
    uint8_t *tmp = (uint8_t *)malloc(bytesize);
    if (!tmp) return KUDA_ERROR_OUT_OF_MEMORY;
    memset(tmp, value, bytesize);
    KUresult r = kuMemcpyHtoD(dst, tmp, bytesize);
    free(tmp);
    return r;
}

KUresult kuMemsetD32(KUdeviceptr dst, unsigned int value, size_t count)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    if ((dst & 3ULL) != 0 || count > SIZE_MAX / 4u) return KUDA_ERROR_INVALID_VALUE;
    size_t bytesize = count * 4u;
    size_t off = 0;
    struct vk_alloc *a = find_alloc(dst, &off);
    if (!a || (off & 3u) != 0 || off + bytesize > a->size) return KUDA_ERROR_INVALID_VALUE;
    if (count == 0) return KUDA_SUCCESS;

    if (a->host_visible) {
        void *p = NULL;
        if (vkMapMemory(g_vk.dev, a->mem, off, bytesize, 0, &p) != VK_SUCCESS)
            return KUDA_ERROR_OUT_OF_MEMORY;
        uint32_t *w = (uint32_t *)p;
        for (size_t i = 0; i < count; i++) w[i] = (uint32_t)value;
        vkUnmapMemory(g_vk.dev, a->mem);
        return KUDA_SUCCESS;
    }

    vkResetCommandBuffer(g_vk.copy_cb, 0);
    vkResetFences(g_vk.dev, 1, &g_vk.copy_fence);

    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(g_vk.copy_cb, &bi) != VK_SUCCESS)
        return KUDA_ERROR_LAUNCH_FAILED;
    vkCmdFillBuffer(g_vk.copy_cb, a->buf, off, bytesize, (uint32_t)value);
    if (vkEndCommandBuffer(g_vk.copy_cb) != VK_SUCCESS)
        return KUDA_ERROR_LAUNCH_FAILED;

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vk.copy_cb;
    VkResult vr = vkQueueSubmit(g_vk.queue, 1, &si, g_vk.copy_fence);
    if (vr == VK_SUCCESS)
        vr = vkWaitForFences(g_vk.dev, 1, &g_vk.copy_fence, VK_TRUE, 10000000000ULL);
    return vr == VK_SUCCESS ? KUDA_SUCCESS : KUDA_ERROR_LAUNCH_FAILED;
}

KUresult kuMemcpyHtoD(KUdeviceptr dst, const void *src, size_t bytesize)
{
    if (!g_vk.inited || !src) return KUDA_ERROR_INVALID_VALUE;
    if (bytesize == 0) return KUDA_SUCCESS;
    size_t off = 0;
    struct vk_alloc *a = find_alloc(dst, &off);
    if (!a || off + bytesize > a->size) return KUDA_ERROR_INVALID_VALUE;

    if (a->host_visible) {
        void *p = NULL;
        if (vkMapMemory(g_vk.dev, a->mem, off, bytesize, 0, &p) != VK_SUCCESS)
            return KUDA_ERROR_OUT_OF_MEMORY;
        memcpy(p, src, bytesize);
        vkUnmapMemory(g_vk.dev, a->mem);
        return KUDA_SUCCESS;
    }

    /* On Lisuan 0x4c54, single large DMA avoids per-chunk Ring0 submit overhead (7.7 vs 6.1 GB/s).
     * On other GPUs (e.g. AMD MoltenVK), 8 MiB ping-pong overlaps CPU memcpy (+33..42%). */
    if (g_vk.props.vendorID == 0x4c54 || bytesize <= STAGING_PIPE_CHUNK) {
        if (ensure_staging_up(bytesize) != 0)
            return KUDA_ERROR_OUT_OF_MEMORY;
        const uint8_t *s = (const uint8_t *)src;
        size_t done = 0;
        while (done < bytesize) {
            size_t chunk = bytesize - done;
            if (chunk > g_vk.stg_up_size) chunk = g_vk.stg_up_size;
            memcpy(g_vk.stg_up_ptr, s + done, chunk);
            if (submit_copy_async(0, g_vk.stg_up_buf, 0, a->buf, off + done, chunk) != 0 ||
                wait_copy_slot(0) != 0)
                return KUDA_ERROR_LAUNCH_FAILED;
            done += chunk;
        }
        return KUDA_SUCCESS;
    }

    /* Double-buffered ping-pong H2D pipeline: overlap CPU memcpy with GPU PCIe DMA */
    if (ensure_staging_up(STAGING_PIPE_TOTAL) != 0)
        return KUDA_ERROR_OUT_OF_MEMORY;

    const uint8_t *s = (const uint8_t *)src;
    uint8_t *stg = (uint8_t *)g_vk.stg_up_ptr;
    int busy[2] = { 0, 0 };
    int slot = 0;
    size_t done = 0;
    while (done < bytesize) {
        size_t chunk = bytesize - done;
        if (chunk > STAGING_PIPE_CHUNK) chunk = STAGING_PIPE_CHUNK;
        if (busy[slot]) {
            if (wait_copy_slot(slot) != 0) return KUDA_ERROR_LAUNCH_FAILED;
            busy[slot] = 0;
        }
        size_t slot_off = (size_t)slot * STAGING_PIPE_CHUNK;
        memcpy(stg + slot_off, s + done, chunk);
        if (submit_copy_async(slot, g_vk.stg_up_buf, slot_off, a->buf, off + done, chunk) != 0)
            return KUDA_ERROR_LAUNCH_FAILED;
        busy[slot] = 1;
        done += chunk;
        slot ^= 1;
    }
    for (int k = 0; k < 2; k++) {
        if (busy[k] && wait_copy_slot(k) != 0) return KUDA_ERROR_LAUNCH_FAILED;
    }
    return KUDA_SUCCESS;
}

KUresult kuMemcpyDtoH(void *dst, KUdeviceptr src, size_t bytesize)
{
    if (!g_vk.inited || !dst) return KUDA_ERROR_INVALID_VALUE;
    if (bytesize == 0) return KUDA_SUCCESS;
    size_t off = 0;
    struct vk_alloc *a = find_alloc(src, &off);
    if (!a || off + bytesize > a->size) return KUDA_ERROR_INVALID_VALUE;

    if (a->host_visible) {
        void *p = NULL;
        if (vkMapMemory(g_vk.dev, a->mem, off, bytesize, 0, &p) != VK_SUCCESS)
            return KUDA_ERROR_OUT_OF_MEMORY;
        memcpy(dst, p, bytesize);
        vkUnmapMemory(g_vk.dev, a->mem);
        return KUDA_SUCCESS;
    }

    if (g_vk.props.vendorID == 0x4c54 || bytesize <= STAGING_PIPE_CHUNK) {
        if (ensure_staging_dn(bytesize) != 0)
            return KUDA_ERROR_OUT_OF_MEMORY;
        uint8_t *d = (uint8_t *)dst;
        size_t done = 0;
        while (done < bytesize) {
            size_t chunk = bytesize - done;
            if (chunk > g_vk.stg_dn_size) chunk = g_vk.stg_dn_size;
            if (submit_copy_async(0, a->buf, off + done, g_vk.stg_dn_buf, 0, chunk) != 0 ||
                wait_copy_slot(0) != 0)
                return KUDA_ERROR_LAUNCH_FAILED;
            memcpy(d + done, g_vk.stg_dn_ptr, chunk);
            done += chunk;
        }
        return KUDA_SUCCESS;
    }

    /* Double-buffered ping-pong D2H pipeline: queue chunk N+1 DMA while CPU reads chunk N */
    if (ensure_staging_dn(STAGING_PIPE_TOTAL) != 0)
        return KUDA_ERROR_OUT_OF_MEMORY;

    uint8_t *d = (uint8_t *)dst;
    const uint8_t *stg = (const uint8_t *)g_vk.stg_dn_ptr;
    size_t first = bytesize < STAGING_PIPE_CHUNK ? bytesize : STAGING_PIPE_CHUNK;
    if (submit_copy_async(0, a->buf, off, g_vk.stg_dn_buf, 0, first) != 0)
        return KUDA_ERROR_LAUNCH_FAILED;

    size_t done = 0;
    int slot = 0;
    while (done < bytesize) {
        size_t chunk = bytesize - done;
        if (chunk > STAGING_PIPE_CHUNK) chunk = STAGING_PIPE_CHUNK;
        size_t next_off = done + chunk;
        int next_slot = slot ^ 1;
        if (next_off < bytesize) {
            size_t next_chunk = bytesize - next_off;
            if (next_chunk > STAGING_PIPE_CHUNK) next_chunk = STAGING_PIPE_CHUNK;
            if (submit_copy_async(next_slot, a->buf, off + next_off,
                                  g_vk.stg_dn_buf, (size_t)next_slot * STAGING_PIPE_CHUNK,
                                  next_chunk) != 0)
                return KUDA_ERROR_LAUNCH_FAILED;
        }
        if (wait_copy_slot(slot) != 0)
            return KUDA_ERROR_LAUNCH_FAILED;
        memcpy(d + done, stg + (size_t)slot * STAGING_PIPE_CHUNK, chunk);
        done = next_off;
        slot = next_slot;
    }
    return KUDA_SUCCESS;
}

KUresult kuMemcpyDtoD(KUdeviceptr dst, KUdeviceptr src, size_t bytesize)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    size_t dst_off = 0, src_off = 0;
    struct vk_alloc *da = find_alloc(dst, &dst_off);
    struct vk_alloc *sa = find_alloc(src, &src_off);
    if (!da || !sa || dst_off + bytesize > da->size || src_off + bytesize > sa->size)
        return KUDA_ERROR_INVALID_VALUE;
    if (bytesize == 0) return KUDA_SUCCESS;
    if (da == sa && src_off == dst_off) return KUDA_SUCCESS;

    /* Overlapping ranges inside the same buffer: bounce safely like memmove. */
    if (da == sa && src_off < dst_off + bytesize && dst_off < src_off + bytesize) {
        uint8_t *tmp = (uint8_t *)malloc(bytesize);
        if (!tmp) return KUDA_ERROR_OUT_OF_MEMORY;
        KUresult r = kuMemcpyDtoH(tmp, src, bytesize);
        if (r == KUDA_SUCCESS) r = kuMemcpyHtoD(dst, tmp, bytesize);
        free(tmp);
        return r;
    }

    if (submit_copy_async(0, sa->buf, src_off, da->buf, dst_off, bytesize) != 0 ||
        wait_copy_slot(0) != 0)
        return KUDA_ERROR_LAUNCH_FAILED;
    return KUDA_SUCCESS;
}

/* ---- KUstream batched command-buffer recording ---------------------------- */

KUresult kuStreamCreate(KUstream *pStream, unsigned int flags)
{
    (void)flags;
    if (!g_vk.inited || !pStream) return KUDA_ERROR_INVALID_VALUE;
    struct kuda_vk_stream *s = (struct kuda_vk_stream *)calloc(1, sizeof(*s));
    if (!s) return KUDA_ERROR_OUT_OF_MEMORY;

    VkCommandPoolCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = g_vk.qfam;
    if (vkCreateCommandPool(g_vk.dev, &cpci, NULL, &s->cmd_pool) != VK_SUCCESS) {
        free(s);
        return KUDA_ERROR_OUT_OF_MEMORY;
    }

    VkCommandBufferAllocateInfo cbai = {0};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = s->cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(g_vk.dev, &cbai, &s->cmd_buf) != VK_SUCCESS) {
        vkDestroyCommandPool(g_vk.dev, s->cmd_pool, NULL);
        free(s);
        return KUDA_ERROR_OUT_OF_MEMORY;
    }

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, STREAM_MAX_OPS * KMETA_MAX_SSBO };
    VkDescriptorPoolCreateInfo dpci = {0};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = STREAM_MAX_OPS;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(g_vk.dev, &dpci, NULL, &s->desc_pool) != VK_SUCCESS) {
        vkDestroyCommandPool(g_vk.dev, s->cmd_pool, NULL);
        free(s);
        return KUDA_ERROR_OUT_OF_MEMORY;
    }

    VkFenceCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(g_vk.dev, &fci, NULL, &s->fence) != VK_SUCCESS) {
        vkDestroyDescriptorPool(g_vk.dev, s->desc_pool, NULL);
        vkDestroyCommandPool(g_vk.dev, s->cmd_pool, NULL);
        free(s);
        return KUDA_ERROR_OUT_OF_MEMORY;
    }

    *pStream = s;
    return KUDA_SUCCESS;
}

KUresult kuStreamSynchronize(KUstream stream)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    if (!stream) return kuCtxSynchronize();
    if (!stream->recording || stream->pending_ops == 0) return KUDA_SUCCESS;

    vkEndCommandBuffer(stream->cmd_buf);
    vkResetFences(g_vk.dev, 1, &stream->fence);

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &stream->cmd_buf;
    VkResult r = vkQueueSubmit(g_vk.queue, 1, &si, stream->fence);
    if (r == VK_SUCCESS)
        r = vkWaitForFences(g_vk.dev, 1, &stream->fence, VK_TRUE, 10000000000ULL);

    vkResetCommandBuffer(stream->cmd_buf, 0);
    if (!g_vk.use_push_desc)
        vkResetDescriptorPool(g_vk.dev, stream->desc_pool, 0);
    stream->recording = 0;
    stream->pending_ops = 0;
    return r == VK_SUCCESS ? KUDA_SUCCESS : KUDA_ERROR_LAUNCH_FAILED;
}

KUresult kuStreamQuery(KUstream stream)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    if (stream && stream->recording && stream->pending_ops > 0)
        return KUDA_ERROR_NOT_READY;
    return KUDA_SUCCESS;
}

KUresult kuStreamDestroy(KUstream stream)
{
    if (!stream) return KUDA_SUCCESS;
    kuStreamSynchronize(stream);
    if (stream->fence)     vkDestroyFence(g_vk.dev, stream->fence, NULL);
    if (stream->desc_pool) vkDestroyDescriptorPool(g_vk.dev, stream->desc_pool, NULL);
    if (stream->cmd_pool)  vkDestroyCommandPool(g_vk.dev, stream->cmd_pool, NULL);
    free(stream);
    return KUDA_SUCCESS;
}

/* ---- Module & Kernel management ------------------------------------------- */

KUresult kuModuleLoadData(KUmodule *module, const void *image, size_t size)
{
    if (!g_vk.inited || !module || !image || size < sizeof(struct vk_kuda_header))
        return KUDA_ERROR_INVALID_VALUE;

    const uint8_t *kvk = (const uint8_t *)image;
    size_t kvk_size = size;
    if (kfatbin_probe(image, size)) {
        if (kfatbin_select(image, size, (int)KFATBIN_ARCH_VK, &kvk, &kvk_size) != KFATBIN_OK)
            return KUDA_ERROR_INVALID_IMAGE;
    }

    if (kvk_size < sizeof(struct vk_kuda_header)) return KUDA_ERROR_INVALID_IMAGE;
    struct vk_kuda_header hdr;
    memcpy(&hdr, kvk, sizeof hdr);
    if (hdr.magic != VK_KUDA_MAGIC || hdr.version != VK_KUDA_VERSION)
        return KUDA_ERROR_INVALID_IMAGE;

    size_t recs_end = sizeof(hdr) + (size_t)hdr.kernel_count * sizeof(struct vk_kuda_kernel);
    if (recs_end > kvk_size) return KUDA_ERROR_INVALID_IMAGE;

    struct kuda_vk_module *m = (struct kuda_vk_module *)calloc(1, sizeof(*m));
    if (!m) return KUDA_ERROR_OUT_OF_MEMORY;
    m->kvk_copy = (uint8_t *)malloc(kvk_size);
    m->funcs = (struct kuda_vk_function *)calloc(hdr.kernel_count ? hdr.kernel_count : 1,
                                                 sizeof(*m->funcs));
    if (!m->kvk_copy || !m->funcs) {
        free(m->kvk_copy);
        free(m->funcs);
        free(m);
        return KUDA_ERROR_OUT_OF_MEMORY;
    }
    memcpy(m->kvk_copy, kvk, kvk_size);
    m->kvk_size = kvk_size;
    m->nfuncs = hdr.kernel_count;

    const uint8_t *payload = m->kvk_copy + recs_end;
    for (uint32_t i = 0; i < hdr.kernel_count; i++) {
        struct kuda_vk_function *fn = &m->funcs[i];
        fn->mod = m;
        memcpy(&fn->rec, m->kvk_copy + sizeof(hdr) + (size_t)i * sizeof(struct vk_kuda_kernel),
               sizeof(fn->rec));
        if (recs_end + fn->rec.spv_offset + fn->rec.spv_bytes > kvk_size) {
            kuModuleUnload(m);
            return KUDA_ERROR_INVALID_IMAGE;
        }
        fn->spv_ptr = payload + fn->rec.spv_offset;
    }
    *module = m;
    return KUDA_SUCCESS;
}

KUresult kuModuleUnload(KUmodule module)
{
    if (!module) return KUDA_SUCCESS;
    for (uint32_t i = 0; i < module->nfuncs; i++) {
        struct kuda_vk_function *fn = &module->funcs[i];
        for (int p = 0; p < fn->npipes; p++) {
            if (fn->pipes[p].pipeline) vkDestroyPipeline(g_vk.dev, fn->pipes[p].pipeline, NULL);
        }
        if (fn->pipe_layout) vkDestroyPipelineLayout(g_vk.dev, fn->pipe_layout, NULL);
        if (fn->ds_layout)   vkDestroyDescriptorSetLayout(g_vk.dev, fn->ds_layout, NULL);
        if (fn->shader)      vkDestroyShaderModule(g_vk.dev, fn->shader, NULL);
    }
    free(module->funcs);
    free(module->kvk_copy);
    free(module);
    return KUDA_SUCCESS;
}

KUresult kuModuleGetFunction(KUfunction *hfunc, KUmodule hmod, const char *name)
{
    if (!hfunc || !hmod || !name) return KUDA_ERROR_INVALID_VALUE;
    for (uint32_t i = 0; i < hmod->nfuncs; i++) {
        if (!strcmp(hmod->funcs[i].rec.name, name)) {
            *hfunc = &hmod->funcs[i];
            return KUDA_SUCCESS;
        }
    }
    return KUDA_ERROR_NOT_FOUND;
}

uint32_t kuModuleGetKernelCount(KUmodule hmod)
{
    return hmod ? hmod->nfuncs : 0;
}

const struct vk_kuda_kernel *kuModuleGetKernelDesc(KUmodule hmod, uint32_t idx)
{
    if (!hmod || idx >= hmod->nfuncs) return NULL;
    return &hmod->funcs[idx].rec;
}

static int ensure_function_ready(struct kuda_vk_function *fn)
{
    if (fn->shader) return 0;

    VkShaderModuleCreateInfo smci = {0};
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci.codeSize = fn->rec.spv_bytes;
    smci.pCode = (const uint32_t *)fn->spv_ptr;
    if (vkCreateShaderModule(g_vk.dev, &smci, NULL, &fn->shader) != VK_SUCCESS)
        return -1;

    VkDescriptorSetLayoutBinding bindings[KMETA_MAX_SSBO];
    for (uint32_t b = 0; b < fn->rec.pointer_count; b++) {
        memset(&bindings[b], 0, sizeof(bindings[b]));
        bindings[b].binding = b;
        bindings[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[b].descriptorCount = 1;
        bindings[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci = {0};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    if (g_vk.use_push_desc)
        dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dslci.bindingCount = fn->rec.pointer_count;
    dslci.pBindings = fn->rec.pointer_count ? bindings : NULL;
    if (vkCreateDescriptorSetLayout(g_vk.dev, &dslci, NULL, &fn->ds_layout) != VK_SUCCESS)
        return -1;

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, fn->rec.pc_bytes };
    VkPipelineLayoutCreateInfo plci = {0};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &fn->ds_layout;
    if (fn->rec.pc_bytes > 0) {
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
    }
    if (vkCreatePipelineLayout(g_vk.dev, &plci, NULL, &fn->pipe_layout) != VK_SUCCESS)
        return -1;
    return 0;
}

static VkPipeline get_or_create_pipeline(struct kuda_vk_function *fn,
                                         uint32_t bx, uint32_t by, uint32_t bz)
{
    for (int i = 0; i < fn->npipes; i++) {
        if (fn->pipes[i].bx == bx && fn->pipes[i].by == by && fn->pipes[i].bz == bz)
            return fn->pipes[i].pipeline;
    }

    uint32_t spec_vals[3] = { bx, by, bz };
    VkSpecializationMapEntry entries[3] = {
        { 0, 0, 4 },
        { 1, 4, 4 },
        { 2, 8, 4 },
    };
    VkSpecializationInfo sinfo = {0};
    sinfo.mapEntryCount = 3;
    sinfo.pMapEntries = entries;
    sinfo.dataSize = sizeof(spec_vals);
    sinfo.pData = spec_vals;

    VkComputePipelineCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = fn->shader;
    cpci.stage.pName = "main";
    cpci.stage.pSpecializationInfo = &sinfo;
    cpci.layout = fn->pipe_layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(g_vk.dev, g_vk.pipe_cache, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    g_vk.pipe_cache_dirty = 1;

    if (fn->npipes < MAX_PIPE_CACHE) {
        fn->pipes[fn->npipes].bx = bx;
        fn->pipes[fn->npipes].by = by;
        fn->pipes[fn->npipes].bz = bz;
        fn->pipes[fn->npipes].pipeline = pipe;
        fn->npipes++;
    }
    return pipe;
}

static KUresult prepare_writes_and_pc(struct kuda_vk_function *f,
                                      unsigned int gx, unsigned int gy, unsigned int gz,
                                      unsigned int bx, unsigned int by, unsigned int bz,
                                      void **kernelParams,
                                      VkDescriptorBufferInfo buf_infos[KMETA_MAX_SSBO],
                                      VkWriteDescriptorSet writes[KMETA_MAX_SSBO],
                                      uint8_t pc_data[VK_KUDA_MAX_PC * 4])
{
    uint32_t null_mask = 0;
    for (uint32_t b = 0; b < f->rec.pointer_count; b++) {
        uint16_t ord = f->rec.pointer_ordinals[b];
        KUdeviceptr ptr = 0;
        if (kernelParams[ord]) memcpy(&ptr, kernelParams[ord], sizeof(ptr));
        if (ptr == 0) {
            null_mask |= (1u << b);
            buf_infos[b].buffer = g_vk.dummy_buf;
            buf_infos[b].offset = 0;
            buf_infos[b].range  = VK_WHOLE_SIZE;
        } else {
            size_t off = 0;
            struct vk_alloc *a = find_alloc(ptr, &off);
            if (!a) return KUDA_ERROR_INVALID_VALUE;
            buf_infos[b].buffer = a->buf;
            buf_infos[b].offset = off;
            buf_infos[b].range  = VK_WHOLE_SIZE;
        }
        memset(&writes[b], 0, sizeof(writes[b]));
        writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[b].dstSet = VK_NULL_HANDLE;
        writes[b].dstBinding = b;
        writes[b].descriptorCount = 1;
        writes[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[b].pBufferInfo = &buf_infos[b];
    }

    memset(pc_data, 0, VK_KUDA_MAX_PC * 4);
    for (uint32_t i = 0; i < f->rec.pc_count; i++) {
        const struct vk_kuda_pc_field *pf = &f->rec.pc_fields[i];
        uint32_t v = 0;
        switch (pf->kind) {
            case VK_KUDA_PC_SCALAR:
                if (kernelParams[pf->param_ordinal])
                    memcpy(&v, kernelParams[pf->param_ordinal], 4);
                break;
            case VK_KUDA_PC_GDIM_X:    v = gx; break;
            case VK_KUDA_PC_GDIM_Y:    v = gy; break;
            case VK_KUDA_PC_GDIM_Z:    v = gz; break;
            case VK_KUDA_PC_BDIM_X:    v = bx; break;
            case VK_KUDA_PC_BDIM_Y:    v = by; break;
            case VK_KUDA_PC_BDIM_Z:    v = bz; break;
            case VK_KUDA_PC_NULL_MASK: v = null_mask; break;
            default: break;
        }
        memcpy(pc_data + pf->offset, &v, 4);
    }
    return KUDA_SUCCESS;
}

KUresult kuLaunchKernel(KUfunction f,
                        unsigned int gridDimX,  unsigned int gridDimY,  unsigned int gridDimZ,
                        unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
                        unsigned int sharedMemBytes, KUstream stream,
                        void **kernelParams, void **extra)
{
    (void)sharedMemBytes; (void)extra;
    if (!g_vk.inited || !f || !kernelParams) return KUDA_ERROR_INVALID_VALUE;
    if (blockDimX == 0) blockDimX = f->rec.local_size[0] ? f->rec.local_size[0] : 128;
    if (blockDimY == 0) blockDimY = f->rec.local_size[1] ? f->rec.local_size[1] : 1;
    if (blockDimZ == 0) blockDimZ = f->rec.local_size[2] ? f->rec.local_size[2] : 1;

    if (ensure_function_ready(f) != 0) return KUDA_ERROR_LAUNCH_FAILED;
    VkPipeline pipe = get_or_create_pipeline(f, blockDimX, blockDimY, blockDimZ);
    if (!pipe) return KUDA_ERROR_LAUNCH_FAILED;

    uint8_t pc_data[VK_KUDA_MAX_PC * 4];
    VkDescriptorBufferInfo buf_infos[KMETA_MAX_SSBO];
    VkWriteDescriptorSet writes[KMETA_MAX_SSBO];
    KUresult br = prepare_writes_and_pc(f, gridDimX, gridDimY, gridDimZ,
                                        blockDimX, blockDimY, blockDimZ,
                                        kernelParams, buf_infos, writes, pc_data);
    if (br != KUDA_SUCCESS) return br;

    /* Batched stream path: record into stream's command buffer until kuStreamSynchronize */
    if (stream != NULL) {
        if (stream->pending_ops >= STREAM_MAX_OPS) {
            KUresult fr = kuStreamSynchronize(stream);
            if (fr != KUDA_SUCCESS) return fr;
        }

        VkDescriptorSet dset = VK_NULL_HANDLE;
        if (!g_vk.use_push_desc) {
            VkDescriptorSetAllocateInfo dsai = {0};
            dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dsai.descriptorPool = stream->desc_pool;
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &f->ds_layout;
            if (vkAllocateDescriptorSets(g_vk.dev, &dsai, &dset) != VK_SUCCESS)
                return KUDA_ERROR_OUT_OF_MEMORY;
            for (uint32_t b = 0; b < f->rec.pointer_count; b++) writes[b].dstSet = dset;
            if (f->rec.pointer_count > 0)
                vkUpdateDescriptorSets(g_vk.dev, f->rec.pointer_count, writes, 0, NULL);
        }

        if (!stream->recording) {
            VkCommandBufferBeginInfo bi = {0};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(stream->cmd_buf, &bi);
            stream->recording = 1;
        } else {
            VkMemoryBarrier mb = {0};
            mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            vkCmdPipelineBarrier(stream->cmd_buf,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 1, &mb, 0, NULL, 0, NULL);
        }

        vkCmdBindPipeline(stream->cmd_buf, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        if (g_vk.use_push_desc) {
            if (f->rec.pointer_count > 0)
                g_vk.pfn_push_desc(stream->cmd_buf, VK_PIPELINE_BIND_POINT_COMPUTE,
                                   f->pipe_layout, 0, f->rec.pointer_count, writes);
        } else {
            vkCmdBindDescriptorSets(stream->cmd_buf, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    f->pipe_layout, 0, 1, &dset, 0, NULL);
        }
        if (f->rec.pc_bytes > 0) {
            vkCmdPushConstants(stream->cmd_buf, f->pipe_layout,
                               VK_SHADER_STAGE_COMPUTE_BIT, 0, f->rec.pc_bytes, pc_data);
        }
        vkCmdDispatch(stream->cmd_buf, gridDimX, gridDimY, gridDimZ);
        stream->pending_ops++;
        return KUDA_SUCCESS;
    }

    /* Immediate (default stream) path: reuses persistent copy_cb + copy_fence */
    VkDescriptorSet dset = VK_NULL_HANDLE;
    if (!g_vk.use_push_desc) {
        VkDescriptorSetAllocateInfo dsai = {0};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = g_vk.desc_pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &f->ds_layout;
        if (vkAllocateDescriptorSets(g_vk.dev, &dsai, &dset) != VK_SUCCESS)
            return KUDA_ERROR_OUT_OF_MEMORY;
        for (uint32_t b = 0; b < f->rec.pointer_count; b++) writes[b].dstSet = dset;
        if (f->rec.pointer_count > 0)
            vkUpdateDescriptorSets(g_vk.dev, f->rec.pointer_count, writes, 0, NULL);
    }

    vkResetCommandBuffer(g_vk.copy_cb, 0);
    vkResetFences(g_vk.dev, 1, &g_vk.copy_fence);

    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(g_vk.copy_cb, &bi);
    vkCmdBindPipeline(g_vk.copy_cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    if (g_vk.use_push_desc) {
        if (f->rec.pointer_count > 0)
            g_vk.pfn_push_desc(g_vk.copy_cb, VK_PIPELINE_BIND_POINT_COMPUTE,
                               f->pipe_layout, 0, f->rec.pointer_count, writes);
    } else {
        vkCmdBindDescriptorSets(g_vk.copy_cb, VK_PIPELINE_BIND_POINT_COMPUTE, f->pipe_layout,
                                0, 1, &dset, 0, NULL);
    }
    if (f->rec.pc_bytes > 0) {
        vkCmdPushConstants(g_vk.copy_cb, f->pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0, f->rec.pc_bytes, pc_data);
    }
    vkCmdDispatch(g_vk.copy_cb, gridDimX, gridDimY, gridDimZ);
    vkEndCommandBuffer(g_vk.copy_cb);

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g_vk.copy_cb;
    VkResult r = vkQueueSubmit(g_vk.queue, 1, &si, g_vk.copy_fence);
    if (r == VK_SUCCESS)
        r = vkWaitForFences(g_vk.dev, 1, &g_vk.copy_fence, VK_TRUE, 10000000000ULL);

    if (dset) vkFreeDescriptorSets(g_vk.dev, g_vk.desc_pool, 1, &dset);
    return r == VK_SUCCESS ? KUDA_SUCCESS : KUDA_ERROR_LAUNCH_FAILED;
}

KUresult kuCtxSynchronize(void)
{
    if (!g_vk.inited) return KUDA_ERROR_NOT_INITIALIZED;
    return vkQueueWaitIdle(g_vk.queue) == VK_SUCCESS ? KUDA_SUCCESS : KUDA_ERROR_LAUNCH_FAILED;
}
