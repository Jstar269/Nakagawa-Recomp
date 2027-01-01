# Title testing: the public qualification route

Status: CURRENT. This page documents the public, source-owned route that qualifies
a title candidate: validate its manifest and input profile, then launch it through
the native player and record the result. It covers public synthetic and homebrew
titles only. Retail titles, including the checked-in HST manifest, are not qualified
here. By default `validate` checks the retail manifest's structure and reports
`SKIP` for qualification. Passing it explicitly with `--manifest` fails validation.

How far each game gets is in [`COMPATIBILITY.md`](COMPATIBILITY.md).
`nk_cli.py` filters `issue_numbers` through a fixed list in `_update_issues`. An empty list means no match there.

## What the route proves

On Linux the player keeps the game's frame markers in a separate run log. `smoke` checks only
the player's console output. The display fixture can present frames and exit 0 while the report
says `DISPLAY_PROGRESS_UNVERIFIED`. The table lists the evidence required for a pass.

| Claim | Evidence the route produces | Where it stops |
| --- | --- | --- |
| The manifest is a valid public title | `tools/title_manifest.py` (the normative validator) accepts it; its kind is `synthetic` or `homebrew`; a completed smoke marks `inspect=PASS` | Schema and validator agree on the root contract (checked on every `validate`) |
| The input profile lists the standard controls | Every PSP control and navigation action appears exactly once, even if unbound; host names come from the runtime's own tables | Structural and vocabulary checks; the runtime parser remains the acceptance authority at load time |
| The title's staged executable is available | `smoke` inspects `build/<title id>/<title id>.exe` on Windows and `build/<title id>/<title id>` elsewhere; a missing file is reported as `ENTRY_NOT_COMPILED` | The Python smoke does not infer that an existing file was compiled by this invocation |
| The native player launches the sample in an isolated profile | The reported runtime path ends in the expected title folder and executable name, the display name matches the manifest, and the user data root and `LOCALAPPDATA` are sandboxed | Only the bundled sample entry the player exposes for the title (see below) |
| A first presented frame carries visible pixels | `BOOT_EVENT phase=first_frame` reports nonzero pixels, and ordered `frame_present` and `HOST_PRESENT_SUBMITTED` markers agree | The offscreen presenter. An on-screen window is not captured by this route |
| The run ends cleanly | The player exits with code 0 | Window-close `QUIT` is not exercised; see "Not proven" |

The route does not prove title correctness, retail compatibility, PSP hardware
behaviour, audio, or input responsiveness. Those are separate evidence classes;
see [`COMPATIBILITY.md`](COMPATIBILITY.md) and [`HARDWARE_ORACLE.md`](HARDWARE_ORACLE.md).

## Commands

Validate every checked-in public manifest and input profile. Nothing is built or launched:

```powershell
mingw32-make title-qualification
```

Build the source-owned display fixture and the native player, then launch the fixture
through the player and write its report:

```powershell
mingw32-make title-qualification-smoke
```

The same tool is available directly:

```powershell
python tools/title_qualification.py validate [--manifest PATH] [--input-profile PATH] [--report PATH] [--require-build]
python tools/title_qualification.py smoke --manifest assets/titles/display-smoke.json [--input-profile PATH] [--timeout SECONDS]
```

The Make target forces a fresh fixture and player build before launch. The report records
`build_evidence`: source revision, command identity, executable SHA-256, compiler
identity (the package cache compiler identity), and compile result. The verifier
`validate --report PATH` requires that evidence and checks the current staged artifact
against its digest. A direct `smoke` run does not build and its report is therefore
not accepted as build qualification evidence. The source revision identifies HEAD, so
the Make target (and `title_qualification.py build-smoke`, which it runs) refuses a
working tree with uncommitted changes to tracked files: it prints
`TITLE_QUALIFICATION status=REFUSED reason=BUILD_SOURCE_DIRTY: ...`, exits 2, and builds
and launches nothing. Commit or set aside the changes first; untracked files do not
count.

Exit status 2 means different things per command. For `validate` it means at least
one candidate failed validation, and every problem of a failing candidate is printed:
the first on its `FAIL` line, the rest indented below it. For `smoke` it means the
candidate was refused before any launch, and no report is written. `validate` exits 0
when every candidate passes. `smoke` exits 0 for a launch that passes, and 1 for a
launch that runs and fails or whose staged build is missing; in both cases the report
names the stage. `--help` states the same codes.

