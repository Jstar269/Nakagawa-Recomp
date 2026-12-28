# Handover: Road to Zero, Android lane (lane 7)

This file is a hand-over note for the lead sessions. Drop it before anything on this
branch lands. Written by an AI agent (Claude Code, a cloud session) for the maintainer.

## What this branch holds

`claude/rtz-android-20261228`, on main `26371af4c` (with #6149): pull request #5381 (pushed head
`0dfdcbf337a1`), two merges of main, and seven new commits. No pull request of its own.

| Commit | What |
| --- | --- |
| `0ea56f6f3` | Merge of main `b11c4be0` into #5381. Three clashes: `update_check.c`, `main.c`, `test_update_check.c` |
| `a59494228ee1` | #5211 on Android: a canceled request ends within about 100 ms while the network holds it |
| `2cd13880db2a` | The six "should change" items of the Dec 22 review of #5381 |
| `362e8a06f` | #6103: a game starts in the direction the handheld is held in |
| `3e472c51a` | #3750, Android's part: a game's run log takes a bounded part of the storage |
| `b777ac108` | #5109: a TV is reported as one; first-start text size and touch pad fit the device |
| `56861e5f0` | Merge of main `26371af4c`. Six clashes, see below |
| `d35fe62bf` | #5103, written by the issue-fix lane: Download asks first on a connection that may charge |
| `5f0eb62c0` | #5103: the second press of a double click no longer answers that question |

**The first merge alone does not build for Android.** Main gave `PackageNativeRequest` a `key`
argument and #5381's `android_request` still had the old shape, which the NDK's Clang refuses.
The earlier note said the syntax check passed there; it did not. `a59494228ee1` repairs it, and the host
test now compiles with `-Werror=incompatible-pointer-types`. #5381's own head is not affected.

### #5211, Android

`HttpsGet` runs the blocking calls on a thread of the request's own; the player's thread waits in
100 ms steps and asks the cancel between them, as pull request 6149 does for libcurl and WinHTTP.
A cancel closes nothing from another native thread and needs no lock or hook.

- **Use this in place of `d706588d5`** (wave 2). That commit adds a second Android client, also
  named `HttpsGet`, inside `NakagawaHost.java`, so the two can't land together.
- Settings > Updates > Cancel reaches the request now that 6149 is on main.
- #5211 can close once this is in and a stalled download was canceled on a device.

### The review's items

| Item | Now |
| --- | --- |
| Android 11 closes the app after the permission | The card says what to do then (new sentence below) |
| The docs said "for the update check only" | Already gone after the merges of main |
| Windows wording can reach Android | Already gone: checked every string the check, the download and Install use |
| Checks without a behavioural test | Tests for the signer, the permission, the prompt, Android's answers and the allowed host |
| The APK stays after an install | The new version removes it when it starts; a newer one, and every other file, stays |
| "Install cancelled" | "Install canceled" |

Five minutes stays the wait for Android's answer: long enough to read the prompt, and a prompt
that was left without an answer frees the page by itself. One constant,
`AppUpdate.answerTimeoutMillis`.

### #6103, a game's first turn

Android starts an activity in the direction its manifest entry names, before the app can say which
way the device is held. The manifest now has three entries for the one title activity (either way
round, one landscape, the other), and the launcher starts the one that fits. Only the start
changes; `holdHandheldLandscape` still follows later turns. "Tracks", because the issue asks for 20
starts on a handheld.

### #3750, Android's run log

The game's output pump gives the blocks between the first 1 MiB and the last 16 MiB back to the
file system while the game runs. Length and offsets stay, because the launcher reads the file by
offset, and the kept log is the last 16 MiB, as before. Event lines the launcher has yet to read
stay too, up to 4 MiB of blocks, so the file takes about 21 MiB at most. A file system that refuses
gets a file that stops growing and says so. "Tracks", because the issue still asks the maintainer
whether games built before the limit may run without it until their next build. The issue lane
suggests yes.

### #5109, defaults that fit the device

The app sets `NK_ANDROID_DEVICE_FORM` to `tv` from `UiModeManager` or the TV home screen (leanback).
Only a first start, with no settings file, on a Steam Deck or a TV takes Large text (125); an update
changes nobody's size. A TV without a controls file has the touch pad off, the game is told so
through a controls file of its own, and the Controls page turns it on. "Tracks": Android gaming
handhelds still count as phones, the larger layout is #6152, and no TV was tried. The decision of 28
December was read in the issue lane's notes, not on GitHub, whose page would not load.

### #5103, the charge question

