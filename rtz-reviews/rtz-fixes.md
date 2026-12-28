# Review: rtz-fixes-20261228, six commits up to 044fbd396

| Commit | Issue | Verdict | Why |
| --- | --- | --- | --- |
| e549ab544 | #6084 | APPROVE | No link or junction is followed, no export is deleted before its replacement and mark are written, and other exports' leftovers stay. |
| d70306944 | #4027 | APPROVE | The loop still wakes every 50 ms and draws while the waves rest, so progress, cards and toasts are not lost. |
| 3dd5fa6e8 | #4817 | APPROVE | One string for both editors; each reason is a fixed text without the typed address. |
| 81dc5b63f | #4009 | CHANGES | After one "no" to the build tools download, the question opens again by itself at every start, now for a game nobody queued. |
| 122e6b499 | #4009 | APPROVE | Test build only; the default has its own launcher test. It must land together with 81dc5b63f. |
| 044fbd396 | #5924 | APPROVE | Both buttons are gone on Android only; the other buttons and their focus order don't depend on them. |

## Checks

Linux, gcc, no SDL3, run as root.

| Check | Result |
| --- | --- |
| make player-state-test-bin, then test_player_state | PASS, exit 77: 438 PASS lines, 13 cases NOT_RUN because of root |
| make nk-ui-core-selftest | PASS |
| make nk-ui-player-screens-selftest | PASS |
| make nk-ui-overlay-screens-selftest | PASS |
| python3 -m unittest tools.test_n3ds_export | PASS, 49 run, 3 SKIP |
| tools.test_ui_font_assets, test_failure_codes, test_app_identity, test_prereq_fetcher, test_lint_docs, test_text_write_newlines, test_gen_ui_assets | PASS |
| ruff check, mypy on n3ds_export.py, tools/lint_docs.py, tools/tree_lint.py | PASS |
| Cherry-pick onto claude/next-pr-20261228 (027ea6877) | FAIL for d70306944 and 81dc5b63f (conflicts), PASS for the other four |
| nk-ui-player-screens-selftest on that branch, conflicts resolved | FAIL, one check; PASS after two test lines changed (see "What a lander must watch") |
| nk-ui-core-selftest, test_player_state, SdFolderTests and docs lint on that branch, conflicts resolved | PASS |
| tests/native/test_player_ui.py | NOT_RUN, needs SDL3 |

## Blocking findings

**B1, 81dc5b63f: a refused build tools download is asked again at every start.**

Input: a computer without the build tools, default settings. Add one disc. The build tools question opens. Say no.
Close Nakagawa and start it again.

Wrong result: the question opens over the library with no press, at that start and at every later one, until the user
removes the game from the queue or accepts. If the tools folder is blocked, the BUILD_TOOLS_BLOCKED error card opens
at every start instead. I ran both: three starts after a refusal gave the question three times, and two starts with a
blocked folder gave the card twice.

