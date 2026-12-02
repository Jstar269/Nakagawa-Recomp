# Platform portability

The player is supported on Windows only. Several subsystems have portable seams, and Linux and Android
builds exist for development (below), but a successful object compile is not the same as a linked, running port.

## Current dependency map

| Area | Current state | Porting consequence |
| --- | --- | --- |
| Recompiler and guest memory | Mostly ISO C; guest arena is a 192 MiB host allocation | Compile on 64-bit targets, then validate address arithmetic, alignment, and memory budgets per device. |
| Thread coroutines | Win32 fibers on Windows; `ucontext` plus `mmap` on glibc/musl POSIX; on Android (bionic has no `swapcontext`) and macOS (where it is deprecated) a stack-switch routine for x86-64 System V and AArch64, also selectable elsewhere with `SR_CORO_BACKEND_ASM` (`make coro-selftest-asm`); it is spelled for ELF and Mach-O, and `tools/test_native_host_backends.py` cross-assembles it for both | macOS still needs a stack-bounds query in place of `pthread_getattr_np`, and `_DARWIN_C_SOURCE` for the `mmap` flags, before the backend builds there (#329). Consoles need a supported platform backend behind `sr_coro`. |
| Window, input, and presentation | The SDL3/Vulkan presenter is host-neutral and is the only presenter on a host without Win32/GDI; GDI, Win32 input and the message pump are `_WIN32`-only behind the same `gui_*` API | Keep the SDL path portable and the GDI path in the Windows backend. |
| Audio | SDL3 audio stream | Portable in principle; validate device lifecycle, latency, and suspend/resume on each platform. |
| Video decode | The common project-authored PSMF producer owns stream demux and AU boundaries; Windows uses Media Foundation; elsewhere the pinned, vendored FFmpeg n4.4 H.264 decoder subset (`src/rt/h264_ffmpeg_sub/`, LGPL-2.1-or-later, generic C, statically linked, no system FFmpeg) is the default `sr_h264` backend, and `H264_FFMPEG=0` keeps the fail-closed null backend | Android needs a build of the same subset for its ABI; validate decode speed on target devices (the C-only DSP paths are slower than SIMD). |
| HLE host services | `hle.c`'s host-path layer has Win32 and POSIX branches; the remaining platform calls are moving onto `nk_platform` | Move the remaining filesystem, clock/timezone, sleep and process-exit services onto the platform layer; `tools/test_platform_seam.py` pins the branch counts. |
| On-screen keyboard | `osk_win.c` (Win32 dialog, `wchar_t` interface) and the project-authored in-window `osk_overlay.c` SDL path | Change the seam to explicit UTF-16 code units and provide mobile/platform UI backends; `osk_overlay` already covers the SDL path. |
| Savedata and ISO access | Already contain Windows/POSIX branches | Consolidate them into the same host filesystem layer and test path/case semantics. |
| Build and packaging | GNU Make plus PowerShell is the canonical Windows build; `CMakeLists.txt` builds the player with `BUILD_PLAYER` and covers the Linux and Android flows. Windows library names, SDK paths, and `.exe`/DLL packaging remain. | Keep the Windows flow green while the CMake definition reaches equivalent targets. |
| Diagnostic tooling | Some live process inspection is Windows-only | Keep it optional; ports need not block on debugger feature parity. |

## One platform seam

Host behaviour goes through one seam, so a new host (Android
[#360](https://github.com/Jstar269/nakagawa-recomp/issues/360), macOS
[#329](https://github.com/Jstar269/nakagawa-recomp/issues/329)) changes the backends and not every
caller:

- `src/core/nk_platform.h`, with `nk_platform_win32.c`, `nk_platform_posix.c` and, on the New 3DS,
  `nk_platform_n3ds.c`, owns paths and the per-user folders, file primitives, process spawn and
  window fronting, the executable path, UTF-8 `main` arguments, the GUI program's standard streams,
  the system UI font, the SDL3_ttf library names, path-name comparison, and `nk_platform_host_kind()`.
- `src/player/player_host.h` and `player_host.c` own the launcher pieces that need SDL: the file
  pickers and their filters, showing a folder in the file manager, the window icon, and every
  message box, which `SR_WINDOW_HIDDEN` sends to standard error instead of the desktop
  (`tools/test_platform_seam.py` refuses a message box opened anywhere else).
- Feature capabilities are asked, not inferred from the host: `package_builder_toolchain_download_available()`
  and `nk_update_install_supported()`.
- User-facing text that names a host's own tools or folders takes an `NkHostKind`
  (`player_data_dir_unavailable_text`, `player_folder_open_failure_hint`,
  `player_launcher_unavailable_message_for_host`), so every host's words compile and are tested on
  every host.

`src/player/main.c`, `ui/player_ui_nk.c` and `player_state.h` hold no host
conditionals. `tools/test_platform_seam.py` counts `_WIN32`, `__APPLE__`, `__linux__`,
`__ANDROID__` and similar tests in `src/player`, `src/core` and `src/ui` outside the backends and
holds every file to its recorded count, with the reason its branches stay. A new branch outside a
backend fails that test; add the behaviour to the seam instead, or raise the count in review with
its reason.

What the seam does not cover, by file: `package_builder.c` (tool discovery and the Windows
prerequisite download), `setup_staging.c` (PPSSPP folder discovery and wide file calls), the
`settings.json` and `library.json` writers' durable replace, and the file-local UTF-8 file
primitives that `nk_platform.h` lists for units built without the platform layer.

## Port steps and status

### 1. Keep Windows green and expose portable code

- Keep `tools/nk_manager.ps1` and the current Makefile as the validated Windows path.
- Run the synthetic Windows runtime-object CI gate; it needs no proprietary inputs.
- Run the Linux host-neutral object gate. It deliberately excludes unresolved GUI/HLE platform
  work and must not be described as Linux support.

### 2. Linux desktop

1. Add a CMake target alongside the Makefile. Done (`CMakeLists.txt`); the Makefile stays the
   canonical Windows build.
2. Split portable SDL3 GUI code from the GDI fallback.
3. Introduce host filesystem, time, sleep, and OSK interfaces; implement POSIX backends. The platform
   layer and its POSIX backend exist (`src/core/nk_platform_posix.c`); the files listed above are not on it.
4. Validate the H.264 backend on Linux: the vendored FFmpeg decoder subset is the default off Windows
   (see the decision record below).
5. Link and run headless smoke tests, then visually validate SDL3/Vulkan and audio on Linux. The headless
   smoke runs in hosted CI; visual and audio validation on Linux is not done.

### 3. Android

Android is a development target: the launcher and the showcase demos build and run in the Android
emulator, and retail games do not. Every host needs a
C toolchain for the user's own game, because the project never publishes recompiled game code; a
user may build on their PC and move the result to their own device (`AGENTS.md`, section 5).

Building and running it: [`ANDROID_DEVELOPMENT.md`](ANDROID_DEVELOPMENT.md).

1. Drive the native target with the Android NDK's CMake toolchain and Gradle packaging. Done for
   the launcher and the showcase demos (`android/`), arm64-v8a and x86_64.
2. Add an Android-compatible coroutine backend instead of assuming `ucontext` availability. Done
   (`src/rt/sr_coro.c`). The scoped guest FP window has an AArch64 FPCR backend
   (`src/rt/fp_convert.h`); FS=1 flushing is done in software so it gives the x86 FTZ bits.
3. Implement app lifecycle, scoped-storage/content access, touch/controller input, audio focus,
   and suspend/resume behavior. A title runs in its own Android process (`:title`), the Android
   form of the desktop's one child process per title.
4. Select and validate a platform-appropriate video decoder.
5. Measure the guest arena and graphics memory footprint on representative 64-bit ARM devices.

### 4. Consoles

Console work is platform- and authorization-dependent. Keep the runtime interfaces narrow enough
to supply platform graphics, input, audio, storage, timing, and coroutine backends without
changing guest semantics. Vulkan cannot be assumed. Any port must follow the target platform's
SDK, distribution, and homebrew or licensed-development rules; do not place proprietary SDK
material in this repository.

The opt-in Lite guest-memory layout (`SR_LITE_COMPACT_MEMORY`) packs 32 MiB of RAM, 2 MiB of
physical VRAM and 16 KiB of scratchpad into one host allocation. The CPU can address VRAM
through all four PSP views. To exercise this layout on a Linux PC, use a separate build root
for the compact objects. The guest-memory suite builds its fixture for both layouts.

```bash
python3 -m unittest -v tools.test_guestmem_c tools.test_native_driver_hardening
compact=(CC=gcc LITE_COMPACT_MEMORY=1 GAME_NAME=ci BUILD_ROOT=build/lite-memory-pc)
make -j4 "${compact[@]}" videocodec-selftest hle-thread-selftest-build
build/lite-memory-pc/ci/hle_thread_selftest.exe --display-static-scanout
build/lite-memory-pc/ci/hle_thread_selftest.exe --compact-exit-dump
build/lite-memory-pc/ci/hle_thread_selftest.exe --compact-partition-bounds
```

The display case uses the HLE harness's in-memory presenter. For the Vulkan VRAM viewer
identity check, the following runs on Mesa's software Vulkan driver with an Xvfb display.
Set the driver path to the location of the installed Lavapipe manifest on your system.

```bash
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json SDL_VIDEODRIVER=x11 SR_WINDOW_HIDDEN=1 \
    xvfb-run -a make -j4 "${compact[@]}" vram-view-identity-selftest
```

A driver built with this option accepts a standalone ELF or a relocated flat image.
Run the driver compiled for that guest program. For an image, use its actual base and entry
addresses in place of the example values. The two `none` arguments disable trace input and output.

```bash
./driver program.elf none none
./driver --image program.bin 0x08800000 0x08800000 none none
```

Leave `PSP_ISO` unset. Place the original `PARAM.SFO` beside a flat image so the loader
can check its memory declaration. A standalone ELF may omit the sidecar. When a sidecar
is present, an absent or zero integer `MEMSIZE` allows the loader to continue. A nonzero
`MEMSIZE`, or a program span or entry requiring the upper 32 MiB of PSP RAM, stops with
`LITE_64M_RAM_REQUIRED`. A malformed memory declaration or a missing required sidecar stops
with `LITE_METADATA_UNREADABLE`.

### Building the New 3DS homebrew cube

The Lite bring-up target compiles the pinned PSPSDK `gu-cube` sample to native ARMv6K and
uses the software GE for the top screen. The sample source and its lock are described in
[Homebrew corpus](COMPATIBILITY.md#homebrew-corpus). Build from the repository root in a
POSIX shell with devkitARM, 3dstools and the pinned PSPDEV installed. The Make variables
`LITE_CTRU` and `LITE_SDL_PREFIX` select the target SDK libraries. This build uses libctru
2.7.1 and the 3DS build of SDL 3.4.20. Both prefixes need their `include` and `lib`
directories. The libctru prefix also supplies the SMDH icon.

```sh
make -j4 -f mk/lite_3ds.mk lite-3ds
```

The PC scaler, button mapping and frame-log tests run with `python3 -m unittest tools.test_lite_3ds`.
The target checks the application memory budget before creating `gu-cube.3dsx`. Copy that
file and `gu-cube.smdh` from `build/lite-3ds/cube/` to `sdmc:/3ds/gu-cube/` and
start the application in Homebrew Launcher on a New 3DS. START+SELECT requests exit.
The physical B/A/Y/X buttons map to PSP Cross/Circle/Square/Triangle. The circle pad
drives the PSP analog stick. Audio uses the existing null output.

The device writes `sdmc:/3ds/nakagawa-lite/log.txt`. It identifies the linked ELF, reports
available memory and records interval and presentation times every 60 presented frames.
The exit record includes the frame total, reason and observed stack use. Return the log
to qualify the device run.

## H.264 backend decision record

**Status: decided and built.** The FFmpeg H.264 decoder subset is the chosen decoder
([#283](https://github.com/Jstar269/nakagawa-recomp/issues/283)), and it landed in
[#1263](https://github.com/Jstar269/nakagawa-recomp/pull/1263). The shared stream path uses the
project-authored PSMF producer for program-stream parsing and AU boundaries, behind the `sr_h264`
seam. Windows decodes with Media Foundation; elsewhere the vendored FFmpeg H.264 subset in the
table below is the default backend. A build without a usable backend
(`H264_FFMPEG=0` off Windows) returns `H.264 backend unavailable; in the works (#283)` and does not produce a placeholder frame.

### Backend conformance contract

The source-authored fixture is the acceptance corpus. A backend must:

- deliver exactly three pictures for its three authored I_PCM access units, including the final
  access unit released by EOS, with no duplicate after a repeated drain;
- report the fixture's 64x64 dimensions and the delivered row stride, and distinguish its native
  format from the delivered host/guest format;
- preserve known normalized video timestamps in nondecreasing order (`0`, `3003`); an access unit
  whose PES has no PTS remains unknown and is extrapolated by the consumer, never fabricated by
  the backend;
- make reset equivalent to a fresh decoder instance, with no picture from the previous stream;
- reject malformed access-unit input without writing a frame.

For the current host RGBA conversion, the selected-pixel contract is exact for every fixture pixel:
`(255,203,138,255)`, `(130,130,130,255)`, and `(79,144,195,255)`, in that order. A backend with a
different conversion must document its selected pixels and tolerance before it is accepted; it
must not silently weaken this contract.

### Candidate dependencies

| Candidate | Licence position | Packaging notes |
| --- | --- | --- |
| Cisco OpenH264 | BSD-2-Clause is generally compatible with GPL-3.0-or-later, subject to the exact binary's notices and any codec/patent terms. | Prefer a pinned shared library or source-built package per host. Verify redistribution terms, notice retention, architecture coverage, and decoder error behavior. Not chosen; the vendored FFmpeg subset is used. |
| FFmpeg/libavcodec H.264 decoder | **Chosen** (#283). A pinned subset of FFmpeg n4.4 (the pin of the ATRAC3+ import) is vendored under `src/rt/h264_ffmpeg_sub/`: LGPL-2.1-or-later, LGPL configuration only (no `--enable-gpl`, no `--enable-nonfree`), combined with the project's GPL-3.0-or-later terms. | Statically linked with generic C paths only; byte-exact manifest in `src/rt/h264_ffmpeg_sub/PROVENANCE.md`, notices in `NOTICE.md` and `CREDITS.md`. H.264 is patent-encumbered in some jurisdictions: the project ships no encoder and the decoder runs only on the user's own PSP movies. Windows keeps Media Foundation. |
| dav1d | Not a candidate: it decodes AV1, not H.264. | No H.264 backend may be represented by dav1d. |

`H264_FFMPEG` selects the FFmpeg backend: `1` builds the vendored subset and makes it the
decoder where no platform decoder exists, `0` keeps `h264_null.c` failing closed. The default is
`1` off Windows and `0` on Windows, where Media Foundation (`h264_mf.c`) stays the backend. The
build needs no FFmpeg package, headers or `pkg-config`. Setting `SR_NOH264` still disables the
decoder at run time.

### FFmpeg H.264 selftest

On Ubuntu or WSL already configured with the SDL3 and Vulkan development prerequisites in
`docs/SETUP.md`, with no FFmpeg package installed, run the same source-authored fixture used in
CI:

```bash
make CC=gcc H264_FFMPEG=1 BUILD_ROOT=build/ffmpeg-h264 psmf-media-selftest
```

The test explicitly selects the FFmpeg backend, decodes the synthetic I_PCM pictures through
the vendored decoder, checks the guest-visible pixels and final-AU/EOS behavior, and asserts
guest-VRAM prepare/commit order. A build with `H264_FFMPEG=0` keeps the null backend fail-closed.
The executable links no `libavcodec` shared library.

## Completed Milestones (ux-investigation)

1. **Native Core Layer (`src/core/`):**
   - Clean ISO9660 & PARAM.SFO parser (`nk_iso.h`/`nk_iso.c`) with 64-bit file operations.
   - User games library persistence in platform user-data directories (`nk_library.h`/`nk_library.c`).
   - Host platform abstraction with separate Windows (`nk_platform_win32.c`) and POSIX (`nk_platform_posix.c`) backends.
   - Typed launch session management (`nk_launch.h`/`nk_launch.c`).
   - Autogenerated static title catalog (`src/core/generated/nk_title_catalog.h`/`.c`) directly compiled from single-source-of-truth `assets/titles/*.json`.

2. **Cross-Platform CMake Build System (`CMakeLists.txt`):**
   - Targets `nakagawa_core` (STATIC), `test_core_catalog` (EXECUTABLE), and `nakagawa_player` (EXECUTABLE).
   - Validated on Windows 11 with MinGW GCC 16.1.0 (`-Wall -Wextra -Werror` zero warnings).
   - Validated on Ubuntu 24.04 via WSL (`gcc 13.3.0`, CTest 100% pass).

### Tracked title-catalog artifacts

The generated catalog outputs
`src/core/generated/nk_title_catalog.h` and `src/core/generated/nk_title_catalog.c`
are intentionally tracked. Make and CMake builds consume these reviewed source-tree
artifacts during ordinary builds, so the catalog generator is not required as a build
prerequisite. To regenerate the outputs, run `python tools/title_catalog_codegen.py`;
to verify that the tracked outputs exactly match the public title manifests, run
`python tools/title_catalog_codegen.py --verify`. The exact-output regression is
`TitleCatalogTests.test_live_catalog_verify_passes` in `tools/test_title_catalog.py`.
These tracked source artifacts do not include generated binaries or private title data.

## Verifying the POSIX backend before CI does

The local inner loop on the Windows development host is mingw32 only, but hosted CI compiles
`src/core/nk_platform_posix.c` on the Linux runner. A change to a platform-backend pair can
therefore pass every local gate and still fail hosted CI, and the failure arrives as a *compile*
error inside unrelated-looking Python suites rather than as a portability complaint.

Three modules compile the POSIX backend. They are the ones to run:

```bash
cd tools && python3 -m unittest test_native_host_backends test_iso_parity test_second_title_ingest
```

On this host WSL reproduces the runner closely (Ubuntu 24.04, gcc 13.3.0):

```bash
wsl.exe -e bash -lc 'cd "$(wslpath "<workspace-root>/worktrees/<worktree>")/tools" && python3 -m unittest test_native_host_backends test_iso_parity test_second_title_ingest'
```

The harness compiles with `gcc -std=c99 -Wall -Wextra -Werror`, so a missing declaration is a
build failure rather than a warning.

### Feature-test macros are the trap

`-std=c99` selects strict ISO C, so POSIX and XSI declarations appear only when the translation
unit asks for them. Getting this wrong is invisible on Windows, because the Win32 backend never
compiles the guarded code at all.

`realpath()` is the worked example: it is XSI rather than base POSIX, and glibc guards its
declaration on `__USE_MISC || __USE_XOPEN_EXTENDED`. `_POSIX_C_SOURCE 200809L` sets neither — it
sets `__USE_XOPEN2K8`, which that guard does not test. The declaration stays hidden, the call
compiles to an implicit `int`, and `-Werror` rejects every suite that builds the backend.

Prefer `_XOPEN_SOURCE 700`, which is the portable spelling and implies POSIX.1-2008. glibc's
`_DEFAULT_SOURCE` exposes the same declarations but does not carry to musl or the BSDs, and this
file is the POSIX backend for every non-Windows target.

### Linker spellings follow the host

Some link options are spelled by the linker, not the compiler. The Makefile sets `HOST_KIND` to
`Windows_NT` on Windows and to what `uname -s` prints elsewhere (`Linux`, `Darwin`), and chooses
those options from it and from the build's target. Unused-section removal is `$(LD_GC_SECTIONS)`:
`-Wl,-dead_strip` for a build for the Mac itself, linked by Apple's ld64, which rejects the GNU
spelling (macOS, [#329](https://github.com/Jstar269/nakagawa-recomp/issues/329)), and
`-Wl,--gc-sections` everywhere else: GNU ld, the MinGW linker, and the NDK's lld, which a Mac
building for Android uses. No make link line names the raw option; `tools/test_build_truth.py`
(`LinkerSpellingTests`) fails if one does. The two Python helpers that link a program,
`tools/nk_cli.py` (the VRAM decoder) and `tools/test_cpu_lle.py`, choose the same way from
`sys.platform`. To see another host's link lines, pass `HOST_KIND` with a dry run; on Windows,
also clear `OS`, or the target stays Windows. For example,
`mingw32-make -n OS= HOST_KIND=Darwin profiler-selftest` shows `-Wl,-dead_strip`.

`src/rt/sr_coro.c` does not build on macOS yet: it reads the main thread's stack with
`pthread_getattr_np`, which macOS lacks, and needs `_DARWIN_C_SOURCE` for `MAP_ANONYMOUS` and
`MAP_NORESERVE`.

## Definition of support

A platform is not supported until a clean build, synthetic tests, bounded runtime smoke test,
input, audio, persistent savedata, and visually inspected frames all pass on that platform.
