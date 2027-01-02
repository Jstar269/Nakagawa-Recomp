# Code tour: from a disc image to a frame on screen

This page follows one game through Nakagawa Recomp, from the disc image a user adds in the player
to the first frame the game draws. Each step names the file and the function to open, so you can
read along. [`ARCHITECTURE.md`](ARCHITECTURE.md) explains the design and the reasons behind it;
this page is the route through the code. When the two disagree with the source, the source wins.

Function names are the quickest way in: search for them. Line numbers are left out on purpose,
because they change with every pull request.

## The pieces

| Folder | Language | What it is |
| --- | --- | --- |
| `src/player/` | C, SDL3 | The launcher: library, title screens, settings, building and starting games. |
| `src/ui/`, `src/player/ui/` | C | The launcher's newer UI toolkit and the screens built with it. |
| `src/core/` | C | Code the player and the tools share: reading disc images, decryption, title manifests, starting a game. |
| `tools/` | Python | Analysis and code generation, the `nk_cli.py` command line, and the test suite (`tools/test_*.py`). |
| `src/rt/` | C | The runtime: everything linked into each built game, standing in for the PSP's system software and hardware. |
| `src/ref/` | C++ | The [reference interpreter](ARCHITECTURE.md#srcref--reference-interpreter). |
| `src/platform/` | C | Code that only one platform needs. So far that is `n3ds`, for the [New Nintendo 3DS](PLATFORMS.md#support-tiers). |
| `src/psp_companion/` | C | Nakagawa Font Copy, a small program that runs on a PSP. |
| `android/` | Java, Gradle | The Android app ([how to build it](ANDROID_DEVELOPMENT.md)). |
| `tests/native/`, `tests/fuzzers/` | C | The native self-tests and their shared helpers, built only by test targets such as `native-core-tests`, and the fuzz targets. |
| `Makefile`, `mk/` | GNU Make | The build. The top-level `Makefile` includes one `mk/*.mk` file per concern, for example `mk/runtime_sources.mk` (what goes into a game's executable) and `mk/selftests.mk` (the native self-tests). |
| `build/` | generated | Generated C and objects. Never committed, never edited by hand. |

Some of these files can be used without the rest of the player or runtime:
[Host-neutral parts and their seams](ARCHITECTURE.md#host-neutral-parts-and-their-seams) lists them.

## 1. The user adds a disc

The player starts in `main()` in `src/player/main.c`, which reads as four stages: start-up
(`player_run_init()`, which loads the user's library and settings through `player_app_init` and
friends in `src/player/player_state.c`), the window (`player_open_window()`), one pass of the event
loop per frame (`player_frame_events()`, `player_frame_render()` and their neighbours) and
`player_shutdown()`. The screens are drawn by the newer UI in `src/player/ui/`
(`player_ui_nk_render`), one file per screen: `scr_library.c`, `scr_title.c`, `scr_settings.c` and
so on, with `ui_router.c` deciding which one is showing. It draws every view; there is no other
renderer.
The code in `main.c` under `NK_PLAYER_UI_REGRESSION_TEST` is for the UI regression tests only; their
scripted-event harness is `src/player/player_ui_test.c`, which only the UI-test player build links.

When the user picks a disc image, the player inspects it with `src/core/nk_iso.c`:
`nk_iso_inspect()` reads `PARAM.SFO` for the disc ID and title, and
`nk_iso_classify_executable()` works out whether the game's `EBOOT.BIN` is a plain MIPS ELF or
encrypted. A compressed image (`.cso`, `.zso`, `.chd`) is first expanded once into a plain `.iso` in
the per-title folder by `nk_disc_import()` in `src/core/nk_disc_expand.c`, and that `.iso` is what
gets inspected.

## 2. Staging and decryption

Staging copies what the game needs from the disc into the user's private per-title folder. The
player runs it on a worker thread (`start_staging_job()` in `main.c`), which calls
`player_stage_title()` in `src/player/setup_staging.c`; that copies the files with
`nk_iso_extract_game()` from `nk_iso.c`. The disc image is untrusted input, so every size, offset and file name read from it
is checked before use.

Most retail games ship an encrypted executable. The player decrypts it locally, from the user's
own disc, the way PPSSPP does. The launcher's disc worker checks the program and modules when
you add a disc, choose program files, select **Check again** or start a build. A queued build
uses the same check once. Cancel leaves the window open and discards the worker's answer.
The worker checks the title
(`player_build_compatibility_preflight_for_game()` in `src/player/player_state.c`); for an
encrypted `EBOOT.BIN` that check calls `player_decrypt_disc_eboot()`, which, through
`player_decrypt_disc_file()`, hands the image and the file's path to
`nk_container_decrypt_disc_member_file()` in `src/core/nk_psp_container.c`; the boundary reads the
file out of the image itself and decrypts it with the other `src/core/nk_psp_*.c` files. The same code is also a command-line program, `nk_decrypt`
(`src/core/nk_decrypt_main.c`). The firmware refusal (by tag, by form and, in a disc image, by path) runs before any decryption step,
and decrypted output never leaves the user's machine.

The Experimental **Get fonts from a game disc** action and `nk_decrypt psar-fonts` call
`nk_psp_import_fonts()` in `src/core/nk_psp_psar_fonts.c` ([#4314](https://github.com/Jstar269/nakagawa-recomp/issues/4314)).
This separate reader walks the updater's descriptions, finds the fonts by path or through the updater's file list,
skips unrelated payloads by size, and passes the validated PGFs through `nk_font_import_folder()` in staging. The
game reads the published cache through `src/rt/flash0_font.c`. [Your own firmware](SETUP.md#your-own-firmware) lists the limits.

## 3. Building the runtime package

Each game becomes its own native program, called its runtime package. When the user presses
BUILD GAME, `src/player/package_builder.c` finds Python and the build tools and runs
`tools/nk_cli.py build-package <disc id>` (`cmd_build_package()`), then shows the JSON progress
lines that command prints as stages and a progress bar. A package that is still valid for the
same inputs is reused, not rebuilt.

`_build_package()` in `nk_cli.py` runs the build as named stages, in order: `_package_preflight`,
`_package_extract`, `_package_identity`, `_package_cache_check`, `_package_codegen`,
`_package_compile`, `_package_validate` and `_package_promote`. The codegen stage hands the
title's manifest to `tools/title_codegen_plan.py`, which plans the build and then runs the two
steps below.

## 4. Finding the functions: `tools/analyze.py`

A PSP executable has no reliable list of its functions, so `analyze()` in `tools/analyze.py`
finds them: it starts from the entry point and the module's exports, follows every direct call it
can reach, and adds pointers into code it finds in constructor tables and data. The result is a
set of function start addresses and the executable spans each one owns. Those spans matter later:
only code inside an analyzer-owned span may ever run.

## 5. Translating MIPS to C: `tools/codegen.py`

`main()` in `tools/codegen.py` turns every function the analyzer found into a C function;
`_translate()` does the work in order (the options, the images, the emitted functions, then the
files).
`emit_function()` walks the function's instructions and `effect()` (with `vfpu_effect()` and
`fpu_effect()` for the coprocessors) gives the C for each one: a register write such as
`s->r[2] = ...`, a guarded memory access, or a call into the runtime. A branch becomes a `goto`
to a label in the same C function. A direct call (`jal`) to another translated function becomes
a plain C call to it. A call or jump whose target is only known at run time (`jalr`, `jr`), or
whose target was not translated, goes through the runtime's dispatch instead.

The output is split into several `build/<game>/<game>_recomp_<n>.c` files, plus
`sr_register_all()`, which registers every translated function at start-up. A package build cuts
the files at a budget of generated C (`CHUNK_TARGET_BYTES`, 4,000,000 bytes) with at most
`FUNCS_PER_CHUNK` functions (2000) in each; a plain `make` sets no byte budget and cuts by function
count alone. The default output must stay byte-identical when an opt-in flag such as `--lle-cpu`
is off.

`title_codegen_plan.py` then compiles the generated C together with the runtime in `src/rt/`
using `make`. The result is the game's executable.

## 6. Starting the game

When the user presses PLAY, the player starts the game on another worker thread
(`player_launch_job_start()` in `main.c`). `src/core/nk_launch.c` checks the staged executable
and the runtime package once more, then `nk_launch_start()` starts the game as a separate process,
normally with `--gui` (`nk_platform_spawn_process()` in `src/core/nk_platform_win32.c` or
`nk_platform_posix.c`). The player keeps running and follows the process with
`nk_launch_is_running()` until it exits.

## 7. Boot, inside the game's process

The game's `main()` is in `src/rt/driver.c`. It loads the program into guest memory
(`sr_mem_init()` and `sr_load_segment()` in `src/rt/recomp.c`), calls `sr_register_all()` so the
runtime knows every translated function, and checks there is one at the entry point. Then
`gui_init()` in `src/rt/gui.c` opens the window and picks the presenter (SDL3 with Vulkan by
default), and `sched_run()` in `src/rt/sched.c` starts the game's first thread at the entry point.

All guest state lives in one `CpuState` (`src/rt/recomp.h`): the 32 registers (MIPS `$ra` is
`r[31]`), the FPU and VFPU registers, and the transfer state. Its layout is a versioned ABI
(`SR_CPUSTATE_ABI_VERSION`); [`ARCHITECTURE.md`](ARCHITECTURE.md#cpustate-abi) describes it.

## 8. Running guest code

A translated function runs as ordinary C and calls other translated functions directly. When the
target is only known at run time, it goes through the dispatch functions in `src/rt/recomp.c`:
`dispatch()`, `dispatch_call()` and `dispatch_tail_step()`. They look the target address up with
`sr_lookup()` and call the translated function.

If the target is valid code that was not translated, the interpreter floor in
`src/rt/guest_interp.c` runs it, but only inside a span the analyzer owns. Anything else (an
address outside every span, an instruction form the interpreter does not support) stops the run
with a named error instead of guessing. [AGENTS.md section 7](../AGENTS.md#7-current-execution-contract)
is the exact contract.

## 9. Threads: `src/rt/sched.c`

PSP games run several threads at once. The scheduler runs each guest thread on its own coroutine
(`src/rt/sr_coro.c`: Win32 fibers on Windows, `ucontext` on Linux, and its own small assembly switch on Android, macOS and the New 3DS) and switches between them: the
highest-priority ready thread runs, and threads of equal priority run in the order they became
ready, as recorded on a PSP. Translated code calls `SR_YIELD` at function entries and loop
back-edges. The interpreter does the same at a taken backward jump. These checks let timers
and VBLANK run even in a startup loop. A stronger thread can interrupt the runner, which
resumes before its equals. A wait, an explicit rotation or a priority change can give an
equal thread its turn. Using up a time slice alone cannot.

## 10. System calls: `src/rt/hle.c` and the subsystem files

A game calls the PSP's system libraries through import stubs. Code generation turns each stub
into a call to `sr_syscall()` with the function's NID, the number that identifies it.
`sr_syscall()` at the end of `src/rt/hle.c` finds the NID's handler (`hle_find()`) and calls it.
Handlers read 32-bit integer and pointer arguments 1-4 from `$a0`-`$a3` and 5-8 from `$t0`-`$t3`
(a 64-bit argument takes an aligned register pair, a float argument `$f12` onward), and return an
integer result in `$v0` (`$v1` holds the high word of a 64-bit result, `$f0` a floating-point
result). Each handler is registered by name with `sr_hle_register()`, for example
`sr_hle_register(0x289d82fe, "sceDisplaySetFrameBuf", h_DisplaySetFrameBuf)`.

The handlers live in one file per subsystem, `src/rt/hle_<subsystem>.c` (`hle_display.c`,
`hle_io.c`, `hle_kernel_thread.c` and so on; `tools/hle_registry_meta.py` says which subsystem owns
each registered function, by name prefix). Each file registers its own NIDs, and `sr_hle_init()` in
`hle.c` calls those registrations in a fixed order. `hle.c` keeps the handler table, the kernel
object UIDs and the user-memory allocator, the code two or more subsystems share, and the dispatch;
`hle_internal.h` is the files' private header. `python tools/hle_sources.py --defining-file
h_DisplaySetFrameBuf` names the file that defines a handler. An unknown NID is never answered with a
made-up value: it is reported by name and the run stops.

## 11. Drawing: `src/rt/ge.c`

The PSP's graphics chip, the GE, reads display lists from memory. The game hands one over with
`sceGeListEnQueue` (`h_GeListEnQueue` in `hle_ge.c`), which calls `ge_run_list()` in `src/rt/ge.c`.
`ge.c` walks the list command by command, keeps the GE's state (matrices, lights, textures,
blending), decodes vertices, transforms and clips them, and hands each finished screen-space
primitive to the Vulkan backend in `src/rt/gpu_sdl3vk/ge_gpu.c` through the `GeGpuHooks` seam
(`gegpu_init()` installs them with `ge_set_gpu_hooks()`). The backend renders into GPU images it
keeps for each PSP framebuffer, so drawing never copies pixels back to guest memory unless
something on the PSP side reads them.

For a draw without texture coordinates or normals, the GE uses the last ones it read, even
across lists. It applies the new draw's texture scale and normal direction. In 3D a shape
wholly past one side of the viewport is dropped. A corner on that plane counts as inside.
Depth uses 16 significant bits at each step from clip Z to the viewport sum. Only the optional
32-bit depth buffer (`depth=32`) keeps the rest.

The display lists in `test_ge_shape_inputs_match_psp_recordings` check #5691 against
[pspautotests](https://github.com/hrydgard/pspautotests/tree/master/tests/gpu). Software corners and
depth use the [measured reciprocal](https://github.com/Jstar269/Nakagawa-Recomp/issues/5832#issuecomment-8194839332).
Vulkan uses the same table for perspective textures at 1x and for corners and mapped depth
when the GPU transforms vertices. Both renderers cut each viewport product to 16 significant bits.
The initial UV and normal before any read, and the order of morphing and reversal for
carried normals, are unmeasured. Older GE captures start with UV (0, 0) and normal (0, 0, 1).

## 12. A frame on screen

When the game shows a finished frame it calls `sceDisplaySetFrameBuf` (`h_DisplaySetFrameBuf`
in `hle_display.c`). The frame is presented at once or at the next vblank (`sr_vblank_tick()`); either
way `display_present_active()` hands it to `gui_present()` in `src/rt/gui.c`. `gui_present()` paces output to the PSP's 59.94 Hz display rate,
or in an Enhanced or Ace run that follows a screen near 60 Hz to that screen's, then asks the
Vulkan backend for the frame: `gegpu_present()` in `ge_gpu.c` finds the GPU image for that
framebuffer and `sdl3vk_present_image_ex()` in `src/rt/gpu_sdl3vk/sdl3vk.c` copies it to the
window's swapchain. A frame the CPU drew directly into memory takes the software path instead:
`gui.c` converts the pixels and `sdl3vk_present_rgba()` shows them.

That is the first frame on screen.

## Where to go next

- [`ARCHITECTURE.md`](ARCHITECTURE.md): the design, the `CpuState` ABI, the build system and the
  execution model in depth.
- [`DEBUGGING.md`](DEBUGGING.md#quick-recipes): find an HLE handler, run one native self-test,
  capture frames.
- [`SETUP.md`](SETUP.md) and [`LINUX_DEVELOPMENT.md`](LINUX_DEVELOPMENT.md): build it yourself.
- [`../CONTRIBUTING.md`](../CONTRIBUTING.md) and [`../AGENTS.md`](../AGENTS.md): how to send a change.
