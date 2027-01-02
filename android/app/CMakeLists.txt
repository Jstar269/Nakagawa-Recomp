# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

# Native half of the Android app, driven by Gradle (android/app/build.gradle.kts) through the
# NDK's CMake toolchain, once per ABI. It builds, from source:
#   - SDL3 3.4.22 and SDL3_ttf 3.2.2 at the commits hosted CI pins for Linux (libSDL3.so,
#     libSDL3_ttf.so; SDL3_ttf with its vendored FreeType, HarfBuzz, plutosvg and plutovg);
#   - the player (launcher) as libmain.so, from the repository's own CMakeLists.txt;
#   - one runtime library per bundled title, libnk_title_<id>.so, from a package's generated C
#     (nk_add_title_runtime in the top-level CMakeLists.txt). Packages are built on a PC by the
#     ordinary route (tests/fixtures/showcase/showcase.py for the showcase demos) and named by
#     NK_ANDROID_TITLES; no game data and no generated C is part of the repository.
# The dependency sources are fetched once into NK_ANDROID_DEPS_DIR (default build/android-deps,
# ignored), or declared there by the builder with NK_ANDROID_DEPS_FETCH OFF, and checked against
# the pinned commits (deps.cmake).

cmake_minimum_required(VERSION 3.22)
project(nakagawa_android LANGUAGES C)

get_filename_component(NK_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(NK_ANDROID_DEPS_DIR "${NK_REPO_ROOT}/build/android-deps" CACHE PATH
    "Where the pinned SDL3 and SDL3_ttf sources are fetched")
# Semicolon-separated <title-id>=<code-name>=<package-dir> entries (build.gradle.kts writes them
# from nk.titles): the library is libnk_title_<title-id>.so, the catalogue's id, and the package's
# generated C files are <code-name>_recomp*.c.
set(NK_ANDROID_TITLES "" CACHE STRING
    "Bundled title packages: <title-id>=<code-name>=<package-dir>;...")

include("${CMAKE_CURRENT_SOURCE_DIR}/deps.cmake")   # NK_SDL3_DIR, NK_SDL3_TTF_DIR

# Android's symbol stripping leaves source locations in assertion messages and
# C++ type names. Keep those locations useful without embedding the build host.
add_compile_options(
    "-ffile-prefix-map=${NK_REPO_ROOT}=."
    "-ffile-prefix-map=${NK_ANDROID_DEPS_DIR}=android-deps"
    "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=android-build"
    "-ffile-prefix-map=${CMAKE_ANDROID_NDK}=android-ndk"
)

# SDL3 and SDL3_ttf (with its vendored libraries) build optimized in the debug APK too (#4621):
# the pause menu draws through SDL's software renderer and blitters, and their -O0 copies in a
# debug APK left the menu far slower on a handheld than the -O2 game library around it. The
# option comes after the Debug type's -O0, so the later -O2 wins; -g, the symbols and the APK's
# debuggable flag stay as the build type sets them, and the release build keeps its own level.
# The game library and the UI units already build at -O2 whatever the build type (CMakeLists.txt
# at the repository root). Only these two subdirectories get it: the directory's options are
# restored before the repository's own.
get_directory_property(nk_android_compile_options COMPILE_OPTIONS)
add_compile_options($<$<CONFIG:Debug>:-O2>)

# SDL3: the shared library SDLActivity loads, with Vulkan.
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_VULKAN ON CACHE BOOL "" FORCE)
add_subdirectory("${NK_SDL3_DIR}" sdl3 EXCLUDE_FROM_ALL)

# SDL3_ttf with the vendored FreeType and HarfBuzz, as CI builds it for Linux.
set(BUILD_SHARED_LIBS ON CACHE BOOL "" FORCE)
set(SDLTTF_VENDORED ON CACHE BOOL "" FORCE)
set(SDLTTF_HARFBUZZ ON CACHE BOOL "" FORCE)
set(SDLTTF_SAMPLES OFF CACHE BOOL "" FORCE)
set(SDLTTF_INSTALL OFF CACHE BOOL "" FORCE)
set(SDLTTF_STRICT ON CACHE BOOL "" FORCE)
add_subdirectory("${NK_SDL3_TTF_DIR}" sdl3_ttf EXCLUDE_FROM_ALL)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${nk_android_compile_options}")

# The repository's own build: nakagawa_core, the player (libmain.so on Android) and
# nk_add_title_runtime(). EXCLUDE_FROM_ALL keeps its host tests out of the Android build.
set(BUILD_PLAYER ON CACHE BOOL "" FORCE)
add_subdirectory("${NK_REPO_ROOT}" nk EXCLUDE_FROM_ALL)

set(nk_android_targets nakagawa_player SDL3-shared SDL3_ttf-shared)
if(CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
    include("${CMAKE_CURRENT_SOURCE_DIR}/gpu_driver.cmake")
    # Gradle builds the player by name, for every ABI, and these with it.
    add_dependencies(nakagawa_player hook_impl main_hook nk_gpu_driver nk_gpu_vulkan)
endif()
foreach(pair IN LISTS NK_ANDROID_TITLES)
    if(NOT pair MATCHES "^([A-Za-z0-9._-]+)=([A-Za-z0-9._-]+)=(.+)$")
        message(FATAL_ERROR
            "NK_ANDROID_TITLES entry '${pair}' is not <title-id>=<code-name>=<package-dir>")
    endif()
    set(title_id "${CMAKE_MATCH_1}")
    set(code_name "${CMAKE_MATCH_2}")
    file(TO_CMAKE_PATH "${CMAKE_MATCH_3}" package_dir)   # Gradle on Windows passes backslashes
    set(target "nk_title_${title_id}")
    # Apply before the runtime's object libraries are created, including generated C.
    add_compile_options("-ffile-prefix-map=${package_dir}=generated/${title_id}")
    nk_add_title_runtime(${target} "${package_dir}" "${code_name}")
    # The Android process start and end (pid and exit status for the launcher).
    target_sources(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp/nk_android_title.c")
    target_include_directories(${target} PRIVATE "${NK_REPO_ROOT}/src/core")
    # exit(), _exit() and atexit() in the runtime go through the shim (see nk_android_title.c).
    target_link_options(${target} PRIVATE -Wl,--wrap=exit -Wl,--wrap=_exit -Wl,--wrap=_Exit
        -Wl,--wrap=atexit)
    list(APPEND nk_android_targets ${target})
endforeach()

# Gradle builds this target; it pulls in everything the APK packages.
add_custom_target(nk_android ALL)
add_dependencies(nk_android ${nk_android_targets})
