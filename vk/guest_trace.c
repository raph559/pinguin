// MD_VK_TRACE_DEPTH=1 logs what a program tells Vulkan about depth testing, to find where it is lost: each pipeline's
// depth images, each pipeline's depth state, what each rendering attaches, and the dynamic depth settings. The first
// LINES of each kind only.
#include "generated/vk_functions.h"
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

#define HOST(name) extern __attribute__((visibility("hidden"))) __typeof__(name) mdh_##name
HOST(vkCreateImage);
HOST(vkCreateGraphicsPipelines);
HOST(vkCmdBeginRendering);
HOST(vkCmdBeginRenderingKHR);
HOST(vkCmdSetDepthTestEnable);
HOST(vkCmdSetDepthTestEnableEXT);
HOST(vkCmdSetDepthWriteEnable);
HOST(vkCmdSetDepthWriteEnableEXT);
HOST(vkCmdSetDepthCompareOp);
HOST(vkCmdSetDepthCompareOpEXT);

#define LINES 24

static int logging(int *count) {
    static int on = -1;
    if (on < 0) on = getenv("MD_VK_TRACE_DEPTH") != NULL;
    return on && __atomic_add_fetch(count, 1, __ATOMIC_RELAXED) <= LINES;
}

VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo *info, const VkAllocationCallbacks *allocator,
                       VkImage *image) {
    VkResult result = mdh_vkCreateImage(device, info, NULL, image);
    static int count;
    if (info->format >= VK_FORMAT_D16_UNORM && info->format <= VK_FORMAT_D32_SFLOAT_S8_UINT && logging(&count))
        fprintf(stderr, "depth: image %ux%u format %d usage 0x%x -> %d\n", info->extent.width, info->extent.height,
                (int)info->format, info->usage, (int)result);
    return result;
}

static void log_pipeline(const VkGraphicsPipelineCreateInfo *info) {
    static int count;
    if (!logging(&count)) return;
    int depth = -1, stencil = -1;
    for (const VkBaseInStructure *at = info->pNext; at; at = at->pNext)
        if (at->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            depth = (int)((const VkPipelineRenderingCreateInfo *)at)->depthAttachmentFormat;
            stencil = (int)((const VkPipelineRenderingCreateInfo *)at)->stencilAttachmentFormat;
        }
    unsigned dynamic = 0;  // 1 test, 2 write, 4 compare
    for (uint32_t i = 0; info->pDynamicState && i < info->pDynamicState->dynamicStateCount; i++) {
        VkDynamicState state = info->pDynamicState->pDynamicStates[i];
        dynamic |= state == VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE ? 1 : state == VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE ? 2
                   : state == VK_DYNAMIC_STATE_DEPTH_COMPARE_OP ? 4 : 0;
    }
    const VkPipelineDepthStencilStateCreateInfo *state = info->pDepthStencilState;
    fprintf(stderr, "depth: pipeline: formats %d/%d, render pass %s, static %s test %d write %d compare %d, dynamic %u\n",
            depth, stencil, info->renderPass ? "yes" : "no", state ? "state" : "none",
            state ? (int)state->depthTestEnable : -1, state ? (int)state->depthWriteEnable : -1,
            state ? (int)state->depthCompareOp : -1, dynamic);
}

VkResult vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                   const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *allocator,
                                   VkPipeline *pipelines) {
    for (uint32_t i = 0; i < count; i++) log_pipeline(&infos[i]);
    return mdh_vkCreateGraphicsPipelines(device, cache, count, infos, NULL, pipelines);
}

static void log_rendering(const VkRenderingInfo *info) {
    static int count;
    if (!logging(&count)) return;
    const VkRenderingAttachmentInfo *depth = info->pDepthAttachment;
    fprintf(stderr, "depth: rendering %ux%u, %u colour, depth %s load %d store %d clear %.2f, stencil %s\n",
            info->renderArea.extent.width, info->renderArea.extent.height, info->colorAttachmentCount,
            !depth ? "none" : depth->imageView ? "attached" : "without a view", depth ? (int)depth->loadOp : -1,
            depth ? (int)depth->storeOp : -1, depth ? depth->clearValue.depthStencil.depth : -1.0f,
            info->pStencilAttachment ? "attached" : "none");
}

void vkCmdBeginRendering(VkCommandBuffer commands, const VkRenderingInfo *info) {
    log_rendering(info);
    mdh_vkCmdBeginRendering(commands, info);
}

void vkCmdBeginRenderingKHR(VkCommandBuffer commands, const VkRenderingInfo *info) {
    log_rendering(info);
    mdh_vkCmdBeginRenderingKHR(commands, info);
}

#define SETTING(name, type, label)                                  \
    void name(VkCommandBuffer commands, type value) {               \
        static int count;                                           \
        if (logging(&count)) fprintf(stderr, "depth: " label " %d\n", (int)value); \
        mdh_##name(commands, value);                                \
    }
SETTING(vkCmdSetDepthTestEnable, VkBool32, "test")
SETTING(vkCmdSetDepthTestEnableEXT, VkBool32, "test (EXT)")
SETTING(vkCmdSetDepthWriteEnable, VkBool32, "write")
SETTING(vkCmdSetDepthWriteEnableEXT, VkBool32, "write (EXT)")
SETTING(vkCmdSetDepthCompareOp, VkCompareOp, "compare")
SETTING(vkCmdSetDepthCompareOpEXT, VkCompareOp, "compare (EXT)")
