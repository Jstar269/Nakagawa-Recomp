# Road to Zero: every open issue checked against today's code

Checked on 28 December 2026 from a cloud session on Linux, against `main` at b11c4be0, pull request #6149 at a056151f and the wave 2 repairs (the parents of `claude/codex-wave2-20261228` at ea9a7416). The list holds the 379 issues that were open at 3:08 PM ET. #6149 has moved to c6338208 since, with a test fix only.

How it was done: each issue was read in full with its comments, and each of its points was looked up in the code. Where the text says a test ran, it ran here. No game disc, PSP, phone, Windows, Vulkan or SDL3 was available. AI agents did the reading, and a second reader tried to prove every close wrong for #6149. Nothing was posted, closed or changed on GitHub.

## 0. This branch

- **Branch:** `claude/rtz-issues-20261228`, from `main` at b11c4be0. No pull request. This file is for the lead sessions only and has to stay out of a landing: every fix is a commit of its own, so take the fixes with `git cherry-pick`.
- **Finished:** the check of all 379 issues (sections 1 to 8).
- **Fixes on this branch:** none yet. In work: #5739, #6094, #1386 and the snapshot part of #308.
- **Not run, for the whole file:** anything that needs a game disc, a PSP, a phone, Windows, Vulkan or the real SDL3.


## 1. What to change before the next landings

**#6149 says "Closes" for four issues that are not finished.** Use "Tracks" for them, or decide each one first:

| Issue | What is still open |
| --- | --- |
| #4577 | The reported case. A package folder that a person copied to the phone still stays in the inbox after the import, and the page no longer says so (ae946f275 took the line out and lists that as a sentence for the owner). Only a copy that the app unpacked itself is removed (`src/core/nk_title_manifest.c:7946`). The comment there still says the page names the size. |
| #5500 | "Done when" asks for a start covered by the lock screen on a device. #5699 ran 81 starts with Home and says `NOT_RUN: the lock screen itself`. #6149 ran no phone. |
| #5583 | The comment of 24 December names `inspect` too. `nk_cli inspect` of a second dump still keeps the first dump's program (`tools/nk_cli.py:5977` calls `_disc_check` without the renewal that `build-package` and `bringup` have). |
| #5839 | All four boxes are done, but Android gets no offer until it has an update check (`src/player/player_state.c:13298`). Tracks, or a word on #5381 that it covers the rest. |

**#6149 finishes five issues that its text does not name**, so GitHub would leave them open. Add "Closes" for #4959, #5894, #5895, #5923 and #5982 (#5982 is the whole of pull request #5985). Two more need one step each:

- #5924: all seven listed points are done, but Settings on Android still offers **Open data folder** and **Open logs** (`src/player/ui/scr_settings.c:588`), and neither can work there. Hide them, then close it.
- #5954: the code and its self-tests are in, but nobody has repeated the match. Name it as Tracks.

**Wave 2 commit 767b43667 says "Fixes #6101".** It adds the developer switch `SR_WAIT_TIMING=1`, which is off by default, and Authentic does not change. It has to say "Tracks", or GitHub closes the issue.

