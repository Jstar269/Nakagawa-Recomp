/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026-2027 the Nakagawa Recomp authors */
/*
 * contact_pass.h - contact shadows (#6388): the compute pass that darkens the corners of a 3D scene from
 * its depth (shaders/contact.comp names the published techniques), and the camera it needs, taken from the
 * game's own projection matrix. Nothing here knows the GE: contact_gpu.inc decides what is scene and when.
 */
#ifndef SR_CONTACT_PASS_H
#define SR_CONTACT_PASS_H

#include <stddef.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

/* What a projection and a viewport say about the depth they leave. A point at the distance w has the depth
 * infinity + range / w, so 1 / w, which is a straight line across the screen on a flat surface, is the
 * depth's distance from `infinity`. */
typedef struct {
    float focal_x, focal_y;   /* guest pixels a unit of slope covers */
    float infinity, range;    /* in depth steps, 0 to 65535; range < 0: nearer is a smaller depth */
    float near_w, far_w;      /* the planes of the matrix; far_w is INFINITY where it has none */
} ContactCamera;

/* The camera of `proj` (column-major, clip = proj * v) with the viewport's scale and centre. 0 when it is
 * no perspective: then there is no distance to find, and nothing to shade. */
int contact_camera(const float proj[16], float xs, float ys, float zs, float zc, ContactCamera *out);
/* Whether two are one camera but for rounding, as when a game multiplies each object's matrix into it. */
int contact_camera_same(const ContactCamera *a, const ContactCamera *b);

typedef struct { int x0, y0, x1, y1; } ContactBox;   /* guest pixels, half-open */

typedef enum {
    CONTACT_SHADE = 0,   /* darken what is new since the last pass, or newly occluded */
    CONTACT_SEEN,        /* only note the camera's new surfaces, which a later pass shades */
    CONTACT_NEVER        /* only note new pixels as no surface */
} ContactMode;

typedef struct {
    ContactMode mode;
    ContactCamera camera;
    uint32_t camera_id;       /* 1 to CONTACT_CAMERAS */
    ContactBox box;           /* what may have to change */
    ContactBox scene;         /* what the scene's depth clear covered: no depth outside it is read */
    float clear_depth, quantum;
} ContactWork;

#define CONTACT_CAMERAS 127
/* How far an occluder reaches, in guest pixels: no game says how long a metre is, so it is a fixed share of
 * the picture, 12 of 272 lines. */
#define CONTACT_RADIUS 12

typedef struct ContactPass ContactPass;

/* A pass over pictures of w x h guest pixels at `scale`, with `sets` descriptor sets. NULL, with the reason
 * in error, when the device refuses one of its objects. */
ContactPass *contact_create(VkPhysicalDevice physical_device, VkDevice device, uint32_t w, uint32_t h, int scale,
                            uint32_t sets, char *error, size_t error_size);
/* Frees everything. No submission may still use the pass. NULL is fine. */
void contact_destroy(ContactPass *p);
/* The pass forgets every pixel: a new scene begins. */
void contact_forget(ContactPass *p, VkCommandBuffer cmd);
/* Records one pass with descriptor set `set`, which no submission in flight may still use. `color` (RGBA8,
 * GENERAL) is changed in place, `depth` (SHADER_READ_ONLY_OPTIMAL) read; earlier writes to both must be
 * visible to compute shaders. */
void contact_record(ContactPass *p, VkCommandBuffer cmd, uint32_t set, VkImageView color, VkImageView depth,
                    const ContactWork *w);

#endif /* SR_CONTACT_PASS_H */
