# Glossary

Status: CURRENT. Plain meanings of the words in the player, the issues and the documentation.

## In the player

- **Authentic, Enhanced, Ace:** The three play modes
  ([what each one is](ENHANCEMENT_CONTRACT.md#10-play-modes-authentic-enhanced-and-ace)).
- **Build game, package:** **Build game** recompiles a game on your PC. The result is the package: the native program
  and what it needs, kept in your user data folder. A newer Nakagawa can ask you to rebuild it.
- **Rating:** The word on a game's page that says how far it gets, from *Perfect* to *Won't boot*
  ([how to read a status](COMPATIBILITY.md#status-words)).
- **Experimental:** For a game, someone has seen it start or run, but the maintainer hasn't checked it. For a feature
  or a platform, it is there to try and isn't proven yet.
- **Untested, Not tested yet:** Nobody knows yet how well the game runs.
- **Showcase demos:** Two small PSP programs that the project wrote, a 3D scene and a Breakout game. They need no game
  files ([SHOWCASE.md](SHOWCASE.md)).
- **Memory Stick:** The PSP's storage card, where games keep their saves. Nakagawa uses a folder on your PC in its
  place ([where](FAQ.md#where-are-my-saves)).
- **Online play, Local play:** Two Experimental features that carry the PSP's ad hoc multiplayer over the internet or
  a home network ([FAQ](FAQ.md#can-i-play-with-other-people)).
- **Texture pack:** A folder or ZIP of sharper pictures that replace a game's own while you play in Enhanced or Ace.

## How it works

- **Static recompilation (recomp):** Translating a program's machine code into another form once, before it runs.
  Nakagawa translates a PSP game into C and compiles that into a native program.
- **AOT (ahead of time):** Done before the program runs. An emulator's JIT translates the code while the game runs.
- **Runtime:** The part of the native program that stands in for the PSP's system software, graphics and sound.
- **Interpreter:** A small safety net that runs valid game code that wasn't translated, and stops by name at anything
  it can't handle.
- **HLE (high-level emulation):** Re-creating a PSP system service as code for your PC, instead of running the
  original.
- **LLE (low-level emulation):** Running the original code and re-creating only what lies below it, down to the
  hardware. This is the project's direction ([why](LLE_FIDELITY_ARCHITECTURE.md)).
- **Fail closed, named boundary:** When something is missing or unsupported, the software stops there and names it,
  instead of pretending that it worked ([failure codes](FAILURE_CODES.md)).
- **Hardware oracle:** A real PSP used as the reference. Small test programs run on it, and the measured results
  decide how Nakagawa must behave ([HARDWARE_ORACLE.md](HARDWARE_ORACLE.md)).
- **Decompilation (decomp):** Rebuilding a game's source code until it compiles back to the original bytes. That is a
  different job from recompiling, done in separate projects
  ([Matching decompilations](PROJECT_MODEL.md#matching-decompilations-for-contributors)).
- **Title manifest:** A file that describes one game to the recompiler: its disc ID, program, modules and data
  folders. It holds no game data.

## PSP words

- **ISO, CSO, ZSO, CHD:** Disc images, each a file that holds a copy of a whole disc. The last three are compressed.
- **Disc ID:** A disc's product code, such as `UCUS98701`.
- **EBOOT.BIN, EBOOT.PBP:** `EBOOT.BIN` is the main program on a disc, usually encrypted. `EBOOT.PBP` is a package
  that a PSP starts from its Memory Stick, such as a PlayStation Store download or homebrew.
- **PARAM.SFO:** A small file with a game's title and disc ID. The player reads it to identify a disc.
- **PRX:** A PSP module, much like a Windows DLL.
- **NID:** The number that a PSP program uses in place of a system function's name.
- **PGD, EDAT:** Extra encryption that some games put on their data files. The player reads them in memory from your
  own copy.
- **Firmware:** The PSP's own system software. Nakagawa ships none and downloads none.
- **PGF:** The PSP's font format.
- **Allegrex:** The PSP's main processor, a MIPS design. Its machine code is what Nakagawa translates.
- **VFPU:** The PSP's vector unit, used for 3D maths.
- **GE (Graphics Engine):** The PSP's graphics chip. Nakagawa draws its commands with Vulkan or in software.
- **ATRAC3, ATRAC3plus:** Sony's compressed audio formats, used for music and sound effects.
- **SAS:** The PSP's sound mixer, for playing many sounds at once.
- **PSMF:** The PSP's movie format, H.264 video with sound.
- **Ad hoc, infrastructure:** The PSP's two kinds of multiplayer. Ad hoc joins nearby PSPs directly, and
  infrastructure goes through the internet.
- **Homebrew:** PSP programs that the community wrote.
- **PSPDEV, PSPSDK:** The open-source tools for writing PSP programs. The project builds its test programs and demos
  with them.

## In the project

- **Provenance:** The record of where each file came from and under which licence.
- **Assisted-by:** The line at the end of a commit that names the AI tool that helped with it.
- **Signed-off-by, DCO:** An optional line in which a person certifies that they may submit the change
  ([DCO_POLICY.md](DCO_POLICY.md)).
