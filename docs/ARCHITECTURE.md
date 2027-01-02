# Architecture Overview

This page is a map of how Nakagawa Recomp turns a PSP game into a native program: what each major part
does, how data flows between them, and where to start looking when something behaves differently from a
PSP. When this page and the code disagree, the live source, Makefile and tests are right.

In short: the tools in `tools/` read the game's program files, find its functions, and translate its MIPS
machine code into C ahead of time (AOT). That C is compiled together with the native runtime in `src/rt/`,
which stands in for the PSP's system software, graphics, sound and input. If the running game reaches valid
code that wasn't translated, a small interpreter runs it, but only inside code the analyzer has claimed;
anything it can't handle stops the run with a named message instead of guessing. The player in
`src/player/` puts it all in front of the user.

New to the code? [`CODE_TOUR.md`](CODE_TOUR.md) follows one game through these parts, file by file, from the
disc image to the first frame on screen.

## Pipeline

```mermaid
flowchart LR
    INTAKE["ISO and EBOOT intake<br/>tools/nk_cli.py<br/>tools/nk_core/iso_inspect.py"]
    REFUSE["Encrypted input the player could not decrypt<br/>refused by name: ENCRYPTED_EXECUTABLE / ENCRYPTED_MODULE<br/>(the player decrypts the user's disc, src/core/nk_psp_*)"]
    LOAD["ISO / PRX loading and import mapping<br/>src/core/nk_iso.c<br/>src/player/iso_reader.c<br/>tools/prxload.py<br/>tools/imports.py"]
    ANALYZE["Function-boundary analysis<br/>tools/analyze.py"]
    CODEGEN["AOT code generation to C<br/>tools/codegen.py"]
    BUILD["Compile generated C with the native runtime<br/>Makefile<br/>src/rt/"]
    PLAYER["Player launches the native program<br/>src/player/"]

    subgraph RUNTIME["Runtime subsystems · src/rt/"]
        AOT["AOT dispatch<br/>src/rt/recomp.c"]
        FLOOR["Fail-closed interpreter floor<br/>src/rt/guest_interp.c<br/>analyzer-owned spans; unsupported forms stop"]
        SCHED["Scheduler<br/>src/rt/sched.c"]
        HLE["HLE services<br/>src/rt/hle.c<br/>src/rt/hle_*.c (one per subsystem)"]
        GE["GE rendering<br/>src/rt/ge.c<br/>src/rt/gpu_sdl3vk/ge_gpu.c"]
        VK["Vulkan presenter<br/>src/rt/gpu_sdl3vk/sdl3vk.c"]
        AUDIO["Audio output<br/>src/rt/hle_audio.c<br/>src/rt/audio_sdl3.c"]
    end

    INTAKE -->|"encrypted input with no decrypted copy"| REFUSE
    INTAKE -->|"plain or user-supplied decrypted EBOOT / PRX"| LOAD
    LOAD --> ANALYZE --> CODEGEN --> BUILD --> PLAYER --> AOT
    AOT -->|"analyzer-owned AOT gap"| FLOOR
    AOT --> SCHED
    AOT --> HLE
    AOT --> GE --> VK
    AOT --> AUDIO
```

The repository does not contain the retail game executable, ISO, decrypted game PRXs, or private
oracle traces. Those remain local inputs.

## PSP core, title profile, and backend boundary

The first wave of this work adds a small, versioned contract between the PSP core, a title's profile and
the host backends, without changing how Hot Shots Tennis (HST) is built today:

```text
validated ProgramImage (tools/prxload.py)
        -> canonical CFG / ownership observation (tools/analyze.py)
        -> psp-core-v1 semantic capabilities
        -> title profile (boot/resources/explicit HLE declarations/input labels)
        -> host backend contracts and optional enhancements
```

The core contract owns Allegrex/VFPU semantics, guest memory, scheduling,
interrupts/callbacks, generic HLE, GE/display/audio semantics, I/O capability
interfaces, backend contracts, and evidence schemas. A title profile may select
boot policy, public resource locators, input labels, and explicit HLE capability
dispositions. Unknown capabilities fail closed; a profile cannot add an implicit
PSP-semantic replacement, and enhancements are disabled by default in the public
profile-zero contract. HST remains an existing manager/build profile and is not
switched to the new adapter wholesale in this wave.

### ProgramImage v1 and CFG ownership observation v1

`ProgramImage` and `CanonicalCfgState` remain observation types, not replacements
for the production analyzer. The legacy `analyze()` path now exposes the
canonical CFG report through opt-in `analyze.py --cfg-report/--cfg-gate` and
`codegen.py --cfg-report/--cfg-gate`; ordinary codegen output and analysis are
unchanged when those flags are absent, and `--cfg-report` alone reports gate-mode
analysis without changing emitted code. `--cfg-gate` checks the primary image and
each supplied extra ELF before code emission. This wiring consumes the legacy
analyzer result. `--cfg-gate` rejects overlapping executable spans and prevents
direct-jump adjacency from seeding a callable. It does not claim equivalence
for, or route production through, `ProgramImage` or `CanonicalCfgState`.

**Precondition for any later production wiring.** Before either type may replace a
production path, it must first be shown *equivalent* to the path it replaces on
real inputs -- not merely self-consistent. `cfg_compatibility_findings()` exists
for exactly this: it reports differences against a legacy entry set and
deliberately does not pick a winner. Wiring either type in without that
equivalence evidence would convert an observation tool into an unverified
reimplementation of the analysis the pipeline already depends on.

`tools.prxload.load_program_image()` is the read-only Wave-1 adapter. It validates the
ELF32 envelope, checked load/file/guest spans, permissions, zero-fill extents, entry,
imports/exports, module metadata, and relocation records before allocating a flat image.
The immutable object carries source name/size/SHA-256, fixed-width guest spans, and
`bytes` payloads; `canonical_program_image_json()` serializes metadata deterministically
and omits raw payload bytes. It deliberately does not apply relocations or replace the
legacy `Prx` loader, so the current HST path remains authoritative while synthetic tests
compare both representations.

