<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# Nakagawa Recomp v0.1.0 Release Notes

Status: DRAFT. v0.1.0 is not released. This draft records the player stability policy; the full change list and
release qualification are tracked in [#2752](https://github.com/Jstar269/Nakagawa-Recomp/issues/2752).
For the published release, see the [v0.0.4 release notes](RELEASE_NOTES_v0.0.4.md).
The evidence the release must publish has its own unfilled form, the [v0.1.0 release evidence](RELEASE_EVIDENCE_v0.1.0.md).

## Android ARM64 (Experimental)

The APK includes only the launcher, with no games or demos. You need an ARM64 device with Android 10 or later
and Vulkan 1.1. To try a PSP game you own, build it on a PC with the Android Native Development Kit (NDK).

1. Install the APK on your phone and open Nakagawa.
2. On your PC, add your disc image to Nakagawa. On the game's page in the desktop version for this release, choose
   **Build for Android (Experimental)** if it is offered. Choose **Choose APK**, pick the same APK you installed on
   your phone, then select **Build** or **Build again**, whichever is shown.
3. Follow the transfer instructions on the PC to copy both exported folders to your phone.
4. Add the same disc image on your phone and open the game's page. Once the package check finishes, choose
   **Import and play** if offered. An already installed, ready package shows **Play** instead.

Playing a retail game from an unchanged PC export has yet to be verified on a physical Android device.

The Experimental Android game runtime adds an on-screen pad with matching touch zones. The pad is hidden while
the runtime recognizes a game controller. This does not add games to the launcher APK.

In the Experimental Android app, if the save-folder picker can't open, choose **Back** and try **Add a save**
again. The **Saves** page does not offer a desktop save-folder button.

In the Experimental Android app, **Saves > Add a save** can ask Android's folder picker for one save folder.
Choose the folder that contains the save's PARAM.SFO, not the whole SAVEDATA folder.

## Your saves on desktop

On desktop, games run from a built package share one Memory Stick by default. The first such launch copies old
per-game saves to `saves/Memory Stick` and leaves the originals in place. Standard saves go in `PSP/SAVEDATA` there.
When the first copy finds different versions of the same save, one is active and the other goes into
`saves/Kept copies`; the library shows a summary. Cancel pauses the copy. The next launch that uses the shared
Memory Stick can resume it. If the player offers **Start without these saves**, choosing it retries the copy and
keeps the originals in place. It tries to leave out the listed folders, but a folder that becomes readable or no
longer blocks the copy can still be copied.

**Before going back to v0.0.4 or earlier**, close Nakagawa and back up your entire `saves` folder. The older
player reads the old per-game folders, so it won't see progress made on the shared stick. To use a newer standard
save in v0.0.4, close both players and copy only the whole save folders you can identify as belonging to that game
from `saves/Memory Stick/PSP/SAVEDATA` into that player's `saves/<DISC_ID>/PSP/SAVEDATA`. If a folder of the same
name is already there, move it to a separate place and keep it, then copy the newer folder into the now-vacant
name; do not merge the contents. Keep both backups and load a checkpoint you recognize before saving new progress.

If you saved progress in the older player, stop the game and check its **Saves** page after returning to v0.1.0.
Choose **Bring in** for the older save if the player offers it, and read the confirmation. If a different version
of that save is active on the shared stick, it stays active and the imported one goes into `Kept copies`.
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
- When the game refuses an encrypted PSP save, its log explains why. Nakagawa does not convert or change the save.

## Setup and building

- If build tools are downloading, **Remove build tools** tells you to wait or cancel the download. If a package
  is building instead, wait for the build to finish.
- After the build tools install, **Rebuild all** continues in the background instead of opening a standalone
  build screen.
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
