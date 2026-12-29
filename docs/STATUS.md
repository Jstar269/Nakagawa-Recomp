# Project status summary

**Repository status: active sanitized public source.**
`Jstar269/nakagawa-recomp` is the public source repository. Its public history
deliberately begins with the sanitized restoration lineage; the former
development history is not ordinary `main` ancestry and must not be reconnected.
This status is not legal clearance, a release announcement, or a PSP-correctness
claim.

**Live GitHub Issues are the authority for work-item state.** This summary
describes work areas and records what past closures established. It deliberately
carries no frozen counts: verify current state on the linked live issue.

## Releases and the development version

The latest release is [v0.1.0](RELEASE_NOTES_v0.1.0.md), the first full release. `main` is the development line
toward v0.1.1, and its builds call themselves `0.1.1-dev`.

## Live work areas

- **Save export to a PSP** ([#3511](https://github.com/Jstar269/nakagawa-recomp/issues/3511)) is open.
  [#2577](https://github.com/Jstar269/nakagawa-recomp/issues/2577) covers import. Export needs a PSP-readable
  save, a check that the target is free and a load test on a PSP. Test that a name clash leaves both saves intact.
- **Savedata LIST on a PSP** is unmeasured for overlapping game names. With a synthetic `SLOT0` save for
  each of `NKOTHER` and `NKOTHERG`, run mode 11 with `*` for each game and record the result, count and names.
  The host test in `test_saves_claims_record` gets `SLOT0` and `GSLOT0` for the shorter name and only `SLOT0`
  for the longer one. [The PSP capture](HARDWARE_ORACLE.md#psp-hle-savedata-nodata-001-capture-2026-11-10)
  did not try this pair.
- Public-source safeguards: exact-tree, provenance, history, security, and
  export gates remain required for proposed changes and release candidates.
- Unified PSP clocks, waits, and interrupt delivery remain source-owned
  runtime work ([#325](https://github.com/Jstar269/nakagawa-recomp/issues/325)).
- Direct XB archive/VFS tooling is documented in
  [`docs/ARCHIVE_VFS.md`](ARCHIVE_VFS.md); title inputs
  remain local-only.
- The versioned title-manifest/toolkit boundary is described in
  [`assets/titles/README.md`](../assets/titles/README.md). The public tree holds
  generic, synthetic and showcase manifests and the Hot Shots Tennis manifest
  for `UCUS98701`. That title manifest holds disc identity, module names,
  addresses, profiles and runtime bindings, and no game bytes; its presence
  does not establish compatibility with another title. Analyzer executable
  spans and manifest-derived build settings now have one explicit owner
  ([`docs/TITLE_CODEGEN_PLAN.md`](TITLE_CODEGEN_PLAN.md)).
- PGD-protected files on a disc image you added are read in memory, automatically, with no setting ([#4908](https://github.com/Jstar269/Nakagawa-Recomp/issues/4908)):
  every runtime build links the disc PGD reader `src/rt/pgd.c`, which takes the per-file key from the
  game at run time and writes no decrypted file; console-bound PGD stays refused. Of amctrl,
  the public tree carries a decrypt-only subset,
  `src/core/nk_psp_amctrl.c`, which the reader uses and which turns the PSN release of a UMD game
  (NPUMDIMG) into its disc image and checks the PGD MACs ([`docs/SETUP.md`](SETUP.md#encrypted-executables));
  the console-bound types and the encrypt direction are not ported. The derived PGF reader `src/rt/pgf.c` was retired on
  2026-10-25; the public PGF reader is the project-authored
  `src/rt/pgf_public.c` ([#474](https://github.com/Jstar269/nakagawa-recomp/pull/474)).

## Records of past closures

Each entry states what the closure established and its limits. Current state
remains on the linked live issue.

- History-cleanup tracker: [issue #166](https://github.com/Jstar269/nakagawa-recomp/issues/166)
  is closed. Its request concerned GitHub-side collection of unreachable commits;
  tracker closure alone does not establish that those objects were collected.
- PSP DMA copy semantics: [issue #23](https://github.com/Jstar269/nakagawa-recomp/issues/23) is closed; see the live issue.
- Exhibition court entry and serve-ready progression: [issue #63](https://github.com/Jstar269/nakagawa-recomp/issues/63)
  is closed after PR #161 restored deterministic Exhibition route loading. The
  closing report names verified `COURT_VISIBLE` and `COURT_SERVE_READY`
  checkpoints and progression into live gameplay. Earlier analysis in the issue
  disproved the original post-save prize-ceremony premise; the closure is not
  evidence that a match, a post-match save or a prize ceremony completed. The
  observations come from that report: its private captures are not in this
  repository. See the live issue.
- Audio stuttering during qualified gameplay: [issue #67](https://github.com/Jstar269/nakagawa-recomp/issues/67) is closed; see the live issue.
- Guest virtual/vblank rate drift: [issue #70](https://github.com/Jstar269/nakagawa-recomp/issues/70) is closed; see the live issue.
- Title-#2 readiness debt: [issue #98](https://github.com/Jstar269/nakagawa-recomp/issues/98) is closed; see the live issue.
- Build orchestrator decoupling: [issue #196](https://github.com/Jstar269/nakagawa-recomp/issues/196) is closed; see the live issue.
- Trusted refresh path for modified source hashes in the public provenance
  ledger: established through [issue #132](https://github.com/Jstar269/nakagawa-recomp/issues/132)
  and documented under "Reviewed refresh of an existing public path" in
  [`docs/PUBLICATION_READINESS.md`](PUBLICATION_READINESS.md). Superseded:
  that record let a content hash be refreshed in place, but since
  [#1673](https://github.com/Jstar269/nakagawa-recomp/issues/1673) the committed
  ledger carries claims only and no content hash, so an edit to an existing
  public path changes no control
  ([Refreshing after an ordinary change](PUBLICATION_READINESS.md#refreshing-after-an-ordinary-change)).
  Establishing or re-authenticating an attestation still needs the
  maintainer-controlled trusted evidence this workflow requires.
- Exotic VFPU NaN/Inf matrix and multiply bit-pattern program:
  [issue #40](https://github.com/Jstar269/nakagawa-recomp/issues/40).
  Matrix/multiply NaN/Inf cells were measured and settled on PSP-3000 (ARK-5)
  silicon (sNaN quieting 0x7FC00001, order independence, default invalid NaN
  0x7FC00000, FTZ subnormal flushing); the source-owned synthetic corpus was
  repaired so every generated word decodes through the production emitter, an
  invariant enforced by `test_every_word_decodes_without_fallback` in
  `tools/test_vfpu_synth_corpus.py`. These claims apply only to the exact
  measured cells.
- Acceptance-route determinism: [issue #64](https://github.com/Jstar269/nakagawa-recomp/issues/64). Routes now assert the screen they reach (`WAIT`/`EXPECT` in `SR_PADSCRIPT`, see [`docs/DEBUGGING.md`](DEBUGGING.md)); a run that reaches a different state fails loudly instead of completing.
- Executing valid executable AOT misses instead of fabricating success:
  [issue #116](https://github.com/Jstar269/nakagawa-recomp/issues/116). The production fail-closed interpreter floor and its source-owned cosimulation gate landed. Closing it records that a valid executable miss now executes; it does not claim coverage beyond the implemented interpreter subset. Read [Execution-contract state](#execution-contract-state) before citing this.
- Proving the full production pipeline with a source-owned PSP guest:
  [issue #110](https://github.com/Jstar269/nakagawa-recomp/issues/110). `production-smoke` and `production-smoke-gap` build a deterministic PSP-shaped fixture through the real two-phase pipeline ([`docs/ARCHITECTURE.md`](ARCHITECTURE.md)). That gate catches generic pipeline and composition failures without an ISO; it establishes neither commercial-title compatibility nor PSP timing, rendering, or audio correctness.

## Execution-contract state

This section exists because the AOT/interpreter boundary is the claim most easily
overstated. State it exactly this way:

- The production interpreter is a **fail-closed AOT-gap correctness floor**. Only
  analyzer-owned executable spans carry executable authority; mapped guest RAM and AOT
  registration do not independently grant it.
- Source-owned cosimulation later exposed a missing returning-call continuation contract in
  that floor. It was found by the gate rather than by inspection, and it was repaired by
  giving linked calls an explicit `resume_pc` through `dispatch_call()` instead of inferring
  the resume boundary from a live `$ra` the callee is allowed to rewrite.
- Current evidence covers **both CALL and TAIL** tier crossings, for the **implemented
  interpreter instruction subset only**. That subset is what the production decoder in
  `src/rt/guest_interp.c` accepts, and the cosimulation form census checks it in both
  directions against the forms the cells execute
  ([`tests/fixtures/cosim/README.md`](../tests/fixtures/cosim/README.md#the-form-census)).
- Unsupported forms still **fail closed** rather than being decoded as some unrelated
  arithmetic form. The cosimulation fixtures cover a three-frame nested call chain run in
  the interpreter (`rs`) and an interpreted middle frame that calls a registered native body
  and then resumes (`xnest`). Those are specific call shapes, not a claim about every nested
  interpreted call: beyond them nested interpreted calls stay unproven
  ([`tests/fixtures/cosim/README.md`](../tests/fixtures/cosim/README.md)).
- The interpreter is **not an all-Allegrex interpreter**, and AOT coverage remains a
  correctness requirement outside the supported floor.

Do not restate this as "arbitrary valid-input AOT to interpreter and back is proven". It is not.

## Evidence boundary

The active public repository contains source-owned runtime/tooling, synthetic
fixtures, public title manifests, and explicit provenance controls. It excludes decrypted
modules, generated retail translation, title assets, saves, captures, private routes,
private oracles, console-bound or user keys, the retired private PGF and PGD backends, the
retired ISO/audio backends, and historical private work products. The public runtime's
Joliet, Rock Ridge and multi-extent support is Experimental
([#4918](https://github.com/Jstar269/nakagawa-recomp/issues/4918)). Its source does carry
the public game-decryption key tables that PPSSPP also ships, in
`src/core/nk_psp_builtin_keys.c` ([`README.md`](../README.md),
[`AGENTS.md` section 5](../AGENTS.md#5-private-and-public-boundaries)). A public-scope build therefore
proves only that the fail-closed generic boundary compiles; it does not prove
that a private title boots or plays.

Hosted GitHub Actions is active and required machine checks exist. Public-safe
CI and local tests are evidence only for the paths they execute; they are not a
complete private-title gameplay route, PSP hardware acceptance, visual
acceptance, DCO attestation, or legal approval. Missing private inputs and
external oracles remain unavailable rather than passing.

## Publication controls

The machine-readable policy in [`assets/public_source_profile.json`](../assets/public_source_profile.json)
is authoritative. [`PUBLIC_EXPORT.json`](../PUBLIC_EXPORT.json), the provenance
ledger, release manifest, SBOMs, and `tools/publish_audit.py` must all pass for the
same exact tree ([Required predicates](PUBLICATION_READINESS.md#required-predicates)).
The committed export and ledger carry no content hashes of that tree; verification
recomputes them from it. A candidate or export cannot select a relaxed private audit
mode or self-authorize provenance.

Do not treat this summary as a release announcement. Update it only when the
public-source boundary or milestone record changes, and keep private
investigation narratives outside the public source tree.
