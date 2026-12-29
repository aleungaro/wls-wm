#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "quad_vert_spv.h"
#include "quad_frag_spv.h"

struct push_constants {
    float rect[4];
    float viewport[2];
    float radius_bw[2];
    float color[4];
    float uv_rect[4];
    uint32_t mode;
    uint32_t opaque;
    uint32_t pad0;
    uint32_t pad1;
};

static uint32_t find_mem_type(VkPhysicalDevice pd, uint32_t type_bits,
                              VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

static void img_barrier(VkCommandBuffer cmd, VkImage img,
                        VkImageLayout old_l, VkImageLayout new_l,
                        VkAccessFlags src_acc, VkAccessFlags dst_acc,
                        VkPipelineStageFlags src_stg, VkPipelineStageFlags dst_stg) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_acc,
        .dstAccessMask = dst_acc,
        .oldLayout = old_l,
        .newLayout = new_l,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd, src_stg, dst_stg, 0, 0, NULL, 0, NULL, 1, &b);
}

int main(void) {
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "wls-wm-vk-smoke",
        .applicationVersion = VK_MAKE_VERSION(0, 22, 0),
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };

    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS || inst == VK_NULL_HANDLE) {
        printf("[SKIP] Vulkan smoke test: vkCreateInstance unavailable (VkResult=%d)\n", (int)r);
        return 0;
    }

    uint32_t dev_cnt = 0;
    r = vkEnumeratePhysicalDevices(inst, &dev_cnt, NULL);
    if (r != VK_SUCCESS || dev_cnt == 0) {
        printf("[SKIP] Vulkan smoke test: no Vulkan/Lavapipe physical device available\n");
        vkDestroyInstance(inst, NULL);
        return 0;
    }

    VkPhysicalDevice *devs = calloc(dev_cnt, sizeof(*devs));
    assert(devs != NULL);
    assert(vkEnumeratePhysicalDevices(inst, &dev_cnt, devs) == VK_SUCCESS);

    /* Prefer CPU/Lavapipe device when running headless smoke if present, else first graphics device */
    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    uint32_t gfx_family = UINT32_MAX;
    char chosen_name[256] = { 0 };
    for (uint32_t i = 0; i < dev_cnt; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devs[i], &props);
        uint32_t qcnt = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, NULL);
        if (qcnt == 0) continue;
        VkQueueFamilyProperties *qps = calloc(qcnt, sizeof(*qps));
        assert(qps != NULL);
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, qps);
        uint32_t found_q = UINT32_MAX;
        for (uint32_t q = 0; q < qcnt; q++) {
            if (qps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                found_q = q;
                break;
            }
        }
        free(qps);
        if (found_q == UINT32_MAX) continue;
        if (chosen == VK_NULL_HANDLE || props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
            chosen = devs[i];
            gfx_family = found_q;
            snprintf(chosen_name, sizeof(chosen_name), "%s", props.deviceName);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) break;
        }
    }
    free(devs);

    if (chosen == VK_NULL_HANDLE || gfx_family == UINT32_MAX) {
        printf("[SKIP] Vulkan smoke test: no graphics queue family found\n");
        vkDestroyInstance(inst, NULL);
        return 0;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = gfx_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = VK_NULL_HANDLE;
    r = vkCreateDevice(chosen, &dci, NULL, &dev);
    if (r != VK_SUCCESS || dev == VK_NULL_HANDLE) {
        printf("[SKIP] Vulkan smoke test: vkCreateDevice failed on '%s' (VkResult=%d)\n",
               chosen_name, (int)r);
        vkDestroyInstance(inst, NULL);
        return 0;
    }

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, gfx_family, 0, &queue);

    /* 1. Validate embedded SPIR-V vertex & fragment shaders */
    uint32_t *vcode = malloc(quad_vert_spv_len);
    uint32_t *fcode = malloc(quad_frag_spv_len);
    assert(vcode != NULL && fcode != NULL);
    memcpy(vcode, quad_vert_spv, quad_vert_spv_len);
    memcpy(fcode, quad_frag_spv, quad_frag_spv_len);

    VkShaderModuleCreateInfo vsci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = quad_vert_spv_len,
        .pCode = vcode,
    };
    VkShaderModule vmod = VK_NULL_HANDLE;
    assert(vkCreateShaderModule(dev, &vsci, NULL, &vmod) == VK_SUCCESS);

    VkShaderModuleCreateInfo fsci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = quad_frag_spv_len,
        .pCode = fcode,
    };
    VkShaderModule fmod = VK_NULL_HANDLE;
    assert(vkCreateShaderModule(dev, &fsci, NULL, &fmod) == VK_SUCCESS);
    free(vcode);
    free(fcode);

    /* 2. Build render pass + graphics pipeline matching src/vk_render.c */
    const uint32_t W = 64, H = 64;
    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;

    VkAttachmentDescription att = {
        .format = fmt,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &ref,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &att,
        .subpassCount = 1, .pSubpasses = &sub,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    assert(vkCreateRenderPass(dev, &rpci, NULL, &rp) == VK_SUCCESS);

    VkDescriptorSetLayoutBinding bind = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &bind,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    assert(vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl) == VK_SUCCESS);

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = sizeof(struct push_constants),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout playout = VK_NULL_HANDLE;
    assert(vkCreatePipelineLayout(dev, &plci, NULL, &playout) == VK_SUCCESS);

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vmod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fmod, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState cba = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba,
    };
    VkDynamicState dstates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dstates,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pColorBlendState = &cb,
        .pDynamicState = &dyn, .layout = playout, .renderPass = rp,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    assert(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe) == VK_SUCCESS);

    /* 3. Create offscreen render target, sampled SHM texture, staging buffer, and readback buffer */
    VkImageCreateInfo rt_ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = { W, H, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage rt_img = VK_NULL_HANDLE;
    assert(vkCreateImage(dev, &rt_ci, NULL, &rt_img) == VK_SUCCESS);
    VkMemoryRequirements rt_mr;
    vkGetImageMemoryRequirements(dev, rt_img, &rt_mr);
    uint32_t rt_mt = find_mem_type(chosen, rt_mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert(rt_mt != UINT32_MAX);
    VkMemoryAllocateInfo rt_mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = rt_mr.size, .memoryTypeIndex = rt_mt,
    };
    VkDeviceMemory rt_mem = VK_NULL_HANDLE;
    assert(vkAllocateMemory(dev, &rt_mai, NULL, &rt_mem) == VK_SUCCESS);
    assert(vkBindImageMemory(dev, rt_img, rt_mem, 0) == VK_SUCCESS);

    VkImageViewCreateInfo rt_vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = rt_img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    VkImageView rt_view = VK_NULL_HANDLE;
    assert(vkCreateImageView(dev, &rt_vci, NULL, &rt_view) == VK_SUCCESS);

    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1, .pAttachments = &rt_view,
        .width = W, .height = H, .layers = 1,
    };
    VkFramebuffer fb = VK_NULL_HANDLE;
    assert(vkCreateFramebuffer(dev, &fbci, NULL, &fb) == VK_SUCCESS);

    VkImageCreateInfo tex_ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = fmt, .extent = { 16, 16, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage tex_img = VK_NULL_HANDLE;
    assert(vkCreateImage(dev, &tex_ci, NULL, &tex_img) == VK_SUCCESS);
    VkMemoryRequirements tex_mr;
    vkGetImageMemoryRequirements(dev, tex_img, &tex_mr);
    uint32_t tex_mt = find_mem_type(chosen, tex_mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    assert(tex_mt != UINT32_MAX);
    VkMemoryAllocateInfo tex_mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = tex_mr.size, .memoryTypeIndex = tex_mt,
    };
    VkDeviceMemory tex_mem = VK_NULL_HANDLE;
    assert(vkAllocateMemory(dev, &tex_mai, NULL, &tex_mem) == VK_SUCCESS);
    assert(vkBindImageMemory(dev, tex_img, tex_mem, 0) == VK_SUCCESS);

    VkImageViewCreateInfo tex_vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = tex_img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    VkImageView tex_view = VK_NULL_HANDLE;
    assert(vkCreateImageView(dev, &tex_vci, NULL, &tex_view) == VK_SUCCESS);

    VkSamplerCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    VkSampler sampler = VK_NULL_HANDLE;
    assert(vkCreateSampler(dev, &smci, NULL, &sampler) == VK_SUCCESS);

    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &dps,
    };
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    assert(vkCreateDescriptorPool(dev, &dpci, NULL, &dpool) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl,
    };
    VkDescriptorSet dset = VK_NULL_HANDLE;
    assert(vkAllocateDescriptorSets(dev, &dsai, &dset) == VK_SUCCESS);
    VkDescriptorImageInfo dii = { sampler, tex_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wds = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = dset, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &dii,
    };
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

    /* Shared host-visible buffer for SHM staging upload (offset 0) & readback (offset 4096) */
    const VkDeviceSize readback_off = 4096;
    const VkDeviceSize buf_sz = readback_off + (VkDeviceSize)W * H * 4ULL;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = buf_sz,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer xfer_buf = VK_NULL_HANDLE;
    assert(vkCreateBuffer(dev, &bci, NULL, &xfer_buf) == VK_SUCCESS);
    VkMemoryRequirements bmr;
    vkGetBufferMemoryRequirements(dev, xfer_buf, &bmr);
    uint32_t bmt = find_mem_type(chosen, bmr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                 VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    assert(bmt != UINT32_MAX);
    VkMemoryAllocateInfo bmai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = bmr.size, .memoryTypeIndex = bmt,
    };
    VkDeviceMemory xfer_mem = VK_NULL_HANDLE;
    assert(vkAllocateMemory(dev, &bmai, NULL, &xfer_mem) == VK_SUCCESS);
    assert(vkBindBufferMemory(dev, xfer_buf, xfer_mem, 0) == VK_SUCCESS);
    void *mapped = NULL;
    assert(vkMapMemory(dev, xfer_mem, 0, VK_WHOLE_SIZE, 0, &mapped) == VK_SUCCESS);

    /* 4. Record & submit 2 frames: SHM staging upload -> textured + SDF draw -> readback */
    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = gfx_family,
    };
    VkCommandPool cpool = VK_NULL_HANDLE;
    assert(vkCreateCommandPool(dev, &cpci, NULL, &cpool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    assert(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS);
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence = VK_NULL_HANDLE;
    assert(vkCreateFence(dev, &fci, NULL, &fence) == VK_SUCCESS);

    const uint32_t expected_colors[2] = { 0xFF2288EEu, 0xFF33CC66u };
    for (int frame = 0; frame < 2; frame++) {
        uint32_t *stage_px = (uint32_t *)mapped;
        for (uint32_t i = 0; i < 16u * 16u; i++) {
            stage_px[i] = expected_colors[frame];
        }
        assert(vkResetFences(dev, 1, &fence) == VK_SUCCESS);
        assert(vkResetCommandBuffer(cmd, 0) == VK_SUCCESS);
        VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        assert(vkBeginCommandBuffer(cmd, &cbbi) == VK_SUCCESS);

        img_barrier(cmd, tex_img,
                    frame == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    frame == 0 ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy up = {
            .bufferOffset = 0,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { 16, 16, 1 },
        };
        vkCmdCopyBufferToImage(cmd, xfer_buf, tex_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
        img_barrier(cmd, tex_img,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

        VkClearValue clear = { .color = { { 0.08f, 0.09f, 0.12f, 1.0f } } };
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = rp, .framebuffer = fb,
            .renderArea = { { 0, 0 }, { W, H } },
            .clearValueCount = 1, .pClearValues = &clear,
        };
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        VkViewport viewport = { 0.0f, 0.0f, (float)W, (float)H, 0.0f, 1.0f };
        VkRect2D scissor = { { 0, 0 }, { W, H } };
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);

        /* Textured quad covering left half (x=4..36, y=4..60) */
        struct push_constants pc_tex = {
            .rect = { 4.0f, 4.0f, 32.0f, 56.0f },
            .viewport = { (float)W, (float)H },
            .radius_bw = { 0.0f, 0.0f },
            .color = { 1.0f, 1.0f, 1.0f, 1.0f },
            .uv_rect = { 0.0f, 0.0f, 1.0f, 1.0f },
            .mode = 0, .opaque = 1,
        };
        vkCmdPushConstants(cmd, playout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(pc_tex), &pc_tex);
        vkCmdDraw(cmd, 6, 1, 0, 0);

        /* SDF solid rect covering right half (x=40..60, y=10..54) */
        struct push_constants pc_sdf = {
            .rect = { 40.0f, 10.0f, 20.0f, 44.0f },
            .viewport = { (float)W, (float)H },
            .radius_bw = { 4.0f, 0.0f },
            .color = { 1.0f, 0.5f, 0.0f, 1.0f },
            .uv_rect = { 0.0f, 0.0f, 1.0f, 1.0f },
            .mode = 1, .opaque = 0,
        };
        vkCmdPushConstants(cmd, playout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(pc_sdf), &pc_sdf);
        vkCmdDraw(cmd, 6, 1, 0, 0);
        vkCmdEndRenderPass(cmd);

        VkBufferImageCopy rb = {
            .bufferOffset = readback_off,
            .bufferRowLength = W, .bufferImageHeight = H,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { W, H, 1 },
        };
        vkCmdCopyImageToBuffer(cmd, rt_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, xfer_buf, 1, &rb);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);

        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &cmd,
        };
        assert(vkQueueSubmit(queue, 1, &si, fence) == VK_SUCCESS);
        assert(vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ULL) == VK_SUCCESS);

        const uint32_t *out_px = (const uint32_t *)((const uint8_t *)mapped + readback_off);
        uint32_t tex_sample = out_px[20 * W + 20];
        uint32_t sdf_sample = out_px[32 * W + 50];
        assert(tex_sample == expected_colors[frame]);
        /* SDF pixel at (50, 32) should have high R (byte 2 in BGRA) and low B (byte 0) */
        assert(((sdf_sample >> 16) & 0xFFu) >= 240u);
        assert((sdf_sample & 0xFFu) <= 10u);
    }

    vkDeviceWaitIdle(dev);
    vkDestroyFence(dev, fence, NULL);
    vkDestroyCommandPool(dev, cpool, NULL);
    vkUnmapMemory(dev, xfer_mem);
    vkDestroyBuffer(dev, xfer_buf, NULL);
    vkFreeMemory(dev, xfer_mem, NULL);
    vkDestroyDescriptorPool(dev, dpool, NULL);
    vkDestroySampler(dev, sampler, NULL);
    vkDestroyImageView(dev, tex_view, NULL);
    vkDestroyImage(dev, tex_img, NULL);
    vkFreeMemory(dev, tex_mem, NULL);
    vkDestroyFramebuffer(dev, fb, NULL);
    vkDestroyImageView(dev, rt_view, NULL);
    vkDestroyImage(dev, rt_img, NULL);
    vkFreeMemory(dev, rt_mem, NULL);
    vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, playout, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyRenderPass(dev, rp, NULL);
    vkDestroyShaderModule(dev, fmod, NULL);
    vkDestroyShaderModule(dev, vmod, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);

    printf("[PASS] Vulkan headless render-pass + SHM staging upload/readback smoke test passed on '%s'\n",
           chosen_name);
    return 0;
}
