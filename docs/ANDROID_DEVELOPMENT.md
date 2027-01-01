# Android development

Status: the launcher builds for arm64-v8a and x86_64. A local APK can include the source-owned demos on
arm64-v8a only; the demos have run in the emulator under ARM translation. Four retail games have started from
unchanged PC exports on one phone and reached their first screens
([what was seen](#build-the-package-on-the-pc-experimental)); none was played beyond those screens in that test,
gameplay from an unchanged PC export remains unverified, and the on-device document picker
round trip is unverified. A supported-device list is unavailable ([#360](https://github.com/Jstar269/nakagawa-recomp/issues/360)).

This page covers building and running the Android app from source. The plan it belongs to is in
[`PLATFORM_PORTABILITY.md`](PLATFORM_PORTABILITY.md#3-android).

## Play on an Android handheld (Experimental)

This is the player route for a 64-bit ARM handheld with Android 11 or later and Vulkan 1.1. The launcher APK
does not include games, demos or a compiler. You build your own game on a PC first. With a debug build of the
app, four retail games have started this way on one phone and reached their first screens. None of the four was
played beyond those screens in this test, so gameplay from an unchanged PC export remains unverified. The one
title screen measured ran at about 12 frames per second; gameplay speed remains unmeasured in these four tests.

1. **Install and open Nakagawa.** In [Releases](https://github.com/Jstar269/Nakagawa-Recomp/releases), open the
   version you want. If it ships Android, use the signed `nakagawa-recomp-<version>-android-arm64.apk` and
   compare its SHA-256 with the adjacent `.apk.sha256`. Don't use the unsigned build or substitute a
   development APK. If Android won't update an existing install, don't uninstall it to get past the error: you
   can lose the library and saves. On a new profile, if **Choose a nickname** appears, choose **Skip** to keep
   **Player**, or enter one and choose **Done**. The library opens with no games until you add one.
   Android asks for a permission only when a feature needs it: [each one and why](#permissions-5103).
2. **Add your disc on both copies.** Keep the same disc image on your PC and a copy your handheld can read.
   Choose **Choose a disc image**: the button on an empty library, or the line on **Add a disc image you own**
   once the library lists games. Pick the image. Leave a picked ISO in place and keep its SD card inserted.
   If the card is missing, put it back. If you moved the image or the app lost access, use **Choose a disc
   image** on the game's page to pick it again. The same image keeps its build and saves.
   If the app needs a copy, the page shows progress and **Cancel copying** before it checks the disc.
   Check the title and disc ID, then choose **Add to library** if offered: the
   game's page opens. Let any copying finish. A supported disc that is ready to
   add shows **Game found**. An untested disc can show **Not tested yet** and still offer **Add to library**.
   If the card shows **Needs your files**, Nakagawa couldn't decrypt some of the disc's program files. Put
   decrypted copies made from your own disc on the handheld, under the names the card lists (upper or lower
   case doesn't matter), choose **Choose files** and pick them, several at once if you like. The app copies
   them into the game's private folder and checks the disc again by itself; when nothing is missing, the card
   offers **Add to library**. The card names what it left out: a file it didn't ask for, one that isn't a
   working decrypted file, or two files with the same name. It lists at most eight files, so a disc that needs
   more takes more than one pick. A good file already in the folder stays. This was tested on a PC with
   Android's screens, not on a device yet. A matching title or disc ID is not evidence that two different
   revisions of the image match.

   Until the package is copied over, the game's page on Android shows no build button and instead tells you to
   build for Android on a computer and copy the package to the device. Build the package on your PC in step 3 and
   copy it over in step 4. An APK that carries the build tools offers the build on the device itself instead
   ([Building on the device](#building-on-the-device-experimental)).
3. **Build on the PC.** On a desktop Nakagawa build that offers Android export, open the game's page and choose
   **Build for Android (Experimental)** if it is offered. Choose **Choose APK**, select the same APK you
   installed on the handheld, then choose **Build**, or **Build again** if the dialog shows a ready export for
   this image. If **Android NDK needed** appears, follow that card and choose **Check again**;
   Nakagawa does not download the NDK. If it asks for its Windows build tools, **Download** approves that
   separate download and **Cancel** stops it. Check the version beside the game's name. **Standard** is
   the default. For Ace, first choose it under **Play mode** on the game's page.
   On **Android build ready**, choose **Open folder**.
4. **Copy the exported file.** Copy the `.nkandroid` file there to the handheld, for example by USB.
   Open the same game in the app. Match the play mode and any custom Ace parts.
   Use **Choose exported file** and pick that file. The app adds the package to its inbox. The page
   then shows **IMPORT AND PLAY** as below.
   Over USB, copy only this file: the app cannot read folders copied that way.
5. **Start the game.** Open the matching disc's page. Wait if it says **CHECKING BUILD**. Choose
   **IMPORT AND PLAY** if it appears; if the installed package is ready, choose **PLAY**. Before a build is
   added, the app asks **Add this game build?**, because such a file is a program: choose **Add** only if you made
   it yourself. For an exported file the question comes when you choose the file. **Cancel** changes nothing.
   Import does not
   replace a package already installed. If neither launch button is available, finish or retry the package
   check if the page offers that action, then check the disc image and choose the exported file again. An existing but
   unusable package can also block import; Import does not replace it, but a different build in the inbox
   gets **Replace and play** (below). If **Game not ready**
   appears, use **Copy details** for the package check's reason.
   **Game data missing** means the title still needs its own data files. Don't remove the app or its saves to
   make a different package install.

   **If a package is already installed:** if the game is running, save in the game, wait for the save to finish,
   then quit to the library. Open the game's page, choose **Choose exported file** and pick the newer
   `.nkandroid` file for that mode. Once the new build passes the checks, the top of the page offers
   **Replace and play** and, if the old build still works, **Play installed**. **Replace and play** checks
   the new build again, swaps it in and starts the game. If that check fails, the installed build stays as it was. Saves are never
   touched. If the library has two entries for the same disc ID, they share the package and the page offers
   no replacement ([below](#import-a-pc-package-for-a-disc-in-the-library)).

6. **Play and pause.** Hold your phone upright to put the picture above the controls.
   The game follows your screen rotation setting.
   By default, L and R are above, the D-pad and stick on the left, the face buttons on the right, and
   Select and Start below. The stick starts where your thumb lands, on it or beside it, and comes along if the
   thumb slides past its edge.
   The touch pad hides when you connect a game controller, press one of its buttons or move its stick. Touch
   the screen to bring it back: the first touch only shows it, the next one presses. If the controller you are
   playing with disconnects, the game pauses; if you are playing by touch, it goes on.
   In **Settings → Controls**, set **Touch pad** to **Off** to hide it and stop its buttons from
   responding to touch, for all games or just the game whose mapping you're editing.
   Choose **Layout** to change that same mapping.
   Tap **Sideways** or **Upright** to switch layouts.
   Drag a button to move it.
   Tap **Drag to move** to switch to **Drag to resize**, then drag up to grow or down to shrink.
   With a keyboard or controller, use **Choose next button**, then choose a direction, **+** or **-**.
   Changes save when you let go or take a step.
   **Reset layout** restores just the view shown.
   Pause stays fixed.
   When a game asks a question or shows its saves, tap the answer or the save. Drag a long list to see the rest.
   Music from another app stops while you play and comes back when you pause.
   To pause, tap the two bars between L and R, or beside L on a tablet. Android’s **Back** button or gesture
   also opens the pause menu if it reaches the game. If Back dismisses a keyboard first, use Back again
   after the keyboard closes. A controller's **Guide** button also opens the menu if Android delivers it to
   the game. A controller's **Back** button is PSP Select by default. Choose **Resume** to continue, or save
   in the game first and then choose **Quit to library** and confirm. If you can return to the launcher that
   started the game, the game page offers **STOP GAME**.
   It does not save for you. If the game is saving, let it finish before stopping.
   Before leaving the PC behind, check that the game opens, the controls respond, and you can load a save.
7. **Bring a save from a folder.** Stop the game, open its **Saves** page, and choose **Add a save**.
   In Android's folder picker, choose one save folder containing `PARAM.SFO`, not the whole
   `SAVEDATA` folder. Cancelling the picker leaves the save alone. If Nakagawa asks whether to replace a
   same-name save, choose **Cancel** unless you want the replacement; it backs up the current saves before
   replacing. Keep the original folder and confirm in the game that it loads the progress you expect.
   On the PC, close the game and choose **Saves > Open save folder**. On a shared Memory Stick this opens
   the common `PSP/SAVEDATA` folder; copy only the complete folder you can identify as this game’s current save.
   If it opens the game’s Memory Stick folder instead, look in `PSP/SAVEDATA` inside it. Choose the folder
   that directly contains `PARAM.SFO`, copy it to a location Android’s picker can read, and keep the PC copy.
   If you use a custom `SR_MEMSTICK`, check that location instead.
   Android normally keeps the active saves under `saves/Memory Stick/PSP/SAVEDATA` inside the app's private data,
   not in `package-import`. **Back up saves** is a local backup inside the app, not a copy you can move to a PC.
   To take a copy out, use **Copy to a folder** (next step). There is no sync or **Open save folder** on Android.
   Do not clear app data or uninstall to fix a package or update. Clearing app data erases the app’s saves and
   local backups; uninstalling can erase them too. If you must do either, copy each game's saves to a folder
   first and check that the ZIP opens. Keep the old installation if an update is refused. Android’s backup and
   device transfer are configured to exclude these files.
   - **The folder picker didn't open:** choose **Back** and try **Add a save** again. No save was added.
   - **Save not added:** choose **Back**, pick one accessible folder containing `PARAM.SFO`, and check
     that there is space to copy its files.
   - **The save was not added:** the folder was selected but the copy or validation failed. Read the message
     and keep the original. If it mentions a backup or a copy left aside, keep that too before trying again.
     Nakagawa can't read an encrypted PSP save yet, so it refuses one.
8. **Copy a game's saves out.** Stop the game, open its **Saves** page, choose **Copy to a folder**, and pick
   a place in Android's folder picker. Nakagawa makes one new folder there, named for the game, its disc ID, the
   date and the time, and writes one ZIP file into it, the same ZIP **Back up saves** makes. It reads the file
   back and compares it before it says that the copy is done. The saves in the app stay as they are.
   - Trust the copy only when the page said **Copied and checked**. After **Stop**, an error, or if the app was
     closed during the copy, the folder is not complete. Nakagawa deletes nothing outside the app, so delete
     that folder yourself.
   - Pick a place no other app writes to. If something else appears in the new folder, or a name changes,
     Nakagawa stops and says so ([how](#copying-saves-out)).
   - To use the copy, unpack the ZIP. **Add a save**, on a PC or another Android device, takes one unpacked
     folder that contains `PARAM.SFO`. A real PSP doesn't read these files, so don't copy them over the saves on
     your PSP's Memory Stick ([Saves and a real PSP](SETUP.md#install-update-and-uninstall-windows)).

## Try the free showcase demo

F-Droid reviewers can try the app with our free [3D demo](SHOWCASE.md). You need no commercial game and no firmware.

You need a Linux computer with [PSPDEV](SETUP.md#linux-headless-showcase), the desktop version of Nakagawa and the
[Android build tools](#build-the-package-on-the-pc-experimental). Run this in the source folder. The demo gets the
test ID `TEST80006`, because the app keeps `TEST00007` for the demo that comes with it.

```bash
python tests/fixtures/showcase/showcase.py build-prx --out-dir build/review
PYTHONPATH=tests/fixtures/showcase python - <<'PY'
from pathlib import Path
import showcase

out = Path("build/review")
scene = showcase.DEMOS[0]
showcase.write_iso(out / "TEST80006.iso", "TEST80006", scene["display_name"],
                   showcase.make_icon_png(scene["palette"]), (out / "showcase_scene_app.prx").read_bytes(),
                   (out / showcase.PSPSDK_LICENSE_NAME).read_bytes())
PY
```

1. Add `build/review/TEST80006.iso` to the library on the computer. It shows **Not tested yet**, which is normal for
   a test ID. Then run `python tools/nk_cli.py build-package TEST80006 --target android --android-apk app.apk`, with
   the path of the APK you installed in place of `app.apk`.
2. Copy the ISO and `exports/android/TEST80006/TEST80006.nkandroid` from Nakagawa's data folder to Downloads on the
   device. In the app, select **Choose a disc image**, pick the ISO and choose **Add to library**.
3. On the game's page, select **Choose exported file**, pick the `.nkandroid` file, confirm with **Add** and choose
   **Import and play**.
4. You should see a lit, checkered cube that turns on a dark background. The stick turns it, **Cross** plays a tone
   and **Start** ends the demo.

We haven't tried these steps on a real device yet.

## What runs where

- **The launcher** is the player (`src/player/`), built as `libmain.so` and started by
  `LauncherActivity` through SDL's Android Java layer.
- **A title** runs in its own Android process, `:title`, as `TitleActivity`. The desktop player
  starts one child process per title; an Android app may not execute programs from its own files
  (API 29 and later; a tool the app ships in its native library folder is the one exception, see
  [native tests on a device](#native-tests-on-a-device)) and cannot fork itself safely, so the launcher asks Android to start that
  activity instead, with the same arguments and environment a desktop child gets
  (`nk_platform_spawn_process`, Android section of `src/core/nk_platform_posix.c`). The activity
  loads the title's runtime library, `libnk_title_<id>.so`, runs the runtime's `main()`, and its
  process ends when the run ends, as a desktop child's does. The guest sees no difference. A stop
  that comes before Android has started that process leaves a `title-launch-<pid>-<serial>.stop`
  file in the app's cache folder; the activity records its process ID, finds the file and ends
  before it loads the library (#5952). A stop of a title that runs leaves the same file before it
  kills the process: when Android starts the killed activity again, with the same launch, that
  process ends itself the same way and does not play.
- **The shared Memory Stick** has the [lock it has on a desktop](SETUP.md#your-saves-the-shared-memory-stick). The
  title asks the launcher for the locked descriptor over Binder before it loads any game code, and holds the stick
  until its process ends, even if Android ends the launcher's first (#3919). A title that gets no lock logs
  `STICK_HANDOFF_FAILED` and ends itself, and so does one that Android starts again without the launcher.
- **A title's window** always requests fullscreen on Android. Settings omits Game fullscreen
  (`sdl3vk_wants_fullscreen` in `src/rt/gpu_sdl3vk/sdl3vk.c`). SDL turns it into sticky
  immersive mode: the status bar and the navigation bar or gesture line are hidden (a swipe from
  an edge shows them for a moment, over the game), and the window covers the whole display, the
  bars' places and a display cutout included (SDL asks Android for every edge of the cutout as
  it applies the fullscreen style). In portrait (#5862), the picture starts below any top cutout.
  The pad sits at the bottom of the safe area, below the picture. The pause menu uses the whole
  window and keeps the frozen picture at the top. In landscape, Settings > Scaling fits the
  picture as on a desktop. On a 1920x1080 screen, Sharp and
  Bilinear draw 1905x1080, leaving 7 pixels at each side because the PSP's 480x272 picture is
  slightly narrower than 16:9, and Integer draws 1440x816. A cutout's strip stays clear of it
  (#4038): `NakagawaHost.Surface` keeps the cutout's safe insets, and the presenter fits the
  picture to the area beside them and centres it on the screen, moved only as far as it must be,
  so an 80-pixel cutout at the left of that screen gives Sharp 1840x1042 at x = 80. A display
  with no cutout draws as before. The gesture strips, which stay set while the bars are hidden,
  limit the touch pad only, not the picture.
- **The launcher** uses the same immersive mode in Compact landscape. Swipe from an edge to show
  the bars. The launcher keeps the camera cutout clear and shows its own clock and battery.
  Portrait keeps the system bars. Only Roomy landscape offers Launcher fullscreen.
- **A title's runtime library** is the package's generated C compiled with the runtime for the
  device's ABI (`nk_add_title_runtime` in `CMakeLists.txt`). Packages are built on a PC by the
  ordinary route; the default APK contains no C compiler, Make or CPython. An APK built with
  `-Pnk.toolchain` bundles all three for arm64-v8a and builds the package on the device itself,
  as an Experimental feature ([Building on the device](#building-on-the-device-experimental),
  [#4900](https://github.com/Jstar269/nakagawa-recomp/issues/4900)).
- **A title built by the package route** is the same library, linked by Make with
  `NK_TARGET=android` ([below](#a-title-library-from-the-package-route)). `TitleActivity` loads a
  library the APK ships by its name, or a built one by its absolute path in the app's files
  folder (`TitleLibrary.java`); it refuses any other library, and its process ends with exit
  status 126. A title that does not start ends with exit status 127, so the player never waits for a
  run that did not begin: SDL cannot load its library, the library has no `nk_android_title_main`,
  its process ID could not be recorded, without which the player could not stop it, or it did not get
  the shared Memory Stick's lock. It writes which one beside the 127 (`TitleLibrary.StartFailure`).
  However long either takes, the card is "Game couldn't start", and its details name the code and
  the reason (`player_early_exit_details`).

### The first picture

The window shows the N on the launcher's usual dark ground in either Android colour mode.
Android 12 and later keep the system splash until SDL presents the first picture. A toolchain panel,
a question or an error takes its place immediately. The library loads after the first picture.
`ANDROID_START_MS` in logcat gives elapsed milliseconds from process start to Java ready, native
main, window creation, first presentation and library loaded. The line appears once both the picture
and the library are ready.

Check both starts with a screen recording, one frame at a time.

- Turn a handheld the other way, lay it flat and start from Home, with and without a task in Recents.
  The N used to turn as SDL took over. It should now face the same way as Home from the first frame.
  The launcher inherits the window behind it until Java sets the handheld direction. On a phone it
  releases that direction. Try upright and sideways, then turn the phone and check that it still rotates.
- In a light system theme, start a demo in each landscape direction and on a phone. Between the launcher
  and the game the system colour used to show. Look for black throughout, with no flash of the status
  or navigation bar. Check both a cold start and a second launch.

The library keeps the name of a picked disc with its internal path. The launcher shows the name
on the disc and game pages and when asking about removal. Older entries without a name say
"Your disc" where a file is needed. Picking the disc again supplies its name.

## Online play (Experimental)

The app declares `android.permission.INTERNET`, so the game in `:title` can connect to the relay you choose and the
opt-in update check can reach GitHub. The other permissions, `android.permission.REQUEST_INSTALL_PACKAGES` for the
update's Install among them, are [below](#permissions-5103).

[Online play](ONLINE_FEATURES.md#online-play) is off by default. Android grants the permission to the whole app
at install time. The player still asks you to approve each server. The relay uses unencrypted TCP through
native sockets, so it needs no exception to Android's [cleartext policy](https://developer.android.com/reference/android/security/NetworkSecurityPolicy).
The manifest keeps `usesCleartextTraffic="false"` for components that enforce it.

**Manual check on a device** ([#4957](https://github.com/Jstar269/Nakagawa-Recomp/issues/4957)).
This uses a public relay. Both players must agree to send the [data listed on the card](ONLINE_FEATURES.md#online-play)
over an unencrypted connection.

1. Start a fresh [Android log capture](#what-to-report). On the Android device and a second installation
   with a different console ID, leave **Local play** off. Open **Settings > Online and developer > Online play**.
   Check that the card names `socom.cc` on both, then choose **TURN ON**.
   Android needs only the install-time `INTERNET` permission for this public server.
2. Start the same version of an ad hoc game on both, with cheats and 60 FPS game logic off. Create a room
   in the game on one and join it on the other. Check that both screens show the other player and that
   each player's actions appear on the other screen during play.
3. Look under `nakagawa-title` for `HLE: online ad hoc stack active`. This shows the game entered the
   network code. Note any login failure, timeout or lobby disconnect. Quit and turn **Online play** off on both.
4. Record the model, Android version, launcher and package commits, game, server and observations in #4957.
   Mark **PASS** only with the log line and play in both directions, **BLOCKED** if the peer, relay or
   log is unavailable, or **FAIL** with the first failed step. Keep raw logs, names and console IDs private.

## Prerequisites

Command-line tools from the Android SDK are enough; Android Studio is not needed. The versions
below are the ones this was built and tested with.

- Android SDK with platform `android-37.2`, build-tools 37.0.0, platform-tools, CMake 4.4.5 and
  NDK 30.0.16248370 (`android sdk install` from cmdline-tools 23, or the SDK manager).
- Gradle 9.9.4 (`android/gradle/wrapper/gradle-wrapper.properties` pins it; run
  `gradle -p android wrapper` once to create a local `gradlew`, which stays untracked).
  The root build script pins Android Gradle plugin 9.5.3 and its built-in Kotlin support to
  Kotlin Gradle plugin 2.5.0. The dependency constraints cover AGP's transitive tools
  from #3683 on the buildscript and Android lint classpaths.
- A JDK from 17 to 27, the versions
  [Gradle 9.9.4 runs on](https://docs.gradle.org/9.9.4/userguide/compatibility.html) (Android
  Studio's bundled JBR works). CI runs Gradle on Eclipse Temurin 27.0.1.1+4. The app uses Java 17
  source and target compatibility.
- Git, for the pinned SDL3 3.4.22 and SDL3_ttf 3.2.2 sources the build fetches into
  `build/android-deps` (the commits hosted CI builds for Linux; `android/app/deps.cmake`), or
  checks there when they are declared ([Dependency sources](#dependency-sources)).
- GNU Make and Python, which generate the project's replacement PSP fonts the APK carries
  ([Storage](#storage)): the ones the desktop build uses ([`SETUP.md`](SETUP.md)).
- For the showcase demos: PSPDEV, or prebuilt demo PRXs, as for the desktop showcase
  ([`SHOWCASE.md`](SHOWCASE.md)).

Point Gradle at the SDK with `ANDROID_HOME`, or with an `android/local.properties` file
(`sdk.dir=...`), which is ignored and never committed.

## Build

The Gradle project is `android/settings.gradle.kts` and `android/build.gradle.kts`, with the app module in
`android/app/build.gradle.kts`. Its native build, `android/app/CMakeLists.txt`, builds the launcher from the
repository's top-level CMake project and links each bundled title with `nk_add_title_runtime()`. A debug build
merges `android/app/src/debug/AndroidManifest.xml`, which lets `adb shell am start` open `TitleActivity` for
device tests; a release build keeps that activity private. Only a caller that holds `android.permission.DUMP`
may start it that way: adb's shell holds it, an ordinary app does not. It still takes only what the launcher
sends ([Run in the emulator](#run-in-the-emulator)).

By default the APK's version is the player's: Gradle reads `NK_PLAYER_VERSION` from `src/player/ui/player_ui_nk.h`, the
number the About page shows, as `versionName`, which Settings > Apps shows. Android compares `versionCode` and
refuses an update with a lower one, so the code follows the version's order: `(MAJOR*100 + MINOR)*100 + PATCH`,
times 1000, plus 0 for `X.Y.Z-dev`, N for `X.Y.Z-rc.N` and 999 for the release, so `0.0.4` is 4999, `0.1.0-dev`
100000 and `0.1.0` 100999. The scheme takes MAJOR up to 209, MINOR and PATCH up to 99 and `rc.N` up to 998,
which keeps every code under Google Play's limit of 2,100,000,000 and no two versions on one code. A version of
any other form, or past those limits, stops the build with the version it read. So does a header that defines it
other than once, as one string literal with at most a comment after it: C joins `"0.1.0" "-dev"` into
`0.1.0-dev`, so that form is refused, not read as `0.1.0`. A release freeze changes only the header.

1. Build the launcher-only APK once, for the SDL3 library the demo packages link against, and
   take that library out of it:

   ```bash
   gradle -p android assembleDebug -Pnk.abis=arm64-v8a
   python -c "import zipfile; zipfile.ZipFile('android/app/build/outputs/apk/debug/app-debug.apk').extract('lib/arm64-v8a/libSDL3.so', '<scratch>/sdl3')"
   ```

2. Build the showcase packages for Android on the PC, outside the repository. This is the
   [package route for Android](#a-title-library-from-the-package-route): each demo's package
   holds its own `lib<game>.so`.

   ```bash
   NK_SHOWCASE_BUILD_ROOT=<scratch>/showcase-build \
   NK_SHOWCASE_DEMO_ROOT=<scratch>/showcase-demo \
   CC=<ndk>/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android29-clang \
   ANDROID_SDL3_INCLUDE=build/android-deps/SDL/include \
   ANDROID_SDL3_LIBDIR=<scratch>/sdl3/lib/arm64-v8a \
   python tests/fixtures/showcase/showcase.py build --target android
   ```

   On Linux the NDK's folder is `linux-x86_64`. `build/android-deps` is where step 1 fetched
   SDL3.

3. Build the APK with the demos bundled:

   ```bash
   gradle -p android assembleDebug -Pnk.abis=arm64-v8a -Pnk.demos=<scratch>/showcase-demo \
     "-Pnk.titles=showcase-scene-v1=<scratch>/showcase-demo/packages/TEST00007;showcase-breakout-v1=<scratch>/showcase-demo/packages/TEST00008"
   ```

   The APK is `android/app/build/outputs/apk/debug/app-debug.apk`. Without `nk.demos` and
   `nk.titles` it carries the launcher alone.

**An APK built with `nk.demos` is still a local development build: do not share or publish it.**
`showcase.py build` installs each package trimmed to the files its rewritten completion manifest lists
(the planner's dependency, object and map files are dropped; the launcher's check needs none of them),
and `showcase.py audit` finds no file in the demos folder that names the build folder or your home
folder, so the demo packages no longer carry your user name. The APK as a whole has not been audited
for build paths (Gradle's outputs and the `nk.titles` libraries are not), and no emulator or device
has run the trimmed packages, so install it only on your own device. The launcher-only APK (hosted
CI's artifact) carries none of this.

`nk.demos` bundles each package's `completion-manifest.json` and exactly the files it lists, each
demo's disc image and the demos' notices, as `demos/`; Gradle refuses a package missing a listed
file. The app unpacks it into its files folder on the first start
after an install or update ([Storage](#storage)), which is where the launcher's showcase discovery
looks on every host, so the launcher checks each package exactly as the desktop player does and
leaves out, with the reason in its log, a demo whose package is incomplete or whose library does
not match its record. Play starts the package's own `lib<game>.so` through `TitleActivity`. The
packages are arm64-v8a builds: Gradle refuses `nk.demos` with any other `nk.abis`, and a package
that is not an arm64 Android library. A second ABI would need a second set of packages, built
with that ABI's Clang, and a way to choose between them on the device; neither exists.

`nk.titles` is optional. It compiles each package's generated C into `libnk_title_<id>.so` in the
APK's native library folder and bundles its image as `titles/<id>/<id>_image.bin`, for the debug
route [below](#run-in-the-emulator); the launcher does not use it. Each `<id>` is the title id the
package records (`package.json` `title.id`, the catalogue's), and Gradle refuses a package that
records another. The generated C compiles at the level a PC package uses (`PACKAGE_RECOMP_OPT` in
`tools/nk_core/package_cache.py`), with the units the package's `<game>_recomp_opt.mk` lowers, so a
package folder without that file stops the configure; rebuild it with the current tools.

Hosted CI's Android launcher build job builds that launcher-only APK for arm64-v8a from a
clean checkout, with the versions listed under [Prerequisites](#prerequisites), on every change
that runs the native gates ([`CI.md`](CI.md#android-launcher-build)). It builds and packages;
it does not run the APK. It keeps the APK for 14 days as the artifact
`nakagawa-android-arm64-debug`, for [testing on a device](#test-on-a-device). The same job then
builds the showcase packages of step 2 against that APK's `libSDL3.so`, with PSPDEV for the PRXs,
and checks each `lib<game>.so`'s ELF header, load and dynamic segments, dependencies and
symbols against what an API 29 device provides; it does not load the library
([#3444](https://github.com/Jstar269/nakagawa-recomp/issues/3444)). The check runs locally
against a demos folder from step 2. Set `SCRATCH` to the folder that holds it and `NDK` to the
pinned NDK's folder:

```bash
SCRATCH="$HOME/nk-android-scratch"
NDK="$ANDROID_HOME/ndk/30.0.16248370"
NK_ANDROID_SHOWCASE_DEMO_ROOT="$SCRATCH/showcase-demo" \
ANDROID_SDL3_LIBDIR="$SCRATCH/sdl3/lib/arm64-v8a" \
NK_ANDROID_NDK_STUB_DIR="$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/29" \
python -m unittest -v tools.test_android_build.AndroidShowcaseBuildTests
```

Without the three variables it reports `NOT_RUN` as a skip.

### The nightly APK

Add `-Pnk.nightly.versionName=nightly-20261230-a9fd43e` to the build below to make **Nakagawa Nightly**.
Use the exact build name in the [nightly notes](PREVIEW_RELEASE.md#nightly-dev-builds). The tag stays `nightly`.
The UTC date gives the version code (here `20261230`). The next day always sorts higher. A second build
on the same day has the same code. Only the [nightly signer](RELEASE_SIGNING.md#the-key-for-nightly-android-apps)
signs the published app.

In the commands below, the nightly package is `io.github.jstar269.nakagawa.nightly`.
Its inbox is `Android/data/io.github.jstar269.nakagawa.nightly/files/package-import`.
For the smoke tests of a debug build with this ID, set `NK_ANDROID_NIGHTLY=1`.
Class names stay the same, as in `io.github.jstar269.nakagawa.nightly/io.github.jstar269.nakagawa.LauncherActivity`.

### The release APK

A release that ships Android carries the launcher-only APK for arm64-v8a
([#4004](https://github.com/Jstar269/Nakagawa-Recomp/issues/4004)); v0.1.0 is the first release to carry one.
Build it from a clean checkout of the release's commit, without `nk.demos`, `nk.titles` or `nk.toolchain`:

```bash
gradle -p android assembleRelease -Pnk.abis=arm64-v8a
```

The APK is `android/app/build/outputs/apk/release/app-release-unsigned.apk`. It is not signed, and
Android installs no unsigned APK: it is the file the owner signs offline, by
[`RELEASE_SIGNING.md`](RELEASE_SIGNING.md#android-apk), and the one two builds of a commit are
compared by. Its version is the player's, as above. Unlike a debug build it keeps `TitleActivity`
private and is not debuggable.

Some newer phones use 16 KB memory pages, and on them a library whose loadable segments are aligned
to only 4 KB may fail to load, which can keep the app from starting
([#4544](https://github.com/Jstar269/Nakagawa-Recomp/issues/4544)). Android's
[16 KB compatibility mode](https://developer.android.com/guide/practices/page-sizes#16-kb-backcompat-mode)
lets some such apps run, but the release APK is held to 16 KB all the same. Check the APK before
it is signed or published:

```bash
NK_ANDROID_APK=android/app/build/outputs/apk/release/app-release-unsigned.apk \
NK_ANDROID_ALIGNMENT_REQUIRED=1 \
python -m unittest -v tools.test_android_build.AndroidApkPageAlignmentTests
```

It reads every `lib/arm64-v8a/*.so` in the APK and fails on any `LOAD` segment aligned to less
than 0x4000 (the Align column of `llvm-readelf -lW`), and runs `zipalign -c -P 16 -v 4` on the APK
from the build-tools under `ANDROID_HOME`. It prints how many libraries and `LOAD` segments it
checked and zipalign's verdict. The APK compresses its libraries (`useLegacyPackaging`), so the zip
check guards a later switch to libraries loaded from the APK itself. Without
`NK_ANDROID_ALIGNMENT_REQUIRED=1` a missing APK or `zipalign` is only a `NOT_RUN` skip and the
command still exits 0, so the release check always sets it; with it, a missing APK or tool, or an
APK with no arm64 library, fails.

`AndroidJniLibsPageAlignmentTests` checks a staged `jniLibs/arm64-v8a` folder before a build, such
as the toolchain's under `nk.toolchain`, named by `NK_ANDROID_JNILIBS`. The release APK above is
built without `nk.toolchain`, so that folder is not part of the release check; requiring the whole
module (`NK_ANDROID_ALIGNMENT_REQUIRED=1` on `tools.test_android_build`) also requires the folder
and the LLVM tools of the link test.

Gradle signs the release APK itself only when the builder names all four settings below, from
outside the repository; the APK is then `app-release.apk`. This is for the owner's own signing
machine: no keystore, password or alias is in the repository, its `gradle.properties` or CI.

| Setting | Gradle property (`-P`, or `~/.gradle/gradle.properties`) | Environment variable |
| --- | --- | --- |
| The keystore, by its absolute path, outside the checkout | `nk.signing.storeFile` | `NK_ANDROID_SIGNING_STORE_FILE` |
| The key's alias | `nk.signing.keyAlias` | `NK_ANDROID_SIGNING_KEY_ALIAS` |
| The keystore's password | none | `NK_ANDROID_SIGNING_STORE_PASSWORD` |
| The key's password | none | `NK_ANDROID_SIGNING_KEY_PASSWORD` |

The passwords are read only from the environment, so that neither is on a command line, in a shell
history or in a properties file; a password given as a Gradle property stops the build. So do some
of the four settings without the others, a relative path, a keystore inside the checkout or one
that is not a file, and any signing setting together with `nk.demos` or `nk.titles`, whose APKs are
local builds. Each refusal names the settings and never prints a value. With none of the four set,
every build is as before: debug builds keep their throwaway debug key, and the release APK is
unsigned.

Hosted CI builds no release APK and holds no signing setting
(`tools.test_android_build.AndroidReleaseSigningTests` checks both the Gradle side and the
workflows). Whether CI also builds the unsigned release APK as an artifact is the owner's
decision ([#4004](https://github.com/Jstar269/Nakagawa-Recomp/issues/4004)).

### Dependency verification

`android/gradle/verification-metadata.xml` holds the SHA-256 of every plugin and library the
build resolves, with their POM and module files. Gradle finds it on its own and checks every
dependency against it on every build, from its cache or from a repository, and stops on an
artifact whose sum is missing or differs. Hosted CI builds with `--dependency-verification strict`
and keeps Gradle's dependency store between runs only because of this check
([`CI.md`](CI.md#android-launcher-build)).

The Android Gradle plugin resolves its `aapt2` for the host it runs on. The file lists the Linux
`aapt2` (hosted CI's) and the Windows one. On any other host, such as macOS, the build stops at
`aapt2` until the command below, run there, adds that host's entry.

A change to the Android dependencies (the Android Gradle plugin, a library, the Gradle version)
regenerates the file in the same pull request. Move the old file away, so that entries the build
no longer uses go with it, then on Linux and on Windows run the command below, each time from an
empty Gradle user home (`GRADLE_USER_HOME` set to a new folder) in one uninterrupted run. A Gradle
cache that already holds the build's parent POMs and BOMs leaves them out of the file, and a clean
build then stops on them.

```bash
gradle -p android --write-verification-metadata sha256 assembleDebug -Pnk.abis=arm64-v8a
```

Generation adds to an existing file, so the second host adds only what it alone resolves. Review
the diff: every changed entry should belong to a dependency the change moved. Never commit a
`lenient` or `off` verification mode, or a `trusted-artifacts` rule.

### Dependency sources

The app's native libraries build two upstream projects from source, at fixed commits
(`android/app/deps.cmake`). `libSDL3.so` is SDL3; `libSDL3_ttf.so` is SDL3_ttf with four
libraries it vendors as Git submodules, all compiled in (`SDLTTF_VENDORED`, with HarfBuzz and
plutosvg on). The APK carries the licence texts of SDL3_ttf and the four, and of the yuv2rgb code
inside `libSDL3.so` (`assets/licenses/`); SDL3's own zlib licence asks for no notice in a binary.
The texts of the components inside `libmain.so`, such as libchdr, Zstandard, miniz, rcheevos and
FFmpeg's ATRAC decoder, are in `assets/licenses/THIRD_PARTY_NOTICES/`, which the build generates with
`tools/package_notices.py`, as the Windows packages do.

| Source | Folder under `nk.depsDir` | Repository | Commit | Version | Licence |
| --- | --- | --- | --- | --- | --- |
| SDL3 | `SDL` | `https://github.com/libsdl-org/SDL.git` | `4efb4a0d95e8187a77f2574d197e6843e483c5bf` | 3.4.22, tag `release-3.4.22` | zlib |
| SDL3_ttf | `SDL_ttf` | `https://github.com/libsdl-org/SDL_ttf.git` | `a1ce3670aec736ecbf0936c43f2f0cc53aa61e5b` | 3.2.2, tag `release-3.2.2` | zlib |
| FreeType | `SDL_ttf/external/freetype` | `https://github.com/libsdl-org/freetype.git` | `9973564cfa63763a3e4ac67c09147899539b1e07` | 2.13.2, branch `VER-2-13-2-SDL` | FreeType License (FTL), chosen of its FTL or GPL-2.0 dual licence |
| HarfBuzz | `SDL_ttf/external/harfbuzz` | `https://github.com/libsdl-org/harfbuzz.git` | `564bf9818a18709776856533829c0c04950773d6` | 8.5.0, on branch `8.5.0-SDL` | MIT ("Old MIT") |
| plutosvg | `SDL_ttf/external/plutosvg` | `https://github.com/libsdl-org/plutosvg.git` | `2983eb6919feea272d793bc386384e3f5b97b03c` | 0.0.6, branch `v0.0.6-SDL` | MIT |
| plutovg | `SDL_ttf/external/plutovg` | `https://github.com/libsdl-org/plutovg.git` | `3e6f922f453da1c9e7d1d7f66cac1d9724a18b47` | 0.0.12, tag `v0.0.12` | MIT |

SDL3 and SDL3_ttf are their release tags, the commits hosted CI builds for Linux. The four
submodule commits are the ones SDL3_ttf's tag records; the libsdl-org forks carry them on the
branches named (the HarfBuzz commit is not that branch's tip), and only plutovg's is also a tag.
The nested submodules of FreeType (`subprojects/dlg`) and plutosvg (`plutovg`) are not used.

By default (`nk.depsFetch` unset or `true`) Gradle fetches the sources with Git into `nk.depsDir`
before the build and reuses them after: no network once the fetch has completed. A fetch checks
SDL3_ttf's submodules against the commits above, so the table and the build cannot drift apart.

**A build from declared sources** fetches nothing. Put the six checkouts in a folder of your
choice beforehand, by any route (a distribution's source libraries, a mirror, an archive of these
clones), each a Git checkout at its commit, then name that folder and turn the fetch off:

```bash
deps=<folder>
git clone https://github.com/libsdl-org/SDL.git "$deps/SDL"
git -C "$deps/SDL" checkout --detach 4efb4a0d95e8187a77f2574d197e6843e483c5bf
git clone https://github.com/libsdl-org/SDL_ttf.git "$deps/SDL_ttf"
git -C "$deps/SDL_ttf" checkout --detach a1ce3670aec736ecbf0936c43f2f0cc53aa61e5b
git -C "$deps/SDL_ttf" submodule update --init
gradle -p android assembleRelease -Pnk.abis=arm64-v8a "-Pnk.depsDir=$deps" -Pnk.depsFetch=false
```

Each submodule folder may also be a separate clone of its repository at its commit, placed at
that path. With `nk.depsFetch=false` Gradle and CMake only read: they run `git rev-parse` in each
of the six folders and stop at the first that is missing, is not a Git checkout of its own, or is
at another commit, naming the folder and both commits. They never fetch, delete or write anything
there, not even the lock and stamp files of a fetch. A folder without Git history (a plain copy)
is refused, because its commit cannot be checked. Any other value of `nk.depsFetch` stops the
build.

### Android Studio's native model

Android Studio opens `android/` as the project, and its Gradle sync configures
`android/app/CMakeLists.txt` with the properties it is given, usually none. `NK_ANDROID_TITLES` is
then empty, so no `nk_title_<id>` target exists. `android/app/src/main/cpp/nk_android_title.c` is
compiled only for those targets (the loop over `NK_ANDROID_TITLES`) and by the Makefile for
`NK_TARGET=android`, so after such a sync the IDE has no compile command for it. It then reports
the file's headers, the C library's included, as not found, and the `getenv` call as an integer
converted to a pointer, because `getenv` has no declaration without `<stdlib.h>`. These are not
build errors.

The launcher's native code (`libmain.so`, the `nakagawa_player` target) is compiled from the
repository's `src/` folder, outside `android/`. Android Studio reports
`LauncherActivity.nativeImportEnvironment` as a JNI function it cannot resolve, saying it found
no C or C++ source files in the project. The function is
`Java_io_github_jstar269_nakagawa_LauncherActivity_nativeImportEnvironment` in
`src/core/nk_platform_posix.c`, which `libmain.so` links through `nakagawa_core` and exports.

### Check that the release APK is reproducible

Two builds of one commit give the same unsigned release APK, byte for byte
([#4004](https://github.com/Jstar269/Nakagawa-Recomp/issues/4004),
[#4005](https://github.com/Jstar269/Nakagawa-Recomp/issues/4005)): the check a distribution that
rebuilds the app, such as F-Droid, makes before it ships the owner-signed APK. Check it from two
fresh clones of the commit at two different paths, each fetching its own SDL3 sources:

```bash
git clone https://github.com/Jstar269/Nakagawa-Recomp.git first
git clone https://github.com/Jstar269/Nakagawa-Recomp.git second/nakagawa-recomp
git -C first checkout --detach <commit>
git -C second/nakagawa-recomp checkout --detach <commit>
gradle -p first/android assembleRelease -Pnk.abis=arm64-v8a
gradle -p second/nakagawa-recomp/android assembleRelease -Pnk.abis=arm64-v8a
python first/tools/package_repro_check.py \
  first/android/app/build/outputs/apk/release/app-release-unsigned.apk \
  second/nakagawa-recomp/android/app/build/outputs/apk/release/app-release-unsigned.apk
```

An APK is a ZIP, so `tools/package_repro_check.py` ([`PREVIEW_RELEASE.md`](PREVIEW_RELEASE.md#check-that-the-package-is-reproducible))
compares it: identical files print `IDENTICAL` and the SHA-256 and exit 0; otherwise it names each
entry that differs and how (content, order, time, flags, compression). For a native library that
differs, compare the two `lib/arm64-v8a/*.so` with the NDK's `llvm-readelf` and `llvm-objdump`.

What keeps the two builds equal:

- The Android Gradle plugin writes the APK's entries in a fixed order with fixed times.
- The native build maps the checkout, the SDL3 sources, its own build folder and the NDK to fixed
  names (`-ffile-prefix-map` in `android/app/CMakeLists.txt`), so no path of the build machine is in
  a library. A scan of the launcher-only release APK found no build folder, user folder or scratch
  path in any entry.
- The About page's build date is the commit's time, or `SOURCE_DATE_EPOCH` when it is set
  (`NK_PLAYER_BUILD_EPOCH` in `CMakeLists.txt`). A build outside a Git checkout with no
  `SOURCE_DATE_EPOCH` has no build date, and its `libmain.so` differs from a checkout's.

On Debian 13, two clean clones of v0.1.0 (`0034d3ef5af5c8a0e4ab32487b6939005c21a34c`) built the
unsigned arm64-v8a APK one after the other with separate Gradle user homes and `--no-build-cache`.
Both used OpenJDK 21.0.13, Gradle 9.9.4, Android Gradle plugin 9.5.3, Kotlin 2.5.0, Android command-line
tools 23.0, platform `android-37.2` revision 2, build-tools 37.0.0, platform-tools 37.0.3, NDK
30.0.16248370, CMake 4.1.2, Git 2.56.1, GNU Make 4.4.1 and Python 3.12.14.
`package_repro_check.py` reported `IDENTICAL` and `sha256sum` confirmed both hashes.

| Clone relative to `/tmp` | Unsigned APK SHA-256 |
| --- | --- |
| `a/nakagawa` | `ba4ccfac40d8262197ea25159a0710cb9c38a07ca053bf2468830cfc03b0427d` |
| `longer-name/b/nakagawa` | `ba4ccfac40d8262197ea25159a0710cb9c38a07ca053bf2468830cfc03b0427d` |

An earlier Windows 11 check with Android Studio's JDK and a shared Gradle cache also produced two
identical APKs. Builds across machines or JDKs and builds with `nk.demos`, `nk.titles` or
`nk.toolchain` remain untested. Compare unsigned APKs because signing changes the file.

### A title library from the package route

The Makefile builds a title for Android when `NK_TARGET=android`. The compile goal then links
`<BUILD_DIR>/lib<GAME_NAME>.so`, a shared library holding `nk_android_title.c`, with every object
built `-fPIC`, the exit wrappers that `nk_android_title.c` provides, and the libraries `-lSDL3
-lvulkan -lm -llog -landroid`. `CC` is an Android Clang. `ANDROID_SDL3_INCLUDE` names the folder
that holds `SDL3/SDL.h`, and `ANDROID_SDL3_LIBDIR` the folder that holds the APK's `libSDL3.so`.
The pause menu and message dialogs draw their text with SDL3_ttf and the project UI fonts, which the
APK carries (`libSDL3_ttf.so`, `assets/fonts/ui`). The title loads that library by name, so Make only
needs its headers: it takes them from `<deps>/SDL_ttf/include` beside `ANDROID_SDL3_INCLUDE`'s
`<deps>/SDL/include`, or from `ANDROID_SDL3_TTF_INCLUDE`. A title built without them runs with no
in-game text and says so in its log.
The conditionals about the built program (platform source, libraries, H.264 backend) follow
`NK_TARGET`; the ones about the host's own shell follow the host. From a PC with the NDK:

```bash
mingw32-make all NK_TARGET=android \
  CC=<ndk>/toolchains/llvm/prebuilt/windows-x86_64/bin/aarch64-linux-android29-clang \
  ANDROID_SDL3_INCLUDE=<deps>/SDL/include ANDROID_SDL3_LIBDIR=<folder with libSDL3.so> \
  GAME_NAME=... GAME_ELF=... BUILD_DIR=...
```

The package route passes the same choice through: `python tools/nk_cli.py build-package <disc
id> --target android` (the default when nk_cli itself runs on Android). The package then records
`lib<id>.so` as its executable.

### Import a PC package for a disc in the library

Build the arm64 package on your PC using your own disc. Match the play mode and Ace parts on both devices.
The standard build writes an export folder, `exports/android/<disc-id>/` in the PC's Nakagawa data
folder. Copy `<DISC_ID>.nkandroid` to the device, over USB for example, and choose it on the game's page
([the exported file](#the-exported-file)). For development, `adb push` can put the two folders inside the export into
the app's external `files/package-import/` folder instead, with their names intact ([example](#build-the-package-on-the-pc-experimental)).
The page of a game with no package shows that folder's path only while **Developer mode** is on (**Settings > Online
and developer options**); the import works either way.
A copy over USB (MTP) cannot: Android gives such folders to another user, and the app may not read them. When they are
in the way of an exported file, the app renames them to `<name>-unusable-<tag>` in the same place; delete those from
the PC. Do not copy the PC's own
`packages/<disc-id>/` folder: that package is built for the PC, not for the app.

- `packages/<disc-id>/`, including the completion manifest and the modules it lists.
- `title-input-identities/<disc-id>/`, including `title-input-identity.json`.

For a disc without a built-in title file, a new package includes `title-manifest.json` inside
`packages/<disc-id>/`. Copy the whole package, including that file: shared package validation
checks it against the build's manifest digest and disc identity before using its executable
layout and data roots. The app's original experimental profile does not need to be replaced by
hand. Rebuild older exports on the PC to include this file. This route remains Experimental;
the host import and launch-preparation tests do not establish compatibility on a device.

#### The exported file

The build also writes `<package name>.nkandroid` into the export folder, beside the two folders: one
uncompressed archive of exactly their files, the same bytes every time for the same package (no dates, nothing
from the PC). On the game's page the app's **Choose exported file** reads it through Android's own file picker
(`ACTION_OPEN_DOCUMENT`: no storage permission and no network) and asks **Add this game build?**. Only after **Add**
does it copy the file to private storage, check the copy and unpack it into
`files/package-import/`. Import then runs unchanged on what was unpacked. A disc image picked here (ISO, CSO, ZSO or CHD, told by its content) is refused with a line that
says it is the disc and that the file comes from **Build for Android** on a computer; nothing is added. If the PC
cannot write the file (a link or an odd file name in the package), the build says `ANDROID_FILE_SKIPPED` and the two
folders are still the export. A title manifest allows a guest module name of up to 128 characters, but the exported
file at most 64. An Android export stops before the build and names the module with `ANDROID_MODULE_NAME_TOO_LONG`.
This route is Experimental, like the rest of the Android build route; the picker round
trip on a device is unverified until a device result is recorded here.

The file is read as untrusted input. All integers are little-endian.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 8 | magic `NKANDPK` and one zero byte |
| 8 | 4 | version, 1 |
| 12 | 4 | entry count, 1 to 16384 |
| 16 | 16 | the disc ID (9 letters and digits), then zero bytes |
| 32 | 8 | table size in bytes |
| 40 | 8 | size of the whole file, at most 2 GiB |
| 48 | 32 | SHA-256 of the table |
| 80 | table size | per entry: 2-byte name length (1 to 200), the name, 8-byte size, 32-byte SHA-256 of its bytes |
| after the table | sum of the sizes | each entry's bytes, back to back, in table order |

Names are `packages/<DISC_ID>/<path>` or `title-input-identities/<DISC_ID>/<path>` for the file's own disc ID,
sorted in ascending byte order with no duplicates. A path has 1 to 8 parts of 1 to 64 characters from
`A-Z a-z 0-9 . _ + = -`, none starting with a dot: no `..`, no absolute path, no backslash. Only regular files
are stored (no folders, no links). `packages/<DISC_ID>/completion-manifest.json` and
`title-input-identities/<DISC_ID>/title-input-identity.json` must be there. The app checks every length against
the real file size with overflow-safe arithmetic before it reserves memory or writes, unpacks into a private
`.unpack` folder inside the inbox while checking each entry's SHA-256, asks the inbox's own reader whether both
records are there, and only then moves the two folders into place (a folder already there for that disc is
replaced, and put back if anything fails). A file that fails any check adds nothing and leaves nothing behind.
If the app is killed while it unpacks, or while it removes such a copy, the next start removes what it left.

A copy the app unpacked this way is its own: `unpacked-packages/<DISC_ID>.json` in the inbox holds the SHA-256 of
its completion record. When **Import and play** or **Replace and play** has checked that build and put it in place,
the app removes the game's two folders from the inbox, so the game is not stored twice
([#4577](https://github.com/Jstar269/nakagawa-recomp/issues/4577)). It removes nothing when the record is missing or
names another build, as for folders copied there by `adb` or a file manager, or when a folder holds a link or
anything that is not on the package's own list, or a file in it changed during the import; the whole copy then stays. If a file is added while the folders
are being removed and they cannot be put back, the copy moves to `kept/` in the inbox, which the app never clears,
and the log names the folder.

#### Build the package on the PC (Experimental)

A disc already in the PC player's library builds for the app with:

```bash
python tools/nk_cli.py build-package <disc-id> --target android --android-apk <Nakagawa APK>
```

The standard package goes to `exports/android/<disc-id>/` in the PC's Nakagawa data folder, which holds
the two folders above and the exported file. The PC's own
package for the disc (`packages/<disc-id>/`) and its record (`title-input-identities/<disc-id>/`)
are left as they are, also when the export is of another image with the same disc ID, and a build for the PC later keeps
the export's cache entry, so building again for either is not a full rebuild.

The PC player runs the same build from a game's page: **Build for Android (Experimental)** opens
a dialog where **Choose APK** picks the APK and **Build** starts it. The build runs in the
dialog, never in the PC build's card or the PC package's status, and logs to
`logs/build_<disc-id>_android.log`. When it is written, a card gives the export's folder, how to
copy it to the device and **Open folder**. A missing or unusable NDK opens one screen that names
the NDK version and how to install it, with **Check again**; any other refusal shows its words
and the log ([Build for Android](PLAYER_UI_DESIGN.md#build-for-android-built)). If the build
tools are missing, the dialog opens BUILD GAME's consent card first: nothing downloads
until you choose **Download**, and the build for Android starts when the tools are installed.
Two images with one disc ID (a retail disc and its translation) share the export folder for
the same version. The last build of that version takes its place. Until the player closes, the
other image's dialog says that building it replaces that export; the player does not remember
the export after a restart, so then Build replaces the folder without that note.

- **The APK** is the arm64 Nakagawa APK you install on the device. The title library links
  that APK's `libSDL3.so`, which the build checks is a whole AArch64 shared library (its program
  and section header tables and the bytes of every segment and section lie inside the file) and
  keeps in `cache/android-sdl3/` by its SHA-256. A package built against one APK is for that
  APK: the package's cache key carries that SHA-256, so building again with another APK builds
  the package again, as it does for an export made before the key carried it.
- **The compiler** is the Android NDK's Clang for `aarch64-linux-android29`. The app itself needs
  Android 11 (`minSdk` 30); a title library links for API 29, which every device the app installs
  on provides, so a package built before the minimum moved still loads. Nakagawa does not
  download the NDK; install it with the Android SDK manager (under Google's terms). The build
  takes the NDK `--android-ndk` names, else `ANDROID_NDK_HOME` or `ANDROID_NDK_ROOT`, else NDK
  `30.0.16248370`, the version the Gradle build pins, in the Android SDK (`ANDROID_HOME`,
  `ANDROID_SDK_ROOT`, or the SDK manager's default folder). Another NDK version is used only
  when named, and it builds the package again: the cache key carries the version Clang reports.
- **SDL3's headers** come from the PC's build tools (the player's toolchain, or the
  distribution's SDL3 development package), found where a build for the PC finds them. In an
  unpacked Linux release on a system without SDL3 they are the ones beside the player. The build copies the `SDL3/` and `SDL3_ttf/`
  header folders alone into `cache/android-sdl3/`, so the host's own C library headers never
  shadow the NDK's.

A missing piece stops the build by name: `ANDROID_NDK_MISSING`, `ANDROID_NDK_UNUSABLE`,
`ANDROID_APK_REQUIRED`, `ANDROID_APK_UNUSABLE`, `ANDROID_APK_UNREADABLE` or
`ANDROID_SDL3_HEADERS_MISSING`. The package carries none
of the Windows runtime DLLs a PC package does. `CC`, `ANDROID_SDL3_INCLUDE` and
`ANDROID_SDL3_LIBDIR` set in the environment (the developer route above) are used when the
command names no NDK or APK.

##### What needs another build (#6315)

| Part | Android support | Source |
| --- | --- | --- |
| Texture filtering, crisp system text, speed readout, game badge | Standard | `src/player/player_state.c:2072-2085` |
| Widescreen, Smooth motion, clean pitched sound, finer patches | Standard. Smooth motion turns off Widescreen. | `src/player/player_state.c:2086-2104` |
| Wider culling | Ace hook build with Widescreen. No hook ships yet. | `src/player/player_state.c:2105` |
| Sharper enlarging | Standard | `src/player/player_state.c:2110` |
| Stick dead zone | Runtime in Ace for games with a declared dead zone | `src/player/player_state.c:2115`, `assets/titles/hst-ucus98701.json:67` |
| Loading speed | Automatic on standard. Short waits needs an Ace timing build with declared waits. None ships yet. | `src/player/player_state.c:2120`, `src/rt/ace.h:18` |
| Full 32-bit color, supersampling, smooth far textures, texture pack | Standard. A pack needs local files. | `src/player/player_state.c:2122-2143` |
| Late pad sampling | Ace with 60 FPS game logic | `src/player/player_state.c:2144` |
| Soft shadows | Ace timing build with declared shadows. None ships yet. | `src/player/player_state.c:2151` |
| Unclipped sound, texture scaling, Smart 2D filter, 32-bit depth, picture shape | Standard | `src/player/player_state.c:2157-2186` |
| Low latency, HDR output, fast forward speed | Standard. The first two need display support. | `src/player/player_state.c:2187-2198` |
| Smooth lines | Runtime in Ace above 1x | `src/player/player_state.c:2199` |
| Sharp game text, sharper movies, movie captions | Standard. Captions need `captions.txt`. | `src/player/player_state.c:2206-2216` |
| Presets and render scale | Standard, within the device's limits | `src/player/player_state.c:5810-5846` |
| 60 FPS game logic | Ace timing build. Smooth motion turns off. | `assets/enhancements/ucus98701-60hz.json:3`, `assets/enhancements/ucus98744-60hz.json:3` |

These are the paths in the code. They do not establish speed or picture quality on a device.
The Android launcher passes the settings to the game through `TitleLibrary.java:118-137`.

**Play mode and the export.** Authentic and the usual Enhanced settings use the standard
build. Ace can ask for 60 FPS game logic, wider culling, or both. The PC gives each its own folder
and file under `exports/android/`. The app takes one file per disc at a time. Import it before
choosing another. The selected mode and the checked manifest decide where it goes. Renaming the
file cannot change its version. Each installed version has its own check and replacement record.
They share the disc identity and saves. The app checks the build against its own SDL library.

The APK includes the timing declarations for Hot Shots Tennis: Get a Grip (UCUS98701, 1.01)
and LittleBigPlanet (UCUS98744, 2.00). Neither Gran Turismo nor Star Wars Battlefront:
Elite Squadron has a shipped Ace declaration. Use the standard build for those games.
For a private build (`--enhancement-package`, `--code-hook-package` or `--ace-cull`), the
matching declaration and any required symbol map must already be available to the app.
Import installs no declarations. See [the enhancement contract](ENHANCEMENT_CONTRACT.md).

**Ace on Android stays Experimental.** On 30 December 2026, a [Retroid Pocket test](https://github.com/Jstar269/Nakagawa-Recomp/issues/6315)
(Adreno 722, commit `a8353f5c11`) ran *Hot Shots Tennis: Get a Grip* (UCUS98701, 1.01)
for about ten minutes per mode on USB power with sound output off. Both builds imported
side by side. Switching back to Authentic loaded the same save without another import.
Both modes displayed a median of 59.9 pictures per second. With **60 FPS game logic** on,
Ace managed only 41 to 51 game steps per 60 screen refreshes in four of five rally samples.
Leave 60 FPS game logic off on this handheld.

**Check Tennis on a device.** Add the same disc on both devices. On the PC run these commands
with the APK installed on the device and the path to your NDK.

```bash
python tools/nk_cli.py build-package UCUS98701 --target android --android-apk "<APK>" --android-ndk "<NDK>"
python tools/nk_cli.py build-package UCUS98701 --target android --android-apk "<APK>" --android-ndk "<NDK>" --experimental-60hz
```

1. Copy these two files from the PC data folder over USB.
   - `exports/android/UCUS98701/UCUS98701.nkandroid`
   - `exports/android/UCUS98701-enhanced-hst.timing.native_60hz/UCUS98701-enhanced-hst.timing.native_60hz.nkandroid`
2. Open Tennis in the app. Pick **Play mode > Authentic**, then **Choose exported file**.
   Pick the first file, **Add**, then **Import and play**. Save in the game and quit to the library.
3. Pick **Play mode > Ace**. Leave **60 FPS game logic** on. Repeat with the second file.
   Load the same save. Quit and pick **Authentic** to switch back. **Play** should load the
   standard build without another import. Check the save again after restarting the app.
4. On the Adreno 722 handheld, repeat the same rally for at least ten minutes per mode.
   Keep the display rate, render scale and power settings fixed. Turn off Smooth motion.
   Record frame rate and game speed each minute, dips and slowdowns, sound breaks or drift,
   temperature at the start and end and any thermal throttling. Record the device, Android
   and app versions. Repeat on the phone and keep the results separate.

The standard export route is Experimental. A source-owned test title builds through it on Windows, and its
library passes the same ELF, dependency and symbol check as the CI showcase libraries.

On a physical device, four retail games have started from unchanged exports and reached their first screens. In
December 2026 the four were built on Windows from `b903b0e6f` (with the PATH workaround of
[#4576](https://github.com/Jstar269/Nakagawa-Recomp/issues/4576)), copied to one phone (a Pixel 11 Pro Fold with
Android 17, folded, and the CI debug APK of the same commit) and imported there with **IMPORT AND PLAY**, with no
file in the export edited and nothing else in the app's data touched. Each started and reached its first screens:
*LittleBigPlanet* (UCUS-98744) its language selection, *Hot Shots Tennis: Get a Grip* (UCUS-98701) its first logo,
*Gran Turismo* (UCUS-98632) its legal notice and *Star Wars Battlefront: Elite Squadron* (ULUS-10390) its title
screen. Each was seen once, in screenshots. No game button was pressed and nobody listened to the sound, so
that phone test did not check gameplay, sound, input or saves. The one title screen measured, the last game's, drew 11.6
frames per second over eight seconds ([#4578](https://github.com/Jstar269/Nakagawa-Recomp/issues/4578)); the
other three were not measured, and gameplay speed remains unmeasured in these four tests.
Earlier Android gameplay was seen under other conditions, including injected keys or a launch workaround (see
[#4030](https://github.com/Jstar269/Nakagawa-Recomp/issues/4030) and [`COMPATIBILITY.md`](COMPATIBILITY.md)).
Those reports do not establish gameplay through the unchanged-export route described here. An earlier device run
came before
[#4100](https://github.com/Jstar269/Nakagawa-Recomp/pull/4100) added `title-manifest.json` to the export, and
reached gameplay only after the app's own profile for the disc was replaced by hand
([#4068](https://github.com/Jstar269/Nakagawa-Recomp/issues/4068)).

The source-owned title's check runs locally with the NDK installed as above and the APK named:

```bash
NK_ANDROID_EXPORT_APK=<Nakagawa APK> \
python -m unittest -v tools.test_android_build.AndroidPackageExportRouteTests
```

Without the APK or the NDK it reports `NOT_RUN` as a skip. Hosted CI's Android launcher build runs it on the APK
it builds, with `NK_ANDROID_EXPORT_REQUIRED=1`, which makes a missing APK or NDK a failure.

For the default app ID on the primary Android user, a PC with USB debugging can run this. Open the app once
first, so that the app makes its own folder: a folder that `adb` makes before that may stay closed to the app. It works as
long as no exported file was ever chosen in the app: after that, only the app can write in its inbox:

```bash
inbox=/sdcard/Android/data/io.github.jstar269.nakagawa/files/package-import
adb shell mkdir -p "$inbox/packages" "$inbox/title-input-identities"
adb push "<pc-data>/exports/android/<disc-id>/packages/<disc-id>" "$inbox/packages/"
adb push "<pc-data>/exports/android/<disc-id>/title-input-identities/<disc-id>" "$inbox/title-input-identities/"
```

`<pc-data>` is the PC's Nakagawa data folder. Both folders come from the export, not from the PC's own
`packages/` and `title-input-identities/` folders beside it.

Open the matching disc's title card. Choose **IMPORT AND PLAY** if it appears. It is offered only once the
package check finishes, for a library disc without the selected build and with a completion manifest
in the inbox. If the matching package is already ready, the button is **Play** unless a replacement is
offered. Only **Replace and play** replaces an installed package ([below](#import-a-pc-package-for-a-disc-in-the-library)). A
package folder without a `package.json` is not an installed package: **Remove from library** deletes that file first, so
a removal that was stopped leaves such a folder, and Import takes its place. The launcher copies the listed files into private staging and checks them against the
completion manifest and registered disc. A refusal says what happened and what to do next, one sentence for each
`ANDROID_IMPORT_*` code ([list](FAILURE_CODES.md#host)); the code and the check's reason are in the details. If accepted,
the launcher installs the package and attempts to start
the game through the normal Play path. A different identity record already in the library is not replaced while a
package of the disc is installed, or when `packages/` can't be read. One that no installed package needs any more is
replaced, and **Remove from library** deletes the record after the disc's last package
([#5902](https://github.com/Jstar269/nakagawa-recomp/issues/5902)). Register the matching
disc before importing. Import installs the package without adding the disc or staging its game data; if required
data is missing, the subsequent launch can still stop.

A refused import says what stopped it. It names free space only when the listed files need more than the
device reports, or when a write fails because the device is full. A missing or unreadable file is named.

While a game has an installed package, its title page checks the inbox copy for that game, without changing
anything. The page waits for the first check and checks again after a file is added. When a replacement
is offered, **Replace and play** gets focus at the top of the page. Choose **Play installed** to start
the existing build instead. Without a replacement, **Play** starts the installed build.

The page follows one rule. It offers **Replace and play** only when every fact the offer depends on was read
successfully, from the same files Replace reads, and was read again rather than taken from an earlier check
that skipped a file it could not open. Replace keeps the library entry, an experimental game's profile and
the disc's identity record, so taking the offer changes nothing the check read. Any doubt gives the "could
not confirm" notice, which offers nothing.

- **A different build is waiting, with Replace and play.** The inbox build passes the checks **Import and
  play** runs, judged only by the files its completion record lists, as Import copies only those. One
  shortcut: the page matches the disc image against digests it remembered for the image's unchanged file,
  where Replace reads the image again in full. An installed build that fails its own checks counts as
  different only when its completion record lists other files.
- **Some files of the installed build are missing or damaged, with Replace and play.** The inbox has the same
  build, whole. An installed copy that passes its checks gets no notice.
- **An older build this app already imported.** The inbox copy is the build **Import and play** installed
  before, and the installed build, which passes its own checks, has replaced it since, for example by a
  build made on the device ([#4900](https://github.com/Jstar269/nakagawa-recomp/issues/4900)). The copy
  isn't needed, and the page says so in one line: Import won't use it, and **Play** starts the installed build.
  **Replace and play** is not offered for it. Import, and Replace and play, write this record when they
  install a package: `imported-packages/<DISC>.json` in the player's data folder holds the SHA-256 of the
  package's completion record, and **Remove from library** deletes it with the installed build. Nothing else
  reads it, and a package imported before the record existed gets the other notices instead
  ([#4942](https://github.com/Jstar269/nakagawa-recomp/issues/4942)). The page says the same of a recorded copy
  that this version of the app refuses, for example after an app update, while the installed build passes its
  checks ([#5423](https://github.com/Jstar269/nakagawa-recomp/issues/5423)).
- **The build is already installed.** Only right after a file was chosen that holds the installed build
  ([#5532](https://github.com/Jstar269/nakagawa-recomp/issues/5532)). The line goes with the next action or when
  the page changes; a copy of the installed build found in the inbox at any other time does not bring it up.
- **A copy nothing needs stays.** An older build as above, and a copy of the installed build itself, take space in
  the inbox. The app does not delete it: a person put it there, or it came from a file chosen again after it was
  installed. The page does not ask the player to delete it, because Android's own file picker does not open the
  folder; a computer connected over USB does.
- **A build is waiting, but it cannot replace the installed one from here.** Either its record of your disc
  does not match the one the app keeps, even only in formatting (Import keeps the record already in the app),
  or another library entry uses the same disc ID, in this app's library or in the library file the check
  reads (the two entries share the package). Nothing is offered.
- **Some files are missing or still changing.** The copy is incomplete or still arriving. The page looks again
  every two seconds while it is open.
- **It cannot be used.** The import record does not name the copy. It did not change while it was checked but fails the checks: it may be damaged
  or cut short, made from a different dump of the disc, built for another device, or built by a different
  Nakagawa version. Copy it again, or build it again on the PC from this disc with the matching version.
- **The app could not confirm that it can replace the installed build.** Nothing is offered, and a second
  line says why:
  - a file the check reads (a listed file of either build, either identity record, an experimental game's
    profile, the disc image or the library file) changed while it was checked, or is there but could not be
    opened. The page checks again every two seconds. When the page sees a change after offering Replace and
    play, it takes the offer away until the new check finishes;
  - the installed build's completion record is missing or is not a valid list of files, so the two builds
    cannot be compared.

When the app may not read the inbox, its `packages/` folder or this disc's folder there, it can't tell whether a
build is in it, so the page says nothing about one, and the player's log says once that the folder can't be read
([#5902](https://github.com/Jstar269/nakagawa-recomp/issues/5902)).

**Import and play** and **Replace and play** both ask **Add this game build?** first, with **Cancel** in focus. The
one exception is a build that was unpacked from an exported file after **Add**: that answer covers one try to
import that very build, until the app closes, so each import asks once. Only a launch with that **Add** installs a
build from the inbox (`player_app_add_build_answer`); any other launch leaves the inbox alone, and **PLAY** of
an installed build does not ask.

**Replace and play** ([#4498](https://github.com/Jstar269/nakagawa-recomp/issues/4498)) starts a launch that
first does what Import does: it copies the inbox build's listed files into private staging and checks them
in full against the disc image and the library's records. Only once that check passes does it move the
installed package aside, move the new one into its place and remove the old one. If either move fails, the
old build goes back where it was and the game is not started. If the old build cannot be put back either,
it stays in the private staging folder, the message gives its path, and **Import and play** installs the new
build. If the device does not confirm the finished swap, the message says the new
build is in place, and the game is not started. The button is not shown while a game runs or starts. If the
app is killed between the two moves, the game has no installed build and the old one stays in the private staging
folder. The next start of the app moves an old build back when its game has no installed one, and removes the staging
folders that killed imports left. After a finished swap the old build is renamed before it is deleted, so an app
killed during the deletion leaves nothing that a later start would keep. Until then the page offers **Import and play** again. Saves, the library entry, an
experimental game's profile and the disc's identity record are untouched. The inbox keeps its copy unless the app
unpacked it from an exported file ([above](#the-exported-file)). A refusal before the swap (no build in the inbox, or one
that can't be copied or staged) has its own sentence, which says that the installed build was kept.

A build on the device also needs a C compiler, GNU Make and CPython in the APK. Android lets an
app run only the programs it ships in its native library folder, so those would ship there as
`lib*.so` files. `nk_platform_spawn_tool` starts only programs in that folder, and on Android the
package builder's Python is the APK's `libnk_python.so` there. The default APK bundles none of
the three; `-Pnk.toolchain` bundles clang, lld, Make and CPython for arm64-v8a, and the player
then builds the package on the device
([Building on the device](#building-on-the-device-experimental)).

## Run in the emulator

Create an x86_64 Google APIs AVD (API 37.2 was used) and start it headless:

```bash
emulator -avd <name> -no-window -no-audio -gpu swiftshader_indirect
adb install -r android/app/build/outputs/apk/debug/app-debug.apk
adb shell am start -n io.github.jstar269.nakagawa/.LauncherActivity
```

`swiftshader_indirect` gives the guest Vulkan 1.4 through gfxstream on SwiftShader
(`adb shell cmd gpu vkjson`), with no host GPU. Debug builds let `adb` start a bundled title
directly, as the launcher does:

```bash
adb shell am start -n io.github.jstar269.nakagawa/.TitleActivity \
  --es library nk_title_showcase-scene-v1 \
  --esa args "--image,<app files>/titles/showcase-scene-v1/showcase-scene-v1_image.bin,0x08804000,0x08804150,none,none,--gui"
adb logcat -s nakagawa nakagawa-title SDL
```

`<app files>` is `/data/user/0/io.github.jstar269.nakagawa/files`. Add
`--esa env "SR_GESTAT=1,SR_EXIT_AT_VBLANK=600"` for the runtime's frame counters and a bounded
run.

`TitleActivity` takes only what the launcher sends:

- **`env`:** the launcher's own variables, plus `SR_GESTAT`, `SR_EXIT_AT_VBLANK` and `SR_PERF` with
  digits only. Any other variable is dropped, and the log says `TITLE_ACTIVITY ignored <name>`. An
  entry with no name before `=` is skipped with `TITLE_ACTIVITY skipped env entry <index>`. The
  launcher's status files and boot-event file (also the `log` extra) count only under their own names
  in `<app files>/Nakagawa/cache`.
- **`args`:** the list the launcher builds. That is `--image`, an image file in `<app files>`, the base
  and entry addresses in hex, `none`, `none`, then `--gui` or `--sched`. Both trace slots stay `none`:
  the runtime reads the file the first names and writes a trace over the file the second names. Any
  other list ends the start with `TITLE_ACTIVITY refused args` in the log and exit status 126.

The runtime's and the player's standard output and error go to the system log under the
tags `nakagawa-title` and `nakagawa`, at the info level. The launcher also writes its own to
`<app files>/Nakagawa/logs/player-output.txt`, in the app's own folder: each start sets the
earlier file aside as `player-output.1.txt` (up to `player-output.4.txt`), and a file that reaches
1 MiB is set aside the same way. That file has every line even on a device whose firmware keeps
no info lines in its system log. A title started from the launcher writes to the run log the
launcher names in the same `logs` folder. In a long run, most of the middle reads as zeros (#3750).
The launcher skips holes the file system identifies with `SEEK_DATA` when it reads events, stops and
marks. It reads through the log on a file system that cannot identify holes.
The first 1 MiB, last 16 MiB and up to 1,024 event blocks take about 21 MiB with 4 KiB blocks
or 33 MiB with 16 KiB blocks. Up to 256 problem marks can add at most two blocks each (#6197).
The Android pause menu does not offer marks yet.

`adb install --abi arm64-v8a` installs the arm64 libraries instead, which an x86_64 Google APIs
image runs through its ARM translation layer: a functional check of the arm64 build, not a
measurement of a real device. An APK built for arm64-v8a alone, such as the `nk.demos` APK,
installs with plain `adb install` and runs the same way.

A nightly job in hosted CI is written to play a source-owned game this way; it has no green run yet
([Android emulator smoke](CI.md#android-emulator-smoke)).
Use a fresh English Google APIs emulator for each command below that installs the app. Build both APKs
together so their debug signatures match. From the repository root with the NDK installed:

```bash
gradle -p android assembleDebug assembleDebugAndroidTest -Pnk.abis=arm64-v8a --dependency-verification strict
apk=android/app/build/outputs/apk
game=$(mktemp -d)
NK_ANDROID_EXPORT_APK="$PWD/$apk/debug/app-debug.apk" NK_ANDROID_SMOKE_DIR="$game" \
NK_ANDROID_EXPORT_REQUIRED=1 ANDROID_SDL3_INCLUDE="$PWD/build/android-deps/SDL/include" \
python -m unittest -v tools.test_android_build.AndroidPackageExportRouteTests
python tools/android_test_runner.py app-smoke --apk "$apk/debug/app-debug.apk" --payload "$game" --artifacts build/inbox
# On another fresh emulator
python tools/android_test_runner.py picker-smoke --apk "$apk/debug/app-debug.apk" --payload "$game" \
  --test-apk "$apk/androidTest/debug/app-debug-androidTest.apk" --artifacts build/picker
```

`picker-smoke` gives the single-file export only to the test APK. Android's own picker opens over
the game's page. The test checks Cancel, a file that cannot be read, a withdrawn read grant and Add.
The launcher must play the result after a restart. This test has no green emulator or device run yet.
The [release APK check](#the-release-apk) also checks for the test provider, instrumentation, file and
debug focus log. Only [the test manifest](../android/app/src/androidTest/AndroidManifest.xml)
registers the provider.

Runs of the `nk.demos` APK this way (Android 17 x86_64 image, ARM translation, SwiftShader, no
host GPU) are an emulator check of the demo route, not a device result. The last one measured:

- First start: the launcher window was displayed after about 9 s, of which the demos' copy took
  7.5 s, with no "isn't responding" dialog. The first drawn launcher screen came about 25 s after
  the start (about 16 s on a second start, with no copy); what the player does in that gap is not
  logged, and its cause is not yet known.
- The library lists both demos, and **Play** starts each: its `lib<game>.so` loads from the files
  folder, the demo runs and draws, and the title writes its pid and boot-event files. Back ends
  it with exit code 0 and returns to the demo's detail page.
- After Home, reopening the app started a new launcher process and left the title stopped in the
  background; whether a title recovers after the background is not measured there (Limits).

An earlier run reported "Game couldn't start" for each demo: the title's environment (its pid,
exit and boot-event files and the app folder, which `TitleActivity` sets from Java) did not reach
an arm64 library loaded by path under translation. The title library now applies it first
(`nk_platform_android_import_environment` in `nk_android_title_main`).

## Test on a device

A physical arm64 device (Android 11 or later) can run the debug APK. Two routes:

| Route | Needs | Gives |
| --- | --- | --- |
| A. Install the CI build on the device | A GitHub sign-in on the device | The launcher only |
| B. Install from the PC with `adb` | A USB cable, and the PC build above for the showcase demos | The launcher, the showcase demos, and a log to review locally |

**Keep the old app if it holds a save or setup you want.** Android will not install an
update signed with a different key over it. Debug builds from separate machines or CI runs
may have different keys. Uninstalling can delete every disc, package, setting and save you
added ([Storage](#storage)). Android's cloud backup and device transfer are off
([Backup](#what-the-device-and-the-stores-read)). Do not rely on the uninstall prompt to keep
files across a change of signing key.

### Copy a debug installation to a second device

This manual route requires a PC, a second device or emulator with an empty installation,
and two **debuggable** APKs. It does not require uninstalling anything. It cannot read a release
app or a device that disables `run-as`. In either case, keep the original installation.
Use the standard app ID `io.github.jstar269.nakagawa` on primary Android user 0 on both
systems. This procedure does not cover other users or work profiles. Use only your own local
backup. The archive contains private files, including logs and any games
and saves in the player folder. Keep it outside the repository and cloud storage.

1. Finish saving, exit the game and wait for imports and builds to finish. Leave both apps
   closed. The script stops the selected app. Avoid using the devices during the copy.
2. On the PC, use a new private folder with room for two full copies. Install Android Platform
   Tools and Python 3.11 or later. Set up USB debugging as in [route B](#route-b-install-from-the-pc-with-adb).
   Check `adb devices -l`. Identify the two serials and confirm that each shows `device`.
   Stop if either is unclear. Save the code below as `nakagawa-copy.py`.
3. Replace `SOURCE` in `python nakagawa-copy.py backup SOURCE Nakagawa.tar` with the old
   device's serial. Wait for **Verified** and a file count. Keep both `Nakagawa.tar` and
   `Nakagawa.tar.sha256`. The script compares the PC copy with a SHA-256 digest calculated on Android.
   It also compares file names and contents from two reads, including hidden files.
   It covers the complete `files/Nakagawa` folder. It excludes files outside it,
   such as the APK's bundled demos, the package import inbox and original images elsewhere.
4. Replace `DESTINATION` below with the **second** serial. Check that
   `adb -s DESTINATION shell pm list packages io.github.jstar269.nakagawa` returns no packages.
   If it lists any, stop. Install with `adb -s DESTINATION install app-debug.apk`.
   Do not open the new app yet. Library entries may contain absolute paths.
   Run `python nakagawa-copy.py restore DESTINATION Nakagawa.tar`. The
   script checks the archive digest, requires an empty destination and reads back the restored
   files. Wait for **Verified** and the same count before launching the player.
5. Check your library, settings, packages and saves in the second app. Keep the original and
   backup until you have confirmed everything you need. A matching file count alone cannot
   establish that a game can load its save.

On any error, stop. Keep the original, archive and receipt. For a failed backup, start again
with a new name. Never replace a missing or mismatched receipt with a new checksum. For an
interrupted restore, leave the partial copy alone and retry with the verified archive on a
fresh, empty installation. The script does not merge two installations.

#### Python script for the local copy

```python
import hashlib
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tarfile
import tempfile

_, mode, serial, filename = sys.argv
if not serial or mode not in ("backup", "restore"):
    sys.exit("Use backup or restore, a device serial and an archive name.")
archive = Path(filename)
receipt = Path(filename + ".sha256")
app = "io.github.jstar269.nakagawa"
adb = ["adb", "-s", serial, "shell", "-T"]


def local(*args, **streams):
    return subprocess.run(adb + ["run-as", app, *args], check=True, **streams)


def readback(out):
    command = ["adb", "-s", serial, "exec-out", "run-as", app,
               "tar", "-cf", "-", "-C", "files", "Nakagawa"]
    with subprocess.Popen(command, stdout=subprocess.PIPE) as transfer:
        shutil.copyfileobj(transfer.stdout, out)
        if transfer.wait():
            sys.exit("Read failed. Stop.")
    out.seek(0)
    verify = "'set -o pipefail && cd files && tar -cf - Nakagawa | sha256sum'"
    remote = local("sh", "-c", verify, stdout=subprocess.PIPE).stdout.split()
    if not remote or digest(out) != remote[0].decode():
        sys.exit("Device and PC copies differ. Stop.")
    out.seek(0)
    return inventory(out)


def digest(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


def inventory(stream):
    items = {}
    with tarfile.open(fileobj=stream, mode="r:") as tar:
        for entry in tar:
            path = PurePosixPath(entry.name)
            if (not path.parts or path.parts[0] != "Nakagawa" or ".." in path.parts
                    or path in items or not (entry.isfile() or entry.isdir())):
                sys.exit("Unexpected entry. Stop.")
            items[path] = digest(tar.extractfile(entry)) if entry.isfile() else None
    if not any(items.values()):
        sys.exit("No files. Stop.")
    return items


def stop_player():
    user = subprocess.check_output(adb + ["am", "get-current-user"]).strip()
    if user != b"0":
        sys.exit("Use the primary Android user only.")
    local("pwd")
    subprocess.run(adb + ["am", "force-stop", "--user", "0", app], check=True)


with tempfile.TemporaryFile(dir=archive.parent) as check:
    if mode == "backup":
        if receipt.exists():
            sys.exit("Choose a new name.")
        with archive.open("x+b") as out:
            stop_player()
            expected = readback(out)
        if readback(check) != expected:
            sys.exit("The two reads disagree. Keep the original.")
        with archive.open("rb") as src, receipt.open("x") as note:
            if inventory(src) != expected:
                sys.exit("Backup mismatch. Stop.")
            src.seek(0)
            print(digest(src), file=note)
    else:
        with archive.open("rb") as src:
            if digest(src) != receipt.read_text().strip():
                sys.exit("Backup mismatch. Stop.")
            src.seek(0)
            expected = inventory(src)
            stop_player()
            local("mkdir", "-p", "files")
            if local("ls", "-A", "files", stdout=subprocess.PIPE).stdout:
                sys.exit("Destination is in use. Stop.")
            src.seek(0)
            command = ["adb", "-s", serial, "exec-in", "run-as", app,
                       "tar", "-xf", "-", "-C", "files"]
            with subprocess.Popen(command, stdin=subprocess.PIPE) as transfer:
                shutil.copyfileobj(src, transfer.stdin)
                transfer.stdin.close()
                if transfer.wait():
                    sys.exit("Write failed. Stop.")
        if readback(check) != expected:
            sys.exit("Restore mismatch. Keep both copies and stop.")
print("Verified", sum(value is not None for value in expected.values()), "files.")
```

**What was tested.** Two Android 17 emulators with differently signed debug APKs copied 63
synthetic and project demo files. The restored library displayed its test entry and Game
volume showed 37%. The player's own **Back up saves** action made a new ZIP containing the
original 21 test bytes. A truncated archive and an occupied destination were refused. The
disc and package files matched byte for byte. The test entry needed setup on both systems,
so this does not verify playing an imported package, loading a save in a game, or restoring
after an uninstall on a physical device.

### Route A: install the CI build, no PC

1. On the device, open the repository's **Actions** tab, workflow **CI**, and the latest run on
   `main` (or on the pull request you are testing). On the run's summary page, under
   **Artifacts**, download `nakagawa-android-arm64-debug`. It downloads as a `.zip`.
2. Open the `.zip` in the **Files** app and extract it. You get `app-debug.apk`.
3. Tap `app-debug.apk`. The first time, Android asks you to allow installs from Files: follow
   **Settings**, turn on **Allow from this source** (under **Apps** > **Special app access** >
   **Install unknown apps**), then go back and install. If Play Protect warns about an unknown
   developer, choose **More details** > **Install anyway**.
4. Open **Nakagawa** from the app drawer.

This build has no titles in it, so its library is empty. It tests the launcher itself, and a log
needs route B.

### Route B: install from the PC with adb

1. On the device, turn on **Developer options**: **Settings** > **About phone**, tap **Build
   number** seven times. Then, in **Settings** > **System** > **Developer options**, turn on
   **USB debugging**.
2. Connect the device by USB and accept the debugging prompt on the device. `adb devices` lists it
   as `device`.
3. Build the APK with the showcase demos bundled ([Build](#build), with `-Pnk.abis=arm64-v8a`),
   or use the CI artifact from route A for the launcher alone. Install it:

   ```bash
   adb install -r android/app/build/outputs/apk/debug/app-debug.apk
   ```

4. Start the launcher from the app drawer. An APK built with `nk.demos` carries the showcase
   demos where the library looks for them. Whether a device lists them and starts them with
   **Play** has not been checked; so far only the emulator under ARM translation has, which is
   not a device result ([Run in the emulator](#run-in-the-emulator), [Limits](#limits)). The
   `adb shell am start` command under [Run in the emulator](#run-in-the-emulator) starts one
   directly. On a device, `<app files>` is the same `/data/user/0/io.github.jstar269.nakagawa/files`.

### What to try

- **Launcher start.** It opens, draws the library screen and responds to touch or a gamepad.
- **First text size** ([device form](PLATFORM_PORTABILITY.md#device-form-5109)). With no settings file a handheld
  starts at **Large** (125%), and a phone at **Standard** (100%) even with a pad connected before launch. If a handheld
  starts at **Standard**, two facts say why: the log's `HANDHELD_LANDSCAPE` line reads `-1`, and in
  `adb shell dumpsys input`, under Input Reader State, its own pad reads `IsExternal: true`.
  Change the size in Settings, reconnect the pad and restart. The chosen size stays.
- **A showcase demo** (route B). The library lists both demos, and **Play** starts one; it
  animates, with sound, and returning leaves no "Game couldn't start" message. If the library is empty, the log says why
  (`Showcase <disc> (<id>) skipped: ...`).
- **Rotate, fold and unfold** during play and with the pause menu open (#5862). Try a phone with a
  camera cutout too. Check that the picture keeps its shape and clears the cutout. In portrait,
  check that the pad stays below it. Tap Cross, Pause and Resume after each change.
  A handheld with its own buttons and a home screen fixed
  to landscape keeps one rotation, its home screen's (`HANDHELD_LANDSCAPE` in the log: 0 or 8, or
  -1 on other devices, which follow the user's setting, #5470). Its games start in that rotation
  too, with no turn in between (#6103): start one twenty times with the device held so that its
  sensor reads the other way round.
- **Background and return.** Press Home while the demo runs, wait ten seconds, and switch back;
  then do it once more. Before the presenter replaced a lost surface, the demo in the emulator
  kept running unseen and did not draw again after returning. With that change (the Lifecycle
  row below) the picture comes back in the emulator, after Home and a return and after screen off
  and on. No physical device has run it yet. Report whether the picture comes back after each return.
- **Font and display size** while the demo runs: `adb shell wm density 400`, then
  `adb shell wm density reset`, and `adb shell settings put system font_scale 1.3`, then `1.0`. The
  demo keeps running at its place through each change (#5573). No device has run this yet.
- **External display**, on a device that can show an app on one: move the running demo to it and
  back. The demo keeps running at its place, and its picture keeps its shape, with bars where the
  screen has another one. On a Retroid Pocket Duo the demo went on, but its picture stayed stretched
  on the second screen (#6222). No device has run this step with the change for that yet.
- The same rotate, fold, background, and font and display size steps on the launcher. It stays on its
  page. Android's font size does not change its text: Nakagawa has a text size of its own in
  Settings. The display size changes text and buttons only where the screen has room for more than
  the launcher's 1280 x 720 layout; on a smaller one they are already as large as that layout lets them be.
- **Time away (#5929).** In a running game with music and a clock or a timer, note the timer,
  press Home, wait one minute, and come back through Recents. The sound must stop as you leave and
  go on where it stopped; the timer must stand where it stood, not a minute on, and the game must not
  rush to catch up. The run log has one `SR_PAUSE: entered source=background` line and one
  `SR_PAUSE: resumed` line for each trip. Do it again with the pause menu open (it is still open on
  the return), then press Home and swipe the title away in Recents: its process must be gone within
  about ten seconds.
- **Name entry.** In a game's text entry (the PSP's own keyboard, such as a new game's name), the
  system keyboard opens. Type a name, then press the system keyboard's Enter or Done: the entry
  should finish with that name, as OK does. On a keyboard plugged in, Enter types the highlighted
  key when the highlight was moved after the last typed character, and finishes otherwise; Tab
  always finishes. While the system keyboard is open, the window should move up so the game
  keyboard's bottom row (OK) and the controls line stay above it. Report whether each of these
  happens.
- **Touch and sound.** Start the demo while another app plays music. Check whether the music
  stops and resumes when paused. The game asks for unbuffered touches and asks Android to
  keep Back away from the shoulders, D-pad, stick and Circle while the pad is active. Android
  limits how much of each edge it protects. Try steering from the edge, then hide the pad
  and try Back there. Check on a device. The host tests use a fake activity.
- **Back.** While the demo runs, press Back or swipe in from a free side edge. The pause menu should
  open, and the demo should keep its place. Back again in the menu goes back or resumes, as Esc
  does on a PC. Before this change, Back could end the demo. Report what Back does on each device,
  and its Android version.

### What to report

For each item: what you did, what you saw (a short screen recording helps), and whether it
recovered. Add the device model, its Android version (**Settings** > **About phone**), and which
build you installed (the CI run's link, or the commit you built).

With route B, capture the app's own log. Clear the log first, run the steps, then save it:

```bash
adb logcat -c
adb logcat -d -v time -s nakagawa nakagawa-title SDL > nakagawa-android.log
```

The `-s` filter keeps only the launcher's, the title runtime's and SDL's lines, so other apps'
lines and the rest of the system log stay out. Do not attach a full `adb logcat` or a bug report
from Developer options: those carry other apps' data and account details.

Some devices' firmware keeps no info lines in the system log, so the capture above has none of
the launcher's. The launcher's own log file has them all; a debug build lets `adb` copy it:

```bash
adb exec-out run-as io.github.jstar269.nakagawa cat files/Nakagawa/logs/player-output.txt > player-output.txt
```

`player-output.1.txt`, if present, is the previous rotated log file and can include output from the same run.
These are raw logs, not the launcher’s redacted report. They can include app paths and titles you added. Keep them
local and share only relevant lines after removing
names, private paths, credentials and game-derived details. Do not attach app data, saves or full logs.

### Calls from a game into Java (#360)

Android checks a native call against the stack it registered for the thread. A guest coroutine
has a separate stack. `sr_coro_call_on_thread_stack` runs a call on the same thread, on its
registered stack, then returns to the guest. A nested call stays there. The launcher has no guest.

| Call in a title | Where it runs |
| --- | --- |
| Window title and fullscreen | `gui_init` sets both before the guest. Android refuses later fullscreen changes before SDL. No later `SDL_SetWindowTitle` call. |
| `SDL_PollEvent`, `SDL_WaitEventTimeout`, gamepad open and close, relative mouse mode, restart and shutdown | The presenter switches stacks. The poll also reads the cutout through JNI and checks the screen keyboard. No direct rumble, sensor or clipboard calls. |
| `SDL_StartTextInput`, `SDL_StopTextInput` and `SDL_SetTextInputArea` | The presenter switches for start and stop. It sets the area inside that call. |
| Surface, play state and keep-awake | The presenter switches for the Java surface lookup, `ANativeWindow_fromSurface`, the activity call and `SDL_EnableScreenSaver` or `SDL_DisableScreenSaver`. Frame rate and performance hints use native APIs. |
| System dialog | After refusing unattended runs, `gui_dialog_box_show` switches for `SDL_GetWindows` and `SDL_ShowMessageBox`. One held event pump covers the box. |
| Sound | The driver calls `SDL_InitSubSystem` and `SDL_OpenAudioDevice` before the guest. A lazy open without the scheduler has no guest stack. The title shim switches for exit handlers, including `SDL_CloseAudioDevice` and `SDL_QuitSubSystem`. SDL 3.4.22 pauses and resumes a logical device with a native flag. Stream, queue, name and format calls use native state. |
| Folders, discs and fonts | The title imports paths and opens a picked disc before the guest. `SDL_GetBasePath` returns `./`. No preference folder lookup. Font lookups and reads, deferred ones included, switch because `SDL_GetPathInfo` and `SDL_LoadFile` can ask Java for storage or APK assets. |
| Drawing, window size, key and pad state, clocks and locks | Software rendering, cached SDL state and native operations. Worker threads run on their own stacks. |
| Reduce motion | The launcher sends on or off. Both overlays switch for a system lookup if a direct launch asks for Automatic. High contrast returns false on Android. |

The SDL checks above use the sources pinned in `android/app/deps.cmake`, in particular
`src/audio/SDL_audio.c`, `src/io/SDL_iostream.c` and `src/filesystem/android/SDL_sysfilesystem.c`.
The host tests check call sites and stack addresses. They cannot show that a phone accepts the calls.

### Remaining ARM64 phone checks (#360)

Use [route B](#route-b-install-from-the-pc-with-adb) on a physical arm64 device. Start with
`adb shell getprop ro.product.cpu.abi` (`arm64-v8a`) and `adb shell getprop ro.build.version.sdk`.
Record the model, API, commit and APK. Use the [log capture](#what-to-report) for each run.
Keep crash logs local. Check `adb logcat -b crash -d` for the title process too. A
`StackOverflowError`, `JNI DETECTED ERROR IN APPLICATION` or
`THREAD_STACK_CALL_FLAG_STALE` fails the run. Angle brackets below mark values to record.

1. **Stack and numbers.** After [native test setup](#native-tests-on-a-device), run
   `ctest --test-dir build/android-arm64-ctest -V -R '^(sr_coro|fp_convert)_test$'`.
   Look for `coro selftest: ring OK` ending in `thread-stack calls)` and
   `fp_convert_selftest: all <n> fixed-vector checks passed`. Record NaN payloads and default-NaN
   mode separately against the same vectors on x86-64. The conversion checks alone cannot settle NaN propagation.
2. **Picture, controls and saves.** Play both showcase demos. Record `sdl3vk: using <GPU>`
   and `audio: initialized SDL3 audio output (driver: <driver>, <rate>Hz stereo 16-bit)`.
   Check the moving scene and the ball, bricks and paddle in Breakout. Move the paddle with
   touch and then a controller. Press Cross for a tone. Beat the green score, press Start to
   save and exit, then reopen Breakout. The centre score must match. These are visual checks.
3. **Keyboard and sound.** Follow Name entry above. Show Japanese or Korean text for the first
   time. Switch from speakers to headphones and back during sound. Listen on each output.
   If SDL reports new names, expect `audio: the system's default output changed: now playing on "<name>" (was "<old>")`.
   Leave play idle past the display timeout. The screen should stay on. Pause and check that
   it can sleep. Quit and start again.
4. **System box.** Use a test title with a Yes/No question, a notice and a visible timer.
   Build its [title library](#a-title-library-from-the-package-route) in a fresh build folder
   with `ANDROID_SDL3_TTF_INCLUDE` pointing to an empty folder. Keep the launcher unchanged.
   Play with sound, without automation. Require this line once:

   ```text
   DIALOG_UI: the in-game UI is unavailable (this runtime was built without the SDL3_ttf headers); dialogs are asked in a system message box
   ```

   Leave the question up for ten seconds. Sound must stop. Choose No, repeat with Yes and
   try closing without a button where available. Closing means No. Close a notice for OK.
   Check one answer per box, no jump on the timer, sound back and one line per hold:

   ```text
   SR_PAUSE: the window system held the event pump for <ms> ms; the guest was paused for it (vcount=<n> vtime_us=<us> holds=<n> audio=stopped)
   ```

   The first duration includes the ten seconds. A normal drawn dialog does not test this path.
5. **Decode and memory.** With an arm64 build of the [media selftest](PLATFORM_PORTABILITY.md#ffmpeg-h264-selftest)
   and its SDL library in a folder `nk-media` under `/data/local/tmp`, run
   `adb shell 'cd /data/local/tmp && cd nk-media && LD_LIBRARY_PATH=. ./psmf_media_selftest.exe'`,
   then repeat with `--hold-groups`. Require `psmf_media_selftest: <n> checks, 0 failures, 0 skipped`
   for both runs. This binary is separate from CTest. During each demo and movie playback,
   sample `adb shell dumpsys meminfo io.github.jstar269.nakagawa:title`. Record peak observed
   `TOTAL PSS`, `Native Heap` and `Graphics` in KiB. Mark missing GPU figures unavailable.
   Repeat on the lowest proposed API and RAM sizes, keeping the exact refusal on a device
   that cannot run. One device cannot set the floor.

### What the game asks Android for (#4815, #4578)

On Android the presenter makes two requests, neither of which needs a permission, and logs what the
system answered once per change (the `nakagawa-title` lines of the capture above):

- **A frame rate.** `ANativeWindow_setFrameRate` (Android 11) with fixed-source compatibility, so a
  120 Hz panel is not held to a 60 Hz override for a window that asked for nothing: 59.94 Hz, or
  29.97, 19.98 or 14.985 Hz when Ace's detector reads the title's rate as 30, 20 or 15 Hz
  (a title with Ace off reads as none, so it asks 59.94; a 30 Hz title with smooth motion on asks
  59.94 too, as it shows an in-between on every other VBLANK). It is sent again when the window's
  surface is replaced. The log line says the system accepted or refused the request; it does not
  say the display switched. `adb shell dumpsys display` and `dumpsys SurfaceFlinger` show the mode
  and the frame rate the system chose.
- **A performance hint for the game thread.** An `APerformanceHint` session (Android 13) with the
  frame period as its target, reported the thread's CPU time per picture, so the system can place
  the thread on a larger core and raise its clock when a picture runs long. The period is
  16.68 ms. It becomes the game's own, with Ace off too (33.37 ms for a game that shows 30 pictures
  a second), when the rate is steady and most of the last 32 pictures needed less than 16.68 ms. The
  rate alone is not enough, because a 60 FPS game that is too slow for the phone shows 30 too. The
  longer period ends when that has not been seen again for 30 seconds, and at once when the game
  gets faster; after that it comes back 30 seconds later at the earliest. A picture that stands
  still does not change it. A game that redraws one buffer instead of changing between two counts
  as such a picture, so with Ace off it keeps 16.68 ms. Not known, because nothing here was measured
  on a device: what the longer period does to the clocks. A 30 FPS game that always needs more than
  16.68 ms keeps the shorter period, and a 60 FPS game that waits for the GPU can get the longer
  one. Some 30 FPS games may use more battery than they need.
  The log says once whether the session was granted, and names each new period.
  The scheduler's own raise to high priority also says, once per thread, the nice value it got
  (`sched: the host granted high priority`).

With `SR_PERF=1` the `PERF_PACING` line (see [`DEBUGGING.md`](DEBUGGING.md)) carries the present's
acquire, fence and queue time, the VBLANK waits that had a VBLANK owed first, and the core the game
thread was on. A debug build starts a title with it by `--esa env "SR_PERF=1"` as under
[Run in the emulator](#run-in-the-emulator). A title started from the app gets the counters while a
file named `perf-counters` is in the app's data folder (#5088). They are off by default. They go to
the system log under `nakagawa-title` and to the title's run log, which the launcher keeps as
`files/Nakagawa/logs/game-<DISC_ID>-last.txt` once the run has ended. A line that begins
`nk_android_title: performance counters on (SR_PERF=1)` says that the file turned them on. A debug
build lets `adb` create and remove the file:

```bash
adb shell run-as io.github.jstar269.nakagawa touch files/Nakagawa/perf-counters
adb shell run-as io.github.jstar269.nakagawa rm files/Nakagawa/perf-counters
```

A launch that gives `SR_PERF` a number, `--esa env "SR_PERF=0"` included, keeps its own value. Both
requests are measured, not yet proven to help: nothing here says a match is smoother.

### Compare launcher frame rates (#6182)

On input, scrolling or a transition, the launcher asks for the highest rate at the display's
current size before presenting the frame. It uses Android's default compatibility and asks
again on a new surface. After three seconds with only waves or no motion, it asks for 0 Hz
to let Android choose. A `Launcher rate` result of 0 means Android accepted the request.
It does not tell us which rate the display used.

Use one debug or release install. Keep the same display settings and library throughout.
Start with requests off so there is no earlier request on the surface.

```bash
adb shell am force-stop io.github.jstar269.nakagawa
adb shell setprop debug.nakagawa.launcher_frames log,noask
adb logcat -v time -s nakagawa:I
```

1. Open the launcher. Record Android's FrameTimeline in Perfetto for each run.
   Steer for 20 seconds, leave it alone for 10, then steer for 20.
2. Press Home, return and steer for another 20 seconds. Check rotation or split screen too.
3. Stop logcat with Ctrl+C. Run the commands below and repeat steps 1 and 2.

```bash
adb shell am force-stop io.github.jstar269.nakagawa
adb shell setprop debug.nakagawa.launcher_frames log
adb logcat -v time -s nakagawa:I
```

The launcher reads the property on its first frame and every two seconds while drawing.
`log,noask` sends no requests, even to clear an earlier one. `log` keeps requests on.
Each `Launcher frames` line covers about five seconds. Divide `presented` by elapsed
seconds (`ms` divided by 1000). Compare the longest and median times in `SDL_RenderPresent`,
total event wait and total CPU time making wave pixels, all in milliseconds. If
`missing_samples` is nonzero, the timings are incomplete. `asked_hz=-1` means no request
on this surface. Check the actual mode with `adb shell dumpsys display` during each phase.
Keep the logs private. Stop logcat and restore normal requests with the frame log off.

```bash
adb shell 'setprop debug.nakagawa.launcher_frames ""'
```

## Native tests on a device

The native CTest set (the core, launcher-state and UI tests, and the runtime's coroutine, FP
conversion and GE reference selftests) builds for arm64-v8a with the NDK and runs on a device over
`adb`, without Gradle or the APK. Configure the top-level CMake project with the NDK's toolchain
file and `NK_ANDROID_TEST_DIR`, a folder under `/data/local/tmp`:

```bash
cmake -S . -B build/android-arm64-ctest -G Ninja \
  -DCMAKE_MAKE_PROGRAM=$ANDROID_HOME/cmake/4.4.5/bin/ninja.exe \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_HOME/ndk/30.0.16248370/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DBUILD_PLAYER=OFF \
  -DNK_ANDROID_TEST_DIR=/data/local/tmp/<folder>
cmake --build build/android-arm64-ctest
ANDROID_SERIAL=<serial> ctest --test-dir build/android-arm64-ctest --output-on-failure
```

The NDK, CMake and minimum API are the ones the Gradle build pins
([Prerequisites](#prerequisites)); on a Linux host the SDK's Ninja is `bin/ninja`. With
`NK_ANDROID_TEST_DIR` set, CMake uses
`tools/android_test_runner.py` as its cross-compiling emulator. A first setup test copies the
repository's tracked files to `<dir>/src`. Then each test executable is pushed to `<dir>/bin` and
run from `<dir>/work` or `<dir>/src`, whichever matches its CTest working directory, so every
PASS, FAIL and SKIP (exit 77) is the device's own exit status. adb comes from `PATH` or `NK_ADB`,
and `ANDROID_SERIAL` picks the device. Each test runs with `TMPDIR` set to `<dir>/tmp`, so the
tests' temporary folders are in the device folder too, and the next run's setup test empties it.
The tool writes only under `NK_ANDROID_TEST_DIR`; it needs USB debugging and no root. In Git Bash, set `MSYS_NO_PATHCONV=1` first, or the shell rewrites
the device path into a Windows path, which the configure step refuses.

A title cannot start from `adb shell`: on Android it starts in its own process through
`TitleActivity`, and a program started from `adb shell` has no Java VM, so the title spawn fails
closed there and the subtests that need it report SKIP with the reason. Tools are different:
`nk_platform_spawn_tool` starts a program directly, but only one that is a regular file directly
in the folder holding the app's native libraries (`nativeLibraryDir` in the app, the test's own
folder under `adb shell`), because Android lets an app run programs it ships there and nothing it
wrote itself. `posix_process_test` runs its child processes through that route. On Android the
package builder's Python is only `libnk_python.so` in that folder, and the test folder has none.
`package_builder_test` passes there. `player_state_test` asserts the Android toolchain card
(it names `libnk_python.so` and gives no `PATH` or PPA advice), runs every other subtest, and skips
only its package-rebuild steps, which need a runnable Python: it prints a `SKIP` line naming
[#360](https://github.com/Jstar269/nakagawa-recomp/issues/360) and exits 77, which CTest reports as
skipped.

## On-device toolchain

To compile a title's generated C on the device, the APK can carry a C toolchain: clang and lld
23.1.8, GNU make 4.4.1, CPython 3.15.3 and a sysroot for `aarch64-linux-android29`. None of it comes
from the NDK. `tools/android_toolchain.py` builds clang, lld, the runtimes, the sysroot and make
from pinned sources, and stages the official CPython Android release unchanged
([`android/toolchain/PROVENANCE.md`](../android/toolchain/PROVENANCE.md) has every pin and licence).
The app unpacks it on the first start after an install or update, and the player's package build
runs it ([Building on the device](#building-on-the-device-experimental)); this section covers
building it and putting it in the APK.

1. Build and stage it on the PC, outside the repository. The inputs are the files that
   `PROVENANCE.md` and `android/toolchain/sysroot-inputs.json` pin: the LLVM, make and CPython
   tarballs, a bionic clone, and the folder of the other pinned files (`--extra`). With MSYS2
   UCRT64's `bin` on `PATH`:

   ```bash
   python -I tools/android_toolchain.py --llvm-tarball <dl>/llvm-project-23.1.8.src.tar.xz \
     --bionic <bionic clone> --extra <pinned files> \
     --make-tarball <dl>/make-4.4.1.tar.gz \
     --python-tarball <dl>/python-3.15.3-aarch64-linux-android.tar.gz \
     --sh C:/msys64/usr/bin/sh.exe --cmake <sdk>/cmake/4.4.5/bin/cmake.exe \
     --ninja <sdk>/cmake/4.4.5/bin/ninja.exe --work <scratch>/tc-work --out <scratch>/tc-out --jobs 3
   ```

   On Linux x64, omit the Windows `--sh`, `--cmake` and `--ninja` options to use the programs on
   `PATH`. To use LLVM's host compiler, put `LLVM-23.1.8-Linux-X64.tar.xz` and its `.tar.xz.jsonl`
   attestation together in `<dl>` and add `--host-prebuilt <dl>/LLVM-23.1.8-Linux-X64.tar.xz`.
   This needs a recent GitHub CLI with `gh attestation verify` and access to Sigstore's trust roots.
   Keep the LLVM source tarball for TableGen, the runtimes and the device compiler. Windows x64 has
   no matching 23.1.8 release archive. Leave the option out to build from source.

   A source build takes about three hours at `--jobs 3`. Each stage keeps a `.done` stamp, so an
   interrupted build resumes. A later build with the same `--work` runs only the stages that a change
   reaches: a new pin for the sysroot rebuilds the sysroot and what is built against it, not the PC's
   LLVM tools. An updated compiler, CMake, Ninja, Git or shell counts as a change of the stages that
   use it. The table at the top of `tools/android_toolchain.py` lists each stage's inputs. If an input
   changes during a build, a stage that still has to read it stops the build: start it again, finished
   stages are kept. A change to an input that was already read is built by the next run. A `--work`
   folder from before that table is built once more. Switching host compilers rebuilds the host
   and every stage that uses it. After a partial download, replace the file and run the same command.

2. Bundle it with `-Pnk.toolchain=<scratch>/tc-out -Pnk.abis=arm64-v8a` on the Gradle command
   line ([Build](#build)). The app gets `libnk_clang.so`, `libnk_lld.so`, `libnk_ld.so`,
   `libnk_cc.so`, `libnk_make.so`, `libnk_python.so` and CPython's libraries in its native
   library folder, and `assets/toolchain/` with the sysroot, clang's resource files, Python's
   standard library and the notices. Gradle's `stageBuildTree` step adds two more archives
   there, written by `tools/android_toolchain.py --build-tree` from the checkout's tracked files:
   `build-tree.tar` (the project source a package build compiles, under `source/`, with the
   `.nakagawa-install.json` that names its commit; it also carries the files the HLE metadata in
   `tools/hle_registry_meta.py` cites as evidence, because every title build checks that they
   exist) and `sdl3-include.tar` (the SDL3 and SDL3_ttf
   headers of the pinned SDL checkouts). The toolchain is arm64 only, so Gradle refuses it with any other ABI, and also
   refuses a folder without the `toolchain-manifest.json` that staging writes.

Android runs only the `lib*.so` files in an app's native library folder, so each program is
named that way. One launcher (`android/toolchain/nk_ld_launcher.c`) ships under two names and
picks its role from the name it runs under. lld picks its role from its program name, so
`libnk_ld.so` starts `libnk_lld.so` as `ld.lld`. `libnk_cc.so` is the C compiler the build uses:
it starts `libnk_clang.so` as `clang` with the unpacked sysroot, clang's resource folder and
`libnk_ld.so` as its linker, so a Makefile can name it as one program in `CC`.

The app (`NakagawaHost`, with `ToolchainArchive` reading the archives) unpacks
`assets/toolchain/` into `toolchain/` in its files folder: `sysroot/` (clang's `--sysroot`),
`clang-resource/` (its `-resource-dir`), `python/` (Python's standard library), `build-tree/`
and `sdl3-include/`. It sets
`NK_ANDROID_TOOLCHAIN_DIR` to that folder, `PYTHONHOME` to `python/` inside it, and `TMPDIR`
to the app's cache folder (clang's temporary files), and every program the app starts inherits
them. It sets them only once the unpack is complete: after a failed one they are absent, and a
consumer must read that as "no usable toolchain", not guess the folder. The unpack (about 5,500
files) runs on a worker thread, once per process, on the first start after an install or update.
Meanwhile the launcher shows the files done of the total, and the player starts once the unpack
is complete. Before the player starts, the launcher sets the variables and applies them to the
player library's own C library too (`nativeImportEnvironment`), which is a separate one when an
arm64 player runs under an ARM translation layer; the programs the player starts then inherit
them on either kind of device.

A failed unpack deletes what it had written and shows its reason, a note that building on the
device is unavailable until an unpack succeeds, and two buttons: **Try again**, and **Continue
without the build tools**, which starts the player with the three variables unset (logged as
`TOOLCHAIN_UNPACK_SKIPPED`). A touch presses either button; the arrow keys, Tab or a
controller's D-pad move between them, and Enter or the A button presses the focused one. A file
lock keeps a second process from unpacking at once, and every file is synced before the stamp
that marks the unpack complete is written last; a failed, skipped or interrupted unpack leaves
no stamp, so the next start unpacks again. The title
process never unpacks the toolchain: it sets the variables only when a complete unpack is
already there. The unpacker takes only folders and regular files, and refuses links, paths that
leave the folder, a name that comes twice, damaged headers, archives that end early and data after
an archive's end. One archive may hold at most 65,536 files and folders, 256 MiB in one file and
1 GiB in all (`ToolchainArchive`). Each archive is read through and checked once before anything is
written.

### Building on the device (Experimental)

With a complete toolchain unpack, BUILD PACKAGE on the device runs the same package route a PC
runs: the player starts the unpacked `source/tools/nk_cli.py build-package` with `libnk_python.so`,
and hands it `CC` (`libnk_cc.so`), `NK_MAKE` (`libnk_make.so`), `ANDROID_SDL3_INCLUDE` and
`ANDROID_SDL3_TTF_INCLUDE` (`sdl3-include/`) and `ANDROID_SDL3_LIBDIR` (the native library folder,
which holds `libSDL3.so`). `nk_cli.py` sees `sys.platform == "android"` and builds for the
`android` target straight into `packages/<disc>` of the app's files folder, which the player then
imports and starts as it does a package built on a PC. The progress, cancel, build queue and the
kept previous package (a failed or cancelled build leaves the old package as it was) are the
PC's. The build card's title says the build runs on this device and is Experimental, and its notes
name the device and give no duration.

`package_builder_build_available_here` (`src/player/package_builder.c`) says whether every piece
is there: every program above in the native library folder, and in the unpack the build tree's
`nk_cli.py`, both header folders (`SDL3_ttf/SDL_textengine.h` among them), the sysroot, clang's
resource folder and Python's library. The answer is kept once it is found, as the unpack ends before
the player starts. When the app's own library folder can't be found, the answer is no, and the player
looks again the next time a screen asks. Every Android screen that offers a build asks `title_page_can_build_here`, which
offers one only then (`package_builder_can_build_on`; a PC simulating an Android screen never
does). Without them (the default APK, a skipped or failed unpack), the device offers no
build and says to build the package on a PC instead, as
[#4869](https://github.com/Jstar269/nakagawa-recomp/issues/4869) made it
([Build the package on the PC](#build-the-package-on-the-pc-experimental)). With them, the
device also checks its packages' age against its own build tree, as a PC does against its
checkout: a package that an older version built (a PC-built one from another commit among them)
offers **Rebuild**, and still plays. A desktop has no bundled tool folder and is unchanged.

The build uses the job count the planner picks from the device's processors and free memory, as on
a PC. One measurement, on a Retroid Pocket handheld (Android 16, 8 cores, 7.4 GB of memory, on USB
power), with build speed **Balanced**: God of War: Chains of Olympus built from its disc image in
14 minutes 43 seconds with two compilers at once. In the last quarter of the compile, where it
was sampled, one compiler used up to about 340 MB; the app and its build stayed under 1 GB
together throughout, and the processor between 52 and 61 °C. Two builds of the same
disc on the device gave the same bytes. Other devices, speeds and titles are not measured.

## Storage

The player's data, settings, caches, logs and saves are in `Nakagawa/` in the app's private
files folder (`NK_ANDROID_DATA_DIR`, set by the activities), the folder name every host uses. The files the APK bundles (`assets/`
with the UI fonts and the runtime's VFPU lookup tables in `assets/vfpu/`, `font/` with the project's
replacement PSP fonts, `demos/` with the showcase demos, `titles/` with the `nk.titles` images) are
unpacked into the files folder itself on the first start after an install or update, and it is
the working directory: SDL resolves a relative path against that folder, so `SDL_GetBasePath()`
(`./` on Android) finds them, and the launcher finds `demos/` there as the desktop player finds
it beside its program.

The project fonts are the 18 PGFs `make project-fonts` generates (`mk/housekeeping.mk`), each
with its licence text (`<name>-OFL.txt`) and manifest (`<name>.json`), as the desktop player ships
them ([`font/README.md`](../font/README.md)). The Gradle build runs that target itself
(`generateProjectFonts`), so it needs GNU Make and the Python the repository uses: `mingw32-make`
and `python` on Windows, `make` and `python3` elsewhere, or the programs `-Pnk.make=` and
`-Pnk.python=` name. A title launch names `<files>/font` as `SR_FONTDIR` when its data folder holds
no `font/` (`nk_launch_project_font_root`, #4012), a title started straight through
`TitleActivity` gets the same folder, and the title page's font check reads it too, so a game the
user has not imported their PSP's fonts for draws its text with these stand-ins.

The unpack deletes its old stamp first, then each bundled folder before it copies the new one, and
writes its stamp last, so an interrupted one is done again on the next start. It is not atomic: until then a demo
package can be incomplete, never a mix of two builds. The launcher's check of each package (every
file it lists, by digest) leaves such a package out of the library and logs which file did not
match. A `demos/` or `titles/` folder an earlier APK unpacked is deleted when the installed APK
carries none, so an update to the launcher-only APK leaves no old demo listed. The copy runs on
the first start's main thread before the launcher shows: about 7.5 s in the emulator under ARM
translation, with no "isn't responding" dialog; on a device it is not yet measured.

### Picked discs and fonts

For a picked `.iso`, the app asks Android to keep read access if the provider allows random reads.
The library stores a key derived from the document address. The address stays in private app settings.
The launcher and game open the document by that key. A build on the device can inherit the open file.
If the image moves or access ends, choose the image again. If its SD card is out, put it back.
Android can report a missing card separately for its external storage provider. Other providers may
give the same error for a moved file and unavailable storage. A cloud provider may download the file.

Other formats and providers that cannot keep read access or seek use the checked copy.
The launcher uses the provider's display name and checks its declared length when available.
The disc wizard and the library's disc picker show the same copy and
local write-check progress. In the library, use **Choose a disc image**: the button when it is empty, or the line on the
**Add a disc image you own** card when it already lists games.

**Choose font files** takes several documents in one pick, at most 64; a larger pick is refused
whole, by its count, before anything is copied. Each picked PGF is copied to the launcher's own
folder and passed to the font cache as one file. A pick of several documents is checked before
any of them is imported: documents that name the same font (two `ltn0.pgf`, or two files for
the same generic slot) are all left out, as a folder holding them is, and the others are then
imported. The import copies each document again, and a document is imported only as what its
check found: one whose second copy names another slot or Latin index, by its bytes or by its
name, or names no slot, or is refused by the reader, is not imported and says that it changed.
Such a document is a failure, never left out, and the message is a warning. The message counts the fonts imported and names
each document that should have been imported and was not, with its reason, by the provider's
display name when the provider gave one. A font the reader refuses, such as a truncated file,
is such a failure whatever its name. A font the reader accepts that is not one of the eighteen
game fonts, and a PSP's `arib.pgf`, are named as left out and are not failures. If another font
change holds the cache, the operation
reports that it is busy and can be retried. On a device this pick is not yet measured: the
checks are host tests of the same code.

A copied disc stays pending until the library saves the title. Refusing the disc or leaving
the setup disc flow clears the pending copy. Startup and the next disc import recover an
interrupted copy. A disc already saved in the library keeps its copy. Title removal lists any
imported copy it will reclaim, by its write record, its identity and its size. Before it deletes the copy, the
removal's worker reads all of it once and checks it against the record. Files without a matching record stay in
place. A declined copy is checked and deleted on a worker too; closing the launcher waits at most ten seconds for
it, and then the next startup recovers it. A removal that deletes an imported copy waits for that worker before it
deletes anything, and cannot start while a picked disc is still being copied.

SDL can stop the copy between stream reads. It offers no way to interrupt a provider call
already in progress, so closing the launcher detaches a worker still in such a call and records
`DISC_IMPORT_FAILED` in the player log. If the provider returns, the worker rolls back its
pending disc copy. If the process exits first, the next startup recovers it. A provider still
holding the import lock can refuse another disc import until its call returns or the process exits.

### Copying saves out

**Saves > Copy to a folder** (#4495) writes the ZIP into the app's private cache first, with the refusals and
the stick lock of **Back up saves** (`player_app_prepare_save_copy`), so a game that starts later cannot change
it. `LauncherActivity.SaveCopy` then copies that file on a worker through the picked tree. It keeps no record,
takes no lasting grant, and never deletes or replaces a document. The private ZIP is deleted when the copy ends,
or by the next copy if the app was closed first.

The storage framework has no way to create a document only if its name is free, or to keep other apps out
(#4646), so the copy checks instead: the folder is new and lists empty; the provider returned exactly the names
asked for; before writing and again at the end the folder lists that one document, by its ID, and nothing else;
and its size and SHA-256 match what was written. The file is synced before it is read back, and a sync that
fails ends the copy, because the read back can come from memory; only a provider's pipe, which cannot be synced,
relies on the read back alone. Any difference ends the copy with a sentence on the page. What
remains: an app that writes into the very document Nakagawa is writing can have its bytes overwritten, which
the comparison reports, and nothing notices a change made after the last check.

The checks run against documents in memory (`tools/test_android_build.py`). On a device this is `NOT_RUN`.

## Permissions (#5103)

The app asks Android for a permission at the moment the feature that needs it starts, says why in one sentence
first, and keeps working when the answer is no
([#5103](https://github.com/Jstar269/nakagawa-recomp/issues/5103)). It asks for no all-files storage access (the
system file picker needs none), no location and no Wi-Fi scanning. `tools.test_android_build.AndroidPermissionTests`
checks the list below, where each one is asked for, and what a refusal leaves working.

| Permission | What uses it | When Android asks | If it is refused |
| --- | --- | --- | --- |
| `INTERNET` | Online play ([above](#online-play-experimental)), Local play, and the launcher's own requests: the update check and download, news, cover art and the cheat database | Never: granted at install | Not applicable |
| `REQUEST_INSTALL_PACKAGES` | **Settings > Updates**: **Install** hands the checked download to Android's installer (`AppUpdate`) | At the first **Install**, on Android's own page for apps that may install others | The update isn't installed. The download stays, and the page says what to do |
| `ACCESS_NETWORK_STATE` | **Settings > Updates**: whether the connection may charge for data (`AppUpdate.connectionMayCharge`), so **Download** asks first there | Never: granted at install | Not applicable; when Android can't say, **Download** asks |
| `FOREGROUND_SERVICE`, `FOREGROUND_SERVICE_DATA_SYNC`, `WAKE_LOCK` | `BuildService`, while a package build runs on the device | Never: granted at install | Not applicable |
| `POST_NOTIFICATIONS` | `BuildService`'s notification: the game's title and the build's percent | Android 13 and later, when a build on the device starts (not on its later progress) | The build runs as before; Android lists the service in its task manager instead of showing the notification |
| `ACCESS_LOCAL_NETWORK` | Local play's sockets, in the launcher and in `:title`, and Online play's when its server is on the home network | Android 17 and later, at **Find rooms**, **Show room** or Local play's **TURN ON**, or Online play's for such a server | The card says Nearby devices is needed. Local play or Online play stays on, and its row in Settings > Online and developer says it can't connect until Nearby devices is allowed; so do the Online play page and the page of a running game that hosts a room |

The sentence and Android's prompt come together: **Continue** shows the prompt, **Not now** shows nothing. One
sentence shows at a time, and **Not now** (or closing the sentence) holds until the app is started again
(`LauncherActivity.showsSentence`). After that, the launcher shows the sentence again only while Android would still
show its prompt: after a second refusal Android answers no by itself, and the app does not ask again
(`LauncherActivity.shouldAsk`). The answer is changed in Android's settings for the app.

Only an answer counts. Android's prompt closed without one, for example with Back, comes back the next time the
feature needs the permission ([#5903](https://github.com/Jstar269/nakagawa-recomp/issues/5903)). Android reports a
closed prompt as refused, so the launcher compares `shouldShowRequestPermissionRationale` from before and after:
false both times means that no choice was made, and an empty result means that the request was interrupted
(`LauncherActivity.answered`). A permission that Android blocks without a prompt looks the same, so there the
sentence shows once each time the feature needs it.

**A build on the device.** The build is a child process of the launcher's process (`nk_platform_spawn_tool`). With
the screen off or another app in front, Android may freeze or end that process, and the processor sleeps. While a
build runs, `BuildService` keeps it going: a foreground service of type `dataSync`, whose uses Android lists
include local file processing, holding a partial wake lock. The player tells it when a build starts, moves and
ends (`player_host_build_state`, from `package_builder_host_state` in the frame loop, only when something changed).
While the launcher is paused, SDL's thread waits and the notification keeps the last percent it was given, so the
service also reads the build process's `/proc/<id>/stat` every 5 seconds and ends, with a "The build has ended"
notification, once that process has exited. Android 15 and later give a `dataSync` service 6 hours in 24 while
the app is in the background; the count starts again when Nakagawa comes to the front, and at the limit the
service stops and the build goes on as an ordinary background process. On `main` the player refuses a package
build on Android (`title_page_can_build_here`), so nothing starts the service until the on-device build of
[#4900](https://github.com/Jstar269/nakagawa-recomp/issues/4900) offers one.

**Local play.** Local play opens plain TCP sockets by IPv4 address on the home network: the host binds the
address its card names (`src/core/nk_adhoc_lan_host.c`) and the others connect to it by that address.
[Finding rooms](ONLINE_FEATURES.md#local-play) uses IPv4 UDP broadcast and unicast replies, without a
Wi-Fi API, scan or multicast. So it needs no `NEARBY_WIFI_DEVICES`, which Android requires only for
Wi-Fi APIs such as a local hotspot, Wi-Fi Direct, Wi-Fi Aware and scans, no `CHANGE_WIFI_MULTICAST_STATE`, and no
location. On Android 11 to 16, `INTERNET` covers it. Android 17 adds
[local network protection](https://developer.android.com/privacy-and-security/local-network-permission): for an
app that targets API 37, as this one does, every TCP and UDP connection to a private, link-local or CGNAT address
over Wi-Fi or Ethernet, native sockets included, fails (a TCP connect times out) unless the user allows
`ACCESS_LOCAL_NETWORK`, in the Nearby devices group. The permission is the whole app's, so the prompt the launcher
shows at **TURN ON** also covers the game in `:title`. A player who already allowed another Nearby devices
permission is not asked again.

**An Online play server on the home network** is blocked the same way, so Online play's **TURN ON** asks too when the
server's text shows it is there (`player_app_uses_local_network`): a private, link-local or carrier-grade NAT IPv4
address, a name that ends in `.local`, or a name without a dot. Any other name that your own router points at a
home-network address isn't recognized, because the launcher looks up no name: use the address instead. A server
behind a VPN can have such an address too. Android doesn't block that connection, but the text can't show it, so the
launcher asks there as well and says only that Online play *may* not reach the server.

The launcher's own requests, the update check, news, cover art and the cheat database among them, go over the system's
HTTPS client (`HttpsGet`), each only once the player chooses it or turned it on
([#5102](https://github.com/Jstar269/nakagawa-recomp/issues/5102)). Vibration and Wi-Fi multicast, which #5103 also
names, are not declared: nothing uses them yet, and vibration belongs with a rumble feature, which no platform has.

### Updates on a phone (Experimental)

To test [#5102](https://github.com/Jstar269/Nakagawa-Recomp/issues/5102), use an ARM64 phone with an older
release that has this updater and both update keys. Note the version, library, saves and a setting first.

1. Leave **Check at start** off. In **Settings > Updates**, choose **Check for updates**. Expect the latest
   full release on GitHub, with no APK download or install prompt.
2. On a metered connection, choose **Download**, then **Cancel**. No file should arrive. Choose **Download**
   again and confirm. Look for the signed checksum match and the Experimental label.
3. Choose **Install**. The APK must have the same app ID and signing certificate as this copy. A release
   cannot update a debug copy signed with another key. Never uninstall to get past a refusal.
4. With **Install unknown apps** off for Nakagawa, leave it off and go back. The old version should still
   run. To try again, choose **Install**, allow this source, return and choose **Install** again.
   If Android closed the app, reopen it and repeat Check and Download.
5. Cancel Android's prompt. Expect **Install** again without a new download. Choose it and confirm on
   Android's prompt. Reopen Nakagawa and check the new version, library, saves and setting.

## What the device and the stores read

`tools.test_android_build.AndroidDeviceFacingResourceTests` checks each of these.

- **Icon.** `android:icon` is `res/mipmap-anydpi/ic_launcher.xml`, an adaptive icon: the mark of
  `docs/images/brand/nakagawa-mark-dark.svg` (`res/drawable/ic_launcher_foreground.xml`, 48 dp
  inside the 66 dp safe zone every launcher mask keeps) on the Windows icon's ink colour, and the
  same mark as the monochrome layer Android 13 and later draw as a themed icon. With minSdk 30
  every device draws the adaptive icon, so there are no density PNGs. Android 12 and later show
  it on the splash screen too.
- **Backup.** `allowBackup="false"` stops cloud backup, and `android:dataExtractionRules`
  (`res/xml/data_extraction_rules.xml`) excludes all of the app's files, its device-protected
  files and its external files from both cloud backup and device-to-device transfer, which
  `allowBackup` alone does not stop on every device. The files hold the user's discs, packages
  and saves.
- **Game Mode.** `res/xml/game_mode_config.xml` declares no battery or performance mode and
  allows neither downscaling nor a frame-rate override (owner decision, 2026-12-08). Changing
  that is a change to that one file.
- **Vulkan 1.1 is required.** `uses-feature android.hardware.vulkan.version` is `0x401000`
  (Vulkan 1.1.0 in `VkPhysicalDeviceProperties::apiVersion`'s encoding) with
  `android:required="true"`. The game presenter creates a Vulkan 1.1 instance
  (`src/rt/gpu_sdl3vk/sdl3vk.c`) and its shaders are SPIR-V 1.3 (`tools/shader_embed.py`), and
  outside Windows `gui_init` (`src/rt/gui.c`) has no other presenter. Without Vulkan 1.1 the
  launcher, drawn by SDL's renderer, still opens, but a game it starts stops before it runs, named
  `window-unavailable` ([`FAILURE_CODES.md`](FAILURE_CODES.md)). `LauncherActivity` asks Android for
  the feature (`NK_ANDROID_VULKAN_1_1`), so the game's page and that stop's card can say that the
  device has no Vulkan 1.1 (#4872); a title started straight through
  `TitleActivity`, without the launcher's `SR_WINDOW_REQUIRED=1`, runs with no picture. Android does
  not check `uses-feature` when an APK is installed directly; a store that filters by features,
  such as Google Play, does not offer the app to a device without hardware Vulkan 1.1. No
  `vulkan.level` is declared, because the presenter checks for each optional device feature it
  uses.
- **Store texts and images.** `fastlane/metadata/android/en-US/` is the layout F-Droid and
  fastlane read: `title.txt`, `short_description.txt` (80 characters at most),
  `full_description.txt` (4000), one `changelogs/<versionCode>.txt` per release (500;
  `changelogs/100999.txt` is 0.1.0's, the versionCode the release scheme of
  [#4017](https://github.com/Jstar269/Nakagawa-Recomp/issues/4017) gives it), and
  `images/icon.png` (512 px, drawn by `tools/make_app_icon.py` as the Windows icon is) and
  `images/featureGraphic.png` (1024 x 500, the mark and the wordmark of
  the website's share card before v0.1.0).

## Limits

The input row describes the default layout. The input profile also accepts `touch_sideways` and
`touch_upright` in each mapping (#6169). Each entry holds the button number, its centre in thousandths
of the safe pad area and its size as a percentage (60 to 150). Older builds ignore these lists and
drop them if they save. The editor, drawing and touch input use `nk_touch_layout_zones` to fit each
change around Pause. In portrait the pad area is below the picture.

| Area | Status |
| --- | --- |
| Launcher library | An APK built with `nk.demos` lists the showcase demos and Play starts them from the files folder: checked on the PC against the same packages, and in the emulator under ARM translation, where both start, run and return to their detail page with exit code 0 ([Run in the emulator](#run-in-the-emulator)); no device has run it. Such an APK is for local use only until it is audited for build paths ([Build](#build)); its demo packages carry none, and the trimmed packages have not run in the emulator. Other bundled titles (`nk.titles`) are not listed; they start from `adb` (above). |
| Disc import | The app reads a seekable ISO in place with lasting read access. Otherwise a background copy checks the provider's length when available and checks the local write against the bytes received. See [Picked discs and fonts](#picked-discs-and-fonts) for cancellation, recovery and removal. The Android picker round trip has not been run on a device. |
| Packages from a PC | Experimental: `nk_cli.py build-package --target android` builds the selected arm64 package on a PC into an export folder laid out as the app's inbox ([above](#build-the-package-on-the-pc-experimental)); four retail games built this way have been imported on one phone and reached their first screens; none was played beyond those screens in that test. On a Retroid Pocket, Tennis switched between both builds and shared a save, but Ace slowed down in rallies. **IMPORT AND PLAY** is offered for a matching library disc without the selected build. Disc setup remains a separate step. |
| Android TV | The app has an entry with its own banner for the TV's home screen; the same entry stays the phone's. The app doesn't ask for a touch screen, but it needs a 64-bit system with Vulkan 1.1, which many TVs don't have. Nobody has run it on a TV or on a TV emulator yet: the entry, moving through every screen with a remote and a controller, and the edges of the picture are still to be checked ([#3897](https://github.com/Jstar269/nakagawa-recomp/issues/3897)). |
| Building on the device | Experimental. The compiler, Make and Python it needs are not in the default APK; an APK built with `-Pnk.toolchain` bundles them for arm64-v8a and builds the package on the device ([Building on the device](#building-on-the-device-experimental)). One title was measured on one handheld; other devices, speeds and titles are not measured. |
| Lifecycle | The presenter replaces a lost Vulkan surface: when Android destroys the window surface it makes a new surface and swapchain for the same window, and while the title is in the background it holds frames back instead of turning the renderer terminal. Checked by host selftests on Windows and Linux, and in the emulator with an earlier revision of the change ([#3144](https://github.com/Jstar269/nakagawa-recomp/pull/3144); its final revision, with the pause-menu fix, did not run there) (`nk.demos` APK under ARM translation, software GPU; no device): after Home and a return to the title's own task (Recents, or `am start` of `TitleActivity`), and after screen off and on, the picture comes back with one replacement line each time, where the build before this change went terminal (`swapchain acquire failed`) and stayed black. Reopening the app from its launcher icon after Home starts a second launcher instance and leaves the title stopped in the background. Rotation resizes the same surface and does not use this path. While the app is in the background the scheduler holds the game: no guest time, VBLANK or alarm passes for the time away, its sound is held once, and a pause menu left open stays open on return. The same holds during text entry or a dialog, and when the background and return events come in one event poll or in two, with SDL holding its event pump until the return. SDL sends these events to event watches only and queues none, so the window's watch takes them ([#5929](https://github.com/Jstar269/nakagawa-recomp/issues/5929)). Closing the title while it is in the background ends the hold, and the game gets its usual time to finish. Losing focus alone does not pause the game. Checked by host selftests only; the scheduler's background hold has not run on a device. |
| Input | SDL gamepads reach the runtime's ordinary input path. The game window draws an on-screen touch pad (#4211) unless a controller is in use: L and R in the top corners (on a tablet lower, at the sides) with Pause between them, the D-pad and the stick on the left, the face buttons on the right, Select and Start at the bottom, kept out of a display cutout and the system's gesture strips (SDL's safe area). Notes, the speed readout and the warnings then stand beside the zones instead of in their corners; when no place is free, a note lies over the picture's top middle. The drawn zones are the zones fingers press, from one table (`nk_touch_zones` in `src/core/nk_input_profile.h`). Its size is the screen's height, held between 56 and 72 mm on the glass (#5859): the display's scale, SDL's `densityDpi / 160`, times 160 pixels per inch gives the millimetres, and a scale no screen has leaves the screen's share. On a higher screen the pad sits low at the side edges, and from 600 dp on Pause is beside L. The stick is centred where a finger lands in or near its zone and follows a finger past its rim, and is drawn there until the finger lifts; a finger lets go of a button 0.03 pad heights outside its edge, short of the next zone (#5858). With a game controller open, what was used last decides (#5860): connecting it, a button, a trigger or its stick past the dead zone hides the pad, and a finger on the pad lets go; a touch shows the pad again and presses nothing itself. A stick that drifts, or that something holds where it was at that touch, does not hide it. Losing the controller pauses the game only while it was the one in use, and the pad is back once the last controller disconnects. A keyboard with arrow keys or a TV remote, which SDL opens on Android as a gamepad, does not count: the runtime counts a gamepad as a game controller only when it has a stick (two axes) or a hat, SDL's own test for a device that is a controller, so with one the pad stays; it also hides while the pause overlay or the game's on-screen keyboard has the input; `SR_TOUCH_PAD=0` turns it off, touch and drawing both. The host touch and in-game UI selftests cover the pad. Device testing is pending. |
| Video | The FFmpeg H.264 subset builds for Android; it has not been run on a device. |
| Devices | The showcase APK results above are from the emulator. Four retail games have started from unchanged PC exports on one phone and reached their first screens ([what was seen](#build-the-package-on-the-pc-experimental)); none was played beyond those screens in that test, so gameplay from an unchanged PC export remains unverified, and the one title screen measured drew 11.6 frames per second. Earlier retail runs on a handheld were made under other conditions (same section). The native test set has run on one physical arm64 Android 16 handheld ([Native tests on a device](#native-tests-on-a-device)). Memory and API floors have not been measured. |

<!-- issue-links: #360 -->
