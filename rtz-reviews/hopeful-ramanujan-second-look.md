# Review: hopeful-ramanujan-qqof2y 0c5e386fa7d5

Verdict: **CHANGES**. Base ea466746f. Linux, gcc 13, Python 3.13.18. Every guest below is synthetic and mine unless it says otherwise.

The earlier blocker is fixed where every hop is a plain `j`. I rebuilt that round trip with my own program: 32 of 32 cuts end at the right `$sp`, where the base has 24 of 32. In my random programs the head turns 4,774 wrong results right and 95 right ones wrong. I shrank eight of the 30 programs behind those 95, and each one is B1 or B2.

## Blocking findings

### B1. A round trip whose way back lies behind a register jump ends on the wrong stack, and the base had it right

This is the earlier B1, still open for one kind of hop.

```text
F:  addiu sp, sp, -0x20      X: move sp, a1       Y: move sp, s0
    sw    ra, 0x1c(sp)          jal  G               lw   ra, 0x1c(sp)
    sw    s0, 0x18(sp)          nop                  lw   s0, 0x18(sp)
    move  s0, sp                la   t9, Y           addiu v0, v0, 1
    lw    a1, 4(gp)             jr   t9              jr   ra
    j     X                     nop                  addiu sp, sp, 0x20
    nop
```

The word at `4(gp)` is the pointer of a stack 0x400 below F's entry `$sp`. The caller must get its own `$sp` back.

| Tier | Base | Head |
| --- | --- | --- |
| Everything translated | right | the other stack's `$sp`, 0x400 too low |
| `--stack-census` | right | the same wrong `$sp` |
| Everything interpreted | right | right |

If another jump follows Y's move, the caller is 0x20 too low instead. With the other stack above, the caller can stay on it.

Why. `F` names X, so X now sees its move as a load and voids F's restore (`_sp_load_check`, a release). Y is reached by a register jump, which `handed_sp_state` does not follow (`tools/codegen.py:2475`, the case `way.target is None`), and `_emit_jr` hands nothing on (`tools/codegen.py:6472`). So Y is an ordinary body: it writes back the `$sp` it was entered at (`tools/codegen.py:2643`), and nobody owes F's restore any more. On the base F's restore was still there and hid this.

How often. Shape `load | move, call | back | pop`, each of three places left whole, cut by a `j` or cut by a register jump, other stack below and above, way back from a register and from memory. Only the cuts with at least one register jump:

| Shape, tier | Right in both | Wrong to right | Wrong in both | Right to wrong |
| --- | --- | --- | --- | --- |
| Round trip, translated | 44 | 5 | 21 | **6** |
| Round trip, census | 52 | 4 | 10 | **10** |
| Round trip, one mix of tiers | 60 | 1 | 14 | **1** |
| Switch for good, translated | 23 | 5 | 10 | 0 |

`docs/ARCHITECTURE.md:956` states that the build does not follow such a jump. Neither it nor a commit message says that programs which were right before are now wrong.

Proposed repair, tried. When a chain may be away at a register jump other than `jr ra`, name every entry that still has a word ahead which sets or moves `$sp`, and let `_emit_jr` of a chain body record `sr_tail_hand_on(_sp_loaded, _sp_left, _sp_frame)`. About ten lines in `tools/codegen.py`. Together with the repair of B2:

- all 76 round trips above are right in all three tiers, and no result in the table is worse than on the base;
- in the random programs with register jumps nothing gets worse in the translated and mixed tiers. Under `--stack-census` 8 of 1,498 results still go from right to wrong. I did not look into those.
- all of the author's shapes still end right in every tier. Nine subtests that list which entries are named need new expectations, because more entries are named.

An image without a loaded word that is moved into `$sp` still names nothing. If the maintainer prefers to keep the limit, X must not void F's restore when it leaves by a register jump, or the documents must say what gets worse.

### B2. A frame that the last body leaves on the new stack is given back

No register jump here.

```text
F:  addiu sp, sp, -0x20    X:  move  sp, a1    Y:  addiu sp, sp, -0x10    Z:  lw    ra, 0x1c(s1)
    sw    ra, 0x1c(sp)         j     Y             jal   G                    addiu v0, v0, 1
    ori   s1, sp, 0            nop                 nop                        jr    ra
    lw    a1, 4(gp)                                j     Z                    nop
    j     X                                        nop
    nop
```

Shortest form: `lw a2, 0xc(gp)` / entry / `move sp, a2` / entry / `addiu sp, sp, -8` / entry / `jr ra`.

The other stack lies 0x400 above. Right result, and the base's: the caller's `$sp` + 0x3F0. The head gives + 0x400. It takes an entry between the move and the push. Under `--stack-census` both trees are wrong here, and with everything interpreted both are right.

