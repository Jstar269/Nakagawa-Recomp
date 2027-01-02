# Platform portability

The player is supported on Windows only. Several subsystems have portable seams, and Linux and Android
builds exist for development (below), but a successful object compile is not the same as a linked, running port.

## Current dependency map

| Area | Current state | Porting consequence |
| --- | --- | --- |
| Recompiler and guest memory | Mostly ISO C; guest arena is a 192 MiB host allocation | Compile on 64-bit targets, then validate address arithmetic, alignment, and memory budgets per device. |
| Thread coroutines | Win32 fibers on Windows; `ucontext` plus `mmap` on glibc/musl POSIX; on Android (bionic has no `swapcontext`) and macOS (where it is deprecated) a stack-switch routine for x86-64 System V and AArch64, also selectable elsewhere with `SR_CORO_BACKEND_ASM` (`make coro-selftest-asm`); it is spelled for ELF and Mach-O, and `tools/test_native_host_backends.py` cross-assembles it for both | On macOS the main thread's stack bounds come from `pthread_get_stackaddr_np` and `pthread_get_stacksize_np`. Consoles need a supported platform backend behind `sr_coro`. |
| Window, input, and presentation | Desktop builds use the SDL3/Vulkan presenter by default; GDI, Win32 input and the message pump are `_WIN32`-only behind the same `gui_*` API | Keep the SDL path portable and the GDI path in the Windows backend. |
| Audio | SDL3 audio stream or the port's `sr_audio_*` backend | Portable in principle; validate device lifecycle, latency, and suspend/resume on each platform. |
| Video decode | The common project-authored PSMF producer owns stream demux and AU boundaries; Windows uses Media Foundation; elsewhere the pinned, vendored FFmpeg n4.4 H.264 decoder subset (`src/rt/h264_ffmpeg_sub/`, LGPL-2.1-or-later, generic C, statically linked, no system FFmpeg) is the default `sr_h264` backend, and `H264_FFMPEG=0` keeps the fail-closed null backend | Android already builds the same subset for its ABI inside each title runtime (`nk_add_title_runtime` in `CMakeLists.txt`); validate decode speed on target devices (the C-only DSP paths are slower than SIMD). |
| HLE host services | `hle.c`'s host-path layer has Win32 and POSIX branches; the remaining platform calls are moving onto `nk_platform` | Move the remaining filesystem, clock/timezone, sleep and process-exit services onto the platform layer. `tools/test_platform_seam.py` pins branch counts only in `src/player`, `src/core` and `src/ui`, so the `src/rt/hle.c` layer is a manual-review item. |
| On-screen keyboard | The project-authored in-window keyboard: `osk_overlay.c` is pure C (state machine and session; no host window, SDL or Win32) and `osk_overlay_paint.c` draws it over the SDL3/Vulkan window, on Windows too whenever that presenter can draw it. `osk_win.c` (modal Win32 dialog, `wchar_t` interface) is the Windows-only fallback where it cannot (`osk_text_entry.h`) | Change the seam to explicit UTF-16 code units and provide mobile/platform UI backends; the overlay already covers every host with the SDL3/Vulkan presenter. |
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
  the system UI font lookup, path-name comparison, and `nk_platform_host_kind()`. The SDL3_ttf library
  names are not on the seam: they live in `src/ui/nk_ui_ttf.c` and `src/rt/overlay/overlay_host.c`.
- `src/player/player_host.h` and `player_host.c` own the launcher pieces that need SDL: the file
  pickers and their filters, showing a folder in the file manager, the window icon, and every
  launcher message box after SDL loads. Before that, `src/core/nk_sdl_startup_win32.c`
  reports a DLL that Windows cannot load. Both paths respect `SR_WINDOW_HIDDEN`:
  a hidden launcher writes to standard error.
- `src/rt/gui.c` can ask a game's dialog in a system box when the window cannot draw it.
  It refuses unattended runs before calling SDL on the thread stack. `tools/test_platform_seam.py`
  checks both places.
