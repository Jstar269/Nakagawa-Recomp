/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* hdr_pass.c - see hdr_pass.h. */
#include "hdr_pass.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_hdr10_spv[] =
#include "hdr10_comp.inc"
;

/* The shader always writes packed words. Only the backing format of the copy changes. */
#define ENCODED_USAGE (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
#define ENCODED_FLAGS (VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT)

#ifdef SR_VIDEOREC_SELFTEST
VkFormat hdr_test_backing;
int hdr_test_limit;
#endif

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
} Img;

typedef struct {
    float nits;
    uint32_t red_high;
} Push;

struct HdrPass {
    VkPhysicalDevice pdev;
    VkDevice dev;
    uint32_t w, h;
    VkFormat encoded_format;
    Img picture, encoded;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    VkPipelineLayout layout;
    VkPipeline pipe;
};

static int img_make(HdrPass *p, Img *im, VkFormat format, VkFormat view_format, VkImageUsageFlags usage) {
    VkImageCreateInfo ii = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    if (format != view_format) ii.flags = ENCODED_FLAGS;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent.width = p->w;
    ii.extent.height = p->h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    /* A handle is stored only once its create succeeded: img_free destroys whatever is stored. */
#ifdef SR_VIDEOREC_SELFTEST
    if (ii.flags && hdr_test_limit == HDR_TEST_IMAGE) return 0;
#endif
    VkImage image = VK_NULL_HANDLE;
    if (vkCreateImage(p->dev, &ii, NULL, &image) != VK_SUCCESS) return 0;
#ifdef SR_VIDEOREC_SELFTEST
    if (im == &p->encoded) hdr_test_backing = ii.format;
#endif
    im->image = image;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(p->dev, image, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(p->pdev, &mp);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && mai.memoryTypeIndex == UINT32_MAX; i++)
        if ((mr.memoryTypeBits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            mai.memoryTypeIndex = i;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(p->dev, &mai, NULL, &memory) != VK_SUCCESS) return 0;
    im->memory = memory;
    if (vkBindImageMemory(p->dev, image, memory, 0) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = view_format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
#ifdef SR_VIDEOREC_SELFTEST
    if ((ii.flags && hdr_test_limit == HDR_TEST_VIEW) ||
        (im == &p->encoded && hdr_test_limit == HDR_TEST_BOTH)) return 0;
#endif
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(p->dev, &vi, NULL, &view) != VK_SUCCESS) return 0;
    im->view = view;
    return 1;
}

static void img_free(HdrPass *p, Img *im) {
    if (im->view) vkDestroyImageView(p->dev, im->view, NULL);
    if (im->image) vkDestroyImage(p->dev, im->image, NULL);
    if (im->memory) vkFreeMemory(p->dev, im->memory, NULL);
    memset(im, 0, sizeof *im);
}

static int fixed_make(HdrPass *p) {
    VkDescriptorSetLayoutBinding b[2];
    memset(b, 0, sizeof b);
    for (uint32_t i = 0; i < 2; i++) {
        b[i].binding = i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dl.bindingCount = 2;
    dl.pBindings = b;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(p->dev, &dl, NULL, &dsl) != VK_SUCCESS) return 0;
    p->dsl = dsl;
    const VkDescriptorPoolSize size = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 };
    VkDescriptorPoolCreateInfo dp = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = 1;
    dp.poolSizeCount = 1;
    dp.pPoolSizes = &size;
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
    mi.codeSize = sizeof k_hdr10_spv;
    mi.pCode = k_hdr10_spv;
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

HdrPass *hdr_create(VkPhysicalDevice physical_device, VkDevice device, uint32_t queue_family,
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
    HdrPass *p = (HdrPass *)calloc(1, sizeof *p);
    if (!p) {
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    p->pdev = physical_device;
    p->dev = device;
    if (!fixed_make(p)) {
        snprintf(error, error_size, "a Vulkan object could not be made");
        hdr_destroy(p);
        return NULL;
    }
    return p;
}

void hdr_destroy(HdrPass *p) {
    if (!p) return;
    img_free(p, &p->picture);
    img_free(p, &p->encoded);
    if (p->pipe) vkDestroyPipeline(p->dev, p->pipe, NULL);
    if (p->layout) vkDestroyPipelineLayout(p->dev, p->layout, NULL);
    if (p->pool) vkDestroyDescriptorPool(p->dev, p->pool, NULL);
    if (p->dsl) vkDestroyDescriptorSetLayout(p->dev, p->dsl, NULL);
    free(p);
}

/* Vulkan 1.1, Format Compatibility Classes and VkImageCreateFlagBits. Both HDR10 formats
 * and R32_UINT are in the 32-bit class. Extended usage lets the view supply storage support.
 * A matching copy avoids asking the driver to copy between formats every frame (#6297). */
static VkFormat encoded_format(HdrPass *p, VkFormat format, uint32_t w, uint32_t h) {
    VkImageFormatProperties props;
    if (format == VK_FORMAT_R32_UINT) return format;
    VkResult r = vkGetPhysicalDeviceImageFormatProperties(p->pdev, format, VK_IMAGE_TYPE_2D,
        VK_IMAGE_TILING_OPTIMAL, ENCODED_USAGE, ENCODED_FLAGS, &props);
#ifdef SR_VIDEOREC_SELFTEST
    if (hdr_test_limit == HDR_TEST_UNSUPPORTED) r = VK_ERROR_FORMAT_NOT_SUPPORTED;
    if (hdr_test_limit == HDR_TEST_WIDTH) props.maxExtent.width = w - 1;
    if (hdr_test_limit == HDR_TEST_HEIGHT) props.maxExtent.height = h - 1;
#endif
    if (r != VK_SUCCESS || w > props.maxExtent.width || h > props.maxExtent.height)
        return VK_FORMAT_R32_UINT;
    return format;
}

/* A driver can accept the format query but refuse the mutable image or its storage view. */
static int encoded_make(HdrPass *p, VkFormat format) {
    p->encoded_format = format;
    if (img_make(p, &p->encoded, format, VK_FORMAT_R32_UINT, ENCODED_USAGE)) return 1;
    if (format == VK_FORMAT_R32_UINT) return 0;
    img_free(p, &p->encoded);
    p->encoded_format = VK_FORMAT_R32_UINT;
    return img_make(p, &p->encoded, VK_FORMAT_R32_UINT, VK_FORMAT_R32_UINT, ENCODED_USAGE);
}

int hdr_resize(HdrPass *p, uint32_t w, uint32_t h, VkFormat format) {
    format = encoded_format(p, format, w, h);
    if (p->picture.view && p->encoded.view && p->w == w && p->h == h &&
        p->encoded_format == format) return 1;
    img_free(p, &p->picture);
    img_free(p, &p->encoded);
    p->w = w;
    p->h = h;
    /* The picture takes every use a swapchain image has (SDL3VK_SWAP_IMAGE_USAGE), and the read. */
    if (!img_make(p, &p->picture, HDR_PICTURE_FORMAT, HDR_PICTURE_FORMAT,
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      VK_IMAGE_USAGE_STORAGE_BIT) ||
        !encoded_make(p, format)) {
        img_free(p, &p->picture);
        img_free(p, &p->encoded);
        return 0;
    }
    const VkDescriptorImageInfo info[2] = {
        { VK_NULL_HANDLE, p->picture.view, VK_IMAGE_LAYOUT_GENERAL },
        { VK_NULL_HANDLE, p->encoded.view, VK_IMAGE_LAYOUT_GENERAL } };
    VkWriteDescriptorSet wr[2];
    memset(wr, 0, sizeof wr);
    for (uint32_t i = 0; i < 2; i++) {
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = p->set;
        wr[i].dstBinding = i;
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr[i].pImageInfo = &info[i];
    }
    vkUpdateDescriptorSets(p->dev, 2, wr, 0, NULL);
    return 1;
}

VkImage hdr_picture(const HdrPass *p) { return p ? p->picture.image : VK_NULL_HANDLE; }
VkImage hdr_encoded(const HdrPass *p) { return p ? p->encoded.image : VK_NULL_HANDLE; }

static VkImageMemoryBarrier img_barrier(VkImage image, VkImageLayout from, VkImageLayout to,
                                        VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    return b;
}

void hdr_begin(HdrPass *p, VkCommandBuffer cmd) {
    /* After the previous frame's encode, which only read the picture. */
    const VkImageMemoryBarrier b = img_barrier(p->picture.image, VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
}

void hdr_encode(HdrPass *p, VkCommandBuffer cmd, VkImage dst, float nits, int red_high) {
    /* Wait for this picture's writes and the previous frame's copy together. */
    const VkImageMemoryBarrier before[] = {
        img_barrier(p->picture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT),
        img_barrier(p->encoded.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                    0, VK_ACCESS_SHADER_WRITE_BIT) };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, NULL, 0, NULL, 2, before);
    const Push push = { nits, red_high ? 1u : 0u };
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->set, 0, NULL);
    vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof push, &push);
    vkCmdDispatch(cmd, (p->w + 7u) / 8u, (p->h + 7u) / 8u, 1);
    const VkImageMemoryBarrier after = img_barrier(p->encoded.image, VK_IMAGE_LAYOUT_GENERAL,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &after);
    VkImageCopy copy;
    memset(&copy, 0, sizeof copy);
    copy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.srcSubresource.layerCount = 1;
    copy.dstSubresource = copy.srcSubresource;
    copy.extent.width = p->w;
    copy.extent.height = p->h;
    copy.extent.depth = 1;
    vkCmdCopyImage(cmd, p->encoded.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
}
