# Native Cross-Platform Player UI Architecture

> **Status: CURRENT — maintained architecture record.** The native SDL3 player,
> launch/session core, bounded ISO/XB staging pipeline, and the library's
> build-package / validate / launch route exist in the public source
> ([#465](https://github.com/Jstar269/nakagawa-recomp/pull/465),
> [#487](https://github.com/Jstar269/nakagawa-recomp/pull/487)), and so are local decryption of the user's own UMD
> disc (#1494) and the disc check against Redump's PSP list. Progress
> reporting for every preparation route, and end-user play without compiling
> on the user's PC, are not built and are marked as targets below.
>
> **Current build boundary:** The native player connects a bounded ISO/XB
> staging pipeline for the first-time setup wizard. It records the extracted
> asset/audio/visual/layout counts, promotes the transaction, registers the
> title in the library, and resolves the promoted `EBOOT.BIN`, `xbdata`, and
> per-title Memory Stick root for launch preparation. Plain staged ELF32/MIPS
> images receive program-header, entry, load-range, and BSS geometry checks;
> retail `~PSP` containers are recognized but their encrypted inner ELF remains
> a separate decryption capability. The library card drives the same route
> without scripts: **BUILD GAME** runs `tools/nk_cli.py build-package` with
> live stage progress, and **PLAY** starts a validated package (or a
> non-experimental catalog title's developer runtime,
> [#483](https://github.com/Jstar269/nakagawa-recomp/pull/483)).

## 1. Goal: the "Program + ISO" contract

The player's goal is that a user goes from their own disc to a running game without a terminal, while keeping low-level emulation (LLE) correctness and provenance intact:

```text
Download / Install Nakagawa Recomp
   ↓
Double-click the player (nakagawa_player.exe)
   ↓
Select a PSP game ISO you own
   ↓
Nakagawa identifies supported title from PARAM.SFO
   ↓
Native ISO/XB staging stage (connected in the setup wizard)
   ↓
Reactive bounded progress reporting (wizard step 4, Verify)
   ↓
Launch into genuine recompiled guest execution with Vulkan & SDL3
   ↓
Next time: Double-click and PLAY
```

### 1.1 The Common-User Principle

A gamer should only ever have to understand:

1. *"I own this PSP game."*
2. *"Here is my ISO file."*
3. *"Play."*

The player must never be forced to install MSYS2, Python, PowerShell 7, Git, or C compilers; nor should they be asked to manually extract archives or run developer scripts.

### 1.2 Truthful Prerequisite Discipline

Where genuine LLE fidelity requires resources not found on the game disc (specifically, Sony firmware PGF fonts from `flash0:/font/`), the UI must **never fake success or silently substitute inferior host approximations**.
Instead, the player says so: Settings > PSP fonts imports the fonts from the user's own PSP, and until then the
runtime uses the project's open stand-in fonts and says they are not the PSP's.

---

## 2. Evaluation of Native UI Technologies

The native player uses the existing SDL3 and Vulkan runtime to render its in-window controls. Candidate desktop UI frameworks were evaluated across sixteen engineering criteria:

| Criterion | SDL3 + In-Engine UI (Chosen) | Qt 6 / QML | Slint (C++/Rust) | Webview2 / Tauri v2 |
| :--- | :--- | :--- | :--- | :--- |
| **Existing Integration** | **Native** (Runtime already uses SDL3 + Vulkan) | None (Requires new binding layer) | None | Separate webview process |
| **Executable Footprint** | **~2 MB overhead** (the player `.exe`, with its DLLs beside it) | 50–100 MB of shared DLLs | ~15 MB | ~10–15 MB |
| **Runtime Dependencies** | **Staged beside the player** (`SDL3.dll`, `SDL3_ttf.dll`, the toolchain runtime DLLs and the UI fonts) | Extensive shared libraries | Rust runtime | OS Webview (WebKitGTK on Linux) |
| **Couch / Controller Navigation** | **First-Class** (SDL3 Gamepad API) | Complex focus management | Moderate | Web Gamepad API limits |
| **Unified Game Window** | **Target** (launcher and title currently run as separate processes) | No (Separate launcher & render window) | No | No |
| **In-Game Overlay Capable** | **Yes** (the pause overlay draws with nk_ui inside the runtime; the F3 performance HUD draws with SDL debug text) | No | No | No |
| **Linux / Steam Deck Parity** | **Experimental** (the player builds on Linux and `make linux-portable` writes an Experimental archive of that local build; v0.1.0 is the first release with such an archive, platform acceptance has not run, and the Steam Deck is untested) | Good | Good | WebKitGTK packaging fragmentation |
| **macOS (Metal/MoltenVK)** | **Not supported** (framework capability only; project acceptance not run) | Framework capability; project acceptance not run | Framework capability; project acceptance not run | Framework capability; project acceptance not run |
| **Build-System Burden** | **Target: native Makefile path** (developer toolchain still required today) | Heavy (CMake + MOC + UIC) | Heavy (Requires Cargo / Rustc) | Heavy (Node + Rust toolchains) |
| **Startup Latency** | **Target estimate; not acceptance evidence** | ~300–600 ms | ~100 ms | ~400–800 ms |

### Selection Rationale

**SDL3 with an in-engine retained/immediate UI layer** was decisively chosen because:

1. **Unified Installation Experience (Target)**: The product goal is one install with a coherent launcher and game experience. The current source starts a prepared title as a separate child through `nk_launch_start`; it does not make the launcher and game a single executable.
2. **Outside/Inside Presence**: A shared UI system drives the launcher outside the game and an in-game pause overlay (`Esc`, `F1` or the gamepad's `Guide`). The pause is implemented (a scheduler stall with the overlay holding all input, [Clocks](ARCHITECTURE.md#clocks)), and so are its screens, drawn with nk_ui by the runtime ([In-game overlay](PLAYER_UI_DESIGN.md#in-game-overlay-c9c-built)).
3. **No Web / Server Overhead**: Eliminates Node.js, localhost HTTP listeners, port collisions, browser sandbox restrictions, and security boundary headaches.

### Layout library and language

The native player's UI is written in C on SDL3 and Vulkan, and its layout uses **Clay**, a single-header C layout library ([github.com/nicbarker/clay](https://github.com/nicbarker/clay)). Upstream's `LICENSE.md` identifies the license as zlib/libpng (`Zlib`); the pinned header, license, and provenance are recorded under `third_party/clay/`. This has three parts:

1. **One UI system**: the launcher, the in-game overlay and the settings screens share one UI system. It is drawn at the window's real pixel size (the UI half of [#1129](https://github.com/Jstar269/nakagawa-recomp/issues/1129)) and is controller-first.
2. **Rust is not used**: the UI and the parsers of untrusted input (ISO, SFO, PGF) are written in C.
3. **Reasons**: one interface serves both the overlay and the launcher; SDL3 already supports Android, a platform the roadmap names; and a Rust UI framework would add hundreds of crates to track under the project's provenance rules, while Clay is one C header.

Status:

- **Clay is vendored at upstream `main` (`e6cc36941ab2`, 2026-05-20; no release is tagged after v0.14) and its paths have trusted provenance admission.** `src/ui/` (nk_ui) wraps it with the theme, text, focus, input and SDL_Renderer layers.
- **The nk_ui launcher is the only launcher.** It draws the Library, Title detail, About, the setup wizard, package build progress, the build-tool download, the error card, the card a disc gets when it is added, Settings with its online, notices and removal pages, the controller settings screen with its calibration steps, and the developer log, with the design system in section 8. The shipped player has no switch to the old renderer (an old shortcut's `--ui=next` or `--ui=legacy` is named on stderr and ignored), and when the launcher cannot start (its fonts missing from an incomplete ZIP extraction) the player says why in a message box, tells the user to extract the ZIP again, and exits with code 4. The old renderer, `ui_renderer.c`, and its `--ui=legacy` switch were removed in #2071; the shipped player keeps the `--screenshot` capture (`player_host_save_screenshot`).
- The in-game overlay is built on nk_ui inside the runtime (`src/rt/overlay/`), and so are Settings, the setup wizard and the error card, specified in section 8.

---

## 3. Architecture & Separation of Concerns

The diagram below is the target separation. The implemented public slice currently reaches
title lookup, bounded ISO inspection and ISO/XB staging, library package build and
validation, launch-session validation, and child-process lifecycle. The player decrypts
a UMD disc's encrypted program files locally with built-in tables (#1494) and checks it against Redump's PSP list.

```text
┌────────────────────────────────────────────────────────┐
│               PRESENTATION LAYER                       │
│  ┌─────────────────────────┐ ┌──────────────────────┐  │
│  │   SDL3 Native Window    │ │ In-Game Pause Overlay│  │
│  │ (Library, Setup, Config)│ │ (Shaders, Res, Saves)│  │
│  └────────────┬────────────┘ └──────────┬───────────┘  │
└───────────────┼─────────────────────────┼──────────────┘
                │ Native Events           │ Render Hooks
┌───────────────▼─────────────────────────▼──────────────┐
│                  PORTABLE CORE API                     │
│ ┌────────────────┐ ┌────────────────┐ ┌──────────────┐ │
│ │ Title Registry │ │  ISO Inspector │ │ Prep Contract│ │
│ └───────┬────────┘ └────────┬───────┘ └───────┬──────┘ │
│ ┌───────▼────────┐ ┌────────▼───────┐ ┌───────▼──────┐ │
│ │ Progress Contract│ │ Task Cancel   │ │ Launch Plan  │ │
│ └────────────────┘ └────────────────┘ └──────────────┘ │
└───────────────────────────────┬────────────────────────┘
                                │ Filesystem / Process
┌───────────────────────────────▼────────────────────────┐
│                   OPERATING SYSTEM                     │
│   Windows (LOCALAPPDATA / FOLDERID_LocalAppData / APPDATA) │
│   Linux (XDG) · macOS (Application Support)            │
└────────────────────────────────────────────────────────┘
```

The presentation layer contains **zero business logic**. Title identification,
ISO inspection, and the bounded setup transaction are wired through the native
player/core boundary; the renderer only presents the resulting state. The
runtime consumes the promoted `xbdata` tree through its existing `SR_DATAROOT`
asset index, while proprietary audio/GIM decoding remains in the runtime/tool
capability layers rather than being reimplemented in the launcher.

---

## 4. First-Run & Onboarding Flow

The flow below is the complete productization target, not a description of the current
executable. Today the player opens a native SDL file picker, inspects a selected ISO, runs
bounded ISO/XB staging for supported inputs, builds a runtime package from the library with
live stage progress, and launches a validated package ([#487](https://github.com/Jstar269/nakagawa-recomp/pull/487)). The player decrypts the encrypted
executable and modules of a UMD disc image you own, locally, when it checks the disc ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). The
Windows release ZIP brings its own build tools. Play without compiling a game on the user's PC is not built,
and many games still stop at a named limit ([whole library](COMPATIBILITY.md#whole-library)).

1. **Immediate Window Appearance**: The SDL3 window presents the UI before any disc read, indexing or extraction. Its latency is not measured.
2. **Game Library View**: Displays supported games. If the library has no game, a card says *"Add your first game"* and offers START SETUP WIZARD and CHOOSE A DISC IMAGE; once it has games, the grid ends with an *"Add a disc image you own"* tile.
3. **Native File Selection**: CHOOSE A DISC IMAGE, or that tile (*"Choose a disc image"*), invokes SDL3's native file-dialog API; the platform backend supplies the operating-system picker behavior.
4. **Instant ISO Qualification**: The inspector reads the ISO9660 PVD and `PARAM.SFO` in memory, extracting `DISC_ID` (e.g. `UCUS98701`) and Title. The region is not read from `PARAM.SFO`: a catalog title's manifest names it, and an experimental profile takes it from the disc ID's prefix.
5. **Transactional Preparation**: one staging transaction (`player_stage_title`
   in `src/player/setup_staging.c`) serves every route that sets up a disc's files:
   the wizard's worker (also started by the supported-title card's ADD TO LIBRARY
   when the title takes its data from the disc), `--stage-only`, `--launch-now`
   when the files are not in place yet, and `nk_cli prepare` and `nk_cli bringup`
   for discs whose data ships in archives (they run the player's `--stage-only`).
   - A per-title lock (`games/.staging_<disc_id>.lock`) refuses a second staging of
     the same title with `[STAGE_BUSY]`; the operating system releases it when its
     holder exits.
   - When an interrupted promotion left no `games/<disc_id>/`, the new tree in
     `.staging_<disc_id>/` is renamed into place if its staging record matches and
     every required folder is present; otherwise the replaced tree
     (`.staging_<disc_id>.retired/`) is put back. After that, whatever an interrupted
     run left behind (an unpromoted `.staging_<disc_id>/` tree, or a replaced tree not
     yet removed) is cleared and never promoted.
   - An existing `games/<disc_id>/` tree is reused when its staging record
     (`EXTRACTED/staging-record.txt`: disc ID, disc version, image size and write time,
     data root, loose-content roots, asset counts) matches and every required folder is
     present; an older or incomplete tree is replaced only after its replacement
     is complete.
   - Staging directory created under `.staging_<disc_id>/` in the per-user data
     root (`--user-data-root` overrides it for the whole player process).
   - `EBOOT.BIN` and the title's configured loose-content roots below
     `PSP_GAME/USRDIR` are copied by the native ISO reader. A data root that lies
     under those roots (for example `xbdata`) must be present, or the disc is
     refused with `[STAGE_DATA_FOLDER_MISSING]` before anything is promoted.
   - Native project-authored XB parsing validates FST spans, names, bounds, and nested LZS/Huffman payloads before writing members under the runtime-compatible `<archive>.xb.d/` directories.
   - If present, named plain support PRXs that the user has already placed in a recognized local folder are copied into `EXTRACTED/decrypted/`. This staging step does not decrypt files; the disc check before it decrypts the encrypted `EBOOT.BIN` and modules that have no plain copy yet ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)).
   - Atomic directory promotion occurs only after the worker completes; failed/cancelled staging is discarded.
   - The promoted root is registered with a persistent asset census and becomes
     the launch session's preferred `SR_DATAROOT`/`SR_MEMSTICK` source.
   - The disc check first decrypts the encrypted `EBOOT.BIN` and modules locally with the built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); when that cannot produce a usable executable, an encrypted `~PSP`/`~SCE` executable stops as `ENCRYPTED_EXECUTABLE` or names the files to supply. Without a supported plain or decrypted executable, a missing recompiled child is reported instead of fabricated.
   - Every check classifies the disc's program input (`PlayerInputClass` in `src/player/player_state.h`): plain ELF,
     homebrew or project-made, decrypted retail (every encrypted file has a usable copy, from the built-in decryption
     or from the user), encrypted retail still short of decrypted copies, or
     unsupported (unreadable disc, empty or malformed program, a module tree that cannot be listed). For encrypted
     retail it names each file to supply (`EBOOT.elf`, or the module's own name) with the disc file it is a copy of
     and the per-title folder `titles/<DISC_ID>/decrypted`. The game-found card, the wizard's Verify step and the
     title page show that list with OPEN FOLDER and CHECK AGAIN, which checks the same disc again without a new
     import; the title page's check also runs again
     by itself when a listed file appears or changes. The disc check decrypts local copies with
     the built-in tables (#1494) and reads no user-supplied or console key; the staging step itself
     does not decrypt.
6. **One-Click Play**: The hero card exposes *"PLAY"* when a validating
   package is present or, for a non-experimental catalog title, when the
   launcher resolves that title's developer runtime ([#483](https://github.com/Jstar269/nakagawa-recomp/pull/483)).
   Otherwise it shows *"REBUILD GAME"* for a stale or an incompatible
   package (the incompatible one with a line saying why it no longer fits),
   *"BUILD GAME"* for a missing one, `RUNTIME REQUIRED` for a staged entry with no runnable
   runtime, and `PREPARATION UNAVAILABLE` when nothing is staged. When a package
   status worker cannot start, the package card says *"The build couldn't be
   checked."* and the button offers `CHECK BUILD AGAIN`; ordinary background
   rescans retry that failure only after a bounded backoff.

---

## 5. Progress, Cancellation & Error Architecture

### Progress Contracts

The native staging worker emits progress notifications through SDL user events, not a
timer. Each frame, `player_frame_requests` also checks whether the worker has finished, so
a completion event that SDL refused still ends the extraction. For the connected bounded
ISO/XB path, each progress update carries only:

- **Metrics**: Percent, completed file count, total file count, and the current processing path.
- **Transport**: The SDL event identifies progress or completion and carries the worker
  context; the payload above is read from that context on the UI thread.
- **Completion**: The asset/audio/visual/layout census is recorded by the completed
  staging transaction, not emitted as per-event progress data.
- **Truthfulness**: Percentages are derived from the bounded ISO byte/file walk and XB
  entry completion. Stage labels such as `DECRYPTING_MODULES`, elapsed time, and richer
  preparation-route metrics are not fields populated by this worker.

### The Disc Check Before A Build

A game that already has a package is built again only from an image that holds the executable and modules the package
records. They are hashed in full on a worker of `src/player/main.c`, as the first part of the build session
(`PackageBuildSession.checking_disc`), so Cancel, the queue's Pause and the refusal of a second build are the build's
own ([#6154](https://github.com/Jstar269/nakagawa-recomp/issues/6154)). When several images share the disc ID, the same
worker finds the one a **Rebuild all** entry was built from. It checks the chosen image's program and modules against
the player's decrypted copies. Its answer names the session, package variant and image. A late answer starts no build
(`player_app_build_disc_check_finish`).

Cancel ends the request at once. If a network drive stops answering, the read still holds the one worker.
Later rebuilds show **Checking the disc** until the drive answers.

### Transactional Integrity

- The extraction path uses temporary staging directories and promotes only on
  complete success.
- Cancellation and decode failure remove the newly created staging tree while
  leaving previous installations untouched.

### User-Friendly Error Experience

Instead of exposing raw exception stack traces or compiler lines, errors provide a stable code, human explanation, and actionable remediation. Each code below is followed by the error card's title in parentheses, then its sentence:

- `ISO_CORRUPT` (*"Not a PSP disc image"*): *"That file isn't a PSP disc image. Choose another one."*
- `STAGED_EXECUTABLE_INVALID` (*"Prepared game file is invalid"*): the launch check's own reason for refusing the prepared executable.
- `LIBRARY_WRITE_FAILED` (*"Could not save to library"*): *"The game could not be saved to your library. Free some disk space and check that your user data folder can be written to, then try again."*
- `SOURCE_NOT_FOUND` (*"File not found"*): "`<file name>` may have been moved or deleted.", for a file to add that is not there. **Choose another disc** opens the picker.
- A disc that is not on the title list gets no error code: its disc card says *"This game isn't on Nakagawa's list yet, so it can't be added."*

---

## 6. Controller & High-DPI Navigation

- **Gamepad First**: D-Pad and mapped buttons provide navigation; Cross (A) selects and Circle (B) goes back. The left stick navigates too.
- **High-DPI Scaling**: DPI-aware raster text uses density-specific SDL_ttf size buckets. Vector/SDF typography remains a target.
- **Theme**: Modern dark court palette with crisp contrast, soft glass panels, and clear visual hierarchy.

### 6.1 Controller Settings

The native player provides a dedicated Controller Settings screen (`VIEW_CONTROLLER_SETTINGS`), titled "CONTROLS" and reachable from Settings through the "Controls" row, whose button reads "CONTROLLER AND KEYBOARD":

- **Interactive Remapping**: Allows rebinding each of the 14 standard PSP digital controls (D-Pad, action buttons, L/R shoulders, Start, Select, Home, Hold) for the controller and the keyboard, the analog stick's four keyboard keys, and which controller stick drives the PSP stick ([#1299](https://github.com/Jstar269/nakagawa-recomp/issues/1299)). Activating a binding button begins a 5-second capture window; pressing a host gamepad button or key assigns the new mapping. Captures can be cancelled at any time with keyboard Escape.
- **Conflicts Swap, Visibly**: An input another control already uses moves to the chosen control, and the other control takes the chosen one's previous input, so a mapping never holds one input twice and can always be saved. The status line names the other control; one left with nothing is named as an error so it can be bound next.
- **Mouse Aiming**: with the keyboard keys shown, the "MOUSE AIM" button under the stick card opens the mouse aiming settings ([#1791](https://github.com/Jstar269/nakagawa-recomp/issues/1791)): a switch, the speed (10% to 1000%) and smoothing (0% to 95%) in steps, and an inversion for each direction, saved to the mapping being edited as each is changed. A launched game reads them from its profile at start and turns mouse movement into the PSP stick while it has the input. Escape or the gamepad East button returns to the keys.
- **Second Stick**: with the controller buttons shown, the "SECOND STICK" button gives each direction of the stick that does not drive the PSP stick one PSP button, with a dead zone and a press point ([#1791](https://github.com/Jstar269/nakagawa-recomp/issues/1791)). It is off until a direction has a button. The mouse aiming settings can send mouse movement to the same buttons instead of the PSP stick. The game sees ordinary button presses, so recordings, replays and Online play need nothing of their own.
- **Deadzone & Trigger Calibration**: Dedicated steppers adjust stick inner deadzone (range 0–32766) and trigger threshold (range 0–32767) in bounded increments.
- **Live Input Monitor**: A real-time visualizer panel displays active host button presses, numerical stick coordinates, and an interactive 2D deadzone box so users can immediately observe calibration effects.
- **Safe Navigation & Defaults**: Keyboard Escape always backs out or cancels capture, preventing navigation lockouts. "RESET TO DEFAULTS" restores the baseline profile.
- **Per-Title Mapping Choice**: the screen states which mapping it is editing, and a "USE THE GLOBAL MAPPING" / "USE THIS GAME'S OWN MAPPING" button switches scope for the selected library disc ([#520](https://github.com/Jstar269/nakagawa-recomp/issues/520)). A disc's own mapping is seeded from the global one, so the first edit in that scope changes only what the user changed; choosing the global mapping again drops that disc's entry. "EDIT GLOBAL MAPPING", and "EDIT THIS GAME'S MAPPING" from there, show the other mapping of a disc that has its own and drop nothing ([#5648](https://github.com/Jstar269/nakagawa-recomp/issues/5648)). Eight discs can have their own mapping; the status line says so when another asks for one. A removed game's entry is kept until another game needs its place ([#5589](https://github.com/Jstar269/nakagawa-recomp/issues/5589)). Only this screen switches the scope; the library card has no such button.
- **Unified Atomic Persistence**: every change is saved as it is made: the whole profile document is written atomically (the global mapping plus the per-disc entries, profile schema 6, or 7 when a mapping turns the Android touch pad off, so an older game still reads it) via a temporary file and rename to `<config>/input_profile.json`, shared with the runtime. An interrupted write leaves the previous file intact, and an invalid entry is refused before anything is written.
- **Guided Stick & Trigger Calibration**: A multi-stage calibration wizard ("CALIBRATE STICK", under the stick card's "STICK AND TRIGGERS" heading) guides the user through:
  1. *Resting state*: sampling resting analog stick and trigger axes for 1000 ms to establish neutral/center points.
  2. *Extremes state*: interactive live sampling where the user presses each trigger fully and rotates analog sticks in circles to capture maximum physical excursions.
  3. *Review & Accept*: visual summary of captured resting and extreme values with Accept or Cancel actions.
  Values are stored in the unified `input_profile.json` (schema 6 or 7; schema 1 to 5 files still load) and applied during analog and trigger transform evaluations. Keyboard Escape or gamepad East button safely cancels at any point.
- **In-game pause**: `Esc`, `F1` or the gamepad's `Guide` pauses a running game, and so does disconnecting its controller. The scheduler stops the guest ([issue #1171](https://github.com/Jstar269/nakagawa-recomp/issues/1171), the [Clocks section](ARCHITECTURE.md#clocks)); the window shows the last game frame under the scrim and holds all input, and a button held as the pause closes does not reach the game as a press. Focus loss and window minimization do not auto-pause.
- **Screenshots**: `F12` in the game window saves the next picture the game presents as a PNG in the `screenshots` folder of the user data folder, named `<disc ID>_<YYYYMMDD>-<HHMMSS>.png` (`-2`, `-3` and so on for more in the same second). The picture is the game's frame at its render scale, before the presentation upscaler and without the pause overlay or the performance HUD. While the game is paused nothing is presented, so a press then saves the first frame after it resumes. The file stays on your PC. A run that a developer capture (`SR_FBDUMP`, `SR_FBSNAP`) owns prints `SCREENSHOT: not saved` instead. The key is in the SDL3/Vulkan window only; the GDI presenter has none (`src/rt/fbcap.c`, `src/rt/hle_display.c`).
- **Pause overlay** ([issue #1159](https://github.com/Jstar269/nakagawa-recomp/issues/1159)): the runtime draws the pause menu (resume, settings, controls, mark a problem, quit to library) and the controller-disconnected dialog with nk_ui over the frozen frame (`src/rt/overlay/`, hosted by `src/rt/gui.c`). Fullscreen, game scaling, frame pacing (PSP timing or no extra cap) and the performance HUD change for the rest of the run, and in an Enhanced or Ace run **Dump textures** saves the textures the game draws to `<user data>/texdump/<disc ID>` for making a texture pack ([`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1012-texture-replacement), "Dump"); the library's Settings keep what a game starts with. The controls page shows the mapping in force. Quitting is refused while the game is saving. The launcher passes the game's name, its disc ID and the player's folder (`SR_GAME_TITLE`, `SR_DISC_ID`, `SR_UI_ROOT`), where the runtime finds the UI fonts and SDL3_ttf; without them the pause shows the frozen frame alone. The pause pages and Ace Mode's in-game UI read one set of those fonts per game process and share it (#4027).
- **Fast forward**: in an Enhanced or Ace run, holding `Tab` (unless your controls bind it to a PSP button) or pressing `F9` runs the game three times as fast, with its sound muted until it returns to normal speed. It has no effect in Authentic mode or while the game is paused ([Fast Forward](ENHANCEMENT_CONTRACT.md#1015-fast-forward)).
- **Save states** (first stage, opt-in, [issue #2146](https://github.com/Jstar269/nakagawa-recomp/issues/2146)): in a run started with `SR_SAVESTATE_DIR` and `SR_DETERMINISTIC_CLOCK=1`, `F2` saves a state at the next VBLANK; `SR_LOADSTATE` loads one when the game starts. A state replays the run from boot and is checked byte for byte before the game goes live, so loading takes as long as replaying the session. The launcher has no switch for it yet ([Save states](DEBUGGING.md#save-states-2146)). Outside such a run `F2` only says, once, that save states are off. The key is in the SDL3/Vulkan window only.

### 6.2 Xbox controllers on Windows

The player and the game use SDL's default route for Xbox pads on Windows, XInput. It can report the same ID
(`045e:02ff`) for several models. When SDL gives only a family name or no name with that ID, the launcher, and the
game on the pause menu's **Controls** page, check Windows.Gaming.Input
([#4312](https://github.com/Jstar269/nakagawa-recomp/issues/4312)). They use the listed ID only when SDL sees one pad and the complete Windows list has one Microsoft controller. An Elite Series 2 ID gives
**Xbox Elite Series 2** in Settings, on that page and in the log. The ID cannot tell a Core from the full pad.

On every system, a family name with the ID of a known model becomes the model's name (`nk_pad_model_name`, with IDs
from SDL's controller list). A more specific name from SDL stays. Two connected pads with the same name get `#1` and
`#2` in front, in the order they connected, until one leaves. The launcher and the game each count for themselves, so a
pad can have another number in the game. Control characters and bytes that are not UTF-8 are left out of a pad's name,
because the log is a text file players post. Nakagawa never asks SDL for a pad's serial number, Bluetooth address or
device path.

Windows can take time to list the pad. Both keep the factory open and check again once a second for up to
five seconds while the ID is unknown. They check again when a pad joins or leaves. If the match is unclear, SDL's
name stays. The lookup changes only the label.

XInput has no Share button or paddles, so they cannot be bound
([#4985](https://github.com/Jstar269/nakagawa-recomp/issues/4985)). No other route is a setting, because none gives the
paddles and keeps the Guide button. The IDs were read from one Elite Series 2 on a USB cable. The other columns come
from the source of SDL 3.4.22 and from the MSYS2 `SDL3.dll` that `assets/prereq_manifest.json` pins:

| Route (SDL hint) | ID of the Elite | Paddles | Guide |
| --- | --- | --- | --- |
| XInput (default) | `045e:02ff` | None: SDL reads a fixed set of 11 buttons | Yes |
| Raw Input (`SDL_JOYSTICK_RAWINPUT`) | `045e:02ff` | None in SDL's mapping | Yes |
| HIDAPI (`SDL_JOYSTICK_HIDAPI_XBOX`) | `045e:02ff` | None: SDL refuses the HID device Windows makes for the pad, so the pad still comes through XInput | Yes |
| Windows.Gaming.Input (`SDL_JOYSTICK_WGI`, with XInput off) | `045e:0b00` | None in SDL's mapping; whether SDL's unmapped buttons carry them is `NOT_RUN` | None in SDL's mapping |
| GameInput (`SDL_JOYSTICK_GAMEINPUT`) | `NOT_RUN` | None: the pinned `SDL3.dll` is built without this route, and SDL's code for it reads no paddles | Not available |

What an Elite owner can do instead is in [Your first game](FIRST_GAME.md#6-build-play-and-use-the-controls). The game
adds the keyboard's buttons to the controller's (`poll_input_on_this_stack` in `src/rt/gpu_sdl3vk/sdl3vk.c`), so a paddle
that sends a key should work beside the pad; that is `NOT_RUN` on a real Elite. Check this table again when the SDL pin moves.

---

## 7. Open-Source UI Typography & Font Strategy

Selecting the right open-source fonts for nakagawa-recomp depends on whether you are styling the in-game arcade HUD, the native launcher/config menus, debug overlays, or Japanese text.

### In-Game UI & Arcade HUD (Rounded Sports Style)

- [M PLUS Rounded 1c](https://fonts.google.com/specimen/M+PLUS+Rounded+1c) (SIL OFL): A rounded, friendly sports-style face for the project's own UI. Features rounded terminals, 7 weights, and full Japanese (Kanji/Kana) and Latin character sets.
- [Rubik](https://fonts.google.com/specimen/Rubik) (SIL OFL): A stout, slightly rounded sans-serif with subtle geometric corners. Great for match results, power gauges, and character selection cards.
- [Nunito](https://fonts.google.com/specimen/Nunito) (SIL OFL): A clean, rounded display sans that provides high legibility on lower rendering resolutions and handheld screens.
- [Teko](https://fonts.google.com/specimen/Teko) or [Bebas Neue](https://fonts.google.com/specimen/Bebas+Neue) (SIL OFL): Condensed, high-impact athletic display fonts suited for scoreboards, serve speed readouts, and game-point banners.

### Launcher, Overlay & Settings UI (Clay on SDL3)

The player ships Chakra Petch, Geist, Geist Mono, Noto Sans JP and Noto Sans KR (`assets/fonts/ui/`, section 8); the faces below
were the initial survey.

- [Inter](https://fonts.google.com/specimen/Inter) (SIL OFL): Optimized for screen interfaces and high pixel density. Remains sharp at small sizes (10px–14px) in configuration dialogs, graphics toggles, and controller binding menus.
- [Roboto Flex](https://fonts.google.com/specimen/Roboto+Flex) (SIL OFL): Flexible variable font that allows granular control over weight, width, and optical size across windowed or full-screen modes.

### Debug Overlays & Telemetry (FPS, Frame Times, Memory Viewers)

- [JetBrains Mono](https://fonts.google.com/specimen/JetBrains+Mono) (SIL OFL): Tall x-height and clear character spacing make it easy to scan rapid telemetry data and live recomp logs.
- [Intel One Mono](https://github.com/intel/intel-one-mono) (SIL OFL): Engineered for maximum distinction between similar glyphs (0/O, 1/l/I), making it ideal for memory address viewers, MIPS instruction dumps, and texture offset readouts.

### Japanese CJK Support

- [Kosugi Maru](https://fonts.google.com/specimen/Kosugi+Maru) (Apache 2.0): A rounded Japanese gothic typeface designed for interface readability, matching original PSP system fonts.
- [Zen Maru Gothic](https://fonts.google.com/specimen/Zen+Maru+Gothic) (SIL OFL): A smooth rounded Japanese font that scales well for translated dialogue boxes and Japanese audio/text toggles.

## 8. Player UI design system

The visual spec the player UI lanes (C5-C10) build against, with its tokens, components and the screen specs for
Settings, first run, error dialogs and the in-game overlay, is [`PLAYER_UI_DESIGN.md`](PLAYER_UI_DESIGN.md).