The issue-fix lane's commit, joined with four clashes. Since 6149 a final button takes no press in
its first second. The question shared its Download button with the page before it, so that second was
already over and a double click on Download answered the question. It has a button of its own now
(`PLAYER_UI_ID_UPDATE_DOWNLOAD_ANYWAY`), and the screen test presses twice to prove it. Android's
new permission is `ACCESS_NETWORK_STATE` (granted at install; listed in `docs/ANDROID_DEVELOPMENT.md`).

## Other issues looked at

- **#5061** is closed since Dec 22 (#5386).
- **#5130 and #5435:** pull request 6149 holds all of #5887, its last two commits too, and closes
  both. Nothing left to do; #5887 can close with it.
- **#5839:** with this branch Android has an update check, so a start with Online play on offers a
  newer version there too (`update_check_available`). Read in the source, not run.

## The merge of main with 6149

Clashes in `FAILURE_CODES.md`, `package_builder.c`, `package_builder.h`, `update_check.h`,
`scr_settings.c` and `test_android_build.py`, each solved with both sides kept. On top of that,
Android's client now follows Go offline, passes on the Content-Type 6149 checks, and makes its Java
strings through `nk_platform_android_new_string` (#5130). The two new title entries take 6149's longer
`configChanges`. Nothing here is squashed or rebased.

## Joining with #6159 (`0c8378392`)

Tried locally, not pushed: whichever lands second takes the merge. Six files clash, one place each.
#5381's own head is far behind main, so join this branch and not that one.

1. `NakagawaHost.java`: this branch's comment on `deviceLandscape`.
2. `TitleActivity.java`: both sets of imports.
3. `docs/ANDROID_DEVELOPMENT.md`: #6159's "follow the user's setting", then this branch's sentence on
   #6103. Its separate "Fold and unfold" item goes.
4. `docs/PLATFORM_PORTABILITY.md`: #6159's text, plus this branch's sentence on the first start.
5. `main.c`: #6159's comment.
6. `player_ui_nk.c`: #6159's `VIEW_SETTINGS`, this branch's `VIEW_UPDATES`.

Then the patch below (`git apply`). `nk_platform_posix.c` ends up with `android_thread_env` twice, which
does not compile; the patch keeps this branch's body, which leaves nothing to detach when Java
refuses the thread. With it all 296 tests of `tools.test_android_build` pass (8 skipped) and 36 native
tests pass on the joined tree. #6159's TV layout needs this branch: main never reports a TV.

**Four finds on #6159 itself.** They fail there without this branch too. GitHub's Android job does not run
the first one's class (#5498).

- `SR_MOVIE_CAPTIONS` is missing from `TitleLibrary.java`'s list, so an Android game ignores the
  caption file and logs an error at each start
  (`AndroidTitleLibraryTests.test_the_variable_list_is_the_launchers`). In the patch.
- `test_a_title_holds_the_shared_stick_until_it_ends`: the stand-in Java gives a NULL environment, which
  `android_spawn_title` now refuses. Only the test is wrong. In the patch.
- `test_disc_document_runtime` expects "SD card" for -3, which now means lost permission; -4 is the SD
  card. Only the test is wrong. In the patch.
- `tools.test_platform_seam`: `nk_platform.h` has 3 host conditionals (1 allowed) and
  `nk_title_manifest.c` 8 (7 allowed). Not in the patch: whether to allow them is the author's call.

`test_player_state` also aborts on this host at #6159's head (`copy_executable_file`, the
"Automatic saves stick fixture" case), with and without this branch. The reason was not found; it
may be this host.

<details><summary>The patch after the merge</summary>

