/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace_smooth.c - see ace_smooth.h.
 *
 * Every frame: the source is blitted into one of two private images with mips; a three-level
 * search over the mips fills three vector grids; the compose pass writes the in-between at the
 * frame's size. The grids are fixed, so the search costs the same at any render scale.
 *
 * With ace_smooth_record_aux, each frame also keeps its HUD mask (a bit per guest pixel, carried
 * in the command buffer) and a private R16 copy of its depth (D16 -> buffer -> R16). The passes
 * read them only when both frames of the pair have them.
 *
 * The images are reused by the frames in flight, on one queue: each pass's barriers order it
 * after the previous present's use, and nothing here waits for the GPU except a size change.
 *
 * After the compose pass a measure pass (ace_measure.comp) reads the pair and the in-between and
 * adds up how far the in-between moved what changed, into a host-visible ring of records, one per
 * in-between (ace_smooth_motion). It only reads the images, so the in-between is the same either way.
 */
#include "ace_smooth.h"
#include "ace_hud.h"      /* ace_hud_depth_float: the depth format of the copies (#2051) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_match_spv[] =
#include "ace_match_comp.inc"
;
static const uint32_t k_compose_spv[] =
#include "ace_compose_comp.inc"
;
static const uint32_t k_measure_spv[] =
#include "ace_measure_comp.inc"
;

#define LEVELS 3
#define FIELD_FORMAT VK_FORMAT_R16G16B16A16_SFLOAT
#define FRAME_FORMAT VK_FORMAT_R8G8B8A8_UNORM
/* The search's sharpest level looks at a frame 480 samples wide, whatever the render scale; a
 * block is 4 of those, and the coarsest level reaches about 64 of them between two frames. */
#define SEARCH_W 480
static const struct { int cols, rows, down, window, range; } k_level[LEVELS] = {
    { 30, 17, 4, 8, 8 },
    { 60, 34, 2, 6, 2 },
    { 120, 68, 1, 6, 1 },
};
/* A cut: this share of the middle grid fits nothing or is torn from its neighbours. */
#define CUT_LEVEL 1
#define CUT_NUM 1
#define CUT_DEN 3

/* MatchPush.aux and ComposePush.aux: which of the pair's extra inputs the passes read. */
#define AUX_HUD 1
#define AUX_DEPTH 2

typedef struct {
    int32_t grid[2];
    float texel[2];
    float lod;
    int32_t window, range, first, count_bad;
    int32_t aux;
} MatchPush;

typedef struct {
    int32_t size[2];
    uint32_t cut_blocks;
    uint32_t aux;
    float position;
} ComposePush;
typedef char ace_push_fits[sizeof(ComposePush) <= sizeof(MatchPush) ? 1 : -1];

typedef struct {
    int32_t size[2];
    uint32_t slot;
} MeasurePush;
typedef char ace_measure_push_fits[sizeof(MeasurePush) <= sizeof(MatchPush) ? 1 : -1];

/* A motion record: the seven AceSmoothMotion counters, then the serial's low 32 bits. */
#define MOTION_WORDS 8u
#define MOTION_SERIAL_WORD 7u
#define MOTION_BYTES (MOTION_WORDS * 4u)

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    VkImageLayout layout;
} Img;

/* What a show pass changes on the host (ace_smooth_begin), kept so that a pass whose command
 * buffer is never submitted can be undone (ace_smooth_discard): which frame is newest, what each
 * frame has, the layouts the images are tracked in, the pair counts and the serial. */
typedef struct {
    int valid;
    uint32_t epoch;                /* AceBetween.epoch when the images part was kept */
    int cur, searched;
    int have[2], have_mask[2], have_depth[2];
    VkImageLayout frame[2], depth[2], field[LEVELS], out;
    uint64_t pairs, pairs_mask, pairs_depth, depth_refused, serial;
} AceUndo;

