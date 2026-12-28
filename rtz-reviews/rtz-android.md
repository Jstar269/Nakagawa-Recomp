# Review: rtz-android-20261228 977b934ae3fa

Head `977b934ae3fa` of `claude/rtz-android-20261228`, on main `26371af4ca8b`. Host: Linux x86-64, GCC, JDK, no SDL3, no Android SDK. Everything said here about Android itself is read from the source, not measured on a device.

One finding blocks: the run log's new limit throws away the player's own problem marks, which main has promised to keep since #6149. The repair is one string in one line, and it was tested here. Nothing else found would do harm if landed.

## Verdicts

| Commit | Issue | Verdict | Why |
| --- | --- | --- | --- |
| `a59494228` | #5211 | APPROVE | A cancel or Go offline frees the caller at once in both places the network can hold it, and nothing native or Java is used after the close. |
| `2cd13880d` | #5102 | APPROVE | Removal at start deletes only files whose whole name is this project's Android APK name with a version not above the running one, in the app's private folder. |
| `362e8a06f` | #6103 | APPROVE | The two new entries are private like the first, and only a device that already had one fixed landscape gets one of them. |
| `3e472c51a` | #3750 | CHANGES | It keeps event lines but not `SR_MARK: ` lines, so problem marks in a long run are lost (B1). The rest of the trim is right. |
| `b777ac108` | #5109 | APPROVE | The new defaults apply only when the system says the settings or controls file is missing; an existing file keeps its values. |
| `d35fe62bf` | #5103 | APPROVE | Download asks when Android says metered or can't answer; no answer is remembered, so each later press asks again. |
| `5f0eb62c0` | #5103 | APPROVE | The question has its own button, so its first second starts anew; the mutant that shares the button is killed. |
| `0ea56f6f3`, `56861e5f0` (merges) | #5102 | CHANGES | Every text clash is joined correctly, but `56861e5f0` brought in #6149's problem marks without telling the trim about them (B1, the same repair). |

## Checks

| Check | Result |
| --- | --- |
| `python3 -m unittest tools.test_android_build` | PASS, 281 tests, 8 skipped |
| `python3 -m unittest tools.test_platform_seam` | PASS, 14 tests |
| `python3 -m unittest tools.test_failure_codes tools.test_native_host_backends tools.test_lint_docs` | PASS, 199 tests, 3 skipped |
| `tests/native/test_player_ui.py`: FinalButton, PlayerUiId, ErrorCode, DesignToken, StringSource and UpdateReport classes | PASS, 35 tests |
| `test_update_check` (its recipe in `mk/native_ui_tests.mk`) | PASS, 1 case skipped (exit 77) |
| `player-state-test-bin`, then `test_player_state` | PASS, 14 cases NOT_RUN on this host (exit 77) |
| `nk-ui-player-screens-selftest` | PASS |
| `gcc -std=c99 -Wall -Wextra -Werror -fsyntax-only -D__ANDROID__` on `package_builder.c`, `update_check.c`, `input_settings.c`, `player_state.c`, `scr_settings.c` | PASS |
| `ruff check tools tests`, `python3 tools/lint_docs.py` | PASS |
| Problem marks in a long run log, shipped pump and then the launcher's own keep | FAIL, 5 of 20 left (B1) |
| The same with the proposed repair | PASS, 20 of 20 |
| `git merge-tree` with `origin/claude/next-pr-20261228` at `c3b6fc699` | The author's six clashes and no other |
| That join, resolved as the author says: `tools.test_android_build`, `tools.test_platform_seam` | PASS, 296 tests (8 skipped) and 14 tests |

## Blocking findings

### B1. Problem marks in a long Android run are lost, and the kept log miscounts them (`3e472c51a`, joined with #6149 by `56861e5f0`)

**Input.** An Android game prints more than 17 MiB. During the run the player uses **Mark a problem here** in the pause menu. Measured with the shipped output pump and then `nk_launch_keep_run_log_in`: a log of 69,011,666 bytes with 20 `SR_MARK: ` lines spread evenly.

**Wrong result.** The kept log holds 5 of the 20 marks. Its own line says "problem marks in the cut part: 1; the last 1 are kept here", where 16 is right. The other 15 were in blocks that `android_run_log_trim` gave back, and nothing says that they are missing. The problem report lists marks from this log, so it leaves them out too.

**Why.** `android_run_log_mark_events` (`src/core/nk_platform_posix.c:4052`) keeps only blocks with `BOOT_EVENT` or `SEMANTIC_BOUNDARY: `. That was complete when the commit was written. #6149 then added `launch_run_log_read_marks` (`src/core/nk_launch.c:4486`), which reads the part before the last 16 MiB for `SR_MARK: ` lines. `docs/DEBUGGING.md` promises that the last 64 marks from before the kept part stay at the log's top, after a line that counts them. The merge had no text clash here, so nothing pointed at it.

