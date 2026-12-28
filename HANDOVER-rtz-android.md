# Handover: Road to Zero, Android lane (lane 7)

This file is a hand-over note for the lead sessions. Drop it before anything on this
branch lands. Written by an AI agent (Claude Code, a cloud session) for the maintainer.

## What this branch holds

`claude/rtz-android-20261228`, on main `b11c4be0`: pull request #5381 (pushed head
`0dfdcbf337a1`), the merge of main, and two new commits. No pull request of its own.

| Commit | What |
| --- | --- |
| `0ea56f6f3` | Merge of main `b11c4be0` into #5381. Three clashes: `update_check.c`, `main.c`, `test_update_check.c` |
| `a59494228ee1` | #5211 on Android: a canceled request ends within about 100 ms while the network holds it |
| `2cd13880db2a` | The six "should change" items of the Dec 22 review of #5381 |

**The merge alone does not build for Android.** Main gave `PackageNativeRequest` a `key`
argument and #5381's `android_request` still had the old shape, which the NDK's Clang refuses.
The earlier note said the syntax check passed there; it did not. `a59494228ee1` repairs it, and the host
test now compiles with `-Werror=incompatible-pointer-types`. #5381's own head is not affected.

### #5211, Android

`HttpsGet` runs the blocking calls on a thread of the request's own; the player's thread waits in
100 ms steps and asks the cancel between them, as pull request 6149 does for libcurl and WinHTTP.
A cancel closes nothing from another native thread and needs no lock or hook.

- **Use this in place of `d706588d5`** (wave 2). That commit adds a second Android client, also
  named `HttpsGet`, inside `NakagawaHost.java`, so the two can't land together.
- The Cancel button reaches the request only with 6149, which gives the update job its
  `PackageHttpCancel`. On main alone, news and the cheat database profit.
- #5211 can close once this and 6149 are in and a stalled download was canceled on a device.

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

## Other issues looked at

- **#5061** is closed since Dec 22 (#5386).
- **#5130 and #5435:** pull request 6149 holds all of #5887, its last two commits too, and closes
  both. Nothing left to do; #5887 can close with it.
- **#5839:** with this branch Android has an update check, so a start with Online play on offers a
  newer version there too (`update_check_available`). Read in the source, not run.

## Joining with 6149 (`c6338208737b`)

Tried here and not pushed, because the project's push check refuses the font 6149 carries until it
is on main. Five files clash, one place each:

1. `docs/FAILURE_CODES.md`: this branch's `UPDATE_PLATFORM_UNSUPPORTED` row, then 6149's
   `UPDATE_PROXY_SIGN_IN` row.
2. `src/player/package_builder.c`: 6149's side (`package_http_end_all`).
3. `src/player/package_builder.h`: 6149's side.
4. `src/player/update_check.h`: 6149's side, with "on failure it stays cleared" kept.
5. `src/player/ui/scr_settings.c`: `if (install_again && !device &&`.

Then these changes, or Go offline, 6149's Content-Type check and #5130's rule on text for Java
miss Android's client. With them, all 274 tests of `tools.test_android_build` pass on the joined
tree, and so do `test_update_check`, `test_package_builder`, `test_cheat_db`, `test_cover_art`,
`test_adhoc_servers` and `test_news`.

<details><summary>The changes after the merge</summary>

