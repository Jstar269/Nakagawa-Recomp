# Handover: independent reviews (cloud lane 3), not for landing

Branch `claude/rtz-reviews-20261228`, based on main 26371af4ca8b (#6149). It holds only this file, the reviews and
patches under `rtz-reviews/`. Take single patches from it; don't merge the branch. Nothing was posted on GitHub and
nothing was pushed to an author's branch. State: 29 Dec 2026, 02:06Z. main is
ec112982f72d (#6159 landed). This lane has stopped; what is left is under "Half done".

## Verdicts

| What | Exact head | Verdict | Review |
| --- | --- | --- | --- |
| claude/homebrew-saves-5625-20261228 | 61fea372d564 | **CHANGES** | [text](rtz-reviews/homebrew-saves-5625.md) |
| claude/hopeful-ramanujan-qqof2y | 0c5e386fa7d5 | **CHANGES** | [text](rtz-reviews/hopeful-ramanujan-second-look.md), [first look at 9e58b8afc2b8](rtz-reviews/hopeful-ramanujan-qqof2y.md) |
| claude/relaxed-bohr-xgsh7p-compiler-comparison | 40a4efad07e5 | **CHANGES** | [text](rtz-reviews/relaxed-bohr-xgsh7p-compiler-comparison.md) |
| Pull request 5304 | ad06e6136d91 | **CHANGES**, port ready | [text](rtz-reviews/pr-5304.md) |
| claude/unpack-on-first-build-4266-20261228 | 3f1866a93981 | **APPROVE** | [text](rtz-reviews/unpack-on-first-build-4266.md) |
| claude/festive-carson-8ekcab | feff305a757d | **APPROVE** | [text](rtz-reviews/festive-carson-8ekcab.md) |
| Pull request 5317 | 131ae84c766e | **APPROVE** | [text](rtz-reviews/pr-5317.md) |
| Pull request 5064 | 19d819fc8a8b | **APPROVE** | [text](rtz-reviews/pr-5064.md) |
| Issues lane: 5ea757916 (#308), 8af106115 (#5739), 353d54641 (#4084), 973606bee (#5583), 16c785e7a (#343), b273ddfb2 (#6158) | each commit | **APPROVE** | [text](rtz-reviews/rtz-issues-fixes.md) |
| Issues lane: d123bdd9a (#1386) | d123bdd9a | **CHANGES**, repair ready | [text](rtz-reviews/rtz-issues-fixes.md) |
| Fixes lane: e549ab544 (#6084), d70306944 (#4027), 3dd5fa6e8 (#4817), 044fbd396 (#5924), 122e6b499 (tests of #4009) | each commit | **APPROVE** | [text](rtz-reviews/rtz-fixes.md) |
| Fixes lane: 81dc5b63f (#4009) | 81dc5b63f, still so in cd2b4c652ae2 | **CHANGES**, repair ready | [text](rtz-reviews/rtz-fixes.md) |
| Fixes lane, later commits: cab769495 (#6154), 4e0b2c7bc (the join), c947a997b (#6109), c07fb8bf4, cd2b4c652 | cd2b4c652ae2 | **APPROVE** | [text](rtz-reviews/rtz-fixes-later-commits.md) |
| claude/rtz-android-20261228 (#5381, #5211, #6103, #3750, #5109, #5103) | 977b934ae3fa | **CHANGES**, repair ready | [text](rtz-reviews/rtz-android.md) |

Each reviewer was a separate agent that had been given no other opinion and took the author's report as claims to check.
The lane itself ran the main blocking input of the saves and of the stack switch again, on the old and
the new code, and ran the tests of every patch with and without the change it checks. The other findings rest on the
reviewer's run alone.

## For the Laptop Lead

Both heads were still the reviewed ones at 02:00Z. main has moved to ec112982f72d since, so both need a refit: a plain merge
conflicts in 84 files for the saves and 12 files for the build tools.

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
- On main 26371af4ca8b 11 files conflicted, and **two places merge silently and then stop the release packer**:
  `_BADGE_LINK_RE` in `tools/lint_docs.py` is gone, and `analyzer_sources_sha256` takes the source root now. The tests
  notice both. The review lists each resolution, the two for Play online's build and the factory reset among them.
- Before a release, repair N1: each of the 2,900 files is closed and opened again only to flush it, and there is no
  second try, so a virus scanner that holds one could stop the whole unpacking. Assumed, not measured.
- N2: extra bytes between the files of `source.zip` pass the audit.

## For the Desktop Lead

### Pull request 6153 at 5d8e307c6e8d: two repairs are missing
Its branch claude/serene-tesla-yfuneo now holds the fixes lane and the Android lane under new commit numbers. Compared line
by line with what was reviewed: #4027, #4817, #5924, #6109 and #3750 are the same, #6084 differs in 5 lines (types in a
test), #6154 in 41 and #4009 in 78 of the lines changed, all from the join. **5d8e307c still has both faults found here**,
and both patches apply to it as they are. Without the Android patch its new test fails there; for #4009 the code is the same
as where the test failed:

| Patch | What it stops | On 5d8e307c with the patch |
| --- | --- | --- |
| `rtz-reviews/patches/rtz-fixes-cd2b4c652-refused-tools-stay-refused.patch` | A "no" to the build tools download is asked again at every start (#4009) | The whole `test_player_state` passes (13 cases NOT_RUN on this host) |
| `rtz-reviews/patches/rtz-android-3e472c51a-keep-problem-marks.patch` | The Android run log drops the player's problem marks (#3750) | `AndroidRunLogBoundTests`: 5 tests pass |

This is no verdict on 5d8e307c. The joined tree was not reviewed here, and neither were the lines that differ: those of
#6154 and #4009 above, 26 lines of #6103, 31 lines of #5103, the updater put together as one commit (9f4296d5f) and the
start on a TV as written again (3fd5c486d and 5d8e307c6 in place of b777ac108, #5109). The issues lane's seven fixes are not in it.

### claude/festive-carson-8ekcab: approved, and already taken
952db9620 on claude/round-translation-20261228 carries it with both missing test cases and the corrected wording. The
patch file for it here is no longer needed.

### claude/hopeful-ramanujan-qqof2y: much better, one fault left
- Reviewed at 0c5e386fa7d5: 5,997 random programs give 41,982 results. 4,774 go from wrong to right, 95 from right to
  wrong. The first look's round trip is right for every cut by a plain jump.
- The author pushed f01b39e3c1c3 meanwhile. The review's two tables ran again on it: the fault with register jumps (B1) is
  gone, **the frame that a body leaves on the new stack (B2) is still given back**. The caller's `$sp` ends 0x10 too high
  where main has it right. The review has the shortest input.
- Its last four commits have no review of their own. Before it lands: repair B2 with a test, take the `Claude-Session:` lines
  out of the messages, and look at the diff from 0c5e386fa7d5 on.

### claude/relaxed-bohr-xgsh7p-compiler-comparison: don't merge it, take one part
- main has a newer answer to #317 from #6145: 13 gates and the package levels. This branch has the older tool with 10
  gates. Five files conflict, and taking the branch's side drops three gates while its own tests stay green.
- Keep main's `tools/compiler_compare.py`, its test, `tools/README.md` and `mk/cosim_snapshot.mk`. The new and useful part
  is the speed study in `docs/COMPILER_COMPARISON.md`; the review lists the sections to add and the lines to leave.

### Today's cloud fixes: 16 of 18 commits approved, two with a repair to take along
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
  without the change and passes with it. Land 122e6b499 only together with it. On the branch as joined (cd2b4c652ae2) take
  `patches/rtz-fixes-cd2b4c652-refused-tools-stay-refused.patch` instead: the same repair, fitted and tested there.
- The fixes lane has joined its branch with the joint change since (4e0b2c7bc), and that join is approved. The next point is
  only for someone who takes the single commits.
- On the joint tree d70306944 and 81dc5b63f conflict. `tests/native/test_player_screens.c` merges silently wrong (steps 3
  and 5 were renumbered), and the last setup step would say "Building your game" while the queue waits. The review has each
  resolution.
- cab769495 (#6154, in 6153 too) can leave the Build screen open with nothing on it, when Rebuild all skips a disc while that screen shows.
  Only Back leaves it. The review has the eight lines that repair it; the reviewer tried them, this lane did not.
- "Closes #6154" leaves one part open: the preflight still compares an encrypted game's copies on the drawing thread.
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
| 5317 (#3390, tracks) | The pull request as it is, then `patches/pr-5317-follow-up.patch`. It merges into ec112982f72d without a conflict, and the patch fits after that. | The new test fails with the pull request's five recipes and passes with the patch, on ec112982f72d too |
| 5304 (closes #5096) | `patches/pr-5304-port-to-next-pr.patch`, which fits ec112982f72d, with the contributor as author. Not the branch: its sentence is no longer true since #6144. | 470 tests of the three modules pass on ec112982f72d with all three contributions; back on main's sentence, the text test fails |
| 5064 | `patches/pr-5064-port-to-main.patch`, the same commit on ec112982f72d, with its author and `Signed-off-by:` line. | The new test fails without the change and passes with it |

## For the maintainer
- New wording for players and the build report, 5304: "Console-bound PGD data needs your PSP's Fuse ID."
- New wording for saves, already in the branch: "Not restored, because the program was changed or removed after this
  backup: %s." Proposed for finding 1: "This program hasn't changed or added a file since you added it, so there is
  nothing to back up yet."
- New wording for the build tools: the list is at the end of that review.
- Whether #317 closes. main's page still lists what remains.

## Half done, and the next step
| What | Where it stands | Next step |
| --- | --- | --- |
| claude/hopeful-ramanujan-qqof2y | Reviewed at 0c5e386fa7d5, four commits newer now | Repair B2, then a review of the diff from 0c5e386fa7d5 on |
| Pull request 6153 at 5d8e307c6e8d | Its parts were reviewed as single commits, the joined tree was not | Take the two patches, then review what the join changed |
| claude/homebrew-saves-5625-20261228 | Findings with proposed repairs, none written here: the laptop asked for that | Two repairs, a refit on main, then a look at the repairs |
| claude/unpack-on-first-build-4266-20261228 | Approved at 3f1866a93981, before the refit | Refit on main, then run the tests that the review names for the two silent merges |
| claude/relaxed-bohr-xgsh7p | Its author finished a runtime round at 7d06556cbdfd while this lane closed. Not reviewed here | An independent review |
| claude/ecstatic-babbage-dmmnxc | The test bench approved its code at d3287d61da9b (report on claude/lucid-newton-yhuuc0) | One comment to correct, named in that report |

No work of this lane is missing from this branch.

## Not run in any of these
Windows, macOS, Android, hosted CI, SDL3 targets and the launcher's window tests, a real game, a PSP, PSPSDK programs,
`tools/mypy_baseline.py` (it wants mypy 2.5.0) and `contrib-check` as a whole. Each review lists its own gaps.
