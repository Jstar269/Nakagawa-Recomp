# Review: unpack-on-first-build-4266-20261228 3f1866a93981

Code head e4d6cf930 (3f1866a93981 is the author's report, empty). Host: Linux, gcc, no SDL3, no Windows, no Wine.
The unpacker held against everything I tried on Linux. The branch's own code has no finding that blocks. Landing on
today's main needs hand work in 11 files, and two more places merge without a conflict and then crash the packer.

## Checks

| Check | Result |
| --- | --- |
| `test_package_builder` (all) and `--packed-tools` | PASS, 2 parts NOT_RUN (Windows only) |
| `test_player_state` (all) and `--build-tools` | PASS (exit 77: 12 parts are not for this host) |
| `nk-ui-player-screens-selftest` (needs no SDL3) | PASS |
| `tools.test_stage_install`, `test_publish_audit` | PASS, 471 tests, 14 skipped |
| `tools.test_player_package_route`, `test_prereq_fetcher`, `test_package_notices`, `test_sbom_binding`, `test_showcase`, `test_ci_trust_verdict` | PASS, 706 tests, 35 skipped |
| `tools.test_bundle_build_inputs`, `test_disc_verify`, `test_lint_docs` | PASS, 176 tests, 1 skipped |
| `tools.test_android_build` | PASS, 8 skipped |
| `ruff check tools tests`, `python3 tools/lint_docs.py` | PASS |
| Own harness around `package_builder_unpack_tools`, with address and undefined-behaviour checks: killed at 31 points, then started again | PASS: never trusted, the next run is whole, no leftovers |
| Same harness: stopped at 4 points, the last one after the last byte | PASS: nothing left |
| Same: four processes at once, six rounds; the holder killed while another waits | PASS: one unpacks, the others use it |
| Same: one wrong hash; `source/../../../x` in the archive and in the list; the same name twice; the same name in other case; a folder entry; a list cut short; an empty list; sizes that overflow 64 bits | PASS: each refused, nothing written outside |
| Same: 5 TB in the list; no free inodes half way; a file-size limit | PASS: `DISK_FULL` before writing, `DISK_FULL`, `DISK_WRITE_FAILED`; no leftovers |
| Same: newer release, then the older one again; a held build lock | PASS: the other folder goes, and stays while a build lock is held |
| Same: data folder with a space and non-ASCII letters; portable copy moved after unpacking | PASS |
| Five ways to hide bytes in `source.zip` from `tools/publish_audit.py` | FAIL: all five pass the audit (N2) |
| 25 mutants | 22 killed, 3 survived, none of them a wrong result |
| Trial merge with fcf4af5f48aa | one conflict, tests PASS after it |
| Trial merge with main 26371af4ca8b | 11 files conflict; resolved in a scratch tree, 2 silent breaks repaired there, tests PASS (below) |

## Blocking findings

None.

## Non-blocking findings

**N1. A virus scanner can stop the whole unpacking (`src/player/package_builder.c:3135-3146`). Repair this before a release.**
Input: Windows, first BUILD GAME, a scanner that opens a just written file without sharing it for writing. Each of the
about 2,900 files is written, closed, and then opened a second time with `"r+b"` only to flush it. A sharing violation
on one of them ends everything: the 267 MB are removed and the card says the tools could not be unpacked. There is no
second try here, though the renames have one (`nk_rename_wait_utf8`), and main waits for scanners in the same way
(`replace_folder` in `tools/nk_core/package_cache.py`, #308). Assumed, not measured: I have no Windows.
Fix: do not close and open again. In `unpack_put` keep the open `FILE *` in the slot (`FILE *open[UNPACK_SYNC_FILES]`
beside `unsynced`); in `unpack_sync_file` call `nk_platform_sync_file` and `fclose` on it. On a stop or a failure close
the ones that are left before the `.part` folder is removed. 128 open files are below the limit of 512 of the Windows
C library and the usual 1,024 on Linux.

**N2. The audit does not look between the files of the two inner archives (`tools/publish_audit.py:2075-2079`).**
Input: 14,000 bytes put into `source.zip` before its first entry, between the last entry and the directory, in an extra
field, in an entry comment, or in the archive comment. Result: `artifact audit` passes in all five cases. In the first
case the launcher's own reader refuses the archive (`ZIP_CENTRAL_DIRECTORY`), so a ZIP that passed its audit could not
build one game. The outer ZIP has the same gap since before, but until now each file in it had to match a pin; these
two do not. The project's own packer writes nothing of this kind, so it takes a damaged or foreign file.
Fix: in the loop over `ARTIFACT_PACKS`, refuse an archive with a comment, with an entry that has an extra field or a
comment, or whose length is not exactly what its entries need: for each entry `30 + name + packed size` in the local
part, `46 + name` in the directory, and 22 at the end, with each entry starting where the one before ended. Test: the
five cases above.

**N3. A portable copy in a deeper folder stops at the first build with `PATH_TOO_LONG`.**
Input: `portable.txt`, long paths off (the Windows default), the release in a folder of 68 characters or more, for
example `C:\Users\<5 letters>\Documents\Games\PSP\nakagawa-recomp-v0.1.1-windows-x64` (69). The longest file of the source tree has
158 characters with `source/`, and `\bin\data\tools\<12 digits>.part\` adds 34. The whole ZIP of v0.1.0 worked up to 100.
The card names the cause and the remedy, so nothing is lost. The usual data folder is fine up to a user name of 39.
Fix: one line in `docs/SETUP.md` at the portable copy, or a shorter name than `.part`, which costs 5 characters.

**N4. A full disk also blocks "Report a problem" (`player_unpack_failed`, `src/player/player_state.c`).**
Input: a packed copy whose tools are not unpacked, less than about 280 MB free, Report a problem. Result: the card
"Not enough disk space" and back to Settings; no report can be made. With v0.1.0 it could. Optional: open the page after
such a failure, which then shows the command as it does without Python.

**N5. After an update the old release's folder counts as used space (`package_builder.c:3398`).**
Input: 200 MB free, 267 MB of the old release in `tools\`. Result: `DISK_FULL`, though the old folder goes right after.
Optional: when there is too little room and no build lock is held, remove the other releases first and look again.

**N6. Settings text.** "This deletes the downloaded build tools folder" is wrong for a packed copy, which downloaded
nothing. Better: "This deletes the unpacked build tools and everything in their folder. The next build unpacks them
again."

## The author's claims I checked

- Points 1 to 4 and 7 of the report hold. The game's cache key does not change with the folder name: the build identity
  comes from file contents and names below the source tree.
- The hash is taken from the bytes in memory that are then written, so a file cannot be changed between check and write.
  After the rename only sizes are checked, as for the loose folder before.
- A removed release folder loses its name first, so on Windows one in use stays whole. Not tried on Windows.
- The original-bytes scan opens both archives (mutant P4 is noticed). Licences stay readable outside (P5).
- `SHA256SUMS.txt` covers what the ZIP holds. The SBOM is made and checked on the whole layout, so both agree there.
- Point 5 (`player_open_page_restore`) is right but not complete for today's main: see below.
- 8c8ab6d5b (text only) and 77f3350d8 (one test): nothing to say against them.

## fcf4af5f48aa (repairs of the earlier review), missing in this branch

None of its repairs is here: font, music and disc list always from `../bin/assets` beside a folder named `source`; the
music's `PROVENANCE.md` beside the track; `BUNDLE_INCOMPLETE` for a missing DLL and the required headers; the notices
check in `verify_bundle`; `git verify-pack` for shared sources; optional components in the SBOM; START HERE for Linux.
None of them works against the packed form: an unpacked `tools\<name>\source` has no `..\bin`, so it uses its own
assets, and those are complete. Merge it before landing. One conflict, `tools/stage_install.py`, `stage_release_docs`: take
the lines of fcf4af5f48aa and leave out " This can take a few minutes.". With that, `test_stage_install`,
`test_publish_audit`, `test_prereq_fetcher`, `test_disc_verify`, `test_bundle_build_inputs` and `test_sbom_binding` pass.

## Mutants

Each built and run in a scratch copy.

| Mutant | Result |
| --- | --- |
| C1 no hash check before writing | killed |
| C2 no check for free space | killed |
| C3 size of an unpacked file not compared | killed |
| C4 a second archive may write a file again | survived; harmless, the bytes must match the same hash |
| C5 other releases removed while a build runs | killed |
| C6 the file in `bin/assets` always wins | killed |
| C7 unsorted list accepted | killed |
| C8 list path outside `source/` and `prereqs/` accepted | killed |
| C9 Cancel after the last file ignored | killed |
| C10 a waiting window ignores Cancel | killed (the test never ends) |
| C11 files not put on the disk | survived; needs a power cut or a test seam that counts the calls |
| C12 leftovers not removed before the space check | survived, see below |
| C13 `..` in the list accepted | killed |
| S1 unpacks again and again | killed |
| S2 Remove build tools while unpacking | killed |
| S3 factory reset while unpacking | killed |
| S4 old loose `source\` decides what is out of date | killed |
| S5 the queue does not wait for the unpacking | killed |
| P1 audit does not compare the list | killed |
| P2 audit does not check the folder of an archive | killed |
| P3 audit does not compare the checksums | killed |
| P4 original-bytes scan does not open the archives | killed |
| P5 licence texts packed | killed |
| P6 list without the assets of `bin/` | killed |
| P7 linked files packed | killed |

C12 matters a little: a `.part` folder of 267 MB from a crash would then be the reason for `DISK_FULL` at every later
try. A test: leave a `.part` folder, and look in the free-space seam that it is gone already.

## What a lander must watch

Merge of 3f1866a93981 with main 26371af4ca8b. I resolved it in a scratch tree; there `test_player_state`,
`test_package_builder`, `test_stage_install`, `test_publish_audit`, `test_player_package_route`, `test_prereq_fetcher`,
`test_package_notices`, `test_lint_docs`, `test_ci_trust_verdict`, ruff and the documentation check pass.
`src/player/main.c` was read, not compiled (no SDL3).

**Merges without a conflict and then breaks. No release can be packed until both are repaired; the tests notice both.**

1. `tools/lint_docs.py`, `linked_files`: main removed `_BADGE_LINK_RE`; the branch's new function still names it
   (`NameError` in `--stage-release-docs` and `--portable-zip`). Take it out of the tuple; main's `MARKDOWN_LINK_RE` finds
   both links of a badge.
2. `tools/nk_core/package_cache.py`, `source_build_identity`: main's `analyzer_sources_sha256` now takes the source
   root, not its `tools/` (`FileNotFoundError`). Write `analyzer_sources_sha256(Path(source_root))`. The small layouts
   in `test_publish_audit._packed_reference` and `test_stage_install.PackedZipTests` then need every file of
   `ANALYZER_SOURCES`.

**Conflicts where a wrong choice does harm.**

3. `player_app_start_package_build_view` (`player_state.c`): the parameter `queued` is now `entry` and `from_queue`, and
   they are not the same: Play online's build has an entry and is not the queue's. Give `player_prereq_resume_as` both:
   `from_queue` as it is, `pinned = entry && entry->pinned`, and the variant from `entry`; a `pinned` only for the queue
   would resume Play online's build with another version of the game. Open the progress card with `if (!from_queue)`;
   with `if (!entry)` that build would unpack with nothing to see.
   Keep main's check of the disc's program before the unpacking block, and use `install_root` (not `app->install_root`)
   in `package_builder_resolve_bundled_tools` and in main's `package_builder_check_python_in_root`.
4. `player_open_page_restore`: `player_defer_background_card(app, &app->last_error)`, as the author says. Also needed: in
   `player_prereq_resume_build` keep main's `behind_card`, and call
   `player_open_page_keep(app, queued && app->prerequisites.unpacked && !behind_card)`. Otherwise the open card is back
   in place before main's `player_retry_failed_entry(&app->last_error, entry)`, which then changes the wrong card. With
   an open card and an older one waiting, my extra test showed both kept and the new one behind them.
5. `player_tools_download_running` also counts `PLAYER_PREREQ_UNPACK`, as the author says. Then the branch's own
   "Build already running" block below it is never reached and can go, and the last assertion on that card in
   `test_packed_tools_build` becomes `return_view == VIEW_BUILDING_PACKAGE`.
6. Factory reset: main moved the function. Taking main's side drops the line
   `app->prerequisites.phase == PLAYER_PREREQ_UNPACK ||` from its list of running work. Put it back, and keep
   `s_unpack_job` in `player_factory_reset_busy`.
7. `main.c`, `player_frame_requests`: `player_unpack_poll(app);` goes after main's `if (...)
   player_update_prerequisite_operation(app);`, on its own and with no condition.
8. `main.c`, the report: both places that open the page call `player_report_open`, and `player_report_show` calls main's
   `player_open_problem_report(app)`, which picks the game.
9. `package_builder.c`: `package_build_lock_scan` is `package_build_scan_locks(data_root)` on main, also in
   `unpack_locked`. `package_builder_remove_downloaded_tools` has two more parameters; the new tests need them.
10. The other files (two docs pages, `package_builder.h`, `prereq_fetcher.py`, three tests) only need both sides. The imports
    of `prereq_fetcher.py` need all names of both.

**Also.** `test_player_state --build-tools`, which the report asks the laptop to run, already fails on main alone on Linux
(`test_bundled_prerequisite_build`, the #5898 part); the whole test passes. Use the whole test after the merge.
`tools/stage_install.py`, `tools/publish_audit.py` and `tools/nk_core/package_cache.py` stay for the maintainer to approve.
The Windows steps of the report, with the virus scanner on, come before a release.

## New player text

- "Unpacking the build tools"
- "This deletes the downloaded build tools folder and everything in it. The next build unpacks them again." (see N6)
- "Build tools removed. The next build unpacks them again."
- "The disk is full, so Nakagawa couldn't unpack the build tools. Free some disk space, then try again."
- "Nakagawa couldn't unpack the build tools: <reason>. Check that Nakagawa can write to its data folder, then try again."
- In a card's details, after `PREREQUISITE_BUNDLE_INVALID:` : "the unpack list could not be read", "the unpack list is
  damaged", "a line of the unpack list is malformed", "the unpack list names no file", "there is not enough memory for
  the unpack list", "an archive could not be opened", "an archive holds a file the unpack list does not name", "an archive
  is damaged", "a file has the wrong size", "a file is not the one the release holds", "a file is missing or cannot be
  read", "a file path is too long", "a file of the unpacked tools is gone".
- START HERE.txt no longer says "This can take a few minutes."

## Not run

- Windows, Wine, SDL3, the launcher's window, `src/player/main.c` compiled, a real power cut, a real virus scanner.
- A read-only release folder, and the real ZIP with the pinned tools (no network): only small made-up packages.
- `make contrib-check` as a whole, the trusted ledger, Setup.exe.

APPROVE