struct AceBetween {
    AceSmoothInit init;
    VkDevice dev;
    int w, h, mips;
    int fail_w, fail_h;      /* the size whose images could not be made: not tried again */
    uint32_t max_dim;        /* the device's maxImageDimension2D */
    int cur;                 /* the newest frame */
    int searched;            /* the field and cut count belong to this pair */
    int have[2];
    Img frame[2];
    Img field[LEVELS];
    Img out;
    /* Per frame, like frame[]: the HUD mask and the depth copy, and whether the frame had them. */
    VkBuffer mask[2];
    VkDeviceMemory mask_memory[2];
    int have_mask[2];
    Img depth[2];
    int have_depth[2];
    /* What the pairs ran with (AceSmoothAuxStats' pair counts). */
    uint64_t pairs, pairs_mask, pairs_depth, depth_refused;
    VkBuffer zstage;               /* depth texels on their way into depth[] (D16, or D32: ace_hud_depth_float) */
    int zfloat;                    /* 1: depth[] is R32_SFLOAT and zstage holds D32 texels */
    VkDeviceMemory zstage_memory;
    VkBuffer stats;
    VkDeviceMemory stats_memory;
    /* The motion ring: ACE_SMOOTH_MOTION_RING records, mapped for the host to read. */
    VkBuffer motion;
    VkDeviceMemory motion_memory;
    const volatile uint32_t *motion_map;
    /* Two timestamps for each record of the ring, around the in-between's own passes; NULL when the
     * queue has no timestamps. */
    VkQueryPool times;
    double time_unit_ns;
    uint64_t time_mask;
    uint64_t serial;               /* the newest in-between's, 0 before the first */
    uint32_t epoch;                /* counts sized_free: the sized images were freed (or remade) */
    AceUndo undo;
    VkSampler linear, nearest;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    /* [old frame index][pass]: pass 0..2 the levels, 3 compose. */
    VkDescriptorSet sets[2][LEVELS + 1];
    VkPipelineLayout layout;
    VkPipeline match, compose, measure;
    VkShaderModule match_mod, compose_mod, measure_mod;

    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
#define ACE_FN(name) PFN_vk##name name
    ACE_FN(CreateImage); ACE_FN(DestroyImage); ACE_FN(GetImageMemoryRequirements);
    ACE_FN(AllocateMemory); ACE_FN(FreeMemory); ACE_FN(BindImageMemory); ACE_FN(BindBufferMemory);
    ACE_FN(CreateImageView); ACE_FN(DestroyImageView); ACE_FN(CreateBuffer); ACE_FN(DestroyBuffer);
    ACE_FN(GetBufferMemoryRequirements); ACE_FN(CreateSampler); ACE_FN(DestroySampler);
    ACE_FN(CreateDescriptorSetLayout); ACE_FN(DestroyDescriptorSetLayout);
    ACE_FN(CreateDescriptorPool); ACE_FN(DestroyDescriptorPool); ACE_FN(AllocateDescriptorSets);
    ACE_FN(UpdateDescriptorSets); ACE_FN(CreatePipelineLayout); ACE_FN(DestroyPipelineLayout);
    ACE_FN(CreateShaderModule); ACE_FN(DestroyShaderModule); ACE_FN(CreateComputePipelines);
    ACE_FN(DestroyPipeline); ACE_FN(DeviceWaitIdle);
    ACE_FN(CmdPipelineBarrier); ACE_FN(CmdBlitImage); ACE_FN(CmdBindPipeline);
    ACE_FN(CmdBindDescriptorSets); ACE_FN(CmdPushConstants); ACE_FN(CmdDispatch);
    ACE_FN(CmdFillBuffer); ACE_FN(CmdUpdateBuffer); ACE_FN(CmdCopyImageToBuffer);
    ACE_FN(CmdCopyBufferToImage); ACE_FN(MapMemory);
    ACE_FN(CreateQueryPool); ACE_FN(DestroyQueryPool); ACE_FN(CmdResetQueryPool);
    ACE_FN(CmdWriteTimestamp); ACE_FN(GetQueryPoolResults);
#undef ACE_FN
};

static void set_error(char *error, size_t cap, const char *text) {
    if (error && cap) snprintf(error, cap, "%s", text);
}

static uint32_t memory_type_with(AceBetween *s, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    s->GetPhysicalDeviceMemoryProperties(s->init.physical_device, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    }
    return UINT32_MAX;
}

