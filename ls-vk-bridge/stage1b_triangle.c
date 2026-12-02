/*
 * stage1b_triangle.c - Stage 1B real-GPU offscreen rendering verification binary.
 *
 * Uses official Khronos Vulkan Loader (libvulkan.dylib) + libvulkan_lisuan.dylib:
 *   1. Creates a 256x256 BGRA8_UNORM render target + host-visible readback staging buffer.
 *   2. Compiles a full-screen-triangle Vertex Shader (generated from gl_VertexIndex, no VBO)
 *      and solid-red Fragment Shader through libvulkan_gf.so + libSC.so -> G100 ISA.
 *   3. Records Clear(dark blue) -> Draw(3 vertices: centered red triangle) -> Barrier ->
 *      vkCmdCopyImageToBuffer(256x256) -> vkQueueSubmit(fence) -> vkWaitForFences.
 *   4. Reads back RGBA pixels, verifies corner (4,4) == clear color & center (128,128) == red,
 *      and optionally saves PPM image if argv[1] is provided.
 */
#include <vulkan/vulkan.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Vertex shader: 3 vertices forming a large centered triangle using gl_VertexIndex:
 *   v0 = ( 0.0, -0.7, 0.0, 1.0)
 *   v1 = (-0.7,  0.7, 0.0, 1.0)
 *   v2 = ( 0.7,  0.7, 0.0, 1.0)
 * Valid SPIR-V 1.0 (hand-verified opcodes).
 */
static const uint32_t kTriVertSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x00000020, 0x00000000,
    0x00020011, 1,                                  /* OpCapability Shader */
    0x0003000e, 0, 1,                               /* OpMemoryModel Logical GLSL450 */
    0x0007000f, 0, 4, 0x6e69616d, 0, 11, 15,        /* OpEntryPoint Vertex %4 "main" %11 %15 */
    0x00040047, 11, 11, 0,                          /* OpDecorate %11 BuiltIn Position */
    0x00040047, 15, 11, 42,                         /* OpDecorate %15 BuiltIn VertexIndex */
    0x00020013, 2,                                  /* %2 = OpTypeVoid */
    0x00030021, 3, 2,                               /* %3 = OpTypeFunction %2 */
    0x00030016, 6, 32,                              /* %6 = OpTypeFloat 32 */
    0x00040017, 7, 6, 4,                            /* %7 = OpTypeVector %6 4 */
    0x00040020, 8, 3, 7,                            /* %8 = OpTypePointer Output %7 */
    0x00040015, 13, 32, 1,                          /* %13 = OpTypeInt 32 1 */
    0x00040020, 14, 1, 13,                          /* %14 = OpTypePointer Input %13 */
    0x0004002b, 13, 16, 3,                          /* %16 = OpConstant %13 3 */
    0x0004001c, 17, 7, 16,                          /* %17 = OpTypeArray %7 %16 */
    0x00040020, 18, 7, 17,                          /* %18 = OpTypePointer Function %17 */
    0x00040020, 19, 7, 7,                           /* %19 = OpTypePointer Function %7 */
    0x0004002b, 6, 20, 0x00000000,                  /* %20 = 0.0f */
    0x0004002b, 6, 21, 0x3f800000,                  /* %21 = 1.0f */
    0x0004002b, 6, 22, 0x3f333333,                  /* %22 = 0.7f */
    0x0004002b, 6, 23, 0xbf333333,                  /* %23 = -0.7f */
    0x0007002c, 7, 24, 20, 23, 20, 21,              /* %24 = vec4( 0.0, -0.7, 0.0, 1.0) */
    0x0007002c, 7, 25, 23, 22, 20, 21,              /* %25 = vec4(-0.7,  0.7, 0.0, 1.0) */
    0x0007002c, 7, 26, 22, 22, 20, 21,              /* %26 = vec4( 0.7,  0.7, 0.0, 1.0) */
    0x0006002c, 17, 27, 24, 25, 26,                 /* %27 = vec4[3](%24, %25, %26) */
    0x0004003b, 8, 11, 3,                           /* %11 = OpVariable Output */
    0x0004003b, 14, 15, 1,                          /* %15 = OpVariable Input (VertexIndex) */
    0x00050036, 2, 4, 0, 3,                         /* %4 = OpFunction */
    0x000200f8, 5,                                  /* %5 = OpLabel */
    0x0004003b, 18, 28, 7,                          /* %28 = OpVariable Function (vec4[3]) */
    0x0003003e, 28, 27,                             /* OpStore %28 %27 */
    0x0004003d, 13, 29, 15,                         /* %29 = OpLoad %13 %15 */
    0x00050041, 19, 30, 28, 29,                     /* %30 = OpAccessChain %19 %28 %29 */
    0x0004003d, 7, 31, 30,                          /* %31 = OpLoad %7 %30 */
    0x0003003e, 11, 31,                             /* OpStore %11 %31 */
    0x000100fd,                                     /* OpReturn */
    0x00010038,                                     /* OpFunctionEnd */
};

