# Debugging Guide

Maintained guide to the runtime's primary debug categories, commonly used environment variables,
and supported diagnostic workflows. It is not an exhaustive inventory of every specialized
`SR_*` switch: the implementing source and `tools/nk_manager.ps1` are authoritative for diagnostic
switches that are added for a focused investigation and have not yet been promoted into this guide.

## Quick Start

These examples run the Hot Shots Tennis developer build in `build\hst`, which needs your own copy of the
game and its title manifest; any other runtime takes the same variables.

```powershell
# Enable all debug categories
$env:SR_DEBUG = "0xFF"
.\build\hst\hst.exe --image build\hst\hst_image.bin 0 0 none none --gui

# Enable only memory and HLE tracing
$env:SR_DEBUG = "0x03"
.\build\hst\hst.exe --image build\hst\hst_image.bin 0 0 none none --gui
```

Prefer the profiles in `tools/nk_manager.ps1`, which clear stale diagnostics before launching. Most
legacy Boolean `SR_*` switches are presence-based: assigning the string `"0"` can still enable
them. Disable such a switch with `Remove-Item Env:NAME -ErrorAction SilentlyContinue` (or
`$env:NAME = $null` in `pwsh`), not `NAME=0`. Numeric settings such as
`SR_FBSNAP=<N>` and the `SR_DEBUG` bitmask are exceptions.

For performance investigations, add `-GuestProfile` to any manager `Run` profile. It enables the
existing low-noise guest-PC profiler independently of the verbose scheduler/HLE diagnostics and
dumps its call/block summary periodically and when the runtime exits. The manager's default period
is 3,600 vblanks (about one minute at the intended cadence); tune it with
`-GuestProfilePeriod`, or pass `0` for exit-only capture. Combine it with `-Profile Benchmark` to
correlate guest hot paths with `logs/perf.csv`; compare the unprofiled Benchmark run first because
guest instrumentation and profile output have measurable overhead.

## SR_PERF subsystem attribution

`SR_PERF` is an opt-in aggregate profiler. It records one-second stderr/CSV intervals and writes a
machine-readable `nakagawa-perf-v1` summary at process shutdown. Set an explicit JSON path when
using a direct runtime invocation:

```powershell
$env:SR_PERF = "1"
$env:SR_PERF_JSON = "build/perf/baseline.json"
$env:SR_PERF_CSV = "build/perf/baseline.csv"
& .\build\hst\hst.exe --image build\hst\hst_image.bin 0 0 none none
```

`SR_PERF_CSV` derives a sibling `.json` path when `SR_PERF_JSON` is unset. The manager's
`Benchmark` profile sets both paths and copies both artifacts. With `SR_PERF` unset, either path on
its own turns the counters on for its file and writes nothing to stderr, the start-up line and the
60-second `PERF_ATTRIB` lines included: a measured run's stderr carries only failures, such as an
output that cannot be opened or a rejected thread clock. With `SR_PERF=0`, or
with `SR_PERF` unset and neither path set, clock reads, aggregation, interval output, summary
writing, and generated AOT per-instruction hooks are disabled. Runtime seams use one predicted
`sr_perf_enabled` branch; `PERF_AOT_INSTRUCTIONS=0` removes the generated per-instruction hook
entirely. The benchmark command measures the remaining runtime branch cost rather than assuming a
zero-cost binary.

