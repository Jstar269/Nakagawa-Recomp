# Review: hopeful-ramanujan-qqof2y 9e58b8afc2b8

Base b969b7905267. Linux, gcc 13.3.0, Python 3.13.18. Every guest below is synthetic and mine unless it says otherwise.

## Checks

| Check | Result | Note |
| --- | --- | --- |
| `tools.test_two_step_sp_load` | PASS | 34 tests, all of the branch's own mutants killed |
| `tools.test_dispatch_call_boundary` | PASS | 128 tests |
| `tools.test_lowering_plan`, `test_codegen_llvm`, `test_codegen_continuations`, `test_codegen_entry_semantics`, `test_codegen_control_effects`, `test_codegen_transfer_target_timing`, `test_codegen_runtime_modules`, `test_codegen_register_promotion`, `test_codegen_static_verify`, `test_codegen_pairs`, `test_codegen_code_capture`, `test_codegen_import_stub_sections`, `test_codegen_retail_allocator` | PASS | one skip in `test_codegen_pairs` |
| `tools.test_entry_frame_balance`, `test_stale_code_detect`, `test_form_sweep`, `test_domain_mode`, `test_cpu_lle`, `test_dispatch_c`, `test_dispatch_fatal_policy`, `test_recomp_helper_inventory`, `test_package_cache`, `test_cosim_mutation_gate_outcome`, `test_direct_j_omission_mutation`, `test_analyze_non_code`, `test_analyzer_span_scope`, `test_title_codegen_plan`, `test_verification_ledger` | PASS | 17 skips in two of them |
| `dispatch-selftest`, `dispatch-isolation-selftest`, `domain-mode-selftest` | PASS | |
| `cosim-selftest`, and `-split`, `-llvm`, `-resume`, `-promoted` | PASS | |
| `cosim-mutants` without its scheduler lane | PASS | 51 of 51 killed; the 52nd needs SDL3 headers |
| `ruff check` on the changed Python, `tools/lint_docs.py`, `tools/tree_lint.py --check`, `tools/recomp_helper_inventory.py --check` | PASS | |
| Generated output, base against head, on the repository's guests | PASS | 16 guests, 8 modes, 128 pairs, 809 files, all byte for byte the same |
| Marks across a yield | PASS | A whole second guest, with a split load of its own, ran at every yield point, and then left marks for every register behind. 960 runs in three tiers ended with the same registers as without it. |
| Loop through both bodies, 1, 2 and 50 passes, 7 tier mixes | PASS | Never worse than the base; the switch for good is fixed in all of them |
| Random guests against an exact MIPS model, base and head | FAIL | 640 guests, 2 inputs each. Fully translated: 33 results go from wrong to right, 6 from right to wrong. See B1. |
| Merge with main b11c4be0a8f7 and 870f88105326 | PASS | Conflicts resolved in a scratch clone; see "What a lander must watch" |

## Blocking findings

### B1. A function that borrows another stack and comes back now ends on the wrong stack

Input. No artificial entries: a plain `j` target is already an entry.

```text
F:  addiu sp, sp, -0x20      L1: move sp, a1        L2: move sp, s0
    sw    ra, 0x1c(sp)           jal  callee            lw   ra, 0x1c(sp)
    sw    s0, 0x18(sp)           nop                    lw   s0, 0x18(sp)
    move  s0, sp                 j    L2                li   v0, 0x5a
    lw    a1, 0x10(s1)           nop                    jr   ra
    j     L1                                            addiu sp, sp, 0x20
    nop
```

The word at `0x10(s1)` is the pointer of a stack 0x200 below F's frame. F's caller must get its own `$sp` back.

| Tier | Base | Head |
| --- | --- | --- |
| Everything translated | right | the other stack's `$sp` (0x220 too low) |
| Only F, or only L1, interpreted | right | the other stack's `$sp` |
| Only L2 interpreted | right | right |
| `--stack-census` | right | the other stack's `$sp` |
| Everything interpreted | right | right |

The run continues in the caller with no message. If the epilogue lies in a fourth body, the caller's `$sp` is 0x20 too low instead.

Why. On the base L1's move did not count as a load of `$sp`, so nobody released F's restore and the round trip came out right. Now L1 releases every frame (`SR_TAIL_RELEASES`). L2 is entered on the other stack, moves an unmarked register, and cannot tell that it is back. The analysis drops the fact that would tell it: `crossing` strips `_AWAY` where a body ends (`tools/codegen.py:2245`), and the frame's end is handed on only together with a mark (`src/rt/recomp.h:2353`). `docs/ARCHITECTURE.md:951-953` states the limit, but neither it nor the commit message says that programs which were right are now wrong.