**Wave 2 commits that need a repair first:** 1152c235e (#5042, #5861): `gui_pause_frame` ignores the new "busy" answer, so a changed pause menu can show up to a second late, `sdl3vk_touch_pending()` has no caller, and no test was added. d706588d5 (#5211) adds a second Android download class with the name `HttpsGet` that #5381 already uses, so both can't land as they are.

**Finished work that is in no landing:** 515c5e89b (#4301), 5a698c597 (#326 and #5706), 84e5f1836 (#5989), 8c8ab6d5b and 77f3350d8 (#5987), 1e8aeb614 (Switch server, #5842), and everything in Draft #5845 (#5498, #5730, #5731, #5732, #5734).

## 2. How the 379 fall

| Group | Count | Issues |
| --- | ---: | --- |
| Settled on main, can close now | 2 | #5900, #6133 |
| Close when #6149 lands, checked twice | 75 | #3285, #3294, #3297, #3311, #3404, #4298, #4318, #4417, #4495, #4646, #4757, #4759, #4765, #4766, #4859, #4892, #4917, #4949, #5040, #5063, #5085, #5130, #5166, #5167, #5168, #5380, #5384, #5398, #5399, #5412, #5414, #5417, #5423, #5430, #5435, #5507, #5511, #5513, #5525, #5527, #5532, #5574, #5575, #5589, #5648, #5661, #5662, #5665, #5666, #5668, #5669, #5670, #5671, #5672, #5673, #5674, #5675, #5676, #5687, #5690, #5694, #5695, #5703, #5709, #5710, #5777, #5833, #5856, #5857, #5896, #5902, #5907, #5922, #5938, #5960 |
| Close when #6149 lands, once its text names them | 5 | #4959, #5894, #5895, #5923, #5982 |
| Close with the joint pull request (the lead's list, not checked again here) | 28 | #303, #305, #3406, #3912, #3913, #4161, #4178, #4319, #4645, #4760, #4770, #4872, #4969, #5197, #5326, #5328, #5440, #5776, #5826, #5869, #5891, #5899, #5961, #5991, #5992, #5994, #6023, #6152 |
| Close with round 3 (the lead's list, not checked again here) | 14 | #3397, #3401, #3511, #3910, #4253, #4651, #5334, #5619, #5621, #5622, #5691, #5862, #5867, #5868 |
| Repairs written, joined later (the lead's list, not checked again here) | 16 | #2146, #2172, #2808, #2953, #3249, #3974, #4008, #4076, #5196, #5680, #5717, #5997, #6057, #6088, #6099, #6147 |
| Held by the laptop session | 5 | #4266, #5625, #5943, #5969, #5988 |
| Finished on a branch that no landing list names yet | 2 | #317, #4913 |
| Free, and the owner already decided how | 5 | #4009, #4027, #4817, #5103, #6084 |
| Only the owner's word is missing (section 4) | 28 | #322, #330, #352, #2051, #2150, #2810, #3365, #3492, #3572, #3681, #3722, #3723, #3724, #3843, #4057, #4279, #4280, #4335, #4715, #4716, #4820, #4950, #4967, #4985, #5333, #5634, #5685, #6079 |
| Need a disc, a PSP, a phone, another device or a private file (section 6) | 73 | #302, #341, #1386, #1732, #1892, #1931, #2110, #2111, #2135, #2137, #2298, #2299, #2302, #2578, #2748, #2750, #3034, #3282, #3284, #3286, #3287, #3290, #3322, #3324, #3366, #3367, #3387, #3452, #3462, #3465, #3636, #3709, #3919, #3945, #3954, #4011, #4085, #4090, #4276, #4483, #4578, #4656, #4664, #4665, #4666, #4667, #4668, #4718, #4814, #4815, #4816, #4871, #4937, #4978, #4996, #5332, #5339, #5341, #5573, #5679, #5683, #5708, #5721, #5824, #5832, #5903, #5929, #5967, #5989, #6013, #6049, #6071, #6074 |
| Still open, held by a branch, a pull request or a person | 13 | #3396, #4275, #4301, #4900, #4972, #5059, #5096, #5102, #5498, #5730, #5731, #5732, #5734 |
| Still open: partly done, or nothing started, and nobody holds the rest | 113 | #279, #286, #306, #307, #308, #314, #318, #324, #326, #329, #343, #360, #737, #791, #1272, #1284, #1330, #1731, #1791, #2081, #2144, #2397, #2575, #2576, #2577, #2579, #2580, #2595, #2639, #2640, #2648, #2807, #3244, #3283, #3288, #3291, #3390, #3392, #3407, #3444, #3489, #3493, #3494, #3522, #3593, #3688, #3747, #3750, #3833, #3897, #3914, #3917, #3950, #4000, #4005, #4007, #4049, #4084, #4143, #4265, #4307, #4312, #4323, #4577, #4934, #4952, #4964, #4965, #5042, #5109, #5147, #5211, #5325, #5327, #5329, #5447, #5500, #5583, #5644, #5706, #5739, #5828, #5829, #5830, #5839, #5842, #5861, #5866, #5870, #5872, #5873, #5924, #5936, #5939, #5954, #5987, #5995, #5998, #5999, #6000, #6040, #6047, #6048, #6050, #6051, #6058, #6076, #6092, #6094, #6101, #6103, #6109, #6154 |
| Together | 379 | |

## 3. Closing texts

Ready to paste for the issues judged here. The leads post them after the landing named; nothing was posted.

**#6133** (now). All of these points are on main since #6144 (15b868ddc). The eight missing cases have rows, the runs that count are recorded as measured or captured, and the page and the list agree on 72 records. Case 262's buffer, case 231's cleanup and the #error of case 251 are in the probe, and the three comments are corrected. tools.test_psp_oracle passes with 948 tests. The probes were not built or run on a PSP again for this check.

**#5900** (now). All three places wait for a file that another program holds for a moment. Installing an update tries for about five seconds before it gives up (#6145). The backup before Play reads a save that another program has open, as long as it doesn't change, and otherwise names the file (#6145). The first move of old saves waits up to three seconds (#5965, #6077), and its card says to start the game again (#6145). Tests cover each, with a file really held open on Windows for the update. Nobody has tried it with a real virus scanner; please open a new issue if you still see it.

**#4959** (after 6149). Go offline is in, with pull request #6149. The first row in Settings > Online and developer stops everything Nakagawa does online, on the internet, on the home network and with Discord, also in a game that is running. Turning it off brings back exactly what you had chosen. It is a file beside the settings and not the reserved network_mode key, because every settings file already holds "offline" there. A test fails when a new connection forgets to ask the switch. Not tried by hand: Android, macOS and a real server.

**#5894** (after 6149). This is fixed with pull request #6149. When a player closes a connection, leaves the room or stops hosting, what was sent just before still goes out, within a quarter of a second when hosting stops. lan-host-selftest covers a close with unread data, a player who leaves at once and a host that stops while data moves, and it passes on Linux and Windows. Not tried: two devices over Wi-Fi. While Go offline is on, nothing more is sent, the last words included.

**#5895** (after 6149). This is fixed with pull request #6149. In Local play the host now waits up to 300 ms for the other game to listen before it refuses a connection. Without a listener the refusal still comes after that. lan-host-selftest covers both. The 300 ms are a choice: how long a PSP tries has not been measured. It was not tried with a real game.

**#5923** (after 6149). Fixed with #6149 (commits 114c67a26, c2f092c73 and 332460fd2). The last disc you pick is the one that is copied and opened, a double tap opens one picker, and a copy goes on while you look at another page. The copy line goes away at every end, an exported file that can't be added says so on any page, and 'Add this game build?' closes only for its own game. Launcher tests with a fake picker cover each case and pass on Linux. It has not been tried on a phone or with a cloud provider's file.

**#5982** (after 6149). Fixed with #6149, which contains #5985. After you pick an exported game build, the app asks 'Add this game build?' before it does anything with the file; Cancel has the focus and leaves everything as it is. After Add the file is unpacked, and importing that same build does not ask a second time. Folders copied by hand are still asked about at Import and play and at Replace and play. Launcher tests cover keyboard, controller and touch on Linux. It has not been tried on a device.

**#5943** (after wave2). Finished by the saves change (5e9c6d5a6 and its review ac67e582b) on top of #6077. When the Memory Stick folder or its record is missing, Play, the Saves page and Remove all refuse, say which one is missing and name the folder it belongs in. Nothing makes an empty folder in its place, and the old folders are never used instead. A folder that can't be written is refused before the game starts. The launcher's tests cover each case on Linux; it has not been tried by hand on Windows.

**#5969** (after wave2). Finished by the saves change (fb0641e5a, reviewed in ac67e582b) on top of #6077. Restore and Add a save now work on a drive that has no hard links, both in a game's old folder and on the shared Memory Stick, and a marker that is already there is never replaced. When the marker can't be written, the message gives the system's reason and no longer asks to close programs. A test refuses both system calls and passes. It was not tried on a real drive of that kind.

**#5988** (after wave2). Finished by the saves change (a63db54df, reviewed in ac67e582b). When the whole saves folder belongs to another account, the card now says that Nakagawa can't write to the saves, names the folder and offers Open save folder. Where the saves folder is a link, only the link is named, never the place it leads to. The Saves page no longer says that another window uses the saves. A test covers it on Linux and Windows. One save that belongs to somebody else, inside a folder that is yours, still lets the game start.

**#4913** (after wave2). The build tree for the on-device builder is now staged from the exact commit it records. tools/android_toolchain.py --build-tree reads the file list and the bytes from Git's objects, so a local edit cannot get into the archive (commit 95c1d5b59, once it is on main). A test edits a tracked file, adds a staged one and checks that the archive and its record stay the same, then commits and checks that both change. Not checked: an app with the toolchain on a device. PR 4903 still has the older version and has to take this one.

**#4760** (after wave2). The achievements request has a test seam since #5235. With #6149 and the online tests of wave 2, tests on this computer cover redirects, cut-off and oversized answers, wrong hosts, unreachable and slow servers for cover art, the server list, achievements and the player's own HTTP code on Linux. A normal build holds no loopback switch, which a test checks. WinHTTP's part was only compiled, not run on Windows by the author, and certificate checks are not covered, because the test server speaks plain HTTP.

**#317** (after claude/relaxed-bohr-xgsh7p-compiler-comparison). The comparison is finished and the answer is to change nothing. On Linux, GCC 13.3 and Clang 18.1, each with GNU ld and lld, passed the same ten correctness gates and gave one hash for the same behaviour. Clang ran generated code 2 to 3% faster, but the program got 35 to 41% larger and took 1.5 to 1.8 times as long to compile. docs/COMPILER_COMPARISON.md has the numbers. Windows code was measured under Wine, not on Windows, and no private game was built with Clang.


## 4. Questions only the owner can answer

Nothing is left to build for these, or what is left lives in another issue. Each can close on one word. The suggestion comes first; section 7 has the evidence.

| Issue | Suggestion | What stays unproven, or where the rest goes |
| --- | --- | --- |
| #2051 32-bit depth | Close | Its own list is met. Runs of real games stay noted as missing in the contract, section 11.3.12. |
| #2150 graphics presets | Close | One small issue for measurements on two small GPUs. |
| #2810 Steam artwork | Close, or one try with a real key | Nobody has used a real SteamGridDB key on Windows. |
| #3572 non-ASCII disc names | Close | No run on a Mac; name it in #329. |
| #4820 many files opened one by one | Close | Two timings on a PC with Defender were never taken. |
| #4985 Elite paddles | Close with the documented answer | One look with the real pad. |
| #6079 3DS threads | Close | The run with sound moves to #6051, because the 3DS build has no sound yet. |
| #4967 check of generated units | Close | A link measurement on a private title. |
| #4716 cost of a late refresh | Close | The run of the real game is #6013. |
| #5685 and #5634 ATRAC start, end and loop | Close both | One new small issue for ATRAC3+ files with an unusual header (75 rows of case 295). |
| #322 ATRAC3 voices in SAS | Close | One new small issue for stereo and ATRAC3+ voices. Draft #5941 can close too. |
| #5333 unload cancels timers | Close as answered | The PSP run of boot 459 says an unload cancels nothing. |
| #330 LLVM backend prototype | Close | One v0.3.0 issue for register promotion, if still wanted. |
| #352 resident PSP runner | Close | One v0.3.0 issue for a start after boot. |
| #3843 Android Studio export | Close | One small issue for landscape on large screens and ChromeOS. |
| #4057 Steam Deck build route | Close, or one run on the device | The device run moves to #306. |
| #4950 lobby answer after 5 seconds | Close with #6149 | A measurement on a phone. |
| #4715 refused waits | Keep today's behaviour and close | Nothing: a test holds it. |
| #4335 picture stops while the window is dragged | Accept the clean pause, say it in the guide, close | Nothing. The alternative is a new design for the window's thread. |
| #3492 Nakagawa Lite | Close | Two lines move to #4000: the pause menu on the console, and the .cia. |
| #3722, #3723, #3724 per-game extras | Close with a comment that answers each line | One shared issue for movable touch buttons; the title-only lines go to #3522. |
| #3365 online play for Hot Shots Tennis | Close after #6149 | One small issue for the two match tests; the invite link is #5830. |
| #3681 ad hoc research | Close after a16ddf1a5 lands | One issue for stage 5, a real PSP. |
| #4279 and #4280 Experimental field of view | Move both into the review of #3534 and close | `main` does not have the code they describe. |

A quick rule for the closing comments: say what was not checked. The project's rule is never to close only to make the number smaller, so each of these is a real choice and not a formality.


Every other question that came up, with a suggestion:

- **#286** The game's own movie player module: Four games need booting work that belongs to other issues. Split: close this when PR #5851 is settled, and keep a small issue for the packed players? I would, because nothing else here can move.
- **#306** Linux as a first-class target: Question: keep this umbrella open for the two hands-on checks? I would tick the finished acceptance lines, move the desktop and Steam Deck checks into one small 'run it on real hardware' issue, and close this one.
- **#308** ISO to Play umbrella: Question: is this umbrella done enough? I would file (a) and (b) as two small issues, record the existing private run for item 2, and close it.
- **#314** Developer pages: video memory viewer and live profile: What should the span inspector show, or is it dropped? I would drop the span inspector and the flame chart, because the Profile page's hottest blocks and the nk_cli reports cover the need, and close the issue after one look at both pages on a real game.
- **#318** Transform and lighting on the graphics card: Suggestion: keep it in v0.3.0 and wait for the figures of the cheaper front end, as the owner decided in #3244.
- **#324** End-user packages umbrella: Question: close the tracker and keep the leftovers as single issues? I would: the packages exist and are released, and each leftover is small and independent.
- **#329** macOS on Apple Silicon (umbrella): Not a decision now. The next step that moves this most is the hosted macOS CI job, which needs the owner's CI approval; everything after it can then be proved without his own Mac.
- **#343** Pixel tests from a real PSP for the graphics chip: May the public corpus hold the measured record of the triangle, like the three probe runs in the same file? I would say yes, because those three already carry the same kind of record.
- **#360** Android umbrella: runtime and player on arm64: Close this umbrella once 6149 and wave 2 are in and one device pass is written down, and leave the rest to #4900 and the speed issues? I would: every open line already has its own issue except the memory measurement.
- **#737** PSP companion app that connects by USB: On 6 November the owner chose the full scope in this one issue, so it stays open in v0.3.0. One question is still his: does the Font Copy app ship in releases (it needs the PSPSDK and newlib notices)? I would say yes, after one run on his PSP, since a player cannot be asked to install a PSP compiler. Those font checks need only one evening with the PSP and could be their own v0.2.0 issue.
- **#791** Playing in VR through OpenXR: Keep it in v0.3.0 or move it to a later milestone? The owner wants it as a mode of its own; I would keep tier 1 in v0.3.0 and move tiers 2 and 3 to an issue for later.
- **#1272** Smooth motion for every game, and per-game settings: Should the plan be cut down? I would keep this issue for stage 2 in v0.2.0 and move stages 3 and 4 to an issue of their own in v0.3.0, because they are a new renderer path and nobody has started them.
- **#1284** Code-sign the Windows files: Question: keep this in v0.2.0 although your own rule makes it wait for more users? Options: leave it, or take it out of the milestone until you apply again. I would take it out of v0.2.0, and turn the two antivirus lines into a check that each release does anyway.
- **#1330** Path-traced pictures through RTX Remix: Keep it in v0.3.0 or move it to a later milestone? I would move it past v0.3.0, because nothing after phase 1 can be tested in CI and #343 is meant to come first.
- **#1731** Compatibility summary for the whole library: Is the import screen still wanted? The bundled list ships with each release and the command line can import. I would split it into its own v0.2.0 issue, so this one is only the table and closes with #4090.
- **#1732** Hot Shots Tennis at 60 updates a second: Close when a quiet-PC pair on package 17.0.0-pre1 shows the second player's generator inside its 99 percent range (or the owner accepts the 5 percent and the known limits say so). Move late pad and soft shadows into one small issue, since neither is about 60 FPS logic and both would hold this one open for months.
- **#1791** Mouse aiming and a second stick: Is gyro still wanted in this issue? I would split it off, and close this one when the mouse-button binding and one native-aim package are in.
- **#1892** LittleBigPlanet plays through the launcher: Close after that one session. Drop the disc 1.00 save question from this issue (or give it its own line in the PSP list): it asks what the PSP does, not whether the game plays here.
- **#1931** LittleBigPlanet at 60 updates a second: Keep open for v0.2.0; do not split. First step: the quiet-PC pair on 0.5.0-pre10 (Authentic and Ace, same route), because it decides whether speed or missing sites is the bigger job.
- **#2081** Temporal upscaling (FSR 3.1) as an Enhanced option: No new decision needed; it stays parked in v0.3.0.
- **#2111** Sharper movies that the graphics chip draws: Yes or no to three reads of the game's memory by the option: comparing a movie picture with its first pixel, reading it through the 0x042 and 0x046 views, and using the picture pointer and height of the movie's header. I would say yes: all three only read, and only while the option is on.
- **#2137** Ace: play the mix without the PSP's clipping: Should this still wait for #2135? I would say no: run the check now and close it, because the limiter works on whatever the mixer gives it.
- **#2298** HDR output with a fixed white brightness: Should the row be hidden where the display has no HDR? I would keep it as it is: the launcher learns it only after a game has run, and the sentence explains it.
- **#2299** Low latency mode through Vulkan: Is present-wait enough? Options: (a) yes, drop Reflex and Anti-Lag from this issue, (b) build them for Enhanced as well. I would choose (a), because both work by delaying the game's start of a frame, which this runtime ties to the PSP's screen clock.
- **#2576** Controllers SDL does not know, chords, a file browser for the controller, confirm button: Are chords still wanted? I would do stage 3 in v0.2.0 (it completes setup without a keyboard) and move stage 4 to v0.3.0, because it changes the input profile format and both input readers.
- **#2578** Faster drawing paths: no discard, pipelines ahead, a check at start: Which of the three, if any, goes on by default, after the figures.
- **#2579** Faster loading and a fast forward you can set: May it close on those two measurements alone? Yes in my view: both features are built and opt-in, so the issue can move from v0.3.0 to v0.2.0 and close with the numbers.
- **#2580** Texture packs, a pixel-art scaler and colour controls: Suggestion: tick stages 1 to 3, and move stage 5 to an issue of its own.
- **#2639** Cheats for every game: Question: what goes into the shipped list? The public databases state no licence. I would ship only entries made in this project (each tied to the program's checksum) and start with an empty or very small list, so that the feature can land now.
- **#3288** 18 to 36 ms of graphics work per picture without a fallback (Tekken 6): Suggestion: join the front end work of #3244, #3288 and #3709 into one issue, because it is one change in ge.c.
- **#3291** Frame-rate packages for any stock rate: When rate_setting and several intervals are in, close this issue and let #3290 and #3034 carry the title work; the finder, the rate probe and the author build can be one follow-up. Do rate_setting first: it is smaller and unblocks #3034, which the owner named as a first candidate.
- **#3366** Mega Man Maverick Hunter X, start to end: Closes when a person has finished the game on one build and the compatibility row says so. A cheaper honest step: after a stage clear and a reload, move the row to Partially works and keep this open.
- **#3367** LocoRoco, start to end: Closes when a person has finished the game on one build.
- **#3390** macOS: the seven gaps found by pataport: Close when #5317 lands and that Makefile line is in: the issue asks for the pieces, not for a supported Mac, which is #329.
- **#3392** Enhancement packages: small byte patches over the user's disc files: Is the switch part of the per-game Enhanced page like Widescreen? I would show it only for a game whose package carries file patches.
- **#3396** Hold a 60 FPS game at its own speed while a movie plays: After #5390 lands, close this issue or keep it open in v0.3.0? I would close it with a link to the contract entry, because no package in the tree needs it, and open a new one when a game does.
- **#3444** Android staged plan: from the CI launcher to a game on a phone: Is the three-hour Retroid match enough for 'Done when' once you say whether the disc was picked on the handheld? If yes, write it into #360 and close this; building on the phone stays in #4900. I would do that.
- **#3452** Super Stardust Portable, start to end: Closes when a person has finished the arcade mode on one build and the frame rate holds (or #3288 is named as the limit in the row).
- **#3465** PAC-MAN Championship Edition, start to end: Closes after that one session if nothing stops; then the row can say Playable.
- **#3489** iOS by sideloading: Is this lane still being worked on? Options: (a) keep it open in v0.3.0, paused, and correct the platform page; (b) close it and let #3688's iOS line stand for it. I would choose (a): the route is worked out here (six replacement headers, one title library, no Mac for the user) and would be lost in a one-line entry. It should wait until the macOS CI job exists, since it needs the same runners.
- **#3493** An OpenGL ES 3.0 renderer for devices without Vulkan: Suggestion: split R1 (moving window and input out of sdl3vk.c, no change in behaviour) into an issue of its own, because it is the next step for this and for #3494.
- **#3593** Nakagawa in a web browser: Keep open as the design record and take the v0.3.0 milestone off, as already decided. If only milestones with dates should stay open, the design could move to docs/PLATFORMS.md, but I would not close it: the questions (fibers or stack switching, module size) are written down nowhere else.
- **#3636** Measured comparison page for three games: Do it together with #2750 or fold it in? The baseline of #2750 gives the Nakagawa rows; I would keep this for v0.2.0 and start only after #2750 has numbers.
- **#3688** Shared platform foundation (umbrella): Keep open as the umbrella, but tick the two foundation lines when wave 2 lands and turn the eight targets into links to their issues (#329, #3489, #3593, #4049); Switch, Windows ARM64 and Xbox have none.
- **#3747** A signal handler moves its own list's stall address: Tell the contributor that the behaviour is coming with #2397, and offer them the test and a run of the PSPSDK sample.
- **#3750** Game output can fill the disk, display sleep, Windows Security text: Is it fine that a game built earlier keeps an unlimited run file until its next build? I would say yes, because the update already offers a rebuild; then only the Android limit is left.
- **#3897** Android TV as a launcher target: Milestone is v0.3.0. No question open except the look at the banner picture.
- **#3914** Static check of a built PSP probe and a second reader: Must all 249 cases get a reviewed build, or only a case that is launched again? I would add a review when a case is next launched and close this after the first such launch.
- **#3917** Host code for hot guest loops (Ace): Close as not planned for now, or keep as a study without a milestone? His decision says keep it open, so I would do that and take the milestone off. If he wants a shorter list, this is a fair one to close: the trigger is a measured hot loop, and whoever finds one can reopen it with the number. Fast loading already has two routes (#2579 and contract 11.3.10).
- **#3954** Persona 3 Portable bring-up: Close when that session passes and the row exists; anything that stops gets its own issue. The Lite paragraph belongs in #4000, or it will keep this open until the 3DS plays movies.
- **#4000** Build for 3DS, end to end (Experimental): The next useful observation is a single one: does a game exported by today's main start on the owner's New 3DS? I would do that before any more code, retitle the issue without v0.1.0, and move the GPU renderer to #3494 so that this one can close on a software build with a stated speed (speed is not a gate).
- **#4005** F-Droid inclusion: Which signing route: F-Droid signs, or our signed APK verified against their build? I would take the second, since the build is already reproducible and players could then switch between sources without reinstalling.
- **#4011** Library survey that records several gaps per run: Is a checkout-only command enough instead of a test-only make target? I would say yes: it builds nothing and is not in the player.
- **#4049** PS Vita as a host: Keep open in v0.3.0 as a planned study, and do nothing until a game runs on the New 3DS: that run settles what a small host needs, and this issue says so itself. Do not merge it into #3688, whose line on the Vita has no acceptance of its own. Question 4 asks for a measured speed, which a study without code cannot give; it should be struck from the first step.
- **#4085** Local play on the home network: If the session you saw on 24 December was a full match, one sentence here is enough to close this after #6149.
- **#4090** Whole-library summary says every disc was built: Wait for the next library build, or allow one reviewed hand correction of that sentence now ('755 discs run')? I would allow the correction: it is one word and the page has been wrong since October.
- **#4275** Windows: wake the game's main thread on time on a busy PC: Is the synthetic result enough to land it? I would land it, on by default with SR_MMCSS=0 as the way out, if one same-load match run shows no loss.
- **#4276** Display lists on a host thread of their own: After the figures: keep it a developer switch, offer it as a setting, or turn it on.
- **#4307** Player text that sounds like a person: Approve these words? (1) ';' in the path: title 'Data folder path not usable for building'. (2) Missing system tool: title 'A build tool is missing'. (3) Both folder cards: 'Couldn't open the folder'. (4) Data folder cards: 'Data folder not found', and 'Couldn't make the logs folder' for the logs. (5) One factory reset text: 'Stop the game and let any check, build, download, update or problem report finish, then reset again. Nothing was moved.' (6) 'This build belongs to a different game or disc. Build the game again.' I would take all six and close PR #4340.
- **#4871** A game's own decrypted files on the phone: If the tests on Linux are enough for you, this can close when 6149 lands. I would wait for one try on the handheld, because the picker and the document copy never ran there.
- **#4978** No signed update install is tested with the release keys: v0.1.1 is the first real update, but this issue is on v0.2.0. I would move it to v0.1.1 as one step of the release checklist (docs/PREVIEW_RELEASE.md has none) and drop the idea of private keys in CI.
- **#5059** Decrypt prints KEYFILE_INVALID: How long to wait? If nothing comes by the end of v0.1.1, I would make the one-line fix ourselves and credit the contributor for the report of it.
- **#5096** Build report says PGD data is unavailable: It is a v0.1.1 bug with a wrong text for players. If the contributor doesn't answer before the v0.1.1 freeze, I would land the change ourselves with credit.
- **#5147** PSOne Classics through the player's own firmware: Keep it in v0.2.0, or move it to a later milestone? I would move it to v0.3.0 or later: it depends on #4143, and that is not started.
- **#5325** System menu: settings survive a restart: Close this and keep one line in a single later issue 'System menu', or keep it? I would fold #5325, #5327 and #5329 into one issue that waits for #4143, because none can be worked on or tested before.
- **#5327** System menu: a table of what works: Same as #5325: fold it into one later issue for the system menu. I would.
- **#5329** System menu: photos, music, videos and saves: Same as #5325: fold it into one later issue for the system menu. I would.
- **#5332** Instant Movement as an opt-in option for Mega Man Maverick Hunter X: Keep this idea? I would move it to v0.3.0 behind #3522. It helps one game, and nothing can start without the disc.
- **#5341** Fonts from discs with newer updaters: Is the run with the Tennis disc enough? I would accept it only for the reader; the Gran Turismo disc is a two-minute check and may carry another updater version.
- **#5573** Font or display size change ends the running game: Android's own rule for configChanges is well documented, so you could close it on landing. I would take the two-minute check first.
- **#5683** Achievements in Hot Shots Tennis: Which way? I would load the game at the PSP's own address, because reads and cheats then need no translation. It means moving every address in the title file and both Ace packages and testing the game again, so I would place it after v0.2.0.
- **#5828** REUSE compliance checked in CI: New public paths (REUSE.toml, LICENSES/*, a generator, a workflow) need his admission, and licence questions must be answered by him, not guessed.
- **#5829** One ScanCode run over the project and a release: How should CODE_OF_CONDUCT.md (CC BY-SA 4.0) be recorded? I would record its real licence in NOTICE.md and in publish_audit.py.
- **#5873** Extras for Maverick Hunter X (proposal): Keep open, but move it from v0.2.0 to v0.3.0. It depends on two open issues, and the model swap alone is a new kind of feature. Closing would throw away a player's request that is a week old and clearly written.
- **#5936** Vulkan: overlapping places in video memory show an old picture: Suggestion: close the issue's four ticked cases as done and keep only the two rare leftovers, in this issue or a new one, for a later milestone, since no game is known to meet them.
- **#5939** Pause picture after a turn, buttons over texts, 30 FPS games look late: Leave that case as it is (Android may give such a game more power than it needs), or let a game's profile name its rate? I would accept it for now, note it in the guide and close after a look on the phone: the cost is battery, and only for heavy 30 FPS games.
- **#5995** Split the two largest native test files: The new test files are new paths (the test-file class rule covers them).
- **#6000** Starter project for a port: Send the file list for a yes first; for example README.md, Makefile, port.c, title.json, check_no_game_data.py, LICENSE and CREDITS.md.
- **#6040** Windows paths over 260 characters in the launcher: With the long-path line now in the program (#6144), is the big change still wanted? It helps only PCs where Windows' switch is off, which is the default. I would still do it, but in v0.2.0, because no lost save is possible any more.
- **#6051** 3DS sound without the console's own file: Keep open, move to v0.3.0, and start only when a game has sound through the console's own file. Then the question for the owner is whether to import a ready-made program whose author says it holds no Nintendo code. I would say yes only if it can be built from its source here and gives the same bytes; without that it should stay a file the user adds. The source review could be done from the cloud before that.
- **#6058** Above 1x a stretched sprite reads back a little different, and a thin seam: Question: is a small difference in read-back colours above 1x accepted? Options: (a) accept it as a documented limit of Enhanced and Ace and close that half, (b) average the samples on every read back, which costs time in every game, (c) keep it open until a game shows it. I would choose (a), because Authentic can no longer meet it, and keep only the seam as an open bug.
- **#6092** Authentic: one to one with a PSP (umbrella): Give each open line its own issue (short waits already has one) and keep this only as the list? I would, and add #325's replacement for the timer line, because the umbrella cannot be closed by any one landing.

## 5. Unheld work, ranked

Smallest and most certain first. "Files" says what a fix touches, so that two lanes don't meet. Claims are in the lane list; **taken** marks what this lane fixes on `claude/rtz-issues-20261228`.

**First: decided on 28 December, free (Duet A lane takes these)**

| Issue | What to do | Files |
| --- | --- | --- |
| #4817 | Pages that still open scrolled to the foot at large text (the Local play card is one), and the line "Not used: %s." for a server that can't be used | `src/ui/nk_ui_text.h`, `src/player/ui/scr_settings.c`, `tests/native/test_player_ui.py` |
| #6084 | "An earlier export was kept in %s (%s). Check it for saves or other files you want before deleting it." with its size, plus the two gaps beside it (don't go below links, flush before the delete). No launcher file, so it can go first | `tools/nk_core/n3ds_export.py`, `tools/test_n3ds_export.py`, `docs/PLATFORM_PORTABILITY.md` |
| #4027 | The waves behind the launcher stop after 30 seconds without input | `src/player/ui/`, `src/player/main.c` |
| #4009 | "Build games when added", a switch that starts on, and the trigger behind it | `src/player/player_state.c`, `tests/native/test_player_state.c` |
| #5103 | Android asks before a download on a connection that may cost money. Belongs beside #5381 | `android/app/`, `src/player/package_builder.c` |

**Small, certain**

| Issue | What is left | Files | Closes |
| --- | --- | --- | --- |
| #5739 | Two sentences: the nightly Windows Vulkan job is green since 28 December | `docs/CI.md`, `docs/NATIVE_UI_REGRESSION_MATRIX.md` | yes, **taken** |
| #6094 | A paused movie writes its picture in every call; a PSP does so in 2 of 100 | `src/rt/hle_mpeg.c`, `tests/native/psmf_media_selftest.c` | yes, **taken** |
| #1386 | Put the three December dialog runs into the register and use the measured endings | `src/rt/hle_utility.c`, `docs/HARDWARE_ORACLE.md`, `tools/psp_oracle/manifest.json` | PSP cases 232 and 234 stay, **taken** |
| #308 | Snapshots read the GE status word instead of the pixel at 0x04084000 | `src/rt/hle_display.c`, `src/rt/ge.c` | umbrella stays, **taken** |
| #5924 | Hide Open data folder and Open logs on Android, after #6149 | `src/player/ui/scr_settings.c`, its test | yes |
| #5583 | `nk_cli inspect` of a second dump, after #6149: renew, or say in one line whose copy it kept | `tools/nk_cli.py`, `tools/test_library_build.py`, `docs/SETUP.md` | yes |
| #6101 | Reword 767b43667 to "Tracks" | commit text | no |
| #4005 | The decided F-Droid sentence, the recipe text and the reasons | `fastlane/metadata/android/en-US/full_description.txt`, `docs/PUBLISHING.md` | the owner sends it |
| #3396 | Draft #5390 needs a new section number, because 11.3.14 is now Smooth lines | `docs/ENHANCEMENT_CONTRACT.md` | his word |
| #5730, #5732 | Workflow steps from Draft #5845; both checks pass on `main` | `.github/workflows/ci.yml` | needs his CI approval |
| #2144 | Two evidence records after a green run of #6155 | `tests/fixtures/homebrew_corpus/corpus.json`, `docs/COMPATIBILITY.md` | yes |
| #3747 | One test cell after 37ccdab99. A contributor has it for now | `tests/native/hle_thread_selftest.c` | yes |
| #4307 | Five card texts and one stiff sentence; the words need his yes (section 7) | `src/player/player_state.c`, `src/ui/nk_ui_text.h` | yes |

**Half a day each**

| Issue | What is left | Files | Closes |
| --- | --- | --- | --- |
| #6154 | Check the whole disc in a worker, with Cancel | `src/player/player_state.c`, `src/player/main.c`, `src/core/nk_title_manifest.c` | yes |
| #5109 | A TV reports itself; larger text on handhelds and TVs; no touch buttons on a TV | `NakagawaHost.java`, `src/player/player_state.c`, `src/core/nk_launch.c` | yes |
| #6047 | The Mods page of a game | `src/player/ui/scr_title.c`, `src/player/player_state.c`, `src/core/nk_launch.c` | yes |
| #4301 | Bring 515c5e89b onto today's `main` and have it reviewed | `src/rt/recomp.c`, `tools/test_dispatch_call_boundary.py` | yes |
| #2648 | Add to Steam finds the Flatpak build of Steam. Reserved for contributors until 30 December | `src/core/nk_steam_shortcuts.c`, its test | yes |
| #4084 | The measured answers with the WLAN switch off, and off as the default | `src/rt/hle_network.c`, `src/rt/hle.c` | one run of WipEout Pure |
| #2807 | Review the 23 functions left; compare v1 and float results | `tools/hle_registry_meta.py`, `tools/import_audit_baseline.json`, `src/rt/domain_mode.c` | nearly |
| #2640 | Deliver interrupt line 25 to handlers; load a module from a buffer | `src/rt/hle_kernel_interrupt.c`, `src/rt/hle_kernel_module.c` | yes, after 37ccdab99 |
| #302 | Mode 3 sizes above 480, the stale table in the register, a probe case | `src/rt/mpeg.c`, `docs/HARDWARE_ORACLE.md` | PSP run stays |
| #343 | The nine render-to-texture cells through `ge.c` | `tests/native/hle_thread_selftest.c` | nearly |
| #5829 | Scan the published Windows ZIP; repair five records | `NOTICE.md`, `CREDITS.md`, `assets/third_party_components.json` | yes |
| #6109 | Record one public demo twice and compare the pictures | `tools/test_production_smoke.py` | yes |
| #5042, #5861 | Repair 1152c235e (section 1) | `src/rt/gui.c`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/sched.c` | a phone check stays |
| #3291 | `rate_setting` first (it unblocks #3034), then several intervals | `tools/timing_package.py`, `tools/codegen.py` | later |
| #5498, #5731, #5734 | Bring Draft #5845 up to `main` (five conflicts) | `.github/workflows/ci.yml`, `tools/ci_test_shards.py` | his CI approval |
| #3750 | A size limit for the Android run log | `src/core/nk_platform_posix.c` | yes |

**One run by the owner closes it.** With the disc: #6071, #5708, #5679, #5341, #3462 (two games), #2137, #3465, #1892. On Windows: #4718 (one run from `/mnt/d` under WSL), #5967 (about 200 repeats of `test_disc_expand`), #4978 (the first real update from v0.1.0 to v0.1.1). One Hot Shots Tennis run with `SR_PERF=1` gives the numbers for #6013, #4656 and #4716 together.


## 6. What needs a device, a disc or a private file

| Issue | Needs | The missing observation |
| --- | --- | --- |
| #302 Movie buffer and colour conversion calls | psp | A probe case for the copy, PCM, skip-mode and flush calls, one PSP run, then the handlers. Without a PSP: answer the measured mode 3 sizes above 480, correct the 'Compared with this project's runtime' table in docs/HARDWARE_ORACLE.md, which #6144 made partly wrong, and write the probe case. |
| #341 Reviewed status for system functions (first slice) | private-file | List LittleBigPlanet's imports (tools/imports.py on the private program) and check that none of the 23 unreviewed names is among them. If none is, this can close; the rest is #2807's. |
| #1386 One owner for the utility dialogs | psp | PSP: cases hle-utility-busy (234) and hle-utility-args (232), and the vblank rows. Without a PSP: put the three December runs into docs/HARDWARE_ORACLE.md and the manifest, and use the measured endings where a dialog is declined. |
| #1732 Hot Shots Tennis at 60 updates a second | disc | 1) Find why the second player's generator advances about 5 percent too often, or accept it. 2) One quiet-PC pair (Authentic and Ace) on 17.0.0-pre1 through tools/enhancement_package.py --compare-rates. 3) The nine open sites. 4) A person's check of late pad. 5) Two small public leftovers: one contract line and four soft-shadow tests. |
| #1892 LittleBigPlanet plays through the launcher | disc | One level played by hand from its start to its scoreboard on today's main, with the performance readout on and COMPAT_PATCH_REPORT fired=0: 5 to 10 minutes at the PC. |
| #1931 LittleBigPlanet at 60 updates a second | disc | All of the open points above. For the switch to lose its Experimental tag: a quiet-PC pair of the shipped version, then the gadget survey. |
| #2051 32-bit depth against flickering surfaces | disc | A run of a few games with 32-bit depth on, then the admission under section 11.2. |
| #2110 Sharp game text | disc | After #6149 lands: Hot Shots Tennis and LittleBigPlanet at 4x with the option off and on, a short sweep, the first picture's cost, then the admission. |
| #2111 Sharper movies that the graphics chip draws | disc | After #6149 lands: record both intros with SR_DETERMINISTIC_CLOCK=1, option off and Anime4K; measure 4K; look at the picture. #5819 notes that at 4x on a 1080p screen the option does nothing. |
| #2135 Tennis title logo: voices differ from a PSP's | psp | First capture the logo again with today's main and compare it with the stored PSP capture. If the voices still differ, measure level, envelope and pan of the 14 starts on the PSP. |
| #2137 Ace: play the mix without the PSP's clipping | disc | Play the Tennis title logo with 'Unclipped sound' on, record the output, count full-scale samples and measure the music section. |
| #2298 HDR output with a fixed white brightness | windows-pc | One look on an HDR display, and the owner's word on the row that always shows. |
| #2299 Low latency mode through Vulkan | windows-pc | Before and after figures from a real display (SR_LOW_LATENCY=measure, then on), and the decision on Reflex and Anti-Lag. joined-next and #6149 only change how it works beside the smooth pace. |
| #2302 Hot Shots Tennis: draw what the wider view shows | disc | Two courts, three aspects, hook off and on, frame times, on the PC with the disc; then the owner's look at the clips; then the private package's admission as assets/enhancements/ucus98701-cull.json. |
| #2578 Faster drawing paths: no discard, pipelines ahead, a check at start | gpu | After #6149 lands: the three measurements, then a decision per switch. |
| #2748 Screen readers in the launcher | windows-pc | Move through the library, the setup, Settings and an error card with Narrator and NVDA, change a switch and a volume, and write the versions into ACCESSIBILITY.md. |
| #2750 Performance baseline with every release | disc | On his PC with his discs: prepare the private plan, run the command on released v0.1.0 and on the v0.1.1 candidate, put the printed rows into the table and link them from the v0.1.1 notes. |
| #2810 Steam artwork from SteamGridDB | windows-pc | One try on Windows with a real SteamGridDB key: search, pick a cover, see it in Steam, restart Nakagawa and find the key still there. |
| #3034 60 FPS package for Elite Squadron (20 to 60) | disc | 1) rate_setting in the planner (stage 7 of #3291). 2) The private package. 3) The paired runs on the disc. |
| #3282 Stencil draws go to the software renderer (Dissidia, WipEout Pulse) | disc | After #6149 lands: measure Dissidia, WipEout Pulse and Monster Jam. If a 'stencil' fallback is left, take the state from the log and draw it on the GPU. |
| #3284 Textured lines go to the software renderer (Dead or Alive Paradise) | disc | After #6149 lands: measure the opening beach scene. #5754's text also names one copy of the picture for each line that crosses another as cost that is left. |
| #3286 Drawing into main memory goes to the software renderer (flOw) | disc | After #6149 lands: run flOw and Payout, note the ram_fb fallback, the GE time and whether pictures stop. |
| #3287 Pictures with rows over 512 pixels go to the software renderer (Silent Hill) | disc | After #6149 lands: run both games and check that no wide_stride fallback is left. If it is, the depth buffer probably shares the wide row, and that case has to be drawn too. |
| #3290 60 FPS package for Crystal Defenders (15 to 60) | disc | Several intervals (stage 9 of #3291) in the planner and the runtime, then the site work and the wave 1 comparison on the disc. The PSP check in the comment (4.0 VBLANKs per map update in wave 1) is a nice to have. |
| #3322 About 290 whole depth readbacks per picture (Little Britain) | disc | Run the first race with SR_GPU_STATS=1 and read the counts by cause. If hundreds of small readbacks and waits are left, they have to be joined, because each still waits for the graphics card. |
| #3324 Platypus's picture alternates with its title graphics | disc | The run that the issue describes, on today's main, with both renderers. |
| #3366 Mega Man Maverick Hunter X, start to end | disc | One playthrough on today's main: opening stage, stage select, one Maverick stage, save, close, reload, then the rest to the credits. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill. |
| #3367 LocoRoco, start to end | disc | Play the first level to its goal, see the results and the map, save, close and reload, then the whole game. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill. |
| #3387 Game data install | psp | A PSP run of the attended install case that reads the status while it draws and ends without a button press; then the install itself. |
| #3452 Super Stardust Portable, start to end | disc | A person clears the first planet and the four after it, looks at the other modes and the sound, and reads the frame rate on today's main. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill. |
| #3462 Parodius takes 96 minutes to translate | disc | Time one build each of Parodius Portable (ULJM05220) and Frantix (ULUS10039) on main. If both are down to minutes, close; the analyzer change stays an option, not a debt. |
| #3465 PAC-MAN Championship Edition, start to end | disc | One 5 to 10 minute game that reaches the time limit, Exit Game from the pause menu, and an ear on the sound: about 20 minutes at the PC. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill. |
| #3572 Keep disc files with names outside plain ASCII | mac | One run on a Mac of test_parsers_hostile and hle-thread-selftest. The stored names are plain ASCII, so macOS has nothing left to fold, but nobody has shown it. |
| #3636 Measured comparison page for three games | disc | The runs (Nakagawa and PPSSPP with public settings) on his PC, then the page. A new public path also needs his admission. |
| #3709 God of War: Chains of Olympus runs at 11 pictures per second on Android | disc | A run with SR_PERF=1, SR_GE_CPU_PROFILE=1 and SR_GPU_STATS=1 in the first level, after #6149 lands; then the fix. |
| #3843 Android Studio inspection export | windows-pc | Steps 1, 2 (confirmation) and 6 in Android Studio; a decision on landscape on large screens and on whether ChromeOS is a stated target; which incubating Gradle APIs remain. |
| #3919 Hand the Memory Stick lock to the game's process | phone | Run StickLockTest on an emulator or device: end only the launcher process while the title runs, and see that another contender for .nakagawa-stick.lock is refused until the title exits. The new test file needs the owner's admission. The commit is on no pull request yet. |
| #3945 Measure fallback pictures and set the notice's thresholds | disc | After #6149 lands, pick a title that still falls back (NBA, UCUS98607, by the figures in #3283) and follow the recipe. |
| #3954 Persona 3 Portable bring-up | disc | One session on the Vulkan player: New Game, name entry, first field, one save and reload, one movie, with the frame rate read. Then a compatibility row. |
| #4011 Library survey that records several gaps per run | private-file | Run 'collect' on a private library build, look at the ranked table and file its top gaps. |
| #4057 Building games on a Steam Deck | other-hw | One recorded run on SteamOS, Bazzite or Fedora Silverblue: build in the container, start the game outside it. |
| #4085 Local play on the home network | phone | Record one Local play match of a real game between a PC and a handheld (or say here that the one from #5954 counts). Optional: a PTP stream in the two-process test. |
| #4090 Whole-library summary says every disc was built | private-file | Regenerate the block from a new private library build with a release plan (#3000), as the owner decided on 20 December. |
| #4276 Display lists on a host thread of their own | disc | The two private runs, then the decision whether the switch goes on by default. #5815 also lists risks to look at with the switch on: a game that rewrites vertices before it waits, and Ace's counters read on another thread. |
| #4483 Loose game files on exFAT or a network share | windows-pc | The runs on exFAT, a network share, a case-sensitive folder and a drive without a letter; a rule for any that is refused. |
| #4578 Game thread on small cores, 11.6 fps on a Pixel | phone | On the Pixel with today's main: the frame rate of the same title screen, which cores and clocks the game thread gets now that the hint session exists, and the shares of the 86 ms. Then the speed line in the guide. |
| #4656 Count the updates that wait for a late screen refresh | disc | One Hot Shots Tennis match in Ace with SR_PERF=1, the PERF_UPDATE_WAITS line of the match, then the proposal. |
| #4664 Movie playback: per-store VRAM hooks and thread-local lookup | phone | On the Retroid with a build of today's main: Hot Shots Tennis opening movie, simpleperf shares of hook_vram_dirty, ge_zbuf_guest_span_bounds, sr_w32_pc_slow, tlsdesc_resolver_dynamic, and the main thread's running percentage (before: 19.9, 10.2, 9.7, 8.4 % and 66 %). |
| #4665 Syscall, HLE and scheduler overhead on a title screen | phone | On the handheld: Star Wars Battlefront title screen, the same simpleperf split (before: 36.9 % syscall/HLE/scheduler, 5.4 % outline atomics, about 2,500 timer wake-ups a second). |
| #4666 Graphics commands on the CPU by default; GPU transform and lighting | phone | On the Retroid: Battlefront title screen with SR_GPU_TNL=1 and without: whether the device is accepted, how many draws take the route, the thread's share of graphics work. The missing draw kinds belong to #318. |
| #4667 Library screen draws at about 32 fps on a 120 Hz handheld | phone | After #6149: one measurement with a release APK on the Retroid, and a short CPU profile that says why motion stays at about 60 and not 120. |
| #4668 Fewer sleeps while the game waits | phone | On the same handheld: 10 seconds of the Tennis opening movie and the Battlefront title with today's build, sleeps counted and frame times noted. Also read whether the thread gets -10; if it does not, the old 1 ms steps are still used. |
| #4718 Launch-resolution test aborts on /mnt/d under WSL | windows-pc | One run of test_launch_resolution from a /mnt/d checkout. If it passes, close; no skip is needed. |
| #4814 Profile of a Hot Shots Tennis match on the phone | phone | simpleperf of a match on the Pixel 11 Pro Fold with cores, clocks and heat, and an Ace match with the counters of the comment of 18 December. A cloud session can take the VFPU dot product: a bit-exact faster path with a benchmark, which would help every device. |
| #4815 Ask Android for the title's frame rate | phone | On the Pixel: dumpsys SurfaceFlinger's override for the game, present time per call and pictures a second in a match. For the 'without' half a developer switch is missing; a cloud session can add one in an hour. |
| #4816 Present blocks about 15 ms a call on the Pixel | phone | On the Pixel: present time per call in a match on today's main. If the block is still there, the comparison runs. A cloud session can add a developer switch for the present mode and one more swapchain image so that one sitting is enough; the Retroid with smooth motion can be used too. |
| #4820 Hundreds of files opened one at a time on Windows | windows-pc | Two timings on a real PC. |
| #4871 A game's own decrypted files on the phone | phone | Once on a handheld: a disc that needs decrypted files, Choose files with several picks, and the card turning to Add to library. |
| #4937 Birth by Sleep stops before its first frame | disc | Run the bring-up again on today's main and note the new stop. If it is the same, record what 0x08834214 calls and what the callee did with $ra and $sp. |
| #4950 Lobby answer that comes too late | phone | Measure how long the lobby takes to answer create, join and scan on a phone over mobile data. |
| #4978 No signed update install is tested with the release keys | windows-pc | Once, on Windows: start the released v0.1.0, let it find, download and install v0.1.1, and record the result. |
| #4985 Paddles of an Xbox Elite Series 2 on Windows | windows-pc | One look with the real pad: the raw buttons on the Windows.Gaming.Input route, and a paddle set to a keyboard key in a game. |
| #4996 God of War: Ghost of Sparta shows pictures more and more slowly | disc | A run on today's main with a visible window and the log per picture, 300 seconds long, with a look at the code at 0x08a52a5c. |
| #5332 Instant Movement as an opt-in option for Mega Man Maverick Hunter X | disc | All of it, and an Ace mode for a game without a 60 FPS part (#3522) before a player could switch it on. |
| #5339 Performance mode | other-hw | The measurement: one game, one slow device, with the switch off and on, recorded in a pull request or here. |
| #5341 Fonts from discs with newer updaters | disc | Press 'Get fonts from a game disc' with the Gran Turismo disc and start one game that draws text with them. |
| #5573 Font or display size change ends the running game | phone | On a phone with a game running: adb shell wm density 400 then reset, font_scale 1.3 then 1.0; the process and the picture must stay. |
| #5634 Hiccup at every music loop | psp | The same PSP run as #5685 for the unusual headers. The damaged-file case can be fixed without a PSP; the review of #5844 has a tested fix. |
| #5679 LittleBigPlanet goes online | disc | One run of LittleBigPlanet (UCUS-98744) on main: go online twice, see the game's own 'can't connect' message both times and keep playing. |
| #5683 Achievements in Hot Shots Tennis | disc | All of it. |
| #5685 ATRAC sounds start late and lose their end | psp | The 75 ATRAC3+ rows of probe case at3-starts (295), which skip in the menu, run in the game context; then the same rule for those tracks. The maintainer could also close this now and keep the rare files in a new issue. |
| #5708 LittleBigPlanet hash loop in the interpreter | disc | A new LittleBigPlanet package and a 90 second run whose log shows no interpreted instructions at that address. |
| #5721 Smooth motion shows fewer pictures and the sound drops out | phone | On the Retroid with 6149: a match at 1x and at 2x with smooth motion on; read smooth_motion.gpu_ms, present_ms, stepped_aside and the sound gaps from the run's report (before: 36 pictures a second and 16 gaps at 2x). |
| #5824 Add a game from the PSP's UMD drive | psp | The four observations, then the feature. |
| #5832 Corners of triangles and sprites rounded as on a PSP | disc | Compare two or three games in 2D and 3D before and after 434a56c94 (small 2D pictures drawn as triangles first, they can look a little softer). |
| #5903 A permission question closed without an answer never comes back | phone | On a phone with Android 17 (only there is home network access asked for; app data cleared): start Local play, Continue, Back; the log must say PERMISSION_ANSWERED closed and the sentence must come again. Then Don't allow twice; it must stay away. |
| #5929 Our pause never starts when the app is left | phone | On a phone: a game with music and a timer, Home for one minute, return through Recents; the timer must not have moved, the log has one 'SR_PAUSE: entered source=background' and one 'resumed' for each trip. Then swipe the game away and see its process end. |
| #5967 test_disc_expand fails now and then on Windows | windows-pc | About 200 runs of test_disc_expand on Windows without the two lines from the issue. |
| #5989 Release scan for original game bytes on real discs | disc | Land 84e5f1836 (no pull request yet, and in no coming landing), then the private runs. |
| #6013 60 FPS package: a late frame can get lost | disc | One match with package 16 and SR_PERF=1, and the same match without the test-first wait: updates, frames shown, late waits. |
| #6049 gpu-mips-selftest fails on one Intel chip at 4x with 16x filtering | windows-pc | On that chip: run the same case with anisotropic filtering off, and with a sampler whose maxLod is 0; then fix the sampler or widen the test's limit with the reason. |
| #6071 Import stubs of Crazy Taxi's second program | disc | Build Crazy Taxi: Fare Wars (ULUS10273) with today's main, choose a game, and see that it gets past the first system call. A later stop would be an issue of its own. |
| #6074 Gran Turismo's race is drawn in software because of odd mip levels | disc | After #6149 lands: play Gran Turismo's race with SR_GPU_STATS=1, note pictures per second, and check that no GEGPU_FALLBACK line says mips. |
| #6079 3DS: two threads that can outlive the program | 3ds | The emulator run with sound, which can only happen once #6051 gives the 3DS build sound. |

## 7. Each issue judged here

`6149` issues follow after these. An issue that a lead's list holds is named in section 2 only.

### #279 Movie picture counts and sound in step

Milestone v0.2.0. Verdict: PARTIAL.

Counting, classification and the timing measurement are on main (#637, #718, #1602, #2020), and the host player's sync moved to #286 by the maintainer's decision of 1 December. Two private checks and the two-movie test added on 20 December are open.

Left: 1) SR_MPEGAV=1 on a game that flips decoded pictures directly. 2) One full private movie run on today's main. 3) The rest of the two-context test: audio-only start, split packets, cancel and end of stream.

Test: psmf-media-selftest -> NOT_RUN: needs SDL3 and the presenter

Files: `tests/native/psmf_media_selftest.c`

### #286 The game's own movie player module

Milestone v0.2.0. Verdict: PARTIAL.

A started movie module replaces the built-in one since #1782, and 97 of 101 games run their own player. Commit 0df423b1 of PR #5851 is on main; the other two commits (fixed-address modules start by the same rule) wait for a Hot Shots Tennis run. Wave-2 commit 486a62c8d adds the decoder words measured on boot 414, no more.

Left: Run Hot Shots Tennis with PR #5851's last two commits and land or drop them; get the four games to a movie; then shrink the host player. The picture cells of vcodec-words still need a stream that the PSP's decoder accepts.

Held by: Draft PR #5851 (claude/nakagawa-recomp-lead-8x8zy7, 2026-12-23); wave2 486a62c8d

Test: NOT_RUN: needs SDL3 headers and games

Files: `src/rt/hle_kernel_module.c`, `src/rt/hle_mpeg.c`

### #302 Movie buffer and colour conversion calls

Milestone v0.2.0. Verdict: NEEDS:psp.

Mode 1 and all recorded colour conversions agree bit for bit with the run of 26 December (boot 416), and #6144 brought mode 2 pictures, the mode 2 header and the black frame of mode 3 (src/rt/mpeg.c:2189-2235). Mode 3 decoding was taken out by the maintainer on 28 December. What remains is calls nobody has measured.

Left: A probe case for the copy, PCM, skip-mode and flush calls, one PSP run, then the handlers. Without a PSP: answer the measured mode 3 sizes above 480, correct the 'Compared with this project's runtime' table in docs/HARDWARE_ORACLE.md, which #6144 made partly wrong, and write the probe case.

Test: psmf-media-selftest -> NOT_RUN: needs SDL3 and the presenter

Files: `src/rt/mpeg.c`, `tests/native/psmf_media_selftest.c`, `tests/fixtures/psp_oracle/probe_hle_measure.c`, `docs/HARDWARE_ORACLE.md`

### #306 Linux as a first-class target

Milestone v0.2.0. Verdict: PARTIAL.

Most of the umbrella is on main: the Linux archive is built, checked and attested, the sealed-disc route runs in hosted CI, and Windows and Linux must give the same bytes for the synthetic titles (CROSS_HOST_DIGESTS, tools/test_profile_zero_e2e.py:64, 275506e41). What is left needs a person at a Linux desktop or a Steam Deck.

Left: 1) Pin scheduler-trace and movie-timestamp digests for both hosts beside the three that exist. 2) One recorded session on a real Linux desktop: window, GPU, sound, controller. 3) One recorded Steam Deck session. #4057 and #5866 carry the build-tools and older-system parts.

Test: NOT_RUN: umbrella; the profile-zero gate needs SDL3 and the PSP toolchain

Files: `tools/test_profile_zero_e2e.py`, `docs/CI.md`, `docs/PLATFORMS.md`

### #307 Split the big system-function file

Milestone v0.2.0. Verdict: PARTIAL.

Most of the split is done: 27 HLE files, one owner per function, duplicate checks, and a media self-test that links only its own files. src/rt/hle.c still has 5,376 lines and holds both the shared core and the start-up list. The maintainer decided on 28 December that src/rt/hle_core.c may be added once #6144, #6145 and #6149 are on main; two of the three are.

Left: After #6149 lands: move the registry, sr_syscall, the uid pool and guest_cstr to src/rt/hle_core.c as a pure move (tools/hle_move_proof.py proves it), then one or two more focused self-tests.

Test: NOT_RUN: a refactor that is not written yet

Files: `src/rt/hle.c`, `src/rt/hle_core.c`, `src/rt/hle_internal.h`, `mk/runtime_sources.mk`, `tests/native/hle_focus_media_stubs.c`

### #308 ISO to Play umbrella

Milestone v0.2.0. Verdict: PARTIAL.

Item 1 (a sealed test disc goes from image to Play by itself) now runs in hosted CI with a CSO and a PSN container (tools/test_player_package_route.py:3222 and :3225, ci.yml:4324). Item 2 needs a private disc, item 6 has no test that walks every stage, and one written follow-up from 11 November is still in the code.

Left: a) edram.bin and the two snapshot functions must read video memory directly (the word at 0x04084000 is replaced by the GE status today). b) A test that makes each stage fail once and checks for a code and a sentence. c) A line that records a private disc run for item 2.

Test: NOT_RUN: the package route needs SDL3; read only

Files: `src/rt/hle_display.c`, `src/rt/ge.c`, `tests/native/hle_thread_selftest.c`, `tools/test_player_package_route.py`

### #314 Developer pages: video memory viewer and live profile

Milestone v0.2.0. Verdict: PARTIAL.

Both pages work and are tested on main, and #6029 (87cdeebb2) added the tests of gui.c's own page functions, the hottest blocks and the count of changed pictures, so the comment of 20 December is done too. Left are the span inspector (UNBUILT in docs/NATIVE_UI_REGRESSION_MATRIX.md:79), a picture of the composed window, the profile page's cost, a flame chart and two looks on a real game.

Left: The five open points above.

Held by: Nobody.

Test: gui-present-selftest, nk-ui-overlay-screens-selftest: NOT_RUN, they need SDL3.

Files: `docs/NATIVE_UI_REGRESSION_MATRIX.md`, `src/rt/gpu_sdl3vk/sdl3vk.c`

### #317 Compare GCC and Clang on generated code

Milestone v0.2.0. Verdict: LANDING:claude/relaxed-bohr-xgsh7p-compiler-comparison.

The branch (40a4efad0, 28 December) ends with 'Closes #317' and answers the question: no change of compiler. All four rows, GCC and Clang with both linkers, pass the ten gates and give one semantic hash; Clang runs generated code 2 to 3% faster for a 35 to 41% larger program. Main already has the 13-gate table from Linux but lists the size-of-a-game measurement and Windows as open.

