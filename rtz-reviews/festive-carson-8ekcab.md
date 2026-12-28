# Review: festive-carson-8ekcab feff305a757d

Merge base 15b868ddce55, main b11c4be0a8f7, pull request #6153 at 870f88105326. Linux, gcc 13.3, Python 3.13.
Main weight: a9d71a2b89ce and the merge feff305a757d. "Translated" is generated code, "interpreted" is the same
program with `--omit-aot`.

## Checks

| Check | Result |
| --- | --- |
| The 8 test files the branch touches (analyze_non_code, analyze_tailcall, codegen_continuations, codegen_runtime_modules, cpu_lle, dispatch_call_boundary, lowering_plan, two_step_sp_load), at the head | PASS |
| 40 more modules that cover analyze.py, codegen.py and lowering_plan.py, at the head (analysis_ir, analyzer_span_scope, codegen_llvm, codegen_control_effects, codegen_pairs, entry_frame_balance, miss_seeds, title_codegen_plan, codegen_profile_isolation, production_smoke, merge_append, lint_docs, tree_lint, ci_test_shards and others) | PASS, with skips for tools or inputs that are absent |
| `ruff check` on the changed files | PASS |
| `python3 tools/lint_docs.py`, `python3 tools/tree_lint.py`, `python3 tools/ci_test_shards.py --check` | PASS |
| `python3 tools/mypy_baseline.py` | NOT_RUN: it wants mypy 2.5.0, 2.3.1 is here. Plain mypy 2.3.1 reports the same on the three changed tools at base and head |
| Merge with main, with #6153, and with main plus #6153 | PASS: no conflict |
| 20 covering modules on main + #6153 + this branch | PASS |
| Random programs compiled and run, translated, mixed and interpreted | PASS, details below |
| 27 mutants | 25 killed, 2 survived |
| Byte-identical output for the repository's synthetic guests | PASS, details below |
| Generation time, base and head | PASS: 137,000 words of code, a 60,000-word padding tail with 3,000 pointers into it, and a line into 100,000 unnamed zero words all take the same time as before (4 to 7 s) |
| Same output under four hash seeds | PASS |

## Blocking findings

None.

## Non-blocking findings

1. **Two rules of `_run_off_ends` have no test (mutants M6 and M7 survive), and both matter.**
   `tools/analyze.py:3014` asks both the named and the owned spans about a call that lands in end padding.
   - Input A, a runtime-placed module: `.text` holds F, which calls the two `nop` that end `.text`, and code that no
     section names follows. Asking only the owned spans, the run ends with status 0 and no message. The branch stops
     with `target-not-executable` at the end of `.text`.
   - Input B, a main program: F calls two `nop` that stand behind `.text`, before `.rodata`. Asking only the named
     spans, the run returns to F and ends with status 0. The branch stops with `incomplete-executable-span` at the
     first data word.

   Fix, in `tools/test_analyze_tailcall.py`. After line 409 add the row
   `("call to it, behind the section", (_jal(0x1010), 0, ret, 0), (0, 0), (0x1010,), {0x1018}),`
   and after line 418, outside the loop:

   ```python
        # With code behind it: the build of a guest module owns .text alone, so its end counts too.
        report = {}
        self._analyzed((_jal(0x1010), 0, ret, 0, 0, 0), self.LEAF, report=report)
        self.assertEqual(report["run_off"], {0x1018})
   ```

   I ran this in a scratch copy: it passes on the branch, the row kills M7 and the second assertion kills M6.

2. **`docs/ARCHITECTURE.md:991-994` promises more than the code does.** It says such a line stops "translated and
   interpreted alike", with `incomplete-executable-span`, or with `target-not-executable` only in a runtime-placed
   module. The message of a9d71a2b says "both stop with the same name at the same address". Three inputs in a main
   program do not fit:
   - `bnel a0, zero` as the last word of `.text`, data behind it, not taken: both tiers stop at end + 4 with
     `target-not-executable`.
   - `bne a0, zero` as the last word of `.text`, `addiu v0, zero, 0x33` as the first data word, not taken. Translated:
     the data word runs as the delay slot (v0 = 0x33) and the stop is `target-not-executable` at end + 4. Interpreted:
     v0 = 0x20 and `incomplete-executable-span` at the end of `.text`. A `jr $ra` there returns translated and stops
     interpreted.
   - A line into `break` or all-ones words that end `.text`: translated, the body steps over them and stops at the end
     of `.text`. Interpreted, it stops at the first of them with `unsupported-interpreter-form`.

   Main also runs such a slot and steps over such padding, so this is wording, not a regression. Fix: give the name as
   "`incomplete-executable-span`, or `target-not-executable` where the next word does not touch the build's code", and
   say that a slot in the data behind the section and `break` padding are where the tiers still differ.

