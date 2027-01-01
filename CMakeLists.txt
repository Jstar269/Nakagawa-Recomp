# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

cmake_minimum_required(VERSION 3.20)
project(nakagawa_recomp LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
    add_compile_options(/W4 /WX)
else()
    add_compile_options(-Wall -Wextra -Werror)
endif()

if(APPLE)
    # Files define _POSIX_C_SOURCE / _XOPEN_SOURCE for Linux; on macOS those macros
    # hide BSD/Darwin declarations (flock, O_NOFOLLOW, st_mtimespec, MAP_ANONYMOUS,
    # pthread_get_stackaddr_np, etc.) unless _DARWIN_C_SOURCE is also defined.
    add_compile_definitions(_DARWIN_C_SOURCE)
endif()

# Application identity (#3395; docs/FORKING.md, "Give your build its own name"), as in the
# Makefile: APP_NAME (the display name) and APP_ID (the application ID, such as Example.Port)
# rename the build, so it installs and runs beside a Nakagawa Recomp install. With neither set
# nothing here runs or adds a definition. tools/build_profile.py validates the two and derives
# every definition; the defaults are the block in src/core/nk_platform.h.
set(APP_NAME "" CACHE STRING "A renamed build's display name; empty for Nakagawa Recomp. Set APP_ID too.")
set(APP_ID "" CACHE STRING
    "A renamed build's application ID, such as Example.Port; empty for Nakagawa Recomp. Set APP_NAME too.")
set(NK_APP_IDENTITY_ENV "")
if(NOT "${APP_NAME}${APP_ID}" STREQUAL "")
    if("${APP_NAME}${APP_ID}" MATCHES "[^A-Za-z0-9 ._+-]")
        message(FATAL_ERROR "APP_IDENTITY_INVALID_CHARACTER: APP_NAME may hold ASCII letters, digits, "
            "single spaces and . _ + - only, and APP_ID letters, digits and dots: "
            "APP_NAME='${APP_NAME}' APP_ID='${APP_ID}'")
    endif()
    if(ANDROID)
        message(FATAL_ERROR "APP_IDENTITY_UNSUPPORTED_TARGET: an Android build takes its identity from "
            "the Gradle project (applicationId), which APP_NAME and APP_ID do not change")
    endif()
    find_package(Python3 COMPONENTS Interpreter)
    if(NOT Python3_FOUND)
        message(FATAL_ERROR "APP_IDENTITY_UNRESOLVED: tools/build_profile.py checks APP_NAME and APP_ID, "
            "and no Python 3 interpreter was found; a renamed build is never built with Nakagawa "
            "Recomp's identity instead")
    endif()
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/build_profile.py"
                app-identity --format cmake --name "${APP_NAME}" --id "${APP_ID}"
        OUTPUT_VARIABLE NK_APP_IDENTITY_DEFINITIONS
        ERROR_VARIABLE NK_APP_IDENTITY_ERROR
        RESULT_VARIABLE NK_APP_IDENTITY_RESULT
        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE
    )
    if(NOT NK_APP_IDENTITY_RESULT EQUAL 0)
        message(FATAL_ERROR "${NK_APP_IDENTITY_ERROR}")
    endif()
    # Empty when the two are the upstream's own values: that is the default build.
    if(NOT "${NK_APP_IDENTITY_DEFINITIONS}" STREQUAL "")
        add_compile_definitions(${NK_APP_IDENTITY_DEFINITIONS})
        # What the Python tools a build step runs read the same two values from.
        set(NK_APP_IDENTITY_ENV "${CMAKE_COMMAND}" -E env "NK_APP_NAME=${APP_NAME}" "NK_APP_ID=${APP_ID}")
    endif()
endif()

# -----------------------------------------------------------------------------
# Core Recompilation & Platform Library
# -----------------------------------------------------------------------------
set(CORE_SOURCES
    src/core/nk_shared_helpers.c
    src/core/nk_font.c
    src/core/nk_pgf_host.c
    src/rt/pgf_public.c
    src/rt/texrepl.c
    src/rt/texrepl_dds.c
    src/core/nk_iso.c
    src/core/nk_library.c
    src/core/nk_launch.c
    src/core/nk_title_manifest.c
    src/core/nk_xb.c
    src/core/nk_input_profile.c
    src/core/nk_json.c
    src/core/nk_cheats.c
    src/core/nk_psp_crypto.c
    src/core/nk_psp_keystore.c
    src/core/nk_psp_builtin_keys.c
    src/core/nk_psp_aes.c
    src/core/nk_psp_sha1.c
    src/core/nk_psp_ec.c
    src/core/nk_psp_kirk.c
    src/core/nk_psp_prx.c
    src/core/nk_psp_kle.c
    src/core/nk_psp_inflate.c
    src/core/nk_psp_container.c
    src/core/nk_psp_amctrl.c
    src/core/nk_psp_lzrc.c
    src/core/nk_psp_npumdimg.c
    src/core/nk_psp_psar_fonts.c
    src/core/nk_pbp_homebrew.c
    src/core/nk_disc_expand.c
    src/core/nk_disc_verify.c
    src/core/nk_zip.c
    src/core/nk_steam_shortcuts.c
    src/core/nk_data_migrate.c
    src/core/nk_adhoc_relay.c
    src/core/nk_memstick_layout.c
    src/core/generated/nk_title_catalog.c
)

if(WIN32)
    list(APPEND CORE_SOURCES src/core/nk_platform_win32.c)
else()
    list(APPEND CORE_SOURCES src/core/nk_platform_posix.c)
endif()

add_library(nakagawa_core STATIC ${CORE_SOURCES})
if(WIN32)
    target_link_libraries(nakagawa_core PUBLIC shell32 ole32 uuid advapi32)
elseif(ANDROID)
    # The Android section of nk_platform_posix.c sends standard output and errors to the
    # system log (__android_log_write), so everything linking the core needs liblog.
    target_link_libraries(nakagawa_core PUBLIC log)
endif()

target_include_directories(nakagawa_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/src/rt
)

# CMake has no private PGF/PGD/ISO/audio backend to select, so this library is always the
# public-safe build. It selects the public PGF reader (src/rt/pgf_public.c), and the Makefile's
# PUBLIC_SAFE=1 branch defines SR_PUBLIC_SAFE for every object. PUBLIC carries the same define to
# the player and to the tests that link this library. tools/test_public_ci_wiring.py checks that
# both build files agree.
target_compile_definitions(nakagawa_core PUBLIC SR_PUBLIC_SAFE)

# Adding a compressed disc image or a PSN package reads every byte of it for its SHA-256
# (nk_disc_file_identity in nk_disc_expand.c), so this one unit builds at -O2 whatever the build
# type, as the Makefile's PLAYER_DISC_EXPAND_OPT does; tools/test_build_system_parity.py checks
# that both say the same level. MSVC keeps its configuration's flags (its /O2 cannot join the
# Debug configuration's /RTC1).
if(NOT MSVC)
    set_source_files_properties(src/core/nk_disc_expand.c PROPERTIES COMPILE_OPTIONS -O2)
endif()

# -----------------------------------------------------------------------------
# libchdr (third_party/libchdr, BSD-3-Clause; see its PROVENANCE.md)
# -----------------------------------------------------------------------------
# Reads CHD disc images for the import step (src/core/nk_disc_chd.c), built with
# upstream's default configuration (bundled miniz, single-file zstd decompressor
# and LZMA SDK decoder, no assembly). Linked into the player and the disc
# expansion test only; the runtime never links it. Upstream code is compiled
# without the project's warning flags.
set(LIBCHDR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libchdr)
add_library(nk_libchdr STATIC
    ${LIBCHDR_DIR}/src/libchdr_bitstream.c
    ${LIBCHDR_DIR}/src/libchdr_cdrom.c
    ${LIBCHDR_DIR}/src/libchdr_chd.c
    ${LIBCHDR_DIR}/src/libchdr_codec_avhuff.c
    ${LIBCHDR_DIR}/src/libchdr_codec_cdfl.c
    ${LIBCHDR_DIR}/src/libchdr_codec_cdlz.c
    ${LIBCHDR_DIR}/src/libchdr_codec_cdzl.c
    ${LIBCHDR_DIR}/src/libchdr_codec_cdzs.c
    ${LIBCHDR_DIR}/src/libchdr_codec_flac.c
    ${LIBCHDR_DIR}/src/libchdr_codec_huff.c
    ${LIBCHDR_DIR}/src/libchdr_codec_lzma.c
    ${LIBCHDR_DIR}/src/libchdr_codec_zlib.c
    ${LIBCHDR_DIR}/src/libchdr_codec_zstd.c
    ${LIBCHDR_DIR}/src/libchdr_flac.c
    ${LIBCHDR_DIR}/src/libchdr_huffman.c
    ${LIBCHDR_DIR}/deps/lzma-26.02/src/LzmaDec.c
    ${LIBCHDR_DIR}/deps/miniz-3.1.2/miniz.c
    ${LIBCHDR_DIR}/deps/zstd-1.5.7/zstddeclib.c
)
target_include_directories(nk_libchdr
    PUBLIC ${LIBCHDR_DIR}/include
    PRIVATE ${LIBCHDR_DIR}/deps/lzma-26.02/include ${LIBCHDR_DIR}/deps/miniz-3.1.2
            ${LIBCHDR_DIR}/deps/zstd-1.5.7)
target_compile_definitions(nk_libchdr PRIVATE
    MINIZ_NO_ARCHIVE_APIS MINIZ_NO_DEFLATE_APIS MINIZ_NO_STDIO MINIZ_NO_TIME)
if(MSVC)
    target_compile_options(nk_libchdr PRIVATE /W0)
else()
    target_compile_options(nk_libchdr PRIVATE -w)
endif()

# -----------------------------------------------------------------------------
# Native Core Test Harness
# -----------------------------------------------------------------------------
enable_testing()
# Several native CTests write relative scratch files under build/. Keep that
# directory in the CMake binary tree for out-of-source builds.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/build")
# NK_TEST_BUILD_ROOT is that scratch directory as the test binaries see it (their
# SR_SELFTEST_BUILD_ROOT): the binary tree's build/, or its device copy below.
set(NK_TEST_BUILD_ROOT "${CMAKE_CURRENT_BINARY_DIR}/build")

# Native tests on an Android device (#360, docs/ANDROID_DEVELOPMENT.md#native-tests-on-a-device).
# With the NDK toolchain and NK_ANDROID_TEST_DIR set to a folder under /data/local/tmp, CTest runs
# every test executable on the device through tools/android_test_runner.py (CMake's cross-compiling
# emulator hook), after one setup test copies the tracked source tree there. The results are the
# device's own exit statuses.
set(NK_ANDROID_TEST_DIR "" CACHE STRING
    "Android only: run CTest on the adb device in this folder under /data/local/tmp")
