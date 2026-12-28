# Handover: claude/rtz-fixes-20261228 (cloud lane "rtz-fixes")

Not for landing. Commits whose subject starts with "Handover:" only change this file: leave them
out. No pull request is opened from this branch.

## How to take it in

The branch is already joined with claude/next-pr-20261228 at `027ea6877436` (PR #6159), in the merge
commit `4e0b2c7b`. Code head: `cd2b4c652ae2`. Merging the branch into the joint change brings only what is listed here. To take
single commits instead, cherry-pick them in this order and read "Where the two met" for the places
that need the merge's answer.

| Issue | Commit | Closes |
| --- | --- | --- |
| #6084 Build for 3DS: the kept earlier export | `e549ab544` | yes |
| #4027 The waves rest after 30 s without input | `d70306944` | no, see "Needs Jason" |
| #4817 "Not used: %s." for a refused address | `3dd5fa6e` | yes |
| #4009 "Build games when added" | `81dc5b63`, tests `122e6b49` | yes |
| #5924 No Open data folder and Open logs on Android | `044fbd39` | yes |
| #6154 The disc check before a rebuild runs in a worker | `cab76949`, test lists `c07fb8bf` `cd2b4c65` | yes |
| #6109 Two recordings of one run are the same bytes | `c947a997` | yes |
| #5103 Android asks before a download that may cost money | on claude/rtz-android-20261228 (`d35fe62b`, `5f0eb62c`) | there |

Each has a test that fails without it and at least two killed mutants, one of them a refusal.

## Where the two met (`4e0b2c7b`)

- The new setup asks whether to build the game it adds. "Build games when added" doesn't answer for
  it: Skip is kept with the switch on, and the setup's yes queues the game once. A test and a killed
  mutant hold both. #4009's own setup texts are gone; the joint change's stay.
- The queue starts the setup's own game through #6154's shared start
  (`player_rebuild_queue_start_entry`), with the joint change's cards and its tools question.
- `docs/PLAYER_UI_DESIGN.md`, `player_ui_nk.h`, `nk_ui.c`, `test_player_state.c` and
  `test_player_ui.py` keep both sides.

## What a reviewer should look at

- #4009 covers every game BUILD GAME would build, experimental ones included. A game added again
  without a package is queued too. An automatic add never resumes a paused queue. Without build
  tools the first automatic start shows the same question or card as BUILD GAME, then the queue waits.
- #4009: the launcher's test build keeps the switch off unless `NK_UI_TEST_BUILD_WHEN_ADDED` is set.
- #6154: for an encrypted game the preflight still compares its decrypted copies with the disc's
  program files on the drawing thread. "Disc missing" after Rebuild all now appears at the game's
  turn, not at the press. The queue page and the game's page offer Remove during the check.
- #6154: "Checking the disc" is longer than the other words on a library card. Nobody has looked at
  it on a screen.
- #6109: the smoke's guest draws into its own framebuffer and uses no graphics lists.

## Tests

Run on Linux with CPython 3.15.0b4, SDL3 3.4.22 and SDL3_ttf 3.2.2:

- `make CC=gcc contrib-check` with base `027ea6877436`, on `cd2b4c652ae2` without this file: PASS.
  Skipped: `tools.test_matrix_report` (nightly tier).
- `make CC=gcc PYTHON=python player-ui-regressions` before the join, on `122e6b49`: PASS, 689 tests,
  22 skipped.
- The same on the join `4e0b2c7b`: 703 tests, 22 skipped, 2 failed. One read the order of the
  frame's calls, which #6154 changed; it is fixed on the branch. The other,
  `test_remove_keeps_drawing_and_drops_presses_made_meanwhile`, ran out of its wait while the PC was
  under full load, and passed 3 of 3 times alone. The whole suite was not run again after that.
- `test_player_state` on the join: PASS, with cases that need Windows or a user without root left out.
- `nk-ui-player-screens-selftest` on the join, before its last merge (which changes no screen): PASS.
- The recording smoke in both of its forms: PASS, `repeat=MATCH`.

NOT_RUN: Windows, macOS, an Android device or NDK build, hosted CI on this branch. Windows is where
the 3 Windows-only tests of `tools.test_n3ds_export` and the junction case of #6084 run.

## Needs Jason

New player text, word for word:

- #4009, the switch's sentence: "A game you add goes into the build queue by itself. When this is off,
  choose BUILD GAME on the game's page." The name "Build games when added" is his.
- #6084, only when the size can't be read, in the brackets of his sentence: "size not read".
- #6154, no new words: "Checking the disc" now also shows on the library card, the queue's row and the
  Build screen.
- His own words, used as decided: "Not used: %s.", "This connection may charge for data. Download the
  update anyway?" and the sentence about the kept export.

Decisions:

- #4027 can be closed by hand once this lands, if the lighter look in its second part gets an issue
  of its own. The UI's `-O2` build, named as open there, is on `main` (`NK_UI_OPT` in `mk/nk_ui.mk`,
  the same in CMake, held by `tools.test_build_system_parity`).
- The rights box and landing are his.
