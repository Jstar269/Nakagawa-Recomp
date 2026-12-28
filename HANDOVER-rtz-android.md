# Handover: Road to Zero, Android lane (lane 7)

This file is a hand-over note for the lead sessions. Drop it before anything on this
branch lands. Written by an AI agent (Claude Code, a cloud session) for the maintainer.

## Finished

### #5381, Android updater (#5102 parts 4 and 5), milestone v0.1.1

- **Pushed head:** `0dfdcbf337a1` on `android/update-check-download-5102-clean-20261221`,
  pushed 2026-12-28 on the maintainer's "Push it". The PR body has an update below its
  `<!-- updates after the rights tick -->` line; the rights box is still ticked.
- **What it holds:** #5381's own commit, merges of main up to `d9bf2d19`, and
  `15d5b0b302c4`, which fixes the three "must change" items of the Dec 22 review:
  1. Install waits at most five minutes for Android's answer
     (`AppUpdate.answerTimeoutMillis`), then abandons the session and lets a new Install start.
  2. Opening "Install unknown apps" catches a missing page: the app's own page, then the
     list of all apps, else a refusal.
  3. `NK_ANDROID_UPDATE_NO_WINDOW` keeps the download for Install; after a refused install
     on a device the page offers the release page.
  Each has a test that fails on the old code (five mutants killed).
- **Tests run at `0dfdcbf337a1`, Linux x86-64, GCC, no SDL3:** every native test from
  `make -n native-core-tests` passes except host skips (`test_nk_achievements`,
  `test_nk_ui_sdlr`, `test_nk_ui_vk`, one root-only `test_update_check` case) and
  `test_disc_expand`, not built here; `test_player_state`; `nk-ui-player-screens-selftest`;
  501 Python tests (`tools.test_android_build`, `tools.test_platform_seam`,
  `tools.test_failure_codes`, `tools.test_lint_docs`, `tools.test_build_system_parity`,
  `tools.test_native_host_backends`, three `tests.native.test_player_ui` classes);
  `gcc -fsyntax-only -D__ANDROID__` on `update_check.c`, `package_builder.c`,
  `ui/scr_settings.c`; Betterleaks on the new commits: no leaks.

### This branch: #5381 refit on main `b11c4be0`

- **Head:** the commit before this file, `0ea56f6f3` ("Merge main into the Android updater").
  Three clashes settled:
  - `src/player/update_check.c`: kept `nk_update_android_install_outcome` and main's new
    `nk_update_download_unchanged`.
  - `src/player/main.c`: main's rule that a check does not keep an unpacked download, with
    #5381's `memcpy` of the path (same-size buffers).
  - `tests/native/test_update_check.c`: both test calls.
- **Tests at that head:** the same native tests (as above; `test_player_state` now reports
  12 NOT_RUN cases on this host and exits 77), the screens self-test, `test_update_check`
  including the Android outcomes, 444 Python tests (`tools.test_android_build`,
  `tools.test_platform_seam`, `tools.test_failure_codes`, `tools.test_lint_docs` and the
  three player UI classes), and the Android syntax check. All pass.
- **Note:** on Android `nk_update_download_unchanged` returns false, so a Check again after
  a download forgets the APK and the player downloads it again. Safe, but a later change
  could hash the APK there too.

## Half done, and the next step

- **#6149 (`claude/third-round-20261227`, `c6338208737b`):** this branch clashes with it in
  `docs/FAILURE_CODES.md`, `src/player/package_builder.c`, `src/player/package_builder.h`,
  `src/player/ui/scr_settings.c` and `src/player/update_check.h`. Not resolved here. The
  desktop lead's next joint pull request changes the launcher again, so redo the refit once
  that is pushed: merge its head into this branch, settle those files, rerun the tests above.
- **#5211, Android part:** 6149 fixes Cancel of a download on Windows and Linux but not on
  Android. Not started. Next step: look at `android_http_cancelled` in
  `src/player/package_builder.c` and `HttpsGet.java`, and give the Android request the same
  stop that 6149 gives libcurl, with a test in `tools/test_android_build.py`.
- **Then #5061 and #5130.** #5130 has an open draft, #5887 (`claude/nakagawa-recomp-lead-1rxo32`);
  check it before starting.

## Not run, or needs a device

- No NDK, Gradle Android build or Android SDK here (Gradle is installed, the SDK is not).
- No device or emulator: all of #5381's Android install path is still untested on one.
- markdownlint (needs a package install), the strict C compile of `main.c` (SDL3), Windows.

## Needs the maintainer

- Whether five minutes is the right wait for Android's answer.
- The review's six "should change" items on #5381 are still open, including what Android 11
  players should see after giving the install permission (Android 11 closes the app then).
- Admitting `AppUpdate.java` and `HttpsGet.java`, and the raised counts in
  `tools/test_platform_seam.py`, as the Dec 22 review said.
- **New player text:** none on this branch or on #5381's new commits.
