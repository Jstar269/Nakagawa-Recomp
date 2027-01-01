# Your first game on Windows

Status: CURRENT. This guide takes you from the Windows download to a first session of Hot Shots Tennis: check the
download, try a demo, add your disc, build, play and find your saves.

The steps are for the current release, v0.1.0 ([release notes](RELEASE_NOTES_v0.1.0.md)). A newer build has other first
pages: see [In a newer build](#in-a-newer-build).

## 1. What you need

- Windows 11 x64, a graphics card that supports Vulkan and a current graphics driver.
- 8 GB of RAM (16 GB recommended) and 5 GB of free disk space (10 GB or more recommended, on an SSD). A large image
  or a long build can need more ([system requirements](SETUP.md#system-requirements)).
- Nothing else to install. The release ZIP carries its build tools, so you do not need Python, MSYS2, Git or the
  Vulkan SDK ([prerequisites](SETUP.md#prerequisites)).
- Your own copy of **Hot Shots Tennis: Get a Grip**, North American disc ID **UCUS98701**, as an uncompressed `.iso`.

UCUS98701 is the disc the project has tested. The [compatibility record](COMPATIBILITY.md#title-compatibility) rates
it **Playable**: full matches and Story Mode play in the player. That is the record's result for the tested disc,
not a promise for every PC, and another edition of the game is untested.
Nakagawa does not make or supply disc images ([what you need](YOUR_OWN_GAMES.md#what-you-need)).

Keep the `.iso` in a folder you will keep, outside Nakagawa's extracted program folder: the player reads an
uncompressed ISO from the path you choose, so the file has to stay there. An `EBOOT.PBP` of a PSN release, or a
compressed `.cso`, `.zso` or `.chd` image, is also accepted; this guide uses the `.iso` of the tested disc. A
compressed image needs room for its expanded `.iso` as well.

You can try the included demos without a game. The PSP's own fonts are optional; Nakagawa uses stand-in fonts.
To import your own later, open **Settings**, then **PSP fonts**.

## 2. Download and check the ZIP

This guide uses the ZIP. If you prefer the installer, [check it first](RELEASE_NOTES_v0.1.0.md#checking-your-download).

1. Open the [Releases page](https://github.com/Jstar269/Nakagawa-Recomp/releases) and the **v0.1.0** release.
2. Download `nakagawa-recomp-0.1.0-windows-x64.zip` and `nakagawa-recomp-0.1.0-windows-x64.zip.sha256`, and keep them
   in one folder. The `nakagawa-recomp-<version>-prerequisite-sources.zip` file (the sources of the build tools the
   player ZIP carries), its `.sha256` and GitHub's **Source code** archives are not the player.
3. In File Explorer, open that folder, type `powershell` in the address bar and press Enter. Run:

   ```powershell
   (Get-FileHash -LiteralPath .\nakagawa-recomp-0.1.0-windows-x64.zip -Algorithm SHA256).Hash.ToLower()
   ```

4. Open the `.sha256` file in Notepad and compare its first long value with the result.

If the values differ, delete the ZIP and download it again; do not run that copy. A match shows the download is the
file the project published. It does not show that a program is harmless.

For a later release, use that release's own file name and checksum. The
[release notes](RELEASE_NOTES_v0.1.0.md#checking-your-download) also check every extracted file, and give the build
attestation check for `nakagawa_player.exe`. That check needs the GitHub CLI; playing does not.

## 3. Extract and start

1. Right-click the checked ZIP and choose **Extract All**.
2. Pick a new folder. The ZIP includes thousands of small files, so extraction can take a few minutes.
   Wait for Windows to finish.
3. Open that folder, then `bin`. Start `nakagawa_player.exe` and leave the other files where they are
   ([Install, update and uninstall](SETUP.md#install-update-and-uninstall-windows)).
4. If **Choose a nickname** opens, choose **Skip** to keep **Player**. To use a different nickname, type it and
   choose **Done**. This is the name games see for your PSP, not an account sign-in. It opens only on the first
   start; later starts go straight to the library. To change the nickname later, open **Settings**, then
   **Online and developer**, and choose **Nickname**.
5. Nakagawa then asks once: **Tell me when a newer version is out?** You can change your answer in
   **Settings > Updates**.

`nakagawa_player.exe` has no Windows publisher signature, so SmartScreen may say "Windows protected your PC"
the first time you run it. SmartScreen warns about unrecognized apps and about unsafe ones, and it cannot tell
you whether your copy is the one this project published. Do the checks in section 2 and the
[release notes](RELEASE_NOTES_v0.1.0.md#checking-your-download) first, and don't turn SmartScreen or your
antivirus off.

Go on only if SmartScreen says the app is unrecognized. If Windows or your antivirus says the file might be
malicious, reports a threat, or quarantines a file, stop and don't run it, even if the checks pass. Report it
privately through [`SECURITY.md`](../SECURITY.md#report-a-vulnerability); if every check passed, also report
an antivirus flag to your antivirus vendor as a possible false positive. Choose **More info** and then
**Run anyway** only when every check passed, any signature check you ran succeeded, and no antivirus flagged
the file.

**Normal or portable.** By default the library, settings and saves live in your Windows profile (section 7). To keep
them beside this copy of the program instead, close the player and create an empty file named `portable.txt` in
`bin`, next to `nakagawa_player.exe`. In File Explorer, turn on **View > Show > File name extensions** and check that
the name is exactly `portable.txt`, not `portable.txt.txt`. The data root is then `bin\data`, not a `data` folder
beside `bin`. Adding or removing the marker chooses a different data folder and does not move what is in the other
one. **About** shows the data folder in use and says when it is the portable one
([portable mode](SETUP.md#portable-mode-portabletxt)).

## 4. Try a demo before you add a disc

This guide writes player labels in mixed case. Buttons and some headings appear in capitals, so
**Choose a disc image** appears as **CHOOSE A DISC IMAGE** on the empty library.
The library opens after the first-start questions, if they appeared. In **Test this PC** (**Test this device** in newer
builds), open **Nakagawa 3D Showcase** or **Nakagawa Breakout Showcase**. Choose **Play** on the demo's page. The Windows release ZIP includes both demos
and they need no game ([`SHOWCASE.md`](SHOWCASE.md)). If you opened the wizard instead, choose **Skip to library**
on its first page.

- **Nakagawa 3D Showcase:** **I/J/K/L** or the controller's left stick turn the cube. **X** or the controller's bottom
  face button plays a tone. **Enter** or the controller's Start button (Options on a PlayStation pad) ends the demo.
- **Nakagawa Breakout Showcase:** use the left and right arrow keys, **J/L**, or the controller's D-pad or left
  stick to move the paddle. **X** plays a tone during play if audio is available, or restarts the game after you
  lose. **Enter** requests a high-score save and exits.

You should see the picture, hear the tone and be able to steer. If a demo does not start, shows no usable picture or
ignores your input, stop and note what happened. A working demo checks the basics on your PC. It does not show that
a retail game works.

## 5. Add your Hot Shots Tennis disc

The library looks like this on a first start:

![The empty library: the card Add your first game with the buttons Start setup wizard and Choose a disc image, and the two demos below it](media/launcher-first-start.png)

On an empty library, use the setup wizard:

1. Choose **Start setup wizard**.
2. On **Set up your first game**, choose **Get started**.
3. On **Developer mode**, leave the switch off and choose **Continue**.
4. On **Choose your disc image**, choose **Choose a disc image** and pick your `.iso`. You can also drop the `.iso`
   onto this page. Nakagawa reads the disc and opens **Check the disc**.
5. Check the title and disc ID. Use **Hot Shots Tennis: Get a Grip**, **UCUS98701**. A **Known game** or **On the list**
   badge means the player recognizes the disc; it does not identify the tested revision. If you see **Not tested yet**,
   **Not recognized**, or a different ID, do not assume this walkthrough applies.
6. Choose **Copy files and continue**. Wait while **Copying the game's files** is open. When copying succeeds, the
   library opens with the game's card.

**If the library already lists games**, open **Add a disc image you own** and choose **Choose a disc image**.
On an empty library you can use the **Choose a disc image** button instead. You can also drop the `.iso` onto either
library view. On **Game found**, check the title and **UCUS98701**, then choose **Add to library**. On a fresh copy
of this supported disc the player opens **Copying the game's files** first. Then the game's page opens.

The player finds the game from the disc's `PARAM.SFO` and decrypts the game's encrypted program files from your own
disc, on your PC. You do not need to extract the ISO or supply an `EBOOT.elf` for this disc. If it names a file it
cannot decrypt, stop and keep the message
([what the player does](YOUR_OWN_GAMES.md#what-the-player-does-automatically)). This disc check is separate from the
ZIP checksum in section 2.

### In a newer build

A build made after v0.1.0 opens **Welcome to Nakagawa** at its very first start. **Try a demo**, when shown,
opens a demo's page. **Look around** opens the library, and **Add a game** starts the setup:

1. Choose your disc image, then check its title and disc ID as in steps 4 and 5 above.
2. Choose **Build game**. **Skip** adds the game without building it.
3. While the game builds, choose how your games look, press the button you want to confirm with if a controller is
   connected, choose a nickname and the games' language, and say whether you want to hear about newer versions.
4. On the last page, choose **Play** when the build is ready, or **Go to library** and let it finish there.

In an empty library, **Start setup wizard** opens the same setup.

## 6. Build, play and use the controls

1. Open the game's page: choose its card, if the page isn't open yet. If the button reads **Checking build**,
   wait for the check to finish.
2. Choose **Build game** or **Rebuild game**, whichever the game's page offers. If it already offers **Play**,
   skip the build.
3. If you started a build, wait for it to finish. Choose **Play** when available.

Once the game is built, its page shows **Ready** and **Play**:

![The page of Hot Shots Tennis: Get a Grip, marked Ready, with the Play button, the play mode, Saves and Cheats](media/launcher-game-page.png)

Hot Shots Tennis belongs to its publisher. The picture is here to show the page. This repository contains no game
data, and you need your own copy of the game.

The v0.1.0 Windows ZIP includes the build tools. If **Download the build tools this game needs?** appears on a
copy without bundled tools, review the download and choose **Download** to proceed, or **Cancel** to stop.
The build starts after **Installing build tools** finishes. If you expected bundled tools, check that you extracted
the whole ZIP first. If preparation stops, keep the error text.

While a build runs, its card has one button, **Cancel build**. It asks **Cancel the build?**
first. Choose **Keep building** to continue. A cancelled build can't be
resumed. When the build ends and its check passes, the player returns to the game's page.

If the build stops, the player shows **Couldn't finish building** with **Back to library**, **Try again** and
**Copy details**. Choose **Try again** to build again. If it stops again, choose **Copy details**: it puts a short
report on the clipboard, including the stage that failed, and sends nothing anywhere. When you ask for help,
[share only the relevant lines](../.github/SUPPORT.md) after removing private details.

After the tools install, **Rebuild all** continues in the background, even while an error card is open;
the PC stays awake while it builds. A queued failure is marked at once, while its card, any build-check
card or screen, and the end of the build tools download wait for the open card to close. Waiting cards
appear one at a time, with the newest result for each game. During disc setup, its screen stays up and
a queued start-error card waits until you return to the library.

The default controls the game receives follow the PSP's buttons:

| PSP control | Keyboard | Controller |
| --- | --- | --- |
| Analog stick | **I** up, **K** down, **J** left, **L** right | Left stick |
| D-pad | Arrow keys | D-pad |
| Cross | **X** | Bottom face button |
| Circle | **Z** | Right face button |
| Square | **A** | Left face button |
| Triangle | **S** | Top face button |
| L / R | **Q** / **W** | Left / right shoulder, or the matching trigger |
| Start / Select | **Enter** / either **Shift** | Start / Back (Options / Create on PlayStation, Plus / Minus on Switch) |

The arrow keys are the D-pad; **I/K/J/L** are the analog stick. Open **Settings**, then choose
**Controller and keyboard** to check or change the library mappings. A game can also have its own mappings. The
pause menu's **Controls** page lists what the running game uses. The game's prompts follow the PSP's button names,
so use the table to find the key. On a PlayStation-style pad the face buttons are named Cross, Circle, Square and
Triangle, and the shoulders L1 and R1. The touchpad click and the Mic button do nothing in a game unless you bind them
in **Controller and keyboard**.

On Windows, an Xbox pad's **Share** button does not reach Nakagawa, and neither do an Xbox Elite Series 2's paddles as
buttons of their own, so you cannot choose them in **Controller and keyboard**. To use the paddles of an Elite Series 2, give each one a job in Microsoft's Xbox
Accessories app, in a profile you switch to with the pad's Profile button:

- Give the paddle another controller button. Nakagawa then sees that button.
- Give the paddle a keyboard key, such as **Q**, which is the PSP's L button by default. For a job of its own, use a key
  that is not in the table and choose it in **Controller and keyboard** under **Keyboard**. Microsoft says keys work on
  a PC only over the USB cable or the Xbox Wireless Adapter.

Microsoft's [Elite Series 2 page](https://support.xbox.com/en-US/help/hardware-network/controller/get-to-know-elite-series-2)
has the steps. Neither way has been tried with an Elite in Nakagawa yet.

In the launcher, the arrow keys or the D-pad move, **Enter** or the controller's bottom face button selects, and
**Esc** or the right face button goes back. In the library, where there is no page to go back to, it asks instead:
**Cancel** (or going back again) stays, **Leave fullscreen** returns to a window, and **Quit** closes the
launcher. In a window and on Android, only **Cancel** and **Quit** are offered. **Menu select** in
**Controller and keyboard** swaps the two face buttons here and in the pause menu, but not in games.

During normal play, press **Esc**, **F1** or a controller's **Guide** button (**PS** on a PlayStation-style pad,
**Home** on a Switch-style pad) to pause. If the in-game keyboard has the input, finish or close it first. The
controller's **Back** button (**Create** on a PlayStation-style pad) is PSP Select by default, not the pause button.
Choose **Resume** to continue. Use the game's own save feature before choosing **Quit to library**.
If a confirmation opens, choose **Quit to library** again. If the card says **The game is saving** instead, it has
no quit button: choose **Resume**, let the save finish, then quit from the pause menu again.
If the sound, the picture or the controls go wrong, pause and choose **Mark a problem here**, then what went wrong.
It marks the moment in the game's log and sends nothing. Later, **Settings > Problem report** in the library makes a
report that lists your marks first.
If you close the player's own window while a game runs, a box asks **Quit Nakagawa?**. **Cancel** keeps the
game running; **Quit** closes it, and anything since the game's last save is lost. If that box cannot open, the
player shows a notice instead, and the next close quits.
If the game stays on a black screen, return to the player window and open the running game's page. Choose
**Stop game** only if you are ready to lose progress since the last save. The black-screen notice's **Stop game**
button stops the game immediately. If the player opens a confirmation instead, choose **Stop game** again to
confirm.

![The pause menu over a dimmed Hot Shots Tennis match, with Resume, Settings, Controls and Quit to library](media/pause-menu.png)

The match in the picture belongs to the game's publisher. This repository contains no game data, and you need your
own copy of the game.

The game plays its sound on the Windows default output device. If the sound comes from a controller or the wrong
speakers, choose another output device in the Windows sound settings.

### Turn on Ace mode

Hot Shots Tennis has an Ace package that targets one game update per guest VBLANK instead of one every two. At
normal speed that means about 59.94 updates a second instead of 29.97. The button rounds the target to 60.
This is a game-logic target, not a measured frame rate on your PC. Play one match in **Authentic** first.

1. Return to the library and open the game's page. Find **Enhancements**.
2. Press the button that starts **Play mode:** until it reads **Play mode: Ace**. If the library default is
   Authentic, the button starts at **Play mode: Authentic (library default)**. Pressing it once selects
   **Play mode: Authentic**, then **Play mode: Enhanced**, then **Play mode: Ace**.
3. If you want the faster game logic, check that **60 FPS game logic: On** is shown. Wait for the package check.
4. If **Build game** appears for the Ace build, choose it. If it needs **Rebuild game**, use that instead.
5. Choose **Play** when it is available.

To switch back, press the play-mode button until it reads **Play mode: Authentic**, or use
**Play mode: Authentic (library default)** if you keep Authentic as the library default. A valid Authentic
package does not need rebuilding just because you used Ace.

Enhanced and Ace speed up disc loading while the game is silent. Authentic uses the normal disc timing model.
To turn this off for one game, choose **Enhanced options > Advanced > Loading speed > Off** on its page.

## 7. Find and protect your saves

Close the game, open its card, and choose **Saves**. On Windows, **Open save folder** shows the folder
Nakagawa manages. If it cannot open the folder, read the message and leave the saves in place.

Close all Nakagawa windows and games before copying files. Keep the backup outside both program folders:

- **Default Windows:** Paste `%LOCALAPPDATA%\Nakagawa` into File Explorer's address bar. Copy the whole
  `Nakagawa` folder, including `saves` beside `data`.
- **Portable:** Copy the whole `bin\data` folder beside the player.
- **Custom data folder:** If you use `--user-data-root`, copy the folder you gave that option.

A version that uses per-game saves normally keeps this game's saves under `saves\UCUS98701\PSP\SAVEDATA`
inside that backup. In v0.1.0, a ready shared stick uses `saves\Memory Stick\PSP\SAVEDATA`, which can also
hold saves from other games. If you use `SR_MEMSTICK`, look under `PSP\SAVEDATA` in the folder you chose.
**Open save folder** does not follow that setting. Back up a custom stick outside the profile separately.

## 8. Update without leaving your data behind

**Updating from v0.0.4 or older:** close the old player, then extract v0.1.0 into a new folder. It finds your
library, saves and settings in your per-user data folder, and **Rebuild all** queues games built by an older
version. A portable copy (one with `portable.txt` beside `nakagawa_player.exe`) keeps them in its own `bin\data`
folder instead. A new folder does not find them: follow [portable mode](SETUP.md#portable-mode-portabletxt)
before you start the new version. Keep the old folder and a separate backup until the new player can start your
games without the old folder and load the saves you expect. To look for a newer release, open **Settings**. On the
**Updates** row, choose **Check for updates** to open the Updates card and ask GitHub whether a newer release is
available. Wait for the result. If the check failed, choose **Check again** to retry.

If this is your first copy of Nakagawa, or the card says **You have the newest version.**, stop here: the rest of
this section is for moving to a newer release.

The steps in full:

With both players and games closed, make the backup above, check the ZIP (section 2), and extract it into
a new program folder. Before opening it:

- **Default Windows:** Both versions normally use `%LOCALAPPDATA%\Nakagawa` for the same Windows user.
  A new program folder does not separate the saves.
- **Portable, without a data-folder option:** Copy `portable.txt` and the whole `data` folder from the old
  `bin` to the new `bin`. Check that you have `bin\data`, not `bin\data\data`.
- **Custom data folder:** For an in-place update, use the same full path with `--user-data-root`. To test
  on a copy, put the backup's contents in an empty folder and point the option at it. If the backup has
  `saves`, it belongs directly inside that folder.

If you use `SR_MEMSTICK`, copying the profile does not isolate the stick. To test on a writable copy of
that stick, open PowerShell from the new player's `bin` folder and start the player in that same window:

```powershell
$env:SR_MEMSTICK = 'C:\path\to\test-stick'
.\nakagawa_player.exe
```

Replace the example path with the full path of the copied stick folder, not its `PSP\SAVEDATA` subfolder.
If you also use `--user-data-root`, include that option with the full path of the intended profile. If
you cannot point the player at the stick copy, skip the isolated test rather than starting the game
against the original. Keep the backups.

Whenever these steps tell you to reopen or relaunch the new player, use the same launch command and
options. If you are testing on a copied stick, set `SR_MEMSTICK` to that copy in PowerShell before each
launch. Do not reopen from a shortcut or by double-clicking the player for that test.

In the new player, check **About** before starting a game. It should show the intended data folder, such
as the new `bin\data` in portable mode. **About** does not check `SR_MEMSTICK`.

Nakagawa tries to set up the shared stick if needed before starting a built game that uses it.
It leaves the original folders in place. If a save problem stops the game, choose **Copy details** while
the card is open. Paste the copied text into Notepad and look up the reason in [Failure codes](FAILURE_CODES.md#run).
Then choose **Back to library**. Keep the save folders and your backup. If **Start without these saves**
appears, leave it alone if you need those saves now.

Look for a checkpoint you remember on the game's own load screen. If it is missing, close the game
without choosing to save. Keep the save folders and backups. A file on the **Saves** page does not tell
you what the game loaded. If the first copy skipped a save, close the game and open its **Saves** page in
the new player. If **Bring in** appears, check the name and the proposed result, then choose **Bring in**
again only if it is the save you want. It looks in this player's own save folders, not an external backup.
If it is missing, do not overwrite the active save to make it appear.

If **Kept copies** appears, it lists this game's surviving first-copy entries and any save you
[set aside](SETUP.md#your-saves-the-shared-memory-stick). They are not the active saves. Leave `saves\Kept copies` in place until you have
checked your separate backup. It can also hold later **Bring in** copies that the heading does not list.

**Going back?** Progress made on the shared stick stays there. Follow [the rollback steps](SETUP.md#your-saves-the-shared-memory-stick)
before trying an older player. See also [Windows updating](SETUP.md#install-update-and-uninstall-windows).

**Portable disc paths:** Keep the old program and your backup until the new copy loads the checkpoint
you expect. Its library can still point into the old folder even if its card appears. Keep the original
`.iso` outside both program folders and check the paths before retiring the old copy.

If a copied game still points into the old folder, close the player, open PowerShell in the **new `bin` folder** and
prepare the disc into the new data root. Replace the example path with the full path of your retained `.iso`:

```powershell
$Iso = 'C:\path\to\your\HotShotsTennis.iso'
$NewData = Join-Path $PWD 'data'
$StageOptions = @{
    FilePath = Join-Path $PWD 'nakagawa_player.exe'
    ArgumentList = ('--stage-only --iso="{0}" --user-data-root="{1}"' -f $Iso, $NewData)
    Wait = $true
    PassThru = $true
    NoNewWindow = $true
    RedirectStandardOutput = Join-Path $PWD 'stage-output.txt'
    RedirectStandardError = Join-Path $PWD 'stage-errors.txt'
}
$StageProcess = Start-Process @StageOptions -ErrorAction Stop
Get-Content -LiteralPath .\stage-output.txt
Get-Content -LiteralPath .\stage-errors.txt
'Exit code: {0}' -f $StageProcess.ExitCode
if ($StageProcess.ExitCode -ne 0) { throw 'Preparation failed. Keep the old installation and both stage logs.' }
```

The command waits for the player to finish, then shows its output, its error text and its exit code, and keeps them
in `stage-output.txt` and `stage-errors.txt` in the new `bin` folder. Require all three of **`Exit code: 0`**,
**`STAGING_RESULT status=PASS`** and a **`STAGED_ROOT`** path inside the new `bin\data`; then reopen the new player
and build the game there. If any of them is missing, keep the old folder.

Before retiring an old portable copy, check the new library's image, source-image and prepared paths. With both
players closed and your separate backup intact, temporarily rename only the old program folder if it is
separate from the new one. Relaunch the new player, check **About**, and load the save you expect. If anything
is missing, close the player, restore the old folder's name and keep both copies.

## Other platforms

These steps use the published Windows ZIP. On Linux, see the
[v0.1.0 release notes](RELEASE_NOTES_v0.1.0.md#linux-x64-archive-experimental);
the ZIP, Windows build-tools download and Windows paths above do not apply there. For the Android Experimental
route, see the [v0.1.0 release notes](RELEASE_NOTES_v0.1.0.md#android-arm64-experimental). The launcher APK does not
include the demos or a compiler. The Android route builds on a PC first. It is not a verified retail play guide for a
physical Android device.

## If you need help

Note the Nakagawa version, whether you use portable mode, the disc ID, the step you reached and the exact message.
Look over paths and other personal details before you share a report, and do not attach the ISO, extracted game files
or saves to a public issue. Use the [issue tracker](https://github.com/Jstar269/Nakagawa-Recomp/issues) or
[Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions).
