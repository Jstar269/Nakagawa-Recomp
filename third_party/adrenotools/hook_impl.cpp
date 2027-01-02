// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws
// Modified for Nakagawa Recomp, 2027: only loading a custom driver. One that does not load is an
// error here; upstream then loads the system's own driver without saying so (PROVENANCE.md).

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <dlfcn.h>
#include <android/dlext.h>
#include "linkernsbypass/android_linker_ns.h"
#include "hook_impl_params.h"
#include "hook_impl.h"

static HookImplParams *hook_params; //!< Where the driver is, and where to say how loading it went

__attribute__((visibility("default"))) void init_hook_param(void *param) {
    hook_params = reinterpret_cast<HookImplParams *>(param);
}

static void *fail(const char *step) {
    const char *why{dlerror()};
    snprintf(hook_params->error, sizeof(hook_params->error), "%s: %s", step, why ? why : "no reason given");
    return nullptr;
}

__attribute__((visibility("default"))) void *hook_android_dlopen_ext(const char *filename, int flags, const android_dlextinfo *extinfo) {
    // Ignore non-vulkan libraries: libvulkan names its driver "vulkan.<device>.so"
    if (!filename || strncmp(filename, "vulkan.", 7) != 0)
        return android_dlopen_ext(filename, flags, extinfo);

    if (!extinfo || extinfo->library_namespace == nullptr || !(extinfo->flags & ANDROID_DLEXT_USE_NAMESPACE))
        return fail("no namespace to load a driver into");

    auto driverNs{android_create_namespace(filename, hook_params->customDriverDir,
                                           hook_params->hookLibDir, ANDROID_NAMESPACE_TYPE_SHARED,
                                           nullptr, extinfo->library_namespace)};
    if (!driverNs)
        return fail("no namespace for the driver");

    // We depend on libandroid which is unlikely to be in the supplied driver namespace so we have to link it over
    android_link_namespaces(driverNs, nullptr, "libandroid.so");

    // Use our new namespace to load the vulkan driver
    auto newExtinfo{*extinfo};
    newExtinfo.library_namespace = driverNs;

    // By its path: a bare name would find a library of that name the namespace already holds, such as the
    // system's own driver, which Android's drawing may have loaded into this process
    char path[sizeof(hook_params->customDriverDir) + sizeof(hook_params->customDriverName)];
    snprintf(path, sizeof(path), "%s%s", hook_params->customDriverDir, hook_params->customDriverName);
    hook_params->driver = android_dlopen_ext(path, flags, &newExtinfo);
    return hook_params->driver ? hook_params->driver : fail("the driver");
}

__attribute__((visibility("default"))) void *hook_android_load_sphal_library(const char *filename, int flags) {
    // https://android.googlesource.com/platform/system/core/+/master/libvndksupport/linker.cpp
    for (const char *name : {"sphal", "vendor", "default"}) {
        if (auto vendorNs{android_get_exported_namespace(name)}) {
            android_dlextinfo dlextinfo{
                .flags = ANDROID_DLEXT_USE_NAMESPACE,
                .library_namespace = vendorNs,
            };

            return hook_android_dlopen_ext(filename, flags, &dlextinfo);
        }
    }

    return nullptr;
}