**Repair.** `src/core/nk_platform_posix.c:4052`:

```c
static const char *const marks[] = { "BOOT_EVENT", "SEMANTIC_BOUNDARY: ", "SR_MARK: " };
```

With it, all 20 marks are in the kept log and the count says 16. The comment at line 4033 and `docs/RUNTIME_PACKAGING_ARCHITECTURE.md:757` should name the marks as well.

**Regression test.** In `AndroidRunLogBoundTests` (`tools/test_android_build.py`), let the probe also print `SR_MARK: problem=other n=%ld` at `i % every == every / 3`, add the same line to `_whole`, and count lines that start with `SR_MARK: ` in `_taken`. Tried here: `test_a_long_run_gives_its_middle_back_but_no_event` fails without the repair, and all five tests pass with it.

## Non-blocking findings

1. **A broken punch is skipped, not failed** (`3e472c51a`, `tools/test_android_build.py:6387`). `_run` skips the test whenever the pump says `NK_RUN_LOG_STOPPED`. With `NK_FALLOC_FL_KEEP_SIZE` taken out of the call, Linux refuses every punch, no log on a device would be trimmed any more, and the class still ends in `OK (skipped=2)`. Test the folder first with a punch of the test's own, and skip only when that one is refused.
2. **An interrupted download's `.part` file is never cleared** (`2cd13880d`). Android can end a player in the background during a download. `<name>.apk.part` (`src/player/package_builder.c:2924`) then stays: the next download of the same version overwrites it, but after a newer version nothing does, and `find_installed_apk` passes it over (`src/player/update_check.c:1957`). The commit's own reason applies: nobody else can clear that folder. No download runs at that point of the start, so the same name with `.part` can go under the same version rule.
3. **Marks share the event limit** (`3e472c51a`). After 1024 blocks with event lines, later blocks are given back whatever they hold, marks included. A game that floods `BOOT_EVENT` lines still loses marks after B1's repair. The system log says so once. Not counting blocks with a mark would close it, since a person makes few of them.
4. **An interrupt is swallowed** (`a59494228`, `HttpsGet.java:124` and `:145`). An interrupted wait reports "no answer" and clears the thread's flag; the network thread can still set `status` to 200 later (seen here 500 ms later). The only caller is a native thread that nobody interrupts, and it closes at once, so nothing goes wrong today. `Thread.currentThread().interrupt()` in those two handlers would be the usual form.
5. **Threads on a dead network** (`a59494228`). With a connection that ignores `disconnect()`, 20 canceled requests left 20 waiting threads. On a device each should end with its connect or read timeout (15 s for each address, 30 s for a read), and the update page runs one job at a time, so the number stays small. They are daemon threads and hold no native memory. Worth one look in the device test: cancel and retry ten times on a stalled network.
6. **"About 21 MiB at most" assumes 4 KiB blocks** (`3e472c51a`). Where the file system's blocks are 16 KiB, a kept 4 KiB block keeps its whole 16 KiB. The worst case, a flood of events, is then nearer 33 MiB. Computed, not measured.
7. **The launcher reads the zeros too.** At the end of a run it walks the log's full length (`player_read_boot_events`, then `launch_run_log_read_marks`), so a log of several GB in length still takes time although it takes 21 MiB of storage. This is not new: before, those bytes were real. No zeros reach a parser as text: each reader drops a line with a zero byte in it.
8. **A device with leanback and a touch screen counts as a TV** (`b777ac108`): Large text, and no touch pad until it is turned on in Controls. An unusual device, and the setting is there.

## What was tried and held

- **Hosts and redirects.** Java follows no redirect and opens only `https`; cleartext is off in the manifest. Each hop goes through `http_open_hops`, which checks the host again and looks at Go offline and the cancel before it connects. A Location too long to keep counts as none and is refused.
- **What is installed.** The digest comes from the release's checksum file after both signatures. `AppUpdate` hashes the bytes while it writes them into the installer session, and commits only on a match, so a file swapped between the check and the install is refused. The session names this package, the certificate must be the installed copy's (all signers, in order), and Android refuses another package or an older version code. A download that is too short, too long or has the wrong checksum is discarded.
- **Where it is stored.** `downloads` is in the app's internal files folder. Other apps can't write there.
- **Removal at start.** Only a regular file directly in `downloads` whose name, rebuilt from its version, matches exactly. A version above the running one stays; so does everything when the running version can't be compared. No path from outside gets in.
- **Other apps.** All three title entries and the status receiver are not exported and have no intent filter; the debug manifest still exports only the first, behind `DUMP`. There is no FileProvider. The status intent is explicit, and the receiver takes only the active session.
- **Consent and privacy.** Every feature that gained a client on Android is off by default. The request carries the player's name and version, and no identifier. `ACCESS_NETWORK_STATE` is used for one yes-or-no answer, which is not sent or stored.
- **Lifetime.** The buffer and the request are global references until the close. A late read writes into an array Java still holds, and no result reaches a canceled request, because the cancel is checked before and after each read. The host test runs with `-Xcheck:jni`.
- **Trim.** The range is aligned, the length is kept, offsets are 64-bit, and the app builds only 64-bit ABIs. The last 16 MiB are measured from the file's size at that moment, so they are never touched. A short log is left as it is. A refusal stops the file with a line that says so.
- **Direction.** A phone, a tablet, a foldable and any device with a doubt keep the sensor's entry. The joined `configChanges` match on all three entries, and a test holds them equal.

