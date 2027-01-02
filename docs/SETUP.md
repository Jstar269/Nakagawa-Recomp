# Setup: requirements, install and build

> **Which version is this?** These pages describe the development version (`main`), so a feature described here may be newer than the latest release. To read the pages as they were at a release, pick that release's tag in the branch menu on GitHub, for example [`v0.1.0`](https://github.com/Jstar269/Nakagawa-Recomp/tree/v0.1.0/docs).

Windows 11 x64 remains the supported desktop baseline. A Linux x64 archive is Experimental
([install it](#linux-x64-archive-experimental)). To play a game you own, start with
[`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md). For development, see
[`PLATFORM_PORTABILITY.md`](PLATFORM_PORTABILITY.md) and
[`LINUX_DEVELOPMENT.md`](LINUX_DEVELOPMENT.md). The native player is the repository's only user interface.

## Prerequisites

**Using the release ZIP?** It carries the build tools, so you need only item 1 of this list, and item 7 once you
want to play a game of your own. The two showcase demos in the library's **Test this device** row need no game. Go to
[Install, update and uninstall](#install-update-and-uninstall-windows).

Everything a new Windows machine needs to build from source, in one list (item 7 is needed only to play a game
of your own, not to build the player or run its tests). The versions are floors; the
[supported baseline](#supported-development-baseline) says what is tested.

1. **Windows 11 x64** with a Vulkan-capable GPU and its current graphics driver. The player loads the
   driver's `vulkan-1.dll`.
2. **PowerShell 7.6+** (`pwsh`), the shell you type commands into. Windows PowerShell 5.1 is not
   supported as that shell.
3. **MSYS2 UCRT64** with the packages in [section 1](#1-install-the-core-toolchain): GCC, GNU Make,
   SDL3, SDL3_ttf, and the Vulkan headers and loader.
4. **CPython 3.15.x** (3.14.x is also accepted) on `PATH`. Read [PATH order](#path-order) before you install the Python tooling.
5. **The Vulkan SDK**, a current release, from [LunarG](https://vulkan.lunarg.com/sdk/home).
   LunarG Vulkan SDK 1.4.370.0 is recommended for Windows development. With no SDK installed, the build uses the
   MSYS2 Vulkan headers and loader of item 3 instead (the [supported baseline](#supported-development-baseline)
   gives the order); the SDK's `glslc` is needed only to regenerate the checked-in shader headers.
6. **Git for Windows**, to clone the repository and fetch optional third-party source.
7. **Your own copy of the game**, only to play one: an `.iso`, a compressed `.cso`, `.zso` or `.chd`
   ([Compressed disc images](#compressed-disc-images)), or the `EBOOT.PBP` of a PSN release of a UMD game. If its executable is encrypted, the player decrypts it
   locally; see [Encrypted executables](#encrypted-executables).
   Nothing in this repository ships or downloads a game; see [`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md).

Only to build the two showcase demos from source, add **WSL 2** with Ubuntu and **PSPDEV v20261203**; see
[Showcase demos on Windows](#showcase-demos-on-windows-wsl-2-and-pspdev).

If the build tools are missing, the player's **Set up** can download the exact versions it needs, after a
consent card lists each download ([details](#player-build-game-prerequisites)).

**Which PowerShell.** Type the PowerShell commands in this guide into PowerShell 7.6+ (`pwsh`). The
build itself still calls the built-in Windows PowerShell 5.1 (`powershell.exe`) for one step,
copying the build assets (`tools/copy_build_assets.ps1`, through `POWERSHELL` in the
`Makefile`). That script supports 5.1, so you do not need to change or install anything for it.
The Python tools that start PowerShell (`tools/stage_install.py`, `tools/psp_readiness.py` and the
report bundle) use PowerShell 7 (`pwsh`) when it is on `PATH` and fall back to Windows PowerShell
5.1 otherwise. Set `NK_POWERSHELL` to a full path to choose one yourself.

## System requirements

Measured on a Windows 11 x64 PC building and running Hot Shots Tennis with the player's
**Set up**:

| | Minimum | Recommended |
| --- | --- | --- |
| Operating system | Windows 11 x64 | Windows 11 x64 |
| Graphics | A GPU with a current Vulkan driver | Same |
| Processor | Any 64-bit x86 CPU | 4 or more cores |
| Memory | 8 GB RAM | 16 GB RAM |
| Free disk space | 5 GB | 10 GB or more, on an SSD |

In short: 8 GB of RAM is the minimum and 16 GB is recommended. The details below are for the build.

- **Memory.** Building a game is the heavy part. The translated game code is compiled in
  parts of about 4 MB of C each, and one compiler process peaked at about 530 MB on such a
  part. With a positive chunk target, the planner budgets 200 bytes of memory per target byte per job,
  clamped to 768 MiB–3 GiB. When the largest generated unit exceeds 125% of that target, the compile
  estimate can rise to 256 bytes per byte of that unit. Without a job override, the planner subtracts
  a 2 GiB reserve from available memory when sizing the job count. With at least six logical CPUs and
  a 768 MiB estimate per job, Balanced selects two jobs at 4.2 GiB available, four at 5 GiB and six at 7 GiB.
  Below 2.75 GiB available, even a 768 MiB job exceeds the budget beside the reserve, and the compiler may run
  out of memory. Playing a built game needs far less.
- **Disk space.** The player reads an uncompressed ISO from the path you picked. Expanded and converted
  disc images, built games, build caches and downloaded tools use space in the player data folder.
- **SSD.** Builds read and write thousands of small files, so a hard disk makes them much
  slower. Keep the player's data folder on an SSD if you can.
- **Processor.** Settings > Build tools and cache > Build speed helps size the compile job count. With known
  memory and CPU counts and no job override, Balanced, the default, caps the plan at eight jobs, Background at two,
  and Fastest uses the CPU and memory limits alone. For a game's first build, the player uses Fastest
  in place of Balanced if no game is running or starting in that window and no build holds a lock
  in the same data folder. Your setting stays the same. Background also requests low priority.
  The planner selects at least one job even if none fit beside the memory reserve.
  Without a memory reading it selects two jobs, or one if
  the logical CPU count is one or unknown. An unknown CPU count gives one job even when memory is known.
  Set `NK_PACKAGE_JOBS` before starting the player to override those job limits. The planner clamps an integer
  override to 1–8. `nk_cli.py build-package` accepts the same speeds with `--build-speed`.
  A finished build's log (`logs/build_<disc ID>.log`) says in its `PACKAGE_BUILD_TIMES` line how long each step took,
  and which limit set the job count.
- **Enhanced options page.** The shared Graphics preset and Play mode stay above six tabs: Picture, Motion, Sound,
  Controls, On-screen and Advanced. The same tabs appear on the library and each game's Enhanced options page. Each
  option is one row with all of its values. Up and Down move from row to row, Left and Right change the focused
  row's value, and a click picks a value; Q and E, or a controller's shoulder buttons, change tabs. A panel on the
  right shows the focused option's value, description and caveats, and the graphics preset's note. On a game's page,
  inherited values appear as `Library (value)` and a game's own value is highlighted. Ace-only and Experimental
  options carry a tag beside their names, and options that cannot apply as the page stands stay visible but dimmed,
  with the reason in the panel. Frame pacing is on Motion. A game's Render scale, Texture pack folder and Remove
  texture pack rows are the last rows of Picture. Android has no folder picker for a pack, so of the two only Remove is
  there, once a pack is set.
- **Experimental graphics options.** Under **Settings > Performance mode**, three switches work independently of
  Performance mode in all play modes. All start off unless inherited from the environment.
  Changing a switch overrides its inherited value, even when you turn it off.
  **Discard-free draws** skips the discard step when no pixel can be dropped. **Prepare pipelines** saves a game's
  pipeline keys and builds those pipelines during the next start. It needs the pipeline cache. **Check graphics**
  compares six pictures at each start. If one differs, Nakagawa shows a notice and draws in software for that run.
  These options can make startup or drawing slower.
- **Render scale while you play.** In an Enhanced or Ace game on the Vulkan renderer, pause and open **Settings**:
  **Render scale** changes the internal resolution, 1x to 4x or 8x, with no restart. You see it when you resume: the paused
  picture stays as it was. In a room, where the game goes on behind the menu, you see it at once. On Android the choice
  lasts until you close the game. On other systems the game keeps it under **Render scale** in Enhanced options, where
  **Library** goes back to the Resolution row's or the graphics preset's. With **Performance mode** on, a game starts at
  1x and a scale you pick while you play lasts until you close the game. If the graphics card cannot make the larger
  pictures, the scale stays as it was and the row says to try a lower one. An Authentic game has no such row, and
  neither has a session you record with **Record the next session**
  ([the rules](ENHANCEMENT_CONTRACT.md#1025-changing-the-render-scale-while-a-game-runs)).
- **Loading speed.** Enhanced and Ace speed up disc loading while the game is silent. Authentic keeps the PSP's
  loading times. To keep normal speed, choose **Off** under **Settings > Enhanced > Advanced** or on a game's page.
  Choices you already made stay. A game you built with an older Nakagawa needs a rebuild for this. Its other
  enhancements work without one. Sound, a button press or a pause brings back normal speed.
  **Short waits (Ace)** uses the loading waits declared by a game's Ace package.
- **Fast forward speed.** Under **Settings > Enhanced > Advanced**, choose how fast a game runs while you hold `Tab` or
  turn fast forward on with `F9`: 2x, 3x (the default), 4x, 5x, 6x or 8x, for the library or for one game. Fast forward
  works in Enhanced and Ace. A PC that cannot keep up runs as fast as it can. Game packages built before this setting stay at
  3x until you rebuild them. A directly started runtime reads `SR_FAST_FORWARD_SPEED`.
- **Texture scaling and the Smart 2D filter.** Two parts of Enhanced and Ace, off by default and in no graphics
  preset: Settings > Enhanced offers **Texture scaling** (2x to 6x, or Off) and **Smart 2D filter** (On or Off), for
  the library or for one game. Texture scaling draws each texture from a larger copy made with xBRZ. The Smart 2D
  filter keeps HUD art and sprites that a game draws one texel to one pixel sharp at an internal resolution above
  1x; in a game that draws smooth-edged text that way it turns the text blocky (*Hot Shots Tennis* and
  *LittleBigPlanet* do, so leave it off for them). The launch line carries `texscale=<factor>` and `smart2d=on`.
  Both change the frames the game can read back; they are admitted as Enhanced items and stay off by default
  ([section 11.3.3](ENHANCEMENT_CONTRACT.md#1133-texture-scaling-and-the-smart-2d-filter-texscale-smart2d)).
  The `SR_TEX_SCALE` and `SR_SMART_2D` environment variables no longer switch them. A game started from the
  player ignores them (the player hands the game an empty value for each, and for `SR_GLYPHS`, so the settings are
  what count); a game's program started by hand with one set stops at once and names the setting to use.
  Each texture a game uploads is scaled once on worker threads (one for each logical CPU but two, 2 to 8), off
  the game's thread: on the development PC (`-O2`, one thread) a 256x256 texture took about 2.0 ms at 2x, 2.8 ms at 4x
  and 4.6 ms at 6x, so a scene change that uploads many textures shows some of them unscaled for a moment. Each
  copy costs factor x factor times the texture's GPU memory (a 256x256 texture at 4x is 4 MB), up to a budget of
  an eighth of the graphics card's memory by default, 512 MB to 2 GB (about 1.2 GB on a 10 GB card;
  `SR_TEX_SCALE_BUDGET_MB` sets another); past it, copies idle for about a second are freed, and when the
  copies in use fill it, new textures are drawn unscaled. Storing copies costs the game's thread up to 8 MB of
  uploads per frame, which can make a busy game drop frames. The scaler builds no lookup table, so it adds no fixed
  memory cost. The rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1010-texture-scaling-and-the-smart-2d-filter).
- **32-bit depth.** A part of Enhanced and Ace, off by default and in no graphics preset: Settings > Enhanced offers
  **32-bit depth** (On or Off) on the Picture tab, for the library or for one game, and the launch line carries it as
  `depth=32`. The Vulkan renderer then tests depth against a 32-bit float buffer instead of the PSP's 16 bits, so
  far surfaces that lie less than one 16-bit step apart stop flickering against each other (z-fighting). It changes
  the frames the game can read back, and a decal drawn with depth writes on can speckle, so it stays off by default
  ([section 11.3.12](ENHANCEMENT_CONTRACT.md#11312-higher-precision-host-depth-depth32-not-yet-admitted)). The
  depth the game reads stays 16-bit. Each depth buffer takes twice the GPU memory (about 8.9 MB instead of 4.5 MB at
  4x). The software renderer keeps 16-bit depth, and a device that cannot make the buffer keeps it too and says so
  in the log. The rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1020-higher-precision-host-depth-depth32).
- **Sharp game text (Experimental).** A part of Enhanced and Ace, off by default and in no graphics preset: Settings > Enhanced
  offers **Sharp game text** (On or Off) on the Picture tab, for the library or for one game, and the launch line
  carries it as `glyphs=on`. It changes the frames the game can read back, so save pictures show the sharp text too,
  and a soft shape drawn like text can get double edges, so it stays off by default
  ([section 11.3.5](ENHANCEMENT_CONTRACT.md#1135-sharp-game-text-glyphs-not-yet-admitted)). It needs an internal
  resolution of 2x or more; at 1x there is nothing to sharpen, and the log says so. There, a small sprite that maps one
  texel to one pixel over a page of anti-aliased text is redrawn from a version of just that rectangle rebuilt at the
  render scale, checked against the game's own bytes. A page with a rebuilt rectangle
  costs the page's GPU memory times the render scale squared (a 256x256 page at 4x is 4 MB, at 8x 16 MB), taken from the
  same budget as texture scaling (`SR_TEX_SCALE_BUDGET_MB`). At most 48 draws of new or changed text per present
  can start a check or rebuild on the game's thread. Text that gets no memory can stay as the game drew it until the
  text or the resolution changes, or its page leaves the texture cache.
  One check can cover a page. Text drawn as triangles or from a page in VRAM stays as the game made it. The rules
  are in [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1013-sharp-game-text).
- **Finer Bezier and spline patches (Finer patches).** A part of Enhanced and Ace, off by default and in no graphics
  preset: Settings > Enhanced offers it as **Finer patches** (2x, 3x, 4x or Off), for the library or for one game,
  and the launch line carries it as `tess=`. It is not on by choosing Enhanced or Ace, because it changes the frames
  the game can read back and alters the GE timing model's clocks
  ([section 11.3.7](ENHANCEMENT_CONTRACT.md#1137-finer-bezier-and-spline-patches-tess)). Each curved patch is drawn
  with factor x factor times the triangles, on the game's thread, up to 262144 vertices a draw, so a scene with many
  patches takes longer to draw. With the developer-only GE timing switch (`SR_GE_TIMING=1`), the extra triangles also change
  when the game's display lists complete and when `sceGeDrawSync` returns in game time: on 8888 targets without
  depth test, later for small patches and possibly earlier for large ones; elsewhere by the finer surface's
  coverage, in either direction. A run's log ends with a `PATCH_TESS: exit` line
  that counts the draws the vertex cap lowered. The rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1014-finer-bezier-and-spline-patches).
- **Supersampling.** A part of Enhanced and Ace, off by default and in no graphics preset: Settings > Enhanced
  offers it as **Supersampling** (2x, 4x, 4x anyway or Off), for the library or for one game, and the launch line
  carries it as `ssaa=`. At a render scale of 3x or more (the Resolution row's, or the graphics preset's), 4x runs at
  2x and the row says why: "About 16 times the graphics work at this resolution; may stutter. Runs at 2x; pick 4x
  anyway." **4x anyway** asks for 4x where the GPU can fit it. If you start below 3x and switch to 3x or
  higher while playing, both 4x choices run at 2x there until the next start, if 2x fits. Older settings files
  with 4x use plain 4x. Supersampling draws every frame at 2 or 4 times the render scale
  on each axis and shows each pixel as the average of
  its samples, which smooths jagged edges; the frames the game can read back do not change. It costs the GPU 4
  times (2x) or 16 times (4x) the drawing work of the render scale alone, on top of it, and GPU memory for the
  larger images: by the renderer's estimate about 17 MB (2x) or 64 MB (4x) at render scale 1, 68 or 255 MB at 2,
  and 272 or 1020 MB at 4; at 8, where 2x already draws as much as 4x does at 4, about four times that. At start the renderer checks that the images fit the GPU; when 4x does not, the run
  uses 2x, and when neither does, it runs without supersampling, and the log says why in either case. The rules
  are in [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1021-supersampling-ssaa).
- **Full 32-bit colour.** A part of Enhanced and Ace, off for a new library and turned on by the Ultra graphics
  preset; Low, Medium, High and Handheld leave it as the library has it. Settings > Enhanced offers it as **Full
  32-bit colour** (On or Off), for the library or for one game, and the launch line carries it as `twin=`. It shows
  16-bit games in full colour without dither by drawing each render op a second time into a host-only copy of each
  render target and depth buffer at the render scale, so it costs extra GPU work and memory; the frames the game can
  read back do not change. The rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1011-full-32-bit-colour-the-host-twin).
- **Smooth far textures.** A part of Enhanced and Ace, off by default and in no graphics preset: Settings >
  Enhanced offers it as **Smooth far textures** (On or Off), for the library or for one game, and the launch
  line carries it as `mips=on`. It is not on by choosing Enhanced or Ace, because it changes the frames the game can
  read back ([section 11.3.8](ENHANCEMENT_CONTRACT.md#1138-smooth-far-textures-mips)). A texture the game gives
  only one level gets smaller copies of itself, which a far 3D surface samples at a high render scale. That
  reduces shimmer on such surfaces, but by little when texture filtering is on: on LittleBigPlanet's first level
  at 4x, distant shimmer fell by 0.1 % with 16x filtering and by 2.2 % without it. The copies are built on the
  game's own thread at the first draw that shows the texture small, so a scene that brings in many new textures
  can stutter; each frame builds about two 256x256 textures' worth, plus at most one more that started under that limit (the rest draw unsmoothed until a later frame), and textures that
  change every frame, such as movies, keep their one level while they change. The copies add up to a third of
  the texture's GPU memory. Through-mode menus and text, alpha-tested cut-outs, textures drawn at their own size
  or larger, and
  textures the game already shrinks itself are drawn as before. A run's log ends with a `HOST_MIPS: exit` line
  that counts the textures and the build time. The rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1016-smooth-far-textures-host-mip-chains).
- **Texture packs (Texture pack).** Experimental. A part of Enhanced and Ace, off by default and in no graphics preset. On a
  game's Enhanced page, **Texture pack folder** picks the folder of a pack you made or downloaded for that game (a folder
  that holds a `textures.zip` is read from that ZIP, and a pack in a memory stick's `PSP/TEXTURES/<disc ID>` is found from
  the stick's folder), and turns **Texture pack** on for it; the row shows the folder's name and how many textures it lists.
  **Add a texture pack (.zip)** takes a pack's ZIP instead and keeps a checked copy under
  `texture-packs/<disc ID>` in the data folder ([how it works](YOUR_OWN_GAMES.md#texture-packs)). Packs use the
  layout PSP emulators read (a `textures.ini` and hash-named PNG or DDS files), and Nakagawa ships none. A pack whose folder,
  ZIP or `textures.ini` cannot be read, or whose `[games]` section lists other games only, is refused with the reason,
  before it is stored and again before each launch, where **Play without the pack** starts that run without it. An image the pack lists that is missing or does not decode is
  skipped on its own, and that texture is drawn as the game made it.
  The launch line carries `texpack=on` and `SR_TEX_REPLACE` names the folder or ZIP. It changes the frames the game
  can read back ([section 11.3.4](ENHANCEMENT_CONTRACT.md#1134-texture-replacement-texpackon)); the rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1012-texture-replacement), and how to use one is in
  [`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md#texture-packs).
- **Soft shadows.** A part of Ace only, off by default and in no graphics preset: Settings > Enhanced offers it as
  **Soft shadows** (On or Off), for the library or for one game. In a game whose package names its shadow
  textures, it draws those small blob shadows with a smooth edge instead of a stepped one, at every render scale. No
  game's package names any yet, so a run with it on says on one `ACE_MODE: shadow unavailable` line that nothing is
  declared and draws as before. The launch line carries `shadow=soft`. It changes the frames the game can read back
  ([section 11.3.13](ENHANCEMENT_CONTRACT.md#11313-soft-shadows-shadowsoft-not-yet-admitted)); the rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1023-soft-shadows).
- **Smooth lines.** A part of Ace only, off by default and in no graphics preset: Settings > Enhanced offers it as
  **Smooth lines** (On or Off), for the library or for one game. At a render scale above 1x it draws a slanted line as
  one straight strip, one PSP pixel wide, instead of a stair of squares; horizontal and vertical lines stay as they are.
  The launch line carries `lines=smooth`. It changes the frames the game can read back
  ([section 11.3.14](ENHANCEMENT_CONTRACT.md#11314-smooth-lines-linessmooth)); the rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1029-smooth-lines-linessmooth).
- **Unclipped sound.** A part of Enhanced and Ace, off by default and in no graphics preset: Settings > Enhanced
  offers it as **Unclipped sound** (On or Off), for the library or for one game, and the launch line carries it as
  `peak=limit`. Some games add up more sound than the PSP's 16-bit mix can hold, and the PSP cuts the peaks off;
  with the part on you hear the same mix with those peaks turned down smoothly by a limiter instead, and everything
  below them at the PSP's own level. Only the sound you hear changes: the game's own sound data is the PSP's, and a
  recording keeps the game's copy. The sound plays 1.6 ms later, and the limiter runs on every sound the game
  plays. The rules are in
  [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md#1022-unclipped-sas-mixes-through-a-true-peak-limiter-peaklimit).
- **Where your data lives.** By default, expanded and converted discs and built games are in the per-user data folder
  (`%LOCALAPPDATA%\Nakagawa\data` on Windows), with saves and settings in sibling folders. An update unpacks into
  a new program folder. Unpacking does not change your data, but starting a game can copy old saves into
  the shared stick. If you use [portable mode](#portable-mode-portabletxt), follow the
  copy and verification steps there before removing the old release. A fresh install keeps its settings, data and saves
  in one `Nakagawa` folder: `%LOCALAPPDATA%\Nakagawa` on Windows, `$XDG_DATA_HOME/Nakagawa` (else
  `~/.local/share/Nakagawa`) on Linux, and `~/Library/Application Support/Nakagawa` on macOS. Linux keeps
  the cache in `~/.cache/nakagawa-recomp` and the logs in `~/.local/state/nakagawa-recomp/logs` (or under
  `$XDG_CACHE_HOME` and `$XDG_STATE_HOME`); an XDG variable that is not an absolute path is ignored, as
  the XDG specification says. Without `HOME` (or an absolute `$XDG_DATA_HOME`) there is no data folder,
  and the Python tools stop with `DATA_DIR_UNAVAILABLE`. Games launched from packages
  normally use one shared Memory Stick in the active profile's `saves` folder:
  [Your saves: the shared Memory Stick](#your-saves-the-shared-memory-stick).
  v0.0.4 and older keep each game's saves in its own `saves/<DISC_ID>` folder.
- **If you used an earlier Linux or macOS build.** While any of its folders exists, Nakagawa keeps
  using it, even an empty one: on Linux `~/.local/share/nakagawa-recomp` (or
  `$XDG_DATA_HOME/nakagawa-recomp`), its `saves` folder, and `~/.config/nakagawa-recomp` (or
  `$XDG_CONFIG_HOME/nakagawa-recomp`); on macOS the `config`, `data` and `saves` folders in
  `~/Library/Application Support/NakagawaRecomp`. Nakagawa does not move the profile into the new location.
  A packaged game can still copy old saves to the shared Memory Stick inside the active profile. If the new
  `Nakagawa` folder exists too, the library screen and the log
  name both and point to [Switching to the new data folder](#switching-to-the-new-data-folder),
  which has the steps and two known limits. The command-line tool also names both folders when it
  uses the default one. Windows and Android have one data folder
  and nothing to switch.

### Switching to the new data folder

This is only for a Linux or macOS default profile still using its earlier folders. If you use a portable
profile or `--user-data-root`, keep it separate; it does not use this default-layout switch. Nakagawa
does not move earlier folders automatically. Copy each part to its matching new location:

| Earlier folder | Goes to |
| --- | --- |
| Linux: `~/.local/share/nakagawa-recomp/saves` (or `$XDG_DATA_HOME/nakagawa-recomp/saves`) | `~/.local/share/Nakagawa/saves` (or `$XDG_DATA_HOME/Nakagawa/saves`) |
| Linux: the rest of `~/.local/share/nakagawa-recomp` (or `$XDG_DATA_HOME/nakagawa-recomp`) | `~/.local/share/Nakagawa/data` (or `$XDG_DATA_HOME/Nakagawa/data`) |
| Linux: `~/.config/nakagawa-recomp` (or `$XDG_CONFIG_HOME/nakagawa-recomp`) | `~/.local/share/Nakagawa/config` (or `$XDG_DATA_HOME/Nakagawa/config`) |
| macOS: `~/Library/Application Support/NakagawaRecomp/config`, `data` and `saves` | `~/Library/Application Support/Nakagawa/config`, `data` and `saves` |

On Linux, copy the earlier saves to `Nakagawa/saves` separately. Copying them only inside
`Nakagawa/data` puts them where the new default profile will not read them. The new settings folder
is in the data home, not in `$XDG_CONFIG_HOME`. Use the `$XDG_DATA_HOME` forms only when
`XDG_DATA_HOME` is set to an absolute path; otherwise the new folder is under `~/.local/share`. The
cache and the logs are not part of the switch: on Linux they stay in `~/.cache/nakagawa-recomp` and
`~/.local/state/nakagawa-recomp/logs`; on macOS the earlier `~/Library/Caches/NakagawaRecomp` and
`~/Library/Logs/NakagawaRecomp` can stay or go, and the new ones are made in the `Nakagawa` folder.

The data folder's `library.json` can refer to an original source image, a converted image and a staged
copy through `source_image_path`, `iso_path` and `prepared_root`. Copying the profile does not change
those paths. Keep the original inputs where you can still use them. Do not delete either profile to clear old paths.

1. In **About**, note the active data folder. Close Nakagawa, its games and tools. Make and verify a
   separate backup of its complete data, settings and saves. If both layouts contain data, back up each separately.
2. Copy into an empty destination using the table above. If `Nakagawa` already exists, set it aside intact after
   backing it up; do not copy over it. On Linux, copy `saves` to its own destination and copy the rest of
   the old data separately.
3. With all copies closed, temporarily rename only the earlier profile folders out of the way, leaving the backups
   intact. Do not rename a parent of the new profile or leave a link at an old path. Start Nakagawa and check
   **About** names the new data folder before editing the library or saving.
4. If a game still points into the old profile, re-add it from the retained original image and check its image,
   source-image and prepared paths. Re-adding can keep the old prepared path; if it does, re-stage the game
   against the new data root and check the paths again before playing.
   Rebuild if the player asks. Load a known save in each affected game before saving new progress.
   If the new root or a save cannot be verified, close Nakagawa, put the old folder names back and keep both
   profiles and the backups. If you cannot isolate and verify the new profile, keep the old one.

Two known limits:

- **A start that cannot see the earlier folders uses the new folder for that run.** When the
  earlier folders are there but that start cannot see them (they are on a drive that is not mounted
  yet, or a folder above them may not be searched), it uses `Nakagawa`, and everything written in that run stays
  there: settings, saves, games added to the library, imported fonts and built games, not only
  settings. The next start that sees the earlier folders uses them again and reads none of it; the
  library screen then names both folders. Keep both layouts and back them up before deciding which files to bring over.
- **An older Nakagawa brings the earlier layout back.** Running a Nakagawa from before this change
  once after a fresh install (an earlier release, or a player or tool from an older source checkout)
  creates an earlier folder such as `~/.local/share/nakagawa-recomp`. From then on every start uses
  the earlier layout and the `Nakagawa` folder goes unused, until you move the earlier folders away
  with the steps above. The library screen names both folders while this lasts.

### Your saves: the shared Memory Stick

Games launched from built packages normally use the same Memory Stick: the `Memory Stick` folder in
Nakagawa's `saves` folder ([#2744](https://github.com/Jstar269/nakagawa-recomp/issues/2744)). On Windows that is
`%LOCALAPPDATA%\Nakagawa\saves\Memory Stick`, beside the `data` folder and not inside it; in
[portable mode](#portable-mode-portabletxt) or with `--user-data-root` it is `saves\Memory Stick` inside that data
folder. The `saves` folder holds:

| In `saves/` | What it is |
| --- | --- |
| `Memory Stick/` | the shared stick; its `PSP/SAVEDATA` holds saves for games using this stick |
| `<DISC_ID>/` and the other per-game folders | the Memory Stick of each game in v0.0.1 to v0.0.4, on Android also in v0.1.0. The first shared-stick copy leaves these originals intact. An older player can still read and write them; changes do not sync between these folders and the shared stick. When an older player saves into one after the copy, or makes a new one for a game it had not played before, Nakagawa says so when it starts and marks the game in the library, with the date of that save, and the game's **Saves** page offers **Bring in** ([#4585](https://github.com/Jstar269/nakagawa-recomp/issues/4585)) |
| `Kept copies/` | a save Nakagawa set aside rather than overwrite: the other copy when two old folders held different versions of one save, a file whose name is a folder in another old folder, and a save that a restore, **Add a save** or **Bring in** replaced or did not make active, or that you set aside |
| `.<DISC_ID>-remove-<date>`, which your file manager may hide | a game's saves while a removal deletes them. If Nakagawa or the PC stops then, the next start puts them all back, or, once their deletion has begun, deletes the rest and says so in the library. It deletes only when the backup made before the removal is still there and reads whole, or you chose to go without one. If it isn't, or something else is unclear, it deletes nothing and names the folder. The folder also stays when a save in it couldn't be deleted. You can delete it yourself (from an unpacked disc copy they are in `data/games/.<DISC_ID>-memstick-remove-<date>` instead) |
| `nakagawa-saves.json` | the layout record: whether the stick is in place, and what happened to each old folder |
| `.nakagawa-migration/`, `.nakagawa-claims/`, `.nakagawa-stick.lock`, `.nakagawa-stick.owner` | Nakagawa's own bookkeeping: the first move's plan and progress, which saves each game made, and the lock below |

**How much fits.** The shared stick holds 32 GB: saves, data installs, homebrew and anything else in the
`Memory Stick` folder, for all games together. The free space of the drive it is on limits it too. When either
runs out, a game that saves gets the PSP's "no free space" error and shows its own message. Delete what you no
longer need from the folder, or free up space on the drive, then save again. A game sees at most 2 GB, because
some games misread a larger stick as full, so the free space a game shows can be less than there really is.

**How full it is.** A game's **Saves** page says how much of the shared stick is used, for all games together.
With less than 512 MB left, on the stick or on its drive, the page says so and names the largest folders.

**A save the game can't use.** A stop in the middle of a save, or files changed by another program, can leave a save
that Nakagawa can't recover. The game then can't load or save it. Nakagawa keeps every file, and says so in the game
and again in the library after you quit. The game's **Saves** page then offers **Set this save
aside** for that save until you close Nakagawa or play the game again without the problem. It moves the save's whole
folder, unchanged, to `Kept copies/<DISC_ID>-aside-<date>/PSP/SAVEDATA/`, so the game can make a new save. For a game
that still uses its own folder, `<DISC_ID>-aside-<date>` is beside that folder. Nothing is deleted.
A save that another game uses too can't be set aside. An encrypted save, or one whose `PARAM.SFO` can't be read, is
also left unchanged, but only a message in the game says so: the library and the **Saves** page don't show it.

**A save you were never shown.** A game's save list can show a save as "Unavailable" when it can't be read at that
moment. If you save there anyway, Nakagawa keeps the old save beside the new one, in the same folder under
`PSP/SAVEDATA`: files named `.nakagawa-kept-replaced-<file>`, then `.nakagawa-kept-replaced.2-<file>` and so on. The
files with one number belong to one save. The first copy and the newest three stay. When there are more, one between
them is deleted, and the game window says so. To get a save back, close the game, back up the folder, and give the
files of one number their old names. Backups and **Remove from library** treat the copies as part of the save
([#6008](https://github.com/Jstar269/nakagawa-recomp/issues/6008)).

**One game at a time.** A game holds the stick while it runs. Starting another game, from this or
another copy of Nakagawa that uses the same data folder, stops with `STICK_IN_USE` and names the game
that is running when it can: close it, then start the other. While a game holds the stick, the Saves page does not
change it either. A stopped game holds the stick until its program has really ended.

**Copying your saves to another computer.** Copy the whole `saves` folder, not only `Memory Stick`. When
`nakagawa-saves.json` or `Memory Stick` is missing from it, moved or renamed for example, no game starts and the
Saves page changes nothing: both name the folder it belongs in. A game also needs permission to read and change
your saves. After copying them from another account, check the permissions on the folder named on the
error card. On desktop, **Open save folder** opens that folder.

**The first start copies your saves.** The first time a built game starts, Nakagawa copies the saves
from the old per-game folders onto the shared stick before the game starts. The start screen shows
"Copying your saves" and the count while copies remain. **Cancel** stops
after the save being copied and goes back to the library; the next start carries on from there,
and so does the next start after a crash. The old folders are only read, and they stay your saves
until the copy finishes, so when one changed in between (an older player saved into it, say), the
next start sets the unfinished copy aside in `saves/.nakagawa-migration/set-aside-<date>` and copies
the saves again from the old folders as they are now (`MIGRATION_RESTARTED` in the log). A folder
that can't be read stops that start, but what is already copied stays. A file that isn't part of the
copy, such as a file manager's `desktop.ini`, goes to a `set-aside-<date>` folder too, and the copy
goes on. When the
move finishes, the game starts, and from then on each game's Saves page works on its saves on the
shared stick. When two old folders held different versions of one save, the library says once which
copy is on the stick and where the other is kept, and the game's Saves page lists its kept copies.
Two old folders with the same version share one kept copy, which each game's Saves page lists.

**Settings > Saves.** If the move stopped because Nakagawa could not check its record or a copy,
back up the whole `saves` folder first. Choose **Restart the copy** if offered and confirm. This sets
the unfinished stick, kept copies and move record aside together under `.nakagawa-migration`.
The next start copies from the old folders. An existing `Memory Stick` stays in place. If the
restart fails, leave everything intact and use **Copy details** on the launch error.

After the move, this page shows counts from the first copy and how many old folders remain.
If there were no old saves to move, the page shows zero save groups.
Use **Next** to browse different versions by path and source folder. **Use the other copy**
checks the selected version against the move record. Confirming changes the whole save for all
games. The previous version stays in `Kept copies/Move-add-<date>`. A file that conflicts with
a folder cannot replace it.

After checking your saves in the game, you can confirm **Remove the old per-game save folders**.
Keep a backup for older players. Nakagawa checks the moved folders and their copies on the stick
or in `Kept copies` against the first move. If a game has saved again since the move, the first
version of that save goes to `Kept copies` first. A change in an old folder blocks removal.
Skipped folders stay.
If cleanup stops partway, keep any `set-aside-` folders under `.nakagawa-migration`.

**Start without these saves.** If the first copy stops because old folders cannot be read or have changed,
the game does not start. If Nakagawa knows which folders to skip, it lists them or shows a count.
Choose **Copy details** for the list. If you need those saves now, choose **Back to library** and leave the
save folders and any copies in place.

If offered, **Start without these saves** retries the launch and tries to skip the listed folders. If one of
them changes or becomes readable while the shared stick is still being set up, a new copy can include it. The
originals stay in place. Once the shared stick is ready, a skipped folder is not brought in automatically.
When the folder is readable, use **Bring in** on the matching game's **Saves** page if the action is
available. If the stick already holds a different version, it stays active and the imported copy goes to
`Kept copies`.

**Before going back to a version that uses per-game saves.** Close both players and games. Keep your
pre-update backup. Separately back up the new player's profile, including all of `saves`, and any custom
Memory Stick you used. Neither player should use the backups directly.

Unpack the older ZIP into a new, empty folder that the Windows account running it can access. Do not copy a
backup over an existing installation. Make a working copy that matches your pre-update backup:

- **Default Windows:** To keep the default layout without sharing the live profile, sign in as another Windows
  user who can read the older ZIP, the backup, and the game image. Paste `%LOCALAPPDATA%` into File Explorer's
  address bar. Set aside any existing `Nakagawa` folder intact. Copy the backed-up `Nakagawa` folder there,
  with `saves` beside `data`. Stay signed in as that user. Use no marker or data-folder option.
- **Portable:** If the older player supports portable mode, copy the backed-up `data` folder into the
  newly unpacked `bin` folder beside `nakagawa_player.exe`. Copy `portable.txt` there too, or
  [create an empty marker file](#portable-mode-portabletxt) if you no longer have it. The saves belong
  in `bin\data\saves`. You do not need a second account or a data-folder option.
- **Custom data folder, or portable backup without marker support:** If the older player supports
  `--user-data-root`, copy the backup's contents (the contents of `data` for a portable backup) into an
  empty folder. If the backup contains `saves`, it belongs directly inside that folder. Do not use the
  `data` subfolder of a default Windows backup for this route. You do not need a second account.

If you cannot make a separate working copy, stop and keep both backups.

**Optional: try a newer save.** Skipping this step leaves newer progress where it is. The older player will
not pick it up automatically and may show only the old saves, or none if you used a custom stick. With both
players closed, look under `saves\Memory Stick\PSP\SAVEDATA` in the new profile's backup, or under
`PSP\SAVEDATA` in the backup of the custom stick the game used. If you cannot identify the save, skip this step.
In the working copy, open `saves`, then the folder named for the game's disc ID, then `PSP\SAVEDATA`.
Create any missing folders. Set aside any same-name save folder intact before copying the whole newer save
folder. Do not merge folders or change either backup.

**Start the older player.** Open its `bin` folder in File Explorer. If you are sure `SR_MEMSTICK` is not set
and are not using `--user-data-root`, open `nakagawa_player.exe` directly. Otherwise type `powershell` in the
address bar, press Enter, and run these lines in that window:

```powershell
Remove-Item Env:SR_MEMSTICK -ErrorAction SilentlyContinue
.\nakagawa_player.exe
```

For the custom data-folder route, use `.\nakagawa_player.exe --user-data-root="C:\path\to\rollback-data"`
as the second line, with the full path of your working copy. This clears the stick override only for this
PowerShell window and programs it starts. Use the same launch method whenever you reopen the older player.

If **About** shows the data folder, check it before starting a game. In the default layout it shows
`Nakagawa\data`, beside `saves`. **About** does not check the stick override. If the copied library cannot
find the image or prepared files, keep the originals and set up the game from an image this account can read.
Load a checkpoint you recognize before saving. If the test save fails, close the game and player, move the
test save out of the working copy, and put the old folder back if you set one aside. Back up any new progress
before switching versions again.

**`SR_MEMSTICK` still wins.** An explicit folder accepted by the path and writability checks is used instead of the
default, without the shared-stick copy or lock. If the checks refuse the folder, Nakagawa does not fall back to
the default. On POSIX, these checks do not identify the volume as local, removable or network-backed.

**On Android**, versions up to v0.1.0 keep each game's own folder. Later ones share the stick: the game runs in an
app process of its own, which holds the stick's lock too, so the stick stays in use while the game runs, even if
Android ends the launcher first. A game that can't get the lock doesn't start, and the system log names
`STICK_HANDOFF_FAILED`.

## Install, update and uninstall (Windows)

Nakagawa is a portable ZIP ([#324](https://github.com/Jstar269/nakagawa-recomp/issues/324)), and a release can also
carry a per-user installer, [`Setup.exe`](#windows-installer-setupexe). v0.1.0 has both; v0.0.3 and v0.0.4 are the ZIP only. In a normal install the unpacked folder, or the installed
program, holds nothing you create, so installing and removing it never touches your games or saves.
[Portable mode](#portable-mode-portabletxt) is the exception: there your library, saves and settings are in the
`data` folder beside `nakagawa_player.exe`, so deleting the program folder deletes them. Copy that `data` folder
somewhere safe before you delete or replace a portable copy.

**Install.** Unpack `nakagawa-recomp-<version>-windows-x64.zip` into a folder of your choice (a folder you can't
write to works too: games are built in your data folder) and start `bin\nakagawa_player.exe`. Choose **Add a game** on Welcome or
**Start setup wizard** in the empty library and pick your disc image.
**Build game** queues the build. **Skip** adds the game so you can build later
from the library. On a device that cannot build games, import a package built on your computer.
While the game builds, choose how games look, set up a connected controller, choose a nickname and game
language, and decide whether to hear about newer versions ([Network use](#network-use)). You can play
when ready or go to the library and let the build finish. See [`FIRST_GAME.md`](FIRST_GAME.md) for a demo.

### Adding a folder

Use **Choose a folder** on Welcome. Later, open **Add game** (+) in the library and choose
**Choose a folder**. An empty library shows **Add files or a folder**.
Pick a folder or select several files. On a computer you can also drop them onto the window.
Nakagawa looks in subfolders too. It leaves the files in place and reads the title and icon
from each game it can identify in an ISO, CSO, ZSO, CHD or PBP. **Cancel** adds nothing.

Clear any ticks you don't want, then choose **Add** with the number of games. The count leaves out
games with the same disc ID, including games already in your library. Open **Details** for names
and reasons. If a game needs a check to tell it apart, pick its file on its own.

Adding games this way starts no builds. Keep all the ticks or choose a few games and select
**Set up** to check the discs and queue builds on a computer. To do this later, choose
**Add game**, then **Set up games**. Choose **Look again** there to check the last
folder for new games. Nakagawa never watches the folder.

On Windows, the picture and sound pause while you move or resize the game window.
When you let go, the game picks up where it stopped.

**Game language** in Settings beside Nickname sets the language many PSP games start in. In
`settings.json`, `"game_language": "auto"` uses the device language if the PSP supports it and English
otherwise. A number from 0 to 11 selects a PSP language. The player passes the number in
`SR_GAME_LANGUAGE`. A saved system registry language takes precedence. Without the variable the
registry still defaults to English.

For a Start-menu or Desktop entry, right-click the executable and
choose **Pin to Start**, or send a shortcut to the Desktop. From a source checkout,
`python tools/stage_install.py --dest "<folder>" --start-menu-shortcut --desktop-shortcut` stages the same layout and writes
both shortcuts with the player's taskbar identity, so the player and the games it starts share one taskbar
button. The ZIP itself writes no shortcut. Staging checks the player build's `.player-identity-*` stamp against
the commit exported into `source/` and stops with `INSTALL_PLAYER_SOURCE_MISMATCH` if the executable was built
for another commit or an unfinished build; pass `--allow-player-source-mismatch` to downgrade that stop to a
warning (executables without a stamp warn and still stage).

**Add to Steam** ([#2152](https://github.com/Jstar269/nakagawa-recomp/issues/2152)), on Windows and Linux; the
player does not offer the shortcut on Android or macOS. To start a game from Steam
(for Steam Input, Big Picture or a handheld), exit Steam, open the game's page in the player, and choose
**Add to Steam**. Choose the Steam account if more than one has signed in on this system, then **Add to Steam**
again. The shortcut starts the player executable with `--launch-title=<disc ID>` from the player's own folder, which
starts that game without opening the player's window and waits for it to end, so Steam shows it as running. When two images in your
library share a disc ID (a retail disc and its translation), the value also names the image, `<disc ID>:<SHA-1>`; a
player started with `--user-data-root` passes that folder on too. Start Steam afterwards to find the game in your
library; no restart is needed. A game started from its shortcut, or with `--launch-title` from another launcher, has no
[achievements](ONLINE_FEATURES.md#retroachievements) and sets no Discord status yet: start it with **Play** in the
player for those ([#5660](https://github.com/Jstar269/nakagawa-recomp/issues/5660)).

This works on your system only and makes no network call or download. On Windows, Steam's folder comes from the
current user's registry setting. On Linux, it checks `$HOME/.local/share/Steam` and `$HOME/.steam/steam`; it does not
require Steam to be installed through the system package manager. The account names come from Steam's own
`config/loginusers.vdf`. It edits the binary `shortcuts.vdf` in that account's `userdata/<account>/config` folder.
On Linux, Steam must be closed: Nakagawa checks `$HOME/.steam/steam.pid`; a missing file means Steam is closed,
while a live PID or an unreadable or malformed file means it may be running, so the write is refused. Before it
writes, it copies the file to
`shortcuts.vdf.nakagawa-backup-<date>-<time>` and reads the copy back; if that fails it writes nothing. It writes a
temporary file and renames it over the original. Steam rewrites this file when it exits, so while Steam runs
nothing is written: exit Steam first (Nakagawa never closes it). Entries Nakagawa did not write are copied byte for
byte, and a file it cannot read is left untouched. Choosing **Add to Steam** again for a game already there changes
nothing. After an update, which unpacks into a new folder, or after moving a portable copy, choosing it again updates
that game's shortcut to the new folder instead of adding a second one: only its program and start-in folder change,
and its play time and collections stay. When **Add to Steam** writes a shortcut cleanly, it also copies the game's own
local `ICON0.PNG` and `PIC1.PNG` (from the disc or prepared game folder; nothing is uploaded or fetched online) into
that account's `userdata\<account id>\config\grid\` folder under that game's own shortcut ID (`<appid>_icon.png`
and wide capsule `<appid>.png` from `ICON0.PNG`, falling back to `PIC1.PNG` for the wide capsule if `ICON0.PNG` is
absent; and hero banner `<appid>_hero.png` from `PIC1.PNG`). Steam takes a shortcut's icon only from the shortcut
itself, so a new shortcut names `<appid>_icon.png` as its icon; a shortcut that was already there keeps its own icon
setting. Both PSP images are landscape (`144x80` and `480x272`) and
do not fit Steam's 2:3 vertical portrait capsule (`<appid>p.png`), so the portrait capsule is left empty rather than
cropping, stretching, or inventing art; you can set portrait cover art manually in Steam. The pictures are optional: one
that cannot be read, is empty, is over 1 MiB or is not a well-formed PNG is left out and named, and the shortcut is
still added. As with `shortcuts.vdf`, nothing is written while Steam runs, existing pictures for that app ID are kept
rather than silently overwritten unless explicitly replaced, and every written picture is read back to verify. If a
picture cannot be written after the list changed, the list is put back and the failure is named; if the list cannot be
put back, its saved copy is kept and named. Nakagawa never removes a shortcut or the pictures it copied.

**Update.** A copy installed with `Setup.exe` updates by running the next release's Setup (see [below](#windows-installer-setupexe)). For a ZIP copy, **CHECK FOR UPDATES** only looks for a newer release. A build that carries an update-signing key ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md)) can then download its ZIP and install it, two more clicks; installing unpacks the verified ZIP into a new folder next to the running one and leaves the old
one. Players through v0.0.4 lack the key. Download v0.1.0 by hand from the release page. Unpack the new ZIP into a new folder. A separate ZIP folder still uses the same
default profile.
Back up the active profile before starting the new version. For a portable profile, follow the
[copy and verification steps below](#portable-mode-portabletxt). If you already use `--user-data-root=<folder>`,
back up that root and reuse its absolute path for an in-place update, or copy the whole root and point the
new player at the copy for isolation. Check **About** before starting a game. Keep the old program and any files
inside it until you know the new copy uses the intended data folder, starts your game and loads a known save.
Showing files on the Saves page is not enough.

**Uninstall the program.**

- A ZIP you unpacked: close the player first. Before deleting a program folder, verify a separate copy of any
  games, saves or other data inside it. For portable mode, this includes `portable.txt` and the whole `data`
  folder. If an explicit data root is inside the program folder, back up that root too. Only then delete the
  program folder if you still want to remove it. Per-user data and shortcuts outside it stay in place.
- A folder made by `tools/stage_install.py --dest`: run
  `python tools/stage_install.py --uninstall --dest "<folder>"` (add `--dry-run` to see the list first). It removes
  managed entries such as `bin\`, `source\`, and the shortcuts and desktop entries from the install
  record that still start this copy. One that starts another copy, or that it cannot read, stays and is listed
  under `skipped_integration`. Move files you added inside managed directories before uninstalling. In a regular `bin` directory
  the uninstaller keeps `data` and `portable.txt`, each also without the other. It also keeps entries with those
  names in a regular `bin.old` directory left by an interrupted update. On Windows the names are matched
  without regard to letter case. On Linux the names must match exactly. The install marker stays when any
  portable entries are kept.

**What stays after an uninstall, and how to remove it.** The table shows the default Windows layout under
`%LOCALAPPDATA%\Nakagawa`. In portable mode or with `--user-data-root`, the chosen folder is the data root
itself, with `cache`, `saves`, `config` and `logs` inside it. In every layout, **Settings > Build tools and cache**
can clear the shared library cache at `<data root>/cache/shared-libraries/`.

| Folder | Holds | To remove it |
| --- | --- | --- |
| `data/` | the library, built games and their build cache, expanded or converted discs and decrypted files (`discs\<DISC_ID>`, `titles\<DISC_ID>`), imported fonts, downloaded or unpacked build tools | **Remove from library** on a game removes what Nakagawa built for it; its disc copy and decrypted files go only when you tick them, and the size is shown first. **Settings > Factory reset** moves the folders aside, or deletes them if you choose that ([below](#factory-reset)). |
| `cache/` | the platform cache folder | Close the player and delete the folder |
| `saves/` | the shared `Memory Stick`, the older per-game folders, `Kept copies` and the layout record ([what each is](#your-saves-the-shared-memory-stick)) | **Remove from library** keeps a game's saves unless you tick them; then it backs them up first and deletes only the game's own saves on the shared stick. Otherwise delete the folder by hand |
| `config/` | `settings.json`, and `go-offline` while [Go offline](ONLINE_FEATURES.md#go-offline) is on | **Factory reset**, or delete the folder |
| `logs/` | the player's, the games' and the builds' logs, in one folder | **Settings** opens it; delete what you like |

A build that was stopped can also leave a small folder `nakagawa-build-…` in `C:\ProgramData`, if the user folder
has a name such as `Łukasz` or `O'Brien`. It holds only links to folders, and the next such build removes it. One
from a 3DS build is named `nakagawa-build-for-…`, and the next 3DS build of the same game removes it.

Before play, Nakagawa backs up the game's saves if they changed since the last automatic backup.
On the shared Memory Stick these are only this game's saves, so another game's saves never start or
fill one. A game whose saves aren't there yet, and on Android every game, has them in a folder of its
own, and the same rules hold for it. Files that a disc game installed in `PSP/GAME` are not in the
backup: the game can copy them from its disc again. The same goes for installed data that you copied from
a PSP, which keeps it beside the saves in `PSP/SAVEDATA`. Nakagawa checks for a folder with `PARAM.SFO`,
game data besides the pictures and sound, and no subfolders. It treats it as installed data only if every
file except `PARAM.SFO` matches a file in the disc's `PSP_GAME/INSDIR` by name, size and contents.
If the comparison fails, Nakagawa treats the folder as a save.
A homebrew program keeps its saves among its own files, in its folder in `PSP/GAME`. Nakagawa knows those
files from the copy it made when you added the program, so this backup and **Back up saves** hold what the
program wrote or changed there; when that is too big for one, the library says that the automatic backup
failed. A save that already was in the folder when you added the program looks like one of its own files, so
the small ones go along: files of up to 2 MB, and 8 MB of them together, the smallest first. That holds for
the backup before its first start too, when nothing of the program is on the Memory Stick yet. **Restore** puts
each file back that is different now. One of the program's own files that is too big for the backup, and that
the program changed after it, comes from Nakagawa's copy. A file that the program made after the backup stays.
If the program was changed or removed after the backup, or one of its files has no place in the folder any
more, none of its files are restored, and the message names the folder; add the program again as it was, start
it once, and restore then. When Nakagawa can't tell the files apart, because its copy is gone or another
version is in the folder, the backup holds the whole folder. A big file that came with the program is only in
Nakagawa's copy, so a backup from before you removed or updated the program can't bring it back.
The backup result names the files left out by these limits. It shows up to six names and a count of the
rest. For a backup before play, look in the library. Keep a copy of the original folder before you update
or remove the program.
A backup holds up to 512 MB and 4,096 files. **Back up saves** also takes the game's installed data
when it fits beside the saves; a folder that doesn't is left out and named. **Remove from library**
never deletes a folder on the shared stick that is left out like this, also when you chose **Delete
without a backup**: it stays there, and the message names it. In a game's own folder it asks first whether
everything goes without a backup.
**Settings > Game > Auto save backups** keeps five versions per game by
default. Use **−** and **+** to choose **Off** or one to twenty versions. **Off** stops taking and rotating
automatic backups. Only **Before play**
backups count toward this limit. To recover an older version, open the game's **Saves** page,
find the backup in the list and choose **Restore**. If a backup fails, the game still starts
and the Library shows a notice. A save that another program changes during the backup, also on the
second try, fails it, and the developer log names the file. A developer launch using a different Memory Stick folder
uses its own saves and skips the automatic backup. If that folder holds files and automatic
backups are enabled, the developer log records `SAVE_BACKUP_SKIPPED`.

Your disc images on your own drives are never touched. If Setup installed the program, tick **Also delete my games,
saves and settings** on the uninstall page and confirm. That deletes the five folders in the table from
`%LOCALAPPDATA%\Nakagawa`, and the RetroAchievements sign-in token from Credential Manager. Without the tick, or when
you delete `%LOCALAPPDATA%\Nakagawa` yourself, the token stays until you choose **Sign out** in the player. Factory
reset removes the token too.

**What the uninstaller never deletes.** You may have some of these. Look at each one yourself, keep any save you still
want, and delete the rest by hand:

- **A portable copy's data:** `bin\data` in that copy's folder.
- **A data folder you chose** with `--user-data-root`.
- **A Memory Stick folder you chose** with `SR_MEMSTICK`. It can hold saves that are nowhere else.
- **Factory reset backups:** a `-backup-<time>` copy of each folder the reset moved, next to where the folder was. A
  reset that couldn't delete everything leaves a `-deleting-<time>` folder there.
- **The folder old versions used:** `%USERPROFILE%\Nakagawa\data`. Nakagawa never moves or deletes it.
- **A data folder that is a junction or symbolic link.** The link and the folder it points to both stay.
- **Steam:** the shortcut and pictures **Add to Steam** made, and the `shortcuts.vdf.nakagawa-backup-<time>` copies
  next to Steam's `shortcuts.vdf`. Remove the shortcut in Steam.

**Saves and a real PSP.** Nakagawa can't read an encrypted PSP save yet
([#2577](https://github.com/Jstar269/nakagawa-recomp/issues/2577)): **Add a save** refuses it and leaves your saves as
they are. Saves made in Nakagawa are plain, unencrypted files, not in the form a real PSP reads.
PPSSPP reads unencrypted saves, but no save-exchange check has been run for each title. Don't copy Nakagawa's saves
over the save folder on your PSP's Memory Stick. Before you copy anything onto that card, keep a backup of your PSP's
saves on your PC.

### Factory reset

**Settings > Factory reset** takes Nakagawa back to a first run. The card
names the folders on your system and offers two ways:

- **Reset and keep a backup** adds `-backup-<time>` to the names of the config, data, cache and saves folders. To undo
  it, close Nakagawa, move any new folders aside and rename the backups to their old names. Logs stay where they are;
  disc images inside those folders move with them.
- **Reset and delete everything** asks a second time. That card says what is lost, your saves and save backups included,
  and how much space it frees. You can't undo it. The `-backup-<time>` folders of earlier resets stay. Logs and the
  disc images inside those folders stay, unless you choose **Also delete logs and disc images**, which is off each
  time. The disc images are everything in `data/discs` and `data/imports`, each `.iso`, `.cso`, `.zso`, `.chd` and
  `.pbp` file, whether you added it or not, and any other file in your library. The library file is read again for
  this, so a game that another Nakagawa window added counts too. An image under another name that is
  not in your library is deleted. If Nakagawa can't tell which images there are, because your library didn't load or
  it can't read a part of the folders, it deletes nothing. The same goes for something that stays and has too long a
  path: the reset adds 25 characters or more to it for a moment, and Windows takes about 260.

A disc image anywhere else is never touched, in either case. If a folder can't be moved, because a program has a file in
it open, the reset stops and nothing is deleted. If a moved folder can't be deleted completely, Nakagawa names it: look
in it for anything you want to keep, then delete it yourself. If the PC stops in the middle of it, what is left keeps
a name ending in `-deleting-<time>`, and Nakagawa's log names it at the next start. A folder that is a link to another
place can be reset only with a backup, and so can a folder inside a `Nakagawa` folder that is such a link. Logs
behind a link are never deleted: the reset names their folder instead. If another program changes the library while
the reset works, the reset deletes none of the folders it moved and names them.

Factory reset supports separate config and data folders. A legacy Linux profile can also be reset when config and
data name the same existing Nakagawa folder directly. On Android, a reset moves all of the app's data at once.
The backup stays in the app's private storage. If you chose the data folder yourself (portable mode or
`--user-data-root`), it may hold other files. Nakagawa then leaves it alone and stops with
`FACTORY_RESET_UNVERIFIED_ROOT`. On desktop, you can start with a fresh profile by
closing the player and launching it with `--user-data-root` set to a new empty folder.

## Linux x64 archive (Experimental)

A release may carry `nakagawa-recomp-<version>-linux-x64.tar.gz`; its release notes say whether it does. It is
**Experimental**: one title has been imported, built and run through its scripted route from a test build of the
archive, on Ubuntu 24.04 under WSL 2, without a display or a graphics card
([the run](https://github.com/Jstar269/nakagawa-recomp/issues/306#issuecomment-7543291576)). Nobody has yet reported a
window, a graphics card, sound or a controller on a real Linux desktop, and the Steam Deck is untested. If you try
it, the checklist at the end of this section is what we would like to hear about
([#6166](https://github.com/Jstar269/nakagawa-recomp/issues/6166)). The archive that `make linux-portable` writes is a
separate one for developers ([Linux portable archive](#linux-portable-archive-experimental)).

**What you need.** An x86-64 Linux with glibc 2.39 or newer (Ubuntu 24.04 is the tested system) and a Vulkan
GPU driver. **Check for updates** and the other online downloads also need the system's libcurl, 7.66 or newer.
The archive carries the player, SDL3 and SDL3_ttf. Your system provides the rest, because a game is
compiled on your own PC from your own disc:

| Needed for | Ubuntu 24.04 package |
| --- | --- |
| Starting a game: the Vulkan loader | `libvulkan1` (installed with `libvulkan-dev`) |
| BUILD GAME: compiler and Make | `build-essential` |
| BUILD GAME: CPython 3.15 or 3.14 | `python3.15` from the deadsnakes PPA |
| BUILD GAME: Vulkan headers and loader library | `libvulkan-dev` |

```sh
sudo apt install build-essential libvulkan-dev software-properties-common
sudo add-apt-repository ppa:deadsnakes/ppa
sudo apt install python3.15
```

On Fedora, the project's Fedora 45 CI job installs these under the names `gcc`, `make`, `python3` (3.15 there),
`vulkan-loader-devel` and `vulkan-headers`; the archive itself has not been tried on Fedora. Arch Linux and other
distributions have not been tried, so their package names are not listed here.

From the source folder, run `python tools/nk_doctor.py --scope build`. Windows 11 x64 is supported.
Linux x64 is Experimental. On Linux, `build`, `run` and `all` check GCC, GNU Make, Python 3.14 or 3.15,
SDL3 and Vulkan development files. See [Linux development](LINUX_DEVELOPMENT.md#prerequisites).

You do not need SDL3 from your distribution: when the system has none, the build uses the archive's own. When
something is missing, BUILD GAME stops before it starts and names it (`BUILD_TOOLCHAIN_MISSING` for the compiler,
Make or Python; `BUILD_LIBRARIES_MISSING` for Vulkan or SDL3, whose Fedora package is
`SDL3-devel`). When it can't check for Vulkan, the build log says why (`BUILD_LIBRARIES_UNCHECKED`) and the build
goes on. Build tools are downloaded only on Windows; on Linux the build uses the ones your system has. On a
system where the usual package install does not work, such as the Steam Deck's, see
[Build games on a read-only system](#build-games-on-a-read-only-system).

**Install.**

1. Download the archive and its `.tar.gz.sha256` file from the release page. In that folder,
   `sha256sum nakagawa-recomp-<version>-linux-x64.tar.gz` must print the same value as the first word of
   `nakagawa-recomp-<version>-linux-x64.tar.gz.sha256`.
2. Unpack it where you want it to live, for example `tar -xzf nakagawa-recomp-<version>-linux-x64.tar.gz -C ~/Games`.
   This makes one folder, `nakagawa-recomp-<version>-linux-x64`; the steps below run in it. Unpack on a Linux file
   system: the player and the libraries must keep their executable bit. To check the unpacked files, run
   `sha256sum -c --quiet SHA256SUMS.txt` in that folder.
3. Start `bin/nakagawa_player`.
4. Optional, for an entry in your desktop's application menu:
   `python3 source/tools/stage_install.py --dest "$PWD" --add-desktop-entry`. It writes
   `nakagawa-recomp.desktop` and an icon under `~/.local/share` (or `$XDG_DATA_HOME`) and nothing else. It refuses an
   install folder with a percent sign (GNOME does not start such an entry), a line break or another control
   character other than a tab (an entry cannot hold one), and a symbolic link on the way to the entry or the icon
   ([#4348](https://github.com/Jstar269/nakagawa-recomp/issues/4348) tracks a gap in that link check). It does not
   replace a menu entry of your own with that file name, or the entry of another copy whose player is
   still there; it names the file that is in the way. If you move the folder, run it again.

**Where things live.** Your settings, data and saves are in `~/.local/share/Nakagawa` (or
`$XDG_DATA_HOME/Nakagawa`), the cache in `~/.cache/nakagawa-recomp` and the logs in
`~/.local/state/nakagawa-recomp/logs`; the unpacked folder holds only the program. If you used an earlier
Linux build, Nakagawa keeps using its folders ([which ones](#switching-to-the-new-data-folder)). **Check for updates**
uses your system's libcurl. **Download** appears only when this build and the new release both carry the project's
update signatures; otherwise the page links to the release on GitHub. **Install** (Experimental) then unpacks the
checked archive into a new folder beside this copy with the system's tar; or unpack the new archive
yourself. Either way, if you added the desktop entry, remove the old copy's entry first (the command below,
in the old folder), because step 4 does not take over the entry of a copy that is still there,
then run step 4 in the new folder. To remove it, run
`python3 source/tools/stage_install.py --dest "$PWD" --remove-desktop-entry` in the unpacked folder if you added the
entry, then delete that folder. Your data folders stay until you delete them yourself.

**What is different from Windows.** There is no installer. A game's in-game
overlay (the pause menu pages and an Ace run's text) needs SDL3_ttf's development files on your system when the game is built
(`pkg-config sdl3-ttf`); without them the game runs with no overlay. Ubuntu 24.04 packages no SDL3, so there that
means building SDL3 and SDL3_ttf as [Linux development](LINUX_DEVELOPMENT.md#prerequisites) shows. When a game asks
for text, such as a name, the keyboard is drawn in the game window; that is untested on a real desktop. Where no
keyboard can be drawn, the game is told the entry was cancelled and goes on
([#3737](https://github.com/Jstar269/nakagawa-recomp/issues/3737)). **Add to Steam** and the **Open folder** buttons
exist and are untested on a real desktop.

**If you try it, please tell us** in [#6166](https://github.com/Jstar269/nakagawa-recomp/issues/6166): your
distribution, desktop and GPU, and which of these worked: the launcher window opens; a disc image imports and BUILD GAME
finishes; a game shows its picture and plays its sound; a controller works in the launcher and in the game;
fullscreen; an **Open folder** button; **Add to Steam**; the desktop entry starts the player.

### Steam Deck and Steam Input

Nobody has tried Nakagawa's Linux version on a Steam Deck yet. If you want to be the first:

1. In Desktop Mode, [build the game in a container](#build-games-on-a-read-only-system).
2. Leave the container, quit Steam and choose **Add to Steam** on the game's page in Nakagawa.
3. Start Steam again and open the game in Game Mode with a gamepad layout.

The back buttons may need a key of their own.
[Yakumo's Deck notes](https://github.com/TeamGDB/Yakumo/blob/0a506b81af44f4c70a3a197e81795891f5567968/profiles/mhp3rd/README.md#steam-deck)
say that Steam's virtual gamepad doesn't have them. In Steam's layout, set L4, L5, R4 or R5 to a keyboard key.
`X`, for example, is Cross in Nakagawa. Nobody has tested this yet.

Then tell us in [#6166](https://github.com/Jstar269/nakagawa-recomp/issues/6166) how it went. Give your SteamOS
version, and say whether the build worked and whether the game started. In both modes, please try the controller,
fullscreen on and off, suspend and resume, and loading a save after a restart.

### Build games on a read-only system

SteamOS (the Steam Deck), Fedora Silverblue and Bazzite keep the system's own files read-only and ship no compiler,
so the packages above cannot simply be installed there. This route builds each game in an Ubuntu 24.04 container and
plays it outside, with the system's own graphics driver
([#4057](https://github.com/Jstar269/nakagawa-recomp/issues/4057)). It is **Experimental**: its commands come from the
table above and from [distrobox's documentation](https://github.com/89luca89/distrobox/blob/main/docs/README.md),
and nobody has yet reported a run on such a system.

You need [distrobox](https://github.com/89luca89/distrobox/blob/main/docs/compatibility.md#host-distros). Its
documentation says that SteamOS has included it since version 3.5. If `distrobox --version` finds nothing, install it
first as that page shows for your system. The container's image comes from Docker Hub and the tools from Ubuntu and the
deadsnakes PPA; distrobox and `apt` download them, not Nakagawa.

1. Unpack the Linux x64 archive somewhere in your home folder. The container shares that folder, so your library,
   your games and your saves are the same inside and outside.
2. Create the container, once:

   ```sh
   distrobox create --name nakagawa --image docker.io/library/ubuntu:24.04
   ```

3. Open it from the unpacked folder with `distrobox enter nakagawa`, then install the build tools in it, once:

   ```sh
   sudo apt update
   sudo apt install build-essential libvulkan-dev software-properties-common
   sudo add-apt-repository ppa:deadsnakes/ppa
   sudo apt install python3.15
   ```

4. Close Nakagawa if it is open outside the container: one launcher at a time uses your library. Then start
   `bin/nakagawa_player` in the container, add your disc image and select **Set up**. If no window opens there,
   this builds a game from Nakagawa's title list without one: `bin/nakagawa_player --iso=<your disc image> --prepare`.
5. When the build is done, close the player, leave the container with `exit`, and start `bin/nakagawa_player`
   as usual to play.

Keep Ubuntu 24.04 as the image: a game built with a newer system's C library may not start outside the container. After
an update that asks you to build a game again, repeat steps 4 and 5. `distrobox rm nakagawa` removes the container and
its tools, and keeps your games and saves. A game that was built this way needs only the Vulkan loader and driver
to run.

If you try it, please tell us in [#6166](https://github.com/Jstar269/nakagawa-recomp/issues/6166): the device, the
system and its version, and whether the build finished in the container and the game then started outside it.

## Wine and Proton

Wine or Proton is not a supported platform, and nothing in the project is changed to make it work. These
steps are the test run recorded in [#1876](https://github.com/Jstar269/nakagawa-recomp/issues/1876). It needs no game disc and
no network.

1. Unpack `nakagawa-recomp-<version>-windows-x64.zip` into an empty folder and check the unpacked files
   against `SHA256SUMS.txt`.
2. Start `bin\nakagawa_player.exe` (`wine bin/nakagawa_player.exe`, or add it to Steam as a non-Steam game
   and pick a Proton version). The first run used Wine 9.0 only; no minimum version is claimed.
3. Optional, the one step that needs a disc: pick a folder of your own discs in the library and confirm the
   scan lists them. Without a disc, record this step as `NOT_RUN`.
4. Run a showcase demo from **TEST THIS DEVICE** (they ship in `bin\demos\` and need no disc) and confirm it
   draws and runs. The repository's `display-smoke` target needs the MSYS2 toolchain from a source checkout
   and is not part of the ZIP.

Record the Wine or Proton version, the graphics driver and each step's result as `PASS`, `FAIL` or
`NOT_RUN` in the issue or the pull request. A failure is reported as a failure.

Known unknowns, each to be recorded by the first run rather than assumed:

- **Set up.** The player compiles a game on your machine with the bundled `prereqs/` toolchain
  (`gcc.exe` and `mingw32-make.exe`). Whether that toolchain starts under Wine, and how long a build takes
  there, has not been measured.
- **Audio and gamepads** depend on the Wine audio driver and on SDL3's gamepad support under Wine.
- **CHECK FOR UPDATES** does the same network request as on Windows, so it works only if the prefix has
  network access.

Result of the first run (2026-11-02, [#1876](https://github.com/Jstar269/nakagawa-recomp/issues/1876)),
on the ZIP layout from `tools/stage_install.py --dest` and `--portable-zip` built from the pull request's
head (the player, its runtime DLLs and `source/`; not the attested release ZIP, so no `prereqs/`, no demos):
Wine 9.0 (Ubuntu 24.04 `wine64`, 64-bit prefix only) under WSL 2, Xvfb as the display, Mesa software Vulkan drivers installed, no
GPU, no audio device, no game disc.

| Step | Result |
| --- | --- |
| Unpack the ZIP, check `SHA256SUMS.txt` | `PASS` |
| `nakagawa_player.exe --help` | `PASS` |
| Player renders the library, About and Settings views to 1280x720 screenshots | `PASS` (non-blank) |
| The synthetic display-smoke fixture, built natively, run under Wine with `--sched` | `PASS` (`DRIVER_EXPECT_U32 ... status=PASS`) |
| The same fixture with `--gui` in a window, and with `--sched --gui` offscreen | `PASS` |
| Scan a folder of real discs | `NOT_RUN` (no disc; the scan is not exercised by the synthetic route) |
| BUILD GAME with the bundled `prereqs/` toolchain | `NOT_RUN` (the local ZIP has no `prereqs/`) |
| Audio, gamepad, **CHECK FOR UPDATES** | `NOT_RUN` |
| Proton | `NOT_RUN` (not installed) |

Wine printed `failed to open C:\windows\syswow64\rundll32.exe` once while creating the prefix, and every 64-bit program above ran regardless.

## Showcase demos on Windows: WSL 2 and PSPDEV

The two showcase demos are project-written PSP programs. Their build uses PSPDEV, the PSP toolchain,
which needs a POSIX system, so on Windows it runs inside WSL 2. Skip this section if you only want the
player and your own game.

1. In an administrator PowerShell, install WSL 2 with Ubuntu, and reboot if Windows asks:

   ```powershell
   wsl --install
   ```

   Open Ubuntu once and create your Linux user. Make Ubuntu the default distribution, because the build
   runs `wsl -e` without naming one: `wsl --set-default Ubuntu`. `wsl -l -v` marks the default with `*`.

2. In Ubuntu, download `pspdev-ubuntu-latest-x86_64.tar.gz` from the `v20261203` release at
   <https://github.com/pspdev/pspdev/releases>. The asset name, release and archive hash are recorded in
   [`assets/upstream/pspdev.lock.json`](../assets/upstream/pspdev.lock.json).

3. Check the archive. Its SHA-256 must equal `distribution.archive_sha256` in the lock file:

   ```bash
   sha256sum pspdev-ubuntu-latest-x86_64.tar.gz
   ```

4. Unpack it into `/usr/local`. The archive's top folder is `pspdev/`, so this creates `/usr/local/pspdev`:

   ```bash
   sudo tar -xzf pspdev-ubuntu-latest-x86_64.tar.gz -C /usr/local
   ```

5. Check the install. The `psp-gcc` hash must equal its `sha256=` value under `local_verification.tool_versions`
   in the lock file:

   ```bash
   test -x /usr/local/pspdev/bin/psp-gcc && test -d /usr/local/pspdev/psp/sdk && echo "PSPDEV found"
   sha256sum /usr/local/pspdev/bin/psp-gcc
   ```

6. From the repository root, in a PowerShell window where `$env:Path` starts with `C:\msys64\ucrt64\bin`
   (see [section 3](#3-build)):

   ```powershell
   mingw32-make player showcase     # PSPDEV runs in WSL 2 (steps 1-5)
   mingw32-make showcase-smoke      # the demos need WSL 2 and PSPDEV too
   ```

   The demo build takes several minutes. `showcase-smoke` runs both demos headlessly, builds the
   player and starts Breakout from it to check that its save loads again, and prints `SHOWCASE_SMOKE: PASS` for
   each demo.

## Linux headless showcase

Linux can build and run the two source-owned showcase packages through the runtime.
The route builds with Make. It needs GCC, GNU Make, `pkg-config`, Python 3.15 (3.14 is also accepted),
`libvulkan-dev`, an SDL3 development install, and PSPDEV v20261203 installed at `/usr/local/pspdev`.
Make uses the SDL3 it finds through `pkg-config` or under `/usr`. CI pins SDL3 3.4.22 and builds it from
its pinned release commit, as [`LINUX_DEVELOPMENT.md`](LINUX_DEVELOPMENT.md) shows. That source build, and
the CMake Linux build there, are what need CMake and Ninja; the showcase route itself runs neither. CI
verifies the PSPDEV archive against [`pspdev.lock.json`](../assets/upstream/pspdev.lock.json).

Run the showcase from the repository root, in the Python environment that
[`LINUX_DEVELOPMENT.md`](LINUX_DEVELOPMENT.md#prerequisites) sets up. Outside it, add `PYTHON=python3.15`: Make runs
`python`, a command that Ubuntu 24.04 does not have.

```bash
make CC=gcc showcase-linux   # needs PSPDEV at /usr/local/pspdev, as above
```

The smoke selects SDL's dummy video and audio drivers and runs without a desktop or
GPU. This confirms the Linux runtime builds and runs the showcase fixtures; general
consumer ISO compatibility and interactive Linux presentation are not supported
([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306)).

## Linux portable archive (Experimental)

`make linux-portable` writes a `.tar.gz` of the native player that a Linux user can unpack and
start without a compiler ([#4257](https://github.com/Jstar269/nakagawa-recomp/issues/4257)). It is
Experimental and not a release: the release asset contract refuses its name, and the Windows ZIP is
still the only player release ([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306)).

Build it on a Linux checkout with the pinned SDL3 3.4.22 and SDL3_ttf 3.2.2 built as in
[`LINUX_DEVELOPMENT.md`](LINUX_DEVELOPMENT.md), and `objdump` from binutils (on Debian and Ubuntu,
`build-essential` installs it). Without `objdump` the build stops with `LINUX_PORTABLE_OBJDUMP_MISSING`.

```bash
make CC=gcc linux-portable   # writes build/linux-portable/nakagawa-recomp-portable-<commit>-linux-x64.tar.gz
```

`LINUX_PORTABLE_OUT=<folder>` moves the output. `tools/linux_portable.py` stages the player with
`tools/stage_install.py` in a temporary folder and packs it under one top-level folder that holds:

- the launcher script, `nakagawa-recomp`;
- `bin/`, with `nakagawa_player`, `libSDL3.so.0`, `libSDL3_ttf.so.0`, SDL3's headers, the UI fonts,
  `THIRD_PARTY_NOTICES/` and `runtime-manifest.json`;
- `source/`, the source of the commit the player was built from;
- `LICENSE`, `NOTICE.md`, `CREDITS.md`, a short `README.txt` and `SHA256SUMS.txt`, every other file's SHA-256.

Nothing is installed. Unpack the archive into any folder and run `./nakagawa-recomp`. The player
keeps its data in the per-user folders listed in [System requirements](#system-requirements); in
[portable mode](#portable-mode-portabletxt), an empty `bin/portable.txt` keeps it in `bin/data` instead.
Delete the folder to remove the program.

The launcher checks the system before it starts the player. A missing requirement stops it with exit
code 125 and a `LINUX_PORTABLE_` line that names it:

- `LINUX_PORTABLE_ARCH`: the machine is not the architecture the player was built for.
- `LINUX_PORTABLE_GLIBC_MISSING`: the system has no glibc program loader (for example a musl system).
- `LINUX_PORTABLE_GLIBC_TOO_OLD`: the system's glibc is older than the newest `GLIBC_` version the bundled
  files need, which `objdump -p` read when the archive was written.
- `LINUX_PORTABLE_LIBRARY_MISSING` or `LINUX_PORTABLE_LIBRARY_VERSION_MISSING`: `ldd` found a library, or a
  symbol version, that is neither in `bin/` nor on the system.

`WARNING LINUX_PORTABLE_VULKAN_LOADER_MISSING` (no `libvulkan.so.1`) and
`WARNING LINUX_PORTABLE_VULKAN_DRIVER_MISSING` (no Vulkan driver manifest in a `vulkan/icd.d` folder) do
not stop it: the launcher window opens, but games need both.

`./nakagawa-recomp --portable-check` only reports. `./nakagawa-recomp --portable-selftest` also runs
the player's headless checks in a temporary data folder: `--version`, `--help` and an offscreen
`--screenshot` of the launcher page, which loads the bundled SDL3, SDL3_ttf and fonts. It prints
`LINUX_PORTABLE_SELFTEST: PASS` when all three pass.

The archive's glibc minimum comes from its bundled programs, not from the build system's glibc. When
`tools/linux_portable.py` writes the archive, it reads each bundled ELF file's version references with
`objdump -p` and takes the newest `GLIBC_` version any of them needs. The launcher refuses an older glibc with
`LINUX_PORTABLE_GLIBC_TOO_OLD` and names that version. It can be older than the build system's glibc:
one built on Ubuntu 24.04 (glibc 2.39) needs glibc 2.38 and is refused on Ubuntu 22.04 (glibc 2.35).
Build on an older distribution to reach older systems. Building a game for this device still uses the
system's build tools, or [a container's](#build-games-on-a-read-only-system) where the system is read-only. No Steam Deck and no
game disc has been tried with the archive. `tools/test_linux_portable.py` checks the archive and the
launcher; its module docstring names the switch that also runs `make linux-portable` and checks every
`ldd` need against `bin/` and the host libraries (`host_library_patterns` in
`assets/third_party_components.json`).

## Supported development baseline

The supported and tested core development environment is:

- Windows 11 x64. Older or unsupported Windows versions may work, but receive no compatibility guarantee.
- PowerShell 7.6+ (`pwsh`) as the shell you type into. Windows PowerShell 5.1 is not supported for that,
  although the build tools fall back to it where PowerShell 7 is missing ([Which PowerShell](#prerequisites)).
- CPython 3.15.x (3.14.x is also accepted, `>=3.14,<3.16`), with `python` resolving to that feature line. 3.15 is the default: hosted CI and the pinned prerequisite both use 3.15.3.
- Current MSYS2 UCRT64 GCC/G++, GNU Make, SDL3, and Vulkan loader packages. The release
  manifest's `toolchain_policy` records only the floors the code actually needs: a C11 compiler
  (GCC 4.9+), GNU Make 4.0+ (the title link uses `$(file ...)`), SDL3 3.x, a Vulkan SDK for API 1.1+, and Python 3.15 (the manifest says `>=3.15,<3.16`; the tooling itself also accepts 3.14, see the first bullet). The rolling
  MSYS2 packages are not pinned; `tools/record_toolchain.py` records the versions a release
  candidate was really built with (#367).
- A current Vulkan SDK and Vulkan-capable GPU.

PowerShell 7.6 is the current floor: it is the LTS line Microsoft supports until 2028-11-14,
and Microsoft ended support for both 7.4 and 7.5 on 2026-11-10.
[Issue #337](https://github.com/Jstar269/nakagawa-recomp/issues/337) records the
source inventory and the cross-version test evidence (every PowerShell-backed test passed on
7.4, 7.5 and 7.6). Scripts treat empty and absent environment values alike. The doctor and each
script's `#requires -Version 7.6` header refuse an older line. The one exception is
`tools/copy_build_assets.ps1`, which requires only 5.1 because the build runs it under Windows
PowerShell 5.1 ([Which PowerShell](#prerequisites)).

The environment doctor is the executable form of this contract:

```powershell
python tools/nk_doctor.py --scope build
```

For the Vulkan SDK, discovery is explicit and fail-closed: `-VulkanSdk` wins first, then
`VULKAN_SDK`, then the newest numerically named usable installation under `C:\VulkanSDK`. With none
of those, the MSYS2 UCRT64 `vulkan-headers` and `vulkan-loader` packages of
[section 1](#1-install-the-core-toolchain) are used, from the first usable prefix among a `ucrt64\bin`
already on `PATH`, `MSYS_PATH` and `C:\msys64\ucrt64`. An explicit path or `VULKAN_SDK` that is not
usable is an error, never a reason to look further. A usable
installation contains the Vulkan headers and loader import library required by the build. Do not
copy a patch version from another machine into setup instructions.

None of this applies to **Set up** from the release ZIP. The player sets `VULKAN_SDK` to the
bundled `prereqs\msys64\ucrt64` folder and removes `VK_SDK_PATH`, so the title builds against the
ZIP's own Vulkan headers and loader import library whether or not a Vulkan SDK is installed. A ZIP
whose `prereqs` folder lacks `include\vulkan\vulkan.h` or `lib\libvulkan-1.dll.a` is refused with
`PREREQUISITE_BUNDLE_INVALID` naming the missing file.

On Windows, when **Set up** puts the per-user download's `bin` first on the build child's
`PATH`, it uses that download's Vulkan headers and loader import library, even from a source
checkout. The player sets `VULKAN_SDK` to `<data folder>\prerequisites\msys64\ucrt64` and removes
`VK_SDK_PATH` in the child only. A checkout using your own toolchain inherits both variables unchanged.

## 1. Install the core toolchain

Install [MSYS2](https://www.msys2.org/), open its **UCRT64** terminal, and run the two commands below. On a new
MSYS2 the first one can update MSYS2 itself and then ask to close the terminal: say yes, open the **UCRT64**
terminal again and run `pacman -Syu` once more before the second command.

```bash
pacman -Syu
pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make mingw-w64-ucrt-x86_64-sdl3 mingw-w64-ucrt-x86_64-sdl3-ttf mingw-w64-ucrt-x86_64-vulkan-headers mingw-w64-ucrt-x86_64-vulkan-loader
```

Also install:

- CPython 3.15.x (3.14.x is also accepted) on `PATH`.
- The [Vulkan SDK](https://vulkan.lunarg.com/sdk/home). The manager follows the discovery order above; pass `-VulkanSdk "C:\path\to\sdk"` or set `VULKAN_SDK` when an explicit location is needed.
- Git, to fetch optional third-party source.

From the repository root, install the declared Python tooling dependencies once:

```powershell
python -m pip install .
```

This installs the declared tooling dependencies, including `compiledb`. Run it before you add the MSYS2
line to `PATH`; see [PATH order](#path-order).

`glslc` from the Vulkan SDK is only needed when regenerating the checked-in shader headers. LLD, Clang, CMake, Ninja, and Node.js are not required for the Windows core build (the CMake build used on Linux and Android is described in [`PLATFORM_PORTABILITY.md`](PLATFORM_PORTABILITY.md)).

### PATH order

Some folders hold a second copy of a tool that the build also calls, so the order of `PATH` matters.

- **MSYS2's Python.** `C:\msys64\ucrt64\bin` may contain Python 3.14.11, which the tooling accepts but
  CI does not use; the default is CPython 3.15.x. Run Python tooling with the Windows CPython installed
  from python.org. Before building from a UCRT64 shell, set `PYTHON` to that interpreter's full path
  (for example, `C:/path/to/Python315/python.exe`); Make recipes and the player package builder use
  that explicit path even when MSYS2 is first on `PATH`. Run direct tooling commands through the
  same `PYTHON` path. Install the declared Python tooling dependencies before adding MSYS2 to `PATH`.
- **The player's package build.** BUILD GAME puts one UCRT64 toolchain's `bin` in front of the build
  child's `PATH`, so Python, `mingw32-make` and `gcc` come from the same place: the release bundle, else
  the per-user download, else a system MSYS2 UCRT64 install, tried in this order: a UCRT64 `bin`
  already on `PATH`, then `MSYS_PATH`, then `C:\msys64\ucrt64`. A bundled or downloaded toolchain
  needs only `gcc.exe` in its `bin`; a system install also needs its `include` to hold the SDL3
  headers. A UCRT64 `bin` on `PATH` counts only when it is `<prefix named ucrt64>\bin`, and a complete
  one is used even when `MSYS_PATH` names another install. A MinGW from another package manager ahead
  of MSYS2 on your `PATH`, such as Chocolatey's, therefore no longer wins. With no complete UCRT64
  toolchain the `PATH` is left alone and the build stops at `sdl3-check`, which names the `gcc` it
  found. The `PATH` is also left alone in the rare case that it is already so long that the toolchain
  folder cannot be added within the 32767-character Windows limit.
- **POSIX shell.** If a Make recipe needs `sh`, put Git for Windows' `usr\bin` (`%ProgramFiles%\Git\usr\bin`)
  ahead of MSYS2's `usr\bin` (`C:\msys64\usr\bin`), as the [Windows host pitfalls](#windows-host-pitfalls)
  table describes.

### Deliberate path conventions

Absolute paths in first-party tooling are limited to platform defaults, never a
developer's machine layout. The conventions in force are:

- `C:\msys64\ucrt64\bin` — the MSYS2 UCRT64 install root used above. Tools accept
  an explicit location first (`-MsysPath`, `MSYS_PATH`, or a `gcc` already on
  `PATH`) and otherwise assume this default install.
- `C:\VulkanSDK` — the default Vulkan SDK root, after `-VulkanSdk` and `VULKAN_SDK`; the
  MSYS2 UCRT64 prefix above is tried after it.
- `C:\Windows` — the Windows system directory, used only when `WINDIR` is unset
  (system font discovery).

Any other absolute path must come from the repository root, an environment
variable, or an explicit flag. `tools/test_workspace_paths.py` fails the tracked
tree when a user-profile path or a workspace root appears in a first-party file.

### Runtime DLLs (SDL3.dll, SDL3_ttf.dll & vulkan-1.dll)

Keep `SDL3.dll`, `SDL3_ttf.dll` and their dependencies beside `nakagawa_player.exe` in `bin/`.
A built game needs its own copies. Windows also needs the Vulkan loader (`vulkan-1.dll`).

If Windows cannot load `SDL3.dll` (exit 10) or `SDL3_ttf.dll` (exit 11), the program names the file
in a system message box and on standard error. With `SR_WINDOW_HIDDEN=1`, only the line on standard
error appears. If you started the game from Nakagawa or from Steam, Nakagawa names the file instead.
Unpack or install Nakagawa again. If the error comes from a game, rebuild it.

The Windows Make build loads both files by full path from the program's folder. A copy in the
working folder or on `PATH` cannot stand in for either one. The player and games also limit later
library searches with `SetDefaultDllDirectories`. Windows still resolves ordinary imports before startup.

#### 1. SDL3.dll

For a source build, install the MSYS2 UCRT64 SDL3 package described above. Do not copy the DLL into the repository root; the build asset script resolves the toolchain copy and stages it beside the player. For a release package, use the SDL3 DLL already present in `bin/`.

#### 1a. SDL3_ttf.dll (UI typography)

Install the MSYS2 UCRT64 `sdl3-ttf` package (with the `sdl3` package above). `mingw32-make player` then stages `SDL3_ttf.dll` and the mechanically resolved dependency closure (FreeType, HarfBuzz, Graphite2, libpng, zlib, bzip2, Brotli, GLib, libintl, libiconv, PCRE2 and the MinGW runtimes) beside `build\nakagawa_player.exe`, together with their licence texts in `THIRD_PARTY_NOTICES/`. Set `SDL3_TTF_DLL` to an explicit `SDL3_ttf.dll` file to override the toolchain copy, exactly like `SDL3_DLL`.

#### 2. vulkan-1.dll

This is the host Vulkan loader, normally installed by the graphics driver. The release package records it as host-resolved and does not redistribute it by default.

Windows normally resolves it from the installed NVIDIA, AMD, or Intel graphics driver. The Vulkan SDK's loader is useful for development diagnosis, but it is not copied into the release package; install or repair a Vulkan-capable graphics driver if the loader is missing.

#### 3. Verifying Correctness & Compatibility

To ensure your runtime DLLs are compatible and up to date:

- **64-bit (x64) Architecture Check:** The player and bundled SDL3 DLL are 64-bit. A mismatched DLL can prevent Windows from starting the player.
- **Version/Metadata Verification:**
  To check details, right-click the DLL file in Windows Explorer, select **Properties**, and navigate to the **Details** tab:
  - For `SDL3.dll`: The package generator records the version in the SBOM and notices.
  - For `vulkan-1.dll`: The driver supplies the loader; match it to the installed graphics driver rather than copying a different SDK build beside the player.

Confirm the commands visible to PowerShell 7:

```powershell
python --version
pwsh --version
mingw32-make --version
gcc --version
g++ --version
```

Run `glslc --version` only when regenerating shader headers; it is not a core build prerequisite when
the checked-in generated shader includes are current.

## 2. Supply local game inputs

Skip this section if you only build the player or play through it: the player stages what a game needs when
you add its disc image ([`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md)), and [section 3](#3-build)'s first build needs
no game. This section is for a manual title build with the manager or direct Make.

The repository intentionally excludes all game content. Keep private inputs in
the Git-ignored `place_game_here/` folder. The layout below is the one the Hot Shots Tennis
title file uses; another title's manifest names its own modules and data
([`assets/titles/README.md`](../assets/titles/README.md)):

```text
place_game_here/
├── EBOOT.elf
├── ISO/<game>.iso
└── EXTRACTED/
    ├── decrypted/
    │   ├── libfont.prx
    │   ├── scePsmf_library.prx
    │   └── scePsmfP_library.prx
    └── PSP_GAME/
        ├── SYSDIR/EBOOT.BIN
        └── USRDIR/xbdata_extracted/
```

The manager resolves these paths directly. Root-level `eboot.elf` and
`game.iso` links remain a legacy fallback, not a requirement. Any source PBP,
document, or other retail container stays outside the working set; it is not
needed once the canonical local inputs exist.

Missing decrypted PRXs prevent late-import registration; missing extracted XB
data breaks plain-file asset lookups. `SYSDIR/EBOOT.BIN` supplies the PSP
header/BSS metadata while `place_game_here/EBOOT.elf` remains the flat
translation input. Do not replace the flat input mechanically until the
repacker preserves its current memory layout.

For automated or pre-loaded runs that require installed game data:

- Utility savedata uses the hierarchical
  `memstick/PSP/SAVEDATA/<game><save>/` tree.
- Ordinary guest `sceIoOpen("ms0:...")` calls and utility savedata share one
  canonical host Memory Stick root (`SR_MEMSTICK`, default `memstick/`) and
  one path resolver. Point `SR_MEMSTICK` at a folder on the computer, never at
  a real Memory Stick, an SD card or a network drive. Title-specific cached
  assets and save identities are private inputs; this public guide
  deliberately does not enumerate them.
- `SR_SAVES_CLAIMS`, a launcher-owned path, names the game's saves claims
  record (`<saves>/.nakagawa-claims/<DISC_ID>.json`, #2744). The runtime
  writes into it, names only, the savedata game names of saves the game wrote
  (never one it only read) and the `ms0:` files
  outside `PSP/SAVEDATA` that the game creates or renames from its own. Unset or empty, nothing is
  recorded.
- Legacy hierarchical trees under `fs/` are no longer listed or auto-migrated;
  a read-open miss may import a legacy flat `fs/` file once into the unified
  root, but write/create never creates under `fs/`.

The unified Memory Stick root is the production contract; `fs/` remains only
as a read-only legacy-import source until existing menu routes are
revalidated against the unified tree.

To regenerate the extracted asset tree, run the extractor. It has no
third-party dependency:

```powershell
python tools/extract_xb.py place_game_here/EXTRACTED/PSP_GAME/USRDIR/xbdata --output place_game_here/EXTRACTED/PSP_GAME/USRDIR/xbdata_extracted -v
```

Extraction is entirely repository-owned: `tools/xb_probe.py` parses the archive
and decodes every member — including the nested `DEFLATE → LZS` layer — under
the budgets declared at the top of `tools/extract_xb.py`, and that same module
normalizes each member name once and writes it itself. The name that is
validated is the name that is written, on every host. An archive containing an
escaping, ambiguous, or colliding member name, one that breaches a decode
budget, or one the reader cannot parse at all is refused rather than extracted;
each archive is built in a staging directory and promoted only after the whole
of it succeeds. The extractor refuses to reuse a non-empty destination or
replace an existing generated file unless `--overwrite` is passed, `--workers`
defaults to a small cap rather than the CPU count because each worker holds a
whole archive in memory, and the number of in-flight worker tasks is bounded
independently of how many archives were found.

[libxb](https://github.com/kiwi515/libxb) is not used by the build, runtime, or
extractor. Its formerly audited `0.2.0` snapshot and the measured comparison boundary
are retained as historical evidence in
[`ISSUE196_DIRECT_XB.md`](archive/ISSUE196_DIRECT_XB.md); no optional checkout is required.

`place_game_here/` is local-only and ignored by Git. `third_party/` is not: it holds the tracked dependencies the
project ships, with their notices, and Git ignores only what you add there outside those tracked folders. If you use `tools/validate_assets.py`, its optional `tools/reference_hashes.json` reference file is also local-only; it is not required by the normal build.

### Plain module inputs

Some titles load additional modules at runtime. The runtime accepts only plain (unencrypted)
ELF/PRX files. The player decrypts a disc's encrypted modules into the per-title folder (see [Encrypted executables](#encrypted-executables)). For what the player needs
and where your own unencrypted files go, see [`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md). When you already have plain modules from your own
copy of the game, place them at the paths the local manifest expects, for example:

```text
place_game_here/EXTRACTED/decrypted/libfont.prx
place_game_here/EXTRACTED/decrypted/scePsmf_library.prx
place_game_here/EXTRACTED/decrypted/scePsmfP_library.prx
```

A valid plain module begins with the ELF magic bytes `7F 45 4C 46`; a file beginning with `~SCE`
or `~PSP` is an encrypted container and is rejected. Never copy game or firmware material into
Git history.

### Per-title decrypted input folder (standalone player and CLI)

For the standalone player (`nakagawa_player.exe`) and `tools/nk_cli.py`:
When an imported ISO contains an encrypted executable (`EBOOT.BIN`), the player's disc check decrypts it and the disc's encrypted modules into a per-title folder under the per-user data directory. `nk_cli inspect`, `nk_cli build-package` and `nk_cli bringup` run the same disc check first, by default, with the same engine and the same refusals, into that folder of the data folder the run uses ([#5127](https://github.com/Jstar269/Nakagawa-Recomp/issues/5127)). A plain copy you placed there yourself is used and never overwritten. A copy they decrypted themselves is used again until you build from another disc image with the same disc ID; until then `nk_cli inspect` of the other image says that its report describes the first one's program. A file the check refuses is named and stays encrypted. `bringup --decrypt-with-disc-check` is still accepted for v0.1.x and does nothing more:

```text
<user data>/titles/<DISC_ID>/decrypted/
├── EBOOT.elf
└── <module>.prx
```

On Windows, the normal per-user data directory is `%LOCALAPPDATA%\Nakagawa\data`. The player and the Python tools both use `%LOCALAPPDATA%` first; when it is unset, the player also asks Windows for `FOLDERID_LocalAppData`. Both fall back to `%APPDATA%` and fail with `DATA_DIR_UNAVAILABLE` if neither application-data location resolves. `USERPROFILE` alone is never used as a data root. If the legacy `%USERPROFILE%\Nakagawa\data` exists while the current root does not, the player and Doctor report its exact path; move its contents manually. When a valid plain MIPS ELF32 `EBOOT.elf` is placed in the current folder, the player and CLI select it automatically for analysis ([#428](https://github.com/Jstar269/nakagawa-recomp/pull/428)). If an experimental profile was created while the disc executable was still encrypted (binding no executable), supplying `EBOOT.elf` in this folder is automatically used by `nk_cli build-package` without requiring re-import.

Decrypted guest modules in `<user data>/titles/<DISC_ID>/decrypted/` may be named either after their file name on the disc (for example `psmf.prx`) or after their manifest module name (for example `scePsmf_library.prx`). When a module is encrypted, invalid, or missing, error messages display both names (for example `psmf.prx (scePsmf_library.prx)`).

### Encrypted executables

The player decrypts the encrypted `EBOOT.BIN` and modules of the disc you added, locally, the way PPSSPP does, with the public game key tables in `src/core/nk_psp_builtin_keys.c` ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). It reads no key file and makes no network request. Each output is written to a folder of its own, `nakagawa-new-<number>` inside the per-title folder above, and checked as a PSP ELF32/MIPS program. Once every file of the disc is ready, the player takes its old outputs away and moves the new ones in. Until then a cancel leaves the folder as it was. If a step fails or the player is closed in between, a file can be missing, and the next check decrypts it again. A file you put there is never replaced, renamed or deleted. Beside each output, `<file>.source` records the SHA-256 of the disc's file and of the output, so a build from another disc image with the same disc ID gets that image's program and modules. A copy an older version decrypted has no such record and stays: delete it from the folder above if you now build from another image ([#5583](https://github.com/Jstar269/Nakagawa-Recomp/issues/5583)). Game decryption refuses PSP system software: an updater archive (PSAR), a bare KIRK block (the boot loader's form), any module whose tag is in the refusal list (`nk_psp_firmware_tags`; the next paragraph gives the one exception), a loose file or package whose module header declares the VSH (system menu) attribute, and, when read from the disc image, anything in the disc's own `PSP_GAME/SYSDIR/UPDATE` folder stop as `FIRMWARE_OUT_OF_SCOPE` before any key is read. `nk_decrypt` (built by `tools/nk_core/decrypt_tool.py`) runs the same boundary from the command line: `decrypt --in FILE` for a loose file, and `disc-member --iso IMAGE --member PATH` for a file of a disc image.

In short: the library modules a game carries on its own disc are decrypted like the rest of the game. A module under
one of the two tags these libraries share with system software is decrypted only when the player reads it itself from that disc
image's `PSP_GAME/USRDIR` folder; the same file from anywhere else is refused as system software. In detail: the library modules a game ships on its own disc (`libfont.prx`, `psmf.prx`, `libpsmfplayer.prx`, `libccc.prx`, `libadler.prx` and Sony's other SDK libraries) are part of that game, and the player decrypts them like the game's other modules ([#3235](https://github.com/Jstar269/nakagawa-recomp/issues/3235)). Two of the tags they carry, `0x457B05F0` and `0x457B06F0`, are tags system software modules carry too (PPSSPP's table names their keys for versions 2.80 and 3.00), so the tag cannot tell a game's library from a firmware file. Where the file came from can, and the boundary establishes that itself: it reads the file out of your disc image by its path, and opens these two tags only for a file under `PSP_GAME/USRDIR` of an image that has a `PSP_GAME/PARAM.SFO` with a `DISC_ID`, when the file's header declares a user module (no kernel or VSH attribute, decrypt mode 4) and it is not inside a package. The same bytes as a loose file, in a package, under `PSP_GAME/SYSDIR`, or from anywhere else stop as `FIRMWARE_OUT_OF_SCOPE`; no option tells the boundary where a loose file came from. Every tag in the refusal list other than these two is refused from every source, a game disc included, and the game tables carry no key for the listed kernel, VSH, updater-archive, Media Engine or system-menu tags. The refusal goes by the tag, the form, for a disc image the path, and, for a loose file or a package, one thing the header declares: a module whose header has the VSH bit (`0x0800`) in its module attribute, the privilege level of the system menu's modules, stops as `FIRMWARE_OUT_OF_SCOPE` when it is handed over as a loose file or inside a package ([#3485](https://github.com/Jstar269/nakagawa-recomp/issues/3485)). Three tags of the 1.x and 2.x era that the game table carries (`0x00000000`, `0x02000000`, `0x4467415D`) are otherwise decrypted from any source; the kernel-attribute driver modules games ship under them have no VSH bit and pass. The `UPDATE` folder is refused by its path only when the boundary reads it from the disc image; a copy of a file from it handed over as a loose file is judged by its tag and by that bit, which the two disc updaters in #3235's header study carry. A file the boundary reads from a disc image itself is not judged by that bit: there the tag and the path decide. A disc image carries no signature the player can check, so this is a rule about the source, not proof of it.

These two paragraphs are the boundary [AGENTS.md section 5](../AGENTS.md#5-private-and-public-boundaries) points to; they bind every change to the decryption code, its refusal list, its keys and how it establishes where a file came from. The refusal list holds the tags of the Media Engine image, the system-menu index, the updater files and the `flash0` modules it names, and every refusal comes before any decryption step. They describe the game route. Section 5 also allows the user's own firmware through a separate firmware route ([Your own firmware](#your-own-firmware), tracked by [#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143)). The Experimental font importer uses that separate route. Game decryption keeps all these refusals.

A file the boundary can't decrypt stops with a named result:

```text
ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and built-in decryption stopped: KEY_REQUIRED (<detail>). Place a decrypted EBOOT.elf from your own copy in <user data>/titles/<DISC_ID>/decrypted.
```

The results are `KEY_REQUIRED` (a tag the built-in tables don't carry), `UNSUPPORTED_SCHEME` (an encryption form Nakagawa does not cover), `MALFORMED_INPUT`, `INTEGRITY_FAILURE`, `DECOMPRESS_FAILURE`, `VALIDATION_FAILURE`, `FIRMWARE_OUT_OF_SCOPE`, `OUTPUT_EXISTS` (a file is already where the decrypted copy or its `.source` record would go), `IO_FAILURE`, `RESOURCE_LIMIT` and `INTERNAL_ERROR` ([all codes](FAILURE_CODES.md)). An encrypted guest module stops the same way with `ENCRYPTED_MODULE: <name> is encrypted and built-in decryption stopped: ...`, naming the module. A plain copy you place there is always used and never overwritten. Nothing is written next to the ISO or into this repository.

A PSN release of a UMD game (an `EBOOT.PBP` whose `DATA.PSAR` is an NPUMDIMG disc image) is picked like a disc. The player converts it once, on a background worker with progress and cancel, into `<user data>/discs/<DISC_ID>/<package SHA-256>.<number>.iso`: the image is written beside that name, checked (an ISO9660 volume descriptor and a `PARAM.SFO` `DISC_ID` equal to the package's), then renamed into place, and it is then added exactly as a picked ISO. A cancelled or failed conversion removes the partial file. Each time the package is added, the worker reads all of it for its SHA-256 and reuses the image in place only when the image's record names that SHA-256; its size, write time, change time and file identity are noted before it is read and checked again before the record is written, and it is read a second time then, so a package that changed meanwhile is refused as `DISC_IMAGE_READ_FAILED` and its image removed. On Windows the package is also held during the conversion so that no other program can write to it (on a local drive, or a server that enforces this); a package another program already has open for writing, such as a download or sync tool, is read shared and relies on those checks, and the log says so (what the checks catch on each system: [Compressed disc images](#compressed-disc-images)). `--iso=<EBOOT.PBP>` is taken the same way once the player's window is open (with `--stage`, `--stage-only`, `--launch-now` or `--headless-launch` it is converted before inspection, with progress on the console), and `nk_decrypt npumdimg --in EBOOT.PBP --out game.iso` runs the conversion from the command line. A PSOne Classic stops as `PSONE_CLASSIC_UNSUPPORTED` and an updater as `FIRMWARE_OUT_OF_SCOPE` before any key is read. The conversion uses only the key the package itself carries and never asks for a value bound to a console. EDAT data files and a package whose program is encrypted are covered in the paragraphs below.

If the two disc IDs differ, the player stops with `PBP_DISC_ID_MISMATCH` and explains why.
The log and `nk_decrypt` report `INTEGRITY_FAILURE` with both IDs. Add the game's disc image instead.

For PGD-protected files on the disc image you added, the game supplies a 16-byte key at run time. Nakagawa checks both header MACs and decrypts the requested blocks in memory, on your device. It writes no decrypted file. The reader (`src/rt/pgd.c`) is in every runtime build and runs by itself whenever a game asks for PGD data: there is no setting ([#4908](https://github.com/Jstar269/Nakagawa-Recomp/issues/4908)). It follows PPSSPP and has not been compared with a PSP. A file it can't open stops by name. A console-bound file also needs [your PSP's Fuse ID](#console-bound-content-your-psps-fuse-id).

PSP-EDAT data files (`.EDAT`, a file that starts with `\0PSPEDAT`) are decrypted the same way: in memory, on your device, when the game asks with `sceNpDrmEdataSetupKey`, and with no setting ([#5124](https://github.com/Jstar269/Nakagawa-Recomp/issues/5124)). PSN add-on content and some PSN releases keep their data in this form. The file can be on the disc image you added or in the game's Memory Stick folder, opened read-only. The EDAT header is followed by a PGD, and its version key comes from the file itself. A console-bound PGD also needs [your PSP's Fuse ID](#console-bound-content-your-psps-fuse-id). Nakagawa writes no decrypted file. These stop by name instead: an EDAT that wraps no PGD data, such as an NPDRM module (`EDATA_NOT_DATA`); one missing its console ID (`EDATA_CONTEXT_REQUIRED`, [#5126](https://github.com/Jstar269/Nakagawa-Recomp/issues/5126)); a damaged or cut-short header (`EDATA_MAC_MISMATCH`, `EDATA_HEADER_INVALID`, `EDATA_TRUNCATED`); and a file from anywhere else, or a Memory Stick file open for writing (`EDATA_SOURCE_UNSUPPORTED`). A file without the EDAT header is left as it is. This follows PPSSPP and has not been compared with a PSP.

A homebrew `EBOOT.PBP` whose program (`DATA.PSP`) is encrypted, as signed homebrew's is, goes through the same boundary ([#5125](https://github.com/Jstar269/nakagawa-recomp/issues/5125)). When you pick it, the player hands the program to the boundary as a package's bytes, with the built-in game tables, so the refusals above for a loose file or a package (by form, by tag and by the VSH attribute) come before any key is read. The program that comes out must be a user-mode PSP ELF32/MIPS program that passes the layout check a decrypted `EBOOT.BIN` passes; that copy is checked and dropped, never written. The private disc image keeps the package's own encrypted program as its `EBOOT.BIN`, and the disc check decrypts it from there into `<user data>/titles/<key>/decrypted/`, as it does a disc's. A program that can't be decrypted stops with the result's code (`KEY_REQUIRED`, `MALFORMED_INPUT`, `INTEGRITY_FAILURE`, `FIRMWARE_OUT_OF_SCOPE`, `VALIDATION_FAILURE` and the others above), a kernel-mode one as `HOMEBREW_KERNEL_MODE_UNSUPPORTED`, and nothing is written. A package whose program is encrypted and whose `DATA.PSAR` holds data that is not an NPUMDIMG image stops as `PBP_PACKAGE_UNSUPPORTED` before any key is read: the image would hold the program without that data. Signed homebrew has an empty `DATA.PSAR`.

An NPUMDIMG image whose block table marks a block as made by a packaging tool, not the PlayStation Store, stays refused as `UNSUPPORTED_SCHEME`, and the message says so. PPSSPP fails such a block, except a last one, which it takes as read without reading it, and no public reference says what a marked block holds, so converting it would guess at the game's bytes. Such a package is made from a disc image: add that image instead.

### Your own firmware

**Experimental.** You can try importing the 18 system fonts from an updater you own
([#4314](https://github.com/Jstar269/nakagawa-recomp/issues/4314)). Installing or running the rest of the
firmware in the player is not available yet ([#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143)).

Select a disc you added to your library. Open **Settings > PSP fonts**, check the selected disc and press
**Get fonts from a game disc**. Adding or starting a game never starts this import. The disc must have
`PSP_GAME/SYSDIR/UPDATE/DATA.BIN` as a bare PSAR archive or a PBP containing one. For a loose updater use
the command line. Choose one input.

```text
nk_decrypt psar-fonts --in EBOOT.PBP
nk_decrypt psar-fonts --iso game.iso
```

Both commands accept `--user-data-root DIR`. The importer reads the updater's own version and file
descriptions. It accepts only PSAR revisions 2 and 3 with a declared version and self-contained blocks, and
reads updaters up to version 6.61 ([#5341](https://github.com/Jstar269/nakagawa-recomp/issues/5341)). It refuses
a newer one with its version (`PSAR_FONT_VERSION`). Old updaters, up to about 3.52, give each file's path. Newer ones
number their files and name them in encrypted file lists: `com:00000` and `01g:00000`, or `00001` in the last form.
The importer opens only those lists, one per group, and then only the files a list names as one of the fonts.
Every PSP model gets the same fonts, so it never opens another model's list. A font that both groups have is
taken once; if the two differ, the later one in the archive counts and the log says so. A list that needs a key Nakagawa
does not carry stops the import with that key's tag (`PSAR_FONT_DECODE`). Please report the tag: it is not
private. One real updater is confirmed: 6.20, from a game disc (UCUS98701). Others were tested only with synthetic
archives.

Only `flash0:/font/jpn0.pgf`, `kr0.pgf` and `ltn0.pgf` through `ltn15.pgf` in that same directory qualify.
The importer skips other payloads, including the boot loader (IPL), without reading or decrypting them.
It validates each font and uses the folder importer to prepare the cache in staging. Existing files with
different contents stop the import. The game starts using the new fonts when the importer replaces
`<user data>/fonts/v2/manifest.json`. The importer then moves the staged firmware copy into
`<user data>/firmware/<version>/flash0/font/`. If that step fails, the fonts are already usable.
Retry the same input to finish the copy. Removing imported fonts clears the cache entries and leaves
the firmware copy in place.

Before replacing the manifest, the importer rolls back new cache files on failure. A process exit can
leave a temporary folder and a `.psar-fonts-pending` record in the cache. The next explicit import
checks that record under the cache lock and moves matching unlisted files aside as
`.psar-fonts-*-recovered-*` under the data folder. It keeps files listed by the current manifest.

The result gives the number of valid fonts found. Missing fonts use the usual fallbacks.
See [failure codes](FAILURE_CODES.md#decrypt) for refusals. Under [the firmware rule](../AGENTS.md#5-private-and-public-boundaries)
the importer downloads and uploads nothing, uses no console-specific values, runs no firmware and writes nothing
to a PSP.

### Console-bound content (your PSP's Fuse ID)

Some protected game data is tied to the PSP that bought or installed it
([#5126](https://github.com/Jstar269/nakagawa-recomp/issues/5126)). Its DRM, the DRM BB MAC and cipher of type 2,
uses a key the PSP derives from its own Fuse ID, a value each console carries. Nakagawa never uses a default Fuse ID
and never guesses one. It decrypts such data only with the Fuse ID of your own PSP, which only you can supply.

When a game opens a DRM type 2 PGD file, including one inside a PSP-EDAT file, the runtime reads your Fuse ID
to check the header and decrypt the data in memory. Other PGD files need no console file.

Your Fuse ID goes in one file, `<user data>/keys/console_fuse_id.json`, which you write yourself:

```json
{"format": "nakagawa-psp-keystore-1", "entries": {"console.fuse_id": "<your Fuse ID>"}}
```

Write the Fuse ID as 16 hexadecimal digits, without `0x`, the way a system-information program on your PSP shows
it. The file holds this one entry. If it holds any other entry, a value of another length, or anything that is not a
hexadecimal digit, the whole file is refused and nothing in it is used. The refusal never repeats what the file
holds. A missing or invalid file stops the operation with `PGD_CONTEXT_REQUIRED` or `EDATA_CONTEXT_REQUIRED`.
An ID from a different console fails the header check with `PGD_MAC_MISMATCH` or `EDATA_MAC_MISMATCH`.

What happens to the value:

- It stays on your device, in that file. Nakagawa never writes it anywhere else and never commits, packages,
  exports, uploads or sends it.
- Logs, messages and **Copy details** text show neither the ID nor the path to its file.
- Problem reports skip the `keys` folder and every file whose name mentions a Fuse ID.
- Delete the file to remove it. Keep it private to your user account, like the rest of the data folder.

The built-in tables in `src/core/nk_psp_builtin_keys.c` carry the two values this needs besides your Fuse ID, both
also carried by PPSSPP 2.0: KIRK's per-console seed key (`kirk.cmd16.key`) and keyvault row `0x3A`. They hold no
console's value. The type-3 DRM BB patch tag, the SPRX decrypt-mode pad and the KIRK command-2 results stay left out
([`src/core/PROVENANCE.md`](../src/core/PROVENANCE.md)).

### Compressed disc images

The player also takes a compressed disc image: a `.cso` (versions 1 and 2), a `.zso` or a `.chd` made with
`chdman createdvd`. It expands the image once, when you add it, into a plain `.iso` at
`<user data>/discs/<DISC_ID>/<DISC_ID>.<identity>.<cso|zso|chd>.iso`, and every later step reads that `.iso`
exactly as it reads one you added yourself. The identity is the SHA-256 of every byte of the compressed file (what
`sha256sum` prints for it); the name carries its first 16 hexadecimal digits, or all 64 when another image already
has that name, so two different images of one disc, such as a retail dump and a fan translation, keep two
expansions. This needs free space for the whole `.iso` (up to 1.8 GB for a UMD) on the drive that
holds the player's data folder, not beside the compressed file, which you can keep or move. The work runs on a background worker with progress and cancel: each add reads the whole
file for its identity, and a file with the same bytes as one added before, under any name or in any folder,
reuses that expansion. Otherwise the expansion is written beside its final name, its size is checked, the file is
read once more to check that it did not change meanwhile, and the expansion is renamed into place, so a cancelled
or failed expansion leaves nothing behind. The file's size, write time, change time and file identity are noted
before it is read and checked again before anything is recorded; with the second read, they stop a file that
changed while it was added as `DISC_IMAGE_READ_FAILED`. What that catches depends on the system:

- On Windows the file is also held while it is added, so no other program can write to, rename or replace it (on
  a local drive, or a server that enforces this): there is no change to catch.
- On Windows, a file another program already has open for writing, such as a download or sync tool, is read
  shared, and the log says so. That program can still write to it (not rename or replace it). A change still in
  place at the second read is always caught; one it undoes before then is caught by the change time, unless the
  program also sets the change time back, which Windows allows.
- On Linux nothing holds the file, and any change is caught, even one undone before the second read (the bytes
  and write time restored, or the file renamed away and back), because no ordinary program can set a file's
  change time.
- A drive formatted FAT32 or exFAT stores no change time, so there an undone change may be missed unless it
  leaves the size or write time different.

A CHD whose header records the
SHA-1 of its data (every `chdman` image does) is checked against it, and a mismatch stops the import as damaged.
An image added by an earlier version, which recorded a sample of the file (its size, write time and first 64 KiB)
instead of its identity, is used again only after it is compared byte for byte with the file; its record is then
updated in place. Adding the same file from a second window or tool while the first is still adding it is refused
as `DISC_IMAGE_IMPORT_BUSY`. The library keeps the expanded `.iso` for the build and shows the file you picked.
`--iso=<file>` takes a compressed image the same way once the player's window is open; with `--stage`,
`--stage-only`, `--launch-now` or `--headless-launch` it is expanded before inspection, with progress on the
console.

A file it can't use stops with a named result: `DISC_IMAGE_TRUNCATED`, `DISC_IMAGE_HEADER_INVALID`,
`DISC_IMAGE_VERSION_UNSUPPORTED`, `DISC_IMAGE_SIZE_INVALID`, `DISC_IMAGE_INDEX_INVALID` or
`DISC_IMAGE_BLOCK_CORRUPT` for a damaged or unknown header or block, `DISC_IMAGE_WRITE_FAILED` when the `.iso`
can't be written (often a full drive), and `DISC_NOT_PSP` when the image holds no PSP game. A CHD made as a CD
image (`chdman createcd`) stops as `DISC_IMAGE_CHD_CD_UNSUPPORTED`: make it again from the `.iso` with
`chdman createdvd`. A hard-disk, laserdisc or parent-linked CHD stops as `DISC_IMAGE_CHD_UNSUPPORTED`. CHD is
read with the vendored libchdr ([`third_party/libchdr/`](../third_party/libchdr/PROVENANCE.md)); CSO and ZSO
are read by the project's own code in `src/core/nk_disc_expand.c`. `python tools/nk_cli.py bringup` and
`tools/nk_core/iso_inspect.py` take the same files and expand them through the same C code, with the
`nk_disc_expand` tool that `tools/nk_core/disc_expand_tool.py` builds in `<user data>/cache/build-shared/tools/`.

### User title manifests (`<user data>/manifests`)

For titles requiring a title manifest overlay, place the manifest JSON files in:

```text
<user data>/manifests/
└── <manifest_name>.json
```

At startup, `nakagawa_player.exe` scans `<user data>/manifests` in filename order and loads up to eight valid overlays.
The player matches the `.json` extension case-insensitively.
When two files have the same title `id`, the later one replaces the earlier one, and both count toward the eight.
The stderr report can truncate or omit diagnostics when its buffer fills.
`python tools/nk_cli.py` follows the same order, limit and same-`id` rule for `inspect`, `prepare`, `bringup` and
`launch`.

`launch` plans from the `manifest.json` in the prepared game folder. Its `iso_path` must be the disc image's full
path: a relative one is refused, not resolved. A key may appear only once.

For non-experimental library entries, `python tools/nk_cli.py build-package` searches for `*.json` in
`assets/titles` before `<user data>/manifests`, with no eight-overlay cap. Use lowercase `.json` so both tools
can find the file on case-sensitive systems. Experimental entries require the manifest from their saved profile.

### Windows installer (`Setup.exe`)

A release can also carry `nakagawa-recomp-<version>-windows-x64-setup.exe`
([#2208](https://github.com/Jstar269/nakagawa-recomp/issues/2208)), a per-user installer with the same files as the
ZIP. v0.1.0 carries it; v0.0.3 and v0.0.4 do not. It needs no administrator and installs to `%LOCALAPPDATA%\Programs\Nakagawa Recomp` (you can choose another
folder). It adds a Start-menu entry and, if you tick it, a Desktop one, both with the player's taskbar identity, and
an entry under Apps & features. It makes no network call.

- **Update:** run the next release's Setup; it uses the same folder. Setup replaces every file the new release
  ships, even one you edited, so copy an edited file somewhere else first to keep your version. It then deletes
  each file the previous release installed there (as listed in that install's own `SHA256SUMS.txt`) that the new
  release no longer ships, but only if the file is unchanged since Setup installed it, and removes the folders that
  leaves empty. If an update stops before all files are copied, run Setup again: it still does that cleanup. Setup
  skips the cleanup, and deletes nothing, when the folder is not the one Setup last installed to or has no
  `unins000.dat`, or when the old or new `SHA256SUMS.txt` is missing or not valid. A file you added
  stays unless the new release ships a file with the same name in the same folder, which replaces it. Files you
  edited that the new release no longer ships, a portable `bin\data` and `bin\portable.txt` stay,
  nothing is deleted through a junction or symbolic link, and `%LOCALAPPDATA%\Nakagawa` (your games, saves and
  settings) is not touched. The player's Settings page offers the release page for a copy Setup installed, not a
  ZIP download.
- **Uninstall:** Apps & features, or `unins000.exe` in the install folder. It removes the program and keeps
  `%LOCALAPPDATA%\Nakagawa` (the `config`, `data`, `cache`, `logs` and `saves` folders) unless you tick "Also delete my
  games, saves and settings" on the uninstall page and confirm a second time; a silent uninstall never deletes them. A
  RetroAchievements sign-in token in Windows Credential Manager also stays unless you tick the box; the box removes
  that token too. A portable `bin\data` always stays: when there is one, the page names it, and the box deletes
  nothing in it. A junction or symbolic link inside those folders is removed as a link and what it points to
  is left alone. Close the player first: the uninstaller does not close it, and stops without changing anything while
  it runs.
- **One copy per shortcut name:** the installer and `tools/stage_install.py` write the same Start-menu shortcut, so
  Setup refuses to install while a shortcut of that name starts another copy (for example one made by
  `stage_install.py`), and `stage_install.py --shortcut`, `--start-menu-shortcut` and `--desktop-shortcut` refuse to
  replace a shortcut that starts another existing copy or that cannot be read (a shortcut whose program is gone is replaced). Uninstall or
  delete that copy and its shortcut first. The two also never share a folder: Setup refuses a folder
  `stage_install.py` set up, and `stage_install.py` refuses a folder with Setup's `unins000.exe`
  (`INSTALL_DESTINATION_INSTALLER_OWNED`).

### Portable mode (`portable.txt`)

By default on Windows, `config`, `saves`, `cache` and `logs` are siblings of `data` under
`%LOCALAPPDATA%\Nakagawa`. To keep the library, saves, settings, logs, cache and downloads
beside the program instead, for a USB stick, a handheld PC or two versions that must not share
settings, create an empty file named `portable.txt` in the same folder as `nakagawa_player.exe`.

- The data root is then `data` in that folder (`<program folder>\data`, made on first start); the
  config, cache, logs and saves folders sit inside it, exactly as with
  `--user-data-root=<folder>`.
- While Win32 long paths are off (the Windows default), keep the path of the folder that holds `bin` to 67
  characters or fewer: in a deeper one the first build stops with `PATH_TOO_LONG`.
- The decision is made once, in `src/core/nk_portable.h`, and handed to the platform's one
  override (`nk_platform_set_app_data_dir_override`), so the library, packages, fonts, settings,
  saves, logs and the folders the player hands to the build tools and the game all follow it.
- An explicit `--user-data-root=<folder>` wins over the marker.
- If the folder cannot be written (a read-only install, a full or write-protected drive) the player
  refuses to start with `PORTABLE_NOT_WRITABLE` (a dialog on Windows, stderr elsewhere). It never
  falls back to the per-user root. To go back to the default profile, close the player and set the
  `portable.txt` marker aside. Remove the explicit data-root option from the launch command if you used one.
  Neither action copies your data. Check **About** before saving; the profiles are separate.
- **About** shows the data folder in use and says when it is the portable one.
- You can move the whole program folder, also to another drive letter, while the player is closed. The library has
  full paths, so at its next start the player looks for what is missing in `data` as it is now: the discs Nakagawa
  keeps there (a compressed image it expanded, a converted package, a homebrew program) and the files it unpacked
  from a disc. It takes only the same disc, at the same place in `data`, with the same size, disc ID and version, and
  saves the new paths. It looks nowhere else: when a disc image of your own has another path now, add it again.
- When updating without a data-root override, close both players and back up the entire portable data folder first.
  Unpack the new version separately, then copy `portable.txt` and the whole `data` folder beside the new executable
  before launching it. If you use an explicit data root, verify it in **About** and back up that root instead.
  The copied library points into the old install as long as that is there. Once you have deleted or moved the old
  install, the next start finds everything in the new `data` folder as above. Move a disc image of your own out of
  the old install first, and add it again from its new place.

### Start a game from another launcher

A front-end such as Quiver, Pegasus, ES-DE, LaunchBox or Steam ROM Manager starts a game by running a program
with arguments. Nakagawa Recomp works with any of them that can run an executable with a command line.
See the [player stability policy](RUNTIME_PACKAGING_ARCHITECTURE.md#7-per-user-data-formats-and-versions)
for supported contracts and how changes are announced.

- **Program:** `bin\nakagawa_player.exe` inside the unpacked release ZIP
  (`nakagawa-recomp-<version>-windows-x64.zip`).
- **A game already in your library:** `nakagawa_player.exe --launch-title=<disc ID>`, for example
  `--launch-title=ULUS10041`. If several images share the disc ID, the player refuses a bare ID. The
  `<disc ID>:<SHA-1>` form and **Add to Steam** both require the library entry's stored SHA-1 in that case.
  The player runs without opening its library window and waits for any game it starts.
- **A disc image the front-end hands over:** use `nakagawa_player.exe --iso=<path> --launch-now` to stage and
  launch a supported disc with a usable runtime. This route refuses experimental discs. For supported discs,
  `--stage` opens the staging wizard and `--stage-only` runs staging and exits.
- **Spaces in a path:** quote the whole path in the front-end's template, as in `--iso "<path>"` or
  `"--iso=<path>"`. Every option that takes a value accepts `--name=value` or `--name value`, so either
  spelling works; a value cannot itself start with `--`.
- **Nothing is ignored in silence.** An option missing its value, or a value given to a switch, is refused: the
  player names the problem on standard error (and in `player-output.txt` in the logs folder when it has no
  console), shows no window and exits with code 2. A `--user-data-root` folder that cannot be used is refused with
  the same exit code; the reason is in the default profile's `player-output.txt` when there is no console, and in a
  message box too unless the run is one without a window (`--stage-only`, `--prepare`, `--screenshot`,
  `--headless-launch`, `--help` or `--version`). An unknown option or a game path without `--iso` is refused the
  same way beside an option that runs without the launcher window (`--launch-now`, `--launch-title`,
  `--launch-index`, `--stage-only`, `--prepare`, `--expect-disc`, `--screenshot`, the `--headless-*` options,
  `--help` and `--version`), so a front-end template with a typo fails loudly. Otherwise, as when a disc image is
  dragged onto `nakagawa_player.exe` or opened with it, the launcher opens and its library names what it ignored
  (a path by its file name only), and so does the log; add the game with `O` or by dropping it on the window.
  `nakagawa_player.exe --help` lists the options and `--version` prints
  `Nakagawa Recomp v<version> (commit <hash>)` on one line and exits 0.
- **Where the data lives:** per user by default (`%LOCALAPPDATA%\Nakagawa\data`). An empty `portable.txt` beside
  `nakagawa_player.exe` (see Portable mode above; Quiver can add one from its Manage menu) moves it to
  `<program folder>\data`, and `--user-data-root=<folder>` wins over both. A launcher that backs up saves reads
  them from `%LOCALAPPDATA%\Nakagawa\saves` by default, or from `saves` inside the portable or explicit data root.
- **One launcher per data folder on Windows and Linux.** A second start on the same data folder starts
  nothing, says so on standard error and exits with code 0. Windows tries to bring the open window forward.
  Linux shows a box asking you to switch to the open window. Windows also says so in
  a box when it was asked to start a game (`--launch-title`, `--launch-now`, `--launch-index`) or to add a disc
  image (`--iso`, or a file dragged onto `nakagawa_player.exe` or opened with it), when it was given arguments it
  did not use, or when it could not bring the open window forward. It then exits only once the box is closed. With
  `SR_WINDOW_HIDDEN=1` (a test or scripted run) no box opens: its text goes to standard error on a
  `[PLAYER] DIALOG_HIDDEN` line and the start exits at once. Runs with `--screenshot`, `--view`, `--stage-only`,
  `--headless-launch` and the test harness (`--ui-test-*`) are not affected: they run beside an open launcher.

Exit codes of a start from the command line (`--help` prints the same list; a code can have several causes):

- `0`: Done. A game that was started returns its own exit code instead, whatever it is.
- `1`: The launcher window could not be created, a UI test failed, a --screenshot could not be saved, the manifest overlay could not be loaded, or a --stage-only, --prepare or --headless-launch run could not read, convert or inspect the disc image.
- `2`: The command line, the data folder, the --launch-title name or the library entry was refused, staging needs a supported --iso, or the --prepare disc is not the one --expect-disc names.
- `3`: The game has no runtime prepared for this device (build it in Nakagawa Recomp), or staging (--stage-only, --prepare, or --launch-now with --headless-launch) cannot set it up (not in the catalog, no profile, out of memory), or --prepare has no build tools it may use without asking.
- `4`: The game or the launcher could not start, an experimental profile could not be made, staging (--stage-only, --prepare, or --launch-now with --headless-launch) failed, or a --prepare build failed.
- `5`: The game's window request was lost.
- `6`: The game ended abnormally (a crash), or in staging (--stage-only, --prepare, or --launch-now with --headless-launch) the game's folder path is too long for the library record.
- `7`: A headless run timed out, or in staging (--stage-only, --prepare, or --launch-now with --headless-launch) the game could not be saved to the library.
- `8`: A headless acceptance checkpoint was not reached, or in staging (--stage-only, --prepare, or --launch-now with --headless-launch) the game's data folder could not be checked.
- `9`: In staging (--stage-only, --prepare, or --launch-now with --headless-launch), another run holds the game's staging, or a file takes the game's folder name.
- `10`: Windows couldn't load SDL3.dll.
- `11`: Windows couldn't load SDL3_ttf.dll.

When a `--launch-title` start is refused, the player also shows a message box, so a front-end with no console still tells the user. With `SR_WINDOW_HIDDEN=1` (a test or scripted run) no box opens: the box's title and text go to standard error on a `[PLAYER] DIALOG_HIDDEN` line instead.

### RecompLauncher

[RecompLauncher](https://recomplauncher.com) installs the release ZIP and sets up Hot Shots Tennis: Get a Grip
(UCUS-98701) from your own disc image through its Easy Setup. It reads `recomplauncher.json` at the top of the ZIP,
beside `bin\`; the same file is at the top of the source tree. Starting `nakagawa_player.exe` yourself is unchanged:
with no options it opens the launcher window and your usual library.

- **Setup step:** `nakagawa_player.exe --prepare --user-data-root=<folder> --expect-disc=UCUS98701 --game=<disc image>`.
  It takes the same images as the library (`.iso`, `.cso`, `.zso`, `.chd` or a PSN `EBOOT.PBP`) and refuses any
  other disc with exit code 2, leaving the folder as it was: an `.iso` or a package names its disc before anything
  is written, and a `.cso`, `.zso` or `.chd` once it is expanded, after which the expansion is removed again
  (`DISC_IMAGE_WRONG_DISC`). A compressed image that holds no PSP game, or names no disc ID, is refused as well,
  and that also leaves the folder as it was. It then sets up the game's files, and builds the game for your PC with the build tools in
  the ZIP (unpacked into `tools\` in the folder given with `--user-data-root` the first time), without a window and
  without asking anything. It prints `progress <0 to 1> <text>`
  lines as it goes and ends with the reason when it stops. `--game` is the same as `--iso`. The authentic build is
  always made; when the settings choose Ace for the game, its Ace build follows. Run again with nothing to do, it
  says `Already built: the game` (and `Already built: its Ace build` with Ace) and exits 0; after an update of
  Nakagawa it builds again.
- **Done when:** `<folder>\packages\UCUS98701\package.json` exists. The build moves the finished package into place
  in one step, so that file is never there for a half-built game. The build reads the disc image, so it cannot run
  again without it.
- **Play:** `nakagawa_player.exe --user-data-root=<folder> --launch-title=UCUS98701` starts the game straight away,
  with no launcher window. Exit code 2 means the game is not set up in that folder; 3 means the build for the chosen
  play mode is missing (Ace has its own), so set up again.
- **Everything in one folder:** RecompLauncher passes its own data folder (`recompdata` in the game's folder) as
  `--user-data-root`, so the library, builds, settings (`config\settings.json`), saves (`saves\`), logs (`logs\`)
  and cheats (`cheats\UCUS98701.ini`) stay there, separate from the library of a Nakagawa you start yourself.
- **Settings in RecompLauncher:** The player's settings file accepts internal resolutions of 1x, 2x, 3x, 4x and 8x
  for Enhanced and Ace. The window, picture scaling,
  V-Sync, the play mode (Authentic, Enhanced or Ace), Widescreen, texture filtering and supersampling are the
  player's own settings, written into that `settings.json`; the player reads them when the game starts.
  RecompLauncher also turns off the player's update check at start, since it brings each release itself. It keeps the
  play mode itself, so its file says `authentic_draws_at_1x` from the start and nobody is moved out of Authentic there:
  who played in Authentic at 2x or more in v0.1.0 gets the PSP's own 480x272 after the update, and chooses Enhanced for
  the higher resolution.
- `tools/test_recomplauncher_manifest.py` checks the file against the player's options, folders and settings.
  `NK_RECOMPLAUNCHER_SCHEMA=<downloaded schema.json>` adds the full check against
  [the schema](https://recomplauncher.com/schema/recomplauncher.json); tests never download it.

### System fonts

Nakagawa ships open replacement fonts. For the PSP's original lettering, use the Experimental
[updater import](#your-own-firmware) or copy plain PlayStation Glyph Format (`.pgf`) files from your
own PSP. Both methods keep your fonts on your computer. A library module on the game's disc is the
game's, even when system software has one of the same name and tag
([Encrypted executables](#encrypted-executables)).

> [!NOTE]
> Do not confuse system fonts with `libfont.prx`. `libfont.prx` (located under `place_game_here/EXTRACTED/decrypted/libfont.prx` or `<user data>/titles/<DISC_ID>/decrypted/libfont.prx`) is a game-supplied guest middleware PRX executable module implementing the `sceFont` API; it does not contain the actual font glyph outlines. Typography requires the separate `.pgf` font files.

#### What the user supplies

From your own PSP, copy its PGF font files to a folder on a USB drive, a memory stick, or your PC. Copy all eighteen: `jpn0.pgf`, `ltn0.pgf` through `ltn15.pgf`, and `kr0.pgf`. A game that asks for a font you have not imported gets a stand-in, which looks different from the PSP's font: a nearby imported Latin size, the older single Latin import, or the project's own font. Where nothing stands in, it gets no font. The import reads every `.pgf` file directly in the folder you choose and checks each one with the same native reader the player uses. It keeps the source filename long enough to identify firmware Latin files:

- Japanese: covers kana (U+3042 or U+30A2).
- Korean: covers Hangul (U+AC00 or U+D55C).
- Latin: covers the Latin letters (U+0041 and U+0061) and neither of the above. Files named `ltn0.pgf` through `ltn15.pgf` are imported under their matching registry indices; all supplied files in that range are imported independently.

A file that covers both kana and Hangul, or neither, names no slot and is skipped. Files over 16 MiB are refused. Other Latin filenames retain the single legacy Latin import; if several such files name the same slot, none is imported until you choose one with `--choose latin=<file>`. Duplicate case variants of the same `ltnN.pgf` index are left unimported as ambiguous.

If you already copied your own PSP's fonts into a folder for another program, point the import at that folder; replacement fonts that other programs ship in place of a PSP's are accepted too, but they are shown as stand-ins, never as your PSP's own.

Use your own PSP or updater; fonts from an updater are covered in [Your own firmware](#your-own-firmware). The plain folder import accepts plain `.pgf` files, replacement fonts included. The project provides no download links or third-party repositories. The plain folder import makes no network request, uses no key, and does no decryption, and it never uploads anything.

#### Copying the fonts from your PSP

The fonts are optional. Without them, games still run, and their text uses the project's own open fonts, which look different from the PSP's.

The font files live in the PSP's system storage, `flash0:/font/`. They are plain files, not encrypted, but the PSP's official firmware doesn't show its system storage to a PC: on a PSP with official firmware only, there is no way to copy them yet. With custom firmware there are three ways. Use the first one that works for you; they are listed safest first:

1. **A folder you copied before.** If your PSP's `font` folder is already on your PC, open **Settings**, then **PSP FONTS** in the player, choose **CHOOSE FONT FILES** and pick its `.pgf` files. The PSP isn't needed at all.
2. **Nakagawa Font Copy** ([below](#nakagawa-font-copy)). A small PSP app copies the fonts to your Memory Stick, and **GET FONTS FROM MY PSP** in the player imports them from there. The PC only sees your Memory Stick, never the PSP's system storage.
3. **The PSP's system storage as a USB drive** ([below](#the-psps-system-storage-as-a-usb-drive)). Use it only when you can't use the first two.

##### Nakagawa Font Copy

Nakagawa Font Copy is a small PSP app built from this project's source in `src/psp_companion/` (#737). It reads the PSP's font files, decrypts nothing and changes nothing on the PSP. It writes only to its own folder, `NAKAGAWA/fonts`, on the Memory Stick, or on a PSP Go's internal storage when you start it from there.

Before you connect the PSP by USB for any step below, make sure your firmware's USB device setting (if it has one) is on **Memory Stick**.

1. Build the app with the PSPSDK (`make -C src/psp_companion`; see [PSPDEV integration](PSPDEV_LOCAL_VERIFICATION.md)), then copy `src/psp_companion/build/EBOOT.PBP` to `PSP/GAME/NAKAGAWAFONTS/EBOOT.PBP` on the Memory Stick. Releases do not include the app.
2. On the PSP, open **Game > Memory Stick > Nakagawa Font Copy** and press **X**. The app copies every `.pgf` file in `flash0:/font` and checks each copy against the original, then says how many fonts it copied. Running it again keeps each copy that still matches the PSP's file (same size and SHA-256) and copies the rest again.
3. Leave the app, connect the PSP to your PC with a USB cable, and turn on **Settings > USB Connection** on the PSP. The Memory Stick appears on the PC as a drive. If the drive shows folders such as `font`, `kd` and `vsh` instead of `PSP`, it is the PSP's system storage, not the Memory Stick: don't change anything on it. Eject it, press **O** on the PSP, and set the USB device setting back to **Memory Stick**.
4. In the player, open **Settings**, then **PSP FONTS**, and choose **GET FONTS FROM MY PSP**: the player finds the Memory Stick's `NAKAGAWA\fonts` folder and imports it. You can instead choose **CHOOSE FONT FILES**, open that folder and pick its `.pgf` files. From a terminal, `python tools/nk_cli.py fonts import <drive>:\NAKAGAWA\fonts` does the same, with your PSP's drive letter in place of `<drive>`.
5. When the import is done, eject the drive on the PC (right-click it in File Explorer, or select it and press Shift+F10, then choose **Eject**). Then press **O** on the PSP to end the USB connection.

The app only lists `flash0:/font` and opens its files read-only. If the PSP does not let it list the folder, it opens the eighteen firmware font files (`jpn0.pgf`, `kr0.pgf` and `ltn0.pgf` to `ltn15.pgf`) by name instead. Its build pins the file calls it may make, so no remove, rename or file-control call can be in it. The copy code is the hardware oracle's `font-files` case ([`HARDWARE_ORACLE.md`](HARDWARE_ORACLE.md)), and `tools/test_psp_oracle.py` checks which files the app selects and that it writes only inside its folder.

##### The PSP's system storage as a USB drive

Some custom firmware can show the PSP's system storage to the PC as a USB drive.

> [!WARNING]
> The system storage holds the files your PSP needs to start. If anything on that drive is changed, the PSP may not start again. Use this route only if your firmware's menu has a read-only option for USB, and turn it on. If it has none, use [Nakagawa Font Copy](#nakagawa-font-copy) instead. Only copy from the drive: never move, rename, delete or add anything on it. If Windows offers to scan, fix or format the drive, choose **Cancel** or **Continue without scanning**.

These steps are for ARK (ARK-4 or ARK-5), whose menu has a **USB Read-Only** setting:

1. On the PSP, open **Settings > Custom Firmware Settings**.
2. Set **USB Read-Only** to **On**, then set **USB Device** to **Flash 0**. Don't skip the read-only setting. If your menu has no **USB Read-Only** setting, leave **USB Device** on **Memory Stick** and use [Nakagawa Font Copy](#nakagawa-font-copy) instead.
3. Connect the PSP to your PC with a USB cable, then open **Settings > USB Connection** and press **X**. A new drive appears on the PC. It holds the PSP's system files (folders such as `font`, `kd` and `vsh`), not your Memory Stick. If it shows your Memory Stick's folders (`PSP`, `ISO`) instead, end the connection and check step 2 again. If Windows offers to scan, fix or format the drive, choose **Cancel** or **Continue without scanning**.
4. Copy the fonts in one of two ways. In the player, open **Settings**, then **PSP FONTS**, and choose **GET FONTS FROM MY PSP**: the player finds the drive and imports its `font` folder itself, only reading it. Or, on the PC, copy the drive's `font` folder to a folder of your own, for example `Documents\PSP fonts`. Copy, never move: don't delete, rename or add anything on that drive.
5. On the PC, eject the drive (right-click it in File Explorer, or select it and press Shift+F10, then choose **Eject**). Then, on the PSP, press **O** to end the USB connection. In **Custom Firmware Settings**, set **USB Device** back to **Memory Stick**.
6. If you copied the folder in step 4, open **Settings**, then **PSP FONTS** in the player, choose **CHOOSE FONT FILES**, and pick the `.pgf` files in the folder you copied. The page then says how many fonts it imported and lists where each font comes from.

On PRO or LME custom firmware, open the VSH menu (press **SELECT** in the XMB) and look for a read-only option for USB before you change anything. If it has none, leave **USB DEVICE** on **Memory Stick** and use [Nakagawa Font Copy](#nakagawa-font-copy) instead. If it has one, turn it on, set **USB DEVICE** to **Flash 0**, and follow steps 3 to 6 above: copy only, eject the drive, end the USB connection, and set **USB DEVICE** back to **Memory Stick**.

If no drive appears at all, a plugin that uses the USB port, such as PSPLink, is probably running. Turn it off in **Settings > Plugins**, restart the PSP, check step 2 again (after a restart **USB Device** can be back on **Memory Stick**), and repeat from step 3. Turn the plugin back on when you're done.

You can copy the whole `font` folder. The import reads only the `.pgf` files in it: `gb3s1518.bwfon` and `imagefont.bin` are not read, and `arib.pgf` is listed as refused because no game font slot uses it. The sixteen Latin fonts (`ltn0.pgf` to `ltn15.pgf`), the Japanese font `jpn0.pgf` and the Korean font `kr0.pgf` are all used exactly, so all 18 game font slots come from your own PSP ([#1536](https://github.com/Jstar269/nakagawa-recomp/pull/1536)). If you imported fonts with an older build, import them again to pick up the Japanese and Korean ones.

#### Importing fonts

```powershell
python tools/nk_cli.py fonts import <folder>
python tools/nk_cli.py fonts status
python tools/nk_cli.py fonts remove --all
```

Available options:

- `--choose <slot>=<file>`: Pick a file for a generic slot that several files name (`japanese`, `latin`, or `korean`). Named `ltn0.pgf` through `ltn15.pgf` files select their own Latin indices and need no choice.
- `--user-data-root <path>`: Override the target per-user data directory (default: `%LOCALAPPDATA%`, then `%APPDATA%`, under `Nakagawa\data` on Windows; `~/Library/Application Support/Nakagawa/data` on macOS; `$XDG_DATA_HOME/Nakagawa/data` or `~/.local/share/Nakagawa/data` on other POSIX systems, or an earlier install's own folder, as **Where your data lives** says).
- `--json`: Emit a machine-readable report of the outcome for each file, and of each slot's status.

The import copies each accepted file into the per-user cache and writes `manifest.json` with `schema_version: 2` and an ISO 8601 UTC `import_time`. Generic files remain in `files`; indexed Latin files are listed in `latin_indices` with their index, size, SHA-256, user source, and reader version. The originals are not touched. Each font is written through to the disk before the manifest names it. When a listed font gets new bytes, its entry names them too (`next_size`, `next_sha256`) until the import ends, so a crash in between leaves a font that the manifest still vouches for. After a crash the entry keeps both until a later import. A removal takes a font out of the manifest before it deletes the file. Imports and removals, in the player and on the command line, hold `.font-cache.lock` in the cache folder, so only one runs at a time. Re-importing is idempotent, and entries not changed by the new run are retained. An import stops and changes nothing when `manifest.json` is there but can't be read (try again) or is damaged (remove the imported fonts, then import them again):

```text
<user data>/fonts/v2/
├── manifest.json
├── nkjpn.pgf   (Japanese slot)
├── nkltn.pgf   (legacy unindexed Latin slot, if imported)
├── ltn0.pgf    (Latin registry index 1)
├── ...
├── ltn15.pgf   (Latin registry index 16)
└── nkkr.pgf    (Korean slot)
```

Japanese and Korean keep their existing imported-file-then-project-file resolution. Each Latin index uses its exact imported `ltnN.pgf` first. If it is absent or invalid, the runtime uses the nearest valid indexed import in that index's eight-file size group (the lower index wins an equal-distance tie). A cache containing only the older single-file Latin import continues to serve that file for all indices, preserving pre-index behavior. Other caches fall back to the project's face for that index, which has its family, style and size (`nkltn.pgf` for `ltn0`, `nkltn1.pgf` to `nkltn7.pgf` for `ltn1` to `ltn7`, `nkltns.pgf` for `ltn8` and `nkltn9.pgf` to `nkltn15.pgf` for `ltn9` to `ltn15`), then to the project's regular face of that size, then to the legacy import only when no project Latin font is available. What the project fonts still do differently from a PSP's is listed in [`font/README.md`](../font/README.md#without-your-psps-fonts-what-changes). The player status and one startup log line per index identify every fallback, including an absent exact file. Those lines list every font a game could ask for; a `flash0: game opened` line, once per file, names each font the game does open, with the file that serves it and its source. The log line names the requested PSP file, the file that backs it and its source: `selection=exact` for the user's own file, `selection=replacement` for an imported replacement font, `selection=substitute fallback=same-size`, `fallback=legacy` or `fallback=project` for a stand-in, and `backing=none fallback=missing` when nothing serves the index. The Japanese and Korean fonts (registry indices 0 and 17, `jpn0.pgf` and `kr0.pgf` on a PSP) get one such line each, where the project font is a substitute. `fonts remove --slot latin` removes the generic Latin import and all sixteen indexed files; the other slot removals are unchanged.

The per-user data directory is the one font root. The import, the status and the preflight in the player, the launcher, and the runtime all read `<user data>/fonts/v2`; the launcher hands that root to the runtime as `SR_USER_DATA_ROOT`. A runtime root (`--runtime-root`) does not hold fonts, so an import written under `<runtime root>/fonts/v2` by an earlier build is no longer read. The launcher's old lookup under a showcase demo's `<demos>/fonts/v2` is removed for the same reason: the demos read the per-user directory too, so an import placed there is no longer read. To use it again, run `python tools/nk_cli.py fonts import <folder>` on the original `.pgf` folder (with the same `--user-data-root` you use for the player), or copy that `fonts/v2` folder unchanged to `<user data>/fonts/v2`. The manifest's size and SHA-256 are checked on use, so a copy that does not match is refused rather than served.

> [!NOTE]
> The in-game font path serves the slot files in two ways. The HLE `sceFont` shim and the read-only `flash0:/font/` device share the same index resolver. Japanese and Korean keep their current source order. Each Latin registry entry reports its requested `ltnN.pgf` name and reads the exact indexed file, a same-size-group indexed fallback, the legacy single-file import when it is the only Latin import, or the project Latin PGF. Sizes and names come from the bytes actually served. Exact and same-group indexed files report the served index's measured style; project and legacy files report Regular. Missing exact files remain visible in the setup prompt and startup log.

#### Verification and player status

To verify that system fonts are in place:

1. **CLI:** `python tools/nk_cli.py fonts status` prints Japanese and Korean status plus one line for each of the 16 Latin indices. A line names an exact import, same-size fallback, project fallback, legacy fallback, or missing file; an imported replacement font says "a replacement font" (Japanese, Korean) or `replacement` in place of `exact` (Latin). A last line says how many of the 18 PSP fonts are your PSP's own, which no replacement font counts toward; `--json` gives that number as `own_font_count`. `fonts import` says the same of each replacement it imports.
2. **Player preflight (#300):** the `SYSTEM_FONTS` check is `OK` when every Japanese, Korean, and Latin registry index resolves to your own imported font for that exact index. It is `SYNTHETIC` (the player shows **Synthetic**, in amber) when every index resolves but at least one is a stand-in: a project font, another imported size, a legacy import or an imported replacement font ([#1300](https://github.com/Jstar269/nakagawa-recomp/issues/1300)). Games still start; the text that uses a stand-in looks different. It is `MISSING` when an index has no source, and its message includes the exact file or fallback for every Latin index. It is `INVALID` ([#313](https://github.com/Jstar269/nakagawa-recomp/issues/313)) when the manifest is malformed or a listed file fails its check. Whenever a font is not your own import, the check's sentence in the player says which fonts in plain words (for example "the Japanese font, 10 of the 16 Latin fonts and the Korean font"), says that games asking for them get a stand-in font that looks different, or no font where nothing stands in, and points to Settings, PSP fonts; the check's message in the log keeps the exact file for every font ([#1300](https://github.com/Jstar269/nakagawa-recomp/issues/1300)).
3. **Player settings:** **Settings > PSP fonts** shows whether games use your fonts, stand-ins or a mixture. **Show details** lists the files and their fallbacks. **Get fonts from a game disc** starts the [Experimental updater import](#your-own-firmware). The existing options are under **Other ways**.
   - **GET FONTS FROM MY PSP** imports the fonts straight from a PSP connected by USB. It finds the PSP's system storage shown as a USB drive (a `font` folder at the drive's root, next to its `kd` and `vsh` folders; see [Copying the fonts from your PSP](#copying-the-fonts-from-your-psp)), or the `NAKAGAWA/fonts` folder that Nakagawa Font Copy fills on the Memory Stick. It looks at the root of every fixed or removable drive on Windows, in each folder of `/Volumes` on macOS, and in `/media`, `/media/<name>`, `/run/media/<name>` and `/mnt` elsewhere. It only lists folders, and nothing leaves the computer. When it finds no PSP, the page says what to do.
   - **CHOOSE FONT FILES** opens a file picker; the import reads every `.pgf` file in the folder of the files you pick.
   - **REMOVE IMPORTED FONTS** asks first, then removes the imports. It is off while there is nothing to remove.

   Each button reports its outcome on that page. Import fonts here after setup. The page works with a keyboard, a mouse or a controller.
4. **Game page:** when a game starts in Authentic and any of the 18 fonts is a stand-in or a replacement, its page says "Text uses stand-in fonts. For the original look, get the fonts from your PSP." with **GET FONTS FROM MY PSP**, which opens **Settings > PSP fonts** and looks for a connected PSP, and **HIDE**, which hides the line for that game for good. On Android the first button is **CHOOSE FONT FILES**, which opens **Settings > PSP fonts** and its file picker. The game starts either way.

## 3. Build

**Quick start.** A checkout of `main` is the development version, whose player calls itself `0.1.1-dev`. To build
the released version, check out the `v0.1.0` tag, whose player calls itself `0.1.0`.

1. Get the source and build the player from its folder:
   `git clone https://github.com/Jstar269/Nakagawa-Recomp.git`, then `cd Nakagawa-Recomp`, then
   `mingw32-make player`.
2. Start `build\nakagawa_player.exe`, then drag a game's `.iso` into the window or choose **START SETUP WIZARD**.
   For more games, open **Add game** (+) in the library, then **Choose files** or **Choose a folder**.
3. The player checks the disc. If the game's code is encrypted, Nakagawa decrypts your own disc on your PC into that
   game's folder. If a file can't be decrypted, the player names it and the reason, and you can add a decrypted copy
   from your own disc instead.
4. Press **Set up**, then **Play**. If your PC doesn't have the build tools yet, consent once and the player
   downloads the exact versions it needs.

The release ZIP includes two showcase demos that need no game files. From a checkout,
`mingw32-make player showcase` builds them, and the player lists them on its own. On Windows this needs WSL 2 and
PSPDEV ([steps](#showcase-demos-on-windows-wsl-2-and-pspdev)).

**The display smoke build.** The public checkout's end-to-end display build and player launch is:

```powershell
$env:Path = "C:\msys64\ucrt64\bin;$env:Path"
mingw32-make --no-print-directory display-smoke-player
```

The first line puts MSYS2 ahead of everything else on `PATH`. If that MSYS2 has its own Python, set `PYTHON` to
your python.org interpreter first, as [PATH order](#path-order) describes, so the build keeps using it.

This generates the source-owned display fixture, runs the full two-phase pipeline,
verifies the presented framebuffer, builds the native player, and exercises its Play
route without private input. Use `mingw32-make --no-print-directory display-smoke` for
the headless build/verification without opening a window. Generated C is split into a
dynamic number of translation units based on the discovered function count and
`FUNCS_PER_CHUNK`, and on `CHUNK_TARGET_BYTES` when it is set (package builds set it to
4,000,000 bytes).

For a validated local title manifest, use the manager so every title-derived value
comes from that manifest:

```powershell
.\tools\nk_manager.ps1 -Action BuildFull -TitleManifest C:\path\to\manifest.json -GameName game
.\tools\nk_manager.ps1 -Action BuildFast -TitleManifest C:\path\to\manifest.json -GameName game
```

If `-GameName` is omitted, the manager uses the manifest's `game_name` or a portable
ID fallback; an explicit value overrides that selection. Direct Make is title-neutral
but does not run the manager planner; it must receive the validated
`TITLE_MANIFEST` and every title-derived Make value explicitly. Direct Make finds
the Vulkan SDK itself when `VULKAN_SDK` is unset, in the order the
[supported baseline](#supported-development-baseline) gives; set `VULKAN_SDK` or pass it as a Make variable to name one.

To build a runtime package (`nakagawa-aot-package`, currently schema 3) for an imported disc in the player library:

```powershell
python tools/nk_cli.py build-package <disc_id>
```

This extracts the plaintext executable (or automatically uses `EBOOT.elf` and guest PRXs from `<user data>/titles/<DISC_ID>/decrypted/`), runs the build pipeline, stages runtime assets, and promotes the package to `<user data>/packages/<DISC_ID>/`. The native player (`build/nakagawa_player.exe`) discovers, validates, and launches packages from that directory ([#297](https://github.com/Jstar269/nakagawa-recomp/issues/297)). An explicit `--module-dir <directory>` can be passed when modules are located elsewhere. When a manifest reads BSS metadata from the disc's `~PSP` executable header (`bss_metadata_source: "psp-header"`), `build-package` extracts it directly from the disc image into `cache/packages/<DISC_ID>/selected.psp` and verifies the `~PSP` magic, so `--psp-header` is only needed if the file on the disc lacks that header.

The built package ships its required guest modules inside `<package>/modules/` (copied under their manifest names), and the launcher sets `SR_MODULE_DIR` to `<package>/modules` so launches are self-contained without external dependencies. A run begins at the title's resolved run entry (`run_entry`: a declared `runtime_bindings.fallback_entry`, else `executable.entry`), ensuring that titles requiring a fallback entry point start there across both the native player and CLI launchers. Re-adding an already imported disc in the library preserves its completed staging and extraction state (`player_merge_readded_game`) when the disc ID, version, and image size match. `build-package` always builds with the public runtime backends, including the disc PGD reader. The private-backend mode (`PUBLIC_SAFE=0`) was retired on 2026-10-25, and `make` refuses it.

Package work is content-addressed below `<user data>/cache/packages/<DISC_ID>/`; the cache key covers executable bytes, analyzer/codegen semantics, codegen options, generated-code/runtime ABI epochs, compiler identity/target, and native flags. An unchanged key reuses the validated runtime package. A compatible native/runtime change reuses generated C from the separate AOT-stage cache, while compiled objects remain in the bounded object-key cache. New package schema v3 installs omit compiler intermediates but still validate every retained file through `completion-manifest.json`; the player continues to check v2 packages with their original generated-object list. The builder writes and verifies the manifest before an atomic directory promotion; same-volume installs share package files with their cache entry by hard link. Damage to a hard-linked installed artifact also invalidates that cache copy, so the next build verifies the AOT stage and rebuilds from the current inputs. The full contract and rebuild-component names are in [`RUNTIME_PACKAGING_ARCHITECTURE.md`](RUNTIME_PACKAGING_ARCHITECTURE.md#6-private-content-addressed-cache-contract-316).

To inspect a private package cache with Doctor, pass the user-data root and disc ID:

```powershell
python tools/nk_doctor.py --scope products `
  --user-data-root "$env:LOCALAPPDATA\Nakagawa\data" `
  --disc-id <disc_id>
```

Doctor reports a missing, incomplete, or stale cache entry and names the changed key component when a current key is available. Cache cleanup protects entries used by installed package variants and retains at most one previous entry and AOT stage per disc.

Builds also share compiled objects. The runtime compiles once for every game, an unchanged rebuild compiles nothing, and the system libraries a disc carries are compiled once for every game that carries the same library. These objects stay in `<user data>/cache/objects/` and `<user data>/cache/shared-libraries/` and are never uploaded or shared. Settings > BUILD TOOLS AND CACHE turns library sharing off and clears its folder. The project fonts every built game gets a copy of, the build's SDL3 lookup, and the small tools the Python commands build to decrypt or expand a disc are in `<user data>/cache/build-shared/`, so a game builds when the program's own folder can't be written. You can delete `build-shared` while no build runs; the next build makes it again. (Python keeps compiled copies of the tools in `__pycache__` folders beside them where it can write, and goes on without them where it can't.) [`RUNTIME_PACKAGING_ARCHITECTURE.md`](RUNTIME_PACKAGING_ARCHITECTURE.md#shared-compiled-objects-1306) has the keys and limits.

The GPU renderer keeps a pipeline cache in `<user data>/cache/gegpu/`, one `gegpu-<vendor>-<device>.vkpc` file per graphics card ([#2149](https://github.com/Jstar269/nakagawa-recomp/issues/2149)). It holds the compiled draw states the graphics driver built in earlier runs, so a game's first scenes stutter less on the next start. Beside it, each game has a `gegpu-<vendor>-<device>-<disc ID>.vkps` file with the small shaders made for its own draw states; what follows holds for it too. Where a graphics driver takes long to build a draw state, a file of a few bytes that ends in `.vkpd` remembers that. All of this changes only how long the game waits for the driver, never a pixel. The file is checked before the driver sees it. A file written for another card, another driver version, another build's shaders, or one that is truncated or damaged is ignored, and the run starts with an empty cache and replaces it at exit. A file that passes the checks is never replaced by less data than it holds, so a short run, a second game that ends later, or a driver that ignores the file cannot shrink the cache. For the `.vkpc` and the `.vkps` file the log says on one line at start which of these happened. The files are safe to delete at any time, and set `SR_GPU_PIPELINE_CACHE=0` to run without it.

Alternatively, to build a local AOT package directly from a validated title manifest and plaintext executable ELF, use
the planner's package action. It runs the same two-phase Make pipeline and writes the executable,
generated objects, `package.json`, and `build-report.json` under one dedicated untracked directory:

```powershell
$env:Path = "C:\msys64\ucrt64\bin;$env:Path"
python tools/title_codegen_plan.py assets/titles/my-title.json `
  --package `
  --game-elf place_game_here/EBOOT.elf `
  --output-dir build/my-title
```

For manifests with guest PRXs, add `--module-dir <directory>`; every required manifest module must
exist there, and optional modules are included only when named with
`--include-optional-module <manifest-name>`. Add `--psp-header <path>` when the manifest selects
`bss_metadata_source: "psp-header"`. `--public-safe` is available for synthetic fixture builds.
The output directory must be untracked and dedicated. The package schema and explicit unsupported
semantic-boundary records are defined in
[`RUNTIME_PACKAGING_ARCHITECTURE.md`](RUNTIME_PACKAGING_ARCHITECTURE.md#5-local-aot-package-contract-v3).
Inputs whose paths contain spaces or shell-sensitive characters (common under a Windows profile
directory) are copied into `<output-dir>/staged-inputs/` so the Make recipes can use them. When the
output directory contains spaces, the route builds in a Make-safe workspace—resolved from
`NK_BUILD_ROOT` if set, or the parent directory's 8.3 short name on Windows—and atomically promotes
the finished package to the destination. Where there is no short name (Linux, an exFAT stick, most
Windows drives other than `C:`), it builds in a new private folder `nakagawa-work-<random>`
([#5707](https://github.com/Jstar269/nakagawa-recomp/issues/5707)): beside the data folder if that path has
no space, else in the temporary folder, else at the root of the drive with the data folder. A place with too
little room is passed over. When only full ones are left, the route stops with `PACKAGE_DISK_FULL` and names
the drive. The folder goes at the end of the build. One that a stopped build left goes when the
build is stopped on Linux, and with the next build of any game on Windows; until then
`<data root>/cache/work-folders/` names it. If no place can be used, or if the path contains characters that
Make recipes cannot quote, the route stops with the named `PACKAGE_UNSUPPORTED_PATH` boundary.
An enhancement data root is read in place rather than copied. When its path has a space, the route uses
its 8.3 short form on Windows, or else a link to it (a junction on Windows) in the build's own folder. A
letter or another character Make cannot take gives it a plain name on Windows, as for the other folders. The
route stops with `PACKAGE_UNSUPPORTED_PATH` naming the data root when no other name for it can be made.
`NK_BUILD_ROOT` does not help there; move the data root to a location without such characters.
On Windows, a folder with a letter outside plain ASCII, or with an apostrophe, a bracket or another character Make
or cmd.exe takes for something else, gets a plain name for the build: `José`, `O'Brien` or `Łukasz`, for example
([#5618](https://github.com/Jstar269/Nakagawa-Recomp/issues/5618)). That is its 8.3 short name where it is plain,
otherwise a junction in a new private folder `nakagawa-build-<process>-<random>` in `C:\ProgramData`, which goes at
the end of the build. A 3DS build names that folder `nakagawa-build-for-<digest>`, the same for every build of a game, so
that Make finds its earlier objects again. This covers the build tools, the source, the temporary folder and the
output. If no other name can be made, the route stops with `PACKAGE_UNSUPPORTED_PATH` and names the folder.

`assets/titles/hst-ucus98701.json` is the HST title manifest, part of the repository since 2026-10-27: it carries HST's guest-address runtime bindings, and a `GAME_NAME=hst` build refuses to compile without it rather than silently producing a runtime with every title binding disabled. See [`assets/titles/README.md`](../assets/titles/README.md).

The manifest declares no `game_name`, so its build name is derived from its id
(`hst-ucus98701`); the manager's HST commands pass `-GameName hst`. Generic launch
resolution (issue #366) derives every runtime and image path from validated title identity only,
never from a launcher default: a developer runtime is found only under the build name the
manifest gives, and a missing one fails closed with a missing-runtime error instead of inheriting
another title's build.

The requirement is enforced incrementally, not only on a clean tree: the generated title-config
header is keyed to a content-addressed identity of the effective configuration, so dropping
`TITLE_MANIFEST` from a previously bound build directory refuses rather than reusing the header
that build left behind.

## 4. Run and test

Run `pwsh -NoProfile -File tools\nk_manager.ps1` without an action for usage (exit code 0).
The canonical manager accepts these actions:

| Action | Description |
| --- | --- |
| `BuildFull` | Clean and rebuild the selected title through the full pipeline. |
| `BuildFast` | Incrementally build the selected title without cleaning. |
| `Run` | Launch the selected title with the chosen runtime profile. |
| `Inspect` | Locate a generated C function using `-InspectFunc`. |
| `Clean` | Stop tracked build processes and clear local tracking logs. |
| `Test` | Run the Makefile `selftest` target (C++ reference-runtime selftest), not the Python suite. |
| `Verify` | Run Python tests, native selftests, and import/publication audits. |
| `DiffFunc` | Compare a function against a reference trace using `-DiffTarget` and `-DiffOracle`. |
| `FindSymbol` | Search the optional symbol reference using `-FindName`. |
| `Fuzz` | Run the Makefile `vfpu_fuzz` target. |
| `VisualOracle` | Replay a route and archive visual regression captures. |

```powershell
.\tools\nk_manager.ps1 -Action Test
mingw32-make --no-print-directory display-smoke-gui
.\tools\nk_manager.ps1 -TitleManifest C:\path\to\manifest.json -GameName game -Action Run
.\tools\nk_manager.ps1 -TitleManifest C:\path\to\manifest.json -GameName game -Action Run -SoftwareRender
.\tools\nk_manager.ps1 -TitleManifest C:\path\to\manifest.json -GameName game -Action Run -NoGui -Duration 30
```

The manager examples require a local validated manifest and its declared inputs. For
normal Vulkan runs, an explicit profile can isolate the intended task:

```powershell
.\tools\nk_manager.ps1 -TitleManifest C:\path\to\manifest.json -GameName game -Action Run -Profile Performance # log-free smoke test
.\tools\nk_manager.ps1 -TitleManifest C:\path\to\manifest.json -GameName game -Action Run -Profile Benchmark   # 1 Hz telemetry + logs/perf.csv
.\tools\nk_manager.ps1 -TitleManifest C:\path\to\manifest.json -GameName game -Action Run -Profile Benchmark -GuestProfile # plus guest-PC hotspot summary
```

`Performance` redirects the runtime's stdout and stderr to the null device; it is not a
debugging mode. `Benchmark` retains bounded startup messages and records actual presented
FPS, vblank rate, CPU/host time, GPU-wait time, present time, idle/scheduler time, and
submit/wait counts. `-GuestProfile` additionally enables the generated-PC call/block profiler and
dumps its summary at exit; use it as a second run because the instrumentation itself adds overhead.
The manager also takes `-GuestProfilePeriod N` (default 3,600 vblanks) to control bounded periodic
captures for duration-limited runs; `0` disables periodic dumps.

When `SR_FPS_CAP` is unset or `native`, the runtime caps host presentation to the PSP's
60000/1001 Hz display scanout, or to the screen's rate while an Enhanced or Ace run follows it
([contract](ENHANCEMENT_CONTRACT.md#10152-the-pace-on-a-60-hz-screen)), so repeated guest framebuffer
submissions within one scanout do no extra GPU/WSI work. The scheduler and PSP vblank continue at that rate,
and scenes below the cap are not delayed. `python tools/nk_cli.py launch` prints its planned cap and defaults
to `native`. Set `SR_FPS_CAP=0` for uncapped diagnostics or A/B measurement. A positive integer selects a host
presentation cap in frames per second. The runtime caps values above 240 at 240.

Output slots sit one cap period apart on the host clock, and a submission takes the slot
nearest to it: one that arrives up to half a period early is still presented. A guest that
flips once per VBLANK therefore keeps every frame when its flips reach the host with
scheduling jitter, while a second submission inside the same slot is still dropped and the
long-run present rate never exceeds the cap (`gui-present-selftest`).

### Presentation upscaler (`SR_PRESENT_UPSCALE`)

In the player this is **Sharper enlarging** on Settings > Enhanced and on each game's page, off for a
new library. The Medium, Ultra and Handheld graphics presets turn it on and Low and High turn it off; a
game's own value wins over the preset ([PLAYER_UI_DESIGN.md](PLAYER_UI_DESIGN.md)). The launcher sets
`SR_PRESENT_UPSCALE` from the result for an Enhanced or Ace run.

`SR_PRESENT_UPSCALE=fsr1` makes the Vulkan presenter enlarge the picture to its place in the
window with AMD FidelityFX Super Resolution 1: EASU, an edge-adaptive upscaler, then RCAS
sharpening. `off`, the default, keeps the `SR_PRESENT_SCALING` filter. It runs only when the
picture is enlarged on both axes, on every frame the presenter shows except a movie frame (a
CPU-presented one, or a GE frame that shows a decoded movie) while `SR_MOVIE_UPSCALE` is on. It is presentation only:
the guest's frame, guest VRAM and captures are byte for byte what they are with it off
(`gpu-capture-selftest` and, with a Vulkan device and a display, `display-smoke-fsr1`). A run
recording (`SR_VIDEOREC_DIR`) is enlarged by FSR 1 too, at the recording's size, and its
`record.json` names the filter ([DEBUGGING.md](DEBUGGING.md)). The pause
overlay is drawn at the window's size on the CPU, so the paused picture is not upscaled and looks
softer than the running one. Its cost is small. On an RTX 3080, EASU and RCAS took 0.40 ms per
present from 1920x1088 to 3840x2160, 0.20 ms to 2560x1440, 0.11 ms from 960x544 to 1920x1080, 0.06 ms
to 1280x800 and 0.11 ms from 480x272 to 1920x1080 (`fsr1-selftest`, which times each graphics preset's
sizes, median of 15; measured on 2026-11-08 for #2150, and a second, independent run matched within
0.01 ms). No low-end or handheld GPU has been measured. An unknown value, or a device without
compute, leaves it off with a line in the log; so does a size whose images cannot be made, which
is then not tried again. The launcher turns it off for an authentic session, and a run with it on
is stamped as enhanced (`ACE_MODE: present upscale fsr1`), which `boot_gate.py` reads. The picture
gate and the library sweep set it `off` for their own runs.

### Movie upscaler (`SR_MOVIE_UPSCALE`)

**Experimental.** In the player this is **Sharper movies** on Settings > Enhanced and on each game's page (Anime4K,
FSR 1 or Off), off for a new library and set by no graphics preset. The launcher sets `SR_MOVIE_UPSCALE` from it for an
Enhanced or Ace run, and to `off` for an Authentic one, whatever the environment says.

`SR_MOVIE_UPSCALE` gives movie frames their own upscaler: frames the CPU presents, which are decoded
movies (and every frame when the software GE draws), and on the Vulkan GE renderer the GE frames that
show a decoded movie (#2111): `fsr1` scales them with FSR 1, and `anime4k` first doubles
them once or twice with Anime4K's CNN x2 (M) network, which suits the flat colours and dark lines
of animated and pre-rendered movies, then takes them to the window's size with FSR 1 (unless the
doubled picture is already that size, as at the default 960x544 window). `off`, the
default, leaves them to `SR_PRESENT_UPSCALE`. It applies in the window and in a recording
(`SR_VIDEOREC_DIR`), each with its own passes at its own size. Use `anime4k` for line art and movies
only: on other pictures, such as fine regular stripes, it adds a faint ripple along edges. A movie
the GE presents is found by its provenance: the movie decoder notes where each picture lands, and a
GE frame is a movie frame when pictures drawn as a texture (Hot Shots Tennis draws a byte-exact copy
of each picture), or decoded into the displayed target with no GE drawing after them, cover at least
half of it ([ENHANCEMENT_CONTRACT.md](ENHANCEMENT_CONTRACT.md), section 2.2). A movie the game
converts to another format or scales on its way to the screen stays a GE frame and is not upscaled.
It helps most at a low internal resolution: above 1x the GE has already stretched the movie, and on a
1080p screen a game at 4x has nothing left to enlarge.
Like `SR_PRESENT_UPSCALE` it is presentation only: the decoded movie, the guest's frame, guest VRAM and
captures are unchanged, so screenshots and save pictures keep movies as they are
(`display-smoke-anime4k` for CPU-presented frames and `display-smoke-movie` for the GE's, both of which need a Vulkan device). A run with it on is stamped as enhanced (`ACE_MODE:
present upscale movie-anime4k`, a `phase=present_upscale` boot event and `runtime.enhancements` in the
flight bundle), so boot and flight evidence never takes it as authentic; an Authentic session from the
launcher, the picture gate and the library sweep run with it `off`. A 480x272 movie frame costs 0.31 ms
through two Anime4K stages and 0.75 ms with FSR 1 to 3811x2160 on an RTX 3080 (`anime4k-selftest`).

### Low latency (`SR_LOW_LATENCY`)

**Experimental.** In the player this is **Low latency** on Settings > Enhanced > Motion and on each game's page, off for a
new library. With VSync on, a moment's hitch can leave finished frames waiting in line for the display, and every later frame is
then shown a frame or more late. `SR_LOW_LATENCY=on` finds such a line and skips one frame for each that stays in it.
It acts only in an Enhanced or Ace run, needs a graphics driver with `VK_KHR_present_id` and `VK_KHR_present_wait`,
and changes nothing the game sees. Without them the log and the setting's row say that it has no effect. `off` is the
default.

To see what it does on your own display, play the same scene once with `SR_LOW_LATENCY=measure`, which only counts, and
once with `on`. From the player, set the variable to `measure` before you start the player, and play the game in
Enhanced or Ace: it then only counts, with **Low latency** on or off. For the second run, start the player without the
variable and turn **Low latency** on. The performance HUD (F3) shows the mean number of queued frames in its Queue row, and the log ends with
`sdl3vk: low latency: <mean> frame(s) queued on average over <n> present(s), <n> skipped`. One queued frame is about
17 ms ([contract](ENHANCEMENT_CONTRACT.md#1026-low-latency)).

### HDR output (`SR_HDR`)

**Experimental.** In the player this is **HDR output** on Settings > Enhanced > Picture and on each game's page, off for a
new library. It shows the game's normal picture on an HDR display with white at a fixed brightness: **200 nits**, **300 nits** or
**400 nits**. Nothing in the picture is brighter than that, and the pause menu and the in-game UI have the same white.
`SR_HDR` takes any whole number from 80 to 500, or `off`, the default, and acts only in an Enhanced or Ace run.

Turn on HDR in the system settings. If the display does not report HDR, the row stays visible but grey.
You can read the saved choice for the library or a game, but you cannot change it. If the driver cannot
present HDR10, the game uses SDR and logs why.

With it on, your graphics driver's own HDR effects, such as NVIDIA RTX HDR, are unnecessary: turn them off for the game.
Such an effect guesses how bright an SDR picture should be, and on top of this one it would change the colours twice.
Screenshots and recordings stay SDR ([contract](ENHANCEMENT_CONTRACT.md#1027-hdr-output)).

Runtime logs are written under `logs/`. The developer-only `SR_DEBUG=0xFF` enables every category.
See [targeted runtime logging](DEBUGGING.md) for individual categories.
On Windows, runtime output redirected to a file or pipe is buffered: a line reaches the log within 50 ms,
and everything is written when the game exits, aborts or writes a crash report. A process killed from
outside, such as by the player's Stop or Task Manager, can lose its last 50 ms of output.

Keyboard controls mirror a PSP layout: `X` = Cross/confirm, `Z` = Circle/back, `A` = Square,
`S` = Triangle, `Q`/`W` = L/R, Enter = Start, Shift = Select, and arrow keys = D-pad. The analog stick is
`I` (up), `K` (down), `J` (left) and `L` (right); the arrow keys do not move it.
SDL3 gamepads use the south/east/west/north face buttons as Cross/Circle/Square/Triangle.
In Nakagawa's own menus the bottom (south) button selects and the right (east) one goes back; **Menu select** in
**Settings** > **Controller and keyboard** swaps the two there. Games and the PSP's own dialogs don't change.
A controller that SDL has no layout for does nothing at first. Connect it, open the same page and choose **Set up this
controller**: Nakagawa asks for its buttons, triggers and sticks one by one, and you skip what it lacks. After the first
two buttons the controller can do that itself: hold the bottom button to skip, or the right one to cancel. The layout is
kept in `gamecontrollerdb.txt` in the settings folder and works in the launcher and in games; **Set up again** replaces
it. The file has SDL's own mapping format, so you can add lines from elsewhere: a line that can't be used is named in
the log, and a file over 4 MB is not read.
**Second stick** on that page gives each direction of the stick that doesn't move the PSP stick a PSP button; it is off at
first. With **Keyboard** shown, **Mouse aim** lets the mouse move the PSP stick or press those same buttons. The game
then keeps the pointer until you pause it with Esc or F1. A game built before this must be rebuilt to use the buttons.
Short presses are latched until one PSP controller sample consumes them, so normal taps work
even while a frame is slow. On Windows, Settings shows an Xbox Elite Series 2 on a USB cable as
"Xbox One Controller", because Windows gives Nakagawa the same ID for it as for other Xbox One controllers.

The full `make verify` command needs external trace data that is not in the repository. Missing `CODEGEN_ORACLE`, `MICROTEST_MODULE`, or `MICROTEST_ORACLE` inputs report `NOT_RUN` with a non-zero result. The hardware differential gate is optional: with neither `PSP_HARDWARE_TRACE` nor `LOCAL_COSIM_TRACE` it reports `NOT_RUN` without changing the result, supplying only one fails, and a matching pair reports `STRICT_V2_AGREEMENT` from the traces' own tier metadata, which is not device attestation. Legacy v1 and `PPSSPP_CORROBORATIVE` traces are corroborative only for hardware evidence.

### Cheats (CWCheat files)

**Experimental.** Cheats are off unless you turn them on ([#2639](https://github.com/Jstar269/nakagawa-recomp/issues/2639)).
Nakagawa doesn't come with cheats yet. You can use your own CWCheat files offline, or download a
community list. Each download starts only after you choose **Download** and confirm the source.

We add only cheats made for this project. Each needs a check of where it comes from, the right to share
it and the [exact game build](ENHANCEMENT_CONTRACT.md#51-published-site-data).

**Where the file goes.** One file per game, named by the disc ID without its hyphen, in the
`cheats` folder of the user data folder (create the folder if it is not there):

```text
<user data>/cheats/<DISC_ID>.ini      for example  <user data>/cheats/ULUS12345.ini
```

**A cheat database.** A game with no file of its own reads its `_S` section of
`<user data>/cheats/cheat.db`, a database of many games; the game's own file always wins. Settings >
Online and developer options > **Cheat database** fills it in either of two ways:

- **DOWNLOAD** (Windows) asks the project's list of sources (`assets/cheat_db_sources.json` in this
  repository, read from its `main` branch, so the project can change a source without a release)
  which database to fetch, then shows its name, its maintainer and its licence as stated (the
  first and only source, CWCheat-Database-Plus by Saramagrean, states no licence), warns that
  cheats can break a game or its saves, and asks before it replaces a `cheat.db` you already have.
  Only your second click fetches the file. Cancel the confirmation to leave without fetching the
  database. After you confirm, Back returns to Settings while the download finishes.
  Each source in the list is pinned to one commit of its
  repository with the file's exact size and SHA-256: a download that differs is refused by name
  (`CHEAT_DB_SIZE_MISMATCH`, `CHEAT_DB_HASH_MISMATCH`) and nothing is written. The file is also
  read by the cheat reader before it replaces anything; one with a cheat outside every game's
  `_S` line, which would apply to every game, is refused (`CHEAT_DB_NOT_A_DATABASE`).
  The page says what happened in one plain line: "Cheats added for
  1,234 games. All start off." on success, and "That file isn't a cheat database. Nothing was
  changed." on a refusal; the code (`CHEAT_DB_NOT_A_DATABASE` and the rest) stays under it as a
  detail. A refusal or a failed download leaves the `cheat.db` you had as it was, and a download that
  broke off is never installed. Before you press anything, the page also says whether a database is
  installed and on what day it was written.
- **USE MY OWN FILE** lets you pick a database from disk, then confirm its import. The player
  checks it the same way without a download pin. On Android the picked file is first copied into the app's private
  `imports/cheat-file` folder, and the copy is deleted after the import.

Every cheat in a database starts off, whatever its state character is. In each cheat line (a `_C` line
of five characters or more) the player writes `_C0` in place of any other state character: `_C1` to `_C9`
(on), and a typo such as `_CO` with a letter O, which the offered database has once. The change is one byte
for one byte, in the `cheat.db` the player saves, and a download's pinned size and SHA-256 are checked before
it. Nothing starts enabled; the [Cheats panel](#the-cheats-panel) on a game's page turns one on for that game.
A cheat line with no blank after its state character (`_C0Oops`) is kept as written: the reader lists it as
a cheat that cannot run and never applies it. The page counts the games that have at least one cheat, once
each however many sections name them. A file is still refused by name (`CHEAT_DB_NOT_A_DATABASE`) when it is
not a CWCheat file, has a cheat outside every game's `_S` line, or has no game with a cheat; one over the
size limit is refused as too large.

#### The Cheats panel

**Cheats** on a game's page lists the cheats a start would read for that game, from its own
`<DISC_ID>.ini` or, without one, from its section of the database. **Search** finds part of a name.
**Clear** shows the whole list. **Turn all off** turns off every cheat in this list, including those hidden by a search.
Each switch shows On or Off. Choose **(i)** for the full name and the file's note (a # or // comment
immediately below the name). A cheat that cannot run says so and cannot be turned on. Its details
give the reason and the line in the file. The panel's own **Cheats: On / Off** is the same setting as the
one in Settings, and a line says what a start will apply: nothing while the setting is off, or
how many cheats while it is on. A change applies the next time the game starts.

What you choose is remembered for that game in a small text file beside the cheat files, one for
your own cheat file and one for the database, and your cheat file is never rewritten:

```text
<user data>/cheats/<DISC_ID>.own.choices      for your own file, for example  ULUS12345.own.choices
<user data>/cheats/<DISC_ID>.db.choices       for the database, for example   ULUS12345.db.choices
```

- A change in one list leaves the other's choices alone: add your own file, change it and remove
  it again, and the cheats you turned on in the database's list are still on.
- Older versions kept one file for both, `<DISC_ID>.choices`. A list without a file of its own
  still reads it. It is never changed, and an older version you go back to reads only that file, so
  it has the choices it saved last.
- Until you choose for yourself, your own `.ini` file decides: `_C0` is off and `_C1` is on.
  In `cheat.db`, all cheats start off, even if you copied the file there yourself.
- Once it exists, a cheat is on only when the file names it, whatever its `_C` line says. A
  choice names a cheat by its name and its code lines, so a cheat whose codes you edit is a
  new cheat and starts off. Delete the file, and an older version's `<DISC_ID>.choices` if there
  is one, to go back to those defaults.
- The launcher passes it to the game as `SR_CHEATS_CHOICES` (empty when the game has none). A
  choices file that cannot be read whole refuses every cheat by name, on a `CHEATS:` line,
  rather than guess which were on; the panel says so and saves new choices at your next change.
- A package built before the panel existed would ignore your choices, so the launcher refuses to
  start it with cheats on and choices saved, and says to rebuild the package.
- `--cheats-file=<path>` ignores the choices you saved. In a file named `cheat.db`, all cheats still start off.

**While playing.** Start with Cheats on and a file for this game. Pause and choose **Cheats**.
Use **Next** and **Previous** to check each entry. The page shows the line and reason for a
refusal or a write held on the last frame, including writes into translated code. The library
cannot check those addresses before launch. A file refused as a whole has no list. Check the log.

**Turn on** and **Turn off** change the next frame and last until you close the game. Turning a
cheat off stops further writes. It cannot undo earlier changes to the game or its saves. Use the
library to save choices for later starts. The menu has no Cheats page during online play.

**Turning them on.** Either of:

- **Cheats** on Settings > Online and developer options in the player (off by default; stored as
  the optional `"cheats"` key of `settings.json`).
- `nakagawa_player --cheats`, for that session only, or `nakagawa_player --cheats-file=<path>`
  to read one file you name instead of the game's own (the file must exist). Neither is saved.

The launcher then starts the game with `SR_CHEATS=1`, `SR_CHEATS_FILE=<the file>` and
`SR_CHEATS_CHOICES=<the choices file for that list, when it has one>`. It exports all three for every
game it starts (`SR_CHEATS=0` and empty names while cheats are off), so a value left in your
environment never turns cheats on. With cheats off the runtime opens no
cheat file and writes nothing. A run in which a cheat applied is not evidence of how the game
runs: the boot gate and the flight bundle comparison refuse it
([Stamps and Evidence](ENHANCEMENT_CONTRACT.md#104-stamps-and-evidence)).

**The file.**

```text
_S ULUS-12345
_G The game's name
_C1 A cheat that is on
_L 0x20001234 0x000003E7
_C0 A cheat that is off
_L 0x10001238 0x00000063
```

`_S` names the disc the lines after it are for (hyphens and letter case do not count; a file with
no `_S` line is for the game it is read for, and cheats under another disc's `_S` are counted
and left out). `_G` is the game's name and is not read. `_C0` starts a cheat that is off and
`_C1` one that is on; each `_L` line under it is one code line of two hexadecimal words. `//`
and `#` start a comment. To turn a cheat on or off, use the [Cheats panel](#the-cheats-panel),
or change its `_C0` or `_C1` (which decides while the panel has saved no choices for the game)
and start the game again. A `_C0` or `_C1` line with no name after it starts no cheat, as in PPSSPP: the log
notes it, and the `_L` lines after it stay with the cheat before it.

**While a cheat is on** the game's window shows a marker at its top left, `Cheats on: 2`, or
`Cheats on: 2 (1 refused)` when the file also turned on a cheat that cannot run. You cannot
hide the marker. It steps aside only while a game's own message or save list needs its room in a small
window. It is drawn on the window only, not into captures, recordings or the game's own frame.
The run's log says what the file held and names every refusal on lines that start `CHEATS:`.

**Not online.** A game whose cheats have been applied does not connect in Online play or Local play until you turn
cheats off and start it again. A message in the game says so.

**When they apply.** The cheats that are on are applied once per VBLANK, 59.94 times a second,
after that VBLANK's interrupt handlers and its pad sample. A button condition reads that sample,
which is the one the game reads next. The one exception is an Ace run with late pad sampling
(`pad=late`), which may refresh the sample after the VBLANK and before the game reads it: the
condition was then tested on the earlier state, one frame's difference.

PPSSPP applies a cheat file on a timer instead, every 77 ms of emulated time unless you change its
refresh interval, about 13 times a second. A code that sets a value behaves the same at either
rate. A code that changes a value every time it runs (the `0x3` add and subtract forms, a `0x7`
XOR) changes it about 4.6 times as often here as in PPSSPP at that default, so a cheat tuned to
PPSSPP's timer counts faster here. There is no setting for the rate.

A cheat applies whole on a VBLANK or not at all: when a pointer it follows leads outside user
memory or into the game's code on some VBLANK, what it had already written on that VBLANK is put
back and the cheat is held until the pointer is usable again. The log says so once for each
cause, and once when the cheat first applies again; a cheat that is held and released again and
again adds no more lines, and the end of the run gives how many VBLANKs each such cheat was held
and applied on.

**Where an address is.** A code names a PSP address: `aaaaaaa` in the table below is an offset
from `0x08800000`, and a game's own image starts at `0x08804000` on a PSP. For almost every game
the package's memory is laid out the same way and an address is used as written. A few title
profiles load the game's image at address 0 instead (a title manifest whose executable has
`"base": 0`; Hot Shots Tennis, `UCUS98701`, is the one in this repository). There the image is
somewhere else and so are the heap and the stacks, so:

- an address inside the game's image (the data and variables the executable itself holds) is
  moved with the image and the cheat works; a write into the image's code is refused there as
  everywhere;
- a cheat with an address anywhere else (memory the game allocates while it runs) is refused by
  name, because where that memory is in such a run is not known and a cheat is never applied to a
  guess;
- a pointer cheat whose pointer is still null (before the game has set it up) is held: null plus
  an offset is not an address the game set up, and offsets are not moved with the image, so in
  such a run it could land on the moved image's own bytes or on its heap. A PSP holds the same
  cheat only when the offset is below `0x08800000`, the start of user memory.

The log says so at the start, on a line that begins `CHEATS: this game's image is at`. If the game
starts another program (a launcher that loads the real game, for example), cheats stop from there
on, by name: the file was read for the first program's memory.

**Code forms that run.** `aaaaaaa` is an offset from `0x08800000`
([where an address is](#cheats-cwcheat-files), above). Comparisons are unsigned.

| First word, second word (and a following line) | What it does |
| --- | --- |
| `0x0aaaaaaa 0x000000vv` | writes 8 bits |
| `0x1aaaaaaa 0x0000vvvv` | writes 16 bits |
| `0x2aaaaaaa 0xvvvvvvvv` | writes 32 bits |
| `0x301000vv 0x0aaaaaaa`, `0x302000vv 0x0aaaaaaa` | adds to, or subtracts from, 8 bits |
| `0x3030vvvv 0x0aaaaaaa`, `0x3040vvvv 0x0aaaaaaa` | adds to, or subtracts from, 16 bits |
| `0x30500000 0x0aaaaaaa` then `0xvvvvvvvv 0x00000000` (`0x306`: subtract) | adds to, or subtracts from, 32 bits |
| `0x4aaaaaaa 0xnnnnssss` then `0xvvvvvvvv 0xiiiiiiii` | `nnnn` 32-bit writes, `ssss` * 4 bytes apart, the value growing by `iiiiiiii` each time |
| `0x8aaaaaaa 0xnnnnssss` then `0x000000vv 0xiiiiiiii` | the same in 8 bits, `ssss` bytes apart |
| `0x8aaaaaaa 0xnnnnssss` then `0x1000vvvv 0xiiiiiiii` | the same in 16 bits, `ssss` * 2 bytes apart |
| `0x5aaaaaaa 0xnnnnnnnn` then `0x0bbbbbbb 0x00000000` | copies `nnnnnnnn` bytes from `a` to `b` (the two may not overlap) |
| `0x6aaaaaaa 0xvvvvvvvv` then `0x000tnnnn 0xiiiiiiii` | through the pointer stored at `a`: writes `v` at pointer + `i` (`t` = 0, 1, 2 for 8, 16, 32 bits) or pointer - `i` (`t` = 3, 4, 5). `nnnn` - 1 more lines follow, each `0x2ooooooo` or `0x3ooooooo`: the pointer becomes the pointer stored at pointer + `o` or pointer - `o` |
| `0x7aaaaaaa 0x000t00vv` or `0x000tvvvv` | OR (`t` = 0, 1), AND (2, 3) or XOR (4, 5) on 8 or 16 bits |
| `0xDaaaaaaa 0x00c0vvvv` or `0x20c000vv` | runs the next line only if 16 or 8 bits at `a` are equal (`c` = 0), not equal (1), less (2) or greater (3) |
| `0xD00000nn 0x1bbbbbbb` | runs the next `nn` + 1 lines only while every button of the mask is held (`0x3bbbbbbb`: unless they all are) |
| `0xDaaaaaaa 0x4bbbbbbb` then `0xnnnnnnnn 0x0000000s` | runs the next `n` lines only if the values at `a` and `b` are equal (`0x5`: not equal, `0x6`: `a` less, `0x7`: `a` greater); `s` = 0, 1, 2 for 8, 16, 32 bits, the two orderings only in 8 and 16 bits |
| `0xE0nnvvvv 0xcaaaaaaa`, `0xE1nn00vv 0xcaaaaaaa` | runs the next `nn` lines only if 16 or 8 bits at `a` compare as `c` says |

**What is refused, and why.** A cheat with a line that cannot run exactly as written is refused
whole when the file is read: none of its lines is applied, the log names the cheat, the line and
the reason, and the marker counts it. Nothing is skipped silently and no cheat is half applied.
The other cheats in the file still run.

| Refused | Why |
| --- | --- |
| A line that is not `_L` and two hexadecimal words, or a cheat with no code line | it does not say what to do |
| Code types `0x9`, `0xA`, `0xB`, `0xC` and `0xF`, and `_M` and `_N` lines | not supported: `0xA` is PPSSPP's own additions, `0xB` a delay and `0xC` a code stopper; `0x9` and `0xF` have no meaning in the reference |
| A form above with digits set where it shows zeros, a value wider than the form holds, a count of 0 | the reference gives it no single meaning, so none is chosen |
| The `0x6` pointer lines `0x1ooooooo` (copy) and `0x9ooooooo` (several addresses), and a `0x6` with a base offset | not supported |
| A condition that guards no line, runs past the end of its cheat or ends inside a two-line code | half a code would run |
| An address outside user memory, or a span that leaves it | The player checks `[0x08800000, 0x0C000000)`. The runtime extends this to `[0x08800000, 0x0CC00000)` for a 76 MiB package. |
| In a game whose image is loaded at address 0: an address outside the game's image | where that memory is in such a run is not known ([where an address is](#cheats-cwcheat-files)) |
| A cheat that could write more than 1 MiB in one VBLANK | it cannot be put back if it has to be held |
| A cheat that does not fit what the file's cheats may do in one VBLANK together: 16,384 writes, 1 MiB written and 16,384 codes, handed out in file order | the cheats run between two frames of the game, so their time is the game's; a file that asked for more used to stall the game without a word. Turn another cheat off to use the refused one |
| Code lines past the 262,144 the reader keeps for one disc; cheats past the first 4,096 for one disc are not read and are counted | a file cannot make the game start with gigabytes of cheat records (the bound is about 20 MiB at the peak of reading a file and about 17 MiB after it, beside the file's own text; a file over 64 MiB is refused whole) |
| A write that lands in the game's code (a "code write") | a recompiled game runs the code translated when its package was built and does not read its code from memory again, so the write could not change what the game does |

Instruction changes need a separate build. See [Private code patches](TITLE_CODEGEN_PLAN.md#private-code-patches).
The pause menu changes data writes only.

**Runs that refuse every cheat**, each with a `CHEATS:` line saying so:

- a run that records or replays (`SR_RECORD`, `SR_REPLAY`), because a recording has to replay
  without a cheat file;
- a developer-only acceptance checkpoint (`SR_HEADLESS_ACCEPT_PRESENTED_FRAMES`), which is evidence of the game
  as it is. The player's `--headless-accept-presented-frames` starts its game without cheats, the
  launcher refuses to start one with them, and a runtime started by hand refuses them itself;
- a run in the GDI window (`SR_VIDEO=gdi`, or when Vulkan does not start), because that window
  cannot show the marker; and a run whose window stops drawing the marker later, from the next
  VBLANK on;
- a run with no game image placed by the host loader, and the rest of a run whose game started
  another program;
- a run whose game image is in user memory but not at `0x08804000` (the display-smoke fixture's
  `0x08810000`, for one): a PSP loads a relocatable image at `0x08804000`, so a cheat written for
  it would land the distance off, and such a run cannot tell a moved image from one linked where
  it is.

A package carries the runtime it was built with. One built before cheats existed would ignore the
switch without a word, so the launcher does not start it with cheats on: it says that the package
was built before cheats existed, and to rebuild the package or turn cheats off.

RetroAchievements runs in Casual Mode only here, and it is off for a game started with cheats on: no
achievement set is loaded and nothing is earned. The game's page and Settings > Online and developer
say so.

The start of a run names at most 32 refused cheats one by one and counts the rest on one line.

The meaning of each code form is PPSSPP's: the reader and applier are translated from its CWCheat
engine, the public reference for the format (lineage in
[`src/core/PROVENANCE.md`](../src/core/PROVENANCE.md)). It is PPSSPP-derived, not measured on a
PSP, and the log says so once per run, at the first VBLANK that applies a cheat.

### Mods: your own files in place of the disc's

A mod or a fan translation can replace a game's data files without a change to the disc image
([#6047](https://github.com/Jstar269/nakagawa-recomp/issues/6047)). This is Experimental, and the launcher has no list of
mods yet: two environment variables, set before the launcher or the game starts, turn mods on. With `SR_MODS` unset
or empty, nothing here runs and the disc is read as before.

- `SR_MODS_DIR` is the folder that holds the game's mods.
- `SR_MODS` names the mods that are on, by folder name, with `/` between them and the uppermost first:
  `Better text/New music`.

**What a mod looks like.** A mod is a folder that holds files under the same paths as on the disc:

```text
<SR_MODS_DIR>/Better text/PSP_GAME/USRDIR/text/menu.bin
<SR_MODS_DIR>/Better text/README.txt                      (not looked at)
```

Upper and lower case do not count. What lies beside `PSP_GAME` in the mod's folder is left alone, and so are files whose
name starts with a dot, `Thumbs.db` and `desktop.ini`. A file may be shorter or longer than the disc's. When two mods hold
the same file, the upper one's is used, and the log says so.

**Never share a game's own files.** A mod you pass on must hold only what its author made. The game's files belong to its
publisher, a changed copy of one included, and this project neither hosts nor links them.

**A mod is used whole or left out whole**, with the reason in the log on a line that starts `DISC_MODS:` and, in the
game's window, in a message. The game starts either way. A mod is left out when one of its files

- is not on this disc, or can't be read;
- is a link, or has a name that no disc file can have;
- replaces a program (`PSP_GAME/SYSDIR`, a PRX or another ELF file) or `PARAM.SFO`: Nakagawa has translated the game's
  programs already, so a changed one would not run;
- is protected (PGD) while the disc's is not, or the other way round;
- is also rewritten by an enhancement package that is on, such as the game's 60 FPS one;
- is 2 GiB or larger, or replaces a file the disc keeps in several pieces, under two names, or, for an `.xb` archive, that
  the runtime reads from the game's unpacked data (`SR_DATAROOT`).

**What the game sees** is a rebuilt disc. A file that fits in the sectors of the disc's file keeps its place, with
zeros after its last byte. A longer one gets new sectors after the end of the disc. The folders on the disc name the new
sizes and places, so a path, a folder's list, a sector name (`sce_lbn`) and the raw UMD device all give the same bytes.
One case can't work: a game that keeps sector numbers of its own, in its program or in a file, does not find a file that
moved. It goes on reading the disc's file there, and the log says so once for that file. Keep such a file no longer than
the disc's sectors for it.

**Leave the folder alone while the game runs.** A file that is changed or removed then fails its reads, and a message
names the mod. The game never gets the disc's bytes in its place, because it may have read a part of the file already.
A change is seen by the file's size and its time of change. A program that writes into the file and sets both back as
they were is not noticed, and the game then reads the new bytes.

**Some starts run without mods**, and the log and a message say why: Online play and Local play, because there everyone
plays the original game; recordings, replays and save states, because they have to work without a folder beside them; and
acceptance runs. A game started with `SR_MODS` set earns no
[achievements](ONLINE_FEATURES.md), as with cheats.

### Public synthetic verification routes

These routes verify the toolchain and the pipeline without any proprietary game
input. Run them from a shell whose `PATH` includes the MSYS2 UCRT64 tools: a
UCRT64 terminal, or PowerShell after `$env:Path = "C:\msys64\ucrt64\bin;$env:Path"`.

```powershell
.\tools\nk_manager.ps1 -Action Test            # selftest gate (make selftest)
mingw32-make player                      # build/nakagawa_player.exe, the native player
mingw32-make production-smoke            # complete two-phase pipeline smoke test
mingw32-make platform-ladder             # relocations, scheduler, scalar FPU, filesystem
mingw32-make cosim-selftest              # differential AOT vs. interpreter cosimulation
mingw32-make showcase showcase-smoke     # build the showcase demos (WSL 2 + PSPDEV on Windows), then run both headlessly
```

- The **differential cosimulation harness** verifies semantic parity between
  AOT-generated code and the fail-closed interpreter floor.
- The **platform ladder** exercises relocations, scheduler threading, scalar FPU,
  and filesystem semantics across synthetic workloads.
- The **production and display smoke fixtures** (`mingw32-make production-smoke`,
  `mingw32-make display-smoke`) test the complete two-phase build pipeline and
  display bring-up without proprietary inputs; `mingw32-make display-smoke-player`
  also launches the fixture through the native player.
- The **source-owned showcase demos** are project-authored PSP programs that
  traverse the whole pipeline into validated packages the player discovers on
  its own ([`SHOWCASE.md`](SHOWCASE.md)).

What hosted CI runs, and what each check proves, is defined in [`CI.md`](CI.md);
the pipeline itself is described in [`ARCHITECTURE.md`](ARCHITECTURE.md).

### Player BUILD GAME prerequisites

**Set up** in the native player re-runs this toolchain from inside the app, so
it needs all of the following:

- `tools/nk_cli.py` reachable. The player searches, in order: the `NK_INSTALL_ROOT`
  environment variable (a folder containing `tools/`), `<player exe>/tools`,
  `<player exe>/../tools`, `<player exe>/../source/tools` (the v0.0.1 release
  layout). The working directory is never searched, so a `tools/nk_cli.py` in the
  folder the player starts from is never run. A player built in a checkout's
  `build/` finds it automatically.
- `python`, `gcc`, and `mingw32-make` from either the current environment or the
  player's per-user downloaded build tools. The player changes `PATH` only for
  the build child; it never edits system `PATH` or the registry. A relative `PATH`
  entry is skipped, because it names a folder under the one the player started from.
- On a Windows release install (the player in `bin/` with `source/` beside it, from the
  ZIP or the installer), BUILD GAME and **Report a problem** run only the release's
  own Python, from `prereqs/` or from the folder the ZIP's tools are unpacked into (below),
  or the one the player downloaded into its data folder. They
  never start a Python named by `PYTHON`, found in `C:\msys64` or found on `PATH`, not
  even to check its version ([#3749](https://github.com/Jstar269/nakagawa-recomp/issues/3749)).
  Without one of their own, BUILD GAME offers the download and **Report a problem**
  says that Python isn't available. A source checkout keeps the full search.
- PowerShell for the asset-copy step, which uses `powershell.exe` (5.1) through
  `POWERSHELL` in the `Makefile`. Windows' own `tar.exe` (in `System32`) unpacks the
  downloaded Python archive, so nothing needs installing for either.

A release folder can carry the pinned prerequisites itself, in `prereqs/` beside `bin/` and
`source/` ([#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285)). BUILD GAME
then uses that folder ahead of `PATH` and the per-user download, so it shows no consent card
and opens no network connection. Before each build the player checks the folder against
`source/assets/prereq_manifest.json`: `prereqs/installed.json` must record exactly the pinned
artifacts with their pinned version, size and SHA-256, and every file listed in
`prereqs/bundle-inventory.txt` (one `<sha256> <size> <path>` line per file) must exist with
its recorded size. A folder that fails the check is refused with
`PREREQUISITE_BUNDLE_INVALID`, naming the first missing or changed file, and nothing is
downloaded in its place: extract the release zip again into a short folder path. The player
does not hash the bundled files, about 730 files and 130 MB, so a build starts at once;
packaging verifies them. **Settings → Third-party notices** then lists the
bundled components; **Open license texts** opens `prereqs/notices`. **Remove build tools** never
touches `prereqs/`.

The Windows ZIP holds the build tools and the source tree packed, so that unpacking the download
takes seconds ([#4266](https://github.com/Jstar269/nakagawa-recomp/issues/4266)): `prereqs/build-tools.zip`
and `source.zip`, with `prereqs/unpack-list.txt` naming every file of the two folders with its size and
SHA-256. The library and the demos work at once. The first BUILD GAME on a game's page, `--prepare` or
**Report a problem** unpacks both archives to `tools\<name>\` in the data folder (`bin\data\tools\` in a
portable copy), shows **Unpacking the build tools** with a progress bar and **Cancel**, and then goes on by
itself. A build that the setup wizard or the build queue starts unpacks them behind the page you have open.
`<name>` is the start of the list's own SHA-256.

- The folder gets its name only when every file in it matches the list and is on the disk. A
  **Cancel**, a full disk, a crash or a power cut leaves nothing a build would use, and the next try
  starts over. With too little free space the player says so before it writes anything.
  If the drive is full, **Report a problem** opens with **Copy details** instead of a ZIP. The next
  build still unpacks and checks the tools.
- The ZIP's own folder is only read, so it can be read-only. A file there that differs from the list
  is refused with `PREREQUISITE_BUNDLE_INVALID`.
- A second window waits for the first one's unpacking and uses its result.
- After an update the first build unpacks the new release's tools. The old folder is deleted once the
  new one is checked, or before the unpacking when the drive has no room for both. It stays while a
  build runs.
- The tools take about 270 MB there. **Remove build tools** deletes them; the next build unpacks them
  again.

The installer, the Linux archive and a source checkout hold their folders unpacked and use them in
place.

When a pinned Windows prerequisite is missing, BUILD GAME opens one consent
card showing each component's name, version, source host, download size, and
licence, plus the total. Nothing is downloaded until **DOWNLOAD** is selected;
the answer applies only to that build. If CPython is missing, the native player
first downloads the pinned embeddable archive and checks its HTTPS host, exact
size, and SHA-256 before extracting it. The verified runtime then runs the
Python fetcher for the remaining packages. A progress card shows the current
component and received/total bytes. **Cancel** stops this request and returns to the library when the
installer stops. The installer cleans up an unfinished download or extraction, but verified archives and tools
already installed can remain. A later build asks again if it needs tools and can reuse verified downloads.
A successful install resumes the requested build. **Rebuild all** continues in the background instead of
opening the standalone build screen. Setup shows the tools question and start errors for its own game.
If another queued build would open a start-error card while setup is
open, the queue pauses, setup stays on screen, and the error appears when you return to the library. Named error
cards explain offline, redirect, size, hash, and disk errors and offer a retry.

The pinned candidate download set is recorded in
[`assets/prereq_manifest.json`](../assets/prereq_manifest.json): CPython 3.15.3
and 34 MSYS2 UCRT64 packages (GCC/binutils, make, SDL3 and `SDL3_ttf` with the
readable-font runtime closure — FreeType, HarfBuzz, Graphite2, libpng, bzip2,
Brotli, GLib, and PCRE2 — Vulkan headers/loader, and their runtime dependencies),
totaling 117,557,862 bytes. Package hashes and
sizes come from the signed MSYS2 repository database; the Python hash is from
python.org's release page. The manifest's `source_snapshot_date` identifies the signed UCRT64
database snapshot used for the MSYS2 packages. It includes the required package dependencies,
including libffi for GLib and wineditline for PCRE2. A later individual re-pin records its own
`sha256_source.retrieved_utc`. The locked developer-tool pins carry their own retrieval
date in `assets/pypi_tool_metadata_*.json`. `tools/requirements-lock.txt` contains developer and
build-generation tools; the consumer `build-package` path needs no third-party
Python packages, and `glslc` is only used by opt-in shader regeneration.

Each artifact also names its corresponding source in the manifest's `sources` list: the MSYS2
source package (`*.src.tar.zst`) of its pkgbase at the same version, or the CPython source
release, pinned by URL, size and SHA-256 ([#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285)).
The CPython entry also names the exact Windows build inputs for the libraries in its runtime
(`bundled_sources`), and `source_notices` copies licence files out of the pinned sources for the
packages whose binaries carry none. The player never downloads them. A release publishes them as one archive next to its zip, and
the zip's bundled build tools leave out what no game build uses, such as the C++ compiler and the
GFDL-licensed manuals in `share/doc`, `share/info` and `share/man`, while keeping every licence file; the policy is in
[`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md#bundled-prerequisite-licensing-policy).

Archives are unpacked only after their hash matches, and every member must be a
plain relative name a Windows folder stores as written. A backslash stops the
install with `MANIFEST_INVALID`; an absolute path, a `..` part, a colon (a
drive-relative `a/D:x.dll` or a data stream), a character Windows refuses
(`<>"|?*` or a control character), a trailing dot or space, or a device name
such as `NUL` or `COM1.txt` stops it with `ARCHIVE_PATH_REJECTED`. A tar link
whose target has one of those parts stops it with `ARCHIVE_LINK_REJECTED`, and
so does a link that points at itself, inside itself, its own folder or a folder
above it (also through other links of the archive, checked before each link is
made and again by following every link once all are made), a hard link to a
folder, and a link with another member's name or with a member inside it (also
where the path already exists, as a Windows 8.3 alias can make it). A device or FIFO stops it with `ARCHIVE_SPECIAL_FILE_REJECTED`. Nothing is
kept from a refused archive.

Downloaded tools, verified archives and extracted licence texts live under the active Nakagawa data folder
in `prerequisites/`. **Settings > Third-party notices** lists components, versions and licences;
**Open license texts** opens the notice folder when tools are listed. To remove downloaded tools, open
**Settings > Build tools and cache > Remove build tools**, then choose **Remove tools** on the confirmation
card. If a download or install is running, wait for it to finish or cancel it first. If a package is building,
wait for the build to finish. Removal does not touch bundled tools, the library, disc images, saves or built
packages. You don't need to rebuild just because you removed the tools: a package that is still usable can be
played, and a later build asks for tools if it needs them. Every pinned entry carries a resolved
SPDX licence expression ([#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285)): the
public-domain tzdata and windows-default-manifest packages use `LicenseRef-` identifiers, and
their `notice_location` names the notice. `test_every_pinned_license_is_a_resolved_spdx_expression`
in `tools/test_prereq_fetcher.py` refuses `NOASSERTION`; the consent card would still mark such an
entry as under review.

This automatic prerequisite flow currently targets Windows x64 with the
UCRT64 package set. Linux prerequisite installation is not supported
([#306](https://github.com/Jstar269/nakagawa-recomp/issues/306)); the wider
distribution and update contract remains tracked by [#324](https://github.com/Jstar269/nakagawa-recomp/issues/324).

### Network use

Nakagawa works offline. The player and the runtime make no network connection unless you
agree to one, and ordinary single-player play reaches no host. Every connection the player or
runtime can make is listed below, and each is opt-in and off by default. **Go offline** (Settings > Online and
developer) stops all of them at once and keeps your choices ([details](ONLINE_FEATURES.md#go-offline)).

| What | Host | When | Controlled by |
| --- | --- | --- | --- |
| Build-tool download | `www.python.org`, `repo.msys2.org` (HTTPS) | Only after you select **DOWNLOAD** on the BUILD GAME consent card, which BUILD FOR ANDROID opens too when the tools are missing | That consent card, per build |
| Check for updates | `api.github.com` (HTTPS) | When you select **CHECK FOR UPDATES** (Settings > Updates), or once at start if you turn on **Check at start** (off by default), or when you start a game with Online play on after its [newest card allows the check](ONLINE_FEATURES.md#update-check), at most once an hour while Nakagawa is open. **Yes** to "Tell me when a newer version is out?" turns it on and checks right away. No answer leaves it off. | That button, that switch, that question, and the Online play card, which names the check |
| Update download | `github.com`, which redirects to `release-assets.githubusercontent.com` (HTTPS) | Only after a check finds a newer version and you select **DOWNLOAD** | That button, per download |
| RetroAchievements | `retroachievements.org`, and `media.retroachievements.org` for badge pictures (HTTPS) | Only after you enable **Achievements** in Settings > Online and developer options and accept the consent screen; sign-in, achievement-set, session, unlock and Rich Presence requests follow while it is enabled, and the badge pictures of a loaded set while you are signed in | The Achievements switch and its consent screen |
| Download cover art | `thumbnails.libretro.com` (HTTPS) | When **Download cover art** is on (Settings > Online and developer, off by default), up to four requests per game in Redump's list. Nakagawa retries after a day for missing covers and after a week for covers found under another name. | That switch, and **Refresh cover art** (Settings > Build tools and cache), which asks for nothing while the switch is off |
| Steam artwork | `www.steamgriddb.com` for the search and the lists, `cdn2.steamgriddb.com` for a picture (HTTPS) | Only while **Get Steam artwork from SteamGridDB** is on with your own API key, and then one request for each press on the **Find artwork** page of **Add to Steam**: **Search**, a game, a picture | **Settings > Online and developer > Get Steam artwork from SteamGridDB**, off by default |
| Show news | `raw.githubusercontent.com` (HTTPS) | The first time you open About after turning **Show news** on or starting with it on, and when you select **Refresh** in the News card | **Settings > Online and developer > Show news**, off by default |
| Online play (ad hoc relay, Experimental) | The shipped servers `socom.cc`, `relay.arenaanywhere.site`, `relay-usa.arenaanywhere.site`, `relay-sa.arenaanywhere.site` and `relay-asia.arenaanywhere.site`, a relay server you pick from PPSSPP's list (any host it names), or a server you enter yourself (`27312` lobby, `27313` data, plain TCP) | Only after you select **TURN ON** on the Online play card, which names that exact server, and only while a game that starts PSP ad hoc networking runs | The Online play card; **Settings > Online and developer > Online play (Experimental)** (`online_play` in `settings.json`, off by default) turns it off and ends the connection |
| Online play server list | `metadata.ppsspp.org` (HTTPS) | Only while Online play is on, when you open the server picker or select **Refresh list** in it | **TURN ON** on the current Online play card. Turning it off discards any list still downloading. |
| Online player count | The selected server's public status address, HTTPS only, where the player ships one: `www.socom.cc`, `po.mgn.pub`, `adhoc.eahub.eu`, `relay-sa.arenaanywhere.site`, `relay.arenaanywhere.site`, `relay-asia.arenaanywhere.site`, `adhoc.gamesnexus.ovh`, `adhoc.cvn-play.top`, `cat.wjg.jp`, `status-brazil-01.sprawl-relay.link`, `pspbrasil.duckdns.org` or `132.226.189.224` | Only after **TURN ON** on the [newest Online play card](ONLINE_FEATURES.md#update-check), while Online play is on and the library or a game's page is open, at most once every 5 minutes, and 10 minutes after a failed answer | The Online play card, which says so; turning Online play off stops it |
| Find or show rooms (Experimental) | Your home network only. **Find rooms** asks all devices on it for rooms (UDP 27314). **Show room** answers with your device's address, the port, the game and your nickname (UDP 27315). Other devices see the address of the device that asks. | Only after you press one of these buttons. A search lasts ten seconds, and only a device that is hosting can answer. | Leave the page or choose **Go offline**. Nakagawa saves neither choice. |
| Local play (home network, Experimental) | No internet host. Hosting: this device listens on the one home-network address you chose (`27312` lobby, `27313` data, plain TCP) and accepts only devices on that address's subnet. Joining: the hosting device's address you typed or picked, same ports | Only after you select **TURN ON** on the Local play card, which names that exact address and role, and only while a game that starts PSP ad hoc networking runs; a hosting game listens from its ad hoc start to its end | The Local play card; the **Local play** switch on **Settings > Online and developer** (`local_play` in `settings.json`, off by default) turns it off and ends the running game's room |
| Check online features (Experimental) | No host of its own: for each feature that is on, the host that feature already uses in this table | Only when you select **CHECK NOW** on **Check online features** (Settings > Online and developer); a feature that is off is not contacted | That button, per check, and each feature's own switch |
| Download cheat database | `raw.githubusercontent.com` (HTTPS) | Only when you select **DOWNLOAD** on **Cheat database** (Settings > Online and developer): one request for the project's list of sources, then, after you confirm the source it names, one for that database | That button and its confirmation, per download |

**Check online features** (Settings > Online and developer, Experimental) shows whether the features you turned
on can connect. For each feature that is on, **CHECK NOW** sends a small request of the kind the feature sends itself
and with its client name, and drops the answer: nothing is installed and no setting changes
([what each one sends](ONLINE_FEATURES.md#check-online-features)).

**RetroAchievements** is off by default. Its consent card, a launcher page, names `retroachievements.org` and
`media.retroachievements.org` and the data sent:
your RetroAchievements user name and API token, the game hash, achievement unlocks and Rich Presence text,
which a running game sends every two minutes. Leaderboard entries are not sent. Every request goes to
`https://retroachievements.org/dorequest.php`, except the achievement badge pictures: while you are
signed in, the player asks `https://media.retroachievements.org/Badge/<badge>.png` (`<badge>_lock.png`
for a locked achievement) for each badge of the loaded set, one at a time and each at most once while
its game's page lists it, with a plain GET that carries only the user agent below: no user name, token, cookie or
console ID. A picture that does not come, is larger than 64 KB or 128 x 128 pixels, or is not a PNG is
not shown; the game's page and the in-game notice draw their own icon instead. Fetched pictures are kept
in the `achievements-badges` folder under the player data folder (at most 2,048 files). **Sign out**
deletes that folder; turning **Achievements** off fetches nothing more and leaves it until the next
**Sign out**, and you can delete it yourself at any time. The pictures are RetroAchievements' public
artwork and hold no user data; a token replaced outside the player leaves them until the next
**Sign out**. No other host is contacted. During sign-in, your user name and password are sent once to obtain the token; the
password is not saved. The token is kept in Windows Credential Manager. Other platforms without that
credential store refuse sign-in. Nakagawa identifies a game by hashing the raw `PSP_GAME/PARAM.SFO` and
`PSP_GAME/SYSDIR/EBOOT.BIN` bytes from your readable disc image, in that order; it does not decrypt them for
this check. Game files, saves and guest memory stay on this device. Offline unlocks wait in an owner-only file
under the player data folder until they can be submitted. The file names its account by a tag (a hash of
the account name, not the name), and only that account's session sends its unlocks: **Sign out** discards
the unlocks still waiting, after asking you first, and unlocks another account left are discarded and reported, never sent for
the account now signed in. A queue file that cannot be read is kept beside itself as
`unlock-queue.bin.unreadable`, never written over. An unlock the server refuses leaves the file and is
reported on the **RetroAchievements** account line. When the sign-in at start cannot reach the server, the stored token is
tried again by itself (after 30 seconds, then at doubling waits up to ten minutes); no password is asked. The feature offers only Casual Mode, the mode RetroAchievements formerly called Softcore:
Hardcore is not available, and a request that would claim it is refused before it is sent. Achievements
are off for a game started with cheats on or with a package that changes its speed (60 FPS game logic);
the game's page says why. Turning the switch off sends nothing more: a request waiting its turn is dropped, and only one already on its way finishes.
Its requests identify themselves in the form RetroAchievements documents:
`NakagawaRecomp/<version> (<operating system and version>) rcheevos/<version>`, such as
`NakagawaRecomp/0.1.0 (Windows 10.0.26100) rcheevos/12.5`. No telemetry is sent.
To turn it on, open **Settings > Online and developer**, switch on **Achievements**, read the consent card and
choose **Agree and turn on**. The launcher's sign-in page opens: choose **Username** and **Password** (each opens the
on-screen keyboard, which a keyboard, mouse or controller can use; the password shows as stars), then **Sign in**.
RetroAchievements offers no sign-in web page or OAuth for other apps (rcheevos signs in only with a password or a token
it issued), so the password is entered in the launcher, as in other emulators. The game's page lists the core
achievements after the set loads.

A release folder that carries a verified `prereqs/` tree never makes the build-tool
download ([#1285](https://github.com/Jstar269/nakagawa-recomp/issues/1285)).

**Online play** (Experimental; Settings > Online and developer > Online play (Experimental), off by default)
carries PSP local wireless ad hoc
multiplayer over the internet through an aemu_postoffice / PPSSPP community relay server
(`src/core/nk_adhoc_relay_client.c`, runtime opt-in `SR_ADHOC_ENABLED` and `SR_ADHOC_SERVER`).
The Online play card is the only way to turn it on: choosing the switch, the first **Play online** on
a game's page, or picking a different server, opens the card, which names that exact server and lists what is sent, with **TURN ON**,
**NOT NOW** and **CHANGE SERVER**. Nothing connects until you select **TURN ON** for that server.
For an existing Online play yes, the [card shown at a game's start and its answers](ONLINE_FEATURES.md#update-check)
follow that section's rule.
Its two connections are **unencrypted plain TCP** with no sign-in: lobby port `27312` and data
relay port `27313` by default, so anyone on the network path or operating the server can read the
traffic. Only the ID of the game you start, the console nickname (your **Nickname** setting, or
the one a game saved in its place, as a PSP game can) with Nakagawa's mark, the random console ID (a MAC address
Nakagawa made, never the PC's), the name of the ad hoc group (room) the game makes or joins, the game's
**build ID** (the room tag: which Nakagawa source built the game's package) and
the game's PDP/PTP packets are sent (`ONLINE_FEATURES.md` details the exact protocol); no game
files, saves, guest memory, host paths, or PC identifiers are sent. The mark is two spaces after the
name, the same for every player ([#5842](https://github.com/Jstar269/nakagawa-recomp/issues/5842)). It lets
Nakagawa players be counted in the servers' public status lists, holds no ID and says nothing else. A
name longer than 30 bytes goes without it, and Local play never sends it. If you turned Online play on
in a version whose card did not name the mark and the player count, it reads as off until you select **TURN ON** again.
The build ID is the same for everyone whose game one version of Nakagawa built. The server gets it with the login and
hands it to the others in the room. Players who send one see each other only if it's the same. If you turned Online play
on with v0.1.0, whose card did not name it, Online play stays on and the build ID is not sent until you select
**TURN ON** on the new card ([when it appears](ONLINE_FEATURES.md#update-check)). The switch **Play with PSP and PPSSPP players**, on by default, turned off leaves only
players with the same build ID ([the rule, and the servers that cannot carry it](ONLINE_FEATURES.md#same-game-in-a-room)).
**New console ID** replaces that random ID. The advanced **Port offset** (default `10000`, the value PPSSPP uses) shifts the
game's ports on the relay; players who want to play together need the same value. Turning Online
play off ends every connection of a running game within a moment (the lobby and each of the
game's data streams, even after the lobby was lost), and the game opens no new one until it is
started again. A game with 60 FPS game logic or cheats on does not connect, in Online play or Local play: online,
everyone plays the original game ([`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#online-play)). The check runs on your
own device, so it cannot stop a person who changes the program. Custom server entries stay local in `settings.json`. Starting a game with Online play on also asks
GitHub whether a newer version is out, when its newest card allows the check, the same request as **Check for updates**
([when, and what you see](ONLINE_FEATURES.md#update-check)). When Online play and Local play are
both off, games open no host sockets and strictly-online ad hoc imports stay fail-closed.

The card, the turn-off and the masking of inherited values are the player's. It always sets
`SR_ADHOC_ENABLED`, `SR_ADHOC_NAME_MARK`, `SR_ADHOC_SERVER`, `SR_ADHOC_PORT_OFFSET`, `SR_ADHOC_OFF_FILE`,
`SR_ADHOC_BUILD`, `SR_ADHOC_ROOM_TAG` and
`SR_ADHOC_CROSS_PLAY` for the game it starts (`src/core/nk_launch.c`), off unless Online play or Local play is on, so an inherited value
never turns either on. A developer who runs a game executable directly with `SR_ADHOC_ENABLED=1` and
`SR_ADHOC_SERVER` set connects to that server without the card, and without a turn-off file
(`SR_ADHOC_OFF_FILE`) nothing but closing the game ends the connection.

The server picker shows the shipped servers and your own server's row. While Online play is on it
also shows PPSSPP's public list of ad hoc servers, downloaded over HTTPS from `metadata.ppsspp.org`
when you first open the picker or select **Refresh list** (`src/player/adhoc_servers.c`, user agent
`NakagawaRecomp/OnlinePlay`), and never while Online play is off. A version with no secure web
connection uses the shipped list. Its card still names the download host. If you answered an older
card, Nakagawa asks again. Until you choose **TURN ON** on the new card, only the shipped list is used.
The download is capped at 64 KiB and 64 servers, read as untrusted input, and kept for that session
only; an answer from another host is refused, and the list's icon, web, status and Discord links
are never fetched. The download runs on its own thread and cannot be cancelled: if you turn Online
play off while it runs, it finishes and its list is thrown away. Only relay servers this player can
talk to (`data_mode` `AemuPostoffice`, a reading of PPSSPP's code that is PPSSPP-derived, not
PSP-measured) are offered. If a refresh fails, the picker says why and keeps the last list
downloaded this session. Until a download succeeds, it offers the marked copy shipped with the player, the relay
entries of PPSSPP's list at revision `3bc60270`: `socom.cc`, `psp.mgn.pub`, `eahub.eu`,
`psi-hate.com`, `jpa36a7.glddns.com`, `relay-sa.arenaanywhere.site`, `relay.arenaanywhere.site`,
`relay-usa.arenaanywhere.site`, `relay-asia.arenaanywhere.site`, `sayaakanlawan.my.id`,
`adhoc.gamesnexus.ovh`, `cvn-play.top`, `ntarena.duckdns.org`, `38.54.80.95`, `cat.wjg.jp`,
`brazil-01.sprawl-relay.link`, `pspbrasil.duckdns.org`, `jeddah-relay.ddns.net`, `140.245.237.12`,
`185.183.157.234`, `psp.andexplaystream.online` and `132.226.189.224`. The downloaded list may name
any host (a maintainer decision of 2026-11-20 on #1139), so these are only its shipped copy. No entry
ever connects by itself: a server from either list is reached only after you pick it and select
**TURN ON** on the card that names it.

**Online player count** ([#5842](https://github.com/Jstar269/nakagawa-recomp/issues/5842)): after **TURN ON** on the [newest card](ONLINE_FEATURES.md#update-check), while Online play
is on, the library page says how many people are playing on the selected server, and a game's page how many of
them play that game. The numbers are the server's own: its public status file counts everyone on it, on a PSP,
PPSSPP or anything else. The request is one plain GET with the user agent `NakagawaRecomp/OnlinePlay` and no
ID, nickname or game; the server sees your IP address, as any web host does. No other server is asked.
A server is asked at most once every 5 minutes, and not for 10 minutes after an answer that failed; none is
asked while a game runs or the window is out of sight, and starting a game ends a request on its way.
An answer that takes over 8 seconds, is over 512 KiB, comes from another host or is not one of the two known forms is refused whole. The files hold players' names:
the reader passes over them, only counting those with Nakagawa's mark, and they are never shown, logged or saved.
From 10 on, the library page also shows how many play on Nakagawa. A server with no HTTPS status address
shipped with the player has no count.

**Local play** (Experimental; the **Local play** switch on Settings > Online and developer, under
Online play, off by default; [#4085](https://github.com/Jstar269/nakagawa-recomp/issues/4085)) plays the
same ad hoc multiplayer between devices on one home network, with no server on the internet. One
device hosts the room: its game serves the lobby and data relay (`src/core/nk_adhoc_lan_host.c`) on
the one address its card names, and its own game joins it there. The others choose **Join another
device** and type the address, or use **Find rooms** and pick one. Either way, check the address
before you choose **TURN ON**. To let others find you, start hosting in the game, then open
**Settings > Online and developer > Room details** and choose **Show room**. Keep that page open.
These messages go over your home network [without encryption](ONLINE_FEATURES.md#local-play).
The card is the only way to turn Local play on. It names the
exact address and role (host, with the subnet it accepts, or join), what the other players'
devices receive (the same items Online play sends a server), and that the traffic is unencrypted
plain TCP on ports `27312` and `27313`, so devices on the network can read it and any program that
speaks this protocol can join the room. **Host here** names this device's next private or link-local
IPv4 address. The game listens on that address only, never on
every interface, and only while the hosting game's ad hoc session runs; it accepts only loopback and
private or link-local devices inside that address's subnet, at most 16 players, with bounded
buffers, rates and timeouts, and it never opens an outbound connection. A player who
pauses stays in the room; on Android, a game that is in the background for more than 15 seconds
leaves it. While the hosting game is paused, or in the background on Android, the room waits with its
ports open, since the host's clock advances only while its game runs; a game that asks for the room
meanwhile gets no answer, and its request ends after five seconds as one nobody answered. Local play and
Online play are never on together: turning either on turns the other off. Turning Local play off ends a running game's
room the same way as Online play's turn-off, through a file the launcher writes; if that file can't be
written, the switch says that the running game keeps its room, or can use Local play, until it closes.
The launcher exports `SR_LOCAL_PLAY_HOST` (the hosting address
and prefix) beside `SR_ADHOC_ENABLED` and `SR_ADHOC_SERVER`, empty unless this launch
hosts, so an inherited value never makes a game listen. The build ID, its
rule and the switch are Online play's: the hosting device and everyone in the room get it, and the host also keeps
players of different builds apart. If you turned Local play on with v0.1.0, it stays on without the build ID until you
select **TURN ON** on its new card. `network_mode` stays `"offline"`;
Local play has its own `settings.json` keys (`local_play`, `local_play_address`, `local_play_consent`,
`local_play_consent_card`).

The disc check needs no connection either: Redump's PSP list ships beside the player
(`assets/redump/`), and a newer list is one you download yourself and import
([Disc check](COMPATIBILITY.md#updating-the-disc-list)).

**Cheats** (Settings > Online and developer options, off by default) make no network connection
either: the runtime reads only files in the user data folder ([Cheats](#cheats-cwcheat-files)).
**Download cheat database** sends two anonymous GET requests, plus one for each redirect it
follows. They name themselves `NakagawaRecomp/CheatDatabase` and carry no ID, setting, path or anything about your games:
`https://raw.githubusercontent.com/Jstar269/nakagawa-recomp/main/assets/cheat_db_sources.json`,
then the pinned file the list names (today
`https://raw.githubusercontent.com/Saramagrean/CWCheat-Database-Plus-/<commit>/cheat.db`, about
9 MB). GitHub, which runs that host, sees your IP address as any web host does. A redirect to a
full `https://` address on that host is followed, at most five times for each request; any other
redirect is refused. Nothing is uploaded, and nothing repeats on its own. **CHECK NOW** on **Check online
features** asks for the same list and the start of the file only while **Cheats** is on and the database you have came
from **DOWNLOAD**.

**Get Steam artwork from SteamGridDB** (Settings > Online and developer, off by default;
[#2810](https://github.com/Jstar269/nakagawa-recomp/issues/2810)) lets **Find artwork**, on a game's **Add to
Steam** page, look for pictures on SteamGridDB. Its settings page names both hosts and what each receives, and
asks for your own SteamGridDB API key; the project ships none. Three kinds of request exist, each from one press
and each named `NakagawaRecomp/SteamArtwork`:

- **Search** asks `https://www.steamgriddb.com/api/v2/search/autocomplete/` for the text shown on the page: the
  game's title, its disc ID or what you typed instead.
- Choosing a game asks the same host for that game's pictures of one kind (cover, wide cover, background, logo or
  icon), by SteamGridDB's number for the game. It asks for still PNG pictures and for no adult or joke ones.
- Choosing a picture loads that one picture from `https://cdn2.steamgriddb.com`. No other picture and no
  thumbnail is loaded.

Your key goes with the first two, in the `Authorization` header, never in an address, and never to
`cdn2.steamgriddb.com`. Both also get this program's name, `NakagawaRecomp/SteamArtwork`, and see your IP address. No
game file, save, path or Steam account is sent. A redirect is refused, and so is a picture address on any
other host. An answer is at most 1 MiB, a picture at most 8 MiB, 4096 pixels a side and 8,388,608 pixels in all.
**Cancel** drops the request on its way.
On Windows the key is kept in Windows Credential Manager once you turn the setting on; a key you typed before that
is gone when Nakagawa closes. A new key takes the place of the one kept there, also while the setting is off. The
page says that your key is kept only when Credential Manager gives it back. Elsewhere Nakagawa has no key store, so it
keeps the key in memory until it closes and asks again the next time. The key is never written to `settings.json`, a
log or a problem report. **Remove key** and a factory reset delete it.

A picture you choose is written to Steam's own artwork folder on this device, only while Steam is closed. When
Steam already has a picture there, Nakagawa asks before it replaces it; a `.jpg` in that place is left alone.
Without the setting, a key or a connection, the page says what is missing, and the game's own pictures work as
before.

**Show news** fetches a short list of project news from
`https://raw.githubusercontent.com/Jstar269/nakagawa-recomp/main/assets/news.json`. The request is a GET
with the fixed user agent `NakagawaRecomp/News` and no cookie, ID or information about your device or games.
GitHub sees your IP address as any web host does. The player refuses redirects. On Windows and Linux,
About shows the latest items as plain text. **Read more** opens the item's link in your browser. A build with
no HTTPS transport for the news, such as Android today, does not offer the switch.

**Discord status** (Settings > Online and developer, off by default) makes no network
connection either. While a game runs, the player passes three things to the Discord app on this
PC through Discord's local named pipe (`discord-ipc-0` to `discord-ipc-9`): the game's title as
the library shows it (for a disc that names no title, the catalog name of a known game or
`PSP Title (<ID>)`), the play mode (Authentic, Enhanced or Ace; left out for an Authentic game with cheats on) and
when the game started, with
the player's process ID, which Discord's protocol needs. The Discord app then shows them on your
profile, so Discord learns which game you play. Nothing else
is sent: no path, save, user name or game memory. If Discord isn't running, the player tries
again at most once a minute and says nothing; the status clears when the game exits. The switch
appears when the build carries a valid Discord application ID and the host supports local pipes, currently
Windows. Linux and macOS builds show the switch only if the stored setting is On, so it can be turned off
([`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#discord-status)).

Enhanced and Ace (Settings > Enhanced) make no network connection: its features run on this device, and its per-game report
stays in the user data folder.

Links the player shows, such as a release page, **Read more** in News, **Report this game**, **See existing reports** and a
known issue's page, are not player connections: selecting one opens it in your own browser, as
following any link does, and nothing opens on its own. A report link holds only the disc ID and
version, the Nakagawa version, the system and the stop reason, never a path, user name, log or
setting ([`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#reports)).

The update check asks GitHub's public Releases API for the full release selected as **Latest** for
`Jstar269/nakagawa-recomp` (`releases/latest`), and nothing else. The request is anonymous. It names itself
`NakagawaRecomp/UpdateCheck` and carries no ID and no information about your device or your games. The
Updates page then shows this version, the selected release, the release page link and the
first lines of its notes. **DOWNLOAD** first fetches the release's `.sha256` file and its two signatures,
`.sha256.minisig` and the post-quantum `.sha256.minisig2` (three small files from the same hosts), and checks
both signatures with the project's two update-signing public keys ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md)),
which a build embeds from `assets/update_signing_key.pub` and `assets/update_signing_key_pq.pub` when those files
are present at build time. Only then does it fetch the Windows ZIP, the Linux `linux-x64.tar.gz` archive or
the Android `android-arm64.apk`. It keeps the
file in the `downloads` folder of Nakagawa's data folder (on Windows `%LOCALAPPDATA%\Nakagawa\data\downloads`) only
if its SHA-256 matches that signed checksum file, and GitHub's own checksum of the file when GitHub lists
one; on any mismatch the file is deleted. A release without both signatures or a build without both signing keys
gets no download from the player: the Updates page offers the release page instead. A signature that doesn't match
or that was made with another key gets no download either, and the page then doesn't offer the release page.

**Android (Experimental).** Choose **Check for updates**, **Download**, then **Install**, and confirm when Android
asks. On a connection that may cost money, Nakagawa asks before it downloads.

The first time, Android asks you to allow Nakagawa to install apps. Turn it on, go back and choose **Install**
again. If Android closed Nakagawa, open it, check and download again.

If you say no to the update, nothing changes and **Install** stays.

Android takes an update only if it is signed with the same key as your copy. If it refuses for that reason, don't
uninstall your copy. You can lose your library and saves.

**Windows and Linux.** **INSTALL** unpacks the checked file into a new folder
beside the running version (or in the downloads folder when Nakagawa doesn't run from a release folder) and
tells you to start the new `bin\nakagawa_player.exe` (on Linux, `bin/nakagawa_player`) yourself. If it fails
and the download is still good, **INSTALL** stays on the page to try again without another download. It never
replaces the running version. Windows' own `tar.exe` unpacks the ZIP. On Linux x86-64 (Experimental until it
has run on a real Linux desktop) the system's tar, `/usr/bin/tar` or else `/bin/tar`, unpacks the
`linux-x64.tar.gz`; the player refuses an archive that leaves a link, a special file or anything beside its
one top folder, or loses a file its `SHA256SUMS.txt` lists, and removes what it unpacked
([`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#update-check) has the details).
The new version finds your library, saves and settings in the per-user folders by default. In portable mode,
follow the [copy and verification steps](#portable-mode-portabletxt) before removing the old version.
The player checks when asked, at startup if **Check at start** is on, and when a game starts with Online play
on. The Updates page shows manual check errors. Failures of the other two go to the developer log. A finished
download stays on the Updates page until Nakagawa closes: opening the page again checks GitHub and hashes the
file, and **INSTALL** stays while the file is as it was verified and no newer release is out. If that check fails,
the failure goes to the developer log and the download stays.

On Windows the player's requests use the proxy set in Windows Settings (**Network & internet > Proxy**), an
automatic configuration script included. The build-tool download after the first file, which Python makes, uses
a proxy you entered there by hand but doesn't run a configuration script. Nakagawa can't sign in to a proxy
that asks for a user name and password: those requests fail, and the Updates page says why. A proxy changes no
check: HTTPS, the server's certificate and the allowed hosts stay as described here.

On Linux (Experimental until it has run on a real Linux desktop) the check and the download make the same
requests to the same hosts through the system's libcurl, which the player loads when the first request is made
(`libcurl.so.4`, or Debian's `libcurl-gnutls.so.4`). The player follows system library symlinks and
loads the file only if it resolves to a standard system library directory. If either file is
beside the executable, the player refuses the request before loading libcurl and asks you to remove the copy
and restart. The player needs libcurl 7.66 or newer (`curl_multi_poll`). If the system library is missing or
older, the player starts as usual and the Updates page offers the release page. libcurl checks the server's
certificate and host name against the system's trust store. The player allows HTTPS and follows redirects only
to the listed hosts. It uses the same size caps as on Windows, and honors libcurl's usual proxy environment
variables.

Linux sets a 15-second connection timeout and asks libcurl to stop a transfer whose average speed stays
below 1 byte per second for 30 seconds. The speed limit can also apply while waiting for the server's answer.
While a request waits, the player looks for a cancel about every 100 milliseconds, so **Cancel** also ends a
download whose connection has stalled. A DNS lookup in progress can delay a cancel until it ends, and
with a synchronous DNS resolver it can also exceed the connection timeout. The same
transport carries **Download cover art**, Steam artwork, the Online play server list and player count, **Download cheat database** and
**Show news** on Linux, each under the control the table names; it sends no POST, so RetroAchievements stays on Windows.

Nakagawa finds a cover by the disc's checksum. If the checksum isn't in Redump's list, it goes by the disc
number, but only if that number belongs to one game. This doesn't change the result of the disc check.
Nakagawa sends only the address of the picture. If the site doesn't have it, Nakagawa tries the game's other
names in Redump's list, those of the same region first, and stops after four requests. A connection error
stops the search and counts as no answer.

If the site has no cover, Nakagawa waits 24 hours before trying again at startup. If it finds a cover under
another name, it keeps that picture and checks the disc's own name again after seven days. The `.png.retry`
file records the last check or marks the preferred picture. If the clock goes back past that
check, Nakagawa tries again. A downloaded picture without a retry record gets one new check.
**Refresh cover art** skips both waits.

Covers are kept in `cache/cover-art` in the data folder, each as `<SHA-1 of the disc>.png`. **Refresh cover art**
downloads every cover again and replaces an old one only when a whole, undamaged picture has arrived, so a refresh
without a connection loses nothing. **Performance mode** downloads no covers, so it holds a refresh back too. To use a
picture of your own, save it as a PNG under that name: while the switch is on the player shows it. It replaces your picture only if that has exactly the same bytes as a cover it downloads, because it then takes it for its own. The `.png.sha256` file beside a downloaded cover is how the player tells the two
apart: it replaces only a picture whose bytes still match that file, or an empty one. A picture that was changed
or damaged no longer matches, so it stays. To download it again, delete it.
A cover from v0.0.4 has no such file, so it counts as a picture of your own.
The developer log says what each cover's download gave.

**Post-quantum key exchange.** Your system decides whether these HTTPS connections use a key exchange meant to
withstand a future quantum computer (X25519MLKEM768); Nakagawa has no switch for it. Windows 11 24H2 and later has
it, off by default, and turns it on only for the whole PC. In PowerShell run as administrator:
`Enable-TlsEccCurve -Name "X25519_MLKEM768" -Position 0`
([Microsoft's FAQ](https://techcommunity.microsoft.com/blog/post-quantum-crypto-tech-blog/windows-tls-1-3-and-post-quantum-crypto-faq/4556389)
names the updates it needs). `Disable-TlsEccCurve -Name "X25519_MLKEM768"` turns it off again. On Linux it depends
on the TLS library behind the system's libcurl: OpenSSL 3.5 and later offers it by itself, and Ubuntu 24.04's own
OpenSSL 3.0 doesn't have it. A connection uses it only if the server supports it too.

There is no telemetry or crash upload. The `network_mode` entry in
`settings.json` is reserved and always reads `"offline"`; a build treats any other value as
offline. `tools/test_prereq_fetcher.py` fails if shipped code outside the explicit egress allowlist
(`package_builder.c`, `prereq_fetcher.py`, opt-in `nk_adhoc_relay_client.c` and the other modules it
names) uses a network API, if a place that opens a connection does not ask `nk_offline()` first (Go offline), if a
pinned download, update check, cover art host, Steam artwork host, shipped relay preset or
other opt-in feature names a host or port not listed in this section, or if new code calls the native
download transport without adding its own documented opt-in.

Release packaging is a maintainer step, not part of the player:
`python -m tools.nk_core.prereq_fetcher` with `--bundle-dest` or `--source-archive` downloads
the same pinned archives and their source files to build a release
([`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md#recreate-the-package)). It uses the two hosts in
the table and, for CPython's Windows build inputs, also `github.com`, whose tag archive
downloads redirect to `codeload.github.com`. The player never passes those options.

#### Adding an opt-in host or feature

This is the checklist [AGENTS.md section 5](../AGENTS.md#5-private-and-public-boundaries) points to; it binds every
network change to the player or runtime. The maintainer approves opt-in network features in principle
(#1139, #1316, #2632); that does not authorize an upload, or any connection before the player has opted in to the
feature, each of which needs its own maintainer decision. A host that an approved opt-in feature needs may be
added without a separate decision when all of this holds: it is contacted only after that feature's opt-in; it
receives nothing beyond what the feature's consent text names; and the pull request names the host and lists it
in the feature's public issue, its consent text, `docs/SETUP.md` Network use and the allowlist test
`tools/test_prereq_fetcher.py`. Whatever opens the connection asks `nk_offline()` first, so that **Go offline** stops
it too. A first-run question may offer a documented opt-in feature: nothing connects
before the player answers, and no answer means off. Each feature's public issue must name its hosts, payload,
consent and data boundaries; before it ships it is off by default, listed in `docs/SETUP.md` Network use and in
the allowlist test. Anything outside this checklist needs a maintainer decision.

### Build lifecycle and cleanup targets

The build system provides scoped and explicit cleanup targets:

- `mingw32-make clean`: deletes `BUILD_DIR` (`build/$(GAME_NAME)` by default).
- `mingw32-make clean-fixtures`: removes temporary smoke test, cosimulation, and oracle build artifacts (`build/production-smoke`, `build/cosim`, etc.).
- `mingw32-make tidy` (or `distclean`): removes intermediate object files (`.o`, `.d`, profile manifests) and ephemeral build logs while preserving linked binaries (`.exe`, `.pdb`) for debugging.
- `mingw32-make clean-all`: runs `clean` and `clean-fixtures`, empties `BUILD_ROOT` (`build/` by default),
  and removes the named ephemeral build logs from `LOG_DIR` (`logs/` by default).

With the defaults, these targets remove build outputs under `build/` and named transient logs under `logs/`.
Before running cleanup with overrides, check that `BUILD_DIR` and `BUILD_ROOT` point to disposable build outputs
and `LOG_DIR` points to the intended log directory.

`BUILD_ROOT` (default `build`) holds the default per-title `BUILD_DIR` (`$(BUILD_ROOT)/$(GAME_NAME)`),
the shared fixture trees `clean-fixtures` removes, and the SDL3 discovery cache. `clean-all` empties it.
`LOG_DIR` (default `logs`) holds the ephemeral logs `distclean` and `clean-all` remove; every other log there is kept.
For example, `mingw32-make clean-all BUILD_ROOT=../scratch/build LOG_DIR=../scratch/logs` cleans
only that scratch tree beside the checkout, which is how the Python suite exercises these targets
without touching your real `build/` and `logs/`. An overridden `BUILD_ROOT` must be the checkout's
`build/` tree, a directory beneath it, or a directory outside the checkout; Make refuses the
repository root, an ancestor of it, or any other directory inside the checkout before anything is
created or deleted.

An overridden `BUILD_DIR` (`make clean BUILD_DIR=<x>` deletes `<x>`) gets the same scope rule: it
must be a directory beneath the checkout's `build/` tree or one outside the checkout. `BUILD_DIR=.`,
`BUILD_DIR=src` and the checkout root are refused while Make parses. `clean` and `clean-all` also
refuse a `BUILD_DIR` that is the whole build root, meaning `BUILD_ROOT` or the checkout's `build/` tree
in any spelling (`build`, `build/`, `./build`, an absolute path, backslashes, or another letter case
on Windows), because they delete it wholesale: name one title's directory beneath the root instead, or
run `clean-all` without `BUILD_DIR` to empty `BUILD_ROOT`. The default `BUILD_DIR` derives from
`BUILD_ROOT`, so it needs no separate check. Every Makefile output is derived from `BUILD_ROOT`
(the native test binaries, the player executables, the platform-ladder and display-smoke trees), so
one scratch `BUILD_ROOT` redirects every write a Make run makes.

### Checkout path and `BUILD_DIR`

The repository may be cloned under a path that contains spaces (`C:/path/with spaces/nakagawa`): a
build, `mingw32-make native-core-tests`, `mingw32-make contrib-check` and the Python tooling suite
all work from there, and `tools/test_relocated_clone.py` runs a bounded contributor command set from
a copy of the tracked tree placed under a spaced directory, so the property is exercised rather than
assumed.

Two limits are stated rather than implied, because that check does not reach them:

- **Non-ASCII characters in the checkout path are unverified.** No hosted gate runs from such a path.
  The places measured are the selftest respawn sites named here, and they were measured locally, not
  by a hosted gate.
- **The selftest respawn sites quote their command line only recently.** `tests/native/hle_thread_selftest.c`,
  `tests/native/cpu_lle_selftest.c` and `tests/native/dispatch_isolation_selftest.c` start a second copy of their
  own binary, and they used the CRT's `_spawnl`/`_spawnv`, which joins its arguments without quoting:
  a spaced self path was re-parsed as extra arguments, the mode flag never arrived, and the child ran
  the whole suite instead of the requested mode. The HLE exit-game site was corrected in PR #680 and
  the CPU-LLE and dispatch-isolation sites in PR #681, which also changed all three to decode
  `argv[0]` in the active code page rather than assuming UTF-8, since that is the encoding the CRT
  produced it in. Those fixes closed [issue #667](https://github.com/Jstar269/nakagawa-recomp/issues/667).

`BUILD_DIR` is a narrower contract. GNU Make splits a target or prerequisite name on whitespace, so a
`BUILD_DIR` containing a space cannot be named by Make at all: the name silently becomes several
targets, which previously let `make clean BUILD_DIR=...` remove the first fragment — a directory the
caller never named — and left a `spaces/` directory tree in the checkout root. The Makefile now
refuses such a `BUILD_DIR` before any recipe runs and names the boundary:

```text
BUILD_DIR 'C:/path/with spaces/build' contains a space, which GNU Make cannot represent
in a target or prerequisite name. Use a relative BUILD_DIR under the repository
root (the default `build/<game>`), or set NK_BUILD_ROOT to a folder without spaces
so tools/title_codegen_plan.py can pick a Make-safe build root.
```

The default relative `BUILD_DIR` carries no space, so an ordinary checkout is unaffected. Every route
that accepts an operator-chosen output directory already resolves a Make-safe root through
`NK_BUILD_ROOT`, the 8.3 short name or a folder of its own before it reaches Make, or stops with
`PACKAGE_UNSUPPORTED_PATH`.

## 5. Optional developer quality tools

The repository includes shared pre-commit/pre-push checks for text/structured-file hygiene,
baseline Ruff correctness, large files, secret detection, and the publication audit:

```powershell
python -m pip install pre-commit
python -m pre_commit install
python -m pre_commit run --all-files
```

`install` sets up both the commit and the push hook (`default_install_hook_types` in
`.pre-commit-config.yaml`). The publication audit runs at both stages on purpose: the push stage
audits the index, not each pushed commit, and a pushed branch is public, so only the commit stage
checks every commit before it can leave the machine. A file the branch adds that the maintainer has
not admitted yet gets an `ADMISSION_PENDING` warning there, not a failure. The two publication hooks
run verbose, so pre-commit prints their output on every run, the warning included. The hosted
**Hygiene and security** job runs the same hooks without this relief and fails such a file until the
admission ([Pushing before admission](PUBLICATION_READINESS.md#pushing-before-admission)).

Invoked as `python -m pre_commit` rather than the bare `pre-commit` console script: pip
installs that script into a user `Scripts/` directory that is frequently absent from `PATH` on
Windows, so the bare form fails with "command not found" immediately after a successful install.
The module form works regardless of `PATH`.

These hooks install their own pinned Ruff and Betterleaks environments. Betterleaks
uses Go 1.26 or newer to build. At the commit stage, the hook scans the staged
files in filesystem mode with the repository config, redaction enabled,
provider validation and analysis disabled, and inline allow markers ignored.
Hosted CI also scans reachable history. C formatting is defined by
`.clang-format` but is not currently an automatic pre-commit hook. Mypy 2.4.1 is a shared check for
the issue #1391 import/VFPU scope. Before this work, the full `tools/` scan used
`python -m mypy --no-incremental --no-error-summary --no-pretty --python-version 3.15 --platform linux --explicit-package-bases tools`
and reported 353 errors in 120 modules. The full-tree per-module ratchet in
`tools/mypy_baseline.json` now records zero errors, so `python tools/mypy_baseline.py` fails on any
new error in `tools/`. The clean scope
directly checks `tools/verify_vfpu_provenance.py`,
`tools/hle_manifest.py`, `tools/psp_import_table.py`, `tools/import_audit_gate.py`,
`tools/vfpu_fuzz_gen.py`, `tools/test_import_audit.py`, `tools/test_hle_manifest.py`,
`tools/test_enhancement_package.py` and `tools/mypy_baseline.py`; mypy also checks their imports.
The historical `tools/test_pgd_malformed.py` path is not present in this checkout. Run the focused
shared check with `python tools/mypy_baseline.py --scope issue-1391`. The local hook installs
its own `mypy==2.5.0` into pre-commit's environment, so no separate install is needed; for the direct command above,
run `python -m pip install mypy==2.5.0` (the helper rejects any other version). These tools are not
core runtime dependencies.

### Optional LLVM backend

The opt-in LLVM IR backend (`CODEGEN_BACKEND=llvm`, [`LLVM_BACKEND.md`](LLVM_BACKEND.md))
compiles generated LLVM IR with Clang and links it with `llvm-link`; its tests also run `opt`.
Install them once, in the MSYS2 **UCRT64** terminal (not PowerShell):

```bash
pacman -S --needed mingw-w64-ucrt-x86_64-clang mingw-w64-ucrt-x86_64-llvm-tools
```

The default C backend needs none of this. `LLVM_CLANG` and `LLVM_LINK` name other copies.

### PSP analysis tools (optional, never runtime dependencies)

- [PSPSDK](https://github.com/pspdev/pspsdk) is the preferred open source reference for PSP
  headers, NID names, documented error constants, PRX structure, and PBP utilities. Keep a local
  checkout outside the repository or fetch a pinned revision in a reproducible tooling step.
- [PSPLink USB](https://github.com/pspdev/psplinkusb) is useful only when a development-capable
  physical PSP is available to collect independent behavior traces. It is not required to build
  or run the recompiler.
- [Ghidra](https://github.com/NationalSecurityAgency/ghidra) can independently inspect MIPS
  control flow and shared entries when the Python analyzer is ambiguous. Export only scripts,
  address notes, or other redistributable metadata—never a project database containing game
  bytes.

Do not add any of these large checkouts to this repository, and do not make the player
download them. They are development/oracle aids; the release path should remain the recompiler,
its redistributable host dependencies, and user-supplied game input.

### Optional local symbol reference (never track it)

`tools/nk_manager.ps1 -Action FindSymbol` can search an optional local `functions.csv` when a
contributor keeps that reference data locally. This is an optional reverse-engineering aid; it is
not required to build or run Nakagawa Recomp. The manager checks these locations in order:

1. `docs/symbol_ref/functions.csv`
2. `functions.csv`

Both locations are ignored by the repository. **Keep the CSV, any decompiler export, annotations, or game-derived material untracked.** Place or link an
authorized local `functions.csv` at either supported path: the first is preferable when only the
CSV is needed, the second supports a root drop point. Verify that Git
excludes the selected path before using it:

```bash
git check-ignore -v docs/symbol_ref/functions.csv
# or
git check-ignore -v functions.csv
```

Then run a lookup from the repository root:

```powershell
.\tools\nk_manager.ps1 -Action FindSymbol -FindName Camera_Update
.\tools\nk_manager.ps1 -Action FindSymbol -FindName 47054
```

The command performs a text search and prints at most 20 matching CSV rows. It does not download,
generate, or validate the reference data.

Use only reference material that you are authorized to possess. Do not copy a third-party
repository, raw decompiler output, proprietary game bytes, private symbols, or local-path-bearing
exports into Git history merely to enable the lookup command. Facts learned from a local symbol
reference may be documented when they are independently supportable and do not reproduce protected
implementation or private game data; keep the local CSV itself and raw reverse-engineering exports
outside the published repository.

## Troubleshooting

- **Preflight diagnostics:** run `.\nk.ps1 Doctor -TitleManifest C:\path\to\manifest.json -GameName game` (or `python tools/nk_doctor.py --title-manifest C:\path\to\manifest.json --game-name game`) to validate the toolchain, build dependencies, and the selected title's local inputs. Without a title selection, Doctor uses the public synthetic manifest.
- **Missing Vulkan headers:** clear a stale `VULKAN_SDK` or set it to the current SDK folder.
  The bundle header test uses UCRT64 even with an SDK. If it skips, install
  `mingw-w64-ucrt-x86_64-vulkan-headers`.
- **Windows cannot load SDL3.dll or SDL3_ttf.dll (exit 10 or 11), or the launcher cannot start (exit 4):** check the DLLs and the UI fonts in `assets/fonts/ui` beside the player.
  - **From the release ZIP:** the `bin` folder must hold `nakagawa_player.exe` together with `SDL3.dll`, `SDL3_ttf.dll` and the other `.dll` files the ZIP puts there, and the `bin/assets/fonts/ui` folder. Extract the ZIP again, keeping every folder, and start `bin\nakagawa_player.exe` from the extracted folder; do not move the executable out of `bin` on its own.
  - **From a source build:** install the MSYS2 UCRT64 `sdl3-ttf` package and re-run `mingw32-make player`, which stages the whole closure, the fonts and their licence notices beside `build/nakagawa_player.exe`; the workspace doctor reports `RUNTIME_SDL3_TTF`/`RUNTIME_SDL3_TTF_CLOSURE`.
- **`PUBLIC_SAFE=1` active:** the runtime always compiles with `PUBLIC_SAFE=1`; the private-backend mode was retired on 2026-10-25. This mode links the public replacements — `iso_public.c` for ISO9660 lookups driven by `PSP_ISO`, `pgf_public.c` for fonts, the SDL3 audio backend and the disc PGD reader. The runtime refuses encrypted `~PSP` executables; the player decrypts them before a build (see [Encrypted executables](#encrypted-executables)).
- **Missing ISO or missing extracted assets in a manual Hot Shots Tennis build:** a game added through the player needs none of this layout; the player stages its files. For the manual build, `place_game_here/ISO/<game>.iso` must be present, and `place_game_here/EXTRACTED/PSP_GAME/USRDIR/xbdata_extracted` (or configured `SR_DATAROOT`) must be populated. `SR_DATAROOT` may instead hold the read-only `<archive>.xb` archives; the runtime mounts those directly ([#298](https://github.com/Jstar269/nakagawa-recomp/issues/298)).
- **No late PRX exports / asset lookups fail in a manual title build:** restore the `place_game_here/EXTRACTED/` layout with the modules that title's manifest names, from your own disc. For Hot Shots Tennis they are the decrypted `libfont.prx`, `scePsmf_library.prx` and `scePsmfP_library.prx`; another game names its own.
- **PSP font missing or text not rendering:** open **Settings > PSP FONTS**. It says which of the 18 fonts are your own and which are stand-ins, and **GET FONTS FROM MY PSP** or **CHOOSE FONT FILES** imports the missing ones ([Verification and player status](#verification-and-player-status)). From a source checkout only (the release ZIP puts no Python on `PATH`), `python tools/nk_cli.py fonts status` shows each slot's source and `python tools/nk_cli.py fonts import <folder>` imports a folder of fonts. Your imported fonts are in `<user data>/fonts/v2/` with a `manifest.json`. See [System fonts](#system-fonts).
- **Clean build omits chunks:** use the unchanged two-process `all` target; do not rewrite it as `all: pipeline compile`.
- **Watchdog fires:** `SR_WATCHDOG_EXIT` counts vblanks since the last newly
  presented frame, not seconds or frame count. The no-frame watchdog is a
  NO-NEW-FLIP observation, not a hang verdict: a legitimately static scene
  (e.g. a save-confirmation modal waiting for input) also stops presenting.
  Classify a firing with the facts the watchdog prints -- `WATCHDOG_DISPLAY`
  outcome counters, the thread wait-state dump, and the `WATCHDOG_MPEG` /
  `WATCHDOG_PSMF` activity -- rather than from the threshold alone. If a title
  waits for a profile/save or cannot open a title-specific cache, inspect the
  local diagnostic log. Do not copy that input or its path into Git.

### Local problem report (`nk_cli.py report`)

`python tools/nk_cli.py report --title <DISC_ID>` writes a local diagnostic ZIP. The bare command uses the default
data root. For the profile the player is actually using, open **Settings > Problem report**, or pass its data root
with `--user-data-root` and specify `--logs-dir` and `--config-dir` if those folders are separate. The CLI writes to
`reports/` under the selected data root unless you give `--output-dir`. The filename includes a UTC timestamp and a
title or launcher label. `--preview` lists the entries without writing a ZIP; `--json` prints the result as JSON;
`--no-doctor` skips the toolchain check. Only `--include-power-and-refresh` reads the power state and display
refresh rates for `about.txt`. The command does not upload the report.

| File in the ZIP | What it is |
| --- | --- |
| `about.txt` | The problems marked in the game with the pause menu's **Mark a problem here** (time, frame, play mode and what went wrong, from the runtime logs below, read whole; a log cut at 16 MiB keeps its earlier marks at the top), Nakagawa version and source commit, tools version, OS, CPU, GPU and driver, RAM, display refresh rate, whether the PC runs on its battery, title id and region, package state, and every file here with its size |
| `logs/game-<DISC_ID>-last.txt` and `-prev.txt` | The title's last two runtime logs (without `--title`, the two newest of any title). Before export, each local runtime log is capped at 16 MiB. For a longer run, the local log keeps the first and latest parts with one `[nakagawa] OUTPUT_CUT:` line between them ([the bound](RUNTIME_PACKAGING_ARCHITECTURE.md#a-games-output-and-its-bound)). A run started from the command line with `--launch-title` or `--launch-index`, or with `--launch-now --headless-launch`, keeps its log there too once it ends or is stopped (a windowed `--launch-now` opens the launcher and is kept as a run started there). When that log cannot be written, the player prints a warning naming the run's `cache/player-boot-*.events` file, which still holds the output. On Windows a start with no console prints to `logs/player-output.txt`, so when the logs folder itself is unusable the warning is lost; only a windowed `--launch-title` start, such as a Steam shortcut, also shows it in a box ([#4201](https://github.com/Jstar269/nakagawa-recomp/issues/4201)) |
| `logs/developer-log.txt`, `logs/player-output.txt` | The launcher's logs |
| `settings/*.json` | The `.json` files directly in the player's settings folder; a value under a key named like a token, secret or password is replaced |
| `flight-recorder-summary.json` | The newest `flight-recorder*.json`'s scalar fields and the size of each list; never its events or memory |
| `nk_doctor.txt` | `tools/nk_doctor.py --json` |

The ZIP collects selected diagnostic entries, not the whole profile. The tool can read local system, package and
toolchain information to make those entries. It filters candidate log and settings files by name and type. For a long
log, it retains at most the last 2 MiB of source bytes before redaction and starts at the next whole line if it
finds a newline in that tail. The tool masks known profile, account and computer
names and common Windows, WSL and UNC path shapes. It also masks values under recognized sensitive keys in settings
JSON. Unrecognized names, paths such as `/opt/...` or `/Volumes/...`, path fragments after punctuation,
credentials in free text, and game-derived details can remain. Keep the ZIP and complete logs local. Share only the
relevant lines after reviewing them and removing private details.

In the launcher, **Settings > Problem report** previews the entries and their sizes, with a count for entries
that do not fit on the card. The page names the game the report is about. Opened for another game while a report
runs, it lets that one finish: a file list then gives way to the new game's, and a written ZIP stays on the page with
**Start next report** beside it. **Create the report** writes the ZIP; **Open folder** opens its containing folder. The launcher runs the command above with the
Python of its build tools: the release ZIP's own, or the one the player downloaded. A copy from the release ZIP uses no
other Python, even one on `PATH`; a player built from source also tries `PYTHON` and `PATH`. With none it shows the
command to run yourself instead of failing quietly. Creating
the report runs the toolchain check, which can take a minute. The Android app has no Python: there the page shows the
newest log lines, and **Copy details** puts them on the clipboard with the version and the last problem.
The PC uses the same page if the drive fills while it unpacks the build tools.

### Windows host pitfalls

Windows limits how long a folder path can be. Choose a data folder near the top of a drive, such as
`C:\Nakagawa`, to leave room for saves and builds.

If **Enable Win32 long paths** is off in Windows:

- To build games, the path of your data folder can have at most 104 characters, or 114 if it has no spaces,
  accents or special characters.
- The path of a game's program can have at most 259 characters.

Saves work with longer paths either way. The limit there is 511 bytes, and a backup can add 71 characters to the
path of your data folder.

| Symptom | Cause | Fix |
| --- | --- | --- |
| Make stops with `<target> needs a POSIX sh, and mingw32-make found no sh.exe on PATH` | `mingw32-make` found no POSIX `sh`, so it would run that recipe with `cmd.exe`, which misreads sh syntax; the Makefile refuses before any line of the recipe runs | Put Git for Windows' `usr\bin` ahead of `C:\msys64\usr\bin` on `PATH` (see [PATH order](#path-order)) |
| A Make recipe fails with a shell error, or runs words such as `status` as commands | `mingw32-make` found no POSIX `sh` and fell back to `cmd.exe` | Put Git for Windows' `usr\bin` ahead of `C:\msys64\usr\bin` on `PATH` (see [PATH order](#path-order)) |
| `cannot find -lvulkan` with `VULKAN_SDK=/ucrt64` | That is the CI's MSYS2 layout; a local MSYS2 may lack the import library | Leave `VULKAN_SDK` unset so the Makefile finds the installed Vulkan SDK |
| A Make-driven step fails on a `C:\path\to\dir` path | Backslashes in a Make variable are read as escapes | Pass Make paths with forward slashes (`C:/path/to/dir`) |
| The player refuses to build a package | Package outputs must live outside the repository | Point `BUILD_ROOT` and the user-data root outside the checkout |
| `git show origin/main:<path>` fails in Git Bash with a mangled `origin\main;...` argument | MSYS converts the argument as a path | Prefix the command with `MSYS_NO_PATHCONV=1` |
| `bash -lc` under MSYS2 runs in the home directory | A login shell resets the working directory | `cd` to the checkout inside the command |
| Files under WSL `/tmp` vanish between commands | WSL shuts its VM down when idle and clears `/tmp` | Keep WSL scratch work under `$HOME` |
