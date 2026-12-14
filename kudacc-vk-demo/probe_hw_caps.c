/*
 * probe_hw_caps.c - 30-second Lisuan 7G100 Vulkan 1.3 hardware superpower probe.
 *
 * Directly measures on QF 0 (safe LsDRM Ring0 path) at Auto Boost 1998 MHz:
 *   1. Native FP16 (f16vec2) Peak TFLOPS  (VK_KHR_shader_float16_int8)
 *   2. Hardware INT8 DP4A Peak TOPS       (VK_KHR_shader_integer_dot_product)
 *   3. Native 8-bit/16-bit Q8_0xFP32 GEMV (4096x4096, subgroupAdd, verified)
 *   4. Hardware DP4A Q8_0xQ8_1 GEMV       (4096x4096, dotPacked4x8EXT, verified)
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static uint32_t *read_spv(const char *path, size_t *out_sz)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *buf = (uint32_t *)malloc((size_t)sz);
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_sz = (size_t)sz;
    return buf;
}

static uint32_t find_mt(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits,
                        VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid)
{
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = mp->memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & req) == req && (f & forbid) == 0) return i;
    }
    return UINT32_MAX;
}

static void make_buf(VkDevice dev, const VkPhysicalDeviceMemoryProperties *mp,
                     size_t sz, VkBufferUsageFlags usage,
                     VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid,
                     VkBuffer *b, VkDeviceMemory *m)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sz, usage, VK_SHARING_MODE_EXCLUSIVE };
    vkCreateBuffer(dev, &bci, NULL, b);
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, *b, &mr);
    uint32_t mt = find_mt(mp, mr.memoryTypeBits, req, forbid);
    if (mt == UINT32_MAX) mt = find_mt(mp, mr.memoryTypeBits, req, 0);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, mt };
    vkAllocateMemory(dev, &mai, NULL, m);
    vkBindBufferMemory(dev, *b, *m, 0);
}

static void copy_buf(VkDevice dev, VkQueue q, VkCommandBuffer cb, VkFence fn,
                     VkBuffer src, VkBuffer dst, size_t sz)
{
    vkResetCommandBuffer(cb, 0);
    vkResetFences(dev, 1, &fn);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(cb, &bi);
    VkBufferCopy r = { 0, 0, sz };
    vkCmdCopyBuffer(cb, src, dst, 1, &r);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL };
    vkQueueSubmit(q, 1, &si, fn);
    vkWaitForFences(dev, 1, &fn, VK_TRUE, 10000000000ULL);
}

static float host_h2f(uint16_t h)
{
    uint32_t e = (h >> 10) & 31u, fr = h & 1023u, s = (uint32_t)(h & 32768u) << 16;
    if (e == 0) return (s ? -1.0f : 1.0f) * (float)fr * 5.9604644775390625e-8f;
    uint32_t u = s | ((e + 112u) << 23) | (fr << 13);
    float f; memcpy(&f, &u, 4); return f;
}

typedef struct {
    VkShaderModule mod;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipe;
} Pipe;

static int build_pipe(VkDevice dev, const char *spv_path, uint32_t nbufs, uint32_t pc_bytes, Pipe *p)
{
    size_t sz = 0;
    uint32_t *code = read_spv(spv_path, &sz);
    if (!code) return -1;
    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sz, code };
    VkResult r = vkCreateShaderModule(dev, &smci, NULL, &p->mod);
    free(code);
    if (r != VK_SUCCESS) { fprintf(stderr, "ShaderModule failed %s (%d)\n", spv_path, r); return -1; }

    VkDescriptorSetLayoutBinding b[8];
    for (uint32_t i = 0; i < nbufs; i++) {
        b[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    }
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, nbufs, b };
    vkCreateDescriptorSetLayout(dev, &dslci, NULL, &p->dsl);

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &p->dsl, pc_bytes ? 1u : 0u, pc_bytes ? &pcr : NULL };
    vkCreatePipelineLayout(dev, &plci, NULL, &p->pl);

    VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = p->mod;
    cpci.stage.pName = "main";
    cpci.layout = p->pl;
    r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &p->pipe);
    if (r != VK_SUCCESS) { fprintf(stderr, "Pipeline failed %s (%d)\n", spv_path, r); return -1; }
    return 0;
}

static double dispatch_batched(VkDevice dev, VkQueue q, VkCommandBuffer cb, VkFence fn,
                               VkDescriptorPool dp, Pipe *p,
                               VkBuffer *bufs, uint32_t nbufs,
                               const void *pc, uint32_t pc_bytes,
                               uint32_t gx, uint32_t gy, uint32_t runs)
{
    vkResetDescriptorPool(dev, dp, 0);
    VkDescriptorSet ds;
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &p->dsl };
    vkAllocateDescriptorSets(dev, &dsai, &ds);
    VkDescriptorBufferInfo bi[8];
    VkWriteDescriptorSet wr[8];
    for (uint32_t i = 0; i < nbufs; i++) {
        bi[i] = (VkDescriptorBufferInfo){ bufs[i], 0, VK_WHOLE_SIZE };
        wr[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &bi[i], NULL };
    }
    vkUpdateDescriptorSets(dev, nbufs, wr, 0, NULL);

    /* Warmup 1 */
    vkResetCommandBuffer(cb, 0); vkResetFences(dev, 1, &fn);
    VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    vkBeginCommandBuffer(cb, &cbbi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pl, 0, 1, &ds, 0, NULL);
    if (pc_bytes) vkCmdPushConstants(cb, p->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes, pc);
    vkCmdDispatch(cb, gx, gy, 1);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL };
    vkQueueSubmit(q, 1, &si, fn);
    vkWaitForFences(dev, 1, &fn, VK_TRUE, 10000000000ULL);

    /* Timed batched runs */
    vkResetCommandBuffer(cb, 0); vkResetFences(dev, 1, &fn);
    vkBeginCommandBuffer(cb, &cbbi);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pl, 0, 1, &ds, 0, NULL);
    if (pc_bytes) vkCmdPushConstants(cb, p->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, pc_bytes, pc);
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
    for (uint32_t r = 0; r < runs; r++) {
        if (r) vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        vkCmdDispatch(cb, gx, gy, 1);
    }
    vkEndCommandBuffer(cb);
    double t0 = now_ms();
    vkQueueSubmit(q, 1, &si, fn);
    vkWaitForFences(dev, 1, &fn, VK_TRUE, 10000000000ULL);
    return (now_ms() - t0) / runs;
}

