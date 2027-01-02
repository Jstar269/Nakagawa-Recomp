# FAQ

Status: CURRENT. Short answers for players. Each links to the document with the details.

These answers describe the development version (`main`), so one can be newer than the latest release.

## The basics

### What is it?

A static recompiler for PSP games. It translates a game's code into C once, before you play, and compiles it into a
native program. Like an emulator, its runtime re-creates the PSP's system software, graphics and sound.
[How it differs](PROJECT_MODEL.md#how-it-differs) compares the approaches, and the [Glossary](GLOSSARY.md) explains
the words.

### How does it compare with PPSSPP?

[PPSSPP](https://github.com/hrydgard/ppsspp) is an emulator that runs many more games today, on more devices, with
save states. Use it for general PSP play. Nakagawa builds a native program for each game, so it can change the game's
own code, as [Ace mode](#what-are-authentic-enhanced-and-ace) does.

### Which games work?

One retail game is playable so far: *Hot Shots Tennis: Get a Grip*. See [Compatibility](COMPATIBILITY.md).

### Can I just add my disc image and play?

Almost. You add the image, choose **Build game**, wait, then choose **Play**. The Windows download carries the build
tools. An untested game may still stop early. [Your first game on Windows](FIRST_GAME.md) has the steps.

### What are Authentic, Enhanced and Ace?

The three play modes. A game plays in Authentic until you pick another.

- **Authentic:** The original game, as close to a real PSP as possible.
- **Enhanced:** The same game, looking, sounding and running better.
- **Ace:** Improvements made for this one game.

[Play modes](ENHANCEMENT_CONTRACT.md#10-play-modes-authentic-enhanced-and-ace) says what each may change, and
[Graphics presets](YOUR_OWN_GAMES.md#graphics-presets) covers the settings.

## Your games and files

### Does it include games, firmware or fonts?

No games, no PSP firmware and none of the PSP's system fonts. It never downloads them either. You bring your own copy
of a game. Games show the project's open fonts unless you add the PSP's own.

### Does it decrypt games?

Your own, on your PC. Most PSP discs hold encrypted program files. The player decrypts them from the disc image you
added, with the public game key tables that PPSSPP also ships, and reads protected data files in memory while the game
runs. It uploads nothing. Game decryption is built to refuse PSP system software
([how](SETUP.md#encrypted-executables)).

One separate, Experimental button takes the PSP's fonts from a system updater that a game disc carries. It runs only
when you choose it ([how](SETUP.md#your-own-firmware)).

This is not legal advice. Laws on copying and decrypting games differ by country, so check the rules where you live.

### Why does it need to build each game?

Because the program is made from your copy of the game. The project never shares anything built from a game, so the
build happens on your own PC.

### Where are my saves?

In one Memory Stick folder that your games share, as on a PSP. On Windows it is normally
`%LOCALAPPDATA%\Nakagawa\saves\Memory Stick`. A portable copy keeps them in its own `bin\data` folder instead
([your saves](SETUP.md#your-saves-the-shared-memory-stick)). On a computer, the **Saves** page of each game has
**Open save folder**. On Android, versions after v0.1.0 have **Copy to a folder** there instead.

Versions up to v0.0.4, and v0.1.0 on Android, kept one folder for each game. The first game you start after updating
copies those saves over and leaves the old folders in place.

### Where is everything else?

In your user data folder, on Windows normally `%LOCALAPPDATA%\Nakagawa`: the library, the settings, built games,
decrypted files, fonts and logs. **About** shows the data folder in use. Don't share any of it, because much of it is
made from your games.

### Can I use cheats, texture packs or achievements?

Yes, and each is off until you turn it on.

- **Cheats** (Experimental) come from a CWCheat file of your own or a community database that you choose to download
  ([how](SETUP.md#cheats-cwcheat-files)).
- **Texture packs** (Experimental) work in Enhanced and Ace. The project ships none
  ([how](YOUR_OWN_GAMES.md#texture-packs)).
- **Achievements** use your RetroAchievements account and work only on Windows so far. Hot Shots Tennis can't unlock
  them yet ([how](ONLINE_FEATURES.md#retroachievements)).

### Does it have save states?

No. Use the game's own saves.

## Privacy and the network

### Does it go online?

Only for a feature that you turn on or a button that you press. They include update checks and downloads, news, cover
art, Steam artwork, achievements, a cheat database, build tools when they are missing, Online play and Local play.
[Network use](SETUP.md#network-use) lists each one with the address it reaches.

### Can I play with other people?

Two Experimental features carry the PSP's ad hoc multiplayer, and both are off by default. **Online play** goes
through a community server, and **Local play** joins devices on one home network. Neither connection is encrypted, and
the server and other players see your nickname. Turn off 60 FPS and cheats for a game first
([what is sent](ONLINE_FEATURES.md#online-play)).

### Does it collect data?

No. There is no telemetry. Your games, their decrypted files, the programs built from them and your saves stay on your
devices. A problem report is a file you make yourself, and you choose whether to send it.

## Running it

### Which platforms are supported?

Windows 11 x64. Linux and Android are Experimental downloads, and
[#329](https://github.com/Jstar269/Nakagawa-Recomp/issues/329) follows macOS. [Platforms](PLATFORMS.md#support-tiers)
lists every port and how far it is.

### What PC do I need?

A graphics card that supports Vulkan with a current driver, 8 GB of RAM (16 GB recommended) and 5 GB of free disk
space (10 GB or more on an SSD recommended). Playing a built game needs less memory than building one
([measured numbers](SETUP.md#system-requirements)).

### Windows says it protected my PC. Is that expected?

It can happen, because the Windows files aren't code-signed yet
([#1284](https://github.com/Jstar269/Nakagawa-Recomp/issues/1284)). First check your download, as the
[release page](https://github.com/Jstar269/Nakagawa-Recomp/releases/latest) shows. Go on only if Windows says that the
app is unrecognized. If it names a threat, stop ([when it is safe to go on](FIRST_GAME.md#3-extract-and-start)).

### Why did my game stop?

Usually because it needs something that Nakagawa doesn't support yet. The player stops there and names the missing
piece instead of pretending that it worked. Some games end without a reason, and some stay on a black screen.
[Failure codes](FAILURE_CODES.md) explains the codes, and the
[game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml) is the place to
tell us.

### Is the player accessible?

You can use the launcher with a controller, a keyboard or a mouse alone, except for choosing a file such as your
disc image: that opens your system's own file picker. The launcher never uses colour alone to carry meaning. In
versions after v0.1.0 it also gives its text and buttons to screen readers on Windows, but nobody has tried one with
it yet ([#2748](https://github.com/Jstar269/Nakagawa-Recomp/issues/2748)). [ACCESSIBILITY.md](../ACCESSIBILITY.md)
says what works, what doesn't, and how to report a barrier.

## The project

### Is it affiliated with Sony?

No. It is an unofficial fan project, not affiliated with or endorsed by Sony Interactive Entertainment, Clap Hanz or
any game publisher. The projects whose code it builds on don't endorse it either.

### Is it made with AI?

With the help of AI coding tools, yes. The project's rules require a person to understand and verify that work, and
every commit since 31 October 2026 names the AI tools that helped with it ([AI use](AI_USAGE.md)).

### Where do I report a bug or ask a question?

[Getting help](../.github/SUPPORT.md) says where each kind of question goes. In short:

- **A question:** the [Help](https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help) category of
  Discussions.
- **How a game runs:** the
  [game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml).
- **A bug:** the [bug report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=bug_report.yml),
  after a look at the [open issues](https://github.com/Jstar269/Nakagawa-Recomp/issues).
- **A security problem or a rights-holder concern:** in private, as [SECURITY.md](../SECURITY.md) describes.

Never post game files, disc images, keys, decrypted files, saves or full logs.
