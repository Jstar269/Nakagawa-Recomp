# Linux development

Status: Linux x64 has a development player and runtime. The recorded showcase checks below are
headless. They do not qualify interactive play on arbitrary Linux systems or Steam Deck. The player
archive is Experimental; a window, sound and controllers on a real desktop are unreported.

This guide covers developing Nakagawa Recomp on Linux, either natively or under WSL 2. Windows 11
x64 is the main player route of the published releases. An Experimental Linux x64 archive, when a
release includes one, is a separate route and needs its own [release checks](PREVIEW_RELEASE.md#linux-archive).
To use the player archive instead, see [Linux x64 archive](SETUP.md#linux-x64-archive-experimental). Hosted CI
covers the project's own showcase demos without a window; one title has been built and run from a test
build of the archive without a display, and interactive play on a real desktop is unreported.

## Supported setup

- Ubuntu 24.04, native or WSL 2. Under WSL 2, clone the repository inside the
  Linux filesystem (for example `~/src/nakagawa-recomp`), not under `/mnt/c`:
  builds are much faster there, and `git` works normally.
- If you instead open a checkout that was created on Windows from WSL, its
  worktree `.git` file holds a Windows path that Linux `git` cannot resolve.
  Run `git` for that checkout from Windows, and use WSL only to compile and run
  tests.

  **Never set or export `GIT_DIR`, `GIT_WORK_TREE`, or `GIT_COMMON_DIR` to work
  around this.** Tests that create scratch repositories then write into the
  repository those variables name. That has corrupted a shared repository
  config before.

## Prerequisites

Install with `sudo apt update && sudo apt install`:

- `build-essential`, `pkg-config`, `cmake`, `ninja-build`, `git`, `curl`
- `gcc-mipsel-linux-gnu` (compiles the synthetic MIPS microtest programs: hosted `native_tools` builds
  them for its translation gate, and `python -m unittest tools.test_codegen_gate_b_encoding` skips
  without it)
- `python3.15`, `python3.15-venv`, `python3.15-dev`. CPython 3.15.x is
  the supported version (3.14.x is also accepted, `>=3.14,<3.16`), and Ubuntu 24.04's own
  archive does not carry 3.15: enable the deadsnakes PPA first (`sudo add-apt-repository ppa:deadsnakes/ppa`). Create a
  project environment and activate it in every new terminal, so that `python` is 3.15 and not Ubuntu's own:
  `python3.15 -m venv ~/.venvs/nakagawa`, then `source ~/.venvs/nakagawa/bin/activate`, then check with
  `python --version`. Keep `ruff`, `pre-commit` and the hash-locked tools
  ([`CONTRIBUTING.md`](../CONTRIBUTING.md#dependencies)) in it.
- `libvulkan-dev`, `vulkan-tools` (Vulkan headers and tools). `glslc` is needed only to regenerate
  the embedded shaders (the opt-in `make shaders` target). The committed shaders record the Vulkan
  SDK 1.4.370.0 `glslc` (`GLSLC_RELEASE` in `tools/shader_embed.py`), and
  `make shader-repro-verify` checks them byte for byte only with that `glslc`; any other is a SKIP.
- The development packages SDL3 needs to open a window, play sound and find controllers on a
  desktop, installed before SDL3 is built from source (the release job's list, in
  [`provenance-attestation.yml`](../.github/workflows/provenance-attestation.yml)): `libegl-dev`,
  `libgl-dev`, `libgles-dev`, `libdrm-dev`, `libgbm-dev`, `libx11-dev`, `libxext-dev`,
  `libxcursor-dev`, `libxfixes-dev`, `libxi-dev`, `libxinerama-dev`, `libxrandr-dev`, `libxss-dev`,
  `libxtst-dev`, `libxkbcommon-dev`, `libwayland-dev`, `libdecor-0-dev`, `libpipewire-0.3-dev`,
  `libpulse-dev`, `libasound2-dev`, `libudev-dev`, `libdbus-1-dev`, `libibus-1.0-dev`
- SDL3 3.4.22. When the distribution does not package SDL3, build the pinned
  3.4.22 source revision into `/usr/local`:

On Debian or Ubuntu releases that provide it, install libsdl3-dev.
On Fedora, `sudo dnf install SDL3-devel` installs the
[Fedora SDL3 development package](https://packages.fedoraproject.org/pkgs/SDL3/SDL3-devel/).
Check the installed version with `pkg-config --modversion sdl3`. If the packaged version does
not match the pin above for development, use the source build below.

SDL3 from source (when the distribution package is unavailable or does not match the pin):

```bash
git init SDL
git -C SDL remote add origin https://github.com/libsdl-org/SDL.git
git -C SDL fetch --depth 1 origin 4efb4a0d95e8187a77f2574d197e6843e483c5bf
git -C SDL checkout --detach FETCH_HEAD
cmake -S SDL -B SDL/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local \
  -DSDL_TEST_LIBRARY=OFF -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF -DSDL_INSTALL_TESTS=OFF \
  -DSDL_VULKAN=ON -DSDL_OPENGL=ON -DSDL_OPENGLES=ON -DSDL_OFFSCREEN=ON \
  -DSDL_X11=ON -DSDL_WAYLAND=ON -DSDL_WAYLAND_LIBDECOR=ON \
  -DSDL_PIPEWIRE=ON -DSDL_PULSEAUDIO=ON -DSDL_ALSA=ON -DSDL_LIBUDEV=ON -DSDL_DBUS=ON
cmake --build SDL/build
sudo cmake --install SDL/build
sudo ldconfig
pkg-config --modversion sdl3   # should print 3.4.22
```

These are the release job's flags. SDL3 builds each backend only when its development package is
installed when it is configured, and the configure step stops when it can build neither X11 nor
Wayland. `-DSDL_UNIX_CONSOLE_BUILD=ON` lets it finish without them, but the SDL3 it builds then opens
no window and plays no sound: enough for the headless checks below, not for the player.
`python3 tools/stage_runtime_dlls.py --target <folder>/bin --verify-desktop-backends` refuses such an
SDL3 in a staged install (`RUNTIME_LIBRARY_BACKEND_MISSING`).

SDL3_ttf 3.2.2, which the player's launcher needs, after SDL3 is installed. These are the commands hosted CI
builds it with ([`CI.md`](CI.md)): the pinned upstream commit, with its own FreeType and HarfBuzz built in.

```bash
git init SDL_ttf
git -C SDL_ttf remote add origin https://github.com/libsdl-org/SDL_ttf.git
git -C SDL_ttf fetch --depth 1 origin a1ce3670aec736ecbf0936c43f2f0cc53aa61e5b
git -C SDL_ttf checkout --detach FETCH_HEAD
git -C SDL_ttf submodule update --init --depth 1
cmake -S SDL_ttf -B SDL_ttf/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local -DCMAKE_PREFIX_PATH=/usr/local -DBUILD_SHARED_LIBS=ON -DSDLTTF_INSTALL=ON -DSDLTTF_SAMPLES=OFF -DSDLTTF_STRICT=ON -DSDLTTF_VENDORED=ON -DSDLTTF_HARFBUZZ=ON
cmake --build SDL_ttf/build
sudo cmake --install SDL_ttf/build
sudo ldconfig
pkg-config --modversion sdl3-ttf   # should print 3.2.2
```

Run both recipes in a folder outside the repository, so the downloaded source is not added to it.

Install PSPDEV v20261203 at `/usr/local/pspdev` (the official
`pspdev-ubuntu-latest-x86_64.tar.gz` release asset); CI downloads its archive from
`assets/upstream/pspdev.evidence.json` and verifies the digest recorded in
`assets/upstream/pspdev.lock.json`. These commands, run from the
repository's folder, do the same:

```bash
pin() { python -c "import json; print(json.load(open('assets/upstream/pspdev.evidence.json'))['archive']['$1'])"; }
curl -fL -o ../pspdev.tar.gz "$(pin download_url)"
echo "$(pin local_sha256)  ../pspdev.tar.gz" | sha256sum -c
sudo tar -xzf ../pspdev.tar.gz -C /usr/local
```

A PSP program's own makefile looks for these tools on `PATH`. Set this in each terminal that builds one:

```bash
export PSPDEV=/usr/local/pspdev PATH="$PATH:/usr/local/pspdev/bin"
```

Then check the build tools with `python tools/nk_doctor.py --scope build`. On Linux it reports
the host as `INFO` and checks that `gcc`, `make` and the `python` the Makefile runs (`$PYTHON`
when set) are on `PATH` and run, and that this `python` is 3.14.x or 3.15.x; Ubuntu's own
`python` is older, so activate the project environment first or set `PYTHON=python3.15`. It
does not check SDL3, Vulkan or PSPDEV. The `run` and `all` scopes still need Windows.

## What works today

The headless checks below ran on Ubuntu 24.04.5 under WSL 2 with Python 3.15.2, gcc 13.3.0,
GNU Make 4.3 and CMake 3.28.3. CTest passed 38 tests and skipped `player_state_test`.
Both showcase demos passed their smoke tests, and the player staged TEST00007 successfully.

On that host CMake found version 3.4.18 of the system SDL3 package. For CTest and the player smoke checks,
`LD_LIBRARY_PATH` pointed to a separate SDL3 3.4.22 build. The staged install included
SDL3 3.4.22 and the system's SDL3_ttf 3.2.2.
See [the no-disc checks](../CONTRIBUTING.md#contributing-without-a-game-disc) for timings.

Linux `ms0:` file opens, reads, writes, renames, directory creation, and removal
use the descriptor-relative containment seam. Absolute paths, traversal, symlinks,
and overlong components fail with a PSP illegal-path result; a symlink inside the
Memory Stick root is not followed.

### CMake build (with the player)

```bash
cmake -S . -B build/cmake-linux -DBUILD_PLAYER=ON -DCMAKE_C_COMPILER=gcc
cmake --build build/cmake-linux -j4
ctest --test-dir build/cmake-linux --output-on-failure
```

The player binary builds, and its CLI help works without opening a display:

```bash
SDL_VIDEODRIVER=offscreen ./build/cmake-linux/nakagawa_player --help
# Usage: nakagawa_player [options]
```

The bounded headless staging smoke uses the source-owned TEST00007 showcase ISO. It needs
PSPDEV because the showcase target first compiles its synthetic guest:

```bash
scratch=$(mktemp -d)
NK_SHOWCASE_BUILD_ROOT="$scratch/showcase-build" \
NK_SHOWCASE_DEMO_ROOT="$scratch/showcase-demo" make CC=gcc showcase-linux
XDG_DATA_HOME="$scratch/player-smoke-data" timeout 60s \
  build/cmake-linux/nakagawa_player \
  --iso="$scratch/showcase-build/showcase-scene-v1/TEST00007.iso" --stage-only
# Expect: STAGING_RESULT status=PASS
```

### Makefile

```bash
# Source-owned Linux runtime showcase; dummy video/audio, PSPDEV required.
make CC=gcc showcase-linux

# Core object build (no SDL3/Vulkan needed). These objects are the runtime's no-SDL3
# configuration, scheduler included: it first runs portable-core-sdl3-audit, which fails by
# name when one of them reaches an SDL3 header, whether or not this host has SDL3 (#3734).
make CC=gcc GAME_NAME=ci BUILD_DIR=build/portable-check portable-core-objects

# Native selftests
make CC=gcc GAME_NAME=ci BUILD_DIR=build/nt-check native-core-tests

# Makefile selftests that pass on Linux
make CC=gcc GAME_NAME=ci BUILD_DIR=build/slt-check \
  sched-selftest vfpu-tables-selftest vfpu-interp-selftest heap-selftest \
  dispatch-isolation-selftest watchpoints-file-selftest profiler-selftest \
  fp-convert-selftest stale-code-selftest strbuf-selftest coro-selftest \
  cpu-lle-selftest domain-mode-selftest psmf-producer-selftest \
  psmf-media-selftest atrac3p-selftest atrac3p-bridge-selftest cosim-selftest
```

A change to native code is built on Linux before its first push
([AGENTS.md section 9](../AGENTS.md#9-validation-and-gate-routing)). Two of the commands above do that:
`portable-core-objects` builds without SDL3, and `native-core-tests` with it when SDL3 is installed.

When Make finds no SDL3 on Linux, the same `native-core-tests` command runs the **Linux no-SDL3
subset**. It prints `SKIP psmf-media-focused-selftest` because that test links the runtime's SDL3
audio backend. The core, player and other selftests still run. `tex-scale-selftest`,
`nk-ui-overlay-host-selftest`, `nk-ui-sdlr-selftest` and the SDL translation part of
`nk-ui-focus-selftest` report their own skips. Install SDL3 and set `NK_REQUIRE_SDL3=1` to make
missing SDL3 a failure. Setting `SDL3_DIR` or `SDL3_PATH` also keeps the full suite, even if
the path is wrong. Naming `psmf-media-focused-selftest` alongside `native-core-tests` runs
the media test once. Run `clean` separately so Make checks for SDL3.

On a Linux host with no SDL3 installed, `NK_HEADLESS_SDL3=1` builds the selftests that open no
window and touch no GPU or audio device against a test-only stand-in for the SDL3 thread, timer and
atomic calls (`tests/native/sdl3_headless.h`). It covers `sched-selftest` and `hle-thread-selftest`;
`psmf-media-focused-selftest` and `psmf-media-selftest` still need SDL3. `heap-selftest`, `profiler-selftest`,
`vfpu-tables-selftest`, `vfpu-interp-selftest`, `watchpoints-file-selftest` and
`dispatch-isolation-selftest` link neither SDL3 nor Vulkan, so they build and run without the switch. Make refuses the switch when it finds SDL3, when
`NK_REQUIRE_SDL3=1` is set, and beside a clean goal (which skips the search for SDL3; run it on its
own first), so a build with SDL3 is unchanged. `python -m unittest tools.test_sdl3_headless` checks
those refusals and builds and runs the stand-in's own selftest, on a host with or without SDL3.

```bash
make CC=gcc GAME_NAME=ci BUILD_DIR=build/headless NK_HEADLESS_SDL3=1 \
  sched-selftest hle-thread-selftest heap-selftest profiler-selftest
```

`psmf-media-selftest` builds the vendored FFmpeg H.264 subset by default on Linux
(`H264_FFMPEG=1`). When a change routes the native jobs, hosted `native_tools` runs it with that
backend and the Windows job runs it on Media Foundation ([CI](CI.md)).

### The player on Linux

The player builds with the CMake route above or `make CC=gcc player`. Its launcher needs SDL3_ttf
(`sdl3-ttf` through `pkg-config`); a player built without it says so when it starts and asks for a
rebuild with SDL3_ttf installed.

- **BUILD GAME** runs the system's own CPython, `gcc` and `make` from `PATH`. For CPython it
  looks for a 3.15 as `python3.15`, `python3` or `python`, and only when no 3.15 is runnable for a
  3.14 as `python3.14`, `python3` or `python`; each is version-checked. `PYTHON` picks the
  interpreter instead, by a name looked up on `PATH` (`PYTHON=python3.15`) or by its path. Nothing is downloaded on Linux: the pinned prerequisite download is Windows-only. When a
  tool is missing, the card names it and the Ubuntu package that provides it
  (`BUILD_TOOLCHAIN_MISSING`). Where the system's own files are read-only (`/usr` on SteamOS or Fedora Silverblue)
  the usual package install does not work, so the card names the
  [container route](SETUP.md#build-games-on-a-read-only-system) instead (Experimental). These checks do not qualify an end-to-end retail build, launch or play session.
- **Open folder** buttons (saves, build inputs, updates) go through `xdg-open`. Without it, as in a
  minimal WSL distribution, the player shows a `FOLDER_OPEN_FAILED` card with the folder's path.
- **Add to Steam** finds the current user's Steam library under `$HOME/.local/share/Steam` or
  `$HOME/.steam/steam`. Exit Steam first. The player checks `$HOME/.steam/steam.pid`; a missing
  PID file is treated as closed, while a live PID or an unreadable or malformed file blocks the
  write. Steam shortcuts and artwork stay in that user's Steam account folders.
- **Check for updates** and **Download** reach GitHub through the system's libcurl
  (`libcurl.so.4`, or Debian's `libcurl-gnutls.so.4`), which the player loads when the first
  request is made. The player uses standard system library directories and refuses requests if
  a libcurl file with either name is beside its executable. Nothing links it and no build step
  needs it. Without libcurl 7.66 or newer the player starts as
  usual, and the Updates page shows a "libcurl is missing or too old" card (`UPDATE_TRANSPORT_MISSING`) with
  the release page link. **Download** checks the release's `linux-x64.tar.gz` against its signed
  SHA-256 and keeps it in the data folder's `downloads` folder. Experimental until it has
  run on a real Linux desktop ([`SETUP.md`](SETUP.md#network-use) has the request and its limits).
- **Download cover art**, Steam artwork, the Online play server list, **Download cheat database** and **Show news**
  use the same libcurl transport, each only after its own switch or button. Without a libcurl it can use, the
  server picker says so and offers the list that came with Nakagawa, and the **Download cover art** row shows only
  while it is stored On, to turn it off (opening its page loads libcurl to find out, which connects to nothing).
  RetroAchievements stays on Windows.
- The launcher does not bring the game window to the front: X11 and Wayland leave focus to the
  window manager.
- **Install** of a downloaded update works on Linux x86-64 too (Experimental until it has run on a real
  Linux desktop, [#5102](https://github.com/Jstar269/Nakagawa-Recomp/issues/5102)). It unpacks the release's `linux-x64.tar.gz` with the system's tar, `/usr/bin/tar` or
  else `/bin/tar` (never one found on `PATH`), into a new folder beside the running copy, and tells you to
  start `bin/nakagawa_player` from there. The running copy is not touched. Without tar the page says so
  (`UPDATE_UNPACK_UNAVAILABLE`); install it from your system's packages, or unpack the archive yourself.

### Test an update on a Linux desktop (Experimental)

1. Start an older x86-64 release with both update keys from a writable folder. Note the version, library,
   saves and a setting. Leave **Check at start** off.
2. In **Settings > Updates**, choose **Check for updates**. Expect GitHub's latest full release and no
   archive yet. Choose **Download**, then **Cancel**. Check that no partial file remains in `data/downloads`.
3. Choose **Check again**, then **Download**. Expect a signed checksum match and the Experimental label.
   No new program folder should exist yet.
4. Choose **Install**. Look for a new folder beside the old one. Close the old player and start
   `bin/nakagawa_player` in the new folder. Verify the new version, library, saves and setting.
   For a portable copy, follow the [copy steps](SETUP.md#portable-mode-portabletxt) before starting it.

### Online play and ad hoc multiplayer on Linux

**Online play** (ad hoc multiplayer through a relay server) and **Local play** (devices on one home
network) are both in the Linux build, both Experimental and both off by default. They work as on Windows:
each has its own switch on **Settings > Online and developer**, and nothing connects or listens until
you choose **TURN ON** on the card that names the server or address. Turning one on turns the other off.
The game traffic is unencrypted; the server list is downloaded over HTTPS.
[`SETUP.md`](SETUP.md#network-use) lists the servers, the ports and what is sent, and
[`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#online-play) has the design. On Linux:

- **Server list.** With Online play on, the server picker downloads PPSSPP's list through the system's
  libcurl. Only the list needs libcurl: the relay connection and Local play use the system's own sockets.
  When the download fails, the picker offers the copy shipped with the player. If Nakagawa can't load the
  system's libcurl, or finds a libcurl file beside its own executable, the picker says so and what to do.
  Restart Nakagawa after you fix it.
- **Hosting Local play.** **Host here** offers the private and link-local IPv4 addresses of the
  interfaces that are up, loopback left out, one at a time. That can include a bridge or VPN address, so
  check that the card names your home network's address. A firewall on the hosting device must let in
  TCP ports 27312 and 27313.

**Not verified on Linux:** downloading the live server list, a game played through a real relay, and
Local play between two devices. The tests below don't cover them.

The tests use only this machine: an in-process fake or `127.0.0.1`, never the internet.

```bash
# Packets, the in-process lobby, the relay client on 127.0.0.1, and the server list
make CC=gcc relay-codec-selftest adhoc-net-selftest relay-client-selftest adhoc-servers-selftest

# Local play's host on 127.0.0.1
make CC=gcc lan-host-selftest

# The whole HLE suite, then only its ad hoc cases (this build needs no SDL3 or Vulkan)
make CC=gcc GAME_NAME=ci BUILD_DIR=build/headless NK_HEADLESS_SDL3=1 hle-thread-selftest
build/headless/hle_thread_selftest.exe --adhocctl
```

With SDL3 installed, Make refuses `NK_HEADLESS_SDL3=1`; leave it out and install the Vulkan loader's
development files too.

### If a qualified Linux archive is available

Use the Linux x64 archive listed in that release's notes, not a workflow bundle or source archive.
Verify its checksum, extract into a new folder on the Linux filesystem, and run `bin/nakagawa_player`
from the extracted folder. The archive includes SDL3 and SDL3_ttf, not the host Vulkan loader
or driver. It targets glibc 2.39 or newer. The system CPython, GCC and Make are needed to build a game,
not to open the bundled player. For startup failures, check the
[Linux archive requirements](PREVIEW_RELEASE.md#linux-archive).
Do not treat the source build steps above as download instructions.
Steam Deck is unverified. Before switching an existing profile, read
[where your data lives](SETUP.md#switching-to-the-new-data-folder) and back up its saves.

### Building for glibc 2.35 (#5866)

The release package is built on Ubuntu 24.04 and needs glibc 2.39. A build that also starts on Ubuntu 22.04
(glibc 2.35) and Debian 12 (2.36) has to be made on Ubuntu 22.04, x86-64, from an empty build folder:

1. Its GCC 11, G++ 11 and GNU Make 4.3 are new enough. Install the [desktop packages](#prerequisites) before
   configuring SDL. Its Python isn't: install CPython 3.14 or 3.15 beside it, for example with
   [uv](https://docs.astral.sh/uv/) (`uv python install 3.14`), and make a virtual environment of it.
2. Build both pinned SDL libraries there, with the vendored FreeType and HarfBuzz, then the player and the
   showcase games.
3. Check the staged folder: `python tools/linux_portable.py --check-bin dist/bin`.

The check prints the newest version of each family that every ELF file needs, and fails above `GLIBC_2.35`,
`GLIBCXX_3.4.30`, `CXXABI_1.3.13` or `GCC_12.0.0`, the versions that both systems have. It reads the version
references of `objdump -p`, so it also sees what only the loader needs; `objdump -T FILE` names the single symbols
marked `*UND*`. glibc, its loader, libstdc++ and libgcc stay the system's own. A build made on Debian 12 can still
need more than Ubuntu 22.04 has.

### Run paths and moving an install (#306)

The player and the showcase demos record their SDL3 search as `$ORIGIN`-relative run paths, never
as a folder of the machine that built them (`readelf -d` shows `RUNPATH`):

| Executable | Run path | Looks for `libSDL3.so.0` (and `libSDL3_ttf.so.0`) |
| --- | --- | --- |
| `bin/nakagawa_player` | `$ORIGIN` | beside itself, in `bin/`, where `tools/stage_install.py` puts them (the folder that holds the DLLs on Windows) |
| `bin/demos/packages/<disc id>/<demo>` | `$ORIGIN/../../..` | `bin/`, three folders up |

A copy of the install in another folder therefore finds them with no `LD_LIBRARY_PATH` wrapper. A
build run from its build folder finds a system SDL3 through the loader's own search, as before.
CMake builds can add one folder for an SDL3 outside that search with
`-DNK_PLAYER_EXTRA_RUNPATH=<folder>` (such a binary is not relocatable); the Makefile variables are
`PLAYER_RUNPATH_ORIGIN` and `RUNTIME_RUNPATH_ORIGIN`.

`python3 tools/stage_install.py --dest <folder>` stages the libraries into `bin/`, so the install
also starts on a machine with no SDL3 (Ubuntu 24.04 packages none). It reads the `DT_NEEDED` names
of `libSDL3.so.0` and `libSDL3_ttf.so.0` (the player loads the second with `SDL_LoadObject`, beside
itself first), recursively, and copies each library that is not the host's as a regular file under
its soname, never as a link. The host's libraries stay the host's: the C library family and its
loader, `libgcc_s.so.1`, `libstdc++.so.6` and the Vulkan loader `libvulkan.so.1`
(`host_library_patterns` in `assets/third_party_components.json`). Each root comes from its
override (`SDL3_SO`, `SDL3_TTF_SO`: the exact file) or the first of these folders that holds it:
`pkg-config --variable=libdir` of `sdl3` and `sdl3-ttf`, `/usr/local/lib`, `/usr/local/lib64`,
`/usr/lib/<gcc -print-multiarch>`, `/usr/lib64`, `/usr/lib`. A library that resolves to no file
(`RUNTIME_LIBRARY_UNRESOLVED`), whose soname is not the name it was found under
(`RUNTIME_LIBRARY_SONAME_MISMATCH`) or that has no licence record
(`RUNTIME_LIBRARY_LICENCE_RECORD_MISSING`) stops the staging. So does a library that is not the
release its record describes, because the notices name that release and its source revision. SDL3's
release is read from its own bytes: the `SDL_GetRevision` string it carries (`SDL-3.4.22-4efb4a0`),
read from the file, never by running it. When the name of the file the soname resolves to also
names a release (`libSDL3.so.0.4.22` is SDL 3.4.22), the two must agree. SDL3_ttf carries no
release string, so its release is read only from that file name (`libSDL3_ttf.so.0.2.2` is
SDL_ttf 3.2.2), and a file of another release renamed to that name is not detected. A different
release is `RUNTIME_LIBRARY_VERSION_MISMATCH`; an SDL3 with no revision string or more than one, or
an SDL3_ttf file whose name carries no release, is `RUNTIME_LIBRARY_VERSION_UNKNOWN`. Build the
pinned SDL3 and SDL3_ttf as above, or point
`SDL3_SO` and `SDL3_TTF_SO` at them. `bin/` also gets
`THIRD_PARTY_NOTICES/` (the SDL_ttf built as above carries FreeType, HarfBuzz, plutosvg and
plutovg inside it, and each has its notice) and `runtime-manifest.json`, the size, SHA-256 and
`DT_NEEDED` of the player and each library, with the host's libraries listed under
`host_libraries`. `python3 tools/stage_runtime_dlls.py --target <folder>/bin --verify-runtime-manifest`
checks an install against it. `showcase.py audit` (part of `make showcase-linux`) refuses a demo
executable whose run path is absolute or lacks `$ORIGIN/../../..`, and the CTest
`player_run_path_audit` refuses an absolute run path in the player. The installed copy of each
showcase package drops the build's own files (dependency files, objects, the link map) and keeps the
runtime files and the generated C that `nk_add_title_runtime` compiles, so no file in a demo folder
names the folder that built it; the build folder under `NK_SHOWCASE_BUILD_ROOT` stays whole. The
audit reads both `RUNPATH` and `RPATH`; which of the two a link writes is the linker's default
(Ubuntu's writes `RUNPATH`).

### Makefile title-configured HLE selftests

`make CC=gcc hle-title-selftest` runs the production-HLE harness under the generic and both fixture
title configurations; hosted `native_tools` runs it too.

### Python test suites

```bash
PYTHONPATH=tools python -m unittest tools.test_vulkan_sdk
PYTHONPATH=tools python -m unittest tools.test_build_system_parity
python tools/lint_docs.py
```

## Limits

| Gate | Status | Issue |
| --- | --- | --- |
| Consumer ISO compatibility | The automated Linux CMake/player and runtime gates use only the source-owned TEST00007/TEST00008 showcase fixtures. One title has been imported, built and run through its scripted route from a test build of the player archive without a display; other games are untested. | #306 |
| Interactive SDL3/Vulkan presentation | The showcase smoke uses dummy video/audio drivers and checks headless output. It does not establish a Linux device, desktop session or display support matrix. A window, GPU presentation, sound and controllers on a real desktop are unreported, so the player archive is Experimental ([what to check](SETUP.md#linux-x64-archive-experimental)). | #306 |
| Python suites that call `git` | `tools/test_lint_docs.py`, `tools/test_publication_policy_gate.py`, and `tools/publish_audit.py` use `git` on the checkout. They work in an ordinary Linux clone; they fail in a Windows checkout opened from WSL, because its worktree paths are Windows paths. Never set `GIT_DIR` to work around it. | #306 |
| Full `python -m unittest discover -s tools` | Takes over an hour on one machine ([`CONTRIBUTING.md`](../CONTRIBUTING.md#contributing-without-a-game-disc)); CI splits it into shards. Run the focused suites above while developing. | #306 |

## See also

- [`SETUP.md`](SETUP.md) — Windows development baseline.
- [`PLATFORM_PORTABILITY.md`](PLATFORM_PORTABILITY.md) — portability plan and the
  host-neutral object gate.
- [`CI.md`](CI.md) — hosted CI routes (the Linux native job builds the CMake player,
  runs CTest and the showcase headless gates, and runs `make CC=gcc native-core-tests`).

<!-- issue-links: #306 -->
