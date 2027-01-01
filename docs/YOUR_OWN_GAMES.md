# Playing your own games

Status: CURRENT. This guide explains what the native player needs to play a PSP
game you own, what it does for you, and its current limits.

> **Which version is this?** These pages describe the development version (`main`), so a feature described here may be newer than the latest release. To read the pages as they were at a release, pick that release's tag in the branch menu on GitHub, for example [`v0.1.0`](https://github.com/Jstar269/Nakagawa-Recomp/tree/v0.1.0/docs).

## Status of retail games

Nakagawa Recomp never downloads games, keys, firmware or fonts. You bring your own.

A game the maintainer has tested on a documented route keeps exactly the status its recorded evidence supports, as listed in [`COMPATIBILITY.md`](COMPATIBILITY.md). Any other retail game is:

- **Experimental**, if someone has seen it start or run but the maintainer hasn't checked it; or
- **Untested**, if no one has reported on it.

Importing a disc doesn't change its status. On the library card and the title page, a game no one has reported on reads **UNTESTED** and one someone has seen start reads **EXPERIMENTAL**; the **Game found** card says **NOT TESTED YET** for both. Neither word means anyone knows yet how well it runs, and once the game's package is built its card reads **READY**.

## What you need

- **Windows 11 x64** with a Vulkan-capable graphics card and current GPU drivers is the published player route.
  The [Linux x64 development player](LINUX_DEVELOPMENT.md#the-player-on-linux) and the
  [Experimental Android app](ANDROID_DEVELOPMENT.md) have their own setup and limits. A Windows disc result
  does not establish compatibility on those platforms.
- **A disc image of a game you own, as an uncompressed `.iso`, or the**
  **`EBOOT.PBP` of a PSN release of a UMD game.** The player also takes
  a compressed `.cso`, `.zso` or `.chd` image. The project doesn't make or supply images. Whether you may make an image of
  a disc, or of a digital purchase, depends on where you live and on the terms
  you accepted. Check both. Nakagawa Recomp never downloads games and contains no
  game data. Don't use copies you don't own.
- **For supported encrypted discs, the player can decrypt the game's program files locally.** If the
  built-in check stops, follow the reason shown by the player. If the player cannot handle the file's
  encryption, you can supply a usable decrypted copy from your own disc (see
  [Encrypted games](#supplying-unencrypted-files)).
- **PSP system fonts (optional, recommended for in-game text).** To see a
  game's text in the PSP's own lettering, copy the Sony font files (`.pgf`)
  from your own PSP's `flash0:/font/`. They are plain files; Nakagawa reads them
  from a local folder as they are and decrypts nothing. The project
  doesn't include, share or upload them. Connect your PSP by USB as [Copying the fonts from your PSP](SETUP.md#copying-the-fonts-from-your-psp)
  describes and choose **GET FONTS FROM MY PSP** in **Settings > PSP FONTS**, or
  copy them to a folder and choose **CHOOSE FONT FILES** there. From a source
  checkout, `python tools/nk_cli.py fonts import <folder>` does the same; the
  release ZIP has no `python` on `PATH`, so use the Settings page there.
  If two files cover the same slot, the command takes `--choose <slot>=<file>`
  (slots: `japanese`, `latin`, `korean`), and
  `python tools/nk_cli.py fonts status` shows the result. Without them, Nakagawa uses open
  replacement fonts that the project builds with its own converter
  (`tools/ttf2pgf.py`, [#313](https://github.com/Jstar269/nakagawa-recomp/issues/313)).

Before you add a game, you can check that Nakagawa runs on your PC. When the
showcase demos come with your copy of the player, the library lists them in
their own **Test this device** row, apart from your games. On Windows,
[Your first game](FIRST_GAME.md) checks the download and tests the demos, with
the keyboard and controller controls; [`SHOWCASE.md`](SHOWCASE.md) has the demos' own detail.

What to expect: for the Windows walkthrough, use [Your first game](FIRST_GAME.md).
Adding an image identifies the disc and prepares it; the
[compatibility record](COMPATIBILITY.md), not a successful import alone, says
how far a game is known to run. **BUILD GAME** recompiles the game while you
watch, and **PLAY** starts it once the package checks out. For most retail discs the
player first decrypts the game's program from your own disc, on your PC. Building needs a
toolchain: CPython, GCC and GNU Make. The full Windows release ZIP carries its pinned tools.
On Windows, a build that supports the optional tool download can ask for consent when tools are missing.
Linux uses the system tools instead ([`SETUP.md`](SETUP.md)). Many games still stop at a
named limit, when the package is built or when the game first starts
([whole library](COMPATIBILITY.md#whole-library)).

## What the player does automatically

1. Add the ISO: drag it into the player window, or click **START SETUP WIZARD**
   (on an empty library) or the **Add a disc image you own** card at the end of
   your games. Re-adding the same image can reuse the files already unpacked from it.
   If you move a disc image and add it again, the player and `bringup` keep one card once
   the checksums match. Two images with the same disc ID but different checksums keep separate cards.
2. The player reads the disc's own `PARAM.SFO` to find the game's title and disc ID.
   When it starts, the player also loads every title manifest in `<user data>/manifests`
   (up to 8, in alphabetical order), so a game described by a manifest you added
   is recognized without extra options.
3. It checks the game's program file:
   - An **unencrypted** program, including a disc that carries an unencrypted
     `BOOT.BIN`, is picked automatically. Homebrew and the project's showcase
     demos are in this group.
   - An **encrypted** program is decrypted from your own disc on your PC, into
     the game's folder (`<user data>/titles/<DISC_ID>/decrypted/`). If a file can't
     be decrypted, the game card says which one and why, and an `EBOOT.elf` you
     put in that folder later is picked up automatically when you build.
4. Once an unencrypted program is available, click **BUILD GAME**
   (or **REBUILD GAME** when the package is out of date).
   - If the manifest reads BSS metadata from the disc's `~PSP` program header,
     `build-package` takes it straight from the disc image; you don't need to
     provide a separate header file.
   - The finished package carries the decrypted modules it was built against in
     `<package>/modules`, and the launcher sets `SR_MODULE_DIR` to point there,
     so it can find those modules. Keep the game's source image and any prepared files the library still uses.
   - A run starts at the game's declared fallback entry when it has one
     (`runtime_bindings.fallback_entry`), or else at the program's entry point.
   - The player recompiles the game, shows each stage, and turns on **PLAY** when the
     package is ready. If it meets something it can't handle yet, the build stops
     with a message that says what is missing and which issue tracks it. It never
     pretends a build succeeded.

### Betas and other non-retail discs

A retail disc's `PARAM.SFO` names it with a retail disc ID: `U` then `C` or `L`
(a UMD), or `NP` (a PSN release), then two letters and five digits. Betas,
prototypes and discs built with an SDK placeholder ID carry something else, for
example a 12-character ID. Nakagawa accepts such a disc and labels it
**Beta / unofficial** on its library card, its title page and its **Game found**
card.

- **The rule.** The disc's `DISC_ID` must be 1 to 31 printable ASCII
  characters, or the disc is refused. Dashes, underscores and spaces are dropped
  and letters upper-cased. A retail ID (or one of the project's own `TEST`
  fixture IDs) is the disc's key, as before. Any other ID makes the disc
  non-retail.
- **The key.** A non-retail disc is named by its contents: SHA-256 over the tag
  `nakagawa-non-retail-disc-key-v1` (with its NUL), then the bytes of
  `PSP_GAME/PARAM.SFO` and of `PSP_GAME/SYSDIR/EBOOT.BIN`, each preceded by its
  length as a little-endian 64-bit number. A prototype disc whose `EBOOT.BIN` is
  empty or all zeros and which has a `PSP_GAME/SYSDIR/BOOT.BIN` file (1 byte to
  512 MiB, whatever it holds) gets a key that also covers `BOOT.BIN`, after
  `EBOOT.BIN` and in the same form, under the tag
  `nakagawa-non-retail-disc-key-v2`; two such builds that differ only in
  `BOOT.BIN` get two keys. Only the disc's layout chooses the tag, never whether
  `BOOT.BIN` is a program Nakagawa can run, so no change to that check moves a
  disc to another key. The first eight bytes of the digest,
  modulo 26³ × 10⁵, become three letters and five digits after an `X`, for
  example `XRQY66517`. No retail or test ID starts with `X`, so the key never
  meets another disc's ID, and the same disc always gets the same key. Two
  different non-retail discs share a key with a chance of about one in
  1.76 billion; for a library of 100 of them, about 3 in a million. The key is
  what the library, `packages/<key>` and `titles/<key>` use.
- **Prototype discs added before the v2 key keep their key.** A library entry
  records which kind of key it holds (`disc_key_version`: `1` or `2`; an entry
  written before this field existed counts as `1`). An entry made under the v1
  key goes on being found, opened, built, updated and removed under that key,
  with its packages, saves and folders where they are, and a title manifest you
  keep under the v1 key goes on matching it. Adding the same disc again uses an
  entry that holds its v2 key if there is one, else one that holds its v1 key, so
  it finds that entry rather than adding a second one; only a prototype disc with
  neither gets a new entry, under the v2 key. An entry of one kind never stands
  for the other, and no entry, package, title folder or save is renamed, moved or
  deleted. A compressed disc image is expanded into `discs/<key>` under the key
  its entry holds, by the player and by `nk_cli.py` alike (it reads the
  `library.json` in its data folder), and an expansion made earlier under the
  disc's other key moves there, so removing the title removes the expansion too.
  A move that cannot finish is named and leaves the expansion where it was, and
  the folder it leaves is removed only while nothing else is in it.
- **What stays as it was.** An old entry under the v1 key and a sibling build
  that differs from it only in `BOOT.BIN` have the same v1 key, so the library
  still treats them as one entry; remove the entry and add each disc again to
  separate them. A Nakagawa from before this rule drops `disc_key_version` when
  it saves the library, and a v2 entry is then refused by name as a different
  disc until the disc is added again.
- **The disc's own ID** stays as it is. `python tools/nk_cli.py inspect <iso>`
  shows it beside the key (`sfo_disc_id` in `--json`). Nakagawa never changes the
  disc's `PARAM.SFO` or any other file on it.
- **Fail closed.** A non-retail disc without a readable `EBOOT.BIN` (or with an
  empty one and no `BOOT.BIN`) cannot be told apart from other discs and is
  refused, as is a disc without a usable `PARAM.SFO`. When `EBOOT.BIN` is empty
  or all zeros and `BOOT.BIN` is what cannot be read, the refusal names
  `BOOT.BIN`; that includes a truncated copy whose `BOOT.BIN` lies past the end
  of the image. Such a copy could not start a game before either (no executable
  could be chosen); an entry it has in the library can still be removed. A library record whose `disc_key_version` is not 0, 1 or 2 stops
  the bring-up as `LIBRARY_RECORD_INVALID`, naming the record and the field.

A beta added before this rule existed, under an ID like `ABCD12345`, now reads
with its `X` key, so its old library entry reports a different disc. Add the
disc again; the new entry carries the label.

## Supplying unencrypted files

When the player checks a disc you added (when you add it, on Check again, and
before BUILD GAME), it decrypts the disc's encrypted `EBOOT.BIN` and
encrypted modules on your PC, the way PPSSPP does, with the public game key
tables it carries. Each decrypted file goes into the per-title folder below
only after it checks out as a valid PSP program. Nothing is downloaded or
uploaded, and nothing leaves your PC. Nakagawa never reads a key file, and for
now it is built to refuse PSP system software: it refuses those files by tag, by form
and, in a disc image, by path, and carries no key for the kernel, VSH,
updater, Media Engine or system-menu tags on its refusal list
([how](SETUP.md#encrypted-executables)). Using your own firmware on your PC is planned
([Your own firmware](SETUP.md#your-own-firmware)). The library files a game ships in its own folder on the disc
(`libfont.prx`, `psmf.prx` and the like) are part of the game and are decrypted
with it; the same file from anywhere but your disc image is refused. You only
need to put files there yourself when a file can't be decrypted.

This is not legal advice. Laws on decrypting and copying games differ by
country. Check the rules where you live.

When you do, put the unencrypted files in the game's folder that the player shows
on the game card:

```text
<user data>/titles/<DISC_ID>/decrypted/
├── EBOOT.elf        (the game's main executable)
└── <module>.prx     (only modules the player or build says are required)
```

On Windows, `<user data>` is normally `%LOCALAPPDATA%\Nakagawa\data`. The
player looks at `%LOCALAPPDATA%` first, then Windows `FOLDERID_LocalAppData`,
then `%APPDATA%`; it never falls back to the top of your user profile. If the old
`%USERPROFILE%\Nakagawa\data` exists and the current folder doesn't, the player
and Doctor show its exact path so you can move it yourself. A usable file
is a 32-bit little-endian MIPS ELF. It starts with the bytes `7F 45 4C 46`, and the
build tools check that it is a MIPS ELF before using it. A file that starts with
`~PSP` or `~SCE` is still encrypted, and the player will say so. The player
notices the folder on its own the next time it checks the game.

Decrypted game modules can be named either after their file name on the disc
(for example `psmf.prx`) or after their manifest module name (for example
`scePsmf_library.prx`). If a module is missing or isn't a plain decrypted ELF, the
build error message shows both names.

### PS3 HD editions

Some HD editions read extra files from `exdata0:`. Put your own unencrypted files
in `EXDATA/<disc ID>` on the Memory Stick the game uses. Put `EXDATA` beside
`PSP`. A folder set up for PPSSPP works here too.

On Android or a PC, stop the game and choose **Saves > Add a save**. Pick the
folder named after the disc ID inside `EXDATA`. The picker copies up to 4 GiB in total
and 65,536 files and folders. Each file must be smaller than 4 GiB. It leaves an existing copy alone. A folder with
`PARAM.SFO` at the top goes through the usual save checks instead.

The game can read this folder only on an HD disc. The disc IDs are `NPJB40001`,
`NPJB40002`, `NPJB40003`, `ULJM05170`, `ULJM05277` and `ULJM05353`. For the
three Sora games the text in `UMD_DATA.BIN` must also match the HD edition.
If the folder is missing, the log names it once and the game gets “no such
device” (`0x80020321`). A missing file never falls back to the disc.

K-ON! (`NPJB40002`) and the three Sora HD editions double 16-bit texture
coordinates and can use 1024 × 1024 textures. These rules come from PPSSPP.
Tests use synthetic discs and pictures. The games still need checking.

### What an encrypted file reports

A file Nakagawa can't decrypt stops with a named reason, for example:

```text
ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and built-in decryption stopped: KEY_REQUIRED (<detail>). Place a decrypted EBOOT.elf from your own copy in <dir>.
```

`KEY_REQUIRED` means the game uses an encryption the built-in tables don't
cover yet; `MALFORMED_INPUT` and `INTEGRITY_FAILURE` mean the file on the disc
looks damaged or changed. An encrypted module stops the same way with
`ENCRYPTED_MODULE: <name> is encrypted and built-in decryption stopped: ...`.
A plain copy you put in the folder yourself is always used and never replaced.

A PSN release of a UMD game (an `EBOOT.PBP` from the PlayStation Store whose
game is a disc image inside the package) can be added like a disc: pick the
`EBOOT.PBP`. The player turns it back into its disc image once, on this device, in
`<user data>/discs/<DISC_ID>/<DISC_ID>.iso`, checks that the result is a valid
disc image whose disc ID matches the package, and then adds that image exactly as
if you had picked it. The conversion shows progress and can be cancelled. Reusing
a converted image requires a matching source record. Your `EBOOT.PBP` is only read,
never changed. **Remove from library** keeps the converted image in
`<user data>/discs/<DISC_ID>/`, and the decrypted files in
`<user data>/titles/<DISC_ID>/decrypted/`, so adding the game again is quick.
To get the space back, tick **Also delete the decrypted files and disc copy**
in its dialog. Other PSN downloads
(PSP minis and games tied to the PSP that bought them) and PSOne Classics
aren't supported.

### Homebrew

PSP homebrew (programs the community wrote, with no game from a shop in them) is added the same way: pick its
`EBOOT.PBP`. The player accepts unencrypted homebrew, which needs no keys, and signed homebrew, whose encrypted
program it decrypts with the built-in game tables as it does a disc's. The player writes a small disc image
from the package once, on this device, in `<user data>/discs/<key>/<key>.iso`, holding the program and its icon, and
adds that image as if you had picked it. The folder the `EBOOT.PBP` is in comes with it, copied beside the image
(`<key>.ms0`): the program runs from `ms0:/PSP/GAME/<folder>/` on the launch's Memory Stick, so it finds its files.
Desktop packages normally use the [shared Memory Stick](SETUP.md#your-saves-the-shared-memory-stick).
On that stick, Nakagawa refuses to start if the same `PSP/GAME` folder is identified as another program's or
its ownership check fails; the details name the folder and, when its `EBOOT.PBP` gives a title, the program that
has it. The player can copy in missing files from the sidecar on a start.
If a release changes only files beside the program, first back up the original program folder and its saves.
Then copy the changed files into the program folder and pick its `EBOOT.PBP` again. The next start can replace
files it seeded that the program left unchanged, while keeping the files the program changed or wrote.
A release whose program changed is another title, with its own key and
its own library entry. Picked from the same folder as the version before, it takes over that version's `PSP/GAME`
folder the same way: files Nakagawa put there are replaced, and what the program wrote stays. While both versions are
in the library, that folder is shared by both: removing one of them with its saves leaves it, and so does restoring a
backup. A program picked from another folder is another program, even if its `PSP/GAME` folder would have the same
name. A program added
before its folder came along stops with a message asking you to pick it again. Until then Nakagawa can't tell which
folder on the Memory Stick is its own, so removing other homebrew with its saves leaves those folders there.
Keep each program in its own folder, as `PSP/GAME/<folder>/` on a PSP's Memory Stick has it, and named
`EBOOT.PBP` in capitals, the one name a PSP starts a program from; a package with another name is refused with
a message saying so. The key is made from the program and its title, so the same homebrew is
the same game wherever you add it from, and the library shows it as **Beta / unofficial**. It is added from
one folder: the same `EBOOT.PBP` picked in a second folder stops with a message naming the first folder,
when it is known, and what clears the stop, which is removing the title with **Also delete the decrypted files and disc copy**
ticked or, once the title has left the library, **Delete kept copy** on the message. Either way the files the
program wrote on its Memory Stick stay. Two different
programs can, very rarely, get the same key: the second is then refused by name, and nothing of the first
is replaced. Homebrew is
**Experimental**: nobody has checked a program unless [`COMPATIBILITY.md`](COMPATIBILITY.md#homebrew-limits)
says so. Your `EBOOT.PBP` and its folder are only read, never changed.

Some homebrew can't run, and the player says which kind when you pick it: an encrypted program it can't
decrypt, kernel-mode homebrew and custom-firmware plugins (they need the PSP's own kernel), and anything that is
not a PSP program. A program that writes its own machine code while it runs, such as an emulator with a JIT,
starts and then stops at the first jump into that code. A folder too large to copy (over 1 GiB, 4,096 files and folders, or 16 levels
of folders), one that holds a link or a file kept in the cloud, one with a name a PSP's Memory Stick can't hold,
and one that is or holds one of your personal folders (your home folder, Desktop, Documents, Downloads and the
like) is refused when you pick the program. [Homebrew limits](COMPATIBILITY.md#homebrew-limits) lists each kind.

### Supplying title manifests

If your game needs a title manifest of its own (a file that describes the game to Nakagawa), put the `.json` file in:

```text
<user data>/manifests/
└── <manifest_name>.json
```

At startup, the player loads up to eight valid overlays from this folder in filename order.
It matches the `.json` extension case-insensitively. For non-experimental library entries,
`python tools/nk_cli.py build-package` searches for `*.json` in `assets/titles` before this folder, with no
eight-overlay cap. Use lowercase `.json` so both tools can find the file on case-sensitive systems.
Experimental entries require the manifest from their saved profile.

## Authentic limits

Authentic comes close to a PSP, but a few things still differ. The log lists them at the start of each run, in lines
that begin with `AUTHENTIC:`.

**Colours.** With Vulkan, a colour can be one or two steps off in these tests:

- Blending colours — `b-sa-isa`, `b-dc-sc`, `b-idc-isc`, `b-da-ida`, `b-sub-sa-fix`, `b-rsub-sa-isa`.
- Mixing a texture with a colour — `tf-mod-rgb`, `tf-mod-rgb-x2`, `tf-mod-rgba`, `tf-mod-rgba-x2`,
  `tf-dec-rgba`, `tf-dec-rgba-x2`, `tf-bld-rgb`, `tf-bld-rgb-x2`, `tf-bld-rgba`, `tf-bld-rgba-x2`,
  `tf-mod-rgba-1`, `tfa-mod-rgba`, `tfa-bld-rgba`, `tfa-add-rgba`.
- Highlights on a texture — `sp-one`.
- Blending compressed textures — `al-dxt1`, `al-dxt3`, `al-dxt5-a`, `al-dxt5-b`.

**Speed.** The processor and the graphics chip don't keep a PSP's exact timing. `SR_GE_TIMING=1` turns that on for the
graphics chip. Reading from the Memory Stick takes no extra time, and the times for reading a disc are estimates.

When Vulkan can't draw something and the software renderer takes over, the log gives each reason once. Enhanced and
Ace don't write these lines.

## Graphics presets

**Settings > Enhanced > Graphics preset** picks a set of display settings and up to three Enhanced options in one choice. A
preset is used only when a game plays in Enhanced or Ace. In Authentic, a game always draws at the PSP's own 480x272,
because a larger picture also changes what the game can copy from its own screen, such as a save picture. **Resolution**
counts in Enhanced and Ace. **Scaling**, **VSync** and **Game fullscreen** are your own settings in Authentic too,
whatever the preset. Choosing a preset doesn't change any of them. Changing **Resolution**, **Scaling** or **VSync**
yourself, or **Game fullscreen** under Handheld (the one preset that sets it), sets the preset back to **Custom**, which
uses your settings everywhere.

Up to v0.1.0, Authentic used your **Resolution**. If you played in Authentic at 2x or more, the update moves the library,
or the one game, to Enhanced at that resolution with everything else off, so the game is drawn as before. If you had
chosen a graphics preset and only one game moves, that game also takes the preset's **Scaling**, **VSync** and **Game
fullscreen**. In Enhanced, Tab and F9 fast-forward a game, which they don't do in Authentic. To play the original, choose
Authentic again.

The Graphics preset and Play mode stay above six tabs on Settings > Enhanced and on a game's **Enhanced options**
page: **Picture** (Texture filtering, Widescreen, Sharper enlarging, Texture pack, Full 32-bit colour, Supersampling,
Smooth far textures, Texture scaling, Smart 2D filter, 32-bit depth, Crisp system text, Sharp game text, Sharper
movies and HDR output), **Motion** (Smooth motion, Low latency and Frame pacing), **Sound** (Clean pitched sound and Unclipped sound),
**Controls** (Stick dead zone), **On-screen** (Speed readout and Game badge), and **Advanced** (Finer patches, Wider
culling, Loading speed, Late pad sampling, Soft shadows and Fast forward speed). Each option is one row: move between
rows with Up and Down, change the focused row's value with Left and Right, or click the value you want. A panel on the
right gives the focused option's value, description and caveats. On a game's page, inherited values are shown as
`Library (value)` in muted text and an override is highlighted. Ace-only and Experimental options carry a tag; options
that cannot apply as the page stands stay visible but dimmed, with the reason in the panel. A game's **Texture pack
folder** and **Remove texture pack** rows are the last rows of Picture.

**Sharp game text** (Experimental) makes a game's text sharper when the render scale is above 1x. Some soft shapes may
get double edges. Save pictures show the sharp text too.

**Sharper movies** (Experimental) uses Anime4K or FSR 1 to make a game's movies sharper. Screenshots and save pictures
keep movies as they are. If the graphics card can't run the GPU renderer and the game is drawn in
software, it enlarges the whole game's picture instead.

**Widescreen** shows more of a game's 3D scene on a screen wider than 16:9. Objects a game skips off screen can pop
in at the edges. With **Smooth motion** on, Widescreen is unavailable.

If your device can't keep up with **Smooth motion**, the game goes on without it for a while and tells you once.

**HDR output** (Experimental) shows a game's normal picture on an HDR display, with white at the brightness you
choose. Turn HDR on in your system's display settings first; without it the option has no effect, and its panel says so after a game has run.

**Low latency** (Experimental) skips a frame when finished frames stay in line for the display, so what you see
follows your input sooner. It needs **VSync** and a graphics driver that tells when a frame was shown; after a game has run without one,
the option's panel says that it has no effect.

In Enhanced and Ace, **Advanced > Loading speed** starts at **Automatic**, which speeds up disc loading while
the game is silent. Choose **Off** for the library or for one game to keep normal speed. A game you built with
an older Nakagawa needs a rebuild for this. Its other enhancements work without one.
The older **Short loads** setting appears here as **Short waits (Ace)** and keeps its saved value.

**Advanced > Fast forward speed** sets how fast a game runs while you hold `Tab` or turn fast forward on with `F9` in
Enhanced or Ace. It starts at **3x**. Games you built before this setting stay at 3x until you rebuild them.

| Preset | Resolution | Scaling | VSync | Game fullscreen | Crisp system text | Sharper enlarging | Full 32-bit colour |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Low | 1x (480x272) | Sharp | On | your setting | On | Off | your setting |
| Medium | 2x | Sharp | On | your setting | On | On | your setting |
| High | 4x | Sharp | On | your setting | On | Off | your setting |
| Ultra | 4x | Sharp | On | your setting | On | On | On |
| Handheld | 2x | Sharp | On | On | On | On | your setting |

In Enhanced and Ace, a preset's **Crisp system text**, **Sharper enlarging** (the FSR 1 upscaler) and, under **Ultra**,
**Full 32-bit colour** take the place of the library's; Settings > Enhanced shows them as, for example, **On (Ultra)**.
A game's own value for any of them, on its Enhanced options page, still wins. Changing one of them on Settings >
Enhanced sets the preset back to **Custom**. Whenever a preset becomes **Custom**, the options the preset set keep the
values it gave them; presets other than **Ultra** leave **Full 32-bit colour** as you set it. FSR 1 works only where the
window is larger than the game's picture, and where the graphics card can't run it, the normal scaling filter stays. The
other Enhanced options, such as **Smooth motion**, **Widescreen** and **Texture filtering**, stay as you set them under
every preset.

If a session cannot use a preset's resolution, FSR 1 or Full 32-bit colour, focus **Graphics preset** to read
the reason in its detail panel. The preset stays selected and saved. A Full 32-bit colour refusal
uses native colour; an FSR 1 startup refusal uses normal scaling; without the GPU renderer the game
is drawn at 1x. If FSR 1 starts but cannot make
an image at a later size, the note says that affected frames used normal scaling; another size may
still work. Every reason appears when several parts fail. Starting a new session clears these session
notes. An Authentic launch or a game's explicit Full 32-bit colour **Off** does not produce a
preset-refusal note for that part.

## Performance mode

**Settings > Performance mode** is one switch for slower PCs, handhelds and phones. It turns off extras so that games get
the most speed:

- games start at **1x**, whatever your **Resolution**, preset or the game's own **Render scale** says, in Authentic too.
  A render scale you pick in the pause menu lasts until you close the game;
- the Enhanced options that cost time or memory are off in every game, such as Smooth motion, Supersampling, Sharper
  enlarging and texture packs;
- the launcher drops its animations, background pictures, music and sounds, and doesn't download cover art.

The page lists everything it turns off and what that saves. The launcher changes at once, and a game changes the next
time it starts. Your own settings are kept: you can still change them, a setting it holds says so, and they come back
when you turn Performance mode off. It doesn't change how a game plays or skip any of its frames. Ace features, such as
60 FPS game logic, stay as you set them; they can slow a game down, so turn them off too if a game is still slow. On
one Android handheld, a tennis match at 2x with the extras on took 11 ms of graphics time per picture. With Performance
mode it took 4.5 ms.

## Texture packs

A texture pack replaces a game's textures with sharper images while the game plays in Enhanced or Ace. Nakagawa
ships no pack and downloads none: a pack is a folder you made yourself or got from a community for your game, in
the layout PSP emulators use (a `textures.ini` and PNG or DDS files named for the textures they replace). A folder
that holds a `textures.zip` is read from that ZIP. An image can be any size up to 2048 pixels a side. DDS files are
read in DXT1, DXT3, DXT5, BC7 and plain 24 or
32-bit colour.

Texture replacement is **Experimental** and off until you choose a pack or turn it on. Performance and the
absence of regressions with a real game and pack have not been measured.

**From a .zip.** On the game's page, open **Enhanced options** > **Picture**, choose **Add a texture pack (.zip)** and
pick the pack's ZIP as you downloaded it. Nakagawa copies it into its own data folder
(`texture-packs/<disc ID>/textures.zip`), checks every file in the copy and reads the pack from there without unpacking
it. **Texture pack** turns on for that game, and the pack is used from the next time you start the game. You can leave
the page while it copies, and **Cancel** stops it.

- The pack's `textures.ini` must be at the top of the ZIP or in its one top-level folder. A ZIP that has its
  `textures.ini` deeper, or only has images, works as a folder: unpack it and use **Texture pack folder**.
- So does a ZIP over about 4 GB, with more than 65,534 files or in the ZIP64 format, which Nakagawa doesn't read.
- A damaged ZIP, one with a file name that would leave its folder, one made for another game, or one that doesn't fit in
  the free space is refused before anything changes. A pack you already added stays as it was.
- Each game has one pack. Adding another ZIP replaces the last one once the new copy is complete and checked, and
  choosing a folder deletes the copy. Choosing the copy's own folder in **Texture pack folder** changes nothing.
- **Remove texture pack** deletes Nakagawa's copy. The ZIP you picked is never changed or deleted. Removing the game
  from the library deletes the copy too, and the Remove page lists its size.
- A pack isn't changed while a game runs: stop the game first. One that finishes copying then waits until you stop it.
- Don't keep files of your own in the `imports` and `texture-packs` folders of Nakagawa's data folder, because Nakagawa
  replaces and deletes files there.

**From a folder.**

1. Put the pack's folder anywhere on your PC. In a portable copy, a pack inside the copy's own folder moves with it.
2. On the game's page, open **Enhanced options** and choose **Texture pack folder**. Pick the folder that holds the
   `textures.ini`, the image files or the `textures.zip`. You can also pick a memory stick folder that has the pack in
   `PSP/TEXTURES/<disc ID>`, or the folder the pack was unpacked into: Nakagawa finds the pack there and uses it in
   place. The row then shows the folder's name and how many textures it lists, and **Texture pack** turns on for that
   game. If the pack names images it doesn't hold, the row says how many.
3. Play the game in Enhanced or Ace. In Authentic, the pack is not used.

Choose an ordinary filesystem folder. On Windows, device-namespace paths and paths with a reserved name such as
`NUL` anywhere in them are refused before the pack is read; supported extended-length drive and network-share folder paths remain usable.
On POSIX, those device-like names remain ordinary folder names. A saved device-path choice is skipped when
settings load, with a notice counting the skipped choices.

Nakagawa reads the pack's list (the folder or ZIP and its `textures.ini`) when you choose it and again each time
the game starts. If it cannot read that list (the folder or ZIP has gone, a file in its place is not an ordinary
file, the ZIP is damaged, or the `textures.ini` has a line it does not understand), or the pack says it is made for
another game (its `[games]` section lists other games only, or more than 64), it says why and does not use the
pack. When that happens as you start the game, **Play without the pack** starts it without the pack this time and
keeps your choice. To use the pack again, fix it where it is or choose another; **Remove texture pack** or turning
**Texture pack** off stops Nakagawa asking. **Remove texture pack** forgets a folder you chose for that game and does not
delete it.

An image the pack lists is read the first time the game draws its texture. An image that is missing, damaged, too
large, linked to a place outside the pack's folder, or the wrong size is skipped on its own: that texture is drawn
as the game made it, and the rest of the pack is used.

A line in `textures.ini` can name several sizes of one texture with `|` (for example `a.png|b.png`). Nakagawa reads
it. PPSSPP 2.0 ignores such a line, so a pack that uses it can replace textures here that PPSSPP 2.0 leaves alone.

The details, including what a pack made for an emulator cannot match here, are in
[`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1012-texture-replacement).

## Cheats

The player can apply a CWCheat file you supply for a game, such as one you already use with
PPSSPP. Cheats are **Experimental** and off until you turn them on. A game with them on isn't called Authentic, its
window marks a run that applies one, and the pause menu lets you change data cheats.
Cheats that change the game's code need a [separate build](TITLE_CODEGEN_PLAN.md#private-code-patches).
See [Setup](SETUP.md#cheats-cwcheat-files) for file names, code types and limits.

## Keep it to your own games

- Only use games you own.
- Don't share decrypted files, generated packages or disc images. Everything
  Nakagawa decrypts or builds stays in your user data folder.
- Don't share dumped textures or texture packs made from them: they are your
  game's pictures.
- Issues, pull requests and project discussions must never contain game files,
  keys, or links to downloads or decryption tools.

## Making a texture pack from your own game

Nakagawa can save the textures your game draws, so you can enlarge them with an upscaler of your choice and play
with the result as a texture pack. Nakagawa ships no texture pack and no tool that enlarges the saved
files (its own texture scaling works while the game draws and writes no files), and the files stay on your PC.

1. Start the game in Enhanced or Ace. Open the pause menu (Esc, F1 or the controller's Guide button), choose
   **Settings**, and turn **Dump textures** on.
2. Resume and play through the parts of the game you want. Each texture the game draws is saved once, as a PNG file,
   in the `texdump` folder of your user data folder, in a folder named for the game's disc ID. The game keeps
   running while the files are compressed and saved, but it can run less smoothly while the dump is on, most in busy
   scenes where many textures appear for the first time; when it shows very many new textures at once, some are
   saved the next time they are drawn. Turn **Dump textures** off when you have what you need, and the game runs as
   before. It is off
   again the next time the game starts, and only this switch starts it: a game started from the library never dumps
   on its own, whatever your environment variables say. The row shows how many files are saved, and says why when the dump stops: the run
   wrote as much as it may, or a file could not be written (a full disk, for example). Movies, and pictures that
   change every frame, are not saved. A file already in the folder is kept, with one exception: when the game
   changes one of the smaller copies of a texture it stores at several sizes (a mip level), the dump replaces the
   file it wrote for that copy. A file you edited, or one another program saved, is never replaced. To be safe,
   turn **Dump textures** off and copy the folder before you edit its files.
3. Enlarge the PNG files with your upscaler, to any size with no side over 2048 pixels, keeping each file's name: a
   512-pixel side can grow 4 times at most. A texture the game stores at several sizes is saved as one file for each
   size, the smaller ones ending in `_1`, `_2` and so on. Enlarge all of them by the same amount, or enlarge the first
   and delete the rest: Nakagawa then makes the smaller ones from it
   ([the limits](ENHANCEMENT_CONTRACT.md#1012-texture-replacement)). Delete the files you don't want to change.
4. Choose that folder as the game's texture pack (the game's **Enhanced options** > **Texture pack folder**).

Dumping uses the texture scaler's workers and shares queue space and host memory with scaled, replacement and
soft-shadow copies. Busy dumping can delay those images appearing as well as make the game run less smoothly;
the game draws the original texture until its copy is ready. This contention has no measured bound for v0.1.0.

At an ordinary exit, Nakagawa waits up to 10 seconds for files it handed to the workers. If they have not
finished, the `TEX_DUMP: exit` log line's `writing=` count says how many remain, and a nearby note explains the
timeout. **The dump can be incomplete even after an ordinary exit**, and temporary files may remain. A stop
on another thread does not wait; a crash or forced termination cannot finish the queued writes. Allow time
for files to finish before copying or editing the dump.

The folder holds a `textures.ini` that tells Nakagawa how the files are named and which game they are for; leave
it there. Keep the pack to
yourself: its pictures come from your copy of the game.

## When something is not supported yet

When a game needs something Nakagawa doesn't support, it usually stops and
names the missing piece. Some games end without naming a cause, and some
keep running on a black screen.

If you see `SAS_REVERB_UNMODELED`, the game mixes its sound from four
channels itself and asked for the PSP's reverb on them, which Nakagawa
doesn't add there yet. You may hear that game without its echo. The game
keeps running, and the warning appears once per run
([#3413](https://github.com/Jstar269/nakagawa-recomp/issues/3413)). Games
with stereo output have their reverb.

- **Game not in the built-in list:** a valid PSP disc with no profile yet is
  imported, and its card reads **UNTESTED** (see [Status of retail games](#status-of-retail-games)).
  The card says compatibility is unknown, the checklist shows what is missing,
  and **PLAY** stays unavailable until a matching runtime package exists.
  Most games stop early, usually at a named limit
  ([whole library](COMPATIBILITY.md#whole-library)). A disc image
  with no `PSP_GAME` folder isn't a PSP game disc and is refused as `DISC_NOT_PSP`.
- **Compressed disc image:** a `.cso`, `.zso` or `.chd` file is expanded once,
  when you add it, into a plain `.iso` in Nakagawa's data folder, so it needs
  free space for the whole `.iso`. A damaged file stops with a named
  `DISC_IMAGE_*` result, and a CHD made as a CD image stops as
  `DISC_IMAGE_CHD_CD_UNSUPPORTED`: make it again from the `.iso` with
  `chdman createdvd` ([details](SETUP.md#compressed-disc-images)).
- **PlayStation Store package:** a file that starts with the `PBP` package
  signature is a package, not a disc image, whatever it is called. The player
  turns a PSN release of a UMD game into its disc image (see
  [What an encrypted file reports](#what-an-encrypted-file-reports)) and imports supported
  homebrew. A PSOne Classic is refused as `PSONE_CLASSIC_UNSUPPORTED` and a system software update as
  `FIRMWARE_OUT_OF_SCOPE`. Unsupported programs can also get a more specific reason, such as a
  decryption result (`KEY_REQUIRED`) or `HOMEBREW_KERNEL_MODE_UNSUPPORTED`. Command-line inspection
  refuses PBP inputs. It reports `PBP_PACKAGE_UNSUPPORTED` if the package header and metadata pass its
  checks, or a specific error such as `PBP_HEADER_TRUNCATED` if the header is incomplete.
- **Encrypted program:** the player decrypts it from your own disc
  ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). If that stops, the checklist's
  **Game program** or **Game modules** row says why in plain words and names the
  game's folder; [What an encrypted file reports](#what-an-encrypted-file-reports)
  has the named reason behind it. An unencrypted `BOOT.BIN` on the disc, or a valid
  `EBOOT.elf` already in that folder, is used as it is. PGD-protected data files on your disc are
  read in memory while the game runs, with no setting; the PSN release of a UMD game ([What you need](#what-you-need)) is a separate route and is supported.
- **No package built yet:** if a game has been identified and set up but there
  is no valid package for it in `<user data>/packages/<DISC_ID>/`, the
  checklist's **Game build** row reads **NOT BUILT YET** and the card offers
  **BUILD GAME**. Play stays off until a valid package is built
  ([#465](https://github.com/Jstar269/nakagawa-recomp/pull/465)). The one
  exception is a non-experimental catalogued game whose developer runtime the
  launcher can find, which plays without a package
  ([#483](https://github.com/Jstar269/nakagawa-recomp/pull/483)). A package that
  is out of date, or one the player can no longer use (for example after an
  upgrade), shows **REBUILD GAME** with one line saying why. A rebuild asks
  for the same consent and shows the same progress as a first build, and puts
  the old package back if it fails
  ([#1147](https://github.com/Jstar269/nakagawa-recomp/issues/1147)). If the
  package check can't start, the title page says *Check failed:* and a reason,
  and offers **CHECK BUILD AGAIN**; background checks try again after a short,
  limited wait.
- **Missing firmware fonts:** if the player reports a missing system font, use
  the import step in [What you need](#what-you-need) and the font notes there.
  A game's translated `libfont` starts through its own entry point; **BUILD
  PACKAGE** translates the copy on the game's disc too. When that can't run (an
  untranslated entry, or `SR_REAL_MODULE_START=0`), the runtime reports
  `LIBFONT_STARTUP_UNAVAILABLE`, never pretends the library is ready, and stops
  the game; the player then shows that the game stopped early instead of a
  frozen screen. Manifests that still set `libfont_ready_flag_addr`
  fail with `LIBFONT_READY_FLAG_RETIRED`; remove the field and let the game's
  own startup run. A game that loads its `libfont.prx` by a path relative to
  its data directory gets the translated copy too
  ([#299](https://github.com/Jstar269/nakagawa-recomp/issues/299)). The
  project's open-font converter is finished
  ([#313](https://github.com/Jstar269/nakagawa-recomp/issues/313)).
- **If the game stops at `sceFontGetCharGlyphImage_Clip`**, it needs its own
  translated `libfont.prx` to draw clipped characters. Nakagawa's built-in
  font fallback lacks this function. Importing font files won't supply it
  ([#3960](https://github.com/Jstar269/nakagawa-recomp/issues/3960)).

[`COMPATIBILITY.md`](COMPATIBILITY.md) has the full breakdown for every game and
every part of the PSP, with the issues that track them.

## Current limits

| Area | Today | Tracking |
| --- | --- | --- |
| Encrypted programs and PRX modules | The player decrypts UMD disc images (`.iso`) with built-in tables, and turns PSN releases of UMD games (`EBOOT.PBP`) into their disc image first. A homebrew `EBOOT.PBP` whose program is encrypted (signed homebrew) is decrypted the same way. A file it can't decrypt is named, and a decrypted copy from your own disc can stand in. PGD-protected data files on your disc are read in memory while the game runs, with no setting. Other PSN packages aren't decrypted. | [Encrypted executables](SETUP.md#encrypted-executables) |
| Commercial-game packages in public builds | Packages build with the public runtime, and public builds draw imported PGF fonts through the project-authored reader for supported inputs (PR [#474](https://github.com/Jstar269/nakagawa-recomp/pull/474)). The reader draws supported composite glyphs and uses ranges for glyph lookup when the first compressed character-map subtable has ranges ([#521](https://github.com/Jstar269/nakagawa-recomp/issues/521)). A populated shadow map requires 16-bit entries. An empty shadow map allows a declared entry width of 0 or 16 bits. | [PGF_SPEC.md §4](cleanroom/PGF_SPEC.md#4-non-requirements-and-named-boundaries) |
| Games other than the maintainer-tested ones | Other games import as **UNTESTED**, and read **EXPERIMENTAL** only once someone has seen them start. | [Whole library](COMPATIBILITY.md#whole-library) |

See [`SETUP.md`](SETUP.md) for developer setup and the command-line tools.

## Command-line reference (`nk_cli`)

`python tools/nk_cli.py` provides commands for disc inspection, preparation, package builds and diagnostics. Run
any command with `--help` for its exact options. The runtime's environment switches are in [`DEBUGGING.md`](DEBUGGING.md).

### Common conventions

- **Player data folder.** Commands that touch the library, packages or fonts use the player's per-user data
  folder. Choose another with `--user-data-root <dir>` (`inspect` also accepts `--root`). To share that root
  with the player, choose a directory outside the repository. The CLI refuses a root inside the checkout.
  Open the player there with `nakagawa_player.exe --user-data-root=<dir>`. Its library, packages, settings,
  logs and saves then stay in that folder (settings in `config`, saves in `saves`).
- **Machine-readable output.** Commands that accept `--json` can print their results as JSON. `build-package`
  can send progress events as JSON, to stdout or to a file, with `--progress-json [FILE]`. A failure event
  for a package that did not fit on the drive carries `"code": "PACKAGE_DISK_FULL"`. The player says the disk is
  full only from that field, never from the words of a message.
- **Exit status.** Command-line argument parsing errors return `2`.
  - `inspect` returns `0` for a supported disc, `1` on an inspection error, and `2` if inspection completes
    but the disc is unsupported. An unsupported result shows `supported: false` with `--json`.
  - `build-package` returns `0` when the package is ready. An invalid disc ID or a refused title lock
    returns `2`. AOT staging or compile failures can also return `2`. When the build planner refuses the build,
    the command keeps the planner's exit status: an unsupported build path (`PACKAGE_UNSUPPORTED_PATH`) returns
    `2`. Use the diagnostic or the `--progress-json` failure event to distinguish causes. Every other refusal
    before or during the build, such as a missing library entry or a failed preflight, returns `1`.
- **Fail closed.** A step that can't be done correctly stops with a named reason; nothing reports a success it
  didn't achieve.

### Commands

| Command | Reads | Writes / prints |
| --- | --- | --- |
| `inspect <iso> [--json] [--user-data-root DIR]` | A PSP `.iso` and its `PSP_GAME/PARAM.SFO` | Title, disc ID, executable kind and whether packages, fonts and decrypted inputs are present |
| `prepare <iso> [--dest DIR] [--user-data-root DIR] [--player EXE]` | A PSP `.iso` | Adds the disc to the library (raw discs may go to `--dest`); archive discs are set up through the player executable |
| `build-package <disc_id> [--module-dir DIR] [--psp-header HDR] [--progress-json [FILE]] [--log-file FILE]` | The selected library entry and its build inputs | Builds or reuses a package. `--progress-json` emits one JSON object per progress event. |
| `launch <game_dir> [--profile NAME] [--fps-cap N] [--software]` | A prepared game directory with its `manifest.json` | Prints a summary with the executable, ISO, content data root, loose-content roots, planned FPS cap, user data root and font directory. `--profile` sets the runtime's debug logging in the plan: `Standard` leaves `SR_DEBUG` as the environment sets it, `Performance` turns it off, `Benchmark` turns it off and records performance figures (`SR_PERF=1`) in `logs/perf.csv` and `logs/perf.json`, and `Diagnostics` logs every category (`SR_DEBUG=0xFF`). `--software` selects the software GE rasterizer in the plan. The summary omits what the profile sets and the renderer setting. |
| `fonts import <folder> [--choose SLOT=FILE] [--json]` | `.pgf` font files you dumped from your own PSP | Copies them into the player data for the `japanese`, `latin` and `korean` slots |
| `fonts status [--project-root DIR] [--json]` | The player data and project `font/` folder | The source of each font slot |
| `fonts remove (--slot SLOT \| --all)` | The player data | Removes fonts this tool imported |
| `bringup <iso> --work-dir DIR --report FILE [--launch-timeout S] [--instruction-trace] [--capture-rounds N] [--no-decrypt]` | A PSP `.iso` | Runs bring-up in a private work folder with a launch timeout and a local JSON report. A stop at a new code capture can trigger another build within the `N`-round limit ([code capture](DEBUGGING.md)). It first runs the player's disc check to decrypt supported programs and modules from the disc into the [per-title folder](SETUP.md#per-title-decrypted-input-folder-standalone-player-and-cli), as `inspect` and `build-package` do; `--no-decrypt` leaves that step out and uses only files that are already there. |
| `vram <image> --addr A --width W --height H --format F [...] --output PNG` | A 2 MiB raw VRAM capture | Decodes one surface to PNG; `--from-sidecar FILE --out-dir DIR` exports every surface a runtime capture describes |

### Privacy boundary

Game files, keys, decrypted modules and work folders stay on your machine. For diagnostics, keep bring-up reports
and VRAM exports private. The [presentation-media rules](../AGENTS.md#5-private-and-public-boundaries) describe the
maintainer's exception for curated screenshots and clips.
