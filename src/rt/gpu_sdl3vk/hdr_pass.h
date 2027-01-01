/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * hdr_pass.h - the last step of an HDR10 present (#2298). The presenter draws the whole window, the
 * game, the HUD, the in-game UI and the pause menu, into this pass's own 8-bit picture instead of
 * the swapchain image, exactly as it draws an SDR one. The pass then encodes that picture for an
 * HDR10 swapchain (shaders/hdr10.comp) with white at a fixed luminance, so everything in the window
 * shares one white and nothing is brightened beyond it.
 *
 * Presentation only: the guest's frame, guest VRAM, captures and recordings never see it.
 */
#ifndef SR_HDR_PASS_H
#define SR_HDR_PASS_H

#include <stddef.h>
#include <vulkan/vulkan.h>

typedef struct HdrPass HdrPass;

/* The picture's format: one the presenter draws into (sdl3vk_swap_format_order), and one every
 * device can read in a compute shader. */
#define HDR_PICTURE_FORMAT VK_FORMAT_R8G8B8A8_UNORM

/* NULL, with the reason in error, when it cannot be made (a queue family without compute, or a
 * Vulkan object refused). */
HdrPass *hdr_create(VkPhysicalDevice physical_device, VkDevice device, uint32_t queue_family,
                    char *error, size_t error_size);
/* Frees everything. No submission may still use the pass. NULL is fine. */
void hdr_destroy(HdrPass *p);

/* Reuse the images at the same size and format. Pass the HDR10 format, or R32_UINT on Vulkan 1.0.
 * No submission may still use the pass. On failure returns 0 and holds no images. */
int hdr_resize(HdrPass *p, uint32_t w, uint32_t h, VkFormat format);
VkImage hdr_picture(const HdrPass *p);

/* Starts a frame: the picture, its old content dropped, in TRANSFER_DST_OPTIMAL. The frames in
 * flight share it, on one queue: the barriers order each frame after the one before. */
void hdr_begin(HdrPass *p, VkCommandBuffer cmd);
/* Encodes the picture (in TRANSFER_DST_OPTIMAL, all writes to it made by transfers, or by a render
 * pass that hands it back to them) with white at `nits`, and copies the result to `dst`, a w x h
 * image of format A2B10G10R10 or, with red_high, A2R10G10B10, in TRANSFER_DST_OPTIMAL. */
void hdr_encode(HdrPass *p, VkCommandBuffer cmd, VkImage dst, float nits, int red_high);
/* What the last encode copied, left in TRANSFER_SRC_OPTIMAL for the selftest. */
VkImage hdr_encoded(const HdrPass *p);
#ifdef SR_VIDEOREC_SELFTEST
extern VkFormat hdr_test_backing;
enum { HDR_TEST_UNSUPPORTED = 1, HDR_TEST_WIDTH, HDR_TEST_HEIGHT, HDR_TEST_VK10, HDR_TEST_IMAGE, HDR_TEST_VIEW, HDR_TEST_BOTH };
extern int hdr_test_limit;
#endif

#endif /* SR_HDR_PASS_H */
