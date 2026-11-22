# Withdrawing a release

Status: CURRENT. The procedure for a release that has been published and then turns out to be harmful: who
decides, what happens to the release page and its assets, what users are told, and what the player and catalogue
launchers do. It is written from `src/player/update_check.h`, `src/core/nk_user_data_schema.h`, section 7 of
[`RUNTIME_PACKAGING_ARCHITECTURE.md`](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions),
[`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md), [`RELEASE_SIGNING.md`](RELEASE_SIGNING.md), [`SECURITY.md`](../SECURITY.md)
and [`SETUP.md`](SETUP.md). Tracking issue:
[#2746](https://github.com/Jstar269/nakagawa-recomp/issues/2746).

Only the maintainer withdraws a release, edits a GitHub Release or creates a tag (`AGENTS.md` section 3); a
maintainer's agent needs explicit authorization in the current turn. A contributor's agent may draft this page,
the withdrawal notice and the documentation changes; it never performs the release-page, tag or advisory
actions. This page does not itself create, move or delete anything.

## When a release is withdrawn

A release is withdrawn when leaving it on offer is worse than taking it off. The maintainer decides, using the
harms a download would cause:

- it loses or corrupts user data;
- it will not start for many users;
- it has a security problem;
- the published files do not match the release's own signed checksum or build attestations.

A bug with a workaround and a narrow scope is normally fixed in the next release and named in its notes; that is
not a withdrawal. A release is not withdrawn for a bad review, a missing feature, or a title that does not run.

Record the decision before changing the release page: the version, the date, the reason in plain words, whether
the release is drafted or deleted, and the fixed version (or that there is none yet). For a security problem the
record starts in the private advisory ([`SECURITY.md`](../SECURITY.md#how-reports-are-handled)); otherwise it is
the public issue or discussion below.

## What is never done

These rules hold after publication and are what make the release checks trustworthy:

- **An asset is never replaced or edited.** A changed file is a new version. A catalogue launcher that recorded
  a checksum would otherwise serve a file whose bytes no longer match its record
  ([Release asset names](PREVIEW_RELEASE.md#release-asset-names)).
- **The checksum file and its signature are never edited.** The `.minisig` covers the exact bytes of
  `<zip>.sha256` (`RELEASE_SIGNING.md`).
- **The version number is never reused, and the tag stays.** A tag identifies the exact commit that was
  released, even when the build is withdrawn. Nothing here moves, deletes or re-points a tag.
- **A withdrawn release is never published again.** A draft stays a draft; it is not "fixed" by re-uploading.
- **Marking it a pre-release is not a withdrawal.** The player's release reader counts pre-releases
  (`src/player/update_check.h`, `nk_update_parse_releases`), so players are still offered one. Use a draft or
  deletion.

## Take it off offer on GitHub

The maintainer does one of these; both take the release out of the update check:

- **Draft it.** The release page and its assets stop being public (only users with push access see a draft), and
  `nk_update_parse_releases` skips drafts. Drafting keeps the release notes and the exact assets for the record
  and for an advisory. This page recommends drafting while a fix is prepared; the choice between the two is the
  maintainer's.
- **Delete it.** This removes the release page and the assets attached to it. The tag stays: delete the release
  without its tag (`gh release delete <tag>`, without `--cleanup-tag`). Deletion is for when the assets
  themselves must stop being downloadable, or after the record has been kept elsewhere.

Either way, the assets that were published keep their bytes; if copies are kept, keep them outside the repository
with the release records.

After the step, the release list GitHub returns to the player has the previous release as its newest version if
there is one, or the fix once it is published. A player older than the withdrawn version is then not offered it;
it is offered the fix when the fix exists. A player on the withdrawn version is never offered an older version,
because the check only offers a version newer than the running one.

## The fix is a new version

A fix is a new patch release, built, signed and checked like any other release; it is never a rebuild of the
withdrawn one. `0.1.0` becomes `0.1.1`; a withdrawn `0.1.0-rc.1` is replaced by a higher version such as
`0.1.0-rc.2` or `0.1.0`.

1. Fix the cause on `main`, with a regression test that fails before the fix and passes after (`AGENTS.md`
   section 6).
2. Qualify the new version through [`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md): the exact commit, attestation,
   package, SBOM and the release gates. The release notes file for the new version goes in `docs/`.
