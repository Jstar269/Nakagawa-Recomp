# Compatibility

Status: CURRENT. This page says how far each tested game, and each part of the PSP, gets in Nakagawa Recomp today,
and what still needs work, with the issue that tracks it. When a game needs something Nakagawa doesn't support,
it usually stops and names the missing piece. Some games end without naming a cause, and some keep running on a
black screen ([whole library](#whole-library)). This page lists those stopping points.

Nakagawa plays the PSP's own sound reverb, all nine kinds, in games that output stereo. A game that mixes four
channels itself still gets its effect sends without reverb, and Nakagawa logs `SAS_REVERB_UNMODELED` once for that
run ([#3413](https://github.com/Jstar269/nakagawa-recomp/issues/3413)).

## What works today

Nakagawa is a work in progress. *Hot Shots Tennis: Get a Grip* is playable, with full matches and Story Mode.
It runs in all three modes:

- **Authentic:** The original game, as close to a real PSP as possible.
- **Enhanced:** The same game, looking, sounding and running better.
- **Ace:** Improvements made for this one game.

Enhanced has options such as texture filtering, Smooth motion and Widescreen. For this game, Ace adds a package with a
game logic target of one update per guest VBLANK (nominally 60 updates per second, about 59.94, against about 29.97 stock). It ships for Hot Shots
Tennis and as an Experimental package for *LittleBigPlanet* (disc version 2.00 only). Ace is off until you choose it. On tested development builds, *PAC-MAN Championship Edition* played a game in
each of its six modes and *Super Stardust Portable* reached gameplay on its first planet.
[Title compatibility](#title-compatibility) lists other titles and their test results. In an automated test
of development builds in November 2026, 68 games besides Hot Shots Tennis and LittleBigPlanet reached gameplay
([how they were counted](#a-scripted-input-test-november-2026); the
[showcase video](https://youtu.be/mddOVOH1U6g) shows 16). Other games are untested, or have had only a first
launch with no input: in the maintainer's whole-library build of 2026-10-31, before v0.0.2 and v0.0.3, 326 of
the 692 verified retail disc images drew at least one frame that way. Of all 755 images in that build, 261 ended at
a named missing piece, 389 were still running when their time ran out, and for 105 the report names no missing
piece ([how they were counted](#whole-library)). When a game needs something Nakagawa doesn't
support, it usually stops and names the missing piece, but not always: some games end without naming a cause, and
some keep running on a black screen.

### Ace mode: what was measured

**Ace mode for *Hot Shots Tennis: Get a Grip*.** This opt-in mode runs the game's own logic up to 60 times a second
instead of 30, with selected timing values rescaled to match: more real game updates, not repeated or in-between
frames. "60" is the nominal label: the target is one update per guest VBLANK, 60000/1001 Hz, so about 59.94 updates
a second against about 29.97 for the stock game. On a quiet PC, a match of package 16.0.0-pre1 ran at a median
59.94 updates a second, 59.80 averaged over the match after its start, with dips at the game's own scene changes
(one run on `main` at e3a4d3d17, 2026-12-18, [measurements](https://github.com/Jstar269/Nakagawa-Recomp/issues/1732#issuecomment-7841694021);
[the known limits](ENHANCEMENT_CONTRACT.md#9101-hot-shots-tennis-ucus98701-hsttimingnative_60hz)).
LittleBigPlanet has an Experimental Ace package.

**LittleBigPlanet** is Experimental, with no tier: on disc version 2.00, a private route reaches the first tutorial
level, and nothing past the start of that level has been checked. Its Ace package is off by default, and the version
that ships hasn't been measured at 60 updates a second ([what is known](#title-compatibility)).

**Linux** x64 is Experimental. v0.1.0 is the first release with a Linux player, as an
Experimental archive ([install and what to check](SETUP.md#linux-x64-archive-experimental)), and the player also
builds from source. Hosted CI builds the runtime and the player on Linux and smoke-tests them without a display; a
window, sound and controllers on a real Linux desktop are unreported
([#306](https://github.com/Jstar269/Nakagawa-Recomp/issues/306)). The **Steam Deck** is untested, and SteamOS ships
no compiler, which building a game on Linux needs. An Experimental route builds games
[in a container](SETUP.md#build-games-on-a-read-only-system) there, with no device result yet
([#4057](https://github.com/Jstar269/Nakagawa-Recomp/issues/4057)).
Wine and Proton aren't supported platforms ([details](SETUP.md#wine-and-proton)).

### Videos

**[Watch the showcase video](https://youtu.be/mddOVOH1U6g)** (2:53, YouTube): the launcher, Enhanced and Ace modes, and
games still in development. It was recorded frame by frame with the player's own recorder
([how](DEBUGGING.md#recording-a-video-of-a-run)), so it shows how the games look, not how fast they run on a
given PC. There is also a [28-second Hot Shots Tennis rally with sound](https://jstar269.github.io/Nakagawa-Recomp/media/hst-rally.mp4)
(MP4, 4.5 MB), recorded with v0.0.1. The
[v0.0.2 release page](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.0.2) has screenshots of Enhanced
mode.

### At a glance

| Game | Rating | Notes |
| --- | --- | --- |
| *Hot Shots Tennis: Get a Grip* | Playable | Full matches and Story Mode play. Its title file, which describes the game to Nakagawa, ships with Nakagawa. A 2026-10-27 measurement of two development builds from before v0.0.1, on a Ryzen 9 5900X shared with other work ([#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)), found 27.9 to 29.8 of the game's own 30 frames per second in matches and 29.2 to 29.6 in menus. Sound effects and text clicks can drop out while the game loads. The opening movie shows black in v0.0.1 and plays from v0.0.2. |
| *PAC-MAN Championship Edition* | In-game | Reaches its menu, plays a stage and resumes from its own save, through general fixes with no game-specific code ([#552](https://github.com/Jstar269/nakagawa-recomp/pull/552), [#556](https://github.com/Jstar269/nakagawa-recomp/pull/556), [#1126](https://github.com/Jstar269/nakagawa-recomp/issues/1126)). In the development version (`main`) it plays a game in each of its six modes until the last life is lost, and records each score; a game played to its time limit hasn't been tried ([#3465](https://github.com/Jstar269/nakagawa-recomp/issues/3465)). |
| *Super Stardust Portable* | In-game | In the development version (`main`) it goes through its menus and reaches gameplay on its first planet, with no game-specific code. It used to stop at a vector maths (VFPU) instruction after difficulty select. Nothing past the first planet has been checked. In a frame-rate test of a development build it ran at 30 frames per second in play, falling to 20 ([#3288](https://github.com/Jstar269/nakagawa-recomp/issues/3288)). |
| Other games with test results, including *LittleBigPlanet* and *Star Wars Battlefront: Elite Squadron* | No rating shown | Earlier tests reached the first tutorial in *LittleBigPlanet* and played through the Bespin ground battle in *Elite Squadron*. [Title compatibility](#title-compatibility) describes the tests and their limits. |
| Any other PSP game | No rating shown | The player tries to import it and build a package, and usually names what stops it; some games end without naming a cause. A package that builds says nothing about how the game plays. Most are untested or have had only a first launch with no input ([whole library](#whole-library); [#308](https://github.com/Jstar269/Nakagawa-Recomp/issues/308)). |
| Two showcase demos | Playable | Small PSP programs the project wrote as tests. They ship with the release and need no game files. |

Ratings are the words the player shows. Hot Shots Tennis and the two showcase demos are rated from the player's own record;
every other rating comes from the game's status in [Status words](#status-words); the rest of this page has
the full detail for every game and every part of the PSP. To report how a game runs, use the
[game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml).

## Status words

Every row below uses one of these words, except Hot Shots Tennis, which shows the rating the player gives it; it
and the two showcase demos are rated from the player's own record (`src/player/ui/player_ui_nk.c`), not from their
status word (see below). Each entry claims only what its recorded test shows, and no other page can upgrade it.

A row added or changed from now on names the build its test ran on: a commit on `main` (its SHA, as the
*Wipeout Pure* row does) or the pull request whose head was run, with that head's SHA. A local branch, an unpushed
commit or a tree with uncommitted changes is not a source anyone else can check out, so a run of one is not cited
here. A date alone ("a 2026-11-06 build") does not name a source; older rows that use one keep it until the title is
run again.

When a game has a rating, its page shows it in familiar terms. The ratings are **Perfect**,
**Playable**, **In-game**, **Title screen** or **Won't boot**, with a plain sentence on what to expect
([#1297](https://github.com/Jstar269/nakagawa-recomp/issues/1297)). The player also has a **Menu** rating, but no
status word maps to it and no recorded run gives it, so no game shows it yet. A status word describes the project's own test
route, so on its own it gives a game only the rating in the table below. A game whose own run in the player has been
recorded gets the rating from that run instead. Hot Shots Tennis and the two showcase demos are **Playable**.
For Experimental games such as Elite Squadron and LittleBigPlanet, the player shows the recorded result without
a rating. The developer view still shows the status word, except for a game nothing is known about, whose page has no
**What to expect** card to hold it. `src/player/ui/scr_title.c` holds the same mapping, and
`mingw32-make nk-ui-player-screens-selftest` checks that the two agree.

| Status | Player tier | Meaning |
| :--- | :--- | :--- |
| Works | Perfect | The maintainer checked it on a test route that is written down; the row says what that route covers. |
| Partially works | In-game | Some named parts are checked; the row says what is missing or refused. |
| Boots to a named boundary | Title screen | On the written-down test route it starts, then stops at a part Nakagawa doesn't support yet and says which part. |
| Not started | Won't boot | Nothing is built for it yet. |
| Experimental | No tier | A retail game someone has seen start or run, which the maintainer hasn't checked. |
| Untested | No tier | A retail game no one has reported on. |

One rule covers retail games. A game the maintainer has tested on a written-down test route keeps exactly the status its
recorded evidence supports. Every other retail disc is **Experimental** or **Untested**, as defined above. The
**Not tested yet** badge the player puts on an imported disc only means no one knows yet how well it runs; it doesn't
set a status here.

## Compatibility depends on the exact disc

In short: a reprint, a re-release or a patched copy of a listed game can hold a different program from the one
tested. For a title that lists its builds, the player imports a copy it doesn't recognise as experimental, and
refuses one recorded as known not to work, with the reason.

A row below describes the executable build the maintainer tested, not every disc that shares its disc ID. A reprint,
a budget re-release or a patched copy can hold a different executable, and a title's recorded addresses are only
true for one exact executable. A title's manifest can list its builds by the SHA-256 of the executable
(`disc.builds`, see [`assets/titles/README.md`](../assets/titles/README.md#recording-executable-builds)). On import
Nakagawa hashes the user's own executable locally and records which build it found in the title's private folder
(`build.json`). A build the manifest marks `known-bad` is refused with its reason. A build the manifest does not list
is imported as experimental; when its package is built (`build-package` via `tools/nk_cli.py` `_apply_executable_build`),
the title's recorded addresses (`runtime_bindings` and `required_runtime_bindings`) are stripped, so the run never
silently uses another build's addresses. A title that lists no builds is not questioned.

## Homebrew limits

Picking a supported homebrew `EBOOT.PBP` in the player, unencrypted or signed (its encrypted
program is decrypted as a disc's is: [Encrypted executables](SETUP.md#encrypted-executables)),
writes a small private disc image from the package
([#2143](https://github.com/Jstar269/nakagawa-recomp/issues/2143); how to add it is in
[`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md#homebrew)) and imports it like any other disc. Homebrew is **Experimental**: nobody has checked it unless a row below says so. Some kinds of homebrew
cannot run, and each stops with a named refusal rather than a silent failure:

| Kind | Result | Why |
| :--- | :--- | :--- |
| Kernel-mode homebrew and custom-firmware plugins (PRX plugins, the old 1.50-era kernel programs) | Refused at import: `HOMEBREW_KERNEL_MODE_UNSUPPORTED` | They need the PSP's kernel and firmware, which the project doesn't emulate and never ships (the user's own firmware is planned, starting with user-mode libraries: [Your own firmware](SETUP.md#your-own-firmware)). The player reads the module's kernel-mode attribute (a module whose module information lies outside the program is refused as malformed, never taken as user mode); code generation refuses custom-firmware-only imports when it builds the program. |
| Homebrew that generates code at run time, such as an emulator with a JIT dynamic recompiler | The run stops at `target-not-executable`, and the "Game stopped early" card says the program jumped to code Nakagawa did not find before it started, usually code a program generates while it runs. A wild pointer or a gap in the analysis stops the same way | Only code the analyzer found ahead of time runs, plus the fail-closed interpreter inside analyzer-owned spans. Generated code is outside both. An emulator's interpreter mode may still work. |
| Homebrew that reads files beside its `EBOOT.PBP` (data, configuration) | Fine | The folder the package is in comes with it: the import keeps a copy, and the program runs from `ms0:/PSP/GAME/<folder>/` on the [shared Memory Stick](SETUP.md#your-saves-the-shared-memory-stick), as on a PSP, so it opens its own files there and what it writes stays there. A file the folder lacks is missing, as on a PSP. A release that changes only the files beside the program, copied over the folder and picked again, replaces at the next start each file the program left as it was; a file it changed or wrote stays. A release whose program changed is another title in the library. Picked from the same folder, it takes over the `PSP/GAME` folder of the version before it in the same way, and what that version saved stays. If another program has the folder, the start is refused by name (`HOMEBREW_FOLDER_TAKEN`). The import refuses each of the following as `HOMEBREW_FOLDER_UNSUPPORTED`: a folder over 1 GiB, 4,096 files and folders or 16 levels of folders; one holding a link or a file kept in the cloud; one whose own name is not up to 64 printable English characters (letters, digits, spaces and punctuation other than `\ / : * ? " < > \|`, not ending in a space or a dot); one holding a name a Memory Stick can't (a control character or one of those nine characters); one that is or holds one of your personal folders (home, Desktop, Documents, Downloads and the like, whose files are yours, not the program's); and a package not named `EBOOT.PBP` in capitals (the one name a PSP starts a program from). A program whose key another program already has is refused by name (`HOMEBREW_KEY_TAKEN`), and nothing of the other is replaced. A program is added from one folder: the same `EBOOT.PBP` in a second folder is refused by name (`HOMEBREW_ALREADY_ADDED`), and the message names what clears it: removing the title with its disc copy, or, once it has left the library, **Delete kept copy**. A program added before its folder came along stops at launch, asking for its `EBOOT.PBP` again. A PRX module the program loads from its folder is code, not data: only the program in the `EBOOT.PBP` is recompiled. |
| Script engines (Lua players and similar) | Fine | Scripts are data, not code. |
| Network homebrew | Some initialization and offline ad hoc calls run without using the network. Unsupported imports stop by name and registered refusals return a PSP error. | Explicitly enabling Online play or Local play, both Experimental, allows supported ad hoc calls to use the selected relay or, for Local play, a room on the home network. See [Networking / WLAN](#subsystem-compatibility) below for the remaining limits. |
| An encrypted program in a package that can't be decrypted, a PSOne Classic, a firmware updater | Refused at import: the decryption result's code (such as `KEY_REQUIRED`, `INTEGRITY_FAILURE` or `FIRMWARE_OUT_OF_SCOPE`), `PSONE_CLASSIC_UNSUPPORTED`, `FIRMWARE_OUT_OF_SCOPE` | A signed program is decrypted with the built-in game tables, through the same boundary and refusals as a disc's ([#5125](https://github.com/Jstar269/nakagawa-recomp/issues/5125)); an encrypted program beside data in `DATA.PSAR` is refused as `PBP_PACKAGE_UNSUPPORTED`. The Experimental [font import](SETUP.md#your-own-firmware) is a separate action. A PSN release of a UMD game is converted to a disc image instead. |

The player classifies a package in `src/core/nk_pbp_homebrew.c` and names the refusal in
`player_psn_package_inspect`; `tests/native/test_player_state.c` covers the import, each refusal, hostile
packages and four modules built by the real PSPSDK, and `tests/native/test_launch_resolution.c` the launch from
the Memory Stick folder. `tools/test_player_package_route.py` imports and builds two PSPSDK programs
built from project source and runs the one that opens its own files by relative path. The kernel-mode check there reads the module attribute;
custom-firmware-only imports are refused later, when code generation reads the program's import table.

## Homebrew corpus

The public homebrew corpus ([#2144](https://github.com/Jstar269/nakagawa-recomp/issues/2144)) lists
five PSPSDK samples and one SDL program of this project's own
([#5678](https://github.com/Jstar269/nakagawa-recomp/issues/5678)). Three samples ship in the pinned PSPDEV release;
`savedata-utility` and `utility-osk` come from a pinned commit of the PSPSDK repository, because the release leaves
them out. Build a guest ELF with the installed release:

```sh
python tools/homebrew_corpus.py build gu-cube --pspdev /usr/local/pspdev --out build/cube.elf
```

Use a new output path for each build. The tool checks the sample's source hashes and builds from a temporary
copy. The [corpus provenance](../tests/fixtures/homebrew_corpus/PROVENANCE.md) records the source pins and licences.

`smoke` takes programs the whole way: it builds each one, imports its `EBOOT.PBP` as a user would, builds the
package and runs it in the native player in a hidden window. It needs Linux with the native player build
dependencies, a Vulkan device and a display such as Xvfb. `fetch` is the only command that uses the network, and
only those two programs need it:

```sh
python tools/homebrew_corpus.py fetch --sources build/homebrew-sources
xvfb-run -a python tools/homebrew_corpus.py smoke --pspdev /usr/local/pspdev \
  --sources build/homebrew-sources --work build/homebrew-smoke
```

Name programs after `smoke` to run only those. Each run must last its set number of VBlanks (four to six seconds)
and present a frame. A program's other checks are: a picture that isn't blank; a scripted press that the program
reads and that changes a picture that stood still before it; sound in the device mix; and a save that is written,
stored and loaded back with the same size and first four bytes. The result goes to `result.json` in the work
folder. A failure names its stage and its boundary, such as an import that is missing or a refusal code. An entry
recorded as `KNOWN_FAIL` names its issue and the boundary it stops at. It is still run and shown, and the command
fails if the entry passes or stops somewhere else. `BLOCKED` (exit status 2) means that the computer lacks something
the smoke needs, such as a Vulkan driver that can open the game window.

The Linux native CI routes part runs `smoke` on `controller-basic` and `audio-polyphonic`
([steps](CI.md#native-gates-in-parallel-parts)). No hosted job runs it on the other programs yet.

The same part exercises `gu-cube` with a test of its own. With the pinned PSPDEV tools, the native player build
dependencies, Xvfb and a Vulkan device installed, run the same check offline:

```sh
NK_HOMEBREW_RUNTIME_REQUIRED=1 SDL_VIDEODRIVER=x11 PYTHON="$(command -v python)" \
  xvfb-run -a python -m unittest -v tools.test_homebrew_corpus.CorpusRuntimeSmokeTests.test_gu_cube_runtime_smoke
```

Use a supported Python and select the intended Vulkan ICD when several devices are installed. The test imports
the sample, validates the built package, and requires 120 accepted presents with a moving textured cube on the
expected background. It pauses the running sample once and requires a drawn pause menu and frames after it. A fresh profile must refuse the same PBP bytes under the wrong filename.

The table shows the results recorded in the corpus manifest.

| Program | Source | Smoke checks | Recorded result |
| :--- | :--- | :--- | :--- |
| `gu-cube` | `gu/cube` | first_frame, nonblank_frame | pass |
| `sdl-rect` | [`sdl-rect`](../tests/fixtures/homebrew_corpus/sdl-rect/main.c) (project) | first_frame, nonblank_frame | unmeasured |
| `controller-basic` | `controller/basic` | first_frame, scripted_input | pass |
| `audio-polyphonic` | `audio/polyphonic` | first_frame, audio_output | pass |
| `savedata-utility` | `savedata/utility` | first_frame, scripted_input, save_round_trip | unmeasured |
| `utility-osk` | `utility/osk` | first_frame, nonblank_frame | unmeasured |

The first three guest ELFs built from the pinned PSPDEV release on Ubuntu WSL at `8027a094c`
([build record in PR #2957](https://github.com/Jstar269/nakagawa-recomp/pull/2957)). At that revision, `gu-cube`
passed hosted Linux CI with 120 accepted presents
([CI job for PR #2957](https://github.com/Jstar269/nakagawa-recomp/actions/runs/45262935674/job/138021471023#step:50:1)).
A local `controller-basic` run at `753fa4bb` showed the expected neutral and held-Cross glyphs with 159 accepted
presents in each case ([controller run in PR #2997](https://github.com/Jstar269/nakagawa-recomp/pull/2997)).
On 2026-12-23, all five programs passed `smoke` in a local Ubuntu 24.04 container with a software Vulkan device
(lavapipe). A local run doesn't make a pass. A pass needs a hosted run, named in the manifest with its commit,
its environment, its checks and the CI step that repeats it. `gu-cube` passed the nightly run at `7edfd673c`
([CI job](https://github.com/Jstar269/Nakagawa-Recomp/actions/runs/51032626811/job/157560599655)).
On 2026-12-29, `controller-basic` and `audio-polyphonic` passed the
[hosted run](https://github.com/Jstar269/Nakagawa-Recomp/actions/runs/52426503635/job/162175516472) at `ec112982f`.
Both ran for 240 VBlanks. In `controller-basic`, all 10 pictures changed while the button was held.
The audio mix contained 3.89 seconds of sound with a peak of 21683.

## Title compatibility

The table lists the project's own test programs, the two showcase demos, the game the project is built around, and
selected retail discs (*Star Wars Battlefront: Elite Squadron* has a separate Windows row and Android row). Every disc takes the same steps in the player: add the `.iso`, **BUILD
PACKAGE**, **PLAY**; a disc with no title file gets a local Experimental profile when it is added. How far a game
then gets is what this table records. A disc that isn't listed here imports with a checklist of what is missing, and
stays **Untested** unless someone has seen it start (see [Status words](#status-words)).

| Title | State | What you see | Tracking issue |
| :--- | :--- | :--- | :--- |
| Nakagawa Display Smoke Fixture (`display-smoke-v1`) | Works | A moving striped test pattern drawn straight into the PSP framebuffer and shown through SDL3 and Vulkan, with one `sceDisplaySetFrameBuf` flip per frame. It can also run without a window (`mingw32-make display-smoke-run`). | [#110](https://github.com/Jstar269/nakagawa-recomp/issues/110), [#297](https://github.com/Jstar269/nakagawa-recomp/issues/297), [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Nakagawa Synthetic Allegrex Fixture (`synthetic-allegrex-v1`) | Works | `mingw32-make profile-zero-e2e` loads the project's own PSPDEV test program, built from `tests/fixtures/profile_zero/main.c` and checked byte for byte against the committed `tests/fixtures/profile_zero/prebuilt/SHA256SUMS` (in CI by the profile-zero steps of the `guest_fixtures` job, and locally whenever PSPDEV is installed). It validates the program image (`ProgramImage`), generates the AOT package without any HST code, and starts the production runtime without a window. For both of the project's manifests it checks the state at entry and exit, a scheduler worker thread with VBLANK and controller activity, a presented frame, an audio sample, and a save that is written and read back inside its own folder. This proves the test program runs; it doesn't show that a raw ISO can be imported. | [#309](https://github.com/Jstar269/nakagawa-recomp/issues/309) |
| Nakagawa Test Program (`pspdev-phase5-v1`) | Partially works | A small test program from the Nakagawa project, built from `tests/fixtures/pspdev_phase5` with PSPDEV/PSPSDK at the standard load address `0x08804000`. The project's own checks use it: the multi-manifest planner and the scheduler self-test (`mingw32-make sched-selftest`). It doesn't start from the player, because no package is built for it. The player lists it only in test runs (`--demo`), as a **Test program**. | [#309](https://github.com/Jstar269/nakagawa-recomp/issues/309) |
| Nakagawa Synthetic Title 2 Fixture (`synthetic-title2-v1`) | Works | The same project test program, loaded at a different supported address range (`0x090xxxxx`). The same `profile-zero-e2e` gate checks all seven cases through the program image, the AOT package, the production runtime, the GE and audio helpers, scheduling and input, and saving, with no title-specific branches in the shared core. | [#309](https://github.com/Jstar269/nakagawa-recomp/issues/309) |
| Nakagawa Showcase Demos (`showcase-scene-v1` / TEST00007, `showcase-breakout-v1` / TEST00008) | Partially works | Two PSP demos the project wrote itself: a lit, rotating, textured `sceGu` cube that answers the analog stick and buttons and plays `sceAudio` tones, and a Breakout game with a score, collision sounds and a `sceUtilitySavedata` high score. Both build the same way every time with PSPDEV/PSPSDK (`mingw32-make showcase`) and go through the analyzer, the generated AOT code, the production runtime and the guest services without any private input. `mingw32-make showcase-smoke` runs both without a window and checks the first-frame checkpoint, the scripted Cross press, audio submission, a non-empty frame, and either the 3D geometry counters (the cube) or a written save file (Breakout). The player lists both in the library's **TEST THIS DEVICE** row, apart from the user's games, and labels each **Showcase demo** (PR [#477](https://github.com/Jstar269/nakagawa-recomp/pull/477)). Their profile-zero acceptance is still declared `runnable: false` / `scaffold` in `assets/titles/showcase-scene.json` and `assets/titles/showcase-breakout.json`, and no open issue tracks promoting them yet. | [#309](https://github.com/Jstar269/nakagawa-recomp/issues/309) |
| *Hot Shots Tennis: Get a Grip* (UCUS-98701) | Playable | Full matches and Story Mode play in the player. The player identifies the disc from `PSP_GAME/PARAM.SFO` and decrypts its `EBOOT.BIN` and the three encrypted disc modules from your own disc with the built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); on the owner's disc the results match the known-good decrypted files byte for byte. PGD-protected data (an extra layer of encryption some games put on their data files) is read from your own disc image in memory, automatically, with no setting ([#4908](https://github.com/Jstar269/Nakagawa-Recomp/issues/4908)). Console-bound PGD files also need [your PSP's Fuse ID](SETUP.md#console-bound-content-your-psps-fuse-id). With those files and the title manifest that ships with the project (`assets/titles/hst-ucus98701.json`), the player and a public checkout build the package with the public backends and plays the game in the player (PRs [#473](https://github.com/Jstar269/nakagawa-recomp/pull/473), [#487](https://github.com/Jstar269/nakagawa-recomp/pull/487)). That is how the maintainer has played them, which is why the player rates it **Playable**; a 2026-10-27 measurement of two development builds from before v0.0.1, on a Ryzen 9 5900X shared with other work ([#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)), found 27.9 to 29.8 of the game's own 30 frames per second in matches and 29.2 to 29.6 in menus, and sound effects and text clicks can drop out while it loads. Its movies showed black in v0.0.1; v0.0.2 draws movie frames that go through a VRAM mirror, and on a private run of a 2026-11-06 build every sampled frame of the opening movie draws and changes ([#1049](https://github.com/Jstar269/nakagawa-recomp/issues/1049), closed 2026-10-28). For the game's own lettering, import the PGF fonts from your own PSP in **Settings > PSP FONTS** (or with `python tools/nk_cli.py fonts import <folder>`); public builds read them with the project-authored reader `src/rt/pgf_public.c` (PR [#474](https://github.com/Jstar269/nakagawa-recomp/pull/474)). A game that has no title file builds and starts the same way, from a local Experimental profile; how far such games get is tracked in [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308). The private full-build developer route (`tools/nk_manager.ps1 -TitleManifest`) reaches 3D match gameplay with sound. A one-frame glitch in skinned character models at the switch from the title screen to the main menu was fixed in [#822](https://github.com/Jstar269/nakagawa-recomp/pull/822) and no longer appears with the GPU presenter ([#69](https://github.com/Jstar269/nakagawa-recomp/issues/69), closed 2026-10-20). | [#69](https://github.com/Jstar269/nakagawa-recomp/issues/69), [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Super Stardust Portable* | Partially works | Plays its publisher and studio cards, the Memory Stick notice, loading, the main menu and difficulty select offscreen on the maintainer's own copy, through general fixes with no title-specific branch: the Allegrex rotates `rotr`/`rotrv` are executed as rotates ([#1584](https://github.com/Jstar269/nakagawa-recomp/pull/1584)); before that it showed only a black screen. It then used to stop by name at an unsupported vector maths (VFPU) instruction. On a private route on main `47b19b0f9` (the PSN release, NPUG-80221, with the Vulkan renderer, a deterministic clock and a script that presses only START and CROSS) it no longer stops there: it goes on to planet select and gameplay on the first planet, which, with the ship never steered, runs until Game Over; it then returns to its menus and starts a second game, with no stop in 70 seconds. Nothing past the first planet has been checked. That route doesn't measure speed; on `97c99e8bc`, a development build in the frame-rate test below, it ran at 30 frames per second in play, falling to 20 ([#3288](https://github.com/Jstar269/nakagawa-recomp/issues/3288)). | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308), [#326](https://github.com/Jstar269/nakagawa-recomp/issues/326) |
| *PAC-MAN Championship Edition* | Partially works | Reaches its title screen and menu in the interactive player, and plays a stage on the maintainer's own copy in the host runtime, through general fixes with no title-specific branch ([#552](https://github.com/Jstar269/nakagawa-recomp/pull/552), [#556](https://github.com/Jstar269/nakagawa-recomp/pull/556)). That evidence comes from the private route. It isn't proof on a real PSP, and it isn't full-game compatibility. It also saves, closes and resumes on that route: the game's own autosave is written, the window is closed, and a second launch on the same profile loads the save ([#1126](https://github.com/Jstar269/nakagawa-recomp/issues/1126), met 2026-10-28; recovery and real-PSP checks are not run). On a private route on main `64b50f568` (the PSP minis release, NPUZ-00125, with the Vulkan renderer, a deterministic clock and a state-qualified scripted route) it plays one game in each of its six modes, Championship Mode, Challenge Modes 1 and 2 and Extra Modes 1 to 3, from the mode menu until the last life is lost, then shows the Awards screen and returns to the mode menu each time; Highscores then lists a score for every mode, and Help & Controls and Awards open and close. Nothing stops by name in 60,000 vblanks. A game played to its time limit, and what only a player who survives sees on the way, hasn't been checked ([#3465](https://github.com/Jstar269/nakagawa-recomp/issues/3465)). | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308), [#1126](https://github.com/Jstar269/nakagawa-recomp/issues/1126), [#3465](https://github.com/Jstar269/nakagawa-recomp/issues/3465) |
| *Hot Shots Golf: Open Tee 2* | Experimental | On a private run it reaches its title overlay; nothing past that has been checked. The game loads its own Metrowerks CodeWarrior code overlays and runs them. BUILD GAME translates each overlay, and the runtime switches to the matching translation when the game invalidates the instruction cache ([#1581](https://github.com/Jstar269/nakagawa-recomp/pull/1581)). On a private bring-up run it loads its first overlay, swaps in the title overlay and runs the 120-second limit without a stop. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Wipeout Pure* (UCUS-98612, disc version 2.00) | Experimental | Builds and reaches a race on a private route. The three Sony kernel-mode drivers on the disc are left out by name, because Nakagawa doesn't run kernel-mode code ([#1581](https://github.com/Jstar269/nakagawa-recomp/pull/1581)). It sets VTimer handlers, which now run ([#1579](https://github.com/Jstar269/nakagawa-recomp/pull/1579)). Its Memory Stick handler assigns `fatms0:`. Nakagawa now accepts that call ([#2075](https://github.com/Jstar269/nakagawa-recomp/issues/2075)); before, the game stopped at boot. What a PSP returns for that call hasn't been measured. On a private route on a development build (`b2c7b7ab2`, the Vulkan renderer, the paced clock, scripted input on an empty Memory Stick) it goes through the language selection, the title screen and a new profile with its name entry into a Single Race, and races with the thrust held for about 50 seconds, with no stop, missing import or refused call. An earlier note here said its picture stopped changing after about 20 seconds; the captures point to the language selection waiting for a button, but that build was not run again. In that race, on a PC that was also running other builds, it drew 22.6 new game frames per second at full game speed: most frames took two VBlanks, so the race aims at 30, and about 41% of frames were late. On a later build (`620cdfe5e`), with the PC busier, it drew 16.2, an average of about 3.7 VBlanks per frame. The menus run at 30. Steering, a finished race, sound and saving a profile again haven't been checked. With a deterministic clock it ends during boot ([#4083](https://github.com/Jstar269/nakagawa-recomp/issues/4083)). | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308), [#2075](https://github.com/Jstar269/nakagawa-recomp/issues/2075), [#4083](https://github.com/Jstar269/nakagawa-recomp/issues/4083) |
| *Mega Man Maverick Hunter X* | Experimental | A user report on v0.0.1 says it stays on the save data screen ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1697)). That screen is its first-boot save check. The game finds no system data and asks a yes/no question. v0.0.1 put the message dialog's answer in the wrong field, so the game read "no" and tried to load the missing data again, forever. The fix ([#1597](https://github.com/Jstar269/nakagawa-recomp/pull/1597), landed with [#1602](https://github.com/Jstar269/nakagawa-recomp/pull/1602)) came after v0.0.1. With only that fix undone, current main shows the reported screen again. On a private route on current main, with an empty Memory Stick and again with the system data it saved there, it creates or loads its system data and goes through the title screen into the opening stage. That route was checked with both the software and the GPU renderer. Nothing past the opening stage has been checked, and neither has sound. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Mega Man Powered Up* | Experimental | A user report on v0.0.1 says it stays on the save data screen ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1696)). The cause is the same as for *Mega Man Maverick Hunter X*: v0.0.1 put the answer to the first-boot yes/no save question in the wrong field, so the game tried to load its missing system data again, forever. The same fix ([#1597](https://github.com/Jstar269/nakagawa-recomp/pull/1597), landed with [#1602](https://github.com/Jstar269/nakagawa-recomp/pull/1602)), applied alone to v0.0.1, gets it past that screen. On a private route on current main with the software renderer, it creates its system data and reaches the main menu. NEW GAME goes through style and difficulty select into the opening stage and its story scene. CONTINUE with no saved game goes back to the menu. Saving and loading a game, Construction, Challenge, the GPU renderer and sound haven't been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Half-Minute Hero* | Experimental | On a private route it goes through its menus, the name entry and the opening story, past its first chapter card into the first quest's castle and its pause menu. The v0.0.1 sweep had seemed to wait at that card, but its test script's later presses were being dropped ([#1579](https://github.com/Jstar269/nakagawa-recomp/pull/1579)). Nothing past the first quest has been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Archer Maclean's Mercury* | Experimental | A user report on v0.0.1 says it reaches gameplay with a very low frame rate and glitchy sound ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1598)). On a private route with the GPU renderer it goes through the menus and level select and plays the first levels, well below full speed. With the software renderer it stopped at its loading hourglass on v0.0.1, before any drawing; that hasn't been checked again. Sound hasn't been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Guilty Gear XX Accent Core Plus* | Experimental | A user report on v0.0.1 says it reaches gameplay with a low frame rate and no sound ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1595)). On a private route it reaches Arcade Mode fights, well below full speed. Sound hasn't been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *LUMINES* | Experimental | A user report on v0.0.1 says it reaches gameplay with a very low frame rate and drawing errors ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1593)). On a private route it plays a whole Challenge Mode game to the results screen, at a few frames per second. The drawing errors haven't been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *DJMAX Fever* | Experimental | A user report on v0.0.1 says it plays the intro movie and lets you make a profile, then stays on the first loading screen ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1592)). On a private route with the current development build it gets past that screen to the song list, where the song previews play. Playing a song hasn't been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *DJMAX Portable Hot Tunes* (Korean release) | Experimental | A user report on v0.0.1 says it plays the intro movie, then stays on the first loading screen ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1591)). The maintainer has no copy to check. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Prinny: Can I Really Be the Hero?* | Experimental | A user report on v0.0.1 says it reaches gameplay with correct sound and only small drawing errors around the sprites ([report](https://github.com/Jstar269/nakagawa-recomp/discussions/1590)). On a private route it plays the start of the first stage at full speed. Sound and the sprite edges haven't been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Star Wars Battlefront: Elite Squadron* (ULUS-10390) | Experimental | In [one Windows 11 test on December 4, 2026](RELEASE_NOTES_v0.0.4.md#what-was-checked-for-this-release) at `32bc8f466`, the Bespin ground battle played through at about 20 frames per second. This result does not establish how other missions or the Internet multiplayer menu behave on the current build. | [#4317](https://github.com/Jstar269/nakagawa-recomp/issues/4317), [#4320](https://github.com/Jstar269/nakagawa-recomp/issues/4320) |
| *LittleBigPlanet* (UCUS-98744) | Experimental | On disc version 2.00 it reaches the first tutorial level on a private route; nothing past the start of that level has been checked. It decrypts, builds and packages with no title-specific patch. Its first launch used to stop about 200 ms in, at a jump to a misaligned address. After general fixes to the stack pointer a tail call hands back to its caller ([#1905](https://github.com/Jstar269/nakagawa-recomp/pull/1905), [#1949](https://github.com/Jstar269/nakagawa-recomp/pull/1949)), a private route without a window reaches the first tutorial level on disc version 2.00. Scripted routes can now hold the analog stick ([#1956](https://github.com/Jstar269/nakagawa-recomp/pull/1956)). Disc version 1.00 creates more than 128 semaphores, event flags and lightweight mutexes while it loads. Nakagawa used to refuse the ones past 128, which the game logged as errors, and now it doesn't ([#2258](https://github.com/Jstar269/nakagawa-recomp/pull/2258)). With a save it made itself, disc 1.00 plays its intro and reaches the first tutorial area. Given a save made by disc 2.00, it stays on its loading screen and keeps re-reading two archive entries; whether a PSP does the same hasn't been checked. For disc version 2.00 only, Nakagawa ships an Ace package with 60 FPS game logic: an optional switch on the game's page, off by default and tagged Experimental. On a private route, on a PC that wasn't idle, an earlier version of it (0.5.0-pre9) held 60 logic updates a second at the start of the first story level except in two short heavy scenes, where the game plays at half speed for under a second. The shipped version (0.5.0-pre10) adds twelve sites and hasn't been measured at that rate: its one run, on a busier PC, played the level slower than the game. Gadgets and mechanisms other than the emitter, the camera's follow and the music's fade aren't adjusted yet, so with the switch on they can differ from a PSP. [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#9102-littlebigplanet-ucus98744-lbptimingnative_60hz) says what was measured and what is not covered. | [#1892](https://github.com/Jstar269/nakagawa-recomp/issues/1892), [#1931](https://github.com/Jstar269/nakagawa-recomp/issues/1931), [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Macross Ultimate Frontier* (Japanese release) | Experimental | A user report, on a version it didn't name, says it shows nothing. The game hands each frame's drawing to the graphics engine through a display-list call (a GE SIGNAL CALL), which Nakagawa logged but didn't follow, so nothing was drawn. With display-list jumps, calls and returns followed ([#2095](https://github.com/Jstar269/nakagawa-recomp/pull/2095)), a private route draws the publisher and studio logos, the title screen, the main menu and the start of its attract demo with no title-specific branch. A private census of the VFPU instructions on its route now passes, with `vus2i.s/.p` measured on a PSP-3000 (`PSP-VFPU-VUS2I-001`); the route itself hasn't been re-run since. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308), [#326](https://github.com/Jstar269/nakagawa-recomp/issues/326) |
| *Armored Core 3 Portable* (NPUH-10023) | Experimental | A user report, on a version it didn't name, says it shows nothing. On a private route with the current development build it plays its opening movie and reaches the title screen, the first-start option menu and the pilot name entry, which takes input; there was no stop in about 8 minutes. Early on it opens the Memory Stick as a raw device for writing, which Nakagawa refuses by name, and the game carries on. Nothing past the name entry has been checked, and neither has sound. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Ridge Racer 2* (European release) | Experimental | A user report, on a version it didn't name, says it draws something and then stops. On a private route with the current development build it goes through the loading mini-game, the intro movie and the name entry to a race. Nothing past the start of that race has been checked, and neither has sound. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| *Puzzle Bobble Pocket* (ULJM-05011) | Experimental | The project's light test title: a small 2D game that draws 60 frames per second. On a private route on a development build (`620cdfe5e`, the Vulkan renderer, scripted input on an empty Memory Stick) it goes from its save notice through the logo, the title screen and the mode, round and character menus into a single game, and plays about a minute of aiming and firing, with no stop, missing import or refused call. With the paced clock it drew 59.8 new game frames per second at full game speed, one VBlank per frame for all but a handful of frames; two runs of the route with a deterministic clock match at every replay checkpoint. On a Retroid Pocket Duo (Android 16), from a package built on the PC, it held 59.9 to 60.0 in play at full speed; starting it there needed a workaround for a launch bug that has been fixed since ([#4068](https://github.com/Jstar269/nakagawa-recomp/issues/4068)); the device run has not been repeated with the fix. Sound was not listened to, and nothing past the second round has been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308), [#4068](https://github.com/Jstar269/nakagawa-recomp/issues/4068) |
| *LocoRoco* (UCUS-98662) | Experimental | The project's 60 frames per second test title. On a private route on a development build (`620cdfe5e`, the Vulkan renderer, scripted input on an empty Memory Stick) it goes through the language selection, the title screen and a new game into the first level, and rolls and jumps in it for nearly two minutes, with no stop or refused call. With the paced clock, on a PC that was also running other builds, it drew 59.7 to 59.9 new game frames per second at full game speed: one VBlank per frame for 99.8% of frames. The first time it needed a Vulkan pipeline that was not in the cache, one frame took 416 ms ([#4076](https://github.com/Jstar269/nakagawa-recomp/issues/4076)); with the pipeline cached the longest frame was 34.5 ms. On a Retroid Pocket Duo (Android 16), from a package built on the PC, it held 59.8 to 60.0 in play at full speed, one VBlank per frame; starting it there needed a workaround for a launch bug that has been fixed since ([#4068](https://github.com/Jstar269/nakagawa-recomp/issues/4068)); the device run has not been repeated with the fix. The disc's network library imports `sceHttp` calls Nakagawa does not have; none was called. Sound was not listened to, and nothing past the first level's first tutorial prompt has been checked. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308), [#4076](https://github.com/Jstar269/nakagawa-recomp/issues/4076), [#4068](https://github.com/Jstar269/nakagawa-recomp/issues/4068) |
| *Gran Turismo* (UCUS-98632) | Experimental | One test, on Android: built on Windows from `b903b0e6f` as an unchanged export and imported on one phone with the debug APK of the same commit, it started and reached its legal notice, seen once in screenshots. No button was pressed and sound was not checked; nothing past that screen has been checked on Android ([what was seen](ANDROID_DEVELOPMENT.md#build-the-package-on-the-pc-experimental)). | [#3444](https://github.com/Jstar269/nakagawa-recomp/issues/3444) |
| *Star Wars Battlefront: Elite Squadron* (ULUS-10390) | Experimental | One test, on Android: built on Windows from `b903b0e6f` as an unchanged export and imported on one phone with the debug APK of the same commit, it started and reached its title screen, seen once in screenshots, which drew 11.6 frames per second over eight seconds. No button was pressed and sound was not checked; nothing past that screen has been checked on Android ([what was seen](ANDROID_DEVELOPMENT.md#build-the-package-on-the-pc-experimental)). | [#3444](https://github.com/Jstar269/nakagawa-recomp/issues/3444), [#4578](https://github.com/Jstar269/nakagawa-recomp/issues/4578) |
| Any other commercial game (not listed above) | Untested | A valid PSP disc image that isn't listed imports with the **Not tested yet** badge, which only means no one knows yet how well it runs. The player reads `PSP_GAME/PARAM.SFO` directly to show the title and disc ID for UMD and PS Store images (PR [#426](https://github.com/Jstar269/nakagawa-recomp/pull/426)), never an update SFO or the volume ID. The game card says compatibility is unknown. The player decrypts an encrypted executable or module from your own disc; when it can't, the card names the file (`ENCRYPTED_EXECUTABLE` or `ENCRYPTED_MODULE`) with the reason and the per-game folder where a decrypted copy from your own disc can go ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). Console-bound PGD files also need [your PSP's Fuse ID](SETUP.md#console-bound-content-your-psps-fuse-id). **BUILD GAME** builds a package for a retail disc with the public backends, and the build report lists what still isn't supported (PR [#473](https://github.com/Jstar269/nakagawa-recomp/pull/473)). It translates the game's own modules from its disc (`.prx` files under `PSP_GAME`) along with the main program, each placed in memory when the game loads it, so their startup code runs as the game's code; a module the runtime replaces completely is left to the runtime, and a module that can't be prepared stops the build by name. Play stays off until a valid package exists, because an experimental game never starts from a developer runtime (PR [#483](https://github.com/Jstar269/nakagawa-recomp/pull/483)). Games beyond the listed ones are tracked under [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308). Images that aren't PSP discs are refused. | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |

## For maintainers

The rest of this page is the evidence behind the tables above, for maintainers and contributors: the count of
title-specific patches, the release performance baselines, the whole-library build and its scripted-input test, the
subsystem table, how to build a whole collection, and the library sweep scoreboard.

Hot Shots Tennis runs with 0 title-specific compatibility patches today, as `python tools/compat_overrides.py --debt-census` counts them: the census counts only the entries marked as temporary compatibility patches, it lists none of them as active, and each run's log still names every one that fired in its `COMPAT_PATCH_REPORT` lines. Under the Hot Shots Tennis profile (`--profile=hst`) the code generator no longer puts any hand-written body in place of the game's own functions: the table of such bodies (`HST_CUSTOM_STUBS` in `tools/codegen_hst_stubs.py`) holds 0, down from 8. The four allocator bridges are gone: the game's own `_malloc_r` (`0x00010738`), `_free_r` (`0x0000f538`), `_memalign_r` (`0x000101c4`) and `_realloc_r` (`0x00013524`) run as written and keep their block headers in the game's memory, where they used to be handed to a heap the runtime owned. The four native copy and fill bodies are gone: the game's own routines at `0x00011090`, `0x000110dc`, `0x000114c0` and `0x000114a8` run as written, where the generator used to put the host's `memmove` and `memset`.

That does not mean the profile names no title address. It still lists three entry roles for the analyzer (`HST_ENTRY_ROLES` in `tools/compat_overrides.py`), down from nine: each marks an address inside a function as a point the game can resume at and names the function that owns it, and the code there is translated from the game's own instructions. The other six marked small functions that the game reaches only through a pointer as callable. They are gone because the analyzer finds such a function from the game's code on its own; a private analysis of the title with the nine roles turned off found all six that way and none of the three resume points, so those three stay until there is evidence about whether the game reaches them while it runs. That list and the rest of the retirement work are tracked in [#363](https://github.com/Jstar269/nakagawa-recomp/issues/363). This is the live count; the release notes keep the count each release shipped with.

## Release performance baselines

Starting with v0.1.0, this section holds the frame rates and frame delivery times measured on
each release candidate. The [first candidate measurements](https://github.com/Jstar269/Nakagawa-Recomp/issues/2750)
are pending.

| Game | Timed gameplay window |
| --- | --- |
| Hot Shots Tennis: Get a Grip (USA) | From the first controllable serve of a fixed exhibition to the settled score after the third point. |
| LittleBigPlanet (USA, disc version 2.00) | From first control in Walkabout to its level-completion scoreboard. |

Record Authentic and each Ace package under test separately. Each result identifies the
release and commit, disc revision, route, mode and timing package, CPU, GPU, OS and driver,
display refresh rate, resolution, VSync and other presentation settings. Include host load,
cache condition and the number of accepted runs.

Report game FPS as measured by [framebuffer flips](DEBUGGING.md#sr_perf-subsystem-attribution).
The counter counts the first guest framebuffer presented and each later present with a changed
guest framebuffer address. A repeated address adds no flip, so draws that reuse one buffer can
go uncounted. That is the count the log-reading `tools/perf_attribution.py` gives. `SR_PERF`'s own
`new_frames` column also counts a present of the same framebuffer when the game drew into it
since, so the two can differ for such a game: say which one you report, and do not compare one
with the other. For each run, divide the number of flips in the window by the wall-clock seconds
between its guarded start and end. Include the start and exclude the end. Use only intervals
between successive flips with both endpoints inside the window. Report the range of per-run FPS
and each run's median and 95th-percentile interval in milliseconds. For the median, average the
middle pair when the count is even. For p95, sort the intervals and use rank
`ceil(0.95 × count)`, starting at one. The
[release baseline command](DEBUGGING.md#the-release-baseline-in-one-command-2750) prints the finished rows.

## Whole library

The maintainer builds a whole library of their own discs with `tools/library_build.py` (see
[Building a whole collection](#building-a-whole-collection)), and `tools/compat_table.py` turns that private record
into the summary below. The summary holds counts only: no titles, disc IDs, file names or hashes. The tool refuses
to write one that carries any of them.

Prepare the candidate's private release plan from the expected corpus before running the sweep. Then update this
checkout's table with the manifest and plan.

```text
python tools/compat_table.py library-build.json --release-plan release-plan.json --write-doc docs/COMPATIBILITY.md
```

The [exporter](../tools/compat_table.py) documents the plan fields. It checks the candidate commit, every
attempt's recorded settings, and the expected sources and image hashes before replacing the table. Keep the
manifest and plan private. For an older or partial report, use standard output or a separate local file.

Each disc is counted in the first tier it fails to pass:

| Tier | Meaning |
| :--- | :--- |
| Does not build | The build stopped (analysis, code generation, compiling or packaging), ran past its time budget, or left no report. |
| Builds, no frame in its first launch | The package was built, but its first launch submitted no frame before it stopped or its time ran out. |
| Draws frames | Its first launch submitted at least one frame. |
| Reaches menus | Scripted input reaches the game's menus. |
| Reaches gameplay | Scripted input reaches gameplay. |
| Playable start to end | Checked from start to end. |

The last three tiers need scripted-input checks, which the library build doesn't run yet, so they show **not
measured**. The first launch has no input and a fixed time limit, so a game that waits for a button press on its
title screen still counts as **Draws frames**.

Each disc is also checked against the [Redump](https://redump.info/) PSP list: the whole image (the expansion, for
a `.cso`, `.zso` or `.chd`) is hashed with SHA-1 and CRC32 on the PC that adds it and compared with the list.
Nakagawa ships Redump's list in [`assets/redump/`](../assets/redump/PROVENANCE.md) (the datfile dated 2026-11-12
16-02-53: 3,546 discs, with the disc IDs of 3,541 of them), so the check works with no setup. A list you import
takes precedence over the bundled one. Nothing is uploaded, and nothing downloads a list: the bundled list is a
file beside the player, and an import copies a file you chose. Each check says which list it used and that list's
date (the player's developer log, and the output of `nk_cli.py bringup` and `library_build.py`).

| Disc check | Meaning |
| :--- | :--- |
| Verified retail | The image's hash matches a retail disc in the list. |
| Unlisted copy | The disc ID is a retail disc's (one the list names, or one a verified image in the same library carries), but the image's hashes match no dump of it in the list. The list covers UMDs, not PlayStation Store copies, so an untouched store copy gets this label. So does a damaged or incomplete dump, or a changed copy (a fan translation, a patch, a trimmed image); the check can't tell which. If you dumped it from a UMD, dump the disc again and check it. |
| Unknown | Neither: the image is not in the list. That does not make it bad; it is only not shown to be retail. |
| Not checked | No list was found (a build without the bundled list, and nothing imported), the list could not be read, or the image wasn't hashed. |

The **Verified retail** column is the library's compatibility figure. Unlisted and unknown images are counted
beside it. Redump's current PSP list names the disc IDs of almost every disc in `<serial>`, so an image of a
listed disc whose hashes match no dump of it is labelled **Unlisted copy** on its own. An older list without `<serial>` entries (Redump's exports
before its move to `redump.info`, such as the 2026-06-13 list the summary below was made with) names no disc
IDs; with one, such an image is **Unlisted copy** only when its retail disc is verified in the same library, and
otherwise **Unknown**. Unknown means the image isn't shown to be a retail dump; it doesn't mean the image is
modified or bad. A summary names the settings its discs were run with
(the commit, the time budget per disc and the first launch's time limit), and two summaries are compared only where
those match.

**October 31, 2026 sweep:** The archived summary below counts 755 disc images. Of those, 753 built
successfully and two did not. The startup check can only run after the game's package is ready.
The original block is shown unchanged below; it calls unlisted copies **Modified**. [Issue #4090](https://github.com/Jstar269/Nakagawa-Recomp/issues/4090)
tracks correcting or replacing it.

<!-- compat-table:begin (generated by tools/compat_table.py; do not edit) -->

Whole library, 2026-10-31: 755 disc images counted. 755 built from an unrecorded commit, with an unrecorded time budget and an unrecorded launch time.
`tools/library_build.py` gives each disc one hidden first launch with no input.

Disc verification compared each whole image with a Redump PSP list (3,500 discs, version 2026-06-13 08-01-46).
That list names no disc IDs, so an image counts as **Modified** only when its retail disc is verified in the same library. A lone fan translation counts as **Unknown**: unknown means not shown to be retail, not modified.

The **Verified retail** column is the library's compatibility; modified and unknown images are counted beside it, apart.

| Tier | Verified retail | Modified | Unknown | Not checked | All |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Does not build | 1 | 0 | 1 | 0 | 2 |
| Builds, no frame in its first launch | 365 | 1 | 35 | 0 | 401 |
| Draws frames | 326 | 0 | 26 | 0 | 352 |
| Reaches menus | not measured | not measured | not measured | not measured | not measured |
| Reaches gameplay | not measured | not measured | not measured | not measured | not measured |
| Playable start to end | not measured | not measured | not measured | not measured | not measured |
| **Counted** | 692 | 1 | 62 | 0 | 755 |

Not counted: 112 not built yet in this run, and 1 copy of a disc already counted.

Where they stop, by named cause ([`FAILURE_CODES.md`](FAILURE_CODES.md)):

| Tier | Cause | Discs | Issue |
| :--- | :--- | ---: | :--- |
| Does not build | `ANALYZER_VARIABLE_IMPORTS_UNSUPPORTED` | 1 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Does not build | `GUEST_MODULE_FORMAT_UNSUPPORTED` | 1 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `LAUNCH_TIMEOUT` (still running when its first launch ended) | 186 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `UNSUPPORTED_IMPORT` | 119 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `LAUNCH_FAILED` | 36 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `UNRESOLVED_DISPATCH_TARGET` | 25 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `UNSUPPORTED_INSTRUCTION` | 15 | [#326](https://github.com/Jstar269/nakagawa-recomp/issues/326) |
| Builds, no frame in its first launch | `MODULE_SELF_UNLOAD_BEFORE_FRAMEBUFFER_SETUP` | 13 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `EXITED_ZERO_BEFORE_FRAMEBUFFER_SETUP` | 6 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Builds, no frame in its first launch | `NO_FRAME_SUBMISSIONS` | 1 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Draws frames | `LAUNCH_TIMEOUT` (still running when its first launch ended) | 203 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Draws frames | `UNSUPPORTED_IMPORT` | 71 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Draws frames | `LAUNCH_FAILED` | 42 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Draws frames | `UNRESOLVED_DISPATCH_TARGET` | 15 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Draws frames | `UNSUPPORTED_INSTRUCTION` | 14 | [#326](https://github.com/Jstar269/nakagawa-recomp/issues/326) |
| Draws frames | none named | 7 | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |

<!-- compat-table:end -->

### A scripted-input test, November 2026

The table above has no scripted input yet. A separate automated test, the maintainer's frame-rate sweep of
2026-11-28 and 29, ran development builds on their own games one after another under the Vulkan renderer, about two
minutes each, with a script that presses START and then CROSS three times, one press a second, and repeats that
every four seconds, and judged how far each got from framebuffer snapshots. It is not the library build: it ran part
of the library, its results were judged from those snapshots rather than written by `tools/compat_table.py`, and it
counts nothing past reaching gameplay. Its sources were main `806208300` and, for its first rounds, `97c99e8bc`:
main `fe28ec56d` plus the first version of the change in
[#3229](https://github.com/Jstar269/nakagawa-recomp/pull/3229), which landed revised as `fa171fb06`.

By 2026-11-29 16:29 EST it had run 279 disc images and downloads, and 72 of them reached gameplay: 68 different
games, as four are there twice (from two regions, or as a disc and a download). Of the 174 results from main
`806208300`, 48 are gameplay, and of the 105 from `97c99e8bc`, 24 (some titles first run on `97c99e8bc` were run
again on main, and only the later result counts). Few of the 68 have been checked any further (the title table above
lists those), none is playable yet, and about one in five of the 72 ran slowly. The test was still running, so its
later counts are higher. The [showcase video](https://youtu.be/mddOVOH1U6g) shows 16 of the 68.

## Subsystem compatibility

Each row comes from the maintained engineering contracts and the live GitHub issues. Unsupported operations
usually stop at a named point. SAS reverb in four-channel output logs a warning and lets the game continue
([#3413](https://github.com/Jstar269/nakagawa-recomp/issues/3413)).

| Subsystem | State | Current capability & boundaries | Tracking issue |
| :--- | :--- | :--- | :--- |
| Graphics / GE | Partially works | Frames and in-game 3D scenes are drawn with SDL3 and Vulkan, with a software rasterizer as a fallback; drawing straight to the framebuffer is checked by `display-smoke-v1`. A vertex with a non-finite clip position, screen position or lit colour (NaN or infinity) is dropped on both rasterizer paths and counted (`GESTAT+ ... nonfinite=`, `GEGPU stats: ... nonfinite=`), instead of being drawn from a host `(int)NaN` conversion or handed to the Vulkan clipper as a NaN `gl_Position`, because what the PSP's GE does with such a vertex hasn't been measured. Both paths share one rule (`ge_vtx_finite`), applied where vertices are captured, so it also covers through-mode and patch/spline inputs that have no earlier per-vertex check. A finite through-mode or patch/spline position more than 2^24 pixels from the origin is dropped and counted the same way (`GESTAT+ ... unrepresentable=`): the software rasterizer's integer coverage arithmetic cannot hold it, and what the GE does with it hasn't been measured either. Those vertices come from out-of-range arc-sine inputs reaching the bone matrices. On PSP-3000 hardware, 12 sampled out-of-range words were measured to return the same signed invalid NaN as the shared runtime helper (the two in-range endpoints return themselves) ([#69](https://github.com/Jstar269/nakagawa-recomp/issues/69)); the GE's own handling of the resulting non-finite vertex stays unmeasured. The one-frame skinned-character glitch at the switch to the main menu was fixed in [#822](https://github.com/Jstar269/nakagawa-recomp/pull/822) (traced to the VFPU3 compare decode; [#69](https://github.com/Jstar269/nakagawa-recomp/issues/69) closed 2026-10-20). Vertex transform and lighting on the GPU exists only as an opt-in developer route (`SR_GPU_TNL=1`, off by default); making it the default waits on GE correctness and CPU cost measurements ([#318](https://github.com/Jstar269/nakagawa-recomp/issues/318)), and a real-PSP pixel and command conformance corpus is not finished ([#343](https://github.com/Jstar269/nakagawa-recomp/issues/343)). | [#69](https://github.com/Jstar269/nakagawa-recomp/issues/69), [#318](https://github.com/Jstar269/nakagawa-recomp/issues/318), [#343](https://github.com/Jstar269/nakagawa-recomp/issues/343) |
| Audio output (SAS / ATRAC3 / Host Audio) | Works | Public builds play sound through the default audio device with SDL3 ([#301](https://github.com/Jstar269/nakagawa-recomp/issues/301)); with no device connected, the game runs silently. An unsupported ATRAC codec type is refused with `0x80630004` (`ATRAC_ERROR_INVALID_CODECTYPE`), and allocating when no slot is free returns `0x80630003` (`ATRAC_ERROR_NO_ATRACID`) ([#281](https://github.com/Jstar269/nakagawa-recomp/issues/281), [#322](https://github.com/Jstar269/nakagawa-recomp/issues/322)). SAS voice volumes can be negative. Mix gain for existing audio must be 0 to `0x1000` per side (PSP-SAS-003). PPSSPP 2.0 passes those gains to the mixer without that check. At the Hot Shots Tennis title logo, the measured level was within about 0.5 dB of a PSP-3000 capture, though the samples differed ([#2158](https://github.com/Jstar269/nakagawa-recomp/pull/2158), [#2135](https://github.com/Jstar269/nakagawa-recomp/issues/2135)). | [#301](https://github.com/Jstar269/nakagawa-recomp/issues/301), [#2135](https://github.com/Jstar269/nakagawa-recomp/issues/2135), [#322](https://github.com/Jstar269/nakagawa-recomp/issues/322) |
| Controller input & remapping | Partially works | SDL3 finds connected gamepads, and you can move around the library with them. The Controller Settings screen (`VIEW_CONTROLLER_SETTINGS`) lets you remap the 14 digital PSP controls and the analog stick, warns about conflicts, sets the dead zone and trigger threshold, shows a live input monitor, walks you through stick and trigger calibration, and saves each change safely as it is made (PRs [#455](https://github.com/Jstar269/nakagawa-recomp/pull/455), [#465](https://github.com/Jstar269/nakagawa-recomp/pull/465)). The running game window uses the saved profile (PR [#437](https://github.com/Jstar269/nakagawa-recomp/pull/437)). The same versioned file can also hold a map for one disc, keyed by its disc ID (profile schema 2; a schema 1 file still loads unchanged). The selected library card and Controller Settings both offer “use the global mapping” or “custom mapping for this game”, so two games in one session can use different mappings without editing a global file ([#520](https://github.com/Jstar269/nakagawa-recomp/issues/520)). A disc with its own mapping starts with that mapping as its `NK_INPUT_PROFILE`; a runtime started outside the player still uses the global profile. An invalid entry for one game refuses the whole profile with a message and falls back to the safe default mapping, just as an invalid global profile does. Profile schema 3 adds keyboard bindings, and the running game window reads its keyboard keys from the same profile; a schema 1 or 2 file loads with the default keys. Profile schema 4 adds the analog stick's four directions to the keyboard bindings (default I, K, J and L for up, down, left and right), and the running game pushes the stick to its edge while one is held; a schema 3 file loads with those defaults, except that a direction stays unbound when its default key is already one of that file's button keys. The Controls page shows and changes every key, stick included, and saves each change as it is made ([#1467](https://github.com/Jstar269/nakagawa-recomp/pull/1467)), Profile schema 5 adds an optional `aim` member (`mouse`, `sensitivity`, `invert_x`, `invert_y`, `smoothing`) that lets mouse movement drive the PSP analog nub: off by default, and the pointer is grabbed only while it is on and the game has the input. The Controls page sets it: with Keyboard shown, **Mouse aim** under the stick card opens its switch, speed, smoothing and the two inversions, for the global mapping or one game's own, and saves each change as it is made ([#1791](https://github.com/Jstar269/nakagawa-recomp/issues/1791)). A schema 1 to 4 file loads with aiming off. Profile schema 6 lets the keyboard bindings name the mouse buttons (`mouse:left`, `mouse:middle`, `mouse:right`, `mouse:x1`, `mouse:x2`), so a click can press a PSP button or push the stick; no default binds one, a click the overlay, a menu or the on-screen keyboard had is never held for the game, a touchscreen tap or a pen is not a click, and a focus loss lets go of every mouse button. The Controls page shows a mouse button that is bound, but it can only be bound in `input_profile.json` for now. Profile schema 8 lets the controller's second stick press one PSP button per direction, set with **Second stick** under the stick card with Controller shown: off by default, with its own dead zone and press point. Mouse movement can press the same buttons instead of moving the stick; the pointer is grabbed for that only once a direction has a button. The game reads ordinary button presses, and a direction held as the window loses the focus or the controller is unplugged is let go. A controller is set up in the player's own screens only: the pause menu's Controls page lists the bindings and doesn't change them. | [#520](https://github.com/Jstar269/nakagawa-recomp/issues/520) |
| Save data (`sceUtilitySavedata` / Memory Stick) | Partially works | `sceUtilitySavedata` writes and reads save files in a local folder. `sceIoDevctl` partly supports the Memory Stick for `ms0:` and `fatms0:`, enough to report its capacity and cluster layout. Ordinary `ms0:` file access and saves share one Memory Stick ([#334](https://github.com/Jstar269/nakagawa-recomp/issues/334), done). A save is one transaction over all its files, with a journal: a save that fails keeps the whole previous one, and one stopped by a crash or power loss is rolled back or finished at the next savedata call, never left half old and half new. That needs a file system that renames atomically and orders its metadata (NTFS, ReFS, ext4 and the like); on FAT32, exFAT or a network share a save interrupted by power loss may instead be left untouched and refused until it is repaired by hand. A save gives the CPU to a stronger game thread, such as a sound thread, between its writes, so sound keeps playing while it saves; meanwhile another savedata call is refused until the save ends (a project choice; the PSP's answer is unmeasured), and a run that is stopping lets the save finish first, for up to 5 seconds of game time; past that, or if the saving thread is ended, the save is left to its journal and rolled back or finished at the next savedata call ([#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)). A load whose data does not fit the game's buffer is refused rather than cut short. A save that does not exist reports no data, and a save folder without its `PARAM.SFO` reports damaged data before its data file is looked at, with the codes a PSP returns as recorded by pspautotests (`tests/utility/savedata`); `DELETE` removes such a folder. For `AUTODELETE`, `DELETEDATA`, `ERASE` and `ERASESECURE` of a save that does not exist, and for what `FILES`, `AUTOLOAD`, `READDATA` and `READDATASECURE` leave in the game's fields, the runtime follows one PSP-3000 capture that is not yet accepted (`PSP-HLE-SAVEDATA-NODATA-001` in [HARDWARE_ORACLE.md](HARDWARE_ORACLE.md)). What a PSP returns for `DELETE` (mode 10) of a save that does not exist is unmeasured. The list modes (`LISTLOAD`, `LISTSAVE`, `LISTDELETE`) show their rows in the game window and the player chooses one; an overwrite and a delete are confirmed first, with the cursor on No. In a run nobody is watching (a hidden window, a headless presenter or a scripted run) they act on the row the dialog's cursor starts on, chosen by the game's `focus` field, and log which one: `LISTDELETE` deletes nothing unless `SR_SAVEDATA_LIST_SELECT=<save name>` picks a row, and a `LISTSAVE` over an existing save keeps the replaced version in the save folder (as a hidden `.nakagawa-kept-*` file). So does a save onto a row the list showed as "Unavailable". Each such save keeps a copy of its own: the first and the newest three stay, one between them is deleted, and the game window says so ([#6008](https://github.com/Jstar269/nakagawa-recomp/issues/6008)). Listings come back in name order, with every time taken from the save and shown in the console's time zone, so they are the same on every computer; a save is dated by the PC's clock, also after fast forward or a pause. The secure modes (`MAKEDATASECURE`, `READDATASECURE`, `WRITEDATASECURE`, `ERASESECURE`) store the same unencrypted files as the ordinary modes, because this project does not implement save encryption (PPSSPP's source does): a save written here is plain files that PPSSPP reads when they are unencrypted, though no per-title exchange check has been run, and it is not in the form a PSP reads, and an encrypted save copied from a PSP is refused, never loaded as garbage, overwritten or deleted ([#1387](https://github.com/Jstar269/nakagawa-recomp/issues/1387)). The game only gets an error for a refused save, so the game window also says so in a short message, once for each save: an encrypted one ([#4948](https://github.com/Jstar269/nakagawa-recomp/issues/4948)) or one that save recovery refused ([#4850](https://github.com/Jstar269/nakagawa-recomp/issues/4850)). | [#334](https://github.com/Jstar269/nakagawa-recomp/issues/334), [#1387](https://github.com/Jstar269/nakagawa-recomp/issues/1387) |
| Video / FMV / PSMF (`scePsmf`, `sceMpeg`) | Partially works | When a game loads its translated movie player (`libpsmfplayer.prx`) at run time, its calls go to that player once it starts. The same rule lets the game run its own `mpeg.prx`. If the game loads its player at a fixed address, the built-in player still handles movies by default. The open [PR #5851](https://github.com/Jstar269/nakagawa-recomp/pull/5851) would change that. The built-in player also serves games without a translated player and the project's tests. It reads the movie, queues pictures and sound, and plays H.264 video and ATRAC3plus audio. A dry audio track reports no data. Windows uses Media Foundation for H.264 and other builds use FFmpeg ([#1263](https://github.com/Jstar269/nakagawa-recomp/pull/1263)). A movie whose frames go through a VRAM mirror showed black in v0.0.1; v0.0.2 reads and writes movie frames through the mirrors, which `mingw32-make psmf-media-selftest` checks ([#1049](https://github.com/Jstar269/nakagawa-recomp/issues/1049)). The PSMF MPEG-PS parser was hardened with independent PES and pack fixtures ([#288](https://github.com/Jstar269/nakagawa-recomp/issues/288)). Still open: checking the MPEG YCbCr, colour conversion and PCM behaviour against the PSP ([#302](https://github.com/Jstar269/nakagawa-recomp/issues/302)), matching audio and video timing ([#279](https://github.com/Jstar269/nakagawa-recomp/issues/279)), and checking playback through the remaining games' own players ([#286](https://github.com/Jstar269/nakagawa-recomp/issues/286)). | [#279](https://github.com/Jstar269/nakagawa-recomp/issues/279), [#286](https://github.com/Jstar269/nakagawa-recomp/issues/286), [#288](https://github.com/Jstar269/nakagawa-recomp/issues/288), [#302](https://github.com/Jstar269/nakagawa-recomp/issues/302) |
| System fonts & Typography (`sceFont`, `libfont.prx`, PGF) | Partially works | The player's screens use the project's open fonts; no proprietary font ships with it. The [Experimental updater import](SETUP.md#your-own-firmware) reads only the 18 named PGFs on explicit request from an added disc or a loose updater ([#4314](https://github.com/Jstar269/nakagawa-recomp/issues/4314)). It reads updaters up to version 6.61 and has synthetic coverage only. You can also import the Sony PGF font files (`jpn0.pgf`, `ltn0.pgf`) from your own PSP with `python tools/nk_cli.py fonts import <folder>` ([#300](https://github.com/Jstar269/nakagawa-recomp/issues/300)); public builds draw them through the project-authored reader `src/rt/pgf_public.c` (PR [#474](https://github.com/Jstar269/nakagawa-recomp/pull/474)). The reader also draws composite glyphs (row order 3, where one record names three characters to overlay) and accepts the revision and shadow-map variants the public PGF format description covers ([#521](https://github.com/Jstar269/nakagawa-recomp/issues/521)). Each of the 16 Latin font indices can now have its own imported file ([#1142](https://github.com/Jstar269/nakagawa-recomp/issues/1142)), and the project's own PGF fonts open and draw in a game's own font library ([#1055](https://github.com/Jstar269/nakagawa-recomp/issues/1055)). For glyph lookup the reader uses ranges when the first compressed character-map subtable has ranges. It skips the second subtable. A populated shadow map requires 16-bit entries. An empty shadow map allows a declared entry width of 0 or 16 bits. The composite overlay rule and metric contract still await confirmation on a real PSP. The project-authored open-font to PGF converter (`tools/ttf2pgf.py`, [#313](https://github.com/Jstar269/nakagawa-recomp/issues/313)) makes the project's own fonts. The game's translated `libfont.prx` starts through `sceKernelStartModule`, and the game's own code decides when the library is ready: `sceKernelLoadModule` does not set that. An uncatalogued game's own `libfont.prx` from its disc is translated by **BUILD GAME** like a manifest-declared module, so its startup runs as the game's code too ([#308](https://github.com/Jstar269/nakagawa-recomp/issues/308)). If startup can't run (an untranslated or refused image, no recorded entry, or `SR_REAL_MODULE_START=0`), the runtime reports `LIBFONT_STARTUP_UNAVAILABLE`, leaves the ready state unchanged and stops the game at the named boundary `libfont-startup-unavailable`, which the player shows as a stopped-early card instead of a game that waits forever. Older manifests that still set `libfont_ready_flag_addr` fail with `LIBFONT_READY_FLAG_RETIRED`. The start-up switch has three settings (`1` runs any module's entry, unset runs `libfont` and guest-placed modules whose exports the host doesn't serve, `0` runs nothing). `sceKernelLoadModule` resolves a relative path against the calling thread's current directory, as the PSP does, so a game that changes into its data directory and loads its `libfont.prx` by a relative path gets the translated module its package declares; a private title route reaches gameplay that way with the game's own libfont serving its font calls and no readiness written by the runtime. Starting a module that is already running is refused (`SCE_KERNEL_ERROR_ALREADY_STARTED`, `0x80020133`) instead of running `module_start` again. The first import after startup that has no implementation is still an open boundary. It is refused by name, never faked: `HLE: controlled refusal: <name> (NID 0x........) returned ...` for a registered refusal, and `HLE: unimplemented nid 0x........ (<name>)` (fail-closed dispatch) for an unimplemented one. That work is not finished ([#341](https://github.com/Jstar269/nakagawa-recomp/issues/341)). | [#299](https://github.com/Jstar269/nakagawa-recomp/issues/299), [#313](https://github.com/Jstar269/nakagawa-recomp/issues/313), [#521](https://github.com/Jstar269/nakagawa-recomp/issues/521), [#1142](https://github.com/Jstar269/nakagawa-recomp/issues/1142) |
| Networking / WLAN (`sceNet`, `sceNetAdhoc`, `sceNetApctl`) | Partially works | Offline by default: loading or unloading a network module (`sceUtilityLoadModule` IDs `0x100`-`0x108`, or `sceUtilityLoadNetModule` 1-7) tracks module state without touching the network, `sceNetInit`/`sceNetTerm` and `sceWlan*` follow lone-console PSP measurements, and lone-console `sceNetAdhocctl*` handles offline init, handlers, scan/connect/create/disconnect and peer queries safely. Strictly online `sceNetAdhoc*`, `sceNetAdhocMatching*`, `sceNetAdhocctlJoin`, `sceNetAdhocctlGetAddrByName` and `sceNetAdhocctlGetNameByAddr` stay fail-closed (`0x80010086`, named controlled refusals) unless the user explicitly enables **Online play** (`Settings > Online and developer > Online play`, `online_play` in `settings.json`) or the Experimental **Local play** (`Settings > Online and developer > Local play`, `local_play` in `settings.json`); either one makes the launcher set `SR_ADHOC_ENABLED=1` for the run. When opted in, those calls run through the **PPSSPP-derived, not PSP-measured** (`derived-translated`, PPSSPP rev `3bc60270`) ad hoc HLE stack in `src/rt/hle_network.c` and the unencrypted plain-TCP relay client `src/core/nk_adhoc_relay_client.c` against the selected community server (the shipped `socom.cc`, or a custom `host[:port]`; lobby `27312`, data `27313`, `+10000` port offset) or, for Local play, the home-network room's address. The network dialog (`sceUtilityNetconf`) connects, creates or joins an ad hoc group through that stack only while Online play or Local play is on (PPSSPP-derived, not PSP-measured); otherwise, and for an access point action, it is refused by name and finishes cancelled. Game Sharing sends nothing. Its dialog ends with a communication error (`0x80110703`). Using its system ID (type 2) with `sceNetAdhocctlInit` stops the game ([#3365](https://github.com/Jstar269/nakagawa-recomp/issues/3365)). Disconnected `sceNetApctl*` lifecycle and handler calls (`Init`, `Term`, `GetState`, `GetInfo`, `Disconnect`, `AddHandler`, `DelHandler`) and `sceNetResolver*` are modelled, and a host lookup fails as on a PSP with no access point; `sceHttp*` and `sceSslInit`/`sceSslEnd` run without a network, so a send fails at the host lookup; `sceNetAdhocGameMode*` and `sceNetAdhocDiscover*` remain named `0x80010086` refusals; the `sceNetInet` sockets are not modelled and stop by name; unknown NIDs stop by name; live two-player behaviour across retail titles awaits two-PSP hardware oracle verification. There is no web browser: a game that asks for the PSP's own gets a notice in the window and goes on as if you had closed it. | [#1139](https://github.com/Jstar269/nakagawa-recomp/issues/1139), [#307](https://github.com/Jstar269/nakagawa-recomp/issues/307) |
| CPU execution (AOT translation & Interpreter floor) | Works | A two-phase pipeline translates MIPS instructions into portable C (`tools/codegen.py`). When valid code wasn't translated ahead of time, a fail-closed interpreter floor runs it, across both CALL and TAIL crossings ([#116](https://github.com/Jstar269/nakagawa-recomp/issues/116), [#127](https://github.com/Jstar269/nakagawa-recomp/pull/127), [#128](https://github.com/Jstar269/nakagawa-recomp/pull/128)). LLE Phase 1 adds COP0 and exception transfer metadata behind opt-in flags; LLE is not the default ([#321](https://github.com/Jstar269/nakagawa-recomp/issues/321)). INTC interrupt delivery is not complete ([#325](https://github.com/Jstar269/nakagawa-recomp/issues/325)). | [#116](https://github.com/Jstar269/nakagawa-recomp/issues/116), [#127](https://github.com/Jstar269/nakagawa-recomp/pull/127), [#128](https://github.com/Jstar269/nakagawa-recomp/pull/128), [#321](https://github.com/Jstar269/nakagawa-recomp/issues/321), [#325](https://github.com/Jstar269/nakagawa-recomp/issues/325) |
| VFPU (Vector Floating Point Unit) | Partially works | Scalar VFPU translation and interpretation cover arithmetic, transforms and trigonometry, with lookup tables that match the hardware bit for bit (NaN and infinity quieting was settled on PSP-3000 ARK-5 hardware, [#40](https://github.com/Jstar269/nakagawa-recomp/issues/40)). On 2026-09-30 a project PSP probe measured VASIN at the arc-sine domain boundary and at 12 sampled out-of-range words, and the shared runtime helper matches its signed invalid-NaN results ([#69](https://github.com/Jstar269/nakagawa-recomp/issues/69)). Don't clamp those measured NaNs in VASIN: the downstream graphics paths drop and count non-finite primitives. This sample doesn't cover every out-of-range encoding. The one-frame skinned-model glitch at the switch to the main menu was traced to the VFPU3 compare decode (sub-ops 5, 6 and 7, `vscmp`/`vsge`/`vslt`, were decoded as `vcmov` forms) and fixed in #822; the maintainer confirmed on 2026-10-19 that it no longer appears with the GPU presenter, and [#69](https://github.com/Jstar269/nakagawa-recomp/issues/69) closed as fixed on 2026-10-20. Coverage for a second title's instruction forms is not finished ([#326](https://github.com/Jstar269/nakagawa-recomp/issues/326)), and the VFPU has no SIMD fast paths, by decision ([ADR 0007](decisions/0007-no-vfpu-simd.md)). | [#40](https://github.com/Jstar269/nakagawa-recomp/issues/40), [#69](https://github.com/Jstar269/nakagawa-recomp/issues/69), [#326](https://github.com/Jstar269/nakagawa-recomp/issues/326) |
| Thread scheduler & Kernel synchronization | Works | A cooperative scheduler runs threads with semaphores, mutexes, event flags, message boxes and VBLANK wake-ups. Thread attributes were measured on hardware (CT/ST), and repeatable liveness and starvation workloads are in place ([#290](https://github.com/Jstar269/nakagawa-recomp/issues/290), done). The known gaps in unregistered wait and I/O kernel objects from the hardware conformance matrix have been filled ([#339](https://github.com/Jstar269/nakagawa-recomp/issues/339)). | [#339](https://github.com/Jstar269/nakagawa-recomp/issues/339) |
| Filesystem & Disc I/O (ISO9660, XB archives, VFS) | Partially works | A project-authored C reader for ISO9660 discs (`src/player/iso_reader.c`, `nk_iso_extract_game`) and a project-authored XB archive extractor (`src/core/nk_xb.c`). A title manifest can name several loose-content folders, each with its own guest mount point and priority, and those folders drive how the ISO is staged ([#289](https://github.com/Jstar269/nakagawa-recomp/issues/289)); for the flagship game this is checked only on the private route. The runtime has Experimental support for Joliet names, Rock Ridge alternate names and link metadata, and multi-extent files ([#4918](https://github.com/Jstar269/nakagawa-recomp/issues/4918)). It lists symbolic links but refuses to follow them. The runtime reads validated `.xb` archive members directly, without unpacking them first ([#475](https://github.com/Jstar269/nakagawa-recomp/pull/475), [#298](https://github.com/Jstar269/nakagawa-recomp/issues/298)). | [#289](https://github.com/Jstar269/nakagawa-recomp/issues/289), [#298](https://github.com/Jstar269/nakagawa-recomp/issues/298) |
| Encrypted executables & DRM (PGD / amctrl) | Partially works | For UMD disc images, the player decrypts the encrypted `EBOOT.BIN` and disc modules on your own device with built-in game tables taken from PPSSPP ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)), into `<user data>/titles/<DISC_ID>/decrypted/`, and checks that each one is a valid ELF32/MIPS program first. A file it can't decrypt stops as `ENCRYPTED_EXECUTABLE` or `ENCRYPTED_MODULE` with a named reason; a plain copy you put in that folder under its disc file name or manifest module name is used instead and never replaced. The separate Experimental font importer does not change game decryption. The game route refuses firmware by tag, by form and, in a disc image, by path ([how](SETUP.md#encrypted-executables)). Built-in decryption was first added in [#548](https://github.com/Jstar269/nakagawa-recomp/pull/548) and [#550](https://github.com/Jstar269/nakagawa-recomp/pull/550), removed in [#1187](https://github.com/Jstar269/nakagawa-recomp/pull/1187), and is back since [#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494). A PSN release of a UMD game (`EBOOT.PBP` holding an NPUMDIMG disc image) is converted once into `<user data>/discs/<DISC_ID>/<DISC_ID>.iso` and then decrypted the same way; PSOne Classics are refused as `PSONE_CLASSIC_UNSUPPORTED`. PGD-protected data files on your own disc image are decrypted in memory while the game runs, with the key the game supplies, and nothing decrypted is written out. This runs automatically, with no setting ([#4908](https://github.com/Jstar269/Nakagawa-Recomp/issues/4908)); it follows PPSSPP and has not been compared with a PSP. PSP-EDAT data files (`.EDAT`, such as PSN add-on content) are decrypted the same way, in memory and with no setting, from your disc image or the game's Memory Stick folder ([#5124](https://github.com/Jstar269/Nakagawa-Recomp/issues/5124), [how](SETUP.md#encrypted-executables)). An encrypted package that carries data other than an NPUMDIMG image is refused as `PBP_PACKAGE_UNSUPPORTED`, and console-bound PGD and EDAT files need [your PSP's Fuse ID](SETUP.md#console-bound-content-your-psps-fuse-id) ([#5126](https://github.com/Jstar269/nakagawa-recomp/issues/5126)). | [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Package building & Runtime launch (Native player) | Partially works | The player finds, checks and starts the runtime packages in `<user data>/packages/<DISC_ID>/`, and the display smoke fixture (`display-smoke-v1`). The library's **BUILD PACKAGE** button (or `tools/nk_cli.py build-package <disc_id>`) builds a package with live progress and a cancel button (PR [#465](https://github.com/Jstar269/nakagawa-recomp/pull/465)), and the build report names what a package still needs from you, such as your own PSP fonts. Every package builds with the public backends ([#473](https://github.com/Jstar269/nakagawa-recomp/pull/473)), and building and playing your own disc works end to end in the player ([#487](https://github.com/Jstar269/nakagawa-recomp/pull/487)). A catalogued, non-experimental title whose developer runtime can be found starts without a package ([#483](https://github.com/Jstar269/nakagawa-recomp/pull/483)). A raw ISO with no title manifest takes the same steps: adding it writes a local Experimental title profile (`src/player/main.c`), and the build uses the C toolchain the release ZIP carries (a player built from source downloads it after you agree, or uses one you installed). In the whole-library run of 2026-10-31, 753 of 755 images built; in the one hidden first launch each got, with no input, 389 were still running when it ended, 259 stopped at a named limit and 105 ended without naming a cause ([whole library](#whole-library), [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308)). | [#296](https://github.com/Jstar269/nakagawa-recomp/issues/296), [#297](https://github.com/Jstar269/nakagawa-recomp/issues/297), [#308](https://github.com/Jstar269/nakagawa-recomp/issues/308) |
| Host platform support (OS) | Partially works | Windows 11 x64 is fully supported with SDL3 and Vulkan. Linux x64 is Experimental: v0.1.0 is the first release with a Linux player, as an Experimental archive ([install and what to check](SETUP.md#linux-x64-archive-experimental)), and the player also builds from source. Hosted CI builds the runtime and the installed player and smoke-tests them without a display; a window, sound and controllers on a real Linux desktop are unreported ([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306)). The Steam Deck is untested ([#4057](https://github.com/Jstar269/nakagawa-recomp/issues/4057)). Android ARM64 is Experimental: the launcher builds locally for arm64-v8a and x86_64, and hosted CI builds only the arm64-v8a launcher APK; v0.1.0 is the first release with an APK ([#4004](https://github.com/Jstar269/nakagawa-recomp/issues/4004)). Packages built on a PC have started on one phone, but gameplay from them is unverified and there is no supported-device list yet ([`ANDROID_DEVELOPMENT.md`](ANDROID_DEVELOPMENT.md), [#360](https://github.com/Jstar269/nakagawa-recomp/issues/360)). macOS on Apple Silicon ([#329](https://github.com/Jstar269/nakagawa-recomp/issues/329)) is not supported. | [#306](https://github.com/Jstar269/nakagawa-recomp/issues/306), [#329](https://github.com/Jstar269/nakagawa-recomp/issues/329), [#360](https://github.com/Jstar269/nakagawa-recomp/issues/360), [#4004](https://github.com/Jstar269/nakagawa-recomp/issues/4004), [#4057](https://github.com/Jstar269/nakagawa-recomp/issues/4057) |

### Making room on the Memory Stick

When a game asks to make room (`LISTALLDELETE`, mode 7), the [save list](DEBUGGING.md#the-message-dialog-and-the-save-list-in-the-game-window)
shows that game's saves. Each deletion needs confirmation. Circle leaves the list. An unattended run
deletes nothing. The results the game receives are unmeasured on PSP.

### Experimental disc reader limits ([#4918](https://github.com/Jstar269/nakagawa-recomp/issues/4918))

A type-2 descriptor with a Joliet `%/` escape and an unknown level, or another damaged Joliet
descriptor, is named in the log (`ISO_MALFORMED_DESCRIPTOR`, `ISO_JOLIET_ROOT`), and the disc is
read by its plain names. Other type-2 descriptors can still coexist with Joliet.

A long name that a path can't hold is dropped, never changed, and its file keeps its plain name
(`ISO_RR_NAME`, `ISO_JOLIET_NAME`). A damaged entry whose record length is sound costs only its own
file (`ISO_MULTI_EXTENT`, `ISO_EXTENT_RANGE`, `ISO_DIRECTORY_RANGE`). A record with a wrong length in
a folder's plain list (`ISO_MALFORMED_DIRECTORY`), plain folders that lead back to themselves
(`ISO_DIRECTORY_CYCLE`) or damaged Rock Ridge data (`ISO_MALFORMED_SUSP`, `ISO_CE_*`) still refuse
the whole folder. In a folder's Joliet list the first two cost only its long names: the log says
so, and the plain names are used. The launcher reads only the plain names, and still refuses a
damaged entry in the folders it checks before a build.

Each directory record can use up to the smaller of the image size and 512 KiB for SUSP
continuations. Each area counts for its length or one 2,048-byte sector, whichever is larger.
This allows up to 256 areas, including disjoint areas in the same sector. An excess stops
the directory read with `ISO_SUSP_CHAIN_TOO_LONG`. The reader never publishes a partial name.
An area outside the image gives `ISO_CE_RANGE`, overlapping areas give `ISO_CE_CYCLE`,
and a failed seek or incomplete read gives `ISO_CE_READ`.

Plain and split files return the bytes available at EOF. A host I/O failure gives
`ISO_EXTENT_READ` and the guest file read returns an I/O error without advancing the position.

### Issue #299: libfont registry import boundary

`sceRegOpenRegistry` (NID `0x92e41280`, library `sceReg`) and the rest of the `sceReg` family run against a read/write virtual system registry, opened in mode 1 (read) or mode 2 (read/write). Its `/CONFIG` tree (the category and key names, types, sizes and listing order) was measured on a PSP-3000 running 6.6.1 on 2026-10-09 with a read-only listing, as were the not-found (`0x8008271D`) and bad-handle (`0x8008272E`) codes (`sceRegCloseRegistry` has its own, `0x80082715`, measured 2026-12-22) and the fact that opening a missing category creates it.

Only six non-personal values were captured: language, both `button_assign` keys, date format, time format and summer time. The nickname (`/CONFIG/SYSTEM/owner_name`, which `sceUtilityGetSystemParamString(1)` reads) is the one the user chose: the runtime serves `SR_NICKNAME` when it is 1 to 32 bytes of UTF-8 with no control character and not only spaces (the project's setting limit, which PPSSPP's Nickname editor also uses; the PSP's nickname field is 128 bytes, 127 characters and the NUL, and the read writes the string and its NUL only, as measured on a PSP-3000; how long a nickname the PSP's own System Settings accepts is unmeasured), and otherwise the neutral `Player`, naming `SR_NICKNAME` once in the log. It is never taken from the PC's user name. The player keeps it as its Nickname setting, asked once at first launch (an existing install is asked once as well, the first time it runs a version that has the setting) and changed in Settings ([#2197](https://github.com/Jstar269/nakagawa-recomp/issues/2197)). Every other key, including personal ones such as passwords and network or account keys, is present with a neutral placeholder (0, an empty string, or zero bytes), never a real value, and a game that reads a placeholder is named once in the log. `sceUtilityGetSystemParamInt` reads the registry's shared keys, so a setting a game writes is the value both report.

Writes need a mode-2 handle. A game can create keys and categories, and remove empty categories it created, but the measured categories can't be removed. `sceRegFlushCategory` and `sceRegFlushRegistry` save every change in one safe step to a per-user overlay file (`registry/system.json` in the per-user data folder, or `SR_SYSTEM_REGISTRY`). A corrupt overlay is reported, ignored and moved aside on the next save; it never crashes the game. The write rules and the remaining error codes are project-authored from the public PSPSDK documentation and public homebrew behaviour and are not hardware measured, because the console probe never writes the registry. Unknown keys still fail closed by name, and `sceRegRemoveKey` (no public argument documentation), `sceRegRemoveRegistry` and `sceRegExit` are still unimplemented.

Starting a module that is already started returns `SCE_KERNEL_ERROR_ALREADY_STARTED` (`0x80020133`), matching the public [PSP kernel error table](https://github.com/pspdev/prxtool/blob/master/pspkerror.C). This value comes from that source, and it and the rule for restarting a stopped module haven't been checked on real hardware; whether a stopped module can restart is an inference.

## Building a whole collection

`tools/library_build.py <disc folder> --user-data-root <data folder> --work-dir <work folder>` builds every disc
image in a folder into one player data folder, so `nakagawa_player.exe --user-data-root=<data folder>` then lists
every title that built and shows, for each, how far its first launch went. Each disc first gets the player's disc
check (its encrypted executable and modules decrypted from your own disc into the title's folder, with the same
engine), then runs `nk_cli.py bringup --user-data-root`, the same route as a single bring-up; several bring-ups share
the data folder safely, because the library is written under a lock.

The run never stops on one title. After each title it rewrites `library-build.json` and `library-build.md` in the
data folder (and in each `--manifest-dir`): the disc ID and title, and either the package built (its size, the
unsupported imports found while building, how the first launch ended and, when the runtime stopped it by name,
where) or the exact stage and failure class it stopped at. Run the same command again to resume: titles that ended are kept, and a title cut off mid-build runs
again. `--retry-failed` builds the failures again. Only `.iso` files are discs; other files are counted by kind.

Discs are told apart by disc ID and the hash of the whole image. A file with the disc ID and the same hash as one
seen before is recorded as a duplicate of the first file; a fan translation or other modified image that keeps its
retail disc's ID is built as a disc of its own, and the library keeps a record for each. Every disc is hashed and
given its disc check (see [Whole library](#whole-library)) against the data folder's imported list, or else the bundled
one; `--redump-dat <a Redump PSP datafile>` imports a list into the data folder first. `--verify-only` hashes and
checks the discs without building any. Hashes are kept in the manifest and reused while a file's size and
modification time stay the same. The manifest records the settings each title was built with, and which list
checked its discs. `nk_cli.py bringup` hashes and checks each disc it adds. The player hashes and checks each disc
it adds too, after the add and on a worker, and shows the result as the card's badge
([PLAYER_UI_DESIGN.md](PLAYER_UI_DESIGN.md#library-c5-built)).

### Updating the disc list

On a PC, open **Settings > Build tools and cache > Import disc list**.
Choose the ZIP you got from [Redump](https://redump.info/datfile/PSP) or the `.dat` inside it.
The player checks the file offline. Its header must name **Sony - PlayStation Portable**.
The page shows the active list's date (or version) and disc count. If the file fails a check,
you see the reason and its `DISC_DAT_*` code. Your list and disc results stay as they were.
Android has no list picker.

Your copy stays in `verification/redump.dat` in the player data folder. Exports, problem reports
and packages leave it out. **Use built-in list** checks the bundled list before removing the
copy. The file you picked stays where you put it.

When you change lists or start the player, it compares saved image hashes and sizes with the
active list. Add an image again to read it from disc and check it again.

You can also import the ZIP or DAT from the command line:

```text
python tools/nk_cli.py redump-import "Sony - PlayStation Portable - Datfile (....).zip"
```

Both use the same copy. Close the player before changing it from the command line.
An import stays in use after an update brings a newer bundled list. Each disc check then
names both dates. See [failure codes](FAILURE_CODES.md) for file errors.

#### What a list must look like

The player and the command-line tools read a list with two readers (`src/core/nk_disc_verify.c` and
`tools/nk_core/disc_verify.py`) that accept exactly the same files and refuse the rest with the same
`DISC_DAT_*` code and message, so a disc never gets two verdicts. The format is written down byte for byte, as
ten rules, in the module documentation of
[`tools/nk_core/disc_verify.py`](../tools/nk_core/disc_verify.py) ("The datafile format"), and one table of cases
and seeded mutations of the bundled list, [`tests/native/disc_dat_conformance.txt`](../tests/native/disc_dat_conformance.txt),
holds both readers to it. In short, a list Redump publishes reads, and anything a Redump list does not use is
refused:

- at most 16 MiB; a zip must be one `.dat` laid out as Redump's own zip is (no comment, no ZIP64, no data
  descriptor, no encryption, its headers agreeing), its size checked before it is inflated and its CRC-32 after;
- UTF-8 text with no control characters but tab, CR and LF; markup in ASCII, whitespace only space, tab, CR and
  LF, attribute values in double quotes, no entity but XML's five and character references, no comment, CDATA or
  internal DTD;
- one `<datafile>` that ends the file; at most one `<header>`, whose name, version and date are at most 63
  printable ASCII characters; one `<serial>` a game, of at most 256 bytes naming at most 16 disc IDs;
- at most 40,000 discs, 480,000 tags and 80,000 disc IDs; elements nested at most 8 deep.

Redump's list of 2026-11-12 has 3,546 discs, about 11 tags a disc and at most five disc IDs in a `<serial>`.

Two images with one disc ID build into one package folder (`packages/<disc ID>`), so only one of them is ready to
play at a time: the last one built is the one the player launches. Compressed images do not conflict on disk: the
player keys each expanded `.cso`, `.zso` or `.chd` image by a hash of the compressed file.

When two images share a disc ID, `nk_cli.py build-package` needs `--iso-path` to say which one to build, and the
player's remove refuses to guess which of the two to take out. `--iso-path` must name an image the library holds for
that disc ID: an image it does not hold stops the build before it compiles anything, and the message says to add
that image to the library first.

The player tells the two apart by the end of each image's path: its card shows `retail/Game.iso` or `fan/Game.iso`
where the shared disc ID would be, and Remove from library names it too (#4415). Rebuild now and Add
to queue on one image's page build from that image; if it leaves the library first, the queue drops it rather than
build the other image (#4923).

### Catching a title that went backwards

`tools/library_regress.py` turns library runs into a regression net. `record <library-build.json> --store <folder>`
keeps a snapshot of the run: for each title, its commit and its place on a short ladder (build failed, built, first
frame presented, at least 60 frames presented) and how the first launch ended. A title is alive when it was still
presenting at the launch timeout, or exited by itself, after at least 60 frames. Otherwise it stopped: with the named
missing piece, a crash, a hang with no frame, a stall short of 60 frames, or a guest exit before 60 frames. The
manifest does not record whether a frame was blank, so a blank present (a null framebuffer) still counts as a frame,
and it does not carry the runtime's stall watchdog, so a title that presents slowly counts as stalled. `compare <old> <new>` takes two
snapshots or two manifests, lists every title that went down or up with both commits (`--repo <checkout>` lists the
first-parent commits between them) and exits 1 when any title went down: a lower rung, or a title that was still
running at a rung and now stops there. A title that stops at the same rung in another way (another missing piece, or
a hang where a missing import stopped it before, often because the import now works) is listed as changed, for
review. It never passes a run that proves nothing: it exits 3 (no verdict) when a title the old run judged is
missing from the new run, was left unfinished, or launched without a verdict (no video on the host, or no recorded
launch status), and when nothing could be compared at all; each such title is listed. `--partial` judges only the
titles a run still in progress has ended. Runs are compared like for like only when their launch timeout, title timeout and frame
threshold match; otherwise only the rung is compared, up to the first frame. Titles are keyed by their path in the
disc folder, so a moved or renamed disc counts as a different title until the baseline is recorded again.

`fast` is the check before landing a batch: it boots a rotating subset of the titles that reached a frame in a full
baseline, sized from the baseline's per-title times to fit `--budget-minutes` (60 by default), builds them with
`library_build.py --only` into a scratch folder, waits for a free title slot first when `--slot-dir` names a folder
of lock files, and compares the result with the baseline; a selected title that ends without a verdict makes the
run exit 3, and the next run tries the same titles again. Each run with a verdict moves the rotation on. A full `library_build.py` run with `record` is the weekly ladder. Snapshots and comparisons name your own
discs, so they stay private like the manifest.

Builds run below normal priority with no window, `--jobs` at a time (default one per eight logical CPUs, at most
four). A title over `--title-timeout` (2,400 s by default) is stopped and recorded. A `PAUSE` file in the work folder
holds new titles until it is removed, and a `STOP` file ends the run once the titles already started finish. The
manifest names your own discs and files, so keep it private.

### Ranking the gaps of a library

`tools/library_survey.py` is for developers and answers which gap to fix first. `collect --out <folder>
<library-build.json>` reads the launch logs a `library_build.py` run left in its work folder.
`run --out <folder> --title <name> -- <command ...>` runs one built program instead. Both write a private survey and
print a table of gaps by how many titles have them; `rank <survey.json> ...` prints one table over several surveys.

A run names its first gap cleanly. When the runtime answers a gap with a PSP error and the game goes on, everything
after it is **tainted**: a lead to verify, never evidence. A run holds at most four gaps. `boot_gate.py` refuses a
survey's run log, and `evidence_model.py` gives a tainted record no credit, so a survey can't support a row of the
tables above. The tool changes nothing in the runtime: an unknown import or an unowned jump still ends the run by
name. Without a recorded input route a run mostly reaches the title screen, and an import listed as not reached may
never be called.

The survey and its log name your own games, so keep them private. The table holds gap names and counts only. The tool
runs only from a Git checkout and isn't part of the player.

## Library sweep scoreboard

This section is for contributors who run `tools/library_sweep.py` over a library of discs.

The sweep can write a machine-readable summary with no game titles in it, both while a run is going and after it
ends. `coverage.iso_count` is the number of discs found; `coverage.recorded_routes` is how many of them the summary
covers so far. The summary reports the source identity, the time budget, coverage, the stage each disc reached, the
blockers, library-family counts, and a comparison with the previous run. It must not contain game titles, disc IDs,
source keys, file names or individual NIDs. NID family counts use only the public vocabulary built from
`tools/nid_corpus.json`, and any other input value is left out. Every blocker class that occurred is listed, drawn from
the fixed public bring-up vocabulary and the runner's named timeout and error points, sorted by count (highest first)
and then by code; a code the runner doesn't know fails closed.

A later run can compare itself with an earlier summary through `--previous-public-output`. That file is a
user-supplied prior progress claim and is not cryptographically authenticated: the runner checks its structure and
that it is consistent with itself, so only use a summary made by a trusted prior run. The runner rejects an input
with unknown issue numbers, or with any other unknown or title-specific field, before comparing. Issue references
come from the checked-in schema allowlist that the public `nk_cli.py` report generator also uses; nothing is looked
up online.

Each game's bring-up launch (the recompiled game actually running) is limited by `--launch-timeout SECONDS`: 1 to
120, the same range `nk_cli.py bringup --launch-timeout` accepts, with a default of 20. A value outside that range is
rejected before any game runs. `--time-budget` still limits each game's whole route (inspect, import, analyze,
codegen, compile, package and launch), so the launch limit passed to bring-up is
`min(--launch-timeout, --time-budget)`, and the default gives the earlier fixed `min(20, --time-budget)`. To let
games run for 60 s or 110 s, raise `--launch-timeout` and give `--time-budget` enough room for the build stages too.
The summary records the launch timeout and whether optional decrypted inputs and title manifests are enabled.
A changed or missing comparison identity starts a new baseline. When either optional input is enabled, its
private contents cannot be verified by the public summary, so comparisons start a new baseline and shard merging
refuses. Keep the disc input set unchanged when comparing runs: only its count is recorded in the public summary.
A resumed run keeps its private checkpoint only while `--time-budget`, `--launch-timeout` and the choice of optional
inputs are unchanged. With an optional input, the checkpoint also keeps a private fingerprint of it (each file's
relative path, size and modification time), and the run resumes only while that fingerprint matches; otherwise it
starts fresh.

Runs split across several shards are combined with `--merge-private-reports PATH [PATH ...]`. Each argument can be the
shard's `library-sweep.json` file or its private folder (the `--private-dir` the shard ran with), and you can mix the
two in one command. The merge checks every shard report the same way a single run does, then writes one private
report and one title-free summary to `--private-dir` and `--public-output`. A folder without `library-sweep.json`, a
missing file, a report that is too large or malformed, or a report with an unsupported schema fails closed with a
message that names the path and the reason in plain words; it never prints the file's contents.

`--title-manifests DIR` gives each game's route your own title manifests that name its disc ID (copied into the
route's `user-data/manifests`), the same title list the player reads. A game whose data ships in archives on the disc
is then set up by bring-up through the player's staging step in that route's user-data folder before it starts, so
the player executable must be built. Staging and building a package for a large disc can take several minutes; raise
`--time-budget` for such games.

The sweep reads JSON from outside through the bounded parser. Per-game bring-up reports and import sidecars allow
32 MiB, 32 levels, 262,144 object members and comma-separated items, and 1,048,576 structural nodes, because their
import lists grow with the game. The private resume report allows 64 MiB, 32 levels, 1,048,576 members and items, and
4,194,304 nodes, because it holds one row per ISO; a test round-trips 10,000 detailed rows in a report larger than
1 MiB under these limits. The writer applies the same resume limits before replacing either output, so it can't leave
a checkpoint its next run would reject. A bring-up report over its limits is treated as a route with no report, and
an over-limit sidecar is ignored before the usual build-report and runtime fallback. The previous public summary
uses the shared 1 MiB cache budget, because its checked schema is small and title-free. Duplicate fields, invalid
UTF-8, non-finite numbers, malformed JSON and exceeded limits are rejected; `build-report.json` keeps its own 4 MiB
build-report budget.

The `ratchet.furthest_stage_high_water` values are high-water marks. They can go up when the source identity, route
budget and ISO count match the previous summary, and they never go down during that comparison. `coverage` and the
blocker fields describe the current run and are for diagnosis only. If the source identity, route budget or ISO count
changes, the comparison reports `NEW_BASELINE` and starts a new high-water baseline instead of mixing results that
can't be compared. A run with no previous summary reports `NO_BASELINE`.

The comparison is a title-free progress signal. It doesn't prove full compatibility for any retail game, stable
in-game input, PSP timing, picture accuracy or hardware correctness; each of those needs its own evidence.
