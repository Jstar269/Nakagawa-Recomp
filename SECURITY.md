# Security policy

## Supported versions

`main` and the latest release are supported (table below). The project does not claim a release-grade security posture: treat arbitrary
PSP and game inputs as untrusted. Parser and guest-span hardening is tracked in GitHub Issues.

| Version | Supported | Status / Support Policy |
| :--- | :--- | :--- |
| `main` | Yes | Active development line. Fixes for all security reports land here. |
| `v0.1.0` | Yes | First full release ([release notes](docs/RELEASE_NOTES_v0.1.0.md)). Fixes land on `main` and ship in the next release. |
| `v0.0.4` | No | Fourth experimental release ([release notes](docs/RELEASE_NOTES_v0.0.4.md)). Superseded by `v0.1.0`. It receives no fixes. |
| `v0.0.3` | No | Third experimental release ([release notes](docs/RELEASE_NOTES_v0.0.3.md)). Superseded by `v0.0.4`; it receives no fixes. |
| `v0.0.2` | No | Second experimental release ([release notes](docs/RELEASE_NOTES_v0.0.2.md)). Superseded by `v0.0.3`; it receives no fixes. |
| `v0.0.1` | No | First experimental release ([release notes](docs/RELEASE_NOTES_v0.0.1.md)). Superseded by `v0.0.2`; it receives no fixes. |

### Release policy

- The `main` branch remains the primary supported development line.
- Security fixes ship in subsequent releases. There are no backported security point releases.
- A release stops receiving security updates as soon as the next release is published; move to the newest
  release or to `main` to keep receiving fixes.

## Report a vulnerability

Do not open a public issue for a vulnerability, and do not attach proprietary game inputs, private
paths, secrets, or exploit data to a public thread.

