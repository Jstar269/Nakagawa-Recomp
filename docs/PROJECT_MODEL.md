# Project Model and Public Boundaries

Nakagawa Recomp has three related but distinct engineering products. Keeping them separate prevents
HST-specific compatibility work, private reverse-engineering artifacts, and reusable PSP tooling
from becoming indistinguishable in code review or a public release.

The sections from [What Nakagawa is, and what it isn't](#what-nakagawa-is-and-what-it-isnt) on are the longer
description of the project that the [README](../README.md) links to: what it is, how it compares with PPSSPP,
and the projects around it.

## Product 1 — Hot Shots Tennis recompilation

**Purpose:** translate and run the supported PSP release of *Hot Shots Tennis: Get a Grip* on a
Windows host through independently maintained code generation and runtime compatibility layers.

**Current repository owner:** the HST manager, HST build profile, title-specific module layout,
accepted input routes, and compatibility fixes.

**Private inputs:** retail ISO, decrypted executable/modules, extracted assets, saves/install data,
oracle traces, screenshots/frame dumps, and any locally supplied game-specific key material.

**Public source surface:** general source, tests, synthetic fixtures, interoperability facts, and
provenance records that do not contain or reconstruct copyrighted game expression.

Product 1 is not a game download, emulator distribution, or substitute source release of the game.
The active public repository and every release must not contain the game or
a mechanically translated distribution of its implementation.

## Product 2 — Hot Shots Tennis decompilation/reconstruction

**Purpose:** a complete (100%) decompilation of the title: source code for every function that
compiles back to machine code identical to the retail executable, with each function marked
matched only after a byte-for-byte comparison (see [DECOMPME_INTEGRATION.md](DECOMPME_INTEGRATION.md)).
It is evidence-driven and exists to understand and maintain the title. It lives in its own
repository, [Jstar269/hst-decomp](https://github.com/Jstar269/hst-decomp), public since 2026-10-17 by maintainer
decision: that repository's publish filter keeps out Sony SDK reconstructions, game data, keys and compilers, and
its matching sources carry their own licensing there. Its sources are never copied or translated into this
repository; only the interoperability facts and independently implemented fixes described below cross over.

Product 2 may consume private analysis aids such as function maps, decompiler output, local symbols,
and comparison notes, but those materials are not automatically suitable for the Product 1 public
source tree. Facts needed for interoperability—addresses, ABI behavior, structure layouts, NIDs, and
observed state transitions—should be recorded narrowly. Expressive decompiler output or
mechanically translated game implementation must remain outside the public source tree unless
qualified review establishes a separate lawful distribution basis.

Product 2 should export reviewable interfaces rather than contaminate shared code with opaque
private-derived patches:

- function/address metadata with provenance;
- private decompilation context bundles;
- reproducible local comparison scripts;
- explicit handoffs from a private finding to an independently implemented compatibility change;
- tests demonstrating behavior without embedding retail bytes.

## Product 3 — General PSP recompiler/decompiler toolkit

**Purpose:** extract reusable PSP/Allegrex analysis, translation, runtime, and verification
capabilities from the HST bring-up.

Product 3 must not assume HST's zero base, entry, module addresses, filesystem layout, HLE frontier,
or accepted routes. Reusable pieces should be configuration- or manifest-driven and tested with
source-owned synthetic ELF/PRX/PBP fixtures. PSPSDK/PSPDEV can provide versioned ABI declarations,
build tools, and synthetic workloads, but they are not an exact firmware or hardware oracle.

Candidates for Product 3 include:

- bounded ELF/PRX/PBP parsing and relocation;
- Allegrex/MIPS analysis and C code generation;
- a versioned title manifest format;
- source-owned instruction, ABI, scheduler, GE, and import fixtures;
- a reusable native runtime/HLE boundary;
- differential trace formats and comparison tools;
- decomp.me context/export tooling;
- PSPDEV/PSPSDK declaration synchronization;
- optional PSPLINK or hardware-oracle collection tools that never become runtime requirements.

## Direction

Nakagawa Recomp's long-term goal is to evolve into a definitive, multi-title PSP recompilation and preservation platform built from original code wherever possible.

While initial development began by adapting upstream open-source toolkits, the architectural direction systematically replaces convenience shortcuts and high-level approximations with maximal sensible low-level emulation (LLE), precise hardware-measured semantics, and original implementations. Core initiatives include:

- Driving title-specific HLE overrides toward zero in generic runtime code
- Prioritizing guest execution fidelity over host reimplementations
- Expanding data-driven multi-title manifest planning
- Delivering and hardening the standalone native player interface

See [`LLE_FIDELITY_ARCHITECTURE.md`](LLE_FIDELITY_ARCHITECTURE.md) for the fidelity doctrine and [`HLE_AND_WORKAROUND_INVENTORY.md`](HLE_AND_WORKAROUND_INVENTORY.md) for the HLE budget that drives title-specific overrides to zero.

## Roadmap (next 12 months)

The project intends to:

- keep publishing Windows releases with build provenance attestations, as v0.0.1 (2026-10-28) and v0.0.2 did;
- broaden title support through generic fixes rather than per-title patches
  ([#308](https://github.com/Jstar269/nakagawa-recomp/issues/308)). PAC-MAN Championship Edition reaches
  its menu, plays a stage, and saves, closes and resumes in the native player with no title-specific branch
  or HLE override ([#1126](https://github.com/Jstar269/nakagawa-recomp/issues/1126), met 2026-10-28);
- extend the [title qualification route](TITLE_TESTING.md) past boot, so menus, gameplay, saving, loading, movies,
  rendering and recovery are each reported, and a stage that was not proven reads `NOT_RUN`, `BLOCKED` or `SKIP`.
  Retail titles stay local-only: a run on a user's own game is recorded outside the public tree, and only a
  public-safe summary is published;
- deliver one-click play from a PSP ISO the user owns, without the developer toolchain
  ([#308](https://github.com/Jstar269/nakagawa-recomp/issues/308)), within the lawful-input and fail-closed rules;
- move more of the runtime from high-level emulation to low-level emulation, measured against a physical PSP;
- take the Linux and Android player builds, which exist as development builds, to full support ([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306),
  [#360](https://github.com/Jstar269/nakagawa-recomp/issues/360); see [LINUX_DEVELOPMENT.md](LINUX_DEVELOPMENT.md) and
  [ANDROID_DEVELOPMENT.md](ANDROID_DEVELOPMENT.md)) and bring the player to macOS
  ([#329](https://github.com/Jstar269/nakagawa-recomp/issues/329)).

It does not intend to bundle games, firmware, console-unique or user keys, or proprietary PSP fonts (the player ships
open-licensed UI fonts in `assets/fonts/ui/`), to download game data, or to help users obtain
games they do not own. Live priorities are the open [GitHub issues](https://github.com/Jstar269/nakagawa-recomp/issues).

## Dependency direction

The desired direction is:

```text
General PSP toolkit (Product 3)
        ↑ reusable mechanisms and contracts
HST recompilation (Product 1)
        ↔ narrow private evidence interfaces
HST decompilation/reconstruction (Product 2)
```

Product 3 must not import private HST artifacts. Product 1 may configure Product 3. Product 2 may
produce private evidence used to design Product 1 fixes, but those fixes must be independently
expressed and verified.

## Required provenance label for changes

Every nontrivial change should be classifiable as one or more of:

| Label | Meaning |
| --- | --- |
| `general` | reusable PSP/toolchain behavior supported by public specifications or source-owned tests |
| `title-config` | HST values expressed as data/configuration rather than hard-coded reusable logic |
| `title-compat` | narrowly HST-specific runtime behavior with evidence and a retirement/generalization criterion |
| `private-analysis` | local-only analysis material that must not enter the public source repository |
| `upstream-derived` | adapted from an identified third party with exact revision and license provenance |
| `generated-private` | generated from retail/private inputs and prohibited from publication |

A change should not be described as general merely because it happens to work for HST.

## Public-source candidate rules

A public source candidate should include only material that has passed all applicable gates:

1. no retail executable, ISO, PRX, firmware, key, save, asset, trace, screenshot, frame dump, or
   game-derived hash manifest;
2. no raw decompiler database/output or mechanically translated proprietary implementation;
3. exact source and license lineage for every incorporated third-party component;
4. project-level GPLv3 metadata distinguished from inherited component/file provenance;
5. corresponding source, build scripts, notices, and dependency manifests tied to any distributed
   binary;
6. history/privacy review completed on the actual public repository history;
7. synthetic/public tests sufficient to exercise parsers and reusable mechanisms without private
   fixtures;
8. accurate non-affiliation, no-game-content, no-keys, warranty, and legal-jurisdiction disclaimers;
9. no claim of legal clearance, correctness, security, reproducibility, or compatibility beyond the
   evidence actually completed.

## What the project ships and does not ship

The repository ships source code, documentation and the notices listed in
[`NOTICE.md`](../NOTICE.md). It does not ship game executables, game assets,
firmware files, keys bound to a console or a user, or private traces; its only
key material is the public game-decryption tables PPSSPP also ships
(`src/core/nk_psp_builtin_keys.c`). The user supplies the game
files. Nakagawa decrypts the user's own disc locally with built-in tables and is built to refuse PSP system software
([how](SETUP.md#encrypted-executables)). The rules also allow the user's own firmware, decrypted and kept on the
user's machine as PPSSPP 2.0 does ([Your own firmware](SETUP.md#your-own-firmware)); the code does not support it
yet. This section is not
legal advice. Check the rules where you live.

The project's operational rules are:

- do not ship or solicit game content;
- do not ship keys or secret values;
- do not market the project as authorized, official, or endorsed;
- use game/platform names only to identify compatibility;
- do not state that a root open-source license grants rights to third-party content;
- require qualified review before public distribution of uncertain PGF, PGD/amctrl, generated, or
  history-derived material. The retired private PGD/amctrl backend stays excluded under this rule
  ([`PUBLIC_SOURCE_PROFILE.md`](PUBLIC_SOURCE_PROFILE.md)). The disc PGD reader `src/rt/pgd.c` is not
  such material: it is adapted from PPSSPP's GPL source with its origin recorded in
  [`src/core/PROVENANCE.md`](../src/core/PROVENANCE.md), the maintainer admitted it as a public path on
  2026-12-17, and every build includes it;
- provide a private rights-holder reporting path and act promptly on substantiated concerns.

See `NOTICE.md`, `SECURITY.md`, `docs/PUBLIC_SOURCE_PROFILE.md`, and
`docs/PUBLICATION_READINESS.md` for the maintained operational details.

## Repository structure

The active topology is:

- `Jstar269/nakagawa-recomp` is the active sanitized public source repository;
- its public history deliberately begins with the sanitized restoration lineage,
  without the former development history as ordinary ancestry;
- private Product 2 material and private evidence stay outside the public source
  history;
- any binary release is built from a tagged public-source candidate plus user-supplied private
  inputs, with its exact SBOM/notices/corresponding source archived alongside it.

Do not reconnect private/pre-sanitization ancestry or otherwise change this
topology without a documented threat model, provenance review, migration plan,
and explicit maintainer authorization.

## What Nakagawa is, and what it isn't

Nakagawa Recomp is a tool you run on your own computer. It turns the program on a PSP disc you own into a native
Windows program. It doesn't include any game.

- **No game data in this repository.** There are no game files, no code generated from a game, no keys tied to a
  console, no PSP firmware and none of the PSP's system fonts. The only keys here come from the public
  decryption tables PPSSPP also ships ([credits](../CREDITS.md)). Nakagawa is built to refuse PSP system software
  today. The project's rules now allow using your own firmware on your own computer, as PPSSPP 2.0 does; that
  support is not built yet ([#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143)).
  The development version (`main`) refuses those files by tag, by form and, in a disc image, by path, and since
  2026-11-19 carries no key for the tags on its refusal list, except two user-module tags that the library modules
  games ship on their own disc also carry, which it opens only for a file it reads from that disc
  ([how](SETUP.md#encrypted-executables)). The v0.0.4 download is the first release with that change; the
  v0.0.3 download predates it and still carries PPSSPP's keys for the flash0 firmware module tags (kernel, VSH
  and user-mode modules).
- **You bring your own copy.** You add a disc image of a game you own. Nakagawa decrypts and recompiles it on your
  own computer, and nothing uploads your game, its decrypted files, the program built from it or your saves, or
  shares anything built from it.
- **Offline by default, with no telemetry.** The player connects to the internet only for a feature you turn on, and
  [Network use](SETUP.md#network-use) lists each one with the host it reaches. (The opt-in achievements
  feature, when you turn it on, sends RetroAchievements your user name and sign-in token, your password once at
  sign-in, the game's hash, your unlocks, the game's Rich Presence text every two minutes, and the Nakagawa and
  operating system versions, as that page explains.)
- **Released games.** Nakagawa works from the compiled program on your disc and needs no game's source code. The
  games it is developed and tested with are released PSP games, along with test programs the project wrote and public
  PSPSDK sample programs.
- **Free software, made with AI help.** Nakagawa is licensed GPL-3.0-or-later
  ([license and lineage](../README.md#license-and-lineage)). It is built with the help of AI coding tools. Every commit since
  2026-10-31 carries an `Assisted-by:` line naming the AI tools that helped with it; earlier commits name them in an
  `Assisted-by:` or `Co-Authored-By:` line, or not at all. The project's rules require a person to understand and
  verify that work ([AI use](AI_USAGE.md)).

## Why Nakagawa, when PPSSPP exists?

Nakagawa began with its maintainer's childhood favorite, *Hot Shots Tennis: Get a Grip*. It never had a successor, and
with the PS Vita store closing in July 2027
([PlayStation Blog](https://blog.playstation.com/2026/07/01/an-update-on-playstation-store-for-ps3-and-ps-vita/)), the
maintainer didn't want it lost. Nakagawa is about preserving games like it and keeping them improving.

[PPSSPP](https://github.com/hrydgard/ppsspp) is a great emulator, and Nakagawa owes it a lot: parts of Nakagawa are
adapted from or modeled on its code ([credits](../CREDITS.md)). Nakagawa takes a different route:

- **A native Windows program per game.** The game's code is translated once, before you play, so a package can
  change the game's own code when it is built.
- **60 FPS game logic.** Ace, an opt-in mode, adds a package that targets one update per guest VBLANK for the game's own
  logic ("60", nominally; about 59.94 updates per second against about 29.97 stock) and adjusts selected timing
  values for that target. It ships for Hot Shots Tennis and as Experimental for LittleBigPlanet
  ([what was measured](COMPATIBILITY.md#ace-mode-what-was-measured)).
- **Control parts in Ace.** Two opt-in parts, both off by default: Late pad sampling can read the controller later
  in a 60 FPS update, when there is time before the next frame, so a press can reach the screen sooner, and Stick
  dead zone lets smaller pushes of the stick register in a game with a declared dead zone, such as Hot Shots
  Tennis. Late pad sampling changes the game's timing, and Stick dead zone changes its feel
  ([release notes](RELEASE_NOTES_v0.0.3.md#ace-mode-60-fps-game-logic)).
- **Ultrawide for 3D scenes.** On a screen wider than 16:9, the Widescreen option shows more of a game's 3D scene;
  objects a game skips off screen can pop in at the edges, and it can't be combined with Smooth motion.
- **Matching decompilations.** Hot Shots Tennis and LittleBigPlanet each have a public
  [matching decompilation](#matching-decompilations-for-contributors). No decomp source is copied into Nakagawa.
  A decompilation's function names can label the C that Nakagawa generates, and what the Hot Shots Tennis one shows
  about the game helps replace workarounds for it with general fixes.
- **Open PSP research.** Project-written test programs measure a real PSP, and the
  [measured results](HARDWARE_ORACLE.md#measured-to-date-index--exact-cells-only-do-not-generalize) are public,
  for emulator developers too.

Other people's projects already build on Nakagawa: [Built with Nakagawa](#built-with-nakagawa) lists three.

Like PPSSPP, Nakagawa is free software. Nakagawa is GPL-3.0-or-later; PPSSPP's README says it was originally released
under the GPL 2.0 (and later), and its files carry their own notices. It works offline by default, with no telemetry
([network use](SETUP.md#network-use)).

For general PSP play on a PC, phone or handheld, especially if you want save states, **use PPSSPP.**
Nakagawa is an experimental pre-release with one playable retail game.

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

## How it works, in brief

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
  also works; [how to copy them](SETUP.md#copying-the-fonts-from-your-psp)).
- The player works offline, and every connection it can make is opt-in and off by default. In v0.0.4 those are
  fetching build tools when they aren't already present, checking for a newer version when you ask, and the
  features new since v0.0.3: achievements, cover art, online play and a cheat database download. v0.0.4 doesn't
  download updates itself, and links to the release page instead. [Network use](SETUP.md#network-use) lists
  each connection, the host it reaches and when.

[`docs/ARCHITECTURE.md`](ARCHITECTURE.md#pipeline) describes the pipeline, and
[`docs/CODE_TOUR.md`](CODE_TOUR.md) follows one game through the code.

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

## Matching decompilations (for contributors)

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