3. **One silent return is left, and no tracking issue is named for it.** Input: `.text` ends with two `nop`, a word in `.rodata` points
   at them, and F does `ori t8, zero, P; jr t8`. Translated, the padding body returns to F's caller and the run ends
   with status 0, also when only F is interpreted. Interpreted throughout, it stops with
   `incomplete-executable-span`. `docs/ARCHITECTURE.md:1000-1001` says so openly and main does the same, but
   `.github/REVIEW.md` asks for a tracking issue on such a claim.

4. **The commits carry a `Claude-Session:` line with a link.** No commit among the 200 before the merge base has one.
   The commits still end with the one `Assisted-by:` line that AGENTS.md asks for. Leave the link out of the landing
   message.

## What I tried to break

- **Generated code against the interpreter.** Random images, each with up to 40 independent programs: one or two `.text`
  sections, a gap with code, padding or a reserved word, data behind it, pointers into the padding, calls, jumps and
  branches that land in the padding or just behind the section, `beql`/`bnel`/`bgtzl`, `bgezal`, labelled slots. Each
  program ran for three inputs, translated, with a random half of its entries interpreted, and fully interpreted.
  Compared: stop name, fault address, all registers, hi and lo. 4,560 program runs in each tier with the default
  options, `--region-split-threshold=0`, `--state-resume` and computed jumps, 1,441 of them ending in
  `incomplete-executable-span`: no difference. 978 programs that loop for ever and a few that stop with
  `AOT_RETURN_TARGET_MISMATCH` (they overwrite `$ra`) were left out of the comparison. On the base the same comparison
  finds 166 differences in 240 program runs, so it does see the bug. Another 720 runs on main + #6153 + this branch:
  no difference.
- **Holes inside `.text`** (reserved words after padding, 960 program runs): the only differences are bodies that hold a
  reserved word and stop as untranslated (`sr_unimplemented`), as on the base. The branch makes no body untranslatable
  that the base translated, and loses no entry (888 bodies).
- **Flow invariant.** In 25,500 random images (89,000 bodies) every straight line has its next word in the body or an
  exit, the shared walk and the separate walk give the same flow and the same C, the memoized and the plain trace report
  the same `run_off`, and the walk never raises. The same check finds 318 silent ends in 400 images on the base and
  269 on #6153.
- **By hand:** likely and plain branch, `jal`, `jr`, `syscall` and `break` in the last words; an open stack frame at the
  run-off; `--lle-cpu`, `--stack-census`, `--promote-registers`, `--static-verify` and `--stale-detect`; a
  runtime-placed module (line, branch not taken, called padding); the LLVM backend's exit, which clang accepts. A raw
  `syscall` at the end stops by name in the default lane, as on the base.
- **Claims that hold.** "Entries, spans and call targets are as before" (a9d71a2b): the analysis of 4,000 random images
  is the same as at #6153. `--cfg-gate` refuses the same 40 of 120 images at base and head.
- **The merge feff305a757d.** `git merge` leaves two conflicts in `tools/codegen.py` and one in
  `tools/test_codegen_continuations.py`. The resolution is right: `region is None and` keeps the shared walk from being
  taken for idle padding, and each of the three emission loops gets both `run_off` and its own `_Regions`. The dropped
  test pinned the behaviour a9d71a2b replaces. `tools/analyze.py`, `tools/lowering_plan.py` and the document are both
  parents' changes with nothing added.
