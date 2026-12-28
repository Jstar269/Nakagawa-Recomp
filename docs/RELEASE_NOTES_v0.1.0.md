<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# Nakagawa Recomp v0.1.0 Release Notes

Status: CURRENT. These are the notes of v0.1.0, the first full release of Nakagawa Recomp. Its release page names the
exact commit.

Nakagawa is a work in progress. One retail game is playable so far, Hot Shots Tennis: Get a Grip. Most others are
untested or stop early ([which games work](COMPATIBILITY.md#title-compatibility)). You bring your own game.

New here? [Your first game on Windows](FIRST_GAME.md) covers every step. To try Nakagawa without a game, pick one of
the two demos under **Test this PC**.

## What's new since v0.0.4

### Saves

- Your desktop games now share one Memory Stick, as they do on a PSP. Nakagawa copies your old saves there and keeps
  the originals ([how that works](#your-saves-on-desktop)).
- Before you play, Nakagawa backs up that game's saves if they changed. It keeps five versions. Change the number or
  turn it off in **Settings > Game > Auto save backups**.
- The shared Memory Stick holds up to 32 GB if your drive has the room, and saving stays quick with many files on it.
- Your saves and button settings survive a stopped move or a failed write.
- On Windows, opening a file that another program is using no longer empties it.
- If you close Nakagawa while a game is running, it warns you first. Close it again to quit, and you lose what the game
  hasn't saved.

### Games

- More games can read their protected data files, and signed homebrew can be added.
- On Windows, you can build games when your user folder's name has accents, foreign letters, an apostrophe or
  brackets, such as `José` or `O'Brien`.
- Compressed textures show the right colours. Red and blue were swapped.
- Homebrew made with SDL 2 or SDL 3 opens its screen instead of stopping there.
- After a game with an Ace package first plays, its page offers **Try Ace**.
- With **Widescreen** on (in Enhanced and Ace), **Picture shape** follows your window (**Adaptive**) or stays at 16:9,
  21:9 or 32:9.
- Moving or resizing the game window on Windows pauses the game. It goes on where it stopped.
- **Settings > PSP fonts > Get fonts from a game disc** (Experimental) takes the PSP's own fonts from a game disc that
  has them, so you don't need a PSP to copy them. Select the disc in your library first.

### The player

- There is now an installer for Windows, `nakagawa-recomp-0.1.0-windows-x64-setup.exe`, beside the ZIP. It holds the
  same files, needs no administrator rights, and adds Nakagawa to the Start menu. It uses the same library, saves and
  settings as a normal ZIP copy ([about the installer](SETUP.md#windows-installer-setupexe)).
- Button names match what is printed on your controller.
- On the first start, Nakagawa asks once if it should tell you about new versions. You can change this in **Settings >
  Updates**. Android doesn't ask yet.
- The player rests while its window is out of sight, and your screen can sleep.
- Two new switches in **Settings > Online and developer**, both off by default: **Discord status** shows the game you
  play in Discord on Windows, and **Show news** loads project news.

### More platforms

- [Android](#android-arm64-experimental) and [Linux](#linux-x64-archive-experimental) are Experimental.

## Updating from v0.0.4 or earlier

Download v0.1.0 by hand: older players can't install it for you. Close your game and the player, back up your data, and
extract the new ZIP into a new folder. A normal Windows copy finds your library, saves and settings. A portable copy
needs a few [more steps](FIRST_GAME.md#8-update-without-leaving-your-data-behind) before you start the new player.

Then choose **Rebuild all** in the library for the games an older version built. Keep the old folder and your backup
until you have checked your saves.

Used Online play before? Turn it on again once. Its page tells you what's new.

## Optional features

Games start in Authentic mode, as released, until you choose Enhanced or Ace. Everything below is off until you turn
it on. New in v0.1.0: Local play, the **Cheats** panel on a game's page, and an updated Ace package for Hot Shots
Tennis.

- **Ace for Hot Shots Tennis** plays a match at about 60 FPS instead of 30, in one test on a quiet Windows PC
  ([what was measured](COMPATIBILITY.md#ace-mode-what-was-measured)). Choose Ace on the game's page. The game's
  messages no longer miss button presses. The launcher asks you to rebuild the game once to get this.
- **Ace for LittleBigPlanet** is Experimental and works with disc version 2.00 only. It has not been measured at
  60 FPS.
- **Texture packs** (Experimental) replace a game's textures in Enhanced and Ace, once you choose a pack
  ([how](YOUR_OWN_GAMES.md#texture-packs)).
- **Loading speed** (Experimental) fast-forwards silent disc loads in Enhanced and Ace. It has not been measured yet,
  and older game packages need a rebuild to use it.
- **Fast forward:** in Enhanced and Ace, hold Tab or press F9.
- **Cheats** (Experimental) come from a CWCheat file you supply, or from a community database you choose to download
  ([how](SETUP.md#cheats-cwcheat-files)).
- **Online play** (Experimental) lets games use the PSP's ad hoc multiplayer over the internet through a community
  server. The connection is not encrypted ([how](ONLINE_FEATURES.md#online-play)).
- **Local play** (Experimental) joins devices on one home network, with no internet server
  ([how](ONLINE_FEATURES.md#local-play)).
- **Fair rooms:** Nakagawa goes online only with the original game. Turn off 60 FPS and cheats for a game, then start
  it again before you join a room. Rebuild games from v0.0.4 first. Players on other programs aren't checked.
- **Nakagawa mark:** Online play adds an invisible mark to your name, so that Nakagawa players can be counted. It holds
  no ID, but the server and other players there can tell that you use Nakagawa.
- **Who is playing:** with Online play on, the library shows how many people are playing on your server, if the server
  says so. Not on Android yet.

## Checking your download

These steps are for the Windows ZIP, `nakagawa-recomp-0.1.0-windows-x64.zip`.

For the installer, do step 1 before you run it: download its own `.sha256` file, and put
`nakagawa-recomp-0.1.0-windows-x64-setup.exe` in place of the ZIP's name in the check. Steps 2 and 3 are for the ZIP only.
The installer has no publisher signature either, so the same warning and the same rules apply.

The Windows files aren't code-signed yet ([#1284](https://github.com/Jstar269/Nakagawa-Recomp/issues/1284)). So Windows
may warn you the first time you run `nakagawa_player.exe`. Do the checks below first. [Your first game](FIRST_GAME.md#3-extract-and-start) says when it is safe to go on past the warning. If
Windows or your antivirus reports a threat, stop and don't run the file, even if the checks below pass.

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
   in once first (`gh auth login`). You need the full 40-character commit that v0.1.0 was built from, which the
   [release page](https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.1.0) names. The
   `v0.1.0` tag on GitHub should point to the same commit. Don't use the newest commit on `main`. If you can't find
   a full 40-character commit there, or the tag points to a different one, stop here. In the first line of the
   check below, replace everything between the single quotes, including the angle brackets, with that commit, and
   keep the quotes. Then run the whole check in PowerShell in the folder from step 2. It checks every file under
   `bin\`, hidden files included. Its last line starts with `PASSED` only when it could list every file there,
   there is at least one, and every one of them verified. Otherwise it starts with `FAILED` and says why, naming
   each file that did not verify:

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

**Signed checksum file.** This check is optional. The release page also lists two signatures of the checksum file from
step 1: `nakagawa-recomp-0.1.0-windows-x64.zip.sha256.minisig` and
`nakagawa-recomp-0.1.0-windows-x64.zip.sha256.minisig2`. Check both with minisign 2.0.0 or later and the two public keys
`assets/update_signing_key.pub` and `assets/update_signing_key_pq.pub` at the commit from step 3. Step 3 of
[Sign a release](RELEASE_SIGNING.md#sign-a-release) has the two commands. The key IDs are
`440C913138A3D6DF` and `B728FF192CAD4F90`.

These commands do not print `PASSED`: a check succeeds when minisign reports the signature verified and shows the
trusted comment `nakagawa-recomp 0.1.0 windows-x64 zip checksum`. If either check fails, don't run the file.

## Android ARM64 (Experimental)

The APK includes only the launcher, with no games or demos. You need an ARM64 device with Android 11 or later
and Vulkan 1.1. To try a PSP game you own, build it on a PC with the Android Native Development Kit (NDK).

1. Install the signed ARM64 APK from this release's assets. Check its SHA-256 against
   the checksum next to it first. Do not uninstall an existing copy to get around an update error.
   A newer APK with the same app ID and signing certificate keeps your saves and local backups when installed as
   an update. An APK signed with a different key cannot update that installation. Keep the old app and its data
   if Android refuses the update. The app's signing certificate has this SHA-256 fingerprint:
   `F1:C6:F0:FA:A5:4A:F8:A3:6B:35:4E:C9:33:11:21:AD:6D:E0:3C:4D:7B:5F:84:03:DA:47:E3:18:15:AB:F3:8C`.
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

In a test of a development build on one device (a Pixel 11 Pro Fold), four games started and reached their first screens. The test went no
further. Games may be slow: the one title screen measured ran at about 12 frames per second
([#4578](https://github.com/Jstar269/Nakagawa-Recomp/issues/4578)).

Games show a touch pad on the screen, with a Pause button that opens the pause menu. The pad hides while a controller is
connected. To turn it off, open **Settings > Controls** and choose **On-screen touch pad**. A game stays paused while
the app is in the background.

[Online play](ONLINE_FEATURES.md#online-play) on Android is Experimental and off by default. To try it, go to
**Settings > Online and developer > Online play**, choose a server and then **Turn on**. The connection is unencrypted.

To add a save you already have, choose **Saves > Add a save** and pick the one folder that contains the save's
PARAM.SFO, not the whole SAVEDATA folder. If the folder picker doesn't open, choose **Back** and try again. The app can't
copy saves or backups back to a PC.

The [Android handheld walkthrough](ANDROID_DEVELOPMENT.md#play-on-an-android-handheld-experimental) covers copying the
exported file, controllers and touch controls, how to quit, and what to keep before you change installs.

## Linux x64 archive (Experimental)

The Linux version has been tested only without a display or a graphics card
([the run](https://github.com/Jstar269/Nakagawa-Recomp/issues/306#issuecomment-7543291576)). Nobody has yet reported on a
real desktop or a Steam Deck. The checklist in [Linux x64 archive](SETUP.md#linux-x64-archive-experimental) says what to
try, and [#306](https://github.com/Jstar269/Nakagawa-Recomp/issues/306) is the place to tell us.

1. Download `nakagawa-recomp-0.1.0-linux-x64.tar.gz` and check it against its `.sha256`.
   Extract it to a new folder on a Linux filesystem. In a desktop session, run `bin/nakagawa_player`
   from that folder. Use the player archive, not GitHub's source archive or a workflow bundle.
2. This route needs x86_64 Linux, glibc 2.39 or newer and a working Vulkan 1.1-capable driver and loader.
   To build a game, you also need CPython 3.14 or 3.15, GCC, Make and the Vulkan headers and loader library; the
   player does not download them on Linux ([what you need](SETUP.md#linux-x64-archive-experimental)).
3. Add your own disc, choose **Build game**, then **Play** when the package is ready. If the game opens
   behind the launcher, switch to the game window in your desktop session. The pause menu works only in games built
   on a system that has the SDL3_ttf development files.
   Save in the game before quitting to the library. For existing saves, keep a separate copy first and see
   [where your data lives](SETUP.md#switching-to-the-new-data-folder).

There is no installer for Linux. **Check for updates** uses your system's libcurl. **Download** appears only when this
build and the new release both carry the project's update signatures; otherwise the page links to the release on
GitHub.
**Install** (Experimental) unpacks the checked archive into a new folder beside the running copy with the system's
tar. It has not been tried on a real Linux desktop.

The archive is for x64 PCs, not ARM Linux.

## Your saves on desktop

On desktop, games run from a built package share one Memory Stick by default. The first such launch copies old
per-game saves to `saves/Memory Stick` and leaves the originals in place. Standard saves go in `PSP/SAVEDATA` there.
When old folders contain different versions of the same save, the library summarizes which versions stayed
active and which were kept. The game's Saves page lists its kept copies.
Under **Settings > Saves** you can restart an unfinished copy, review the move and choose a kept version.
Check your saves in the game and keep a backup before removing old folders there.
While the saves are being copied, **Cancel** stops the launch and returns to the library; the next launch carries on
with the copy. If you need the old saves, choose **Back to library** on the error card instead of starting without them.
If you choose **Start without these saves**, Nakagawa retries the copy without the listed folders where
it can and keeps the originals in place.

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

Android still uses per-game folders. If you set your own Memory Stick folder with `SR_MEMSTICK`, nothing is moved. See
[Your saves and the shared Memory Stick](SETUP.md#your-saves-the-shared-memory-stick) for folder locations
and recovery steps ([#2744](https://github.com/Jstar269/Nakagawa-Recomp/issues/2744)).

If the first copy stops, the player gives more specific advice for common causes, such as not enough space or
a save record it can't read.

On Windows, the usual profile is shared between versions even if you extract the new ZIP into a separate program
folder. A portable copy has its own data folder; follow the [portable update steps](FIRST_GAME.md#8-update-without-leaving-your-data-behind).

- If a path is too long for the first save copy, the player names that problem and points to the recovery steps.
  **Start without these saves**, when offered, tries to leave those folders out of the copy and keeps the originals.
- Fixed: on Windows, a game can rename a save file it is still using.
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
- If a queued build can't start while the setup wizard is open, you see the error when you return to the library.

## Launching and troubleshooting

- A game built with v0.0.4 or earlier doesn't read the choices from the **Cheats** panel. With cheats on and choices
  saved for that game, it won't start until you rebuild its package or turn cheats off.
- A game built with v0.0.4 keeps your own buttons and Enhanced options after the update. A fixed **Picture shape** works
  once you rebuild it.
- After you unpack a new ZIP into a new folder, a Steam shortcut still starts the old copy. Close Steam, then
  choose **Add to Steam** once on the game's page in the new copy: it updates the shortcut instead of adding a
  second one.

## Controls and graphics

- Controller settings recognize more Xbox Elite Series 2 controllers by name.
- **Guide** can't be assigned to a PSP button.
- Graphics presets are off until you choose one, and a preset applies only when a game plays in Enhanced or Ace.

## Known issues

- **Build for Android on a PC fails when your Windows user folder has a space or a letter like Ł in its
  name** ([#5728](https://github.com/Jstar269/Nakagawa-Recomp/issues/5728)).
- **LittleBigPlanet's online part doesn't work yet.** Choosing it can end the game with "Game stopped early". Save first
  ([#5679](https://github.com/Jstar269/Nakagawa-Recomp/issues/5679)).
- **Pausing an online match for 30 seconds or more ends it for you.** Use **Quit to library** to get out
  ([#5954](https://github.com/Jstar269/Nakagawa-Recomp/issues/5954)).
- **Hot Shots Tennis can't unlock achievements yet.** Its page says so
  ([#5659](https://github.com/Jstar269/Nakagawa-Recomp/issues/5659)).
- **Smooth motion can slow a handheld down and make the sound drop out,** as seen on one Android handheld. It is off by
  default, so leave it off there ([#5721](https://github.com/Jstar269/Nakagawa-Recomp/issues/5721)).
- **Sound reverb isn't played yet.** A game that turns on the PSP's sound reverb keeps running, and you hear its
  sound without the echo. The log says `SAS_REVERB_UNMODELED` once per run
  ([#3413](https://github.com/Jstar269/Nakagawa-Recomp/issues/3413)).
- **Removing a large game can take up to 40 seconds,** and the page doesn't react meanwhile, as seen on Android. Wait,
  and don't press buttons ([#5531](https://github.com/Jstar269/Nakagawa-Recomp/issues/5531)).
- **The Remove card's size can be too small.** It leaves out the imported copy of the disc that Remove also deletes
  ([#5412](https://github.com/Jstar269/Nakagawa-Recomp/issues/5412)).
- **A game that prints messages without end can fill your disk.** If a game hangs, close it
  ([#3750](https://github.com/Jstar269/Nakagawa-Recomp/issues/3750)).
- **On Android, the keyboard can cover a game's text:** the name you are typing
  ([#5527](https://github.com/Jstar269/Nakagawa-Recomp/issues/5527)), or a message where there is nothing to type
  ([#5513](https://github.com/Jstar269/Nakagawa-Recomp/issues/5513)). Closing the keyboard should show it.
- **On Android, an import that is cut off can leave a large copy behind** that uses storage. If the app is
  closed in the middle of **Replace and play**, the game may have no build until you import one again
  ([#5414](https://github.com/Jstar269/Nakagawa-Recomp/issues/5414)).

## Player stability policy

The [player stability policy](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions)
sets out what users and later releases can rely on
([#2745](https://github.com/Jstar269/Nakagawa-Recomp/issues/2745)):

- **Shortcuts and scripts.** The command-line options and environment variables the policy lists for users, such as
  `--launch-title` and `--user-data-root`, don't change or go away without at least one release of notice. The release
  notes announce the change and its replacement.
- **User files.** The policy lists each format's version, migration, refusal and backup rules for settings,
  library entries, controls, PSP system settings, saves, manifests, enhancement declarations, built game packages,
  cheats and texture packs. The previous supported format remains readable through a removal notice release,
  including its existing migration on read.
- **Release files.** The names of the download files don't change without at least one release of notice.
- **Save states.** Save states are bound to the exact build that wrote them and are not a stable format. They are
  not offered by the v0.1.0 player, and the policy does not promise to carry them across a rebuild or update.
