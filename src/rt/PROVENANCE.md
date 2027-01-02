# PROVENANCE.md — `src/rt/` and `src/ref/` (PPSSPP and sal063 lineage)

Runtime and reference-interpreter source that this project inherited from the
sal063 PSP Recompilation Project, a fork whose code in turn derives from PPSSPP,
plus files the project created from those. This manifest covers the 66 files
under `src/rt/` and `src/ref/` that are marked GPL-2.0-or-later, plus `rt/evf.h`,
`rt/gpu_sdl3vk/README.md` and the derived selftest `tests/native/motion_tap_selftest.c` (`src/core/PROVENANCE.md` covers the two in `src/core/`). It records what the project can
establish about their origin and states plainly what it cannot.

Related but separate manifests: `src/rt/atrac3p/PROVENANCE.md` (FFmpeg
subset), `src/rt/minimp3/PROVENANCE.md` (minimp3), `third_party/clay/PROVENANCE.md` (Clay),
`third_party/portable-snippets/PROVENANCE.md` (safe-math),
`third_party/dr_libs/PROVENANCE.md` (dr_wav), and
`assets/vfpu/PROVENANCE.json` (PPSSPP VFPU tables).

## Known gap (read this first)

The exact PPSSPP revision of every inherited file is **unknown**. These files
reached this repository through the sal063 lineage (sal063/PSP-recompilation-project
commit `da17b0e1db209206a407d097d132201e516e3855`, 2026-06-14), the first public
Nakagawa history begins with the sanitized export `bf21bdec` (2026-08-11), and
neither sal063's tree nor its credits file records which PPSSPP revision each
file was translated from. The pin for those files is therefore recorded as
"unknown, inherited via sal063 `da17b0e`". This is not a pin and does not meet
the exact-revision rule in `AGENTS.md` section 4 for new imports. It is recorded so
that the lineage is discoverable, not to claim that the rule was met.

The one partial pin that exists is described under "Pins" below.

## Upstream sources

- Project: PPSSPP
- Repository: `https://github.com/hrydgard/ppsspp`
- Copyright: Copyright (c) 2012- PPSSPP Project and contributors
- Licence: GPL-2.0-or-later, plus PPSSPP's own third-party notices. The
  project's own code is GPL-3.0-or-later, and the packaged build, which also
  includes GPL-3.0-only parts (xBRZ and the files ported from pspdecrypt), is
  conveyed under GPL version 3; GPL-2.0-or-later permits both through its "or
  any later version" clause. Per-file
  GPL-2.0-or-later identifiers are kept unchanged (`third_party/licenses/GPL-2.0.txt`,
  `LICENSE`, `NOTICE.md`).
- Intermediate upstream: sal063/PSP-recompilation-project, GPL-2.0-or-later,
  public revision `da17b0e1db209206a407d097d132201e516e3855`. Its attribution
  document is preserved verbatim, with Nakagawa corrections, at
  `third_party/licenses/SAL063_CREDITS.txt`. No PPSSPP source tree is bundled in
  this repository.
- Import method: none by this project. The files were inherited with the
  repository. The sal063 base blob SHA of each file is recorded in the manifest so a
  reader can compare against the sal063 tree.

## Pins

