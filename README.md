<!-- markdownlint-disable-file MD041 -- the centred header starts with a div -->
<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/brand/nakagawa-mark-dark.svg">
  <img src="docs/images/brand/nakagawa-mark-light.svg" width="96" height="96" alt="Nakagawa mark">
</picture>

# Nakagawa Recomp

**A new, recompiled life for your PSP games. Natively higher frame rates, faster loading times, and unlocked visuals beyond emulation. Play Hot Shots Tennis: Get a Grip today, with LittleBigPlanet and more in the works.**

<table>
<tr>
<td width="33%" valign="top">
<b>Higher frame rates</b><br>
Ace mode aims Hot Shots Tennis's own logic at 60 updates a second instead of 30: real game updates, not repeated frames.<br>
<a href="#ace-mode-what-was-measured">What was measured</a>
</td>
<td width="33%" valign="top">
<b>Loading speed</b><br>
The game is compiled before you play, and an optional setting fast-forwards silent disc loads. The saving is not measured yet.<br>
<a href="docs/RELEASE_NOTES_v0.0.4.md#enhanced-ace-and-cheats">Details and limits</a>
</td>
<td width="33%" valign="top">
<b>Unlocked visuals</b><br>
Draw the game at a higher resolution, or show more of a 3D scene on an ultrawide screen; objects can pop in at the edges.<br>
<a href="docs/YOUR_OWN_GAMES.md#graphics-presets">Options and limits</a>
</td>
</tr>
</table>

