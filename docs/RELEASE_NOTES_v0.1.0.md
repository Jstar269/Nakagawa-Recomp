<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# Nakagawa Recomp v0.1.0 Release Notes

Status: DRAFT. v0.1.0 is not released. This draft records the player stability policy and the Linux archive's
status; the full change list and release qualification are tracked in [#2752](https://github.com/Jstar269/Nakagawa-Recomp/issues/2752).
For the published release, see the [v0.0.4 release notes](RELEASE_NOTES_v0.0.4.md).
The evidence the release must publish has its own unfilled form, the [v0.1.0 release evidence](RELEASE_EVIDENCE_v0.1.0.md).

Nakagawa is a work in progress, and v0.1.0 is an early release.

## Optional features

Games start in Authentic mode, as released, until you choose Enhanced or Ace. Everything below is off until you turn
it on. New in v0.1.0: Local play, the **Cheats** panel on a game's page, and an updated Ace package for Hot Shots
Tennis.

- **Ace for Hot Shots Tennis** plays a match at about 60 FPS instead of 30, in one test on a quiet Windows PC
  ([what was measured](COMPATIBILITY.md#ace-mode-what-was-measured)). Choose Ace on the game's page.
- **Ace for LittleBigPlanet** is Experimental and works with disc version 2.00 only. It has not been measured at
  60 FPS.
- **Texture packs** (Experimental) replace a game's textures in Enhanced and Ace, once you choose a pack
  ([how](YOUR_OWN_GAMES.md#texture-packs)).
- **Loading speed** (Experimental) fast-forwards silent disc loads in Enhanced and Ace. It has not been measured yet,
  and older game packages need a rebuild to use it.
- **Fast forward:** in Enhanced and Ace, hold Tab or press F9.
- **Cheats** (Experimental) come from a CWCheat file you supply, or from a community database you choose to download
  ([how](SETUP.md#cheats-cwcheat-files)).
- **Online play** lets games use the PSP's ad hoc multiplayer over the internet through a community server. The
  connection is not encrypted ([how](ONLINE_FEATURES.md#online-play)).
- **Local play** (Experimental) joins devices on one home network, with no internet server
  ([how](ONLINE_FEATURES.md#local-play)).

## Checking your download

These steps are for the Windows ZIP, `nakagawa-recomp-0.1.0-windows-x64.zip`.

<!-- Release day (owner): these steps describe an unsigned Windows build, which is what the project can make today.
If the v0.1.0 binaries are Authenticode-signed, the build attestations no longer match the signed files
(RELEASE_SIGNING.md, "What the attestations cover"): rewrite the SmartScreen paragraph and step 3 before publishing.
Delete this comment before the notes are packaged or published. -->

The project has no Windows code-signing certificate today
([#1284](https://github.com/Jstar269/Nakagawa-Recomp/issues/1284)), so unless that changes before the release,
`nakagawa_player.exe` has no publisher signature. The first time you run it, Windows SmartScreen may then say
"Windows protected your PC". SmartScreen warns about programs it does not recognize, which includes a new program
with no publisher signature, and also about programs reported as unsafe. The warning cannot tell you whether the
file is the one this project published; only the checks below tell you that. Don't turn SmartScreen or your
antivirus off. Go on only if the warning says the app is unrecognized; if Windows says the file might be malicious
or reports a threat, stop and don't run it.

If your antivirus reports a detection or quarantines a file from the download, stop and don't run it, even if the
checks below pass. Report it privately, as [`SECURITY.md`](../SECURITY.md#report-a-vulnerability) describes, and, if
every check passed, also report it to your antivirus vendor as a possible false positive. Choose **More info** and
then **Run anyway** only when each of the three PowerShell checks below ends with `PASSED`, any signature check
you run also succeeds, and no antivirus has flagged the download.

To open PowerShell in a folder, open that folder in File Explorer, type `powershell` in the address bar and press
Enter. Copy each check whole, from its first line to its last, paste it into that window, then press Enter if it has
not run yet.

1. From the release page, also download `nakagawa-recomp-0.1.0-windows-x64.zip.sha256`, published next to the
   ZIP, into the same folder. Before you extract the ZIP, open PowerShell in that folder and run this check. Its last
   line starts with `PASSED` only when both files are there and the ZIP's SHA-256 matches the published one;
   otherwise it starts with `FAILED` and says why:

   ```powershell
   & {
       $Zip = 'nakagawa-recomp-0.1.0-windows-x64.zip'
       try {
           $Expected = ((Get-Content -LiteralPath "$Zip.sha256" -Raw -ErrorAction Stop) -split '\s+')[0]
           $Actual = (Get-FileHash -LiteralPath $Zip -Algorithm SHA256 -ErrorAction Stop).Hash
           if ($Expected -notmatch '^[0-9a-fA-F]{64}$') { "FAILED: $Zip.sha256 does not hold a SHA-256" }
           elseif ($Actual -ne $Expected) { "FAILED: the SHA-256 of $Zip does not match $Zip.sha256" }
           else { "PASSED: the SHA-256 of $Zip matches $Zip.sha256" }
       } catch { "FAILED: $($_.Exception.Message)" }
   }
   ```

2. Extract the ZIP into a new, empty folder. Before you run anything from it, open PowerShell in that folder (the
   one with `bin\` in it). `SHA256SUMS.txt` there lists every other file in the package with its SHA-256. The list
   comes from inside the ZIP, so trust it only if step 1 passed. This checks every file on the list, and also
   looks for files in the folder that are not on the list, hidden files included. It prints each problem it finds.
   Its last line starts with `PASSED` only when the list names at least one file, every listed file is there and
   matches, and the folder holds no other file. Otherwise it starts with `FAILED`. If the only problems are files
   that are not on the list, extract the ZIP again into a new, empty folder and run this again there:

   ```powershell
   & {
       $Listed = 0
       $Problems = @()
       $Known = @{}
       $Root = (Get-Location).ProviderPath
       try { $Lines = @(Get-Content -LiteralPath .\SHA256SUMS.txt -Encoding UTF8 -ErrorAction Stop) }
       catch { $Lines = @(); $Problems += 'SHA256SUMS.txt is missing or cannot be read' }
       foreach ($Line in $Lines) {
           if ($Line -notmatch '^([0-9a-f]{64})  (.+)$') { $Problems += "unreadable line in SHA256SUMS.txt: $Line"; continue }
           $Hash = $Matches[1]
           $Name = $Matches[2]
           $Listed++
           $Known[$Name] = $true
           if (-not (Test-Path -LiteralPath $Name -PathType Leaf)) { $Problems += "missing: $Name"; continue }
           try { $Actual = (Get-FileHash -LiteralPath $Name -Algorithm SHA256 -ErrorAction Stop).Hash }
           catch { $Problems += "cannot be read: $Name"; continue }
           if ($Actual -ne $Hash) { $Problems += "does not match: $Name" }
       }
       if ($Listed -eq 0) { $Problems += 'SHA256SUMS.txt lists no files' }
       try {
           foreach ($File in @(Get-ChildItem -LiteralPath $Root -Recurse -File -Force -ErrorAction Stop)) {
               $Name = $File.FullName.Substring($Root.Length).TrimStart('\', '/').Replace('\', '/')
               if ($Name -ne 'SHA256SUMS.txt' -and -not $Known.ContainsKey($Name)) { $Problems += "not on the list: $Name" }
           }
       } catch { $Problems += "the folder cannot be fully read: $($_.Exception.Message)" }
       $Problems
       if ($Problems.Count -eq 0) { "PASSED: all $Listed listed files were found and match, and there are no other files" }
       else { "FAILED: $($Problems.Count) problem(s), listed above" }
   }
   ```

3. With the [GitHub CLI](https://cli.github.com/), check that each file under `bin\` was built by this
   repository's release workflow. Each file carries a signed build attestation. The GitHub CLI needs you to sign
   in once first (`gh auth login`). You need the full 40-character commit that v0.1.0 was built from, the
   **Full source commit** in the [v0.1.0 release evidence](RELEASE_EVIDENCE_v0.1.0.md#the-files-tested). The
   `v0.1.0` tag on GitHub should point to the same commit. Don't use the newest commit on `main`. If you can't find
   a full 40-character commit there, or the tag points to a different one, stop here. In the first line of the
   check below, replace everything between the single quotes, including the angle brackets, with that commit, and
   keep the quotes. Then run the whole check in PowerShell in the folder from step 2. It checks every file under
   `bin\`, hidden files included. Its last line starts with `PASSED` only when it could list every file there,
   there is at least one, and every one of them verified. Otherwise it starts with `FAILED` and says why, naming
   each file that did not verify:

   <!-- Release day (owner): fill the release evidence's "Full source commit" row and check that the v0.1.0 tag points to
   the same commit before publishing; nothing else guarantees that the release names it. Delete this comment before
   the notes are packaged or published. -->

   ```powershell
   $Commit = '<the full 40-character commit>'
   & {
       $Failed = @()
       $Files = @()
       if ($Commit -notmatch '^[0-9a-f]{40}$') { $Failed += 'Commit is not a full 40-character commit' }
       elseif (-not (Get-Command gh -ErrorAction SilentlyContinue)) { $Failed += 'the GitHub CLI (gh) is not installed' }
       else {
           try { $Files = @(Get-ChildItem -LiteralPath .\bin -Recurse -File -Force -ErrorAction Stop) }
           catch { $Failed += "the files under bin cannot all be listed: $($_.Exception.Message)" }
           if ($Failed.Count -eq 0 -and $Files.Count -eq 0) { $Failed += 'there are no files under bin' }
           foreach ($File in $Files) {
               gh attestation verify $File.FullName --repo Jstar269/Nakagawa-Recomp `
                   --signer-workflow Jstar269/Nakagawa-Recomp/.github/workflows/provenance-attestation.yml `
                   --source-ref refs/heads/main --source-digest $Commit
               if ($LASTEXITCODE -ne 0) { $Failed += $File.FullName }
           }
       }
       if ($Failed.Count -eq 0) { "PASSED: all $($Files.Count) files under bin verified" }
       else { "FAILED: $($Failed -join '; ')" }
   }
   ```

If any check fails, don't run the file. Report it privately, as [`SECURITY.md`](../SECURITY.md#report-a-vulnerability)
describes.

**Signed checksum file, if published.** Today the repository holds none of the project's update-signing public keys
([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md#the-public-keys-in-the-build)), so there is no key to check a signature
against. If the v0.1.0 release page also lists `nakagawa-recomp-0.1.0-windows-x64.zip.sha256.minisig` and
`nakagawa-recomp-0.1.0-windows-x64.zip.sha256.minisig2`, they are signatures of the checksum file from step 1, one
with each update-signing key. You can check them with minisign 2.0.0 or later against `assets/update_signing_key.pub`
and `assets/update_signing_key_pq.pub` at the commit from step 3, with the two commands in step 3 of
[Sign a release](RELEASE_SIGNING.md#sign-a-release). These commands do not print `PASSED`: a check succeeds when
minisign reports the signature verified and shows the trusted comment
`nakagawa-recomp 0.1.0 windows-x64 zip checksum` that Sign a release gives both signatures. If either check fails,
don't run the file.

## Android ARM64 (Experimental)

The APK includes only the launcher, with no games or demos. You need an ARM64 device with Android 11 or later
and Vulkan 1.1. To try a PSP game you own, build it on a PC with the Android Native Development Kit (NDK).

1. Install the signed ARM64 APK from this release's assets if it is available. Check its SHA-256 against
   the adjacent checksum first. Do not uninstall an existing copy to get around an update error.
   A newer APK with the same app ID and signing certificate keeps your saves and local backups when installed as
   an update. An APK signed with a different key cannot update that installation. Keep the old app and its data
   if Android refuses the update.
2. On your PC, add your disc image to Nakagawa. On the game's page in the desktop version for this release, choose
   **Build for Android (Experimental)** if it is offered. Choose **Choose APK**, pick the same APK you installed on
   your device, then select **Build** or **Build again**, whichever is shown.
3. Follow the transfer instructions on the PC. You copy one `.nkandroid` file to your device, for example by USB.
4. Add the same disc image on your device and open the game's page. Choose **Choose exported file** and pick the
   file. Once the package check finishes, choose **IMPORT AND PLAY** if offered. An
   already installed, ready package shows **PLAY** instead. To replace it with a newer build, choose the newer file the
   same way, then **Replace and play**. Your saves are kept.

The app asks **Add this game build?** each time before it adds a build. Choose **Add** for a file you exported
yourself; **Cancel** changes nothing.

With a debug build of the app, four retail games have started from unchanged PC exports on one device (a Pixel 11
Pro Fold) and reached their first screens. None of the four was played beyond those screens in this test, so
gameplay from an unchanged PC export remains unverified. The one title screen measured ran at about 12 frames per
second ([#4578](https://github.com/Jstar269/Nakagawa-Recomp/issues/4578)); gameplay speed remains unmeasured in
these four tests.

The Experimental Android game runtime shows an on-screen pad with matching touch zones. It is on by default and
hides while a game controller is connected. To turn it off, open **Settings > Controls** and choose
**On-screen touch pad**. This does not add games to the launcher APK.

[Online play](ONLINE_FEATURES.md#online-play) on Android is Experimental and off by default. To try it, go to
**Settings > Online and developer > Online play** and choose a server. The connection is unencrypted.

In the Experimental Android app, if the save-folder picker can't open, choose **Back** and try **Add a save**
again. The **Saves** page does not offer a desktop save-folder button.

In the Experimental Android app, **Saves > Add a save** can ask Android's folder picker for one save folder.
Choose the folder that contains the save's PARAM.SFO, not the whole SAVEDATA folder.
Local backups stay inside the app: there is no in-app export to a PC. The
[Android handheld walkthrough](ANDROID_DEVELOPMENT.md#play-on-an-android-handheld-experimental) covers the two
transfer folders, controller and touch controls, how to quit, and what to keep before changing installs.

## Linux x64 archive (Experimental, if published)

One title has been imported, built and run through its scripted route from a test build of the archive, on Ubuntu
24.04 under WSL 2, without a display or a graphics card
([the run](https://github.com/Jstar269/Nakagawa-Recomp/issues/306#issuecomment-7543291576)). Nobody has yet reported a
real window, a graphics card, sound, a controller or the Steam Deck; the checklist in
[Linux x64 archive](SETUP.md#linux-x64-archive-experimental) says what to try
([#306](https://github.com/Jstar269/Nakagawa-Recomp/issues/306)).

1. If the release includes `nakagawa-recomp-<version>-linux-x64.tar.gz`, check it against its `.sha256`.
   Extract it to a new folder on a Linux filesystem. In a desktop session, run `bin/nakagawa_player`
   from that folder. Use the player archive, not GitHub's source archive or a workflow bundle.
2. This route needs x86_64 Linux, glibc 2.39 or newer and a working Vulkan 1.1-capable driver and loader.
   The archive includes SDL3 and SDL3_ttf. To build a game, you also need the host's CPython 3.14 or 3.15,
   GCC and Make; the player does not download them on Linux. See the
   [Linux player notes](LINUX_DEVELOPMENT.md#the-player-on-linux).
3. Add your own disc, choose **Build game**, then **Play** when the package is ready. If the game opens
   behind the launcher, switch to the game window in your desktop session. If the controller sends
   **Guide** to the game, it opens the pause menu; the Android on-screen game pad is not available on Linux.
   Save in the game before quitting to the library. For existing saves, keep a separate copy first and see
   [where your data lives](SETUP.md#switching-to-the-new-data-folder).

There is no installer. **Check for updates** uses your system's libcurl. **Download** appears only when this build and
the new release both carry the project's update signatures; otherwise the page links to the release on GitHub.
**Install** (Experimental) unpacks the checked archive into a new folder beside the running copy with the system's
tar. It has not been tried on a real Linux desktop.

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
  same issue.
- A game built with v0.0.4 or earlier doesn't read the choices from the **Cheats** panel. With cheats on and choices
  saved for that game, it won't start until you rebuild its package or turn cheats off.
- After you unpack a new ZIP into a new folder, a Steam shortcut still starts the old copy. Close Steam, then
  choose **Add to Steam** once on the game's page in the new copy: it updates the shortcut instead of adding a
  second one.

## Controls and graphics

- Controller settings can name an Xbox Elite Series 2 when SDL doesn't provide a specific name and the
  controller reports matching IDs.
- Graphics presets are off until you choose one, and a preset applies only when a game plays in Enhanced or Ace.
- If the runtime reports an FSR 1 refusal with a reason the player doesn't recognize, graphics settings show a
  generic refusal notice while the affected FSR 1 preset remains selected. The refusal does not change your
  selection.

## Known issues

- **Sound reverb isn't played yet.** A game that turns on the PSP's sound reverb keeps running, and you hear its
  sound without the echo. The log says `SAS_REVERB_UNMODELED` once per run
  ([#3413](https://github.com/Jstar269/Nakagawa-Recomp/issues/3413)).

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

The policy's classes and notice period are set out in the runtime packaging architecture
([#2745](https://github.com/Jstar269/Nakagawa-Recomp/issues/2745)). This entry records that policy without changing it.
