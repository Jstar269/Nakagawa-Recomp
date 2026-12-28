# Review: homebrew-saves-5625-20261228 61fea372d564

Scope: `git diff 16aba824435e 61fea372d564` (seven commits). The older lane was read only where this code rests on it.
"Repair commit" means ac67e582ba06, which this branch does not contain. Line numbers are those of 61fea372d.

## Checks

| Check | Result |
| --- | --- |
| `make CC=gcc player-state-test-bin` (Linux, gcc, no SDL3) | PASS |
| `test_player_state`, whole, as a normal user | PASS (exit 77: only the git-clean check NOT_RUN, because the copy belonged to another user) |
| `test_nk_zip`, with the exact command of `native-core-tests` | PASS (2261 checks) |
| `test_launch_resolution`, the same way | PASS |
| Strict compile without the test seams (`-Wall -Wextra -Werror`, seven files) | PASS |
| The branch's own tests under AddressSanitizer and UBSan | PASS for the new code; one leak of 80 bytes in `player_app_keep_older_saves`, older code |
| `ruff check .` | PASS (no Python file changed) |
| `python3 tools/lint_docs.py`, `tools/tree_lint.py` | PASS |
| Python: `test_lint_docs`, `test_failure_codes`, `test_app_identity`, `test_android_build`, `test_native_host_backends`, `test_public_ci_wiring`, `test_nk_core`, `test_prereq_fetcher`, `test_production_smoke`, `test_stage_install` | PASS, with their usual skips |
| `tools/publish_audit.py` | FAIL only with "no externally trusted ledger", the same on 16aba824435e |
| 22 scenarios of my own, in a scratch copy of the state test | 2 blocking findings, the rest below |
| 25 mutants | 19 killed, 6 survived: 5 that matter, 1 that does no harm |
| Merge with the repair commit in a scratch clone, 8 + 1 hunks resolved by hand, whole state test | PASS, but blocking finding 2 |
| Merge with main 26371af4ca8b | NOT_RUN beyond counting: see "What a lander must watch" |
| CMake route | NOT_RUN (its configure step needs SDL3) |

## Blocking findings

### 1. A save that came with the program's folder is in no backup, nobody is told, and Restore says that it worked

**Input.** A player copies a homebrew program from a PSP, with the saves in its folder, and adds it. `SAVE.DAT` holds
"100 hours". **Back up saves**; the program writes `LOG.TXT`; **Back up saves** again; the program overwrites
`SAVE.DAT` with "new game, 0 hours"; **Restore** the second backup.

**Result on this branch** (run):

- First backup: `NOTHING`, so the page says "There are no saves to back up yet."
- Second backup: `DONE` with an empty message. `SAVE.DAT` is not in it and is not named.
- Restore: `DONE` with an empty message. `SAVE.DAT` still is "new game, 0 hours".

**Result on 16aba824435e** (same scenario, run): both backups hold `SAVE.DAT`, and Restore brings back "100 hours". So
this branch takes away a protection that players had, in the usual way homebrew comes over from a PSP. The backup before
play uses the same function (read, not run), so the first session on the PC is the unprotected one.

Two more results of the same cause, both run:

- **A mix that never existed.** `SAVE.DAT` is an index that is unchanged at the backup, `SLOT.SAV` is changed. Later both
  change. Restore gives the slot of day 1 with the index of day 2, and `DONE` without a word.
- **Gone for good.** Two `DONE` backups as above, then **Remove from library** with the saves and the disc copy. I searched
  every file and every ZIP below the data folder: "100 hours" is in none of them. The only copy left is the folder the
  player once picked, if it still exists.

The guide says that such a save stays "one of its own files" (docs/SETUP.md:554). It does not say that Restore leaves the
overwritten one in place, and no message in the program says either.