int main(void)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "hwcap", 1, "hwcap", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) return 1;
    uint32_t dn = 0; vkEnumeratePhysicalDevices(inst, &dn, NULL);
    VkPhysicalDevice *devs = calloc(dn, sizeof(*devs));
    vkEnumeratePhysicalDevices(inst, &dn, devs);
    VkPhysicalDevice phys = devs[0];

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    printf("=== 7G100 Vulkan 1.3 Superpower Probe: %s ===\n", props.deviceName);

    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    f13.shaderIntegerDotProduct = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13 };
    f12.shaderFloat16 = VK_TRUE;
    f12.shaderInt8 = VK_TRUE;
    f12.storageBuffer8BitAccess = VK_TRUE;
    VkPhysicalDeviceVulkan11Features f11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12 };
    f11.storageBuffer16BitAccess = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f11 };

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, NULL, 0, NULL, NULL };
    VkDevice dev;
    if (vkCreateDevice(phys, &dci, NULL, &dev) != VK_SUCCESS) {
        fprintf(stderr, "vkCreateDevice VK1.3 features failed!\n");
        return 1;
    }
    VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);
    VkCommandPool cp;
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0 };
    vkCreateCommandPool(dev, &cpci, NULL, &cp);
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(dev, &cbai, &cb);
    VkFence fn;
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    vkCreateFence(dev, &fci, NULL, &fn);
    VkDescriptorPool dp;
    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32 };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 8, 1, &dps };
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);

    /* 1. FP16 f16vec2 Peak TFLOPS (+ triggers Auto Boost 1998 MHz!) */
    {
        Pipe p = {0};
        if (build_pipe(dev, "/tmp/spv_fp16.spv", 2, 16, &p) == 0) {
            const uint32_t N = 262144;
            size_t sz = N * 4;
            VkBuffer di, do_, stg; VkDeviceMemory mi, mo, ms;
            make_buf(dev, &mp, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &di, &mi);
            make_buf(dev, &mp, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &do_, &mo);
            make_buf(dev, &mp, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &stg, &ms);
            float *hp = NULL; vkMapMemory(dev, ms, 0, sz, 0, (void **)&hp);
            for (uint32_t i = 0; i < N; i++) hp[i] = 0.25f + (float)(i & 15) * 0.01f;
            copy_buf(dev, q, cb, fn, stg, di, sz);

            VkBuffer bufs[2] = { di, do_ };
            struct { float mul; float add; uint32_t iters; uint32_t n; } pc = { 0.999f, 0.001f, 1024, N };
            /* 350 ms Auto Boost warmup */
            double wt0 = now_ms();
            while (now_ms() - wt0 < 350.0)
                dispatch_batched(dev, q, cb, fn, dp, &p, bufs, 2, &pc, sizeof pc, N / 256, 1, 20);

            for (int pass = 0; pass < 2; pass++) {
                pc.iters = (pass == 0) ? 512 : 1024;
                double ms_op = dispatch_batched(dev, q, cb, fn, dp, &p, bufs, 2, &pc, sizeof pc, N / 256, 1, 20);
                copy_buf(dev, q, cb, fn, do_, stg, 64);
                /* 8 f16vec2 = 16 fp16 lanes x 4 unroll = 64 FMAs = 128 FLOPs / iter / thread */
                double flops = (double)N * (double)pc.iters * 128.0;
                printf("[FP16 ] f16vec2 FMA Peak (%5.2f GF): %6.3f ms | %6.2f TFLOPS (out[0]=%.4f)\n",
                       flops / 1e9, ms_op, (flops / 1e12) / (ms_op / 1e3), hp[0]);
            }
            vkUnmapMemory(dev, ms);
            vkDestroyBuffer(dev, di, NULL); vkFreeMemory(dev, mi, NULL);
            vkDestroyBuffer(dev, do_, NULL); vkFreeMemory(dev, mo, NULL);
            vkDestroyBuffer(dev, stg, NULL); vkFreeMemory(dev, ms, NULL);
        }
    }

    /* 2. Hardware INT8 DP4A Peak TOPS */
    {
        Pipe p = {0};
        if (build_pipe(dev, "/tmp/spv_dp4a.spv", 2, 16, &p) == 0) {
            const uint32_t N = 262144;
            size_t sz = N * 4;
            VkBuffer di, do_, stg; VkDeviceMemory mi, mo, ms;
            make_buf(dev, &mp, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &di, &mi);
            make_buf(dev, &mp, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &do_, &mo);
            make_buf(dev, &mp, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &stg, &ms);
            int32_t *hp = NULL; vkMapMemory(dev, ms, 0, sz, 0, (void **)&hp);
            for (uint32_t i = 0; i < N; i++) hp[i] = 0x01020304 + (int32_t)(i & 7);
            copy_buf(dev, q, cb, fn, stg, di, sz);

            VkBuffer bufs[2] = { di, do_ };
            struct { int32_t p0; int32_t p1; uint32_t iters; uint32_t n; } pc = { 0x01ff02fe, 0x03fd04fc, 512, N };
            for (int pass = 0; pass < 2; pass++) {
                pc.iters = (pass == 0) ? 512 : 1024;
                double ms_op = dispatch_batched(dev, q, cb, fn, dp, &p, bufs, 2, &pc, sizeof pc, N / 256, 1, 20);
                copy_buf(dev, q, cb, fn, do_, stg, 64);
                /* 8 acc x 4 unroll = 32 dotPacked4x8EXT = 32 * 8 = 256 INT8 OPS / iter / thread */
                double ops = (double)N * (double)pc.iters * 256.0;
                printf("[DP4A ] INT8 DP4A Peak   (%5.2f GO): %6.3f ms | %6.2f TOPS   (out[0]=%d)\n",
                       ops / 1e9, ms_op, (ops / 1e12) / (ms_op / 1e3), hp[0]);
            }
            vkUnmapMemory(dev, ms);
            vkDestroyBuffer(dev, di, NULL); vkFreeMemory(dev, mi, NULL);
            vkDestroyBuffer(dev, do_, NULL); vkFreeMemory(dev, mo, NULL);
            vkDestroyBuffer(dev, stg, NULL); vkFreeMemory(dev, ms, NULL);
        }
    }

    /* 3. Native 8-bit/16-bit Q8_0 x FP32 GEMV (4096x4096) & 4. Hardware DP4A Q8_0 x Q8_1 GEMV */
    {
        const int N = 4096, K = 4096, nb = K / 32;
        const size_t wbytes = (size_t)N * nb * 34;
        uint8_t *hW = (uint8_t *)malloc(wbytes);
        float *hx = (float *)malloc((size_t)K * 4);
        int8_t *hxq = (int8_t *)malloc((size_t)K);
        float *hxs = (float *)malloc((size_t)nb * 4);
        float *hy = (float *)malloc((size_t)N * 4);

        const uint16_t scales[4] = { 0x2c00, 0x2e00, 0x3000, 0x3200 };
        for (int r = 0; r < N; r++) {
            for (int b = 0; b < nb; b++) {
                uint8_t *blk = hW + ((size_t)r * nb + b) * 34;
                uint16_t sc = scales[(r + b) & 3];
                blk[0] = (uint8_t)(sc & 0xff); blk[1] = (uint8_t)(sc >> 8);
                for (int j = 0; j < 32; j++) blk[2 + j] = (uint8_t)(int8_t)(((r * 7 + b * 13 + j * 5) & 255) - 128);
            }
        }
        for (int b = 0; b < nb; b++) {
            hxs[b] = 0.01f * (1.0f + (float)(b & 3));
            for (int j = 0; j < 32; j++) {
                int8_t qv = (int8_t)(((b * 11 + j * 9) & 127) - 64);
                hxq[b * 32 + j] = qv;
                hx[b * 32 + j] = (float)qv * hxs[b];
            }
        }

        /* Reference for rows 0, 123, 4095 */
        int crows[3] = { 0, 123, 4095 };
        float ref[3] = {0};
        for (int ci = 0; ci < 3; ci++) {
            int r = crows[ci]; double acc = 0.0;
            for (int b = 0; b < nb; b++) {
                const uint8_t *blk = hW + ((size_t)r * nb + b) * 34;
                float d = host_h2f((uint16_t)(blk[0] | (blk[1] << 8)));
                const int8_t *qw = (const int8_t *)(blk + 2);
                double dot = 0.0;
                for (int j = 0; j < 32; j++) dot += (double)qw[j] * (double)hx[b * 32 + j];
                acc += (double)d * dot;
            }
            ref[ci] = (float)acc;
        }

        /* Pack W as 36B aligned (2B fp16 + 2B pad + 32B int8) for ultra-clean DP4A test too */
        const size_t w36_bytes = (size_t)N * nb * 36;
        uint8_t *hW36 = (uint8_t *)calloc(1, w36_bytes);
        for (int r = 0; r < N; r++) {
            for (int b = 0; b < nb; b++) {
                const uint8_t *src = hW + ((size_t)r * nb + b) * 34;
                uint8_t *dst = hW36 + ((size_t)r * nb + b) * 36;
                dst[0] = src[0]; dst[1] = src[1];
                memcpy(dst + 4, src + 2, 32);
            }
        }

        VkBuffer dW, dW36, dx, dxq, dxs, dy, stg;
        VkDeviceMemory mW, mW36, mx, mxq, mxs, my, ms;
        make_buf(dev, &mp, wbytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &dW, &mW);
        make_buf(dev, &mp, w36_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &dW36, &mW36);
        make_buf(dev, &mp, (size_t)K * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &dx, &mx);
        make_buf(dev, &mp, (size_t)K, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &dxq, &mxq);
        make_buf(dev, &mp, (size_t)nb * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &dxs, &mxs);
        make_buf(dev, &mp, (size_t)N * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &dy, &my);
        make_buf(dev, &mp, w36_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &stg, &ms);

        void *sp = NULL; vkMapMemory(dev, ms, 0, w36_bytes, 0, &sp);
        memcpy(sp, hW, wbytes); copy_buf(dev, q, cb, fn, stg, dW, wbytes);
        memcpy(sp, hW36, w36_bytes); copy_buf(dev, q, cb, fn, stg, dW36, w36_bytes);
        memcpy(sp, hx, (size_t)K * 4); copy_buf(dev, q, cb, fn, stg, dx, (size_t)K * 4);
        memcpy(sp, hxq, (size_t)K); copy_buf(dev, q, cb, fn, stg, dxq, (size_t)K);
        memcpy(sp, hxs, (size_t)nb * 4); copy_buf(dev, q, cb, fn, stg, dxs, (size_t)nb * 4);

        /* 3. Native 8-bit/16-bit Q8_0 x FP32 (exact 34B GGUF block!) */
        Pipe p3 = {0};
        if (build_pipe(dev, "/tmp/spv_q8_native.spv", 3, 8, &p3) == 0) {
            VkBuffer bufs[3] = { dW, dx, dy };
            struct { int32_t N; int32_t K; } pc = { N, K };
            double ms_op = dispatch_batched(dev, q, cb, fn, dp, &p3, bufs, 3, &pc, sizeof pc, (uint32_t)(N / 4), 1, 30);
            copy_buf(dev, q, cb, fn, dy, stg, (size_t)N * 4);
            memcpy(hy, sp, (size_t)N * 4);
            float err = 0; for (int i = 0; i < 3; i++) { float e = fabsf(hy[crows[i]] - ref[i]); if (e > err) err = e; }
            double gbps = ((double)(wbytes + (size_t)(K + N) * 4) / 1e9) / (ms_op / 1e3);
            printf("[Q8-8b] Native 8b/16b Q8_0 4096^2 : %6.3f ms | %6.1f GB/s (err=%.1e)\n", ms_op, gbps, err);
        }

        /* 4. Hardware DP4A Q8_0 x Q8_1 (packed int32 dotPacked4x8EXT + subgroupAdd) */
        Pipe p4 = {0};
        if (build_pipe(dev, "/tmp/spv_q8_dp4a.spv", 4, 8, &p4) == 0) {
            VkBuffer bufs[4] = { dW36, dxq, dxs, dy };
            struct { int32_t N; int32_t K; } pc = { N, K };
            double ms_op = dispatch_batched(dev, q, cb, fn, dp, &p4, bufs, 4, &pc, sizeof pc, (uint32_t)(N / 4), 1, 30);
            copy_buf(dev, q, cb, fn, dy, stg, (size_t)N * 4);
            memcpy(hy, sp, (size_t)N * 4);
            float err = 0; for (int i = 0; i < 3; i++) { float e = fabsf(hy[crows[i]] - ref[i]); if (e > err) err = e; }
            double gbps = ((double)(w36_bytes + (size_t)K + (size_t)(nb + N) * 4) / 1e9) / (ms_op / 1e3);
            printf("[Q8-DP] HW DP4A Q8_0xQ8_1 4096^2  : %6.3f ms | %6.1f GB/s (err=%.1e)\n", ms_op, gbps, err);
        }

        vkUnmapMemory(dev, ms);
        free(hW); free(hW36); free(hx); free(hxq); free(hxs); free(hy);
    }

    vkDeviceWaitIdle(dev);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    return 0;
}
