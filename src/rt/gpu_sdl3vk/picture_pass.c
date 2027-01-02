/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* picture_pass.c - see picture_pass.h. */
#include "picture_pass.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_picture_spv[] =
#include "picture_comp.inc"
;

typedef struct {
    int32_t stage, w, h;
    int32_t cell, step, grid_w, grid_h;
    int32_t saturation, glow;
} Push;

/* The shader's Terms: the table, two values a word, then the glow's two grids. */
#define TONE_WORDS 128u
#define TERMS_BYTES ((TONE_WORDS + 2u * PICTURE_GRID_CELLS) * 4u)

struct PicturePass {
    VkPhysicalDevice pdev;
    VkDevice dev;
    int w, h;
    VkImage image;
    VkDeviceMemory image_memory;
    VkImageView view;
    VkBuffer terms;
    VkDeviceMemory terms_memory;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline pipe;
};

static VkDeviceMemory device_memory(PicturePass *p, const VkMemoryRequirements *mr) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(p->pdev, &mp);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr->size;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (!(mr->memoryTypeBits & (1u << i)) ||
            !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) continue;
        mai.memoryTypeIndex = i;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        return vkAllocateMemory(p->dev, &mai, NULL, &memory) == VK_SUCCESS ? memory : VK_NULL_HANDLE;
    }
    return VK_NULL_HANDLE;
}

static void image_free(PicturePass *p) {
    if (p->view) vkDestroyImageView(p->dev, p->view, NULL);
    if (p->image) vkDestroyImage(p->dev, p->image, NULL);
    if (p->image_memory) vkFreeMemory(p->dev, p->image_memory, NULL);
    p->view = VK_NULL_HANDLE;
    p->image = VK_NULL_HANDLE;
    p->image_memory = VK_NULL_HANDLE;
    p->w = p->h = 0;
}

/* A handle is stored only once its create succeeded: the frees destroy whatever is stored. */
static int image_make(PicturePass *p, int w, int h) {
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(p->dev, &ii, NULL, &image) != VK_SUCCESS) return 0;
    p->image = image;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(p->dev, image, &mr);
    p->image_memory = device_memory(p, &mr);
    if (!p->image_memory || vkBindImageMemory(p->dev, image, p->image_memory, 0) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ii.format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(p->dev, &vi, NULL, &view) != VK_SUCCESS) return 0;
    p->view = view;
    p->w = w;
    p->h = h;
    return 1;
}

static int terms_make(PicturePass *p) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = TERMS_BYTES;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    if (vkCreateBuffer(p->dev, &bi, NULL, &buffer) != VK_SUCCESS) return 0;
    p->terms = buffer;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(p->dev, buffer, &mr);
    p->terms_memory = device_memory(p, &mr);
    return p->terms_memory && vkBindBufferMemory(p->dev, buffer, p->terms_memory, 0) == VK_SUCCESS;
}

static int fixed_make(PicturePass *p) {
    if (!terms_make(p)) return 0;
    static const VkDescriptorType types[2] = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
    VkDescriptorSetLayoutBinding b[2];
    VkDescriptorPoolSize sizes[2];
    memset(b, 0, sizeof b);
    for (uint32_t i = 0; i < 2; i++) {
        b[i].binding = i;
        b[i].descriptorType = sizes[i].type = types[i];
        b[i].descriptorCount = sizes[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dl.bindingCount = 2;
    dl.pBindings = b;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(p->dev, &dl, NULL, &dsl) != VK_SUCCESS) return 0;
    p->dsl = dsl;
    VkDescriptorPoolCreateInfo dp = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = 1;
    dp.poolSizeCount = 2;
    dp.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(p->dev, &dp, NULL, &pool) != VK_SUCCESS) return 0;
    p->pool = pool;
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &p->dsl;
    if (vkAllocateDescriptorSets(p->dev, &ai, &p->set) != VK_SUCCESS) return 0;

    const VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof(Push) };
    VkPipelineLayoutCreateInfo pl = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &p->dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(p->dev, &pl, NULL, &layout) != VK_SUCCESS) return 0;
    p->layout = layout;

    VkShaderModuleCreateInfo mi = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = sizeof k_picture_spv;
    mi.pCode = k_picture_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(p->dev, &mi, NULL, &module) != VK_SUCCESS) return 0;
    VkComputePipelineCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    pi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.module = module;
    pi.stage.pName = "main";
    pi.layout = layout;
    VkPipeline pipe = VK_NULL_HANDLE;
    const VkResult r = vkCreateComputePipelines(p->dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe);
    vkDestroyShaderModule(p->dev, module, NULL);
    if (r != VK_SUCCESS) return 0;
    p->pipe = pipe;
    return 1;
}

