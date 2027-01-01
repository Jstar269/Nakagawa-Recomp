# Forking Nakagawa Recomp

Nakagawa Recomp is GPL-3.0-or-later, and it is meant to outlive any one maintainer. You can fork it
and carry on: fix bugs, add community features, improve Enhanced and Ace modes, and bring up games
nobody has tested yet. This page is the path for a fork maintainer, from the first build to sending
fixes back. It applies to any copy of the repository that is not `Jstar269/Nakagawa-Recomp` itself.

The safety rules come with the fork and do not change: no game data, no console or user keys or credentials, no
firmware, no private captures, no hidden failures ([`AGENTS.md`](../AGENTS.md#hard-limits)). What
changes is who holds the provenance authority. Upstream, the maintainer holds it in a private ledger.
In your fork, you do.

## What a fork inherits, measured

This table was measured on 2026-11-08 at `origin/main` `d573c05`, in a local clone whose remote
pointed at another owner's repository and that had no private ledger. It was never pushed. The clone
added one new tool, one new page and one edit to an existing page, then ran every local gate. The
hosted rows come from reading each workflow, because a clone that is never pushed runs no hosted CI.
"Before" is a fork of that commit; "after" is a fork of a commit that includes this page's tools.

### Hosted checks

| Workflow, job | Before | Why | After |
| --- | --- | --- | --- |
| Every workflow | Off | GitHub turns Actions off in a new fork, and keeps scheduled workflows off, until you turn them on in the fork's **Actions** tab. | Same; turn them on once. |
| `provenance-attestation.yml`, **Trusted provenance attestation** | Fails on every pull request | It needs the `PROVENANCE_AUTHORITY_TOKEN` secret and reads the upstream's private repository, `Jstar269/nakagawa-recomp-history-private`. A fork has neither. | Skipped. It runs only in the upstream, matched by repository ID or name. |
| `provenance-attestation.yml`, **Fork provenance check** | Did not exist | | Runs on a fork's pull requests into its default branch, with no secret (below). |
| `ci-trust-verdict.yml`, **Compute trusted CI verdict** | Fails | It requires **Trusted provenance attestation** to succeed. `VERDICT_READ_TOKEN` is optional; without it the reads use `GITHUB_TOKEN`. | Requires **Fork provenance check** in a fork, everything else unchanged. Advisory unless you add a ruleset (rulesets are not copied). |
| `ci-trust-verdict.yml`, **Record, carry or withdraw CI-change approval** | Never triggers | It reacts to the `ci-change-approved` label, and a fork has no labels. A pull request that changes CI files fails the verdict with `CI_CHANGE_UNAPPROVED` until someone with write access applies it. | Create `ci-change-approved` if missing. [Record the approval](CI.md#trusted-ci-verdict) with a dispatch naming the reviewed head. |
| `provenance-attestation-merge-group.yml` | Starts after each `CI` run; its job is skipped | Its job runs only for merge-queue groups, which a fork has only if it sets up a merge queue. If you set one up, this job needs the upstream's secret and fails. | Same. A fork does not need a merge queue. |
| `ci.yml`, all jobs (**Classify change** to **CI required**) | Run | GitHub-hosted runners. The self-hosted pool is used only in the upstream (`tools/ci_paths.py`, `SELF_HOSTED_REPOSITORY`), and `NK_SELF_HOSTED_*` variables are unset in a fork. On a pull request that adds a file, **Hygiene and security** (publication safety) and **Public export audit** fail until the path is admitted, as they do upstream. | Use the [class rules or admission](#become-your-forks-provenance-authority) below. The export step runs only when routed. |
| `codeql.yml`, **Trusted CodeQL** | Runs on pushes to the default branch | Pull requests are scanned only on `batch/` branches and merge groups, the upstream's landing routes. | Same. A weekly schedule and a manual dispatch also start it; the dispatch can name an ordinary pull request. |
| `dependency-review.yml`, `osv-scanner.yml`, `clusterfuzzlite.yml` | Run | No secret or repository condition. | Same. |
| `pages.yml`, **Deploy to GitHub Pages** | Fails on pushes to the default branch | The fork has GitHub Pages turned off. **Build site** passes. | Same; turn Pages on (**Settings**, **Pages**, source **GitHub Actions**) or ignore the job. |
| `scorecards.yml` | Off | Scheduled only (manual runs work). | Same. |
| `provenance-attestation.yml`, **Showcase demo PRXs (PSPDEV)**, **Candidate binary build and SLSA Build L2** | Manual, from a branch named `main` | Release-candidate jobs. Not run in this measurement. | Same, with a `candidate_sha` input. Two later jobs, **Candidate Linux binary build and SLSA Build L2** and **Staged Linux bundle starts offscreen without system SDL3 (dummy audio, no controller test)**, start the same way. |

### Local gates

| Gate | Before (a new file in a fork) | After (the fork admitted it) |
| --- | --- | --- |
| `python tools/contrib_refresh.py` | Refused, `NEW_PUBLIC_PATH` | Not needed: the admission writes the controls. |
| `python tools/policy_sync.py` | Fails: 2 tracked paths not classified | Passes |
| `python tools/publish_audit.py --tracked-only --public-scope --provenance-self-consistency` (with and without `--worktree`) | Fails: `POLICY_UNCLASSIFIED`, `UNRESOLVED_PUBLIC` for each new path | Passes |
| `python tools/admit_paths.py ... --private-repo <authority>` | Cannot run: no authority exists (a missing folder ended in a Python traceback) | Admits the paths; a missing folder is refused as `AUTHORITY_MISSING` |
| `python tools/provenance_attest_verify.py ... --trusted-ledger <authority ledger>` | Cannot run | Passes: the full trusted verifier, run locally against your authority |
| `mingw32-make contrib-check` | Fails: `publication-policy` (and `publication-safety` not run) | `publication-policy` and `publication-safety` pass |
| `python tools/tree_lint.py --check`, `python tools/lint_docs.py` | Fail for an unreferenced tool or an unindexed page | Same as upstream: reference the tool and index the page. Not a fork problem. |
| `provenance_record_gap.py --check`, `modified_file_notice_audit.py`, `audit_public_issue_links.py` | Pass | Pass |

## Fork, build and test

1. Fork the repository on GitHub, clone your fork, and turn on Actions in the fork's **Actions** tab.
2. Set up the toolchain with [`SETUP.md`](SETUP.md) on Windows 11, or
   [`LINUX_DEVELOPMENT.md`](LINUX_DEVELOPMENT.md) on Ubuntu 24.04 or WSL 2.
3. Build and test from the repository root, with MSYS2 UCRT64's `bin` on `PATH` on Windows:

   ```powershell
   python -m pip install .
   python tools/nk_doctor.py --scope build
   mingw32-make --no-print-directory display-smoke
   mingw32-make --no-print-directory native-core-tests
   mingw32-make contrib-check
   ```

   On Linux, `make CC=gcc native-core-tests` and `make contrib-check`. Run one Python test module
   with `python -m unittest tools.test_<name>`. The [CI routes](CI.md#workflow-topology) decide when
   the whole suite runs.
4. Keep up with the upstream: `git remote add upstream https://github.com/Jstar269/Nakagawa-Recomp.git`,
   then `git fetch upstream` and merge `upstream/main` into your branch. Never rewrite published history.
   Push the merge to your default branch yourself: as a pull request it fails the Fork provenance
   check whenever the upstream changed that check's workflow, the release manifest, an approved
   binary, a VFPU table, any other binary or a publication rule, which only your own push may change.
   Then follow [After your own push](#after-your-own-push).

## Give your build its own name

A build is Nakagawa Recomp unless you name it. Two build settings rename it, and you set both:

- `APP_NAME` is the display name, such as `Example Port`.
- `APP_ID` is the application ID, such as `Example.Port` or `io.github.example.Port`.

```powershell
mingw32-make APP_NAME="Example Port" APP_ID=Example.Port player
cmake -S . -B build/cmake -DAPP_NAME="Example Port" -DAPP_ID=Example.Port
```

On Linux, use `make CC=gcc` in place of `mingw32-make`. Pass the same two settings to every `make`
command of that build. You edit no source file and no test, so merging `upstream/main` does not
conflict with your name.

A renamed build is a separate application. It installs and runs beside a Nakagawa Recomp install,
and neither one reads or writes the other's shortcut, taskbar group, settings, games or saves:

| What | Nakagawa Recomp | A build with `APP_NAME="Example Port"`, `APP_ID=Example.Port` |
| --- | --- | --- |
| Launcher and game window captions; the Vulkan and OpenXR application names | `Nakagawa Recomp` (Vulkan: `psp_recomp`) | `Example Port` |
| Product name in the executables' version resource (Task Manager, Properties) | `Nakagawa Recomp` | `Example Port` |
| Windows application user model ID (taskbar group, shortcuts) | `Nakagawa.Recomp` | `Example.Port` |
| Linux desktop ID: the `.desktop` entry, its icon, the window's app ID and class | `nakagawa-recomp` | `example-port` |
| Shortcut name; the installer's name, default folder and uninstall entry | `Nakagawa Recomp` | `Example Port` |
| Installer identity (Inno Setup `AppId`), which decides what an installer upgrades | fixed | its own, derived from `APP_ID` |
| Per-user data folder (Windows `%LOCALAPPDATA%`, Linux `$XDG_DATA_HOME`, macOS `Application Support`) | `Nakagawa` | `Example.Port` |
| Linux cache and state folders | `nakagawa-recomp` | `example-port` |
| Name the RetroAchievements login is stored under | `NakagawaRecomp/RetroAchievements` | `ExamplePort/RetroAchievements` |

Because the data folder is its own, a renamed build starts with an empty library. It never opens a
Nakagawa Recomp data folder, and its uninstaller never offers to delete one.

**What keeps the name Nakagawa Recomp.** The About page's credits, the licence notice, the
copyright line in the version resource and the OpenXR engine name all name the upstream in every build.
Those are credit and licence text, not your application's identity, and the licence asks you to keep
them. The sentences inside the launcher, the executable and release file names, the update source
and the Android package are not changed by the two settings either. A renamed player's
**Build for Android (Experimental)** builds the game without them.

**Values that are refused.** The build stops and names the reason; it never falls back to the
default identity. `APP_NAME` holds ASCII letters, digits, single spaces and `. _ + -`, starts and ends
with a letter or digit, and is at most 64 characters. `APP_ID` is two or more parts joined by dots,
each part ASCII letters and digits starting with a letter, at most 64 characters in all.

| Reason | Meaning |
| --- | --- |
| `APP_IDENTITY_INCOMPLETE` | Only one of the two settings is set. |
| `APP_IDENTITY_INVALID_CHARACTER`, `APP_NAME_INVALID_CHARACTER`, `APP_ID_INVALID_CHARACTER` | A character a file name, a registry key or a desktop ID cannot hold. |
| `APP_NAME_INVALID_SHAPE`, `APP_ID_INVALID_SHAPE` | A name that starts or ends with punctuation or a space, or has a doubled space; an ID with one part, an empty part or a part that starts with a digit. |
| `APP_NAME_TOO_LONG`, `APP_ID_TOO_LONG` | More than 64 characters. |
| `APP_NAME_RESERVED`, `APP_ID_RESERVED` | A Windows device name such as `NUL` or `COM1`. |
| `APP_NAME_IS_UPSTREAM`, `APP_ID_IS_UPSTREAM` | The name or an ID that Nakagawa Recomp itself uses, with a different other half. |
| `APP_IDENTITY_UNSUPPORTED_TARGET` | An Android build, whose identity is the Gradle project's `applicationId`. |
| `APP_IDENTITY_UNRESOLVED` | Python could not run the check. |

**Release tools.** `tools/stage_install.py`, `tools/build_installer.py`, `tools/verify_installer.py`
and `tools/make_app_icon.py` read the same two values from the environment variables `NK_APP_NAME`
and `NK_APP_ID`. `make` sets them for the commands it runs. When you run a tool yourself, set them
first, or the tool stages Nakagawa Recomp's shortcut and installer for your program:

```powershell
$env:NK_APP_NAME = "Example Port"; $env:NK_APP_ID = "Example.Port"
python tools/stage_install.py --dest "<install folder>" --start-menu-shortcut
```

`make` reads `APP_NAME` and `APP_ID` from its command line, or from a line you add to the
`Makefile`, and otherwise `NK_APP_NAME` and `NK_APP_ID` from the environment. It ignores
environment variables named `APP_NAME` and `APP_ID`, because CI systems set unrelated values under
those names. The games a renamed player builds on a user's PC get the player's own two values, so a
game's window joins your application's taskbar group.

The defaults are one block in [`src/core/nk_platform.h`](../src/core/nk_platform.h)
("The application's identity"), and `python tools/build_profile.py app-identity --name "Example Port"
--id Example.Port` prints the values for that pair. A build with neither setting uses the defaults.

## Become your fork's provenance authority

Every public file has an entry in `assets/public_provenance_ledger.json`. For a new
[test](../CONTRIBUTING.md#new-test-files), [page](../CONTRIBUTING.md#new-documentation-pages),
[issue form, title or Ace package](../CONTRIBUTING.md#new-forms-titles-and-ace-packages) covered by a
class rule, stage it and run `make contrib-refresh`. Other new paths need admission. Upstream,
admissions come from the maintainer's private ledger. In your fork, create an authority once:

```powershell
python tools/fork_init.py init --authority ..\my-fork-authority
```

This creates a Git repository next to your checkout (never inside it: the tool refuses that). It
holds `docs/provenance/IMPLEMENTATION_PROVENANCE.json`, seeded from your fork's public ledger: one
record per record id the ledger names, with the same paths, classification, evidence tier and licence.
Each seeded record says that it adopts the claim the upstream published at that commit. Its detailed
class is the one the entry's public label names (`authorship` for a project-authored entry,
`modification_status` for an upstream-derived one). Where a label names two classes, as the older
`independent implementation record` and `modified_or_translated` labels do, it makes one choice of
its own: a project-authored entry gets `behavior-informed`, the weaker of the two detailed classes
behind its project-authored class, and an upstream-derived entry gets `derived-translated`, because
such a label does not say which of the two the upstream recorded, and an adopted claim must not assert
an independence that no record supports. The tool
then checks that the trusted verifier,
given only your authority, regenerates the committed public ledger byte for byte, and commits the
seed with your Git identity. `python tools/fork_init.py verify --authority ..\my-fork-authority`
repeats that check at any time.

Keep the authority wherever you like: a private repository, a public one, or a local folder you
back up. Nothing in your fork reads it automatically.

### Admit a new file

Say your pull request adds `tools/my_tool.py`. Stage the file, run
`python tools/policy_sync.py --apply --regen-export` and commit the file and changed controls.

1. **Record the implementation file.** It needs an exact record, your own statement of where
   it came from:

   ```powershell
   python tools/fork_init.py record --authority ..\my-fork-authority --id my-tool-2026-11-08 `
     --path tools/my_tool.py --classification project-authored-independent --evidence-tier S `
     --statement "I wrote tools/my_tool.py for this fork."
   ```

   For code from another project, use `--classification derived-translated` (or
   `upstream-third-party` for a byte-identical import) with `--upstream`, `--upstream-revision` and
   `--upstream-license`, and follow the import conditions in [Importing compatible source](../CONTRIBUTING.md#importing-compatible-source):
   a GPL-3.0-or-later compatible licence, a `PROVENANCE.md` row, notices kept, a `CREDITS.md` entry.
2. **Admit the path** from the pull request's worktree, with the same tool the upstream uses:

   ```powershell
   python tools/admit_paths.py . tools/my_tool.py `
     --approval-basis "My decision of 2026-11-08: admit my_tool" `
     --origin-kind authored_from_scratch --origin "written for this fork" --license GPL-3.0-or-later `
     --private-repo ..\my-fork-authority
   ```

   It writes the admission and its policy delta into your authority, commits them there, builds the
   candidate controls on a local `admit/...` branch, and prints what is left.
3. **Refresh on the pull request's own branch.** Leave the `admit/...` branch separate. If your
   authority has a remote, push its commit there. Run
   `python tools/provenance_refresh.py --trusted-ledger ..\my-fork-authority\docs\provenance\IMPLEMENTATION_PROVENANCE.json`,
   commit what it stages and push your branch.
4. **Check it as the upstream would.** The full trusted verifier runs locally against your authority:

   ```powershell
   $base = git merge-base HEAD origin/main
   $ledger = "..\my-fork-authority\docs\provenance\IMPLEMENTATION_PROVENANCE.json"
   python tools/provenance_attest_verify.py --repo . --base $base --trusted-ledger $ledger `
     --workdir $env:TEMP\nk-baseline --emit-authority-baseline $env:TEMP\nk-baseline.json
   $key = python tools/provenance_attest_verify.py --repo . --base $base --candidate HEAD --policy-delta-key-v4
   python tools/provenance_attest_verify.py --repo . --base $base --candidate HEAD --trusted-ledger $ledger `
     --ephemeral --trusted-baseline $env:TEMP\nk-baseline.json --output-dir $env:TEMP\nk-verify `
     --policy-delta-authority "..\my-fork-authority\docs\provenance\policy-deltas-v4\$key.json"
   ```

   It ends `verdict: PASS` when every changed path is backed by your authority.

[`PUBLICATION_READINESS.md`](PUBLICATION_READINESS.md#step-by-step-a-pull-request-that-adds-a-public-path)
explains each step and what a skipped one reports. A record is an attestation: write only what you
know to be true, and never record someone else's code as your own.

### What the Fork provenance check does

On a fork, the **Fork provenance check** job in `.github/workflows/provenance-attestation.yml` takes
the place of the trusted attestation. Like it, the job runs from your default branch's copy of the
workflow and tools and reads the pull request as data, so a pull request cannot replace the check
with its own code. It reads no repository secret, only the job's own token (`github.token`) to read
the pull request, and never contacts any authority. It:

- refuses a pull request that changes `provenance-attestation.yml` itself, or whose other workflows
  spell the name **Fork provenance check** or **Trusted provenance attestation**, either of which
  could give a second result under the check's name. The name match is a byte search, a tripwire,
  not the gate. So when you add a ruleset, require **Trusted CI verdict**, which accepts the check
  only from the trusted run, not **Fork provenance check** by name;
- refuses a pull request that does not contain your default branch as the job checked it out
  (`NOT_UP_TO_DATE`): merge the default branch into it. Everything below is judged against that
  tip, and nothing else is judged until the pull request contains it;
- runs the trusted publication audit on the pull request's exact tree with `--public-scope
  --provenance-self-consistency`, which refuses game data, keys, firmware, private and user paths,
  unclassified paths and an inconsistent public ledger exactly as upstream. The audit judges the
  tree by the pull request's own profile, so the check refuses a pull request that changes the
  profile's rules (`PROFILE_RULES_CHANGED`; it may change `include_paths` only);
- holds the release manifest (`assets/release_manifest.json`) the same way: a pull request may not
  change it (`MANIFEST_CHANGED`). Nor may a pull request change the bytes of a path the manifest marks approved or of a table under
  `assets/vfpu/`, or their mode (`HELD_BYTES_CHANGED`), or add or change any binary file
  (`BINARY_CHANGED`). You change those by your own push to the default branch, after review;
- lists the paths the pull request adds to or removes from the publication profile, and names each
  path the pull request admits itself or whose claim in the public ledger it changes
  (`SELF_ADMITTED`): the first ten in the check's title line; as warnings on the check, all of them
  when there are ten or fewer, otherwise the first nine and a count of the rest. Its summary lists
  up to 50, with the rest in the log. An added path must name a file of the pull
  request (`PROFILE_PATH_MISSING`), and a pull request may admit at most 50 paths, with 20,000
  characters of names in all, itself (`SELF_ADMITTED_LIMIT`), so that every one stays in view;
  admit more by your own push.

"Named" covers exactly two things: the paths a pull request adds to `include_paths`, and the paths
whose claim in the public ledger it changes. An edit to a path that is already admitted is not
named. That includes a file put back at an admitted path that had lost its file: the path is
admitted already, so nothing about it is new to the profile or the ledger.

#### What a pass covers, and what it does not

A passing **Fork provenance check** says one thing. When the job ran, the pull request's head commit
contained your default branch's tip, and judged against that tip with that tip's tools, the head's
tree had nothing the publication audit refuses and changed nothing the check holds. The summary
names both commits and every path the pull request admits itself.

The summary's first lines say the same in one sentence:

> A pass is for one pair of commits, the head and the default branch tip named here; it does not
> cover a merge onto any other tip, a merge method other than squash, or who made an admission.

Squash-merged while your default branch is still at that tip, the commit that lands has exactly the
tree that was judged. In every other case the pass does not cover what lands:

- **Your default branch moved after the check ran.** The pass is stored on the head commit and
  GitHub does not judge it again. With "Require branches to be up to date before merging", GitHub
  refuses the merge when the head lacks the new tip, and updating the branch starts the check again.
  That rule cannot help when the new tip is a commit the pull request already contained, which
  happens when you push a commit that was public before it reached your default branch: an upstream
  commit, a branch of yours, another pull request's head.
- **Another merge method.** A merge commit or a rebase brings the pull request's earlier commits
  into your history; only the head's tree was judged.
- **Admissions.** The check names what a pull request admits; it does not decide whether to admit
  it. Your review of the named paths is the admission.
- **People the check does not bind.** You, everyone on your ruleset's bypass list, and everyone with
  write access, who can set a commit status.

After a merge to `main`, the push run of `CI` audits the tree that landed with that tree's
own tools. It reports the result and cannot undo the merge.

#### Settings that narrow the gap

None of these closes the gap above; each makes one part of it smaller. The check cannot set them,
and a fork does not copy settings or rulesets. What each setting does is GitHub's behaviour, as
GitHub documents it on the pages linked here.

- **Squash merging only**, as a repository setting: in **Settings**, **General**, **Pull Requests**,
  leave **Allow squash merging** on and turn the other two methods off. GitHub offers this on every
  plan ([About merge methods on GitHub](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/configuring-pull-request-merges/about-merge-methods-on-github)).
- **Optionally, a branch ruleset** for your default branch that requires **Trusted CI verdict** to
  pass, with **Require branches to be up to date before merging**
  ([Available rules for rulesets](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/managing-rulesets/available-rules-for-rulesets)).
  Rulesets are available in public repositories on GitHub Free
  ([About rulesets](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/managing-rulesets/about-rulesets)).
  Require **Trusted CI verdict**, never **Fork provenance check** by name (above). The ruleset also
  refuses your own direct push to the default branch, such as the upstream merge in
  [Fork, build and test](#fork-build-and-test), unless you are on its bypass list
  ([Creating rulesets for a repository](https://docs.github.com/en/repositories/configuring-branches-and-merges-in-your-repository/managing-rulesets/creating-rulesets-for-a-repository)).
  Everyone on that list lands changes without the check, so keep it to the people you would trust
  with the provenance authority itself.

#### After your own push

Whenever your default branch has moved since a pull request's check ran, by your own push or by a
merge, run the check again for that pull request before you merge it. Do the steps in this order,
one pull request at a time, and do not start a step before the one above it has finished:

1. List the open pull requests with their numbers and heads:

   ```bash
   gh pr list --base <default branch> --state open --json number,headRefOid
   ```

2. Start the check for one of them, with its number and its head:

   ```bash
   gh workflow run provenance-attestation.yml -f pull_request_number=<n> -f head_sha=<head SHA>
   ```

3. Wait until that run has completed. Find its run ID in the list below: it is titled
   `Provenance attestation of <head SHA>` and was created after you ran step 2. Then wait for it:

   ```bash
   gh run list --workflow provenance-attestation.yml --event workflow_dispatch --limit 5 \
     --json databaseId,displayTitle,status,conclusion,createdAt
   gh run watch <run ID>
   ```

   GitHub can take a few seconds to list a run it has just been asked for: if the run is not in the
   list yet, run the first command again. The run has completed when its `status` is `completed`
   (`gh run watch` returns then). Its `conclusion` may be `success` or `failure`; go on to step 4
   either way, because the result already on the pull request is the older one until the verdict
   replaces it.

4. Only then start the verdict, and wait for it the same way (its runs are titled
   `Trusted CI verdict (PR #<n>)`):

   ```bash
   gh workflow run ci-trust-verdict.yml -f pull_request_number=<n>
   gh run list --workflow ci-trust-verdict.yml --event workflow_dispatch --limit 5 \
     --json databaseId,displayTitle,status,createdAt
   gh run watch <verdict run ID>
   ```

5. Confirm what the verdict judged. Its report (the run's summary, also printed in its log by
   `gh run view <verdict run ID> --log`) has a line that begins `Provenance producer set: fork` and
   goes on `judged Fork provenance check run:` with a link. The number at the end of that link must
   be the run ID from step 3. Check that the pull request's **Trusted CI verdict** now shows the
   new result with `gh pr checks <n>`.

If the order is not kept, the result on the pull request is not the one you asked for:

- **The verdict starts while the check is still queued or running.** The verdict posts `pending`,
  "Waiting for: Fork provenance check", and nothing starts it again when the check finishes: only a
  `CI` run that completes starts the verdict by itself ("Re-running" under
  [Trusted CI verdict](CI.md#trusted-ci-verdict)). The pull request stays pending until you start
  the verdict again (step 4).
- **The verdict starts before GitHub lists the check's run at all.** The verdict judges the newest
  run it can see, which is the older one judged against your previous tip, and can post that older
  success again. The link in step 5 then names that older run, not the one from step 3: start the
  verdict again once step 3 is done.

**A green Fork provenance check does not mean you admitted anything.** The check cannot tell your
admission from anyone else's: it passes a pull request that adds a path to `include_paths` and the
ledger itself, as long as the audit finds nothing forbidden in the bytes. Your review of the named
paths is the admission. In your fork, your admission and your review are the provenance authority;
the **Trusted CI verdict**'s success text says the same.

The job starts three ways, as the attestation does upstream ([Trusted CI verdict](CI.md#trusted-ci-verdict)):
from `pull_request_target`, when a `CI` run is requested for a pull request (`workflow_run`), and from
a dispatch that names a pull request and its head. GitHub blocks `pull_request_target` by default in
public repositories from 2026-12-02. Your fork needs no Actions policy for it: the `workflow_run` route
checks each pushed head, and the verdict judges the run titled `Provenance attestation of <head>` on
your default branch.

Where to read the check's summary, with its title line and its list of named paths:

- **`pull_request_target`**: on the pull request's **Checks** tab, under **Fork provenance check**.
- **`workflow_run` and a dispatch**: GitHub lists these runs under your default branch, not on the
  pull request. Open the run titled `Provenance attestation of <head>` in the **Actions** tab; the
  **Trusted CI verdict**'s report names that run's link in its line `Provenance producer set: fork`.

The verdict's report and the check's summary each name a default branch commit, and the two can
differ:

- The verdict's first sentence, "Head `<head>` of `#<n>`, judged with the default branch at
  `<commit>`", names the tip the verdict itself ran at. That is the default branch as it stood when
  the verdict started, which can be later than the tip the check judged: the verdict judges the
  newest check run for the head, whenever that run started.
- The check's summary, in the run the verdict links, names the head and the default branch tip that
  check judged, in its title line.

A pass of the Fork provenance check applies only to the pair in the linked run's summary: that head
and that tip. If that tip is not your default branch's tip now, the pass does not cover your
current tip; run the check again ([After your own push](#after-your-own-push)).

The check needs a public repository. It fetches the pull request's head without credentials, which a
private repository refuses, so on a private copy the check fails at that fetch and never passes.
GitHub Free also offers rulesets only in public repositories.

The workflow selects a job and `tools/provenance_mode.py` checks that choice. The tool uses
upstream mode if the ID or name matches the upstream, or if the ID is missing or malformed.
Renaming or transferring the upstream keeps its ID. `tools/test_provenance_mode.py` checks the
workflow's conditions. A repository that takes over by another route (a fork promoted to be the main one,
or a repository created again under another name) has another ID and name. To switch it to upstream
mode, update both the constants and the matching conditions in `provenance-attestation.yml`.

## Where Enhanced, Ace and per-title work lives

- **Play modes and enhancements.** [`ENHANCEMENT_CONTRACT.md`](ENHANCEMENT_CONTRACT.md) is the contract:
  Authentic stays untouched (section 1), each enhancement belongs to one category with fixed limits
  (section 2), and section 10 defines Authentic, Enhanced and Ace. Enhanced parts are project code in
  the player and runtime (`src/rt/ace.h`, `src/rt/gpu_sdl3vk/ace_ui.h`). Ace adds a title's own
  package, today its 60 FPS game logic package (section 9): draft one with
  `python tools/enhancement_package.py --draft <selected.elf> --title-id <title_id> --out <package.json>`,
  validate it with `python tools/enhancement_package.py <package.json>`, and build it with
  `python tools/nk_cli.py build-package <DISC_ID> --enhancement-package <package>`. A game with another
  stock rate than 30 updates a second has
  [its own commands](ENHANCEMENT_CONTRACT.md#911-format-version-2-any-stock-rate).
- **Title profiles.** Public title manifests live in [`assets/titles/`](../assets/titles/README.md),
  validated by `python tools/title_manifest.py <manifest>`; they hold configuration only, never game
  bytes or hashes of private inputs. [`TITLE_PROFILE_ARCHITECTURE.md`](TITLE_PROFILE_ARCHITECTURE.md)
  explains how a title is identified and launched, and [`PORTING.md`](PORTING.md) walks through a
  manifest step by step.
- **Compatibility.** [`COMPATIBILITY.md`](COMPATIBILITY.md) defines the status words and records each
  title and subsystem. [`TITLE_TESTING.md`](TITLE_TESTING.md) is the qualification route behind a
  status, and [`FAILURE_CODES.md`](FAILURE_CODES.md) names every stop.

## Bring up an untested game

You need your own copy of the game. Everything it produces (the decrypted program, the generated C,
logs, traces, captures) stays in your private work folder and never enters the repository or a
public issue ([`AGENTS.md`](../AGENTS.md#5-private-and-public-boundaries)).

1. **Add the disc and read its checklist.** Add the `.iso` in the player, or run
   `python tools/nk_cli.py bringup <game.iso> --work-dir <private folder> --report <report.json>`.
   The disc screen shows **Not tested yet** for an untested disc. Its library card starts at
   **Untested**. A recorded boot changes that to **Experimental** and a ready package takes
   precedence with **Ready**. The checklist names what is missing
   ([`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md#when-something-is-not-supported-yet)).
2. **Read the report.** The bring-up builds a package, launches it under a time limit and writes a
   public-safe report. Its `failure_class` names the stage and reason it stopped
   ([`FAILURE_CODES.md`](FAILURE_CODES.md)). When the game installs code at run time, `--capture-rounds`
   rebuilds with the captured code each round.
3. **Read the `HLE` lines on stderr** when they appear
   ([`DEBUGGING.md`](DEBUGGING.md#the-hle-lines-on-stderr)):
   - `HLE: unimplemented nid 0x<nid> (<name>) (thread uid 0x<uid>)` means a call had no handler. The
     next line names where to add one: the subsystem's own `src/rt/hle_<subsystem>.c`.
   - `UNSUPPORTED_IMPORT: <name> <detail>; the run stops here` is an unmodelled stop: a handler
     met a case the runtime does not model. An issue number can follow. The run exits with code 7 and the player shows an
     `unsupported-import-<name>` card. Model the case; never work around the stop.
   - `controlled refusal`, `compatibility exception` and `unverified` lines say how far to trust what
     ran; the exit summary lists them again.
4. **Turn on tracing for the area that stops.** Set the `SR_DEBUG` bitmask
   ([`DEBUGGING.md`](DEBUGGING.md#debug-categories-sr_debug-bitmask)): `0x02` for HLE calls, `0x04`
   for scheduling, `0x08` for the GE, `0x20` for files, `0x40` for display, `0xFF` for all of them.
   `SR_HLELOG=1` logs calls, suppressing repeats for the first 2,048 thread and NID pairs.
   `SR_NIDLOG=1` writes the call sequence to `nidseq_mine.txt`.
   The manager's `-GuestProfile` shows where guest time goes, and `--instruction-trace` on `bringup`
   writes a guest instruction trace into the work folder. Clear a presence-based switch with
   `Remove-Item Env:NAME`, not `NAME=0`.
5. **Fix the cause, with a test.** Run the guest's own code when it exists (LLE first), add or correct
   an HLE handler with a test that asserts PSP-visible results, or extend the analysis when code is
   missed ([`DEBUGGING.md`](DEBUGGING.md#execution-share-and-static-coverage)). Never add loop caps,
   sleeps, forced returns or fake success. [`PORTING.md`](PORTING.md#step-7-fix-game-specific-issues)
   lists the usual fixes.
6. **Record the result.** Update the title's row in [`COMPATIBILITY.md`](COMPATIBILITY.md), with the
   build and the evidence class, and keep the details in an issue. A title manifest for
   `assets/titles/` can qualify for the [title rule](../CONTRIBUTING.md#new-forms-titles-and-ace-packages).

## Send fixes back upstream

1. Branch from current `upstream/main`, not from your fork's `main`, and carry only the fix: your
   fork's admissions, authority and fork-only features stay out.
2. Open the pull request against `Jstar269/Nakagawa-Recomp` from your fork, with **Allow edits by
   maintainers** on, and follow [`CONTRIBUTING.md`](../CONTRIBUTING.md): a test, the commands you ran,
   and an `Assisted-by:` line for any AI help.
3. For each new file, say where it came from. Your fork's admission does not carry over.
   On the upstream branch, run `make contrib-refresh` for existing files and for additions the
   [class rules](#become-your-forks-provenance-authority) cover. Leave your fork's controls out.
   Other new paths need the upstream maintainer's admission. **Trusted provenance attestation**
   stays red until then.