| Other stack | Cuts | Base right | Head right | Right to wrong |
| --- | --- | --- | --- | --- |
| 0x400 above | 16 | 10 | 8 | **3** (0x10 too high) |
| 0x400 below | 16 | 4 | 8 | 0 (the other 8 are 0x10 too high on the head) |

Why. `needed()` in `handed_sp_state` names an entry that is away only when a word that sets `$sp` or *frees* stack is ahead (`tools/codegen.py:2402` and `2484`). A body that *makes* a frame there and leaves it is not named, so it is an ordinary body, owes the `$sp` it was entered at, and the drain raises `$sp` back to that. On the base F's restore came first and was lower than the new stack, so nothing was changed. It is the mirror of the case that commit 447279e20 repaired.

The list of limits in `docs/ARCHITECTURE.md` (from line 1017) names the free of such a frame, not this one, and line 936 says that the bodies judge `$sp` as one body would.

Proposed repair, tried. Let `_frees_stack` accept any `addiu $sp, $sp, n` with n other than 0. All 32 cuts are then right. On its own it breaks the author's shape "left again by a copy taken above" (0x20 too low), whose next body lies behind a register jump, so it needs the repair of B1 beside it. With both, every shape ends right.

## Non-blocking findings

- **N1. A real gap in the tests.** `_chain_of` looks at the transfers of an entry's own first run apart from the shared words (`tools/codegen.py:2549`). With `leaves_for(insns.head)` left out, every test passes, and two of my random programs end at a wrong `$sp` (one 0x2000 off under `--region-split-threshold=0`, one 0x50 off under the census). Add a shape with several entries that run into the same words, one of which hands on from its first run.
- **N2. Every tail transfer got slower, chains or not.** Two translated bodies that only jump to each other, built with `-O2`: about 4.7 ns to 7.4 ns per static transfer, about 29 ns to 33 ns per register jump. The interpreter shows no difference. The drain writes and clears `sr_tail_handed` for every step (`src/rt/guest_interp.c:155` and `166`). Clearing it only when something was handed on, or clearing just `target`, may win part of it back. Not tried.
- **N3. Four more mutants survive**, but I found no input on which they give a wrong result: the clear before a longjmp's continuation (`src/rt/recomp.c`, `sr_aot_return_boundary_end`), a resume body in a chain that owes a restore, a resume body in a chain that gets no walk, and `>` for `>=` in the release at the frame's end (`sr_tail_chain_release`). The two for resume bodies mean that no test has a resume body in a chain.
- **N4. Commit messages.** All 16 carry a `Claude-Session:` line with a session address. The earlier review asked for its removal. The `Assisted-by:` lines are as `AGENTS.md` asks.
- **N5. Wording.** The comment at `tools/codegen.py:2419` says that the pieces after a `lw sp` "are right as they are". My random programs with `lw sp` still have 277 of 2,996 translated results wrong on the head (as on the base), so "are judged as before" is what the code supports.

## The hand-over protocol, read and tried

