# Credits and upstream lineage

Nakagawa Recomp began as a fork of [sal063's PSP Recompilation Project](https://github.com/sal063/PSP-recompilation-project), a GPL-2.0-or-later PSP static-recompiler toolkit. That project is the immediate upstream for substantial portions of Nakagawa's recompiler, runtime, renderer, reference interpreter, and tooling.

Nakagawa has since substantially extended and modified that codebase. This repository does **not** claim clean-room or independently originated recompiler lineage.

## Primary upstreams

- **PSP Recompilation Project — sal063 / psp-recomp authors** — GPL-2.0-or-later. Immediate upstream and original basis of this repository. The upstream attribution document is preserved at [`third_party/licenses/SAL063_CREDITS.txt`](third_party/licenses/SAL063_CREDITS.txt). sal063 is also credited for the ideas of reading DDS images from texture packs ([`src/rt/texrepl_dds.c`](src/rt/texrepl_dds.c)) and of drawing pack images of any size with their mip levels. No code is taken for either: the DDS decoder is written from Microsoft's published format description.
  The idea of comparing two traces at function entries is also sal063's; no code was taken for it.
- **PPSSPP — Henrik Rydgård and contributors** — GPL-2.0-or-later plus its own third-party notices. A significant part of the immediate upstream itself derives from, ports, or models PPSSPP subsystems; Nakagawa also retains and extends some of that downstream lineage. The per-file lineage is in [`src/rt/PROVENANCE.md`](src/rt/PROVENANCE.md).

## Other upstreams

- **Yakumo — TeamGDB** — MIT. Yakumo's automatic fast loading and presentation pacing inspired Nakagawa's
  project-written detector for silent disc loads, and its texture packs the search for a pack in the folders emulators
  keep them in and the count of its missing images. The three encryption modes of PSP saves in
  `src/core/nk_psp_savecrypt.c` ([provenance](src/core/PROVENANCE.md)) are translated from its `savedata_crypto.cpp`
  (Copyright (c) 2026 PSPRecomp contributors, Copyright (c) 2026 Yakumo contributors).
  Two ideas for drawing pictures between two frames ([`src/rt/ge_interp.c`](src/rt/ge_interp.c)) come from Yakumo
  (`frame_interpolation.cpp` and `frame_interpolation.hpp` at
  [revision `14f14d2a`](https://github.com/TeamGDB/Yakumo/tree/14f14d2ae33c1066c7ec445b781f5eadab26787d)): use one
  camera for the whole frame, the one most of the picture shares, and limit how far a single object may move. We wrote
  the code ourselves and took no line.
  Its caller-naming write
  watches, its per-entry count of interpreted instructions, its live debug commands, its confirm-button setting and its
  mapping wizard inspired Nakagawa's own; no code was taken for those. [Upstream revision `0a506b81`](https://github.com/TeamGDB/Yakumo/tree/0a506b81af44f4c70a3a197e81795891f5567968).
  Ideas for the Vulkan renderer come from the same revision, written anew for Nakagawa's own GE rules with
  no code taken: pipelines without a discard for draws that can drop no pixel, a check of the GPU at start
  that falls back to the software renderer, and pipelines made ahead from a saved list of keys.
  The same revision gave us ideas for checking release archives, for two kinds of code checks, and for the notes on
  testing, packaging and Steam Input on Steam Deck. We read its
  [ad hoc server](https://github.com/TeamGDB/Yakumo/tree/0a506b81af44f4c70a3a197e81795891f5567968/profiles/mhp3rd/host/adhoc)
  (GPL-3.0-or-later with the Classpath exception) only to compare how a lobby behaves.
  [We took no code for any of this](https://github.com/Jstar269/nakagawa-recomp/issues/2575).
- **psprecomp — sp00nznet** — MIT. Its write-watch context inspired Nakagawa's; no code was taken.
  [Upstream revision `5ca18fac`](https://github.com/sp00nznet/psprecomp/tree/5ca18fac1691a4a7b40ae683dabdf72a5703d2b8).
- **Ridge Racer PSP Static Recomp — SpeedyJustice2** — idea only, no code taken: the power state and refresh rate
  in a problem report. The notes and code of its beta 1.1, 1.2 and 1.4 also led us to check replay timing at odd
  update counts, game logic above 60 Hz, movie sound buffers and palettes in framebuffer columns 480–511.
  [Upstream revision `42f4de75`](https://github.com/SpeedyJustice2/Ridge-Racer-PSP-Static-Recomp/tree/42f4de75b3955465309557dc7007753dee1a2090).
- **FFmpeg n4.4 — the FFmpeg developers** — LGPL-2.1-or-later. The ATRAC3 and ATRAC3+ decoder subsets in [`src/rt/atrac3p/`](src/rt/atrac3p/) and the H.264 video decoder subset in [`src/rt/h264_ffmpeg_sub/`](src/rt/h264_ffmpeg_sub/); two imported ATRAC files also carry a MIPS Technologies, Inc. BSD-3-Clause notice.
- **pspdecrypt — John Kelley (John-K) and contributors** — GNU GPL version 3, pinned at
  `c156627db7634d395c380c0a9589130f603307fc`. The ported `~PSP` container, KIRK, AES, SHA-1 and KL4E/KL3E code of the
  built-in game decryption in [`src/core/`](src/core/PROVENANCE.md); its KIRK engine is Draan's KIRK-ENGINE
  (GPL-3.0-or-later).
- **PPSSPP game key tables** — the built-in game-decryption tables in
  `src/core/nk_psp_builtin_keys.c` ([provenance](src/core/PROVENANCE.md)) are taken from PPSSPP at
  `b4386554795949491a26e51b7d74082bb9b2470f` (`Core/ELF/PrxDecrypter.cpp`, GPL-2.0-or-later, and
  `ext/libkirk/kirk_engine.c`, KIRK-ENGINE by Draan, GPL-3.0-or-later), with no key for the kernel, VSH,
  updater, Media Engine or system-menu tags on Nakagawa's refusal list.
- **PPSSPP updater font reader — PPSSPP Project and Draan** — the Experimental
  [fonts-only reader and its two tables](src/core/PROVENANCE.md) adapt PPSSPP revision
  `22ceb12c0afa96a801a48feb4f9f69bcbb986d19`. The record and package formats follow
  `docs/PsarFileFormat.md`, `Core/Util/PSARUnpack.cpp` (Copyright (c) 2026- PPSSPP Project) and
  `Core/ELF/PBPReader.h` (Copyright (c) 2013- PPSSPP Project). The block recipe
  `psar_updater_key` comes from `Core/ELF/PrxDecrypter.cpp` (all GPL-2.0-or-later).
  The header table `psar_demangle_key` comes from Draan and contributors' KIRK-ENGINE
  in `ext/libkirk/kirk_engine.c` (GPL-3.0-or-later).
- **PPSSPP PSN image reader** — the PSN UMD image (NPUMDIMG) reader in [`src/core/`](src/core/PROVENANCE.md) is
  adapted from PPSSPP at `b4386554795949491a26e51b7d74082bb9b2470f`: the DRM BB MAC and cipher from
  `ext/libkirk/amctrl.c` (amctrl.prx reverse engineering by tpu), the LZRC decoder from
  `Core/FileSystems/tlzrc.cpp` (based on benhur's code, rewritten by tpu; Copyright (c) 2012- PPSSPP Project,
  GPL-2.0-or-later) and the block reader from `Core/FileSystems/BlockDevices.cpp` (GPL-2.0-or-later).
- **PPSSPP disc PGD reader** — [the reader and header checks](src/core/PROVENANCE.md) adapt tpu's
  `ext/libkirk/amctrl.c` and `amctrl.h` in PPSSPP at `9e430c9729d2c0db6aeb0563d662a6f2c5a7a209`
  (GPL-2.0-or-later, adapted under GPL-3.0-or-later).
- **PPSSPP SAS envelope** — the sceSasCore voice envelope (ADSR) model in `src/rt/sas_envelope.h` ([provenance](src/rt/PROVENANCE.md)) is adapted from PPSSPP at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HW/SasAudio.cpp`, `Core/HW/SasAudio.h` and `Core/HLE/sceSas.cpp`, Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later).
- **PPSSPP ATRAC3+ refill behavior** — the `sceAtracDecodeData` refill result in `src/rt/hle_audio_codec.c` ([provenance](src/rt/PROVENANCE.md)) follows PPSSPP at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HLE/AtracCtx2.cpp`, `Core/HLE/sceAtrac.cpp` and `Core/HLE/ErrorCodes.h`, GPL-2.0-or-later). The refill result is PPSSPP-derived, not PSP-measured.
- **PPSSPP sceAtrac output channels** — the stereo output of a mono track set without a `sceAtracSetMOut*` call in `src/rt/hle_audio_codec.c` ([provenance](src/rt/PROVENANCE.md)) follows PPSSPP at `22ceb12c0afa96a801a48feb4f9f69bcbb986d19` (`Core/HLE/sceAtrac.cpp`, `Core/HLE/AtracCtx2.cpp` and `Core/HW/Atrac3Standalone.cpp`, Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later). It is PPSSPP-derived, not PSP-measured.
- **PPSSPP system clock conversions** — the `sceKernelSysClock2USec` and `sceKernelSysClock2USecWide` arithmetic in `src/rt/hle_kernel_time.c` ([provenance](src/rt/PROVENANCE.md)) follows PPSSPP at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HLE/sceKernelTime.cpp`, Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later). It is PPSSPP-derived, not PSP-measured, except the one measured Wide call.
- **PPSSPP MP3 low-level decode** — the `sceMp3LowLevelInit` and `sceMp3LowLevelDecode` contract in `src/rt/hle_audio_codec.c` ([provenance](src/rt/PROVENANCE.md)) follows PPSSPP at `0028f30da6784570264a41ef6cce1c3963692ea7` (`Core/HLE/sceMp3.cpp`, Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later). It is PPSSPP-derived, not PSP-measured; the frames are decoded by minimp3.
- **pataport — Alessio Giacobbe (AlessioGiacobbe) and the pataport contributors** — GPL-3.0-or-later. pataport is a port built on Nakagawa Recomp, pinned at `8c47d59a93d52e25e4611635311ae8b0e7428bd5`. From it:
  - **The in-window message dialog, by Danilo Civati (CDanilo25).** Its state machine in `src/rt/msgdialog_overlay.c` ([provenance](src/rt/PROVENANCE.md)) and `src/rt/msgdialog_overlay.h` with its selftest `tests/native/msgdialog_overlay_selftest.c` is imported byte-identical. Adapted in part from those files: the savedata list chooser and dialog session in `src/rt/dialog_ui.c` and `src/rt/dialog_ui.h` (their API shape and pad handling) and the test `tests/native/dialog_ui_selftest.c` (its check harness). Copied or adapted from his changes to the runtime: the way the dialog stays running until the person answers, takes the pad and the window's keys and refuses the pause, in `src/rt/hle_utility.c`, `src/rt/hle_route.c`, `src/rt/gui.c`, `src/rt/recomp.h`, `src/rt/sched.c` and `mk/selftests.mk`.
  - **The message's 512-byte bound, by Alessio Giacobbe**, adapted in `src/rt/hle_utility.c`.
  - **The idea of changing the render scale while a game runs**, from pataport's `gegpu_set_render_scale` at `a4278f88ae6590125de2413cc25870a6c3537f51`. The code here is this project's own and imports none of it.
- **JPCSP — the jpcsp authors** — GPL-3.0-or-later. The Media Engine video boundary (sceVideocodec, sceMpegbase) in `src/rt/hle_videocodec.c` ([provenance](src/rt/PROVENANCE.md)) is adapted from JPCSP at `00ac4d6daedd89c0492093ae83fb0d3d819af414` (`sceVideocodec.java`, `sceMpegbase.java`, `SceMp4AvcCscStruct.java`, `mediaengine/MEMemory.java` and `mediaengine/MEEmulator.java`); none of JPCSP's Media Engine code emulation is used. The sceAudiocodec handlers in the same file also take the ATRAC3plus work-area words from JPCSP's `sceMeAudio.java` and `sceAudiocodec.java`.
- **uOFW — the uOFW team** — MIT. The sceAudiocodec wrapper checks in `src/rt/hle_videocodec.c` ([provenance](src/rt/PROVENANCE.md)) (codec range, EDRAM words and error codes, the output-size rule) are adapted from uOFW at `28306bb5bd4fcdcc0c1d469bf1f3bdb885dde3e9` (`src/kd/avcodec/audiocodec.c`, Copyright (c) 2011, 2012 The uOFW team).
- **PPSSPP texture replacement** — the quick texture hash and the replacement-pack key and lookup order in [`src/rt/texrepl.c`](src/rt/texrepl.c) are translated from PPSSPP at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`GPU/Common/TextureDecoder.cpp`, `GPU/Common/TextureReplacer.cpp` and `GPU/Common/TextureCacheCommon.cpp`, Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later), and its hash range limits from PPSSPP 2.0 at `30ac244e064748164c2ea4a135a597761aa1ab63` (`GPU/Common/TextureReplacer.cpp`, same copyright and licence); the texture pack layout is PPSSPP's.
- **Lord of Apocalypse Recompiled — Khagatai** — the idea of replacing textures the game mip-maps, from commit `f4ee13018a05025781e83e9d681541bab55966fc`. No code is taken.
- **PPSSPP ad hoc server** — the lobby of the in-process ad hoc medium in `src/core/nk_adhoc_net.c` ([provenance](src/core/PROVENANCE.md)) and the lobby of Local play's LAN host in `src/core/nk_adhoc_lan_host.c` are translated from PPSSPP at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HLE/proAdhocServer.cpp`, Copyright (c) 2014- PPSSPP Project, GPL-2.0-or-later; PPSSPP's port of Coldbird's aemu ad hoc server), and the relay codec's login checks and port offset in `src/core/nk_adhoc_relay.c` come from the same file and `Core/HLE/sceNetAdhoc.cpp` (Copyright (c) 2013- PPSSPP Project) at that revision.
- **PPSSPP online ad hoc HLE** — the opt-in online `sceNetAdhoc*`, `sceNetAdhocMatching*`, and `sceNetAdhocctlJoin`/`GetAddrByName`/`GetNameByAddr` tier in `src/rt/hle_network.c` ([provenance](src/rt/PROVENANCE.md)) is adapted (`derived-translated`, conveyed as GPL-3.0-or-later) from PPSSPP at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HLE/{ErrorCodes.h,NetAdhocCommon.h,proAdhoc.h,proAdhoc.cpp,sceNetAdhoc.h,sceNetAdhoc.cpp,sceNetAdhocMatching.h,sceNetAdhocMatching.cpp,AdhocTransportRelay.cpp}`, GPL-2.0-or-later), keeping PPSSPP's upstream credit to Coldbird's aemu code (`http://code.google.com/p/aemu/`).
- **PPSSPP ad hoc relay transport and default server** — `src/core/nk_adhoc_relay_client.c` ([provenance](src/core/PROVENANCE.md)) (`derived-translated`, conveyed as GPL-3.0-or-later) adapts the eager PTP listener backlog (`RelayBacklog`, `fillRelayBacklog`, `closeRelayBacklog`) and three-way connect state (`RelayTransport::PtpConnect`, `RelayTransport::PtpConnectPoll`) from PPSSPP `Core/HLE/AdhocTransportRelay.cpp` (Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later) at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6`, without using any `aemu_postoffice` source code; the shipped server `socom.cc` in `src/core/nk_adhoc_relay.c` is PPSSPP's default ad hoc server (`Core/Config.cpp`, and the first entry of `assets/adhoc-servers.json`) at the same revision. The Online play server picker reads PPSSPP's public ad hoc server list in its `assets/adhoc-servers.json` form, and the copy shipped in `src/player/adhoc_servers.c` is the name, host, location and `data_mode` of that file's relay entries at the same revision; offering only `data_mode` `AemuPostoffice` servers is a reading of PPSSPP's `Core/HLE/sceNetAdhoc.cpp` (PPSSPP-derived, not PSP-measured).
- **PPSSPP CWCheat engine** — the cheat file reader, the decode of each code form and the applier in `src/core/nk_cheats.c` ([provenance](src/core/PROVENANCE.md)) and `src/core/nk_cheats.h` are translated from PPSSPP at `c437463bc5cb78a0236312ad23f9c3b56fb9ae67` (`Core/CwCheat.cpp` and `Core/CwCheat.h`, GPL-2.0-or-later; neither carries a notice of its own, so the files here carry the notice of PPSSPP's source files, Copyright (c) 2012- PPSSPP Project, as `Core/Core.cpp` has it at that revision). Their behaviour is PPSSPP-derived, not PSP-measured. The check made when a file is read, the refusal of writes into translated code and the whole-or-nothing apply are this project's own.
- **aemu_postoffice — Kethen** — the ad hoc relay protocol that `src/core/nk_adhoc_relay.c` encodes, at commit `02abf18fd161a1639d9f93c48c4c46638c7c6d15` (GPL-3.0-only for its packet headers and server, GPL-3.0-or-later for its PRO ONLINE files); the codec follows its packet layouts and limits, and no code is imported. The codec's login checks, the product-code check included, are PPSSPP's (`login_user_data`), not aemu_postoffice's.
- **minimp3 — lieff (Lion) and contributors** — CC0-1.0 public-domain dedication. The MPEG audio decoder header in [`src/rt/minimp3/`](src/rt/minimp3/), pinned to upstream commit `ea99364f61c14656440e8d77e9c233ccf3124633` with two later upstream security lines as LOCAL DELTA; it backs the `sceMp3` library.
- **OpenXR-SDK headers — The Khronos Group Inc.** — Apache-2.0 OR MIT. The OpenXR C headers (`openxr.h`, `openxr_platform.h`, `openxr_platform_defines.h`) in [`src/rt/xr/openxr/`](src/rt/xr/openxr/PROVENANCE.md), pinned to tag `release-1.1.65` (commit `24a1f2b92d212501a2b1b8d30ffd53abf55fcfa8`) and kept byte-identical; they type the optional VR module, which loads the OpenXR loader at run time.
- **Clay — Nic Barker** — zlib. The layout library in [`third_party/clay/`](third_party/clay/).
- **Portable Snippets — Evan Nemerson** — CC0-1.0 (public domain). The overflow-checked arithmetic header in [`third_party/portable-snippets/`](third_party/portable-snippets/).
- **AMD FidelityFX SDK (FSR 1) — Advanced Micro Devices, Inc.** — MIT. EASU and RCAS, the optional presentation upscaler (`SR_PRESENT_UPSCALE=fsr1`), in [`third_party/fidelityfx_sdk/`](third_party/fidelityfx_sdk/): FSR 1 and the `ffx_core` headers from FidelityFX SDK v2.4.0 (commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`), and the GLSL portability header `ffx_core_glsl.h` from FidelityFX SDK v1.1.4 (commit `c6efa6bf7f2027b3ec94f28578bb5965eabb9e55`), the last release that ships one. Every file is imported byte-identical.
- **Anime4K — bloc97** — MIT. The CNN x2 (M) upscaler, the optional movie upscaler (`SR_MOVIE_UPSCALE=anime4k`), in [`third_party/anime4k/`](third_party/anime4k/), pinned to upstream commit `4029bf701ecaa15f163cdc49cffe5501c1acf410` (v4.0.1) and kept byte-identical; `tools/anime4k_port.py` wraps its passes as the compute shaders `src/rt/gpu_sdl3vk/shaders/anime4k_cnn_x2_m_*.comp`.
- **dr_libs (dr_wav) — David Reid** — public domain (Unlicense), elected from its Unlicense or MIT-0 choice. The WAV writer selftests use, in [`third_party/dr_libs/`](third_party/dr_libs/).
- **libchdr — Romain Tisserand, Aaron Giles and contributors** — BSD-3-Clause, pinned at
  `47d794151b2b64f6aba60304e6480f4f5a2bc24b`, with the codecs it carries: miniz 3.1.2 (RAD Game Tools, Valve Software,
  Rich Geldreich; MIT), the Zstandard 1.5.7 decompressor (Meta Platforms; BSD-3-Clause), the LZMA SDK decoder
  (Igor Pavlov; public domain) and dr_flac (David Reid; public domain, Unlicense elected). It reads CHD disc images
  when the player expands them at import, in [`third_party/libchdr/`](third_party/libchdr/PROVENANCE.md).
- **xBRZ 1.9 — Zenju** — GPL-3.0, with the author's linking exception kept unchanged. The pixel-art scaler behind
  Ace Mode's texture scaling, translated from C++ to C (a LOCAL DELTA, checked against the upstream release's output)
  in [`third_party/xbrz/`](third_party/xbrz/PROVENANCE.md).
- **AMD FidelityFX SDK (FSR 3) — Advanced Micro Devices, Inc.** — MIT. The FSR 3.1.6 upscaler's eight compute passes,
  frame generation's seventeen (frame interpolation and optical flow) and the headers they include, from FidelityFX
  SDK v2.4.0 (commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`), in
  [`third_party/fidelityfx_sdk/`](third_party/fidelityfx_sdk/PROVENANCE.md): each file is on the SDK's MIT list, which
  [`LICENSE-AMD.md`](third_party/fidelityfx_sdk/LICENSE-AMD.md) carries, and is imported byte-identical, except three
  headers with recorded local changes. The C host in `src/rt/fsr3_host.c`, `src/rt/fsr3_jitter.c`,
  `src/rt/fsr3_fg_host.c`, `src/rt/gpu_sdl3vk/fsr3_pass.c` and `src/rt/gpu_sdl3vk/fsr3_fg_pass.c` is translated from
  the SDK's C++ and keeps AMD's notice.
- **Monocypher 4.0.3 — Loup Vaillant, Michael Savage, Fabio Scotoni and contributors** — dual BSD-2-Clause or
  CC0-1.0; the project uses it under CC0-1.0. The Ed25519 signature check in
  [`third_party/monocypher/`](third_party/monocypher/).
- **rcheevos 12.5.0 — RetroAchievements.org and contributors** — MIT. RetroAchievements' C library for opt-in
  achievements ([#1316](https://github.com/Jstar269/nakagawa-recomp/issues/1316)), in
  [`third_party/rcheevos/`](third_party/rcheevos/PROVENANCE.md). Its MD5 (`src/rhash/md5.c`, `md5.h`) is
  L. Peter Deutsch's (Aladdin Enterprises), under the zlib licence.
- **PSPSDK / PSPDEV contributors** — BSD-family notices for public ABI definitions and source-owned fixtures ([`third_party/licenses/PSPSDK.txt`](third_party/licenses/PSPSDK.txt)).
- **PSPSDK sample programs — Jesper Svennevid, Donour Sizemore, James Forshaw, John Kelley, Marcus R. Brown, Frank Buss, weltall, InsertWittyName and adresd** — BSD-3-Clause. The public homebrew corpus ([#2144](https://github.com/Jstar269/nakagawa-recomp/issues/2144)) pins the sample inputs to the PSPDEV release or to one PSPSDK commit. Source and build products stay outside the tracked tree ([`tests/fixtures/homebrew_corpus/PROVENANCE.md`](tests/fixtures/homebrew_corpus/PROVENANCE.md)).
- **SDL, SDL_ttf and their dependencies** — staged beside the player with their licence texts (listed in [`NOTICE.md`](NOTICE.md)).
- **stb_image 2.34 — Sean Barrett** — public domain (Unlicense), the alternative to MIT that upstream offers. The PNG
  decoder in [`third_party/stb/`](third_party/stb/), for the player's prompt glyphs, the disc art read from your own disc
  and, when you turn on cover art, the cover downloaded from `thumbnails.libretro.com`.
- **libretro-thumbnails — the libretro project and its volunteers** — the source of the cover images the player downloads from
  `thumbnails.libretro.com` when you turn on cover art. Its README credits MobyGames, Fandom and volunteer contributors; it states no
  licence. The images are the publishers' artwork, fetched to your computer when you ask and never redistributed by this project.
- **CWCheat-Database-Plus — Saramagrean** — the community database offered by the opt-in
  [cheat download](docs/SETUP.md#network-use). Its README states no licence and credits the PPSSPP forum,
  GameHacking, LunaMoo and others as its sources. The database is never committed or shipped with the project.
- **stb_vorbis 1.24 — Sean Barrett** — public domain (Unlicense), the alternative to MIT that upstream offers. The Ogg
  Vorbis decoder for the optional launcher music, in [`third_party/stb/`](third_party/stb/PROVENANCE.md).
- **"Chill lofi inspired" — omfgdude ([OpenGameArt](https://opengameart.org/content/chill-lofi-inspired))** — CC0-1.0.
  The optional launcher music, `ChillLofi.ogg` as its author uploaded it, in
  [`assets/music/launcher/`](assets/music/launcher/PROVENANCE.md).
- **Kenney "Input Prompts" and "Interface Sounds" — Kenney Vleugels ([kenney.nl](https://kenney.nl))** — CC0-1.0. The
  launcher's button prompt glyphs and its optional launcher sounds, in [`third_party/kenney/`](third_party/kenney/).
- **Redump PSP datfile — the Redump project ([redump.info](https://redump.info/))** — the list of PSP disc dumps
  (names, disc IDs, sizes and CRC32, MD5 and SHA-1 hashes) the disc check compares images with, in
  [`assets/redump/`](assets/redump/PROVENANCE.md): Redump's datfile of 2026-11-12 16-02-53, fetched 2026-11-12 and
  kept byte for byte. Redump's About page (<https://redump.info/about>, read 2026-11-12) says of its data: "This
  information is considered public domain to be used however people see fit - whether you are a researcher,
  academic, organization, or simply an individual verifying the data for your own media."
- **SPDX 2.3 JSON schema — the Linux Foundation and its contributors (the SPDX project)** — CC-BY-3.0 (Creative
  Commons Attribution 3.0 Unported). The official schema from [spdx/spdx-spec](https://github.com/spdx/spdx-spec),
  tag `v2.3` (commit `aadf3b0b8dbbabdb4d880b0fc714255fea436ff7`), kept byte-identical with its `LICENSE` in
  [`third_party/spdx/`](third_party/spdx/PROVENANCE.md); the SBOM tests check generated SPDX documents against it.
  Copyright © 2010-2022 Linux Foundation and its Contributors.
- **NIST ACVP SLH-DSA test vectors — the National Institute of Standards and Technology** — NIST's terms in the
  [ACVP-Server](https://github.com/usnistgov/ACVP-Server) README: software developed by NIST employees is not
  subject to copyright protection within the United States, copies keep NIST's notice intact, modified works say
  what changed and when, and NIST is acknowledged as the source. The SLH-DSA-SHA2-128s known answers that
  `tests/native/test_nk_sig.c` checks the update verifier against come from revision
  `c719d09ba78c58c8a2083f0967c23fafb2e088bc`, in
  `gen-val/json-files/SLH-DSA-{keyGen,sigGen,sigVer}-FIPS205/internalProjection.json`. Changed 2026-12-07: a subset of cases is kept, most signatures only as their
  SHA-256 and a modified signature as the one byte NIST changed. Nothing of it is in the player.
- **Inno Setup 7.1.1 — Jordan Russell and Martijn Laan** — the Inno Setup License (a permissive, no-copyleft licence; text pinned by hash in [`assets/upstream/innosetup.lock.json`](assets/upstream/innosetup.lock.json)). A build tool for the Windows installer, not vendored: `tools/build_installer.py` runs the user's own pinned copy. The installer's `Setup.exe` embeds Inno's unmodified loader, whose copyright notice and web addresses stay intact.
- **LLVM 23.1.8 — the LLVM Project** — Apache-2.0 WITH LLVM-exception. clang, lld, compiler-rt builtins, libunwind,
  libc++abi and libc++, built by `tools/android_toolchain.py` from the pinned release tarball for the on-device C
  toolchain of the Android build ([`android/toolchain/`](android/toolchain/PROVENANCE.md)). Not vendored.
- **GNU make 4.4.1 — the Free Software Foundation** — GPL-3.0-or-later. Built by `tools/android_toolchain.py` from the
  pinned release tarball for the same toolchain. Not vendored.
- **CPython 3.15.3 — the Python Software Foundation** — PSF-2.0. The official Android release's `libpython3.15.so`,
  its bundled OpenSSL 3.5.10 (Apache-2.0) and SQLite 3.53.4 (public domain) libraries, the bzip2 1.0.8 (bzip2-1.0.6
  licence), XZ Utils 5.4.6 (liblzma, public domain) and Zstandard 1.6.0 (BSD-3-Clause) code in its `_bz2`, `_lzma` and
  `_zstd` modules, and its standard library, shipped unchanged in the Android build's toolchain, with the licences listed in
  [`android/toolchain/PROVENANCE.md`](android/toolchain/PROVENANCE.md). Not vendored.
- **LLVM, MSYS2 UCRT64 build — the LLVM Project** — Apache-2.0 WITH LLVM-exception in MSYS2's metadata. The opt-in
  LLVM IR backend (`CODEGEN_BACKEND=llvm`, [#330](https://github.com/Jstar269/nakagawa-recomp/issues/330)) runs the
  developer's own `clang` and `llvm-link`. This backend ships no LLVM tools or libraries
  ([`docs/LLVM_BACKEND.md`](docs/LLVM_BACKEND.md#third-party-toolchain-licence-provenance-and-security)).
- **Android Open Source Project, `android-17.0.0_r2`** — bionic's headers, crt sources and symbol files (BSD-style
  and Apache-2.0; the kernel uapi headers GPL-2.0-only WITH Linux-syscall-note), and the liblog, libandroid and
  libvulkan symbol files and `android/log.h` (Apache-2.0), read by `tools/android_sysroot.py` to build that
  toolchain's sysroot. **Khronos Vulkan-Headers v1.4.372** — Apache-2.0 OR MIT, the sysroot's Vulkan headers. None is
  vendored; the pins and SHA-256 values are in [`android/toolchain/`](android/toolchain/PROVENANCE.md).
- **Font fixtures** — Gudea (Agustina Mingote), Gowun Dodum (The Gowun Dodum Project Authors), M+ 1p (The M+ Project Authors) and Liberation Sans and Liberation Serif 2.1.5 (Google Corporation and Red Hat, Inc.; Reserved Font Names Arimo, Tinos, Cousine and Liberation), all SIL Open Font License 1.1 ([`tests/fixtures/fonts/`](tests/fixtures/fonts/)). The build converts Geist Regular and SemiBold (the project UI font below, `google/fonts` at `45e3d5269e4a17d823f6d84470bc084dc5ae46f6`; it reserves no font name) with Liberation Sans (regular and bold sans-serif Latin), Liberation (the other Latin faces), Gowun Dodum (Korean) and Noto Sans JP with M+ 1p (Japanese) into the project's stand-in PSP fonts; Gudea is used only by tests.

The authoritative, component-by-component provenance records are [`NOTICE.md`](NOTICE.md) and the
[`public provenance ledger`](assets/public_provenance_ledger.json).

This credits file is a discoverability aid, not a replacement for `LICENSE`, `NOTICE.md`, per-file license notices, or the third-party license files that govern redistribution. The project is dedicated to Blitzen; see the [Dedication](README.md#dedication) in `README.md`.

## Contributors

People who sent changes to Nakagawa Recomp:

- **jay23606** — Add to Steam on Linux ([#2700](https://github.com/Jstar269/nakagawa-recomp/pull/2700)). They also found
  and fixed two faults in the package build report and the key file's error codes
  ([#5304](https://github.com/Jstar269/nakagawa-recomp/pull/5304),
  [#5064](https://github.com/Jstar269/nakagawa-recomp/pull/5064)); both repairs are part of
  [#6224](https://github.com/Jstar269/nakagawa-recomp/pull/6224).
- **lasscat** — the groundwork for macOS ([#5315](https://github.com/Jstar269/nakagawa-recomp/pull/5315),
  [#5316](https://github.com/Jstar269/nakagawa-recomp/pull/5316),
  [#5317](https://github.com/Jstar269/nakagawa-recomp/pull/5317)) and the start and end calls of the MP4 library
  ([#5322](https://github.com/Jstar269/nakagawa-recomp/pull/5322)). They also found first that games built on Linux
  lacked the project's stand-in fonts ([#5321](https://github.com/Jstar269/nakagawa-recomp/pull/5321)); the repair is
  [#5517](https://github.com/Jstar269/nakagawa-recomp/pull/5517).
- **FractalEngineer** — immediate-mode drawing and the first steps for games without a profile
  ([#1757](https://github.com/Jstar269/nakagawa-recomp/pull/1757)).
- **Nitjsefnie** — the on-screen keyboard functions that return the state codes measured on a PSP
  ([#1215](https://github.com/Jstar269/nakagawa-recomp/pull/1215)); their commits are part of
  [#1219](https://github.com/Jstar269/nakagawa-recomp/pull/1219).
- **Apurvbkt** — documentation ([#1162](https://github.com/Jstar269/nakagawa-recomp/pull/1162),
  [#1212](https://github.com/Jstar269/nakagawa-recomp/pull/1212)).
- **gufernandess** — the Windows build with CMake ([#869](https://github.com/Jstar269/nakagawa-recomp/pull/869)) and
  the first FFmpeg movie decoder ([#888](https://github.com/Jstar269/nakagawa-recomp/pull/888)), from which
  [#1087](https://github.com/Jstar269/nakagawa-recomp/pull/1087) grew.

## Project UI fonts

- **Chakra Petch** — Cadson Demak — SIL Open Font License 1.1. Static 600 and 700 files come from the pinned [Google Fonts source](https://github.com/google/fonts/tree/45e3d5269e4a17d823f6d84470bc084dc5ae46f6/ofl/chakrapetch).
- **Geist and Geist Mono** — Andrés Briganti, Mateo Zaragoza, Guillermo Rauch, Evil Rabbit, José Rago, and Facundo Santana — SIL Open Font License 1.1. The shipped static weights are instances of the pinned [Google Fonts Geist source](https://github.com/google/fonts/tree/45e3d5269e4a17d823f6d84470bc084dc5ae46f6/ofl/geist) and [Geist Mono source](https://github.com/google/fonts/tree/45e3d5269e4a17d823f6d84470bc084dc5ae46f6/ofl/geistmono).
- **Noto Sans JP** — Google; upstream copyright notice credits Adobe — SIL Open Font License 1.1. The static 400 file is an instance of the pinned [Google Fonts source](https://github.com/google/fonts/tree/45e3d5269e4a17d823f6d84470bc084dc5ae46f6/ofl/notosansjp). The upstream Reserved Font Name `Source` is not used as the shipped family name.
- **Noto Sans KR** — Google; upstream copyright notice credits Adobe — SIL Open Font License 1.1. The static 400 file is byte for byte `Sans/SubsetOTF/KR/NotoSansKR-Regular.otf` of the pinned [Noto CJK release Sans2.004](https://github.com/notofonts/noto-cjk/tree/523d033d6cb47f4a80c58a35753646f5c3608a78/Sans/SubsetOTF/KR). It draws the Hangul the other fonts lack. The upstream Reserved Font Name `Source` is not used as the shipped family name.

The exact file and license hashes are in [`docs/provenance/FONT_ORIGINS.md`](docs/provenance/FONT_ORIGINS.md). These fonts are project UI assets, not game data.
