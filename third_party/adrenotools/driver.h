// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws
// Modified for Nakagawa Recomp, 2027: one function, for a custom driver only (PROVENANCE.md).

#pragma once

#include "hook_impl_params.h"

/**
 * @brief Opens a new libvulkan.so instance that loads the custom driver `params` names
 * @remark IMPORTANT: The app MUST be packaged w/ useLegacyPackaging = true. The reason for this is
 * that we install the hook in hookLibDir; but this folder won't be set correctly when useLegacyPackaging == false
 * because Android expects to read the *.so directly from the apk (instead of decompressing them into nativeLibraryDir).
 * @param dlopenFlags The dlopen mode to use when opening libvulkan
 * @param params Where the hooks and the driver are. The hooks keep this pointer and write `driver` and `error`
 * through it, so it has to outlive the library. libvulkan loads its driver at its first instance-level call:
 * only after one do `driver` and `error` say how that went.
 * @return The library, or nullptr with the reason in `params->error`
 */
void *adrenotools_open_libvulkan(int dlopenFlags, HookImplParams *params);