| Situation | Result |
| --- | --- |
| Between hand-on and record | Nothing runs: the two are adjacent in every emitted line and in the interpreter. |
| A yield or another guest thread between record and take | The dispatcher keeps a copy on its own frame and restores it after the yield. Generated bodies take before `SR_YIELD`. |
| A whole second guest thread at every third yield, with its own return stack, leaving a hostile mark | 2,700 results in 3 tiers and 3 modes, 0 differ. |
| A call | The dispatcher clears it. A direct native call finds another target and clears it. |
| A miss, a host function or a body that does not take | The drain clears it after the step. The take checks the target. |
| A longjmp into a live frame | Cleared before the interpreter goes on (new since the earlier review). |
| A nested chain, an interpreted caller | `sr_tail_drain_within` gets the outer frame, and nothing when that frame was left. |
| Another module | Each image gets its own analysis. A transfer between images hands nothing on, as documented. |
| Save and resume | A body in a chain gets no resume point (by reading and the author's test). |
| LLVM | Such bodies stay in C, for the main image and an extra module (two mutants killed). |
| Threads of the host | One global, as `sr_tail_transfer` is. All guest code runs on one host thread. |
| C | No finding from the undefined-behaviour sanitizer in 900 results. No clang warning. No compound literal in the header, so C++ users are safe. |

## Random programs

My own generator and my own MIPS model in Python: 5,997 programs, each with two inputs. They load other stacks' pointers, copy them, move them to `$sp` and back, make and free frames and allocas, save registers, call each other, end in sibling calls, and are cut at random places by `j`, branches, likely branches, running on, and in one group register jumps. Three to four tiers each: translated, two random mixes with the interpreter, census. Every register at the end is compared.

| Group | Results | Right on base | Right on head | Wrong to right | Right to wrong |
| --- | --- | --- | --- | --- | --- |
| No register jump (4,498 programs) | 31,488 | 25,704 | 29,657 | 3,959 | **6** (1 program, B2) |
| With register jumps (1,499 programs) | 10,494 | 8,518 | 9,244 | 815 | **89** (29 programs; of the seven shrunk, six are B1 and one is B2) |
| Together | 41,982 | 34,222 | 38,901 | 4,774 | **95** (30 programs) |

2,986 results are wrong on both. Most are documented limits: `lw sp` before a cut, and a register jump. In the first 2,000 or so programs some are `ori sp, reg, 0`, which neither tree reads as a move and no compiler emits.

## Generated output

| Input | Result |
| --- | --- |
| 6 random images without a move into `$sp`, 5 modes | 30 of 30 byte for byte the same |
| Every input the repository's own covering tests give to the generator (captured), each also with `--stack-census`, `--region-split-threshold=0`, `--state-resume`, `--promote-registers` | 1,358 of 1,358 pairs write the same files. 7 inputs that are refused print a traceback with other line numbers. |
| 6 random images with chains, default and split | only bodies with `sr_tail_take` differ |

## Checks

| Command | Result |
| --- | --- |
| `python -m unittest tools.test_two_step_sp_load` | PASS, 34 tests |
| `python -m unittest tools.test_dispatch_call_boundary` | PASS, 128 tests |
| the same for `test_lowering_plan`, `test_codegen_llvm`, `test_codegen_continuations`, `test_codegen_entry_semantics`, `test_codegen_control_effects`, `test_codegen_transfer_target_timing`, `test_codegen_runtime_modules`, `test_codegen_static_verify`, `test_codegen_code_capture`, `test_codegen_retail_allocator`, `test_codegen_hst_stubs`, `test_codegen_register_promotion` | PASS |
| the same for `test_cpu_lle`, `test_native_driver_hardening` | PASS, one skip each |
| the same for `test_direct_j_omission_mutation`, `test_recomp_helper_inventory`, `test_entry_frame_balance`, `test_lint_docs` | PASS |
| `make CC=gcc dispatch-isolation-selftest`, `dispatch-selftest`, `domain-mode-selftest`, `cosim-selftest` | PASS on head and base |
| `ruff check` on the changed Python, `tools/lint_docs.py`, `tools/tree_lint.py --check`, `tools/recomp_helper_inventory.py --check` | PASS |
| Time of `handed_sp_state` | PASS, in step with the size: 0.9 s for 48,000 words of loads and moves. The earlier N1 is fixed. |
| My round trip, every cut by `j` | PASS, 32 of 32 |
| My round trip, cuts with a register jump | FAIL, B1 |
| My switch for good with a frame left behind | FAIL, B2 |
| Random programs, base and head | FAIL, 95 results |

No covering test failed on the head, so there was no failure to compare with the base.

## Mutants

13 of mine, each in a scratch copy, run against the author's tests that hold no mutant table (their anchors would break), the plan, LLVM and module tests and the native isolation cell.

Killed (8): the take accepts a frame that ends below its entry; a runtime-placed module gets no analysis; an extra module gets none; the LLVM route of the main image gets none; that of an extra module gets none; the frame's end does not count as part of it; a copy of `$sp` taken on another stack does not survive a call; the census ignores that a body is in a chain.

Survived (5): N1 (really wrong) and the four of N3 (no wrong result found).

## Not run

- `sched-selftest`, `hle-thread-selftest`, `production-smoke`, the scheduler lane of `cosim-mutants`: they need SDL3 headers.
- `cosim-mutants`, `contrib-check` as a whole, `tools/mypy_baseline.py`, markdownlint, the modules `test_codegen_pairs`, `test_stale_code_detect`, `test_form_sweep`, `test_domain_mode`.
- LLVM bodies at run time, a save state inside a chain, a split load inside a runtime-placed module (only the author's test).
- A 32-bit build (no headers here), Windows, hosted CI, a PSP, any retail title.
- `python -m unittest tools.test_two_step_sp_load` with its mutant tables on the prototype of the repairs.

## Later: the head f01b39e3c1c3

While this review ran, the author pushed four more commits. They got no review of their own. The two tables of this review
ran again on that head, on Linux with gcc:

| Table | Right to wrong at 0c5e386fa7d5 | Right to wrong at f01b39e3c1c3 |
| --- | --- | --- |
| B1, cuts with a register jump, translated | 6 | **0** |
| B1, the same under `--stack-census` | 10 | **0** |
| B2, other stack 0x400 above, 16 cuts | 3 | **3**, 0x10 too high as before |
| B2, other stack 0x400 below, 16 cuts | 0 | 0 |

So B1 is repaired there and **B2 is still open**. The repair tried for B2 above names a function that the new head no longer
has. The rule stays the same: an entry that is away must also be named when a body ahead of it makes a frame, not only when
one frees it.

CHANGES