Left: Review and land the branch. It was cut from the runtime branch before #6144 was squashed, so its last commits have to be put onto today's tree; against joined-next they conflict in five files (docs/COMPILER_COMPARISON.md, mk/cosim_snapshot.mk, tools/README.md, tools/compiler_compare.py and its test). Windows code ran under Wine, not on Windows, and the page says so.

Held by: claude/relaxed-bohr-xgsh7p-compiler-comparison, 2026-12-28

Test: NOT_RUN: the matrix takes hours and needs SDL3; the branch reports all four rows MEASURED

### #318 Transform and lighting on the graphics card

Milestone v0.3.0. Verdict: PARTIAL.

An opt-in path is on main (SR_GPU_TNL=1, src/rt/gpu_sdl3vk/shaders/psp_tnl.vert): transform, skinning, fog, and ambient and diffuse light with the same bits as ge.c, checked by the tnl-parity cells. Its own list of what is left (src/rt/gpu_sdl3vk/README.md:226-227) names texture coordinate generation, flat shading, highlights by default, sprites, lines, points, clipped draws and devices such as NVIDIA's, and no speed gain in a game was ever measured.

Left: The declined states above, and a figure from a game. The owner put GPU transform behind a cheaper ge.c front end on 30 November (#3244).

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December) holds the light part.

Test: make CC=gcc GAME_NAME=ci ge-tnl-census-selftest -> PASS (13 scenarios). tnl-parity: NOT_RUN, no Vulkan driver here.

Files: `tests/native/ge_cpu_profile_validate_selftest.c`, `src/rt/gpu_sdl3vk/shaders/psp_tnl.vert`, `src/rt/ge.c`

### #322 ATRAC3 voices in the sound mixer

Milestone v0.2.0. Verdict: PARTIAL.

Main plays them since #6144 (115148d6c): __sceSasSetVoiceATRAC3, ConcatenateATRAC3 and UnsetATRAC3 have real handlers (src/rt/hle_audio.c:2878-2904) that follow the PSP run of 23 December. A stereo track, and one track bound to two voices, stop the game by name; ATRAC3+ timing is inferred. The commit says 'Tracks' for that reason.

Left: One PSP run for a stereo track in the mixer and for ATRAC3+ in the game context. PR #5941 (the probe) is still an open Draft although its content came in with #6144: close it by hand.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers. The commit reports 68,897 checks passed

Files: `src/rt/hle_audio.c`, `src/rt/hle_audio_codec.c`

### #324 End-user packages umbrella

Milestone v0.2.0. Verdict: PARTIAL.

The portable ZIP, Setup.exe, Linux archive, SBOMs with binary hashes, reproducible packing, upgrade and uninstall rules are on main and shipped with v0.1.0 (docs/RUNTIME_PACKAGING_ARCHITECTURE.md:1100-1255). The player itself still never reads bin/runtime-manifest.json, and no clean-machine run of the exact ZIP is recorded.

Left: Player start-time check of bin/runtime-manifest.json with a plain card; the loader failure for a missing SDL3.dll; one recorded clean-machine run; the notice in the command-line tools; an automatic offline rebuild from the source archive.

Test: NOT_RUN: umbrella

Files: `src/player/main.c`, `src/player/player_state.c`, `tools/stage_runtime_dlls.py`, `tools/nk_cli.py`

### #326 VFPU: check the forms a second game needs

Milestone v0.2.0. Verdict: PARTIAL.

The census, the evidence gate and most of the behaviour are on main; #6144 added the PSP's prefix rules of the two runs it had. The rules for the pair, triple and matrix widths, recorded on 28 December, sit on claude/ecstatic-babbage-dmmnxc-vfpu-widths (5a698c597) and are in no landing. I ran the census on main: 9 forms unmodelled, 22 supported forms without a result check.

Left: Land the widths branch (it conflicts with main in about ten files, mostly generated ones); run --route over a second game; add result checks for the 22 rows; the last prefix cells on a PSP.

Held by: claude/ecstatic-babbage-dmmnxc-vfpu-widths, 2026-12-28, for the widths

Test: python3 tools/vfpu_coverage_report.py -> 676 rows, 9 unmodelled, 22 without semantic verification

Files: `src/rt/vfpu_interp.c`, `src/rt/recomp.h`, `tools/codegen.py`, `tools/vfpu_fuzz_gen.py`, `tests/native/vfpu_interp_selftest.c`

### #329 macOS on Apple Silicon (umbrella)

Milestone v0.3.0. Verdict: PARTIAL.

