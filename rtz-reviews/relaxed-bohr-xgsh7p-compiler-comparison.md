Review: relaxed-bohr-xgsh7p-compiler-comparison 40a4efad07e5

Base: `git diff 050e845b2 40a4efad07e5` is not this change. It covers 169 commits and 119 files, because the branch
sits on a joint tree. The six commits are `e57cb9baa..40a4efad07e5`: 13 files, +613/-222. That is what was reviewed.

The work is careful, and on its own base it does what it says. The problem is where it would land. While it was
written, `b11c4be0a8f7` (#6145) put another answer to #317 on `main`, in the same files, with a newer tool. The next
round (`origin/claude/third-round-20261227`) carries the same tool and page as `main`.

## Checks

Linux, GCC 13.3, Clang 18.1.3, lld 18.1.3, Python 3.13. No SDL3 and no Clang sanitizer runtime on this machine.

| Check | Result |
| --- | --- |
| `python3 -m unittest tools.test_compiler_compare` on the head | PASS (86) |
| The same test file against the base's tool | 14 fail, as the author says |
| `test_ci_test_shards`, `test_cosim_mutation_gate_outcome`, `test_build_system_parity`, `test_selftest_link_once`, `test_cosim_fixture`, `test_lint_docs` on the head | PASS (3 skipped) |
| `ruff check` on the tool and its test | PASS |
| `python3 tools/lint_docs.py` | PASS |
| `python3 tools/publish_audit.py --worktree` | One finding, `PROVENANCE_UNVERIFIED` (no trusted ledger here); no path or content finding |
| `python3 tools/mypy_baseline.py` | NOT_RUN: needs mypy 2.5.0, found 2.3.1 |
| The tool, all four rows, `--repeats 3 --veto-jobs 2` | Fails closed: four `FAILED_VETO (production-smoke)` rows (no SDL3), no number shown, exit 1 |
| The tool's own trial code, limited to `cosim-selftest`, four rows, three repeats each | PASS: one hash for all 12 trials; 49 MiB for GCC and 90 to 92 MiB for Clang, as on the page; 7 of 8 times shown as "varies by" on this busy machine |
| Sampled memory against the kernel's `ru_maxrss` for one large compile | GCC 84,028 KiB for the tree against 81,624 KiB for its largest process, Clang 105,752 against 107,280 KiB: it reads what it says, a sampled sum over the process tree |
| `cosim-mutants`, `CC=clang`, two lanes | PASS: 51 of 51 killed; the scheduler mutant is NOT_RUN (SDL3 header) |
| `cosim-mutants`, `CC=gcc`, the seven `fp_convert.h` mutants | PASS: 7 of 7 killed |
| One of those with Clang and the old flag | INVALID, `no-run`: the repaired fault is real |
| `vfpu-interp-`, `fp-convert-`, `cpu-lle-`, `stale-code-` and `cosim-selftest`, `-j2`, both compilers with both linkers | PASS (20 of 20) |
| `native-core-tests`, `CC=clang` | BLOCKED: `savecrypt-selftest` needs the missing sanitizer runtime |
| `src/ui/nk_ui_sdl_input.c` without SDL3, `-Wall -Wextra -Werror` | Base: Clang gives 2 errors. Head: both compilers pass |
| Six commits on `main` and on the next round, 3-way | FAIL: the same five files conflict on both |

## Blocking findings

**1. Landing the branch's side of the conflicts removes gates and features that are on `main`, and its tests stay green.**

Input: apply the six commits on `b11c4be0a8f7` or on the next round. These conflict: `tools/compiler_compare.py`,
`tools/test_compiler_compare.py`, `tools/README.md`, `mk/cosim_snapshot.mk`, `docs/COMPILER_COMPARISON.md`. Take the
branch's side.

Wrong result:

- `GATE_CHAIN` goes from 13 gates to 10. `dispatch-selftest`, `form-sweep-selftest` and `verify-selftest` are gone, the
  last two being the comparison of generated code with the reference interpreter.
- `--optimization package`, the timing of generated code, the shared project fonts and schema
  `nakagawa-compiler-compare-v3` are gone. The tool compares only at `-O0` again, the level no package uses.
- `tools.test_compiler_compare` still says OK with 86 tests, because the branch's test file replaces `main`'s. Nothing
  in that module warns the lander.
- `mk/cosim_snapshot.mk:40` breaks `main`'s `tools.test_cosim_fixture` (`MutantPreludeTests`), which reads that line and
  does not accept a nested `$(if ...)`. `main` already sets `-D_GNU_SOURCE` there.

Repair, certain (tried on both trees; `test_compiler_compare` and `test_cosim_fixture` pass): keep `main`'s side of
`tools/compiler_compare.py`, `tools/test_compiler_compare.py`, `tools/README.md` and `mk/cosim_snapshot.mk`. If the 5%
rule, the machine line or the default `make` on Linux are wanted, add them to `main`'s v3 tool as a small change with
their tests.

**2. The page would be wrong about `main`'s tool, and it deletes `main`'s newer measurement.**

Input: `docs/COMPILER_COMPARISON.md:169-196` beside `main`'s tool.

Wrong result: the page says the tool "runs ten gates" and "measures the corpus at `-O0`". On `main` it runs 13 and has
the package levels. The hash `5d652b06...6d888b86`, the table and the "rule the tool has now" come from the older tool.
The page also drops what `main` recorded on 2026-12-24: all 13 gates at the package levels, 1,830 form-sweep instances
that match, the interpreter share, and the list of what remains for #317 (Windows again, a dedicated machine, the
maintainer's decision). The branch's report says nothing stays open.

Repair: keep `main`'s sections on the gates, the measurements and what remains. Add the branch's new part, which `main`
does not have: "The answer", "How it was measured", the two speed tables, "What the numbers say", "Repeat it" and
"Builds that give equal bytes". Leave out lines 167 to 196. Whether #317 closes is the maintainer's call.

## Non-blocking findings

**3. The hash hides a guest result, for a reason that is no longer true.** Input: two builds print
`first_present_vblank=1` and `first_present_vblank=5`. Both hash the same, and the gate accepts both, because it only
asks for vblank 1 to 8. The comment at `tools/compiler_compare.py:527-532` says the host's clock moves this value. The
capture step has run on the deterministic clock since #5264 (`VRAMDUMP_CLOCK`,
`tests/fixtures/display_smoke/generate.py:1892`), and the first present is always due (`src/rt/gui.c:502`). So a
difference there is a difference in behaviour. This is read from the source; the step needs SDL3 and was not run. Take
the name out of the pattern and the comment, and turn lines 1055 and 1059 of the test into a case that must differ.
`main` does not hide it, so do not carry it over. `host_present` and `pixel_frames` do follow the host's clock. `main`
does not normalise `pixel_frames` yet; adding it there is useful and `main`'s tests still pass with it.

