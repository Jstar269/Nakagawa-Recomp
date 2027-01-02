# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2027 the Nakagawa Recomp authors

# The four libraries that let a game draw with a graphics driver the player added (#6474,
# docs/ANDROID_GPU_DRIVER.md). Included by android/app/CMakeLists.txt for arm64-v8a only: the loader in
# third_party/adrenotools reads arm64 code. A game's process loads them only when the player chose an
# added driver.

enable_language(CXX)
set(NK_ADRENOTOOLS "${NK_REPO_ROOT}/third_party/adrenotools")
set(NK_GPU_CPP "${CMAKE_CURRENT_SOURCE_DIR}/src/main/cpp")

# Every function of the NDK's libvulkan.so at the app's lowest Android version, one
# NK_VULKAN_FUNCTION(name) each. A game's library links against the one of API 29 (ANDROID_TITLE_API in
# tools/nk_cli.py), which holds no other name. vkQueuePresentKHR has a body of its own (nk_gpu_vulkan.c).
find_library(NK_VULKAN_STUB vulkan REQUIRED)
execute_process(COMMAND "${CMAKE_NM}" -D --defined-only --format=just-symbols "${NK_VULKAN_STUB}"
    OUTPUT_VARIABLE nk_vulkan_symbols COMMAND_ERROR_IS_FATAL ANY)
string(REGEX MATCHALL "vk[A-Z][A-Za-z0-9]*" nk_vulkan_symbols "${nk_vulkan_symbols}")
list(REMOVE_DUPLICATES nk_vulkan_symbols)
if(NOT "vkQueuePresentKHR" IN_LIST nk_vulkan_symbols)
    message(FATAL_ERROR "${NK_VULKAN_STUB} names no vkQueuePresentKHR")
endif()
list(REMOVE_ITEM nk_vulkan_symbols vkQueuePresentKHR)
list(TRANSFORM nk_vulkan_symbols REPLACE "(.+)" "NK_VULKAN_FUNCTION(\\1)\n")
string(JOIN "" nk_vulkan_functions ${nk_vulkan_symbols})
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gpu_driver/nk_gpu_vulkan_functions.h"
    CONTENT "${nk_vulkan_functions}" @ONLY)

function(nk_gpu_library name)
    add_library(${name} SHARED ${ARGN})
    target_include_directories(${name} PRIVATE "${NK_ADRENOTOOLS}" "${CMAKE_CURRENT_BINARY_DIR}/gpu_driver")
    target_compile_options(${name} PRIVATE -O2 -Wall -Wextra -Werror -fvisibility=hidden
        $<$<COMPILE_LANGUAGE:CXX>:-std=c++20 -fno-exceptions -fno-rtti>)
    # No C++ runtime symbol may reach the libraries of Android that share a namespace with the hooks.
    target_link_options(${name} PRIVATE -Wl,-z,max-page-size=16384 -Wl,--exclude-libs,ALL)
endfunction()

# The upstream files stay as they are: what newer compilers say about them is no error.
set_source_files_properties("${NK_ADRENOTOOLS}/hook_impl.cpp" "${NK_ADRENOTOOLS}/linkernsbypass/android_linker_ns.cpp"
    PROPERTIES COMPILE_OPTIONS "-Wno-missing-designated-field-initializers;-Wno-format-truncation")

# hook_impl and main_hook keep upstream's names: driver.cpp loads them by name into a namespace of their
# own, where -z global puts main_hook ahead of the libraries the second libvulkan.so calls.
nk_gpu_library(hook_impl "${NK_ADRENOTOOLS}/hook_impl.cpp"
    "${NK_ADRENOTOOLS}/linkernsbypass/android_linker_ns.cpp" "${NK_ADRENOTOOLS}/linkernsbypass/elf_soname_patcher.cpp")
target_link_libraries(hook_impl PRIVATE android log dl)
nk_gpu_library(main_hook "${NK_ADRENOTOOLS}/main_hook.c")
target_link_options(main_hook PRIVATE -Wl,-z,global)
target_link_libraries(main_hook PRIVATE hook_impl)

nk_gpu_library(nk_gpu_driver "${NK_GPU_CPP}/nk_gpu_driver.cpp" "${NK_ADRENOTOOLS}/driver.cpp"
    "${NK_ADRENOTOOLS}/linkernsbypass/android_linker_ns.cpp" "${NK_ADRENOTOOLS}/linkernsbypass/elf_soname_patcher.cpp")
target_link_libraries(nk_gpu_driver PRIVATE android log dl)

# The game's library finds this one by its DT_SONAME; the file must not have that name, or the linker
# would take it from the app's library folder for every game.
nk_gpu_library(nk_gpu_vulkan "${NK_GPU_CPP}/nk_gpu_vulkan.c")
set_target_properties(nk_gpu_vulkan PROPERTIES NO_SONAME ON)
target_link_options(nk_gpu_vulkan PRIVATE -Wl,-soname,libvulkan.so)
target_link_libraries(nk_gpu_vulkan PRIVATE log dl)