```diff
diff --git a/android/app/src/main/java/io/github/jstar269/nakagawa/TitleLibrary.java b/android/app/src/main/java/io/github/jstar269/nakagawa/TitleLibrary.java
index fe36840cb..0d198d9a4 100644
--- a/android/app/src/main/java/io/github/jstar269/nakagawa/TitleLibrary.java
+++ b/android/app/src/main/java/io/github/jstar269/nakagawa/TitleLibrary.java
@@ -129,7 +129,7 @@ final class TitleLibrary {
                     "SR_HDR", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "SR_HIGH_CONTRAST_FOCUS",
                     "SR_HOST_TIME_ZONE", "SR_LAUNCHER_DISPLAY_BOUNDS", "SR_LOCAL_PLAY_HOST",
                     "SR_LOOSE_CONTENT_ROOTS", "SR_LOW_LATENCY", "SR_MASTER_VOLUME", "SR_MEMSTICK",
-                    "SR_MODULE_DIR", "SR_MOVIE_UPSCALE", "SR_NICKNAME", "SR_OFFLINE_FILE", "SR_PAUSE_IN_BACKGROUND",
+                    "SR_MODULE_DIR", "SR_MOVIE_CAPTIONS", "SR_MOVIE_UPSCALE", "SR_NICKNAME", "SR_OFFLINE_FILE", "SR_PAUSE_IN_BACKGROUND",
                     "SR_PRESENT_SCALING", "SR_PRESENT_UPSCALE", "SR_REDUCE_MOTION",
                     "SR_RENDER_SCALE_NOT_KEPT", "SR_RESOLUTION_SCALE", "SR_SAVES_CLAIMS", "SR_SMART_2D",
                     "SR_TEX_DUMP", "SR_TEX_REPLACE", "SR_TEX_SCALE", "SR_UI_ROOT",
diff --git a/src/core/nk_platform_posix.c b/src/core/nk_platform_posix.c
index 55a099ed6..c37d9737e 100644
--- a/src/core/nk_platform_posix.c
+++ b/src/core/nk_platform_posix.c
@@ -3483,11 +3483,19 @@ static void android_disc_init(JNIEnv *env) {
     if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
 }
 
+/* This thread's JNI environment, attaching it when Java does not know it yet (*attached: the
+   caller detaches it when its request is done). NULL, with nothing to detach, when that fails. */
 static JNIEnv *android_thread_env(bool *attached) {
     JNIEnv *env = NULL;
-    *attached = (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK;
-    if (*attached && (*s_android_vm)->AttachCurrentThread(s_android_vm, (void *)&env, NULL) != JNI_OK)
+    *attached = false;
+    if (!s_android_vm) return NULL;
+    jint got = (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6);
+    if (got == JNI_EDETACHED) {
+        if ((*s_android_vm)->AttachCurrentThread(s_android_vm, (void *)&env, NULL) != JNI_OK) return NULL;
+        *attached = true;
+    } else if (got != JNI_OK) {
         return NULL;
+    }
     return env;
 }
 
@@ -4551,22 +4559,6 @@ struct NkAndroidHttps {
     bool attached;        /* this request attached its thread to Java, and detaches it */
 };
 
-/* This thread's JNI environment, attaching it when Java does not know it yet (*attached: the
-   caller detaches it with android_thread_detach when its request is done). */
-static JNIEnv *android_thread_env(bool *attached) {
-    JNIEnv *env = NULL;
-    *attached = false;
-    if (!s_android_vm) return NULL;
-    jint got = (*s_android_vm)->GetEnv(s_android_vm, (void **)&env, JNI_VERSION_1_6);
-    if (got == JNI_EDETACHED) {
-        if ((*s_android_vm)->AttachCurrentThread(s_android_vm, &env, NULL) != JNI_OK) return NULL;
-        *attached = true;
-    } else if (got != JNI_OK) {
-        return NULL;
-    }
-    return env;
-}
-
 static void android_thread_detach(bool attached) {
     if (attached) (*s_android_vm)->DetachCurrentThread(s_android_vm);
 }
diff --git a/tools/test_android_build.py b/tools/test_android_build.py
index 9132bd418..c56336a08 100644
--- a/tools/test_android_build.py
+++ b/tools/test_android_build.py
@@ -2409,6 +2409,8 @@ int main(int argc, char **argv) {
     failure = -2;
     assert(strstr(nk_android_disc_error(path), "moved"));
     failure = -3;
+    assert(strstr(nk_android_disc_error(path), "lost permission"));
+    failure = -4;
     assert(strstr(nk_android_disc_error(path), "SD card"));
 }
 """
@@ -8900,6 +8902,7 @@ _TITLE_STICK_JNI = r"""
 #define JNIEXPORT
 #define JNICALL
 #define JNI_OK 0
+#define JNI_EDETACHED (-2)
 #define JNI_VERSION_1_6 0x00010006
 typedef int32_t jint;
 typedef void *jclass;
@@ -8907,7 +8910,9 @@ typedef const struct Env { int unused; } *JNIEnv;
 typedef const struct Vm *JavaVM;
 struct Vm { jint (*GetEnv)(JavaVM *, void **, jint); jint (*AttachCurrentThread)(JavaVM *, JNIEnv **, void *);
             jint (*DetachCurrentThread)(JavaVM *); };
-static jint on_this_thread(JavaVM *vm, void **env, jint version) { (void)vm; (void)version; *env = NULL; return JNI_OK; }
+static const struct Env s_env;
+static JNIEnv s_this_thread = &s_env;
+static jint on_this_thread(JavaVM *vm, void **env, jint version) { (void)vm; (void)version; *env = &s_this_thread; return JNI_OK; }
 static jint attach(JavaVM *vm, JNIEnv **env, void *args) { (void)vm; (void)env; (void)args; abort(); }
 static jint detach(JavaVM *vm) { (void)vm; abort(); }
 static const struct Vm s_vm = { on_this_thread, attach, detach };
@@ -11133,7 +11138,7 @@ class AndroidHandheldLandscapeTests(unittest.TestCase):
         declared = {str(activity.get(ANDROID_NS + "name")): dict(activity.attrib)
                     for activity in manifest.iter("activity")}
         self.assertEqual([declared["." + name][ANDROID_NS + "screenOrientation"] for name in entries],
-                         ["landscape", "reverseLandscape", "sensorLandscape"])
+                         ["landscape", "reverseLandscape", "fullUser"])
         # Otherwise each entry is the same activity: its process, one instance, private, and the
         # changes it handles without a restart.
         differs = (ANDROID_NS + "name", ANDROID_NS + "screenOrientation")
```