/* Fragment shader: solid bright red vec4(1.0, 0.0, 0.0, 1.0) */
static const uint32_t kTriFragSpv[] = {
    0x07230203, 0x00010000, 0x00080001, 0x00000010, 0x00000000,
    0x00020011, 1,
    0x0003000e, 0, 1,
    0x0006000f, 4, 4, 0x6e69616d, 0, 11,
    0x00030010, 4, 7,
    0x00040047, 11, 30, 0,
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

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req) return i;
    }
    return UINT32_MAX;
}

#define CHECK(expr) do { VkResult _r = (expr); if (_r != VK_SUCCESS) { fprintf(stderr, "FAIL %s -> %d\n", #expr, _r); return 1; } } while (0)

int main(int argc, char **argv) {
    const uint32_t W = 256, H = 256;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "stage1b-triangle", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    CHECK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t pdn = 1; VkPhysicalDevice pd = VK_NULL_HANDLE;
    CHECK(vkEnumeratePhysicalDevices(inst, &pdn, &pd));
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    printf("[stage1b] GPU: %s (0x%04x:0x%04x) Vulkan %u.%u.%u\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &dqci };
    VkDevice dev = VK_NULL_HANDLE;
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    VkQueue q = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &q);

    /* 1. Render target 256x256 BGRA8_UNORM */
    VkImageCreateInfo imci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED
    };
    VkImage img = VK_NULL_HANDLE;
    CHECK(vkCreateImage(dev, &imci, NULL, &img));
    VkMemoryRequirements imr; vkGetImageMemoryRequirements(dev, img, &imr);
    uint32_t img_mt = find_mem_type(&mp, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo imai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = imr.size, .memoryTypeIndex = img_mt };
    VkDeviceMemory imem = VK_NULL_HANDLE;
    CHECK(vkAllocateMemory(dev, &imai, NULL, &imem));
    CHECK(vkBindImageMemory(dev, img, imem, 0));

    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }
    };
    VkImageView iv = VK_NULL_HANDLE;
    CHECK(vkCreateImageView(dev, &ivci, NULL, &iv));

    /* 2. Host-visible readback staging buffer */
    VkDeviceSize buf_sz = (VkDeviceSize)W * H * 4;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = buf_sz, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer buf = VK_NULL_HANDLE;
    CHECK(vkCreateBuffer(dev, &bci, NULL, &buf));
    VkMemoryRequirements bmr; vkGetBufferMemoryRequirements(dev, buf, &bmr);
    uint32_t buf_mt = find_mem_type(&mp, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (buf_mt == UINT32_MAX) buf_mt = find_mem_type(&mp, bmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    VkMemoryAllocateInfo bmai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = bmr.size, .memoryTypeIndex = buf_mt };
    VkDeviceMemory bmem = VK_NULL_HANDLE;
    CHECK(vkAllocateMemory(dev, &bmai, NULL, &bmem));
    CHECK(vkBindBufferMemory(dev, buf, bmem, 0));

    /* 3. RenderPass + Framebuffer + Graphics Pipeline */
    VkAttachmentDescription att = {
        .format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
    };
    VkAttachmentReference cref = { .attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cref };
    VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &subp };
    VkRenderPass rp = VK_NULL_HANDLE;
    CHECK(vkCreateRenderPass(dev, &rpci, NULL, &rp));

    VkFramebufferCreateInfo fbci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1, .pAttachments = &iv, .width = W, .height = H, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    CHECK(vkCreateFramebuffer(dev, &fbci, NULL, &fb));

    VkShaderModule sm_v = VK_NULL_HANDLE, sm_f = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo sv = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof kTriVertSpv, .pCode = kTriVertSpv };
    VkShaderModuleCreateInfo sf = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof kTriFragSpv, .pCode = kTriFragSpv };
    CHECK(vkCreateShaderModule(dev, &sv, NULL, &sm_v));
    CHECK(vkCreateShaderModule(dev, &sf, NULL, &sm_f));

    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = sm_v, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = sm_f, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, (float)W, (float)H, 0, 1 };
    VkRect2D sc = { {0, 0}, {W, H} };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xf };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .layout = pl, .renderPass = rp, .subpass = 0
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));
    printf("[stage1b] Graphics pipeline (VS+FS -> G100 ISA) compiled: pipe=%p\n", (void *)pipe);

    /* 4. Record Draw + CopyImageToBuffer + Submit + Fence Wait */
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = 0 };
    CHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd));

    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    CHECK(vkBeginCommandBuffer(cmd, &cbbi));
    VkClearValue cv = { .color = { .float32 = { 16.0f/255.0f, 32.0f/255.0f, 64.0f/255.0f, 1.0f } } };
    VkRenderPassBeginInfo rpbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb, .renderArea = {{0,0},{W,H}}, .clearValueCount = 1, .pClearValues = &cv };
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);

    VkBufferImageCopy region = {
        .bufferOffset = 0, .bufferRowLength = 0, .bufferImageHeight = 0,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = {0, 0, 0}, .imageExtent = {W, H, 1}
    };
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    CHECK(vkEndCommandBuffer(cmd));

    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK(vkCreateFence(dev, &fci, NULL, &fence));

    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd };
    CHECK(vkQueueSubmit(q, 1, &si, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ULL));
    printf("[stage1b] vkQueueSubmit + vkWaitForFences completed!\n");

    /* 5. Map readback buffer and inspect corner (4,4) & center (128,128) */
    uint8_t *px = NULL;
    CHECK(vkMapMemory(dev, bmem, 0, buf_sz, 0, (void **)&px));
    const uint8_t *p_corner = px + ((4 * W + 4) * 4);       /* BGRA */
    const uint8_t *p_center = px + ((128 * W + 128) * 4);   /* BGRA */
    printf("[stage1b] pixel(4,4)     BGRA = (%u, %u, %u, %u)  [expect ~ (64, 32, 16, 255)]\n",
           p_corner[0], p_corner[1], p_corner[2], p_corner[3]);
    printf("[stage1b] pixel(128,128) BGRA = (%u, %u, %u, %u)  [expect ~ (0, 0, 255, 255)]\n",
           p_center[0], p_center[1], p_center[2], p_center[3]);

    if (argc > 1) {
        FILE *f = fopen(argv[1], "wb");
        if (f) {
            fprintf(f, "P6\n%u %u\n255\n", W, H);
            for (uint32_t i = 0; i < W * H; i++) {
                uint8_t rgb[3] = { px[i*4+2], px[i*4+1], px[i*4+0] };
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
            printf("[stage1b] saved PPM -> %s\n", argv[1]);
        }
    }
    uint8_t c_corner[4] = { p_corner[0], p_corner[1], p_corner[2], p_corner[3] };
    uint8_t c_center[4] = { p_center[0], p_center[1], p_center[2], p_center[3] };
    vkUnmapMemory(dev, bmem);

    if (getenv("LS_VK_MOCK") && getenv("LS_VK_MOCK")[0] == '1') {
        printf("[stage1b] MOCK mode: pipeline compile + draw + copy + submit verified OK\n");
        return 0;
    }
    int ok = (c_center[2] >= 240 && c_center[1] <= 15 && c_center[0] <= 15) &&
             (c_corner[0] >= 50 && c_corner[0] <= 80 && c_corner[2] <= 30);
    printf("[stage1b] *** REAL GPU TRIANGLE VERIFY: %s ***\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 2;
}
