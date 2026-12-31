# Title-driven code-generation plan

`tools/title_codegen_plan.py` defaults to a read-only bridge between the public
title manifest and the existing `prxload.py`, `codegen.py`, and `imports.py`
command lines. Plan mode prints deterministic JSON and does not execute commands
or modify the manifest. The explicit `--package` action runs the existing
two-phase Make build and writes a local `package.json` plus `build-report.json`;
it keeps executable, module, and PSP-header paths as CLI bindings.

With `--manager-plan`, the same validated configuration produces a bounded,
versioned manager/build contract. `tools/nk_manager.ps1` consumes that contract from
`-TitleManifest`, defaulting to `assets/titles/synthetic.json` when omitted.
The manager contract contains title semantics, a protected-contract digest, and
private-binding requirements, not absolute private paths or command strings.

## Ownership

There is one owner for every title-derived value:

```text
title manifest  ->  title_manifest.validate_manifest  ->  validated manifest
                ->  title_codegen_plan.build_manager_plan  ->  canonical plan
                ->  title_manager_plan.ps1  ->  Make variables + analyzer seam
                ->  codegen.py / analyze.py
```

The planner is the only place a manifest becomes build configuration on the
manager path. PowerShell
adapts that plan to a process invocation and re-derives nothing of its own: it
checks that each build-facing projection (`make.*`, `environment.*`) follows from
the plan's own semantic fields, then pins the selected title `tools/nk_manager.ps1`
orchestrates. Make consumes explicit values and contributes no title-specific
defaults.
A manifest-less direct Make invocation bypasses the planner and its protected
digest entirely; it is an explicit non-canonical escape hatch, not a second
title contract. The planner default is the single authority for the chunk-size
default (`funcs_per_chunk`); the matching Make, manager, and codegen fallbacks
must agree with it rather than define it.

The compiled runtime is a second consumer of the same validated configuration, on
its own branch of the same ownership chain:

```text
title manifest  ->  title_manifest.validate_manifest  ->  validated manifest
                ->  title_runtime_config.py  ->  build/<game>/sr_title_config.h
                ->  src/rt/title_config.c  ->  SrTitleRuntimeConfig
                ->  src/rt/driver.c, src/rt/sched.c
```

