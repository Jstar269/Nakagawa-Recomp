<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# Nakagawa Recomp v0.1.0 Release Notes

Status: DRAFT. v0.1.0 is not released. This draft records the player stability policy; the full change list and
release qualification are tracked in [#2752](https://github.com/Jstar269/Nakagawa-Recomp/issues/2752).
For the published release, see the [v0.0.4 release notes](RELEASE_NOTES_v0.0.4.md).
The evidence the release must publish has its own unfilled form, the [v0.1.0 release evidence](RELEASE_EVIDENCE_v0.1.0.md).

## Checking your download

These steps are for the Windows ZIP, `nakagawa-recomp-0.1.0-windows-x64.zip`.

v0.1.0 is not code-signed, so the first time you run `nakagawa_player.exe`, Windows SmartScreen may say
"Windows protected your PC", because the file has no publisher signature. That warning is about the missing
signature, not about anything found in the file. Don't turn SmartScreen or your antivirus off. Instead, before you
choose **More info** and then **Run anyway**, check that the download is the one this project built:

1. From the release page, also download `nakagawa-recomp-0.1.0-windows-x64.zip.sha256`, published next to the
   ZIP, into the same folder. Before you extract the ZIP, open PowerShell in that folder and run this. It prints
   `True` when the ZIP's SHA-256 matches the published one:

   ```powershell
   $Expected = (Get-Content .\nakagawa-recomp-0.1.0-windows-x64.zip.sha256 -Raw).Split(' ')[0]
   (Get-FileHash .\nakagawa-recomp-0.1.0-windows-x64.zip -Algorithm SHA256).Hash -eq $Expected
   ```

2. After extracting, open PowerShell in the extracted folder (the one with `bin\` in it).
   `SHA256SUMS.txt` there lists the SHA-256 of every file in the package. This checks each one and prints any
   file that does not match, then the number of mismatches, which should be 0:

   ```powershell
   $Bad = 0
   Get-Content .\SHA256SUMS.txt | ForEach-Object {
       $Hash, $Name = $_ -split '  ', 2
       if ((Get-FileHash -LiteralPath $Name -Algorithm SHA256).Hash.ToLower() -ne $Hash) { $Name; $Bad++ }
   }
   "Mismatches: $Bad"
   ```

3. With the [GitHub CLI](https://cli.github.com/), check that each file under `bin\` was built by this
   repository's release workflow. Each file carries a signed build attestation. The GitHub CLI needs you to sign
   in once first (`gh auth login`). Set `$Commit` to the full 40-character commit the release page names, then
   check every file under `bin\`:

   ```powershell
   $Commit = '<the 40-character commit from the release page>'
   Get-ChildItem .\bin -Recurse -File | ForEach-Object {
       gh attestation verify $_.FullName --repo Jstar269/Nakagawa-Recomp `
           --signer-workflow Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml `
           --source-ref refs/heads/main --source-digest $Commit
   }
   ```

If any check fails, don't run the file. Report it privately, as [`SECURITY.md`](../SECURITY.md#report-a-vulnerability)
describes.

These steps have no signature check for the checksum file: the repository does not hold the project's
update-signing public keys yet, so there is no key to check a `.minisig` against
([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md#the-public-keys-in-the-build)).

## Android ARM64 (Experimental)

The APK includes only the launcher, with no games or demos. You need an ARM64 device with Android 10 or later
and Vulkan 1.1. To try a PSP game you own, build it on a PC with the Android Native Development Kit (NDK).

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

Playing a retail game from an unchanged PC export has yet to be verified on a physical Android device.

The Experimental Android game runtime adds an on-screen pad with matching touch zones. The pad is hidden while
the runtime recognizes a game controller. This does not add games to the launcher APK.

In the Experimental Android app, if the save-folder picker can't open, choose **Back** and try **Add a save**
again. The **Saves** page does not offer a desktop save-folder button.

In the Experimental Android app, **Saves > Add a save** can ask Android's folder picker for one save folder.
Choose the folder that contains the save's PARAM.SFO, not the whole SAVEDATA folder.
Local backups stay inside the app: there is no in-app export to a PC. The
[Android handheld walkthrough](ANDROID_DEVELOPMENT.md#play-on-an-android-handheld-experimental) covers the two
transfer folders, controller and touch controls, how to quit, and what to keep before changing installs.

## Linux x64 archive (if published)

1. If the release includes `nakagawa-recomp-<version>-linux-x64.tar.gz`, check it against its `.sha256`.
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
