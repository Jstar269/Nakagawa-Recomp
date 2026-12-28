# Handover: branches that are not on main (Road to Zero, cloud lane 1)

For the Desktop Lead and the Laptop Lead. This file and `HANDOVER-rtz-branches-table.md` are the last commit of
`claude/rtz-branches-20261228`: drop that commit before anything lands. The code head is `f2904f192`, on main `26371af4c`
(#6149). I deleted nothing, opened no pull request and pushed no other branch.

## In one minute

- Seven commits are ready on this branch. Take the first five as they are; the last two each wait for one word.
- `#4301` is finished here. The fixes lane had just started on it, so take this one.
- 366 branches are left besides main and the lane branches. 312 of them can go now; the table marks them.
- 171 branches were deleted since #6149 landed. No commit was lost, but two finished works are now on a review branch alone:
  keep `claude/review-psp-vcodec-stream-r4-20261226` and `claude/review-android-smoke-start-r2-20261225`.
- Keep `claude/codex-wave2-20261228` as well: 62 of its commits are on no other branch now.

## The seven commits, in landing order

| commit | issue | what | source | second reader, 28 Dec |
|---|---|---|---|---|
| `aebc99e77` | none | Player text "Look there for missing saves.", the wording the owner approved on 24 Dec | `97def076b`, claude/nakagawa-recomp-lead-r4vyoa | not read again, one line |
| `86430be6b` | Tracks #5989 | Release scan takes what a decryptor writes, and knows 22 more public tables | `84e5f1836`, claude/ecstatic-babbage-dmmnxc-release-scan | approved, two small repairs folded in |
| `92c7b0682` | Closes #4301 | A C++ rethrow from a cleanup pad reaches the outer frame | `515c5e89b`, claude/nakagawa-recomp-lead-nomjks | approved, a missing test and a wrong sentence folded in |
| `2989c6dc2` | Tracks #322 | Source of the sas-atrac3 probe, whose PSP run main already cites | pull request 5941 | asked for changes: my first fit broke every probe build. Repaired, all probe tests pass |
| `8c58dc96d` | Tracks #1386 | The attended dialog probes no longer make the call that hung a PSP and powered it off (boot 276) | `52732dfa8`, oracle/psp-night-20261130, first point only | not read by a second reader |
| `a5445bc2e` | Tracks #4275 | Windows: the scheduler's thread joins the MMCSS task Games | pull request 4281 | asked for changes: one 3DS test and five small gaps. Repaired |
| `f2904f192` | Tracks #326 #5706 | VFPU pair, triple and matrix widths under a prefix | `87fe2a661` `5a698c597` `1c14adc33` | no code error, but evidence is missing, see below |

`git cherry-pick aebc99e77 86430be6b 92c7b0682 2989c6dc2 8c58dc96d`

**The two that wait:**

1. `a5445bc2e`, for the owner. Its author measured 7 us instead of 84 us mean wake lateness under a synthetic load, but no run
   of a game shows a gain, and Windows lowers such a thread once it has used its share of the CPU. On by default, off by
   default, or not at all?
2. `f2904f192`, for the lead who holds the PSP records. The code and 448 test rows rest on PSP-VFPU-PREFIX-003 (case 298, boot
   463), but the tree still says that this case never ran: `tools/psp_oracle/manifest.json`, `docs/HARDWARE_ORACLE.md`,
   `tests/fixtures/psp_oracle/README.md` and two tests in `tools/test_psp_oracle.py`. Fill in the run there first. One row of
   `docs/HLE_COVERAGE.md` (0xf2818081) also names WIDEDOT-001, which measured separate registers only.

With #4301: `--stack-census` still refuses that program (`CFG_GATE ownership-conflict`). The issue calls it separate, so it needs an
issue of its own. I opened none.

Pull requests to close when these land: 5941 with `2989c6dc2`, 4281 with `a5445bc2e`. Already complete on main: 5818 and 4300.
5456 is replaced by 6155.

## Checks

All on Linux x64, gcc, Python 3.13 (the project asks for 3.14). Head `f2904f192`, or its parent state where a later commit
only changed a test or a probe.

- PASS `tools/contrib_check.py` gates: ruff, documentation freshness, core purity, publication policy, publication safety, and
  214 test modules. Two modules failed: `tools.test_port_seam`, which pinned an older line order (repaired in `a5445bc2e`,
  passes now), and `tools.test_hst_doctor`, 4 of 81 tests, the same 4 as on #6149 alone, because this machine lacks the tools
  they look for.
- PASS after the last changes: `tools.test_psp_oracle` with `tools.test_hardware_runner_protocol` (1167 tests), and
  `test_port_seam`, `test_dispatch_fatal_policy`, `test_lite_3ds`, `test_native_driver_hardening`, `test_env_registry`,
  `test_stage_install` (329 tests).
- PASS `sched-selftest` (8543 checks), `vfpu-interp-selftest` (17801 checks), `hle-thread-selftest` (74767 checks, 2 skipped,
  #3619), all in the headless build; `regen_all.py --check`; `publish_audit.py`.
- PASS of the 12 modules that the full check leaves out: 854 tests, 15 skipped.
- Mutants, all noticed: three for #4301, one each for the short decrypted copy, a changed public table, the probe's case number
  and the two early exits of #4275. The second readers tried 38 of their own; the ones that slipped through and mattered got a
  test.
- NOT_RUN: markdownlint (needs `npm ci`, which I did not install), `mypy_baseline.py` (wants mypy 2.5.0), everything with SDL3 or
  Vulkan, Windows, macOS, Android, 3DS, a PSP or a PSP compiler, any game, and hosted CI.

## Finished, but not joined

| branch | issue | why not, and the next step |
|---|---|---|
| claude/eloquent-johnson-k25x3w (`c832aa3e9`, pull request 5845) | #5498 #5730 #5731 #5732 #5734 | Four small text clashes. Its list of 65 allowed skips is from 23 Dec, and a skip that is not on it fails the step: run it once on hosted CI, refresh the list, get the CI approval. It meets pull request 6155 in ci.yml |
| claude/review-psp-vcodec-stream-r4-20261226 (`7f54524a6`, approved) | #286 | Needs a PSP compile and a run at the device, with its own rule for a call that hangs (no reset, power off). Six files clash, all additions side by side. Give vcodec-shapes the number 228, because at3-starts has 295, and keep what main records of boot 414 |
| claude/review-android-smoke-start-r2-20261225 (`6080b1222`, approved) | #4972 | The second round of the emulator job. Pull request 5904 has an older version of it. Is it in your joint pull request? |
| perf/lite-software-ge-20261223 (`eda0caec1`, pull request 5643) | #3492 | Rewrites the triangle loop in ge.c that your repairs of #6099, #6057 and #6088 rewrite. Fit it after they land |
| claude/online-switch-server-20261223 (`1e8aeb614`) | #5842 | 18 files clash, and its page tests need SDL3 |
| feat/android-toolchain-llvm23-20261217 (`1b8887ac9`) | #4934 | Needs a Windows run with the real archive; the owner wants 23.1.8 once it has a Windows package |
| oracle/psp-night-20261130 (`52732dfa8` `288ab7a0e`) | #1386 | The rest of it draws a frame so that the dialogs show in a game's context. It needs a bounded wait on the GE and a teardown on every path |

## Unfinished, or waiting for a person

Pull requests 5851 (#286: Hot Shots Tennis freezes in the opening movie with it), 4903 (#4900: open findings, needs a phone), 4340
(#4307: open findings, old base), 4532 (old base), 5390 (#3396: waits for the owner's admission) and 3534 (Coded Arms, from a
fork: waits for its author since 20 Dec, its package does not build).

## Wave 2 against this branch

Of the 62 commits that only `claude/codex-wave2-20261228` holds, 12 apply here without a clash. Among the ones your lists did
not name: #5870 (`89ef93cf0`) and #6101 (`767b43667`) apply cleanly; #2397 (`37ccdab99`) clashes in hle_ge.c, #3919 (`8f95e50b0`) in
nk_launch.c, #5042 with #5861 (`1152c235e`) in sdl3vk.c, #4913 (`95c1d5b59`) in main.c, #2639 (`dbd14f8a7`) and #5211 (`d706588d5`) in four
files each. Two need a repair first, as the issues lane found: `1152c235e` and `d706588d5`.

## Deleting branches

The table marks each branch that can go now. What goes with a report branch is the text in its last commit message. Deleting the
head of an open pull request closes it without a word, so no such branch is marked. I could not see which branches are checked out
on your PCs.
