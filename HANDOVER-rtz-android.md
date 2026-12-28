# Handover: Road to Zero, Android lane (lane 7)

This file is a hand-over note for the lead sessions. Drop it before anything on this
branch lands. Written by an AI agent (Claude Code, a cloud session) for the maintainer.

## What this branch holds

`claude/rtz-android-20261228`, on main `b11c4be0`: pull request #5381 (pushed head
`0dfdcbf337a1`), the merge of main, and four new commits. No pull request of its own.

| Commit | What |
| --- | --- |
| `0ea56f6f3` | Merge of main `b11c4be0` into #5381. Three clashes: `update_check.c`, `main.c`, `test_update_check.c` |
| `a59494228ee1` | #5211 on Android: a canceled request ends within about 100 ms while the network holds it |
| `2cd13880db2a` | The six "should change" items of the Dec 22 review of #5381 |
| `362e8a06f` | #6103: a game starts in the direction the handheld is held in |
| `3e472c51a` | #3750, Android's part: a game's run log takes a bounded part of the storage |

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

Then this patch (`git apply`), or Go offline, 6149's Content-Type check and #5130's rule on text for Java
miss Android's client, and the two new title entries miss 6149's longer `configChanges`. With them, all 280 tests of `tools.test_android_build` pass on the joined
tree, and so do `test_update_check`, `test_package_builder`, `test_cheat_db`, `test_cover_art`,
`test_adhoc_servers` and `test_news`.

<details><summary>The changes after the merge</summary>