Two of the three macOS changes landed today (#5315 as b969b7905, #5316 as a5dd53d96) and the third, PR #5317, is open. No acceptance box is met on main: there is no macOS CI job, no Nakagawa.app, and the Mac results are the contributor's own report, not a run this project can repeat.

Left: Land #5317; a hosted macOS arm64 job (portable core, strict C, cosim, the headless display smoke); a Nakagawa.app staging mode; then the player, sound, movies and Vulkan picture seen on a Mac. docs/PLATFORMS.md still lists macOS as only Planned and says Darwin 'needs' things that landed today.

Held by: PR #5317 (outside contributor, main merged into it by the owner on 2026-12-28) for the build part; the rest is free

Test: python3 -m unittest tools.test_native_host_backends tools.test_platform_seam -> host backends OK (38 tests, 3 skipped), seam OK on Linux; nothing here ran on macOS

Files: `.github/workflows/ci.yml`, `tools/ci_paths.py`, `tools/stage_install.py`, `docs/PLATFORMS.md`

### #330 Translate straight to machine code (LLVM)

Milestone v0.3.0. Verdict: PARTIAL.

The first stage is on main as an opt-in (CODEGEN_BACKEND=llvm, tools/codegen_llvm.py, #1663), with correctness, coverage, build cost and licence notes recorded. It runs no faster than the C route yet and costs about three times the compile time. Nothing has moved since the end of November; the issue sits in v0.3.0.

Left: Register promotion, then code size and float coverage. Without promotion there is no gain to ship.

Test: NOT_RUN: needs the pinned LLVM tools

Files: `tools/codegen_llvm.py`, `tools/lowering_plan.py`, `tools/codegen.py`

### #341 Reviewed status for system functions (first slice)

Milestone v0.2.0. Verdict: NEEDS:private-file.

The slice this issue kept is nearly done: the public guest's exception list is empty (tools/hle_registry_meta.py:6263), snprintf has a handler (src/rt/hle_kernel_utils.c:440), and none of the functions Hot Shots Tennis imports is unreviewed. The rest moved to #2807 on 20 November. Only LittleBigPlanet's half is unproven: 23 functions are still unreviewed on main, and its import list is private.

Left: List LittleBigPlanet's imports (tools/imports.py on the private program) and check that none of the 23 unreviewed names is among them. If none is, this can close; the rest is #2807's.

Test: own count over tools/import_audit_baseline.json -> 23 unreviewed, none of the 84 Tennis names

Files: `tools/hle_registry_meta.py`

### #343 Pixel tests from a real PSP for the graphics chip

Milestone v0.2.0. Verdict: PARTIAL.

Main holds 189 raster cells, 16 weighted cells and 9 render-to-texture cells from a PSP-3000, wrong rasterizer rules are caught by them, and the Vulkan renderer is compared with the PSP's digests. #6149 adds 221 more cells on both renderers. The command-word case in tests/fixtures/psp_oracle/ge_corpus.json still has null results although a PSP measured it on 30 November, and no test runs the 9 render-to-texture cells through our software renderer.

Left: Run the 9 ge-rtt cells through ge.c, with a named list for the ones that depend on a PSP's texture cache; record the triangle's result, which needs the private result file's digest.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December) holds the new cells; nobody holds the two leftovers.

Test: ge-cpu-profile-validate-selftest -> PASS; hle-thread-selftest (holds the PSP cells): NOT_RUN on main, it needs SDL3 to link.

Files: `tests/native/hle_thread_selftest.c`, `tests/fixtures/psp_oracle/ge_corpus.json`, `tools/test_psp_oracle.py`

### #352 A resident test runner on the PSP

Milestone v0.3.0. Verdict: PARTIAL.

One command runs a whole matrix of probes, needs a fresh boot for each, contains a crash and rejects stale or wrong results (tools/psp_oracle/oracle_matrix.py, #1671). Dozens of accepted runs since show that it works. The resident program with a second result channel, automatic start after boot and the deepest recovery step do not exist in the repository.

Left: The second channel, the console's identity, and the start after boot.

Test: NOT_RUN: a PSP is needed for what is left

Files: `tools/psp_oracle/run_psplink.py`, `tools/psp_oracle/oracle_matrix.py`

### #360 Android umbrella: runtime and player on arm64

Milestone v0.2.0. Verdict: PARTIAL.

Umbrella with an unticked list. Build, storage picker, own-process titles, touch, lifecycle and the coroutine backend are on main; building on the device, audio focus, the memory/API floor and the recorded device acceptance run are not.

Left: Audio focus (#5861), building on the device (#4900), a recorded device acceptance pass (input, sound, saves, pause/resume, video decode), measured memory use and the lowest supported Android and memory, a decision on the Gradle wrapper files.

Held by: children: #4900/PR 4903, #5861/wave 2, #5929/6149

Test: NOT_RUN: umbrella; the acceptance is a device run.

Files: `docs/ANDROID_DEVELOPMENT.md`

### #737 PSP companion app that connects by USB

Milestone v0.3.0. Verdict: PARTIAL.

The font part exists on main (src/psp_companion/fontcopy.c, GET FONTS FROM MY PSP in the player, a CI job that builds the app) but the app itself has never been opened from the PSP's game menu, and nothing else in the list has been started.

Left: Everything after the font copy. It can close only when each line is done or has its own issue.

Test: NOT_RUN: nothing on main claims to settle this

Files: `src/psp_companion/`, `src/player/player_state.c`, `src/core/nk_font.c`, `docs/SETUP.md`

### #791 Playing in VR through OpenXR

Milestone v0.3.0. Verdict: PARTIAL.

The first slice of tier 1 is on main: src/rt/xr with the session, a mailbox for the newest picture and the layout maths, tested against a made-up runtime (0d2a27acf, #2288). Nothing in the runtime uses it (no reference in gui.c or sdl3vk.c); the presenter seams, stereo and head tracking are open.

Left: Tier 1's connection to the Vulkan presenter, then tiers 2 and 3.

Held by: Nobody.

Test: make CC=gcc GAME_NAME=ci xr-selftest -> PASS (4533 checks).

Files: `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/xr/`

### #1272 Smooth motion for every game, and per-game settings

Milestone v0.2.0. Verdict: PARTIAL.

The two layers of settings, the 2x in-betweens and the per-game page are on main; in-betweens at the monitor's own rate and in-betweens built from the game's own drawing are not. Main still refuses smooth=match (src/rt/ace.h:75, ACE_HAS_SMOOTH_MATCH 0). The next landing (#6149) brings only the pace rules that nothing calls yet (commit 485dab62e) and the step-aside rule (bba8302b7).

Left: Stage 2 (offer smooth=match, only after the measuring pass shows no loss), stage 3 (interpolation core), stage 4 (draw record and replay), and the runs on a real game and a fast screen. The eight invariants folded in from #328 have no ticked list with a test for each.

Held by: Stage 1 only: #6149 (parts of #5880). Nobody holds stages 2 to 4.

Test: NOT_RUN: nothing to run for an open item

Files: `src/rt/ge_interp.c (new path, needs admission)`, `src/rt/ace.c`, `src/rt/ace.h`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `tests/native/ace_selftest.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #1284 Code-sign the Windows files

Milestone v0.2.0. Verdict: DECISION.

Nothing in the code is missing: tools/sign_release_binaries.ps1 and docs/RELEASE_SIGNING.md are on main (9d06b646f). The last decision (7 December) waits for more users before asking SignPath again, and paid certificates are out.

Left: Everything in the list, and none of it can start before the project has more users, except the rescan.

Test: NOT_RUN: no code to test

Files: `docs/CODE_SIGNING.md`

### #1330 Path-traced pictures through RTX Remix

Milestone v0.3.0. Verdict: PARTIAL.

Phase 1 is on main: a record for each drawn primitive and SR_GESCENE's dump of one frame, checked against the software renderer (src/rt/ge_scene.h, db0e9d9f1, #2482). Phases 2 to 4, the Remix renderer, replacing assets and a second game, have no code on any branch.

Left: Phases 2 to 4.

Held by: Nobody.

Test: make CC=gcc GAME_NAME=ci ge-scene-selftest -> PASS (7 records, 11 submissions, 38 fixed-function rows).

Files: `src/rt/ge_scene.h`

### #1386 One owner for the utility dialogs

Milestone v0.2.0. Verdict: NEEDS:psp.

The structure is done on main: one dialog slot, busy and wrong-type answers, status that follows completion, size and range checks, abort and cancel cleanup (src/rt/hle_utility.c:320-345, 577-605, 1345-1374). What is left is a list of values no PSP run has settled. The runs of 1 December (netconf boot 278, game sharing boot 280, savedata boot 286) are only in a comment: the register still says NOT_RUN for cases 189 and 190, and the code still calls the game-sharing result unmeasured (line 1047).

Left: PSP: cases hle-utility-busy (234) and hle-utility-args (232), and the vblank rows. Without a PSP: put the three December runs into docs/HARDWARE_ORACLE.md and the manifest, and use the measured endings where a dialog is declined.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_utility.c`, `docs/HARDWARE_ORACLE.md`, `tools/psp_oracle/manifest.json`

### #1731 Compatibility summary for the whole library

Milestone v0.2.0. Verdict: PARTIAL.

The generator, its privacy tests and the disc check are on main, and the table exists, but it is still the one of 31 October with no commit or settings. The player has no screen to import a newer disc list.

Left: A new whole-library sweep with a release plan (private), and the import screen in the player.

Test: NOT_RUN: the open points have no code

Files: `src/player/player_state.c`, `src/player/ui/`, `src/core/nk_disc_verify.c`, `docs/COMPATIBILITY.md`

### #1732 Hot Shots Tennis at 60 updates a second

Milestone v0.1.1. Verdict: NEEDS:disc.

Shipped and released (package 17.0.0-pre1, 797 sites, not Experimental). The public-code items the owner listed on 2026-11-15 are mostly done; what is left is title data and measured runs, above all the second player's random-number rate.

Left: 1) Find why the second player's generator advances about 5 percent too often, or accept it. 2) One quiet-PC pair (Authentic and Ace) on 17.0.0-pre1 through tools/enhancement_package.py --compare-rates. 3) The nine open sites. 4) A person's check of late pad. 5) Two small public leftovers: one contract line and four soft-shadow tests.

Test: NOT_RUN: the open points need the disc; no Vulkan here for the soft shadow cases

Files: `docs/ENHANCEMENT_CONTRACT.md`, `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc`, `tests/native/ace_selftest.c`

### #1791 Mouse aiming and a second stick

Milestone v0.2.0. Verdict: PARTIAL.

#6145 finished the second stick and mouse-to-buttons part (schema 8, src/core/nk_input_profile.h:111 and 395). Binding a mouse button on the Controls page, gyro and keyboard-and-mouse presets are not built, and the per-game aiming package is only an open draft from an outside contributor (#3534).

Left: A mouse button bound from the Controls page; gyro aiming; presets per game; the native-aim reference package with its evidence; a how-to for such packages.

Held by: Layer 2: PR #3534 by FractalEngineer, waiting for an answer since 2026-12-20. Layer 1 leftovers: nobody.

Test: ./test_input_settings -> exit 0 on main; ./test_player_state as an ordinary user -> passes (exit 77, only the git-status case not run)

Files: `src/player/input_settings.c`, `src/player/main.c`, `src/player/ui/scr_settings.c`, `src/ui/nk_ui_text.h`, `tests/native/test_input_settings.c`, `tests/native/test_player_ui.py`

### #1892 LittleBigPlanet plays through the launcher

Milestone v0.1.1. Verdict: NEEDS:disc.

Three of the four stages are done and the owner has played it from the v0.1.0 launcher. The one thing left on the list is a whole level at its own speed; the online part he named has its own issue (#5679), whose calls landed today in 15b868ddc.

Left: One level played by hand from its start to its scoreboard on today's main, with the performance readout on and COMPAT_PATCH_REPORT fired=0: 5 to 10 minutes at the PC.

Test: NOT_RUN: needs the disc

### #1931 LittleBigPlanet at 60 updates a second

Milestone v0.2.0. Verdict: NEEDS:disc.

Package 0.5.0-pre10 ships as Experimental and off by default. The version that ships has never been measured at rate, 27 of its sites are checked against the program only, and the reading of 2026-12-10 found more places (sound clock, emitters, Sackboy's easing) that nobody has tried.

Left: All of the open points above. For the switch to lose its Experimental tag: a quiet-PC pair of the shipped version, then the gadget survey.

Test: NOT_RUN: needs the disc and a quiet PC

Files: `tools/enhancement_package.py`, `tools/test_enhancement_package.py`, `docs/ENHANCEMENT_CONTRACT.md`

### #2051 32-bit depth against flickering surfaces

Milestone v0.2.0. Verdict: NEEDS:disc.

Every line of the issue's own 'Done when' is met on main: off by default, the two synthetic fixtures, 16-bit reads for the game and the contract sections 10.20 and 11.3.12. Of the later list the settings exist too (ce7e8304e). What is left is a look at real games and the owner's admission of the option.

Left: A run of a few games with 32-bit depth on, then the admission under section 11.2.

Test: gpu-coherence-selftest --case host-depth: NOT_RUN, no Vulkan driver here.

Files: `docs/ENHANCEMENT_CONTRACT.md`

### #2081 Temporal upscaling (FSR 3.1) as an Enhanced option

Milestone v0.3.0. Verdict: PARTIAL.

Main holds the FSR 3.1.6 upscaler and frame generation passes with their tests, the draw matcher and the motion tap, but nothing in sdl3vk.c, gui.c or ace.c calls them; joined-next adds no caller either. The owner parked the issue on 30 November until #1272's draw matching lands, and #1272 is open.

Left: Everything between the passes and the picture: motion vectors from matched draws, a reactive mask, jitter for draws that are only shown, the option, and the comparison that guest memory stays the same.

Held by: Parked by the owner until #1272's draw matching is in use. Nobody works on it.

Test: make CC=gcc GAME_NAME=ci fsr3-host-selftest -> PASS on main (CPU side only).

Files: `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/gpu_sdl3vk/ge_gpu.c`, `src/rt/ge.c`

### #2110 Sharp game text

Milestone v0.2.0. Verdict: NEEDS:disc.

The renderer part is on main (glyphs=on, #2253, #2524). #6149 adds the setting for the library and each game and the proof on the turbo clock (669e16b38, from #5819). The runs of the two games, a sweep of the library, the cost of the first picture with rebuilt text, and the owner's admission are left.

Left: After #6149 lands: Hot Shots Tennis and LittleBigPlanet at 4x with the option off and on, a short sweep, the first picture's cost, then the admission.

Held by: PR #6149 (from #5819).

Test: gpu-glyph-selftest: NOT_RUN, needs SDL3 and a Vulkan driver.

Files: `docs/ENHANCEMENT_CONTRACT.md`

### #2111 Sharper movies that the graphics chip draws

Milestone v0.2.0. Verdict: NEEDS:disc.

Main finds both ways a movie reaches the screen (f4699c8a3, 704930c76). #6149 adds the setting, movies converted in strips or drawn through another view of video memory, and a rule against plain colours (4225ff8ca and three fixes, from #5819). The two intros, the cost at 4K while recording and a look at the picture are left.

Left: After #6149 lands: record both intros with SR_DETERMINISTIC_CLOCK=1, option off and Anime4K; measure 4K; look at the picture. #5819 notes that at 4x on a 1080p screen the option does nothing.

Held by: PR #6149 (from #5819).

Test: make display-smoke-movie: NOT_RUN, needs SDL3 and a Vulkan driver.

Files: `src/rt/mpeg.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #2135 Tennis title logo: voices differ from a PSP's

Milestone v0.2.0. Verdict: NEEDS:psp.

The level gap is closed (#2158); the samples still differ and the voices were 1.5 to 2 dB high on 7 November. Much of the mixer changed since: envelopes, smooth steps between samples, noise and nine kinds of reverb (#6144). Nobody has compared the logo again, so the remaining gap is unknown.

Left: First capture the logo again with today's main and compare it with the stored PSP capture. If the voices still differ, measure level, envelope and pan of the 14 starts on the PSP.

Test: NOT_RUN: needs the game and a PSP

Files: `src/rt/hle_audio.c`

### #2137 Ace: play the mix without the PSP's clipping

Milestone v0.2.0. Verdict: NEEDS:disc.

The feature is on main (#2446, #2609): peak=limit in src/rt/audio_sdl3.c:638 and src/rt/driver.c:811, with 'Unclipped sound' in the settings, off by default. One check on the real title is left. It was made to wait for #2135, but it only needs the game.

Left: Play the Tennis title logo with 'Unclipped sound' on, record the output, count full-scale samples and measure the music section.

Test: NOT_RUN: the audio self-test needs SDL3

Files: `src/rt/audio_sdl3.c`

### #2144 Public homebrew corpus smoke-tested in hosted CI

Milestone v0.2.0. Verdict: PARTIAL.

One sample (gu-cube) passes in hosted CI with a record. PR #6155 adds the hosted step for controller-basic and audio-polyphonic, but both stay 'unmeasured' in the manifest and in the table until a hosted run is recorded, so #6155 only tracks this issue.

Left: After #6155 lands and one full or nightly run is green: add the expected.evidence records (commit, environment, gate, checks, run link) for controller-basic and audio-polyphonic, and turn their two table rows to pass. Then all 'Done when' points hold.

Held by: PR #6155 (claude/ci-round-20261228, 28 December) for the hosted step; nobody for the record afterwards

Test: python3 -m unittest tools.test_homebrew_corpus -> 45 tests OK, 3 skipped (needs PSPDEV)

Files: `tests/fixtures/homebrew_corpus/corpus.json`, `docs/COMPATIBILITY.md`, `tools/test_homebrew_corpus.py`

### #2150 Graphics presets

Milestone v0.2.0. Verdict: PARTIAL.

The five presets, Custom, old settings files, the player guide and the notes for a refused setting are on main (table at src/player/player_state.c:3666, notes from :3706). What is left is a measurement on two kinds of small GPU and two values that wait for features in #6149.

Left: The two measurements and the review of Low and Handheld; the two values once sharp game text and sharper movies stop being Experimental; the optional suggestion.

Test: ./test_player_state (holds test_graphics_presets) as an ordinary user on main -> passes (exit 77, only the git-status case not run)

Files: `src/player/player_state.c`

### #2298 HDR output with a fixed white brightness

Milestone v0.3.0. Verdict: NEEDS:windows-pc.

On main since today (#6144): the HDR10 window, the setting (200, 300, 400 nits, off by default), hdr10.comp, the choice over fake surface lists and the SDR-to-PQ check, and the SETUP.md note. The issue also asks for a check on an HDR display with an NVIDIA card, which #6144's text lists as not run, and for a setting that shows only where the display has HDR; today the row is always there and says that it has no effect.

Left: One look on an HDR display, and the owner's word on the row that always shows.

Test: make gpu-capture-selftest: NOT_RUN, needs SDL3 and a Vulkan driver.

Files: `src/player/player_state.c`

### #2299 Low latency mode through Vulkan

Milestone v0.3.0. Verdict: NEEDS:windows-pc.

On main since today (#6144): the setting, the choice by extension query (sdl3vk_pick_latency_path), a skip of frames that stay queued through VK_KHR_present_wait, the Queue row of the performance display and tests with fake extension lists. Reflex and Anti-Lag are left out on purpose, with the reason in the contract (section 10.26), and the measurement on the owner's NVIDIA PC doesn't exist.

Left: Before and after figures from a real display (SR_LOW_LATENCY=measure, then on), and the decision on Reflex and Anti-Lag. joined-next and #6149 only change how it works beside the smooth pace.

Test: make gpu-capture-selftest: NOT_RUN, needs SDL3 and a Vulkan driver.

Files: `src/rt/gpu_sdl3vk/sdl3vk.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #2302 Hot Shots Tennis: draw what the wider view shows

Milestone v0.3.0. Verdict: NEEDS:disc.

The three code and wording items from the reviews are on main and the hook-off case is tested, but no culling package ships (assets/enhancements has only the two 60hz files) and contract 11.3.6 still says 'Not Yet Admitted'. The finding of 2026-12-10 adds that a full widescreen part must change three things together.

Left: Two courts, three aspects, hook off and on, frame times, on the PC with the disc; then the owner's look at the clips; then the private package's admission as assets/enhancements/ucus98701-cull.json.

Test: NOT_RUN: the graphics self-test needs Vulkan, which is not here

Files: `assets/enhancements/ucus98701-cull.json`, `docs/ENHANCEMENT_CONTRACT.md`

### #2397 Runtime differs from the PSP reads of 10 November

Milestone v0.2.0. Verdict: PARTIAL.

Everything but one line is on main: pools, block limits, the second run's table, the NaN sprite, three standard handles, and a module that ends itself (#6144). Drawing-list signals 1 to 3 and sceGeContinue are done only in wave-2 commit 37ccdab99, which cites the run of boot 461. That run is not in the register: docs/HARDWARE_ORACLE.md still says NOT_RUN for ge-signal-handlers, on main and in wave 2.

Left: Land 37ccdab99, and write the boot 461 run into docs/HARDWARE_ORACLE.md and tools/psp_oracle/manifest.json. Then every line is done and the issue can close.

Held by: wave2 37ccdab99 (2026-12-27); the raw record of boot 461 is private

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `docs/HARDWARE_ORACLE.md`, `tools/psp_oracle/manifest.json`

### #2575 Release archives by content, sanitizer probe, static analysis, practice notes

Milestone v0.2.0. Verdict: PARTIAL.

Stage 1 is on main (#3018) and most of stage 3 (#3165). PR #6155 brings the sanitizer proof and an on-request static analysis job, and its own docs/CI.md says a nightly run and a list of accepted findings stay open.

Left: Triage of about 190 cppcheck and clang-tidy findings into a reviewed list, then the nightly run; the ad hoc server note; the Steam Deck and Steam Input paragraph; packaging facts on #306 and #329.

Held by: PR #6155 for stage 2's first half; the rest is free

Test: NOT_RUN: the stage 2 tests are only on PR #6155. Its last hosted run (52313215771) FAILED in 'Quick Python tests': SanitizerLivenessTests, clang -fsanitize=undefined, 3 failures about 'pointer-overflow'.

Files: `docs/ONLINE_FEATURES.md`, `docs/SETUP.md`, `.github/workflows/ci.yml`, `docs/CI.md`

### #2576 Controllers SDL does not know, chords, a file browser for the controller, confirm button

Milestone v0.2.0. Verdict: PARTIAL.

Stages 1 and 2 landed in #6145: the confirm button choice (src/player/player_state.c:4284) and the button-by-button setup with gamecontrollerdb.txt. Stage 3 (file browser) and stage 4 (chords, input profile schema) have no code on main or on any branch.

Left: Stage 3, stage 4, the two-identical-controllers test, and one try with a real unknown controller.

Held by: Nobody holds stages 3 and 4.

Test: Player UI tests NOT_RUN here: no SDL3. Hosted CI ran them green on the head of #6145 (f564128f6e51).

Files: `src/player/main.c`, `src/player/player_state.c`, `src/player/ui/ (a new screen, new path)`, `src/ui/nk_ui_text.h`, `tests/native/test_player_ui.py`

### #2577 Read saves that a PSP encrypted

Milestone v0.2.0. Verdict: PARTIAL.

Stage 2 is on main (#6137): src/core/nk_psp_savecrypt.c reads modes 1, 3 and 5 on made-up keys, and nothing calls it. Of stage 1, 'Add a save' copies one folder and asks when it may be another game's save; it does not read a whole Memory Stick, and I found no message about an encrypted save while importing. Stages 3 and 4 wait for a PSP run and the maintainer's look at the key rows.

Left: Stage 1 can be written now, with its new sentences for the maintainer. Stage 3 needs a probe that saves known text under a synthetic key, then stage 4.

Test: make CC=gcc savecrypt-selftest -> 92 checks, 0 failures

Files: `src/player/player_state.c`, `src/player/ui/scr_remove.c`, `src/rt/savedata.c`, `src/core/nk_psp_builtin_keys.c`

### #2578 Faster drawing paths: no discard, pipelines ahead, a check at start

Milestone v0.3.0. Verdict: NEEDS:gpu.

All three stages are written and tested in #6149, each off by default (7cdbd6eed, df80a6c69, c83e5001a and fixes, from smooth-graphics-r6): SR_GPU_KILL_VARIANTS, SR_GPU_PREWARM with SR_GPU_NO_PREWARM, SR_GPU_STARTUP_CHECK. Each stage's evidence is the owner's figures on a real card. #6149's text names neither the issue nor the switches.

Left: After #6149 lands: the three measurements, then a decision per switch.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December)

Test: gpu-coherence-selftest --case kill-variants, startup-check: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #2579 Faster loading and a fast forward you can set

Milestone v0.3.0. Verdict: PARTIAL.

Automatic fast loading is on main (#2965, contract section 10.15.1), and so is a fast-forward speed of 2x to 8x since #6059 (src/rt/sched.c:2121-2145, src/player/player_state.c:5296). What is missing is proof on a real screen and in real games.

Left: One run with VSync on that shows the reached speed, and load times of two games with Automatic off and on.

Test: sched-selftest NOT_RUN here: no SDL3; hosted CI ran it green on f564128f6e51

Files: `docs/ENHANCEMENT_CONTRACT.md`

### #2580 Texture packs, a pixel-art scaler and colour controls

Milestone v0.3.0. Verdict: PARTIAL.

Stages 1 to 3 landed today in #6144 (from #5823): DDS files with DXT1, DXT3, DXT5 and BC7 (src/rt/texrepl_dds.c), images of any size up to 2048 pixels with mip levels, and finding a pack with a count of missing images. Stage 4 (the MMPX scaler) and stage 5 (brightness, contrast, saturation, gamma) have no code on any branch.

Left: Stage 4 as plain C beside xBRZ with a test in tex_scale_selftest; stage 5 with a shader; the worker thread; the owner's look.

Held by: Nobody.

Test: texrepl-selftest covers stage 1 to 3 without a graphics card; NOT_RUN here (not needed for the verdict).

Files: `src/rt/gpu_sdl3vk/tex_scale.c`, `src/rt/gpu_sdl3vk/tex_scale_selftest.c`, `src/rt/ace.c`, `src/player/player_state.c`, `CREDITS.md`

### #2595 Rollback for ad hoc games

Milestone v0.3.0. Verdict: FREE.

No rollback code exists. It needs save states that can be taken and loaded many times a second (#2146, being worked on in claude/eloquent-fermi-x2n63m, not on main) and a run that repeats exactly from the same inputs.

Left: The whole feature, after #2146 lands. The person who asked was promised a note once save states or ad hoc play can be tried with the reference game.

Held by: nobody for rollback; the save states it needs are in the lead's list (#2146)

Test: NOT_RUN: nothing to test

Files: `src/rt/hle_network.c`, `src/rt/nkstate.c`

### #2639 Cheats for every game

Milestone v0.2.0. Verdict: PARTIAL.

Main has the reader, the every-frame writes, the refusals, the switch, the downloaded database and the Cheats page of a game (bd2523ce6, 8c89c35f8, 000732e8d). The wave-2 commit dbd14f8a7 adds the pause-menu page and code changes at build time. The cheat list that should ship inside the player exists nowhere.

Left: The curated list: its entries, the right to ship them, the copy in the packages, and its update file. dbd14f8a7 starts from an older base and has to be joined with today's main first.

Held by: codex-wave2 (dbd14f8a7, 2026-12-28) for the pause menu and the build-time part; nobody for the list

Test: make CC=gcc nk-cheats-selftest (on 6149's version) -> 935 checks passed. dbd14f8a7 itself NOT_RUN

Files: `assets/`, `src/player/cheat_db.c`, `src/player/player_state.c`, `docs/SETUP.md`

### #2640 Replace named stops with known behaviour

Milestone v0.2.0. Verdict: PARTIAL.

Six of the eight listed lines are done, three of them recorded on a PSP (#2645, #1807, #1895, #3176). Two are still as they were: registering a handler on the drawing chip's interrupt stops by name (src/rt/hle_kernel_interrupt.c:155 and 224), and sceKernelLoadModuleBufferUsbWlan is refused (src/rt/hle_kernel_module.c:3051). #325, which the first one waited for, is closed.

Left: Deliver line 25 to registered handlers, now that finish and signal events come as interrupts (best after wave-2 37ccdab99, which edits the same code), and load a module from a buffer through the existing loader.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_kernel_interrupt.c`, `src/rt/hle_ge.c`, `src/rt/hle_kernel_module.c`, `tests/native/hle_thread_selftest.c`

### #2648 Starter tasks that need no disc (standing list)

Milestone v0.2.0. Verdict: PARTIAL.

Five of the six lines are done. The line 'a notice when Vulkan runs on the CPU' is still unticked although it landed as a8070f3f4 (#2944). Only the Flatpak line is open.

Left: The Flatpak line: look under $HOME/.var/app/com.valvesoftware.Steam/ too and name both when a native and a Flatpak Steam hold accounts, with two new checks in tests/native/test_steam_shortcuts.c. Then the list is empty and can be closed or refilled.

Held by: Free until 30 December, reserved for outside contributors (owner's comment of 28 December); after that his agents take it

Test: NOT_RUN: a tracker; the open line has no code

Files: `src/core/nk_steam_shortcuts.c`, `src/core/nk_steam_shortcuts.h`, `tests/native/test_steam_shortcuts.c`, `docs/SETUP.md`, `docs/LINUX_DEVELOPMENT.md`

### #2748 Screen readers in the launcher

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

On main since #5749: on Windows the launcher answers UI Automation with every control's name, role and state and tells when the focus moves (src/player/ui/player_ui_access.c, ACCESSIBILITY.md:100-109). No screen reader has been tried.

Left: Move through the library, the setup, Settings and an error card with Narrator and NVDA, change a switch and a volume, and write the versions into ACCESSIBILITY.md.

Test: NOT_RUN: Windows only

Files: `ACCESSIBILITY.md`

### #2750 Performance baseline with every release

Milestone v0.1.1. Verdict: NEEDS:disc.

The windows, the guarded one-command measurement and the release step are on main. No number has been recorded: docs/COMPATIBILITY.md:289 still says the first measurements are pending.

Left: On his PC with his discs: prepare the private plan, run the command on released v0.1.0 and on the v0.1.1 candidate, put the printed rows into the table and link them from the v0.1.1 notes.

Test: NOT_RUN: needs the two private titles

Files: `docs/COMPATIBILITY.md`

### #2807 Reviewed status for all other system functions

Milestone v0.2.0. Verdict: PARTIAL.

Down from about 235 to 23 unreviewed functions on main; the landings do not change the 23. Many have public recordings (pspautotests for sceAtrac and sceMpeg). The two comparison items carried over from #2148 are not started: src/rt/domain_mode.c:311 compares only s0 to s7, gp, sp and fp.

Left: Review the 23 against public recordings and record partial or complete (about one day). Add v1 and float results to the comparison, and the switch for started modules.

Test: own count over tools/import_audit_baseline.json -> 23 unreviewed

Files: `tools/hle_registry_meta.py`, `tools/import_audit_baseline.json`, `src/rt/domain_mode.c`, `src/rt/hle_audio_codec.c`, `tests/native/hle_thread_selftest.c`

### #2810 Steam artwork from SteamGridDB

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

Every acceptance line is in b11c4be0a (#6145): src/player/steam_art.c, the setting, the consent page, the two hosts, refused redirects and other hosts, size limits, and a question before a picture is replaced. #6145 kept it open on purpose: nobody has used it with a real key, and the Windows key store was only tested through a stand-in.

Left: One try on Windows with a real SteamGridDB key: search, pick a cover, see it in Steam, restart Nakagawa and find the key still there.

Test: test_cover_art -> ALL COVER ART TESTS PASSED (6 steam_art cases); python3 -m unittest tools.test_prereq_fetcher -> 105 OK. The UI test needs SDL3: NOT_RUN

### #3034 60 FPS package for Elite Squadron (20 to 60)

Milestone v0.2.0. Verdict: NEEDS:disc.

The game runs at three VBLANKs per update. Since 15b868ddc a version 2 package can be built for that ratio, but the one form this issue asks for, a single rate-setting site, is still refused by name, and the package itself needs the disc.

Left: 1) rate_setting in the planner (stage 7 of #3291). 2) The private package. 3) The paired runs on the disc.

Test: python3 -m unittest tools.test_timing_package -> OK, 79 tests

Files: `tools/timing_package.py`, `tools/test_timing_package.py`, `tools/codegen.py`, `docs/ENHANCEMENT_CONTRACT.md`

### #3244 Ace Combat Joint Assault's flight runs at 10 pictures per second

Milestone v0.2.0. Verdict: PARTIAL.

The batch splits that the title names are gone on main (#3246, interlock_orders in ge_gpu.c), and #6149 adds the review's follow-ups. The issue's own measurements then showed that most of the time is ge.c's vertex work, and the owner chose on 30 November to make that cheaper first; #3267 (quiet VRAM vertices) and #2378 (vertex cache) are the only steps on main, and the flight has not been measured since.

Left: Make vertex decode, transform and clipping in ge.c cheaper without changing a pixel, then measure the flight again.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December) holds the follow-ups; nobody holds the front end.

Test: gpu-coherence-selftest: NOT_RUN, no Vulkan driver here.

Files: `src/rt/ge.c`, `tests/native/ge_cpu_profile_validate_selftest.c`

### #3282 Stencil draws go to the software renderer (Dissidia, WipEout Pulse)

Milestone v0.2.0. Verdict: NEEDS:disc.

After #3292 on main and #5761 in #6149 one kind of stencil draw is still drawn in software: several stencil passes, with the alpha or colour test on, textured from the framebuffer it draws, where the clip area covers the texture (stencil_gpu_supported, ge_gpu.c:11834 in #6149). Which state the named games use was never captured, and Dissidia has not been measured since.

Left: After #6149 lands: measure Dissidia, WipEout Pulse and Monster Jam. If a 'stencil' fallback is left, take the state from the log and draw it on the GPU.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December)

Test: gpu-coherence-selftest --case stencil-own-texture: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #3283 Colour-test draws stay on the software renderer (NBA, Platypus, Gradius)

Milestone v0.2.0. Verdict: PARTIAL.

Platypus and Umihara run at full speed on main (#3302), and #6149 draws mixed filters, even fog and points on the GPU. Smooth vertex colours, mip levels, uneven fog and a mixed filter that changes inside a triangle still go to ge.c (color_test_colour_inexact, ge_gpu.c:11875 in #6149), and by the issue's own count those are all of NBA's 12,000 to 13,700 primitives a picture.

Left: Exact smooth colours and exact mip levels in psp.frag under the colour test (the sheet and level code of #6149 is a start), then the titles again.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December) holds the finished part; nobody holds the rest.

Test: gpu-coherence-selftest --case color-test: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/shaders/psp.frag`, `src/rt/gpu_sdl3vk/ge_gpu.c`, `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc`

### #3284 Textured lines go to the software renderer (Dead or Alive Paradise)

Milestone v0.2.0. Verdict: NEEDS:disc.

#6149 draws linear, antialiased and colour-tested lines with every texture function on the GPU (line_forced, ge_gpu.c:13639 in #6149); that is the kind that Dead or Alive Paradise draws 16,472 times a picture. Only lines with mip levels, lines textured from their own framebuffer and clear-mode lines stay on ge.c. The game has not been measured since.

Left: After #6149 lands: measure the opening beach scene. #5754's text also names one copy of the picture for each line that crosses another as cost that is left.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December)

Test: gpu-coherence-selftest --case lines and gpu-line-mutants: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #3286 Drawing into main memory goes to the software renderer (flOw)

Milestone v0.2.0. Verdict: NEEDS:disc.

#6149 draws into a framebuffer in main memory on the GPU and writes it back before anything else reads it (3e4073ab8 and fixes, target_place_supported and ram_fb_feedback in ge_gpu.c). Whether flOw gets faster, and why it stops showing new pictures after about 70 seconds, is not known.

Left: After #6149 lands: run flOw and Payout, note the ram_fb fallback, the GE time and whether pictures stop.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December)

Test: gpu-coherence-selftest: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`, `src/rt/ge.c`

### #3287 Pictures with rows over 512 pixels go to the software renderer (Silent Hill)

Milestone v0.2.0. Verdict: NEEDS:disc.

#6149 draws rows of up to 1024 pixels on the GPU (61f9fefe0; GEGPU_FB_MAX_STRIDE in ge_gpu.c), with a synthetic test. A depth buffer with rows over 512 pixels still goes to ge.c. The two games have not been measured.

Left: After #6149 lands: run both games and check that no wide_stride fallback is left. If it is, the depth buffer probably shares the wide row, and that case has to be drawn too.

Held by: PR #6149 (claude/third-round-20261227, a056151f5 of 28 December)

Test: gpu-coherence-selftest: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #3288 18 to 36 ms of graphics work per picture without a fallback (Tekken 6)

Milestone v0.2.0. Verdict: PARTIAL.

Three pieces are on main: one memory check per window of list words (#3305), targets that keep their images when the stride or format changes (1f5faf05c, #3467), and the per-draw vertex cache (#2378). The diagnosis of 29 November named ge.c's vertex decode, lighting and command dispatch for Tekken 6 and readback waits for Super Stardust; nothing later touches the first, and no title was measured again.

Left: A cheaper front end in ge.c (the same work as #3244's option 1), then the titles again.

Held by: Nobody.

Test: ge-cpu-profile-validate-selftest (counters of the front end) -> PASS on main; no test for the cost itself.

Files: `src/rt/ge.c`, `tests/native/ge_cpu_profile_validate_selftest.c`

### #3290 60 FPS package for Crystal Defenders (15 to 60)

Milestone v0.2.0. Verdict: NEEDS:disc.

Step 2, the route, is decided and the ratio of four now builds for one interval. This game picks 1, 2, 3 or 4 VBLANKs per scene from one variable, and a package with several intervals is still refused by name.

Left: Several intervals (stage 9 of #3291) in the planner and the runtime, then the site work and the wave 1 comparison on the disc. The PSP check in the comment (4.0 VBLANKs per map update in wave 1) is a nice to have.

Test: python3 -m unittest tools.test_timing_package -> OK, 79 tests

Files: `tools/timing_package.py`, `tools/codegen.py`, `src/rt/hle_route.c`, `tools/test_timing_package.py`

### #3291 Frame-rate packages for any stock rate

Milestone v0.2.0. Verdict: PARTIAL.

Today's 15b868ddc joined the format and the arithmetic, so a package with one stock interval of 2 to 8 VBLANKs builds, and four commands draft, extend, check and compare one. Two of the six requirements are still refused by name, and step 3 (the first packages) has not started.

Left: Several intervals with a selector; rate_setting; motion transforms above a ratio of 2; the end-of-run rate line; a candidate finder; a version 2 package in the hosted display smoke (it uses version 1 only).

Held by: Nobody: the rate-packages branch is fully in main

Test: python3 -m unittest tools.test_timing_package -> OK, 79 tests

Files: `tools/timing_package.py`, `tools/test_timing_package.py`, `tools/codegen.py`, `src/rt/hle_route.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #3322 About 290 whole depth readbacks per picture (Little Britain)

Milestone v0.2.0. Verdict: NEEDS:disc.

Since #6060 a small access to a depth buffer copies only the rows it needs, and readbacks are counted by what made them necessary (d2c79fe7d, 99ce2e450, both inside 434a56c94). Little Britain has not been measured since, and which access it is was never pinned.

Left: Run the first race with SR_GPU_STATS=1 and read the counts by cause. If hundreds of small readbacks and waits are left, they have to be joined, because each still waits for the graphics card.

Test: gpu-coherence-selftest --case depth-partial-users: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #3324 Platypus's picture alternates with its title graphics

Milestone v0.2.0. Verdict: NEEDS:disc.

No commit or branch names it. Since it was filed, #3302 moved Platypus's colour-test draws to the GPU, and #6060 changed which of two overlapping pictures is shown, so the fault may be gone or may have changed; only a run of the game shows that.

Left: The run that the issue describes, on today's main, with both renderers.

Test: NOT_RUN: needs the game.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #3365 Online play for Hot Shots Tennis

Milestone v0.2.0. Verdict: DECISION.

Stage 0 is done (38713d6a1), a whole match was played by two copies on one PC (17 December), and #5954 records matches between a PC and an Android handheld over socom.cc. Stage 1's invite code was never built and has its own issue now (#5830). The label still says that you have to decide.

Left: Invite link (#5830), an answer to the first-setup question, one recorded session against PPSSPP, one match with four devices.

Held by: PR #6149 for the parts marked landing

Test: NOT_RUN: needs the disc and several devices

### #3366 Mega Man Maverick Hunter X, start to end

Milestone v0.2.0. Verdict: NEEDS:disc.

No runtime fault is known. The last run (2026-11-30) ends at the opening stage's mid-boss because the script loses, not because something stops. Three fixes since then make a new run worth while.

Left: One playthrough on today's main: opening stage, stage select, one Maverick stage, save, close, reload, then the rest to the credits. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill.

Test: NOT_RUN: nothing on main claims to settle this

### #3367 LocoRoco, start to end

Milestone v0.2.0. Verdict: NEEDS:disc.

The issue's first sentence is out of date: the game has had a compatibility row since 2026-12-12 (2f1766080, docs/COMPATIBILITY.md:271, Experimental). Nothing past the first level's first prompt has been run.

Left: Play the first level to its goal, see the results and the map, save, close and reload, then the whole game. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill.

Test: NOT_RUN: nothing on main claims to settle this

### #3387 Game data install

Milestone v0.2.0. Verdict: NEEDS:psp.

The first half of the maintainer's decision is on main: the install is declined with a notice, a cancelled result and the log line GAMEDATA_INSTALL_UNMEASURED, and nothing is copied (src/rt/hle_utility.c:776-828, #3732). The real install waits for a PSP run by his decision of 1 December, because the result word, the progress fields and the status sequence were lost when the console hung on boot 284. #6144 did not change this.

Left: A PSP run of the attended install case that reads the status while it draws and ends without a button press; then the install itself.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_utility.c`, `src/rt/savedata.c`, `tests/fixtures/psp_oracle/probe_hle_measure.c`

### #3390 macOS: the seven gaps found by pataport

Milestone v0.3.0. Verdict: PARTIAL.

Four of the seven points landed today. The other three are in PR #5317, except one line: its Makefile still starts 'python', which macOS does not have. The PR says Tracks, not Closes.

Left: Land #5317, then one line in the Makefile (use python3 where python is missing) or a sentence in SETUP.md that a Mac passes PYTHON=. A run on a Mac exists only as the contributor's report.

Held by: PR #5317 (head 131ae84c7, 2026-12-28, main merged in by the owner)

Test: python3 -m unittest tools.test_native_host_backends -> OK, 38 tests, 3 skipped (Linux; includes the portability check). Nothing ran on macOS here

Files: `Makefile`, `tools/test_build_system_parity.py`, `docs/PLATFORMS.md`

### #3392 Enhancement packages: small byte patches over the user's disc files

Milestone v0.3.0. Verdict: PARTIAL.

The local form landed today in #6145 (from commit 0e2adce85): byte_ranges in the package schema, whole-file digests before and after, a drafting command, checks once at start and patched bytes on every read (iso_set_overlay in src/rt/iso_public.c), described in contract sections 9.6.1 and 11.3.15. There is no switch in the launcher, the published form is refused, and files in several pieces on the disc are not patched.

Left: The launcher switch first; then the published form; several extents only if a package needs it.

Held by: Nobody. #3401 (captions) has the same missing switch.

Test: python3 -m unittest tools.test_enhancement_package holds the cases; NOT_RUN here (the verdict rests on the open points).

Files: `src/player/player_state.c`, `src/player/player_ui.c`, `src/core/nk_launch.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #3396 Hold a 60 FPS game at its own speed while a movie plays

Milestone v0.3.0. Verdict: HELD.

Draft PR #5390 holds the only accepted step, the contract entry (commit 2cb21fb79, 21 December). The owner wrote on 28 December that the design is accepted and gets built when a game needs it. The PR no longer merges: it conflicts in docs/ENHANCEMENT_CONTRACT.md, and the number it uses, 11.3.14, is Smooth Lines on main now.

Left: Renumber and land #5390. The rest waits for a game that needs it.

Held by: PR #5390 (docs/media-hold-contract-3396-20261221), last commit 2026-12-21

Test: NOT_RUN: nothing to run for an open item

Files: `docs/ENHANCEMENT_CONTRACT.md`

### #3407 Faster software renderer: nine paths

Milestone v0.3.0. Verdict: PARTIAL.

Path 5 (only the pixels inside the clip area) is on main since #6144 (src/rt/ge.c:3595-3616, 6540), and a plain clear already fills rows (fill_rect_clear_fast, ge.c:6331). None of the other paths exists. The branch perf/lite-software-ge-20261223 (eda0caec1) holds half of path 6, the level-of-detail terms only where mip levels are on, and is in no landing.

Left: Paths 6, 4, 2 and 1 next, one change each, each pixel-identical. Wave 2 (646eceb22, #6099) changes sample_level_f, so path 6 should start after it.

Held by: perf/lite-software-ge-20261223 (23 December) holds part of path 6, unreviewed; nobody holds the rest.

Test: make CC=gcc GAME_NAME=ci ge-cpu-profile-validate-selftest -> PASS (covers the clip area path).

Files: `src/rt/ge.c`, `tests/native/ge_cpu_profile_validate_selftest.c`

### #3444 Android staged plan: from the CI launcher to a game on a phone

Milestone v0.2.0. Verdict: PARTIAL.

Gaps 1, 2, 3, 5 and 8 of the table are closed on main; gap 4 (building on the phone) sits in the stale draft PR 4903; gaps 6 and 7 need a device record. The 'Done when' (a match of Hot Shots Tennis on an arm64 device, recorded in #360) is close: comments of 23 December on #4814 and #4816 describe three-hour matches on a Retroid, but nobody recorded that the disc was picked on the handheld, and #360 has no record.

Left: One recorded device run where the disc is picked on the handheld and the PC-built package is imported there; memory use; building on the phone (#4900). The Android guide (lines 5-7, 17-19, 1465, 1470-1471) still says that nothing was played beyond first screens, which the owner's own comments overtook; the record dropped by 3cb210afb was not replaced.

Held by: gap 4: PR 4903 (draft, last commit 2026-12-17)

Test: NOT_RUN: needs a device and a disc.

Files: `docs/ANDROID_DEVELOPMENT.md`, `docs/PLATFORM_PORTABILITY.md`

### #3452 Super Stardust Portable, start to end

Milestone v0.2.0. Verdict: NEEDS:disc.

No stop is known. The one runtime cost named here, render targets made again five times a frame, was fixed on 2026-12-01 (1f5faf05c) and the speed has not been measured since; #3288 holds the rest.

Left: A person clears the first planet and the four after it, looks at the other modes and the sound, and reads the frame rate on today's main. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill.

Test: NOT_RUN: nothing on main claims to settle this

### #3462 Parodius takes 96 minutes to translate

Milestone v0.2.0. Verdict: NEEDS:disc.

The decided way (faster, same output) is on main: #3477, #6087, and since #6144 entries that share one region share the walk, the plan and the emitted code. Word reads in the regression fall from 363,360 to 4,325, and a made-up game with 300 entries takes 4 to 13 seconds instead of 262. No real game has been timed.

Left: Time one build each of Parodius Portable (ULJM05220) and Frantix (ULUS10039) on main. If both are down to minutes, close; the analyzer change stays an option, not a debt.

Test: python3 -m unittest tools.test_codegen_entry_semantics -k shared_region -> OK

Files: `tools/codegen.py`

### #3465 PAC-MAN Championship Edition, start to end

Milestone v0.2.0. Verdict: NEEDS:disc.

The nearest of the four to closing: every mode plays on main at 60 frames a second and scores are kept (95ad1b29d). What is left is one game that survives to the time limit.

Left: One 5 to 10 minute game that reaches the time limit, Exit Game from the pause menu, and an ear on the sound: about 20 minutes at the PC. Needs the owner's disc and a person at the pad: scripted routes have already gone as far as they can without skill.

Test: NOT_RUN: nothing on main claims to settle this

### #3489 iOS by sideloading

Milestone v0.3.0. Verdict: DECISION.

No iOS code, branch or open PR exists. The only trace on main is a path rule (630ad8aa0, tools/publish_audit.py:3258). docs/PLATFORMS.md still says 'In progress in the iOS lane' and #3688 says 'design only'.

Left: All four stages; stages 2 and 4 need an iPod touch.

Test: NOT_RUN: nothing on main claims to settle this

Files: `docs/PLATFORMS.md`

### #3492 Nakagawa Lite, one game as one installable

Milestone v0.2.0. Verdict: DECISION.

The proposal has been carried out as far as it can as a proposal: step 1 (size on ARMv6K) and step 2 (the Lite profile on a PC host) are on main, and what is left already has its own issues, #4000 (the 3DS route) and #3494 (the fixed-function renderer).

Left: Two lines to move to #4000: the pause menu on the console, and the .cia. One question: the name.

Held by: Draft PR #5643 (less work per pixel) says Tracks for both #3492 and #4000

Test: python3 -m unittest tools.test_lite_profile tools.test_platform_seam -> OK, 20 tests; tools.test_lite_3ds with tools.test_n3ds_export -> OK, 58 tests, 3 skipped

### #3493 An OpenGL ES 3.0 renderer for devices without Vulkan

Milestone v0.3.0. Verdict: PARTIAL.

There is no OpenGL renderer yet, on main or in joined-next. Main has the renderer table (#3532), a presenter that nothing calls (src/rt/gpu_gl/gl_present.c, #3600), and since today the rewrite of the Vulkan shaders for OpenGL with 55 test scenes against the software renderer (#6144, from #5792) and the plan in docs/PLATFORM_PORTABILITY.md. joined-next only makes that test follow newer shader values.

Left: R1, R2 and stages 2 to 6.

Held by: Nobody.

Test: python3 -m unittest tools.test_gl_present: NOT_RUN, needs SDL3 and an OpenGL driver.

Files: `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/gpu_gl/`, `src/rt/gui.c`, `docs/PLATFORM_PORTABILITY.md`

### #3494 A renderer for devices without pixel shaders (New 3DS first)

Milestone v0.3.0. Verdict: PARTIAL.

Main has one piece: src/rt/gpu_fixed/ff_plan.c plans how a draw's colours map to the 3DS's combiner stages, exact or refused by name (1277dde31, #3601), tested on a PC. The design in the issue is marked incomplete, and no driver, no console program and no cost figure exists on any branch.

Left: Finish the design, write the PC model of the combiners, then stage 1.

Held by: Nobody.

Test: make CC=gcc GAME_NAME=ci ge-scene-selftest -> PASS (7 records, 11 submissions, 38 fixed-function rows).

Files: `src/rt/gpu_fixed/`, `tests/native/ge_scene_selftest.c`, `docs/PLATFORM_PORTABILITY.md`

### #3522 Ace for games without a 60 FPS part

Milestone v0.2.0. Verdict: FREE.

Part of the frame is on main: a code-change package can be built and started alone (docs/ENHANCEMENT_CONTRACT.md section 9.9; src/player/player_state.c:4895-4902), and Experimental packages have rules (#3524). The player still offers Ace only when a 60 FPS package exists (src/player/ui/player_ui_nk.c:1573 and 1579, contract line 1103), and nothing labels a part that changes how the game plays.

Left: The player's offer and page for such a package, the gameplay label, switches for each part, the schema fields, and the contract text.

Held by: Nobody for the framework. PR #3534 is its first user and is stuck on it.

Test: NOT_RUN: nothing to run for an open item

Files: `docs/ENHANCEMENT_CONTRACT.md`, `tools/enhancement_package.py (CI-protected)`, `assets/enhancement_package.schema.json`, `src/player/player_state.c`, `src/player/ui/player_ui_nk.c`, `src/player/ui/scr_title.c`, `src/ui/nk_ui_text.h`, `tools/test_enhancement_package.py`

### #3572 Keep disc files with names outside plain ASCII

Milestone v0.2.0. Verdict: NEEDS:mac.

The fix is on main since #6145: such a name is stored in an escaped ASCII form and every reader turns it back (src/rt/asset_index.h:226-317, src/core/nk_iso.c:2586). The old refusal STAGE_NAME_NOT_ASCII is gone from the source. The issue also asks that it works on macOS, and no hosted job runs macOS.

Left: One run on a Mac of test_parsers_hostile and hle-thread-selftest. The stored names are plain ASCII, so macOS has nothing left to fold, but nobody has shown it.

Test: ./test_parsers_hostile -> exit 0, 'ISO staging stores names outside ASCII under their escaped names'; python3 -m unittest tools.test_iso_parity -> 173 tests OK (both on main, Linux)

### #3593 Nakagawa in a web browser

Milestone v0.3.0. Verdict: DECISION.

the owner decided on 2026-12-07 that this stays design only, open as the record, with no milestone. No code, no branch. The milestone field still says v0.3.0, which contradicts that decision.

Left: Nothing to build. The issue only needs its milestone to match the decision.

Test: NOT_RUN: nothing on main claims to settle this

### #3636 Measured comparison page for three games

Milestone v0.2.0. Verdict: NEEDS:disc.

Nothing exists: no page, no commit, no pull request. The one hard requirement is a full Hot Shots Tennis row set from one dated run.

Left: The runs (Nakagawa and PPSSPP with public settings) on his PC, then the page. A new public path also needs his admission.

Test: NOT_RUN: nothing to run

Files: `docs/ (new page)`, `README.md`

### #3681 Ad hoc play across all devices (research)

Milestone v0.3.0. Verdict: DECISION.

The experiment you accepted has reported: two processes meet over a loopback relay (312e70e0b), the home-network host is on main (fba3537bc), and wave-2 commit a16ddf1a5 measures delay, loss and slow players. Everything after that was left undecided until this point.

Left: The real-game table, stages 5, 6 and 7.

Held by: codex-wave2 (a16ddf1a5, 2026-12-28) for stage 3

Test: NOT_RUN: hle_thread_selftest needs the SDL3 headers

### #3688 Shared platform foundation (umbrella)

Milestone v0.3.0. Verdict: PARTIAL.

The contract is on main (5433d246b, docs/PLATFORMS.md) and one seam, movies without Vulkan, landed today in 15b868ddc. The other seams are written but not landed (wave 2, 4e5a0ff8d for #3406), and of the eight targets only part of Linux arm64 and macOS exists.

Left: After wave 2: presentation and input behind one interface, tool discovery, then the targets one by one.

Held by: origin/claude/codex-wave2-20261228 (4e5a0ff8d, 2026-12-28) for the seams; PR #5317 for macOS tools

Test: python3 -m unittest tools.test_platform_seam (with tools.test_lite_profile) -> OK, 20 tests

Files: `docs/PLATFORMS.md`

### #3709 God of War: Chains of Olympus runs at 11 pictures per second on Android

Milestone v0.2.0. Verdict: NEEDS:disc.

Nothing was measured or changed for this title since it was filed. The issue asks for a profile on Windows first and then the fix that it points to; #6149's GPU work and #6060 may change the figures.

Left: A run with SR_PERF=1, SR_GE_CPU_PROFILE=1 and SR_GPU_STATS=1 in the first level, after #6149 lands; then the fix.

Test: NOT_RUN: needs the game.

Files: `src/rt/ge.c`, `src/rt/gpu_sdl3vk/ge_gpu.c`

### #3722 Extras for Hot Shots Tennis (proposal)

Milestone v0.2.0. Verdict: DECISION.

No code and no follow-up issue. Part of the list has since been answered by features for every game: Swapping confirm and cancel is a per-game button mapping today; the second stick can press PSP buttons since b11c4be0a (src/core/nk_input_profile.h:433); the touch pad fits the screen's real size since b11c4be0a (#5859) and can be turned off, but cannot be moved or resized.

Left: The two save-state lines (after #2146) and the between-point scenes (title work).

Test: NOT_RUN: nothing on main claims to settle this

### #3723 Extras for LittleBigPlanet (proposal)

Milestone v0.2.0. Verdict: DECISION.

No code and no follow-up issue. Part of the list has since been answered by features for every game: Swapping confirm and cancel is a per-game button mapping today; the second stick can press PSP buttons since b11c4be0a (src/core/nk_input_profile.h:433); the touch pad fits the screen's real size since b11c4be0a (#5859) and can be turned off, but cannot be moved or resized.

Left: The checkpoint restart (after #2146), and with the disc: whether Fill is enough, and which held-button combinations a second stick would need.

Test: NOT_RUN: nothing on main claims to settle this

### #3724 Extras for Battlefront: Elite Squadron (proposal)

Milestone v0.2.0. Verdict: DECISION.

No code and no follow-up issue. Part of the list has since been answered by features for every game: Swapping confirm and cancel is a per-game button mapping today; the second stick can press PSP buttons since b11c4be0a (src/core/nk_input_profile.h:433); the touch pad fits the screen's real size since b11c4be0a (#5859) and can be turned off, but cannot be moved or resized.

Left: The mission restart (after #2146), and a session with the disc to see whether the second stick setting is enough for aiming.

Test: NOT_RUN: nothing on main claims to settle this

### #3747 A signal handler moves its own list's stall address

Milestone v0.2.0. Verdict: PARTIAL.

Wave-2 commit 37ccdab99 (#2397) lets a signal handler call the list functions as a PSP-3000 answered them (PSP-GE-SIGNAL-HANDLERS-001), and sceGeListUpdateStallAddr on the running list takes effect after the handler returns. On main it is still a named stop (src/rt/hle_ge.c:569). I built that commit and ran the shape of the PSPSDK sample, six handlers that each append a slice and move the stall address: six calls in order, every marker drawn, one finish callback, no stop. That test is not in the commit.

Left: After 37ccdab99 lands: a test cell for the chain (about 30 lines, it passes) and one line on what a PSP answers for another list and for CONTINUE.

Held by: Wave-2 commit 37ccdab99 (27 December). The contributor younesck23 offered to do it on 13 December; the owner's question of 27 December gives a week.

Test: On 37ccdab99, my scratch copy of hle_thread_selftest without the SDL3 thread tests: handlers=6 ids=1..6 marks=6 finish=1 sync=0 stops=0. On main: the call is a named stop by reading.

Files: `tests/native/hle_thread_selftest.c`, `src/rt/hle_ge.c`

### #3750 Game output can fill the disk, display sleep, Windows Security text

Milestone v0.1.1. Verdict: PARTIAL.

Parts 2 and 3 are on main since #3920. Part 1 landed today in #6145: a rebuilt game's run file stays within 16 MiB on Windows, Linux and macOS (src/core/nk_launch.c:2700 on), and files left by an ended launcher are removed (src/player/player_state.c:10485). Android still writes its run log without a limit, and the docs say this issue tracks it.

Left: A size limit for the Android run log. A word from the owner on games built before this: main lets them play without a limit and says so only in the developer log. The text of #6145 says the launcher asks for a rebuild, which the code does not do.

Test: ./test_launch_resolution on main -> exit 0, '320 MiB of output: file 15335743 bytes', ALL LAUNCH RESOLUTION TESTS PASSED

Files: `src/core/nk_platform_posix.c (nk_platform_host_startup, the log thread near line 3289)`, `tests/native/test_posix_process.c`, `docs/RUNTIME_PACKAGING_ARCHITECTURE.md`

### #3833 Save sync over a folder you pick

Milestone v0.3.0. Verdict: FREE.

Decided on 28 December: after v0.1.1, saves go to a folder you pick and come back from it, Experimental. Main has Back up saves and Restore as one ZIP per game, but no setting for a folder and no conflict question; #6149 adds Copy to a folder on Android only (#5879).

Left: The folder setting, writing each game's saves there after a session, reading newer ones before a start, the conflict question, and one try between two kinds of devices.

Test: NOT_RUN: nothing to test

Files: `src/player/player_state.c`, `src/player/ui/scr_settings.c`, `src/ui/nk_ui_text.h`, `docs/SETUP.md`, `android/app/src/main/java`

### #3843 Android Studio inspection export

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

All 14 project errors are answered on main (#3901) and the toolchain archive review landed with #6035 (013dde0c3). What is left can only be seen in Android Studio, plus two product decisions.

Left: Steps 1, 2 (confirmation) and 6 in Android Studio; a decision on landscape on large screens and on whether ChromeOS is a stated target; which incubating Gradle APIs remain.

Test: NOT_RUN: Android Studio and an SDK are not here

Files: `docs/ANDROID_DEVELOPMENT.md`, `android/app/src/main/AndroidManifest.xml`

### #3897 Android TV as a launcher target

Milestone v0.3.0. Verdict: FREE.

Nothing is built: main has no banner and no TV launcher entry, and a test refuses the entry without a banner. The owner decided on 28 December that the banner is our own artwork at drawable-xhdpi/tv_banner.png and that he looks at it first.

Left: All of it. A cloud session can draw the banner (tools/make_app_icon.py already draws the store pictures), add the category, the test and an overscan margin; the check on a TV emulator image needs a machine with hardware virtualisation.

Test: NOT_RUN: nothing to test yet.

Files: `android/app/src/main/res/drawable-xhdpi/tv_banner.png`, `android/app/src/main/AndroidManifest.xml`, `tools/make_app_icon.py`, `tools/test_android_build.py`, `docs/ANDROID_DEVELOPMENT.md`

### #3914 Static check of a built PSP probe and a second reader

Milestone v0.2.0. Verdict: PARTIAL.

Both tools are on main through #6144 (15b868ddc): the runner inspects every campaign PRX before it connects, and a second reader checks the first. Only 2 of 249 probe cases (smoke, transport-write) have a reviewed build; every other case loads as before and is reported as NOT_RUN.

Left: Reviewed inspections for the cases still in use, made from a build with the pinned PSPDEV, and one launch on a PSP through the checked runner.

Test: python3 -m unittest tools.test_psp_oracle -> 948 tests OK, 2 skipped

Files: `tools/psp_oracle/manifest.json`, `tests/fixtures/psp_oracle/README.md`

### #3917 Host code for hot guest loops (Ace)

Milestone v0.3.0. Verdict: DECISION.

the owner decided on 2026-12-07: not now, revisit when a title needs it, off the v0.3.0 milestone. No code. The milestone field still says v0.3.0, so the decision was not carried out there.

Left: Nothing until a title shows a measured need.

Test: NOT_RUN: nothing on main claims to settle this

### #3919 Hand the Memory Stick lock to the game's process

Milestone v0.2.0. Verdict: NEEDS:phone.

Main still defers it (nk_platform_title_holds_launch_lock is false on Android). Wave-2 commit 8f95e50b0 builds the whole handoff with a confirmation and a refusal by name, plus an instrumented test, but the issue itself says that only an emulator or device run is evidence, and none has run.

Left: Run StickLockTest on an emulator or device: end only the launcher process while the title runs, and see that another contender for .nakagawa-stick.lock is refused until the title exits. The new test file needs the owner's admission. The commit is on no pull request yet.

Held by: wave 2 commit 8f95e50b0 (2026-12-28)

Test: NOT_RUN: StickLockTest needs an Android device or emulator; none here.

Files: `android/app/src/debug/java/io/github/jstar269/nakagawa/StickLockTest.java`, `.github/workflows/ci.yml`

### #3945 Measure fallback pictures and set the notice's thresholds

Milestone v0.2.0. Verdict: NEEDS:disc.

The NK_RENDER_FALLBACK_* constants are still marked as chosen or derived in src/rt/gpu_sdl3vk/README.md, and no measurement is recorded there. #6149 takes away most of the fallbacks that the known slow titles had, so the measurement should wait for it.

Left: After #6149 lands, pick a title that still falls back (NBA, UCUS98607, by the figures in #3283) and follow the recipe.

Test: NOT_RUN: needs a game that falls back.

Files: `src/rt/gpu_sdl3vk/README.md`, `src/core/nk_shared_helpers.h`

### #3950 Post-quantum key exchange for HTTPS

Milestone v0.2.0. Verdict: PARTIAL.

PR #6149 carries the text for docs/SETUP.md (1e8ca89f1: how to turn it on for the whole PC). The finding with its sources is only in the message of branch commit 1ab94c605, not in the issue, and the question whether the servers offer it was never tested.

Left: Test each host once (openssl 3.5 or newer: openssl s_client -groups X25519MLKEM768 -connect retroachievements.org:443) and post the finding.

Held by: PR #6149 (third-round-20261227, 2026-12-28)

Test: NOT_RUN: a documentation finding

Files: `docs/SETUP.md`

### #3954 Persona 3 Portable bring-up

Milestone v0.2.0. Verdict: NEEDS:disc.

The one stop found is fixed on main: sceKernelStartModule returns the module's UID (0355e73d7, #3943; src/rt/hle_kernel_module.c:2806), and the related module lifetime rules were measured on a PSP (c704f99a9). Nothing past the main menu has been driven.

Left: One session on the Vulkan player: New Game, name entry, first field, one save and reload, one movie, with the frame rate read. Then a compatibility row.

Test: NOT_RUN: nothing on main claims to settle this

### #4000 Build for 3DS, end to end (Experimental)

Milestone v0.2.0. Verdict: PARTIAL.

One command now builds a library game for the SD card (6adedefbe, #6083) and the build compiles again (17f95fbc4, #5491), but no game has started from it on a console, and sound, keyboard, GPU renderer, the player's button and the CI job are missing. The title still says v0.1.0, which has shipped.

Left: In order: one console run of Hot Shots Tennis from the export (boot, picture, buttons, save, reload, quit, log); the CI job; the player's button; sound (SDL3 has an ndsp driver); the keyboard; the GPU renderer; the docs. #6084 and #6079 hold smaller gaps.

Held by: Draft PR #5643 (speed, last commit 2026-12-23); the GPU renderer is on the owner's PC, not on GitHub

Test: python3 -m unittest tools.test_n3ds_export tools.test_lite_3ds -> OK, 58 tests, 3 skipped; devkitPro is not here, so no 3DS program was built

Files: `src/player/player_state.c`, `src/player/ui/player_ui_nk.c`, `.github/workflows/ci.yml`, `tools/ci_paths.py`, `src/platform/n3ds/lite_main.c`, `docs/PLATFORMS.md`, `docs/PLATFORM_PORTABILITY.md`

### #4005 F-Droid inclusion

Milestone v0.2.0. Verdict: PARTIAL.

The engineering steps are on main; the listing text, the anti-feature notes, the recipe and the owner's own step are open. The owner decided on 28 December that the listing can be prepared with the sentence 'To play a commercial PSP game, you need your own copy of that game.', and that sentence is on no branch.

Left: Put the decided sentence into fastlane full_description.txt; refresh its 'Status' line (it still says emulator only); draft the recipe text with NonFreeDep and its reason, the scanignore reason for the Redump zip, what firmware is used for, and a reviewer's test path with a free demo; choose the signing route; screenshots; then the owner sends it. The cautious three-month date is 2027-01-30.

Test: NOT_RUN: text work; tools/lint_docs.py covers the pages.

Files: `fastlane/metadata/android/en-US/full_description.txt`, `docs/PUBLISHING.md`, `assets/redump/PROVENANCE.md`

### #4007 Second screen: status, keyboard, pause menu

Milestone v0.2.0. Verdict: FREE.

Only the focus defect (#4030) was fixed; there is no second-display activity, presentation or companion seam on main or any branch. The owner decided on 28 December on an option 'Show game status on the second screen', off by default, in three separate steps.

Left: All three steps. A cloud session can write step 1 (the setting, the text model, an Android Presentation fed over the existing JNI calls, host tests with stand-in classes as test_android_build does); each step has to be tried on the two-screen handheld.

Test: NOT_RUN: nothing built.

Files: `android/app/src/main/java/io/github/jstar269/nakagawa/TitleActivity.java`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/player/ui/scr_settings.c`, `src/ui/nk_ui_text.h`, `tools/test_android_build.py`

### #4011 Library survey that records several gaps per run

Milestone v0.2.0. Verdict: NEEDS:private-file.

The tool landed as 162d92e3d (#6134). The first ranked table from the owner's own titles, with its top gaps filed as issues, does not exist yet.

Left: Run 'collect' on a private library build, look at the ranked table and file its top gaps.

Test: python3 -m unittest tools.test_library_survey tools.test_evidence_model tools.test_boot_gate -> 96 tests OK, 1 skipped

### #4049 PS Vita as a host

Milestone v0.3.0. Verdict: DECISION.

No code, as intended: the first step is a written fit study with four answers. #3688 lists the Vita as a target, but holds none of these questions.

Left: The study. Questions 1 and 3 can be answered from public documents; 2 needs an ARMv7 compiler and a disc; 4 needs the console.

Test: NOT_RUN: nothing on main claims to settle this

### #4057 Building games on a Steam Deck

Milestone v0.1.1. Verdict: NEEDS:other-hw.

bca060b52 (#5750) put the first option on main: the player notices a read-only system and names a distrobox container, and docs/SETUP.md:700 has the steps. It was never tried on such a system. The other two options (a bundled toolchain, moving a built game) were alternatives, not all required.

Left: One recorded run on SteamOS, Bazzite or Fedora Silverblue: build in the container, start the game outside it.

Test: NOT_RUN: the test programs for this card need the player build with SDL3

Files: `docs/SETUP.md`, `docs/PLATFORMS.md`

### #4084 Ad hoc Connect with empty name, and WLAN switch off

Milestone v0.2.0. Verdict: PARTIAL.

The empty group name works as measured since #6144 (src/rt/hle_network.c:1963-2010). The WLAN-off position is measured (docs/HARDWARE_ORACLE.md, PSP-HLE-ADHOCCTL-SWITCH-001) but sceNetAdhocctl still never asks for the switch, and the switch still defaults to on (h_WlanOn, src/rt/hle_network.c:47-50). #6149 and joined-next do not change that.

Left: Model the measured switch-off answers in sceNetAdhocctl, then make off the default when neither online mode is on, with tests. After that one run of WipEout Pure.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_network.c`, `src/rt/hle.c`, `src/rt/hle_internal.h`, `tests/native/hle_thread_selftest.c`, `docs/HARDWARE_ORACLE.md`

### #4085 Local play on the home network

Milestone v0.2.0. Verdict: NEEDS:phone.

Stages 2 and 3 are on main (fba3537bc). Stage 1 is there as a two-process test (312e70e0b, hle_thread_selftest.c:100039), although the comment of 21 December says it was not found. What is left is a real game on two devices, and the text of #5954 suggests that this has happened: a paused Local play host on a PC with a handheld.

Left: Record one Local play match of a real game between a PC and a handheld (or say here that the one from #5954 counts). Optional: a PTP stream in the two-process test.

Held by: PR #6149 improves it (#5894, #5895, #5896, #4952)

Test: make CC=gcc lan-host-selftest on 6149's version (a056151f5) -> all 842 checks passed

Files: `tests/native/hle_thread_selftest.c`

### #4090 Whole-library summary says every disc was built

Milestone v0.2.0. Verdict: NEEDS:private-file.

The generator is fixed (67acd0d1d, #4141), but the published sentence is unchanged on main and in every coming landing: docs/COMPATIBILITY.md:381 still says '755 built from an unrecorded commit'.

Left: Regenerate the block from a new private library build with a release plan (#3000), as the owner decided on 20 December.

Test: NOT_RUN: the wrong sentence is visible in the page

Files: `docs/COMPATIBILITY.md`

### #4143 Add your own PSP system software

Milestone v0.2.0. Verdict: FREE.

Nothing of the three parts is built: no code or text for 'Add firmware' exists, and the game route still refuses system files as FIRMWARE_OUT_OF_SCOPE (src/core/nk_decrypt_main.c). Two pieces it needs came with the font reader of #6075: the DES code, the updater's list keys and the archive walker (src/core/nk_psp_psar_fonts.c). #5322 is only a start and end call, not a firmware module.

Left: All of it. The import with synthetic archives can start in the cloud; the maintainer has to look at the key rows and new files, and only his own updater can prove it.

Test: NOT_RUN: nothing to test

Files: `src/core/nk_psp_psar_fonts.c`, `src/core/nk_psp_builtin_keys.c`, `src/core/nk_decrypt_main.c`, `src/player`, `src/rt/hle_utility.c`

### #4265 First match after 15 minutes

Milestone v0.1.1. Verdict: PARTIAL.

Proposal 3 is on main: with nothing else running, a first build uses the limits of Fastest (15b868ddc, #6144; test at tests/native/test_player_state.c:14327). #6149 adds the times of each step to the build log. Copying and compiling still run one after the other, and no time was measured afterwards.

Left: Overlap of copying and compiling; the queue step (#4009); the measured time in this issue and in the release notes.

Held by: PR #6149 (log), launcher-look branch (#6152, first setup), #4009 for the queue; nobody for the overlap

Test: NOT_RUN: test_player_state passed as a whole on main (exit 77, four cases skipped as root); the timing needs the disc

Files: `src/player/player_state.c`, `src/player/setup_staging.c`, `src/player/package_builder.c`, `tools/title_codegen_plan.py`

### #4275 Windows: wake the game's main thread on time on a busy PC

Milestone v0.1.1. Verdict: HELD.

Draft PR #4281 holds the whole change, and nothing of it is on main (no SR_MMCSS in src/rt/env_registry.h). Its last commit is fe5989ee4 of 2026-12-23. A made-up load showed late wakes fall from 70 to 0 of about 840; no fair run of a real game shows a gain yet, and the PR says it stays a draft until one does.

Left: Merge main into the branch (9 conflicts), a run of the same match with and without it under the same load and with the window in front, then the full checks.

Held by: PR #4281 (branch fix/sched-mmcss-games-20261210), the owner's Windows PC

Test: NOT_RUN: nothing to run for an open item

Files: `src/rt/sched.c`, `src/rt/env_registry.h`, `src/rt/recomp.h`, `tests/native/sched_selftest.c`, `docs/ARCHITECTURE.md`

### #4276 Display lists on a host thread of their own

Milestone v0.2.0. Verdict: NEEDS:disc.

On main since today (#6144, from #5815): src/rt/ge_thread.c behind SR_GE_THREAD=1, off by default, with the wait points, callbacks on the game's thread in list order, and replays and recordings kept on the old path. The owner accepted the two differences from the sketch on 23 December. The private replay captures and the Hot Shots Tennis match on a loaded PC are not done.

Left: The two private runs, then the decision whether the switch goes on by default. #5815 also lists risks to look at with the switch on: a game that rewrites vertices before it waits, and Ace's counters read on another thread.

Test: make ge-thread-replay-selftest and hle_thread_selftest --ge-thread: NOT_RUN, both need SDL3 (ge_thread.c includes SDL3 headers).

Files: `src/rt/ge_thread.c`, `src/rt/hle_ge.c`

### #4279 Test the Ace gating of the Experimental package

Milestone v0.2.0. Verdict: HELD.

The code to test is not on main or on any branch here: experimental_ace_run, sr_driver_host_value and the projection override exist only in PR #3534, a Draft of 1 December. #5788 says so too.

Left: Write both tests in #3534, or close this with it if the Coded Arms work becomes a normal Ace package.

Held by: PR #3534 (Draft, enh/coded-arms-enhancements, opened 1 December)

Test: NOT_RUN: git grep finds none of the functions on main

Files: `src/rt/driver.c`, `src/rt/ge.c`

### #4280 Experimental field of view can widen a projection twice

Milestone v0.2.0. Verdict: HELD.

The code with the fault is not on main and on no branch in this repository: ge_set_projection_override exists only in the open contributor pull request #3534 (Coded Arms). The body of #5788 says the same.

Left: One change inside #3534: keep the guest's copy of the projection and scale only the drawn copy, with a partial upload as the test.

Held by: Open PR #3534 (enh/coded-arms-enhancements), a contributor's; it waits on #3522 and its own gates.

Test: NOT_RUN: the code isn't on main.

Files: `src/rt/ge.c (in #3534)`

### #4301 C++ rethrow from a cleanup pad

Milestone v0.2.0. Verdict: HELD.

Still open on main: sr_aot_return_boundary_end pops the call's record before the live frame runs (src/rt/recomp.c:3018-3047), which is the cause named in the comments. A finished fix with eight kinds of test waits as 515c5e89b on claude/nakagawa-recomp-lead-nomjks (24 December). The lead's joins left it out on purpose, and it now conflicts with main in src/rt/recomp.c and tools/test_dispatch_call_boundary.py.

Left: Bring 515c5e89b onto today's main, keep main's newer dispatch_note_pending_stop lines when the conflict is resolved, run the boundary tests, and have it reviewed. The issue leaves the design choice to the maintainer, so he has to say that he wants this one.

Held by: branch claude/nakagawa-recomp-lead-nomjks, commit 515c5e89b, 2026-12-24; report 9b372af13 calls it 'the held commit'

Test: NOT_RUN on main: main has no test for it; the branch reports tools.test_dispatch_call_boundary PASS

Files: `src/rt/recomp.c`, `tools/test_dispatch_call_boundary.py`, `docs/ARCHITECTURE.md`

### #4307 Player text that sounds like a person

Milestone v0.1.1. Verdict: PARTIAL.

The approved wording pass is on main (#5121). Four pairs of failure cards still use one code or title for different problems, and one stiff sentence is still there. Draft PR #4340 is from 11 December, conflicts with main in 23 places and is replaced by #5121.

Left: The five items above, with the owner's approval of each new line.

Held by: Nobody. PR #4340 names it, but it is stale and holds behaviour changes that its review refused.

Test: NOT_RUN: text only; test_player_state on main passes with today's words

Files: `src/player/player_state.c`, `src/player/main.c`, `src/ui/nk_ui_text.h`, `src/core/nk_title_manifest.c`, `tests/native/test_player_state.c`

### #4312 Settings should name an Xbox Elite Series 2

Milestone v0.2.0. Verdict: PARTIAL.

Main names the pad when SDL reports its real ID (src/player/input_settings.c:35-49, #4481) and never guesses from Windows' stand-in ID. On Windows the pad arrives with the stand-in ID, so the line still says Xbox One Controller. The owner decided on 17 December to look up the real model through Windows.Gaming.Input; no branch has that.

Left: The Windows lookup, and one check with the real pad by USB and Bluetooth.

Test: ./test_input_settings -> exit 0 on main

Files: `src/player/main.c`, `src/player/input_settings.c`, `a small Windows-only source file (new path) or src/core/nk_platform_win32.c`, `tests/native/test_input_settings.c`, `docs/NATIVE_PLAYER_ARCHITECTURE.md`

### #4323 Offline internet calls

Milestone v0.2.0. Verdict: PARTIAL.

#6144 gave handlers to the resolver, GetInfo, GetState, Connect, Disconnect, a second Init, Term with handlers, sceNetThreadAbort and sceNetEtherStrton. No sceNetInet socket call has a handler (nothing registered for Socket, Bind, Connect, Send, Recv, Select or Close), and the Elite Squadron run has not been made.

Left: 1) Handlers for the socket calls as on a PSP without an access point, or a comment on the issue that lists each as a named stop with the reason. 2) A private Elite Squadron run that picks Infrastructure twice.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_network.c`, `tools/hle_registry_meta.py`, `tests/native/hle_thread_selftest.c`

### #4335 A game's picture stands still while its window is dragged on Windows

Milestone v0.1.1. Verdict: DECISION.

Stage 1 is on main and tested (#4634): while the window is moved, the game pauses cleanly and goes on from the same moment (src/rt/gpu_sdl3vk/sdl3vk.c:3895-3940). New pictures during the drag need a new design, because Windows holds the thread that also runs the game. #5805 and #6144 changed nothing here and say so.

Left: The choice below, and one minute of dragging the window by hand.

Test: NOT_RUN: the tests need SDL3 and Vulkan; hosted CI ran them green on f564128f6e51

Files: `docs/SETUP.md`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/sched.c`

### #4483 Loose game files on exFAT or a network share

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

The small gaps are closed on main (#5883): the case where only the file's path query fails, the checks for cut-off paths, and a link that is missing though the command succeeded is now a failure. The log names whose path failed, the Windows error and the kind of drive. The rule itself (src/rt/hle_data.c:1928-1935) has still only run on NTFS.

Left: The runs on exFAT, a network share, a case-sensitive folder and a drive without a letter; a rule for any that is refused.

Test: NOT_RUN: Windows-only code

Files: `tools/test_package_cache.py or a new tools/test_windows_volumes.py`, `tests/native/hle_thread_selftest.c`, `docs/ARCHIVE_VFS.md`

### #4578 Game thread on small cores, 11.6 fps on a Pixel

Milestone v0.2.0. Verdict: NEEDS:phone.

The parts the source could settle are on main (a performance hint session and a log line for the thread's priority), and #4664 to #4668 were split off. The issue stays open for the Pixel's own numbers, which nobody has measured since.

Left: On the Pixel with today's main: the frame rate of the same title screen, which cores and clocks the game thread gets now that the hint session exists, and the shares of the 86 ms. Then the speed line in the guide.

Test: NOT_RUN: needs the Pixel 11 Pro Fold and the game.

Files: `docs/ANDROID_DEVELOPMENT.md`

### #4656 Count the updates that wait for a late screen refresh

Milestone v0.2.0. Verdict: NEEDS:disc.

The counting is on main since #6145: PERF_UPDATE_WAITS puts every logic update into on_time, overrun, owed, both or no_wait, per match and per run (src/rt/perf.c:1203-1220, docs/DEBUGGING.md:72). The run of the game that shows the split, and the proposal from its numbers, are missing.

Left: One Hot Shots Tennis match in Ace with SR_PERF=1, the PERF_UPDATE_WAITS line of the match, then the proposal.

Test: profiler-selftest NOT_RUN here (needs SDL3); hosted CI ran it green on f564128f6e51

Files: `docs/ENHANCEMENT_CONTRACT.md`

### #4664 Movie playback: per-store VRAM hooks and thread-local lookup

Milestone v0.2.0. Verdict: NEEDS:phone.

Both causes are gone on main through #6060: the thread-local span cache no longer exists in ge.c and a page table skips stores into pages that nothing uses (about 26 to 6 ns for the hook on a PC). The issue closes only with the same scene measured again on the Retroid.

Left: On the Retroid with a build of today's main: Hot Shots Tennis opening movie, simpleperf shares of hook_vram_dirty, ge_zbuf_guest_span_bounds, sr_w32_pc_slow, tlsdesc_resolver_dynamic, and the main thread's running percentage (before: 19.9, 10.2, 9.7, 8.4 % and 66 %).

Test: NOT_RUN: gpu-coherence-selftest needs SDL3 and Vulkan, absent here.

### #4665 Syscall, HLE and scheduler overhead on a title screen

Milestone v0.2.0. Verdict: NEEDS:phone.

All three code ideas are on main through #6059: repeated service calls cost a fifth to a half of before on a PC, asynchronous I/O is looked at only while a request is pending, the preemption timer thread is no longer woken at each turn, and arm64 libraries use inline atomics. The issue asks for the same scene measured again on the device.

Left: On the handheld: Star Wars Battlefront title screen, the same simpleperf split (before: 36.9 % syscall/HLE/scheduler, 5.4 % outline atomics, about 2,500 timer wake-ups a second).

Test: NOT_RUN: sched-selftest needs the SDL3 headers, absent here; python3 -m unittest tools.test_android_build on b11c4be0 -> 246 run, OK, 8 skipped.

### #4666 Graphics commands on the CPU by default; GPU transform and lighting

Milestone v0.2.0. Verdict: NEEDS:phone.

No code change was asked for before a measurement, and none was made: SR_GPU_TNL is still off by default. It needs one run with the switch on and off on a device whose shaders keep 32-bit subnormals.

Left: On the Retroid: Battlefront title screen with SR_GPU_TNL=1 and without: whether the device is accepted, how many draws take the route, the thread's share of graphics work. The missing draw kinds belong to #318.

Test: NOT_RUN: needs a phone's graphics chip and the game.

### #4667 Library screen draws at about 32 fps on a 120 Hz handheld

Milestone v0.2.0. Verdict: NEEDS:phone.

The cause is known: idle is the background's own 30 Hz, and motion waited a fixed 17 ms (#5430). #6149 carries the fix of Draft #5700: 57 to 61 fps instead of 37 on the Retroid with debug builds. The issue also asks for a profile and a release APK.

Left: After #6149: one measurement with a release APK on the Retroid, and a short CPU profile that says why motion stays at about 60 and not 120.

Held by: PR #6149 (tracks it); PR #5700 is superseded by it

Test: NOT_RUN: needs the device and SDL3

Files: `src/player/main.c`

### #4668 Fewer sleeps while the game waits

Milestone v0.2.0. Verdict: NEEDS:phone.

The change is on main since #6144 (466b4fef7, 24138c756; src/rt/sched.c:1887-1896): one long sleep and a precise end. The scheduler's test counts 90 sleeps instead of 448 for 30 waits. It applies only where the system really gave the thread high priority (nice value -10 or lower), and nobody has counted sleeps on a phone or handheld since.

Left: On the same handheld: 10 seconds of the Tennis opening movie and the Battlefront title with today's build, sleeps counted and frame times noted. Also read whether the thread gets -10; if it does not, the old 1 ms steps are still used.

Test: sched-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/sched.c`

### #4715 Which refused waits end a pad measurement

Milestone v0.2.0. Verdict: DECISION.

The owner asked for a rule on 20 December, and an agent posted one the same day. There is no approval on the issue. #6145 added only a test that pins today's behaviour (commit 6ff114268); the handlers are unchanged (src/rt/hle_display.c:1226 is still the only refusal that ends a measurement).

Left: The owner's answer; then a small change, or a closing word.

Test: hle-thread-selftest NOT_RUN here; the lane's report has it passing, and hosted CI ran it green on f564128f6e51

Files: `src/rt/hle_display.c`, `src/rt/ace.h`, `src/rt/recomp.h`, `tests/native/hle_thread_selftest.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #4716 Ace contract: what a late refresh costs, measured

Milestone v0.2.0. Verdict: PARTIAL.

The comparison is on main as a synthetic test since #6145 (commit cf1f614b9): both kinds of wait, with work that spans no, one or two refreshes, counting periods, pad samples, waits, skips and frames shown; the table is in section 11.3.2.8 of the contract. Other packages, other ways to present and a real game are not measured.

Left: A run of a real game, and the same count for LittleBigPlanet's package, which paces itself in another way.

Test: NOT_RUN: nothing to run for an open item

Files: `tests/native/hle_thread_selftest.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #4718 Launch-resolution test aborts on /mnt/d under WSL

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

The cause is known and fixed on main: a 9p mount refuses the no-replace rename, and since ab01bf857 (#5566) and 91c711abe (#6077) a folder is then moved with a plain rename (src/core/nk_platform_posix.c:225-275). Nobody has run the test on a real /mnt/d mount since.

Left: One run of test_launch_resolution from a /mnt/d checkout. If it passes, close; no skip is needed.

Test: Built test_launch_resolution on b11c4be0a and ran it twice: plain -> exit 0; with renameat2 answering EINVAL through LD_PRELOAD -> exit 0, ALL LAUNCH RESOLUTION TESTS PASSED

### #4760 Test seams for achievements and the native transport

Milestone v0.2.0. Verdict: LANDING:wave2. On the lead's list: joint.

The achievements seam (55bcb6cf7, #5235) and its loopback route (d16c33037, #5407) are on main. #6149 adds the failure cases of cover art and the server list, and the wave 2 commit 75ee4676f lets WinHTTP and libcurl reach a loopback server in a test build only. It needs both landings.

Left: Nothing after both have landed.

Held by: origin/claude/codex-wave2-20261228 (75ee4676f, no pull request yet) and PR #6149; the lead's list also names it for the joint pull request

Test: On 75ee4676f: python3 -m unittest tools.test_native_host_backends -> 39 tests OK, 3 skipped; test_native_http and test_native_transport_builds ran and passed. The player UI tests need SDL3: NOT_RUN here.

### #4814 Profile of a Hot Shots Tennis match on the phone

Milestone v0.2.0. Verdict: NEEDS:phone.

Item 4 (the Retroid) was done on 23 December and names the hot paths; the Pixel profile, the one this issue is about, is missing. One hot path from the Retroid has no issue of its own yet: sr_vfpu_dot_bits, 9.5 % of the game thread.

Left: simpleperf of a match on the Pixel 11 Pro Fold with cores, clocks and heat, and an Ace match with the counters of the comment of 18 December. A cloud session can take the VFPU dot product: a bit-exact faster path with a benchmark, which would help every device.

Test: NOT_RUN: needs the phone and the disc.

Files: `src/rt/recomp.c`, `src/rt/recomp.h`, `tests/native/`

### #4815 Ask Android for the title's frame rate

Milestone v0.2.0. Verdict: NEEDS:phone.

The request is on main and reaches the system: a Retroid showed 59.94 Hz, no override and 0.95 ms per present. The issue asks for the match with and without the request, and the Pixel where the 60 Hz override was seen was not measured again.

Left: On the Pixel: dumpsys SurfaceFlinger's override for the game, present time per call and pictures a second in a match. For the 'without' half a developer switch is missing; a cloud session can add one in an hour.

Test: python3 -m unittest tools.test_android_build on b11c4be0 -> 246 run, OK, 8 skipped (source checks only).

Files: `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/env_registry.h`

### #4816 Present blocks about 15 ms a call on the Pixel

Milestone v0.2.0. Verdict: NEEDS:phone.

The Retroid does not show it in a normal match (0.95 ms) but does with smooth motion, inside vkQueuePresentKHR. The Pixel, where it was found, was not measured again, and main has no way to choose another present mode or image count for a comparison.

Left: On the Pixel: present time per call in a match on today's main. If the block is still there, the comparison runs. A cloud session can add a developer switch for the present mode and one more swapchain image so that one sitting is enough; the Retroid with smooth motion can be used too.

Test: NOT_RUN: needs the phone.

Files: `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/env_registry.h`, `docs/DEBUGGING.md`

### #4820 Hundreds of files opened one at a time on Windows

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

Both places are fixed on main by #5883. PLAY and the build queue no longer read the source tree on the window's thread; they use the background worker's result (src/player/player_state.c:26794-26801), and the files are opened side by side on up to 8 threads (src/rt/hle_data.c:689-696). Only the two timings on a PC with Defender are missing.

Left: Two timings on a real PC.

Test: ./test_player_state on main -> passes (exit 77, only the git-status case not run); Windows timing NOT_RUN

### #4871 A game's own decrypted files on the phone

Milestone v0.2.0. Verdict: NEEDS:phone.

The decided route is complete in 6149 (Choose files, the copy, the automatic check, the guide), with tests; nothing of it is on main. The authors kept the issue open for evidence from a device, and 6149's text does not name the issue at all.

Left: Once on a handheld: a disc that needs decrypted files, Choose files with several picks, and the card turning to Add to library.

Held by: PR 6149 (does not mention the issue)

Test: Tree a056151f: build/test_player_state -> 0 failures, exit 77 (13 cases skipped because it ran as root); python3 -m unittest tools.test_android_build -> 256 run, OK, 8 skipped. 'picked program files PASSED'. The SDL3 launcher tests cannot run here; the test bench report d120d02c1/9636dd513 says tests/native/test_player_ui.py ran whole on 1512e8b2 (which contains 6149): 688 run, 0 failed, 21 skipped.

### #4900 Build the game's package on the phone

Milestone v0.2.0. Verdict: HELD.

PR 4903 (draft) has the route, last commit 2026-12-17; it conflicts with main in 18 files and nothing has run on a device. Main has only the service that keeps a build going, and nothing starts it. Wave 2 (95c1d5b59) adds a second version of the build-tree part.

Left: Bring PR 4903 onto main (18 conflicts; take wave 2's --build-tree instead of its own, #4913), run its host tests, build the kit, then build one game on the handheld and time it.

Held by: PR 4903, branch feat/android-on-device-build-20261217, last commit 2026-12-17

Test: NOT_RUN: needs the built compiler kit (hours of LLVM build) and a device.

Files: `src/player/package_builder.c`, `android/toolchain/nk_ld_launcher.c`, `android/app/build.gradle.kts`, `tools/android_toolchain.py`, `src/player/player_state.c`

### #4913 Build tree archive must match its recorded commit

Milestone v0.2.0. Verdict: LANDING:wave2.

Wave-2 commit 95c1d5b59 takes the first option: --build-tree reads the file list and the bytes from the commit it records (git objects, not the checkout), so a local edit cannot change the archive. The faulty version exists only in PR 4903, not on main.

Left: Nothing once it lands. PR 4903 carries its own --build-tree that still reads the working files (its line 962 records HEAD); whoever brings it up to main must drop that version, or the fault returns.

Held by: wave 2 commit 95c1d5b59

Test: Tree 95c1d5b59: python3 -m unittest tools.test_android_toolchain.BuildTreeTests tools.test_android_toolchain.GradleWiringTests -> 8 run, OK. The real tree also staged: 1,203 files, 78 MB.

### #4934 On-device compiler kit: LLVM 23 and the prebuilt host compiler

Milestone v0.2.0. Verdict: PARTIAL.

The version part is on main: the kit builds LLVM 23.1.8 from source (#5378). The other half, LLVM's own Windows release as an optional host compiler, exists only on an old branch for 23.1.7, and no kit has been compared by building a game on the device.

Left: Bring 1b8887ac9 to 23.1.8 (new archive name and SHA-256), rerun its tests, one Windows build of the kit with it, and the comparison on a device after #4900.

Held by: branch feat/android-toolchain-llvm23-20261217, last commit 2026-12-17 (no pull request)

Test: NOT_RUN: a kit build takes hours; the branch's tests are for the older pins.

Files: `tools/android_toolchain.py`, `tools/test_android_toolchain.py`, `android/toolchain/PROVENANCE.md`, `NOTICE.md`

### #4937 Birth by Sleep stops before its first frame

Milestone v0.2.0. Verdict: NEEDS:disc.

Nobody has looked at it since 18 December. The stop AOT_RETURN_TARGET_MISMATCH still exists (src/rt/recomp.c, sr_aot_return_boundary_end) and only a run of the game can say whether it comes from code loaded at run time or from a return the recompiler does not model. Much of the return handling and code discovery changed since (#6029, #6087, #6144, #6145), so the stop may have moved.

Left: Run the bring-up again on today's main and note the new stop. If it is the same, record what 0x08834214 calls and what the callee did with $ra and $sp.

Test: NOT_RUN: needs the game

Files: `src/rt/recomp.c`, `tools/analyze.py`

### #4950 Lobby answer that comes too late

Milestone v0.2.0. Verdict: NEEDS:phone.

The feared loss can't happen: a game that is in a room starts no lobby request, so none can time out there. PR #6149 (ae699f128, #5791) proves it with a test and makes the log name the request and the cause (src/rt/hle_network.c:1724, tests/native/hle_thread_selftest.c:18603). Only the measurement of the 5 seconds is left.

Left: Measure how long the lobby takes to answer create, join and scan on a phone over mobile data.

Held by: PR #6149

Test: NOT_RUN: hle_thread_selftest needs the SDL3 headers here; PR #6149 reports 74,765 checks passed

Files: `src/rt/hle_network.c`

### #4952 Rooms keep to one build

Milestone v0.2.0. Verdict: PARTIAL.

Your decision of 23 December is built in PR #6149: a room tag with the build, the switch Play with PSP and PPSSPP players, hidden players with a reason, and the same rule in Local play (src/core/nk_adhoc_relay.h:99-169, src/rt/hle_network.c:1550, 91c99aca0, 7a969c94b, 302d0018b). It works on a public server only if that server passes the tag on, and nobody has checked that.

Left: One check on the real default server with two different builds: do the players stay hidden from each other? If the server cuts the tag, everybody still plays together and the switch hides everybody.

Held by: PR #6149 (last commit 2026-12-28)

Test: make CC=gcc lan-host-selftest relay-client-selftest on a056151f5 -> 842 checks passed, relay client passed

Files: `docs/ONLINE_FEATURES.md`

### #4959 Go offline switch

Milestone v0.1.1. Verdict: LANDING:6149.

The whole feature is in PR #6149 (9660a3cb9, 46c8b7fbf, 75df8e872 and tests), but the PR's text neither closes nor mentions it, so it would stay open after landing. The switch is the file go-offline beside settings.json, because every settings file already holds network_mode "offline".

Held by: PR #6149

Test: on a056151f5: python3 -m unittest tools.test_prereq_fetcher -> 129 OK; test_update_check -> 'Go offline stops the HTTPS client: PASS'; relay client and lan-host-selftest passed. UI walk NOT_RUN (needs SDL3); the PR reports it

### #4964 Switches made for one game

Milestone v0.2.0. Verdict: PARTIAL.

9e0cea8f2 (#5762) only made the page show the switches that a game's own package has. A title still can't declare a switch with a name of its own: ROOT_KEYS in tools/title_manifest.py:60 has no such key. Decided on 28 December: only in Ace, off at first, after v0.1.1.

Left: All of the plumbing and one first switch.

Test: NOT_RUN: not built

Files: `tools/title_manifest.py`, `src/core/nk_title_manifest.c`, `src/player/player_state.c`, `src/player/ui/scr_title.c`, `src/rt/ace.h`, `docs/ENHANCEMENT_CONTRACT.md`

### #4965 Installed Ace packs with a list

Milestone v0.2.0. Verdict: PARTIAL.

9e0cea8f2 (#5762) reports a package file that isn't used and compares two packages before a build. There is no list, no switch for each pack, and no format for the one-file community pack you described on 26 December.

Left: Pack format, template and checker, the list with switches, labels and the online rule. It should share the list with #6047's Mods page.

Test: NOT_RUN: not built

Files: `docs/ENHANCEMENT_CONTRACT.md`, `tools/enhancement_package.py`, `src/player/player_state.c`, `src/player/ui/`

### #4967 Check of generated units and a measured memory budget

Milestone v0.2.0. Verdict: DECISION.

Part 1 is on main (a587c8674, #5847): an unknown, missing or repeated construct stops the build by name. Part 2 asks for compiler memory per unit on a real title before anyone changes the budget; such numbers are already in the source.

Left: Only link memory and time on one real title build, if still wanted.

Test: python3 -m unittest tools.test_codegen_runtime_modules -> 73 tests OK

### #4972 A test that runs the Android app

Milestone v0.1.1. Verdict: HELD.

PR 5904 (open, CI change approved) adds a nightly emulator job, but its one trial run failed before the import, and the repair sits on another branch that the pull request does not have. Nothing of it is on main, in 6149 or in the joined branch.

Left: Move PR 5904 to 5581ccac4, a second trial run with the owner's yes, then drop the 'no green run yet' sentences; write the picker test with a test documents provider.

Held by: PR 5904 and claude/android-smoke-start-r2-20261225 (last commit 2026-12-26)

Test: NOT_RUN: the job needs an emulator with hardware virtualisation.

Files: `.github/workflows/ci.yml`, `tools/android_test_runner.py`, `tools/test_android_build.py`, `android/app/src/debug/`

### #4978 No signed update install is tested with the release keys

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

The keys are now in the repository, and since #6144 a test checks v0.1.0's published signatures with the keys the build embeds. No test or person has downloaded and installed a real signed release; docs/RELEASE_SIGNING.md:382 says so.

Left: Once, on Windows: start the released v0.1.0, let it find, download and install v0.1.1, and record the result.

Test: NOT_RUN: test_update_check needs SDL3_ttf here; it runs in hosted CI and was green in the full run of #6145's head (52311982942)

Files: `docs/PREVIEW_RELEASE.md`

### #4985 Paddles of an Xbox Elite Series 2 on Windows

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

The docs part is on main (#6087): docs/NATIVE_PLAYER_ARCHITECTURE.md:283-303 has a table of what each of SDL's routes gives, and docs/FIRST_GAME.md:190-199 tells an Elite owner to give each paddle a job in the Xbox Accessories app. No route gives the paddles and keeps the Guide button, so there is no setting. Two cells are marked NOT_RUN.

Left: One look with the real pad: the raw buttons on the Windows.Gaming.Input route, and a paddle set to a keyboard key in a game.

Test: NOT_RUN: nothing to run for an open item

Files: `docs/NATIVE_PLAYER_ARCHITECTURE.md`

### #4996 God of War: Ghost of Sparta shows pictures more and more slowly

Milestone v0.2.0. Verdict: NEEDS:disc.

No commit, branch or later comment names it. The issue has a log of two runs only; whether the game, the hidden window or the spinning thread causes it needs another run.

Left: A run on today's main with a visible window and the log per picture, 300 seconds long, with a look at the code at 0x08a52a5c.

Test: NOT_RUN: needs the game.

Files: `src/rt/hle_kernel_thread.c`, `src/rt/sched.c`

### #5042 The pause menu presents on every display tick

Milestone v0.2.0. Verdict: PARTIAL.

6149 fixes the first half: a still menu waits for events and is drawn once a second. The second half, no wait without a limit in the driver, is only in wave-2 commit 1152c235e, and that commit is unfinished: the presenter returns the new code SDL3VK_OVERLAY_BUSY (3), but gui_pause_frame has no branch for it, so a changed menu that meets a busy display is dropped until the next refresh, up to a second later.

Left: Make gui_pause_frame keep the picture and try again when the presenter says busy, with a test; then the device check (it was 60 presents a second and 10.6 % of a core).

Held by: 6149 (first half), wave 2 commit 1152c235e (second half)

Test: NOT_RUN: the presenter tests need SDL3 and Vulkan. By reading: git grep SDL3VK_OVERLAY_BUSY 1152c235e -> only sdl3vk.c and sdl3vk.h.

Files: `src/rt/gui.c`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `src/rt/gpu_sdl3vk/sdl3vk_selftest.inc`

### #5059 Decrypt prints KEYFILE_INVALID

Milestone v0.2.0. Verdict: HELD.

Still wrong on main and in every coming landing: src/core/nk_decrypt_main.c:370 prints KEYFILE_INVALID. PR #5064 by jay23606 fixes it with a test and has no conflict.

Left: Only the contributor's part is missing: the filled-in template, the rights box and 'Ready'. The owner asked for it on 27 December.

Held by: PR #5064 (Draft, jay23606, 18 December, mergeable)

Test: grep KEYFILE_INVALID src -> nk_decrypt_main.c:370

Files: `src/core/nk_decrypt_main.c`, `tools/test_failure_codes.py`

### #5096 Build report says PGD data is unavailable

Milestone v0.1.1. Verdict: HELD.

Still wrong on main and in joined-next: tools/nk_cli.py:4985 and tools/title_codegen_plan.py:3165 say 'PGD-protected data: unavailable', and docs/COMPATIBILITY.md repeats it.

Left: Repair the contributor's branch (it shows about 300 files after a wrong merge), then the template and rights box from the contributor.

Held by: PR #5304 (jay23606, 20 December, conflicts with main). The owner offered on 27 December to put the branch back to its five files.

Test: grep 'PGD-protected data: unavailable' tools -> seven lines on main

Files: `tools/nk_cli.py`, `tools/title_codegen_plan.py`, `docs/COMPATIBILITY.md`, `tools/test_production_smoke.py`, `tools/test_iso_parity.py`

### #5102 Update from inside the app on Android and Linux

Milestone v0.1.1. Verdict: HELD.

Linux is done on main (check, download, install) and so is the shared core. Android is PR 5381, another lane's: one commit of 2026-12-21, 15 conflicts with main, never run on a device. Wave-2 commit d706588d5 (#5211) brings a second Android download client with a class of the same name, HttpsGet, so the two cannot both land as they are.

Left: Choose one Android client, bring PR 5381 onto main, then try check, download, a cancelled and a finished install on a device. AppUpdate.java and HttpsGet.java need the owner's admission.

Held by: PR 5381 (the updater lane), last commit 2026-12-21

Test: NOT_RUN: the Android part is not on main.

Files: `android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java`, `android/app/src/main/java/io/github/jstar269/nakagawa/AppUpdate.java`, `src/player/package_builder.c`, `src/player/update_check.c`, `src/core/nk_platform_posix.c`

### #5109 Tell a handheld or TV from a PC

Milestone v0.1.1. Verdict: PARTIAL.

The device form is on main (5e5c17ca3, #5146) and picks the wording and the button hints (013dde0c3, #6035). The defaults decided on 28 December are missing: text always starts at 100 (src/player/player_state.c:1979), and nothing in the Android app reports a TV, so every Android device counts as a phone.

Left: Android reports a TV; first start on a handheld or TV uses text size 125; a TV starts with SR_TOUCH_PAD off and a way to turn it on. The larger layout is #6152 (claude/launcher-look-20261228).

Test: NOT_RUN: shared-helpers-selftest passed on 6149's version; it covers the rule for the form

Files: `android/app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java`, `src/player/player_state.c`, `src/core/nk_launch.c`, `tests/native/test_player_state.c`, `docs/PLATFORM_PORTABILITY.md`

### #5147 PSOne Classics through the player's own firmware

Milestone v0.2.0. Verdict: DECISION.

A proposal with no code. It cannot start before the firmware import (#4143), which is not started either, and it needs kernel modules that #4143 leaves out by its own words.

Left: A design, after #4143.

### #5211 Cancel waits for a stalled update download

Milestone v0.1.1. Verdict: PARTIAL.

Windows and Linux are fixed in 6149 (#5560): the update job hands the transport a cancel object and Cancel uses it. Main has none of it. The Android half is wave-2 commit d706588d5, with tests that need no device, but that commit also adds its own Android check and download (class HttpsGet, new player sentences such as 'This app can't install it'), which clashes with PR 5381.

Left: In the updater lane: move d706588d5's abort hook and tests onto PR 5381's client instead of landing a second one, then stall a download on a device and press Cancel.

Held by: PR 5381's lane for Android; 6149 for Windows and Linux; wave 2 commit d706588d5

Test: NOT_RUN on main (not there); the 6149 tree's tools.test_android_build -> 256 run, OK.

Files: `src/player/package_builder.c`, `src/core/nk_platform_posix.c`, `android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java`, `tests/native/test_update_check.c`

### #5325 System menu: settings survive a restart

Milestone v0.3.0. Verdict: DECISION.

Nothing can start the system menu (XMB): no launcher route, no module import (#4143). The game-side settings store exists, the menu session it asks about does not. It is an idea taken from another project by an agent, with no code and no owner request behind it.

Left: Everything, after #4143 and a first menu session.

### #5327 System menu: a table of what works

Milestone v0.3.0. Verdict: DECISION.

There is no system menu to try, so there is nothing to put into a table. It is an idea taken from another project by an agent, with no code and no owner request behind it.

Left: Everything, after #4143 and a first menu session.

### #5329 System menu: photos, music, videos and saves

Milestone v0.3.0. Verdict: DECISION.

It asks for listing and opening files inside the system menu, which cannot be started. The launch of PSOne games is already #5147's. It is an idea taken from another project by an agent, with no code and no owner request behind it.

Left: Everything, after #4143 and a first menu session.

### #5332 Instant Movement as an opt-in option for Mega Man Maverick Hunter X

Milestone v0.2.0. Verdict: NEEDS:disc.

No code exists. The option would change how one game plays, so it needs that game's code read and its movement measured before anything can be written. The frame for it exists: Experimental packages for one game (docs/ENHANCEMENT_CONTRACT.md section 5.2) and the ports' events from #3400, closed by #6145.

Left: All of it, and an Ace mode for a game without a 60 FPS part (#3522) before a player could switch it on.

Test: NOT_RUN: nothing to run for an open item

### #5333 Unloading a module cancels its timers

Milestone v0.3.0. Verdict: DECISION.

The PSP run of 28 December (boot 459) says the opposite of the title: stopping and unloading a module cancels nothing that it armed (docs/HARDWARE_ORACLE.md:2046-2070). The runtime does the same, and the parts that are the module's own job are tested on main since #5758: it cancels its alarm, timer and callback in module_stop, reloads, and only new work runs; a failed second start leaves the running module's calls alone.

Left: Nothing that the measurement still supports. Two of the lines (cancel at unload, refuse a second load) ask for something a PSP does not do.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_kernel_module.c`

### #5339 Performance mode

Milestone v0.2.0. Verdict: NEEDS:other-hw.

The switch, its page and its tests are on main since #6034 (src/player/player_state.h:574, docs/YOUR_OWN_GAMES.md, Performance mode). It holds each setting without writing over it. The issue also asks for a measured before and after of one game on one slow device, and that has not been done.

Left: The measurement: one game, one slow device, with the switch off and on, recorded in a pull request or here.

Test: ./test_player_state (holds test_performance_mode) on main -> passes (exit 77, only the git-status case not run)

Files: `docs/YOUR_OWN_GAMES.md`

### #5341 Fonts from discs with newer updaters

Milestone v0.1.1. Verdict: NEEDS:disc.

On main since 6b336e4f6 (#6075, 27 December): the reader opens the lists of updaters up to 6.61 and takes only the 18 fonts (src/core/nk_psp_psar_fonts.c). It worked on a real disc, Hot Shots Tennis with updater 6.20. The issue asks for the Gran Turismo disc, and that the player then uses the fonts; neither is recorded.

Left: Press 'Get fonts from a game disc' with the Gran Turismo disc and start one game that draws text with them.

Test: python3 -m unittest tools.test_psp_decrypt.TestPsarFonts tools.test_psp_decrypt.TestPsarFontReadAndPublishBoundaries -> 40 tests, OK

Files: `src/core/nk_psp_psar_fonts.c`

### #5447 Package cache and junctions; folder flush errors

Milestone v0.1.1. Verdict: PARTIAL.

Point 1 and the test of point 2 are on main since #6144. The cache's clean-up and the identity folder treat a junction as a link (tools/nk_core/package_cache.py:851-860, tools/nk_cli.py:489 and 2886), and a test goes through every Windows error code below 16000 and allows exactly three (tests/native/test_win32_process.c:36-57). Nobody has recorded what FAT32, exFAT and a network share answer.

Left: Record what a folder flush returns on FAT32 or exFAT and on a network share, and widen the accepted errors if one of them answers something else.

Test: python3 -m unittest tools.test_package_cache -> 182 tests OK on main (Linux: symlinks and a made-up junction mark)

Files: `tests/native/test_win32_process.c`, `a Windows-only tools/test_*.py`, `src/core/nk_platform_win32.c:987 if an answer differs`

### #5498 CI skips the Android tests that need a JDK

Milestone v0.1.1. Verdict: HELD.

Still open on main: the Android job runs three classes of tools/test_android_build.py and not AndroidTitleLibraryTests (.github/workflows/ci.yml:3769-3806), and contrib_check.py has no rule for the app's Java files.

Left: Bring #5845 up to main, solve five conflicts, one green full run, the owner's CI approval for the new head.

Held by: PR #5845 (Draft, claude/eloquent-johnson-k25x3w, last commit 23 December, label ci-change-approved). It conflicts with main in docs/CI.md, docs/RECOMP_HELPER_INVENTORY.md, src/rt/harness_stubs.c, tools/contrib_check.py and tools/test_contrib_check.py. None of it is on main, in #6155 or in any other coming landing.

Test: NOT_RUN: no JDK here

Files: `.github/workflows/ci.yml`, `tools/ci_paths.py`, `tools/contrib_check.py`, `tools/test_public_ci_wiring.py`

### #5573 Font or display size change ends the running game

Milestone v0.1.1. Verdict: NEEDS:phone.

6149 adds density, fontScale, fontWeightAdjustment, touchscreen and colorMode to both activities, with a test that fails without them; main has none of them. The issue wants it seen on a device, and the authors kept it open for that.

Left: On a phone with a game running: adb shell wm density 400 then reset, font_scale 1.3 then 1.0; the process and the picture must stay.

Held by: PR 6149

Test: Tree a056151f: python3 -m unittest tools.test_android_build -> 256 run, OK, 8 skipped (the manifest check at line 1821 included).

### #5634 Hiccup at every music loop

Milestone v0.1.1. Verdict: NEEDS:psp.

The loop described is fixed on main since #6144: the refill starts one frame before the loop start, that frame is decoded and dropped, and the next call begins at the loop start's own sample (src/rt/hle_audio_codec.c:154-157, 841-867, 1859). Left are loops of ATRAC3+ tracks whose fact chunk does not name the start, which still take the old path (line 1838-1853), and one damaged-file case.

Left: The same PSP run as #5685 for the unusual headers. The damaged-file case can be fixed without a PSP; the review of #5844 has a tested fix.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers. The pull request reports it PASS on Linux and Windows

Files: `src/rt/hle_audio_codec.c`, `tests/native/hle_thread_selftest.c`

### #5644 Threads of the same priority

Milestone v0.2.0. Verdict: PARTIAL.

The order is right on main since #6144: one first-in, first-out queue per priority, and an interrupted thread goes on first (src/rt/sched.c:462-468). The other rule is not: a thread still loses the processor to an equal one after 1,000 yield points (TIMESLICE, src/rt/sched.c:139). That change was written (f987eb800) and taken back (d0f007846) before landing, because a game that spins while it waits for an equal thread could hang and no game had been tried.

Left: Bring back f987eb800 behind a switch, try several games (start-up and loading above all), and measure on a PSP whether a thread that spins for long is ever interrupted by an equal one.

Test: sched-selftest -> NOT_RUN: needs SDL3 headers

Files: `src/rt/sched.c`, `tests/native/sched_selftest.c`, `docs/cleanroom/SCHED_SPEC.md`

### #5679 LittleBigPlanet goes online

Milestone v0.1.1. Verdict: NEEDS:disc.

All the missing calls answer on main since #6144: sceSslInit, sceHttpInit, sceHttpsInit, the certificate, option and cookie calls (src/rt/hle_network.c:4801-5130, registered at 5237-5354). Nobody has run LittleBigPlanet with them, and #6144 says only 'Tracks'.

Left: One run of LittleBigPlanet (UCUS-98744) on main: go online twice, see the game's own 'can't connect' message both times and keep playing.

Test: hle-thread-selftest -> NOT_RUN: ge_thread.c and the test need SDL3 headers, which are not here

Files: `src/rt/hle_network.c`

### #5683 Achievements in Hot Shots Tennis

Milestone v0.2.0. Verdict: NEEDS:disc.

Nothing has changed: the title file still loads the game at address 0 (assets/titles/hst-ucus98701.json:12) and docs/ONLINE_FEATURES.md:345 still says achievements are not in this game yet. Either way of doing it has to be checked against a PSP or PPSSPP in a match.

Left: All of it.

Test: NOT_RUN: nothing to run for an open item

Files: `assets/titles/hst-ucus98701.json`, `assets/enhancements/ucus98701-60hz.json`, `src/rt/cheats.c`, `docs/ONLINE_FEATURES.md`

### #5685 ATRAC sounds start late and lose their end

Milestone v0.1.1. Verdict: NEEDS:psp.

Every case in the issue is right on main since #6144: the warm-up samples are dropped for ATRAC3 and ATRAC3+, loaded whole or streamed, the last call returns what is left, and a seek starts at the sample asked for (src/rt/hle_audio_codec.c:68-175, 803-843). #6144 says 'Tracks' because one kind of file is unmeasured: an ATRAC3+ track whose fact chunk is missing, has 4 bytes, or has 12 bytes with two different offsets.

Left: The 75 ATRAC3+ rows of probe case at3-starts (295), which skip in the menu, run in the game context; then the same rule for those tracks. The maintainer could also close this now and keep the rare files in a new issue.

Test: hle-thread-selftest -> NOT_RUN: needs SDL3 headers. The pull request reports it PASS on Linux and Windows

Files: `src/rt/hle_audio_codec.c`, `docs/HARDWARE_ORACLE.md`

### #5706 VFPU prefixes give another result than a PSP

Milestone v0.2.0. Verdict: PARTIAL.

Every form in the issue's table gives the recorded result or stops by name on main since #6144 (a replay of 1,078 recorded rows had no difference). A new thread's FCR31 and the product rounding are done too. The smaller points are not, and the widths that now stop by name compute only on the unlanded branch.

Left: Land the widths branch; then bltzall and bgezall, the denormal add, the condition delay and the two refused words, each with its line from pspautotests, or a sentence in the docs that says why not. No known game uses any of them.

Held by: claude/ecstatic-babbage-dmmnxc-vfpu-widths, 2026-12-28, for the widths only

Test: NOT_RUN: vfpu-interp-selftest was not built here; the pull request reports it PASS (9,975 checks)

Files: `tools/codegen.py`, `src/rt/guest_interp.c`, `src/rt/fp_convert.h`, `src/rt/vfpu_interp.c`

### #5708 LittleBigPlanet hash loop in the interpreter

Milestone v0.2.0. Verdict: NEEDS:disc.

Fixed on main by 3857fa478 (#6087): _entry_after_padding in tools/analyze.py:2830 makes the first instruction after a return's padding an entry. The synthetic program runs without a dispatch miss. The LittleBigPlanet half of 'Done when' has not been run.

Left: A new LittleBigPlanet package and a 90 second run whose log shows no interpreted instructions at that address.

Test: python3 -m unittest tools.test_analyze_tailcall tools.test_analyze_non_code -> OK (2 skipped); tools.test_dispatch_call_boundary -k padding -> OK

Files: `tools/analyze.py`

### #5721 Smooth motion shows fewer pictures and the sound drops out

Milestone v0.1.1. Verdict: NEEDS:phone.

6149 (bba8302b7, ac5ca5b2e) lets smooth motion step aside when a device cannot keep up, says so once, and measures the graphics time of each in-between picture. All three 'Done when' lines are about this handheld, and nothing has run on it.

Left: On the Retroid with 6149: a match at 1x and at 2x with smooth motion on; read smooth_motion.gpu_ms, present_ms, stepped_aside and the sound gaps from the run's report (before: 36 pictures a second and 16 gaps at 2x).

Held by: PR 6149

Test: make ace-selftest on b11c4be0 -> PASS (main's rules only); the 6149 presenter tests need SDL3.

Files: `src/rt/ace.c`, `src/rt/gui.c`

### #5730 Sound output tests run in no CI job

Milestone v0.1.1. Verdict: HELD.

Still open: no workflow on main runs audio-selftest, and the Python route to it skips without SDL3 headers.

Left: Land the step of #5845. It is two workflow steps and one wiring test, so it could also be a small pull request of its own or join #6155.

Held by: PR #5845 (Draft, claude/eloquent-johnson-k25x3w, last commit 23 December, label ci-change-approved). It conflicts with main in docs/CI.md, docs/RECOMP_HELPER_INVENTORY.md, src/rt/harness_stubs.c, tools/contrib_check.py and tools/test_contrib_check.py. None of it is on main, in #6155 or in any other coming landing.

Test: grep audio-selftest .github/workflows/ -> no match on main, #6155, #6149 or joined-next

Files: `.github/workflows/ci.yml`, `tools/test_public_ci_wiring.py`, `docs/CI.md`

### #5731 A test that starts to skip goes unnoticed

Milestone v0.1.1. Verdict: HELD.

Still open: tools/ci_test_shards.py:71 counts four reasons, and only TOOLCHAIN_MISSING fails the step (.github/workflows/ci.yml:1590). There is no checked-in list of allowed skips.

Left: Bring #5845 up to main and rebuild the list for the tests added since 23 December; one full hosted run.

Held by: PR #5845 (Draft, claude/eloquent-johnson-k25x3w, last commit 23 December, label ci-change-approved). It conflicts with main in docs/CI.md, docs/RECOMP_HELPER_INVENTORY.md, src/rt/harness_stubs.c, tools/contrib_check.py and tools/test_contrib_check.py. None of it is on main, in #6155 or in any other coming landing.

Test: NOT_RUN: nothing on main

Files: `tools/ci_test_shards.py`, `tools/ci_test_weights.json`, `.github/workflows/ci.yml`, `tools/test_ci_test_shards.py`, `docs/CI.md`

### #5732 Translated code is compared only unoptimised

Milestone v0.1.1. Verdict: HELD.

Still open: no workflow names cosim-selftest-opt or form-sweep-selftest. Both pass on today's main, so only the nightly steps are missing; the note in #5845 that the sweep does not link is out of date.

Left: Three nightly steps in ci.yml with a wiring test. Independent of the rest of #5845.

Held by: PR #5845 (Draft, claude/eloquent-johnson-k25x3w, last commit 23 December, label ci-change-approved). It conflicts with main in docs/CI.md, docs/RECOMP_HELPER_INVENTORY.md, src/rt/harness_stubs.c, tools/contrib_check.py and tools/test_contrib_check.py. None of it is on main, in #6155 or in any other coming landing.

Test: make CC=gcc cosim-selftest-opt -> exit 0; make CC=gcc form-sweep-selftest -> PASS, 106 forms, 0 MISMATCH (both on b11c4be0a)

Files: `.github/workflows/ci.yml`, `tools/test_public_ci_wiring.py`, `docs/CI.md`

### #5734 20 Windows tests that build a game run in no job

Milestone v0.1.1. Verdict: HELD.

Still open for most of them: main's Windows job names 13 route tests, but no job runs TestProductionSmokePackage on Windows or tools/test_player_package_determinism.py.

Left: The step of #5845 plus one green hosted Windows run of it (a manual or nightly run); #5845 itself only tracks this issue for that reason.

Held by: PR #5845 (Draft, claude/eloquent-johnson-k25x3w, last commit 23 December, label ci-change-approved). It conflicts with main in docs/CI.md, docs/RECOMP_HELPER_INVENTORY.md, src/rt/harness_stubs.c, tools/contrib_check.py and tools/test_contrib_check.py. None of it is on main, in #6155 or in any other coming landing.

Test: NOT_RUN: Windows only

Files: `.github/workflows/ci.yml`, `tools/test_production_smoke.py`, `docs/CI.md`

### #5739 No Windows job draws with Vulkan

Milestone v0.1.1. Verdict: PARTIAL.

The nightly windows_vulkan job landed as 4e644ead1 (#6045), and its first run is green: GitHub run 52287185779 (nightly, a5dd53d96, 28 December 2026), every step passed in 17 minutes. Only two sentences are out of date.

Left: Correct the two sentences (first green run 28 December 2026, 17 minutes; the 75-minute limit can come down) and close.

Test: Hosted: job 'Windows Vulkan on lavapipe (informational)' in run 52287185779 -> success (read from GitHub's public API)

Files: `docs/CI.md`, `docs/NATIVE_UI_REGRESSION_MATRIX.md`

### #5824 Add a game from the PSP's UMD drive

Milestone v0.2.0. Verdict: NEEDS:psp.

The issue asks for four checks on a PSP before any code, and none is answered. No code looks for such a drive.

Left: The four observations, then the feature.

Test: NOT_RUN: nothing to test

Files: `src/player/main.c`, `src/core/nk_platform_win32.c`, `src/core/nk_platform_posix.c`

### #5828 REUSE compliance checked in CI

Milestone v0.2.0. Verdict: FREE.

Nothing exists on main or on any branch: no REUSE.toml, no LICENSES folder. 1,288 of 2,188 tracked files hold an SPDX line.

Left: Everything. Order: finish #5829's record fixes first, then generate REUSE.toml from the ledger, then the CI job.

Test: NOT_RUN: nothing to run

Files: `REUSE.toml`, `LICENSES/`, `tools/ (generator and test)`, `.github/workflows/reuse.yml`, `README.md`, `assets/public_provenance_ledger.json`

### #5829 One ScanCode run over the project and a release

Milestone v0.2.0. Verdict: PARTIAL.

The repository half is done and its fixes to NOTICE.md are on main through #6145. The release package was never scanned, and four record questions from the scan are still open. joined-next only tracks it and adds nothing.

Left: Scan the published v0.1.0 Windows ZIP (public download), fix the five records above, post the summary.

Test: NOT_RUN: no ScanCode here

Files: `NOTICE.md`, `CREDITS.md`, `assets/third_party_components.json`, `tools/publish_audit.py`, `docs/provenance/IMPLEMENTATION_PROVENANCE.json`

### #5830 Invite link to a friend's room

Milestone v0.2.0. Verdict: FREE.

Decided on 28 December: a nakagawa:// link, after v0.1.1. Nothing registers or reads such a link on main or in a branch. The rule for a matching build comes with #6149.

Left: Everything but the decision. Best after #6149 has landed.

Test: NOT_RUN: nothing to test

Files: `src/core/`, `src/player/player_state.c`, `src/player/main.c`, `src/rt/overlay/`, `tools/stage_install.py`, `android/app/src/main/AndroidManifest.xml`, `docs/SETUP.md`

### #5832 Corners of triangles and sprites rounded as on a PSP

Milestone v0.1.1. Verdict: NEEDS:disc.

The rule is on main since #6060 (434a56c94): one helper, ge_corner16/ge_corner_snap in src/rt/ge_shared.h:311-312, is used by ge.c, ge_gpu.c, psp_tnl.vert and motion_tap.c. The issue's third condition, a few games compared before and after, was never done, and the report of the joint branch keeps the issue open for exactly that.

Left: Compare two or three games in 2D and 3D before and after 434a56c94 (small 2D pictures drawn as triangles first, they can look a little softer).

Test: make -j2 CC=gcc GAME_NAME=ci ge-cpu-profile-validate-selftest -> PASS, failures=0 in all three runs (software renderer, main b11c4be0). gpu-coherence-selftest --case corner-grid: NOT_RUN, no Vulkan here.

### #5842 Play online button and live count

Milestone v0.1.1. Verdict: PARTIAL.

The live count with the second number for Nakagawa players is on main (#5905, #5876). The Play online button is in PR #6149 (3c29b38ba and later), whose text doesn't mention it. The other servers and Switch server exist only in claude/online-switch-server-20261223, which has not been joined.

Left: Join 1e8aeb614 with #6149 (17 files, 1000 lines, older base); the invite line; one real match started with the button.

Held by: PR #6149 for the button; claude/online-switch-server-20261223 (2026-12-24) for the servers

Test: NOT_RUN: the button's tests need SDL3; read only

Files: `src/player/adhoc_servers.c`, `src/player/main.c`, `src/player/ui/scr_title.c`, `src/player/ui/player_ui_nk.c`, `docs/SETUP.md`

### #5861 No accidental Back at the edge; other apps' music stops

Milestone v0.2.0. Verdict: PARTIAL.

Nothing is on main or in 6149. Wave-2 commit 1152c235e covers the edge areas and the sound request, but its third part is not connected: sdl3vk_touch_pending() is set and has no caller, so touches still wait for the next picture inside the game. The commit has no tests.

Left: Let the scheduler pump when a touch is pending (or drop the unused function), tests for the edge areas and for asking and giving back the sound with stand-in classes, then the three checks on a phone. Android also limits how much of each edge an app may keep.

Held by: wave 2 commit 1152c235e (2026-12-28)

Test: NOT_RUN: 1152c235e adds no test; its Android part needs an Android build.

Files: `src/rt/sched.c`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `android/app/src/main/java/io/github/jstar269/nakagawa/TitleActivity.java`, `tools/test_android_build.py`

### #5866 Linux systems from 2022

Milestone v0.2.0. Verdict: FREE.

The release still needs glibc 2.39 (.github/workflows/provenance-attestation.yml:1302, docs/SETUP.md:625). No branch works on it. The launcher script already refuses an older system by name.

Left: Build the player and SDL3 against glibc 2.35 (an older container), change the baseline in the release job, and a way to get CPython on the old systems. The workflow file is yours to approve.

Test: NOT_RUN: no change to test

Files: `.github/workflows/provenance-attestation.yml`, `tools/linux_portable.py`, `docs/SETUP.md`, `docs/PLATFORMS.md`

### #5870 Widescreen Fill: fades in strips done, blurs and glows stay in the middle

Milestone v0.2.0. Verdict: PARTIAL.

Fades drawn in strips reach both sides on main (wide_strip in src/rt/ge.c, #6060), and the centre and the sides use one rule for the covered pixels (ge_sprite_span). Full-screen blurs and glows, which the title and the first paragraph also name, still stay in the middle; on 28 December the owner decided to leave that so for now and keep the issue open for the full fix.

Left: Blurs and glows on the two sides: they sample the finished picture, which has no pixels beyond its edges, so the effect needs the side canvas as its source, in ge.c and in the Vulkan renderer.

Held by: Wave-2 commit 89ef93cf0 holds only the small menu fix and the documentation; nobody holds the full fix.

Test: ge-cpu-profile-validate-selftest (holds the strip cases) -> PASS on main b11c4be0.

Files: `src/rt/ge.c`, `src/rt/gpu_sdl3vk/ge_gpu.c`, `docs/ENHANCEMENT_CONTRACT.md`, `tests/native/ge_cpu_profile_validate_selftest.c`

### #5872 Your own music in games

Milestone v0.2.0. Verdict: FREE.

Decided on 28 December: after v0.1.1, off by default, never in Authentic, new file src/rt/music_pack.c. Nothing is written yet, on main or in a branch.

Left: The whole feature. The made-up-track part can be done from the cloud; choosing the first game's kind of music needs its disc.

Test: NOT_RUN: nothing to test

Files: `src/rt/music_pack.c`, `src/rt/hle_audio_codec.c`, `src/player/player_state.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #5873 Extras for Maverick Hunter X (proposal)

Milestone v0.2.0. Verdict: DECISION.

Written four days ago from a player's ideas; no code. The easiest of the three, your own music, already has its own issue (#5872, v0.2.0). The other two change the game and wait for it to be playable (#3366).

Left: Everything; nothing can start before #3366 and #3522.

Test: NOT_RUN: nothing on main claims to settle this

### #5894 Local play: last words get lost

Milestone v0.2.0. Verdict: LANDING:6149.

Fixed in PR #6149 (5144f6857, 32709c240, b3811b176): what waits is still sent when a player closes, leaves or stops hosting, within 250 ms in all. The PR's text doesn't name the issue, so it won't close by itself.

Held by: PR #6149

Test: make CC=gcc lan-host-selftest on a056151f5 -> all 842 checks passed

### #5895 Local play: connect a moment too early

Milestone v0.2.0. Verdict: LANDING:6149.

Fixed in PR #6149 (3218ed9df, 32709c240): the host keeps an early connect for up to 300 ms and tries it again, at most eight for a player, and then refuses as before. The PR's text doesn't name the issue.

Held by: PR #6149

Test: make CC=gcc lan-host-selftest on a056151f5 -> all 842 checks passed

### #5900 A held file stops an update or backup

Milestone v0.1.1. Verdict: MAIN. On the lead's list: laptop.

All three places wait on main now. The update install tries for about five seconds (b11c4be0a, src/player/update_check.c:1453), the backup reads a file that another program writes to and names a file it can't use (b11c4be0a, src/core/nk_zip.c:1872 and :1999), and both renames of the first move wait three seconds (6dcc8f2bf and 91c711abe, src/core/nk_memstick_layout.c:1815 and :2938). #6145 says Tracks without a reason; the reports behind it (#6018, #6077) name three leftovers, of which two are done now and one, a try with a real virus scanner, was never run.

Test: test_update_check on main -> 'the new version's folder waits for a held file: PASS', all others PASS (1 skipped as root); test_player_state on main -> 'AUTO_SAVE_BACKUP a save another program writes PASS', exit 77 (4 cases skipped as root). The Windows cases run only in hosted CI

### #5903 A permission question closed without an answer never comes back

Milestone v0.1.1. Verdict: NEEDS:phone.

The code is on main through #6035: the note is saved in onRequestPermissionsResult and only after a real answer. Android documents what a closed question reports only for notifications, not for this permission, so the rule needs the device test that the issue names.

Left: On a phone with Android 17 (only there is home network access asked for; app data cleared): start Local play, Continue, Back; the log must say PERMISSION_ANSWERED closed and the sentence must come again. Then Don't allow twice; it must stay away.

Test: python3 -m unittest tools.test_android_build on b11c4be0 -> 246 run, OK, 8 skipped (the probe test included).

### #5923 A picked file can be lost while another is copied

Milestone v0.1.1. Verdict: LANDING:6149.

All six points are in 6149's tree (114c67a26, c2f092c73, 332460fd2) with a test each; none is on main. PR 6149's text does not list the issue, so it will not close by itself.

Left: Nothing in code. The issue also suggests one try by hand on a phone, which nobody has done.

Held by: PR 6149 (not named in its text)

Test: Tree a056151f: build/test_player_state -> 0 failures, exit 77 (13 cases skipped because it ran as root); python3 -m unittest tools.test_android_build -> 256 run, OK, 8 skipped. The SDL3 launcher tests cannot run here; the test bench report d120d02c1/9636dd513 says tests/native/test_player_ui.py ran whole on 1512e8b2 (which contains 6149): 688 run, 0 failed, 21 skipped.

### #5924 Pages and buttons that can't work on Android

Milestone v0.1.1. Verdict: LANDING:6149.

All seven listed points are in 6149's tree (a51bf7c95, 23629ff33, d65591245 and followers); main still has the faults. PR 6149's text does not list the issue. Two dead buttons that the issue does not list stay: Settings still offers Open data folder and Open logs on Android.

Left: For this issue nothing in code. Follow-up worth one line of its own: hide 'Open data folder' and 'Open logs' in Settings on Android (scr_settings.c:588-590), where both end in an error card because the folder is private to the app.

Held by: PR 6149 (not named in its text)

Test: Tree a056151f: build/test_player_state -> 0 failures, exit 77 (13 cases skipped because it ran as root); python3 -m unittest tools.test_android_build -> 256 run, OK, 8 skipped. The SDL3 launcher tests cannot run here; the test bench report d120d02c1/9636dd513 says tests/native/test_player_ui.py ran whole on 1512e8b2 (which contains 6149): 688 run, 0 failed, 21 skipped.

### #5929 Our pause never starts when the app is left

Milestone v0.2.0. Verdict: NEEDS:phone.

6149 (eaa22d081) takes SDL's background and foreground news from an event watch, with its own time, and fixes closing while away; main still reads them from the queue, where they never arrive on Android. The issue's five cases have tests, the last step is the phone. 6149's text does not name the issue.

Left: On a phone: a game with music and a timer, Home for one minute, return through Recents; the timer must not have moved, the log has one 'SR_PAUSE: entered source=background' and one 'resumed' for each trip. Then swipe the game away and see its process end.

Held by: PR 6149 (does not mention the issue)

Test: NOT_RUN here: both tests need SDL3. The bench report for 1512e8b2 (contains it): sched-selftest and gpu-capture-selftest PASS.

### #5936 Vulkan: overlapping places in video memory show an old picture

Milestone v0.2.0. Verdict: PARTIAL.

The four cases of the list are handled on main since #6060 (vram_box_settle and the drawn boxes in ge_gpu.c, tested by overlap-order and overlap-plain), but src/rt/gpu_sdl3vk/README.md:84 still says that showing or copying a place whose newest bytes are depth gives the colour picture's pixels. The branch reports also name orders that draw colour and depth into the same bytes by turns as still wrong.

Left: Show and copy the depth bytes when they are the newest; keep exact shapes, or write back in order of age, where colour and depth share bytes. The list k_rrr_known in #6149's rtt-rows-random is the ready test: the work is done when it is empty. No game is known that needs either.

Test: gpu-coherence-selftest --case overlap-order: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`, `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc`, `src/rt/ge.c`

### #5939 Pause picture after a turn, buttons over texts, 30 FPS games look late

Milestone v0.2.0. Verdict: PARTIAL.

The first two points are on main through #6145. The third is only half done: a 30 FPS game gets its own limit once most of its pictures fit 16.68 ms, but one that always needs more, the very case in the issue, still counts as late. A phone has seen none of it.

Left: A 30 FPS game that always needs 17 to 33 ms a picture. From its flips and its work it looks the same as a slow 60 FPS game, so the runtime needs another source for the rate. And one look on a phone.

Test: make CC=gcc ace-selftest on b11c4be0 -> PASS; ace-ui-selftest -> SKIP (no Vulkan headers); tools.test_android_build -> 246 run, OK, 8 skipped.

Files: `src/rt/ace.c`, `src/rt/gpu_sdl3vk/sdl3vk.c`, `assets/title_manifest.schema.json`, `docs/ANDROID_DEVELOPMENT.md`

### #5943 Saves: the Memory Stick folder is missing or can't be written

Milestone v0.1.1. Verdict: LANDING:wave2. On the lead's list: laptop.

#6077 fixed the three listed cases on main, but with the folder itself gone the card does not say what is missing, and with folder and record both gone the Saves page still works in the old folders. Commit 5e9c6d5a6 (branch claude/bold-hopper-59fvyk, with its review in ac67e582b on codex-rvsaves2-20261228, a parent of the wave2 branch) settles both. It is not in #6149 and not in joined-next.

Held by: wave2 (codex-rvsaves2-20261228, ac67e582b)

Test: On ac67e582b as an ordinary user: ./test_player_state -> passes (exit 77, only the git-status case not run); --memstick-refusal-cards -> exit 0; ./test_launch_resolution -> exit 0. The drawn-window test needs SDL3: NOT_RUN here.

### #5954 Match stands still after a long pause

Milestone v0.1.1. Verdict: LANDING:6149.

Fixed in PR #6149 twice over: a paused game keeps answering the server, so it isn't dropped (8c993a78e), and if the room is lost anyway, the game's connections end so that the game notices (1c07f04da, src/rt/hle_network.c:2949). The PR's text doesn't name the issue. Nobody has repeated the match.

Left: Nothing in the code. A repeat of the three steps with the landed build is worth five minutes before or after closing.

Held by: PR #6149

Test: NOT_RUN: hle_thread_selftest needs the SDL3 headers here; PR #6149 reports 74,765 checks passed. relay-client-selftest and lan-host-selftest passed on a056151f5

### #5967 test_disc_expand fails now and then on Windows

Milestone v0.1.1. Verdict: NEEDS:windows-pc.

The cause is fixed on main through #6145: the import waits until the file's clock tick has passed (src/core/nk_disc_expand.c:1158, nk_platform_file_clock_past). The author and #6145 left it open on purpose, because the failure was 1 in 44 on Windows and only repeated runs there can show that it is gone.

Left: About 200 runs of test_disc_expand on Windows without the two lines from the issue.

Test: python3 -m unittest tools.test_disc_expand -> 28 tests OK (Linux). The tick exists only on Windows.

### #5969 Restore and Add a save on drives without hard links

Milestone v0.2.0. Verdict: LANDING:wave2. On the lead's list: laptop.

On main since #6077 the marker file gets its name by a check and a plain rename under the stick's lock, so Restore and Add a save work on such a drive (src/core/nk_platform_posix.c:275-287). The test for it and the true reason in the message are only in fb0641e5a on the saves lane; on main Restore still tells the player to close programs (src/player/player_state.c:16880-16885).

Held by: wave2 (codex-rvsaves2-20261228, ac67e582b)

Test: On ac67e582b: ./test_player_state --save-swaps -> exit 0, 'a restore and an added save need no hard links, and replace no record'

### #5982 Ask before a chosen game build file is unpacked

Milestone v0.1.1. Verdict: LANDING:6149.

6149 contains the whole branch of PR 5985 (099c085be, 016f288f6): the question comes right after the pick, opens on Cancel, and importing that same build does not ask again. PR 6149's text does not list the issue, and PR 5985 stays open beside it.

Left: Nothing in code. Close PR 5985 as contained when 6149 lands.

Held by: PR 6149 (not named in its text); PR 5985 is the same change on its own

Test: Tree a056151f: build/test_player_state -> 0 failures, exit 77 (13 cases skipped because it ran as root); python3 -m unittest tools.test_android_build -> 256 run, OK, 8 skipped. The SDL3 launcher tests cannot run here; the test bench report d120d02c1/9636dd513 says tests/native/test_player_ui.py ran whole on 1512e8b2 (which contains 6149): 688 run, 0 failed, 21 skipped.

### #5987 Smaller downloads

Milestone v0.1.1. Verdict: PARTIAL.

claude/nifty-dijkstra-tssy94 takes the Windows ZIP from 283 to 123 MB, Setup.exe from 142 to 79 MB and the Linux archive from 82 to 61 MB, with tests, on Linux and under Wine. Most of its commits are in codex-wave2; 8c8ab6d5b and 77f3350d8 are not. About 10.5 MB of second DLLs stay on purpose, and you asked for an issue of their own before this one closes.

Left: Land the branch with its last two commits (tools/stage_install.py, tools/stage_runtime_dlls.py and tools/lint_docs.py are protected); try the finished ZIP on a real Windows PC without internet; file the issue for the DLL copies.

Held by: claude/nifty-dijkstra-tssy94 (2026-12-28) and claude/codex-wave2-20261228

Test: NOT_RUN: packaging needs the attested programs; read only

Files: `tools/stage_install.py`, `tools/stage_runtime_dlls.py`, `tools/nk_core/prereq_fetcher.py`

### #5988 Name the saves folder when it belongs to another account

Milestone v0.2.0. Verdict: LANDING:wave2. On the lead's list: laptop.

Main has a card for a stick that can't be written, but a whole saves folder that is closed to this account is still taken for a stick in use. Commit a63db54df on the saves lane (reviewed in ac67e582b) names the saves folder on the card and opens it, and names a link as the link. It is not in #6149 and not in joined-next.

Left: Nothing in code. Close it only after the hosted Windows job has run test_saves_of_another_account without a NOT_RUN line.

Held by: wave2 (codex-rvsaves2-20261228, ac67e582b)

Test: On ac67e582b as an ordinary user: ./test_player_state --memstick-refusal-cards -> exit 0, 'the saves folder of another account is named and opened PASS'

### #5989 Release scan for original game bytes on real discs

Milestone v0.1.1. Verdict: NEEDS:disc.

The scan and its command are on main, and #6140 (a79365a31) fixed one false alarm. It has never run against a real disc. An unlanded branch fixes two more faults that were found with the published packages.

Left: Land 84e5f1836 (no pull request yet, and in no coming landing), then the private runs.

Held by: origin/claude/ecstatic-babbage-dmmnxc-release-scan (84e5f1836, 28 December, contrib-check OK) holds the public part

Test: NOT_RUN: needs private discs

Files: `tools/stage_install.py`, `tools/test_stage_install.py`, `tools/test_psp_decrypt.py`, `docs/PREVIEW_RELEASE.md`

### #5995 Split the two largest native test files

Milestone v0.1.1. Verdict: FREE.

Nothing has started, and the files have grown: hle_thread_selftest.c has 106,361 lines (86,019 in the issue) and test_player_state.c 60,911 (43,569). The coming landings add about 12,000 changed lines to them.

Left: All of it. Do it right after #6149, joined-next and wave 2 have landed, or it conflicts with all three.

Test: NOT_RUN: nothing to run

Files: `tests/native/hle_thread_selftest.c`, `tests/native/test_player_state.c`, `mk/selftests.mk`, `mk/native_ui_tests.mk`, `CMakeLists.txt`, `tools/ci_test_shards.py`

### #5998 One copy of shared GPU, test and platform helpers

Milestone v0.1.1. Verdict: FREE.

None of the five points has started: the five pass files keep their own memory and image helpers, gpu_open is still in six selftests, and both platform files still have their own folder-size code.

Left: All five, one pull request each. The first needs a picture comparison on a real game with a graphics card; the other four don't.

Test: NOT_RUN: nothing to run

Files: `src/rt/gpu_sdl3vk/*_selftest.c`, `src/core/nk_platform_posix.c`, `src/core/nk_platform_win32.c`, `tests/native/hle_thread_selftest.c`

### #5999 Ports: menu pages, controls, hooks

Milestone v0.3.0. Verdict: FREE.

#3400's two parts landed today with #6145 (src/rt/nk_port.h, docs/PORTING.md:270). The three parts of this issue are not started; docs/PORTING.md:325 says so. Order decided on 28 December: menu pages, then controls, then hooks; after v0.1.1.

Left: All three parts. The report of claude/port-seam-r2 (a1a4cbe19) already sketches each.

Test: NOT_RUN: nothing to test

Files: `src/rt/nk_port.h`, `src/rt/nk_port.c`, `src/rt/overlay/nk_overlay.c`, `src/core/nk_input_profile.c`, `tools/codegen.py`, `docs/PORTING.md`

### #6000 Starter project for a port

Milestone v0.2.0. Verdict: FREE.

Its requirement #3400 landed today with #6145. Decided on 28 December: a folder examples/port-starter/, and you look at the list of its files first. No branch has it.

Left: Everything. First step: the list of files for your yes. Limits to plan for: only Make's build reads a port's files, and the player refuses to package one (PACKAGE_PORT_SOURCES_UNSUPPORTED, docs/PORTING.md:316-321).

Test: NOT_RUN: nothing to test

Files: `examples/port-starter/`, `docs/PORTING.md`, `assets/public_source_profile.json`

### #6013 60 FPS package: a late frame can get lost

Milestone v0.1.1. Verdict: NEEDS:disc.

The effect is known only from a made-up program: 12 updates, 6 frames shown (docs/ENHANCEMENT_CONTRACT.md section 11.3.2.8, test_flip_wait_cost_is_counted). The counters to measure it in the game are on main since #6145 (PERF_UPDATE_WAITS, src/rt/perf.c:1203-1220). Nobody has run the game.

Left: One match with package 16 and SR_PERF=1, and the same match without the test-first wait: updates, frames shown, late waits.

Test: NOT_RUN: nothing to run for an open item

Files: `src/rt/hle_route.c`, `assets/enhancements/ucus98701-60hz.json`

### #6040 Windows paths over 260 characters in the launcher

Milestone v0.1.1. Verdict: PARTIAL.

The dangerous half is on main (#6077): a path that is too long is no longer taken for a missing one, and a backup names it (src/core/nk_platform_win32.c:297-318). #6144 added the long-path line to the program files. The chosen fix, the extended form for every file call, has not been started: about 50 calls still take ordinary paths. The owner's choice is written only in commit 53b9405f6, not on the issue.

Left: The extended form for all file calls of the launcher, with the update and build refusals looked at again, and the reason in a refused restore.

Held by: Nobody: it was waiting for #6077, which is on main now.

Test: python3 -m unittest tools.test_app_icon -> 35 tests OK, 6 skipped (Windows only); the long-path cases of test_player_state are Windows only: NOT_RUN

Files: `src/core/nk_platform_win32.c`, `src/core/nk_shared_helpers.c`, `src/core/nk_library.c`, `src/core/nk_input_profile.c`, `src/core/nk_title_manifest.c`, `src/core/nk_psp_npumdimg.c`, `src/core/nk_decrypt_main.c`, `src/core/nk_xb.c`, `src/player/package_builder.c`, `src/player/setup_staging.c`, `tests/native/test_player_state.c`

### #6047 Mod folder for every game

Milestone v0.2.0. Verdict: PARTIAL.

The half that runs in the game landed today with #6145 (src/rt/iso_mods.c, docs/SETUP.md:2232): folders, order, reasons, longer and shorter files, off online. The launcher has no page: mods are switched on with two environment variables.

Left: The Mods page of a game, the folder below the data folder, saving the switches and the order, and handing SR_MODS and SR_MODS_DIR to the game.

Test: python3 -m unittest tools.test_disc_mods on main -> 25 tests OK

Files: `src/player/player_state.c`, `src/player/player_state.h`, `src/player/ui/scr_title.c`, `src/core/nk_launch.c`, `src/ui/nk_ui_text.h`, `tests/native/test_player_state.c`, `docs/SETUP.md`

### #6048 The player in other languages

Milestone v0.2.0. Verdict: FREE.

No language file, setting or loader exists. Most launcher text is in src/ui/nk_ui_text.h (2,234 lines), but hundreds of sentences are still written directly in src/player/player_state.c and other files. The pseudo-text tests exist.

Left: Everything. The first useful step is to move the remaining sentences into the table and add the check.

Test: NOT_RUN: nothing to test

Files: `src/ui/nk_ui_text.h`, `src/player/player_state.c`, `src/player/main.c`, `tools/`, `CONTRIBUTING.md`

### #6049 gpu-mips-selftest fails on one Intel chip at 4x with 16x filtering

Milestone v0.2.0. Verdict: NEEDS:windows-pc.

Nothing on main or on any branch touches this; the test's scale-aware part is unchanged (src/rt/gpu_sdl3vk/tex_mips_gpu_selftest.inc:310-340). The cause needs two experiments on the same Intel chip.

Left: On that chip: run the same case with anisotropic filtering off, and with a sampler whose maxLod is 0; then fix the sampler or widen the test's limit with the reason.

Test: NOT_RUN: needs the Intel UHD Graphics chip and its Windows driver.

Files: `src/rt/gpu_sdl3vk/tex_mips_gpu_selftest.inc`, `src/rt/gpu_sdl3vk/ge_gpu.c`

### #6050 Let the player use long Windows paths

Milestone v0.2.0. Verdict: PARTIAL.

The change is on main since #6144: the player and the games say longPathAware (tools/make_app_icon.py:527), and a Windows test makes, moves, lists, reads and deletes a save in a 300-character folder with the setting on, and is refused with it off (tools/test_app_icon.py:603-660). One check of the issue is not recorded: whether SDL and the graphics driver take such paths.

Left: One check that the launcher starts from a folder deeper than 260 characters with its fonts and pictures, or a clear message.

Test: python3 -m unittest tools.test_app_icon -> 35 tests OK, 6 skipped on Linux; test_long_paths_follow_windows_policy runs on hosted Windows

Files: `tools/test_app_icon.py`

### #6051 3DS sound without the console's own file

Milestone v0.2.0. Verdict: DECISION.

A proposal from 25 December, nothing imported. It sits behind work that does not exist yet: today's 3DS build has no sound at all, with or without dspfirm.cdc (src/platform/n3ds/lite_main.c:375 forces the null output).

Left: First ordinary sound on the 3DS (#4000), then this.

Test: NOT_RUN: nothing on main claims to settle this

Files: `docs/`, `assets/public_provenance_ledger.json`

### #6058 Above 1x a stretched sprite reads back a little different, and a thin seam

Milestone v0.2.0. Verdict: DECISION.

No commit names this issue. The first case is already written down as how the renderer works above 1x (docs/ENHANCEMENT_CONTRACT.md section 11.1: a readback returns the top-left device sample), and since #6145 landed today Authentic always draws at 1x, so only Enhanced and Ace can meet it.

Left: A decision on the first case, and a look for the seam in a game at 2x.

Test: NOT_RUN: nothing to test yet.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`, `docs/ENHANCEMENT_CONTRACT.md`

### #6071 Import stubs of Crazy Taxi's second program

Milestone v0.1.1. Verdict: NEEDS:disc.

Fixed on main by e6c8b432d (#6081): import_stub_placement in tools/analyze.py:1000 finds every stub from the module's import table, whatever its section is called, in both module paths of tools/codegen.py. The regression the issue asks for exists and passes. The second 'Done when' line, a Crazy Taxi run, has not been made.

Left: Build Crazy Taxi: Fare Wars (ULUS10273) with today's main, choose a game, and see that it gets past the first system call. A later stop would be an issue of its own.

Test: python3 -m unittest tools.test_codegen_import_stub_sections -> 9 tests, OK

Files: `tools/analyze.py`, `tools/codegen.py`

### #6074 Gran Turismo's race is drawn in software because of odd mip levels

Milestone v0.1.1. Verdict: NEEDS:disc.

#6149 draws these textures on the graphics card: 24099240c puts the levels side by side in one image (tex_sheet_upload, src/rt/gpu_sdl3vk/ge_gpu.c:7472) and no state gives the reason 'mips' any more (gpu_state_unsupported_reason, ge_gpu.c:11845). The race itself has not been measured. #6149's own text does not name this issue, so nothing would close or track it.

Left: After #6149 lands: play Gran Turismo's race with SR_GPU_STATS=1, note pictures per second, and check that no GEGPU_FALLBACK line says mips.

Held by: PR #6149 (claude/third-round-20261227, commit 24099240c of 25 December).

Test: gpu-coherence-selftest --case mip-sheet: NOT_RUN, no Vulkan driver here.

Files: `src/rt/gpu_sdl3vk/ge_gpu.c`

### #6076 Validation layer reports WRITE_AFTER_WRITE on the interlock path

Milestone v0.2.0. Verdict: FREE.

docs/DEBUGGING.md:3127-3131 on main already claims that the layer does not model the fragment shader interlock, but nobody has shown it from the Vulkan specification, and the self-test still ends as failed with the shader-access heuristic on. No branch or commit names the issue.

Left: A short written proof with sources, then a narrow exception in the self-test (message, stage, set 2 binding 0, interlock path only) with a test on made-up messages that any other message still fails. The last check is one run on a card with the interlock.

Test: NOT_RUN: hosted and local software drivers don't have the interlock path.

Files: `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc`, `tests/native/gpu_coherence_selftest.c`, `docs/DEBUGGING.md`

### #6079 3DS: two threads that can outlive the program

Milestone v0.2.0. Verdict: NEEDS:3ds.

The code is on main since #6144. sched_host_work_stop ends the worker after its current call and drops the queue (src/rt/sched.c:4994), and the 3DS exit stops both threads and the sound before the memory goes (src/platform/n3ds/lite_main.c:263-273). The issue also asks for a run in the emulator with sound on, and the 3DS player has no sound yet (#6051).

Left: The emulator run with sound, which can only happen once #6051 gives the 3DS build sound.

Test: sched-selftest NOT_RUN here: no SDL3. Hosted CI ran it green on the landings of 28 December.

### #6092 Authentic: one to one with a PSP (umbrella)

Milestone v0.2.0. Verdict: PARTIAL.

A list, not one job. Of its lines only the short delay before a voice is done. Picture work sits in #2808, #5832 and #343, short waits in #6101, and the drawing-time model still needs SR_GE_TIMING=1. The Memory Stick was measured on 28 December, but the register lists that case as NOT_RUN and no code uses it.

Left: All lines but the voice delay. From the cloud: the sentence about the model, the log line, and the 28 December Memory Stick table in the register.

Test: NOT_RUN: umbrella

Files: `docs/ENHANCEMENT_CONTRACT.md`, `docs/HARDWARE_ORACLE.md`, `src/rt/hle.c`

### #6094 Hot Shots Tennis: 84 unreviewed functions

Milestone v0.1.1. Verdict: PARTIAL.

None of the 84 is unreviewed on main any more: all 84 read 'partial' in tools/import_audit_baseline.json (counted by name), and sceNetEtherStrton has a handler. The open PSP questions sit in seven built probe cases, as the issue asks. One line is left: a difference that was found (a paused movie) is neither fixed nor in an issue of its own.

Left: Fix the paused-movie writes (the recorded test playmode.expected gives the answer) or open an issue for it. After that every 'Done when' line is met; running the seven PSP cases can move to #2807.

Test: own count over tools/import_audit_baseline.json -> 84 partial, 0 unreviewed; hle-thread-selftest NOT_RUN: needs SDL3 headers

Files: `src/rt/hle_mpeg.c`, `tests/native/psmf_media_selftest.c`

### #6101 Short waits end too early in Authentic

Milestone v0.2.0. Verdict: PARTIAL.

Wave-2 commit 767b43667 says 'Fixes #6101', but it does not do what the issue asks. It adds a developer switch, SR_WAIT_TIMING=1, that is off by default and follows no mode, so Authentic runs exactly as before. It covers only sceKernelDelayThread and timed sceKernelWaitSema, and its own text says no game, Windows or Android was run.

Left: After landing: the rule for the other waiting calls, the switch tied to Authentic in the launcher, host wake-up lateness on three systems, a count in two games and a match of Tennis. Reword the commit or the pull request to 'Tracks #6101', or GitHub closes the issue.

Held by: wave2 767b43667 (2026-12-27), claude/short-waits-20261226

Test: hle-thread-selftest and sched-selftest -> NOT_RUN: need SDL3 headers

Files: `src/rt/hle_kernel_thread.c`, `src/rt/hle_kernel_sync.c`, `src/rt/hle_kernel_time.c`, `src/player/player_state.c`

### #6103 The picture turns upside down for a moment at a game's start

Milestone v0.1.1. Verdict: FREE.

Nothing addresses it on main or any branch: the title activity still declares sensorLandscape and fixes the direction only in onCreate, as the issue says. The cause is read from the code, not shown.

Left: A fix a cloud session can write: a second activity entry for the title that takes the launcher's direction (screenOrientation behind, or the fixed landscape), chosen by the launcher when the device is such a handheld, with a host test of the choice. Then twenty starts on the Retroid with the sensor the other way round.

Test: NOT_RUN: nothing to test; the effect needs the handheld.

Files: `android/app/src/main/AndroidManifest.xml`, `android/app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java`, `android/app/src/main/java/io/github/jstar269/nakagawa/TitleActivity.java`, `android/app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java`, `tools/test_android_build.py`

### #6109 Recording writes a new picture one frame late

Milestone v0.2.0. Verdict: PARTIAL.

The cause is fixed on main through #6144: while a recording runs, the picture slot follows the guest's VBLANK and not host time (src/rt/gui.c, 9eb292974). #6144 says what is missing: a record of two identical runs with the software renderer.

Left: Record one public demo twice (showcase demo or gu-cube, software renderer, deterministic clock, same pad script) and compare the pictures; best as a test beside the display smoke.

Test: NOT_RUN: gui-present-selftest needs SDL3; the full hosted run of #6145's head (52311982942) ran it on Linux and Windows, green

Files: `tools/test_production_smoke.py`, `docs/DEBUGGING.md`

### #6133 Small points left from the review of #6117

Milestone v0.2.0. Verdict: MAIN.

Every point is in 15b868ddc (#6144), whose repair commit 70956350f says 'Closes #6133', but the pull request did not name the issue. I checked each point against the files on main.

Test: python3 -m unittest tools.test_psp_oracle -> 948 tests OK, 2 skipped; tools.test_hle_manifest and tools.test_psp_readiness -> 237 tests OK

### #6154 The launcher's window stops while a whole disc is checked before a rebuild

Milestone v0.2.0. Verdict: FREE.

True on main: the start of a build reads the whole disc on the window's thread (src/player/player_state.c:13755), and Rebuild all does the same for every image with the same disc ID (player_state.c:26986). joined-next has the same calls (15305 and 30543). No branch names the issue.

Left: All of it.

Test: NOT_RUN: nothing to run for an open item

Files: `src/player/player_state.c`, `src/player/player_state.h`, `src/player/main.c`, `src/core/nk_title_manifest.c`, `src/ui/nk_ui_text.h (one line for the row)`, `tests/native/test_player_state.c`, `tests/native/test_player_ui.py`

## 8. The closes of #6149, one line each

| Issue | Holds | Evidence, or what is open |
| --- | --- | --- |
| #3285 | yes (high) | src/rt/gpu_sdl3vk/ge_gpu.c:11845 gpu_state_unsupported_reason has no logic-op reason left; ge_gpu_selftest.inc:6282-6301 compares all 16 operations in 12 multi-batch depth-tested stencil states with ge.c (LOP_DEPTH_CELLS), which is the residual case of the owner's 7 Dec decision; :9904 pins 0 fallbacks. The titles were re-measured in the comment of 1 Dec. |
| #3294 | yes (med) | ge_gpu.c:10870-10888 and psp.frag:769 (BL_WMASK) merge a partial mask on the GPU; no code gives the write_mask reason; ge_gpu_selftest.inc:17968 'write-mask' draws the reported state on every format with 0 fallbacks. Not a done-when point, but nobody re-measured Dissidia since, and README.md:129-140 says that a linear-filtered, mipmapped, Gouraud or fogged colour can still differ from ge.c by more than one step under such a mask. |
| #3297 | yes (high) | ge_gpu.c:12834 tnl_prim_declined implements the proposed rule; ge_gpu_selftest.inc:11031 has the white-box row (LESS, KEEP/KEEP/DECR, 48 triangles: declined on the snapshot path) and :10686 the self-overlapping fan compared with ge.c. The fan's pixels were only checked with the T&L stage forced on (PR #5761), not on a real device with T&L and no interlock. |
| #3311 | yes (med) | ge_gpu.c:12509-12620 (tex_reads_below, tex_bind_span); ge_gpu_selftest.inc:19656 'rtt-below-rows' covers the two stacked 5551 targets with triangle and sprite, guest-only VRAM (RBR_CPU), a depth surface below (RBR_DEPTH) and a sub-rect offset (RBR_OFFSET). Outside the issue's list: 12 random sequences with depth and colour drawn over the same bytes are still wrong on the GPU (ge_gpu_selftest.inc:19936-19944); #5936 (open) is about that order. |
| #3404 | yes (high) | src/rt/gui.c:481-512 writes one SR_MARK line (time, run time, frame, mode, category) and flight event 38; tools/nk_core/report_bundle.py:605-632, 931, 1051 lists marks first in about.txt; selftest gui.c:6227 and overlay screens. The recording idea of the 18 Dec comment is the separate issue #4969 (stays open, PR says Tracks). PR #5846's text records the owner's yes to close it. |
| #4298 | yes (high) | src/rt/gui.c:6562-6700 --pacing-bench (59.94/60/144 Hz, late frame, 500 ms stall, 1 and 15.6 ms wakes), run in gui-present-selftest (:11841); thresholds in tools/test_lite_pause_pacing.py:186-300; tests/native/sched_selftest.c:11540-11650 for vblank_pace. PR #4300 records a killed mutant of each rule. |
| #4318 | yes (high) | docs/SETUP.md:613-645 and src/ui/nk_ui_text.h:1205-1219: two choices, a second question with the freed size, logs and disc images behind an off-by-default box and only inside Nakagawa's folders (owner decisions of 11 and 23 Dec); tests/native/test_player_state.c:20047, 20103, 20189 (failure half-way). |
| #4417 | yes (high) | src/rt/gpu_sdl3vk/sdl3vk_selftest.inc:5228-5275 runs the touch checks as the PC is and again with a foreign pad connected, in use and holding Cross from before the first poll; :4288 filters pads; :5215-5225 restores the selection. Tests only. |
| #4495 | yes (high) | Saves > Copy to a folder: src/player/ui/scr_remove.c:482, player_state.h:75-108, LauncherActivity.SaveCopy (system folder picker, new folder, ZIP of all the game's saves, read back and SHA-256 compared, original stays); docs/ANDROID_DEVELOPMENT.md:119-128, 1438; tools/test_android_build.py:2195. Never run on a device (the issue does not ask for that). |
| #4577 | no (high) | The reported case, a package folder that the player copied to the phone, still stays in the inbox after a verified import: src/core/nk_title_manifest.c:7957 returns without an unpack record. Option 2 of 'Done when' is not met for it either: the page says nothing (src/player/player_state.c:12285-12288, a copy of the installed build gives no line), and docs/ANDROID_DEVELOPMENT.md:805-809 'A copy nothing needs stays' says the page does not ask to delete it and gives no size. I found no owner comment that decides this. The code comment at src/core/nk_title_manifest.c:7945 still claims that the page says how much space it takes. Only a copy that the app unpacked itself from a picked file is removed: src/core/nk_title_manifest.c:7936-7990 needs the unpack record. The sentence that covered the reported case (PR #5885: 'The copy in the package-import folder takes up ... You can delete it to free space.') was taken out again by ae946f275 (26 Dec), together with the size. |
| #4646 | yes (high) | tools/test_android_build.py:2195 runs the launcher's own SaveCopy with a second writer in the folder; any foreign or changed document stops the copy with SAVES_COPY_SHARED (src/ui/nk_ui_text.h:1961); the limitation is rewritten in docs/ANDROID_DEVELOPMENT.md:1443-1452. |
| #4757 | yes (high) | Both points left on 22 Dec are done: tests/native/test_player_ui.py:12415 (page after a failed cover) and :8708-8870 test_loopback_cover_refresh, _cheat_download, _picker_refresh, _badge_cache, _sign_in over a real 127.0.0.1 socket with unreachable, cut short, wrong type, too large, other host, and off sends nothing. Relay: test_nk_adhoc_relay_client.c and hle_thread_selftest.c. These tests are already on main (#6145). The smoke check asked about on 18 Dec is the tool of #4759. |
| #4759 | yes (med) | Page: docs/ONLINE_FEATURES.md:916-940, src/player/main.c:3934, texts src/ui/nk_ui_text.h:1115-1139 (Experimental, Off lines, code as detail), tests test_player_ui.py:12563-12740. Tool: tools/check_online_services.py (not in CI; the PR says it was admitted on 25 Dec). Weak spots, not done-when points: the tool's cover check has never passed against the real service (docs/ONLINE_FEATURES.md:966-970 says to check again before release), and the Cheat database page's own sentence still names no action (src/ui/nk_ui_text.h:1095, the audit note of 20 Dec). |
| #4765 | yes (high) | src/rt/hle_network.c:3170-3174 (a buffer of 0 or less holds nothing, basis stated), :2703 (50 slots, PSP-measured), :2760-2795 (log names the limit met); tests/native/hle_thread_selftest.c:17342-17435 (0 and -1, slots, four sockets, drops 1/10/100, AdhocTerm) and :22537 (process exit). |
| #4766 | yes (high) | src/rt/gpu_sdl3vk/sdl3vk.c:4739 drops a stale pad event before the claim sink at :4749; sdl3vk_selftest.inc:1314-1345 plays the takeover with the menu's claim active. |
| #4859 | yes (high) | src/rt/hle_network.c:3160-3167 refuses another console's address with 0x80410702 (test hle_thread_selftest.c:17097); :2700-2703 limit of 50 datagrams on top of the byte rule (tests :17110, :17342). |
| #4892 | yes (high) | Commit 4649a44fd: listing failure seam instead of listing order (nk_platform_posix.c:1088-1096), stick totals by file identity, checked sums (nk_platform_posix.c:897) and listing errors in the copy walk, each with a test in tests/native/test_player_state.c. |
| #4917 | yes (high) | The copy's line with Cancel copying is drawn on the library, a game's page, the disc card and the wizard (src/player/ui/player_ui_nk.h:568, 666, 767, 1667); tests/native/test_player_ui.py:19715 (game page's picker route) and the test after it (Add to library opens the new game's page). The Android host is a stand-in on the PC. |
| #4949 | yes (high) | src/rt/hle_network.c:3979-3984 and :4648-4658: back-pressure, the matching thread stops reading while 32 events wait, so no event meets a full queue; test hle_thread_selftest.c:18442 (50 packets, none lost). |
| #4959 | yes (high) | Differs from the proposal on purpose: a file `go-offline`, not the reserved network_mode setting (docs/ONLINE_FEATURES.md, 'Not network_mode'). The owner has not commented on that in the issue nk_offline() at every connection, enforced by TestGoOffline (tools/test_prereq_fetcher.py:2489-2560); Android has no Java web client in this tree; first row of the Online page. Safe to add as Closes |
| #5040 | yes (high) | src/rt/ge.c:7068-7075 uses the ACE_WIDE_SHAPE names; src/rt/gui.c:7071-7143 seam test of gui_wide_init to gui_wide_update, called at :11817. |
| #5063 | yes (high) | 1: src/ui/nk_ui_text.h:1318 and test_player_screens.c:7405. 2: docs/SETUP.md:2643-2645, docs/ONLINE_FEATURES.md:853-854, marker-failure case in test_player_state.c. 3: docs/ONLINE_FEATURES.md:850-853 names sceNetAdhocctlTerm. 4: docs/ONLINE_FEATURES.md:876-882 and test_nk_adhoc_lan_host.c:1810. 5: src/core/nk_adhoc_lan_host.c:984 compares bytes 1 to 5, test :1922. |
| #5085 | yes (high) | 1: fallback rename in src/core/nk_platform_posix.c:229-280 with forced EINVAL test. 2: nk_title_manifest.c:7704-7707. 3: src/player/ui/scr_title.c:1165-1172. 4: nk_title_manifest.c:7696 and src/player/main.c:10827-10831. 5: extension macro gone, texts in nk_ui_text.h, junction refused (tools/test_android_build.py test_refuses_a_windows_junction). |
| #5130 | yes (high) | src/core/nk_platform_posix.c:3407 nk_platform_android_new_string at all six places (:3585, :3636-3645, player_host.c:328); skipped entries logged in TitleActivity.java:78-88 and nk_platform_posix.c android_import_entry, TITLE_ENV_INCOMPLETE in nk_android_title.c:162; tools/test_android_build.py:2839 passes U+1F3AE in a launch argument. |
| #5166 | yes (high) | src/player/package_builder.c:2162 package_http_curl_load takes an opener; tests/native/test_update_check.c:3070-3148 pins name order, close and try next, and a failed curl_global_init (M8, M9). |
| #5167 | yes (high) | src/ui/nk_ui_text.h:2507 and src/player/adhoc_servers.c:86 say 7.66 or newer; docs/SETUP.md:657, 2775; loader case test_update_check.c:3125-3131. |
| #5168 | yes (high) | Both transports now name a cancel during connect the same way. It is the failure 'the request was cancelled', no longer 'refused' as the issue words it, on purpose, because the request may have been sent: src/player/package_builder.c:1065-1067; tests test_update_check.c:3805 (libcurl) and test_package_builder.c:5949 (WinHTTP). |
| #5380 | yes (high) | tests/native/test_update_check.c:5735-5741 asserts the card's title and that it does not speak of a file beside the executable. |
| #5384 | yes (high) | tests/native/test_posix_process.c:826-950, subtest 18: 0-2, 1-2, 2 and none closed, times input, exec failure, log failure and no input; checks child descriptors, unchanged parent set, open input and ENOENT. |
| #5398 | yes (high) | src/player/main.c:1115-1142 (numbered request, late reply dropped), src/player/player_state.c:25367 FONT_PICKER_FAILED card with the system's reason; tests test_player_ui.py:5416, 5547-5585. |
| #5399 | yes (high) | tools/nk_core/launcher.py:418 sets SR_DEBUG=0, SR_PERF, SR_PERF_CSV, SR_PERF_JSON; help tools/nk_cli.py:9340, docs/YOUR_OWN_GAMES.md:650, test tools/test_nk_core.py:1111-1127. |
| #5412 | yes (high) | src/player/player_state.c:8185 and src/player/ui/scr_remove.c:193 add the imported copy once; tests/native/test_player_state.c:48476-48509 (with and without a hard link), test_player_screens.c:22310. |
| #5414 | yes (high) | src/player/main.c:10827-10831 settles .android-import-* folders under the single-instance lock, so no running import is touched; nk_title_manifest.c:8129; tests/native/test_player_state.c:11046-11080 (restored byte for byte, half copy removed, unknown kept). |
| #5417 | yes (high) | src/player/input_settings.c:1136 drops Guide in a swap; tests/native/test_input_settings.c:540-575; comments corrected in src/core/nk_input_profile.c:551-553 and the presenter selftest. |
| #5423 | yes (high) | src/core/nk_title_manifest.c:7307 sets inbox_imported also for a refused copy; tests/native/test_player_state.c:11581-11612 covers a named and an unnamed copy. |
| #5430 | yes (high) | src/ui/nk_ui.c:3077-3085 nk_ui_frame_wait_s, period from the display (player_ui_nk.c:7944); tests/native/test_nk_ui_core.c:3615-3649 (60 and 120 Hz, idle 50 ms); docs/PLAYER_UI_DESIGN.md:283, 402. |
| #5435 | yes (high) | SDL's locking is written down in the comment of 23 Dec; src/rt/gpu_sdl3vk/sdl3vk.c:1773-1880 takes its own ANativeWindow reference and never SDL's window; tests sdl3vk_selftest.inc:7152, 7179 with stand-in windows. The issue accepts a test instead of a device run. |
| #5500 | no (high) | Done-when 2: 'On a device: a start covered by the lock screen ... show[s] the game after returning' was never run (PR #5699 'NOT_RUN: the lock screen itself'; #6149 'NOT_RUN: any phone'). The lock screen is the case the issue was filed for (3 of 3 starts failed). The code and selftest are there (src/rt/gpu_sdl3vk/sdl3vk.c:2733-2790, sdl3vk_selftest.inc:6478-6492). The device half is only partly done: PR #5699 records 81 starts with Home on a Retroid and says 'NOT_RUN: the lock screen itself'; the joined branch has had no phone run at all. |
| #5507 | yes (high) | src/ui/backend/nk_ui_sdlr.c:637-655 marks a text as left out only for a negative result, and handles a width that cannot be measured; glyph failure :1027; tests/native/test_nk_ui_sdlr.c:2312, 2378, 2422. |
| #5511 | yes (high) | src/player/ui/scr_title.c:1078-1083 shows the note only while the button is enabled; test_player_screens.c:21540; the owner's approval of 24 Dec is in PR #5561's text. |
| #5513 | yes (high) | src/rt/gpu_sdl3vk/sdl3vk.c:5277-5295: only the in-window keyboard's claim may open Android's keyboard, a dialog keeps text input with the hint off; sdl3vk_selftest.inc:217; seen on a Retroid (PR #5698). |
| #5525 | yes (high) | Bar is fixed to ERROR_PROMPT_BACK "Back" (src/player/ui/scr_error.c:18, nk_ui_text.h:101); test_error_bar_says_back in tests/native/test_player_screens.c covers a library card and a game-page card (commit 6e2e79624) |
| #5527 | yes (med) | gui_claim_keyboard asks for all rows (src/rt/gui.c:1873-1886), so Android leaves the window where it is when it does not fit; the 1920x1080 half-height case is asserted at gui.c:9939-9960 against a model of Android's pan, not a device |
| #5532 | yes (med) | Not code: the issue says the line needs the owner's words. PR 5885 lists "This build is already installed." under 'Player text to approve', the joining reports mark it 'Approved NO' (7255ea181), and no later approval is recorded here (src/ui/nk_ui_text.h:548) player_state.c:12284-12287 shows the line only right after the pick (just_added, player_ui_nk.c:8645); tests/native/test_player_state.c:11408 |
| #5574 | yes (high) | android_title_state (src/core/nk_platform_posix.c:3788) takes a pid for the game only by process name, before running and before SIGKILL (3864-3869, 3909-3922); tools/test_android_build.py:2583 |
| #5575 | yes (high) | src/player/setup_staging.c:2692-2705 keeps the consumer's result and only logs STAGE_IMPORT_LEFTOVER; tests/native/test_player_state.c:50898 |
| #5583 | no (high) | The owner's comment of 24 Dec names `inspect` as having the same fault. `nk_cli inspect` of a second dump still reads the first dump's decrypted program and says only "kept 1 decrypted file(s) that were already there": cmd_inspect calls _disc_check without renew (tools/nk_cli.py:5977). Reproduced with two made-up images. SETUP.md:1231 describes it and test_library_build.py asserts it, but no comment decides it or splits it off Builds are done: player_state.c:26251 ff. and 29144; build-package tools/nk_cli.py:4112-4116; bringup 8119-8123; note file decrypt_tool.py:233-292; tests test_player_state.c:36848 and test_library_build.py:1078-1140 |
| #5589 | yes (high) | input_settings.c:679-690 gives the reason; player_state.c:8560-8597 drops a removed game's mapping first; tests test_player_state.c:50175 and 57760 |
| #5648 | yes (high) | 'Edit global mapping' scr_controller.c:466-475, main.c:5169, input_settings_show_other_mapping; tests test_input_settings.c:1781 and test_player_screens.c:9042 |
| #5661 | yes (high) | Pause ping: adhoc_pause_keep_alive src/rt/hle_network.c:1279, called at sched.c:7805; re-login before scan and connect 2247; stream_keep_open nk_adhoc_relay_client.c:1350; docs/ONLINE_FEATURES.md 'Pauses and lost connections'; tests hle_thread_selftest.c:22276 and test_nk_adhoc_relay_client.c:1880 |
| #5662 | yes (high) | nk_ui_text.h:567 and 1310, player_ui_nk.c:1941 and 8785; 'another program' only for address-in-use nk_adhoc_lan_host.c:1836-1848; tests test_nk_adhoc_lan_host.c:560, test_player_state.c:5223, test_player_ui.py:8634 |
| #5665 | yes (med) | Known limit, stated in the PR text: on Linux closing can still wait for a name lookup that hangs. No 'Done when' line covers it, and covers are left behind after 2 s (src/player/main.c:7191-7203) Cover requests are cancelled at close (main.c:7196); prereq_fetcher.py:279-340 asks every 0.1 s and before each try; closing ends a stuck fetch, test_package_builder.c:6092; test_cover_art.c:1838 |
| #5666 | yes (high) | WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY in the only WinHttpOpen, src/player/package_builder.c:1731-1737; docs/SETUP.md:2764-2768; no run behind a real proxy |
| #5668 | yes (high) | ge_sprite_turned (src/rt/ge_shared.h:351) in ge.c:6692 and ge_gpu.c:12953, with smart 2D and sharp text at 13017-13039; test ge_cpu_profile_validate_selftest.c:4979 |
| #5669 | yes (high) | MATERIALDIFFUSE no longer sets the ambient colour (src/rt/ge.c:10057); MATERIALUPDATE ignored without vertex colours (ge.c:5485-5489, shared with the shader's constants 7801); test ge_cpu_profile_validate_selftest.c:2032 |
| #5670 | yes (high) | ge_zbuf_rows counts only the rows inside VRAM (src/rt/ge.c:1398-1409), used on Vulkan too (ge_gpu.c:2444, 6100); the log says draws are dropped (1457); tests ge_cpu_profile_validate_selftest.c:1520, hle_thread_selftest.c:65732 |
| #5671 | yes (high) | Cone and exponent ge.c:5519-5529 and 5626-5630, exponent 0 through ge_light_pow, highlight kept apart ge.c:5478-5483 and psp.frag:551-554, shader psp_tnl.vert:299-326; tests ge_cpu_profile_validate_selftest.c:2211 and 2365. One LIGHTMODE 0 cell is 1 level off on Vulkan (ge_gpu_selftest.inc:23707) |
| #5672 | yes (high) | prim_resume and s_prim_tail, src/rt/ge.c:8402-8470 and 9306, unresolved cases logged (8437) |
| #5673 | yes (high) | q per vertex, divided at each pixel: ge.c:5846-5862, ge_tex_divide ge_shared.h:272-283, Vulkan tri_project ge_gpu.c:12650; tests ge_cpu_profile_validate_selftest.c:749 |
| #5674 | yes (high) | No 2048 cap: ge_line_clip_span in ge.c:5267-5272 and ge_gpu.c:13176-13193 |
| #5675 | yes (high) | ge_tex_fetch_size in tex_get (ge_gpu.c:9701-9704) and in tex_coord (ge.c:2915-2922); test ge_cpu_profile_validate_selftest.c:894 |
| #5676 | yes (high) | tex_source_rewritten compares the whole source once per GE run, with no byte bound (src/rt/gpu_sdl3vk/ge_gpu.c:6872-6900); without a kept copy it compares the full hash |
| #5687 | yes (high) | Halfway to the view matrix's third column, rough power, 4-bit exponent mantissa (ge.c:5502-5503, 5642-5657; psp_tnl.vert:167-172, 283-326); texture map mode 2 ge.c:5862-5880; tests ge_cpu_profile_validate_selftest.c:2071 and 2146 |
| #5690 | yes (high) | ge_advance_vertices after BOUNDINGBOX (src/rt/ge.c:6302-6311, 10737-10739); count 0, near/far and behind the camera ge.c:6275-6290; tests ge_cpu_profile_validate_selftest.c:6400 and 6565 |
| #5694 | yes (high) | _promote_package uses the retrying rename both ways and puts the old package back (tools/title_codegen_plan.py:1534-1571), wording package_cache.py:939-944; tests test_package_cache.py:2960-3008 |
| #5695 | yes (high) | ttf2pgf.py:2962-2975 puts the font last; an old font without its companions is made again (mk/housekeeping.mk:67-70); test tools/test_asset_index_c.py:349 |
| #5703 | yes (high) | _remove_stopped_build_folders covers all four rows (tools/nk_cli.py:2764-2838, called at 4300 under the build lock); game removal player_state.c:8287 and 8445-8460; tests test_iso_parity.py:4042-4160 |
| #5709 | yes (high) | ge_note_scanout_draw marks the shown buffer (src/rt/ge.c:1673-1677), asked by display_static_scanout_changed (hle_display.c); test hle_thread_selftest.c:67110 |
| #5710 | yes (high) | NK_LOCAL_BUILD_NOTICES for player and game builds (mk/pipeline.mk:529, mk/housekeeping.mk:237); package_notices.py:140-151 and unrecorded DLLs 1361; release still refuses; tests test_package_notices.py:567, 601, 651 |
| #5777 | yes (high) | Ends cut to sixteenths before either renderer (project_line_cvtx, src/rt/ge.c:6152-6167); ln-long-slope is in neither known-difference list (hle_thread_selftest.c:56331, ge_gpu_selftest.inc:23701-23709) |
| #5833 | yes (high) | 'Online play (Experimental)' for all hosts (nk_ui_text.h:1340), used by row, page and card; docs/ONLINE_FEATURES.md:478 and 488; tests test_player_screens.c:7338, 14877 and test_player_ui.py:10206 |
| #5839 | no (med) | No offer on Android: the start step returns at once without update_check_available (src/player/player_state.c:13298), and the PR text says "Android does not check yet". The issue's goal names no platform and no comment splits Android off. It should start working by itself once #5381 gives Android a web client, but neither #5102 nor #5839 says so All four 'Done when' boxes are met elsewhere: player_state.c:13280-13380; tests test_player_ui.py:21918-22011 (mouse, keys, controller, 150 %) and test_player_state.c:43536; docs ONLINE_FEATURES.md:125-150, SETUP.md:2486 |
| #5856 | yes (high) | pace_follow_screen (src/rt/sched.c:2169-2205, called 2991), sound audio_sdl3.c:577-600; ten-minute test at 59, 59.94, 60, 61 Hz sched_selftest.c:10320. No real screen measured |
| #5857 | yes (high) | Restart at the end of a present, one try a second, ten in all, then the old stop (src/rt/gui.c:5606-5703, gpu_sdl3vk/README.md:631); message nk_ui_text.h:2345; made-up losses sdl3vk_selftest.inc:5887 and the device-lost cell. No real driver restart tried |
| #5894 | yes (high) | finish_all relays and ends within 250 ms (src/core/nk_adhoc_lan_host.c:1884-1916), endings 238-250; tests test_nk_adhoc_lan_host.c:799, 3116, 3578. Safe to add as Closes |
| #5895 | yes (high) | data_wait_early, 300 ms then refused (nk_adhoc_lan_host.c:1181-1220); test test_nk_adhoc_lan_host.c:3175; how long a PSP tries is marked as unmeasured in the docs. Safe to add as Closes |
| #5896 | yes (high) | The refused player reads why and the way to New console ID (hle_network.c:1018-1024, nk_shared_helpers.h:385-391); test_same_address test_nk_adhoc_lan_host.c:1202, hle_thread_selftest.c:19332 |
| #5902 | yes (high) | The record goes with the last package (nk_title_manifest.c:6676-6690, player_state.c:8357-8367); an unreadable inbox shows no build (7206-7212, player_state.c:12272) |
| #5907 | yes (high) | display_show_waiting_dialog shows the standing picture again until the question is drawn (src/rt/hle_display.c:1434, gui.c:3927); tests hle_thread_selftest.c:25827 and 28426 |
| #5922 | yes (high) | A folder for each picked disc, named after its bytes (setup_staging.c:2084-2120); unused copies go after a copy ends and at every start (2431-2511, player_state.c:249); tests test_player_state.c:49191-49480. A homebrew file added by an older version stays in the shared folder on purpose |
| #5923 | yes (high) | All six boxes: content_import_pick_disc main.c:757, player_begin_disc_pick 1084, content_import_poll 805-878, android_file_show_failure 1669, player_state.c:25494-25502. Safe to add as Closes; the suggested try on a phone was not done |
| #5924 | no (med) | All seven ticked boxes are done, but the expectation "What can't work on Android isn't offered there" is not: Settings still offers Open data folder and Open logs there (src/player/ui/scr_settings.c:588-590, only Build tools is hidden at 599), and each can only end in the folder error card (main.c:12815-12823) main.c:4717, 4691; scr_settings.c:2319; overlay_host.c:556; player_state.c:12891-12922. Add as Closes only if the two buttons are hidden or get an issue of their own |
| #5938 | yes (high) | Only the visible part is shaded (src/rt/ge.c:6780-6805; clears 6568 and 1798) and both renderers share ge_sprite_span (ge_shared.h:425-448); tests ge_cpu_profile_validate_selftest.c:3240 and 3307 |
| #5954 | no (med) | The report is a real match on a handheld against a PC. Code and self-tests are there, but the three steps were never repeated, and the socket answer after a lost lobby is marked as this project's modelled error (src/rt/hle_network.c:2950-2956) Pause ping hle_network.c:1279 and sched.c:7805; adhoc_end_sockets_with_lobby hle_network.c:2957, called at 1697; test hle_thread_selftest.c:21438. Name it as Tracks until one repeat of the match |
| #5960 | yes (high) | JSON values are redacted before writing (tools/nk_core/report_bundle.py:368, 580, 1067, 1099); I ran the issue's three cases: folders below ~ readable, text after a path stays, settings stay valid JSON; shared vectors test_player_state.c:3564, test_report_bundle.py:176 and 600 |
| #5982 | yes (high) | A pick only opens the question (main.c:1725-1727, player_state.c:25467-25475); the file is taken only after Add (12156-12159); the same build is not asked about twice (12108-12132); folder copies still ask (12095-12105); test test_player_ui.py:22056. Safe to add as Closes; then close PR 5985 as contained |