static uint32_t memory_type(AceBetween *s, uint32_t bits) {
    return memory_type_with(s, bits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
}

static int img_make(AceBetween *s, Img *im, VkFormat format, int w, int h, int mips,
                    VkImageUsageFlags usage) {
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = (uint32_t)mips;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    /* Each handle is stored only once its create succeeded: Vulkan leaves a failed create's output
       undefined, and img_free destroys whatever is stored. */
    VkImage image = VK_NULL_HANDLE;
    if (s->CreateImage(s->dev, &ii, NULL, &image) != VK_SUCCESS) return 0;
    im->image = image;
    VkMemoryRequirements mr;
    s->GetImageMemoryRequirements(s->dev, im->image, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type(s, mr.memoryTypeBits) };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (mai.memoryTypeIndex == UINT32_MAX ||
        s->AllocateMemory(s->dev, &mai, NULL, &memory) != VK_SUCCESS) return 0;
    im->memory = memory;
    if (s->BindImageMemory(s->dev, im->image, im->memory, 0) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof(vi));
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = im->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = (uint32_t)mips;
    vi.subresourceRange.layerCount = 1;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageView view = VK_NULL_HANDLE;
    if (s->CreateImageView(s->dev, &vi, NULL, &view) != VK_SUCCESS) return 0;
    im->view = view;
    return 1;
}

static void img_free(AceBetween *s, Img *im) {
    if (im->view) s->DestroyImageView(s->dev, im->view, NULL);
    if (im->image) s->DestroyImage(s->dev, im->image, NULL);
    if (im->memory) s->FreeMemory(s->dev, im->memory, NULL);
    memset(im, 0, sizeof(*im));
}

static int buf_make(AceBetween *s, VkBuffer *buf, VkDeviceMemory *mem, VkDeviceSize size,
                    VkBufferUsageFlags usage) {
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage;
    /* Stored only once made, as img_make stores its handles. */
    VkBuffer made = VK_NULL_HANDLE;
    if (s->CreateBuffer(s->dev, &bi, NULL, &made) != VK_SUCCESS) return 0;
    *buf = made;
    VkMemoryRequirements mr;
    s->GetBufferMemoryRequirements(s->dev, *buf, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type(s, mr.memoryTypeBits) };
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (mai.memoryTypeIndex == UINT32_MAX ||
        s->AllocateMemory(s->dev, &mai, NULL, &memory) != VK_SUCCESS) return 0;
    *mem = memory;
    return s->BindBufferMemory(s->dev, *buf, *mem, 0) == VK_SUCCESS;
}

/* The motion ring, host-visible and coherent, mapped for good, and zeroed: no record carries a
 * serial before the GPU writes one. */
static int motion_make(AceBetween *s) {
    VkDeviceSize size = (VkDeviceSize)ACE_SMOOTH_MOTION_RING * MOTION_BYTES;
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer motion = VK_NULL_HANDLE;   /* stored only once made, as buf_make's */
    if (s->CreateBuffer(s->dev, &bi, NULL, &motion) != VK_SUCCESS) return 0;
    s->motion = motion;
    VkMemoryRequirements mr;
    s->GetBufferMemoryRequirements(s->dev, s->motion, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type_with(s, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    void *map = NULL;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    if (mai.memoryTypeIndex == UINT32_MAX ||
        s->AllocateMemory(s->dev, &mai, NULL, &memory) != VK_SUCCESS) return 0;
    s->motion_memory = memory;
    if (s->BindBufferMemory(s->dev, s->motion, s->motion_memory, 0) != VK_SUCCESS ||
        s->MapMemory(s->dev, s->motion_memory, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) return 0;
    memset(map, 0, (size_t)size);
    s->motion_map = (const volatile uint32_t *)map;
    return 1;
}

static void buf_free(AceBetween *s, VkBuffer *buf, VkDeviceMemory *mem) {
    if (*buf) s->DestroyBuffer(s->dev, *buf, NULL);
    if (*mem) s->FreeMemory(s->dev, *mem, NULL);
    *buf = VK_NULL_HANDLE;
    *mem = VK_NULL_HANDLE;
}

static void sized_free(AceBetween *s) {
    for (int i = 0; i < 2; i++) {
        img_free(s, &s->frame[i]);
        img_free(s, &s->depth[i]);
        s->have[i] = s->have_mask[i] = s->have_depth[i] = 0;
    }
    for (int i = 0; i < LEVELS; i++) img_free(s, &s->field[i]);
    img_free(s, &s->out);
    buf_free(s, &s->zstage, &s->zstage_memory);
    s->w = s->h = 0;
    s->epoch++;
}

/* Keeps what the sized images are tracked as, for ace_smooth_discard. */
static void undo_keep_images(AceBetween *s) {
    AceUndo *u = &s->undo;
    u->epoch = s->epoch;
    u->cur = s->cur;
    u->searched = s->searched;
    for (int i = 0; i < 2; i++) {
        u->have[i] = s->have[i];
        u->have_mask[i] = s->have_mask[i];
        u->have_depth[i] = s->have_depth[i];
        u->frame[i] = s->frame[i].layout;
        u->depth[i] = s->depth[i].layout;
    }
    for (int i = 0; i < LEVELS; i++) u->field[i] = s->field[i].layout;
    u->out = s->out.layout;
}

static void write_sets(AceBetween *s) {
    VkDescriptorBufferInfo stats = { s->stats, 0, VK_WHOLE_SIZE };
    VkDescriptorBufferInfo motion = { s->motion, 0, VK_WHOLE_SIZE };
    for (int old = 0; old < 2; old++) {
        for (int pass = 0; pass <= LEVELS; pass++) {
            int compose = pass == LEVELS;
            VkDescriptorImageInfo a = { s->linear, s->frame[old].view,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkDescriptorImageInfo b = { s->linear, s->frame[!old].view,
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            /* The coarsest level has no level above: it binds its neighbour, unread. */
            const Img *read = &s->field[compose ? LEVELS - 1 : pass > 0 ? pass - 1 : 1];
            VkDescriptorImageInfo up = { s->nearest, read->view, VK_IMAGE_LAYOUT_GENERAL };
            VkDescriptorImageInfo store = { VK_NULL_HANDLE, compose ? s->out.view : s->field[pass].view,
                                            VK_IMAGE_LAYOUT_GENERAL };
            VkDescriptorBufferInfo mask_a = { s->mask[old], 0, VK_WHOLE_SIZE };
            VkDescriptorBufferInfo mask_b = { s->mask[!old], 0, VK_WHOLE_SIZE };
            VkDescriptorImageInfo depth_a = { s->nearest, s->depth[old].view,
                                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkDescriptorImageInfo depth_b = { s->nearest, s->depth[!old].view,
                                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet w[10];
            memset(w, 0, sizeof(w));
            static const uint32_t binding[10] = { 0, 1, 2, 5, 3, 6, 7, 8, 9, 10 };
            for (int i = 0; i < 10; i++) {
                w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                w[i].dstSet = s->sets[old][pass];
                w[i].descriptorCount = 1;
                w[i].dstBinding = (i == 4 && compose) ? 4u : binding[i];
                w[i].descriptorType = (i < 3 || i == 7 || i == 8) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                    : i == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                             : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            }
            w[0].pImageInfo = &a;
            w[1].pImageInfo = &b;
            w[2].pImageInfo = &up;
            w[3].pBufferInfo = &stats;
            w[4].pImageInfo = &store;
            w[5].pBufferInfo = &mask_a;
            w[6].pBufferInfo = &mask_b;
            w[7].pImageInfo = &depth_a;
            w[8].pImageInfo = &depth_b;
            w[9].pBufferInfo = &motion;
            s->UpdateDescriptorSets(s->dev, 10, w, 0, NULL);
        }
    }
}

static int sized_make(AceBetween *s, int w, int h) {
    s->DeviceWaitIdle(s->dev);
    sized_free(s);
    if ((uint32_t)w > s->max_dim || (uint32_t)h > s->max_dim) return 0;   /* past the device's limit */
    /* Mips down to the coarsest level's sample size, from the source's own size. */
    int mips = 1;
    while ((w >> (mips - 1)) > SEARCH_W / k_level[0].down && mips < 8) mips++;
    s->mips = mips;
    VkImageUsageFlags frame_use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT;
    for (int i = 0; i < 2; i++)
        if (!img_make(s, &s->frame[i], FRAME_FORMAT, w, h, mips, frame_use)) return 0;
    for (int i = 0; i < LEVELS; i++)
        if (!img_make(s, &s->field[i], FIELD_FORMAT, k_level[i].cols, k_level[i].rows, 1,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) return 0;
    if (!img_make(s, &s->out, FRAME_FORMAT, w, h, 1,
                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) return 0;
    /* The depth copies keep the source's precision: R16 for D16, R32F for depth=32's D32. Both
     * sample as 0..1, so the passes read either alike. */
    s->zfloat = ace_hud_depth_float();
    for (int i = 0; i < 2; i++)
        if (!img_make(s, &s->depth[i], s->zfloat ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R16_UNORM, w, h, 1,
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)) return 0;
    if (!buf_make(s, &s->zstage, &s->zstage_memory,
                  (VkDeviceSize)w * (VkDeviceSize)h * (s->zfloat ? 4u : 2u),
                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return 0;
    s->w = w;
    s->h = h;
    s->cur = 0;
    write_sets(s);
    /* Remade inside a show pass: nothing the pass records reached these images before now. */
    if (s->undo.valid) undo_keep_images(s);
    return 1;
}

static void img_barrier(AceBetween *s, VkCommandBuffer cmd, Img *im, VkImageLayout to,
                        VkAccessFlags dst_access, VkPipelineStageFlags dst_stage,
                        int discard) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = dst_access;
    b.oldLayout = discard ? VK_IMAGE_LAYOUT_UNDEFINED : im->layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = 1;
    s->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
    im->layout = to;
}

static void level_barrier(AceBetween *s, VkCommandBuffer cmd, Img *im, int level,
                          VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = (uint32_t)level;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    s->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                          0, NULL, 0, NULL, 1, &b);
}

/* The source, then its mips, all left in TRANSFER_SRC_OPTIMAL. */
static void copy_frame(AceBetween *s, VkCommandBuffer cmd, VkImage src, int w, int h, Img *to) {
    img_barrier(s, cmd, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 1);
    VkImageBlit blit;
    memset(&blit, 0, sizeof(blit));
    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[1].x = w; blit.srcOffsets[1].y = h; blit.srcOffsets[1].z = 1;
    blit.dstOffsets[1] = blit.srcOffsets[1];
    s->CmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    for (int m = 1; m < s->mips; m++) {
        level_barrier(s, cmd, to, m - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        int sw = w >> (m - 1), sh = h >> (m - 1);
        memset(&blit, 0, sizeof(blit));
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.srcSubresource.mipLevel = (uint32_t)(m - 1);
        blit.dstSubresource = blit.srcSubresource;
        blit.dstSubresource.mipLevel = (uint32_t)m;
        blit.srcOffsets[1].x = sw; blit.srcOffsets[1].y = sh; blit.srcOffsets[1].z = 1;
        blit.dstOffsets[1].x = sw > 1 ? sw / 2 : 1;
        blit.dstOffsets[1].y = sh > 1 ? sh / 2 : 1;
        blit.dstOffsets[1].z = 1;
        s->CmdBlitImage(cmd, to->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    }
    level_barrier(s, cmd, to, s->mips - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}

static void field_written(AceBetween *s, VkCommandBuffer cmd, Img *im) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    s->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b);
}

static void stats_barrier(AceBetween *s, VkCommandBuffer cmd, VkAccessFlags from, VkAccessFlags to,
                          VkPipelineStageFlags from_stage) {
    VkBufferMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b.srcAccessMask = from;
    b.dstAccessMask = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = s->stats;
    b.size = VK_WHOLE_SIZE;
    s->CmdPipelineBarrier(cmd, from_stage, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 1, &b,
                          0, NULL);
}

static void buffer_barrier(AceBetween *s, VkCommandBuffer cmd, VkBuffer buf, VkAccessFlags from,
                           VkAccessFlags to, VkPipelineStageFlags from_stage, VkPipelineStageFlags to_stage) {
    VkBufferMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b.srcAccessMask = from;
    b.dstAccessMask = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer = buf;
    b.size = VK_WHOLE_SIZE;
    s->CmdPipelineBarrier(cmd, from_stage, to_stage, 0, 0, NULL, 1, &b, 0, NULL);
}

static void depth_barrier(AceBetween *s, VkCommandBuffer cmd, VkImage image, VkImageLayout from,
                          VkImageLayout to, VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    s->CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                          0, NULL, 0, NULL, 1, &b);
}

/* Keeps the newest frame's mask and depth in mask[cur] and depth[cur]. The source depth image is
 * read only and goes back to the layout it came in. */
static void aux_store(AceBetween *s, VkCommandBuffer cmd, int cur, const AceSmoothAux *aux, int w, int h) {
    /* The mask buffer was last read by a pass two frames ago. */
    buffer_barrier(s, cmd, s->mask[cur], VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    s->have_mask[cur] = aux && aux->hud_bits;
    if (s->have_mask[cur]) {
        /* vkCmdUpdateBuffer carries the words in the command buffer, so they need no lifetime. */
        s->CmdUpdateBuffer(cmd, s->mask[cur], 0, ACE_SMOOTH_HUD_WORDS * 4u, aux->hud_bits);
    } else {
        s->CmdFillBuffer(cmd, s->mask[cur], 0, VK_WHOLE_SIZE, 0u);
    }
    buffer_barrier(s, cmd, s->mask[cur], VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    s->have_depth[cur] = aux && aux->depth && aux->depth_layout != VK_IMAGE_LAYOUT_UNDEFINED &&
                         aux->depth_w >= w && aux->depth_h >= h;
    if (aux && aux->depth && !s->have_depth[cur]) s->depth_refused++;
    if (!s->have_depth[cur]) return;
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)w;
    c.imageExtent.height = (uint32_t)h;
    c.imageExtent.depth = 1;
    buffer_barrier(s, cmd, s->zstage, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    int moved = aux->depth_layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (moved)
        depth_barrier(s, cmd, aux->depth, aux->depth_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                      VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    s->CmdCopyImageToBuffer(cmd, aux->depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->zstage, 1, &c);
    if (moved)
        depth_barrier(s, cmd, aux->depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aux->depth_layout,
                      VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    buffer_barrier(s, cmd, s->zstage, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    img_barrier(s, cmd, &s->depth[cur], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 1);
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    s->CmdCopyBufferToImage(cmd, s->zstage, s->depth[cur].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    img_barrier(s, cmd, &s->depth[cur], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0);
}

VkImage ace_smooth_record(AceBetween *s, VkCommandBuffer cmd, VkImage src, int w, int h, int between) {
    return ace_smooth_record_aux(s, cmd, src, w, h, between, NULL);
}

VkImage ace_smooth_record_aux(AceBetween *s, VkCommandBuffer cmd, VkImage src, int w, int h, int between,
                              const AceSmoothAux *aux) {
    if (!s || !cmd || !src || w <= 0 || h <= 0) return VK_NULL_HANDLE;
    if (w != s->w || h != s->h) {
        /* A size whose images could not be made is not tried again: no device wait per present. */
        if (w == s->fail_w && h == s->fail_h) return VK_NULL_HANDLE;
        if (!sized_make(s, w, h)) {
            sized_free(s);
            s->fail_w = w;
            s->fail_h = h;
            fprintf(stderr, "sdl3vk: Ace smooth motion cannot make its images for %dx%d (past the "
                            "device's limit of %u, or out of memory); no in-between frames at this size\n",
                    w, h, s->max_dim);
            return VK_NULL_HANDLE;
        }
    }
    int old = s->cur;
    int cur = !old;
    copy_frame(s, cmd, src, w, h, &s->frame[cur]);
    aux_store(s, cmd, cur, aux, w, h);
    s->cur = cur;
    s->searched = 0;
    int have_old = s->have[old];
    s->have[cur] = 1;
    if (!between || !have_old) return VK_NULL_HANDLE;
    return ace_smooth_compose(s, cmd, 0.5f);
}

static void search_pair(AceBetween *s, VkCommandBuffer cmd, int32_t pair_aux) {
    const int old = !s->cur, w = s->w, h = s->h;
    for (int i = 0; i < 2; i++)
        img_barrier(s, cmd, &s->frame[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0);
    for (int i = 0; i < LEVELS; i++)
        img_barrier(s, cmd, &s->field[i], VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1);
    /* Both depth copies are bound whatever the pair uses; one never written is only made valid. */
    for (int i = 0; i < 2; i++)
        if (s->depth[i].layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            img_barrier(s, cmd, &s->depth[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, s->depth[i].layout == VK_IMAGE_LAYOUT_UNDEFINED);
    s->pairs++;
    if (pair_aux & AUX_HUD) s->pairs_mask++;
    if (pair_aux & AUX_DEPTH) s->pairs_depth++;
    s->CmdFillBuffer(cmd, s->stats, 0, VK_WHOLE_SIZE, 0u);
    stats_barrier(s, cmd, VK_ACCESS_TRANSFER_WRITE_BIT,
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_TRANSFER_BIT);

    s->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->match);
    int source_scale = w / SEARCH_W > 0 ? w / SEARCH_W : 1;
    int base_lod = 0;
    while ((1 << base_lod) < source_scale) base_lod++;
    for (int l = 0; l < LEVELS; l++) {
        MatchPush p;
        memset(&p, 0, sizeof(p));
        p.grid[0] = k_level[l].cols;
        p.grid[1] = k_level[l].rows;
        p.texel[0] = (float)k_level[l].down / (float)SEARCH_W;
        p.texel[1] = (float)k_level[l].down * ((float)w / (float)SEARCH_W) / (float)h;
        p.lod = (float)(base_lod + (k_level[l].down == 4 ? 2 : k_level[l].down == 2 ? 1 : 0));
        p.window = k_level[l].window;
        p.range = k_level[l].range;
        p.first = l == 0;
        p.count_bad = l == CUT_LEVEL;
        p.aux = pair_aux;
        s->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->layout, 0, 1,
                                 &s->sets[old][l], 0, NULL);
        s->CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(p), &p);
        s->CmdDispatch(cmd, ((uint32_t)k_level[l].cols + 7u) / 8u, ((uint32_t)k_level[l].rows + 7u) / 8u, 1);
        field_written(s, cmd, &s->field[l]);
    }
    stats_barrier(s, cmd, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    s->searched = 1;
}

VkImage ace_smooth_compose(AceBetween *s, VkCommandBuffer cmd, float position) {
    if (!s || !cmd || !s->have[0] || !s->have[1] || !(position > 0 && position < 1)) return VK_NULL_HANDLE;
    const int cur = s->cur, old = !cur, w = s->w, h = s->h;

    /* The start time is written once everything before it has finished: the game's drawing, and the
     * copy above, which waits for the swapchain image. So neither is counted. */
    const uint32_t slot = (uint32_t)((s->serial + 1u) % ACE_SMOOTH_MOTION_RING);
    if (s->times) {
        s->CmdResetQueryPool(cmd, s->times, slot * 2u, 2u);
        s->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->times, slot * 2u);
    }
    int32_t pair_aux = (s->have_mask[old] && s->have_mask[cur] ? AUX_HUD : 0) |
                       (s->have_depth[old] && s->have_depth[cur] ? AUX_DEPTH : 0);
    if (!s->searched) search_pair(s, cmd, pair_aux);
    img_barrier(s, cmd, &s->out, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1);
    ComposePush cp;
    cp.size[0] = w;
    cp.size[1] = h;
    cp.cut_blocks = (uint32_t)(k_level[CUT_LEVEL].cols * k_level[CUT_LEVEL].rows) * CUT_NUM / CUT_DEN;
    cp.aux = (uint32_t)pair_aux;
    cp.position = position;
    s->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->compose);
    s->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->layout, 0, 1,
                             &s->sets[old][LEVELS], 0, NULL);
    s->CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cp), &cp);
    s->CmdDispatch(cmd, ((uint32_t)w + 15u) / 16u, ((uint32_t)h + 15u) / 16u, 1);

    /* The measure: its record zeroed, the pass, then the serial written, for the host. */
    s->serial++;
    VkDeviceSize at = (VkDeviceSize)slot * MOTION_BYTES;
    field_written(s, cmd, &s->out);
    /* The slot was last written by the measure and the serial fill ACE_SMOOTH_MOTION_RING
     * in-betweens ago. */
    buffer_barrier(s, cmd, s->motion, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT);
    s->CmdFillBuffer(cmd, s->motion, at, MOTION_BYTES, 0u);
    buffer_barrier(s, cmd, s->motion, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    MeasurePush mp;
    mp.size[0] = w;
    mp.size[1] = h;
    mp.slot = slot;
    s->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s->measure);
    s->CmdPushConstants(cmd, s->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mp), &mp);
    s->CmdDispatch(cmd, (ACE_SMOOTH_HUD_W + 15u) / 16u, (ACE_SMOOTH_HUD_H + 15u) / 16u, 1);
    buffer_barrier(s, cmd, s->motion, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    s->CmdFillBuffer(cmd, s->motion, at + MOTION_SERIAL_WORD * 4u, 4u, (uint32_t)s->serial);
    buffer_barrier(s, cmd, s->motion, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT);

    img_barrier(s, cmd, &s->out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0);
    if (s->times)
        s->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->times, slot * 2u + 1u);
    return s->out.image;
}

void ace_smooth_aux_stats(const AceBetween *s, AceSmoothAuxStats *out) {
    if (!out) return;
    out->pairs = s ? s->pairs : 0;
    out->pairs_mask = s ? s->pairs_mask : 0;
    out->pairs_depth = s ? s->pairs_depth : 0;
    out->depth_refused = s ? s->depth_refused : 0;
}

VkImage ace_smooth_held(AceBetween *s, VkCommandBuffer cmd) {
    if (!s || !cmd || !s->have[s->cur]) return VK_NULL_HANDLE;
    Img *im = &s->frame[s->cur];
    if (im->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
        img_barrier(s, cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0);
    return im->image;
}

VkImage ace_smooth_previous(AceBetween *s, VkCommandBuffer cmd) {
    if (!s || !cmd || !s->have[!s->cur]) return VK_NULL_HANDLE;
    Img *im = &s->frame[!s->cur];
    if (im->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
        img_barrier(s, cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0);
    return im->image;
}

void ace_smooth_unrecord(AceBetween *s) {
    if (!s || !s->have[!s->cur]) return;
    s->have[s->cur] = 0;
    s->cur = !s->cur;
}

void ace_smooth_begin(AceBetween *s) {
    if (!s) return;
    AceUndo *u = &s->undo;
    u->valid = 1;
    u->pairs = s->pairs;
    u->pairs_mask = s->pairs_mask;
    u->pairs_depth = s->pairs_depth;
    u->depth_refused = s->depth_refused;
    u->serial = s->serial;
    undo_keep_images(s);
}

void ace_smooth_discard(AceBetween *s) {
    if (!s || !s->undo.valid) return;
    const AceUndo *u = &s->undo;
    s->undo.valid = 0;
    s->pairs = u->pairs;
    s->pairs_mask = u->pairs_mask;
    s->pairs_depth = u->pairs_depth;
    s->depth_refused = u->depth_refused;
    s->serial = u->serial;
    /* The images were freed since (a size that could not be made): they hold nothing to undo. */
    if (u->epoch != s->epoch) return;
    s->cur = u->cur;
    s->searched = u->searched;
    for (int i = 0; i < 2; i++) {
        s->have[i] = u->have[i];
        s->have_mask[i] = u->have_mask[i];
        s->have_depth[i] = u->have_depth[i];
        s->frame[i].layout = u->frame[i];
        s->depth[i].layout = u->depth[i];
    }
    for (int i = 0; i < LEVELS; i++) s->field[i].layout = u->field[i];
    s->out.layout = u->out;
}

void ace_smooth_size(const AceBetween *s, int *w, int *h) {
    if (w) *w = s ? s->w : 0;
    if (h) *h = s ? s->h : 0;
}

uint64_t ace_smooth_between_serial(const AceBetween *s) {
    return s ? s->serial : 0;
}

int ace_smooth_motion(const AceBetween *s, uint64_t serial, AceSmoothMotion *out) {
    if (!s || !out || !s->motion_map || serial == 0 || serial > s->serial ||
        serial + ACE_SMOOTH_MOTION_RING <= s->serial) return 0;
    const volatile uint32_t *r = s->motion_map + (serial % ACE_SMOOTH_MOTION_RING) * MOTION_WORDS;
    /* A command buffer that never ran left the slot with an older in-between's record. */
    if (r[MOTION_SERIAL_WORD] != (uint32_t)serial) return 0;
    out->moving = r[0];
    out->eq_old = r[1];
    out->eq_new = r[2];
    out->sum_old = r[3];
    out->sum_new = r[4];
    out->novel = r[5];
    out->sampled = r[6];
    /* Never waited for: the record above says this command buffer ran. */
    out->gpu_ns = 0;
    uint64_t t[2];
    if (s->times && s->GetQueryPoolResults(s->dev, s->times, (uint32_t)(serial % ACE_SMOOTH_MOTION_RING) * 2u, 2u,
                                           sizeof(t), t, sizeof(t[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        out->gpu_ns = (uint64_t)((double)(((t[1] & s->time_mask) - (t[0] & s->time_mask)) & s->time_mask) *
                                 s->time_unit_ns);
    return 1;
}

static VkShaderModule shader_make(AceBetween *s, const uint32_t *code, size_t bytes) {
    VkShaderModuleCreateInfo mi;
    memset(&mi, 0, sizeof(mi));
    mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    mi.codeSize = bytes;
    mi.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    return s->CreateShaderModule(s->dev, &mi, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

static VkPipeline pipeline_make(AceBetween *s, VkShaderModule m) {
    VkComputePipelineCreateInfo pi;
    memset(&pi, 0, sizeof(pi));
    pi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pi.stage.module = m;
    pi.stage.pName = "main";
    pi.layout = s->layout;
    VkPipeline p = VK_NULL_HANDLE;
    return s->CreateComputePipelines(s->dev, VK_NULL_HANDLE, 1, &pi, NULL, &p) == VK_SUCCESS
               ? p : VK_NULL_HANDLE;
}

static int fixed_make(AceBetween *s) {
    VkSamplerCreateInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 16.0f;
    /* Every handle here is stored only once made, as img_make's: ace_smooth_destroy destroys
       whatever is stored, and Vulkan leaves a failed create's output undefined. */
    VkSampler sampler = VK_NULL_HANDLE;
    if (s->CreateSampler(s->dev, &si, NULL, &sampler) != VK_SUCCESS) return 0;
    s->linear = sampler;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    sampler = VK_NULL_HANDLE;
    if (s->CreateSampler(s->dev, &si, NULL, &sampler) != VK_SUCCESS) return 0;
    s->nearest = sampler;

    if (!buf_make(s, &s->stats, &s->stats_memory, 16,
                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return 0;
    for (int i = 0; i < 2; i++)
        if (!buf_make(s, &s->mask[i], &s->mask_memory[i], ACE_SMOOTH_HUD_WORDS * 4u,
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return 0;
    if (!motion_make(s)) return 0;

    /* 0-2 the frames and the coarser field, 3 or 4 the pass's output, 5 the cut count, 6-7 the
     * two HUD masks, 8-9 the two depth copies, 10 the motion ring. The measure pass uses the
     * compose pass's sets: it reads the in-between through binding 4. */
    VkDescriptorSetLayoutBinding b[11];
    memset(b, 0, sizeof(b));
    for (uint32_t i = 0; i < 11; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        b[i].descriptorType = (i < 3 || i == 8 || i == 9) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                            : (i == 3 || i == 4) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                 : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    /* A set writes binding 3 or 4, the one its pipeline reads; the other is never used. */
    VkDescriptorSetLayoutCreateInfo dl;
    memset(&dl, 0, sizeof(dl));
    dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl.bindingCount = 11;
    dl.pBindings = b;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (s->CreateDescriptorSetLayout(s->dev, &dl, NULL, &dsl) != VK_SUCCESS) return 0;
    s->dsl = dsl;

    /* A set takes a descriptor for every binding of its layout, written or not, so the pool holds
       each type as many times as the layout has it, for every set. */
    uint32_t sets = 2u * (LEVELS + 1u);
    VkDescriptorPoolSize sizes[3] = {
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 0u },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0u },
    };
    for (uint32_t i = 0; i < 11; i++)
        for (uint32_t t = 0; t < 3; t++)
            if (sizes[t].type == b[i].descriptorType) sizes[t].descriptorCount += b[i].descriptorCount * sets;
    VkDescriptorPoolCreateInfo dp;
    memset(&dp, 0, sizeof(dp));
    dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dp.maxSets = sets;
    dp.poolSizeCount = 3;
    dp.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (s->CreateDescriptorPool(s->dev, &dp, NULL, &pool) != VK_SUCCESS) return 0;
    s->pool = pool;
    VkDescriptorSetLayout layouts[2 * (LEVELS + 1)];
    for (uint32_t i = 0; i < sets; i++) layouts[i] = s->dsl;
    VkDescriptorSetAllocateInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = s->pool;
    ai.descriptorSetCount = sets;
    ai.pSetLayouts = layouts;
    if (s->AllocateDescriptorSets(s->dev, &ai, &s->sets[0][0]) != VK_SUCCESS) return 0;

    VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, (uint32_t)sizeof(MatchPush) };
    VkPipelineLayoutCreateInfo pl;
    memset(&pl, 0, sizeof(pl));
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &s->dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &range;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (s->CreatePipelineLayout(s->dev, &pl, NULL, &layout) != VK_SUCCESS) return 0;
    s->layout = layout;
    s->match_mod = shader_make(s, k_match_spv, sizeof(k_match_spv));
    s->compose_mod = shader_make(s, k_compose_spv, sizeof(k_compose_spv));
    s->measure_mod = shader_make(s, k_measure_spv, sizeof(k_measure_spv));
    if (!s->match_mod || !s->compose_mod || !s->measure_mod) return 0;
    s->match = pipeline_make(s, s->match_mod);
    s->compose = pipeline_make(s, s->compose_mod);
    s->measure = pipeline_make(s, s->measure_mod);
    return s->match && s->compose && s->measure;
}

/* The timestamps are for the report and the rule that steps aside (ace.h, AceStep): without them
 * the in-betweens are made all the same. */
static void times_make(AceBetween *s, uint32_t valid_bits) {
    if (!valid_bits || !(s->time_unit_ns > 0.0)) return;
    VkQueryPoolCreateInfo qi;
    memset(&qi, 0, sizeof(qi));
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = ACE_SMOOTH_MOTION_RING * 2u;
    VkQueryPool pool = VK_NULL_HANDLE;
    if (s->CreateQueryPool(s->dev, &qi, NULL, &pool) != VK_SUCCESS) return;
    s->times = pool;
    s->time_mask = valid_bits >= 64u ? ~0ull : (1ull << valid_bits) - 1u;
}

AceBetween *ace_smooth_create(const AceSmoothInit *init, char *error, size_t error_size) {
    if (!init || !init->get_instance_proc_addr || !init->device) {
        set_error(error, error_size, "no Vulkan device");
        return NULL;
    }
    PFN_vkGetPhysicalDeviceQueueFamilyProperties families =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)init->get_instance_proc_addr(
            init->instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetDeviceProcAddr dev_addr =
        (PFN_vkGetDeviceProcAddr)init->get_instance_proc_addr(init->instance, "vkGetDeviceProcAddr");
    if (!families || !dev_addr) {
        set_error(error, error_size, "the Vulkan loader is incomplete");
        return NULL;
    }
    VkQueueFamilyProperties qf[32];
    uint32_t nq = 32;
    families(init->physical_device, &nq, qf);
    if (init->queue_family >= nq || !(qf[init->queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        set_error(error, error_size, "this GPU's queue has no compute");
        return NULL;
    }
    AceBetween *s = (AceBetween *)calloc(1, sizeof(*s));
    if (!s) {
        set_error(error, error_size, "out of memory");
        return NULL;
    }
    s->init = *init;
    s->dev = init->device;
    s->GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)
        init->get_instance_proc_addr(init->instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceProperties props_fn = (PFN_vkGetPhysicalDeviceProperties)
        init->get_instance_proc_addr(init->instance, "vkGetPhysicalDeviceProperties");
    if (props_fn) {
        VkPhysicalDeviceProperties props;
        props_fn(init->physical_device, &props);
        s->max_dim = props.limits.maxImageDimension2D;
        s->time_unit_ns = (double)props.limits.timestampPeriod;
    }
    if (!s->max_dim) s->max_dim = 4096u;  /* Vulkan's required minimum */
#define DEV(name) s->name = (PFN_vk##name)dev_addr(s->dev, "vk" #name)
    DEV(CreateImage); DEV(DestroyImage); DEV(GetImageMemoryRequirements); DEV(AllocateMemory);
    DEV(FreeMemory); DEV(BindImageMemory); DEV(BindBufferMemory); DEV(CreateImageView);
    DEV(DestroyImageView); DEV(CreateBuffer); DEV(DestroyBuffer); DEV(GetBufferMemoryRequirements);
    DEV(CreateSampler); DEV(DestroySampler); DEV(CreateDescriptorSetLayout);
    DEV(DestroyDescriptorSetLayout); DEV(CreateDescriptorPool); DEV(DestroyDescriptorPool);
    DEV(AllocateDescriptorSets); DEV(UpdateDescriptorSets); DEV(CreatePipelineLayout);
    DEV(DestroyPipelineLayout); DEV(CreateShaderModule); DEV(DestroyShaderModule);
    DEV(CreateComputePipelines); DEV(DestroyPipeline); DEV(DeviceWaitIdle);
    DEV(CmdPipelineBarrier); DEV(CmdBlitImage); DEV(CmdBindPipeline); DEV(CmdBindDescriptorSets);
    DEV(CmdPushConstants); DEV(CmdDispatch); DEV(CmdFillBuffer); DEV(CmdUpdateBuffer);
    DEV(CmdCopyImageToBuffer); DEV(CmdCopyBufferToImage); DEV(MapMemory);
    DEV(CreateQueryPool); DEV(DestroyQueryPool); DEV(CmdResetQueryPool); DEV(CmdWriteTimestamp);
    DEV(GetQueryPoolResults);
#undef DEV
    if (!fixed_make(s)) {
        set_error(error, error_size, "a Vulkan object could not be made");
        ace_smooth_destroy(s);
        return NULL;
    }
    times_make(s, qf[init->queue_family].timestampValidBits);
    return s;
}

void ace_smooth_destroy(AceBetween *s) {
    if (!s) return;
    s->DeviceWaitIdle(s->dev);
    sized_free(s);
    if (s->match) s->DestroyPipeline(s->dev, s->match, NULL);
    if (s->compose) s->DestroyPipeline(s->dev, s->compose, NULL);
    if (s->measure) s->DestroyPipeline(s->dev, s->measure, NULL);
    if (s->match_mod) s->DestroyShaderModule(s->dev, s->match_mod, NULL);
    if (s->compose_mod) s->DestroyShaderModule(s->dev, s->compose_mod, NULL);
    if (s->measure_mod) s->DestroyShaderModule(s->dev, s->measure_mod, NULL);
    if (s->layout) s->DestroyPipelineLayout(s->dev, s->layout, NULL);
    if (s->pool) s->DestroyDescriptorPool(s->dev, s->pool, NULL);
    if (s->dsl) s->DestroyDescriptorSetLayout(s->dev, s->dsl, NULL);
    buf_free(s, &s->stats, &s->stats_memory);
    if (s->times) s->DestroyQueryPool(s->dev, s->times, NULL);
    buf_free(s, &s->motion, &s->motion_memory);   /* freeing the memory unmaps it */
    for (int i = 0; i < 2; i++) buf_free(s, &s->mask[i], &s->mask_memory[i]);
    if (s->linear) s->DestroySampler(s->dev, s->linear, NULL);
    if (s->nearest) s->DestroySampler(s->dev, s->nearest, NULL);
    free(s);
}