- `src/player/ui/player_ui_access.c` gives the launcher to the host's screen reader
  ([#2748](https://github.com/Jstar269/nakagawa-recomp/issues/2748)): Windows' UI Automation. On every other host
  `player_ui_access_create` returns NULL and the launcher runs without it.
- Feature capabilities are asked, not inferred from the host: `package_builder_toolchain_download_available()`
  and `nk_update_install_supported()`.
- User-facing text that names a host's own tools or folders takes an `NkHostKind`
  (`player_data_dir_unavailable_text`, `player_folder_open_failure_hint`, `player_build_tool_missing_text`,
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
durable replace of `library.json` (`nk_library.c` calls Win32 `MoveFileExW` directly; the
input-profile and title-manifest writers do the same), and the file-local UTF-8 file
primitives that `nk_platform.h` lists for units built without the platform layer. The
`settings.json` writer is on the seam: it uses `nk_platform_sync_file` and `nk_rename_utf8`.
The `ALLOWLIST` in `tools/test_platform_seam.py` holds the complete list, with each reason.

### Device form (#5109)

Beside the host kind, `nk_platform_device_form()` says what kind of device the player runs on: desktop, handheld,
phone or tablet, TV, or unknown. A Steam Deck is a Linux PC to the host kind, and a phone and a TV box are both
Android. The answer is decided once, from what the system reports locally: on Linux the DMI board vendor and
product name in `/sys/devices/virtual/dmi/id/` (Valve's `Jupiter` and `Galileo` are the Steam Deck), and Steam's
own `SteamDeck=1` on any desktop system. Nothing is sent anywhere.

On Android the app sets `NK_ANDROID_DEVICE_FORM` before the first screen. TV mode or a TV home screen (leanback)
wins (`tv`). `handheld` has two signs, and either is enough:

- The player is held in the device's one landscape: the rule for the screen's direction (`handheldLandscape`, #5470).
- A touch screen comes with a built-in gamepad. The same input device must be real, internal and report gamepad
  buttons, a stick or D-pad, and at least one of A, B, X or Y.

Everything else keeps the phone or tablet default (`touch`).

Android's [InputDevice.isExternal()](https://developer.android.com/reference/android/view/InputDevice#isExternal())
works even for a pad connected before launch. AOSP's
[EventHub](https://android.googlesource.com/platform/frameworks/native/+/refs/heads/main/services/inputflinger/reader/EventHub.cpp)
reads [device.internal](https://source.android.com/docs/core/interaction/input/input-device-configuration-files)
from the device configuration. Without that setting, USB and Bluetooth count as external and other buses as
internal. A built-in USB pad needs `device.internal = 1` from the maker to count as internal.
Android [reported the Retroid Pocket Duo's own pad as external](https://github.com/Jstar269/Nakagawa-Recomp/pull/5479):
there the first sign decides. A small tablet with a landscape home screen and a pad attached at the start passes it
too, and then has both a fixed direction and larger text.

The rule is `nk_device_form_from`, inline in `nk_platform.h`, so it compiles and is tested on every host
(`shared-helpers-selftest`). Unknown keeps today's behaviour.

Today it names a handheld or TV beside the system in a compatibility report (`player_platform_name`), picks the
launcher's layout, and lets a handheld's own buttons lead the launcher's prompts until a key is pressed. The words are
the same everywhere: the launcher and the game call the machine "this device" (#4319). A first start on a handheld or
a TV uses Large text (125), and a TV starts with the on-screen touch pad off; Settings and the Controls page change
both. An existing settings file keeps its text size, or Standard if it has no size.
What the host can do, such as build a game, never goes by the form. The plan, one small change at a time:

1. Windows handhelds from their SMBIOS strings, read by the Windows backend;
2. the updater's choice of release file, where a form needs its own.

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
   layer and its POSIX backend exist (`src/core/nk_platform_posix.c`); `package_builder.c`,
   `setup_staging.c` and the `library.json` writer, listed above, are not on it.
4. Validate the H.264 backend on Linux: the vendored FFmpeg decoder subset is the default off Windows
   (see the decision record below).
5. Link and run headless smoke tests, then visually validate SDL3/Vulkan and audio on Linux. The headless
   smoke runs in hosted CI; visual and audio validation on Linux is not done.

### 3. Android

Android is Experimental. The launcher and the showcase demos have run in the emulator. Four retail games have
started from unchanged PC exports on one phone and reached their first screens
([what was seen](ANDROID_DEVELOPMENT.md#build-the-package-on-the-pc-experimental)); none was played beyond
those screens in that test, and gameplay from an unchanged PC export remains unverified.
Building the user's own game needs a C toolchain,
because the project never publishes recompiled game code; a user may build on their PC and move the result
to their own device (`AGENTS.md`, section 5).

Building and running it: [`ANDROID_DEVELOPMENT.md`](ANDROID_DEVELOPMENT.md).

1. Drive the native target with the Android NDK's CMake toolchain and Gradle packaging. Done for
   the launcher on arm64-v8a and x86_64, and for the bundled showcase APK on arm64-v8a only (`android/`).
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

#### A software runtime without SDL (#3406)

`python tools/hle_sources.py --software` prints one source per line from the CMake title lists.
Add the generated title and configuration, platform, presenter and audio. Use the include paths,
section collection and defines in `ConsoleHostTests` in `tools/test_native_host_backends.py`.
That Linux test loads a synthetic image and calls a registered body. It uses no console SDK.

- Build with `SR_SOFTWARE_ONLY` and `SR_OFFLINE_ONLY`. The software GE owns VRAM. For movies,
  add `h264_ffmpeg.c`, the CMake H.264 subset and its flags, and define `SR_H264_FFMPEG`.
  Without a decoder the null backend reports the missing service.
- With `SR_RUNTIME_LIBRARY`, call `sr_runtime_run` once after setting the environment. Pass the
  normal driver arguments including the program name. Keep the process available to the
  driver through shutdown. It can call exit and registers exit handlers.
- Set `SR_HOST_CLOCK` to a thread-safe function returning monotonic nanoseconds as `uint64_t`.
  Set `NK_SCHED_HOST_HEADER` to a quoted header implementing the thread operations that
  `src/rt/sched.c` names at its includes.
  Thread creation returns a handle or NULL. Join waits for completion. Wait releases the
  mutex and takes it again before returning. Timed waits take milliseconds, delays take
  nanoseconds. Without a thread provider the scheduler runs reads inline and checks deadlines
  at scheduler boundaries. Set `SR_HOST_DELAY_NS` for a custom delay on that path.
- `SR_CORO_HOST_STACK` uses the x86-64 or AArch64 switch and the three hooks in `sr_coro.h`.
  Return actual thread bounds and a mapping with an inaccessible low guard. Set
  `SR_GUEST_CORO_STACK_SIZE` in bytes for all units. Supply the deepest native call chain
  measured for this build in `stack_required`. The driver requires that figure plus 128 KiB
  to unwind. A measurement cannot bound future calls. Dispatch still checks live space.
- `NK_HAS_SPAWN=0` removes the recorder and reports a recording request once. The newlib
  template in `nk_platform_n3ds.c` selects this by default with `NK_NEWLIB_DATA` set to
  an absolute application folder. Mount its parent first. Define `NK_NEWLIB_MEMALIGN`
  only for a libc with memalign but no posix_memalign.
- Use `SR_CD_FAT` only on a single link-free volume with one writer and no nested mounts.
  Set `SR_MEMSTICK` to an absolute folder. The Memory Stick, loose data and saves share
  the FAT checks in `vfs_contained.h`. Supply `sr_cd_fat_commit` to flush directory changes
  and return zero on success. The port must provide atomic replacing rename or refuse
  replacement without deleting the old file. Test power loss on the target. On Linux
  use `SR_CD_TEST_FAT` too, only in a private fixture without concurrent mutations.
- For a null device example compile `harness_stubs.c` with `SR_NULL_HOST`. Replace that
  unit with the port's implementations. Follow `recomp.h` for input, presentation,
  pause and shutdown. Pump events, latch taps until sampled and centre analog axes at
  128. Count only frames actually presented for acceptance. Refuse a required window
  or unsupported pause explicitly.
- The audio backend consumes interleaved signed stereo at 44100 Hz. Copy samples before
  returning. Report queue depth and device pull size in frames. Without a device report
  -1 queued and zero pull so guest pacing stays virtual. Report the refill window with
  `sr_audio_set_latency_frames`. Zero restores one display period. The scheduler's observed
  late wakes can increase the reserve. Pause must preserve queued audio and cleanup must
  tolerate repeated calls.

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
`-noreset` keeps Xvfb from resetting when one program leaves, which can turn the next one away.

```bash
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json SDL_VIDEODRIVER=x11 SR_WINDOW_HIDDEN=1 \
    xvfb-run -a -s "-screen 0 1280x800x24 -noreset" make -j4 "${compact[@]}" vram-view-identity-selftest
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
`LITE_CTRU` and `LITE_SDL_PREFIX` select the target SDK libraries; `DEVKITPRO` locates devkitARM
and the 3dstools. `mk/lite_3ds.mk` defaults them to the libctru 2.7.1 prefix and the 3DS build of
SDL 3.4.22 (the `sdk/libctru-2.7.1-prefix` and `sdk/sdl3-3ds-3.4.22-ctru2.7.1` folders under
`build/lite-3ds`). The Windows MSYS2 package is SDL 3.4.22-1 (`assets/prereq_manifest.json`). The Linux source builds and
3DS prefix use SDL 3.4.22.
The SDL prefix needs its `include` and `lib` directories, and the libctru prefix supplies the
SMDH icon (`default_icon.png`).

```sh
make -j4 -f mk/lite_3ds.mk lite-3ds
```

The cube and disc builds use `-O2` for `src/rt/ge.c` and keep `-Os` for the rest of the runtime.
The software GE skips work that cannot change a triangle's texture level or filter.
It converts an edge value to a float from 32 bits when it fits and from 64 bits otherwise.

In the [original New 3DS test](https://github.com/Jstar269/Nakagawa-Recomp/pull/5643),
the cube went from 3.05 to 3.92 frames per second.
The software GE took about 239 ms per frame, down from 311 ms.
The program grew by 53 KB.
Those figures cover the cube on that build only.

Run `python3 -m unittest tools.test_lite_3ds` on a PC to check the build flags, scaler, buttons and frame log.
The target checks the application memory budget before creating `gu-cube.3dsx`. Copy that
file and `gu-cube.smdh` from `build/lite-3ds/cube/` to `sdmc:/3ds/gu-cube/` and
start the application in Homebrew Launcher on a New 3DS. START+SELECT requests exit.
The display journal separates swaps the presenter queues from swaps it observes GSP complete.
`LITE_SCANOUT accepted=1` samples the queued picture. Frame intervals and `LITE_EXIT frames`
count swaps once the pending flag clears. `LITE_PRESENT_COUNTS` also names accepted swaps whose
completion was unconfirmed at exit. The interval uses the time the application observed
completion. It does not measure when a pixel became visible on the physical display.

The physical B/A/Y/X buttons map to PSP Cross/Circle/Square/Triangle. The circle pad
drives the PSP analog stick. Audio uses the existing null output.
The build keeps no saves claims record of the shared Memory Stick (#2744): an
`SR_SAVES_CLAIMS` value set anyway is refused once with `SAVES_CLAIMS_UNSUPPORTED`,
and nothing is recorded.

While the program runs, the bottom screen names the build, lists which button is which and
says how to quit. It is drawn once at the start, so it adds nothing to a frame.

The device writes `sdmc:/3ds/nakagawa-lite/log.txt`. It identifies the linked ELF, reports
available memory and writes frame windows and first-seen HID inputs on exit. Each window
covers up to 60 observed completions, separating presentation work from any deferred
display VBlank wait (`wait_avg_ms`). The `vb*` counts use top-screen GSP events between
completion observations and flag intervals spanning APT suspend separately.
The exit record includes the frame total, reason and observed stack use. Return the log
to qualify the device run.

A start that cannot go on stops on the bottom screen with its code, a sentence and the log
path, and waits for START (or HOME and Close). An Old 3DS, 3DS XL or 2DS stops there with
`LITE_NEW_3DS_REQUIRED`. Any other failing exit shows its code the same way, so a refusal is
never a black screen.

### Building a disc title for New 3DS (Experimental, #4000)

**Status: not yet run on a console (NOT_RUN).** This section describes the code and what
its host tests check. No disc title has booted from this route on a New 3DS or in an
emulator yet. The Old 3DS stop was seen only in an emulator, with the cube build; that is
not a console measurement.

**From a game in Nakagawa.** One command builds a disc that Nakagawa already has and writes
the files for the SD card:

```sh
python tools/nk_cli.py build-package <DISC_ID> --target n3ds --n3ds-sdl3 <folder>
```

It needs the tools of a PC build ([setup](SETUP.md)) and two things more, and downloads neither:

- devkitPro with its **3DS Development** package. It is looked for in the folder `DEVKITPRO`
  names, then where the installer puts it (`C:\devkitPro` on Windows, `/opt/devkitpro`
  elsewhere). On Windows the installer sets `DEVKITPRO` to `/opt/devkitpro`, which is no
  Windows folder; that value is skipped. devkitPro need not be on the search path, which stays
  as it is: only the build's own processes get devkitPro's shell. Elsewhere the system's own
  `awk`, `sha256sum` and the other shell tools are used.
- SDL3 built for the 3DS as a static library: a folder with `include/SDL3/` and
  `lib/libSDL3.a`, named by `--n3ds-sdl3` or `NK_N3DS_SDL3`. devkitPro has no such package.

Make cannot carry a space in the name of either folder; such a folder is refused by name
(`PACKAGE_UNSUPPORTED_PATH`).

The game's generated C is shared with the PC build, whose own package stays as it is
(`tools/nk_core/n3ds_export.py`). The build folder is kept in
`<user data>/cache/n3ds/<DISC_ID>/`, so a stopped build goes on where it was and a second one
compiles only what changed. A new Nakagawa, SDL3 or devkitPro compiles everything again: their
content is compared, not their file dates. The result is
`<user data>/exports/n3ds/<DISC_ID>/sd/`: copy the `3ds` folder in it to the top of the SD
card. The folder holds the disc image, the fonts and everything in the table below except the
saves and the log, which the console writes. It is replaced as a whole, and only when the
build has passed every check. Files you put in it yourself, such as saves copied back from the
console, are taken along to the new one; `nakagawa-export.json` beside `sd` lists what the
build wrote. If the computer went off while the folder was being replaced, the next build puts the
last one back. The last one stays beside the folder as `.<DISC_ID>.previous-<number>` in three
cases: you made the folder anew before the next build, a build was stopped after its new folder
was in place and before it could mark the old one as replaced, or the drive reported an error
when the new folder was written through or the old one was marked. No build deletes it. The
build log names it and its size: "An earlier export was kept in `<folder>` (`<size>`). Check it for
saves or other files you want before deleting it." Delete it by hand once you have what you want
from it. An error that comes only once the old folder is marked as replaced leaves it for the next
build, which deletes it. Before an old folder is deleted, the files you put in it yourself are written through
to the drive in the new one, so a power cut seconds after a build does not lose them. On Windows,
and on a drive that can't confirm a folder's names, that covers the files, and the folders' lists
of names follow in the drive's own time. A link
or folder junction in a leftover is deleted as a link; what it points to is not touched.
Refusals have names ([failure codes](FAILURE_CODES.md)): a missing tool, a game that asks for the 64 MB of a
later PSP, and a game whose program is too big are all refused before a file is written for
the card. An enhanced or Ace build is refused too (`N3DS_EXPORT_STOCK_ONLY`).

To compare two builds, compare the loaded sections of the ELF files, not a hash of the
`.3dsx`: the packing order of its files differs between Windows and Linux.

**From a build directory.** The same makefile target builds one disc the PC has already
compiled. It reuses that disc's generated C and its flat image, and runs the title from the
SD card. Pass the disc's validated title manifest (it must have a `disc` block) and its
existing build directory:

```sh
make -j4 -f mk/lite_3ds.mk LITE_TITLE=1 GAME_NAME=<game> BUILD_DIR=build/<game> \
    TITLE_MANIFEST=<manifest.json> lite-3ds
```

`tools/title_manifest.py --lite-3ds-layout` writes the title's layout header from the
manifest and the size of `build/<game>/<game>_image.bin`: the disc ID, the image base and
entry, the exact image size, and the low guest backing a zero-based image needs. The build
stops by name before compiling when an input is wrong: `LITE_TITLE_MANIFEST_REQUIRED`,
`LITE_TITLE_GENERATED_INPUT_MISSING`, `LITE_TITLE_IMAGE_MISSING`,
`LITE_TITLE_DISC_REQUIRED`, `LITE_TITLE_REVISIONS_UNSUPPORTED` (the build accepts one disc
ID, so a manifest that lists compatible revisions is refused),
`LITE_TITLE_IMAGE_BASE_UNSUPPORTED` or `LITE_TITLE_IMAGE_LAYOUT_INVALID`. `lite-3ds-image` then checks two sizes.
The linked program (code, data and bss) must fit between `0x00100000`, where the 3DS maps it,
and `0x04000000`, where the heap starts: 66,060,288 bytes (`LITE_CODE_WINDOW_EXCEEDED`). The
memory budget must hold with the title's own image, a 4 MiB linear heap and the VFPU tables
(`LITE_MEMORY_BUDGET_EXCEEDED`).
RomFS carries only the build record and the project's VFPU tables. The game's data stays
on the SD card, in one folder per disc:

| SD path | Holds |
| --- | --- |
| `sdmc:/3ds/<game>/<game>.3dsx` | the application (with its `.smdh`) |
| `sdmc:/3ds/nakagawa-lite/<DISC_ID>/disc.iso` | the user's own disc image |
| `sdmc:/3ds/nakagawa-lite/<DISC_ID>/program.bin` | the flat image the build was made from |
| `sdmc:/3ds/nakagawa-lite/<DISC_ID>/modules/` | the disc's game modules, decrypted on the PC |
| `sdmc:/3ds/nakagawa-lite/fonts/` | the project fonts |
| `sdmc:/3ds/nakagawa-lite/<DISC_ID>/ms0/` | the title's Memory Stick (saves) |
| `sdmc:/3ds/nakagawa-lite/<DISC_ID>/log.txt` | the log |

These files come from the user's own disc. They go only from the user's PC to their own
console and are never shared (AGENTS.md Section 5).

On start the application checks, each a named stop on the bottom screen:

- the console is a New 3DS, New 3DS XL or New 2DS XL (`LITE_NEW_3DS_REQUIRED`);
- `disc.iso` and `program.bin` exist (`LITE_TITLE_DISC_UNAVAILABLE`,
  `LITE_TITLE_IMAGE_UNAVAILABLE`);
- `program.bin` has the size the build was made from (`LITE_TITLE_IMAGE_SIZE_MISMATCH`);
- the disc's `PARAM.SFO` is readable and names the build's disc ID
  (`LITE_METADATA_UNREADABLE`);
- the game does not ask for the PSP's extended 64 MB RAM (`LITE_64M_RAM_REQUIRED`).

The log is buffered in memory and written to the card every three seconds and at exit,
because the card is slow for many small writes. A full buffer is named with
`LITE_LOG_BUFFER_FULL` and the count of dropped bytes. A stop the screen does not know by
name shows the runtime's last named log line.

Guest `ms0:/` is the contained directory `ms0/` beside the title. It goes through the same
contained path rules as the PC (FAT names, no host path outside the root). A card with no
`ms0/` folder yet gets one at the first Memory Stick operation, as the PC makes its folder.
Saves are staged whole files with a journal, as on the PC. FAT has no directory flush, so
the log names `SAVEDATA_SD_METADATA_NOT_DURABLE` once. FAT has no replacing rename either:
where a save replaces a file (the one copy a list overwrite keeps, or a recovery putting
the previous version back) the old file is removed and then the new one renamed. A stop
between the two leaves the incoming file whole under its own name, and the next save
operation's recovery finishes the job. The console runs one foreground game, so
the save lock is held inside the process only. Old flat-layout imports do not exist on
the 3DS. In deterministic runs the pad is read once at each guest VBlank, so input does
not depend on when the host pumps.

Named limits of this route: sound is muted (the null output, as for the cube). The guest
keyboard is not shown: a request for text ends cancelled with `OSK_HOST_UNAVAILABLE` in
the log, as on any host without a keyboard presenter. Movies stay refused by name. The
build is Experimental and slow; speed is not a gate.

## Renderer seam (#3493)

**Status: R0 is implemented as an opt-in build (`GE_RENDERER_SEAM=1` for Make,
`NK_GE_RENDERER_SEAM` for CMake; [#3532](https://github.com/Jstar269/nakagawa-recomp/pull/3532)),
and the OpenGL presenter of stage 1 exists as a unit with its own tests but no caller
(`src/rt/gpu_gl/gl_present.c`, [#3600](https://github.com/Jstar269/nakagawa-recomp/pull/3600)).
The Vulkan renderer's GE shader also draws the software GE's pixels on OpenGL in a test
([OpenGL stages](#opengl-and-fixed-function-stages)). R1, R2 and the later OpenGL stages are
design.** This section describes the Vulkan
implementation as it stood when the plan was written, and the sequence for adding a second
renderer. Its code citations name functions, not line numbers, so they stay findable as the
files change. The Vulkan route is the compatibility reference for
the refactor. The software GE and measured PSP fixtures define the guest-visible contract.
OpenGL support and fixed-function support have their own acceptance gates.

### Existing boundaries

- **GE to rasterizer.** `ge.c` owns display-list execution, state, vertex decode, software
  transformation and rasterization. `GeGpuHooks` passes prepared triangles, sprites, lines
  and points to the selected GPU. The opt-in `tnl_prim` hook passes a separately admitted
  transform-mode PRIM. The Vulkan hooks read live `GeState` and use its serial to key cached
  state. `ge.c` supplies the texture and mip-level decoders for swizzled, indexed and compressed
  guest textures. See `GeGpuHooks` in `src/rt/ge_shared.h` and `ge_set_gpu_hooks`,
  `ge_state_serial`, `ge_decode_tex_rgba` and `ge_run_list` in `src/rt/ge.c`.
- **Runtime to GE renderer.** The display HLE, GUI and replay call `gegpu_*` directly for
  guest flip accounting, image presentation, snapshot synchronization, capture and replay
  reset. The Vulkan implementation installs its hooks after initialization succeeds and
  unregisters them on teardown. Replay already drives software and GPU through the same GE
  list reader but names the Vulkan lifecycle and materialization functions. See
  `gegpu_init`, `gegpu_shutdown`, `gegpu_sync_guest_fb` and `gegpu_note_guest_flip`
  (declared in `src/rt/gpu_sdl3vk/ge_gpu.h`), the `k_hooks` table and its `ge_set_gpu_hooks`
  calls in `src/rt/gpu_sdl3vk/ge_gpu.c`, `snapshot_sync_ok`, `display_present_active` and
  `route_sync_fb` in `src/rt/hle_display.c` (its `DISPLAY_*` macros pick the renderer table),
  and `fbd_pass` and the replay `main` in `src/rt/ge_replay.c`.
- **Window host and presenter.** `sdl3vk.c` owns the SDL window, input and event pumping,
  the Vulkan surface/device/swapchain, CPU-image upload, GPU-image blits, capture and recording
  readbacks, and callbacks for Vulkan-specific UI and presentation effects. The window is
  created with graphics API-specific flags and the presenter owns surface and swapchain
  recovery. The window and renderer can have different lifetimes. The GUI also uses held
  frames, pause overlay, completion serials and a separate offscreen path. See
  `sdl3vk_create_window`, `sdl3vk_init`, `sdl3vk_poll`, `present_common` and `sdl3vk_shutdown`
  in `src/rt/gpu_sdl3vk/sdl3vk.c`; `sdl3vk_set_ui_pass`, `sdl3vk_set_show_pass`,
  `sdl3vk_present_rgba_ex`, `sdl3vk_present_image`, `sdl3vk_wait_image`,
  `sdl3vk_renderer_terminal` and `SDL3VK_PRESENT_DISPLAY_BUSY` in `sdl3vk.h`; and
  `gui_ace_vblank`, `gui_present`, `gui_pause_enter`, `gui_pause_leave` and
  `gui_pause_busy_reason` in `src/rt/gui.c`.

### R0. Dispatch through the selected GE renderer

Introduce a narrow runtime-facing renderer table (`GeRendererOps`), with `ge_renderer_get()`
selecting the Vulkan adapter in R0. The adapter forwards GE start/stop and hook access,
flush, guest flip, resident-frame present, target-scoped guest framebuffer sync, capture
materialization and replay reset to the existing entry points.
Share the existing framebuffer geometry validation through `GeRendererFbDescriptor`. Its
address, format, visible width and height, and distinct stride keep their current meanings.
Surface diagnostics and fallback counts through their
existing token contract. Keep Vulkan replay profiling, device information, GPU timing,
texture dumping and UI/effect callbacks in their existing feature-specific paths until
another consumer needs a portable contract.

Select the renderer during startup. Keep the existing default and software-only path,
including CPU-frame presentation through Vulkan when that host is active. Keep the existing
`GeGpuHooks` layout and dispatch semantics. A no-GPU renderer registers no hooks.
Initialization failure unwinds ownership without leaving hooks installed. Close and clear
the GE hooks and drain or cancel outstanding renderer work before tearing down its presenter
and host. Replay resets and materializes the renderer actually selected for the test.

| Boundary | Required result and caller behavior |
| --- | --- |
| Resident-frame present | Preserve shown, window closed, not resident, target failed and display busy as distinct results. The CPU path can take a non-resident frame. A failed owned target requires successful sync before CPU conversion. Busy leaves the frame unshown. |
| Explicit guest framebuffer sync | Preserve current data, verified no owning target, and failed synchronization as distinct outcomes. Check the complete guest span before CPU access. A failed sync declines the operation or frame. |
| Guest flip and capture | Count each guest flip before host drop/busy decisions. Keep ordinary presentation asynchronous and preserve explicit target-scoped sync for snapshots. Materialize all required colour/depth state for a capture or replay comparison. |
| Test and replay | Expose selected renderer reset, hooks and materialization, plus a way to tell whether the tested draw ran on hardware, fell back or stopped. Keep driver-internal counters and injected failure mechanisms in their existing harness. |

R0 can switch these callers without changing `ge_gpu.c` draw, texture or submission behavior.
It does not add runtime hot-switching or change player process boundaries. Audit direct call
sites in `gui.c`, `hle_display.c` and `ge_replay.c` together so snapshot, flip and recovery
accounting cannot drift.

`tools/test_ge_renderer_table.py` holds the R0 table to that: it links the Vulkan adapter
against stand-ins with the `ge_gpu.h` prototypes and checks that each member is, and calls,
its own function. It also checks that `GE_RENDERER_SEAM=1` alone adds the adapter, and that the
HLE selftest's fixture table fills every member the display HLE calls. It needs no Vulkan device.

### R1. Separate the SDL window and input host

Move window operations and platform input to the SDL host. Keep main-thread creation,
destruction and event handling. The selected presenter supplies its creation flags and
native surface/context setup. Host operations include window sizes in pixels and logical
points, fullscreen, scale and refresh queries, hide/raise/minimize, text claim, key queue,
pad mapping, and held/pulsed button state. Until all callers move, the existing `sdl3vk_*`
host entry points can forward to the moved code.

Preserve event pump order. Both the GUI poll and the present path pump events. A button
sample, an overlay claim and a held-frame presentation sequence must retain their distinct
latches. Keep resize and lifecycle events routed to the presenter that owns its device.
A Vulkan surface loss still asks Vulkan to recreate and revalidate its surface; the host
retains its SDL window. Keep SDL video/gamepad subsystem accounting separate from audio.
Vulkan fault/validation checks, frame-slot completion semantics, image selection, capture
submission and Vulkan UI callbacks remain in the presenter. The pure presentation plan
can move independently, with existing tests for label/geometry, margins and scale policy.

### R2. Share proven GE decisions above driver commands

Split small, testable decisions before moving resource ownership. Start with checked image
geometry and packed pixel conversion, blend/stencil/write-mask/logic and colour-test
classification, then primitive preparation and block-transfer representability. Share the
front end's established coordinate, decode and raster helpers where the signatures preserve
the existing meaning. Current Vulkan templates and batch records are useful sources for
the required draw state, but contain Vulkan enum values, descriptor sets and ordering flags.
Keep those private to the Vulkan adapter. Share batching/snapshot dependencies only after
their state and boundaries are explicit. Move the texture and colour/depth target ownership
code last. A temporary local cache in a second driver is acceptable while its semantics and
the existing Vulkan cache are proved against identical tests. If a collision temporarily
leaves a pure rule in two places, compare both implementations over the same enums and
boundary inputs. Remove the old copy when the Vulkan call site switches and repeat the
same-device gates.

The proposed driver interface accepts operation-specific capabilities and neutral, immutable
requests. A draw request names primitive vertices and bounds, scissor, target and depth
format, texture/filtering and feedback, and the fragment operations in GE order. A
per-primitive decision selects exact drawing, a named opt-in approximation or named coherent
software fallback. The decision also specifies destination access (none, snapshot of a
named generation/rectangle or ordered read-modify-write) and depth-order guarantees. Use
prepared triangles for supported sprite, line and point paths. For example, the current
GE/Vulkan interface routes antialiased non-clear lines through software. Retain that behavior
while any hardware equivalent remains unproved. See `gpu_state_unsupported_reason`, `line_forced`,
`batch_reads_dst`, `append_stencil_passes` and `software_fallback_handover` in
`src/rt/gpu_sdl3vk/ge_gpu.c`, and `coherence_run_fallback_reasons` (its antialiased-line cases) in
`src/rt/gpu_sdl3vk/ge_gpu_selftest.inc`.

The driver supplies opaque images, upload/copy/blit, submission, and poll/wait for reads.
Inputs and outputs use explicit dimensions, rectangles and row pitch. Authentic colour
transfer uses RGBA8 with top-left row order and native GE-format conversion in the core.
Depth transfer uses linear D16 samples. Drivers may choose their own attachment layout,
orientation and internal format, provided the conversion, tests and guest readback qualify.
No guest addresses or host API enums need to enter this layer. Capability reporting describes
candidate operations and limits. Attachment format, geometry, discard and precision also
affect admission for each draw.

### Guest ownership and failure rules

- Check complete guest spans, pitch and arithmetic. Preserve VRAM aliases and independent
  colour/depth identities. GE depth uses the canonical ZBP, effective stride and whether the
  picture is 8888. Add the byte offset to ZBP. For 8888 only, rotate bits 5 through 9 left
  once. Then XOR with `0x2040` in both layouts (`PSP-GE-DEPTHMAP-001`). A hardware rectangle needs
  proof for a stride smaller than the draw extent. Only writes that can affect depth may
  give the renderer a newer depth surface. See `zbuf_stride`, `ge_zbuf_guest_span_bounds`,
  `ge_zbuf_prepare_current`, `ge_zbuf_materialize_current`, `ge_zbuf_note_write`, `zbuf_write_px`
  and `ztest_compare_px` in `src/rt/ge.c`, and `ge_zbuf_guest_address` in `src/rt/ge_shared.h`.
- Core owns the latest usable guest or device copy, dirty spans, generation and readback
  obligations. A CPU partial store cannot replace unrelated newer GPU pixels. A delayed
  completion may commit only to the original image/generation and may not overwrite the
  later CPU write. Keep the only newer copy on failed readback, failed handover or eviction.
  Preserve the Vulkan rules across a stride or format change. Above 1x, authoritative guest
  colour and depth use the top-left device sample of the guest pixel. See `target_descriptor`,
  `readback_discard_target`, `target_readback_span`, `target_submit_before_destroy`,
  `target_rekey` and `hook_vram_read` in `src/rt/gpu_sdl3vk/ge_gpu.c`.
- Submit preceding writes and synchronize destination colour and the current depth surface
  before handing a declined draw to software. Separate an admission decision from execution:
  a command refused before any write can use coherent fallback. A failed submission that
  might have written cannot safely replay the same primitive in software. Keep a named
  failure rather than show stale content or draw a blended primitive twice. Preserve the
  current hook/result translation. See `software_fallback_handover` in
  `src/rt/gpu_sdl3vk/ge_gpu.c`.
- Snapshot sampling follows ordered earlier writes. Split overlapping destination-reading
  primitives as required and let mutually exclusive passes of one primitive share its
  pre-primitive snapshot. Preserve texture feedback, stencil-in-alpha and depth alias rules.
  A GPU-authoritative D16 attachment needs exact upload and readback before admitting a
  depth-using draw. A later fallback, guest load/store, eviction or capture may need it before
  the next present. Start colour-only if depth transfer has yet to qualify. See `snapshot_stale_for`,
  `submit_range`, `batch_refuses_rmw`, `depth_from_cpu`, `depth_readback_to_guest`,
  `append_stencil_passes` and `append` in `src/rt/gpu_sdl3vk/ge_gpu.c`.

### OpenGL and fixed-function stages

Use one project-authored desktop GL 3.3 core and ES 3.0 implementation, with version-specific
shader preambles and runtime-loaded GL declarations. Windows and Linux desktops are the
first targets together: a stage is finished when its cells pass on both, on Windows in a core GL
context and on Linux in a core GL and a separately requested ES context. Require explicit
renderer selection until parity is measured. No bundled ANGLE or PPSSPP imports are needed
for these stages. Android and applicable boards need their own EGL/device results. Switch
and web need separate host work. PS Vita stays a candidate for this route, not yet a target. The GE
shader needs 32-bit integers, `texelFetch`, `textureGrad`, screen derivatives, flat varyings and a
uniform block, and the renderer an RGBA8 target with 16-bit depth. The public pages of the two Vita
graphics libraries that the design draft on [#3493](https://github.com/Jstar269/nakagawa-recomp/issues/3493)
read describe less than OpenGL ES 3.0; no device has been tried. Until one of them is shown to offer
those features, or a plan covers the missing ones, the Vita port starts on the software GE. The
New 3DS fixed-function renderer follows separately, after the neutral seam. Its software SDL
presentation and emulated software cube exercise a different rendering path.

| Order | Scope and gating dependency |
| --- | --- |
| 1. Presenter | Upload a software GE image and present it through the shared plan. Compare the final drawn framebuffer with a row- and corner-asymmetric reference and compare the separately published capture bytes. R1 supplies actual SDL input and window lifecycle. |
| 2. Initial GPU primitives | Admit only qualified 8888 clear, untextured/textured triangles and sprites, nearest/linear filtering, alpha test and selected blends. Support ordered coherent handoff before admitting GPU drawing. Add hardware depth only with the qualified D16 round trip and alternating GPU/CPU depth fixtures. |
| 3. Packed colour and destination access | Add 5650/5551/4444 lattice conversion, GE dither, shader blends, stencil-in-alpha and logic through snapshots. Prove overlap ordering and every claimed operation against the software and PSP cells. |
| 4. Transfer and scale | Add admitted RTT, block transfers, aliased targets and scales above 1x. Verify top-left readback and retain a bounded capability/refusal reason for each unproved state. Add optional ordered fetch only after destination/depth/discard cases qualify. |
| 5. Enhancements and platforms | [Qualify each part](#enhanced-and-ace-on-opengl) on each host. Keep Authentic unchanged. |

Stage 2 is the first target for a real game's menu on Windows and Linux. Check a private
menu run against the software GE, counting GPU draws and named fallbacks. For indexed
textures, reuse the GE's CPU palette (CLUT) decode and pay for a new upload when the palette
changes. Stage 3 keeps stencil in the stored alpha field and computes doubled blend factors
in the shader. Both can need a destination copy. In stage 4 blit only compatible, disjoint
block transfers. Otherwise sync the source rows and use the checked CPU copy. A guest read
can stall for readback. Above 1x select the top-left sample before the transfer.

The initial GL destination-read route copies an immutable rectangle into a separate texture.
This costs a copy and may split a batch. Sampling an image level while rendering to that level
requires explicit feedback handling. An extension for ordered colour fetch does not by itself
prove the needed depth, discard or ordering semantics. Non-coherent fetch additionally
requires the applicable barriers. Use project-authored integer operations for PSP colour tests
and logic in their native sequence. Desktop host logic and ordinary stencil storage have
different operation placement or storage semantics. Prove blend precision per driver using
exact or explicitly bounded classes and use a shader route for unsupported fixed-function
cases. See [OpenGL ES 3.0.6, sections 4.1 and 4.4][es-spec] and
[EXT_shader_framebuffer_fetch][fetch-spec].

Give the offscreen GE image one declared row convention. Translate viewport/scissor and
front face according to that convention, and account once for the window orientation. Turn
off OpenGL's default dithering and apply the PSP's matrix at guest-pixel coordinates before
packed-colour quantization. Use explicit fragment precision suitable for the integer and
coordinate operations, and check precision admission with both a context check and pixel
tests. Convert normalized GE depth to the GL clip-depth convention, and gate half-step
boundaries empirically. For ES D16 download, sample a depth texture with comparison disabled
and pack the sampled 16-bit value into two bytes of a colour attachment before `glReadPixels`.
That adds a pass on the synchronization path. A synchronous transfer is sufficient for the
first proof. A later asynchronous transfer must preserve the same generations. See
[OpenGL ES 3.0.6, sections 2.12, 4.1.9 and 4.3][es-spec] and
[GLSL ES 3.00, section 4.5][glsl-spec].

**Measured: the GE shader needs no OpenGL version of its own.** `gl_shader_source` in
`tools/shader_embed.py` rewrites the declarations of the Vulkan renderer's `psp.vert` and `psp.frag`
into GLSL 3.30 core and GLSL ES 3.00, and gives both a `bitfieldExtract`, an `umulExtended` and an `ldexp`,
which they lack. The constants of a pipeline made for one draw state become plain ones, and the two functions that read
texels as words read the four channels instead; no other line of the GE's arithmetic changes.
`GeShaderOnGlTests` in `tools/test_gl_present.py` runs 57 display-list cells
on each API, through the software GE and through `GeGpuHooks` into OpenGL, and compares every colour and
depth pixel. On Mesa llvmpipe:

- 49 cells match exactly: coverage on the 1/16 grid, culling, all 968 factor and
  equation states, ordered overlap, the sixteen logic operations, the stencil tests and operations,
  dither, alpha test, nearest textures and clear mode, in all four pixel formats. In 8888 only: a
  cell of exact edge ties, the color test, the depth test, fog, the replace and add texture functions,
  linearly filtered textures, the automatic level of detail that a transformed triangle picks per span of
  4 pixels, and the slope mode's blend of two mip levels.
- The other 8 cells are 8888 too. Interpolated colours and depths differ by up to one code, a modulate, decal
  or blend texture function by up to two, and a perspective-correct nearest texture takes the neighbouring
  texel at 1 of 41,178 pixels.
- All 65,536 depth values pass OpenGL's -1 to 1 clip space into a D16 image and back, and OpenGL ES 3.0
  reads them through a pass that packs them into RGBA8. `EXT_clip_control` is not needed for them.

A triangle that leaves the target may be clipped by the driver, and the moved edge can then miss or
take a pixel centre that lies on or beside it. The coverage cells leave that case out; the automatic
level-of-detail cell has such triangles on purpose and may differ at 8 pixels (on llvmpipe none does).
The cells also leave out fixed-function blending, constant mip levels, a level of detail in through mode,
render targets as textures, partial write masks, lines, points and render scales above 1.

On OpenGL a `flat` varying comes from a triangle's last vertex, on Vulkan from its first. The shader reads
the position of vertex A from one, so an OpenGL renderer submits a triangle as B, C, A. The triangle's three
texture planes are `flat` too: on Vulkan each vertex holds one, here that last vertex holds all three.

One graphics card has run them, before the two level-of-detail cells were added and the shader took that
level per span and filtered textures itself: on Windows, an NVIDIA RTX 3080 with driver 621.47 passed the
other 55 cells within the bounds of that time and all 65,536 depths on each API, with the perspective texture
off at 11 pixels.
No AMD, Intel or mobile driver has. No hosted job runs OpenGL on Windows, so that half is a run on a
Windows PC: `python -m unittest tools.test_gl_present.GeShaderOnGlTests`, with a C compiler and a
`pkg-config` that finds SDL3. It opens a hidden window through SDL's normal video driver there. The
presenter's own test still asks for SDL's offscreen driver and skips on Windows; a skip is not a pass.

### Enhanced and Ace on OpenGL

There is no playable GL renderer. GL runs the frame uploader and the shader tests above.
This plan covers desktop GL 3.3 and ES 3.0 separately. **Shared** means the work already
happens outside the graphics API. **Port** needs new GL code or integration. **Vulkan**
means unavailable on both GL profiles in this plan. Neither profile guarantees compute
shaders, Vulkan presentation timing or HDR output.
The cost column describes work each part adds.

The list follows `k_feature_key` in `src/rt/ace.c`, the [enhancement contract](ENHANCEMENT_CONTRACT.md)
(sections 2.2 and 9–11), `gui.c` and `gpu_sdl3vk/sdl3vk.c`. Keep the same mode, package and
online restrictions. For each row force the missing capability too. Name an unavailable
part with `ace_feature_unavailable` or the presenter's own report. Check the effective settings
and keep unrelated parts running. A bad launch line or a required package that fails validation
still follows its existing refusal rules. Compare each part off with the same run without it.
Check guest reads as well as the shown frame. A display-only change must leave guest bytes alone.
The tests below are acceptance criteria for GL. Named Vulkan cells need to run against GL too.

| Part | GL plan | Host needs | Cost | Without it | Acceptance test |
| --- | --- | --- | --- | --- | --- |
| Render scale | Port | Larger colour and depth targets | Scale squared in pixels | 1x | Check top-left colour and depth on readback at 2x and 4x |
| Live scale change | Port | Drain, sync and recreate targets | Stall and allocation | Keep last working scale | Change with pending writes and lose the device during restart |
| Finer filtering above 1x | Port | Fractional texel weights | Shader arithmetic | PSP sixteenths at 1x | Repeat `exact-modes` including the colour test |
| Smooth vertex colour above 1x | Port | Keep fractions through texture combine | Shader precision | Cut to whole steps at 1x | Repeat `colour-modes` with colour doubling |
| Scaled render targets as textures | Port | Compatible target texture or snapshot | Resident images and copies | Sync and decode at 1x | Check detail, offsets and depth alias in `rtt-scale` and related cells |
| Texture filtering (`af`) | Port | Anisotropic filtering extension and measured limit | Extra samples | Clamp to supported level or use game filter | Minify a tilted surface and leave through-mode pixels alone |
| Crisp system text (`text`) | Port | Window font pass | Glyph draws | Original keyboard | Check keyboard at two sizes and unchanged capture |
| Speed readout (`readout`) | Port | Flip, VBLANK and fence counters plus overlay | Timing and text | No readout | Separate low FPS from slow guest time and measured GPU waits |
| Game badge (`notice`) | Port | Timed window overlay | Text at launch | No badge | Check tier, expiry and absence from capture |
| Widescreen Fill (`wide`) | Port | Compose software or GPU side images | Extra draws and buffers | Centre picture only | Check side geometry, centred HUD and identical VRAM |
| Widescreen shape (`wideshape`) | Port | Size wings for window or fixed ratio | Wider images | Adaptive with Fill | Resize and check 16:9, 21:9 and 32:9 crops |
| Smooth motion (`smooth`) | Vulkan | Compute, history, depth and HUD mask | Motion search and extra presents | Real frames only | Check x2 on motion and cuts, with no extra guest flips |
| Clean pitched sound (`sas`) | Shared | SAS sinc resampler | CPU filter taps | Stock resampling | Compare pitched voice samples in guest RAM |
| Finer patches (`tess`) | Shared | GE subdivision and vertex space | More triangles | Guest divisions | Compare patch edges, triangle count and GE clocks |
| Stick dead zone (`stick`) | Shared | Live analogue samples | Remap per sample | Raw stick | Check rest, first movement, limits and unchanged latch time |
| Automatic loads (`load` auto) | Shared | Disc and silence detector, paced clock | Faster guest work | Normal pacing | Start on an eligible load and stop on sound |
| Short waits (`load` fast) | Shared | Verified title wait sites | Site checks | Stock waits | Compare declared and unrelated VBLANK waits |
| Wider culling (`cull`) | Shared | Verified matrix hook and Fill | Track matrix uses | Stock culling | Check side objects and matrix reuse with Fill on and off |
| 32-bit depth (`depth`) | Vulkan | Renderable, transferable float depth and tested bias | Twice the D16 storage | D16 | Check ties, write masks and guest D16 conversion in `host-depth` |
| Full 32-bit colour (`twin`) | Port | Separate colour and depth, mirrored writes | Second draw and surfaces | Show guest target | Check packed colour through feedback and exact guest readback |
| Supersampling (`ssaa`) | Port | Larger display twin and box resolve | 4 or 16 samples per pixel | Lower factor or off | Compare edge averages and unchanged guest pixels at both factors |
| Unclipped sound (`peak`) | Shared | Wide mix and true-peak limiter | Buffer and filter | Saturated mix | Overdrive voices and check host peaks and unchanged guest bytes |
| Sharp game text (`glyphs`) | Port | CPU tile rebuild and cache upload | Analysis and tile storage | Original atlas | Rewrite a glyph and reject hard-edged art and 1x |
| Smooth far textures (`mips`) | Port | Upload CPU chain and sample trilinearly | Chain build and storage | Game levels | Check distant single-level texture and untouched game chain |
| Texture pack (`texpack`) | Port | Match, decode and cache replacement | I/O and image memory | Original texture | Check hit, changed palette, wrong title and budget miss |
| Late pad sampling (`pad`) | Shared | Timed 60 FPS package update boundary | Wait within period | Normal update time | Check input on both sides of deadline and update count |
| Soft shadows (`shadow`) | Port | Match declared texture and upload softened copy | CPU filter and cache | Stock alpha | Check declared edge and an undeclared lookalike |
| Texture scaling (`texscale`) | Port | xBRZ worker and upload budget | CPU and larger images | Original until ready | Compare scaled pixels and invalidate on rewrite |
| Smart 2D (`smart2d`) | Port | Detect aligned 1:1 draws and select nearest | Per-draw checks | Game filter | Check a flipped sprite and reject a subpixel drift |
| Smooth lines (`lines`) | Port | Joined triangle strips above 1x | Geometry and coverage | PSP pixel steps | Check sloped joins for double blending and unchanged 1x |
| File patches (`files`) | Shared | Verified disc ranges | Check and merge reads | Original files | Read across both patch edges and check untouched bytes |
| Movie captions (`captions`) | Port | Picture identity, cue tracking and overlay | Matching and text | No cue | Pause, resume and reject ambiguous copies, check clean recording |
| 60 FPS game logic | Shared | Verified timing package and clock | More updates | Stock when off, refuse missing selected package | Replay inputs and compare update counts and elapsed guest time |
| Fast forward | Shared | Scheduler and hotkey input | More work per second | Paced clock | Hold and release at each speed and check online lockout |
| Sharper enlarging (FSR 1) | Vulkan | Compute and intermediate image | Upscale and sharpen passes | Normal scaling | Compare window edges and unchanged source capture |
| Sharper movies (FSR 1) | Vulkan | Movie detection and FSR 1 | Extra passes at output size | Normal presentation | Check CPU and GE movie frames and reject a partial match |
| Sharper movies (Anime4K) | Vulkan | Compute and temporary images | 2x passes then FSR 1 if needed | Normal presentation | Compare 2x stages and output at a separate recording size |
| Low latency | Vulkan | Present IDs and nonblocking display completion queries | Poll queue per frame | Normal present order | Drain a persistent FIFO delay and leave transient stalls alone |
| Picture controls | Port | Integer arithmetic over a copy of the shown picture | One pass, four with Glow | Show the game's own colours | Compare a ramp with `picture_controls.h` byte for byte and check a clean capture and recording |
| HDR output | Vulkan | HDR10 surface and PQ conversion | Final full-frame pass | SDR | Measure black and selected white including UI, check SDR recording |
| Window scaling | Port | Upload filter exists, sharp scaling needs an intermediate | Blit or two passes | Direct fit | Compare integer, sharp and bilinear corners on both APIs |
| VSync | Port | Selectable swap interval | Possible queue delay | Report actual interval | Toggle and measure swaps without blocking guest progress |
| Fullscreen | Port | SDL window mode switch | Resize buffers | Windowed | Toggle twice and check aspect and input |
| Frame pacing | Shared | Monotonic clock and nonblocking present | Per-frame scheduling | Native cap | Change cap and check first slot and guest ticks |
| GPU transform and lighting | Vulkan | Preserve float subnormals and operation order | Vertex shader and buffers | CPU transform | Compare clipping and near-zero inputs against `ge.c` |
| Pause menu and dialogs | Port | Window UI pass and input | Overlay draws | Require working UI before play | Navigate, dismiss and resume without leaking presses |
| Render notice | Port | Dismissible overlay in every mode | Text draw | Name fallback in log | Force software, dismiss and check capture stays clean |
| Performance HUD | Port | Timing counters and overlay | Sampling and draws | Omit missing metrics | Check unavailable queue timing and overlay bounds |
| Frame capture | Port | Source readback with correct pitch | Copy and possible stall | Report failure | Compare exact CPU and GPU bytes before overlays |
| Video recording | Port | Ordered readback at recording size | Transfers and encoding | Report failure | Check frame order, scaling and exclusion of captions |

Window controls and diagnostics also serve Authentic. The render notice is independent
of the game badge. `tier` labels the run. Presets and Performance mode
select settings before rendering. No build offers `smooth=match`.

### Collision and admission boundaries

Keep R0, R1 and the R2 extraction slices independently reviewable from fresh `origin/main`.
Check open pull requests by exact files and hunks before scheduling each move. Display/replay
and presenter work can collide with state save/resume, pause, utility UI, application identity
and capture/replay changes. GE classification and coherency slices can collide with raster,
readback and validation changes. Wait for the affected hunk to settle or select a disjoint
slice. Recompute the source inventory and before/after control from the actual base after a
collision settles. Preserve existing Make/CMake and software-only linking. New implementation
or documentation paths use the repository's maintainer admission process. Keep implementation
source project-authored and derived evidence in local ignored storage.

### Evidence and acceptance

| Check | Required evidence |
| --- | --- |
| Vulkan seam parity | On an unchanged base and the candidate use the same host, SDL build, device/ICD, settings and synthetic inputs. Run `gpu-coherence-selftest`, `gpu-capture-selftest`, `gpu-texscale-selftest`, `ge-first-bad-draw-selftest` and display smoke. Record per-leg outcomes and compare deterministic P6 RGB bytes or hashes with dimensions and row order. Include unchanged replay colour/depth, present source, and snapshot/VRAM view cases where touched. Compare each host to itself. |
| Scope of capture goldens | Vulkan capture selftest compares CPU/GPU source images byte for byte, including pitch/format, at 480×272 and 960×544. It captures the original source, so the new presenter needs a final host-framebuffer test too. Display-smoke's logged generated image SHA identifies the guest image. The separate offscreen frame check compares exact synthetic RGB pixels and the VRAM sidecar. These three observations have different boundaries. |
| Portable raster | Reset guest state between software and backend runs. Check list completion, sync and the draw path. At 1x, `coherence_run_psp_raster` in `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc` checks `ge.c` against all 189 PSP-GE-RASTER-001 digests. Vulkan must draw all 189 with no software GE fallback. All must match exactly. At 2x through 4x the same case checks 172 windows after guest readback. Reuse the fixtures and qualify each new backend's own limits. |
| Guest coherence and depth | Exercise hardware → software → hardware on the same surfaces. Check colour and D16 bytes, changed ZBP/stride, partial CPU store, aliased read, delayed readback and failed handoff. Keep Vulkan's resource faults and slot/barrier assertions. Prove a missing destination snapshot, stale commit, skipped depth handover and swapped packed depth bytes fail their intended cells. |
| Final present and new GL routes | Check actual GL profile, renderer and pixel results in the test process. Mutants should independently fail row orientation, winding, host dithering/guest quantization, clip-depth mapping, top-left scale sampling, logic operation and precision admission. A desktop context run proves the desktop route. ES requires its own draw, read and present. Physical qualification of the fixed-function target requires its own run and measurements. |

The Vulkan GPU job uses explicit lavapipe selection, Xvfb/X11 and the Khronos validation layer.
It checks interlock availability and rejects skipped destination-read mutant kills. Read
the coherence skip inventory as well as Make's exit result. Some optional legs log a skip
with exit zero. Capture and a missing default Vulkan test device fail the raw Make recipe.
The status wrapper classifies binary exit 77 as SKIP, but covers only default coherence and
the capture legs. First-bad-draw defaults to a nonzero device skip when run separately and
accepts it under the aggregate. Hosted texture scaling checks also reject its logged skips.
See the `gpu-coherence-selftest`, `gpu-capture-selftest`, `gpu-texscale-selftest`,
`ge-first-bad-draw-selftest` and `gpu-selftest-status` targets in `mk/selftests.mk`, and the
`gpu` part of the hosted job in `.github/workflows/ci.yml` (the steps that select the lavapipe
ICD and run the GPU capture, coherence and texture scaling selftests).

The Windows and Linux SDK probes, run on SDL 3.4.20 (the pin on both hosts when they ran),
established hidden Vulkan, desktop GL and GLES context creation on the development hosts. They
establish context feasibility. The Linux pin has since moved to SDL 3.4.22
([#3531](https://github.com/Jstar269/nakagawa-recomp/pull/3531)) and the Windows MSYS2 pin
has moved to 3.4.22-1. The recorded probe results apply to 3.4.20.
The local Vulkan control is revision-bound. Compare each seam candidate with its own unchanged base.
A context, host-suite pass or emulator frame does not establish another backend's raster
correctness, physical performance, or hosted acceptance.

[es-spec]: https://registry.khronos.org/OpenGL/specs/es/3.0/es_spec_3.0.pdf
[glsl-spec]: https://registry.khronos.org/OpenGL/specs/es/3.0/GLSL_ES_Specification_3.00.pdf
[fetch-spec]: https://registry.khronos.org/OpenGL/extensions/EXT/EXT_shader_framebuffer_fetch.txt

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
   - Validated on Windows 11 with MinGW GCC 16.1.0 (`-Wall -Wextra -Werror` zero warnings) when
     this was added ([#168](https://github.com/Jstar269/nakagawa-recomp/pull/168)). The pinned
     toolchain is now GCC 16.2.0-7 (`assets/prereq_manifest.json`); this line is a record of that
     run, not of the current pin.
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

Six modules compile `src/core/nk_platform_posix.c` with the host C compiler on a non-Windows
host: `test_native_host_backends`, `test_iso_parity`, `test_second_title_ingest`,
`test_nk_core`, `test_title_manifest_parity` and `test_app_identity` (its per-user folder
harness). `test_android_build` checks that the Android plan lists the backend, without
compiling it here. These are the ones to run:

```bash
cd tools && python3 -m unittest test_native_host_backends test_iso_parity test_second_title_ingest \
    test_nk_core test_title_manifest_parity test_app_identity
```

On this host WSL reproduces the runner closely (Ubuntu 24.04, gcc 13.3.0):

```bash
wsl.exe -e bash -lc 'cd "$(wslpath "<workspace-root>/worktrees/<worktree>")/tools" && python3 -m unittest test_native_host_backends test_iso_parity test_second_title_ingest test_nk_core test_title_manifest_parity test_app_identity'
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

On macOS a source file that defines `_POSIX_C_SOURCE` or `_XOPEN_SOURCE` also needs
`_DARWIN_C_SOURCE`, which gives back `MAP_ANONYMOUS`, `pthread_get_stackaddr_np` and the other
Darwin declarations those two hide. CMake defines it for every file of an Apple build.

## Definition of support

A platform is not supported until a clean build, synthetic tests, bounded runtime smoke test,
input, audio, persistent savedata, and visually inspected frames all pass on that platform.