`tools/codegen.py` is deliberately **not** on that branch: runtime configuration is
owned by the manifest and its generator, so a runtime binding needs neither a guest
executable nor generated retail C to exist. See
[Runtime title configuration](#runtime-title-configuration).

Executable spans follow the same rule. `analyze.py` has no built-in span: an extra
executable span is title configuration and reaches the analyzer only as an explicit
argument. `TITLE_EXTRA_SPANS` is read at CLI entry points only, and only for the
primary image, so a rebased extra guest module can never inherit another module's
span. Make passes sorted pairs as `--extra-span=LO,HI:LO,HI` rather
than a recipe environment prefix, which keeps the binding working when Make falls
back to `cmd.exe`. If both an option and an environment value are present and they
disagree, the run fails closed.

## Private code patches

For a separate host build, add `--cheat-patch patch.ini` to
`python tools/title_codegen_plan.py manifest.json --package --game-elf selected.elf --output-dir build/variant`.
Use an empty output folder. Keep the file and the build private. Start the resulting runtime
with `SR_CHEATS=1`. The patch counts as one cheat for the whole run. Use the original package
to play without it. The player refuses a patched package in the authentic folder.

Start line one with `# sha256`, a space and the 64 lowercase hex digits of the decrypted ELF's SHA-256.
Follow it with one `_C1 name` and its CWCheat `_L 0xAAAAAAAA 0xBBBBBBBB` lines. Type C checks
a stock word for equality. Type 2 replaces a word. The low 28 address bits count from
`0x08800000`. All checks read the original loaded words. A mismatch, button condition,
unsupported form or ambiguous write refuses the build with `PACKAGE_CHEAT_REFUSED`.

Only aligned, file-backed code words qualify. Declare each cave outside the text section in
the manifest's `executable.extra_executable_spans` as a `start` and an exclusive `end`.
Use the addresses after loading. For a relocatable module use the PSP base `0x08804000`
or a base of zero. Each span must fit in one load segment's file data.
The planner patches a private copy before analysis and image generation. The cache key covers
the original and patched digests and the spans. The original file stays unchanged.

## Protected digest

`compute_protected_digest()` hashes the *validated, canonically serialized*
manifest with the free-text `notes` field removed, and the result travels in the
plan as `protected_digest`. Because validation normalizes ordering, numeric types,
and optional fields first, the digest depends on meaning alone: key order,
indentation, and line endings cannot move it, a notes-only edit cannot move it, and
any operative change does. Unknown fields are rejected by validation rather than
excluded from the digest, so nothing operative can travel unprotected.

The manager re-derives the digest from the manifest on disk immediately before
spawning Make and refuses to build when it no longer matches the plan, closing the
window between planning and execution. Print it directly with:

```powershell
python tools/title_codegen_plan.py assets/titles/synthetic.json --print-protected-digest
```

Private workspace bindings remain explicit:

```powershell
python tools/title_codegen_plan.py assets/titles/hst-ucus98701.json `
  --game-name=hst `
  --game-elf=place_game_here/EBOOT.elf `
  --build-dir=build/hst `
  --module-dir=place_game_here/EXTRACTED/decrypted `
  --psp-header=place_game_here/EXTRACTED/PSP_GAME/SYSDIR/EBOOT.BIN `
  --profile=hst
```

The resulting plan reproduces the current HST base, entry, PSP-header policy,
module names and load addresses, analyzer span, and codegen profile. Paths are
normalized for deterministic output but are not resolved or checked for existence.

The package action uses that same plan and builds into a dedicated untracked
directory. See [Runtime Packaging Architecture](RUNTIME_PACKAGING_ARCHITECTURE.md)
for its command, package schema, compiler report, and fail-closed semantic-boundary
records.

Manifests may declare `codegen_profile` (`hst` or `none`); when present it is
authoritative and an optional `--profile` must match it. A manifest without that
field still requires an explicit `--profile`. Optional guest PRXs are excluded
unless selected with `--include-optional-module=<name>`.

The optional `runtime_contract` is the Wave-1 core/profile boundary. Version
`psp-core-v1` owns PSP semantic capabilities; `profile_id` selects title policy;
all HLE dispositions require an explicit reason and evidence class; and
`unknown_capability_policy` is fixed to `fail-closed`. The profile cannot add a
silent semantic override, and `enhancements.enabled_by_default` is separate from
core acceptance. Existing HST manifests remain valid without this field while the
manager continues to use its legacy, privately bound path; migration is additive,
not a production switch.

The two public synthetic manifests also carry `profile_zero`, which points to the
shared source-owned PSPDEV/PSPSDK fixture and a portable Make build path. Every
implemented acceptance case names `profile-zero-e2e`, which loads the fixture
built from the fixture source and byte-checked against the committed
`tests/fixtures/profile_zero/prebuilt/SHA256SUMS` (by the profile-zero steps of CI's `guest_fixtures` job, or
locally whenever PSPDEV is installed), validates
ProgramImage and AOT package outputs, launches the headless production runtime,
and asserts the seven declared source-shape, dispatch, and helper cases. The
manifests are runnable only while every case is implemented and has a proving
gate; missing host runtime build dependencies (Vulkan SDK/SDL3) make the gate
report SKIP with the printed reason, while a missing PSPDEV toolchain does not.

Current fail-closed limits are deliberate:

- the manifest accepts up to 64 disjoint extra executable spans with exclusive ends;
- the analyzer refuses extra spans for an image moved by `GAME_BASE` outside the
  [private code patch](#private-code-patches) route; and
- only the generator's current `hst` and `none` profile choices are accepted.

The manager adapter is deliberately fail-closed: this slice accepts only the
HST manifest (`assets/titles/hst-ucus98701.json`) for HST manager actions, and it rejects unsupported plan
versions, unknown plan fields, malformed digests, projections that disagree with
the plan's semantics, a manifest that changed after planning, missing required
private bindings, and unsupported span/profile configurations before Make runs.
This does not make the runtime general-purpose or prove a private HST build or
route.

`assets/titles/pspdev-phase5.json` is one of three materially different
source-owned fixtures (with `synthetic.json` and `synthetic-title2.json`;
PSPDEV/PSPSDK sources in `tests/fixtures/pspdev_phase5`) driven through the same
planner; see `tools/test_title_pspdev_phase5.py`. The adapter's own contract is
covered by `tools/test_title_manager_adapter.py` and the digest by
`tools/test_title_protected_digest.py`, all using public manifests only.

## Runtime title configuration

Until this slice the native runtime carried five guest addresses of its own: a
module-start fallback entry in `driver.c`, and a worker entry, a launcher entry, and
a VBLANK frame/vsync counter pair in `sched.c`. Those were title data compiled into
generic code, so every build of the runtime behaved as though one particular title
were loaded. They are now optional, validated *bindings*.

### The manifest block

`runtime_bindings` is one narrow optional block. Every field is individually optional
and every field is a guest address:

| Field | Consumed by |
| --- | --- |
| `fallback_entry` | `driver.c` when the image entry is not compiled |
| `worker_thread_entry` | `sched.c` worker role capture and create-reuse |
| `launcher_thread_entry` | `sched.c` launcher role capture (the priority demotion is retired, #363) |

`vblank_frame_counter_addr` and `vblank_vsync_counter_addr` are retired (#643): a delivered
VBLANK writes no guest memory, and manifests declaring them are refused.

Validation fails closed on an unknown field, a retired field, a non-integer or
out-of-range address, a misaligned address, an explicit zero (the runtime's "not
configured" value, so a configured zero would be ambiguous), and equal worker and
launcher entries. Omitting the block entirely is valid and configures nothing.

The block may name addresses and roles. It cannot redefine a PSP semantic: what a
worker entry or a launcher role *means* stays in the
runtime, and a binding only decides whether — and where — that meaning applies.

### Typed collections

No collection remains. A collection named a *set* of sites rather than one address; there
were two, and #363 retired both:

- the forced-completion collection, because the runtime never reports a dispatch target as
  a completed walk;
- `dispatch_aliases`, which made a computed call to one address enter the body registered
  at another. No title declared an alias once Hot Shots Tennis dropped its own, so the
  collection, its generated macros, its accessor and the lookup in `dispatch()` were
  deleted. A transfer to an address with no registered body is an ordinary dispatch miss.

A manifest that still names a retired runtime-binding field, `dispatch_aliases` included
(`DISPATCH_ALIAS_RETIRED`), fails with that field's named migration error in both
validators, whether the field appears under `runtime_bindings` or in
`required_runtime_bindings`. The JSON schema does not list the field, so it refuses it as
an additional property.

`src/rt/title_config.c` sizes the generated guest-module array from the list rather than
from the declared count, and `_Static_assert`s the two against each other. A count larger
than its list would otherwise zero-pad the array. Deriving the size from the initializer
makes that disagreement a compile error instead.

### The generic runtime interface

`src/rt/title_config.h` declares one small typed interface:

```c
typedef struct SrTitleRuntimeConfig { unsigned valid; uint32_t ...; const char *source_id; }
    SrTitleRuntimeConfig;

uint32_t sr_title_config_fallback_entry(void);          /* 0 when unconfigured */
int      sr_title_config_is_worker_entry(uint32_t entry);
int      sr_title_config_is_launcher_entry(uint32_t entry);
int      sr_title_config_vblank_counters(uint32_t *frame, uint32_t *vsync);
```

The predicates answer 0 for *every* entry when the corresponding binding is absent, so
an unconfigured build cannot match a role by accident, and there are no per-title
preprocessor branches anywhere in the runtime. `src/rt/title_config.c` is the only
translation unit that sees the generated artifact; its include path stops at that one
Make rule rather than entering `CFLAGS`.

### The generated artifact

`tools/title_runtime_config.py` emits `build/<game>/sr_title_config.h`. It reads the
manifest and nothing else — no guest executable, no analysis product, no generated
retail C — so `make runtime-objects` with no title inputs at all still builds and
produces the generic configuration in which every optional binding is disabled:

```bash
mingw32-make GAME_NAME=generic runtime-objects
```

A title configuration is supplied with `TITLE_MANIFEST=<path>` (the HST manager passes
the same validated manifest it plans from):

```bash
mingw32-make GAME_NAME=generic runtime-objects TITLE_MANIFEST=assets/titles/synthetic.json
```

The artifact's digest is bound into `RUNTIME_PROFILE_HASH`/`RUNTIME_PROFILE_STAMP`, so
changing a title binding changes the runtime profile and invalidates the stale runtime
objects rather than relinking them silently. The generated header also carries a schema
version that `title_config.c` refuses to compile against if it does not recognise it.

### Evidence

`make sched-selftest` builds the *same* scheduler source three times, against three
generated configurations, and runs all three. It is deliberately title-neutral: it uses
its own generated configurations regardless of `GAME_NAME`, so the gate never depends on
which title the tree happens to be building.

| Flavour | Configuration |
| --- | --- |
| `generic` | no manifest; every binding disabled |
| `fixture-a` | `assets/titles/pspdev-phase5.json` |
| `fixture-b` | `assets/titles/synthetic.json` |

The two public fixtures carry deliberately disjoint source-owned addresses. Each build
asserts that the scheduler acts at its own configured addresses and that every other
candidate address — the other fixture's, and the five values the runtime used to
hardcode — claims no role, is never reused, keeps its declared priority, and never has its counter
word written. The generic build asserts that of all of them. This is production-helper
(tier-2) evidence: the real `sched_create_thread` and `deliver_vblank` run, but the
scheduler world is a white-box test fixture rather than a title route.

The same matrix pins the role-UID model. The generic build allocates threads until the
pool actually produces the historical launcher UID `0x111` and the historical worker UID
`0x114`, then asserts each is an ordinary thread: it holds no role and is not reused as a
worker. The fixture builds assert the complement — the configured entry
captures whatever UID the allocator gave it (with the pool deliberately advanced first, so
the capture cannot be explained by the number), and only that UID receives role treatment.
Root capture and the "UID 0 is never a role" rule are asserted in every build.

`driver.c`'s use of `sr_title_config_fallback_entry()` is covered by source-shape checks
plus the generic build's assertion that the accessor returns 0; exercising the fallback
itself needs generated code and is not asserted here.

`tools/test_title_runtime_config.py` covers the validator's fail-closed rules, the
generator's determinism, and a source-shape check that no generic runtime source still
names one of the retired addresses.

`make dispatch-isolation-selftest` is the gate for `dispatch()`. It drives the **real**
`dispatch()` entry point — `tests/native/dispatch_isolation_selftest.c` includes `recomp.c` —
and reads its verdict from the resulting `CpuState`, which distinguishes the outcomes
cleanly: the null-call policy hook is `v0 = 0, pc = ra`, and an ordinary miss is
`v0 = 0, pc = pc + 8`. It asserts that the addresses generic dispatch used to hardcode,
the retired alias and forced-completion sites included, are ordinary traffic.

It builds the generic configuration only. `dispatch()` reads no title configuration
since #363 deleted the alias collection, so a build against a title fixture would behave exactly
as the generic build and prove nothing; the selftest refuses such a build by name.
`DispatchReadsNoTitleConfiguration` in `tools/test_title_runtime_config.py` fails when
`src/rt/recomp.c` reads title configuration again. That change must bring back the
`generic`/`fixture-a`/`fixture-b` builds, with a test that its binding acts only where the
build's own configuration names it.

This is production-helper (tier-2) evidence: `dispatch()` is the real function, but the
`CpuState` and the registered bodies are a test fixture rather than a title route.

The source-shape census in `tools/test_title_runtime_config.py` deliberately excludes the
selftest, which must name those addresses to prove they are inert, and separately asserts
that it still does — otherwise the numbers could vanish from the tree along with the
proof. That census is a literal-text scan over a fixed list of numbers in a fixed list of
files: it catches a reintroduced literal, which is the realistic regression, and makes no
claim about arbitrary C.

### Thread roles are outcomes, not configuration

A configured *entry* is title configuration. The *UID* a thread receives is not: it comes
from the kernel object pool, which hands out `0x110`, `0x111`, … in allocation order. The
scheduler records whichever UID the thread that took a role happened to receive.

That distinction is load-bearing because any role UID is also an ordinary UID. The role
globals used to start at the historical HST allocation (`0x110` / `0x114` / `0x111`), so
before any capture they were live comparison values: in a build with **no** launcher
binding, an ordinary thread allocated `0x111` would match `uid == g_launcher_uid` and
inherit launcher-only treatment — it would seed `g_master_reent` for every later thread,
skip guest reent registration, and keep an uninitialized reent. The role bindings this
document describes did not fix that on their own, because the defect was in the *default*,
not in the binding.

Roles therefore start **uncaptured**, represented structurally as `SR_ROLE_UID_NONE`
(`src/rt/recomp.h`), a value `sr_alloc_uid()` never returns:

| Role | Captured when |
| --- | --- |
| root | the first thread is created |
| worker | a thread is created at the configured worker entry |
| launcher | a thread is created at the configured launcher entry |

Every role *question* goes through a fail-closed predicate — `sched_uid_is_root()`,
`sched_uid_is_worker()`, `sched_uid_is_launcher()`, `sched_current_is_worker()`,
`sched_current_is_launcher()`. They answer 0 while the role is uncaptured, and they never
accept UID `0`, which is PSP's "current thread" / "no current thread" value rather than a
thread identity. Reading the number itself (a diagnostic label, a table key) still goes
through `sched_root_uid()` / `sched_worker_uid()` / `sched_launcher_uid()`, which may
return `SR_ROLE_UID_NONE`; `sched_role_uid_captured()` tests that.

`tools/test_sched_invariants.py` holds the shape down: no role global may be initialized
to an allocatable value, and neither `sched.c` nor `hle.c` may compare a UID against a
role global or accessor directly.

### HST

HST's real values live only in `assets/titles/hst-ucus98701.json` (see the
titles README) and reach the build through `tools/nk_manager.ps1 -TitleManifest` (or `TITLE_MANIFEST=` on a
direct Make line). They are deliberately not encoded in the `Makefile`, in `src/rt`, or
in any other checked-in manifest.

A build that explicitly identifies itself as HST (`GAME_NAME=hst`) but supplies no
`TITLE_MANIFEST` **fails closed** with an actionable message rather than producing an HST
executable with every binding disabled. The refusal is attached to the generated
configuration artifact, so it fires exactly when a runtime object would be built and not
before: `compiler-info`, `clean`, and `distclean` still work, the game-input-free
selftests build against a title-neutral configuration of their own, and a generic
`runtime-objects` build still needs no title input at all.

That refusal is a recipe line, so it only fires when Make decides to run the recipe --
and until the title-config identity stamp existed, an incremental build often did not.
Dropping `TITLE_MANIFEST` from a directory that already held a title-bound header left
that header newer than every remaining prerequisite, so Make reported the artifact up to
date, skipped the refusal, and recompiled `title_config.o` against the previous title's
bindings while `RUNTIME_PROFILE_HASH` recorded the generic digest. The reverse transition
was worse in practice: a manifest older than an existing generic header produced a build
whose profile claimed the title's digest and whose compiled configuration bound nothing.

The generated header therefore depends on `$(TITLE_CONFIG_STAMP)`, a file named by a
content-addressed identity of the *effective* configuration -- `TITLE_CONFIG_DIGEST` plus
the HST-unbound state, which shares the generic digest but must never reuse another
build's header. The stamp deletes the header it supersedes and is `-include`d with the
other profile stamps, so Make restarts and sees the deletion before judging freshness;
"absent" decides what "newer" cannot when a regeneration lands inside one filesystem
timestamp tick. An unchanged configuration regenerates nothing, and touching a manifest
without editing it is not a new configuration, because the identity is derived from
content.

## Profile isolation

The generator's invariant is that **a guest address must never change what
`--profile=none` emits**. Generic implementation may be core; the binding of a
numeric address to a semantic is title-owned. Every HST-specific translation in
`tools/codegen.py` — the address-specific custom stubs (`tools/codegen_hst_stubs.py`), `HST_SIMPLE_STUBS`,
`GUEST_PATCHES`, the `HST_RESUME_OWNERS` entry roles, and the `_SV_SPECIAL`
`--static-verify` exclusion — is therefore reachable only when
`profile == "hst"`. The MEMSET and ARRSHIFT loop fast paths, the `GUEST_ABORT` exit and the
four stand-alone `_SV_SPECIAL` entries were retired under #363: those guest loops and the
title's `abort()` translate as written under every profile. The six callable entry roles
(`HST_MANUAL_CALLABLES`) were retired under #363 as well: a leaf entered only through a
pointer is an analyzer entry under every profile, so no profile adds a callable entry, and
an address the profile used to name gets the role the image gives it. The three resume
entries in `HST_RESUME_OWNERS`, each with the function that owns it, are the entry roles the
profile still names.

`tools/test_codegen_profile_isolation.py` proves this differentially rather than
by sampling output strings. Its synthetic ET_EXEC carries two byte-identical
copies of every body: one at the HST guest address and one at a control address
outside every HST table. Under `--profile=none` the two emitted functions must
be identical after normalising each against its own start address, so any
surviving address-coupled site — named in that file or not — makes the pair
diverge. The same run under `--profile=hst` must make every pair *differ*, which
is what keeps the equality above from passing vacuously.

Entry-role and `--static-verify` couplings do not appear in function text and
are asserted directly against `build_entry_catalog` and `sv_plan`.

A static census re-derives the gate inventory from `codegen.py`'s AST. Its scope
is one declared grammar: inside an emitter function, an `if` comparing
`addr`/`a`/`start` with `==` or `in` against either an integer literal or a bare
name. Within that grammar it is complete — a literal of any magnitude must be
`hst_profile`-gated and must have a specimen body, and a named comparator must be
declared either as a title-owned address table or as an image-derived set, with
an undeclared name failing. Mutation tests hold both halves down, including a
sub-`0x1000` literal, since the retired `GUEST_ABORT` site sat at `0x00000a1c`.

The census is a source-shape check over that grammar, not a proof about arbitrary
Python. A coupling written some other way is invisible to it — the
`insns & _SV_SPECIAL` set intersection this slice had to fix is the worked
example, and only the differential catches that shape. The differential is the
load-bearing proof; the census exists so it cannot quietly go out of date.
