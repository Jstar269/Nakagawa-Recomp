# Nakagawa Recomp v0.0.4 Release Notes

Status: HISTORICAL. These are the notes of **v0.0.4 - Pro Shop**, kept as released. Its release page names the
exact commit. The current release is v0.1.0 ([notes](RELEASE_NOTES_v0.1.0.md)).
Release scope: what landed on `main` after v0.0.3, listed below.
Audience: players updating from v0.0.3 or an older release, or trying Nakagawa for the first time.
Corrected 2026-12-10, after the release: three sentences now say no more than their evidence. Enhanced improvements
are available for any game, with results that vary by game; package format version 2 is a format and part of a
planner, not yet buildable; antialiased lines keep one known difference from a PSP
([#3340](https://github.com/Jstar269/Nakagawa-Recomp/issues/3340)).

## What v0.0.4 is

Nakagawa Recomp is an experimental static recompiler. It takes the program code of a PlayStation Portable (PSP) game
you own, translates it into C, links it with a native C runtime, and runs the result as a Windows program through
SDL3 and Vulkan. The player decrypts the game's program files from your own disc image, on your PC, the way the
PPSSPP emulator does.

v0.0.4 is the fourth public build, an interim pre-release of the fixes that landed after v0.0.3. Like v0.0.3, it is
one portable ZIP for Windows with its checksum file, and the source archive of the bundled build tools with its own
checksum file. There is no installer, no Linux download, no Android APK and no New 3DS build: on Linux, the runtime
builds from source as a development setup ([Linux development](LINUX_DEVELOPMENT.md)).

A game plays in one of three modes. **Authentic** is the game as released. **Enhanced** adds optional improvements
that are available for any game, such as a higher resolution; results vary by game, and the Smart 2D filter, for
one, makes the text of Hot Shots Tennis and LittleBigPlanet worse
([known limits](ENHANCEMENT_CONTRACT.md#1133-texture-scaling-and-the-smart-2d-filter-texscale-smart2d)). **Ace** is Enhanced plus parts made for one game, such as Hot
Shots Tennis's 60 FPS game logic; a game's page offers it only when an Ace package exists for that game.

What it adds: the player's first opt-in online features (achievements, cover art, online play and a cheat database
download), CWCheat files you supply, a game's message boxes and save lists drawn inside its window, faster disc
loading in Enhanced and Ace while the game plays no sound, a Pause button on the build queue, and a setup route for RecompLauncher. The download no
longer carries keys for the PSP firmware modules the player refuses. Many system-call, graphics, movie and save-data
fixes follow. Hot Shots Tennis is still the one retail game rated **Playable**. When a game needs something Nakagawa
doesn't support, it usually stops and names the missing piece, but not always: some games end without naming a cause,
and some keep running on a black screen.

## What's new

### Player and launcher

- **Message boxes and save lists in the game window.** When a game opens a message box or a save list, the player
  now draws it inside the game window. [#3441](https://github.com/Jstar269/Nakagawa-Recomp/pull/3441)
- **A dialog the window cannot draw no longer holds the game.** If the window cannot draw a save list or a save
  question, the player cancels it and keeps the save; a message box takes its default answer (see
  [Known issues](#known-issues)). The controller and the pause menu work again, and the player logs what happened.
  A save overwrite or delete is accepted only after its question was shown.
  [#3630](https://github.com/Jstar269/Nakagawa-Recomp/pull/3630), closes [#3507](https://github.com/Jstar269/Nakagawa-Recomp/issues/3507)
- **RecompLauncher setup for Hot Shots Tennis.** [RecompLauncher](SETUP.md#recomplauncher) can install the ZIP and
  set up Hot Shots Tennis: Get a Grip from your own disc image. It reads `recomplauncher.json` at the top of the
  ZIP. The player gains a `--prepare` option that prepares a game without opening a window, for launchers to use.
  Starting `nakagawa_player.exe` yourself is unchanged.
  [#3183](https://github.com/Jstar269/Nakagawa-Recomp/pull/3183)
- **Pause the build queue.** The build queue screen has **Pause** and **Resume**, and remembers a pause across
  restarts. [#2934](https://github.com/Jstar269/Nakagawa-Recomp/pull/2934)
- **A game's own startup music.** A game's page can play the game's own startup music from your disc, and stops it
  when you press Play. [#2937](https://github.com/Jstar269/Nakagawa-Recomp/pull/2937),
  [#3045](https://github.com/Jstar269/Nakagawa-Recomp/pull/3045)
- **Clearer options and reports.** Enhanced and Ace options are grouped in category tabs with a detail panel. The
  player says when Vulkan runs on the CPU instead of a graphics card, and prefers a graphics card when both are
  offered. **Copy details** names the package that actually ran, and the pause menu says on screen why it is
  unavailable when it is.
  [#2644](https://github.com/Jstar269/Nakagawa-Recomp/pull/2644),
  [#2944](https://github.com/Jstar269/Nakagawa-Recomp/pull/2944),
  [#3188](https://github.com/Jstar269/Nakagawa-Recomp/pull/3188),
  [#3041](https://github.com/Jstar269/Nakagawa-Recomp/pull/3041),
  [#3502](https://github.com/Jstar269/Nakagawa-Recomp/pull/3502)
- **Reports say more.** **Copy details** says when the game's run reported a crash, the Picture card keeps a game's
  last rendering notice after **Stop**, and a run that ends because no game thread can go on says so by name instead
  of ending as if it finished. A game package's build report lists each unsupported import once, so a large game
  no longer fails to package because of the report's size.
  [#2970](https://github.com/Jstar269/Nakagawa-Recomp/pull/2970),
  [#3036](https://github.com/Jstar269/Nakagawa-Recomp/pull/3036),
  [#3461](https://github.com/Jstar269/Nakagawa-Recomp/pull/3461),
  [#3536](https://github.com/Jstar269/Nakagawa-Recomp/pull/3536)
- **Steam shortcuts show the game's own pictures.** When the player adds a Steam shortcut for a game, it copies the
  game's own icon and background picture from your disc into Steam, on your PC.
  [#2630](https://github.com/Jstar269/Nakagawa-Recomp/pull/2630)
- **Credits and a theme.** The launcher has a credits page, and a launcher theme you can unlock.
  [#2914](https://github.com/Jstar269/Nakagawa-Recomp/pull/2914)
- **Plainer launcher text.** 52 sentences the launcher shows are reworded into words a person would say; the setup
  wizard's **Files staged** badge now reads **Files copied**. [#3470](https://github.com/Jstar269/Nakagawa-Recomp/pull/3470), closes [#3460](https://github.com/Jstar269/Nakagawa-Recomp/issues/3460)
- **The setup wizard's summary wraps** to fit the window. [#3487](https://github.com/Jstar269/Nakagawa-Recomp/pull/3487), closes [#3475](https://github.com/Jstar269/Nakagawa-Recomp/issues/3475)
- **Cancel works while setup checks a disc's same-named files**, and that check is bounded.
  [#3448](https://github.com/Jstar269/Nakagawa-Recomp/pull/3448)
- **A game that ends cleanly after its first picture is not reported as "couldn't start".**
  [#3139](https://github.com/Jstar269/Nakagawa-Recomp/pull/3139)
- **The launcher survives a graphics driver reset.** After the driver resets, its fallback renderer remakes its
  text, cover art and waves instead of drawing from lost pictures. [#2841](https://github.com/Jstar269/Nakagawa-Recomp/pull/2841)
- **The launcher's fallback renderer fits very large picture and waves boxes** instead of running out of memory.
  [#3613](https://github.com/Jstar269/Nakagawa-Recomp/pull/3613), closes [#3538](https://github.com/Jstar269/Nakagawa-Recomp/issues/3538)

### Online features, all opt-in (Experimental)

v0.0.3 connected only for Check for updates and for its build-tool download, which the ZIP doesn't need because
the tools are in it; v0.0.4 is the same. It adds four more connections, each off until you turn it on and accept its
consent card. [Network use](SETUP.md#network-use) lists each host, what is
sent and when, and the [online features guide](ONLINE_FEATURES.md) has the details. How well each works across games
and network conditions is not measured for this release, so all four are **Experimental**.

- **Achievements.** RetroAchievements, in Casual Mode only (Hardcore is not offered). Sign-in is a page in the
  launcher, and the token is kept in Windows Credential Manager. Achievements are off for a game started with
  cheats or with a package that changes its speed, such as Ace's 60 FPS game logic.
  [#2847](https://github.com/Jstar269/Nakagawa-Recomp/pull/2847),
  [#2936](https://github.com/Jstar269/Nakagawa-Recomp/pull/2936)
- **Cover art.** **Download cover art** fetches box art from the libretro thumbnails set for discs that match
  Redump's list. [#2636](https://github.com/Jstar269/Nakagawa-Recomp/pull/2636)
- **Online play.** Games that use PSP ad hoc networking can connect through a community relay server you pick, or
  one you enter, while Online play is on. A game's network dialog can join the group; Game Sharing is refused by
  name. [#2832](https://github.com/Jstar269/Nakagawa-Recomp/pull/2832),
  [#3385](https://github.com/Jstar269/Nakagawa-Recomp/pull/3385)
- **Cheat database download.** Settings can download a cheat database after you confirm the source it names.
  [#3057](https://github.com/Jstar269/Nakagawa-Recomp/pull/3057)

### Enhanced, Ace and cheats

- **Faster silent loads (Experimental).** **Loading speed: Automatic** speeds up disc loading while the game is
  silent, in Enhanced and Ace. Older game packages need a rebuild to use it. **Short waits** (Ace only) skips the
  loading waits an Ace package names, which changes the game's timing. The effect on load times and on
  timing-sensitive play is not measured across games.
  [#2965](https://github.com/Jstar269/Nakagawa-Recomp/pull/2965)
- **Cheats (Experimental).** You can apply a CWCheat file you supply, such as one you use with PPSSPP. Cheats are off
  until you turn them on, only data writes are applied (code writes are refused by name), and the game's window
  marks a run that applies one. The project ships no cheats. [How](YOUR_OWN_GAMES.md#cheats).
  [#2652](https://github.com/Jstar269/Nakagawa-Recomp/pull/2652)
- **Ace readouts.** Ace's speed readout counts the screen refreshes the game actually serviced, the slowed-logic
  warning no longer hides behind it, and the launch notice lists every part.
  [#2964](https://github.com/Jstar269/Nakagawa-Recomp/pull/2964),
  [#2621](https://github.com/Jstar269/Nakagawa-Recomp/pull/2621),
  [#2620](https://github.com/Jstar269/Nakagawa-Recomp/pull/2620)
- **Smooth motion keeps a game's own frames.** When a game leaves 30 frames a second and draws a new picture on
  every screen refresh, Smooth motion no longer holds back the game's own frames for about half a second.
  [#3149](https://github.com/Jstar269/Nakagawa-Recomp/pull/3149)
- **Texture scaling stalls less.** It uses a worker for each spare processor core, frees old scaled textures without
  stopping the graphics card, and sizes its memory budget to the graphics card's memory. The graphics pipeline
  cache is saved whenever a game ends normally, and not after a crash.
  [#2624](https://github.com/Jstar269/Nakagawa-Recomp/pull/2624),
  [#2628](https://github.com/Jstar269/Nakagawa-Recomp/pull/2628),
  [#2629](https://github.com/Jstar269/Nakagawa-Recomp/pull/2629)
- **Graphics options.** A 32-bit depth choice now reaches Enhanced and Ace launches, and the graphics preset card says
  when FSR 1 cannot start. Supersampling 4x runs at 2x at render scale 3x or 4x unless you choose **4x anyway**,
  and the speed readout says **GPU LIMITED** when the graphics card is the limit.
  Their effect on each game's picture and speed is Experimental.
  [#3371](https://github.com/Jstar269/Nakagawa-Recomp/pull/3371),
  [#3019](https://github.com/Jstar269/Nakagawa-Recomp/pull/3019),
  [#2625](https://github.com/Jstar269/Nakagawa-Recomp/pull/2625)
- **Enhancement packages (Experimental).** The package format gains a version 2 declaration, for a game whose logic
  runs at another stock rate than 30 updates a second, and part of the planner that will rescale such a game's
  logic. Nakagawa checks and publishes a version 2 file but cannot build a playable package from one yet: building
  one stops with `version_2_not_built`
  ([format only](ENHANCEMENT_CONTRACT.md#911-format-version-2-any-stock-rate-format-only)). Separately, a timing
  package can now change only the game's data, with no change to its code. No new game package ships with them in
  this release.
  [#3496](https://github.com/Jstar269/Nakagawa-Recomp/pull/3496),
  [#3525](https://github.com/Jstar269/Nakagawa-Recomp/pull/3525),
  [#3043](https://github.com/Jstar269/Nakagawa-Recomp/pull/3043)

### Hot Shots Tennis

- **Yes at the install-data prompt no longer stops the game.** Installing game data is not supported yet, so the
  player tells the game the install was cancelled, and with a window it can draw in, it says so in a notice. The
  game shows its own "installation cancelled" message and goes on. Nothing is copied to the Memory Stick, and the
  log names each refusal. v0.0.3 went on only because it reported an install it never performed.
  [#3732](https://github.com/Jstar269/Nakagawa-Recomp/pull/3732), [#3387](https://github.com/Jstar269/Nakagawa-Recomp/issues/3387)
- **Setup works again with some disc images.** Setup accepts archive entries whose names differ only by case when
  their contents are identical. [#3265](https://github.com/Jstar269/Nakagawa-Recomp/pull/3265)
- **More of the game runs its own code.** Its memory allocator and its copy and fill routines now run as the game's
  own translated code instead of native stand-ins.
  [#2956](https://github.com/Jstar269/Nakagawa-Recomp/pull/2956),
  [#2959](https://github.com/Jstar269/Nakagawa-Recomp/pull/2959)

### Compatibility and accuracy

- **System calls.** Many kernel, thread, file, Memory Stick, clock, audio and display calls now return the codes and
  results a PSP does. Some follow results recorded on a PSP, for example
  [#2645](https://github.com/Jstar269/Nakagawa-Recomp/pull/2645),
  [#2656](https://github.com/Jstar269/Nakagawa-Recomp/pull/2656) and
  [#3472](https://github.com/Jstar269/Nakagawa-Recomp/pull/3472). Failed writes and reads on your PC now reach the
  game as errors instead of success. [#3070](https://github.com/Jstar269/Nakagawa-Recomp/pull/3070)
- **Library modules a game ships.** A module's start code runs on a thread of its own instead of the thread that
  loaded it. [#3414](https://github.com/Jstar269/Nakagawa-Recomp/pull/3414)
- **Graphics lists.** Queuing a display list at a misaligned address, or one that is already queued, returns an
  error code to the game. [#3074](https://github.com/Jstar269/Nakagawa-Recomp/pull/3074), fixes [#3073](https://github.com/Jstar269/Nakagawa-Recomp/issues/3073)
- **Ad hoc discovery.** Five ad hoc discovery calls that had no handler are refused by name instead of stopping
  at an unknown function. [#3503](https://github.com/Jstar269/Nakagawa-Recomp/pull/3503)
- **Fonts and movies.** An upper-case `LIBFONT.PRX` runs the translated font library (this was a Gran Turismo stop),
  a game's own `mpeg.prx` can play more than one movie, and a movie feed that stops short closes, then opens again
  when data arrives. [#2622](https://github.com/Jstar269/Nakagawa-Recomp/pull/2622),
  [#2888](https://github.com/Jstar269/Nakagawa-Recomp/pull/2888),
  [#3459](https://github.com/Jstar269/Nakagawa-Recomp/pull/3459),
  [#3597](https://github.com/Jstar269/Nakagawa-Recomp/pull/3597)
- **Stand-in fonts.** When you have not imported your PSP's fonts, the project's stand-in fonts now use letter
  widths and spacing measured from a PSP's, and a Korean stand-in is sized to fit. Replacement fonts from other
  projects are recognised and counted as stand-ins, not as your PSP's own, and a game's page says when Authentic
  will show text in a stand-in font.
  [#2788](https://github.com/Jstar269/Nakagawa-Recomp/pull/2788),
  [#2797](https://github.com/Jstar269/Nakagawa-Recomp/pull/2797),
  [#2783](https://github.com/Jstar269/Nakagawa-Recomp/pull/2783)
- **Sound.** The low-level MP3 decoder decodes one frame per call, and ATRAC3+ music keeps playing when its buffer
  runs short and keeps its loop refills.
  [#3176](https://github.com/Jstar269/Nakagawa-Recomp/pull/3176),
  [#2962](https://github.com/Jstar269/Nakagawa-Recomp/pull/2962)
- **Graphics.** Vulkan draws more stencil, logic-operation, colour-test, line and point cases on the graphics card,
  and a render target drawn with another stride or format keeps its images. Antialiased lines take the edge
  coverage and texture offset measured on a PSP-3000 and are drawn on the software path; one known difference
  remains: a line whose length is not a whole number of pixels can lose a pixel the PSP lights
  ([#3340](https://github.com/Jstar269/Nakagawa-Recomp/issues/3340)).
  [#3292](https://github.com/Jstar269/Nakagawa-Recomp/pull/3292),
  [#3310](https://github.com/Jstar269/Nakagawa-Recomp/pull/3310),
  [#3302](https://github.com/Jstar269/Nakagawa-Recomp/pull/3302),
  [#3306](https://github.com/Jstar269/Nakagawa-Recomp/pull/3306),
  [#3243](https://github.com/Jstar269/Nakagawa-Recomp/pull/3243),
  [#3467](https://github.com/Jstar269/Nakagawa-Recomp/pull/3467),
  [#3339](https://github.com/Jstar269/Nakagawa-Recomp/pull/3339)
- **Text keeps all its letters.** When a game copies new letters into the picture it keeps them in and then writes
  back the whole cache, the graphics card now uses the new letters. Without this, Hot Shots Tennis's auto-save
  notice, ticker and menu greeting lost letters during development after v0.0.3.
  [#3726](https://github.com/Jstar269/Nakagawa-Recomp/pull/3726), closes [#3715](https://github.com/Jstar269/Nakagawa-Recomp/issues/3715)
- **LittleBigPlanet levels run on the graphics card.** A render target that starts near the end of the PSP's video
  memory stays on the graphics card instead of falling back to the slower software path, and the graphics card
  keeps up to 16 render targets instead of 8. LittleBigPlanet's levels needed both. The larger cache needs much
  more graphics memory only at render scale 4x with Ace supersampling 4x and more than eight live targets (about
  2.4 GB at worst, under 9 MB at default settings); a card that runs out draws those targets on the slower software
  path and says so in the log.
  [#3694](https://github.com/Jstar269/Nakagawa-Recomp/pull/3694), [#3783](https://github.com/Jstar269/Nakagawa-Recomp/issues/3783)
- **Star Wars Battlefront: Elite Squadron.** Its stall reports name the running thread, and its package records the
  runtime source commit, which makes reports easier to follow. In the release check it played on through the
  Bespin ground battle, where v0.0.3 froze (see [What was checked](#what-was-checked-for-this-release)). Its play
  is still Experimental.
  [#2887](https://github.com/Jstar269/Nakagawa-Recomp/pull/2887),
  [#2889](https://github.com/Jstar269/Nakagawa-Recomp/pull/2889)

### Saves

- **Bring in an older save.** When a game's page finds a save an older player kept, it offers **Bring in**, which
  adds the save without overwriting one you already have.
  [#3097](https://github.com/Jstar269/Nakagawa-Recomp/pull/3097)
- **Save lists handle more cases.** A folder that cannot be read refuses the list instead of shortening it, a delete
  list with nothing in it cancels unless you choose, and a save with an out-of-range date gets a zero date.
  [#3587](https://github.com/Jstar269/Nakagawa-Recomp/pull/3587),
  [#3568](https://github.com/Jstar269/Nakagawa-Recomp/pull/3568),
  [#3569](https://github.com/Jstar269/Nakagawa-Recomp/pull/3569)

### Security hardening

- **No keys for the firmware modules it refuses.** The player refuses PSP system software, and v0.0.4 no longer carries PPSSPP's keys for the
  flash0 firmware module tags (kernel, VSH and user-mode modules), except two user-module tags that the library
  modules games ship on their own disc also carry. It opens those only for a file it reads from that disc
  ([how](SETUP.md#encrypted-executables)). [#2717](https://github.com/Jstar269/Nakagawa-Recomp/pull/2717),
  [#3245](https://github.com/Jstar269/Nakagawa-Recomp/pull/3245),
  [#3501](https://github.com/Jstar269/Nakagawa-Recomp/pull/3501)
- **Disc images.** An imported disc is known by the SHA-256 of all of its bytes. Staging refuses member names that
  Windows would merge or that are only dots and spaces. Disc readers, and a launch given a disc image or Memory
  Stick folder, refuse Windows device paths.
  [#2779](https://github.com/Jstar269/Nakagawa-Recomp/pull/2779),
  [#3570](https://github.com/Jstar269/Nakagawa-Recomp/pull/3570),
  [#3381](https://github.com/Jstar269/Nakagawa-Recomp/pull/3381),
  [#3377](https://github.com/Jstar269/Nakagawa-Recomp/pull/3377),
  [#3336](https://github.com/Jstar269/Nakagawa-Recomp/pull/3336)
- **Disc folder loops.** Setup refuses a disc image whose module folders form a loop, instead of walking it
  without end. [#3434](https://github.com/Jstar269/Nakagawa-Recomp/pull/3434), [#3453](https://github.com/Jstar269/Nakagawa-Recomp/pull/3453)
- **Large font tables.** A font file with a very large character table no longer makes the font check, the font
  import or a game's text lookups hang. [#3431](https://github.com/Jstar269/Nakagawa-Recomp/pull/3431), [#3435](https://github.com/Jstar269/Nakagawa-Recomp/pull/3435)
- **Bundled libraries.** Security fixes from FFmpeg, monocypher, libchdr and other bundled libraries are taken as
  dated local changes. [#2816](https://github.com/Jstar269/Nakagawa-Recomp/pull/2816),
  [#2821](https://github.com/Jstar269/Nakagawa-Recomp/pull/2821),
  [#2861](https://github.com/Jstar269/Nakagawa-Recomp/pull/2861)

### Packaging and verification

- **Smaller installed games.** An installed game package keeps only the files it runs with.
  [#2635](https://github.com/Jstar269/Nakagawa-Recomp/pull/2635)
- **Bundled build tools.** The same pinned build tools as v0.0.3 ship in `prereqs/`. Package notices read the
  bundle's own package record, and a CI route builds a title using only the release ZIP's tools.
  [#3457](https://github.com/Jstar269/Nakagawa-Recomp/pull/3457),
  [#3591](https://github.com/Jstar269/Nakagawa-Recomp/pull/3591)
- **Upgrade checks.** Test fixtures hold library, settings and controller files written by the released v0.0.2 and
  v0.0.3 players, so changes are checked against them.
  [#2973](https://github.com/Jstar269/Nakagawa-Recomp/pull/2973)

## Public verification you can reproduce

You can check these parts of v0.0.4 yourself, with no retail ISO, PRX, save, key or decrypted module, as the
[release qualification guide](PREVIEW_RELEASE.md) describes:

- **The player:** `mingw32-make player` builds `build/nakagawa_player.exe` with SDL3.
- **Display smoke test:** `mingw32-make display-smoke`.
- **Production smoke test:** `mingw32-make production-smoke` makes a synthetic PSP PRX, recompiles it from MIPS to C
  to native code, then checks and runs the result.
- **Fail-closed dispatch:** `mingw32-make production-smoke-gap`.
- **Differential cosimulation:** `mingw32-make cosim-selftest`.
- **Platform ladder:** `mingw32-make platform-ladder`.
- **Core runtime self-tests:** `selftest`, `sched-selftest`, `hle-thread-selftest` and `public-safe-verify`.
- **Showcase demos:** `mingw32-make showcase-smoke` runs both project-written demos without a window.

They create their synthetic inputs under the ignored `build/` folder.

### What was checked for this release

These checks ran on 2026-12-04 on Windows 11, on `32bc8f466`, the `main` commit this freeze started from. The fixes
that landed after it, among them [#3630](https://github.com/Jstar269/Nakagawa-Recomp/pull/3630), [#3726](https://github.com/Jstar269/Nakagawa-Recomp/pull/3726) and [#3732](https://github.com/Jstar269/Nakagawa-Recomp/pull/3732), are covered by their own
pull requests' checks and by the runs on the release commit described below, not by the game runs in this list:

- The native core tests, the player screen tests, and the update, About and version tests passed. They include
  the check that a build with no update-signing key offers only the release page.
- A game builds with only the build tools in a release ZIP's `prereqs/` folder
  ([#3591](https://github.com/Jstar269/Nakagawa-Recomp/pull/3591)).
- Library, settings and controller files written by v0.0.3 open in the candidate player and stay unchanged, with
  the same results as in the v0.0.3 player.
- The Windows package was made twice from a locally built bundle: the two ZIPs and the two source ZIPs were
  byte-identical, and the package passed its scans, the publication audit and the asset-name check.
- The unpacked ZIP matched every line of its `SHA256SUMS.txt` and the bundled build tools passed their check. The
  packaged player started with no development tools on `PATH` and an empty data folder, and showed both demos.
- The ZIP's safety checks passed, new among them that its bundled Python ignores Python files and settings planted
  around it.
- **Hot Shots Tennis: Get a Grip**, compared with v0.0.3 on the same day and the same PC, which was also running
  other work, answering No at the game's install prompt. Frames a second,
  v0.0.4 against v0.0.3: Authentic 29.12 against 28.99 over the whole route and 29.95 against 29.93 in the match;
  Enhanced 29.04 against 28.98; Ace 52.7 against 52.8. Setting up the disc took 146 seconds against 619, and the
  build 485 seconds against 715.
- **LittleBigPlanet:** in-level speed matches v0.0.3 (29.7 frames a second on the measured route), and the
  in-level tutorial speech bubbles now draw.
- **Star Wars Battlefront: Elite Squadron**, one run each on the same private route: v0.0.3 froze about 5 seconds
  into the Bespin ground battle, with no new picture after that and nothing naming the stop. v0.0.4 plays on
  through the battle at about 20 frames a second with a correct picture.
- **Linux source build (Ubuntu 24.04 under WSL):** with SDL3 installed, the native core tests, the player build
  and its UI tests passed. Without SDL3 the runtime does not build, as in v0.0.3 (see
  [Known issues](#known-issues)).
- **The synthetic tests**, which use no game, passed all 10 of their checks on `32bc8f466`: the production smoke
  test and its gap case, the co-simulation, platform-ladder (19 of 19), core, scheduler (2,740 checks) and HLE
  thread selftests, the public-safety and shader checks, and the display smoke test (60 frames). They run again on
  the release commit.

On the release commit, as for v0.0.3, the release workflow builds and attests the binaries, the package is made
from them twice and compared, and its scans, publication audit and asset-name checks run again. Not run, as for
v0.0.3: a first run on a clean, offline Windows PC, and the installer check, which must not run where real
Nakagawa data lives (no installer ships).

## What v0.0.4 is not

- **No games included.** This repository contains no game programs, game assets, firmware modules, keys bound to a
  console or a user, or private test recordings. Its only key material is the public game-decryption tables PPSSPP
  also ships, in `src/core/nk_psp_builtin_keys.c`. Nakagawa never downloads games or game data. You supply your own
  disc image of a game you own, or the `EBOOT.PBP` of a PSN release of a UMD game you own.
- **Few network connections, all yours to choose.** Every connection is off until you turn it on:
  [Online features](#online-features-all-opt-in-experimental) and [`SETUP.md`](SETUP.md#network-use). Nothing uploads
  your games, their decrypted files, the programs built from them or your saves.
- **Not a finished emulator.** Hot Shots Tennis is the one retail game rated **Playable**;
  [`COMPATIBILITY.md`](COMPATIBILITY.md) lists how far each tested game gets.
- **No PSP fonts included.** You import them from your own PSP in **Settings > PSP FONTS**
  ([how to copy them](SETUP.md#copying-the-fonts-from-your-psp)). Without them a game shows the project's own open
  fonts.
- **Windows only for the download, and no installer.** The release is one portable ZIP for Windows 11 x64, with
  no `Setup.exe` installer. On Linux, the runtime builds from source and runs the showcase demos
  without a window; games and interactive play are not supported there. The Linux player needs SDL3 installed on
  the system, and SDL3_ttf for its launcher ([Linux development](LINUX_DEVELOPMENT.md)). There is no Android APK
  and no New 3DS build.
- **No save states in the player.** A first stage for developers exists in source builds only. Its files are tied
  to the exact build that wrote them, and no release carries them forward. Use in-game saves.
  [#3464](https://github.com/Jstar269/Nakagawa-Recomp/pull/3464),
  [#3455](https://github.com/Jstar269/Nakagawa-Recomp/pull/3455)

## Checking your download

v0.0.4 is not code-signed, so the first time you run `nakagawa_player.exe`, Windows SmartScreen may say
"Windows protected your PC", because the file has no publisher signature. That warning is about the missing
signature, not about anything found in the file. Don't turn SmartScreen or your antivirus off. Instead, before you
choose **More info** and then **Run anyway**, check that the download is the one this project built:

1. Before you extract it, in the folder where you saved the ZIP, compare its SHA-256 with
   `nakagawa-recomp-0.0.4-windows-x64.zip.sha256`, published next to it on the release page:

   ```powershell
   (Get-FileHash .\nakagawa-recomp-0.0.4-windows-x64.zip -Algorithm SHA256).Hash.ToLower()
   ```

2. After extracting, open PowerShell in the extracted folder (the one with `bin\` in it).
   Check the files listed in `SHA256SUMS.txt`. Continue only if the last line starts with `PASS`.

   ```powershell
   try {
       $Lines = @(Get-Content -LiteralPath .\SHA256SUMS.txt -Encoding UTF8 -ErrorAction Stop)
       if ($Lines.Count -eq 0) { throw 'SHA256SUMS.txt is empty.' }
       foreach ($Line in $Lines) {
           $Hash, $Name = $Line -split '  ', 2
           if (!$Name -or $Hash -notmatch '^[0-9a-f]{64}$') { throw 'Invalid line in SHA256SUMS.txt.' }
           $Actual = Get-FileHash -LiteralPath $Name -Algorithm SHA256 -ErrorAction Stop
           if ($Actual.Hash -ne $Hash) { throw "File does not match: $Name" }
       }
       'PASS: All listed files match.'
   } catch {
       "FAILED: $_"
   }
   ```

3. With the [GitHub CLI](https://cli.github.com/), check that each executable and DLL under `bin\` was
   built by this repository's release workflow. Each file carries a signed build attestation (SLSA Build
   Level 2). The GitHub CLI needs you to sign in once first (`gh auth login`). Set `$Commit` to the full commit
   the release page names (the commit the `v0.0.4` tag points at), then check every file under `bin\`.
   Look for `PASS` on the last line. A single file can pass even if an earlier one failed.

   ```powershell
   $Commit = '<the 40-character commit from the release page>'
   try {
       $Files = @(Get-ChildItem -LiteralPath .\bin -Recurse -File -Force -ErrorAction Stop)
       if ($Files.Count -eq 0) { throw 'No files found in bin.' }
       $Failed = 0
       foreach ($File in $Files) {
           gh attestation verify $File.FullName --repo Jstar269/Nakagawa-Recomp `
               --signer-workflow Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml `
               --source-ref refs/heads/main --source-digest $Commit
           if ($LASTEXITCODE -ne 0) { $Failed++ }
       }
       if ($Failed) { throw "Files that failed verification: $Failed of $($Files.Count)." }
       'PASS: All files in bin verified.'
   } catch {
       "FAILED: $_"
   }
   ```

If any check fails, don't run the file; report it as described under [How to report](#how-to-report).

The checksum file is not signed with an update-signing key: like v0.0.3, this release carries none
([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md)).

### Source of the bundled build tools

The source of the build tools in `prereqs/` is published next to the ZIP as
`nakagawa-recomp-0.0.4-prerequisite-sources.zip`, with its own `.sha256`: the MSYS2 source package of each MSYS2
package, the CPython source release, and the source releases of the libraries built into the CPython runtime.
`prereqs/notices/SOURCES.txt` in the ZIP names each file of the source archive with its SHA-256, and
`prereqs/notices` holds every bundled package's licence files.

## Requirements when running the packaged player

The package puts `bin/nakagawa_player.exe` next to the public source under `source/`
([`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md) defines the layout), with the SDL3 and SDL3_ttf DLLs and the DLLs they
depend on. The Vulkan loader and a Vulkan-capable graphics driver come from your own system.

- **BUILD PACKAGE:** recompiling a game needs Python, GCC and GNU Make. The ZIP carries the pinned ones in
  `prereqs/`, the same as v0.0.3: CPython 3.15.2, and the MSYS2 UCRT64 GCC 16.2, GNU Make 4.4.1, SDL3 3.4.20 and
  their libraries. The player checks them before each build and uses them with no consent card and no download.

**Hardware:** Windows 11 x64 with a Vulkan GPU, 8 GB RAM (16 GB recommended) and 5 GB of free disk space (10 GB on an
SSD recommended). The measured numbers are in [`SETUP.md`](SETUP.md#system-requirements).

**Download size:** the release page gives the size of the ZIP. The build tools in its `prereqs/` unpack to 7,302
files and 699 MB, measured on the candidate on 2026-12-04 with the same pinned tools as v0.0.3, and their source
is a separate download of about 531 MB next to the ZIP (the pinned source files' total); see
[Source of the bundled build tools](#source-of-the-bundled-build-tools). The release page has the final sizes.

## Updating from v0.0.3

- Close v0.0.3, then unpack v0.0.4 into a new folder. Your library, built games, saves and settings are in the
  per-user data folder, so v0.0.4 finds them ([`SETUP.md`](SETUP.md#install-update-and-uninstall-windows)). A
  portable install keeps its data in its own folder: copy that data with its portable marker into the new folder
  first ([portable mode](SETUP.md#portable-mode-portabletxt)). A copy of your data folder before the first start is
  a good idea. Delete the old folder only after v0.0.4 shows your games and saves.
- Settings > **CHECK FOR UPDATES** in v0.0.3 shows v0.0.4 and links to its release page. Neither v0.0.3 nor v0.0.4
  downloads an update itself: neither build carries an update-signing key, so each links to the release page.
- A game package carries its own runtime. A package built by v0.0.3 or older keeps playing as it did, and the
  fixes in this release reach that game when you rebuild its package. The player suggests it: at start it offers
  **Rebuild your games** (**Rebuild all** or **Later**), the game is marked **Older build**, and **PLAY** asks once
  before it starts the old package (**Play anyway**). **Loading speed: Automatic** also needs that rebuild.
- An Ace or 60 FPS package built by v0.0.3 asks for one rebuild: its game page offers **REBUILD PACKAGE**. The
  package predates the check that it still matches its Ace declaration, and the player refuses to reuse an Ace
  package whose declaration changed. [#3116](https://github.com/Jstar269/Nakagawa-Recomp/pull/3116)
- If a launcher or shortcut starts `nakagawa_player.exe` with options: beside an option that runs without the
  launcher window, such as `--launch-title` or `--prepare`, v0.0.4 refuses an unknown option or a stray argument by
  name and exits with code 2, where v0.0.3 ignored it. A start that opens the launcher ignores them as v0.0.3 did,
  and the library says what was ignored. A missing value is refused in every start. `--iso <path>` now works as
  well as `--iso=<path>`, and `--version` prints the version
  ([Start a game from another launcher](SETUP.md#start-a-game-from-another-launcher)).
  [#2881](https://github.com/Jstar269/Nakagawa-Recomp/pull/2881), [#3725](https://github.com/Jstar269/Nakagawa-Recomp/pull/3725)
- If you built from source: a development build that calls itself `0.1.0-dev` ranks above 0.0.4, so its Check for
  updates says it has the newest version. Build from this release's commit to get a player that calls itself 0.0.4.

## Known issues

- **A yes/no message box the window cannot draw can be answered Yes unread.** It takes its default button. Save
  delete and overwrite questions are not affected ([#3714](https://github.com/Jstar269/Nakagawa-Recomp/issues/3714)).
- **Linux: the runtime does not build without SDL3.** A Linux build needs SDL3 installed even for the parts
  that open no window; v0.0.3 was the same ([#3734](https://github.com/Jstar269/Nakagawa-Recomp/issues/3734)).
- **Linux and macOS: a game's on-screen keyboard can stop the game.** When the game window cannot draw the
  keyboard, the run stops by name (`OSK_HOST_UNAVAILABLE`) where v0.0.3 answered "cancelled" and the game went
  on. Windows is not affected: it falls back to its own input box ([#3737](https://github.com/Jstar269/Nakagawa-Recomp/issues/3737)).
- **Two thread calls stop the run by name where v0.0.3 answered them:** releasing the wait of a thread that is not
  waiting, and ending or deleting a thread from an interrupt handler. No retail game is known to reach either
  ([#3728](https://github.com/Jstar269/Nakagawa-Recomp/issues/3728)).
- **Programs that use graphics signals with a signal callback stop by name.** Homebrew built with the PSPSDK
  graphics library that calls `sceGuSignal` stops at its first signal, where v0.0.3 went on without calling the
  game's handler. No retail game is known to hit it ([#3729](https://github.com/Jstar269/Nakagawa-Recomp/issues/3729)).
- **Online features are Experimental.** Which games and relay servers work together is not measured for this
  release.
- **Hot Shots Tennis at 60 FPS is short of a steady 60.** An earlier version of its package measured 57 to 60
  updates a second on a busy PC, with short dips; a `SLOWED` line in the log names a stretch under 57. In this
  release's check, on a PC running other work, Ace ran at 52.7 frames a second, as v0.0.3 did on the same day
  ([#1732](https://github.com/Jstar269/Nakagawa-Recomp/issues/1732)).
- **LittleBigPlanet's 60 FPS package is Experimental**, and for disc version 2.00 only. Two scenes run long,
  gadgets and mechanisms other than the emitter are not surveyed, and the camera follow and the music fade are not
  rescaled ([#1931](https://github.com/Jstar269/Nakagawa-Recomp/issues/1931)).
- **Some sound effects and text clicks drop out in Hot Shots Tennis while it loads**
  ([#1296](https://github.com/Jstar269/Nakagawa-Recomp/issues/1296)).
- **Hot Shots Tennis's title-logo sound effects match a PSP's level only approximately**
  ([#2135](https://github.com/Jstar269/Nakagawa-Recomp/issues/2135)).
- **Hot Shots Tennis's in-game text uses the project's stand-in fonts unless you import your PSP's**
  ([#1300](https://github.com/Jstar269/Nakagawa-Recomp/issues/1300)).
- **Overlapping see-through layers can still blend wrongly on the GPU** in the cases the ordered path does not
  cover ([#2109](https://github.com/Jstar269/Nakagawa-Recomp/issues/2109)).
- **Texture scaling, Smart 2D filter and several Ace parts change the pictures a game can read back**, and their
  comparison runs are not complete; they are off by default for that reason.
- **Movie timing.** The number of decoded movie pictures and the audio offset are not fully matched to a PSP
  ([#279](https://github.com/Jstar269/Nakagawa-Recomp/issues/279)).
- **Most other games stop early.** Typical named causes are unsupported system calls and interpreter rejections.
  A game that keeps running on a black screen ends with **STOP GAME**.
- **Not code-signed.** Windows SmartScreen warns on first run; see [Checking your download](#checking-your-download).

## How to report

If something goes wrong in the player (`bin\nakagawa_player.exe`), note what you did and what the screen said.
Testers who want a full pass/fail run can follow [`SMOKE_TEST.md`](SMOKE_TEST.md).

Send the result of a [`SMOKE_TEST.md`](SMOKE_TEST.md) run with the
[Smoke Test Report issue template](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=smoke_test_report.yml),
and a bug you met in ordinary use with the
[bug report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=bug_report.yml).
To tell us how far a game gets, post in
[Compatibility reports](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/compatibility-reports), and
for questions, ask in [Help](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help).

When you report a problem:

1. Say which step in [`SMOKE_TEST.md`](SMOKE_TEST.md) failed and what the error card said. **Copy details** on
   the card puts a short report on the clipboard, including the error code.
2. Settings > **Problem report** writes the logs and settings a report needs into one ZIP on your PC
   ([`SETUP.md`](SETUP.md#local-problem-report-nk_clipy-report)).
3. Read every file before you attach it, to make sure it contains nothing private: no disc images, no game files,
   no decryption keys, and no personal paths you don't want to share.

## Thanks

Thank you to everyone who reported problems, tested fixes and reviewed changes since v0.0.3.
