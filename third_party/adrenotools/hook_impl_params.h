// SPDX-License-Identifier: BSD-2-Clause
// Copyright © 2021 Billy Laws
// Modified for Nakagawa Recomp, 2027: only the custom driver's fields, and the result (PROVENANCE.md).

#pragma once

/**
 * @brief Holds the parameters needed for all hooks, and what came of them
 * @note Plain arrays: each library links its own C++ runtime, so no C++ type crosses from one to the other
 */
struct HookImplParams {
    char hookLibDir[1024];       //!< getApplicationInfo().nativeLibraryDir: the directory holding the built hooks
    char customDriverDir[1024];  //!< The directory to load the driver and its own libraries from, ending in '/'
    char customDriverName[256];  //!< The driver's file name there

    void *driver;                //!< The loaded custom driver, nullptr until libvulkan asked for its driver
    char error[512];             //!< Why there is none
};