```diff
--- a/src/player/package_builder.c
+++ b/src/player/package_builder.c
@@
    cheat database, each behind its own switch. A request with a body, or with a key (Add to
    Steam's pictures, which no Android build offers), is refused.
-   The request's own thread owns the Java answer: it reads the cancel between its
-   short waits for the network, and closes the answer itself (#5211). */
+   The request's own thread owns the Java answer: it reads the cancel and Go offline between
+   its short waits for the network, and closes the answer itself (#5211). */
 typedef struct {
     NkAndroidHttps *answer;
@@
     memset(hop, 0, sizeof(*hop));
     if (http_cancel_requested(cancel)) {
-        hop->refused = k_request_cancelled;
+        hop->refused = nk_offline() ? PACKAGE_HTTP_REFUSED_OFFLINE : k_request_cancelled;
         return false;
     }
@@
     if (!answered || http_cancel_requested(cancel)) {
         /* It may have been sent, so a cancel is a failure here and no refusal. */
-        if (http_cancel_requested(cancel)) hop->failure = "the request was cancelled";
+        if (http_cancel_requested(cancel)) hop->failure = k_request_ended;
         if (answered) android_hop_close(state);
         else free(state);
@@
     hop->has_content_length = state->head.has_length;
     hop->content_length = state->head.length;
+    snprintf(hop->media_type, sizeof(hop->media_type), "%s", state->head.media_type);
     hop->context = state;
     hop->read = android_hop_read;
--- a/src/core/nk_platform.h
+++ b/src/core/nk_platform.h
@@
     int status;
     char location[2048];   /* Location; empty when absent or too long to keep */
+    char media_type[96];   /* Content-Type; empty when absent, "?" when too long to keep */
     bool has_length;       /* whether the answer has a Content-Length */
     uint64_t length;
--- a/src/core/nk_platform_posix.c
+++ b/src/core/nk_platform_posix.c
@@
 static jfieldID s_android_https_status;
 static jfieldID s_android_https_location;
+static jfieldID s_android_https_type;
 static jfieldID s_android_https_length;
--- a/src/core/nk_platform_posix.c
+++ b/src/core/nk_platform_posix.c
@@
         s_android_https_location = s_android_https_status
             ? (*env)->GetFieldID(env, https, "location", "Ljava/lang/String;") : NULL;
-        s_android_https_length = s_android_https_location
+        s_android_https_type = s_android_https_location
+            ? (*env)->GetFieldID(env, https, "contentType", "Ljava/lang/String;") : NULL;
+        s_android_https_length = s_android_https_type
             ? (*env)->GetFieldID(env, https, "contentLength", "J") : NULL;
     }
--- a/src/core/nk_platform_posix.c
+++ b/src/core/nk_platform_posix.c
@@
 static void android_thread_detach(bool attached) {
     if (attached) (*s_android_vm)->DetachCurrentThread(s_android_vm);
+}
+
+/* A String member of the answer into out, or `instead` when it does not fit or is not valid text.
+   Empty when null. */
+static void android_https_text(JNIEnv *env, jobject get, jfieldID member, char *out,
+                               size_t out_size, const char *instead) {
+    out[0] = '\0';
+    jstring value = (jstring)(*env)->GetObjectField(env, get, member);
+    if (!value) return;
+    const size_t count = (size_t)(*env)->GetStringLength(env, value);
+    jchar *units = count < out_size ? (jchar *)malloc((count + 1u) * sizeof(*units)) : NULL;
+    if (units && count) (*env)->GetStringRegion(env, value, 0, (jsize)count, units);
+    char *text = units ? android_utf8(units, count) : NULL;
+    snprintf(out, out_size, "%s", text && strlen(text) < out_size ? text : instead);
+    free(text);
+    free(units);
+    (*env)->DeleteLocalRef(env, value);
 }
 
@@
     /* What the read needs is made first, so a request that is sent can be read. */
     jbyteArray chunk = result ? (*env)->NewByteArray(env, NK_ANDROID_HTTPS_CHUNK) : NULL;
-    jstring jurl = chunk ? (*env)->NewStringUTF(env, url) : NULL;
-    jstring jagent = jurl ? (*env)->NewStringUTF(env, user_agent) : NULL;
+    jstring jurl = chunk ? (jstring)nk_platform_android_new_string(env, url, "the request address", false) : NULL;
+    jstring jagent = jurl ? (jstring)nk_platform_android_new_string(env, user_agent, "the user agent", false) : NULL;
     jobject get = jagent ? (*env)->CallStaticObjectMethod(env, s_android_https_class,
                                                           s_android_https_open, jurl, jagent)
@@
     if (ok) {
         /* A Location too long to keep is kept empty: the redirect rule then refuses it. */
-        jstring location = (jstring)(*env)->GetObjectField(env, get, s_android_https_location);
-        const char *text = location ? (*env)->GetStringUTFChars(env, location, NULL) : NULL;
-        if (text && strlen(text) < sizeof(head->location)) {
-            snprintf(head->location, sizeof(head->location), "%s", text);
-        }
-        if (text) (*env)->ReleaseStringUTFChars(env, location, text);
-        if (location) (*env)->DeleteLocalRef(env, location);
+        android_https_text(env, get, s_android_https_location, head->location,
+                           sizeof(head->location), "");
+        android_https_text(env, get, s_android_https_type, head->media_type,
+                           sizeof(head->media_type), "?");
         jlong announced = (*env)->GetLongField(env, get, s_android_https_length);
         head->has_length = announced >= 0;
@@
     }
     int result = NK_ANDROID_UPDATE_FAILED;
-    jstring path = (*env)->NewStringUTF(env, apk_path);
-    jstring digest = path && expected_sha256 ? (*env)->NewStringUTF(env, expected_sha256) : NULL;
+    jstring path = (jstring)nk_platform_android_new_string(env, apk_path, "the update file", false);
+    jstring digest = path && expected_sha256 ? (jstring)nk_platform_android_new_string(env, expected_sha256, "the update checksum", false) : NULL;
     if (path && digest) {
         result = (int)(*env)->CallStaticIntMethod(env, s_android_update_class,
--- a/android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java
+++ b/android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java
@@
     /** The Location header, or null. */
     String location;
+    /** The Content-Type header, or null. */
+    String contentType;
     /** The Content-Length, or -1 when the answer has none. */
     long contentLength = -1;
@@
             mBody = answer >= 400 ? connection.getErrorStream() : connection.getInputStream();
             location = connection.getHeaderField("Location");
+            contentType = connection.getContentType();
             contentLength = connection.getContentLengthLong();
             status = answer;
--- a/tools/test_android_build.py
+++ b/tools/test_android_build.py
@@
         }
         @Override public String getHeaderField(String name) { return name.equals("Location") ? location : null; }
+        @Override public String getContentType() { return null; }
         @Override public long getContentLengthLong() { return length; }
         private InputStream stream() {
@@
 #include "news.h"
 #include "nk_platform.h"
+#include "nk_shared_helpers.h"
 #include <assert.h>
+#include <stdio.h>
 #include <string.h>
 
@@
     memset(head, 0, sizeof(*head));
     head->status = 200;
+    snprintf(head->media_type, sizeof(head->media_type), "text/plain; charset=utf-8");
     head->has_length = true;
     head->length = sizeof(payload) - 1;
@@
                                                      &response));
     assert(opened == 1 && response.http_status == 200 && strcmp(response.final_url, url) == 0);
+    assert(package_http_type_matches(&response, "text/plain"));
+    assert(!package_http_type_matches(&response, "application/json"));
     unsigned char bytes[sizeof(payload)];
     size_t size;
@@
     package_http_cancel_destroy(options.cancel);
     options.cancel = NULL;
+    /* Go offline refuses it by its own name. */
+    nk_offline_force_for_test(true);
+    assert(!package_builder_native_transport_request(&options, url, host, "GET", NULL, NULL, 0,
+                                                      &response));
+    assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
+    nk_offline_force_for_test(false);
     assert(!package_builder_native_transport_request(&options, url, "other.example", "GET", NULL,
                                                       NULL, 0, &response));
@@
             subprocess.run(["cc", "-std=gnu11", "-Werror=incompatible-pointer-types", "-D__ANDROID__",
                             "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "src" / "core"),
-                            "-I", str(player), str(player / "package_builder.c"), str(harness),
+                            "-I", str(player), str(player / "package_builder.c"),
+                            str(ROOT / "src" / "core" / "nk_shared_helpers.c"), str(harness),
                             "-Wl,--gc-sections", "-o", str(program)], check=True, timeout=60)
             for feature in ("news", "cheat-db"):
@@
         @Override public int getResponseCode() { return where.equals("answer") ? stall() : 200; }
         @Override public String getHeaderField(String name) { return null; }
+        @Override public String getContentType() { return "text/plain"; }
         @Override public long getContentLengthLong() { return 64; }
         @Override public InputStream getInputStream() {
@@
 
     static native void begin(String url, String host);
-    static native void stop();
+    static native void stop(boolean offline);
     static native String end();
 
     public static void main(String[] args) throws Exception {
-        // args: library, where it stalls (answer, read, nowhere)
+        // args: library, where it stalls (answer, read, nowhere), how it ends (cancel, offline)
         URL.setURLStreamHandlerFactory(protocol -> !protocol.equals("https") ? null : new URLStreamHandler() {
             @Override protected URLConnection openConnection(URL url) { return new Stalled(url, args[1]); }
@@
         if (!args[1].equals("nowhere")) {
             blocked.await();
-            stop();
+            stop(args[2].equals("offline"));
         }
         System.out.println(end() + " disconnected=" + (disconnects.get() > 0));
@@
 
 _HTTPS_CANCEL_C = r"""
+#include "nk_shared_helpers.h"
 #include "package_builder.h"
 #include <jni.h>
@@
 
 JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_stop(
-    JNIEnv *env, jclass cls) {
+    JNIEnv *env, jclass cls, jboolean offline) {
     (void)env;
     (void)cls;
     clock_gettime(CLOCK_MONOTONIC, &s_stopped);
-    package_http_cancel(s_options.cancel);
+    if (offline) nk_offline_force_for_test(true);
+    else package_http_cancel(s_options.cancel);
 }
 
@@
 @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
 class AndroidHttpsCancelTests(unittest.TestCase):
-    """Cancel while the network holds a request (#5211): the player's native
+    """Cancel, and Go offline, while the network holds a request (#5211): the player's native
     transport, its JNI side and HttpsGet as shipped, in one host JVM. Only the connection is a
     stand-in, and it never comes back from the call it stalls in."""
@@
                        "io.github.jstar269.nakagawa.HttpsCancelProbe", str(library)]
 
-    def _ends(self, stalls: str) -> dict[str, str]:
-        ran = subprocess.run([*self.command, stalls], check=False, capture_output=True, text=True, timeout=20)
+    def _ends(self, stalls: str, how: str) -> dict[str, str]:
+        ran = subprocess.run([*self.command, stalls, how], check=False, capture_output=True, text=True, timeout=20)
         self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
         self.assertNotIn("WARNING in native method", ran.stdout)
@@
 
     def test_a_request_that_nothing_stops_is_read_whole(self) -> None:
-        said = self._ends("nowhere")
+        said = self._ends("nowhere", "cancel")
         self.assertEqual((said["opened"], said["total"], said["whole"]), ("1", "1", "1"))
 
     def test_a_stall_before_the_answer_ends_at_once(self) -> None:
-        said = self._ends("answer")
-        self.assertEqual((said["opened"], said["refused"], said["failure"]),
-                         ("0", "-", "the request was cancelled"))
-        self.assertLess(int(said["ms"]), 2000)
-        self.assertEqual(said["disconnected"], "true")
+        for how in ("cancel", "offline"):
+            with self.subTest(how=how):
+                said = self._ends("answer", how)
+                self.assertEqual((said["opened"], said["refused"], said["failure"]),
+                                 ("0", "-", "the request was cancelled"))
+                self.assertLess(int(said["ms"]), 2000)
+                self.assertEqual(said["disconnected"], "true")
 
     def test_a_stall_inside_a_read_ends_at_once(self) -> None:
-        said = self._ends("read")
-        self.assertEqual((said["opened"], said["total"], said["whole"], said["again"]),
-                         ("1", "1", "0", "0"))
-        self.assertLess(int(said["ms"]), 2000)
-        self.assertEqual(said["disconnected"], "true")
+        for how in ("cancel", "offline"):
+            with self.subTest(how=how):
+                said = self._ends("read", how)
+                self.assertEqual((said["opened"], said["total"], said["whole"], said["again"]),
+                                 ("1", "1", "0", "0"))
+                self.assertLess(int(said["ms"]), 2000)
+                self.assertEqual(said["disconnected"], "true")
 
 
@@
         self.assertIn('"location", "Ljava/lang/String;"', posix)
         self.assertIn("    String location;", source)
+        self.assertIn('"contentType", "Ljava/lang/String;"', posix)
+        self.assertIn("    String contentType;", source)
         self.assertIn('"contentLength", "J"', posix)
         self.assertIn("    long contentLength = -1;", source)
```

