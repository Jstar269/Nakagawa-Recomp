/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2027 the Nakagawa Recomp authors */

/* A graphics driver the player added (#6474), docs/ANDROID_GPU_DRIVER.md. */

#ifndef NK_GPU_DRIVER_H
#define NK_GPU_DRIVER_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opens a second copy of Android's libvulkan.so that uses the driver <driver_dir><driver_name>
   (driver_dir ends in '/'), and makes it list its graphics devices once. hook_dir is the app's native
   library folder. Returns the library, with the device's name in text, or NULL with the reason there.
   Nothing the game will use is touched on a failure: the built-in driver is still there for it. */
void *nk_gpu_driver_open(const char *hook_dir, const char *driver_dir, const char *driver_name,
                         char *text, size_t text_size);

/* In the library that stands in for libvulkan.so (nk_gpu_vulkan.c): sends every Vulkan function to
   vulkan, which nk_gpu_driver_open returned, and deletes the file marker once the game has shown
   NK_GPU_DRIVER_PICTURES pictures with it. */
void nk_gpu_vulkan_bind(void *vulkan, const char *marker);

/* About a second of play. A driver that gets this far has started the game. */
#define NK_GPU_DRIVER_PICTURES 60

#ifdef __cplusplus
}
#endif

#endif