Report privately with GitHub's **Report a vulnerability** button on the repository's
[Security tab](https://github.com/Jstar269/nakagawa-recomp/security). If that button is ever
unavailable, contact the repository owner through the private contact method on their GitHub profile
and ask for a secure channel before sending details.

Include the affected revision, impact, reproduction conditions, relevant logs with personal and game
data removed, and any proposed mitigation.

Rights holders with a concern about any file in this repository can use the same private channel; see
[NOTICE.md](NOTICE.md#legal-and-contact).

## How reports are handled

1. **Acknowledge** the report within 14 days, in the private advisory thread.
2. **Triage**: reproduce it, decide whether it is in scope (below) and rate its severity.
3. **Fix** in a private fork of the advisory, with a regression test that fails before the fix.
4. **Disclose**: merge the fix, then publish the GitHub security advisory (requesting a CVE when the issue warrants
   one) and note it in the release notes of the next release.
5. **Credit**: reporters are named in the advisory and release notes unless they ask to stay anonymous.

This is a volunteer project, so remediation time depends on severity and complexity; the reporter is kept informed
in the advisory thread throughout.

## Published vulnerability data

Fixed vulnerabilities are published as GitHub security advisories at
<https://github.com/Jstar269/nakagawa-recomp/security/advisories>, with affected and fixed revisions. When a
known vulnerability in a dependency does not affect this project, the dismissal records why (an OpenVEX-style
`not_affected` justification such as "vulnerable code not present" or "not reachable"), and the advisory or
dependency alert links it, so users can audit the decision.

## Secrets and credentials

- **Where they live.** Credentials the project uses exist only as encrypted GitHub Actions secrets or in the
  maintainer's local credential store, never in the repository. Secret scanning with push protection and the
  publication audit block a committed secret.
- **What exists.** Workflows use the per-run `GITHUB_TOKEN` (read-only by default; jobs request only the extra
  scopes they need) and two fine-grained tokens: one for the provenance workflows and one read-only token for the
  Trusted CI verdict. Neither runs pull-request code. The two update-signing secret keys are kept offline by the
  maintainer and are never in the repository or in CI ([`docs/RELEASE_SIGNING.md`](docs/RELEASE_SIGNING.md)).
- **Who can access them.** Only the maintainer (see [Governance and roles](CONTRIBUTING.md#governance-and-roles)).
- **Rotation.** Tokens are created with an expiry of at most one year and rotated before it, and immediately
  when exposure is suspected or a person with access leaves.

## Scope

In scope:

- memory safety and guest-to-host boundary issues in the runtime (`src/rt/`), including HLE handlers
  that read or write guest pointers;
- unsafe processing of malformed ELF/PRX/ISO/XB/PSMF or save inputs by the runtime, the Python
  translation tools (`tools/`), or the native player and its core library (`src/player/`, `src/core/`);
- path traversal or unsafe filesystem access in the VFS, extraction and staging tools, the native
  player;
- host-side hardware-runner and oracle tooling (`tools/psp_oracle/`) that talks to a connected device;
- every network connection the player can make, as `docs/SETUP.md` "Network use" lists them: the build-tool
  download, the update check and update download, RetroAchievements, cover art, Online play (the ad hoc relay and
  its server list) and the cheat database download;
- publication and provenance controls that could let private inputs, paths, keys, or traces reach the
  public tree, an export, or a CI log; and
- GitHub Actions workflows, dependencies, and release-packaging issues directly affecting this
  repository.

Out of scope:

- vulnerabilities in the original game, PSP firmware, or third-party products when used independently;
- compatibility bugs without a security impact; and
- reports that require redistribution of copyrighted game data.

This research software processes untrusted binary formats and is not sandboxed. Run it only on files
you are authorized to use.

## Encrypted PSP files

The player decrypts the encrypted executable and modules of a disc the user owns, locally, with built-in game tables
(`src/core/nk_psp_*`, [#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). It never reads a key file, and,
until the firmware route that #4143 tracks lands, it is built to refuse PSP system software: it refuses those files by tag, by form and, in a disc image, by path,
before any key is read, and carries no key for the kernel, VSH, updater, Media Engine or system-menu tags on its
refusal list ([Encrypted executables](docs/SETUP.md#encrypted-executables)). The user's own firmware, which
`AGENTS.md` section 5 allows, will come through a separate route with its own boundary
([Your own firmware](docs/SETUP.md#your-own-firmware), [#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143)). Every container is
size-bounded, integrity-checked (CMAC, SHA-1 or ECDSA) before its payload is used, and each output is validated as
ELF32/MIPS before it is kept; one it cannot decrypt is refused by name. Every file is treated as untrusted input by the bounds-checked, fuzzed parsers listed in
[`docs/PARSER_SAFETY_INVENTORY.json`](docs/PARSER_SAFETY_INVENTORY.json).

## Digest inventory

Every digest the project's own code computes is classified here by what it is for (the review was
[issue #969](https://github.com/Jstar269/nakagawa-recomp/issues/969)). PSP-defined algorithms, Git object
identities and format checksums are never replaced. Project-controlled integrity checks use SHA-256, the
project default: provenance, attestation, packages, prerequisites, toolchain, SBOM, fonts, shaders and the
VFPU tables at load all rest on it, as does the keyed digest (HMAC-SHA-256, RFC 2104) that names an Ace soft-shadow
texture ([`ENHANCEMENT_CONTRACT.md` 10.23](docs/ENHANCEMENT_CONTRACT.md#1023-soft-shadows)), so SHA-256 is classified
as a whole and has no rows below.

Every other use is one row. `python -m unittest tools.test_lint_docs` scans the tracked production files
under `tools/` and `src/` (test files are oracles and are skipped) for `hashlib` calls other than SHA-256,
`zlib` CRC-32 and Adler-32, hand-rolled FNV and CRC-32 helpers, found by their primes and polynomials,
and hand-rolled SHA-1 and MD5, found by the constants only they use (SHA-1's fifth initial word or last
round constant, MD5's first sine constant). A file that only calls another file's SHA-1 has no row. It fails when a file and algorithm pair is missing here or a row names a pair the scan no longer finds.

| File | Algorithm | Purpose | Disposition |
| --- | --- | --- | --- |
| `tools/homebrew_corpus.py` | SHA-1 | Git blob ID of a sample file, compared with the blob ID `tests/fixtures/homebrew_corpus/corpus.json` pins for it | Keep: Git object identity |
| `tools/nid_name_proof.py` | SHA-1 | PSP NID derivation (`sha1(name)[0:4]`, little-endian), the one `nid_of` that `tools/gen_nidnames.py` uses | Keep: the PSP defines it |
| `tools/ppsspp_ref.py` | SHA-1 | WebSocket handshake check of `Sec-WebSocket-Accept` (RFC 6455 section 4.2.2) | Keep: the protocol defines it |
| `tools/provenance_attest_verify.py` | SHA-1 | Git blob ID of a file a `PROVENANCE.md` row declares imported byte-identical, compared with the row's recorded blob ID (a SHA-256 column, where present, is checked too) | Keep: Git object identity |
| `tools/verify_vfpu_provenance.py` | SHA-1 | Git blob ID of a VFPU table against the pinned upstream tree | Keep: Git object identity |
| `tools/validate_assets.py` | MD5 | Reads legacy, unversioned local asset references; new ones are versioned SHA-256 | Keep: legacy compatibility only, not a security check |
| `tools/extract_xb.py` | CRC-32 | PNG chunk checksum | Keep: the format requires it |
| `tools/make_app_icon.py` | CRC-32 | PNG chunk checksum | Keep: the format requires it |
| `tools/nk_cli.py` | CRC-32 | PNG chunk checksum | Keep: the format requires it |
| `tools/ppm2png.py` | CRC-32 | PNG chunk checksum | Keep: the format requires it |
| `tools/ppsspp_ref.py` | CRC-32 | PNG chunk checksum | Keep: the format requires it |
| `tools/publish_audit.py` | CRC-32 | PNG chunk checksum of a screenshot the local hooks let through before admission ([#5111](https://github.com/Jstar269/Nakagawa-Recomp/issues/5111)); the file's integrity as a PNG, not a security check | Keep: the format requires it |
| `tools/stage_install.py` | CRC-32 | The public CRC-32 table, computed as data, so that the scan of a release package for original game bytes ([#3907](https://github.com/Jstar269/Nakagawa-Recomp/issues/3907)) does not count it; nothing is hashed with it | Keep: not used as a checksum or a security check |
| `src/rt/hle_kernel_utils.c` | MD5 | `sceKernelUtilsMd5*`: the digest a game asks the PSP's system library for (RFC 1321) | Keep: the PSP defines it, not a security check |
| `src/rt/hle_kernel_utils.c` | SHA-1 | `sceKernelUtilsSha1*`: the digest a game asks the PSP's system library for (RFC 3174) | Keep: the PSP defines it, not a security check |
| `src/rt/fbcap.c` | CRC-32 | PNG chunk checksum of F12 screenshots | Keep: the format requires it |
| `src/player/player_ui_test.c` | CRC-32 | PNG chunk checksum of the UI regression player's synthetic sample badges | Keep: the format requires it |
| `src/core/nk_psp_inflate.c` | CRC-32 | gzip member trailer of a decrypted PSP payload (RFC 1952) | Keep: the format requires it |
| `src/core/nk_zip.c` | CRC-32 | ZIP entry checksum of save backups (store-only archives, APPNOTE 4.4.7), checked for every entry before a restore writes anything; `src/core/nk_steam_shortcuts.c` also calls `nk_zip_crc32` for the app ID Steam derives for a non-Steam shortcut (the CRC-32 of the quoted executable path and name, top bit set), an identifier in the user's own Steam library, not a security check | Keep: the format requires it; Steam defines the app ID |
| `src/core/nk_disc_verify.c` | CRC-32 | Disc verification: a whole disc image's CRC-32, compared with Redump's PSP list (the bundled one, or the user's import) together with the SHA-1 below | Keep: Redump lists both; they identify a dump and are not a security check |
| `src/core/nk_disc_verify.c` | SHA-1 | Disc verification: the file's own FIPS 180-4 SHA-1 of a whole disc image, the key into Redump's PSP list | Keep: Redump lists it; it identifies a dump and is not a security check |
| `src/core/nk_psp_sha1.c` | SHA-1 | The SHA-1 core of the KIRK model (`nk_psp_kirk.c` command 0x0B) and PRX decryption (`nk_psp_prx.c`) | Keep: the PSP defines it |
| `src/rt/h264_ffmpeg_sub/libavutil/sha.c` | SHA-1 | Vendored FFmpeg `av_sha`, imported byte-identical; in the built subset, `libavutil/random_seed.c` folds entropy into a seed with it | Keep: vendored upstream code, not a project integrity check |
| `src/core/nk_disc_verify.h` | CRC-32 | The disc-verification CRC-32 interface (`nk_crc32_update`) | Keep: Redump lists it; it identifies a dump and is not a security check |
| `tools/nk_core/disc_verify.py` | SHA-1 | Disc verification: a whole disc image's SHA-1, the key into Redump's PSP list | Keep: Redump lists it; it identifies a dump and is not a security check |
| `tools/nk_core/disc_verify.py` | CRC-32 | Disc verification: a whole disc image's CRC-32, checked with the SHA-1 match | Keep: Redump lists it; it identifies a dump and is not a security check |
| `tools/code_capture.py` | FNV-64 | The FNV-1a 64 implementation (`fnv1a64`, which `tools/codegen.py` uses as `codegen.fnv1a64`): names shared units and symbols, code-capture files, and the digest of an overlay's leading bytes, mirrored by `src/rt/guest_interp.c` `sr_module_code_fnv1a64`; the staged module identity itself is SHA-256 (`file_sha256` in `tools/codegen.py`) | Done in #1920: staged-module identity is SHA-256, `GENERATED_CODE_ABI_EPOCH` is 3, and `tools/test_package_cache.py` checks that older packages are refused. The FNV-64 that remains is not an identity check |
| `src/rt/guest_interp.c` | FNV-64 | Digest of an overlay's leading bytes in guest memory (`sr_module_code_fnv1a64`), checked on instruction-cache invalidate; the staged file is identified by SHA-256 (`sr_module_code_sha256`) | Done in #1920: staged-module identity is SHA-256. The FNV-64 that remains says whether an overlay is present, not whose file it is |
| `tools/codegen.py` | FNV-32 | Self-modifying-code block record (`stale_fnv1a`), mirrored by `src/rt/stale_code.c` | Keep: change detector |
| `src/rt/stale_code.c` | FNV-32 | Self-modifying-code detection (`sr_stale_fnv1a`), checked per block | Keep: performance-critical change detector |
| `tools/psp_oracle/parse_golden.py` | FNV-64 | The GE corpus window digest (`ge_window_fnv1a64`): the ge-raster probe's on-device window digest, which `test_ge_raster_cells_match_psp` compares; the corpus's raw-record identity is SHA-256 | Keep: mirrors the on-device digest and is checked against the rows it covers |
| `tools/psp_oracle/insn_trace.py` | FNV-32 | Checks that the insn-trace probe ran the header's fixture words, against the probe's own FNV-1a report; the trace identity itself is SHA-256 | Keep: mirrors the on-device check |
| `src/rt/perf.c` | FNV-64 | Says whether a shown frame's colours are those of the last frame sampled (`sr_perf_content_frame`, `SR_CONTENT_CADENCE` only); FNV-1a's step on whole pixels with a shift | Keep: change detector for a developer count, not integrity; a collision counts one changed picture as repeated |
| `src/rt/mpeg.c` | FNV-64 | Names a decoded YCbCr picture by its plane bytes, so the `SR_MPEGAV` measurement gives a copy the player converts the picture's presentation time; computed only while `SR_MPEGAV` is on | Keep: measurement key, not integrity |
| `src/rt/hle_mpeg.c` | FNV-64 | Matches an audio block a guest player outputs to the sceMpeg block it copied (`psmf_av_content`, `SR_MPEGAV` only) | Keep: measurement key, not integrity |
| `src/rt/h264_mf.c` | FNV-64 | Says whether Media Foundation gave a picture from long before for a movie unit that was cut off (`picture_mark`): the last 17 pictures' luma, kept in memory only; the last picture is then shown once more | Keep: tells pictures apart, not integrity; a collision could only repeat one picture where a movie was cut off |
| `src/rt/ge.c` | FNV-64 | Two uses. Says whether an `SR_VRAMDUMP` raw image read back for the VRAM viewer's Capture row is still the image this run wrote (`ge_vram_capture_digest`); a missing, resized or changed file is refused, not shown. Change detection for a decoded movie picture the media HLE noted (`sr_movie_rows_hash`, #2111): a word-wise FNV-1a fold with a high-half fold after each multiply, checked again before a GE frame is taken for a movie frame; computed only while `SR_MOVIE_UPSCALE` is on. It is probabilistic: a collision keeps a changed note and only chooses the presentation upscaler. Whether a texture is a copy of a picture is decided by comparing bytes, not by this hash. `movie_mutant_fold` is the earlier fold, built only into the movie selftest's mutant | Keep: change detectors, not integrity or security checks: the capture digest is a debugging aid's check on the run's own file, the movie hash only chooses presentation |
| `src/core/nk_cheats.c` | FNV-64 | Names a cheat in the Cheats panel's saved choices (`cheat_key`, #2639): FNV-1a over the cheat's name and its code lines, so a saved choice finds its cheat again after the file is edited around it; a choice that names no cheat in the list is ignored | Keep: a name for a saved choice, not an integrity or security check; it gates no data, and the cheat itself is checked before it runs |
| `src/rt/savedata.c` | FNV-64 | Content identity in a SAVE's transaction record: crash recovery deletes or restores a save file only when its size and FNV-1a 64 match the recorded previous or new content, and the record's own hash finds a torn record | Keep: matches a save's own files after a crash, not a security check |
| `src/rt/ge.c` | FNV-32 | GE transition trace draw identity and watched-buffer hash | Keep: trace key, not integrity |
| `src/rt/gpu_sdl3vk/ace_ui.c` | FNV-64 | Says whether the notes beside the touch buttons are those of the present before (`note_key`, #5939): FNV-1a over their texts, the window and the buttons' area; kept in memory only | Keep: change detector, not integrity; a collision could only leave a note where the one before it stood |
| `src/rt/gpu_sdl3vk/ge_gpu.c` | FNV-64 | Texture cache key | Keep: cache key, not integrity |
| `src/rt/gpu_sdl3vk/pipeline_cache.h` | FNV-64 | Damage check of the on-disk Vulkan pipeline cache's driver data (`nk_pcache_fnv1a64`), and the name of the embedded shader set it was made for; `ge_gpu.c` also uses it to tell whether the driver's data changed before saving | Keep: catches a truncated or damaged cache file in the user's own folder, not a security check; the driver validates the data it is given |
| `src/rt/motion_match.c` | FNV-64 | Sort and lookup key of a PRIM's signature and key in the draw matcher (`sig_hash`, `key_hash`); every hash match is confirmed by comparing the fields themselves | Keep: hash-table key, not integrity |
| `src/rt/motion_tap.c` | FNV-64 | Says whether a PRIM's index bytes are the same in two frames (`fnv1a64`), so the in-between builder pairs their vertices by position only then; the bytes themselves are not kept | Keep: change detector, not integrity; a collision could only misplace vertices in one in-between frame |
| `src/rt/asset_index.h` | FNV-64 | Slot of a case-folded name in a directory listing's open-addressed name table (`sr_vfs_name_fold_hash`), so a merge finds an earlier spelling without scanning every entry; every slot match is confirmed with `sr_vfs_strcasecmp` | Keep: hash-table key, not integrity |
| `src/core/nk_xb.c` | FNV-32 | In-memory path table that finds duplicate paths while writing an XB archive | Keep: hash-table key |
| `src/core/nk_json.c` | FNV-64 | Per-object key table that finds a duplicate member key while parsing (`json_key_hash`); every hash match is confirmed by comparing the keys themselves | Keep: hash-table key, not integrity |
| `src/core/nk_memstick_layout.c` | FNV-64 | Says whether the names, sizes and times of the old save folders changed between two steps of the first move to the shared Memory Stick (`move_stamp_mix`); each save is checked by SHA-256 before and after its copy, and all of them again before the stick is put in place | Keep: change detector, not integrity |
| `src/core/nk_platform_win32.c` | FNV-64 | Non-cryptographic hash of the data-folder path (`single_instance_hash`), used only to name the launcher's single-instance mutex and its owner page | Keep: a name, not integrity; a collision only makes two data folders share one launcher |
| `tools/nk_core/iso_inspect.py` | FNV-32 | Disc-path suffix that keeps two disc modules with the same file name apart in the per-title module folder (`disc_module_qualified_name`), mirrored by `src/player/player_state.c` | Keep: file-name key, not integrity |
| `src/player/player_state.c` | FNV-32 | Same disc-path suffix for the player's disc check (`player_module_qualified_name`), matching `tools/nk_core/iso_inspect.py` | Keep: file-name key, not integrity |
| `src/player/player_state.c` | FNV-64 | Names the image a build queue entry builds from (`player_rebuild_image_key`, #4923): FNV-1a over the image's path, compared with the library's images of the entry's disc ID; kept for the session only | Keep: picks one of a few library entries, not integrity or security; a collision between two images of one disc ID could only build from the first of them, as before #4923 |
| `src/player/player_ui_test.c` | FNV-64 | Rendered-frame hash printed by the player's UI test mode | Keep: test fingerprint |
| `src/ui/backend/nk_ui_sdlr.c` | FNV-32 | Glyph atlas cache key | Keep: cache key, not integrity |
| `src/ui/backend/nk_ui_vk.c` | FNV-32 | Glyph atlas cache key, as in `nk_ui_sdlr.c` | Keep: cache key, not integrity |
| `src/ui/nk_ui_widgets.c` | FNV-32 | Picks a placeholder art tint from a key | Keep: not a digest check |
| `src/ui/nk_ui_dump.c` | FNV-64 | Digest of a frame's draw list (`nk_ui_draw_list_digest`, #4027): commands, vertices, indices, text, waves and image serials, so the launcher presents a frame only when it differs from the one shown | Keep: change detector, not integrity; a collision keeps the window on the previous picture until the next event or the one-second heartbeat |
| `src/player/ui/player_ui_nk.c` | FNV-64 | The launcher's frame key (`player_ui_frame_key`, #4027): the draw-list digest with the window's pixel size, safe area and ground colour | Keep: change detector, not integrity, as `nk_ui_dump.c` |
| `src/player/ui/scr_settings.c` | FNV-64 | Content key of the Settings licence viewer's wrapped-line cache (`settings_license_doc_hash`): FNV-1a over every line of the open licence document (not only the lines in view), compared with the cached key so the wrap is redone when the text, the document, the width, the text scale or the font changed | Keep: change detector, not integrity or security; the cache also compares the document kind, the line pointers (list, first, last) and the line count, and a collision could only show a stale wrap until the next change |
| `src/platform/n3ds/lite_frame.h` | FNV-32 | Fingerprint of the 16 x 9 picture-centre samples of a presented New 3DS frame (`nk_lite_sample_top`), written to the `LITE_SCANOUT` device-log line so a run shows whether early frames changed | Keep: change detector in a device log, not integrity |

Outside the scan: the vendored FFmpeg subset compiles its byte-identical `libavutil/sha.c`
([`src/rt/h264_ffmpeg_sub/PROVENANCE.md`](src/rt/h264_ffmpeg_sub/PROVENANCE.md)), used only by its own
`random_seed.c`; the NIDs of the PSP's own MD5 and SHA-1 functions and the `eap_md5` registry key are guest-visible API names, not
host digests; and provenance tools use Git's own object and commit IDs.

## Assurance case

Why the project's security requirements are met, in brief:

- **Threat model.** The attacker controls the files a user feeds in (ISO, ELF/PRX, archives, saves, fonts) or tries
  to slip a change into the repository or its supply chain. The project runs no user accounts or network services of its
  own; a user's game files, and any sign-in token an opt-in feature keeps, stay on their machine.
- **Trust boundaries.** (1) User files → the parsers in `src/core/`, `src/player/`, `src/rt/` and `tools/`.
  (2) Guest code → host memory, crossed only through HLE handlers that validate every guest pointer and size.
  (3) Contributions → `main`, crossed only through reviewed pull requests with required CI.
  (4) Private inputs → the public tree, crossed only through the publication and provenance gates.
  (5) The player's opt-in network features → the player, each crossed only after its own opt-in, with the hosts
  and payloads in `docs/SETUP.md` "Network use". Check for updates also accepts only this repository's release
  pages and assets, through a bounded parser and HTTPS to allowlisted GitHub hosts, and keeps a downloaded ZIP only
  if the release's checksum file carries both update signatures
  ([`docs/RELEASE_SIGNING.md`](docs/RELEASE_SIGNING.md)) and the ZIP matches the SHA-256 in that file.
- **Secure design principles applied.** Fail closed: unsupported behaviour stops with a named reason instead of
  guessing. Complete mediation: every guest-to-host access is checked against the guest span. Least privilege:
  workflows default to read-only tokens and pin every action by commit. Economy of mechanism: one runtime,
  one dispatch path, no permissive switches. Defence in depth: a file that passes one check is still
  bounds-checked by every later parser.
- **Common weaknesses countered.** Memory errors (CWE-119/787/125): bounds-checked parsers with hostile-input tests
  ([`docs/PARSER_SAFETY_INVENTORY.json`](docs/PARSER_SAFETY_INVENTORY.json)), ASan/UBSan parser fuzzing in the hosted native gates
  (`fuzz-parsers`) and in ClusterFuzzLite (nightly, and on pull requests that touch its targets), and CodeQL on every
  change before it lands. Path traversal (CWE-22): the VFS and extraction tools refuse paths outside their roots;
  the emulated Memory Stick refuses to create or truncate a file through a junction or symbolic link already in place,
  checking where the file would land before it touches the file system, and refuses to open for writing a file with
  more than one hard link (such a file still opens for reading); a link swapped in by another program during the
  open itself is outside this check. The prerequisite installer refuses archive member names and link targets
  Windows would not store as written (a drive or stream colon, a trailing dot or space, a device name). Uncontrolled
  DLL search path (CWE-427): a library the player or a title executable loads by name after start-up is looked for
  only in the program's own folder and System32; in a package, the libraries they import are staged beside them,
  which Windows searches first. Integer overflow
  (CWE-190): checked size arithmetic before forming host pointers. Supply chain: hash-pinned Python
  dependencies, pinned toolchain downloads verified by SHA-256, Dependabot, dependency review, OSV-Scanner and
  OpenSSF Scorecard. Leaked secrets: secret scanning and a publication audit on every push.
