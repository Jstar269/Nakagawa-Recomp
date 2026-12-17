<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# Nakagawa Recomp v0.1.0 Release Notes

Status: CURRENT. These notes cover the first full release of Nakagawa Recomp. The
[release checklist](https://github.com/Jstar269/Nakagawa-Recomp/issues/2752) and
[evidence form](RELEASE_EVIDENCE_v0.1.0.md) track the checks on the frozen build.

## What's new since v0.0.4

Desktop games now share one Memory Stick. The player copies your old saves and keeps the originals.
You can [bring in a save from an older version](#your-saves-on-desktop) and see which copies it kept.
Queued builds can continue after the build tools finish downloading. The
[player stability policy](#player-stability-policy) explains what happens to your files when you update.

You supply your own games. To try the Windows player without a game, extract the ZIP, start
`bin\nakagawa_player.exe` and pick a demo under **Test this PC**.
[Your first game on Windows](FIRST_GAME.md) walks you through adding a disc and building a game.

Nakagawa works offline by default. Checking for updates, fetching missing build tools, cover art, cheats,
online play and RetroAchievements are opt-in. RetroAchievements supports Casual Mode (softcore) only.
[Network use](SETUP.md#network-use) lists the connections and when they happen.

## Updating from v0.0.4 or earlier

**Download v0.1.0 by hand**, including if you use v0.0.3. Earlier players lack the key needed to download
an update. Close the game and player, back up your data and extract the new ZIP into a new folder.
A normal Windows install finds your profile. If you use `portable.txt`, follow the
[portable update steps](FIRST_GAME.md#8-update-without-leaving-your-data-behind) before starting the new player.
Use **Rebuild all** for older packages. Keep the old folder and backup until you have checked your saves.

## Checking your download

Windows code signing is planned for v0.2.0. The v0.1.0 Windows program has no publisher signature, so
SmartScreen may say **Windows protected your PC**. Leave protection on. If your antivirus reports a
detection, stop and report it. If a check below fails, do not run the file.

1. Get `nakagawa-recomp-0.1.0-windows-x64.zip` and its `.sha256` file from the
   [v0.1.0 release page](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.1.0).
   In PowerShell in the download folder, run the following command. Compare the result with the first
   value in the checksum file before extracting the ZIP.

   ```powershell
   (Get-FileHash -LiteralPath .\nakagawa-recomp-0.1.0-windows-x64.zip -Algorithm SHA256).Hash.ToLower()
   ```

2. In PowerShell in the extracted folder, check every listed file. Look for **PASS**.

   ```powershell
   & {
       $ErrorActionPreference = 'Stop'
       $Lines = @(Get-Content -LiteralPath .\SHA256SUMS.txt -Encoding UTF8)
       if (!$Lines.Count) { throw 'Empty file list' }
       foreach ($Line in $Lines) {
           $Hash, $Name = $Line -split '  ', 2
           if (!$Name -or $Hash -notmatch '^[0-9a-f]{64}$') { throw 'Invalid file list' }
           if ((Get-FileHash -LiteralPath $Name -Algorithm SHA256).Hash -ne $Hash) { throw "Mismatch in $Name" }
       }
       'PASS'
   }
   ```

3. To check the build record, sign in with the [GitHub CLI](https://cli.github.com/) and replace the
   placeholder below with the full commit from the release page. Run this from the same folder.
   It checks the player and the other files in `bin`. Look for **PASS** at the end.

   ```powershell
   & {
       $ErrorActionPreference = 'Stop'
       $Commit = '<40-character release commit>'
       if ($Commit -notmatch '^[0-9a-f]{40}$') { throw 'Enter the release commit' }
       $Files = @(Get-ChildItem -LiteralPath .\bin -Recurse -File -Force)
       if (!$Files.Count) { throw 'Empty bin folder' }
       foreach ($File in $Files) {
           gh attestation verify $File.FullName --repo Jstar269/Nakagawa-Recomp `
               --signer-workflow Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml `
               --source-ref refs/heads/main --source-digest $Commit
           if ($LASTEXITCODE) { throw "Build check failed for $File" }
       }
       'PASS'
   }
   ```

## What works and known limits

The [compatibility table](COMPATIBILITY.md#title-compatibility) records earlier play tests.
The [performance baselines](COMPATIBILITY.md#release-performance-baselines) use timed sections of play on a PC.
These figures describe those runs only.

### Hot Shots Tennis: Get a Grip (UCUS-98701)

**Playable.** Earlier tests covered full matches and Story Mode. Sound effects can drop out while the game
loads. Ace targets 60 game updates a second and remains Experimental pending the timing checks.

**Frame rate.** 30 FPS in a match on a quiet PC (Ryzen 9 5900X, RTX 3080, Windows 11), Authentic, from the first
serve through three points: 99.5 % of frames on time. The few longer pauses come from the game itself, at the
start of a match and at scene changes ([#1296](https://github.com/Jstar269/Nakagawa-Recomp/issues/1296)).

**Sound during loading.** Not yet gap-free: one 32 ms gap in the load from a match back to the menus on that PC,
none during boot, menu loads or match loads ([#1296](https://github.com/Jstar269/Nakagawa-Recomp/issues/1296)).

**Ace.** 60 FPS in a match on a quiet PC: the title, menus and matches run at 60 game updates a second, with
99.3 % of match frames on time. Ace stays Experimental until the timing of game events at 60 is checked
([#1732](https://github.com/Jstar269/Nakagawa-Recomp/issues/1732)).

**Pending measurement (fill before the freeze lands):** Give the v0.1.0 font comparison with the PPSSPP software renderer, labelled "PPSSPP-derived, not PSP-measured" (#1300).

**Pending measurement (fill before the freeze lands):** Count remaining title-specific code in the frozen source and confirm the patch count on the v0.1.0 game run (#363).

### LittleBigPlanet (UCUS-98744)

**Experimental.** Disc 2.00 reached the start of the first tutorial in an earlier test. Disc 1.00 stays on
the loading screen with a save from 2.00. Whether a PSP behaves the same way is unknown.

**Pending measurement (fill before the freeze lands):** Record the v0.1.0 disc 2.00 launcher run's rating, furthest point, frame rate and actual `COMPAT_PATCH_REPORT: fired` count (#1892).

## Android ARM64 (Experimental)

Android support is rough around the edges. The APK includes only the launcher, with no games or demos.
You need an ARM64 device with Android 10 or later and Vulkan 1.1. To try a PSP game you own, build it on a PC
with the Android Native Development Kit (NDK).

1. Install the signed ARM64 APK from this release's assets if it is available. Check its SHA-256 against
   the adjacent checksum first. Do not uninstall an existing copy to get around an update error.
   A newer APK with the same app ID and signing certificate keeps your saves and local backups when installed as
   an update. An APK signed with a different key cannot update that installation. Keep the old app and its data
   if Android refuses the update.
2. On your PC, add your disc image to Nakagawa. On the game's page in the desktop version for this release, choose
   **Build for Android (Experimental)** if it is offered. Choose **Choose APK**, pick the same APK you installed on
   your phone, then select **Build** or **Build again**, whichever is shown.
3. Follow the transfer instructions on the PC to copy both exported folders to your phone.
4. Add the same disc image on your phone and open the game's page. Once the package check finishes, choose
   **IMPORT AND PLAY** if offered. An already installed, ready package shows **PLAY** instead.

With a debug build of the app, four retail games have started from unchanged PC exports on one phone (a Pixel 11
Pro Fold) and reached their first screens. None of the four was played beyond those screens in this test, so
gameplay from an unchanged PC export remains unverified. The one title screen measured ran at about 12 frames per
second ([#4578](https://github.com/Jstar269/Nakagawa-Recomp/issues/4578)); gameplay speed remains unmeasured in
these four tests.

The Experimental Android game runtime adds an on-screen pad with matching touch zones. The pad is hidden while
the runtime recognizes a game controller. This does not add games to the launcher APK.

In the Experimental Android app, if the save-folder picker can't open, choose **Back** and try **Add a save**
again. The **Saves** page does not offer a desktop save-folder button.

In the Experimental Android app, **Saves > Add a save** can ask Android's folder picker for one save folder.
Choose the folder that contains the save's PARAM.SFO, not the whole SAVEDATA folder.
Local backups stay inside the app: there is no in-app export to a PC. The
[Android handheld walkthrough](ANDROID_DEVELOPMENT.md#play-on-an-android-handheld-experimental) covers the two
transfer folders, controller and touch controls, how to quit, and what to keep before changing installs.

## Linux x64 archive (Experimental)

1. If the release includes `nakagawa-recomp-0.1.0-linux-x64.tar.gz`, check it against its `.sha256`.
   Extract it to a new folder on a Linux filesystem. In a desktop session, run `bin/nakagawa_player`
   from that folder. Use the player archive, not GitHub's source archive or a workflow bundle.
2. This route needs x86_64 Linux, glibc 2.39 or newer and a working Vulkan 1.1-capable driver and loader.
   The archive includes SDL3 and SDL3_ttf. To build a game, you also need the host's CPython 3.14 or 3.15,
   GCC and Make; the player does not download them on Linux. See the
   [Linux player notes](LINUX_DEVELOPMENT.md#the-player-on-linux).
3. Add your own disc, choose **BUILD PACKAGE**, then **PLAY** when the package is ready. If the game opens
   behind the launcher, switch to the game window in your desktop session. If the controller sends
   **Guide** to the game, it opens the pause menu; the Android on-screen game pad is not available on Linux.
   Save in the game before quitting to the library. For existing saves, keep a separate copy first and see
   [where your data lives](SETUP.md#switching-to-the-new-data-folder).

A Linux x64 archive does not cover ARM Linux or establish that any specific handheld can play a game.

## Your saves on desktop

On desktop, games run from a built package share one Memory Stick by default. The first such launch copies old
per-game saves to `saves/Memory Stick` and leaves the originals in place. Standard saves go in `PSP/SAVEDATA` there.
When old folders contain different versions of the same save, the library summarizes which versions stayed
active and which were kept. It names up to three conflicts and shows a count for the rest if there is room.
The game's Saves page lists its kept copies.
**Cancel** stops the launch and returns to the library. The next launch using the same shared Memory Stick
can resume from a verified checkpoint or plan the copy again if the old saves changed. If you need the old
saves, choose **Back to library** on the error card instead of starting without them.
If you choose **Start without these saves**, Nakagawa retries the copy and keeps the originals in place.
It tries to skip the listed folders, but a folder that becomes readable or no longer blocks the copy can
still be copied.

**Before going back to v0.0.4 or earlier**, close both players and back up your entire `saves` folder.
The older player normally reads its per-game folders; it will not pick up new progress from the shared stick.
Use a [separate copy of the older profile](SETUP.md#your-saves-the-shared-memory-stick) and check **About**
before opening the game. To try a newer standard save there, close both players again. Copy only the complete
save folders you can identify as belonging to that game into the rollback copy. Keep any same-named
destination separately before copying into the vacant name; do not merge the contents. Keep both backups
and load a known checkpoint before saving.

If the older per-game folder still belongs to the profile in use in v0.1.0, stop the game and check its **Saves** page.
Choose **Bring in** for the older save if offered, and read the confirmation. If you instead played in a separate
profile, keep that copy; this button does not look in another profile. If the shared stick already has a
different version of that same save, a successful import keeps the active version and puts the offered
version in `Kept copies`.
If the option isn't offered, keep the old folder and your backup.

Android still uses per-game folders. A custom `SR_MEMSTICK` skips the move. See
[Your saves and the shared Memory Stick](SETUP.md#your-saves-the-shared-memory-stick) for folder locations
and recovery steps ([#2744](https://github.com/Jstar269/Nakagawa-Recomp/issues/2744)).

If the first copy stops, the player gives more specific advice for common causes, such as not enough space or
a save record it can't read. If a folder list is too long for the card, **Copy details** includes the list.

On Windows, the usual profile is shared between versions even if you extract the new ZIP into a separate program
folder. A portable copy has its own data folder; follow the [portable update steps](FIRST_GAME.md#8-update-without-leaving-your-data-behind).

- After removing a game with its saves, the library leaves out the shared and unclaimed save counts if both
  are zero.
- If a path is too long for the first save copy, the player names that problem and points to the recovery steps.
  **Start without these saves**, when offered, tries to leave those folders out of the copy and keeps the originals.
- On Windows, a game can now rename a save file it is still using. If the new name belongs to a file the game
  also has open, the rename is refused and both files stay as they were.
- If a save problem stops your first game from starting, the first-game guide explains what to do: choose
  **Copy details** while the error card is open, then choose **Back to library**, and keep your original save
  folders and your backup.
- When the game refuses an encrypted PSP save, its log explains why. Nakagawa does not convert or change the save.

## Setup and building

- If build tools are downloading, **Remove build tools** tells you to wait or cancel the download. If a package
  is building instead, wait for the build to finish.
- A queued game build continues in the background after the tools install. If the build tools download fails
  while games are queued, choose **Retry download** on the **Build tools could not be installed** card and agree
  to the download again; the queued builds then continue in the background.
- If a queued build would open a start-error card while the setup wizard is open, the queue pauses, setup stays on
  screen, and the error appears when you return to the library.

## Launching and troubleshooting

- For recognized network stops reported by older game packages, the error card and its known-issue link name the
  same issue. This doesn't add online play.

## Controls and graphics

- Controller settings can name an Xbox Elite Series 2 when SDL doesn't provide a specific name and the
  controller reports matching IDs.
- If the runtime reports an FSR 1 refusal with a reason the player doesn't recognize, graphics settings show a
  generic refusal notice while the affected FSR 1 preset remains selected. The refusal does not change your
  selection.

## Player stability policy

The [player stability policy](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions)
sets out what users and later releases can rely on
([#2745](https://github.com/Jstar269/Nakagawa-Recomp/issues/2745)):

- **Shortcuts and scripts.** Stable user-facing flags, including `--launch-title` and `--user-data-root`, and the
  listed user-facing environment variables keep their meaning through at least one published release of notice
  before removal or repurposing. The release notes announce the change and name its replacement.
- **User files.** The policy lists each format's version, migration, refusal and backup rules for settings,
  library entries, controls, PSP system settings, saves, manifests, enhancement declarations, built game packages,
  cheats and texture packs. The previous supported format remains readable through a removal notice release,
  including its existing migration on read.
- **Release files.** A change to the release asset naming convention also gets at least one published release of
  notice; that release keeps the existing convention for its own version. Published assets remain immutable.
  The policy also documents user-data locations, version tags and update signing.
- **Developer controls.** QA, capture, hidden and test flags have explicit classes. They may change without the
  notice period for stable user-facing options; the policy separately identifies developer-only variables.
- **Save states.** Save states are bound to the exact build that wrote them and are not a stable format. They are
  not offered by the v0.1.0 player, and the policy does not promise to carry them across a rebuild or update.

The policy's classes and notice period were adopted in
[#3056](https://github.com/Jstar269/Nakagawa-Recomp/pull/3056). This entry records that policy without changing it.