`tools.analyze.canonical_cfg_report()` emits schema version 2 as an observation-only
ownership report. Its instruction rows carry address, raw word, opcode identity,
delay-slot attachment, branch-likely annulment, owners and reasons. Edge rows distinguish
direct branches/jumps, calls, tail transfers, fallthrough, delay slots, and unresolved
computed transfers. The report also records interior entries, continuations, ownership
conflicts, jump-table candidates, data spans, padding, unowned executable words, partial/unreadable executable
spans, and explicitly unmapped entry candidates. `verify_canonical_cfg_report()` checks coverage and
structural consistency; `cfg_compatibility_findings()` reports differences from a legacy
entry set without silently selecting a winner. `canonical_cfg_json()` is stable for
fixtures and build-cache comparisons. The CFG gate rejects an owned in-range edge whose
target has no owner, plus ownership conflicts and unmapped entries. Non-padding words
outside known control-flow remain listed as unowned; this records uncertainty and does
not prove that no dynamic entry exists. Dynamic-entry ownership is not
modelled; the gate keeps such words visible as unowned instead of assuming the image
is complete. File adjacency after an unconditional transfer
does not make a word a callable. The opt-in `codegen.py --stack-census` flag
also requires the CFG gate and wraps generated callable entries to compare guest
`$sp` at entry and host return. Continuation entries share their callable's census;
flow exits are reported as excluded and keep the result `PARTIAL`, while an
ordinary unexplained stack delta reports `FAILED`. An unobserved workload reports
`NOT_OBSERVED`; a balanced workload that misses generated callable entries reports
`PARTIAL` with `unobserved=N`, so `COMPLETE` requires observing every expected entry.
A callable body that loads `$sp`, or writes it from two registers (#3576, as in
`addu sp, sp, v1`; an alloca's `subu sp, sp, v0` is not such a write unless `v0` is known to be
negative, #3858), owns its exit `$sp`,
so the census leaves it unwrapped: it is not an expected entry, and the report counts it as
`unwrapped=N`, which also keeps the result `PARTIAL`. A body that moves `$sp` by a register
(`addu sp, sp, reg`, or a `subu` of a register known to be negative) keeps the run-time verdict
described under tail transfers, so its tail
transfers still carry the restore of an alloca by a negative size.
These diagnostics are source-owned runtime evidence and make no physical PSP
correctness claim. The cosimulation harness classifies its source-owned
`spleak` cell as a positive control and passes only when that cell is the sole observed
mismatch, with its declared 32-byte delta; every other entry must balance. Neither
report is an optimizing IR or a production HST switch.

`assets/titles/synthetic.json` and `synthetic-title2.json` carry the source-owned
`psp-core-v1` / `profile-zero-v1` contract. Their shared PSPDEV fixture points to
`tests/fixtures/profile_zero`; each acceptance case names `profile-zero-e2e` as its
proving gate and retains its declared evidence class. That gate drives both
manifests through ProgramImage, analyzer/AOT package generation, and the headless
production runtime. The fixtures cover the public source route only. How far games
get is in [`COMPATIBILITY.md`](COMPATIBILITY.md#whole-library).
Generated output from a source-owned profile may be public in principle, but retail
or private-input-derived AOT remains local, ignored, and outside publication.

### Analysis IR view (advisory)

`tools/analysis_ir.py` turns the CFG report that `codegen.py --cfg-report=<path>` writes into a
module-wide view (#305): basic blocks with their delay slots, callables, resume entries and
continuations from codegen's `emitted_ownership_map`, the call graph, cross-references (code edges
and jump-table candidates) and, per instruction, the guest registers it reads and writes and its
memory access. An encoding the register table does not name stays `gpr_known: false`; nothing is
guessed. The IR is a projection, never an input: codegen does not read it, building it leaves the
report unchanged, and `analysis_ir.py verify` fails unless every function, block and instruction
owner matches the report it came from (`ANALYSIS_IR_PARITY PASS`). It checks the owner of each
resume entry and the continuation edges listed under each function.

External annotations (`nakagawa-analysis-annotations-v1`: address, kind, source, evidence class
and confidence) from Ghidra, decomp.me, manual review, runtime traces or hardware are compared
with the IR by `analysis_ir.py annotate`, which lists agreements, advisories and disagreements and
counts disagreements backed by runtime or hardware evidence separately. An annotation never adds,
removes or renames an analyzer fact. `export-annotations` writes the analyzer's own entries in the
same format, and importing it back gives only agreements. `explain <address>` prints why a word is
owned, how control reaches it and what annotations say about it. It checks the annotation
report's schema and IR hash before showing any verdicts. If the IR changes, run `annotate` again.

The main image's function imports and named library function exports travel with the ownership
map. The IR joins stub addresses to the [public prototype table](DECOMPME_INTEGRATION.md#the-exporter--toolsdecompme_exportpy)
by library and NID. Older reports lack these lists. Rebuild them to inspect imports.
The optional [pseudocode view](GHIDRA_WORKFLOW.md#3-build-the-analysis-ir) reads only the IR.

### Native title recognition projection

`python tools/title_manifest.py --print-public-catalog` emits an immutable C99
header from the explicitly included manifests in `assets/titles/`. The canonical
validator owns the schema; there is no second native title registry to maintain.
Excluded and unclassified files are not read, missing included files fail, and
symbolic-link/junction input paths are rejected. Run generation on a quiescent
checkout; these checks do not provide filesystem race isolation or provenance
attestation. Capture subprocess stdout as bytes to preserve the generated LF text.

The projection contains only title ID, display name, kind, canonical manifest
SHA-256, and explicit primary/compatible disc IDs. It preserves UTF-8 strings
through C compilation, rejects duplicate identities, and invents no disc IDs for
synthetic or homebrew titles. Native lookups use exact identifiers. The digest
also changes when non-projected manifest fields change; it identifies input
content and does not authorize it.

Recognition is not compatibility, preparation readiness, or permission to launch.
The existing manifest-to-plan and runtime-configuration generators retain those
separate responsibilities. Private overlays require their own explicit local
binding and collision policy in a future host consumer. The current player
prototype is not integrated by this projection. Source-owned tests generate,
compile, and execute the header; no retail input is required.

### The PARAM.SFO lookup rule

A disc's `PSP_GAME/PARAM.SFO` is found by one rule in two implementations: `nk_iso_inspect_scan`
in `src/core/nk_iso.c` (what `nk_iso_inspect` runs) and `_lookup_param_sfo` in
`tools/nk_core/iso_inspect.py` (what `inspect_iso` and the compatibility preflight run).
`test_param_sfo_lookup_gives_one_result_in_both_tiers` in `tools/test_iso_parity.py` makes each
case below as a synthetic disc at test time and requires the same result, and for a refusal the
same text, from both. A change to the rule changes both and that table.

1. **Root.** The root extent is the primary volume descriptor's root record. Its both-endian
   copies agree (ECMA-119 7.3.3), its size is 1 to 512 KiB, it is marked as a directory, and it
   lies inside the image. Otherwise: `Root directory extent is invalid (...)`.
2. **Scan.** A directory extent is read whole and its records are read in order (a zero length
   byte skips to the next sector). Every record read, a non-matching one included, must not
   cross a sector (6.8.1.1), must lie inside the extent, must hold its identifier (length of at
   least 34, an identifier of at least one byte), and must have equal both-endian extent
   copies. Otherwise the lookup is refused: `Malformed ISO: <root|PSP_GAME> directory record ...`.
3. **Match.** The first record whose identifier matches by the reader's rule (`nk_iso_name_matches`:
   no case, no `;version`, one trailing `.` dropped) ends the scan; a later record of the name is
   never read. Its extent must lie inside the image, otherwise the lookup is refused
   (`PSP_GAME directory extent is invalid`, `PSP_GAME/PARAM.SFO extent is invalid`). This differs
   from `nk_iso_find_in_dir`, which the reader's lookups use and which passes such a record over:
   a PARAM.SFO lookup never reads a disc as one without the file.
4. **PSP_GAME** must be a directory (`PSP_GAME is not a directory`), not empty
   (`PSP_GAME directory is empty`) and at most 512 KiB (`PSP_GAME directory extent is larger than
   524288 bytes`). A disc with no PSP_GAME record, or no PARAM.SFO record in it, is a disc without
   PARAM.SFO (`UNKNOWN`), not a refusal.
5. **PARAM.SFO** must not be a directory (`PSP_GAME/PARAM.SFO is a directory`), not empty
   (`PSP_GAME/PARAM.SFO is empty`) and 20 to 65536 bytes (`PSP_GAME/PARAM.SFO has an unsupported
   size`). The preflight leaves the size to its own check; every other caller applies it
   (`_check_param_sfo_size`).

The lookups the reader, the stager and the module walker make (`nk_iso_find_in_dir`,
`_lookup_iso_file`) follow the looser rule that `tools/test_iso_parity.py` also keeps in step:
they read only the records of the wanted name and pass an outside record over where a caller
asks for it. The scan above is stricter than they are on purpose: it decides what a disc is
called and whether it is a disc at all.

## Directory Layout

```text
NakagawaRecomp/
├── tools/              # Python offline compilation, verification, and audit tooling
│   └── nk_manager.ps1  # Canonical build/run/inspection orchestration
├── src/
│   ├── core/           # Shared native library, title, and launch services
│   ├── player/         # Native player UI and setup staging
│   ├── rt/             # C native runtime
│   │   ├── gpu_sdl3vk/ # SDL3 + Vulkan backend
│   │   └── ...
│   └── ref/            # C++ reference interpreter / differential-test support
├── assets/vfpu/        # Pinned VFPU lookup-table assets with provenance
├── font/               # Pinned replacement PGF fonts with provenance
├── build/              # Generated build output (Git-ignored)
├── docs/               # Maintained documentation and dated investigation records
├── Makefile            # Build driver
├── nk.ps1              # Simple build, doctor, and play entry point
└── README.md           # Project entry point
```

## `tools/` — Offline Compilation

These tools run on the development host before the native compiler.

| Script | Input | Output | Purpose |
| --- | --- | --- | --- |
| `prxload.py` | decrypted ELF/PRX | `*_image.bin` | Rebase modules, apply supported relocations, emit flat guest image |
| `imports.py` | ELF + base | `*_imports.toml` | Resolve PSP import NIDs for HLE/codegen |
| `analyze.py` | ELF | in-memory function map | Discover function boundaries/control-flow metadata |
| `codegen.py` | ELF + analysis/import data | `*_recomp.c`, `*_recomp_N.c`, headers/reports | Translate guest MIPS functions into C |

### Codegen internals

`codegen.py` is the translation core.

- **Function discovery:** consumes `analyze.py` results.
- **Code after padding:** code that nothing names but that follows a return is an entry at the word
  after the return's delay slot. When that word is `nop` padding, the first instruction after the
  padding is an entry too (#5708), because a computed jump to it names that instruction. A bare
  `jr $ra` there is not one, nor is a word that known code already owns.
- **Code outside the named sections:** `.text` and `.sceStub.text` name an image's code, but its
  executable segment may hold more. The build of the executable owns such code only where a
  pointer names it or known code reaches it: by a call, a jump or a branch (#5961), or by a
  straight line that runs on past the last word of the section. The first word reached there is an
  entry (`trace_function` in `tools/analyze.py`). Padding (`is_padding_word`: `nop`, `break` or
  erased bytes) that ends a section is no such line unless something reaches it, and padding alone
  after a section is no code (`runs_on_into_code`). The analysis also reports which ends of the code
  something runs off (`_run_off_ends`), since that decides how a body of such padding ends
  ([below](#current-execution-contract)). The build of a guest module owns no code outside its named
  sections but its import stubs, so any other transfer out of them stops by name.
- **Short methods in fixed program files (#6318).** Where code and data share one section,
  a table can name a short return even without a stack frame. Two distinct known frame
  entries must identify the table. The return, its delay slot and its position among the
  functions must fit (`_seed_overlay_methods`). A capture has separate evidence from a run
  and the [main program's slots](DEBUGGING.md) (#6296).
- **Non-code in an image without relocation evidence:** when the analyzer has no relocation
  evidence for an image (`relocated_words` is `None`), it cannot tell a word that holds a code
  address from any other. That is an overlay or an `ET_EXEC` executable loaded at a fixed address,
  a code capture, a PRX whose relocation map is empty or that is analyzed without a base (the
  pipeline never does the latter), and an `ET_REL` or relocation-bearing `ET_EXEC` loaded at a
  nonzero base, which the loader relocates without recording the words. Its seed sweeps (address
  pairs, `j`-shaped words, table stores, prologue words, the word after a terminator) and its
  data-section pointers can then start functions inside the data its code section holds. For such
  an image `analyze.py` judges every seed and call target the format does not name by the body
  codegen would emit for it (`_BodyWalk`: the rules of `codegen.function_flow`, every entry and
  every withdrawn address a boundary), and withdraws it when that body holds a word
  `reserved_encoding` judges no instruction (a reserved opcode, SPECIAL function or REGIMM `rt`,
  or a `blez`/`bgtz` form with `rt` set). The emitter and the interpreter refuse every such word,
  so codegen could not have translated that body: a withdrawal takes no translation away. The
  padding after a return is judged by the code it pads, since an entry there ends the padding's own
  body: it is withdrawn, and void, when that code is. The body
  judged is the split walk's (no edge enters another entry), which every form of the generated
  walk owns. A seed that a body which stays may own (the unsplit walk's reach of a kept entry or
  of a clean candidate, which follows a conditional edge into another entry) is never withdrawn,
  and neither are the
  entry point (and a prologue at the start of the executable segment), the exports and init
  array, the import stubs, and the addresses a run reached (capture entries and miss seeds,
  however they were first seeded); one of those whose body holds a reserved word stays. A valid
  instruction the translator does not support is no evidence, and neither is a transfer out of the
  image: a fixed-address overlay may call one loaded later. Every body that stays owns its unsplit
  reach: each candidate whose body holds no reserved word, an entry or not (a clean seed a data
  body's trace ran over first becomes an entry once that body is withdrawn), and each entry not
  withdrawn. What withdrawn bodies reach beyond that is their shadow: the sweeps skip it, so a
  seed whose evidence lies there is no evidence. The void is the part of the shadow from which
  every path runs into a reserved word (none returns, calls, since a callee may never return,
  jumps or branches out of the image, stops at `jr`, a syscall, `break` or `eret`, or enters an
  entry; a branch-likely's delay slot counts only on its taken path): proven never to run as
  working code. A delay slot needs that proof as a word of its own too (a jump may land on it),
  and the delay slot of a transfer that stays executable is never void. The rest of the shadow
  stays executable, as before the withdrawal; a withdrawn address there has no translated body
  and, if called, runs on the interpreter floor, which refuses at the reserved word if it gets
  there. Discovery runs again until a pass withdraws nothing.
  Every entry that is not withdrawn stays an entry in the next pass, and the data-section code a
  called pointer array proved stays code there (#6294), so a pass only adds
  boundaries and no body that stays runs on into words it did not own; each pass that continues
  withdraws at least one more address, so the loop ends without a limit. One walk answers for every
  seed of a pass, so a word is stepped once however many bodies own it. A withdrawn address ends
  every discovery path and stays a dispatch boundary in the generated code. An image whose code
  holds no reserved word is not walked. The judging walk (`_BodyWalk` in `tools/analyze.py`) follows
  `codegen._walk_body`'s rules for one shared walk over every seed; `tools/test_analyze_non_code.py`
  runs both over a seeded corpus of random bodies and fails if a generated body leaves the judged
  reach, or a judged body is not inside the generated split body. The one difference is a
  transfer in a delay slot: the judging walk steps such a slot when a branch also lands on it,
  the generated walk does not, and the emitter refuses every body with one, so it is a stub in
  either case. In a runtime module the module's spans exclude the void,
  and the descriptor registers an `SrModuleNonCode` record (count of withdrawn seeds and void words)
  only for a module that has one, so other descriptors are unchanged; a dispatch that reaches a
  withdrawn span stops with `NON_CODE_WITHDRAWN` (see [`DEBUGGING.md`](DEBUGGING.md)). The runtime
  finds a module's span, and the executable's, by a binary search. A module's registration
  refuses spans out of address order; the executable's spans, which the main image and each
  `--extra-elf` image register in any order, are kept sorted.
  In the executable and an `--extra-elf` image the void leaves the registered executable spans, so
  a dispatch there stops as not executable, without that name. Codegen refuses the build
  (`NON_CODE_TRANSLATED`) if an entry, or a word it walked for any function it emits (translated
  or not), lies in the void: the analyzer and the generator would disagree about what is code.
  Images with relocation evidence are untouched.
- **Instruction translation:** emits C operating on the shared `CpuState` ABI.
- **Narrow compatibility translations:** address-specific/custom behavior is allowed only when
  evidence justifies it and should be tracked as semantic debt rather than treated as a general
  translation rule.
- **Chunking:** generated functions are split into `<game>_recomp_0.c` through
  `<game>_recomp_N.c`. The count is computed from the discovered functions and
  `FUNCS_PER_CHUNK`; it is not fixed to eight HST chunks.
- **LLVM IR backend (opt-in, #330):** with `--backend=llvm` (`CODEGEN_BACKEND=llvm`),
  `codegen_llvm.py` lowers each function it supports to LLVM IR in `<game>_recomp_<n>.ll`
  beside its C chunk, from the same ownership and transfer rules, and keeps the C body,
  with the reason recorded, for the rest. [`LLVM_BACKEND.md`](LLVM_BACKEND.md) is the design.
- **Local register promotion (opt-in, #284):** `codegen.py --promote-registers` keeps the guest
  GPRs that a run of simple instructions touches in C locals (`_gpr<n>`). A GPR is loaded from
  `s->r[]` before its first read in the run, and every written local is stored back before each
  label, control transfer, instruction emitted the legacy way and the end of the body, so
  dispatch, the interpreter floor, HLE, the scheduler and the stale-code redirect always see the
  architectural register file. An instruction is promoted only when its translated line touches no
  other guest state than its GPRs, HI and LO, calls only the guest memory accessors, and neither
  returns nor jumps (`promoted_line_is_safe`); LLE-guarded accesses, FPU, VFPU, COP0, LL/SC and
  unaligned accesses stay legacy. A trace build mirrors every promoted write at once
  (`SR_PROMO_SYNC` in `src/rt/recomp.h`), so `mingw32-make cosim-selftest-promoted` compares the
  whole cosimulation corpus channel for channel. The win comes from the guest stores: they call
  runtime code, so without promotion the host compiler reloads `s->r[]` after each one. Generated
  code built at `-O0` gains nothing, so the option only pays off at `-O1` or above. Codegen prints
  `CODEGEN_PROMOTION` with the promoted, span, load and write-back counts. Making it the default
  needs all of these: the promoted cosimulation and the production-smoke and profile-zero routes
  pass; HST and PAC-MAN CE reach the same route results as the legacy build; HST's guest CPU time
  per frame (`SR_PERF` `cpu_ms`) improves by at least 5% at its qualified `-O1`; and compile time
  and peak compiler memory grow by at most 10%. Measured on 2026-10-29 (#284): every route still
  passes, but on HST at `-O1` the guest time outside the GE fell by only about 1.3% (two runs per
  build). The software GE takes 80% of guest time on that route, so frames sped up by about 0.25%.
  Chunk objects grew by 0.03%, and PAC-MAN CE at `-O0` was about 11% slower. The option therefore
  stays off by default. It does not drop write-backs of dead locals.

### Verification tools

| Script | Purpose |
| --- | --- |
| `codegen_gate.py` | Generate/compile translated code using `$CC` (falling back to `gcc`) and compare the pre-HLE execution trace with a supplied oracle |
| `funcdiff_cmp.py` | Compare developer-supplied per-function traces |
| `ppmdiff.py` | Compare framebuffer snapshots, commonly software-vs-Vulkan A/B output |
| `gen_microtest.py` / `microtest_gate.py` | Build targeted instruction/function verification cases when the required external inputs are available |
| `verify_gates.py` | Orchestrate optional codegen/microtest gates and report missing oracle inputs as blocked |

In-repository A/B agreement is evidence of local consistency; it is not by itself an external
proof of PSP correctness.

## `src/rt/` — Native Runtime

The runtime executes generated guest functions and implements the host side of PSP services.

### Core

| File | Purpose |
| --- | --- |
| `recomp.h` / `recomp.c` | Shared `CpuState` ABI, guest-memory access helpers, dispatch support, instrumentation |
| `sched.c` | Cooperative PSP-thread scheduler and wait/lifecycle behavior |
| `sr_coro.c` / `sr_coro.h` | Host coroutine abstraction: Windows fibers on Windows and the POSIX/ucontext path where supported |
| `driver.c` | Runtime entry point, image setup, tracing/termination plumbing |
| `debug.c` / `debug.h` | Centralized debug categories and memory-watch support |
| `perf.c` / `perf.h` | Runtime performance counters/telemetry |
| `domain_mode.c` / `domain_mode.h` | LLE Phase 1 per-domain HLE/LLE mode table (every domain defaults to HLE), the NID-to-domain and export registries, and the `sr_import_call()` seam that generated import stubs use instead of calling `sr_syscall()` directly |
| `fbcap.c` / `fbcap.h` | Presenter-neutral frame-capture service: owns the capture state and the atomic P6 PPM publisher, so a capture means the same thing whichever presenter showed the frame |
| `fbcap_policy.c` / `fbcap_policy.h` | Deterministic policy for who owns the single frame-capture slot when both `SR_FBDUMP` and `SR_FBSNAP` are set |
| `videorec.c` / `videorec.h` | Run recorder (`SR_VIDEOREC_DIR`): one video frame per VBLANK from the presenter plus the guest's mixed audio on one guest timeline, encoded through FFmpeg or written raw |

### HLE

| File | Purpose |
| --- | --- |
| `hle.c` | PSP syscall/NID dispatch (`sr_syscall()`), the handler table and registration API, kernel object UIDs and the user-memory allocator, HLE code shared by two or more subsystems, and `sr_hle_init()`, which calls every subsystem's registrations in order |
| `hle_<subsystem>.c` | One file per subsystem in `tools/hle_registry_meta.py` (`hle_audio.c`, `hle_io.c`, `hle_kernel_thread.c`, ...): its handlers, their state and its registrations (#307) |
| `hle_power.c` / `hle_power.h` | `scePower` battery and power-source getters and the emulated boot and bus clocks, with values measured on a PSP-3000 |
| `hle_evidence.h` | Generated table of registered HLE NIDs whose evidence class is `unverified` (by `tools/verification_ledger.py`); `sr_syscall` logs the first call of each and nothing else reads it |
| `hle_host.c` / `hle_data.c` / `hle_route.c` | HLE infrastructure that registers no NIDs: host primitives and checked host paths; the data-root lookup and `/DATA/FONT`; acceptance routes and frame capture |
| `hle_internal.h` | Private header of the runtime HLE files: shared types, macros and small helpers, and the declarations one file defines and another uses. `tools/hle_sources.py` lists the files |
| `hle_thread_selftest.c` | Game-input-free Windows and Linux harness that executes selected production HLE handlers through registered NIDs against a synthetic scheduler world |
| `audio_sdl3.c` | Public-safe SDL3 host audio backend linked under `PUBLIC_SAFE=1`; fails closed with a diagnostic when no device is available. It was named `audio_unavailable.c` until 2026-11-01 but is a working backend, not a refusing stub; the lineage-sensitive `audio.c` backend was retired on 2026-10-25 and no build compiles it |
| `iso_public.c` / `iso_dir_walk.c` / `iso_mods.c` / `iso_internal.h` / `iso.h` | Public-tree UMD/ISO backend linked under `PUBLIC_SAFE=1` using `nk_iso` (`iso_dir_walk.c` holds the PPSSPP-derived directory walk and physical starting-sector lookup; `iso_mods.c` serves [a mod folder's files](SETUP.md#mods-your-own-files-in-place-of-the-discs) in place of the disc's, below every read, lookup and listing); `iso_unavailable.c` is kept as a stub alternative; the private `iso.c` backend was retired on 2026-10-25 |
| `pgd.c` / `pgd_api.h` | Disc PGD reader, part of every runtime build and always on: decrypts PGD-protected files of the user's own disc image in memory, on the user's device, with the per-file key the game supplies at run time. Adapted from PPSSPP ([origin](../src/core/PROVENANCE.md)). A PGD it cannot open reaches the guest as error `0x80510204` with one named line, `SEMANTIC_BOUNDARY: PGD_<cause>` (`PGD_HEADER_INVALID`, `PGD_MAC_MISMATCH`, `PGD_KEY_WRONG`, `PGD_TRUNCATED`, `PGD_CONTEXT_REQUIRED`, `PGD_SETUP_UNAVAILABLE`, `PGD_DISC_REQUIRED`, `PGD_KEY_INVALID`). A setup that fails on a file already open as protected also drops the earlier view, so the file reads as its plain bytes from offset 0 (PPSSPP-derived), and says so once, `SEMANTIC_BOUNDARY: PGD_RESETUP_FAILED`; a block that cannot be read fails the whole read with `0x80010005`, the position unchanged, `SEMANTIC_BOUNDARY: PGD_BLOCK_READ_FAILED` once. Both are also said once on screen as a short in-game message (`gui_toast`, [#4939](https://github.com/Jstar269/nakagawa-recomp/issues/4939)). No build leaves the reader out. A private backend had this file name until it was retired on 2026-10-25; the reader is a different file, and `tools/test_public_ci_wiring.py` holds the path to it |
| `mpeg.c` | MPEG/SAS/Atrac-related behavior derived in part from PPSSPP lineage |
| `savedata.c` | Utility savedata mapped to host storage |
| `pgf_public.c` | Project-authored public PGF reader linked under `PUBLIC_SAFE=1`, written from `docs/cleanroom/PGF_SPEC.md` (#349); the lineage-sensitive private backend `pgf.c` was retired on 2026-10-25 |
| `h264_mf.c` | Windows Media Foundation video-decode integration |
| `h264_ffmpeg.c` / `h264_ffmpeg_sub/` | Portable H.264 backend: the pinned FFmpeg n4.4 decoder subset, the default off Windows (`H264_FFMPEG=1`, [#1263](https://github.com/Jstar269/nakagawa-recomp/pull/1263)) |
| `h264_null.c` | Shared H.264 front end (decoder instances, PSMF demux, backend selection) and the null backend, which fails closed with a named boundary when no decoder is built (`H264_FFMPEG=0` off Windows) |
| `osk_win.c` | Win32 on-screen keyboard input box; it blocks its caller until the person answers, so only the text-entry worker shows it |
| `osk_text_entry.c` / `osk_text_entry.h` | Project-authored, non-blocking keyboard text entry: answers a field in the game window when the presenter can draw the keyboard, otherwise shows the input box on a worker thread so the keyboard never stops guest time; closes whatever it shows when the title drops the keyboard, and opens nothing under the offscreen presenter |
| `osk_overlay.c` / `osk_overlay.h` | Project-authored in-window on-screen keyboard: the key grid, cursor, typing, the guest's length bound and inputtype, the UTF-16 answer, and edge-based pad input. Pure C with no host dependency; the session it keeps is the one the HLE keyboard polls and the vblank controller latch feeds |
| `osk_overlay_paint.c` / `osk_overlay_paint.h` | Draws the in-window keyboard over the host copy of the frame the SDL3/Vulkan presenter is about to show, with SDL's software renderer. Guest VRAM is never written, and the frame capture sees the same pixels |
| `msgdialog_overlay.c` / `msgdialog_overlay.h` | In-window message dialog (`sceUtilityMsgDialog`): the message, OK or Yes/No with the cursor on the game's default, the answer and edge-based pad input. Imported from pataport byte-identical ([`src/rt/PROVENANCE.md`](../src/rt/PROVENANCE.md)). Pure C, no window. |
| `dialog_ui.c` / `dialog_ui.h` | Adapted in part from pataport's `msgdialog_overlay.c` ([`src/rt/PROVENANCE.md`](../src/rt/PROVENANCE.md)): when a system dialog waits on a person (never in a hidden, headless or automated run), the savedata list chooser with its overwrite and delete questions, and the session that routes the pad and keys to the open dialog. Drawn by `gpu_sdl3vk/ace_ui.c`. Pure C, no window. |
| `gui.c` | Host GUI/input integration and fallback presentation plumbing |

Unknown/unregistered PSP operations are not intentionally converted into fabricated success in a
scheduled game run. Missing behavior should fail visibly so the HLE gap remains observable.

### GE / graphics

| File | Purpose |
| --- | --- |
| `ge.c` | Software GE rasterizer with PPSSPP-derived behavior; dedicated `-O2` build rule |
| `ge_thread.c` | The host thread that runs display lists beside the guest behind `SR_GE_THREAD=1`, off by default ([The GE thread](#the-ge-thread)) |
| `ge_shared.h` | Constants/data shared by renderer paths |
| `gpu_sdl3vk/sdl3vk.c` / `.h` | SDL3/Vulkan initialization, host window/input/presentation |
| `gpu_sdl3vk/ge_gpu.c` / `.h` | Vulkan GE command processing |
| `gpu_sdl3vk/shaders/` | GLSL sources and checked-in embedded shader data |

`SR_GPU_GE=1` selects the Vulkan GE path; `SR_GPU_GE=0` selects the software comparison path.
Neither path should be described as an external PSP oracle.

### VFPU

| File | Purpose |
| --- | --- |
| `vfpu_interp.c` | Single-instruction VFPU interpreter using the pinned lookup tables in `assets/vfpu/` |
| `vfpu_fuzz.c` | Differential harness for translated VFPU behavior versus runtime/reference behavior |

### Host-neutral parts and their seams

Four parts of the player and the runtime do work that is not specific to the PSP: reading disc
images, mapping host input, fitting and saving pictures, and delivering sound. This is the map of
where each one can be used alone and what still ties it down
([#4968](https://github.com/Jstar269/nakagawa-recomp/issues/4968)). It describes the code as it is;
it does not promise a stable API to other projects.

**Usable alone** means that the unit and every project header it includes reach no guest state
(`recomp.h`, `hle_internal.h`), no player state (`player_state.h`) and no SDL3 or Vulkan header.
`TestHostNeutralSeamMap` in `tools/test_lint_docs.py` checks that for each file in this table. On
Linux it also links each unit with only the files its row names (libchdr itself is left out).

| Part | Unit | Interface | Also needs at link time |
| --- | --- | --- | --- |
| Disc image | `src/core/nk_iso.c` | `nk_iso.h`: `nk_iso_reader_open`, `_lookup`, `_read`, `_list`, `_close` | `nk_shared_helpers.c`, the platform layer; `nk_title_catalog.c` too, unless built with `NK_ISO_NO_PLAYER_EXTRAS` |
| Disc image | `src/core/nk_disc_expand.c` | `nk_disc_expand.h`: `nk_disc_expand_file`, `nk_disc_file_identity` | `nk_iso.c` built without `NK_ISO_NO_PLAYER_EXTRAS`, `nk_title_catalog.c`, `nk_psp_inflate.c`, `nk_psp_sha1.c`, `nk_shared_helpers.c`, the platform layer |
| Disc image | `src/core/nk_disc_chd.c` | `nk_disc_chd.h`: registers the CHD backend | `nk_disc_expand.c` and every file its row names, and the vendored libchdr |
| Disc image | `src/core/nk_disc_verify.c` | `nk_disc_verify.h`: `nk_disc_hash_file` and the disc list | `nk_psp_inflate.c`, `nk_json.c`, `nk_shared_helpers.c`, the platform layer |
| Input | `src/core/nk_input_profile.c` | `nk_input_profile.h`: the profile file and the `nk_input_profile_eval_*` functions | `nk_json.c`, `nk_shared_helpers.c`, the platform layer |
| Input | `src/player/input_settings.c` | `input_settings.h`: capture, conflicts, calibration | `nk_input_profile.c`, `nk_json.c`, `nk_shared_helpers.c`, the platform layer |
| Presentation | `src/rt/fbcap.c` | `fbcap.h`: `sr_png_encode_rgba`, `sr_png_encode_bound`, `sr_file_publish_new` | `nk_shared_helpers.c`, the platform layer |
| Audio | `src/rt/audio_resample.c` | `audio_resample.h`: `sr_audio_resampler_init`, `_push`, `_pull`, `_reset`, `_destroy` | Nothing |

The platform layer is `nk_platform.h` with `nk_platform_win32.c`, `nk_platform_posix.c` or
`nk_platform_n3ds.c`. `nk_title_catalog.c` is generated, in `src/core/generated/`. `nk_psp_sha1.c`,
which the `nk_disc_expand.c` and `nk_disc_chd.c` rows need, is labelled GPL-3.0-only; the other
project files in the table carry an "or later" label.

What stays with its present owner, and what is still tied:

- **Disc image.** The ISO9660 parser is already shared: `src/rt/iso_public.c` compiles `nk_iso.c`
  into the runtime and adds the guest's `disc0:` paths, which stay there. `src/player/iso_reader.c`
  adds the launcher's result types and includes `player_state.h`, so another tool should call
  `nk_iso.h` instead. `src/rt/archive_vfs.c` reads a title's archives, not disc images.
- **Input.** The device snapshot has no type of its own. It is two arrays, `host_buttons` and
  `host_axes`, that the runtime (`sdl3vk.c`) and the launcher (`main.c`) each fill from SDL3 and
  hand to the profile code. The conflict and calibration code is in the player's folder but needs
  none of its screens. `src/rt/hle_input.c` keeps the PSP pad: sampling, latches and `sceCtrl`.
- **Presentation.** The PNG encoder keeps no state. The rest of `fbcap.c` is the capture service,
  which holds one capture for the whole process. The rectangle math (`sdl3vk_present_plan`,
  `sdl3vk_present_plan_inset`, `sdl3vk_present_needs_clear`) needs no device, but it lives in
  `src/rt/gpu_sdl3vk/sdl3vk.c`, returns a type of that backend, and its header includes `recomp.h`.
  Windows, swapchains and the present calls stay with the host.
- **Audio.** The resampler always converts to 44100 Hz stereo. `src/rt/audio_sdl3.c` joins the queues,
  the limiter, the pause fades and the SDL3 device for the PSP's nine mixer inputs, and reports to
  `perf.h`; there is no separate PCM ring. `src/rt/hle_audio.c` keeps the PSP's channels, voices and
  mixing.

`PORTABLE_CORE_SRCS` in `mk/runtime_sources.mk` is a different list: the runtime files that compile
without SDL3, PSP emulation included. A file's place there says nothing about this map.

**Before a part moves.** Name the second program that will use it. Move the smallest unit that program
needs, keep the behavior, and run both programs against the same interface in a test. The rectangle
math is the smallest move left. A unit that writes a file keeps its finish-then-rename step, so a
failed write never replaces a good file.

## `src/ref/` — Reference Interpreter

The separate C++ interpreter provides an independent execution implementation for verification
work. It is not linked into the normal game executable.

| File | Purpose |
| --- | --- |
| `cpu.h` | C++ mirror of the guest CPU state needed by the interpreter |
| `interp.cpp` / `interp.h` | Instruction-level reference execution |
| `run_elf.cpp` | Reference runner used by verification workflows |
| `selftest.cpp` | Reference-interpreter/runtime self-tests |

Trace format: `tools/TRACE_FORMAT.md`.

## `CpuState` ABI

`src/rt/recomp.h` defines the load-bearing state shared with generated code. The current structure
contains:

- `r[32]` — MIPS general-purpose registers;
- `hi`, `lo` — integer multiply/divide state;
- `pc` — current guest PC at maintained boundaries;
- `f[32]` / `fi[32]` — FPU register view;
- `fcr31`, `fpcond` — FPU control/condition state;
- `v[128]` / `vi[128]` — physical VFPU register file;
- `vfpuCtrl[16]` — VFPU control/prefix/condition state;
- `cop0[32]` — modeled COP0 register bank; COP0 status is `cop0[SR_CP0_STATUS]`. Count goes up once per
  CPU clock cycle (`PSP-CPU-EDGES-001`), so `mfc0` computes it from guest time and the CPU clock that is
  set, and `cop0[SR_CP0_COUNT]` holds only the offset an `mtc0` leaves. No Compare match is modeled.
  `mfic` and `mtic`, kernel code's access to the interrupt-enable word, stay a named stop
  ([#5476](https://github.com/Jstar269/nakagawa-recomp/issues/5476));
- `next_pc`, `in_delay_slot` — branch/delay-slot bookkeeping;
- `flow_kind`, `flow_target` — runtime transfer metadata;
- `llbit` — the MIPS32 LLbit used by `ll`/`sc` (see "LL/SC link state" below).

The layout is versioned by `SR_CPUSTATE_ABI_VERSION` (currently `3u`; v3 appended `llbit`
at offset 996, size 1000) and is checked in both C and C++ at compile time.

There is **no separate `lr` member**. MIPS `$ra` is general register `r[31]`; similarly `$sp` is
`r[29]` and `$gp` is `r[28]`.

Changing this layout requires coordinated updates to every consumer and explicit ABI/offset
verification. The consumers are: the `_Static_assert`/`static_assert` blocks in `recomp.h`;
`ref::CpuState` in `src/ref/cpu.h`; `CPU_STATE_ABI_VERSION` in `tools/codegen.py`, which the
generated `generated_funcs.h` checks against the runtime; the offsets and version in
`tools/mem_debug.py` (live process view and `crash_dump.bin` header); the package-layer epochs
`GENERATED_CODE_ABI_EPOCH`/`RUNTIME_ABI_EPOCH` and the `CPUSTATE_ABI_EPOCHS` table in
`tools/nk_core/package_cache.py` with their native twins in `src/core/nk_title_manifest.h`
(every layout version bumps both; `tools/test_package_cache.py` pins them to this header); and
the AOT package's `runtime.abi_version`, which the player compares with its own
`SR_CPUSTATE_ABI_VERSION`, so packages built for an older ABI are refused until rebuilt. `recomp.h` is hashed into the runtime,
codegen and generated-code build profiles, so every object that includes it rebuilds.

### LL/SC link state

`ll` (opcode 0x30) loads a word and sets `llbit`. `sc` (opcode 0x38) stores `rt` and writes 1 to
`rt` only while `llbit` is set; otherwise it stores nothing and writes 0. `sc` leaves `llbit` as
it found it (the MIPS32 Release 2 operation). Both execution tiers implement this:
`tools/codegen.py` `_ll_sc_stmt()` and the production interpreter in `src/rt/guest_interp.c`;
the reference interpreter in `src/ref/interp.cpp` follows the same rule. A PSP-3000 measured
it (`PSP-LLSC-001`, [hardware oracle index](HARDWARE_ORACLE.md#measured-to-date-index--exact-cells-only-do-not-generalize)):
a second `sc` after a successful one, with no new `ll`, stores and writes 1, and an `sc` to an
address other than the one `ll` loaded also stores and writes 1, so `sc` keeps the link and
compares no address. `tests/native/cpu_lle_selftest.c` and `src/ref/selftest.cpp` run the probe's
three windows against those words. `PSP-CPU-EDGES-001` measured the events: an `sc` stores and
writes 1 after a store to the linked word or to its neighbor since the `ll`, and stores nothing and
writes 0 after a syscall (`sceKernelGetThreadId`) or a thread switch, 8 of 8 trials each.

The MIPS32 contract clears LLbit on an exception return (ERET). On the PSP every event that can
run other code between a thread's `ll` and its `sc` -- a thread switch, an interrupt, a callback,
a kernel syscall -- reaches the thread again through an exception return. This runtime models
those events at a fixed set of points, and `sr_cpu_link_clear()` runs at exactly these:

| Event | Where |
| --- | --- |
| exception return | `sr_cpu_eret()` (`src/rt/cpu_lle.c`), on a successful return only |
| thread switch-in | `sched_load_thread_context()` (`src/rt/sched.c`), the only place `sched_run()` resumes a thread, so every parking path (`sr_yield`, blocking HLE waits, preemption) is covered |
| interrupt return | `deliver_vblank()` and `scheduler_alarm_deliver()` after restoring the interrupted frame; `scheduler_ge_service()`, `scheduler_vtimer_service()` and the waiting-GE delivery in `scheduler_service_pending()` (`src/rt/sched.c`); `vtimer_call_handler()` (`src/rt/hle.c`) |
| callback / nested guest call return | `sr_callback_dispatch_one()` (`recomp.h`), `ge_call_guest()` (`src/rt/hle_route.c`), `ge_call_guest_gp_rv()` (`src/rt/hle.c`), `call_guest3()` (`mpeg.c`) |
| HLE syscall return | `sr_syscall()` after the handler runs; a call linked to a started module's guest export is a plain jump on hardware and does not clear |

Outside the sweep harness (`src/rt/form_sweep.c`), nothing else writes `llbit`. In particular a
`SR_YIELD` point whose `sr_yield()` neither switches threads nor delivers an interrupt leaves the
link set, and exception entry does not clear it (the handler's `eret` does).

Forward progress. Interrupts are delivered and threads switched only from `sr_yield()` or from
inside an HLE call, and `sr_yield()` is reached only from `SR_YIELD`, which the generated code
places at function entry and on backward branches, and from the same yield point in the dispatcher
and at the interpreter's taken backward transfers. An `ll .. sc` window that contains no call, no
backward branch and no syscall -- the shape of every retry loop `L: ll; ...; sc; beqz L` -- has
no clearing point inside it, so its `sc` succeeds on the first pass after any earlier failure.
The retry branch's own `SR_YIELD` runs after the failed `sc` and before the next `ll`, outside
the window. A window that does contain a yield point fails only when the time slice expires
inside it and another thread is runnable or an interrupt is pending; `sr_yield()` then grants a
fresh slice of `TIMESLICE` yield points, so the next pass succeeds unless the window itself holds
that many. A window that contains an HLE syscall fails on every pass, as it would on hardware for
a kernel call.

## Build System

### Important Make variables

| Variable | Default | Purpose |
| --- | --- | --- |
| `GAME_NAME` | `mygame` | Build/output identifier |
| `GAME_ELF` | `eboot.elf` | Decrypted ELF path; HST normally supplies its canonical private path through the manager |
| `GAME_BASE` | `0x08804000` | Generic rebased-ELF load base; HST requires `0` |
| `GAME_ENTRY` | `0x08804000` | Generic entry; HST requires `0` and runtime initialization resolves the actual entry |
| `VULKAN_SDK` | empty for direct Make; manager discovers explicit > environment > newest valid `C:/VulkanSDK/<version>` | SDK path used for Vulkan headers/import libraries; the manager validates capability before invoking Make |
| `GAME_EXTRA_ELFS` | empty generically; HST-specific inside its Make block | Additional decrypted modules |

### Two-phase build

The `all` target intentionally invokes Make twice:

1. `pipeline` generates/rebases the image, imports, and generated C;
2. a second `compile` invocation reparses the Makefile after generated chunk files exist.

`CHUNK_OBJS` is based on `$(wildcard ...)` at parse time, so collapsing the process into a single
`all: pipeline compile` dependency pass can omit generated chunks on a clean build.

### Source-owned production smoke

`mingw32-make production-smoke` generates a deterministic PSP-shaped ELF/PRX fixture under
`build/production-smoke/`, then enters the ordinary two-phase `all` target with `PUBLIC_SAFE=1`.
The fixture is a recipe in [`tests/fixtures/production_smoke/`](../tests/fixtures/production_smoke/); the PRX,
`~PSP` header, relocated image, generated C, objects, link map, executable, and run logs remain
ignored build outputs.

This gate covers two load segments, PSP-header BSS recovery, type-A relocation, import discovery,
entry/helper analysis, multiple generated chunks, the complete public-safe production link, the
real driver and registration table, scheduler startup, real NID dispatch in `hle.c` (one synthetic
import plus the sceImpose language setter/getter pair, whose guest-observed round-trip the driver
asserts), a checked guest-memory sentinel, and the absence of unimplemented-NID dispatch misses.
It is useful before bringing up another title because it catches generic
pipeline and composition failures without requiring an ISO: dropped production objects, stale or
missing chunks, entry discovery regressions, bad relocations/imports, broken scheduler startup,
guest-to-HLE dispatch failures, fake-success handler regressions on the covered NIDs, and
public-safe link drift.

It does **not** establish commercial-title compatibility or legality, PSP timing, rendering or
audio correctness, physical UMD behavior, or title-specific runtime bindings. Those remain separate
private-title, visual/audio, and hardware evidence domains.

#### AOT-gap dispatch seam

`mingw32-make production-smoke-gap` builds the same source-owned fixture in its `aot-gap` mode:
identical guest addresses (entry, helper at `0x08804068`, import stubs, out-slots, result slot,
sentinel), but
the mode's build-time codegen choice `--omit-aot=0x08804068` removes the helper from native
emission/registration only. The guest bytes stay complete in the image inside the ordinary
executable `.text` extent; region A's direct `jal` therefore compiles to the ordinary production
`dispatch(s, 0x08804068)` statement — the same mechanism real generated code uses when control
leaves its directly compiled destination set. Generated `sr_register_all()` records the analyzer's
exact executable ranges before registering native functions; mapped guest RAM outside those ranges
is never implicit code. The production interpreter executes the omitted helper's source-owned bytes
and its delay slot, then transfers to registered AOT region B at `0x08804098`. Region B commits the
interpreted `0x00001235` value before the real HLE path and production-driver assertion. Nothing
patches generated C after codegen and nothing substitutes host-side helpers.

The scalar interpreter floor also covers `lwl`, `lwr`, `swl` and `swr`. These
forms merge bytes within the aligned containing word, use the same runtime
accessors as generated code, and retain fail-closed bounds checks in the
interpreter.

#### AOT/interpreter cosimulation

`mingw32-make cosim-selftest` takes the same seam further: one pipeline run over a source-owned
synthetic guest ([`tests/fixtures/cosim/`](../tests/fixtures/cosim/)) produces both execution lanes for the same
guest bytes, and a comparator runs every cell twice — once through the generated `f_<addr>` body,
once through the production interpreter floor with that body absent from the dispatch table — then
reports the **first** difference. Selection is at run time rather than through `--omit-aot`, so one
build compares every cell.

Four independent channels are compared: the canonical per-instruction trace
([`tools/TRACE_FORMAT.md`](../tools/TRACE_FORMAT.md), which the interpreter now emits in the same
branch-before-delay-slot order as generated code), the ordered guest writes seen by
`sr_note_mem_write()`, the guest memory window, and the full architectural state vector.
`mingw32-make cosim-mutants` proves the comparator is load-bearing by rebuilding it against a
mutated copy of the interpreter — or of `tools/codegen.py`, so both sides of the differential are
covered — and requiring each defect class to fail the gate.

Three lane `MIXED` cells (`xcall`, `xtail`, `xnest`) install every native body except one, which is
the seam the AOT-gap floor actually crosses: native caller, dispatch miss, interpreter, back. Beside the
comparison the harness runs interpreter-tier assertions the two-lane shape cannot express — a
fail-closed negative corpus, a sweep of every control encoding in a delay slot, the `jalr`
link-register shape, and a census that probes the production decoder and requires the set it
decodes to equal the set the cells execute.

`CpuState.pc` is not compared directly, because it is not a shared architectural field: generated
code does not maintain a **per-instruction** architectural PC (each instruction's address is a
literal in its `sr_begin()` call), while the interpreter advances `pc` per instruction and leaves
the handoff destination there. Generated code is not silent on `pc` in general — it assigns
`s->pc` at a VFPU interpreter fallback, at a conditional branch leaving the current function, and
in the profile stubs — so the per-lane assertion is exact for the fixture's cells rather than
universal. Both lanes are instead normalized to one **handoff target** and required to
agree, and each lane's own PC behavior is asserted so a change fails the gate rather than silently
redefining the field. `next_pc` and `in_delay_slot` are asserted to remain unclaimed by both lanes,
keeping a future COP0 BD/EPC model free of an existing consumer. The full contract, the cell list
and the limits of the evidence are in [`tests/fixtures/cosim/README.md`](../tests/fixtures/cosim/README.md).

### Compile flags

The live Makefile currently uses:

- **Generated translation units:** direct Make defaults to `-O0`. A validated private title
  adapter may request measured profile-specific values.
- **General runtime objects:** `$(CFLAGS)`, whose direct-Make default begins with `-O0`, plus
  `fno-strict-aliasing`, include paths, feature defines, and warnings.
- **`ge.c`:** a dedicated `-O2 -fno-math-errno` compile rule for software-rasterizer speed.
- **Portable-core objects:** a separate host-neutral `PORTABLE_CORE_CFLAGS` set, currently `-O0`.
- **One rounding per operation (#5863):** every set above, and `LITE_CFLAGS` of the 3DS build, ends
  with `FP_CONTRACT_FLAG` (`-ffp-contract=off`), and `nk_add_title_runtime` in `CMakeLists.txt`
  gives it to every object of a bundled Android title. Where the target has a joined multiply-add
  (arm64), GCC joins across statements from `-O2` on and Clang joins within one expression at every
  level, and the joined operation rounds once where x86-64 rounds twice. The x86-64 baseline has no
  such instruction, so its code rounds twice with and without the flag. GCC's x86-64 objects are the
  same either way; Clang's can differ in the order and the vectorising of the operations, because
  without the flag Clang marks `a * b + c` as joinable and splits it again late. A caller's own
  `CFLAGS`, `GE_CFLAGS` or `RECOMP_FLAGS` cannot turn it off. On the LLVM route functions with FPU
  or VFPU instructions stay in C and take the flag there. In the IR a `contract` or `fast` mark
  decides, not the last compile's flags: the lowering writes none, and the flag keeps them out of
  the shim's bitcode. Code that needs one rounding calls `fma()`, as the enhancement packages'
  scaling does (`tools/codegen.py`). `tools/test_build_system_parity.py` and
  `tools/test_codegen_llvm.py` check each way.
- **The player:** `RUNTIME_OPT` (direct-Make default `-O0`) for every source but
  `src/core/nk_disc_expand.c`, which is compiled on its own at `PLAYER_DISC_EXPAND_OPT` (`-O2`):
  adding a compressed disc image or a PSN package hashes every byte of it there, five to six
  times faster than at `-O0` on a 1 to 4 GiB file. `CMakeLists.txt` gives that file the same level, and
  `tools/test_build_system_parity.py` checks that the two agree.
- **The UI units in the player:** the nk_ui sources and the player's screens (`PLAYER_NK_UI_SRCS`) are
  compiled on their own at `NK_UI_OPT` (`-O2 -ffp-contract=off`, `mk/nk_ui.mk`), in the player, in its
  UI test builds and in the UI selftests that compare the committed goldens (#4027). The launcher
  lays out and draws on the CPU, and at `-O0` a frame of its background waves took about twice as
  long (26 ms against 13 ms for a 480 x 270 frame on a Ryzen 9 5900X). `-ffp-contract=off` stops
  the compiler joining a multiply and an add into one operation where the target has one (arm64),
  which would round differently from x86-64. `CMakeLists.txt` sets the same options on the same
  units and the parity test checks both. The same sources in a title's build keep `$(CFLAGS)`, so
  `RUNTIME_OPT` and the package build's level still decide there.
  A profile stamp named after the hash of each program's whole UI compile command (`.player-ui-flags-*`
  in the build root: the options, the defines, the SDL3_ttf feature and the include paths) makes Make
  rebuild the UI objects of the player, its UI test and the pseudo-launcher when any of them changes
  and when it changes back, and the parity test reads the command each build system would run for
  every one of these units.

The opt-in guest-PC profiler uses an explicit occupied bit, so guest PC `0x00000000` is a valid
profile key for zero-based images. Its bounded 64-probe lookup reports `lookup_drops` in every
profile dump; a nonzero value means the hotspot ranking is incomplete and must not be treated as
authoritative. `make profiler-selftest` covers the zero-PC and saturated-probe cases without game
inputs.

A package build compiles the runtime at `-O2` and generated code at `-O1` for every title
(`PACKAGE_RUNTIME_OPT` and `PACKAGE_RECOMP_OPT` in
[`tools/nk_core/package_cache.py`](../tools/nk_core/package_cache.py)); direct Make stays at
`-O0/-O0`, and an explicit `RUNTIME_OPT` or `RECOMP_OPT` wins. The level was measured for #1730
on HST and two other titles: `-O1` ran generated guest code 11-33% faster than `-O0` outside the
GE, and `-O2` was no faster than `-O1` beyond run-to-run noise while taking up to 3.3 times the
build CPU time. Clang and other option sets, on public code, are in
[`COMPILER_COMPARISON.md`](COMPILER_COMPARISON.md) (#317). A body too large for its unit compiles
alone at `-O0` ([packaging](RUNTIME_PACKAGING_ARCHITECTURE.md)). A title bundled in the Android APK
(`nk_add_title_runtime` in `CMakeLists.txt`) reads the same two levels from `package_cache.py` and
each unit's fallback from `<game>_recomp_opt.mk`, and compiles generated C with the Makefile's
`RECOMP_FLAGS`, `-fno-strict-aliasing` included. Both Android title routes compile every object
with `-fvisibility=hidden` and link with `-Wl,-Bsymbolic`, so calls between generated bodies and
reads of runtime globals bind inside the library instead of through the PLT and GOT
(`tools/test_android_build.py` checks a built library). On arm64 both also pass
`-mno-outline-atomics`, so an atomic operation is inline and not a call to a helper that picks the
instructions at run time; the library still runs on every arm64 CPU (#4665).
Runtime, generated-code, and codegen profile changes have separate content-addressed invalidation
stamps. C objects emit `-MMD -MP` dependency files so transitive headers participate in freshness.
The [`Makefile`](../Makefile) is the source of truth for the current optimization split and
generated chunk policy.

## Current execution contract

[AGENTS.md section 7](../AGENTS.md#7-current-execution-contract) points here, and this contract binds every change to
the areas it names. Re-check live source before changing these; PR numbers are navigation, not evidence.

- **PR #118:** the interpreter is a fail-closed floor: only analyzer-owned spans run, unsupported forms fail closed; not an all-Allegrex interpreter.
- **Issue #5706:** both paths link before the slot even when a likely branch annuls it. The interpreter also
  accepts VFPU condition branches, CC transfers, `vcmp` and the three prefix barriers. On straight-line paths
  a compare leaves the old condition visible to the next `bc1` or `mfvc`, respectively. After an isolated
  `mtvc` to CC, a VFPU branch reads the old value after zero to two intervening words and the new one after
  six. Gaps of three to five stop. Adding or subtracting a zero and a denormal preserves the tiny result
  even with FS set. See the pspautotests replays in `tools/test_codegen_pairs.py`.
- **Issue #326:** `tools/vfpu_fuzz_gen.py --synthetic --aliases` feeds the direct forms and their register
  overlaps to the differential fuzzer. The public profile-zero PRX at `--base=8800000` emits 140,567 words,
  including no VFPU words. Its two stubs are outside the VFPU. The second-title route remains unverified.
  With prefixes, `vcmp` updates only lanes supplied by both operands and leaves CC alone if none qualify.
  When the destination of `vtfm`, `vmmul`, `vmscl` or `vmmov` lies over an operand, a PSP writes one part of it before
  it reads the next, and so do both lanes. `vtfm` writes from the last lane down, `vmmul` the last lane of every column
  before the next lane, and `vmscl` and `vmmov` one column at a time from the last. A PSP recorded this at every width
  without a prefix (issue #40; `vmmov.q` in `PSP-VFPU-PREFIX-004`) and for the `.q` forms and `vmmov.t` under prefixes
  (`PSP-VFPU-PREFIX-004`, which also has `vrcp.q` and `vdiv.q`, last lane first). By extension the same order holds for
  `vhtfm`, for the other widths under a prefix, for `vmmul`, `vmscl` and `vmmov` into a transposed matrix, and for the
  other functions whose prefix reaches the last lane alone. `vcrs.t` reads both operands before it writes (issue #40).
- **Issue #5640:** a taken backward transfer in the interpreter is a yield point, after its delay slot, as a loop edge of generated code is; it adds no instruction form and names no resume point.
- **PR #126:** a `jr`/`jalr` target is latched at transfer, before link writes and the delay slot.
- **PR #127:** `dispatch_call` carries `target` and `resume_pc`; CALL and TAIL differ; live `$ra` is not a resume descriptor.
- **PR #128:** cosimulation compares AOT/interpreter state, CALL/TAIL cells included; its negative corpus fails closed; a build-only mutant is not a valid semantic kill.
- **Issue #3974:** a runtime-placed module's bodies name their image through one variable, `*code->base`. Once a module
  has had two images, that variable belongs to the running guest thread. Whatever calls such a body by address, or
  through a pointer it looked up, enters the image first (`sr_module_enter`, then `sr_module_leave`), and the thread
  switch swaps the variable (`sr_aot_return_boundary_stack_swap`).
- **Issue #2172:** resume at a PC is native re-entry and opt-in (`codegen.py --state-resume`; default output stays
  byte-identical; [contract](#resume-at-a-pc-direct-save-states)): a parked thread is a frame
  list (body entry, resume point and kind, entry `$sp`) read from its return-boundary records, never from live
  `$ra` or host frames; anything not exactly describable or resumable is refused by name, and it does not extend
  the interpreter floor.
- Nested interpreted calls outside that floor are unproven; broader claims need a new contract and test.
- `src/rt/recomp.h` is a load-bearing ABI: `$ra` is `r[31]`; `CpuState` is versioned by `SR_CPUSTATE_ABI_VERSION`.
- Chunk count is dynamic; `FUNCS_PER_CHUNK` is not a fixed ABI.
- LLE CPU and import seam are opt-in (`--lle-cpu`, `--lle-import-seam`; the seam implies `--lle-cpu`); default
  output stays byte-identical.
- An unmeasured cell normally stops by name. A limited second tier may use a public PPSSPP or JPCSP implementation
  for a known, named cell whose exact behavior it supports, unless the issue prohibits emulator-derived work:
  record the repository, exact upstream revision and symbol; classify adapted code `derived-translated`; label it
  in code `PPSSPP-derived, not PSP-measured` or `JPCSP-derived, not PSP-measured`; add a production-path
  regression; log first use once per run. A PSP measurement for the same scope supersedes it, and it proves
  neither PSP behavior nor independence. It never fills an unknown NID or unowned dispatch, enables save-data and
  flash writes whose behavior is unmeasured, or supplies behavior with no public reference; those stay named
  fail-closed boundaries, and [AGENTS.md section 3](../AGENTS.md#3-human-only-hard-stops) still forbids device writes.
- HLE 32-bit integer and pointer argument slots 1-4 are `A0`-`A3`, 5-8 `t0`-`t3` (`stack_arg`), 9+ the stack
  from `$sp`; a 64-bit argument takes an aligned register pair (`sceIoLseek`: `$a2`/`$a3`, whence in `$t0`), and
  float arguments arrive in `$f12` onward. Never read past the public signature.

## Runtime Execution Model

### Dispatch

Generated functions use the shared `CpuState`, direct translated calls where emitted, and runtime
dispatch support for computed/dynamic transfers. When tracing is enabled, maintained boundaries
can be compared with reference/oracle traces.

A guest CALL (`jal`, `jalr rd`, or since #968 a linking branch `bal`/`bltzal`/`bgezal` to a
callable target) is a nested native call: the callee's frame lives on the guest thread's host fiber
until its `jr $ra` returns, so host stack use follows guest call depth. A linking branch whose
target is its own link (`bal .+8`, which reads the PC) or a frame-releasing continuation is a jump
that also writes `$ra`, not a call; the analyzer, the frame walk and codegen share that one rule.
Such a jump to a continuation that is always taken (`bal`, which is `bgezal $zero`, or `bgezall
$zero`) has no fall-through either (#3585): the words after its delay slot are the data its target
reads through `$ra`, not code. A plain `bal` also takes this path when its link holds a fixed
reserved word and a short, straight-line integer veneer proves a computed continuation at a
fixed offset from the link (#3625). The link word must be readable in the executable ranges
and rejected by `analyze.reserved_encoding`, the same narrow judgment used for non-code
withdrawal. An ordinary return link can survive in another register or through untracked
arithmetic, so a fixed computed destination alone does not justify this additional proof.
`entry_frame_balance.linked_branch_continuation` follows the link through the branch's delay
slot and the veneer, latching the `jr` target before its slot. It admits no stack write, memory
operation or other control transfer. It scans at most sixteen veneer instructions, including
the terminal `jr`, and checks the `jr` delay slot separately. Load-dependent
relocations and variable-import patch sites cannot supply fixed words for this proof, including
the reserved word at the link.
The raw `ProgramImage` view does not use this additional proof because its patch-site metadata is incomplete.
The analyzer gives the proven continuation an entry; the veneer and its computed transfer still execute normally.
The proof does not cover a continuation at the ordinary link. It also refuses a veneer whose
tracked `$ra` after the `jr` delay slot still names that link once bits 1:0 are cleared, because
the veneer can call a function that returns there. A target without either proof is called,
so `PC+8` stays code and a word there that does not decode is still refused by name
(`entry_frame_balance.linked_branch_is_jump`).
A pseudo-direct `jal .+8` also reads the PC (#2574). It writes `$ra = PC+8` before executing its
delay slot, then continues at the link without starting a nested host call. The analyzer keeps
the next word executable and keeps any independently established entry there. An independently
owned continuation uses the existing TAIL handoff. For a runtime-placed module's unrelocated
JAL, generated code compares the actual target latched before the delay slot with the runtime
link. Placement can make a link-space external call target equal that link.
When a native return boundary sees a return to an executed PC read's link instead of its
expected continuation, it stops at `AOT_RETURN_TARGET_MISMATCH`. A call without a resume PC
remembers the link for this check alone. Neither the link nor live `$ra` supplies a resume PC.
With both entries interpreted in #6332, the checked call returns 11. The unchecked jump
reaches the host sentinel and stops at `target-not-executable`. #6332 remains open.
The dispatcher's host-stack preflight stops a dispatched transfer at a named
`host-fiber-stack-exhausted` boundary before the fiber is exhausted. A direct `jal` to a known
body does not pass through the dispatcher, so every generated body that makes such a call opens
with `SR_HOST_STACK_CHECK` (#855): one test of its frame address against
`sr_host_stack_window`, the cached range of the running fiber's stack that still leaves the
dispatcher's reserve. A frame outside the window asks the runtime, which takes the dispatcher's
own measurement and either stops at the same named boundary with the same report or refills the
window for the running stack. Every native recursion of generated code passes through a direct
call or the dispatcher, so leaves and dispatch-only bodies carry no check. The window spans one
stack, so after a fiber switch the first checked entry refills it, and the scheduler clears it
when it creates a guest stack that may reuse a released range. Behind the check, each POSIX
coroutine stack has a `PROT_NONE` guard band below it, as Windows fiber stacks have a guard page,
so an overrun that escapes the check faults instead of writing into the next guest thread's
stack.

A guest module's import stubs come from its own import table, not from a section's name: one retail toolchain gives
each imported library a stub section of its own (`.sceStub.text.<library>`, #6071). Every stub whose two words the
module's file holds gets its import body, whether the module is runtime-placed or at a fixed address
(`import_stub_placement` in `tools/analyze.py`). The interpreter may run a stub's words only where the module's
sections and segment flags make them executable. Codegen names each stub that gets no body
(`IMPORT_STUB_WITHOUT_BODY`), the executable's included. It also names every other function of the
executable that the analysis found but owns no code for (`ENTRY_WITHOUT_BODY`): that is a translator bug.

A `jr` or `jalr` latches its target register at the transfer, before its link write and delay
slot (PR #126), with bits 1:0 cleared: the PSP runs a jump to an aligned address + 1, + 2 or + 3
from the aligned word and links next+0 (pspautotests e37443a6 `tests/cpu/jump/unaligned.expected`,
recorded on a PSP). The null code pointer check, the dispatch and the return-boundary comparison
judge that aligned address, in generated code and in the interpreter alike, so a target that is
still unowned or null once cleared stops by that name. A dispatch entered at a misaligned address
by any other route stays the named `misaligned-control-target` stop.

A guest TAIL transfer (`j`, `jr` on a register other than `$ra`, `jalr $zero`, a non-calling
branch out of the body, or a fall-through into another entry or off the build's code) does not nest
(#855). The body records the transfer in one runtime slot (`sr_tail_record`) and returns, and
whoever invoked that body drains it:

- the generated CALL site (`SR_TAIL_DRAIN`);
- the dispatcher, right after the body returns (`dispatch_call_aot`);
- `sr_call_body`, for runtime direct calls;
- the stack-census and title profile wrappers, for the bodies they wrap.

In the default CPU lane, the specified execution contract for a raw syscall in a non-`$ra`
`jr` delay slot (#3790) latches and checks the register target, runs the syscall once, then
records the TAIL. The latched target survives a syscall that changes its register.
[Synthetic C and LLVM execution tests](../tools/test_codegen_control_effects.py) cover this
ordering and preservation of the live stack; this is specified behavior, not PSP-measured
evidence. The LLE lane keeps its existing delay-slot exception path.

Each drained body may record the next transfer, so a loop of tail transfers runs in constant host
stack. A transfer to a computed target is one dispatch (`dispatch_tail_step`). That dispatch runs
the direct transfers that follow it and handles the exception and ERET flow they raise. It hands
only the next computed transfer back to the enclosing drain. One computed transfer is a return,
not a dispatch: a jump onto the resume PC of a live linked call, with `$sp` exactly that call's
entry `$sp`, as a swapcontext-style switch ends with `jr $a1`. It ends the drain as that call's
return (`sr_aot_return_boundary_capture_tail_return`), and the call site's end check unwinds the
frames in between. Only the innermost live call with that resume PC counts, and never past a
dispatch-owned call or a callback or interrupt floor. A `jr $ra` onto a linked call's own resume PC
is that call's return at any `$sp`, because a callee may switch stacks. The interpreter applies both
rules to its own call before it fetches the next instruction. It compares the target with the resume
PC the call site named, never with the live `$ra`. When it reached that same call site and made the
call inline, a `jr $ra` on another `$sp` ends the inner call first (#3730). A linked call the interpreter makes from a
TAIL step, or from a run a checked generated site began, is a checked call too, so such a return
can unwind through it. A `jr $ra` into the middle of a live frame (a longjmp, or a C++ throw that
lands in a landing pad) runs the rest of that frame as the continuation of the call the frame is
in, `sr_aot_return_boundary_run_live_frame`. That call's record stays on the boundary stack
meanwhile, so a landing pad that runs a destructor and calls `_Unwind_Resume` can return into a
frame further out (#4301). When the continuation ends, the call's end check looks at the record
again; a second landing in the same frame is another turn of that loop, so a guest that throws
and catches in a loop uses no more host stack.
The handler scope records the interrupted `$sp` and the thread's stack top (#6254).
Native return checks and interpreted `jr $ra` reject the tested returns into that range,
including nested handlers and a `$sp` that the handler made from other registers. A matching
inline return can stay in the handler. The interpreter keeps inline links on the fiber for
module unload checks. A jump or branch to the newest call's link from its recorded stack ends
that call even if the delay slot changes `$sp`.
The exception to the loop is an
`_Unwind_Resume` that runs in the
interpreter: the catching frame's rest then runs inside the call it left, about 2.5 KB of host stack
for each throw, and a loop of many thousands ends as `host-fiber-stack-exhausted`. A move of a loaded word into `$sp` (`lw a1, ...; move sp, a1`) is a load
of `$sp`, in generated code and in the interpreter alike. A link write replaces any loaded word
in its destination register before the delay slot can read it. Where only some ways to such a move
loaded the word, generated code keeps a mark of the loaded registers while the body runs, as the
interpreter does, and the move is a load only when the way taken loaded it (#5961).

With guest coroutines (#4937), a longjmp finds the smallest call entry `$sp` above the restored
`$sp`, taking the innermost tie. A yield that leaves a body entered by `jalr` on another stack
keeps its linked calls on the thread. Only the innermost saved PC and `$sp` together resume it.
The interpreter runs each continuation in turn until the body returns or yields again. Reusing
the stack top retires its old calls before the next lookup. A direct state refuses a thread
with a `suspended-stack`.

A callable body's entry-SP restore travels with its transfer, and each drain applies the first
one recorded in its chain: the value the nested returns used to leave. A computed target still
runs at the live SP. An interpreted body entered by a computed step leaves the same way
(`sr_guest_interp_run_tail_step`): its handoff to native code is a recorded transfer, with the
entry-SP restore a native body entered there would record, so both tiers give the chain the same
restore (#1935). A body whose `$sp` load left its frame, a context switch or a longjmp, may have
moved the guest out of frames entered before it: its record releases them (`SR_TAIL_RELEASES`),
bounded by the `$sp` it loaded. A load below where `$sp` was, and below the body's entry `$sp`,
leaves every frame. A load at or above that entry `$sp` leaves only the frames whose restore is at
or below where it landed, so an
alloca free in a piece keeps the restore of the body that handed it the frame. An
`addiu $sp, reg, -n` from a loaded word that points into the frame, or above it, moves down on the
body's own stack and leaves nothing: a constant does not reach from one stack to another. A write of `$sp`
from two other registers gets the same verdict as a load. A write that moves `$sp` by a
register, `addu sp, sp, reg` or `add`, leaves the frame only when it lands at or above the
body's entry `$sp`, as GCC's `eh_return` epilogue `addu sp, sp, v1` does (#3576), and its
bound is where it landed; a move down is an alloca by a negative size and keeps the restore.
An alloca's `subu sp, sp, v0` is not checked: it is an ordinary frame adjustment and keeps the
restore. A `subu sp, sp, reg` whose register the frame walk knows to hold the same negative
value on every path, set by `addiu`, `lui` and `ori` or a move, moves `$sp` up as that `addu`
does, so it is a write of `$sp` from two registers and checked as one; for a move up that verdict
is the `addu`'s. Under the census it keeps the run-time verdict as that `addu` does, so a partial
alloca free written that way keeps the restore (#3858). The walk finds those values in a pass of
its own before it decides any write of `$sp`, so a subu where a path that gives its register
another value joins one that gives it a negative one is an alloca, whichever path it walks
first; a subu that is a delay slot and a branch target is decided by both ways in (review
of #3873). The walk forgets a value at a call and does not follow one through memory, so a subu of
a value it cannot see stays an alloca. The interpreter uses the live operands for a register
adjustment by `add`, `addu`, `sub`, or `subu`. When the adjustment reaches the entry `$sp` or
higher, it bounds the release by the resulting `$sp`; a `sub` or `subu` counts only when it moved
`$sp` up. So for a `subu` of a negative value the frame walk cannot see, the tiers differ: the
interpreter follows the stack the guest moved to, and generated code restores the entry `$sp`. Once
a restore is void, the first restore recorded after the release is the chain's. A body that leaves
that way by returning tells the drain that ran it (`sr_tail_note_exit`), and so does a computed step's chain, for the enclosing drain and for an
interpreted caller's continuation.

**Coming back to a frame (#5961, #5992).** A body that left its frame for another stack, below it or
above, is back when it sets `$sp` again, by a load, a move or a sum of other registers, and that
move starts in, lands in or crosses the part of the frame it kept: from where `$sp` was when it left
up to its entry `$sp`. It then owes its restore as if it had never left. Its frame was live all
along, so no other stack holds those addresses, and one move may bring it back and lower or raise
`$sp` (`addiu $sp, s1, -0x20`, or `addu $sp, s1, t0`, which starts from the operand nearer to where
it lands). Generated code and the interpreter call the same function for it, `sr_sp_set_away` in
`src/rt/recomp.h`. It also says where a body that is still away stands: at or above its entry `$sp`
its release reaches the restores at or below `$sp`, and on a stack below it reaches every one. A
copy of `$sp` taken away from the frame (`move s2, sp`, `addiu s2, sp, imm`) counts as a loaded
word, so a move of it into `$sp` after the return leaves the frame again. A body that went above its
entry `$sp` and has pushed its way back below it is on its own stack, and its copies are ordinary
registers (`sr_sp_may_be_away`). Generated code asks only at a write from which the body can still
hand on by a TAIL transfer: a return leaves `$sp` as the guest set it, whether the body came back or
not.

When a jump cuts a switch into pieces (#6201), the linked call keeps the bottom of the frame that
the guest left. Every instruction but a jump whose destination register is `$sp` can start a switch,
whatever it computes and whatever it reads: `ins $sp, $a1, 0, 32`, `wsbw $sp, $a1` and `lw $sp, 16($sp)`
too. Where `$sp` was and where it landed then decide. Only these adjustments of a frame, by name, start none:

- `addiu` and `addi` of `$sp`, `addu` and `add` with `$sp`, `subu` and `sub` from `$sp`;
- the aligning forms: `and` with `$sp`, a shift of `$sp` by a constant (not a rotation), and an `ins` of
  `$zero` into at most the 16 lowest bits.

`sr_replaces_sp` in `src/rt/recomp.h` is this rule for the interpreter and `_replaces_sp` in
`tools/codegen.py` for generated code. A test holds both to answers worked out by hand. A switch that one of
these adjustments makes is not followed: a cut frame that arithmetic alone raises above the call's `$sp`
(`addiu $sp, $sp, 512`) can still end at the wrong `$sp`. Bodies that the opt-in LLVM backend lowers note no
switch at all.

In the synthetic split-switch tests both tiers preserve the guest's return `$sp`. A piece that owes a
restore may have made an alloca. A later replacement of `$sp`, or arithmetic that brings it back into the
saved frame, distinguishes the tested switches.
Generated code notes the return before restoring the body's entry `$sp` unless the body
provably returns at its entry `$sp`. Each switch records its own frame bottom. A direct
save that encounters an outstanding or split switch refuses it as `tail-chain-live`.
The frame list cannot represent the saved range.

A longjmp to an outer frame ends the frame instead, and the outer function's next frames take its
addresses, so there such a write can read as a return to a frame that is gone. That changes no
result. The outer function returns past this body's call, and that return gives its caller the
`$sp` of the call it ends (`sr_aot_return_boundary_end`), whatever this body owes; and if the outer
function makes the same call again, its callee owes the same `$sp`.

Where nothing in the code tells two cases apart, the rule keeps the plainer reading. Both tiers then
end at the same wrong `$sp` for:

- a copy of `$sp` that points below where the body left (`addiu s3, sp, -0x300`) and is moved into
  `$sp` later: it may as well be a stack of its own in the free space there, so it is no way back;
- a translated piece that frees a frame which the body that switched for good left on the new stack:
  it ends at the `$sp` it was entered at, as any callable body does (the `spleak` cell);
- a translated piece that was entered on another stack, goes back to the first one and then leaves
  for good to the same other stack, a little below where it was entered: that reads as a frame of
  its own, and it ends at the `$sp` it was entered at.

A switch for good that the body makes without a load looks like a frame adjustment, and there the
tiers can also differ: one gives the entry `$sp` back where the other stays on the new stack. That
is a switch through a register the body did not load (an argument), which reads as an alloca through
a register or its free, and a switch by a sum of two registers with an alloca after it through a
third (`subu a3, sp, t0`, `move sp, a3`), which the frame walk reads as the end of the body's own
adjustment (#3576).

**Leaving for code the body also holds (#5991).** A branch into another entry carries a body into
that entry's code, so a body can hold the word where both ways of an `if` join although that word
is an entry. A `j` to it, or a call or a straight line that runs on into it, still leaves by a TAIL
transfer. The frame walk takes each such edge as an exit (`_BodyEdges` in `tools/codegen.py`), so
its record carries the same verdict as any other TAIL's.

The slot is never live across a yield, syscall, dispatch entry or unwind; each of those refuses a
live transfer with a named `TAIL_TRANSFER_FAULT`.

**What a body owns.** A body owns exactly the words its entry can run. `j`, `jr`, `jalr $zero`,
a statically taken non-linking branch (`beq`/`beql` with equal registers, `blez`/`blezl $zero`,
or `bgez`/`bgezl $zero`; #3629) and a `bal` that is a jump, not a call (#3585),
end a straight line after their delay slot, so the words after
it belong to the body only when another edge reaches them (#1730). Walking on past `b` used to copy the next function into every body that
reached it: on one compilation disc a module of about 100,000 instructions became 2 GB of C. A
branch may also land on the delay slot of such a transfer; on that path the slot is an ordinary
instruction, so the body owns the word after it too, whichever the walk meets first. The emitter
refuses a body whose slot label has no owned successor. `cosim-selftest` covers both (`bjoin`,
`bslot`, `jslot`, `bself`). A labelled delay slot of a transfer that can fall through is
translated twice, inline at the transfer and under its label, and the transfer's fall-through
jumps over the labelled copy. The body's own entry counts as such a label when it lies above the
body's lowest address (#3163): a body entered at the delay slot of a branch or call it loops back
to runs that word once as its entry and then only as the slot (`eslot`, `eslot_likely`,
`eslot_call`).

A straight line may also run off the end of the code the build owns: past a plain word, a call that
returns, or a branch not taken. The body then ends with a TAIL to the next word, as a `j` to it
does, never with a return to its caller or in its own next block. So the line runs on where the
build owns code there. Where it owns none (a data section, the end of the segment, or the padding
before either), the line stops by name: with `incomplete-executable-span`, or with
`target-not-executable` inside the image of a runtime-placed module and where the next word does
not touch the build's code, as after a likely branch not taken that ends the section. Translated
and interpreted code stop alike, but for two shapes. A delay slot in the data behind the section
runs in translated code, and the interpreter stops at it. Padding of `break` or erased words that
ends the section is stepped over in translated code, and the interpreter stops at its first word
with `unsupported-interpreter-form`. The words after the section are no part of the body, unless a
branch of the body goes there: whatever they hold, they cannot make it untranslatable.

The word after the last return can start a body of padding. Where a line, a direct transfer or a
code pointer reaches it, that body leaves by the same TAIL as any other (#6200). A `jr` or `jalr`
through a pointer to the final `nop` words thus stops at the same address as in the interpreter.
Padding found only because it follows a return keeps its old output. A computed jump to an
address without a body still goes through runtime dispatch.

**Entry splitting.** A body owns the code it reaches from its entry. Straight-line fall-through and
`j` into another entry already leave through TAIL transfers, but a conditional branch, taken or not
taken, used to carry the body into the other entry's code and translate a copy of it. In a large
branch-connected region every entry then holds a copy of the whole region (one title: 6,539
entries in a region of 1.33 million instructions). A body whose walk exceeds
`CodegenOptions.region_split_threshold` instructions (`tools/codegen.py`, `--region-split-threshold=N|off`)
instead stops at every other entry. A conditional branch into one records a TAIL transfer to that
entry's own body after the delay slot (annulled on the not-taken path of a branch-likely), and a
not-taken successor that is one is a continuation, exactly as straight-line fall-through is. A
branch back to the body's own start stays a loop edge. Every reader of a body's ownership (the
emitter, the stale-code records, the LLVM backend's lowering plan) gets the same split answer, and
the LLVM backend lowers a crossing as the same TAIL transfer. Bodies within the threshold are
byte-identical to the unsplit output. `mingw32-make cosim-selftest-split` runs the cosimulation
with every body split (`xing_*` cells), and the split-generator mutants show it catches a crossing
that drops or misplaces its delay slot, ignores its condition or loses its fall-through. A branch
may land on the delay slot of a call, or of a split body's conditional branch, whose next word is
another entry: on that path the slot is an ordinary instruction and the body takes the same
continuation into that entry after it (#3128; `cslot_call` in both lanes, `cslot_branch` when split).

Some paths still nest:

- Interpreter-to-AOT handoffs go through `dispatch()` and add one dispatch per crossing.
- Stack-census builds keep one nested drain per transfer, because each census wrapper drains its
  own body.
- Per-function profile time for a computed target still includes its direct successors, but no
  longer the work after the next computed transfer.

### Resume at a PC (direct save states)

A direct save state (#2172) has to continue a guest thread from data. The thread's registers are
data (`CpuState`), but a parked thread also sits inside host frames: one generated C function per
guest call it is in, and under them the dispatcher. Those frames cannot be saved. This section is
the contract for rebuilding them. It is separate from the interpreter floor above and does not
extend it.

**Native re-entry, not interpretation.** A restored thread goes back into the same generated
bodies, at the statement where each one stopped, and from there runs the code an uninterrupted
run runs. Running the restored frames on the interpreter floor instead was rejected, because the
two tiers differ in state a save state and a replay checkpoint both hold:

- `CpuState.pc`: generated code writes it at a yield and a few other sites, the interpreter per
  instruction, and a checkpoint hashes the whole `CpuState` (`nk_ckpt_add_cpu`).
- yield points: every `SR_YIELD` counts down the slice and, under `SR_DETERMINISTIC_CLOCK=1`, each
  `sr_yield` charges guest time. Where they sit (a body's entry, a taken backward branch, the
  dispatcher) is decided by `tools/codegen.py`; the interpreter's are its taken backward transfers
  (#5640), a returning `jr $ra` among them, and it has none at a function's entry.
- `$sp` at a return: a callable body ends with `s->r[29] = _sp_entry`, where an interpreted
  `jr $ra` leaves `$sp` as the instructions set it (the `spleak` cell).
- coverage: the interpreter decodes only the forms a cosimulation cell executes. This one decides
  alone: a restored frame with any other instruction stops.
- the way back: the interpreter hands over to generated code only at a body's entry, so a restored
  frame stays interpreted until it returns, and a thread's main loop never does.

Copying host stacks was rejected too, for a state file and for in-process rewind alike. A file
cannot hold them: they are absolute host addresses, so a copy can be neither checked nor loaded
into another process. In one process the addresses stay valid, but the copy still cannot be
checked, and it holds pointers into runtime state that a rewind would have to put back in place.

**When a thread is parked.** A state-resumable body names the point it continues at before it
enters `sr_yield`. That does not park it. `sr_yield` then advances guest time, latches and
services interrupts and callbacks, and only afterwards decides whether to switch; most often it
returns without switching. A thread is parked once `sr_yield`'s own switch has switched it out.
The scheduler marks the thread at exactly that switch, until it runs again, so a capture
describes threads from the scheduler's side, `sched_resume_describe`, and the running fiber is
never described, not even inside its yield: a frame list taken there would skip the rest of the
yield. After that switch `sr_yield` does nothing more, so the point's label is the whole
continuation.

**What a thread is, as data.** A frame list, outermost frame first (`SrResumeFrame` in
`src/rt/recomp.h`). Each frame names:

| Field | Meaning |
| --- | --- |
| `body` | The entry address of the generated body the frame runs in. One guest PC can sit in several bodies, so the PC alone does not name it. |
| `pc`, `kind` | The resume point. `SR_RESUME_POINT_CALL`: the frame is inside a direct call and continues at the call's return PC once the frame above returns. `SR_RESUME_POINT_YIELD`: the body is parked at a loop edge's yield and continues at the edge's target. `SR_RESUME_POINT_ENTRY`: it is parked at its entry yield and runs from its first instruction. `SR_RESUME_POINT_IMPORT`: the frame is an import's stub, the thread waits inside the import, and `pc` is the import's NID. One PC can be two points with two continuations (a loop head that is also a call's return PC), so the kind is part of the key. |
| `sp` | The body's entry `$sp`, its `_sp_entry`: the one C local a callable body keeps across statements. |

Every frame but the innermost is a call point; the innermost is a parked point or an import point.
The live `$ra` is not part of it, as at a `dispatch_call`.

**A thread inside an import.** Most threads of a real program are switched out in a blocking import,
under `sr_syscall` and a handler. Those frames are not rebuilt; what is left of them is data, in one of
three forms (`TCB.park_wait`, `SrParkWait` in `src/rt/state_direct.h`):

- the scheduler has the answer: the handler's last act is a wait whose result it keeps for the thread
  (the two display waits, `sceKernelDelayThread`, `sceKernelSleepThread`);
- the handler has the answer: its last act is to let a stronger thread run (`sched_preempt_answer`);
- the handler still has work: it wrote what its locals hold beside the thread's registers with
  `sched_park_next_block`, and its code from after the block on is a function that a restored thread
  enters too (`hle_sema_wait_restored`, `hle_delay_cb_restored`, `hle_thread_end_wait_restored`,
  `hle_event_flag_wait_restored`, `hle_msg_pipe_restored`, `hle_sound_wait_restored`, `hle_fpl_wait_restored`,
  `hle_vpl_wait_restored`, `hle_volatile_wait_restored`, `hle_io_read_restored`, `hle_umd_wait_restored`,
  `hle_atrac_decode_restored`, `hle_mbx_wait_restored`, `hle_mutex_wait_restored`, `hle_lwmutex_wait_restored`).

`k_import_waits` in `src/rt/state_direct.c` lists the imports of the first and third form; the second is
open to every held import. A thread in any other wait is refused by name. The innermost call record must have entered the import's own
stub, which is checked by its first guest word, `jr $ra`: finishing the import then finishes the
body. No generated code is entered or changed for this point. After the resumed call point, the
runtime finishes the import as `sr_syscall` would have (`sr_hle_import_finish_restored`) and the
call's own tail runs. A wait added to that list needs its handler read to the end: every local it uses
after the block has to be in the thread's registers, in guest memory or in the parked words.

A frame list means something only to the generated code that wrote it: it names bodies and
points in them, and another build has other bodies. `sr_resume_validate` checks structure, not
origin, so the binding is the state file's. An `nkstate` file names the executable it was written by
and refuses another build as `executable-identity` before any loader runs. A direct state fills that
field with the digest of the running executable, which contains the generated code. The frame lists
travel only in that file, in its `FRMS` segment (`nkstate_frames_save`, `nkstate_frames_load`),
whose version (`NKSTATE_FRAMES_VERSION`) changes with what a frame holds. `nkstate-selftest` loads
a state with that segment under its own identity and requires `executable-identity` under another,
with the frames loader not reached.

What a describable thread implies about the per-thread state the scheduler keeps outside its
registers: it is in no import (`hle_depth` 0, no import active), which `sched_resume_describe`
checks; it runs generated code; and interrupts and thread dispatch are enabled, or `sr_yield`
would not have switched, unless a stop was requested, when `sr_yield` switches with dispatch
suspended. Its outermost frame is a thread's own entry (`coro_body`): a callback or
interrupt entry opens a scope and is refused. Whoever resumes the thread therefore owes what
`coro_body` does after `dispatch_from_host` returns.

**Resume points exist only where codegen writes them.** `codegen.py --state-resume` is opt-in and
the default output is byte-identical. It is not a default build: it costs a test of
`sr_resume_request` per body entry, four more stores per call, a `switch` per body, and a
second entry into every loop that contains a call, and
builds with promoted registers, the LLVM backend or the LLE CPU have no direct states at all.
What only such a build needs at run time waits behind `sr_resume_build`, so any other pays one untaken branch.

Measured on 2026-12-26 with a package's levels (generated code `-O1`, runtime `-O2`; GCC, Linux x86-64, a
shared machine, medians of 5 runs of synthetic loops), against the same program without the switch:

| Guest code | Without | With |
| --- | --- | --- |
| A loop of 16 arithmetic instructions, no call | 6.5 ns a pass | the same |
| A function of about 30 instructions that calls two small ones | 46 ns | 51 ns (+11%) |
| A direct call of a 4-instruction function | 10.5 ns | 12.7 ns (+21%) |
| The same through a function pointer | 33 ns | 37 ns (+14%) |
| The same through a tail call | 19 ns | 23 ns (+22%) |

The direct-state gate's guest (1571 points in 50 bodies, much of it calls) grows from 1.25 to 1.59 MB of C (+27%) and from
302 to 498 KB of machine code (+65%, about 125 bytes a point); its largest unit compiles in 5.0 instead of 2.8
seconds. Not measured on a title.
With it, `state_resume_pass` rewrites four statement shapes of a callable body and nothing else:

- the body's first statement becomes `SR_STATE_RESUME_TEST`, which sends a resume to the body's
  `switch` before the host-stack check and the entry yield, so entering a body to resume it counts
  no yield point; the entry yield becomes `SR_STATE_ENTRY`, which names the entry point;
- a loop edge's `SR_YIELD(...); goto L_<target>;` becomes `SR_YIELD_PARK`, which counts and sets
  `s->pc` exactly as `SR_YIELD` does and, around `sr_yield`, records the body, the target and the
  body's entry `$sp` on the call record the body runs under;
- a direct call's boundary is begun with `sr_aot_return_boundary_begin_at`, which also records the
  callee, the calling body and its entry `$sp`, and the call gets a label between the callee and
  the call's own tail drain and end check;
- a call through the dispatcher (`jalr`, or a target with no body in this image) becomes
  `dispatch_call_checked_at`, which records the calling body and its entry `$sp`. The dispatcher
  adds the callee when it enters a translated body as the call's first code, and takes it back when
  that body has returned. The call's point runs `dispatch_call_resumed`: the callee from its point,
  then the rest of that dispatch and the end check.

A point's label is entered with only the entry `$sp` restored, so no other C local may be
live there and what follows has to be straight-line code. The pass reads the body's block
structure before it writes anything (`_StateResumeScan`). A call gets a point only when its line
closes every block it sits in and none of them belongs to a loop or a `switch`, so an
enhancement site that reads a local of its own after the call keeps its text; a loop edge gets
one only when its target label is at function scope. A body in which the scan finds any other
function-scope local, or which it cannot read with certainty (a line comment, a preprocessor
line, a statement that may be a declaration it cannot name), is left as it is.

The body ends with one `switch` over `SR_RESUME_KEY(kind, pc)`: a call point runs
`sr_resume_inner` (the frame above) and jumps to the call's label, so the drain and the end check
run after a resumed callee exactly as after a called one; a parked point jumps to its label. That
switch is the only list of a body's points. A body with guest-owned `$sp` exits, a live-frame
resume entry (`r_<addr>`), and any statement of another shape have
no point. A runtime-placed module's addresses are its base plus a link address, so its cases name
link addresses and its `switch` takes the base off first; a generated `SrModuleResume` record lists
which of its functions have points, and they answer only while the module is bound
(`sr_module_code_resumable`, `src/rt/guest_interp.c`). `--state-resume` refuses `--stack-census`, `--promote-registers` and `--backend=llvm`,
each of which keeps state a point does not restore, and `--lle-cpu` and `--lle-import-seam`,
under which every direct call is followed by a flow check and would get no point.

**Where the points are written.** Today a pass over the emitted lines writes them. That is the
form this contract was proved in, not the form it keeps. The pass has to read back C it did not
write, and there are things it cannot do at all: flush a promoted register at a point, reach an
LLVM body, or give a call a point when the emitter put a flow check after it. The emitters know
each of these by construction. The points therefore move into the emitters, for the entry, the
loop edge and the direct call and in both backends, before any new park shape is added to generated
code (#2172). An import point is no such shape: codegen writes nothing for it.
The frame list, the refusals and the test below do not change with that move.

**Describing a thread** (`sched_resume_describe`, then `sr_resume_describe`) reads the
switched-out thread's return-boundary records, which follow its fiber, and refuses unless the
frame list is exact. No refusal is a guess in either direction:

| Refusal | The thread is not described because |
| --- | --- |
| `no-frames` | it is not inside a host entry, or the interpreter runs the thread's first code, which has no call record yet |
| `callback-or-interrupt-live` | a callback or interrupt scope is open on its fiber: a nested host-to-guest entry is on its stack, above its call records or, when its own code has begun none yet, in their place |
| `tail-chain-live` | a tail drain is running a body no call record describes: a chain below a call of the interpreter or the runtime. The line names the body. A body a tail transfer reached, direct or computed (`jr` to a register that holds no return address), under a call of a state-resumable body or the host entry's own, is described: the call's record then names that body, its entry `$sp` and what the chain owes, and a resumed thread enters the drain in the middle of it (`sr_tail_drain_resumed`). A computed one runs in a dispatch of its own that drains the direct transfers behind it, so the record names two chains |
| `foreign-cpu-state` | a call record belongs to another `CpuState`. Under the scheduler every thread's records name the one shared `CpuState`, so this separates threads only where each has its own, as in the cosimulation harness |
| `root-not-host-entry` | its outermost call is not a host entry's first dispatch of a body: it does not return to `SR_HOST_RETURN_PC`, or the interpreter ran first and handed the frame on, or the call was dispatched again for exception or ERET flow its code raised. In the last two the host frames below still hold what the call owes |
| `return-in-flight` | a call record holds a captured return target or an unwind |
| `frame-not-described` | a live call above the outermost was not begun by a call site of a state-resumable body, or the dispatcher has entered no translated body for it: it is still choosing, or the callee is interpreted, and then the line names it. A thread can be switched out there at an import and, since #5640, at a loop's edge: the interpreter's own frame is on the host stack, and nothing describes it. Also a call from the interpreter, a runtime call (an export of another module), or a body with no points |
| `frame-chain` | a call's calling body is not the body the call below entered: a tail transfer changed the body |
| `frame-sp` | a body's entry `$sp` is not the `$sp` of the call that entered it |
| `not-parked` | the thread is running (the fiber that asks, or one inside its own `sr_yield`), or was switched out inside a call and not by `sr_yield`'s own switch, or is inside an import, or its innermost body named no resume point |
| `too-many-frames` | the list does not fit |

**Resuming** (`dispatch_resume_from_host`) is `dispatch_from_host` for a restored thread. It first
validates (`sr_resume_validate`), and a refusal comes before any guest or runtime state changes:
`bad-frames`, `resume-point-kind` (a call point innermost, or a parked point below a frame),
`body-not-registered`, `body-stale`, `body-not-resumable` (the function registered for the address
has no points; it is not called), `no-resume-point` (the body is asked; its switch has no such
key), `frame-chain` (a call point's callee is not the body of the frame above) and `resume-busy`
(the fiber already holds a call record or a transfer). Asking a body runs its first statement and
its `switch` only, so validation may be called from any host context. `body-stale` is a refusal
at load only: describing a thread does not look at staleness, so a state can be written that the
same build then refuses, where the uninterrupted run would have gone on in its native frame. Then it rebuilds the call records with the
values the host entry and each call site left, enters the outermost body at its point, and runs
the rest of the host entry's `dispatch_call` when that body returns. It does not pass through the
dispatcher's own yield point.

**What is claimed.** After a resume the thread is in the generated bodies, with the host frames, the
call records, the registers and the slice count an uninterrupted run has at that point, so what
follows is the same code on the same state. `mingw32-make cosim-selftest-resume` checks it: the
cosimulation corpus translated with `--state-resume`, where every yield point of the resume
cases parks in turn, the thread is described, and a run that starts from the parked registers, the
parked memory and the frame list, with a rebuilt dispatch table and an empty call-record stack, is
compared with the uninterrupted run on the whole `CpuState` (`pc` included), the memory window,
the guest writes and the instruction trace after the park, and the number of yield points counted.
`mingw32-make aot-return-boundary-thread-selftest` checks the definition of parked with the real
scheduler: a thread whose yield services an alarm and then switches to a peer is refused when it
is described from the alarm handler and is its one frame when it is described from the peer.
The same lane refuses each frame list and each set of call records above by name and checks that
nothing changed, except `body-stale`: stale-code detection is an environment switch the fixture
runs without. Every other cosimulation lane runs the same cases on ordinary output and requires
every thread to be refused. The cells, the mutants and the limits of the evidence are in
[`tests/fixtures/cosim/README.md`](../tests/fixtures/cosim/README.md).

**What is not claimed, and is refused today.** This is the generated-code half of a direct state.
Not built yet, each a separate change under #2172:

- a thread parked anywhere else: in a blocking import whose continuation is not data yet, at the
  dispatcher's own yield point, in a body the interpreter runs, or in a body with a checked `$sp` load;
- the segment of every subsystem marked **refused** in the table below;
- a load into a running process. A state is loaded once, before the first guest thread exists, in a
  fresh run that has done what the saved run had done by then.

A capture that meets any of them refuses and names it. A fault of the descent itself, a frame reached twice or a host
stack without room for the next one, stops the program by name (`RESUME_FAULT`, `resume-descent-stuck` or
`resume-host-stack`) and never by an overflow. A resumed thread that parks again is
described from its rebuilt records like any other.

#### What a direct state has to hold

Every piece of state below decides something a guest can observe later, and none of it is in guest memory except the
first row. File and line name the state as it stood at commit `350b94389`; the symbol is what to search for later. The
last column is what a direct state (`SR_DIRECT_STATE=1`, `src/rt/state_direct.h`) does with it: **held** (a segment
carries it), **refused** (a capture names it and writes nothing) or **host only** (rebuilt, never part of a state).

| State | Where | Direct state |
| --- | --- | --- |
| Guest memory: RAM, VRAM, scratchpad, one arena | `g_mem`, `src/rt/recomp.c:45`; `SR_GUEST_ARENA_SIZE`, `src/rt/recomp.h:1242` | held (`PAGE`) |
| Registers of each thread, and the live register file | `TCB.saved`, `src/rt/sched.c:211`; `s_cpu`, `src/rt/sched.c:453` | held (`CPU`) |
| Host frames of each thread, as resume frames | `TCB.coro` and `TCB.aot_return_boundary_stack`, `src/rt/sched.c:198` and `:215`; `sr_resume_describe`, `src/rt/recomp.c:3572` | held (`FRMS`); a thread parked anywhere else is refused |
| Threads: states, waits, deadlines, wake results, joins, stacks and their extensions, places in the ready queue and in the order of waits, the VCOUNT at which the last display wait ended | `s_tcb`, `src/rt/sched.c:278` | held (`SCHD`) |
| Guest clock, VBLANK deadline and owed episodes, dispatch count | `src/rt/sched.c:446`, `:664`, `:1545` to `:1556`, `:1692` to `:1705`, `:2181` | held (`SCHD`) |
| Interrupt and dispatch masks, the thread that turned dispatch off, the ends of the ready queue, stack arena | `src/rt/sched.c:431`, `:438`, `:460` to `:463`; `s_dispatch_suspender` and `s_ready_back` | held (`SCHD`) |
| Wait records of thread end, message pipe, variable pool, volatile region and mutex waits | `s_wait_invocations`, `src/rt/sched.c` | held (`SCHD`) |
| Alarms | `s_alarms`, `src/rt/sched.c` | held (`SCHD`) |
| DMA channel | `s_xfer_obj`, `src/rt/sched.c` | a state waits until the copy has ended |
| Nested host-to-guest calls | `s_frames`, `src/rt/nested_frames.c:52` | refused |
| Object identifiers, the user partition with its blocks and gaps, the program's SDK version | `s_uid`, `s_heap`, `s_blocks`, `s_free_blocks` and `g_sdk_version`, `src/rt/hle.c` | held (`KERN`); a load under another `SR_ALLOC_MAX` is refused |
| Semaphores, event flags and message pipes, with their waiters | `s_sync_chunks`, `s_evf_waiters` and `s_msg_pipes`, `src/rt/hle.c`; `s_sema_waiters`, `src/rt/hle_kernel_sync.c` | held (`SYNC`) |
| Mutexes, lightweight mutexes, mailboxes, with their waiters and queued messages | `s_mutexes` and `s_mbx_table`, `src/rt/hle.c`; `s_lwwait`, `src/rt/hle_kernel_sync.c` | held (`SYNC`) |
| Fixed, variable and thread-local pools, memory blocks, the volatile region's lock, with their waiters | `s_fpl_table` and `s_vpl_table`, `src/rt/hle.c`; `s_memory_blocks`, `s_tlspls` and `s_volatile_locked`, `src/rt/hle_kernel_memory.c` | held (`POOL`) |
| Callbacks, and the one named for the program's exit | `s_callbacks`, `src/rt/hle.c`; `s_exit_cb_uid`, `src/rt/hle_kernel_module.c` | held (`CALB`); refused while one is running |
| VTimers, VBLANK handlers | `s_vtimers`, `src/rt/hle.c`; `g_vbl`, `src/rt/hle_kernel_interrupt.c` | held (`VTIM`, `INTR`) |
| System modules loaded with `sceUtilityLoad...Module` | `s_utility_module_loaded` and `s_utility_usb_loaded`, `src/rt/hle_utility.c` | held (`UTIL`) |
| Loaded modules, their images, where their code is bound, export and variable links, the imports whose module is gone | `s_loaded_modules`, `s_prx_images`, `s_late_imports`, `s_var_exports`, `s_var_links` and `s_unlinked_imports`, `src/rt/hle.c`; `s_module_bindings`, `src/rt/guest_interp.c` | held (`MODL`); refused by the module's name once one has had two images at the same time (#3974) |
| Open files of the disc and `flash0:` font files with position and asynchronous request, working folders, assigned names, Memory Stick callbacks, the disc drive's state and callback | `s_fds`, `s_io_cwds` and `s_memstick_callbacks`, `src/rt/hle.c`; `s_io_aliases`, `src/rt/hle_io.c`; `s_umd_drive_stat`, `src/rt/hle_umd.c` | held (`FILE`, `UMD`); each open file is looked up again on the disc or among the installed fonts, and an open font's bytes have to be the same (SHA-256) |
| An open Memory Stick, archive or encrypted (PGD) file, an open folder listing, a disc read on the host worker | `Fd.host` and `Fd.pgd`, `src/rt/hle_internal.h`; `s_dirfds`, `src/rt/hle.c`; `s_io_disc_fetches`, `src/rt/hle_io.c` | refused by the file's name while it is open |
| Display: scanout, pending latch, VCOUNT, what the program added to the line count, the mode after sleep | `s_display_active`, `s_hcount_offset` and `s_resume_mode`, `src/rt/hle_display.c`; `s_vcount`, `src/rt/hle_route.c` | held (`DISP`) |
| GE registers, matrices, palette memory, the ends of the scissor and the drawing region as written, immediate-mode window, the vertices a PRIM of type 7 goes on with, depth surface | `ge`, `src/rt/ge.c:211`; `s_ge_command`, `:220`; `s_scissor_end`, `s_region_end` and `s_prim_tail`, `src/rt/ge.c`; `s_zbuf`, `:1140`; `s_imm_win`, `:8508` | held (`GE`), software renderer only |
| GE list queue and callbacks | `s_ge_lists`, `src/rt/hle_route.c:2758`; `s_ge_cb`, `:2247` | held (`GELQ`) with no list in flight; a live list is refused |
| Pad: sample ring, live sample, latch cursor, sampling mode and cycle, the buttons last handed to the guest, short presses the next samples still carry | `hle_ctrl_state_walk` in `src/rt/hle_input.c` | held (`CTRL`). The two bytes after the stick coordinates are always zero. |
| Sound channels with the queue the guest sees, the chosen output, whether the microphone was started; the mixer's voices (SAS), each with its noise, the voices a new sound fades out, and the reverb | `s_audio_len`, `s_vq_frames`, `s_routing_mode`, `s_routing_volume`, `s_input_ready`, `s_sasv`, `s_sas_old` and `s_sas_reverb`, `src/rt/hle_audio.c` | held (`SOND`); refused while the second output converts another sample rate, and while a voice plays an ATRAC track |
| ATRAC tracks: stream window, position, loops, and the decoder's whole history | `s_atrac`, `src/rt/hle_audio_codec.c`; `atrac3p_bridge_state` and `atrac3_bridge_state`, `src/rt/atrac3p_bridge.c` | held (`ATRC`) |
| MP3 decoders, with their history | `s_mp3`, `src/rt/hle_audio_codec.c`; `Mp3Bridge`, `src/rt/mp3_bridge.c` | refused |
| Video decoders and players, motion JPEG | `s_mpeg`, `src/rt/mpeg.c:236`; `s_psmf_players`, `src/rt/hle_mpeg.c:56`, and `jpeg` there; `s_vc`, `src/rt/hle_videocodec.c:295`; `s_ff`, `src/rt/h264_ffmpeg.c:58` | refused |
| Dialogs: save data, message, network, game data, Game Sharing | `s_utility_slot` and `s_dlg_status`, `src/rt/hle.c`; `s_msg_dialog` and the three like it, `src/rt/hle_utility.c` | held (`DLOG`); a state waits while one is a question in the window (`s_list_open`, `src/rt/savedata.c`) or a save is being written |
| On-screen keyboard, the web browser | `s_session`, `src/rt/osk_overlay.c`; `s_html_viewer`, `src/rt/hle_utility.c` | refused |
| Calendar (RTC); the clocks asked for, and what their changes left in the CPU's cycle count (COP0 `Count`), power callbacks and locks | `s_rtc_epoch_tick`, `src/rt/hle.c`; `s_pll_freq`, `s_cpu_cycle_offset` and `s_power_cb_slots`, `src/rt/hle_power.c` | held (`RTC`, `POWR`); a load in another time zone is refused |
| Font libraries, their open fonts and the closed ones that still answer, the game's own with their bytes | `s_fontlibs` and `s_fonts`, `src/rt/hle_font.c` | held (`FONT`); a load with other system fonts installed is refused |
| The system registry: the program's handles, and a SHA-256 of its entries' order and names; language, button, UMD popup and backlight time of `sceImpose` | `s_sreg_reg` and `s_sreg_cat`, `src/rt/hle_system.c`; `s_impose_language`, `s_impose_popup` and `s_impose_timer`, `src/rt/hle_utility.c` | held (`SREG`, `UTIL`); the settings' values are the host's and not in a state; refused while the program has changed the registry and not written it |
| Network, DRM | `s_adhocctl`, `src/rt/hle_network.c:784`; `s_npdrm_licensee_key`, `src/rt/hle_npdrm.c:24` | refused |
| Vulkan GE renderer: targets, depth and caches the GPU owns | `s_gpu`, `src/rt/ge.c:799`; `src/rt/gpu_sdl3vk/ge_gpu.c` | refused |
| Ace Mode's canvases, twin and statistics; a timing package's update count and the update of the last new button press | `s_wide_slot`, `src/rt/ge.c:826`; `s_twin_slot`, `:3581`; `s_enh_updates` and `s_enh_press_update`, `src/rt/hle_route.c` | refused |
| Settings that decide what a held import does: the clock slice, the GE time model, the fitted waits, the software GE's bisecting switches | `s_det_slice_us`, `src/rt/sched.c`; `SR_GE_TIMING`, `src/rt/hle.c`; `SR_WAIT_TIMING`, `src/rt/hle_kernel_thread.c`; `SR_NO2DZ`, `SR_NOATEST`, `SR_NOBILINEAR`, `SR_NOCULL`, `SR_NOFOG`, `SR_NOLIGHT`, `src/rt/ge.c` | held (`SCHD`, `SETT`); a load under another value is refused by the setting's name |
| Memory Stick contents (a load does not take them back) and settings, and the pad after a load (`SR_NOINPUT`, `SR_PAD` and its cadence) | host | host input, not in a state |
| A pad script's place (`SR_PADSCRIPT`), and a SHA-256 of the script | `s_route_pc` and what is beside it, `src/rt/hle_route.c` | held (`CTRL`); a load needs the same script, and none where there was none; refused while a route is recorded (`SR_ROUTE_LEARN`) |
| The thread display lists run on (`SR_GE_THREAD=1`) and the sound kept in reserve for the host's device (`AUDIO_RESERVE`) | `s_ge_async`, `src/rt/hle_ge.c`; `s_audio_hitch` and what is beside it, `src/rt/hle_audio.c` | off under the deterministic clock, which a state needs |
| A port's own code and what it keeps (`NK_PORT_API`) | `src/rt/nk_port.c` | refused at the start |
| Mods and cheats | `src/rt/iso_mods.c`, `src/rt/cheats.c` | off in a run that saves or loads a state |
| Presenter, texture replacement, audio device queue, performance counters, logs | host | host only |

**What a match of a real game needs.** The rows above, in the order such a game uses them. *Quiet* says when a state
can be taken once the row is held: a request waits for that moment, however long.

| Subsystem | Host state behind it | Direct state | Quiet |
| --- | --- | --- | --- |
| Thread calls: sleep, wake, suspend, delay, priority, exit | the thread's own record | held | always |
| Semaphores | the object table and the waiters' order | held | always |
| Thread end waits, with callbacks | `WaitInvocation` records, on the host heap | held | always |
| Callbacks | `s_callbacks`; a callback that runs is a nested host-to-guest call | held | when none is running |
| Message pipes | the ring of each pipe and its waiters | held | always |
| Event flags | the object table and the waiters' records | held | always |
| Mutexes, lightweight mutexes, mailboxes | their tables and waiter lists | held | always |
| Memory blocks and pools | block records; the pools' maps and waiters | held | always |
| Open files, seeks, polls | descriptor kind, path, position | held for files of the disc and `flash0:` fonts | when no Memory Stick, archive or encrypted file and no folder is open |
| Asynchronous reads | the request: operation, order, result, callback | held | the same, and no disc read on the host worker |
| UMD state | drive state, callback, change permission | held | always |
| Modules loaded while running | module records, export links, the code bound to an address | held but for a module with two images | when no module start or stop is running, and no thread is inside a function it called in another module |
| Sound channels | reservation, format, volume, frames still queued | held at 44100 Hz | always; the host's own queue starts empty |
| The guest's mixer (SAS) | voices with a sound set for the next key-on, envelopes, sample history, noise, the voices that fade out, the reverb's delay lines | held but for a voice on an ATRAC track | always: a mixer call never waits. A field added to a voice or to the core is held with it; a new variable belongs in a walk, here as in every file that has one, and `tools/test_nkstate.py` fails until it is there or has its reason |
| ATRAC | the stream window, and the decoder's history inside its library | held | always: a decode is one step, and its time afterwards is a wait like others |
| Clock (RTC) | the epoch the guest clock counts from | held | always |
| Vulkan renderer | targets, depth and caches on the graphics card | to do | after a flush, once written back to VRAM |
| Player movies (PSMF) | demuxer, video and sound decoders | refused | - |
| Fonts | libraries, open fonts | held | always |
| Utility dialogs: save data, message, network | the dialog's step and its block | held but for the keyboard | when none waits for the player in the window and no save is being written |
| Ad hoc play | sockets, and the other players | refused | - |

Player movies, the on-screen keyboard and ad hoc play stay refused by name in the first usable version.

**How a refused row is noticed.** Host state behind the HLE changes only when the guest calls an import (or, for the
pad, the display and the clock, at a VBLANK, and those are held). So a run with the switch on notes every import from
the first instruction, and one outside `k_held_imports` in `src/rt/state_direct.c` refuses every state by that import's
name. The list claims, for each import on it, that its handler changes nothing outside the held rows; an import that is
not on it needs an exporter first. Rows that no import guards (the Vulkan renderer, Ace Mode, stale-code records, a
route that is being recorded) are asked directly.

**Which disc.** `FILE` compares the byte length, SHA-1 and CRC-32 of the entire mounted image, including
any partial last sector. All zeros mean no disc. An open file must still have the same location and size.
The package's executable identity cannot identify all the disc data. The player passes the library's
whole-image hashes with a stamp of the file ID, size, write and change times checked before and after
verification. The reader reuses them only if the open file has the same stamp. Without a match, including
older library records, direct saves hash at most 128 KiB per VBLANK and cache the result until unmount.
Earlier requests and read errors are refused as `disc-image`. A fresh load finishes the check before
running guest code. The image must stay unchanged during play.

**A decoder's history.** The sound of an ATRAC frame depends on the frames before it: overlapping windows, filter
delays, gain points and tones. The decoders therefore move their whole context, and a load puts it into a new decoder of
the same configuration. `atrac3p-bridge-selftest` does that after each of eleven frames, for ATRAC3+, plain and
joint-stereo ATRAC3: the new decoder gives the same samples from there on, and one without the history gives others each
time. In `display-smoke-direct-state` a state whose ATRAC3 decoder is as after a reset has to fail the comparison.

**When a state is taken.** At the top of `sched_run`'s loop, where no guest thread runs: every thread is described, or
the request waits for a later pass, however long, says so on stderr with the last reason, and is refused as `not-quiet` only when the run ends. Nothing
is switched, charged or delivered for the save, so the saving run stays the run it was. The depth surface the software
GE holds is written back to VRAM first, as before any CPU read.

**One list of fields.** Each subsystem states its fields once, in a walk that both saves and loads (`SrStateIo`), and
`nkstate_restore` checks that every loaded segment saves back to the same bytes. A walk also refuses a value the
runtime would use as an index and could not have saved, because the hashes find damage and not a file somebody made.
Neither notices a field the walk leaves out. Three comparisons with an uninterrupted run are for that, all in
`display-smoke-direct-state`. Its guest calls every import on the list (a test compares the two) and logs in RAM what
each answers and writes, and the checkpoint near the end has to be the same. On Linux the gate also compares the two processes' own
`.data` and `.bss`, variable by variable, at the moment of the save and right after the load, before the guest runs and
sets anything again (`SR_DIRECT_STATE_IMAGE`): only addresses, host clocks and the variables that `DIRECT_HOST_ONLY` in
the generator lists with a reason may differ. State on the host's heap, such as a message pipe's
bytes, is in no image: each loaded run therefore saves again at frame 50, and that state has to be the uninterrupted
run's of the same frame in every segment. A field that no walk names shows there only by what the guest does with it, so
a new row's walk needs guest code that makes its state matter. Where no
guest can, a native test enters the restored half of the handler itself
(`test_direct_state_goes_on_with_a_moved_pipe_call`, `..._a_queued_vpl_call` and
`..._an_atrac_decode`).

The gate saves at three points in every run and at about ninety in the full tier: `NK_TEST_TIER=full`, or without that
variable a nightly or manual hosted run. The full tier takes a state inside each call a thread can be interrupted in
(`SR_DIRECT_STATE_INSIDE`). The gate also changes 240 files in the full tier and reports accepted and
refused loads separately. A timeout fails the gate. The reported renderer and GE worker are the ones
the load used. The deterministic clock runs lists inline even when the worker is requested.

**What a state on the player's clock still needs.** A plan; nothing of it is built. A direct state needs
`SR_DETERMINISTIC_CLOCK=1` today, and players run paced by the host clock. Everything the guest waits for is a deadline in
guest microseconds (`s_vtime_us`), which `SCHD` holds, so the waits themselves need nothing new. What ties a run to the
host is this:

| What | On a load | Exists already | Risk |
| --- | --- | --- | --- |
| Guest clock: `s_clock_epoch_ns`, `s_vbl_next_ns` | set so that the first reading gives the saved `s_vtime_us`; the time between save and load never happened | `sched_pause_exclude` does this for a pause | low; a mistake shows as a burst of owed VBLANKs |
| Host stamps: `s_vbl_latch_ns`, `s_last_vblank_ns`, `s_away_floor_ns`, `s_preempt_timer_at_ns`, the fast-forward anchors | begin anew at the load; none is saved | the program start does it | low |
| Sound still queued in the host's mixer, and the reserve for late wakes, which begins anew | the guest's view of its depth is saved per channel; a load queues silence of that length, so a blocking output waits as long as it would have. Up to two blocks of sound (about 50 ms) are not heard again | `audio_vq_on` and `sr_audio_replace_silent_queue`, for fast forward | medium: the only change a player can hear |
| Waits on that queue (`SR_PARK_SOUND`) | their deadline is guest time; after the wait the handler reads the queue again | the restored half of the handler | medium, with the row above |
| Disc reads on the host's worker | a state waits until none is under way | `hle_io_state_quiet` | low; a game that reads without a pause makes a request wait |
| Calendar (RTC) | `s_rtc_epoch_tick` and `s_rtc_last_tick` are held, or taken from the host again: the owner's choice, because a game then sees the day of the save or today | `rtc_now_tick` | low; a held date can lie behind a save file's |
| The other clock | a state of one clock is refused by a run of the other | the clock's setting is in `SCHD` | none |
| Free space of the Memory Stick folder, performance figures, window and pause | host only | - | none |

The hard part is the proof. Two paced runs never agree bit by bit, so the comparison above cannot judge one. Three
checks can: the gate stays as it is on the deterministic clock, which runs the same code but for the rows above; a paced
run is loaded and compared right after the load, where memory, registers and every held value have to be equal
(`SR_DIRECT_STATE_IMAGE` shows that already); and a paced load has to show no jump: the first clock reading within a
millisecond of the saved one, one VBLANK per period, no owed VBLANK, and the first blocking output waiting for the saved
depth. The order would be the clock, the sound queue, the calendar, then these checks.

### HLE boundary

At a PSP import/HLE boundary:

1. the runtime identifies the NID/registered handler;
2. the host implementation executes;
3. the PSP-visible integer result is returned through `$v0` (`r[2]`), the high word of a 64-bit result
   through `$v1`, and a floating-point result through `$f0`;
4. scheduler/HLE-specific state transitions occur according to that operation's semantics.

Do not infer PSP correctness merely because a handler returns zero or because a route advances.
Behavioral side effects, waits, wakeups, callbacks, outputs, and error values are part of the ABI.

On a PSP-3000 both DMA calls copied valid spans in full through 1 MiB in RAM and VRAM and
through 8 MiB in main RAM (#303, `PSP-DMAC-001` to `PSP-DMAC-003`). There is no `0xC000` cap.
The caller blocks for the transfer. The runtime models its duration by size, memory pair,
alignment and bus clock. Blocking callers queue in arrival order. When the addresses match
modulo 16, a body of at most `0x100` bytes bypasses the channel. Otherwise a competing
`sceDmacTryMemcpy` returns BUSY (`0x80000021`). It copies only the head and tail outside
the whole 16-byte blocks when the addresses match modulo 16, and nothing when they differ.

The runtime checks both spans without asking the renderer for pixels. A span that wraps or
leaves the arena fails in full. The PSP result there is unmeasured. At copy time, each piece
reads back pending VRAM and prepares the destination in physical VRAM. The dirty notice keeps
the destination's guest address. A direct copy sends one dirty notice, a partial BUSY copy
one per nonempty piece, and a rejected request that moves no bytes sends none. A source
crossing into a VRAM mirror uses a 4 KiB bounce buffer and reports each piece separately.
`make dmac-mutants` builds `hle-thread-selftest` against copies of `src/rt/hle_cache_dma.c`
with one defect each and checks that each fails its named assertion.

### Scheduler / coroutines

`sched.c` models PSP threads cooperatively. Host execution context is provided by `sr_coro` rather
than being intrinsically tied to one platform API. Windows uses fibers; the repository also keeps
a POSIX/ucontext compile path for host-neutral verification/portability work.

Scheduler correctness includes priority selection, lifecycle, waits/timeouts, callback-aware waits,
and wakeup semantics—not only context switching.

Message Pipes pilot scheduler-owned semantic wait invocations (`sched_wait_*`). A nonrecycled
numeric handle identifies one unfinished call independently of its thread and object. The record
owns its thread association, callback/active-block state, deadline identity, terminal result and
object-detach hook; `SrCoro` still owns executable host-stack preservation. Only the innermost
block attaches to the TCB. Its result is captured before callback dispatch can install a child
wait; callback-parked parents retain their own outcomes, including object deletion.

Message Pipe queues retain only the handle and transfer-specific direction, size and mode.
Notifications make a thread runnable but do not reserve bytes or grant a transfer. Every normal
or abandoned invocation detaches through one object hook, which reconsiders satisfiable successor
requests. Owner teardown invalidates all its invocations before detaching any; hooks never
preempt, and composite terminate/delete completes before replacement execution. Other wait
families remain on their existing APIs pending focused migration and semantic tests. This pilot
does not establish speculative callback timeout policy or Message Pipe argument-five semantics.

### Package-local program replacement (`sceKernelLoadExec`)

`sceKernelLoadExec` accepts only a `ms0:/`, `disc0:/` or `umd0:/` guest path that matches a
required, runtime-placed guest program in the running package's validated module manifest, without
regard to letter case. `disc0:` and `umd0:` name the same disc. The build declares a game's own
relocatable user-mode programs under their disc paths. It also declares a fixed-address program linked
over the main executable when the main executable or a declared module imports `sceKernelLoadExec`
([#5769](https://github.com/Jstar269/nakagawa-recomp/issues/5769)). It tries the translation while it
plans the build. A program that can't be translated, whose start routine has no translation, or that
doesn't fit in user memory is left out, and the build log names it.
The package's module directory supplies the corresponding project-built image; the loader does not
resolve an arbitrary host path. The parameter block's argument bytes are copied before the current guest
thread exits. The driver then resets guest RAM, executable-span ownership, scheduler threads and
waits, module/export records, callback and kernel-object tables, partition allocations, file
descriptors, utility-dialog state, and guest audio/SAS/media-player state. Package configuration,
registry and savedata files, and host presentation services persist across the replacement. The
new module starts at its `module_start` with its own `$gp` and the copied `arglen`/`argp` on the
new root stack.

This is a synthetic program-replacement contract. Unsupported target classes and arguments fail
closed with a named refusal, which gives a disc program's whole path. A `disc0:`/`umd0:` program that the
mounted disc does not have is not a refusal: the call returns `0x8002012f`
(`SCE_KERNEL_ERROR_NOFILE`; PPSSPP-derived, not PSP-measured), the log names the path, and the
game goes on. The build declares no copy of
the main executable, so a LoadExec of one, a return to the main program included, is still refused
([#3519](https://github.com/Jstar269/nakagawa-recomp/issues/3519)); no network route participates in
loading or validation.

### Clocks

`sched.c` owns one authoritative monotonic microsecond timeline (`s_vtime_us`). Every guest-visible
time value derives from it; reading a time API never advances it. The clock advances only at
scheduler/emulation progression boundaries (`sr_hle_advance_time`, yield/idle steps, vblank source
delivery).

Clock ownership:

- **System time** — `sceKernelGetSystemTime[Low/Wide]` reads `s_vtime_us` directly.
- **RTC calendar** — `sceRtcGetCurrentTick`/current-clock, and `sceKernelLibcClock` as the low word of that
  tick (`PSP-HLE-THREAD-TIME-001`), map the same timeline through a one-time
  epoch offset (`s_rtc_epoch_tick`), sampled from the host wall clock at first RTC use and anchored
  at guest time zero. After that, RTC reads are pure guest-time arithmetic at the same 1 us/us rate
  as system time. Host wall time never enters an ordinary read path. So the calendar runs ahead of
  the PC's by the extra guest time of fast forward and automatic loading, and falls behind by the
  length of a pause, until the run ends. It is not set again when they end: games measure
  intervals with the RTC tick, and one that jumped back, or stood still until the PC caught up,
  could hold a game for that long. Save files are therefore stamped with the PC's date, read at
  each save (`sr_savedata_stamp_tick`), and the deterministic clock stamps its own calendar
  ([#5638](https://github.com/Jstar269/nakagawa-recomp/issues/5638)).
- **Scheduler waits** — delay deadlines, timeout deadlines, and remaining-time computations all use
  `s_vtime_us` via the shared `sched_vtime_refresh`/`sched_vtime_deadline_after`/
  `sched_block_on_timeout` plumbing. No wait object or interrupt/precedence semantics are duplicated
  in the clock layer.
- **Display domain** — VCOUNT/HCOUNT/VBLANK phase are a separate display timeline derived from
  `s_vtime_us` through the rational 60000/1001 Hz model (286 scanlines/frame). Display reads never
  deliver vblanks or move the counters. Guest-visible VCOUNT is modelled as an interrupt-gated
  display-source counter. It advances only when the scheduler observes and latches an elapsed source
  period, so it is not a strictly free-running register and is not a count of serviced episodes:
  - **CPU interrupts enabled.** The scheduler source latch
    (`scheduler_latch_due_events` -> `sr_display_advance_vcount`) advances VCOUNT by the number of
    elapsed display periods even when VBLANK *service* is starved, while the serviced episode
    (`deliver_vblank` -> `sr_vblank_tick`) stays coalesced to one and performs
    framebuffer/interrupt/callback work without re-incrementing VCOUNT.
  - **CPU interrupts masked** (`sceKernelCpuSuspendIntr`). VCOUNT stops, and VBLANK delivery stops
    with it; elapsed periods are consumed into the single coalesced pending bit rather than replayed.
    Resume delivers exactly one episode and credits VCOUNT **exactly one** — never `N`, and nothing
    at all when no period became pending.
  - **Clearing the interrupt bit is itself a display-timeline boundary.** Source periods are
    discovered lazily at scheduler boundaries, so `sched_suspend_interrupts()` consumes everything
    already due *before* clearing the bit. Without that step a period that elapsed with interrupts
    enabled stays undiscovered until some later latch, and the most frequent later latch is the one
    `sched_resume_interrupts()` performs before restoring the bit — which would classify it as masked
    and drop it. This is a discovery-time question, not a residency one: private route measurement
    found every dropped period had a boundary predating the mask that later discovered it, while the
    mask itself was held for a negligible fraction of wall time. Per-title rate figures are run
    evidence and belong with the run that produced them, not here.

  The masked-window behavior is `HARDWARE_MEASURED`. The original interrupt-conformance probe
  (historical tracker item #88) found system time advancing while VCOUNT and VBLANK handler
  calls stayed frozen, followed by one coalesced delivery on resume, but it never sampled
  VCOUNT immediately after `CpuResumeIntr`. The source-owned
  `display-mask-vcount` probe (PSP-3001 / 6.61-ARK, 12 trials at each of 4 / 16.7 / 30 / 50 ms) took
  that sample and settled it: a mask crossing no source period credits `+0`, and a mask crossing one
  or more credits `+1` — measured across durations from 0.24 to 3.00 display periods, which crossed
  0, 1, 1 and 2 source boundaries respectively. No trial showed an N-period catch-up. Guest-visible
  VCOUNT is therefore a count of *delivered* VBLANKs, and the observed behavior is consistent with a
  single coalesced pending VBLANK delivery. The probe observes the `+0`/`+1` result, not the
  interrupt controller's internal state, so the coalescing is the model that fits the measurement
  rather than a claim about hardware internals.

  **The display source and the delivered counter are different quantities.** The same probe measured
  `sceDisplayGetAccumulatedHcount` running straight through every mask at the full display rate
  (+69 scanlines over 4 ms, +857 over 50 ms, matching 286 lines per period), so the display
  controller never stops — only the interrupt-gated counter the guest reads does. That probe also
  calibrated the device's own period at 16 682 850 ns (59.9418 Hz), which is 0.003% from the
  60000/1001 model the runtime uses; the rate is now measured rather than assumed. The
  enabled/service-starved multi-period behavior remains `CORROBORATIVE_ONLY`, and the checked-in
  production-path regression is `HOST_TESTED`.

  A companion probe, `display-ge-mask`, established that the GE is a separate hardware domain: a
  stall-gated list released *while interrupts were masked* completed 1 MiB of block transfers in
  12/12 trials at the same speed as with interrupts enabled, while its interrupt-context finish
  handler stayed pending until resume (0/12 during, 12/12 immediately after). The CPU interrupt mask
  blocks interrupt delivery; it does not stop GE execution, and a guest polling GE-written memory
  under a mask is supposed to observe progress.

  Controller sample timestamps and audio pacing use the same vblank counter,
  matching the PSP's vblank-unit pad timestamps.
- **Player pause** — a host-only stall at the scheduler boundary after the stop hook and before
  the next guest thread is selected. No guest fiber runs, so guest clocks, waits, alarms,
  VBLANK delivery, display counters, controller sampling, and guest-driven utility state stay
  fixed. On resume, the scheduler shifts `s_clock_epoch_ns`, `s_vbl_next_ns`,
  `s_last_vblank_ns`, and `s_vbl_latch_ns` by the measured pause interval; this keeps guest
  time continuous and preserves the VBLANK phase. The RTC epoch is not re-anchored, so guest
  wall time lags host wall time by the accumulated pauses for the rest of the session. A pause
  is not PSP suspend and raises no power callback. Losing focus or minimizing the window does
  not pause the guest.

  In a room of Online play or Local play (`sr_net_in_room`, `src/rt/hle_network.c`) the player's request and a
  lost controller do not pause ([#5853](https://github.com/Jstar269/nakagawa-recomp/issues/5853)). The scheduler
  asks the host (`SrPauseHost.game_goes_on`) and opens the menu over the running guest (`menu_open`); no clock
  anchor, slice, sound or guest state changes. `src/rt/gui.c` lays the pages out after each window pump
  (`menu_frame`), and a present only records the finished list over the game's picture in the in-game UI's pass.
  A still picture is presented again when the menu changed. Between two rooms the menu stays. Once
  no room can follow (`sr_net_rooms_over`: the session is over or its lobby is lost), `menu_frame` closes it and asks
  for the pause, so the player, now alone, gets the usual pause menu. The app in the background and a scripted pause still stop the guest.

  The launcher and the SDL3/Vulkan presenter share the controller selection rule in
  `src/core/nk_input_profile.h`. SDL can report a keyboard or TV remote as a gamepad.
  Keep it usable until a device with at least two axes or one hat opens successfully.
  Every controller is opened and works (#4982); a remote is used only while no
  controller is open. The game reads the open pads as one. The pad used last is the one in
  use: the one pressed last, or steered with a stick or trigger pushed halfway, the point at
  which the menus take it as a move. Settings names it, the prompts follow it (#4981), and
  its loss pauses the game. A controller that arrives does not take the use or the prompts
  from the pad in use, in the launcher or the pause menu, and a pad the game left closed never
  leads them or counts as connected. A guided calibration reads the pad
  it started on until it ends, and is cancelled if that pad goes. Both callers scan
  at startup and after the pad in use disconnects. Each owns its SDL handles. Switching
  from a remote to a controller releases held launcher input and does not pause the
  game, and neither does unplugging a controller that is not in use.

  In the SDL3/Vulkan window, `Esc`, `F1` or the controller's Guide button asks for the pause,
  and so does losing the controller in use (`src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/gui.c`). With
  `SR_PAUSE_IN_BACKGROUND` on, so does going to another window for 400 ms, but not while the
  game has an online session open (`sceNetAdhocctlInit` to Term over Online or Local play); the
  scheduler asks again just before that pause opens (`SrPauseHost.online_session`) and drops the
  request if one has opened since. On
  Android the system's Back (`SDLK_AC_BACK`) is `Esc`, in the game and in the overlay: the
  runtime traps it, so it never ends `TitleActivity`. On Android 16 and newer,
  `TitleActivity` registers a back callback that sends it to SDL. The
  request opens the pause at the scheduler's next switch point. It is refused while the
  on-screen keyboard is open, once the presenter can no longer present, without a window
  presenter (headless, offscreen or GDI runs) and under automation; `SR_PAUSE: refused` names
  the reason once per reason. While paused the window shows the frame the guest last had
  displayed under the overlay scrim. A still menu presents nothing and waits on events: a picture
  is drawn when something on it changed, when the window may have lost the last one (exposed,
  resized, back from the background, a new swapchain) or when a held direction repeats.
  Once a second it checks motion, contrast and the visible texture dump counts. A busy
  frame or image leaves the canvas ready to retry. These presents are never guest presents, captures or
  headless-acceptance frames.
  The overlay owns all input: the guest reads a released pad and a centred stick, and a button
  or stick still held as the overlay closes stays hidden from the guest until it is let go, so
  the press that resumed never reaches the game as a fresh press (`NkInputGate`,
  `src/core/nk_input_profile.h`). Guide is the pause button only; a profile binding to it has no
  effect in game. The runtime draws the overlay's pages (resume, settings, controls, quit to
  library) with nk_ui (`src/rt/overlay/`,
  [#1159](https://github.com/Jstar269/nakagawa-recomp/issues/1159)); v0.0.1 had no pages, and `Esc`, `F1`,
  Guide or the controller's back button (East) only resumed.
  The menu and the frozen frame are two layers the GPU puts together. When the layers cannot be
  shown, or the device has only Vulkan 1.0, the menu is shown as one image instead. When the menu
  cannot be drawn five times in a row, a plain notice names the keys that resume; when that cannot
  be shown either, the game goes on, with an `SR_PAUSE:` line and a short message
  ([#5925](https://github.com/Jstar269/nakagawa-recomp/issues/5925)). A lost graphics device ends
  the pause, and a window with no pixels is waited for.
- **libc time/gettimeofday** — converted from the RTC tick: `sceKernelLibcTime` counts seconds since
  the standard Unix epoch, `sceKernelLibcGettimeofday` seconds and usec since midnight UTC, as a PSP does. The PSP timezone is a console setting, not the host process timezone. It lives in the
  virtual system registry (`/CONFIG/DATE/time_zone_offset` and `summer_time`), the same keys
  `sceUtilityGetSystemParamInt` reports as TIMEZONE and DAYLIGHTSAVINGS, so
  `sceRtcGetCurrentClockLocalTime`, the UTC/local conversions and the `gettimeofday` timezone
  record follow a setting a game writes through `sceReg` and can never disagree with the getter
  ([#1382](https://github.com/Jstar269/nakagawa-recomp/issues/1382)). On the first run, when no
  per-user registry overlay exists yet, the setting starts from the host's local time zone, which
  the launcher passes as `SR_HOST_TIME_ZONE`, and is saved to the overlay at once; from then on it
  is retained the way a console keeps its setting, and a later host change does not move it. An
  invalid overlay (not JSON, not the schema, a record that does not apply, or larger than 1 MiB)
  is a first run too: it is ignored as a whole, the host's zone is seeded, and that save moves the
  invalid file to `system.json.corrupt` before writing the new one. An overlay that exists but
  cannot be read (it cannot be opened or read) is not: the run serves the defaults, seeds nothing,
  and leaves the file in place; no flush moves it or writes over it.
  Without that variable the seed is the oracle console's measured setting (-300 minutes, daylight
  saving on), not a factory default. The 60-minute daylight-saving shift is the setting's meaning,
  not a measurement. The
  explicit-offset `sceRtcGetCurrentClock` path takes its offset from the caller.
- **Media** — the PSMF timestamp model (`mpeg.c`) and H.264 PES timestamps are stream-relative media
  domains and are not wall time. The `scePsmfPlayer*` handlers sit above a bounded project-authored
  PSMF producer (`psmf_producer.c`): a normalized access unit carries the stream's own presentation
  time, and a picture whose PES packet carried none is extrapolated by one codec frame step from the
  last known time instead of being invented before the first timestamp arrives.

Host behavior: in paced mode (default) `s_vtime_us` tracks SDL's monotonic clock at scheduler
boundaries — a host stall or sleep advances guest time by the stall, except for the player pause
above. Slow frames are caught up by skipping missed vblank slots while preserving the rational
phase carry. The update is forward-only (`t > s_vtime_us`), so host wall-clock corrections/rollback
cannot move guest time backward or jump it. In turbo mode (`SR_NOVBPACE=1`) time advances
deterministically at scheduler boundaries and is never host-dependent. SDL monotonic time is used
for pacing/profiling only; the host wall clock is read for the RTC epoch and for a save's date.

**Deterministic clock** ([#2037](https://github.com/Jstar269/nakagawa-recomp/issues/2037)). Paced
guest time includes whatever the host spent between two scheduler boundaries, so two identical
scripted runs saw different guest times (one run's disc-index walk took 5.4 s, the other's 2.2 s,
and the guest's first display flip landed on VBLANK 8 in one and 6 in the other) and, from there,
different frames. Turbo is host-independent but charges a flat 10 ms per scheduler boundary, about
a hundred times what the yield points just executed stand for, so a title that computes between
VBLANKs is outrun by the display and never gets to present. Turbo also jumps the clock to the
nearest sleeper's deadline at a running thread's yield, so a main thread that computes while the
audio thread sleeps 23 ms is charged 23 ms for every slice it runs (Hot Shots Tennis never finished
its start-up this way; explicit `SR_NOVBPACE=1` keeps that jump). The deterministic clock is the
turbo virtual clock charged at the rate of the guest's work: a scheduler boundary adds
`SR_DETERMINISTIC_SLICE_US` (default 100 µs, 1000 yield points at 10 million yield points per
second; an estimate of about 33 cycles per yield point, not a measurement, and it decides guest
results), a sleeper's deadline is reached by that work, an idle scheduler (no thread can run)
charges nothing and goes to the earliest deadline still ahead (a sleeper's or, while some thread
waits, an alarm's, a GE completion's, a VTimer's or a transfer window's) or to the next VBLANK,
whichever comes first and the VBLANK when they are equal, as turbo's does, so a wait that ends
while no thread runs ends at its own deadline, and no vblank watchdog reads the host clock. The
RTC starts at 2012-01-01 00:00:00 UTC instead of the host's date, and the audio queue the guest
paces against (`sceAudioOutput*Blocking`, `sceAudioGetChannelRestLength`, the PSMF player's audio
lead) is a model that plays 44100 frames a second of guest time from the first push, not the host
mixer's depth, which drains in host time and so would make the length of a blocking output depend
on the host. It is on only when the caller sets `SR_DETERMINISTIC_CLOCK=1` (the picture gate
does, and a video recording requires it); a pad script or a frame-capture window alone keeps the
clock a run always had, because recorded routes and the showcase smoke are qualified under paced
timing. A route qualified that way may not replay the same way on the deterministic clock, so it is
re-qualified under `SR_DETERMINISTIC_CLOCK=1` before it is recorded, and a recorded run is not
real-time, so it cannot be played live
([Recording a video of a run](DEBUGGING.md#recording-a-video-of-a-run)). Guest time and the RTC
are then a function of the guest's own work, so two runs with the same inputs give the same
frames. Audio (with or without a host device, whatever the mixer holds), the Memory Stick's
size and free space, and a fresh profile's console MAC and PSID no longer come from the host:
[Where `SR_EXIT_AT_VBLANK` actually stops](DEBUGGING.md#where-sr_exit_at_vblank-actually-stops)
lists what the guest reads instead.

**Runtime host-thread audit.** Guest threads, HLE handlers, the window's event pump and the
pause loop all run on the runtime thread. Work that runs elsewhere, and why a paused guest
cannot observe it ([#1159](https://github.com/Jstar269/nakagawa-recomp/issues/1159)):

| Host work | Where it runs | What reaches the guest, and when |
| --- | --- | --- |
| Ad hoc relay hostname lookup (`src/core/nk_adhoc_relay_client.c`, [#1139](https://github.com/Jstar269/nakagawa-recomp/issues/1139)) | A one-shot native worker thread per non-numeric relay login | It calls `getaddrinfo` once for the configured ad hoc relay hostname and writes the resolved `sockaddr_storage` endpoints into a private job struct under a mutex, reading and writing zero guest memory. The guest thread polls the job only from its own `hle_network.c` tick when it pumps `NkAdhocRelayClient`, so a paused guest observes nothing. |
| On-screen keyboard text entry (`src/rt/osk_text_entry.c`) | A native worker thread, Windows input-box route only | It publishes an answer and writes no guest memory. The guest takes the answer only from its own `sceUtilityOsk*` update calls, so a paused guest takes nothing. The pause is also refused while the in-window keyboard is open. |
| Diagnostic stream drain (`src/rt/debug.c`, [#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)) | A native thread, Windows only, started when stdout or stderr is redirected | Every 50 ms it writes the C runtime's buffered stdout and stderr text to the log. It reads no guest memory and writes nothing the guest reads, so a paused guest observes nothing. |
| Android output pump (`src/core/nk_platform_posix.c`, [#360](https://github.com/Jstar269/nakagawa-recomp/issues/360)) | A native thread, Android only, started by `nk_platform_host_startup` | An app process's stdout and stderr go nowhere on Android, so it copies their text, line by line, to the system log and to the run log. It reads no guest memory and writes nothing the guest reads, so a paused guest observes nothing. |
| Request to keep the PC awake (`src/core/nk_platform_posix.c` `awake_linux_thread`, [#5855](https://github.com/Jstar269/nakagawa-recomp/issues/5855)) | A native thread in the player's process, not the runtime's, Linux only, while a game is built or the request for that is still open | It asks the desktop, else logind, over a local D-Bus socket, holds the request and gives it back. Only the player's build calls it (`player_app_update_build_awake`). It has no access to guest memory and writes nothing the guest reads, so a paused guest observes nothing. |
| Game output relay (`src/core/nk_launch.c`, [#3750](https://github.com/Jstar269/nakagawa-recomp/issues/3750)) | A native thread in the player's process, not the runtime's, one per launch with a run file, Windows and desktop POSIX | It reads the game's stdout and stderr from a pipe, writes the run file within its bound and queues each line that holds `BOOT_EVENT` for the player. It reads no guest memory and writes nothing the guest reads. The game waits on its own writes only while the player has not taken 256 KiB of queued lines, so a paused guest observes nothing. |
| Game starter (`src/core/nk_platform_posix.c` `posix_game_starter`, [#5756](https://github.com/Jstar269/nakagawa-recomp/pull/5756)) | A native thread in the player's process, not the runtime's, Linux only, started with the first game | It starts each game's process and waits for the next one. A game ends with its launcher through the kernel's parent-death signal, which follows the thread that started the process, so that thread lives as long as the launcher. It touches no guest memory. |
| Check of the player's own files (`src/player/player_state.c` `runtime_hashes`, [#6172](https://github.com/Jstar269/nakagawa-recomp/issues/6172)) | A native thread in the player's process, not the runtime's, one per start of a player with a `runtime-manifest.json` | It reads the files the list names and compares their SHA-256 values with it. No game starts before it has ended. It touches no guest memory. |
| Shown-picture watch (`src/rt/gpu_sdl3vk/sdl3vk.c`, `nk-shown`, [#5856](https://github.com/Jstar269/nakagawa-recomp/issues/5856)) | One native thread, started with the graphics device of an Enhanced or Ace run with VSync on, where the driver has `VK_KHR_present_wait` | It waits for each presented picture to reach the screen and writes the host time to a list under its own lock. The runtime thread takes the list at a paced VBLANK and adjusts how much host time a VBLANK period takes, never what guest time counts. It touches no guest memory, leaves the swapchain before the presenter destroys it, and ends with the graphics device: when the presenter closes, and when the graphics restart, after which a new thread starts with the new device. |
| Texture-scaling workers (`src/rt/gpu_sdl3vk/tex_scale.c`, [#1273](https://github.com/Jstar269/nakagawa-recomp/issues/1273)) | Two native threads, started at the first scaling job of an Enhanced or Ace run with `texscale` on | They scale a host copy of texels the renderer already decoded and write only a host buffer. The runtime thread takes a finished copy at a later texture lookup, so nothing reaches guest memory except through the GE rendering row below, and a paused guest observes nothing. |
| Pipelines made ahead (`src/rt/gpu_sdl3vk/ge_gpu.c`, `nk-prewarm`, [#2578](https://github.com/Jstar269/nakagawa-recomp/issues/2578)) | One low-priority native thread, started by `gegpu_init` in a run with `SR_GPU_PREWARM=1` (off by default) whose saved key list names a pipeline to make; it ends with the list | It only calls `vkCreateGraphicsPipelines`. It reads the device, the pipeline cache, the shader modules, the layouts and the render passes `gegpu_init` made, none of which changes while it runs, and writes each pipeline into its own entry of the list. One atomic state per entry says who has it: a draw takes a finished pipeline or makes its own, and never waits for the thread, though the driver may let the two calls take turns. It touches no guest memory, and a pipeline made ahead draws what one made at the draw does, so a paused guest observes nothing while the thread goes on. `gegpu_shutdown` joins it before it destroys anything the thread reads, after a lost device too, and an exit handler joins it when the run ends by `exit()` (`pipeline-prewarm-exit` of `gpu-coherence-selftest`). Each waits for the one pipeline in the making at most. |
| Special pipelines (`src/rt/gpu_sdl3vk/ge_gpu.c`, `nk-special`, [#4076](https://github.com/Jstar269/nakagawa-recomp/issues/4076)) | One low-priority native thread, started by `gegpu_init` unless `SR_GPU_SPECIAL_PIPELINES` is 0 or 2; it sleeps until a draw state comes for the first time | It only calls `vkCreateGraphicsPipelines`, with what the thread above reads and a pipeline cache of its own. It writes each pipeline into its own entry of a table and touches no guest memory. One atomic state per entry says who makes it and when it is ready. Such a pipeline draws the same pixels as the general one that draws until it is there, so a paused guest observes nothing while the thread goes on. The renderer waits for it only for a state that no pipeline draws yet, on a driver that makes a general one much more slowly. `gegpu_shutdown` joins it before it destroys anything the thread reads, after a lost device too, and an exit handler joins it when the run ends by `exit()` (`special-worker`, `special-first` and `special-exit` of `gpu-coherence-selftest`). Each waits for the one pipeline in the making at most. |
| Side-by-side file opens (`src/core/nk_platform_win32.c` `nk_platform_run_slots`, [#4813](https://github.com/Jstar269/nakagawa-recomp/issues/4813), [#4820](https://github.com/Jstar269/nakagawa-recomp/issues/4820)) | Up to 15 native helper threads, Windows only, while `sr_host_data_prepare` opens 32 or more archives or loose files at game start; joined before it returns. The launcher uses the same call for its source files, in its own process | In the runtime each opens a staged archive and reads its member table into host memory, or opens and closes a loose file, writing only its own result slot. The runtime thread joins them, then mounts the archives in sorted order or publishes the loose index, before the scheduler or any guest thread exists (`src/rt/driver.c`), so there is no guest to observe them. |
| RetroAchievements frame service (`src/core/nk_platform_win32.c`, [#1316](https://github.com/Jstar269/nakagawa-recomp/issues/1316)) | A native thread in the player's process, not the runtime's, Windows only, started when a game is launched with achievements on | At each delivered VBLANK the runtime signals it and waits on the runtime thread (`sched_set_vblank_host`) until it answers, so the guest is stopped while it reads the shared guest memory once for that frame through rcheevos. It writes no guest memory. When the player stops serving, the runtime's next VBLANK sees the stop and turns its hook off. |
| Preemption timer (`src/rt/sched.c`, [#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)) | A native thread, paced runs started by the driver | It sleeps until the earliest timed wait of a thread stronger than the running one runs out, then ends the running slice so the next yield point enters the scheduler. It reads no guest memory and writes only the slice counter and `sr_preempt_due`, which the runtime thread resets at every switch, so a paused guest observes nothing. A yield point counts the slice with a plain load and store, not a locked read-modify-write, and also ends it while `sr_preempt_due` is raised, so a count that overwrites the timer's store still ends the slice ([#3983](https://github.com/Jstar269/nakagawa-recomp/issues/3983)). The timer's thread and the runtime thread that starts it ask the host for high priority. On Windows that needs no privilege; on Linux it means nice -10, which an ordinary session refuses (and which threads the runtime thread creates later inherit when it is granted). A refusal leaves normal priority and is logged once, with its cause. On Windows the runtime thread also joins the Multimedia Class Scheduler Service task "Games" (`AvSetMmThreadCharacteristicsW`), the standard registration for a game's main thread: MMCSS raises it while its window is in the foreground and lowers it once it has used its share of the CPU, so other programs keep running. It needs no privilege, changes neither the process's priority class nor anything persistent, leaves the task while the game is paused and when the run ends, and does not join again when a stop ends the pause; a refusal is logged once, and a thread the system does not take out of the task never joins it a second time. `SR_MMCSS=0` turns it off ([#4275](https://github.com/Jstar269/nakagawa-recomp/issues/4275)). On Linux and Android, when the runtime thread then reads its own nice value back as -10 or lower, it covers a paced wait with one long sleep and a short exact end, in place of SDL's 1 ms steps ([#4668](https://github.com/Jstar269/nakagawa-recomp/issues/4668)); without it the steps end on time more often on a busy host, so they stay. SDL's own answer does not decide: on Android it reports success whatever was granted. |
| Host worker (`src/rt/sched.c` `sched_host_work_*`, [#2361](https://github.com/Jstar269/nakagawa-recomp/issues/2361)) | A native thread, started at the first item of a paced run | It makes a host call that would block the runtime thread: today a `sceIoRead`'s read of the disc image (`io_disc_fetch_run` in `src/rt/hle_io.c`), into a host buffer. It reads and writes no guest memory. The guest thread that asked waits in the scheduler and copies the bytes itself when its wait ends, so a paused guest, whose threads do not run, takes nothing; the read's results, refusals and position are the same call's as without the worker. Under the turbo and deterministic clocks nothing is handed over. |
| SDL audio output (`src/rt/audio_sdl3.c`) | SDL's audio device thread consumes the bound channel streams | The guest reads only the queue depth, on its own calls. A pause stashes each queue and puts back exactly that depth on resume. If the stash fails, the device is paused, so nothing is consumed (`audio-selftest`). The device, and with it SDL's device thread, is opened on the runtime thread by the driver once, before the scheduler runs the guest's first instruction ([#2361](https://github.com/Jstar269/nakagawa-recomp/issues/2361)): the open takes 45 to 92 ms, and no guest call waits on it. In a paced run it follows the scheduler thread's priority raise, so the device thread inherits it where the host passes priority on (Linux); the turbo and deterministic clocks raise nothing. The paced clock starts no later than that raise, so the open's time passes on it before the guest's first instruction: guest time, the VBLANK count and the VBLANK episodes owed start 45 to 92 ms in (3 to 5 VBLANKs), where they started near zero and the same time passed at the first audio call. Under the turbo and deterministic clocks no host time reaches the guest. `SR_AUDIO_DISABLED=1`, `SR_AUDIO_BACKEND=null` (or `none`, `0`, `off`), or `SR_HEADLESS=1` without `SR_AUDIO_BACKEND` opens no device. A run without the scheduler opens the device at its first audio call. |
| Audio dump (`SR_AUDIODUMP`, postmix callback) | SDL's audio device thread | It writes the mixed output to a host WAV file and reads no guest memory. |
| Audio pull reports (each channel stream's get-callback) | SDL's audio device thread | It reads its stream's queue depth and records the size of the device's pulls and whether the channel has been played dry. It reads no guest memory; its results are host atomics, which the guest's audio calls read as they read the queue depth, and a paused guest makes none. |
| Window-hold watch (`src/rt/gpu_sdl3vk/sdl3vk.c` `pump_hold_watch`, [#4335](https://github.com/Jstar269/nakagawa-recomp/issues/4335)) | SDL calls it on whichever thread pushes an event; it acts only on the thread that pumps the window's events, the runtime thread, recorded before the watch is added | Inside a pump, where no guest thread runs, it takes this window's live-resize expose as a report that the window system holds the pump (moving or resizing the window): it marks the pump held and stops the audio device. It reads no guest memory. The scheduler takes the hold out of the guest timeline when the pump returns, on the same thread, so the guest resumes where it stood. The app's background and foreground events, which SDL gives to event watches only, it takes on any thread: it writes their kind and time to a locked record and does nothing else, and the runtime thread's next poll acts on it ([#5929](https://github.com/Jstar269/nakagawa-recomp/issues/5929)). Any other event another thread pushes changes nothing (the held-pump watch and app-edges checks of `gpu-capture-selftest`). |
| Asynchronous file I/O (`sceIoReadAsync` and related calls) | The runtime thread | A request completes in `io_async_dispatch_tick`, which runs at guest syscall entry and counts syscalls, not host time. A paused guest makes no syscalls. |
| Media decode (ATRAC3+, H.264, MP3) | The runtime thread, inside the guest's decode call | Nothing runs between calls. |
| GE thread (`src/rt/ge_thread.c`, [#4276](https://github.com/Jstar269/nakagawa-recomp/issues/4276)) | A native thread, only with the developer switch `SR_GE_THREAD=1` in a paced run, started at the first display list | It runs a list's commands: it reads guest memory the list names, writes the pictures and transfers the list makes, and records and submits the renderer's Vulkan work. The runtime thread waits for it before it reads or writes VRAM, presents, delivers a VBLANK's host work or answers a sceGe call that could tell, so the GE has one owner at a time ([The GE thread](#the-ge-thread)). A pause waits for it before the overlay's first frame, and no list starts while paused; a completion that is ready then is delivered after the resume. |
| GE rendering and readback (`src/rt/gpu_sdl3vk/ge_gpu.c`) | The host GPU | Results reach guest memory only through the read barrier the runtime thread takes before a guest read or a present. Its timing changes when bytes are copied, never what the guest reads. |

Two source guards in `tools/test_sched_invariants.py` keep this table complete. One fails when a
native thread creator appears outside the ad hoc relay DNS resolver, keyboard, diagnostic-stream, Android output-pump, game-starter, texture-scaling, GE-thread, pipeline-prewarm, shown-picture watch, Windows platform and scheduler files, or a third one in the scheduler's (it has the preemption timer and the host worker), in the renderer's (the pipelines made ahead and the special ones) or in the Windows platform's (the frame service and the file opens). The other fails when a host callback
entry appears that is not listed above: SDL audio, timer, event-watch and dialog callbacks, OS
thread pools, waits, timers, completion routines, and Media Foundation work queues. Before new
host work is added, its row must say how a paused guest is kept from observing it.

### The GE thread

With `SR_GE_THREAD=1` (a developer switch, off by default) a display list's commands run on a host
thread of their own (`src/rt/ge_thread.c`) while the guest goes on. The list table, the callbacks
and every value a sceGe call returns stay on the runtime thread (`src/rt/hle_ge.c`).

- **One owner.** `ge.c`, the renderer behind it and the memory a list touches belong to one thread
  at a time. `ge_thread_gate` (`src/rt/ge_shared.h`) stands at each place where the runtime thread
  reads or changes them, and returns once the GE thread has stopped. While it owns the GE,
  `g_sr_vram_read_pending` stays set, so every CPU access to VRAM takes the checked path, where the
  gates are.
- **Data cache.** A valid range or inline cache line waits for the GE once (`cache`). For RAM the
  renderer then gets one write notice. If the range touches VRAM, even through an uncached alias,
  it gets none. The stores already reported those writes.
- **Order.** One list is in flight at a time. A sync call, a new enqueue, break, continue, dequeue,
  unset callback and `sceGeGetCmd` first wait for it and do everything the synchronous path does
  after a run (`ge_async_collect`). A list no call asks about is collected by the scheduler as a GE
  interrupt, the source the `SR_GE_TIMING` model's completions already use. So signal and finish
  callbacks run in list order. A stall address for the list in flight joins a queue instead: the
  thread runs to each address in turn, as the synchronous calls would. The queue holds 64; a call that
  finds it full waits for room, and stronger guest threads run meanwhile.
- **Signals during an interrupt (#6341).** SUSPEND and CONTINUE callbacks wait for the handler to
  return. A list waiting only for its signal reads as drawing (2). A real stall reads as stalled (3).
  SUSPEND holds the next command until the callback returns. CONTINUE can reach the next SIGNAL or
  FINISH first. This applies the mask results in `PSP-GE-SIGNAL-002` and the non-nesting examples in
  `PSP-HLE-INTR-002` to VBLANK. That combination still needs a PSP recording.
- **What differs.** A finish callback runs after the call that enqueued its list, not inside it.
  Ordinary RAM loads and stores have no gate. Without a sync, a guest that rewrites a list's vertices,
  texels or commands or reads what a transfer writes to RAM races the GE, as it presumably does on a
  PSP (inferred, not measured). A list held at a SIGNAL for its handler has drawn only up to there
  when a VRAM access's wait ends.
- **Where it stays off.** The turbo and deterministic clocks, so replays and recordings keep the
  synchronous path, and the diagnostics [DEBUGGING.md](DEBUGGING.md) names. A build without SDL3 has no
  host thread and says so.

## Environment Variables

The runtime has many diagnostic and behavior switches. This table is intentionally a selected
architecture-level subset; `docs/DEBUGGING.md`, `tools/nk_manager.ps1`, and the implementing source are
the maintained references for exact behavior.

| Variable | Values | Purpose |
| --- | --- | --- |
| `SR_MMCSS` | unset, empty, `1` / `0` | Windows, paced runs: unset, empty or `1` = the runtime thread joins the MMCSS task "Games" while the game runs. A game that needs more than three quarters of a core leaves it, and joins again after at least five seconds, once it needs less than two thirds; `0` = it does not. Any other value is logged once and leaves it out ([#4275](https://github.com/Jstar269/nakagawa-recomp/issues/4275)) |
| `SR_NOVBPACE` | unset, empty, `0` / `1` | Vblank pacing mode: unset, empty, or `0` = paced (default); `1` = turbo. Other values fail closed |
| `SR_DETERMINISTIC_CLOCK` | unset, empty, `0` / `1` | Deterministic guest clock: `1` = on; unset, empty or `0` = off (paced, or turbo with `SR_NOVBPACE=1`). `1` with `SR_NOVBPACE=0` and other values fail closed |
| `SR_DETERMINISTIC_SLICE_US` | `1`..`100000` | Guest microseconds the deterministic clock charges per scheduler boundary (default 100). Other values fail closed |
| `SR_PAUSE_SCRIPT` | `<vcount>:<host_ms>[,...]` | Test-only scheduler pause source for showcase checks. Append `:user` to exercise an interactive refusal; malformed values fail closed |
| `SR_GPU_GE` | `0` / `1` | Software vs Vulkan GE path |
| `SR_GPU_TNL` | unset / `1` | With the Vulkan GE path, transform, skinning, fog and diffuse lighting of eligible transform-mode triangle draws run in the Vulkan vertex shader, with the same bits as ge.c's T&L ([#318](https://github.com/Jstar269/nakagawa-recomp/issues/318)), on a device that keeps fp32 subnormals in shaders (`shaderDenormPreserveFloat32`; elsewhere ge.c keeps T&L); any other value keeps ge.c's T&L |
| `SR_GPU_LOG` | present/unset | GPU diagnostics where implemented |
| `SR_VIDEO` | e.g. `gdi` | Select host fallback video path |
| `SR_PRESENT_SCALING` | `sharp` (default) / `integer` / `bilinear` | How the Vulkan presenter scales game frames into the window: sharp bilinear (nearest to the next integer multiple, then linear), the largest integer multiple letterboxed, or plain linear; an exact integer fit is a nearest blit in every mode ([#1129](https://github.com/Jstar269/nakagawa-recomp/issues/1129)). The player's Settings set it |
| `SR_PRESENT_UPSCALE` | `off` (default) / `fsr1` | The presentation upscaler: with `fsr1` the Vulkan presenter scales the shown picture to its place in the window with AMD FidelityFX Super Resolution 1 (EASU, then RCAS sharpening; `src/rt/gpu_sdl3vk/fsr1_pass.c`, the FidelityFX SDK v2.4.0 MIT headers in `third_party/fidelityfx_sdk/`) in place of `SR_PRESENT_SCALING`'s filter, on every frame the presenter shows except movie frames while `SR_MOVIE_UPSCALE` is on. Presentation only: the guest's frame, guest VRAM and captures are untouched. Used only when the picture is enlarged |
| `SR_MOVIE_UPSCALE` | `off` (default) / `fsr1` / `anime4k` | The movie upscaler, for frames the CPU presents (decoded movies; every frame when the software GE draws) and GE frames that show a decoded movie (movie provenance, `src/rt/ge_shared.h`, #2111): `fsr1` scales them with FSR 1 as `SR_PRESENT_UPSCALE` does, and `anime4k` first doubles them once or twice with Anime4K's CNN x2 (M) upscaler (`src/rt/gpu_sdl3vk/anime4k_pass.c`, the MIT shader in `third_party/anime4k/`), then takes them to the window's size with FSR 1 unless the doubled picture already is that size. It overrides `SR_PRESENT_UPSCALE` for those frames. Presentation only: the decoded movie, the guest's frame, guest VRAM and captures are untouched. Used only when the picture is enlarged |
| `SR_HDR` | `off` (default) / `80` to `500` | In an Enhanced or Ace run on a display that offers HDR10, the window's SDR picture encoded for an HDR10 swapchain with white at this many cd/m2 (`src/rt/gpu_sdl3vk/hdr_pass.c`). Captures and recordings stay SDR. The player's HDR output part sets it ([contract](ENHANCEMENT_CONTRACT.md#1027-hdr-output), [#2298](https://github.com/Jstar269/nakagawa-recomp/issues/2298)) |
| `SR_PICTURE` | `off` (default) / `name=percent` parts with commas between them | In an Enhanced or Ace run, the brightness, contrast, saturation, gamma and glow of the game's picture in the window (`src/rt/picture_controls.h`, `src/rt/gpu_sdl3vk/picture_pass.c`). Captures and recordings keep the game's own colours. The player's Color tab sets it ([contract](ENHANCEMENT_CONTRACT.md#1030-picture-controls-brightness-contrast-saturation-gamma-glow), [#2580](https://github.com/Jstar269/nakagawa-recomp/issues/2580)) |
| `SR_LOW_LATENCY` | `off` (default) / `on` / `measure` | In an Enhanced or Ace run with VSync on, `on` skips one present for each frame that stays queued for the display, found with `VK_KHR_present_wait`; `measure` counts the queued frames and skips none. The player's Low latency part sets it ([contract](ENHANCEMENT_CONTRACT.md#1026-low-latency), [#2299](https://github.com/Jstar269/nakagawa-recomp/issues/2299)) |
| `SR_LAUNCHER_DISPLAY_BOUNDS` | `<x>,<y>,<w>,<h>` or empty | Desktop bounds of the display that holds the launcher window, set by the launcher. The game window, windowed or fullscreen, opens on the display that contains the centre of that rectangle; empty, malformed or off-screen values use the primary display, and the last two are reported on stderr |
| `SR_FBSNAP` | positive integer | Rotating PPM snapshot interval |
| `SR_HLELOG` | present/unset | HLE dispatch diagnostics |
| `SR_HLE_DIAGNOSTICS` | present/unset | Retained title-scoped HLE diagnostic reads; requires the validated HST code-generation profile |
| `SR_SYSLOG` | present/unset | System-call diagnostics |
| `SR_THLOG` | present/unset | Scheduler/thread diagnostics |
| `SR_BLOCKLOG` | present/unset | Blocking/basic diagnostic output where consumed |
| `SR_IOLOG` | present/unset | Filesystem/I/O diagnostics |
| `SR_AUDIOSTAT` | present/unset | Audio queue and drift telemetry (`AUDIOSTAT_LEAD`) |
| `SR_AUDIO_DISABLED` | `1` | Use the null audio backend; `SR_AUDIO_BACKEND=null\|none\|0\|off` does the same, `dummy` selects SDL's dummy driver |
| `SR_MSGLOG` | present/unset | Bounded message-pipe diagnostics |
| `PSP_VFPU_TABLES` | path | Override VFPU lookup-table directory |
| `PSP_ISO` | path | Private ISO path where a route consumes it |
| `SR_MEMSTICK` | path | Canonical host Memory Stick root shared by ordinary `sceIo*` `ms0:` I/O and savedata (default `memstick/`). Point it at a folder on the computer, never at a real Memory Stick, an SD card or a network drive |
| `SR_SAVES_CLAIMS` | path, unset or empty | The saves claims record, `<saves>/.nakagawa-claims/<DISC_ID>.json`, set by the launcher ([#2744](https://github.com/Jstar269/nakagawa-recomp/issues/2744)). The runtime records in it, names only, each savedata game name of a save the game wrote (a write mode that succeeded; never a name it only read, listed or sized) and each file it creates on `ms0:` outside `PSP/SAVEDATA`, under its new name once the game renames it or a folder above it, rewriting the record only when a name appears or changes (`src/rt/hle_data.c`, `src/core/nk_memstick_layout.h`). Unset or empty records nothing. A newer or damaged record is never replaced, and a failure is one named note on stderr (`SAVES_CLAIMS_NEWER`, `SAVES_CLAIMS_DAMAGED`, `SAVES_CLAIMS_WRITE_FAILED`, ...) that names no path or save; the guest's call returns what it would without the variable |
| `SR_FSDIR` | path | Legacy flat `fs/` source for one-time read-open import into the unified Memory Stick root (default `fs/`) |
| `SR_HOST_TIME_ZONE` | `<minutes>,<0\|1>` | The host's standard offset from UTC and whether daylight saving is on now, set by the launcher; adopted as the console's time zone only on the first run, when the registry overlay does not exist yet or is invalid (the invalid file is moved to `system.json.corrupt`), never over an overlay that cannot be read (#1382) |
| `SR_SYSTEM_REGISTRY` | path | Per-user overlay file of the virtual PSP system registry that `sceRegFlush*` writes (default `registry/system.json` in the per-user data directory) |

Many legacy Boolean diagnostics are enabled by **presence**, so setting them to the literal string
`"0"` may still enable them. Remove/unset such variables to disable them. Value-parsed switches
such as `SR_GPU_GE`, numeric settings such as `SR_FBSNAP`, and the `SR_DEBUG` bitmask are separate
cases. The manager profiles clear stale variables before launching and are safer than accumulating
manual environment state.

## Debug Framework

`src/rt/debug.h` / `debug.c` provide the central `SR_DEBUG` bitmask categories:

| Bit | Hex | Category | Description |
| --- | --- | --- | --- |
| 0 | `0x01` | `SR_DBG_MEM` | Memory access/watch diagnostics |
| 1 | `0x02` | `SR_DBG_HLE` | HLE diagnostics |
| 2 | `0x04` | `SR_DBG_SCHED` | Scheduler/thread diagnostics |
| 3 | `0x08` | `SR_DBG_GE` | GE/graphics diagnostics |
| 4 | `0x10` | `SR_DBG_INPUT` | Input diagnostics |
| 5 | `0x20` | `SR_DBG_FS` | Filesystem/I/O diagnostics |
| 6 | `0x40` | `SR_DBG_VIDEO` | Display/framebuffer/vblank diagnostics |
| 7 | `0x80` | `SR_DBG_MISC` | Miscellaneous subsystem diagnostics |

Example:

```powershell
$env:SR_DEBUG = "0x03"  # memory + HLE
```

The memory-watch and crash-reporting facilities are described in `docs/DEBUGGING.md`.

## Where to Look When Something Breaks

| Symptom | Start here |
| --- | --- |
| Pipeline/codegen failure | `tools/prxload.py`, `tools/imports.py`, `tools/analyze.py`, `tools/codegen.py` and the first failing command |
| Native compile/link failure | Makefile output, exact compiler/linker command, UCRT64/SDL3/Vulkan SDK availability |
| Unknown NID | `src/rt/hle.c`, import manifest/audit tools, `SR_HLELOG` diagnostics |
| Translation mismatch | `tools/codegen_gate.py`, `tools/funcdiff_cmp.py`, reference interpreter |
| Renderer mismatch | software/Vulkan A/B snapshots plus `tools/ppmdiff.py`; use an external oracle before claiming PSP correctness |
| VFPU mismatch | `src/rt/vfpu_interp.c`, generated VFPU tests, pinned tables, reference behavior |
| Scheduler deadlock/wait issue | `src/rt/sched.c`, callback/wait tests, `SR_THLOG`/targeted diagnostics |
| Repeated/infinite guest execution | identify owning guest thread and PC first; repair the missing semantic/control-flow cause rather than adding a loop cap |
| No presented frame | inspect GE/presentation diagnostics and the first upstream failure that prevents valid draw/present work |
