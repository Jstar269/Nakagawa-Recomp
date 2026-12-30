<!-- markdownlint-disable-file MD041 -- the centred header starts with a div -->
<div align="center">

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/brand/nakagawa-mark-dark.svg">
  <img src="docs/images/brand/nakagawa-mark-light.svg" width="96" height="96" alt="Nakagawa mark">
</picture>

# Nakagawa Recomp

**A new, recompiled life for your PSP games. Hot Shots Tennis: Get a Grip plays today, with 60 FPS in Ace mode. LittleBigPlanet is Experimental.**

**[Download](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.1.0) · [Your first game](docs/FIRST_GAME.md) · [How it works](#how-it-works) · [Which games work](docs/COMPATIBILITY.md) · [Website](https://jstar269.github.io/Nakagawa-Recomp/) · [Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions)**

[![Latest release](https://img.shields.io/github/v/release/Jstar269/Nakagawa-Recomp?style=flat&label=release&labelColor=1c2430&color=2f6fdb)](https://github.com/Jstar269/Nakagawa-Recomp/releases)
[![Downloads](https://img.shields.io/github/downloads/Jstar269/Nakagawa-Recomp/total?style=flat&label=downloads&labelColor=1c2430&color=2f6fdb)](https://github.com/Jstar269/Nakagawa-Recomp/releases)
[![Stars on GitHub](https://img.shields.io/github/stars/Jstar269/Nakagawa-Recomp?style=flat&label=stars&labelColor=1c2430&color=2f6fdb)](https://github.com/Jstar269/Nakagawa-Recomp)
[![Tests on main](https://img.shields.io/github/actions/workflow/status/Jstar269/Nakagawa-Recomp/ci.yml?branch=main&style=flat&label=tests&labelColor=1c2430)](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/ci.yml)
[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-2f6fdb?style=flat&labelColor=1c2430)](LICENSE)
[![Platform: Windows 11 · Linux and Android (Experimental)](https://img.shields.io/badge/platform-Windows%2011%20%C2%B7%20Linux%20and%20Android%20%28Experimental%29-2f6fdb?style=flat&labelColor=1c2430)](docs/SETUP.md)

<img src="docs/media/readme-four-games-960.png" width="100%" alt="Four PSP games running in Nakagawa Recomp: Hot Shots Tennis, God of War: Chains of Olympus, LittleBigPlanet and Guilty Gear XX Accent Core Plus">

**[Watch the showcase video](https://youtu.be/mddOVOH1U6g)** (2:53) · [A 28-second rally with sound](https://jstar269.github.io/Nakagawa-Recomp/media/hst-rally.mp4)

<sub>Hot Shots Tennis, God of War: Chains of Olympus, LittleBigPlanet and Guilty Gear XX Accent Core Plus, running in Nakagawa Recomp. The games belong to their publishers. This repository contains no game data: you need your own copy of each game, and nothing here downloads one.</sub>

</div>

## What you get

- **60 FPS.** Ace mode plays a Hot Shots Tennis match at 60 FPS instead of 30 on a Windows PC
  ([measured at 60](https://github.com/Jstar269/Nakagawa-Recomp/issues/1732#issuecomment-7799761393);
  [at 30](https://github.com/Jstar269/Nakagawa-Recomp/issues/1296#issuecomment-7799760928)).
- **Higher resolution and widescreen.** Enhanced mode draws a game at up to 1920x1088, takes texture packs
  (Experimental), and can show more of a 3D scene on an ultrawide screen
  ([options and limits](docs/YOUR_OWN_GAMES.md#graphics-presets)).
- **Loading speed.** Enhanced and Ace speed up disc loading while the game is silent.
  Experimental, and not measured yet ([the setting](docs/YOUR_OWN_GAMES.md#graphics-presets)).

You choose how a game plays. It plays in Authentic until you pick another mode
([play modes](docs/ENHANCEMENT_CONTRACT.md#10-play-modes-authentic-enhanced-and-ace)):

- **Authentic:** The original game, as close to a real PSP as possible.
- **Enhanced:** The same game, looking, sounding and running better.
- **Ace:** Improvements made for this one game.

## What to expect today

Nakagawa is a work in progress, and you bring your own game.

- **Games.** One retail game is playable so far: Hot Shots Tennis: Get a Grip, tested on its North American
  disc (UCUS-98701). Most others are untested or stop early ([which games work](docs/COMPATIBILITY.md)).
- **Platforms.** Nakagawa runs on Windows 11 (64-bit). Linux and Android are Experimental
  ([platforms](docs/PLATFORMS.md)).
- **Privacy.** Offline by default, with no telemetry; every connection is opt-in
  ([network use](docs/SETUP.md#network-use)).
- **Where PPSSPP is the better choice.** For general PSP play on a PC, phone or handheld, especially if you want
  save states, [use PPSSPP](https://github.com/hrydgard/ppsspp)
  ([why Nakagawa, when PPSSPP exists](docs/PROJECT_MODEL.md#why-nakagawa-when-ppsspp-exists)).

## Download

**[Download the latest release](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.1.0)**: one ZIP for
Windows 11 (64-bit) with a Vulkan graphics card, build tools included
([system requirements](docs/SETUP.md#system-requirements)). The release page also has an installer.

1. Extract the ZIP and start `bin\nakagawa_player.exe`.
2. Drag in a disc image of a game you own: an `.iso`, `.cso`, `.zso` or `.chd`, or the `EBOOT.PBP` of a PSN release
   of a UMD game.
3. On **Game found**, choose **Add to library**. If the player copies the game's files, wait until the game's
   page opens.
4. On that page, choose **Build game**, then **Play**.

In the development build, choose **Choose a folder** on Welcome or **Add files or a folder** in the
library. You can also drop a folder or several images onto the window. Review the games, then add the
ones you want. You can set them up together or later. [Adding a folder](docs/SETUP.md#adding-a-folder)
explains how to check the folder again.

[Your first game on Windows](docs/FIRST_GAME.md) covers every step, updating and your saves. The ZIP isn't
code-signed, so Windows may warn you the first time
([how to check the download](docs/RELEASE_NOTES_v0.1.0.md#checking-your-download)).

On Android, [Obtainium](https://github.com/ImranR98/Obtainium) can install the app and
keep it up to date. The address `obtainium://add/https://github.com/Jstar269/Nakagawa-Recomp` is text, not a button.
Opened on a device that has Obtainium, it shows the Add App page with this project's address filled in, the same as
typing `https://github.com/Jstar269/Nakagawa-Recomp` there yourself, and you add the app from that page
([where Nakagawa is published](docs/PUBLISHING.md)). The app's signing certificate has this SHA-256 fingerprint:
`F1:C6:F0:FA:A5:4A:F8:A3:6B:35:4E:C9:33:11:21:AD:6D:E0:3C:4D:7B:5F:84:03:DA:47:E3:18:15:AB:F3:8C`.

No game at hand? The library's **Test this device** row (**Test this PC** in v0.1.0) has two
demos that need no game files:

<div align="center">

<img src="docs/images/showcase-ge-scene.gif" width="49%" alt="Nakagawa 3D Showcase: a brightly textured cube rotating against a dark background in the recompiled demo"> <img src="docs/images/showcase-breakout.gif" width="49%" alt="Nakagawa Breakout Showcase: the ball moving through a colored brick field above the paddle and score">

<sub>Two project-written PSP programs, recompiled and running at the PSP's native 480×272. No commercial game is shown in these two demos, and none is included.</sub>

</div>

## How it works

Nakagawa translates a game's MIPS code into C ahead of time and compiles it, with a runtime, into a native
program. Like an emulator, the runtime re-creates the PSP's system software, graphics and sound, and a small
interpreter runs valid code that wasn't translated, inside code the analyzer found.

```mermaid
flowchart LR
    disc["Your disc image"] --> recomp["Recompiler<br>MIPS to C"] --> cc["C compiler"] --> game["Native program<br>with the PSP runtime"]
```

[The pipeline](docs/ARCHITECTURE.md#pipeline) · [Code tour](docs/CODE_TOUR.md) ·
[What Nakagawa is, and what it isn't](docs/PROJECT_MODEL.md#what-nakagawa-is-and-what-it-isnt) ·
[All documentation](docs/README.md)

To build from source you need Windows 11 x64, PowerShell 7.6+, MSYS2 UCRT64, CPython 3.15 or 3.14, and Git (the
Vulkan SDK is recommended); then run `mingw32-make player`
([setup](docs/SETUP.md#prerequisites); [Linux](docs/LINUX_DEVELOPMENT.md)).

## Community

- **Help.** [Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help) ·
  [where each question goes](.github/SUPPORT.md) · [security and rights-holder reports](SECURITY.md), in private
- **Report a game.** The
  [game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml) needs no
  development tools.
- **Contribute.** [`CONTRIBUTING.md`](CONTRIBUTING.md) ·
  [good first issues](https://github.com/Jstar269/Nakagawa-Recomp/labels/good%20first%20issue); most code work
  needs no game, disc or PSP.
- **Built with Nakagawa.** [Persona PSP for Nintendo Switch](https://github.com/Sezero75/persona-psp-switch-port) ·
  [Pataport](https://github.com/AlessioGiacobbe/pataport) ·
  [Lord of Apocalypse Recompiled](https://github.com/Khagatai/Lord-of-Apocalypse-Recompiled)
  ([about them](docs/PROJECT_MODEL.md#built-with-nakagawa))
- **Matching decompilations.** [hst-decomp](https://github.com/Jstar269/hst-decomp) ·
  [lbp-psp-decomp](https://github.com/Jstar269/lbp-psp-decomp)
  ([how they relate](docs/PROJECT_MODEL.md#matching-decompilations-for-contributors))

## License and lineage

GPL-3.0-or-later ([LICENSE](LICENSE)); some files keep GPL-2.0-or-later or their upstream terms. The project began as
a fork of [sal063's PSP Recompilation Project](https://github.com/sal063/PSP-recompilation-project) and still contains
code from it and code adapted from [PPSSPP](https://github.com/hrydgard/ppsspp); the ATRAC audio and H.264 video
decoders come from FFmpeg. It is not endorsed by those upstream authors. Details: [NOTICE.md](NOTICE.md) and
[CREDITS.md](CREDITS.md).

Nakagawa is built with the help of AI coding tools, and a person must understand and verify that work
([AI use](docs/AI_USAGE.md)).

[![CodeQL](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/Jstar269/Nakagawa-Recomp/actions/workflows/codeql.yml)
[![Coverage (Python tooling and native core tests)](https://codecov.io/gh/Jstar269/Nakagawa-Recomp/graph/badge.svg?branch=main)](https://app.codecov.io/gh/Jstar269/Nakagawa-Recomp)
[![OpenSSF Best Practices](https://www.bestpractices.dev/projects/15701/badge)](https://www.bestpractices.dev/projects/15701)
[![OpenSSF Baseline](https://www.bestpractices.dev/projects/15701/baseline)](https://www.bestpractices.dev/projects/15701)
[![OpenSSF Scorecard](https://api.scorecard.dev/projects/github.com/Jstar269/Nakagawa-Recomp/badge)](https://scorecard.dev/viewer/?uri=github.com/Jstar269/Nakagawa-Recomp)
[![hst-decomp code matched: 90.3% on 26 December 2026 (commit baa236cb)](docs/images/badges/hst-decomp.svg)](https://github.com/Jstar269/hst-decomp)

## Legal

Nakagawa Recomp is an unofficial fan project. It is not affiliated with or endorsed by Sony Interactive
Entertainment, Clap Hanz, or any game publisher. PlayStation and PSP are trademarks of Sony Interactive
Entertainment Inc., and game titles are trademarks of their owners; they are named here only to say what the project
works with. This repository contains no game files, firmware or Sony system fonts. Nakagawa decrypts your own disc
locally with the public game key tables PPSSPP ships; it never downloads games, and it is built to refuse PSP system
software when opening a game ([how](docs/SETUP.md#encrypted-executables)). You can separately
[import fonts from your own updater](docs/SETUP.md#your-own-firmware).

Rights holders with a concern about anything here can contact the maintainer privately through
[GitHub private reporting](https://github.com/Jstar269/Nakagawa-Recomp/security/advisories/new) or the contact on
the [maintainer's profile](https://github.com/Jstar269). We aim to respond promptly and will remove material where
appropriate.

## Dedication

Dedicated to Blitzen: One of the greatest pets you could ever have. A companion from beginning to end.

An absolute sweetheart.

2012-2026
