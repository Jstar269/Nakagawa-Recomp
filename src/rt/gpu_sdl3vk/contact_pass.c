/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026-2027 the Nakagawa Recomp authors */
/* contact_pass.c - see contact_pass.h. */
#include "contact_pass.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32_t k_contact_spv[] =
#include "contact_comp.inc"
;

enum { STAGE_GRID, STAGE_OCCLUSION, STAGE_BLUR, STAGE_APPLY, STAGES };
enum { BIND_DEPTH, BIND_COLOR, BIND_SEEN, BIND_WORK, BINDS };
#define GROUP 8             /* local_size_x and _y */
#define BLUR_REACH 4        /* grid pixels a blurred one reads on either side, and one for the step back */

typedef struct {
    int32_t box[4], limit[4];
    float focal[2], infinity_depth, toward, clear_depth, quantum, radius, reach;
    int32_t scale, grid, width, grid_width;
    uint32_t camera;
    int32_t mode;
} Push;
_Static_assert(sizeof(Push) == 88, "contact.comp's push constants, within the 128 bytes every device has");

typedef struct { VkBuffer buf; VkDeviceMemory mem; } Buf;

struct ContactPass {
    VkPhysicalDevice pdev;
    VkDevice dev;
    int w, h, scale, grid;
    Buf seen, work;
    VkSampler sampler;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet *sets;
    VkPipelineLayout layout;
    VkPipeline pipe[STAGES];
};

static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

/* The length of row `r` across the view direction `d`, over the length of `d`. */
static float focal_of(const float *r, const float *d, float dd) {
    const float k = dot3(r, d) / dd;
    const float q[3] = { r[0] - k * d[0], r[1] - k * d[1], r[2] - k * d[2] };
    return sqrtf(dot3(q, q) / dd);
}

int contact_camera(const float proj[16], float xs, float ys, float zs, float zc, ContactCamera *out) {
    memset(out, 0, sizeof *out);
    float row[4][3];
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 3; k++) row[i][k] = proj[4 * k + i];
    /* clip w = row 3 . v + p15 is the distance. A perspective's clip z is a straight line in it, a * w + b,
     * whatever turn or move was multiplied into the matrix. */
    const float ww = dot3(row[3], row[3]), zz = dot3(row[2], row[2]);
    if (!(ww > 1e-12f) || !isfinite(ww) || !isfinite(zz)) return 0;
    const float a = dot3(row[2], row[3]) / ww, b = proj[14] - a * proj[15];
    const float rest[3] = { row[2][0] - a * row[3][0], row[2][1] - a * row[3][1], row[2][2] - a * row[3][2] };
    if (!(dot3(rest, rest) <= 1e-4f * ww) || !isfinite(a) || !isfinite(b)) return 0;
    out->focal_x = focal_of(row[0], row[3], ww) * fabsf(xs);
    out->focal_y = focal_of(row[1], row[3], ww) * fabsf(ys);
    out->infinity = zc + zs * a;
    out->range = zs * b;
    /* The planes are where clip z is -w and w. */
    const float p0 = b / (-1.0f - a), p1 = b / (1.0f - a);
    out->near_w = p0 > 0.0f && !(p1 > 0.0f && p1 < p0) ? p0 : p1;
    out->far_w = out->near_w == p0 ? p1 : p0;
    if (!(out->far_w > out->near_w) || !isfinite(out->far_w)) out->far_w = INFINITY;
    return out->focal_x > 1.0f && out->focal_x < 1e5f && out->focal_y > 1.0f && out->focal_y < 1e5f &&
           isfinite(out->infinity) && isfinite(out->range) && fabsf(out->range) > 1e-3f;
}

static int close_to(float a, float b, float slack) { return fabsf(a - b) <= slack; }

int contact_camera_same(const ContactCamera *a, const ContactCamera *b) {
    return close_to(a->focal_x, b->focal_x, 0.002f * a->focal_x) && close_to(a->focal_y, b->focal_y, 0.002f * a->focal_y) &&
           close_to(a->infinity, b->infinity, 0.25f) && close_to(a->range, b->range, 0.002f * fabsf(a->range));
}

static int buf_make(ContactPass *p, Buf *b, VkDeviceSize bytes, VkDeviceSize limit) {
    VkBufferCreateInfo bi = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    /* A handle is stored only once its create succeeded: contact_destroy frees whatever is stored. */
    VkBuffer buf = VK_NULL_HANDLE;
    if (bytes > limit || vkCreateBuffer(p->dev, &bi, NULL, &buf) != VK_SUCCESS) return 0;
    b->buf = buf;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(p->dev, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(p->pdev, &mp);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            ai.memoryTypeIndex = i;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(p->dev, &ai, NULL, &mem) != VK_SUCCESS) return 0;
    b->mem = mem;
    return vkBindBufferMemory(p->dev, buf, mem, 0) == VK_SUCCESS;
}