## Refusals

A refusal stops before any launch and writes no report:

- a manifest whose kind is `retail`, or that declares a `disc_image`;
- a title with no public launch surface (the player does not bundle a sample entry for it);
- a native player that is not built.

A candidate whose staged build is missing is not a refusal. It writes a schema-valid
report with `failure_class=ENTRY_NOT_COMPILED`. The `inspect` stage fails because the
staged artifact is absent; `compile` and `launch` remain `NOT_RUN` because the smoke
does not attempt either operation.

## The input profile

`assets/input_profiles/standard-gamepad.json` is the public default mapping. It is
the runtime's own built-in gamepad default written out in the schema-2 profile format,
and the route stages it into the sandbox config folder for the run. The player now
saves `<config>/input_profile.json` at schema 6, 7 when it turns the touch pad off, or 8 when it uses the second stick. Schema 3 added `keyboard_bindings`
([#1299](https://github.com/Jstar269/nakagawa-recomp/issues/1299)), and schema 4 adds
the analog stick's four directions to that list (`stick_up`, `stick_down`,
`stick_left`, `stick_right`, with the same `primary` and `secondary` keys). A schema 2
file such as this one loads with the default keyboard keys, stick included.
Schema 5 adds an optional `aim` member to each mapping (mouse movement as the analog stick,
[#1791](https://github.com/Jstar269/nakagawa-recomp/issues/1791)); a file without it loads with aiming off. The host scales the movement by the time between polls, so the same hand speed
gives the same stick at any frame rate; there is no mouse dead zone (one count at 100% is about 7 of 127 stick units);
and aiming is off under `SR_PADSCRIPT`, where a script drives the pad. In the player, Settings > Controls > Keyboard > Mouse aim sets the member.
Schema 6 lets `keyboard_bindings` name the mouse buttons (`mouse:left`, `mouse:middle`,
`mouse:right`, `mouse:x1` and `mouse:x2`) like keys, for buttons and stick directions alike; no
default binds one, and a schema 1 to 5 file cannot name one.
Schema 7 adds `touch_pad` to a mapping. The player writes `false` when the touch pad is off.
Schema 8 adds an optional `second_stick` member to each mapping: a PSP button's name or `none` for `up`, `down`, `left`
and `right` of the controller stick that does not drive the nub, `deadzone` and `threshold` (the dead zone
below the threshold, which is read as 22937, 70%, at most), and `second_stick` in `aim`, with which mouse movement presses those buttons instead of moving the
nub. A direction presses past the threshold and lets go within the dead zone. Under `SR_PADSCRIPT` it presses nothing.

Rules the validator enforces, in addition to the runtime parser's:

- `schema_version` is 2, and the file carries only the global mapping. A `per_title`
  entry is refused, so no disc identity lives in a public profile.
- `psp_bindings` names each of the 14 PSP controls exactly once. An unbound control is
  written as `"none"`, never omitted.
- `navigation_bindings` names each of the nine navigation actions exactly once.
- A host input drives at most one PSP control and at most one navigation action.
- Calibration requires both axes and `trigger_threshold`. The axes must use different
  host axes. Each pair of deadzones totals less than 32767. `trigger_rest` and
  `trigger_extreme` are optional.

The vocabulary (control names, host buttons, host axes, navigation actions) is taken
from `src/core/nk_input_profile.c`. `tools/test_title_qualification.py` parses those
tables and fails if the validator drifts from them.

## The qualification report

`smoke` writes `build/<title id>/title-qualification/bringup-report.json`. The file is
a bring-up report: it validates against `assets/bringup_report.schema.json` and uses
the same stage names, failure classes, issue numbers and presentation evidence that
`tools/nk_cli.py bringup` writes. `tools/library_sweep.py` therefore reads a public run
with its own vocabulary.

Stage mapping, from the bring-up report to the library sweep's furthest-stage names:

| Report state | Sweep stage |
| --- | --- |
| `inspect` FAIL (`ENTRY_NOT_COMPILED`) | `identify` |
| `launch` FAIL or TIMED_OUT, with `presentation.frame_submissions` 0 | `launch` |
| `presentation.frame_submissions` above 0, whatever the `launch` status | `first presented frame` |

The sweep stage is the furthest stage a run reached, not a verdict. A launch that
presented frames and then failed or timed out sweeps as `first presented frame`, and
its `failure_class` names what stopped it.

The report keeps these signals distinct:

- `inspect` records whether the public manifest, input profile, declarations, and
  staged-artifact check passed. The normative manifest and profile checks also have
  the standalone `title-qualification` command.
- `compile` is `PASS` only when the build-and-smoke command successfully rebuilt the
  fixture. Direct `smoke` leaves it `NOT_RUN`. `prepare_import`, `analyze`, `codegen`,
  and `build_package` remain `NOT_RUN`; the build does not claim package publication.
- `launch` records the native player run. The saved `player-output.log` identifies
  the spawned runtime and the report's failure class names launch problems.
- `presentation.status`, `presentation.frame_submissions`, and `presentation.backend`
  record presentation progress separately from `exit_classification` and
  `process_exit_code`, which record how the player process ended.

Failure classes used by this route, all from the bring-up `failure_class` enum
([`FAILURE_CODES.md`](FAILURE_CODES.md) lists every code):

| Failure class | Meaning |
| --- | --- |
| `ENTRY_NOT_COMPILED` | The staged build is absent (`inspect` fails), or the launched runtime reports no recompiled function at its entry (`launch` fails) |
| `LAUNCH_FAILED` | The player exited nonzero without a more specific failure, or the player launched something other than the staged title |
| `LAUNCH_TIMEOUT` | The run exceeded `--timeout`; the tool tried to stop the player and its runtime |
| `NATIVE_RUNTIME_CRASH` | The runtime printed a crash report |
| `HEADLESS_UNAVAILABLE` | The runtime reported no video device |
| `DISPLAY_PROGRESS_UNVERIFIED` | The player's output lacks the offscreen window marker or a first frame with visible pixels |
| `NO_FRAME_SUBMISSIONS` | Presentation evidence is missing or out of order |

After a launch, the raw player output is kept beside the report as `player-output.log`.

A record that quotes a run (a row of [`COMPATIBILITY.md`](COMPATIBILITY.md#status-words), an issue comment, a
pull request) cites the report's `build_evidence.source_revision`: the commit the run was built from (the build-and-smoke command refuses
a tree with uncommitted changes to tracked files). That commit is on `main`, or it is the head of the
pull request the record names; a local commit that is on neither is not cited.

## Movie audio: the check for the next movie title run

Movies are not on this route, and a retail movie runs only on a private route. The next run of a title through a
movie records these, from `SR_MPEGAV=1` (also turned on by `SR_MPEGLOG=1`; the fields are described in
[`DEBUGGING.md`](DEBUGGING.md)), as counters only; no capture or log leaves the private workspace:

- from `PSMF_AV_PRESENT_FINAL:`, `adel`, `amatch`, `asuper` and `aevict`: audio blocks delivered, played, overwritten
  by the title before they played, and pushed out of the measurement ring. A nonzero `asuper` is reported with the
  movie's name;
- `alead_mean_us` and `alead_max_us`, the host output queue's lead, and `av_submit_mean_us`: an `av_us` that is
  all lead comes from the output stage, not the title's timing;
- `drift_us`, and whether `av_us` stays flat across the `PSMF_AV_PRESENT:` windows;
- whether the movie's sound was heard all the way through, as the person running it reports it.

The audio counters cover both decode paths. A block is delivered when `scePsmfPlayerGetAudioData` returns it or
`sceMpegAtracDecode` decodes it into the guest's buffer, and it plays at the first `sceAudioOutput*` submit that
covers it: at the address it was written to, or, for an `sceMpegAtracDecode` block the title copies into its own
output buffer first, by its bytes (counted in `acontent`).

## Isolation

Every launch runs in a temporary sandbox inside the title's build directory:

- `LOCALAPPDATA` and `APPDATA` point into the sandbox, so `%LOCALAPPDATA%\Nakagawa`
  and `%APPDATA%` are never read or written;
- `HOME` and the `XDG_CONFIG_HOME`, `XDG_DATA_HOME`, `XDG_CACHE_HOME` and `XDG_STATE_HOME`
  bases point into the sandbox as well, so a POSIX player never reads or writes `~/.config`,
  `~/.local/share`, `~/.cache` or `~/.local/state`;
- `--user-data-root` points at the sandbox's `user-data` folder, so the library and caches
  stay there;
- the public input profile (`--input-profile`, default
  `assets/input_profiles/standard-gamepad.json`) is copied to
  `config/input_profile.json` under that `--user-data-root` folder, where the player reads
  it, so a person's own input profile is never used;
- the route sets `SDL_VIDEODRIVER` and `SDL_AUDIODRIVER` to `dummy` and `SR_VIDEO` to `offscreen`;
- every variable whose name starts with `SR_FLIGHT`, `SR_DATAROOT`, `NK_INPUT_PROFILE` or
  `SR_INPUT_PROFILE` is removed from the child's environment, so neither a flight
  recorder nor a person's input-profile override reaches the run.

An inherited `SR_MEMSTICK` still overrides the save folder, and `SR_PADSCRIPT` can supply input.
Unset both before running the route. Unset `SDL_VIDEO_DRIVER` and `SDL_AUDIO_DRIVER` too.
SDL3 checks those names before the ones the route sets.

The tool tries to delete the sandbox at exit and ignores cleanup errors.

## Launch surfaces

The native player launches a sample entry only from its bundled demo list, and the
route names that entry by index. `tools/title_qualification.py` lists the titles it can
launch in `PUBLIC_LAUNCH_SURFACES`. Today that is `display-smoke-v1` at index 1.
The route also checks that the display name the player advertises for that index
matches the manifest's `display_name`, and that the spawned path ends in `<id>/<id>`
(with `.exe` allowed). A mismatch is a `LAUNCH_FAILED`.

Adding a title means adding a launchable public entry to the player first, then one
line to the table, then a test that runs it.

## Not proven

These items remain open. Each needs the named input or change before the route can
claim it.

- **On-screen checkpoint.** The first frame is captured by the offscreen presenter. A
  window checkpoint needs an interactive display session and a separate
  [windowed launch](#local-presented-frame-acceptance). `smoke` always sets `SR_VIDEO=offscreen`.
- **Window-close `QUIT`.** The tool waits for the player to exit. It does not close a window.
- **Input responsiveness.** The tool validates the profile and sends no input of its own.
  It does not report the `input-responsive` stage.
- **Generic intake.** Only the display fixture has a launch surface. Other public
  titles need a bundled entry or a generic launch path.
- **Hardware.** Nothing here runs on a PSP. Hardware claims need the oracle route
  in [`HARDWARE_ORACLE.md`](HARDWARE_ORACLE.md).

## Picture gate

`tools/picture_gate.py` compares one headless frame with a reference picture
([#1845](https://github.com/Jstar269/nakagawa-recomp/issues/1845)). It is a regression
tripwire for a menu's text or colours, not a correctness claim. The frame comes from the
runtime's offscreen capture (`SR_VIDEO=offscreen`). It takes the first frame with `SR_FIRST_FRAME_DUMP`
or the earliest frame published in `SR_FBSNAP_WINDOWS`.

```powershell
mingw32-make --no-print-directory display-smoke-picture-gate   # public proof, no game needed
python tools/picture_gate.py check <private route.json>        # one title route
python tools/picture_gate.py accept <frame.ppm> <reference.ppm> # store a new reference
```

A route file is private JSON next to the title's other private inputs: `command`, `reference`,
optional `vblank` (omit for the first frame), `window` (8 vblanks by default), `pad`, `env`, `mkdirs`,
`threshold`, `max_percent` and `timeout`. Keep references in the title's private folder. In this checkout
`accept` refuses paths outside the ignored `build/` tree. Verdicts are `PASS`, `FAIL` (too many pixels over the
threshold, a size mismatch, or runs that differ under `--runs N`), `SKIP no-reference` and
`NOT_RUN <reason>`. SKIP and NOT_RUN are never a pass; `--strict` exits 3 on them. A runtime that
starts and then exits nonzero or times out is a `FAIL` (exit 1); `NOT_RUN` is for a run that could
not start or published no frame. `check --accept` captures at least twice and stores the frame
only when the runs agree. `display-smoke --work-dir` clears only a folder it made.

The gate sets `SR_DETERMINISTIC_CLOCK=1` and `SR_FPS_CAP=0` for every run
([#2037](https://github.com/Jstar269/nakagawa-recomp/issues/2037)), whatever the route's `env` or
the shell says. The deterministic clock makes guest time a function of the guest's work instead of
the host's speed, and `SR_FPS_CAP=0` publishes every present of the window. The route can override
an inherited `SR_DETERMINISTIC_SLICE_US` (1 to 100000, default 100). `check --accept` records the
slice and the presentation and movie upscalers (both off by default) in the reference's `.json`
sidecar. Standalone `accept` records the default slice. A failed comparison with a different recorded
slice says `slice-differs`. If the sidecar lacks `slice_us`, re-accept with `check --accept`.
Outside the gate, a pad script or
a capture window does not turn the clock on; those runs keep their paced timing.

## PPSSPP reference capture

`tools/ppsspp_ref.py` takes references from a second implementation instead of from Nakagawa's
own earlier runs ([#1882](https://github.com/Jstar269/nakagawa-recomp/issues/1882)), so it can catch
a frame that was wrong from the start. It drives a local PPSSPP through PPSSPP's WebSocket debugger,
replays a pad script frame-exact in emulated time, and stores one PNG per scene. It then grades
Nakagawa's headless captures of the same frames against those PNGs. PPSSPP is not a hardware
oracle: a `PASS` means the frame agrees with PPSSPP, not that it matches the PSP. PPSSPP is never
bundled; the tool reads its path from `$PPSSPP_EXE` or `--ppsspp`.

```powershell
python -m unittest tools.test_ppsspp_ref                                     # public proof, no PPSSPP or game needed
python tools/ppsspp_ref.py plan <private scenes.json>                        # the timeline, launches nothing
python tools/ppsspp_ref.py capture <private scenes.json> --allow-ppsspp-registration
python tools/ppsspp_ref.py compare <private scenes.json>
```

A scene file is private JSON next to the title's other private inputs. For capture, set `disc` and
optionally a `pad` script. `out` defaults to `ppsspp-ref` beside the file. Each entry in `scenes` needs
`name` and `frame`. For comparison, give its `nakagawa` capture. `threshold` and `max_percent` default
to zero. Optional keys include `rtc` (Unix seconds, default 2012-01-01 UTC), `timeout` and `ini` overrides.
Keep references and diff images private. Both output folders follow the [picture gate](#picture-gate)
rule for paths in this checkout.

- **Timing.** The driver resets the game with the CPU stopped at boot, then runs from one event to
  the next with `cpu.runUntilTime`. Frame `n` is the display period that starts at vblank `n` (1001/60
  ms each, counted from boot). A capture is taken half a period after vblank `n`. A press for frame
  `n` is set half a period before vblank `n`, so the controller sample at vblank `n` is the first to
  see it. On a PPSSPP development build, the reported time sometimes fell about a microsecond
  short of the deadline. That drift is unmeasured on 2.0. The driver accepts a stop up to 1000 µs
  early or up to the next vblank's margin late. A stop outside that window is a `FAIL`, and each
  run prints how far its stops strayed.
- **Input.** Only the legacy `<frame> <mask> <width> [<lx> <ly>]` table is accepted, with the same
  rules for overlapping rows as the runtime. PPSSPP 2.0's debugger can read guest memory, but the
  driver cannot evaluate route conditions and refuses route programs. Nakagawa's scripted input
  waits for the guest to read each press
  ([Scripted input is delivered in guest time](DEBUGGING.md#scripted-input-is-delivered-in-guest-time)),
  while the driver sends presses by time alone. A difference in the resulting frames beyond the
  scene's tolerance is a `FAIL`.
- **Determinism.** `capture` runs PPSSPP twice by default (`--runs N`) and stores a scene only when
  every run produced the same pixels. The settings it pins (software renderer, no frame skipping, no
  update check, no cheats, no state loading) and the PPSSPP version go into each reference's
  `.json` sidecar.
- **Verdicts.** `compare` prints one line per scene: `PASS`, `FAIL` (over the tolerance, a size
  mismatch, an unreadable reference, or a stale reference whose sidecar names another frame, RTC,
  settings or picture), `NO_REFERENCE` or `NOT_RUN <reason>`. It then prints a
  summary. Any `FAIL` exits 1, and `NO_REFERENCE` or `NOT_RUN` exits 3: neither is a pass. Every scene
  that differs gets `<scene>.diff.png` in `<out>/diff`: the capture dimmed to a third, with every
  pixel over the threshold in magenta.
- **What PPSSPP must have.** For `capture`, use PPSSPP 2.0 or later. The driver checks the debugger
  for a process id (`pid`) in `version`, emulated time (`us`) in `cpu.status` and the `cpu.runUntilTime`
  request. PPSSPP `v2.0` has all three. `v1.20.4` has none.
  The [2.0 check](https://github.com/Jstar269/nakagawa-recomp/issues/4161) used no game.
  A full 2.0 capture remains `NOT_RUN`. A missing feature gives `NOT_RUN ppsspp-too-old` and saves no
  new reference. A missing PPSSPP or disc gives `NOT_RUN no-ppsspp` or `NOT_RUN no-disc`.
- **Network.** The driver itself (not PPSSPP) connects only to `127.0.0.1`. PPSSPP's debugger web
  server reports this machine's local IP address and port to `report.ppsspp.org` while it runs, for
  its remote-disc discovery. Use PPSSPP's main program for capture. PPSSPP 2.0's separate headless
  program defaults to a loopback-only debugger. The main program's debugger listens on every network
  interface of this computer and allows reading and writing the game's memory, so other devices on
  the same network can reach it; run captures on a trusted network or with the host firewall
  blocking inbound connections to PPSSPP. `capture` will not start PPSSPP until
  `--allow-ppsspp-registration` says you accept that; without the flag it reports
  `NOT_RUN registration-not-accepted`.

## Local presented-frame acceptance

For a locally authorized run with a prepared library entry, the packaged player
can stop at a real-window presentation checkpoint. From the release folder:

```powershell
$UserDataRoot = Join-Path $env:TEMP ([guid]::NewGuid().ToString())
# Seed this isolated root with the prepared library entry and package first.
& .\bin\nakagawa_player.exe "--user-data-root=$UserDataRoot" `
    --launch-index=0 --headless-launch `
    --headless-accept-presented-frames=600 --headless-timeout-ms=900000
```

`--headless-launch` keeps the launcher itself out of the way. The acceptance option
opens the child runtime's window, and the child returns after the requested number
of window frames (1 to 1,000,000) have been accepted by its presenter. The player reports
`HEADLESS_ACCEPTANCE status=PASS` and exits 0 only for that checkpoint. An early
child exit or unavailable window presenter reports FAIL and exits 8; the default
acceptance deadline is 900 seconds, and a timeout reports FAIL and exits 7. Set
`--headless-timeout-ms=N` to use a deadline of 1 to 3,600,000 milliseconds.

This mode clears an inherited `SR_VIDEO` and the SDL video-driver overrides for the
child, so the checkpoint counts only frames presented in a real window. It does not
claim that the title screen or any game behavior is correct. Choose the frame count
for the checkpoint being reviewed, then inspect the corresponding private snapshot or
window evidence separately.
Keep title inputs, captures, logs, and detailed measurements outside the public
repository; report only a verdict, timings, and counts.

## Experimental titles from the command line

`--launch-now` never starts an experimental title. It refuses it with
`EXPERIMENTAL_LAUNCH_UNAVAILABLE` and does not add it to the library, so its compatibility checks are
reviewed first. A scripted or headless repro of an experimental title uses a library entry instead:

1. Add the title from its card (**ADD TO LIBRARY**) and build it from its page, once.
2. From the release folder, set `$DiscId` to the game’s disc ID and start it without the launcher window:

```powershell
& .\bin\nakagawa_player.exe "--launch-title=$DiscId" --headless-launch
```

An experimental entry whose package is not built yet exits 3 with "not built for this device yet".
Without a frame checkpoint the headless run has a fixed 120-second limit and exits 7 on timeout.
With `--headless-accept-presented-frames=N`, `--headless-timeout-ms=N` works as above.
The child inherits the environment except for launch overrides. A non-benchmark launch clears
`SR_NOVBPACE`. Diagnostic switches such as `SR_EXIT_AT_VBLANK=<V>`, `SR_PERF=1`
and `SR_PROFILE=1` reach the game.

`SR_PROFILE=1` prints its hot-path table (`--- PERF_PROFILE ---`) to the runtime's standard error
when the run ends. That includes a run stopped by `SR_EXIT_AT_VBLANK`, an `SR_FBDUMP` capture exit,
the `SR_WATCHDOG_EXIT` watchdog, the stops for an unsupported import or a guest fault, and the stop
when the guest's own exit path fails: each of those ends the process without the C runtime's exit handlers, and prints the table first.
`SR_PROFILE_DUMP_VBLANKS=<N>` also prints it every N VBLANKs, for a run that may be killed from
outside. Each row's `duration_ns` is inclusive host wall time: a function that yields or blocks
is charged with the time other guest threads ran before it returned, so a function that waits
can rank high without doing the work itself.
