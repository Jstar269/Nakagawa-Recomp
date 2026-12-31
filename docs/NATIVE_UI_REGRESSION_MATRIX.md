# Native UI Regression Matrix & Capability Disposition

This document is the authoritative disposition of every capability the retired
localhost web dashboard used to provide, and of every diagnostic capability the
product still owes a consumer. It replaces the earlier parallel status tables: one
row per capability, one status vocabulary, one named owner.

The native player is the only UI in this repository. The browser dashboard and its
migration proposals are historical evidence only
([`archive/ui-baseline/README.md`](archive/ui-baseline/README.md)), removed in
[#522](https://github.com/Jstar269/nakagawa-recomp/pull/522).

The portable preparation engine in `tools/nk_core/` remains a standalone
prototype. The first-time setup wizard has a separate native,
standalone ISO/XB staging path: it copies `EBOOT.BIN` and the title's
configured folders under `PSP_GAME/USRDIR`, decodes validated `.xb` members into runtime-compatible
`<archive>.xb.d/` directories, records the
asset/audio/visual/layout census, and promotes the isolated staging tree atomically
into the actionable `PLAYER_VIEW_READY_LIBRARY` state. Anything the staging path
does not do is named as such below rather than implied by it.

## 1. Status vocabulary and the evidence rule

| Status | Meaning |
| :--- | :--- |
| **PASS** | A named repository test exercises the capability on source-owned input. |
| **PARTIAL** | The capability works for the named subset; the cell states exactly what is absent and why. |
| **UNBUILT** | Not implemented. Named as *in the works* with its tracking issue. |
| **DROPPED** | Deliberately retired. Named with the change that removed it. |

A **PASS** or **PARTIAL** row must name a backticked repository path that exists, and a
**PASS** row must name at least one such path that is a test file (`test_*`, a
`*selftest*` source, or a file under `tests/`). An **UNBUILT** or **DROPPED** row must
name a tracking issue. `tools/lint_docs.py` enforces the path, vocabulary and issue
rules and fails closed on a missing or empty table. `tools/test_lint_docs.py` enforces
the PASS test-file rule and the section 2 rules, and it fails on any open font family,
any font claim the shipped player cannot back, and any unmeasured latency threshold in
this document.

**Surface** is `native player`, `headless nk_cli` (`tools/nk_cli.py`, `nk.ps1`), or
`none`. A capability with no surface is not a promise.

<!-- capability-disposition:begin -->

| ID | Capability | Status | Surface | Owning evidence |
| --- | :--- | :---: | :--- | :--- |
| `ISO_INSPECT_WORKS` | ISO9660 PVD and directory parsing from a raw disc image | **PASS** | native player, headless `nk_cli` | `tests/native/test_xb_parser.c`, `tools/test_nk_core.py` (`test_iso_inspection_success`) |
| `ISO_ART_TERMINAL_OUTCOMES` | Each picture is read once per cached disc on a worker: a decoded image is shown, an absent, unreadable or undecodable one keeps the placeholder and is not read again, and destroying the loader waits for a read in flight | **PARTIAL** | native player | `tests/native/test_player_ui_art.c` (`test_art_loads_once_and_falls_back`, `test_art_slots_and_shutdown`), `tests/native/test_player_ui.py` (`test_next_ui_library_card_shows_the_disc_icon_once_read`). No process-level test drives every player exit path through the loader's teardown, and the loader does not retry a failed read while the entry stays cached |
| `LAUNCHER_UI_DEFAULT` | The nk_ui launcher (`src/player/ui/`) is the only launcher: it draws every `PlayerView`, the shipped player has no switch to the old renderer, and a launcher that cannot start (UI fonts missing) gets a message box and exit code 4, never the old renderer | **PASS** | native player | `tests/native/test_player_ui.py` (`test_next_ui_is_the_only_launcher`, `test_every_view_is_drawn_by_the_launcher`, `LegacyRendererSourceTests`, `test_next_ui_mouse_and_keyboard_reach_the_add_card`) |
| `TITLE_ID_DETECTION_WORKS` | `DISC_ID` / `TITLE` from `PARAM.SFO`, matched against the qualified title catalog | **PASS** | native player, headless `nk_cli` | `tools/test_nk_core.py` (`test_title_registry_matching_and_normalization`), `tests/native/test_launch_resolution.c` |
| `PREPARED_FOLDER_VALIDATION_WORKS` | Transactional staging and validation of the game directory | **PASS** | native player | `tests/native/test_xb_parser.c`, `tests/native/test_launch_resolution.c` |
| `MODULE_DECRYPTION` | Built-in decryption of encrypted executables and PRX modules | **PASS** | native player | Restored with built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)): the disc check decrypts EBOOT.BIN and encrypted modules of a UMD image into the title's folder; one it can't decrypt fails closed as `ENCRYPTED_EXECUTABLE` or `ENCRYPTED_MODULE` with a named result; `tools/test_psp_decrypt.py` (`tests/native/test_player_state.c`, `tools/test_iso_parity.py`) |
| `PSP_ISO_ENV_HANDOFF_WORKS` | `PSP_ISO` handed to the runtime by the typed launch session | **PASS** | native player, headless `nk_cli` | `tools/test_nk_core.py` (`test_runtime_launcher_plan_construction`) |
| `RUNTIME_PROCESS_STARTS` | Host launcher spawns the runtime binary and the library exposes `PLAY` (`PLAY NOW` in the headless log) or `RUNTIME REQUIRED` | **PASS** | native player, headless `nk_cli` | `tools/test_player_package_route.py` |
| `VULKAN_WINDOW_STARTS` | SDL3 window and Vulkan swapchain | **PARTIAL** | native player, native runtime | `tools/test_production_smoke.py` pins the offscreen host-sink route. `tools/test_player_package_route.py` (`test_built_package_presents_in_a_shown_window_on_a_desktop_of_its_own`) shows a built package in a real window on Windows and checks the presented pictures pixel for pixel: in the hosted Windows gate that window is the GDI fallback, because the machines have no Vulkan driver, and in the nightly, not required `windows_vulkan` job it must be the Vulkan one, on the software driver lavapipe. That job ran for the first time on 28 December 2026 and passed. No CI result covers a real graphics card, or the launcher starting that window on a person's own desktop (the developer display gate `mingw32-make display-smoke-player`) |
| `SAVES_PATH_VALID` | An explicit writable `SR_MEMSTICK` wins. Package launches otherwise use the [shared Memory Stick](RUNTIME_PACKAGING_ARCHITECTURE.md#per-user-state-writable). Other launches can fall back to the per-disc save folder | **PASS** | native player | `tests/native/test_launch_resolution.c`, run on Windows and Linux |
| `CONFIG_PERSISTENCE_VALID` | Settings serialize and deserialize without schema degradation | **PASS** | native player | `tests/native/test_player_state.c` |
| `LOGS_WRITTEN` | Per-title package-build log and progress journal | **PARTIAL** | native player | `tests/native/test_package_builder.c`, `tools/test_nk_cli_progress.py`. There is no general player log: the earlier `logs/native_player.log` never existed in source |
| `NO_C_NK_RUNTIME_DEPENDENCY_IN_PLAYER_PACKAGE` | No hardcoded workspace paths; relative and platform paths only | **PASS** | native player | `tools/test_workspace_paths.py` |
| `PLAYER_LANDING_CARD` | Library card and title page for the selected game, with Game build status | **PASS** | native player | `tests/native/test_player_ui.py` (`test_next_ui_title_detail_and_mapping_follow_the_chosen_title`, `test_title_page_queues_a_version_while_another_one_builds`) |
| `GRAPHICS_SETTINGS` | Resolution scale, game-frame scaling (sharp, integer or bilinear, [#1129](https://github.com/Jstar269/nakagawa-recomp/issues/1129)), frame cap, fullscreen, VSync and volume, persisted to `settings.json` | **PARTIAL** | native player | `tests/native/test_player_state.c`. No MSAA, aspect-ratio or CRT-shader control exists; the runtime presents `VK_SAMPLE_COUNT_1_BIT` with no user-facing toggle |
| `CONTROLLER_CALIBRATION` | Button mapping, deadzone and trigger calibration, live input monitor, guided resting/extreme wizard | **PASS** | native player | `tests/native/test_input_settings.c`, `tests/native/test_input_profile.c` ([#357](https://github.com/Jstar269/nakagawa-recomp/issues/357)) |
| `HOST_PREFLIGHT_DOCTOR` | Host, toolchain, private-input and publication-contract preflight | **PASS** | headless `nk_cli` (`nk.ps1 Doctor`) | `tools/test_hst_doctor.py`, `docs/WORKSPACE_DOCTOR.md` |
| `DISC_PREFLIGHT_CHECKS` | Per-disc compatibility checks surfaced in the wizard and library card | **PASS** | native player | `tests/native/test_player_state.c` |
| `STAGING_PROGRESS` | Bounded copy/unpack counts and percentages during staging | **PASS** | native player | `tests/native/test_player_state.c` (asserts the recorded percent and file count) |
| `BUILD_PIPELINE_UI` | `BUILD GAME` / `REBUILD GAME` with live stage progress, recent output, elapsed time and cancel | **PASS** | native player, headless `nk_cli` | `tests/native/test_package_builder.c`, `tools/test_nk_cli_progress.py` |
| `PACKAGE_CHECK_FAILURE_RECOVERY` | Worker-start failure shows "The build couldn't be checked."; `CHECK BUILD AGAIN` and bounded background backoff can recover without losing a completed build's prepared state | **PASS** | native player | `tests/native/test_player_ui.py` |
| `ERROR_RECOVERY_UI` | Structured error card with a stable code and a recovery action | **PASS** | native player | `tests/native/test_player_state.c` |
| `MOVED_ISO_RECOVERY` | Fail-closed moved/missing disc detection with fallback lookup | **PASS** | native player, headless `nk_cli` | `tools/test_nk_core.py` |
| `COMMERCIAL_TITLE_COMPATIBILITY` | Any disc other than the source-owned fixtures | **PARTIAL** | native player, headless `nk_cli` | `tools/test_player_package_route.py` drives the whole consumer route on the source-owned display guest. A maintainer-held disc has reached its title menu ([#487](https://github.com/Jstar269/nakagawa-recomp/pull/487), [#358](https://github.com/Jstar269/nakagawa-recomp/issues/358)); that evidence needs private inputs, so no CI result and no consumer-run gate reproduces it |
| `LIVE_FRAME_OVERLAY` | F3 / `SR_HUD=1` in-game overlay: game FPS (new frames), VBlanks per frame, presents per second, VBlank rate, audio active status | **PASS** | native runtime | `tools/test_profile_zero_e2e.py` and `tools/test_player_package_route.py` check the telemetry. `profiler-selftest` checks the new-frame count. `gpu-capture-selftest` checks the F3 cycle, the two HUDs at a 16-pixel inset, the unchanged game capture and the [whole window](#developer-pages). |
| `IN_GAME_PAUSE` | `Esc`, `F1`, Guide or a lost controller opens the menu and pauses the guest except in Online play or Local play rooms; the overlay holds all input and a button held across resume is not a fresh press | **PARTIAL** | native runtime | `tests/native/sched_selftest.c` (`mingw32-make sched-selftest`), `tests/native/test_input_profile.c`, and the pause input and overlay cases in `mingw32-make gpu-capture-selftest`. The overlay's pages ([#1159](https://github.com/Jstar269/nakagawa-recomp/issues/1159)): `mingw32-make nk-ui-overlay-screens-selftest` (flow, focus, fit, `tests/fixtures/nk_ui/overlay.golden`, the controls description) and `mingw32-make nk-ui-overlay-host-selftest` (the runtime host on SDL3_ttf and real key events; SKIP without SDL3_ttf). A running source-owned guest paused by the pause script, with the menu drawn, and resumed: `test_gu_cube_runtime_smoke` in `tools/test_homebrew_corpus.py` (Linux with PSPDEV and Vulkan; SKIP otherwise). Not covered: a real title paused with the pages up, which needs a private route |
| `PERF_HOT_BLOCK_COUNTERS` | Per-PC call, block and duration counts from the AOT profiler, dumped at exit under `SR_PROFILE=1` | **PASS** | native runtime | `tests/native/profiler_selftest.c` (`mingw32-make profiler-selftest`) |
| `PERF_PROFILE_VIEW` | Live view of the `nakagawa-perf-v1` counters in developer mode: F3's profile HUD (frame, guest/host split, AOT/interpreter residency and transitions, scheduler residency, GE CPU, Vulkan submit/wait/pipeline/readback, audio underruns, the hottest transition PC, one bar per second) and the pause menu's Profile page, which adds the hottest blocks under `SR_PROFILE=1` and the picture-change counts under `SR_CONTENT_CADENCE=1` | **PARTIAL** | native runtime | `mingw32-make profiler-selftest` (the history ring, the row formatter, the top transition PCs, the hottest blocks and the content counts), `mingw32-make gui-present-selftest` (the page's model, `gui_pause_describe_profile` in `src/rt/gui.c`), `mingw32-make nk-ui-overlay-screens-selftest` (the page, its developer-mode gate and `tests/fixtures/nk_ui/overlay.golden`), `mingw32-make gpu-capture-selftest` (F3 and the composed window). See [CPU cost and the pending game check](#developer-pages). |
| `FRAMEBUFFER_SNAPSHOTS` | `SR_FBSNAP` PPM framebuffer captures with diffing and PNG conversion | **PASS** | native runtime | Capture: `tests/native/fbcap_selftest.c` (`mingw32-make fbcap-selftest`: exact P6 bytes from a synthetic frame on both presenter paths, and the `SR_FBSNAP` cadence policy) and `tools/test_frame_capture_check.py`. Diffing: `tools/test_ppmdiff_coverage.py` covers `tools/ppmdiff.py`. PNG conversion: `tools/test_pngcmp.py` covers `tools/ppm2png.py` and `tools/pngcmp.py` on synthetic images. See `docs/DEBUGGING.md` |
| `VRAM_VIEWER` | Developer mode's VRAM viewer on the pause menu: the display and draw framebuffers, the depth buffer and the bound texture, or any window of the 2 MiB by address, stride and format (5650, 5551, 4444, 8888, DEPTH16), read-only | **PARTIAL** | native runtime | `mingw32-make ge-cpu-profile-validate-selftest` (the surface and bound-texture decoders, nothing written; which buffer, stride, size and format each source names, `ge_vram_view_sources`, and the page's opaque, sized decode, `ge_vram_view_decode`, the two functions `gui.c`'s page calls; and for `SR_VRAMDUMP` captures, each capture's VBLANK and sources as at its present, `ge_vram_capture_info`, and its decode from the image file it wrote rather than from VRAM now, with a changed or removed file, a window outside the image and a swizzled or palette texture refused, `ge_vram_capture_decode`), `mingw32-make nk-ui-overlay-screens-selftest` (window clamping and stepping, the page's flow, the Capture row that steps between captures and VRAM now on each capture's own sources, its developer-mode gate, `tests/fixtures/nk_ui/overlay.golden`), `mingw32-make vram-view-identity-selftest` (on the Vulkan backend, those two functions, run at a paused VBLANK with the arguments the page passes on every source it offers and a stepped window, name the expected surfaces, show GPU-resident targets and held CPU stores, and leave later presented frames, guest VRAM and RAM and the GE state as a run without them). Timing is not in that digest: the page decodes only inside the pause host's frame callback (`gui_pause_frame`), and `mingw32-make sched-selftest` shows that host time spent in that callback leaves guest system time and the VBLANK count as they were (pause cases S1 and S2, 10 seconds) and keeps the VBLANK phase (S3, 100 ms). `mingw32-make gui-present-selftest` runs `gui.c`'s own `gui_pause_describe_vram` and `gui_pause_decode_vram` (`src/rt/gui.c`) on stubs of those functions: every source and capture field reaches the page's model, the page's window reaches the live or the capture decoder unchanged, and a refusal clears the picture and says why. See [the composed window test and the pending game check](#developer-pages). |
| `VRAM_CAPTURE_EXPORT` | Present-aligned capture of guest VRAM and GE state (`SR_VRAMDUMP`), exported as linear, swizzled, CLUT, DXT and depth PNGs | **PASS** | native runtime, headless `nk_cli` | `tests/fixtures/display_smoke/generate.py` (`mingw32-make display-smoke-run`: decoded-pixel parity and capture-on/off frame identity), `tools/test_nk_cli_progress.py` (`NkCliVramTests`), `docs/DEBUGGING.md` |
| `FUNCTION_AND_CHUNK_CENSUS` | MIPS function count, generated chunk table and executable-span scope reports | **PARTIAL** | none | `tools/test_analyzer_span_scope.py` (span scope and chunk generation). No named test asserts the MIPS function count or the number of chunks, and no `nk_cli` subcommand exposes a census |
| `SPAN_INSPECTOR_VIEW` | Interactive executable-span or chunk viewer | **DROPPED** | none | Nobody asked for it. Decided when [#314](https://github.com/Jstar269/nakagawa-recomp/issues/314) was finished |
| `LOCALHOST_DASHBOARD` | The browser dashboard itself: live local server, browser-sandboxed ISO drop, disjoint second window, all eight screens | **DROPPED** | none | Removed in [#522](https://github.com/Jstar269/nakagawa-recomp/pull/522); this table is its replacement inventory |

<!-- capability-disposition:end -->

Notes on what the table deliberately does not claim:

- The old renderer and its `--ui=legacy` tests were removed in #2071. Most of
  its tests moved to the next UI or were removed in favour of the next-UI test
  that covers it. Two behaviours have no next-UI counterpart, because the
  launcher does not have them: the bitmap-font fallback (without SDL3_ttf the
  player exits with code 4) and art that appears when a disc is mounted late
  (the art loader keeps a failed result until eviction). The game-found card, Settings, the controller settings screen and the
  developer log are next-UI screens
  (`test_next_ui_game_found_cards_use_plain_words_and_offer_add_honestly`,
  `test_next_ui_settings_changes_are_saved_and_done_returns`,
  `test_next_ui_controller_rebind_calibrate_save_and_back`,
  `test_next_ui_developer_log_buttons`).

- Every automated row runs on source-owned input: the `display-smoke-v1`,
  `profile-zero` or synthetic fixture guests, or a synthetic ISO/XB tree. No row
  asserts commercial-title behaviour, PSP hardware timing, or audio playback.
- `COMMERCIAL_TITLE_COMPATIBILITY` has a [private Windows run](https://github.com/Jstar269/nakagawa-recomp/issues/2752#issuecomment-7585186953)
  at `8b0799229` for [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) item 2: it imported Hot Shots
  Tennis with `--prepare`, built the package, reached gameplay and found the save on relaunch. The build used an
  installed Vulkan SDK. Public CI has no private disc.
- `PERF_HOT_BLOCK_COUNTERS` proves the counting table, not the readability of its
  text dump; no test parses the `PERF_PROFILE` output.
- `tools/mem_debug.py` is not a VRAM viewer: it is private flagship-only tooling
  ([#368](https://github.com/Jstar269/nakagawa-recomp/issues/368)) that is
  deliberately not advertised as a generic runtime facility.

### Developer pages

`gpu-capture-selftest` reads the swapchain just before presentation
(`src/rt/gpu_sdl3vk/sdl3vk_selftest.inc`). It compares every pixel with the game alone,
with each F3 HUD and with the HUD off again. It opens VRAM and Profile with key events
and checks each card's width and the blend of the page over the game. A smaller canvas
also has to reach all four corners at the right scale. Only this test asks for transfer
source use. A surface without it skips the readback. Without SDL3_ttf headers the test
skips the two pages.

**Profile CPU time per redraw, in microseconds.** Each pair gives the pause menu without
Profile and then the open Profile page. The last column subtracts the two rounded times on the new build.

| Window at 1x | Block table | Before, menu / Profile | After, menu / Profile | Extra |
| --- | --- | ---: | ---: | ---: |
| 480 x 272 | Off | 207 / 241 | 203 / 276 | 73 |
| 480 x 272 | Full | 233 / 808 | 194 / 240 | 46 |
| 960 x 600 | Off | 201 / 357 | 215 / 369 | 154 |
| 960 x 600 | Full | 198 / 969 | 194 / 356 | 162 |

Debian 13 x86-64 VM, Intel Xeon Platinum 8573C, GCC 14.2 `-O2`, SDL 3.4.22 offscreen,
SDL3_ttf 3.2.2 and the project's UI fonts. A local harness pinned to one CPU timed
`gui_pause_describe_profile` on Profile and `nk_overlay_host_draw` plus `SDL_RenderPresent`
on both screens with `CLOCK_THREAD_CPUTIME_ID`. Each menu or page time is the median of seven
500-frame means after 20 warm-up draws per screen, with motion reduced. Both runs kept
counters on, with both transition tables full, picture counts and 60 bars. Full adds
all 131,072 block slots (one entry per aligned PC) and shows all 14 rows.

The first draw still builds the rows. Later draws reuse them until play resumes.
With the table full, redraw time fell by more than half at both sizes. With block
counts off the differences were small and varied across runs. A still pause skips
redraws. These times exclude play, Vulkan and display waits. The
[SR_PERF measurements](DEBUGGING.md#measured-overhead-of-the-perf-counters-282)
time a whole guest run and use a different clock.

**Pending on a real game** ([#6163](https://github.com/Jstar269/Nakagawa-Recomp/issues/6163)).
Use developer mode with `SR_PROFILE=1` and `SR_CONTENT_CADENCE=1`. Try a bright scene
and a dark one at 1x and after resizing.

- Cycle F3. Check contrast and whether the HUD hides play. After a few seconds pause
  and open Profile. Read the longest values, hot blocks, bars, legend and Back. Scroll
  to the last row. Resume and pause again to check that the counts change.
- Open the VRAM viewer. Switch between display, draw, depth and texture. Step the
  address and change stride and format. Check the picture's shape, labels, focus
  ring, warnings and prompts. Resume and check that the picture returns.

Record the window size, scale and what was hard to read on each page, in words only.
Keep game data, screenshots and logs private.

## 2. Regression gate checklist for native slices

Each gate carries exactly one status and the evidence that backs it. **PASS** means a
named repository test runs the gate on source-owned input, and the item cites that test
file. **PARTIAL** means the cited files back the named subset, and the item states what
is not verified. **UNBUILT** means not implemented, and the item names its tracking
issue. A completed slice must also have its capability row above at `PASS` or `PARTIAL`.
The checkboxes were replaced by statuses, because an unticked box cannot say whether a
gate failed or was never run. `tools/test_lint_docs.py` rejects an item with no status, a
PASS item with no existing test file, a PARTIAL item with no existing path, and any named
path that does not exist.

1. **PARTIAL** **Binary compilation:** hosted CI builds `player` on Windows (`windows_runtime`)
   and `native-core-tests` on Windows and Linux (`native_tools`). The player compiles with
   `-Wall -Wextra` and no `-Werror`, so a warning does not fail the build. Evidence:
   `.github/workflows/ci.yml`.
2. **PARTIAL** **Window lifecycle:** the window presents before any disc read, indexing or
   extraction, and that work runs on the staging worker (`src/player/setup_staging.c`).
   CI checks offscreen presentation (`tools/test_production_smoke.py`) and a package in a
   visible Windows window (`tools/test_player_package_route.py`, `VULKAN_WINDOW_STARTS` above).
   The developer gate `mingw32-make display-smoke-player` checks the child's window and
   first-frame events.
   Window latency is UNMEASURED.
3. **PARTIAL** **Multi-title invariant:** identity and launch resolve from the manifest and
   catalog (`src/core/nk_title_manifest.c`, `src/core/generated/nk_title_catalog.c`), which
   `tests/native/test_launch_resolution.c` covers. No named test asserts that the UI has no
   `hst` or disc-ID logic.
4. **PARTIAL** **LLE compliance:** `tools/test_hle_title_config_behavior.py` covers the
   `LIBFONT_STARTUP_UNAVAILABLE` naming, the `SR_REAL_MODULE_START=0` kill switch and the
   refused host readiness binding. No named test asserts the absence of a synthetic TTF
   substitution or of fake `psmf` return values, and none in this item covers the
   fail-closed firmware-font refusal.
5. **PARTIAL** **File dialog:** `src/player/main.c` opens the native picker through
   `player_host_show_picker` (`src/player/player_host.c`, `SDL_ShowOpenFileDialog`), and `tests/native/test_player_state.c` asserts that the wizard
   requests the picker. No automated test checks that the picker opens without a terminal
   or console prompt.
6. **PASS** **Error handling:** an actionable error card with a stable code and a recovery
   action is asserted by `tests/native/test_player_state.c` (`RUNTIME_PACKAGE_NOT_READY`
   and its recovery label) and by `tests/native/test_player_ui.py` (`ISO_CORRUPT`,
   `SOURCE_NOT_FOUND`, `STAGED_EXECUTABLE_INVALID`, `LIBRARY_WRITE_FAILED`,
   `RUNTIME_PACKAGE_NOT_READY`).
7. **PASS** **Automated tests:** `tools/test_nk_core.py` backs the Python gate
   `python -m unittest tools.test_nk_core`, and `native-core-tests` runs the `tests/native/`
   binaries (for example `tests/native/test_xb_parser.c`).
8. **PARTIAL** **Typography:** the launcher draws its text through SDL3_ttf, loaded at run
   time, with the project's own SIL OFL UI fonts (Chakra Petch, Geist, Geist Mono, Noto Sans JP, Noto Sans KR) staged beside the player (`assets/fonts/ui`). Without them it has
   no fallback: it says why in a message box and exits with code 4
   (`test_next_ui_is_the_only_launcher`). The in-game PGF fonts come from the user's own
   PSP import or the project `font/` folder (`docs/SETUP.md`). No named test checks that no
   console font ships, so that half stays PARTIAL.
   Evidence: `src/ui/nk_ui_ttf.c`, `tests/native/test_player_ui.py`.
