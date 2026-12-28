# Platform foundation

Nakagawa uses one PSP runtime and a small set of host interfaces. Each port
provides its host implementations and build configuration. This page describes
the platform contract. [Platform portability](PLATFORM_PORTABILITY.md)
documents the current renderer and codec decisions.

## Support tiers

A tier says how far the port has come, not who can play on it. **Exists** means the project builds and tests
it; the Scope column says what that covers. v0.1.0 has downloads for Windows 11 x64, and
Experimental ones for Linux x64 and Android arm64.

| Tier | Target | Download | Scope |
| --- | --- | --- | --- |
| Exists | Windows x64 | Release | Windows 11 player and runtime. |
| Exists | Linux x64 | Experimental | Runtime and player, built and tested in hosted CI. A player archive for glibc 2.39 or newer is Experimental: one title was imported, built and run through its scripted route from a test build of the archive, on Ubuntu 24.04 under WSL 2 without a display or a graphics card, and a window, a graphics card, sound and controllers on a real desktop are unreported ([install and what to check](SETUP.md#linux-x64-archive-experimental)). For development see [Linux development](LINUX_DEVELOPMENT.md). |
| Untested | Steam Deck (SteamOS, x86_64 Linux) | None | The Linux x64 build is expected to apply, but no device result exists yet. |
| In progress | Android arm64 | Experimental | NDK/Gradle player and showcases. The x86_64 emulator is also a development route. See [Android development](ANDROID_DEVELOPMENT.md). |
| In progress | New Nintendo 3DS Lite | None | Separate static homebrew build. The public gu-cube with the software GE has run once on a physical New 3DS, at `52ee761ed` ([#3533](https://github.com/Jstar269/Nakagawa-Recomp/pull/3533) records the run). See [Platform portability](PLATFORM_PORTABILITY.md#building-the-new-3ds-homebrew-cube). |
| Exists | Linux arm64 | None | Runtime only: the [Linux arm64 canary](CI.md#linux-arm64-canary), which runs nightly and on manual runs, builds and runs the native core tests, the FPU conversion and H.264 media selftests and the headless display smoke on an arm64 runner. It does not block a merge. No Linux arm64 player release. Still planned: reuse the Linux providers on Raspberry Pi 4/5 and ARM handhelds, and qualify OpenGL ES presentation independently of hardware GE. |
| Planned | Windows ARM64 | None | Reuse Win32 providers. Validate the calling convention, PE machine and arm64 dependencies. |
| Planned | macOS arm64 and x86_64 | None | Reuse POSIX/SDL3. Qualify MoltenVK portability or GL on each architecture through a dedicated hosted CI change. |
| Planned | Nintendo Switch homebrew | None | devkitA64/libnx adapter, initially with software GE and a statically linked showcase. |
| Planned | PS Vita homebrew | None | VitaSDK adapter. Prove the 32-bit ABI, memory budget and software GE showcase. |
| In progress in the iOS lane | iOS sideloading | None | First candidate is iPod touch (7th generation, A10 Fusion, about 2 GB RAM, iOS 15). The sixth generation is arm64 and ends on iOS 12. Start with a signed source-owned showcase and measure device memory. See [issue #3489](https://github.com/Jstar269/Nakagawa-Recomp/issues/3489). |
| Planned, design only | tvOS sideloading | None | Establish the tvOS app lifecycle, signed-code route and storage contract before bring-up. |
| Planned, design only | Xbox Dev Mode | None | Establish sandbox and lifecycle requirements before choosing build and presentation routes. |
| Planned, design only | WebAssembly | None | Account for browser scheduling, persistent storage, memory and workers. Coordinate with the WebAssembly lane. |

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
| Media and graphics | [hle_audio.c](../src/rt/hle_audio.c) consumes `sr_audio_push`, `sr_audio_queued` and `sr_audio_host_pull_frames`, among its audio entry points. [sr_h264.h](../src/rt/sr_h264.h) defines `SrH264Backend` and codec lifecycle. A build with `SR_H264_FFMPEG` plays movies whatever presents its frames (`SR_MPEG_HOST_DECODER`). Use software GE first. Existing graphics boundaries include [gl_present.h](../src/rt/gpu_gl/gl_present.h) for GL/GLES presentation and [ge_gpu.h](../src/rt/gpu_sdl3vk/ge_gpu.h) for Vulkan GE. |
| Native title execution | Desktop uses `nk_platform_spawn_process`, `nk_platform_wait_process` and `nk_platform_close_process` from [nk_platform.h](../src/core/nk_platform.h). Android calls `nk_android_title_main` through SDL in its title process. Static hosts can follow the Lite entry/link pattern. Validate artifact architecture and respect platform loading policy. |

**No `#ifdef <platform>` in shared code outside the seam.** Select adapters
in the build. Select device features in the corresponding backend. Legacy
host conditionals in storage, runtime and player callers are migration work.
`tools/test_platform_seam.py` holds each file to its recorded count; a justified
exception raises that count in review, with its reason
([one platform seam](PLATFORM_PORTABILITY.md#one-platform-seam)).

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

## Renderer choices

The GE command decoder, state tracking and software rasterizer are shared.
A platform can present the finished software frame or use an accelerated
GE backend that implements guest rendering and VRAM coherence.

| Route | Status |
| --- | --- |
| Software GE | Shared runtime rasterizer. A host presents the resulting guest framebuffer. Lite uses its own 3DS display path, and Windows has a legacy GDI presenter. |
| SDL3 and Vulkan | Existing default desktop runtime presenter and the current Android route. The Vulkan GE backend accelerates supported draws and uses the shared software path where required. |
| OpenGL 3.3 and OpenGL ES 3.0 | The GL presenter uploads a completed RGBA frame. Linux CI covers presenter pixels through Mesa. A production SDL window/input integration and a hardware GL/ES GE backend need separate qualification. |
| PICA | A separate New 3DS accelerator effort. The admitted Lite runtime uses software GE. |

For a new SDL3 target, start with software GE and an SDL texture presenter.
That is the bring-up default. SDL supplies platform presentation APIs. The
runtime still needs to wire the window, input, lifecycle and frame upload.
Targets without SDL can implement the same frame contract with a native
presenter.

OpenGL ES 3 and WebGL 2 define a candidate capability baseline for one
portable accelerated GE backend. Retain Vulkan on existing targets. Qualify
the GL profiles, drivers and wrappers independently, including Switch and
Vita. The current GL/ES presenter is sufficient to develop frame upload,
scaling and readback. Accelerated GE requires draw and depth semantics,
destination reads, and guest VRAM coherence before it can become a default.
See the [renderer seam](PLATFORM_PORTABILITY.md#renderer-seam-3493).

For the iOS 15 route, start with a signed arm64 app containing a source-owned
showcase. Ahead-of-time translation lets that app run without a JIT. Build the
app and runtime with Xcode on macOS. A first frame through software GE and
SDL3's Metal presentation would establish device launch and frame presentation.
Track memory headroom on the device. Keep Vulkan through MoltenVK as a
separate acceleration check.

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
