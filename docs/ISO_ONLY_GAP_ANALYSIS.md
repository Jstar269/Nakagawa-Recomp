# Gap Analysis: Achieving Authentic Execution from "Program + ISO"

> **Status: CURRENT — maintained LLE gap analysis.** This document distinguishes
> existing bounded ISO helpers from the remaining retail-preparation gaps. Its proposed
> cryptography, middleware, and firmware work is not implemented merely because
> it appears in a resolution column. The current player performs bounded ISO/PARAM.SFO
> inspection, staged XB extraction, and package build/launch for supported inputs. It
> decrypts a UMD disc image's encrypted executable and modules locally with built-in
> tables (#1494), and still accepts a decrypted copy the user supplies.
> The runtime now also serves guest reads from the
> read-only archive-backed VFS (#298) when `SR_DATAROOT` holds `.xb` archives.

## 1. Architectural Correction & Superseded Recommendations

> [!IMPORTANT]
> **SUPERSEDED ARCHITECTURAL NOTE:**
> An earlier iteration of this document proposed wholesale High-Level Emulation (HLE) bridges for `libfont.prx`, `scePsmf_library.prx`, and `scePsmfP_library.prx`, as well as replacing the Sony PGF font engine with `stb_truetype.h`.
>
> **Those recommendations are formally superseded and rejected as permanent architectural solutions.**
>
> Under the project's guiding doctrine:
> $$\text{CORRECTNESS / FIDELITY} > \text{ARCHITECTURAL CLEANLINESS} > \text{GENERALITY} > \text{SHORT-TERM EASE}$$
> Nakagawa Recomp prioritizes **genuine guest execution** over convenience. Bypassing authentic guest middleware, hardcoding memory flags, and substituting TrueType rasterization introduces subtle visual defects, UI text clipping, and architectural fragmentation.

---

## 2. Updated Gap Analysis Matrix: True LLE Resolution Path

The matrix is a decision and gap record. In the current public source, ISO/PARAM.SFO
inspection, bounded file extraction, and the read-only archive-backed VFS exist.
The player decrypts the user's own disc locally (#1494).
Guest middleware and title acceptance remain partial or open.

| Preparation Surface | Current Manual Requirement | Technical Root Cause | True Low-Level (LLE) Resolution Path | Status |
| :--- | :--- | :--- | :--- | :--- |
| **Main Executable** | None: the player decrypts the disc's encrypted executable locally with built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); a user-supplied decrypted copy is accepted only when that stops with a named result | The analyzer consumes MIPS ELF32 only; an encrypted executable without a decrypted copy fails closed as `ENCRYPTED_EXECUTABLE` | The player decrypts it from the user's disc with built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); plain and user-decrypted inputs are accepted | **BUILT-IN DECRYPTION OF THE USER'S DISC; TITLE EXECUTION AND ACCEPTANCE REMAIN TITLE-SPECIFIC** |
| **Encrypted PRXs** | None: the player decrypts the disc's selected modules locally with built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); user-decrypted copies are accepted only when that stops with a named result | An encrypted module without a plain copy fails closed as `ENCRYPTED_MODULE`; guest translation/startup and middleware support remain separate boundaries | The player decrypts them from the user's disc with built-in tables ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)); genuine guest middleware execution remains incomplete | **BUILT-IN DECRYPTION OF THE USER'S DISC; GUEST MIDDLEWARE EXECUTION PARTIAL** |
| **PSP System Fonts** | Dumped firmware PGFs (`jpn0.pgf`, `ltn0.pgf`) from `flash0:/font/` | Sony PGF format has proprietary metrics; fonts reside in firmware, not on UMD | Honest prerequisite: the user's own console fonts are needed for authentic rendering (Settings > PSP fonts imports them); without them the project's open stand-in fonts are used, and the player says so | **HONEST_PREREQUISITE_REQUIRED** |
| **Video Middleware** | None for guest-owned modules: a title's own `psmf.prx` and `libpsmfplayer.prx` run translated (see `docs/LLE_FIDELITY_ARCHITECTURE.md` §3.4); host-HLE `scePsmfPlayer*` remains only for titles that do not stage and translate the module and for the public synthetic fixtures ([#286](https://github.com/Jstar269/nakagawa-recomp/issues/286)) | Titles that ship the modules run them as guest code through `guest_module_owns_library` ([#1782](https://github.com/Jstar269/nakagawa-recomp/pull/1782)); `sceMpeg` is guest-owned over the Media Engine floor ([#286](https://github.com/Jstar269/nakagawa-recomp/issues/286)). Titles that do not stage and translate the module, and the public synthetic fixtures, are still host-served ([#286](https://github.com/Jstar269/nakagawa-recomp/issues/286)) | Execute original guest `psmf.prx` & `libpsmfplayer.prx`; bridge only the lowest hardware codec boundary (`sceMpeg`) to host decoders (landed) | **PARTIAL — GUEST MIDDLEWARE RUNS; TITLES THAT DO NOT STAGE THE MODULE REMAIN HOST-SERVED (#286)** |
| **Game Assets** | Loose `xbdata_extracted/` (~56k files) or the `.xb` archives | Host filesystem previously expected flat directories | Transparent in-engine block VFS reading `.xb` archive sectors directly, preserving all PSP I/O semantics | **LANDED — READ-ONLY ARCHIVE-BACKED VFS (#298); LOOSE LAYOUT STILL ACCEPTED** |
| **Title Manifest** | The title-specific manifest; HST's ships in `assets/titles/` | Other titles have none yet | Generic title-catalog parameterization without hardcoded patches | **GENERIC SUPPORT EXISTS; HST MANIFEST PUBLIC; OTHER TITLES NOT RUN** |

---

## 3. Deep Technical Analysis of LLE Gaps

The subsections below describe proposed implementation paths and known blockers. They
are not evidence that the paths have landed in the current player.

### 3.1 Retail EBOOT and PRX Cryptography

* **Input boundary:** `tools/codegen.py` consumes supported MIPS ELF inputs and fails closed on encrypted headers. The player decrypts an encrypted executable or module from the user's disc, refuses one it can't decrypt by name, and accepts decrypted files from the user's own copy ([`docs/SETUP.md`](SETUP.md#encrypted-executables)).
* **Status:** UMD disc images, and PSN releases of UMD games (an `EBOOT.PBP` holding an NPUMDIMG disc image, converted once into its ISO), are decrypted locally with built-in tables; other PSN (NPDRM) packages are not ([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). PGD-protected game data on the disc is read in memory with the key the game supplies, automatically and with no setting ([#4908](https://github.com/Jstar269/Nakagawa-Recomp/issues/4908)). Console-bound PGD, guest middleware startup, and any specific title's compatibility remain separate boundaries.

---

### 3.2 Executing Original PRX Middleware (`libfont`, `scePsmf`)

* **Why Wholesale HLE Was Rejected:**
  * In `af5c4f4`, `src/rt/hle.c` intercepted `libfont.prx` and `psmf.prx`, skipped their `module_start` entry points, and wrote `1u` into a title-configured guest word through `sr_title_config_libfont_ready_flag_addr`.
  * This was done because executing `module_start` hung on an unconditional `WaitSema`.
  * Replacing the modules with host HLE bypassed genuine guest state machines, introduced timing discrepancies, and required ongoing title-specific maintenance.
* **Current boundary:** The `libfont.prx` skip is removed for translated entries: `sceKernelStartModule` runs guest startup and its exports become available after startup. An experimental build translates the disc's own `libfont.prx` as a runtime-placed module. When startup is unavailable (an untranslated or refused image, no recorded entry, or the `SR_REAL_MODULE_START=0` kill switch), the runtime reports `LIBFONT_STARTUP_UNAVAILABLE`, leaves guest readiness unchanged and stops the run at the named boundary `libfont-startup-unavailable`. Legacy manifests using the retired ready-word field fail with `LIBFONT_READY_FLAG_RETIRED`. `sceKernelLoadModule` resolves a relative module path against the calling thread's current directory, so a title that loads its disc `libfont.prx` from its data directory gets the translated module; a private title route reached gameplay that way with no host readiness write ([#299](https://github.com/Jstar269/nakagawa-recomp/issues/299)). A translated `psmf.prx` and `libpsmfplayer.prx` run their own `module_start`; only modules whose exports host HLE serves (a title that does not stage and translate the module, [#286](https://github.com/Jstar269/nakagawa-recomp/issues/286)) keep the bypass.

---

### 3.3 Font Subsystem: PGF Fidelity vs. TrueType Approximation

* **Why TrueType (`stb_truetype`) Substitution Was Rejected:**
  * TrueType font metrics (advance width, ascent, descent, kerning pairs) differ from Sony's proprietary PGF rasterizer.
  * In fixed-width game menus, character selection screens, and HUD elements, TTF fonts cause text overflow, improper line wrapping, and clipping.
  * PGF supports customized subpixel baseline alignment and embedded shadow offsets that standard TTF engines do not emulate accurately.
* **The Authentic PGF Path:**
  * The game calls `libfont.prx` to load PGF fonts.
  * The system fonts (`jpn0.pgf`, `ltn0.pgf`) reside in PSP firmware `flash0:/font/`, not on the game disc.
  * **Honest Prerequisite Policy:** We state truthfully that 100% authentic typography requires the PSP's own fonts, copied by the user from their own console's `flash0:/font/`.
  * Without the PSP's fonts, Nakagawa uses its own open stand-in fonts and says they are not the PSP's; it never presents them as an authentic LLE replacement.

---

### 3.4 PSMF Video Subsystem: Downward Dependency Boundary

* **Preserving Original Middleware:** `scePsmf_library.prx` and `scePsmfP_library.prx` contain the authentic demuxing, timestamp synchronization, and ring-buffer management logic.
* **The Proper Hardware Boundary:**
  * Guest PSMF code calls `sceMpeg`; `sceMpeg` (the title's `mpeg.prx`) delegates bitstream decoding to `sceVideocodec`, `sceMpegbase` and `sceAudiocodec`.
  * On real hardware, this is processed by the Media Engine (ME), whose code is firmware.
  * In Nakagawa, the HLE boundary is that Media Engine floor (`src/rt/hle_videocodec.c`, #286):
    * Guest PRXs, the title's `mpeg.prx` included, demux the streams and manage buffers.
    * `sceVideocodecDecode` hands each AVC/H.264 access unit to the host H.264 seam, and `sceMpegBaseCscAvc` converts the picture into the guest buffer.
    * ATRAC3plus frames are decoded through `sceAudiocodecDecode` by the project's ATRAC3plus decoder and written back into guest memory buffers.
    * The host `sceMpeg` handlers serve only titles without their own `mpeg.prx` and the synthetic fixtures.

---

### 3.5 XB Archive & Filesystem Invariants

* **Preserving PSP-Visible Filesystem Invariants:**
  * Direct XB access now has a read-only route: the archive-backed VFS serves
    validated `.xb` members directly (#298) while the loose-content route stays
    available; the current public ISO helper is `src/core/nk_iso.c` and does not
    provide the complete guest VFS.
  * The guest program must observe identical file paths, file sizes, seek offsets, partial reads, and error codes (`SCE_ERROR_ERRNO_FILE_NOT_FOUND`).
  * No game-specific path aliases or asset redirects may leak into generic guest execution.

---

## 4. Summary: The Authentic "Program + ISO" Reality

$$\text{Ideal Target:} \quad \text{Nakagawa} + \text{Game ISO} \implies \text{Play}$$
$$\text{Bounded Route:} \quad \text{Nakagawa} + \text{Game ISO} + \text{user-supplied decrypted files when needed} \implies \text{title-specific analysis and launch attempt}$$

Authentic PGF typography separately requires fonts the user copies from their own console.

The project can continue automating everything possible (ISO inspection,
transparent VFS mounting, and dynamic module loading) without compromising
fidelity or cutting architectural corners. At this snapshot, the bounded ISO
inspection/file-helper slice and the read-only archive-backed VFS (#298) are
present, and supported executable/PRX decryption is implemented. Guest PRX
middleware execution and title acceptance remain partial/open work.
