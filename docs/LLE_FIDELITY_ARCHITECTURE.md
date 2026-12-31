# LLE Fidelity Architecture: Authentic Guest Execution Doctrine

## 1. Architectural Doctrine & Guiding Principles

The fundamental engineering priority for Nakagawa Recomp is:

$$\text{CORRECTNESS / FIDELITY} > \text{ARCHITECTURAL CLEANLINESS} > \text{GENERALITY} > \text{SHORT-TERM EASE}$$

### 1.1 The Primacy of Original Guest Execution

Nakagawa Recomp is not a high-level API emulator that mimics game behavior by rewriting game systems in host C or C++. It is an **Ahead-of-Time (AOT) and fail-closed interpreter recompilation platform** whose core mission is to execute genuine PSP machine code faithfully on modern host hardware.

Every component of the guest title—including executables, dynamic PRX libraries, vendor middleware, and math routines—should execute as compiled MIPS/Allegrex instructions wherever technically feasible.

> **Note (CPU exception semantics):** EPC, Cause (BD and ExcCode) and BadVAddr are now hardware-measured for a user-mode `break`, a `break` in a branch delay slot, and a user-mode load from a kernel address (runs PSP-A1-01..PSP-A3-01; see [HARDWARE_ORACLE.md](HARDWARE_ORACLE.md)). Exception vector base, BEV/ERL behaviour, syscall and coprocessor-unusable exceptions, and handler entry/return remain unmeasured.
>
> **Note (data-access address errors):** the measured kernel-address AdEL is now raised by an actual load, not only by a direct call into the exception helper. Under the LLE gate, `sr_cpu_data_access_fault()` rejects a user-mode access at or above `0x80000000` and the interpreter enters the exception vector with BadVAddr set. This matters because the default accessors cannot express that outcome: `SR_PHYS()` masks every guest address with `0x1FFFFFFF`, so a kernel-segment address aliases onto the same host byte as its user-segment counterpart and the access silently succeeds. With the gate off that masking behaviour is unchanged. Alignment-driven AdEL/AdES is **synthetic**: it follows the MIPS32 architectural rule, and no probe has yet measured the PSP's EPC/BadVAddr for a misaligned access or for a store. Generated code does not yet consult this check — only the interpreter does.

### 1.2 The Role of HLE

High-Level Emulation (HLE) is **not** an architectural goal; it is a pragmatic boundary condition:

- HLE is strictly restricted to generic PSP OS/kernel services and physical hardware boundaries that inherently require host implementation (e.g., thread scheduling via host fibers/threads, Vulkan command submission for the GE rasterizer, SDL3 audio stream buffering, and host filesystem I/O).
- HLE must never be used as a shortcut to bypass difficult guest modules, skip setup steps, or avoid reverse-engineering complex guest state machines.
- **Title-specific replacements, patches, bypasses, approximate host substitutes, and middleware reimpletations are last resorts.**

---

## 2. The Authentic Execution Pipeline

The target end-to-end execution pipeline from raw user disc to running game is:

```mermaid
flowchart TD
    ISO[PSP Game ISO you own] --> UMD[ISO9660 / UMD Disc Parser]
    UMD --> DISC_DISC[Authentic Executable & Module Discovery]
    DISC_DISC --> DECRYPT[Decrypted ELF & PRX Modules from Your Own Copy]
    DECRYPT --> LOADER[Authentic PRX/ELF Loader & Dynamic Linker]
    LOADER --> RELOC[Relocations, Imports, Exports & NID Resolution]
    LOADER --> LIFECYCLE[Module Lifecycle: sceKernelStartModule & module_start]
    LIFECYCLE --> GUEST_EXEC[Original Guest Recompiled & Interpreted Execution]
    GUEST_EXEC --> FAITHFUL_OS[Faithful Generic PSP Kernel, Syscalls & Hardware]
    FAITHFUL_OS --> HOST[Host Runtime: SDL3, Vulkan, Host Audio/Filesystem]
```

Under this architecture, Nakagawa does not cherry-pick convenient portions of the title and substitute the rest with native C code. The entire software stack authored by the game developers runs as intended on the virtualized PSP platform.

---

## 3. Subsystem Investigation: The True LLE Path

### 3.1 Retail EBOOT and PRX Containers

#### Container Formats Encountered

PSP UMD disc images contain executables in two primary container formats:

