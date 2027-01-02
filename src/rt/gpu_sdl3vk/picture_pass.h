/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * picture_pass.h - brightness, contrast, saturation, gamma and glow on the GPU (#2580). The presenter
 * hands the picture it is about to show to this pass, which copies it into an image of its own and
 * changes only that (shaders/picture.comp, the arithmetic of ../picture_controls.h). The presenter
 * then scales the result into the window in place of the picture.
 *
 * Presentation only: the picture itself, guest VRAM, captures and recordings never see it. It is made
 * on the first present that asks for it, so a run with neutral controls makes and runs nothing.
 */
#ifndef SR_PICTURE_PASS_H
#define SR_PICTURE_PASS_H

#include <stddef.h>
#include <vulkan/vulkan.h>

#include "../picture_controls.h"

typedef struct PicturePass PicturePass;

/* NULL, with the reason in error, when it cannot be made (a queue family without compute, or a
 * Vulkan object refused). */
PicturePass *picture_create(VkPhysicalDevice physical_device, VkDevice device, uint32_t queue_family,
                            char *error, size_t error_size);
/* Frees everything. No submission may still use the pass. NULL is fine. */
void picture_destroy(PicturePass *p);

/* Whether the image holds a w x h picture already. When not, picture_resize makes one that does, never
 * smaller than before on either side, so a movie between two scaled scenes makes nothing anew. No
 * submission may still use the pass then. 0 on failure: it holds no image. */
int picture_fits(const PicturePass *p, int w, int h);
int picture_resize(PicturePass *p, int w, int h);

/* Records the controls over `src` (w x h, in TRANSFER_SRC_OPTIMAL, a format a blit converts to
 * R8G8B8A8_UNORM), which is only read, and returns the image whose top left w x h holds the result,
 * in TRANSFER_SRC_OPTIMAL. The frames in flight share it, on one queue: the barriers order each
 * frame after the one before. */
VkImage picture_record(PicturePass *p, VkCommandBuffer cmd, VkImage src, int w, int h,
                       const PictureTerms *terms);

#endif /* SR_PICTURE_PASS_H */