</details>

## Tests at `2cd13880db2a`

Linux x86-64, GCC, no SDL3, no Android SDK:

| What | Result |
| --- | --- |
| `tools.test_android_build`, `test_failure_codes`, `test_platform_seam`, `test_lint_docs` | PASS, 436 tests, 8 skipped |
| `tools.test_build_system_parity`, `tools.test_native_host_backends` | PASS, at `a59494228ee1` |
| `tests.native.test_player_ui`: the string, error code and update report classes | PASS, 13 tests |
| Native tests (`make native-core-tests`, run four at a time) | 36 PASS; `test_nk_achievements` and one root-only `test_update_check` case skipped; `test_disc_expand` not built here |
| `test_player_state` | Passes alone (12 cases NOT_RUN on this host). It aborted once while three other tests ran beside it; the reason was not captured |
| `nk-ui-player-screens-selftest` | PASS |
| `gcc -std=c99 -Wall -Wextra -Werror -fsyntax-only -D__ANDROID__` on `package_builder.c`, `update_check.c`, `scr_settings.c` | PASS |
| `ruff check`, `tools/lint_docs.py` | PASS |
| `tools/publish_audit.py --tracked-only --worktree --public-scope --provenance-self-consistency` | Names only this note, which is not to land |
| Mutants | 13 of 13 killed: 6 for the cancel, 7 for the review's items |

**NOT_RUN:** `make contrib-check` as a whole, `src/player/main.c` (needs SDL3; it changed by one
function and one call), markdownlint, Betterleaks, Windows, an NDK or Gradle build, any device or
emulator. GitHub never built #5381 at `0dfdcbf337a1`: it clashes with main, so only the provenance
and verdict jobs ran. Provenance is red because `AppUpdate.java` and `HttpsGet.java` are not
admitted yet, as expected.

## On a device

1. Start a download, stall the network (a proxy that holds the connection), press Cancel: it must
   stop within a second.
2. Install with "Install unknown apps" off, on Android 11 and on a newer one: read the card, give
   the permission, and see whether the app closes.
3. Leave Android's prompt without an answer: after five minutes the page offers Install again.
4. Install a newer version: afterwards `downloads` in the app's files no longer holds that APK.

## Needs the maintainer

- **New player text:** "Android needs your permission before Nakagawa can install its update. Turn
  it on in the page that opened, then choose Install again. If Nakagawa closes, open it, check for
  updates and download it again." Only the last sentence is new. The title "Install cancelled" is
  now "Install canceled".
- Admitting `AppUpdate.java` and `HttpsGet.java`, and the raised counts in
  `tools/test_platform_seam.py`.
