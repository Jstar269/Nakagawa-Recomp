# Handover: independent reviews (cloud lane 3), not for landing

Branch `claude/rtz-reviews-20261228`, based on main 26371af4ca8b (#6149 landed). It holds only this file, the reviews and
patches under `rtz-reviews/`. Take single patches from it; don't merge the branch. Nothing was posted on GitHub and
nothing was pushed to an author's branch. State: 28 Dec 2026, 23:38Z.

## Verdicts

| What | Exact head | Verdict | Review |
| --- | --- | --- | --- |
| claude/homebrew-saves-5625-20261228 | 61fea372d564 | **CHANGES** | [text](rtz-reviews/homebrew-saves-5625.md) |
| claude/hopeful-ramanujan-qqof2y | 9e58b8afc2b8 | **CHANGES** | [text](rtz-reviews/hopeful-ramanujan-qqof2y.md) |
| claude/relaxed-bohr-xgsh7p-compiler-comparison | 40a4efad07e5 | **CHANGES** | [text](rtz-reviews/relaxed-bohr-xgsh7p-compiler-comparison.md) |
| Pull request 5304 | ad06e6136d91 | **CHANGES**, port ready | [text](rtz-reviews/pr-5304.md) |
| claude/unpack-on-first-build-4266-20261228 | 3f1866a93981 | **APPROVE** | [text](rtz-reviews/unpack-on-first-build-4266.md) |
| claude/festive-carson-8ekcab | feff305a757d | **APPROVE** | [text](rtz-reviews/festive-carson-8ekcab.md) |
| Pull request 5317 | 131ae84c766e | **APPROVE** | [text](rtz-reviews/pr-5317.md) |
| Pull request 5064 | 19d819fc8a8b | **APPROVE** | [text](rtz-reviews/pr-5064.md) |
| Issues lane: 5ea757916 (#308), 8af106115 (#5739), 353d54641 (#4084), 973606bee (#5583), 16c785e7a (#343), b273ddfb2 (#6158) | each commit | **APPROVE** | [text](rtz-reviews/rtz-issues-fixes.md) |
| Issues lane: d123bdd9a (#1386) | d123bdd9a | **CHANGES**, repair ready | [text](rtz-reviews/rtz-issues-fixes.md) |
| Fixes lane: e549ab544 (#6084), d70306944 (#4027), 3dd5fa6e8 (#4817), 044fbd396 (#5924), 122e6b499 (tests of #4009) | each commit | **APPROVE** | [text](rtz-reviews/rtz-fixes.md) |
| Fixes lane: 81dc5b63f (#4009) | 81dc5b63f | **CHANGES**, repair ready | [text](rtz-reviews/rtz-fixes.md) |
| claude/rtz-android-20261228 (#5381, #5211, #6103, #3750, #5109, #5103) | 977b934ae3fa | **CHANGES**, repair ready | [text](rtz-reviews/rtz-android.md) |

Each reviewer was a separate agent that had been given no other opinion and took the author's report as claims to check.
The lane itself ran the main blocking input of the saves and of the stack switch again, on the old and
the new code, and ran the tests of every patch with and without the change it checks. The other findings rest on the
reviewer's run alone.

## For the Laptop Lead

### claude/homebrew-saves-5625-20261228 (#5625 and the rest): two repairs before it lands
1. **A save that came with the program's folder is in no backup, and nobody is told.** A player copies a homebrew
   program with its saves from a PSP and adds it. Back up saves, the program overwrites the save, Restore: the page
   says that it worked, and the save still is the overwritten one. 16aba824435e brought the old save back. Run again
   here: "100 hours" comes back on 16aba824435e, "0 hours" stays on 61fea372d. The review has a repair in six steps. If
   the sentence in the guide is meant to be enough, the program still must not say "restored" and "no saves" there.
2. **With ac67e582ba06 merged, a homebrew backup with non-ASCII file names is refused whole** when one of its files is
   gone from the stick. The review has the five lines; the reviewer ran the whole state test with them on that merge.
- Take ac67e582ba06 first or together, and the older lane before the new part.
- The trap in `nk_zip.c` is real: the wrong side compiles with `-Werror` and drops every note in a backup. Run
  `test_nk_zip` and `test_homebrew_backup_holds_what_the_program_wrote`.
- Worth repairing: 4,000 files beside the program make one backup take 18 s, 0.08 s before.
- Five rules have no test that notices when they are gone; each would lose a save silently.
- `rtz-reviews/patches/homebrew-saves-5625-scenarios.c.txt` holds the reviewer's scenarios.

### claude/unpack-on-first-build-4266-20261228 (#4266): approved
- Merge fcf4af5f48aa first; one small conflict in `tools/stage_install.py`.
- On main 26371af4ca8b 11 files conflict, and **two places merge silently and then stop the release packer**:
  `_BADGE_LINK_RE` in `tools/lint_docs.py` is gone, and `analyzer_sources_sha256` takes the source root now. The tests
  notice both. The review lists each resolution, the two for Play online's build and the factory reset among them.
- Before a release, repair N1: each of the 2,900 files is closed and opened again only to flush it, and there is no
  second try, so a virus scanner that holds one could stop the whole unpacking. Assumed, not measured.
- N2: extra bytes between the files of `source.zip` pass the audit.

## For the Desktop Lead

### claude/festive-carson-8ekcab: approved, and already taken
952db9620 on claude/round-translation-20261228 carries it with both missing test cases and the corrected wording. The
patch file for it here is no longer needed.

### claude/hopeful-ramanujan-qqof2y: not yet
- It repairs a one-way stack switch that a jump splits, but breaks the round trip: load another stack's pointer, jump,
  switch, call, jump, move the own `$sp` back. The caller then gets a wrong `$sp`, with no message. Run again here:
  right on b969b790, wrong on 9e58b8af.
- The author's session has read this review and started over on the joint tree (4b891c92ca6c, a merge that leaves its own change out). **Its
  new head has no verdict and needs a second look.** The table of cuts in the review is what to hold it against.

### claude/relaxed-bohr-xgsh7p-compiler-comparison: don't merge it, take one part
- main has a newer answer to #317 from #6145: 13 gates and the package levels. This branch has the older tool with 10
  gates. Five files conflict, and taking the branch's side drops three gates while its own tests stay green.
- Keep main's `tools/compiler_compare.py`, its test, `tools/README.md` and `mk/cosim_snapshot.mk`. The new and useful part
  is the speed study in `docs/COMPILER_COMPARISON.md`; the review lists the sections to add and the lines to leave.

### Today's cloud fixes: 11 of 13 commits approved, two with a repair to take along
- **Don't start the attended PSP cases 189 to 191 from main or from these branches yet.** When nobody closes the dialog
  within 90 seconds, the probe still calls ShutdownStart on a running dialog, the call that hung the PSP and powered it
  off on boot 276. d123bdd9a (#1386) says that it no longer does. Two ways to repair it:
  - take the probe, manifest and register from 1403c7e8b (claude/psp-inputs-20261228), which already gets this right, and
    only the runtime part of d123bdd9a (`src/rt/hle_utility.c`, its test, `tools/hle_registry_meta.py`, the inventory);
  - or take d123bdd9a with `patches/rtz-issues-d123bdd9a-no-shutdown-while-running.patch`. Its test fails without the
    change; `tools.test_psp_oracle` (962 tests) passes on the joint tree with the seven commits and the patch.
  - 8c58dc96d on claude/rtz-branches-20261228 leaves the same call in.
- **81dc5b63f (#4009): a "no" to the build tools download is forgotten.** The question opens again by itself at every
  start. Take `patches/rtz-fixes-81dc5b63f-refused-tools-stay-refused.patch` with it: the state test stops at its new check
  without the change and passes with it. Land 122e6b499 only together with it.
- On the joint tree d70306944 and 81dc5b63f conflict. `tests/native/test_player_screens.c` merges silently wrong (steps 3
  and 5 were renumbered), and the last setup step would say "Building your game" while the queue waits. The review has each
  resolution.
- b273ddfb2 calls its values MEASURED, but PSP-AT3-006 still says NOT_RUN. Fill in the run or change the word.
- The issues lane's closing text for #317 comes from the comparison branch, whose "ten gates" are main's 13 today. Change it
  before it is posted.

### claude/rtz-android-20261228: one repair, then it can land
- **The new limit of an Android run log throws away the player's own problem marks.** #6149 keeps the last 64 `SR_MARK`
  lines of a long run, but the trim (3e472c51a) doesn't know them: of 20 marks in a 69 MB log 5 were left, and the log
  counted 1 cut mark where 16 is right.
  Take `patches/rtz-android-3e472c51a-keep-problem-marks.patch`: one word in the code, its comment and page, and the test,
  which fails without it and passes with it.
- Everything else holds, the update path included: only the signed release's checksum lets an APK install, no file can be
  swapped after the check, and the removal at start deletes only this project's own older APKs.
- Drop `HANDOVER-rtz-android.md`. Its patch for the join is out of date; the review says which parts are still needed.
- Nothing ran on a device or with the NDK.

### Contributors' pull requests
| Pull request | What to land | Checked |
| --- | --- | --- |
| 5317 (#3390, tracks) | The pull request as it is, then `patches/pr-5317-follow-up.patch`. Both fit main and 027ea6877436 without a conflict. | The new test fails with the pull request's five recipes and passes with the patch |
| 5304 (closes #5096) | `patches/pr-5304-port-to-main.patch`, or `pr-5304-port-to-next-pr.patch` on 027ea6877436, with the contributor as author. Not the branch: its sentence is no longer true since #6144. | 230 tests pass; back on main's sentence, the text test fails |
| 5064 | `patches/pr-5064-port-to-main.patch`, the same commit on today's main, with its author and `Signed-off-by:` line. Fits 027ea6877436 too. | The new test fails without the change and passes with it |

## For the maintainer
- New wording for players and the build report, 5304: "Console-bound PGD data needs your PSP's Fuse ID."
- New wording for saves, already in the branch: "Not restored, because the program was changed or removed after this
  backup: %s." Proposed for finding 1: "This program hasn't changed or added a file since you added it, so there is
  nothing to back up yet."
- New wording for the build tools: the list is at the end of that review.
- Whether #317 closes. main's page still lists what remains.

## Not run in any of these
Windows, macOS, Android, hosted CI, SDL3 targets and the launcher's window tests, a real game, a PSP, PSPSDK programs,
`tools/mypy_baseline.py` (it wants mypy 2.5.0) and `contrib-check` as a whole. Each review lists its own gaps.
