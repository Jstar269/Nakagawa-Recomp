# Review: rtz-fixes-20261228, the later commits up to cd2b4c652ae2

Line numbers are those of cd2b4c652ae2. The earlier commits of the branch (e549ab544 to 044fbd396) were not reviewed again.

| Commit | Issue | Verdict | Why |
| --- | --- | --- | --- |
| cab769495 | #6154 | APPROVE | The worker reads only its own copy of the request, a late or foreign answer starts nothing, and no check is skipped on either start route. Two screen dead ends and four test gaps are listed below. |
| 4e0b2c7bc | none | APPROVE | Every part resolved by hand keeps what both sides need; the one text taken out (the setup's "builds by itself" note) is taken out on purpose and the commit says so. |
| c947a997b | #6109 | APPROVE | Two separate runs into two folders, compared byte for byte after the first was checked in full, inside a target that hosted CI already runs. |
| c07fb8bf4 | #6154 | APPROVE | The lists name the functions that hold the cards after the split; the test passes. |
| cd2b4c652 | #6154 | APPROVE | The order in the test is the order in `player_frame_requests`. |

## Checks

| Check | Result | Notes |
| --- | --- | --- |
| `make CC=gcc player-state-test-bin` (gcc 13.3, no SDL3) | PASS | Builds. |
| Whole `test_player_state` at cd2b4c652ae2 | PASS | 159 s, no failed assertion. Exit 77: 14 cases are NOT_RUN by name, 13 because the run is root, one because git status was unavailable in the copy. |
| ThreadSanitizer, worker part of `test_player_state` | PASS | Changed copy of the test: the reader runs on a second thread while the first runs frames, cancels, starts again, pauses, removes from the queue, moves entries of the games array and rewrites the data root. Six checks, 0 reports. The later part of the test was not reached: it forks, and the sanitizer stops there. |
| Address and undefined-behaviour sanitizers, same part, plus my own scenarios | PASS | 0 reports, leak check off. |
| `nk-ui-player-screens-selftest` | PASS | |
| `tools.test_failure_codes` | PASS | 48 tests. |
| `tools.test_production_smoke.DisplaySmokeRecordingTests` | PASS | 4 tests. |
| `tests.native.test_player_ui`, source tests | PASS | |
| `tests.native.test_player_ui`, tests that start the launcher | NOT_RUN | No SDL3 here, so no launcher program: 1306 errors say that the file is missing, and the two failures compare empty results of the same missing program. |
| The three new launcher tests of #6154 (draws on, Cancel, Remove) | NOT_RUN | Same reason. |
| `display-smoke-run` with the new second recording | NOT_RUN | Needs SDL3. |
| ruff check on the four changed Python files | PASS | |
| `python3 tools/lint_docs.py` | PASS | |
| `git merge-tree` with claude/next-pr-20261228 (791fb1d4bda2) | PASS | No conflict. |
| Whole `test_player_state` and `tools.test_failure_codes` on that merged tree | PASS | Same 14 NOT_RUN cases. |

## Blocking findings

None.

## Non-blocking findings

1. **cab769495: the Build screen stays open with nothing on it.** Input: Rebuild all is checking a disc on a slow drive.
   The person presses BUILD on another game, gets "Build already running" and presses Back to build. The disc then turns
   out to be another program. Result, reproduced in the state test: the screen is still the Build screen 50 frames later,
   with no build, stage `idle` and an empty message, and the queue has ended. Only Back leaves it. Before this commit the
   refusal came before any screen could open. The same happens when the preflight refuses the image that was chosen.
   Place: `player_app_build_disc_check_finish`, `src/player/player_state.c:32479`. This repair was tried and brings the
   library back:

   ```c
   if (check.from_queue) {
       (void)player_build_disc_answer_queued(app, answer, check.choose);
       /* Nothing builds from that disc: the Build screen has nothing left to show. */
       if (!build->is_building && app->active_view == VIEW_BUILDING_PACKAGE)
           player_app_set_view(app, VIEW_LIBRARY);
       return true;
   }
   ```

2. **cab769495: the same dead end for a build started from a game's page.** Input: a "Build already running" card is open
   when the answer "another program" arrives. The refusal is held back until the library shows, and the open card's Back
   to build leads to the empty Build screen; the refusal shows only after a second Back (reproduced). Place:
   `player_build_disc_answer_page`, line 32459. Proposed, not tried: when no build started and the open card returns to
   `VIEW_BUILDING_PACKAGE`, let it return to `VIEW_LIBRARY`.
3. **cab769495: a drive that never answers still holds more than the window.** Input: a network drive hangs during a check
   and the person presses Cancel. The worker slot stays taken (`src/player/main.c:6891`), so every later rebuild of a
   game that has a package says "Checking the disc" until the drive answers. Factory reset waits for the same worker, and
   closing the launcher waits in `SDL_WaitThread` (`main.c:6879`, called at 13611). First builds still work, and Cancel,
   the library and drawing go on. Before, the whole window froze in this case, so this is better than main; the document
   should name the limit.
4. **cab769495: "Closes #6154" is not the whole issue for encrypted games.** The commit says that the preflight still
   compares their decrypted copies with the disc's program files on the drawing thread. Keep the issue open or open a new
   one for that part.
5. **cab769495: the command line build takes one answer only.** `main.c:7898` runs one check and then waits while
   `is_building` is true. If package.json loses its disc record during the read and has one again at the restart, a second
   check begins that nobody runs, and the command never ends. It needs another program to write the package at that
   moment. `while (app->build_session.checking_disc)` in place of `if` removes it.
6. **c947a997b: the sound comparison shows less than the text says.** The fixture is silent and the check before it
   demands that, so equal sound files prove only equal length.
7. **c947a997b: nothing notices when the second recording is left out.** See mutant R2. A source test that asks for
   `repeat=MATCH` in the offscreen leg would do.

## What was checked in the worker and holds

- Ownership: the job belongs to the frame loop. The worker writes the answer, sets `finished`, then sends an event that
  names no job. The loop copies the answer, joins the thread and frees job and request.
- The request holds copies of the root, disc ID, variant, paths and checksums. The worker reads no field of `PlayerApp`.
- An answer is refused unless session, variant and image are the ones that wait. The game is looked up again by disc ID
  and path when the answer comes, so an added, removed or sorted library gives no wrong index.
- The answer waits while a removal runs or a launch is pending.
- Several images with one disc ID (tried in the state test): the chosen image builds without a second read; if its card
  was removed meanwhile, nothing is built and the entry ends as a missing disc; if its program name no longer fits, the
  preflight refuses it.
- Both start routes keep platform, running build, stopping build, open package check, 60 FPS package, preflight, builder
  program and data folder ahead of the check, and the build tools after it. The preflight rows left out for a build
  (package, data folder, fonts, sound) come after the last one that can stop a build.
- Play on the game that is checked is refused as for a running build, because the session counts as building.

## Mutants

| Mutant | Change | Result |
| --- | --- | --- |
| M1 | An answer of an older session is taken | KILLED |
| M2 | The answer's image is not compared | KILLED |
| M3 | The queue's lost ownership of the session is not checked in `player_app_build_disc_check_finish` | SURVIVED the whole test |
| M4 | `just_checked` is true for any answer (line 15555) | SURVIVED the whole test |
| M5 | The build goes on from another image's card when the library changed (line 32425) | SURVIVED the whole test |
| M6 | An image chosen among several is built with no preflight and with the session's empty path | SURVIVED the whole test |
| M7 | A cancelled read counts as another program | KILLED |
| M8 | Cancel leaves `checking_disc` set | KILLED |
| R1 | c947a997b: only the lengths are compared | KILLED |
| R2 | c947a997b: the second recording is never made | SURVIVED the unit tests; `display-smoke-run` would still pass |

M4, M5 and M6 matter. No test takes a Rebuild all entry with several images past the answer: `queued_disc_choice` cancels
the session before `player_app_build_disc_check_finish`. The code is right in the scenarios I tried, but a later change can
break it unseen. One test closes M6: two images of one disc ID, the second is the package's; run step, take, read and
finish, then assert that the build runs with the second image's path and that the entry ends as done. A second one that
removes the chosen card during the read guards the library change. A chosen image that differs from the package's variant
guards M4.

## What a lander must watch

- The merge with claude/next-pr-20261228 has no conflict and its state test passes. The base has moved by three commits
  since the join.
- `player_app_start_package_build` now returns true while only the check runs. New callers must not read it as "a build
  runs"; the callers in the tree are right.
- The three new launcher tests and the second recording have not run here. Read their hosted result before landing.
- The queue's row and the card use the existing text "Checking the disc"; there is no new player text in cab769495.

## Not run

- Everything that needs SDL3: the launcher itself, the frame loop's `player_build_disc_tick`, its thread under a
  sanitizer, the three new launcher tests, and `display-smoke-run` with the recording. The tick was judged by reading.
- Windows, macOS and Android builds, and a real slow or hanging drive.
- The commit's claim that the old recording rule makes the two recordings differ.

APPROVE