## Mutants

19 mutants in scratch copies: 17 killed, 2 survived.

| Commit | Mutant | Result |
| --- | --- | --- |
| `a59494228` | `close()` never releases the connection | killed |
| `a59494228` | `send()` no longer stops when the request was closed before it was sent | **survived** |
| `a59494228` | a stalled read never asks for the cancel | killed |
| `a59494228` | `close()` waits for the network | killed |
| `2cd13880d` | the whole-name comparison dropped | killed |
| `2cd13880d` | a newer APK removed too | killed |
| `2cd13880d` | only the first signer compared | killed |
| `362e8a06f` | the reverse entry answers the plain one | killed |
| `362e8a06f` | a new entry exported | killed |
| `3e472c51a` | the punch without `KEEP_SIZE` | **survived**, as a skip (finding 1) |
| `3e472c51a` | the newline before an event not kept | killed |
| `3e472c51a` | the tail 64 KiB too short | killed |
| `b777ac108` | Large text only on a TV | killed |
| `b777ac108` | the game is not told that the touch pad is off | killed |
| `b777ac108` | the touch pad back on after an unreadable controls file | killed |
| `d35fe62bf` | an unknown network counts as free | killed |
| `d35fe62bf` | the question stays open when the page is left | killed |
| `d35fe62bf` | the second press asks again | killed |
| `5f0eb62c0` | both pages share one Download button | killed |

The survivor in `send()` (`HttpsGet.java:102`) matters a little: that line keeps a request that was given up right away, by Go offline for example, from being sent at all. A test that closes the request inside the opener and expects no `getResponseCode()` would hold it.

## New player text

New in these commits, for the maintainer's approval:

- "This connection may charge for data. Download the update anyway?", with the buttons Download and Cancel.
- "Android needs your permission before Nakagawa can install its update. Turn it on in the page that opened, then choose Install again. If Nakagawa closes, open it, check for updates and download it again." (The last sentence is new.)
- "Install canceled" (was "Install cancelled").
- In the run log only: "[nakagawa] OUTPUT_STOPPED: this file could not be kept within its size limit (reason); the rest of this run's output is only in the system log".

From #5381, unchanged, and on main only once this lands: "Allow installs first"; "You declined the update on Android's prompt. Nothing was changed. Choose Install to try again."; "Can't update this copy" with its explanation of the signing key; "Android didn't install the update. Nothing was changed. Try again, or get it from the release page."; "Nakagawa's window wasn't open, so Android couldn't ask you. Open Nakagawa and choose Install again."; "The checked download is no longer on this device. Download it again."; "Waiting for Android to install version (version)…"; "Android installed it. If Nakagawa doesn't start again by itself, open it from your device's app list."; and the text after a download that calls installing on Android experimental.

## What a lander must watch

- **B1 first.** It is one line plus its test.
- **Drop `HANDOVER-rtz-android.md`.** The author reports that the publish audit fails on it; not run here.
- **The note's patch is out of date.** The next pull request's head is now `c3b6fc699`, not `0c8378392`. It already has the `TitleLibrary.java` fix and the two test repairs, so `git apply` refuses the whole patch. Still needed after the join: the `src/core/nk_platform_posix.c` part (`android_thread_env` is there twice otherwise, which does not compile), the `JNI_EDETACHED` line and the `"fullUser"` expectation in `tools/test_android_build.py`. With those, all 296 Android tests pass on the joined tree.
- **Stale words after the join.** `TitleActivity.entry`'s comment "turns with the sensor", and the manifest comment above the two new entries, describe `sensorLandscape`; the next pull request makes that entry `fullUser`.
- No other silent clash was found: no player UI ID is used twice in the joined header, and the size of the kept log is still 16 MiB there.
- `0ea56f6f3` alone does not build for Android, as the author says. Squash or land the branch as a whole.
- With a client on Android, the first start's question about newer versions now appears there too. It asks, and is off until answered.
- Provenance stays red until `AppUpdate.java` and `HttpsGet.java` are admitted.

## Not run

- An NDK or Gradle build, any emulator or device, Android's installer prompt, the metered answer, hole punching on a device's own file system.
- `src/player/main.c`, `player_ui_nk.c` and the player window tests (they need SDL3): read, not compiled.
- Windows, macOS, `make contrib-check` as a whole, `native-core-tests` as a whole, markdownlint, Betterleaks, the publish audit.

CHANGES