- **Byte-identical claim.** The 17 synthetic PSP modules the repository can build without a toolchain (platform ladder,
  overlays, production smoke, display smoke, cosim), each under five option sets: identical at base and head, and
  identical on main and on main + #6153 + this branch. Of 33 hand-written programs from `test_dispatch_call_boundary`,
  12 change, each in one body and only by the new exit: their `.text` ends with a call. That fits the last sentence of
  the commit message. The 214 PSPSDK builds are NOT_RUN.

## Mutants

Each was applied to a scratch copy and judged by the branch's own tests. The killed ones failed on an assertion about
the changed rule.

| # | Change | Result |
| --- | --- | --- |
| M1 | padding start excluded (`>=` to `>`) | killed |
| M2 | a trace that starts in the padding counts as evidence | killed |
| M3 | end of the padding behind the section not reported | killed |
| M4 | a line that stops inside the padding reports its own address | killed |
| M5 | calls and jumps to the padding not reported | killed |
| M6 | calls judged by the owned spans only | **survived**, wrong behaviour (finding 1, input A) |
| M7 | calls judged by the named spans only | **survived**, wrong behaviour (finding 1, input B) |
| M8 | an undone discovery keeps its ends | killed |
| M9 | every body of end padding is idle | killed |
| M10 | no body is idle | killed |
| M11 | the guard for a transfer in a labelled slot removed | killed |
| M12 | shared walk joined although a branch ended the section | killed |
| M13 | the labelled slot of such a branch gets no exit | killed |
| M14 | such a branch leaves even when the body owns the next word | killed |
| M15 to M17 | `run_off` not passed for a runtime module, a fixed module, the executable | killed (3) |
| M18 | `jr` looks at the word past the ranges | killed |
| M19 | the gap fill traces end padding | killed |
| M20 | a labelled slot met after its transfer keeps the old rule | killed |
| M21 | the line leaves only into code (the rule of d9709b73) | killed |
| M22 | the shared walk never leaves | killed |
| M23 | the slot guard reads the wrong word | killed |
| M24 | `break` is no padding | killed |
| M25 | every known next word ends an unsplit branch | killed |
| M26 | `run_off` holds call targets, not ends | killed |
| M27 | end padding not marked as covered | killed |

## What a lander must watch

- **What is new on top of #6153 at 870f8810:** 11 files, 342 lines added and 116 removed, no new file.
  - `tools/analyze.py`: `_SpanIndex.end_of`, `ends_in_padding`, the `run_off` set of `trace_function` and its undo,
    `_run_off_ends` and `report["run_off"]`. `_section_end_padding` is gone.
  - `tools/codegen.py`: `AddressSpace.run_off`, `idle` in `_walk_body`, and the exit of every line that leaves the
    build's code, not only of one that runs on into code.
  - Tests and two passages in `docs/ARCHITECTURE.md`.

  The guard in `leave_body` and the fix it makes are already in #6153, byte for byte.
- **How to join it.** While 870f8810 is a real parent of the joint branch, `git merge` has no conflict. If #6153 has
  landed on main as a squash, the same merge conflicts in 7 files (21 places). Then apply the difference between
  870f88105326 and the merge of 870f88105326 with feff305a757d: it applies cleanly to main + #6153 and gives the same
  tree as the direct merge.
- **#6153's new random test** (`test_random_walks_that_entries_share_keep_every_exit`) was not written with this branch
  in view. It passes on the merged tree.
- **claude/hopeful-ramanujan-qqof2y at 9e58b8afc2b8** conflicts in `tools/codegen.py` and
  `tools/test_two_step_sp_load.py`, already with #6153. After this branch the import list from `analyze` in
  `tools/codegen.py` differs once more.
- **Behaviour change to expect in a game:** a run that went on without a message after a line left the code now ends
  with a named stop. A report with `incomplete-executable-span` at the first word after `.text` is this change at work.

## Not run

- Hosted CI, Windows, a build with SDL3, a real game, a PSP: none here.
- The 214 PSPSDK builds of the commit message and the showcase programs: no PSP toolchain here.
- `python3 tools/mypy_baseline.py`: wrong mypy version. `make contrib-check` and markdownlint: they would fetch packages.
- The interpreter inside a runtime-placed module: the test harness has no way to leave such a body untranslated. I
  compared the line with a branch out of the module instead.

APPROVE
