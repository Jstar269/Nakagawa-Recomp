# Platform foundation

Nakagawa uses one PSP runtime and a small set of host interfaces. Each port
provides its host implementations and build configuration. This page describes
the platform contract. [Platform portability](PLATFORM_PORTABILITY.md)
documents the current renderer and codec decisions.

## Support tiers

| Tier | Target | Scope |
| --- | --- | --- |
| Exists | Windows x64 | Windows 11 player and runtime. |
| Exists | Linux x64, including Steam Deck | Runtime and development player. See the tested routes and player limits in [Linux development](LINUX_DEVELOPMENT.md). |
| In progress | Android arm64 | NDK/Gradle player and showcases. The x86_64 emulator is also a development route. See [Android development](ANDROID_DEVELOPMENT.md). |
| In progress | New Nintendo 3DS Lite | Separate static homebrew build. The initial software GE showcase has device evidence. See [Platform portability](PLATFORM_PORTABILITY.md#building-the-new-3ds-homebrew-cube). |
| Planned | Linux arm64 | First target. Reuse Linux providers on Raspberry Pi 4/5 and ARM handhelds. Qualify OpenGL ES presentation independently of hardware GE. |
| Planned | Windows ARM64 | Reuse Win32 providers. Validate the calling convention, PE machine and arm64 dependencies. |
| Planned | macOS arm64 and x86_64 | Reuse POSIX/SDL3. Qualify MoltenVK portability or GL on each architecture through a dedicated hosted CI change. |
| Planned | Nintendo Switch homebrew | devkitA64/libnx adapter, initially with software GE and a statically linked showcase. |
| Planned | PS Vita homebrew | VitaSDK adapter. Prove the 32-bit ABI, memory budget and software GE showcase. |
| Planned, design only | iOS and tvOS sideloading | Account for app lifecycle, signed code and storage. Coordinate with the iOS lane. |
| Planned, design only | Xbox Dev Mode | Establish sandbox and lifecycle requirements before choosing build and presentation routes. |
| Planned, design only | WebAssembly | Account for browser scheduling, persistent storage, memory and workers. Coordinate with the WebAssembly lane. |

Big-endian Wii, Wii U, GameCube, PS3 and Xbox 360 are excluded because the
runtime assumes little-endian guest storage. Old Nintendo 3DS, Nintendo DS,
PlayStation 2, Dreamcast and PSP are excluded by the memory budget for the
guest, translated code and host runtime. Android 32-bit is excluded from
the Android ABI policy.

## Host contract

Implement the interfaces required by the selected build profile. The linked
declarations specify signatures, ownership and return values. Report
unavailable optional services through their existing capability or failure path.

| Responsibility | Existing interface and requirements |
| --- | --- |
| Startup and filesystem | [nk_platform.h](../src/core/nk_platform.h) declares the host API, including `nk_platform_host_startup`, `nk_platform_host_shutdown`, `nk_fopen_utf8`, `nk_fseek64`, `nk_ftell64`, `nk_rename_noreplace_utf8`, `nk_platform_list_dir`, `nk_platform_get_path`, `nk_platform_real_path`, `nk_platform_sync_file` and `nk_platform_sync_dir`. Supply the required UTF-8 path, startup, file, root and durability operations. |
| Contained guest storage | [vfs_contained.h](../src/rt/vfs_contained.h) declares `sr_cd_root_open`, `sr_cd_root_close`, `sr_cd_open_file`, `sr_cd_rename_file_ex`, `sr_cd_lock_dir`, `sr_cd_sync_dir` and the related path operations. Provide contained enumeration and metadata wherever the Memory Stick routes need them. Preserve ordering, containment and failure behavior. |
| Runtime stacks and memory | [sr_coro.h](../src/rt/sr_coro.h) declares `sr_coro_main`, `sr_coro_create`, `sr_coro_switch`, `sr_coro_destroy`, `sr_coro_current`, `sr_coro_stack_remaining`, `sr_coro_stack_top` and the thread-stack call interface. Provide ABI-correct stacks and measured bounds. [recomp.h](../src/rt/recomp.h) exposes `sr_mem_adopt_arena` for host-supplied guest RAM. |
| Timing and workers | [sched.c](../src/rt/sched.c) consumes monotonic time, delays and synchronization and provides `sched_set_vblank_host`. The remaining direct SDL calls need a provider boundary where native SDL services are insufficient. Guest clock and wake rules stay in the scheduler. |
| Input and presentation | [recomp.h](../src/rt/recomp.h) declares `gui_init`, `gui_shutdown`, `gui_pump`, `gui_present`, `gui_buttons`, `gui_consume_button_pulses`, `gui_input_poll_ns` and `gui_analog` and defines optional stop/pause and acceptance routes. Preserve pixel format, stride, crop and framebuffer ownership. Use [player_host.h](../src/player/player_host.h) for SDL player services and [dialog_ui.h](../src/rt/dialog_ui.h) for shared guest dialog state. |
| Media and graphics | [hle_audio.c](../src/rt/hle_audio.c) consumes `sr_audio_push`, `sr_audio_queued` and `sr_audio_host_pull_frames`, among its audio entry points. [sr_h264.h](../src/rt/sr_h264.h) defines `SrH264Backend` and codec lifecycle. Use software GE first. Existing graphics boundaries include [gl_present.h](../src/rt/gpu_gl/gl_present.h) for GL/GLES presentation and [ge_gpu.h](../src/rt/gpu_sdl3vk/ge_gpu.h) for Vulkan GE. |
| Native title execution | Desktop uses `nk_platform_spawn_process`, `nk_platform_wait_process` and `nk_platform_close_process` from [nk_platform.h](../src/core/nk_platform.h). Android calls `nk_android_title_main` through SDL in its title process. Static hosts can follow the Lite entry/link pattern. Validate artifact architecture and respect platform loading policy. |

**No `#ifdef <platform>` in shared code outside the seam.** Select adapters
in the build. Select device features in the corresponding backend. Legacy
host conditionals in storage, runtime and player callers are migration work.

Darwin needs native stack bounds and mapping flags, file identity and
executable path handling, tool/linker selection, and Vulkan portability
negotiation. Upstream already contains Mach-O coroutine assembly and Darwin
dead stripping. BSD details belong in the host implementation. Vulkan
portability enumeration and subset belong in Vulkan capability discovery.

Switch needs native entry, timing/workers, contained SD access, audio queue,
presentation and dialog input. Preserve shared savedata and dialog decisions.
FAT replacement needs interruption tests. Decoder availability is independent
of presentation. Report external recording availability at its existing
boundary. Keep GE and movie optimization work independently reviewable.

## Build contract

| Build | Existing inputs and selection points |
| --- | --- |
| GNU Make runtime | [Makefile](../Makefile) selects `NK_TARGET_OS`, `HOST_KIND`, `CC`, `CXX`, `PYTHON`, `CFLAGS`, `LDFLAGS`, `LIBS`, `SDL3_PROVIDER`, `H264_FFMPEG`, `LD_GC_SECTIONS` and `LINK_MAP_VALUE`. [runtime_sources.mk](../mk/runtime_sources.mk) selects `PLAYER_PLATFORM_SRC` and provides `PORTABLE_CORE_SRCS` and `PORTABLE_CORE_CFLAGS`. Use a target-specific `BUILD_DIR`. |
| CMake player and title runtime | Set `CMAKE_TOOLCHAIN_FILE` with a target compiler and sysroot for cross builds. [CMakeLists.txt](../CMakeLists.txt) chooses platform sources and `BUILD_PLAYER`. Its `nk_add_title_runtime` function supports the shared-library route. [Android's CMake entry](../android/app/CMakeLists.txt) supplies NDK dependencies and JNI. |
| Static homebrew | [lite_3ds.mk](../mk/lite_3ds.mk) demonstrates target compiler, source group, entry, memory budget, dependency prefix and packaging. It supplies `DEVKITPRO`, `LITE_SDL_PREFIX`, `LITE_CTRU` and `LITE_STACK_BYTES` for Lite. New platforms own their equivalent build choices and reuse the shared source groups. |

## Adding a platform

1. Identify the target ABI, page granularity, memory budget, storage semantics,
   SDL subsystems and permitted launch route. Reuse existing providers that
   satisfy the contract.
2. Put the implementation in one platform folder and select it from one
   platform build file. Land shared seam extractions independently first.
3. Compile `portable-core-objects` and check the output object architecture.
   Record the compiler and flags. Keep target dependency discovery separate from
   the build-host tools that run the code generator.
4. Link and run source-owned selftests for each enabled service. Linux arm64
   can use QEMU user mode for compatible non-device tests. Record whether each
   result came from an emulator, native host or physical target.
5. Run the public showcases. Check frames, input, audio and persistent savedata
   before claiming support for those capabilities.

For every seam change, run the existing target regressions and compare default
generated C byte for byte for the same inputs and configuration. Keep HLE,
guest address and dispatch rules, PSP savedata and shared package metadata
and data format portable. Native executable and library bytes are target
artifacts. Validate their ABI at the host boundary.

See the [execution contract](ARCHITECTURE.md#current-execution-contract) and
[contribution checks](../CONTRIBUTING.md#the-full-gates).