**[Get it](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.0.4) · [How it works](#how-it-works) · [Which games work](docs/COMPATIBILITY.md) · [What to expect today](#what-to-expect-today) · [Website](https://jstar269.github.io/Nakagawa-Recomp/) · [Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions)**

**[Watch the showcase video](https://youtu.be/mddOVOH1U6g)** (2:53, YouTube): the launcher, Enhanced and Ace modes, and
games still in development. It was recorded frame by frame with the player's own recorder
([how](docs/DEBUGGING.md#recording-a-video-of-a-run)), so it shows how the games look, not how fast they run on a
given PC. There is also a [28-second Hot Shots Tennis rally with sound](https://jstar269.github.io/Nakagawa-Recomp/media/hst-rally.mp4)
(MP4, 4.5 MB), recorded with v0.0.1.

[![CI](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/ci.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-2F6FD0.svg)](LICENSE)
[![Platform: Windows 11 x64](https://img.shields.io/badge/platform-Windows%2011%20x64-2F6FD0.svg)](docs/SETUP.md)

<sub>The games shown belong to their publishers. This repository contains no game data: you need your own copy of a game, and nothing here downloads one.</sub>

</div>

## What to expect today

Nakagawa is an experimental pre-release. You add a disc image of a game you own, build it, and play. You need your own
copy of every game: Nakagawa includes none, and nothing downloads one.

- **Games.** One retail game is fully playable so far, Hot Shots Tennis: Get a Grip, tested on its North American
  edition (UCUS-98701), besides two demos the project wrote. [See what works, and the known limits](docs/COMPATIBILITY.md).
- **Platforms.** Windows 11 (64-bit) is the one released platform. Linux builds from source as a development setup,
  and the [v0.1.0 release notes](docs/RELEASE_NOTES_v0.1.0.md) describe Experimental Android and Linux downloads that
  are not released yet.
- **Ace and loading speed.** Ace mode is Experimental: it ships for Hot Shots Tennis, has an Experimental package for
  LittleBigPlanet, and is not yet a steady 60 ([what was measured](#ace-mode-what-was-measured)). Loading speed is
  Experimental too, and its effect on load times is not measured across games.
- **Where PPSSPP is the better choice.** For general PSP play on a PC, phone or handheld, especially if you want save
  states, [use PPSSPP](https://github.com/hrydgard/ppsspp)
  ([why Nakagawa, when PPSSPP exists](#why-nakagawa-when-ppsspp-exists)).

Nakagawa translates a game's code into C ahead of time and compiles it into a native Windows program. Like an
emulator, its runtime re-creates the PSP's system software, graphics and sound, and a small interpreter runs valid
code that wasn't translated, inside code the analyzer found. Opt-in extras include Widescreen, which shows more of a
game's 3D scene on an ultrawide screen.

## What Nakagawa is, and what it isn't

Nakagawa Recomp is a tool you run on your own computer. It turns the program on a PSP disc you own into a native
Windows program. It doesn't include any game.

- **No game data in this repository.** There are no game files, no code generated from a game, no keys tied to a
  console, no PSP firmware and none of the PSP's system fonts. The only keys here come from the public
  decryption tables PPSSPP also ships ([credits](CREDITS.md)). Nakagawa is built to refuse PSP system software
  today. The project's rules now allow using your own firmware on your own computer, as PPSSPP 2.0 does; that
  support is not built yet ([#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143)).
  The development version (`main`) refuses those files by tag, by form and, in a disc image, by path, and since
  2026-11-19 carries no key for the tags on its refusal list, except two user-module tags that the library modules
  games ship on their own disc also carry, which it opens only for a file it reads from that disc
  ([how](docs/SETUP.md#encrypted-executables)). The v0.0.4 download is the first release with that change; the
  v0.0.3 download predates it and still carries PPSSPP's keys for the flash0 firmware module tags (kernel, VSH
  and user-mode modules).
- **You bring your own copy.** You add a disc image of a game you own. Nakagawa decrypts and recompiles it on your
  own computer, and nothing uploads your game, its decrypted files, the program built from it or your saves, or
  shares anything built from it.
- **Offline by default, with no telemetry.** The player connects to the internet only for a feature you turn on, and
  [Network use](docs/SETUP.md#network-use) lists each one with the host it reaches. (The opt-in achievements
  feature, when you turn it on, sends RetroAchievements your user name and sign-in token, your password once at
  sign-in, the game's hash, your unlocks, the game's Rich Presence text every two minutes, and the Nakagawa and
  operating system versions, as that page explains.)
- **Released games.** Nakagawa works from the compiled program on your disc and needs no game's source code. The
  games it is developed and tested with are released PSP games, along with test programs the project wrote and public
  PSPSDK sample programs.
- **Free software, made with AI help.** Nakagawa is licensed GPL-3.0-or-later
  ([license and lineage](#license-and-lineage)). It is built with the help of AI coding tools. Every commit since
  2026-10-31 carries an `Assisted-by:` line naming the AI tools that helped with it; earlier commits name them in an
  `Assisted-by:` or `Co-Authored-By:` line, or not at all. The project's rules require a person to understand and
  verify that work ([AI use](docs/AI_USAGE.md)).

## Why Nakagawa, when PPSSPP exists?

Nakagawa began with its maintainer's childhood favorite, *Hot Shots Tennis: Get a Grip*. It never had a successor, and
with the PS Vita store closing in July 2027
([PlayStation Blog](https://blog.playstation.com/2026/07/01/an-update-on-playstation-store-for-ps3-and-ps-vita/)), the
maintainer didn't want it lost. Nakagawa is about preserving games like it and keeping them improving.

[PPSSPP](https://github.com/hrydgard/ppsspp) is a great emulator, and Nakagawa owes it a lot: parts of Nakagawa are
adapted from or modeled on its code ([credits](CREDITS.md)). Nakagawa takes a different route:

- **A native Windows program per game.** The game's code is translated once, before you play, so a package can
  change the game's own code when it is built.
- **60 FPS game logic.** Ace, an opt-in mode, adds a package that targets one update per guest VBLANK for the game's own
  logic ("60", nominally; about 59.94 updates per second against about 29.97 stock) and adjusts selected timing
  values for that target. It ships for Hot Shots Tennis, short of a steady 60, and as Experimental for LittleBigPlanet
  ([what was measured](docs/RELEASE_NOTES_v0.0.3.md#ace-mode-60-fps-game-logic)).
- **Control parts in Ace.** Two opt-in parts, both off by default: Late pad sampling can read the controller later
  in a 60 FPS update, when there is time before the next frame, so a press can reach the screen sooner, and Stick
  dead zone lets smaller pushes of the stick register in a game with a declared dead zone, such as Hot Shots
  Tennis. Late pad sampling changes the game's timing, and Stick dead zone changes its feel
  ([release notes](docs/RELEASE_NOTES_v0.0.3.md#ace-mode-60-fps-game-logic)).
- **Ultrawide for 3D scenes.** On a screen wider than 16:9, the Widescreen option shows more of a game's 3D scene;
  objects a game skips off screen can pop in at the edges, and it can't be combined with Smooth motion.
- **Matching decompilations.** Hot Shots Tennis and LittleBigPlanet each have a public
  [matching decompilation](#matching-decompilations-for-contributors). No decomp source is copied into Nakagawa.
  A decompilation's function names can label the C that Nakagawa generates, and what the Hot Shots Tennis one shows
  about the game helps replace workarounds for it with general fixes.
- **Open PSP research.** Project-written test programs measure a real PSP, and the
  [measured results](docs/HARDWARE_ORACLE.md#measured-to-date-index--exact-cells-only-do-not-generalize) are public,
  for emulator developers too.

Other people's projects already build on Nakagawa: [Built with Nakagawa](#built-with-nakagawa) lists three.

Like PPSSPP, Nakagawa is free software. Nakagawa is GPL-3.0-or-later; PPSSPP's README says it was originally released
under the GPL 2.0 (and later), and its files carry their own notices. It works offline by default, with no telemetry
([network use](docs/SETUP.md#network-use)).

For general PSP play on a PC, phone or handheld, especially if you want save states, **use PPSSPP.**
Nakagawa is an experimental pre-release with one playable retail game.

## Start here

This page writes player labels in mixed case; on screen, buttons and some headings appear in capitals.

**Try it without a game:** start with [Your first game on Windows](docs/FIRST_GAME.md). It checks the
[download](#download) and walks you through the two demos in the library's **Test this PC** row, a rotating 3D cube
and a small Breakout game that the project wrote and that need no game files.

**To play a game you own:** follow the same guide. It uses the tested disc, *Hot Shots Tennis: Get a Grip*
(UCUS98701), and explains each step from adding the disc to your saves. [Download](#download) lists the file formats
the player takes and what you need.

**If you're stuck:** ask in [Help](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help) on
Discussions; [Getting help](#getting-help) says where each kind of question goes.

**To help:** try a game you own and tell us how far it gets in the
[game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml).
For code, most work needs no game, no disc and no PSP, because the repository tests itself with fixtures it
generates. Set up on [Windows](docs/SETUP.md) or [Linux](docs/LINUX_DEVELOPMENT.md), run
`mingw32-make contrib-check` (on Linux, `make contrib-check`), then follow
[Contributing without a game disc](CONTRIBUTING.md#contributing-without-a-game-disc) or pick an issue labelled
[`no-disc-needed`](https://github.com/Jstar269/Nakagawa-Recomp/labels/no-disc-needed).

The showcase video and a 28-second rally with sound are at the top of this page, and the
[v0.0.2 release page](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.0.2) has screenshots of Enhanced
mode.

## What works today

v0.0.4 is an experimental pre-release. *Hot Shots Tennis: Get a Grip* is playable, with full matches and Story Mode.
It runs in **Authentic** mode, as released, or in **Enhanced** mode, which adds options such as texture filtering,
Smooth motion and Widescreen. **Ace** mode adds a package with a game logic target of one update per guest VBLANK to
Enhanced (nominally 60 updates per second, about 59.94, against about 29.97 stock). It ships for Hot Shots
Tennis and as an Experimental package for *LittleBigPlanet* (disc version 2.00 only). Ace is off until you choose it. On tested development builds, *PAC-MAN Championship Edition* played a game in
each of its six modes and *Super Stardust Portable* reached gameplay on its first planet.
[`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md) lists other titles and their test results. In an automated test
of development builds in November 2026, 68 games besides Hot Shots Tennis and LittleBigPlanet reached gameplay
([how they were counted](docs/COMPATIBILITY.md#a-scripted-input-test-november-2026); the
[showcase video](https://youtu.be/mddOVOH1U6g) shows 16). Other games are untested, or have had only a first
launch with no input: in the maintainer's whole-library build of 2026-10-31, before v0.0.2 and v0.0.3, 326 of
the 692 verified retail disc images drew at least one frame that way. Of all 755 images in that build, 261 ended at
a named missing piece, 389 were still running when their time ran out, and for 105 the report names no missing
piece ([how they were counted](docs/COMPATIBILITY.md#whole-library)). When a game needs something Nakagawa doesn't
support, it usually stops and names the missing piece, but not always: some games end without naming a cause, and
some keep running on a black screen.

### Ace mode: what was measured

**Ace mode for *Hot Shots Tennis: Get a Grip*.** This opt-in mode runs the game's own logic up to 60 times a second
instead of 30, with selected timing values rescaled to match: more real game updates, not repeated or in-between
frames. "60" is the nominal label: the target is one update per guest VBLANK, 60000/1001 Hz, so about 59.94 updates
a second against about 29.97 for the stock game. It isn't a steady 60 yet: in a measured match of package
14.0.0-pre1, on a PC busy with other work, it ran at about 57 updates a second with short dips
([what was measured, and the known limits](docs/ENHANCEMENT_CONTRACT.md#9101-hot-shots-tennis-ucus98701-hsttimingnative_60hz)).
LittleBigPlanet has an Experimental Ace package.

**LittleBigPlanet** is Experimental, with no tier: on disc version 2.00, a private route reaches the first tutorial
level, and nothing past the start of that level has been checked. Its Ace package is off by default, and the version
that ships hasn't been measured at 60 updates a second ([what is known](docs/COMPATIBILITY.md#title-compatibility)).

**Linux and Steam Deck** aren't supported: the only player release is for Windows. On Linux, hosted CI builds the
runtime and the player and smoke-tests them without a display, but interactive play isn't supported
([#306](https://github.com/Jstar269/Nakagawa-Recomp/issues/306)). Wine and Proton aren't supported platforms either
([details](docs/SETUP.md#wine-and-proton)).

**Next:** `main` is the development line toward v0.1.0, and the
[v0.1.0 milestone](https://github.com/Jstar269/Nakagawa-Recomp/milestone/3) lists the work planned for it.

## How it differs

Nakagawa Recomp is a static recompiler for the PlayStation Portable. It translates a game's MIPS code into C once,
before you play, and compiles it into a native Windows program. Like an emulator, its runtime re-creates the PSP's
system software, graphics and sound, and a small interpreter runs valid code that wasn't translated, inside code the
analyzer found. You supply the
game from your own disc: Nakagawa includes no games, game data, firmware or system fonts.

| Approach | How the game runs | Which games | What you get |
| :--- | :--- | :--- | :--- |
| **Nakagawa Recomp** | Its code is translated into C on your PC, ahead of time, and compiled into a native program. | The same steps for every disc: import, build, play. Most games are untested or stop early, usually naming what is missing. One retail game is playable so far. | **Authentic** play as released, **Enhanced** options for any game (supersampling, texture packs, Widescreen and more), and **Ace** packages for one game at a time. |
| Recompiled port of one game | Also translated ahead of time, in a project made for that one game. | One game per project. | Whatever its authors build, including deep changes to the game. |
| Emulator such as PPSSPP | The game's code is translated or interpreted while it runs (as of PPSSPP 2.0, every JIT is IR-based). | Compatibility varies by game. Check [PPSSPP's compatibility reports](https://report.ppsspp.org/games). | Save states, online and ad hoc play, upscaling, texture packs and more. As of PPSSPP 2.0, it can also run a firmware its user installs: the XMB, PS1 games through the firmware's emulator, and UMD Video and UMD Music discs. |

[Why Nakagawa, when PPSSPP exists?](#why-nakagawa-when-ppsspp-exists) says when each one is the better choice.

## Built with Nakagawa

Other people's projects build on Nakagawa. Each is its own project, with its own authors and status, and each needs
your own copy of its game.

- [Persona PSP for Nintendo Switch](https://github.com/Sezero75/persona-psp-switch-port): an unofficial Switch
  homebrew port of the US PSP version of *Shin Megami Tensei: Persona*, linked with Nakagawa's runtime and a Switch
  backend.
- [Pataport](https://github.com/AlessioGiacobbe/pataport): a fork of Nakagawa tuned for *Patapon 3*, which its README
  says plays at 60 fps on macOS (Apple Silicon).
- [Lord of Apocalypse Recompiled](https://github.com/Khagatai/Lord-of-Apocalypse-Recompiled): an experimental Windows
  port of the Japanese *Lord of Apocalypse*, with an English translation its README calls a work in progress, using
  Nakagawa as its framework.

## Download

[Download v0.0.4](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.0.4), the latest release: one ZIP for
Windows 11, 64-bit. It includes the build tools, so there is nothing else to install.
[Your first game on Windows](docs/FIRST_GAME.md) walks through these steps one at a time, from checking the download
and trying a demo to adding your disc and finding your saves.

1. Extract the ZIP and start `bin\nakagawa_player.exe`.
2. If **Choose a nickname** opens, choose **Skip** to keep the default, or enter a name and choose **Done**.
3. Drag your disc image or supported `EBOOT.PBP` into the library. Check the disc's page and choose
   **Add to library** if offered; if the page asks for files, follow its instructions. On an empty library, you
   can choose **Start setup wizard** instead and follow the first-game guide.
4. Open the game's card. If it says **CHECKING PACKAGE**, wait. Choose **BUILD PACKAGE** or **REBUILD PACKAGE** if
   offered, then choose **PLAY** when available.

Nakagawa decrypts your game on your PC. This release does not import
[PSP system firmware](docs/SETUP.md#encrypted-executables).

The ZIP isn't code-signed, so Windows may warn you the first time. The
[release notes](docs/RELEASE_NOTES_v0.0.4.md) say what works, what doesn't, and
[how to check the download](docs/RELEASE_NOTES_v0.0.4.md#checking-your-download).

**If your antivirus flags the player**, use the commands in the release notes to compare the ZIP's SHA-256 with
the published checksum and verify the build attestation for `nakagawa_player.exe`. If both checks pass, report
the detection as a possible false positive to your antivirus vendor.

**Updating from v0.0.3 or older:** close the old player, then extract v0.0.4 into a new folder. It finds your
library, saves and settings in your per-user data folder, and **Rebuild all** queues games built by an older
version. A portable copy (one with `portable.txt` beside `nakagawa_player.exe`) keeps them in its own `bin\data`
folder instead. A new folder does not find them: follow [portable mode](docs/SETUP.md#portable-mode-portabletxt)
before you start the new version. Keep the old folder and a separate backup until the new player can start your
games without the old folder and load the saves you expect. To look for a newer release, open **Settings**. On the
**Updates** row, choose **Check for updates** to open the Updates card and ask GitHub whether a newer release is
available. Wait for the result. If the card says you have the newest version or the check failed, choose
**Check again** to retry.

You need:

- Windows 11, 64-bit, with a graphics card that supports Vulkan.
- 8 GB of RAM (16 GB recommended) and 5 GB of free disk space (10 GB or more recommended), ideally on an SSD
  ([system requirements](docs/SETUP.md#system-requirements)).
- Your own copy of the game as an uncompressed `.iso` disc image, or the `EBOOT.PBP` of a PSN release of a UMD game.
  The player also takes a compressed `.cso`, `.zso` or `.chd` image and expands it once, when you add it, into a
  plain `.iso` in its data folder, so leave room for the full `.iso` ([details](docs/SETUP.md#compressed-disc-images)).
  If a file can't be decrypted, [`docs/YOUR_OWN_GAMES.md`](docs/YOUR_OWN_GAMES.md) says what to do.

## Compatibility

| Game | Rating | Notes |
| --- | --- | --- |
| *Hot Shots Tennis: Get a Grip* | Playable | Full matches and Story Mode play. Its title file, which describes the game to Nakagawa, ships with Nakagawa. A 2026-10-27 measurement of two development builds from before v0.0.1, on a Ryzen 9 5900X shared with other work ([#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)), found 27.9 to 29.8 of the game's own 30 frames per second in matches and 29.2 to 29.6 in menus. Sound effects and text clicks can drop out while the game loads. The opening movie shows black in v0.0.1 and plays from v0.0.2. |
| *PAC-MAN Championship Edition* | In-game | Reaches its menu, plays a stage and resumes from its own save, through general fixes with no game-specific code ([#552](https://github.com/Jstar269/nakagawa-recomp/pull/552), [#556](https://github.com/Jstar269/nakagawa-recomp/pull/556), [#1126](https://github.com/Jstar269/nakagawa-recomp/issues/1126)). In the development version (`main`) it plays a game in each of its six modes until the last life is lost, and records each score; a game played to its time limit hasn't been tried ([#3465](https://github.com/Jstar269/nakagawa-recomp/issues/3465)). |
| *Super Stardust Portable* | In-game | In the development version (`main`) it goes through its menus and reaches gameplay on its first planet, with no game-specific code. It used to stop at a vector maths (VFPU) instruction after difficulty select. Nothing past the first planet has been checked. In a frame-rate test of a development build it ran at 30 frames per second in play, falling to 20 ([#3288](https://github.com/Jstar269/nakagawa-recomp/issues/3288)). |
| Other games with test results, including *LittleBigPlanet* and *Star Wars Battlefront: Elite Squadron* | No tier | Earlier tests reached the first tutorial in *LittleBigPlanet* and played through the Bespin ground battle in *Elite Squadron*. [The compatibility table](docs/COMPATIBILITY.md) describes the tests and their limits. |
| Any other PSP game | No tier | The player tries to import it and build a package, and usually names what stops it; some games end without naming a cause. A package that builds says nothing about how the game plays. Most are untested or have had only a first launch with no input ([whole library](docs/COMPATIBILITY.md#whole-library); [#308](https://github.com/Jstar269/Nakagawa-Recomp/issues/308)). |
| Two showcase demos | Playable | Small PSP programs the project wrote as tests. They ship with the release and need no game files. |

Ratings are the words the player shows. Hot Shots Tennis and the two showcase demos are rated from the player's own record;
every other rating comes from the game's status in [`docs/COMPATIBILITY.md`](docs/COMPATIBILITY.md#status-words),
which has the full detail for every game and every part of the PSP. To report how a game runs, use the
[game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml).

## How it works

Nakagawa translates the game's machine code into C ahead of time and compiles it together with a runtime that stands
in for the PSP's system software, graphics and sound. The player is written in C with SDL3 and Vulkan.

- **Authentic** is the default play mode. **Enhanced** offers options
  such as texture filtering, Smooth motion (for games that run at 30 FPS), Widescreen (for 3D
  scenes) and sharper enlarging with AMD FSR 1, and each one can be turned off.
- When a game needs something Nakagawa doesn't support, it usually stops and names the missing piece, but not
  always: some games end without naming a cause, and some keep running on a black screen.
- No games, firmware or Sony system fonts ship here, and no game data is ever downloaded. Games show the project's
  own open fonts ([#313](https://github.com/Jstar269/nakagawa-recomp/issues/313)) unless you import the fonts from
  your own PSP in Settings > **PSP FONTS** (from a source checkout, `python tools/nk_cli.py fonts import <folder>`
  also works; [how to copy them](docs/SETUP.md#copying-the-fonts-from-your-psp)).
- The player works offline, and every connection it can make is opt-in and off by default. In v0.0.4 those are
  fetching build tools when they aren't already present, checking for a newer version when you ask, and the
  features new since v0.0.3: achievements, cover art, online play and a cheat database download. v0.0.4 doesn't
  download updates itself, and links to the release page instead. [Network use](docs/SETUP.md#network-use) lists
  each connection, the host it reaches and when.

[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md#pipeline) describes the pipeline, and
[`docs/CODE_TOUR.md`](docs/CODE_TOUR.md) follows one game through the code.

## Build from source

You need Windows 11 x64 with a Vulkan GPU, PowerShell 7.6+, MSYS2 UCRT64, CPython 3.15 (3.14 is also accepted), the
Vulkan SDK and Git.
[`docs/SETUP.md`](docs/SETUP.md#prerequisites) lists the exact packages and the setup steps. To develop on Linux,
follow [`docs/LINUX_DEVELOPMENT.md`](docs/LINUX_DEVELOPMENT.md); interactive play isn't supported there.

A checkout of `main` is the development version, toward v0.1.0. To build the released version, check out the
`v0.0.4` tag, whose player calls itself `0.0.4`.

1. Get the source and build the player from its folder:
   `git clone https://github.com/Jstar269/Nakagawa-Recomp.git`, then `cd Nakagawa-Recomp`, then
   `mingw32-make player`.
2. Start `build\nakagawa_player.exe`, then drag a game's `.iso` into the window or choose **START SETUP WIZARD**.
   Later games go in through the **Add a disc image you own** tile in the library.
3. The player checks the disc. If the game's code is encrypted, Nakagawa decrypts your own disc on your PC into that
   game's folder. If a file can't be decrypted, the player names it and the reason, and you can add a decrypted copy
   from your own disc instead.
4. Press **BUILD PACKAGE**, then **PLAY**. If your PC doesn't have the build tools yet, consent once and the player
   downloads the exact versions it needs.

The release ZIP includes two showcase demos that need no game files. From a checkout,
`mingw32-make player showcase` builds them, and the player lists them on its own. On Windows this needs WSL 2 and
PSPDEV ([steps](docs/SETUP.md#showcase-demos-on-windows-wsl-2-and-pspdev)).

| ![Nakagawa 3D Showcase: a brightly textured cube rotating against a dark background in the recompiled demo](docs/images/showcase-ge-scene.gif) | ![Nakagawa Breakout Showcase: the ball moving through a colored brick field above the paddle and score](docs/images/showcase-breakout.gif) |
| :---: | :---: |
| **3D Showcase** | **Breakout Showcase** |

<div align="center"><sub>Two project-written PSP programs, recompiled and running at the PSP's native 480×272. No commercial game is shown in these two demos, and none is included.</sub></div>

## Matching decompilations (for contributors)

[![hst-decomp code matched](https://img.shields.io/badge/dynamic/json?url=https%3A%2F%2Fraw.githubusercontent.com%2FJstar269%2Fhst-decomp%2Fmain%2Fdocs%2Fobjdiff-report.json&query=%24.measures.matched_code_percent&suffix=%25&label=hst-decomp%20code%20matched&color=2F6FD0)](https://github.com/Jstar269/hst-decomp)

[hst-decomp](https://github.com/Jstar269/hst-decomp) rebuilds the code of Hot Shots Tennis: Get a Grip as C and C++
that compiles back to the original bytes. [lbp-psp-decomp](https://github.com/Jstar269/lbp-psp-decomp) does the same
for LittleBigPlanet on the PSP. Both are source-only and contain no game data.

No decomp source is copied into Nakagawa, which is meant for any PSP game. The decomp's function names can label the
C that Nakagawa generates ([#1495](https://github.com/Jstar269/Nakagawa-Recomp/pull/1495)), and what it shows about
the game helps replace Nakagawa's Hot Shots Tennis workarounds with general fixes
([#363](https://github.com/Jstar269/Nakagawa-Recomp/issues/363)).

Work belongs in the recompiler and runtime when its cause is general, such as a system call, an instruction, a
display-list command or a build step, because the fix then helps every game and can be tested with synthetic
fixtures. It belongs in a decompilation project only when it rebuilds one function's source so that it compiles back to
the original bytes, which needs your own copy of the game. If you are unsure, open an issue here and describe what you
saw.

## Getting help

Nakagawa Recomp is a small, early project run by one maintainer, and
[GitHub Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions) is the place to talk:

- Stuck setting up the player or building a game: read [`docs/SETUP.md`](docs/SETUP.md) and
  [`docs/YOUR_OWN_GAMES.md`](docs/YOUR_OWN_GAMES.md), then ask in
  [Help](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help).
- To report how far a game gets, use the
  [game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml).
- To compare experiences with other players, join
  [Compatibility reports in Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/compatibility-reports).
- A bug: the [bug report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=bug_report.yml),
  after searching the [open issues](https://github.com/Jstar269/Nakagawa-Recomp/issues).
- A security problem, or a rights-holder concern: privately, as [`SECURITY.md`](SECURITY.md) describes, never in a
  public issue or discussion.

Please don't share game files, decrypted files, private paths or personal data anywhere public.
[`.github/SUPPORT.md`](.github/SUPPORT.md) lists every kind of question and where it goes.

## Contributing

- **Report a game.** Try a game you own. Tell us how it went in the [game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml). You do not need development tools.
- **Fix something small.** Pick a [good first issue](https://github.com/Jstar269/Nakagawa-Recomp/labels/good%20first%20issue). Check that it is free before you claim it. Use [Contributing without a game disc](CONTRIBUTING.md#contributing-without-a-game-disc) to get started.
- **Make a game's Ace Mode.** Start with the [Ace Mode or mod proposal form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=ace_mode_proposal.yml). Give each improvement its own line. Read the [enhancement rules](docs/ENHANCEMENT_CONTRACT.md) before you build it.

To talk about a game with other players, join [Compatibility reports in Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/compatibility-reports).

For code, most work needs no game, no disc and no PSP: the repository tests itself with fixtures it generates.

1. Set up on [Windows](docs/SETUP.md) or [Linux](docs/LINUX_DEVELOPMENT.md) and run `mingw32-make contrib-check`
   (on Linux, `make contrib-check`).
2. Pick an issue labelled [`good first issue`](https://github.com/Jstar269/Nakagawa-Recomp/labels/good%20first%20issue)
   or [`no-disc-needed`](https://github.com/Jstar269/Nakagawa-Recomp/labels/no-disc-needed), or follow
   [Contributing without a game disc](CONTRIBUTING.md#contributing-without-a-game-disc). For anything bigger than a
   small fix, comment on the issue first.
3. [`CONTRIBUTING.md`](CONTRIBUTING.md) has the rules and the checks to run before you open a pull request. If you
   use AI tools, [`docs/AI_USAGE.md`](docs/AI_USAGE.md) says how to disclose them in your commits.

[`docs/CODE_TOUR.md`](docs/CODE_TOUR.md) follows one game through the code. To carry the project on in a fork of
your own, start with [`docs/FORKING.md`](docs/FORKING.md).

[All documentation](docs/README.md) · [Accessibility](ACCESSIBILITY.md) · [Getting help](.github/SUPPORT.md) ·
[Security](SECURITY.md) · [Code of conduct](CODE_OF_CONDUCT.md) · [AI use](docs/AI_USAGE.md)

## Project health

[![CodeQL](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/codeql.yml)
[![Coverage (Python tooling and native core tests)](https://codecov.io/gh/Jstar269/Nakagawa-Recomp/graph/badge.svg?branch=main)](https://app.codecov.io/gh/Jstar269/Nakagawa-Recomp)
[![OpenSSF Best Practices](https://www.bestpractices.dev/projects/15701/badge)](https://www.bestpractices.dev/projects/15701)
[![OpenSSF Baseline](https://www.bestpractices.dev/projects/15701/baseline)](https://www.bestpractices.dev/projects/15701)
[![OpenSSF Scorecard](https://api.scorecard.dev/projects/github.com/Jstar269/Nakagawa-Recomp/badge)](https://scorecard.dev/viewer/?uri=github.com/Jstar269/Nakagawa-Recomp)

## License and lineage

GPL-3.0-or-later ([LICENSE](LICENSE)); some files keep GPL-2.0-or-later or their upstream terms. The project began as
a fork of [sal063's PSP Recompilation Project](https://github.com/sal063/PSP-recompilation-project) and still contains
code from it and code adapted from [PPSSPP](https://github.com/hrydgard/ppsspp); the ATRAC audio and H.264 video
decoders come from FFmpeg. It is not endorsed by those upstream authors. Details: [NOTICE.md](NOTICE.md) and
[CREDITS.md](CREDITS.md).

## Legal

Nakagawa Recomp is an unofficial fan project. It is not affiliated with or endorsed by Sony Interactive
Entertainment, Clap Hanz, or any game publisher. PlayStation and PSP are trademarks of Sony Interactive
Entertainment Inc., and game titles are trademarks of their owners; they are named here only to say what the project
works with. This repository contains no game files, firmware or Sony system fonts. Nakagawa decrypts your own disc
locally with the public game key tables PPSSPP ships; it never downloads games, and it is built to refuse PSP system
software ([how](docs/SETUP.md#encrypted-executables)); using your own firmware locally, as PPSSPP 2.0 does, is planned
([#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143)). The v0.0.3 download still carries PPSSPP's keys for the
flash0 firmware module tags (kernel, VSH and user-mode modules). v0.0.4, like the development version since
2026-11-19, carries none of them except two user-module tags that games' own disc libraries also carry, which it
opens only for a file it reads from that disc.

Rights holders with a concern about anything here can contact the maintainer privately through
[GitHub private reporting](https://github.com/Jstar269/Nakagawa-Recomp/security/advisories/new) or the contact on
the [maintainer's profile](https://github.com/Jstar269). We aim to respond promptly and will remove material where
appropriate.

## Dedication

Dedicated to Blitzen: One of the greatest pets you could ever have. A companion from beginning to end.

An absolute sweetheart.

2012-2026