if(NK_ANDROID_TEST_DIR)
    if(NOT ANDROID)
        message(FATAL_ERROR "NK_ANDROID_TEST_DIR needs the Android NDK toolchain "
            "(CMAKE_TOOLCHAIN_FILE=<ndk>/build/cmake/android.toolchain.cmake)")
    endif()
    if(NOT NK_ANDROID_TEST_DIR MATCHES "^/data/local/tmp/[^/]")
        message(FATAL_ERROR "NK_ANDROID_TEST_DIR must be a folder under /data/local/tmp, "
            "the adb shell user's scratch area: ${NK_ANDROID_TEST_DIR}")
    endif()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(NK_TEST_BUILD_ROOT "${NK_ANDROID_TEST_DIR}/work/build")
    set(CMAKE_CROSSCOMPILING_EMULATOR "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/android_test_runner.py" run
        --device-dir "${NK_ANDROID_TEST_DIR}"
        --source-root "${CMAKE_CURRENT_SOURCE_DIR}"
        --binary-root "${CMAKE_CURRENT_BINARY_DIR}" --)
    add_test(NAME android_device_sync
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/android_test_runner.py"
            sync --device-dir "${NK_ANDROID_TEST_DIR}" --source-root "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(android_device_sync PROPERTIES FIXTURES_SETUP nk_android_device)
endif()

add_executable(test_core_catalog
    tests/native/test_core_catalog.c
    tests/native/native_test_isolation.c
)
target_link_libraries(test_core_catalog PRIVATE nakagawa_core)
add_test(NAME core_catalog_test COMMAND test_core_catalog)

add_executable(test_shared_helpers
    src/core/nk_shared_helpers.c
    tests/native/test_shared_helpers.c
)
target_include_directories(test_shared_helpers PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)
target_compile_definitions(test_shared_helpers PRIVATE
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
if(ANDROID)
    # There the helpers read a picked disc through the platform file (nk_android_disc_stat).
    target_link_libraries(test_shared_helpers PRIVATE nakagawa_core)
endif()
# Its bounded-reader out-of-memory case wraps malloc: see test_disc_expand's block below.
add_test(NAME shared_helpers_test COMMAND test_shared_helpers)

add_executable(test_parsers_hostile
    tests/native/test_parsers_hostile.c
    tests/native/native_test_isolation.c
)
target_link_libraries(test_parsers_hostile PRIVATE nakagawa_core)
add_test(NAME parsers_hostile_test COMMAND test_parsers_hostile)

add_executable(test_manifest_parser tests/native/test_manifest_parser.c)
target_link_libraries(test_manifest_parser PRIVATE nakagawa_core)
add_test(NAME manifest_parser_test COMMAND test_manifest_parser --check)

add_executable(test_launch_resolution
    tests/native/test_launch_resolution.c
    tests/native/native_test_isolation.c
)
target_link_libraries(test_launch_resolution PRIVATE nakagawa_core)
# The stop seam (nk_platform.h: a child the host does not end) is in the platform file, so this
# test builds its own copy of that file with it, as the Makefile's native-core-tests does; the
# static nakagawa_core's seam-free copy is then never pulled in.
target_compile_definitions(test_launch_resolution PRIVATE NK_PLATFORM_STOP_TEST_SEAM)
if(WIN32)
    target_sources(test_launch_resolution PRIVATE src/core/nk_platform_win32.c)
else()
    target_sources(test_launch_resolution PRIVATE src/core/nk_platform_posix.c)
endif()
add_test(NAME launch_resolution_test COMMAND test_launch_resolution)
# On Android the two subtests that spawn the runtime need the app's TitleActivity; the test
# runs the rest and exits 77.
set_tests_properties(launch_resolution_test PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_pgf_public
    tests/native/test_pgf_public.c
    src/rt/pgf_public.c
)
target_include_directories(test_pgf_public PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/rt
)
# This target compiles src/rt/pgf_public.c itself instead of linking nakagawa_core, so it
# carries the public-safe define directly, and the range-step counter one of its cells reads.
target_compile_definitions(test_pgf_public PRIVATE SR_PUBLIC_SAFE PGF_COUNT_RANGE_STEPS)
add_test(NAME pgf_public_test COMMAND test_pgf_public)

add_executable(test_disc_expand
    tests/native/test_disc_expand.c
    tests/native/native_test_isolation.c
    src/core/nk_disc_chd.c
)
target_link_libraries(test_disc_expand PRIVATE nakagawa_core nk_libchdr)
if(NOT WIN32 AND NOT ANDROID)
    find_package(Threads REQUIRED)
    target_link_libraries(test_disc_expand PRIVATE Threads::Threads)
endif()
# The failing-allocator case wraps malloc; MSVC's and Apple's linkers have no --wrap, so
# there the test prints a SKIP for that case and runs the rest. test_shared_helpers' bounded-reader
# out-of-memory case (defined above) wraps malloc the same way, under the same guard.
if(NOT MSVC AND NOT APPLE)
    target_compile_definitions(test_disc_expand PRIVATE NK_TEST_WRAP_MALLOC)
    target_link_options(test_disc_expand PRIVATE "-Wl,--wrap=malloc")
    # A failed import deletes its lock file before it lets the lock go: the release is wrapped
    # to look at the file at that moment.
    target_compile_definitions(test_disc_expand PRIVATE NK_TEST_WRAP_LOCK_RELEASE)
    target_link_options(test_disc_expand PRIVATE "-Wl,--wrap=nk_platform_file_lock_release")
    # An import whose flush to the disk fails: the two flushes are wrapped to fail one of them.
    target_compile_definitions(test_disc_expand PRIVATE NK_TEST_WRAP_SYNC)
    target_link_options(test_disc_expand PRIVATE
        "-Wl,--wrap=nk_platform_sync_file" "-Wl,--wrap=nk_platform_sync_dir")
    target_compile_definitions(test_shared_helpers PRIVATE NK_TEST_WRAP_MALLOC)
    target_link_options(test_shared_helpers PRIVATE "-Wl,--wrap=malloc")
endif()
add_test(NAME disc_expand_test COMMAND test_disc_expand)
# A host that cannot make a folder link runs every other check and exits 77.
set_tests_properties(disc_expand_test PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_disc_verify
    tests/native/test_disc_verify.c
    tests/native/native_test_isolation.c
)
target_link_libraries(test_disc_verify PRIVATE nakagawa_core)
add_test(NAME disc_verify_test COMMAND test_disc_verify)
# The test locates the Redump list from the checkout or the installed source folder.
set_tests_properties(disc_verify_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(test_nk_zip
    tests/native/test_nk_zip.c
    tests/native/native_test_isolation.c
    # Its own copy, with the seam that counts the folder listings: the static nakagawa_core's
    # seam-free one is then never pulled in.
    src/core/nk_zip.c
)
target_compile_definitions(test_nk_zip PRIVATE NK_SAVES_TEST_SEAMS)
target_link_libraries(test_nk_zip PRIVATE nakagawa_core)
# The nested-header case counts reads by wrapping fread; MSVC's and Apple's linkers have no
# --wrap, so there the test prints a SKIP for that count and runs the rest.
if(NOT MSVC AND NOT APPLE)
    target_compile_definitions(test_nk_zip PRIVATE NK_TEST_WRAP_FREAD)
    target_link_options(test_nk_zip PRIVATE "-Wl,--wrap=fread")
    if(ANDROID)
        target_link_options(test_nk_zip PRIVATE "-Wl,--wrap=__fread_chk")
    endif()
endif()
add_test(NAME nk_zip_test COMMAND test_nk_zip)

add_executable(test_steam_shortcuts
    tests/native/test_steam_shortcuts.c
    tests/native/native_test_isolation.c
)
target_link_libraries(test_steam_shortcuts PRIVATE nakagawa_core)
add_test(NAME steam_shortcuts_test COMMAND test_steam_shortcuts)

add_executable(test_xb_parser
    tests/native/test_xb_parser.c
    tests/native/native_test_isolation.c
    src/player/setup_staging.c
    src/rt/archive_vfs.c
)
target_include_directories(test_xb_parser PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
    ${CMAKE_CURRENT_SOURCE_DIR}/src/rt
)
target_link_libraries(test_xb_parser PRIVATE nakagawa_core)
add_test(NAME xb_parser_test COMMAND test_xb_parser)

# player_state.c is deliberately free of SDL, so the library-state regression
# links here without pulling the player application into the test build.
add_executable(test_player_state
    tests/native/test_player_state.c
    tests/native/native_test_isolation.c
    src/player/player_state.c
    src/player/cheat_db.c
    src/player/discord_presence.c
    src/player/cover_art.c
    src/player/input_settings.c
    src/player/iso_reader.c
    src/player/player_collection.c
    src/player/package_builder.c
    src/player/setup_staging.c
    src/core/nk_adhoc_lan_host.c
    # The white-box seams (subtest 19b, the member-path and whole-backup tests, the platform
    # that cannot hand the stick lock to the title, a set-aside stopped part way, the font
    # manifest failure) are compiled into this test's own copies of the five core files that
    # hold them, as the Makefile's PLAYER_STATE_TEST_BIN_CMD does. Their symbols resolve here
    # first, so the static nakagawa_core never contributes its seam-free copies of these five
    # objects. The platform file is added the same way below.
    src/core/nk_title_manifest.c
    src/core/nk_zip.c
    src/core/nk_launch.c
    src/core/nk_memstick_layout.c
    src/core/nk_font.c
)
target_include_directories(test_player_state PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
# The seams, for the test and the core files above, and scratch paths built on
# SR_SELFTEST_BUILD_ROOT in the binary tree, like the other tests'.
target_compile_definitions(test_player_state PRIVATE
    NK_TITLE_MANIFEST_TEST_SEAMS
    NK_SAVES_TEST_SEAMS
    NK_PLAYER_STATE_TEST_SEAMS
    PYTHON_VERSION_PROBE_TIMEOUT_MS=120000
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
target_link_libraries(test_player_state PRIVATE nakagawa_core)
if(WIN32)
    target_link_libraries(test_player_state PRIVATE winhttp bcrypt ws2_32)
else()
    # package_builder.c looks for the system's libcurl at run time (dlopen).
    target_link_libraries(test_player_state PRIVATE ${CMAKE_DL_LIBS})
endif()
# The placeholder-program spawn guard (#4854) is a seam in the platform file, so this test
# builds its own copy of that file too, as PLAYER_STATE_TEST_BIN_CMD does with
# $(PLAYER_PLAT_SOURCES); the static nakagawa_core's seam-free copy is then never pulled in.
if(WIN32)
    target_sources(test_player_state PRIVATE src/core/nk_platform_win32.c)
else()
    target_sources(test_player_state PRIVATE src/core/nk_platform_posix.c)
endif()
add_test(NAME player_state_test COMMAND test_player_state)
if(ANDROID)
    # The cases that need a desktop's processes are compiled out there; their helpers stay unused.
    target_compile_options(test_player_state PRIVATE -Wno-unused-function)
    target_compile_options(test_launch_resolution PRIVATE -Wno-unused-function)
endif()
# The sample player state uses a source-relative fixture path, so this CTest
# must run from the source tree just like the Makefile test target.
# Scratch files go to the binary tree, so an out-of-source build is
# self-sufficient and never needs <source>/build to exist.
set_tests_properties(player_state_test PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    ENVIRONMENT "NK_TEST_SCRATCH_DIR=${CMAKE_CURRENT_BINARY_DIR}/build")
# Exit 77 is a skip, never a pass: on Android the package rebuild steps need a libnk_python.so in
# the app's native library folder, which the test folder does not have (#360), and on any host a
# case it cannot run there (a junction, a git that does not answer) is named by a NOT_RUN line.
# The test runs everything else and exits 77.
set_tests_properties(player_state_test PROPERTIES SKIP_RETURN_CODE 77)

# The console nickname rule (src/core/nk_nickname.h) is header-only; its test needs no library.
add_executable(test_nk_nickname tests/native/test_nk_nickname.c)
target_include_directories(test_nk_nickname PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)
add_test(NAME nk_nickname_test COMMAND test_nk_nickname)

# Cheat files (src/core/nk_cheats.h, #2639): the reader, the checks and the applier.
add_executable(test_nk_cheats tests/native/test_nk_cheats.c)
target_link_libraries(test_nk_cheats PRIVATE nakagawa_core)
# The file reader's test (nk_cheats_load_file) needs the scratch directory, as the Makefile gives it.
target_compile_definitions(test_nk_cheats PRIVATE
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
add_test(NAME nk_cheats_test COMMAND test_nk_cheats)

# The nk_ui core and its C3a reserved stubs stay SDL and Vulkan free. Keep this
# explicit source inventory in sync with mk/nk_ui.mk.
set(NK_UI_CORE_SOURCES
    src/ui/nk_ui.c
    src/ui/nk_ui_clay.c
    src/ui/nk_ui_theme.c
    src/ui/nk_ui_draw.c
    src/ui/nk_ui_text.c
    src/ui/nk_ui_widgets.c
    src/ui/nk_ui_waves.c
    src/ui/nk_ui_dump.c
    src/ui/nk_ui_focus.c
    src/ui/nk_ui_input.c
    src/ui/nk_ui_prompts.c
    src/ui/nk_ui_image.c
    src/ui/nk_ui_assets.c
)
set(NK_UI_EDGE_SOURCES
    src/ui/nk_ui_sdl_input.c
    src/ui/nk_ui_ttf.c
)
set(NK_UI_BACKEND_SOURCES
    src/ui/backend/nk_ui_sdlr.c
    src/ui/backend/nk_ui_vk.c
)
set(NK_UI_RESERVED_STUB_SOURCES ${NK_UI_EDGE_SOURCES} ${NK_UI_BACKEND_SOURCES})
# The screens that came out of the old scr_title.c: the title page, the one-card flow pages,
# About, the setup wizard, the game-found card, Settings, Controls and the developer log, with
# the frame and form code they share (scr_flow.c, scr_form.c), and the on-screen keyboard
# the nickname editor uses (ui_keyboard.c); the hidden moment, Love All and the launcher
# themes (launcher_secret.c, scr_love_all.c, love_all_credits.c, launcher_themes.c).
set(NK_UI_PLAYER_TITLE_SOURCES
    src/player/ui/scr_title.c
    src/player/ui/scr_flow.c
    src/player/ui/scr_form.c
    src/player/ui/scr_build.c
    src/player/ui/scr_remove.c
    src/player/ui/scr_stop.c
    src/player/ui/scr_rebuild.c
    src/player/ui/scr_prereq.c
    src/player/ui/scr_error.c
    src/player/ui/scr_about.c
    src/player/ui/scr_news.c
    src/player/ui/scr_welcome.c
    src/player/ui/scr_wizard.c
    src/player/ui/scr_disc.c
    src/player/ui/scr_settings.c
    src/player/ui/scr_controller.c
    src/player/ui/scr_devlog.c
    src/player/ui/ui_keyboard.c
    src/player/ui/launcher_secret.c
    src/player/ui/launcher_themes.c
    src/player/ui/scr_love_all.c
    src/player/ui/love_all_credits.c
)
set(NK_UI_PLAYER_C5_SOURCES
    src/player/ui/player_ui_nk.c
    src/player/ui/player_ui_access.c
    src/player/ui/ui_router.c
    src/player/ui/scr_library.c
    ${NK_UI_PLAYER_TITLE_SOURCES}
)
# The next UI's SDL host pieces: disc art on a worker thread, launcher sounds, the
# optional launcher music with its Ogg Vorbis decoder (#2207), and a highlighted game's
# SND0.AT3 clip, whose ATRAC decoder is the nakagawa_player_atrac object library.
set(NK_UI_PLAYER_HOST_SOURCES
    src/rt/psmf_producer.c
    src/player/ui/player_ui_icon.c
    src/player/ui/player_ui_art.c
    src/player/ui/player_ui_sound.c
    src/player/ui/player_ui_music.c
    src/player/ui/player_ui_snd0.c
    src/player/ui/player_ui_vorbis.c
)
# The runtime's ATRAC import (FFmpeg n4.4, src/rt/atrac3p/). The runtime builds it, and the
# player builds it again on its own for a highlighted game's SND0.AT3 clip.
set(NK_RUNTIME_ATRAC3P_SOURCES
    src/rt/atrac3p/atrac3p_api.c
    src/rt/atrac3p/libavcodec/atrac.c
    src/rt/atrac3p/libavcodec/atrac3.c
    src/rt/atrac3p/libavcodec/atrac3plus.c
    src/rt/atrac3p/libavcodec/atrac3plusdec.c
    src/rt/atrac3p/libavcodec/atrac3plusdsp.c
    src/rt/atrac3p/libavcodec/bitstream.c
    src/rt/atrac3p/libavcodec/fft_float.c
    src/rt/atrac3p/libavcodec/fft_init_table.c
    src/rt/atrac3p/libavcodec/mdct_float.c
    src/rt/atrac3p/libavcodec/sinewin.c
    src/rt/atrac3p/libavutil/float_dsp.c
    src/rt/atrac3p/libavutil/intmath.c
    src/rt/atrac3p/libavutil/log2_tab.c
    src/rt/atrac3p/libavutil/mem.c
    src/rt/atrac3p/libavutil/reverse.c
)
# The overlay pages built so far (C9c, and the developer pages of #314), SDL-free; overlay_host.c builds only into the runtime.
set(NK_UI_OVERLAY_C9C_SOURCES
    src/rt/overlay/nk_overlay.c
    src/rt/overlay/overlay_pause.c
    src/rt/overlay/overlay_quick.c
    src/rt/overlay/overlay_dialogs.c
    src/rt/overlay/overlay_controls.c
    src/rt/overlay/overlay_dev.c
)
# The UI units build at these options whatever the build type, in the player and in the UI
# tests that compare the committed draw-list goldens (#4027): layout, text measuring, the draw
# list and the background waves run on every launcher frame. -ffp-contract=off keeps the
# level from changing a result where the compiler could fuse a multiply and an add into one
# rounding (arm64, so the Android build). The Makefile's NK_UI_OPT (mk/nk_ui.mk) says the same;
# tools/test_build_system_parity.py checks that both agree. MSVC keeps its configuration's
# flags, as for nk_disc_expand.c above.
set(NK_UI_COMPILE_OPTIONS -O2 -ffp-contract=off)
if(NOT MSVC)
    set_source_files_properties(
        ${NK_UI_CORE_SOURCES} ${NK_UI_EDGE_SOURCES} ${NK_UI_BACKEND_SOURCES}
        ${NK_UI_PLAYER_C5_SOURCES} ${NK_UI_PLAYER_HOST_SOURCES} ${NK_UI_OVERLAY_C9C_SOURCES}
        PROPERTIES COMPILE_OPTIONS "${NK_UI_COMPILE_OPTIONS}")
endif()
add_executable(test_nk_ui_core
    tests/native/test_nk_ui_core.c
    ${NK_UI_CORE_SOURCES}
    ${NK_UI_RESERVED_STUB_SOURCES}
)
target_include_directories(test_nk_ui_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
if(NOT WIN32)
    target_link_libraries(test_nk_ui_core PRIVATE m)
endif()
add_test(NAME nk_ui_core_test COMMAND test_nk_ui_core)
set_tests_properties(nk_ui_core_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# C5 Library, Title detail and router snapshots use only the SDL-free nk_ui
# core. Hosted Linux can run them without SDL3 headers or a graphics driver.
add_executable(test_player_screens
    tests/native/test_player_screens.c
    ${NK_UI_CORE_SOURCES}
    src/player/ui/player_ui_access.c
    src/player/ui/ui_router.c
    src/player/ui/scr_library.c
    ${NK_UI_PLAYER_TITLE_SOURCES}
)
target_include_directories(test_player_screens PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
target_compile_definitions(test_player_screens PRIVATE
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
if(NOT WIN32)
    target_link_libraries(test_player_screens PRIVATE m)
endif()
add_test(NAME player_screens_test COMMAND test_player_screens)
set_tests_properties(player_screens_test PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# The launcher's hidden moment and themes (launcher-secret-selftest), on the SDL-free core.
add_executable(test_launcher_secret
    tests/native/test_launcher_secret.c
    ${NK_UI_CORE_SOURCES}
    src/player/ui/launcher_secret.c
    src/player/ui/launcher_themes.c
    src/player/ui/love_all_credits.c
)
target_include_directories(test_launcher_secret PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
target_compile_definitions(test_launcher_secret PRIVATE
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
if(NOT WIN32)
    target_link_libraries(test_launcher_secret PRIVATE m)
endif()
add_test(NAME launcher_secret_test COMMAND test_launcher_secret)
set_tests_properties(launcher_secret_test PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# The in-game overlay's pages (#1159, C9c): flow, focus, fit and tests/fixtures/nk_ui/overlay.golden.
add_executable(test_overlay_screens
    tests/native/test_overlay_screens.c
    ${NK_UI_CORE_SOURCES}
    ${NK_UI_OVERLAY_C9C_SOURCES}
)
target_include_directories(test_overlay_screens PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/src/rt/overlay
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
# The controls page reads the input profile's keys and their names.
target_link_libraries(test_overlay_screens PRIVATE nakagawa_core)
if(NOT WIN32)
    target_link_libraries(test_overlay_screens PRIVATE m)
endif()
add_test(NAME overlay_screens_test COMMAND test_overlay_screens)
set_tests_properties(overlay_screens_test PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# The SDL_Renderer backend and SDL3_ttf text engine (lane C3b). With SDL3 and
# SDL3_ttf headers found the test is built for real; without them it is the SKIP
# variant, and ctest reports exit 77 as skipped. SDL3_ttf itself is loaded at run
# time, so only its headers matter to the build.
find_package(SDL3 CONFIG QUIET)
find_package(SDL3_ttf CONFIG QUIET)
add_executable(test_nk_ui_sdlr
    tests/native/test_nk_ui_sdlr.c
    ${NK_UI_CORE_SOURCES}
    src/ui/nk_ui_ttf.c
    src/ui/backend/nk_ui_sdlr.c
)
target_include_directories(test_nk_ui_sdlr PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
target_compile_definitions(test_nk_ui_sdlr PRIVATE
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
if(TARGET SDL3::SDL3 AND TARGET SDL3_ttf::SDL3_ttf)
    # As in mk/native_ui_tests.mk: the test hands nk_ui_ttf.c SDL3_ttf calls that it can make fail.
    target_compile_definitions(test_nk_ui_sdlr PRIVATE NK_UI_WITH_SDL NK_UI_WITH_SDL_TTF
        SDL_LoadFunction=nk_test_load_function)
    target_link_libraries(test_nk_ui_sdlr PRIVATE SDL3::SDL3 SDL3_ttf::SDL3_ttf)
endif()
if(NOT WIN32)
    target_link_libraries(test_nk_ui_sdlr PRIVATE m)
endif()
add_test(NAME nk_ui_sdlr_test COMMAND test_nk_ui_sdlr)
set_tests_properties(nk_ui_sdlr_test PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    SKIP_RETURN_CODE 77)

# The Vulkan backend (lane C3c), drawing on a headless device into an offscreen image.
# With the Vulkan headers found the test is built for real; without them it is the SKIP
# variant. The backend and the test open the Vulkan loader at run time, so only the
# headers matter to the build, and a host without a loader or a Vulkan 1.1 device
# reports exit 77, which ctest shows as skipped.
find_package(Vulkan QUIET)
add_executable(test_nk_ui_vk
    tests/native/test_nk_ui_vk.c
    ${NK_UI_CORE_SOURCES}
    src/ui/backend/nk_ui_vk.c
)
target_include_directories(test_nk_ui_vk PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
if(Vulkan_INCLUDE_DIR)
    target_include_directories(test_nk_ui_vk PRIVATE ${Vulkan_INCLUDE_DIR})
    target_compile_definitions(test_nk_ui_vk PRIVATE NK_UI_WITH_VULKAN)
    target_link_libraries(test_nk_ui_vk PRIVATE ${CMAKE_DL_LIBS})
endif()
if(NOT WIN32)
    target_link_libraries(test_nk_ui_vk PRIVATE m)
endif()
add_test(NAME nk_ui_vk_test COMMAND test_nk_ui_vk)
set_tests_properties(nk_ui_vk_test PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    SKIP_RETURN_CODE 77)
# Focus graph, input model and prompt glyphs: SDL-free. The SDL_Event translation leg is
# registered after SDL3 is resolved below, and reports SKIP (exit 77) without it.
add_executable(test_nk_ui_focus
    tests/native/test_nk_ui_focus.c
    ${NK_UI_CORE_SOURCES}
    src/ui/nk_ui_sdl_input.c
)
target_include_directories(test_nk_ui_focus PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
)
if(NOT WIN32)
    target_link_libraries(test_nk_ui_focus PRIVATE m)
endif()
add_test(NAME nk_ui_focus_test COMMAND test_nk_ui_focus)
set_tests_properties(nk_ui_focus_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(test_package_builder
    tests/native/test_package_builder.c
    tests/native/native_test_isolation.c
    src/player/package_builder.c
)
target_include_directories(test_package_builder PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_package_builder PRIVATE nakagawa_core)
# The same definitions as the Makefile's PACKAGE_BUILDER_TEST_BIN_CMD: the regression switch
# keeps find_python_pass off the host's own interpreters (#3924).
target_compile_definitions(test_package_builder PRIVATE
    NK_PLAYER_UI_REGRESSION_TEST
    NK_PLATFORM_STOP_TEST_SEAM
    PYTHON_VERSION_PROBE_TIMEOUT_MS=3000
    SR_SELFTEST_BUILD_ROOT="${NK_TEST_BUILD_ROOT}"
)
# NK_PLATFORM_STOP_TEST_SEAM is the stop seam in the platform file (nk_platform.h: a child the
# host does not end), so this test builds its own copy of that file too, as the Makefile's
# recipe does; the static nakagawa_core's seam-free copy is then never pulled in.
if(WIN32)
    target_sources(test_package_builder PRIVATE src/core/nk_platform_win32.c)
    target_link_libraries(test_package_builder PRIVATE winhttp bcrypt)
else()
    target_sources(test_package_builder PRIVATE src/core/nk_platform_posix.c)
    # package_builder.c looks for the system's libcurl at run time (dlopen).
    target_link_libraries(test_package_builder PRIVATE ${CMAKE_DL_LIBS})
endif()
# The refused-stop case wraps kill (#4613), as the Makefile's PACKAGE_BUILDER_WRAP_KILL does;
# MSVC's and Apple's linkers have no --wrap and Android builds no packages here, so there the
# test prints a SKIP for that case.
if(NOT MSVC AND NOT APPLE AND NOT ANDROID)
    target_compile_definitions(test_package_builder PRIVATE NK_TEST_WRAP_KILL)
    target_link_options(test_package_builder PRIVATE "-Wl,--wrap=kill")
endif()
# The test resolves the CLI relative to the working directory, so it must run
# from the repository root (where tools/nk_cli.py lives), not from the build dir.
add_test(NAME package_builder_test COMMAND test_package_builder)
set_tests_properties(package_builder_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} SKIP_RETURN_CODE 77)

# Update signatures: nk_minisign_verify (src/core/nk_sig.c) on the vendored
# Monocypher Ed25519 and BLAKE2b code (third_party/monocypher/, imported unchanged),
# and nk_minisign2_verify, the post-quantum SLH-DSA-SHA2-128s check of minisign 2.
set(NK_UPDATE_SIG_SOURCES
    src/core/nk_sig.c
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
)
add_library(nk_update_sig STATIC ${NK_UPDATE_SIG_SOURCES})
target_include_directories(nk_update_sig PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher
)
# The tests' copy also carries the TEST-ONLY SLH-DSA signer (NK_SIG_TEST_SIGNER) that
# regenerates NIST's vectors and signs their synthetic releases; the player never links it.
add_library(nk_update_sig_test STATIC ${NK_UPDATE_SIG_SOURCES})
target_include_directories(nk_update_sig_test PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher
)
target_compile_definitions(nk_update_sig_test PUBLIC NK_SIG_TEST_SIGNER)

# The update-signing public keys (docs/RELEASE_SIGNING.md), as the Makefile reads them:
# when assets/update_signing_key.pub (Ed25519, "RW...") and
# assets/update_signing_key_pq.pub (minisign 2 SLH-DSA, "U0...") are there, their base64
# lines become NK_UPDATE_SIGNING_KEY and NK_UPDATE_SIGNING_KEY_PQ for the player and the
# update check's test; when neither is, the build carries no key and the player never
# downloads an update. Only one of the two, or a file that is not a minisign public key
# of its kind, stops the configure step.
function(nk_read_update_key file prefix out_var)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${file}")
    file(STRINGS "${file}" key_lines)
    list(FILTER key_lines EXCLUDE REGEX "^[ \t\r]*$")
    list(LENGTH key_lines key_line_count)
    set(key_line "")
    if(key_line_count EQUAL 1 OR key_line_count EQUAL 2)
        list(GET key_lines -1 key_line)
        string(STRIP "${key_line}" key_line)
        if(key_line_count EQUAL 2)
            list(GET key_lines 0 key_comment)
            string(STRIP "${key_comment}" key_comment)
            if(NOT key_comment MATCHES "^untrusted comment: ")
                set(key_line "")
            endif()
        endif()
    endif()
    # Two kind letters, an 8-byte key ID and a 32-byte key: 42 bytes, so 56 base64
    # characters with no padding, all of which decode. The prefix is the first three
    # characters: two fixed by the kind letters, and a class for the third, whose high
    # four bits finish the second letter. So this is the same check as the Makefile's
    # base64 decode and kind compare.
    if(NOT key_line MATCHES "^${prefix}[A-Za-z0-9+/]+$")
        set(key_line "")
    endif()
    string(LENGTH "${key_line}" key_length)
    if(NOT key_length EQUAL 56)
        message(FATAL_ERROR
            "${file} is not a minisign public key of its kind; see docs/RELEASE_SIGNING.md")
    endif()
    set(${out_var} "${key_line}" PARENT_SCOPE)
endfunction()
set(NK_UPDATE_KEY_FILE "${CMAKE_CURRENT_SOURCE_DIR}/assets/update_signing_key.pub")
set(NK_UPDATE_KEY_PQ_FILE "${CMAKE_CURRENT_SOURCE_DIR}/assets/update_signing_key_pq.pub")
set(NK_UPDATE_KEY_DEFINITIONS "")
if(EXISTS "${NK_UPDATE_KEY_FILE}" OR EXISTS "${NK_UPDATE_KEY_PQ_FILE}")
    if(NOT EXISTS "${NK_UPDATE_KEY_FILE}" OR NOT EXISTS "${NK_UPDATE_KEY_PQ_FILE}")
        message(FATAL_ERROR
            "the update-signing keys ${NK_UPDATE_KEY_FILE} and ${NK_UPDATE_KEY_PQ_FILE} are "
            "committed together or not at all; see docs/RELEASE_SIGNING.md")
    endif()
    # "Ed" encodes as "RW" then one of Q-T; "SL" as "U0" then one of w-z.
    nk_read_update_key("${NK_UPDATE_KEY_FILE}" "RW[Q-T]" NK_UPDATE_KEY_LINE)
    nk_read_update_key("${NK_UPDATE_KEY_PQ_FILE}" "U0[w-z]" NK_UPDATE_KEY_PQ_LINE)
    set(NK_UPDATE_KEY_DEFINITIONS
        "NK_UPDATE_SIGNING_KEY=\"${NK_UPDATE_KEY_LINE}\""
        "NK_UPDATE_SIGNING_KEY_PQ=\"${NK_UPDATE_KEY_PQ_LINE}\"")
endif()

add_executable(test_nk_sig tests/native/test_nk_sig.c)
target_link_libraries(test_nk_sig PRIVATE nk_update_sig_test)
add_test(NAME nk_sig_test COMMAND test_nk_sig)

# Check for updates on a fake transport and the recorded Releases API answer; it
# reads its fixture from the repository root and never touches the internet.
add_executable(test_update_check
    tests/native/test_update_check.c
    tests/native/native_test_isolation.c
    src/player/package_builder.c
    src/player/update_check.c
)
target_include_directories(test_update_check PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_update_check PRIVATE nakagawa_core nk_update_sig_test)
if(NK_UPDATE_KEY_DEFINITIONS)
    target_compile_definitions(test_update_check PRIVATE ${NK_UPDATE_KEY_DEFINITIONS})
endif()
if(WIN32)
    target_link_libraries(test_update_check PRIVATE winhttp bcrypt)
else()
    # package_builder.c looks for the system's libcurl at run time (dlopen).
    target_link_libraries(test_update_check PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME update_check_test COMMAND test_update_check)
# Exit 77: every other case passed, but one could not run here: the undeletable download as root on
# Linux, or the link case where Windows makes no junction.
set_tests_properties(update_check_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} SKIP_RETURN_CODE 77)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(test_update_check PRIVATE NK_TEST_CURL_ORIGIN)
    target_link_options(test_update_check PRIVATE
        -Wl,--wrap=nk_platform_real_path -Wl,--wrap=dlopen)
    foreach(origin IN ITEMS outside system)
        add_test(NAME update_check_test_curl_origin_${origin}
            COMMAND test_update_check --curl-origin ${origin})
    endforeach()
    # Match the release player's RUNPATH. A constructor makes any load of the
    # synthetic sidecar fail immediately, before a request can leave the process.
    set_target_properties(test_update_check PROPERTIES BUILD_RPATH "$ORIGIN")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/update_check_curl_sidecar.c" [=[
#include <stdio.h>
#include <stdlib.h>
__attribute__((constructor)) static void unexpected_curl_load(void) {
    fputs("UPDATE_CHECK_TEST: executable-adjacent libcurl was loaded\n", stderr);
    _Exit(86);
}
]=])
    add_library(update_check_curl_sidecar MODULE "${CMAKE_CURRENT_BINARY_DIR}/update_check_curl_sidecar.c")
    add_dependencies(test_update_check update_check_curl_sidecar)
    foreach(curl_name IN ITEMS libcurl.so.4 libcurl-gnutls.so.4)
        set(sidecar_dir "${CMAKE_CURRENT_BINARY_DIR}/update-check-sidecar/${curl_name}")
        add_custom_command(TARGET test_update_check POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "${sidecar_dir}"
            COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:test_update_check>" "${sidecar_dir}/"
            COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:update_check_curl_sidecar>" "${sidecar_dir}/${curl_name}"
            VERBATIM)
        add_test(NAME update_check_test_sidecar_${curl_name}
            COMMAND "${sidecar_dir}/$<TARGET_FILE_NAME:test_update_check>" --refuse-local-curl)
    endforeach()
endif()

# Opt-in cover art (#2632) on a fake transport and synthetic DAT/PNG inputs;
# it never touches the internet. Its route test decodes the installed cover with
# the library page's own PNG decoder (src/ui/nk_ui_image.c).
add_executable(test_cover_art
    tests/native/test_cover_art.c
    tests/native/native_test_isolation.c
    src/player/package_builder.c
    src/player/cover_art.c
    src/player/steam_art.c
    src/ui/nk_ui_image.c
)
target_include_directories(test_cover_art PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
    ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
)
target_link_libraries(test_cover_art PRIVATE nakagawa_core)
if(WIN32)
    target_link_libraries(test_cover_art PRIVATE winhttp bcrypt ws2_32)
else()
    # package_builder.c looks for the system's libcurl at run time (dlopen); nk_ui_image.c needs libm.
    target_link_libraries(test_cover_art PRIVATE ${CMAKE_DL_LIBS} m)
endif()
add_test(NAME cover_art_test COMMAND test_cover_art)
set_tests_properties(cover_art_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Opt-in About news. Its HTTP tests use loopback only.
add_executable(test_news
    tests/native/test_news.c
    tests/native/native_test_isolation.c
    src/player/package_builder.c
    src/player/news.c
)
target_include_directories(test_news PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_news PRIVATE nakagawa_core)
if(WIN32)
    target_link_libraries(test_news PRIVATE winhttp bcrypt ws2_32)
else()
    target_link_libraries(test_news PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME news_test COMMAND test_news)
set_tests_properties(news_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# The Online play server list (#1139) on a fake transport; it never touches the internet.
add_executable(test_adhoc_servers
    tests/native/test_adhoc_servers.c
    tests/native/native_test_isolation.c
    src/player/package_builder.c
    src/player/adhoc_servers.c
)
target_include_directories(test_adhoc_servers PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_adhoc_servers PRIVATE nakagawa_core)
if(WIN32)
    target_link_libraries(test_adhoc_servers PRIVATE winhttp bcrypt ws2_32)
else()
    # package_builder.c looks for the system's libcurl at run time (dlopen).
    target_link_libraries(test_adhoc_servers PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME adhoc_servers_test COMMAND test_adhoc_servers)

# Download and local import use synthetic files and a fake transport; the route test
# (#4757) talks to a server of its own on 127.0.0.1 and never touches the internet.
add_executable(test_cheat_db
    tests/native/test_cheat_db.c
    tests/native/native_test_isolation.c
    src/player/package_builder.c
    src/player/cheat_db.c
)
target_include_directories(test_cheat_db PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_cheat_db PRIVATE nakagawa_core)
if(WIN32)
    target_link_libraries(test_cheat_db PRIVATE winhttp bcrypt ws2_32)
else()
    # package_builder.c looks for the system's libcurl at run time (dlopen).
    target_link_libraries(test_cheat_db PRIVATE ${CMAKE_DL_LIBS})
endif()
add_test(NAME cheat_db_test COMMAND test_cheat_db)
set_tests_properties(cheat_db_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# Discord status (#2259) on a fake transport and, on Windows, a fake pipe server with a
# test-only name; it never opens Discord's own pipes.
add_executable(test_discord_presence
    tests/native/test_discord_presence.c
    tests/native/native_test_isolation.c
    src/player/discord_presence.c
)
target_include_directories(test_discord_presence PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_discord_presence PRIVATE nakagawa_core)
add_test(NAME discord_presence_test COMMAND test_discord_presence)

add_executable(test_input_settings
    tests/native/test_input_settings.c
    tests/native/native_test_isolation.c
    src/player/input_settings.c
)
target_include_directories(test_input_settings PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/player
)
target_link_libraries(test_input_settings PRIVATE nakagawa_core)
add_test(NAME input_settings_test COMMAND test_input_settings)

add_executable(test_portable_mode
    tests/native/test_portable_mode.c
    tests/native/native_test_isolation.c
)
target_include_directories(test_portable_mode PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
target_link_libraries(test_portable_mode PRIVATE nakagawa_core)
add_test(NAME portable_mode_test COMMAND test_portable_mode)
# Exit 77: every other case passed, but Windows could not make the too-long folder.
set_tests_properties(portable_mode_test PROPERTIES SKIP_RETURN_CODE 77)

# Android has one data layout, the app's own folder, so there is nothing to migrate there.
if(ANDROID)
    add_executable(test_data_migrate tests/native/test_data_migrate.c)
else()
    add_executable(test_data_migrate
        tests/native/test_data_migrate.c
        tests/native/native_test_isolation.c
    )
    target_include_directories(test_data_migrate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/core)
    target_link_libraries(test_data_migrate PRIVATE nakagawa_core)
endif()
add_test(NAME data_migrate_test COMMAND test_data_migrate)
set_tests_properties(data_migrate_test PROPERTIES SKIP_RETURN_CODE 77)

if(WIN32)
    add_executable(argv_echo_helper tests/native/argv_echo_helper.c)
    target_link_libraries(argv_echo_helper PRIVATE shell32)

    add_executable(test_win32_process tests/native/test_win32_process.c)
    target_link_libraries(test_win32_process PRIVATE nakagawa_core)
    add_test(NAME win32_process_test COMMAND test_win32_process)
else()
    # The POSIX counterpart to test_win32_process. Registering only the Win32
    # one let a CTest build on Linux or macOS report success without ever
    # exercising the wait-timeout and exit-status behaviour of the backend it
    # actually compiled.
    add_executable(test_posix_process tests/native/test_posix_process.c)
    target_link_libraries(test_posix_process PRIVATE nakagawa_core)
    add_test(NAME posix_process_test COMMAND test_posix_process)
endif()

# Host-neutral runtime selftests: the Makefile's coro-selftest, coro-selftest-asm,
# fp-convert-selftest, ge-float24-selftest and ge-raster-ref-selftest. The sources are the same;
# the flags are CMake's, not the Makefile's (no -O2, -Wpedantic or runtime CFLAGS), so these
# results do not stand in for the Make gate. They need no SDL and no game input, so a cross build
# runs them on its target too: on Android the coroutine test exercises the stack-switch backend
# bionic needs and the FP test the AArch64 FPCR window, on the device's own CPU.
set(NK_RUNTIME_SELFTEST_C_OPTIONS $<$<NOT:$<C_COMPILER_ID:MSVC>>:-fno-strict-aliasing>)
# src/rt/sr_coro.c builds on Windows (fibers), Linux (ucontext), Android and macOS (stack switch).
add_executable(test_sr_coro tests/native/sr_coro_selftest.c src/rt/sr_coro.c)
target_include_directories(test_sr_coro PRIVATE src/rt src/core)
target_compile_options(test_sr_coro PRIVATE ${NK_RUNTIME_SELFTEST_C_OPTIONS})
if(WIN32)
    target_link_libraries(test_sr_coro PRIVATE psapi)
else()
    target_link_libraries(test_sr_coro PRIVATE m)
endif()
add_test(NAME sr_coro_test COMMAND test_sr_coro)
if(NOT WIN32 AND NOT ANDROID AND NOT APPLE
        AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|aarch64|arm64|ARM64)$")
    # x86-64 and AArch64 System V (ELF) hosts, as in mk/selftests.mk. Android builds the
    # stack-switch backend by default; another such host selects it here.
    add_executable(test_sr_coro_asm tests/native/sr_coro_selftest.c src/rt/sr_coro.c)
    target_include_directories(test_sr_coro_asm PRIVATE src/rt src/core)
    target_compile_definitions(test_sr_coro_asm PRIVATE SR_CORO_BACKEND_ASM)
    target_compile_options(test_sr_coro_asm PRIVATE ${NK_RUNTIME_SELFTEST_C_OPTIONS})
    target_link_libraries(test_sr_coro_asm PRIVATE m)
    add_test(NAME sr_coro_asm_test COMMAND test_sr_coro_asm)
endif()

add_executable(test_fp_convert tests/native/fp_convert_selftest.c)
target_include_directories(test_fp_convert PRIVATE src/rt src/core)
target_compile_options(test_fp_convert PRIVATE ${NK_RUNTIME_SELFTEST_C_OPTIONS})
add_test(NAME fp_convert_test COMMAND test_fp_convert)

add_executable(test_ge_float24 tests/native/ge_float24_selftest.c src/rt/ge_float24.c)
target_include_directories(test_ge_float24 PRIVATE src/rt)
add_test(NAME ge_float24_test COMMAND test_ge_float24)

add_executable(test_ge_raster_ref tests/native/ge_raster_ref_selftest.c src/rt/ge_raster_ref.c)
target_include_directories(test_ge_raster_ref PRIVATE src/rt)
add_test(NAME ge_raster_ref_test COMMAND test_ge_raster_ref)
if(NOT WIN32)
    foreach(nk_runtime_test test_fp_convert test_ge_float24 test_ge_raster_ref)
        target_link_libraries(${nk_runtime_test} PRIVATE m)
    endforeach()
endif()

# -----------------------------------------------------------------------------
# Native Player Application (SDL3)
# -----------------------------------------------------------------------------
option(BUILD_PLAYER "Build the native cross-platform SDL3 player application" ON)
option(NK_BOOTSTRAP_SDL3 "Enable downloading and compiling pinned official SDL3 release if system package is not found" OFF)

if(BUILD_PLAYER)
    find_package(SDL3 CONFIG QUIET)
    if(NOT SDL3_FOUND)
        find_package(SDL3 QUIET)
    endif()

    if(NOT SDL3_FOUND AND NK_BOOTSTRAP_SDL3)
        message(STATUS "System SDL3 not found; bootstrapping pinned official release SDL3 3.4.22")
        include(FetchContent)
        FetchContent_Declare(
            SDL3
            URL "https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.tar.gz"
            URL_HASH SHA256=60311d7eb782ba4db8dcf29c01c25e04071973a464a31dd96016dcdbe3ec9427
        )
        set(SDL_TEST OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        # SDL builds with its own warning settings (#3614). A subdirectory starts with this
        # directory's compile options, so the -Werror (or /WX) set above for the project's own
        # targets would reach SDL's sources; they come back for the targets declared below.
        get_directory_property(NK_PROJECT_COMPILE_OPTIONS COMPILE_OPTIONS)
        set_directory_properties(PROPERTIES COMPILE_OPTIONS "")
        FetchContent_MakeAvailable(SDL3)
        set_directory_properties(PROPERTIES COMPILE_OPTIONS "${NK_PROJECT_COMPILE_OPTIONS}")
    endif()

    # rcheevos' rc_client runs in the launcher/player process. The runtime child receives only
    # the generic guest-memory channel; no rcheevos or network source is linked into src/rt.
    set(NK_RCHEEVOS_PLAYER_SOURCES
        third_party/rcheevos/src/rc_client.c
        third_party/rcheevos/src/rc_compat.c
        third_party/rcheevos/src/rc_util.c
        third_party/rcheevos/src/rc_version.c
        third_party/rcheevos/src/rapi/rc_api_common.c
        third_party/rcheevos/src/rapi/rc_api_info.c
        third_party/rcheevos/src/rapi/rc_api_runtime.c
        third_party/rcheevos/src/rapi/rc_api_user.c
        third_party/rcheevos/src/rcheevos/alloc.c
        third_party/rcheevos/src/rcheevos/condition.c
        third_party/rcheevos/src/rcheevos/condset.c
        third_party/rcheevos/src/rcheevos/consoleinfo.c
        third_party/rcheevos/src/rcheevos/format.c
        third_party/rcheevos/src/rcheevos/lboard.c
        third_party/rcheevos/src/rcheevos/memref.c
        third_party/rcheevos/src/rcheevos/operand.c
        third_party/rcheevos/src/rcheevos/rc_validate.c
        third_party/rcheevos/src/rcheevos/richpresence.c
        third_party/rcheevos/src/rcheevos/runtime.c
        third_party/rcheevos/src/rcheevos/runtime_progress.c
        third_party/rcheevos/src/rcheevos/trigger.c
        third_party/rcheevos/src/rcheevos/value.c
        third_party/rcheevos/src/rhash/md5.c
    )
    set(PLAYER_SOURCES
        src/player/main.c
        src/player/player_host.c
        src/player/player_state.c
        src/player/input_settings.c
        src/player/iso_reader.c
        src/player/player_collection.c
        src/player/setup_staging.c
        src/player/package_builder.c
        src/core/nk_disc_chd.c
        src/player/update_check.c
        src/player/discord_presence.c
        src/core/nk_achievements.c
        ${NK_RCHEEVOS_PLAYER_SOURCES}
        src/player/cover_art.c
        src/player/steam_art.c
        src/player/adhoc_servers.c
        src/core/nk_adhoc_lan_host.c
        src/core/nk_adhoc_relay_client.c
        src/player/cheat_db.c
        src/player/news.c
        ${NK_UI_CORE_SOURCES}
        ${NK_UI_EDGE_SOURCES}
        src/ui/backend/nk_ui_sdlr.c
        ${NK_UI_PLAYER_C5_SOURCES}
        ${NK_UI_PLAYER_HOST_SOURCES}
    )

    if(ANDROID)
        # Android starts the launcher from Java (SDLActivity), which loads libmain.so and calls
        # its main(); see android/ and docs/ANDROID_DEVELOPMENT.md.
        add_library(nakagawa_player SHARED ${PLAYER_SOURCES})
        set_target_properties(nakagawa_player PROPERTIES OUTPUT_NAME main)
        target_link_libraries(nakagawa_player PRIVATE log android)
    else()
        add_executable(nakagawa_player ${PLAYER_SOURCES})
    endif()
    target_include_directories(nakagawa_player PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/player
        ${CMAKE_CURRENT_SOURCE_DIR}/src/player/ui
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/rcheevos/include
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/rcheevos/src
    )
    target_compile_definitions(nakagawa_player PRIVATE NK_UI_WITH_SDL NK_UI_WITH_SDL3)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # rcheevos' pinned POSIX build uses strcasecmp (strings.h) and strdup (the
        # default feature set) under this project's strict -std=c99 mode. Keep the
        # vendor files byte-identical and expose those libc declarations at compile time.
        set_source_files_properties(${NK_RCHEEVOS_PLAYER_SOURCES}
            PROPERTIES
                COMPILE_DEFINITIONS "_DEFAULT_SOURCE"
                COMPILE_OPTIONS "-include;strings.h")
    endif()
    # The About page's build date: SOURCE_DATE_EPOCH when set, else the source
    # commit's time (the Makefile does the same; see NK_PLAYER_BUILD_EPOCH).
    set(NK_PLAYER_BUILD_EPOCH "$ENV{SOURCE_DATE_EPOCH}")
    if(NOT NK_PLAYER_BUILD_EPOCH)
        find_package(Git QUIET)
        if(GIT_FOUND)
            execute_process(COMMAND "${GIT_EXECUTABLE}" log -1 --format=%ct
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                OUTPUT_VARIABLE NK_PLAYER_BUILD_EPOCH
                OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        endif()
    endif()
    if(NK_PLAYER_BUILD_EPOCH MATCHES "^[0-9]+$")
        target_compile_definitions(nakagawa_player PRIVATE
            NK_PLAYER_BUILD_EPOCH=${NK_PLAYER_BUILD_EPOCH}LL)
    endif()
    target_link_libraries(nakagawa_player PRIVATE nakagawa_core nk_libchdr nk_update_sig)
    # A highlighted game's SND0.AT3 clip is decoded with the runtime's ATRAC import. It and the
    # player's wrapper over it (player_ui_at3.c) build on their own with the import's include
    # paths, which no other player unit sees, at the runtime's level for them, as the
    # Makefile's PLAYER_ATRAC_OBJS (mk/pipeline.mk).
    add_library(nakagawa_player_atrac OBJECT ${NK_RUNTIME_ATRAC3P_SOURCES}
        src/player/ui/player_ui_at3.c)
    target_include_directories(nakagawa_player_atrac PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/player/ui
        ${CMAKE_CURRENT_SOURCE_DIR}/src/rt/atrac3p
        ${CMAKE_CURRENT_SOURCE_DIR}/src/rt/atrac3p/libavcodec
        ${CMAKE_CURRENT_SOURCE_DIR}/src/rt/atrac3p/libavutil)
    target_compile_options(nakagawa_player_atrac PRIVATE -O2 -fno-strict-aliasing -Wno-error)
    target_sources(nakagawa_player PRIVATE $<TARGET_OBJECTS:nakagawa_player_atrac>)
    if(NK_UPDATE_KEY_DEFINITIONS)
        target_compile_definitions(nakagawa_player PRIVATE ${NK_UPDATE_KEY_DEFINITIONS})
    endif()
    # A release package holds the fonts, the music and the disc list once, in bin/assets beside its source/ (#5987).
    set(NK_PLAYER_ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/assets")
    if(CMAKE_CURRENT_SOURCE_DIR MATCHES "/source$" AND IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../bin/assets")
        set(NK_PLAYER_ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/../bin/assets")
    endif()
    add_custom_command(TARGET nakagawa_player POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${NK_PLAYER_ASSETS}/fonts/ui"
            "$<TARGET_FILE_DIR:nakagawa_player>/assets/fonts/ui"
        COMMENT "Staging the bundled UI font assets beside nakagawa_player"
        VERBATIM
    )
    add_custom_command(TARGET nakagawa_player POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:nakagawa_player>/assets/music/launcher"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${NK_PLAYER_ASSETS}/music/launcher/ChillLofi.ogg"
            "${NK_PLAYER_ASSETS}/music/launcher/PROVENANCE.md"
            "$<TARGET_FILE_DIR:nakagawa_player>/assets/music/launcher"
        COMMENT "Staging the launcher music's track beside nakagawa_player"
        VERBATIM
    )
    add_custom_command(TARGET nakagawa_player POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${NK_PLAYER_ASSETS}/redump"
            "$<TARGET_FILE_DIR:nakagawa_player>/assets/redump"
        COMMENT "Staging the bundled Redump PSP list beside nakagawa_player"
        VERBATIM
    )
    if(WIN32)
        target_link_libraries(nakagawa_player PRIVATE winhttp bcrypt ws2_32)
    else()
        # dl: package_builder.c looks for the system's libcurl at run time (dlopen).
        target_link_libraries(nakagawa_player PRIVATE m ${CMAKE_DL_LIBS})
    endif()

    if(TARGET SDL3::SDL3)
        target_link_libraries(nakagawa_player PRIVATE SDL3::SDL3)
        set(NK_UI_SDL3_LINK SDL3::SDL3)
    elseif(TARGET SDL3::SDL3-shared)
        target_link_libraries(nakagawa_player PRIVATE SDL3::SDL3-shared)
        set(NK_UI_SDL3_LINK SDL3::SDL3-shared)
    elseif(SDL3_LIBRARIES)
        target_link_libraries(nakagawa_player PRIVATE ${SDL3_LIBRARIES})
        if(SDL3_INCLUDE_DIRS)
            target_include_directories(nakagawa_player PRIVATE ${SDL3_INCLUDE_DIRS})
        endif()
    else()
        if(WIN32)
            message(FATAL_ERROR "SDL3 dependency is missing. Install with: pacman -S mingw-w64-ucrt-x86_64-sdl3 (or enable -DNK_BOOTSTRAP_SDL3=ON)")
        else()
            message(FATAL_ERROR "SDL3 dependency is missing. Install with: sudo apt install libsdl3-dev (or enable -DNK_BOOTSTRAP_SDL3=ON)")
        endif()
    endif()

    if(TARGET SDL3_ttf::SDL3_ttf)
        target_compile_definitions(nakagawa_player PRIVATE NK_UI_WITH_SDL_TTF)
        target_link_libraries(nakagawa_player PRIVATE SDL3_ttf::SDL3_ttf)
    endif()

    # Linux run path (#306). By default CMake writes the folder of every imported shared
    # library into the build-tree executable (RUNPATH /usr/local/lib for a system SDL3), a
    # folder of this machine that a copy of the player on another machine does not have. The
    # player instead looks beside itself, in the install's bin/ folder, where the staged SDL3
    # libraries sit the way the DLLs do on Windows; a system SDL3 is still found through the
    # loader's own search, so a developer build runs from its build folder as before.
    # NK_PLAYER_EXTRA_RUNPATH appends one folder for a developer whose SDL3 sits outside the
    # loader's search (such a build is not relocatable, and the run-path audit names it). A
    # SDL3 built inside this build tree (NK_BOOTSTRAP_SDL3) keeps CMake's own build run path.
    set(NK_PLAYER_EXTRA_RUNPATH "" CACHE STRING
        "Linux only: an absolute folder added to the player's run path after $ORIGIN (not relocatable)")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
        set(nk_player_sdl3 "${NK_UI_SDL3_LINK}")
        if(nk_player_sdl3)
            get_target_property(nk_player_sdl3_imported ${nk_player_sdl3} IMPORTED)
        endif()
        if(nk_player_sdl3 AND nk_player_sdl3_imported)
            set(nk_player_runpath "$ORIGIN")
            if(NK_PLAYER_EXTRA_RUNPATH)
                string(APPEND nk_player_runpath ";${NK_PLAYER_EXTRA_RUNPATH}")
            endif()
            set_target_properties(nakagawa_player PROPERTIES
                BUILD_WITH_INSTALL_RPATH ON
                INSTALL_RPATH "${nk_player_runpath}")
            # The audit that holds this: no absolute or working-directory run path in the
            # executable that ships (tests/fixtures/showcase/showcase.py audit-run-paths).
            find_package(Python3 QUIET COMPONENTS Interpreter)
            if(Python3_FOUND AND NOT NK_PLAYER_EXTRA_RUNPATH)
                add_test(NAME player_run_path_audit
                    COMMAND "${Python3_EXECUTABLE}"
                        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/showcase/showcase.py"
                        audit-run-paths "$<TARGET_FILE:nakagawa_player>")
            endif()
        endif()
    endif()

    if(WIN32)
        # GUI subsystem, so a double-click opens no console window (see the Makefile PLAYER_GUI_LDFLAGS note)
        set_target_properties(nakagawa_player PROPERTIES WIN32_EXECUTABLE TRUE)
        # The app icon; SDL gives every window the executable's first icon group (see the
        # Makefile PLAYER_ICON_OBJ note). Other systems set it at run time instead.
        # The VERSIONINFO that names the player in Task Manager comes from the same generated
        # script the Makefile compiles (tools/make_app_icon.py); without Python the
        # player keeps the icon alone and Windows shows its file name.
        enable_language(RC)
        find_package(Python3 COMPONENTS Interpreter)
        if(Python3_FOUND)
            set(NK_PLAYER_RC "${CMAKE_CURRENT_BINARY_DIR}/nakagawa_icon.rc")
            add_custom_command(
                OUTPUT "${NK_PLAYER_RC}"
                COMMAND ${NK_APP_IDENTITY_ENV} "${Python3_EXECUTABLE}" tools/make_app_icon.py
                        --version-rc "${NK_PLAYER_RC}" --original-filename nakagawa_player.exe --player
                DEPENDS tools/make_app_icon.py tools/build_profile.py src/core/nk_platform.h
                        src/player/ui/player_ui_nk.h
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                VERBATIM
            )
            set_source_files_properties("${NK_PLAYER_RC}" PROPERTIES OBJECT_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/assets/brand/nakagawa.rc;${CMAKE_CURRENT_SOURCE_DIR}/assets/brand/nakagawa.ico")
            # The generated script includes nakagawa.rc, which names the icon beside it.
            target_include_directories(nakagawa_player PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/assets/brand")
            target_sources(nakagawa_player PRIVATE "${NK_PLAYER_RC}")
        else()
            target_sources(nakagawa_player PRIVATE assets/brand/nakagawa.rc)
        endif()
        if(DEFINED ENV{VULKAN_SDK})
            target_include_directories(nakagawa_player PRIVATE
                "$ENV{VULKAN_SDK}/Include"
                "$ENV{VULKAN_SDK}/include"
            )
            if(EXISTS "$ENV{VULKAN_SDK}/Lib/vulkan-1.lib")
                target_link_libraries(nakagawa_player PRIVATE "$ENV{VULKAN_SDK}/Lib/vulkan-1.lib")
            elseif(EXISTS "$ENV{VULKAN_SDK}/lib/vulkan-1.lib")
                target_link_libraries(nakagawa_player PRIVATE "$ENV{VULKAN_SDK}/lib/vulkan-1.lib")
            else()
                target_link_libraries(nakagawa_player PRIVATE vulkan-1)
            endif()
        endif()
    endif()
endif()

# SDL_Event translation leg of the nk_ui input tests (exit 77 is a SKIP, never a pass).
if(NK_UI_SDL3_LINK)
    add_executable(test_nk_ui_focus_sdl
        tests/native/test_nk_ui_focus.c
        ${NK_UI_CORE_SOURCES}
        src/ui/nk_ui_sdl_input.c
    )
    target_compile_definitions(test_nk_ui_focus_sdl PRIVATE NK_UI_WITH_SDL3)
    target_include_directories(test_nk_ui_focus_sdl PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/ui
        ${CMAKE_CURRENT_SOURCE_DIR}/third_party/clay
    )
    target_link_libraries(test_nk_ui_focus_sdl PRIVATE ${NK_UI_SDL3_LINK})
    if(NOT WIN32)
        target_link_libraries(test_nk_ui_focus_sdl PRIVATE m)
    endif()
    add_test(NAME nk_ui_sdl_input_test COMMAND test_nk_ui_focus_sdl --sdl-input)
else()
    add_test(NAME nk_ui_sdl_input_test COMMAND test_nk_ui_focus --sdl-input)
endif()
set_tests_properties(nk_ui_sdl_input_test PROPERTIES SKIP_RETURN_CODE 77
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# -----------------------------------------------------------------------------
# Title runtime: one game's generated C linked with the runtime
# -----------------------------------------------------------------------------
# The Makefile links a title's runtime as an executable (driven by tools/title_codegen_plan.py).
# nk_add_title_runtime() builds the same translation units from a package's generated sources
# with CMake; the Android build (android/) uses it to make libnk_title_<id>.so. The inventory
# mirrors the Makefile's RT_SRCS (public backends, POSIX platform), RT_GE_O, ATRAC3P_SRCS plus
# the bridge, and H264_SUB_SRCS; tools/test_android_build.py checks that they agree.
# The runtime HLE sources (the Makefile's HLE_SRCS, tools/hle_sources.py) stay together, from
# src/rt/hle.c on; tools/test_hle_sources.py checks that the three lists agree.
set(NK_RUNTIME_SOURCES
    src/rt/recomp.c
    src/rt/flight_recorder.c
    src/rt/ace.c
    src/rt/cpu_lle.c
    src/rt/domain_mode.c
    src/rt/nested_frames.c
    src/rt/stale_code.c
    src/rt/guest_interp.c
    src/rt/title_config.c
    src/rt/vfpu_tables.c
    src/rt/archive_vfs.c
    src/rt/debug.c
    src/rt/watchpoints_file.c
    src/rt/guest_printf.c
    src/rt/perf.c
    src/rt/fbcap_policy.c
    src/rt/fbcap.c
    src/rt/videorec.c
    src/rt/replay_checkpoint.c
    src/rt/nkstate.c
    src/rt/state_direct.c
    src/rt/cheats.c
    src/core/nk_cheats.c
    src/rt/ge_capture.c
    src/rt/ge_thread.c
    src/rt/vfpu_interp.c
    src/rt/hle.c
    src/rt/hle_audio.c
    src/rt/hle_audio_codec.c
    src/rt/hle_cache_dma.c
    src/rt/hle_data.c
    src/rt/hle_display.c
    src/rt/hle_font.c
    src/rt/hle_ge.c
    src/rt/hle_host.c
    src/rt/hle_input.c
    src/rt/hle_io.c
    src/rt/hle_kernel_interrupt.c
    src/rt/hle_kernel_memory.c
    src/rt/hle_kernel_module.c
    src/rt/hle_kernel_sync.c
    src/rt/hle_kernel_thread.c
    src/rt/hle_kernel_time.c
    src/rt/hle_kernel_utils.c
    src/rt/hle_mpeg.c
    src/rt/hle_network.c
    src/rt/hle_npdrm.c
    src/rt/hle_power.c
    src/rt/hle_route.c
    src/rt/hle_rtc.c
    src/rt/hle_system.c
    src/rt/hle_umd.c
    src/rt/hle_utility.c
    src/rt/hle_videocodec.c
    src/rt/audio_resample.c
    src/rt/flash0_font.c
    src/rt/mp3_bridge.c
    src/rt/nk_jpeg.c
    src/core/nk_xb.c
    src/core/nk_adhoc_relay.c
    src/core/nk_adhoc_net.c
    src/core/nk_adhoc_relay_client.c
    src/core/nk_adhoc_lan_host.c
    src/rt/prx_loader.c
    src/rt/sched.c
    src/rt/sr_coro.c
    src/rt/iso_public.c
    src/rt/iso_dir_walk.c
    src/rt/iso_mods.c
    src/rt/pgd.c
    src/core/nk_psp_crypto.c
    src/core/nk_psp_keystore.c
    src/core/nk_psp_builtin_keys.c
    src/core/nk_psp_aes.c
    src/core/nk_psp_sha1.c
    src/core/nk_psp_ec.c
    src/core/nk_psp_kirk.c
    src/core/nk_psp_amctrl.c
    src/rt/mpeg.c
    src/rt/psmf_producer.c
    src/rt/pgf_public.c
    src/rt/gui.c
    src/rt/audio_sdl3.c
    src/rt/h264_mf.c
    src/rt/h264_null.c
    src/rt/h264_ffmpeg.c
    src/rt/savedata.c
    src/rt/osk_win.c
    src/rt/osk_text_entry.c
    src/rt/osk_overlay.c
    src/rt/osk_overlay_paint.c
    src/rt/msgdialog_overlay.c
    src/rt/dialog_ui.c
    src/rt/driver.c
    src/rt/gpu_sdl3vk/sdl3vk.c
    src/rt/gpu_sdl3vk/ge_gpu.c
    src/rt/gpu_sdl3vk/tex_scale.c
    src/rt/gpu_sdl3vk/glyph_recon.c
    src/rt/texrepl.c
    src/rt/texrepl_dds.c
    src/core/nk_zip.c
    src/core/nk_psp_inflate.c
    third_party/xbrz/xbrz.c
    src/rt/gpu_sdl3vk/ace_ui.c
    src/rt/gpu_sdl3vk/ace_smooth.c
    src/rt/gpu_sdl3vk/ace_hud.c
    src/rt/gpu_sdl3vk/fsr1_pass.c
    src/rt/gpu_sdl3vk/hdr_pass.c
    src/rt/gpu_sdl3vk/anime4k_pass.c
    src/core/nk_input_profile.c
    src/core/nk_font.c
    src/core/nk_json.c
    src/core/nk_memstick_layout.c
    src/core/nk_platform_posix.c
    src/core/nk_shared_helpers.c
)
option(NK_GE_RENDERER_SEAM "Build with renderer operation table dispatch" OFF)
if(NK_GE_RENDERER_SEAM)
    list(APPEND NK_RUNTIME_SOURCES src/rt/gpu_sdl3vk/ge_renderer_vk.c)
endif()
set(NK_RUNTIME_GE_SOURCE src/rt/ge.c)
set(NK_RUNTIME_ATRAC3P_BRIDGE_SOURCE src/rt/atrac3p_bridge.c)
set(NK_RUNTIME_H264_SUB_SOURCES
    src/rt/h264_ffmpeg_sub/nk_h264_api.c
    src/rt/h264_ffmpeg_sub/libavcodec/allcodecs.c
    src/rt/h264_ffmpeg_sub/libavcodec/atsc_a53.c
    src/rt/h264_ffmpeg_sub/libavcodec/avcodec.c
    src/rt/h264_ffmpeg_sub/libavcodec/avpacket.c
    src/rt/h264_ffmpeg_sub/libavcodec/bitstream.c
    src/rt/h264_ffmpeg_sub/libavcodec/bitstream_filters.c
    src/rt/h264_ffmpeg_sub/libavcodec/bsf.c
    src/rt/h264_ffmpeg_sub/libavcodec/cabac.c
    src/rt/h264_ffmpeg_sub/libavcodec/codec_desc.c
    src/rt/h264_ffmpeg_sub/libavcodec/codec_par.c
    src/rt/h264_ffmpeg_sub/libavcodec/decode.c
    src/rt/h264_ffmpeg_sub/libavcodec/encode.c
    src/rt/h264_ffmpeg_sub/libavcodec/error_resilience.c
    src/rt/h264_ffmpeg_sub/libavcodec/golomb.c
    src/rt/h264_ffmpeg_sub/libavcodec/h2645_parse.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_cabac.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_cavlc.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_direct.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_loopfilter.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_mb.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_parse.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_picture.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_ps.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_refs.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_sei.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264_slice.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264chroma.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264data.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264dec.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264dsp.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264idct.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264pred.c
    src/rt/h264_ffmpeg_sub/libavcodec/h264qpel.c
    src/rt/h264_ffmpeg_sub/libavcodec/mathtables.c
    src/rt/h264_ffmpeg_sub/libavcodec/me_cmp.c
    src/rt/h264_ffmpeg_sub/libavcodec/null_bsf.c
    src/rt/h264_ffmpeg_sub/libavcodec/options.c
    src/rt/h264_ffmpeg_sub/libavcodec/profiles.c
    src/rt/h264_ffmpeg_sub/libavcodec/simple_idct.c
    src/rt/h264_ffmpeg_sub/libavcodec/startcode.c
    src/rt/h264_ffmpeg_sub/libavcodec/utils.c
    src/rt/h264_ffmpeg_sub/libavcodec/videodsp.c
    src/rt/h264_ffmpeg_sub/libavutil/avstring.c
    src/rt/h264_ffmpeg_sub/libavutil/bprint.c
    src/rt/h264_ffmpeg_sub/libavutil/buffer.c
    src/rt/h264_ffmpeg_sub/libavutil/channel_layout.c
    src/rt/h264_ffmpeg_sub/libavutil/dict.c
    src/rt/h264_ffmpeg_sub/libavutil/display.c
    src/rt/h264_ffmpeg_sub/libavutil/error.c
    src/rt/h264_ffmpeg_sub/libavutil/eval.c
    src/rt/h264_ffmpeg_sub/libavutil/fifo.c
    src/rt/h264_ffmpeg_sub/libavutil/file_open.c
    src/rt/h264_ffmpeg_sub/libavutil/frame.c
    src/rt/h264_ffmpeg_sub/libavutil/hwcontext.c
    src/rt/h264_ffmpeg_sub/libavutil/imgutils.c
    src/rt/h264_ffmpeg_sub/libavutil/log.c
    src/rt/h264_ffmpeg_sub/libavutil/log2_tab.c
    src/rt/h264_ffmpeg_sub/libavutil/mathematics.c
    src/rt/h264_ffmpeg_sub/libavutil/mem.c
    src/rt/h264_ffmpeg_sub/libavutil/opt.c
    src/rt/h264_ffmpeg_sub/libavutil/parseutils.c
    src/rt/h264_ffmpeg_sub/libavutil/pixdesc.c
    src/rt/h264_ffmpeg_sub/libavutil/random_seed.c
    src/rt/h264_ffmpeg_sub/libavutil/rational.c
    src/rt/h264_ffmpeg_sub/libavutil/reverse.c
    src/rt/h264_ffmpeg_sub/libavutil/samplefmt.c
    src/rt/h264_ffmpeg_sub/libavutil/sha.c
    src/rt/h264_ffmpeg_sub/libavutil/stereo3d.c
    src/rt/h264_ffmpeg_sub/libavutil/time.c
    src/rt/h264_ffmpeg_sub/libavutil/timecode.c
    src/rt/h264_ffmpeg_sub/libavutil/utils.c
    src/rt/h264_ffmpeg_sub/libavutil/video_enc_params.c
)

if(TARGET nakagawa_player)
    add_library(nakagawa_player_h264 OBJECT ${NK_RUNTIME_H264_SUB_SOURCES})
    target_include_directories(nakagawa_player_h264 PRIVATE src/rt/h264_ffmpeg_sub)
    target_compile_options(nakagawa_player_h264 PRIVATE -O2 -fno-strict-aliasing -std=c11
        -include "${CMAKE_CURRENT_SOURCE_DIR}/src/rt/h264_ffmpeg_sub/nk_h264_symbols.h")
    set(player_imports "${NK_RUNTIME_H264_SUB_SOURCES}")
    list(FILTER player_imports EXCLUDE REGEX "/nk_h264_api[.]c$")
    set_source_files_properties(${player_imports} PROPERTIES COMPILE_OPTIONS -w)
    target_compile_definitions(nakagawa_player_h264 PRIVATE HAVE_AV_CONFIG_H _ISOC99_SOURCE
        _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE _POSIX_C_SOURCE=200112 _XOPEN_SOURCE=600)
    target_sources(nakagawa_player PRIVATE $<TARGET_OBJECTS:nakagawa_player_h264>)
endif()

# nk_package_optimization(<root> <runtime-var> <recomp-var>)
# The levels a package build compiles the runtime and generated C at (#1730): PACKAGE_RUNTIME_OPT
# and PACKAGE_RECOMP_OPT in tools/nk_core/package_cache.py, read from there so a title this file
# builds and a PC package keep one definition (#3968).
function(nk_package_optimization root runtime_var recomp_var)
    set(source "${root}/tools/nk_core/package_cache.py")
    file(STRINGS "${source}" lines REGEX "^PACKAGE_(RUNTIME|RECOMP)_OPT = ")
    foreach(line IN LISTS lines)
        if(NOT line MATCHES "^PACKAGE_(RUNTIME|RECOMP)_OPT = \"(-O[0-3sgz]?)\"$")
            message(FATAL_ERROR "nk_package_optimization: cannot read '${line}' in ${source}")
        endif()
        if(DEFINED level_${CMAKE_MATCH_1})
            message(FATAL_ERROR "nk_package_optimization: ${source} sets PACKAGE_${CMAKE_MATCH_1}_OPT twice")
        endif()
        set(level_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endforeach()
    if(NOT DEFINED level_RUNTIME OR NOT DEFINED level_RECOMP)
        message(FATAL_ERROR "nk_package_optimization: ${source} does not set both "
            "PACKAGE_RUNTIME_OPT and PACKAGE_RECOMP_OPT")
    endif()
    set(${runtime_var} "${level_RUNTIME}" PARENT_SCOPE)
    set(${recomp_var} "${level_RECOMP}" PARENT_SCOPE)
endfunction()

# nk_title_unit_fallbacks(<package-dir> <title-id> <out-var> <generated-source>...)
# The units codegen gives a lower level because each holds one body over BODY_FALLBACK_BYTES
# (tools/codegen.py, #1730), read from <title-id>_recomp_opt.mk as the Makefile reads it: a list
# of <source>=<level> pairs. Codegen always writes that file, so a package without it, or a row
# that names no generated source of the package, stops the configure.
function(nk_title_unit_fallbacks package_dir title_id out_var)
    set(opt_mk "${package_dir}/${title_id}_recomp_opt.mk")
    if(NOT EXISTS "${opt_mk}")
        message(FATAL_ERROR "nk_title_unit_fallbacks: ${package_dir} has no ${title_id}_recomp_opt.mk, "
            "which codegen writes beside the generated C; rebuild the package")
    endif()
    set(pairs "")
    file(STRINGS "${opt_mk}" rows)
    foreach(row IN LISTS rows)
        if(row MATCHES "^#" OR row STREQUAL "")
            continue()
        endif()
        if(NOT row MATCHES "^RECOMP_UNIT_OPT_([A-Za-z0-9_.-]+) := (-O[0-3sgz]?)$")
            message(FATAL_ERROR "nk_title_unit_fallbacks: cannot read '${row}' in ${opt_mk}")
        endif()
        set(unit "${package_dir}/${CMAKE_MATCH_1}.c")
        # list(FIND), not if(IN_LIST): IN_LIST needs policy CMP0057, which a caller that sets
        # no policy version (a script run by cmake -P) leaves unset before CMake 4.
        list(FIND ARGN "${unit}" unit_index)
        if(unit_index EQUAL -1)
            message(FATAL_ERROR "nk_title_unit_fallbacks: ${opt_mk} names ${CMAKE_MATCH_1}, "
                "which is not a generated source of the package")
        endif()
        list(APPEND pairs "${unit}=${CMAKE_MATCH_2}")
    endforeach()
    set(${out_var} "${pairs}" PARENT_SCOPE)
endfunction()

# nk_add_title_runtime(<target> <package-dir> <title-id>)
# <package-dir> holds a package's generated sources: <title-id>_recomp.c, <title-id>_recomp_<n>.c,
# <title-id>_recomp_funcs.h, <title-id>_recomp_opt.mk, any nk_lib_*.c, and sr_title_config.h. It
# is a build input outside the repository (generated C is never committed). Needs the SDL3::SDL3
# target, and SDL3_ttf::SDL3_ttf for its headers (the library itself is loaded at run time).
#
# Every object compiles at the package build's levels (nk_package_optimization): the runtime at
# PACKAGE_RUNTIME_OPT, ge.c at GE_CFLAGS' own -O2, and the generated C at PACKAGE_RECOMP_OPT
# with the Makefile's RECOMP_FLAGS, so a bundled title runs the same code a PC package does.
# On an ELF target the library exports only what is declared visible (nk_android_title_main,
# JNI_OnLoad and the Java_* entry points), and -Bsymbolic binds its own references, so a call
# between generated bodies or a read of a runtime global goes through no PLT or GOT entry.
function(nk_add_title_runtime target package_dir title_id)
    # Called from another project (android/app): the repository root and its source lists are
    # this file's directory and that directory's variables, not the caller's.
    set(root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    foreach(list_name NK_RUNTIME_SOURCES NK_RUNTIME_GE_SOURCE NK_RUNTIME_ATRAC3P_SOURCES
            NK_RUNTIME_ATRAC3P_BRIDGE_SOURCE NK_RUNTIME_H264_SUB_SOURCES NK_UI_CORE_SOURCES
            NK_UI_EDGE_SOURCES NK_UI_OVERLAY_C9C_SOURCES)
        get_directory_property(${list_name} DIRECTORY "${root}" DEFINITION ${list_name})
    endforeach()
    file(GLOB generated CONFIGURE_DEPENDS
        "${package_dir}/${title_id}_recomp.c"
        "${package_dir}/${title_id}_recomp_*.c"
        "${package_dir}/nk_lib_*.c")
    if(NOT generated OR NOT EXISTS "${package_dir}/sr_title_config.h")
        message(FATAL_ERROR "nk_add_title_runtime: ${package_dir} has no generated sources for "
            "${title_id} (expected ${title_id}_recomp*.c and sr_title_config.h)")
    endif()
    list(TRANSFORM NK_RUNTIME_SOURCES PREPEND "${root}/" OUTPUT_VARIABLE rt_sources)
    list(TRANSFORM NK_UI_CORE_SOURCES PREPEND "${root}/" OUTPUT_VARIABLE ui_sources)
    list(TRANSFORM NK_UI_EDGE_SOURCES PREPEND "${root}/" OUTPUT_VARIABLE ui_edge)
    list(TRANSFORM NK_UI_OVERLAY_C9C_SOURCES PREPEND "${root}/" OUTPUT_VARIABLE overlay)
    list(TRANSFORM NK_RUNTIME_ATRAC3P_SOURCES PREPEND "${root}/" OUTPUT_VARIABLE atrac)
    list(TRANSFORM NK_RUNTIME_H264_SUB_SOURCES PREPEND "${root}/" OUTPUT_VARIABLE h264sub)
    set(rt_defs SR_SDL3VK SR_FLIGHT_RECORDER_LINKED PERF_AOT_INSTRUCTIONS=0 SR_PUBLIC_SAFE
        SR_H264_FFMPEG)
    if(NK_GE_RENDERER_SEAM)
        list(APPEND rt_defs SR_GE_RENDERER_SEAM)
    endif()
    nk_package_optimization("${root}" runtime_opt recomp_opt)
    nk_title_unit_fallbacks("${package_dir}" "${title_id}" unit_fallbacks ${generated})
    # The Makefile's RECOMP_FLAGS after RECOMP_OPT; -ftrack-macro-expansion=0 is GCC's only.
    set(recomp_flags -w -fno-strict-aliasing -fno-var-tracking)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        list(APPEND recomp_flags -ftrack-macro-expansion=0)
    endif()
    set(elf_visibility "")
    if(NOT WIN32 AND NOT APPLE)
        set(elf_visibility -fvisibility=hidden)
        # Every object takes this list, and so the Makefile's third Android flag: atomic operations
        # inline instead of a helper call each (#4665). An x86-64 Clang has no such option.
        if(ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a")
            list(APPEND elf_visibility -mno-outline-atomics)
        endif()
    endif()

    # The Makefile's FP_CONTRACT_FLAG, for every object of the title (#5863): arm64 has a joined
    # multiply-add, and it rounds once where x86-64 rounds twice.
    set(fp_contract -ffp-contract=off)

    # The runtime proper: the Makefile's CFLAGS, with RT_NK_UI_FLAGS and HLE_INCLUDES, which add
    # only include paths and the NK_UI_WITH_* switches the UI files read. The top-level -Werror
    # is the host tests' policy; the Makefile builds the runtime without it.
    add_library(${target}_rt OBJECT ${rt_sources} ${ui_sources} ${ui_edge}
        "${root}/src/ui/backend/nk_ui_sdlr.c" "${root}/src/ui/backend/nk_ui_vk.c" ${overlay}
        "${root}/src/rt/overlay/overlay_host.c")
    target_include_directories(${target}_rt PRIVATE
        "${root}/src/rt" "${root}/src/core" "${root}/src/ui" "${root}/src/rt/overlay"
        "${root}/third_party/clay" "${root}/src/rt/atrac3p" "${root}/src/rt/atrac3p/libavcodec"
        "${root}/src/rt/atrac3p/libavutil" "${package_dir}")
    target_compile_options(${target}_rt PRIVATE ${runtime_opt} -fno-strict-aliasing -Wno-error
        ${fp_contract} ${elf_visibility})
    target_compile_definitions(${target}_rt PRIVATE ${rt_defs} NK_UI_WITH_SDL NK_UI_WITH_SDL3
        NK_UI_WITH_SDL_TTF NK_UI_WITH_VULKAN)
    target_link_libraries(${target}_rt PRIVATE SDL3::SDL3)
    if(TARGET SDL3_ttf::SDL3_ttf)
        target_include_directories(${target}_rt PRIVATE
            $<TARGET_PROPERTY:SDL3_ttf::SDL3_ttf,INTERFACE_INCLUDE_DIRECTORIES>)
    endif()

    # RT_GE_O: GE_CFLAGS.
    add_library(${target}_ge OBJECT "${root}/${NK_RUNTIME_GE_SOURCE}")
    target_include_directories(${target}_ge PRIVATE "${root}/src/rt")
    target_compile_options(${target}_ge PRIVATE -O2 -fno-math-errno -Wno-error ${fp_contract}
        ${elf_visibility})
    target_compile_definitions(${target}_ge PRIVATE SR_SDL3VK SR_FLIGHT_RECORDER_LINKED)

    # The ATRAC3+ import and its bridge: CFLAGS plus the import's include paths.
    add_library(${target}_atrac OBJECT ${atrac} "${root}/${NK_RUNTIME_ATRAC3P_BRIDGE_SOURCE}")
    target_include_directories(${target}_atrac PRIVATE "${root}/src/rt" "${root}/src/core"
        "${root}/src/rt/atrac3p" "${root}/src/rt/atrac3p/libavcodec"
        "${root}/src/rt/atrac3p/libavutil")
    target_compile_options(${target}_atrac PRIVATE ${runtime_opt} -fno-strict-aliasing -Wno-error
        ${fp_contract} ${elf_visibility})
    target_compile_definitions(${target}_atrac PRIVATE ${rt_defs})
    target_link_libraries(${target}_atrac PRIVATE SDL3::SDL3)

    # The FFmpeg H.264 subset: the Makefile's h264sub_% rule (upstream code, warnings off), and
    # the project's own wrapper over it (nk_h264_api.c, the Makefile's h264sub_nk_h264_api.o
    # rule), which keeps the project warning set (-Wall -Wextra) without -Werror, as the runtime.
    set(h264api "${h264sub}")
    list(FILTER h264api INCLUDE REGEX "/nk_h264_api[.]c$")
    list(FILTER h264sub EXCLUDE REGEX "/nk_h264_api[.]c$")
    set(h264_defs ${rt_defs} HAVE_AV_CONFIG_H _ISOC99_SOURCE _FILE_OFFSET_BITS=64
        _LARGEFILE_SOURCE _POSIX_C_SOURCE=200112 _XOPEN_SOURCE=600)
    set(h264_symbols -include "${root}/src/rt/h264_ffmpeg_sub/nk_h264_symbols.h")
    add_library(${target}_h264 OBJECT ${h264sub})
    target_include_directories(${target}_h264 PRIVATE "${root}/src/rt/h264_ffmpeg_sub"
        "${root}/src/rt")
    target_compile_options(${target}_h264 PRIVATE ${runtime_opt} -fno-strict-aliasing -w -std=c11
        ${h264_symbols} ${fp_contract} ${elf_visibility})
    target_compile_definitions(${target}_h264 PRIVATE ${h264_defs})
    add_library(${target}_h264_api OBJECT ${h264api})
    target_include_directories(${target}_h264_api PRIVATE "${root}/src/rt/h264_ffmpeg_sub"
        "${root}/src/rt")
    target_compile_options(${target}_h264_api PRIVATE ${runtime_opt} -fno-strict-aliasing -Wall
        -Wextra -Wno-error -std=c11 ${h264_symbols} ${fp_contract} ${elf_visibility})
    target_compile_definitions(${target}_h264_api PRIVATE ${h264_defs})

    # Generated C: PACKAGE_RECOMP_OPT with RECOMP_FLAGS, and the package directory on the include
    # path. A unit codegen gave a lower level takes it last, so it wins, as RECOMP_UNIT_OPT does.
    add_library(${target}_gen OBJECT ${generated})
    target_include_directories(${target}_gen PRIVATE "${package_dir}" "${root}/src/rt")
    target_compile_options(${target}_gen PRIVATE ${recomp_opt} ${recomp_flags} ${fp_contract}
        ${elf_visibility})
    target_compile_definitions(${target}_gen PRIVATE SR_SDL3VK SR_FLIGHT_RECORDER_LINKED)
    foreach(pair IN LISTS unit_fallbacks)
        string(REGEX MATCH "^(.*)=(-O[0-3sgz]?)$" _ "${pair}")
        set_property(SOURCE "${CMAKE_MATCH_1}" APPEND PROPERTY COMPILE_OPTIONS "${CMAKE_MATCH_2}")
    endforeach()

    add_library(${target} SHARED
        $<TARGET_OBJECTS:${target}_rt> $<TARGET_OBJECTS:${target}_ge>
        $<TARGET_OBJECTS:${target}_atrac> $<TARGET_OBJECTS:${target}_h264>
        $<TARGET_OBJECTS:${target}_h264_api> $<TARGET_OBJECTS:${target}_gen>)
    # The caller's own sources (android/app adds nk_android_title.c) take the same rule.
    target_compile_options(${target} PRIVATE ${fp_contract})
    target_link_libraries(${target} PRIVATE SDL3::SDL3 vulkan m)
    if(elf_visibility)
        # The caller's own sources (android/app adds nk_android_title.c) take the same visibility.
        target_compile_options(${target} PRIVATE ${elf_visibility})
        target_link_options(${target} PRIVATE -Wl,-Bsymbolic)
    endif()
    if(WIN32)
        target_link_libraries(${target} PRIVATE ws2_32)
    endif()
    if(ANDROID)
        target_link_libraries(${target} PRIVATE log android)
    endif()
endfunction()

# -----------------------------------------------------------------------------
# Test executables keep assert()
# -----------------------------------------------------------------------------
# The native tests check with assert(). A Release, RelWithDebInfo or MinSizeRel configuration
# defines NDEBUG, which would compile those checks away and let a test pass without testing
# anything, so every test executable undefines it again (the flag comes after the configuration's
# flags on the command line). On a device run, every test also needs the source copy the
# android_device_sync setup test makes.
get_property(nk_buildsystem_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(nk_target IN LISTS nk_buildsystem_targets)
    get_target_property(nk_target_type ${nk_target} TYPE)
    if(nk_target_type STREQUAL "EXECUTABLE" AND nk_target MATCHES "^test_")
        if(MSVC)
            target_compile_options(${nk_target} PRIVATE /UNDEBUG)
        else()
            target_compile_options(${nk_target} PRIVATE -UNDEBUG)
        endif()
    endif()
endforeach()
if(NK_ANDROID_TEST_DIR)
    get_property(nk_device_tests DIRECTORY PROPERTY TESTS)
    list(REMOVE_ITEM nk_device_tests android_device_sync)
    set_tests_properties(${nk_device_tests} PROPERTIES FIXTURES_REQUIRED nk_android_device)
endif()
