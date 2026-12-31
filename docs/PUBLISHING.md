# Where Nakagawa is published

Every release is published on GitHub first, as the files listed in
[Release asset names](PREVIEW_RELEASE.md#release-asset-names). Everything else on this page points at those files
or builds from this repository; none of it carries game data. Tracked by
[#5105](https://github.com/Jstar269/Nakagawa-Recomp/issues/5105).

The maintainer makes every submission to another project or store, or approves an agent's submission by name for
that one listing. Nothing on this page is submitted by a workflow.

## Listed now

| Where | Platform | What it needs from each release | Who does it |
| --- | --- | --- | --- |
| [GitHub Releases](https://github.com/Jstar269/Nakagawa-Recomp/releases) | Windows, Linux, Android | The release's assets, checked with `python tools/stage_install.py --check-assets` | The maintainer, at release |
| [Obtainium](https://github.com/ImranR98/Obtainium) | Android | Exactly one `.apk` among the assets, a version name matching the tag (nightly builds use the title), and the same signing certificate as every earlier release | Nothing: Obtainium reads the release itself |

### Obtainium

Obtainium installs an Android app from a project's GitHub releases and checks for newer ones. It needs nothing
from this project but a release laid out as below. The README gives the address
`obtainium://add/https://github.com/Jstar269/Nakagawa-Recomp` as text, not as a link to tap. Opened on a device that
has Obtainium, it shows Obtainium's Add App page with `https://github.com/Jstar269/Nakagawa-Recomp` filled in, the
same as pasting that address there by hand, and the player adds the app from that page. If Obtainium already tracks
that address, it opens the app's page instead
([Obtainium's deep links](https://github.com/ImranR98/Obtainium-Wiki/blob/main/pages/deep_links.en.md)).

- **One APK per release.** With several, Obtainium asks the player to pick one each time and stops updating in the
  background. [Release asset names](PREVIEW_RELEASE.md#release-asset-names) allows one,
  `nakagawa-recomp-<version>-android-arm64.apk`, and no debug or showcase APK.
- **The tag matches the version name.** Tag `v0.1.0` with version name `0.1.0` matches, because Obtainium ignores a
  leading `v`. A suffix such as `-beta` is not ignored.
- **The same signing certificate every time.** Android refuses an update signed with another key
  ([Android signing](RELEASE_SIGNING.md)).
- **Nightlies** have a separate app ID and signing key. Once the owner sets up the
  [nightly key](RELEASE_SIGNING.md#the-key-for-nightly-android-apps), the
  [nightly dev builds](PREVIEW_RELEASE.md#nightly-dev-builds) include an arm64 APK alongside Windows and Linux.

To follow **Nakagawa Nightly**, add the GitHub address above once the APK is available. Turn on **Include prereleases**
and **Fallback to older releases**. Set **Filter release titles by regex** to `^nightly-[0-9]{8}-[0-9a-f]{7}$`.
Choose **Version from release title** and match the installed app by **Version name**. Leave version extraction blank.
For manual builds on the same day, turn off **Hide downgrades as updates** because commit IDs do not sort by time.

The tag stays `nightly`. The title and APK version name both use `nightly-YYYYMMDD-abcdef0`, with the UTC date and
first seven commit digits. A new build changes the title. After installation the names match, so the offer stops.
The release date can stay the same when the page is edited, and using it disables installed version matching.

In [Obtainium at 6d104b8](https://github.com/ImranR98/Obtainium/tree/6d104b8a485e03a9c6d9ef8b6986f55b5291cc2e/lib), see
`app_sources/github.dart` lines 518-532, 653-675 and 739-743 (date, filter and title or tag),
`providers/source_provider.dart` lines 287-298 (date as timestamp), `models/version_plan.dart` lines 161-186
(installed matching) and `services/version_service.dart` lines 365-381 and 417-432 (matching and update offers).

Joining Obtainium's own app directory (apps.obtainium.imranr.dev) is a pull request to that project's repository,
so it is the maintainer's to make. A self-hosted Obtainium badge would be one new image file in this repository;
none is added yet.

## Candidates, not listed

None of these is decided. Each row says what a listing would need, so the choice can be made from it.

| Where | Platform | What it would need | Note |
| --- | --- | --- | --- |
| [IzzyOnDroid](https://apt.izzysoft.de/fdroid/) | Android | A request to its maintainer; it then takes the APK from each GitHub release | It runs its own checks on the APK |
| [F-Droid](https://f-droid.org/) | Android | A build recipe in F-Droid's data repository; F-Droid builds the APK from this source itself | Slow and strict about the build |
| Google Play | Android | A developer account and Play's review | The app builds and loads native code on the device, which may break Play's rules on downloaded executable code |
| [winget](https://github.com/microsoft/winget-pkgs) | Windows | A manifest pull request per release, pointing at the release's ZIP or installer | |
| [Scoop](https://scoop.sh/) | Windows | A manifest in a bucket, updated per release | |
| [itch.io](https://itch.io/) | Windows | An upload of the release's files per release | |
| [Flathub](https://flathub.org/) | Linux | A Flatpak manifest in Flathub's repository, built from this source | Also how Steam Deck players find apps |
| AppImage | Linux | An AppImage built from the Linux archive, as one more release asset | Needs a rule in [Release asset names](PREVIEW_RELEASE.md#release-asset-names) first |
| [AUR](https://aur.archlinux.org/) | Linux | A `PKGBUILD` that downloads the Linux archive, updated per release | |
| Emulation wikis and PSP community pages | All | An edit by someone with an account there | |

## Release day

After the GitHub release is published, in this order:

1. Check the release's assets as [Release asset names](PREVIEW_RELEASE.md#release-asset-names) says.
2. If the release carries an APK, check it in Obtainium on an Android device. For the first release with an APK,
   check that Obtainium finds the release and that a fresh install works. For a later one, use a device that has an
   earlier release's APK installed, and check that Obtainium offers the new APK as an update. If the release has no
   APK, skip this step.
3. Update each other listing in [Listed now](#listed-now).
