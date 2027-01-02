<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 the Nakagawa Recomp authors -->

# v0.1.0 release evidence

Status: DRAFT. v0.1.0 came out on 2026-12-24 with this form unfilled. It is a form to fill, not a report of tests
that passed, and it claims no result.

The form was written from `main` at `e1922648b40c`, read on 2026-12-10 (America/New_York). That is the source the
"what the source establishes" statements below were checked against, not the v0.1.0 commit (`0034d3ef5af5`). Recheck
each of them against the release commit before filling the form, and replace the release fields below with the exact
candidate that was tested. See the separate [v0.1.0 release notes](RELEASE_NOTES_v0.1.0.md).

`{{MEASURE_...}}` needs a result the maintainer must obtain from the artifact or a test. No result has been supplied.
`{{FILL_...}}` needs an identity, setting, source or link. If a check was not run, replace its measurement field with
**NOT_RUN — reason**. Use **BLOCKED — reason** if it could not be run. Keep a failed result as **FAIL**, with what
happened. A missing measurement is not a pass.

## What this release lets you do

Use your own copy of *Hot Shots Tennis: Get a Grip* to build a Windows program and play it. Ace is optional. Its
timing package targets one main update per guest VBLANK, where the stock game has one per two. The guest VBLANK clock
is 60000/1001 Hz, so the target is about 59.94 updates per second against about 29.97 for the stock game, and "60" is
the nominal label ([the rate](ENHANCEMENT_CONTRACT.md#91-purpose-and-invariants)). The target and the result are
different things. [Compatibility](COMPATIBILITY.md#ace-mode-what-was-measured) gives the one measurement it rests on, a
quiet-PC match of package 16.0.0-pre1 at a median 59.94 updates a second; this page must report the candidate actually
tested.

**Release result:** {{MEASURE_PLAIN_RESULT_WITH_HARDWARE_ROUTE_DURATION_AND_LIMITS}}

- Download the tested player: {{FILL_EXACT_ASSET_URL}}
- Set up Hot Shots Tennis and turn on Ace: {{FILL_FIRST_GAME_GUIDE_AT_RELEASE_COMMIT_URL}}
- Watch the uncut real-time clip: {{FILL_REALTIME_CLIP_URL}}
- Read the known problems: {{FILL_KNOWN_PROBLEMS_AT_RELEASE_COMMIT_URL}}

## The files tested

| Item | Record |
| --- | --- |
| Release and publication date | v0.1.0; {{FILL_PUBLICATION_DATE}} |
| Full source commit | {{FILL_FULL_RELEASE_COMMIT_AND_PERMALINK}} |
| Exact player ZIP filename and download | {{FILL_FILENAME_AND_ASSET_URL}} |
| SHA-256 of the downloaded ZIP | {{MEASURE_DOWNLOADED_ZIP_SHA256}} |
| File size in bytes | {{MEASURE_DOWNLOADED_ZIP_SIZE_BYTES}} |
| Build record tying this asset to its source | {{FILL_BUILD_RUN_OR_ATTESTATION_URL_AND_WHAT_IT_ESTABLISHES}} |
| Version and build identity shown by the tested player | {{MEASURE_PLAYER_REPORTED_IDENTITY}} |
| Game package identity used for this run | {{MEASURE_LOCAL_PACKAGE_IDENTITY_NO_GAME_FILES_OR_PRIVATE_PATHS}} |
| Active Ace timing package ID, version and digest | {{MEASURE_ACTIVE_TIMING_PACKAGE_ID_VERSION_DIGEST}} |
| Other changes to the tested program | {{FILL_NONE_OR_PUBLIC_PATCH_COMMIT_AND_DIFFERENCES}} |

If the test used an instrumented build instead of the downloadable ZIP, say so here. Keep its results separate from the
release artifact. A source commit alone does not identify the bytes a player downloaded.

## Supported disc

The [first-game guide](FIRST_GAME.md#1-what-you-need) uses the North American *Hot Shots Tennis: Get a Grip*, disc ID
**UCUS98701**. The [compatibility record](COMPATIBILITY.md#compatibility-depends-on-the-exact-disc) distinguishes
exact executable builds; a disc ID alone is not an exact revision.

| Item | Record |
| --- | --- |
| Game, region and disc ID tested | {{MEASURE_IMPORTED_TITLE_REGION_AND_DISC_ID}} |
| Disc revision and executable build recognized on import | {{MEASURE_DISC_REVISION_AND_EXECUTABLE_BUILD_ID}} |
| Matching public manifest/build record | {{FILL_RELEASE_PINNED_MANIFEST_LINK}} |
| Input format used | {{FILL_ISO_OR_OTHER_FORMAT_ACTUALLY_TESTED}} |
| User-supplied fonts or other optional inputs used | {{FILL_INPUTS_OR_NONE}} |
| Other regional releases or revisions checked | {{MEASURE_OTHER_REVISION_RESULTS_OR_NOT_RUN}} |

The player needs the user's own game. Do not attach the disc, executable, built game package, save or private path to
this page.

## Test computer and settings

| Item | Record |
| --- | --- |
| Test date, tester and role | {{FILL_DATE_TESTER_MAINTAINER_OR_OUTSIDE_TESTER}} |
| CPU; GPU; RAM | {{FILL_CPU_GPU_RAM}} |
| Windows version and build; graphics driver | {{FILL_OS_BUILD_DRIVER_VERSION}} |
| Storage used for the ISO, player and build | {{FILL_STORAGE_TYPES_AND_FREE_SPACE}} |
| Display resolution and configured refresh rate | {{FILL_DISPLAY_RESOLUTION_REFRESH}} |
| Window/fullscreen; render and output resolution | {{FILL_WINDOW_MODE_RENDER_AND_OUTPUT_RESOLUTION}} |
| VSync, VRR, present mode and driver overrides | {{FILL_ACTUAL_SETTINGS_OR_UNKNOWN}} |
| Power mode; plugged in or battery; other running work | {{FILL_POWER_AND_BACKGROUND_WORK}} |
| Controller and connection | {{FILL_CONTROLLER_AND_CONNECTION}} |
| Ace parts enabled | {{FILL_EACH_ENABLED_PART_AND_VALUE}} |
| Smooth motion and other frame generation | {{FILL_ON_OFF_FOR_EACH_LAYER}} |
| Recording, HUD and profiling tools | {{FILL_TOOL_VERSIONS_AND_ENABLED_OPTIONS}} |

At `main` the player turns Smooth motion off for a launch with the 60 FPS game logic, because this build interpolates
only a 30 Hz source (`player_play_apply_logic_60` in `src/player/player_state.c`; the
[contract](ENHANCEMENT_CONTRACT.md#105-per-title-choice-and-precedence) records it as a limit of the build). Record the setting the tested
player actually used.

## First run from the release ZIP

Use the ZIP and checksum above. Name any installed tools or reused files. A fresh profile on a development PC is not
the same check as a PC without development tools.

| Check | Result the maintainer must supply |
| --- | --- |
| Starting state and any reused compiler, cache, profile or game package | {{MEASURE_FIRST_RUN_STARTING_STATE}} |
| Download and extraction through first playable HST screen | {{MEASURE_FIRST_RUN_PASS_FAIL_AND_STOP_POINT}} |
| Import time | {{MEASURE_IMPORT_ELAPSED_REAL_TIME_WITH_START_END_DEFINITION}} |
| First package build time | {{MEASURE_BUILD_ELAPSED_REAL_TIME_WITH_START_END_DEFINITION}} |
| Total time from opening the extracted player to playing | {{MEASURE_SETUP_ELAPSED_REAL_TIME_WITH_START_END_DEFINITION}} |
| Written steps that were missing or needed help | {{MEASURE_GUIDE_DEVIATIONS_OR_NONE}} |
| Ace activation from the guide, and confirmation that it was active | {{MEASURE_ACE_ACTIVATION_RESULT}} |
| Save, exit, relaunch and load | {{MEASURE_SAVE_RELAUNCH_LOAD_RESULT}} |
| Update from the previous release, including backup and rollback | {{MEASURE_UPDATE_RESULT_OR_NOT_RUN}} |

These timings describe this computer and starting state. They are not a build-time promise for every PC.

## Measured gameplay

### Route and interval

| Item | Record |
| --- | --- |
| Run ID; date; mode | {{FILL_RUN_ID_DATE_AUTHENTIC_OR_ACE}} |
| Route, court, players and game settings | {{FILL_EXACT_ROUTE_AND_SETTINGS}} |
| Actions and phases covered | {{FILL_SERVE_RALLY_TRANSITION_MENU_OR_OTHER_PHASES}} |
| Measurement start and end, also visible in the clip | {{MEASURE_COMMON_WINDOW_START_AND_END}} |
| Pauses, loading or other intervals excluded | {{MEASURE_EXCLUSIONS_WITH_TIMESTAMPS_OR_NONE}} |
| Number of attempts and why this run was shown | {{MEASURE_ATTEMPT_COUNT_AND_SELECTION}} |
| Longer match and Story Mode checks outside the clip | {{MEASURE_LONGER_ROUTE_RESULTS_AND_DURATIONS_OR_NOT_RUN}} |

Use one common host-time interval for the counts below. Keep loading and transitions in the footage; if they are
excluded from a gameplay statistic, name the excluded intervals. Do not hide a slow phase in an average for the whole
run.

### Four separate quantities

Let `T` be the elapsed real seconds between the recorded start and end. A rate is `(end count - start count) / T`.
Record counter resets or wraparound; do not silently subtract across a reset.

| Quantity | What is counted | Result the maintainer must supply |
| --- | --- | --- |
| Elapsed real time | A monotonic host clock, independent of the guest update/VBlank count | {{MEASURE_CLOCK_SOURCE_START_END_AND_T_SECONDS}} |
| Simulation updates | Starts at the declared HST update boundary; name the boundary and what one increment means | {{MEASURE_BOUNDARY_SOURCE_START_COUNT_END_COUNT_AND_UPDATES_PER_REAL_SECOND}} |
| Distinct game-rendered images | Changing game pictures under a stated content-check method, excluding the added HUD, clocks and cursor | {{MEASURE_DISTINCTNESS_METHOD_SCOPE_COUNT_RATE_AND_LIMITS_OR_NOT_RUN}} |
| Presentation cadence | Name the layer: application presents, OS-tracked display events, or physical display observation | {{MEASURE_PRESENTATION_METHOD_COUNT_INTERVALS_AND_LIMITS_OR_NOT_RUN}} |

**What the source establishes about the counters, at `main`.**

- The update counter `nk_enhancement_updates` counts updates that have begun. The package declares an
  `update_boundary` (for Hot Shots Tennis, the first instruction of `hst_frame_body`, in
  [the package](../assets/enhancements/ucus98701-60hz.json)); generated code increments the counter before that
  instruction's stock statement runs, only while the 60 FPS toggle is on
  ([the generator](../tools/codegen.py), `normal_line`; [the contract](ENHANCEMENT_CONTRACT.md#95-update-boundary-gating-counts-logic-updates)).
  One increment is the start of one main update. It is not a count of completed updates, and it does not say that
  every subsystem ran once per update: a gated statement runs only on even counts, and other steps are rescaled.
- The F3 **Game FPS** line counts a "new frame": a present whose guest framebuffer differs from the previous present's,
  or whose VRAM buffer was drawn to since the last present. It is a buffer-change estimate from dirty-block tracking,
  not a test of whether the pixels differ and not a simulation counter
  ([the counter](../src/rt/perf.c), `sr_perf_present_frame`; [the overlay](../src/rt/gpu_sdl3vk/sdl3vk.c);
  [how to read it](DEBUGGING.md#sr_perf-subsystem-attribution)).
- The F3 **Presents** line (presents per second) counts presentation calls that returned success, so a title that hands
  one finished frame to the window twice counts both. Skipped and busy presents are counted separately. With
  performance counters on, the HUD normally reports rates over intervals of at least one second. Before the first
  interval closes, it can estimate both rates after more than a tenth of a second has elapsed.
- The red `ENHANCEMENT_LOGIC_SLOWED` / `60 FPS logic: <n>/s - SLOWED` notice is not a wall-clock rate meter. It takes
  the change of the update counter over each window of at least 60 guest VBLANKs, about one second at the normal guest
  clock, and labels that count per second. [The notice](../src/rt/hle_route.c) appears after three consecutive
  windows with 1 to 56 update starts each. A window with zero starts or at least 57 clears the notice and resets
  the count of slow windows (`hle_enhancement_speed_vblank`). A stalled host or fast-forward can change how many
  real seconds a window covers. Use a host clock to measure the rate.

If Game FPS and Presents are the available measurements, label them as such and leave the distinct-image or
display-cadence result **NOT_RUN**.

Recheck those definitions against the release commit. A video's nominal FPS, an OS display event and a physical screen
refresh are separate observations. A game can update without visibly changing a static picture; an overlay can change
while the game picture repeats.

### Timing details and capture effect

| Check | Result the maintainer must supply |
| --- | --- |
| Accepted application presents, skipped/failed operations and common elapsed time | {{MEASURE_PRESENT_COUNTS_AND_WINDOW}} |
| Time between presents: median, p95, p99 and maximum, with the sampling layer | {{MEASURE_PRESENT_INTERVAL_DISTRIBUTION_OR_NOT_RUN}} |
| OS-tracked display intervals or physical display cadence | {{MEASURE_DISPLAY_METHOD_AND_RESULT_OR_NOT_RUN}} |
| Existing new-frame heuristic, if used as an additional diagnostic | {{MEASURE_HEURISTIC_RESULT_LABELLED_AS_HEURISTIC_OR_NOT_RUN}} |
| Capture frames missed through rendering lag or encoding skips | {{MEASURE_CAPTURE_HEALTH_COUNTS}} |
| Recording/HUD overhead compared with a comparable unrecorded run | {{MEASURE_OVERHEAD_COMPARISON_OR_NOT_RUN}} |
| Audio dropouts, delay or drift on this route | {{MEASURE_AUDIO_OBSERVATIONS_AND_METHOD}} |

If distinctness was checked only in sampled video, say **observed changes in the captured sample**. Do not turn that
count into a complete count of source-rendered frames or monitor refreshes. Give the sample window, region and method;
account for compression noise and repeated captures.

## Game speed

A high update count does not establish correct tennis timing. Record a named comparison, or say it was not run.

| Check | Result the maintainer must supply |
| --- | --- |
| Reference: Nakagawa Authentic, a named emulator/build, or physical PSP | {{FILL_REFERENCE_IDENTITY_AND_CONFIGURATION}} |
| Matched event and start/end definitions | {{FILL_EVENT_CONTROLS_AND_TIMING_METHOD}} |
| Reference event duration in real time | {{MEASURE_REFERENCE_EVENT_DURATION_AND_TRIALS}} |
| Ace event duration in real time | {{MEASURE_ACE_EVENT_DURATION_AND_TRIALS}} |
| Difference, variability and measurement resolution | {{MEASURE_EVENT_COMPARISON_AND_UNCERTAINTY}} |
| Other timing checks, and what they do not cover | {{MEASURE_ADDITIONAL_TIMING_RESULTS_OR_NOT_RUN}} |

The [existing comparison contract](ENHANCEMENT_CONTRACT.md#97-side-by-side-timing-check) separates nominal game-time
event comparisons from wall-time throughput. Keep those results separate here too. A comparison against software is
not a measurement of PSP hardware.

## What still breaks

| Problem or untested case | Where it was checked | Effect on a player and workaround | Public issue or evidence |
| --- | --- | --- | --- |
| {{FILL_HIGHEST_IMPACT_PROBLEM}} | {{MEASURE_REPRODUCTION_ON_THIS_ARTIFACT_OR_NOT_RECHECKED}} | {{FILL_EFFECT_AND_WORKAROUND_OR_NONE}} | {{FILL_ISSUE_URL}} |
| {{FILL_NEXT_PROBLEM}} | {{MEASURE_REPRODUCTION_ON_THIS_ARTIFACT_OR_NOT_RECHECKED}} | {{FILL_EFFECT_AND_WORKAROUND_OR_NONE}} | {{FILL_ISSUE_URL}} |
| {{FILL_UNTESTED_SCOPE}} | NOT_RUN — {{FILL_REASON}} | {{FILL_WHAT_IS_NOT_CLAIMED}} | {{FILL_TRACKING_LINK_OR_NONE}} |

Keep an older report's date and build if it has not been rerun. Do not silently call an old result a v0.1.0 result, and
do not mark an old problem fixed merely because it did not appear in this clip.

## Demo and setup

| Item | Record |
| --- | --- |
| Curated uncut real-time clip | {{FILL_PUBLIC_VIDEO_LINK}} |
| Clip duration and playback speed | {{MEASURE_REAL_CAPTURE_DURATION_AND_PLAYBACK_RATE}} |
| Capture application, version, encoder and settings | {{FILL_CAPTURE_CONFIGURATION}} |
| Exact recording frame rate; output resolution | {{FILL_RECORDING_RATIONAL_RATE_AND_RESOLUTION}} |
| First and last video timestamps of the measured interval | {{MEASURE_VIDEO_WINDOW}} |
| Public clip SHA-256, if offering a downloadable file | {{MEASURE_PUBLIC_CLIP_SHA256_OR_NOT_OFFERED}} |
| Separate comparison clip, if any | {{FILL_COMPARISON_LINK_OR_NONE}} |
| First-game guide pinned to this release, including Ace activation | {{FILL_RELEASE_PINNED_FIRST_GAME_LINK}} |
| Release notes and compatibility record | {{FILL_RELEASE_PINNED_NOTES_AND_COMPATIBILITY_LINKS}} |

The built-in recorder ([`src/rt/videorec.h`](../src/rt/videorec.h)) runs only on the deterministic clock and follows
guest time: it writes one video frame per serviced VBLANK, and the run may be slower in real time. A recording from
it is not evidence of real-time throughput. Identify any such footage as guest-time footage and keep it separate from
the real-time clip.

Use a curated clip of about a minute under the
[presentation-media rule](../AGENTS.md#5-private-and-public-boundaries). Keep raw traces and captures private; publish
a checked summary and the permitted presentation media. The game belongs to its publisher. The repository contains no
game data, and a player needs their own copy.

## Scope of this record

**What the results establish:** {{MEASURE_NARROW_RESULT_FOR_THIS_ARTIFACT_HARDWARE_AND_ROUTE}}

**What remains unverified:** {{FILL_UNMEASURED_RATES_TIMING_CASES_PLATFORMS_AND_COMPARISONS}}

The source statements above were read on 2026-12-10. Final artifact inspection and measurements:
**NOT_RUN — the maintainer must supply them.**
