# Handover: independent reviews (cloud lane 3), not for landing

Branch `claude/rtz-reviews-20261228`, based on main 26371af4ca8b (#6149 landed). It holds only this file, the reviews and
patches under `rtz-reviews/`. Take single patches from it; don't merge the branch. Nothing was posted on GitHub and
nothing was pushed to an author's branch.

## Verdicts

| Branch | Exact head | Verdict | Review |
| --- | --- | --- | --- |
| claude/festive-carson-8ekcab | feff305a757d | **APPROVE** | [text](rtz-reviews/festive-carson-8ekcab.md) |
| claude/hopeful-ramanujan-qqof2y | 9e58b8afc2b8 | **CHANGES** | [text](rtz-reviews/hopeful-ramanujan-qqof2y.md) |
| claude/relaxed-bohr-xgsh7p-compiler-comparison | 40a4efad07e5 | **CHANGES** | [text](rtz-reviews/relaxed-bohr-xgsh7p-compiler-comparison.md) |

Each reviewer was a separate agent that had seen neither the author's reports nor another opinion. The blocking findings
below were then run again by the lane itself.

## What to do with each

### claude/festive-carson-8ekcab: land it after #6153
- New on top of #6153 (870f8810): 11 files, +342/-116. While 870f8810 is a real parent of the joint tree, `git merge`
  has no conflict. After a squash of #6153 it conflicts in 7 files; the review says which difference to apply instead.
- Take the test repair along: `git apply rtz-reviews/patches/festive-carson-8ekcab-run-off-ends-test.patch`. It adds the
  two missing cases for `_run_off_ends`. Checked: without it two wrong variants of `tools/analyze.py:3014` pass all
  tests, with it both fail, and the module passes (41 tests).
- Leave the `Claude-Session:` lines out of the landing message.
- `docs/ARCHITECTURE.md:991-994` promises a little more than the code does; the review has the wording.

### claude/hopeful-ramanujan-qqof2y: don't land it yet
- It repairs a one-way stack switch that a jump splits, but it breaks the round trip: a function that loads another
  stack's pointer, jumps, switches, calls, jumps again and moves its own `$sp` back. On main its caller gets the right
  `$sp`; with this branch it gets the other stack's, with no message. Run again here: right on b969b790, 0x220 too low on
  9e58b8af.
- No small repair. The author's session has to hand on where the chain left its frame, or leave such bodies alone. The
  review has the program, a table of 48 cuts to pin as a test, and six test gaps that hide real mistakes.
- When it is joined with main: an entry that takes or hands on marks must not use the shared frame walk
  (`region.frame`). The branch's own tests don't notice when that is forgotten.

### claude/relaxed-bohr-xgsh7p-compiler-comparison: don't merge it, take one part
- main already has a newer answer to #317 from #6145: 13 gates and the package levels. This branch has the older tool
  with 10 gates. Five files conflict, and taking the branch's side drops three gates while its own tests stay green.
- Keep main's `tools/compiler_compare.py`, its test, `tools/README.md` and `mk/cosim_snapshot.mk`. The new and useful
  part is the speed study in `docs/COMPILER_COMPARISON.md`; the review lists the sections to add and the lines to leave.
- For the maintainer: whether #317 closes. main's page still lists what remains.

## In progress
- claude/unpack-on-first-build-4266-20261228 (3f1866a93981) and claude/homebrew-saves-5625-20261228 (61fea372d564),
  asked for by the Laptop Lead. Findings only; the repairs stay with the laptop.
- Then the contributors' pull requests 5317, 5304 and 5064.

## Not run in any of these
Windows, hosted CI, SDL3 targets, a real game, a PSP, PSPSDK programs, `tools/mypy_baseline.py` (it wants mypy 2.5.0) and
`contrib-check` as a whole. Each review lists its own gaps.