How often. I cut `load | move, call | back | pop` at every place into separate bodies, with the other stack below and above, and the way back from a register and from memory:

| Shape | Wrong to right | Right to wrong | Right in both | Wrong in both |
| --- | --- | --- | --- | --- |
| One-way switch, 16 cuts, translated | 5 | 0 | 11 | 0 |
| Round trip, 32 cuts, translated | 1 | 4 | 17 | 10 |
| One-way switch, one body interpreted | 16 | 0 | 24 | 0 |
| Round trip, one body interpreted | 2 | 13 | 48 | 17 |

So the change does fix the one-way switch. It pays for it with the round trip whose way back lies in a third body.

A second input of the same kind needs only two bodies: X switches, calls, comes back to exactly F's entry `$sp` (`move sp, s0`, with s0 copied before F made its frame), pushes 0x20 again and jumps to the epilogue. Base right, head 0x20 too low. `after < frame_end` (`src/rt/guest_interp.c:1930`) and `s->r[29] < _sp_frame` (`_SP_RETURNS`, `tools/codegen.py:2454`) leave out the end of the frame.

Proposed fix.

1. For the first input, either let the way back be seen: hand on where the chain left its frame (the `$sp` it left at and the frame's end) with every transfer made while away, let `_AWAY` cross a body's end, and judge L2's move by it. Or keep the old result: do not name L1 in `handed_loaded_words` when code it hands on to sets `$sp` again. The second is shorter, but it gives up the branch's own "on through other stacks" shape. Neither is a one-line repair.
2. For the second input, count the frame's end in (`<=`), for a body that took marks only, so that every other body keeps its output. With both comparisons changed for all bodies, the input above is right translated, with X interpreted and fully interpreted, and in two random batches 11 more results were right and none got worse.
3. Pin the cuts in the table as a test.

If the maintainer accepts the trade as it is, the commit message and `docs/ARCHITECTURE.md` have to say that such a round trip was right before.

## Non-blocking findings

- **N1. The analysis is quadratic.** Input: one entry with a straight body of n groups `lw a1; nop; move sp, a1`. CPU time of `handed_loaded_words`: 0.6 s for 750 words, 2.35 s for 1,500, 9.3 s for 3,000, where emitting the same body takes 0.09 s. `is_code` (`tools/codegen.py:2260-2270`, used at 2276) searches back to an entry once per candidate load. Walk forward once from the entries instead and keep the candidates in that set. A prototype took 0.07 s for 3,000 words, gave the same answer on ten random images (158 entries) and passed `HandedLoadedWordsTests`. No ordinary image I timed came near this: 200,000 words shaped like GCC output with no split load took 7.6 s on a loaded machine.
- **N2. The line that ends a mark is not tested.** `sr_tail_handed.loaded = 0u` in `sr_tail_take_loaded` (`src/rt/recomp.h:2356`) can be deleted and every test passes, because the probe harness clears the same field at each yield (`tools/test_dispatch_call_boundary.py:1641`). It matters: a body that was handed a marked register and then calls itself hands the stale mark to that call, and with the line gone my guest stops with a null return address. Let `handed_x_body` (`tests/native/dispatch_isolation_selftest.c:1513`) take twice and check that the second take is 0.
- **N3. Nothing tests that modules get the marks.** Dropping `handed=` for an extra module (`tools/codegen.py:9081`), for a runtime-placed module (6927) or for the LLVM backend (8923) passes every test. The head is right there: a split load in an extra module runs correctly, and a runtime-placed module's C has both calls. I did not run the LLVM case.
- **N4. One run starts without a dispatch.** `sr_aot_return_boundary_end` runs the interpreter itself for a longjmp into a live frame (`src/rt/recomp.c:2945`), so that run could take marks left by a body that took none, if it starts at that body's address. I found no input where it changes a result. Clearing `sr_tail_handed` before that line makes the comment in `recomp.h` ("Whoever enters that code sets it last") true.
- **N5. Commit text.** The message has a session address, which belongs in no public commit, and names no issue for the change or for the gap it documents (a jump through a register). `.github/REVIEW.md` asks for a tracking issue.

## What I tried and could not break

- The state is two globals beside the dispatcher, not `CpuState`. The layout, `SR_CPUSTATE_ABI_VERSION` and `tools/mem_debug.py` need no change. All guest code runs on one OS thread.
- No yield lies between a hand-over and its take: generated bodies take before `SR_YIELD`, and the dispatcher keeps its copy on its own frame while it yields. A thread ended by a longjmp cannot leave a mark for a body that takes, because the take checks the target.
- The drain clears the marks after each step, a dispatched call clears them, and a direct call finds another target.
- The frame's end that stays with a chain that has already left that frame does no harm, as the comment says: a body on the other stack then owes only its own entry `$sp`.
- A body entered both with and without a mark decides by the mark of the way taken, translated and interpreted.
- The output does not depend on set order: the results are looked up by address.

## Mutants

28 of mine, each in a scratch copy, run against `HandedLoadedWordsTests`, `RareShapeTests`, the plan, LLVM and module tests and `dispatch-isolation-selftest`.

Killed (13): the drain keeps the marks; the dispatcher ignores the target; a call hands marks on; a run entered with marks keeps no values; the inner restore wins over the frame around it; a body takes registers the build did not name; data counts as code; `_AWAY` crosses a body's end; a link keeps the wanted mark; a skipped likely slot runs; only a move keeps marks (killed by a compile error, so no semantic kill); the plan lowers a body that only hands on; running on hands nothing on.

Survived and really wrong (6):

- The take does not clear the marks: N2.
- An extra module, or a runtime-placed one, gets no analysis (two mutants): a split load inside the module undoes the switch again.
- The LLVM backend gets no answer: it lowers both bodies, and the marks are lost. (Read, not run.)
- Under the census a body that loads `$sp` itself and also hands marks on loses its verdict: for my guest the generated C does not compile.
- `--state-resume` treats a body with marks as resumable: the marks are not in its resume point. (Read, not run.)

Survived, and the mutant is not worse (3): the frame's end counted in, in either tier (B1, second input, where it is better); the frame's end raised without a mark (it helps a body that loads the word itself).

Survived, no difference in production (6): a normalized target loses the marks (marks only travel to addresses that are already known); a plain interpreted run hands nothing on (only the cosimulation harness starts one); a body hands on more registers than named (the taker masks them); a link, or a call, keeps marks in the forward pass (two mutants; the backward pass filters them); the interpreter names a frame it has left (see above).

## What a lander must watch

- After main b11c4be0a8f7 and 870f88105326 there are conflicts in `tools/codegen.py` (5 hunks), `tools/test_two_step_sp_load.py` (1, a docstring) and `docs/RECOMP_HELPER_INVENTORY.md` (regenerate it).
- One hunk is a trap. Main now shares the frame walk between entries that run into the same words (`region.frame`, keyed by `frame_key`). The key does not know which registers were handed over. An entry that takes or hands marks must not use it: `key = (insns.frame_key(elf) if isinstance(insns, _RegionWords) and not taken and not hands else None)`. If this is missed, every test of the branch still passes, but the switch is undone when an unmarked entry with the same first words comes before the marked one (`X2: b R` and `X1: b R`, with `move sp, a1` at R, and code between X1 and R). Add that guest as a test.
- With that resolution the 16 covering modules pass on the merged tree (`test_two_step_sp_load` with 38 tests), the repository's guests are byte for byte the same as before the merge of this branch, and 960 random runs end as on the head. B1 is unchanged there.
- origin/claude/ecstatic-babbage-dmmnxc (4adf18c27f83) does not contradict this idea. It changes when a body is back within one body, this branch what crosses to the next. But it removes the two functions this branch extends (`sp_returns_to_frame`, `_SP_RETURNS`) and puts `sr_sp_set_away` in their place, so whichever lands second must be rewritten, not merged: `sr_sp_set_away` would need the frame's end in place of the entry `$sp` for a body with marks. That branch also calls a return from above a return, where this one still says that it releases. It lists the same limit as B1 for a body that hands on while away; alone, it gets the B1 program right.

## Not run

- `sched-selftest`, `hle-thread-selftest`, `production-smoke` and the scheduler lane of `cosim-mutants`: they need SDL3 headers, which are not here.
- `tools/mypy_baseline.py`: it requires mypy 2.5.0 and finds 2.3.1.
- The 23 PSPSDK programs and nine GCC programs of the commit message: they are not in the repository, so the 258 runs are not confirmed.
- `contrib-check` as a whole, Windows, hosted CI, a PSP, any retail title.

CHANGES
