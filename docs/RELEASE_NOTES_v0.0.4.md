# Nakagawa Recomp v0.0.4 Release Notes

**Status** — Draft for **v0.0.4 - &lt;NAME&gt;**. The release page will identify the exact commit after qualification.
**Audience** — Players updating from v0.0.3 or trying Nakagawa for the first time.

## What v0.0.4 is

Nakagawa Recomp takes code from a PlayStation Portable game you own, translates it into C and builds a game
package that runs on your computer. Your game files stay on your machine. To try the player without a game,
use the two bundled homebrew demos. The [setup guide](SETUP.md) has the requirements and the steps for adding
your own disc image.

v0.0.4 is an interim Experimental release of the fixes landed since [v0.0.3](RELEASE_NOTES_v0.0.3.md).
The release download is planned as a Windows portable ZIP. On Linux, follow the
[build-from-source guide](LINUX_DEVELOPMENT.md). Qualification of the ZIP, Linux builds, gameplay and
upgrades is pending.

## What's new

### Player and launcher

- **Setup for Hot Shots Tennis.** RecompLauncher can ask for the matching disc, prepare the build and launch
  the game. The native player also has a headless preparation route for use by launchers.
  [#3183](https://github.com/Jstar269/Nakagawa-Recomp/pull/3183)
- **Pause the build queue.** The queue remembers a pause across restarts. A game's own startup music can play
  on its page and releases the audio stream when you start the game.
  [#2934](https://github.com/Jstar269/Nakagawa-Recomp/pull/2934),
  [#2937](https://github.com/Jstar269/Nakagawa-Recomp/pull/2937),
  [#3045](https://github.com/Jstar269/Nakagawa-Recomp/pull/3045)
- **Clearer controls and reports.** Enhanced and Ace settings are grouped by category. The player reports when
  Vulkan runs on the CPU, and Copy Details identifies the package that actually ran.
  [#2644](https://github.com/Jstar269/Nakagawa-Recomp/pull/2644),
  [#2944](https://github.com/Jstar269/Nakagawa-Recomp/pull/2944),
  [#3041](https://github.com/Jstar269/Nakagawa-Recomp/pull/3041)
- **Cover art, achievements and Online play (Experimental).** These features ask for consent. Cover art uses
  a matched thumbnail catalog, RetroAchievements is for Casual Mode, and supported ad hoc actions use the
  selected relay when Online play is on. Candidate coverage across titles and network conditions is unmeasured.
  The [online features guide](ONLINE_FEATURES.md) explains what each option sends.
  [#2636](https://github.com/Jstar269/Nakagawa-Recomp/pull/2636),
  [#2936](https://github.com/Jstar269/Nakagawa-Recomp/pull/2936),
  [#2832](https://github.com/Jstar269/Nakagawa-Recomp/pull/2832),
  [#3385](https://github.com/Jstar269/Nakagawa-Recomp/pull/3385)

### Ace mode and enhancements

- **More timing package support (Experimental).** The package reader supports format version 2 for titles with
  other stock rates. The shipped 60 Hz declarations have new fixture coverage. The candidate still needs
  per-title runs to measure logic speed and frame delivery.
  [#3293](https://github.com/Jstar269/Nakagawa-Recomp/pull/3293),
  [#3496](https://github.com/Jstar269/Nakagawa-Recomp/pull/3496),
  [#3525](https://github.com/Jstar269/Nakagawa-Recomp/pull/3525)
- **Short Loads and speed notices (Experimental).** Enhanced and Ace can shorten eligible silent disc loads.
  Ace's speed readout counts serviced VBlanks, and notices are easier to read. The effect on load time and
  timing-sensitive gameplay across titles is unmeasured on this candidate.
  [#2620](https://github.com/Jstar269/Nakagawa-Recomp/pull/2620),
  [#2964](https://github.com/Jstar269/Nakagawa-Recomp/pull/2964),
  [#2965](https://github.com/Jstar269/Nakagawa-Recomp/pull/2965)
- **Graphics options.** The player passes a selected 32-bit depth setting to Enhanced and Ace launches and
  shows when a graphics option cannot start. Per-title image and performance effects remain Experimental
  pending candidate measurements.
  [#3371](https://github.com/Jstar269/Nakagawa-Recomp/pull/3371),
  [#3019](https://github.com/Jstar269/Nakagawa-Recomp/pull/3019)

### Hot Shots Tennis and other games

- **Hot Shots Tennis.** The game now runs its own allocator and memory copy and fill routines. Setup accepts
  archive entries whose names differ only by case when their contents are identical. The candidate's setup
  through exhibition rally and paced Ace results are pending.
  [#2956](https://github.com/Jstar269/Nakagawa-Recomp/pull/2956),
  [#2959](https://github.com/Jstar269/Nakagawa-Recomp/pull/2959),
  [#3265](https://github.com/Jstar269/Nakagawa-Recomp/pull/3265)
- **LittleBigPlanet (Experimental).** The earlier release recorded the start of the first tutorial on disc
  version 2.00. This candidate has yet to repeat that route or measure the pacing of its 2.00 Ace package.
  Later gameplay, cross-revision save use and game-specific timing remain unqualified.
  [v0.0.3 notes](RELEASE_NOTES_v0.0.3.md)
- **Star Wars Battlefront: Elite Squadron (Experimental).** Stall reports identify running threads and package
  records identify the runtime source commit. Candidate gameplay, shadows and frame pacing await comparison.
  [#2887](https://github.com/Jstar269/Nakagawa-Recomp/pull/2887),
  [#2889](https://github.com/Jstar269/Nakagawa-Recomp/pull/2889)
- **Graphics and movies.** Vulkan handles more stencil, blend and render-target cases on the GPU. MPEG feeds
  that stop short can reopen when data arrives.
  [#3292](https://github.com/Jstar269/Nakagawa-Recomp/pull/3292),
  [#3467](https://github.com/Jstar269/Nakagawa-Recomp/pull/3467),
  [#3597](https://github.com/Jstar269/Nakagawa-Recomp/pull/3597)

### Saves

- **Legacy saves.** Bring In lets you point at legacy title saves. Several save-list cases now handle read
  failures, cancellation and dates explicitly. Keep your existing data folder when updating and check your
  own title after copying saves.
  [#3097](https://github.com/Jstar269/Nakagawa-Recomp/pull/3097),
  [#3587](https://github.com/Jstar269/Nakagawa-Recomp/pull/3587),
  [#3568](https://github.com/Jstar269/Nakagawa-Recomp/pull/3568),
  [#3569](https://github.com/Jstar269/Nakagawa-Recomp/pull/3569)
- **Upgrade coverage.** Test fixtures now include library, settings and controller profiles written by the
  released v0.0.3 player. The frozen player will be checked against copies of these files.
  [#2973](https://github.com/Jstar269/Nakagawa-Recomp/pull/2973)

### Security and packaging

- **Disc and system software checks.** Disc imports verify more of the input, and staging refuses member
  names that the host would collapse together. The player opens eligible libraries from the game's own disc
  and refuses system software. See [encrypted executables](SETUP.md#encrypted-executables).
  [#2779](https://github.com/Jstar269/Nakagawa-Recomp/pull/2779),
  [#3245](https://github.com/Jstar269/Nakagawa-Recomp/pull/3245),
  [#3501](https://github.com/Jstar269/Nakagawa-Recomp/pull/3501),
  [#3570](https://github.com/Jstar269/Nakagawa-Recomp/pull/3570)
- **Bundled build tools.** Package notices can read the release's own prerequisite record when there is no
  pacman database. A CI route exercises a title build using the staged bundle's tools. The exact Windows ZIP
  still needs its clean-machine offline check.
  [#3457](https://github.com/Jstar269/Nakagawa-Recomp/pull/3457),
  [#3591](https://github.com/Jstar269/Nakagawa-Recomp/pull/3591)
- **Linux (Experimental).** Source builds gained relocatable player and demo paths. Build from source using
  the [Linux guide](LINUX_DEVELOPMENT.md). The desktop build and demo launch still need to be qualified on
  this candidate. The archive writer is available, and a release tarball still needs a complete staged
  runtime and an audited, tested archive.
  [#3141](https://github.com/Jstar269/Nakagawa-Recomp/pull/3141),
  [#3447](https://github.com/Jstar269/Nakagawa-Recomp/pull/3447)

## Public verification you can reproduce

The [release qualification guide](PREVIEW_RELEASE.md) lists the native tests, synthetic production smoke,
public archive audit and reproducibility checks. Synthetic fixtures exercise the tools and runtime without
requiring a retail game. The candidate's gate results will be recorded with the frozen commit.

## Checking your download

Use the archive and matching SHA-256 file from the release page. Compare the computed digest before you
extract the archive. On Windows, `Get-FileHash -Algorithm SHA256 <archive>` prints the digest. On Linux,
run `sha256sum -c <archive>.sha256` in the download folder. See the
[release guide](PREVIEW_RELEASE.md#release-asset-names) for the asset naming convention.

## Requirements when running the packaged player

See [Setup](SETUP.md) for the supported Windows system, Vulkan driver and tools needed to build a game.
See [Linux development](LINUX_DEVELOPMENT.md) for Linux requirements and the scope of that route. Retail
games require files from your own copy. You can try the Windows homebrew demos without supplying a game.

## Updating from v0.0.3

1. Close v0.0.3 and make a copy of your user-data folder. For a portable install, keep the data under
   the program folder with its portable marker.
2. Extract v0.0.4 into a new folder. Start it with the same per-user root or with a copy of your portable
   data in the new portable install. See [portable mode and data folders](SETUP.md#portable-mode-portabletxt).
3. Open the library and check your existing settings and saves before building again. If a package is
   stale or a selected timing package is refused, keep the original data and use the game card's build
   action with your own disc image.
4. If your v0.0.3 player offers the release page when you check for an update, use the download on that page.

## Known issues

- **Ace is Experimental.** The candidate's paced comparisons are pending. LittleBigPlanet's timing package
  is for disc version 2.00, and its earlier play evidence reaches the start of the first level.
- **Save states are Experimental.** Save-state work is tied to the recording and build. Use in-game saves
  for progress you want to carry between releases. [#3464](https://github.com/Jstar269/Nakagawa-Recomp/pull/3464),
  [#3455](https://github.com/Jstar269/Nakagawa-Recomp/pull/3455)
- **Compatibility varies by title.** Check the [compatibility table](COMPATIBILITY.md) for the route and limits
  of a reported result.

## How to report

Use the player's Copy Details action for a stop, then review the report for personal information before
sharing it. Include the player version, title, selected play mode and the steps that reproduce the problem.
Keep your discs, decrypted files, saves and raw captures private. See [reporting a problem](SETUP.md).

## Thanks

Thanks to the players who reported issues and the contributors who tested fixes and reviewed the changes.