**4. The run count does not follow from the text.** `docs/COMPILER_COMPARISON.md:144` says 2,368 timed runs. Lines 57
to 59 give 8 programs, 11 runs for each of 18 settings and 13 for each of 8: 8 x (18 x 11 + 8 x 13) = 2,416. The
commit message has the same number. Either six setting passes were not run or the number is wrong.

**5. "This comparison gives the same order" (line 27) is not what the tables say.** They have `-O2` ahead of `-O1`, by 6%
on Linux and 4% as Windows code. `docs/ARCHITECTURE.md:763` says #1730 found `-O2` no faster than `-O1`. The choice is
the same, by the compile-time rule (1.9 against a limit of 1.5); the order is not.

**6. "Clang at `-O1` gains 2 to 3%" is inside the page's own noise.** Line 59 says the two sessions agree within 3%. On
Linux the whole gain is the VFPU loop, where line 116 blames the stack protector of Ubuntu's GCC. Without that column
the means are 0.995 (Clang 18.1) and 0.985 (Clang 20.1). This makes the "no" stronger, and the page should say it. All
other means and percentages were recomputed from the tables and agree.

**7. The Wine caveat comes too late.** The bold answer says "on Windows and on Linux", and lines 14 to 18 give Windows
speeds without saying they ran under Wine. That first appears at line 49. The page also does not say that no gate was
run with the two Windows compilers. One clause in the answer is enough.