**Where.** `hb_file_origin` and `hb_written_walk` (src/core/nk_pbp_homebrew.c:2809 and 2859) drop a file with the import's
bytes. The restore then takes its list from the archive alone (src/player/player_state.c:19613-19656) and reports success
(19889).

**Fix.** The archive already says enough: a file that the import has and that the backup does not hold had the import's
bytes when the backup was made. So put those back too.

1. New in nk_pbp_homebrew: `bool nk_pbp_homebrew_copy_own(iso_path, folder, rel, to)`. It finds the `F` entry `rel` in the
   manifest and copies the view's file with `hb_copy_file(view, to, entry->size, entry->hex, ...)`, which checks the hash.
2. In `player_saves_restore_stick`, when `program_fits` and after the archive's units are listed: call
   `nk_pbp_homebrew_written` for the folder on the stick. For each path that it returns, that the manifest has as a file
   and that no archive entry names, add a unit with `folder` set and a new flag `from_import`.
3. After the archive is unpacked, and before `player_saves_commit`'s result lets anything move: copy each `from_import`
   file into the staging folder at the same path. If a copy fails, stop there with nothing moved and name the file. The
   swap loop, Kept copies and the recovery then work on it without a change.
4. When `nk_pbp_homebrew_written` answers false at that point, say in the result that files of the program that changed
   since were not put back.
5. For a homebrew title, `NOTHING` needs another sentence than "There are no saves to back up yet." (see New player text).
6. Remove from library that also deletes the import: for each import file whose bytes on the stick differ, move the
   import's copy to `Kept copies/<ID>-remove-<date>` first, or name it in the question.

Tests: the two sequences above, on the shared stick and in the game's own folder.

If the maintainer decides that the sentence in the guide is enough, points 4 and 5 are still needed, because the program
itself says "restored" and "no saves".

### 2. With the repair commit merged, a homebrew backup with non-ASCII file names can no longer be restored

**Input.** The merge of this branch with ac67e582ba06. A program wrote two saves with Japanese names. Back up, delete one
of them on the stick, Restore.

**Result** (run on the merged tree): `FAILED`, "Nakagawa couldn't tell whether PSP/GAME/COOL/<name> is already on the
shared Memory Stick. Nothing was restored." No other save in that backup goes back either, and trying again gives the
same. On this branch alone the same input restores both.

**Cause.** The repair makes `player_stick_resolve` refuse a missing non-ASCII name as soon as any sibling has a non-ASCII
name. That was written for the names of units in `PSP/SAVEDATA`, which are nearly always ASCII. This branch now asks the
same function for each single file of a program (player_state.c:19669).

**Fix**, tried on the merged tree (the scenario restores both files, and the whole state test passes): in
`player_stick_resolve`, count the path's parts and make that check only for the unit's own name and above.

```c
unsigned depth = 0u;   /* PSP, SAVEDATA or GAME, the unit; below it are a program's own files */
...
if (depth <= 2u && !lookup.found && lookup.non_ascii && player_non_ascii(part)) {
...
used += (size_t)n;
++depth;
```

Below the unit the worst case is a second file in another Unicode form beside the first; nothing is overwritten.
Test: the input above. This belongs into the commit that merges the two.

## Non-blocking findings

1. **Slow with many files beside the program.** A program that writes 1,000 / 2,000 / 4,000 files straight into its own
   folder: one **Back up saves** takes 1.3-1.7 / 5 / 18 s, also with `-O2`; on 16aba824435e 4,000 files take 0.08 s. Each path is
   archived on its own, and `zip_visit_one_path` (src/core/nk_zip.c:1988) lists the whole parent folder for each. The
   backup before play measures and hashes the same way at every start, also when nothing changed. The author's report
   names only the fast case (files in a folder that the program made, 0.07 s). On main it would take longer still, since
   main walks the paths a second time after it writes them. Fix: in `zip_visit_paths` keep the last parent's listing while the next path has
   the same parent.
