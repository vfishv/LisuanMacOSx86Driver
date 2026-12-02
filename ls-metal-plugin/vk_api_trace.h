#ifndef LS_VK_API_TRACE_H
#define LS_VK_API_TRACE_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static int vt_on(void) { static int v = -1; if (v < 0) v = (getenv("LS_VK_API_TRACE") != NULL); return v; }

#define VT_DECL(fn) static PFN_##fn r_##fn = NULL;
VT_DECL(vkCreateImage)
VT_DECL(vkCreateRenderPass)
VT_DECL(vkCreateRenderPass2)
VT_DECL(vkCreateGraphicsPipelines)
VT_DECL(vkCmdBeginRenderPass)
VT_DECL(vkCmdBindPipeline)
VT_DECL(vkCmdBindDescriptorSets)
VT_DECL(vkCmdSetViewport)
VT_DECL(vkCmdSetScissor)
VT_DECL(vkCmdSetPrimitiveTopology)
VT_DECL(vkCmdDraw)
VT_DECL(vkCmdEndRenderPass)
VT_DECL(vkCmdPipelineBarrier)
VT_DECL(vkCmdCopyImageToBuffer)
VT_DECL(vkCmdFillBuffer)
VT_DECL(vkCmdWriteTimestamp)
VT_DECL(vkCmdResetQueryPool)
VT_DECL(vkCmdDispatch)
VT_DECL(vkQueueSubmit)

