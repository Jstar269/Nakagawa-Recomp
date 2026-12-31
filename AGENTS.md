# AGENTS.md — Nakagawa Recomp

The policy for AI agents and human contributors in this repository. Scoped instruction files (`CLAUDE.md`,
`.github/copilot-instructions.md`, `.github/instructions/c-generated.instructions.md`) may add guidance but never weaken
a rule here. There is no nested `AGENTS.md` ([how tools read it](docs/AI_USAGE.md#how-each-tool-reads-these-rules)).
Personal instruction files and tool settings stay untracked. The maintainer's rules for their own agents and
workspace stay outside the repository; they only add to this file and never relax it. A section this file says to
read before a kind of change is part of this policy and binds that change. If one disagrees with this file, this
file wins; fix it.

**Who is who.** The *maintainer* owns the repository and decides. A *contributor* is anyone else who sends a change. *A
contributor's agent* is an AI agent working for one, and *the person* is that contributor. *The maintainer's agents*
are the maintainer's own AI agents. The *integrator* lands pull requests for the maintainer: the maintainer, or one of
the maintainer's agents in a landing the maintainer authorized.

## Where to start

Nakagawa Recomp plays PSP games as native programs: a static recompiler translates a game's code to C ahead of time, a
runtime re-creates the PSP's system software, an interpreter floor runs analyzer-owned code that was not translated,
and a native player runs the result ([platforms](docs/PLATFORMS.md#support-tiers)). Users bring their own game; this
repository contains no retail game data and never will.

1. Read the contracts for the area you change: [`docs/README.md`](docs/README.md) maps them, and
   [The pieces](docs/CODE_TOUR.md#the-pieces) maps the code. Before changing provenance or publication controls, CI,
   or codegen, read [`docs/PUBLICATION_READINESS.md`](docs/PUBLICATION_READINESS.md), [`docs/CI.md`](docs/CI.md), or
   [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) and Section 7.
2. Work from an issue ([`docs/STATUS.md`](docs/STATUS.md) names the work areas). For more than a small fix, comment
   there first. An issue you file gets a label and a milestone ([which](CONTRIBUTING.md#start-here)).
3. Branch from freshly fetched `origin/main` (Section 1). Make the change, in the
   [style of its area](CONTRIBUTING.md#make-a-focused-change), with a test that fails before and passes after;
   documentation runs the documentation gates instead. Run its checks (Section 9), then open the pull request
   (Section 10).

If asked only to review or diagnose, report and stop: no branch, worktree, commit, pull request or other external
change.

**Build and test.** Set up with [`docs/SETUP.md`](docs/SETUP.md) (Windows 11; mind the
[`PATH` order](docs/SETUP.md#path-order)) or [`docs/LINUX_DEVELOPMENT.md`](docs/LINUX_DEVELOPMENT.md); the Android app
also needs [`docs/ANDROID_DEVELOPMENT.md`](docs/ANDROID_DEVELOPMENT.md). Then run `mingw32-make contrib-check` (Linux:
`make contrib-check`) and `python -m unittest tools.test_<name>` for each module you touch. One native selftest:
`mingw32-make GAME_NAME=ci BUILD_DIR=build/windows-runtime CC=gcc hle-thread-selftest` (Linux:
`make CC=gcc hle-thread-selftest`; more in [Quick recipes](docs/DEBUGGING.md#quick-recipes)). `contrib-check` is not
hosted CI, and `SKIP` is not a pass ([results](CONTRIBUTING.md#the-fast-path-one-command)).

### Hard limits

These hold for every committed file, commit, pull request, issue, public log and anything sent off your machine. The
cited section has the rest of the rule.

- **No game data, user keys or credentials** (Section 5). Never commit or publish retail executables or ISOs, extracted
  assets, decrypted modules, saves, or C generated from a retail game (all of `build/`). The same holds for
  console-bound values, console-unique or user keys, tokens, passwords and other credentials, and game-byte Ghidra
  databases. Public source carries only the reviewed key tables Section 5 names. Game data is any byte copied from a
  game, in any encoding; game titles and disc IDs are not game data. Another fact about one game (a file digest, an
  address, an offset, a symbol name) is public only in a form its contract admits: a
  [title manifest](assets/titles/README.md) carries addresses (load addresses, executable spans, runtime bindings)
  and no digest, and a [published enhancement package](docs/ENHANCEMENT_CONTRACT.md#51-published-site-data) carries an
  executable digest, project-authored names with their addresses, and keyed digests of the bytes it checks.
- **No private captures in public** (Section 5). Never commit or publish private traces, captures, frame, memory or
  audio dumps, private logs, or anything showing a user name or local path.
- Everything the two limits above name stays in a private workspace, where an authorized task's own agent may collect
  and examine it. Sending it anywhere else, an AI service included, is disclosure (Section 3). Presentation
  media are the one exception (Section 5).
- **No firmware in the project** (Section 5). The project never ships, commits, packages, uploads or sends anywhere PSP
  firmware or anything decrypted or generated from it, and neither the player nor any tool downloads firmware.
  Decrypting the user's own game locally is allowed, and so is decrypting and running the user's own firmware locally,
  as PPSSPP 2.0 does ([whether that route exists yet](docs/SETUP.md#your-own-firmware)).
- **No hidden failures or deliberate crashes** (Section 6): no loop caps, sleeps, forced returns, fake success, latch
  hacks, arbitrary state writes, invented assets or VFS aliases that hide missing behavior. No host crash to signal a
  gap either. A modeled PSP error returned to the guest and reported visibly is not one.
- **No hand edits to generated code**: never edit a generated file under `build/` (`<game>_recomp*.c` and the rest) or
  the generated content of a committed output that `python tools/regen_all.py --list` names. Change the generator,
  analysis or runtime and regenerate.
- **No network use** in the player or runtime outside a documented opt-in feature, and none in tests (Section 5).
- **No lost player data.** No change deletes, overwrites or resets a player's saves, settings or library except by the
  player's own explicit action. A run that can write them uses a disposable data folder or a copy
  (`tools/isolated_run.py`), never a person's real profile, and an agent uninstalls the app or clears its data only on
  an installation it created for the task ([why](docs/ANDROID_DEVELOPMENT.md#test-on-a-device)).
- **No invented identity or origin** (Section 3): no agent-written `Signed-off-by:`, false authorship or hidden origin.
- **No tags, releases, repository settings or rewritten history** (Section 3): never by a contributor's agent, and by
  one of the maintainer's agents only on the maintainer's explicit approval in the current turn.

## 1. Sources and live preflight

- When this file and the live source, tests or Makefiles disagree about how something works, the source wins.
  Otherwise the order is: live source, tests and Makefiles; live GitHub Issues; `docs/STATUS.md`; maintained `docs/`
  contracts; then README, navigation and dated evidence.
- When sources disagree about a rule, ask in the issue. Stale handoffs, chat summaries, ignored local configuration and
  research pages are not authority.
- Before a change, run `git fetch origin`, note the base SHA for the final report and inspect `git status`. Confirm on
  `origin/main` that the task is not done, and look for work already under way on the same issue or files: open pull
  requests, and pushed branches that have none (`git branch -r` after the fetch).
- Note overlap, new paths and their origin, whether a game or a PSP is needed, and the smallest proof.
- Development network use is the default: `git fetch`, `gh`, public documentation and upstream repositories, and pushes
  as Section 8 allows. An explicit network restriction from the user overrides it, `git fetch` and `gh` included.
  Under one, or without network access, work from the last fetched `origin/main`: say in the report that the fetch
  was not run, and give that base SHA.

## 2. Operating modes and autonomy

- One branch per pull request, named for its topic (`docs/...`, `fix/...`, `lle/...`, `oracle/...`) with a date or issue
  suffix. Leave other people's unmerged work alone.
- By default, stop and report after a bounded implementation, its tests, or its pull request.
- Honor existing claims: an issue with a comment taking it, an assignee or a linked pull request is never taken. Open
  `good first issue` tasks are reserved for contributors. A maintainer's agent takes an unclaimed one only when the
  maintainer names that specific task in the current turn. For a tracker with several tasks, the maintainer names the
  individual line. Exception: from 7 days before a milestone's release date, which is the milestone's due date on
  GitHub, the maintainer's agents may take an unclaimed one on that milestone without the maintainer naming it. A
  milestone with no due date has no such window.
- **Approval.** An approval covers an action only when the maintainer names it, or says yes to a list in the message
  being answered that named it. It covers the actions the maintainer accepted and nothing else. Generic requests to
  finish, ship, publish, integrate or do everything approve nothing and expand no mission authority.

## 3. Human-only hard stops

A contributor's agent never does any of the following. The maintainer's agents do one only with the maintainer's
explicit approval (Section 2) in the current turn, even under an autonomous integration mission.

- provenance attestation or legal clearance on a maintainer's behalf;
- inventing a contributor identity, `Signed-off-by:`, DCO attestation, or source lineage;
- destructive history rewriting, shared-branch force-push, or deleting another agent's work;
- repository security/settings changes unless the mission names the exact setting;
- firmware, flash, NAND, or idStorage writes, and any other action that can permanently alter or damage a device;
- disclosing private inputs, routes, saves, captures, traces, keys, paths, or derived bytes, except the presentation
  media Section 5 allows;
- disclosing a vulnerability in public: a published advisory, or its details in an issue, pull request or commit
  ([reported privately](SECURITY.md#report-a-vulnerability));
- creating, moving, pushing or deleting Git tags; creating, editing, deleting, publishing or unpublishing GitHub
  Releases; uploading release assets; or changing a published version.

**PSP hardware.** A contributor's agent uses a PSP only as the person directs. Physical steps (power cycles, media
swaps, cables) are the person's, never simulated or assumed. The device writes above stay forbidden.

## 4. Provenance and publication

- Every public path has a provenance record. Only deterministic documentation/configuration paths and explicitly
  synthetic tests use their narrow classes; never label implementation a synthetic fixture.
- Candidate-controlled policy, ledgers, exports, or marker bytes cannot authorize themselves. Never fabricate a private
  record, expand a wildcard, edit hashes to self-attest, or use `--no-verify` to bypass a publication failure.
- `--provenance-self-consistency` is a tripwire, not an attestation. Release readiness requires the external trusted
  ledger.
- A commit carries the regenerated controls
  ([`tools/contrib_refresh.py`](CONTRIBUTING.md#provenance-controls)) for the paths it changes and nothing more. A
  refresh after merging `main` is its own commit.
- Never hand-edit `PUBLIC_EXPORT.json`, `assets/public_provenance_ledger.json` or `assets/public_source_profile.json`.
  Preserve SPDX, copyright, upstream and third-party notices.
- Every AI-assisted commit, an agent's included, ends with one `Assisted-by:` line per tool, never
  `Co-Authored-By:`: `Assisted-by: <tool> (<model>)` when the tool reports its model, the tool name alone otherwise
  ([form](docs/AI_USAGE.md#disclosing-ai-help-in-commits)).
- Write implementation from specifications, public references and project-owned measurements. Never copy or
  line-by-line translate upstream source, except a GPL-3.0-or-later compatible import. Before vendoring or adapting
  one, read [Importing compatible source](CONTRIBUTING.md#importing-compatible-source); before adding a dependency,
  read [Dependencies](CONTRIBUTING.md#dependencies). Incompatible licences stay out.
- Emulator-derived units are `derived-translated`, never "independent". Emulator-derived behavior is not PSP
  measurement or independent evidence.
- Do not rewrite working inherited code only to make it original. Never call project code "clean-room" or
  "independent"; call it "project-authored". The ledger's class names are labels, not claims
  ([independence model](docs/provenance/INDEPENDENCE_MODEL.md)).

### New files: what to put in the pull request

Only the maintainer's admission adds or removes a public path; you cannot add a provenance entry. For each new file, say
that you wrote it (with which AI tool, if any), or give its source project, exact upstream revision and
GPL-3.0-or-later compatible licence. **Trusted provenance attestation** and **Hygiene and security** stay red until
admission, which is expected. A new test the [test-file class rule](CONTRIBUTING.md#new-test-files) covers needs no
admission, nor does a new page the [documentation class rule](CONTRIBUTING.md#new-documentation-pages) covers. Before
adding or removing a path, or changing a byte-identical import, read
[admission](CONTRIBUTING.md#what-admission-means-for-your-pull-request) and
[byte-identical rows](docs/PUBLICATION_READINESS.md#byte-identical-manifest-rows).

## 5. Private and public boundaries

- Treat `place_game_here/`, `logs/`, `memstick/`, `keys/`, `oracle/`, `fs/`, `build/`, and local third-party material as
  sensitive. Never run `git clean -fdx` where inputs exist.
- **Presentation media.** The maintainer may publish curated PNG screenshots and H.264 MP4 clips of a title running in
  Nakagawa, up to about 60 seconds with the game's sound. Each is checked for personal data and notes that the game
  belongs to its publisher, no game data is in the repository, and users need their own copy. Raw captures stay
  private. Users may post their own screenshots and short clips, without personal data.
- **Decryption and firmware**: PPSSPP 2.0's own line, and no further. A user's own game is decrypted locally into the
  private per-title folder and stays there. Firmware the user obtains may be decrypted and run locally too, starting
  from an explicit user action (**Add firmware**). [Your own firmware](docs/SETUP.md#your-own-firmware) lists what that
  covers and is part of this policy.
- Key literals live only in `src/core/nk_psp_builtin_keys.c`, and public source carries no key PPSSPP 2.0 does not
  carry. Console-bound values (fuse ID, secure-install ID, licence files) and console-unique values, an idStorage leaf
  such as the MAC address included, come only from the user and are never committed.
- Still never, whatever the route: the hard limit on firmware holds. The boot loader (IPL) is never decrypted or run.
  Nothing writes a real device's NAND or idStorage; the device writes of Section 3 stay forbidden. A user's `flash0`
  files, plain or decrypted, stay local, never committed, packaged or uploaded.
- The game route refuses system software before any decryption step and uses no key for the kernel, VSH, updater,
  Media Engine or system-menu tags it refuses; a library module it reads from the game disc image's `PSP_GAME/USRDIR`
  is the game's. Before changing the decryption boundary, its refusal list, its keys or how it establishes where a
  file came from, or adding a firmware route, read [Encrypted executables](docs/SETUP.md#encrypted-executables) and
  [Your own firmware](docs/SETUP.md#your-own-firmware).
- **Offline by default**, as the hard limit says. The reserved `network_mode` setting accepts only `"offline"`. Before
  adding a host, a first-run question or an opt-in feature, read and meet
  [the opt-in checklist](docs/SETUP.md#adding-an-opt-in-host-or-feature).
- A user-started transfer may move their own packages and saves directly to their own devices, never through a server.
  Nothing uploads game code or data, decrypted modules, packages, saves or guest memory, or shares anything built from
  a user's game. No telemetry. Network HLE stays fail-closed (Section 6).

## 6. Correctness and evidence

- Prefer a small source-level root-cause fix with a failing-before production-path regression. The hard limits list
  what never to add instead.
- **Generic core.** No title-specific branch, title-keyed override or private guest address in `src/rt/` or generic
  `tools/` code; title behavior belongs in a manifest with evidence and a retirement criterion
  ([review priorities](.github/REVIEW.md#priorities)).
- **LLE first.** When a function's guest code exists in a module the game ships, run it instead of writing a new HLE
  handler. A module of the user's own firmware (Section 5) may run as guest code too, with the HLE kept as the fallback
  when the user has not installed it. HLE stays for the OS: kernel and hardware boundary, syscalls, device access, and
  firmware modules the user has not installed or the project cannot run yet.
- Unknown NIDs and unowned dispatches stop visibly by name; no switch makes a miss permissive.
- A modeled PSP error may return to the guest for a known operation and is reported visibly (a named note or log). That
  is not fake success and does not by itself stop the whole run. An operation that cannot safely return a known result
  stays a named stop.
- Validate complete guest spans and checked size arithmetic before forming bulk host pointers.
- Correctness evidence asserts PSP-visible results, state, and wakes. Behaviour claims need tests and an honest evidence
  label. Claims of PSP hardware semantics need applicable PSP evidence.
- Before claiming a result, read [Evidence and completion claims](docs/AI_USAGE.md#evidence-and-completion-claims):
  source correctness, publication readiness, private title acceptance, physical PSP correctness, visual evidence and
  release readiness are separate claims, and a missing private or oracle input is `NOT_RUN`, `BLOCKED` or `SKIP`,
  never a silent pass.
- A source/configuration mission runs title or hardware routes only when required.
- A mutation is evidence only when it generates, compiles, executes, and fails for the intended semantic reason;
  build-only or in-place tracked-file mutations are not kills.

## 7. Current execution contract

Before changing the interpreter, dispatch, codegen, resume at a PC, the `src/rt/recomp.h` ABI, the LLE flags or HLE
argument reads, or adding emulator-derived (second-tier) behavior, read
[Current execution contract](docs/ARCHITECTURE.md#current-execution-contract) and re-check live source. Its rules bind
the change: what the interpreter floor covers, how a call and a resume point are described, which flags are opt-in
with default output byte-identical, how HLE code reads its arguments, and when an emulator-derived cell is allowed.

## 8. Workspace, branch, and worktree lifecycle

- Before switching or removing anything, check `git status`, untracked files, stashes and unpushed commits. Preserve
  unrelated changes and unique evidence. Never reset, checkout, clean, or force for convenience.
- Never write repository-local Git identity (a checkout `[user]` block). Use the host's identity, or stop and report.
- Push only when the task includes a pull request. A contributor pushes to a branch of their fork, with **Allow edits by
  maintainers** on. The maintainer's agents push to topic branches on `origin`, which they may push before the pull
  request opens. Nobody pushes to `main`.
- Delete your own branch once its change has landed or you drop the work
  ([how to tell it landed](CONTRIBUTING.md#after-your-pull-request-lands)). Never delete someone else's (Section 3).

## 9. Validation and gate routing

`docs/CI.md`, `docs/SETUP.md`, and the live workflow define hosted behavior. Local gates are not hosted-CI evidence.
Report each as `PASS`, `FAIL`, `SKIP`, `BLOCKED`, or `NOT_RUN`.

- Before the push, run `contrib-check`, then the focused gate of each changed surface's row in
  [The full gates](CONTRIBUTING.md#the-full-gates) and the full gates that apply (Linux: `make CC=gcc` for
  `mingw32-make`).
- A publication or provenance change always runs its row's gates. A workflow or configuration change runs its row's
  gates, the full applicable hosted matrix on its own head included.
- Before the first push, check [Findings to pre-empt](.github/REVIEW.md#findings-to-pre-empt).
- A change that touches native code (what hosted CI routes to the native gates) is also built in a Linux shell such as
  WSL first ([targets](docs/LINUX_DEVELOPMENT.md#makefile)), because hosted Linux builds it with and without SDL3.
  Documentation and Python tools outside that routing need no Linux build.

## 10. PR and integration authorization

- Fill in the whole [template](.github/PULL_REQUEST_TEMPLATE.md), with the exact commands run, their results and the
  checks not run; "CI is green" is not a result. The submitter confirms in it the right to submit under
  GPL-3.0-or-later. Meet the [professional-finish checks](.github/REVIEW.md#professional-finish).
- A pull request that finishes its issue says `Closes #123` in its body. `Tracks #123` never closes the issue, so it is
  only for one that stays open after the PR lands, such as an umbrella
  ([why the body](CONTRIBUTING.md#after-your-pull-request-lands)).
- Open a Draft after the first valid commit and mark it Ready once finished. A finished PR never stays a Draft, and a
  Draft is never batched. A contributor's agent leaves Ready to the person. Ready means finished, not approved: before
  correcting a Ready PR, read [Draft, Ready and corrections](CONTRIBUTING.md#draft-ready-and-corrections).
- Group related work in one PR and unrelated changes in separate PRs. Never stack PRs: each starts from `origin/main`
  and lands on its own. Never rebase or force-push a pushed branch.
- An author merges `main` only for a real conflict in content that is not generated, or when the maintainer or the
  integrator asks. GitHub's `BEHIND` state, a `CI_DEFINITION_BEHIND` verdict and a conflict confined to generated
  content (Section 4's three controls and what `python tools/regen_all.py --list` names) are no reason to.
- Before merging `main`, or resolving a conflict in generated content, read
  [Merging regenerated files](docs/CI.md#merging-regenerated-files): it holds the rules for the merge, and
  [After a merge of `main`](docs/CI.md#after-a-merge-of-main) those for a CI-change approval. Every merge of `main`
  and every control refresh forces new hosted CI; only a substantive correction needs a new review.
- **Integration** is the maintainer's: only the maintainer integrates and lands pull requests, directly or through the
  integrator in a landing they authorized, and nothing else merges a PR, enables auto-merge or closes other PRs. The
  integrator may merge `main` into a handed-off PR, resolve its generated-content conflicts and refresh its controls.
  Only a head whose full required hosted CI is green lands; green quick checks alone never do, and nobody bypasses
  required checks. A failure in the PR's own change goes back to its author; the integrator does not fix the author's
  code.
- Answer every review thread, an advisory bot's included.

## 11. Reporting and cleanup

End an implementation task with exact facts, not a play-by-play, in the
[report template](docs/AI_USAGE.md#the-final-report) (read it before reporting: it says what `NOT_PERFORMED` lists).
