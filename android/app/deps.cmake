# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

# The pinned native dependencies of the Android app, fetched from source: SDL3 3.4.22 and
# SDL3_ttf 3.2.2 at the commits hosted CI builds for Linux (.github/workflows/ci.yml), SDL3_ttf
# with its FreeType, HarfBuzz and PlutoSVG submodules. Included by android/app/CMakeLists.txt, and
# run as a script (cmake -DNK_ANDROID_DEPS_DIR=<dir> -P deps.cmake) by Gradle before Java
# compilation, because the app's Java build uses SDL's android-project classes from the same
# checkout. A checkout whose fetch completed at the pinned commit is reused with no network access:
# its stamp, <name>.ok beside it, is written last, after the submodules and the final HEAD check,
# so a fetch that failed or was killed partway (a checkout without its submodules) is redone.
#
# NK_ANDROID_DEPS_FETCH OFF (Gradle's -Pnk.depsFetch=false) is for a build from declared sources,
# such as a distribution's: the folders under NK_ANDROID_DEPS_DIR are the builder's, put there
# beforehand, and this file never fetches, deletes or writes anything. It checks, offline, that
# each is a Git checkout at its pinned commit, SDL_ttf's four submodules included (each an
# initialized submodule or a checkout of its own in that place), and stops naming the first that
# is not. docs/ANDROID_DEVELOPMENT.md ("Dependency sources") lists the revisions and licences.

