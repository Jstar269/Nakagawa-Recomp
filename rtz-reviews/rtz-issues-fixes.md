# Review: rtz-issues-20261228, seven fixes 5ea757916^..b273ddfb2

Reviewed at `b273ddfb2`, base `main` at `26371af4ca8b`. Each commit is judged alone, as it would land. The branch also
holds `RTZ_ISSUES_HANDOVER.md` from an earlier commit; it is not one of the seven and was not reviewed.

| Commit | Issue | Verdict | Why |
| --- | --- | --- | --- |
| `5ea757916` | #308 | APPROVE | The eDRAM image is read as halfwords, so the pixel at `0x04084000` is the one in VRAM; the test fails with 32-bit loads. |
| `8af106115` | #5739 | APPROVE | Two sentences changed, no other text still says that the job has not run. The run itself could not be looked up here. |
| `d123bdd9a` | #1386 | CHANGES | The runtime part is right. The probe part still calls ShutdownStart on a RUNNING dialog when its window ends, and the register says that it no longer does. |
| `353d54641` | #4084 | APPROVE | With the switch on (the default) nothing changes; with it off the results and the event are the recorded ones, on the library's thread. |
| `973606bee` | #5583 | APPROVE | Inspect still changes nothing, and the new line appears only for a copy with a record from another image. |
| `16c785e7a` | #343 | APPROVE | The six equal cells and the three gap cells are what the text says; one half of one gap cell is checked at two pixels only. |
| `b273ddfb2` | #6158 | APPROVE | Both refusals are in the right place and leave the track as it was; "MEASURED" is too strong a word for the record behind them. |

## Checks