1. **`~PSP` Header (Encrypted / Compressed PRX):**
   - Standard PRX container beginning with magic `~PSP` (`0x7E 0x50 0x53 0x50`).
   - Contains load segment metadata, BSS sizes (offset `0x38`), total memory footprint, and an encrypted payload.
2. **`~SCE` Header (SCE Signed Executable Container):**
   - Wrapped container beginning with magic `~SCE` (`0x7E 0x53 0x43 0x45`).
   - Wraps an encrypted inner container.

#### Encrypted containers

The player decrypts a UMD disc's encrypted executable and modules locally with built-in tables
([#1494](https://github.com/Jstar269/nakagawa-recomp/pull/1494)). The player and CLI refuse an encrypted
`~PSP`/`~SCE` executable or PRX that has no plain copy after that as `ENCRYPTED_EXECUTABLE`
or `ENCRYPTED_MODULE`, and the analyzer requires plain ELF/PRX inputs. PGD-protected game data
on the user's disc image is decrypted in memory by the runtime's disc PGD reader, which is always on.
Console-bound PGD files also need [your PSP's Fuse ID](SETUP.md#console-bound-content-your-psps-fuse-id).

---

### 3.2 Dynamic PRX and Module Loading Machinery

#### Module Loading Completeness Audit

Genuine PSP games do not execute in a flat, monolithic binary space. They dynamically load and unload PRX modules using `sceKernelLoadModule` and `sceKernelStartModule`.

To execute original middleware (`libfont.prx`, `scePsmf_library.prx`, `scePsmfP_library.prx`), Nakagawa's runtime module machinery must provide:

1. **Dynamic Relocation Application:**
   - Support for both Type-A (`SHT_PRX_RELOC = 0x700000A0`) and packed Type-B (`SHT_PRX_RELOC_PACKED = 0x700000A1`) relocations.
   - Exact application of MIPS relocation types: `R_MIPS_16`, `R_MIPS_32`, `R_MIPS_26`, `R_MIPS_HI16`, `R_MIPS_LO16`, and `R_MIPS_GPREL16`.
2. **Export and Import Table Resolution:**
   - Accurate NID matching between exporting libraries and importing clients.
   - Dynamic binding of stub jump tables (`stub_table`) to concrete guest addresses or HLE dispatch thunks.
3. **Module Lifecycle Execution:**
   - Invocation of `module_start` in a dedicated thread context with proper `argc` and `argv` pointer blocks.
   - Return value propagation and module status tracking (`SCE_KERNEL_ERROR_ALREADY_STARTED`, etc.).

#### Guest-Placed Modules (Current State)

A module the title manifest declares with `"placement": "runtime"` is translated
ahead of time without a load address and laid out only when the game loads it
(#704):

- **Build time.** `tools/prx_reloc_model.py` models every relocation site as a
  function of the load base and is pinned to the runtime loader at several bases.
  `tools/codegen.py --extra-elf=<module>@runtime` translates the module once in its
  link space: every guest address of its image is `sr_m<k>_base + link`, an
  immediate the loader relocates (LO16/HI16) is read from the loaded image, and the
  module's functions are reachable only through its `SrModuleCode` descriptor,
  which records the identity (size and SHA-256 digest) of the translated file.
- **Load.** `sceKernelLoadModule` (and `sceKernelLoadModuleByID`, through the path
  the descriptor was opened with) names its module by the full path: a relative
  path resolves against the calling thread's current directory, as the PSP module
  manager's own `sceIoOpen` does. It takes memory from the user partition with the
  ordinary allocator -- the lowest free range that holds the image, as
  `PSP_SMEM_Low` does -- relocates the image with the project PRX loader, clears its
  BSS, binds the translation at that base and registers the module's exports. The
  bound image is the only dispatch and fetch authority for its range.
  `sceKernelLoadModuleBufferUsbWlan` places a module from guest memory the same way
  (#2640; PPSSPP-derived, not PSP-measured). The buffer must hold exactly the bytes of
  a file the build translated, by size and SHA-256. The build records the decrypted
  file, so a buffer that holds a module as the disc keeps it, encrypted, is refused.
- **Second instance.** A module the game loads again while it is loaded gets a new UID
  and an image of its own, as a PSP-3000 measures (PSP-HLE-MODULE-NOSTART-001 and
  PSP-HLE-MODULE-RESULT-001, #3974).
  Its one translation is bound to both images. The generated bodies name every address
  through one base variable, so from the second image on that variable belongs to the
  running guest thread: whatever enters a body from outside its module names the image
  that holds it (`sr_module_enter`), and the scheduler swaps the variable with the
  thread. Generated code does not change. A run that never loads a module twice pays one
  test of a counter for each entry and one of a saved pointer for each return. Unloading
  one instance leaves the others
  bound and in place. What the second instance may do follows the kernel's module
  manager and loader core, read from uOFW at
  `f7b0623168842f02cddbdbf9437ac0c2380c51c8` (`modulemgr.c`, `ModuleRegisterLibraries`;
  `loadcore.c`, `doRegisterLibrary`; `module.c`, `sceKernelAssignModule`) and not
  measured; PPSSPP has none of these checks:
  - A loaded module whose attribute is exactly `0x0002` (a single load and nothing else)
    refuses another module of its internal name with `0x80020139`.
  - A started instance holds the module's library names. Another instance loads, but its
    start is refused with `0x8002013B` and runs nothing until the holder has stopped.
  - A module with no named library starts beside itself (measured), and so does one whose
    libraries are all weak (attribute `0x0002` of the library); those stay with the
    instance that registered them first.

  An import of the module's functions runs the started instance that holds the library. An
  import of one of its variables stays with the first loaded instance and passes to the next
  one when that unloads. Two other designs cost more:
  - *A base for each instance in generated code* (a second compiled copy, or a base read
    through `CpuState`) changes the code of every runtime-placed module. A copy also has
    to be chosen when the game is built, and doubles that module's compile time and size.
  - *The interpreter for the second image* would run only what the interpreter floor
    covers, so a second instance would stop at its first unsupported instruction, after
    the game was told that the load succeeded.
- **Lifecycle.** `module_start` and `module_stop` each run with the module's own `$gp`
  on a scheduler-managed guest thread of their own, which gets a copy of the
  `arglen`/`argp` block on its stack; the caller waits for that thread, the runtime
  deletes it when the entry returns, and the status word is its exit status (#3359).
  The start thread is named `SceModmgrStart` and runs at priority 0x20 with a
  0x40000-byte stack, as PSP-MODULE-START-001 measures, unless the module declares a
  `module_start_thread_parameter` or the caller passes a `SceKernelSMOption`; it runs
  in user mode. Those overrides and the attribute rule are read from uOFW
  (`modulemgr.c`, `_PrologueModule`), not measured. A declaration outside the placed
  image refuses the load. The stop thread uses the synthetic scheduler defaults unless
  the caller's option says otherwise. An option asking for another partition fails
  closed, and a priority outside 8..0x77 is refused with `ILLEGAL_PRIORITY`, as
  `sceKernelCreateThread` refuses it. A NULL argument block with a length starts the
  entry with no argument, and an entry that ends with `sceKernelExitDeleteThread` has
  ended: its exit status is the status word (uOFW, not measured). Stop keeps the image and export authority loaded. Unload
  unbinds dispatch/fetch authority and stale code, unlinks exports and imports, and
  frees the image. When two resident modules export one NID, each keeps its own
  registration: a second provider that is only loaded, fails to start or unloads leaves
  the running one linked (#5333). Of two started providers the later loaded one answers,
  which is not measured; two instances of one module follow the rule under Second instance.
  PSP-3000 measurement #1106
  shows module-owned waiters and kernel objects can survive unload, so they remain
  intact; a ready/running continuation into the image is refused with a named
  synthetic `NOT_IMPLEMENTED` result. The entries' results follow pspautotests recordings made
  on a PSP (`modules/startresult`, `modules/selfunload`): a `module_start` that does
  not return 0 unloads its module, a `module_stop` that does not return 0 leaves it
  running, and a stopped module cannot be started again. A start the host skipped
  returned no value and unloads nothing. `sceKernelSelfStopUnloadModule`, and
  `sceKernelStopUnloadSelfModuleWithStatus` from a module that a call loaded, run the
  same stop path, end the caller's thread with the status it passed, and retire the
  image only after that thread exits; from the main program the second call ends only
  its thread.
- **Memory policy.** Nothing is reserved for modules at build time and modules need
  not fit together; a main image must lie inside user memory, and a load the
  partition cannot hold fails at run time with `SCE_KERNEL_ERROR_NO_MEMORY`.
  The runtime's own tables are not the PSP's memory: a full one is a named boundary, or
  stops the run by name, and is never reported as `NO_MEMORY` (#4614).
- **Named boundaries.** A module the build did not translate, a staged file that is
  not the translated one, a buffer that holds no translated file, a module codegen
  could not translate (for example one with GPREL16 relocations), a second instance of
  a fixed-address module, and a load option asking for another partition fail closed
  with `SCE_KERNEL_ERROR_NOTIMP` and a `GUEST_MODULE_BOUNDARY` line. So does a second
  instance once 16 modules have been loaded twice in a run, and a module whose variables
  the linker has no room for. A relocatable module with `PSP_SMEM_High`
  placement is placed through `alloc_block_high`, and is refused only when the
  partition base lies below the runtime stacks.

Remaining work on this path: the kernel's rule that a library name is registered once is
applied to two instances of one module but not to two different modules, fixed
`PSP_SMEM_Addr` module placement is not modelled, and the runtime's
thread stacks and nested-call frames occupy a fixed region near
the top of user memory instead of partition blocks, so the allocator neither
counts nor avoids them. Package-local `sceKernelLoadExec` is limited to required,
runtime-placed programs declared by the active title manifest; VSH and other launch
variants remain outside that path.

#### Why Guest PRXs Previously Failed

In early Nakagawa development, executing `module_start` for `libfont.prx` and `psmf.prx` resulted in hangs on `sceKernelWaitSema`. This was an artifact of incomplete kernel synchronization emulation, not an inherent impossibility of running the code. Rather than fixing the underlying kernel semaphore and thread scheduling contracts, previous passes short-circuited `module_start`, wrote hardcoded compatibility flags into guest memory, and provided wholesale HLE stubs. Under the LLE doctrine, this short-circuit is recognized as technical debt to be systematically eliminated.

---

### 3.3 Font System: PGF Fidelity vs. TTF Approximation

#### The Reality of `libfont.prx` and `sceFont`

- `libfont.prx` is genuine PSP userland middleware developed by Sony. It implements the `sceFont` API (`sceFontNewLib`, `sceFontOpen`, `sceFontGetCharGlyphImage_Clip`, etc.).
- When executing as guest code, `libfont.prx` parses Sony PGF (PlayStation Glyph Format) font containers, computes glyph layout metrics, processes kerning pairs, and rasterizes glyph alpha bitmaps using the PSP's Allegrex CPU and VFPU.

#### Why Wholesale TTF / `stb_truetype` HLE Was Rejected

1. **Glyph Metric Mismatches:** TrueType fonts (TTF/OTF) use different vector outline models, hinting instructions, and metric scalers than Sony's PGF rasterizer. Replacing PGF with standard TTF causes subtle differences in horizontal advances, character widths, and line heights.
2. **Text Clipping and HUD Breakage:** In games with fixed UI text boxes (such as tournament brackets, player stat cards, and scoreboards in *Hot Shots Tennis*), metric differences can cause text strings to wrap prematurely, truncate, or overflow their allocated background boxes.
3. **Baseline and Shadow Misalignments:** PSP games frequently render two font passes (a dark shadow offset by $(+1, +1)$ or $(+2, +2)$ pixels behind the main text). Inaccurate glyph rasterization leads to visible fringing and visual bugs.
4. **Architectural Deviation:** Bypassing `libfont.prx` throws away thousands of lines of authentic PSP code in exchange for a host substitute.

#### The Authentic PGF Path and Firmware Honesty

- **ISO vs. Firmware Reality:** The PGF font files (`jpn0.pgf`, `ltn0.pgf`, etc.) are located in the PSP's internal `flash0:/font/` filesystem partition, **not** on the game UMD disc.
- **Honest Prerequisite Discipline:** We do not sacrifice fidelity merely to claim "Program + ISO". If authentic rendering requires the genuine Sony PGF font, we state clearly:
  $$\text{Nakagawa} + \text{Game ISO} + \text{User-Supplied Console Font (flash0)}$$
- A non-authentic TTF replacement mode may exist solely as an optional, clearly labeled developer fallback, but it is **not** the architectural baseline.

---

### 3.4 PSMF Video Subsystem: Downward Dependency Boundary

#### Original Middleware Execution

PSMF (PlayStation Stream Media Format) multiplexes AVC/H.264 video and ATRAC3plus audio streams.

- The player middleware (`scePsmf_library.prx`, `scePsmfP_library.prx`) manages presentation timestamps, stream demultiplexing, and ring buffer flow control.
- Under LLE doctrine, these PRX modules must execute as original guest code.

#### Defining the Lowest-Level Hardware Boundary

Executing guest PSMF middleware does not require software-emulating an H.264 video decoder on the MIPS CPU.

1. The guest PSMF modules call downward into `sceMpeg`, and `sceMpeg` (the `mpeg.prx` a title
   ships) calls down into `sceVideocodec`, `sceMpegbase` and `sceAudiocodec`.
2. On physical hardware, those three libraries hand bitstream decoding to the PSP's dedicated Media
   Engine (ME), whose code is firmware.
3. Therefore, the **correct, natural HLE boundary** is the Media Engine floor: `sceVideocodec`,
   `sceMpegbase` and `sceAudiocodec`:
   - Guest PSMF middleware and the title's own `mpeg.prx` handle demuxing, ring buffers, access-unit
     assembly and state transitions as guest code.
   - `src/rt/hle_videocodec.c` takes each access unit at `sceVideocodecDecode`, decodes it on the host
     H.264 seam and writes the picture back in JPCSP's band layout; `sceMpegBaseCscAvc` converts it
     into the guest's RGB buffer.
   - ATRAC3plus frames reach the project's ATRAC3plus decoder through `sceAudiocodecDecode` and are
     written back into guest buffers.
   - The host `sceMpeg` handlers remain for titles that rely on the firmware's own `mpeg.prx`, which
     the project never ships, and for the synthetic fixtures. The user's own copy may run as guest code
     once the firmware route of [#4143](https://github.com/Jstar269/nakagawa-recomp/issues/4143) lands; the handlers stay the fallback without it.

#### Implemented Boundary Today (public source)

With `SR_REAL_MODULE_START` unset, only `libfont.prx` starts at a manifest address. The host
serves the player and MPEG there. Stop logs `PRX_MODULE_HOST_SKIPPED_STOP` for a skipped
start and runs no stop entry. At runtime addresses, translated modules start unless the
host serves an export outside `scePsmfPlayer` or `sceMpeg`. Libfont starts at either placement.

Developers can set `SR_REAL_MODULE_START=own` before loading the modules (#286). At either
placement, the game can then run its own `scePsmfPlayer`, `scePsmf` and `sceMpeg`. The loader
checks library names in the export table. A module that also exports a host function from
`sceMp3` stays on the host. There are no host handlers for `scePsmf`, so the game needs its
reader too. `1` allows all translated starts. `0` blocks all starts, including libfont.

After a successful start, each translated export takes priority over its host handler until
the image unloads. Stop runs the guest stop entry if present and keeps the links until unload.
A library with no start routine links at start too. If a fixed module
declares a start routine with no translated body, the runtime logs the gap and leaves its
exports unlinked. Two handles at one manifest address share the image until the last unload.
The file identity check and separate images in section 3.2 apply to runtime placement.

[The host registrations](../src/rt/hle_mpeg.c) cover these `scePsmfPlayer` calls. Each name
below omits that prefix.

| Call | NID | Call | NID |
| --- | --- | --- | --- |
| Create | `235d8787` | Delete | `9b71a274` |
| SetPsmf | `3d6d25a9` | SetPsmfCB | `58b83577` |
| SetTempBuf | `2d0e4e0a` | ConfigPlayer | `1e57a8e7` |
| Start | `95a84ee5` | ChangePlayMode | `a3d81169` |
| Update | `a0b8ca55` | Break | `2beb1569` |
| Stop | `1078c008` | ReleasePsmf | `e792cd94` |
| GetVideoData | `46f61f8b` | GetAudioData | `b9848a74` |
| GetAudioOutSize | `3ea82a4b` | GetPsmfInfo | `df089680` |
| GetCurrentStatus | `f8ef08a6` | GetCurrentPts | `3ed62233` |

`test_fixed_library_modules` checks that guest Create calls the guest reader and leaves the
host player free. This synthetic test does not play a movie. The Hot Shots Tennis run reported
on [the draft](https://github.com/Jstar269/Nakagawa-Recomp/pull/5851) froze during the first
movie. Before changing the default, run Hot Shots Tennis and Dead or Alive Paradise with `own`.
In each, play the first movie to the end with sound, test a skip and play a second movie.
Check the `PRX link` lines to confirm the guest handled the calls.
Use `SR_SYSLOG=1` and `SR_WAKELOG=1` to trace calls and wakes, and `SR_MPEGLOG=1` for decoder
progress. The thread dump shows each wait and the last import.

- `src/rt/psmf_producer.c` reads a PSMF/MPEG-PS stream through a bounded byte source (ISO sector
  read, loose VFS entry, or in-memory fixture), forms PSP-shaped access units (aud-delimited
  pictures, ATRAC3plus frame records with the private-stream-1 sub-header), and hands them to
  per-track compressed-access-unit queues with backpressure, bounded parsing, and fail-closed
  malformed-input handling. Its H.264 boundary accepts both Annex-B start-code forms:
  `00 00 01` and `00 00 00 01` (the latter keeps its leading zero in the first access unit).
- When no started guest body serves a call, the host `scePsmfPlayer*` handlers remain
  available, including for synthetic tests. They manage the guest control block and use
  the producer and host codecs for pictures and sound. A getter
  returns success only for output a decoder actually produced; a compressed access unit is never
  presented as a decoded frame or PCM block, and a track that runs dry reports `NO_MORE_DATA`
  rather than silence.
- When the start rule above links the game's `sceMpeg` exports, its `mpeg.prx` runs over the
  Media Engine floor in `src/rt/hle_videocodec.c` (#286). That floor's context words are JPCSP's,
  synthetic until the PSP request W-LLE-1 measures them; `tests/native/videocodec_selftest.c`
  covers it with source-authored H.264 and ATRAC3plus fixtures.
- Evidence tiers: the access-unit, timestamp and queue contract is covered by
  `tests/native/psmf_producer_selftest.c` against fixtures built byte-for-byte by that file (tier S), and
  the decoder seam by `tests/native/psmf_media_selftest.c`, which constructs a baseline-profile H.264
  stream whose every macroblock is `I_PCM` and checks the decoded picture deterministically. The
  host player has PSP recordings for some calls and silent playback. Both media getters
  still carry the `partial` status in `tools/hle_registry_meta.py`.

---

### 3.5 Filesystem and Asset Storage: Guest Transparency

#### Preserving PSP-Visible Filesystem Invariants

Guest software is intimately aware of filesystem semantics. Any storage optimization (such as direct archive mounting) must remain strictly below the PSP kernel boundary.

The guest MIPS program must observe:

- **Canonical Paths:** Exact access through `disc0:/` or `host0:/` without virtual path remapping.
- **Exact File Metadata:** Identical file sizes, directory enumeration order, and file timestamps.
- **Strict Error Codes:** Returning genuine PSP error numbers (e.g., `SCE_ERROR_ERRNO_FILE_NOT_FOUND = 0x80010002`).
- **Seek and Read Semantics:** Byte-accurate seek positions, EOF flags, and partial-read return values.

#### Transparent Archive VFS

Directly reading assets from the `data.xb` container without extracting 56,672 files to disk is fully compatible with LLE **if and only if** it is implemented as a transparent block driver in the runtime's disc I/O layer. The shipped archive-backed VFS is `src/rt/archive_vfs.c` ([`ARCHIVE_VFS.md`](ARCHIVE_VFS.md)). The guest continues calling `sceIoOpen("disc0:/PSP_GAME/USRDIR/data.xb", ...)` or standard file APIs, completely unaware that the host is streaming sectors directly from the container.

---

### 3.6 Differential Check: Guest Module Against HLE Handler

Where a title ships a library as its own module and the runtime also has HLE handlers for it, the
two can be compared call by call (#2148). The check is the `SR_MODE_COSIM` lane of the import seam
(`src/rt/domain_mode.c`, LLE Phase 1). It accepts explicit C registrations and started module exports.

- **Guest lane.** The export runs through the production linked-call boundary. An import it
  reaches, through its stub or a runtime-bound stub the late-import bridge resolves to a
  built-in handler, is refused and unwinds the lane, so no host-side effect (a kernel object, a
  file position, a device) happens twice. The unwind passes direct calls, checked computed calls
  (`dispatch_call_checked`, a generated `jalr` site), the interpreter's handoff of a live frame
  to a native body (`dispatch_call_continue`), an interpreted linked call into a native body
  (`dispatch_call_interp`), a computed tail transfer (`dispatch_tail_step`) and an interpreted
  transfer into a native body with no call boundary (`dispatch`) (#2196). The interpreter stops
  on the refusal and returns it to the lane's entry; it never runs on past the call with the
  fatal flow pending. These boundaries honour the refusal only while the guest lane runs;
  everywhere else they still end the run on any failure. The guest lane also holds the
  scheduler and interrupt delivery (`sr_guest_lane_hold`, #2201): `sr_yield` switches no fiber
  while it runs (guest time still advances), no interrupt is taken (the source stays pending
  and the first safe point after the lane takes it), and a fiber switch, the loss of the
  lane's thread, or 200000 held yields inside it stop the run by name (`SR_COSIM_FATAL`). So no other thread or
  handler runs under the lane's refusal or is rolled back with it. The hold is a separate
  flag, not the guest-visible interrupt state, which the lane leaves untouched.
- **HLE lane.** Guest memory and CPU state go back to the input state and the handler runs as in
  `SR_MODE_HLE`. Its result is what the guest keeps, so a difference never changes a run.
- **Compared.** `v0`, saved registers (`s0` through `s7`, `gp`, `sp`, `fp`, `f20` through `f31`)
  and scratchpad, eDRAM and RAM outside the dead stack below `$sp` (64 KiB by default).
  Only known wide returns (seek and clocks) count `v1`. Only known float returns (display,
  power and font conversions) count `f0`. FPRs compare by bits. Other changes to `v1`,
  `f0` through `f19`, `at`, arguments, temporaries, `hi`, `lo` and vector registers are notes.
  They never affect the verdict, counters or first difference. HLE poisons scratch registers.
- **Report.** `SR_COSIM_DIFF` names the call, `a0`-`a3`, both `v0` values, the first differing
  register and the first differing byte with both values, and the number of differing bytes. `SR_COSIM_NOT_COMPARED`
  names the reason: no guest and host pair, the guest lane reached an import, dispatch refused the
  export, a cosim call inside another, no snapshot memory, a guest lane that the end of the run cut
  off, or an HLE lane that did not end normally (the run ended in it, its guest callback failed or it
  left a transfer pending). `SR_COSIM_MATCH` is logged once per NID. A selected call outside the seam
  or without a live pair is reported once. If the selected NID never runs, shutdown reports it.
- **VRAM.** The eDRAM window is VRAM. The snapshot first reads back what the renderer holds, and
  every VRAM page the rollback restores is committed to the renderer, so a COSIM call leaves the
  renderer and the host copy in agreement.
- **Limits.** Each COSIM call copies and scans about 66 MiB three times, and pacing runs on host
  time, so guest timing shifts under COSIM; a timing difference is not a handler bug. A guest
  export that waits for another thread or an interrupt (a spin lock a peer holds, a flag a
  handler sets) cannot finish while the lane holds them off, so it stops the run after 200000
  held yields instead of being compared. A handler
  that switches guest threads inside the call is not a clean comparison: other threads' stores
  count as the HLE lane's. Arena bytes outside the three windows are neither rolled back nor
  compared.
- **Scope.** COSIM is off by default. Build the caller and module with `--lle-import-seam`.
  Set `SR_COSIM_NID` to eight hex digits before module start. Choose a leaf whose host handler
  keeps no private state. Module start and state load register the live export lookup.
  Only a translated module export with a host handler can pair. Unload drops its address
  and exposes any previous provider. The host lane skips the usual guest link for this call.
  Every selftest case that must match first runs with a wrong return value and a wrong
  store. Both must be reported as differences, and the output says so (`cosim control`);
  `tools/test_domain_mode.py` refuses a match accepted without them (#3911).
  A match proves only the compared call with those inputs. A difference is evidence for fixing the
  handler or for moving the library to LLE, not a hardware result.

---

## 4. Multi-Title Scalability Principles

Title profiles must describe titles, **not** implement compatibility workarounds:

- **Valid Profile Data:** Primary disc ID, disc revision, executable paths (`SYSDIR/EBOOT.BIN`), required PRX module lists, known entry points, expected data hashes, and save directory names. Regional releases are treated as distinct binary targets unless proven identical.
- **Prohibited Profile Fields:** Fields resembling `patch_x`, `fake_return_y`, `skip_module_start`, or `replace_lib_z`.
- **Architectural Rule:** When a new game fails to run on Nakagawa, the failure must be treated as a bug in the generic CPU, compiler, kernel, or hardware emulation. Fixing the bug improves the platform for all PSP titles rather than creating a fragmented collection of game-specific hacks.