2. **A stop in the middle of a restore leaves a program's files half old, half new, and the next start says nothing.**
   Six files, stopped at the seventh rename: two restored, four not, empty notice. No file is lost (Kept copies and the
   ZIP have all of them), but before this branch the folder went in as one piece. Fix: when `player_work_recover_locked`
   (17026) removes a `-restore-` copy whose record has `live` lines, set the notice for the card with a sentence that
   the restore did not finish.
3. **One program file that does not fit stops the whole restore**, other saves included. Seen with a file where the
   backup has a folder, and with `slot.sav` beside `SLOT.SAV` on Linux. 16aba824435e restored the first case. The text
   for the second, "a file is where its folder would go, or a folder there could not be read", is not what happened.
   Fix: for a unit with `folder` set, treat it like `program_changed` (name the folder, restore the rest).
4. **An empty folder that the program made** is in the backup but never restored and not named (19627 skips folders).
   When it is all there is, the backup is `DONE` and its Restore says that it "holds no saves". Fix: make the folder on the
   stick when no deeper entry follows, or leave it out of the backup.
5. **A stray file changes the "version".** The player adds the same program again after the system put `Thumbs.db` or
   `.DS_Store` into its folder: every earlier backup answers "the program was changed or removed". Fix: leave
   `Thumbs.db`, `desktop.ini` and `.DS_Store` out of the hash that names the version. Run with `Thumbs.db`.
6. **A shared-stick backup that left something out has no note** (only own-folder ones get `nakagawa-units`), although
   the comment at 14849 says that a backup without one is whole. Restored into a game's own folder (another profile, a
   phone), it takes the whole folder's place: installed data and later saves move to `<ID>-backup-<date>`. Same as
   before the branch, and nothing is deleted. Fix: set `PLAYER_BACKUP_UNITS` in `player_stick_backup_paths` whenever a
   unit is left out.
7. **An unknown note is not refused.** `nakagawa-later ...` is restored as if a part of the program's folder were all of
   it; the folder goes to Kept copies. Fix: in `player_backup_program` (19372) return false for a comment that begins
   with `nakagawa-` and is neither of the two known ones.