| Check | Result |
| --- | --- |
| `make CC=gcc GAME_NAME=ci BUILD_DIR=build/linux hle-thread-selftest` as written | NOT_RUN: it stops at `src/rt/ge_thread.c`, which includes an SDL3 header that is not here |
| The same target with `SR_SDL3VK` off, `-O0`, no `-lSDL3 -lvulkan`, the host-thread GE tests taken out of a scratch copy of the test file | Built with `-Wall -Wextra`, no warning in the four changed runtime files |
| Whole selftest in that build, at `b273ddfb2` | 3 failing checks, all about a host thread that reads the disc |
| Whole selftest in that build, at the base | The same 3 failing checks, so none comes from these commits |
| The new and changed native tests, and all ATRAC tests, in that build | PASS (64 test functions) |
| `tools.test_psp_oracle` (962 tests) | PASS, 2 skipped |
| `tools.test_hle_manifest` (223 tests) | PASS |
| `tools.test_library_build` (90 tests) | PASS, 1 skipped |
| `ruff check` on the six changed Python files | PASS |
| `python3 tools/lint_docs.py` | PASS |
| `python3 tools/regen_all.py --check` | PASS; 6 outputs SKIP (toolchain, private input, or the handover file's new path) |
| `regen_all --check` after `d123bdd9a`, `353d54641` or `b273ddfb2` alone on the base | PASS for each |
| Cherry-pick of each commit alone onto the base, and alone onto `origin/claude/next-pr-20261228` (`027ea6877`) | No conflict |
| Cherry-pick of all seven in order onto `origin/claude/next-pr-20261228`, then `regen_all --check`, `lint_docs`, `test_psp_oracle`, `test_hle_manifest` | No conflict, PASS |

## Blocking findings

**1. `d123bdd9a`: the attended probe can still make the call that hung and powered off the PSP.**

- Input: launch case 189 (or 190, 191) from this tree on a PSP, and let nobody dismiss the dialog within the 90-second
  window. This is the likely case and not a rare one: this tree's probe draws no frame, so the dialog runs behind a black
  screen, as on boot 276, and there is nothing on the screen to dismiss.
- Result: after 5400 polls the drive leaves its loop with `r->last` at RUNNING and calls
  `hle_ud_attend_shutdown(r, r->last)`. That is `sceUtilityNetconfShutdownStart` on a RUNNING dialog, the call that
  never returned on boot 276 (on boots 204, 206 and 211 it answered `0x80110001`, so it does not hang every time). The
  commit moves it from about half a second to about 90 seconds after the start; it does not remove it. When it hangs,
  the console powers itself off and the run's two records are never written.
- Where: `tests/fixtures/psp_oracle/probe_hle_measure.c:6441`. The comments at 5748 and 5755 say that this call is
  still made. `tools/psp_oracle/manifest.json:10938`, `:10958` and `:10974` ("so the probe no longer makes that call"),
  `docs/HARDWARE_ORACLE.md:5971` and `tests/fixtures/psp_oracle/README.md:762` say that it is not. A person who plans a
  run reads the second group.
- No test sees it: `test_the_attended_drive_waits_for_the_person_and_cancels_nothing_early` counts five calls of the
  helper, and this one is the fifth.
- Repair, tried here (`HleUtilityAttendedProbeTests` stays green):

  ```c
      /* The window ended with the dialog still up, and the run is recorded as stuck. A RUNNING dialog
         gets no ShutdownStart: on boot 276 that call never returned. */
      if (r->last != HLE_UD_STATUS_RUNNING) {
          hle_ud_attend_shutdown(r, r->last);
      }
  ```

  Add `self.assertIn("if (r->last != HLE_UD_STATUS_RUNNING) {", drive)` to that test, and correct the comments at
  5746-5749, 5753-5755 and 6395-6398 (6396 still says "once in RUNNING (the probe poll)").
- Another way: `1403c7e8b` on `origin/claude/psp-inputs-20261228` already does all of this. It makes ShutdownStart at
  FINISHED, SHUTDOWN and NONE only, draws the frame with bounded GE waits, and enters boots 278, 280 and 286 in the
  register. Its probe, manifest, README and register parts conflict with those of `d123bdd9a`. Then only the runtime
  part of `d123bdd9a` is needed: `src/rt/hle_utility.c`, `tests/native/hle_thread_selftest.c`,
  `tools/hle_registry_meta.py` and the regenerated `docs/HLE_AND_WORKAROUND_INVENTORY.md`.

## Non-blocking findings

1. `b273ddfb2`: `src/rt/hle_audio_codec.c:235` and `:2133`, and three `limitation` texts in
   `tools/hle_registry_meta.py` (499, 516, 680), call the two answers MEASURED or measured and name `PSP-AT3-006`. That row is `NOT_RUN` in the
   manifest and at `docs/HARDWARE_ORACLE.md:5730`, and the section with the values calls itself a maintainer report that
   does not change the campaign status. Say "maintainer report, boot 462 (#6158)" until the row has its record.
2. `d123bdd9a`: `docs/ONLINE_FEATURES.md:651-652` still says that the Game Sharing dialog "finishes cancelled". It now
   finishes with the error `0x80110703`.
3. `d123bdd9a`: two comments in `src/rt/hle_utility.c` disagree. Lines 653-654 call game sharing's ShutdownStart while
   RUNNING UNMEASURED; line 1201 calls it captured, which is right (boot 211, `0x80110001`). Neither says that netconf's
   did not return on boot 276, though the runtime answers `0x80110001` there.
4. `d123bdd9a`: the unattended cases 161 and 166 still call ShutdownStart on a RUNNING dialog, by design, and got
   `0x80110001` on boots 204, 206 and 211. Their `risk` texts do not mention boot 276.
5. `353d54641`: no test has the switch off with Online play or Local play on, which the commit promises is unaffected.
   See the surviving mutant. Add the case before the switch goes off by default.
6. `353d54641`: the event value rests on one sentence about boot 315 (`e8f144a2e`) that was already on `main`. That
   commit is not in the clone, and the manifest row `PSP-HLE-ADHOCCTL-SWITCH-001` does not name the boot. The commit's
   text and the register call it an earlier capture, which is honest.
7. `16c785e7a`: for `565-warm-noflush` the first four rows are compared at two pixels, so a wrong 5650 texel in the
   other 62 passes this test (the `ge-raster` cells catch the one tried). A stronger check costs four lines and was run
   here: copy rows 0 to 3 of each gap window over rows 8 to 11 and compare the digest with the PSP's. All three are then
   exactly the PSP's (`3f113e05575a6f25` twice, `2f0cb917eddd4fe5`). This also proves that the old texels are the only
   difference:

   ```c
       static const uint8_t gap[] = {WARM_NOFLUSH, WARM_TEXSYNC, WARM_565};
       for (size_t i = 0; i < sizeof gap; i++) {
           memcpy(windows[gap[i]] + 8u * GRT_WW, windows[gap[i]], 4u * GRT_WW * 4u);
           expect(grt_digest(windows[gap[i]]) == s_grt_psp[gap[i]].psp,
                  "ge-rtt: with the old texels in its second half the window is the PSP's");
       }
   ```

   It belongs after the two comparisons at the end of `test_ge_rtt_cells_match_psp`, because it changes the windows.
8. `973606bee`: `tools/nk_cli.py:8089` says that what follows describes the other image's program even when only a
   module in the folder is from the other image and the program is not. Rare, because both are normally decrypted
   together.

## What was tried without a finding

- Values of `d123bdd9a`: `1403c7e8b` holds a second transcript of boots 278 and 280 (FINISHED at vblank 185 and 150,
  result 1, `0x80110703` in both words). It agrees with this commit's.
- Game sharing: both words are written in the one place that sets FINISHED; Abort belongs to the message dialog only;
  `+0x4c` lies inside the shortest accepted block (`0x50`); InitStart leaves `+0x4c` alone.
- Switch off: the event goes out on the library's thread through the path that `ALREADY_CONNECTED` already uses, no
  request stays in flight, no group is entered, and Term clears what is left.
- Inspect: no line for the same dump, for a copy without a record, or for a copy that the person changed since. A
  damaged record is named. `--json` output is untouched, because the lines go to stderr.
- ATRAC: the size check comes before an ID is taken, so none leaks. The late loop count uses the same test as the
  decode refusal, a seek makes the track take a count again, and an ID keeps its track after a refusal.

## Mutants

| Commit | Mutant | Result |
| --- | --- | --- |
| `5ea757916` | the image read with 32-bit loads | killed |
| `d123bdd9a` | the old result 1 | killed |
| `d123bdd9a` | `+0x4c` written for every dialog type | killed, by the gamedata tests of the whole suite |
| `353d54641` | the old error code with the switch off | killed |
| `353d54641` | the switch reads off by default | killed |
| `353d54641` | Online play and Local play also obey the switch | **survives** (finding 5) |
| `973606bee` | inspect really renews the copy | killed |
| `973606bee` | the line only for a disc that has encrypted files | killed |
| `973606bee` | a damaged record is not named | killed |
| `16c785e7a` | bit 1 of blue dropped from a 5650 texel | **survives** in `test_ge_rtt_cells_match_psp`; killed by the check in finding 7 and by the `ge-raster` cells |
| `b273ddfb2` | no 44-byte check for the calls that give an ID | killed |
| `b273ddfb2` | the limit at 45 | killed |
| `b273ddfb2` | the limit at 43 | survives; the same answer for every RIFF piece, because the next check refuses it with the same code |
| `b273ddfb2` | a late loop count is taken | killed |
| `b273ddfb2` | "ended" ignores loops that are still to come | killed |

## What a lander must watch

- `d123bdd9a` collides with two other branches: `8c58dc96d` on `origin/claude/rtz-branches-20261228` (probe and
  `tools/test_psp_oracle.py`; it leaves the same call at the end of the window) and `1403c7e8b` on
  `origin/claude/psp-inputs-20261228` (probe, manifest, README, register, fixture Makefile and test). Take the probe part
  from one place only, best `1403c7e8b`.
- Until that is settled, nobody should launch cases 189 to 191 from `main` or from this branch.
- Do not take `RTZ_ISSUES_HANDOVER.md` along. It is a new public path without an admission.
- `973606bee` and `8af106115` close their issues; the other five say "Tracks" and leave theirs open.
- `16c785e7a` also puts its test on the list that runs on the GE thread. Only a build with SDL3 runs that list, so read
  the hosted run for it.

## Not run

- Any build with SDL3 or Vulkan, any Windows build, and the tests that need the GE's own host thread.
- The probe was not compiled, because no PSP compiler is here, and nothing ran on a PSP.
- Nothing was read from the network: issues #1386, #4084 and #6158 and Actions run 52287185779 were not opened. The
  values were compared only with what the repository and its fetched branches hold.
- markdownlint and `contrib-check`.

CHANGES