**8. The rule for Make's complaint removes whole lines.** Input: a program ends its output without a newline and the
shell's message about the wrapper follows on the same line. Everything on that line is dropped, so
`acc=0x00000001` and `acc=0xdeadbeef` hash the same (`tools/compiler_compare.py:539`). `main` does the same. Remove only
the shell's message, from `sh:` on.

**9. Tests that do not hold what their names say.** `test_veto_jobs_reach_the_gates_and_nothing_that_is_measured`
replaces the measured builds with a fake, so `-j4` in `_measurement_trials` passes it. The case marked "5 %" in
`test_repeats_that_lie_far_apart_give_no_time_in_the_summary` is 4.9999999% in floating point, and a limit of 20% passes
too.

**10. `mk/smoke_gates.mk:104` is right but not needed on `main`.** There the wrapper adds the row's linker to every link.
The line applies cleanly and does no harm. A default build keeps its command.

## Mutants

34 small changes to a scratch copy of `tools/compiler_compare.py`, judged by the branch's own tests: 23 killed, 11
survived. The killed ones include: spread measured another way, `set_framebuf` or `vaddr` dropped from the hash, wrong
`/proc` fields, only the driver sampled, a wrong page size, the response file not counted as a link, a failed compile
that exits 0 or hides its errors, a failed gate that passes, and hashes that differ and still exit 0.

| Survivor | Does it matter? |
| --- | --- |
| `TIME_SPREAD_LIMIT` 5% changed to 20% | Yes: the page's table depends on it |
| The link time ignores the spread rule | Yes: one of the two times is untested |
| Measured builds run with `-j4` | Yes: finding 9 |
| The complaint rule also drops any line with "not found" | Yes: it can hide a program's own error |
| The complaint rule drops any line with "compiler" | Yes, same reason |
| The peak is the last sample instead of the largest | Yes: a wrong memory figure |
| No sample gives 0 instead of nothing | Somewhat: the next check still refuses it |
| The summary accepts 0 bytes of memory | Somewhat: with the one above, a missing number would become 0 |
| A process tree with no pages reads as 0 bytes | Somewhat |
| The limit is inclusive | No: the test's value is not exactly 5% |
| The stamp rule also drops the stamp's name | No |

## What a lander must watch

- Do not merge the branch. Its joint-tree base conflicts with `main` in many unrelated files. Use only
  `e57cb9baa..40a4efad07e5`.
- Already on `main` and on the next round, nothing left to apply: `src/ui/nk_ui_sdl_input.c`,
  `tests/native/test_nk_nickname.c`, `test_nk_ui_core.c`, `test_player_screens.c` and `test_player_state.c`.
- Clean on both: `docs/ARCHITECTURE.md`, `docs/README.md` and `mk/smoke_gates.mk`. The sentence in `ARCHITECTURE.md` and
  the rows in `docs/README.md` are true only once the page holds the speed measurement.
- Alone on `main`, every one of the six commits conflicts.
- A green `tools.test_compiler_compare` proves nothing about the resolution. Check that `GATE_CHAIN` has 13 entries and
  `--help` lists `--optimization`, and run `tools.test_cosim_fixture`.
- The pull request text needs new numbers: ten gates, 86 tests, "`native-core-tests` failed on this base" and most of
  "Change" describe the old base.
- No new files and no new download. The provenance controls are untouched.

## Not run

- `production-smoke`, `production-smoke-gap`, `display-smoke-run`, the nine runtime workloads and `native-core-tests`:
  no SDL3 or no sanitizer runtime. So the ten-gate result, the hash `5d652b06...` and the page's corpus table are the
  author's.
- The speed, compile-time, size and equal-bytes tables: the test program is not in the repository, as the page says.
  Only the arithmetic was checked.
- GCC 14 and 16, Clang 20 and 23, Wine, Windows, hosted CI, markdownlint, `contrib-check`, a private title and PSP
  hardware.

CHANGES