static int sets_make(ContactPass *p, uint32_t n) {
    const VkDescriptorType type[BINDS] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                           VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER };
    VkDescriptorSetLayoutBinding b[BINDS];
    memset(b, 0, sizeof b);
    for (uint32_t i = 0; i < BINDS; i++) {
        b[i].binding = i;
        b[i].descriptorType = type[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dl = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dl.bindingCount = BINDS;
    dl.pBindings = b;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(p->dev, &dl, NULL, &dsl) != VK_SUCCESS) return 0;
    p->dsl = dsl;
    const VkDescriptorPoolSize size[3] = { { type[BIND_DEPTH], n }, { type[BIND_COLOR], n }, { type[BIND_SEEN], 2u * n } };
    VkDescriptorPoolCreateInfo dp = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dp.maxSets = n;
    dp.poolSizeCount = 3;
    dp.pPoolSizes = size;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(p->dev, &dp, NULL, &pool) != VK_SUCCESS) return 0;
    p->pool = pool;
    if (!(p->sets = (VkDescriptorSet *)calloc(n, sizeof *p->sets))) return 0;
    const VkDescriptorBufferInfo bi[2] = { { p->seen.buf, 0, VK_WHOLE_SIZE }, { p->work.buf, 0, VK_WHOLE_SIZE } };
    for (uint32_t i = 0; i < n; i++) {
        VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &p->dsl;
        if (vkAllocateDescriptorSets(p->dev, &ai, &p->sets[i]) != VK_SUCCESS) return 0;
        VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        w.dstSet = p->sets[i];
        w.dstBinding = BIND_SEEN;
        w.descriptorCount = 1;
        w.descriptorType = type[BIND_SEEN];
        w.pBufferInfo = &bi[0];
        VkWriteDescriptorSet ws[2] = { w, w };
        ws[1].dstBinding = BIND_WORK;
        ws[1].pBufferInfo = &bi[1];
        vkUpdateDescriptorSets(p->dev, 2, ws, 0, NULL);
    }
    return 1;
}

static int pipes_make(ContactPass *p) {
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
    mi.codeSize = sizeof k_contact_spv;
    mi.pCode = k_contact_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(p->dev, &mi, NULL, &module) != VK_SUCCESS) return 0;
    int ok = 1;
    for (int32_t s = 0; ok && s < STAGES; s++) {
        const VkSpecializationMapEntry entry = { 0, 0, sizeof s };
        const VkSpecializationInfo spec = { 1, &entry, sizeof s, &s };
        VkComputePipelineCreateInfo pi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        pi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pi.stage.module = module;
        pi.stage.pName = "main";
        pi.stage.pSpecializationInfo = &spec;
        pi.layout = layout;
        VkPipeline pipe = VK_NULL_HANDLE;
        ok = vkCreateComputePipelines(p->dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe) == VK_SUCCESS;
        if (ok) p->pipe[s] = pipe;
    }
    vkDestroyShaderModule(p->dev, module, NULL);
    return ok;
}

ContactPass *contact_create(VkPhysicalDevice physical_device, VkDevice device, uint32_t w, uint32_t h, int scale,
                            uint32_t sets, char *error, size_t error_size) {
    ContactPass *p = (ContactPass *)calloc(1, sizeof *p);
    if (!p) {
        snprintf(error, error_size, "out of memory");
        return NULL;
    }
    p->pdev = physical_device;
    p->dev = device;
    p->w = (int)w;
    p->h = (int)h;
    p->scale = scale;
    /* The occlusion is found on a grid of at most twice the guest's pixels. It divides the scale, so the
     * grid's samples are evenly spaced and a flat wall's depth stays a straight line on it. */
    p->grid = scale % 2 ? 1 : 2;
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physical_device, &props);
    const VkDeviceSize limit = props.limits.maxStorageBufferRange, pixels = (VkDeviceSize)w * h;
    const VkDeviceSize device_pixels = pixels * (VkDeviceSize)(scale * scale);
    VkSamplerCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler sampler = VK_NULL_HANDLE;
    const char *what = NULL;
    if (!buf_make(p, &p->seen, device_pixels * 8u, limit) ||
        !buf_make(p, &p->work, pixels * (VkDeviceSize)(p->grid * p->grid) * 12u, limit))
        what = "no memory for it at this render scale";
    else if (vkCreateSampler(device, &si, NULL, &sampler) != VK_SUCCESS) what = "a Vulkan object could not be made";
    p->sampler = sampler;
    if (!what && (!sets_make(p, sets) || !pipes_make(p))) what = "a Vulkan object could not be made";
    if (!what) return p;
    snprintf(error, error_size, "%s", what);
    contact_destroy(p);
    return NULL;
}

