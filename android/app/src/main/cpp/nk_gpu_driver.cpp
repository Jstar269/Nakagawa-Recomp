/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2027 the Nakagawa Recomp authors */

/*
 * Loads the graphics driver a player added (#6474, docs/ANDROID_GPU_DRIVER.md). Built for arm64-v8a
 * as libnk_gpu_driver.so, which GpuDriverStart loads in a game's process, and only when the player
 * chose an added driver. An app may not load a driver into Android's own libvulkan.so, so
 * third_party/adrenotools opens a second copy of that library and gives it the driver.
 */

#include "nk_gpu_driver.h"

#include <dlfcn.h>
#include <jni.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "driver.h"

/* The functions nk_gpu_vulkan.c sends on, so that it never has one missing. */
#define NK_VULKAN_FUNCTION(name) #name,
static const char *const k_functions[] = {
#include "nk_gpu_vulkan_functions.h"
    "vkQueuePresentKHR"
};
#undef NK_VULKAN_FUNCTION

/* The name of the first graphics device the library lists, in text, or why there is none. A driver for
   another chip loads without an error and lists nothing. */
static bool first_device(void *vulkan, char *text, size_t text_size) {
    auto create = reinterpret_cast<PFN_vkCreateInstance>(dlsym(vulkan, "vkCreateInstance"));
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(dlsym(vulkan, "vkDestroyInstance"));
    auto list = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(dlsym(vulkan, "vkEnumeratePhysicalDevices"));
    auto describe = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        dlsym(vulkan, "vkGetPhysicalDeviceProperties"));
    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;   /* what the presenter asks for (sdl3vk.c) */
    VkInstanceCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult result = create(&info, nullptr, &instance);
    if (result != VK_SUCCESS) {
        snprintf(text, text_size, "vkCreateInstance answered %d", result);
        return false;
    }
    uint32_t count = 1;
    VkPhysicalDevice device = VK_NULL_HANDLE;
    result = list(instance, &count, &device);
    bool found = (result == VK_SUCCESS || result == VK_INCOMPLETE) && count > 0;
    if (found) {
        VkPhysicalDeviceProperties properties = {};
        describe(device, &properties);
        found = properties.apiVersion >= VK_API_VERSION_1_1;
        snprintf(text, text_size, "%s%s", properties.deviceName, found ? "" : " has no Vulkan 1.1");
    } else {
        snprintf(text, text_size, "the driver lists no graphics device (%d)", result);
    }
    destroy(instance, nullptr);
    return found;
}

extern "C" __attribute__((visibility("default"))) void *nk_gpu_driver_open(
    const char *hook_dir, const char *driver_dir, const char *driver_name, char *text, size_t text_size) {
    static HookImplParams params;   /* the hooks keep it for the life of the process */
    if (snprintf(params.hookLibDir, sizeof(params.hookLibDir), "%s", hook_dir) >= (int)sizeof(params.hookLibDir) ||
        snprintf(params.customDriverDir, sizeof(params.customDriverDir), "%s", driver_dir) >=
            (int)sizeof(params.customDriverDir) ||
        snprintf(params.customDriverName, sizeof(params.customDriverName), "%s", driver_name) >=
            (int)sizeof(params.customDriverName)) {
        snprintf(text, text_size, "a path is too long");
        return nullptr;
    }
    void *vulkan = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL, &params);
    if (!vulkan) {
        snprintf(text, text_size, "%s", params.error);
        return nullptr;
    }
    for (const char *name : k_functions) {
        if (!dlsym(vulkan, name)) {
            snprintf(text, text_size, "this Android's libvulkan.so has no %s", name);
            return nullptr;
        }
    }
    /* Android's libvulkan.so asks for its driver here, and goes on with none when it gets none. */
    char device[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE + 64];
    bool found = first_device(vulkan, device, sizeof(device));
    if (!params.driver) {
        snprintf(text, text_size, "%s", params.error[0] ? params.error : "Android did not ask for a driver");
        return nullptr;
    }
    snprintf(text, text_size, "%s", device);
    return found ? vulkan : nullptr;
}

/* A Java string as the C string it came from: GpuDrivers keeps folder and file names to ASCII. */
static bool copy_string(JNIEnv *env, jstring from, char *to, size_t size) {
    const jsize units = env->GetStringLength(from);
    const jsize bytes = env->GetStringUTFLength(from);
    if (bytes < 0 || (size_t)bytes >= size) return false;
    env->GetStringUTFRegion(from, 0, units, to);
    to[bytes] = 0;
    return true;
}

/* GpuDriverStart.open: the library as a number, or 0; answer[0] takes the device's name or the reason. */
extern "C" JNIEXPORT jlong JNICALL Java_io_github_jstar269_nakagawa_GpuDriverStart_open(
    JNIEnv *env, jclass, jstring hook_dir, jstring driver_dir, jstring driver_name, jobjectArray answer) {
    char hooks[1024], folder[1024], name[256], text[512] = "a path is too long";
    void *vulkan = nullptr;
    if (copy_string(env, hook_dir, hooks, sizeof(hooks)) && copy_string(env, driver_dir, folder, sizeof(folder)) &&
        copy_string(env, driver_name, name, sizeof(name))) {
        vulkan = nk_gpu_driver_open(hooks, folder, name, text, sizeof(text));
    }
    /* The text may quote a driver: only ASCII reaches NewStringUTF, which aborts on anything else. */
    for (char *c = text; *c; c++) {
        if (*c < 0x20 || *c > 0x7e) *c = '?';
    }
    jstring said = env->NewStringUTF(text);
    if (said) env->SetObjectArrayElement(answer, 0, said);
    return env->ExceptionCheck() ? 0 : reinterpret_cast<jlong>(vulkan);
}
