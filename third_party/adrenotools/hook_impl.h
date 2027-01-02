// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws
// Modified for Nakagawa Recomp, 2027: only the two functions that load a driver (PROVENANCE.md).

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <android/dlext.h>

void init_hook_param(void *param);

void *hook_android_dlopen_ext(const char *filename, int flags, const android_dlextinfo *extinfo);

void *hook_android_load_sphal_library(const char *filename, int flags);

#ifdef __cplusplus
}
#endif