static VkResult VKAPI_CALL t_vkCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *o) {
    VkResult r = r_vkCreateImage(d, ci, a, o);
    if (vt_on() && ci) fprintf(stderr, "[vk] CreateImage %ux%u fmt=%u til=%u use=0x%x init=%u -> %d (%p)\n",
        ci->extent.width, ci->extent.height, ci->format, ci->tiling, ci->usage, ci->initialLayout, r, (void *)(o ? *o : 0));
    return r;
}
static VkResult VKAPI_CALL t_vkCreateRenderPass(VkDevice d, const VkRenderPassCreateInfo *ci, const VkAllocationCallbacks *a, VkRenderPass *o) {
    VkResult r = r_vkCreateRenderPass(d, ci, a, o);
    if (vt_on() && ci) {
        fprintf(stderr, "[vk] CreateRenderPass atts=%u subp=%u deps=%u -> %d (%p)", ci->attachmentCount, ci->subpassCount, ci->dependencyCount, r, (void *)(o ? *o : 0));
        for (uint32_t i = 0; i < ci->attachmentCount; i++)
            fprintf(stderr, " att[%u](fmt=%u ld=%u st=%u %u->%u)", i, ci->pAttachments[i].format, ci->pAttachments[i].loadOp, ci->pAttachments[i].storeOp, ci->pAttachments[i].initialLayout, ci->pAttachments[i].finalLayout);
        fprintf(stderr, "\n");
    }
    return r;
}
static VkResult VKAPI_CALL t_vkCreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2 *ci, const VkAllocationCallbacks *a, VkRenderPass *o) {
    VkResult r = r_vkCreateRenderPass2(d, ci, a, o);
    if (vt_on() && ci) {
        fprintf(stderr, "[vk] CreateRenderPass2 atts=%u subp=%u deps=%u -> %d (%p)", ci->attachmentCount, ci->subpassCount, ci->dependencyCount, r, (void *)(o ? *o : 0));
        for (uint32_t i = 0; i < ci->attachmentCount; i++)
            fprintf(stderr, " att[%u](fmt=%u ld=%u st=%u %u->%u)", i, ci->pAttachments[i].format, ci->pAttachments[i].loadOp, ci->pAttachments[i].storeOp, ci->pAttachments[i].initialLayout, ci->pAttachments[i].finalLayout);
        fprintf(stderr, "\n");
    }
    return r;
}
static VkResult VKAPI_CALL t_vkCreateGraphicsPipelines(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *o) {
    VkResult r = r_vkCreateGraphicsPipelines(d, c, n, ci, a, o);
    if (vt_on() && ci && n) {
        uint32_t dc = ci->pDynamicState ? ci->pDynamicState->dynamicStateCount : 0;
        fprintf(stderr, "[vk] CreateGfxPipe stages=%u topo=%u dyn=%u rp=%p -> %d (%p)\n",
            ci->stageCount, ci->pInputAssemblyState ? ci->pInputAssemblyState->topology : 99, dc, (void *)ci->renderPass, r, (void *)(o ? *o : 0));
    }
    return r;
}
static void VKAPI_CALL t_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents sc) {
    if (vt_on() && bi) fprintf(stderr, "[vk] CmdBeginRenderPass rp=%p fb=%p area=%ux%u clears=%u\n", (void *)bi->renderPass, (void *)bi->framebuffer, bi->renderArea.extent.width, bi->renderArea.extent.height, bi->clearValueCount);
    r_vkCmdBeginRenderPass(cb, bi, sc);
}
static void VKAPI_CALL t_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (vt_on()) fprintf(stderr, "[vk] CmdBindPipeline bp=%u pipe=%p\n", bp, (void *)p);
    r_vkCmdBindPipeline(cb, bp, p);
}
static void VKAPI_CALL t_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t first, uint32_t cnt, const VkDescriptorSet *s, uint32_t dcnt, const uint32_t *doff) {
    if (vt_on()) fprintf(stderr, "[vk] CmdBindDescSets bp=%u first=%u cnt=%u dyn=%u\n", bp, first, cnt, dcnt);
    r_vkCmdBindDescriptorSets(cb, bp, l, first, cnt, s, dcnt, doff);
}
static void VKAPI_CALL t_vkCmdSetViewport(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkViewport *v) {
    if (vt_on() && v && c) fprintf(stderr, "[vk] CmdSetViewport (%.1f,%.1f %.1fx%.1f z=%.1f..%.1f)\n", v->x, v->y, v->width, v->height, v->minDepth, v->maxDepth);
    r_vkCmdSetViewport(cb, f, c, v);
}
static void VKAPI_CALL t_vkCmdSetScissor(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkRect2D *s) {
    if (vt_on() && s && c) fprintf(stderr, "[vk] CmdSetScissor (%d,%d %ux%u)\n", s->offset.x, s->offset.y, s->extent.width, s->extent.height);
    r_vkCmdSetScissor(cb, f, c, s);
}
static void VKAPI_CALL t_vkCmdSetPrimitiveTopology(VkCommandBuffer cb, VkPrimitiveTopology t) {
    if (vt_on()) fprintf(stderr, "[vk] CmdSetPrimitiveTopology %u\n", t);
    r_vkCmdSetPrimitiveTopology(cb, t);
}
static void VKAPI_CALL t_vkCmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (vt_on()) fprintf(stderr, "[vk] CmdDraw vc=%u ic=%u fv=%u fi=%u\n", vc, ic, fv, fi);
    r_vkCmdDraw(cb, vc, ic, fv, fi);
}
static void VKAPI_CALL t_vkCmdEndRenderPass(VkCommandBuffer cb) {
    if (vt_on()) fprintf(stderr, "[vk] CmdEndRenderPass\n");
    r_vkCmdEndRenderPass(cb);
}
static void VKAPI_CALL t_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkPipelineStageFlags ds, VkDependencyFlags df, uint32_t mc, const VkMemoryBarrier *m, uint32_t bc, const VkBufferMemoryBarrier *b, uint32_t ic, const VkImageMemoryBarrier *im) {
    if (vt_on()) {
        fprintf(stderr, "[vk] CmdBarrier ss=0x%x ds=0x%x mem=%u buf=%u img=%u", ss, ds, mc, bc, ic);
        for (uint32_t i = 0; i < ic; i++) fprintf(stderr, " img[%u](%p %u->%u)", i, (void *)im[i].image, im[i].oldLayout, im[i].newLayout);
        fprintf(stderr, "\n");
    }
    r_vkCmdPipelineBarrier(cb, ss, ds, df, mc, m, bc, b, ic, im);
}
static void VKAPI_CALL t_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage img, VkImageLayout lay, VkBuffer buf, uint32_t rc, const VkBufferImageCopy *reg) {
    if (vt_on() && reg && rc) fprintf(stderr, "[vk] CmdCopyImageToBuffer img=%p lay=%u buf=%p %ux%u rowLen=%u\n", (void *)img, lay, (void *)buf, reg->imageExtent.width, reg->imageExtent.height, reg->bufferRowLength);
    r_vkCmdCopyImageToBuffer(cb, img, lay, buf, rc, reg);
}
static void VKAPI_CALL t_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
    if (vt_on()) fprintf(stderr, "[vk] CmdFillBuffer buf=%p off=%llu sz=%llu val=0x%x\n", (void *)buf, (unsigned long long)off, (unsigned long long)sz, data);
    r_vkCmdFillBuffer(cb, buf, off, sz, data);
}
static void VKAPI_CALL t_vkCmdWriteTimestamp(VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool qp, uint32_t q) {
    if (vt_on()) fprintf(stderr, "[vk] CmdWriteTimestamp st=0x%x qp=%p q=%u\n", st, (void *)qp, q);
    r_vkCmdWriteTimestamp(cb, st, qp, q);
}
static void VKAPI_CALL t_vkCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool qp, uint32_t f, uint32_t c) {
    if (vt_on()) fprintf(stderr, "[vk] CmdResetQueryPool qp=%p f=%u c=%u\n", (void *)qp, f, c);
    r_vkCmdResetQueryPool(cb, qp, f, c);
}
static void VKAPI_CALL t_vkCmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    if (vt_on()) fprintf(stderr, "[vk] CmdDispatch %ux%ux%u\n", x, y, z);
    r_vkCmdDispatch(cb, x, y, z);
}
static VkResult VKAPI_CALL t_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    if (vt_on()) fprintf(stderr, "[vk] === QueueSubmit n=%u fence=%p ===\n", n, (void *)f);
    return r_vkQueueSubmit(q, n, si, f);
}

static PFN_vkVoidFunction vt_wrap(const char *name, PFN_vkVoidFunction fn) {
    if (!fn || !name) return fn;
#define VT_H(x) if (!strcmp(name, #x)) { r_##x = (PFN_##x)fn; return (PFN_vkVoidFunction)t_##x; }
    VT_H(vkCreateImage)
    VT_H(vkCreateRenderPass)
    VT_H(vkCreateRenderPass2)
    VT_H(vkCreateGraphicsPipelines)
    VT_H(vkCmdBeginRenderPass)
    VT_H(vkCmdBindPipeline)
    VT_H(vkCmdBindDescriptorSets)
    VT_H(vkCmdSetViewport)
    VT_H(vkCmdSetScissor)
    VT_H(vkCmdSetPrimitiveTopology)
    VT_H(vkCmdDraw)
    VT_H(vkCmdEndRenderPass)
    VT_H(vkCmdPipelineBarrier)
    VT_H(vkCmdCopyImageToBuffer)
    VT_H(vkCmdFillBuffer)
    VT_H(vkCmdWriteTimestamp)
    VT_H(vkCmdResetQueryPool)
    VT_H(vkCmdDispatch)
    VT_H(vkQueueSubmit)
#undef VT_H
    return fn;
}
#endif