Cause: the queue stops with `paused`, but only `held` (the user's own Pause) is written to disk
(src/player/player_state.c:31006, read back at :31190), and the next start goes on with the queue
(src/player/main.c:12274 and :13000). The gap is older than this commit, but until now a user met it only after pressing
Add to queue or Rebuild all. With the switch on by default, everyone who adds a game and says no meets it. The commit
also writes the opposite in docs/RUNTIME_PACKAGING_ARCHITECTURE.md:648 and the lines after it: a queue that paused
because the download was refused "stays paused".

Proposed fix, tried: write the same marker file for `paused`, with its own word, and read it back as `paused`. An older
player reads any marker as the user's pause, which is safe. With it, the three starts and the blocked folder show
nothing, Resume and Add to queue still go on, and the whole of test_player_state passes, here and on
claude/next-pr-20261228. The four test lines fail without the fix.

```diff
diff --git a/src/player/player_state.c b/src/player/player_state.c
--- a/src/player/player_state.c
+++ b/src/player/player_state.c
@@ -31003,16 +31003,27 @@ bool player_app_rebuild_queue_paused_path(const PlayerApp *app, char *out, size_

 /* The pause marker follows the queue: there while a queue is paused, gone
    otherwise. Its presence is the whole record. */
+#define PLAYER_REBUILD_QUEUE_NOT_STARTED "not started\n"
+
+static bool player_rebuild_queue_not_started(const char *marker) {
+    char text[sizeof(PLAYER_REBUILD_QUEUE_NOT_STARTED)] = "";
+    FILE *f = nk_fopen_utf8(marker, "rb");
+    if (!f) return false;
+    (void)fread(text, 1, sizeof(text) - 1u, f);
+    fclose(f);
+    return strcmp(text, PLAYER_REBUILD_QUEUE_NOT_STARTED) == 0;
+}
+
 static bool player_rebuild_queue_sync_paused(const PlayerApp *app) {
     char marker[MAX_PATH_LEN];
     if (!player_app_rebuild_queue_paused_path(app, marker, sizeof(marker))) return false;
-    if (!(app->rebuild_queue.active && app->rebuild_queue.held)) {
+    const PlayerRebuildQueue *queue = &app->rebuild_queue;
+    if (!queue->active || (!queue->held && !queue->paused)) {
         return !nk_platform_file_exists(marker) || nk_remove_utf8(marker) == 0;
     }
-    if (nk_platform_file_exists(marker)) return true;
     FILE *f = nk_fopen_utf8(marker, "wb");
     if (!f) return false;
-    bool ok = fputs("paused\n", f) >= 0;
+    bool ok = fputs(queue->held ? "paused\n" : PLAYER_REBUILD_QUEUE_NOT_STARTED, f) >= 0;
     ok = fclose(f) == 0 && ok;
     if (!ok) nk_remove_utf8(marker);
     return ok;
@@ -31187,7 +31198,9 @@ bool player_app_rebuild_queue_load(PlayerApp *app) {
     for (int i = 0; i < count; i++) {
         if (queue->entries[i].state == PLAYER_REBUILD_PENDING) queue->active = true;
     }
-    queue->held = queue->active && marked;
+    const bool not_started = marked && player_rebuild_queue_not_started(marker);
+    queue->paused = queue->active && not_started;
+    queue->held = queue->active && marked && !not_started;
     player_dev_log_add(app, "rebuild", "build queue %s with %d titles%s",
                        queue->held ? "loaded, paused," : "resumed", count,
                        schema == 1 ? " (from a schema 1 rebuild queue)" : "");
diff --git a/tests/native/test_player_state.c b/tests/native/test_player_state.c
--- a/tests/native/test_player_state.c
+++ b/tests/native/test_player_state.c
@@ -16634,6 +16634,10 @@ static void test_queue_case_tools_question_in_setup(const char *root) {
     player_app_prereq_cancel(app);
     player_app_rebuild_queue_step(app);
     assert(app->active_view == VIEW_LIBRARY && queue->paused);
+    /* Refused once, it is not asked again at the next start. */
+    assert(player_app_rebuild_queue_load(app) && queue->paused && !queue->held);
+    player_app_rebuild_queue_step(app);
+    assert(app->active_view == VIEW_LIBRARY && queue->paused);
 #if defined(NK_PLAYER_STATE_TEST_SEAMS)
     package_builder_test_download_available = false;
 #endif
```

The comment above the function ("Its presence is the whole record") then needs one more sentence.

## Non-blocking findings

- **e549ab544, tools/nk_core/n3ds_export.py:469 and :562.** On a file system that refuses to flush a folder (EINVAL, as some
  shared-folder drivers answer), every build leaves a whole export beside the new one, disc image included, and no build
  deletes it. Four builds left three. The first note comes one build later. Suggestion: treat EINVAL and ENOTSUP from the
  folder flush as "this drive can't say" and go on; keep the old export only for a real write error such as EIO.
- **e549ab544, :433.** The commit text says that a flush that fails leaves the old export kept and named. That is true for
  folders. A file flush that fails stops the build with a plain OSError before the swap; the last export and its save stay
  in place. Nothing is lost, only the commit text is inexact.
- **81dc5b63f, src/player/player_state.c:31378.** A package check that fails once (a busy drive, say) takes the game off the
  waiting list, and closing Nakagawa before the check ends does too. The game then never builds by itself, although
  setup said that it does. Its page still offers BUILD GAME.
- **81dc5b63f, setup texts.** "The game is in your library and builds by itself" also shows when the queue is paused or the
  game's files stop the build.
- **d70306944, tests.** The stick's part of the rule has no test (mutants U3 and U4 below).

Tried and found right for 81dc5b63f:

- Android never queues a game, and the switch's page is not offered there.
- A settings file without the key gives On; a value that is not true or false keeps On; the key is written and read back.
- A cancelled build is not started again, neither at once nor at the next start. Adding the disc again queues it again.
- A game removed while it waits is forgotten, and queued once when it is added again.
- A queue that the user paused stays paused when a game is added.
- Two images of one disc ID give one entry, and one that has a build is not built over the other's (read, not run).
- The tools download starts only after the question is answered with yes.

## Mutants

| Commit | Mutant | Result |
| --- | --- | --- |
| e549ab544 | N1 clearing the marks goes below a link | killed |
| e549ab544 | N2 a file taken along is not flushed | killed |
| e549ab544 | N3 the mark is written before the flush | killed |
| d70306944 | U1 resting waves still set a wake | killed |
| d70306944 | U2 the rested time is not left out, so they jump | killed |
| d70306944 | U3 a released stick counts as input (src/ui/nk_ui.c:800) | survived |
| d70306944 | U4 a push of the stick is no input (same line) | survived |
| 3dd5fa6e8 | F1 the reason is left out | killed |
| 81dc5b63f | S1 a game just added resumes a paused queue | killed |
| 81dc5b63f | S2 the package check of a game off screen waits | killed |
| 81dc5b63f | S3 a game with refused build inputs is queued | killed |
| 81dc5b63f | S4 a moved image keeps its old name in the waiting list (src/player/player_state.c:1203) | survived |
| 81dc5b63f | S5 a failed package check stays on the waiting list | survived |
| 044fbd396 | A1 Open logs stays on Android | killed |

None of the survivors hides a harmful fault. U4 is the one worth a test: push an NK_UI_EV_SCROLL event with y 0.5 after
the rest and expect a wake, then one with y 0 and expect none.

## New player text

- Settings > Build tools and cache: "Build games when added", with "A game you add goes into the build queue by itself.
  When this is off, choose BUILD GAME on the game's page."
- Setup, last step: "The game is in your library and builds by itself. You can play it when the build ends."
- Online play's server editor: "Not used: {reason}." The sentence "Enter a host name or IPv4 address, with optional
  :lobby_port or :lobby_port,data_port from 1 to 65535." is gone; the help above says it.
- 3DS build log: "An earlier export was kept in {folder} ({size}). Check it for saves or other files you want before
  deleting it."

## What a lander must watch

On claude/next-pr-20261228 (027ea6877):

1. **122e6b499 only with 81dc5b63f.** It applies without a conflict, but the test build of the launcher does not compile
   without the new setting, and 81dc5b63f alone leaves Tab counts in test_player_ui.py wrong.
2. **d70306944 conflicts in src/ui/nk_ui.c.** Keep both sides: `nk_ui_pages` and the two new functions stand next to each other.
3. **81dc5b63f conflicts in four files.** docs/PLAYER_UI_DESIGN.md: keep that branch's text on REMOVE IMPORTED FONTS and add
   only the #4009 words. player_ui_nk.h and test_player_state.c: keep both sides. scr_wizard.c: the last step was
   rewritten there; its title needs `can_build && !model->builds_when_added` for "Files copied: build the game next",
   and the title for a game added without a copy still says to build it.
4. **Merges without a conflict, but wrong.** tests/native/test_player_screens.c:27048 uses the step numbers 3 and 5. That branch
   renumbered the steps, so "Verify does not ask for a build that starts by itself" fails. Write
   `WIZARD_STEP_INSPECT_VERIFY` and `WIZARD_STEP_PLAY`; then the selftest passes.
5. **Merges without a conflict, but misleads.** That branch's last setup step says "Building your game" with 0% for any game
   that has a place in the queue (src/player/ui/player_ui_nk.c:1342 there). With #4009 every added game has one, also while
   the tools question waits for the library or the queue is paused. The user then waits for a build that hasn't begun.
   Count a waiting game as building only while the queue is not `paused`, `held` or `tools_after_setup`. Read, not run.

## Not run

- Everything with a window: tests/native/test_player_ui.py, the player build, and with them the Tab counts of 122e6b499
  and its new test (NOT_RUN, no SDL3).
- Windows and macOS: real folder junctions, read-only files, and `os.fsync` on Windows (NOT_RUN). Android on a device (NOT_RUN).
- A real power cut after a 3DS build (NOT_RUN). The tests show the order of flush, mark and delete.
- A real game build started by the new switch (NOT_RUN, no game data). The tests use a stand-in build.

CHANGES