3. Sign the new checksum file and attach the `.sha256` and `.sha256.minisig` as `RELEASE_SIGNING.md` describes.
   A leaked signing key is its own case: replace the key as that page says and publish a security advisory naming
   the leaked key ID.
4. Say in the new release notes, and in the first line of its GitHub release body, that it fixes the withdrawn
   version. The update check keeps only the newest release's notes (`NkUpdateRelease.notes`, shortened by
   `nk_update_short_notes`), so that first line is what it has.
5. Publish the advisory with the fix when the problem was a security one, following
   [`SECURITY.md`](../SECURITY.md#how-reports-are-handled). Do not open a public issue with the details first.

## What users are told, and where

- **The withdrawn version's release notes file** in `docs/` gets a notice at the top: withdrawn on the date, the
  reason in plain words, and either the fixed version or "no fixed release yet; do not install this build". The
  rest of the file stays as released. Change its own `Status:` line and its row in
  [`docs/README.md`](README.md#document-status-taxonomy) to HISTORICAL as part of the same change.
- **Every maintained page that presents a current release**: `README.md` (the Download line and the "Try it"
  line), `docs/STATUS.md`, `SECURITY.md` (supported versions), `ACCESSIBILITY.md`, `docs/index.html`, this
  `docs/PREVIEW_RELEASE.md`'s "Release version" section, and [`docs/README.md`](README.md) where it names the current
  release notes.
  `docs/COMPATIBILITY.md` names no current release today; check it when a line does.
  Find them by search rather than from memory, because the version appears in past records too:

  ```bash
  git grep -n -F 'v0.1.0' -- ':!docs/archive'
  git grep -n -E 'current release|latest release' -- ':!docs/archive'
  ```

  A hit that records a past fact stays; a hit that presents the withdrawn version as the one to download
  changes. If there is no fixed release yet, point at the previous release only if the maintainer judges it safe,
  and say a fix is coming; never leave a download link to the withdrawn build.
- **A public issue or discussion** named after the version and the problem, linking the notes and saying what to
  do now. For a security problem the advisory is the public record after disclosure, not an issue with exploit
  details.
- **The fix's release notes**, and its GitHub release body, name the withdrawn version and what changed.
- **Catalogue launchers** are told separately, as below.

The project can stop offering a bad download and explain it; it cannot recall a copy already on someone's disk.

## What a user on the withdrawn version does

1. Stop using it for new builds and installs. The fixed release is the supported build; until it exists, the
   previous release is the fallback if the maintainer named one.
2. Replace it. A downloaded ZIP installs beside the running version; it never replaces that version and never
   touches the per-user data folders (`src/player/update_check.h`). Starting the new folder is the update.

### Go back to the earlier folder

Install and update are side by side
([Upgrade and uninstall rules](RUNTIME_PACKAGING_ARCHITECTURE.md#upgrade-and-uninstall-rules)): the earlier
release's folder is still where it was if it has not been deleted, and the player keeps its library, saves and
settings outside both folders. Close the withdrawn player and start the earlier folder's `bin/nakagawa_player.exe`. The withdrawn
folder can then be deleted; that removes its install image only, never a game or save.

A copy the Windows installer put in place is the exception: it has no earlier folder, because Setup upgrades the
same folder. Run its uninstaller (it removes what Setup installed and keeps the per-user folders unless its
delete box is ticked) and install the fixed release; use the previous release's ZIP if there is no fix yet. An
in-place downgrade is not a tested route.

### If the withdrawn version changed a user-file format

An older player refuses a file written by a newer one (`NK_ERROR_NEWER_SCHEMA`), leaves the file and does not
overwrite it. The newer player kept the original of every file it migrated as
`<file>.v<version>.bak`, and an over-size file as `<file>.unreadable.bak`, before writing
(`src/core/nk_user_data_schema.h`; the full table is
[Per-user data formats and versions](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions)).

| File | Versions in use | To go back |
| --- | --- | --- |
| `settings.json` | 1 (before v0.0.1), 2 (v0.0.1 and later) | restore `settings.json.v1.bak` if the withdrawn player migrated it |
| `input_profile.json` | 1 to 6; `.v1.bak` to `.v5.bak` | restore the matching `input_profile.json.v<version>.bak` |
| `library.json` | 1 only | nothing to restore; a newer file is refused by name |
| `registry/system.json` | 1 only | a newer file is ignored and moved to `system.json.corrupt`; the game sees modeled defaults |
| built packages | package schema and ABI epochs, not user data | the card says INCOMPATIBLE and offers REBUILD PACKAGE |
| `fonts/v2/` | folder layout 2 | stays; a later layout gets its own folder |
| saves | the PSP's Memory Stick layout | unaffected by a player version |

To restore one file:

1. Close every Nakagawa window and tool.
2. Rename the newer file aside (`settings.json.newer`, or move it to a backup folder). Keep it; do not delete it.
3. Rename `<file>.v<version>.bak` to the file's own name.
4. Start the earlier player.
5. To move forward again later, close the player and put the newer file back the same way.

The paths are the per-user folders [`SETUP.md`](SETUP.md#install-update-and-uninstall-windows) lists:
`%LOCALAPPDATA%\Nakagawa\config` and `...\data` on Windows, the XDG folders on Linux, and
`~/Library/Application Support/Nakagawa` on macOS.

## What the player's update check does

From `src/player/update_check.h`:

- It reads the newest ten releases from
  `https://api.github.com/repos/Jstar269/nakagawa-recomp/releases?per_page=10`. `nk_update_parse_releases` skips
  drafts and tags that are not versions, and counts pre-releases. A withdrawn release is therefore gone from the
  check once it is a draft or deleted, and still counted if it is only a pre-release.
- It only offers a version newer than the running one (`NkUpdateCheckResult.newer`). There is no downgrade: a
  player on the withdrawn version is never offered the previous release.
- It has no "withdrawn" signal. Nothing tells a player on the withdrawn version that its build was withdrawn; it
  sees the fix when the fix is the newest release, and the public notice is what tells its user before then. A
  signed withdrawn-versions list, or a notice inside the player, would be a separate decision and its own issue.
- A build with a signing key downloads the fix only after the release's signed checksum verifies; a build with no
  key, as v0.0.1 to v0.0.3 are, offers only the release page (`RELEASE_SIGNING.md`).
- Install unpacks the verified ZIP into a new folder and checks the files the release's `SHA256SUMS.txt` lists;
  it never replaces the running version and never touches the per-user data folders.

## Catalogue launchers that pin checksums

A catalogue launcher picks a download by file name, skips checksum, signature, source and debug files, and
refuses a file whose checksum changed after it first recorded it
([Release asset names](PREVIEW_RELEASE.md#release-asset-names)). Quiver Launcher is the one the contract names;
its ranking of an installer beside a ZIP has not been verified against a running launcher, which is why a release
with both files is checked in it before publication.

For a withdrawal:

- Do not upload replacement bytes under the old name, and do not change the old `.sha256` or `.minisig`. The
  recorded checksum stays true for the bytes it was recorded for.
- Drafting or deleting removes the name from the release list, so a launcher that re-reads GitHub cannot fetch or
  verify it again. A launcher that already cached the file or recorded the pin may still offer its copy; the
  project cannot change that from here.
- Once the fix exists, ask the catalogue's maintainers to drop the withdrawn version or point its entry at the
  new one, linking the public notice. Never send them bytes to replace the old asset.
- Keep the withdrawn `.sha256`, `.minisig` and release notes with the release records (outside the repository) so
  a user who already has the file can still check it, and so the advisory can cite them.

## Checklist

- [ ] Decision recorded: version, date, reason, draft or delete, fixed version or none.
- [ ] Release drafted or deleted; tag kept; version number not reused; assets unchanged.
- [ ] Withdrawal notice at the top of that version's release notes; the current-release pages updated.
- [ ] Public issue or discussion opened; a security problem handled through the advisory instead.
- [ ] Fix built, qualified, signed and published as a new patch version, with notes that name the withdrawal.
- [ ] Catalogue launchers asked to drop or repoint the entry.
- [ ] Release records kept for the withdrawn assets.

## Limits of this procedure

- It does not change the player, add a withdrawn-versions list or make the player contact anything new. The
  network behaviour stays as [`SETUP.md`](SETUP.md#network-use) documents it.
- It does not recall copies already downloaded, or remove the tag and the source at the withdrawn commit. The tag
  is the record; the release page is what is withdrawn.
- It does not backport a fix to an older release; the fix is the next version (`SECURITY.md`, release policy).
- It does not decide security disclosure. [`SECURITY.md`](../SECURITY.md#how-reports-are-handled) does.
