/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2027 the Nakagawa Recomp authors */

/*
 * Stands in for libvulkan.so in a game's process when the player's own graphics driver is in use
 * (#6474, docs/ANDROID_GPU_DRIVER.md). The file is libnk_gpu_vulkan.so, its DT_SONAME libvulkan.so.
 *
 * A game's library and SDL3 name libvulkan.so as a library they need. Android's linker looks for that
 * name first among the libraries already loaded in the app's own namespace (find_library_internal in
 * bionic's linker.cpp, read for Android 10, 11 and 14 to 17), so once GpuDriverStart has loaded this one
 * they get it, and packages built before this file existed do too. Without an added driver this library
 * is never loaded, and nothing changes.
 *
 * Each function jumps to the same function of the library that was given to nk_gpu_vulkan_bind, with
 * its arguments untouched. vkQueuePresentKHR also counts the pictures shown, because a start counts as
 * good only when the game drew with the driver. The presenter calls it by name (sdl3vk.c), never
 * through a pointer from vkGetDeviceProcAddr.
 */

/* Any other compile, such as contrib-check's on a PC, has no nk_gpu_vulkan_functions.h: the build writes it. */
#if defined(__ANDROID__) || defined(NK_GPU_VULKAN_HOST_TEST)

#include "nk_gpu_driver.h"

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#if defined(__ANDROID__)
#include <android/log.h>
#include <jni.h>
#define NK_SAY(...) __android_log_print(ANDROID_LOG_INFO, "nakagawa", __VA_ARGS__)
#else
#define NK_SAY(...) (void)fprintf(stderr, __VA_ARGS__)   /* the host test, tools/test_android_gpu_driver.py */
#endif

/* nk_gpu_target_<name> holds the function that <name> jumps to. The build writes the list: every function
   of the libvulkan.so that a game's library links against, less vkQueuePresentKHR
   (android/app/gpu_driver.cmake). */
#define NK_VULKAN_FUNCTION(name) __attribute__((visibility("hidden"))) void *nk_gpu_target_##name;
#include "nk_gpu_vulkan_functions.h"
#undef NK_VULKAN_FUNCTION

#if defined(__aarch64__)
/* x16 is the register any call between libraries may lose; hint 34 is BTI C. */
#define NK_JUMP(name) " hint #34\n adrp x16, nk_gpu_target_" name "\n" \
                      " ldr x16, [x16, :lo12:nk_gpu_target_" name "]\n br x16\n"
#elif defined(__x86_64__)   /* the host test */
#define NK_JUMP(name) " endbr64\n jmp *nk_gpu_target_" name "(%rip)\n"
#endif
#define NK_VULKAN_FUNCTION(name) \
    __asm__(".text\n.balign 16\n.globl " #name "\n.type " #name ", %function\n" #name ":\n" NK_JUMP(#name) \
            ".size " #name ", . - " #name "\n");
#include "nk_gpu_vulkan_functions.h"
#undef NK_VULKAN_FUNCTION

static PFN_vkQueuePresentKHR s_present;
static char s_marker[1024];
static atomic_int s_pictures;

__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info) {
    const VkResult result = s_present(queue, info);
    /* VK_SUBOPTIMAL_KHR, a positive code, shows the picture too. */
    if (result >= 0 && atomic_load_explicit(&s_pictures, memory_order_relaxed) < NK_GPU_DRIVER_PICTURES &&
        atomic_fetch_add(&s_pictures, 1) + 1 == NK_GPU_DRIVER_PICTURES) {
        NK_SAY("GPU_DRIVER_STARTED pictures=%d%s\n", NK_GPU_DRIVER_PICTURES,
               unlink(s_marker) == 0 ? "" : " (its start could not be recorded as good)");
    }
    return result;
}

__attribute__((visibility("default"))) void nk_gpu_vulkan_bind(void *vulkan, const char *marker) {
    (void)snprintf(s_marker, sizeof(s_marker), "%s", marker);
    *(void **)&s_present = dlsym(vulkan, "vkQueuePresentKHR");
#define NK_VULKAN_FUNCTION(name) nk_gpu_target_##name = dlsym(vulkan, #name);
#include "nk_gpu_vulkan_functions.h"
#undef NK_VULKAN_FUNCTION
}

#if defined(__ANDROID__)
/* GpuDriverStart.bind: vulkan is the number GpuDriverStart.open returned. */
JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_GpuDriverStart_bind(JNIEnv *env, jclass cls, jlong vulkan,
                                                                            jstring marker) {
    (void)cls;
    const char *path = (*env)->GetStringUTFChars(env, marker, NULL);
    if (!path) return;   /* out of memory: Java throws it, and the game does not start */
    nk_gpu_vulkan_bind((void *)(intptr_t)vulkan, path);
    (*env)->ReleaseStringUTFChars(env, marker, path);
}
#endif

#endif /* __ANDROID__ || NK_GPU_VULKAN_HOST_TEST */
