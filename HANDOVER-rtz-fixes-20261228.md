# Handover: claude/rtz-fixes-20261228 (Duet A, cloud lane)

Not for landing. Every commit whose subject starts with "Handover:" only updates this file:
leave those out when joining the branch, and take the fix commits listed below.

Base: `a056151f5c3a` (claude/third-round-20261227, PR #6149's head on 2026-12-28).
No pull request is opened from this branch.

## Finished

| Issue | Commit | Tests |
| --- | --- | --- |
| #6084 Build for 3DS: export folder replacement | `e549ab544` | see below |
| #4027 Waves rest after 30 s without input (part of #4027) | `d70306944639` | see below |

### #6084

- Clearing read-only marks in a leftover no longer goes below a link or junction.
- The user's own files copied into the new export, its file list and the folders around the
  swap are flushed before the old export can be deleted; a flush that fails keeps the old one.
- A kept earlier export is named with its size, in the owner's wording of 2026-12-28:
  "An earlier export was kept in %s (%s). Check it for saves or other files you want before
  deleting it." The log line is `N3DS_EARLIER_EXPORT_KEPT: <that sentence>`.
- `docs/PLATFORM_PORTABILITY.md` gives both reasons an export is kept.
- Run on Linux, CPython 3.15.0b4: `python -m unittest tools.test_n3ds_export`: 49 tests OK,
  3 skipped (Windows only). The 5 new or changed tests fail on the code before the fix.
- Mutants killed: no flush of a copied user file (1 failure); the walk goes below links again
  (1 failure, the refusal).
- `python tools/contrib_refresh.py --base a056151f5c3a`: OK, 3 paths keep their claims.
- markdownlint-cli2 0.24.1 on the changed page: 0 issues.
- NOT_RUN (Windows only): `python -m unittest tools.test_n3ds_export -k junction -k not_gone_below`
  on Windows, where the real junction case runs; the 3 Windows-only tests of that file.
- Not added: the further tests the review listed as missing (patient rename when put back,
  newest of several leftovers, link elsewhere, space check, plain name and `NK_BUILD_ROOT` in
  the route). The issue's done line (a failing test for each of the three) is met without them.

### #4027 (the waves' rest only; the issue stays open for its other items)

- `src/ui/nk_ui.c`: the waves keep their own clock. After 30 s without a press, pointer move or
  stick push (`NK_UI_WAVES_REST_S` in `src/ui/nk_ui.h`) they hold and `nk_ui_next_wake` sets no
  wake; the next input moves them on from where they stopped. A device plugged in is no press.
- Commit says "Refs #4027", not Closes: the -O2 UI build (item 5 of the issue) is still open.
- Run: `make GAME_NAME=ci BUILD_DIR=build/linux-runtime CC=gcc nk-ui-core-selftest`: passed;
  `test_waves_rest_without_input` fails on the code before the fix.
  `make ... -j4 nk-ui-player-screens-selftest`: passed (goldens unchanged).
- Mutants killed: no rest check in the wake (rest begins 1 s late: fails at 30 s); a plugged-in
  device counted as a press (the refusal); the rested time not left out of the clock (a jump).
- `python tools/contrib_refresh.py --base <the handover commit before it>`: OK, 4 paths.
- NOT_RUN: `make CC=gcc contrib-check`, `make CC=gcc PYTHON=python player-ui-regressions` and the
  Windows and Android runs on the branch; a device check that an idle launcher's CPU use drops.

## In progress

- Nothing half done. This lane is moving to a new session on 2026-12-28.

## Next, in order

- Run on the branch: `make CC=gcc contrib-check` and `make CC=gcc PYTHON=python
  player-ui-regressions` (needs SDL3 3.4.22 and SDL3_ttf 3.2.2 built from source).
- #4009: "Build games when added" starts switched on (owner's decision of 2026-12-28).
- #4817: the refused online server line becomes "Not used: %s." (owner's decision of 2026-12-28).
- #5103: before an update downloads on a connection that may charge for data, Android asks
  "This connection may charge for data. Download the update anyway?" Checked with the Android
  lane first.

## Needs Jason

- New player text: only the owner's own wording for #6084 above. One fallback is new and mine:
  "size not read", shown in that sentence's brackets when the kept folder's size cannot be read.
- Landing: this branch sits on #6149's tree, so it lands after #6149 or in the joint pull request.
- The rights box and landing are his.