set(NK_SDL3_URL https://github.com/libsdl-org/SDL.git)
set(NK_SDL3_COMMIT 4efb4a0d95e8187a77f2574d197e6843e483c5bf)        # release-3.4.22
# A game package made for one app opens in another only when both apps have the same libSDL3.so, byte
# for byte (sdl3_library_sha256, src/core/nk_title_manifest.c). So the library's bytes are fixed (#6457):
# the revision text SDL's build writes into it is given here instead of read from Git, because SDL
# reads Git only for a source folder in certain places. These are v0.1.0's text and the SHA-256 of
# its arm64 library: a release build, stripped, with the Windows NDK build.gradle.kts names.
# build.gradle.kts and the release check compare it. A new SDL3, NDK or minSdk changes the hash, and then
# every game on Android has to be built again: change it on purpose, and say so in the release notes.
set(NK_SDL3_REVISION SDL-3.4.22-4efb4a0)
set(NK_SDL3_ANDROID_ARM64_SHA256 0c40192c6cbd0297786c969d2ff3bb61b972a980da60b20a88cee136df96ca97)
set(NK_SDL3_TTF_URL https://github.com/libsdl-org/SDL_ttf.git)
set(NK_SDL3_TTF_COMMIT a1ce3670aec736ecbf0936c43f2f0cc53aa61e5b)    # release-3.2.2
# The submodule commits SDL_ttf release-3.2.2 records, which the Android build compiles in
# (SDLTTF_VENDORED). A fetch checks them too, so this list cannot drift from the pinned SDL_ttf.
set(NK_SDL3_TTF_SUBMODULES
    "external/freetype=9973564cfa63763a3e4ac67c09147899539b1e07"   # libsdl-org/freetype VER-2-13-2-SDL
    "external/harfbuzz=564bf9818a18709776856533829c0c04950773d6"   # libsdl-org/harfbuzz 8.5.0-SDL
    "external/plutosvg=2983eb6919feea272d793bc386384e3f5b97b03c"   # libsdl-org/plutosvg v0.0.6-SDL
    "external/plutovg=3e6f922f453da1c9e7d1d7f66cac1d9724a18b47")   # libsdl-org/plutovg v0.0.12

if(NOT NK_ANDROID_DEPS_DIR)
    message(FATAL_ERROR "deps.cmake: set NK_ANDROID_DEPS_DIR")
endif()
if(NOT DEFINED NK_ANDROID_DEPS_FETCH)
    set(NK_ANDROID_DEPS_FETCH ON)
endif()
find_package(Git REQUIRED)

# The commit checked out in <dir>, or "" when <dir> is not a checkout of its own: without a .git
# there, git would answer for an enclosing repository (build/android-deps is inside this one).
function(nk_git_head dir out)
    set(head "")
    if(EXISTS "${dir}/.git")
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse HEAD
            OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    set(${out} "${head}" PARENT_SCOPE)
endfunction()

# "" when <dir> is a checkout at <commit> with each <path>=<commit> of <submodules> checked out at
# its commit, else what is not. Reads only; runs offline.
function(nk_pinned_problem name dir commit submodules out)
    nk_git_head("${dir}" head)
    if(head STREQUAL "")
        set(${out} "${name}: ${dir} is not a Git checkout" PARENT_SCOPE)
        return()
    endif()
    if(NOT head STREQUAL commit)
        set(${out} "${name}: ${dir} is at ${head}, not the pinned ${commit}" PARENT_SCOPE)
        return()
    endif()
    foreach(entry IN LISTS submodules)
        string(REPLACE "=" ";" pair "${entry}")
        list(GET pair 0 path)
        list(GET pair 1 pinned)
        nk_git_head("${dir}/${path}" sub_head)
        if(sub_head STREQUAL "")
            set(${out} "${name}: ${dir}/${path} is not checked out (git -C ${dir} submodule update --init)"
                PARENT_SCOPE)
            return()
        endif()
        if(NOT sub_head STREQUAL pinned)
            set(${out} "${name}: ${dir}/${path} is at ${sub_head}, not the pinned ${pinned}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out} "" PARENT_SCOPE)
endfunction()

# Fetch <url> at <commit> into <deps>/<name> unless it is already there. Gradle configures the
# ABIs in parallel, so a file lock serializes the fetch. core.longpaths: HarfBuzz's test data has
# paths longer than the Windows default limit.
function(nk_fetch_pinned name url commit submodules out_dir)
    set(dir "${NK_ANDROID_DEPS_DIR}/${name}")
    if(NOT NK_ANDROID_DEPS_FETCH)
        nk_pinned_problem("${name}" "${dir}" "${commit}" "${submodules}" problem)
        if(problem)
            message(FATAL_ERROR "${problem}. NK_ANDROID_DEPS_FETCH is OFF (-Pnk.depsFetch=false), so "
                "nothing is fetched: put the pinned source there (docs/ANDROID_DEVELOPMENT.md, "
                "\"Dependency sources\")")
        endif()
        message(STATUS "Using the declared ${name} ${commit} in ${dir}")
        set(${out_dir} "${dir}" PARENT_SCOPE)
        return()
    endif()
    file(MAKE_DIRECTORY "${NK_ANDROID_DEPS_DIR}")
    file(LOCK "${NK_ANDROID_DEPS_DIR}/${name}.lock" GUARD FUNCTION TIMEOUT 3600)
    set(stamp "${NK_ANDROID_DEPS_DIR}/${name}.ok")
    set(head "")
    set(done "")
    if(EXISTS "${stamp}" AND EXISTS "${dir}/.git")
        file(READ "${stamp}" done)
        string(STRIP "${done}" done)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse HEAD
            OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    endif()
    if(NOT done STREQUAL commit OR NOT head STREQUAL commit)
        message(STATUS "Fetching ${name} ${commit} into ${dir}")
        file(REMOVE "${stamp}")
        file(REMOVE_RECURSE "${dir}")
        set(git "${GIT_EXECUTABLE}" -c core.longpaths=true -c advice.detachedHead=false)
        foreach(step
                "init;-q;${dir}"
                "-C;${dir};remote;add;origin;${url}"
                "-C;${dir};fetch;-q;--depth;1;origin;${commit}"
                "-C;${dir};checkout;-q;--detach;FETCH_HEAD")
            execute_process(COMMAND ${git} ${step} RESULT_VARIABLE rc)
            if(NOT rc EQUAL 0)
                message(FATAL_ERROR "Fetching ${name} failed at: git ${step}")
            endif()
        endforeach()
        if(submodules)
            execute_process(COMMAND ${git} -C "${dir}" submodule update -q --init --depth 1
                RESULT_VARIABLE rc)
            if(NOT rc EQUAL 0)
                message(FATAL_ERROR "Fetching ${name} submodules failed")
            endif()
        endif()
        nk_pinned_problem("${name}" "${dir}" "${commit}" "${submodules}" problem)
        if(problem)
            message(FATAL_ERROR "Fetched ${problem}")
        endif()
        file(WRITE "${stamp}" "${commit}\n")
    endif()
    set(${out_dir} "${dir}" PARENT_SCOPE)
endfunction()

nk_fetch_pinned(SDL "${NK_SDL3_URL}" "${NK_SDL3_COMMIT}" "" NK_SDL3_DIR)
nk_fetch_pinned(SDL_ttf "${NK_SDL3_TTF_URL}" "${NK_SDL3_TTF_COMMIT}" "${NK_SDL3_TTF_SUBMODULES}" NK_SDL3_TTF_DIR)
