# PROVENANCE.md — `src/core/nk_psp_*` (built-in PSP game decryption) and `src/core/nk_adhoc_*` (ad hoc transport)

The decryption boundary that turns the encrypted executable and modules of a game the user owns into plain ELF files,
locally, from the user's own disc image (issue #295). It was added in PRs #548 and #550, removed as a temporary measure
in PR #1187, and restored with built-in key tables after the maintainer's decision of 2026-10-27 to decrypt the way
PPSSPP does. The boundary is built to refuse PSP system software (`AGENTS.md` section 5), before any decryption step
runs: updater PSAR archives and the IPL's bare KIRK form by form, the tags on its refusal list,
`nk_psp_firmware_tags` (those of the Media Engine image, the system-menu index, updater files and the `flash0`
module tags that list names), by tag, and the disc's own `PSP_GAME/SYSDIR/UPDATE` folder by path. The game table carries no
key for the kernel, VSH, updater, Media Engine or system-menu tags on its refusal list. A library module a game ships on its own disc is opened only when the boundary reads it itself from
`PSP_GAME/USRDIR` of the user's game disc image and its header declares a user module (issue #3235). Only for
the two tags such a library carries (`0x457B05F0`, `0x457B06F0`) does the header count: the three older game-table
tags `0x00000000`, `0x02000000` and `0x4467415D` decrypt from any source whatever the header declares
([Encrypted executables](../../docs/SETUP.md#encrypted-executables)).

Derived work below uses the `derived-translated` classification
(`docs/provenance/INDEPENDENCE_MODEL.md`); none is "independent". The project-authored files are listed last.

## Experimental updater fonts (`LOCAL DELTA`, [#4314](https://github.com/Jstar269/nakagawa-recomp/issues/4314))

The following sources refer to PPSSPP revision `22ceb12c0afa96a801a48feb4f9f69bcbb986d19`.
The updater reader and both adapted tables are `derived-translated`, conveyed under GPL-3.0-or-later.
Codex wrote the C implementation and its project-specific interface, staging and tests. Claude Code added the
file lists of newer updaters ([#5341](https://github.com/Jstar269/nakagawa-recomp/issues/5341)); for them the sources are
PPSSPP `v2.0` (`30ac244e064748164c2ea4a135a597761aa1ab63`), where the first and third file below are unchanged.

- `nk_psp_psar_fonts.c` is derived-translated from the archive descriptions in `docs/PsarFileFormat.md`,
  `Core/ELF/PBPReader.h` and `Core/Util/PSARUnpack.cpp` (PPSSPP Project, GPL-2.0-or-later).
  `nk_psp_psar_fonts.h` is the project's own interface.
  The reader uses bounded unbuffered reads and never reads past a record for decryption. A file number counts only
  when a file list the reader opened gives it to one of the 18 fonts. It opens the lists of the common group and the
  first PSP model, by their fixed names, and unlike PPSSPP never tries a payload to see whether it is a list. Only the
  lists and the 18 named fonts go through zlib, and the fonts through the project's PGF and slot checks. Its DES is
  written from FIPS 46-3 and checked against OpenSSL; the constants are the standard's.
- `nk_psp_builtin_keys.c` and `.h` expose three isolated arrays via accessors. `psar_updater_key` serializes
  the raw words of `g_keyUPDATER_PSAR` from `Core/ELF/PrxDecrypter.cpp` (PPSSPP Project, GPL-2.0-or-later)
  in little-endian order. The reader expands this block recipe using the existing KIRK row 0x51.
  `psar_demangle_key` is the outer AES-CBC header key from row 0x55 of `ext/libkirk/kirk_engine.c`
  (KIRK-ENGINE by Draan and contributors, GPL-3.0-or-later), selected by `Core/Util/PSARUnpack.cpp`.
  `psar_list_keys` serializes the first five sets of `kTableKeys` from `Core/Util/PSARUnpack.cpp` (PPSSPP Project,
  GPL-2.0-or-later): each DES key big-endian, high word first, then its initial vector. No version selects the sixth
  set, so it was left out. None of these arrays is in the game recipes, key-file schema or flat KeyStore values.
- `nk_psp_prx.c` and `.h` expose the existing authenticated type 0/1 operation for one bounded block.
  `nk_psp_container.c` and `.h` expose only the fixed disc updater's extent to this reader.
  The game route still refuses updater paths, tags and forms. No version-1 recipe, console values or firmware
  bytes were added. The lists use the block recipe above; the code has no recipe for a list with another tag.

## Built-in key tables (`LOCAL DELTA`)

- Files: `nk_psp_builtin_keys.c`, `nk_psp_builtin_keys.h`.
- Upstream: PPSSPP, `https://github.com/hrydgard/ppsspp`, revision `b4386554795949491a26e51b7d74082bb9b2470f`.
  - `Core/ELF/PrxDecrypter.cpp` (SHA-256 `3ab45acda6b80752ce0c5aaef1abc3a80903beb2d9dfc59b477cfe8793660133`),
    Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later: the tag key arrays and the `g_tagInfo`/`g_tagInfo2` recipes.
  - `ext/libkirk/kirk_engine.c` (SHA-256 `cfd70093c3e6572b9862dc61cd99ebea117eb92feb3e19a9cd393f7a1af0598c`),
    KIRK-ENGINE by Draan and contributors, GPL-3.0-or-later: `kirk1_key`, the curve-1 ECDSA parameters and public
    point, and the keyvault rows the recipes use.
  - `ext/libkirk/amctrl.c` (SHA-256 `ec416616fcf8facf305e4969376ab15a933a4290915b5913d8ceef1cf0450c91`), amctrl.prx
    reverse engineering by tpu, no licence notice of its own (PPSSPP ships it under GPL-2.0-or-later beside
    KIRK-ENGINE): the `loc_1CD4`, `loc_1CE4` and `loc_1CF4` constants, as KeyStore values `amctrl.loc_1CD4/1CE4/1CF4`,
    and the keyvault rows 0x38, 0x39 and 0x63 (`kirk.keyvault.56/57/99`) the DRM BB MAC and cipher use (added
    2026-10-27 for PSN UMD images, phase 2). The disc PGD reader also uses `dnas_key1A90` as
    `amctrl.dnas_key1A90` for the flag-2 header MAC.
- Added 2026-12-20 ([#5126](https://github.com/Jstar269/nakagawa-recomp/issues/5126)), values unchanged: from PPSSPP
  `v2.0` (`30ac244e064748164c2ea4a135a597761aa1ab63`), `ext/libkirk/kirk_engine.c` (SHA-256
  `0e3a7086b21770e7c27435c7353302d3b465a7becbc6e762a165c13afe83e130`), KIRK-ENGINE, GPL-3.0-or-later: `kirk16_key`, as
  `kirk.cmd16.key`, and keyvault row 0x3A, as `kirk.keyvault.58`. The DRM BB MAC and cipher of type 2 use them with the
  user's own Fuse ID. The table holds no console value, and the KeyStore refuses a built-in `console.` entry.
- Added 2027-01-01 ([#2577](https://github.com/Jstar269/nakagawa-recomp/issues/2577)), values and array names unchanged,
  for reading the user's own encrypted saves only. Fifteen rows, exactly those `nk_psp_savecrypt.c` asks for, all from
  PPSSPP `v2.0` (`30ac244e064748164c2ea4a135a597761aa1ab63`):
  - `ext/libkirk/kirk_engine.c` (the same file and SHA-256 as the entry above), KIRK-ENGINE, GPL-3.0-or-later, nine rows
    of `keyvault`: mode 1 uses 0x03 (hash), 0x04 (header) and 0x53 (data), as `kirk.keyvault.3/4/83`; mode 3 uses 0x0C,
    0x0E and 0x57, as `kirk.keyvault.12/14/87`; mode 5 uses 0x10, 0x12 and 0x64, as `kirk.keyvault.16/18/100`;
  - `Core/HLE/sceChnnlsv.cpp` (SHA-256 `e6b031934354c8f9cb83a0d7a09409fbf44c387d9aeee8d198ae7cabb4f735c2`, blob
    `fb04d388d03278cb4c2248758dbcddf0f6dd00ab`), Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later: mode 3's masks
    `hash198C` (hash), `key199C` and `key19AC` (header), as `savedata.mask_2/3/4`; mode 5's `hash19BC`, `key19CC` and
    `key19DC`, as `savedata.mask_5/6/7`.

  A script copied the values out of the two files. Every PSP has the same ones: none is bound to a console, and nothing
  was added for the modes 2, 4 and 6, which are. Check: PPSSPP's own `EncryptData` and `UpdateHash`, built from that
  revision outside this repository, encrypted made-up data under a made-up game key in all three modes, and the reader
  gave every byte and hash back with these rows. One small answer per mode is in `tests/native/savecrypt_selftest.c`
  (`test_builtin_rows`). That agrees with PPSSPP, not yet with a PSP.
- Licence: the file is GPL-3.0-or-later, which both upstream licences permit; both copyright notices are kept in its
  header.
- LOCAL DELTA: the values and array names are unchanged. The file is C data in one table; a tag that appears in both
  upstream tables (a 144-byte and a 16-byte recipe with the same code) is one entry; the 144-byte keys keep upstream's
  32-bit words and the KeyStore serialises them little-endian, as upstream's byte view does on the PSP. Left out of the game tables:
  - every firmware container tag: `0x0B000000` (updater executable), `0x06000000` and `0x0E000000` (updater DATA.PSAR
    blocks), `0x0F000000` and `0x862648D1` (Media Engine image), `0x07000000` and the eighteen `sceResmgr_9DC14891`
    index.dat tags (`0x0B2B05F0` to `0x0B2B92F0`, `0x495BE403`). They are listed in `nk_psp_firmware_tags` only, so the
    game boundary can refuse them by name. Only the separate Experimental reader has the PSAR block recipe described above. `0x06000000` (the 1.00 updater) and `0x0B2B10F0` (the
    3.60 index.dat) are the two tags PPSSPP added after the pin, in `fb371af6bb7d13406fdfe7f23b6bbad6c47629a0` and `6a9b84a714e2e03470dcfebb223c8c4688e61e99`; a review on 2026-11-05 of
    the five upstream commits to `Core/ELF/PrxDecrypter.*` and `ext/libkirk` between the pin and
    `5b3ddcc0628585b7b091c9a9904dba58bb4118c8` found no new or changed game key, tag recipe or cipher fix missing here;
  - every `flash0` firmware-module tag, removed on 2026-11-17: the kernel-module families `0x4C94xxF0` (with
    `key_2DA8`), `0xCFEFxxF0` and `0x16D59E03`, the user-module family `0x457BxxF0` with `0x76202403`, and the
    VSH-module family `0x3802xxF0` (with `key_380210F0`, `key_380280F0` and `key_380283F0`) with `0x0F037303`, with
    their key arrays and the keyvault row `0x62` that only the kernel families name. They are listed in
    `nk_psp_firmware_tags` with the firmware container tags, so an encrypted module copied from a console's `flash0`
    is refused by name before any key lookup. (The refusal named the `0x457BxxF0` family and `0x76202403` "VSH"
    until 2026-11-28; their keyvault row, `0x5B`, is the user-module row the 2.00 user tag `0x3ACE4DCE` uses.)
  - carried again since 2026-11-28 (issue #3235), in their own table: `keys280_1` and `keys300_1`, the keys of the
    user-module tags `0x457B05F0` and `0x457B06F0`, values and names unchanged from the pinned `PrxDecrypter.cpp`
    (the bytes this repository carried before 2026-11-17 were compared with the pinned file again). A survey of 38
    retail discs found these two tags, and no other listed tag, on 78 library modules games ship under
    `PSP_GAME/USRDIR` (`libfont.prx`, `psmf.prx`, `libpsmfplayer.prx`, `libccc.prx`, `libadler.prx` and other SDK
    libraries), each declaring a user module in its header. The recipes are in `nk_psp_disc_library_tags`, not in
    the game table: `nk_keystore_load_builtin_disc_libraries` adds them for the disc route only, and both tags stay
    in `nk_psp_firmware_tags`, so the same bytes from any other source are refused before any key lookup. No other
    tag of the family, no kernel or VSH key and no keyvault row came back;
  - the type-3 DRM BB patch tag `0x89742B04`, the SPRX decrypt-mode pad `xor_91E0A9AD` and the KIRK command-2 results,
    which need the installing console's context (PBP/NPDRM);
  - the tables for `sceNpDrmGetFixedKey` (`key_357C`, `key_363C`) and the flag-1 key
    `dnas_key1AA0`. Disc PGD uses only flag 2, and so does PSP-EDAT data (#5124), whose version key
    comes from the file's own MAC_70: neither needs these values, and none was added for it.
  - every KIRK value no game recipe uses: curve 2, the signing key `kirk16_key`, and the keyvault rows no included
    recipe names (among them `0x4E`, the updater's, and `0x52`, the Media Engine image's). Since 2026-12-20,
    `kirk16_key` and row 0x3A are carried for console-bound DRM BB (#5126, above), and since 2027-01-01 the nine rows of
    the save modes (#2577, above).
- Regenerating: the table is a mechanical extraction of the two pinned files under the rules above. A refresh pins a new
  revision here, records both SHA-256 values, and keeps the exclusions.

## Container and KIRK engine (`LOCAL DELTA`, restored from PR #548)

- Upstream: John-K/pspdecrypt, `https://github.com/John-K/pspdecrypt`, revision
  `c156627db7634d395c380c0a9589130f603307fc`, `LICENSE.TXT` GNU GPL version 3 (no later-version grant). Its
  `PrxDecrypter.cpp` descends from PPSSPP's (GPL-2.0-or-later).
- Files and their upstream paths:
  - `nk_psp_kirk.c/.h` from `libkirk/kirk_engine.c/.h` (KIRK-ENGINE, GPL-3.0-or-later per its own notice);
  - `nk_psp_aes.c/.h` from `libkirk/AES.c/.h` (public-domain Rijndael notice kept), GPL-3.0-only;
  - `nk_psp_sha1.c/.h` from `libkirk/SHA1.c/.h` (public-domain SHA-1 notice kept), GPL-3.0-only;
  - `nk_psp_kle.c/.h` from `kl4e.c/.h`, GPL-3.0-only;
  - `nk_psp_prx.c/.h` from `PrxDecrypter.cpp/.h`, GPL-3.0-only.
- LOCAL DELTA: portable C99; every embedded key, tag table and PSAR constant removed (recipes come from the KeyStore,
  which the built-in tables above fill); KIRK operations thread a context so a missing entry fails closed by name. Each
  file header lists its own changes. The 2026-10-27 restoration changed only `nk_psp_prx.c`'s missing-recipe message.
- LOCAL DELTA, 2026-11-18: `nk_psp_kle.c` takes its probability contexts from the output offset and the
  `copyCountBitsProbs` index instead of the low bits of host pointers, and drops a pointer comparison that could never
  be true; `nk_psp_aes.c`'s `AES_cbc_decrypt` returns at once for an empty run; `nk_psp_kirk.c`'s `kirk4`/`kirk7`
  refuse an empty pass. In `nk_psp_kirk.c/.h` the CMD1 wrapping key is read from the caller's context for each
  command instead of a process-wide AES schedule, and CMD1, CMD4, CMD7 and CMD11 refuse an output size smaller than
  what they write. Each file header records its change.
- LOCAL DELTA, 2026-11-19: `nk_psp_kirk.c`'s CMD10 refuses an input shorter than the 0x90-byte CMD1 header with
  `KIRK_INVALID_SIZE` before it reads the mode or any other header field (it read them past a short input first).
- LOCAL DELTA, 2026-12-20 ([#5126](https://github.com/Jstar269/nakagawa-recomp/issues/5126)), `derived-translated`:
  `nk_psp_kirk.c/.h` add `kirk5` and `kirk8`, raw passes under the per-console key of KIRK commands 5 and 8. The key
  comes from the user's own Fuse ID (KeyStore entry `console.fuse_id`) and `kirk.cmd16.key`, adapted from
  `kirk_individual_key` (seed 1) in PPSSPP `v2.0`'s `ext/libkirk/kirk_engine.c` (hash above), which cites psdevwiki's
  Kirk page and uofw's KIRK ROM notes. Without the user's Fuse ID they refuse as `CONTEXT_REQUIRED`; the dispatch
  still does not take commands 5 and 8. PPSSPP-derived, not PSP-measured.
- LOCAL DELTA, 2026-12-22: `nk_psp_aes.h` declares the three Rijndael key-schedule and block functions with `u32` and
  `u8`, the types `nk_psp_aes.c` defines them with. The old `unsigned int` declarations conflicted wherever `uint32_t`
  is `unsigned long`, such as the New 3DS build. No behavior change.
- Licence note: a GPL-3.0-only file can be combined with the project's GPL-3.0-or-later files; the player and
  `nk_decrypt`, which link them, are conveyed under the GNU GPL version 3 (`NOTICE.md`).

## PSN UMD images (NPUMDIMG, `LOCAL DELTA`, phase 2)

A PSN release of a UMD game is an `EBOOT.PBP` whose `DATA.PSAR` is an NPUMDIMG image: the game's ISO in blocks,
encrypted with the DRM BB cipher and compressed with LZRC. These files turn it back into that ISO the way PPSSPP reads
it; the phase-1 disc route then runs unchanged.

- Upstream: PPSSPP, `https://github.com/hrydgard/ppsspp`, revision `b4386554795949491a26e51b7d74082bb9b2470f`.
- `nk_psp_amctrl.c/.h` from `ext/libkirk/amctrl.c` (SHA-256
  `ec416616fcf8facf305e4969376ab15a933a4290915b5913d8ceef1cf0450c91`) and `ext/libkirk/amctrl.h` (SHA-256
  `c2f4d9f24d86f9a6f5157de03a01707efee20d29d89edd68dbd2edbea2886d90`), "written by tpu". The upstream files carry no
  licence notice; PPSSPP ships them under its GPL-2.0-or-later licence beside KIRK-ENGINE (GPL-3.0-or-later), and the
  port is GPL-3.0-or-later. LOCAL DELTA: the MAC (types 1, 2 and 3) and cipher (types 1 and 2, decrypt) subset only
  (`sceDrmBBMacInit/Update/Final`, `bbmac_getkey`, `sceDrmBBCipherInit/Update/Final`); the KIRK passes go through
  the engine's `kirk4`/`kirk7` and the constants come from the KeyStore, so a missing one fails closed by name; the
  fuse-ID types (MAC type 2, cipher type 2, KIRK commands 5 and 8) fail `CONTEXT_REQUIRED` instead of running with a
  default fuse ID, and since 2026-12-20 ([#5126](https://github.com/Jstar269/nakagawa-recomp/issues/5126)) run when
  the KeyStore holds the user's own Fuse ID, as PPSSPP `v2.0`'s `ext/libkirk/amctrl.c` (SHA-256
  `99d1fd3f77f3dea4ae18c2c0e6c1d513984524c619da3bad9f3905e5465946cf`) does: row 0x3A for the MAC and `kirk5`/`kirk8`
  for the console's own key; local bounded buffers; a cipher run that is not a multiple of 16 derives its last keystream block in
  full; a MAC update that leaves only the previous full pad block chains it instead of dropping it; since 2026-11-18
  the cipher's counter base is derived once per `sceDrmBBCipherInit` instead of once per 2 KiB chunk. Not ported:
  `sceNpDrmGetFixedKey` and the encrypt direction. The disc reader adds `sceDrmBBMacFinal2` for
  plain and wrapped tags. It compares all 16 bytes and reports `NK_PSP_ERR_INTEGRITY` on mismatch.
- Disc PGD, `derived-translated`, GPL-3.0-or-later. `src/rt/pgd.c` adapts tpu's `pgd_open`,
  `pgd_decrypt_block` and `pgd_close` from PPSSPP `9e430c9729d2c0db6aeb0563d662a6f2c5a7a209`,
  `ext/libkirk/amctrl.c` (SHA-256 `99d1fd3f77f3dea4ae18c2c0e6c1d513984524c619da3bad9f3905e5465946cf`),
  and `PGD_DESC` and `pgd_valid_block_size` from `amctrl.h` (same hash as above). The later revision checks
  allocation in `pgd_open`. The DNAS table, `sceDrmBBMacFinal2`, `bbmac_getkey` and block decryption
  are unchanged from the pin above. LOCAL DELTA: require the game's key, check both header MACs before
  parsing the descriptor, bound padded ciphertext to the ISO member and read one block at a time.
  For DRM type 2, disc PGD and PSP-EDAT use the type-2 MAC and cipher above with the user's own
  Fuse ID (#5126). Without it they return `CONTEXT_REQUIRED`. The ioctl reports every setup failure, a failed MAC
  included, as `0x80510204`; the named boundary line keeps the cause. This mapping is
  PPSSPP-derived, not PSP-measured.
- PSP-EDAT data ([#5124](https://github.com/Jstar269/nakagawa-recomp/issues/5124)), 2026-12-19,
  `derived-translated`, GPL-3.0-or-later, in `src/rt/pgd.c` and `src/rt/pgd_api.h` with the HLE side in
  `src/rt/hle_npdrm.c`, `src/rt/hle_data.c` and `src/rt/hle_io.c`. Read at PPSSPP
  `101ac681742a484f8b0afdd6759d75af9040c27a`: `Core/HLE/scePspNpDrm_user.cpp` (SHA-256
  `13bc1c21200c7f016a81cd1765edd8fa7c297bb8a1f3090fabb7ea2f6bad9754`; no licence notice of its own,
  shipped under PPSSPP's GPL-2.0-or-later) for `sceNpDrmEdataSetupKey` (the `\0PSPEDAT` magic, the
  licensee-key check and `0x80550901`, the PGD at file offset 0x90 opened with no key) and
  `sceNpDrmEdataGetDataSize`; `Core/HLE/sceIo.cpp` (SHA-256
  `f94528f1526f2ab971fcf5020e925903863e82949ac6ad8e0407444e141c2fb6`, Copyright (c) 2012- PPSSPP
  Project, GPL-2.0-or-later) for ioctls `0x04100001`, `0x04100002` and `0x04100010`; and `pgd_open`'s
  `bbmac_getkey` branch in `ext/libkirk/amctrl.c` (the same SHA-256 as above). `bbmac_getkey` was
  already ported in `nk_psp_amctrl.c`. The format notes in `docs/pkg_notes.md` (SHA-256
  `1046ebeeab5d340590ba8d1aa4e9129ba8727326d5656c2db331e64ad9a762b8`) were read for the layout. No line
  was copied, and no key value was added: the reader uses `dnas_key1A90` and the keyvault rows and
  amctrl constants listed above. The start that `0x04100002` sets for a disc member's PGD, by pointer
  or as the value itself, follows `__IoIoctl` at PPSSPP `3bc60270eae3069f13dfbfdb7292a7e1375de6f6`
  (#5928; no line copied). LOCAL DELTA: an EDAT that wraps no PGD stops as `EDATA_NOT_DATA`
  where PPSSPP reads it as plain bytes; only the game's own disc member or a Memory Stick file opened
  read-only is decrypted; the PGD's base offset, data offset and padded size are bounded to the stored
  file in 64-bit arithmetic; and each failure is named once (`EDATA_*`). PPSSPP-derived, not
  PSP-measured. The tests build their EDAT files with key values made up in the test
  (`tests/native/test_fuzz_parsers.c`, `tests/native/hle_thread_selftest.c`).
- `nk_psp_lzrc.c/.h` from `Core/FileSystems/tlzrc.cpp` (SHA-256
  `ccf084593f0de93154597d47a470a7b539d4ca0cfa4773fddfd91c9a9e8a026a`), "based on benhur's code, rewrite by tpu",
  Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later, kept GPL-2.0-or-later with its notice. LOCAL DELTA: C99 with
  `size_t` lengths bounded at 64 MiB; a match distance decoded in 64 bits; a match copy and a literal stop at the first
  byte that does not fit; a literal-context shift past the byte width selects context 0; a stored stream whose
  declared size passes the output or its input fails instead of being truncated (2026-11-18).
- `nk_psp_npumdimg.c/.h` from `Core/FileSystems/BlockDevices.cpp` (SHA-256
  `d29e6d39dce987f2f88183bb0fe15112b1cba4fc09507be7a822e7bb4fb01029`, `NPDRMDemoBlockDevice`) and the `table_info`
  layout in `BlockDevices.h` (SHA-256 `8253d1c6f18b17d9c6023e59067e9e5a22b997b7703b67deb401f785f4a00fe5`),
  GPL-2.0-or-later, conveyed as GPL-3.0-or-later. LOCAL DELTA: a read-at callback instead of the FileLoader; PPSSPP's
  bounds checks kept and tightened (the whole table and every block inside the file, a 4 GiB image limit, a block a
  packaging tool marked or a short last block fails instead of being taken as read); the whole image is written to a
  temporary file and renamed into place with progress and cancel. Project-authored in the same file: the PBP
  identification, the PSOne Classic (`PSONE_CLASSIC_UNSUPPORTED`) and firmware refusals before any key lookup, and the
  ISO9660/`PARAM.SFO` check of the result (ECMA-119 and the PBP/SFO layouts).

## Encrypted saves (`nk_psp_savecrypt.*`, `LOCAL DELTA`, [#2577](https://github.com/Jstar269/nakagawa-recomp/issues/2577))

Reading a save that a PSP encrypted: the modes 1, 3 and 5 of a data file, its hash in PARAM.SFO's `SAVEDATA_FILE_LIST`
and the hashes in `SAVEDATA_PARAMS`. `derived-translated`. The runtime's save dialog reads with it
(`src/rt/savedata.c`); its keys are the fifteen rows added on 2027-01-01 (above).

- Upstream: Yakumo, `https://github.com/TeamGDB/Yakumo`, revision `0a506b81af44f4c70a3a197e81795891f5567968`,
  `profiles/mhp3rd/host/save_data/savedata_crypto.cpp` (SHA-256
  `48a3d9ed1e427e45ab5f53a55e7b93cb095ffda6a00dfc8b512ac68d1d3e469b`, blob
  `f26a4abc57df9fabf995705e00bbb95e3e7e6ba4`) and `savedata_crypto.hpp` (SHA-256
  `32bf165b4ca6175cce324824847ec5dfcd14d759931b0b8174968498f923bef0`, blob
  `5054146b5b3c8f2d25573b886de2e6cd3b3aedc1`).
- Notice: neither file has one of its own. The revision's `LICENSE` (blob `4169d16e1543d7e1d4a5df1840eb7f38d6968494`)
  is the MIT License, Copyright (c) 2026 PSPRecomp contributors and Copyright (c) 2026 Yakumo contributors.
  `nk_psp_savecrypt.c` carries its text and both lines; the translated files are conveyed as GPL-3.0-or-later.
- What was translated: the key slots and masks of each mode (`parameters`), `mode_hash`, `cmac`, `apply_stream`,
  `decrypt_data`, `data_file_hash`, `mode_from_flags`, `verify_param_sfo` and the layout constants of the header.
- Key values: none was taken. The upstream file holds fifteen as text; they were masked before the file was read, and
  the unit names KeyStore entries instead (`kirk.keyvault.N` and `savedata.mask_2` to `savedata.mask_7`, whose numbers
  are the upstream's).
- LOCAL DELTA: C over this project's `kirk4` and `kirk7`; only the reading direction (`encrypt_data` and
  `sign_param_sfo` are not ported); a file without a whole header, one over 64 MiB, and modes 3 and 5
  without a game key are refused; the key stream and the hash run in parts of 2 KiB; hashes are compared in full; a
  missing key fails by name; a PARAM.SFO that is not whole blocks is refused; and the unit wipes its own copies of what
  is derived from keys.
- LOCAL DELTA, 2027-01-01: a data file may end inside a block, as the ones PPSSPP writes do. The bytes that are there are
  decrypted, and the hash counts the rest of the last block as zeros. From `EncryptData` and `DecryptData` in PPSSPP
  `v2.0`'s `Core/Dialog/SavedataParam.cpp` (SHA-256 `f30e0fb0437e8fbe287f8f6c71c02dabe085d2a2f4f016863f9d4edb84d3ab03`,
  blob `62a9099fc955b6bc2c1aa8190fcf09ec3f21c055`), Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later; no line was
  copied.
- Evidence: Yakumo-derived and PPSSPP-derived, not PSP-measured. Open until a PSP answers: which mode it picks for a save,
  and a known answer, a save it wrote that this reader gives back. `tests/native/savecrypt_selftest.c` uses keys made up in the test;
  its encrypting side, which exists only there, follows the upstream's `encrypt_data` and `sign_param_sfo`.

## Restoration source

Every file except the built-in tables comes from this repository's own public history: the tree before PR #1187, at
commit `8ca38e6399064e1d76f9670ed4722d521fd21a9a^`. No code, table or key value came from any other tool.

- Byte-identical to those bytes when restored: `nk_psp_aes.c/.h`, `nk_psp_sha1.c/.h`, `nk_psp_kirk.c/.h`,
  `nk_psp_kle.c/.h`, `nk_psp_ec.c/.h`, `nk_psp_inflate.c/.h` and `nk_psp_prx.h`. Later changes are dated in each file's
  header and in this manifest (above for the ports, below for the project-authored files). The AES and SHA-1 ports
  keep their upstream layout and stay excluded from the trailing-whitespace hook (`.pre-commit-config.yaml`), as
  before PR #1187.
- Changed on restoration (each file's header or this manifest says how): `nk_psp_prx.c`, `nk_psp_container.c/.h`,
  `nk_psp_crypto.c/.h`, `nk_psp_keystore.c/.h`, `nk_decrypt_main.c`, `tools/nk_core/decrypt_tool.py` and
  `tools/test_psp_decrypt.py`.

## Project-authored files

`nk_psp_container.c/.h` (framing, decompression dispatch, the firmware refusal and, since 2026-11-28, the disc-file
route that reads a file out of a game disc image and applies the source rule of issue #3235), `nk_psp_keystore.c/.h`
(built-in and key-file loading, no PSAR entry name), `nk_psp_crypto.c/.h` (the error contract and result names), `nk_psp_ec.c/.h`,
`nk_psp_inflate.c/.h` and `nk_decrypt_main.c` (the `nk_decrypt` command line, with its `npumdimg` subcommand) are
project-authored from the format rules
and the standards their headers cite (FIPS 197, RFC 4493, FIPS 180, RFC 1950-1952, SEC 1). Since 2026-11-18,
`nk_psp_ec.c`'s `point_on_curve` refuses a coordinate that is not below the field prime (SEC 1 3.2.2.1), and in
`nk_psp_inflate.c` a failed raw retry of a zlib-looking stream reports into no buffer, so the zlib attempt's message
stays with the code it returns.

## Cheat files (`nk_cheats.*`, issue #2639)

The CWCheat reader, the load-time check and the applier. The CWCheat format has no specification; PPSSPP's
implementation is the public reference for it, and both files are translated from it.

- Upstream: PPSSPP, `https://github.com/hrydgard/ppsspp`, revision `c437463bc5cb78a0236312ad23f9c3b56fb9ae67`, GPL-2.0-or-later:
  `Core/CwCheat.cpp` (SHA-256 `9f542a111ade55dab0fd82f2a2db0646dbb23a53ebeb23e47b52651945cb65e3`, blob
  `0831a83f9fbabb3f900b546defe6589d7418b866`) and `Core/CwCheat.h` (SHA-256
  `a18d57f3d9fd5f0691be8a6f543e9217e43e7d24b04dbf26b7e87bab32231415`, blob
  `4d56915980a00590afb37e25c477949e49e680d7`). The symbols are `CheatFileParser::ParseLine` and
  `CheatFileParser::ParseDataLine` (the `_S`, `_G`, `_C` and `_L` lines), the `CheatOp` and `CheatOperation`
  types, `CWCheatEngine::InterpretNextCwCheat` (the fields of each code form), `CWCheatEngine::ExecuteOp` with
  `ApplyMemoryOperator`, `TestIf` and `TestIfAddr` (what a form does), and `CWCheatEngine::GetAddress` in
  `Core/CwCheat.h` (the `0x08800000` base and the `0x3FFFFFFF` mask).
- Notice: neither upstream file carries a copyright or licence line of its own at that revision. The two files
  here carry the notice PPSSPP's source files carry, `Copyright (c) 2012- PPSSPP Project.`, copied from the
  first line of `Core/Core.cpp` at the same revision (blob `fabfe45556560ec8e0b3c2c233629d249efdbbcc`); that
  file's notice and PPSSPP's `LICENSE.TXT` (blob `1c3210d9d1eaf47cc33a1e0c451f4704a765852d`) give the licence,
  GPL version 2.0 or later. Both files are conveyed as GPL-3.0-or-later.
- What follows PPSSPP and what does not. No line of PPSSPP's code was copied: the files are C99 over a host
  interface (`NkCheatHost`) where PPSSPP is C++ over its memory map, JIT cache and controller state. A reading
  of `nk_cheats.c` beside `Core/CwCheat.cpp` on 2026-11-16 found these parts following the upstream's
  structure closely, and the file header names them: the operation kinds of `OpKind`, in the order of PPSSPP's
  `CheatOp`; the operation record `CheatOp`, one per code as PPSSPP's `CheatOperation`, with a multi-write's
  `count`, `step` and `add` fields under the same names; `check_code`, whose switch over a code's top four bits
  and whose bit fields for each form are those of `InterpretNextCwCheat`; `run_cheat`, with one case per kind as
  `ExecuteOp` (the multi-write loop, the copy, the pointer walk and write, the tests that skip lines);
  `code_address` and `user_address` (`GetAddress`); and the line types and trailing-comment rule of
  `parse_text`. This project's own, with no counterpart in PPSSPP: the text reader's code, the load-time check
  that compiles a whole cheat to its operation list once and resolves each test's line count to the operation it
  continues at, the refusal of a write into translated code (PPSSPP writes and invalidates its JIT cache), the
  bound on what one frame can write, the whole-or-nothing apply with its undo journal, and every refusal by name
  where PPSSPP picks a meaning or skips.
- Evidence class: PPSSPP-derived, not PSP-measured (`AGENTS.md` section 7). Both files say so, and a run says
  so once, at the first VBLANK that applies cheats (`src/rt/cheats.c`).

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `core/nk_cheats.c` | PPSSPP `Core/CwCheat.cpp` (`CheatFileParser::ParseLine`, `CheatFileParser::ParseDataLine`, the `CheatOp` and `CheatOperation` types, `CWCheatEngine::InterpretNextCwCheat`, `CWCheatEngine::ExecuteOp` with `ApplyMemoryOperator`, `TestIf` and `TestIfAddr`) and `Core/CwCheat.h` (`CWCheatEngine::GetAddress`); the load-time check, the code-write refusal and the undo journal: this project | derived-translated (ledger: upstream_derived, record `nk_cheats_ppsspp_2639_20261116`); the load-time check, the code-write refusal and the whole-or-nothing apply are this project's own | `c437463bc5cb78a0236312ad23f9c3b56fb9ae67` | C99 over a host interface (`NkCheatHost`) instead of PPSSPP's memory map, JIT cache and controller state; a whole cheat is checked and compiled to an operation list when the file is read, where PPSSPP decodes each code every time it runs; a write into translated code is refused, at load and before every write, where PPSSPP writes and invalidates its JIT cache; a cheat applies whole on a frame or not at all (an undo journal, holds reported once per cause); comparisons are unsigned, and the 32-bit orderings of two addresses, which PPSSPP compares as signed, are refused; a section applies only when its `_S` disc ID is the run's; refused by name where PPSSPP picks a meaning or skips: a value wider than its form (PPSSPP widens a type 0x0 write), bits set where a form has zeros, a count of 0, an overlapping copy, a 0x6 base offset and its 0x1 and 0x9 lines, a test that guards no line, runs past the end or ends inside a multi-line code, an address outside user memory, types 0x9, 0xA, 0xB, 0xC and 0xF, and `_M` and `_N` lines (PPSSPP runs PSP Action Replay codes). The file header lists them. | SPDX GPL-3.0-or-later; PPSSPP copyright line (2012-, the form of `Core/Core.cpp`, since `Core/CwCheat.cpp` has none); Nakagawa Recomp authors copyright; derivation line naming the repository, revision, files and symbols; derived-translated label beside "PPSSPP-derived, not PSP-measured"; "conveyed as GPL-3.0-or-later" line; the note on where the PPSSPP line was taken from; modification list dated 2026-11-16, naming the parts that follow PPSSPP closely and the parts that are this project's own | 2 |
| `core/nk_cheats.h` | PPSSPP `Core/CwCheat.cpp` (`CheatFileParser::ParseLine`, `CWCheatEngine::InterpretNextCwCheat`, `CWCheatEngine::ExecuteOp`) and `Core/CwCheat.h` (`CWCheatEngine::GetAddress`) for the line types and code forms its comment lists and for `NK_CHEATS_ADDRESS_BASE`; the declarations: this project | derived-translated (ledger: upstream_derived, record `nk_cheats_ppsspp_2639_20261116`); the declarations are this project's own | `c437463bc5cb78a0236312ad23f9c3b56fb9ae67` | the interface of `nk_cheats.c` (`NkCheatHost`, `NkCheatConfig`, `NkCheatInfo`, `NkCheatSummary`, the `nk_cheats_*` functions and the limits), which has no counterpart in PPSSPP; the table of code forms is narrowed to the forms that run here, and the list of refusals is this project's | SPDX GPL-3.0-or-later; PPSSPP copyright line (2012-, the form of `Core/Core.cpp`); Nakagawa Recomp authors copyright; derivation line naming the repository, revision, files and symbols; derived-translated label beside "PPSSPP-derived, not PSP-measured"; "conveyed as GPL-3.0-or-later" line; the note on where the PPSSPP line was taken from; modification note dated 2026-11-16 | 2 |

The saved choices of the player's Cheats panel (added 2026-12-01: `NkCheatConfig.choices`, `NkCheatInfo.key`,
`nk_cheats_choices_text` and the choices reader in `nk_cheats.c`) are this project's own. No CWCheat tool has them,
and nothing of PPSSPP was read for them; the format is described in `nk_cheats.h` under "Saved choices".

The runtime's side, `src/rt/cheats.c` and `src/rt/cheats.h`, is project-authored (`src/rt/PROVENANCE.md`). The
tests are project-authored on synthetic guests, with made-up disc IDs and addresses: `tests/native/test_nk_cheats.c`,
a harness in `tests/native/test_fuzz_parsers.c` and cases in `tests/native/hle_thread_selftest.c`; what they
expect of each code form follows PPSSPP's reading of it.

## Runtime ISO directory extensions ([#4918](https://github.com/Jstar269/nakagawa-recomp/issues/4918))

- Upstream: PPSSPP, `https://github.com/hrydgard/ppsspp`, revision
  `22ceb12c0afa96a801a48feb4f9f69bcbb986d19`, `Core/FileSystems/ISOFileSystem.cpp`,
  Copyright (c) 2012- PPSSPP Project. GPL-2.0-or-later, conveyed as GPL-3.0-or-later.
- LOCAL DELTA: The runtime follows the sector-local record walk in `ISOFileSystem::ReadDirectory`
  and the physical starting sector in `GetFileInfo` and `GetDirListing`. It retains the project's
  strict raw-extent spelling check (`parseLBN` is the behavior reference). It checks byte spans
  and refuses a directory with a wrong record length; another damaged record costs only its own
  file. No upstream code was copied verbatim.
- The pin has no Joliet, Rock Ridge or multi-extent implementation. The extension decoders and
  section mapping follow ECMA-119 (volume descriptors, directory records and file sections),
  the Joliet supplementary volume descriptor and IEEE P1281/P1282 (SUSP and RRIP).
  The name selection and refusal to traverse links are project choices.
  Evidence is synthetic and Experimental. Any trusted ledger reclassification remains with the maintainer.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `rt/iso_dir_walk.c` | PPSSPP sector-local record walk and physical starting sector | derived-translated | `22ceb12c0afa96a801a48feb4f9f69bcbb986d19` | Checked directory views, multi-extent section grouping, primary/RR/Joliet dispatch, physical starting sector lookup | PPSSPP and project copyright, GPL and modification note | 1 |
| `rt/iso_public.c` | ECMA-119, Joliet and SUSP specifications | project-authored | N/A | Joliet merge, Rock Ridge system-use dispatch, section mapping, directory cache, lookup, listing and logical reads | Project copyright and SPDX | 1 |
| `core/nk_iso.c` | ECMA-119, Joliet, SUSP and RRIP | project-authored | N/A | Descriptor, name and continuation validation for runtime use | Project copyright and SPDX | 1 |

## Ad hoc transport (`nk_adhoc_*`, issue #1139)

The transport seam of the PSP's ad hoc services, its in-process loopback medium, the relay wire
codec, the opt-in plain-TCP relay client, and Local play's LAN host (#4085). Only
`nk_adhoc_relay_client.c` (when the user opts in via **Online play** or **Local play** / `SR_ADHOC_ENABLED=1`) and
`nk_adhoc_lan_host.c` (hosting or finding rooms on the Local play card) open host sockets.
The card's UDP queries and replies are project-authored (#4085).

- Upstream for the medium's lobby and relay transport: PPSSPP, `https://github.com/hrydgard/ppsspp`, revision
  `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (the revision `src/rt/PROVENANCE.md` pins for the SAS envelope and
  CREDITS.md for texture replacement), `Core/HLE/proAdhocServer.cpp` (SHA-256
  `aa9f7546c881f5b7b47fafbfe2ffd14e5612d49bdc236617e24055ee29907525`, blob
  `bd32875a2fc00fde1529a91f7c9291439e8cf5a8`), Copyright (c) 2014- PPSSPP Project, GPL-2.0-or-later. That file is
  PPSSPP's port of Coldbird's aemu ad hoc server. Also used, at the same revision: `Core/HLE/sceNetAdhoc.cpp`
  (SHA-256 `36b4f0c4b9aaa1241ac10292eff4252e7f29413510ca4d50ea540a705f7594a3`, blob
  `4ec5b5bc43e9878d20326b853ae054fbc88fe606`, Copyright (c) 2013- PPSSPP Project) for the port offset,
  `Core/HLE/proAdhoc.h` (SHA-256 `58d08305844211df95c7fb99183d86c16b620d01d79bd540297b82af253523ea`, blob
  `26f574ef1b34c7787a56bbf129117e8d269291b2`) for the lobby packet layouts, and
  `Core/HLE/AdhocTransportRelay.cpp` (Copyright (c) 2012- PPSSPP Project, GPL-2.0-or-later) for
  `nk_adhoc_relay_client.c`'s listener backlog and connect state machine (`RelayBacklog`,
  `fillRelayBacklog`, `closeRelayBacklog`, `RelayTransport::PtpConnect`,
  `RelayTransport::PtpConnectPoll`).
- Protocol: Kethen/aemu_postoffice, `https://github.com/Kethen/aemu_postoffice`, commit
  `02abf18fd161a1639d9f93c48c4c46638c7c6d15`, the commit PPSSPP `3bc60270` pins. The relay codec takes from it facts
  only, as interoperation needs them: the packet layouts, opcode and init-type numbers and size limits in
  `aemu_postoffice_packets.h` (marked GPL-3.0-only) and `adhocctl/packets_v1.h` and `adhocctl/pspstructs.h` (PRO ONLINE
  notice, GPL version 3 or later), the two ports and the connection order in `design.md`, and the rule that a PDP
  or PTP length over its limit ends the session, which its client `client/postoffice.c` (marked GPL-3.0-only) also
  applies. No code is copied: a comparison on 2026-11-12 of the new files against every aemu_postoffice text file
  outside `ext/` and PPSSPP's ad hoc files found no copied line. The owner accepted aemu_postoffice's licence for
  imports on #1139 (2026-11-06); nothing is imported from it.
- Rewritten on 2026-11-12, in three rounds. The 2026-11-06 version followed the aemu_postoffice adhocctl server
  (`adhocctl/server_cpp/server.cpp` and `client.cpp`, marked GPL-3.0-only). The first round rewrote the lobby of
  `nk_adhoc_net.c` from PPSSPP, but two functions were carried over from the 2026-11-06 version with small edits
  rather than written again: `lo_login` (its duplicate-MAC loop and field copies) and `nk_relay_product_ok`, and
  with them two of aemu_postoffice's rules and terms: a nickname of 128 bytes refused, and "leader MAC" for the
  group's BSSID. An independent review of pull request #2549 found this. In the second round `lo_login`,
  `nk_relay_mac_ok`, `nk_relay_nickname_ok` and the checks in `nk_lobby_login` were deleted and written again from
  PPSSPP's `login_user_data` alone; the nickname rule is now PPSSPP's (refused only when its first byte is zero, so
  all 128 bytes of the field may be text, with no terminator), and the field is named the group's BSSID. That round
  left `nk_relay_product_ok`'s body as it was (only its comments changed), so an earlier head of the pull request
  still carried the 2026-11-06 body; a second review found this. In the third round that body was deleted and
  written again from `login_user_data`'s product code check (`Core/HLE/proAdhocServer.cpp:561-569` at `3bc60270`).
  All the login checks, the product-code check included, are now written from PPSSPP's `login_user_data`; nothing
  in them is from aemu_postoffice. The first round's author states that its session did not open aemu_postoffice's
  source; the second round's session opened neither aemu_postoffice's source nor the code it replaced. The third
  round's session opened no aemu_postoffice source; it had read the old product-check body earlier, while checking
  this record's wording, and wrote the new one from `login_user_data` without opening the old one again.

| Path (under `src/`) | Lineage | Classification | PPSSPP pin | Local modifications | Notice lines in the file header | Commits here |
| --- | --- | --- | --- | --- | --- | --- |
| `core/nk_adhoc_net.c` | lobby: PPSSPP `Core/HLE/proAdhocServer.cpp` (`login_user_data`, `logout_user`, `connect_user`, `disconnect_user`, `send_scan_results`, the opcode rules of `server_loop`); PDP half & loopback PTP streams: this project | derived-translated (ledger: upstream_derived, record `nk_adhoc_net_lobby_ppsspp_1139_20261112`); PDP and PTP loopback parts are this project's own | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` | C99 over fixed arrays (members newest first, groups by creation number, as PPSSPP's head-linked lists); a server send is an event on the receiver's queue, and a full queue drops and counts it as PPSSPP logs a failed send; peer id is the console index plus one instead of an IP; BSSIDs are numbered (`02:00` then the group count) instead of drawn at random; a MAC already logged in is refused; the login checks take C strings, so a product code must end after nine bytes and a nickname within 128 (inside the field the rules are PPSSPP's), and a refused login answers `NK_NET_BAD_ARG`; a login empties the event queue and sets both drop counts to zero; group numbers are 64-bit and a number whose BSSID (its low 32 bits) a live group holds is skipped; a request PPSSPP answers with a logout (a login while logged in included) logs the console out and answers `NK_NET_NOT_LOGGED_IN`; product-code overrides, chat, status log and timeouts left out; extended under #1139 with `nk_adhoc_pump`, `nk_adhoc_pdp_peek`, and loopback `nk_adhoc_ptp_*` stream callbacks. `nk_adhoc_drop_report` is this project's own. | SPDX GPL-3.0-or-later; PPSSPP copyright line (2014-); Nakagawa Recomp authors copyright; derivation line naming the file, revision and functions; derived-translated label; "conveyed as GPL-3.0-or-later" line; modification list dated 2026-11-12; the note that `lo_login` was rewritten after review | 7 |
| `core/nk_adhoc_net.h` | this project; its comment describes the lobby rules of PPSSPP's server | project-authored | N/A | the transport interface (`NkAdhocTransportOps`: lobby, PDP, PTP listeners/streams), result codes, the medium's test trace and the drop report | SPDX GPL-3.0-or-later; Nakagawa Recomp authors copyright | 7 |
| `core/nk_adhoc_relay.c` | this project, encoding the aemu_postoffice wire format above; `nk_relay_product_ok`, `nk_relay_mac_ok`, `nk_relay_nickname_ok` and the checks in `nk_lobby_login` from PPSSPP `proAdhocServer.cpp` `login_user_data` (all of them written from it on 2026-11-12, after review; nothing in them is from aemu_postoffice); `nk_relay_port_out`/`nk_relay_port_in` from PPSSPP `sceNetAdhoc.cpp` `offset_port_simple`/`reverse_port_simple`; the one shipped server preset, `socom.cc`, is PPSSPP's default server (`Core/Config.cpp`; first entry of `assets/adhoc-servers.json`) | derived-translated (ledger: upstream_derived, record `nk_adhoc_relay_codec_1139_20261112`); the rest of the codec, preset table, `nk_adhoc_relay_parse_server`, and Local play's address rules (`nk_relay_parse_ipv4`, `nk_relay_parse_ipv4_prefix`, `nk_relay_lan_address_ok`, `nk_relay_lan_peer_ok`, `nk_relay_lan_join_ok`; #4085, 2026-12-16) Nakagawa's mark on the name (`nk_relay_name_*`; #5842, 2026-12-23) and room tag (`nk_room_tag_*`; #4952, 2026-12-23 to 2026-12-25) are this project's own | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` | C99; the checks take C strings, so a product code must end after nine bytes and a nickname within 128, the fields' sizes (inside the field the rules are PPSSPP's: nine characters A-Z or 0-9, a MAC neither all ones nor all zero, a nickname refused only when its first byte is zero); the offset passed in rather than read from settings, and a relay port of 0 coming back as 0; `nk_relay_nickname_field_ok` checks a raw 128-byte field; `nk_adhoc_server_preset*` and strict `nk_adhoc_relay_parse_server`. The file header lists them. | SPDX GPL-3.0-or-later; PPSSPP copyright lines (2013-, 2014-); Nakagawa Recomp authors copyright; derivation and "conveyed as GPL-3.0-or-later" lines; modification list dated 2026-11-12; the note that all the login checks were written again from `login_user_data` after review, `nk_relay_product_ok` last | 8 |
| `core/nk_adhoc_relay.h` | this project; its header lists what each part was written from | project-authored | N/A | wire structs/constants, `NK_ADHOC_DEFAULT_SERVER`, preset API and `nk_adhoc_relay_parse_server` | SPDX GPL-3.0-or-later; Nakagawa Recomp authors copyright | 6 |
| `core/nk_adhoc_relay_client.c` | C99 non-blocking transport over `nk_adhoc_relay.h` and `nk_adhoc_net.h`; eager listener backlog up to `max_backlog` (`RelayBacklog`, `fillRelayBacklog`, `closeRelayBacklog`) and three-way connect state (`RelayTransport::PtpConnect` and `RelayTransport::PtpConnectPoll`, with the refused result they report, `SCE_NET_ADHOC_ERROR_CONNECTION_REFUSED`, which this file keeps as its own `PTP_STATE_REFUSED`) adapted from PPSSPP `Core/HLE/AdhocTransportRelay.cpp`; zero `aemu_postoffice` source used | derived-translated (conveyed as GPL-3.0-or-later; pending maintainer ledger re-attestation from `adhoc_relay_client_1139_20261116` to `upstream_derived`) | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HLE/AdhocTransportRelay.cpp`) | C99 non-blocking Winsock2/`poll(2)` TCP lobby (`27312`) & data (`27313`) relay client implementing `NkAdhocTransportOps`, bounded 512 KiB TX/RX channel buffers, dead-lobby detection, single-lookup async DNS worker thread with `AI_NUMERICHOST` IP literal fast path, and PTP slot reservation before frame consume; an ended PDP or listener stream opened again as PPSSPP's `pdp_postoffice_recover` and `ptp_listen_postoffice_recover` do, with this project's own waits (2026-12-23, #5661); Nakagawa's mark on the login's nickname (#5842, 2026-12-23) and the room rule (`room_*`; #4952, 2026-12-24 and 2026-12-25) are this project's own | SPDX GPL-3.0-or-later; PPSSPP copyright (2012-); Nakagawa Recomp authors copyright; derivation line naming PPSSPP `Core/HLE/AdhocTransportRelay.cpp`, revision and symbols; `derived-translated` and `conveyed as GPL-3.0-or-later` lines; modification list dated 2026-11-16 | 2 |
| `core/nk_adhoc_relay_client.h` | this project | project-authored (admitted under #1139) | N/A | `NkAdhocRelayClient`, `NkAdhocRelayConfig`, `nk_relay_client_*` declarations | SPDX GPL-3.0-or-later; Nakagawa Recomp authors copyright | 2 |
| `core/nk_adhoc_lan_host.c` | lobby: PPSSPP `Core/HLE/proAdhocServer.cpp` (`login_user_stream`, `login_user_data`, `logout_user`, `connect_user`, `disconnect_user`, `send_scan_results`, `get_user_state`'s timeout, the opcode rules of `server_loop`); the data relay, the source-address and subnet rule, the bounds, rates and timeouts, and the socket handling: this project, written from the wire format of `nk_adhoc_relay.h` as `nk_adhoc_relay_client.c` implements it (no `aemu_postoffice` source was opened or used) | derived-translated (ledger: upstream_derived, record `nk_adhoc_lan_host_lobby_ppsspp_4085_20261216`; #4085) for the lobby; the rest this project's own | `3bc60270eae3069f13dfbfdb7292a7e1375de6f6` (`Core/HLE/proAdhocServer.cpp`) | C99 over fixed arrays (members newest first, groups by creation number, as PPSSPP's head-linked lists); non-blocking Winsock2/POSIX sockets pumped by the caller, no thread; binds only the chosen loopback, private or link-local address; a source outside loopback and the served subnet closed before any byte is read; bounded connections, queues and per-second rates; refused where PPSSPP accepts: a MAC already logged in, a group MAC, a nickname with a control byte, a lobby flood that lasts (what is over the rate waits first); peer id a per-login number instead of the client's IP; BSSIDs numbered (`02:00` then the group count) instead of random; nickname and group-name bytes after the first zero byte zeroed, but for a room tag (#4952); CHAT read and dropped; the idle timeout on a clock that advances at most 250 ms per pump; two players whose games have different builds kept from each other, in the lobby and in the data relay (`room_mismatch`; #4952, 2026-12-24); this device's home-network addresses for the Local play card (`nk_lan_host_local_addresses`: `getifaddrs`, or Winsock's `SIO_GET_INTERFACE_LIST`); the test hook compiled only with `NK_LAN_HOST_TEST_HOOKS`; product-code overrides, status log and shutdown chat left out | SPDX GPL-3.0-or-later; PPSSPP copyright line (2014-); Nakagawa Recomp authors copyright; derivation line naming the file, revision and functions; derived-translated label; "conveyed as GPL-3.0-or-later" line; modification list dated 2026-12-16 | 1 |
| `core/nk_adhoc_lan_host.h` | this project | project-authored (ledger: project_authored_attested, record `nk_adhoc_lan_host_4085_20261216`; #4085) | N/A | `NkLanHost`, `NkLanHostConfig`, `NkLanHostLimits`, `NkLanHostStats`, `NkLanHostAddress`, the bounds, `nk_lan_host_*` declarations and the test hook (declared only with `NK_LAN_HOST_TEST_HOOKS`) | SPDX GPL-3.0-or-later; Nakagawa Recomp authors copyright | 1 |

The tests `tests/native/test_nk_adhoc_net.c`, `tests/native/test_nk_adhoc_relay.c`, `tests/native/test_nk_adhoc_relay_client.c` and `tests/native/test_nk_adhoc_lan_host.c` are project-authored with
synthetic MACs, names, product codes, and `127.0.0.1` loopback test sockets (never touching the internet); their expected lobby/PTP sequences follow the relay specification and PPSSPP's server (with `test_nk_adhoc_relay_client.c`'s backlog and refused-connect cases testing the `Core/HLE/AdhocTransportRelay.cpp` behavior adapted in `nk_adhoc_relay_client.c` at `3bc60270`).
