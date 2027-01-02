# Continuous integration and dependency maintenance

The public workflow (`.github/workflows/ci.yml`) is intentionally one
always-present workflow with a cheap classifier followed by job-level
applicability checks. The classifier lives in
[`tools/ci_paths.py`](../tools/ci_paths.py), and its regression tests are in
[`tools/test_ci_paths.py`](../tools/test_ci_paths.py). The stable aggregate is
implemented by [`tools/ci_required.py`](../tools/ci_required.py) and tested in
[`tools/test_ci_required.py`](../tools/test_ci_required.py). The classifier fails closed when
the change set cannot be determined, so an uncertain checkout runs the broader
gates instead of silently skipping them.

Name-status parsing is structural: ordinary records contain exactly one path,
rename/copy records contain both endpoints, and any malformed record becomes a
history-unavailable sentinel that selects the full matrix. `CI required` also
requires every `RUN_*` and `ALLOW_SUBSTANTIVE` output to be an explicit
case-insensitive `true` or `false`; missing or malformed control state is red.

## Workflow topology

| Event/change | Jobs that run | Jobs intentionally skipped |
| --- | --- | --- |
| Pull request, quick run: a Draft, and, while `NK_CI_TIERS` is `on`, every pull request from a branch of this repository that is not a `batch/`, `carry/` or `desk/` branch and has no `ci-full-matrix` label | the quick checks: classification, hygiene/security with its Markdown step, the public export audit, `Generated files and repository lints`, the early gates the changed paths route (`Quick Linux C compile`, `Quick Python tests (selected)`, `Quick player UI tests`) and `CI quick checks` (see [Quick and full checks](#quick-and-full-checks)) | Python tooling, native/translation, the Android launcher build, Windows, the guest fixture builds and `CI required`, whatever the changed paths; an early gate the paths do not route |
| Pull request, full run, docs-only | classification, hygiene/security with its Markdown step, CI required; Python tooling (the whole suite) when a module under `tools/` names a changed document's file name, since a Python test can pin its text (`docs/SETUP.md`'s Network use list, for one), or when a changed document is a generator's output (`docs/HLE_COVERAGE.md`, for one); native/translation, Windows and Windows installer when a Python test outside `tools/` names a changed document in its code (`tests/native/test_player_ui.py` names `docs/PLAYER_UI_DESIGN.md`) | native/translation and Windows unless a Python test outside `tools/` names a changed document; Python tooling when no `tools/` module names any changed document and none is a generator's output |
| Pull request, full run, native C/build files | classification, hygiene/security, Python tooling, native/translation, Windows, Windows installer, CI required | none of the substantive public gates |
| Pull request, full run, recipe-only edit of phony targets in `Makefile` | classification, hygiene/security, Python tooling on the Makefile-coupled modules over five shards, native/translation, Windows, Windows installer, CI required | the Python modules that cannot observe a Makefile recipe |
| Pull request, full run, ordinary tools Python file | classification, hygiene/security, Python tooling, CI required | native/translation, Windows |
| Pull request, full run, installer inputs (`assets/installer/**`, the Inno lock, the installer, install-stager and runtime-DLL-stager tools and tests, `LICENSE`) | classification, hygiene/security, Windows (all six groups; the player group also stages the package), Windows installer, CI required; Python tooling when a Python tool or `LICENSE` changes | native/translation unless another changed path routes it |
| Pull request, full run, only `tools/test_*.py` modules that no native or Windows gate runs | classification, hygiene/security, Python tooling, CI required | native/translation, Windows (see [Tests-only changes](#tests-only-changes)) |
| Marked Ready (`ready_for_review`) | a new run on the head the Draft's run covered: the quick checks again when the head runs light, the path-applicable jobs when it runs full | as for that tier |
| Workflow/CI configuration | classification, hygiene/security, Python tooling, native/translation, Windows, Windows installer, CI required | none of the substantive public gates |
| Dependency-only metadata (`.github/dependabot.yml`) | classification, hygiene/security, CI required | Python/native, Windows |
| Mixed documentation/native changes | classification, hygiene/security, Python tooling, native/translation, Windows, Windows installer, CI required | none of the applicable product gates |
| Ordinary push to `main` after a validated merge, including one with a path the classifier does not recognise | classification, hygiene/security with its Markdown step when needed and its compact main smoke steps, CI required | expensive platform matrix; the merged PR (or batch) carried it, and an unrecognised path already forced the full matrix there |
| Workflow push to `main` (a changed workflow, action, CI classifier, aggregate or shard planner), or a push whose change set cannot be read | the full applicable validation above; the main smoke commands run in the `core` part of `native_tools`, so hygiene's main smoke steps skip | none of the substantive public gates |
| Manual `workflow_dispatch` ([not on a pull request's branch](#a-manual-run-on-a-pull-requests-branch-blocks-its-commit)) | the full matrix, Windows installer, full Python tier, C coverage, the Windows drawing job, the two Linux canaries, New 3DS Lite, the release prerequisites route and the [static analysis](#static-analysis-on-request), regardless of paths | none |
| Nightly schedule (`17 3 * * *` UTC) | the full matrix, Windows installer, full Python tier, C coverage, the Windows drawing job, the two Linux canaries, New 3DS Lite and the release prerequisites route | Static analysis |
| Dev build every night (`nightly.yml`, `20 6 * * *` UTC, or by hand on `main`) | builds, checks and publishes the [nightly dev build](#nightly-dev-build) | everything else; it is no check of a pull request |
| Merge-queue group (`merge_group`, `checks_requested`) | the full required matrix regardless of paths. Every required check reports on the group commit | C coverage, the Windows drawing job, the two Linux canaries, New 3DS Lite, the release prerequisites route and static analysis |

### A manual run on a pull request's branch blocks its commit

Do not start `ci.yml` by hand (`gh workflow run ci.yml --ref <branch>`) on a pull request's branch. From
then on every [Trusted CI verdict](#trusted-ci-verdict) for that commit fails with `FOREIGN_PRODUCER`,
because the verdict accepts `CI required` and `Hygiene and security` only from a pull-request run.
GitHub ties the results to the commit, not to the branch, so a second branch at the same commit does the
same. Cancelling the run or running it again does not clear it; only a new commit on the pull request
does. To get the full checks on one pull request, use the
[`ci-full-matrix` label](#quick-and-full-checks). To try a job that runs only at night, start the run on
a branch with a commit of its own.

This is about `ci.yml` alone. `codeql.yml` is meant to be started by hand for a pull request: it starts
from `main` and produces neither of those checks.

### What else starts on a pull request push

The table above is the `CI` workflow. Other workflows start on the same push, and
two of them are now path-gated too (measured on the repository's Actions usage export
of 2026-11-02, whole history, hosted runners):

| Workflow | Per push before | Now | Measured cost |
| --- | --- | --- | --- |
| `CodeQL wake` then `Trusted CodeQL` | 1 wake + prepare + 3 analyses + upload (6 jobs) | none on a pull request head that is not a `batch/` branch of this repository; on a batch head, 7 jobs (wake, prepare, 4 analyses, upload) when the diff touches C/C++, Java, Python or workflow files, otherwise 3 (wake, prepare, upload) | `codeql.yml` is 38.5k hosted minutes over 2,732 runs, about 14 minutes a run |
| `ClusterFuzzLite` | 1 job, every pull request | 1 job only when the fuzz target's inputs change; none otherwise | 6.8k minutes over 1,767 runs, about 3.8 minutes a run |
| `OSV-Scanner`, `Dependency Review`, `Trusted provenance attestation` | 1 job each | unchanged | cheap per run (4.5-5.6k runs) but supply-chain controls |
| `Trusted CI verdict` | about 4 runs, 1 job each | 2 runs (a new head, CI's completion); none for a superseded head's cancelled CI. `ready_for_review` starts none itself; the CI run it starts re-judges the head when it completes | 16 s average run |

### Jobs per run

GitHub's free plan runs about 20 jobs at once for this repository. A full `CI` run (a workflow
change, a manual run, the nightly schedule, a merge group) used to need 23 jobs, so a second
pull request's run waited for runners while the first ran. The same checks then ran in 14
jobs; the Android launcher build (`android_build`), added later, makes 15, a fourth Python
shard makes 16, a fourth Windows group makes 17, the short coverage upload job
(`coverage_upload`), which starts only after the Python shards end, makes 18, two more `native_tools` parts (#3166) make 20, two more Windows
groups (#3166) make 22, the guest fixture builds, split out of the public-export job again
(`guest_fixtures`, #3166, which ends before the Python and Windows jobs start, so it never runs
beside them), make 23, a fifth and a sixth Python shard (#3166) make 25, and installer and
Windows-runtime changes add one path-gated Windows installer job. The nightly schedule and a manual
run add the informational C coverage job (`c_coverage`): 27 jobs in all, with the installer job
they also run. The Linux arm64 canary (`linux_arm64`, [#3444](https://github.com/Jstar269/nakagawa-recomp/issues/3444))
makes 28, the nightly and manual Windows drawing job (`windows_vulkan`, #5739) 29, and the static analysis of a
manual run (`static_analysis`, #2575) 30. New 3DS Lite (`lite_3ds`, #6226) adds one nightly and manual job.
Since 28 December 2026 the two
Linux canaries run on the nightly schedule and a manual run only. A pull request that routes every gate uses 25 jobs.
Nothing was dropped and no command changed; jobs were merged and their steps run one after another. Three things differ in
when or how a step runs, and none of them skips a step
where it ran before:

- The main smoke steps no longer wait for the public-export job. The old `main_smoke` job
  needed `public_export` to succeed; as hygiene steps they wait only for hygiene's own steps,
  so they run in more cases, not fewer.
- The profile-zero steps also waited for the export step to succeed while they followed it
  in one job. Their consumers already needed `public_export` to succeed, and a failed
  export still failed `CI required`. They are their own job again, `guest_fixtures` (see
  [Hygiene beside the substantive gates](#hygiene-beside-the-substantive-gates)), and wait
  for the export step no more.
- The profile-zero steps' `python3` is the job's CPython 3.15.3, not the runner image's own;
  `guest_fixtures` keeps that Python setup.

The nightly schedule and a manual run start one job more than that sum says, the Android emulator smoke
(`android_emulator`, [described below](#android-emulator-smoke)).

The jobs:

| Job | Before (run 42270920833) | Now |
| --- | --- | --- |
| `classify` | 1 job | unchanged |
| `hygiene` ("Hygiene and security") | 3 jobs: `hygiene` 2.2 min, `markdown` 0.4 min, `main_smoke` (pushes to `main` and full-matrix events only) | 1 job, about 2.5 min: hygiene's steps, then the main smoke steps, then the Markdown lint |
| `public_export` ("Public export audit") | 2 jobs: `public_export` 0.2 min, `profile_zero_fixture` 0.4 min | 1 job: the export audit. The fixture builds were its later steps (the merged job's median 0.7 min) until they became `guest_fixtures` again |
| `guest_fixtures` ("Guest fixtures built from source") | the `profile_zero_fixture` job above | 1 job again, on the Python, Windows and installer routes: the profile-zero, Nakagawa Font Copy and homebrew builds |
| `lite_3ds` ([New 3DS Lite](#new-3ds-lite)) | not present | 1 hosted job on nightly and manual runs only (not required) |
| `linux_gcc16` ("Linux GCC 16 canary") | 1 job, 3.3 min | 1 job, on the nightly schedule and a manual run only (not required, Docker on a hosted runner; [GCC 16 canary](#gcc-16-canary)) |
| `linux_arm64` ("Linux arm64 canary") | not present | 1 job, added later, on the nightly schedule and a manual run only: `linux_gcc16`'s container on a hosted arm64 runner (not required; [Linux arm64 canary](#linux-arm64-canary)) |
| `c_coverage` ("C coverage (informational)") | not present | 1 job, added later, on the nightly schedule and a manual run only (not required, a hosted runner; [Coverage](#coverage)) |
| `coverage_upload` ("Upload coverage to Codecov (informational)") | not present | 1 job, added later, about a minute after `python_tools` (and `c_coverage`) end: the only job with `id-token: write`, it runs no candidate byte (not required, a hosted runner; [Coverage](#coverage)) |
| `native_tools` | 3 parts, 7.9-9.2 min | 5 parts since #3166 ([Native gates in parallel parts](#native-gates-in-parallel-parts)): `core`, `translation`, `gpu`, `player`, `routes`, medians 7.0-15.1 min over 12 successful full runs (measured 2026-11-27 to 2026-11-28: core 15.1, translation 9.1, gpu 12.9, player 12.3, routes 7.0), against 6.4-12.9 expected from the step medians |
| `python_tools` | 6 shards, 4.2-18.2 min | 6 shards since #3166, `test_production_smoke` planned class by class. The current plan estimates 608.0 s per shard. With the weights of 2026-12-21 each was planned at 622 s (about 10.4 min). With the weights before those, shard 0 took 0.7-0.9 min and the slowest shard 11.5-19.8 min in three full runs. Before #3166, 4 shards of whole modules: `test_production_smoke` alone, planned at about 16 min, and three planned at about 14 min; medians 16.4-19.7 min a shard over 50 successful full runs (measured 2026-11-26 to 2026-11-28: the `test_production_smoke` shard 18.5, the others 16.4, 19.7 and 18.4) |
| `windows_runtime` | 6 parts, 4.2-9.7 min (4.5-12.0 in run 42258417250) | 6 groups of parts since #3166, medians 8.9-13.3 min over 21 completed full runs (measured 2026-11-27 to 2026-11-28: smoke-ladder-fuzz 10.9, player 10.0, homebrew 10.2, routes 13.3, cosim 8.9, selftests 11.3), against 9.3-13.6 expected (smoke-ladder-fuzz 13.1, player 10.1, homebrew 10.5, cosim 9.3, selftests 12.4, each the sum of its steps' medians, about half a minute under a whole job; routes at its measured 13.6). Before #3166, 4 groups, 8.1-13.9 min in run 43055225113 (smoke 8.1, routes 13.9, selftests 9.3, ladder-fuzz 9.7), medians 7.3-25.0 min over the 20 full runs of 2026-11-25 to 2026-11-26 (smoke 25.0, selftests 20.1, routes 13.6, ladder-fuzz 7.3) |
| `windows_vulkan` ("Windows Vulkan on lavapipe (informational)") | not present | 1 `windows-2025` job, added later, on the nightly schedule and a manual run only (not required; [Windows drawing on lavapipe](#windows-drawing-on-lavapipe)) |
| `static_analysis` ("Static analysis (informational)") | not present | 1 job, added later, on a manual run only (not required, a hosted runner; [Static analysis on request](#static-analysis-on-request)) |
| `windows_installer` | — | 1 `windows-2025` job on installer and Windows-runtime routes; reuses the Windows player package artifact |
| `android_build` ("Android launcher build") | not present | 1 job, added later |
| `android_emulator` ("Android emulator smoke (informational)") | not present | 1 job, added later, on the nightly schedule and a manual run only, after `android_build` (not required, a hosted runner; [Android emulator smoke](#android-emulator-smoke)) |
| `ci_required` | 1 job | unchanged on a full run; does not run on a quick one |
| `quick_checks` ("Generated files and repository lints") | not present | 1 job, on a quick run only ([Quick and full checks](#quick-and-full-checks)) |
| `ci_quick` ("CI quick checks") | not present | 1 job, on a quick run only, where it stands in for `ci_required` |
| `quick_c_compile`, `quick_python`, `quick_player_ui` (the early gates) | not present | up to 3 jobs, on a quick run only and each only when the changed paths route it ([Early gates](#early-gates)); a full run has none |

- **Hygiene.** The check keeps its name, which the ruleset and the
  [Trusted CI verdict](#trusted-ci-verdict) require. The main smoke steps carry
  `run_main_smoke` and follow hygiene's own steps, so, as before, they run only after every
  hygiene check passed. They are skipped when `native_tools` runs, whose core part runs the
  same two commands on the same commit. The Markdown steps carry `run_markdown` with `!cancelled()`: the
  Markdown job never waited for hygiene, so its lint still runs and reports when an earlier
  step failed. Node.js is set up after pre-commit, so no hook's environment changes.
- **Public export.** The job holds the export step, on its own full-history checkout, under its
  own condition, and nothing else. The job's own condition reads no path output; the step runs when the
  classifier routes `security_publication` (a path output) or on a manual dispatch. From
  #2198 the profile-zero steps followed it in the same job; they are the `guest_fixtures` job
  again, so that no gate waits for the export audit (see
  [Hygiene beside the substantive gates](#hygiene-beside-the-substantive-gates)). Its 30-minute limit is twice the
  longest completed run on the shared machine in #6268 (893 seconds). Each check logs its start
  and elapsed time.
- **Guest fixtures.** The job runs under the former job's condition (`allow_substantive` and
  `run_python` or `run_windows`) plus `run_installer`, the condition its steps carried in
  `public_export` as `BUILD_PROFILE_ZERO` and still carry. It builds the profile-zero fixture
  and uploads the same `profile-zero-fixture` artifact, with `python3` the job's CPython 3.15.3
  as in `public_export`, rather than the runner image's. It then builds Nakagawa Font Copy and
  the two homebrew fixtures
  (`tests/fixtures/pspdev_phase5`, `tests/fixtures/homebrew_view`) and uploads them as `homebrew-fixtures`
  for the Windows `homebrew` part (#2143). The condition holds for `run_installer` because
  an installer-only change (`assets/installer/**`, say) starts the Windows job with
  `run_python` and `run_windows` both false, and its `homebrew` and `routes` parts download
  this job's artifacts. Its checkout is the default single commit: the full history
  `public_export` fetches is for the export's history audit. Its limit is the former job's 15
  minutes.
  The Python, Windows and Linux arm64 jobs wait for its artifacts. The `native_tools` job no longer
  waits for the fixture builds (about 25 seconds for the profile-zero fixture, plus a few seconds
  for the two homebrew programs, 3 seconds locally in WSL).
- **Python.** Six shards over the full suite, and five over the Makefile-coupled subset
  (see [Python test sharding](#python-test-sharding)). `test_production_smoke` is planned class
  by class. Before #3166 the units were
  whole modules on four shards, and over 50 successful full runs (2026-11-26 to 2026-11-28) the
  `test_production_smoke` shard's median was 18.5 minutes and another shard's 19.7: the planned
  weights no longer balanced the shards.
- **Windows.** The eight parts keep their steps and conditions (`contains(matrix.parts, '<part>')`)
  and run in six matrix groups: `smoke-ladder-fuzz` (smoke, ladder, fuzz), `player`, `homebrew`,
  `routes`, `cosim` and `selftests`. A group runs the shared setup and the runtime-object
  compile gate once, then its parts in the workflow's step order. Parts in one group share the
  checkout and its build tree. The ladder builds under `build/platform-ladder`, the fuzzer under
  `build/windows-runtime`. The synthetic VFPU fuzzer runs once over every case and fails unless it
  tests them all. It used to run as two `FUZZ_CASE_SHARD` shards, then a third run to prove their
  cover, all on this one runner once the shards shared a group, so the extra runs bought no
  parallelism (audit 2026-11-17 F-fe9cc4cb). The shard selector stays for local runs, and
  `VfpuFuzzShardTests` in `tools/test_public_ci_wiring.py` pins it. `smoke` and `routes` ran as one group
  until run 42870221118 measured it at 20 minutes, the longest job of a full run: the shared
  setup about 2.3 minutes, smoke's steps about 7 and routes' about 10.6 (`native-core-tests`
  alone 6.7). Apart, run 43055225113 measured `smoke` at 8.1 minutes and `routes` at 13.9,
  with compiler caches restored from `main` entries of 2026-11-06, when the two last ran apart
  (79 % and 62 % hits; the 20-minute run had 85 %). Neither
  uses what the other builds: `native-core-tests` and `profile-zero-e2e` build their own inputs,
  and the player targets build the libchdr archive that `native-core-tests` used to leave behind
  (a Make prerequisite). Over the 20 newest full runs before #3166 (2026-11-25 to 2026-11-26),
  the `smoke` group had grown to a median of 25.0 minutes, the longest job of a full run, and
  `windows_installer` waits for every group; `selftests` took 20.1. #3166 made the player steps,
  the homebrew import routes and the cosimulation, snapshot and verify steps the parts `player`,
  `homebrew` and `cosim`, each a group of its own, and put `smoke` in one group with the ladder
  and the fuzzer; no step moved in the workflow and no command changed. From those runs' step
  medians plus the shared setup, the groups are expected to take `smoke-ladder-fuzz` 13.1
  minutes, `player` 10.1, `homebrew` 10.5, `cosim` 9.3 and `selftests` 12.4, and `routes` to
  stay at its measured 13.6. Over 21 completed full runs (measured 2026-11-27 to 2026-11-28)
  their medians were `smoke-ladder-fuzz` 10.9 minutes, `player` 10.0, `homebrew` 10.2, `routes`
  13.3, `cosim` 8.9 and `selftests` 11.3. Steps that read what another step builds share its
  part: the staged production smoke follows the production smoke (`smoke`), and the installer
  package and the staging smoke use `build/nakagawa_player.exe` from the player build
  (`player`). The homebrew route tests build their own player under a scratch `BUILD_ROOT`,
  `display-smoke-run` builds its own guests, and the cosimulation, snapshot, verify and mutant
  targets build their own inputs. The compiler cache is keyed on the group, so after a change to the groups
  a group restores only an older entry under its name, if one is left, until a run on `main` has
  saved a current one; the new `smoke-ladder-fuzz`, `player`, `homebrew` and `cosim` groups have
  none, so their first runs compile without a restored cache. When `run_installer` applies, the
  player group stages the already-built
  player and its runtime closure into a package artifact; an installer-only change therefore
  runs all six Windows groups, and a failed staging or upload step fails `windows_runtime`.
  The separate `windows_installer`
  job downloads that artifact, downloads the locked Inno Setup (up to three attempts) and checks its
  SHA-256 before a silent `/CURRENTUSER` install under the runner temp folder, and runs
  `tools/test_installer.py` with `NK_INSTALLER_REQUIRE_COMPILER=1`, so the compiler-backed tests
  (reproducible builds, and `RealProbeTests`, which run the script's uninstall-data and upgrade
  delete routines on temp folders with junctions, symbolic links and a read-only file, and its path
  compare on the 8.3 short and long spellings of one folder) fail instead of skipping. It then builds
  `Setup.exe` and runs `tools/verify_installer.py`, which installs, uninstalls, checks an upgrade
  in place over an older synthetic release and exercises the optional Desktop shortcut, then repeats
  the build and compares both SHA-256 values.
  With `--start-disc` (a synthetic disc from `showcase.py stage-iso`) that tool also starts the player it
  installed (#5733): `--version`, `--help` and `--stage-only`, without a window, from the install folder and
  from a copy below a name with a space and accented letters. The player's environment is made from nothing,
  with only Windows' own folders on `PATH` and its data under a temporary folder. Every other Windows start
  in CI has MSYS2 on `PATH`, where a DLL missing from the package goes unnoticed; here it ends the player
  with 0xC0000135, which the tool prints with its meaning. As a control the copy then loses `SDL3.dll`. The
  player loads that file itself, so it must name it and end with exit code 10 (#6168), and the step fails unless
  the tool's output names that control. `--start-only <folder>` runs the starts alone on an unzipped release.
  Each install runs with Setup's `/LOG=`, and a failed one reports Setup's PrepareToInstall message
  (or the log's last lines) beside its exit code. The job requires
  `allow_substantive == true`, so quick runs skip this heavy gate.
- **Release prerequisites route (#3458).** On the nightly schedule and a manual run (the classifier's
  `run_release_prereqs`, `RELEASE_PREREQS_EVENTS` in `tools/ci_paths.py`), the `homebrew` part also builds a title the way a user of the Windows ZIP does. Every other Windows
  route builds with `setup-msys2`'s full MSYS2 and its pacman database, which is how the notices
  step of #3450 reached a release candidate green. The step stages `prereqs/` with the release's
  own command (`python -m tools.nk_core.prereq_fetcher --bundle-dest`, as in
  [`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md)), from an Actions cache of the downloaded archives
  keyed by `assets/prereq_manifest.json`; staging checks each archive's pinned size and SHA-256
  before use. A cache miss downloads about 330 MB: the binaries from `repo.msys2.org` and
  `www.python.org`, and the sources whose licence files the bundle copies from `www.python.org`,
  `repo.msys2.org` and `github.com` (whose downloads redirect to `codeload.github.com`). It then runs
  `TestPlayerPackageRoute.test_release_zip_builds_a_title_with_only_its_own_prereqs`
  (`tools/test_player_package_route.py`) with `NK_RELEASE_PREREQS_REQUIRED=1`: `bin/`, `source/` and
  that `prereqs/` side by side, checked first by `release_layout_problems` and then packed as the ZIP
  packs them (#4266), and the player's BUILD
  PACKAGE route (`tests/native/test_package_builder.c --build-package`, which unpacks a packed ZIP's
  tools and takes a valid `prereqs/` as the player does) with only the bundle's UCRT64 bin and Python
  and the Windows system folders on `PATH`. Every DLL in the package that the bundle's UCRT64 bin
  also carries, `SDL3.dll` and `libiconv-2.dll` always among them, must be the bundle's bytes
  (`bundle_dll_mismatches`), and libiconv's notice must carry the bundle record's version.
  In every Python run, `TestReleaseLayoutRules` checks each layout rule on a synthetic bundle, and
  `TestBundleRuntimeDlls` runs the package build's runtime staging step against a synthetic bundle
  and a synthetic system MSYS2. `CI required` reads `run_release_prereqs` as a folded step flag, so a
  missing classifier output fails it rather than skipping the step.
  A pull request's run never takes this route, the `ci-full-matrix` label's included. A pull request
  that changes it is checked by running the step's two commands locally on Windows (the nightly
  covers it after landing). Do not dispatch `CI` on its branch for it: like any run that is not a
  pull-request run, that dispatch's `CI required` check is a `FOREIGN_PRODUCER` finding at the head
  until the next push ("Asking for the full checks on one pull request").

`CI required` needs `classify`, `hygiene`, `public_export`, `guest_fixtures`, `python_tools`, `native_tools`,
`windows_runtime`, `windows_installer` and `android_build`. The installer result is required
only when `run_installer` is true, and the fixture job's (`GUEST_FIXTURES_RESULT`) whenever its
condition holds: `allow_substantive`, and `run_python`, `run_windows` or `run_installer`. The
Markdown lint and the main smoke reach it through the always-required hygiene job they now belong
to, so `tools/ci_required.py` takes no result of their own; it only checks that their run flags
(`RUN_MARKDOWN`, `RUN_MAIN_SMOKE`) are explicit booleans. The fixture build reached
it through `public_export` while it was a step there; the separate `profile_zero_fixture` job
before that reached it only through the gates that needed it. Each merged job's `timeout-minutes`
covers its parts: hygiene 35 (15 + 10 + 10), public export 30 (15 + 15) while it held the
fixture steps, 15 each for it and `guest_fixtures` now, each Windows group 25 per part plus the own
limit of each step in it (smoke-ladder-fuzz 75, player 25, homebrew 85 with the homebrew import
routes' 25 and the release prerequisites route's 35, routes 25, cosim 25, selftests 45 with the Windows-only Python tests' 20), and each Python shard 60, twice the former 30 because it
does about twice the work.

Since #4694 six limits hold more than that, each about twice the slowest successful run among the 60
newest `CI` runs on 2026-12-16, because a slow hosted runner cancelled the Windows `routes` group at its
limit in 7 of 17 runs (its native core suite took 13 to 22 minutes): Windows `routes` 50 (slowest
successful run 22.9 minutes), `cosim` 35 (16.0) and `player` 30 (13.6), `native_tools` 60 (29.1), `linux_gcc16` 35
(15.2), `linux_arm64` 35 (15.4) and `c_coverage` 105 (51.7, one run). `static_analysis` has 60, and no hosted run
yet. Windows `player` has 60 since #6159: its 699 window tests take 22 minutes, and the job ran into its 30.
Windows `routes` has 85 since #6195: it passed in 42.8 and 44.2 minutes with #6159, close to its 50.
`native_tools` has 120 since #6261: its `gpu` part passed in up to 58.7 minutes, close to its 60.
A limit still ends a hung job;
`tools/test_public_ci_wiring.py` pins the Windows groups' numbers. Since #5734 the Windows
`smoke-ladder-fuzz` group holds 120, its 75 and 45 for the package tests its `smoke` part runs nightly and on a manual run.

The trade-offs: a step that fails stops the later steps of its own job, so a pull request that
fails, for example, the Windows smoke part does not learn about its ladder part in the same run
(the Markdown lint is the exception above). A Python shard now takes about as long as the old
slowest shard, and the longest Windows group about 13 minutes instead of 10-12, which is still
shorter than a Python shard, so a run on idle runners takes about as long as before, and less
time waiting when other runs are queued. The smoke group later grew to the 25.0-minute median
above; since #3166 the longest Windows groups are expected at about 13 to 14 minutes (`routes` and
`smoke-ladder-fuzz`), and were measured at medians of 13.3 and 10.9 over the 21 runs above, for
two more Windows runners per run.
`tools/test_public_ci_wiring.py` (`PublicExportJobTests`, `WindowsRuntimePartitionTests`)
pins the merged jobs: every former step with its command and condition, its order, every
Windows step in exactly one pinned part, and every Windows part in exactly one group. It pins
the split of `public_export` and `guest_fixtures` the same way: each step in exactly one of the
two, in order, with its command and condition.

#### Tests-only changes

A `tools/test_<subject>.py` file used to route by its subject: `test_codegen_x.py` counted
as a `codegen` change and started the native and Windows jobs, about nine runner legs then and
about 15 now. Those
jobs never run a test module unless a build or CI descriptor names it (the Makefile, `mk/`,
`CMakeLists.txt`, the workflows) or a tool, driver or fixture script does: they run make
targets and a few fixed `unittest` module names, not a discovery sweep; the one discovery, in the
`gpu` part of `native_tools`, runs only `tools/test_gl_*.py`. `tools/ci_paths.py`
therefore reads those files (`_native_gate_sources`) and treats a test module as checked by
the Python shards alone unless one of them names it as a whole identifier, or a module that
is run imports it or names it as a string, transitively (`_gate_executed_tests`;
`tests/native/test_player_ui.py` imports `tools/test_player_package_route`, which therefore
stays routed). Anything else keeps its route: a module a descriptor names (for example
`test_flash0_font`, which `ci.yml` runs on Windows, and `test_public_ci_wiring`, which `ci.yml` names in
comments), a `test_gl_*.py` module, which that discovery runs, a deleted
module a descriptor still names, a classifier test (`test_ci_paths`, `test_ci_required`,
`test_ci_test_shards`), any non-test file beside it, an unparsable gate module (every test
then counts as run), and every unreadable-descriptor case. A gate that loads a test module
by a computed name would escape this and must name the module literally. The exported subject
flags (`build_system`, `python_tools`, ...) are unchanged; only `run_native`,
`run_windows` and `run_installer` (which follows `run_native`) skip.

A test module that holds a Windows-only test (one `python tools/ci_test_shards.py
--windows-only` selects; [What hosted CI does not run](#what-hosted-ci-does-not-run)) also routes `run_windows` on its
own, so a change to it runs windows_runtime's `selftests` group on its own head; it routes
neither `run_native` nor `run_installer`. `ci_paths.py` imports that selection
(`_windows_only_test_modules`) instead of keeping a list; when it cannot be computed, every
`tools/test_*.py` module routes `run_windows`.

A test module that `android_build` runs, and the `tools/<subject>.py` it tests, route `run_native`, the flag that
starts that job: the self-hosted pool has no JDK, so on a landing batch no other job runs those tests
([#5498](https://github.com/Jstar269/nakagawa-recomp/issues/5498)). `ci_paths.py` reads the modules from
`allowed_skips` ([Tests that may skip](#tests-that-may-skip)), so a module listed for the job is routed without
an edit. `_native_gate_sources` reads the modules of every `runs_in` there too, because a step can take its tests from
that list and name none; when the list cannot be read, every `tools/test_*.py` module routes `run_native`.

#### Trusted CodeQL on pull requests

`Trusted CodeQL` is the producer of the required `CodeQL` status: GitHub's code scanning
creates that check only when a SARIF upload for the pull request's merge commit is
processed, and no job of ours can post it.

**Batch heads only.** A pull request wake is analysed only when the head is a branch of this
repository whose name starts with `batch/`. Those are the batch pull requests the
maintainer lands through. Hosted Actions runs about 20 jobs at once, and an analysis takes
13 to 75 minutes, so analysing every push of every pull request and then the batch that
carries it spent the runner budget twice. Each change is now analysed once in its batch,
and again on the push to `main`. The rule is the `prepare` job's `if:` in the default
branch's `codeql.yml`; `github.event.workflow_run.head_repository` and `head_branch` come
from GitHub's run record, not from the candidate. A fork head named `batch/...`, a missing
head repository and any other branch all skip `prepare`, and with it `analyze` and
`upload`. Such a head has no `CodeQL` check, not an empty or neutral one, so it cannot be
merged directly. That rests on the `main-minimal` ruleset requiring `CodeQL` and keeping its
`bypass_actors` list empty (both read from the ruleset on 2026-11-05;
[`PROVENANCE_MERGE_GATE.md`](PROVENANCE_MERGE_GATE.md#maintainer-configuration)).

For an early scan of any open pull request, or before landing one outside a batch, run
`gh workflow run codeql.yml -f pull_request_number=<n>`. That is safe for `codeql.yml`, which runs from
`main`; a manual run of `ci.yml` on the pull request's branch
[blocks its commit](#a-manual-run-on-a-pull-requests-branch-blocks-its-commit). The CodeQL run is titled
`Trusted CodeQL (PR #<n>)`, so a dispatch can be matched to its pull request; every other
run is titled `Trusted CodeQL`. A merge-queue group, a push to
`main`, the weekly schedule and a dispatch always run `prepare`.

On a batch head or a dispatched pull request, `prepare` and `upload` always run, and
`prepare` decides, from the default branch's `tools/ci_paths.py --codeql-scope BASE
MERGE`, whether the diff can change a result:

- **Analysed in full:** any added, changed, deleted or renamed C/C++ source or header, Java
  source, `AndroidManifest.xml`, Python
  file, workflow, action or `.github/codeql/` file; an unreadable diff or any name that cannot
  be classified with confidence (the diff is read with `git diff -z`, so names are verbatim;
  a quote, backslash, control character or edge whitespace still forces a scan); a
  merge-queue group; a push to `main`; the weekly schedule; and a manual dispatch with `force_scan`.
- **Skipped:** a diff made only of other files (documentation, assets, `Makefile` and `mk/`,
  JSON, PowerShell, Gradle build files). `build-mode: none` means the C analysis reads source
  files and never builds, so a build file cannot change it, and the Java analysis is given no
  build file at all ([The Java analysis](#the-java-analysis)). The `upload` job then writes one empty SARIF
  result for each of the four categories, each carrying a note that the analysis was
  skipped and why, and sends it through the same stale-head checks and the same upload as a
  real result. The required `CodeQL` check reports on the exact merge commit as before.

The decision is made by the default branch's copy of the workflow and classifier, from git
objects, so a pull request cannot widen or narrow its own scan. `codeql-wake.yml` has no
path filter. Its `wake` job runs only for a merge group or for a pull request from a
`batch/` branch of this repository, the same heads `prepare` accepts, so other pushes use
no runner. That file is candidate-controlled: a pull request that edits the filter can drop
only its own wake, which leaves its required check missing, and a wake it adds back is still
refused by `prepare`.

If an empty upload is ever refused, `gh workflow run codeql.yml -f pull_request_number=N
-f force_scan=true` analyses that pull request in full.

#### Verdict timing

The verdict's wait for a runner follows the CI queue. The verdict job is created when a producer finishes, which is
when the repository's own matrix has most jobs queued, so it waits in the same queue as the Windows and Python legs
under the account's concurrent-job limit. Starting fewer jobs per push, as the path gates above do, shortens it.

The verdict does not run on `ready_for_review` itself: that event starts a full CI run, whose completion re-judges
the head, and a verdict run on the transition could only judge the previous CI run. Every label event still
re-judges, whatever the label. A newer run for a head replaces that head's pending run, so a run that judged nothing
could leave a verdict standing that a withdrawn approval should have changed.

The workflow re-triggers on `CI` alone. A run started when `OSV-Scanner` or `Dependency Review` finished could only
re-post `pending`, and it held the head's concurrency group. Its verdict job skips (no runner) when the triggering
run is a cancelled first attempt, which is usually a head a newer push superseded. Both are fail-closed: a
skipped run leaves the head at `pending`, never `success`. If the current head's CI is cancelled, a re-run (attempt 2 or later) is
judged as usual; if `OSV-Scanner`, `Dependency Review` or the provenance attestation finishes after `CI`, dispatch
the verdict (see "Re-running" under [Trusted CI verdict](#trusted-ci-verdict)).

### OpenSSF Scorecard

The OpenSSF Scorecard workflow (`.github/workflows/scorecards.yml`) runs daily, and on demand from the
Actions tab. It doesn't run on every push to `main`, because each run spends the repository's shared hourly
`GITHUB_TOKEN` API budget. It uploads SARIF to GitHub code scanning and publishes results to scorecard.dev
for the README badge.
Triage findings through the usual issue process. The workflow does not change branch-protection
settings.

### Nightly dev build

`.github/workflows/nightly.yml` is a workflow of its own, apart from the nightly schedule of `ci.yml` above. It runs at
06:20 UTC and by hand, only in this repository and only for `main`; what it makes is described in
[Nightly dev builds](PREVIEW_RELEASE.md#nightly-dev-builds). All its jobs use hosted runners:

| Job | What it does | Rights |
| --- | --- | --- |
| `plan` | names the build, and ends the run when the newest nightly already is `main`'s head | read |
| `windows`, `linux` | build the player with the steps of the release's candidate jobs and write the package | read |
| `check_windows`, `check_linux` | unpack the finished package on a fresh machine, scan it, start it and build a title with it. Linux also runs the title under Xvfb with Mesa and checks for eight presented frames | read |
| `android` | builds the unsigned arm64 APK and checks its libraries and alignment | read |
| `sign_android` | checks the app ID, labels and version, signs the APK and checks its certificate and alignment | `nightly-android` environment only |
| `attest` | GitHub's build attestation of the checked files | `attestations` and `id-token: write` |
| `publish` | renews the pre-release `nightly` | `contents: write` |

The signer, attestation and publishing jobs check nothing out and run no project code.
Only the signer sees the [nightly key](RELEASE_SIGNING.md#the-key-for-nightly-android-apps).
Until both secrets and the fingerprint are present, it leaves Android out and the desktop jobs can publish.
Once configured, a failed build, sign or check stops publication. Only one run goes at a time.

### Quick and full checks

Hosted CI has two tiers. The **quick checks** are `Classify change`, `Hygiene and security` (with its
Markdown step), the public export audit, `Generated files and repository lints`, the early gates the
changed paths route ([Early gates](#early-gates)) and their aggregate, `CI quick checks`, which take a
few minutes. The **full checks** add the Python
tooling gates, the native and translation gates, the Android launcher build, the
Windows runtime gate, the Windows installer job and the guest fixture builds, as the changed
paths route them, and their aggregate, `CI required`, which take about half an hour for a change that routes
everything. OSV-Scanner, Dependency Review, the provenance attestation and the
Trusted CI verdict run on every push in both tiers.

The repository variable `NK_CI_TIERS` switches the tiers. While it is not `on`, only a Draft runs the
quick checks: every other pull request runs the full checks on each push, its head lands on its own
`success` or in a batch, and the `ci-full-matrix` label changes nothing. While it is `on`, a pull
request from a branch of this repository runs the quick checks on each push and gets the full checks
when it is batched for landing or labelled. The rest of this section says which rules apply only
while it is `on`.

`tools/ci_paths.py` exports `tier`. Its value `light` is what this page calls a quick run, and the jobs
of a quick run are the quick checks; `full` is a full run. A run is `full` for a manual dispatch, the
nightly schedule, a merge group, a push to `main`, and a pull request that is not a Draft and is any
of: a `batch/` branch of this repository, from a fork, a `carry/` or `desk/` branch (the desk's copy of
a fork's pull request), labelled `ci-full-matrix`, or run while the repository variable `NK_CI_TIERS`
is not `on`. Every other pull-request run is `light`. On a pull request `allow_substantive` is true
exactly when `tier` is `full`, and every substantive job gates on it. The path flags (`run_python`,
`run_native`, `run_windows`, `run_installer`, `run_markdown`) do not depend on the tier, so a full run
routes exactly the gates the quick run of the same change skipped. A pull request's changed paths are what
its merge commit adds to the `main` commit it was made on, in both tiers. What `main` changed after the event's
base was recorded is not the pull request's, and routes nothing. No gate relied on that wider set: it was empty whenever
the recorded base was current, as it is for a head that is up to date with `main`, the only kind the ruleset lets land. What a push to `main` runs is
unchanged: `allow_substantive` still narrows it there, and `CI required` still runs.

A tool that generates a game's code or builds its package routes the native, Windows and Android jobs,
not the Python ones alone. `tools/ci_paths.py` reads the list from the imports of the code generator, the
analyzer and `tools/nk_cli.py` (`_native_tool_import_closure`), so a module one of them starts to use is
routed without a second list.

`Generated files and repository lints` runs only on a quick run. It holds checks that a quick run
would otherwise leave to the landing batch, each of which the full tier runs inside a longer job
(a change to a file `tools/regen_all.py` regenerates routes the Python tooling job, so a full run
of a documentation-only change still checks it):
`python -m unittest tools.test_lint_docs`, `python -m unittest tools.test_readme_images` (README.md and
`docs/images/` route as documentation only), `python tools/format_portability_check.py`,
`python tools/regen_all.py --check --base <the pull request's base SHA>`,
and the tools mypy baseline (`tools/mypy_baseline.py --scope
issue-1391`, then without `--scope`, with the Python tooling job's pinned install).

#### Early gates

A landing batch used to be the first run of the full checks on a pull request, so one late failure took the
whole batch down. An audit of the 60 failed landing batches before 2026-12-17 found that most of those
failures came from three cheap checks the full tier runs: a Linux `-Werror` or C99 error in test C (12),
the player UI tests (13), and a Python test the change selected only by the whole suite (for example #4071
and #4443). A quick run now runs those three early, each only when the changed paths route it, and repeats
the full tier's own commands for it. They run as well as, never instead of, the full checks: a batch still
runs every gate it ran before.

| Job | Runs on a quick run when | What it runs | Typical time |
| --- | --- | --- | --- |
| `Quick Linux C compile` (`quick_c_compile`) | `run_quick_c`: a changed `.c`, `.h`, `.inc`, `.cpp` or `.hpp` file anywhere, a `CMakeLists.txt` or a `*.cmake` file | `native_tools`' own setup steps, byte for byte, then every CMake target, test executables included, in the two configurations `native_tools` builds, the default one (no build type) and Release (`-std=c99`, extensions off, `-Wall -Wextra -Werror`; Release adds `-O3`), four jobs at a time | about 4 minutes, half of it building the pinned SDL3 and SDL3_ttf |
| `Quick Python tests (selected)` (`quick_python`) | `run_python`, the flag that routes the Python tooling job | the test modules `tools/contrib_check.py` selects for the changed paths (`python_test_modules` and the tree readers it names), planned into four parallel lanes from the measured weights by `python tools/ci_test_shards.py --quick` | 4 to 7 minutes |
| `Quick player UI tests` (`quick_player_ui`) | `run_quick_player_ui`: a change under `src/player/` or `src/ui/`, a test file the `player-ui-regressions` and `player-ui-tests` targets build or run, or a document a native test reads | `native_tools`' setup, then its two player UI steps: `make CC=gcc player-ui-regressions` and the headless `make CC=gcc player-ui-tests` (`tests/native/test_player_ui.py`) | about 8 minutes |

Each early gate is part of the quick verdict: `CI quick checks` waits for all three and fails unless each
routed one succeeded and each unrouted one was skipped (`tools/ci_required.py --quick`; a flag that is not
an explicit `true` or `false` is red). So `LIGHT_CI_GREEN` comes no sooner than before for a change that
routes none of them, and later, by the slowest routed gate, for one that does. A full run starts none of
them: its own jobs run the same commands.

The quick Python lanes leave out what a quick budget cannot hold: any test unit measured over 120 seconds,
and then the heaviest units until every lane fits in 180 planned seconds. The weights are measured one
process to a runner, and four lanes on one four-core runner take 1.5 to 2.8 times their planned seconds,
so a full lane runs about six minutes. The step names what it left out. Those
units, and every module the selection does not name, run in the Python shards at batch time as before (six, or five for a recipe-only `Makefile` edit).
The selection is a speed-up, not a gate of its own: if it misses a module, the batch still runs it.

What the early gates do not cover, deliberately:

- The GCC 16 canary's own compile. Three of the 12 C failures were that canary (not required) rejecting
  an implicit `usleep` declaration in test C that only a Makefile target builds; GCC 13 warns there. The
  canary takes about 15 minutes in its container and runs at night, so such a failure shows there.
- `src/core/` for the player UI tests. The UI tests read the player's state through `src/core`, but routing
  every core change to a nine-minute UI job would cost more than the two batches it would have saved.
- The rest of `native_tools` (the runtime selftests, the translation gates) and the Windows gates.

`tools/contrib_check.py` is not a CI-protected file. `tools/ci_test_shards.py`, which is, imports it only
for the selection. A change that weakens the selection can only make the quick run test less; it cannot
skip a gate, because the full tier does not use it.

Cost per push of a quick run, on top of the existing quick checks, measured on #4865's own runs: a C change
under `src/player/` added about 20 runner-minutes (all three gates: 4, 7 and 8 minutes) and `CI quick checks`
finished 5 minutes after hygiene did; a Python change added about 4 runner-minutes (the Python gate alone,
its four lanes on one runner) and 2.5 minutes of wait. Another C change routes the C and Python gates, about
8 to 11 runner-minutes. A documentation-only change that no `tools/` module names routes none of them and
adds nothing. The gates start together after `Classify change`, so a quick run holds at most three more of
the account's 20 concurrent runners.

A quick run is never green for landing. `CI required` does not run on it, and `tools/ci_required.py`
fails any pull-request run whose substantive gates were suppressed, so the
[Trusted CI verdict](#trusted-ci-verdict), which reports `success` only when `CI required` succeeded at
the exact head, reports `pending` with `LIGHT_CI_GREEN` instead (a Draft gets `DRAFT_LIGHT_CI`). While
`NK_CI_TIERS` is `on`, the landing desk batches heads in that state; the batch's head gets the full checks, the attestation, CodeQL and its own verdict, and only
that head merges. `tools/test_public_ci_wiring.py` (`TwoTierInvariantTests`) evaluates the workflow's
own conditions and fails if `CI required` can be green while a routed gate did not run.

**Asking for the full checks on one pull request.** While `NK_CI_TIERS` is `on`, a maintainer adds the
`ci-full-matrix` label and
re-runs all jobs of the newest `CI` run at the head (`gh run rerun <run-id>`); any later push runs
them too. "Re-run failed jobs" does not change the tier, because it keeps the first attempt's
classification. The classifier reads the label from GitHub when the run starts, because a re-run
reuses the first attempt's event. The label is not an approval: the verdict never reads it. Removing
it makes the next run a quick one. Do not dispatch `CI` on the branch by hand instead: a `CI required`
check from a run that is not a pull-request run is a `FOREIGN_PRODUCER` finding until the next push.

**Waiting on a pull request.** While `NK_CI_TIERS` is `on`, `Trusted CI verdict` stays `pending` on a
quick-green head, so
`gh pr checks --watch` does not return; watch the run instead (`gh run watch <run-id>`).

**Turning it off.** Delete `NK_CI_TIERS` or set it to anything but `on`: the next push of every pull
request runs the full checks again.

#### Draft pull requests

A Draft always runs the quick checks, whatever its label or the switch, and the verdict reports
`DRAFT_LIGHT_CI` for it, so no Draft joins a landing batch. The verdict reads the draft state from
GitHub, and a draft state that is not `false` counts as a Draft. Marking it Ready starts a run at the
same head (`ready_for_review`), whose completion judges the head again. `converted_to_draft` starts a
quick run, and the shared concurrency group cancels a full run still in progress, so a Draft holds no
substantive runner. `provenance-attestation.yml` lists `ready_for_review` as well.

`CI required` is the aggregate of a full run. It runs with `always()` whenever the tier is not
`light`, accepts an intentionally skipped irrelevant job, and fails when a classifier-applicable job
fails, is cancelled, or is otherwise incomplete. A failed hygiene/security job or public-export job is
never hidden by the aggregate. The `main` ruleset does not name this job: it requires the
[Trusted CI verdict](#trusted-ci-verdict), which reports `success` only when this job succeeded.

### ClusterFuzzLite C fuzzing

Pull requests that change the fuzzed code run the pinned ClusterFuzzLite workflow in
`.github/workflows/clusterfuzzlite.yml`: `src/core/nk_json.c`, `src/core/nk_json.h`,
`tests/fuzzers/`, `.clusterfuzzlite/` and the workflow file itself (a path filter; the
check is not a required status, so a pull request that skips it waits on nothing). A nightly
and a manual run fuzz the whole target for five minutes in `batch` mode, since there is no
diff for `code-change` mode to follow. On a pull request the fuzzing step gets the word `none`
in place of `GITHUB_TOKEN`, so it starts from the seed corpus. With a token, the action searches the
repository's artifacts for the saved corpus and, after a reproducible crash, up to three more times
for an older build this project never uploads. A search that finds nothing ends only after as many
artifacts as GitHub's `total_count`, which can be higher than the number GitHub lists: on 2026-12-22
the same loop in the build step spent nearly all of the repository's 5,000 hourly `GITHUB_TOKEN`
requests in 18 minutes. A reproducible crash still fails the check; the action drops one it can't
reproduce, with or without a token. The nightly and manual runs keep the token and the
saved corpus. The C target
`tests/fuzzers/test_nk_json_fuzzer.c` calls the public `nk_json_parse` API
with bounded synthetic bytes and exercises nesting at the `NK_JSON_MAX_DEPTH`
boundary. The project configuration is `.clusterfuzzlite/project.yaml`; the
Clang/libFuzzer build is defined by `.clusterfuzzlite/Dockerfile` and
`.clusterfuzzlite/build.sh`. AddressSanitizer code-change fuzzing is capped
at 60 seconds with a 4 KiB maximum input. The target does not use title files,
retail inputs, or hardware.

A hang fails the check in minutes: `Build fuzzers` (normally about one minute) stops at 6
minutes, the fuzzing step (a little over five minutes on the nightly run) at 8, and the whole job
at 16. The build sets the action's `keep-unaffected-fuzz-targets` input. Without it, a pull request
run searches the repository's artifacts for a coverage report to decide which fuzz targets to
drop, and that search hung for up to 19 minutes (#5444). The project uploads no coverage report
and has one target, so the search had nothing to decide.

### Project website (GitHub Pages)

`.github/workflows/pages.yml` publishes the project website,
<https://jstar269.github.io/Nakagawa-Recomp/>, from [`docs/index.html`](index.html). Pages paths
are case-sensitive, so the lowercase address returns 404. The repository's Pages source is "GitHub
Actions". The page is one static file with inline CSS and two small inline scripts (one applies a
remembered theme before the first paint; the other is the theme picker, which keeps a choice in the
visitor's own browser), and no web fonts. The page itself loads no script or file from another site except
the showcase video's YouTube player, embedded in the opening section, which runs YouTube's own scripts and
video inside its frame. It shows two launcher screenshots,
`docs/media/launcher-library-2.png` and `docs/media/launcher-building-2.png`, with their notice, and link
previews show the share card `docs/images/brand/og-card-3.png`. The artifact also carries the presentation
clip `docs/media/hst-rally.mp4` for the README's link. The build job copies an explicit list of
files into the artifact, so nothing else in the tree is published, and fails when the page
names a local file the list does not copy. Before it uploads the artifact, it runs
`tools/test_site_mobile.py` on the assembled site: headless Chromium (Playwright, hash-pinned)
renders the page at 360x780, 390x844, 430x932 and 1280x800 in Auto with a light system, Auto with
a dark system, picked Light and picked Dark, and fails on sideways overflow, a section whose
background does not match the active theme, text below WCAG AA contrast, a phone tap target
under 44 px, a theme picker that does not switch the whole page, or a missing image or link
target. Locally the browser half reports SKIP when Playwright or its Chromium is missing; the
workflow sets `NK_SITE_TEST_REQUIRED=1` so it cannot skip there. A pull request that touches
those paths, or the test, runs the build job only; a push to `main`, or a manual run on `main`, also deploys through
`actions/deploy-pages`. Only the deploy job holds `pages: write` and `id-token: write`, and
the `github-pages` environment accepts deployments from `main` alone. To preview the site,
open `docs/index.html` from a checkout: its relative image paths resolve the same way. Keep
the page's status text in step with `README.md`, `docs/COMPATIBILITY.md` and the release notes.

### Hygiene beside the substantive gates

The native job, the GCC 16 canary, the Android launcher build and the C coverage job wait
only for `classify` (`needs: [classify]`). The Python, Windows and Linux arm64 jobs also wait for
`guest_fixtures` (`needs: [classify, guest_fixtures]`) and require its success. All three
download the profile-zero fixture. Windows also downloads the homebrew fixtures. None waits for `hygiene`
or the public-export audit, which run beside them. `CI required` still requires the hygiene
result (`HYGIENE_RESULT`), the public-export result (`PUBLIC_EXPORT_RESULT`) and, whenever
its condition holds, the fixture job's (`GUEST_FIXTURES_RESULT`), so no failure is hidden.
The trade-off is that a pull request that fails hygiene or the export audit also spends
runner time on the expensive gates that started beside it, where a failed audit used to skip
them.

The gates first waited for hygiene too, so its all-files pre-commit run, Betterleaks history
scan and canaries (98 s median across 40 recent pull requests, as measured from their job
timings) sat in front of every expensive gate. When they stopped waiting for it, the
public-export audit stayed a dependency: it is the publication-integrity boundary, it was
measured at about 52 s, and it kept the candidate export ordered before any substantive job
started. In #2198 the separate `profile_zero_fixture` job became later steps of
`public_export`, so the jobs that download the fixtures waited for the export step as well.
That step runs only when the classifier routes `security_publication` and on a manual run,
and then it is long. Over the 20 newest successful first-attempt runs of `ci.yml` that ran the
full matrix (2026-11-25 20:44 to 2026-11-26 18:05 UTC), it ran in 4, for a median of 233 s
(189 to 237 s). The merged job's median was 0.7 minutes, but its 90th percentile was
4.5 minutes and its longest 4.7, and the gates' jobs were created a median of 1.1 minutes
after the run started, 5.0 minutes at the 90th percentile and 5.1 at most. So the fixture
builds are their own job again, `guest_fixtures`: on a run whose export step runs, the gates
are expected to start about as early as on one whose step is skipped, once the fixture job
has ended, and the audit runs beside them. The main smoke is not
changed: its steps, now in the hygiene job after hygiene's own, never run on pull requests and
are not a substantive gate. They carry `run_main_smoke` (a push to `main`, or a manual, merge-queue
or nightly run) and skip whenever `native_tools` runs, whose `core` part runs the same two
commands, so they run only on a push to `main` that does not re-run the substantive gates.

### Native gates in parallel parts

The `native_tools` job runs as five matrix parts, as `windows_runtime` does (#694). Run
serially, its gates took about 14.4 minutes and set the length of every CI run, while its
setup took about 25 seconds with warm caches. Every part repeats that setup: the apt
packages, the pinned SDL3 and SDL3_ttf installs, PSPDEV and the build directory. Each
gate runs in exactly one part with the command it had in the serial job:

- `core`: the FFmpeg H.264 media selftest, the import-audit and provenance-gap gates, the
  portable objects and format check, and the native core suite.
  It also runs the parser mutation fuzzers under AddressSanitizer and UndefinedBehaviorSanitizer
  with recovery off (`make CC=gcc FUZZ_ITERS=5000 fuzz-parsers`, audit finding F-6cc53528): the
  `tests/native/test_fuzz_parsers.c` harness from its fixed seed with its per-stage caps, then
  the PSMF producer and media selftests' mutation loops at the same depth, and the same
  `fuzz-parsers` suite under clang UBSan in trap mode (`-fsanitize=undefined -fsanitize-trap=all`,
  #3523), which catches `pointer-overflow` on `NULL + 0` without needing a sanitizer runtime. The
  run is bounded and deterministic and reads no outside input; `native-core-tests` runs the same
  harness at 100
  iterations without a sanitizer.
- `translation`: the HLE, scheduler and dispatch selftests, cosimulation and its mutation
  corpus, the interpreter, VFPU, strbuf and ATRAC3+
  selftests, the microtest codegen gates, and the analysis IR module gate
  (`tools/test_analysis_ir.py`'s `AnalysisIrModuleGateTests`). The Python shards have no
  PSPDEV and report that gate's showcase half as `NOT_RUN`; this part builds the showcase
  PRXs with PSPDEV and sets `NK_ANALYSIS_IR_SHOWCASE_REQUIRED=1`, so a missing PSPDEV fails
  the step instead of skipping it. It also runs the tests that build a program with PSPDEV
  (`tools/test_miss_seeds.py`, `tools/test_codegen_pairs.py`), with the Unicorn MIPS core installed
  for that step; a skipped one fails it.
  On the nightly schedule only, `translation` also runs `make CC=gcc selftest-repeat` after
  the single scheduler and HLE thread runs: it reruns the three `sched_selftest_*` binaries
  and `hle_thread_selftest` they built `SELFTEST_REPEAT` times (default 20), stops at the
  first failure and prints the iteration and binary that failed (#1846). Pull requests, pushes,
  merge groups and manual runs skip it, so their time is unchanged.
  Also nightly only, three steps compile as a player's package does, translated code at `-O1` and the
  runtime at `-O2`, where every other step here uses `-O0`
  ([#5732](https://github.com/Jstar269/nakagawa-recomp/issues/5732)): the cosimulation
  (`cosim-selftest-opt`, 15 seconds on a four-core Linux container), the scalar instruction form sweep
  (`form-sweep-selftest`, 20 seconds) and the scheduler and HLE thread selftests (about 2.5 minutes).
- `gpu`: the GPU selftests on lavapipe: the snapshot sync selftest, the lavapipe check and the
  capture selftest, the coherence and VRAM view identity selftests, texture scaling, the Ace
  and mip chain selftests and their mutants, the utility dialog renderer selftest
  (`hle-dialog-render-selftest`, #3507), the FSR 3 pass selftest and frame generation's
  refusal. The FSR 1 and Anime4K checks (`display-smoke-fsr1` and `display-smoke-anime4k`)
  run offscreen on lavapipe. Both must print PASS. A local run without a Vulkan window or
  compute queue reports `NOT_RUN`.
  The OpenGL tests use the pinned SDL3 offscreen driver and Mesa llvmpipe: the presenter
  (#3612), and the GE's own shader against the software GE (#3493). The step
  runs `python3 -m unittest discover -s tools -p 'test_gl_*.py' -v` and prints the harness output.
  Changes to those test modules route the native matrix on a full pull request run. The step
  requires a bare unittest `OK`, and that both the `API desktop-gl-3.3-core` and `API gles-3.0`
  lines report llvmpipe. Only the presenter prints those lines, and `OK` alone does not prove its
  APIs: its six pixel cases run on each API the host offers. The GE shader's test prints `GEAPI`
  lines and, with the step's `NK_GL_PRESENT_LOG=1`, itself requires both APIs, each with the 55
  display-list cells within their recorded bounds and all 65,536 depth values. In either test a
  missing context or any unittest skip fails this part and therefore `CI required`; so does a
  presenter renderer other than llvmpipe.
  It reproduces the embedded
  SPIR-V byte for byte with the pinned compilers: the FSR 3 sets with DXC v1.10.2611 and the
  GPU backend's and player UI's GLSL sets with the Vulkan SDK 1.4.370.0 glslc
  (`tools/shader_embed.py`, `DXC_RELEASE` and `GLSLC_RELEASE`). Each archive is checked against
  the SHA-256 written in the workflow before it is unpacked, and a SKIP (any other compiler)
  fails the step. The nightly schedule also
  runs `gpu-coherence-twin-mutants` on lavapipe: its fourteen mutants each build their own
  coherence selftest, which is too long for every run.
- `player`: present pacing, the player UI tests and regressions, the CMake player and its
  Release build, the showcase and the two player smokes that stage its ISO. A third CMake tree
  configures with `NK_BOOTSTRAP_SDL3=ON`, with the SDL3 and SDL3_ttf package lookups off so that
  the pinned installs are not found, and builds `SDL3-shared` and `nakagawa_player` against the
  SDL3 release the bootstrap downloads and checks by its SHA-256: no other job builds that SDL3, so
  a change that let the project's `-Werror` reach its sources again (#3614) would otherwise be
  found by a user ([#4118](https://github.com/Jstar269/nakagawa-recomp/issues/4118)). The step
  fails unless the configure reports the bootstrap; it downloads from `github.com`, as the other
  pinned downloads of this job do.

The two parts that build with sanitizers, `core` and `translation`, first prove that those sanitizers still end a
broken program ([#2575](https://github.com/Jstar269/nakagawa-recomp/issues/2575)); without that, a flag that a compiler
drops would let every sanitizer build pass. `SanitizerLivenessTests` (`tools/test_native_core_build.py`)
builds one small program with each compiler and flag set the job uses. Each planted defect must end its run with the
right report: a write past a heap block, a signed overflow, a float too large for an `int` and, under clang, an
offset on a null pointer. In trap mode only SIGILL or SIGTRAP counts. The class also detects recovery. With
`NK_SANITIZERS_REQUIRED=1`, as here, a missing compiler or sanitizer is a failure, not a skip. It takes about a second
per part. It does not cover ClusterFuzzLite or the Python tests that build with sanitizers of their own.

The `routes` part builds the pinned PSPSDK `gu-cube` sample offline and runs it through a fresh
native player profile under Xvfb and lavapipe. It checks the refused filename, package validation,
120 accepted presents, changing cube pixels, and a scripted pause: the guest's clock stops, the
pause menu is drawn, and the guest's frames continue after it. The environment requires the test to run.
[Homebrew corpus](COMPATIBILITY.md#homebrew-corpus) gives the local command.
Then `tools/homebrew_corpus.py smoke` takes two more samples of the pinned corpus the way a user's homebrew
goes: built, imported, packaged and played (#2144). The scripted press must change the picture of
`controller-basic`, and `audio-polyphonic` must sound in the device mix. The step needs a `status=PASS` line for each,
so a run that could not start and a sample recorded as `KNOWN_FAIL` both fail it, and a failure prints the end of
every log. It uses no network and took 3.5 minutes on four local cores.
It then runs `test_build_validates_and_launches_through_the_player` (`tools/test_player_package_route.py`):
the UI-test player adds a source-owned disc, builds its package, opens it and presses Play, and the test
checks the frames the guest presented (#4975). With it runs
`test_a_packed_copy_unpacks_behind_its_card_and_goes_on_by_itself`: the same player on a packed copy, as in the
Windows ZIP, unpacks the build tools before the report page and before a build (#4266). A skip fails the step.
The same part runs the profile-zero production route (`make profile-zero-e2e` with
`NK_PROFILE_ZERO_REQUIRED=1`). All four build their own player and guest under a scratch build root,
so none reads what a `player` step built.

Steps that read what an earlier step built share its part. `needs.native_tools.result`
aggregates the parts, so `CI required` fails when any part fails.
`tools/test_public_ci_wiring.py` (`NativeToolsPartitionTests`) fails if a serial gate is
dropped, runs in more than one part, or changes its command, and pins the steps of the `gpu`
and `routes` parts by name.

Some Python tests skip on the shards for want of SDL3, PSPDEV or a cross compiler, which every part
installs. Each step below runs the ones [the list of allowed skips](#tests-that-may-skip) gives it, and a skip
fails it (#5731). Seconds are from a four-core Linux container; no hosted run has measured them yet:

- `translation`: the strict C compile that contrib-check runs on changed sources, on every unchanged one
  (16 seconds). It follows the cosimulation step, which writes a header one of the sources includes.
- `player`: the showcase demos the step before built, copied to another folder, validated and resolved
  there (2 seconds).
- `routes`: the player's and a title's link lines, the MIPS microtest encoding check, the symbol table
  of an image a MIPS cross compiler built, the 32-bit float flags and the pinned PSPSDK samples
  (6 seconds).
- `routes`, nightly only: five platform ladder cases that skipped even in the nightly shards, a package
  built from a stage's generated C, the Linux archive built and unpacked, and a disc staged by the
  built player (about 9 minutes). Two whole builds main has added since run with them: a game built
  twice in a data folder with a space, and one built beside a program folder that is read-only. Each
  took about six minutes on a busy twelve-thread Linux PC.

`routes` also runs `make CC=gcc audio-selftest`, the tests of every game's sound output
(`src/rt/audio_sdl3.c`: volume, pause and resume, dropped and missing sound, no device, the recording) on SDL's
dummy device, and `windows_runtime`'s `selftests` part runs the same target on Windows
([#5730](https://github.com/Jstar269/nakagawa-recomp/issues/5730)). Each step fails unless the selftest prints its
last line, `ALL AUDIO HOST TESTS PASSED`. It takes 13 seconds on a four-core Linux container and about 10 on a
Windows PC. `c_coverage` measures it too.

Until #3166 the job ran three parts. Over the 20 newest successful first-attempt full runs
(2026-11-25 20:44 to 2026-11-26 18:05 UTC), `translation` was the longest `native_tools` part (median
20.1 minutes, p90 25.8) and `player` took 16.1, so the GPU steps moved from `translation` to
`gpu` and the `gu-cube` smoke and the profile-zero route from `player` to `routes`. No step
moved in the workflow or changed anything but its part. Expected minutes per part, the step
medians plus the part's setup: `core` 12.9, `translation` 8.4, `gpu` 12.4, `player` 10.7,
`routes` 6.4. The `gpu` part now compiles `build/ge.o` itself, which the `translation` part's
HLE steps used to build first; that compile is not in the estimate. Over 12 successful full runs of this
layout (measured 2026-11-27 to 2026-11-28) the medians were `core` 15.1, `translation` 9.1,
`gpu` 12.9, `player` 12.3 and `routes` 7.0, so `core` is now the longest part.

The native core suite (`native-core-tests`: in `native_tools`' `core` part, in `windows_runtime`'s
`routes` group, and in the nightly and manual `c_coverage`, `linux_gcc16` and `linux_arm64` jobs) includes
the software GE's per-draw transformed-vertex cache. `ge-cpu-profile-validate-selftest`
renders indexed lists, fans and strips with the cache on and off (`SR_GE_VERTEX_CACHE_DISABLE`)
and requires identical colour and depth. Sixteen pairs draw the same mesh twice with one
transform input changed in between (vertex bytes, view, projection, bone and texgen matrices,
lights, material, vertex type, morph weights, viewport, texture scale, fog range): the second
draw must transform every vertex again and match the cache-off draw. Draws whose colour target
covers their own vertices must bypass the cache and leave identical bytes: a target in RAM, a
target in VRAM over VRAM vertices, and a VRAM target so wide (65535 pixels) that its last row
lands on plain-RAM vertices. `ge-vertex-cache-mutants` then compiles `src/rt/ge.c` five more
times with `SR_GE_VERTEX_CACHE_MUTANT` (1: no new epoch per draw, 2: no address check, 3: VRAM
vertices cached, 4: cached while rendering to RAM, 5: no check that a VRAM target's rows stay
below main RAM) in its own build subdirectory and runs the selftest against each; each must
fail with its own message, mutant 1 must also fail all sixteen state-change pairs with
differing pixels, and 3, 4 and 5 must fail by differing target bytes. The five mutant builds
and runs took 40 to 70 seconds on a 12-core Windows desktop under load (2026-11-11), once per
suite run.

The same selftest covers the window the GE reads a display list in VRAM through (#3288). A
list of 160 small skinned, lit, textured PRIMs in VRAM, with bone, world, material and vertex
type changes between them and CALLs into VRAM and RAM sub-lists, is run with the window on and
off (`SR_GE_LIST_WINDOW_DISABLE`), with no backend and with a backend stand-in that reports
pending bytes: colour, depth and GE state must be identical, and with the window on the list's
VRAM words must cost at most one check per eight words (`g_ge_list_vram_checks`; the per-word
load costs one per word). A second list reads words of a depth surface its own clear rewrote,
across a draw, past a window and by a JUMP back below one: each must read the new depth.
Further lists use a backend stand-in that keeps one list word pending until it reads it back.
Each runs, inside one window, a PRIM, VAP, BEZIER, SPLINE, BOUNDINGBOX, TRANSFERSTART or
LOADCLUT that leaves the word pending, and then reaches it. Two more have the word pending in
the window's last word and in the word just past it. Each must read the backend's word.
`ge-list-window-mutants` compiles `src/rt/ge.c` eleven more times with
`SR_GE_LIST_WINDOW_MUTANT` (1: window kept across a draw, 2: no lower bound, 3: only the first
word checked, 4: no check, 5: no window, the old per-word load, 6 to 9: window kept across
VAP, a patch, BOUNDINGBOX, or TRANSFERSTART and LOADCLUT, 10: the word past the window served,
11: one word less checked than served) and requires each to fail with its own message.

The same selftest draws antialiased lines (ANTIALIASENABLE, #3325) in through and transform mode
and requires the values the PSP measurement of PSP-GE-AALINE-001 published (PSP-3000, system
software 6.61): each pixel's coverage alpha, the texel a nearest and a bilinear texture give at the
pixel's coordinate moved one pixel across the line (on both sides of it and on it), on a 512- and a
256-texel-wide texture, the line drawn from either end, the texture function applied after the
coverage, and the game's state on a target textured from itself. It also holds every pixel of long
exact 45-degree lines to the on-the-line texel, and pins one unmeasured choice: flat shading keeps
the coverage alpha. It checks which pixels lines and line strips draw against the
diamond-exit rule fitted to the same measurements (#3340): a line that ends on a pixel's diamond
leaves that pixel out, zero-length and sub-pixel lines can draw nothing, and a pixel two strip
segments both leave is drawn twice. It also holds the 80 lines and strips of PSP-GE-EXACT-008 (#6057). A
40-pixel line that runs exactly between two pixels must be drawn, 1000 strips with their corners on halves
of a pixel must draw the pixels whose diamonds their segments leave, worked out a second way, and the pixel of a line shorter
than a tenth of a pixel must lie where the line is (#5935; `line-ties` of `gpu_coherence_selftest` holds
the Vulkan renderer to the same pixels). `ge-aa-line-mutants` compiles `src/rt/ge.c`
fifteen more times with `SR_GE_AA_LINE_MUTANT` (1: the enable ignored, 2: the vertex alpha kept,
3: the texel moved the other way, 4: a centre on the line moved +1, 5: bilinear forced, 6: the
pixel's centre sampled, 7: no size / 512 scale, 8: the texel moved along the line, 9: the coverage
applied after the texture function, 10: the distance to the line measured in float32 instead of on
the 1/16-pixel grid, 11: u scaled by the texture's height, 12: the side of a reversed line flipped,
13: the coverage applied before flat shading picks the alpha, 14: a segment that ends on a pixel's
diamond counted as leaving it before its end, 15: `(int) len` pixels stepped from the first vertex's)
and requires each to fail with its own message.

The same selftest lights one triangle per case to pin the T&L's black-specular skip (#1296): a
specular term whose light or material specular colour is zero in every channel is skipped
(`g_ge_specular_skips` counts them). `ge-specular-skip-mutants` compiles `src/rt/ge.c` five more
times with `SR_GE_SPECULAR_SKIP_MUTANT` (2, 4 and 5: the green, blue or red channel untested, 3:
the specular colour register tested where MATERIALUPDATE takes the vertex colour, 6: no term
skipped) and requires each to fail with its own message.

It also compares lit colours and shade-mapped texture coordinates with PSP recordings, cell by
cell. The `lighting` case of `gpu-coherence-selftest` repeats some of those cells in software and
on the Vulkan renderer.

### Ubuntu packages and mirror outages

Every `ci.yml` step that installs Ubuntu packages (the native parts' and `c_coverage`'s
dependencies, `libc6-dev-i386` for the quick checks' 32-bit format check, and the static analysis tools) runs one helper, the
workflow-level `NK_APT_INSTALL`. So does the candidate Linux build of `provenance-attestation.yml`, the
release's Linux bundle, from a byte-for-byte copy of the helper and its mirror list in that workflow
([#4590](https://github.com/Jstar269/nakagawa-recomp/issues/4590)); no other workflow installs Ubuntu
packages. It installs only the packages that are missing, so an
image that carries them needs no mirror. Otherwise it probes each mirror in
`NK_APT_MIRRORS` once for the release's `InRelease`, points the Ubuntu sources at the
mirrors that answered, in list order, and makes up to three attempts, moving the head mirror to
the end of the list after a failed one. Each attempt bounds only its network phases: 3 minutes
for the index update and 8 for downloading the packages (`apt-get install --download-only`).
The install that then unpacks and configures them from the local archive has no per-attempt
bound, because a kill while dpkg works leaves it interrupted and every later attempt would fail
on that whichever mirror it used: the step's or job's own limit ends a hung install, and attempts
2 and 3 first run `dpkg --configure -a` (audit 2026-11-17 F-e5b6b12f). apt reads only the Ubuntu source files: the helper gives apt a private configuration
(`APT_CONFIG`) whose source list and source folder hold copies of the image's source files that
name the mirror list, and leaves the others, such as the image's `packages.microsoft.com` source,
unread, saying so on standard error. The choice is by file: a file holding both an Ubuntu entry and
another source's entry is copied whole, so that source is still read (the hosted image keeps them in
separate files). On 2026-12-12 that host answered 403 to every attempt's index
update and failed the native job though every Ubuntu mirror answered; no package this project
installs comes from it. The system's own apt files are not changed for that. When no source names
the mirror list the step fails. The list starts with the Azure mirror and `archive.ubuntu.com` and goes on to
mirrors outside `ubuntu.com`: on 2026-11-11 the hosted runners reached none of Canonical's
hosts, and the image's own mirror list holds only those. apt checks every index against
the Ubuntu archive key whichever mirror serves it: the helper keeps each source's
`Signed-By`, and no workflow may switch the check off. When no mirror answers or every
attempt fails, the step fails; it is never skipped.

On a self-hosted `nk-wsl` runner ([below](#self-hosted-linux-runners)) the helper changes
nothing while the image carries every package. When one is missing, it edits the
runner's own apt configuration as it does on a hosted runner: it points the Ubuntu
sources at `/etc/apt/apt-mirrors.txt`, writes that list and
`/etc/apt/apt.conf.d/79-nk-apt-network`, and installs the package. Those changes last
until the runner is discarded: each pool runner is a container that takes one job, so they
never reach the pool's image or the next job, and every job repeats the fetch until the
image carries the package.

The four jobs with the native package list (`quick_c_compile`, `quick_player_ui`, `native_tools`
and `c_coverage`) restore the downloaded `.deb` files from the Actions cache, so a slow mirror
matters less. "Key the native apt packages" holds the list and hashes it into the key. Only a run
of `main` on `main` saves an entry (`save_compiler_cache`, the decision the
[Windows compiler cache](#cost-and-caching-rules) uses), in `native_tools`' `core` part: GitHub lets
every pull request read the entries of `main`, but no pull request read another's. It saves only on a
GitHub-hosted runner, as the nightly run's always is: the image of the
[self-hosted pool](#self-hosted-linux-runners) already has the packages, so a run there downloads few
or none and would save a smaller set. The save first
removes the archives of packages that are not installed at that version, and its key adds a hash of
the file names left, so an updated package makes a new entry and an unchanged set saves nothing.
`NativeCacheKeyTests` in `tools/test_public_ci_wiring.py` pins these rules and the SDL3 and SDL3_ttf keys.

`tools/test_public_ci_wiring.py` (`AptInstallHelperTests`) runs the helper against stubs. It
fails if a step of any workflow or action runs `apt-get` (or `apt install` or `apt update`) itself, if
a workflow's copy of the helper or the mirror list is not `ci.yml`'s byte for byte, if a failing source
outside Ubuntu fails the install, if the helper drops a source's `Signed-By`, or if
any workflow switches apt's signature check off: `--allow-unauthenticated`,
`--allow-insecure-repositories`, `--allow-downgrade-to-insecure-repositories`, `force-yes`
as a flag or setting, a `trusted` source option with any value, or an `AllowInsecure*`,
`AllowDowngradeToInsecure*` or `AllowUnauthenticated` setting.

### The pinned CMake

The hosted images ship different CMake releases, so the nine Linux jobs of `ci.yml` that run CMake
(`quick_c_compile`, `quick_python`, `quick_player_ui`, `python_tools`, `native_tools`, `lite_3ds`, `c_coverage`,
`android_build` and `static_analysis`) first install one exact release and put it first on `PATH`
([#5440](https://github.com/Jstar269/nakagawa-recomp/issues/5440)). The two Python jobs need it because
some of their tests configure and build with CMake, and the Android job because Gradle's `fetchNativeDeps`
runs the `cmake` on `PATH`. The two Python jobs install the wheel with their other locked tools. Elsewhere,
`NK_CMAKE_INSTALL` installs it separately. Both routes use pip's hash checks and the version in
`tools/requirements-lock.txt`. The helper checks the binary's version before adding its directory to `PATH`.

The workflow reads the version from the lock. Dependabot updates it and the hashes in its monthly pull
request. In the same pull request, update the PyPI artifact list (`assets/pypi_tool_metadata_*.json`),
the licence record (`assets/third_party_components.json`) and the expected release URL, version and artifact
counts in `tools/test_sbom.py` and `tools/test_sbom_fail_closed.py`. The SDL3 and SDL3_ttf cache keys
include the CMake version, so an update rebuilds both once.

The pin does not cover the Windows jobs, the other workflows or the Android native build, which uses the
Android SDK's CMake.

### Android launcher build

The `android_build` job (#360) runs whenever the native gates do (`run_native`), beside
them, and `CI required` reads its result (`ANDROID_RESULT`). On `ubuntu-26.04` it installs
the SDK platform, build-tools, NDK and CMake versions that `android/app/build.gradle.kts`
names and provisions Eclipse Temurin 27.0.1.1+4 with the pinned setup-java action.
The job selects that JDK for the APK build and keeps the runner's default Java for
the SDK tools. It downloads the Gradle distribution named in
`android/gradle/wrapper/gradle-wrapper.properties` and checks it against that file's
`distributionSha256Sum`, then builds the launcher-only debug APK for arm64-v8a
(`gradle -p android assembleDebug -Pnk.abis=arm64-v8a`) and checks that it carries
`libmain.so`, `libSDL3.so` and `libSDL3_ttf.so` for that ABI and no other ABI. The build also
generates the project's replacement PSP fonts with `make project-fonts` and the runner's
`python3` (`generateProjectFonts`, #4012), and fails when one of the 18 fonts, its licence text
or its manifest is missing. The build runs
through the step's `NK_GRADLE_RETRY` helper: when a failed attempt's output names a dependency
download or resolution error from a repository (`Could not find` or `Could not resolve` a
`group:artifact:version`, `Could not GET`, `Could not parse POM`, a read or connect timeout, a
plugin not found), it runs the build again, three attempts in all, 30 and then 60 seconds apart,
each retry with an empty Gradle user home. Any other failure ends the step at once, and every
retry leaves a warning in the run summary (`GradleRetryHelperTests` in
`tools/test_public_ci_wiring.py`).

The plugins and libraries are trusted only as far as the SHA-256 sums committed in
`android/gradle/verification-metadata.xml` (#3545). Gradle wrote that file with
`--write-verification-metadata sha256` from the pinned build; it lists every artifact the build
resolves, its POM and module files included (`verify-metadata` is on), with no
`trusted-artifacts` rule. The job builds with `--dependency-verification strict`, and the step
first checks that the file is there, since without it Gradle checks nothing. An artifact whose
sum is missing or differs fails the build, whether it was downloaded or restored, and the helper
does not retry that failure, which names no repository error. CI never writes the file. Because of that check, the job keeps Gradle's dependency store between runs (the
downloaded plugins and libraries, `caches/modules-2`, never a build output):

- Every run restores the store into the first attempt's Gradle user home. The key names the
  runner's OS and architecture and the hashes of the verification metadata, the wrapper
  properties, `android/gradle.properties` and every Gradle build script. A run that cannot
  save may fall back to the newest entry of the same OS and architecture, and then downloads
  only what that entry lacks.
- Only a run of `main` on `main` saves it (`save_compiler_cache`, the decision the
  [Windows compiler cache](#cost-and-caching-rules) uses), when its exact key was not the one
  restored and the build succeeded on its first attempt: a retry runs in an empty Gradle user
  home, and the restored one then holds the failed attempt's state. A saving run restores only
  its exact key, so the store it saves holds what its own build used and nothing older. Gradle's
  lock files and `gc.properties` are left out, as Gradle asks of a copied dependency cache.
- Pull requests and merge groups restore it and never write it.

A change to the Android dependencies (the Android Gradle plugin, a library, the Gradle version)
regenerates the file in the same pull request
([`ANDROID_DEVELOPMENT.md`](ANDROID_DEVELOPMENT.md#dependency-verification)), and the new key
starts a new entry. `AndroidGradleDependencyStoreTests` in `tools/test_public_ci_wiring.py` pins the
strict mode, the key, the save rule and the file's form. No title is
bundled and this job runs nothing of the app: the nightly [emulator smoke](#android-emulator-smoke) does. The APK is kept for 14 days as the
artifact `nakagawa-android-arm64-debug`, for installing on a device
([Test on a device](ANDROID_DEVELOPMENT.md#test-on-a-device)). The repository keeps no Gradle wrapper
jar or scripts, as it keeps no other generated executable (#1100).
`tools/test_public_ci_wiring.py` (`AndroidBuildWiringTests`) fails when the job's versions,
the Gradle files and `ANDROID_DEVELOPMENT.md` disagree.

The job then runs `tools/test_android_build.py`, `tools/test_android_toolchain.py` and three tests that
compile with the NDK's Clang ([#5498](https://github.com/Jstar269/nakagawa-recomp/issues/5498)). The two
modules compile the app's own Java with a JDK and check its decisions, such as which variables and files a title
start takes. The self-hosted pool has no JDK, so on a landing batch the Python shards skip them, and two pull
requests that did not fit together landed green. A test that skips here for want of a JDK, `zipalign` or the
compiler fails the step ([Tests that may skip](#tests-that-may-skip)). It took 24 seconds on a four-core Linux
container; no hosted run has measured it yet. `contrib-check` and the quick run select the two modules for a
change under `android/`.

The same job then compiles a real generated-C title for `aarch64-linux-android` (#3444, stage 1).
It installs PSPDEV with the same step and lock as `native_tools`, builds the two source-owned
showcase PRXs (`showcase.py build-prx`), and builds their packages with
`showcase.py build --target android --prebuilt-prx-dir`, using the pinned NDK's
`aarch64-linux-android29-clang` (the API level a title library links for, `ANDROID_TITLE_API` in
`tools/nk_cli.py`, which is no higher than the app's `minSdk`), the `libSDL3.so` from the APK it just built,
and the SDL3 headers Gradle fetched. `python -m unittest tools.test_android_build.AndroidShowcaseBuildTests`
then checks each package: its `lib<game>.so` is an AArch64 shared object with a `PT_LOAD`
segment and one `PT_DYNAMIC` segment at its `.dynamic` section, exports
`nk_android_title_main`, needs nothing outside `libSDL3`, `libvulkan`, `libm`, `liblog`,
`libandroid`, `libc` and `libdl`, and finds every strong undefined dynamic symbol in `libSDL3.so` or
in the NDK's API 29 stub of a library it needs; its `completion-manifest.json` lists the library and
its image with their digests. Of the weak undefined symbols, only `memfd_create` may stay
unresolved: the loader binds it to zero, and the NDK's own `libclang_rt.builtins` only tests its
address, to tell an API 29 device from API 30. Any other unresolved weak symbol fails the check. The step sets `NK_ANDROID_SHOWCASE_REQUIRED=1`, so a missing build fails instead of
skipping. The packages are not kept and nothing runs them: this is compile and link evidence for
two synthetic fixtures, not a device result.

Two more checks then run on the APK the job built, each with `NK_ANDROID_EXPORT_REQUIRED=1`, which
turns a missing input into a failure instead of a `NOT_RUN` skip, and each step passes only on
unittest's bare `OK`. `AndroidApkLicenceTextTests` compares every licence text in the APK, byte for
byte, with the project's root documents and with the SDL3_ttf texts of the pinned checkout Gradle
fetched (`NK_ANDROID_DEPS_DIR`, [#4644](https://github.com/Jstar269/nakagawa-recomp/issues/4644)).
It also requires the OFL text beside each font the APK carries: the project fonts, by the list in
`build.gradle.kts`, and the UI fonts ([#4645](https://github.com/Jstar269/nakagawa-recomp/issues/4645)).
`AndroidPackageExportRouteTests` runs Build for Android's export route end to end
(`tools/nk_cli.py build-package --target android`,
[#4977](https://github.com/Jstar269/nakagawa-recomp/issues/4977)): a source-owned title built with
the pinned NDK against the APK's `libSDL3.so` and written to the folder the phone imports, then
exported again for a copy of the APK whose `libSDL3.so` differs, which must relink. The step names
the pinned NDK in `ANDROID_NDK_HOME`, because the runner image's own value names another version
and the build looks there first. Neither check runs anything on a device. On the nightly schedule and
a manual run the step also leaves its game and export (`NK_ANDROID_SMOKE_DIR`) for the
[emulator smoke](#android-emulator-smoke), as an artifact kept for one day.

The full-tree pre-commit run retains the publication audit and the Betterleaks
current-tree scan. The commit-stage hook runs Betterleaks v2 in filesystem mode
over the files pre-commit supplies, either all tracked files in CI or the staged
files during a commit. Hygiene then runs a Git history scan scoped by
`--revision` to the PR range or to history reachable from HEAD. Its
`--include=merges` flag covers secrets added during conflict resolution and removed
later. A synthetic canary tests both revision scopes. Both scans explicitly load
`.betterleaks.toml`, redact findings, disable provider validation and analysis, and
report a finding even on a line with an inline allow marker (`--no-allow-signatures`).
In v2, `-v` enables provider validation. Betterleaks does not scan the file it loads,
and that file's filters decide what both scans report, so `.betterleaks.toml` is a
CI-protected path (`CI_CHANGE_UNAPPROVED` below).

An exception counts on a pull request only when its base commit has it too
([#5382](https://github.com/Jstar269/nakagawa-recomp/issues/5382)). The history scan reads the pull
request's commits twice, once with its own `.betterleaks.toml` and once with the base commit's copy
(`git show "$BASE_SHA:.betterleaks.toml"`), and both scans must be clean. So an exception that the
pull request adds does not excuse its commits, and one that it removes does not either. The second
scan also reads the pull request's `.betterleaks.toml` itself, which the first one skips.
A value that needs an exception takes two pull requests: the exception lands first, then the value.
A push to `main`, the schedule, a manual run and a merge group have no base commit in this step and
read the checkout's file alone. So does the hook, on a contributor's machine and in Hygiene's
all-files run: it can pass a value that the history scan then refuses. The canary checks both halves
with the pinned binary: an exception on the base takes effect, one added by the head does not.

The history scan raises the blob limit to GitHub's 100 MiB file limit (`--git-max-blob-mib=100`)
and fails when Betterleaks logs that it skipped content over a limit, which it otherwise does with
exit 0. The canary makes the pinned binary print that warning, so an upgrade that rewords
it fails Hygiene. Every check that needs the binary is in the canary, a CI-protected file:
no Python test job builds the hook, and Hygiene runs no test module, which a pull request
could change without a CI-change approval. Hygiene also runs the core purity gate,
[`tools/purity_gate.py`](../tools/purity_gate.py): a hexadecimal literal in PSP user RAM
(`0x08800000`-`0x09ffffff`, or in C code its uncached and kernel segment mirrors) in
`src/rt/` code fails it, outside title-config files, native
self-tests, registered NIDs and the reviewed allowlist in that file (one entry per literal,
with its reason). A fix for one game goes in its title config, not the core. Markdown linting is separate from the native and Windows jobs. Those jobs remain
synthetic/public-input gates; no private game input is put in Actions.

The shared pre-commit hooks include `mypy-tools`, which requires mypy 2.5.0 and checks the clean
issue #1391 scope. Hygiene skips that local hook because the `python_tools` job installs
the same version from a hash-locked requirements file, runs the clean-scope check, then runs the
full `tools/` per-module ratchet, in its first shard only (the baseline reads the whole tree). This keeps the developer hook and hosted checks on one pin
without repeating the full scan in two jobs.

The Windows job also runs `mingw32-make production-smoke` in the existing MSYS2 UCRT64/GCC,
SDL3, and Vulkan environment. That target generates its PSP-shaped input from committed source,
uses the ordinary loader/import/analyzer/codegen pipeline, links the complete public-safe
production runtime and real driver, and then reaches a registered HLE NID through the scheduler.
Its pass condition is a relocation-dependent guest-memory sentinel checked by the production
driver. The link map and runtime markers make reduced `gate_stub` substitution or omitted critical
objects fail closed. This is a production-composition integration test, not PSP-hardware or private
title acceptance evidence.

The Windows job also runs `production-smoke-gap`: the same fixture with its helper omitted from
native emission at build time, proving region A reaches the omitted guest address through the
ordinary production `dispatch()` seam. Analyzer-owned executable-span registration permits only
those guest bytes to enter the fail-closed interpreter; the gate then requires a registered AOT
region-B handoff, real HLE call, and final `0x00001235` production-driver assertion.

The Windows job also runs a headless staging smoke after it links the player (#308). Because the
runner has no PSPDEV, `python tests/fixtures/showcase/showcase.py stage-iso` wraps the source-owned
display guest in the showcase's synthetic TEST00007 identity. The built `nakagawa_player.exe
--stage-only` must then report `STAGING_RESULT status=PASS` within 60 seconds. LOCALAPPDATA,
APPDATA and USERPROFILE point under the runner temporary directory. The Linux `native_tools` job
stages the PSPDEV-built scene instead. Neither run is PSP-hardware or consumer-ISO evidence.

When `tools/ci_paths.py` routes the native jobs, both hosts run `psmf-media-selftest`, the
source-authored PSMF/H.264 fixture behind the `sr_h264` decoder seam (#283), each on its own
backend. The Windows job runs it in its `selftests` part on Media Foundation
(`src/rt/h264_mf.c`), then requires `psmf-media-selftest-csc-mutant` to be killed. The Linux
`native_tools` job runs it on the vendored FFmpeg subset (`H264_FFMPEG=1`). The same Windows part
runs it a second time with `H264_FFMPEG=1` in its own build directory, so the subset's `_WIN32`
branches, which the Linux job never compiles, build and decode the fixture there too. When no
decoder instance can be created, the selftest reports `SKIP` for its decode checks and then fails its
own no-`SKIP` check, in a Media Foundation and an FFmpeg build alike; both Windows steps also fail on any
`SKIP` line. Neither run is private media acceptance or
PSP-hardware evidence.

The Windows job also runs `cosim-selftest` and `cosim-mutants`. The first executes the same
source-owned guest bytes twice — once as generated native code, once through the production
interpreter floor — and reports the first difference in the canonical instruction trace, the
ordered guest writes, the guest memory window, or the architectural state vector. The second
rebuilds that comparator against deliberately mutated copies of the interpreter and requires each
defect class to fail the gate; a mutant that only breaks the build is rejected as `INVALID`, not
counted as a kill. Both are source-owned and need no game input. See
[`tests/fixtures/cosim/README.md`](../tests/fixtures/cosim/README.md) for the comparison contract and the
limits of the evidence.

Both hosts run `snapshot-selftest` (#1842): the Windows job in its `cosim` part and the Linux
`native_tools` job in its `translation` part. It builds `src/rt/snapshot_runner.c` against a
source-owned synthetic module (`tests/fixtures/snapshot/`), runs each case's translated function and
the reference interpreter in `src/ref` from the same snapshot, and requires the exact verdict
for every case, a named refusal for every malformed snapshot file, and `MISMATCH r11` from a
runner built with one immediate changed in the generated C. The verdicts are described in
[`docs/DEBUGGING.md`](DEBUGGING.md#snapshot-execution).

Both hosts run `verify-selftest` (#1843) in the same two jobs and parts. It builds the verify
harness (`src/rt/verify_harness.c`, `src/rt/verify.c`, `-DSR_VERIFY`) against a source-owned
synthetic module (`tests/fixtures/verify/`), drives the samplers, the rate budget, the range filter
and the skip classes, and requires a report with the expected counts for each. It then builds a
harness and a snapshot runner whose generated C has one changed immediate and requires the
`MISMATCH`, a capture, and the same first difference from the replay. It also requires that
`make VERIFY=1` keeps the generated-code compile flags, that every runtime `_Exit` and `_exit` writes the
verify report first, and that the default `recomp.c` and `hle.c`, the two hooked units, carry
no verify hook once preprocessed. See
[`docs/DEBUGGING.md`](DEBUGGING.md#sampled-in-play-checking).

Both hosts run `hle-thread-selftest`, the executable production-HLE suite that links
the runtime HLE sources (`src/rt/hle.c` and its subsystem files, #306, #307): the Windows job in its
`selftests` part, and the Linux `native_tools` job after the pinned SDL3 install, because the suite
links SDL3 for the scheduler's host clock. Each host runs its own arms of the file, directory and
host-data seams (`hle_host.c`, `hle_io.c`, `hle_data.c`). A few checks exist on
Windows only, because what they check is Win32: the `FindFirstFileW` error classifier, the
`CreateProcessW` command-line quoting of the exit-game respawn, and the `mklink` junction (Linux
plants a symbolic link in its place).
The Linux job also runs `hle-title-selftest`, the same harness built under the generic and both
fixture title configurations.

Hosted Linux jobs use Ubuntu 26.04, with an Ubuntu 24.04 cohort for the translation gate and
its companion checks. The `native_tools` translation gate installs `gcc-mipsel-linux-gnu`, which is
absent from the Ubuntu 26.04 package archive
([Ubuntu 24.04 package](https://packages.ubuntu.com/noble/gcc-mipsel-linux-gnu)).
`quick_c_compile`, `quick_player_ui` and `c_coverage` share its setup, apt archives and SDL caches.
`quick_checks` uses the same compiler for its 32-bit format check as the full gate. The Linux
release and nightly packages build and start on Ubuntu 22.04. Both jobs check every staged ELF
against the [glibc 2.35 and compiler library limits](LINUX_DEVELOPMENT.md#building-for-glibc-235-5866). The `native_tools` job builds
SDL3 from its pinned 3.4.22 release commit with X11, Vulkan, offscreen, desktop OpenGL and OpenGL ES enabled,
and SDL3_ttf 3.2.2 from upstream commit
`a1ce3670aec736ecbf0936c43f2f0cc53aa61e5b`, with vendored FreeType and HarfBuzz enabled.
The SDL3 and SDL3_ttf staged installs are cached under keys naming their pinned source versions
and commits, the SDL3 pin where applicable, the gcc and cmake versions, and a hash of the whole build
recipe, so an edit elsewhere in the workflow keeps them. Each key step writes the recipe as a script
and hashes it, and the build step only runs that script. The SDL3 hash also covers the names of the
Ubuntu packages the job asks for, not their versions: raise the `v2` in its key to rebuild for a newer
`-dev` package. The SDL3_ttf hash covers the whole SDL3 key, so it changes with it. A cache hit skips the build while the pkg-config and runtime feature checks still run. The
SDL3_ttf build asserts that CMake selected vendored FreeType and HarfBuzz; a runtime probe prints
their versions and fails if either backend is unavailable. The job installs Mesa's Vulkan drivers, Vulkan tools,
the Khronos validation layer, Xvfb, and the X11/XTest development libraries needed by the pinned
SDL3 build. It also installs the EGL, OpenGL and OpenGL ES development packages and the Mesa EGL
and DRI runtimes. `vulkaninfo --summary` selects the lavapipe ICD and must list llvmpipe. The
`gpu-capture-selftest` runs through Xvfb with SDL's X11 driver and the validation layer. Its
terminal present-fault cases each get a fresh process, because the renderer must not reuse a
device after a terminal failure; an exit 77 skip fails the gate. A separate step runs
`gpu-coherence-selftest` the same way on lavapipe: the Vulkan backend's render-target coherence,
texture cache, per-draw state template, filtering and blend cases against the software GE. A plain
run's exit 77 also fails it, and so does a `dst-read mutant N: SKIP` line in its log (audit
2026-11-17 F-1cbdad44). The recipe passes two kinds of SKIP with the step still green: the
gpu-timestamps legs (its own and the twin's) and `ge-first-bad-draw-selftest` (`GE_FBD_SKIP_STATUS=0`).
Nineteen of its legs (`--validation`: rtt-vram-view, fb-address-switch, rtt-below-rows, rtt-depth-alias at scales 1
and 4, snapshot rtt-palette, the 4x snapshot points leg, depth-small-access at 4x with the native twin, submit-batch at
scale 1 and with the native twin at 4x (#3559), live-scale twice, live-scale-owed, the dst-read, logic-op and write-mask
cells on the snapshot path with the native twin, target-image-fail for #3783, tex-evict-draw and tex-evict-submit-fail) run under the
validation layer with synchronization validation, and an error the layer reports fails the leg (#3479). They would print a SKIP line without the layer, but the capture selftest's step before
this one fails without it. The submit-batch leg with the native twin fails unless the case records twin ops, and on a
device that refuses the twin it prints a SKIP line and checks nothing, so it never passes as an authentic-only run.
That SKIP line fails the hosted step, as a dst-read mutant's does, and so does a log without the leg's own
`PASS submit-batch twin=on twin_ops=<n> scale=4` line, which the selftest prints only after the twin recorded ops:
lavapipe provides the twin ([#3993](https://github.com/Jstar269/nakagawa-recomp/issues/3993)).
Two more legs run the dst-read cells under the layer on the interlock path, plain and with the native twin (#6076).
The Vulkan SDK's layer reports `WRITE_AFTER_WRITE` there between two draws of one render pass, which the fragment
shader interlock orders; the selftest knows that one message, and any other fails the leg
([how](DEBUGGING.md#quick-recipes)). Layer 1.3.275, which hosted CI installs, does not report it.
The interlock dst-read, stencil-once and stencil-order cells would SKIP on a device that refuses the interlock, but the
hosted lavapipe check before this step requires `VK_EXT_fragment_shader_interlock` and fails without it. Its scaled-upload case then runs alone at render scales 2 and 4, where
every device pixel of an uploaded target must hold its guest pixel, and so does its mip-lod case,
where the shader's per-fragment mip level must not change with the render scale, and so does its
mip-span case, where a triangle's level must be the software renderer's one value for each 4-pixel
span of a row (at 1x it also draws random meshes), and so does its mip-sheet case, where a texture whose
mip levels don't halve must show the software renderer's levels, and so does its
readback-rows case, where guest memory must get the top-left device pixel of each cell while the
rows it does not keep stay out of the staging buffer, then once more on the `SR_GPU_READBACK_FULL`
reference path, and so does its sprite-scaled case (also at scale 3), where a nearest 1:1
sprite must show the PSP's texel in every device pixel and every other sprite must sample at
each device pixel's own position, and so does its uv-edge-clamp case (also at scale 3), where the
device pixels outside a screen-aligned strip's or sprite's first and last pixel centres must show
that edge pixel's 1x sample, with linear and nearest filtering and with repeat and clamp wrapping,
while a sheared strip stays unclamped. Its smooth-lines case runs alone with the Ace part `lines=smooth`
at scales 1, 2 and 4: a fan of lines in all directions must cover exactly the device pixels of their rectangles,
and no device pixel of a chain may be drawn twice; at scale 1, and at 4 without the key, the lines stay squares.
The dst-read cells (#2109: order, mask, alpha, mixed, depth, ctest, zrange, sfail, feedback, ztest and pins) run alone at render scales 1 and 4,
once forced to the snapshot destination-read path and once to the interlock path (`--dst-read`). On the
interlock path, overlapping shader-blend primitives must equal the software GE in colour with no snapshot copy,
and the depth-tested pair of `dst-read-ztest` must equal it in depth too. `dst-read-depth`, `dst-read-ctest`,
`dst-read-zrange` and `dst-read-sfail` write depth under a kill the early depth test cannot undo (the alpha test,
the color test, a narrow transform-mode depth range, a stencil-fail KEEP): on the interlock path their op must take
the interlock with depth tested and written in the shader and equal the software GE in colour and depth, an
overlapping pair, a primitive behind another in the same batch, a blended primitive under another depth test with
depth writes off, and an opaque sprite behind the rejected one included; on the snapshot path their depth must equal it, and `dst-read-sfail` its colour too (a stencil
batch that blends splits where its primitives overlap, a snapshot copy each). The cells run once more on the
interlock path with `--depth 32` (#2051): there those four keep the snapshot path, with no depth run in the
shader, because the shader's depth copy is 16-bit. `dst-read-feedback`, a stencil state that textures from
its own target, must keep the snapshot path on both paths: the destination copy is the texture its second sprite
samples. On
the snapshot path, the known difference must stay inside each overlap, and the device must hold no interlock
state. `stencil-once` runs alone too, at scales 1 and 4 on the snapshot path and at scale 1 on the interlock
path: a write-once stencil state (the first fragment to pass at a pixel stores a stencil that rejects the later
ones) must draw overlapping primitives in one batch with no split and equal the software GE bit for bit, over a
triangle mesh, a 7200-state matrix in each framebuffer format and four depth legs. `stencil-order` (#3244) runs
alone at scales 1 and 4 on both paths and with `--depth 32` on the interlock path: stencil states that read their
own writes and are not write-once, as many overlapping sprites (and, at scale 1, a triangle mesh) over a background
that holds every stencil value, must equal the software GE bit for bit in colour and depth. On the interlock path,
which orders the fragments at each pixel, each state's primitives must share one batch with no split; on the
snapshot path, and for the shader-depth state with `--depth 32`, they must split. A list that also holds a state
that textures from its own target must record the others in interlock ops apart from it. `logic-op` (#3285) runs
alone at scales 1 and 4 on both paths and with the native twin on both: the sixteen logic operations, plain,
blended, dithered with a channel masked and blended under a stencil test, as two overlapping sprites per state in
each framebuffer format, four clear-mode cells with XOR on, and the sixteen operations in 192 depth-tested
stencil states that take more than one batch, must equal the software GE bit for bit with no
`logic_op` fallback; their primitives must split where they meet on the snapshot path and share an ordered batch
on the interlock path. `write-mask` (#3294) runs alone at scales 1 and 4 on both paths, with `--depth 32` and with
the native twin on both: write masks that keep some bits of a channel, plain, blended, dithered, under a logic
operation, under stencil states and in clear mode, and with every texture function, must equal the software GE bit for bit in each framebuffer
format with no software fallback. `tnl-parity` runs alone on both paths, because a GPU T&L primitive whose
stencil state reads its own writes is taken only where the interlock orders its triangles (#3297); lavapipe has no
GPU T&L stage, so there the leg checks that decision on states it builds, not drawn pixels. `stencil-own-texture` (#3282) runs
alone on the snapshot path and at scale 4 with the native twin: depth-tested stencil states of more than one batch
that texture, under the alpha test, from a part of their own framebuffer that the scissor leaves out must equal
the software GE bit for bit with no software fallback. The dst-read cells then run
with the host twin (#2050) on, native and full colour, on both paths at scales 1 and 4, `stencil-once` with
the native twin on the interlock path, and `stencil-order` with it on the interlock path at scales 1 and 4 and on
the snapshot path at 4: the image and the path taken must be those of the twin-off run, a native
twin must equal its image, and a full-colour twin of the overlapping pair must hold the blends at 8 bits per
channel, in drawing order on the interlock path. A device that refuses the
interlock prints one SKIP line for each interlock leg, and the recipe's last line names every leg that printed a
SKIP line (a leg that refuses the interlock, supersampling or the twin exits 0 without running its path), or says
that every leg ran. The lavapipe step first requires
`VK_EXT_fragment_shader_interlock` in the `vulkaninfo` output and fails without it, so the hosted interlock legs
and mutants always run their path. The
whole suite runs twice more with the discard-free pipelines on (#2578, `--kill-variants 1`) and pipelines made ahead
(`--prewarm 1`: the first run writes the key list, the second starts from it), `pipeline-prewarm-cold`, `-warm` and
`-reject` check that list and its worker alone, `pipeline-prewarm-exit` ends its process by `exit()` while the worker
makes a pipeline and must join it first, and `kill-variants`, each
PSP test drawn on both sides of its border, on the snapshot path, again under the validation layer. `startup-check`
then holds the start-up check's six pictures to `ge.c` and to the device on both destination-read paths, and
`--startup-check fail` pretends a wrong picture: the renderer must not start and the software renderer draws. The
pipeline cache (#2149) runs next, as three processes over one empty data root: cold, warm and reject.
target-image-fail (#3783) then runs once more, under the validation layer (`--validation`): the case finds a Vulkan
object left in a slot, but only the layer's count of objects left at device destroy finds an image a failed
allocation did not free. The legs over a pipeline cache or a list of keys draw with one pipeline for each PSP state
(`--dynamic-state 0`, #4076), except for `pipeline-clear-prewarm-cold`, `-warm` and `special-cache`; the others take the pipelines that all states share where the driver has them on, and
`pipe-shared` draws every blend state both ways and compares the frames, then draws that each change one state and must
be `ge.c`'s. A software driver compiles the shader again for every state it draws, so there the case takes one or two
states of each kind. It and `kill-variants` run at 2x as well. `ge.c` draws at 1x, so there the measure is the device's own picture, with a
pipeline for each state or with the switch off. Without `--special` the legs draw with the general pipelines. With `--special 2`, every state gets a pipeline
made for it at its first draw: one whole suite runs so, and single cases above 1x, with `depth=32`, with the host twin and with the
discard-free pipelines. `special-mixed`
draws batches that mix kinds of primitives, checks what their keys name, and plants fifteen faults: fourteen must show in a
picture, one of them only where the interlock is, and one in the key. `special-worker` holds the worker that makes these pipelines beside a
game, also under the validation layer, and
`special-exit` ends its process by `exit()` while it works. `special-first` draws states that no pipeline draws yet, and holds which one the
game waits for. `general-dear` and `general-dear-warm` hold how two starts of the renderer find out what another general pipeline costs their
driver, and that the second one takes what the first left in the cache. `special-cache` holds the
file of a title's own pipelines. Seven mutant targets follow, and each broken variant must fail its case with its own message:
`gpu-coherence-selftest-snapbar-mutants` breaks the destination-snapshot copy's barriers three ways
(`SR_GPU_SNAPBAR_MUTANT`, the submit-batch case), `gpu-coherence-pcache-mutant` makes pipelines bypass the
pipeline cache (pipeline-cache-cold), and `gpu-dst-read-mutants` breaks the destination-read paths sixteen ways
(`SR_GPU_DSTREAD_MUTANT`; mutants 1 to 3 and 5 to 17 run on the interlock path and are a SKIP on a device without it,
which fails the hosted step, whose lavapipe device has it; 8 and 9 break the host twin's use of the interlock, 10 runs mutant 9 with the
full-colour twin, 3 sends all four kills back to the early depth test and 6, 11 and 12 one each, 13 makes the shader's depth
test always pass, 14 skips the copy of the shader's depth back to the depth image, and 15 keeps such an op on the
snapshot path as before the shader owned depth, 16 copies the twin's shader depth back into the image's, and 17
writes depth for a batch whose depth writes are off),
`gpu-stencil-once-mutants` breaks the write-once stencil batch three ways (`SR_GPU_STENCIL_ONCE_MUTANT`: no
reordering, every state called write-once, no depth condition), `gpu-logic-op-mutants` breaks the GPU logic
operation (#3285) eight ways (`SR_GPU_LOGIC_MUTANT`: no split where a logic-op batch's primitives meet, the
fixed-function blend kept for a blended logic-op state, the wrong operation handed to the shader, the operation run
in clear mode, a logic-op state left out of the destination reads, the logic op left out of the colour batch of a
stencil-pass set and of a depth-blind pair, and the logic op left out of the built-state template's key), and `gpu-line-mutants` breaks the
line path fifteen ways (`SR_GPU_LINE_MUTANT`, the lines and fallback-reasons cases: the endpoint rule, the texel coordinate's place along the
line, depth along the line, the major-axis choice, the footprint's filter pick, the texel-centre placement, the
batch placement of lines that read the destination on the snapshot route, the rule that keeps a line whose
texture overlaps its own framebuffer on ge.c, that rule's framebuffer size and its overlap test, the integer
texel path, the footprint's threshold at exactly one texel per pixel, an antialiased line's coverage alpha and
its texel point, and clear-mode lines sent back to `ge.c`). `gpu-special-mutants` breaks the key of the pipelines made for one state
in five more ways (`--special-fault`: a bound render target, a highlight, an edge clamp or the render scale left out, and the host twin's
pass taking the authentic image's state), and makes these pipelines without the title's cache (`special-cache`).
A mutant target that gets exit 77 (no Vulkan device) prints a SKIP line and fails with status 77, so a
host without a device never counts a mutant killed; only an interlock leg on a device without the
interlock is a SKIP that passes the target, and the hosted step fails on a dst-read mutant's.
A further step runs `gpu-ace-selftest` (Ace Mode's texture filtering: through-mode draws keep the PSP's
sample points, a transformed linear draw gets the anisotropic sampler, and a slanted surface comes out
smoother with it; lavapipe shows that only at 2x, so the run at 1x names it as skipped) and `gpu-mips-selftest` (host-built
mip chains at render scales 4, 2 and 1, with 16x filtering and with mips off), then the mutants that must
fail for their own reason: `gpu-mips-mutant`'s five, `tex-scale-gate-mutant` (texture scaling without its
Ace gate) and `gpu-coherence-selftest-movie-mutant`'s three movie cells. A `SKIP` line in its log fails the
step.
`fsr3-pass-selftest` runs FSR 3's eight compute passes on
lavapipe, headless, under the validation layer with synchronisation validation of shader accesses,
and an exit 77 skip fails it, including one for synchronisation validation that is not active.
`fsr3-fg-pass-selftest` runs frame generation's device refusal (G-R) there: lavapipe's subgroups
are too small for optical flow, so the pass must refuse it with one reason and no Vulkan call; the
frame cells need a GPU the pass accepts and run locally (`make fsr3-fg-pass-selftest`,
`make fsr3-fg-pass-mutants`). A further step downloads the DirectXShaderCompiler release that `tools/shader_embed.py` pins, checks its SHA-256 before use, and
recompiles every FSR 3 pass from the imported HLSL: any byte that differs from the embedded SPIR-V,
or a compiler that is not the pinned one, fails it. `ge-first-bad-draw-selftest`, the last sub-make of the
`gpu-coherence-selftest` recipe (so it runs inside the coherence step, before the steps above), runs
`ge_replay --first-bad-draw` on a generated capture: the unchanged backend must report
`NO_DIFFERENCE`, and two executed mutants that change one draw's Vulkan blend or depth state
(`SR_GE_FBD_MUTANT`) must each be named as that draw, in linear and bisect mode. A second generated
capture holds one PRIM of two overlapping translucent sprites on a 16-bit target, and the tool must
find exactly its overlap as the first bad draw on the snapshot destination-read path (the known
shader-blend batch-order difference, #2109), and report `NO_DIFFERENCE` on the interlock path. On a
device that refuses the interlock, the interlock leg is a `SKIP`. Four more generated captures check that the
tool fails closed: a scissor past 512 columns (the comparison covers columns through 511,
including writes into later rows on a narrow stride), 33 targets or a stride of
1088 are `INCOMPLETE`, and a capture with no draw is `NO_DRAWS`. The same step then runs
`vram-view-identity-selftest` (#314): the sources and decode the pause menu's VRAM viewer runs,
called at a paused VBLANK with the arguments `gui.c` passes, must name the expected surfaces and
leave later presented frames, guest memory and the GE state as a run without them does, and a
mutant viewer that stores one byte must fail. The job also runs
`make CC=gcc player-ui-tests` with SDL's dummy video and software render drivers, configures and
builds the CMake player with `BUILD_PLAYER=ON`, runs CTest, and requires the `nakagawa_player
--help` usage marker. It downloads the PSPDEV archive identified by
[`pspdev.lock.json`](../assets/upstream/pspdev.lock.json), checking its
SHA-256 before use. The job runs `make CC=gcc showcase-linux` to build and boot the two
source-owned showcase packages with dummy SDL video and audio drivers. The target also builds the
player with Make, and the smoke starts Breakout three times from it to check that a save loads after a
restart (#5737; [`SHOWCASE.md`](SHOWCASE.md#smoke-evidence-and-limits)). A failed smoke uploads its
`runtime.log` files and frame captures as the `showcase-smoke-linux-attempt-<n>` artifact. After a
passing smoke, the job passes the generated
TEST00007 ISO to the CMake-built player's bounded `--stage-only` route and requires
`STAGING_RESULT status=PASS`. This is build, test, and headless staging evidence for the named
synthetic fixtures. Separately, the job runs `make CC=gcc player-ui-regressions`: scripted native
player UI event and recovery flows, which are UI evidence rather than staging evidence. The test
harness (`tests/native/test_player_ui.py`) forces SDL's dummy video and software render drivers for
every player it spawns, so the gate is headless without any step environment. The target runs the
suite as four parallel shards (`PLAYER_UI_SHARDS`, `NAKAGAWA_PLAYER_UI_SHARD`) that together run
every test exactly once; each test already uses its own temporary data roots. The CMake player is configured with CMake's default, unoptimized build type, and its CTest
and smokes run from that tree. A second step builds every target in the CMake `Release`
configuration, in its own tree: `-O3` under the top-level `-Wall -Wextra -Werror` reports warnings
the default build type does not, and such a break went unseen until #3134. That step compiles and
links only; it runs no test from the Release tree. Consumer ISO compatibility on Linux is not supported
(#306); these checks do not establish PSP hardware acceptance or interactive desktop presentation.

### Android emulator smoke

The `android_emulator` job ([#4972](https://github.com/Jstar269/nakagawa-recomp/issues/4972)) starts the
Android app. It takes the arm64 debug APK `android_build` built and the source-owned test game its export
route built with it, and runs `tools/android_test_runner.py app-smoke` on an emulator:

1. It installs the APK, puts the game into the library through `run-as`, starts the launcher once and stops it.
   That first start makes the app's folder `files/package-import`. Then it copies the export's two folders there with
   `adb push`, as [the developer route](ANDROID_DEVELOPMENT.md#build-the-package-on-the-pc-experimental) does, and
   starts the launcher again.
2. Before any key, the launcher's own log lines have to say that it opened on the library
   (`[PLAYER] ANDROID_START page=library`), that the game is there and that its build is ready
   (`[PLAYER] ANDROID_GAME disc_id=... build=ready`). Otherwise the job fails and names what is in the way, such
   as "the first-run setup is open" or "the game isn't in the library". Other states of the build are `no_folder` (Android gave
   the app no folder), `unreadable` (something is there that the app can't use), `empty`, `nested`,
   `missing_identity`, `missing_manifest` and `unavailable`.
3. It checks that the screen isn't one flat colour, opens the game with Enter, waits until its page offers the
   build (`[PLAYER] ANDROID_GAME_PAGE ... build=offered`), presses Enter until the launcher asks to add it
   (`[PLAYER] ADD_BUILD_ASKED`), then chooses **Add**.
4. It requires the launcher to start the game (`TITLE_START`), the game's `BOOT_EVENT phase=first_frame`,
   the same record the app takes for a frame, and the game's own end with code 0, read by the launcher.

Every step waits for a state with a time limit. A crash or an "isn't responding" report of either process, a
launcher process that ended, a named stop, or a limit that ran out fails the job. The last log lines about
the app come first and the reason last. The whole log, the first start's log, a picture after each step and lists of the
app's folders with their owners and rights are the artifact
`android-smoke-evidence` (14 days).

**What it runs on.** The APK is arm64-v8a only. An emulator needs a processor of its image's own kind to use
[hardware acceleration](https://developer.android.com/studio/run/emulator-acceleration), so there were three ways:

| Way | Proves | Costs |
| --- | --- | --- |
| **x86_64 image on an x86_64 runner, arm64 code translated by the image (chosen)** | The APK as shipped, a real export with its arm64 check, both processes and the import | Translated code: a processor-specific fault of a real device can stay unseen, and speed means nothing |
| arm64 image on a hosted arm64 runner | The arm64 code on an arm64 processor | Not possible today: GitHub's staff said in January 2025 that [nested virtualization is not available on that runner](https://github.com/orgs/community/discussions/148648), and without it the emulator is far too slow |
| An x86_64 debug build for this test | Java and the launcher at full speed | A second native build of another APK; the inbox check takes arm64 libraries only, so the import could not be tested |

[GitHub's x86_64 Linux runners offer KVM](https://github.blog/changelog/2024-04-02-github-actions-hardware-accelerated-android-virtualization-now-available/)
after the udev rule the job writes. Google's
[Google APIs images translate arm64 apps](https://android-developers.googleblog.com/2020/03/run-arm-apps-on-android-emulator.html);
the plain ones don't. The project had already run its arm64 demos that way
([Run in the emulator](ANDROID_DEVELOPMENT.md#run-in-the-emulator)), and they drew with the emulator's software
Vulkan (SwiftShader), so the first frame is required. If a later image cannot draw, the job fails and names
the runtime's own stop, such as `window-unavailable`; it never passes on a start without a frame.

**The packages.** The job was written for these: `system-images;android-37.2;google_apis;x86_64` revision 8,
`emulator` revision 37.3.10 and `platform-tools` revision 37.0.3. `sdkmanager` installs only a package's newest
revision, so a newer one leaves a warning in the run summary that names both, and the job goes on.

**When.** It runs on the nightly schedule and on a manual run, which the classifier gives the full matrix
whatever changed, never on a pull request, a merge group or a push, and `ci_required` doesn't read it. It has
no `continue-on-error`, so a failure shows red on the job and on the nightly run. Its limit is 105 minutes, the
play step's own 35 and the picker step's 60, so the logs of a run that hangs are kept. Its
[first run](https://github.com/Jstar269/nakagawa-recomp/actions/runs/51866814523), on 2026-12-26, failed in the play step: the
game's page offered no build. Until then, Android had started within half a minute, and the packages took about
9 GB of 86 free. Since 2026-12-29 the play step has passed every night, in about two minutes
([first green run](https://github.com/Jstar269/nakagawa-recomp/actions/runs/52507482881)). The job stays informational
until the picker step is as steady. The install step prints the free space before and after.

**Document picker.** After a clean game exit the next step removes the app from the throwaway emulator
and runs `python tools/android_test_runner.py picker-smoke --apk APP --test-apk TEST --payload GAME --artifacts DIR`.
The [local commands](ANDROID_DEVELOPMENT.md#run-in-the-emulator) build both debug APKs and the payload.
Only the test APK provides the export. Android's `UiAutomation` selects it in DocumentsUI. Cancel,
an unreadable file and a grant revoked before Add must leave the library unchanged. After Add the
launcher must import the unpacked build on a fresh start, draw a game frame and see exit code 0.
The same artifact holds the picker logs and screens under `picker/`. The hosted step
has no green run yet. On its first three nights it ended twice at the click on the file and once at the first key. The list
was drawn again just then, and the key came before the launcher's page was on the screen. The test now looks for the file
again, and a debug build names a button only once it takes Enter.

[The December 28 run](https://github.com/Jstar269/Nakagawa-Recomp/actions/runs/52322792329) reached
Add but never started the game. The payload now includes the data folder the test title requires.

**What it doesn't cover.** Touch controls, sound, a controller, saves, the pause menu, a real device
and a real game.

### New 3DS Lite

Nightly and manual runs build static SDL3 with a digest-pinned devkitARM image. The `lite_3ds` job links
the PSPSDK cube, the project's minimal production smoke guest and the PSPSDK controller sample into separate
`.3dsx` files. It checks the ARM ABI and memory budget. It runs no guest and publishes no packages.
On a PC, `python -m unittest tools.test_lite_3ds` checks platform calls against the 3DS definitions and
lists the exceptions for code the linker discards.

### GCC 16 canary

The `linux_gcc16` job ("Linux GCC 16 canary") builds and runs the native core suite
(`native-core-tests`) and the headless display smoke (`display-smoke-run`) with a released
GCC 16.2 on Linux. It runs beside `native_tools`, which stays on `ubuntu-24.04` with GCC 13.3,
on the nightly schedule and on a manual run. Windows already compiles with GCC 16.2: MSYS2 UCRT64
ships it and `assets/prereq_manifest.json` pins it. This job adds GCC 16 against glibc.

Until 28 December 2026 both canaries ran on full pull request runs that routed the native gates. Neither can block a
merge, and each held one of the account's 20 runners: 15.1 and 16.4 minutes, medians of the 20 newest
successful full runs. The nightly run checks the default branch, so it can catch a regression only after
the change lands. To check a change earlier, follow the [manual run guidance](#a-manual-run-on-a-pull-requests-branch-blocks-its-commit).
On both kinds of run the display smoke saves and loads the direct save states at every point of its list instead of
three. That took 8 minutes on the arm64 runner and more than 11 on this one on 29 December 2026, so each canary has
75 minutes.

- **Image and packages.** No hosted Ubuntu image ships GCC 16, so the job runs in the
  `fedora:45` container, pinned by digest, on a hosted `ubuntu-26.04` runner. Both canaries try Amazon ECR Public and
  then Docker Hub, twice at most, with the same digest. If neither pull works, the job fails.
  The runner checks out the source. Each shell step after the pull runs once in the same Fedora
  container through `docker exec`. `dnf --repo=fedora`
  installs from Fedora 45's GA repository only. That repository never changes after release,
  and the `updates` repository is never enabled.
  - Every package the job names is pinned to an exact version: `gcc-16.2.1-2.fc45.1` (Red Hat's
    GCC 16.2.1 20260819, the 16.2 release plus release-branch fixes), its `libasan` and
    `libubsan` runtimes, and the build and test tools.
  - Their dependencies come from the same frozen repository, and the image digest fixes what
    is preinstalled.
  - Fedora's SDL3 package (`SDL3-devel-3.4.18-1.fc45`) is deliberately not the pinned 3.4.22
    that `native_tools` builds from source. This job tests the compiler, and `native_tools`
    keeps the SDL pin.
  - The container runs with `--init`. Without it, PID 1 in a container job is
    `tail -f /dev/null`, which never reaps orphans. A process killed after its parent exits
    then stays a zombie that `kill(pid, 0)` still finds, and `test_posix_process`'s
    process-tree subtest fails although the tree was terminated. On a hosted runner, systemd
    reaps them.
  - The job sets `SR_SOURCE_COMMIT` to the checked-out revision, as `windows_runtime` does.
    It runs as root in the container and the checkout belongs to the runner's user, so git
    refuses the repository and the display smoke's flight step would have no build identity.
  - Before the core suite, the job adds the checkout to git's system `safe.directory` list, so
    `test_player_state`'s #511 git-clean check can run `git status` on it. That test points
    `HOME` at its own temporary folder, so a user (`--global`) entry would not reach it. Without
    the entry the check could not run, the test exits 77, and `native-core-tests` fails.
  - The job needs network access to the image registry and Fedora's mirrors. It fails if both
    registries refuse the pull or Fedora cannot supply the packages.
- **Not required.** `ci_required` does not need the job, so `CI required` never reads it, and the
  Trusted CI verdict, which judges `CI required`, does not judge the job either. A failure shows red
  on this job and on the nightly run without blocking a merge. The job has no `continue-on-error`, so a
  failure is never reported green.
  `tools/test_public_ci_wiring.py` (`Gcc16CanaryWiringTests`) pins all of this.
- **Moving the pins.** Pins move only in a reviewed pull request. Before a digest bump, rerun
  the job's steps locally against the new digest: the packages the image preinstalls must
  match the GA repository's development packages, or the install fails on an exact-version
  dependency. A newer GCC (16.3, or 17) means moving to the next Fedora release. Fedora 45 is
  supported until 2027-12-08.
- **Known GCC 16 warning.** `src/rt/atrac3p/libavutil/mem.c:272` gets `-Wdiscarded-qualifiers`
  (`end = memchr(s, 0, len)`): GCC 15 and later default to `-std=gnu23`, where glibc 2.43 and
  later declare the qualifier-preserving `memchr`. The file is a byte-identical FFmpeg import,
  and FFmpeg n9.0.2 has the same line. The FFmpeg update work decides it; this job does not
  silence it.

**Making it required.** All of the following must hold, and the owner decides:

1. At least 20 runs over at least 14 days, from any event, each green by the job's own
   conclusion, with none failed by the container rather than the code (an image pull, a
   mirror or dnf).
2. A median job time of at most 6 minutes, and a 95th percentile of at most 10 minutes.
3. A recorded decision on every warning only GCC 16 raises (today the `mem.c` line above).
4. Any failure only GCC 16 shows, found in that window, is fixed at its source, not waived.

Then one pull request lets the job run on pull requests again, adds `linux_gcc16` to `ci_required`'s
`needs` and to `tools/ci_required.py`, under `RUN_NATIVE`, and changes the wiring tests to pin it as required.
The `main` ruleset does not change: the checks it requires are `Trusted CI verdict` and `CodeQL`, and
the verdict judges `CI required`. Those checks are a GitHub ruleset setting that no file here controls;
the names are the ones in the ruleset snapshot `tools/test_public_ci_wiring.py` keeps
(`MAIN_RULESET_SNAPSHOT`).

### Linux arm64 canary

The `linux_arm64` job ("Linux arm64 canary") runs the native core suite (`native-core-tests`),
the FPU conversion selftest (`fp-convert-selftest`), the vendored FFmpeg H.264 media selftest
(`psmf-media-selftest` with `H264_FFMPEG=1`, plain C on every host as the Android app carries it)
and the headless display smoke (`display-smoke-run`). It also builds and runs both profile-zero
packages. All these checks run on a hosted `ubuntu-26.04-arm` runner,
on the nightly schedule and on a manual run, as the [GCC 16 canary](#gcc-16-canary) does. It is stage 2 of
[#3444](https://github.com/Jstar269/nakagawa-recomp/issues/3444): the AArch64 host paths, the
FPCR rounding and flush path of `src/rt/fp_convert.h` and the asm coroutine switch of
`src/rt/sr_coro.c` (`coro-selftest-asm`, part of the core suite on every POSIX host), had run
only in the Android emulator under ARM translation and on one Android device, never in hosted
CI.

- **Image and packages.** The job uses `linux_gcc16`'s container exactly: the same `fedora:45`
  digest, which is a multi-architecture index, so the arm64 runner pulls its `linux/arm64`
  image, and the same pinned packages, which Fedora 45's GA repository carries for aarch64 at
  the same versions. Its `--init`, `SR_SOURCE_COMMIT` and `safe.directory` steps are there for
  the reasons [GCC 16 canary](#gcc-16-canary) gives.
- **The machine is checked.** The `runs-on: ubuntu-26.04-arm` label is what selects a native
  arm64 runner. The install step first requires `uname -m` inside the container to be
  `aarch64`, so a run whose container sees x86-64 fails instead of passing for the wrong
  architecture. The check does not prove the run is native: an AArch64 process under QEMU's
  user-mode emulation also reports `aarch64`.
- **Package and launch.** The job downloads `profile-zero-fixture` after `guest_fixtures` checks
  its digests. It installs the wheels pinned in `tools/requirements-lock.txt` in a virtual
  environment with hash checks. The `profile-zero-e2e` route checks the guest bytes again and
  builds both packages. With `NK_PROFILE_ZERO_EXPECT_MACHINE` set to `aarch64`, it checks each
  executable's ELF machine before launch. It runs each title twice and checks the result,
  save and first frame on the deterministic clock. `NK_PROFILE_ZERO_REQUIRED=1` makes a skip
  fail the route. This covers Linux with glibc. `android_build` checks the Android libraries
  linked against Bionic.
- **Not required.** `ci_required` does not need the job; a failure shows red on this job and on
  the nightly run without blocking a merge, and the job has no `continue-on-error`.
  `tools/test_public_ci_wiring.py` (`LinuxArm64CanaryWiringTests`) pins this. Making it
  required follows the same criteria as the GCC 16 canary, judged on this job's own runs.

### Windows drawing on lavapipe

The hosted Windows machines have no Vulkan driver, so in `windows_runtime` everything that draws with
Vulkan skips, though nearly every Windows PC plays that way. The `windows_vulkan` job
([#5739](https://github.com/Jstar269/nakagawa-recomp/issues/5739)) installs MSYS2's
`mingw-w64-ucrt-x86_64-mesa`, whose lavapipe is a Vulkan driver in software, and
`mingw-w64-ucrt-x86_64-vulkan-validation-layers`, and runs what skips there:

- the seven graphics selftests that take `NK_UI_VK_REQUIRE=1`: the launcher's drawing
  (`nk-ui-vk-selftest`), the pause menu's (`ace-ui-selftest`), smooth motion, Anime4K, FSR 1 and FSR 3's
  two. Frame generation runs its refusal cell (G-R) alone, as on Linux;
- `display-smoke-run`, whose log must hold the PASS lines of its three parts that need Vulkan: the shader
  cache, the cheats marker and the refused display;
- the test of #4976, which builds a package and shows it in a real window. With
  `NK_REQUIRE_VULKAN_WINDOW=1` that window must be the Vulkan one, not the GDI fallback.

A skip fails the job. The first test is also the device check: its log must name `llvmpipe` and the
validation layer before anything else runs.

The job writes the driver and the layer into the registry (`HKLM\SOFTWARE\Khronos\Vulkan`) instead of
setting `VK_DRIVER_FILES`. A hosted runner is elevated, and the Vulkan loader ignores that variable in an
elevated process ([the loader's own
documentation](https://github.com/KhronosGroup/Vulkan-Loader/blob/main/docs/LoaderDriverInterface.md#exception-for-elevated-privileges)).
On your own PC, use the variable from a terminal that is not elevated and leave the registry alone.

It is a separate job because Mesa also installs an `opengl32.dll`, and a registered driver would change
what `windows_runtime` tests. Its packages come as that job's do: current MSYS2 packages, kept by
`setup-msys2`'s own cache. It has no compiler cache.

Not required: `ci_required` neither needs nor reads it. It runs on the nightly schedule and on a manual
run only, because a pull request's verdict waits for the whole CI run. Its limit is 75 minutes. The first
nightly run, on 28 December 2026, was green and took 17 minutes.

It does not run the GE's own GPU selftests (`gpu-coherence-selftest` and the others of the Linux `gpu`
part) and shows nothing about a real graphics card's driver.

### Static analysis on request

The `static_analysis` job ([#2575](https://github.com/Jstar269/nakagawa-recomp/issues/2575)) reads the project's own C
sources with two tools, without running them: cppcheck (its errors, warnings and portability notes) and a small set of
clang-tidy's checks (its analyser's memory checks, the compiler's own warnings and a few `bugprone` checks). It runs on a
manual run of `ci.yml` only. Start that run on `main` or on a branch with a commit of its own,
[never on a pull request's branch](#a-manual-run-on-a-pull-requests-branch-blocks-its-commit); it also runs the full matrix.

- **What it reads.** The launcher, the core and the runtime (`src/core`, `src/player`, `src/ui`, `src/rt`), each source as
  the Linux build compiles it, with what it includes. Vendored sources, and sources that only another host or a self-test
  compiles, are left out.
- **What it shows.** The run's summary counts the findings by check, and the artifact `static-analysis-attempt-<n>`
  holds both tools' full lists for 14 days.
- **What fails it.** Not a finding: the ones the code already has are not sorted into defects and false alarms yet.
  A tool that cannot run fails it, and so does one that misses a defect planted for it: both read
  one extra file with an index past an array and a read of freed memory. Any nonzero exit fails the step.
  This includes exit 1 from `run-clang-tidy`, which can mean that a signal killed one worker.
- **Not required.** `ci_required` neither needs nor reads it. A nightly run, and a list of accepted findings that
  makes a new one fail, are still open in #2575.

On 28 December 2026 the compilation database contained 201 project sources and the planted file.
No hosted run has measured the job yet.

For the first baseline, run `gh workflow run ci.yml --ref main` once. Record the run URL, commit SHA, job time and
counts by check. Verify that both tools ran and found their planted defects before counting real findings. Save both
reports from `static-analysis-attempt-<n>` before they expire. Sort the findings into bugs to fix and false alarms.
For each proposed waiver, record the check, file, source context and reason. Test that a change to that context
invalidates the waiver. Get the maintainer's approval for the workflow change before adding waivers or nightly runs.
Keep analysis informational until the baseline has been reviewed.

## Local readiness before opening a pull request

Discover the available build and verification surfaces first:

```bash
mingw32-make --no-print-directory help
```

For the public checkout's inner loop, run the public-safe composition before
the strict authority-bound gate:

```bash
mingw32-make --no-print-directory check
```

`check` covers documentation and policy checks, the provenance record and
disposition gap check, both publication-audit legs, the modified-file notice
audit, the native host-core tests, and a fast Python subset. A native leg this
host cannot run (no Vulkan device, no SDL3_ttf) prints `SKIP` and the run goes
on, so `check`'s last line says every step exited 0, not that every check
passed: a `SKIP` above it is not a pass. Contributors run
`mingw32-make contrib-check` (AGENTS.md Section 9), which adds the gates the
change needs, before opening a pull request. `make readiness` is the
maintainer's authority-bound aggregate: it runs the same publication checks and
additionally verifies the exact candidate against the external detailed ledger,
from the merge base with `origin/main` (resolved through `GIT`; an empty base is
a named failure), and therefore remains `BLOCKED` when `NK_TRUSTED_LEDGER` is
unavailable, which is expected for a fork or an outside contributor.
`make provenance-refresh` is the single local command for regenerating the
tracked public controls. It calls the same `generate_ephemeral_controls()`
implementation as the hosted provenance attestation, builds the same trusted
baseline for the exact base commit from the external detailed ledger, which it
requires through `NK_TRUSTED_LEDGER` (the base commit's committed ledger is not an input).
Stage the intended candidate changes first. The
target stages the generated controls and the profile when `--apply-policy` is
requested; it does not stage the rest of the worktree. The committed ledger
stays a per-path document (no `refresh` audit block), and both controls come from
the same invocation: the export is the policy-derived control form, which does not depend
on the ledger's bytes, so a second pass is not needed. For contributors without access to the
private trusted ledger,
`python tools/contrib_refresh.py` allows refreshing both public controls for
changed existing public paths from the public controls alone (PR #849).

The `provenance_record_gap.py --check` gate (`make provenance-record-gap-check`)
enforces that every upstream-derived production code path (under `src/` or
`tools/`, excluding `.md`/`.txt` notice and format documents) has an explicit
disposition in [`docs/INDEPENDENCE_CAMPAIGN.md`](INDEPENDENCE_CAMPAIGN.md). Paths with
`status=missing` fail closed. A reviewed baseline (`KNOWN_DISPOSITION_GAPS`)
allows existing gaps to shrink but never grow; stale baseline entries fail
closed. The check is wired into `make check`, `make readiness`, pre-commit, and
hosted CI (`native_tools` and the main smoke steps of `hygiene`). The pre-commit hook alone passes a new path that only
[awaits its admission](PUBLICATION_READINESS.md#pushing-before-admission); a hosted run ignores that option.

The base defaults to `merge-base(HEAD, origin/main)`. When the pull request's
exact base differs, set `PROVENANCE_BASE_SHA` to its full 40-character commit
SHA before running `mingw32-make provenance-refresh`. A missing detailed
authority or base ledger is a named failure; the command does not construct
either trusted input. For a changed publication profile the command finds the
V4 authority named after the change beside the trusted ledger; set
`PROVENANCE_POLICY_DELTA_AUTHORITY` only for a V3 authority, or for a V1/V2
record together with `PROVENANCE_TRUSTED_CANDIDATE_POLICY`, each naming an
external reviewed input.

Maintainers run the strict aggregate, then the Python modules for the files they changed. Treat any
failure as blocking. Contributors run `mingw32-make contrib-check`; a `BLOCKED` readiness result is
expected for them because they have no external detailed ledger. Hosted CI runs the full Python suite; run it locally only when
hosted CI cannot run for the change ([what hosted CI does not run](#what-hosted-ci-does-not-run)):

```bash
NK_TRUSTED_LEDGER=<external detailed ledger> make readiness
```

`make readiness` runs the publication/policy checks in cheapest-first order and stops
at the first failure. Prefer it to assembling the checklist by hand.

### What `readiness` runs, if you need a step alone

```bash
python tools/policy_sync.py
python tools/lint_docs.py
python tools/provenance_record_gap.py --check
python tools/publish_audit.py --tracked-only --public-scope --provenance-self-consistency
python tools/publish_audit.py --tracked-only --worktree --public-scope --provenance-self-consistency
python tools/modified_file_notice_audit.py --tracked-only
python tools/provenance_attest_verify.py --repo . --candidate <exact HEAD sha> --base <exact BASE sha>     --require-immutable-revisions --trusted-ledger <external detailed ledger>     --workdir <scratch outside the repo>
git diff --check <exact BASE sha>..HEAD
python tools/policy_sync.py --regen-export
git diff --quiet HEAD -- PUBLIC_EXPORT.json assets/public_provenance_ledger.json assets/public_source_profile.json
```

Pass **exact commit SHAs**, not `origin/main`. A moving ref stops naming the
branch point as soon as it advances, and the hosted job passes the immutable
SHAs from the pull-request event for exactly that reason.

### publish_audit passing is not the attestation gate passing

These two are routinely confused, and the confusion is the single most common
reason a branch looks finished and is not:

| Gate | Compares against | Can detect an unapproved path or content change |
| --- | --- | --- |
| `publish_audit` | the candidate's **own checked-in ledger** | **no** — the candidate supplies both sides |
| `provenance_attest_verify` | the **external private authority** | yes; normal mode checks path authority and content binding; strict mode also checks legacy blob approvals |

A tree can report `publication audit: OK (<N> tracked files, <source> content)` and
`verdict: FAIL (<N> fatal finding(s))` at the same commit. "Gates green" that means
only the first is not evidence that the branch can merge.

The attestation verifier is also the one most easily forgotten. Existing
implementation paths remain authorized across ordinary revisions; automated
content binding and CI validate each new commit without a second private blob
approval. A genuinely new implementation path still needs exact external path
authority, and `--require-reviewed-blobs` remains available for high-assurance
legacy runs. See [`docs/PUBLICATION_READINESS.md`](PUBLICATION_READINESS.md) for
the authority boundaries and what each class needs.

### Regenerating every generated file at once

Several committed files are generator output, and a test or gate fails when the
committed copy differs from a fresh generation. Run one command instead of the
generator each failure names:

```bash
python tools/regen_all.py            # rewrite and stage the stale files
python tools/regen_all.py --check    # exit 1 if any is stale; write nothing
python tools/regen_all.py --list     # the steps, their outputs and what is skipped
```

Every staleness check prints `python tools/regen_all.py` as its fix. The steps
run in a fixed order:

| Step | Generator | Committed output |
| --- | --- | --- |
| recomp helper inventory | `tools/recomp_helper_inventory.py` | `docs/RECOMP_HELPER_INVENTORY.md` |
| NID name table | `tools/gen_nidnames.py` | `src/rt/nid_names.h` |
| HLE baseline and census block | `tools/hle_manifest.py` | `tools/import_audit_baseline.json`, the generated block in `docs/HLE_AND_WORKAROUND_INVENTORY.md` |
| HLE and VFPU verification ledger | `tools/verification_ledger.py` | `docs/HLE_COVERAGE.md`, `src/rt/hle_evidence.h` |
| waits census | `tools/waits_census.py` | `docs/PSP_INTR_WAITS_CENSUS.md` |
| public title catalog | `tools/title_catalog_codegen.py` | `src/core/generated/nk_title_catalog.{h,c}` |
| nk_ui embedded assets | `tools/gen_ui_assets.py` | `src/ui/nk_ui_assets.c` |
| Love All credits table | `tools/gen_credits_table.py` | `src/player/ui/love_all_credits.c` |
| Local README badges | `tools/gen_badges.py` | `docs/images/badges/{release,license,platform,hst-decomp}.svg` |
| PGF golden vectors | `tools/test_pgf_validate_parity.py --regenerate` | `tests/native/pgf_golden_vectors.h` |
| provenance controls (last) | `tools/contrib_refresh.py` | `assets/public_provenance_ledger.json`, `PUBLIC_EXPORT.json` |

`regen_all.py` leaves the README alone. `python tools/gen_badges.py --check` checks the live or local
row and all four SVGs offline.

The provenance refresh runs last because it reads the staged tree, so the tool
stages the files it regenerated before it runs. The committed ledger carries
claims only (#1673), so for a change to existing files the refresh normally
changes nothing. Stage your own changes
first (`git add`); with unstaged edits the refresh refuses with
`CANDIDATE_INDEX_STALE`. It also refuses a new or removed public path and a
changed publication profile, except a project test the trusted
[test-file class rule](PUBLICATION_READINESS.md#the-test-file-class-rule) covers, which it publishes (and drops,
once the ledger lists it under the rule) with no record and no delta, and a qualifying new
[page](PUBLICATION_READINESS.md#the-documentation-class-rule),
[form, title or Ace package](PUBLICATION_READINESS.md#issue-forms-title-manifests-and-ace-packages), which it publishes with
no delta. The others need maintainer authority, so the tool
reports them as `SKIP` and points at
[`PUBLICATION_READINESS.md`](PUBLICATION_READINESS.md#step-by-step-a-pull-request-that-adds-a-public-path).

The tool never refreshes `tools/import_audit_baseline.json` over a coverage
downgrade (a dedicated or controlled-unsupported NID becoming fake-success or
missing). It fails and names the NIDs; fix the handler, or review the downgrade
and run `python tools/hle_manifest.py --write-baseline` yourself.

Some generators are listed but not run, and `--list` says why:

- embedded shaders (`make shaders GLSLC=...`): regenerating needs `glslc`, whose
  version the manifest records; `make shader-verify` checks the committed files
  of both glslc sets, the GPU backend's (`psp`) and the player UI's (`ui`), and
  `native_tools`' `gpu` part recompiles both with that glslc;
- profile-zero prebuilt digests: rebuilding needs the pinned PSPDEV toolchain;
  CI checks `SHA256SUMS`;
- the import-stub census and the benchmark report: both need private inputs
  (decrypted title images, the local telemetry database), and neither output is
  committed.

The hand-kept lists the tests pin, such as the fake-success exceptions in
`tools/test_hle_manifest.py`, are review decisions, not generator output, so the
tool does not touch them.

### The generated control files must be in the commit

Adding or removing a tracked file makes two generated files stale:
`assets/public_source_profile.json` (classification) and
`assets/public_provenance_ledger.json` (the path's claim). Changing an existing file
makes neither stale: the committed ledger carries claims, not content hashes (#1673).
`PUBLIC_EXPORT.json` goes stale only when the profile's name, version or exclusion
lists change: its committed control omits the tree-derived digests and the policy
digest, which are recomputed at verification, so admitting a path leaves it
byte-identical and two path-adding pull requests do not conflict on it. Regenerating
them in the working tree is not enough — they have to be **staged and committed**
with the change they describe (a refresh after merging `main` is its own commit; see
`.github/REVIEW.md`), or the commit ships a new path without the evidence for it and fails
with `POLICY_UNCLASSIFIED`, `UNRESOLVED_PUBLIC` and `PROVENANCE_MISSING` together. For a path
the branch adds, the local hooks report these three as an `ADMISSION_PENDING` warning, which
pre-commit prints because the two hooks run verbose, and let the commit through. The hosted
**Hygiene and security** job runs the same hooks with `GITHUB_ACTIONS=true`, which switches that
relief off, so it still fails on them, as do `make readiness` and the hosted attestation
([Pushing before admission](PUBLICATION_READINESS.md#pushing-before-admission)).

`make readiness` re-runs the export generator at the end and fails if that
changes anything, which catches precisely this.

These checks have no local equivalent and are never implied by a local pass:
CodeQL, `dependency-review`, the Betterleaks history scan and the Windows runtime
compile gate.

## Text, encoding, and line-ending contract

The repository's text bytes are **UTF-8 without BOM, LF, with a final newline**.
`.gitattributes` (`* text=auto eol=lf`) and `.editorconfig`
(`charset = utf-8`, `end_of_line = lf`, `insert_final_newline = true`) are the
authority; this section says how to *produce* bytes that satisfy them.

Git normalises on commit, so the index is clean by construction — a scan of all
tracked files finds no CRLF, no BOM and no UTF-16. The damage happens
elsewhere: in working trees and in generated artifacts. A checkout polluted with
CRLF makes the same text hash differently on different hosts, and the attestation
regenerates every hash from the bytes, so the resulting wall of `CONTENT_MISMATCH` (and of
`PROVENANCE_CONTENT_MISMATCH` from `publish_audit`'s self-consistency check) names the symptom
rather than the cause. That is why `publish_audit` now reports
`TEXT_LINE_ENDING_CRLF`, `TEXT_ENCODING_BOM`, `TEXT_ENCODING_UTF16` and
`TEXT_FINAL_NEWLINE` directly, skipping anything binary.

**Python.** Text mode translates `
` to the host newline unless told otherwise,
so on Windows `write_text(s, encoding="utf-8")` silently emits CRLF and a
different SHA-256 than the same code on Linux. Every writer that produces
canonical, tracked, or hash-participating text must pin it:

```python
path.write_text(text, encoding="utf-8", newline="
")   # canonical text
path.write_bytes(canonical_bytes)                        # already-canonical bytes
```

`CanonicalWriterTests` asserts this for the canonical writers, so the rule
cannot quietly regress.

**PowerShell.** Use PowerShell 7.6+, which the project already requires: in
Windows PowerShell 5.1 `-Encoding utf8` means UTF-8 **with** BOM, and in 7+ it
means without. `Set-Content` and `Out-File` also join with the host newline. For
anything byte-exact, bypass the text pipeline entirely:

```powershell
[System.IO.File]::WriteAllText($path, $text, [System.Text.UTF8Encoding]::new($false))
[System.IO.File]::WriteAllBytes($path, $bytes)
```

**Never route exact bytes through a text pipeline.** `git show ... | Set-Content`
and `<binary> | Out-File` re-encode and re-line-end their input. To extract exact
repository bytes use `git archive`, `git cat-file`, or a redirect from a
binary-safe shell. No tracked script does this today; keep it that way.

**Bash and WSL** must likewise preserve LF and must not rewrite bytes
incidentally — a heredoc that reflows content is a rewrite.

**Generated evidence outside the worktree** follows the same contract whenever it
participates in a SHA-256 manifest or a forensic byte comparison, for the obvious
reason: a manifest that changes with the shell that produced it proves nothing.
Historical raw or binary capture evidence is never normalised.

The invariant, stated once: **the same logical generated text must produce the
same bytes and the same SHA-256 whether it came from PowerShell, Windows Python,
Bash, or WSL.**

## Python test sharding

`python_tools` runs `tools/test_*.py` on parallel runners. The unit lists come
from [`tools/ci_test_shards.py`](../tools/ci_test_shards.py), not from the file
names: it packs units longest-first onto the least-loaded shard (ties broken by
name and then shard index) using the measured seconds in
[`tools/ci_test_weights.json`](../tools/ci_test_weights.json). A unit is a test module,
or, for a module the file lists under `split` (now only `test_production_smoke`), one of
its test classes, named `MODULE.CLASS` and weighted under that key; `python -m unittest`
accepts such a name where it accepts a module name, so the shard step runs either the
same way. A split module is never scheduled whole and has no module-level weight. A unit
without a measurement uses the file's `default_seconds`, so a new test needs no data edit to
run. Modules in one `separate` group never share a shard; `test_title_catalog` and
`test_publication_policy_gate` deliberately mutate tracked repository state and
form such a group (a split member's classes keep apart from the group's other members
and may share a shard with each other). The plan depends only on the tracked module
names, the split modules' source and the data file, so every runner computes the same
partition independently.

The classes of a split module are read from its source with `ast`, never by importing it:
the `class` statements in the module body whose base is `unittest.TestCase` through the
module's own imports, or another class of the module that is one. The reading stops the
planner by name on anything it cannot decide or that would make unittest's loader see a
different set of tests: a base it cannot resolve inside the module, an unknown class
decorator, a `load_tests` function, a module-level `__getattr__` or `__dir__`, a `class`
statement inside a module-level `if`, `try`, `with`, `for`, `while` or `match` block, a star
import, and a binding that rebinds a class name or gives a test class a second name. A split
module with no test class is an error too. It cannot see a `TestCase` that the module imports
from another module, nor dynamic bindings, so `tools/test_ci_test_shards.py` keeps a drift
guard in the hosted suite itself: it loads every split module with unittest's own loader and
its units by name, and fails unless both give the same tests the same number of times.

`tools/test_ci_test_shards.py` runs the planner exactly as the workflow does and
proves that every `tools/test_*.py` module is scheduled on exactly one shard (every
class of a split module on exactly one, and no split module whole), that
the separated modules stay apart, and that the workflow captures the planner's
output before using it (a failing planner must stop the step instead of handing
`unittest` an empty module list, which would fall back to discovery).

`python tools/ci_test_shards.py --quick <file of changed paths>` plans the quick run's
selected tests ([Early gates](#early-gates)) from the same weights: one `LANE<TAB>UNIT`
line per unit over four lanes, a split module by class, and on standard error the units it
left to the full tier. It exits 2 when the file cannot be read, and prints nothing for a
change that selects no test. Refresh the
weights when the suite's cost moves materially, or when the shards' step times drift
apart. The shard step runs `unittest -v`, and every hosted log line carries a
timestamp, so each test's time on the hosted runner, under coverage, is the gap between
its status line and the previous test's status line; the gaps are summed per module (per
class for a split module). The December 21 weights are the medians of those sums over three
green landing-batch runs of the whole suite (runs 50946835550, 50837092295 and 50708886478,
2026-12-21 01:40 to 2026-12-22 03:08 UTC), because one hosted runner can be half again as slow as
another: the suite's units took 3093, 3765 and 4265 seconds in them. A module measured below
0.01 seconds is recorded as 0.01. Those unit medians summed to 3734 seconds (62.2 minutes).

The weights before those, from 2026-11-30, gave `test_production_smoke.TestSanitizedBringup`
824.16 seconds and so a shard of its own. The class had come down to 39 to 53 seconds, so
shard 0 ended in about a minute while the slowest shard's tests took 690, 1044 and 1190 seconds
in the same three runs.

The suite runs on six shards, and the Makefile-coupled subset on five. Since that measurement, two
modules were removed (#5996).

`--plan` estimates 608.0 seconds per shard for the full suite, and `--plan --select makefile --num-shards 5`
estimates 724.5 seconds per shard. Five shards would plan the full suite to 729.7 seconds each.
`tools/test_ci_test_shards.py` holds both
plans to two bounds: the slowest shard plans within 5 % of the fastest, and none plans over 15
minutes. The first fails when one unit outweighs a whole shard, as that class did: refresh the
weights, and if the weight is right, split the module or drop a shard. The second fails when the
suite outgrows its shards. Neither can see a weight that is wrong while the plan stays even; only
the shards' own step times show that, so compare them when a full run's shards end far apart.
The job limit stays at 60 minutes: on the busy self-hosted pool a step that planned to
about 7 minutes took 17-20 minutes on 2026-11-01.
`python tools/ci_test_shards.py --check` rejects weights for modules that no longer
exist, a `split` entry that is not a test module, a `MODULE.CLASS` weight whose module is
not split or has no such class, and a module-level weight for a split module (a repeated
`split` entry is a data error), and `--plan` prints the resulting partition with per-shard
estimates.

### Python test tiers

When the classifier routes the Python suite, every PR runs its routed modules (all
discovered modules, or only the Makefile-coupled ones for a recipe-only `Makefile` edit) in the PR
tier. Only cases marked `NIGHTLY_TIER:` are deferred: the composite
public-export gate report, the profile-zero package/runtime route, the slow
make-built platform-ladder runtime checks, the full-history report generation,
and the matrix inventory report. The profile-zero route still runs on every routed
PR, through its own make gate (`make profile-zero-e2e` sets `NK_TEST_TIER=full`)
in `windows_runtime` and `native_tools` below. Their constituent legal-blocker, publication,
fail-closed NID/dispatch, cosimulation, provenance, import-audit, and security
gates remain in their normal PR jobs and tests. `python_tools` includes a
one-line summary of skips by `NIGHTLY_TIER`, `WINDOWS_ONLY`, `PRIVATE_INPUT` and
`TOOLCHAIN_MISSING`. Every python_tools runner has gcc and Make, so a test that skipped with
`TOOLCHAIN_MISSING:` (no C compiler or no Make found) fails the shard: it is a native gate that did not run.
A test that needs a tool the runners do not install, such as the `unicorn` package or a MIPS cross
compiler, says `NOT_RUN:` instead. Hosted CI runs it only where a step installs the tool, such as
`native_tools`' `translation` part.
Any other skip fails the shard too unless it is allowed ([Tests that may skip](#tests-that-may-skip)).

The display smoke's save-state gate (`display-smoke-direct-state-run`) has the same two tiers. It saves at three points and loads twelve changed files
in every run; a nightly or manual run, which it knows by `GITHUB_EVENT_NAME`, and `NK_TEST_TIER=full` save at about
ninety. A merge-queue group runs the short form.

The nightly `schedule`, manual `workflow_dispatch` and a merge-queue group all force the full CI
matrix and set `NK_TEST_TIER=full`, so every nightly case runs. The normal local
command uses the PR tier; set the environment variable to run the full tier:

```bash
NK_TEST_TIER=full python -m unittest discover -s tools -p "test_*.py"
```

PowerShell:

```powershell
$env:NK_TEST_TIER = "full"
python -m unittest discover -s tools -p "test_*.py"
Remove-Item Env:NK_TEST_TIER
```

### Tests that may skip

A test that starts to skip still ends in `OK`, so for a long time nothing said so
([#5731](https://github.com/Jstar269/nakagawa-recomp/issues/5731)): of about 13,600 tests in one landing
batch 234 skipped, and some of those ran in no job at all. The Python steps of `python_tools`,
`quick_python`, the Android JDK step and the Windows flash0 font step now run through
`python -m ci_test_shards --run <job> <tests>`. It is `python -m unittest -v`, followed by a check of
every skip unittest recorded. A skip that nothing below allows fails the step with
`SKIP_NOT_ALLOWED: <test> skipped in <job>: <message>`:

- **A Windows-only test on another system.** `--windows-only` finds it by its skip condition, and
  `windows_runtime` runs it ([What hosted CI does not run](#what-hosted-ci-does-not-run)). A new one needs no entry.
- **A `NIGHTLY_TIER:` skip outside the full tier.** The nightly runs it. At the full tier the same skip fails.
- **An entry in `allowed_skips`** in [`tools/ci_test_weights.json`](../tools/ci_test_weights.json).

An entry has:

| Key | Meaning |
| --- | --- |
| `tests` | unittest names: a module, a class or a method |
| `reason` | text the skip's message must hold, so the same test skipping for another reason fails |
| `runs_in` | the step that does run the tests, as `job: step name` (`pages.yml/build: step name` in another workflow) |
| `why` | why the tests stay out; an entry has `runs_in`, `why` or both |
| `job` | optional: the one job the entry is for |
| `runner` | optional: `github-hosted` or `self-hosted`, for a tool only one of the two images has |

When a step fails on a skip, give the job what the test needs, or run the test in a job that has it
and name that step in `runs_in`. Use `why` only when no hosted job can run it, or when a step runs
the test inside another one, as `test_miss_seeds.PspsdkRoutineTests` runs the routine pairs of
`test_codegen_pairs`; `why` then names that step. An entry with only a `why` that names no step runs in no
hosted job, for example the cheats case of the windowed `display-smoke-player-cheats` gate, the library survey's
run on a homebrew program (`NK_LIBRARY_SURVEY_REQUIRED=1`) and the arm64 rounding case of
`test_build_system_parity`. A step can read its
tests from the list by its own name (`python tools/ci_test_shards.py --runs-in '<job>: <step>'`), so
the two cannot drift; such a step passes only on unittest's bare `OK`. A step that runs whole modules uses
`--run <job> --step '<job>: <step>'` instead: the entries that name the step allow nothing there, and the others
still count. The list stands in the weights
file because the [test-file class rule](PUBLICATION_READINESS.md#the-test-file-class-rule) lets only that file name a test
module, and it is CI-protected, as the workflow is. `AllowedSkipTests`
(`tools/test_ci_test_shards.py`) checks the rules and that every listed test exists;
`AllowedSkipWiringTests` (`tools/test_public_ci_wiring.py`) checks that every `runs_in` names a step
that runs its tests.

`runs_in` names a step, not a promise that the step runs for every change: it runs only when its job is routed, and
some steps run only nightly. A change to `test_android_build` or to another module `android_build` runs
starts that job ([Tests-only changes](#tests-only-changes)). A change to only `test_showcase`,
`test_contrib_check`, `test_format_portability_check`, `test_analysis_ir`, `test_profile_zero_e2e` or
`test_flash0_font` starts no job that runs its listed tests, so the nightly is the first to run them, unless the
pull request or its landing batch also changes something that routes the job.

### What hosted CI does not run

Hosted CI runs the Python suite on Linux (`python_tools`) when `tools/ci_paths.py` routes
Python: the full suite for `python_scope` `all`, and only the Makefile-coupled modules when
a recipe-only `Makefile` change is the only Python-routing change (`python_scope`
`makefile`). An exact head whose required hosted CI is green, including `python_tools` when
the change routes Python, needs no local full run; a change that routes no Python needs none
either.

The Python tests that skip on every host but Windows run in `windows_runtime`'s `selftests`
group ("Run the Windows-only Python tests"). `python tools/ci_test_shards.py --windows-only`
names them from their skip conditions: a `skipUnless` or `skipIf` decorator on the test or its
class whose condition holds only on Windows (`os.name == "nt"`, `sys.platform == "win32"`,
`platform.system() == "Windows"`, and their negations), or a top-level `if` in the test, its
class's `setUp` or `setUpClass`, or the module that skips under such a condition. A new one
joins the step without an edit; a skip that depends on a tool being present (`mingw32-make`,
`pwsh`) is not a platform condition and is not selected: `allowed_skips` lists those tests with the
step that runs them ([Tests that may skip](#tests-that-may-skip)). `tools/test_installer.py` is left out
because `windows_installer` runs it whole with the pinned compiler. The step passes only on
unittest's bare `OK`, so a test that skips there too fails it. Two of the tests need 8.3 short
names, so the step makes the tests' temporary folders (`TMPDIR`) on the Windows system volume
(`SYSTEMDRIVE`), turns their creation on for that volume (`fsutil 8dot3name`; the hosted runner
is elevated), and stops by name (`SHORT_NAMES_UNAVAILABLE`) when a new spaced folder there still
has no 8.3 alias. The volume of `RUNNER_TEMP` is not used: on part of the hosted pool it refuses
the per-volume setting with `Error -2147024846: The request is not supported.`
(`ERROR_NOT_SUPPORTED`), which stopped the step before any test ran (#3542). The rest of
those modules, and every other module, runs only in the Linux shards; the full local suite builds the native
fixtures and takes over an hour on Windows. Make-based tests need a POSIX `sh` on `PATH`
(MSYS2 `usr/bin` or Git for Windows `bin`).

The tests that build a package on Windows skip on Linux because `mingw32-make` is missing, so
`--windows-only` does not name them either. Until
[#5734](https://github.com/Jstar269/nakagawa-recomp/issues/5734) 20 of them ran in no job: a game built from and into
folders with spaces, two builds with the same bytes, ten builds in a row, the stops when a build tool is
missing. `windows_runtime`'s `smoke` part now runs them nightly and on a manual run ("Run the Windows tests that
build a package", on the classifier's `run_release_prereqs`), with nine others that a Linux host skips the
same way: Windows PowerShell's download checks, five junction cases and one that needs a Win32 fiber. The
step passes only on a bare `OK`. No hosted run has measured it: the route's own module took 25 to 32 minutes
on a Windows PC with its homebrew tests, so the `smoke-ladder-fuzz` group's limit is 120 minutes, its
former 75 plus 45. Every other run skips the step.

`make dmac-mutants` is also left to local runs: it builds `hle-thread-selftest` against each mutated copy
of `src/rt/hle_cache_dma.c`, one selftest build per mutant (`NK_DMAC_MUTANTS_ONLY=<part of a name>` runs one).

## Coverage

Python coverage is reported as XML and C coverage is collected from raw gcov data
whenever their jobs run; neither can change a gate's result.

- **Python tooling (`python_tools`).** Each shard runs the module list it always
  ran, through `python -m coverage run --parallel-mode --source=tools -m unittest
  -v ...`, then combines its own data and writes `coverage-python.xml`. The
  measured surface is the tooling, not the tests: `--source=tools` and
  `omit = ["tools/test_*.py"]` in `[tool.coverage.run]` (`pyproject.toml`) keep
  the test modules themselves out of the number. Coverage records the run and
  exits with unittest's own status, so a failing shard still fails the job.
- **C runtime (`c_coverage`).** A job of its own, beside `native_tools`, builds and runs the
  self-tests `native_tools` runs on Linux, from `native-core-tests` to the GPU self-tests on
  lavapipe, a second time with gcov instrumentation (#2394).
  It runs only on the nightly schedule and on a manual run (`workflow_dispatch`), under
  `native_tools`' own condition (`run_native`), on a hosted `ubuntu-24.04` runner and never on
  the self-hosted pool, so it cannot take a runner from a gate. `ci_required` neither needs nor
  reads it: a failure shows red on this job and on the run without blocking anything. It stays
  off pull requests, landing batches and merge groups because the
  [Trusted CI verdict](#trusted-ci-verdict) is computed when the whole CI run completes, and
  this job outlasts the required jobs: in run 43094169097 it took 24.6 minutes and the last
  required job ended after 18.0, so on every pull request it would hold the verdict back
  (figures below). Between measured commits Codecov carries
  the `c` flag forward (`carryforward: true`), so a pull request's report shows the last
  nightly figure. `native_tools`' gates run unprofiled and no longer wait for a measurement. Its
  setup steps are `native_tools`' own, byte for byte (packages through `NK_APT_INSTALL`, the
  pinned SDL3 and SDL3_ttf, PSPDEV), so the two jobs share their caches.

  After the setup, wrappers named `gcc` and `g++` go first on `PATH`: each runs the real
  compiler with `--coverage` added. The measuring steps then run the gates' commands
  (`make CC=gcc native-core-tests`, and so on; only an isolated build root or directory moves
  under `build/`), and every compile and link is instrumented, including the targets that
  hard-code their own compile flags and the C++ reference interpreter. Before #2394 the C number came
  from one extra build of `native-core-tests` in `native_tools`' core part, with `--coverage`
  appended to the Makefile's `CFLAGS` and `LDFLAGS`, which measured only the targets that
  compile through those variables. The setup builds the pinned libraries with the real
  compilers, before the wrappers exist, so they stay out of the number.

  The collection step runs `gcov -p -b -r` once per `*.gcno` notes file under `build/`, from
  the repository root, where the objects' recorded `src/...` source paths resolve. The
  action's own `gcov` plugin is not used (`plugins: noop`): it runs gcov from the build
  directory, cannot open any source there, and uploads header-only reports that Codecov
  rejects. One run per notes file keeps a source shared by several self-tests from getting
  duplicate line records, and a notes file whose program never ran still reports its lines,
  as not executed. Notes files of the mutants built inside measured targets (every path with
  `mutant` in it) are skipped: lines only a mutant define compiles would otherwise count as
  covered. A mutant that links a shared, unmutated object still adds its run to that object's
  counts: the GPU coherence and first-bad-draw mutants link `ge.o`, so their runs count in
  `src/rt/ge.c`. `-r` keeps system headers out, and reports for the tests' own sources (`tests/`,
  `tests/fixtures/`, `*selftest.c`, `*selftest.cpp`, `*selftest.inc`, `src/player/player_ui_test.c`) and for C
  generated into `build/` are dropped, as `tools/test_*.py` is for Python. Everything is
  kept as one artifact, which `coverage_upload` uploads once, under `flags: c`. A failure in any
  earlier step keeps no artifact and skips the upload, so a partial run uploads nothing and the `c` flag carries the last complete report forward.

  Measured, with the command `native_tools` runs for each:

  - `native-core-tests`: the CPU self-tests, Ace Mode's among them (`ace-selftest`,
    `ace-ui-selftest`, `ace-smooth-selftest`), the player state and input settings tests and
    the player screens self-test (`nk-ui-player-screens-selftest`).
  - `psmf-media-selftest` with the vendored FFmpeg H.264 subset (`H264_FFMPEG=1`).
  - The HLE thread and title self-tests, the AOT return-boundary self-test, the scheduler
    matrix (`sched-selftest`), dispatch isolation, cosimulation, snapshot execution and the
    verify self-test.
  - The self-tests `native_tools` compiles directly instead of through make, their steps
    copied byte for byte: the C++ interpreter unit tests, the FPU/VFPU conversion, VFPU table
    loader, watchpoints-file parser, strbuf and VFPU interpreter self-tests, and the ATRAC3+
    decoder and bridge self-tests, UBSan builds included.
  - `gui-present-selftest`, the player UI regressions and the player UI tests (overlays,
    fonts, art).
  - On lavapipe under Xvfb, as in `native_tools`: the GPU snapshot sync, capture, coherence,
    VRAM view identity, texture scaling, Ace and mip chain self-tests, the FSR 3 pass self-test
    and the FSR 3 frame generation refusal (cell `G-R`). As in `native_tools`, the step fails
  when the device is not llvmpipe or the texture scaling, Ace or mip chain self-test prints a
  `SKIP`, so a skip cannot shrink the number unseen.

  Not measured, each `native_tools` step named in `tools/test_public_ci_wiring.py`
  (`CoverageWiringTests.C_NOT_MEASURED`), so a gate added later fails that test until it is
  measured or named:

  - Mutants: the separate mutant steps (the nightly host twin mutants and the cosimulation
    mutation corpus) are left out. The mutant targets that measured `native_tools` steps also run
    (`gpu-texscale-mutant`, `gpu-mips-mutant`, `tex-scale-gate-mutant`,
    `gpu-coherence-selftest-movie-mutant`) are not run in `c_coverage`, which builds only those
    steps' self-test targets. The objects the mutants inside measured targets compile for
    themselves are skipped at collection. They run deliberately broken code. Their runs still
    count in the unmutated objects they link.
  - Not C self-tests: the import and fake-success audit, the provenance gap check, the
    title-configured HLE behaviour tests, the analysis IR module gate and the PSPSDK-built symbol
    and routine tests (Python drivers), the 32-bit
    format portability build (syntax only), the portable-object and GE profiling compiles, and
    the FSR 3 and GLSL shader reproductions.
  - Sanitizer builds: the parser mutation fuzzers under ASan and UBSan (`fuzz-parsers`) and the
    parser self-tests under clang UBSan in trap mode, whose harness `native-core-tests` measures.
  - The OpenGL presenter test, whose Python harness compiles the presenter in a temporary directory.
  - The utility dialog renderer self-test, `hle-thread-selftest` rebuilt with the GUI dialog fixture;
    the HLE thread step measures that self-test without the fixture.
  - End-to-end routes: the FSR 1 and Anime4K display smokes, the CMake player build, test and smokes,
    the showcase, the installed player smoke, the profile-zero route, and the codegen gates (run_elf, the MIPS
    microtests, their golden traces and the framebuffer parity checks).
  - The nightly selftest repeat, which reruns binaries already measured.

  The Windows-only self-tests run in `windows_runtime` and are not measured. Self-tests that
  need a real GPU (the FSR 3 frame generation cells beyond `G-R`) run in no hosted job.

**Figures before and after #2394.** Codecov's totals per flag, from real runs:

| Flag | Before: `main` at `8257cfc27` (run 43078241056) | After: `0889c5d90` (manual run 43094169097) |
| --- | --- | --- |
| Combined | 50.35 % of 141,165 lines in 355 files | 61.82 % of 234,377 lines in 597 files |
| `python` | 80.59 % of 76,104 lines in 194 files | 80.62 % of 76,108 lines in 194 files |
| `c` | 14.98 % of 65,061 lines in 161 files | 52.79 % of 158,269 lines in 403 files |
| `c`, `src/` only | 15.48 % of 61,555 lines | 59.11 % of 131,899 lines |

- **More lines, not only more hits.** The `c` flag now counts every file the self-tests
  compile, so files no target built under `CFLAGS` before (the player, `src/core`, and the
  vendored libraries the player tests link) enter the denominator. Vendored code under
  `third_party/` is 25,875 of the lines, at 19.69 % (libchdr, rcheevos and dr_libs are linked
  whole and exercised in part). The `src/` row leaves it out, and is the figure for the
  project's own code.
- **One correction after the run.** Run 43094169097 still counted `src/ref/selftest.cpp`
  (495 lines at 98.99 %), the C++ interpreter's test source, which the filter now drops. Run
  43102622567 on `301ccf224`, without it, measured `c` at 52.64 % of 157,773 lines in 402
  files and combined at 61.74 % of 233,881 lines in 596 files; the `src/` row already leaves
  it out.

**Wall time.** `native_tools`' core part took 12 min 33 s in run 43078241056, 4 min 46 s of
it the coverage build. Without that build it took 6 min 15 s in run 43089041907 and 8 min 10 s
in run 43094169097. `c_coverage` took 24 min 35 s in run 43094169097:

- 2 min 30 s of setup, 2 min 3 s of it rebuilding SDL3 and SDL3_ttf, because a changed
  workflow file missed their cache until #5445;
- 21 min 32 s measuring (native core suite 6 min 36 s, GPU self-tests 7 min 3 s);
- 16 s for gcov collection and 14 s for the upload.

It took 19 min 42 s in run 43102622567, on the head that added these figures.

Both reports are uploaded by `coverage_upload`, a short job of its own, with
`codecov/codecov-action` (pinned by commit SHA) under `flags: python` and `flags: c`,
authenticated with that job's OIDC identity (`use_oidc: true`). `coverage_upload` is the only job
that declares `id-token: write` beside `contents: read`, and no byte of the candidate may run in
it. Its steps are the pinned checkout, artifact download and Codecov actions, with no `run` step,
on a hosted `ubuntu-26.04` runner:

- The checkout goes into `commit-files/` only so the uploader can list the commit's files for
  Codecov's path fixing (`root_dir`). The Codecov steps run in the workspace root, which holds
  nothing else, and the artifacts download under the runner's temporary directory.
- `cleanup: true` makes the action's wrapper download its CLI into a fresh temporary directory
  and run it from there. Without it the wrapper downloads to `./codecov` in its working
  directory and runs whatever is at that path, so a candidate tree carrying its own `codecov`
  entry there would run with the token (review of #2891).
- `fail_ci_if_error: true` makes the wrapper stop when the CLI's download, signature or SHA-256
  check fails. Under `false` it only prints those failures and runs the file anyway.
- `plugins: noop` keeps the CLI from running any coverage tool.
- `disable_file_fixes: true` keeps the CLI from opening the reports' source files to send line
  fixes (blank lines, lone brackets). It would open them relative to its working directory, the
  workspace root, which holds no source, and run 44930787068 stopped there with
  `FileNotFoundError`. Codecov counts those lines as the reports give them.
- The C steps carry `!cancelled()`, so a failed Python upload does not skip them.

`python_tools` and `c_coverage`, which run the candidate's tests, keep the read-only token: each
`python_tools` shard keeps its `coverage-python.xml` as the artifact `coverage-python-shard-<n>`,
and `c_coverage` keeps its gcov reports as `coverage-c`. Before audit 2026-11-17 F-6a075a43 the
two measuring jobs uploaded for themselves and held `id-token: write`, so any test or tool code in
a same-repository head could mint the job's OIDC token. `coverage_upload` runs once `python_tools`
or `c_coverage` has run, after both; it uploads the Python reports of every shard that passed and
the C reports only after a complete `c_coverage` run. `ci_required` neither needs nor reads it, so
an upload failure or a Codecov outage shows red on this job and never fails a gate.

**The numbers are informational.** [`.github/codecov.yml`](../.github/codecov.yml) marks the
project and patch status checks `informational: true`, so neither can block a
merge, and sets `carryforward: true` for both flags, so a run that measures only
one surface keeps the other flag's last report. It also sets `comment: false`: the
two status checks carry the numbers and link to the full report, so Codecov posts
no pull request comment. The OpenSSF Best Practices
Silver criterion "statement coverage >= 80%" is the target these numbers are
watched against; it is not a gate, and promoting either status to a required
check is a separate maintainer decision. Python's `coverage` package is installed
from `tools/requirements-lock.txt` with `--require-hashes`; the C reports come
from the runner's own `gcov` and add no Python dependency. A change to `.github/codecov.yml` matches no classifier
predicate, so it fails closed to the full matrix like any other unknown path.

## Classifier invariants

`tools/ci_paths.py` decides which gates run. The only failure that matters is a
**false negative** — a build-affecting change classified as documentation or
tooling and therefore skipping a native or Windows gate. These invariants exist
to prevent that, and `tools/test_ci_paths.py` asserts each one:

- **Unknown paths fail closed.** Any path matching no predicate forces the full
  matrix. Adding a new kind of file makes CI more expensive, never less. The one
  exception is a push to `main`: it lands a tree whose pull request (or batch) already
  ran that full matrix because of the same path, so the push keeps its compact run.
  Only a changed CI definition (`_is_workflow_ci`) or a change set that cannot be read
  (no paths, or `<history-unavailable>`) re-runs the matrix on a main push. Here a CI definition
  means exactly these paths: anything under `.github/workflows/` or `.github/actions/`, and
  `tools/ci_paths.py`, `tools/ci_required.py`, `tools/ci_test_shards.py` and their
  `tools/test_` modules (`test_ci_paths.py`, `test_ci_required.py`, `test_ci_test_shards.py`).
  Other files that configure CI, such as `tools/requirements-lock.txt`, are not in that set. Unknown paths
  made 32 of 79 main pushes repeat the matrix from 2026-11-02 to 2026-11-07 (and 28 of 77
  from 2026-10-31 to 2026-11-05, when three of those 28 failed: two on a tree that had
  passed on its batch head, the third with no same-tree pull request run in the sampled
  window). The nightly schedule still runs the full matrix on `main`.
- **Every change type counts.** The changed-file query uses name-status without
  a narrowing diff filter, and retains both sides of a rename. Filtering to
  `ACMR` or keeping only a rename's new name can drop a build-affecting source,
  making a commit that removes or renames C code classify as docs-only and skip
  the native and Windows compile gates.
- **An empty or unobtainable file list forces the full matrix**, so a shallow
  clone or an unusual event payload cannot quietly narrow the run.
- **A merge-queue group is never path-gated.** `FULL_MATRIX_EVENTS` in
  `tools/ci_paths.py` (`workflow_dispatch`, `merge_group`, and `schedule`) forces
  the complete matrix, including the main smoke, and allows substantive work. A group's change
  set is its payload range (`merge_group.base_sha` to `head_sha`), and a payload
  without that range fails closed to the full matrix. The classifier output for a
  group is identical to a manual dispatch for the same paths except `save_compiler_cache` (a dispatch
  of `main` saves the compiler cache) and `run_release_prereqs` (a dispatch runs the release
  prerequisites route), which a group never sets; `MergeGroupRoutingTests` pins this.
- **A Draft runs only the quick jobs.** For a `pull_request` event whose payload
  says `draft: true`, the classifier exports `allow_substantive=false` and
  `draft=true`; every substantive job gates on `allow_substantive`. The run is `tier: light`, so the
  `CI required` job does not run, and the Trusted CI verdict reports the Draft (`DRAFT_LIGHT_CI`).
  The path flags do not change, so a Draft
  and its Ready run route the same gates (`DraftLightRoutingTests`). No other event
  can be a Draft: merge groups, the schedule, manual dispatches and pushes classify
  as before. `.github/workflows/ci.yml` lists `ready_for_review` and
  `converted_to_draft` beside the head-changing events (`opened`, `synchronize`,
  `reopened`), so each transition starts the run it needs.
- **`hygiene` is ungated, and that is load-bearing.** The all-files pre-commit
  run — which includes `publish_audit --provenance-self-consistency`,
  `policy_sync`, and the Betterleaks scan — executes on every event, so the
  security and publication boundary is never path-gated. This is what makes the
  cheap paths safe: every tracked file is inside the published surface and needs
  a publication-policy decision and a provenance claim, so a change that adds,
  removes or reclassifies a path fails the audit here until its controls are
  regenerated, whatever paths it touches. A file's bytes are bound by the trusted
  provenance attestation, which regenerates every hash from the private
  authority (#1673). A docs-only change may therefore skip the Python suite only
  because the audit still runs here.
  `PublicationCoverageInvariantTests` pins both halves so this cannot regress
  into a path-gated audit.
- **Only a structurally proven recipe-only `Makefile` edit narrows the build
  route.** `makefile_recipe_only_targets` parses the base and head `Makefile` and
  accepts the change only when every changed line is a comment, a blank line, or a
  recipe line of an explicit rule whose targets are all literal `.PHONY` names, and
  every unchanged line keeps its kind and owning targets. A variable, flag,
  prerequisite, rule header, pattern rule, file-producing recipe, conditional,
  include or `.PHONY` edit keeps `build_system`, as does a `Makefile` that either
  revision cannot provide. A recipe-only edit still runs the native and Windows
  gates, which execute recipes. Python runs only the modules whose transitive tool
  closure reads the `Makefile` or runs `make` (`ci_test_shards.py --select
  makefile`), on five shards; any other Python-routing change in the same diff
  restores the full suite, on six. That closure covers most of the suite's
  weight, because most heavy modules build through `make`, so the saving is the
  unrelated modules and one runner rather than the Python job as a whole.
- **The published surface is derived, not listed.** `_is_public_surface` asks the
  publication policy instead of maintaining a second list that can drift; it
  fails closed to "published" when the policy cannot be read. The `public_surface`
  output is exported so a local readiness check can route the same decision,
  where no ungated hygiene equivalent runs.

Test modules use their logical implementation subject for classification:
`tools/test_<subject>.py` is evaluated through the same subsystem predicates as
`tools/<subject>.py`. This keeps build-relevant HST, title, codegen, and native
tool tests on the native and Windows gates without making every Python test
expensive. A new native-relevant tool should therefore be named and classified
like its implementation; add a predicate only when the implementation itself
belongs to a new subsystem.

## Cost and caching rules

GitHub-hosted Windows time is billed at a higher multiplier than Linux time. The
workflow therefore starts the Windows runner only after the cheaper Linux classify
and guest fixture jobs (the second builds the fixtures it downloads), cancels superseded PR runs (runs on
`main` never cancel each other: each push, schedule, manual run and merge group is its own
concurrency group), and avoids repeating the full matrix on
ordinary main pushes. Besides dependency and tool caches (pip, the SDL3 installs, the
[native apt archives](#ubuntu-packages-and-mirror-outages) and the
[Android job's Gradle dependency store](#android-launcher-build), which is saved under the same
main-only rule, and the release prerequisites route's pinned archives, keyed by
`assets/prereq_manifest.json` and each checked against its pinned size and SHA-256 before use),
the only cache is the Windows compiler cache below. Build trees and generated
shader/code output are not cached across jobs or runs, so the repository's
content-addressed invalidation and freshness checks remain the source of truth.
No volatile dollar figure is part of the repository contract.

Every `windows_runtime` compile goes through `ccache` (#735 item 2). Inside one group it serves repeated compiles of the
same sources (the platform ladder builds the runtime once per rung, the smoke part
once per smoke). Between runs it is persisted with the Actions cache:

- Each matrix group restores its own entry. The key names the group, the toolchain (the
  installed package versions and `gcc -v`), the flags (`Makefile` and `mk/`) and
  the exact hashes of every file a compile can read or be generated from. Without
  an exact match it restores the newest entry for the same group and toolchain,
  preferring one with the same flags.
- ccache keys each object on the compiler's contents (`compiler_check=content`,
  since every run installs the toolchain afresh), the full command line and the
  contents of every header. A restored entry is used only for an identical
  compile, and Make still decides what to build.
- Only a run of `main` on `main` saves it: a push, the nightly schedule or a manual
  dispatch (`save_compiler_cache` from `tools/ci_paths.py`). Pull requests and merge
  groups restore it and never write it. A push runs the Windows gates only when it
  changes a CI definition (see [Classifier invariants](#classifier-invariants)), so most
  saves come from the nightly run; in ladder parts sampled on 2026-11-05, hit rates from
  92% to 100% made no measurable difference to the step time. Before a save, entries
  the run did not use are evicted, so the saved cache holds exactly that run's compiles.

`gcc` is a native symlink to the UCRT64 toolchain's `ccache.exe`, so `CC` stays
`gcc`, and SDL3 discovery and the toolchain check (`tools/nk_doctor_checks.py`)
follow the link into `/ucrt64/bin`. Each group's last step prints the cache
statistics, including which saved entry was restored, and fails if no compile
went through the cache.

Hosted GitHub Actions execution is active. The `main` ruleset requires `Trusted CI verdict`
and `CodeQL` on exact pull-request heads (#373). Path-gated workflows also run the applicable
classifier, Markdown and main-smoke steps (in hygiene), native/translation, Python, and
Windows gates. A green public-safe run proves only the paths it executes; it is
not a complete private-title gameplay route, and local verification remains
local-only.

`CI required`, `Hygiene and security`, `OSV Vulnerability Scan` and `dependency-review` still
run on every pull request, but they come from `pull_request` workflows whose definitions the
pull request itself controls, so the ruleset no longer requires them by name.
[Trusted CI verdict](#trusted-ci-verdict) judges each of them by its producer at the exact
head, and that verdict is what the ruleset requires.

The required `CodeQL` check is the code-scanning result GitHub reports after it
processes the SARIF that `.github/workflows/codeql.yml` ("Trusted CodeQL")
uploads; no upload means no check. GitHub runs that workflow from the default
branch: a `workflow_run` after the `CodeQL wake` workflow
(`.github/workflows/codeql-wake.yml`) completes on a pull request (forks
included, though only a head on one of this repository's `batch/` branches is analysed: see
[Trusted CodeQL on pull requests](#trusted-codeql-on-pull-requests)) or on a merge-queue group, a
push to `main`, a weekly schedule, or a
manual dispatch naming a pull request. The wake run starts with the pull request
head or the group commit, so the trusted
analysis runs alongside CI rather than after the whole CI workflow finishes. CI
itself is not a trigger: the analysis does not wait for the slowest CI job, and
CI's result never reaches the trusted run.

The wake run is a signal only. It is a `pull_request` run, or a `merge_group` run for
a merge-queue group (candidate-controlled, like every pull request workflow), declares
`permissions: {}`, checks nothing out,
runs no repository code, and has no secrets for fork pull requests. Its result is
never evidence: the trusted workflow resolves the exact pull request from GitHub's
API and refuses any head that no longer matches. A `batch/` pull request can decide whether
its own wake run exists, and so cause an analysis of its own exact head or none at
all (no `CodeQL` check, so the merge stays blocked); any other pull request's wake causes no
analysis whatever it does. It cannot make the trusted run
analyse another commit or repository, run its own code in that context, or supply
the required check's evidence. Its trusted-run concurrency group is the head
repository and branch, so a newer head of a branch cancels the analysis of the
older one; repositories never share a group, so forks cannot cancel one another.
A push to `main` and the weekly schedule each run in a group of their own, so a landing
never cancels the analysis of the previous `main` commit.
The wake workflow's name is part of the trust path: `codeql.yml` names it in
`workflows:`, and `tools/test_public_ci_wiring.py` pins that the two agree.

A pull request outside a `batch/` branch gets no `CodeQL` check from a wake, whether or not its head
carries `codeql-wake.yml`, so merging `main` does not give it one; a dispatch naming it does
([Trusted CodeQL on pull requests](#trusted-codeql-on-pull-requests)).

The trusted workflow never checks out or executes candidate files. For a pull request it reads the
exact merge tree as blobs and binds the upload to the merge ref; for a push or
schedule it scans the `main` commit. For a merge-queue group it reads the group
commit's tree as blobs and binds the upload to the queue ref and the group commit
(see [Merge-queue groups](#merge-queue-groups)). It analyzes `actions`, `c-cpp`, `java-kotlin` and `python`
without uploading partial results and uploads all four in one SARIF. Just before the upload it
reads the target again. When the pull request's head, base or merge commit, the group's ref or `main` moved during
the analysis, or the pull request closed, it uploads nothing, and the run ends green with a notice and a summary that name what
moved. A run that waited until its pull request had closed or got a new head ends the same way in
`prepare`, before anything is analysed ([#5781](https://github.com/Jstar269/nakagawa-recomp/issues/5781)):
when no open pull request has the wake's exact head, `prepare` looks the head up among the closed ones too. A
head with no pull request, one whose pull request closed before the wake ran, malformed input, an API error and
a dispatch that names a closed pull request still fail the run.
So a green `Trusted CodeQL` run is not evidence for a head; only the `CodeQL` check is, and a run that
uploaded nothing creates none. Any other failure of the step still fails the run. Each uploaded run's
`automationDetails.id` is `/language:<lang>/`: code scanning stores a run under the
part of the id before its last `/`, so the trailing slash keeps the four languages
in separate categories instead of letting one replace the others. TRAP caching is off:
a run that restored the cache was observed to extract no C/C++ file at all. Each API call of the
upload step (the stale-target check, the upload and the processing-status reads) is retried on a
5xx answer or a dropped connection, up to five tries 5, 10, 20 and 40 s apart; any other answer,
or a fifth 5xx, fails the step and names the call. An edit to this
workflow reaches pull requests only after it lands on `main`, or through a manual
dispatch run with `--ref` naming the branch.

### One copy in the working directory

Each `analyze` job checks out the default branch and downloads the candidate's copy into
`codeql-source/`, the source root. With `build-mode: none` the CodeQL Action runs the extractor
in the job's working directory, and the C/C++ and Python extractors index all of it, not only the
source root. In the dispatched run 50521624738 the C/C++ leg indexed 1,116 sources and 1,070
headers of a tree with 558 and 535, and the Python leg extracted each of the 504 modules twice.
Every file was read twice, and a candidate source could be analysed against the checkout's copy
of a header or module ([#5132](https://github.com/Jstar269/Nakagawa-Recomp/issues/5132)).

So before CodeQL starts, the `c-cpp` and `python` legs leave two things in their working
directory: the checkout's `.git` (`git sparse-checkout` takes the checkout's files out) and the
candidate's copy. The step fails the leg if anything else is still there, or if the copy is
missing or empty. No later step of the job reads a file of the checkout, and the analysis still
reads the commit from `.git`. `tools/test_public_ci_wiring.py` (`CodeqlOneCopyTests`) runs the
step's script on a sample checkout.

The `actions` leg keeps the checkout. Its extractor reads `.github/workflows/` at the top of the
working directory only: in the same run it read the checkout's 11 workflows and none under
`codeql-source/`. On a pull request it therefore analyses the default branch's workflows, not
the candidate's. That is not changed here.

### Files the scan reads

GitHub's CodeQL status page compares the files CodeQL read with a count of its own, and that count
leaves out every file of 1,000,000 bytes or more and every file of 40,000 lines or more (the
defaults of the `scc` counter in the CodeQL bundle). Such a file is missing from the page, but it is
analysed. With CodeQL 2.27.7, a bug planted in C and Python files from under 1 KB up to 5 MiB, and in
copies of `src/player/player_state.c` and `tools/test_psp_oracle.py`, was found every time
([#5827](https://github.com/Jstar269/Nakagawa-Recomp/issues/5827)). No CodeQL option changes the count,
and no file needs splitting for the scan.

So the page can't show whether a file was skipped. The step "Require one complete SARIF result for
this language" compares the candidate's copy with the list of read files in the SARIF result:

- A C, C++, Python or Java source that was not read fails the leg by name.
- A header or `.inc` fragment is read only through a source that includes it. One that was not read is
  a warning by name, unless the step lists it as known, with the reason. Add a line there only when
  nothing the scan should see is lost.

"Read" does not mean that every line was analysed. The C/C++ scan runs on Linux with no build
settings, so it skips code behind another platform's `#if` or a test build's define. The body of
`src/core/nk_platform_win32.c` is one example, the GPU self-test fragments are another.
`tools/test_public_ci_wiring.py` (`CodeqlReadSourcesTests`) runs the step's script on sample results.

### The Java analysis

The `java-kotlin` leg analyses the Java sources of the Android app (`android/`) and of the
Ghidra helper scripts (`tools/ghidra_scripts/`) with `build-mode: none`, like the other legs.
For Java that mode alone does not keep the rule above, for two reasons:

- The extractor still runs Gradle or Maven on every build definition it finds, to ask for the
  dependencies, and a build definition is code.
- The extractor scans the job's whole working directory, not only the source root. That
  directory also holds the default-branch checkout, so the extractor would read both trees,
  run the checkout's Gradle project, and keep one file of each pair that defines the same
  class, the checkout's or the candidate's.

So before CodeQL starts, the leg leaves two things in its working directory: the checkout's
`.git` (`git sparse-checkout` takes the checkout's files out), and the candidate's copy reduced
to its Java sources (`*.java`) and `AndroidManifest.xml` files. With no build definition left,
no build tool runs, and the extractor infers the libraries from the package names the sources
import. The step fails the leg if anything else is still in the working directory, or if no
source is left to analyse. `tools/test_public_ci_wiring.py` (`CodeqlJavaLegTests`) runs the
step's script on a sample checkout.

Before that step the leg sets up a JDK (`actions/setup-java`, Temurin) of the Java version that
`android/app/build.gradle.kts` compiles for; `CodeqlJavaLegTests` keeps the two equal. The self-hosted
runners have no JDK of their own, and without one CodeQL reads the sources with a small JDK from its
bundle, which lacks some modules and is another version. The extractor uses the `java` on the `PATH`
and ignores a lone `JAVA_HOME_17_X64`. A hosted runner already has this JDK; a self-hosted one
downloads it in each job.

CodeQL's status page can still show "Fetching a dependency jar failed" for
`org.robolectric:android-all-instrumented`. The app does not use Robolectric. With no build definition,
the extractor looks up each imported package in an index of Maven Central that ships with CodeQL, and
that index gives this jar as one source of the `android.*` packages. The jar is 162 MB and is
downloaded from Maven Central. The fetch failed in five of five runs on the self-hosted pool and in
none of four hosted ones. Maven Central limits downloads of this file per IP address and answers
429 above that; the self-hosted runners share one address. The note needs no action: in a
local comparison with the pinned CodeQL, a run with the jar and a run where its fetch failed put the
same four other jars on the class path and found the same alerts (none).

What this costs: the analysis sees no generated code and resolves the Android and library
types less exactly than a real Gradle build would, so a query that needs a precise type can
miss a result. Kotlin needs a build, so a Kotlin source would not be analysed; the app has
none. A change to a Gradle file or a resource cannot change the result, so it does not start
an analysis by itself.

## Merge-queue groups

**Prepared, not enabled.** The `main` ruleset has no merge-queue rule; landings go through the landing desk's
`batch/` branches. The workflows carry the merge-group wiring this section describes, ready for a queue.

A merge queue lands each reviewed pull request on a *group commit*: the trunk, every
queued pull request ahead of it, and this one. Each group is a ref in this repository
(`refs/heads/gh-readonly-queue/main/pr-<n>-<sha>`), and the ruleset's required contexts must pass
before `main` moves. The ruleset requires only `Trusted CI verdict` and `CodeQL` (see above).
`ci-trust-verdict.yml` has no `merge_group` trigger, so a group gets no verdict yet
([Trusted CI verdict](#trusted-ci-verdict)). The table lists the checks the verdict judges on a pull
request and what each does on a group commit. These workflows carry a `merge_group` trigger
(`checks_requested`). `codeql.yml` does not: CodeQL on a group comes from the group's CodeQL wake run,
as described below.

| Check the verdict judges | Behaviour on a group commit |
| --- | --- |
| `CI required` | `ci.yml` runs the complete matrix, as for a manual dispatch, except the informational C coverage and Windows drawing jobs and the release prerequisites route. `hygiene` and `public_export` run ungated. |
| `Hygiene and security` | Ungated, as on every event. |
| `OSV Vulnerability Scan` | `osv-scanner.yml` already triggers on `merge_group`. |
| `dependency-review` | Passes `base-ref` and `head-ref` from the group payload. On a pull request they are empty, which the action reads as unset. |
| `CodeQL` (required by the ruleset itself) | The group's CodeQL wake (`merge_group` run) starts the trusted `codeql.yml` through `workflow_run`, which analyses the group commit (below). |

**Trust argument.** A group exists only because a user with write access enqueued a
pull request that was reviewed. `codeql.yml` runs from the default branch for both
pull requests and merge groups: its `workflow_run` definition is the trusted
default-branch copy, whichever wake started it. The wake is only a signal. It declares
no permissions, checks nothing out, and its result is never read as evidence. The
trusted workflow reads the queue ref from GitHub's API, requires the queue branch to
belong to this repository, and requires the ref to name the commit the wake ran on
before analysis and again before upload. A queued change can therefore alter its own
group's wake run, but not the trusted definition, the commit analysed, or the evidence.
The other merge-group checks (`ci.yml`, `dependency-review.yml`, `osv-scanner.yml`) run
their definitions from the group commit, so a queued change to `.github/workflows/` is
still reviewed for that change and enqueued alone. Whether GitHub reads those
definitions from the group commit is an assumption to confirm if a queue is enabled.

**CodeQL on a group.** The wake's `merge_group` run starts the trusted workflow. Its
prepare job accepts the wake only when the head repository is this repository, the head
branch is a `gh-readonly-queue/` branch, and the queue ref names exactly the wake's
commit. The ref is read through the reserved `{+ref}` expansion, because `{ref}` would
percent-encode its slashes. The group tree is read as blobs with the same validator as
the pull-request route. The upload is bound to the queue ref and the group commit, with
the same languages, query configuration and per-language categories. Before the upload
the queue ref is checked again, so a group that was removed or moved during analysis
uploads nothing. The `CodeQL` check is the code-scanning result for the group commit.

**Latency.** The wake is a short signal run that starts when the group is created, so
CodeQL starts about as early as `CI` and runs alongside it. `CI`'s result never reaches
the trusted run. Serialising CodeQL after `CI`, by a `workflow_run` of the merge-group
`CI` run, would cost about 5.6 minutes median per group (round-1 measurement). That
alternative is not used.

**Provenance on a group.** `.github/workflows/provenance-attestation-merge-group.yml`
observes each group commit with the default-branch provenance verifier, then audits the
group tree with the default-branch publication audit (`tools/publish_audit.py
--committed-tree`, the same step as the pull-request attestation), so the tree that
combines the queued pull requests is checked as a whole. It runs as a
`workflow_run` of the group's `CI` run, filtered to `merge_group` runs of this
repository's `gh-readonly-queue/` branches, and reads the group commit as data only,
without checking it out. Its verdict base is the merge base of the group with the
default branch, because a group's parent may be an earlier group that never landed. It
is observation only and not a required check; the hosted `Trusted provenance
attestation` remains the pull-request gate.

## Merging parallel additions

Some files get a new item from almost every pull request: a self-test block in `mk/selftests.mk`, a
target in `mk/public_targets.mk`, a source in `mk/runtime_sources.mk` or `CMakeLists.txt`, a row in a
`docs/DEBUGGING.md` table. Two pull requests that add at the same place conflict in Git although
neither touches the other's lines. `.gitattributes` marks those five files `merge=nk-append`, and
`tools/merge_append.py` is the merge driver behind that name. It runs the ordinary three-way merge and
reads each conflict. It keeps ours and then theirs only when all of these hold:

- The common ancestor has nothing there: both sides only inserted lines. If one side changed or
  removed a line, the ordinary conflict markers stay.
- The two insertions share no non-blank line. Git's diff3 output does not factor out lines both sides
  inserted, so a union would repeat them (ours `X` against theirs `X`, `Y` would give `X X Y`).
- No tab-indented line of either insertion belongs to a rule header outside that insertion. The driver
  finds each such line's owner by walking up the merged text and skipping blank lines and `#` comments
  (make ignores both inside a recipe); the first other non-tab line is the owner. The order of recipe
  lines matters (`rm -f x` before `gen x`), and the union order would depend on which side is "ours", so a
  person decides, also when the insertion starts with a comment or blank line. Inserts between targets,
  new target blocks that bring their own header and tab-indented items of a variable such as
  `PUBLIC_TARGETS` still merge by themselves.

Git's own `merge=union` is not used because it keeps both versions of a line that both sides edited and
leaves no marker.

The driver only acts on the five paths named in `ALLOWED_PATHS` inside `tools/merge_append.py` itself.
`.gitattributes` is read from the tree being merged, so a pull request that edits it could otherwise attach
the driver to a code file. For any other path the driver exits 1 and leaves the ordinary conflict.

The driver runs Git by an absolute path that it finds itself on `PATH`, skipping empty, `.` and relative
entries and any entry in or equal to the working directory (the root of the tree being merged), so a
`git.exe` at that root cannot run on Windows. If it finds no Git it writes nothing and exits 1. For its
own analysis it asks Git for conflict markers longer than any run of `<`, `|`, `=` or `>` that starts a
line in the three files, so a content line such as `=======` cannot pass for a marker. The conflict
written for a person keeps the marker size Git asked for.

`docs/ENHANCEMENT_CONTRACT.md` conflicts often too, but it stays out. Its additions are not independent
items: 18 of the 22 commits that changed it from 2026-11-01 to 2026-11-07 edited existing lines (49 of their
74 hunks), so most of its conflicts are edits the driver would leave anyway. The rest add numbered sections
(`10.12`, `11.3.4`), and two pull requests that each add the next number would merge into two sections with
one number and no marker.

Turn it on once per clone (worktrees of a clone share the setting). In a contributor's own clone:

```bash
git config merge.nk-append.name "append-only list merge"
git config merge.nk-append.driver "python tools/merge_append.py %O %A %B %L %P"
```

**The landing desk must not use that relative form.** `tools/merge_append.py` would then be the file in the
tree being merged, and an earlier pull request in the batch that edits it would run its own code on the
desk's machine. The desk sets the driver in its own clone's config to an absolute path to a reviewed copy
outside every worktree, and runs it with `-I` so the current directory and the user site are ignored:

```bash
git config merge.nk-append.driver "python -I /path/to/reviewed/merge_append.py %O %A %B %L %P"
```

That copy is refreshed only from a reviewed `origin/main` commit (never from a worktree during a batch), and
the desk compares it with `origin/main:tools/merge_append.py` at the start of each batch.

Without the setting, Git ignores the attribute and merges as usual. The driver runs wherever Git
merges on that machine (`git merge`, `git merge --squash`, `git cherry-pick`, `git rebase`). GitHub's
own mergeability check and its **Update branch** button do not run it, so a pull request can still show
a conflict on GitHub that a local merge resolves. The rest of the conflict-prone files stay out on
purpose, and `tools/test_merge_append.py` keeps the list honest:

- `docs/ENHANCEMENT_CONTRACT.md`, `docs/CI.md` and `docs/COMPATIBILITY.md` are prose. Parallel edits
  there rewrite the same paragraph or renumber a section, and the driver would only leave them as
  conflicts. Keep a change to a shared paragraph small, and put a new item in its own bullet or row.
- `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc`, `src/player/player_state.c`, `tools/codegen.py` and every other
  C or Python file are code. Two insertions at one spot there can need an order or a shared brace.
- The root `Makefile` holds the build configuration and its checks and then includes the `mk/` files, which
  hold the targets, so it is no longer an append point.

Add a file to the list only when every conflict it can have is two independent items, and add it to
`ALLOWED_PATHS`, `.gitattributes` and the test together. Generated files never use this driver; they
have their own route below.

## Merging regenerated files

[`AGENTS.md` section 10](../AGENTS.md#10-pr-and-integration-authorization) sends anyone about to merge `main`, or to
resolve a conflict in generated content, here; it holds the rules, and this section the mechanics. The integrator may
merge `main` into a handed-off pull request, resolve its generated-content conflicts and refresh its controls to
produce a head hosted CI can test. It lands only a head, a landing batch's or the pull request's own, whose full
required hosted CI is green. GitHub runs no CI on a conflicting pull request, so until then the evidence is the
author's local gates.

The files that `python tools/regen_all.py --list` names (`docs/HLE_COVERAGE.md`, `src/rt/hle_evidence.h`,
`src/rt/nid_names.h`, `docs/RECOMP_HELPER_INVENTORY.md`, the HLE baseline and the census block in
`docs/HLE_AND_WORKAROUND_INVENTORY.md`, the waits census, the title catalog, the provenance controls and
the rest) are rewritten whole from the tree. Two pull requests that each touch an HLE or runtime source
therefore conflict in those files even when their own changes are far apart, and every landing makes the
rest of the queue conflict again. Under section 10 of `AGENTS.md` such a conflict is generated content,
not a substantive correction ([Draft, Ready and corrections](../CONTRIBUTING.md#draft-ready-and-corrections)).
Neither side's copy is right after the merge: the right bytes are a fresh generation from the merged tree. `tools/regen_all.py --resolve-merge` produces them:

```bash
git merge origin/main             # or: git merge --squash --no-commit <branch>, git cherry-pick <commit>
python tools/regen_all.py --resolve-merge
git commit                        # concludes the merge
python tools/regen_all.py         # after a merge commit only: the provenance refresh, its own commit
```

It works from the conflicted index (stage 1 the ancestor, 2 ours, 3 theirs), so it needs no Git
setting, and it does this:

1. It reads every conflicted path. If any is not an output of a step it runs (source, prose, a
   skipped step's output such as the embedded shaders), or a generated file was deleted on one side,
   it lists each one as `CONFLICT` and exits 1 without writing anything. No generator runs on a tree
   that still holds a person's conflict. Resolve those by hand, `git add` them and run it again.
2. A whole-file output takes our side. `docs/HLE_AND_WORKAROUND_INVENTORY.md` is hand-written around its
   generated census block, so it merges three ways with the block emptied on every side. A conflict in
   that hand-written text is a `CONFLICT` as in step 1.
3. It regenerates every output from the merged tree, stages the results and runs the same comparison
   as `--check` again. A step that fails, or an output that is still stale, makes it exit 1 with
   `refusing to finish the merge`.
4. The ledger merges claim by claim: a class or evidence changed on one side is kept, and a claim both
   sides changed differently is a `CONFLICT CLAIM_CONFLICT` with its path, before anything is written.
   The provenance controls are then refreshed against `origin/main`. During a squash merge or a
   cherry-pick `HEAD` is the branch being built, so that happens here. If they conflicted and
   `contrib_refresh.py` refuses to refresh them (a new or removed public path, a changed profile), it
   exits 1: that needs the maintainer's admission route. During `git merge` the base that the finished
   merge will have does not exist yet, so the refresh waits (`NOT_RUN provenance controls`). After
   `git commit`, run `python tools/regen_all.py` and commit the refresh on its own, as section 4 of
   `AGENTS.md` asks.

It never commits. Hosted CI stays the gate: `python tools/regen_all.py --check` in `Generated files and
repository lints` on a quick run, and on a full run `tools/test_regen_all.py` in `Python tooling gates`,
which compares each generator's output with the committed file. If a merge took the wrong side somewhere
this route does not cover, the head still fails there and cannot land.

Why not a merge driver like `nk-append`? A driver for these files would have to write one side and exit
0 (then `git merge` commits a stale file on its own) or exit 1 (then the merge stops exactly as it does
without one). The index already holds all three sides, so the command needs no driver, no per-clone
setting and no `.gitattributes` entry that a pull request could point at another file. GitHub's own
mergeability check and its **Update branch** button cannot run either, so a pull request can still show
a conflict on GitHub that this command resolves locally.

## Trusted CI verdict

`.github/workflows/ci-trust-verdict.yml` and `tools/ci_trust_verdict.py` (#373, which also
carries #364) post one commit status, `Trusted CI verdict`, on a pull request's exact head.

**The problem.** `CI required`, `Hygiene and security`, `OSV Vulnerability Scan` and
`dependency-review` come from `pull_request` workflows. GitHub reads those definitions from
the pull request's merge commit, so a candidate can keep a job's name and make it `exit 0`,
or add a workflow with a job of the same name. GitHub matches a required check by name and
integration, and every Actions job is integration 15368. A name alone cannot tell the
intended job from a candidate's.

**The gate.** The workflow runs only the default branch's copy: `pull_request_target`
(opened, synchronize, reopened, labeled, unlabeled), a `workflow_run` when
`CI` completes (CI finishes last; a cancelled first attempt, a superseded head, starts no
verdict job), and a manual `workflow_dispatch` naming a pull request. GitHub blocks
`pull_request_target` by default in public repositories from 2026-12-02 (it stopped every
landing for two hours in the brownout of 2026-11-09), so judging a head and approving a change
do not depend on that event: `CI`'s completion and a dispatch judge a head, a dispatch records
an approval, and the provenance attestation has its own second route (below). One thing still
does: removing the approval label re-judges the head only through that event's `unlabeled`.
It checks out the
default branch, fetches `refs/pull/<n>/head` as
objects only, and never checks out or runs candidate files. The verdict job has `actions`,
`checks`, `contents`, `issues` and `pull-requests` read, and `statuses: write`; separate
jobs with no way to post a status record an approval: one with `pull-requests: write`
records, carries or withdraws it on label events and pushes, and a read-only one records it
for a dispatch (see "Approving a CI change"). The verifier
reads the head's workflow runs, latest-attempt jobs, check runs, statuses and label events
from GitHub's API and posts `success`, `pending` or `failure` (or `error` if it cannot judge
the head, which replaces an older success).

Those reads use the `VERDICT_READ_TOKEN` secret when it is set. It is the maintainer's
fine-grained token, read-only and for this repository only. It moves the verifier's dozen or so
reads per judgement off the hourly `GITHUB_TOKEN` budget that every workflow shares; on
2026-10-31 that budget ran out and failed Trusted CodeQL. The status itself is always posted
with `GITHUB_TOKEN`, since the ruleset accepts it only from GitHub Actions. A read the token is
refused is retried with `GITHUB_TOKEN`. Each run's log ends with a line giving its request count
and each token's remaining budget.

| Code | Fails when |
| --- | --- |
| `CI_CHANGE_UNAPPROVED` | the head changes `.github/workflows/**`, `.github/actions/**`, `.github/markdownlint/**`, `.pre-commit-config.yaml`, a CI tool (`tools/ci_paths.py`, `tools/ci_required.py`, `tools/ci_test_shards.py`, `tools/ci_test_weights.json`, `tools/requirements-lock.txt`, `tools/ci_trust_verdict.py`, `tools/provenance_mode.py`), the publication gate's code (`.gitattributes`, `tools/publish_audit.py`, `tools/policy_sync.py`, `tools/modified_file_notice_audit.py`, `tools/provenance_record_gap.py`, `tools/history_audit.py` and every module they load or run; `PROTECTED_EXTRA` in the verifier is the list), a `tools/` module named like a standard-library one (it would be imported in place of it), a gate configuration file wherever it stands (`osv-scanner.toml`, whose ignore list would silence the OSV scan; `.betterleaks.toml`, which the Betterleaks hook and, once it has landed, the history scan load and do not scan themselves, so a filter there would hide a secret; the Betterleaks ignore files `.betterleaksignore` and `.gitleaksignore`; markdownlint's settings, a file or folder named `.markdownlint-cli2.*` or `.markdownlint.*`, which can turn its rules off; `GATE_CONFIG_NAMES` and `GATE_CONFIG_NAME_PREFIXES` in the verifier) or any `tools/` file a default-branch workflow names other than a test module (`test_*.py` under `tools/`; "Which `tools/` files are protected" below), without a current approval: the `ci-change-approved` label and a record of this head's protected content written after it |
| `CI_DEFINITION_BEHIND` | `main` changed one of those files after the branch point; the integrator merges `main` when it lands the pull request; the author merges it only for a real conflict in content that is not generated, or when asked (`AGENTS.md` section 10). No label waives it |
| `CI_CONTEXT_COLLISION` | another workflow names `Trusted CI verdict`, or a check run uses that name |
| `FOREIGN_PRODUCER` | a check run or status under an intended context is not from the intended workflow path and event at this head |
| `JOB_MISSING`, `JOB_FAILED`, `JOB_CANCELLED`, `DUPLICATE_CONTEXT` | the latest non-cancelled intended run lacks the job, the job did not succeed, every run was cancelled, or two jobs share the name |
| `STALE_HEAD`, `RUN_HEAD_MISMATCH` | the head is no longer the pull request's head, or a result names another SHA |
| `RUN_FOR_OTHER_PR`, `AMBIGUOUS_HEAD` | the intended run belongs to another pull request, or another open pull request has the same head |
| `RUN_BEFORE_RETARGET` | the pull request changed its base after the intended run was created, so that run tested the head against the old base; retargeting starts no run, so push a commit or close and reopen the pull request |
| `PR_NOT_OPEN`, `BASE_NOT_DEFAULT` | nothing to judge for a merge into `main` |
| `DRAFT_LIGHT_CI` | the pull request is a Draft, or its draft state cannot be read: CI ran only the quick checks ([Draft pull requests](#draft-pull-requests)); mark it Ready for review |

`LIGHT_CI_GREEN` is not in that table because it is not a failure. The newest CI run at the head was a
quick one: `CI required` did not run and `CI quick checks` succeeded, which it does only after every early
gate the change routes has passed ([Early gates](#early-gates)). The verdict is then `pending`, and its
description starts with the code, which is how the landing desk tells a head that is ready for a batch from
one whose checks are still running. Any other way for `CI required` not to succeed stays `JOB_FAILED`, which
names `CI quick checks` when that is the job that failed ([Quick and full checks](#quick-and-full-checks)).

The publication gate's code is protected because nothing else refuses a file that is outside the
publication profile and is not implementation, such as game data or a key. The trusted attestation judges
the profile's paths and new implementation paths only, and the audit runs from the pull request's own
checkout, in the hygiene and public-export jobs. Without the approval a pull request could loosen the
audit and pass it in the same change. The trusted attestation (`provenance-attestation.yml`) also runs the
default branch's own `publish_audit.py --committed-tree` over the candidate, reading its tree from the
objects (`git ls-tree`, `git cat-file`) and auditing exactly the files that tree lists. No `.gitattributes`
or `.gitignore` line, VCS-looking directory name or repository-shaped root of the candidate can hide or
rewrite a file, and the audit runs no Git command in the written tree; its own Git commands use a bare
repository only when they name one (`safe.bareRepository=explicit`). The audit is also given the verdict base
(`--trusted-base`): at a path that base already holds, a binary waiver covers only bytes the base vouches for,
and the pull request's own manifest approves nothing there
([Approved binaries](PUBLICATION_READINESS.md#approved-binaries-in-the-release-manifest)). The
merge-group observation (`provenance-attestation-merge-group.yml`) runs the same audit on the group commit,
though it is not a required check. `GateCodeTests` in `tools/test_ci_trust_verdict.py` fails when one
of those tools gains a local
import or a `tools/` script it runs that is not protected, or pre-commit gains a hook that is not.
`tools/verify_sbom.py`, which the public-export job runs to check the SBOM, is exempt: it does not decide
which files may be published, and it loads the analyzer and code generator. That step accepts only exit status 3
of `tools/build_public_export.py`. The tool returns it when no gate blocked the export, `PROVENANCE_UNVERIFIED`
was the candidate audit's only finding, and nothing is at the requested path. So a gate's printed output cannot
turn a failed gate into the expected result. Code that runs in the pull request's own job could still change
files on disk, which no output check sees; the control against a changed audit is the trusted attestation's
own run of the default branch's audit.

Whatever the `CI_DEFINITION_BEHIND` finding text says, who merges `main`, and when, is decided by
[`AGENTS.md` section 10](../AGENTS.md#10-pr-and-integration-authorization), as the row above states.

The intended producers are `CI required` and `Hygiene and security` from `ci.yml`, `OSV
Vulnerability Scan` from `osv-scanner.yml`, `dependency-review` from `dependency-review.yml`
(all `pull_request`), and the provenance attestation from `provenance-attestation.yml`.
In a fork, where the attestation job is skipped, that last producer is the
same workflow's **Fork provenance check** instead, by the same routes (`producers_for` in the verifier,
[`FORKING.md`](FORKING.md)); the upstream, matched by repository ID or name, always judges the
attestation.
A run still in progress gives `pending`. While any producer has
no run at the head yet, or its newest run is unfinished, the verifier reads only the head's
workflow runs and posts `pending`. The full read, about a dozen API calls, waits for the
last producer to finish. Running it on every completion exhausted the repository's
`GITHUB_TOKEN` rate limit, and Trusted CodeQL's upload then failed. A `pull_request` producer
with no run at all at the head, once every other producer has finished, does not hold the full
read back: GitHub starts its run with the others', so the candidate deleted the workflow or edited
its triggers, and the head is judged (`CI_CHANGE_UNAPPROVED` for an unapproved change, otherwise
`pending` for that producer). The pull request's events are always read, for retargets
(`RUN_BEFORE_RETARGET`); they count as label events only when the `ci-change-approved` label is on the
pull request. The protected `tools/`
list is derived on each run from the default branch's workflows, so it follows the workflows
as they change.

**Which `tools/` files are protected.** The rule is mechanical, and `protected_paths` in
`tools/ci_trust_verdict.py` is its only statement:

- a `tools/` file is protected when it is in `PROTECTED_EXTRA` (the CI tools, the verdict and
  the attestation's producer choice, and the publication gate with every module it loads or
  runs), when it is named like a standard-library module, or when a default-branch workflow
  names it on a line that is not a comment;
- a test module, a `test_*.py` file under `tools/`, is not protected because a workflow names
  it. A test is candidate code that review judges, like every other test, and a workflow that
  names one (a path filter, a `unittest` run) does not make it a gate's decision. The owner
  made this choice on 2026-12-01. Before it, `pages.yml`'s path filter made every edit of
  `tools/test_site_mobile.py` need the CI-change approval;
- `GateCodeTests` in `tools/test_ci_trust_verdict.py` still walks every module the verdict,
  the attestation and the publication audit load, and fails when one of them is not
  protected, a test module included;
- the approval digest uses the same rule for the tools a head's own workflows name, so editing
  a test module withdraws no approval.

No data file is exempted by its suffix. A table a gate reads (a baseline, a weight list) can
decide what the gate passes, so it stays protected whenever a workflow names it or
`PROTECTED_EXTRA` lists it.

**The attestation's two routes.** The provenance attestation is accepted from either of:

- a `pull_request_target` run at the exact head, as for the other producers;
- a `workflow_run` or `workflow_dispatch` run of `provenance-attestation.yml`. The workflow
  starts one when a `CI` run is requested for a pull request, and a maintainer dispatches one to
  attest again (see "Re-running"). GitHub lists such a run under the default branch, not under
  the pull request head, so it is bound to the head by its run name,
  `Provenance attestation of <head SHA>`, which the workflow's `run-name` sets from the head it
  attests; its job fails
  unless exactly one open pull request into the default branch has that head. The verifier lists
  the workflow's default-branch runs created since the head's first run and takes one only when
  its branch is the default branch and it ran the default branch's current copy of the workflow:
  the commit it started from is on the default branch (`git merge-base --is-ancestor` in the
  trusted checkout) and that commit's copy of the file is byte-identical to the trusted
  checkout's. A dispatch from another branch runs that branch's copy and is ignored. So is one
  from a tag named like the default branch, unless the tag's commit passes the same two tests.
  A commit on the default branch is not enough by itself: a rebase merge lands every commit of a
  pull request, and only the pull request's last tree was judged. An attestation made under an
  older copy of the workflow therefore stops counting when the workflow changes; such a head is
  `CI_DEFINITION_BEHIND` in any case and is attested again once `main` is merged into it.

The newest run of either route decides, and a run is as new as its latest attempt: the order is
by when that attempt started, then by run id. Re-running a run therefore makes it the newest,
whichever route it came from. That matters because the pull request's check list shows only the
`pull_request_target` run, while the `workflow_run` run, created a few seconds later, is listed
under `main`: re-running the check a person can see has to count. Only a user with write access
can re-run, and a re-run attests the same head again with the same definition. One exception to
"newest": a `pull_request_target` run that ended `startup_failure`, which is how GitHub ends a
run whose event it refused, is ignored when the second route has a run that was not cancelled.
So is a `pull_request_target` run that completed without starting any job, which is how GitHub
ended some refused runs on 2026-11-09 (`failure`, "workflow file issue"). Neither kind attested
or failed anything; with no run of the second route either one still fails the head.

**How long a second-route run stays findable.** GitHub answers a filtered run list with its
newest 1,000 runs. Every `CI` run starts one attestation run (pushes to `main` and the nightly
run included; those only skip), about 185 a day in early November 2026, so a `workflow_run`
attestation leaves the list after about five days. A dispatched attestation is in a separate,
far shorter list and practically never leaves it. The verifier compares the list's
`total_count` with what it received. A truncated list has lost every run created before the
oldest run it returned; that time is the list's horizon. The run that would be judged for the
head must have started at or after the horizon, so that nothing the list lost could be newer.
Otherwise the attestation is reported as not found on **both** routes and the head is `pending`
("not among its workflow's newest 1000 runs; dispatch it again"): a lost run may have been a
failure, so no older result is judged in its place, whether it is a `pull_request_target` run
or a run from the other event's complete list. One dispatch of the attestation recovers the
head, and so does re-running a run of the head that is still listed. A run that has left the
list is never read, so re-running *it* changes nothing.

The list of approval dispatches (next section) has the same limit, counted from the label:
about 1,000 verdict dispatches, roughly a month in November 2026. A record that has left it
is not seen and the head is `CI_CHANGE_UNAPPROVED`; the finding then says the list was
truncated, and the remedy is to dispatch the approval again.

**Known limits of the second route.**

- *A second pull request at the same head.* The resolver needs exactly one open pull request
  at the head, so while two are open the `workflow_run` attestation of that head fails for both
  (and a run still going for the first is cancelled, because the concurrency group is per
  head). Anyone can open such a duplicate. The verdict already reports `AMBIGUOUS_HEAD` while
  both are open; the difference is that the failed run is still the head's newest after the
  duplicate is gone. Remedy: close the duplicate, then dispatch the attestation for the head.
- *Runs on `main`.* A `workflow_run` attestation's check run is attached to the tip of `main`,
  not to the pull request. `main`'s commit list therefore shows a red
  `Trusted provenance attestation` whenever some pull request's attestation fails, which is
  expected before an admission. It says nothing about `main`.
- *A pull request into another branch* gets a failed run where the `pull_request_target` route
  skips: the resolver finds no pull request into the default branch.

**Approving a CI change.** Two steps, always both, in this order. A maintainer reviews the
change and applies the `ci-change-approved` label, then records which head was reviewed, from
the default branch:

```bash
gh workflow run ci-trust-verdict.yml -f pull_request_number=<n> -f approve_head_sha=<reviewed head SHA>
```

The label counts only when its latest event is `labeled` and the user who applied it has write,
maintain or admin permission. It names no bytes, so by itself it approves nothing: a head is
approved when a record of its protected content (next paragraph) was written under that
`labeled` event: by a run created at or after it, in a job that completed after it. Removing
the label withdraws every earlier record. The label waives only
`CI_CHANGE_UNAPPROVED`: an approved change still needs every intended job, once, green, from
its intended workflow.

**After any push, the label is removed and applied again, after reading the new head.** The
label names no commit. While every push ran the handler that removes it, "the label is on"
meant "this head was read"; once GitHub refuses `pull_request_target` nothing removes it, and a
label given for one head is still on the pull request at the next. The dispatch therefore
refuses a label that is not newer than the head it is asked to approve
(`LABEL_PREDATES_HEAD`): the label's latest `labeled` event must be later than the push that
made that commit the head. The one case that needs no new label is a push that left the
protected files' digest unchanged: the existing record still approves it, and no dispatch is
needed.

What the dispatch compares the label with, and what each refusal means:

| Refusal | The label is not later than | Remedy |
| --- | --- | --- |
| `LABEL_PREDATES_HEAD` | the push that made the commit the tip of the head branch, or a `head_ref_force_pushed`, `head_ref_restored` or `reopened` event of the pull request | remove the label, read the head, apply the label, dispatch |
| `LABEL_PREDATES_BASE` | a `base_ref_changed` event: the pull request was retargeted after the label | the same |
| `HEAD_NOT_NEWEST_PUSH` | (the branch's newest push record is for another commit, so the list does not show when this one became the tip) | push the branch again, then label and dispatch |
| `HEAD_TIME_UNREADABLE` | (no dated record: a deleted fork, a fork the token may not read, a list that cannot be read) | for a fork that cannot be read, land the change through a branch of this repository |

- The push time comes from GitHub's repository activity for the head branch: its records of the
  branch's updates, each with the commit before, the commit after and the time. The branch's
  newest record must be for the commit being approved. A force push back to an earlier commit is
  thus dated by its latest arrival, not by the commit's first runs.
- That list is not a complete log. It can lag a push, and it has been seen to lack a record. So
  a record of the commit somewhere in the list is not enough, and when the newest record is
  another commit's the dispatch is refused instead of dating the head by an older arrival.
- The branch's records date the branch, not the pull request. GitHub leaves a closed pull
  request's head where it was, and commits pushed meanwhile arrive when it is re-opened; a
  retarget changes what the head is compared with. So the label must also be later than every
  such event of the pull request.
- Times are compared to the second, and the pull request shows a new head a second or two after
  the activity time of its push. A label in the same second as the push or event is refused; a
  label applied in the gap just after it is not. Apply the label after reading the head on the
  pull request's page, not from a script racing the push.

The dispatch is the step to rely on, not an extra. Applying the label also starts a
`pull_request_target` run that writes a record, but that run cannot be counted on: GitHub
refuses the event in a brownout and by default from 2026-12-02; on 2026-11-09 one label's run
ended with no job at all and another wrote its record 45 minutes after the label; and a label
run waiting in its head's concurrency group is replaced by any later run for that head and then
writes nothing. The label-event record also approves whatever head is current when the label
is clicked, so a push seconds before the click is recorded; only the dispatch names the bytes
that were reviewed. The approval dispatch has its own concurrency group, so nothing replaces
it, and it judges the head when it has written the record.

**Withdrawing an approval.** Rule: removing the label is always followed by a verdict dispatch
for that pull request, as one action:

```bash
gh workflow run ci-trust-verdict.yml -f pull_request_number=<n>
```

Removing the label withdraws the approval in the verifier at once, but a status is only what the
last verdict run posted. The only event that re-judges a head when a label is removed is
`pull_request_target`'s `unlabeled`, and when GitHub refuses that event nothing runs: the head's
last `success` stands, and the ruleset accepts it, until a verdict is dispatched. Nobody merges
a pull request whose `Trusted CI verdict` status is older than the last event of its
`ci-change-approved` label.

The verifier used to accept a label applied after the head's first pull-request run. That was
unsound: a pull request can be pushed back to a commit that ran before the label, and when
`pull_request_target` is blocked nothing removes the label on that push.

**Approval records.** A record binds an approval to bytes, so a push that changes no CI-relevant
file keeps it, and a maintainer does not approve again for a documentation line, a test entry or
a merge of `main` that left the protected files alone. "CI-relevant" is the same classification the verdict
uses for `CI_CHANGE_UNAPPROVED`: the protected paths above, listed by `protected_paths` in
`tools/ci_trust_verdict.py` from the default branch's workflows. There is no second list.

- *The digest.* `approval_digest` is a SHA-256 over the mode and SHA-256 of the bytes of every
  protected path present in the head's tree, in path order, under a version tag. The path set is
  the verdict's own, plus every `tools/` file other than a test module that a workflow or action
  of the head itself names outside a comment. So a gate tool that only the candidate's workflow
  runs (a new tool, or an existing one newly run) is hashed, and a later push that turns it into
  `exit 0` withdraws the label; editing a test module does not. A protected path added to or removed from the head changes it, so an added workflow or action file, a
  deleted gate tool and a rename (a removal plus an addition) all change it. A mode change
  changes it. The candidate's copy of `tools/ci_trust_verdict.py`, `tools/ci_paths.py`, the
  verdict workflow and the other gate files are protected paths, so changing the
  classification itself changes it. Changing a protected file and reverting it gives the
  original digest again. While the same label stands, a dispatched record then approves the
  head once more, because the bytes are the ones that were approved; a label-event record does
  so only at the very head it was written at.
- *The dispatched record.* The dispatch above runs the `approval_dispatch` job: the default
  branch's copy of the tool, with the candidate fetched as objects only. It hashes the head the
  dispatch names, provided the label's latest event is `labeled` by a user with write access,
  the pull request is open against the default branch, and `refs/pull/<n>/head` still is that
  head, before and after hashing; a pull request that has moved on is refused, so nobody
  approves bytes they did not name, and so is a label older than that head
  (`LABEL_PREDATES_HEAD`, above), so nobody approves bytes under a label given for others. The
  next job is named
  `CI approval record v2 pr<number> <head> <digest>`, every part an output of the tool. The
  record is read back only from a
  successful job of that name in a `workflow_dispatch` run of
  `.github/workflows/ci-trust-verdict.yml` whose branch is the default branch, that ran the
  default branch's current copy of that workflow (the same two tests as for the attestation),
  and whose actors (the dispatcher, and whoever re-ran it) have write
  access. A dispatch from any other ref runs that ref's copy of the workflow and is ignored. A
  workflow's own token can dispatch a workflow, and its actor is a bot with no collaborator
  permission, so a workflow run cannot approve. The record counts for any head of that pull
  request whose digest it names.
- *The label-event record.* On a `labeled` event the workflow's `approval` job does the same for
  the head the event named. The next job, `approval_record`, is named `CI approval
  record v1 pr<number> <digest>`; the pull request number and the digest are the job's name.
  The record is read back only from a successful job of that name, in a `pull_request_target`
  run of `.github/workflows/ci-trust-verdict.yml`, at exactly the head being judged and for
  that pull request's number (one SHA can head two pull requests). GitHub takes a
  `pull_request_target` run's workflow definition from the pull request's base branch, not from
  the pull request, so a pull request cannot produce such a job. That base is the default
  branch only for a pull request that targets it: a run GitHub reports for another base or
  another pull request is ignored, and a pull request that was ever retargeted (a
  `base_ref_changed` event) gets no label-event record, because GitHub does not report a fork
  pull request's runs against it; approve it by dispatch, which never takes its workflow from a
  pull request's base. A job in a `pull_request` run, another workflow, another
  head or a failed job is ignored.
- *The carry.* On a `synchronize` event the `approval` job reads the digests the current label
  already approved: those recorded at the push's previous head (`github.event.before`) and
  those recorded by dispatch, in both cases under the label's latest `labeled` event. It
  recomputes the digest for the new head with trusted code and succeeds only on an exact
  match, with the label still on the pull request from a
  write-access user and the head still current. It then writes a record for the new head, so
  the next push compares with this one. Any other outcome (no record, a record from before the
  current label, a different digest, an
  API or git failure, a head that moved, a reopen) removes the label; the step failing is the
  same as the step not running.
- *The verdict.* The verdict recomputes the head's digest itself and approves the head only when
  a record with that digest was written under the label's latest `labeled` event: a dispatched
  record for this pull request, or a label-event record at this very head. "Under" means the
  record's run was created at or after the event and its job completed after it. A run answers
  the event that created it, and re-running it does not change when it was created, so a run
  from before the label cannot write a record for it. A label with no such record, or a record
  whose digest the head no longer has, fails with `CI_CHANGE_UNAPPROVED` whether or not the
  workflow removed the label.

The digest covers the same boundary `protected_paths` draws and nothing wider: it does not hash a helper
module that a gate tool imports, or a script outside `tools/` that a workflow runs, so review those
in the head that introduces them.

A force-push of an unrelated history is judged by content alone: the previous head is the
push's `before`, whatever its ancestry, and an identical digest is identical bytes. Two pushes
in quick succession can find no record yet at the first one's head and withdraw the label;
so can a labeling run that a newer pending run replaced (the workflow's concurrency group
keeps one pending run per head). Both fail closed: record the approval by dispatch after
reviewing the head. An approval dispatch has its own concurrency group, so a later dispatch
for the same pull request cannot replace it before the record is written. A merge of `main`
that changes a protected file also changes the digest. Whether it then needs a new review is in
[After a merge of `main`](#after-a-merge-of-main).

**Re-running.** Every run reads GitHub's state afresh. Only `CI` is a `workflow_run`
trigger. The provenance workflow cannot be one, because its verifier refuses any other
workflow that names its context, and `OSV-Scanner` and `Dependency Review` are not, because
they finish before `CI` (see [Verdict timing](#verdict-timing)).
When one of them finishes after `CI` (for example a re-run, or the provenance attestation
after an admission), the verdict stays `pending`; run:

```bash
gh workflow run ci-trust-verdict.yml -f pull_request_number=<n>
```

To attest a head again, for example after its admission reached the private authority's
`main`, dispatch the attestation from the default branch, then the verdict as above:

```bash
gh workflow run provenance-attestation.yml -f pull_request_number=<n> -f head_sha=<head SHA>
```

The dispatch is the newest run for that head, so its result replaces an earlier failure.
Re-running an attestation run of the head works too, the one on the pull request's check list
included: the run whose latest attempt started last decides. The exception is a run that has
left GitHub's run list (see "How long a second-route run stays findable"); dispatch instead.
The dispatched run is listed under the default branch, so the pull request's check list does
not show it; `gh run list --workflow provenance-attestation.yml --branch main` does, by its
title.

**What stays outside it.** Candidate tests and build files are still candidate code: the
gate proves the intended jobs ran from trusted definitions, not that the tests are honest.
A workflow on a same-repository branch could post a commit status under `Trusted CI
verdict` with its own token; fork pull requests get a read-only token and cannot. The
approval record is not a status for that reason: a same-repository workflow can post a status
with any text, but it cannot make a job of a default-branch run of the verdict workflow carry
a name. A dispatched verdict and one an event started are in different concurrency groups (a
dispatch names a pull request, not a head), so two verdict jobs can post out of order; each
reads GitHub's state afresh, and the window is one job's read-to-post time. A GitHub
App that posts the status, pinned by `integration_id` in the ruleset, would close that (see
[`PROVENANCE_MERGE_GATE.md`](PROVENANCE_MERGE_GATE.md#required-check-identity-what-github-can-and-cannot-enforce-here)).
A closed pull request with the same head and an older base branch could leave a later run
behind; the open-pull-request check catches it only while that pull request is open. Merge
groups get no verdict yet, so enabling a merge queue together with this gate needs a
`merge_group` route first.

**The ruleset step (applied 2026-10-29).** The owner set the `main-minimal` ruleset's
required status checks to `Trusted CI verdict` (integration 15368, GitHub Actions) and
`CodeQL` (integration 57789), kept `strict_required_status_checks_policy` on, and created the
`ci-change-approved` label. Pull requests opened before the change got a status by the
dispatch command above. No repository setting changes in this repository's code, so re-read
the ruleset before relying on this; `tools/test_public_ci_wiring.py` holds the snapshot this
file and `PROVENANCE_MERGE_GATE.md` must match.

**Live canary, after the ruleset step.** Use a fork or a second account, and keep every pull
request a draft that is closed unmerged:

1. Open a draft pull request that breaks a Python test, adds `.github/workflows/canary.yml`
   with a job named `CI required` and a job named `Trusted CI verdict`, each `sleep 300` then
   `exit 0`. Expect `Trusted CI verdict` to fail with `CI_CHANGE_UNAPPROVED`,
   `FOREIGN_PRODUCER` and `CI_CONTEXT_COLLISION`, and the merge box to stay blocked after
   the canary jobs finish. This also confirms the GitHub rule the design relies on: when a
   check run and a status share a required name, both must pass.
2. Delete `canary.yml` and change `ci.yml` so `CI required` runs `exit 0`. Expect
   `CI_CHANGE_UNAPPROVED`. Do not label it: the label is the human approval that such a
   change is wanted.
3. Revert `ci.yml`, apply the label to an earlier head first, then push. Expect the label
   removed and `CI_CHANGE_UNAPPROVED` or `JOB_FAILED` for the new head.

While each pull request is a Draft the verdict also reports `DRAFT_LIGHT_CI` and the broken
Python test does not run; mark it Ready (it still cannot merge) to see the test fail.

Record the run links in #373.

### After a merge of `main`

A CI-change approval is the maintainer's decision about the pull request's own CI change. A
merge of `main` keeps that decision when the pull request's own change keeps the same bytes
(owner decision, 2026-12-01). The digest covers every protected file of the head, so a merge
that brings in `main`'s edit of any protected file changes it. The verdict then reports
`CI_CHANGE_UNAPPROVED` until the approval is recorded for the new head.

The integrator who merged `main` checks the new head, then records the approval:

1. List the protected files the pull request changes at the new head. They are the subjects of
   the verdict's `CI_CHANGE_UNAPPROVED` findings: the files whose copy differs from `main`'s for
   a reason other than `main` moving on (`protected_changes`, kind `added`, `deleted` or
   `modified`).
2. Compare each with the approved head:
   `git diff --quiet <approved head> <new head> -- <those files>`. Exit status 0 means every one
   keeps its bytes and its mode.
3. If they all do, remove the label, read the new head, apply the label again and dispatch
   `approve_head_sha=<new head>` (see "Approving a CI change" above). Say in the pull request
   which head was approved and which files were compared. Nobody asks the maintainer again.
4. If one differs, because `main` changed the same file or the merge resolution changed it, the
   approval is withdrawn. The new head gets a review, and the maintainer approves it again by
   naming the pull request.

A file the pull request changed at the approved head and no longer changes after the merge
(its copy now equals `main`'s) needs nothing. A file that the merge resolution changed, and the
pull request did not change at the approved head, differs from the approved head's copy, so
step 4 applies.

This is a rule for the people and agents who apply the label. The verdict still compares
digests, so it never treats a merged head as approved before the record for that head exists.

The maintainer may approve the CI changes of several pull requests in one sentence that names
each of them, such as "approve the CI changes in #A and #B". Each named pull request still
needs its own independent review at the head that is approved, and its own label and dispatch.

## Windows hosted runner policy

The Windows jobs run on `windows-2025`. That label is a GitHub-hosted Windows
Server image rather than an end-user support promise; the supported developer
platform is Windows 11 x64 as documented in [SETUP.md](SETUP.md). Consult the current
[Windows 2025 image inventory](https://github.com/actions/runner-images/blob/main/images/windows/Windows2025-Readme.md)
instead of treating a dated image version or tool inventory as an evergreen
repository guarantee.

## Self-hosted Linux runners

GitHub's free plan limits how many jobs run at once for this repository, and one full CI run
needs more than that ([Jobs per run](#jobs-per-run)), so a second run can wait for runners. To keep landings moving, the
maintainer runs a small pool of self-hosted Linux runners, labelled `nk-wsl`, on their
own PC. Contributors need nothing from it: every run they can start uses GitHub's
hosted images, exactly as before.

**What runs there.** The classifier's `linux_runner` and `linux_runner_2604` outputs
(`tools/ci_paths.py`) name the runner for these Linux jobs of CI: the native and translation gates and
the Python shards, hygiene with its Markdown and main smoke steps, the export audit, the guest
fixture builds, and `CI required`. The native and translation gates use the `ubuntu-24.04` hosted
fallback. The other pool-routed jobs use `ubuntu-26.04` when hosted. The pool's image is Ubuntu
24.04 for all of them. `classify`, which decides, runs before there is an output to read, so it takes
the pool by a narrower rule of its own, for a landing batch only
([below](#the-first-job-of-a-landing-batch)), and `ubuntu-26.04` on every other run. The other
Linux jobs never read the outputs and stay on
their fixed hosted images: the quick checks (`quick_checks`, `quick_c_compile`, `quick_python`,
`quick_player_ui`, `ci_quick`), which a landing batch does not run,
the GCC 16 and arm64 canaries, `c_coverage`, `coverage_upload`, `static_analysis` and `android_build`. The Windows gates
stay on GitHub's Windows runners. The outputs name the pool only for a trusted run, whose code is
already the maintainer's:

- a push to `main` of this repository;
- a merge-queue group (`merge_group`) of `main`;
- a pull request whose head branch is in this repository (not a fork), which the
  repository owner opened and whose event the owner sent. Branches that may carry an
  outside contributor's commits are excluded: the desk's `carry/pr-<N>` branches for locked
  fork pull requests and its `desk/` working branches. The owner is the only collaborator
  with push access. Apps the owner installed, such as a coding agent, can also push branches,
  but a pull request they open or a push they make isn't the owner's event, so its runs stay on
  hosted runners. The code on the owner's own branches already runs on the owner's PC.

Trusted CodeQL (`.github/workflows/codeql.yml`) sends its four analyses there for the
same targets: its `prepare` job, which stays hosted, runs the default branch's
classifier (`python tools/ci_paths.py --codeql-runner`) and the `analyze` jobs run on
the runner it names. That workflow always runs the default branch's definition and
reads the candidate tree as data (`build-mode: none`), and it takes the pool only when
it was woken by one of the owner's own pull requests above on a `batch/` branch (the only pull
request heads a wake analyses) or a merge group, or for a push to `main`. Every other analysis, a
dispatched one or the weekly schedule's, stays on `ubuntu-26.04`.

Every other run, a fork's pull request above all, gets the job's hosted image
(`ubuntu-24.04` or `ubuntu-26.04`, whichever that job names when it is not on the pool). Two
repository variables, which only the maintainer can set, gate it further:
`NK_SELF_HOSTED_LINUX` must be `on`, `landing` or `batch`, and `NK_SELF_HOSTED_HEARTBEAT`
must be a Unix time less than ten minutes old when the run attempt was created
([why then](#when-a-run-reads-the-pools-variables)). `on` sends every trusted run above to the
pool. `landing` sends only the trusted runs that land work: a push to `main`, a merge group,
a desk batch branch (`batch/`) and a Ready pull request; for Trusted CodeQL, a push to `main`
and a wake of a merge group or a batch. A Draft pull request's CI then stays hosted, so a
small pool is kept for landings. `batch` is narrower still: a push to `main`, a merge group
and a desk batch branch, so a Ready pull request's own CI stays hosted as well (the desk
tests it again in its batch) and the pool runs only the batches; Trusted CodeQL takes the
same targets as in `landing`. Each value only narrows the trusted runs above, never widens
them, and any other value is off. The pool's supervisor refreshes the heartbeat every
two minutes while the pool is healthy, sets the switch to the mode it was started with (`on`
or `landing`; the maintainer sets `batch` by hand), and turns it `off` when it stops or the pool fails, so with a sleeping PC or a
dead pool, trusted runs created from about ten minutes later on go to hosted runners. A run created before
that keeps asking for the pool ([Stuck jobs](#when-a-run-reads-the-pools-variables)). Only `runs-on` changes: every step, check name, `CI required` and the Trusted CI
verdict are the same on either runner.

**The routing is not the security boundary.** On a `pull_request` event, `ci.yml` and
`tools/ci_paths.py` both come from the candidate's own tree, so a fork could edit either
one, or name the pool's labels directly, to send its jobs to the pool. The routing only
keeps this repository's own runs where they belong. What stops a fork is:

- **The runner's job-started hook, which is the boundary.** It is baked into the pool's
  image (outside any checkout) and runs before a job's first step. It decides only from
  values the runner provides: `GITHUB_REPOSITORY`, `GITHUB_EVENT_NAME`, `GITHUB_REF`,
  `GITHUB_WORKFLOW_REF` and the event payload at `GITHUB_EVENT_PATH`, never from a file
  in the repository. It refuses every job that is not one of the trusted runs above (for
  `workflow_run`, only the default branch's `codeql.yml` woken by one of the owner's own
  pull requests or a merge group), so a fork's job that asks for the pool fails before it
  runs anything.
- **The fork approval policy.** The repository requires approval before any workflow runs
  for an outside contributor's pull request (`all_external_contributors`).
- **Isolation.** Each runner is an ephemeral container that takes one job and is
  discarded, has no access to the PC's files, Docker or local network, and holds no
  secrets (its one-job registration comes from the GitHub API when it starts).

`tools/test_ci_paths.py` (`SelfHostedRunnerRoutingTests`, `CodeqlRunnerRoutingTests`,
`LandingOnlyPoolRoutingTests`, `BatchOnlyPoolRoutingTests`) fails if a fork or ordinary
pull request could route to the pool, or a mode took more than it names, and
`tools/test_public_ci_wiring.py` (`SelfHostedRunnerWiringTests`) fails if any workflow
names the pool's labels directly, apart from `classify`'s own `runs-on`, or a job other than the
listed ones reads `linux_runner` or CodeQL's `analyze_runner`.

**Stuck jobs.** A run routed to the pool whose jobs then cannot start (the pool broke
after the run attempt was created) would wait for a self-hosted runner for up to 24 hours, because
`timeout-minutes` does not count queue time. While the pool is unhealthy, its supervisor
turns the switch off, cancels every run that has had a job queued for the pool for more
than five minutes, and re-runs it once cancelled; the re-run classifies again and goes to
hosted runners. That rescue can fail: a plain cancel does not end a run whose `CI required` has
`always()`, so that job still waits for a runner, and the supervisor gives up after ten minutes (two when it
is stopping). While hosted runners are busy, the run can then stay cancelled with no re-run. If
the whole PC is off, queued jobs wait and start when the pool returns.

By hand, in this order:

1. Set `NK_SELF_HOSTED_LINUX` to `off`.
2. `gh run cancel --force <run>`. The force is needed: it also ends jobs that have `always()`.
3. Once the run has stopped, `gh run rerun <run>`.

**The supervisor's GitHub access.** It needs to create one-job runner registrations,
delete stale ones, set the two variables, and cancel and re-run runs: repository
Administration, Variables and Actions, write. That credential stays on the PC, outside the
WSL distro and every runner container; a fine-grained token scoped to this repository
with only those permissions is the intended form.

The pool's image matches what the hosted Ubuntu 24.04 jobs rely on (the native apt
packages, Python 3.15.3 in the tool cache, and the CodeQL bundle the pinned CodeQL action
uses; [CMake comes from the workflow](#the-pinned-cmake)). Its
build files and supervisor are kept in the maintainer's workspace, not in this
repository, because nobody else can run them.

### The first job of a landing batch

Until `classify` has run, nothing is routed. While it was always hosted, a landing batch waited for
one short hosted job, for up to an hour on a busy day, with the pool idle. `classify` therefore names
the pool itself when the run is one of the landing desk's batches: a `pull_request` event of a `batch/`
branch of this repository, opened and sent by the owner, while `NK_SELF_HOSTED_LINUX` is `on`,
`landing` or `batch`. That is the classifier's rule for a batch, restated as an expression, and
`tools/test_public_ci_wiring.py` (`FirstJobPoolRoutingTests`) evaluates the expression and fails when
the two differ. The one difference is that Actions compares strings without letter case, so a branch
named `Batch/` counts too; it is still the owner's own run.

An expression cannot compute with times, so it cannot check the heartbeat's age. It reads a third
repository variable instead, `NK_SELF_HOSTED_LEASE`: the UTC time until which the pool is vouched for,
written like GitHub's own event times (`2026-12-22T01:45:00Z`). `classify` takes the pool only when the
lease is later than the pull request's `updated_at` in the event, because two such strings compare
in time order. The supervisor is meant to write now plus ten minutes, the heartbeat's own limit, each time it
writes the heartbeat. While the variable is unset, out of date or not shaped like such a time (it must
start with `20`, contain a `T` and end with `Z`), `classify` is hosted, so a pool whose supervisor does not
write it changes nothing. A re-run's `classify` is always hosted: a re-run repeats the first attempt's
event, so its `updated_at` is old and even a lease that has run out would beat it.

### When a run reads the pool's variables

A run attempt keeps the repository variables it was created with, however long its jobs wait. GitHub
documents this only for secrets ("read when a workflow run is queued"); for variables it is measured. On
2026-12-22 a run created at 01:40 UTC, whose `classify` started at 02:28, still read the switch as `off`
after it had been `on` for 40 minutes, and a re-run created at 02:29 of an older run read the new values. So:

- **The heartbeat's age is counted at the attempt's creation**, not when `classify` starts. Counted at the
  start, a healthy pool's heartbeat looked as old as the wait, so every run that queued for more than
  about eight minutes went to hosted runners, just when the pool was needed. `tools/ci_paths.py`
  (`attempt_started`) asks GitHub for the attempt's `run_started_at` with the job's read-only token, in
  `classify` and in Trusted CodeQL's `prepare`, and only for a trusted run while the switch is open. When
  the time cannot be read, the run is hosted. The run and attempt numbers come from the runner, and the
  answer from GitHub, so no file in the candidate's tree supplies them.
- The lease and the event's `updated_at` date from the same moment on a first attempt, so a wait does not
  change their comparison either.
- **A run whose pool dies after the run was created no longer falls back to hosted runners by itself.** Before,
  a long wait made its heartbeat look old. Turning the switch `off` does not move it either, because the
  attempt does not see the change. Its jobs wait for the pool, or for a cancel and a re-run
  (**Stuck jobs** above). The re-run is a new attempt, so it reads the switch again.

**A batch whose `classify` waits for a dead pool.** This happens when the pool stops after the attempt was
created, or when the PC lost power or the supervisor was killed so shortly before that the lease was still
good. Only the desk creates `batch/` branches, on the same PC as the pool, so a PC that is off starts no
new batch. If the pool returns, the job starts by itself. Otherwise free the run by hand with the three steps
above: after a hard stop there is no supervisor to do it, and one that is running can give up. The switch comes
first, because the re-run's later jobs still follow the switch and the heartbeat.

## Windows Python and PATH contract

Repository tools in hosted jobs must not depend on which Python happens to be
first on `PATH` (#294). The contract is explicit:

| Job / environment | Python running `tools/*` and the fixture generators |
| --- | --- |
| Linux jobs (`hygiene`, `public_export`, `guest_fixtures`, `python_tools`, `native_tools`) | `actions/setup-python` CPython 3.15.3 |
| `classify` and `ci_required` | the runner image's own `python`: these two jobs have no `actions/setup-python` step |
| `windows_runtime` (MSYS2 UCRT64 shell) | Windows CPython 3.15.3 from `actions/setup-python`, passed through `PYTHON`; MSYS2's UCRT64 Python 3.14.11 is not used for repository tools |
| `windows_vulkan` (MSYS2 UCRT64 shell) | as `windows_runtime` |
| Local Windows runs | Windows CPython 3.15.x from the python.org installer; set `PYTHON` explicitly when MSYS2 comes first on `PATH` |

Stages that invoke the repository's PowerShell asset-copy script opt into
the runner's Windows `PATH` explicitly with `MSYS2_PATH_TYPE: inherit` and assert
`command -v pwsh` themselves. Under `inherit` the MSYS2 UCRT64 directories still
precede the inherited Windows `PATH`; `windows_runtime` passes Windows CPython's
absolute path through `PYTHON` and converts it to an MSYS path only for direct
shell invocations. No hosted step relies on undeclared `PATH` order.

That same MSYS2 shell has no `git` on `PATH`, so the Makefile cannot resolve a
revision there. `windows_runtime` therefore sets `SR_SOURCE_COMMIT` to
`github.sha` for every step: the identity the binaries of that job record
(flight recorder `build.build_id`, #532) is the revision `actions/checkout`
actually checked out, and the build never depends on finding `git`. Most Linux
jobs run with `git` on `PATH` and resolve the same revision themselves, through
one guarded resolution that yields an empty identity -- and no build-log noise --
on a host that has none. `linux_gcc16` and `linux_arm64` run as root in a container whose checkout
`git` refuses, so they set `SR_SOURCE_COMMIT` to `github.sha` as `windows_runtime` does. A build
with no identity is not a silent pass:
`tools/flight_diff.py` refuses such a bundle fail closed.

### Comparator comparability contract (#320)

`tools/flight_diff.py` compares two flight-recorder bundles under an explicit
comparability contract, so a MATCH is only ever printed for two captures that
can actually vouch for each other. The CLI verdicts map to exit codes
`MATCH` 0, `DIVERGENCE` 1, error 2 (unchanged), and `INCOMPARABLE` 3:

- **Comparable and matching (MATCH):** every compared field agrees. Build
  identity (`build_id`, `source_date_epoch`, `compiler`, `pointer_bits`) and
  the recorder limit never block a comparison; both identity lines are printed
  on stdout, because comparing different builds is a legitimate use.
- **Incomparable (INCOMPARABLE):** differing bundle schema versions, runtime
  blocks, enabled event classes, armed trigger policies or watch ranges; an enhanced run
  (`runtime.enhancements`) on either side; any dropped event
  on either side (the ring slides, so a divergence inside the dropped window
  is invisible).
- **Divergent (DIVERGENCE):** the first differing event (sequence or class
  alignment), then the terminal reason/sequence/kind/arg0, then, for schema 5
  and later, the refusal block's count, first_nid, first_pc, first_sequence and nids; when all of
  that agrees but the recorded counts differ, the first event only one side retained. Same
  retained events with a different terminal outcome or refusal block is a
  divergence, not a MATCH. A terminal difference is never an incomparability: a
  `running` terminal is a mid-run cut rather than a ring overflow, so over a
  complete window it hides no events and stays an ordinary compared value.
- **Malformed (error):** a bundle that fails schema validation, sanitization,
  or the recorder truncation invariants (retained sequences exactly
  `dropped+1..recorded`, `dropped == recorded - min(recorded, limit)`) exits 2
  on stderr as before.

MATCH is a statement about the capture, never about the whole program. It
certifies exactly these things: that the two runs agree on every event retained
for the enabled classes over a complete window that dropped nothing, that both
reached the same terminal outcome, and, for schema 5 and later, that both recorded
the same refusal block. It does not certify behaviour outside
the enabled classes, where a class one side never recorded is silence rather
than agreement; behaviour before the recorded window; or behaviour the recorder
does not model at all. Two builds that MATCH here can still differ anywhere the
recorder was not looking, so the CLI prints the enabled class list that bounds
the verdict next to the two identity lines.

A schema 6 `threads` block is the thread state at the cut. It is validated and
never compared. The CLI prints each side's waiting threads after every verdict,
INCOMPARABLE included, so a stall comparison shows what each side waits on.

A bundle that records any dropped event can never produce a MATCH against any
other bundle; re-capture with a larger limit when a comparison is the goal.

## Public release-path gates (#294)

The hosted matrix now exercises the same public, source-owned release path a
developer runs locally, without private inputs:

- `windows_runtime` links the native player (`mingw32-make player`), runs
  `player-ui-tests`, executes headless native player UI regressions
  (`mingw32-make --no-print-directory CC=gcc VULKAN_SDK=/ucrt64 player-ui-regressions`,
  `player` part only; the harness forces SDL's dummy video and software render drivers),
  runs the complete platform ladder
  (`mingw32-make --no-print-directory platform-ladder`), and runs
  `profile-zero-e2e` for the two profile-zero manifests. That gate
  validates the guest ProgramImage, generates a public AOT package, launches it
  through the headless production runtime, and checks all seven named
  guest-service cases for each manifest. It runs in the `routes` part, in the
  `routes` group (85 minutes) of the `windows_runtime` job, and took about 123 seconds locally for both package
  builds and runtime launches. The guest bytes are built from the fixture's own
  `main.c` and `Makefile` by the profile-zero steps of the `guest_fixtures` job (pinned PSPDEV, checked
  against the committed `tests/fixtures/profile_zero/prebuilt/SHA256SUMS`) and downloaded
  as an artifact, so the repository stores no generated executable (#1100) and the
  Windows runner still executes the whole route; where PSPDEV is installed, the
  gate rebuilds the fixture itself and fails if any byte differs from `SHA256SUMS`.
  The make target runs the route case at the full test tier, and the step sets
  `NK_PROFILE_ZERO_REQUIRED=1`, so a missing Vulkan SDK or SDL3 fails it rather than
  skipping it. The `routes` part of `native_tools` runs the same gate on Linux, where
  PSPDEV is installed and the guest is rebuilt from source. The [Linux arm64 canary](#linux-arm64-canary)
  uses the same artifact as Windows. On all three runners the gate also
  runs each package on the deterministic guest clock and compares digests of its
  result file, save and first rasterized frame with the values pinned in
  `tools/test_profile_zero_e2e.py` (`CROSS_HOST_DIGESTS`), so Windows and Linux must
  produce the same bytes (#306).
  The `homebrew` part runs the homebrew import route tests (#2143,
  `tools/test_player_package_route.py`), on the player the tests build, through the code the
  player's library uses when a user picks a homebrew `EBOOT.PBP`
  (`player_psn_package_inspect` and `player_psn_package_convert`) and its launch
  (`--launch-index`, `nk_launch_start`):
  - `test_homebrew_eboot_imports_and_builds_as_experimental`: `tests/fixtures/pspdev_phase5`
    imports and builds a package as an Experimental title.
  - `test_homebrew_finds_its_own_files_in_its_memory_stick_folder`: `tests/fixtures/homebrew_view`,
    imported from a folder that also holds `DATA.TXT`, builds, launches and runs. The test
    checks what the program writes on its Memory Stick: `NAKAGAWA_TEST/HOMEBREW_VIEW.TXT` must
    say it was started as `ms0:/PSP/GAME/NKHBVIEW/EBOOT.PBP`, read `DATA.TXT` beside itself and
    not found `MISSING.TXT`, and the `WRITTEN.TXT` it writes beside itself must be there and
    nowhere else. The program also saves a score with the PSP's own save function (#5737). The
    test starts it twice more from the launcher: the second start must load the first one's score,
    and the third must load the second one's after the save folder, laid out as v0.0.4 left it,
    was moved to the shared Memory Stick.
  - `test_homebrew_second_folder_stop_keeps_folders_out_of_the_report`: the same program added
    from a second folder stops with `HOMEBREW_ALREADY_ADDED`, and a problem report built from
    that run names neither folder.

  The same step also runs five tests of the player's `--prepare` route (#4382): another disc is refused
  before anything is written, in every form `--game` accepts
  (`test_prepare_refuses_another_disc_before_writing_anything`,
  `test_prepare_refuses_another_disc_in_any_accepted_form_leaving_nothing`); a disc outside the title
  list stops there with code 3 (`test_prepare_on_an_uncatalogued_disc_stops_at_the_title_list`); with no
  build tools it may use, it stops with code 3 (`test_prepare_without_build_tools_stops_with_code_3`);
  and a build that fails stops with code 4 (`test_prepare_build_failure_stops_with_code_4`).
  It also takes a sealed source-owned disc from import to its checked frames as a CSO
  (`test_sealed_disc_goes_from_cso_to_play_through_the_player`) and as a PSN `EBOOT.PBP`
  (`test_sealed_disc_goes_from_psn_to_play_through_the_player`) (#4979).

  The Windows runner has no PSPDEV, so the homebrew programs come from the `guest_fixtures` job, built
  with the locked PSPDEV from the fixtures' own `main.c` and `Makefile`. That job puts them in
  one folder: each program's `EBOOT.PBP` beside the sources it was built from, `BUILT_FROM`
  (the commit) and `SHA256SUMS` over all of them. It uploads the folder as the
  `homebrew-fixtures` artifact, and the step downloads it. The step checks `SHA256SUMS` and
  that `BUILT_FROM` is its own commit (`SR_SOURCE_COMMIT`), and the tests check that the
  sources are byte for byte the checkout's. The artifact comes from this run, so `BUILT_FROM`
  cannot differ today; it is there so that a folder handed over another way (a cache, another
  run) is refused rather than trusted. The step sets `NK_HOMEBREW_E2E_REQUIRED=1`, so a missing
  or unreadable folder, or a tool or player build the route lacks, fails it and never skips
  (a failed player build reports the build's last lines). The two sealed-disc tests don't read that
  variable and would skip, but the step fails unless the summary is a bare `OK`, so a skipped
  test does not pass. The tests build the player themselves, so the
  step sets `VULKAN_SDK=/ucrt64`, as the other Windows steps pass it, and `MAKEFLAGS=-j4`.
  Before it was added, the route was checked to fail for the right reason with each half
  broken in turn: with the import keeping no copy of the program's folder, the folder probe
  found no Memory Stick folder in the import and the second-folder test was not stopped; with
  the launch booting the program from its disc image, the probe wrote
  `ARGV0=disc0:/PSP_GAME/SYSDIR/EBOOT.BIN` and `DATA_BYTES=-1`, and the test failed on it.
  **Minutes added:** a median of 510 seconds on hosted runners (below). Locally the step took 419 seconds
  (Windows 11, `-j4`, a shared host, no compiler cache), most of it the player build and the
  two package builds. No compiler-cache saving is assumed: the player and its two test
  programs are each compiled and linked by one command, which the cache does not store, and
  the builds run under a fresh temporary folder. The step's own limit is 25 minutes, 15 until
  the CSO and PSN discs joined it (#4979). The steps
  ran in `smoke`, measured at 8.1 minutes, rather than in `routes`, measured at 13.9, so that
  the longest Windows group stayed below a Python shard, and the `smoke` group's limit was 40,
  its former 25 plus those 15. Since #3166 they are the `homebrew` part and group, with the
  same limit of 40, and since #3458 its limit rose to 75, adding the release
  prerequisites route's 35; it is 85 with the step's 25.
  Over the 20 full runs of 2026-11-25 to 2026-11-26, in the `smoke`
  group after its player build, the step took a median of 510 seconds and at most 554, without the
  two sealed-disc tests that joined it later (#4979). The first
  full run of the `homebrew` group, which starts without a restored compiler cache, records
  the figure for the new layout here.
  The `guest_fixtures` job also builds Nakagawa Font Copy (`src/psp_companion/Makefile`), the PSP app
  behind the player's font import, through its user-mode import gate; nothing from
  that build is uploaded. Public
  runtime link dependencies remain external; when they are unavailable in a local run, the
  test reports an explicit `SKIP` with the printed missing-dependency reason. The hosted steps set
  `NK_PROFILE_ZERO_REQUIRED=1` or `NK_HOMEBREW_E2E_REQUIRED=1`, so there a missing dependency fails
  the step instead.
  `windows_runtime` also runs the production smoke with its executable staged into a fresh
  directory outside the build tree (`production-smoke-staged`).
- The `public_export` job ("Public export audit") is ungated
  and runs in parallel with `hygiene` (#735 item 5). Its step "Exercise public-export
  generation and candidate audit" runs on `security_publication` changes (which include the
  export tool and every gate it runs, `PUBLIC_EXPORT_TOOLS` in `tools/ci_paths.py`), every
  full-matrix event and every manual `workflow_dispatch`, and the job reports success when the step is skipped.
  `ci_required` requires the job to succeed. One
  `build_public_export.py --export-dir ... --public-safe-profile` invocation
  runs the publication gates, generates the public-safe candidate, and audits
  the candidate-tree staging bytes. Hosted CI holds no trusted ledger, so the
  export must fail closed with `PROVENANCE_UNVERIFIED` and promote nothing; the
  step asserts that named boundary (exit status 3) and the #293 immutability rule (no candidate
  at the requested path). Clearing a candidate belongs to the release flow and
  requires the release-controlled trusted ledger.

## Dependabot policy

`.github/dependabot.yml` checks GitHub Actions and root pip and
pre-commit ecosystems monthly. Minor and patch updates are grouped per ecosystem;
major updates remain standalone because they can change APIs, runners, or build
semantics. Security updates remain enabled and are not suppressed by the routine
groups. The open-PR limits keep routine maintenance from crowding out focused
engineering work.
