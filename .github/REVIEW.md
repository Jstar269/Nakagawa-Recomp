# Review guidance

Nakagawa Recomp is an experimental PSP static recompiler: generated C plus a native C
runtime, an interpreter floor, and HLE, moving toward low-level emulation.
[`AGENTS.md`](../AGENTS.md) is the operating contract; this file adds review priorities.

## Priorities

- **Private/public boundary:** reject game binaries/assets, firmware, decrypted modules,
  keys, saves, captures, traces, private addresses or paths in any file, test, document,
  log, or CI artifact. The only exceptions: `AGENTS.md` names the reviewed PSP key tables in
  `src/core/nk_psp_builtin_keys.c` and curated presentation media (section 5), and the facts that the contract of a
  title manifest or an enhancement package permits (hard limits). The release signing page names the
  [two public keys](../docs/RELEASE_SIGNING.md#the-public-keys-in-the-build) that only check update signatures.
- **ABI and transfer safety:** `src/rt/recomp.h` `CpuState` is load-bearing. A layout
  change must bump `SR_CPUSTATE_ABI_VERSION` and update `tools/mem_debug.py`; MIPS `$ra`
  is `r[31]`, with no separate link register.
- **Default-lane stability:** an opt-in change such as `--lle-cpu` or
  `--lle-import-seam` must leave generated output byte-identical without the flag and
  keep unsupported behavior fail-closed.
- **Visible failure:** invalid guest pointers, unknown opcodes, unowned targets, missing
  inputs, and unavailable backends must be reported, not guessed or synthesized. A known
  operation may return its modeled PSP error to the guest, reported visibly (`AGENTS.md` section 6);
  flag a change that returns one silently or
  that turns such an error into a whole-run stop or a host crash, or hides a miss behind success.
- **Player data and network:** a run that can write saves, settings or the library uses a disposable data folder
  or a copy, never a person's profile. A player run needs `--user-data-root` and `SR_MEMSTICK` unset or redirected;
  `tools/isolated_run.py` covers a direct runtime test only
  ([how](../docs/TITLE_TESTING.md#isolation)). No test contacts an external service: it uses a
  fake transport or a loopback server of its own (`AGENTS.md` hard limits).
- **Generic implementation:** flag a break of the generic-core rule (`AGENTS.md` section 6): a title-specific
  branch, title-keyed override or private guest address in `src/rt/` or generic `tools/` code. A game's name or
  disc ID in a comment, test or document is fine.
- **Evidence honesty:** preserve existing derived-code records. Code from an emulator or other
  upstream project is acceptable only under the import conditions in
  [Importing compatible source](../CONTRIBUTING.md#importing-compatible-source) and
  labelled `derived-translated` (`AGENTS.md` section 4); reject code that breaks them, including undisclosed copying or
  line-by-line translation. A PPSSPP/JPCSP-derived interim behavior must meet the second-tier
  conditions in [the execution contract](../docs/ARCHITECTURE.md#current-execution-contract), and
  never be described as PSP-measured or independent. Unknown NIDs, behavior with no public
  reference, and unmeasured save-data or flash writes remain fail-closed. Do not present engineering
  controls as legal conclusions; the wording rule for project code is `AGENTS.md` section 4.
- **Host neutrality:** shared runtime and `*_posix.c` changes must build on Linux as well
  as Windows, and generic PSP semantics must not depend on Windows APIs.

## Severity

- **Critical:** private material or local paths; secrets; guest-to-host memory safety;
  a silent `CpuState` ABI change; or a default behavior change hidden behind an opt-in
  claim.
- **Warning:** missing span/pointer validation; a flag honored in only one execution tier;
  transfer state not restored on every exit; an unmeasured PSP value presented as fact;
  a test that cannot fail; or a doc claim that contradicts the Makefile,
  `tools/nk_manager.ps1`, workflow, or source.
- **Suggestion:** naming, comment accuracy, and smaller refactors.

## Do not flag

- A regenerated `assets/public_provenance_ledger.json` that adds or removes exactly the entries
  for paths the same commit adds or removes, or a focused provenance-refresh commit after a
  merge from `main`. The ledger carries claims only (#1673), so editing an existing file's
  contents leaves its claim unchanged; a refresh may still carry a newer claim from `main`, or
  an authorized change of a class or its evidence. `PUBLIC_EXPORT.json` holds the policy profile, its version
  and the exclusion lists, with no entry per path, so adding or editing a file leaves it
  unchanged too. Flag a ledger change that none of these explains, or a refresh commit that
  changes anything else. Flag a failed or missing "Trusted provenance attestation" on any head that requires it, whether
  or not the head carries regenerated entries. When its only findings are new files that wait for the
  maintainer's admission, that check and **Hygiene and security** are red as expected: note the blocker, not a
  finding ([admission](../CONTRIBUTING.md#what-admission-means-for-your-pull-request)).
  Before flagging a ledger entry, attribute the hunk correctly. A unified diff's trailing
  context lines show the *next* entry's `path`, while the changed lines belong to the
  entry above the hunk. Compare that entry's path with the files the commit changes, not
  the path that follows it.
- New `assets/public_source_profile.json` entries for files the same PR adds, provided
  the attestation check passed on the head, or only their admission is missing (the note above).
  Otherwise flag them as unauthorized public paths.
- Missing `Signed-off-by:` on any commit. A DCO sign-off is optional for every contributor
  (`docs/DCO_POLICY.md` section 4); an unticked template box is a question for the author, not a finding.
- Merge commits from `main` into a PR branch; shared branches are not rebased or force-pushed.
- Fail-closed public stubs such as `iso_unavailable.c`. Do not infer behavior from a filename: `src/rt/audio_sdl3.c` is the active public-safe SDL3 host-audio
  backend, not a stub.
- Formatting-only differences already enforced by `.clang-format`, Ruff, or markdownlint.
- A suspected hand edit to generated code under `build/`: those files are ignored and must stay untracked. Flag a
  pull request that adds one, or a generated `*_recomp*.c` or `nk_lib_*.c` anywhere.

## Evidence expectations

- Codegen: a focused `tools/test_*.py` regression and proof that default output is
  unchanged when the feature is gated.
- Runtime: the applicable source-owned ladder from `production-smoke`,
  `production-smoke-gap`, `cosim-selftest`, `cosim-mutants`, `sched-selftest`,
  `dispatch-selftest`, `hle-thread-selftest`, `selftest`, and `public-safe-verify`.
  Wire new selftests into a hosted target such as `native-core-tests` and keep Linux
  linkage valid.
- Interpreter: `cosim-mutants` still kills every mutant. When a mutant's source pattern no longer
  matches the expected number of times, update the mutant; do not weaken the gate.
- Docs: the docs and agent policy row of the
  [full gates](../CONTRIBUTING.md#the-full-gates), and resolved links, paths, flags, and Make
  targets.
- Report skipped or blocked gates as such. Never imply an unrun gate passed.

## Findings to pre-empt

Authors, human or agent, check these before requesting review; reviewers flag them.

- **Repository terms.** Use the words the tree already defines: the *native player*; `NOT_RUN`, `BLOCKED` and `SKIP`
  for unproven results; *no title-specific branch* and *title-keyed override* (the HLE tier is `TITLE_SPECIFIC_HLE`). Name exact commands and files
  (`python tools/import_audit_gate.py`, not "the import audit").
- **Tracking.** Every new claim, roadmap item or milestone links its tracking issue.
- **Boundaries.** Widening an allow-list or match pattern adds refused cases that pin its edge.
- **Indexes.** A new module under `tools/` needs an index entry: a module docstring whose first
  paragraph says what it does, or a row in `tools/README.md` (no row is needed when the docstring
  exists). Only `python -m unittest tools.test_lint_docs` checks it, not `tools/lint_docs.py` or
  `tools/tree_lint.py`.
- **Linux native builds.** Native code and selftests build and link on hosted Linux with and without SDL3: no
  Windows-only library, and `-lm` wherever `<math.h>` is used (`native-core-tests`, `portable-core-objects`).
- **Markdown tables.** A blank line before and after, and one column style in every row, such as `| a | b |` over
  `| --- | --- |` (markdownlint MD058 and MD060, which `contrib-check` runs).
- **Local-path words.** `tools/publish_audit.py` reports `LOCAL_PATH` for user-profile and temporary-directory
  paths and for the cloud-folder product name anywhere in tracked text, docstrings and comments included. Describe
  them in words, or split the literal the way `publish_audit.py` does.
- **Citations.** Every cited path, line, flag, section and Make target exists: check with `git grep` before citing,
  and point at the section that actually states a rule.
- **CI claims.** State the platform and the routing condition; for example, hosted `python_tools` runs on Linux and
  only when a change routes Python.
- **New public paths.** A contributor lists each new file and where it came from in the pull request and, unless a
  class rule covers it, leaves the admission to the maintainer; **Trusted provenance attestation** and **Hygiene and security** stay red until then
  ([admission](../CONTRIBUTING.md#what-admission-means-for-your-pull-request)). The branch may be
  pushed before that. The maintainer's agents put the private admission and policy delta on the private authority
  repository's `main` before the attestation run that has to pass
  ([step by step](../docs/PUBLICATION_READINESS.md#step-by-step-a-pull-request-that-adds-a-public-path)). A
  test the trusted [test-file class rule](../docs/PUBLICATION_READINESS.md#the-test-file-class-rule) covers needs
  neither, a page the
  [documentation class rule](../docs/PUBLICATION_READINESS.md#the-documentation-class-rule) covers needs no delta, and
  [issue forms, title manifests and Ace packages](../docs/PUBLICATION_READINESS.md#issue-forms-title-manifests-and-ace-packages)
  have rules of their own.

### Professional finish

Every change, from a person or an agent, reads like careful, deliberate work. Completeness still comes before
brevity, but every line has to carry information. Reviewers flag:

- **Code idiom.** New code that doesn't match the surrounding naming, structure and comment density, or comments that
  restate what the code does instead of saying why.
- **Prose.** Filler, hype, hedging or marketing tone in code comments, docs, commit messages or PR text, and emoji
  anywhere in code, docs or UI strings.
- **Leftovers.** Dead code, duplicate helpers, debug output, commented-out blocks, and stray or one-off files (scratch
  scripts, notes, logs).
- **Terms.** A new word for something the docs already name; use the existing term (see Repository terms above).
- **UI text.** Labels and messages that aren't short and plain, or that say more than the user needs to act.
- **Pull request text.** Anything beyond what changed, the evidence for it, and what is not done or not verified.
  No repeated summaries or decorative formatting. A footer or signature line that a tool adds to a pull request
  body, such as "Generated with Claude Code", is not a finding, a reason for a fix round or a reason to hold the
  pull request. You may remove it. AI assistance is disclosed by the commits' `Assisted-by:` lines either way.

## Review style

Lead with the concrete failure scenario: inputs first, then the wrong result. Cite
`file:line`, use one finding per thread, and do not restate the PR or praise unchanged
code. Label PSP-hardware-dependent claims as measured, specified, or assumed.
