# Your first game on Windows

Status: CURRENT. This guide takes you from the Windows download to a first session of Hot Shots Tennis: check the
download, try a demo, add your disc, build, play and find your saves.

The download is the latest release, **v0.0.4**. `main`, the development version toward v0.1.0, has changes the v0.0.4
ZIP does not: this guide marks them **On `main`**. There is no v0.1.0 download yet, so a step that says "On `main`"
applies to a build you make from source or a later release, not to the v0.0.4 ZIP
([release notes](RELEASE_NOTES_v0.0.4.md)).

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

You can try the included demos without a game. The PSP's own fonts are optional: Nakagawa uses stand-in fonts, and
**Settings > PSP fonts** is where you import your own later.

## 2. Download and check the ZIP

1. Open the [Releases page](https://github.com/Jstar269/Nakagawa-Recomp/releases) and the **v0.0.4** release.
2. Download `nakagawa-recomp-0.0.4-windows-x64.zip` and `nakagawa-recomp-0.0.4-windows-x64.zip.sha256`, and keep them
   in one folder. The `nakagawa-recomp-<version>-prerequisite-sources.zip` file (the sources of the build tools the
   player ZIP carries), its `.sha256` and GitHub's **Source code** archives are not the player.
3. In File Explorer, open that folder, type `powershell` in the address bar and press Enter. Run:

   ```powershell
   (Get-FileHash -LiteralPath .\nakagawa-recomp-0.0.4-windows-x64.zip -Algorithm SHA256).Hash.ToLower()
   ```

4. Open the `.sha256` file in Notepad and compare its first long value with the result. For v0.0.4 the release page
   publishes:

   ```text
   c922d1b19848a12131c85d804dd121bb55db39856376dfe5331db020b0957002
   ```

If the values differ, delete the ZIP and download it again; do not run that copy. A match shows the download is the
file the project published. It does not show that a program is harmless.

For a later release, use that release's own file name and checksum. The
[release notes](RELEASE_NOTES_v0.0.4.md#checking-your-download) also check every extracted file, and give the build
attestation check for `nakagawa_player.exe`. That check needs the GitHub CLI; playing does not.

## 3. Extract and start

Right-click the checked ZIP, choose **Extract All** and pick a new folder you can find again. The ZIP includes
thousands of small files, so this can take a few minutes. Wait for Windows to finish extracting them.

Open the new folder, then its `bin` folder, and start `nakagawa_player.exe`. Leave the other extracted files where
they are ([Install, update and uninstall](SETUP.md#install-update-and-uninstall-windows)).

The player is not code-signed, so Windows SmartScreen may show a warning the first time. That warning is about the
missing publisher signature. Do the checks in section 2 first, and do not turn SmartScreen off. If your antivirus
program reports or quarantines a file, stop and follow the [README's guidance](../README.md#download) on a
detection; it is not the same thing as the SmartScreen warning.

**Normal or portable.** By default the library, settings and saves live in your Windows profile (section 7). To keep
them beside this copy of the program instead, close the player and create an empty file named `portable.txt` in
`bin`, next to `nakagawa_player.exe`. In File Explorer, turn on **View > Show > File name extensions** and check that
the name is exactly `portable.txt`, not `portable.txt.txt`. The data root is then `bin\data`, not a `data` folder
beside `bin`. Adding or removing the marker chooses a different data folder and does not move what is in the other
one. **About** shows the data folder in use and says when it is the portable one
([portable mode](SETUP.md#portable-mode-portabletxt)).

## 4. Try a demo before you add a disc

The player starts on its library. The player shows its buttons and headings in capital letters; this guide writes
them as the player's text has them, so **Test this PC** appears as TEST THIS PC. In the library's **Test this PC**
row, open a **Showcase demo** and choose **PLAY**. The demos come with the Windows release ZIP and need no game
([`SHOWCASE.md`](SHOWCASE.md)). If you opened the setup wizard, **Skip to library** on its first page returns to the
library.

- **3D cube:** **I/J/K/L** or the controller's left stick turn the cube, **X** or the controller's bottom face button
  plays a tone, and **Enter** or the controller's Start button ends the demo.
- **Breakout:** the left and right arrow keys, **J/L** or the controller move the paddle. **X** plays a tone, and
  restarts after you lose. **Enter** saves the high score and exits.

You should see the picture, hear the tone and be able to steer. If a demo does not start, shows no usable picture or
ignores your input, stop and note what happened. A working demo checks the basics on your PC. It does not show that
a retail game works.

## 5. Add your Hot Shots Tennis disc

On an empty library, use the setup wizard:

1. Choose **Start setup wizard**.
2. The wizard has four steps: **Welcome**, **Options**, **Game** and **Verify**. On Welcome choose **Get started**. On
   Options, leave **Developer mode** off (it starts off) and choose **Continue**.
3. On Game, choose **Choose a disc image** and pick your retained `.iso`, or drop the `.iso` onto the window. The
   wizard reads the disc and moves on to Verify by itself.
4. On Verify, check that the disc ID tag reads **UCUS98701**, the title is Hot Shots Tennis: Get a Grip and the
   badge reads **Known game**. If the ID differs, or the badge reads **Not tested yet** or **Not recognised**, this is
   not the tested disc.
5. Choose **Copy files and continue** and wait while the badge reads **Copying files**. When the copy is done, the
   player shows the library with the game's card; there is nothing more to choose.

**If the library already lists games**, choose the **Add a disc image you own** card and pick your `.iso`, or drop
the `.iso` onto the library. The empty library's **Choose a disc image** button does the same. This way skips the
wizard: the player opens the disc's own page. Check that it reads **Game found**, with the disc ID **UCUS98701** and
Hot Shots Tennis: Get a Grip, then choose **Add to library**. The player then copies the game's files on the
wizard's Verify page (**Copying files**) and shows the library with the game's card, as in step 5.

The player finds the game from the disc's `PARAM.SFO` and decrypts the game's encrypted program files from your own
disc, on your PC. You do not need to extract the ISO or supply an `EBOOT.elf` for this disc. If it names a file it
cannot decrypt, stop and keep the message
([what the player does](YOUR_OWN_GAMES.md#what-the-player-does-automatically)). This disc check is separate from the
ZIP checksum in section 2.

## 6. Build, play and use the controls

Open the game's card, choose **BUILD PACKAGE**, and when the page offers **PLAY**, choose it. The first build takes a
while, and the page shows each stage. The release ZIP carries the tools the build needs. If a build-tools prompt
appears, check that you extracted the whole ZIP. If preparation or the build stops, keep the stage name and the error
text; do not treat the game as ready.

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
| Start / Select | **Enter** / either **Shift** | Start / Back |

The arrow keys are the D-pad; **I/K/J/L** are the analog stick. **Settings > Controls** shows and changes the
mappings, including a set for one game, and an existing custom mapping can differ from this table. The pause menu's
**Controls** page lists what the running game uses. The on-screen prompts in the game follow the PSP's button names,
so use the table to find the key.

**Esc**, **F1** or the controller's **Guide** button asks for the pause menu, and **Resume** continues. Save with the
game's own save feature before **Quit to library**: anything the game has not saved is lost. If a game stays on a
black screen, go back to its library page and choose **Stop game**.

### Turn on Ace mode

We recommend Hot Shots Tennis because its Ace package targets one game update per guest VBLANK instead of one
every two. At normal speed that means about 59.94 updates a second instead of 29.97. The button rounds the target
to 60. Your PC may run the game more slowly. Ace also includes the Enhanced picture options.
The player starts in **Authentic** by default. Play one match that way first to check the game works on your PC,
then follow these steps to turn on Ace.

1. Quit to the library and open the game's page. Scroll down to the **Enhancements** card; it sits below
   **What to expect**, under the **PLAY** button.
2. Choose **PLAY MODE: AUTHENTIC (LIBRARY DEFAULT)**. Each press moves to the next mode: Authentic, then Enhanced,
   then Ace. Stop when it reads **PLAY MODE: ACE**. A **60 FPS GAME LOGIC: ON** button appears beside it.
3. The badge at the top changes to **NEEDS SETUP**, and the package card says the enhanced runtime package is
   missing. That is expected: Ace is a second build of the game. Choose **BUILD PACKAGE**. It compiles only the parts
   that differ and reuses the rest; in our run on 2026-12-10 it compiled 43 of 184 parts and took about nine minutes
   on a busy 24-thread PC. Then choose **PLAY**.

The **READY** badge means the Ace package is ready to play. To switch back, press **PLAY MODE** until it reads
**AUTHENTIC (LIBRARY DEFAULT)**. The player keeps the first package, so you can play again without a rebuild.

## 7. Find and protect your saves

After you close the game, open its card, choose **Saves**, then **Open save folder**.

On a normal Windows profile, settings, saves and logs are under `%LOCALAPPDATA%\Nakagawa`, and the library and built
games are in its `data` folder. You can paste `%LOCALAPPDATA%\Nakagawa` into File Explorer's address bar.

- **v0.0.4:** the game's Memory Stick is `%LOCALAPPDATA%\Nakagawa\saves\UCUS98701`, with its saves in
  `PSP\SAVEDATA` below it.
- **On `main`:** Windows games share one Memory Stick, and the saves are in
  `%LOCALAPPDATA%\Nakagawa\saves\Memory Stick\PSP\SAVEDATA`, which also holds other games' saves. **Open save
  folder** opens that folder ([the shared Memory Stick](SETUP.md#your-saves-the-shared-memory-stick)).

In portable mode, replace `%LOCALAPPDATA%\Nakagawa` with the copy's `bin\data`. For example, v0.0.4 saves are in
`bin\data\saves\UCUS98701\PSP\SAVEDATA`.

To back up, close the player first, then copy the whole `%LOCALAPPDATA%\Nakagawa` folder (or the whole `bin\data`
folder in portable mode), so the copy holds the library, settings and saves. Keep it outside both program folders.

## 8. Update without leaving your data behind

Close the game and every Nakagawa window, back up your data (section 7), check the new ZIP (section 2) and extract
it into a **new program folder**. Keep the old folder and the backup until the new copy has built or started the game
and loaded the save you expect. A normal profile uses the same data folders as before: on Windows both copies use
`%LOCALAPPDATA%\Nakagawa`, so a new program folder does not get saves of its own
([updating](SETUP.md#install-update-and-uninstall-windows)).

**On `main`,** the first start of a built game copies the saves of older per-game folders, v0.0.4's included, onto the
shared Memory Stick and leaves the old folders as they are. If a card about your saves stops the game from starting,
choose **Back to library**. Keep the save folders and your backup in place. The card's title says what stopped
it, for example **Not enough space for your saves** or **Saves from a newer Nakagawa**, and
[Failure codes](FAILURE_CODES.md#run) says what helps for each. Use **Copy details** if you need help. Do not
choose **Start without these saves** if you need those saves now. After a successful upgrade, the game saves on
the shared Memory Stick, and that progress is not copied back into the old folders. A v0.0.4 player starts its
games from the old folders only, so going back to v0.0.4 shows the saves as they were before the update. The
progress made on `main` is not lost: it stays on the shared Memory Stick
([before you go back](SETUP.md#your-saves-the-shared-memory-stick)).

**Portable mode.** Before you start the new copy, copy both `portable.txt` and the whole `data` folder from the old
`bin` folder to the new `bin` folder. Open **About** in the new player and check that it names the new copy's data
folder. A copied library can still point at disc images or prepared files in the old folder, so seeing the game's
card is not enough to delete the old copy. Keep your original `.iso` outside both folders.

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

Before you delete an old portable copy, rename its folder, start the new player, launch the game and load the save
you expect. If anything is missing or will not build or play, give the old folder its name back and keep it while you
sort it out. Keep your separate backup even after that check.

## If you need help

Note the Nakagawa version, whether you use portable mode, the disc ID, the step you reached and the exact message.
Look over paths and other personal details before you share a report, and do not attach the ISO, extracted game files
or saves to a public issue. Use the [issue tracker](https://github.com/Jstar269/Nakagawa-Recomp/issues) or
[Discussions](https://github.com/Jstar269/Nakagawa-Recomp/discussions).