static void buf_free(ContactPass *p, Buf *b) {
    if (b->buf) vkDestroyBuffer(p->dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(p->dev, b->mem, NULL);
}

void contact_destroy(ContactPass *p) {
    if (!p) return;
    for (int s = 0; s < STAGES; s++)
        if (p->pipe[s]) vkDestroyPipeline(p->dev, p->pipe[s], NULL);
    if (p->layout) vkDestroyPipelineLayout(p->dev, p->layout, NULL);
    if (p->pool) vkDestroyDescriptorPool(p->dev, p->pool, NULL);
    if (p->dsl) vkDestroyDescriptorSetLayout(p->dev, p->dsl, NULL);
    if (p->sampler) vkDestroySampler(p->dev, p->sampler, NULL);
    buf_free(p, &p->seen);
    buf_free(p, &p->work);
    free(p->sets);
    free(p);
}

static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags from, VkAccessFlags wrote, VkPipelineStageFlags to,
                    VkAccessFlags next) {
    VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = wrote;
    mb.dstAccessMask = next;
    vkCmdPipelineBarrier(cmd, from, to, 0, 1, &mb, 0, NULL, 0, NULL);
}

#define CS VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
#define RW (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT)

void contact_forget(ContactPass *p, VkCommandBuffer cmd) {
    barrier(cmd, CS, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdFillBuffer(cmd, p->seen.buf, 0, VK_WHOLE_SIZE, 0u);
    barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, CS, RW);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* `b` grown by `grow` guest pixels inside the scene, in pixels of which a guest pixel has k x k. */
static void box_out(const ContactWork *w, const ContactBox *b, int grow, int k, int32_t out[4]) {
    out[0] = k * clampi(b->x0 - grow, w->scene.x0, w->scene.x1);
    out[1] = k * clampi(b->y0 - grow, w->scene.y0, w->scene.y1);
    out[2] = k * clampi(b->x1 + grow, w->scene.x0, w->scene.x1);
    out[3] = k * clampi(b->y1 + grow, w->scene.y0, w->scene.y1);
}

static void stage(ContactPass *p, VkCommandBuffer cmd, int s, const Push *pc) {
    const int w = pc->box[2] - pc->box[0], h = pc->box[3] - pc->box[1];
    if (w <= 0 || h <= 0) return;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe[s]);
    vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof *pc, pc);
    vkCmdDispatch(cmd, (uint32_t)(w + GROUP - 1) / GROUP, (uint32_t)(h + GROUP - 1) / GROUP, 1);
    barrier(cmd, CS, VK_ACCESS_SHADER_WRITE_BIT, CS, RW);
}

void contact_record(ContactPass *p, VkCommandBuffer cmd, uint32_t set, VkImageView color, VkImageView depth,
                    const ContactWork *w) {
    const VkDescriptorImageInfo ii[2] = { { p->sampler, depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                          { VK_NULL_HANDLE, color, VK_IMAGE_LAYOUT_GENERAL } };
    VkWriteDescriptorSet ws[2];
    memset(ws, 0, sizeof ws);
    for (uint32_t i = 0; i < 2; i++) {
        ws[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        ws[i].dstSet = p->sets[set];
        ws[i].dstBinding = i;
        ws[i].descriptorCount = 1;
        ws[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        ws[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(p->dev, 2, ws, 0, NULL);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->sets[set], 0, NULL);

    Push pc;
    memset(&pc, 0, sizeof pc);
    const ContactCamera *c = &w->camera;
    const float k = (float)p->grid;
    box_out(w, &w->scene, 0, p->grid, pc.limit);
    pc.focal[0] = c->focal_x * k;
    pc.focal[1] = c->focal_y * k;
    pc.infinity_depth = c->infinity;
    pc.toward = c->range < 0.0f ? -1.0f : 1.0f;
    pc.clear_depth = w->clear_depth;
    pc.quantum = w->quantum;
    pc.radius = CONTACT_RADIUS * k;
    pc.reach = 2.0f * CONTACT_RADIUS / (c->focal_x + c->focal_y);
    pc.scale = p->scale;
    pc.grid = p->grid;
    pc.width = p->w * p->scale;
    pc.grid_width = p->w * p->grid;
    pc.camera = w->camera_id;
    /* A new surface darkens what lies within the radius of it. */
    const int reach = w->mode == CONTACT_SHADE ? CONTACT_RADIUS + 1 : 0;
    if (w->mode == CONTACT_SHADE) {
        box_out(w, &w->box, 2 * reach + BLUR_REACH, p->grid, pc.box);
        stage(p, cmd, STAGE_GRID, &pc);
        box_out(w, &w->box, reach + BLUR_REACH, p->grid, pc.box);
        stage(p, cmd, STAGE_OCCLUSION, &pc);
        for (pc.mode = 0; pc.mode < 2; pc.mode++) stage(p, cmd, STAGE_BLUR, &pc);
    }
    pc.mode = (int32_t)w->mode;
    box_out(w, &w->box, reach, p->scale, pc.box);
    stage(p, cmd, STAGE_APPLY, &pc);
}