What held: a file changed at the same size; links, unreadable files, names in other capitals, names that Windows can't
hold, invalid UTF-8 and a line break in a name (each fails with the file's name); 4,100 files and one file over 512 MB
(left out and named, the other saves are backed up); a damaged list; a list without its last line; a note with `..`,
another folder, the wrong kind of path or other capitals; each rename that fails in turn; an `EBOOT.PBP` that is gone.
In no scenario did a restore replace a file without a kept copy. The moved portable copy keeps an entry whose disc is
still there and follows only the same size, ID and version.

## Mutants

Killed (19): same size counts as own; an earlier version's file counts as own; list version not compared; `EBOOT.PBP` on
the stick not compared; comment not written; own-folder part without a note; that note ignored; recovery of a single
file; removal backup holds only a part (killed by an older removal test); snapshot ignores the note; a replaced folder too big for the backup;
"newest backup also has"; a folder where a file goes; another game's folder; changed program not named; damaged note;
disc version not compared; disc still there followed too; new paths only in memory. A comment with a NUL that is cut
instead of refused survives `test_nk_zip` too, and does no harm.

Survived the whole state test, and wrong:

- **H2** `skipped == 0u` dropped in `hb_written_walk` (2870): a link in the program's folder is left out without a word.
- **H3** `HB_FILE_UNREAD` ignored (2890): an unreadable save is left out without a word.
- **H5** another `EBOOT.PBP` counted as "written" (2891): after an update copied by hand, the backup gets the old
  version's note, and Restore refuses it from then on.
- **L4** `player_stage_tree_is_of` always true (src/player/setup_staging.c:1209): unpacked files of another disc version
  are taken for a moved game.
- **P12** odd entries ignored in `player_stick_backup_part` (18012): a link beside the saves in a game's own folder is
  left out without a word.

The code itself is right in all five (H2 and H3 run, the others read); it is the tests that would let a later change lose a save
silently. One test each: a link and an unreadable file in the program's folder, a link in the own folder, a hand-copied
`EBOOT.PBP` with a good list, a staging record of another version.

## What a lander must watch

- **Order.** Land the repair commit first or together. Until then this branch carries a known mistake into a new place:
  a save folder whose files have the names and sizes of the disc's `INSDIR` counts as installed data, and a game's own
  folder (every game on Android) used to be backed up whole. The repair compares the contents, and the new code gets that
  through the shared function.
- **Branch and repair commit:** 8 conflict hunks in player_state.c, 1 in docs/SETUP.md. Resolve them so:
  - `player_saves_restore_held`: the repair's `player_saves_plain_folder` check first, then the test for the note.
  - `player_swap_recover_locked`: the repair's side, with `file_too` in place of `shared` in both conditions.
  - `player_stick_backup_paths`: this side, with `app` as the first argument of `player_stick_paths_room`.
  - `PlayerRestoreUnit`: keep `folder`, take `owner_index` and `backed_up` for `own`. Set `owner_index` only when
    `exists && mine`; the repair's loop then replaces this side's `own = false` loop.
  - Kept copies must be a plain folder only when `!own_folder`.
  - Then blocking finding 2. docs/SETUP.md needs both texts: by "name, size and contents", and the homebrew part.
- **The trap in nk_zip.c is real.** On main the body of `nk_zip_write_watched` moved into `zip_write_tree` and
  `zip_write_tree_once`. I took this side for the hunk with the comment's length
  check and main's side for the other: it compiles with `-Wall -Wextra -Wpedantic -Werror`, and no backup has a note. A part of an own folder is then restored as the whole. Both
  functions need the parameter, and `zip_write_tree_once` needs `w->comment = comment` beside `w->watch = watch`.
  `test_nk_zip` and `test_homebrew_backup_holds_what_the_program_wrote` fail when no comment is written (run): run both.
- **Main has two more callers** of `nk_zip_write_watched` (the save copy for another device). They stop the build until they pass
  `NULL` for the comment, which is right: they send whole units.
- **`player_stick_backup_paths` changes a `bool` into an enum.** A call that still says `true` compiles and means
  "before a restore". Main has no other caller today; check again at the merge.
- **Main does not hold the older lane.** A plain merge of this branch gives 119 conflict hunks in player_state.c alone (the
  older lane by itself 100). Taken alone onto main, the new part gives 15 there, 2 in nk_zip.c and 1 each in
  player_state.h, SETUP.md and the two tests; the repair 16 there and 13 elsewhere. That is not small enough to resolve
  with certainty here, so the older lane has to land first.

## New player text

- New: "Not restored, because the program was changed or removed after this backup: %s." (%s is the folder, for example
  PSP/GAME/COOL)
- Changed in use: "The save %s could not be put in place%s%s, so the restore stopped. It is as it was." and "The restored
  saves could not be put in place: %s. Your saves are as they were." now also for a part of a game's own folder;
  "The change could not be confirmed on the disk, so keep the folder of your saves from before."; "What it replaced is in
  %s/%s: %s." now also with the saves folder.
- Proposed for finding 1, for the maintainer to approve: "This program hasn't changed or added a file since you added it,
  so there is nothing to back up yet."
- docs/SETUP.md: the paragraph on the backup before play, and the points on moving and updating a portable copy.

## Not run

Windows, macOS, an Android device, a PSP, a real homebrew program; the launcher with SDL3 and
`tests/native/test_player_ui.py`; `player-ui-tests`; CMake; the whole `contrib-check`; markdownlint (not installed); a full
disk and a killed process as real events (only through the test's own switches); a resolved merge with main; an older
Nakagawa reading a new backup (its reader accepts a comment, by reading the code).

CHANGES
