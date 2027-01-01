# Contributing

Thanks for helping with Nakagawa Recomp. This page is the short path to a first contribution.
The rules it links to decide whether a change can land, so read them once. To maintain a fork of
your own, with its own provenance authority, see [docs/FORKING.md](docs/FORKING.md).

## Three ways to help

- **Report a game.** Try a game you own. Use the [game report form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=game_report.yml) to tell us how far it got. You do not need to set up development tools.
- **Fix something small.** Pick a [good first issue](https://github.com/Jstar269/Nakagawa-Recomp/labels/good%20first%20issue). Check that nobody has taken it and leave a comment to claim it. Follow [Contributing without a game disc](#contributing-without-a-game-disc) to try the checks.
- **Make a game's Ace Mode.** Start with the [Ace Mode or mod proposal form](https://github.com/Jstar269/Nakagawa-Recomp/issues/new?template=ace_mode_proposal.yml). List what you want to improve in the game. Read the [enhancement rules](docs/ENHANCEMENT_CONTRACT.md) before writing the mod.

[Open in Codespaces](https://codespaces.new/Jstar269/Nakagawa-Recomp) for a ready-to-use Linux setup ([container settings](.devcontainer/devcontainer.json), [tool list](.devcontainer/Dockerfile)).

## Start here

1. **Set up.** Follow [docs/SETUP.md](docs/SETUP.md), the authoritative development baseline. Build
   the player once with those steps before you change anything, so you know your setup works.
2. **Find work.** Look for issues labelled
   [`good first issue`](https://github.com/Jstar269/nakagawa-recomp/labels/good%20first%20issue) (small,
   self-contained, no PSP or retail game needed) or
   [`help wanted`](https://github.com/Jstar269/nakagawa-recomp/labels/help%20wanted) (a contributor can take
   it). The maintainer reserves unclaimed starter tasks for contributors, except that in the last week before a
   milestone's release date (its due date on GitHub) the maintainer's agents may take unclaimed `good first issue`
   tasks on that milestone; a milestone without a due date has no such window. Check the issue's comments, assignees
   and linked pull requests for a claim on the task you want. If it is free, comment with the task name to take it.
   Issues labelled `needs-psp-hardware` need a physical PSP run, and `needs-owner-decision` waits on a
   maintainer. Search existing issues before you open a new one. Title an issue `Area: summary`, for example
   `VFPU: expand verified semantic coverage for second-title instruction forms`. Every issue carries at least one
   label and a milestone: pick the open milestone that fits; each milestone's description says what it holds. If
   GitHub won't let you set them, say in the issue which fit and a maintainer sets them.
3. **Agree the approach.** For anything bigger than a small fix, comment on the issue first.
4. **Make your change.** Fork the repository to your personal account. Before you branch, bring your fork's `main`
   up to date (GitHub's **Sync fork** button, then `git fetch origin`): this guide and `AGENTS.md` write
   `origin/main` for the project's `main`, and in a clone of your fork that is only true after a sync. Then create
   a branch from `origin/main`. One pull request
   may group related changes, for example several fixes in the same area or a feature with its tests and docs.
   Put unrelated changes in separate pull requests, and say in the description what each change does. Leave
   **Allow edits by maintainers** enabled on the pull request. Maintainers bring your branch
   up to date with `main` before merging. GitHub doesn't let them push to a fork owned by an organisation,
   so a pull request from one is carried in a new pull request. That pull request keeps your commits
   unchanged and credits you as co-author.
5. **Check it.** Run `make contrib-check` (Linux) or `mingw32-make contrib-check` (Windows, MSYS2 UCRT64 on
   `PATH`). It runs the gates that apply to the files you changed. Add a test for any behaviour you changed,
   and paste the exact commands and results into the pull request.
6. **Refresh provenance controls.** If you changed files that already have public entries, stage your change
   (`git add`), run `python tools/contrib_refresh.py` (or `make contrib-refresh`) and commit what it stages; usually it
   stages nothing, because an edit changes no claim. Never hand-edit the three
   [provenance controls](#provenance-controls). A new test file the [test-file class rule](#new-test-files) covers,
   or a deleted one the ledger lists under that rule, needs nothing more: the tool publishes it (or drops it) and
   stages the profile and the ledger. So does a new page the [documentation class rule](#new-documentation-pages)
   covers and a qualifying [issue form, title or Ace package](#new-forms-titles-and-ace-packages). The tool refuses
   other additions and removals, so say so in the pull request: a maintainer admits the new file or approves the
   removal.
   [Provenance controls](#provenance-controls) lists each refusal.
7. **Disclose AI help.** End each commit an AI tool helped produce with one `Assisted-by:` line per tool
   ([how](docs/AI_USAGE.md#disclosing-ai-help-in-commits)), and say so in the pull request. If you work
   with an AI agent, point it at [AGENTS.md](AGENTS.md): its "Where to start" section is written for your agent.
8. **Confirm your right to submit** by ticking the box in the pull request template
   ([Contribution rights](#contribution-rights)).
9. **Open the pull request.** Fill in the template. Use a draft only while the change is unfinished, and say what is
   left; mark it **Ready for review** as soon as it is finished, with its tests and checks run.
   Once it is Ready, a pull request from a fork runs the full checks on every push.
   Ask questions in the [Help](https://github.com/Jstar269/nakagawa-recomp/discussions/categories/help) category
   of GitHub Discussions, or comment on the issue you are working on.

## Accessibility

The player's accessibility statement, with what works, what does not and how to report a barrier, is
[ACCESSIBILITY.md](ACCESSIBILITY.md). If you change the launcher or the documentation, follow its
"Contributing accessibly" list and update its tables when a change adds, changes or removes a barrier.
For questions that are not about code, [SUPPORT.md](.github/SUPPORT.md) says where to go.

## Licensing

The project as a whole is licensed GPL-3.0-or-later, and new files you write yourself use
`SPDX-License-Identifier: GPL-3.0-or-later`. Files that came from somewhere else keep the exact SPDX
identifier and notices recorded for where they came from: don't relabel upstream-derived code as
project-authored, and don't replace its licence identifier. Don't bring in code derived from a third party unless
you know exactly where it came from and under which licence ([Importing compatible source](#importing-compatible-source)).

### Importing compatible source

Read this before vendoring or adapting upstream source ([AGENTS.md section 4](AGENTS.md#4-provenance-and-publication)).
Source from a project such as FFmpeg, uofw, PPSSPP or JPCSP, or under a licence such as MIT, BSD, Apache-2.0, zlib
or CC0, when that licence is compatible with GPL-3.0-or-later, may be vendored or adapted without a per-import
decision only when it is: pinned to an exact upstream revision,
listed in a `PROVENANCE.md` manifest as byte-identical or LOCAL DELTA, notices kept (adapted files add a modification
note), credited in `CREDITS.md`, and admitted.

## Provenance controls

Run `make contrib-refresh`, or leave this to a maintainer. Never edit the three provenance controls by hand. At landing
the maintainer's attestation derives two of them, `PUBLIC_EXPORT.json` and `assets/public_provenance_ledger.json`, from
a private trusted ledger that contributors don't have; the refresh reproduces them from the public controls for an
ordinary edit. The third, `assets/public_source_profile.json`, changes only through an admission or the
[test-file](#new-test-files), [documentation](#new-documentation-pages) and
[form, title and Ace](#new-forms-titles-and-ace-packages) class rules. For each published file, the
ledger records its classification (where it came from) and the evidence for it. It
carries no content hash: **Trusted provenance attestation** hashes the files of your change itself and compares the
committed claims with the ones the maintainer's private record gives, so editing an existing file does not change
the ledger. The export records what the publication policy decides: the profile, its
version and the exclusion lists. The policy's digest, like the tree-wide counts, is recomputed when the
checks run, so admitting a new file does not change the export.

For the ordinary case — you changed the contents of paths that already have public entries, and you
added and removed nothing — run:

```bash
git add <the files you changed>
python tools/contrib_refresh.py
```

The tool measures file changes from the common ancestor of HEAD and `origin/main`, which it works out itself, and
reads newer claims at the tip of `origin/main`. A branch behind main needs no merge first. It writes and stages
the three controls. To only preview, run `python tools/contrib_refresh.py --base origin/main --check`; `--base` also takes the
tip of another branch. (With Make, `CONTRIB_BASE` and `CONTRIB_REFRESH_CHECK=--check` do the same.)

For an existing path, the refresh keeps a class or evidence change on your branch and picks up a
change made only on main. If both sides changed the same claim differently, `CLAIM_CONFLICT` names
the path. Ask the maintainer to regenerate the claim. Only **Trusted provenance attestation** checks
the candidate against the maintainer's private records.

### New test files

A new test file needs no maintainer step when the trusted **test-file class rule** covers it. It covers a file that
is all of these:

- `tools/test_<name>.py` (lower-case letters and digits, words joined by single `_`), with no font, binary-format,
  PGF/PGD, key, secret, token or oracle word in the name (the names `tools/policy_sync.py --apply` never adds on
  its own);
- UTF-8 text, at most 1 MiB, with no CR, NUL or other control character besides tab and newline, no byte-order
  mark, bidi override, zero-width, no-break or other invisible character;
- opening with the project's own two header lines, `# SPDX-License-Identifier: GPL-3.0-or-later` and
  `# Copyright (C) <year> the Nakagawa Recomp authors` (after the `#!/usr/bin/env python3` line, if there is one);
- carrying no other licence or copyright notice, `(C)`, licence text or licence name, no `author:`, `@author` or
  "Written by" line, and no wording that says the code came from elsewhere ("ported from", "adapted from", "based
  on", "a port of", "same cases as", a project name such as PPSSPP after "from", and the like);
- not carrying encoded data: no base64 or hex run longer than 200 characters, no run of more than 128 escapes, no
  list of more than 256 numbers, no 400 characters without a space, and no more than 8192 characters of such runs in
  all;
- a plain `unittest` module: a class derived from `unittest.TestCase` or `unittest.IsolatedAsyncioTestCase`, directly
  or through a class the module defines (written out, not through an alias such as `ut`), with a `test` method, and at module level only imports, definitions, simple assignments,
  `sys.path` set-up and an `if __name__ == "__main__":` block that only runs `unittest.main()`, with nothing run at
  import time that calls a helper the module defines, prints, or runs other code;
- used only by tests: no file other than another `tools/test_<name>.py`, a document (Markdown, reStructuredText, or plain text under
  `docs/`), the three provenance controls or `tools/ci_test_weights.json` names its module in any letter case (an import, a string, a build or CI line, `CMakeLists.txt`
  included).

The rule is narrow: it covers a plain new test, not most existing ones. A test a Makefile or workflow runs by
name, one with an older header, or one that calls its own helpers at import time keeps the per-path route.

The [full rule](docs/PUBLICATION_READINESS.md#the-test-file-class-rule) lists each condition exactly. For such a
file, stage it and run `python tools/contrib_refresh.py`: it adds the path to `assets/public_source_profile.json`, writes its
ledger entry (class `synthetic_fixture`, evidence `test-file class rule`) and stages both. You do not need a
provenance record, an admission or a policy delta, and **Trusted provenance attestation** passes once the rest of
the pull request does. Deleting a test the ledger lists under the rule works the same way; deleting a test with a
record of its own is a removed public path, which a maintainer withdraws. Say in the pull request, as for any
change, who wrote it.

The rule judges such a test again at every head, and refuses it, for example, once a tool names it. Which finding the
attestation then reports depends on the test's own bytes, not on the cause: `TEST_RULE_REFUSED` when your pull request
leaves the test unchanged, `TRUSTED_PATH_MISSING` when the test is new or you changed it. Either the change that made
the rule refuse it goes, or the test needs a record.

Anything the rule does not cover keeps the per-path route below: native C tests, a test inherited from or ported
from another project (it keeps that project's notices, so the rule refuses it), test data under `tests/fixtures/`,
headers, helpers and harnesses. The refresh names the rule's reason in its `NEW_PUBLIC_PATH` refusal. The
rule is part of the trusted attestation, which runs the default branch's copy of it, so a pull request cannot
change the rule it is judged by. It is a screen, not a proof, and review still applies
([what it cannot see](docs/PUBLICATION_READINESS.md#the-test-file-class-rule)).

### New documentation pages

A new documentation page needs no maintainer step when the trusted **documentation class rule** covers it. It
covers a page that is all of these:

- `docs/<name>.md`, or `docs/decisions/<name>.md` or `docs/research/<name>.md` (letters and digits, words joined by
  single `_` or `-`), not named `PROVENANCE`, `CREDITS`, `NOTICE`, `LICENSE`, `COPYING` or `AUTHORS`, with no font,
  binary-format, PGF/PGD, key, secret, token or oracle word in the name, and no other path that differs from it only
  in letter case;
- listed in the status table of [`docs/README.md`](docs/README.md), as `python tools/lint_docs.py` asks of every
  page;
- UTF-8 text, at most 1 MiB, with no CR, NUL or other control character besides tab and newline, no byte-order
  mark, bidi override, zero-width, no-break or other invisible character;
- carrying no licence or copyright notice, licence text or licence name, no `author:` line, and no wording that
  says the text came from elsewhere ("ported from", "adapted from", "quoted from", "based on", a project name such
  as PPSSPP after "from", and the like); pages carry no header;
- holding no quoted block (a `>` block that does not open with a bold label such as `> **Status:**` or a GitHub
  alert such as `> [!NOTE]`), no inlined data (a `data:` URI), no script, style, frame or form element, and no
  encoded data (the test-file rule's limits).

For such a page, stage it and run `make contrib-refresh`: it adds the path to `assets/public_source_profile.json`,
writes its ledger entry (class `reviewed_documentation`) and stages both. You do not need an admission or a policy
delta. The page still has to pass `python tools/lint_docs.py` and the publication audit, like any page. The rule covers new pages only. Deleting a page, or renaming
one (the old path is a removal), waits for a maintainer's approval. A page the rule refuses (one that discusses licences or where code came
from, for example) keeps the per-path route, and `contrib-refresh` names the reason. The
[full rule](docs/PUBLICATION_READINESS.md#the-documentation-class-rule) lists each condition exactly.

### New forms, titles and Ace packages

Stage the new file and run `make contrib-refresh`. A qualifying issue form, game description or Ace package
needs no admission. The [rules](docs/PUBLICATION_READINESS.md#issue-forms-title-manifests-and-ace-packages)
give the file names, formats and limits. Deleting or renaming a file still needs a maintainer.

**If the tool refuses, say so in the pull request.** It exits non-zero, prints a code, and writes
nothing. A maintainer then admits, withdraws or resolves the path; you never need to work around the
refusal.

| Refusal | What it means | What to put in the pull request |
| --- | --- | --- |
| `NEW_PUBLIC_PATH` | No class rule covers the new path. The message says why. | Where the file came from: written by you, or derived from which project, at which revision, and under which license. |
| `REMOVED_PUBLIC_PATH` | Your change deletes a path that has a public entry other than a test the ledger lists under the rule (one with no record of its own). | That the path is gone and why; a maintainer withdraws the record. |
| `POLICY_CHANGED` | The source policy profile (`assets/public_source_profile.json`) changed beyond what the class rules cover. | That you changed the profile and why; profile edits are a maintainer decision. |
| `UNRESOLVED_ENTRY` | A changed path's public entry still carries no resolved claim. | Which path it is; a maintainer resolves the record. |
| `CHANGED_PATH_NOT_PUBLIC` | A path that exists before and after your change has no entry in the committed ledger. | Which path it is and where its content came from. |

The other codes are about the invocation, not about a path: `CANDIDATE_INDEX_STALE` means you
have unstaged edits (run `git add`); `TRUSTED_BASE_REQUIRED` means the revision given with `--base` could not be
found, and `TRUSTED_BASELINE_MISSING` that it has no common ancestor with your head (run `git fetch origin`, then the
script without `--base`); `CANDIDATE_TREE_INVALID` means the staged tree could not be
read; `LEDGER_INVALID` means the staged ledger or the base tip's failed validation, and `BASE_LEDGER_INVALID` that the
common ancestor's ledger can't be read (damaged JSON or a malformed entry); `GENERATED_LEDGER_INVALID` means the
public ledger's own validator refused the common ancestor's ledger or the regenerated one. Read the message after the
code first: it says what is wrong and, in most cases, for which path. A fault in the ancestor's ledger is the
maintainer's to repair; report a bug in the tool only when that ledger is sound;
`CANDIDATE_POLICY_MISSING`, `CANDIDATE_POLICY_INVALID`, `BASE_POLICY_MISSING` and `BASE_POLICY_INVALID` mean
`assets/public_source_profile.json` is absent or unreadable in your tree or in the base, so restore it. Exit codes: 0
refreshed (or `--check` reported), 1 refused, 2 the verifier rejected an input, 3 the refreshed
files could not be staged.

**What a provenance failure means for you.** When the only findings are
`TRUSTED_PATH_MISSING`, `TRUSTED_PATH_UNQUALIFIED`, or a new path the publication scope has not
admitted yet, the job summary says so in its heading, `Provenance: a maintainer admits N new
file(s) -- nothing for you to do`. That is the gate's real answer, not a reprieve — the check still fails
closed until the admission lands. The same heading also covers an existing test the class rule no longer admits
([which code, and what to do](#new-test-files)). Any other finding
(`CONTENT_MISMATCH`, `CLAIM_UNBACKED`, `EXPORT_FIELD_MISMATCH`, a policy or CI finding) is about your change and is
yours to fix, except the two `VENDORED_ROW` findings below. The summary distinguishes the two so a new file never
reads as a mistake you made.

A `VENDORED_*` finding means a file that a `PROVENANCE.md` manifest lists as imported byte-identical no longer
matches the blob ID or SHA-256 in its row. It can also mean such a row was removed or reclassified. The check
compares every pull request's tree with those rows. If you meant to change the file, mark the row
`imported + LOCAL DELTA`, keep the upstream notices, and add a one-line modification note to the file. Otherwise,
restore the upstream bytes. To update an import to a new upstream revision, change the file and its row together.
Changing the row of a landed byte-identical import, or moving it to LOCAL DELTA, reports `VENDORED_ROW_REPINNED` or
`VENDORED_ROW_LOCAL_DELTA`. That is a maintainer's step, not a mistake: the check stays red until a maintainer
approves the new bytes, or re-admits a file that has not landed yet.

### What the pull-request checks mean

A pull request from a fork runs the checks below that its changed files route, on each push; a Draft runs only the
quick checks (the first two rows, the public export audit, `Generated files and repository lints`, the routed
early gates and `CI quick checks`), and the full Python, native, canary, Windows, installer,
guest-fixture, coverage and Android jobs and `CI required` show as skipped. The maintainer's own branches
follow the tiers in [Quick and full checks](docs/CI.md#quick-and-full-checks).

| Check | What it verifies | If it fails |
| --- | --- | --- |
| Classify change | Which areas your change touches, so only relevant jobs run | Rarely fails; ask a maintainer |
| Hygiene and security | pre-commit hooks: Ruff, whitespace and encoding, publication safety, secret scanning; the tracked-tree reference ratchet (`tools/tree_lint.py --check`), the core runtime purity gate (`tools/purity_gate.py`), a Betterleaks scan of the commits the pull request adds, and the Betterleaks canaries; then, as later steps of the same job, the main smoke when it runs here (its row is below) and markdownlint when Markdown changed | Run `python -m pre_commit run --files <your files>` locally; for the ratchet or purity step, `python tools/tree_lint.py --check` or `python tools/purity_gate.py`; for the Markdown step, `make contrib-check`, or the [documentation check](#the-full-gates) with `--no-globs <file>`. A new file that no class rule covers keeps this check red until a maintainer admits it ([What admission means](#what-admission-means-for-your-pull-request)); locally an eligible new file is only an `ADMISSION_PENDING` warning |
| Python tooling gates (0–5) | The `tools/` unit tests, split into six shards (five for a recipe-only `Makefile` edit) | Run the failing test module with `python -m unittest tools.<module>` |
| Native and translation gates | Strict C builds (`-std=c99`/`c11 -Werror`) and runtime selftests on Linux | Compile the changed C file with the flags shown in the log |
| Linux GCC 16 canary, Linux arm64 canary | Both run nightly and on manual runs. Pull requests show both as skipped. GCC 16 builds the native core suite and the display smoke in a pinned Fedora container. The arm64 runner also runs the FPU conversion and media selftests. Neither is required, so a red canary does not block a merge | Read the failing step; [GCC 16 canary](docs/CI.md#gcc-16-canary) and [Linux arm64 canary](docs/CI.md#linux-arm64-canary) say what each runs |
| Windows runtime compile gate (smoke-ladder-fuzz, player, homebrew, routes, cosim, selftests) | The runtime builds with MSYS2 UCRT64 on Windows; each of the six jobs runs its parts one after another | Check Windows-only APIs and headers; the failing step names the part |
| Windows installer build and install check | When the change routes the installer and the Windows runtime gate passed: the installer tests with a hash-pinned Inno Setup, then the installer built twice from the Windows player package, verified, and checked byte-identical | Read the failing step; `python -m unittest tools.test_installer` runs the installer tests locally |
| Trusted provenance attestation | Your change against the private trusted ledger | Provenance mismatches are handled by a maintainer |
| Fork provenance check | Runs only in a fork, in place of the attestation: the trusted publication audit and public-ledger self-consistency on your exact tree ([docs/FORKING.md](docs/FORKING.md)) | Read the listed findings; the fork's maintainer admits new paths |
| dependency-review, OSV | Dependency scans | Read the finding; ask if unsure |
| CodeQL | The static security scan. It runs when a maintainer batches or dispatches the pull request; until then GitHub shows it as expected and waiting | Nothing while it waits: that is not a failure. When it reports, read the finding; ask if unsure |
| Public export audit | When the change touches the publication controls, or every area runs: the publication gates and the public-safe export candidate, which must fail closed without the trusted ledger and leave nothing at the requested path | Read the failing step in the job log. A provenance finding in the publication audit (a missing or unresolved claim) stops the job before the candidate audit, so the step then says it failed for a reason other than the named fail-closed candidate audit; fix that finding first |
| Guest fixtures built from source | When the Python, Windows or installer gates run: the profile-zero fixture built from source and checked against its digests, its HLE import gate, Nakagawa Font Copy, and the homebrew fixtures the Windows homebrew part runs | Read the failing step in the job log |
| Main smoke steps of Hygiene and security | The compact import and publication smoke (`tools/import_audit_gate.py`) and the provenance record gap check. This job runs them only on a push to `main` that does not start the native gates. When the native gates run after a push to `main`, and on every manual, nightly and merge-group run, their `core` part runs the same commands instead. On pull requests this job's two steps are skipped; one that runs the native gates runs the commands in `core` | Run `python tools/import_audit_gate.py` and `python tools/provenance_record_gap.py --check` |
| Android launcher build | When the native gates run: the Android launcher builds into an APK with Gradle and the pinned NDK, and the APK carries its native libraries | Read the failing step in the log; [`docs/ANDROID_DEVELOPMENT.md`](docs/ANDROID_DEVELOPMENT.md) has the local build |
| C coverage (informational), Upload coverage to Codecov (informational) | Coverage measurement only: the upload sends the Python tooling gates' coverage to Codecov when they ran; C coverage runs only nightly and on a manual run, so a pull request shows it skipped. Neither is required, and an upload failure or a Codecov outage never fails a gate | Nothing in your change to fix ([Coverage](docs/CI.md#coverage)) |
| Static analysis (informational) | On a manual run only, so a pull request shows it skipped: cppcheck and a small set of clang-tidy's checks read the project's own C sources and list what they find. Not required | Nothing in your change to fix ([Static analysis on request](docs/CI.md#static-analysis-on-request)) |
| nk_json parser (AddressSanitizer) | Only when the change touches `src/core/nk_json.c`, `src/core/nk_json.h`, `tests/fuzzers/`, `.clusterfuzzlite/` or its workflow: ClusterFuzzLite fuzzes the changed parser code under AddressSanitizer. Not required | Read the crash in the log ([ClusterFuzzLite C fuzzing](docs/CI.md#clusterfuzzlite-c-fuzzing)) |
| Build site | Only when the change touches the project website (`docs/index.html`, its share card, screenshots or clip, `tools/test_site_mobile.py`) or its workflow: the site is assembled and rendered at phone and desktop widths | Run `python -m unittest tools.test_site_mobile` (its browser half reports SKIP without Playwright and its Chromium) |
| Generated files and repository lints | On a quick run: the outputs `regen_all.py --check` verifies are current, the documentation lints and the README image tests pass, format specifiers in the portable core are 32-bit clean, and the tools mypy baseline holds | Run `python tools/regen_all.py --check`, `python -m unittest tools.test_lint_docs`, `python -m unittest tools.test_readme_images`, `python tools/format_portability_check.py` or `python tools/mypy_baseline.py`, whichever the log names |
| Quick Linux C compile, Quick Python tests (selected), Quick player UI tests | On a quick run only, each when your changed paths route it: every CMake target built with the strict Linux flags (the default and the Release configuration) after a C, C++ or CMake change; a time-limited selection of Python tests and tree readers; the player UI tests after a change under `src/player/` or `src/ui/`, to their tests or to a document a native test reads. The full checks run the same commands again before landing ([Early gates](docs/CI.md#early-gates)) | Run the command the failing step shows; for the Python job, `python -m unittest tools.<module>` |
| CI quick checks | The aggregate of the quick checks, the routed quick jobs above included | Fix the failing job it names |
| CI required | The aggregate of the full checks; skipped on a quick run | Fix the failing job it names |
| Trusted CI verdict | The status the `main` ruleset requires. The default branch's copy of the verdict looks for five jobs: `CI required`, `Hygiene and security`, `OSV Vulnerability Scan`, `dependency-review` and `Trusted provenance attestation`. For each it takes the newest eligible run for your head that was not cancelled, and asks for exactly one job of that name that passed. A run is eligible when it comes from the workflow and the event the verdict expects; an attestation started from `main` and a run GitHub refused have rules of their own ("The attestation's two routes" in [Trusted CI verdict](docs/CI.md#trusted-ci-verdict)). `CI required` stands for the full checks your change routes; a job marked informational does not count. The verdict also refuses a change to a workflow, an action or a CI tool until a maintainer approves it | Fix the job it names; a CI change waits for the maintainer ([Trusted CI verdict](docs/CI.md#trusted-ci-verdict)) |

Automated reviewers' comments are advisory, but every review thread must be resolved before a merge (the branch
ruleset requires it).

## Contribution rights

A contribution to Nakagawa Recomp is provided under the project's license, GPL-3.0-or-later (GitHub's Terms of Service, "inbound = outbound"). Every pull request confirms, with a box in the template, that its author wrote the change or has the right to submit it under that license.

A **Developer Certificate of Origin (DCO 1.1)** sign-off is welcome but optional. If you add one, sign off each commit as you make it:

```text
Signed-off-by: Real Name <email@example.com>
```

- Use `git commit -s` to automatically append this line. Only the person who wrote a commit may sign it off, and no tool or agent adds one for anyone.
- A pull request without sign-offs is not blocked for that reason; the maintainer may merge it. The same goes for a box you forgot to tick or a disclosure you left out: the maintainer asks in review instead of closing the pull request. Of these paperwork items, only borrowed code has a firm rule, because the license requires it: name where it came from, and it must be under a GPL-compatible license.
- Neither the confirmation nor a sign-off is a copyright assignment—you retain ownership of your original contributions.
- Disclose third-party source origins and AI-assisted generation separately in pull request descriptions. Commits that an AI tool helped produce end with one `Assisted-by:` line per tool, in the form [docs/AI_USAGE.md](docs/AI_USAGE.md#disclosing-ai-help-in-commits) describes.
- For complete policy details and how to add sign-offs to your own open pull request, see [docs/DCO_POLICY.md](docs/DCO_POLICY.md).

## Development setup

Follow the [authoritative development baseline in docs/SETUP.md](docs/SETUP.md), which lists the toolchain. The
native player is the repository's only graphical interface; the command-line tools are for development.

## Contributing without a game disc

Most work needs no game, no disc and no PSP. The repository builds and tests with synthetic fixtures that it
generates itself, so you can set up, change code and prove the change without anyone's retail data. The
commands below run from the repository root. On Windows, put MSYS2 UCRT64's `bin` folder on `PATH`.
On Linux, activate the [Python 3.15 environment](docs/LINUX_DEVELOPMENT.md#prerequisites) first.

| Check | Windows | Linux | What it proves |
| --- | --- | --- | --- |
| Build tools | `python tools/nk_doctor.py --scope build` · seconds | `python tools/nk_doctor.py --scope build` · under 1 s | On Linux, checks Python, gcc and Make. Check SDL3, Vulkan and PSPDEV separately. |
| Display | `mingw32-make --no-print-directory display-smoke` · a few minutes | `make CC=gcc GAME_NAME=ci BUILD_DIR=build/ds-check display-smoke` · 4 min | Builds a synthetic fixture through the generator, compiler and runtime and checks the presented frame. |
| Native core | `mingw32-make --no-print-directory native-core-tests` · a few minutes | `make CC=gcc GAME_NAME=ci BUILD_DIR=build/nt-check native-core-tests` · 20 min first run, 16 min on repeat | Exercises CPU LLE, dispatch, memory, GE and the UI core; scheduler changes run `sched-selftest` ([below](#the-full-gates)). |
| One Python module | `python -m unittest tools.test_lint_docs` · seconds to a minute | `python -m unittest tools.test_lint_docs` · 10–13 s | Replace `tools.test_lint_docs` with the module that matches your change. |
| Documentation | `python -m unittest tools.test_lint_docs tools.test_dco_policy` · seconds | `python -m unittest tools.test_lint_docs tools.test_dco_policy` · 10–14 s | Checks the documentation and DCO policy. |
| Changes since the base | `mingw32-make contrib-check` · about a minute for docs | `make contrib-check` · 7 min for changes to this file and the Linux guide | Runs the gates selected for your changed files (see below). |

Windows times are estimates. The Linux times are individual runs on Ubuntu 24.04 under WSL 2
with a Ryzen 9 5900X (12 cores, 24 threads), Python 3.15.2 and serial Make. Other work was
running on the same machine. Allow extra time for a first build.

Two more routes also need no game:

- `mingw32-make production-smoke`, `platform-ladder` and `cosim-selftest` exercise the two-phase pipeline,
  relocations, the scheduler and AOT-versus-interpreter parity on synthetic inputs
  ([docs/SETUP.md](docs/SETUP.md#public-synthetic-verification-routes)).
- The source-owned PSP demos and the oracle fixtures under `tests/fixtures/` build with PSPDEV, the PSP toolchain,
  which on Windows runs inside WSL 2 (`mingw32-make showcase showcase-smoke`; setup in
  [docs/SETUP.md](docs/SETUP.md#showcase-demos-on-windows-wsl-2-and-pspdev)). They need no disc either.

The full Python suite (`python -m unittest discover -s tools -p "test_*.py"`) takes over an hour, because it
also runs heavy native fixtures. Hosted CI runs it in shards before a change that needs it lands
([which changes](docs/CI.md#workflow-topology)): on the landing batch, and on a pull request that runs the full
checks. So run only the modules for the files you changed.

What does need your own copy of a game: building or running a title (`tools/nk_manager.ps1 -Action BuildFull` with a
title manifest, the [library sweep](docs/COMPATIBILITY.md#library-sweep-scoreboard), `make verify` and the private-title routes) and matching work in a
decompilation project. What needs a physical PSP is labelled `needs-psp-hardware` and you can skip it. Issues
labelled [`no-disc-needed`](https://github.com/Jstar269/nakagawa-recomp/labels/no-disc-needed) are written to be done entirely with the commands above.

## Make a focused change

- Runtime C: follow `.clang-format`, use the prefix of the directory you work in for public symbols (`sr_` in `src/rt`, `nk_` in `src/core` and `src/ui`), `h_` for an HLE handler and `s_` for file-static state, and preserve the `CpuState` ABI.
- Python: follow `pyproject.toml`; update or add a focused test when changing codegen/tooling behavior.
- Documentation: update the maintained document, not an archived investigation. Keep `docs/STATUS.md`
  concise and link the canonical GitHub issue. When you confirm a defect or limitation, update its canonical
  issue, and `docs/STATUS.md` in the same change only if one of that page's statements changes;
  label hypotheses and informational notes explicitly.
- Preserve existing SPDX, copyright, and provenance notices. For a new file, use an SPDX identifier only when its origin/license are actually known; do not invent a copyright owner or provenance claim.
- For project-authored source, use `GPL-3.0-or-later`; for inherited/upstream-derived source, preserve the SPDX identifier and notices required by its provenance record.
- Keep the core generic ([AGENTS.md section 6](AGENTS.md#6-correctness-and-evidence)): no title-specific branch, title-keyed override or private guest address in `src/rt/` or generic `tools/` code. Behavior one game needs goes in its manifest/config, with evidence, a regression or route, and a retirement criterion.

### Launcher strings

Keep text written by launcher screens and shared widgets in the English catalog in
[`src/ui/nk_ui_text.h`](src/ui/nk_ui_text.h). Give each message a stable ID that describes its purpose.
For example, the Library's move prompt is `NK_UI_EN_LIBRARY_MOVE`; the screen uses
`NK_UI_STR(LIBRARY_MOVE)`. The macro expands to a string literal, including in static menu descriptors.
Keep a whole formatted sentence together and preserve the type and order of its format arguments.
Give a singular and a plural form separate IDs. A value the user, the game or another library supplies (a
title, a path, a count, a library's own error text) goes in as a format argument, never into the message
itself.
Use model values and control IDs for decisions. Labels can change with the language.

Where each kind of text belongs:

| Text | Where it goes | What checks it |
| --- | --- | --- |
| Launcher screens and shared widgets (`src/player/ui`, `src/ui`) | The catalog, through `NK_UI_STR(<ID>)` | `PlayerUiStringSourceTests` in `tests/native/test_player_ui.py` |
| The in-game overlay's pages (`src/rt/overlay`) | The catalog, as `NK_UI_EN_OVERLAY_*` IDs. The runtime reads them through `src/ui`, not the launcher | The same test |
| Words the runtime draws itself: the notes it puts on the pause menu, the notices, messages, dialogs, on-screen keyboard and HUD over the game (`src/rt`) | The catalog, as `NK_UI_EN_RUNTIME_*` IDs. The file that draws them includes `src/ui/nk_ui_text.h` and links nothing for it | The same test: it sweeps the files that only draw, and checks what the others hand to the window |
| Errors and notices the player builds outside a screen for a card or notice to show: the update check and installer (`src/player/update_check.c`), status, retry and preflight text in `src/player/player_state.c`, launch refusals in `src/core/nk_launch.c` | The catalog. Core code includes `src/ui/nk_ui_text.h` itself, as `src/core/nk_title_manifest.c` does, so it needs nothing from the launcher | The test covers `update_check.c`. The others are moving into the catalog under [#2953](https://github.com/Jstar269/nakagawa-recomp/issues/2953) |
| Data shown or read as it is: error codes, file and folder names, JSON and settings keys, input-profile key names, format mnemonics | A literal beside the code that uses it, never translated | The test's per-file rules name each kind it allows |
| Diagnostics for stderr or the session log, never drawn | A literal | Files the test lists as sink-only get only its call-site check |

A translation header defines `NK_UI_LOCAL_<ID>` for every English ID. A build selects that header with
`NK_UI_TRANSLATION_HEADER`. English is the only catalog shipped to players. Run
`mingw32-make nk-ui-player-screens-selftest` for the English snapshots.
`mingw32-make nk-ui-player-pseudo-selftest` compares English and longer, accented strings across
screen sizes and reports clipping and truncation. `mingw32-make player-ui-pseudo-smoke` starts a
separate SDL launcher build and checks its translated Enhanced settings text.

## Verify

### The fast path: one command

```bash
make contrib-check          # Linux
mingw32-make contrib-check   # Windows (MSYS2 UCRT64 on PATH)
```

`contrib-check` uses changes since the merge base with `origin/main` and local edits to select
gates. A deleted path, committed, staged or unstaged, selects gates like any other change; the
gates themselves check only the files that remain. If Git cannot list the changes, the check stops
with that error instead of running on an empty list. The gates are Ruff,
Python test modules selected for the changed paths, a strict `-Werror` C compile of the changed C,
markdownlint and the documentation-freshness lint for changed Markdown, the core runtime purity gate, and the
publication-safety audit.
A changed C file that a vendored folder's
`PROVENANCE.md` lists as imported upstream code (byte-identical or a LOCAL DELTA, in the FFmpeg
subsets under `src/rt/` or in libchdr) is compiled with the flags the build uses for that folder
instead, so upstream's own warnings do not fail it; project files in those folders keep the strict
line. It finishes in minutes; a documentation
change takes about a minute. It is a *subset*: `make check` and `make readiness` remain the
authoritative gates, and CI still runs the hosted matrix.

For Markdown, `contrib-check` runs the version of `markdownlint-cli2` that hosted CI runs. It installs
nothing. Without Node.js it reports `SKIP`. With Node.js but no matching linter it fails and names the
`npm ci` line of the [documentation check](#the-full-gates). Run that line once with network access, then retry.

Each Python test module runs in a `unittest` process of its own, in parallel lanes (two by default;
see below). Its time limit is six times its measured seconds in `tools/ci_test_weights.json`, never
less than 30 minutes (60 for `tools.test_player_package_route`), and counts from that module's own
start, so slow modules before it do not spend it. A module's output goes to temporary files, so a
process it leaves behind cannot hold the step, and every process it started (the player, Make, the
compiler) is stopped when it ends. A module that passes needs `unittest`'s closing `OK`; one whose
process ends without it is a `FAIL` with its exit status and the last test it started. A module that
ends with `OK` although no test of it is known to have run is a `SKIP`, not a `PASS`: every test
skipped (the line gives the reasons), or `unittest` counted skips that its result lines do not
account for and that could cover every test, so the gate cannot tell. A module that takes longer
than its limit is stopped and reported as a `FAIL` naming `UNITTEST_TIME_LIMIT`, the module and the
last test it started; no further module starts after it, and those left are listed as not started,
so a hang costs one limit, not one per module. Ctrl+C, or `SIGTERM` (Ctrl+Break on Windows), stops
the running modules and starts no more. On Linux and macOS a module's processes are its process
group, so a process that leaves it (`setsid`) is not stopped; on Windows they are its job object.
Each module's result and time is printed as it finishes. The modules run in up to
`CONTRIB_TEST_JOBS` lanes in parallel, two by default, packed by those measured seconds as the
hosted shards are (one lane per 300 measured seconds at most, so a light selection runs in one
lane). The modules that change tracked files (that file's `separate` groups) then run afterwards,
one at a time. Parallel lanes share your checkout and memory: set `CONTRIB_TEST_JOBS=1` to run the
modules one after another, or a larger number when nothing else is running.

A changed tool that has no test module of its own name (`tools/codegen.py`) runs the test modules
that import it or run it, up to `TOOL_READER_SECONDS` measured seconds in all, those named after the
tool first and then the quickest. The summary names the ones left out. Any changed file that no test module
was chosen for and no other gate checks, such as a file under `mk/`, a PowerShell script or a workflow, is
`NOT_RUN` with its name. `OK` covers neither; hosted CI may check them.

Narrowing is opt-in, module by module. Each entry in `NARROWABLE_MODULES` in
`tools/contrib_check.py` records a review of the module's test classes. When a module on
that list is selected only because it names a changed file under `src/` or `tests/native/`, a
class the review lets it drop is left out unless its
own body names that file, it subclasses a class that runs, or it names one. Every other class runs:
the ones the review keeps (they list or compile sources at run time), any class added since the
review, and any dropped class whose run-time reads (a directory listing, a started process, a parsed
data file, a call into another tool) no longer match what the review recorded.
`TestNarrowableModuleReviews` fails in the last two cases until the review is brought up to date. A
class that starts make still runs when the change touches a file a parse of the Makefile reads
(`MAKE_PARSE_SOURCES`).

A changed file under `src/` or `tests/native/` selects the test modules whose text names it, their own or a
`tools/` helper's they import. A few modules are not selected whole (`SOURCE_TEST_EXCLUSIONS` in
`tools/contrib_check.py`), because their paths are samples or because they take long. Of these, each class
that names the file still runs, unless `SAMPLE_PATH_CLASSES` lists it. A name outside a class selects nothing.
Such a module, and one left out for its time, is printed as not run whole here.

Two kinds of quick test run for a file they do not name: one that lists its folder (`TREE_READER_TESTS`), and,
for a file that another source includes, one that names that source and starts a compiler, if it is measured
at `INCLUDE_READER_SECONDS` or less. Any other test that opens a file without naming it is not selected.

`tools.test_contrib_check.TestTreeReadersAreDeclared` keeps that list whole, and runs when a changed `tools/`
module lists folders. It follows a `glob` or `rglob` whose folder is written out (`ROOT / "src" / "rt"`, a name for
it, a loop over a written tuple of folders) and names every other one whose pattern fits a source file. For one it
names, write the folder where it is listed, or enter in `TREE_READER_DECLARED_SCANS` what it lists: `()` when that
is no source tree.

A change to prose documents is narrowed the same way, by a separate list in the review
(`document_drop`). The prose documents are `AGENTS.md`, `CONTRIBUTING.md` and `README.md` at the top
of the checkout and the pages directly in `docs/`. Deeper folders such as `docs/cleanroom/` are
excluded. `TestNarrowableModuleReviews` checks direct Makefile inputs, package notices and listed
third-party files. A class review also checks indirect reads by tools and subprocesses. For
example, building an HLE manifest reads the hardware evidence page.
A class on that list is left out unless a string in its code names the changed page, it subclasses a
class that runs, or it names one; a page named only in a comment selects the module as before, but
then only the classes not on that list run. The player package route's build class is the one on
that list there, so a change to `README.md` or a release page does not rebuild the player. A page
never widens what a source change may leave out: when the change also touches a file under `src/` or
`tests/native/`, a class on the document list stays out only if the source review lets that change
drop it too, so a page beside a player source still rebuilds the player.

Some reviews cover just one page. When only `docs/SETUP.md` changes, the production smoke module
runs its player text checks without building packages. When only `AGENTS.md` changes, the HLE
manifest module keeps its evidence and triage checks that can follow citations. Both modules
run in full when selected alongside any other changed file. A helper can read another page
without the test naming it directly.

Every module not on the list runs whole, and so does a listed module when it names the file outside
a class, when it defines `load_tests`, when a module-level statement names a class that runs, when a
class that runs is not plainly a `unittest.TestCase` (a mixin, or a base imported from another file),
and when any other rule selects it (a changed tool, the test file itself, a data file or a document
it reads that is not a prose document, or a tree it scans: `TREE_READER_TESTS`, even when that names
one of its classes). Every selected module runs whole when the change adds, removes or renames a file
under `src/` or `tests/native/`, committed or not, since a class that lists those trees would see the
new set, and when the change touches any file that is neither under those trees nor a prose
document (the Makefile, `mk/`, a tool or test helper, a fixture, this router), since a class left out
could read it. The narrowed classes are printed with `NARROWED`, the module's own line says it ran
only some classes, the summary line says which modules did, and `CONTRIB_WHOLE_MODULES=1` runs every
selected module whole. Hosted CI runs every module whole.

Ruff, the strict compile, markdownlint, the documentation-freshness lint, the core-purity gate and the
publication gates do not depend on the test modules. They run while the Python step runs, except
when a selected module edits tracked files (a `separate` group), since the publication audit reads
the tracked tree; then they run after it. They also run in parallel with one another, but a run
starts at most three heavy jobs at once by default: beside two lanes of test modules, one of these
gates; beside one lane, two; with no test module, three. Set `CONTRIB_GATE_JOBS` to choose how many
of them run at once. However they finish, the summary lists each gate once, in the same order.

What the Python step does not stop or catch:

- On Linux and macOS a process that leaves its module's process group (`setsid`) keeps running, and a
  module stopped at its limit is still reported with "its processes were stopped". If the gate itself
  is killed with `SIGKILL`, the module running then is not stopped either.
- On Windows a module's processes cannot leave its job object: a test that starts a process with
  `CREATE_BREAKAWAY_FROM_JOB` gets `PermissionError`.
- The `OK` rule reads `unittest`'s output. A line that begins `Ran N tests in`, printed after the `OK`
  line, fails a module that passed; a test that prints a summary and `OK` of its own and then ends its
  process with `os._exit(0)` passes.
- The `SKIP` rule reads `unittest`'s output too. A test whose every subtest skips counts as a test
  that ran. A skip whose result line a process wrote into cannot be read; when the skipped tests
  that were read and the skips that were not could together cover every test, the module is a `SKIP`
  that says the gate cannot tell, even if an unread skip was a subtest's or a fixture's and a test ran.
- Known from the code, not seen in a run: restoring a `SIGTERM` or `SIGBREAK` handler that was
  installed outside Python raises `TypeError`; a failure to stop a module's processes when the module
  ends normally is not reported; and on Linux and macOS that stop signals the module's process group
  after its first process has exited, so it could in principle reach a new group that reused the id.

`contrib-check` is a local pre-push helper with its own smaller gate set — not a representation of the hosted
matrix, and not evidence that a pull request is ready to merge. A green `contrib-check` does **not**
stand in for:

- **Windows runtime compile gate** — the runtime build, `native-core-tests` and the selftests on
  MSYS2 UCRT64. `contrib-check`'s strict compile goes no further than `gcc -fsyntax-only` over the
  changed C files on your own host: it does not build the Windows runtime objects, run
  `native-core-tests`, or run the Windows selftests. It compiles against whatever headers your host
  has, so a unit that includes an SDK header (SDL3, for example) needs that SDK installed locally.
- **CodeQL, dependency-review and OSV** — the hosted static and dependency security scans.
- **Trusted provenance attestation** — your head commit checked against the private trusted
  ledger, which only a maintainer can run.
- **CI required** and **Trusted CI verdict** — the aggregate of the full checks, and the status the
  `main` ruleset requires.

`contrib-check` is a `Makefile` target, not a workflow: no hosted job invokes it (the pull-request
template points contributors at it instead). The evidence a pull request needs is the hosted check
set on its exact head commit — see [docs/CI.md](docs/CI.md) for which jobs run for which changed
paths and what each one means.

In `contrib-check`'s output, every gate reports one of these outcomes, and they are not interchangeable:

| Outcome | Meaning |
| --- | --- |
| `PASS` | The gate ran and the change satisfies it. |
| `FAIL` | The gate ran and the change does not satisfy it. This fails the target. |
| `SKIP` | The tool is not installed in this environment, or no test of a selected test module is known to have run: every test skipped, or the gate could not tell (the line gives the reasons). **Not a pass** — install what is missing and re-run. |
| `NOT_RUN` | A gate did not apply or could not run, a module never started, or a changed file went unchecked. The line says why. |
| `MAINTAINER-SIDE` | Publication findings only a maintainer can clear, by regenerating the controls. Printed, never hidden, and never counted as your failure. |

The helper uses the hosted classifier in `tools/ci_paths.py` and selects its own local gates and Python
test modules. Set `CONTRIB_BASE` to measure against a different base
(`make contrib-check CONTRIB_BASE=upstream/main`; `mingw32-make` on Windows).

### The full gates

Run checks proportional to the change:

```powershell
.\tools\nk_manager.ps1 -Action Test  # Windows only (PowerShell); uses the public synthetic manifest by default
mingw32-make --no-print-directory native-core-tests  # runtime change
mingw32-make --no-print-directory display-smoke      # codegen/pipeline change: full build of a synthetic fixture, no game needed
python -m unittest tools.test_<name>                 # each Python test module that matches a file you changed
python tools/tree_lint.py --check
python tools/lint_docs.py
python tools/publish_audit.py --tracked-only --worktree --public-scope --provenance-self-consistency
python -m pre_commit run --all-files
```

These are the gates [AGENTS.md section 9](AGENTS.md#9-validation-and-gate-routing) requires. Run the
local focused gates for each changed surface before the push, and the hosted ones a row names on the published head:

| Changed surface | Focused first gate |
| --- | --- |
| `tools/codegen.py`, analysis, or imports | relevant `tools/test_codegen_*.py` and `python tools/import_audit_gate.py` |
| `guest_interp`, `recomp`, or dispatch | `tools/test_dispatch_c.py`, `tools/test_dispatch_call_boundary.py`, cosim tests, then native selftests |
| scheduler/HLE lifecycle | `tools/test_sched_invariants.py` and `mingw32-make --no-print-directory sched-selftest` |
| FPU/VFPU conversion | relevant `tools/test_*fpu*.py` plus `fp-convert-selftest`/`vfpu-interp-selftest` |
| publication/provenance | `tools/policy_sync.py`, both publication-audit legs (the command above, with and without `--worktree`), and `tools/modified_file_notice_audit.py` |
| docs and agent policy | `python -m unittest tools.test_lint_docs tools.test_dco_policy`, markdownlint (below), and `python tools/audit_public_issue_links.py` |
| workflow/configuration | Local: `tools/test_ci_paths.py` and pre-commit. On the published head: the full applicable hosted matrix. While `NK_CI_TIERS` is `on`, a Ready pull request from a fork runs it on every push, and for one from a branch of this repository a maintainer adds the `ci-full-matrix` label and re-runs all jobs of its `CI` run. While it is not, every Ready pull request runs it ([Quick and full checks](docs/CI.md#quick-and-full-checks)). A change to a CI-protected file (workflows, `.pre-commit-config.yaml`, `tools/requirements-lock.txt`, the CI and publication-gate tools; the `CI_CHANGE_UNAPPROVED` row in [Trusted CI verdict](docs/CI.md#trusted-ci-verdict) is the list) fails `Trusted CI verdict` until the maintainer approves it ("Approving a CI change" in that section): say in the pull request that it needs that approval |
| LLE CPU / domain modes | `tools/test_cpu_lle.py`, `tools/test_domain_mode.py`, then `mingw32-make native-core-tests` |

The whole Python suite
(`python -m unittest discover -s tools -p "test_*.py"`) is not on this list: hosted CI runs it in shards before a
change that needs it lands (on the landing batch, and on a pull request that runs the full checks), so run it
locally only when hosted CI cannot
([what hosted CI does not run](docs/CI.md#what-hosted-ci-does-not-run)).

To rebuild a game you own, pass its local title manifest:
`.\tools\nk_manager.ps1 -Action BuildFast -TitleManifest <your manifest> -GameName <name>` for a runtime-only change, or
`-Action BuildFull` after a codegen or pipeline change ([docs/SETUP.md](docs/SETUP.md#3-build)). Hot Shots Tennis
(`assets/titles/hst-ucus98701.json`) is the retail manifest the repository carries today. Keep private bindings and
game inputs local. A new public title manifest meets the
[title manifest class rule](#new-forms-titles-and-ace-packages) or needs a maintainer's admission.

Pass `--worktree` when auditing by hand: it reads the bytes on disk. The bare `--tracked-only`
form reads staged Git blobs, which is correct for the pre-commit hook (it stashes unstaged
changes first) but silently skips anything you have edited and not staged.

For documentation changes:

```powershell
npm ci --prefix .github/markdownlint --ignore-scripts
node .github/markdownlint/node_modules/markdownlint-cli2/markdownlint-cli2-bin.mjs
```

The first line installs markdownlint and is needed once, and again when its version changes. The version is
in `.github/markdownlint/package.json` only. The lock file beside it holds the hash of every package, and npm
refuses one that differs. After changing the version, run
`npm install --package-lock-only --ignore-scripts --prefix .github/markdownlint` and commit both files.

The repository also provides shared pre-commit hooks:

```powershell
python -m pip install pre-commit
python -m pre_commit install
python -m pre_commit run --all-files
```

What the hooks check. Both stages run `ruff-check`, `mypy-tools` (the tools type-check baseline), the generic
hygiene hooks (trailing whitespace,
end of file, YAML, JSON and TOML syntax, merge-conflict markers, private-key detection, files over 25 MiB),
`documentation-freshness` (`tools/lint_docs.py`), `publication-policy-sync` (`tools/policy_sync.py`),
the publication audit (`tools/publish_audit.py`), the modified-file notice audit and the provenance-record gap
check. The commit stage adds a secret scan (`betterleaks`) and a staged-whitespace check. The hooks never need
a game, but they do read the whole tree, so a new file that carries game data, a key or a private path is
rejected before it leaves your machine. Never bypass them with `--no-verify`; fix what they report.

`install` sets up both the commit and the push hook (`default_install_hook_types` in
`.pre-commit-config.yaml`). The publication audit runs at both stages on purpose: the push stage
audits the index, not each pushed commit, and a pushed branch is public, so only the commit stage
checks every commit before it can leave the machine.

The external-oracle `make verify` path requires inputs that are intentionally not in the repository.
When those inputs are unavailable, report the gate as `BLOCKED` or `NOT_RUN`, never as a pass.

### What admission means for your pull request

A new file is a new public path. Unless a class rule covers it, only the maintainer can admit it: the provenance
record is private. Qualifying [tests](#new-test-files), [pages](#new-documentation-pages),
[issue forms, titles and Ace packages](#new-forms-titles-and-ace-packages) need no admission.
In your pull request, say who wrote each new file (and with which AI tool, if any) or, for code from
another project, the project, exact revision and licence. List the new files in the pull request; do not edit `PUBLIC_EXPORT.json` or the ledger to make the check pass. The maintainer admits each new
file's origin: its class and, for imported code, the upstream project, revision and licence. Your later edits to
a file you wrote need no new admission, as long as that claim still holds. The exception is a file imported
byte-identical from another project: the admission binds its exact bytes. To change one, ask first. An update to a new
upstream revision keeps it byte-identical and pins its row in that directory's `PROVENANCE.md` again; a change of your
own moves the row to LOCAL DELTA. Both wait for the maintainer ([what to do](#provenance-controls)).
Removing a published file needs no admission. The maintainer approves the change of the published file list instead
([policy deltas](docs/PUBLICATION_READINESS.md#v4-policy-deltas)); only a test the class rule published needs neither.
Before admitting, the maintainer's tool checks the new files against the rewriting hooks the base branch's `.pre-commit-config.yaml` declares (today
trailing whitespace and end of file) and against Git's LF line-ending normalization. It refuses if either would
change a byte. Run `python -m pre_commit run --files <new files>`, convert any CRLF line endings to LF yourself
(pre-commit does not), and commit the result before asking for admission. The
maintainer then runs the
[trusted refresh](docs/PUBLICATION_READINESS.md#step-by-step-a-pull-request-that-adds-a-public-path)
on the pull request branch and commits what it stages. The **Trusted provenance
attestation** and **Hygiene and security** checks stay red until the admission, which is expected: a pull request
that is otherwise green with only these two red is ready for review. An edit of an existing file needs no admission
as long as the record or class rule behind its claim still covers it. A byte-identical import (above) and a test its
[class rule](#new-test-files) no longer admits are the usual exceptions. Until the admission, the local commit
and push hooks let the commit and the push go ahead and print an `ADMISSION_PENDING`
warning for each eligible new path whose only findings are about admission (the three hooks that do so run verbose, so
pre-commit shows their output on every run). Every other finding, a high-risk path such as a font and an unreadable base
still stop them. Hosted CI switches this off and still fails a new file until the admission
([Pushing before admission](docs/PUBLICATION_READINESS.md#pushing-before-admission)).

## Governance and roles

Nakagawa Recomp is a maintainer-led project.

- **Maintainer** ([@Jstar269](https://github.com/Jstar269)): sets direction, reviews and merges pull requests, owns
  releases, handles security reports ([SECURITY.md](SECURITY.md)) and enforces the
  [code of conduct](CODE_OF_CONDUCT.md). Decisions are made in public issues and pull requests whenever they are not
  security-sensitive.
- **Contributors**: anyone who opens an issue or pull request under this guide.
- **AI agents**: used by the maintainer and by contributors as assistants under [`AGENTS.md`](AGENTS.md); their
  commits say so with an `Assisted-by:` trailer. The person who submits a change is accountable for it, and a human
  maintainer for everything merged.
- **Automated reviewers and CI**: required checks block a merge until they pass; automated reviewers advise. The
  maintainer decides.

**Access to sensitive resources.** Only the maintainer, [@Jstar269](https://github.com/Jstar269), has admin
access to this repository: settings, rulesets, Actions secrets, security advisories, releases, and the private
provenance repository. Dependabot and the review bots can open pull requests or comments but cannot merge or
change settings, and the branch ruleset has no bypass for anyone.

**Granting elevated access.** Before anyone receives write, admin or secret access, the maintainer reviews
their record of sustained, reviewed contributions, requires two-factor authentication on their account,
grants the lowest role that does the job, and records the change in a public issue. Access is removed when it
is no longer used.

## Dependencies

- **Selecting.** A new dependency must be maintained, under a licence compatible with GPL-3.0-or-later, and
  worth more than writing the code; prefer the standard library and existing dependencies. Upstream code is
  vendored only under [Importing compatible source](#importing-compatible-source) (pinned revision, `PROVENANCE.md`, licence kept).
- **Obtaining.** The project's Python build and lint packages come from the hash-pinned
  [`tools/requirements-lock.txt`](tools/requirements-lock.txt) (`python -m pip install --require-hashes -r tools/requirements-lock.txt`); `pre-commit`
  itself is installed separately ([The full gates](#the-full-gates)), and hosted CI pins it in the workflow; the PSP
  toolchain from the release and SHA-256 pinned in
  [`assets/upstream/pspdev.lock.json`](assets/upstream/pspdev.lock.json); the Markdown linter from the hashes in
  [`package-lock.json`](.github/markdownlint/package-lock.json) (`npm ci`); GitHub Actions by full commit SHA.
- **Tracking.** Dependabot checks for version updates monthly. Dependency Review and OSV-Scanner check pull
  requests and merge groups targeting `main`. OSV-Scanner also runs weekly and on pushes to `main`.
  `tools/generate_sbom.py` produces the software bill of materials.

## Pull requests

Use a descriptive branch and commit message, and fill in the
[pull request template](.github/PULL_REQUEST_TEMPLATE.md): it is the checklist. Whether the body says `Closes #123`
or `Tracks #123` is [AGENTS.md section 10](AGENTS.md#10-pr-and-integration-authorization)'s rule
([why the body](#after-your-pull-request-lands)). Update `docs/STATUS.md` only if your change alters one of
its statements; issue and milestone state live on GitHub.

A partial PR does not close an issue merely because CI is green. Record which acceptance criteria
remain unresolved in the issue/PR discussion.

### Draft, Ready and corrections

[AGENTS.md section 10](AGENTS.md#10-pr-and-integration-authorization) points here; these rules bind every pull request.

- Open a Draft after the first valid commit and mark it Ready once it is finished, with its tests and checks run and
  its template filled. A contributor's agent leaves Ready to the person. A finished pull request never stays a Draft, and a Draft is never batched. Hosted CI runs the
  quick checks on a Draft and the full checks before a head lands
  ([Quick and full checks](docs/CI.md#quick-and-full-checks)).
- Ready means finished, not approved. A correction after Ready is pushed to the same pull request, which stays Ready:
  the new head needs the hosted checks of its current tier passing again
  ([Quick and full checks](docs/CI.md#quick-and-full-checks)) and, when the correction is substantive (resolving
  a real conflict in content that is not generated included), a fresh review of that head; a pull request
  already handed to integration is withdrawn until then. A clean merge of `main`, or one whose conflicts are only generated
  content, by the author or the integrator, is not a substantive correction.

### After your pull request lands

The maintainer lands a pull request by rebase-merge, sometimes as one commit of a batch. Either way `main` receives
new commits with your change's content and new commit IDs, so your own commits never appear in `main`'s history.
GitHub then still shows your branch as ahead of `main` and offers to open a pull request from it, although every
file already matches. Do not open one: it would only repeat what landed.

- A pull request that landed alone shows as **Merged**. One that landed in a batch shows as **Closed**, with a
  comment naming the commit on `main` that carries it.
- That is why `Closes #123` goes in the pull request's body: GitHub closes the issue when a pull request that lands
  alone is merged, and the integrator closes it after a batch landing, which leaves the pull request closed rather
  than merged.
- To check that your change is in, look for its commit on `main`, whose subject ends with the pull request's
  number: `git fetch origin` (in a clone of your fork, sync the fork first), then
  `git log origin/main --oneline --grep "(#123)"` with your number.
- Delete the branch, and start your next change from freshly fetched `origin/main`.

Follow [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) in all project spaces, including Discussions. Report
security problems privately through [SECURITY.md](SECURITY.md), never in a public issue or discussion.