```diff
diff --git a/android/app/src/main/AndroidManifest.xml b/android/app/src/main/AndroidManifest.xml
index 4cc6c3b9c..a6dec9708 100644
--- a/android/app/src/main/AndroidManifest.xml
+++ b/android/app/src/main/AndroidManifest.xml
@@ -120,7 +120,7 @@
             android:exported="false"
             android:launchMode="singleTask"
             android:screenOrientation="landscape"
-            android:configChanges="layoutDirection|locale|orientation|uiMode|screenLayout|screenSize|smallestScreenSize|keyboard|keyboardHidden|navigation"
+            android:configChanges="layoutDirection|locale|density|fontScale|fontWeightAdjustment|orientation|uiMode|screenLayout|screenSize|smallestScreenSize|keyboard|keyboardHidden|navigation|touchscreen|colorMode"
             android:preferMinimalPostProcessing="true" />
         <activity
             android:name=".TitleActivity$ReverseLandscape"
@@ -128,7 +128,7 @@
             android:exported="false"
             android:launchMode="singleTask"
             android:screenOrientation="reverseLandscape"
-            android:configChanges="layoutDirection|locale|orientation|uiMode|screenLayout|screenSize|smallestScreenSize|keyboard|keyboardHidden|navigation"
+            android:configChanges="layoutDirection|locale|density|fontScale|fontWeightAdjustment|orientation|uiMode|screenLayout|screenSize|smallestScreenSize|keyboard|keyboardHidden|navigation|touchscreen|colorMode"
             android:preferMinimalPostProcessing="true" />
 
         <!-- Keeps a package build going while the screen is off (BuildService, #5103). In the
diff --git a/android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java b/android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java
index 50d1d12ca..615016c12 100644
--- a/android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java
+++ b/android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java
@@ -49,6 +49,8 @@ final class HttpsGet {
     int status = NO_ANSWER;
     /** The Location header, or null. */
     String location;
+    /** The Content-Type header, or null. */
+    String contentType;
     /** The Content-Length, or -1 when the answer has none. */
     long contentLength = -1;
 
@@ -102,6 +104,7 @@ final class HttpsGet {
             if (answer < 0) return;
             mBody = answer >= 400 ? connection.getErrorStream() : connection.getInputStream();
             location = connection.getHeaderField("Location");
+            contentType = connection.getContentType();
             contentLength = connection.getContentLengthLong();
             status = answer;
         } catch (IOException | RuntimeException e) {
diff --git a/src/core/nk_platform.h b/src/core/nk_platform.h
index 35382e65b..9851d3cd5 100644
--- a/src/core/nk_platform.h
+++ b/src/core/nk_platform.h
@@ -1148,6 +1148,7 @@ typedef bool (*NkAndroidHttpsGoOn)(void *context);
 typedef struct {
     int status;
     char location[2048];   /* Location; empty when absent or too long to keep */
+    char media_type[96];   /* Content-Type; empty when absent, "?" when too long to keep */
     bool has_length;       /* whether the answer has a Content-Length */
     uint64_t length;
 } NkAndroidHttpsHead;
diff --git a/src/core/nk_platform_posix.c b/src/core/nk_platform_posix.c
index 90cc16539..73d016bbd 100644
--- a/src/core/nk_platform_posix.c
+++ b/src/core/nk_platform_posix.c
@@ -3411,6 +3411,7 @@ static jmethodID s_android_https_read;
 static jmethodID s_android_https_close;
 static jfieldID s_android_https_status;
 static jfieldID s_android_https_location;
+static jfieldID s_android_https_type;
 static jfieldID s_android_https_length;
 /* AppUpdate.install (nk_platform_android_install_update). */
 static jclass s_android_update_class;
@@ -3556,7 +3557,9 @@ static void android_https_load(JNIEnv *env) {
             ? (*env)->GetFieldID(env, https, "status", "I") : NULL;
         s_android_https_location = s_android_https_status
             ? (*env)->GetFieldID(env, https, "location", "Ljava/lang/String;") : NULL;
-        s_android_https_length = s_android_https_location
+        s_android_https_type = s_android_https_location
+            ? (*env)->GetFieldID(env, https, "contentType", "Ljava/lang/String;") : NULL;
+        s_android_https_length = s_android_https_type
             ? (*env)->GetFieldID(env, https, "contentLength", "J") : NULL;
     }
     if (https && s_android_https_length) {
@@ -4400,6 +4403,23 @@ static void android_thread_detach(bool attached) {
     if (attached) (*s_android_vm)->DetachCurrentThread(s_android_vm);
 }
 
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
+}
+
 static bool android_https_goes_on(const NkAndroidHttps *request) {
     return !request->go_on || request->go_on(request->go_on_context);
 }
@@ -4437,8 +4457,8 @@ bool nk_platform_android_https_get(const char *url, const char *user_agent,
     }
     /* What the read needs is made first, so a request that is sent can be read. */
     jbyteArray chunk = result ? (*env)->NewByteArray(env, NK_ANDROID_HTTPS_CHUNK) : NULL;
-    jstring jurl = chunk ? (*env)->NewStringUTF(env, url) : NULL;
-    jstring jagent = jurl ? (*env)->NewStringUTF(env, user_agent) : NULL;
+    jstring jurl = chunk ? (jstring)nk_platform_android_new_string(env, url, "the request address", false) : NULL;
+    jstring jagent = jurl ? (jstring)nk_platform_android_new_string(env, user_agent, "the user agent", false) : NULL;
     jobject get = jagent ? (*env)->CallStaticObjectMethod(env, s_android_https_class,
                                                           s_android_https_open, jurl, jagent)
                          : NULL;
@@ -4453,13 +4473,10 @@ bool nk_platform_android_https_get(const char *url, const char *user_agent,
     }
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
         head->length = announced >= 0 ? (uint64_t)announced : 0u;
@@ -4532,8 +4549,8 @@ int nk_platform_android_install_update(const char *apk_path, const char *expecte
         return NK_ANDROID_UPDATE_NO_WINDOW;
     }
     int result = NK_ANDROID_UPDATE_FAILED;
-    jstring path = (*env)->NewStringUTF(env, apk_path);
-    jstring digest = path && expected_sha256 ? (*env)->NewStringUTF(env, expected_sha256) : NULL;
+    jstring path = (jstring)nk_platform_android_new_string(env, apk_path, "the update file", false);
+    jstring digest = path && expected_sha256 ? (jstring)nk_platform_android_new_string(env, expected_sha256, "the update checksum", false) : NULL;
     if (path && digest) {
         result = (int)(*env)->CallStaticIntMethod(env, s_android_update_class,
                                                   s_android_update_install, path, digest);
diff --git a/src/player/package_builder.c b/src/player/package_builder.c
index dfea75cf0..56da64ccf 100644
--- a/src/player/package_builder.c
+++ b/src/player/package_builder.c
@@ -2687,8 +2687,8 @@ static const PackageNativeRequest k_native_request = curl_open_request;
    features (#5102): the update check and download, cover art, the server list, news and the
    cheat database, each behind its own switch. A request with a body, or with a key (Add to
    Steam's pictures, which no Android build offers), is refused.
-   The request's own thread owns the Java answer: it reads the cancel between its
-   short waits for the network, and closes the answer itself (#5211). */
+   The request's own thread owns the Java answer: it reads the cancel and Go offline between
+   its short waits for the network, and closes the answer itself (#5211). */
 typedef struct {
     NkAndroidHttps *answer;
     NkAndroidHttpsHead head;   /* hop->location points into it */
@@ -2722,7 +2722,7 @@ static bool android_get_once(void *context, const char *url, const char *user_ag
     PackageHttpCancel *cancel = (PackageHttpCancel *)context;
     memset(hop, 0, sizeof(*hop));
     if (http_cancel_requested(cancel)) {
-        hop->refused = k_request_cancelled;
+        hop->refused = nk_offline() ? PACKAGE_HTTP_REFUSED_OFFLINE : k_request_cancelled;
         return false;
     }
     AndroidHop *state = (AndroidHop *)calloc(1u, sizeof(*state));
@@ -2732,7 +2732,7 @@ static bool android_get_once(void *context, const char *url, const char *user_ag
                                                         &state->head, &state->answer);
     if (!answered || http_cancel_requested(cancel)) {
         /* It may have been sent, so a cancel is a failure here and no refusal. */
-        if (http_cancel_requested(cancel)) hop->failure = "the request was cancelled";
+        if (http_cancel_requested(cancel)) hop->failure = k_request_ended;
         if (answered) android_hop_close(state);
         else free(state);
         return false;
@@ -2741,6 +2741,7 @@ static bool android_get_once(void *context, const char *url, const char *user_ag
     hop->location = state->head.location[0] ? state->head.location : NULL;
     hop->has_content_length = state->head.has_length;
     hop->content_length = state->head.length;
+    snprintf(hop->media_type, sizeof(hop->media_type), "%s", state->head.media_type);
     hop->context = state;
     hop->read = android_hop_read;
     hop->close = android_hop_close;
diff --git a/tools/test_android_build.py b/tools/test_android_build.py
index 21986e07e..adeb8ae83 100644
--- a/tools/test_android_build.py
+++ b/tools/test_android_build.py
@@ -1823,7 +1823,7 @@ class AndroidAppContractTests(unittest.TestCase):
                                           "screenLayout", "screenSize", "smallestScreenSize", "touchscreen",
                                           "colorMode"},
                                          set((handled or "").split("|")))
-        self.assertEqual(found, 2, "the launcher's activity and the title's")
+        self.assertEqual(found, 4, "the launcher's activity and the title's three entries")
 
     def test_the_presenter_follows_a_rotated_surface(self) -> None:
         """Rotating a title showed its picture on its side and stretched: the swapchain was made
@@ -2594,7 +2594,9 @@ class AndroidAppContractTests(unittest.TestCase):
         manifest = ET.parse(ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").getroot()
         processes = {node.get(ANDROID_NS + "name"): node.get(ANDROID_NS + "process")
                      for node in manifest.iter("activity")}
-        self.assertEqual(processes, {".LauncherActivity": None, ".TitleActivity": ":title"})
+        self.assertEqual(processes, {".LauncherActivity": None, ".TitleActivity": ":title",
+                                     ".TitleActivity$Landscape": ":title",
+                                     ".TitleActivity$ReverseLandscape": ":title"})
         posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
         android = posix[posix.index("static bool android_read_int(const char *path, int *out) {"):]
         android = android[:android.index("\nvoid nk_platform_close_process(")]
@@ -5938,6 +5940,7 @@ public final class HttpsGetProbe {
             return status;
         }
         @Override public String getHeaderField(String name) { return name.equals("Location") ? location : null; }
+        @Override public String getContentType() { return null; }
         @Override public long getContentLengthLong() { return length; }
         private InputStream stream() {
             return new ByteArrayInputStream(body) {
@@ -5991,7 +5994,9 @@ class AndroidNativeHttpsTests(unittest.TestCase):
 #include "cheat_db.h"
 #include "news.h"
 #include "nk_platform.h"
+#include "nk_shared_helpers.h"
 #include <assert.h>
+#include <stdio.h>
 #include <string.h>
 
 struct NkAndroidHttps { bool read; };
@@ -6009,6 +6014,7 @@ bool nk_platform_android_https_get(const char *url, const char *agent, NkAndroid
     answer.read = false;
     memset(head, 0, sizeof(*head));
     head->status = 200;
+    snprintf(head->media_type, sizeof(head->media_type), "text/plain; charset=utf-8");
     head->has_length = true;
     head->length = sizeof(payload) - 1;
     *out = &answer;
@@ -6041,6 +6047,8 @@ int main(int argc, char **argv) {
     assert(package_builder_native_transport_request(&options, url, host, "GET", NULL, NULL, 0,
                                                      &response));
     assert(opened == 1 && response.http_status == 200 && strcmp(response.final_url, url) == 0);
+    assert(package_http_type_matches(&response, "text/plain"));
+    assert(!package_http_type_matches(&response, "application/json"));
     unsigned char bytes[sizeof(payload)];
     size_t size;
     assert(response.read(response.context, bytes, sizeof(bytes), &size));
@@ -6056,6 +6064,12 @@ int main(int argc, char **argv) {
     /* Only the feature's own host is asked, and no key leaves on this client. */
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
     assert(!package_builder_native_transport_get_following(&options, url, "other.example", &response));
@@ -6068,7 +6082,8 @@ int main(int argc, char **argv) {
             program = work / "probe"
             subprocess.run(["cc", "-std=gnu11", "-Werror=incompatible-pointer-types", "-D__ANDROID__",
                             "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "src" / "core"),
-                            "-I", str(player), str(player / "package_builder.c"), str(harness),
+                            "-I", str(player), str(player / "package_builder.c"),
+                            str(ROOT / "src" / "core" / "nk_shared_helpers.c"), str(harness),
                             "-Wl,--gc-sections", "-o", str(program)], check=True, timeout=60)
             for feature in ("news", "cheat-db"):
                 with self.subTest(feature=feature):
@@ -6108,6 +6123,7 @@ public final class HttpsCancelProbe {
         @Override public boolean usingProxy() { return false; }
         @Override public int getResponseCode() { return where.equals("answer") ? stall() : 200; }
         @Override public String getHeaderField(String name) { return null; }
+        @Override public String getContentType() { return "text/plain"; }
         @Override public long getContentLengthLong() { return 64; }
         @Override public InputStream getInputStream() {
             return new InputStream() {
@@ -6122,11 +6138,11 @@ public final class HttpsCancelProbe {
     }
 
     static native void begin(String url, String host);
-    static native void stop();
+    static native void stop(boolean offline);
     static native String end();
 
     public static void main(String[] args) throws Exception {
-        // args: library, where it stalls (answer, read, nowhere)
+        // args: library, where it stalls (answer, read, nowhere), how it ends (cancel, offline)
         URL.setURLStreamHandlerFactory(protocol -> !protocol.equals("https") ? null : new URLStreamHandler() {
             @Override protected URLConnection openConnection(URL url) { return new Stalled(url, args[1]); }
         });
@@ -6134,7 +6150,7 @@ public final class HttpsCancelProbe {
         begin("https://news.example/feed", "news.example");
         if (!args[1].equals("nowhere")) {
             blocked.await();
-            stop();
+            stop(args[2].equals("offline"));
         }
         System.out.println(end() + " disconnected=" + (disconnects.get() > 0));
         System.out.flush();
@@ -6143,6 +6159,7 @@ public final class HttpsCancelProbe {
 """
 
 _HTTPS_CANCEL_C = r"""
+#include "nk_shared_helpers.h"
 #include "package_builder.h"
 #include <jni.h>
 #include <pthread.h>
@@ -6185,11 +6202,12 @@ JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_begin(
 }
 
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
 
 JNIEXPORT jstring JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_end(JNIEnv *env, jclass cls) {
@@ -6206,7 +6224,7 @@ JNIEXPORT jstring JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_end(
 
 @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
 class AndroidHttpsCancelTests(unittest.TestCase):
-    """Cancel while the network holds a request (#5211): the player's native
+    """Cancel, and Go offline, while the network holds a request (#5211): the player's native
     transport, its JNI side and HttpsGet as shipped, in one host JVM. Only the connection is a
     stand-in, and it never comes back from the call it stalls in."""
 
@@ -6253,8 +6271,8 @@ class AndroidHttpsCancelTests(unittest.TestCase):
         cls.command = [cast_str(java), "-Xcheck:jni", "-cp", str(classes),
                        "io.github.jstar269.nakagawa.HttpsCancelProbe", str(library)]
 
-    def _ends(self, stalls: str) -> dict[str, str]:
-        ran = subprocess.run([*self.command, stalls], check=False, capture_output=True, text=True, timeout=20)
+    def _ends(self, stalls: str, how: str) -> dict[str, str]:
+        ran = subprocess.run([*self.command, stalls, how], check=False, capture_output=True, text=True, timeout=20)
         self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
         self.assertNotIn("WARNING in native method", ran.stdout)
         self.assertNotIn("FATAL ERROR in native method", ran.stdout + ran.stderr)
@@ -6262,22 +6280,26 @@ class AndroidHttpsCancelTests(unittest.TestCase):
         return dict(re.findall(r"(\w+)=(.*?)(?= \w+=|$)", line))
 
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
 
 
 _RUN_LOG_C = r"""
@@ -6516,6 +6538,8 @@ class AndroidHttpsGetTests(unittest.TestCase):
         self.assertIn("    int status = NO_ANSWER;", source)
         self.assertIn('"location", "Ljava/lang/String;"', posix)
         self.assertIn("    String location;", source)
+        self.assertIn('"contentType", "Ljava/lang/String;"', posix)
+        self.assertIn("    String contentType;", source)
         self.assertIn('"contentLength", "J"', posix)
         self.assertIn("    long contentLength = -1;", source)
         builder = (ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
```