PicturePass *picture_create(VkPhysicalDevice physical_device, VkDevice device, uint32_t queue_family,
                            char *error, size_t error_size) {
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &n, NULL);
    VkQueueFamilyProperties *qf = n ? (VkQueueFamilyProperties *)calloc(n, sizeof *qf) : NULL;
    if (qf) vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &n, qf);
    const int compute = qf && queue_family < n && (qf[queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT);
    free(qf);
    if (!compute) {
        snprintf(error, error_size, "the graphics queue has no compute");
        return NULL;
    }
    PicturePass *p = (PicturePass *)calloc(1, sizeof *p);
    if (!p) {
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    p->pdev = physical_device;
    p->dev = device;
    if (!fixed_make(p)) {
        snprintf(error, error_size, "a Vulkan object could not be made");
        picture_destroy(p);
        return NULL;
    }
    return p;
}

void picture_destroy(PicturePass *p) {
    if (!p) return;
    image_free(p);
    if (p->pipe) vkDestroyPipeline(p->dev, p->pipe, NULL);
    if (p->layout) vkDestroyPipelineLayout(p->dev, p->layout, NULL);
    if (p->pool) vkDestroyDescriptorPool(p->dev, p->pool, NULL);
    if (p->dsl) vkDestroyDescriptorSetLayout(p->dev, p->dsl, NULL);
    if (p->terms) vkDestroyBuffer(p->dev, p->terms, NULL);
    if (p->terms_memory) vkFreeMemory(p->dev, p->terms_memory, NULL);
    free(p);
}

int picture_fits(const PicturePass *p, int w, int h) { return p->view && w <= p->w && h <= p->h; }

int picture_resize(PicturePass *p, int w, int h) {
    if (picture_fits(p, w, h)) return 1;
    const int make_w = w > p->w ? w : p->w, make_h = h > p->h ? h : p->h;
    image_free(p);
    if (!image_make(p, make_w, make_h)) {
        image_free(p);
        return 0;
    }
    const VkDescriptorImageInfo image = { VK_NULL_HANDLE, p->view, VK_IMAGE_LAYOUT_GENERAL };
    const VkDescriptorBufferInfo terms = { p->terms, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet wr[2];
    memset(wr, 0, sizeof wr);
    for (uint32_t i = 0; i < 2; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = p->set;
        wr[i].dstBinding = i;
        wr[i].descriptorCount = 1;
    }
    wr[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr[0].pImageInfo = &image;
    wr[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wr[1].pBufferInfo = &terms;
    vkUpdateDescriptorSets(p->dev, 2, wr, 0, NULL);
    return 1;
}

static void image_barrier(PicturePass *p, VkCommandBuffer cmd, VkImageLayout from, VkImageLayout to,
                          VkPipelineStageFlags src_stage, VkAccessFlags src_access,
                          VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = p->image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

static void terms_barrier(PicturePass *p, VkCommandBuffer cmd, VkPipelineStageFlags src_stage,
                          VkAccessFlags src_access, VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
    VkBufferMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = p->terms;
    b.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 1, &b, 0, NULL);
}

static void run_stage(PicturePass *p, VkCommandBuffer cmd, Push *push, int stage) {
    push->stage = stage;
    vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof *push, push);
    const int w = stage < 3 ? push->grid_w : push->w, h = stage < 3 ? push->grid_h : push->h;
    vkCmdDispatch(cmd, ((uint32_t)w + 7u) / 8u, ((uint32_t)h + 7u) / 8u, 1);
}

VkImage picture_record(PicturePass *p, VkCommandBuffer cmd, VkImage src, int w, int h,
                       const PictureTerms *terms) {
    /* After the previous frame, whose last steps read the table and the grids in the shader and
     * copied the image into its window. */
    terms_barrier(p, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    image_barrier(p, cmd, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                  VK_ACCESS_TRANSFER_WRITE_BIT);
    uint32_t tone[TONE_WORDS];
    for (uint32_t i = 0; i < TONE_WORDS; i++)
        tone[i] = (uint32_t)terms->tone[2 * i] | (uint32_t)terms->tone[2 * i + 1] << 16;
    vkCmdUpdateBuffer(cmd, p->terms, 0, sizeof tone, tone);
    /* A blit, not a copy: a movie or a software-rendered frame is B8G8R8A8. */
    VkImageBlit blit;
    memset(&blit, 0, sizeof blit);
    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[1].x = w;
    blit.srcOffsets[1].y = h;
    blit.srcOffsets[1].z = 1;
    blit.dstOffsets[1] = blit.srcOffsets[1];
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p->image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    terms_barrier(p, cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    image_barrier(p, cmd, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    const PictureGrid g = picture_grid(w, h);
    Push push = { 0, w, h, g.cell, g.step, g.w, g.h, terms->saturation, terms->glow };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->set, 0, NULL);
    for (int stage = terms->glow ? 0 : 3; stage < 4; stage++) {
        run_stage(p, cmd, &push, stage);
        if (stage < 3)
            terms_barrier(p, cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }
    image_barrier(p, cmd, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    return p->image;
}
