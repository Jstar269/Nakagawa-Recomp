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
2. On your PC, add your disc image to Nakagawa. On the game's page, choose **Build for Android (Experimental)**.
   Select **Choose APK**, pick the same APK you installed on your phone, then select **Build**.
3. Follow the transfer instructions on the PC to copy both exported folders to your phone.
4. Add the same disc image on your phone, open the game's page and choose **Import and play**.

Playing a retail game from an unchanged PC export has yet to be verified on a physical Android device.

Saves stay inside the app, so uninstalling it or clearing its data erases them. Before that, use **Copy saves out**
on the game's **Saves** page: it copies the game's current save data and backup ZIPs to a folder you pick,
reads each copied file back to check that it matches, and leaves the originals in the app (Experimental,
not yet tried on a device). An interrupted attempt can leave a folder behind. On another Android install,
add the same game, choose **Saves > Add a save**, and pick the exported folder that contains `PARAM.SFO`.
**Add a save** does not open ZIP files. Keep the app and its data until the Saves page confirms the copy,
and check that a save loads in the new install before clearing anything.

## Your saves on desktop

Built games now share one Memory Stick by default. The first time you launch a built game, Nakagawa copies
the contents of the old per-game Memory Sticks to `saves/Memory Stick` and leaves the originals in place.
Standard saves go in `PSP/SAVEDATA` there. If two folders hold different versions of the same save,
the library tells you which one is active. The other goes into
`saves/Kept copies`. If you cancel the copy, the next launch resumes it.

**Before going back to v0.0.4 or earlier**, close Nakagawa and back up your entire `saves` folder. The older
player reads the old per-game folders, so it won't see progress made on the shared stick. To keep playing
from a newer standard save, copy just that game's folders from `saves/Memory Stick/PSP/SAVEDATA` into
`saves/<DISC_ID>/PSP/SAVEDATA` for that game. Keep a separate copy of any folder with the same name before
replacing it.

If you saved progress in the older player, use **Bring in** on the game's **Saves** page when you return to
v0.1.0. If the two versions differ, the shared save stays active and the imported one goes into `Kept copies`.

Android still uses per-game folders. A custom `SR_MEMSTICK` skips the move. See
[Your saves and the shared Memory Stick](SETUP.md#your-saves-the-shared-memory-stick) for folder locations
and recovery steps ([#2744](https://github.com/Jstar269/Nakagawa-Recomp/issues/2744)).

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