</details>

## Tests at `3e472c51a`

Linux x86-64, GCC, no SDL3, no Android SDK. The native and screen rows ran at `2cd13880db2a`;
`test_posix_process` and `test_launch_resolution` ran again at `3e472c51a`:

| What | Result |
| --- | --- |
| `tools.test_android_build` | PASS, 270 tests, 8 skipped |
| `test_failure_codes`, `test_platform_seam`, `test_lint_docs`, `test_build_system_parity`, `test_native_host_backends` | PASS, 276 tests, 5 skipped |
| `tools.test_publish_audit` | One failure, `test_the_committed_tree_passes`: it names this note |
| `tests.native.test_player_ui`: the string, error code and update report classes | PASS, 13 tests |
| Native tests (`make native-core-tests`, run four at a time) | 36 PASS; `test_nk_achievements` and one root-only `test_update_check` case skipped; `test_disc_expand` not built here |
| `test_player_state` | Passes alone (12 cases NOT_RUN on this host). It aborted once while three other tests ran beside it; the reason was not captured |
| `nk-ui-player-screens-selftest` | PASS |
| `gcc -std=c99 -Wall -Wextra -Werror -fsyntax-only -D__ANDROID__` on `package_builder.c`, `update_check.c`, `scr_settings.c` | PASS |
| `ruff check`, `tools/lint_docs.py` | PASS |
| `tools/publish_audit.py --tracked-only --worktree --public-scope --provenance-self-consistency` | Names only this note, which is not to land |
| Mutants | 23 of 23 killed: 6 for the cancel, 7 for the review's items, 3 for #6103, 7 for #3750 |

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
5. #6103: hold a handheld each way round and start a game 20 times: its first picture is upright.
6. #3750: play a long run, then `du` its `player-boot-*.events` file in the app's cache: at most about
   21 MiB. The system log must not say `NK_RUN_LOG_STOPPED`.

## Needs the maintainer

- **New player text:** "Android needs your permission before Nakagawa can install its update. Turn
  it on in the page that opened, then choose Install again. If Nakagawa closes, open it, check for
  updates and download it again." Only the last sentence is new. The title "Install cancelled" is
  now "Install canceled".
- Admitting `AppUpdate.java` and `HttpsGet.java`, and the raised counts in
  `tools/test_platform_seam.py`.
- #3750: whether games built before the limit may run without it until their next build.
