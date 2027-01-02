// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws
// Modified for Nakagawa Recomp, 2027: only opening libvulkan with a custom driver, and a reason
// for each failure (PROVENANCE.md).

#include <cstdio>
#include <dlfcn.h>
#include "driver.h"
#include "linkernsbypass/android_linker_ns.h"

void *adrenotools_open_libvulkan(int dlopenFlags, HookImplParams *params) {
    auto fail{[&](const char *step) -> void * {
        const char *why{dlerror()};
        snprintf(params->error, sizeof(params->error), "%s: %s", step, why ? why : "no reason given");
        return nullptr;
    }};

    // Bail out if linkernsbypass failed to load: this Android's linker is not laid out as it expects
    if (!linkernsbypass_load_status())
        return fail("the linker's namespaces are out of reach");

    // Create a namespace that can isolate our hook from the classloader namespace
    auto hookNs{android_create_namespace("adrenotools-libvulkan", params->hookLibDir, nullptr, ANDROID_NAMESPACE_TYPE_SHARED, nullptr, nullptr)};
    if (!hookNs)
        return fail("no namespace for the hooks");

    // Link it to the default namespace so the hook can use libandroid etc
    if (!linkernsbypass_link_namespace_to_default_all_libs(hookNs))
        return fail("the hooks' namespace could not be linked");

    // Preload the hook implementation, otherwise we get a weird issue where despite being in NEEDED of the hook lib the hook's symbols will overwrite ours and cause an infinite loop
    auto hookImpl{linkernsbypass_namespace_dlopen("libhook_impl.so", RTLD_NOW, hookNs)};
    if (!hookImpl)
        return fail("libhook_impl.so");

    // Pass parameters to the hook implementation
    auto initHookParam{reinterpret_cast<void (*)(void *)>(dlsym(hookImpl, "init_hook_param"))};
    if (!initHookParam)
        return fail("libhook_impl.so");

    initHookParam(params);

    // Load the libvulkan hook into the isolated namespace
    if (!linkernsbypass_namespace_dlopen("libmain_hook.so", RTLD_GLOBAL, hookNs))
        return fail("libmain_hook.so");

    // A null directory selects memfd, which every Android the app supports (11 and newer) has
    auto vulkan{linkernsbypass_namespace_dlopen_unique("/system/lib64/libvulkan.so", nullptr, dlopenFlags, hookNs)};
    return vulkan ? vulkan : fail("a second copy of libvulkan.so");
}