</details>

## Tests at `5f0eb62c0`

Linux x86-64, GCC, no SDL3, no Android SDK:

| What | Result |
| --- | --- |
| `tools.test_android_build`, `tools.test_failure_codes` | PASS, 329 tests, 8 skipped |
| `tools.test_native_host_backends`, `test_platform_seam`, `test_lint_docs` | PASS, 66 tests, 2 skipped |
| `tools.test_build_system_parity` | PASS, 165 tests, 3 skipped |
| `tests.native.test_player_ui`: the source, design token, string and update classes | PASS, 48 tests |
| Native tests (`make native-core-tests`, run four at a time) | 36 PASS; `test_player_state`, `test_update_check` and `test_nk_achievements` pass with cases NOT_RUN on this host; `test_disc_expand` not built here |
| `tools.test_publish_audit` | 218 tests, 7 skipped, one failure: `test_the_committed_tree_passes` names this note, which is not to land |
| `gcc -std=c99 -Wall -Wextra -Werror -fsyntax-only -D__ANDROID__` on `package_builder.c`, `update_check.c`, `scr_settings.c`, `input_settings.c`, `player_state.c` | PASS at `56861e5f0` |
| `ruff check`, `tools/lint_docs.py` | PASS |
| Mutants | 28 of 28 killed: 6 for the cancel, 7 for the review's items, 3 for #6103, 7 for #3750, 4 for #5109, 1 for #5103's double click |

**NOT_RUN:** `make contrib-check` as a whole, `src/player/main.c` (needs SDL3; it changed in a few
lines), the player window tests in `tests/native/test_player_ui.py` (they need the SDL3 player; the
charge question's new one there was adapted, not run, and the Steam Deck one now starts with Large
text), markdownlint, Betterleaks, Windows, an NDK or Gradle build, any device or emulator. GitHub
never built #5381 at `0dfdcbf337a1`: it clashes with main, so only the provenance and verdict jobs
ran. Provenance is red because `AppUpdate.java` and `HttpsGet.java` are not admitted yet, as
expected.

## On a device

1. Start a download, stall the network (a proxy that holds the connection), press Cancel: it must
   stop within a second.
2. Install with "Install unknown apps" off, on Android 11 and on a newer one: read the card, give
   the permission, and see whether the app closes.
3. Leave Android's prompt without an answer: after five minutes the page offers Install again.
4. Install a newer version: afterwards `downloads` in the app's files no longer holds that APK.
5. #6103: hold a handheld each way round and start a game 20 times: its first picture is upright.
6. #3750: play a long run, then `du` its `player-boot-*.events` file in the app's cache: at most about
   21 MiB. The system log must not say `NK_RUN_LOG_STOPPED`.
7. #5109: on an Android TV with cleared app data: Large text, no touch pad in a game; turn it on in
   Controls and start again.
8. #5103: on mobile data, Download asks and Cancel fetches nothing; on Wi-Fi it starts at once.

## Needs the maintainer

- **New player text:** "Android needs your permission before Nakagawa can install its update. Turn
  it on in the page that opened, then choose Install again. If Nakagawa closes, open it, check for
  updates and download it again." Only the last sentence is new. The title "Install cancelled" is
  now "Install canceled".
- **New player text, #5103:** "This connection may charge for data. Download the update anyway?"
  with the buttons Download and Cancel.
- Admitting `AppUpdate.java` and `HttpsGet.java`, and the raised counts in
  `tools/test_platform_seam.py`.
- #3750: whether games built before the limit may run without it until their next build.
