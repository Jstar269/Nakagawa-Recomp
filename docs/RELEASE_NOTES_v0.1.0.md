<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# Nakagawa Recomp v0.1.0 Release Notes

Status: DRAFT. v0.1.0 is not released. This draft records the player stability policy and the Linux archive's
status; the full change list and release qualification are tracked in [#2752](https://github.com/Jstar269/Nakagawa-Recomp/issues/2752).
For the published release, see the [v0.0.4 release notes](RELEASE_NOTES_v0.0.4.md).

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

## Linux

If this release carries `nakagawa-recomp-0.1.0-linux-x64.tar.gz`, that archive is **Experimental**
([#306](https://github.com/Jstar269/Nakagawa-Recomp/issues/306)):

- **Tested.** The trusted provenance attestation workflow builds the player on Ubuntu 24.04 (glibc 2.39 or newer
  is needed) and starts the bundle on a runner with no system SDL3, with offscreen and dummy drivers. One title has
  been imported, built and run through its scripted route from the archive on Ubuntu 24.04 without a display
  ([the run](https://github.com/Jstar269/Nakagawa-Recomp/issues/306#issuecomment-7543291576)).
- **Untested.** A real window and GPU presentation, sound heard by ear, controllers, and the Steam Deck. Nobody has
  reported them yet; the checklist in [Linux x64 archive](SETUP.md#linux-x64-archive-experimental) says what to try.
- **Different from Windows.** There is no installer and no in-app update: **Check for updates** shows the release
  page, and you unpack the new archive yourself. A game is built with your system's compiler, Make, CPython and
  Vulkan files; no build tools are downloaded.