| Item | Pin | Evidence |
| --- | --- | --- |
| sal063 base for all inherited files | `da17b0e1db209206a407d097d132201e516e3855` (2026-06-14, "Update README.md") | `NOTICE.md`; `third_party/licenses/SAL063_CREDITS.txt`; the commit and its tree exist on GitHub and list the files marked "sal063 base blob" below. |
| PPSSPP source of the sceMpeg port in `rt/mpeg.c` (and the mpeg wrappers in `rt/hle_mpeg.c`, from `rt/hle.c`) | `4e109dd6ae34cbcb39751bb7647d345569700161` (PPSSPP commit of 2026-05-20), file `Core/HLE/sceMpeg.cpp` | sal063's own `src/rt/mpeg.c` at `da17b0e` begins "ported from PPSSPP (Core/HLE/sceMpeg.cpp, rev 4e109dd6, GPLv2+)", and `SAL063_CREDITS.txt` repeats "rev 4e109dd6". The abbreviation was expanded to the full commit with the GitHub API; it resolves to exactly one PPSSPP commit that predates the sal063 base. This is a claim made by sal063 and has not been re-verified against the translated code. |
| Later PPSSPP behaviour adapted into the sceMpeg port in `rt/mpeg.c` and `rt/hle_mpeg.c` | `c9e2afb65fac6b43c51154471435ab7b137af32f` (PPSSPP merge of 2026-10-31): the per-stream access-unit skip mode (`streamIgnoreMap`, upstream 9c78c886e), the nine-word stream-info probe and the data-stream ES sizes, added by #1782; `caa91b54b53585811b0fd84405ea04aec72a952b` (PPSSPP merge of 2026-11-03): `sceMpegFlushStream`, added by #1991; `1772448638243242c9b1f5cd03ad3af0edc2e238` (2026-10-01, "HLE: Don't delay results in an interrupt handler"): `sceMpegCreate` returns `0x80618008` inside an interrupt handler, added 2026-11-05. All three are in file `Core/HLE/sceMpeg.cpp`. Also at `caa91b54`, file `Core/HW/MediaEngine.cpp` (`MediaEngine::loadStream`, `MediaEngine::getNextAudioFrame`): `sceMpegFlushAllStream` starts the audio and video clocks over, added 2026-12-23 (#279); the audio clock's start at the new position's first video time is this project's own model | Each adapting change names its revision in a code comment beside the behaviour. The interrupt refusal is also measured on a PSP by pspautotests `tests/intr/delays` (`delays.expected:24`), and the ringbuffer available-size refusal after `sceMpegDelete` (`0x80618009`, same date) follows pspautotests `tests/video/mpeg/ringbuffer/avail.expected:10`, which the pin already matched. A review on 2026-11-05 of the 27 upstream commits to `Core/HLE/sceMpeg.cpp` between `4e109dd6` and `5b3ddcc0628585b7b091c9a9904dba58bb4118c8` found no other change that both alters PSP-visible behaviour and is missing here, except the access-unit field values of `dd0fa10f8`, which are unmeasured and left for a PSP probe. |
| PPSSPP source of the sceMp3 adaptation in `rt/hle_audio_codec.c` (added to `rt/hle.c` 2026-10-24) | `0028f30da6784570264a41ef6cce1c3963692ea7` (PPSSPP `master` when adapted), files `Core/HLE/sceMp3.cpp` and `Core/HW/SimpleAudioDec.cpp` (`AuCtx`) | Adapted by this project under the 2026-10-20 import rule; the sceMp3 block comment (now in `rt/hle_audio_codec.c`) names the pin, keeps the PPSSPP copyright line, lists the modifications and labels the block derived-translated. The decoder behind it is minimp3 (`src/rt/minimp3/PROVENANCE.md`), not PPSSPP code. The low-level pair (`h_Mp3LowLevelInit`, `h_Mp3LowLevelDecode`, added 2026-11-26 for #2640) follows `sceMp3LowLevelInit` and `sceMp3LowLevelDecode` in `Core/HLE/sceMp3.cpp` at the same pin: a caller-chosen handle number, at most 4096 source bytes and one frame of stereo s16 per call, the bytes used and PCM bytes written, result 0. The bytes used per call follow the decoder PPSSPP bundles, FFmpeg submodule `b87f7c6d522d` (libavcodec 57.24.102), `libavcodec/mpegaudiodec_template.c` `decode_frame`: leading zero bytes plus the frame, a decoder failure or an ID3v1 tag giving no PCM; JPCSP `00ac4d6daedd89c0492093ae83fb0d3d819af414` (`sceMp3.java`, `media/codec/mp3/Mp3Decoder.java`) reports the same bytes for a frame. It is labelled `PPSSPP-derived, not PSP-measured` in the source and noted once per run for each call; its comment lists where JPCSP differs (reserved handles only, 10000 bytes, `0x80672001` on a failure), the cell left as a named stop (a frame running past the window) and the local differences (whole guest spans validated, low-level numbers kept outside the two reserved handles). |
| PPSSPP source of the SAS envelope model in `rt/sas_envelope.h` (added 2026-11-04, #1296) | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (PPSSPP `master` when adapted), files `Core/HW/SasAudio.cpp` (blob `0d5170cb97757abc0ae72a0805bdcbaead8ddf38`) and `Core/HW/SasAudio.h` (blob `bbf6677d75c0262663106cc70505b688d5040474`), class `ADSREnvelope` and the simple-envelope bitfield decoders; `Core/HLE/sceSas.cpp` (blob `bf7d901847bd88998e558da829c295998bfb9ad2`), the per-phase curve check of `sceSasSetADSRMode` | Adapted by this project under the import rule; the file header names the pin, keeps the PPSSPP copyright and licence notice, lists the modifications and labels the file derived-translated. |
| PPSSPP source of the `_sceAtracGetContextAddress` context layout in `rt/hle_audio_codec.c` (added 2026-11-12, #322) | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (PPSSPP `master` when adapted), files `Core/HLE/AtracBase.h` (`SceAtracContext`, `SceAtracIdInfo`, `AtracStatus`), `Core/HLE/AtracCtx.cpp` (`Atrac::WriteContextToPSPMem`, `Atrac::UpdateContextFromPSPMem`, `Atrac::NotifyGetContextAddress`) and `Core/HLE/sceAtrac.cpp` (`getAtrac`, which reads the context back before a call; only `loopNum` is taken back here) | Adapted by this project under the import rule; the block comment above `atrac_ctx_push` names the pin and the three files and labels the block derived-translated, and the file keeps its PPSSPP derivation and copyright lines. Only the context size, the field offsets of the info block, which runtime value each field is written from, the ID word at +0xfc and the read-back of `loopNum` were taken. The write and the `loopNum` read-back follow PPSSPP's legacy `Atrac` class; the placement follows its default `Atrac2` path, which keeps the contexts contiguous in the ATRAC module's BSS (`g_atracBSS`, `GetAtracContextAddress` and `AllocAndRegisterAtrac` in `Core/HLE/sceAtrac.cpp`). Differences, each said in the block comment: the eight contexts are one user-partition block, allocated on the first call, and a `state` the game writes is not taken back as PPSSPP takes it: any value other than the one the runtime wrote stops the run by name, since honouring it is unmeasured. So does a frame count or ring size asked of a track whose frame size is 0, and a partition that cannot hold the contexts. None of it is measured on a PSP. |
| JPCSP source of the Media Engine video boundary in `rt/hle_videocodec.c` (added 2026-11-06, #286) | `00ac4d6daedd89c0492093ae83fb0d3d819af414` (JPCSP `master` when adapted), files `src/jpcsp/HLE/modules/sceVideocodec.java`, `src/jpcsp/HLE/modules/sceMpegbase.java`, `src/jpcsp/HLE/kernel/types/SceMp4AvcCscStruct.java`, `src/jpcsp/mediaengine/MEMemory.java` and `src/jpcsp/mediaengine/MEEmulator.java`; for the sceAudiocodec half, `src/jpcsp/HLE/modules/sceAudiocodec.java` and `src/jpcsp/HLE/modules/sceMeAudio.java`. Also uOFW `28306bb5bd4fcdcc0c1d469bf1f3bdb885dde3e9` (MIT), `src/kd/avcodec/audiocodec.c` | Adapted by this project under the import rule (JPCSP is GPL-3.0-or-later, uOFW is MIT); the file header names the pin and the files, keeps JPCSP's licence notice, carries the modification line and labels the file derived-translated. Only context-word offsets and values, output words, the band-buffer allocation, the CSC struct and packet-list layouts, the pixel-mode mapping, the ME RAM map and allocation policy and the ATRAC3plus work-area words were taken from JPCSP, and the sceAudiocodec argument checks, EDRAM words, error codes and output-size rule from uOFW, whose MIT notice the file keeps; none of JPCSP's Media Engine code emulation (`MEProcessor`, `METhread`, the ME MMIO handlers, the sceMeVideo driver) is used. |
| JPCSP behaviour used in `rt/mpeg.c` (`sceMpegAvcDecodeStop`, #5854) | `00ac4d6daedd89c0492093ae83fb0d3d819af414`, file `src/jpcsp/HLE/modules/sceMpeg.java`, `sceMpegAvcDecodeStop` | The code comment beside the behaviour names the pin. Two facts were taken and no code: the status is the number of pictures handed over, and the buffer argument holds the address of the buffer's address. |
| PPSSPP source of the texture replacement hash and pack lookup in `rt/texrepl.c` (added 2026-11-06, #1880) | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (PPSSPP `master` when adapted), files `GPU/Common/TextureDecoder.cpp` (`StableQuickTexHash`, `QuickTexHashNonSSE`), `GPU/Common/TextureReplacer.cpp` (`textures.ini`, hash ranges, key and wildcard lookup) and `GPU/Common/TextureCacheCommon.cpp` (the palette hash); `30ac244e064748164c2ea4a135a597761aa1ab63` (PPSSPP 2.0, tag `v2.0`), file `GPU/Common/TextureReplacer.cpp` (`ParseHashRange`, the `ParseIni` options, `ComputeHash` and `LookupHashRange`): the `[hashranges]` source-size limit, the DXT1 skip clamps and the address-0 hash range under `ignoreAddress`, added 2026-12-13 (#4137) | Adapted by this project under the import rule; the file header names both pins, keeps the PPSSPP copyright line and says it was modified. |
| PPSSPP source of the opt-in online ad hoc tier in `rt/hle_network.c` (added 2026-11-16, #1139) | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (PPSSPP `master` when adapted), files `Core/HLE/ErrorCodes.h`, `Core/HLE/NetAdhocCommon.h`, `Core/HLE/proAdhoc.h`, `Core/HLE/proAdhoc.cpp`, `Core/HLE/sceNetAdhoc.h`, `Core/HLE/sceNetAdhoc.cpp`, `Core/HLE/sceNetAdhocMatching.h`, `Core/HLE/sceNetAdhocMatching.cpp`, and `Core/HLE/AdhocTransportRelay.cpp` | Adapted under section 7's bounded PPSSPP-derived tier (`derived-translated`); `src/rt/hle_network.c`'s header and section comments name the exact pin and files, keep Coldbird's aemu credit notice (`http://code.google.com/p/aemu/`) and the 2026-11-16 modification note, label the tier `PPSSPP-derived, not PSP-measured`, and emit a once-per-run runtime notice when activated via `SR_ADHOC_ENABLED=1` (`adhoc_log_ppsspp_tier_once`). Offline lone-console `sceNetAdhocctl`, `sceWlan*`, and `sceNetInit`/`Term` remain PSP-measured; strictly online NIDs stay fail-closed (`0x80010086`) when `SR_ADHOC_ENABLED` is off. |
| PPSSPP source of the ATRAC3+ refill result in `rt/hle_audio_codec.c` (2026-11-23, #2875) | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6`, `Core/HLE/AtracCtx2.cpp` (`Atrac2::DecodeInternal`, `Atrac2::DecodeData`), `Core/HLE/sceAtrac.cpp` (`sceAtracDecodeData`) and `Core/HLE/ErrorCodes.h` | Derived-translated behavior under the import rule (GPL-2.0-or-later). A refillable short buffer returns `0x80630023` with zero decoded samples and finish flag, preserving the remaining-frames output. Nakagawa uses its existing buffer accounting and stops by name when the missing frame cannot be refilled. The handler logs the PPSSPP-derived, not PSP-measured evidence tier on first use. |
| PPSSPP source of the sceAtrac output channels in `rt/hle_audio_codec.c` (2026-12-04, #3692) | `22ceb12c0afa96a801a48feb4f9f69bcbb986d19`, `Core/HLE/sceAtrac.cpp` (the SetData, SetHalfwayBuffer and `sceAtracSetMOut*` forms), `Core/HLE/AtracCtx2.cpp` (`Atrac2::SetData`, `Atrac2::DecodeInternal`) and `Core/HW/Atrac3Standalone.cpp` (`Atrac3Audio::Decode`) | Derived-translated behavior under the import rule (GPL-2.0-or-later). Every Set form except the `sceAtracSetMOut*` ones gives stereo output, and a mono track is decoded with each sample on both channels; `sceAtracGetOutputChannel` reports that count. Re-expressed in the existing decode path, not copied. The decode logs the PPSSPP-derived, not PSP-measured evidence tier on first use. |
| PPSSPP source of `sceMp4Init` and `sceMp4Finish` lifecycle handlers in `rt/hle_mpeg.c` (2026-12-20) | `22ceb12c0afa96a801a48feb4f9f69bcbb986d19`, `Core/HLE/sceMp4.cpp` (`sceMp4Init`, `sceMp4Finish`); cross-checked against JPCSP `00ac4d6daedd89c0492093ae83fb0d3d819af414`, `src/jpcsp/HLE/modules/sceMp4.java` (`sceMp4Init`, `sceMp4Finish`, GPL-3.0-or-later) | `derived-translated` under the import rule (GPL-2.0-or-later), labelled `PPSSPP-derived, not PSP-measured` in the source and logged once per run on first use (`mp4_note_first_use`). Tracks `sceMp4` lifecycle init/finish state and resets it on LoadExec (`hle_mp4_guest_reset`). PPSSPP takes void and JPCSP takes `(boolean unk1, boolean unk2)` without rejecting values, and both return `0`. Other `sceMp4*` demux/decode NIDs remain unregistered visible stops. |
| Every other PPSSPP-derived file | unknown | No revision text exists in sal063's tree or in this repository's history. |

## Import-rule check (2026-10-20 and later)

The emulator import rule (`AGENTS.md` section 4, maintainer-approved 2026-10-20 and
extended 2026-10-22) requires an exact pin for new PPSSPP adaptations. A check
for later adaptation found none:

- `git log --since=2026-10-20 -p` over `src` (excluding the test
  `rt/hle_thread_selftest.c`) shows the only added lines that
  mention PPSSPP are the ten "Copyright (c) 2012- PPSSPP Project and
  contributors" notice lines and one licence sentence in `rt/mpeg.c`, all in
  `8ca38e63` (legal hygiene, #1187). That commit also removed text about a
  PPSSPP-derived decryption file, which was deleted.
- No file under `src`, `assets/vfpu`, `tools` or `third_party` that was added
  since 2026-10-20 contains the string "PPSSPP".
- The other commits since 2026-10-20 that touch the files listed below are
  PSP-measurement and bug-fix changes and add no PPSSPP text.

- 2026-10-24: the sceMp3 block in `rt/hle.c` (since #307 in `rt/hle_audio_codec.c`) adapts PPSSPP
  `Core/HLE/sceMp3.cpp`
  and `Core/HW/SimpleAudioDec.cpp` at the exact pin in the table above, and says so.
- 2026-11-04: `rt/sas_envelope.h` adapts PPSSPP `Core/HW/SasAudio.cpp` and `Core/HW/SasAudio.h` (the SAS envelope) and the `sceSasSetADSRMode` curve check from `Core/HLE/sceSas.cpp` at the exact pin in the table above, and says so (#1296).
- 2026-11-06: `rt/hle_videocodec.c` adapts JPCSP (not PPSSPP) `src/jpcsp/HLE/modules/sceVideocodec.java`, `src/jpcsp/HLE/modules/sceMpegbase.java`, `src/jpcsp/HLE/kernel/types/SceMp4AvcCscStruct.java`, `src/jpcsp/mediaengine/MEMemory.java` and `src/jpcsp/mediaengine/MEEmulator.java` at the exact pin in the table above, and says so (#286). It is GPL-3.0-or-later, not GPL-2.0-or-later. Its sceAudiocodec half also adapts JPCSP `sceAudiocodec.java` and `sceMeAudio.java` and uOFW (MIT) `src/kd/avcodec/audiocodec.c` at `28306bb5bd4fcdcc0c1d469bf1f3bdb885dde3e9`.
- 2026-11-06: `rt/texrepl.c` adapts the quick texture hash and the replacement-pack key and lookup order from PPSSPP `GPU/Common/TextureDecoder.cpp`, `GPU/Common/TextureReplacer.cpp` and `GPU/Common/TextureCacheCommon.cpp` at the exact pin in the table above, and says so (#1880).
- 2026-12-13: `rt/texrepl.c` adapts the `[hashranges]` source-size limit, the DXT1 skip clamps and the address-0 hash range under `ignoreAddress` from PPSSPP 2.0 `GPU/Common/TextureReplacer.cpp` at the exact pin in the table above, and says so (#4137).
- 2026-11-12: the `_sceAtracGetContextAddress` context in `rt/hle_audio_codec.c` adapts the `SceAtracContext` layout of PPSSPP `Core/HLE/AtracBase.h`, the context write and `loopNum` read-back of `Core/HLE/AtracCtx.cpp` (`WriteContextToPSPMem`, `UpdateContextFromPSPMem`, `NotifyGetContextAddress`) and the read-back call in `getAtrac` of `Core/HLE/sceAtrac.cpp` at the exact pin in the table above, and says so (#322).
- 2026-11-16: the opt-in online ad hoc tier in `rt/hle_network.c` (#1139, active only under `SR_ADHOC_ENABLED=1`) adapts PPSSPP `Core/HLE/{ErrorCodes.h,NetAdhocCommon.h,proAdhoc.h,proAdhoc.cpp,sceNetAdhoc.h,sceNetAdhoc.cpp,sceNetAdhocMatching.h,sceNetAdhocMatching.cpp,AdhocTransportRelay.cpp}` at the exact pin in the table above, keeps Coldbird's aemu credit notice and a 2026-11-16 modification note in the header, and labels every section `PPSSPP-derived, not PSP-measured` (`derived-translated`). Offline lone-console `sceNetAdhocctl`, `sceWlan*`, and `sceNetInit`/`Term` stay PSP-measured and all online-only NIDs remain fail-closed (`0x80010086`) when offline.

This is a text search of the history, not proof that no PPSSPP code was typed
in by hand without a mention. The 2026-10-20 rule did not change the status of
the inherited files above.

## Licence notes

- `rt/evf.h` is the only file in the manifest whose SPDX line is
  GPL-3.0-or-later while its header says it is derived from PPSSPP
  (GPL-2.0-or-later). It was relabelled in `9fcd3c59` (#419, maintainer
  decision). That is permitted, because GPL-2.0-or-later allows conveying under
  GPL-3.0-or-later, and this manifest leaves the licence line as it is. It is
  inconsistent with its siblings and is noted here so the difference is
  deliberate rather than silent.
- All other manifest files keep GPL-2.0-or-later. No file in the manifest is
  under a licence incompatible with GPL-3.0-or-later.
- `rt/mpeg.c` states in its header that its licence covers the runtime source
  and says nothing about a user's game.

## File manifest

Legend:

- `sal063 base blob`: Git blob SHA of the same path in sal063 `da17b0e`
  (shown as the first 12 hex digits). Line counts in "Local modifications"
  compare the sal063 file with the file in this tree after normalizing CRLF
  to LF; "+A/-D" is the number of lines added and deleted by a diff, which
  includes the added header lines. No inherited file is byte-identical to its
  sal063 base: every file here is a `LOCAL DELTA` of its sal063 base, because each
  gained at least the Nakagawa notice header. `rt/gpu_sdl3vk/shaders/psp.vert`
  differs only by those header lines and one `precise` declaration (#318). The counts were measured before 2026-10-28,
  when each file gained one more header line, the project's own copyright line
  after the upstream one; add one to each "+A" for the current tree.
- `Commits here`: number of commits in this repository's history that touch the
  file (`git log --follow`).
- Classification words follow `docs/provenance/INDEPENDENCE_MODEL.md`.
  `inherited` means the file came with the sal063 lineage and no finer
  statement about PPSSPP translation can be made from the evidence.
- The public provenance ledger (`assets/public_provenance_ledger.json`)
  records every file below as `upstream_derived` except `rt/evf.h`
  (`project_authored_attested`) and `rt/nid_names.h`
  (`generated_from_public_source`). This manifest does not change those records.

### A. Headers declare a PPSSPP derivation (derived-translated)

Each header carries the sal063 derivation line, the Nakagawa modification line and the PPSSPP derivation and copyright lines. The label is `derived-translated` (`docs/provenance/INDEPENDENCE_MODEL.md`); no independence is claimed. How much of each file is translated is not measured here.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/ge.c` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `e9a7203f74a8`: +2950/-249 lines (2440 -> 5141). Software GE rasterizer. SAL063_CREDITS names PPSSPP `GPU/Software/*`, `GPU/Common/VertexDecoder*` and `GPU/ge_constants.h` as the models. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10; PPSSPP derivation line; PPSSPP copyright line | 26 |
| `rt/ge_shared.h` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `dde85846ce6c`: +196/-7 lines (123 -> 312). Shared GE state between ge.c and the GPU backend; comments cite PPSSPP flag and accessor behaviour, and the texture functions moved here from `rt/ge.c` (#3601). | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10; PPSSPP derivation line; PPSSPP copyright line | 6 |
| `rt/ge_vram_cli.c` | sal063 `da17b0e`, via `rt/ge.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. The standalone VRAM decoder CLI (`nk_cli` builds it with `ge.c` under `-DSR_GE_VRAM_DECODER_CLI`); split out of `ge.c` (#1531), which keeps its read shims and one entry function. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-11-01; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/gpu_sdl3vk/shaders/psp_tnl.vert` | sal063 `da17b0e`, via `rt/ge.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Added 2026-10-31 (#318): a GLSL translation of ge.c's skinning, transform, lighting and projection (`decode_model_vtx`, `transform_model_vtx_clip`, `light_vertex`, `project_cvtx`) and of ge_gpu.c's `put_vert`, so it carries ge.c's notice lines. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; translation line naming ge.c; Nakagawa modification line 2026-10-31; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/motion_tap.c` | sal063 `da17b0e`, via `rt/ge.c` and `rt/gpu_sdl3vk/ge_gpu.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Added 2026-11-09 (#2081): the motion tap's frame store and in-between builder. Its projection, fog clamp, colour pack and sprite rectangle (`place`, `sprite_rect`, `clamp01`, `channel`, `mix_rgba`, `build`, `motion_backend_vertices`) restate ge.c's `project_cvtx` and ge_gpu.c's `put_vert`, so it carries ge.c's notice lines; the rest was written for it. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; restatement line naming ge.c and ge_gpu.c; Nakagawa modification line 2026-11-09; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `tests/native/motion_tap_selftest.c` (repository path) | sal063 `da17b0e`, via `rt/ge.c` and `rt/gpu_sdl3vk/ge_gpu.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Added 2026-11-09 (#2081): the motion tap's selftest. Its reference functions (`ge_vertex`, `pack_rgba`, `snap_ref`, `backend_tri`, `backend_sprite`, `cull_swap`) restate ge.c's `project_cvtx` and `draw_prim` cull order and ge_gpu.c's `put_vert`, so it carries ge.c's notice lines; the rest was written for it. Listed here because the tests have no manifest of their own. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; restatement line naming ge.c and ge_gpu.c; Nakagawa modification line 2026-11-09; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle.c` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `01c5307f7fa0`: +23252/-885 lines (1999 -> 24366). Kernel/HLE core. Split into one file per subsystem in fe07df165 (#307); the counts are from before the split. Header and body name PPSSPP `Core/HLE/*` (sceAtrac, sceAudio, sceCtrl, sceGe, sceIo, sceKernelMutex, sceMpeg, ErrorCodes.h) and `Core/HW/Display.cpp` as models. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 161 |
| `rt/hle_audio.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceAudio and sceSas domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceAudio.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_audio_codec.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceAtrac, sceAudiocodec and sceMp3 domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceAtrac.cpp`, `Core/HLE/ErrorCodes.h`, `Core/HLE/sceMp3.cpp`, `Core/HW/SimpleAudioDec.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_cache_dma.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Dcache, Icache and sceDmac domain. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_data.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Host data domain (data-root lookup, /DATA/FONT); registers no NIDs. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceIo.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_display.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceDisplay domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HW/Display.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_font.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceFont domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceFont.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_ge.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceGe domain. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_host.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Host primitives and host paths; registers no NIDs. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_input.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceCtrl and sceHprm domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceCtrl.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_internal.h` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Private header of the runtime HLE files. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceIo.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/sce_kernel_errors.h` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. The one definition of every `SCE_KERNEL_ERROR_*` status; collected from `sched.c`, `hle_internal.h`, `hle.c` and the `hle_kernel_*.c` files (#1531), with their PSPAutotests and PSPSDK pspkerror.h citations. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_io.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceIo domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceIo.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_interrupt.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Kernel interrupt domain. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_memory.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Kernel memory domain. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_module.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Kernel module domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceKernelModule.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_sync.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Kernel synchronisation domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceKernelMutex.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_thread.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Kernel thread and callback domain. Extracted from hle.c in fe07df165 (#307); its body cites PPSSPP `Core/HLE/sceKernelThread.cpp` at `6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655` for `sceKernelExtendThreadStack`, and at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` and `caa91b54b53585811b0fd84405ea04aec72a952b` elsewhere (PPSSPP-derived, not PSP-measured); its header's PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_time.c` | sal063 `da17b0e`, via `hle.c`; system clock conversions (#3078) adapted from PPSSPP `3bc60270` | derived-translated | unknown (inherited via sal063 `da17b0e`); `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` for the system clock conversions (`Core/HLE/sceKernelTime.cpp`, `sceKernelSysClock2USec` and `sceKernelSysClock2USecWide`) | not in the sal063 tree. Kernel time domain. Extracted from hle.c in fe07df165 (#307). `sysclock_split_usec` and its two callers adapt the PPSSPP conversions: the unsigned clock value split into seconds and microseconds with 32-bit output truncation, labelled `PPSSPP-derived, not PSP-measured` in the source and noted once per run for the pointer API and for every Wide input except the one PSP-measured call (PSP-KERNEL-MISC-001, 1234567890 microseconds). Local differences: written in C; both outputs must be writable before either is written and the pointer API reads the whole clock first, which is this runtime's policy and is not measured. The rest of the body names no PPSSPP source file; its PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_kernel_utils.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Kernel utility domain. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_mpeg.c` | sal063 `da17b0e`, via `hle.c`; `sceMp4Init`/`sceMp4Finish` lifecycle handlers (2026-12-20) adapted from PPSSPP `22ceb12c` | derived-translated | unknown (inherited via sal063 `da17b0e`); `22ceb12c0afa96a801a48feb4f9f69bcbb986d19` for `Core/HLE/sceMp4.cpp` (`sceMp4Init`, `sceMp4Finish`, cross-checked against JPCSP `00ac4d6daedd89c0492093ae83fb0d3d819af414`) | not in the sal063 tree. sceMpeg, scePsmf, and sceMp4 lifecycle domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/ErrorCodes.h`, `Core/HLE/scePsmf.cpp`, `Core/HLE/sceMpeg.cpp`, `Core/HLE/sceMp4.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification lines 2026-08-11 and 2026-12-20; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_network.c` | sal063 `da17b0e`, via `hle.c`; online ad hoc tier (#1139) adapted from PPSSPP `3bc60270` | derived-translated | unknown (inherited via sal063 `da17b0e`); `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` for opt-in online ad hoc tier (`Core/HLE/{ErrorCodes.h,NetAdhocCommon.h,proAdhoc.h,proAdhoc.cpp,sceNetAdhoc.h,sceNetAdhoc.cpp,sceNetAdhocMatching.h,sceNetAdhocMatching.cpp,AdhocTransportRelay.cpp}`) | sceNet, sceHttp, sceSsl, sceWlan, and ad hoc networking. Extracted from hle.c in fe07df165 (#307); lone-console `sceNetAdhocctl*`, `sceWlan*`, and `sceNetInit`/`Term` stay PSP-measured; opt-in online `sceNetAdhoc*`, `sceNetAdhocMatching*`, and `sceNetAdhocctlJoin`/`GetAddrByName`/`GetNameByAddr` added 2026-11-16 (#1139) as C99 over `NkAdhocTransport` (`src/core/nk_adhoc_net.h`) and `nk_adhoc_relay_client.h`, labelled `PPSSPP-derived, not PSP-measured`, and fail closed (`0x80010086`) when offline. sceHttp, sceSsl and the resolver with no network (#5679, #4323) cite PPSSPP `Core/HLE/sceHttp.cpp`, `Core/HLE/sceSsl.cpp` and `Core/HLE/sceNetResolver.cpp` at `6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655`, the last also at `cdf563b85c42c275ec2835a0883f48d63a9c9406`, labelled PPSSPP-derived, not PSP-measured. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification lines 2026-08-11 and 2026-11-16; PPSSPP derivation line; PPSSPP copyright line; Coldbird/aemu upstream credit line; `#1139` online pin and `PPSSPP-derived, not PSP-measured` tier notes | 4 |
| `rt/hle_npdrm.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceNpDrm domain. Extracted from hle.c in fe07df165 (#307); the PPSSPP lines are hle.c's. Since 2026-12-19 (#5124) `sceNpDrmEdataSetupKey` and `sceNpDrmEdataGetDataSize` follow PPSSPP `Core/HLE/scePspNpDrm_user.cpp` at `101ac681742a484f8b0afdd6759d75af9040c27a` (src/core/PROVENANCE.md, PSP-EDAT data). | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_power.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. scePower domain. Extracted from hle.c in cb1ae535 (#241); body cites PPSSPP `Core/HLE/scePower.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 10 |
| `rt/hle_power.h` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. scePower domain header. Extracted from hle.c in cb1ae535 (#241). | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 7 |
| `rt/hle_route.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Acceptance routes and frame capture; registers no NIDs. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_rtc.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceRtc domain. Extracted from hle.c in fe07df165 (#307); its body cites PPSSPP `Core/HLE/sceRtc.cpp` at `6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655` and, for the text forms, `7fab97c05f9568b17ac79c235b945f568eaf6384`, for the cases labelled PPSSPP-derived, not PSP-measured; its header's PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_system.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceReg and sceOpenPSID domain. Extracted from hle.c in fe07df165 (#307); its body names no PPSSPP source file; the PPSSPP lines are hle.c's. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_umd.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceUmd domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceUmd.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/hle_utility.c` | sal063 `da17b0e`, via `hle.c` | derived-translated | unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. sceUtility and sceImpose domain. Extracted from hle.c in fe07df165 (#307); body cites PPSSPP `Core/HLE/sceImpose.cpp`, `Core/HLE/sceUtility.cpp`, and, for the network dialog's ad hoc actions (#3365, PPSSPP-derived, not PSP-measured), `Core/Dialog/PSPNetconfDialog.cpp` at `3bc60270eae3069f13dfbfdb7292a7e1375de6f6`, and, for the web browser dialog (#5680, PPSSPP-derived, not PSP-measured), `Core/Dialog/PSPHtmlViewerDialog.cpp` at `6711a8bba8c5b0f33b1d25eb3bb8e8ee0bab2655`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 1 |
| `rt/mpeg.c` | sal063 `da17b0e` | derived-translated | `Core/HLE/sceMpeg.cpp` at `4e109dd6ae34cbcb39751bb7647d345569700161` per sal063 (see Pins); other inputs unknown | vs sal063 base blob `573cc4e76387`: +755/-83 lines (532 -> 1204). sceMpeg/PSMF port. Header: a faithful port of PPSSPP's sceMpeg control flow. Source `Core/HLE/sceMpeg.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10; PPSSPP derivation line; PPSSPP copyright line | 14 |
| `rt/recomp.c` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `3e4420d0a211`: +2307/-271 lines (503 -> 2539). CPU core runtime and VFPU prefix/transcendental kernels. SAL063_CREDITS names `Core/MIPS/MIPS.cpp` and PPSSPP's VFPU kernels. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10; PPSSPP derivation line; PPSSPP copyright line | 32 |
| `rt/recomp.h` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `c13d993dfa94`: +1466/-51 lines (211 -> 1626). `CpuState` layout and semantics. SAL063_CREDITS names `Core/MIPS/MIPS*`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11; PPSSPP derivation line; PPSSPP copyright line | 51 |
| `rt/savedata.c` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `7c58c7f1a6cf`: +666/-177 lines (622 -> 1111). sceUtilitySavedata. Header: field offsets and result codes follow PPSSPP `Core/Dialog/SavedataParam.h` (interface layout). | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10; PPSSPP derivation line; PPSSPP copyright line | 9 |
| `rt/vfpu_interp.c` | sal063 `da17b0e` | derived-translated | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `2b3c31156965`: +422/-36 lines (410 -> 796). VFPU interpreter. SAL063_CREDITS: exact ports of the table-based VFPU transcendentals and the `vcst` table from `Core/MIPS/MIPS.cpp`. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10; PPSSPP derivation line; PPSSPP copyright line | 13 |

### B. Header declares a PPSSPP derivation that the trusted ledger does not record

`evf.h` is not in the sal063 tree; it first appears in the Nakagawa export `bf21bdec`. Its header says it derives from PPSSPP's `Core/HLE/sceKernelEventFlag.cpp`, and it is licensed GPL-3.0-or-later (see Licence notes). The public provenance ledger records it as `project_authored_attested` (record `hle-event-flag-semantics`). The header and the ledger disagree, so the honest label is `unresolved` until the maintainer reconciles them.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/evf.h` | none (new in `bf21bdec`) | unresolved (header: PPSSPP-derived; ledger: project-authored) | unknown; no revision is recorded anywhere | not in the sal063 tree. Pure sceKernelEventFlag pattern and mode helpers; behaviour is cross-checked against PPSSPP `Core/HLE/sceKernelEventFlag.cpp` | SPDX GPL-3.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; PPSSPP derivation line; PPSSPP copyright line | 3 |

### C. PPSSPP-seeded data

`nid_names.h` is generated by `tools/gen_nidnames.py` from `tools/nid_corpus.json`. Most NIDs are computed from their names (the file header gives the current split). The name list was seeded from PPSSPP's `Core/HLE` tables, and the file header says it remains PPSSPP-suggested with no independence claimed.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/nid_names.h` | sal063 `da17b0e` (generated file) | derived-data (names) | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `d363335b15e1`: +25/-12 lines (1646 -> 1659). Regenerated by this project's generator; not edited by hand | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 1 |

### D. sal063 lineage, GE semantics reproduced from PPSSPP through ge.c (inherited)

SAL063_CREDITS.txt says the SDL3 + Vulkan renderer is not a port of PPSSPP code but reproduces PSP/GE pixel rules derived from PPSSPP, so it is a derivative work for licensing. The file notices say the same. Nothing in these files says a PPSSPP source file was translated, so the label is `inherited`, not `derived-translated`.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/gpu_sdl3vk/README.md` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `e99c5b222140`: +69/-9 lines (117 -> 177). Prose. States the backend is original but reproduces GE pixel semantics derived from PPSSPP through ge.c. | no SPDX line (prose file) | 4 |
| `rt/gpu_sdl3vk/ge_gpu.c` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `892107eea611`: +4209/-322 lines (1519 -> 5406). Header: original Vulkan backend, not a port of PPSSPP's GPU; GPLv2+ because it consumes ge.c. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11 | 16 |
| `rt/gpu_sdl3vk/ge_gpu.h` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `a4efe959261c`: +186/-3 lines (29 -> 212). No PPSSPP text in the file; covered by the SAL063_CREDITS statement for the whole renderer directory. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 4 |
| `rt/gpu_sdl3vk/sdl3vk.c` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `1013be54e8bd`: +2246/-164 lines (493 -> 2575). Header: original implementation, GPLv2+ because it consumes ge.c. fbcap.c and fbcap.h were moved out of this file on 2026-10-08. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 18 |
| `rt/gpu_sdl3vk/sdl3vk.h` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `f733b795cc5c`: +156/-7 lines (54 -> 203). Header notes an earlier PPSSPP-GPU bridge that was removed. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 10 |
| `rt/gpu_sdl3vk/shaders/psp.frag` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `5843314d686e`: +105/-7 lines (103 -> 201). A fog-convention comment cites PPSSPP. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 2 |
| `rt/gpu_sdl3vk/shaders/psp.vert` | sal063 `da17b0e` | inherited (sal063); PPSSPP-derived semantics | unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `84c8cdbac995`: +5/-0 lines (27 -> 32). Identical to the sal063 file except for the added header lines and, since 2026-10-31 (#318), a `precise gl_Position` declaration with its comment. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line | 1 |

### E. sal063 lineage, PPSSPP only an oracle or comparison reference (inherited)

The sal063 derivation line is the only upstream declaration. PPSSPP is mentioned only as the trace oracle or as a behaviour comparison. No PPSSPP translation is claimed in these files. Whether sal063 itself translated anything in them is not established here.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `ref/cpu.h` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `222603df46a8`: +43/-6 lines (100 -> 137). Reference interpreter. PPSSPP is named as the trace oracle and for the r4k branch model. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 4 |
| `ref/interp.cpp` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `dc871393ab2c`: +205/-69 lines (411 -> 547). Reference interpreter. Comments say div and madd semantics match PPSSPP (behaviour comparison). | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 7 |
| `ref/interp.h` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `882d7680ba76`: +17/-1 lines (49 -> 65). No PPSSPP text. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 2 |
| `ref/run_elf.cpp` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `a1622e0fa7c0`: +290/-28 lines (138 -> 400). Replays the entry register state captured by the PPSSPP oracle. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 3 |
| `ref/selftest.cpp` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `810008215c67`: +543/-20 lines (218 -> 741). One comment cites PPSSPP Int_Break behaviour. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 4 |
| `rt/driver.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `7f4c661605b7`: +539/-36 lines (172 -> 675). Host shell. PPSSPP appears only as the reference trace source. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 16 |
| `rt/funcdiff.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `96a66c27a19a`: +59/-13 lines (117 -> 163). Function diff against the PPSSPP reference trace. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 4 |
| `rt/gui.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `cd51f0785c0a`: +638/-181 lines (316 -> 773). No PPSSPP text. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 19 |
| `rt/h264_mf.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `d24342a2ee7d`: +308/-129 lines (409 -> 588). Media Foundation H.264 path. No PPSSPP text. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 5 |
| `rt/iso.h` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `9dad400fabe2`: +20/-1 lines (13 -> 32). No PPSSPP text. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 1 |
| `rt/osk_win.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `4f72351ad3d9`: +31/-2 lines (93 -> 122). No PPSSPP text. A Win32 guard and comment were added after sal063, and the Nakagawa modification line was added with this manifest. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line | 2 |
| `rt/sched.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `be7d3785341e`: +4158/-195 lines (631 -> 4594). One comment cites a measurement against PPSSPP. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-11 | 41 |
| `rt/vfpu_fuzz.c` | sal063 `da17b0e` | inherited (sal063) | none declared; unknown (inherited via sal063 `da17b0e`) | vs sal063 base blob `9f7f33d4bd45`: +280/-10 lines (138 -> 408). No PPSSPP text. | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-08-10 | 5 |

### F. Project files that kept sal063's notices after a move

Created in this repository. The code moved out of a sal063-lineage file, so the new files keep that file's notices and its GPL-2.0-or-later identifier.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/fbcap.c` | moved from `gpu_sdl3vk/sdl3vk.c` (#769, 2026-10-08) | inherited (sal063), moved | none declared; unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. The file says it keeps the notices of the file it came from | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-10-08 | 1 |
| `rt/fbcap.h` | moved from `gpu_sdl3vk/sdl3vk.c` (#769, 2026-10-08) | inherited (sal063), moved | none declared; unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-10-08 | 1 |
| `rt/gpu_sdl3vk/sdl3vk_selftest.inc` | moved from `gpu_sdl3vk/sdl3vk.c` (#1531, 2026-11-01) | inherited (sal063), moved | none declared; unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Self-test code moved verbatim out of `sdl3vk.c`, which includes it at the original spot. The file keeps the notices of the file it came from | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-11-01 | 1 |
| `rt/gpu_sdl3vk/ge_gpu_selftest.inc` | moved from `gpu_sdl3vk/ge_gpu.c` (#1531, 2026-11-01) | inherited (sal063), moved | none declared; unknown (inherited via sal063 `da17b0e`) | not in the sal063 tree. Self-test code moved verbatim out of `ge_gpu.c`, which includes it at the original spot. The file keeps the notices of the file it came from | SPDX GPL-2.0-or-later; psp-recomp authors copyright; Nakagawa Recomp authors copyright; sal063 derivation line; Nakagawa modification line 2026-11-01 | 1 |

### G. Adapted from PPSSPP by this project at an exact pin

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/sas_envelope.h` | PPSSPP `3bc60270` (no sal063 lineage) | derived-translated | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6`, `Core/HW/SasAudio.cpp`, `Core/HW/SasAudio.h` and `Core/HLE/sceSas.cpp` (see Pins) | LOCAL DELTA: `ADSREnvelope`, the simple-envelope decoders and the ADSRmode curve check translated from C++ to C99 static inline functions over a plain struct; the per-title `RockmanDash2SoundFix` flag, savestate and debug-string code left out; KeyOn enters the attack state without the `STATE_KEYON`/`STATE_KEYON_STEP` delay; an unconfigured voice has no rates and is silent, as in PPSSPP and jpcsp and as PSP-SAS-014 measures (until 2027-01-01 it kept the runtime's own attack and release, #6301); the height read back is clamped at 0 from below; a linear decay ends at the sustain level, not only below it, as PSP-SAS-002 measures, while the exponential and DIRECT decays keep PPSSPP's below-the-level rule, which no PSP row measures (2026-11-25, #2807). | SPDX GPL-2.0-or-later; PPSSPP copyright and GPL-2.0-or-later notice as upstream; Nakagawa Recomp authors copyright; PPSSPP derivation line naming the pin; Nakagawa modification lines 2026-11-04, 2026-11-25 and 2027-01-01 | 1 |
| `rt/texrepl.c` | PPSSPP `3bc60270` and `30ac244e` (no sal063 lineage) | derived-translated | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6`, `GPU/Common/TextureDecoder.cpp`, `GPU/Common/TextureReplacer.cpp` and `GPU/Common/TextureCacheCommon.cpp`; `30ac244e064748164c2ea4a135a597761aa1ab63`, `GPU/Common/TextureReplacer.cpp` (see Pins) | LOCAL DELTA: the quick texture hash, the palette hash, the pack key and lookup order and the PPSSPP 2.0 hash range rules translated from C++ to C99; the `textures.ini` parser, the PNG decode (stb), the cache and the memory budget are this project's own | SPDX GPL-2.0-or-later; PPSSPP Project copyright; Nakagawa Recomp authors copyright; PPSSPP derivation line with both pins; Nakagawa modification line 2026-11-06 | 1 |

### H. Adapted from JPCSP by this project at an exact pin

| Path (under `src/`) | Lineage | Classification | JPCSP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/hle_videocodec.c` | JPCSP `00ac4d6d` and uOFW `28306bb5` (no sal063 or PPSSPP lineage) | derived-translated | `00ac4d6daedd89c0492093ae83fb0d3d819af414`, seven files, and uOFW `28306bb5bd4fcdcc0c1d469bf1f3bdb885dde3e9`, one file (see Pins) | LOCAL DELTA: translated from Java to C over the runtime's guest-memory checks; ME RAM is a host buffer, not JPCSP's emulated ME memory; decoding goes to the host H.264 seam (`rt/sr_h264.h`) synchronously instead of JPCSP's decoder thread; the decoded picture is written into its ME bands in JPCSP's band layout, with each luma band set 2 x size_y1 so band 2 has room for its y1 bytes (JPCSP gives it size_y2); YCrCbCopy sizes its copy by the decoder's band sizes, not JPCSP's handler counts; every ME-side address goes through JPCSP's ME memory view (ME RAM, else guest memory); CscAvc uses the measured `sr_h264_psp_rgb`; codec type 1 is refused instead of filled with a constant picture; unknown contexts, spans leaving ME RAM, zero-length or cyclic packet lists and decodes without a backend are refused with named errors; a packet list is checked whole before any byte is copied; Delete does not wait 40 ms; sceAudiocodec models codec 0x1000 (ATRAC3plus) only, decodes PSMF frames with the project's ATRAC3plus decoder by mpeg.c's frame rule, keeps its EDRAM in the same ME RAM model, accepts at Init any work area whose +12 names a published EDRAM and ends it when that EDRAM is freed, always writes a stereo block as JPCSP's sceAudiocodecInit output, and returns at once instead of JPCSP's 2.3 ms delay. | SPDX GPL-3.0-or-later AND MIT; Nakagawa Recomp authors copyright; JPCSP derivation line naming the pin and files; JPCSP licence notice as upstream; uOFW copyright and MIT permission notice; Nakagawa modification line 2026-11-06 | 1 |

## Related files that this manifest does not cover

- `assets/vfpu/*.dat` (15 files): PPSSPP data, byte-verified against PPSSPP commit
  `f0baf3ade7bcb6c86f0835962b36eb4e51559d8f` and recorded in
  `assets/vfpu/PROVENANCE.json` (licence field GPL-2.0-or-later). The same file
  lists each blob SHA. Classification `derived-data`.
- `rt/vfpu_tables.c` and `rt/vfpu_tables.h`: GPL-3.0-or-later, project-authored loaders
  for those tables. They contain no PPSSPP code.
- `rt/fp_convert.h`: GPL-3.0-or-later, project-authored. It cites PPSSPP commit
  `06d5847da382336dc93a73b5e5adcd23de2f305d` as behavioural precedent and says no
  implementation code was copied. Not an adaptation.
- `rt/atrac3p_bridge.c` and `rt/atrac3p_bridge.h`: say they are not a PPSSPP
  translation. FFmpeg provenance is in `src/rt/atrac3p/PROVENANCE.md`.
- `rt/mp3_bridge.c` and `rt/mp3_bridge.h`: GPL-3.0-or-later, project-authored frame
  wrapper over minimp3 (CC0, LOCAL DELTA, `src/rt/minimp3/PROVENANCE.md`). They contain
  no PPSSPP code.
- `rt/iso_mods.c` (#6047): GPL-3.0-or-later, project-authored from ECMA-119 and this
  project's own reader. It contains no PPSSPP code.
- `rt/cheats.c` and `rt/cheats.h` (#2639): GPL-3.0-or-later, project-authored. They bind
  the cheat reader and applier to a run (the switch, the file, guest memory, the translated
  code, the pad and the marker) and contain no PPSSPP code. The reader and applier they
  bind, `src/core/nk_cheats.c` and `src/core/nk_cheats.h`, are derived-translated from
  PPSSPP's `Core/CwCheat.cpp` and recorded in `src/core/PROVENANCE.md`; `rt/cheats.c`
  prints the run's one "PPSSPP-derived, not PSP-measured" line at the first VBLANK that
  applies cheats.
- Tests and documents that compare behaviour against PPSSPP (for example
  `rt/hle_thread_selftest.c`, `rt/intr_conformance.h`, `rt/guest_printf.c`) cite
  it as an oracle and are GPL-3.0-or-later. They are not adaptations.
- sal063 files that are absent from this tree (for example `pgf.c`, `audio.c`,
  `iso.c`) are outside this manifest.
- `tools/*.py` files that carry GPL-2.0-or-later headers (the sal063 tool
  lineage) are outside this manifest, which covers `src/` only.

## Known gaps

1. The PPSSPP revision of every derived file is unknown, except the
   `sceMpeg.cpp` revision described under "Pins". It cannot be recovered from this
   repository or from the sal063 tree.
2. `rt/evf.h`: the header says PPSSPP-derived while the ledger says
   project-authored. Reconciling them needs the maintainer's trusted record.
3. `rt/osk_win.c` has a changed body (a Win32 guard and comment). It lacked the
   "Modified by Nakagawa Recomp contributors" line the `AGENTS.md` section 4
   modification-note rule asks for; this change adds it (resolved).
4. `rt/gpu_sdl3vk/README.md` is prose with no SPDX header; it is in the manifest
   because it states the renderer's GPL-2.0-or-later status.
5. No file-by-file measurement of how much of each file is translated from PPSSPP
   exists. Classifications rest on file headers, SAL063_CREDITS.txt and the ledger.
6. `rt/hle.c` was 24,000 lines, of which about 23,000 were added after the sal063
   base, before it was split into the files above (#307). How much of that is PPSSPP-derived rather than project-authored or
   PSP-measured is not established; the file-level label is conservative.

## How this manifest was produced

- The file list is `git grep -l "GPL-2.0-or-later" -- src` at the base commit
  of this change (34 files).
- Lineage and notice columns come from each file's first lines, from
  `git log --follow`, from sal063's tree at `da17b0e` (read with the GitHub
  API: tree listing, blob SHAs and file contents), and from
  `assets/public_provenance_ledger.json`.
- Not verified: PPSSPP upstream sources themselves were not compared against
  any file. No similarity analysis was run.
- Regenerate the per-file numbers by repeating the steps above; the narrative
  columns need a person to re-read the headers.

## pataport: the in-window message dialog and what is adapted from it (#3389)

[pataport](https://github.com/AlessioGiacobbe/pataport) is a port built on Nakagawa Recomp, licensed
GPL-3.0-or-later (its `LICENSE`, its README badge and the SPDX line of each file below). Nothing here has sal063
or PPSSPP lineage. Authors, from pataport's history at the pin: Danilo Civati (CDanilo25) alone wrote the three
imported files and the changes to `gui.c`, `hle_route.c`, `recomp.h`, `sched.c` and the `Makefile` (commit
`ca70c962263fb37ad25649112a7a5fa1e0c0d3c8`, 2026-11-04, "msgdialog: draw the PSP message dialog in the game
window", whose message carries `Assisted-by: ZCode (GLM-5.3-Flash)`, the only commit that touches those three
files); in `hle_utility.c` the dialog flow is his and the 512-byte bound on the message is Alessio Giacobbe's
(AlessioGiacobbe; commit `8c47d59a93d52e25e4611635311ae8b0e7428bd5`, "msgdialog: read the message only within its
512-byte field"). pataport is Alessio Giacobbe's repository. The pin for everything below is `8c47d59a`. The imported files' headers read "Copyright (C) 2026 the Nakagawa Recomp authors", as
upstream wrote them; the notices are kept unchanged, and this manifest and `CREDITS.md` record that the files are
pataport's work.

### Files

| File | Kind | Upstream file | Upstream blob | SHA-256 in this tree |
| --- | --- | --- | --- | --- |
| `msgdialog_overlay.c` | imported byte-identical | `src/rt/msgdialog_overlay.c` | `7ec30b125f1064d09ed608a8f0bcd1974d09ae37` | `786f1d2772fd4fe33ce06668785890beca6ebda088e7b1e34c287353ae378cce` |
| `msgdialog_overlay.h` | imported byte-identical | `src/rt/msgdialog_overlay.h` | `1ffeae84e38e74e252f3bf7ae5dd6304ef0788a4` | `92b813023cd02c9a97e41978f92c2cc47401ab29ddf8c4215dd621b803b7a8fd` |
| `../../tests/native/msgdialog_overlay_selftest.c` | imported byte-identical | `tests/native/msgdialog_overlay_selftest.c` | `bd468542d78560ff465bf743c8dc9922dcbc8b6f` | `767f5967ba99fbc0c51556e4d7ce5b26cd3f6bdf6285bf8b8b915e887f4c6745` |
| `dialog_ui.c` | adapted + LOCAL DELTA: a new file. From upstream: the instance and session structure (reset, open, press, pad; a session returned to idle with its held pad state kept) and `savelist_overlay_pad`'s button table and rising-edge line, which follow `msgdialog_overlay_pad`. New here: the save list's rows, cursor and questions, one press per pad sample and the cancel rule. Its header carries the modification note. | `src/rt/msgdialog_overlay.c` | `7ec30b125f1064d09ed608a8f0bcd1974d09ae37` | not pinned: the file changes with the project |
| `dialog_ui.h` | adapted + LOCAL DELTA: a new file. From upstream: the shape and names of the instance API and the session API (open request, poll, abandon, active, view) and the held-pad rule. New here: every save-list type and rule, and the policy (`dialog_ui_wanted`). Its header carries the modification note. | `src/rt/msgdialog_overlay.h` | `1ffeae84e38e74e252f3bf7ae5dd6304ef0788a4` | not pinned: the file changes with the project |
| `../../tests/native/dialog_ui_selftest.c` | adapted + LOCAL DELTA: a new file. From upstream: the `CHECK` macro, the check and failure counters and the `units()` helper. New here: every case. Its header carries the modification note. | `tests/native/msgdialog_overlay_selftest.c` | `bd468542d78560ff465bf743c8dc9922dcbc8b6f` | not pinned: the file changes with the project |

### Hunks adapted into existing files

Each file keeps the record it already has. The hunks in `hle_utility.c`, `hle_route.c`, `gui.c` and
`mk/selftests.mk` name pataport in a comment where they stand; the lines in `recomp.h` and `sched.c` are recorded
here only.

| File | Kind | Upstream file | What is adapted |
| --- | --- | --- | --- |
| `hle_utility.c` | copied and adapted hunks | `src/rt/hle_utility.c` | Copied, calls renamed (Danilo Civati): in `utility_dialog_update`, the `msg_poll` branch and the poll block under it, by which a message dialog the window shows stays RUNNING and each Update polls the answer. Adapted (Danilo Civati): closing an open request on Abort and ShutdownStart, and the shape of `msg_dialog_open_session`. Adapted (Alessio Giacobbe): the message's bound to its field `[+0x3c, +0x23c)`. Not taken: upstream's UTF-16 message reader and its scripted answers (`SR_MSGDIALOG_SCRIPT`, `SR_MSGDIALOG_TEXT`); the reader here is new. |
| `hle_route.c` | adapted hunk | `src/rt/hle_route.c` | Danilo Civati: in `sr_ctrl_sample`, the open dialog takes the pad beside the keyboard, and a sample it took counts as read. |
| `gui.c` | copied and adapted hunks | `src/rt/gui.c` | Copied, calls renamed (Danilo Civati): in `sr_gui_feed_keyboard`, the dialog's key-routing switch (arrows, Enter, Esc, typed X and Z). Adapted (Danilo Civati): the text claim, and the refusal line in `gui_pause_busy_reason`. Not taken: upstream's CPU-path painting. |
| `recomp.h` | copied line | `src/rt/recomp.h` | Danilo Civati: `SR_PAUSE_REFUSED_DIALOG` in `SrPauseVerdict`. |
| `sched.c` | copied lines | `src/rt/sched.c` | Danilo Civati: the `"dialog"` reason name and the pass-through of `SR_PAUSE_REFUSED_DIALOG`. |
| `../../mk/selftests.mk` | adapted hunk | `Makefile` | Danilo Civati: the `msgdialog-overlay-selftest` target, its recipe and its comment. |

Not imported: pataport's painter (`src/rt/msgdialog_overlay_paint.c`, `.h`) and its selftest, which were not read
for this work. The dialog is drawn by the in-game UI pass instead (`gpu_sdl3vk/ace_ui.c`, written against this
tree's own keyboard and notice layouts), so `msgdialog_overlay.h`'s sentence about a painter that marks non-Latin
text with `?` describes pataport, not this tree. The savedata list's rows and choice in `savedata.c` and the
drawing in `gpu_sdl3vk/ace_ui.c` have no pataport source. The overwrite and delete questions follow an idea named in
issue #3389 from another port, whose code was not read.

### What backs each behaviour

Statements about a PSP in the imported header ("as on a PSP") are pataport's and are not measurements of this
project.

| Behaviour | Backed by |
| --- | --- |
| Block layout: mode `+0x34` (error is 0), errorValue `+0x38`, `char message[512]` at `+0x3c`, options `+0x23c` (Yes/No `0x10`, default No `0x100`), buttonPressed `+0x240` (Yes 1, No 2) | Public SDK header: PSPSDK `psputility_msgdialog.h` |
| The 572, 580 and 708-byte block versions; a visible dialog reports status 2 until it ends; Abort | Recorded on a PSP by pspautotests (`tests/utility/dialog/sizes.expected`, `tests/utility/msgdialog/abort.expected`), as `hle_utility.c` already cites |
| The dialog waits for a person instead of answering at once | A project choice for an interactive window; the answer given at once stays for every run nobody watches |
| The message bytes are read as UTF-8 | A project choice, UNMEASURED: the SDK says only `char` |
| A list whose parameter block or `saveNameList` the game rewrites while it is open finishes cancelled; a list dialog with no `saveNameList` shows `saveName`'s save as its one row | A project choice, UNMEASURED: what a PSP does in either case is not known |
| Circle answers No on a yes/no dialog and does nothing on an OK dialog; an error dialog shows `Game error 0x...` | A project choice taken with the pataport import, UNMEASURED; the SDK also names a BACK answer (3) that is never written |
| Option bit `0x80` on a 708-byte block takes Circle away | PPSSPP alone: a second-tier cell, PPSSPP-derived, not PSP-measured (below) |
| The savedata list's rows and focus row | Unchanged: as `savedata.c` already documents (PPSSPP as the behaviour reference, UNMEASURED) |

The second-tier cell (`docs/ARCHITECTURE.md`, "Current execution contract"): PPSSPP
`https://github.com/hrydgard/ppsspp`, revision `9e430c9729d2c0db6aeb0563d662a6f2c5a7a209`, `Core/Dialog/PSPMsgDialog.cpp`
(blob `faeec5d1f1875cf14c1119cff23f2e3fa357ca2c`), `PSPMsgDialog::Init`, and `Core/Dialog/PSPMsgDialog.h` (blob
`374116a42ab238baf4d3315764da89d1eeb3119a`), `SCE_UTILITY_MSGDIALOG_OPTION_NOCANCEL` and
`SCE_UTILITY_MSGDIALOG_SIZE_V3`. Only the bit's meaning and its 708-byte condition are taken; no PPSSPP code is
copied. It is labelled `PPSSPP-derived, not PSP-measured` in `hle_utility.c` (`msg_dialog_open_session`), logs its
first use once per run, and has a production-path regression in `tests/native/hle_thread_selftest.c`
(`test_msg_dialog_in_window`, case 3). No PSP measurement covers it; the PSP-HLE-UTILITY-DIALOG-001 captures
(issue #1386) concern dialog status and timing, not this option. A PSP measurement of the same scope supersedes it.