With `SR_PERF=1` each second also writes a `PERF_PACING` line (#4815, #4656), counters only: it
splits the present into `acquire_ms` (the swapchain acquire), `fence_ms` (the frame's and the
swapchain image's fence waits) and `queue_ms` (`vkQueuePresentKHR`), each with its longest single
call (`max_`), beside `present_ms` and `presents`. It also counts the VBLANK waits that blocked
(`vblank_waits`, any guest thread), the ones whose own service point first delivered a VBLANK
that was due and not yet delivered (`owed_waits`, with `owed_episodes` delivered and `owed_multi`
that delivered two or more), and, on Android, the host core the guest thread was on (`cpu`, -1
elsewhere). An owed wait is an update that reached its wait a period or more after the VBLANK it
follows, whatever made it late; the existing `PERF_ATTRIB vblank_late` lines say which phase the
late latches were in. Nothing here changes when a VBLANK is delivered.

In a run with a 60 FPS game logic package a second line, `PERF_UPDATE_WAITS` (#4656), counts the
logic updates by the first VBLANK wait that blocked in each. `on_time` waited for the VBLANK after its
boundary. `overrun` had crossed a VBLANK the game had already been handed, so its own work was too
long; `owed` had crossed one that was due but that only the wait itself delivered; `both` had crossed
some of each. The last three waited for another VBLANK although one had come. `no_wait`
reached the next update with no wait that blocked (`vblank_wait_test_first` skipped it, or it was
refused), and `owed_multi` counts the updates of `owed` and `both` whose wait delivered two or more.
`updates` is the sum of the first five. The line comes once a second (`scope=second`), at the end of
each route window (`scope=window-<n>`, see [the route windows](#route-load-windows-and-same-run-ab-2574))
and at the end of the run (`scope=run`). For the count of one match, give the route's steps that
begin and end the match as a window. A pause or fast forward inside a window moves the VBLANKs under
the updates, so leave both out of it.

The CSV's `fps` and `present_submits` columns count presents, re-presents of one finished frame
included. `new_frames` counts new game frames as the overlay does: a present of a framebuffer other
than the previous present's, or of one the GE drew to (a clear-only draw counts), blitted into or the
CPU wrote since the last present of it, so a title that redraws one address and presents it again
counts every frame (#3289). Only VRAM buffers are tracked, and the log-reading
`tools/perf_attribution.py` still counts address changes alone. Over `new_frame_intervals`
intervals between new frames, `new_frame_vblanks` counts VBlanks. Game frames per second are `new_frames`
divided by the interval's `wall_ms`, and VBlanks per frame are
`new_frame_vblanks / new_frame_intervals`. The columns after them (#1296):

- `new_frame_iv0` to `new_frame_iv3` and `new_frame_iv4p` count those intervals by VBlanks: 0, 1, 2,
  3, and 4 or more. A title that waits two VBlanks per frame on time has only `iv2`.
  `new_frame_iv1_late` counts the one-VBlank intervals that hold a late VBlank latch: the latch
  credits every owed period at once, so the frame after a catch-up can be one VBlank on and still on
  time.
- `frame_work_*` is the host work per game frame: the CPU time of the scheduler thread, which runs
  the guest, HLE, GE lists, VBlank service and the presenter, from one new frame to the next. Waits
  and time the thread was descheduled are not in it, so other load on the machine does not inflate
  it. `frame_work_frames` intervals were measured, `frame_work_ms` is their sum and
  `frame_work_max_ms` the longest. The buckets count them by upper bound: `le16_7` (one display
  period), `le22` (22 ms, two-thirds of a 30 fps frame), `le33_4` (two periods), `le50_1` (three
  periods) and `gt50_1`. On Windows the clock is the thread's TSC cycles, converted at the TSC rate
  measured over the run, so it needs an invariant TSC and reads nothing in the first half second;
  `frame_work_frames` stays 0 where no precise thread clock exists. Windows does not promise that
  thread cycles tick at the TSC rate, so a frame whose thread CPU time is more than 1 ms longer
  than its wall time turns host work per frame off for the rest of the run, with one `PERF:` line
  on stderr, instead of reporting it. On Linux the clock is `CLOCK_THREAD_CPUTIME_ID`, read from
  per-CPU scheduler clocks the kernel keeps within a tick or two of the wall clock: one frame can
  read a few ms long, and a run's sum is off by one reading at most. The JSON summary's `frames`
  object holds the run totals.

The buckets say how many frames missed their period, not why. `SR_PERF_FRAMES=<path>` writes one
CSV row per new game frame, so a slow frame can be read with its cause; like the other paths it
turns the counters on by itself. `vcount` is the VBlank of the new frame and `vblanks` the VBlanks
since the previous one; `work_ms` is that frame's host work as above (empty where the thread clock
gave no reading) and `wall_ms` the host time between the two frames. Every other column is what
the frame spent in one area, from the same counters as the one-second rows: `guest_ms`, `aot_ms`,
`interp_ms`, `ge_cpu_ms` with `ge_cpu_calls`, `ge_wait_ms` with `ge_waits`, `readback_waits`, the
Vulkan `vk_submit_ms`, `vk_wait_ms`, `vk_readback_ms`, `vk_pipeline_ms` and
`vk_pipeline_creations`, `texture_decode_ms` with `texture_decodes`, `storage_ms` (disc image and
file reads), `atrac_ms`, `h264_ms`, `audio_mix_ms`, `present_ms` and `sched_switches`. With
`SR_GPU_TIMESTAMPS=1` the file has seven more columns, holding the GPU time that finished during the
frame: `gpu_ms` (all GE work), then `gpu_render_ms`, `gpu_snapshot_ms`, `gpu_upload_ms`,
`gpu_readback_ms` and `gpu_other_ms`, which add up to it, and `gpu_present_ms` (the presentation
blit). They are empty when the GPU has no timestamp queries. Without the switch the file has no
`gpu_*` columns at all. The first
new frame starts the clock and writes no row, and a re-present of the same buffer adds its work to
the next new frame. Join the rows with an `SR_SAMPLE_SPEC` file of the same run by VBlank to see
which game phase the slow frames come from.

For sparse GE front-end attribution, build with `GE_FRONTEND_PROFILE=1` (the default is `0`) and
run with `SR_PERF=1` and `SR_GE_CPU_PROFILE=1`; `command_dispatch` is exported with those two, and
the per-primitive stages (`draw_setup` through `assembly`, `triangle_total`, `empty_control`) also
need `SR_GE_PRIM_PROFILE=1`. The build flag compiles the additional
draw-setup timer and exports per-interval phase samples to `perf.csv`, `perf.json`, and a
`PERF_GE_FRONTEND` stderr line. `SR_GE_PRIM_PROFILE_STRIDE` selects the sparse sample interval
(default `512`); `SR_GE_PRIM_CALIBRATION=1` also records the triangle-total sample and empty timer
control. With the build flag off, the new GE timers and export calls are absent from `ge.c`.

The per-stage `estimated_ns` is `sample_ns * eligible / samples`. `samples` counts timed sparse
events; `eligible` counts the corresponding list, draw, vertex, or triangle operations and can be
divided by new frames for an operations-per-frame rate. For `vertex_fetch_decode`, `transform`
and `lighting` it leaves out the uses the per-draw vertex cache served (`vertex_cache_hits`),
which do none of that work, so it is below the vertex uses whenever the cache hits. In a draw
whose uses hit, miss or bypass the cache, the index read comes before the cache decision,
outside the fetch/decode sample. `clipping_acceptance` includes cull-order
reordering and triangle acceptance; `assembly` is the accepted screen-space projection work.
`triangle_total` overlaps those two stages, and `empty_control` measures sampling overhead; neither
is an additional front-end stage. These timers add measurement overhead and are for attribution
runs, not absolute cadence claims.

For a game-free comparison on Linux, run
`make CC=gcc BUILD_DIR=build/ge ge-cpu-profile-validate-selftest`, then
`taskset -c 0 build/ge/ge_cpu_profile_validate_selftest --frontend 10`.
Pick an available core. Each round times 40 runs of 160 small draws with matrix uploads,
skinning, lighting and clipping. A triangle hook takes the result before rasterization.
`ns` covers all 6,400 draws. Compare medians for each row spacing (`stride` in vertices)
on the same core. The 256 and 272 layouts test cache conflicts. Each row shows the colour
and depth hash of an untimed software draw of the same list. The selftest compares the
buffers and allows one transform per distinct indexed corner. The benchmark allows at
most 200 list checks per 160 draws on average. For a title run, add `SR_GPU_STATS=1`
to the profile above and compare the same frames, separating readback waits from CPU work.

Use `--2d 10` in place of `--frontend 10` for 40 software draws per round. Cases 0 to 4
draw a CLUT4 sprite, a swizzled CLUT8 triangle, a masked clear, a movie strip and a
CLUT4 sprite at texel centres. Compare hashes before comparing times. The selftest
also compares pixels and counters with the shortcuts off. The sampler checks the RAM
span once per large draw. Direct writes need linear VRAM and step aside for watches,
capture, statistics and the colour twin. No draw result is saved across frames.

`ge_cpu_profile_validate()` checks a `ge_cpu_profile_get()` snapshot against the relations the GE's
own counting code establishes: sub-phase time inside list time, phase calls against their
command counters, the coarse and sparse profiles' per-draw counts against each other, the sparse
population splits, decodes against the vertex uses that drive them, one acceptance verdict per
transform triangle candidate, and samples within their eligible populations. A violation means
the counters are wrong, not that the GE is slow; a pass says nothing about whether the times are
accurate. The check reads only the snapshot, so the profiled GE paths do no extra work.
`ge_replay` prints `GE_REPLAY_GE_CPU_VALIDATION status=PASS|FAIL failed=<checks>` whenever a GE
CPU profile is enabled, exits with status 4 after printing the numbers when the check fails, and
`tools/ge_replay_metrics.py` refuses to parse a profile the replay reported as `FAIL`.

The summary fields mean:

- `guest.ns` is inclusive guest execution time. `guest.aot_ns` and `guest.interpreter_ns` are
  nested tier intervals and must not be added to `guest.ns` or to scheduler time. AOT instruction
  count is `null` unless generated chunks were built with `PERF_AOT_INSTRUCTIONS=1`; a compiled
  hook reports zero for a run that executed no AOT instruction rather than claiming an unobserved
  value.
- `aot_to_interpreter_count` and `interpreter_to_aot_count` count completed tier hand-offs. Each
  direction retains a deterministic, bounded top-16 table keyed by guest PC and reason. The table
  is an aggregate heavy-hitter sample, not a per-transition log; the total counts remain exact.
- `vfpu` counts fallback operations, family classification, fallback time, and failures.
  `vfpu.aot_families` covers native AOT VFPU code, which runs inline, so there is no call to time.
  It is filled only in a `PERF_AOT_INSTRUCTIONS=1` census build; otherwise its status is
  `not_compiled` and the `aot_vfpu_time` boundary stays `partial`.
  - Families are by primary opcode: `load`, `store`, `vfpu0` (0x18), `vfpu1` (0x19), `vfpu3`
    (0x1b), `vfpu4` (0x34), `matrix` (0x3c), `prefix_imm` (0x37), and `move_control` (0x12, 0x3f).
  - `count` per family is exact.
  - Time is sampled. One VFPU instruction in `stride` (64) is timed from its start to the next
    instruction's start. One scalar instruction in `baseline_stride` (1024) is timed the same
    way, as the baseline: the hook plus an ordinary instruction.
  - A sample counts only when the next instruction is at `pc + 4`, so no branch, call, return or
    dispatch lands in it.
  - `estimated_ns` is `count * max(0, mean_ns - baseline_mean_ns)`: the family's cost above an
    ordinary instruction. It is an estimate from samples. The host clock's tick (100 ns for QPC
    on Windows) is longer than most instructions, so individual samples are quantized and only
    the means over many samples carry the figure.
  - The census build's own hook slows every instruction, so compare families with each other and
    with the same build's `aot_ns`, not with a default build.
- `scheduler` is global execution residency: running, runnable, blocked, and idle intervals, plus
  context-switch selections. It is sampled at scheduler boundaries, not a sum of simultaneous
  per-thread lifetimes; a wake that remains preempted is accounted for at the next scheduler
  boundary.
- `ge.cpu_ns` covers the GE command-list CPU boundary. The optional
  `ge.frontend_profile.stages` estimates exclusive command dispatch, draw setup, vertex fetch/decode,
  transform, lighting, clipping/acceptance, and assembly time from sparse timers; `sample_ns`,
  `samples`, and `eligible` preserve the raw evidence. Compare stage estimates with `ge.cpu_ns`, but
  do not add `triangle_total` or `empty_control` to the stage sum.
- `vulkan.submit_ns`, `wait_ns`, `readback_ns`, and `pipeline_creation_ns` measure separate host
  API regions. Readback and general wait can overlap and are intentionally not additive;
  `readbacks` counts completed CPU readback commits, not every fence poll, and `readback_bytes` the
  bytes those commits copied out of the image. A readback takes only the rows guest memory keeps, one
  device row per guest row, so the bytes grow with the render scale, not its square;
  `SR_GPU_READBACK_FULL=1` copies the whole scaled target, the reference path (#323).
- `textures` counts cache hits/misses and central decode calls. `storage` separates public ISO and
  VFS byte/read/failure counters. `media` counts H.264 and ATRAC decode calls, elapsed time, and
  failures. If the host H.264 backend is unavailable, the runtime reports its named boundary
  (`H.264 backend unavailable; in the works (#283)`) instead of manufacturing a decode result.
  `audio` separates SAS mix time from host output-enqueue time and frames; public builds play sound through
  SDL3 (#301), and with no output device the game runs silently.

For exact AOT instruction counts, rebuild generated chunks with the compile-time profile:

```powershell
mingw32-make GAME_NAME=... GAME_ELF=... PERF_AOT_INSTRUCTIONS=1 production-smoke-gap
```

The default summary reports `aot_instruction_count: null` when that hook was not compiled. The
runtime profiler is not a correctness oracle and does not alter guest-visible results.

The public source-owned benchmark matrix is repeatable without private title data:

```powershell
mingw32-make BUILD_DIR=build/perf-282 perf-benchmark
```

It runs the AOT-gap production smoke, cosimulation, PSMF media, audio, the
audio-resampler synthetic-input microbenchmark, ATRAC bridge, platform-ladder
AOT-gap, platform-ladder scheduler, and platform-ladder VFS workloads. It records
per-run status and JSON paths, and
measures disabled/enabled overhead from alternating direct runs (disabled, enabled, disabled, ...) of
one public production-smoke build in `build/perf-282/perf-benchmark/benchmark.json`. Measured results
and the verdict rule are in the next section. Exit 77 is reported as `SKIP`, never as a pass.
Compare two summaries without treating wall-clock metadata as a regression:

```powershell
python tools/perf_summary_diff.py before.json after.json --tolerance 0.02
```

The diff tool compares transition PCs by `(pc, reason)`, preserves `null` as not compiled, and
ranks non-zero subsystem costs without summing overlapping intervals. A private HST profile may
add a real-workload route, but it is supplemental and must not replace the public matrix.

Present cadence and cost attribution for one run read the perf summary together with its stderr log.
Capture the log with both `SR_PERF=1` (the one-second `PERF` and `PERF_ATTRIB` lines) and
`SR_PRESENT_TRACE=1` (one `HOST_PRESENT_SUBMITTED` line per presented frame):

```powershell
python tools/perf_attribution.py --perf run.json --stderr run.log
python tools/perf_attribution.py --diff a.json a.log b.json b.log --format json
```

The tool's docstring defines flips, re-presents, vblanks per new frame, implied fps and the
`cpu_ms`, `ge_cpu_ms` and `aot_ms` shares. Those cost shares overlap and must not be added together.

### Picture changes (`SR_CONTENT_CADENCE`)

`SR_CONTENT_CADENCE=1` beside `SR_PERF=1` adds a `PERF_CONTENT` line each second. It tells a present
from a picture that changed, which `new_frames` cannot: a game that redraws the same picture makes a
new frame. The line gives the interval's `vblanks`, `presents`, `new_frames`, the frames not shown
(`present_busy`, `present_skips`), and, of the frames shown, how many `changed` the picture,
`repeated` it, or are `missing`.

- Only the colours of the 480 x 272 picture count: not alpha, the framebuffer's stride or padding.
- It hashes the pixels a presenter already converted on the CPU and never reads the GPU back. A frame
  the GPU rasterizer shows from its own image is `missing`, so with GPU rendering most frames are; the
  software renderer (without `SR_GPU_GE=1`) and the offscreen sink sample every one.
- With frames missing in between, `changed` is a lower bound: a sample is compared with the last
  frame sampled. The first sample counts as `changed`.
- The counts are of the guest's frame, the on-screen keyboard included; no pixels are stored or written.
- It costs host time on the game's thread for each sampled frame, which `frame_work_*` includes, and
  touches no guest clock. `profiler-selftest` prints that cost off and on. Off, a present makes one test.

### Route load windows and same-run A/B (#2574)

Use the existing state-gated route to choose one-based step-completion ordinals. Each window
starts after its first step completes and ends after its last step completes. Choose a
checkpoint that proves load entry or accepted input and one that proves readiness. An
explicit `END` completes the run and cannot serve as an endpoint. Keep the
same scene, route cadence and guest work in both arms. A window may contain zero presents.

Set `SR_PERF_JSON` and a fresh `SR_PERF_RUN_ID` of at most 64 ASCII letters, digits,
underscores or hyphens. Set `SR_PERF_WINDOWS` to ordered, disjoint pairs such as
`2-5,7-9,11-13,15-17`. The route must finish with `ROUTE_OK`. The recorder writes cumulative
`PERF_LOAD` edge records. The attribution report subtracts them to show wall nanoseconds,
guest microseconds, VBlanks, ISO reads/bytes/time, VFS reads/time, present submissions,
guest idle time and audio output frames for each window. UMD time sums the guest elapsed
time of completed successful waitable synchronous reads, including reads that began before
the window. Concurrent guest threads can run during that time. The column includes neither
async requests nor a read still in flight when the endpoint occurs.

For a single-process A/B, set `SR_PERF_AB=ge.vertex_cache` and leave
`SR_GE_VERTEX_CACHE_DISABLE` unset. Select the software GE and configure pairs of equivalent
route windows. A uses the rollback path and bypasses the cache. B uses the optimized path.
Both arms count eligible draws. B must also report actual cache hits. The override is scoped
to the chosen windows, and the cache's epoch still changes at every draw. Outside the windows
the ordinary setting applies. Give every new speed path a rollback variable and a named A/B
actuator before using it for performance claims.

Run the attribution tool's strict mode on a finished capture:

```powershell
python tools/perf_attribution.py --perf run.json --stderr run.log `
    --benchmark-evidence evidence.json --benchmark-runtime runtime.exe --benchmark-route planned.route
```

The local evidence JSON carries `run_id`, `operator_source_commit` (the full commit the
operator built from), `exit_code`, `timed_out`, and `windows` as a list of the planned ordinal
pairs. The runtime hashes the route bytes it parsed. The file supplied with
`--benchmark-route` must match that hash. Include
a `launch` object with `mode` (`direct` or `launcher`) and the actual `runtime_pid`.
The runtime records its process ID and whole-file SHA-256 in stderr and the summary. The
candidate passed with `--benchmark-runtime` must match that hash. The source commit
remains the operator's build record. For a launcher run, also
record the child's observed parent PID as `observed_parent_pid` and the SHA-256 of that
observed process image as `observed_parent_sha256` in `launch`, and pass the expected parent
with `--benchmark-launcher`. Obtain the parent observation while the runtime is alive,
and use the distinct launcher executable.
Record the observed `cpu`, `gpu`, `os`, `renderer` (use `software` for the vertex-cache arm),
`vsync`, and `cache_state`. Supply a `host_observation` object with `state` (`idle`,
`busy`, or `unknown`), a short `basis` describing the operator's evidence about concurrent
work, and `begin_wall_ns` and `end_wall_ns` relative to the perf run start. Its interval
must cover both endpoints of every measured window. The tool validates the evidence fields,
compares the observed step pairs and run identity, and rejects incomplete exits, missed or
malformed records, pauses within windows, mixed clock modes, busy or unverified host
windows and inactive or unequal A/B work. For a load-only run explicitly testing Automatic loading, set
`load_treatment` to `automatic` in the evidence. Both endpoints must be at normal pace and
each intervening clock acceleration must match a complete observed `AUTO_LOAD` interval.
An Automatic run that never activates the feature supplies no speed comparison.
Quiet-host evidence here is an operator observation. The runtime's guest idle
counter measures guest scheduling. Keep the evidence JSON and raw captures local for owned
titles. Compare repeated matched windows before claiming a speed difference.

For the [release baseline](COMPATIBILITY.md#release-performance-baselines), also set
`SR_PRESENT_TRACE=1` and `SR_PERF_FRAMES=frames.csv` during the paced run. Add
`--flip-baseline frames.csv` to the strict command above. At capture time, record the lowercase
SHA-256 hashes of the complete stderr log and CSV in the evidence JSON as `present_trace_sha256`
and `perf_frames_sha256`. These detect later file changes. The CSV has no run ID and a dropped
log line may leave no counter discrepancy. Verify the capture is complete, all files came from
the same run and both route landmarks were reached.

The tool counts address changes between the logged start and end records, including the
first present of the run if it falls inside. When a present and an edge share a VBlank,
log order decides. If the first observed present follows the start record in that same VBlank,
the tool refuses the run because a missing earlier line could hide a repeat.
FPS uses the full guarded wall time. The median and nearest-rank
p95 use the milliseconds between successive flips in that window, including time spent on
same-address redraws. The tool checks the CSV against the summary's frame counters and the
ordered presents. It exits with status 2 and prints no report if the guard fails, pacing changes,
the records disagree, a redraw cannot be matched uniquely or a window has no complete interval.
It also refuses a run started with cheats on.

#### The release baseline in one command (#2750)

`--release-baseline` launches the runs, records their evidence and prints the finished table rows:

```powershell
python tools/perf_attribution.py --release-baseline <private plan.json> --candidate <full commit>   # checks only
python tools/perf_attribution.py --release-baseline <private plan.json> --candidate <full commit> `
    --baseline-out <private folder>
```

The first form launches nothing. It checks the plan, each package's commit, executable, game and disc, and that
the route, the seed and every absolute or `{package}` path the plan names exist. It cannot tell whether the route
works. The second form runs each arm, a title in one mode, until the planned number of runs is accepted, in at most
twice as many attempts. One unmeasured run comes first, so the caches are warm. It must finish the route and pass
both edges of the window. Otherwise it is refused, counted, and made again. The tool reads the processor load, the
driver and the display from Windows, so it accepts no run on another system.

Keep one output folder for a candidate. Every launch is recorded in its `launches.jsonl` before it starts and stays
in the count, whatever becomes of it. After an interruption, the same command goes on with the same baseline. A
changed plan, route, package or seed starts another baseline in a folder of its own, and its row says how many
runs were made under other plans. A run folder that `launches.jsonl` does not name stops the job. Runs in another
output folder are not known to the tool.

The plan is private JSON. A package runs in its own folder, as the player starts it, so an `env` value needs an
absolute path or a placeholder. The plan's own relative paths start at the plan's folder. In `arguments` and
`env`, `{package}` is the package folder and `{run}` the run's own folder, which starts as a copy of `seed`:

```json
{
  "release": "v0.1.0",
  "runs": 5,
  "arms": [{
    "game": "Hot Shots Tennis: Get a Grip (UCUS98701)", "disc": "UCUS-98701 1.01",
    "mode": "Authentic", "route": "fixed exhibition, first serve to third point",
    "package": "packages/UCUS98701", "pad": "hst.route", "window": [12, 48],
    "seed": "hst-start", "exit_at_vblank": 18000,
    "arguments": ["--image", "{package}/<name>_image.bin", "<base>", "<run entry>", "none", "none", "--sched", "--gui"],
    "env": {"PSP_ISO": "...", "SR_DATAROOT": "...", "SR_MEMSTICK": "{run}/memstick", "SR_GPU_GE": "1"},
    "timeout_seconds": 900
  }]
}
```

- `game` and `disc` must be the ones `package.json` records.
- An `Ace` arm also names its `timing_package`. The tool turns the package on for that arm and off for `Authentic`.
  With other Ace features, `ace` holds the whole launch line as the run prints it in `ACE_MODE: exit (<line>; ...)`.
- `window` is the route's first and last landmark, as step ordinals. Each must be a step that proves the landmark.
- `exit_at_vblank` ends the run, because a finished route leaves the game running. Choose a VBlank safely after the
  route's `ROUTE_OK` line. A route still running then is refused.
- No run starts from what another one wrote. `SR_MEMSTICK` is required and is a folder below `{run}/`. So is every
  other path in `env`, except the ones a run only reads: the disc image, the data, font, module, table, texture pack
  and UI folders, and the keyboard script. The tool gives each run its own data folder, registry and `SR_FSDIR`. The
  runs of an arm hand on one thing, the GPU renderer's pipeline cache.
- The row publishes `release`, `game`, `disc`, `mode`, `route`, `timing_package`, `ace` and every `env` value
  without a slash, which marks a path. The rest of the plan stays private.
- The row's PC and settings come from Windows and from the run: processor, GPU, driver, Windows build, the primary
  display's mode, window size, render scale and present mode. The plan cannot state them.
- No inherited `SR_` or `NK_` variable reaches the run. The tool sets the measurement, pacing, cheat, replay and route
  switches itself and refuses a plan that names one.

A refused run is named on stderr and in `baseline.json`, and no number includes it. An arm without its planned
runs gets no row, and the exit status is 1. The refusals:

| Name | The run is refused because |
| --- | --- |
| `WRONG_GAME`, `WRONG_BUILD` | The package is for another game or disc version, or was not built from the candidate commit by the candidate's own installed player, or a file is not the one its `completion-manifest.json` records. Checked before anything starts and again before each launch. |
| `CHEATS_ON` | It was started with cheats on, even if none applied. |
| `WRONG_MODE`, `RENDER_FALLBACK` | Its log reports another timing package or Ace line than planned, an Ace feature that did not start, or a fallback renderer. |
| `SETTINGS_UNKNOWN`, `SETTINGS_CHANGED` | A setting the row needs is missing, or changed during the run. |
| `CACHE_COLD` | The GPU renderer did not start with a saved pipeline cache. |
| `TRACE_INCOMPLETE` | The log or the frame file is cut short, malformed, or disagrees with the run's summary. |
| `CLOCK_AMBIGUOUS` | Pacing changed, the clocks contradict each other, or a flip cannot be placed in the window. |
| `HOST_NOT_IDLE` | Other programs used over 5% of the processor in a 5-second sample of the window, or it was not measured. The message gives the load. |
| `ROUTE_FAILED`, `WRONG_ROUTE`, `RUN_FAILED`, `PAUSED`, `NO_INTERVAL` | The route, the exit, a pause or the window itself disqualifies it. |
| `INPUT_CHANGED` | The package, the route or the seed changed since the job started, or the run's folder is not a copy of the seed. Nothing was launched. |
| `CAPTURE_CHANGED`, `NOT_COMPARABLE` | A saved run was edited or replaced, or its settings differ from the accepted runs. |
| `MEASUREMENT_REFUSED` | Another guard above failed. The message says which. |

`PLAN_INVALID` stops the job before it starts, and `OUTPUT_FAILED` when the output folder cannot be written.

The 5% limit is a share of the whole processor: on a PC with 24 threads it is a little more than one busy thread.
GPU work of other programs is not measured, so close whatever draws or plays video.

### Measured overhead of the perf counters (#282)

Two switches exist. `SR_PERF=1` turns the counters and one-second telemetry on at run time, and
`SR_HUD=1` turns on counter collection for the overlay. No build switch removes the counter calls:
with the counters off, each seam costs one predicted-false `sr_perf_enabled` branch. The one
compile-time switch is `PERF_AOT_INSTRUCTIONS`, which compiles the per-instruction hook into
generated AOT code. "Switched off versus on" therefore means `SR_PERF=0` versus `SR_PERF=1`, and
"compiled in versus out" means `PERF_AOT_INSTRUCTIONS=1` versus `0`.

Method. The workload is `production-smoke-gap` (public synthetic guest, `aot-gap` mode), the one the
`--overhead` check uses. Five arms ran round-robin, with the start arm rotated each round: 30
rounds, 150 runs, no failures. The arms are `P0-off` and `P0-on` (default build), and `P1-off` and
`P1-on` (`PERF_AOT_INSTRUCTIONS=1`). `N-off` is the recorder-absent build used in the flight
recorder section below. Each run is timed two ways. The harness metric is the wall time of
`tests/fixtures/production_smoke/generate.py run`, which includes Python start-up and the fixture's
checks. The direct metric is the same executable, with the same arguments and mode environment as
that fixture passes, and no Python wrapper. A difference is reported as a percentage only when it
exceeds the larger arm's interquartile range and a two-sided permutation test on the medians gives
p < 0.05. Otherwise the result reads "not distinguishable from noise at N runs", with a 95% bootstrap
interval on the median difference in milliseconds.

| Arm | Direct median, IQR (ms) | Harness median, IQR (ms) |
| --- | --- | --- |
| `P0-off` | 28.54, 4.75 | 177.59, 7.59 |
| `P0-on` | 28.89, 3.28 | 180.24, 9.57 |
| `P1-off` | 28.43, 4.28 | 179.98, 10.26 |
| `P1-on` | 28.81, 3.41 | 181.14, 7.64 |

| Comparison | Direct 95% interval (ms) | Harness 95% interval (ms) | Result |
| --- | --- | --- | --- |
| `SR_PERF` on minus off, default build | [-1.6, +2.6] | [-1.0, +7.8] | not distinguishable from noise at 30 runs |
| `PERF_AOT_INSTRUCTIONS` 1 minus 0, counters off | [-2.5, +2.0] | [-2.3, +7.3] | not distinguishable from noise at 30 runs |
| `PERF_AOT_INSTRUCTIONS` 1 minus 0, counters on | [-1.7, +1.3] | [-4.2, +4.4] | not distinguishable from noise at 30 runs |

The counters are deterministic for this workload, as far as one pair shows. Two counter-on runs of one
build (rounds 0 and 1) differed only in timing fields (`perf_summary_diff`); the count fields matched.
`PERF_AOT_INSTRUCTIONS=1` changed only `guest.aot_instruction_count` (null to 34), the hook flags, and
timing, in the one pair compared.

What this does not show. The smoke guest executes 34 AOT and 7 interpreter instructions. In the runs
inspected its counted guest region was about 5 to 6 ms, and the runtime's own `wall_ns` was 10 to 13 ms
inside a 178 ms harness run. Its GE, Vulkan and texture counters are all zero. A null result here bounds
the counter cost only for a workload this small. The platform-ladder fixtures delete every ambient `SR_*`
variable (the "SR_* namespace rule" in `tests/fixtures/platform_ladder/generate.py`), so their `SR_PERF=1` runs
stay counter-off. Of 60 such runs, none printed `PERF enabled`. The benchmark runner
(`tools/run_perf_benchmarks.py`) therefore times the three ladder workloads without expecting a summary,
and records a `note` saying so, instead of failing them. `cosim-selftest` builds with `TRACE=1`, which measures a
different instrumentation. So the cost of the counters on a workload with substantial guest work is not
measured here; the real-workload measurement follows.

**Real workload (2026-10-29).** The workload is a private Hot Shots Tennis route (boot, menus, then the
exhibition match): 14,000 vblanks with the window hidden, dummy audio, and vblank pacing off, so the route's
guest work sets the wall time. It runs about 0.93 billion AOT instructions and no interpreter instructions.
No route, capture or title data is in the repository.

Three arms ran round-robin with the start arm rotated: 15 rounds, 45 runs, no failures.

- `base-p0`: main `c0e6056e`, `SR_PERF=0`.
- `base-p1`: the same build, `SR_PERF=1`.
- `p2-p0`: the same main plus the always-on execution share (#1632), `SR_PERF=0`.

The decision rule is the one above. The host ran the private regression gate's title runs at the same time,
so process CPU time (which includes GPU driver threads) is far noisier than wall time. Both are reported.

| Arm | Wall median, IQR (s) | CPU median, IQR (s) |
| --- | --- | --- |
| `base-p0` | 52.43, 2.44 | 62.25, 15.80 |
| `base-p1` | 53.81, 5.20 | 58.69, 10.98 |
| `p2-p0` | 53.99, 3.31 | 68.05, 17.23 |

| Comparison | Wall 95% interval (s) | CPU 95% interval (s) | Result |
| --- | --- | --- | --- |
| `SR_PERF` on minus off | [-1.66, +2.91] | [-12.16, +9.09] | not distinguishable from noise at 15 runs |
| execution share in minus out | [-0.65, +2.71] | [-10.86, +13.97] | not distinguishable from noise at 15 runs |

Both costs are therefore bounded at about +5% of this route's wall time, at 95%. Neither is shown to be
zero. Tightening the bound needs a quiet host or more rounds.

Historical environment for the recorded base commit `788465b2`. Host: AMD Ryzen 9 5900X (12 cores, 24 threads), Windows 11 Home 10.0.26300, shared with
other agent sessions and MCP servers, so not idle. Total CPU over the smoke series had a median of 24%
across run windows (window means 16% to 39%), and no run window averaged above 50%. Toolchain: gcc 16.1.0 (MSYS2 UCRT64),
GNU Make 4.4.1, Python 3.14.7. Flags are the Makefile defaults: `RUNTIME_OPT=-O0`,
`-fno-strict-aliasing -Wall -Wextra`, `RECOMP_OPT=-O0`, `FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1`, and
`SR_FLIGHT_RECORDER_LINKED` plus `PERF_AOT_INSTRUCTIONS` as stated per build. Base commit `788465b2`.

```powershell
# default build (P0 arms and the recorder-disabled arm); also the source of the harness metric
mingw32-make BUILD_DIR=build/perf-282/p0/overhead-build BUILD_ROOT=build/perf-282/p0 production-smoke-gap
# compile-time AOT instruction hook (P1 arms)
$env:PERF_AOT_INSTRUCTIONS = "1"
mingw32-make BUILD_DIR=build/perf-282/p1/p1-build BUILD_ROOT=build/perf-282/p1 production-smoke-gap
Remove-Item Env:PERF_AOT_INSTRUCTIONS
```

The harness metric and the direct metric were run from a scratch driver that imports the fixture's
constants and the harness's `_run_one` and `_run_direct`. That driver is not committed.

Harness changes made for this measurement. `--overhead` now builds with `BUILD_ROOT` set to the build
prefix. Before, the smoke build landed in `build/production-smoke-gap`, while the overhead runs read
`<prefix>/production-smoke-gap`, so a fresh tree failed with `[WinError 2]`. It also now alternates
disabled and enabled runs (A B A B), where it used to run all disabled runs before all enabled runs.
The JSON `ratio` is a bare median ratio with no spread. Judge it with the per-run durations and the
rule above.

## Execution share and static coverage

Two numbers are default outputs, with no switch: how much of a title the build translated, and
how much of a run's guest work ran natively rather than in the interpreter floor (#118).

**Static coverage (build time).** `tools/codegen.py` writes `<game>_recomp_coverage.json` next to
`<game>_recomp_stubs.txt` and prints one `CODEGEN_COVERAGE` line. The counts come from
`analyze.static_coverage`, which walks the canonical CFG over the same entries and executable spans
that code emission used. Per image and in total, it gives:

- executable, owned and unowned words and bytes, padding, and owner-conflict and interior-entry words;
- translated words: owned words where at least one owning function was emitted as C;
- interpreter words: owned words where every owner was left to the floor (unsupported or `--omit-aot`);
- other owned words (import stubs, say), so the three add up to the owned words;
- functions: total, translated and interpreter;
- jump-table candidates and unresolved indirect edges.

`translated_share` is translated words over owned words. The package planner copies the `total` into
`build-report.json` as `coverage.static`. Unowned words are code the analyzer could not attribute to a
function: the dispatcher reaches them only as a miss, which stops the run.

**Execution share (run time).** At every exit, the runtime prints one `EXEC_SHARE` line on stderr. When
`SR_EXEC_SHARE_JSON` names a file, it also writes the same numbers there (schema
`nakagawa-exec-share-v1`). The fields:

- `interp_time_share`: interpreter time over AOT plus interpreter time;
- `aot_ms`, `interp_ms`, and `idle_ms` (host waits excluded from both);
- interpreter entries by reason (`dispatch_miss`, `stale_block`) and exits (`aot_handoff`,
  `call_return`, `other`);
- interpreter instructions, distinct interpreter entry points, distinct miss targets, and entries
  whose PC did not fit the 2048-entry set (`entry_points_overflow`);
- in the JSON only, `ranked_entries`: up to 64 interpreter entry PCs, the one that cost the most
  interpreted instructions first, each with its `instructions`, its `entries` and whether a dispatch
  miss reached it (`miss`). An instruction counts to the innermost interpreter run on its own thread,
  so the ranking names the functions worth translating first (#2809);
- in a `PERF_AOT_INSTRUCTIONS=1` build only, at the end of the same line: `aot_instructions`, the guest
  instructions generated code ran, and `interp_instruction_share`, interpreter instructions over both.
  `SR_PERF` is not needed. A default build does not count them, so its line has neither field.

**Stop at the first interpreter entry (#3910).** `SR_STOP_AT_FLOOR=1` ends the run with exit status 1
before the interpreter floor runs its first instruction, and prints why:

```text
INTERP_FLOOR_STOP: entry=0x00010028 reason=dispatch_miss ra=0x00010014 uid=0x0; stopped by SR_STOP_AT_FLOOR
```

`reason` is `dispatch_miss` or `stale_block`, as in the report; a longjmp continuation, which the floor
runs by design, counts as `dispatch_miss` there and here. A run that reaches its end with the switch on
entered the floor nowhere on that route, and its line says `interp_entries=0`. The switch says nothing
about the per-instruction VFPU fallback: generated code calls that helper without leaving its function,
so it is no floor entry, its instructions count as generated, and `SR_PERF` counts them under `vfpu`.

**Feeding misses back into analysis (#1848).** `miss_targets` counts guest addresses the dispatcher
reached with no registered body. Setting `SR_MISS_SEEDS=<file>` makes the runtime also write those
distinct targets at exit, one `0x%08x` per line in ascending order, under a `# nakagawa-miss-seeds-v1`
header. A run that exceeded the entry-point set says so in the file (`entry_points_overflow=N`) and on
stderr, and the merge tool calls the list incomplete. Start the title's own program with the variable: the
launcher doesn't hand your value on to a game, and writes its own lists with **Learn from play**, below. The
loop is then:

```powershell
python tools/miss_seeds.py merge --out <title seed list> --run <label> --elf <the image the run executed> <miss file>...
# rebuild with the list as extra function entries:
#   codegen.py ... --miss-seeds=<title seed list>      (Makefile: CODEGEN_USER_ARGS=--miss-seeds=<list>)
#   analyze.py <elf> --miss-seeds=<title seed list>
```

`merge` keeps the run that first found each seed (`run=<label>`) and drops targets that are already
function entries. A target inside a function's body stays in the list: a run entered the body mid-way, and
the build decides whether that address can have a body of its own. The list can also hold a longjmp
continuation: the floor runs one by design and the run counts its entry as a miss, and the build refuses it.

Each seed is judged by what the code emitter does with and without the seeds, so the build analyzes the
image and runs the emitter over every entry both ways before it writes anything, which takes longer than a
build without the option. A seed that is already an entry without seeds is `known`, and it adds nothing. A
seed that is unaligned, outside the executable ranges or on an all-zero or all-ones word is ignored. So is
a seed the frame walk (`tools/entry_frame_balance.py`) shows releasing a frame it never allocated, on any path
whose `$sp` writes it can follow, and, inside
the spans the build would own without that seed, a seed the walk does not prove a function entry
(`not-callable: <role>`). A callable body restores the `$sp` it was entered with, and the interpreter floor
hands off to any address with a body, so a body inside a live frame would undo its own epilogue and stop a
run the floor finishes. Inside an owned span a seed needs at least one `jr $ra`, each with `$sp` back where it
started; one that only loops, only leaves through a computed jump or writes `$sp` from a register is unproven,
and stays on the floor. So does one with a computed jump and no frame of its own: at net 0 that jump says nothing
about the frame the seed may be inside. Those spans include what the list's other seeds own: a body from one
round makes the floor run more words, and the next round's list can name them. Only seeds the build keeps
count: when a stub refuses a seed, the others are judged again without it. Outside every owned span no
floor runs the address, so a seed the walk cannot prove still gets its body: without it the run stops there.
Also ignored is any seed that makes the emitter write a stub it does not write without seeds, on the seed's own entry
(`untranslatable: <why>`) or on one the seed brought in (`untranslatable: brings 0x...: <why>`): a stub
would turn a miss the interpreter floor finishes into an abort, even for a reserved word a run never
executes. A seed the build emits no body for is `not-emitted` (`--omit-aot`). Only a seed that gives its
address a new translated body is `applied`. Ignored seeds are reported
(`CODEGEN_MISS_SEEDS: ignored 0x...: <reason>`) and left out, never forced. `CODEGEN_MISS_SEEDS` prints the
applied, already-known and ignored counts, and the coverage JSON gains a `miss_seeds` map of address to
status, only for a build given `--miss-seeds`. Without the option the output is unchanged.

Seeding adds input for the next build only. A miss at run time keeps its behaviour: it still prints
`DISPATCH_MISS_NEW`, still enters the interpreter floor inside an owned span, and still stops the run
outside one. Seeds apply to the primary image's guest addresses; a runtime-placed module's targets are
not matched yet. The list is derived from a title's code, so keep it with the title's other private
build inputs and out of the repository. A changed list is not a Makefile prerequisite, so
rebuild the title's `_recomp.c` after merging.

**Learn from play (#4008).** On a PC, turn this on for one game under **Session recording**.
It starts off. The game's `learn_from_play` switch lives in `library.json`. Each run writes only
miss addresses and counts under `<user data>/cache/bringup/<DISC_ID>`. After exit the player
renames `miss-*.part` to `miss-*.txt`. Steam and command-line launches end there.

The launcher checks pending games in the background at startup and after play, one at a time.
It takes over a leftover `.part` only once the game has released its locks. Starting a game or
build or closing the launcher stops the check. Unchecked files wait for the next scan. At eight
pending files per game, recording pauses. Each run has at most 2,048 addresses. A run's list that
is cut short, over 32 KiB or no list of addresses is left out and removed. `review.log` in the same
folder (the last check) or the build's log names it and the reason. A list that another program
holds open waits for the next check. The others count.
The check refuses a merged list over 2 MiB or 65,536 addresses. Under the game's build lock,
it merges finished runs into a sorted `seeds.txt` with one entry per address. The check runs
offline. Nothing is sent. Code captures follow their separate rules below.

The private `review.json` lists executable ranges, the analysis result for each address and the
result for each capture. A known entry, an unaligned or out-of-range address, a continuation in
another frame or code the emitter cannot translate earns no offer. A new entry that passes the
checks or a new translatable capture sets the `rebuild` flag. Choose **REBUILD GAME** or **Add to
queue** on the game page. Play stays available. A failed build keeps the previous verified package
and the offer. A successful PC build clears the flag. Turning learning off stops recording and
using the address list. Clearing the build cache removes the files and keeps the switch.
Removing the game removes both.

The cache key uses the sorted addresses and capture contents. The file names and run order do
not enter it. In `build-report.json`, `cache.codegen_options` counts the inputs under `miss_seeds`
and `code_captures`. For each present input kind, `coverage.static` counts applied, known and
ignored entries. The private lists stay out of the package. The bring-up report's `seeded` flag
says whether the package it launched used either input.

**Seeds from an executable's symbols (#3912).** A few discs carry an executable with its symbol table.
`miss_seeds.py symbols` adds that table's function symbols to a seed list and keeps the seeds the list
already holds. The build takes and judges the list through `--miss-seeds` as above:

```powershell
python tools/miss_seeds.py symbols --elf <executable> [--base <hex>] --out <seed list>
```

It accepts a function symbol only with an aligned start and a nonzero aligned size, inside one allocated
executable section and the file bytes of exactly one executable segment. Every other symbol is counted under
one named reason, and accepted plus rejected is the table's total. Two extents that overlap are both left
out, and a size is never guessed. Code addresses that only a relocation names are counted
(`relocation_candidates`) and never written. The count reads absolute words, jumps and a LO16 record right
after its HI16, from the PSP tables and from the standard tables a `-Wl,-q` link keeps. It prints `not-read`
with the reason when it cannot resolve them, as for a module with PSP relocations but no `--base`. When the
file has `.debug_frame`, the DWARF ranges are compared with the accepted symbols; a form the reader does not
know prints `debug_frame not-read` with the reason, and the seeds are still written. `.debug_info` is not
read. The list and the counts come from the user's own disc, so they stay private like any other seed list.

**Code a game installs at run time (#1933).** Some games copy code into their BSS or heap from their
own data files and call it. No translation covers that code, so the call stops as
`target-not-executable`, and no interpreter runs it (the PR #118 floor). Setting
`SR_CODE_CAPTURE=<folder>` makes such a stop also write one capture to the folder, and print one more
line, `CODE_CAPTURE: wrote code_capture_<target>_<digest>.nkcap [lo,hi) target=...`.
The Monster Hunter games in #6296 name pieces in type-zero program headers with no file bytes.
The build takes the largest word-aligned size at each start in main RAM as a slot. A stop there
records the slot, including earlier captures. Elsewhere it records up to 64 KiB on each side.
Neither crosses static code or a loaded program file. A miss inside such a file says why a
capture cannot bind there. The run still stops. Rebuild with the folder:

```powershell
python tools/code_capture.py info <folder>           # the images the captures make
#   codegen.py ... --code-capture=<folder>           (Makefile: CODEGEN_USER_ARGS=--code-capture=<folder>)
```

Captures that overlap and agree byte for byte become one image. Each image is translated as an ELF type
0xFFA8 overlay at its own address, starting at the addresses the runs called. The title build and
Learn from play also check captures within a slot, or within a gap between loaded segments when
traced code in the main program calls or jumps into the capture. A gap never widens a recording.
Direct targets and table entries beside a known function need a complete short return, or a stack frame
that is released on every recorded return path. The build checks the frame and the table's known
function with the instruction emitter, including delay slots. It accepts a load into `$ra` only from
an aligned word inside the frame where the straight-line prologue already saved `$ra`. These checks
cannot establish that the game calls the function. A lone pointer or a neighbour whose instructions
the emitter refuses gives no evidence. Overlapping recordings can join despite changed
data if they agree on every shared code word and the result translates exactly the same bodies.

The translation's identity is the words it
translated, as for the overlays of #1938. At instruction-cache maintenance the runtime binds it only
while memory holds exactly those words (`CODE_OVERLAY_BOUND`). The data around the code does not
matter. When one of those words differs, the translation is unbound, and a call there stops again and
writes a capture of the new bytes. Captures of the same address with different code stay separate
images, and they swap as memory changes. A captured target the build cannot translate is named
(`captured target 0x... has no translation`), and a call to it still stops by name. A capture whose window ends before all of its image's code also
keeps a translation of its own, because nothing shows that the rest was in memory with it. The
runtime uses that one while only its own code is there. Captures with disjoint instruction spans
can run together, even across gaps. A resident capture gives way only if the new one can bind and
covers all its instruction spans and callable entries.

A capture holds bytes of your own game: keep the folder with the title's other private files. The
repository ignores `*.nkcap`, and a capture is never committed or published.
`mingw32-make code-capture-selftest` runs the whole loop on a synthetic routine.

The player's launcher sets `SR_CODE_CAPTURE` for every title it starts, to the title's own folder
`<user data>/cache/bringup/<DISC_ID>/captures` (created on launch, removed with the title's build
cache). A value you set yourself is kept, and an empty one turns the capture off where the platform
keeps empty variables. The player's BUILD GAME and REBUILD GAME (`nk_cli.py build-package`)
try to translate each capture in that folder (#4010). The next run can take the call once
instruction-cache maintenance binds a translation with matching words. This translation in the player's build is Experimental: it is shown on synthetic captures
only, not yet measured on a retail title (#1933). Each capture must parse and carry the name the
runtime gives its bytes. The build's preflight refuses a damaged or misnamed file as
`PACKAGE_CODE_CAPTURE_INVALID` before anything is built, and the player shows the refusal on its
**Build not started** card: the message names the file and its folder and says to remove it, then
build again. The file is never skipped or removed for you. The
build log says how many captures it translates (`CODE_CAPTURES:`), and the package's cache metadata in
`package.json` and `build-report.json` records the count as `codegen_options.code_captures`, which a
build without captures leaves out. `nk_cli.py bringup` uses the same folder and the same check,
on every round. Before the cache check, the build writes the checked set in name order to a private
UTF-8 list, one absolute file path per line. Make passes `--code-capture-list=<file>` to the translator.
The cache key is the same as for one `--code-capture=<file>` per piece. A new piece waits for the
next build. The build also copies the merged seed file into its work folder for `--miss-seeds`.
When a launch stops at a capture
the build did not translate, it builds and launches again, up to `--capture-rounds N` rounds
(default 4, at most 16). The report's `code_capture` field and the summary list every round. It
gives counts and outcomes, never capture names. A title whose folder holds no capture and whose run
writes none takes one round, and its report has no `code_capture` field. Three named stops exit
non-zero:

- `BRINGUP_CAPTURE_BOUND: <n> rounds reached; last capture <file>`: the last round still stopped at
  a new capture. Raise `--capture-rounds`.
- `BRINGUP_CAPTURE_NOT_BOUND`: the run stopped at a capture its own build translated. The
  translation did not bind, because memory did not hold the captured words when the game called
  them, so another round would build the same thing.
- `BRINGUP_CAPTURE_MISSING`: the run named a capture the folder does not hold.

**Data withdrawn from a fixed-address image.** An image without relocation evidence (an overlay
or an executable loaded at a fixed address) can keep data in its code section, and codegen withdraws
the seeds whose generated bodies would hold a word that no instruction has, and takes the words
proven non-code (every path from each runs into such a word) out of the executable spans
([`ARCHITECTURE.md`](ARCHITECTURE.md#codegen-internals)). Codegen prints one line per such image,
`codegen: <image>: withdrew N seeds as non-code, W words proven non-code, S executable spans left
(no relocation evidence; first reserved word: <class> (count), ...)`, where the image is
the module's name, `executable`, or an `--extra-elf` file's name, and each class (a reserved
opcode, SPECIAL function or REGIMM `rt`, or a branch with a nonzero `rt`) counts the withdrawals
whose lowest reserved word is of it. A dispatch into a module's withdrawn span stops with
`NON_CODE_WITHDRAWN: 0x... is <module>@0x..., in a span the build withdrew as non-code`. In the
executable the withdrawn words leave its executable spans, so a dispatch there stops as not
executable at that address, without the module line. Either way the game called into those words, so
the withdrawal was wrong: report it as a translator bug with the address and the image, not as a
missing function. A build that stops with `NON_CODE_TRANSLATED` is the same kind of bug, found
before the run: a generated body owns a word the analysis withdrew. A withdrawn address whose
words are not proven non-code stays executable: a call there runs on the interpreter floor.

Codegen time on such an image stays high when its data holds many seeds whose bodies reach one
another by conditional branches: each such body is clean when split at the next seed, so each
seed is kept as an entry (the rule never takes a body that could translate), and code generation
then walks each one's unsplit body through the same shared region and stubs it. On one title's
overlay, 2,283 entries stay stubs and the package's codegen takes about 2,000 s (one reading),
against 5,644 stubs and 9,698 s without the withdrawal. Remembering a failed walk across entries in codegen is the open follow-up; until
then the time is the cost of the conservative rule, not a hang.

`interp_time_share` is a time share. It overstates the interpreter's share of instructions, because the
interpreter is slower per instruction. The exact instruction share needs a
`PERF_AOT_INSTRUCTIONS=1` build. Time is charged to the tier that is running. A
dispatch reads the clock only when the tier changes, and a guest thread's tier is saved across
scheduler switches. HLE work called from AOT code counts as AOT time.

The counters only count: no guest state, return value or control flow depends on them. Cost,
measured with a micro-benchmark linked against `perf.c` at the default `-O0` (Ryzen 9 5900X, 5 runs):

| Operation | Added cost |
| --- | --- |
| AOT dispatch, tier unchanged | 1.5 to 2.0 ns |
| interpreter entry plus exit (two tier switches, entry-point set) | 74 to 80 ns |
| scheduler slice begin plus end | 66 to 70 ns |

A title that dispatches a million computed transfers a second pays about 2 ms a second (0.2%). On a
full title route, measured with the #282 method, the cost is not distinguishable from noise at 15 runs
(wall-time 95% interval [-0.65, +2.71] s on a 52 s route; see "Measured overhead of the perf counters").

## VBLANK delivery ledger (is the guest told about too many vblanks?)

A game runs fast if the runtime hands the guest more VBLANK episodes than the
60000/1001 Hz display source produced, so the pacing question is answered over the
WHOLE run, from the two artifacts a `Benchmark` run already writes:

```powershell
python tools/vblank_ledger.py --perf logs/perf.csv --stderr logs/stderr_run.log
```

```text
VBLANK_CHECK: presenting INFO presenting_s=3454 wall_s=3457.723 source_periods=207256.1 delivered=207248
VBLANK_CHECK: rate PASS ratio=0.99992 band=[0.99500,1.00500] excess_episodes=-16 ... per_second_delivered={59: 617, 60: 2209, 61: 623}
VBLANK_CHECK: identity PASS owed=205096 coalesced=7 delivered=205102 dropped=0 in_flight=1 residual=1 late_owed=84207 late_delivered=84206
VBLANK_CHECK: masked PASS coalesced=7 masked_periods=11 credit=-4 in_flight=1
VBLANK_AUDIT: verdict=PASS checks=3 failures=0
```

- `rate` divides delivered episodes by the source periods that elapsed
  (`presenting wall seconds` x 60000/1001) and fails in BOTH directions, naming the
  excess or deficit in episodes and in Hz. A ratio below 1 with `dropped=0` is
  latency, not loss: `identity`'s `in_flight` residual is what the source still owes.
- `identity` is the runtime's own ledger (`PERF_ATTRIB vblank_owed`):
  `owed + coalesced == delivered + dropped + in_flight`. A mismatch is a bookkeeping
  bug and is reported as one, not absorbed into a rate.
- `masked` compares the episodes credited to masked windows
  (`coalesced`) with the periods that actually elapsed with interrupts clear
  (`PERF_ATTRIB vblank_late ... masked_periods=`). A credit beyond the in-flight
  residual is a masked window counted twice; the hardware probe measured `+1` for a
  window however many periods it covered (`docs/ARCHITECTURE.md`).
- `presenting` is `INFO`: it names the window the rate is judged over and is not a
  check, so a run that presented frames but could judge neither the rate nor the
  ledger is still `NOT_RUN`.
- A missing ledger is `SKIP` with its reason, and a run where nothing could be
  judged is `NOT_RUN` with a non-zero exit: an absent artifact is not a pass.

Do not read the run's rate from the per-second `vblank_hz` column. A second holds 59,
60 or 61 episodes, so its ratio is quantised -- 60 episodes in a 1.0005 s interval
reads 59.94 Hz while 61 in the same interval reads 60.94 Hz. Averaging those ratios
over a run, or selecting the best-looking seconds, reports a rate the run never
delivered: one 60-minute idle soak measured `delivered/wall = 0.99996` (207248
episodes over 3457.7 s, `dropped=0`, `in_flight=1`) while the best 30 of its seconds
averaged 61.43 Hz. The 61-episode seconds are real and expected: the runtime
delivers a preserved backlog as a burst when a service point finally arrives, which
`per_second_delivered=` prints so a catch-up is visible as a count rather than as a
faster game.

## Debug Categories (SR_DEBUG bitmask)

The `SR_DEBUG` environment variable accepts a hex bitmask to enable multiple categories at once:

| Bit | Hex | Category | Description |
| ----- | ------ | ---------- | ------------- |
| 0 | 0x01 | `SR_DBG_MEM` | Memory access logging (out-of-range, watches) |
| 1 | 0x02 | `SR_DBG_HLE` | HLE syscall dispatch tracing |
| 2 | 0x04 | `SR_DBG_SCHED` | Thread scheduling events |
| 3 | 0x08 | `SR_DBG_GE` | GE command processing |
| 4 | 0x10 | `SR_DBG_INPUT` | Input state changes |
| 5 | 0x20 | `SR_DBG_FS` | Filesystem / I/O operations |
| 6 | 0x40 | `SR_DBG_VIDEO` | Display, framebuffer, vblank |
| 7 | 0x80 | `SR_DBG_MISC` | Everything else (fonts, callbacks, etc.) |

**Examples:**

- `SR_DEBUG=0xFF` — All categories
- `SR_DEBUG=0x03` — Memory + HLE
- `SR_DEBUG=0x0D` — Memory + Sched + GE
- `SR_DEBUG=0x02` — HLE only

## Legacy Environment Variables

Individual `SR_*` variables still work for backward compatibility. When `SR_DEBUG` is not set, these are checked and mapped to categories:

### Memory & Access (→ SR_DBG_MEM)

| Variable | Description |
| ---------- | ------------- |
| `SR_OORLOG=1` | Log out-of-range memory accesses |
| `SR_BREAKLOG=1` | Log sr_break() calls |

### HLE & Syscalls (→ SR_DBG_HLE)

| Variable | Description |
| ---------- | ------------- |
| `SR_HLELOG=1` | Trace HLE syscall dispatch |
| `SR_NIDLOG=1` | Log NID lookups |

`SR_NIDLOG=1` writes one line per syscall to `nidseq_mine.txt` in the run
directory, NID first: `0x<nid> <uid> <vblank>` (e.g. `0x780f88d1 0x105 123`).
The NID is always the first whitespace-separated token so simple `awk '{print
$1}'` extraction keeps working; consumers that only need the call sequence
should ignore the trailing uid/vblank columns.

#### The `HLE` lines on stderr

A run writes a few `HLE ...` lines to stderr whatever `SR_DEBUG` says; no `SR_*` switch turns them on. They
tell you how far to trust a result. All of them come from `src/rt/hle.c`, and `<name>`, `<nid>` and `<code>` below
stand for the import's name, its NID and a result code. Only the last two stop the run; the others are
observations.

| Line (exact text) | Where | Meaning and next step |
| --- | --- | --- |
| `HLE: unverified: <name> (NID 0x<nid>) has no recorded evidence (docs/HLE_COVERAGE.md)` | `hle_note_unverified()` (`src/rt/hle.c`) | Once per NID, just before its handler first runs. The handler exists, but no test records evidence for it. The line changes no result. Look the NID up in [`HLE_COVERAGE.md`](HLE_COVERAGE.md) before you trust what the handler returned. |
| `HLE: controlled refusal: <name> (NID 0x<nid>) returned 0x<code>; in the works (#341)` | `hle_note_unsupported()` (`src/rt/hle.c`) | Once per NID. The handler is registered only to answer a fixed error code (`0x8...`), because the function is not modelled yet. The game gets that error, not an invented success. Find the handler with the "Find an HLE handler" recipe in [Quick recipes](#quick-recipes). |
| `HLE: compatibility exception: <name> (NID 0x<nid>) keeps result 0; semantics in the works (<issue>)` | `hle_note_success_exception()` (`src/rt/hle.c`) | Once per NID, after the handler ran. The handler returns 0 so the game can go on, but the real semantics are not modelled; `<issue>` is the tracking issue. If the game misbehaves near this call, start from that issue. |
| `HLE unimplemented summary: <name> (NID 0x<nid>) -> 0x<code>; in the works (#341)` or `HLE unimplemented summary: <name> (NID 0x<nid>) kept compatibility result 0; in the works (<issue>)` | `hle_unsupported_summary()` (`src/rt/hle.c`), registered by `hle_register_unsupported_summary()` | Printed once at process exit (registered with `atexit`), one line for each NID that earlier printed a controlled refusal or a compatibility exception. It is the same information gathered at the end of the log. A run that ends with `_Exit`, such as the stop below, does not print it. |
| `UNSUPPORTED_IMPORT: <name> <detail>; the run stops here` | `hle_unmodelled_stop()` (`src/rt/hle.c`) | A handler met an argument shape the runtime does not model. Only an infrastructure import (sceNet except sceNetAdhoc, sceHttp or sceSsl) adds (#4323). Under the scheduler the run exits with code 7 and the player shows an `unsupported-import-<name>` stop card. See `UNSUPPORTED_IMPORT` in [`FAILURE_CODES.md`](FAILURE_CODES.md). Fix or model the case; do not work around the stop. |
| `HLE: unimplemented nid 0x<nid> (<name>) (thread uid 0x<uid>)`, then an indented line `-> add a handler in its subsystem's src/rt/hle_<subsystem>.c: sr_hle_register(0x<nid>u, "<regname>", h_...);` | `sr_syscall()` (`src/rt/hle.c`) | The game called an import with no handler at all. Both names come from the NID name table; for a NID not in it, `<name>` is `unknown` and `<regname>` is `sceUnknown`. The run stops: exit code 7 under the scheduler, an HLE-miss stop otherwise. Add a handler, or an unsupported registration, for that NID. |
| `PRX_IMPORT_UNLINKED: <name> (0x<nid>) answers 0x8002013a: ...` | `unlinked_import_answers()` (`src/rt/hle.c`) | The game called into a module that was unloaded because its `module_start` returned something other than 0. The call answers as an unlinked import does on a PSP, and the run goes on. Said once for each import. |

Two more lines come from registration and mean a build problem, not a game problem:
`HLE: duplicate NID 0x<nid> (<name>) rejected; first was <name>` (`sr_hle_register_entry()` in
`src/rt/hle.c`) and `HLE: invalid unsupported result 0x<code> for <name> (NID 0x<nid>)`
(`sr_hle_register_unsupported()` in `src/rt/hle.c`; an unsupported result must have its top bit
set). Both are printed while handlers register; the second registration is dropped.

`SR_HLELOG=1` adds the per-call `HLE: calling <name> (0x<nid>) from 0x<uid>` lines (`sr_syscall()` in
`src/rt/hle.c`). The
coverage classes, such as `unverified` and `synthetic`, are defined in [`HLE_COVERAGE.md`](HLE_COVERAGE.md).

### Thread Scheduling (→ SR_DBG_SCHED)

| Variable | Description |
| ---------- | ------------- |
| `SR_THLOG=1` | Trace thread create/start/exit |
| `SR_BLOCKLOG=1` | Log thread blocking events |

### GE & Graphics (→ SR_DBG_GE)

| Variable | Description |
| ---------- | ------------- |
| `SR_GELOG=1` | Log GE command processing |
| `SR_GEWATCH=1` | Interleave GE present with GELIST lines |
| `SR_GEWATCH_AFTER=N` | Start GE watch after frame N |
| `SR_GEMATW=1` | Log GE matrix writes |
| `SR_NO2DZ=1` | Disable 2D Z-buffer |
| `SR_GPU_STATS=1` | Emit bounded Vulkan submission/batch/texture/snapshot counters without per-submit logging, and a `GEGPU_FALLBACK present` line for each accepted present that handed primitives to the software rasterizer: the primitives the GPU drew and, by reason, those it handed over and their readbacks (#2151), and the color test's by cause (`color_test_cause`, #3283). Once the renderer copied a depth buffer back to guest VRAM, a `GEGPU depth readbacks` line counts the copies by cause: a load or store outside a display list (`cpu-load`, `cpu-store`), an access of the display list's own (`ge-read`, `ge-write`), each by the size of the access, a slot taken by another depth buffer (`evict`), a capture (`flush`), the rest of a buffer an access took only some rows of (`rest`) and the software rasterizer (`fallback`) (#3322). At shutdown, `GEGPU_FALLBACK_SUMMARY` lists cumulative software primitives, readbacks, and estimated cost by reason and color-test cause, highest cost first in each group. It also gives the totals for refused fallbacks, failed targets, and draws past VRAM. `SR_GPU_STATS=2` adds a `GEGPU texcache` line: how often a PSP could show old texels where the renderer shows new ones (#5676, #3311). It counts the textured primitive commands (`prims`), those with a texel that the PSP's texture cache would still hold (`held`), those of them whose texel was rewritten since in main RAM (`old_ram`) or drawn, copied or written over in VRAM (`old_vram`), those of the two kinds that only a triangle's box of texels brought in and that the triangle may not have read (`unsure`), the `TEXFLUSH` commands, and the texture bytes the renderer compared with main RAM (`compared_bytes`), all since the start, with the presented frames to divide by (`frames`). The first 16 such textures are named. The cache is modelled from `PSP-GE-TEXCACHE-001`; the counts are upper bounds, change no picture, and slow the game down, so leave them off when you measure speed |
| `SR_GPU_TIMESTAMPS=1` | Measure GPU time with Vulkan timestamp queries: each GE command buffer split by op kind (render batch, snapshot copy, upload, readback, other), printed as a `GEGPU_TS` line every 60 presents and a `GEGPU_TS_TOTAL` line at exit, and the presentation blit; with `SR_PERF_FRAMES` the times also fill the `gpu_*` columns. An op on the interlock destination-read path (#2109) takes no snapshot copy, and its time counts as render batch. Ops overlap on the GPU, so the split is an attribution and the sum is the whole execution span. It changes no rendering, guest memory or wait |
| `SR_GPU_TWIN_COLOR=1\|native\|0\|off` | Developer override of the launch line's `twin` key (the player's "Full 32-bit colour", #2050), for the Vulkan and the software renderer. It wins whenever it is set, so it overrides the player's setting: `1` turns on full 32-bit colour without dither (also when the player left it off), `native` keeps the authentic colour (for identity checks), `0` and `off` turn off a twin the line asked for (the Ace report names `twin` unavailable: SR_GPU_TWIN_COLOR overrides it); unset or empty leaves the choice to the line. Ace Mode only. Any other value is refused. Guest VRAM is unchanged ([ENHANCEMENT_CONTRACT.md 10.11](ENHANCEMENT_CONTRACT.md#1011-full-32-bit-colour-the-host-twin)). Prints `TWIN:` lines at start and exit |
| `SR_GPU_TWIN_CAPTURE=authentic` | With the twin on, present and capture the authentic image instead of the twin |
| `SR_GPU_TWIN_DUMP=PREFIX` | `gpu-coherence-selftest` twin-scene: write each shown image as `PREFIX_t<n>_s<scale>.raw` (RGBA) |
| `SR_GPU_LIVE_SCALE_REF=PATH` | `gpu-coherence-selftest` live-scale cases: `live-scale-ref` writes `PATH.sN` at each fixed render scale N, and `live-scale` checks its changes of scale against them (the harness's `--live-scale-ref`) |
| `SR_GPU_DEPTH_REF=PATH` | `gpu-coherence-selftest` host-depth case: a run without `depth=32` writes this reference (its depth readback hash), a `depth=32` run at the same scale checks against it (the harness's `--depth-ref`) |
| `SR_GPU_SSAA_REF=PATH` | `gpu-coherence-selftest` ssaa-edge case: a run without supersampling writes this reference (its guest VRAM hash), a supersampled run at the same scale checks against it (the harness's `--ssaa-ref`) |
| `SR_GPU_TWIN_REF=PATH` | `gpu-coherence-selftest` twin cases: a twin-off run writes this reference, a twin-on run at the same scale checks against it (the harness's `--twin-ref`) |
| `SR_GPU_SOFT_SHADOW_REF=PATH` | `gpu-coherence-selftest` soft-shadow case: the run without the `shadow` key writes this reference (its stock and part-off frames' hashes), the runs with it at the same scale and xBRZ factor check against it (the harness's `--soft-ref`) |
| `SR_ACE_SHADOW_CANDIDATES=1` | With soft shadows on (`shadow=soft`) and a declaration in force, the Vulkan GE renderer prints `SOFT_SHADOW: candidate <w>x<h> digest=<hex>` once for each distinct texture its match rule hashes, so a package author can find the `texture_digest` of a title's shadow texture; exactly `1`, any other value lists nothing. It prints sizes and keyed digests, never texels, and changes nothing the guest observes ([ENHANCEMENT_CONTRACT.md 10.23](ENHANCEMENT_CONTRACT.md#1023-soft-shadows)) |
| `SR_GEDUMP=1` | Per-primitive `GE PRIM` lines (through and transform), bounded to the first ~40 |
| `SR_GE_ENQUEUE_TRACE=1` | Trace GE enqueue/stall-update provenance without enabling the broader GE dump |
| `SR_GE_ENQUEUE_TRACE_WINDOWS=a-b[,c-d]` | Restrict enqueue trace output to up to eight inclusive vblank ranges; malformed ranges fail closed |
| `SR_GESTAT=1` | 60-vblank stat windows: `GESTAT` totals, `GE3D` distinct 3D draw signatures, `ASHADE`/`ACLUT` alpha-test-failure decode, and with `SR_GPU_GE=1 SR_GPU_TNL=1`, from the first window after a transform-mode triangle draw, a `GESTAT-TNL f=N taken=N cpu=N: clear=N flat=N diagnostic=N texgen=N matrix=N viewport=N texcoord=N fog=N light=N alloc=N vertex=N clip=N backend=N` line: the window's transform-mode triangle draws the GPU T&L route took (`taken=`) and, per reason, why each other one kept ge.c's T&L (`cpu=`, which the reasons sum to). A window closes on the first delivered vblank at or past each multiple of 60 and `f=` names that vblank, which is later than the multiple (61, not 60) when VCOUNT stepped over it on a busy host; read the label with `tools/ge_stat_windows.py` instead of matching `f=60` |
| `SR_RTRACE=1` | Exhaustive render trace: one `TRIDRW` line per 3D draw with the complete GE state (render target `fbp`/`zbp`, texture address/format/`bufw`/swizzle, texture function, blend, alpha test, cull, scissor, viewport), plus per-triangle `TRIDEC` lines |
| `SR_RTRACE_FRAMES=N` | Frames traced per stat window (default 2) |
| `SR_TEXDUMP=1` | Write each distinct sampled texture from transform- or through-mode draws once as `tex_ADDR_fF_WxH.ppm` decoded through the real sampler (swizzle + CLUT), and log its CLUT address/format. First 32 distinct addresses per run |
| `SR_TEXDUMP_AFTER=N` | Defer texture dumping until GE frame `N`, preserving the fixed distinct-texture budget for a late deterministic scene |
| `SR_GE_TRANSITION_TRACE=PATH` | Narrow one-frame-corruption harness (issue #69): one JSONL record per weighted `PRIM` draw with frame/draw ordinal, list id, command address, bone/world/view/proj matrices as both last guest writes and draw-time state, `non_finite` (non-finite values among the four effective matrices, so the record names what the GE drops), decoded `VTYPE`, bases/count/prim, render target, bound texture, and stable `draw_id`. `1` selects `logs/ge_transition_trace.jsonl`. Off by default; zero cost when off. Diff offline with `python tools/ge_transition_diff.py TRACE --frames GOOD:BAD`. A non-finite matrix entry is emitted as JSON `null` (printf's `-nan(ind)` is not JSON) and the diff flags it on its own line as `NON_FINITE in bone_written[0..35]` Also one `{"kind":"late_write"}` record per weighted draw whose vertex or index bytes changed between the draw and the next present, `sceGeDrawSync` wait or completed `sceGeListSync` (the runtime reads those bytes at enqueue, earlier than the console's GE would): `vertex_span`/`index_span`, both hashes, `check` and `check_vblank`; mirrored as a `GE_LATE_WRITE` stderr line. A late write is a candidate cause, not proof. |
| `SR_NAN_TRAP_LIMIT=N` | Report limit for the `SR_NAN_TRAP` build option below (default 20; `0` silences it). Only has an effect in a package built with `make NAN_TRAP=1` |
| `SR_NAN_TRAP_CONTEXT=1` | After each `NAN_TRAP` line, a `NAN_TRAP_CTX` line with `ra`, `v0`, `a0`..`a3`, `t0`, `s0`, `s1` and `f12`, then one line per readable 16-byte span behind `v0` and `a0`..`a3` (four floats), so an origin instruction's inputs in guest memory can be read without editing generated code. Same build requirement as the limit. |

### Which movie stores skip the renderer? (#6293)

With `SR_GPU_STATS=1`, the `GEGPU stores` line counts aligned VRAM words that skipped both write hooks
(`direct_words`). A `clean` page has no cached texture. On a `quiet` page all cached textures are already
invalid. Neither kind can take the shortcut while a colour or depth buffer covers the page, a draw is
queued, or Ace is on. The first store after a texture upload checks the page again. `scan_skipped` counts
write notices that reached the renderer but skipped its texture scan, including bulk writes.

For the device comparison, repeat the opening movie of Hot Shots Tennis: Get a Grip on the Retroid
Pocket Duo at Authentic 1x without input. Use three 15-second starts with logging off. Compare main
thread time in the VRAM helpers per second with the original 340 ms. The target is at most 170 ms.

### Does a title enable mipmapping? (issue #1373)

The GE prints one line, with no environment variable, at the first textured draw made with mip
sampling enabled: a mip filter bit in `TEXFILTER` and a highest level above 0 in `TEXMODE`. It
covers every route that textures (PRIM, BEZIER and SPLINE patches, and immediate vertices):

```text
GE mip: first draw with mip sampling enabled at frame 412, highest level 3, filter 0x6, level mode 0, bias 0/16 (#1373)
```

The line says mip sampling is enabled, not that a level above 0 was picked: a constant level 0 or a
magnified draw counts too. No such line in a run means no textured draw had mip sampling enabled, so
mip levels cannot be the cause of a defect seen in that run. A line means mipmapping is enabled and
may or may not be the cause; read the draw's level mode, bias and size to tell. The line names the
first draw only; `g_ge_mip_draws` (`src/rt/recomp.h`) counts all of them for the whole run and
`g_ge_mip_lines_printed` counts the lines (0 or 1). `test_ge_texture_mip_levels` and
`test_ge_mip_use_trace_routes` check both.

### Locating the instruction that produced a NaN (issue #69)

The `SR_GE_TRANSITION_TRACE` above tells you **that** a draw's bone matrices went NaN. It cannot
tell you **which guest instruction** made them NaN, because it records state, not arithmetic.
`SR_NAN_TRAP` answers that: it is a build-time option that follows every FPU and VFPU result
write — in the generated code and in the AOT-gap interpreter alike — with a check that reports the
first few instructions whose result went non-finite **from operands that were all finite**:

```text
NAN_TRAP pc=0x00001234 op=div.s dst=f7 vbl=1180 in=[0,0] out=[nan]
NAN_TRAP pc=0x088a1f2c op=vdiv.s dst=v13 vbl=1180 in=[0,4.5,0,4.5] out=[nan,1,0,1]
```

It is a diagnostic, never a semantic gate: no result changes on any path, and a NaN that is only
*propagated* (every later instruction in a long chain) is not reported, so the report names the
origin rather than the last echo.

`vbl=` is the guest VBLANK count, the same counter the `SR_GE_TRANSITION_TRACE` records stamp as
their `frame`, so a trap line and the draw that showed its effect sit in one frame without
inference. It is read from the mirror the runtime hands to the GE each vblank, so a report produced
inside a vblank handler carries the frame it is about to be drawn in.

`in=` lists **every operand the instruction consumed**, in operand order, which is what makes a
report readable lane by lane:

| Form | `in=` order |
| --- | --- |
| scalar FPU (`add.s`, `div.s`, …) | its source registers |
| lane forms (`vadd`, `vdot`, `vmin`, `vocp`, …) | first source vector, then second |
| `vmmul` | S rows (`side`×`side`), then T rows (`side`×`side`) |
| `vtfm`/`vhtfm` | matrix lanes (`side`×`side`, row-major), then the vector lanes it multiplies by |

A form that reported only part of its operands would classify a propagation as an origin: a `vtfm`
whose vector lane already carried a NaN used to be reported as the instruction that made it, and
the vector was not in the record at all. With every operand listed, that `vtfm` is silent and the
real origin (the instruction that made the vector lane NaN) is the one that reports.

One run with both diagnostics therefore carries both ends of the corruption: the `NAN_TRAP` line
names the instruction, and the trace record with the same `frame`/`vbl` and a non-zero `non_finite`
names the draw it reached.

Rebuild the package with the trap, play to the corruption, and read the first `NAN_TRAP` lines:

```powershell
# 1. Build with both halves of the option (codegen --nan-trap and -DSR_NAN_TRAP).
#    The Make variable is inherited by the manager's make invocation, and it is
#    carried into the codegen and recompiler profile hashes, so this regenerates
#    instead of reusing untrapped objects.
$env:NAN_TRAP = "1"
.\tools\nk_manager.ps1 -Action BuildFull

# 2. Play by hand to the corrupted model, capturing stderr. From another shell:
Get-Content -Wait logs\nan_trap.txt | Select-String '^NAN_TRAP '

# 3. Raise or lower the report budget if the first 20 are not the interesting ones.
$env:SR_NAN_TRAP_LIMIT = "200"

# 4. Back to an ordinary build afterwards.
Remove-Item Env:NAN_TRAP -ErrorAction SilentlyContinue
.\tools\nk_manager.ps1 -Action BuildFull
```

Driving the player directly works the same way — `NAN_TRAP` is an ordinary Make input:

```powershell
mingw32-make all NAN_TRAP=1          # adds --nan-trap and -DSR_NAN_TRAP together
```

> [!IMPORTANT]
> **`make NAN_TRAP=1` turns on both halves at once, and both are needed.** `--nan-trap` makes
> `tools/codegen.py` emit the checks; `-DSR_NAN_TRAP` makes those checks live. Setting only one
> produces a build that looks correct and reports nothing. With the option off, codegen emits no
> check statement at all, so the generated C is byte-identical to a pre-trap build, and every
> `SR_NAN_TRAP_*` macro expands to `((void)0)` — an untrapped object is byte-identical with and
> without `-DSR_NAN_TRAP` (proved by `tools/test_codegen_nan_trap.py`).

Coverage boundary: every FPU result write and every VFPU *value-producing* lane form is checked —
`add.s`/`sub.s`/`mul.s`/`div.s`/`sqrt.s`/`abs.s`/`mov.s`/`neg.s`, `vadd/vsub/vmul/vdiv`, `vdot`,
`vhdp`, `vcrs`, `vscl`, `vmin`/`vmax`, `vscmp`/`vsge`/`vslt`, `vcmov`/`vcmovt`/`vcmovf`, `vocp`, the VV2Op scalar set and
the transcendental set (`vrcp`/`vrsqrt`/`vsin`/`vcos`/`vexp2`/`vlog2`/`vsqrt`/`vasin`), `vmmul`,
`vtfm`, `vmscl`, `vcrsp`/`vqmul`, and `vrot`. Not checked, by construction: constant broadcasts
(`viim`/`vfim`/`vcst`/`vzero`/`vone`/`vidt`/`vmidt`/`vmzero`/`vmone`, which have no operand to be
non-finite relative to), the integer reinterpretations (`vs2i`/`vi2uc`/`vi2c`/`vi2us`/`vi2s`/
`vf2i*`, which write integer words), `vi2f` (a signed 32-bit integer always widens to a finite
float32), the `lv`/`sv` memory forms (guest data, not a computed result), and the raw per-element
`v[]` row copies of `VFPUMatrix1` (`vmmov`/`vmscl` rows, which move an existing lane).

With the flight recorder armed and its `fault` class enabled (`SR_FLIGHT=fault,...;N`), each printed
origin is also one `nan-origin` event (bundle kind 30, issue #320). It records the guest pc, the domain
(FPU or VFPU), the result (NaN, +Inf or -Inf), the destination register, the lane (the first non-finite
word of the reported output) and the VBLANK count. It follows the same `SR_NAN_TRAP_LIMIT` budget as the
printed line and never triggers the recorder, so the run continues. `tools/flight_diff.py` localises the
first one against a clean run. With the recorder disarmed the report is unchanged and nothing is recorded.

> [!IMPORTANT]
> **`SR_RTRACE` re-arms only when `SR_GESTAT` is also set.** Its per-window frame budget is reset
> inside the `SR_GESTAT` 60-frame window block in `ge_set_frame()`. With `SR_RTRACE=1` alone you get
> `TRIDRW` lines for the first `SR_RTRACE_FRAMES` transform-mode frames of the **whole run** — which
> during boot means you capture the logo screens and nothing else. Always pair them:
> `SR_GESTAT=1 SR_RTRACE=1 SR_RTRACE_FRAMES=1`.
>
> Note also that `SR_TEXDUMP`'s 32-address budget is per **run**, not per window. On a long route,
> pair it with `SR_TEXDUMP_AFTER` so boot textures cannot consume that budget. Generated texture
> and alpha images are private runtime artifacts and must not be committed.

`SR_GE_ENQUEUE_TRACE` is intended for a narrow renderer-independent submission check. Each record
contains the vblank, operation, thread UID, `$ra`-derived callsite, list/stall/callback values, and
the last HLE and guest callback observed on that thread. A paired result record reports whether the
list was deferred, stalled, completed, or missing, plus the completed list's command signature,
primitive count, backend-independent `through`/`transform` command-vertex-sprite tuples, and write
counters. Pair it with
`SR_GE_ENQUEUE_TRACE_WINDOWS`, for example `8200-8300,34800-35200`, on long deterministic routes.
The diagnostic does not skip guest work or change GE execution.

For an empty `RET` (#6327), use `SR_GE_ENQUEUE_TRACE=1` with `SR_GELOG=walk` on a short private run.
The walk logs each command address and word with the hardware and SIGNAL call depths before it runs.
Match the queued address in the stop to the enqueue and follow the walk across stall updates.
The run address can be a resume point. What a PSP does at an empty `RET` is unknown, so it still stops.
Keep the log private.

### Input (→ SR_DBG_INPUT)

| Variable | Description |
| ---------- | ------------- |
| `SR_INLOG=1` | Log each change of the pad state the guest is handed, buttons and left stick (`ctrl_latch:` lines, the input of `tools/padscript_from_log.py`); every analog move prints a line, so a live-pad session logs a lot |
| `SR_PAD=HEX` | Override pad state (hex buttons) |
| `SR_PADPERIOD=N` | Automatic pad-pulse period in vblanks (default 240) |
| `SR_PADWIDTH=N` | Automatic pad-pulse width in vblanks (default 4); each pulse is held until the guest has read it (see [Scripted input is delivered in guest time](#scripted-input-is-delivered-in-guest-time)) |
| `SR_PADSTART=N` | Pad override start frame |
| `SR_PADSCRIPT=FILE` | Scripted pad input: a state-qualified route program, or the legacy `frame hexmask width [lx ly]` table |
| `SR_PADSCRIPT_READ_BUDGET=N` | Vblanks a scripted press may wait for the guest to read it before the run fails (default 1800; a press whose width is in guest reads may wait for all of them); not a whole number >= 1 refuses the script |
| `SR_OSK_SCRIPT=FILE` | Scripted on-screen-keyboard answers, one per input field in order (`CANCEL` answers that field as cancelled) |
| `SR_OSK_TEXT=TEXT` | Answer every on-screen-keyboard field with the same text |
| `SR_DIALOG_UI=0\|1` | The message dialog and the savedata list in the game window: `0` never shows them (each is answered at once), `1` shows them in a hidden or scripted run too, where a pad script answers them ([below](#the-message-dialog-and-the-save-list-in-the-game-window)) |
| `SR_NOINPUT=1` | Disable the automatic START pulse; live and scripted input still work |
| `SR_ROUTE_LEARN=1` | Print the route signature of every sampled and captured frame (`ROUTE_SIG v=<n> <hex>`) |
| `SR_ROUTE_NO_EXIT=1` | Do not terminate on a route failure (executable regression tests only) |

`SR_PADSCRIPT` is the preferred way to make a visual route repeatable. Prefer a
**route program** (below) for anything that has to be trusted as evidence; the
legacy numeric table is still accepted unchanged for existing routes, and its
parser accepts numeric rows only, so do not put headings in such a file.
To turn a recorded run into a replay:

```powershell
$env:SR_INLOG = "1"
.\tools\nk_manager.ps1 -TitleManifest assets/titles/hst-ucus98701.json -GameName hst -Action Run -Profile Standard
python tools/padscript_from_log.py logs/stderr_run.log `
  --minimum-width 8 --output logs/route.pad
$env:SR_PADSCRIPT = (Resolve-Path logs/route.pad).Path
$env:SR_NOINPUT = "1"
.\tools\nk_manager.ps1 -TitleManifest assets/titles/hst-ucus98701.json -GameName hst -Action Run -Profile Standard
```

The converter expands shorter presses so a replay holds each press for as many
vblanks as a person would. A one-vblank pulse can no longer fall between the
game's controller reads, because scripted input waits for a read (below). An
expanded press stops where the next row starts (a vblank earlier for the same
button), so it never replays a chord or merges two presses the recording did not
hold. Use `--minimum-width 1` only when an exact-width replay is required.

The left stick is recorded with the buttons. Each `ctrl_latch:` line carries the
stick the guest was handed (`lx=`, `ly=`; a title in digital mode reads 128, 128),
and a row whose stick is off centre gets two more columns, `<frame> <hexmask>
<width> <lx> <ly>`, which the replay holds for that row's width. Where rows
overlap, the stick of the row that started last holds. A sweep of the stick passes
through a new position every vblank; positions held for fewer than
`--stick-min-width` vblanks (default 4) are folded into the next position, so the
table keeps the positions the stick stayed at. Use `--stick-min-width 1` to keep
every recorded position. A table is refused at load past 4096 rows; a long
analog session that passes it needs a larger `--stick-min-width`, or to be
recorded in parts.

A replayed stick is therefore approximate, not a sample-for-sample copy:

- A position held for fewer than `--stick-min-width` vblanks is not replayed; the
  stick moves to the next position that many vblanks early.
- A short press is expanded to `--minimum-width`, and the stick it was pressed
  with is held for the expanded width as well, up to 8 vblanks by default, unless
  a later row holds the stick somewhere else.
- A row with a stick and no button is a press: the replay holds it until the
  guest has read it, as it holds a button.

Rows without a stick replay exactly as they did before stick columns existed. With
`SR_INLOG=1`, every change of an analog stick prints a line, so a session with a
live pad writes a large log: a stick at rest that wobbles by one step prints a
line each time it moves.

### Scripted input is delivered in guest time

Every scripted input source uses the same delivery rule (`src/rt/scripted_input.h`): the
legacy `SR_PADSCRIPT` table, the route program's `PRESS`, `DELAY`, `PRESS_UNTIL` and
`PRESS_WHILE`, and the automatic START pulse. A script is a sequence of pressed and released
stretches. Each stretch ends only when both of these hold:

- it has been latched for its authored width in controller samples (one sample per serviced
  vblank). A width written in guest reads ([below](#widths-in-guest-reads)) replaces this
  condition with the number of guest reads it asks for;
- the guest has read the controller (`sceCtrlReadBufferPositive` or
  `sceCtrlPeekBufferPositive`) and been handed a sample of it.

A stretch never starts before its authored vblank. On a host that keeps up, the guest reads
inside every window and the timing is exactly the authored timing. On a host that falls
behind, the runtime services several elapsed periods at once, with no guest code between
them. The script then stretches until the guest has seen each press and each release, and
it never shortens or skips one.

Before this rule, a press whose window one such batch stepped over was never latched. A
press shorter than the guest's frame time on a starved host was never read either. The
headless showcase smoke "missed the scripted Cross input sample" that way.

A press the guest does not read within `SR_PADSCRIPT_READ_BUDGET` vblanks (default 1800)
fails the run with `ROUTE_FAIL` naming the buttons, the step and the vblanks waited. That
covers a legacy row and a `PRESS` step. A release waits without a budget, because a guest
that is not polling cannot be pressed. So does a `PRESS_UNTIL` / `PRESS_WHILE` pulse, whose
step timeout already bounds it. A press whose width is in guest reads
([below](#widths-in-guest-reads)) has the same budget for the whole wait for its reads.
`SR_INLOG=1` adds a `ctrl_read: vcount=<n> guest read scripted <mask>` line when the guest
first reads each scripted state.

### The keyboard in the game window

On the SDL3/Vulkan presenter (the default window) the keyboard a title opens is drawn in the
game window (`src/rt/osk_overlay.c` for the state, `src/rt/osk_overlay_paint.c` for the
drawing), and a person answers it with the pad or the keyboard. On the pad the d-pad moves, Cross
types the highlighted key, Circle cancels, Start confirms, and L/R switch letter case. A physical
keyboard types every letter, digit and sign directly, whatever PSP button the controls profile gives
the key. The arrow keys move the highlight, Home and End take it to the ends of its row, Backspace
and Delete delete, Tab confirms and Esc cancels. Enter types the highlighted key when the highlight
was moved after the last typed character; otherwise it confirms. While an input method composes,
Enter, Tab and Esc do not end the entry. A key that types nothing, such as F5, presses the PSP
button it is set to. Two groups are limited, so that typing does not end the entry: Shift, Caps Lock
and Num Lock never press Cross, Circle or Start, and a keypad digit without Num Lock never presses
Circle or Start. A key held since before the keyboard opened does nothing until it is pressed again.
The field's maximum length and its inputtype (`SceUtilityOskData` at +0x10, PSPSDK layout) limit
what it accepts. While it is open the title's pad reads nothing, including the sample whose
press confirms or cancels it, and guest time keeps running. A button still held when the
keyboard closes stays out of the title's pad until it is released, so the press that closed it
never reaches the title as a new press.

A route answers the in-window keyboard with ordinary `PRESS` steps. The keyboard reads every
controller sample while it is open, as the system keyboard polls the pad on a PSP, so a press
it takes counts as read by the route. What is left of that `PRESS` after the keyboard closes does not
reach the title: give the title a `PRESS` of its own, after a `DELAY` when it is the same button (two
`PRESS` steps in a row are one hold). `SR_OSK_TEXT` and `SR_OSK_SCRIPT` are not needed for it.
`SR_WINDOW_HIDDEN=1` runs the same presenter with a hidden window, so a headless route keeps the
window's keyboard and its frame capture without a visible window. The GDI window (`SR_VIDEO=gdi`)
is made hidden too, but it draws no keyboard (it draws the message dialog and the save list, below). The GPU selftest make targets (`HIDDEN_WINDOW_TARGETS` in
`mk/selftests.mk`) and the display smoke's windowed runs use it by default, so a gate run opens no
window on the desktop; `make SR_WINDOW_HIDDEN=0 <target>`, or `SR_WINDOW_HIDDEN=0` in the
environment, shows it. The player honours it too: under `SR_WINDOW_HIDDEN=1` it opens no message box
(a refused `--launch-title`, the quit confirmation, a launcher that cannot start). It writes the box's
title and text to stderr on one `[PLAYER] DIALOG_HIDDEN` line and goes on as if the box had been
dismissed, with its Escape answer (Cancel for the quit confirmation, OK for the others), which the
line names. On Windows, Open folder opens no window either: it writes the folder on one
`[PLAYER] FOLDER_HIDDEN` line. Under the offscreen presenter, and in a hidden window that draws no keyboard,
the overlay is not drawn and no input box opens. Without a configured script, the field stays open
while the title continues.
Otherwise Windows uses its native input box when the presenter cannot draw the keyboard. On a host without
that fallback (Linux or macOS with no SDL3 keyboard), the field is declined: it ends CANCELLED with its
initial text, as when a person cancels, so the game is told no text was entered, and the run goes on.
Every declined field is named on an `OSK_HOST_UNAVAILABLE` stderr line. With a person at a window that
draws the in-game message dialog, the window also says the keyboard cannot be shown, and the keyboard
stays open until the notice is closed; otherwise no notice is shown. A recording (`SR_RECORD`) keeps
the cancel. If SDL refuses the surface or renderer after opening a keyboard, the log names the SDL
error and the next poll uses the same host rules.

### The message dialog and the save list in the game window

A game's message dialog (`sceUtilityMsgDialog`) and its savedata
list (`LISTLOAD`, `LISTSAVE`, `LISTDELETE`, `LISTALLDELETE`) are drawn in the game window. On the SDL3/Vulkan
presenter they stand over the dimmed frame
(`src/rt/msgdialog_overlay.c` and `src/rt/dialog_ui.c` for the state, `src/rt/gpu_sdl3vk/ace_ui.c`
for the drawing), and a person answers them:

- **Message dialog.** Left and Right move between Yes and No, Cross (Enter, X) confirms, and
  Circle (Esc, Z) answers No. The cursor starts on the game's default button. A dialog with OK
  alone is confirmed with Cross and cannot be cancelled. An error dialog shows `Game error 0x...`
  with the game's code. On a 708-byte parameter block, option bit `0x80` takes Circle away, so
  the person must choose a button (from PPSSPP's behaviour, not measured on a PSP). A Yes/No
  question only takes input after a frame records its message and both labels and presents
  successfully, and input from before that is discarded. A message too long for the window is
  drawn smaller, down to the size of the controls line, and then scrolls with Up, Down and the
  left stick; "More below" says that more follows, and Yes and No stay in view. Yes is taken only
  once the end was shown: until then Cross on Yes moves on. No, Circle and Cross on OK always
  answer. A question without text shows its two buttons. In a small window the readout, the notices and, last, the
  cheats marker give way to the question.
- **A still picture.** When a dialog, a list question or a keyboard field opens, its cursor or text
  changes, or it closes, the picture already there is shown again at the next VBLANK, so a game that
  shows no new picture while it waits can still be answered, and the marked button is the one Cross
  gives. A long message that scrolls and a list that a finger drags are shown again in the same way.
  A refused present is tried again at the VBLANK after.
  The repeat is no game frame: no frame count, capture or recording includes it.
- **Every dialog is shown.** The game window cannot be made smaller than 480 x 272, the size of the
  PSP's picture, at which every dialog, list and keyboard is drawn whole. Where the system gives a
  smaller window all the same (a tiling window manager, split screen), the dialogs are drawn
  smaller, down to a quarter of their size, and a long message scrolls. The UI fonts draw Latin,
  Japanese and Korean (Noto Sans KR, read when a text first needs it). A character no UI font has
  (Arabic, Hebrew, Devanagari, and about a third of the simplified and a quarter of the
  traditional Chinese characters) is shown as a box, `□`, in a message, a save's title and a list's
  rows, and stderr names it once (`DIALOG_UI: no UI font has U+...`), so the rest is read and the
  dialog answered. A mark that draws nothing (zero width, a direction mark, a variation selector)
  is left out instead.
- **The last resort: a dialog that cannot be shown.** Only when the display works and the window
  still has no room for the buttons and one line (under about 64 x 34 pixels), or a character can
  be drawn neither as itself nor as the box, is that dialog alone closed:
  a question is answered No, also where the game does not take Circle as a cancel, a save list is
  cancelled, and an OK-only dialog gets its default button. `DIALOG_UI:` on stderr gives the reason,
  and the next dialog opens as usual.
- **The GDI window.** The window used when Vulkan does not start (`SR_VIDEO=gdi`) draws the message
  dialog, the save list and its questions itself, with GDI in the system's message font, whose
  linked fonts draw every script Windows has a font for
  ([#5899](https://github.com/Jstar269/nakagawa-recomp/issues/5899)). It has the same buttons,
  cursor, scrolling and rules as the Vulkan window: the arrow keys move, Enter and X confirm, Esc
  and Z answer No or cancel, and a key held since before the dialog opened does nothing. While a
  dialog is open, Esc answers it instead of closing the window. The panel is on the window only,
  never in a capture or a recording. This window takes no controller, touch or mouse. Where the
  system's text is too large for the window (a text size of 250 % in a 480 x 272 window), the
  dialog's letters are made smaller until the question and its buttons fit. If the game asks
  before it sets a framebuffer, the window shows the question on black until the first frame.
- **Save list.** Up and Down choose a row, Cross confirms, Circle cancels the dialog. It shows up
  to six rows, fewer in a small window or under the notes at the top. Saving
  onto a row that already holds a save asks "Overwrite this save data?" first, and a delete
  chosen on the list asks "Delete this save data?"; both questions start on No. In modes 4 to 6,
  a game that gave no save list sees the one save it would act on as its only row, so that
  delete or overwrite is asked about too. The modes that are not list dialogs (`SAVE`,
  `DELETE` and the rest) show nothing and ask nothing, as before.
- **Making room (`LISTALLDELETE`, mode 7).** The list shows up to 99 saves in name order under
  `PSP/SAVEDATA` whose folder names start with the requested `gameName`. It ignores `saveNameList`.
  Each confirmed deletion refreshes the list. Deleting the last save finishes with result 0.
  Circle returns 1 and leaves earlier deletions in place. An empty list or an unattended run
  also returns 1, even with `SR_SAVEDATA_LIST_SELECT`. These results are unmeasured on PSP.
- **Touch.** On any touch screen, a tap on Yes, No or OK gives that answer, and one tap on a save
  chooses it, as a tap opens a game in the launcher; an overwrite or a delete is still asked about.
  A tap acts as the finger lifts from the thing it went down on, on the picture in the window: a
  finger that slid off, or was down before that picture, does nothing, and nor does a tap beside. A
  drag scrolls a list longer than the rows shown, and the cursor stays among the rows shown. A drag on
  the text of a message that scrolls moves it up and down, and a tap on OK or Yes moves on to its end
  before it answers. A mouse click answers nothing.
- **A choice acts on the list as it was shown.** If the game rewrites its parameter block or
  its save list while the list is open, the dialog finishes cancelled and nothing is loaded,
  saved or deleted; stderr names it. A cancel is always a cancel.

While a dialog is open the game's pad reads nothing and guest time keeps running, as under the
keyboard, and a button still held when the dialog closes stays out of the game's pad until it is
released. Esc answers the dialog instead of opening the pause menu.

A run that nobody is watching is answered at the dialog's first update, so no test or route
waits: a hidden window (`SR_WINDOW_HIDDEN`), a headless or offscreen presenter, and a run with
`SR_PADSCRIPT`, `SR_PAD`, `SR_EXIT_AT_VBLANK`, `SR_PAUSE_SCRIPT`, `SR_RECORD` or `SR_REPLAY`
set (but not `SR_RECORD` with `SR_RECORD_PLAYED=1`, a recording somebody plays). There the message dialog is answered with its
default button, `LISTLOAD` and `LISTSAVE` take the row the cursor starts on (a `LISTSAVE` over a
save keeps the replaced version: the first such copy and the newest three stay), and a `LISTDELETE` cancels unless `SR_SAVEDATA_LIST_SELECT`
names a row; one with no save list has `saveName`'s save as its one row, so it deletes that
save only when `SR_SAVEDATA_LIST_SELECT` names it
([#3473](https://github.com/Jstar269/nakagawa-recomp/issues/3473)). `SR_DIALOG_UI=1` shows the dialogs in such a run too, and a route then answers them
with ordinary `PRESS` steps; `SR_DIALOG_UI=0` never shows them. A Vulkan window that cannot make
the in-game UI (its fonts or its Vulkan pass) says so once on stderr and, in such a run, answers at
once as well.

**A system message box, when the window cannot draw.** With a person at a Vulkan window whose
in-game UI cannot be made or whose UI pass failed to draw a dialog,
the dialogs are asked in a system message box instead
([#5899](https://github.com/Jstar269/nakagawa-recomp/issues/5899)); stderr says so once
(`DIALOG_UI: ...; dialogs are asked in a system message box`). The box shows the game's words with
OK, or Yes and No; Enter is on the game's default button, and Esc or closing the box is No for a
question, also where the game takes no Circle. A save list cannot show its rows in a box: it asks
about the save its cursor starts on, under the list's heading ("Load save data", the save's title
and date, Yes and No). Yes takes that save, and an overwrite or a delete is then asked about as
usual; No cancels the list. Only the save under the cursor is offered: another row cannot be
chosen in the box. A message the window had shown only the start of is shown whole in the box, so
its Yes is taken. While the box is open the game
stands still: it is a held event pump, so guest time, waits and timers stop, the sound stops and
starts again after it, the window keeps its last picture, and stderr has the usual
`SR_PAUSE: the window system held the event pump` line. In network play the other players get
nothing from this side for as long as the box is open, as during a pause.

No box is ever opened in a run that nobody
watches, also with `SR_DIALOG_UI=1`: a hidden window, a headless or offscreen presenter, an
automated run (`SR_PADSCRIPT`, `SR_PAD`, `SR_EXIT_AT_VBLANK`, `SR_PAUSE_SCRIPT`, `SR_RECORD` without
`SR_RECORD_PLAYED=1`, `SR_REPLAY`), or a run with `SR_DETERMINISTIC_CLOCK`, `SR_GE_CAPTURE_EXIT`,
`SR_HEADLESS`, `SR_HEADLESS_ACCEPT_PRESENTED_FRAMES`, `SR_LOADSTATE`, `SR_NOINPUT`, `SR_OSK_SCRIPT`,
`SR_PERF_FRAMES`, `SR_SAVEDATA_LIST_SELECT`, `SR_SAVESTATE_AT`, `SR_VIDEOREC_START` or
`SR_WATCHDOG_EXIT` set to anything but `0`, because a box would hold such a run for ever. Those keep
the answer below. A session a person plays and records from the launcher is watched: with
`SR_RECORD` and `SR_RECORD_PLAYED=1` the deterministic clock does not count. The list is `dialog_ui_unwatched_env` in `src/rt/dialog_ui.h`, and
`tools/test_env_registry.py` holds it to the registry. It is the runtime's only message box
(`gui_dialog_box_show` in `src/rt/gui.c`; `tools/test_platform_seam.py` holds it to that). A
renderer that has stopped ends the run and asks nothing.

Where a person is there and nothing can show them the dialog (no box opens, there is no SDL
window, or the device draws none, as the Nintendo 3DS build), the current
and later Yes/No questions answer No, whatever their default button, and the log names each question
(`the window could not show the question "..."; answered NO`). A save list is cancelled, as when
the player backs out, and nothing is loaded, saved or deleted (`sceUtilitySavedata: the window could
not show the save list; cancelled`). That host fallback is unmeasured on a
PSP. OK-only dialogs keep their default answer.

To try the GDI question without Vulkan, run this in a Windows MinGW shell with SDL3 on the
compiler's search path and its DLL on `PATH`. In the visible window, wait for "Overwrite?",
press Right to move from Yes to No, then Enter. The other two runs need no input.

```sh
gcc -O2 -flto -DSR_DIALOG_UI_SELFTEST -DSR_GDI_DIALOG_SELFTEST -Isrc/rt -Isrc/core -Isrc/ui \
    tests/native/dialog_ui_selftest.c src/rt/gui.c src/rt/dialog_ui.c src/rt/msgdialog_overlay.c \
    src/core/nk_shared_helpers.c -o build/question.exe -lSDL3 -lgdi32 -luser32
build/question.exe
SR_WINDOW_HIDDEN=1 build/question.exe
SR_PAD=1 build/question.exe
```

### Scripted keyboard answers

`SR_PADSCRIPT` decides what a person *presses*; `SR_OSK_SCRIPT` decides what they *type*. The
on-screen keyboard a title opens for a name is otherwise answered by a person in a native
Windows input box, which an automated route cannot reach: it has to find that window and type
into it, and the attempt races the game's own dialog timing. Both variables are off unless set,
and neither changes how a person plays.

The keyboard never stops guest time, scripted or not. On the PSP it is a system overlay: the
title keeps running underneath it, polling `sceUtilityOskGetStatus` once per frame. Every guest
thread here runs on the one scheduler thread, so the input box is shown on a worker thread
(`src/rt/osk_text_entry.c`) and each poll returns at once with `VISIBLE` until the person
presses OK or Cancel; vblanks, frames, audio and the title's other threads carry on meanwhile.
Under the offscreen presenter (`SR_VIDEO=offscreen`, headless bring-up) nobody can answer, so
no window is opened at all: the keyboard stays open while the title keeps running, which is
what a PSP nobody is typing at does, and stderr says so once. A headless route that has to get
past a name entry answers it with one of the variables below.

`SR_OSK_SCRIPT=FILE` holds one answer per keyboard field, in the order the keyboard presents
them. Each line is the text to enter, or the keyword `CANCEL` to answer that field as
cancelled. Blank lines and lines starting with `#` are skipped:

```text
# name entry, then a confirmation the route does not want to accept
ACE
CANCEL
```

`SR_OSK_TEXT=TEXT` is the short form: the same text for every field, `CANCEL` included. The
answer is truncated at the field's own `outtextlimit` exactly as typed text would be, and is
written into the field as UTF-16 whether the script file is ASCII or UTF-8. A byte that is not
valid UTF-8 becomes U+FFFD, so a broken script shows up in the guest's text instead of
vanishing.

While either variable is set **no native input box is ever opened**. A field the script does
not cover is answered `CANCELLED` and the shortfall is named on stderr, because an automated
run that reached an unanswered keyboard would otherwise wait at it for a person who is not
there. `SR_DLGLOG` logs the same `osk: field N ...` line either way, so a scripted run and a
played one are read the same way.

A scripted answer follows the same status sequence as a person's. `sceUtilityOskGetStatus`
returns the common dialog state from the PSPSDK headers: `INIT`, then `VISIBLE` (for as many
frames as the person takes; one poll for a scripted answer), then `QUIT` (whether the text was
confirmed or cancelled; each field's result tells them apart) until the title calls
`sceUtilityOskShutdownStart`, then `FINISHED` once and `NONE`. Only one utility dialog runs at a
time: while the keyboard is open, a second `sceUtilityOskInitStart` or another dialog's InitStart
returns `INVALID_STATUS` (`0x80110001`) and leaves the keyboard and its input box alone
([#1386](https://github.com/Jstar269/nakagawa-recomp/issues/1386)).
`sceUtilityOskUpdate` itself keeps its named no-dialog compatibility result
([#281](https://github.com/Jstar269/nakagawa-recomp/issues/281)); the runtime owns the
progression instead.

### State-qualified route programs (issue #64)

A route written as absolute vblanks is a bet that the guest is on the screen its author saw
when they recorded it. Boot and transition durations vary between otherwise identical
replays, so the bet loses: seven replays of one script from one restored save baseline
reached two different menu depths, and the two divergent runs spent their whole budget in
Story Mode rather than the intended Exhibition match. **Both still reported a complete run**,
because "reached vblank N" was the only thing anything checked. Elapsed vblanks are a budget,
never a proof of state.

A route program makes each input wait for the screen it assumes. `SR_PADSCRIPT` selects it
automatically: a file containing any keyword line is a program, a file of bare numeric rows
keeps the original behaviour exactly, and a file mixing the two is refused.

| Line | Meaning |
| ---- | ------- |
| `SIGGRID <cols> <rows>` | Signature grid, default `12 8`; must precede every `CHECKPOINT` |
| `SAMPLE_EVERY <n>` | Observation cadence in vblanks (default 20) |
| `TOLERANCE <n>` | Default match tolerance, mean absolute channel difference (default 12); must precede every `CHECKPOINT` |
| `CHECKPOINT <NAME> [tol=<n>] <hex>` | A screen signature; repeat `NAME` to record it again (see below) |
| `WAIT <NAME> <timeout>` | Block until `NAME` is observed; fail the run on timeout |
| `EXPECT <NAME>` | Assert `NAME` is on screen now; fail the run if it is not |
| `PRESS <hexmask\|buttons> <width>` | Hold `hexmask` (or the named buttons) for `width` samples and until the guest has read it |
| `PRESS_UNTIL <NAME> <hexmask\|buttons> <width> <period> <timeout>` | Repeat the press (held `width`, released for the rest of `period`, each until read) until `NAME` is observed; fail on timeout |
| `PRESS_WHILE <NAME> <hexmask\|buttons> <width> <period> <timeout>` | Repeat the press the same way while `NAME` is observed; complete when it is not |
| `DELAY <n>` | Release the pad for `n` samples and until the guest has read the release (input cadence *within* one screen) |
| `WAIT_NID <import\|0xNID> <timeout>` | Block until the guest calls that import; fail the run on timeout |
| `PRESS_UNTIL_NID <import\|0xNID> <hexmask\|buttons> <width> <period> <timeout>` | Repeat the press (held `width`, released for the rest of `period`) until the guest calls that import; fail on timeout. Use it where a press may land without changing the screen, such as a message box or a Yes/No that waits on a savedata check, because the import is the event that says the press was taken |
| `WIDTHS VBLANKS\|READS` | The unit the widths of `PRESS`, `DELAY`, `PRESS_UNTIL`, `PRESS_WHILE` and `PRESS_UNTIL_NID` count in, for the whole file (default `VBLANKS`); must precede every step, and may appear once |
| `READS <step>` / `VBLANKS <step>` | The unit of that one `PRESS`, `DELAY`, `PRESS_UNTIL`, `PRESS_WHILE` or `PRESS_UNTIL_NID` line; overrides `WIDTHS` |
| `STICK <lx> <ly> <step>` | Hold the left stick at `lx`, `ly` (decimal 0-255, 128 centred) while that `PRESS`, `PRESS_UNTIL`, `PRESS_WHILE` or `PRESS_UNTIL_NID` presses; comes before `READS` / `VBLANKS` ([below](#holding-the-left-stick)) |
| `END` | Route complete |

Every count (widths, periods, timeouts, `DELAY`, `SAMPLE_EVERY`, `TOLERANCE`, `tol=` and the
legacy row's frame and width) is plain decimal digits and nothing else: `-1`, `12x` or `abc` refuses
the file at load rather than becoming a near-endless hold, `12` or `0`. Every step that names a
checkpoint (`WAIT`, `EXPECT`, `PRESS_UNTIL`, `PRESS_WHILE`) must name one a `CHECKPOINT` line
defines. All recordings of one checkpoint share one tolerance, so an alternate whose tolerance
(its `tol=`, or `TOLERANCE` without one) differs from an earlier recording's is refused. A route
file `SR_PADSCRIPT` names that cannot be opened, or that holds no step, fails the run with
`ROUTE_FAIL:` and status 86 instead of running unscripted on the automatic START pulse.

A mask is either a button name (see [Naming the buttons a route presses](#naming-the-buttons-a-route-presses))
or a hex literal of at most eight digits with an optional `0x` prefix. Anything else refuses
the file at load, naming the line and the token, in `PRESS`, `PRESS_UNTIL`, `PRESS_WHILE` and
the legacy `frame hexmask width` row alike — an unknown name, a name cut short, a stray
character after a hex literal, a bare `0x`, or a value too wide for the mask, none of which may
quietly become a *different* press. That refusal is the point: the parser used to coerce a
token it could not read at all to **zero**, so a route asking for a button the format never
defined pressed nothing while the run carried on — indistinguishable, from outside, from a game
that had frozen. A press that is never delivered must be a load-time error, not a mystery.

`#` starts a comment. A screen is "observed" by a coarse signature of the presented
framebuffer: the frame is split into `cols x rows` cells and each cell contributes its mean
R, G and B; a screen matches when the mean absolute difference from a recorded signature is
within tolerance. Sampling only runs while a `WAIT`, `EXPECT` or `PRESS_UNTIL` is pending,
so a route pays nothing for it while pressing or delaying.

**Record a screen twice when part of it varies.** HST draws its menus over a club backdrop
that is not the same every run, so a whole-frame comparison rejects the right screen: two
recordings of the Main Menu taken from different runs sit 14 apart, well outside any
tolerance that still separates the Main Menu from its submenu. Repeating a `CHECKPOINT`
name records the same screen again, and the bytes the recordings disagree on are dropped
from the comparison — they carry the variation, not the identity. On the two observed
backdrops that leaves about half the frame informative and the Main Menu ~8x closer to
itself than to the submenu. Recordings sharing less than a quarter of the frame are refused
at load: they are not one screen, and a route built on them could not fail.

**`PRESS_UNTIL` is for the boot prefix.** The warning screens and intro movie each need
their own START and there is no way to know in advance how many. As a fixed table, every
extra press is one that lands on whatever comes next when the run is faster than the
recording — which is precisely how a `CROSS` meant for the title screen ended up opening a
menu. `PRESS_UNTIL TITLE_SCREEN START 8 240 15000` stops the moment the title appears.

**Failure is loud and terminal.** A failed `WAIT` or `EXPECT` prints `ROUTE_FAIL:` naming the
step, the vblank and the screen that was actually there, then exits **86**. The manager reads
that narration back into `oracle_manifest.json` (`route_kind`, `route_checkpoints`,
`route_fail_reason`) and a failed or unfinished route makes the run **inadmissible**, so a run
that took a different path through the menus can no longer be archived as though it were the
route it names.

Authoring a checkpoint takes one learning run:

```powershell
$env:SR_ROUTE_LEARN = "1"
.\tools\nk_manager.ps1 -TitleManifest assets/titles/hst-ucus98701.json -GameName hst -Action VisualOracle -Route logs/route_legacy.pad -ExitAtVblank 9500 `
    -SnapEvery 60 -SnapWindows "7800-9200" -SaveBase logs/oracle_savebase -OracleName learn
```

Every captured frame emits its signature at the same vblank
(`ROUTE_SIG v=8220 <hex>` beside `snap_v8220.ppm`), so you convert the frame you actually
looked at — `python tools/ppm2png.py snap_v8220.ppm out.png`, identify the screen, then paste
that vblank's hex into a `CHECKPOINT` line. Signatures are derived from retail frames: they
belong in the private route file beside the rest of the run inputs and must never be
committed.

Two habits keep a program honest. Gate every screen *transition* with `WAIT`, and use `DELAY`
only for input cadence inside one screen — a `DELAY` standing in for a transition is the
fixed-vblank bet again. And put an `EXPECT` after a press whose effect you care about: `WAIT`
proves you arrived, `EXPECT` proves the press did what the route claims.

### Check an XMB path and cancel

Run `python tools/xmb_menu_check.py menus.json MODEL RUNTIME [args...]` with the absolute path to a
local runtime that can run your menu. Supply its inputs by absolute path too. Keep the JSON, firmware,
signatures, pictures and results private. The tool runs offscreen in a temporary folder and discards
the script, log and captures afterwards.

Give each model its own entry. Replace these placeholders with your observations from a learning run.
Use the default 12 by 8 `ROUTE_SIG` hex and matching `frame_v` pictures. Image paths are relative to the JSON.

```json
{
  "MODEL": {
    "path": [
      {"signature": "HOME_HEX", "image": "home.ppm"},
      {"press": "RIGHT", "signature": "PARENT_HEX", "image": "parent.ppm"},
      {"press": "CROSS", "signature": "PAGE_HEX", "image": "page.ppm"}
    ],
    "cancel": "CIRCLE", "neighbors": ["next.ppm"],
    "limit": 600, "within": 60, "threshold": 0
  }
}
```

Use 2 to 32 distinct screens. Each press after the first screen takes one sample and waits for a guest
read. Use a direction, CROSS or CIRCLE. Cancel uses CROSS or CIRCLE and must return to the previous screen.
`limit` ends capture at that vblank. Each move must reach its screen within `within` vblanks of the
previous confirmation. Each screen can set a signature `tolerance` (default 0).

After each `WAIT` succeeds, the route releases the pad for eight samples and checks the screen again
with `EXPECT`. Only presents strictly between those markers count. At least two must be available.
Every one must match just the expected picture among all path and neighbor pictures. Each pixel's RGB
distance must be at most `threshold` (default 0). A unique wrong match is `FAIL` (exit 1). Overlapping
matches, no match, late transitions and missing evidence are `Inconclusive` (3). Only a complete route
with a verified return gets `PASS` (0).

### Start a translated menu with a model check

The native driver can start an already translated menu module with the scheduler
([#5326](https://github.com/Jstar269/nakagawa-recomp/issues/5326)). Only synthetic inputs have been tested.
Use a runtime built for that module. The font importer does not create menu images.

| Command | Required guest RAM |
| --- | --- |
| `driver --vsh=PSP-1000 menu.bin` | 32 MiB (compact build) |
| `driver --vsh=PSP-2000 menu.bin` | 64 MiB (Slim, standard build) |

The private image starts with `NKVSH1` and two zero bytes. Five little-endian 32-bit words follow in order.
They give the installed model (1000 or 2000), RAM in bytes, load address, entry address and payload size in
bytes. The rest is the relocated module, including zero-filled data. Its entry must be word-aligned inside
the image. The image must fit in main RAM with room for the heap below `0x0a000000` on either model.

The driver checks the header against the selection and build before loading guest memory or registering
modules. It refuses `SR_HEAP_BASE` and `SR_PARTITION_TOP` overrides. It leaves the boot argument empty
unless you set `SR_BOOT_PATH`. VSH reads only a registry selected with `SR_SYSTEM_REGISTRY`. It does
not save host settings on first use. Without a supplied nickname it leaves the name empty. Calls that
need a missing MAC address or OpenPSID stop by name. No console identity goes in the image.
The model selects the WLAN clock limit. Ordinary games keep the PSP-1000 limit.

### Widths in guest reads

A press or a release is normally held for its width in vblanks. On a host that falls behind,
one batch can cover several vblanks before the guest reads the pad again, so a press of four
vblanks may reach the guest in a single read, and a menu that needs three frames of hold to
move one step sees it once. A width given in guest reads does not depend on the host's pace:
the press is held until the guest has read it that many times. `WIDTHS READS` states that for
the whole file:

```text
WIDTHS READS
PRESS DOWN 3          # DOWN until the guest has read it three times
DELAY 2               # released until the guest has read the release twice
PRESS DOWN 3
END
```

A line may name its own unit with a word in front of the step, so one file can mix the two.
Each stretch counts in the unit its line names:

```text
PRESS START 4         # four vblanks, the default for this file
READS PRESS CROSS 2   # two guest reads
VBLANKS DELAY 1       # one vblank
```

Only these rules differ from the vblank widths above:

- A read counts when the guest's controller read (`sceCtrlReadBufferPositive` or
  `sceCtrlPeekBufferPositive`) hands it a sample latched while that stretch was current. A
  read that hands over several samples counts once, and a read that comes before the stretch's
  first sample is latched counts for nothing.
- A release is counted the same way: a `DELAY` in reads waits for that many reads that observe
  the release.
- The release is latched at the next vblank. A guest that reads once per vblank, which is what
  most titles do, gets exactly the count. A guest that reads twice in one vblank may see the
  last press in one of its extra reads.
- `SR_PADSCRIPT_READ_BUDGET` bounds the whole wait for the reads. A read-width press that the
  guest reads fewer times than it asked for fails the run, naming how many reads it got.
- The timeouts of `WAIT`, `EXPECT`, `WAIT_NID`, `PRESS_UNTIL` / `PRESS_WHILE` and
  `PRESS_UNTIL_NID` stay in vblanks, because they are time limits. `PRESS_UNTIL`,
  `PRESS_WHILE` and `PRESS_UNTIL_NID` take their width and period in reads when they say
  `READS`.
- `WIDTHS` must precede every step and may appear only once. `READS` and `VBLANKS` apply to
  `PRESS`, `DELAY`, `PRESS_UNTIL`, `PRESS_WHILE` and `PRESS_UNTIL_NID` only, and anything
  else that names a unit is refused at load, naming the line. No existing route starts a
  line with either word, so an existing route parses and replays exactly as it did.
- The legacy `frame hexmask width` table has no keyword lines, so it stays in vblanks. Write a
  route program to use reads.

### Holding the left stick

A route without `STICK` leaves the left stick centred (128, 128), so it can press buttons but
cannot walk a character. `STICK <lx> <ly>` in front of a pressing step holds the stick at that
position for as long as the step presses. Each axis is a decimal from 0 to 255, with 128
centred: `lx` 0 is full left and 255 full right, `ly` 0 is full up and 255 full down. A press
mask of `0` holds the stick with no button:

```text
STICK 255 128 PRESS 0 120            # right, no button, for 120 vblanks
STICK 255 128 PRESS CROSS 8          # right with CROSS held
DELAY 30                             # released, stick centred
STICK 128 0 READS PRESS 0 4          # up for four guest reads
STICK 128 255 PRESS_UNTIL_NID sceIoOpen 0 2 8 600
END
```

- The stick is part of the pad state the step holds, so it is delivered by the rule above: it
  is latched into the controller ring with the buttons and reaches the guest in
  `SceCtrlData`'s `Lx` and `Ly` bytes through the same reads (`sceCtrlReadBuffer*`,
  `sceCtrlPeekBuffer*`). A press that holds only the stick is still a press: it has the read
  budget, and a guest that never reads it fails the run.
- The released half of a `PRESS_UNTIL`, `PRESS_WHILE` or `PRESS_UNTIL_NID` period, `DELAY`,
  and every other step centre the stick, as they release the buttons.
- A PSP reports the stick only in analog sampling mode (`sceCtrlSetSamplingMode(1)`). A title
  in digital mode reads 128, 128 whatever the route holds, and the route log says so once.
- While a step holds the stick, the scripted position replaces the window's live stick for
  those samples; before and after, the live stick is read as usual. Buttons are combined with
  live input, but a stick cannot be, because a pad at rest does not sit at exactly 128, 128.
- `STICK` applies to the four pressing steps only, comes first on the line, and is refused at
  load with anything else, including a value outside 0-255 or one that is not a plain decimal.
- A press the guest never reads fails the run naming the stick position it held, as it names
  the buttons.
- A route program has at most 4096 steps; a longer one is refused at load with the line that
  passed the limit, never cut short.
  No existing route starts a line with the word, so existing routes parse and replay exactly as
  they did. The legacy `frame hexmask width` table has no stick column; write a route program to
  hold the stick.

### Naming the buttons a route presses

A press mask is a bit in the `SceCtrlData.Buttons` field the guest reads — the same field a
player's keyboard or controller produces. Name the button and the mask is filled in from one
table (`NK_PSP_BTN_*_BIT` in `src/core/nk_input_profile.h`, which both host front-ends also
publish from):

| Name | Bit | Name | Bit | Name | Bit |
| ---- | --- | ---- | --- | ---- | --- |
| `SELECT` | `0x0001` | `L` | `0x0100` | `CIRCLE` | `0x2000` |
| `START` | `0x0008` | `R` | `0x0200` | `CROSS` | `0x4000` |
| `UP` | `0x0010` | `TRIANGLE` | `0x1000` | `SQUARE` | `0x8000` |
| `RIGHT` | `0x0020` | `HOME` | `0x10000` | | |
| `DOWN` | `0x0040` | `HOLD` | `0x20000` | | |
| `LEFT` | `0x0080` | | | | |

```text
PRESS_WHILE TITLE CROSS 20 90 6000
PRESS START+UP 30
```

Names are case-insensitive and join with `+`; a hex mask (`PRESS 4000 20`) still means exactly
what it always did, in the program and in the legacy `frame hexmask width` table. A name that is
not a button is refused at load, which fails the route instead of pressing nothing. Every press
step is narrated at load, so the log names the button rather than leaving a hex mask to be
decoded:

```text
ROUTE: step 1 (PRESS_WHILE) presses CROSS
```

A press that reaches the guest and is ignored still cannot be told from a hang by the guest, so
put an `EXPECT` or a `WAIT` after it: `PRESS_UNTIL` is that wait, and it is the honest form
whenever the press has a consequence.

Count the bits by hand only as a last resort, because a mask that is one bit out cannot fail
visibly: the guest receives a button the screen ignores, the screen never changes, and the run
looks exactly like a game that has frozen. `START` on a title that waits for `CROSS` is that
mistake, and it cost a whole investigation before the log said which button was being pressed.
Every run now narrates it at load —

```text
ROUTE: step 1 (PRESS_WHILE) presses CROSS
```

— so a route that stalls says which button it offered. The boot prefix wants `START`
(warning screens, intro movie) and title screens usually want `CROSS`; one press is not
automatically the right one for the next screen.

### Waiting on what the guest does (`WAIT_NID`)

Every other gated step watches the *screen*, and a screen signature can only be recorded from
a run that is already on that screen. That is a chicken-and-egg problem for any route trying
to reach a screen nobody has a signature for yet: the step that would get there is the one
step that cannot be written. What the guest **calls** has no such problem — a module load, a
savedata status poll, a display-mode change is observable from the first boot and means the
same thing in every title, so the runtime can offer it and the route file names it:

```text
WAIT_NID sceIoOpen 600
WAIT_NID 0x109f50bc 600      # the same import as raw hex
```

The name comes from the runtime's own table (`src/rt/nid_names.h`); the hex form exists so a
route never depends on a name being in it, and a name that resolves to nothing is refused at
load rather than becoming a wait that can never succeed. Three properties matter and are
tested:

- the wait completes on that import and **only** on that import — an unrelated call leaves the
  route waiting;
- it counts calls made **since the step began**, so an event that already happened cannot
  satisfy a later step (two waits for the same import in a row is the shape that shows it);
- a guest that never makes the call **fails the run**, naming the import, the vblank range and
  how many imports it did make — the alternative, a route that waits forever, is
  indistinguishable from a hang.

It costs one store per import, and only while such a step is running, at the single point
(`sr_syscall`) every guest import already passes through. The step needs no framebuffer
observation, so it also does not pay the observer's sampling cost.

### Visual-oracle runs (`-Action VisualOracle`)

A visual regression oracle cares about a handful of frames around one transition, but a plain
`Run` replays the whole route with captures on from vblank 0 and stops on a wall-clock
`-Duration` guess. Guessing low silently truncates the route before its last inputs fire;
guessing high replays a finished scene for minutes. Each capture writes a ~380 KB PPM *and* an
unbounded `build/snapshots` PNG, so a long route spends hundreds of megabytes of I/O on frames
nobody looks at.

```powershell
.\tools\nk_manager.ps1 -TitleManifest assets/titles/hst-ucus98701.json -GameName hst -Action VisualOracle -Route logs/route_X.pad `
    -ExitAtVblank 41400 -SnapEvery 60 -SnapAfter 39000 -OracleName deep_return_run1
```

It reuses whatever `hst.exe` is already built (build once, replay many), stops at a **vblank**
count rather than a wall-clock guess so the stop point is machine-independent, captures only
inside the window of interest, and archives `snap_*.ppm`, `stderr.log`, `oracle_summary.txt` and
`oracle_manifest.json` under `logs/oracle_<name>/`. Add `-Profile Benchmark` to collect
`perf.csv` alongside the captures; it goes through the same runner, so a measured run and a
visual run are the same replay.

**One run per archive.** Snapshots are numbered per run, so a shorter second run into the same
directory leaves the first run's tail behind in a set that still looks complete. Reusing an
`-OracleName` whose directory is non-empty is therefore **rejected**, not merged; pass
`-OverwriteOracle` to discard the old evidence deliberately.

**Every run is adjudicated.** `oracle_manifest.json` records Git HEAD (and whether the worktree
was dirty), the SHA-256 of both `hst.exe` and the route file, every parameter, the process exit
code, capture count, wall time, and the vblanks actually delivered. The run is reported
`complete` only if it reached its requested vblank, exited 0, was not killed at the backstop, and
produced captures; otherwise the reasons are listed and the action fails. A truncated capture set
looks exactly like a complete one on disk — reading one as complete already cost two full replays.

**The backstop is a deadline, not a duration.** The runner returns the instant `hst.exe` exits
and only kills at the deadline, so an over-generous backstop costs nothing.

#### Holding guest save state still (`-SaveBase`)

A route replay is deterministic in its **inputs** only. The game writes a real save (the
give-up path ends in "Finished saving data."), so run N+1 starts from whatever run N left
behind. This is not theoretical: two replays of the identical deep-return route diverged
because the first run's save cleared a first-time tutorial popup — the second run hit that
popup, took a different branch, and ended in a new match instead of at the club.

```powershell
.\tools\nk_manager.ps1 -TitleManifest assets/titles/hst-ucus98701.json -GameName hst -Action VisualOracle ... -SaveBase logs/oracle_savebase
```

First use captures the current save as the baseline; every later run restores it, so all runs
start byte-identical. It is a snapshot-and-restore, **not** a wipe — deleting the save would
put the game in a "no save data" state no existing route was authored against. `*GAMEDATA` is
never touched: that is the ~400 MB install, and removing it would trigger a reinstall that
changes the route's timing completely.

**Safety contract.** `-SaveBase` is a path *inside the repository root* (the manager
anchors every managed path to its own script location, never the caller's CWD). The baseline
and the live `memstick/PSP/SAVEDATA` root must be distinct canonical directories, and neither
may contain the other. On first use the manager writes `.hst_savebase_manifest.json` into the
baseline directory recording a creation timestamp, a non-secret source identity, the relative
file inventory and per-file SHA-256s. A baseline without that manifest — an arbitrary directory
someone pointed at — is **refused** on restore, as are empty or tampered baselines. Restore
preflights the baseline, stages a verified copy beside the live root, swaps the save directories
into a rollback shelter and the staged copies into place, verifies the result against the
manifest, and only then drops the rollback; any failure rolls back and aborts loudly. The
manifest lives inside the ignored baseline directory, so no save contents are ever tracked.

**Interrupted-restore residual.** The swap is two same-volume renames (live → rollback, staged →
live). A hard OS/process termination (not a caught exception) landing between them cannot be made
transactionally atomic, so the live root can be left partially populated with the original data
stranded in an orphan `.hst_savebase_*` directory beside it. The next restore invocation detects
any such orphan and **fails closed** with an explicit message rather than running against a
possibly-partial state; manual recovery (re-inspecting the orphan and either completing or
removing it) may be required. This is an acknowledged residual, not a crash-atomicity guarantee.

`-OracleName` is an identifier, not a path: it must match `[A-Za-z0-9][A-Za-z0-9._-]{0,63}` and
archive directories are created (and cleared) only under the logs root, with reparse-point
escapes refused. The manager itself fails closed when run from outside a validated workspace —
copy it into an unrelated tree and it refuses to start.

Without `-SaveBase`, treat two runs as two different experiments, not two samples of one.

#### Capturing both ends of a transition (`-SnapWindows`)

A "did this screen come back correctly?" comparison needs the *before* and *after* frames from
the **same run**. The club backdrop varies with host wall-clock time, so a capture from an
earlier session is not a valid reference and a difference against it proves nothing.

```powershell
.\tools\nk_manager.ps1 -TitleManifest assets/titles/hst-ucus98701.json -GameName hst -Action VisualOracle -Route logs/route_E_deep_return_20260725.pad `
    -ExitAtVblank 44000 -SnapEvery 60 -SnapWindows '8300-9200,35500-44000' `
    -OracleName deep_return_run1
```

`SR_FBSNAP_WINDOWS=<a>-<b>[,<c>-<d>...]` (up to 8 ranges) captures only inside the listed vblank
ranges. With windows active, files are named by the vblank that produced them
(`frame_v<vcount>.ppm`) rather than rotating through 8 slots — so neither window can overwrite the
other, and every file records when it was taken. Without windows the rotating name is unchanged,
so existing routes and tooling are unaffected. `-SnapEvery` still sets the cadence inside a
window. Like the other controls this is a host-side gate: no guest work is skipped and captured
frames are byte-identical to an ungated run.

`SR_FBSNAP_WINDOWS` is self-sufficient. The full contract:

| `SR_FBSNAP` | `SR_FBSNAP_WINDOWS` | Captured presents |
| --- | --- | --- |
| unset or empty | unset | none |
| unset or empty | set | every present inside the windows (`N` = 1) |
| `N` >= 1 | unset | presents at least `N` vblanks apart |
| `N` >= 1 | set | presents at least `N` vblanks apart, inside the windows |
| `0`, negative or non-numeric | either | none: an explicit `0` still disables FBSNAP |

A host refresh of a static framebuffer counts as a present for FBSNAP. The cadence permits at
most one accepted capture per VBLANK, preserving the filename of the first. A request the busy
capture slot refuses is reported as `SKIPPED` and asked for again at the next present.

`SR_FBSNAP_AFTER` applies in every row, and `SR_FBDUMP` still takes the capture slot when it
is set. A window whose text does not parse leaves no window active (reported on stderr as
`FBSNAP_WINDOWS: could not parse`), so it selects nothing by itself.

FBSNAP/FBDUMP capture is **present-truthful** (the old `sdl3vk_capture_swapchain_ppm`
was an invalid acquisition that could read a stale/undefined image and published a PPM under a
`.png` name). The capture is armed *before* the present and published by whichever presenter
shows the frame, through the presenter-neutral capture service (`src/rt/fbcap.{h,c}`): the
SDL3/Vulkan presenter records a readback inside the same command buffer that blits the displayed
frame, while the headless `SR_VIDEO=offscreen` sink and the GDI window publish the converted frame
they accepted. Either way the file is an exact P6 `.ppm` published atomically
(`build/snapshots/frame_<n>.ppm`, or `frame_v<vcount>.ppm` with windows), and the same guest frame
produces the same bytes on every presenter. A frame whose present did not run (its output slot was
skipped) is reported `SKIPPED` and is never published later with newer pixels; with no presenter at
all (no `--gui`) nothing is armed. The legacy guest-VRAM
`snap_*.ppm`/`snap_v*.ppm` files (route evidence via `dump_fb_fmt`) are still written unchanged.
`SR_FBDUMP=<N>` publishes the presented frame as `present_source.ppm` and exits; the exit status is
0 only if a capture was truly published, 1 otherwise (the run must not be claimed as captured when
nothing was written). `gpu-capture-selftest` (Verify step 15) byte-checks both CPU- and GPU-source
captures and asserts zero validation-layer errors under `SR_VULKAN_VALIDATION`;
`fbcap-selftest` (part of `native-core-tests`) byte-checks the presenter-neutral publisher
itself, with no GPU or window.

`SR_FBDUMP` also writes all 2 MiB of video memory to `edram.bin`. The GE writes
`fb_content.ppm` when a list samples a nonblack texture and the frame has more nonblack
pixels than the last one it saved (`SR_GEDUMP` or `SR_FBDUMP`). With `SR_GESTAT` and
`SR_FBSNAP`, it also writes `snap_fNNNNN.ppm` at the end of a statistics window.
All three files keep the pixel at `0x04084000`. Only a CPU word load reads GE status there.

#### Headless VRAM capture and PNG export

Set `SR_VRAMDUMP=<vblank>[,<vblank>...]` and `SR_VRAMDUMP_DIR=<existing-directory>` to capture at up to eight unique vblank numbers. A request is serviced only when that vblank presents a display frame; an unpresented selection is reported as `NOT_CAPTURED`. Each serviced selection writes `vram_<vblank>.bin` (the complete 2 MiB PSP VRAM image) and `vram_<vblank>.json` (display and GE draw framebuffers, depth buffer, bound texture-level registers, and loaded CLUT metadata/data). This is off by default and host-side. A GPU backend may materialize pending render-target state at the capture boundary before copying it. A texture level outside the captured VRAM image is marked `in_vram: false` and cannot be exported from that snapshot; report it as an unavailable VRAM surface under issue #314. In developer mode the pause menu's VRAM viewer also shows the captures the run wrote ([Developer mode](#developer-mode-profile-hud-vram-viewer-and-profile-page)).

Decode one surface from a raw image with `nk_cli vram`:

```powershell
nk_cli vram vram_120.bin --addr 0x04000000 --width 480 --height 272 `
    --stride 512 --format 8888 --output display.png
nk_cli vram vram_120.bin --addr 0x04020000 --width 64 --height 64 `
    --stride 64 --format CLUT8 --clut-addr 0x04030000 `
    --clut-format 5650 --output texture.png
nk_cli vram --from-sidecar capture/vram_120.json --out-dir capture/png
```

Supported formats are `5650`, `5551`, `4444`, `8888`, `CLUT4`, `CLUT8`, `CLUT16`, `CLUT32`, `DXT1`, `DXT3`, `DXT5`, and `DEPTH16`. `--swizzled` applies PSP swizzle addressing to non-DXT textures. Sidecar mode exports each named VRAM surface, including the loaded palette and a grayscale depth preview. The CLI compiles the existing GE sampler into a temporary decoder with GCC, so Windows users need UCRT64 GCC on `PATH`.

`mingw32-make --no-print-directory display-smoke-run` checks raw-to-PNG pixels against the display smoke fixture's host-sink PPM and checks that enabling the capture leaves that PPM byte-identical. This headless check uses the existing `SR_FIRST_FRAME_DUMP` host-sink PPM; `SR_FBSNAP` and `SR_FBDUMP` captures are published from the same `SR_VIDEO=offscreen` sink as well. The in-player VRAM viewer is developer mode's pause page ([Developer mode](#developer-mode-profile-hud-vram-viewer-and-profile-page)); what it still lacks is tracked by [#314](https://github.com/Jstar269/nakagawa-recomp/issues/314).

The viewer and sidecar export use the draw framebuffer's format for depth. A depth surface
with `depth_8888: true` rotates address bits 5 through 9 left once before applying `address_xor`
(`PSP-GE-DEPTHMAP-001`). Older captures and raw `DEPTH16` exports use the XOR alone.

#### GE scene dump

Set `SR_GESCENE=<frame>` and `SR_GESCENE_DIR=<existing-directory>` to write every PRIM of one GE
frame to `gescene_f<frame>.bin`: each draw's identity, the GE state it draws with (matrices, lights,
material, texture, targets and fragment tests) and its vertices in model space, before skinning.
The version 1 header and vertex offsets stay the same. After the vertices come the stencil test
and operations, colour test, reference and mask, logic operation and triangle count. The packed
alpha test, both write masks and fixed blend colours are in the original output block. See
`src/rt/ge_scene.h` for offsets and how to detect the extension by record length.

At the next frame the runtime prints `GESCENE: frame <n>: <k> records -> <path>` followed by the
omitted Bezier and spline command counts and immediate vertex count (one per VAP). A frame with
only those commands reports the counts with `GESCENE NOT_CAPTURED` and writes no file. It also prints
`GESCENE NOT_CAPTURED (...)` if the run ends before the next frame, by any exit, `SR_EXIT_AT_VBLANK`
and the other debug stops included; a file already started then holds only part of the frame. It prints
`GESCENE CONFIG_FAIL (...)` for a frame number that is not plain digits or is above 4294967295, an
`SR_GESCENE_DIR` too long for a path, or an unset or empty `SR_GESCENE_DIR`, and
`GESCENE WRITE_FAIL (...)` if the file cannot be created (a folder that does not exist), written or
closed. Off by default and host-side; with no dump, nothing the GE draws changes. The file holds
decoded game geometry: like a VRAM dump, it is private evidence and never published.

Code that registers a consumer with `ge_scene_set_consumer`, which ends the dump, can collect
`ge_scene_draw` snapshots until presentation and pass them in order to `ge_scene_classify` with the
displayed address. These classes are hints. Draws on other targets are helpers. Through draws, clears and
constant-w projections on the display count as UI. Of the remaining draws, those that test depth and are
no stencil overlay vote with their triangles for their camera: view, projection, viewport and screen
offset. A depth test that always passes, with depth writes off, counts as no depth test. The camera with
the most triangles wins, and the first wins ties. Draws with other cameras are helpers. The rest use the
winning camera. Before the first draw that voted, a draw without a depth test is sky. After it, an
overlay that tests the stencil for equality and can write neither stencil nor depth is a sticker. All
others are the scene. Check `has_object` before using a sticker's reference. It reports a matching
earlier scene write under the test mask, without checking pixel coverage or a clear in between.
`GE_SCENE_NO_CAMERA` means that no draw voted, also when a game draws its whole scene without a depth
test. More than 32 cameras with votes return `GE_SCENE_CAMERA_LIMIT` with no classes.

#### Where `SR_EXIT_AT_VBLANK` actually stops

It is the **last statement of `sr_vblank_tick()`**. At that point vblank *V* is complete in
everything that function owns: the frame counter is advanced, `ge_set_frame(V)` has run,
`sr_ctrl_sample()` has latched *V*'s controller sample (so a pad-script press scheduled *for* V is
delivered before the exit), and the latch assist and no-frame watchdog have run.

It does **not** wait for work outside the tick. Guest threads this vblank resumed run after it
returns, and a frame whose `sceDisplaySetFrameBuf` lands later in vblank *V* is neither presented
nor captured. So:

- schedule a route's last input comfortably before *V* — a few hundred vblanks of settle;
- expect the last useful capture to come from an earlier vblank than *V*.

The controls are host-side only. The guest executes every vblank exactly as it would under
`Run`; pacing is untouched, no guest work is skipped, and captured frames are byte-identical to
the ungated run. **Do not** reach for `SR_NOVBPACE=1` to speed a route up: that is turbo mode, it
jumps over idle delay waits, and it demonstrably changes game speed (it is the behaviour vblank
pacing was added to fix). A faster route is worthless if it is not the same route.

A run that must give the same frames every time (the picture gate, a capture retake) sets
`SR_DETERMINISTIC_CLOCK=1` (#2037): guest time then charges the work the guest does instead of the
time the host took. It is not turbo: it does not run a title ahead of its own work. A pad script or
a capture window alone does not turn it on, so existing routes keep their paced timing.

Under the flag, nothing about the host machine reaches the guest through audio, the Memory Stick or
the console profile (#2160 to #2163). Each of these answers the same on a headless runner and a
desktop, and at any host speed:

| What the guest reads | Under `SR_DETERMINISTIC_CLOCK=1` | Without it |
| --- | --- | --- |
| Audio queue depth and the waits of `sceAudioOutput*Blocking` | Follow a model that plays 44100 frames a second of guest time from the first push, whether the host has an output device, none, or a mixer that is full or behind. The host mixer only follows: it may drop or pad, never feeds back | The host mixer's depth; no device means open-loop pacing |
| Host mixer drops | Logged with counts: `audio: host mixer queue is full ...` on the first drop and each time the count doubles, and `AUDIOSTAT_HOST_DROPPED: pushes=<n> frames=<n>` at exit. A host mixer that ran dry logs `audio: host mixer underrun ...` the same way, counted in `underruns=` of `AUDIOSTAT_HOST` | Same |
| Memory Stick capacity and free space (`sceIoDevctl` `0x02425818`, the savedata size calls) | A fixed, project-chosen (not measured) size: 65535 clusters of 64 sectors of 512 bytes (one cluster short of 2 GiB, so a signed 32-bit byte count stays positive, #3363). The free space is that size minus the clusters (32 KiB) the files under the Memory Stick folder occupy, so saves the run writes use space. Once 512 MiB are in use it stays at 1.5 GiB, until the 32 GiB card behind it has less than that free (#5615). Every question counts the files. The host volume is not read | The same, with the host volume's free space when that is smaller. A count answers further questions for up to 2 seconds, unless the game changes its files first; so a file another program adds or removes can show that much later (#5892) |
| WLAN MAC address and OpenPSID on fresh user data | Derived from a seed, never random, and not saved: the MAC is unicast with the locally administered bit set (no console's own address is), the OpenPSID is non-zero. The seed is `SR_IDENTITY_SEED`, default `nakagawa-deterministic-profile-v1`. An identity already in the user data is used as it is | Random, saved on first use |

None of these hides a failure: a host disk that really is full still fails the write with a host
error, and the synthetic identity is never a console's. With or without the flag, the 32 GiB card
is also the limit: a write that would need more clusters than it has free is refused with the PSP's
no-space error and a named `MEMSTICK_FULL` line (#3745). A console-bound value still comes only from
the user's own overlay.

`tools/nk_safety.ps1` holds the helpers whose failure modes are silent (bounded wait,
archive reset, completeness verdict); `tools/test_visual_oracle.py` exercises them against real
processes and directories.

#### Finding where two runs split (replay checkpoints)

When two runs of the same route end differently, `SR_REPLAY_CHECKPOINTS=<file>` (#2147) names the
first VBLANK, and the part of the guest state, where they stopped agreeing. Every
`SR_REPLAY_CHECKPOINT_EVERY` vblanks (default 60, 1..100000) the runtime writes one line of SHA-256
digests. It digests the guest state, never the guest bytes:

| Digest | What it covers |
| --- | --- |
| `cpu.<uid>` | one guest thread's `CpuState`; the running thread's live registers |
| `sched` | each thread's uid, state, priority and wait object, plus the guest clock |
| `vram.<addr>` | VRAM in 1 MiB chunks |
| `ram.<addr>` | main RAM in 1 MiB chunks, named by guest address |

```powershell
$env:SR_DETERMINISTIC_CLOCK = "1"
$env:SR_REPLAY_CHECKPOINTS = "logs/run-a.ckpt"   # then run again with logs/run-b.ckpt
python tools/nkstate.py ckpt-diff logs/run-a.ckpt logs/run-b.ckpt
```

`ckpt-diff` prints one line:

- `MATCH checkpoints=<n>`, exit 0;
- `MISMATCH frame=<vcount> index=<k> kind=<frame|names|digest> digest=<name>`, exit 1. `names` means a
  thread or region appeared or went; `frame` means the runs reached the checkpoint on different
  vblanks;
- `NOT_RUN ...`, exit 3: the runs used another cadence or clock (`different-settings`), one stopped
  before the other (`ended-early`), a line is `malformed`, or there are `no-checkpoints`. `NOT_RUN` is
  never a match.

Use the deterministic clock. Under the paced clock, guest time follows the host, so `sched` differs
from the first checkpoint on by design. To narrow a mismatch:

- a `ram.<addr>` chunk: set a memory watch on that MiB;
- a `cpu.<uid>` thread: replay the recording with `SR_FLIGHT` set. Its first mismatch freezes the
  flight record there (see "Recording and replaying a run" below).

Hashing all of RAM takes a noticeable fraction of a second per checkpoint, so raise
`SR_REPLAY_CHECKPOINT_EVERY` on long runs. A checkpoint file holds no game bytes, but it describes a
private run, so keep it in your logs folder and do not attach it to a public report.

How this differs from the other tools:

- `SR_INLOG` and `SR_PADSCRIPT` (above) repeat a run's *input*; they do not say where two runs split.
- `ROUTE_SIG` is a signature of one frame's picture, not of the guest state.
- `tools/flight_diff.py` compares two flight-recorder event bundles. Its `checkpoint:` trigger
  counts events; it does not compare state.

#### Recording and replaying a run (#2147)

`SR_RECORD=<file>` records a run, and `SR_REPLAY=<file>` replays that recording in a fresh run of the
same executable. Both need `SR_DETERMINISTIC_CLOCK=1`. With it the guest clock and the RTC follow guest
time, not the host clock, so what is left to record is what came from outside the guest: the pad,
the on-screen-keyboard text and the answers to the dialogs in the game window. A recording holds:

- a header binding it to one build: the cadence, the clock, a digest of the executable, the disc ID
  (`SR_DISC_ID`), and the `CpuState` ABI version and size;
- each pad sample the guest was handed (`NKPAD`): buttons, stick, and whether the on-screen keyboard
  took it, as runs of equal samples. A sample skipped because a pause was requested is recorded as a
  skip, and the replay skips it too;
- each keyboard request's answer and how many polls it stayed open first (`NKANSW`);
- each message dialog or save list that could open in the window (`NKDLG`): whether it opened, how many
  polls it stayed open, and the answer or the chosen save;
- the run's own checkpoints, every `SR_REPLAY_CHECKPOINT_EVERY` vblanks (`NKCKPT`);
- `NKREC_END` at a normal exit, or when the person asks to quit: what the game's exit callback does
  after that is not in the recording.

Each line is written as soon as it is known, so a run stopped by a capture or a vblank budget keeps a
recording up to its last checkpoint. A line that cannot be written, on a full disk for example, ends the
recording with one `RECORDING_STOPPED:` line on stderr. The file then ends at its last whole line and the
game goes on. A power cut can leave the last line cut off, or zeros after it: a replay leaves that line out,
says so on stderr, and goes up to the last checkpoint.

```powershell
$env:SR_DETERMINISTIC_CLOCK = "1"
$env:SR_RECORD = "logs/run.nkrec"                  # the first run
# later, in a new process:
Remove-Item Env:SR_RECORD
$env:SR_REPLAY = "logs/run.nkrec"
```

The replay serves the recorded answers instead of opening the keyboard or a dialog. It checks each checkpoint as it
reaches it and writes exactly one verdict to stderr:

| Verdict | Meaning |
| --- | --- |
| `REPLAY_REFUSED reason=<name> line=<n>` | exit 1 before the guest runs: another executable, disc, `CpuState` ABI or clock, or a line it cannot read |
| `REPLAY_MISMATCH frame=<f> index=<i> kind=<k> digest=<name>` | exit 1 at the first checkpoint that differs, naming the thread, scheduler or memory chunk. `kind=overflow digest=-` means the replay's own checkpoint did not fit (more threads than a checkpoint holds), so the run diverged there |
| `REPLAY_MISSING_ANSWER call=osk request=<k> frame=<f> detail=<why>` | exit 1: the guest asked for an answer the recording does not hold. Nothing is made up |
| `REPLAY_MISSING_ANSWER call=dialog request=<k> frame=<f> detail=<why>` | exit 1: the same for a dialog in the window |
| `REPLAY_COMPLETE frame=<f> checkpoints=<n> answers=<k>` | every checkpoint matched. Input recorded after the last one is still served; the pad, the keyboard and the dialogs each go live when the recording runs out |
| `REPLAY_NOT_RUN reached=<f> end=<f> checkpoints=<i>/<n>` | at exit, when the run stopped before the recording was used up. This is never a pass |

With the flight recorder on (`SR_FLIGHT`, below), the first mismatch also arms it, so the record
keeps the events just before the divergence:

- With no `SR_FLIGHT_TRIGGER` mode armed, the mismatch arms the `checkpoint:KIND:N:0` mode at the
  newest recorded event, the `N`th of its kind, and the record freezes there with terminal
  `trigger`. The bundle has the events, policy and terminal of a run armed with that spec from the
  start. Its thread table and refusal counts are read as the replay stops at the mismatch. stderr says
  `SR_FLIGHT: the replay mismatch froze the record at event <seq> (SR_FLIGHT_TRIGGER=checkpoint:<kind>:<n>:0)`.
- A mode you armed is left in charge, and stderr says so and nothing more.
- When the frozen ring no longer holds the newest event before the last matching checkpoint (at
  least `limit` events happened since), the bundle starts after that checkpoint. stderr then also
  gives the next run's trigger,
  `SR_FLIGHT_TRIGGER=checkpoint:<kind>:<n>:<limit-1>`. It opens the window at the newest event
  before the last matching checkpoint, so the next replay, with the same `SR_FLIGHT`, keeps the
  first `limit - 1` events after that checkpoint, where the divergence began. The two bundles
  bracket the span. The position is exact only when the enabled classes record the same events
  in both replays; check with `tools/flight_diff.py`.

These `SR_FLIGHT:` lines are not verdicts. Without `SR_FLIGHT` the mismatch prints none.

The pad is recorded after the route, the stick mode and the keyboard have shaped it, so a replay needs
neither the person nor the script, and a pause requested during a replay does not change it. Route
bookkeeping still runs during a replay, so an `SR_ROUTE` run replays with the same route. `ckpt-diff` compares two recordings, or a recording with a checkpoint
stream taken on the same cadence. A recording holds no game bytes, but it describes a private run:
keep it with your logs.

##### A run a person plays

`SR_RECORD_PLAYED=1` beside `SR_RECORD` is for a run somebody plays
([#4969](https://github.com/Jstar269/nakagawa-recomp/issues/4969)). Four things change:

- the dialogs in the window wait for the person, where any other recorded run answers them at once;
- each VBLANK waits until the host has spent a PSP display period on it, as in
  [save-state play](#saving-and-loading-stage-1-opt-in), so the game runs at its own speed;
- the game's calendar starts at the real date and time, and so do the dates of the saves it writes. The
  recording keeps that start (`NKCLK`) and its replay starts there too;
- the pause menu has no **Render scale** row: a game can read what was drawn, which follows the scale, and the
  recording holds no change of it.

Trouble with the recording then never stops the game: a file that cannot be created, or a checkpoint
with too many threads, prints `RECORDING_STOPPED:` and the game goes on.

The launcher sets this for **Record the next session** on a game's page (Experimental, on a PC, off by
default). It records one start, with cheats, Online play and Local play off for that session, a checkpoint
every 3600 vblanks (about a minute, since hashing the memory holds the game up for a moment), and the file
in `logs/recordings/<DISC_ID>-<date>-<time>.nkrec`. A second start in the same second adds a number
before `.nkrec`. The problem report never includes that file, nor a log that holds recorded lines; the
launcher's log in it gives the file's name. The report link gives only how the last recording ended, its
size and, for a complete one, the last frame.

To replay one, start the same package's program with `SR_REPLAY` set to the file, `SR_DETERMINISTIC_CLOCK=1`
and the settings the session had (disc ID, play mode, nickname, language). A replay runs the game again, so
it writes saves too. Point `SR_MEMSTICK` at a copy of the Memory Stick as it was before the session, never at
the player's own: a stick with other saves on it is one of the things that ends in `REPLAY_MISMATCH`.

#### Save states (#2146)

A save state is an `nkstate` file (`src/rt/nkstate.h`; `python tools/nkstate.py info <file>` prints
it). It holds:

- a header binding it to one build: the `CpuState` ABI version and size, the executable identity,
  the runtime build identity (`SR_BUILD_ID`) and the disc ID;
- one segment per subsystem, each with its own version and SHA-256.

A load refuses another build, a changed segment or a changed header, and names the field that
differs. It loads nothing until the whole file has been checked. After loading, it checks that each
subsystem saves back to the exact bytes it was given. A capture is refused, naming the subsystem,
when a required subsystem has no save and load, or when a subsystem is busy (for example a display
list in flight). There is no best-effort state.

A state holds game memory, so it stays in the user's private folder like saves. It is never
committed, uploaded or attached to a report.

What a state cannot capture: a guest thread parked inside native code. Every guest thread runs on
its own host coroutine, and a thread waiting in an import or at a loop back-edge is in the middle of
native frames that its `CpuState` does not describe. So save states start as a verified
deterministic replay (stage 1, below): a state is the run's own input from boot, and loading it
replays the run under `SR_DETERMINISTIC_CLOCK=1` and checks the guest state before going live.
Direct states resume a thread at a guest PC with no host frames; the first ones exist behind a
developer switch (below), and the rest, with fast rewind, is tracked in #2172; the stages are in
[the design on #2146](https://github.com/Jstar269/nakagawa-recomp/issues/2146#issuecomment-7285067811).

##### Saving and loading (stage 1, opt-in)

Start the run in save-state mode, then press `F2` in the game window to save:

```powershell
$env:SR_DETERMINISTIC_CLOCK = "1"
$env:SR_SAVESTATE_DIR = "<your private states folder>"   # F2 writes <disc ID>.nkstate there
# later, a new run of the same executable:
$env:SR_LOADSTATE = "<your private states folder>\<disc ID>.nkstate"
```

- **Saving.** The run keeps its recording in memory from boot (the `NKPAD`, `NKANSW` and `NKDLG` lines
  `SR_RECORD` writes, without its periodic checkpoints, so nothing is hashed while you play). `F2`,
  or `SR_SAVESTATE_AT=<vblank>[,<vblank>...]` (up to 8, ascending) for a script, saves at the next
  VBLANK, before that VBLANK's pad sample: the recording, the checkpoint of that VBLANK (every
  thread's `CpuState`, the scheduler digest, all of RAM and VRAM) and an end line, in one `RPLY`
  segment of a state file, written whole or not at all. stderr says
  `SAVESTATE_SAVED frame=<f> bytes=<n> path=<file>`, or `SAVESTATE_REFUSED reason=<name> frame=<f>
  detail=<why>` and the game goes on with nothing written: `not-quiet` (a state is still loading,
  or the on-screen keyboard or a dialog in the game window is open), `too-many-threads`, `out-of-memory`,
  `io-error`. One file per disc (`NODISC` without `SR_DISC_ID`); a new save replaces it.
- **Loading.** `SR_LOADSTATE=<file>` starts a fresh run from the state. The file's header and hashes
  are checked first: another executable, runtime build, `CpuState` ABI, disc or clock, or any
  changed byte, is `LOADSTATE_REFUSED reason=<name>` and exit 1, with nothing replayed. Then the run
  replays the recording as fast as the host can, with no window pacing, and checks the guest state
  at each checkpoint the state holds: `LOADSTATE_COMPLETE frame=<f> checkpoints=<n> answers=<k>`
  means RAM, VRAM, every thread's `CpuState` and the scheduler digest equal the saved ones, and the
  game is live from there. Kernel objects, open files and the GE and audio state the host holds are
  rebuilt by the replay, not compared. A difference is
  `LOADSTATE_MISMATCH frame=<f> index=<i> kind=<k> digest=<name>` and exit 1: nothing runs live
  from a state that did not match. `LOADSTATE_MISSING_ANSWER` and `LOADSTATE_NOT_RUN` mean what
  their `REPLAY_` twins mean.
- **Your saves are never touched by a load.** Nothing is proven until a checkpoint matches, so
  every guest write to the Memory Stick or another user file (an `sceIoOpen` with write access,
  `sceIoRemove`, `sceIoRename`, `sceIoMkdir`, `sceIoRmdir`, `sceIoChstat`, a savedata save, delete
  or recovery, a registry flush) passes one gate first (`sr_savestate_user_write`). While a load
  replays, the gate stops the run before the host file changes:
  `LOADSTATE_STOPPED reason=user-file-write frame=<f> op=<what>`, exit 1, nothing written. In
  save-state mode it notes the first such write, and every later save is refused as
  `SAVESTATE_REFUSED reason=user-file-write`, since loading that state would have to replay the
  write. So in stage 1 a state can only be saved before the game first writes its save data or
  settings; stage 2 carries the Memory Stick in the state.
- **Saving after a load.** With `SR_SAVESTATE_DIR` also set, the loaded run goes on recording, so a
  later save holds the whole run from boot and the checkpoints of the states before it, and its
  load checks each of them.
- **Playing.** On the deterministic clock the game would run as fast as the host can, so in this
  mode each VBLANK waits until the host has spent a PSP display period on it (`src/rt/sched.c`).
  That wait is the host's only: no value the guest reads comes from the host clock. A load's replay
  does not wait. Cheats are refused in this mode, as for `SR_RECORD`.
- `SR_SAVESTATE_DIR` refuses to start without `SR_DETERMINISTIC_CLOCK=1`, in a build with no
  `SR_BUILD_ID` (`no-runtime-identity`), or with `SR_RECORD` or `SR_REPLAY`. `SR_BUILD_ID` comes
  from the Makefile build in a Git checkout (or `SR_SOURCE_COMMIT`); a CMake build and a Makefile
  build outside Git have none, so only the Makefile build in a checkout can use save states.

What stage 1 does not do, by design or not yet:

- A state needs the run to have started in this mode: there is nothing to save from a run on the
  paced clock.
- Loading takes as long as replaying the session unpaced.
- The Memory Stick is not in the state. A session that wrote save data or settings cannot be
  saved (above), and a load reads the stick as it is now: if that differs from what the saved run
  read at boot, the replay goes another way and stops at its first write (`LOADSTATE_STOPPED`) or at
  the save frame (`LOADSTATE_MISMATCH`), with nothing written either way. A stage 1 state holds no
  checkpoint before its save frame.
- One slot per disc, no in-game load key, no launcher switch and no rewind. The key is in the
  SDL3/Vulkan window only.

##### Direct states (developer switch)

`SR_DIRECT_STATE=1` makes the same variables save and load the running guest itself: loading replays
nothing. It is a developer switch for programs that stay inside what a direct state holds today, which is
threads, semaphores, event flags, mutexes, mailboxes, timers, VBLANK handlers, calendar, power, message
pipes, callbacks, memory and its pools, loaded modules, fonts, dialogs, files of the disc, ATRAC music,
sound at 44100 Hz, the display, the GE's software renderer and the pad. The player does not offer it, and a program that decodes MP3 or a
movie is refused by name; so is a state while a Memory Stick file is open. The program must be translated
with resume points:

```bash
make CC=gcc display-smoke-direct-state    # the project's own guest: save, load, compare, every refusal
NK_TEST_TIER=full make CC=gcc display-smoke-direct-state-run    # the same at some ninety save points
```

For a program of your own, add `CODEGEN_USER_ARGS=--state-resume` to its `make all` command, then:

```powershell
$env:SR_DETERMINISTIC_CLOCK = "1"
$env:SR_DIRECT_STATE = "1"
$env:SR_SAVESTATE_DIR = "<your private states folder>"   # F2 writes <disc ID>-direct.nkstate there
# later, a new run of the same executable:
$env:SR_LOADSTATE = "<your private states folder>\<disc ID>-direct.nkstate"
```

| Line on stderr | Meaning |
| --- | --- |
| `DIRECTSTATE_SAVED frame=<f> asked=<f> bytes=<n> threads=<n> path=<file>` | saved, at the first point after the request where every thread could be described |
| `DIRECTSTATE_REFUSED reason=missing-exporter ... detail=<import>` | the program has called that import, and no segment holds the state behind it; the same for the Vulkan GE renderer, Ace Mode, a timing package and a route that is being recorded (`SR_ROUTE_LEARN`). The run goes on; nothing is written |
| `DIRECTSTATE_NOT_HELD import=<name> nid=<nid> first_frame=<f>` | after a refusal, one line for each import the program has called until then that no segment holds. One attempt late in a match names everything a game still needs |
| `DIRECTSTATE_WAITING frame=<f> asked=<f> detail=<why>` | no state can be taken at this moment, and the request stands: some thread is where its host frames cannot be described, a module is starting or stopping, a dialog waits for an answer in the window, or a display list is in flight. After 60 VBLANKs, then every 600, and when a state is asked for again |
| `DIRECTSTATE_REFUSED reason=not-quiet ... detail=<why>` | the run ended while the request still waited; the detail is what stood in the way last |
| `DIRECTSTATE_REFUSED reason=ended ...` | every guest thread had ended when the state was to be taken |
| `DIRECTSTATE_REFUSED reason=not-held ... detail=<segment>: <why>` | a subsystem was in a state its segment cannot hold, at four tries within 84 VBLANKs; the segment and the value are named |
| `DIRECTSTATE_REFUSED reason=not-reached ... detail=<why>` | the run ended before a frame `SR_SAVESTATE_AT` names |
| `DIRECTSTATE_REFUSED reason=<name> frame=start ...` | exit 1 before the guest runs: `no-scheduler` (the run has neither `--sched` nor `--gui`), `no-resume-points`, `clock-not-deterministic`, `no-runtime-identity`, or stale-code detection is on |
| `DIRECTSTATE_LOADED frame=<f> bytes=<n> threads=<n>` | every segment was checked, loaded and saved back to the same bytes, and the guest goes on from that frame |
| `DIRECTSTATE_LOAD_REFUSED reason=<name> detail=<why>` | exit 1 before the guest runs: another executable, runtime build, `CpuState` ABI or disc, another setting that decides guest results (the clock's, `SR_GE_TIMING`, or a GE bisecting switch such as `SR_NO2DZ`), a changed byte, or a value no run saves |

Two limits a program meets easily. One call of `sceDisplayWaitVblankStartCB`, `sceDisplayWaitVblankCB`,
`sceDisplayWaitVblankStartMulti` or `sceDisplayWaitVblankStartMultiCB` refuses every state of that run: no segment holds
a thread inside them yet. And a request waits while a thread is in `sceCtrlReadBufferPositive`, in `sceIoWaitAsync` or in a DMA
copy, so a program that copies by DMA without a pause keeps it waiting.

A direct state holds guest memory, only its pages that are not all zero, so it is private like any
state. It does not hold the Memory Stick. `docs/ARCHITECTURE.md`, "What a direct state has to hold",
lists every piece of state, where it is and what happens to it.

`tests/native/nkstate_selftest.c` (`mingw32-make nkstate-selftest`) saves its synthetic decoder at
frame 12, plays on to frame 24, loads the state in a fresh process and plays on again: both end in
the uninterrupted run's state with the same checkpoint stream, a load and a second save chain, and
each refusal above is named. `display-smoke-run` does the same on the display-smoke guest in the
full runtime (`generate.py savestate`).

#### Running on a disposable Memory Stick

A soak or title route writes to whichever Memory Stick the session resolves.
`tools/isolated_run.py` copies the stick (and optional settings files) into a new folder
under a private work directory, points `SR_MEMSTICK` at the copy, runs your command, and
re-hashes the originals. It prints `ORIGINALS_UNCHANGED: command_status=N` and exits with
the command's own status, or prints `ORIGINAL_CHANGED` naming the first differing path and
exits 121. A setup failure, or a command that cannot be started, exits 120; neither code
collides with the small statuses the wrapped tools use. It does not stop the guest writing;
keep the work directory private, because the copy can hold save data.

The copy is only used by a command that honours an inherited `SR_MEMSTICK`: the bare
runtime and the launcher route (`nk_launch.c` keeps an explicit `SR_MEMSTICK` instead of
resolving a stick) do. A command that sets its own stick bypasses the copy, and the wrapper
then reports `ORIGINAL_CHANGED` after the fact, without restoring anything. `--settings-env`
names a variable the wrapped command itself reads; no settings-path variable is registered in
`env_registry.h`, so it redirects settings only for a command that reads the one you name.

```powershell
python tools/isolated_run.py --memstick <stick> --work-dir <private-dir> -- <soak or route command>
```

#### Judging a long run

One run of any length is only evidence if something states what "healthy" meant.
`tools/soak_audit.py` takes the three artifacts a run already produces — `logs/perf.csv`
(one row per wall second), `logs/stderr_run.log`, and a process-metrics CSV of
`working_set_kb` / `private_bytes_kb` / `handles` sampled on a timer — and answers one
question per assertion with a number:

```powershell
python tools/soak_audit.py --perf logs/perf.csv --proc proc.csv --stderr logs/stderr_run.log --audio
```

| Check | Fails on |
| --- | --- |
| `presenting` | fewer than `--min-presenting` of the seconds after the first presented one, or a gap longer than `--max-stall-s` |
| `cadence` | vblank Hz below `--min-hz` at the 5th percentile of the last `--cadence-tail-s` presenting seconds |
| `memory_working_set`, `memory_private`, `handles` | growth above `--max-growth-pct` after `--warmup-s` samples, **peak** included so a spike that shrinks back still fails |
| `audio` | dropped frames or failed callback puts; the no-host-audio backend's underruns/overruns above `--max-underruns` |
| `audio_drift` | un-consumed audio above `--max-drift-ms` at any point, the queue ending more than `--max-drift-net-ms` ahead of where it started, or a queue that rose at every single window |
| `route` | a route program that ran without reporting `ROUTE_OK` |
| `fatal` | `FATAL`, `ROUTE_FAIL`, `UNRESOLVED_DISPATCH`, watchdog or access-violation markers |
| `compat_patches` | never: it names each temporary compatibility patch that fired (the runtime's `COMPAT_PATCH_REPORT`, #1274), so a defect can be traced to an active patch; `--compat-counts-only` keeps the ids out of a summary you will publish |

Output is one `SOAK_CHECK:` line per assertion plus a `SOAK_AUDIT:` verdict line, and the exit
status is 1 if any assertion failed. Three rules keep it honest: an input it was not
given reports `SKIP` with the reason rather than passing, a quantity the runtime does not
publish is reported as absent, and a run in which nothing was judged (`compat_patches` only
reports) is `verdict=SKIP` with exit status 77, never a pass. `--compat-counts-only` also
names only the kinds of fatal marker, not the raw line, which can carry a host path.

**Audio drift** is the one that was unmeasurable until the telemetry published it. The runtime
reads the queue depth the blocking output paces against in `src/rt/hle_audio.c`
(`hle_audio_queued()`), in the same place it computes the delay from it, and prints one reading per
300 delivered vblanks (about five seconds) behind `SR_AUDIOSTAT`. That depth is the host mixer's
queue less what the mixer holds for its output device: one device pull and a reserve for late wakes,
at first one display period (736 frames), so far as the channel's own period does not already cover
them. Against the 441-frame pulls of WASAPI and the 1024-frame pulls of DirectSound on the reference
PC, a 2048-frame channel holds nothing back, a 1024-frame one holds 89 or 672 frames, and a 256-frame
one 857 or 1440 (64 more on Output2 and SRC, whose rest leaves nothing out). When a blocking output's wait ends later than the reserve covers, the reserve grows by
whole display periods, up to three, for the rest of the run, and stderr says so in one
`AUDIO_RESERVE:` line. A wake later than that gives every channel a second block instead, with another
`AUDIO_RESERVE:` line. A channel
the device has played dry (a pull came while its stream had nothing to give) gets the hold as
silence ahead of its next push; after a late wake that emptied it, the guest's next output returns at
once and its block takes the place of up to that much of the silence. When that push is a counted dropout, `starved_ms` includes the
silence. The time the device stood stopped while a window move or resize held the game is not
silence and is left out, a refused restart and its retry included. The start-up line
`audio: the host device takes N frames at R Hz per pull (T ms, M mixer frames)` gives SDL's chunk
size at the device's rate and the same in 44.1 kHz mixer frames; the hold uses the mixer-frame
figure, or the larger pull the device was measured to take: the widest single pull since the
device last changed, plus the frames a rate-converting stream keeps back. Pulls the device takes
together in a burst change the figure only once such a burst has found a playing channel short. `queued=` in
`AUDIOSTAT_HOST` is the
mixer's whole queue, the hold included, and so are `q_min_ms` and `q_max_ms` in `PERF_AUDIO`,
which leave out only silence queued for the push that reports them. A queue whose stream can
give the device nothing reads 0 everywhere, to the guest as well: a stream that converts the
sample rate keeps its last few frames back, and they are not counted as queued:

```text
AUDIOSTAT_LEAD: vbl=9300 ch=8 outputs=268 queued=8820 lead_ms=200
```

Each host mixer prints the same pair in its own end-of-run or per-window line
(`AUDIOSTAT_WIN` from the mixing backend, `AUDIOSTAT_HOST` from the per-channel one), so a
build has whichever its mixer provides plus the runtime's own:

```text
AUDIOSTAT_WIN: vbl=927 frames=220500 nonzero=89565 duty=40% pushed_total=622848 queued=4410 lead_ms=12
AUDIOSTAT_HOST: state=active driver=wasapi pushed=9841152 ... peak_q=22050 queued=4410 lead_ms=100
```

`lead_ms` is the number that matters over a long run: a queue that only grows is drift, which
is audible as lag building over minutes even while nothing is dropped, and once it reaches the
ring's capacity the push clamps and real guest audio is lost. `queued` is the deepest lead any
channel carried, not the last reading, and `-1` in either field means the backend had no host
queue to be ahead of — absence of a measurement, never a zero. Because a
drift number nobody can parse is the same as no drift number,
`tools/test_soak_audit.py` reads all three format strings out of their C sources and feeds
them to the audit's own patterns, so renaming a field in C fails a test instead of a soak.
`mingw32-make audio-selftest` checks the arithmetic the per-channel mixer publishes it from,
and the HLE selftest's `test_audio_drift_window_reports_the_pacing_value` covers the window the
runtime's own line prints.

The log names the device the sound plays on when the output opens,
`audio: playing on "NAME" (the system's default output)`, and again when the system moves the
output to another device, as it can when a controller with a speaker is plugged in:
`audio: the system's default output changed: now playing on "NEW" (was "OLD")`. The name is read
again after each second of audio the device plays.

The seconds before the guest owns its first frame are the runtime's own index
scan: they are excluded from `presenting` and never counted as a stall.

### Filesystem & I/O (→ SR_DBG_FS)

| Variable | Description |
| ---------- | ------------- |
| `SR_IOLOG=1` | Log file open/read/write operations |
| `SR_STATLOG=1` | Log stat operations |

### Display & Video (→ SR_DBG_VIDEO)

| Variable | Description |
| ---------- | ------------- |
| `SR_VBLOG=1` | Log vblank events |
| `SR_FBSNAP=N` | Every N vblanks: legacy guest-VRAM `snap_<n>.ppm` (route evidence) plus present-truthful P6 `build/snapshots/frame_<n>.ppm` (see below) |
| `SR_FBSNAP_AFTER=V` | Suppress every capture before vblank V (host-side gate only) |
| `SR_FBSNAP_WINDOWS=a-b[,c-d]` | Capture only inside these vblank ranges; names files `frame_v<vcount>.ppm` so windows cannot overwrite each other (legacy `snap_v<vcount>.ppm` still written). Without `SR_FBSNAP` it captures every present inside the windows |
| `SR_EXIT_AT_VBLANK=V` | Terminate cleanly (status 0) at the **end** of vblank V's tick (see above) |
| `SR_FBDUMP=N` | At vcount=N publish the presented frame as `present_source.ppm` and exit; status 0 only if a capture was truly published, else 1 |
| `SR_VRAMDUMP=V[,V...]` | Capture the raw 2 MiB guest VRAM image and GE metadata at up to eight unique presented vblanks; pair with `SR_VRAMDUMP_DIR` |
| `SR_VRAMDUMP_DIR=PATH` | Existing directory for `vram_<vblank>.bin` and `.json` capture files |
| `SR_GESCENE=F` | Dump GE frame `F`'s scene records (one per PRIM: identity, state, model-space vertices); pair with `SR_GESCENE_DIR` |
| `SR_GESCENE_DIR=PATH` | Existing directory for the `gescene_f<frame>.bin` scene dump |
| `SR_VIDEOREC_DIR=PATH` | Record the run: one video frame per VBLANK at the presenter's output size plus the game's mixed audio, on one guest timeline. Needs `SR_DETERMINISTIC_CLOCK=1`; without it the recording is refused ([Recording a video of a run](#recording-a-video-of-a-run)) |
| `SR_VIDEOREC_CODEC=ffv1\|x264rgb\|nvenc\|raw` | Encoder for a recording (default `ffv1`, lossless); `raw` writes unencoded frames and needs no FFmpeg. An encoder that cannot run refuses the recording; it never falls back to `raw` |
| `SR_VIDEOREC_SIZE=WxH` | Output size of a recording, independent of the window (even numbers); default: the window's size at the first recorded present |
| `SR_VIDEOREC_START=V` | Start the recording at VBLANK V (its first presented picture from there on); earlier pictures and sound are not recorded. V is decimal digits only, at most 4294967295; any other value (a sign, a space, a suffix) refuses the recording by name |
| `SR_VIDEOREC_FFMPEG=PATH` | Absolute path of the FFmpeg a recording uses; default: the first absolute `PATH` entry that holds it |
| `SR_DEVELOPER_MODE=0\|1` | Developer mode (the launcher exports its setting): `F3`'s profile HUD and the pause menu's VRAM viewer and Profile page |
| `SR_REDUCE_MOTION=on\|off\|system` | The launcher's Reduce motion choice (it always exports one): `on` makes the pause overlay's transitions cuts, `off` lets them ease, and `system` (the launcher's Automatic), unset or anything else follows Windows' Animation effects as the overlay draws. On Android the launcher sends `on` or `off` for Automatic too, from Remove animations as the game starts |
| `SR_PAUSE_IN_BACKGROUND=0\|1` | The launcher's Pause in background setting (it always exports one): `1` opens the pause menu once the player has been in another window for 400 ms. Never while the game has an Online or Local play session open (in a room or between two); it opens when that ends if the player is still away. Never in an automated, recorded or hidden-window run, or on Android; default: off |
| `SR_NOVBPACE=0\|1` | Vblank pacing mode: unset, empty, or "0" = paced (default); "1" = turbo. Any other value fails closed at startup |
| `SR_DETERMINISTIC_CLOCK=0\|1` | Guest time as a function of the guest's work, never the host clock (#2037). `1` = on; unset, empty or `0` = off. `1` with `SR_NOVBPACE=0`, or any other value, fails closed at startup |
| `SR_DETERMINISTIC_SLICE_US=N` | Guest microseconds the deterministic clock charges per scheduler boundary: 1..100000, default 100 |

For a replayable GE fixture, set `SR_GE_CAPTURE_FRAME=<vblank>` or
`SR_GE_CAPTURE_FRAME=<first>-<last>`. The range form captures the first submitted frame in that
bounded window that meets `SR_GE_CAPTURE_MIN_PRIMS`; it is useful when a deterministic input route
does not submit a display list on exactly the same vblank every run. `SR_GE_CAPTURE_PATH` selects
the private `.ngef` output path. Captures remain private game-derived inputs and must not be
committed.

A capture records each GE run of the frame: where it started, the stall address it had, where it
stopped and how many command words it executed. `ge_replay` stops each run where the captured run
stopped, so a list the game left at its stall address is not run on into the stale words beyond
it. A replayed run that stops elsewhere, or after a different number of command words, fails the
replay by name (exit 3). `--runs` prints one `GE_REPLAY_RUN` line per run, and a list the capture
ends with still stopped is named in a `GE_REPLAY_STALLED` line; the replay does not move a stall
address to finish it. This is capture format version 3. A version 2 capture has no run records and
still loads: each of its lists is replayed to its END, as before, so one that was taken with a
list left stalled has to be captured again. A build from before version 3 refuses a version 3
capture.

### Misc (→ SR_DBG_MISC)

| Variable | Description |
| ---------- | ------------- |
| `SR_FONTLOG=1` | Log font operations: each slot's source, and the guest's reads of the generated `/DATA/FONT` registry subtree (the keys it asks for, the categories it opens, and each font index served) |
| `SR_MPEGLOG=1` | Log mpeg operations. The PSMF media producer also logs one bounded counter line per reporting interval: bytes read, packs, PES packets, per-track PES and access-unit counts, access units that carried no presentation time, resync bytes, both compressed-queue depths, EOF state and failure offset, the disposition census of both tracks (submitted, decoded, delivered, warm-up-held, eos-drained, rejected — plus audio format rejects `arejf` and mono upmixes `aupm`), decoder-error counts, the pipeline presentation clocks (`vpts`/`apts`), the guest-facing presentation points at the getters (`vts`/`ats`), the A/V separation between those comparable points (`avgap`, `vts-ats`), the time of the last submitted access unit minus the last `displaypts` (`vlead`: the pipeline distance inside the output ring when the decoder returns pictures in submit order, and off from it by up to the stream's reorder depth in picture steps when the decoder reorders), displaced ring times (`vlost`), the last `displaypts` (the time of the delivered picture's own access unit as the decoder reports it, or the oldest submitted time when the decoder reports none), and the drain flags — enough to classify every decoded picture and locate the first boundary that stops a movie without attaching a debugger |
| `SR_MPEGAV=1` | Measure the A/V offset where a viewer perceives it, not at the getters (issue #279); `SR_MPEGLOG` also turns it on. Diagnostics only: nothing in the guest changes. Each decoded picture the guest receives (`scePsmfPlayerGetVideoData`, or `sceMpegAvcCsc` writing a `sceMpegAvcDecodeYCbCr` picture) and each audio block (`scePsmfPlayerGetAudioData`, or `sceMpegAtracDecode` decoding into the guest's buffer) is remembered in a 32-entry ring per stream with its guest byte range, 90 kHz pts and delivery time. The first later `sceDisplaySetFrameBuf` flip (immediate, or applied at VBLANK) whose frame overlaps a picture's range is its presentation, at that guest time; the first `sceAudioOutput*` submit overlapping a block is its play time, taken as the guest time of the submit plus the host queue lead ahead of it (`sr_audio_queued` before the push, 44.1 kHz frames), and `-1` (no host queue) is reported as not measured, never as a lead of zero. A stream's offset is play time minus pts in microseconds; the A/V offset is the video offset minus the audio offset, averaged per 5 s window of guest time. A `PSMF_AV_PRESENT:` line is printed per window (`win`, `end_us`, sample counts `vn`/`an`, `voff_us`, `aoff_us`, `av_us`; `na` where a stream had no measured sample), and `PSMF_AV_PRESENT_FINAL:` at `scePsmfPlayerDelete` and at process exit with the totals: `vdel`/`adel` delivered, `vmatch`/`amatch` matched, `vunmeas`/`aunmeas` matched without a measurable time, `vsuper`/`asuper` overwritten before they were presented or played, `vevict`/`aevict` pushed out of the ring, `vnospan`/`anospan` with no usable byte range, `vpend`/`apend` still waiting at the report (delivered = the sum of those six), `vbnd`/`abnd` presents or submits seen and `vhit`/`ahit` those that matched something, delivery-to-present latency (`vlat_mean_us`, `vlat_max_us`, and `alat_*`), and `av_min_us`, `av_max_us`, `av_mean_us` over the windows with both streams, `av_first_us`, `av_last_us` and `drift_us` (last window minus first, needs two). Each window line also gives `alead_us`, the mean host queue lead its matched audio blocks met, and `av_submit_us`, the A/V offset with that lead left out: video at the flip against audio at the guest's `sceAudioOutput*` submit, two boundaries a PSP has too. The summary gives `alead_mean_us`, `alead_max_us` and `av_submit_mean_us`. `av_us` is `av_submit_us` minus the lead, so an `av_us` that is all lead comes from our output stage, not from the guest's timing. Reading a run: a flat `av_us` across windows is no drift; a falling or rising `av_us` is one stream running slow against the other. `vmatch=0` with many `vsuper` means the title copies or composites the movie before presenting it, so the picture cannot be matched by address and the video side is not measured, not in sync. An `sceMpegAtracDecode` block that the title copies into its own output buffer before playing it is matched by its bytes instead of its address; `acontent` counts those matches |
| `SR_DLGLOG=1` | Log dialog operations |
| `SR_CBLOG=1` | Log callback operations |
| `SR_SYSLOG=1` | Log system calls |
| `SR_WAKELOG=1` | Log thread wakeup events |
| `SR_HLE_DIAGNOSTICS=1` | Enable the retained title-scoped HLE diagnostic reads only for a validated `codegen_profile: "hst"` build; generic and public fixture profiles remain inert |
| `SR_REAL_MODULE_START` | Unset runs translated `libfont.prx` and runtime-placed modules the host does not serve. At manifest addresses the host keeps the player and MPEG. A skipped start logs `PRX_MODULE_HOST_SKIPPED_STOP` at stop and runs no stop entry. Developers can set `own` to run the game's [movie libraries](LLE_FIDELITY_ARCHITECTURE.md#implemented-boundary-today-public-source) (`scePsmfPlayer`, `scePsmf`, `sceMpeg`) at either placement, including their stop entries. The draft froze in the first Hot Shots Tennis movie. Before changing the default, run Hot Shots Tennis and LittleBigPlanet with `own`. In each, play the first movie to the end with sound, test a skip and play a second movie. `1` allows any translated start. `0` blocks all starts, including libfont. Other values warn once and use the default. If libfont cannot start, the runtime reports `LIBFONT_STARTUP_UNAVAILABLE`, leaves readiness alone, writes `libfont-startup-unavailable` to `SR_BOOT_EVENT_FILE` and exits with status 11. `sceKernelLoadModule` resolves relative paths against the calling thread's current directory. Unknown module IDs return `SCE_KERNEL_ERROR_UNKNOWN_MODULE`. |
| `SR_USER_DATA_ROOT=ABSOLUTE_PATH` | The per-user data directory, which is the one font root: the runtime reads the imported font cache at `<this>/fonts/v2` for the `flash0:` font device and the HLE `sceFont` shim. The launcher sets it for the child, overriding any inherited value. Unset uses the platform per-user directory; a runtime root does not move it. A relative or empty value is named once on stderr (`flash0: SR_USER_DATA_ROOT ...`) and skips the user-imported source, so the project font is served; it never falls back to another root. "Unreadable" means the environment read itself failed (the process could not read its own environment); that is named the same way, and skips the source too. Only an absent variable takes the platform directory. |
| `SR_GAME_TITLE=NAME`, `SR_DISC_ID=ID` | The game's name (its PARAM.SFO TITLE) for the window caption and the pause overlay, and the disc ID the pause overlay shows ([#1159](https://github.com/Jstar269/nakagawa-recomp/issues/1159)). The disc ID also decides whether a texture pack whose `textures.ini` has a `[games]` list is read: one that names other games only, or any game when `SR_DISC_ID` is unset, is refused. The runtime drops control characters and malformed UTF-8 from the name. The launcher sets both for the child, empty when it has none, so an inherited value never names another game. Unset or empty captions the window "Nakagawa Recomp" alone, and the pause shows "Paused" and no disc ID. |
| `SR_UI_ROOT=PATH` | The player's folder, where the pause overlay finds the UI fonts (`assets/fonts/ui`) and, if one was put there, the SDL3_ttf library. The launcher sets it for the child. Unset or empty tries the runtime's own folder only; a run started without the player that wants the pages sets it to a folder with `assets/fonts/ui`, such as the source tree. Only a test build also reads the fonts from the working directory. When no folder has them the pause shows the frozen frame without its pages and says why once (`SR_PAUSE: the overlay pages are unavailable ...`). The same fonts draw the Ace UI's text, readout and notice, the cheats marker and the render notice, so such a run loses those too: each Ace feature reports itself unavailable with the reason, and with no cheats marker drawn no cheat is applied for the rest of the run. |
| `SR_LAUNCHER_DISPLAY_BOUNDS=X,Y,W,H` | Desktop bounds of the display that holds the launcher window, set by the launcher (SDL display IDs are per process, so it passes bounds). The game window, windowed or fullscreen, opens centred on the display that contains the centre of that rectangle. Empty uses the primary display; a malformed value, or one no display contains, also uses the primary and says so on stderr (`sdl3vk: ... opening on the primary display`). |
| `SR_FONTDIR=ABSOLUTE_PATH` | Override the project font directory (relative values are rejected; unset uses the executable's sibling `font`). The `flash0:` font device and the HLE `sceFont` shim both serve the slot files named in `src/core/nk_font_slots.h`, from the user-imported cache first and then from this directory. A cache file is served only when its manifest vouches for it (listed, size and SHA-256 match, accepted by the reader as that slot); otherwise the slot falls through to this directory with a named `flash0:` refusal. This directory never serves files from an imported cache (a directory holding `manifest.json`, or the cache itself); `SR_FONTLOG=1` names each slot's source |
| `SR_DATAROOT=ABSOLUTE_PATH` | Override the extracted-XB data root (relative values are rejected; unset uses the executable-anchored HST tree). The executable-anchored root and walked descendants reject reparse points; an explicitly configured root is operator-trusted and may be a junction for a staged long-path fixture. Access-time replacement races inside that trusted root are not a containment boundary. |
| `SR_FSDIR=PATH` | Legacy flat `fs/` source for one-time read-open import into the unified Memory Stick root; relative paths, including `.`/`..`, are resolved against the current directory. Write/create never creates under this root |
| `SR_MEMSTICK=PATH` | Canonical host Memory Stick root shared by ordinary `sceIo*` `ms0:` I/O and savedata (default `memstick/`). Point it at a folder on the computer, never at a real Memory Stick, an SD card or a network drive: the game writes and deletes files there. On Windows the launcher refuses by name a value that names a device (a path under the `\\.\` device namespace, or a folder named `NUL` or `COM1`) instead of falling back to the default stick. Before creating or probing the folder, the launcher resolves links, junctions and `subst` drives and refuses the top folder of a drive, share or mounted volume (`/`, `/media/<user>/<card>`). On Windows it also refuses an explicit folder on a removable drive, network drive or share, CD/DVD or unknown drive, or a folder whose drive it cannot check (#3739). On Linux and macOS the launcher checks for the top folder and leaves the volume type unchecked. Nakagawa-created save subfolders such as a portable copy's `data/saves` can still live on a removable drive. These checks apply to the launcher. The bare runtime and `nk_cli bringup` use the inherited value directly. |
| `SR_HOST_TIME_ZONE=MINUTES,0\|1` | Set by the launcher from the host's local time zone: the standard offset from UTC in minutes and whether daylight saving is on now. The runtime adopts it as the console's time zone and daylight saving only when the registry overlay does not exist yet or is invalid (that save moves the invalid file to `system.json.corrupt`), and saves it there; an overlay that exists but cannot be read gets nothing seeded and is left in place; an empty or malformed value keeps the measured seed (-300, on) |
| `SR_SYSTEM_REGISTRY=PATH` | Overlay file of the virtual PSP system registry: every `sceReg` change a game saves with `sceRegFlushCategory`/`sceRegFlushRegistry`, as schema-versioned JSON replaced atomically (default `registry/system.json` in the per-user data directory). A corrupt file is reported, ignored, and moved to `<file>.corrupt` on the next save (at start-up, when `SR_HOST_TIME_ZONE` seeds the time zone); a file that cannot be read is reported and left in place, and no save writes over it in that run |

### Scheduling & Behavior

| Variable | Description |
| ---------- | ------------- |
| `SR_VBLANK_Q_US=N` | Host-clock vblank quantum in microseconds. In the default paced profile it does **not** produce vblanks -- the scheduler's rational 60000/1001 source is the only producer -- and only sets the threshold at which a yield is counted as late vblank *service* (reported as `vbl_late_service_yields` by the spin watchdog). It is not a vblank source in any mode: turbo and the deterministic clock take theirs from guest time (#2037) |
| `SR_WATCHDOG_EXIT=N` | Abort after N vblanks with no new frame; a firing is a NO-NEW-FLIP observation, not a hang verdict -- classify it with the display counters, thread dump, and MPEG/PSMF activity the watchdog prints |
| `SR_GE_THREAD=1` | Developer switch (issue [#4276](https://github.com/Jstar269/nakagawa-recomp/issues/4276)), off by default: in a paced run, display lists run on a host thread of their own beside the guest ([The GE thread](ARCHITECTURE.md#the-ge-thread)). The turbo and deterministic clocks, a verify build, a GE capture, a draw observer, a store watch, the GE flight-recorder events, the enqueue and transition traces, a scene consumer, a motion tap and the movie texture measurement keep the synchronous path and say so. Startup prints `GE_THREAD: on, ...`; the run ends with one `GE_THREAD: lists= runs= run_ms= waits ...` line that names, for each reason, how often and for how long the guest's thread waited for the GE. `SR_PERF` counts nothing the GE thread does: its `run_ms` is that line's |
| `SR_GE_TIMING=1` | Opt-in GE completion timing (issue #1296), off by default. A display list that reached its END completes -- finish callback, `sceGeDrawSync`, `sceGeListSync` -- only once guest time passes its cost on one serial GE timeline; the callback is delivered as an interrupt, and the peeks read 2 until it is handled. The cost model in `src/rt/ge.c` is in GE clocks (the bus clock, converted at the emulated bus clock) and its numbers were measured on a PSP-3000 with `CASE=ge-timing` (PR #1321) and `CASE=ge-time-*` (issue #6092): per list, command word and PRIM, per vertex by its bytes, weights and lights, per row by the 64-byte blocks it touches, per texture line loaded, per patch section, palette loads and block transfers. Classes no measurement covers are charged as the nearest measured class and tagged `UNMEASURED_NEAREST` in the source. [The GE time model](#the-ge-time-model) says how close it is and what is missing. Startup prints `GE_TIMING: on, GE time model measured on PSP-3000 ...` |
| `SR_WAIT_TIMING=1` | Opt in to fitted deadlines in any mode (#6101). Only `1` enables it. This covers DelayThread and DelaySysClockThread with and without callbacks, and timed WaitSema, WaitEventFlag, ReceiveMbx and WaitThreadEnd without callbacks. AllocateTlspl also uses the semaphore fit. PSP-WAIT-KINDS-001 measured 10 and 500 us at 222 and 333 MHz. A 10 us delay targets 231 and 220 us respectively. Other inputs are estimates. A signal can win until the extended timeout, an unmeasured choice. Time left uses the original limit. Dispatch can be later. Alarms, virtual timers and internal waits keep their deadlines. |
| `SR_DELAYLOG=1` | Count `GUEST_DELAY` lines with `requested_us` from 1 to 200 for short pauses. Each request logs once, even if a callback interrupts it. For paced idle waits before VBLANK, subtract `requested_ns` from `elapsed_ns` on each `HOST_WAIT` line to measure host lateness. Logging itself can affect timing. |
| `SR_AUDIO_DISABLED=1` | Disable audio output (null backend). `SR_AUDIO_BACKEND=null` (or `none`, `0`, `off`) does the same; `SR_AUDIO_BACKEND=dummy` keeps the device open on SDL's dummy driver. `SR_HEADLESS=1` also selects the null backend unless `SR_AUDIO_BACKEND` is set |
| `SR_AUDIODUMP=PATH` | Debug only, off by default. Write the device mix (every channel's stream after the master gain, as SDL is about to submit it) to a 16-bit PCM WAV at the device's own rate and channel count. The header is patched once per second of audio data and at close, and a stats line (`AUDIODUMP: ... frames= silent_frames= clipped_samples= peak= dropped_frames=`) is printed there. `dropped_frames` counts the frames the dump was offered but did not write, whether past its size limit, after a changed device format, or after a failed write; the first refusal prints one line. The file is closed at a normal exit and at `SR_EXIT_AT_VBLANK`, with or without `SR_AUDIOSTAT`; a runtime that is killed, crashes, or ends on another path that skips `atexit` (`sceKernelExitGame`, the watchdog, a route failure) keeps the last once-a-second patch, so up to a second at the end lies past the header's length. It runs on SDL's audio thread and does file I/O there, so it changes host pacing; never compare timing with it on. Audit the file for silence, clipping, gaps and sample rate |
| `SR_HEAP_BASE=HEX` | Override heap base address |
| `SR_PARTITION_TOP=HEX` | Override partition top |
| `SR_CALLCOUNT=1` | Enable call counting |
| `SR_CBLOG=1` | Log callback create/register/notify/dispatch to stderr |
| `SR_PGD_KEYS=PATH` | Not read by any build: the disc PGD reader (`src/rt/pgd.c`, always on) takes the per-file key from the game at run time, never from a file. Only the private backend that was retired on 2026-10-25 read this variable. Console-bound PGD files also need [your PSP's Fuse ID](SETUP.md#console-bound-content-your-psps-fuse-id). |

There is no `SR_HLE_CONTINUE` switch. In a scheduled game run, an unimplemented NID is fatal;
returning zero would turn an unknown operation into phantom success. Register the NID with real
semantics. Non-PLT dispatch misses are never silent and carry no switch: the miss is logged
(`DISPATCH_MISS_NEW`), only analyzer-owned executable spans may execute, and any rejection
terminates the run.

### The GE time model

`SR_GE_TIMING=1` charges each display list the time a PSP's graphics chip (the GE) would take. `make
ge-time-model-selftest` shows how close that is: it builds the display lists of all 429 published cells of
`PSP-GE-TIME-001` to `-005` and `PSP-GE-TIMING-001`, and prints the PSP's number, the model's and their ratio. Every
cell is as close as two boots of the same PSP-3000 were to each other: 1.8 to 6.8 % by group, 0.4 % for palette
loads, plus half of the last published digit. The model's constants are fitted to those cells, so this shows that one
set of rules holds all of them. It does not show that the rules are right between the cells, or on a game.

The model is off by default, and Authentic does not use it. This is what is missing before it could (issues
[#6092](https://github.com/Jstar269/nakagawa-recomp/issues/6092) and
[#1296](https://github.com/Jstar269/nakagawa-recomp/issues/1296)), the largest effect on a 3D game first. The order
is a judgement from what such a game draws, not a measurement.

| Missing | Why it matters | The smallest PSP test |
| --- | --- | --- |
| Transformed triangles by size, with a texture, depth and blending | Nearly every pixel of a 3D scene. Only untextured right triangles that start at multiples of their width are measured. The model charges a triangle row as a sprite row of that place and width. An 8888 row of 16 pixels with depth costs 5 clocks at x = 0 (measured) and 17.5 at x = 8 (the rule carried on) | The 24 cells `tri-*`, `tri-tex-*` and `tri-tex-bz-*` that `ge-time-misc` has and never reached. Two new ones: `z-w16-8888` with its sprites moved 8 pixels right, and `tri-tex-bz-16` with a slanted left edge |
| State changes between primitives | A 3D game changes texture, palette, blending, matrices or lights between most draws. The model charges only the command words (2.03 clocks each). Whether the GE first finishes the pixels under way is unknown | The 6 cells `sw-tex-clut-*`, `sw-sync-*` and `sw-blend-*` of `ge-time-misc`. Two new ones of the same form: a world matrix, and another frame buffer address, before each sprite |
| Textures in eDRAM, DXT3 and DXT5, and swizzled textures made smaller | Common places and formats, and distant surfaces are always made smaller. They are charged as main memory, as DXT1, and by the lines they touch | The 21 cells `ge-time-texture` skipped after `8888-512-x4`, in a launch without that cell |
| The CPU and the GE sharing the bus | In a game the CPU reads and writes memory while the GE draws. Every cell was measured with the CPU waiting, so the model is a lower bound here, and the CPU's own loss is not charged either | 6 cells: `c-8888-512` (reads main memory) and `w64-8888` (eDRAM only), each with the CPU in a loop inside its cache, reading uncached memory, and writing it. Count the CPU's loops as well |
| Vertices that need two or three steps at once | Characters are skinned and lit, and often indexed. The model takes the longest of reading, skinning and lighting. That holds for each step with reading; skinning with lighting, and either with an index, is unmeasured | 4 cells: 4 weights with 1 and with 4 point lights, and 16-bit indices with 4 weights and with 4 point lights |
| Clipped, culled and off-screen triangles | About half of a closed model faces away. The model charges their vertices and nothing else | 4 cells of 64-pixel triangles: all culled, all outside the scissor, all outside the drawing region, and all crossing the near plane |
| A texture switch on small primitives with a swizzled texture | The 32 clocks more for each of the first 8 lines are measured on linear textures only, and games mostly use swizzled ones | `sw-flush-8888` and `sw-flush-t8` with a swizzled texture |
| Patches larger than 30 x 16 pixels, with a texture or lights | Few games draw patches, but those draw whole floors or water with them. The model compares a tile's pixels with its share of the section | 3 cells: `bez-4x4-8` at 240 x 128 pixels, plain, textured and lit |
| Block transfers by direction and size | Usually a few a frame, for copies of the frame buffer. Transfers to main memory are charged as transfers to eDRAM | The 48 cells `x*` of `ge-time-misc`, or its 8 of 512 x 128 alone |
| A whole frame | The errors of the rules can add up or cancel | One frame of a homebrew scene with known display lists: its time on the PSP against the model's |

Two smaller points are open as well. A palette load measured 65 to 201 clocks where the address is written once, and
84 to 227 where it is written before each load. The model adds 20 clocks for the address, a fit across two runs. And
all numbers come from one PSP-3000: no other PSP model was measured.

## Interpreting the audio-thread semaphore trace

PSP thread UIDs are allocated at runtime and can change between runs. Identify this worker by its
guest entry address, `0x00082a14`, rather than by a UID such as `0x133` or `0x134`.

The generated guest logic disproves the earlier "WaitSema retries without SignalSema" theory:

- helper `0x00086d9c` waits at `0x00086df0` and unconditionally signals at `0x00086e54`;
- helper `0x00082f14` waits at `0x00082f5c`, scans state, and unconditionally signals at
  `0x00082fbc`; only its `sceSasCore` work is conditional.

Generic `HLE: calling` lines are emitted once per `(uid, nid)`, while the WaitSema handler can
emit a line on each call. A repeated `count=1 need=1` line therefore does not show that no signal
ran between waits; it shows an immediately satisfiable wait. Trace both handler bodies or the
guest PCs before inferring a missing branch.

## Audio-observation sampling traps

Two sampling traps produced a false "voice audio is silent" diagnosis for a short title/logo
voice sting. Both are methodology lessons, not game-specific behavior:

- **Sparse sampling of audio pushes can miss short audio windows entirely.** A log that samples
  only some push calls (the first few, then power-of-two call counts) can let a short voice/SE
  window (tens of vblanks) fall entirely between sampled calls, so "every sampled push was
  peak 0" does not prove silence. The runtime has no such push logger now; the
  `SR_AUDIOLOG` and `AUDIO_PUSH` lines that described one never matched the source. When testing a short audio event, log by
  semantic trigger (keyon) or over a bounded vblank window around the event instead.
- **A VAG voice slot can legitimately begin with a zero block before real ADPCM data.** Dumping
  only the first 16 bytes at keyon (or decoding only the first 28-sample block) can classify a
  live stream as zero/silent. The decoder's second block at source offset `+0x10` is the first
  data block. Under `SR_SASLOG=1`, `SAS_VAG_B0`/`SAS_VAG_B16` capture both blocks per voice
  (bounded, two per voice), and `SAS_MIX_V` shows whether voice position advances across grains.

## CLUT start offset

Do not change the renderer's `((clut_fmt >> 16) & 0x1f) << 4` start calculation based on the old
scan-note hypothesis. PPSSPP's
[`getClutIndexStartPos`](https://github.com/hrydgard/ppsspp/blob/f0baf3ade7bcb6c86f0835962b36eb4e51559d8f/GPU/GPUState.h)
uses the identical expression: the start field selects a 16-byte unit, not an individual
palette entry. Both renderers share this decode path. A palette bug still needs draw-level
evidence, but `<< 4` itself is not one.

## Memory Watch System

The debug framework supports watching specific memory address ranges. When `SR_DBG_MEM` is enabled, any read/write to a watched address is logged.

### Startup Instruction Trace Window

`SR_TRACE_PC=<low>:<high>` limits the instruction trace to the inclusive guest-PC range. The runtime
arms this window during initialization, so it can capture startup code before the first vblank; later
vblank markers place records on the frame timeline. Use a trace-enabled build or the manager's
instruction-trace option to open the underlying instruction trace. Set `SR_TRACE=<path>` to choose
the window output file and `SR_TRACE_LIMIT=<count>` to stop recording after a bounded number of
records.

### Range Watch Without Code Changes

For a temporary range watch without editing the runtime's watch table, set
`SR_WATCH=<address>:<length>`. The range is half-open, `[address, address + length)`, and may be written in decimal or with a
`0x` prefix. Each AOT or interpreter store that overlaps it is reported to stderr with its guest
PC, starting address, value, width in bytes, and most recently delivered vblank:

```powershell
$env:SR_WATCH = '0x08800000:4'
```

Output uses `SR_WATCH: pc=... addr=... val=... width=... vblank=... ra=... sp=... thread=... old=...`.
A vblank value of zero means no vblank has been delivered yet. The fields after `vblank` were
appended for #2809, so a filter written for the shorter line still matches its prefix:

- `ra` and `sp` are `$ra` (`r[31]`) and `$sp` (`r[29]`) of the running thread's register file at
  the store, or `none` when no register file is current. A store inside a promoted run of a
  `--promote-registers` build sees the values written back at the start of that run, and an
  HLE host store names the thread that made the call.
- `thread` is the running thread's UID, `0x00000000` when no thread is current.
- `old` is the bytes the store replaced, read just before it in the same layout as `val`. A
  VRAM store reads them through the CPU read-prepare path, as a guest load would; that read
  happens only for a store the armed range covers, and it can make the renderer read VRAM back
  where the store alone would not, so a watch over VRAM changes GPU synchronization.

The watch is inert when unset. With it unset, a store takes the inline fast path or, in a slow
store helper, one predicted-false flag check; an armed store goes whole to one cold out-of-line
helper.

### Sampling guest state per vblank

A store watch says when a value changed; a timing comparison also needs the value at every
vblank, including values inside objects whose address is only known through a pointer. Set
`SR_SAMPLE_SPEC` to a file of lines `<label> <type> <address> [<offset>...]`. The sample starts
at `<address>`; each `<offset>` reads the guest word there as a pointer and adds the offset.
`<type>` is `u8`, `s8`, `u16`, `s16`, `u32`, `s32` or `f32`. `#` starts a comment.

```text
updates   u32 0x08a00010          # a global
clock     f32 0x08a00020 0x1e0    # field 0x1e0 of the object the global at 0x08a00020 points to
```

At the end of every serviced vblank, at the same point `SR_EXIT_AT_VBLANK` is checked, one CSV
row `vblank,<value>...` is appended to `SR_SAMPLE_OUT` (default `samples.csv` in the runtime's
working directory). The cell stays empty if any read in the sample touches VRAM or leaves
readable guest memory. A spec line the reader cannot use (unknown type, bad number, more than 32
samples or six offsets) stops the run before it starts. Sampling reads guest memory and never
writes it, so two runs of the same route are comparable. Addresses are guest addresses, so a spec
belongs with the private route it measures and is never committed.

### Looking at guest memory while the game runs

`SR_DEBUG_COMMANDS=<file>` reads commands from a text file while the game runs (#2809). Create the
file first (it may be empty), start the run, then add lines to it from another window. Each complete
line runs once, at the end of the next vblank:

```powershell
$env:SR_DEBUG_COMMANDS = 'debug-commands.txt'
# from another PowerShell 7 window, in the same folder:
'find u32 100 0x08800000 0x1800000' >> debug-commands.txt
```

| Command | What it does |
| --- | --- |
| `find <type> <value or any> <address> <length>` | Finds every aligned value in the range that equals the value, or takes them all with `any`. |
| `compare <same, changed, less, greater or value>` | Reads the last find's range again and keeps only the matches that did that since the last `find` or `compare`, or that now equal the value. |
| `peek <type> <address> [<count>]` | Shows up to 256 values. |
| `dump <address> <length> <name>` | Writes the bytes to `logs/debug-<name>.bin`. An existing dump is never overwritten. |
| `watch <address> <length>` | Moves an armed `SR_WATCH` to another range. It does not arm one: start the run with `SR_WATCH`. While `SR_FLIGHT` records its `watch` class the range stays, because a recording holds one range. |

The types are those of the sampler above, and `#` starts a comment. So a counter that nobody has an
address for takes a `find u16 any ...`, then a `compare greater` after each time it went up, until few
matches are left.

Results go to `logs/debug_commands.txt` in the run's folder, written anew by each run, and never to
stderr, because a game's log can end up in a problem report. The results and dumps are game memory:
keep them private. A command that cannot run says why there and the run goes on. A run whose command
file or log cannot be opened stops at its first vblank. No command writes guest state. A range in VRAM is
read as a guest load would read it, so it can make the renderer bring VRAM back first, and a `find`
over all of RAM holds the game up for a moment. Add lines to the file, do not rewrite it: a file that got
shorter is read again from its start. Windows PowerShell 5 writes `>>` as UTF-16, which is refused as
not plain ASCII; use PowerShell 7 or `Add-Content`.

### Adding Watches in Code

```c
#include "debug.h"

// At startup, add watches:
sr_add_mem_watch(0x002cf6dc, 0x002cf6e0, "asset_bucket");
sr_add_mem_watch(0x002de908, 0x002deb60, "param_name_bucket");
```

### Programmatic Usage

```c
// Check if an address is watched (returns 1 if logged)
sr_check_mem_watch(addr, val, 1/*write*/, pc);

// Or use the macro for conditional logging
if (SR_DBG(SR_DBG_MEM)) {
    dbg_mem(addr, val, 1/*write*/, pc);
}
```

When a transient buffer's address changes between runs, watch the written value instead:

```powershell
$env:SR_VALUE_WATCH_0 = '0x440b4000,PANEL_X0'
```

`SR_VALUE_WATCH_0` through `SR_VALUE_WATCH_15` accept an unsigned 32-bit value and label.
Matches are reported as `MEM_VALUE_WATCH[...]` with the destination address, value, and guest PC.
Address and value watches share the 16-entry watch table. Value watches are diagnostics only and
do not change guest memory or execution. Configuring a watch explicitly enables its focused log;
`SR_DEBUG=MEM` is not also required.

For a bounded register snapshot at one exact writer, add
`SR_WATCH_CONTEXT_PC=0x<guest-pc>`. `SR_WATCH_CONTEXT_LIMIT` defaults to one and may be set from
1 through 1024. A snapshot is emitted only when an address/value watch matches at that PC; it
includes all GPR/FPR raw values and does not pause or alter guest execution. This is useful when a
dynamic buffer value identifies the final writer but its source operands must be traced further.
For a writer shared by several values, `SR_WATCH_CONTEXT_FPR=<index>,0x<raw-value>` adds an exact
raw FPR-bit condition (for example, `20,0x436e0000` selects `f20 = 238.0f`).

When the value itself is common enough that a value watch would flood a long route, use
`SR_STORE_CONTEXT_PC=0x<guest-pc>` instead. It emits a bounded register snapshot only for a store
originating at that exact generated-code PC, without logging other writes. `SR_STORE_CONTEXT_LIMIT`
defaults to one and accepts 1 through 1024. `SR_STORE_CONTEXT_MEM=<gpr>,<offset>,<words>` optionally
dumps 1 through 32 guest words relative to a GPR; for example, `16,0x24,7` snapshots seven words
starting at `r16 + 0x24`. These switches are observational and do not pause or modify execution.

To correlate a decoded through-sprite with the guest code that builds its dynamic vertices, set
`SR_GE_ARM_RECT=x0,y0,x1,y1`. When GE observes that exact integer rectangle it adds deduplicated
write watches for both source vertex records. Later reuse of those records is reported through
the normal `MEM_WATCH[...]` log with the exact guest writer PC. The shared 16-range watch limit
still applies, and the option never changes vertex data or rendering.

## Flight Recorder (`SR_FLIGHT`)

`SR_FLIGHT=<classes>;<limit>` retains the last `<limit>` (at most 4096) structured events of the
named classes (`hle`, `unsupported`, `sched`, `prx`, `fault`, `fatal`, `media`, `ge`, `present`,
`watch`, `service`) and writes a bundle to `SR_FLIGHT_OUTPUT` (default `flight-recorder.json`). The schema is
`assets/flight_recorder_schema.json`; `tools/flight_diff.py` validates and compares bundles. A build
with `NAN_TRAP=1` also records each `SR_NAN_TRAP` origin into the `fault` class (see the NaN section).

`terminal.reason` names what ended the run:

| Reason | Meaning |
| --- | --- |
| `running` | No terminal yet. The bundle is rewritten at each named refusal (at each power of two of the refusal count), so a run killed later reads as still running. |
| `exit` | Normal exit; `arg0` is the exit status. |
| `budget` | `SR_EXIT_AT_VBLANK` was reached; `arg0` is the vblank. |
| `hang` | The no-frame watchdog (`SR_WATCHDOG_EXIT`) aborted; `arg0` is the vblanks without a new frame. |
| `fatal` | A fatal event; `kind` names it. |
| `unsupported-nid` | An NID with no handler ended the run (`kind` 13). |
| `trigger` | The `SR_FLIGHT_TRIGGER` mode matched (schema 7). `sequence` is the matched event, `kind` its kind, `arg0` the mode's argument. The run kept going. |

The pause menu's **Mark a problem here** (#3404) writes one line to the run log,
`SR_MARK: problem=<audio|video|input|other> utc=<time> run_ms=<host ms since the run started> vblank=<count>
mode=<authentic|enhanced|ace>`, which the local problem report lists first. The launcher keeps the last 16 MiB of a run's log; the marks from
before that (the last 64) stay at its top, after a line that counts them. With the `present` class on it is also a
problem-mark event (kind 38): what went wrong (`arg0`: 1 sound, 2 picture, 3 controls, 4 something else), the VBLANK
count (`arg1`), the host milliseconds (`arg2`) and the play mode (`arg3`: 0 Authentic, 1 Enhanced, 2 Ace).
`SR_FLIGHT_TRIGGER=checkpoint:38:1:0` keeps the events up to the first mark. A mark is an event like any other, so
`tools/flight_diff.py` reports a divergence between a run with a mark and one without.

A lost graphics device is present event kind 39: `arg0` numbers the loss in the run and `arg1` is
0 when seen, 1 when restarted, or 2 when the restart was given up. Kinds 32–36 remain service
events, kind 37 is the movie caption, and kind 38 is the problem mark.

A named refusal is a call answered with its registered error while the guest keeps running. It is
never the terminal record. It is an `unsupported` event, counted in the bundle's `refusals` block:
`count`, `first_nid` and `first_pc` (the first refusal, in its own fields), and `nids`, the distinct
refused NIDs in first-seen order with a count each (up to 32; further NIDs are counted in
`nids_unlisted`). Schema 1 to 4 bundles froze at their first refusal (`unsupported-nid`, kind 2), so
they cannot show what ran after it. The private triage tooling reports those as frozen at
a refusal; that grouping is not part of this repository.

The event ring keeps only the newest events. A thread that blocked minutes ago, while other
threads kept producing GE or audio events, has fallen out of it. So every schema 6 bundle, the
provisional `running` ones included, also has a `threads` block: one entry per guest thread
that exists when the bundle is written (deleted threads are left out, at most 128). It is the
state at the cut. It needs no event class of its own and costs nothing until a bundle is
written. A runtime with no
scheduler writes an empty list. Every value is a number or a fixed word; nothing comes from guest
memory.

| Field | Meaning |
| --- | --- |
| `uid`, `priority` | The thread and its current priority. |
| `state` | `dormant`, `ready`, `running`, `wait-delay` or `wait-object`. |
| `suspended` | `true` while `sceKernelSuspendThread` is in effect. |
| `why` | Why a waiting thread is parked, as `sched_dump_threads` names it: `sleep`, `delay`, `vblank`, `ctrl`, `thread-end` or `object`. `none` when it is not waiting. |
| `wait_type` | The PSP waitType `sceKernelReferThreadStatus` reports (for example 3 semaphore, 4 event flag). 0 when not waiting. |
| `wait_object` | The UID the thread waits on. 0 outside an object wait. |
| `block_nid` | The import the thread last blocked in. `null` if it never blocked, or if its last block happened outside any import. |
| `pc`, `ra` | The saved `pc` and `$ra`. The running thread reports the live ones. |
| `waited_us` | Guest microseconds since the current wait began. `null` when not waiting. |
| `deadline_us` | Guest microseconds left on a timed wait. `null` for an untimed wait or no wait. |

`tools/flight_diff.py` prints each side's waiting threads after its verdict, also when the pair
is incomparable because a window slid. A thread stuck in an allocation, for example, reads as
`uid=0x110 why=object wait_object=0x... block_nid=0x... waited_us=...`. The block is reported,
never compared.

### Trigger modes (`SR_FLIGHT_TRIGGER`)

By default the record runs to a terminal, so a long run keeps only its last `<limit>` events. A
trigger mode stops it at a chosen event instead. `SR_FLIGHT_TRIGGER` selects one mode. Without it
the mode is `none` and the recorder behaves as before. A mode matches only events of the enabled
classes. It never matches an event that a terminal path records (fatal, fault, hang, an NID with
no handler), because those keep their own trigger.

| Spec | Fires at |
| --- | --- |
| `pc:ADDR` | The first event whose guest pc is `ADDR`: an HLE import call site (not its return address), a named refusal, a GE list dequeue call site, an LLE exception entry, a NaN origin, a watch change or a service entry. |
| `ge-draw:N` | The `N`th GE draw (class `ge`, kind 25). Needs the `ge` class. |
| `watch` | The first watch change (below). Needs the `watch` class. |
| `checkpoint:KIND:N:AFTER` | The `N`th event of kind `KIND`, then `AFTER` more events. `AFTER` must be below the limit, so the ring keeps `limit - 1 - AFTER` events before the checkpoint. Fatal kinds (11 to 17) are refused because they end the record on their own. |

When the mode matches, the record freezes (for a checkpoint, after its window) and the bundle is
written with terminal `trigger`. The guest keeps running and nothing more is recorded. If the
freeze lands on an HLE import, the bundle is written again when that call returns, so it has the
import's arguments and return value. A run that ends inside a checkpoint window keeps the
`trigger` terminal, with a shorter window. A fatal inside the window ends it and becomes the
terminal. A spec that cannot be honoured disables the recorder and says why on stderr: an
unknown form, a mode whose class is off, or a window as long as the ring. The recorder never
captures under a stop rule other than the one asked for.

Each bundle records its policy in `recorder.triggers` (`mode`, `pc`, `ge_draw`, `checkpoint`), and
`recorder.watch_range` holds the watch range. `tools/flight_diff.py` compares every policy field
except `fired`, so two bundles under different trigger policies are `INCOMPARABLE`, never a
`MATCH`. When a mode is armed the CLI prints it, for example `trigger mode: ge-draw=2`.

The `watch` class records guest stores inside the `SR_WATCH=ADDR:LEN` range (at most 64 bytes
when this class is on) that change a byte. The recorder keeps the last value it saw stored to
each watched byte. It never reads guest memory, so a byte stays unknown until a store covers it.
A store that writes the same bytes again records nothing. A watch-change event (kind 31) carries
the storing pc (`arg0`), the store address (`arg1`), the width and a known bit (`arg2`: bits
0 to 7, then bit 8 set when every covered byte had a known earlier value) and the stored value
(`arg3`). `watch` fires at the first change, which may be the first write seen. Use
`checkpoint:31:N:0` to stop at a later one. The `SR_WATCH:` stderr line is unchanged.

A movie caption that starts (kind 37, `media` class; [movie captions](ENHANCEMENT_CONTRACT.md#1028-movie-captions-captionson))
carries the cue's number in the caption file, from 1 (`arg0`), the decoded picture it starts at (`arg1`) and the
decoder's guest address (`arg2`), never the words.

A lost graphics device ([#5857](../src/rt/gpu_sdl3vk/README.md#a-lost-graphics-device-5857)) is kind
39 in the `present` class: `arg0` numbers the loss in this run, and `arg1` is 0 when it was seen, 1
when the graphics were made again and 2 when that was given up.

A mode check is arithmetic on the event being recorded. It never sleeps, yields, takes a lock,
reads the environment or touches the heap. The only extra host work is the one bundle write at
the freeze. With `SR_FLIGHT_TRIGGER` unset no mode is armed.

```powershell
$env:SR_FLIGHT = 'hle,sched,ge;1024'; $env:SR_FLIGHT_TRIGGER = 'pc:0x08804010'
$env:SR_FLIGHT = 'sched;256'; $env:SR_FLIGHT_TRIGGER = 'checkpoint:3:500:64'   # 500th pick, 64 after
$env:SR_WATCH = '0x08a00000:4'; $env:SR_FLIGHT = 'watch,hle;256'; $env:SR_FLIGHT_TRIGGER = 'watch'
```

### Service records (`service` class, #5330)

The `hle` class keeps one record for an import and fills in its return value there. The `service`
class records the life of each import as separate events, in the order they happened, so a run that
stalls shows which call its thread is in and what that call waits for. It covers the imports that the
runtime's `sr_syscall` serves.

| Kind | Name | `arg3` |
| --- | --- | --- |
| 32 | `service-entry` | The pc of the call site. |
| 33 | `service-wait` | The object the calling thread now waits on. 0 for a delay. |
| 34 | `service-wait-end` | Bits 30-31: 1 another thread or a handler ended the wait, 2 its time ran out, 0 neither (a callback was due, for example). Bits 0-29: the guest microseconds waited. |
| 35 | `service-return` | The returned value. |
| 36 | `service-thread-end` | The thread that ended the caller inside the call: the caller itself when it exited, another thread when that one terminated it, 0 for none. The call never returns. |

In each, `arg0` is the NID, `arg1` the calling thread and `arg2` the call's number. The caller is taken
once, at the entry. A callback that runs inside the call has calls of its own, and a thread that runs
while the call waits never changes the call's label. A return with no wait before it answered at once:
for an asynchronous call such as `sceIoReadAsync` it does not say that the operation is finished. No
event of this class records when such an operation finishes; the entry and waits of the call that
collects it (`sceIoWaitAsync`) do.

`SR_FLIGHT_SERVICE=0x6d212bac,0x4e3a1105` limits the class to the imports it names, 16 at most. A wait inside an import
the list leaves out belongs to no call. A malformed list, or one without the `service` class,
disables the recorder and says why.

The `services` block counts `calls` (entries), `open` (calls that neither returned nor ended with their
thread) and `dropped` (service events the ring overwrote). `recorder.service_filter` holds the list. A
bundle with this class has schema version 8; every other bundle stays version 7 with the bytes it had.
The events are numbers only: no argument register, no guest text and no path.

`--services` prints one bundle, then its open calls and its gaps (calls whose entry was dropped):

```powershell
$env:SR_FLIGHT = 'service;1024'; $env:SR_FLIGHT_SERVICE = '0x6d212bac'
python tools/flight_diff.py --services flight-recorder.json
```

```text
       1 service-entry    sceKernelWaitSemaCB nid=0x6d212bac call=1 uid=0x113 pc=0x08804010
       2 service-wait     sceKernelWaitSemaCB nid=0x6d212bac call=1 uid=0x113 object=0x115
services: calls=1 open=1 dropped=0
open: call=1 sceKernelWaitSemaCB uid=0x113: waiting on object 0x115 since event 2
```

### Disabled-recorder overhead (#320)

Switches. `SR_FLIGHT_RECORDER_LINKED` is a compile-time define that the Makefile adds to the runtime, generated-code
and GE compile flags. When it is defined, each `SR_FLIGHT_RECORD_CLASS` site calls `sr_flight_class_enabled()`,
and arming `SR_WATCH` sets its bit of the store instruments' armed word, which the guest store helpers
test first. `SR_FLIGHT` arms the recorder at run time, and
with it unset the recorder stays disarmed. The Makefile has no switch that omits the define, so the
recorder-absent build passes `-USR_FLIGHT_RECORDER_LINKED` through an overridden `DEPFLAGS`. The compile rules place
`DEPFLAGS` after `CFLAGS`, `RECOMP_FLAGS` and `GE_CFLAGS`, so the undefine wins on the compile lines the
smoke build uses (48 of 48 `gcc -c` lines). Check: in that build no object references a `sr_flight_*`
symbol (0 of 57 objects; the default build has 9 that do).
`flight_recorder.c` redefines the switch for its own translation unit, so its object still links,
but nothing calls into it.

```powershell
mingw32-make BUILD_DIR=build/perf-282/nolink/p-build BUILD_ROOT=build/perf-282/nolink 'DEPFLAGS=-MMD -MP -MF $(@:.o=.d) -MT $@ -USR_FLIGHT_RECORDER_LINKED' production-smoke-gap
```

Method. The recorder-disabled arm is `P0-off` (default build, `SR_FLIGHT` unset, counters off). The
recorder-absent arm is `N-off`. The smoke rows come from the interleaved #282 series (30 rounds, no
failures). The ladder row comes from a separate 30-round series with the same arms and design. Statistics
and the verdict rule are those in the #282 section, and the build, toolchain and host are the same. The
first table gives medians, and the second the intervals on (linked minus absent).

| Workload and timing | Linked, disabled (ms) | Absent (ms) |
| --- | --- | --- |
| `production-smoke-gap`, direct executable | 28.54 | 27.95 |
| `production-smoke-gap`, harness metric | 177.59 | 179.44 |
| `platform-ladder-sched`, harness metric | 211.24 | 210.09 |

| Workload and timing | 95% interval on linked minus absent (ms) | Result |
| --- | --- | --- |
| `production-smoke-gap`, direct executable | [-1.1, +2.6] | not distinguishable from noise at 30 runs |
| `production-smoke-gap`, harness metric | [-6.2, +0.7] | not distinguishable from noise at 30 runs |
| `platform-ladder-sched`, harness metric | [-6.4, +7.7] | not distinguishable from noise at 30 runs |

The ladder rows run with `SR_FLIGHT` and `SR_PERF` both removed by the fixture's `SR_*` rule, so
they measure the compiled-in cost with the recorder disarmed, as the smoke rows do. The direct
executable interval is the tightest bound. Neither workload is a GE or presentation workload (the
smoke summary shows zero GE and Vulkan calls), so the GE and present recorder sites are measured
separately, below.

#### GE and present sites

The GE recorder sites are in `src/rt/ge.c` (one `sr_flight_class_enabled(SR_FLIGHT_CLASS_GE)` call
per list, then an `if (flight_ge_enabled)` test at each draw and at FINISH) and `src/rt/hle_ge.c`
(`SR_FLIGHT_RECORD_CLASS` at list enqueue, sync, stall update and finish). The present sites are in
`src/rt/hle_display.c` (one at each `sceDisplaySetFrameBuf` and one per presented frame). Every one
is that class test with the recorder disarmed; none allocates, locks, sleeps or reads guest memory.

`mingw32-make ge-flight-overhead` measures the draw path. It builds `ge.c` twice, once as the default
build does and once with `-USR_FLIGHT_RECORDER_LINKED`, and links each into the
`ge-cpu-profile-validate-selftest` harness, whose `--bench ROUNDS` mode runs two source-owned lists
through `ge_run_list()` with every profile off and the recorder disarmed (`SR_FLIGHT` unset):
`scene` (the selftest's main list: every primitive type, patches, a block transfer, a CLUT load) and
`prims` (1024 zero-area through-mode triangles, so per-primitive work other than rasterization
dominates, about 215 us a list). `tools/ge_flight_overhead.py` runs the two builds in alternating
pairs (`GE_FLIGHT_PAIRS`, default 5, with `GE_FLIGHT_ROUNDS` timed rounds of 40 list runs each, default
30) and checks three things before it reports:

- the linked `ge.o` references `sr_flight_` symbols and the absent one references none (2 and 0);
- both builds draw the same pixels (a hash of the 512 x 272 framebuffer is equal for each workload);
- the interval on (linked minus absent) is a 95% percentile bootstrap over the pairs (2000
  resamples, fixed seed). The verdict is `linked slower` only if the whole interval is above zero.
  A whole interval below zero is reported as `linked faster (code layout or drift, not a recorder
  saving)`.

It also times the class test alone: one call to the disarmed `sr_flight_class_enabled()` across
translation units, 20 million in a row.

Measured on the same Windows 11 host and MSYS2 UCRT64 GCC as the series above, 15 pairs of 60
rounds, base `cb0080c11`:

| Workload | Linked, disarmed (us a list) | Absent (us a list) | 95% interval on linked minus absent (us) | Result |
| --- | --- | --- | --- | --- |
| `prims` (1024 draws) | 219.6 | 216.5 | [-18.8, +4.0] | not distinguishable from noise at 15 pairs |
| `scene` | 1055.3 | 1144.8 | [-130.5, -3.1] | linked faster; layout or drift, not a saving |

The class test costs 1.8 ns a call with the recorder disarmed. A list pays it once and a present
or setframebuf site once, so the present sites cost about two calls a frame (3.6 ns at 60 Hz: 216 ns
a second). The per-draw cost is one test of a local `int`, below what a 1024-draw list can resolve:
the `prims` interval bounds the whole list, 1024 draws included, at +4.0 us (under 2%), which is
under 4 ns a draw. The measurement bounds the cost on the draw path; it does not measure the Vulkan
backend, which has no recorder site. Timings from a shared desktop host move between runs, so repeat
the target rather than reading one run as a figure.

#### The import boundary and generated code (#5331)

Release generated code makes no call for a diagnostic that is off. The per-instruction trace hooks
compile to nothing, a yield point tests the profiler's flag in place, and a store tests one armed
word in place. The C and LLVM backends expand the same macros.

`sr_syscall` did make such calls. For every import it called the recorder, and the thread query for
its arguments, only for the recorder to find itself disarmed. It now tests `sr_flight_armed()` first,
one load of the armed classes. The test stands where the call stood, so a class that is armed or
disarmed inside a handler counts from the next import on.

Measured on Linux with gcc 13 at `-O2`: `sceKernelGetThreadId` 6 million times through `sr_syscall`,
recorder disarmed. The instruction counts (callgrind) repeat exactly:

| `sr_syscall` | Instructions for each import |
| --- | --- |
| Recorder called unguarded | 826 |
| Guarded by `sr_flight_armed()` | 779 |
| The same with the service class (#5330) built in | 783 |
| No recorder call at all | 771 |

In time this is about 3 ns of a 65 to 75 ns import (20 interleaved runs, hot functions aligned to 64
bytes), less than the spread between runs. With the compiler's own alignment the guarded build even
timed slower, so a wall-clock reading alone shows only code layout here. No visible change in a game
is expected or claimed.

Matched runs with the recorder on, ring full (limit 256), one binary, the runtime at `-O2`, gcc 13. The
binary is the thread selftest's, whose import runs more instructions than a player's (2396 with the
recorder off), so read only the difference:

| Armed classes | Instructions added to each import |
| --- | --- |
| `hle` | 241 |
| `service` | 377 |
| `hle,service` | 556 |

Nine interleaved runs of 3 million imports did not separate these from the recorder off: the spread
within one setting was wider than the difference between settings.

## Fatal host-invariant stops (`abort()`)

A few diagnostics stop the run with `abort()`, on purpose. Each one detects a broken host invariant, not
behavior the runtime is missing:

- the opt-in stale-code check (`SR_STALE_DETECT`, `stale_code_stop` in `src/rt/hle_cache_dma.c`), which finds
  translated code whose guest bytes changed under it;
- a malformed generated module record (`sr_module_code_register` and
  `sr_module_code_non_code_register` in `src/rt/guest_interp.c`);
- an impossible user-partition layout, a pool table the host could not grow, or a mailbox queue the host
  could not grow (`src/rt/hle.c`).

They keep `abort()` so the evidence survives. Each one prints its line first. The stale-code check and the
`src/rt/hle.c` stops also record a flight-recorder `fatal` event (`SR_FLIGHT_KIND_FATAL_HOST`), so a run
with `SR_FLIGHT` keeps the events before the stop ([Flight Recorder](#flight-recorder-sr_flight)); the
`src/rt/guest_interp.c` stops record none. The `SIGABRT` handler in
`src/rt/debug.c` writes out any buffered diagnostic stream, and a crash dump, where the host takes one,
records the process as it was. These stops do not run the
run-end teardown, and they are not the deliberate crash that AGENTS.md section 6 forbids, which signals
missing behavior. Missing behavior still stops by name with a status (an unregistered NID, an
unsupported import, the watchdog).

## Crash Reporter

When the program crashes (access violation, etc.), the crash reporter dumps:

1. **Exception info** — Exception code and host address
2. **Fault address** — Mapped to guest address if in arena
3. **Memory watches** — Shows if fault address is in a watched range
4. **Host registers** — Full x64 register state (RIP, RSP, RAX, etc.)
5. **Guest registers** — Full PSP CpuState (PC, SP, RA, all GPRs, HI/LO, FCR31)
6. **Guest symbols** — `PC symbol:` and `RA symbol:` lines, only in a build with a symbol map
   ([below](#naming-generated-functions-from-a-symbol-map))
7. **Lost graphics** — how often the graphics device was lost in this run, with the step that saw the
   last loss and the last work given to the graphics card; only when it was lost

Example output:

```text
=== PSP RECOMPILER CRASH REPORT ===
Exception: 0xc0000005 at host 0x00007ff6abc12345
Fault: READ of host 0x000001a3b5c00000 -> guest 0x0830b000 [WATCHED: asset_bucket]

--- Host Registers ---
RIP=0x00007ff6abc12345  RSP=0x000000f1a3b00000
RAX=0x0000000000000000  RBX=0x000001a3b5c00000
...

--- Guest CpuState ---
PC=0x00222a00  SP(r29)=0x09f00000  RA(r31)=0x00222b00
r4=0x0830b000  r5=0x00000100  r6=0x00000004  r7=0x00000000
...
=== END CRASH REPORT ===
```

## Snapshot execution

`src/rt/snapshot_runner.c` runs one translated guest function from a known state and checks
it against the reference interpreter in `src/ref` (#1842). A snapshot (`nksnap` v1, read and
written by `tools/nksnap.py` and `src/rt/nksnap.c`) holds the full `CpuState`, the entry PC
and the guest memory blocks the call can touch. The runner links against one module's
generated code, loads the module image, overlays the blocks, sets `$ra` to the host-return
sentinel on both sides and runs:

- the translated entry, through production dispatch, until it returns, reaches its first
  import stub or reaches its first raw `syscall` (the import handler and the syscall do not
  run);
- the reference interpreter, from the same registers and a copy of the same RAM, until its
  next instruction is the return sentinel or an import stub named with `--import`, or it
  stops by itself.

```text
snapshot_runner [--import ADDR:NID]... [--max-steps N] [--rewrite OUT] <image.bin> <base-hex> <snapshot.nksnap>
```

It prints one line on stdout:

| Verdict | Meaning | Exit |
| --- | --- | --- |
| `MATCH` | Same stop, same registers, same memory. | 0 |
| `MISMATCH <field> aot=<value> ref=<value>` | The first difference, in this order: `stop` (`return`, `syscall`, `import`), `syscall_pc`, `syscall_code` or `import_nid`, `r1`..`r31`, `hi`, `lo`, `f0`..`f31` (raw bits), `fcr31`, the out-of-range access counts `oor_loads`/`oor_stores`, then `mem[0x<addr>]` from the lowest address up. | 1 |
| `NOT_CHECKED <reason> [key=value...]` | The comparison was not made. This is never a pass. | 3 |
| `REFUSED <reason>` | The snapshot file was refused: `bad-magic`, `abi-version`, `cpustate-size`, `truncated`, `block-size`, `block-overlap`, `block-outside-guest` or `trailing-bytes`. | 2 |

The `NOT_CHECKED` reasons are `ref-no-vfpu` (the reference has no VFPU; `pc=` and `op=` name the
instruction), `ref-unimplemented`, `ref-memory-fault`, `ref-break`, `ref-step-limit` (the
`--max-steps` budget, one million by default), `block-outside-ref-ram` (a block in scratchpad or
VRAM, which the reference does not model), `write-outside-snapshot` (a byte changed outside the
image and the blocks, so the call used memory the snapshot did not capture), `aot-no-body` and
`aot-dispatch-error`. Memory is compared by content after both runs: every byte either side
changed is checked, and a store that rewrites the value already there changes nothing either
side can observe.

The reference does not know where a module's import stubs are; pass each one the call can reach
as `--import <stub-address>:<nid>` (hex), from the module's import table (`tools/imports.py`).
Without it the reference runs the stub's own bytes and the verdict is a `stop` mismatch, never a
silent match. A callee without a translated body runs on the interpreter floor through
production dispatch, as it does in a title build.

`mingw32-make --no-print-directory snapshot-selftest` (`make CC=gcc snapshot-selftest` on
Linux) builds the runner against a synthetic module (`tests/fixtures/snapshot/`), checks every case
and every refusal, and builds a second runner with one immediate changed in the generated C,
which must report `MISMATCH r11`. On a title, build the runner the same way against that
title's generated code. Snapshots contain guest memory: they stay private like traces and
captures, and none is ever committed.

## Sampled in-play checking

Snapshot execution checks a call you chose. A verify build checks calls a title makes while it
plays (#1843). Build with `make VERIFY=1` (default `0`): the runtime, the generated code and the
reference interpreter in `src/ref` are compiled with `-DSR_VERIFY`, and nothing changes without
the flag. At a sampled call entry the verifier copies guest RAM into the reference, runs the
callee there until it returns or reaches a syscall, lets the real translated call run, and
compares the end states at the matching return boundary (or at the first import or raw syscall)
in the order the snapshot runner uses: stop kind, `r1`..`r31`, `hi`, `lo`, `f0`..`f31`, `fcr31`,
out-of-range access counts, then VRAM and RAM from the lowest address up. One check is in flight
at a time.

| Setting | Meaning |
| --- | --- |
| `SR_VERIFY=k` | Check the first `k` calls of each function, then every call whose running count is a power of two. Required unless `SR_VERIFY_EVERY` is set. |
| `SR_VERIFY_EVERY=n` | After the first `k`, check every `n`-th call instead. |
| `SR_VERIFY_RATE=r` | At most `r` checks per second of host time (burst `r`). A function with no check yet may overdraw once, so a hot function cannot starve the rest. |
| `SR_VERIFY_RANGE=lo-hi` | Only functions whose entry is in the hex range. |
| `SR_VERIFY_STEPS=n` | Reference step budget per check (default 1000000). |
| `SR_VERIFY_REPORT=file` | Write the report at exit. |
| `SR_VERIFY_CAPTURE=dir`, `SR_VERIFY_CAPTURE_MAX=n` | Write a snapshot (`.nksnap`) of the first `n` (default 4) mismatches; `snapshot_runner` replays it to the same first difference. |

A malformed value stops the run with status 2; it never turns checking off.

The report has a totals line, one `# skip <reason> <count>` line per skip class, and one row per
function entered: `addr calls checks match mismatch skip first_mismatch skips checked_at`.
`checks` is `match + mismatch`; a sample that could not be compared is a skip, never a match:
`preempted` (a yield, a guest thread switch, a callback or an interrupt ran inside the call),
`busy` (another check was in flight), `rate`, `abandoned` (the call's boundary was unwound),
`nonlocal-return` (the call returned somewhere other than its caller), `unknown-call-form`,
`ref-no-vfpu`, `ref-unimplemented`, `ref-memory-fault`, `ref-break`, `ref-step-limit` and
`no-reference`. `checked_at` lists the first 16 checked call numbers.

Limits. Each check copies 64 MiB of RAM (and 2 MiB of VRAM), so use `SR_VERIFY_RATE` on a title.
Scratchpad, the VFPU and COP0 registers and memory written by other host threads or devices are
not compared, so a mismatch is evidence to look at, not proof. An import stop is matched to the
reference's syscall at the stub; the import NID is not tied to the stub. Captures hold guest
memory and stay private, like reports from a title run.

`mingw32-make --no-print-directory verify-selftest` (`make CC=gcc verify-selftest` on Linux)
runs this on a synthetic module (`tests/fixtures/verify/`): the samplers check exactly the expected
call numbers, every comparable case reports a match, the skip classes are counted, a generated-C
mutant is reported as a `MISMATCH` with a capture the snapshot runner replays to the same
verdict, and the default `recomp.c` carries no verify hook.

## Form sweep

`tools/form_sweep.py` and `src/rt/form_sweep.c` check every scalar instruction form the code
generator translates against the reference interpreter, across register aliasing and edge
values (#1844). Aliasing is where a translator goes wrong: a temporary read after the
destination was written, a sign extension on the wrong copy.

```sh
mingw32-make --no-print-directory form-sweep-selftest
```

- **The form list is derived, not typed.** `census` probes `codegen.effect` over the
  encodings, normalises each emission (register indices and numerals blanked) and groups
  words with the same shape under the same decode selector into one form. A form added to the
  generator appears as a new row and is swept with no edit to the sweep; an opcode whose low
  bits select the form is detected the same way. Named exclusions are printed: `syscall` and
  `break` (they stop the run; the snapshot cases cover them), COP0 and `vflush`. VFPU words
  are recognised because codegen routes them to the VFPU emitter (#326 and `vfpu_fuzz`).
- **Instances.** Per form, every aliasing pattern of its register operands (`rd == rs`,
  `rd == rt`, `rs == rt`, `$zero` operands, in first-appearance renaming) crossed with each
  immediate bucket (exact for 0..8, 16, 24, 31, 32; then small, large, max, min and the
  negative ranges), sampled down to `FORM_SWEEP_CAP` (40) per form with every pattern and
  every bucket kept. A memory form never gets `$zero` as its base. A form whose delay-slot
  emission differs from its plain emission is also placed in the delay slot (none does
  today). Each instance is one tiny guest function in a synthetic module, translated by
  the ordinary pipeline.
- **States.** `FORM_SWEEP_STATES` (64) seeded states per instance, from `FORM_SWEEP_SEED`
  (1844): registers from {0, 1, 2, -1, sign boundaries, a byte, random bits, a scratch pointer},
  floats 30% from a special list (signed zeros, denormals, infinities, NaNs, FLT_MAX), a
  random FCR31 rounding mode, and on odd states every named register holds a different value
  so an aliasing defect cannot hide behind equal values. A state is a pure function of
  (seed, instance, state index).
- **Compared.** r1..r31, HI/LO, f0..f31 (raw bits), FCR31, the FP condition, the LL bit, the
  256-byte scratch window and the out-of-range access counters.
- **Verdicts.** One report line per form: `MATCH`, `MISMATCH` (with the first encoding, its
  aliasing pattern, the first state and the differing field), `NOT_CHECKED` (the reference
  stopped on the instruction: `sync` and `cache` today, listed by name with their op word),
  `AOT_FAILED` (the translated side stopped or had no body for an instruction the reference
  ran) or `MISSING`. `NOT_CHECKED` is never a pass; `AOT_FAILED` and `MISSING` fail the run
  even when another instance of the same form matched. A stop never hides an earlier
  mismatch: when a state compared before the stop differed, the instance is a `MISMATCH`
  whose line names the stop. Only a stop on the first state of `sync` or `cache` is the
  expected `NOT_CHECKED`; a stop on a later state fails the run for those forms too.
- **Replay.** `build/form-sweep/public/form_sweep.exe --only <index> --dump <state>
  <image> 0x08C00000 <plan>` runs one instance and prints that state's inputs; the index is in
  `fixture/manifest.json`.
- **The sweep can fail.** The second half of `form-sweep-selftest` builds a mutant of the code
  generator (a wrapper that emits `addu` as a write of `rt` into `rd` followed by `rd = rs +
  rd`, reading `rs` after `rd` was written), generates, compiles and runs the sweep over that
  form, and requires a `MISMATCH` on exactly the instances where `rd` is `rs` and `rs` differs
  from `rt`.
- **Deeper run.** `mingw32-make --no-print-directory form-sweep-deep` runs every instance of every
  form with 2048 states each.

The reference's results come from `src/ref`, which shares the `sr_fpu_*` helpers with generated
code for the float arithmetic: for those forms the sweep checks the translation around the helper
(operand and destination handling, aliasing, rounding-mode plumbing), not the helper's arithmetic,
which `fp_convert_selftest` and the cosim FPU reference cover. Two NaN operands with different
payloads are compared as drawn: the helper picks the result NaN from the operand bits, so the
translated body and the reference agree whatever flags each is built with.

## Naming generated functions from a symbol map

By default every generated function is named after its guest address: `f_00222a00` for a callable
entry and `r_00222b00` for a resume body. A symbol map gives them real names, the way a matching
decompilation's symbol file names a static recompilation's functions:

```sh
mingw32-make SYMBOL_MAP=path/to/symbols.txt
```

`SYMBOL_MAP` passes `--symbol-map=<file>` to `tools/codegen.py`. The file is a codegen prerequisite and
part of the codegen profile, so editing it, adding it or removing it regenerates the guest C. It holds
names and addresses only, one GNU ld symbol assignment per line, the form splat's `symbol_addrs.txt` and
matching decompilations use:

```text
# comment lines start with # or //
ball_update = 0x00222a00; // type:func size:0x120
game_loop = 0x00222b00;   # no size: only the start address is named
ball_table = 0x0030a000;  // type:data (not a function: ignored)
```

- Addresses are the ones in the generated names: the primary image at `GAME_BASE` and fixed-base extra
  ELFs at their load addresses. Runtime-placed modules keep their `m<n>_` names.
- A named callable becomes `f_<address>_<name>`. The address stays in the name, so two static functions
  that share a name stay distinct, and searching for the address still finds the function. A resume
  body takes the name of the callable that owns it: `r_<address>_<owner>`.
- Any other generated entry that lies inside a function whose `size:` the map gives, past its start, is
  named after it with `in_`: `f_<address>_in_<name>`, or `r_<address>_in_<name>` for a resume body whose
  owner has no name. The analyzer can start an entry inside a function, such as a jump target or a
  continuation, so these are parts of the named function, not functions of their own.
- Every reference is renamed with its definition. Without a map, or with a map that names no generated
  entry and holds none inside a sized function, the generated C is byte-identical to a build without the
  option.
- Host tools read the C names, so a link map, a debugger backtrace or a sampling profiler's
  per-symbol shares show them with no further step.
- The generated registration file hands the runtime a table of the named functions, including a sized
  function whose start is not an entry but which holds one. The crash report
  then adds `PC symbol: ball_update+0x40` and `RA symbol: game_loop` lines, and the dispatch trace adds
  `tgt_sym=` and `ra_sym=`. An address inside a function is named only when the map gives its `size:`.
- A malformed line, an address wider than 32 bits, two different names for one address, or a name that
  would spell a symbol the generator already owns stops codegen with the file and line.

Import stubs can be named without a map. `mingw32-make NAME_IMPORTS=1` passes `--name-imports`, and each
stub becomes `f_<address>_<function>` after the function its NID imports, for example
`f_08804120_sceGeListUpdateStallAddr`. The names come from `tools/nid_corpus.json`, the corpus
`src/rt/nid_names.h` is generated from, so a stub's name and the runtime's NID name never disagree. A stub
whose NID the corpus does not name keeps `f_<address>`, and a symbol-map name for the same address wins.
The corpus is a codegen prerequisite while the option is on, and the default (`NAME_IMPORTS=0`) changes
nothing. Named stubs join the runtime table, so a crash report names a stub the same way.

A map built from a title is private input, like the title itself: keep it with the title's other
private files and out of the repository.

## Debug Output Format

All debug output goes to stderr with consistent formatting:

```text
CATEGORY: key=value key=value ...
```

Examples:

```text
MEM_R: addr=0x0830b000 val=0x12345678 pc=0x00222a00
HLE: nid=0x00000001(sceDisplaySetFrameBuf) pc=0x00222b00
SCHED: create_thread uid=0x111 entry=0x00222a00 pri=32 stack=0x2000
GE: list_submit addr=0x04000000 stall=0x00000000
INPUT: buttons=0x00000000
FS: Open(./sce_lbn0x0e0f) -> 0x00000000
VIDEO: present fb=0x04000000 fmt=3 stride=512
```

## In-Game Performance Overlay (HUD)

The Vulkan runtime (`src/rt/gpu_sdl3vk/`) includes an opt-in in-game performance overlay (HUD) that can be toggled at runtime or enabled at process start:

- **Startup Switch**: Launch with `SR_HUD=1` to have the overlay enabled at startup.
- **Runtime Toggle**: Press `F3` while the game window is focused to toggle the overlay on or off; in developer mode
  it steps through the profile HUD as well (below). (`F1`, like `Esc` and the controller's Guide button, pauses the game; see [Clocks](ARCHITECTURE.md#clocks).)
- **Telemetry Displayed**:
  - **Game FPS**: New game frames per second. A new frame is a present whose guest framebuffer differs from the
    previous present's, the flip that `tools/perf_attribution.py` counts. This is the frame rate a player sees.
  - **Per frame**: The mean number of VBlanks between new frames. 2.0 is a game built for 30 frames per second running
    on time, and 1.0 is a 60-frame game on time. Hot Shots Tennis waits for two VBlanks per frame, so it is a
    30-frame game, and 3.0 means it is running at two-thirds of its own rate.
  - **Presents**: Frames handed to the window per second, re-presents of the same finished frame included. Some games
    set the same buffer twice per frame (once immediately and once for the next frame), so this can be about twice
    the game's frame rate. It used to be the overlay's "FPS" line.
  - **VBlank Rate**: Cadence of the scheduler's VBlank ticks in Hertz.
  - **Audio Status**: Whether the host audio stream is actively producing output (`Active` vs. `Inactive`).
  - **Queue** (`SR_LOW_LATENCY` set, or the Low latency option on): the mean number of finished frames waiting for the
    display over the last 60 presents, each about 17 ms of delay. `Unavailable` means the graphics driver cannot tell
    when a frame is shown, and `VSync off` means frames never wait in line.
  - **Updates begun** (active Ace timing package): `Updates begun 1234  20.567 s` pairs the cumulative number of
    logic updates started at the package's update boundary with elapsed host seconds since the run began. The line
    appears only after the first observed update start. Data-only packages without an update boundary never show it.
    The count never decreases within one program: it is kept wider than the package's 32-bit counter, so the
    counter's wrap after 4294967295 updates adds one like any other update. A real reset to zero after counting
    starts stays visible. The clock keeps running through pauses and loads. Toggling F3 resets neither value. To
    measure updates per real second in a clip, subtract the first count from the second and divide by the difference
    in seconds. Use two samples from the same run without a counter reset between them. A load alone does not reset
    the displayed count.
  - **60 FPS logic** (enhancement builds only): when a 60 Hz logic package runs below 57 updates per 60 guest
    VBLANKs for three such windows in a row, a red `60 FPS logic: <n>/60 - SLOWED` line appears, also with the HUD off: then as a chip under
    Ace Mode's speed readout when the in-game UI is up, or in a box of its own at the top left without it
    ([ENHANCEMENT_CONTRACT.md section 9.5](ENHANCEMENT_CONTRACT.md#95-update-boundary-gating-counts-logic-updates)).
- **Timing and Performance Guarantees**:
  - Reuses the low-overhead counters already tracked by `SR_PERF`; no parallel measurement system or polling thread is introduced.
  - When disabled, the presenter's overhead is a single branch check (`if (s_hud_enabled && ...)`), executing zero extra Vulkan commands and performing zero extra GPU work.
  - The update count is published continuously, also while the HUD is off, so it is current the moment F3 opens:
    with an active timing package that has an update boundary, every update start costs one comparison, one
    increment and one atomic 64-bit store on the guest thread, F3 on or off. Its share of a real game frame is
    unmeasured. Without such a package an update start publishes nothing.
  - When enabled, host-side drawing renders text onto an SDL3 surface after the guest frame is composed and copies it directly into the swapchain staging buffer, guaranteeing zero impact on guest-visible timing or emulation clocks.
  - Snapshot captures (`SR_FBSNAP` / visual evidence capture) capture the pristine guest framebuffer before the presentation blit, keeping automated tests and snapshots free of HUD artifacts.

### Developer mode: profile HUD, VRAM viewer and Profile page

In the launcher, developer mode opens the developer log (`F12`), whose LAYOUT INSPECTOR button turns on Clay's
layout inspector for every launcher screen: a panel down the right of the window lists the layout's elements, with
each one's id, sizing and position, and outlines the one under the pointer. It is the place to look when a screen
lays out wrong; Clay's layout errors are in the developer log itself (`ui` lines).

Developer mode in the player's settings reaches the game as `SR_DEVELOPER_MODE=1`; the launcher
always exports it, as `0` when the setting is off, so an inherited value never turns it on. A run started by hand
is a developer run when `SR_DEVELOPER_MODE` is set and not `0`. Without it none of the following exists, and the
player and game behave as they do for everyone ([#314](https://github.com/Jstar269/nakagawa-recomp/issues/314)).

- **Profile HUD.** `F3` steps off, the HUD above, then the profile HUD, then off. The profile HUD shows the
  `nakagawa-perf-v1` counters for the last closed one-second interval, with the definitions of the `PERF` and
  `PERF_ATTRIB` lines: frame rate, the cpu, GE wait, present and idle split of wall time, AOT and interpreter
  residency and transitions, scheduler residency, GE CPU time and GPU draws, Vulkan submit, wait, pipeline and
  readback time, audio underruns, the hottest AOT-to-interpreter PC of the run, and one bar per second. It reads
  the same counters as `SR_PERF` (`src/rt/perf.h`); it adds none. A window smaller than 560 x 232 pixels shows the
  HUD instead.
- **VRAM viewer.** The pause menu's `VRAM viewer` shows the displayed framebuffer, the GE's draw framebuffer and
  depth buffer, or the texture the last draw bound, as the GE state names them while the game is paused. Left and
  right on `Source`, `Address`, `Stride` and `Format` (5650, 5551, 4444, 8888, DEPTH16) move the window; it stays
  inside the 2 MiB at `0x04000000`. The viewer only reads: colour formats expand as the texture decoder expands
  them, DEPTH16 is shown as `SR_VRAMDUMP`'s decoder shows it, and the bound texture goes through the texture
  decoder with the GE state untouched. Like any CPU read, a surface the GPU rasterizer still owns is first brought
  back to guest memory. Alpha is shown opaque. The texture is refused while a GE capture runs.
  When the run wrote `SR_VRAMDUMP` captures, a `Capture` row comes first: `Live`, or a capture's VBLANK (the first
  eight). On a capture the sources are the ones that present named, and the window decodes from the
  `vram_<vblank>.bin` the capture wrote, read back and checked against a digest of the bytes written: a file changed
  or removed since is refused. A captured texture decodes when it is linear 5650, 5551, 4444 or 8888 in VRAM; a
  swizzled, palette or compressed one is refused with a pointer to `nk_cli vram`.
- **Profile page.** The pause menu's `Profile` shows the profile HUD's rows, both directions' hottest transition PC
  and up to 60 bars. Opening it turns the counters on if nothing had; they then collect while the game runs.
  A run started with `SR_PROFILE=1` also lists its three hottest blocks: how often each was entered, as a share of
  every block entry since the start. Entries are not time: a short block in a loop leads a long one that runs once.
  With `SR_CONTENT_CADENCE=1` a `Picture` row gives the last second's content counts
  ([`PERF_CONTENT`](#picture-changes-sr_content_cadence)).
  The page reuses populated rows during a pause. Over a running game it reads them again
  on each update. See [CPU time per redraw](NATIVE_UI_REGRESSION_MATRIX.md#developer-pages).

## Game imports without handlers

A game that calls a system function we don't have stops with its name, or with its number if no name is known.
This command lists every call that PPSSPP has and we don't, with its number and source file (#6266):

```bash
python tools/hle_manifest.py --ppsspp-gaps /path/to/ppsspp
```

- Compare numbers. Two tables can use one name for different calls.
- The command leaves out PPSSPP's empty handlers, and a call that stops here by name counts as present. Look in
  the [coverage table](HLE_COVERAGE.md) and the PSPSDK headers too: `sceRtcParseRFC3339` was missing from both lists.
- About a third of the list belongs to the kernel, to drivers, to the system menu or to custom firmware. Games don't
  import those. For the rest, a name alone doesn't show that a game needs the call.
- Check first which module owns the function. If the game ships the library, its own code runs
  ([LLE first](../AGENTS.md#6-correctness-and-evidence)).

What a game may still miss, and why:

| Group | What it needs |
| --- | --- |
| Thread events, redirected standard output, remote control callbacks, power requests | An event or a device state that the runtime doesn't have |
| When the clock was last set or reset | A history. A made-up date would mislead the game |
| Deleting registry entries | Rules for writes to the PSP's settings |
| Microphone, camera, GPS, infrared and other USB devices | A device. A call must not claim that one is running |
| Screenshot and sign-in windows | A window of our own. Only the size checks of `utility/dialog/sizes.expected` answer |
| A list's saved registers (`sceGeGetStack`) | The PSP's full register frame |
| Protected content and console values | A value that only the user's own console has |
| Network services | A supported service and the user's opt-in (#4323) |

## Quick recipes

- **Find an HLE handler.** `git grep -n "sr_hle_register(0x<nid>" src/rt/` names the handler for a NID
  (`src/rt/nid_names.h` maps NIDs to names), and `python tools/hle_sources.py --defining-file <handler>`
  names the `src/rt/hle_<subsystem>.c` file that defines it. Check its argument reads against the function's public signature:
  a handler never reads past it ([Current execution contract](ARCHITECTURE.md#current-execution-contract)).
- **Run one native self-test the way CI does.** `mingw32-make GAME_NAME=ci BUILD_DIR=build/windows-runtime CC=gcc
  hle-thread-selftest` (on Linux `make CC=gcc hle-thread-selftest`; likewise `psmf-media-selftest`). Each prints a `<name>: N checks, M failures` summary; there is
  no per-test filter, so run the whole target.
- **Check a renamed save in a backup.** Build `player-state-test-bin` and `hle-thread-selftest-build`.
  Run `build/test_player_state --renamed-save-backup build/headless/hle_thread_selftest.exe` on Linux
  with `BUILD_DIR=build/headless`. On Windows use `build/test_player_state.exe` and the HLE executable
  in your build directory. The game writes a temporary file on a test stick. The check reads the
  game's record and the ZIP made by **Back up saves**.
- **Record a video.** `SR_VIDEOREC_DIR=<private folder>` plus `SR_DETERMINISTIC_CLOCK=1`,
  `SR_VIDEOREC_SIZE=3840x2160`, a route
  (`SR_PADSCRIPT`) and `SR_EXIT_AT_VBLANK`; `record.json` says `PASS` and `recording.mkv` holds picture
  and sound ([Recording a video of a run](#recording-a-video-of-a-run)).
- **Find the first GE draw where Vulkan departs from the software GE.** Build with
  `mingw32-make ge-replay`, then run `build/<game>/ge_replay.exe <capture.ngef> --first-bad-draw` on a
  GE capture. It replays draw prefixes through both renderers in one process and compares every colour
  target, depth buffer and block-transfer destination the prefix used. It prints
  `GE_FIRST_BAD_DRAW result=NO_DIFFERENCE`, or `result=FIRST_BAD_DRAW index=N` followed by a
  `GE_FBD_DRAW` line with that draw's command-list address and GE state, one `GE_FBD_REGION` line
  per buffer that differs, with the pixel count, the largest difference and the bounding box, and
  three crops (`<capture>.first-bad-draw.software.ppm`, `.vulkan.ppm` and `.diff.ppm`; `--report
  PREFIX` moves them). `--mode linear` checks every prefix. `--mode bisect` halves the prefix and
  assumes a difference persists to the end of the frame. The default, `auto`, runs linear up to
  256 draws. A difference `src/rt/gpu_sdl3vk/README.md` allows (fixed-function blends within 2 LSB)
  is counted under its rule name (`rule=blend-2lsb`), and a frame with only those reports
  `result=RULE_ONLY`. Each buffer is compared over everything a draw can write there (the scissor,
  or a transfer's rectangle). Columns past the colour or depth stride extend the comparison into
  later rows of that buffer. When a buffer cannot be compared in full (more than 32 buffers, a
  stride past 1024, a scissor past 512 columns or 272 rows, or a draw that runs past VRAM),
  the tool prints `result=INCOMPLETE` with a
  `GE_FBD_UNCOMPARED` line per buffer and exits 5, and a capture with no draw is `result=NO_DRAWS`
  (exit 6): neither is ever `NO_DIFFERENCE`. A capture of a title is private, and so are its report
  and crops.
  `mingw32-make ge-first-bad-draw-selftest` checks the tool on generated captures against two
  executed Vulkan mutants and the overlapping-blend capture (#2109): a known difference on the
  snapshot destination-read path, `NO_DIFFERENCE` on the interlock path. `--dst-read
  snapshot|interlock` picks the path for a replay (`SR_GPU_DST_READ`, `src/rt/gpu_sdl3vk/README.md`).
  `ge_replay --write-synthetic <path> [basic|overlap|wide|past|narrow|empty|many|deep|stall]` writes those
  captures.
  The selftest also replays the `stall` capture with the software GE, which needs no Vulkan device: a
  list that stops at a stall address, goes on when the address moves and is left stalled in front of
  stale words must replay as the same two runs and the frame the live GE drew.
- **Replay a capture through the GE thread.** `ge_replay <capture.ngef> --ge-thread` (either backend) hands
  each list to the thread `SR_GE_THREAD=1` uses ([The GE thread](ARCHITECTURE.md#the-ge-thread)), and `--vram
  <file>` writes the 2 MiB of VRAM after the replay. The frame, the VRAM and the `--runs` lines must be those of the
  same replay without `--ge-thread`. `mingw32-make ge-thread-replay-selftest` checks that on every generated
  capture, through the software GE and the Vulkan backend.
- **Check the Vulkan renderer under the validation layer.** With the Khronos validation layer installed (the Vulkan
  SDK on Windows, `vulkan-validationlayers` on Ubuntu), set `SR_VULKAN_VALIDATION=1` and
  `VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true` (the layer's synchronization validation) and run
  `gpu-coherence-selftest`. Each error or warning is a `[VulkanValidation] ERROR` or `WARNING` line on stderr, so count those lines: a
  synchronization hazard's line names a `SYNC-HAZARD-` check on layer 1.3.275 (Ubuntu 24.04's package) and says
  `hazard detected` on the Vulkan SDK's newer layer. A leg whose run the layer reported an error in fails with `FAIL
  the Vulkan validation layer reported N error(s)`, and a clean leg prints `PASS validation`. The whole target takes
  several times as long this way, so check one cell first: `build/<game>/gpu_coherence_selftest.exe --validation
  --case rtt-vram-view` turns both switches on itself (`--scale`, `--twin` and `--dst-read` pick the configuration,
  as in the recipe in `mk/selftests.mk`), and with them the layer's shader-access heuristic
  (`VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=true`, unless the shell set it). The Vulkan SDK's newer
  layer checks what a draw reads through its descriptors, such as a sampled render target, only with that heuristic;
  layer 1.3.275 checks those reads by default and has no such setting. A whole-target run keeps the setting the
  shell gives. With the heuristic on, the newer layer also reports `WRITE_AFTER_WRITE` between two draws of one
  render pass on the interlock destination-read path, for the storage image at set 2, binding 0: the target, which
  each fragment loads and stores inside a `pixel_interlock_ordered` critical section. Vulkan runs those sections in
  rasterization order for the fragments of one pixel within a subpass
  ([Fragment Shader Interlock](https://docs.vulkan.org/spec/latest/chapters/fragops.html#fragops-shader-interlock)),
  and the layer does not model that
  ([its issue 4387](https://github.com/KhronosGroup/Vulkan-ValidationLayers/issues/4387)). The selftest knows this
  one message (#6076): it prints the first as `[VulkanValidation] KNOWN`, counts them apart from the errors, and gives
  the count in the `PASS validation` line. The message is known only for the second and later draws of an interlock
  render pass. The same text for a pass's first draw, which only a barrier orders after the pass before, is an error,
  and so is every other message. The layer stops reporting a message after ten of its kind, which would hide a real
  one behind the known ones, so the selftest lifts that limit (`VK_KHRONOS_VALIDATION_ENABLE_MESSAGE_LIMIT=false`,
  unless the shell set it). Layer 1.3.275 reports no write after a write through descriptors at all, and the
  snapshot path (`--dst-read snapshot`) has no such writes. The plain target already runs selected legs with
  `--validation`; on a machine without the layer each
  prints a `SKIP` line. The layer checks the calls the run makes on the device it runs on: a clean run is evidence
  for those paths, not for every driver.
- **Capture frames unattended.** Set `SR_NOINPUT=1` so the automatic START pulse does not reach the game, bound the run
  with `SR_EXIT_AT_VBLANK` ([where it stops](#where-sr_exit_at_vblank-actually-stops)), and capture with
  `SR_FBSNAP_WINDOWS` ([both ends of a transition](#capturing-both-ends-of-a-transition--snapwindows)).

### Recording a video of a run

`SR_VIDEOREC_DIR=<folder>` records a run for a video (#1273): every serviced VBLANK writes one frame,
the newest picture the presenter showed at its output size, or the previous one again when the guest
did not flip, so the video has a constant 60000/1001 frames per second. Every `sceAudioOutput*`
hand-off is mixed into one 44100 Hz stereo track at the guest time it was made, each channel
continuing where its last buffer ended, as the PSP plays it. Frame *k* and audio sample
`k * 44100 * 1001 / 60000` are the same guest instant, so picture and sound cannot drift apart. The
recorder writes no guest memory.

While recording, the presenter takes the first flip or changed scanout of each guest VBLANK.
The host frame cap (`SR_FPS_CAP`) does not drop a picture just because two VBLANKs reach the
host close together. Without a recording the cap still follows host time.

A recording needs `SR_DETERMINISTIC_CLOCK=1`. Reading the picture back, copying it and writing it to
the encoder take host time on the thread that runs the guest. On the default paced clock that time
would make the guest skip VBLANKs that a run without the recording keeps, so the recorder refuses to
start there and says why. On the deterministic clock guest time charges the guest's own work, not
the host's, so the guest timeline is the same with and without the recording; a slow encoder makes
the run take longer in host time instead. `display-smoke-run` proves this: it records the display
fixture through an encoder that stalls every frame write and compares the guest's flight events,
including the VBLANK count at each `sceDisplaySetFrameBuf`, with an unrecorded run.

The deterministic clock changes the run itself, not only the recording:

- It is unpaced. The guest runs as fast as the host and the encoder allow, faster or slower than
  real time, so a run being recorded is not one to play live: input from a person, and sound
  through the speakers, no longer line up with the picture. Drive a recorded run with
  `SR_PADSCRIPT`.
- Its guest time follows the guest's own work, and its RTC starts at 2012-01-01 00:00:00 UTC
  ([Clocks](ARCHITECTURE.md#clocks)). A pad-script route qualified on the
  default paced clock may not replay the same way on it: a press can land on a different frame,
  and a game that reads the date sees another one. Re-qualify a route under
  `SR_DETERMINISTIC_CLOCK=1`, without recording, before recording it.

On the Vulkan presenter the recorded picture is the one the window shows (Ace Mode's smooth motion
included). An in-between stays on screen until its held real frame's VBLANK, so the recorder keeps
it for its own VBLANK and writes the real frame, presented before that VBLANK's write, at the next
one (`carried_frames` in `record.json`); with smooth motion on, the recorded real frames land one VBLANK
later than without it, as on screen. Pictures behind a carried one queue, three at most, and a full queue
replaces its newest picture and counts it (`replaced_frames`). Without that rule the real frame replaced
the in-between unread, and a 30 FPS game with smooth motion recorded at 30 pictures a second. The picture is
scaled with the window's own scaling mode (`SR_PRESENT_SCALING`) into a fixed-size
target. With `SR_PRESENT_UPSCALE=fsr1` the recording is enlarged by FSR 1 as the window is, at the
recording's own size and through its own pass, so `SR_VIDEOREC_SIZE` never makes the window's pass
rebuild its images ([#2138](https://github.com/Jstar269/nakagawa-recomp/issues/2138);
`gpu-capture-selftest` checks a 960x544 recording against a separate FSR 1 pass's output, byte for
byte). As in the window, FSR 1 only enlarges: a recording no larger than the picture uses the
scaling mode. `record.json` names the scaling that made each picture, not the setting that asked
for it: `"filter"` is `anime4k` for a CPU-presented frame, or a GE frame showing a decoded movie, that the
movie upscaler (`SR_MOVIE_UPSCALE=anime4k`) doubled once or twice, then FSR 1 took it to the recording's size
unless the doubled picture was already that size; `fsr1`; `sharp` (a nearest prescale to a whole multiple,
then a linear shrink); `nearest` (one nearest-neighbour blit, which is what any mode draws at an exact
multiple such as 960x544, and what `integer` draws when a multiple fits); `linear` (one linear blit, as
`bilinear` draws at other sizes and every mode draws when the recording is smaller than the
picture); `none` (a picture at its own size, as the CPU presenters record); or `mixed` when the
written frames were made in more than one way. `"filter_frames"` counts the written frames by
filter. When the recording's FSR 1 pass cannot be made, the log says so once and each frame is
named by the scaling mode's blits. `gpu-capture-selftest` checks the name in each mode at 960x544 and at
a letterboxed 1000x600, and with `sharp`, `integer` and FSR 1 at a shrinking 320x180. It is a clean
capture: no host overlay reaches it, neither the HUD and its frame-rate readout nor the player's notices
nor the pause overlay. `SR_VIDEOREC_SIZE=3840x2160` records 4K whatever the window's size. The CPU
presenters (GDI, offscreen) record their 480x272 frame.

The game's own frame rate is kept beside the picture instead, so footage of a 60 Hz presentation
still says how many frames the game drew: `frames.csv` gives each video frame's count of guest flips
(`sceDisplaySetFrameBuf` changes; Ace Mode's in-between pictures are not flips), `logic.srt` gives
one subtitle per 60 frames (`game 30.0 fps (30 frames)`), and `record.json` gives the total.

The folder receives `video.mkv` (FFV1, piped to FFmpeg's standard input), `audio.wav`, `frames.csv`
(one row per frame: VBLANK, guest time, whether it is a `new` picture, a `repeat` or a `gap`, and its
guest flips; a `gap` row carries the guest time of the VBLANK that wrote it, since none was serviced
at its own), `logic.srt`, `record.json` (the summary, `PASS` or `FAIL` with the reason) and
`recording.mkv`: picture, sound and the frame-rate subtitles (a track that is off by default) muxed
without re-encoding. With `SR_VIDEOREC_CODEC=raw` the frames go to `video.bgr0` instead (raw BGRX,
size and rate in `record.json`, no mux, `"muxed": null`).

`record.json` is written when the recording starts, as `INCOMPLETE`, and replaced only when the
recording is finished: on a normal exit, at `SR_EXIT_AT_VBLANK`, and on the fatal stops (the watchdog,
the `SR_FBDUMP` exit, an unregistered NID or unsupported import, a route check, a guest fault and the
others), with `run_end` naming the one that ended the run. A crash leaves `INCOMPLETE`, never `PASS`.
`PASS` and `FAIL` describe the recording, not the run: `exit_status` is the process exit status of
the end that finished the recording. Every named end records its own: `SR_EXIT_AT_VBLANK` (the end
of a scripted showcase recording), `the run returned to the driver` and the game's `sceKernelExitGame`
record 0, and each fatal stop records the code it exits with (1 for the watchdog, 7 for an
unregistered NID, and so on). An `exit()` that no route named, such as one of the runtime's fatal
`exit(1)` paths, reaches only the recorder's `atexit` fallback: its `run_end` says no route named the
end and its `exit_status` is `null`, so it never reads as a clean exit.

A recording that cannot start is `REFUSED` with the reason: no deterministic clock (or, in a tool
that links the presenter but runs no scheduler, such as the GPU selftests, no guest clock), a codec it does
not know, an FFmpeg that is not an absolute path to an executable file, no FFmpeg on `PATH` for an
encoded codec, or less than 4 GiB free in the folder, counting the previous run's files there as
free, since the start removes them. A refusal names the setting at fault, never the user's FFmpeg
path. Every check runs before the folder is touched, so a refused start replaces only `record.json`
(with `REFUSED`, so no earlier `PASS` stands) and leaves the previous run's recording where it was.
A start that does record first removes the recorder's files a previous run left in the folder, all or
nothing: it moves each aside, and if one cannot be moved (open in another program, or a folder with
that name) it puts the others back and refuses, naming that file, so the previous recording stays
whole. When `record.json` itself is the file that cannot be replaced, only stderr can say so, and
the previous record stays. The recording's own files are then created as new files, never reused:
if another program creates one of those names after the clear, the start is refused (or, for
`video.bgr0`, made at the first picture, the recording is `FAIL`), naming the file, and that
program's file is left as it was. FFmpeg runs with `-n` for the same reason. An encoded recording is `PASS` only when the encoder and the mux both exited 0, so
`PASS` always comes with `"muxed": true`. Under 1 GiB free during the run the recorder stops writing
video and audio (`audio.wav` ends with the last video frame) and the recording is `FAIL`; an encoder
that stops taking frames stops both the same way. Any write that fails is `FAIL` too.

FFmpeg is the user's own local tool: Nakagawa never ships, downloads or bundles it. The recorder
starts the FFmpeg it finds in an absolute `PATH` entry, or the one `SR_VIDEOREC_FFMPEG` names, without
a shell, and only when `SR_VIDEOREC_DIR` is set.

At 3840x2160 none of the three encoders keeps up with 60 frames a second on its own: on one desktop
(RTX 3080), offline, FFV1 encoded 49.6, `nvenc` 48.2 and `x264rgb` 43.3 frames a second. On the
deterministic clock that only makes a 4K recording run slower than real time; `encoder_write_ms` in
`record.json` is the host time spent waiting on the encoder. `nvenc` takes its load off the CPU; all
three are RGB-lossless (`nvenc` encodes 4:4:4 RGB, `-pix_fmt gbrp`). A VBLANK the recorder was not
called for is written as a `gap` frame in its place and counted in `record.json`. Pair a recording
with `SR_PADSCRIPT` to record the same route in Authentic and Enhanced or Ace Mode, once the route is
qualified on the deterministic clock (above), with `SR_VIDEOREC_START` to skip the boot, and with
`SR_EXIT_AT_VBLANK` to end it. A recording of a
retail title is private: keep it out of the repository and every upload. Only the maintainer publishes a short clip
made from one ([presentation media](../AGENTS.md#5-private-and-public-boundaries)).

## Troubleshooting

### Black screen

1. Set `SR_DEBUG=0x0D` (MEM + SCHED + GE) to trace boot sequence
2. Check for HLE calls that halt: look for `HLE:` lines followed by process exit
3. Verify thread scheduling: look for `SCHED:` lines showing thread creation
4. If the game keeps flipping frames that show nothing, look for `BOOT_EVENT phase=stalled
   observation=dark_picture` lines. Every 300 vblanks a presented frame is probed; it counts as dark when
   no colour byte is above 8, the lowest non-zero step of a 5-bit PSP channel (`src/rt/fbcap.h`). The line
   repeats every 600 vblanks of a dark stretch with the scheduler summary, and
   `BOOT_EVENT phase=resumed observation=picture` ends the stretch. After 30 seconds the native player shows
   its black-screen notice. Like the no-frame watchdog, this is an observation, not a hang verdict.
5. Both stall lines (`observation=no_new_flip` and `observation=dark_picture`) end with the scheduler
   summary: `ready= delay= wait= spin=`, then `running=`, the threads on the CPU when the line was
   written. When one is running, `busy_uid= busy_pri= busy_import= busy_import_ret= busy_repeats=`
   name it: its uid, priority, the last import it finished, that import's value, and how many times in
   a row it returned that value (`busy_import=-` before its first import). A thread that never blocks
   starves every thread at a worse priority, and none of the first counts includes it
   ([#2875](https://github.com/Jstar269/nakagawa-recomp/issues/2875)). The native player copies the
   same fields into the problem report's `Details` when the stall notice stops the game.
6. Many games start on a black frame, so `BOOT_EVENT phase=first_frame` alone is not the whole content
   evidence. The first picture probe that reads a frame with a colour byte above 8 (on the CPU and the GPU
   presenter alike) emits `BOOT_EVENT phase=first_content vblank=<N> brightest=<M>` once per run. `N` is the
   probe's vblank (probes run every 300 vblanks, so it is a sample, not the earliest visible frame) and `M`
   its brightest colour byte. `tools/boot_gate.py` validates content when `first_frame` counts a nonzero pixel
   or a `first_content` event with `brightest` above 8 (the same dark threshold the runtime uses,
   `SR_PICTURE_DARK_MAX`) exists, and reports `frameContentSource` (`first_frame` or `first_content`). A
   `first_content` event with `brightest` of 8 or less, or an unparsable one, cannot come from a correct runtime;
   the gate reports it as a fault and never counts it as content. A run with neither kind of evidence, such as an
   all-black one, still fails as `frame-content-unvalidated`.

   Limits: the probe runs only while the GUI is on and its first probe is at
   vblank 300, so a run shorter than that whose first frame was black has no `first_content` event and still
   fails as `frame-content-unvalidated`. A game that stays dark for the whole capture fails the same way.
7. Each relayed `BOOT_EVENT`, including a timing record or a semantic stop, goes to stderr in one write.
   It includes a leading newline, the event, its optional `t_ns=` field and the final newline.
   If the text and timestamp exceed 1023 bytes, the runtime reports
   `BOOT_EVENT phase=event_not_written reason=too_long bytes=<n> limit=1023 event=<its first 96 bytes>`.

### Crash on startup

1. Check crash report for guest PC — this shows where execution stopped
2. Look for `MEM_R` or `MEM_W` lines just before the crash
3. If address is out of range, the game may need additional memory regions

### Performance issues

1. Avoid `SR_DEBUG=0xFF` in production — causes massive stderr output
2. Use specific categories: `SR_DEBUG=0x02` for HLE tracing only
3. Set `SR_WATCHDOG_EXIT=N` to abort after N vblanks without a newly presented frame; the firing is a NO-NEW-FLIP observation, so classify it with the display counters, thread dump, and MPEG/PSMF activity the watchdog prints, not the threshold alone
4. Check how the picture is drawn: before `window_ready`, the runtime writes one
   `BOOT_EVENT phase=render_path presenter=<vulkan|gdi> ge=<gpu|software> fallback=<none|gdi_presenter|software_ge|vulkan_cpu>`
   line from what `gui_init` asked for and what started (`nk_render_path_from_init` in
   `src/core/nk_shared_helpers.c`, #2151). `gdi_presenter` means SDL3/Vulkan did not start and the GDI window shows a
   software-drawn picture. `software_ge` means `SR_GPU_GE` asked for the GPU renderer and `gegpu_init` failed.
   `vulkan_cpu` means the selected Vulkan device runs on the CPU, regardless of the GE renderer in use. The
   `ge` field still records which GE renderer started. An explicitly selected GDI or software GE path alone
   gives `fallback=none`. When the Vulkan presenter started and the GPU GE was asked for, the line can end
   with a `missing_features=<names>` field, the requested device capabilities the device lacks, comma-separated
   (the names and when each is reported: [`src/rt/gpu_sdl3vk/README.md`](../src/rt/gpu_sdl3vk/README.md));
   a run that lacks none writes the line without the field. The native player names a fallback
   on the game's page, with Hide for the rest of its session. The game window names it too, over the picture, in
   every play mode (the [render notice](ENHANCEMENT_CONTRACT.md#1024-the-render-notice)): a chip at the bottom left
   that any pause hides for the rest of the run, or, in the GDI window, a band of text that F1 hides. Such a run
   prints `RENDER_NOTICE: fallback=<name> is shown over the picture until hidden`, or says why it is not shown,
   `RENDER_NOTICE: fallback=<name> could not be drawn over the picture after start` once if a later present's UI
   pass draws nothing, and
   `RENDER_NOTICE: hidden for the rest of this run` when the person hides it; no capture or recording holds the
   notice. Primitives the GPU renderer hands to the software rasterizer during a frame (`GEGPU_FALLBACK_*`) are
   not part of this line and are not named over the picture, except when a render target's or depth surface's image
   could not be made for want of memory: the same chip then says "Out of graphics memory" once per run, and the run
   prints `RENDER_NOTICE: gpu_memory is shown over the picture until hidden` (#3783).
   The runtime also says some refusals the game is told about only by a PSP error (a refused save, a protected
   disc file it could not read), and a kept copy of a save it deleted, in a short message in the game window's
   top-right toast, for 3 s from its first shown picture (`gui_toast`, #4850, #4948, #4939, #5925, #6008). Each
   prints `TOAST: shown: <caption>: <text>`, or `TOAST: not shown (<reason>): <caption>: <text>` in a window that
   draws no in-game message (GDI, offscreen), cannot make the in-game UI or drew it in none of 600 presents. A
   message that a game's own dialog leaves no room waits until that dialog closes.
5. Check what the GPU renderer hands to the software rasterizer: while the GPU GE runs, `gegpu_fallback_counts`
   counts each primitive drawn by `ge.c` instead, and each synchronous readback that took, by reason, always.
   After each accepted present `gui_present` steps the rule in `src/core/nk_shared_helpers.h`
   ([thresholds and their basis](../src/rt/gpu_sdl3vk/README.md#software-fallback-report-2151)): a reason whose
   estimated cost (readbacks and software primitives at their per-unit costs) reaches the budget in each of three
   windows of 120 presents in a row is reported once per run as
   `BOOT_EVENT phase=render_fallback reason=<name> frames=<n> sw_prims=<n> gpu_prims=<n> readbacks=<n> share_pm=<n>`
   (`nk_render_fallback_event_format` in `src/core/nk_shared_helpers.c`; the names are `stencil`, `color_test`,
   `logic_op`, `write_mask`, `ram_fb`, `wide_stride`, `mips`, `line`, `point`, `texture`; no state gives `logic_op`
   since #3285, `write_mask` since #3294 and `mips` since #6074, as the shader does all three). The native player names those
   effects on the game's page ("Partly drawn in software"); Hide hides them for that game and those effects for
   the rest of its session. With `SR_GPU_STATS=1` each accepted present that handed anything to the software
   rasterizer also prints `GEGPU_FALLBACK present gpu=<n> <name>=<software primitives>/<readbacks>...` for the
   reasons it had, the figures the rule is checked against; a present that handed nothing prints nothing. When
   `color_test` is one, a token of its own follows with its causes,
   `color_test_cause=<cause>:<software primitives>/<readbacks>,...` (`gouraud`, `fog`, `mip_levels`, `filter`,
   `line_func`, `run`; #3283).
