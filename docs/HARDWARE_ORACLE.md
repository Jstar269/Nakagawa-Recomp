# Hardware oracle plan — a real PSP as an external verification source

**Status: the resident PSP-side trace producer described below is still a proposal.** The v2
trace format, strict comparator, and verifier consumer are implemented; throughput figures
for the producer remain estimates and are labelled as such. This document is a plan in the
same sense as
[DECOMPME_INTEGRATION.md](DECOMPME_INTEGRATION.md), not a record of completed work.

> **A narrower subset of this plan is now implemented.**
> The [source-owned scalar-probe runbook](../tests/fixtures/psp_oracle/README.md), its
> [strict result protocol](../tools/psp_oracle/protocol.py), and the shipped
> [`tools/psp_readiness.py`](../tools/psp_readiness.py) cover the implemented subset. Read those
> first. In particular, the `tools/hw_doctor.py` proposed in §8 (and the struck item 4 in §9) is superseded by the readiness tool
> — extend that tool rather than adding a second precondition checker.
> The PSP-side v2 instruction-trace producer now exists for source-owned microprograms: the
> `insn-trace` probe (`PSP-TRACE-001`, `tests/fixtures/psp_oracle/probe_insn_trace.c`) single-steps the
> fixtures of `tests/fixtures/psp_oracle/insn_trace_fixtures.h` on the PSP, and
> `tools/psp_oracle/insn_trace.py` writes the `PSP_HARDWARE` and `LOCAL_COSIM` traces that
> `verify_gates.py` and `tracediff.py --strict-hardware` compare (#312). The resident producer
> for arbitrary code described below remains a proposal.

## GE raster pixel corpus (#343)

`assets/ge_corpus.schema.json` defines version 2 of the source-owned GE corpus,
`tests/fixtures/psp_oracle/ge_corpus.json`. It has two parts.

`probe_runs` holds the measured results of the three #343 probes in `probe_ge_sample.c`, one
acceptance-eligible PSP-3000 run each (see the measured index below): `ge-raster`
(`PSP-GE-RASTER-001`, 189 cells, a 16x4 window each), `ge-weight` (`PSP-GE-WEIGHT-001`, 16 cells,
a 16x17 window each) and `ge-rtt` (`PSP-GE-RTT-001`, 9 cells, the CPU's read of the target's first
row and a 16x12 window each). Per cell it keeps every record except `-draw` (the GE wait outcome
and timings), as the sixteen words the PSP reported, and the window's FNV-1a 64 digest over its
`rN` rows. For `ge-raster` that digest is the one the PSP computed, and
`test_ge_raster_cells_match_psp` in `tests/native/hle_thread_selftest.c` compares the software GE
with the same values (`tools/test_psp_oracle.py` keeps the two in step). Each run's envelope names
its runner commit, model, firmware and PRX digest, and its `RESULT_RECORD` names the private raw
stream.

`cases` holds command-word cases. The first is an untextured solid triangle in a 16×16 8888
framebuffer. On boot 265, 66 pixels read `0x000000ff`. The draw left the cleared stencil byte
alone. The case uses the PSP GE command word layout. Address operands are
explicit relocations to its source-owned vertex words. `solid-triangle-8888-v1` has a dedicated
`PSP-GE-PIXEL-001` producer. Its build binds the fixed declaration and separate initial GE setup
digests and the parser checks both digests, the guard record, the restore and all 16 raw rows.
The probe writes its `-guard` record before it decides: the EDRAM size and base, the GE state, the
display mode and, for the immediate and the next-frame scanout slot, the result, address, stride
and format `sceDisplayGetFrameBuf` gave, then a verdict word, so a refusal names its cause. It
draws only when the EDRAM is the 2 MiB block at `0x04000000`, the GE is idle, the display mode is
the LCD's 480 by 272, and both slots either hold no framebuffer (what standalone PSPLink reports:
PSP-CPU-TIMING-001) or hold a known buffer that starts after the 1 KiB target; it sets no display
buffer of its own. The parser derives the verdict again from the recorded values.
With a raw record the gate derives `framebuffer_sha256` over 1,024 little-endian bytes and compares the
three selected packed values from that same readback. The existing `PSP-GE-001` NaN probe has its own
unchanged route. `test_ge_solid_triangle_matches_psp` replays the setup and command words through
the software GE and checks the same SHA-256 and three pixels.

`test_ge_rtt_cpu_patch_synthetic` checks the software GE alone. After a 16×4 draw, the CPU
patches four pixels in each of two rows. A second draw samples the result. The test checks both
surfaces and their row padding, including a run that drops the other 24 pixels in those rows.
This case has no PSP measurement.

`python tools/psp_oracle/run_psplink.py --ge-corpus-write RUN_REPORT...` writes a probe run from
the runner's report of a `ge-raster`, `ge-weight` or `ge-rtt` launch. It takes only a qualified,
acceptance-eligible `PSP_HARDWARE` envelope with no blockers whose raw result is a complete stream
with every record `PASS` (and, for `ge-raster`, whose reported digests match their rows), and whose
model, firmware, source commit and PRX SHA-256 are the envelope's. It checks every report before it
writes anything. It stores each raw result as `ge-corpus/<test id>-<first 12 digits of the
commit>.txt` in the private results directory and never replaces a record with different bytes. It
writes the corpus only when the gate then refuses nothing and reports each written run `MEASURED`;
otherwise it removes the records it created.

Run `python tools/psp_oracle/run_psplink.py --ge-corpus-gate` to validate the corpus and report each
case and probe run. A case is `MEASURED` only when its source tier is `PSP_HARDWARE`, the oracle
envelope is acceptance-eligible, and the raw result protocol identifies `source=psp`; a probe run
is `MEASURED` only when its raw result, identity included, gives every one of its cells exactly. The
public corpus never inlines raw hardware result text. A private `RESULT_RECORD` names a file
under the private results directory (`--results-directory`, default `oracle/hardware-results/`) by
relative path and SHA-256, and the gate verifies that file. Without that directory a hardware
claim reports `NOT_RUN`, never `MEASURED`; the public checks (cell names and order, record names,
window digests) still run. Software, Vulkan, or PPSSPP data cannot be promoted by setting a
hardware label. The triangle's `RESULT_RECORD` links to the published summary. It gives no hash
of the private stream, so the gate reports `NOT_RUN` for that verification.

**GE raster pixel conformance is partial.** The corpus holds the measured triangle and the 189
`ge-raster`, 16 `ge-weight` and 9 `ge-rtt` cells, each for its exact states only. The software GE
gives every `ge-raster` cell (`test_ge_raster_cells_match_psp`), every `ge-weight` cell
(`test_ge_weight_cells_match_psp`) and six of the nine `ge-rtt` cells (`test_ge_rtt_cells_match_psp`). The other
three, `warm-noflush`, `warm-texsync` and `565-warm-noflush`, read old texels from a PSP's texture cache; the
software GE has no such cache and shows the drawn colour there, which the test names as a known gap. On Vulkan at
render scale 1 (`gpu_coherence_selftest --case psp-raster`, in the `ge-raster` entry below), 169 `ge-raster` cells equal the PSP and 20 stay within 2 per
colour field of it (most differ by 1 or 2, depending on the driver); none is drawn by the software fallback. Other pixel evidence measured on a
PSP but not in `ge_corpus.json`: PSP-GE-SAMPLE-001, PSP-GE-THROUGHZ-001, PSP-GE-MIP-001, PSP-GE-MIP-002,
PSP-GE-LIGHT-001, PSP-GE-OVERLAP-001, PSP-GE-EXACT-001, -002 and -006, the colour cells of PSP-GE-RASTER-002 and the cells of PSP-GE-RASTER-003
and PSP-GE-RASTER-004 (their entries below). Outside this project's PSP runs, or not checked by the gate yet:

- the command-word case above (`NOT_RUN`);
- depth rounding and mapping outside the [public depth tests](#depth-and-clipping).
  PSP-GE-RASTER-003's pass masks alone do not settle how a fractional depth is rounded.
  For a through-mode float z the stored word is
  measured for PSP-GE-THROUGHZ-001's eleven values (its 2026-11-20 run: clamped to 0..65535, fraction dropped);
- depth writes and the depth test at columns at or past the depth buffer width, and a depth-only clear under
  a scissor, outside PSP-GE-RASTER-004's cells (PSP-GE-RASTER-002's own depth cells stay UNDECIDED: its depth
  view read 0 for every word);
- clipping, the guard band, back-face culling, scissor and region rectangles, index buffers, vertex formats,
  and swizzled, DXT and 16- and 32-bit-index CLUT textures outside the cells of PSP-GE-FAMILY-001 and
  PSP-GE-FAMILY-002 and the [public recordings below](#public-psp-recordings);
- lighting, shade mapping and patches outside PSP-GE-LIGHT-001, PSP-GE-FAMILY-001 and those
  recordings, and other texture projection and texture-coordinate generation;
- on Vulkan: render scales above 1, the 20 rounding cells (a known gap, tracked on #2808), and the
  `ge-weight` and `ge-rtt` cells, which no Vulkan case draws.

## Public PSP recordings

These are the `.expected` files in
[pspautotests tests/gpu at c7536502](https://github.com/hrydgard/pspautotests/tree/c7536502bdaacb085d696e89ecfc079a9d508050/tests/gpu):
results that others recorded on a PSP, apart from our own hardware runs (#2808). The tests write their own GE
lists and draw them at 1x with both renderers. That project names no licence yet (its `LICENSE.txt` is a
placeholder). This repository holds the results a PSP gave, as numbers and checksums, and the values that each
scene needs to be the recorded one, but none of that project's code.

The jobs under `exact/` have random vertices or texels, and `lighting/specular` and `lighting/shademap` have 64
chosen normals. Neither is in this repository. Set `PSPAUTOTESTS_GPU` to that revision's local `tests/gpu` folder to
run them. The tests check its tables first, read numbers from them and never run a list of theirs. Without the
folder the graphics self-test reports SKIP for them, and `tools.test_ge_light_curves` says NOT_RUN.
An `exact/` job compares one CRC32 of the 480 visible pixels per row, colour or depth, so a difference does not say
where the PSP rounds.

A result that differs from the PSP has its own expected value, and any change to it fails the test. On Vulkan
these values are lavapipe's (Mesa 25.0.7). A real card rounds its own way, so there the `exact/` jobs only report
what differs.

### Depth and clipping

`tests/native/ge_public_recordings.h` holds the lists for `ge-cpu-profile-validate-selftest` and
`gpu_coherence_selftest --case psp-depth-clip`, which needs a 16-bit depth buffer. The software checks for
`depth/transformprecision` are in `hle-thread-selftest`. A cell is one logged result, the first guard band check
included; a pair of index samples counts as one.

| Recording | Cells | Software matches | Vulkan matches (lavapipe) |
| --- | ---: | ---: | ---: |
| `depth/precision`, `depth/transformprecision` | 117 + 24 | 141 | 141 |
| `clipping/homogeneous`, `clipping/guardband`, `clipping/xycull` | 46 + 19 + 126 | 191 | 191 |
| `commands/cull`, `primitives/indices32` | 32 + 4 | 36 | 36 |
| `exact/planes` | 16 | 8 | 7 |
| `exact/nearclip` | 16 | 6 | 6 |
| `exact/transform` | 16 | 9 | 9 |

- The depth comparisons tell two rules apart: a small negative projection term is lost when it is added to 1, and
  a sprite depth of 4659.5 is compared as 4659. They do not settle general matrix sums.
- The software renderer steps depth and fog in floats and colours in fixed point; Vulkan leaves all three to the
  card.
- Both share the projection and the near-plane cut. With the corners of `exact/transform` jobs 5 and 8 moved one
  sixteenth inward, the recorded CRC comes out. Cutting every clip x and y to 16 significant bits also moves other
  edges and breaks `sprite_transform_corners`, so the rule for that cut is open.

### Textures

The same header holds the lists for `gpu_coherence_selftest --case psp-textures`: 2,618 draws or jobs with printed
results, without the first screen fills. Both renderers give every printed word of `textures/size`,
`texcolors/dxt1`, `dxt3` and `dxt5`, `clut/shifts`, `clut/masks`, `texmtx/source`, `uvs` and `normals`.

- A 256-row sprite that starts 1/16 pixel below the top reads texel 7 of 4096 in its first row. Both renderers now
  keep that offset when an axis shrinks. Other fractional starts are not measured here.
- The DXT tests read RGB twice, the second time blended over white. They do not read the alpha of DXT1's black
  texel. The two rows called "Reversed" leave normal reversal off.

The software renderer gives 15 of the 16 jobs of `exact/texture`. Job 0 of experiment 93 gives 4413d502 on both
renderers, where the PSP gives 1b5092a1: one CRC for twelve triangles cannot tell coverage from the choice of the
mip level. On Vulkan three more jobs may be one or two steps off per channel: job 0 of experiment 52, job 1 of experiment 53
and job 1 of experiment 114 multiply or blend two colours, which every card rounds its own way.

### Lighting and patches

`python -m unittest tools.test_ge_light_curves` draws these in software. Set `GE_VULKAN_TEST` to the built
`gpu_coherence_selftest.exe` for Vulkan as well. Its Vulkan values are lavapipe's.

| Recording | Cells | Software matches | Vulkan matches (lavapipe) |
| --- | ---: | ---: | ---: |
| `commands/light` | 201 | 174 | 174 |
| `lighting/specular` | 32 | 32 | 32 |
| `lighting/shademap` | 32 | 32 | 32 |
| `exact/lighting` | 9 | 2 | 2 |
| `exact/curves` | 16 | 2 | 2 |
| `primitives/spline` | 28 | 24 | 15 |
| `primitives/bezier` | 22 | 19 | 13 |

- The first three read one pixel per box, and the specular one reports steps of four. With spot cutoff 1 the PSP
  lights part of the box, while our float calculation leaves it dark. The other 24 light differences are one step
  per channel.
- A picture cell is a tile of 40 by 40 pixels. With four divisions the PSP draws five points across and five down,
  both edges included. Rounding a patch vertex's RGB up fits the point colours and the flat and indexed examples.
  Patch alpha, and how often a shared edge is drawn, are not measured.
- What still differs is colour interpolation, line coverage and the end weights of splines, and in the `exact` jobs
  the light vectors, spot power, patch positions, depth and normals.

## Measured to date (index — exact cells only, do not generalize)

The loops below are proposals. These cells are already measured; they are not
proposals. Each claim covers only the exact fixture named:

- **DMA concurrency** (live record: issue #23): on the qualified
  PSP-3000-series / 6.61 / ARK-5.1.0 route (2026-08-27), a second-context
  `sceDmacTryMemcpy` returned BUSY (`0x80000021`) in 64/64 trials while the
  first transfer was pending, and a concurrent blocking `sceDmacMemcpy`
  waited and returned 0 in 64/64 trials. Re-measured on 2026-10-23 on a
  PSP-3000 / 6.6.1 / PSPLink v3.2.1 (probe `c2632954`, historical issue #303):
  the same 64/64 results for all three combinations, a 1 MiB VRAM-to-VRAM
  first call lasting 4.43 to 4.55 ms for both APIs, a BUSY second `Try` returning
  in 14 to 90 us, a blocking second call returning 0 after 8.73 to 8.88 ms, and
  the full 1 MiB destination intact in every trial. Invalid-tail
  full-span-validation-vs-truncation precedence remains NOT_MEASURED (the
  probe's setup gate SKIPped; the assumed boundary was invalid for the
  64 MiB route), and main keeps its conservative behavior there.
- **DMA size-zero pointer cells** (issue #303): on a PSP-3000 / 6.61 /
  ARK-5.1.0, pspver 6.6.0 (2026-11-03, boot 109, commit `99a384bb`),
  `invalid-tail-s0-a-memcpy`, `invalid-tail-s0-b-memcpy`,
  `invalid-tail-s0-c-memcpy`, `invalid-tail-s0-d-memcpy`,
  `invalid-tail-s0-a-try`, `invalid-tail-s0-b-try`, `invalid-tail-s0-c-try`
  and `invalid-tail-s0-d-try` each returned `0x80000104` with no byte changed:
  size 0 with a NULL destination, a NULL source, both pointers owned, or
  destination `0xFFFFFFFF`. The size check precedes the pointer checks.
- **DMA over-long requests inside owned memory** (issue #303, Tier B): on a PSP-3000 / 6.61 /
  ARK-5.1.0, pspver 6.6.0 (2026-11-06, boots 139 (memcpy-dst), 140 (memcpy-src), 141 (try-dst) and 142 (try-src), commit `8db3ec9d`, each
  acceptance-eligible with `setup_mask=0x07`), `invalid-tail-b1-delta-0001`, `invalid-tail-b1-delta-0004`,
  `invalid-tail-b1-delta-1000`, `invalid-tail-b1-delta-2000`, `invalid-tail-b2-delta-0001`,
  `invalid-tail-b2-delta-0004`, `invalid-tail-b2-delta-1000`, `invalid-tail-b2-delta-2000`,
  `invalid-tail-b3-delta-0001`, `invalid-tail-b3-delta-0004`, `invalid-tail-b3-delta-1000`,
  `invalid-tail-b3-delta-2000`, `invalid-tail-b4-delta-0001`, `invalid-tail-b4-delta-0004`,
  `invalid-tail-b4-delta-1000` and `invalid-tail-b4-delta-2000` each returned 0 and moved all 0xc000 + delta
  requested bytes, from `sceDmacMemcpy` (B1, B2) and `sceDmacTryMemcpy` (B3, B4), with the over-long end at
  the destination (B1, B3) or the source (B2, B4). With a destination tail the owned post-guard and overflow
  band changed exactly as far as the request reached; with a source tail the over-read guard bytes arrived in
  the destination. Nothing past a request changed and the source stayed intact. Every request lies inside
  memory the probe owns, so these cells say nothing about a span across an unmapped edge.
- **DMA 8 MiB copy** (issue #303, large transfers): on a PSP-3000 / system software 6.61, pspver 6.6.0, XMB
  context (2026-12-20, boot 334, commit `c25ed74c4`; `dma-size-matrix-cell` PRX built with
  `DMAC_SIZE_REQUEST=0x00800000u`, sha256 `29d56861387bbcf3180dff56be8dd3cad10cea949269f24959f0e968c1fa81c5`,
  after the `transport-write` preflight, sha256
  `befeef79c2f1b3c8ccc26984278f66237c041c33a96e256ad14522ce922beddd`; both envelopes acceptance-eligible),
  `size-matrix-memcpy-0x00800000` and `size-matrix-try-0x00800000` each returned 0 in 3/3 calls and moved
  all `0x800000` bytes between two `0x802000`-byte partition-2 blocks the probe owns (HighAligned at 4 KiB,
  main RAM, both spans page aligned, cache written back and invalidated around each call; every 4-byte word
  of the pattern unique). Nothing in either block's redzones changed and the source stayed intact. The slowest
  of the three calls took 54,437 us (`sceDmacMemcpy`) and 54,138 us (`sceDmacTryMemcpy`). The runtime copies
  the whole span, as measured; its channel window for sizes above `0x100000` extends the `0x80000`-`0x100000`
  timing segment and gave about 69,319 us here, longer than any measured call. That run did not record the clocks;
  `PSP-DMAC-003` below measures the same size at 222/111 and 333/166 MHz, and these calls fit the faster pair. An earlier launch of the same cell at `2b6e62156` (boot 333) is CAPTURED only: its
  plain High blocks were not page aligned under the XMB, so both records were setup SKIPs and no DMA ran.
- **VFPU fixtures** (live record: issue #40): Group A vhdp/vdot NaN/Inf
  matrix, 13 records PASS across 4 launches in two sessions; Group B 91-cell
  overlap matrix, all PASS across 3 bitwise-identical launches; same qualified
  route and date. Its cells show in which order a form writes over its own
  operands: [VFPU prefix forms](#vfpu-prefix-forms) has the rules.
  Bulk random differential fuzz (Loop A) remains unbuilt, and
  the PPSSPP-derived-table warning stands for every unmeasured encoding. The
  NaN words and flushed-sum zero signs of the vdot, vhdp, vmmul.t and vtfm3.t
  cells are superseded by PSP-VFPU-FUNNEL-001 and an unrecorded read of probe
  case `vfpu-wide-dot-matrix`, which returned 0x7f800001 and +0 for them.
- **Out-of-domain transcendental arguments** (issue #69): `HARDWARE_MEASURED`
  for these 14 exact raw words on the authorized PSP-3000-series / 6.61 /
  ARK-5.1.0 route (2026-09-30). Fixture: `tests/fixtures/vfpu_oracle/vfpu_probe.c`
  (`FIXTURE_BUILD_ID nakagawa-vfpu-oracle-v1`), whose source-owned
  `VASIN_DOMAIN_INPUTS` list (now in the shared
  `tests/fixtures/vfpu_oracle/vfpu_oracle_cases.h`, so `src/rt/vfpu_oracle_host.c`
  prints the same records) fed the console; each word produced one record,
  `vfpu-vasin-domain-arg00` through `vfpu-vasin-domain-arg13`, in the table's
  order. These were two fresh USBHostFS/PSPLink sessions of that single probe
  (no multi-fixture campaign identifier applies); both returned
  byte-identical records, and the raw captures and the PRX digest stay
  private. `FIXTURE_BUILD_ID` names the source fixture, not the built PRX: this
  probe's `NAKAGAWA_PSP_META` record still carries the all-zero binary and
  commit placeholders (unlike `tests/fixtures/psp_oracle/probe.c`, which refuses to
  build without a commit), so this is a documented-run measurement of these
  exact words, not a device-bound capture, and the PSP oracle runner would
  classify it `IDENTITY_NOT_BOUND` / not acceptance-eligible. The project's shared runtime `vasin` helper (`sr_vfpu_asin`)
  returns the signed invalid signaling NaN that the PSP returned for every
  sampled out-of-domain word, and the endpoints return themselves. Do not
  clamp these NaNs in VASIN: downstream handling is required, and both
  rasterizer paths already drop and count non-finite primitives. This is
  evidence for these exact words, not every possible out-of-domain encoding.

  | Input word | PSP result word |
  | :--- | :--- |
  | `0xBF800000` | `0xBF800000` |
  | `0x3F800000` | `0x3F800000` |
  | `0xBF800001` | `0xFF800001` |
  | `0x3F800001` | `0x7F800001` |
  | `0x3F80000B` | `0x7F800001` |
  | `0xBF80000B` | `0xFF800001` |
  | `0xBF80DABC` | `0xFF800001` |
  | `0xBF82026A` | `0xFF800001` |
  | `0xBF8FA2B7` | `0xFF800001` |
  | `0xBF9A419C` | `0xFF800001` |
  | `0xBFB63DDA` | `0xFF800001` |
  | `0xBFFB5A51` | `0xFF800001` |
  | `0xBFFFFE00` | `0xFF800001` |
  | `0xC0000000` | `0xFF800001` |

  A qualified private-title route reaches this edge: its `NAN_TRAP`
  diagnostic on the main-menu transition shows the guest rotation solve
  leaving the arc-sine domain (`|x|` in `[1.026, 2.0]`) and propagating to the
  uploaded bone matrices. The measured result does not establish the root
  cause of the one-frame skinned-model corruption; that issue remains in the
  works under #69.
- **Display/vblank masking** (detail: `ARCHITECTURE.md` display-mask section
  and the shipped `PSP-DISPLAY-001` oracle results): masked-window behavior is
  HARDWARE_MEASURED (+0 when no period crossed, +1 when one or two crossed,
  12/12 per delay); enabled-starved behavior stays CORROBORATIVE_ONLY and the
  software/hardware renderers stay non-oracles.
- **CPU exception entry** (runs PSP-A1-01, PSP-A2-01, PSP-A3-01; campaign
  `psp-hw-20260917`, 2026-09-17, PSP-3000 / 6.61 / ARK-5.1.0, user-mode PRX
  probes loaded through PSPLink; fixtures `exception-a1`..`exception-a3` in
  [`tests/fixtures/psp_oracle/`](../tests/fixtures/psp_oracle/README.md)):
  - A user-mode `break` reports EPC = the `break` address (not +4) and Cause
    `0x10000024` (ExcCode 9, BD 0). The frame's Status is `0x00088613` (EXL 1,
    user mode, IE 1, IM `0x86`), and the loaded argument and temporary
    registers are preserved.
  - The same `break` in the delay slot of an always-taken branch reports
    EPC = the branch address and Cause `0x90000024` (BD 1). Neither successor
    path executed.
  - A user-mode `lw` from a kernel-segment address raises AdEL (ExcCode 4):
    EPC = the load instruction, BadVAddr = the effective address, and the
    destination register is unchanged.
  - Cause bit 28 read as 1 in all three runs, so treat the CE field as
    undefined for non-coprocessor-unusable exceptions.
- **Non-finite vertex position and lit colour in the GE** (issue #69; scalar words
  measured, rasterization not): what the PSP GE rasterizes for a vertex whose clip position, projected
  screen position or lit colour channel is NaN or infinite is **NOT_MEASURED**.
  No public PSP documentation states a result, and PPSSPP's software GE was not
  usable as an oracle for the cell either (its screen acceptance and its
  bounding-box minimum/maximum both compare false against NaN, so no culling
  verdict is implied by its source either). Both rasterizer paths therefore
  fail closed: `src/rt/ge.c` drops the primitive and counts it (`GESTAT+ ...
  nonfinite=`, and `drop-nonfinite` in the per-draw `TRIDRW+` line) instead of
  rasterizing it from a host `(int)NaN` conversion, and the Vulkan rasterizer
  (`src/rt/gpu_sdl3vk/ge_gpu.c`) applies the same rule at its capture seam
  (`GEGPU stats: ... nonfinite=`) instead of handing a NaN `gl_Position` to the
  fixed-function clipper, whose verdict for NaN is undefined. The two share one
  predicate (`ge_vtx_finite` in `src/rt/ge_shared.h`) so they cannot disagree.
  `CASE=ge-nan` now emits `PSP-GE-001` raw-word records for qNaN, positive and
  negative infinity, negative zero, and the minimum positive denormal. It also
  hashes the PSP framebuffer after direct screen-coordinate, clip-position,
  and lit-normal triangles. It ran on a PSP-3000 on 2026-10-10 (`f6ccfb33`) and
  again on 2026-10-15 (`f2d6c91a`) with identical records, and the measured
  index publishes its words. It does not repeat the already measured VASIN
  edge words, and its framebuffer hashes have not established a hardware
  rasterization rule; this GE boundary is not established (#69 is closed). The out-of-domain arc-sine argument that can produce a
  non-finite bone matrix remains a separate cell.
- **Audio query and blocking-output semantics** (issue #311; `CASE=audio-query`):
  MEASURED in the index row above (2026-10-10, PSP-3000, 6.61 / ARK-5.1.0). The
  probe captures both channel rest-length spellings, two bounded channel output
  blocks, one silent Output2 block, rest-sample queries, raw returns, and elapsed
  microseconds, with no acoustic claims. The probe drains Output2 before its
  release, so that index row does not show the busy return. The Output2 release
  rule comes from the 2026-10-01 comment on issue #311 (PSP-3001, firmware 6.6.1,
  PSPLink 3.2.1; raw records private): releasing while samples are queued returns
  `0x80268002` and leaves Output2 reserved, a following `sceAudioSRCChReserve`
  also fails with `0x80268002`, draining `sceAudioOutput2GetRestSample` to 0
  first lets the release succeed, and `sceAudioChRelease` succeeds right after
  blocking output. `h_AudioOutput2Release` in `src/rt/hle.c` implements the
  release rule. The `sceAudioSRC*` handlers (`h_AudioSRCChReserve`, `h_AudioSRCChRelease` and
  `h_AudioSRCOutputBlocking`, #339) share its slot and implement the 2026-10-15 SRC measurements.
- **DMAC alignment and overlap cells** (issue #303; `CASE=dma-cells`):
  93 records passed. The source-owned buffer matrix covers both APIs, unaligned source
  and destination residues, paired unaligned addresses, and overlap in both
  directions. It records cache-disciplined copy observations and owned-buffer
  guards; the previously measured size matrix is not repeated. The Tier S
  invalid-tail cells below were measured on 2026-11-03 and the Tier B cells on
  2026-11-06. Both tiers exercise only
  zero-length pointer validation and bounded copies wholly inside owned RAM.

**DMA invalid-tail cells (issue #303).**

The old destination-tail shape issued a DMA write beyond probe ownership and
therefore remains `SKIP`. The new `dma-invalid-tail-s0` and four existing
`dma-invalid-tail-*` launch names use the two bounded tiers measured below.

Each launch obtains one page-aligned partition-2 block from sysmem's
HighAligned type (4, alignment `0x1000`) with `sceKernelAllocPartitionMemory`.
Plain `PSP_SMEM_High` gave a page-aligned block in the standalone-PSPLink
context but not under the XMB, where the top of partition 2 is partly
allocated (2026-11-03, `setup_mask=0x1`). Its `0x11000` bytes have this fixed
layout:

| Region | Size | Fill | Purpose |
| --- | ---: | ---: | --- |
| Pre-guard | `0x1000` | `0x5A` | Detect writes before the payload |
| Payload | `K = 0xC000` | `0xC3` | Disputed oracle payload boundary |
| Post-guard | `0x1000` | `0xC3` | Classify the first bounded overrun bytes |
| Overflow band | `0x2000` | `0xA5` | Own and classify further bounded overrun bytes |
| Tail-guard | `0x1000` | `0x96` | Detect writes past the owned band |

A compile-time `_Static_assert` proves `K + max_delta` fits between the payload
start and the end of the post-guard plus overflow band. While the block is
held, the probe asks `PSP_SMEM_Addr` to allocate one page at `block_end`. It
must be refused and is recorded in `setup_mask`; an allocation success or
invalid geometry emits `SKIP` before any DMAC call. Each transfer is bracketed
by `sceKernelDcacheWritebackInvalidateRange` and
`sceKernelDcacheInvalidateRange` through the shared DMAC cache helpers.
`setup_mask=0x07` means allocation, page geometry and end-neighbor refusal all
passed (bits 0 through 2). The end is the only boundary a cell can cross: a
Tier B request runs from the payload towards it and a Tier S request moves
nothing. Until 2026-11-03 the gate also demanded a refused page below the
block (bit 3); below a High block that page is ordinary allocatable user
memory, so every cell was `SKIP` (2026-10-10, 2026-10-15 and 2026-11-02 runs,
`setup_mask=0x7`).

The setup-failure **SKIP rule is shared by Tier S (S0) and Tier B (B1-B4)**:
`setup_mask != 0x07`, `executed=0`, `cache_discipline=0`, and
`source_intact=0` (unmeasured, not a failed integrity observation). `P`,
`matches`, `guards_outside`, `post_guard`, `overflow_band`, and
`payload_mutations` must all be zero; SKIP cannot claim transfer observations.
The native producer regression compiles the real `dmac_invalid_emit_skips`
calls and feeds their S0/B1-B4 output to the shared parser. It also executes
wrong-integrity-argument mutants and requires parser rejection. This is
public-safe producer/protocol evidence, not a physical PSP capture.

Records separate `guards_outside` (pre-guard plus tail-guard), `post_guard`,
and `overflow_band` mutation counts. Any outside-guard mutation fails the
record and the parser rejects it. Raw addresses are diagnostics only. A Tier B
destination full copy changes `min(delta, 0x1000)` post-guard bytes and
`max(delta - 0x1000, 0)` overflow-band bytes; their sum is the observed copy
beyond `K`.

Tier S runs S0-a through S0-d for both APIs with `size=0`: null destination,
null source, both pointers owned, and destination `0xFFFFFFFF` respectively.
Every PASS record must show `P=0`, no payload or guard mutations, intact
source, and the complete ownership proof. `S0-c` is the control for firmware that may
reject a zero size even when both pointers are owned. These cells isolate
pointer handling at zero length; the K1-K4 large-span hypotheses do not define
all zero-length pointer outcomes, so raw return codes remain observations.

**Tier S measured 2026-11-03** (PSP-3000, system software 6.61, ARK-5.1.0
(owner); pspver 6.6.0; boot 109; commit `99a384bb`; `dma-invalid-tail-s0` after
the transport-write preflight; 8 records and the done record, all PASS,
acceptance-eligible, `setup_mask=0x07`). Every S0 cell answered `0x80000104`
(illegal size) from both `sceDmacMemcpy` and `sceDmacTryMemcpy`: a NULL
destination, a NULL source, both pointers owned, and destination `0xFFFFFFFF`,
all with size 0. No payload, guard or source byte changed. The size check
therefore precedes the pointer checks; `src/rt/hle_cache_dma.c` already orders
them so, and `test_dmac_hardware_semantics` pins the three bad-pointer shapes.
The four Tier B launches ran on 2026-11-06 (boots 139 (memcpy-dst), 140 (memcpy-src), 141 (try-dst) and 142 (try-src), commit `8db3ec9d`, each acceptance-eligible,
`setup_mask=0x07`): every B1-B4 request returned 0 and moved all 0xc000 + delta bytes, nothing past a request
changed, and the source was intact.

Tier B keeps each entire request inside the same allocation or a module-owned
array. The four existing launch names map to B1-B4, each with
`delta ∈ {1, 4, 0x1000, 0x2000}`:

| Cell | API | Endpoint | Owned shape |
| --- | --- | --- | --- |
| B1 | `sceDmacMemcpy` | destination | Destination begins at payload; the post-guard and overflow band absorb the requested tail |
| B2 | `sceDmacMemcpy` | source | Source begins at payload and the owned post-guard/band contain the read tail; destination is fully owned |
| B3 | `sceDmacTryMemcpy` | destination | Same bounded destination geometry as B1 |
| B4 | `sceDmacTryMemcpy` | source | Same bounded source geometry as B2 |

The candidate predictions for these declared-boundary controls are:

| Candidate | B1/B3 destination observation | B2/B4 source observation |
| --- | --- | --- |
| K1 refuse-too-large | Error, `P=0`, no guard mutations | Error, `P=0`, no guard mutations |
| K2 prefix-truncate at `0xC000` | `P=K`, no post-guard/band mutations | `P=K`, source stays intact |
| K2′ stop at the declared payload end | `P=K`, no post-guard/band mutations | `P=K`, source stays intact |
| K3 full copy without atomic validation | `P=K+delta`; mutations stay in the owned post-guard/band | `P=K+delta`; source stays intact |
| K4 validate the complete physical span | Same as K3 because the whole request is owned | Same as K3 because the whole request is owned |

The 2026-10-01 valid-span matrix already showed complete copies through 1 MiB,
so K1/K2 remain listed for comparison but are refuted for those qualified
valid spans. Tier B proves the guards can observe a contained destination
overrun; it cannot distinguish K3 from K4 and does not make the declared
payload end an invalid physical address. No cell sends a destination tail
outside ownership, enters VRAM (`0x04000000..0x041FFFFF`), targets kernel/MMIO
memory, uses an assumed top-of-RAM address, or re-enables the 1 MiB invalid-tail
variant (`PSP_LARGE_MEMORY=0` remains in force). On 2026-12-28 the maintainer
ruled out running a copy past the end of memory on a PSP because it can hang
the console (#303). K3 versus K4 stays unmeasured. The runtime refuses the
whole request without copying any bytes or notifying the renderer.

- **Zero-duration thread yield and callback behavior** (scheduler work tracked
  by #340, related to #290; `CASE=delay-zero`; exact cells
  `delay-threadcb-zero`, `delay-thread-zero`, and `delay-zero-done`):
  **HARDWARE_MEASURED** on PSP-3000-series / 6.61, from the accepted 2026-10-01
  PSPLink campaign, build `8e95dc24`. With an equal-priority ready worker
  thread and a pending callback configured before each call:
  - `sceKernelDelayThread(0)` returns 0 without yielding to the equal-priority
    ready thread and without dispatching the pending callback.
  - `sceKernelDelayThreadCB(0)` returns 0 without yielding to the equal-priority
    ready thread, and dispatches the pending callback (exactly once).
  For these exact cells, zero-duration delays do not park or switch to the
  equal-priority ready thread; only `sceKernelDelayThreadCB` dispatches the
  pending callback before returning. Broader scheduler and callback-pump
  behavior is not measured beyond these cells (#340 is closed).
- **Misaligned data access** (runs PSP-A3-02 and PSP-A3-03; same route,
  campaign and console; fixtures `exception-a3-mload` and `exception-a3-mstore`,
  which are `probe_exception_a3.c` built with `-DA3_CASE=2` and `=3`):
  - A misaligned user-mode **load** (`lw $t6, 2($t5)`) raises AdEL, Cause
    `0x10000010` (ExcCode 4). A misaligned **store** (`sw $t6, 2($t5)`) raises
    AdES, Cause `0x10000014` (ExcCode 5). The two are distinct codes, not one
    shared address error.
  - EPC is the faulting access itself, cross-checked against the address the
    probe recorded for its own instruction before faulting.
  - **BadVAddr is the effective address including the misaligned low bits**
    (base + 2), not the address rounded down to alignment.
  - The destination register is unchanged on the faulting load, and execution
    did not continue past the access.
  - The base in both runs is a 16-byte-aligned, mapped, writable buffer the
    probe module owns, so the fault is attributable to the low address bits
    rather than to an absent page.
  - Cause bit 31 (BD) was clear in both. The delay-slot, halfword,
    `lwl`/`lwr`/`swl`/`swr` and VFPU load/store cases were measured afterwards
    (PSP-A3-04 to PSP-A3-15, below); no VFPU alignment cell from that list
    remains unmeasured.
  - Cause bit 28 read as 1 in all three runs, so treat the CE field as
    undefined for non-coprocessor-unusable exceptions.
- **CPU exception delay-slot and width cells** (runs PSP-A3-04, PSP-A3-05,
  PSP-A3-06; same route and campaign `psp-hw-20260917`; fixtures
  `exception-a3-delayslot`, `exception-a3-half-load`, `exception-a3-half-store`
  and `exception-a3-unaligned`, which are `probe_exception_a3.c` built with
  `-DA3_CASE=4`, `=5`, `=6` and `=7`):
  - A misaligned `lw $t6, 2($t5)` in the delay slot of an always-taken branch
    raises AdEL: EPC = the branch address (`0x088043B8`, not the load at
    `0x088043BC`), Cause `0x90000010` (ExcCode 4, BD 1), BadVAddr =
    the effective address `0x08821C52` (t5 `0x08821C50` + 2, low bits kept).
    The destination register is unchanged and neither successor executed.
    This mirrors PSP-A2-01, which measured the same BD/EPC rule for `break`.
  - A halfword load (`lh $t6, 1($t5)`) at an odd address raises AdEL, Cause
    `0x10000010` (ExcCode 4, BD 0): EPC = the access `0x08838CB8`, BadVAddr =
    `0x088564F1`. A halfword store (`sh $t6, 1($t5)`) at an odd address
    raises AdES, Cause `0x10000014` (ExcCode 5, BD 0): EPC = `0x0886D4B8`,
    BadVAddr = `0x0888ACF1`. Both bases are 16-byte-aligned owned buffers,
    so the rule is width-relative (odd faults for a halfword).
  - `lwl`/`lwr`/`swl`/`swr` across alignment boundaries complete normally
    (negative control: the probe returned via `sceKernelExitGame` and wrote
    `host0:/a3_unaligned_results.txt`, no exception). For source bytes
    `11 22 33 44 55 66 77 88 99 aa bb cc`, the `lwl v0,1(t0)` +
    `lwr v0,4(t0)` pair loaded `0x88776655`, single `lwl`/`lwr` at +2 gave
    `0x332211ff` / `0x00004433`, matching the `sr_lwl`/`sr_lwr` merge model
    bit-for-bit. The exemption in `LLE_ACCESS`, the interpreter width table
    and `sr_cpu_data_access_fault` (never guarded) is thereby measured.
  - Status in all faulting runs is `0x00088613`, as in PSP-A1-01/A2-01/A3-01.
- **VFPU load/store alignment cells** (runs PSP-A3-08, PSP-A3-09 (+4 and +8
  variants), PSP-A3-10, PSP-A3-11; same route and campaign `psp-hw-20260917`;
  fixtures `exception-a3-vfpu-lvs`, `exception-a3-vfpu-lvq4`,
  `exception-a3-vfpu-lvq8`, `exception-a3-vfpu-svq4` and
  `exception-a3-vfpu-aligned`, which are `probe_exception_a3.c` built with
  `-DA3_CASE=8`, `=9`, `=10`, `=11` and `=12`):
  - Every VFPU probe runs with main-thread attribute
    `THREAD_ATTR_USER | THREAD_ATTR_VFPU`. No run reported CpU (ExcCode 11),
    which confirms the attribute held: the measured codes are AdEL/AdES (4/5),
    not coprocessor-unusable. Status reads `0x40088613` in all four faulting
    runs -- the historical `0x00088613` plus CU2 (`0x40000000`), the VFPU-enable
    bit the attribute sets.
  - A single VFPU load (`lv.s S000, 0($t5)`, `0xC9A00000`) at base+2 of an
    owned 16-byte-aligned buffer raises AdEL: EPC = the access `0x088043B8`
    (cross-checked against the recorded `a3_load_instruction`), Cause
    `0x10000010` (ExcCode 4, BD 0), BadVAddr = `0x08821C92` (t5, i.e. base
    `0x08821C90` + 2, low bits kept). Singles therefore need 4-byte alignment.
  - A quad VFPU load (`lv.q C000, 0($t5)`, `0xD9A00000`) at base+4 raises AdEL:
    EPC = `0x08838CB8`, Cause `0x10000010`, BadVAddr = `0x08856584` (base
    `0x08856580` + 4). The same load at base+8 also raises AdEL: EPC =
    `0x0886D5B8`, Cause `0x10000010`, BadVAddr = `0x0888AE78` (base + 8). Quads
    therefore need 16-byte alignment -- a 4-byte or 8-byte rule would have let
    one or both of these through.
  - A quad VFPU store (`sv.q C000, 0($t5)`, `0xF9A00000`) at base+4 raises
    AdES: EPC = the store `0x088A1EB8`, Cause `0x10000014` (ExcCode 5, BD 0),
    BadVAddr = `0x088BF794` (base `0x088BF790` + 4). Quad stores match the
    16-byte rule with the store code.
  - The negative control returns normally (via `sceKernelExitGame`) and writes
    `host0:/a3_vfpu_aligned_results.txt`, no exception: an aligned `lv.q` /
    `sv.q` round-trip reproduces the source quad bit-for-bit (`11223344
    55667788 99aabbcc ddeeff00`), and `lvl.q` / `lvr.q` at the 4-byte-aligned
    unaligned-to-16 address src+4 complete without faulting (C010 lanes land as
    `aaaaaaaa bbbbbbbb 11223344 55667788`, C020 as `55667788 99aabbcc ddeeff00
    dddddddd` from the `aaaaaaaa..dddddddd` fill). The left/right bypass in
    `LLE_ACCESS`-style guarding is thereby measured for the VFPU group, exactly
    as PSP-A3-06 did for `lwl`/`lwr`/`swl`/`swr`.
  - Encoding note the probes worked around: the low two bits of a VFPU memory
    offset belong to the register encoding (`lv.s S000, 2($t5)` assembles to
    `lv.s S002, 0($t5)`), so every faulting VFPU probe holds the full effective
    address in `$t5` with offset 0.
  - Guard wiring is now wired in both CPU tiers under `--lle-cpu`:
    `tools/codegen.py` emits the VFPU memory forms from `vfpu_effect()`
    through the same `sr_cpu_guard_access()` call as scalars (lv.s/sv.s width
    4, lv.q/sv.q width 16, lvl/lvr/svl/svr width 0 bypass), `sr_vfpu_interp()`
    checks before the access, and the interpreter width table carries the VFPU
    rows at the same point relative to the access as scalar loads/stores.
    Default (non-LLE) output is byte-identical. The remaining VFPU cells
    (`sv.s` at +2, `sv.q` at +8, VFPU in a delay slot, left/right at odd) are
    measured in the next section, which confirms this guard rather than
    contradicting it.
- **VFPU remaining alignment cells** (runs PSP-A3-12, PSP-A3-13, PSP-A3-14,
  PSP-A3-15; same route and campaign `psp-hw-20260917`; fixtures
  `exception-a3-vfpu-svs`, `exception-a3-vfpu-svq8`,
  `exception-a3-vfpu-lvq-delay` and `exception-a3-vfpu-lvl-odd`, which are
  `probe_exception_a3.c` built with `-DA3_CASE=13`, `=14`, `=15` and `=16`):
  - Every probe runs with main-thread attribute
    `THREAD_ATTR_USER | THREAD_ATTR_VFPU`. No run reported CpU (ExcCode 11):
    the measured codes are AdEL/AdES (4/5), not coprocessor-unusable, and
    Status reads `0x40088613` in all three faulting runs.
  - A single VFPU store (`sv.s S000, 0($t5)`, `0xE9A00000`) at base+2 raises
    AdES: EPC = the store `0x088FB1B8` (cross-checked against the recorded
    `a3_load_instruction`), Cause `0x10000014` (ExcCode 5, BD 0), BadVAddr =
    `0x08918A92` (base `0x08918A90` + 2, low bits kept). Singles therefore
    need 4-byte alignment on the store side too, matching the `lv.s` load
    cell (PSP-A3-08) with the store code.
  - A quad VFPU store (`sv.q C000, 0($t5)`, `0xF9A00000`) at base+8 raises
    AdES: EPC = `0x0892FAB8`, Cause `0x10000014`, BadVAddr = `0x0894D388`
    (base `0x0894D380` + 8). Together with PSP-A3-10 (`sv.q` at +4), quads
    need 16-byte alignment on the store side -- an 8-byte rule would have let
    this through.
  - A quad VFPU load (`lv.q C000, 0($t5)`, `0xD9A00000`) at base+4 in the
    delay slot of an always-taken branch (`b`, `0x10000005` at `0x089643B8`,
    load at `0x089643BC`) raises AdEL with Cause `0x90000010` (ExcCode 4,
    BD 1): EPC = the branch `0x089643B8` (not the load), BadVAddr =
    `0x08981C64` (base `0x08981C60` + 4). This mirrors PSP-A3-04, which
    measured the same BD/EPC rule for a scalar word, so the `in_delay`
    bookkeeping in `sr_cpu_guard_access()` is thereby measured for the VFPU
    group.
  - The odd-address control returns normally (via `sceKernelExitGame`) and
    writes `host0:/a3_vfpu_lvl_odd_results.txt`, no exception: `lvl.q C010,
    0($t5)` (`0xD5A10000` at `0x08998C9C`) at the odd address `0x089B6421`
    (src base `0x089B6420` + 1) completes without faulting, leaving
    `aaaaaaaa bbbbbbbb cccccccc 11223344` from the `aaaaaaaa..dddddddd` fill
    (only the merged lane takes the source word `11223344`). The width-0
    left/right bypass is thereby measured at an odd address, exactly as
    PSP-A3-11 did at a 4-byte-aligned address.
  - The same offset-0 encoding note applies: every faulting probe holds the
    full effective address in `$t5` with offset 0, and each frame's `t5`
    equals BadVAddr while `t6` stays `0x0badc0de` and `t7` stays unwritten.
- **Kernel-object semantics** (runs PSP-B1-01, PSP-B2-01, PSP-B3-01; same
  route and campaign; fixtures `kobj-b1`, `wait-b2`, `kernel-b3`):
  - *Error codes for unknown IDs:*

    | Object | Code |
    | --- | --- |
    | Semaphore | `0x80020199` |
    | Event flag | `0x8002019A` |
    | Mailbox | `0x8002019B` |
    | VPL | `0x8002019C` |
    | FPL | `0x8002019D` |
    | Message pipe | `0x8002019E` |
    | Alarm | `0x8002019F` |
    | Callback | `0x800201A1` |
    | VTimer | `0x800201BE` |
    | Thread | `0x80020198` |

  - *Wait outcomes:*
    - A timeout returns `0x800201A8` and writes the remaining timeout (0).
    - A cancel returns `0x800201A9`, from CancelSema, CancelEventFlag or
      CancelReceiveMbx.
    - ReleaseWaitThread returns `0x800201AA`.
    - Deleting the object being waited on (semaphore, FPL) returns
      `0x800201B5` to the waiter while the delete itself succeeds.
  - *Semaphores:*
    - Signalling past max returns `0x800201AE` and leaves the count unchanged.
      `Signal(0)` returns 0. `Signal(-1)` returns 0 and decrements the count.
    - Create accepts init > max and max 0. Attr `0xFFFFFFFF` returns
      `0x80020191`.
    - `CancelSema(-1)` resets the count to the initial count.
  - *Event flags:*
    - `ClearEventFlag(mask)` keeps only the bits in mask.
    - Wait mode `0x20` clears only the matched bits; `0x10` clears the whole
      pattern.
    - An unmet poll writes the current pattern to outBits. Bits 0 returns
      `0x800201B1`.
    - A second waiter on a single-wait flag returns `0x800201B0` immediately.
  - *FPL and VPL:*
    - FPL blocks are exactly blockSize apart.
    - A 1024-byte VPL reports 992 bytes. Each VPL allocation costs
      `roundup(size, 8) + 8`, and allocations run from high addresses
      downward.
    - Both pool types can be deleted while blocks are held, and a freed block
      is handed directly to a waiter.
  - *LwMutex:*
    - The workarea is `lockLevel`, `lockThread`, `attr`, `numWaitThreads`,
      `uid`.
    - An owner's unlock hands ownership directly to the waiter.
    - A TryLock that cannot own, or has count 0, returns `0x800201C4`.
    - A non-owner or underflowing unlock returns `0x800201CC`.
    - A self-held non-recursive timed Lock fails immediately with
      `0x800201CF`.
    - Delete writes `0xFFFFFFFF` to `lockThread` and `uid`.
  - *Message pipes:*
    - An all-or-nothing send without room returns `0x800201B3`; mode 1 sends
      what fits.
    - A size larger than the buffer returns `0x800201BC`.
    - A blocked receiver is served directly by a sender.
  - *Mailboxes:*
    - FIFO mailboxes link packets circularly.
    - Attr `0x400` delivers by ascending `msgPriority` (FIFO among equals).
    - An empty poll returns `0x800201B2`.
  - *Threads:*
    - Status codes:

      | Condition | Code |
      | --- | --- |
      | Dormant target | `0x800201A2` |
      | Double suspend | `0x800201A3` |
      | Resume of a thread that is not suspended | `0x800201A5` |
      | Exit status of a live thread | `0x800201A4` |
      | Exit status of a terminated thread | `0x800201AC` |

    - Wakeups accumulate in `wakeupCount` while the target is not sleeping.
    - ReferThreadStatus waitType values:

      | Wait | waitType |
      | --- | --- |
      | Sleep | 1 |
      | Delay | 2 |
      | Semaphore | 3 |
      | Event flag | 4 |
      | Mailbox | 5 |
      | FPL | 7 |
      | Message pipe | 8 |
      | LwMutex | 13 |

  - *Callbacks, VTimer, alarms and delays:*
    - Two notifies coalesce into one handler call with count 2.
    - StartVTimer returns 1 if the timer is already running.
    - StopVTimer returns 1 if the timer was running, otherwise 0.
    - An alarm handler's non-zero return reschedules it.
    - `DelayThread(n)` takes about n + 30-40 µs, with a floor near 236 µs for
      1-100 µs requests.
  - Heavyweight mutexes are covered by the plain-mutex cases, not these runs.

One console is one data point; see §11. Nothing here closes issue #70
(residual VBLANK delivery/coalescing) or generalizes to unmeasured cells.

> **Tracker numbering.** Bare `#N` references in the loops below are
> **pre-republication tracker numbers**, not current public tracker mappings:
> the sanitized public repository restarted GitHub's single issue/PR sequence,
> so a bare number here may resolve to an unrelated live public object. The
> measured index above names live issues in words (`issue #23`); read every
> other bare number as a historical identifier.

- **PSP-3000 campaign on public commit `f6ccfb33` (2026-10-10)**: the campaign queue
  described under "Pending PSP-3000 measurement campaign" ran on the qualified PSP-3000 /
  6.61 / ARK-5.1.0 / PSPLink 3.2.1 route, one PRX per boot with a soft reset between cases:
  30 launched, 30 exited, teardown check PASS on all 30, 22 envelopes acceptance-eligible. A
  `MEASURED` row below cites exactly the cells named in its row; the eight captures that were
  not acceptance-eligible (the probe's own assertions or SKIP records differed from the
  console) are `CAPTURED` only and establish nothing. Raw envelopes, registry values and
  console identifiers stay in the private campaign directory. Rows measured earlier keep their
  own citations. The seven HLE measurement families (`probe_hle_measure.c`) ran the same day as
  single-case runs beside the campaign: every stream was complete, but no case was
  acceptance-eligible because the runner's post-unload shell qualification and host0 round trip
  failed after each unload, so their rows are `CAPTURED` only and cite nothing.

  | Evidence id | Cells cited | Not cited | Outcome (campaign case) |
  | --- | --- | --- | --- |
  | `PSP-TRANSPORT-001` | `host0-write-readback` | (none) | MEASURED (`transport-write`) |
  | `PSP-ALARM-001` | `alarm-null-handler`, `alarm-zero-clock`, `alarm-table-exhaustion`, `alarm-cancel-fired-once`, `alarm-cancel-cancelled`, `alarm-cancel-unknown`, `alarm-rearm-base`, `alarm-blocking-in-handler`, `kernel-alarm-done` | (none) | MEASURED (`kernel-alarm`) |
  | `PSP-THREAD-003` | `thread-suspend-idle`, `thread-suspend-self`, `thread-resume-idle`, `thread-rotate-range`, `thread-ready-order-after-rotate`, `thread-suspend-wait-timeout`, `thread-scheduler-done` | (none) | MEASURED (`thread-scheduler`) |
  | `PSP-WAIT-001` | `sema-signal-before-deadline-late-dispatch`, `event-signal-before-deadline-late-dispatch`, `sema-cancel-before-deadline-late-dispatch`, `event-cancel-before-deadline-late-dispatch`, `wait-outcomes-done` | (none) | MEASURED (`wait-outcomes`) |
  | `PSP-GE-CONTROL-001` | (none) | `ge-break-no-active-list`, `ge-continue-no-paused-list`, `ge-break-invalid-mode`, `ge-list-sync-paused`, `ge-draw-sync-paused`, `ge-list-sync-cancelled`, `ge-draw-sync-cancelled`, `ge-break-continue-done` | CAPTURED only (not acceptance-eligible: `ge-break-continue`) |
  | `PSP-KERNEL-STATUS-001` | `sema-size-zero`, `sema-size-8`, `sema-size-40`, `sema-size-full`, `event-size-zero`, `event-size-8`, `event-size-40`, `event-size-full`, `mbx-size-zero`, `mbx-size-8`, `mbx-size-40`, `mbx-size-full`, `refer-status-size-done` | (none) | MEASURED (`refer-status-size`) |
  | `PSP-REGISTRY-001` | `registry-open`, `registry-errors`, `registry-category-*`, `registry-key-*`, `registry-done` | (none) | MEASURED (`registry-readonly`) |
  | `PSP-KERNEL-MISC-001` | `sysclock-wide`, `ctrl-sampling-mode`, `thread-profiler`, `global-profiler`, `vtimer-basic`, `display-basic`, `impose-basic`, `kernel-misc-done` | (none) | MEASURED (`kernel-misc`) |
  | `PSP-SMOKE-001` | apis `module_start`, `sceKernelExitGame` | (none) | MEASURED (`smoke`) |
  | `PSP-THREAD-EXIT-001` | `ED-R77`, `ED-R00`, `ED-RNEG`, `ED-RERR`, `ED-X77`, `ED-X00`, `ED-XNEG`, `ED-XERR`, `ED-D77`, `ED-D00`, `ED-DNEG`, `ED-DERR` | (none) | MEASURED (`thread-exit-delete`) |
  | `PSP-TEARDOWN-001` | (none) | `exitdelete-main` | CAPTURED only (not acceptance-eligible: `teardown-test`) |
  | `PSP-IO-001` | cells `io-open-create`, `io-write`, `io-read-verify`, `io-lseek`, `io-append`, `io-errors`, `io-done`; APIs `sceIoOpen`, `sceIoWrite`, `sceIoRead`, `sceIoLseek`, `sceIoClose`, `sceIoRemove` | (none) | MEASURED (`io-matrix`; 7 records PASS). It does not measure `sceIoIoctl`, `sceIoRename`, async I/O, or devctl semantics. |
  | `PSP-DISPLAY-001` | row unchanged: cited from `docs/ARCHITECTURE.md#clocks` | `display-mask-duty` (still uncited) | re-run by campaign case `display-mask-duty`: records `display-mask-duty-33000us`, `display-mask-duty-66000us` PASS |
  | `PSP-DISPLAY-002` | `late-waitvblankstart-{2,6,10,14,20}eighths`, `late-waitvblank-{2,6,10,14,20}eighths`, `invblank-waitvblankstart`, `invblank-waitvblank`, `calibration` | (none) | MEASURED (`display-wait-late`) |
  | `PSP-DISPLAY-003` | `calibration`, `priority-control`, `priority-experiment` | (none) | MEASURED (`display-wait-priority`) |
  | `PSP-DISPLAY-004` | `vblank-window` | (none) | MEASURED (`display-vblank-window`) |
  | `PSP-FPU-001` | `fpu-boot-fcr31`, `fpu-cvt-rm0`, `fpu-cvt-rm1`, `fpu-cvt-rm2`, `fpu-cvt-rm3`, `fpu-ccast-trunc`, `fpu-cvt-s-w`, `fpu-flag-overflow`, `fpu-flag-div0`, `fpu-flag-invalid`, `fpu-flag-underflow`, `fpu-flag-inexact`, `fpu-ftz-contrast`, `fpu-signed-zero`, `fpu-nan-payload`, `fpu-done` | (none) | MEASURED (`fpu-vector`) |
  | `PSP-CACHE-001` | `cache-alias-init`, `cache-writeback-contrast`, `cache-inval-contrast`, `cache-wball`, `cache-done` | (none) | MEASURED (`cache-alias`) |
  | `PSP-AUDIO-001` | `audio-ch-reserve`, `audio-ch-query-before`, `audio-ch-output-blocking-0`, `audio-ch-output-blocking-1`, `audio-ch-query-after`, `audio-ch-release`, `audio-ch-query-released`, `audio-out2-reserve`, `audio-out2-query-before`, `audio-out2-output-blocking`, `audio-out2-query-after`, `audio-out2-release`, `audio-src-reserve`, `audio-done` | (none) | MEASURED (`audio-query`) |
  | `PSP-GE-001` | `ge-nan-vfpu-qnan`, `ge-nan-screen2d-qnan`, `ge-nan-clip3d-qnan`, `ge-nan-litnormal-qnan`, `ge-nan-vfpu-pinf`, `ge-nan-screen2d-pinf`, `ge-nan-clip3d-pinf`, `ge-nan-litnormal-pinf`, `ge-nan-vfpu-ninf`, `ge-nan-screen2d-ninf`, `ge-nan-clip3d-ninf`, `ge-nan-litnormal-ninf`, `ge-nan-vfpu-nzero`, `ge-nan-screen2d-nzero`, `ge-nan-clip3d-nzero`, `ge-nan-litnormal-nzero`, `ge-nan-vfpu-denorm`, `ge-nan-screen2d-denorm`, `ge-nan-clip3d-denorm`, `ge-nan-litnormal-denorm`, `ge-nan-done` | (none) | MEASURED (`ge-nan`) |
  | `PSP-DMAC-001` | row unchanged: apis `sceDmacMemcpy`, `sceDmacTryMemcpy` cited | the 43 concurrency, invalid-tail and size-matrix cells (unchanged) | campaign case `dma-cells`: 93 records PASS (`align-*` and `overlap-*` cells, recorded privately); the five `dma-invalid-tail-*` campaign cases emitted SKIP and are CAPTURED only |
  | `PSP-MUTEX-001` | `mutex-refer-unlocked`, `mutex-timeout-quanta`, `mutex-priority-inheritance` | `mutex-interrupt-context` | MEASURED (`mutex-refer-unlocked`, `mutex-timeout-quanta`, `mutex-priority-inheritance`) (not acceptance-eligible: `mutex-interrupt-context`) |
  | `PSP-HLE-KERNEL-STATUS-001` | (none) | `sys-status-size-0x1c`, `sys-status-size-0x20`, `sys-status-size-0x08`, `sys-status-size-0x00`, `fpl-create`, `fpl-refer-full-all-free`, `fpl-try-alloc-a`, `fpl-try-alloc-b`, `fpl-try-alloc-exhausted`, `fpl-refer-full-two-held`, `fpl-refer-size-0x08-two-held`, `fpl-refer-size-0x00-two-held`, `fpl-free-a`, `fpl-refer-full-one-free`, `fpl-free-b`, `fpl-delete`, `fpl-refer-full-after-delete` | CAPTURED only (single-case run `hle-kernel-status`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |
  | `PSP-HLE-VTIMER-001` | (none) | `vtimer-create`, `vtimer-refer-created`, `vtimer-stop-not-started`, `vtimer-start`, `vtimer-time-running-early`, `vtimer-refer-running-early`, `vtimer-delay-20ms`, `vtimer-time-running-20ms`, `vtimer-stop`, `vtimer-time-stopped`, `vtimer-refer-stopped`, `vtimer-delay-20ms-stopped`, `vtimer-time-stopped-later`, `vtimer-start-restart`, `vtimer-refer-size-0x08`, `vtimer-delete-running`, `vtimer-refer-after-delete`, `vtimer-delete-again` | CAPTURED only (single-case run `hle-vtimer`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |
  | `PSP-HLE-POWER-001` | (none) | `pll-clock-int`, `pll-clock-float`, `cpu-clock-int`, `cpu-clock-float`, `cpu-clock-alias`, `bus-clock-int`, `bus-clock-float`, `bus-clock-alias`, `cpu-clock-int-repeat` | CAPTURED only (single-case run `hle-power-clock`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |
  | `PSP-HLE-HPRM-001` | (none) | `hprm-remote-first`, `hprm-headphone-first`, `hprm-microphone-first`, `hprm-remote-second`, `hprm-headphone-second`, `hprm-microphone-second` | CAPTURED only (single-case run `hle-hprm`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |
  | `PSP-HLE-CTRL-LATCH-001` | (none) | `latch-read-initial`, `latch-peek-initial`, `latch-poll-window`, `latch-read-after-poll`, `latch-peek-after-poll`, `latch-read-clears-peek-keeps` | CAPTURED only (single-case run `hle-ctrl-latch`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |
  | `PSP-HLE-SYSPARAM-001` | (none) | `int-id-2`, `int-id-3`, `int-id-4`, `int-id-5`, `int-id-6`, `int-id-7`, `int-id-8`, `int-id-9`, `int-unknown-0`, `int-unknown-10`, `int-unknown-64`, `string-id-1-len-0x80`, `string-id-1-len-0x04` | CAPTURED only (single-case run `hle-sysparam`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |
  | `PSP-HLE-GE-EDRAM-001` | (none) | `edram-size`, `edram-addr`, `edram-width-query-initial`, `edram-width-set-512`, `edram-width-set-1024`, `edram-width-set-2048`, `edram-width-set-4096`, `edram-width-restore`, `edram-width-query-final` | CAPTURED only (single-case run `hle-ge-edram`, 2026-10-10; not acceptance-eligible: post-unload shell qualification and host0 round trip failed) |

- **PSP-3000 CPU-semantics runs on commit `e45e667b` (2026-10-15)**: three campaign runs on
  the qualified PSP-3000 / 6.61 / PSPLink 3.2.1 route, each the host0 `transport-write`
  preflight followed by one case (`fpu-cc` at 00:49Z, `vfpu-compare` at 00:59Z, `llsc-link`
  at 01:17Z), all built from `e45e667b`, the commit that adds the `fpu-cc` probe (it is in
  this branch's history). Every envelope is acceptance-eligible: evidence class
  `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, teardown check
  `PASS`, every record `PASS`. Device identity is `PARTIAL` (an operator-recorded model label,
  no serial or MAC) and the PRX digest is the host-side `PLACEHOLDER` binding described under
  "Device build identity" in the [fixture runbook](../tests/fixtures/psp_oracle/README.md). Raw
  envelopes stay in the private campaign directory. The records hold only probe-defined words,
  so those words are published here. Each row cites exactly the cells it names.

  | Evidence id | Cells cited | Not cited | Outcome (campaign case) |
  | --- | --- | --- | --- |
  | `PSP-TRANSPORT-001` | `host0-write-readback` | (none) | re-run three times as the preflight; same words as the 2026-10-10 citation (`transport-write`) |
  | `PSP-FPU-CC-001` | `fpu-cc-fcr31-bits`, `fpu-cc0-ceq`, `fpu-cc0-branch`, `fpu-cc1-ceq`, `fpu-cc1-branch`, `fpu-cc2-ceq`, `fpu-cc2-branch`, `fpu-cc3-ceq`, `fpu-cc3-branch`, `fpu-cc4-ceq`, `fpu-cc4-branch`, `fpu-cc5-ceq`, `fpu-cc5-branch`, `fpu-cc6-ceq`, `fpu-cc6-branch`, `fpu-cc7-ceq`, `fpu-cc7-branch`, `fpu-cc-done` | (none) | MEASURED (`fpu-cc`) |
  | `PSP-VFPU-CMP-001` | `vscmp-lt`, `vscmp-eq`, `vscmp-gt`, `vscmp-zero-pos-neg`, `vscmp-zero-neg-pos`, `vscmp-nan-left-quiet`, `vscmp-nan-right-quiet`, `vscmp-nan-left-signal`, `vscmp-nan-right-signal`, `vscmp-nan-left-negative`, `vscmp-inf-pos-neg`, `vscmp-inf-neg-pos`, `vscmp-inf-pos-pos`, `vscmp-inf-neg-neg`, `vscmp-inf-pos-finite`, `vsge-lt`, `vsge-eq`, `vsge-gt`, `vsge-zero-pos-neg`, `vsge-zero-neg-pos`, `vsge-nan-left-quiet`, `vsge-nan-right-quiet`, `vsge-nan-left-signal`, `vsge-nan-right-signal`, `vsge-nan-left-negative`, `vsge-inf-pos-neg`, `vsge-inf-neg-pos`, `vsge-inf-pos-pos`, `vsge-inf-neg-neg`, `vsge-inf-pos-finite`, `vslt-lt`, `vslt-eq`, `vslt-gt`, `vslt-zero-pos-neg`, `vslt-zero-neg-pos`, `vslt-nan-left-quiet`, `vslt-nan-right-quiet`, `vslt-nan-left-signal`, `vslt-nan-right-signal`, `vslt-nan-left-negative`, `vslt-inf-pos-neg`, `vslt-inf-neg-pos`, `vslt-inf-pos-pos`, `vslt-inf-neg-neg`, `vslt-inf-pos-finite`, `vfpu-compare-done` | (none) | MEASURED (`vfpu-compare`) |
  | `PSP-LLSC-001` | `llsc-control`, `llsc-second-sc`, `llsc-other-address`, `llsc-link-done` | (none) | MEASURED (`llsc-link`) |

  What the cells establish, for these exact words only:
  - *COP1 condition codes (`PSP-FPU-CC-001`).* The FPU implements FCC0 only. A `ctc1` of
    `0xFE800000` (FCC0 to FCC7 under MIPS IV) reads back `0x00800000`, so FCR31 bits 25..31
    are not stored. For each condition code 0..7, `c.eq.s` on equal operands from FCR31 = 0
    leaves `0x00800000`, and on unequal operands from `0xFE800000` leaves `0x00000000`. `bc1t`
    with each code is taken under FCC0 and not taken with no flag, `bc1f` the reverse, and
    for codes 1..7 `bc1t` is not taken after a `ctc1` of that code's own MIPS IV bit, because
    the bit was dropped. The probe wrote no other FCR31 bit, so nothing is claimed about bit
    24 (FS) or the cause, enable and flag fields. The project already translated codes 1..7
    as FCC0 in `tools/codegen.py` and `src/ref/interp.cpp`; refusing a nonzero code, as
    discussed for PR #934, would have rejected encodings the console executes. `ctc1` stored
    the whole guest word, so `cfc1` returned bits 25..31; it now drops them
    (`SR_FCR31_CTC1_UNWRITABLE` in `src/rt/fp_convert.h`). That word also drops bits 18..22, which
    pspautotests e37443a6 `tests/cpu/fpu/fcr.expected` (recorded on a PSP) reads back as 0; this
    probe did not write them.
  - *VFPU set-compares (`PSP-VFPU-CMP-001`, issue #326).* Raw result words for
    `vscmp.s`/`vsge.s`/`vslt.s S002, S000, S001`:

    | Pair (S000, S001) | `vscmp.s` | `vsge.s` | `vslt.s` |
    | --- | --- | --- | --- |
    | `lt` (`0x3FC00000`, `0x40200000`) | `0xBF800000` | `0x00000000` | `0x3F800000` |
    | `eq` (`0x3FC00000`, `0x3FC00000`) | `0x00000000` | `0x3F800000` | `0x00000000` |
    | `gt` (`0x40200000`, `0x3FC00000`) | `0x3F800000` | `0x3F800000` | `0x00000000` |
    | `zero-pos-neg` (`0x00000000`, `0x80000000`) | `0x00000000` | `0x3F800000` | `0x00000000` |
    | `zero-neg-pos` (`0x80000000`, `0x00000000`) | `0x00000000` | `0x3F800000` | `0x00000000` |
    | `nan-left-quiet` (`0x7FC00000`, `0x3FC00000`) | `0x3F800000` | `0x00000000` | `0x00000000` |
    | `nan-right-quiet` (`0x3FC00000`, `0x7FC00000`) | `0xBF800000` | `0x00000000` | `0x00000000` |
    | `nan-left-signal` (`0x7F800001`, `0x3FC00000`) | `0x3F800000` | `0x00000000` | `0x00000000` |
    | `nan-right-signal` (`0x3FC00000`, `0x7F800001`) | `0xBF800000` | `0x00000000` | `0x00000000` |
    | `nan-left-negative` (`0xFFC00000`, `0x3FC00000`) | `0xBF800000` | `0x00000000` | `0x00000000` |
    | `inf-pos-neg` (`0x7F800000`, `0xFF800000`) | `0x3F800000` | `0x3F800000` | `0x00000000` |
    | `inf-neg-pos` (`0xFF800000`, `0x7F800000`) | `0xBF800000` | `0x00000000` | `0x3F800000` |
    | `inf-pos-pos` (`0x7F800000`, `0x7F800000`) | `0x00000000` | `0x3F800000` | `0x00000000` |
    | `inf-neg-neg` (`0xFF800000`, `0xFF800000`) | `0x00000000` | `0x3F800000` | `0x00000000` |
    | `inf-pos-finite` (`0x7F800000`, `0x3FC00000`) | `0x3F800000` | `0x3F800000` | `0x00000000` |

    Signed zeros compare equal and infinities order normally. `vsge.s` and `vslt.s` treat a
    NaN as unordered and write 0.0. `vscmp.s` does not: it orders a NaN by sign and magnitude,
    so a NaN with a clear sign bit is above 1.5 and one with a set sign bit below, quiet or
    signalling alike. Forty words matched the project's model; the five `vscmp` NaN words were
    0.0 in both the generated code and `sr_vfpu_interp` and are now the measured words.
    A pair of NaNs, a NaN against an infinity and a negative NaN on the right are not
    measured; the runtime extends the same sign-and-magnitude order to them.
  - *LL/SC link windows (`PSP-LLSC-001`).* With `A = 0x11111111` and `B = 0x44444444`
    before each window: `ll A; sc A` loads `0x11111111`, reports 1 and stores; `ll A; sc A; sc
    A` reports 1 for both `sc` and leaves the second value (`0x33333333`) at A, so a
    successful `sc` does not clear the link; `ll A; sc B` reports 1 and stores
    `0x55555555` at B with A unchanged, so `sc` does not compare its address with the `ll`
    address. Interrupts were suspended around each window. All three match the runtime's model
    (`docs/ARCHITECTURE.md`, "LL/SC link state"); nothing was changed.

- **PSP-3000 single-case runs on public commit `e45e667b` (2026-10-15)**: firmware 6.6.1, PSPLink 3.2.1, operator-declared model PSP-3000. Each case launched one PRX on a fresh boot after the `transport-write` preflight, and the preflight passed on every launch (PSP-TRANSPORT-001 is not re-cited). A row cites only the cells named in it, and cells not named here are not measured by this entry. This entry supersedes the 2026-10-10 single-case HLE captures for the cells it names. Raw envelopes, host0 logs, user-configuration values and console identifiers stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-15) |
  | --- | --- | --- | --- |
  | `PSP-SYSTEM-001` | `model-profile`: raw `kuKernelGetModel` ordinal 3, `sceKernelDevkitVersion` word 0x06060110, CPU clock 222 MHz (APIs `kuKernelGetModel`, `sceKernelDevkitVersion`, `scePowerGetCpuClockFrequencyInt`) | The physical model label: operator-declared, and the ordinal's PSP-3000 reading under the PSPSDK ordinal rule is recorded as agreement, not as a device reading (#356) | MEASURED: 1 record, PASS |
  | `PSP-KERNEL-001` | `mbx-delete-wait`: `DeleteMbx` with one waiter returned 0. The waiter's `ReceiveMbx` returned 0x800201B5 (WAIT_DELETE) with its message pointer unchanged, rewrote its timeout word to the remaining 499950 us of 500000 us, and then reached the dormant state. `ReferMbxStatus` on the deleted UID returned 0x8002019B. `mbx-timeout-control`: `ReceiveMbx` with a 50000 us timeout returned 0x800201A8 with remaining time 0 (APIs `sceKernelCreateMbx`, `sceKernelDeleteMbx`, `sceKernelReceiveMbx`, `sceKernelReferMbxStatus`) | `callback-notify-check`, `wait-cancel`, `thread-lifecycle` (not cited by this entry); the thread-delete follow-up stream | MEASURED: 3 records, PASS. PASS gates the probe's own integrity checks only |
  | `PSP-HLE-SYSPARAM-001` | `int-id-2`, `int-id-3`, `int-id-4`, `int-id-5`, `int-id-6`, `int-id-7`, `int-id-8`, `int-id-9`, `int-unknown-0`, `int-unknown-10`, `int-unknown-64`, `string-id-1-len-0x80`, `string-id-1-len-0x04`, `hle-sysparam-done` (APIs `sceUtilityGetSystemParamInt`, `sceUtilityGetSystemParamString`). Ids 2 to 10 return 0 and write a value. Ids 0 and 64 return 0x80110103 and leave the output untouched. `string-id-1-len-0x80` returns 0 with a NUL-terminated string inside the span. `string-id-1-len-0x04` returns 0x80110102 and writes nothing | The integer values and the string length and extent fields (user configuration; the nickname bytes stay in a private host0 file) | MEASURED: 14 records, PASS |
  | `PSP-HLE-CTRL-LATCH-001` | `latch-read-initial`, `latch-peek-initial`, `latch-poll-window`, `latch-read-after-poll`, `latch-peek-after-poll`, `latch-read-clears-peek-keeps`, `hle-ctrl-latch-done` (APIs `sceCtrlReadLatch`, `sceCtrlPeekLatch`). With no input, make, break and press read 0 and release reads 0xFFFFFFFF, and all 200 bounded polls read a non-zero latch | Read-versus-peek clearing semantics: the release field stays saturated, so the semantics record cannot tell clearing from keeping | MEASURED: 7 records, PASS |
  | `PSP-HLE-KERNEL-STATUS-001` | `sys-status-size-0x1c`, `sys-status-size-0x20`, `sys-status-size-0x08`, `sys-status-size-0x00`, `fpl-create`, `fpl-refer-full-all-free`, `fpl-try-alloc-a`, `fpl-try-alloc-b`, `fpl-try-alloc-exhausted`, `fpl-refer-full-two-held`, `fpl-refer-size-0x08-two-held`, `fpl-refer-size-0x00-two-held`, `fpl-free-a`, `fpl-refer-full-one-free`, `fpl-free-b`, `fpl-delete`, `fpl-refer-full-after-delete`, `hle-kernel-status-done` (APIs `sceKernelReferSystemStatus`, `sceKernelCreateFpl`, `sceKernelTryAllocateFpl`, `sceKernelFreeFpl`, `sceKernelDeleteFpl`, `sceKernelReferFplStatus`). `ReferSystemStatus` returns 0 and writes min(size, 0x1c) bytes. For each non-zero size (0x08, 0x1c and 0x20) the size word reads back 0x1c, and size 0 writes nothing. An FPL refer writes exactly the requested bytes of its 0x38-byte block (block size 0x40, two blocks, free count 2, then 0 with both held and 1 after one free). An exhausted allocate returns 0x80020190, and a refer after delete returns 0x8002019D and writes nothing | Time-dependent status words and tick counters | MEASURED: 18 records, PASS |
  | `PSP-HLE-POWER-001` | `pll-clock-int`, `pll-clock-float`, `cpu-clock-int`, `cpu-clock-float`, `cpu-clock-alias`, `bus-clock-int`, `bus-clock-float`, `bus-clock-alias`, `cpu-clock-int-repeat`, `hle-power-clock-done` (APIs `scePowerGetPllClockFrequencyInt`, `scePowerGetPllClockFrequencyFloat`, `scePowerGetCpuClockFrequency`, `scePowerGetCpuClockFrequencyInt`, `scePowerGetCpuClockFrequencyFloat`, `scePowerGetBusClockFrequency`, `scePowerGetBusClockFrequencyInt`, `scePowerGetBusClockFrequencyFloat`). PLL 222 MHz, CPU 222 MHz, bus 111 MHz. The Float getters return the float bit patterns 0x435E0000 (222.0) and 0x42DE0000 (111.0) | No `Set` call is made | MEASURED: 10 records, PASS |
  | `PSP-HLE-HPRM-001` | `hprm-remote-first`, `hprm-headphone-first`, `hprm-microphone-first`, `hprm-remote-second`, `hprm-headphone-second`, `hprm-microphone-second`, `hle-hprm-done` (APIs `sceHprmIsRemoteExist`, `sceHprmIsHeadphoneExist`, `sceHprmIsMicrophoneExist`). Remote 0, headphone 0, microphone 1, each read twice | The accessory state at run time, which the probe does not record | MEASURED: 7 records, PASS |
  | `PSP-HLE-GE-EDRAM-001` | `edram-size`, `edram-addr`, `edram-width-query-initial`, `edram-width-set-512`, `edram-width-set-1024`, `edram-width-set-2048`, `edram-width-set-4096`, `edram-width-restore`, `edram-width-query-final`, `hle-ge-edram-done` (APIs `sceGeEdramGetSize`, `sceGeEdramGetAddr`, `sceGeEdramSetAddrTranslation`). Size 0x00200000, address 0x04000000, boot width 1024. Each Set returns the width it replaced (0 after the initial query), and the next query returns the width just set. The restore to 1024 is verified | Nothing unrestored: the width is put back and verified before exit | MEASURED: 10 records, PASS |
  | `PSP-HLE-VTIMER-001` | `vtimer-create`, `vtimer-refer-created`, `vtimer-stop-not-started`, `vtimer-start`, `vtimer-time-running-early`, `vtimer-refer-running-early`, `vtimer-delay-20ms`, `vtimer-time-running-20ms`, `vtimer-stop`, `vtimer-time-stopped`, `vtimer-refer-stopped`, `vtimer-delay-20ms-stopped`, `vtimer-time-stopped-later`, `vtimer-start-restart`, `vtimer-refer-size-0x08`, `vtimer-delete-running`, `vtimer-refer-after-delete`, `vtimer-delete-again`, `hle-vtimer-done` (APIs `sceKernelCreateVTimer`, `sceKernelReferVTimerStatus`, `sceKernelStartVTimer`, `sceKernelStopVTimer`, `sceKernelGetVTimerTime`, `sceKernelDeleteVTimer`). Create returns a valid UID. StopVTimer returns 1 while running and 0 when not started. Start returns 0, also when it restarts a stopped timer. Deleting a running VTimer returns 0. Refer and delete on the deleted UID return 0x800201BE, and that refer writes nothing. Refer returns 0 and fills the 0x48-byte `SceKernelVTimerInfo`: size word 0x48, the create-time name, `active` (offset 0x24) 1 while running and 0 when created or stopped, and `base` (0x28) non-zero while running and 0 when created or stopped. `current` (0x30) is 0 when created, non-zero while running, and holds the accumulated time while stopped: the stopped refer and both stopped `GetVTimerTime` reads, before and after a 20 ms delay, return the same value. `schedule`, `handler` and `common` read 0. A refer with size word 0x08 writes 8 bytes, the size word 0x48 and the first name word, and leaves the rest untouched | Absolute time values and the time unit (the running deltas include the probe's own logging time) | MEASURED: 19 records, PASS |

- **Captured only, not acceptance-eligible (2026-10-15, `e45e667b`)**: these establish nothing about PSP behaviour.
  - `PSP-GE-CONTROL-001`, case `ge-break-continue`: 9 records PASS and 2 SKIP (`ge-list-sync-cancelled` and `ge-draw-sync-cancelled`). The SKIP records are the probe's own gate: `sceGeListDeQueue` on the stalled list returned 0x80000021 (BUSY), so the envelope is not eligible.
  - `PSP-MUTEX-001`, case `mutex-interrupt-context`: the header record PASS and 20 of 20 trial records FAIL. In every trial `sceKernelIsCpuIntrEnable` returned 1 where the probe expected 0. All six mutex calls returned 0x80020064 (ILLEGAL_CONTEXT).

- **PSP-3000 re-run of the revised `ge-break-continue` probe (2026-10-15, `c642039a`)**: firmware 6.6.1, PSPLink 3.2.1, operator-declared model PSP-3000. The case launched one PRX on a fresh boot after the `transport-write` preflight, which passed. The case envelope is acceptance-eligible with 0 blockers, so this entry supersedes the captured-only `ge-break-continue` runs above for the cells it names. The row cites only the cells named in it. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-15) |
  | --- | --- | --- | --- |
  | `PSP-GE-CONTROL-001` | APIs `sceGeBreak`, `sceGeContinue`, `sceGeListSync`, `sceGeDrawSync`, `sceGeListDeQueue`. `ge-break-no-active-list`: `sceGeBreak(0)` with nothing queued returns 0x80000020 and leaves the parameter buffer untouched. `ge-continue-no-paused-list`: `sceGeContinue` returns 0. `ge-break-invalid-mode`: `sceGeBreak(-1)` returns 0x80000107 and leaves the parameter buffer untouched. `ge-list-sync-paused` and `ge-draw-sync-paused`: a list enqueued with no stall address and broken at once by `sceGeBreak(0)` returns its queue id, then `sceGeListSync(qid, 1)` reads 4 and `sceGeDrawSync(1)` reads 2. `ge-continue-drain`: `sceGeContinue` returns 0 and the list drains. `ge-break-reset-no-dequeue`: `sceGeBreak(1)` with one list stalled at its start address returns 0. `ge-list-sync-cancelled`: `sceGeListSync(qid, 1)` on that list then returns 0x80000100. `ge-draw-sync-cancelled`: `sceGeDrawSync(1)` then reads 0. `ge-list-dequeue-stalled`: `sceGeListDeQueue` on a list stalled at its start returns 0x80000021 (BUSY), and `sceGeListSync(qid, 1)` and `sceGeDrawSync(1)` then read 3 | `ge-quiesce-after-continue`, `ge-quiesce-after-cancel`, `ge-quiesce-after-dequeue` and `ge-break-continue-done` (probe machinery). Not measured: breaking a stalled list, a reset with a paused list, break modes above 1, syncType 0, a dequeue in any other list state, an unknown queue id, and command-boundary timing | MEASURED: 13 records and the done record, PASS |

- **Recorded, not granted (2026-10-15, `e45e667b`)**: `display-mask-duty` (`PSP-DISPLAY-001`). Both records PASS, which is machinery only. Calibrated period 16,683,050 ns. For the 33000 us masks, VCOUNT advanced 65 over 58 masked windows against about 121 periods of wall time. For the 66000 us masks, VCOUNT advanced 34 over 30 windows against about 122 periods. The unmasked gaps account for the remainder, which fits one credit per masked window rather than catch-up. This cell is not granted through `PSP-DISPLAY-001`, because that row cites `docs/ARCHITECTURE.md#clocks`.

- **PSP-3000 re-run of the corrected `mutex-interrupt-context` probe (2026-10-15, `ec5dd563`)**: firmware 6.6.1, PSPLink 3.2.1, operator-declared model PSP-3000. The case launched one PRX on a fresh boot after the `transport-write` preflight, which passed. The case envelope is acceptance-eligible with 0 blockers, so this entry supersedes the captured-only `mutex-interrupt-context` runs above for the cells it names. The corrected pass rule records only that a trial completed; no returned value is compared. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-15) |
  | --- | --- | --- | --- |
  | `PSP-MUTEX-001` | `mutex-interrupt-context` (APIs `sceKernelLockMutex`, `sceKernelLockMutexCB`, `sceKernelTryLockMutex`, `sceKernelUnlockMutex`). In 20 of 20 trials run from a VBLANK sub-interrupt handler, `LockMutex` with an unknown UID, `LockMutex` with count 0, `LockMutex`, `LockMutexCB` and `TryLockMutex` on an unlocked mutex, and `UnlockMutex` of a mutex the main thread owns each returned 0x80020064 (ILLEGAL_CONTEXT) | The raw `sceKernelIsCpuIntrEnable` return inside the handler (context only); `UnlockMutex` with an unknown UID or a bad count from interrupt context | MEASURED: the header record and 20 trial records, PASS |

- **PSP-3000 single-case runs on public commit `b5d6fc5b` (2026-10-15)**: firmware 6.6.1, operator-declared model PSP-3000. The commit is the `origin/main` of that day and includes the five initial single-launch `hle-*` cases. Each case was one runner invocation with the `transport-write` preflight, which passed on every launch (PSP-TRANSPORT-001 is not re-cited). The first case ran on a fresh power cycle, and each later one after a PSPLink soft reset and re-qualification. A row cites only the cells named in it, and cells not named here are not measured by this entry. Raw envelopes and host0 logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-15) |
  | --- | --- | --- | --- |
  | `PSP-HLE-VTIMER-002` | `vtimer-unit-create`, `vtimer-unit-start`, `vtimer-unit-time-a`, `vtimer-unit-systime-a`, `vtimer-unit-delay`, `vtimer-unit-time-b`, `vtimer-unit-systime-b`, `vtimer-unit-base-running`, `vtimer-unit-refer-running`, `vtimer-unit-stop`, `vtimer-unit-base-stopped`, `vtimer-unit-refer-stopped`, `vtimer-unit-delete`, `hle-vtimer-unit-done` (APIs `sceKernelCreateVTimer`, `sceKernelStartVTimer`, `sceKernelGetVTimerTime`, `sceKernelGetSystemTimeWide`, `sceKernelGetVTimerBase`, `sceKernelReferVTimerStatus`, `sceKernelStopVTimer`, `sceKernelDeleteVTimer`). Create returns a UID, Start returns 0, `sceKernelDelayThread(20000)` returns 0, Stop of the running timer returns 1, and Delete of the stopped timer returns 0. While the timer runs, `GetVTimerBase` and `ReferVTimerStatus` return 0 and give the same 64-bit base, which has the system clock's high word. After Stop both return 0 and the base reads 0. `GetVTimerTime` reads 38,316 and 242,695 either side of the 20 ms delay (delta 204,379), while `sceKernelGetSystemTimeWide` advances 220,608 between its two reads. The probe's host0 record writes offset the two intervals, so the deltas agree only within about 8%. That is consistent with the system clock's microsecond unit, and it is not a precise rate measurement. At both reads, the base plus the VTimer time stays below the next system-clock read, which is consistent with time = system time - base and base = system time at Start | Absolute system-clock values; the system time at Start (no reading was taken there); the VTimer rate beyond the 8% agreement | MEASURED: 13 records and the done record, PASS |
  | `PSP-HLE-VTIMER-003` | `vtimer-err-create-stale`, `vtimer-err-delete-stale`, `vtimer-err-start-deleted`, `vtimer-err-stop-deleted`, `vtimer-err-time-deleted`, `vtimer-err-cleanup-stale`, `vtimer-err-create-live`, `vtimer-err-delete-live`, `vtimer-err-noslot-create`, `vtimer-err-noslot-cleanup`, `hle-vtimer-errors-done` (APIs `sceKernelCreateVTimer`, `sceKernelDeleteVTimer`, `sceKernelStartVTimer`, `sceKernelStopVTimer`, `sceKernelGetVTimerTime`). On a deleted UID, Start, Stop and `GetVTimerTime` with a valid out pointer each return 0x800201BE, and `GetVTimerTime` leaves both 0xA5A5A5A5 sentinel words untouched. A second Delete of that UID returns 0x800201BE. A live timer is created and deleted with 0. Sixty-four creates in a row each return a UID with no refusal (out0 64, out1 0), and the cleanup issues 64 deletes, the first returning 0 | The limit above 64 timers and its refusal code; the UID values | MEASURED: 10 records and the done record, PASS |
  | `PSP-HLE-POWER-002` | `pll-clock-float-v0`, `cpu-clock-float-v0`, `bus-clock-float-v0`, `hle-power-float-v0-done` (APIs `scePowerGetPllClockFrequencyFloat`, `scePowerGetCpuClockFrequencyFloat`, `scePowerGetBusClockFrequencyFloat`), one call each through a raw `jal` wrapper that presets `$f0` to 0xA5A5A5A5. `$f0` holds 0x435E0000 (222.0) after the PLL and CPU getters and 0x42DE0000 (111.0) after the bus getter. `$v0` holds 0x088043A0, 0x088043E0 and 0x08804420: neither 0 nor the clock, and a different user-memory-range word after each call | Whether a getter writes `$v0` or leaves the caller's value, because the wrapper does not preset `$v0`. The runtime does not model `$v0` for these getters | MEASURED: 3 records and the done record, PASS |

- **Captured only, not acceptance-eligible (2026-10-15, `b5d6fc5b`)**: these establish nothing about PSP behaviour.
  - `PSP-HLE-KERNEL-STATUS-002`, case `hle-kernel-pool-bounds`: the stream was complete, with 7 records PASS and 2 SKIP (`fpl-delete-size-0x00` and `fpl-delete-size-0x7fffffff`). Both FPL creates were refused, so the probe had no pool to delete and recorded those delete cells SKIP, and a SKIP record makes the envelope ineligible. The probe has since been revised: such a delete cell is now PASS with out0 0 and issues no delete. The revised form was measured on 2026-11-10 from `979c6a1dd` (see the 2026-11-10 entry below).
  - `PSP-HLE-NULL-OUT-001`, case `hle-null-out-pointers`: incomplete, not measured. `null-vtimer-create` was recorded PASS. The stream then stopped after the step marker `null-sys-status`, which the probe writes just before its first NULL call (`sceKernelReferSystemStatus(NULL)`), 0.9 s after launch. No record for that cell or any later one arrived, no completion arrived within the 240 s case timeout, the module was not proven unloaded, and the console needed a power cycle. The capture itself does not establish whether that call faulted, hung or returned. Maintainer retirement: the kernel pointer check rejects kernel-space addresses but not address 0, so `ReferSystemStatus(NULL)` writes through NULL and faults; the VTimer getters also write through their out pointers. No game can rely on these results. This case is retired and must never be scheduled.

- **PSP-3000 single-case runs of public commits `1a3d3d22` and `eded11ac` (2026-11-02)**: firmware 6.6.1, ARK-5.1.0, PSPLink 3.2.1, operator-declared model PSP-3000, game context (standalone PSPLink after a PSPLink soft reset), boots 106 and 107. `eded11ac` added the shortfall cell, and the three cells both builds share agreed. Each launch followed the `transport-write` preflight, and the `eded11ac` envelope is acceptance-eligible with 0 blockers. The raw envelopes and host0 logs stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-02) |
  | --- | --- | --- | --- |
  | `PSP-HLE-SAVEDATA-GETSIZE-001` | `save-absent-before`, `volatile-lock-before`, `getsize-missing-secure`, `save-absent-after-secure`, `getsize-missing-empty`, `save-absent-after-empty`, `getsize-missing-shortfall`, `save-absent-after-shortfall`, `getsize-missing-null`, `save-absent-after-null`, `hle-savedata-getsize-done` | A save that exists; the Memory Stick's own free figures | MEASURED: 10 records, PASS |

  What the cells establish, for these exact words only:
  - *GETSIZE for a save that does not exist (`PSP-HLE-SAVEDATA-GETSIZE-001`).* Every `sceIoGetstat` of the save directory returned 0x80010002, so no dialog created it, and the volatile-memory TryLock returned 0 with a size word of 0x400000. Each dialog went through status 1, 2, 3, 0. InitStart returned 0 and ShutdownStart returned 0 in every cell, and the bind word stayed at its preset.
    - With a `sizeInfo` listing one 0x2000-byte secure entry, or no entries, the common result is 0x80110327 (RW_NO_DATA). `sectorSize` (0x10000), `freeSectors`, `freeKB` and `freeString` are written and `neededKB` is written as 0. `neededString`, `overwriteKB` and `overwriteString` keep their presets.
    - With one secure entry of 0x1000000000 bytes, larger than the free space, the common result is 0x80110327, the same free fields are written, and `neededKB` and `neededString` are written. `overwriteKB` and `overwriteString` keep their presets. `neededKB` equals the low 32 bits of (0x1000000000 + 3 clusters - free bytes), divided by 1024, so the byte shortfall wraps at 32 bits and a save is charged three clusters beyond the entry's size. This one figure cannot separate how those three clusters divide between the entry's rounding and the save's own files. The text is the rounded-up figure, for example `922 MB`.
    - With a NULL `sizeInfo`, the common result is 0 and no field exists to write, so this form does not distinguish a missing save from a present one.
    - A text field is written through its NUL and no further: the bytes after it keep their presets.
  - *Context.* Launched under the XMB (22 threads, 70 modules), InitStart for savedata returned 0 and the status stayed at INIT past 360 vblanks, an `SceUtilityInit` thread stayed behind, and later InitStarts returned 0x80110001 (two launches, 2026-10-31, withdrawn probe). In game context the same utility ran to completion, so a savedata probe needs game context.

- **PSP-3000 single-case run of `hle-io-trunc` (2026-11-02 UTC)**: at 21:40 UTC on boot 107, game context
  (standalone PSPLink: 19 threads, 52 modules), after the `transport-write` preflight (PSP-TRANSPORT-001 is not
  re-cited). Firmware recorded as 6.6.1 (system software 6.61; custom firmware ARK-5 5.1.0 at that time,
  operator-declared). Case 105, `tests/fixtures/psp_oracle/probe_hle_measure.c`, built from `08934592f`, a local
  commit that is not in public history (not an ancestor of this tree). The case's own source is identical to
  this tree's: at both commits the SHA-256 of its section of `probe_hle_measure.c` (from
  `#if PSP_ORACLE_CASE == HLE_CASE_IO_TRUNC` to its `#endif`, 295 lines) is
  `528e41f21ffd9f174aa8b1e4dd098db21402f9b1188f4a57a35e76723ef735fd`, of its case-id and campaign-id lines
  `f95b29069036456fb91447665754c0d353efd6616f9360b778cc7fc0ea66be03`, and of its Makefile lines (the CASE, LIBS and
  import-gate blocks, 8 lines) `c70288c741952a62893abf4fc6eab3e8894ac7ebc98f9d8f653646404a9b8fb8`. The shared probe
  harness outside the case sections has changed since, so a PRX built from this tree is not byte-identical to
  the one measured. The envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, a clean committed source binding, a strict golden sequence (9 records
  and the done record, out0 9), all PASS, COMPLETE PASS. The raw envelope and host0 log stay in the private
  campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-02, `08934592f`) |
  | --- | --- | --- | --- |
  | `PSP-HLE-IO-TRUNC-001` | `trunc-open-view`, `trunc-seek-read`, `trunc-seek-write`, `trunc-close-nowrite`, `trunc-recover-after-close`, `two-fd-view`, `two-fd-writer-survives`, `two-fd-trunc-writes-last`, `remove-absent`, `hle-io-trunc-done` (boot 107) | files larger than 16 bytes, other devices than `ms0:`, `PSP_O_APPEND` with `PSP_O_TRUNC`, a truncating open beside a read-only descriptor, the XMB context | MEASURED (`hle-io-trunc`) |

  `hle-io-trunc` (#1892): the probe owns `ms0:/NKTRUNC.BIN` and writes the 16 bytes `ABCDEFGHIJKLMNOP` (flags
  0x0602) before each group. What the cells establish, for this file only, with the agreement of the runtime on
  this tree read from its source (`src/rt/hle_data.c`, #1907: `PSP_O_TRUNC` cuts the host file at open, and a
  write through that descriptor brings the old bytes below it back; `src/rt/hle_io.c`: each write is flushed to
  the host file, and the remove errors):

  | Cell | Measured (2026-11-02, boot 107, `08934592f`) | Runtime (`src/rt/hle_data.c` and `hle_io.c`, this tree) |
  | --- | --- | --- |
  | `trunc-open-view` | An `RDWR\|CREAT\|TRUNC` (0x0603) open returns a descriptor; while it is open `sceIoGetstat` gives size 0, lseek END 0, lseek to 0 returns 0, and a 4-byte read 0 | Agrees |
  | `trunc-seek-read` | lseek to 4 returns 4; a 4-byte read there returns 0 | Agrees |
  | `trunc-seek-write` | lseek to 8 returns 8, a write of `WX` returns 2, lseek END then gives 10; close 0, size 10, content `ABCDEFGHWX` | Agrees |
  | `trunc-close-nowrite` | A 0x0602 open closed with no write: close 0, size 0; a fresh read-only open sees END 0, lseek to 4 returns 4 and a read there 0 | Agrees |
  | `trunc-recover-after-close` | Then a `WRONLY` open (no TRUNC), lseek to 8, a write of `WX` (2), close 0: size 10, content `ABCDEFGHWX` | Disagrees: the kept bytes go with the truncating descriptor's close, so the runtime writes `WX` after 8 zero bytes |
  | `two-fd-view` | With an `RDWR` descriptor B open (END 16), a 0x0602 open is refused with 0x8001000d; B still sees END 16 and reads `ABCD`, the size stays 16 throughout, closing the refused id returns 0x80020323, and B closes with 0 | Disagrees: the runtime opens the truncating descriptor beside B and cuts the file |
  | `two-fd-writer-survives` | A 0x0602 open A, then an `RDWR` open B: B sees END 0, writes `abcdefghijkl` (12); A closes with 0 and the size reads 0; B closes with 0 and the size reads 12, content `abcdefghijkl` | Final size and content agree; the size 0 between A's and B's close does not, since the runtime flushes each write to the host file |
  | `two-fd-trunc-writes-last` | A 0x0602 open A, then B writes `abcdefghijkl` (12) and closes (size 12); A writes `WX` (2) at its offset 0 and closes: size 2, content `WX` | Disagrees: the runtime keeps the longer end, 12 bytes `WXcdefghijkl` |
  | `remove-absent` | `sceIoRemove` returns 0, a second one 0x80010002, and `sceIoGetstat` then 0x80010002 | Agrees |

- **PSP-3000 single-case runs on public commits `22b027f6` and `7fc1641e` (2026-10-15)**: firmware 6.6.1, PSPLink 3.2.1, operator-declared model PSP-3000. `22b027f6` is the pre-merge head of the change that added the `vfpu-transcendental-corpus`, `hle-timer-order` and `hle-audio-src` probes. The first two probes are unchanged in the merged commit `7fc1641e`, which also changed the `hle-audio-src` pass rule: its two final-cleanup cells became PASS records in place of SKIP records. That case was therefore re-run from `7fc1641e`. Each case was one runner invocation with the `transport-write` preflight, which passed on every launch (PSP-TRANSPORT-001 is not re-cited). A row cites only the cells named in it, and cells not named here are not measured by this entry. Raw envelopes and host0 logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-15) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-TRANSCENDENTAL-001` | `vsin-chunk-00`, `vsin-chunk-01`, `vsin-chunk-02`, `vsin-chunk-03`, `vsin-chunk-04`, `vsin-chunk-05`, `vsin-chunk-06`, `vsin-chunk-07`, `vcos-chunk-00`, `vcos-chunk-01`, `vcos-chunk-02`, `vcos-chunk-03`, `vcos-chunk-04`, `vcos-chunk-05`, `vcos-chunk-06`, `vcos-chunk-07`, `vexp2-chunk-00`, `vexp2-chunk-01`, `vexp2-chunk-02`, `vexp2-chunk-03`, `vexp2-chunk-04`, `vexp2-chunk-05`, `vexp2-chunk-06`, `vexp2-chunk-07`, `vlog2-chunk-00`, `vlog2-chunk-01`, `vlog2-chunk-02`, `vlog2-chunk-03`, `vlog2-chunk-04`, `vlog2-chunk-05`, `vlog2-chunk-06`, `vlog2-chunk-07`, `vrsq-chunk-00`, `vrsq-chunk-01`, `vrsq-chunk-02`, `vrsq-chunk-03`, `vrsq-chunk-04`, `vrsq-chunk-05`, `vrsq-chunk-06`, `vrsq-chunk-07`, `vrcp-chunk-00`, `vrcp-chunk-01`, `vrcp-chunk-02`, `vrcp-chunk-03`, `vrcp-chunk-04`, `vrcp-chunk-05`, `vrcp-chunk-06`, `vrcp-chunk-07`, `vsqrt-chunk-00`, `vsqrt-chunk-01`, `vsqrt-chunk-02`, `vsqrt-chunk-03`, `vsqrt-chunk-04`, `vsqrt-chunk-05`, `vsqrt-chunk-06`, `vsqrt-chunk-07`, `vasin-chunk-00`, `vasin-chunk-01`, `vasin-chunk-02`, `vasin-chunk-03`, `vasin-chunk-04`, `vasin-chunk-05`, `vasin-chunk-06`, `vasin-chunk-07`, `vnrcp-chunk-00`, `vnrcp-chunk-01`, `vnrcp-chunk-02`, `vnrcp-chunk-03`, `vnrcp-chunk-04`, `vnrcp-chunk-05`, `vnrcp-chunk-06`, `vnrcp-chunk-07`, `vnsin-chunk-00`, `vnsin-chunk-01`, `vnsin-chunk-02`, `vnsin-chunk-03`, `vnsin-chunk-04`, `vnsin-chunk-05`, `vnsin-chunk-06`, `vnsin-chunk-07`, `vrexp2-chunk-00`, `vrexp2-chunk-01`, `vrexp2-chunk-02`, `vrexp2-chunk-03`, `vrexp2-chunk-04`, `vrexp2-chunk-05`, `vrexp2-chunk-06`, `vrexp2-chunk-07`, `vfpu-transcendental-corpus-done`: the raw single-lane result words of `vsin.s`, `vcos.s`, `vexp2.s`, `vlog2.s`, `vrsq.s`, `vrcp.s`, `vsqrt.s`, `vasin.s`, `vnrcp.s`, `vnsin.s` and `vrexp2.s` over 63 input words each | Anything the words do not show: the probe compares no value, and the PASS status records only that the instruction result was recorded | MEASURED: 88 data records (693 words) and the done record, PASS (`22b027f6`) |
  | `PSP-HLE-TIMER-ORDER-001` | `alarm-same-delay-set`, `alarm-same-delay-a`, `alarm-same-delay-b`, `alarm-long-then-short-set`, `alarm-long-event`, `alarm-short-event`, `timer-order-vtimer-create`, `timer-order-vtimer-handler`, `timer-order-vtimer-alarm-set`, `timer-order-vtimer-event`, `timer-order-vtimer-alarm-event`, `alarm-zero-set`, `alarm-zero-event`, `alarm-same-delay-cleanup`, `alarm-long-short-cleanup`, `timer-order-vtimer-cleanup`, `alarm-zero-cleanup`, `hle-timer-order-done` (APIs `sceKernelSetAlarm`, `sceKernelCancelAlarm`, `sceKernelCreateVTimer`, `sceKernelSetVTimerHandler`, `sceKernelStartVTimer`, `sceKernelStopVTimer`, `sceKernelDeleteVTimer`) | Absolute delays: no cell compares a due time with a clock; a tie-break at an equal due time (the pairs below were set with a host0 step record between the two calls); the UID values | MEASURED: 17 records and the done record, PASS (`22b027f6`) |
  | `PSP-HLE-AUDIO-SRC-001` | `src-release-unreserved`, `src-output-unreserved`, `src-reserve-valid`, `src-reserve-already-held`, `src-output-blocking-0`, `src-release-after-output`, `src-release-again`, `src-reserve-invalid-samples-zero`, `src-reserve-invalid-samples-65`, `src-reserve-invalid-samples-4096`, `src-reserve-invalid-frequency`, `src-reserve-invalid-channels-1`, `src-reserve-invalid-channels-4`, `out2-then-src-reserve`, `src-then-out2-reserve`, `src-final-cleanup`, `out2-final-cleanup`, `hle-audio-src-done` (APIs `sceAudioSRCChReserve`, `sceAudioSRCChRelease`, `sceAudioSRCOutputBlocking`, `sceAudioOutput2Reserve`, `sceAudioOutput2Release`) | The upper sample-count bound; frequencies other than 44100 and 48000; channel counts other than 1, 2 and 4; volume validation; releasing one reservation through the other API; the audible output (silence); an SRC rest-sample query (the public NID corpus has none) | MEASURED: 17 records and the done record, PASS (`7fc1641e`) |

  What the cells establish, for these exact words only:
  - *Alarm and VTimer callback order (`PSP-HLE-TIMER-ORDER-001`).* Each `SetAlarm` returned a UID. The callback sequence numbers and the system-time low words they stored were:
    - alarms set 50000 us ahead, first A then B: A ran first (sequence 1), B second (sequence 2), 17,125 us later;
    - a 100000 us alarm set before a 30000 us alarm: the 30000 us alarm ran first (sequence 3), the 100000 us alarm second (sequence 4), 53,561 us later;
    - a VTimer handler due 60000 us after `StartVTimer` and a 60000 us alarm set after it: the handler ran first (sequence 5), the alarm second (sequence 6), 13,579 us later (`SetVTimerHandler` and `StartVTimer` both returned 0);
    - `SetAlarm(0)`: a UID was returned and the handler had run (sequence 7) by the end of a 100000 us wait.

    A host0 step record sits between each pair of `SetAlarm` calls (and between `StartVTimer` and the alarm), so the nominally equal delays were not equal due times. The 17,125 us and 13,579 us gaps are of the order of that record's cost, and the 53,561 us gap is the 70,000 us difference of the two delays less about 16,400 us. The cells therefore show delivery in due-time order (the 30000 us alarm ran before the earlier-set 100000 us alarm). In the equal-delay pairs the callback that ran first was also the one set first and due first, so they do not show how two alarms with the same due time are ordered. After their handlers returned 0, `CancelAlarm` on each of the six alarm UIDs returned 0x8002019F, `StopVTimer` of the still-running timer returned 1, and `DeleteVTimer` returned 0.

    Runtime comparison (`src/rt/sched.c`, `src/rt/hle.c`): the alarm cells match. Due alarms run in
    deadline order, ties in set order (`scheduler_alarm_due_slot`), so the 30000 us alarm precedes
    the earlier-set 100000 us one and the first-set alarm precedes the second. `SetAlarm(0)` is due at
    the next interrupt-service point, and a one-shot whose handler returned 0 is released, so
    `CancelAlarm` on it returns `SCHED_ERROR_UNKNOWN_ALMID` (0x8002019F).
    `test_alarm_delivery_order_matches_the_timer_order_probe` pins these orders. The VTimer handler
    cells do not match: `sceKernelSetVTimerHandler` is refused by name with 0x80020002, because the
    handler family needs the timer interrupt model (issue #325), where the console returned 0 and ran the
    handler. Nothing in the runtime changed for it.
  - *Audio SRC channel (`PSP-HLE-AUDIO-SRC-001`, issue #339).* With nothing reserved, `sceAudioSRCChRelease()` and `sceAudioSRCOutputBlocking` (one silent 1024-sample stereo block at the maximum volume) each returned 0x80260008. `sceAudioSRCChReserve(1024, 44100, 2)` returned 0, an identical second reserve returned 0x80268002, and `sceAudioSRCOutputBlocking` then returned 0x400, the sample count. `sceAudioSRCChRelease()` returned 0 and a second release returned 0x80260008. Reserve shapes, with nothing reserved:

    | Shape (samples, Hz, channels) | Return |
    | --- | --- |
    | (0, 44100, 2) | 0x80000104 |
    | (65, 44100, 2) | 0 (accepted; released at once, 0) |
    | (4096, 44100, 2) | 0 (accepted; released at once, 0) |
    | (1024, 48000, 2) | 0 (accepted; released at once, 0) |
    | (1024, 44100, 1) | 0x80000104 |
    | (1024, 44100, 4) | 0x80000003 |

    `sceAudioOutput2Reserve(512)` then `sceAudioSRCChReserve(1024, 44100, 2)` returned 0 then 0x80268002, and the Output2 release returned 0. `sceAudioSRCChReserve` then `sceAudioOutput2Reserve(512)` returned 0 then 0x80268002, and the SRC release returned 0. The two final-cleanup cells record that nothing was left reserved (0xFFFFFFFF, no call).

    The runtime had no SRC handlers before this entry. `h_AudioSRCChReserve`, `h_AudioSRCChRelease` and
    `h_AudioSRCOutputBlocking` in `src/rt/hle.c` now return every word above, on the Output2 slot, and
    `test_audio_src_matches_the_measured_contract` in `tests/native/hle_thread_selftest.c` pins them. A reserve
    at 48000 Hz is accepted as measured. The host mixer runs at 44100 Hz, so those blocks pass through
    the band-limited converter in `src/rt/audio_resample.c` and keep their source-rate pacing. The
    values listed as not cited are unmeasured; the handler metadata names the choices made for them.
  - *Transcendental words (`PSP-VFPU-TRANSCENDENTAL-001`, issue #347).* The eleven scalar operations returned 693 result words over the probe's fixed inputs: 20 special encodings (signed zeros, the smallest signed denormals, plus and minus one, two and one half, the smallest signed normals, plus and minus 2^127, the infinities, and quiet and signalling NaN encodings) and 43 evenly spaced domain constants per operation. The raw words stay private. Compared with the runtime (the generated code and `sr_vfpu_interp`), ten operations matched on all 63 inputs: `vsin.s`, `vcos.s`, `vexp2.s`, `vlog2.s`, `vrsq.s`, `vrcp.s`, `vsqrt.s`, `vasin.s`, `vnrcp.s` and `vnsin.s`. `vrexp2.s` matched on none: the runtime computed the negated `exp2(x)` (`0xBF800000` for an input of zero) where the console returned `exp2(-x)` (`0x3F800000` for zero, `0x40000000` for -1.0 and `0x3EFFFFFC` for +1.0). Both paths now compute `exp2(-x)`, and the 63 measured words are pinned in `tests/native/vfpu_interp_selftest.c`. The same opcode group still decodes five more negated forms (optypes 25, 27, 29, 30 and 31) as the negation of the positive operation; no probe covers them, so they are unmeasured.
  - *VFPU9 forms and RCX at thread entry (2026-10-24 PSP-3000 PSPLink session, issue #326).* 159 cells over `vsgn.s`, `vbfy1.p`, `vbfy1.q`, `vbfy2.q` and `vt4444.q`, each under no S prefix, negate-all and a `wzyx` swizzle, plus `mfvc` of controls 8-15 on a fresh thread. The runtime rejected all five forms before this entry and zero-filled RCX0-7. The cells fix these rules: an arithmetic NaN result is the canonical `0x7F800001`; a denormal operand counts as a zero of its own sign; `vsgn` takes +1 or -1 from the raw sign bit of any non-zero word, NaN and Inf included, and +0 for either zero; `vbfy1`/`vbfy2` add the user-prefixed S operand, with a forced negate on lanes (0,1,0,1)/(0,0,1,1), to the raw `vs` swizzled (y,x,w,z)/(z,w,x,y), and a user swizzle lane outside the width writes +0; `vt4444.q` packs the high nibble of each byte into a pair. None of them writes VFPU_CC. RCX0-7 read `0x3F800001`, `0x3F800002`, `0x3F800004`, `0x3F800008` and then `0x3F800000` four times. `sr_vfpu_interp` implements the five forms (the generated code routes them there) and `sr_vfpu_thread_ctrl_init` in `src/rt/recomp.h` seeds RCX at every thread entry; `check_psp_measured_vfpu9` in `tests/native/vfpu_interp_selftest.c` pins the cells quoted here. An off-tree replay of the production interpreter against the private log matched all 159 cells and the RCX row. Unmeasured: the T and D prefixes, constant S lanes, other widths (rejected), the sign of a NaN from a negative NaN, denormal results, and the `vrnd*` draws (the `vrndi.s` step came later; see the random-unit step under `PSP-HLE-ISSUES-001` below).
  - *FCR31 at thread entry.* The probe's `main` reads FCR31 before anything else: `0x00000E00`, the enable bits of invalid operation, division by zero and overflow, with round to nearest and FS clear (`PSP-FPU-001` `fpu-boot-fcr31`). pspautotests records the same word for a new thread (`fcr`, `fpu_branch`, issue #5706). `sr_thread_ctrl_init` in `src/rt/recomp.h` sets it at every thread entry. `test_restart_resets_the_saved_call_state` in `tests/native/sched_selftest.c` pins thread creation and restart, and `tools/test_native_driver_hardening.py` pins the first state of a program and of a LoadExec replacement. A run compared with a reference trace starts with the trace's word instead, 0 when its `# init` line names none. Not modeled: the FPU exception those bits ask for. Not recorded: the word an interrupt handler or a callback starts with.

- **Observed, not acceptance-eligible: `hle-issues-batch` and `hle-intr-cells` from `da97b2c0` (2026-10-24)**:
  PSP-3000, firmware 6.6.1, PSPLink v3.2.1, operator-declared model PSP-3000, Nakagawa Link resident
  watchdog armed around each launch. Each case was one `ldstart` of the PRX built from `da97b2c0` (the
  pre-merge head of the change that added `probe_hle_issues.c`), after a PSPLink soft reset, through a
  private PSPLink driver rather than `run_psplink.py`. There is no runner envelope and no
  `transport-write` preflight, so neither stream is acceptance-eligible and neither is cited. Both host0 logs pass the runner's own completeness contract for their case
  (`strict-golden-sequence`). The same cells ran earlier that night from private pre-PR revisions
  of the same code, with the same results except where noted. Raw logs stay in the private campaign
  directory. A `run_psplink.py` campaign launch of each PRX would promote the cited cells; the
  2026-10-29 launch of `hle-intr-cells` from `77a1a5e3` did so for `PSP-HLE-INTR-001` (see the #325 entry
  above), and the 2026-11-10 launch of `hle-issues-batch` from `979c6a1dd` did so for `PSP-HLE-ISSUES-001`.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-24, `da97b2c0`, not acceptance-eligible) |
  | --- | --- | --- | --- |
  | `PSP-HLE-ISSUES-001` | `model-*`, `vscmp-p0-*`, `vscmp-p1-*`, `rcar-p0-*`, `rcar-p1-*`, `rcbig-p0-*`, `rcbig-p1-*`, `hle-issues-batch-done` | The import stub's syscall word (a per-boot number) | 1858 records and the done record, all PASS; 1855 records are word-identical to the private pre-PR launch, and the other 4 differ only in the `kuKernelGetModel` stub's syscall word |
  | `PSP-HLE-INTR-001` | `vtimer-ret-*`, `alarm-ret-*`, `vbl-register`, `vbl-free`, `vbl-masked-*`, `vbl-hold-25ms`, `vbl-release`, `hle-intr-cells-done` | Absolute system-time words; the slot number (0 in standalone PSPLink, while slot 0 answered `0x80020067` in the XMB) | 43 records and the done record, all PASS; the timer and VBLANK series repeat the earlier launch to within a few microseconds |

  - *Model getters (#356).* `kuKernelGetModel` returned 3; its stub was linked (`jr $ra`, then a
    `syscall`). The `SysMemUserForUser` `sceKernelGetModel` import (NID `0x6373995D`) stayed
    unlinked (stub word `0x0000054C`) and the call returned `0x8002013A`, so 6.6.1 does not export it
    to user mode. Through `kuKernelCall`, the `SysMemForKernel` getter (NIDs `0x07C586A1` and
    `0x6373995D` both resolve to the same address) returned 3, with a `kuKernelCall` return of 0.
    The firmware word was `0x06060110`. Each getter was called twice, with the same values.
  - *Random-unit step (#326).* With Ck = ((RCX(k+4) & 0xffff) << 16) | (RCXk & 0xffff) for
    k = 0..3, and the carry c taken from the nibbles in bits 16-19 of RCX0-7, one `vrndi.s` step
    computes C0' = 69069 C0 + 1, C1' = xorshift32(C1; 13, 17, 5), C2' = C3,
    C3' = (2 C3 + C2 + c) mod 2^32, c' = ((C2 >> 2) + (C3 >> 3) + (c >> 2)) >> 30, and returns
    C0' + C1' + C3'. This reproduces all 1792 `rcar` and `rcbig` rows, and both passes are identical.
    The generated code and `sr_vfpu_interp` apply this step to `vrndi.s` under identity S, T and D
    prefixes (`sr_vfpu_rnd_step` in `src/rt/recomp.h`); `check_vrndi_rule_cells` in
    `tests/native/vfpu_interp_selftest.c` runs both against the rule from the probe's own states. A
    pending prefix, `vrndi.p`/`.t`/`.q`, `vrnds`, `vrndf1` and `vrndf2` have no recorded rule and
    stay fail-closed.
  - *`vscmp` (#326).* Per lane, at every width, the result is -1, 0 or +1 in sign-magnitude
    integer order of the bit patterns. Denormals are flushed to zero, +0 equals -0, and NaNs order
    above infinity by bit pattern. `VFPU_CC` was not written.
  - *VTimer and alarm handler returns (#325).* A non-zero return reschedules relative to the
    *scheduled* time, not the call time. A 20000 us return gave scheduled times of 10000, 30000 and
    so on to 110000 us, with calls 13 to 22 us late and no accumulated drift. Returns below 100 us
    are raised to 100 us: a return of 1 gave scheduled steps of 100 us, though the calls land about
    212 us apart. Mixed returns (5000, 30000, 1000) follow the same rule. Alarms behave the same,
    each call about 55 us after its scheduled time. A return of 0 stops the series, and no further
    call came within 150 ms.
  - *VBLANK (#325).* Free-running entries are 16683 us apart. While `sceKernelCpuSuspendIntr` held
    interrupts for 20 ms, 50 ms (about three frames) and 20 ms again, no entry ran. Exactly one
    entry ran 35 to 106 us after the resume, and the free-running phase was unchanged afterwards:
    pending is a latch, not a counter. In another test, the first handler entry busy-waited for
    25 ms. The frame that fell inside it was delivered once, 132 to 143 us after the handler
    returned, and the next entry came on the original 16.68 ms grid. `DisableSubIntr` and
    `ReleaseSubIntrHandler` returned 0.

- **PSP-3000 single-case run of the `kernel-semantics` probe on commit `0c3cf0da` (2026-10-31)**: firmware 6.6.1
  (ARK-5.1.0), PSPLink 3.2.1 through Nakagawa Link, operator-declared model PSP-3000, boot 84 (standalone PSPLink,
  game context). `0c3cf0da` is the commit the PRX was built from (case 126 at that commit, now 127,
  `tests/fixtures/psp_oracle/probe_kernel_semantics.c`). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 29 records and the done record, all PASS. The probe wrote only inside `ms0:/NKKSEM00`, which
  it created and removed (`io-cleanup`). It never reads the console's MAC address or OpenPSID. The row cites only
  the records named in it. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-31, `0c3cf0da`) |
  | --- | --- | --- | --- |
  | `PSP-KERNEL-SEM-001` | `subintr-register`, `subintr-order`, `subintr-times`, `subintr-release`, `ctrl-empty-read`, `ctrl-short-read-peek`, `ctrl-short-read`, `ctrl-short-read-next`, `ctrl-peek-count`, `ctrl-mode-digital`, `ctrl-mode-analog`, `ctrl-mode-digital-again`, `ctrl-cycle-5555`, `ctrl-cycle-wait`, `vmem-trylock-type-1`, `vmem-trylock-type-2`, `vmem-trylock-type-m1`, `vmem-lock-type-1`, `vmem-alloc-free`, `vmem-alloc-held`, `vmem-unlock`, `io-missing-parent`, `io-mkdir`, `io-excl-new`, `io-excl-existing`, `io-seek64`, `io-seek64-rdwr`, `io-cleanup`, `wlan-state`, `kernel-semantics-done` | A held stick or pressed button, a moved WLAN switch, the first sample's phase after `sceCtrlSetSamplingCycle`, writes past a file's end, and devices other than the Memory Stick | MEASURED (`kernel-semantics`) |

  What the records establish, on this console:
  - *VBLANK sub-interrupts (#1287).* Handlers registered on sub-interrupts 3, 0, 2 and 1 (in that order), all
    enabled, run on every VBLANK as 0, 1, 2, 3, each with its own (no, arg), within about 11 us of each other and
    16.68 ms apart. Register, Enable, Disable and Release each answered 0.
  - *Controller sampling (#1390).* A read of 1 right after a read waits for the next VBLANK sample (about
    16.6 ms) and returns 1. After 100 ms without a read, a read of 2 returns 2 samples, the newest, and the next
    read finds only samples newer than them: a read consumes every unread sample, not only those it returns.
    A peek of 64, 3 and 1 right after a read returns 64, 3 and 1. With the stick at rest, digital mode reports
    0x80,0x80, analog mode the stick's own position (0x75,0x7c and 0x83,0x7f), and digital mode again 0x80,0x80:
    digital mode centres the stick. At cycle 5555 a read 50 ms after a drain returns 9 samples 5542 to 5574 us
    apart, and a blocking read after a drain waits less than one cycle (2755, 5562, 5551 us).
  - *Volatile memory (#1383).* With the lock free, TryLock types 1, 2 and -1 and Lock type 1 answer 0x80000107
    and write neither output. A 4 KiB Low block of partition 5 starts at 0x08400000 with the lock free and while
    this thread holds it; a partition-2 Addr block at 0x08400000 answers 0x800200D9 either way.
  - *Memory Stick (#1380).* `PSP_O_CREAT|PSP_O_EXCL` and `PSP_O_CREAT` under a missing directory answer
    0x80010002 and create nothing. On an existing file `PSP_O_CREAT|PSP_O_EXCL`, with or without `PSP_O_TRUNC`,
    answers 0x80010011 and leaves it as it was; `PSP_O_EXCL` without `PSP_O_CREAT` opens it. `sceIoLseek` to
    0xFFFFFFFF is accepted (a read there returns 0); to 0x100000010 from the start or 0x100000000 past the end it
    answers 0x80010016 with 0xFFFFFFFF in the high word and leaves the position where it was, on read-only and
    read-write descriptors alike.
  - *WLAN (#1382).* `sceWlanGetSwitchState` and `sceWlanDevIsPowerOn` both answer 1 with the switch on.

- **PSP-3000 single-case run of the `io-seek-eof` probe on commit `f484ef58` (2026-11-02)**: system software 6.61,
  ARK-5.1.0 (owner); PSPLink `pspver` 6.6.1, PSPLink 3.2.1 through Nakagawa Link, operator-declared model
  PSP-3000, boot 100. `f484ef58` is the commit that adds the case (case 136, the `KS_CASE_IO_EOF` section of
  `tests/fixtures/psp_oracle/probe_kernel_semantics.c`). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 9 records and the done record, all PASS. The probe wrote only inside `ms0:/NKKSEM01`, which
  it created and removed (`io-eof-cleanup`). The row cites only the records named in it, and not the gap words
  of `io-eof-gap`, which hold old Memory Stick bytes. The raw envelope and host0 log stay in the private campaign
  directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-02, `f484ef58`) |
  | --- | --- | --- | --- |
  | `PSP-IO-EOF-001` | `io-eof-mkdir`, `io-eof-missing`, `io-eof-create`, `io-eof-seek-negative`, `io-eof-seek-negative-rdonly`, `io-eof-write-past`, `io-eof-gap`, `io-eof-read-past`, `io-eof-cleanup`, `io-seek-eof-done` | The gap bytes' values, devices other than the Memory Stick, and UMD/ISO files | MEASURED (`io-seek-eof`) |

  What the records establish, on this console:
  - *Open without `PSP_O_CREAT`.* A missing file opened write-only, read-write, read-only or write-only with
    `PSP_O_TRUNC` answers 0x80010002 each time, and `sceIoGetstat` of it afterwards answers 0x80010002: nothing
    was created.
  - *Seeks before the start.* On a read-write descriptor at position 8, `sceIoLseek` to -1 from `SEEK_SET`, -16
    from `SEEK_CUR` and -32 from `SEEK_END` (a 16-byte file) each answer 0x80010016 (EINVAL) with 0xFFFFFFFF in
    the high word, and `sceIoLseek32` to -1 answers 0x80010016; the position stays 8 after each. On a read-only
    descriptor `SEEK_SET` -1 answers the same and the position stays 0. pspautotests `tests/io/file` records -1
    here; the Memory Stick does not.
  - *Write after a seek past the end.* On the 16-byte file a seek to 0x20 answers 0x20 and the size is still 16;
    a 4-byte write there answers 4, the position becomes 0x24 and the size 0x24. A read of 0x30 bytes from the
    start answers 0x24 with the 4 bytes at 0x20 as written. The 16 bytes between the old end and 0x20 are not
    zero-filled: they read back as the stick's previous contents.
  - *Read past the end.* A seek to 0x40 answers 0x40, a 4-byte read there answers 0, and the position stays 0x40.

- **PSP-3000 single-case runs of the `hle-utility-none` and `io-umd-eof` probes on commit `999f3ce3`
  (2026-11-04)**: system software 6.61, ARK-5.1.0 (owner); PSPLink `pspver` 6.6.0 through Nakagawa Link, in the
  XMB context, operator-declared model PSP-3000, a game disc in the drive. `hle-utility-none` ran on boot 115 and
  `io-umd-eof` on boot 116, one launch per boot, each boot a cold reset to the XMB. `999f3ce3` carries both cases
  (case 137, the `KS_CASE_IO_UMD_EOF` section of `tests/fixtures/psp_oracle/probe_kernel_semantics.c`, and case 140,
  the `HLE_CASE_UTILITY_NONE` section of `tests/fixtures/psp_oracle/probe_hle_measure.c`). Each case was one runner
  invocation after the `transport-write` preflight, which passed (PSP-TRANSPORT-001 is not re-cited). Both case
  envelopes are acceptance-eligible with 0 blockers: evidence class `PSP_HARDWARE`, source commit binding
  `MATCH` on a clean committed tree, and a strict golden sequence, all PASS (`io-umd-eof`: 15 records and the
  done record; `hle-utility-none`: 5 records and the done record). `io-umd-eof` only reads: it opens
  `disc0:/UMD_DATA.BIN` (file a), `disc0:/PSP_GAME/PARAM.SFO` (file b) and the raw device `umd0:`, all
  `PSP_O_RDONLY`. The rows cite results and positions relative to each file's size and to the disc's last
  sector; the sizes, the last sector's number and the bytes read stay with the raw envelopes and host0 logs in
  the private campaign directory. An earlier run of the same `io-umd-eof` cells from `11ec52e8` (boot 114, the
  same day) agreed on every call result and position, but it is not acceptance-eligible (its tree was committed
  after the build) and its buffer counts predate the cache fix in `999f3ce3`, so it is not cited.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-04, `999f3ce3`) |
  | --- | --- | --- | --- |
  | `PSP-IO-EOF-002` | `umd-eof-state-before`, `umd-eof-a-open`, `umd-eof-a-seek-past`, `umd-eof-a-read-past`, `umd-eof-a-seek-negative`, `umd-eof-a-seek-wide`, `umd-eof-b-open`, `umd-eof-b-seek-past`, `umd-eof-b-read-past`, `umd-eof-b-seek-negative`, `umd-eof-b-seek-wide`, `umd-eof-raw-open`, `umd-eof-raw-seek-past`, `umd-eof-raw-read-end`, `umd-eof-state-after`, `io-umd-eof-done` | File sizes, the last sector's number and the bytes read; writes (UMD media is read-only); `umd1:`, `isofs:` and ISO files on the Memory Stick; other discs | MEASURED (`io-umd-eof`) |
  | `PSP-HLE-UTILITY-NONE-001` | `utility-none-savedata`, `utility-none-msgdialog`, `utility-none-netconf`, `utility-none-gamedata`, `utility-none-sharing`, `hle-utility-none-done` | Every call after an `InitStart` (the INIT, RUNNING, FINISHED and SHUTDOWN states and their timing); a process in game context | MEASURED (`hle-utility-none`) |

  What the records establish, on this console and this disc:
  - *Seeks on a `disc0:` file (#1380).* On both files, from position 8: `sceIoLseek` 16 past the end from
    `SEEK_END`, 0x1000 past the end from `SEEK_SET`, -1 from `SEEK_SET`, one before the start from `SEEK_END`,
    and 0xFFFFFFFF and 0x100000000 from `SEEK_SET` each answer 0x80010005 with 0xFFFFFFFF in the high word, and
    `SEEK_CUR` 0 afterwards still answers 8; `sceIoLseek32` 16 past the end from `SEEK_END` and -1 from
    `SEEK_SET` answer 0x80010005 and leave the position. `SEEK_END` 0 answers the size. This differs from the
    Memory Stick (`PSP-IO-EOF-001`, `PSP-KERNEL-SEM-001`), where a seek before the start answers 0x80010016 and
    one past the end is accepted.
  - *Reads at the end of a `disc0:` file.* After the refused seek the position is still 8, and a 16-byte read
    there answers 16. From 4 before the end a 16-byte read answers 4, changes only 4 bytes of the buffer, and
    leaves the position at the size; a 16-byte read at the end answers 0. Each file closes with 0.
  - *The raw device `umd0:`.* `SEEK_END` 0 answers the last sector. From sector 16, `SEEK_SET` to one and two
    past the last sector, `SEEK_END` +1 and `SEEK_SET` 0x100000000 answer 0x8001B003 with 0xFFFFFFFF in the
    high word, and `sceIoLseek32` to one past the last sector answers 0x8001B003; the position stays 16 after
    each. From the last sector, a one-sector read answers 1 and a two-sector read answers 1, and each changes
    exactly 2048 bytes of the buffer. After either read, `SEEK_CUR` 0 answers 0x8001B003. After the two-sector
    read, `SEEK_SET` to one past the last sector answers 0x8001B003 as well, a one-sector read then answers
    0x80210002 and changes no byte, and `SEEK_CUR` 0 still answers 0x8001B003. The device closes with 0.
  - *UMD state.* `sceUmdCheckMedium` answers 1 and `sceUmdGetDriveStat` 0x32 before and after the cells.
  - *Utility dialogs with none started (#1386).* With no `InitStart` in this process, savedata, the message
    dialog, netconf, gamedata install and game sharing each answer 0x80110005 (WRONG_TYPE) to `GetStatus`,
    `Update(1)`, `GetStatus`, `ShutdownStart`, `GetStatus`, a second `ShutdownStart` and `GetStatus`, in that
    order.

- **PSP-3000 single-case run of the `module-start` probe on commit `fd2a75fd` (2026-10-29)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000. `fd2a75fd` is the commit that adds the probe (case 124,
  `tests/fixtures/psp_oracle/probe_module_start.c`). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 8 records and the done record, all PASS. The row cites only the records named in it. The raw
  envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29, `fd2a75fd`) |
  | --- | --- | --- | --- |
  | `PSP-MODULE-START-001` | `ms-self`, `ms-mem-pre`, `ms-helper-create`, `ms-mem-created`, `ms-refer-after`, `ms-mem-after`, `ms-idlist`, `ms-helper-self`, `module-start-done` | A module that declares `module_start_thread_parameter`, a non-zero `module_start` return, and the main module a game boots with | MEASURED (`module-start`) |

  What the records establish, for this probe module only. The module defines its own `module_start` and
  declares no `module_start_thread_parameter`.
  - *The thread.* `module_start` runs in a thread of its own named `SceModmgrStart`, priority 0x20, with a
    0x40000-byte stack at 0x09FC0000 (the top of the user partition).
  - *Deletion.* Once `module_start` returns 0, that thread is gone: 50 ms later `sceKernelReferThreadStatus` of
    its UID answers 0x80020198 (UNKNOWN_THID) and `sceKernelGetThreadmanIdList` no longer lists it.
  - *Memory.* `sceKernelTotalFreeMemSize` grows by exactly 0x40000 after the return, so the stack goes back to
    the user partition. `sceKernelMaxFreeMemSize` does not change: the 0x4000-byte stack of the thread
    `module_start` created sits directly below the freed range, so the freed range is a block of its own.

- **PSP-3000 single-case run of the `vfpu-forms2` probe on commit `97827132` (2026-10-29)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000. `97827132` is the commit that adds the probe (case 121 in
  `tests/fixtures/psp_oracle/probe_hle_issues.c`). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 636 records and the done record, all PASS. Both passes in the launch returned the same words.
  The row cites only the cells named in it. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29, `97827132`) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-FORMS2-001` | `rnds-p0-*`, `wrndi-p0-*`, `wrndf1-p0-*`, `wrndf2-p0-*`, `f2h-p0-*`, `c2i-p0-*`, `rnds-p1-*`, `wrndi-p1-*`, `wrndf1-p1-*`, `wrndf2-p1-*`, `f2h-p1-*`, `c2i-p1-*`, `vfpu-forms2-done` | Anything the words do not show: the probe compares no value, and PASS records only that the instruction ran | MEASURED (`vfpu-forms2`) |

  What the cells establish, for these exact words only (issue #326). The random unit is the RCX image of
  PSP-HLE-ISSUES-001: four 32-bit components and a 32-bit carry spread over RCX0-RCX7.
  - *`vrnds.s`.* The seed word becomes all four components and the carry, whatever the state was: 24 seeds from
    two different states give the same RCX words, and the next `vrndi.s` draws by the measured step.
  - *Wide draws.* `vrndi`, `vrndf1` and `vrndf2` at .p, .t and .q take one step of the unit per lane, the last
    lane first; each lane is the value the `.s` form would give for that step. No other register changed.
  - *`vf2h.p` and `vf2h.q`.* Lanes in pairs become packed halves, the even lane in the low half, by truncation
    toward zero. A result below the half normal range, a float denormal included, is a zero of its sign; an
    exponent past the half range is an infinity of its sign; a NaN keeps its sign and the low 10 mantissa bits,
    so `0x7FC00000` becomes `0x7C00`. Under negate-all and the wzyx swizzle with lanes 0 and 2 negated, a lane
    takes the raw word its swizzle names and then its negate bit, and a swizzle past the width reads +0 with the
    negate bit ignored.
  - *`vc2i.s`.* The four bytes of the word, low first, each become the top byte of a lane, the rest zero; negate-all
    flips the source sign bit first. Under the wzyx swizzle the lane reads lane 0 with its sign flipped, which no
    rule above explains; the runtime does not model that prefix.

- **PSP-3000 single-case run of the `vfpu-sort` probe on commit `9171f055` (2026-10-29)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000. `9171f055` is the commit that adds the probe (case 125 in
  `tests/fixtures/psp_oracle/probe_hle_issues.c`; built as case 120 at the measured commit, renumbered because
  `intr-cause` took 120). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 576 records and the done record, all PASS. Both passes in the launch returned the same words.
  The row cites only the cells named in it. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29, `9171f055`) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-SORT-001` | `srt1-p0-*`, `srt2-p0-*`, `srt3-p0-*`, `srt4-p0-*`, `srt1-p1-*`, `srt2-p1-*`, `srt3-p1-*`, `srt4-p1-*`, `vfpu-sort-done` | Anything the words do not show: the probe compares no value, and PASS records only that the instruction ran | MEASURED (`vfpu-sort`) |

  What the cells establish, for these exact words only (issue #326). Each cell loads the whole register file
  (word i = `0x3F800000 | i << 16`), presets VFPU_CC to `0x15`, places four operands in C000, runs one word and
  stores the register file again. No form wrote VFPU_CC or any register outside C200.
  - *Operands.* Lane i compares S[i] (C000 under the user S prefix) with the raw C000 lane T selected by the
    form, the user prefix not applied to it, as for `vbfy`: T = (y, x, w, z) for `vsrt1` and `vsrt3`, (w, z, y, x)
    for `vsrt2` and `vsrt4`. `vsrt1` takes (min, max, min, max), `vsrt2` (min, min, max, max), `vsrt3` (max,
    min, max, min), `vsrt4` (max, max, min, min). Under negate-all, `vsrt1` of (1, 2, 3, 4) is (-1, 1, -3, 3).
  - *Order.* The compare is the sign-magnitude order `vscmp` follows (PSP-VFPU-CMP-001), after a denormal counts
    as a zero of its sign: a NaN with a clear sign bit is above +inf, one with a set sign bit below -inf, and NaNs
    order by payload. The result is the winner's raw word, NaN payloads and denormals included.
  - *Ties.* On equal keys `min` returns S and `max` returns T: min(+0, -0) is +0, max(-0, +0) is +0, and a
    denormal against a zero of the same sign keeps whichever word the rule picks.

- **PSP-3000 single-case run of the `vfpu-funnel` probe on commit `8d0f75ad` (2026-10-29)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000. `8d0f75ad` is the commit that adds the probe (case 122 in
  `tests/fixtures/psp_oracle/probe_hle_issues.c`; built as case 118 at the measured commit, renumbered because
  `dma-timing` took 118). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 936 records and the done record, all PASS. Both passes in the launch returned the same words.
  The row cites only the cells named in it. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29, `8d0f75ad`) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-FUNNEL-001` | `fad-p0-*`, `avg-p0-*`, `fad-p1-*`, `avg-p1-*`, `vfpu-funnel-done` | Anything the words do not show: the probe compares no value, and PASS records only that the instruction ran | MEASURED (`vfpu-funnel`) |

  What the cells establish, for these exact words only (issue #326). Each cell loads the whole register file
  (word i = `0x3F800000 | i << 16`), presets VFPU_CC to `0x15`, places four operands in C000, runs one word and
  stores the register file again. Neither form wrote VFPU_CC or any register outside S200.
  - *`vfad` and `vavg` are dot products.* Every cell matches `vfad` = dot(S, 1.0) and `vavg` = dot(S, 1/n) with
    1/n the float words `0x3F000000`, `0x3EAAAAAB`, `0x3E800000`, through the VFPU dot adder, not a chain of
    IEEE operations: each product keeps two guard bits below its 24-bit mantissa, the products are aligned to the
    largest exponent by truncating their magnitudes and summed as signed integers, the guard bits are dropped by
    truncation, and only a sum wider than 24 bits is rounded (nearest, ties to even). So (2^24, -1) sums to
    `0x4B7FFFFE` and (1, -2^-24) to `0x3F7FFFFE`; (2^24, 1, 1, 1) gives 2^24 in either order; `vavg.t` of 7 is
    `0x40155556`, one unit above 7/3 rounded.
  - *Specials.* A denormal operand counts as zero, and a zero or underflowing sum is +0 (four -0 lanes give
    `0x00000000`). FLT_MAX twice overflows to infinity of its sign. A NaN operand (quiet, signalling or
    negative) and Inf - Inf give `0x7F800001`; Inf with finite lanes gives Inf.
  - *S prefix.* Negation applies to any lane (negate-all, and lanes 0 and 2 of the wzyx swizzle at `.q`). A
    swizzle that selects a lane past the width is not a simple rule: at `.p` the wzyx selectors 3 and 2 read
    lanes 1 and 0 with their negations; at `.t` selector 3 read lane 0 without its negation. Only these two cells
    were measured, so no rule is derived from them.

- **PSP-3000 single-case run of the `vfpu-forms` probe on commit `781ccd34` (2026-10-28)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000. `781ccd34` is the commit that adds the probe (case 108 in
  `tests/fixtures/psp_oracle/probe_hle_issues.c`). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 950 records and the done record, all PASS. Both passes in the launch returned the same words.
  The row cites only the cells named in it. The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-28, `781ccd34`) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-FORMS-001` | `h2f-p0-*`, `uc2i-p0-*`, `socp-p0-*`, `wbn-p0-*`, `rndf1-p0-*`, `rndf2-p0-*`, `h2f-p1-*`, `uc2i-p1-*`, `socp-p1-*`, `wbn-p1-*`, `rndf1-p1-*`, `rndf2-p1-*`, `vfpu-forms-done` | Anything the words do not show: the probe compares no value, and PASS records only that the instruction ran | MEASURED (`vfpu-forms`) |

  What the cells establish, for these exact words only (issue #326). Each cell loads the whole register file
  (word i = `0x3F800000 | i << 16`), presets VFPU_CC to `0x15`, places the operands in C000, runs one word and
  stores the register file again. No form wrote VFPU_CC or any register outside its destination.
  - *`vh2f.s`/`vh2f.p` (half to float, double-width output).* Each source word gives two lanes, low half first.
    A normal half converts exactly (`0x3C00` to `0x3F800000`, `0x7BFF` to `0x477FE000`, `0x0400` to
    `0x38800000`). A half denormal becomes a zero of its sign (`0x0001`, `0x03FF` to `0x00000000`, `0x83FF` to
    `0x80000000`). Exponent 31 keeps the 10-bit payload in the low mantissa bits: `0x7C00` to `0x7F800000`,
    `0x7C01` to `0x7F800001`, `0x7E00` to `0x7F800200`, `0x7FFF` to `0x7F8003FF`, `0xFE00` to `0xFF800200`.
    The in-place `vh2f.p C000, C000` gave the same words as the disjoint form.
  - *`vuc2i.s`.* Byte i of the source word (low first) becomes lane i = `(b * 0x01010101) >> 1`
    (`0x80402010` to `0x08080808 0x10101010 0x20202020 0x40404040`; `0xFF` to `0x7FFFFFFF`).
  - *`vsocp.s`/`vsocp.p`.* Each operand x gives the lanes (sat0(1 - x), sat0(x)), sat0 clamping to [0, 1] with
    +0 at or below zero: 0.25 to (0.75, 0.25), 1.5 and +inf to (0, 1), -0, -0.5 and -inf to (1, +0),
    `0x3F7FFFFF` to (`0x33800000`, `0x3F7FFFFF`), `0xB3800000` (-2^-24) to (1, 0). A denormal operand counts as
    a zero of its sign, and every NaN operand (quiet, signalling or negative) writes `0x7F800001` to both lanes.
  - *`vwbn.s` at exponents `0x00`, `0x01`, `0x7E`, `0x7F`, `0x80`, `0x96`, `0xFE` and `0xFF`.* An operand whose
    exponent field is `0xFF` is returned unchanged. Otherwise, with x_exp the operand's exponent field and e the
    immediate, the significand (implicit bit included for a normal; the raw mantissa for a zero or denormal)
    shifts left by (x_exp - e) & 15 when x_exp > e, right by (e - x_exp) & 15 when 0 < x_exp < e, and not at all
    otherwise; its low 23 bits become the mantissa of a word with the operand's sign and exponent e. At e =
    `0x7F`: 0 to `0x3F800000`, 3.0 to `0x3F800000`, 5.5 to `0x3FC00000`, 0.75 to `0x3FE00000`, 1e10
    (`0x501502F9`) to `0x3FAA05F2` (shift 33 & 15 = 1), the largest normal to `0x3FFF8000` (shift 127 & 15 = 15),
    the smallest normal to `0x3F800200`, denormal `0x00400000` to `0x3FC00000`, -3.25 to `0xBFA00000`. This rule
    reproduces all 448 no-prefix words.
  - *`vrndf1.s`/`vrndf2.s`.* One draw takes exactly the `vrndi.s` step of `PSP-HLE-ISSUES-001` (RCX0-7 after the
    draw matched it in all 68 cells) and returns `0x3F800000` (vrndf1) or `0x40000000` (vrndf2) OR'd with the low
    23 bits of the word `vrndi.s` would return. From the thread-entry RCX the first draws are `0x3F894E24` and
    `0x40094E24`. C000 lanes 1-3 kept their values.

  Prefix cells: under a negate-all S prefix `vh2f`, `vuc2i` and `vwbn` flipped the
  raw sign bit of each source word, NaN words included. Under the `wzyx` swizzle with lanes 0 and 2 negated,
  `vh2f` read +0 (then negated) for a lane outside the width, while `vuc2i` kept the source word and applied only
  the negation. `vsocp` ignored both S prefixes. The generated code and `sr_vfpu_interp` implement these forms
  (`sr_vfpu_h2f`, `sr_vfpu_uc2i`, `sr_vfpu_socp`, `sr_vfpu_wbn` and
  `sr_vfpu_rndf_step` in `src/rt/recomp.h`), at the measured widths `vh2f.s/.p`, `vuc2i.s`, `vsocp.s/.p`,
  `vwbn.s` and `vrndf1.s/vrndf2.s`. Before this entry both lanes refused every one of them.
  `check_vfpu_forms_measured` in `tests/native/vfpu_interp_selftest.c` pins every no-prefix word above in both lanes.
  Both lanes take the S prefixes above for `vh2f`, `vwbn` and `vsocp`, and for `vuc2i` the prefixes pspautotests
  records ([below](#vfpu-prefixes-pspautotests-records)).
  `vwbn.s` applies the rule at every exponent; only the eight listed have cells. Unmeasured, and failing closed in
  both lanes: every other pending prefix (this run never set the T and D prefixes) and the other widths. `vus2i.s/.p` are implemented in both lanes from the recorded PSP read `PSP-VFPU-VUS2I-001` (probe case
  `vfpu-vus2i` on a PSP-3000, 2026-11-08, which also read `vs2i`). The exact identity-prefix `vus2i.t` word `0xd03a8008` uses
  the later `PSP-VFPU-RESERVED-001` result. Other `.t` operand encodings and `.q` still stop.
  `vuc2i` and `vc2i` with `.q` size bits (a source register field with neither the transpose nor the offset bit)
  are taken in both lanes from the words pspautotests `e37443a6` recorded on a PSP, not from this run;
  `check_pspautotests_byte_unpack_sizes` pins them.

- **PSP-3000 single-case run of the `ge-sample` probe on commit `86e55611` (2026-10-28)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000. `86e55611` is the commit that adds the probe (case 109 in
  `tests/fixtures/psp_oracle/probe_ge_sample.c`). The case was one runner invocation after the `transport-write`
  preflight, which passed (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 816 records and the done record (out0 816), all PASS; every one of the 48 draws reached GE
  idle within 0.5 ms. The row cites only the cells named in it. The raw envelope and host0 log stay in the
  private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-28, `86e55611`) |
  | --- | --- | --- | --- |
  | `PSP-GE-SAMPLE-001` | `tri-*`, `spr-*`, `ge-sample-done` | The framebuffer alpha byte (0 in every drawn pixel; the CPU clear was also 0, so keep and write-zero are not told apart), the wait timings, and any other texture format, swizzle, CLUT, wrap mode, mip level or non-through draw | MEASURED (`ge-sample`) |

  What the cells establish, for these exact draws only (issue #282). Each draw is one through-mode display list
  (vertex type bit 23) into a 64x32 8888 framebuffer, texture function REPLACE/RGBA, clamp in u and v, no
  blending or per-fragment test, sampling a 32x32 8888 texture whose texel (u, v) is R = 8u, G = 8v and B = 0xff
  on odd columns (texture `u`) or odd rows (texture `v`), so a pixel's R, G and B give its texel and blend weight.
  A triangle pair (TL TR BL, BL TR BR) and a sprite (TL, BR) over the same rectangle gave the same pixels in every
  mapping except the two triangle 20-to-12 cells noted below. Float and 16-bit vertex words gave the same pixels.
  - *Coverage.* Every draw covered exactly the pixels x0 <= x < x1, y0 <= y < y1 of its integer rectangle.
  - *Sample point.* Each pixel samples the texture coordinate interpolated at its centre (x + 0.5, y + 0.5);
    with s that coordinate in texels, texel i covers [i, i + 1), so its centre is at i + 0.5. Nearest
    (`TEXFILTER` 0x000) returns texel floor(s). Bilinear (0x101) takes taps floor(s - 0.5) and floor(s - 0.5) + 1
    with the weight of the second tap equal to frac(s - 0.5) truncated to 1/16; each channel is the weighted sum,
    truncated (weight 5/16 of 0 and 0xff gives 79, 15/16 gives 239). These cells mix in one direction at a time in
    each channel, so they do not show where a mix in both directions is cut. PSP-GE-EXACT-006 does (#6099): each row's
    pair is mixed and truncated first, then the two results.
  - *1:1, integer origin* (`*-1to1-*`, `*-s16-*`: 8x8 pixels at x, y 4..12 to texels 8..16). Pixel x shows texel
    8 + (x - 4) under both filters, with no blend: bilinear at an integer origin is exact, and the last row and
    column take nothing from texel 16.
  - *1:1, +0.5 origin* (`*-half-*`: texels 8.5..16.5). Nearest shows texel 9 + (x - 4); bilinear blends texels
    8 + (x - 4) and 9 + (x - 4) at 8/16 each.
  - *2x magnification* (`*-mag2-*`: 8 pixels to texels 8..12). Nearest shows texels 8 8 9 9 10 10 11 11. Bilinear
    takes s - 0.5 = 7.75, 8.25, 8.75, 9.25 and so on: the first pixel blends texel 7 at 4/16 and texel 8 at 12/16,
    the second texel 8 at 12/16 and texel 9 at 4/16.
  - *20-to-12 horizontal, 14-to-14 vertical* (`*-min20-*`, `*-s16min-*`: x 4..16 to u 6..26, y 4..18 to v 8..22,
    the glyph mapping). Nearest shows columns 6 8 10 11 13 15 16 18 20 21 23 25 and rows 8..21. Bilinear follows
    the same rule, with one addition: where the exact s - 0.5 lands on a 1/16 step, the PSP's own interpolation
    can land just below it, so the truncated weight is one step lower. In the sprite this happens in u and v
    alike: each row takes 1/16 of the row above it (the first row 1/16 of texel row 7). In the triangle pair it
    happens in u in both triangles and in v only in the first triangle (TL TR BL); the second triangle's rows are
    exact. This rule reproduces every pixel of all 48 draws.

- **PSP-3000 single-case runs of the `dma-timing` probe (2026-10-29)**: firmware 6.6.1, PSPLink 3.2.1,
  operator-declared model PSP-3000, case 118 in `tests/fixtures/psp_oracle/probe_dmac_timing.c`. Three launches, each
  on its own boot after a PSPLink soft reset and each after the `transport-write` preflight (PSP-TRANSPORT-001 is
  not re-cited): `0e40e7d3` (boot 61, 151 records), `281a21a4` (boot 62, 186 records) and `1310e632` (boot 63,
  202 records). Every envelope is acceptance-eligible with 0 blockers: evidence class `PSP_HARDWARE`, source
  commit binding `MATCH` on a clean committed tree, a strict golden sequence and the done record, all PASS. An
  earlier launch of `e65ae3b1` (boot 60) recorded the same cells but was not acceptance-eligible (worktree HEAD
  past the declared commit) and is not cited. The raw envelopes and host0 logs stay in the private campaign
  directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29) |
  | --- | --- | --- | --- |
  | `PSP-DMAC-002` | `t-*`, `t2-*`, `a-*`, `b1-try-dest`, `b2-*`, `b3-*`, `b5-*`, `c1-*`, `c2-*`, `c3-*`, `c4-*` | `b4-*` (its 16-byte poll is below the bypass size, so it never saw the channel busy); single-call timings (they include the probe's cache maintenance) | MEASURED (`dma-timing`) |

  What the cells establish, for these exact spans only (issue #303). Spans are three probe-owned partition-2
  blocks in main RAM and the two 1 MiB halves of VRAM; every byte of every destination, and 64 bytes after it,
  was checked through the uncached mirror.
  - *Duration.* A transfer's mean time per call over 16 back-to-back calls, in microseconds, with source and
    destination aligned alike: main RAM to main RAM 54.9 (0x200 bytes), 89.7 (0x1000), 583.0 (0x10000) and
    8705.9 (0x100000); main RAM to VRAM 53.7, 76.0, 348.1, 4934.0; VRAM to main RAM 54.4, 67.9, 266.8, 3614.6;
    VRAM to VRAM 52.6, 67.0, 268.4, 4477.3 (twelve sizes from 0x200 to 0x100000 per pair; spread between runs
    under 2 % except single outliers). Try and the blocking call take the same time when the channel is free.
  - *Relative alignment.* Main RAM to main RAM, 0x10000 bytes: a source and destination that differ modulo 16 by
    8 cost nothing extra, by 4 or 12 add 0.003895 us per byte, by 2 add 0.015319 us and by an odd amount add
    0.038116 us; the same phase at a destination that is not 16-byte aligned measured 3 to 6 % slower.
  - *Bypass.* With another transfer pending, a Try of 0x10 to 0x10f bytes whose source and destination share
    their phase modulo 16 returned 0 with a full copy and a blocking call returned without waiting (0x10..0x100
    in steps, 0x101, 0x104, 0x108, 0x109, 0x10c, 0x10f); 0x110 bytes and larger were refused. A 0x108-byte Try
    across a phase difference was refused.
  - *A refused Try.* With source and destination in the same phase, a refused Try still copied the bytes up to
    the first 16-byte destination boundary and those after the last whole 16-byte block, and nothing else (for
    example 12 tail bytes of a 0x1fc-byte request, 12 head and 4 tail bytes of a 0x200-byte request at offset 4);
    across a phase difference it changed nothing.
  - *Argument checks.* While another transfer was pending, a NULL destination returned `0x80000103` and a zero
    size `0x80000104` for both APIs, at once (2 to 5 us), the blocking call without waiting.
  - *Queue.* Two blocking callers queued behind a pending 1 MiB transfer were served in arrival order in 16 of
    16 trials, both when the first to arrive was the weaker (priorities 0x1c then 0x18) and the stronger.
  - *Busy window.* A weaker thread polling a 0x10000-byte Try saw the channel busy until the first call returned
    (within -142 to +31 us of its return; 0x10000 to 0x100000 bytes).

- **PSP-3000 runs of `dma-timing-large` (2026-12-23 UTC)**: one PSP-3000, XMB context, system software 6.61
  (operator-declared; PSPLink `pspver` reports 6.6.0), PSPLink v3.2.1, custom firmware ARK-5 5.2.0
  (operator-declared), case 211 in `tests/fixtures/psp_oracle/probe_dmac_timing.c` at `9fa372c2f`
  (`dma_timing_large.prx` sha256 `3b4bc5635417c6743ab7c4cafcfaf56950e8506a0829a495dfedc13b0f9ecadf`). Two launches, on
  boots 352 and 353, each on a boot of its own after a Nakagawa Link restart and the `transport-write` preflight
  (PSP-TRANSPORT-001 is not re-cited). Both envelopes are acceptance-eligible with 0 blockers: 24 records and the done
  record, all PASS. The raw envelopes and host0 logs stay in the private run directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-DMAC-003` | `tl-*`, `clk-*`, `tp-*`, `dma-timing-large-done` | the slowest of the eight single calls; VRAM; `sceDmacTryMemcpy`; clock pairs other than 222/111 and 333/166 | MEASURED, twice |

  Each cell copies between two probe-owned main-RAM blocks with `sceDmacMemcpy`; every byte of every destination was
  checked. Microseconds per call, both launches:

  | Bytes | 222/111 MHz: shortest of 16 calls | mean of 16 back-to-back calls | 333/166 MHz: shortest | mean |
  | --- | --- | --- | --- | --- |
  | `0x1000` | 56 | 59, 227 | 37 | 37, 37 |
  | `0x10000` | 521 | 536, 811 | 339 | 354, 511 |
  | `0x40000` | 2,241 | 2,741, 2,745 | 1,453 | 1,695, 1,675 |
  | `0x100000` | 8,425 | 10,503, 10,669 | 5,495 | 6,280, 6,232 |
  | `0x200000` | 16,505 | 20,687, 20,480 | 10,820 | 12,265, 12,431 |
  | `0x300000` | 24,678 | 30,838, 31,065 | 17,274 | 18,275, 18,376 |
  | `0x400000` | 37,726 | 40,738, 41,298 | 23,476 | 24,636, 24,529 |
  | `0x800000` | 68,654 | 79,568, 80,121 | 43,154 | 47,226, 46,983 |

  What they establish (#303):
  - *The clocks set the time.* The shortest calls of `0x1000` to `0x100000` bytes at 333/166 MHz take 0.65 to 0.66 of
    their time at 222/111 MHz: the ratio of the clocks. The runtime's table was measured at 222/111 MHz, and the
    runtime now scales it by the bus clock.
  - *No change of rate above 1 MiB.* The mean time per byte at 1 and at 8 MiB differs by 5 to 7 % in each launch and
    clock pair, so the runtime keeps extending the table's last segment.
  - *The distance between the spans does not matter.* 1 MiB copies with the destination `0x40`, `0x1000`, `0x2000`
    or `0x8000` bytes past a multiple of `0x10000` (`tp-*`) average 10,263 to 10,593 us, as at a multiple.
  - *The XMB takes part of the time.* Its own drawing runs during these calls, so from `0x40000`
    bytes the means are 5 to 27 % above the shortest calls, and at 222/111 MHz they are above the game-context means
    of `PSP-DMAC-002`. They are not a title's figures.

- **PSP-3000 single-case runs of the `ge-raster` probe (2026-10-29)**: firmware 6.6.1, PSPLink 3.2.1,
  operator-declared model PSP-3000, case 123 in `tests/fixtures/psp_oracle/probe_ge_sample.c` (built as case 118 at the measured commits; renumbered because other probes took 118 and 120), each launch after the
  `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). The cited run is boot 71 on commit `990748ec`:
  acceptance-eligible with 0 blockers, evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean
  committed tree, a strict golden sequence of 945 records and the done record (out0 945), all PASS; every one of
  the 189 lists reached GE idle. The boot 70 run of `99578ce7` (175 cells, acceptance-eligible) and the boot 69
  run of `8fa4a893` (166 cells; not eligible, the tree had an uncommitted selftest edit) gave the same window
  for every cell whose list they share, so the results repeat across boots. The raw envelopes and host0 logs
  stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29, `990748ec`) |
  | --- | --- | --- | --- |
  | `PSP-GE-RASTER-001` | `b-*`, `b565-*`, `b5551-*`, `b4444-*`, `at-*`, `ct-*`, `st-*`, `st4444-*`, `st5551-*`, `st565-*`, `z-*`, `tf-*`, `tfa-*`, `tx-*`, `wr-*`, `e-*`, `fmt-*`, `dth-*`, `msk-*`, `lo-*`, `clr-*`, `xf-*`, `fog-*`, `ge-raster-done` (every cell of the `gr_cells` table) | The wait timings, and any state or format no cell sets | MEASURED (`ge-raster`) |

  Each cell is one display list of project-written command words over generated patterns (no game data). It
  draws into the 16x4 window x 16..31, y 8..11 of a 64x32 colour buffer whose window holds a generated
  destination pattern; the base state turns every per-fragment unit off and draws a 16x4 generated texture 1:1
  with REPLACE/RGBA, so a sprite's source colour is the texel. The table and list builder are one block that
  `tests/native/hle_thread_selftest.c` carries byte for byte; `test_ge_raster_cells_match_psp` runs every cell through
  the software GE and compares its window digest with the PSP's. The same test then switches three
  deliberately wrong raster rules into `src/rt/ge.c` (`ge_test_set_raster_mutant`) and requires each to
  fail exactly its named cells. A bottom-right fill rule fails `e-tri1`, `e-tri3` and `e-tri5`. Rounding
  corners to the nearest sixteenth of a pixel instead of down fails `e-tri3`. A dither matrix
  read at (x + 1, y + 1) fails the seven dithered cells (`dth-*`, `clr-ca-dth565`, `clr-ca-dth8888`).
  Depth rounding is not pinned: every depth a cell draws or clears is an integer, so rounding depth to
  nearest instead of truncating passes all 189 cells. What the cells establish, for these exact states only (issue #343):
  - *Blending.* Each colour-times-factor product is floor((2v + 1)(2|f| + 1) / 1024) with the factor's sign
    applied afterwards, computed separately for source and destination before the equation, then clamped to
    0..255. The doubled alphas are not clamped: 2a runs to 510 and 255 - 2a goes negative. Equations 3, 4 and 5
    (min, max, absolute difference) ignore the factors; equations 6 and 7 write the source colour. A 565 pixel's
    alpha reads as 0, for blending and for the stencil test. With the stencil test off, the framebuffer alpha
    byte keeps its old value.
  - *Fog.* The factor F is the per-vertex fog value (z + FOG1) * FOG2, clamped to 0..1, times 256 and truncated,
    at most 255; each channel is ((c + 1) F + (fog colour + 1)(255 - F)) / 256, truncated.
  - *Texture row pitch.* A linear texture's row is a whole number of 16-byte lines: the buffer width in bytes
    rounded down to a multiple of 16, and at least one line. A CLUT4 texture with buffer width 16 or 48 reads its
    rows 16 bytes apart; buffer width 64 reads them 32 bytes apart.
  - *Lines.* The major axis is stepped one pixel at a time; the minor coordinate is the line's value at the
    centre of each major-axis pixel, truncated, in either direction. Which pixels are drawn was refined by
    the measurements on #3340: a segment draws each pixel whose diamond it leaves (`ge_line_span` in
    `src/rt/ge_shared.h`), so only its first and last major-axis pixels can drop out, and a segment of length 0
    draws nothing. These cells' pixel sets are those of that rule.
  - *Clear mode* still dithers and still honours the pixel masks.
  - The software GE already matched every other cell: alpha, colour, stencil and depth tests and every stencil
    operation (8888, 4444, 5551), the texture functions with and without RGBA and colour doubling, 5650, 5551,
    4444 and CLUT8 textures with CLUT shift, mask and offset, wrap and clamp under nearest and bilinear
    filtering, through-mode triangle coverage, points, 16-bit framebuffer conversion, dithering, pixel masks,
    the sixteen logic operations, and transform-mode triangles and sprites.

  The Vulkan backend runs the same cells: `src/rt/gpu_sdl3vk/ge_gpu_selftest.inc` carries the block and the
  PSP digest table byte for byte (`tools/test_psp_oracle.py` pins all three copies), and
  `gpu_coherence_selftest --case psp-raster` (also in its default pass) draws every cell through `ge.c` with the
  GPU hooks on at render scale 1 and compares the window it reads back with the PSP's digest. On 2026-12-23 169
  cells are drawn on the GPU and equal the PSP, the points cell among them since the GPU draws points (#3239),
  the two cells of the depth test with stencil since the GPU draws their depth-fail and stencil-fail ops as
  stencil passes (#3282), the seventeen logic-operation cells (`lo-*`) since `psp.frag` runs the logic
  operations (#3285), and the partial pixel masks (`msk-8888`, `msk-565`, `clr-ca-msk`) since it merges their
  kept bits (#3294). None is drawn by the software fallback.
  20 are drawn on the GPU and differ from the PSP by at most 2 per colour field, because
  Vulkan most likely blends and combines texture and vertex colours in floating point where the PSP truncates integer
  products: `b-sa-isa`, `b-dc-sc`, `b-idc-isc`, `b-da-ida`, `b-sub-sa-fix`, `b-rsub-sa-isa`, `tf-mod-rgb`,
  `tf-mod-rgb-x2`, `tf-mod-rgba`, `tf-mod-rgba-x2`, `tf-mod-rgba-1`, `tf-dec-rgba`, `tf-dec-rgba-x2`,
  `tf-bld-rgb`, `tf-bld-rgb-x2`, `tf-bld-rgba`, `tf-bld-rgba-x2`, `tfa-mod-rgba`, `tfa-bld-rgba` and
  `tfa-add-rgba`; each of their pixels must stay within 2 per field of the window `ge.c` draws alone, which
  equals the PSP's. Whether a rounding cell lands on the PSP's value depends on the driver: on an RTX 3080 all 20
  differ by 1 or 2, while lavapipe (hosted CI) draws `tf-mod-rgba-1` exactly, so the case accepts an equal
  window for these cells and reports how many were exact. The case pins both classes, so a cell that moves between them fails, and so does a
  cell that the software fallback drew or whose readback fails. It found that a clear with a partial pixel mask
  was drawn unmasked on the GPU (`clr-ca-msk`), which was fixed before the shader took such masks.

- **PSP-3000 single-case runs of the `ge-mip` and `ge-sync-ids` probes on commit `66940d76` (2026-10-31)**:
  system software 6.61, ARK-5.1.0 (owner); `pspver` 6.6.0. PSPLink 3.2.1, operator-declared model PSP-3000,
  boot 86. PSPLink `pspver` read 6.6.0 (`0x06060010`) at the cited launch, and that is the firmware declared to
  the runner; it read 6.6.1 (`0x06060110`) at an earlier launch on the same boot. The device's own
  `sceKernelDevkitVersion` answer changed between them, and the runner records what `pspver` prints. One launch of case 126 in `tests/fixtures/psp_oracle/probe_ge_sample.c` (`ge-mip`) and case 78 in
  `tests/fixtures/psp_oracle/probe.c` (`ge-sync-ids`) after the `transport-write` preflight (PSP-TRANSPORT-001 is not
  re-cited). Both envelopes are acceptance-eligible with 0 blockers: evidence class `PSP_HARDWARE`, source
  commit binding `MATCH` on a clean committed tree, strict golden sequences of 285 `ge-mip` records and 17
  `ge-sync-ids` cells, each with its done record, all PASS; every `ge-mip` list reached GE idle. The earlier
  launch of the same build (not eligible: the runner's checkout was not at the source commit) gave the same
  `ge-mip` window for every cell. The raw envelopes and host0 logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-31, `66940d76`) |
  | --- | --- | --- | --- |
  | `PSP-GE-MIP-001` | `c-b0-*`, `c-b1-*`, `c-b3-*`, `c-b7-*`, `c-b7f-*`, `c-bm1-*`, `c-b0f7-*`, `c-b0f8-*`, `c-b0f9-*`, `c-b1f8-*`, `cl-b0f1-*`, `cl-b0f4-*`, `cl-b0f8-*`, `cl-b1fc-*`, `cl-b6ff-*`, `cl-b7f8-*`, `c-max2-b4-*`, `cl-max2-b2f8-*`, `c-nomip-b3-*`, `c-f5-b2-*`, `c-f7-b2f8-*`, `m3-b2-*`, `m3-b0-4x-*`, `a-1x-*`, `a-2x-*`, `a-4x-*`, `a-8x-*`, `a-16x-*`, `a-1x5-*`, `a-3x-*`, `a-half-*`, `al-1x5-*`, `al-3x-*`, `al-6x-*`, `a-u4-*`, `a-v4-*`, `a-u4v2-*`, `al-u3v2-*`, `a-4x-b1-*`, `a-4x-bm1-*`, `al-2x-b0f8-*`, `a-quad-w2-*`, `s-s1-w1-*`, `s-s1-w2-*`, `s-s1-w3-*`, `s-s1-w4-*`, `s-s1-w8-*`, `s-s1-wh-*`, `s-s2-w1-*`, `s-s2-w4-*`, `s-sh-w8-*`, `s-s1-w2-b1-*`, `s-s1-w2-4x-*`, `sn-s1-w3-*`, `s-spr-s4-*`, `ge-mip-done`, `a-quad-w1to4-*`, `s-s1-w1to8-*` (2026-11-03), `a-quad-v16-w1to8-*`, `a-quad-v16-w8to1-*`, `a-quad-v8-w1to8-*`, `a-quad-u48-w1to4-*`, `a-quad-w4to1-*`, `an-quad-w1to4-*`, `a-quad-w1to4-bm1f8-*`, `s-s1-w8to1-*`, `s-s3-w1to8-*` (2026-11-03, `99a384bb`) | filtering within a level, the wait timings | MEASURED (`ge-mip`) |
  | `PSP-GE-SYNC-001` | `ge-list-sync-unknown-poll`, `ge-list-dequeue-unknown`, `ge-sync-invalid-mode`, `ge-list-sync-after-draw-wait`, `ge-list-sync-cancelled-poll`, `ge-list-sync-completed-wait`, `ge-list-sync-cancelled-wait`, `ge-list-sync-unknown-wait`, `ge-list-sync-stale-wait`, `ge-sync-quiesce`, `ge-sync-ids-done` | A completed list's peek and dequeue before any `sceGeDrawSync(0)`, `sceGeDrawSync(0)` after a reset, the wait timings (see [PSP-GE-SYNC-001 runs 2026-10-31](#psp-ge-sync-001-runs-2026-10-31)) | MEASURED (`ge-sync-ids`) |

  `ge-mip` (#1373): each cell is one display list of project-written command words (no game data) that draws
  into the 16x4 window x 16..31, y 8..11 of a 64x32 8888 buffer, sampling a 64x64 texture of eight levels, each
  one colour (red 32 x level, green 255 on even levels), so a pixel names the level it sampled or the two levels
  and the weight of a blend. The table and list builder are one block that `tests/native/hle_thread_selftest.c`
  carries byte for byte; `test_ge_mip_cells_match_psp` runs every cell through the software GE and compares its
  window digest with the PSP's. What the cells establish, for these exact states only:
  - *Level of detail in 1/16 levels.* Constant mode (TEXLEVEL 1) is the signed 4.4 bias (`c-*`); the unused
    mode 3 behaves the same (`m3-b2`, `m3-b0-4x`). Automatic mode (0) is log(footprint) + bias, the footprint
    being the larger axis's level-0 texels per pixel (`a-u4`, `a-v4`, `al-u3v2`). Slope mode (2) is
    16 + log(TEXLODSLOPE) - log(1/w) + bias, whatever the texture size (`s-*`, `s-s1-w2-4x`); a through-mode
    sprite has w = 1 (`s-spr-s4`).
  - *The logarithm* is the float's exponent and top four mantissa bits, log2(1 + m) taken as m: footprints of
    1.5, 3 and 6 texels give 0.5, 1.5 and 2.5 levels (`al-1x5`, `al-3x`, `al-6x`), and w = 3 gives 2 + 11/16
    (`s-s1-w3`), as log(1/3) = -27/16.
  - *Level choice.* With TEXFILTER bit 1 clear the level is (detail + 8) >> 4: one half rounds up (`c-b0f7`,
    `c-b0f8`). With it set the GE blends level detail >> 4 with the next by the weight detail & 15, each channel
    (c0 (16 - f) + c1 f) >> 4 (`cl-b0f1` .. `cl-b6ff`). A level of detail up to 0 is level 0 (`c-bm1`,
    `a-half`); TEXMODE's highest level clamps it with no blend (`cl-b7f8`, `c-max2-b4`, `cl-max2-b2f8`); without
    a mipmap filter the GE stays on level 0 (`c-nomip-b3`).
  - *Where w varies across a triangle* (`a-quad-w1to4`, `s-s1-w1to8`, and the nine cells added on 2026-11-03)
    the GE holds one level of detail per 4-pixel span of a row (x & ~3) and triangle, read at the span's
    second pixel, or at its first covered pixel when that lies further right; the strip's diagonal moves
    where each triangle's spans start, row by row. Automatic mode is log16(rho) - log16(q), two quantised
    logarithms, with rho the largest absolute screen gradient of `u * q` and `v * q` (the planes the triangle
    interpolates; `a-quad-v16-w1to8` and `a-quad-v8-w1to8` rule out using only the u-along-x and v-along-y
    terms) and q the 1/w at the reference pixel; the slope mode reads the same q (`s-s1-w8to1`,
    `s-s3-w1to8`), and the bias is added after both logarithms (`a-quad-w1to4-bm1f8`). The 2026-11-03 run
    (pspver 6.6.0, boot 111, `99a384bb`, 330 records and the done record, all PASS, acceptance-eligible)
    repeated the 57 earlier windows bit for bit; the software GE now reproduces all 66. These cells cannot
    tell whether an uncovered second pixel is still the reference, or whether the span grid follows the
    screen or the triangle: the quad never moves.

- **PSP-3000 single-case run of the `ge-overlap` probe on commit `fd9a23b5` (2026-11-06)**: system
  software 6.61, ARK-5.1.0 (owner); `pspver` 6.6.1 (`0x06060110`), the firmware declared to the runner. PSPLink
  3.2.1, operator-declared model PSP-3000, boot 130, game context (standalone PSPLink after one soft reset from
  the XMB). One launch of case 153 in `tests/fixtures/psp_oracle/probe_ge_sample.c` (`ge-overlap`) after the
  `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Both envelopes are acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence of 150 records and the done record (out0 150), all PASS; every one of the 30 lists reached GE
  idle. The raw envelopes and host0 logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-06, `fd9a23b5`) |
  | --- | --- | --- | --- |
  | `PSP-GE-OVERLAP-001` | `a-*`, `b-*`, `ab-1p-*`, `ab-np-*`, `ba-1p-*`, `aa-1p-*`, `abc-1p-*`, `abc-np-*`, `tab-1p-*`, `tab-np-*`, `ge-overlap-done` | the blend's rounding as a formula, other blend modes and factors, tests or depth between layers, the wait timings | MEASURED (`ge-overlap`) |

  `ge-overlap` (#2109): each cell is one display list of project-written command words (no game data) that draws
  through-mode, untextured, flat-coloured layers with blending (source alpha, one minus source alpha, add) into
  the 16x4 window x 16..31, y 8..11 of a 64x32 buffer holding a generated destination pattern: A over x 16..25
  (ABGR `0xa0f808f8`), B over x 22..31 (`0x601010f0`) and C over x 19..28 (`0x8080f010`), each over all four rows.
  `-1p` cells draw every layer with one PRIM command, `-np` cells with one PRIM per layer. Every cell runs in
  8888, in 5650 with the PSP SDK's default dither matrix (`-565d`) and in 5650 without dithering (`-565`). What
  the cells establish, for these exact states only:
  - *A blended primitive reads what an earlier primitive of the same PRIM command wrote.* In all three formats A
    then B in one PRIM gives the same 64 pixels as A and B in two PRIM commands (`ab-1p-*`, `ab-np-*`), and A, B
    and C in one PRIM the same as in three (`abc-1p-*`, `abc-np-*`). None of the 16 overlap pixels of `ab-1p-*`
    (x 22..25), in any format, equals B blended over the original destination (`b-*`), which is what a primitive
    reading the destination as it was before the PRIM would store.
  - *Draw order is kept.* B then A in one PRIM (`ba-1p-*`) differs from A then B in all 16 overlap pixels in
    every format, and A drawn twice in one PRIM (`aa-1p-*`) differs from A once (`a-*`) in all 40 pixels A
    covers.
  - *Triangle pairs.* A two-triangle quad at integer through-mode coordinates stores the same pixels as the
    sprite over the same rectangle, in one PRIM and in two (`tab-1p-*` against `ab-1p-*`, `tab-np-*` against
    `ab-np-*`), so the shared diagonal is drawn once.

- **PSP-3000 single-case runs of the `ge-light` and `ge-clut-mip` probes (2026-11-06)**: system software
  6.61, ARK-5.1.0 (owner); `pspver` 6.6.0, the firmware declared to the runner. PSPLink 3.2.1, operator-declared
  model PSP-3000, XMB context. `ge-light` (case 139) of `b55f6cd3` on boot 133 and `ge-clut-mip` (case 154) of
  `2795f150` on boot 134, each in `tests/fixtures/psp_oracle/probe_ge_sample.c` and each after the `transport-write`
  preflight (PSP-TRANSPORT-001 is not re-cited). All four envelopes are acceptance-eligible with 0 blockers:
  evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict golden
  sequence (`ge-light` 700 records and the done record, `ge-clut-mip` 94 and the done record), all PASS; every
  list reached GE idle. An earlier `ge-light` launch on boot 132 was not eligible (the runner's checkout was
  dirty) and gave the same normal and pixel records. The raw envelopes and host0 logs stay in the private
  campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-06) |
  | --- | --- | --- | --- |
  | `PSP-GE-LIGHT-001` | `k1-*`, `k2-*`, `k3p5-*`, `k8-*`, `k10-*`, `k16-*`, `k31-*`, `k64-*`, `k100-*`, `k128-*`, `s-*`, `d-*`, `ge-light-done` (`b55f6cd3`, boot 133) | the power function's formula, other light types, colours or several lights, the wait timings | MEASURED (`ge-light`) |
  | `PSP-GE-MIP-002` | `t8-off-*`, `t8-on-*`, `t8-on-b40-*`, `t4-off-*`, `t4-on-*`, `t4-on-small-*`, `c16-t4-on-*`, `c16-t8-on-*`, `t4-on-csa1-*`, `t8-on-mask1f-*`, `t16-on-*`, `cap32-csa16-b20-*`, `cap32-csa16-b40-*`, `cap16-csa16-b20-*`, `ge-clut-mip-done` (`2795f150`, boot 134) | T32 textures, whether the per-level offset comes before or after the index mask, the CLUT index shift, computed levels, linear mip filtering, what a 0x40-block load does, the wait timings | MEASURED (`ge-clut-mip`) |

  `ge-light` (#1732): per specular coefficient k, one flat-shaded quad per pixel of a 16x17 window, lit by one
  directional light along (0, 0, 1), with the normal's z spread over 0..1; family s uses light component 1 and
  white specular colours, family d component 2 and white diffuse colours. What the cells establish, for these
  exact states only:
  - *The two families agree.* Every pixel has R = G = B and alpha 0, and s and d give the same pixel for every
    normal and every k.
  - *k = 1 is exact.* Each of the 272 pixels is round(255 z).
  - *k >= 2 is an approximation.* The pixel never decreases as z rises, is at most 0.5 above 255 z^k (computed
    on the host in double precision) and up to 16 (k 2) to 30 (k 128) below it, so the GE does not compute a
    correctly rounded power. The formula comes from a public PSP recording, pspautotests
    `gpu/lighting/specular`: exp2(k log2 z), with log2 and exp2 each a straight line between powers of two,
    and k cut to the top 4 bits of its mantissa. `ge_light_pow` in `src/rt/ge.c` computes it. It gives all 32
    recorded values, in their steps of four. The cut is stated by the recording's source; its values do not tell
    a cut k from an uncut one, and every k of `ge-light` fits in 4 bits, so no recorded value shows it. Against
    these cells it is up to 16 (k 2) to 28 (k 128) below and, at k 3.5, up to 1.6 above, so a unit or two of
    the PSP's rounding is still unexplained.

  `ge-clut-mip` (#2031): a four-level indexed texture whose level-L texel in column x holds index
  base + 4 L + (x & 3), drawn at a constant level, through a CLUT whose entry k names k and the load it came
  from. With t the texel index:
  - *TEXMODE bit 8 clear:* every level reads entry t.
  - *Bit 8 set:* a T4 level reads t + 16 L, in an 8888 and a 4444 CLUT; a T8 level reads t + 256 L wrapped in
    CLUT RAM, which holds 512 4444 entries (level 2 reads t) or 256 8888 entries (every level reads t); T16
    reads t. The start offset (CLUTFORMAT bits 16-20) adds to the per-level offset, and a level past a
    16-entry load reads what an earlier load left in CLUT RAM.
  - *Unexplained:* a LOADCLUT of 0x40 blocks leaves every pixel a grey ramp (`0x00d6d6d6` to `0x00d9d9d9`) that
    matches neither table.
  - Pixel x of level L reads texel x >> L, as `ge-mip` measured.
  - *Unmeasured:* T32 textures, and whether the per-level offset is added before or after the index mask
    (every index the cells mask is below the offset). The software sampler (`clut_index` in `src/rt/ge.c`)
    reads t at every level of a T32 texture, as for T16, and adds the offset after the mask.

- **PSP-3000 single-case run of `safe-scalar` (2026-11-17 UTC)**: one PSP-3000, XMB context, one launch on its
  own boot (boot 221) after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Firmware
  identity: console PSP-3000 (operator-recorded label); system software 6.61 (operator-declared, as in the
  2026-11-11 entry below); PSPLink `pspver` printed `0x06060010` ("6.6.0") in the XMB context on this boot, before
  and after the launch, which the runner records as 6.6.0; custom firmware ARK-5, version 5.2.0
  (operator-declared, not read by a tool); PSPLink v3.2.1 as its `ver` command printed. `safe-scalar` (case 141,
  `tests/fixtures/psp_oracle/probe_kernel_semantics.c`) at `86279e852`, 49 records and the done record. Both
  envelopes of the runner's report (`transport-write` and `safe-scalar`) are acceptance-eligible with 0 blockers
  (evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, teardown check PASS,
  the runner's state `READY` with no terminal reason), every record is PASS with no SKIP, the stream ends
  COMPLETE PASS, and the PSP answered as qualified on boot 221 before the launch and at two requalifications after
  it. The stream's own meta line gives the model and firmware as unknown and a zero binary digest, as every probe
  does; the envelope adds the operator-recorded model, the firmware the runner read and the staged PRX digest
  (binary binding `PLACEHOLDER`, device identity `PARTIAL`, 0 identity blockers).

  What this record rests on, and what it lacks: the private host wrapper that starts the runner and arms the
  console's watchdog printed no verdict for this launch. After the runner had written its report, the wrapper's
  own post-run device-state attestation was refused, because the USBHostFS link had lost sync and no fresh
  heartbeat arrived; the wrapper exited without its report, so the runner's exit code was not printed. The record
  rests on the runner's report, the complete host0 stream (its records equal the envelope's) and the two later
  requalifications on the same boot. `tools/psp_oracle/oracle_matrix.py` would not have named a launch `ACCEPTED`
  whose probe command exited non-zero; this was a single launch outside the matrix. The raw envelope and host0
  log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-17) |
  | --- | --- | --- | --- |
  | `PSP-SAFE-SCALAR-001` | the 49 rows of the table below and `safe-scalar-done` (boot 221) | any other date, list class, pool shape, partition or context; any address (the stream records only differences) | MEASURED: 49 records and the done record, all PASS |

  The records, as the runner's strict parser reads them from the envelope (`tools/psp_oracle/parse_golden.py`,
  `SAFE_SCALAR_ROWS`, gives each row's word count; a word of `0xa5a5a5a5` is the probe's preset, left unwritten):

  | Case id | Status | Result | Output words (out0 onward) |
  | --- | --- | --- | --- |
  | `rtc-valid-day-0` | PASS | `0xfffffffd` | `0x000007e8` `0x00000001` `0x00000000` `0x00000000` |
  | `rtc-valid-feb-29-2023` | PASS | `0xfffffffd` | `0x000007e7` `0x00000002` `0x0000001d` `0x00000000` |
  | `rtc-valid-feb-29-1900` | PASS | `0xfffffffd` | `0x0000076c` `0x00000002` `0x0000001d` `0x00000000` |
  | `rtc-valid-feb-30-2024` | PASS | `0xfffffffd` | `0x000007e8` `0x00000002` `0x0000001e` `0x00000000` |
  | `rtc-valid-feb-31-2024` | PASS | `0xfffffffd` | `0x000007e8` `0x00000002` `0x0000001f` `0x00000000` |
  | `rtc-valid-apr-31-2024` | PASS | `0xfffffffd` | `0x000007e8` `0x00000004` `0x0000001f` `0x00000000` |
  | `rtc-valid-day-0-hour-24` | PASS | `0xfffffffd` | `0x000007e8` `0x00000001` `0x00000000` `0x00000018` |
  | `rtc-dow-month-0` | PASS | `0x00000006` | `0x000007ea` `0x00000000` `0x00000001` |
  | `rtc-dow-month-13` | PASS | `0x00000005` | `0x000007ea` `0x0000000d` `0x00000001` |
  | `rtc-dow-month-13-again` | PASS | `0x00000005` | `0x000007ea` `0x0000000d` `0x00000001` |
  | `rtc-dow-month-14` | PASS | `0x00000001` | `0x000007ea` `0x0000000e` `0x0000000f` |
  | `rtc-dow-month-24` | PASS | `0x00000006` | `0x000007ea` `0x00000018` `0x00000001` |
  | `rtc-dow-year-0` | PASS | `0x00000000` | `0x00000000` `0x00000001` `0x00000001` |
  | `rtc-dow-year-10000` | PASS | `0x00000006` | `0x00002710` `0x00000001` `0x00000001` |
  | `rtc-dow-day-1000001` | PASS | `0x00000005` | `0x000007ea` `0x00000001` `0x000f4241` |
  | `rtc-dow-day-max` | PASS | `0x00000000` | `0x000007ea` `0x00000001` `0x7fffffff` |
  | `rtc-time-1969` | PASS | `0x800001fe` | `0x00000000` `0xa5a5a5a5` |
  | `rtc-time-1601` | PASS | `0x800001fe` | `0x00000000` `0xa5a5a5a5` |
  | `rtc-time-2106-past` | PASS | `0x800001fe` | `0x7fffffff` `0xa5a5a5a5` |
  | `rtc-time-9999` | PASS | `0x800001fe` | `0x7fffffff` `0xa5a5a5a5` |
  | `rtc-time-month-0` | PASS | `0x00000000` | `0x659dde00` `0xa5a5a5a5` |
  | `rtc-time-month-13` | PASS | `0x00000000` | `0x674ba700` `0xa5a5a5a5` |
  | `rtc-time-day-0` | PASS | `0x00000000` | `0x6590af00` `0xa5a5a5a5` |
  | `rtc-time-day-32` | PASS | `0x00000000` | `0x65badf00` `0xa5a5a5a5` |
  | `rtc-time-feb-30` | PASS | `0x00000000` | `0x65e11a80` `0xa5a5a5a5` |
  | `rtc-time-hour-24` | PASS | `0x00000000` | `0x65935200` `0xa5a5a5a5` |
  | `rtc-time-second-60` | PASS | `0x00000000` | `0x659200bc` `0xa5a5a5a5` |
  | `rtc-addyears-y10000-plus-0` | PASS | `0x00000000` | `0xa5a5a5a5` `0xa5a5a5a5` `0x00000000` |
  | `rtc-addyears-y10000-plus-1` | PASS | `0x00000000` | `0xa5a5a5a5` `0xa5a5a5a5` `0x00000001` |
  | `rtc-addyears-y10000-minus-1` | PASS | `0x00000000` | `0x3f8b4000` `0x0460e75d` `0xffffffff` |
  | `rtc-addyears-y10001-minus-2` | PASS | `0x00000000` | `0x3f8b4000` `0x0460e75d` `0xfffffffe` |
  | `tmid-9-list` | PASS | `0x00000000` | `0x00000000` `0x00000000` |
  | `tmid-10-list` | PASS | `0x00000000` | `0x00000000` `0x00000000` |
  | `tls-fragmentation` | PASS | `0x00000000` | `0x0008b600` |
  | `tls-brackets` | PASS | `0x00000000` | `0x00000001` `0x00000001` `0x016ff200` `0x00000000` `0x00000000` `0x00000200` `0x00000100` |
  | `tls-create-normal` | PASS | `0x00000001` | `0x00000400` `0x00000400` |
  | `tls-place-normal` | PASS | `0x00000000` | `0x00000001` `0x00000001` `0x00000500` `0x00000100` `0x00000000` `0x00000000` |
  | `tls-addr-normal` | PASS | `0x00000000` | `0x00000001` `0x00000100` `0x016ff100` `0x00000000` `0x00000001` `0xa5a5a5a5` |
  | `tls-status-normal` | PASS | `0x00000000` | `0x0000003c` `0x00000000` `0x00000000` `0x00000100` `0x00000004` `0x00000003` `0x00000000` `0xa5a5a5a5` |
  | `tls-create-high` | PASS | `0x00000001` | `0x00000400` `0x00000000` |
  | `tls-place-high` | PASS | `0x00000000` | `0x00000001` `0x00000001` `0x00000500` `0x00000500` `0x00000000` `0x00000000` |
  | `tls-addr-high` | PASS | `0x00000000` | `0x00000001` `0x016fee00` `0x00000400` `0x00000000` `0x00000001` `0x016fed00` |
  | `tls-status-high` | PASS | `0x00000000` | `0x0000003c` `0x00004000` `0x00000001` `0x00000100` `0x00000004` `0x00000003` `0x00000000` `0xa5a5a5a5` |
  | `tls-create-high-2` | PASS | `0x00000001` | `0x00000400` `0x00000000` |
  | `tls-addr-high-2` | PASS | `0x00000000` | `0x00000001` `0x016fea00` `0x00000800` `0x00000000` `0x00000001` `0xfffffc00` |
  | `tls-thread` | PASS | `0x00000000` | `0x00000001` `0x00000000` `0x00000100` `0x00000100` `0x00000000` `0x00000000` |
  | `tls-free` | PASS | `0x00000000` | `0x00000000` `0x00000000` `0x00000000` |
  | `tls-delete` | PASS | `0x00000000` | `0x00000000` `0x00000000` `0x00000000` |
  | `tls-cleanup` | PASS | `0x00000000` | `0x00000000` `0x00000000` `0x00000000` `0x00000000` |
  | `safe-scalar-done` | PASS | `0x00000000` | `0x00000031` |

  What the cells establish, for the exact arguments named (`0x800001fe` is the runtime's `RTC_INVALID_VALUE`):
  - *`sceRtcCheckValid`.* All seven dates return `0xfffffffd` (-3, the day): 2024-01-00, 2023-02-29, 1900-02-29,
    2024-02-30, 2024-02-31, 2024-04-31, and 2024-01-00 with an hour of 24, so the day is judged before the hour.
  - *`sceRtcGetDayOfWeek`* (0 is Sunday; arguments year, month, day). (2026, 0, 1) is 6; (2026, 13, 1) is 5, on
    both calls; (2026, 14, 15) is 1; (2026, 24, 1) is 6; (0, 1, 1) is 0; (10000, 1, 1) is 6; (2026, 1, 1000001)
    is 5; (2026, 1, `0x7fffffff`) is 0. Months 13 and 14 answer as 2027-01-01 and 2027-02-15 do, but month 0 does
    not answer as 2025-12-01 (a Monday) and month 24 does not answer as 2027-12-01 (a Wednesday). Year 10000 and
    day 1000001 answer as a linear carry does; day `0x7fffffff` does not (a linear carry gives 4).
  - *`sceRtcGetTime_t`.* The call writes one 32-bit word; the word after it is untouched in all eleven rows.
    1969-12-31 23:59:59 and 1601-01-01 00:00:00 return `0x800001fe` and write 0. 2106-02-07 06:28:16 (the first
    second past 32 bits) and 9999-12-31 23:59:59 return `0x800001fe` and write `0x7fffffff`. A date with one
    field out of range returns 0: 2024-00-10 writes `0x659dde00` (the seconds of 2024-01-10 00:00:00), 2024-13-01
    `0x674ba700` (2024-12-01), 2024-01-00 `0x6590af00` (2023-12-31), 2024-01-32 `0x65badf00` (2024-02-01),
    2024-02-30 `0x65e11a80` (2024-03-01), 2024-01-01 24:00:00 `0x65935200` (2024-01-02 00:00:00) and 2024-01-01
    00:00:60 `0x659200bc` (00:01:00). Where between 2038-01-19 03:14:08 and 2106-02-07 06:28:15 the refusal
    begins is not measured.
  - *`sceRtcTickAddYears`.* From the tick of 10000-01-01 00:00:00 (315537897600000000), adding 0 or 1 returns 0
    and leaves the destination unwritten; adding -1 returns 0 and writes `0x0460e75d3f8b4000`, the tick of
    9999-01-01 00:00:00. From the tick of 10001-01-01 00:00:00 (315569520000000000), adding -2 returns 0 and
    writes the same tick.
  - *`sceKernelGetThreadmanIdList`.* For type 9 (thread event handlers) and type 10 (alarms), with a 16-slot
    buffer and none of either class created by the probe, the call returns 0, stores a count of 0 and writes no
    slot.
  - *TLS pools* (partition 2, four `0x100`-byte blocks, NULL options; read as in
    [Reading the safe-scalar TLS rows](#reading-the-safe-scalar-tls-rows)). `tls-fragmentation` is `0x0008b600`,
    not 0: the free memory was several runs, so the `tls-addr-*` rows decide the placement and the `tls-place-*`
    rows are a cross-check, which agrees. Both `0x100` brackets were obtained, their heads `0x100`-aligned and
    `0x016ff200` apart; the total free size fell by `0x200` and the largest free block by `0x100`. The pool
    without the attribute was created (total free size down `0x400`): the main thread's block is `0x100` above
    the low bracket's head, directly after that bracket, and a fresh Low block then lands `0x500` above it, after
    the pool, while a fresh High block stays `0x100` below the high bracket. The pool with attribute `0x4000` was
    created (total free size down `0x400`): the main thread's block is `0x400` below the high bracket's head, so
    the `0x400`-byte pool lies directly below that bracket with the thread's block lowest in it, and a fresh High
    block then lands `0x500` below the bracket, below the pool, while a fresh Low block does not move. The second
    attribute `0x4000` pool lies `0x400` below the first (`0x800` below the bracket). A second call for the same
    thread returns the same address in each pool. The second thread's block is `0x100` above the main thread's
    in the pool without the attribute and in the first pool with it. `sceKernelReferTlsplStatus` reads a size
    word of `0x3c`, the attribute (0, then `0x4000`), index 0 then 1, block size `0x100`, 4 blocks, 3 free and 0
    waiting threads, and leaves the word after its 60 bytes untouched. Every free and delete returns 0, and the
    total and the largest free size end where they began.
- **PSP-3000 single-case run of `rtc-zero` (2026-12-31 UTC)**: one PSP-3000, system software 6.61, custom firmware
  ARK-5 5.3.1, PSPLink pspver 6.6.0, XMB context, boot 519, one launch on its own boot after the transport-write
  preflight, from clean committed `d5791322d5` (#6326). Eight records and the done record, all PASS, acceptance-eligible. The
  raw stream stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-31) |
  | --- | --- | --- | --- |
  | `PSP-RTC-ZERO-001` | the eight rows below and `rtc-zero-done` | any other date with a year, month or day of 0 | MEASURED |

  Every field a row does not name is 0. `0xa5a5a5a5` is the probe's preset, left unwritten.

  | Row | Call and date | Result | Words |
  | --- | --- | --- | --- |
  | `rtc-time-zero` | `sceRtcGetTime_t`, 0-0-0 | `0x800001fe` | `0x7fffffff` `0xa5a5a5a5` |
  | `rtc-time-zero-year` | `sceRtcGetTime_t`, 0-1-1 | `0x800001fe` | `0x7fffffff` `0xa5a5a5a5` |
  | `rtc-time-year-one` | `sceRtcGetTime_t`, 1-0-0 | `0x800001fe` | `0x7fffffff` `0xa5a5a5a5` |
  | `rtc-time-zero-hms` | `sceRtcGetTime_t`, 0-0-0 12:34:56 | `0x800001fe` | `0x7fffffff` `0xa5a5a5a5` |
  | `rtc-time64-zero` | `sceRtcGetTime64_t`, 0-0-0 | `0x00000000` | `0x2ec10a00` `0x0000009a` `0xa5a5a5a5` |
  | `rtc-tick-zero` | `sceRtcGetTick`, 0-0-0 | `0x800001fe` | `0xa5a5a5a5` `0xa5a5a5a5` `0xa5a5a5a5` |
  | `rtc-valid-zero` | `sceRtcCheckValid`, 0-0-0 | `0xffffffff` | none |
  | `rtc-dos-zero` | `sceRtcGetDosTime`, 0-0-0 | `0xffffffff` | `0x00000000` `0xa5a5a5a5` |

- **PSP-3000 single-case run of `partition-place` (2026-12-08)**: one PSP-3000, system software 6.61, through
  PSPLink, XMB context, one launch on boot 303. `partition-place` (case 200,
  `tests/fixtures/psp_oracle/probe_kernel_semantics.c`) at `d40719a76`: 20 records (19 rows and the done record),
  all PASS, and the console's exception print was clean. #3908: where `sceKernelAllocPartitionMemory` places each
  block type in the user partition (2), and what the aligned types do with their alignment. The raw host0 log
  stays in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-08) |
  | --- | --- | --- | --- |
  | `PSP-KERNEL-PARTITION-001` | the 19 rows of the table below and `partition-place-done` (boot 303) | any other partition, context or memory state; which block a PSP picks when free ranges are fragmented other than as below | MEASURED: 20 records, all PASS |

  PSP-3000 6.61 measurement (partition 2), by row in stream order:

  | Row | Cell | PSP result |
  | --- | --- | --- |
  | `pp-free-start` | free sizes before any block | `sceKernelMaxFreeMemSize` `0x1632300`, `sceKernelTotalFreeMemSize` `0x16bd900` |
  | `pp-low-pair` | Low, two `0x100` blocks | `0x0a0ef000`, then `0x0a0ef100` (bottom-up, packed) |
  | `pp-high-pair` | High, two `0x100` blocks | `0x0b7eed00`, then `0x0b7eec00` (top-down, packed); the free top is `0x0b7eee00` |
  | `pp-high-sizes` | High `0x101`, then High `0x1`, with the pair held | `0x0b7eea00` (a `0x200` slot), then `0x0b7ee900` |
  | `pp-high-sizes` | alone after every free: High `0x1000`, then High `0x10` | `0x0b7ede00`, then `0x0b7eed00` |
  | `pp-high-addr-arg` | High and Low `0x100` with a fifth argument of `0x1000` | each at the address it has without it: the argument is ignored |
  | `pp-low-aligned-10`, `pp-low-aligned-40`, `pp-low-aligned-100`, `pp-low-aligned-1000` | LowAligned `0x1000` (lowest free address `0x0a0ef000`) | `0x0a0ef000` (that address is already 4 KiB aligned, so these rows do not discriminate) |
  | `pp-low-aligned-10000` | LowAligned `0x1000`, alignment `0x10000` | `0x0a0f0000`: the lowest free address rounded up |
  | `pp-high-aligned-10`, `pp-high-aligned-40`, `pp-high-aligned-100` | HighAligned `0x1000` and `0x1100` (free top `0x0b7eee00`) | `0x0b7ede00` and `0x0b7edd00` |
  | `pp-high-aligned-1000` | HighAligned, alignment `0x1000` | `0x0b7ed000` for both sizes |
  | `pp-high-aligned-10000` | HighAligned, alignment `0x10000` | `0x0b7e0000`: (top - size) rounded down to the alignment |
  | `pp-low-aligned-gap` | Low `0x100` while a LowAligned `0x10000` block at `0x0a0f0000` is held | `0x0a0ef000`: the gap below it is used |
  | `pp-high-aligned-gap` | High `0x100` while a HighAligned block at `0x0b7e0000` is held | `0x0b7eed00` |
  | `pp-align-invalid` | LowAligned and HighAligned, alignment `0`, `3` or `0x60` | `0x800200e4` (both types) |
  | `pp-align-invalid` | LowAligned and HighAligned, alignment `0x1000000` | accepted |
  | `pp-free-end` | free sizes after every free | the same as `pp-free-start` |
  | `partition-place-done` | the done record | PASS |

  The rule for High: the address is the end of the highest free range that holds the block minus the size
  rounded up to 256 bytes.

  The runtime (`src/rt/hle_kernel_memory.c`, `h_AllocPartitionMemory`) placed High blocks bottom-up and ignored
  the alignment of types 3 and 4, accepting any; it now follows the rules above, and
  `tests/native/hle_thread_selftest.c` (`test_psp_measured_partition_place_20261208`) replays them relative to its
  own partition's top and lowest free address.

  Two rules the runtime follows are inferred, not measured, and this run is no evidence for them:
  - LowAligned with an alignment under `0x100` places the block on 256 bytes, as every Low block. The PSP's
    lowest free address was 4 KiB aligned, so the `0x10` to `0x1000` rows cannot tell.
  - A block with alignment `0x1000000` lies on 16 MiB. The PSP row records only that the call is accepted.

  `test_partition_place_inferred_rules` in the same file asserts them, each message marked inferred. Which free
  range a block takes when free memory is fragmented was inferred too; `partition-frag` and
  `partition-high-frag` (below) measured it.
- **PSP-3000 runs of `partition-frag` and `partition-high-frag` (2026-12-22 UTC)**: one PSP-3000, system software
  6.61, through PSPLink, XMB context (`pspver` reports 6.6.0 there), three launches of each case built from
  `e51849dfe`, one launch per boot after the `transport-write` preflight, each boot a Nakagawa Link restart:
  `partition-frag` (case 202) on boots 341, 343 and 345, `partition-high-frag` (case 203) on boots 342, 344 and 346. All six envelopes
  are acceptance-eligible with 0 blockers, and every record is PASS. Both cases are in
  `tests/fixtures/psp_oracle/probe_kernel_semantics.c`. #4050: which free range `sceKernelAllocPartitionMemory`
  takes in the user partition (2) when two or more hold the block. The raw host0 logs stay in the private run
  directory.

  Earlier launches on 2026-12-09 (boots 311, 312 and 313) are captured only and not cited. No completion contract
  was registered for either case then, so the runner classed boots 311 and 313 `UNQUALIFIED_CAPTURE`; that was their
  only blocker. Boot 312 made no request. Boots 311 and 313 chose ranges by the same rules. Boot 311 had the same
  ranges and gave the same addresses as boots 343 and 345 below. Boot 313's layout differs: T was `0x4b600` bytes and
  the hole could not hold the request at `0x10000`, so that block lay in the rest of the largest range; on 2026-12-22
  T was `0x41600` bytes and the hole holds it.

  Three further sittings on 2026-12-22 stopped before any launch and gave no data: one could not prove its restart
  (the PSPLINK module id had not changed), one timed out on a check on the PC, and one found no fresh Nakagawa Link
  heartbeat.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-22) |
  | --- | --- | --- | --- |
  | `PSP-KERNEL-PARTITION-002` | `pf-free-start`, `pf-low-fit`, `pf-low-aligned-skip`, `pf-free-end`, `partition-frag-done` | `pf-high-fit` and `pf-high-aligned-skip`, which made no request in any run: the partition already held a second free range above the largest, so their layout did not form | MEASURED: 7 records, all PASS, three times |
  | `PSP-KERNEL-PARTITION-003` | `pf3-free-start`, `pf3-layout`, `pf3-high-fit`, `pf3-high-aligned-skip`, `pf3-free-end`, `partition-high-frag-done` | none | MEASURED: 6 records, all PASS, three times |

  The free layout can differ between boots, so the tables give the values per boot; the ranges chosen follow the same
  rules every time.

  `partition-frag`, `0x90000` bytes a request. In `pf-low-fit` the lower range is the larger. In
  `pf-low-aligned-skip` the lower range holds the block only unaligned at `0x10000`:

  | Boot | `pf-low-fit` free ranges | Low, LowAligned `0x100` | LowAligned `0x10000` | `pf-low-aligned-skip` free ranges | LowAligned `0x10000` | then Low |
  | --- | --- | --- | --- | --- | --- | --- |
  | 341 | `[0x0a0ef100, 0x0a1af100)`, `[0x0a1b0100, 0x0a250100)` | `0x0a0ef100` | `0x0a0f0000` | `[0x0a0f8000, 0x0a18f000)`, `[0x0a190000, 0x0a250000)` | `0x0a190000` | `0x0a0f8000` |
  | 343 | `[0x0a0ef300, 0x0a1af300)`, `[0x0a1b0300, 0x0a250300)` | `0x0a0ef300` | `0x0a0f0000` | `[0x0a0f8000, 0x0a18f000)`, `[0x0a190000, 0x0a250000)` | `0x0a190000` | `0x0a0f8000` |
  | 345 | `[0x0a0ef300, 0x0a1af300)`, `[0x0a1b0300, 0x0a250300)` | `0x0a0ef300` | `0x0a0f0000` | `[0x0a0f8000, 0x0a18f000)`, `[0x0a190000, 0x0a250000)` | `0x0a190000` | `0x0a0f8000` |

  `partition-high-frag`, `pf3-high-fit`. The largest range is "main". T is the largest range above it. The only
  other free memory above main is `0x40000` bytes, too little for the request. The hole is cut at main's top, is
  `0x100` bytes smaller than T, and is the best fit:

  | Boot | Main | T | Hole | Request | High, HighAligned `0x100` | HighAligned `0x10000` |
  | --- | --- | --- | --- | --- | --- | --- |
  | 342 | `[0x0a0eed00, 0x0b721300)` | `[0x0b723800, 0x0b764e00)` | `[0x0b6dfe00, 0x0b721300)` | `0x40b00` | `0x0b724300` | `0x0b6e0000` (hole) |
  | 344 | `[0x0a0eee00, 0x0b721100)` | `[0x0b723800, 0x0b764e00)` | `[0x0b6dfc00, 0x0b721100)` | `0x40b00` | `0x0b724300` | `0x0b6e0000` (hole) |
  | 346 | `[0x0a0eec00, 0x0b721200)` | `[0x0b723800, 0x0b764e00)` | `[0x0b6dfd00, 0x0b721200)` | `0x40b00` | `0x0b724300` | `0x0b6e0000` (hole) |

  `pf3-high-aligned-skip`, with T and main free. The first alignment is the smallest at which T cannot hold the
  request:

  | Boot | Request | HighAligned, T cannot hold it | HighAligned, T can | High |
  | --- | --- | --- | --- | --- |
  | 342 | `0x40100` | `0x8000`: `0x0b6e0000` | `0x4000`: `0x0b724000` | `0x0b724d00` |
  | 344 | `0x40100` | `0x8000`: `0x0b6e0000` | `0x4000`: `0x0b724000` | `0x0b724d00` |
  | 346 | `0x40100` | `0x8000`: `0x0b6e0000` | `0x4000`: `0x0b724000` | `0x0b724d00` |

  The free sizes were the same before and after every run.

  The rules: Low and LowAligned take the first free range in address order that holds the block at the
  alignment asked, High and HighAligned the highest; neither picks the best fit, and a range that holds the
  block only unaligned is passed over. Inside the range taken, the block lies as `partition-place` measured.
  The runtime already placed blocks this way; `test_psp_measured_partition_frag` in
  `tests/native/hle_thread_selftest.c` replays the rows in the runtime's own partition, and the cells of
  `test_partition_place_inferred_rules` that these rows cover now cite them.
- **PSP-3000 single-case runs of `ge-exact-blend`, `ge-exact-texfunc` and `ge-exact-rest` (2026-12-26 UTC)**: one PSP-3000,
  through PSPLink, game context, one launch each on boots 394, 396 and 398, commit `11784b9a4a3b` (cases 270, 271 and 1272,
  `tests/fixtures/psp_oracle/probe_ge_sample.c`). 68, 69 and 1110 records with the done record, all PASS, all three
  acceptance-eligible, and the console clean after each. #2808: the exact pixel arithmetic of the GE. The raw logs stay in the
  private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-GE-EXACT-001` | `s-*`, `d-*`, `eq-*`, `mix-*`, `ge-exact-blend-done` (boot 394) | the times of the lists; every factor pair together | MEASURED: 67 of 67 rules, no pixel differs |
  | `PSP-GE-EXACT-002` | `tf-*`, `ta-*`, `dec-*`, `env-*`, `tx-*`, `vc-*`, `ge-exact-texfunc-done` (boot 396) | the times of the lists | MEASURED: 68 of 68 rules, no pixel differs |
  | `PSP-GE-EXACT-006` | `conv-*`, `dith-*`, `dbl-*`, `t565-*`, `t5551-*`, `t4444-*`, `lin-*`, `quad-*`, `sweep*`, `edge*`, `fog-*`, `fogs-*`, `gour*`, `persp*`, `ge-exact-rest-done` (boot 398) | the times of the lists | MEASURED: 87 of 95 rules without a different pixel; the 8 `quad-*` rules differ (#6099); the raw cells as below |

  *What was compared.* A compared cell is one 256x256 picture that holds every pair of two 8-bit inputs of a rule, 65,536 pixels.
  The PSP itself compares each pixel with the rule that `src/rt/ge.c`, the software renderer, used at that commit, written again in
  the probe, and records the number of different pixels and a digest. 230 rules were compared, 222 are equal in every pixel:

  | Family | Rules | Exactly this |
  | --- | --- | --- |
  | Blend factors | 34 | 8888 target. Each of the 16 source and 16 destination factors with the other term times FIX 0, every source value or alpha against every destination value or alpha; a FIX of 0 to 255 on either side. The probe feeds DST_COLOR, SRC_ALPHA and DST_ALPHA the same value, so it does not tell a wrong input from the right one; PSP-GE-RASTER-001's `b-*` does |
  | Blend equations | 33 | 8888 target. Equations 0 to 7 with both FIX 255, and add, subtract, reverse subtract with SRC_ALPHA and 1 - SRC_ALPHA, add with the doubled source alphas and with the destination alphas, each at alphas 1, 64, 127, 128 and 254 |
  | Texture functions | 60 | 8888 texture and target. Functions 0 to 7, RGB and RGBA, colour doubling on and off, at one texel alpha and one vertex alpha; the alpha result of functions 0 to 4; decal at every texel alpha for four texel colours; blend with four more environment colours |
  | 16-bit texels and vertex colours | 8 | Every 5650, 5551 and 4444 texel, nearest, on an 8888 target, and the alpha of the last two; 256 vertex colours of each of the three formats |
  | 16-bit targets | 67 | Every 8-bit value stored as 5650, 5551, 4444 and 8888 without dither and under three dither matrices, one with every entry from -8 to 7; 45 blends over every 5650, 5551 or 4444 channel value (five equations, source, destination and doubled destination alphas, colours, FIX); six blends followed by a dither |
  | Fog | 4 | Every colour at every fog value, for four fog colours, 8888 |
  | Bilinear, one direction | 16 | 8888: every pair of texels at each of the 16 weights |
  | Bilinear, both directions | 8 | All 256 weight pairs over random texels, two pictures each in 8888, 4444, 5551 and 5650. **Differ**: 42,556 to 42,958 of 65,536 pixels, each channel by at most 1, and the PSP is never the brighter one |

  *Bilinear in both directions* (`quad-*`). A PSP cuts twice: `top = (a (16 - fx) + b fx) >> 4` for the upper pair of texels, `bottom` for
  the lower pair alike, then `(top (16 - fy) + bottom fy) >> 4`. `ge.c` cut once, after the sum of all four. With the PSP's rule the eight
  digests are the PSP's, so every pixel is explained: `664cca5f61f375c6`, `628390c4267ae92b` (8888), `b59c228d569836f7`, `14abe07fe83d34d2`
  (4444), `4797ff069fc79864`, `1aacdc325101d2cd` (5551), `5e1158ca4bb0e3a1`, `c3a2ed0db8093ae3` (5650).

  *Raw cells.* No rule was claimed for these; the pixels were compared afterwards.

  | Cells | PSP result | `ge.c` at the commit |
  | --- | --- | --- |
  | `sweep-*`, `sweep-rep-*` | the bilinear weight is the fraction at the pixel's centre in 1/16, cut; a sprite equals a strip, and backwards is the mirror image | equal in all 12 cells |
  | `edge-*`, `edge-rep-*` | nearest changes texel exactly on the edge: the centres 1/8192 of a texel on either side of it already differ | equal in all 12 |
  | `fogs-*` | the fog value is cut, not rounded | equal in all 4 |
  | `gour-span` | a smooth colour is the exact value at the pixel's centre, cut; where that value is a whole number or just above one the PSP can be 1 lower: 91 channel values in 83 pixels of the eight spans, none in the 256 pixels wide one | the exact value: those 91 are 1 higher |
  | `gour-tri0`, `gour-tri1` | the 1,567 pixels whose centre lies inside; the exact value, cut, but 1 lower in 111 channel values, the same 111 in both pictures. All of them lie less than 0.042 above a whole number; 83 other values lie that close and are not lower. The order of the corners changes nothing | the same pixels; those 111 are 1 higher |
  | `gourw` | with w from 1 to 4 along the span a colour runs evenly over the screen: no perspective | equal |
  | `persp0` | the texel at the exact perspective place, all 4,096 pixels | equal |
  | `persp1` (four different w) | the same, but one texel less in u at 501 pixels and in v at 526, 904 pixels in all | the exact place: 1 higher there |

  *The steps behind `gour-*` and `persp1`,* worked out afterwards from the raw pixels alone. A colour starts at the triangle's leftmost
  corner and takes one step per pixel across and down, each rounded down to 1/1024, and the sum is cut: that gives every pixel of
  `gour-span` and `gour-tri*`. In perspective u/w, v/w and 1/w are held in 15 bits, counted from the top bit of the largest corner, with
  steps 11 bits finer, and the corner with w 3 lies a sixteenth of a pixel nearer to the viewport's centre in x and y. That gives all of
  `persp0` and `persp1` but for 12 of its 8,192 texel numbers, one texel off, for which no rule is known. Three corners, or eight in
  `persp*`, don't show where the rule ends: the leftmost corner of `gour-tri*` is its upper one too, and w differs by at most 4 times.
  `ge-exact-steps` goes on from there (`PSP-GE-EXACT-007`).

  *What this does not say.*

  - **The Vulkan renderer was not part of the comparison.** What ties it to `ge.c` or to a PSP is in `gpu-coherence-selftest` (render scale 1):
    `blend-parity-shader` holds 582 combinations of the blend that runs in the shader (every 16-bit target, dithered blends, factors that
    fixed-function blending lacks) equal to `ge.c`; `blend-parity-ff` holds the 386 fixed-function ones only within 2 per channel; `psp-raster` compares
    PSP-GE-RASTER-001's cells with the PSP directly, 20 of them within 2. The texture functions of an ordinary draw run in floating point there and
    are not held exact by any case; under the color test they are whole numbers and exact (`color-test`).
  - No test in this tree draws these cells through `ge.c`. That it gives the digests was checked by running the probe's own lists on it at the
    commit of the run. The probe's expected values keep the single cut for `quad-*`, so a run after #6099 reports the same 8 differences.
  - One console, one launch each. Clear mode, alpha, colour, depth and stencil tests, logic operations, write masks and antialiasing were off.
    Not covered: blending with both factors free at once, texture alphas other than the ones named in `tf-*`, CLUT, DXT and swizzled
    textures, bilinear between mip levels, a secondary colour, lit colours, fog in a 16-bit target, fog across a primitive, and depth.
- **PSP-3000 single-case run of `ge-transfer-mirror` (2026-12-09 UTC)**: one PSP-3000, system software 6.61,
  through PSPLink, game context (`pspver` `0x06060110`, "6.6.1", as that context prints it), one launch on boot 314.
  `ge-transfer-mirror` (case 201, `tests/fixtures/psp_oracle/probe_ge_sample.c`) at `beabf427d`: 14 records (13
  rows and the done record), all PASS, and the console's exception print was clean. #3578: where a GE block
  transfer reads and writes when its rectangle runs through the `0x04200000` or `0x04600000` VRAM view or crosses
  `0x04200000` or `0x04400000`. The raw host0 log stays in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-09) |
  | --- | --- | --- | --- |
  | `PSP-GE-XFER-MIRROR-001` | the 13 rows of the table below and `ge-transfer-mirror-done` (boot 314) | 16-bit transfers, non-zero positions, other strides and shapes, the XMB context | MEASURED: 14 records, all PSP-visible counts as below |

  PSP-3000 6.61 measurement, by row in stream order. "CPU place" is the physical VRAM byte a CPU access to the
  word's guest address uses (`PSP-VRAM-MIRROR-001`); in the plain views it is also the linear place.

  | Row | Cell | PSP result |
  | --- | --- | --- |
  | `ctl-enq-empty` | a list of FINISH and END only | queued, idle in 56 µs |
  | `ctl-enq-ram` | 64x4 RAM to RAM | 256 of 256 words copied |
  | `ctl-dst-plain`, `ctl-src-plain` | 64x4 at `0x04100000`, to and from VRAM | 256 of 256 words at the CPU place |
  | `dst-in-0420`, `src-in-0420` | 64x4 at stride 128 from `0x04201fc0` | 256 of 256 words at the CPU place (offset `^ 0x2040`), none at the linear place |
  | `dst-in-0460`, `src-in-0460` | 64x4 at stride 128 from `0x04601fc0` | 256 of 256 words at the CPU place, none at the linear place |
  | `dst-cross-0420`, `src-cross-0420` | 128x17 at stride 128 from `0x041fdf00` | the `0x840` plain words in place and the `0x40` words past `0x04200000` at offset `^ 0x2040`; nothing wrapped to `0x04000000` |
  | `dst-cross-0440`, `src-cross-0440` | 128x17 at stride 128 from `0x043fdf00` | the `0x840` words in the `0x04200000` view at its CPU place and the `0x40` words past `0x04400000` in place |
  | `gx-restore` | every 256-byte VRAM granule against its checksum before the first write | 0 differ; the GE idle |
  | `ge-transfer-mirror-done` | the done record | PASS |

  No cell found a missing, unexpected or duplicated word, or a changed granule outside its window. The runtime's
  `ge_block_transfer` copies such a rectangle row by row at the CPU place of each byte (#3474), which this run
  measures for the GE; `test_ge_block_transfer_vram_mirror` in `tests/native/hle_thread_selftest.c` asserts it.
  The 2026-12-08 attempts of earlier commits took an exception in the enqueue of their first transfer list:
  those lists wrote the texture registers `0xa0`, `0xa8`, `0xa1` and `0xa9` where the transfer registers
  `0xb2` to `0xb5` belong.
- **PSP-3000 run of `hle-net-args` (2026-12-29 UTC)**: one PSP-3000, WLAN switch on, game context, one launch on boot
  495, case 230 in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `0b1f13fec51a`. Complete and acceptance-eligible:
  25 records and the done record, all PASS. Nothing is sent, and every address is made up. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-HLE-NET-ARGS-001` | `netarg-switch-begin`, `netarg-load`, `netarg-ether-preinit`, `netarg-init`, `netarg-ether-0`, `netarg-ether-1`, `netarg-ether-2`, `netarg-ether-3`, `netarg-ether-4`, `netarg-ether-5`, `netarg-ether-6`, `netarg-ether-7`, `netarg-ether-8`, `netarg-ether-9`, `netarg-ntostr`, `netarg-before-init`, `netarg-initargs`, `netarg-ctl-init`, `netarg-handlers`, `netarg-delete`, `netarg-term-held`, `netarg-reinit`, `netarg-types`, `netarg-teardown`, `netarg-switch-end`, `hle-net-args-done` (boot 495) | the WLAN switch off; a second Init (pspautotests has `0x80410B07`); what a handler is told; the XMB context; another console | MEASURED: 25 records and the done record, all PASS |

  What it establishes (#6094) for the ad hoc control library:

  | Call | Answer |
  | --- | --- |
  | AddHandler, DelHandler, GetState before `sceNetAdhocctlInit`, and after Term | `0x80410B08`; Term itself 0 |
  | `sceNetAdhocctlInit`: a stack of 0xBFF bytes | `0x80410B13` |
  | the same: a priority of 0, 0x78 or 0x80; 0x0F and 0x70 are accepted | `0x80020193` |
  | the same: a product type of 3 or -1; 0, 1 and 2 are accepted | `0x80410B04` |
  | two of them wrong | the stack is checked first, then the type, then the priority |
  | AddHandler | the ids 0, 1, 2, 3, then `0x80410B12`; a NULL handler `0x80410B04`; a freed id is given again, the lowest first |
  | DelHandler of an id without a handler | `0x80410B06` |
  | Term with handlers left | 0, and they are gone after the next Init |

  The two text calls:

  - `sceNetEtherNtostr`, after `sceNetInit`, returns 0x11, the length of the text.
  - `sceNetEtherStrton`, before `sceNetInit` or after it, refuses nothing. For each of six bytes it takes two characters
    and skips the third, whatever it is. A digit counts 0 to 9, a letter its place in the alphabet from A = 10 on in
    either case, and any other character 9999999. The byte is the low byte of 16 x the first + the second, and the last
    value is returned whole: 0xAB for an address that ends in `ab`, 0x0A21FE6F when the text ends early, 0x098967FA for
    a `:` and an `a`.
- **PSP-3000 run of `hle-font-calls` (2026-12-29 UTC)**: one PSP-3000, game context, one launch on boot 499, case 250 in
  `tests/fixtures/psp_oracle/probe_hle_measure.c` at `0b1f13fec51a`. Complete and acceptance-eligible: 74 records and the
  done record, all PASS. The library is the one a game carries, from the maintainer's own copy; the fonts are the console's.
  The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-HLE-FONT-CALLS-001` | `font-*` (boot 499) | a glyph added in 4 bits a pixel; Korean letters of several parts; the shadow picture; a fault in the font file; another console | MEASURED: 74 records and the done record, all PASS |

  What it establishes (#6094, #6231). Sizes are what the library asks the program's allocator for.

  | Call | On the PSP |
  | --- | --- |
  | `sceFontNewLib` for `f` fonts | blocks of 0x4C, 0x4C n, 0x230 n and 0xBD0 bytes with n = min(f, 9); 0 fonts are accepted; the handle is the first block; a first allocation that fails gives 0 and `0x80460001` |
  | `sceFontDoneLib` | 0; frees the 4th, 2nd, 3rd and 1st block |
  | `sceFontOpen` | every open gives a handle of its own and takes one of the library's places, the same font again too. After as many opens as the library has fonts, 9 at most: `0x80460009`. Index 18 and -1: `0x80460003` |
  | its memory | mode 1 one block for the whole file (0x10E00 bytes for index 1), mode 0 nine blocks, from memory one of 0x0C bytes. The same font again in the same mode takes none: the handles share it, and the last one's close frees it |
  | `sceFontClose` of a closed font | 0, and frees nothing |
  | `sceFontGetFontInfo` | writes 0x105 bytes; at 0x54 the number of character pointers (324 for `ltn0`), at 0x58 0; the texts are filled up with zeros. For a font from memory all style numbers are 0 and only the first byte of each text is written. It still answers for a closed font |
  | `sceFontGetCharInfo` | writes 0x3C bytes; at 0x38 the shadow flags of the character's record: bits 48-49 << 5, bits 50-51 << 3, bits 52-54. Only 16 bits of the code count. The codes 0, 1 and 0x0A give zeros, 0x3042 and 0xFFFF the `_` |

  `sceFontGetCharGlyphImage`, 8 bits a pixel:

  - **The letter is added to what the buffer holds**, byte by byte, and stops at 255. Where the letter has no ink the
    buffer stays as it was. A buffer filled with 0x5A and rows that run into each other give this to the last byte.
  - The formats 0 and 2 draw; 1, 3 and 4 answer 0 and draw nothing.
  - A row is cut at the buffer's width, not at its bytes per line: with fewer bytes per line rows run into each other,
    and with 0 all of them are added on top of each other.
  - Half a pixel in x changes the picture, half a pixel in y does not. A width or height of 0 and a place outside the
    buffer draw nothing and answer 0.
- **PSP-3000 run of `hle-utility-args` (2026-12-29 UTC)**: one PSP-3000, game context, one launch on boot 501, case 232
  in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `0b1f13fec51a`. Complete and acceptance-eligible: 13 records
  and the done record, all PASS. A launch on boot 491 gave the same values; the link to the PC was lost after it, so it
  does not count. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-HLE-UTILITY-ARGS-001` | `utilarg-none-savedata`, `utilarg-none-msg`, `utilarg-none-osk`, `utilarg-none-netconf`, `utilarg-none-gamedata`, `utilarg-none-sharing`, `utilarg-size-savedata`, `utilarg-size-msg`, `utilarg-size-osk`, `utilarg-size-netconf`, `utilarg-size-gamedata`, `utilarg-size-sharing`, `utilarg-opened`, `hle-utility-args-done` (boot 501) | what a dialog that has run answers afterwards; a size that a dialog accepts; the XMB context; another console | MEASURED: 13 records and the done record, all PASS |

  What it establishes (#6094, #1386), for the savedata, message, keyboard, network, data install and game sharing
  dialogs alike: with no dialog started, GetStatus, Update and ShutdownStart answer `0x80110005`. InitStart with a
  parameter size of 0, 0x10, 0x804, 0x1000, 0x8000 or 0x10000 answers `0x80110004` and opens nothing; GetStatus and
  ShutdownStart after it still answer `0x80110005`.
- **PSP-3000 run of `hle-utility-busy` (2026-12-29 UTC)**: one PSP-3000, game context, one launch on boot 493, case 234
  in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `0b1f13fec51a`. Complete and acceptance-eligible: 25 records
  and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-HLE-UTILITY-BUSY-001` | `utilbusy-init-msg`, `utilbusy-init-osk`, `utilbusy-init-netconf`, `utilbusy-init-gamedata`, `utilbusy-init-sharing`, `utilbusy-init-savedata`, `utilbusy-running-msg`, `utilbusy-running-osk`, `utilbusy-running-netconf`, `utilbusy-running-gamedata`, `utilbusy-running-sharing`, `utilbusy-running-savedata`, `utilbusy-finished-msg`, `utilbusy-finished-osk`, `utilbusy-finished-netconf`, `utilbusy-finished-gamedata`, `utilbusy-finished-sharing`, `utilbusy-finished-savedata`, `utilbusy-after-msg`, `utilbusy-after-osk`, `utilbusy-after-netconf`, `utilbusy-after-gamedata`, `utilbusy-after-sharing`, `utilbusy-after-savedata`, `utilbusy-dialog`, `hle-utility-busy-done` (boot 493) | another dialog than savedata as the active one; an InitStart with a size that is accepted; Update and ShutdownStart of another dialog at status 1 and 2; the XMB context; another console | MEASURED: 25 records and the done record, all PASS |

  What it establishes (#6094, #1386), with a savedata dialog (GETSIZE of a save that does not exist) as the active one:

  | The savedata dialog's status | InitStart of any of the six, size 0x10 | The other five dialogs |
  | --- | --- | --- |
  | 1, 2 or 3 | `0x80110001`: the active dialog is checked before the size. Savedata's own InitStart was asked at 2 and 3 | GetStatus `0x80110005`; at status 3 Update and ShutdownStart too |
  | ended (0) | `0x80110004`, the size | GetStatus, Update and ShutdownStart `0x80110005` |

  No call changed the savedata dialog's status. Its own result was `0x80110327`, and it made no folder.
- **PSP-3000 run of `sas-effect` (2026-12-29 UTC)**: one PSP-3000, game context, one launch on boot 497, case 302 in
  `tests/fixtures/psp_oracle/probe.c` at `0b1f13fec51a`. Complete and acceptance-eligible: 505 records and the done
  record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-SAS-013` | `sas-effect-*` (boot 497) | whether `__sceSasRevParam` ends an effect that sounds; a grain other than 256; a change of type while the effect volume moves; the XMB context; another console | MEASURED: 505 records and the done record, all PASS |

  What it establishes (#3413, #6230). One set of rules, run over the calls of every cell, gives every sample of all 24
  cells, 16,384 frames each. It gives every hash of the 84 effect cells of `sas-rev` and `sas-rev-set` too.

  - **`__sceSasRevType`, `RevParam`, `RevEVOL`, `RevVON` and `__sceSasInit` only store.** The first `__sceSasCore` after
    any of them makes one step of each effect volume and of the wet switch: `x += (target - x) * 31 >> 5`, with volumes
    of 4096 and a wet switch of 32 for "on". Several calls before one grain make one step, and later grains none. With
    the type -1 all of them reach their targets at once.
  - **The effect volumes and the wet switch start at 0.**
  - **A second `__sceSasInit` of the same core sets the targets back:** type -1, volumes 0, wet off, dry on. What plays
    goes on until the next grain.
  - **A step of the effect volume is a slope:** over the first 32 frames of its grain the k-th pair of frames, counted
    from 0, gets `old + (new - old) * (k + 1) / 16` (`evol-later`). Whether the wet switch moves so too was not asked.
  - **`__sceSasRevParam` with a shorter delay leaves nothing of the old echo** (`param-later`: type 6, delay 64 to 32, four
    grains after the click). It doesn't tell whether the call ends the echo: with a shorter delay the new samples cover the
    old ones before they are heard. A longer or an equal delay was not asked.
  - **The sends of all voices are added without a cut to 16 bits**, and the effect takes `sum * wet / 128` of them. That
    keeps its fraction until the effect's own reflection has been added to it; only their sum is rounded down (asked with
    two voices, and with a send volume of 0x333).
  - **After `__sceSasSetOutputmode(1)` and an init in stereo** `__sceSasCore` still writes left and right in turn, with
    the reverb in them.
  - An odd send volume (0x333) follows the rule of `PSP-SAS-010`. A voice whose sample stays at 0x7000 sounds with
    28644 from its second sample on.
- **PSP-3000 run of `sas-end` (2026-12-28 UTC)**: one PSP-3000, game context, one launch on boot 468, case 235
  (`run_sas_end` in `tests/fixtures/psp_oracle/probe.c`) at `c935766ddc4f`. Complete and acceptance-eligible: 11
  records and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-SAS-011` | `sas-end-*` (boot 468) | other grains than 256 samples and other pitches; ATRAC3 and noise voices; what a call on voice 16 of a core of 16 does to the voice; the XMB context; another console | MEASURED: 11 records and the done record, all PASS |

  What it establishes (#6094): when `__sceSasGetEndFlag` changes. A bit reads 1 for a voice that does not play and 0
  for one that plays. Grain 256.

  - **Only a grain changes the flags.** Key-on, key-off, a new sound and a pause leave the word as the last grain set
    it. A voice that was just keyed on still reads as ended until the next `__sceSasCore`, also when it had ended
    before. After `__sceSasInit` the word is `0xffffffff`, for a core of 16 voices and of 1 voice too, and a grain
    leaves the bits above the core's voices at 1.
  - **A key-on and a key-off with no grain between** both answer 0. The next grain then leaves the flag at 1 and the
    height at 0: the voice never plays. A second key-off answers `0x80420016`, and so does a second key-on.
  - **A key-off and a key-on with no grain between, on a voice that plays,** both answer 0. The height reads
    `0x3ff00000` at once and the flag stays 0.
  - **A pause right after the key-on, before a grain,** loses the sound. The flag is 1 after the paused grain and
    still 1 after the resume and one more grain, and the height is 0 at the end. A key-off while it is paused answers
    `0x80420016`.
  - **A new PCM sound on a voice that plays** answers 0 and the flag stays 0 until the next grain, which sets it to 1.
    The voice needs a new key-on.
  - **`__sceSasCoreWithMix`** with a volume of `0x1001` answers `0x80420018` and does not count as a grain: the flag
    of the voice keyed on before stays 1. With `0x1000` it answers 0 and the flag is 0.
  - **A voice without a sound:** the first key-on answers 0 and the first key-off after it, with no grain between, 0.
    A second key-off answers `0x80420016`. After a key-on and one grain the flag is still 1, a key-off answers
    `0x80420016`, a key-on 0 and one more key-on `0x80420016`.
  - **A core of 16 voices** takes a key-on and a key-off of voice 16, the first one past its voices: both answer 0.

  The grain after which a sound that plays once reads as ended, and its last sample that is not 0, counted from 0:

  | VAG blocks (samples) | Grain | Last sample | PCM samples | Grain | Last sample |
  | --- | --- | --- | --- | --- | --- |
  | 1 (28) | 1 | 59 | 128 | 1 | 158 |
  | 7 (196) | 1 | 227 | 222 | 1 | 252 |
  | 8 (224) | 2 | 255 | 223 | 1 | 253 |
  | 9 (252) | 2 | 283 | 224 | 1 | 254 |
  | 10 (280) | 2 | 311 | 255 | 2 | 285 |
  | 17 (476) | 2 | 507 | 256 | 2 | 286 |
  | 18 (504) | 3 | 535 | 479 | 2 | 509 |
  | 19 (532) | 3 | 563 | 480 | 2 | 510 |

  - The last sample is 31 after the length for a VAG and 30 after it for PCM. So the two kinds differ by one sample.
  - A VAG and a PCM sound of 224 samples end differently: the VAG reads as ended after grain 2, though its last sample
    is the last one of grain 1, the PCM sound after grain 1.
  - *Interpretation:* the flag is set by the grain number `ceil((samples + k) / 256)`. These lengths allow k from 33
    to 36 for a VAG and from 2 to 32 for PCM, and no value for both.
- **PSP-3000 run of `hle-mpeg-csc16` (2026-12-29 UTC)**: one PSP-3000, game context, one launch on boot 503, case 305 in
  `tests/fixtures/psp_oracle/probe_hle_measure.c` at `d26834493747`. Complete and acceptance-eligible: 49 records and
  the done record, all PASS. The movie is the probe's own; most cells convert a pattern whose every place has a value of
  its own. The raw log and the pictures stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-MPEG-CSC16-001` | `csc16-*`, `hle-mpeg-csc16-done` (boot 503) | a movie of another size than 480x272 converted whole; a mode 2 buffer; another console | MEASURED: 49 records and the done record, all PASS |

  What it establishes (#302, #6217): where `sceMpegAvcCsc` puts the pixels of a 480x272 picture in the modes 0, 1 and 2
  (5650, 5551 and 4444), checked for every pixel of the picture. S is the frame width.

  | Range `{x, y, w, h}` | Pixel (px, py) of the range |
  | --- | --- |
  | h = 272, any w | plain rows: `py * S + px`. One starting at x 16, inside a column of 32 pixels, has a gap: its first 16 pixels are at 0, the rest of the row from pixel 32 on |
  | h < 272 | the picture is cut into columns 32 pixels wide, and a column that starts d pixels right of the range is written from pixel 2 d of the row on |

  - With h < 272 the columns are written one after the other, each over all its rows. A column that lies past the frame
    width runs into the next rows, and where two meet the one further right in the picture stays.
  - `{0, 16, 480, 256}` reads the picture from its first row: y selects no rows, as in 8888.
  - The colours are those of the 8888 conversion, cut off and not rounded. The alpha bits are 0. Pixels that no column
    covers keep what they held.
  - A direct `sceMpegAvcDecode` into the three formats gives plain rows of 480 pixels.

  `mr-x16` in `hle-mpeg-rest` shows the same for a range that starts inside a column and is lower than the picture.
- **PSP-3000 run of `hle-mpeg-rest` (2026-12-28 UTC)**: one PSP-3000, game context, one launch on boot 486, case 301
  in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `84033a47936f`. Complete and acceptance-eligible: 85 records
  and the done record, all PASS. The movie is the probe's own, the one of `hle-mpeg-ycbcr`. The raw log and the
  pictures stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-MPEG-REST-001` | `mr-load`, `mr-init`, `mr-memory`, `mr-open`, `mr-pcm-size`, `mr-pcm-regist`, `mr-data-regist`, `mr-pcm-empty`, `mr-data-empty`, `mr-au-empty`, `mr-fill`, `mr-pcm-none`, `mr-data-none`, `mr-au-1`, `mr-au-2`, `mr-pcm-unregist`, `mr-data-unregist`, `mr-skip-on`, `mr-skip-1`, `mr-skip-2`, `mr-skip-3`, `mr-skip-off`, `mr-shown-1`, `mr-shown-2`, `mr-mode-2`, `mr-mode-2-au`, `mr-mode-neg`, `mr-mode-neg-au`, `mr-mode-0`, `mr-mode-0-au`, `mr-flush-one`, `mr-one-1`, `mr-one-fill`, `mr-one-2`, `mr-one-3`, `mr-flush-all`, `mr-all-1`, `mr-all-fill`, `mr-all-2`, `mr-all-3`, `mr-close`, `mr-open-2`, `mr-init-1`, `mr-decode-1`, `mr-decode-2`, `mr-decode-3`, `mr-init-2`, `mr-copy`, `mr-copied`, `mr-copy-swapped`, `mr-swapped`, `mr-copy-same`, `mr-format-5650`, `mr-5650-whole`, `mr-w16`, `mr-w32`, `mr-w48`, `mr-w96`, `mr-w128`, `mr-w256`, `mr-x16`, `mr-x32`, `mr-y16`, `mr-fw480`, `mr-fw1024`, `mr-format-5551`, `mr-5551-whole`, `mr-format-4444`, `mr-4444-whole`, `mr-stop`, `mr-direct-first`, `mr-decode-5650`, `mr-direct-5650`, `mr-direct-5650-to`, `mr-decode-5551`, `mr-direct-5551`, `mr-direct-5551-to`, `mr-decode-4444`, `mr-direct-4444`, `mr-direct-4444-to`, `mr-decoder-flush`, `mr-direct-stop`, `mr-close-2`, `mr-finish`, `mr-unload`, `hle-mpeg-rest-done` (boot 486) | a movie that has PCM or data streams; a mode 2 buffer in a copy; which pixel of the picture each written one is; widths between 256 and 480; another console | MEASURED: 85 records and the done record, all PASS |

  What it establishes (#302):

  - **PCM and data streams.** `sceMpegQueryPcmEsSize` answers 0 and gives 320 for both sizes. Streams of the types 2
    (PCM) and 3 (data) can be registered and taken back on a movie that has none. `sceMpegGetPcmAu` and
    `sceMpegGetUserdataAu` then answer `0x80618001`, with an empty ring and with a full one, and leave the access unit
    and the attribute alone.
  - **`sceMpegChangeGetAuMode`** answers 0 for the modes 1 and 0, and `0x806101FE` for 2 and -1. No mode changed what
    `sceMpegGetAvcAu` gave: in mode 1 it handed out the pictures 2, 3 and 4 one after the other, each with attribute 1
    and its own size, as before and after. So mode 1 skips no picture in this call.
  - **`sceMpegFlushStream`** (one stream) and **`sceMpegFlushAllStream`** answer 0 and free the whole ring: 8 free
    packets became 32, and 19 became 32. Neither changes the words 1 to 3 of the ring's structure. `sceMpegGetAvcAu`
    answers `0x80618001` until the ring is filled again.
  - **After a flush the video goes on at a picture with a time stamp.** Picture 9 was the last one before the flush.
    The ring was filled from the next pack on, in the middle of a group of 15 pictures, and the next access unit was
    picture 45, the first of a group, with the time 225135. The pictures 10 to 44 were not given. After a jump to the
    start of a group it was that group's first picture, 30, with the time 180090. The later ones have the time -1.
  - **`sceMpegAvcCopyYCbCr(mpeg, to, from)`**: the first buffer is written, the second read. The copy has the
    picture's bytes from 128 on, and the size in the words 0 and 1 (17 and 30 macroblocks), and `sceMpegAvcCsc` shows
    the same picture from it (the checksum of `yc-csc-full`). With a source that `sceMpegAvcInitYCbCr` has just set
    up, whose two words are 0, it answers 0, sets the words of the target to 0 and copies no picture byte. A copy of a
    buffer onto itself answers 0 and changes nothing. `sceMpegAvcCsc` of a buffer whose two words are 0 answers
    `0x800001FE` and writes nothing.
  - **`sceMpegAvcDecodeFlush`** answers 0 and drops the picture that the decoder still holds: the
    `sceMpegAvcDecodeStop` after it reports 0 pictures, where a stop without the flush reports 1.
  - **`sceMpegAvcDecode` into 5650, 5551 and 4444** answers 0 and writes 480 x 272 pixels of two bytes in plain rows
    of 512.

  Where `sceMpegAvcCsc` puts the pixels of a 16-bit picture. Every call below answered 0.

  | Range `{x, y, w, h}` | Frame width | What is written in each row |
  | --- | --- | --- |
  | `{0, 0, 480, 272}` in 5650 | 512, 480, 1024 | 480 pixels in one piece |
  | `{0, 0, 480, 272}` in 5551 and 4444 | 512 | 480 pixels in one piece |
  | `{0, 0, 16, 64}`, `{0, 0, 32, 64}` | 512 | 16 and 32 pixels in one piece |
  | `{0, 0, 48, 64}` | 512 | 32 pixels at 0, 16 at 64 |
  | `{0, 0, 96, 64}` | 512 | 32 pixels at 0, 64 and 128 |
  | `{0, 0, 128, 64}`, `{0, 0, 256, 64}` | 512 | 4 and 8 pieces of 32 pixels, 64 apart; the last pixel is at 223 and 479 |
  | `{16, 0, 64, 64}` | 512 | 16 pixels at 0, 32 at 32, 16 at 96 |
  | `{32, 0, 64, 64}`, `{0, 16, 64, 64}` | 512 | 32 pixels at 0 and 64 |

  - The narrow ranges follow one rule: the range is cut where x is a multiple of 32, and a piece that starts d pixels
    right of the range's origin is put at 2 d. The rows are the frame width apart. The whole pictures do not follow
    it.
  - A y of 16 gives the same words as a y of 0 at the three places read that lie in the range: as in 8888, y selects
    no rows there.

  The records name the places that were written and the words at four of them. The run of `hle-mpeg-csc16` compared
  every pixel: a range as high as the picture lies in plain rows, a lower one in columns of 32 pixels.
- **PSP-3000 run of `hle-mpeg-lifecycle` (2026-12-28 UTC)**: one PSP-3000, game context, one launch on boot 470, case 260
  in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `c935766ddc4f`. Complete and acceptance-eligible: 26 records
  and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-HLE-MPEG-LIFECYCLE-001` | `ml-*`, `hle-mpeg-lifecycle-done` (boot 470) | a handle used between a refused Finish and its Delete; unloading an initialised library; the other modes' sizes; the XMB context; another console | MEASURED: 26 records and the done record, all PASS |

  What it establishes (#6094) for the game's movie library:

  | Call | Library never initialised, or finished | Initialised |
  | --- | --- | --- |
  | `sceMpegInit` | 0 | `0x80618005`, also with a handle there |
  | `sceMpegFinish` | `0x80618009` | 0; **with a handle that was not deleted `0x80618009`, and the library stays initialised** |
  | `sceMpegCreate` | `0x80618009`, the handle's word stays as it was | 0 |
  | `sceMpegRingbufferQueryMemSize(32)`, `sceMpegQueryMemSize(0)` | 0x10D00 and 0x10000 | the same |
  | `sceMpegRingbufferConstruct`, `sceMpegRingbufferDestruct` | 0 | 0 |

  Init and Finish can follow each other as often as the program likes.
- **PSP-3000 run of `ge-time-vertex` (2026-12-28 UTC)**: one PSP-3000, game context, one launch on boot 464, case 275
  in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `c935766ddc4f`. Complete and acceptance-eligible: 80 records and
  the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-TIME-001` | `setup`, `c-*`, `fan`, `i*`, `col*`, `uv*`, `nrm*`, `p*`, `w*`, `lights*`, `dir-*`, `spot*`, `morph*`, `bez-*`, `spl-*`, `clocks-back`, `ge-time-vertex-done` (boot 464) | clipped or large primitives; a mix of light kinds; other sizes of a patch; 333/166 MHz; the XMB context; another console | MEASURED: 80 records and the done record, all PASS |

  What it establishes (#6092): the GE's time for transformed vertices and for patches, in GE clocks as in
  `PSP-GE-TIMING-001`, at 222/111 MHz. A value is the difference between a list with four times the work and one with
  the work once, each the median of five runs, divided by the units more. So it holds the PRIM and its three or four
  command words, spread over 768 vertices. The triangles are about two pixels large. The 13 cells that
  `PSP-GE-TIMING-001` has too (boot 46) come out 0.1 to 3.5 % higher here.

  | A transformed vertex | GE clocks |
  | --- | --- |
  | position float, 16-bit, 8-bit | 6.21, 5.06, 9.46; a strip 6.30, a fan 6.21 |
  | float position and one more: colour 8888, 5650, 5551, 4444 | 8.20, 8.19, 8.33, 8.20 |
  | float position and uv float, 16-bit, 8-bit | 10.24, 8.31, 7.72 |
  | float position and normal float, 16-bit, 8-bit | 12.51, 9.80, 8.25 |
  | 16-bit position and colour 5650; uv 16-bit; normal 8-bit | 5.20; 5.86; 5.86 |
  | 16-bit position, 16-bit uv, and colour 5650 or an 8-bit normal | 6.17, 7.24; 8-bit uv and an 8-bit normal 6.42 |
  | 8-bit position and 8-bit uv | 5.05 |
  | float position, uv, and colour 8888 or a normal | 12.06, 16.39 |
  | 16-bit indices, float position | 38.9; every index below 255 39.0; three vertices over and over 38.6; a strip 38.4 |
  | 8-bit and 32-bit indices, float position | 37.4 and 41.3; three vertices over and over with 8-bit ones 37.1 |
  | 16-bit indices, 16-bit and 8-bit position | 36.4 and 35.0; with 8-bit indices 34.6 and 33.8 |
  | 16-bit indices and a vertex of 16 bytes (`p16-all16-i16`) | 39.8 |
  | weights, float position: 1, 2, 3, 4, 8 | 10.72, 17.58, 24.31, 31.30, 59.43 (8 weights: 16-bit) |
  | the same weights as 16-bit or 8-bit numbers | equal within 0.2 % |
  | 4 weights and an 8-bit normal; 8 weights, an 8-bit normal and uv | 43.30; 83.58 |
  | lighting with 0, 1, 2, 3, 4 directional lights | 12.51, 12.24, 12.34, 12.82, 13.43 |
  | directional with specular, 1 and 4 lights; type word 2, 4 lights | 12.37 and 16.61; 13.14 |
  | point light, 1 and 4; spot light, 1 and 4; spot with specular, 4 | 22.22 and 55.32; 22.21 and 55.36; 87.53 |
  | morphing between 2, 4 and 8 float positions | 12.56, 24.59, 49.39; 2 of 16 bits 7.85; 2 with normals 24.48 |

  | A patch of 30 x 16 pixels | GE clocks |
  | --- | --- |
  | bezier, 4 x 4 control points, division 1, 2, 4, 8, 16 | 229, 253, 319, 869, 2869 |
  | the same, division 4, with 16-bit positions; with uv and colour | 308; 482 |
  | bezier, 7 x 7 control points, division 4 | 1256 |
  | spline, 4 x 4 control points, division 4 and 8 | 332, 871 |
  | spline, 7 x 7 control points, division 4 | 4875 |

  - Colours of 16 and 32 bits cost the same with a float position. So do weights of 8, 16 and 32 bits.
  - Using the same three vertices again and again is not cheaper than 768 different ones.
  - Each further point light or spot light costs 11 clocks.
  - A bezier of 7 x 7 points costs four times one of 4 x 4 and a bit less, 314 clocks for each of its 4 sections. The
    spline of 7 x 7 has 16 sections, 305 clocks each.

  *Interpretation, not measured as such.* A vertex without index, weight or point light costs the time to read it:
  `max(5.05, 0.512 x bytes of one vertex)`, all morph targets counted. 25 formats of 5 to 96 bytes fit within 5.8 %;
  the two of 10 bytes are 14 % above it, and a lone 8-bit position (3 bytes, 9.46) and the 16-bit morph (12 bytes,
  7.85) do not follow it. Weights fit `3.6 + 6.95 n`, and 3 more a weight with a normal, within 0.4 clocks. A patch
  section fits `80 + 9.65 x (division + 1)^2` within 5.1 % from division 4 on, and costs more than that at 1 and 2.

  The case can't tell why the 8-bit position is dear, what patches of another size on the screen cost, or how vertex
  time and the drawing of larger primitives overlap.
- **PSP-3000 run of `ge-time-through` (2026-12-28 UTC)**: one PSP-3000, game context, one launch on boot 472, case 276
  in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `c935766ddc4f`. Complete and acceptance-eligible: 66 records and
  the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-TIME-002` | `setup`, `c-*`, `line*`, `point*`, `spr*`, `strip*`, `thru*`, `tri*`, `clocks-back`, `ge-time-through-done` (boot 472) | textured pixels; triangles that are not right-angled; tiles that do not stand at multiples of their size; 5650 targets; 333/166 MHz; the XMB context; another console | MEASURED: 66 records and the done record, all PASS |

  What it establishes (#6092): the GE's time in through mode on an 8888 target, in GE clocks at 222/111 MHz, taken as
  in `ge-time-vertex`. The control, `c-tri-p16-c8888`, is 18.72 clocks a triangle against 18.38 in `PSP-GE-TIMING-001`
  (boot 46). The 64 cells agree with `ge-time-all` (boot 448) to a median of 0.20 % and at worst 4.1 %.

  | Small primitives, by the vertex | Bytes | GE clocks a vertex |
  | --- | --- | --- |
  | triangle: 16-bit position alone, with colour 5650, with colour 4444 | 6, 8, 8 | 5.07, 5.03, 5.14 |
  | 16-bit position and uv: triangle, sprite | 10 | 5.95, 5.89 |
  | 16-bit position and colour 8888: triangle, strip, fan, sprite, point | 12 | 6.24, 6.17, 6.19, 6.11, 6.20 |
  | float position alone, triangle | 12 | 6.17 |
  | 16-bit position, uv, colour 8888, triangle | 16 | 8.21 |
  | float position and colour 8888, point | 16 | 8.19 |
  | float position and uv: triangle, sprite | 20 | 9.90, 10.41 |
  | float position, uv, colour 8888, triangle | 24 | 12.29 |

  The strip and the fan are counted per triangle, which is one vertex more each. So a sprite of a few pixels costs its
  two vertices, a triangle its three, and the kind of primitive makes no difference.

  *Interpretation:* these follow the rule of `ge-time-vertex`, `max(5.05, 0.512 x bytes)`: 14 of the 16 rows within
  3.3 %, the two of 10 bytes 15 and 16 % above it.

  | Tile, width x height | Sprite, clocks a pixel | Two triangles, clocks a pixel | Triangles / sprite |
  | --- | --- | --- | --- |
  | 2 x 16 | 1.00 | 1.39 | 1.39 |
  | 4 x 16 | 0.51 | 0.78 | 1.54 |
  | 8 x 16, 8 x 128 | 0.38, 0.38 | 0.49, 0.55 | 1.29, 1.44 |
  | 16 x 16 | 0.32 | 0.35 | 1.12 |
  | 32 x 2, 32 x 16, 32 x 128 | 0.41, 0.29, 0.29 | 0.58, 0.33, 0.33 | 1.41, 1.17, 1.15 |
  | 40 x 16 | 0.70 | 0.55 | 0.79 |
  | 48 x 16 | 0.62 | 0.51 | 0.81 |
  | 60 x 16 | 0.60 | 0.60 | 1.00 |
  | 80 x 16 | 0.58 | 0.56 | 0.97 |
  | 160 x 16 | 0.50 | 0.55 | 1.10 |
  | 480 x 4, 480 x 16, 480 x 128 | 0.51, 0.50, 0.51 | 0.53, 0.53, 0.52 | 1.05, 1.04, 1.04 |

  - A row of a sprite costs 9.1 clocks at 32 pixels and 27.9 at 40. The jump is in `ge-time-fill` too.
  - A row of 2 pixels costs as much as one of 4: 2.0 clocks.

  | Line, dx x dy | GE clocks |
  | --- | --- |
  | 1 x 0, 8 x 0, 32 x 0, 128 x 0, 400 x 0 | 13.2, 13.1, 21.3, 71.3, 211.0 |
  | 0 x 8, 0 x 32, 0 x 128 | 16.7, 69.3, 264.1 |
  | 8 x 8, 32 x 32, 128 x 128 | 17.9, 65.7, 254.8 |
  | 128 x 32, 32 x 128 | 68.9, 260.3 |
  | strip there and back, a segment: 8 x 0, 128 x 0, 32 x 32 | 9.2, 65.9, 59.6 |

  - A steep line costs 1.86 to 2.10 clocks for each row it crosses (dy + 1). A flat one costs 0.53 to 0.55 a pixel
    from 128 pixels on, and the 128 x 32 one 0.53 a pixel too. Below about 8 pixels a line costs its two vertices.

  The case can't tell how the place of a tile matters: the tiles stand side by side, so a width of 40 also means
  starts at 0, 40, 80 and so on. It does not show which part of a triangle's time is its edges.
- **PSP-3000 run of `ge-time-texture` (2026-12-28 UTC), captured, not measured**: one PSP-3000, game context, one
  launch on boot 474, case 277 in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `c935766ddc4f`. The stream is
  complete: 80 records and the done record, 59 PASS (the done record included), 1 TIMEOUT and 21 SKIP. The TIMEOUT is
  `8888-512-x4`, and the 21 cells after it were never run, so the run is not acceptance-eligible. The raw log stays
  private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-TIME-003` | the 56 PASS cells, `c-565-64` to `8888-512-x2` (boot 474) | `8888-512-x4` but for its small list; the 21 skipped cells: a swizzled texture at half, two or four texels a pixel, every texture in eDRAM, DXT1, DXT3 and DXT5; 333/166 MHz; the XMB context; another console | CAPTURED: 59 PASS, 1 TIMEOUT, 21 SKIP |

  *Why it stopped.* The probe waits at most 1 s for a list. The small list of `8888-512-x4` took 0.26 s in all five
  runs. The large one has four times the work, which is 1.04 s. So the limit was too short; nothing here shows a GE
  that hangs. The probe reset the GE and skipped the rest.

  What the 56 cells show (#6092): GE clocks per pixel at 222/111 MHz, taken as in `ge-time-vertex`, for eight sprites
  of 60 x 256 pixels on an 8888 target, textures in main RAM, one texel a pixel and nearest filtering unless it says
  otherwise. They agree with `ge-time-all` (boot 448) to a median of 0.30 %, at worst 6.8 %; 7 of the 56 differ by more
  than 3 %.

  | Texture | GE clocks a pixel |
  | --- | --- |
  | 8888: 8, 16, 32 square; 64 x 32; 32 x 64 | 0.60 to 0.61, the rate of an untextured sprite of this width |
  | 8888: 64, 512 square | 6.01, 7.86 |
  | 8888: 128 x 256, 256 x 128, 64 x 512, 512 x 64 | 6.59, 7.01, 6.31, 7.50 |
  | 8888 swizzled: 32, 512 | 0.60, 2.18 |
  | 5650: 16, 32, 64; 512 | 0.60 to 0.61; 4.00 |
  | 5650: 128 x 64, 512 x 64, 64 x 512 | 1.31, 1.40, 3.39 |
  | 5650 swizzled: 128, 256 | 1.43, 1.44 |
  | 5551, 4444, CLUT16: 64; 512 | 0.61, 0.60, 0.60; 4.01, 4.01, 4.01 |
  | 5551, 4444 swizzled, 512 | 1.44, 1.43 |
  | CLUT32: 64, 512 | 6.00, 7.86 |
  | CLUT8: 32, 128 x 64; 512 | 0.60, 0.60; 2.34 |
  | CLUT8: 512 x 64, 64 x 512 | 0.95, 1.97 |
  | CLUT8 swizzled: 64, 128, 256, 512 x 256 | 0.60, 0.85, 1.06, 1.03 |
  | CLUT4: 128, 256, 512 x 256; swizzled 128, 256 | 0.60, 1.51, 1.54; 0.60, 0.85 |
  | 8888, 512: linear for both, for magnifying only, for minifying only | 8.59, 8.59, 7.85 |
  | linear for both: CLUT8 swizzled 256, 4444 swizzled 256, 5650 64, 8888 swizzled 64 | 1.11, 1.52, 0.61, 2.25 |
  | 8888, 512, half a texel a pixel: nearest, linear | 2.52, 3.03 |
  | 8888, 512, two texels a pixel | 29.8 |

  - Every one of the 17 textures of at most 8 KiB is drawn at the untextured rate. Every one of the 29 larger ones,
    from 16 KiB on, costs more. *Interpretation:* the texture cache holds 8 KiB of such a texture.
  - 5551, 4444 and CLUT16 cost what 5650 costs within 0.4 %, and CLUT32 what 8888 costs within 0.1 %.
  - At one texel a pixel the magnifying filter counts: linear there alone costs what linear for both costs.
  - Skipping texels is dear: two texels a pixel cost 3.8 times one. From its small list alone, four cost about 236
    clocks a pixel.

  The six cells that `PSP-GE-TIMING-001` has too (boot 46) come out 1.01 to 1.27 times as high here, the 5650 one of
  64 most. That case draws strips of 64 pixels that start at multiples of 64, this one strips of 60, and
  `ge-time-fill` shows that the untextured rate differs in the same way. The two tables do not mix.
- **PSP-3000 run of `ge-time-fill` (2026-12-28 UTC)**: one PSP-3000, game context, one launch on boot 476, case 278 in
  `tests/fixtures/psp_oracle/probe_ge_sample.c` at `c935766ddc4f`. Complete and acceptance-eligible: 128 records and
  the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-TIME-004` | `setup`, `w*`, `base-*`, `blend-*`, `atest-*`, `dither-*`, `ctest-*`, `mask-*`, `sten-*`, `z*`, `fog-*`, `logic-*`, `clr-*`, `aa-*`, `clocks-back`, `ge-time-fill-done` (boot 476) | textured pixels; triangles; sprites that do not stand at multiples of their width; states on 5551 and 4444; 333/166 MHz; the XMB context; another console | MEASURED: 128 records and the done record, all PASS |

  What it establishes (#6092): the GE's time to fill sprites, in GE clocks at 222/111 MHz, taken as in
  `ge-time-vertex`. The 126 cells agree with `ge-time-all` (boot 448) to a median of 0.17 % and at worst 1.8 %.

  Clocks a row of a sprite 16 pixels high (the clocks a pixel times the width):

  | Width | 8888 | 5650 | 8888, depth test and write | 5650, depth test and write |
  | --- | --- | --- | --- | --- |
  | 4 | 2.0 | 2.0 | 2.1 | 2.0 |
  | 8 | 3.0 | 3.1 | 3.0 | 3.0 |
  | 16 | 5.1 | 5.0 | 5.2 | 5.1 |
  | 24 | 7.1 | 7.1 | | |
  | 32 | 9.1 | 9.2 | 21.5 | 9.2 |
  | 33 | 26.9 | 9.4 | | |
  | 34 | 26.8 | 9.7 | | |
  | 36 | 26.9 | 10.1 | | |
  | 40 | 27.9 | 11.2 | | |
  | 47 | 29.8 | 18.8 | | |
  | 48 | 29.9 | 13.1 | 39.9 | 13.8 |
  | 56 | 30.9 | 21.8 | | |
  | 60 | 36.2 | 26.4 | | |
  | 63 | 41.2 | 29.5 | | |
  | 64 | 31.5 | 17.4 | 48.8 | 17.9 |
  | 96 | 47.7 | 39.4 | | |

  - Up to 32 pixels a row costs `1 + 0.253 w` in both formats. For 8888 it jumps at 33 pixels, from 9.1 to 26.9
    clocks. For 5650 the same line also holds at 33 to 40, 48 and 64 pixels, and the widths 47, 56, 60, 63 and 96 lie
    43 to 74 % above it.
  - 5551 and 4444 cost what 5650 costs within 0.9 % (widths 4, 32, 40 and 60).
  - *States,* sprites of 60 x 256 pixels: 24 of the 31 rows, the plain fill among them, cost the same, 0.601 to 0.604
    clocks a pixel on 8888 and 0.444 to 0.446 on 5650. They are blending (three ways), alpha, colour and stencil tests
    that pass or fail, dither, fog, logic operations, masks, antialiasing, and a clear of colour or alpha.
  - The seven with depth cost the same as each other, whether the test passes, fails or writes, and so does a clear of
    depth, alone or with colour: 0.890 to 0.892 on 8888, 1.48 times the plain fill, and 0.456 to 0.457 on 5650, 1.03
    times.
  - On 8888 the depth test costs next to nothing up to 16 pixels and more than doubles the row at 32. A clear of
    colour costs what a plain sprite costs at every width, within 1.0 %.

  The case can't tell a sprite's width from its place: the sprites stand side by side, so those of 60 pixels start at
  0, 60, 120 and so on. No rule in the width alone explains 5650: 34 and 36 lie on the line, 56 and 96 off it.
- **PSP-3000 run of `ge-time-misc` (2026-12-28 UTC), captured, not complete**: one PSP-3000, game context, one launch
  on boot 466, case 279 in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `c935766ddc4f`. 19 records, all PASS, then
  nothing: the console stopped answering, and the last step written is `sw-tex-clut-8888`. The cause is open. The PC's
  side of the USB link (usbhostfs_pc) can lose a message and leave the console waiting, so this does not show that the
  GE or the list of that step hung. Not acceptance-eligible. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-TIME-005` | `setup`, `clut32-*`, `clut16-*`, `sw-none-*`, `sw-flush-*`, `sw-tex-*` without `sw-tex-clut-*` (boot 466) | what was not reached: a texture switch with a palette, TEXSYNC, a blend change, transformed triangles by size, every block transfer; another console | CAPTURED: 19 records, no done record |

  What the 18 cells show (#6092), in GE clocks at 222/111 MHz, taken as in `ge-time-vertex`:

  | One palette load, its command word included | 1 block | 2 | 4 | 8 | 16 | 32 |
  | --- | --- | --- | --- | --- | --- | --- |
  | 32-bit entries, 8 a block | 65 | 61 | 72 | 89 | 136 | 201 |
  | 16-bit entries, 16 a block | 65 | 61 | 72 | 89 | 136 | 201 |

  - A palette load costs by its blocks of 32 bytes, not by its entries: the two formats agree within 0.4 %.
    `55 + 4.7 x blocks` fits within 8 %.

  | One sprite of 16 x 16 pixels, texture of 64 x 64 | 8888 | CLUT8 |
  | --- | --- | --- |
  | nothing before it | 281 | 79 |
  | a TEXFLUSH before it | 1696 | 473 |
  | another texture address and a TEXFLUSH before it | 1710 | 474 |

  - A TEXFLUSH before each sprite adds 1414 clocks with 8888 and 394 with CLUT8. Another texture address on top of it
    adds next to nothing. *Interpretation:* what costs is reading the texels again, not the command.
- **PSP-3000 runs of `cpu-loops` (2026-12-28 UTC)**: one PSP-3000, two launches, on boot 460 in the XMB context and on
  boot 484 in the game context, case 248 in `tests/fixtures/psp_oracle/probe_hle_issues.c` at `ac6f49392598`. Both are
  complete and acceptance-eligible: 300 records and the done record, all PASS. The raw logs stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-CPU-COSTS-003` | `clock-*`, `cost-222-*`, `cost-333-*` (boots 460 and 484) | a model of guest time; another console | MEASURED: 300 records and the done record each time, all PASS |

  What it establishes (#6092): what one unit of a loop costs in processor cycles, with the whole loop inside one
  reading of the clock and the loop's own 5.03 cycles taken out. "Pitch" is the cost of one of many in a row, "result"
  the wait of an instruction that needs the one before. These costs are the same in both contexts and at both clocks:

  | Group | Cycles |
  | --- | --- |
  | `nop addu sll rotr clz ext ins seb bitrev movz min` | 1, and no wait for the result |
  | `mult`, then `mflo` | 1, the result 3 cycles later; `madd` 4; `div` of 7 by 3 with its `mflo` 19, `divu` of `0xffffffff` by 1 35, with other instructions running meanwhile |
  | jumps, each with a `nop` in its slot | `j` 3, `jal` with its `jr` 6, a branch taken 4 and not taken 2, whether it alternates or not; a "likely" branch the same |
  | a load that hits | 1; a use in the next instruction waits 2, one later 1; a branch on it waits 2; `lwl` with `lwr` 2 |
  | a store to a cached line | 3 in a row; a store and a load 4 |
  | FPU | `add.s mul.s mov.s cvt.w.s mtc1 lwc1` 5 when the next one writes the same register, `div.s` 31, `sqrt.s` 30, `c.lt.s` 1 and with its branch 4, `mfc1` 1 with its use 2 later, `swc1` 3 |
  | VFPU, pitch and result | `vadd vmul vscl` 1 and 5, `vdot` 1 and 7, `vhdp vfad` with a result after 7, `vcrsp.t vtfm3.t` 3 and 9, `vqmul.q vtfm4.q` 4 and 10, `vmmul.t` 9, `vmmul.q` 16, `vdiv.s` 14 and 17, `vdiv.q` 56, `vsqrt.s vrcp.s vrsq.s vsin.s` 1 and 7, `vrcp.q` 4, `vrot.q` 2, `vmidt.q` 4, a prefix 1, `lv.q lv.s` 1 with a use 5 later, `sv.q sv.s` 7, `mtv` 1, `mfv` 6 |

  **Memory costs a game more than a program in the menu.** Cycles for one access, or for one line of 64 bytes:

  | Access | Game, 222 MHz | Game, 333 MHz | Menu, 222 MHz |
  | --- | --- | --- | --- |
  | a load that misses | 62.4 | 59.8 | 22.1 |
  | a store that misses, the old line written back | 117.9 | 112.6 | 30.2 |
  | a load and a store that miss | 118.7 | 113.6 | 30.2 |
  | a line of code that misses | 62.7 | 59.8 | 22.2 |
  | a load from eDRAM that misses | 45.8 | 44.5 | 44.0 |
  | an uncached load from RAM; a store takes 6 | 41.1 | 39.6 | 38.6 |
  | eight stores to a line and a load | 94.3 | 89.7 | 88.2 |
  | `sceKernelGetThreadId`; `sceKernelGetSystemTimeLow` | 178; 180 to 188 | | 160; 166 to 173 |
  | `sceKernelDcacheWritebackRange` of 64 bytes; `sceKernelDcacheWritebackAll` | 165; 3,512 | | 229; 61,240 |

  So the misses that `PSP-CPU-COSTS-001` read in the game context (load 77 to 95, store 92 to 101) are not far off, and
  the menu's numbers are not a game's. Why the two contexts differ is not known.
- **PSP-3000 run of `io-times` (2026-12-28 UTC)**: one PSP-3000 with a 128 GB card (clusters of 64 KiB) in its Memory
  Stick slot, XMB context, one launch on boot 487, case 299 in `tests/fixtures/psp_oracle/probe_hle_issues.c` at
  `6fca0a82e3f2`. Complete and acceptance-eligible: 43 records and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-IO-TIMES-001` | `card`, `write-open`, `write-4096`, `write-16384`, `write-65536`, `write-close`, `read-512`, `read-2048`, `read-4096`, `read-16384`, `read-32768`, `read-65536`, `read-131072`, `read-262144`, `random-512`, `random-4096`, `random-32768`, `random-65536`, `same-512`, `same-4096`, `odd-place-2048`, `odd-place-65536`, `odd-buffer-2048`, `odd-buffer-65536`, `flash-512`, `flash-4096`, `flash-65536`, `flash-random-4096`, `call-open`, `call-lseek`, `call-close`, `call-getstat`, `call-open-missing`, `async-call-65536`, `async-done-65536`, `share`, `wait-state`, `two-readers`, `clock-333`, `read-333-4096`, `read-333-65536`, `clock-restored`, `remove` (boot 487) | a disc in the drive; another card; the game context; another console | MEASURED: 43 records and the done record, all PASS |

  What it establishes (#6092): microseconds at 222/111 MHz, the middle one of 24 calls (16 of 128 KiB, 8 of 256 KiB).

  | Bytes a call | Card, one read after the other | Card, each read elsewhere | Card, write | Flash, one read after the other |
  | --- | --- | --- | --- | --- |
  | 512 | 42 | 1,763 | | 215 |
  | 2,048 | 58 | | | |
  | 4,096 | 83 | 1,803 | 422 | 1,194; elsewhere 1,192 |
  | 16,384 | 1,329 | | 1,214 | |
  | 32,768 | 2,125 | 2,737 | | |
  | 65,536 | 4,161 | 4,842 | 4,673 | 17,961 |
  | 131,072 | 8,303 | | | |
  | 262,144 | 15,987 | | | |

  - Reads below 16 KiB come out of memory most of the time. One of the 24, mostly the first after the open, takes 6.8 to
    7.5 ms, and all 24 of 512, 2,048 and 4,096 bytes take 7.8, 9.6 and 15.2 ms together. The same 512 or 4,096 bytes
    again: 40 and 60.
  - An odd place in the file or an odd address costs more: 2,048 bytes 177 and 136, 65,536 bytes 10,359 and 10,405.
  - `sceIoOpen` 268, of a missing file 604; `sceIoLseek` 22; `sceIoClose` 78; `sceIoGetstat` 220. The new file's open
    took 7,536, its close after 2 MiB 13,432, its removal 10,666.
  - `sceIoReadAsync` of 64 KiB returns after 19, and its data is there after 4,203.
  - **A read leaves the CPU to the others.** During one of 256 KiB (23.7 ms) a weaker thread got 85 % of the work done
    that it does while the reader sleeps. The reading thread waits all the while: status 4, wait type 4, with an id.
  - **Two reads run one after the other.** Of two threads that read 256 KiB each, begun together, the first was done
    after 21.7 ms and the second after 38.3.
  - At 333/166 MHz 4,096 bytes take 55 and 65,536 take 4,040: the card sets the time, not the processor.
- **PSP-3000 run of `audio-calls` (2026-12-28 UTC), captured, not measured**: one PSP-3000, XMB context, one launch on
  boot 488, case 300 in `tests/fixtures/psp_oracle/probe.c` at `80f7b417b1b3`. Complete, 17 records PASS and one SKIP:
  the menu holds the channels 4 to 7 itself, so `auc-oneshot` could not reserve channel 6. The skipped row makes the
  run not acceptance-eligible, and what a free channel answers needs a run in the game context. The raw log stays
  private.

  What the channels 0 to 3 and the second output answered (#2807):

  | Call | On the PSP |
  | --- | --- |
  | the four regular outputs | check the volume first (`0x8026000B`), then the channel (8 and -1: `0x80260003`), then whether it plays (`0x80260002`). 0x10000 is refused, 0xFFFF is not |
  | a negative volume | taken by `sceAudioOutput`, `OutputBlocking` and `OutputPanned`, refused by `OutputPannedBlocking` |
  | an output without a buffer | answers the sample count and queues nothing. While the channel plays the two blocking calls wait for the end (4,096 samples: 91.5 ms) and the other two answer `0x80260002` |
  | the two outputs that don't wait | take the next sound only when the rest is 0 |
  | `sceAudioChReserve` | checks the channel (`0x80260003`, one that is taken too), then the samples (64 to 0xFFC0 in steps of 64, else `0x80260006`), then the format (0 and 0x10, else `0x80260007`). -1 gives the highest free number, `0x80260005` when none is free |
  | `sceAudioChRelease` | 0 while the channel plays: the rest runs on, and a new reservation finds it. A second release: `0x80260008` |
  | a channel another thread waits on in `sceAudioOutputBlocking` | the rest counts both sounds. Every output, `sceAudioChangeChannelConfig`, `sceAudioSetChannelDataLen` and the release answer `0x80260002`, a reservation `0x80260003`, `sceAudioChangeChannelVolume` 0. After the waiting thread was terminated the rest stays at its 4,096 samples: a new output is taken, the release still answers `0x80260002` |
  | `sceAudioOneshotOutput` | checks the volume (a negative one is refused), the channel, the samples (0 is refused, 63 and 100 are taken), the format. A second one on the channel replaces the sound. `sceAudioOutput` on that channel answers `0x80260001`, its release `0x80260008`; a reservation is given |
  | `sceAudioOutput2Reserve` | 17 to 4,111 samples, else `0x80000104`; a second one `0x80268002` |
  | the other Output2 calls without a reservation | `0x80260008`; `ChangeLength` checks its range first (17 to 4,111, else `0x80260006`), the output its volume (up to 0xFFFFF, else `0x8026000B`) |
  | the second output while a thread waits in it | the output `0x80260002`, the release `0x80268002`, `ChangeLength` 0 |
  | `sceAudioSRCChReserve` | 4 channels `0x80000003`, any other number than 2 `0x80000104`; the samples as Output2; the rates 44101 and 64000 `0x8026000A`, 0 and 8000 are taken |
  | the two families on one output | `sceAudioSRCChRelease` ends an Output2 reservation, and the Output2 calls work on an SRC one |

- **PSP-3000 run of `ge-exact-prims` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 452, case 290 in
  `tests/fixtures/psp_oracle/probe_ge_sample.c` at `06475bfa4f91`. Complete and acceptance-eligible: 991 records with
  the done record, all PASS. Each picture was drawn until two draws with no menu frame between them were the same. The
  raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-EXACT-008` | `nx-*`, `mir-*`, `fwd-*`, `swp-*`, `tmir-*`, `tfwd-*`, `xmir-*`, `xfwd-*`, `xtmir-*`, `turn-*`, `ln-*`, `cl-*`, `vram-restore`, `ge-exact-prims-done` (boot 452) | the times of the lists; the game context; another console | MEASURED: 991 records, all PASS |

  *A strip that goes on after a state change* (`nx-*`, #5776): a PRIM with a type, 27 kinds of change, then a PRIM of
  type 7.

  | Change between the two | What the second half looks like |
  | --- | --- |
  | a light's colour or direction, a light or lighting on or off, the material colours, the colour source | the earlier vertices keep the colour they were lit with, the new ones are lit anew |
  | the fog distances | each vertex keeps the fog value it was given |
  | the fog colour | the new colour from the first new triangle on |
  | texture scale, offset, map mode and texture matrix | the earlier vertices keep their coordinates |
  | texture size and texture address | the new ones from the first new triangle on; a coordinate is a fraction of the size of the moment |
  | fog on or off, flat or smooth shading | no effect: the strip goes on as it began |
  | texture on or off | no effect. After "off" the new vertices have the texture coordinate of the last one before it |

  *A pixel whose centre lies exactly on the border of two texels* (#6088). The probe drew 20 on 30, 4 on 6, 8 on 12,
  16 on 12, 12 on 14 and 8 on 4 texels on pixels in through mode. It also drew 20 on 30 and 16 on 12 in transform
  mode with w = 1. It tried eight places on the screen and eight in the texture. The corners were on whole pixels
  and texels, with nearest filtering and no mip levels.
  - A sprite shows the first texel from the left or top, the lower one going forward and the higher one when
    mirrored. Only 8 on 4 shows the higher one both ways. Reversing the corners changes nothing. Swapping only
    the x corners makes u run down the screen and v across.
  - One fit for a sprite is `u(p) = u_left + (u_right - u_left) * c * (p + 1/2)` for pixel `p` from the left,
    with `c` equal to 1/width cut to 20 bits. For 8 on 4 the step is exact.
  - Each triangle in a strip steps from the left end of its horizontal edge with the step cut towards zero.
    Both read u like a sprite. The lower triangle reads v from the bottom left. In the mirrored 20 on 30 column
    it shows the lower texel on rows 16, 19, 22, 25 and 28, counting from zero.

  *Which pixels a line gets* (`ln-*`, #6057), 80 lines and strips at 45 degrees and close to it, in through and in
  transform mode:
  - a segment draws a pixel when it leaves the diamond around the pixel's centre before its end. A point on the
    diamond's edge counts as if the line lay a hair further toward + along its minor axis: +y when it is longer in x,
    +x when it is longer in y or as long in both. That gives all 160 pictures and the 21 lines of earlier runs.
  - From (100.5, 100) to (140.5, 140) it draws (101, 100) to (140, 139), both ways round. In a strip no pixel is
    missing and none is drawn twice.
  - Not drawn: a strip that joins a segment at 45 degrees to a flatter or steeper one.

  *Clear mode* (`cl-*`, #3249): a line, a point, a sprite and a triangle in 20 states all do the same.
  - No depth, stencil, alpha or colour test runs, and no stencil operation, blending, texture or logic operation.
  - Colour is written with bit 0x100 of CLEAR, the vertex's own alpha with 0x200, depth with 0x400, each alone. Depth
    is written even while depth writes are off (`0xE7`). The pixel mask holds.
  - Smooth shading works: a line and a triangle run from corner to corner; a sprite has its second corner's colour.
- **PSP-3000 run of `hle-async-pools` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 453, case 291
  in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `5b7d53ad7214`. Complete and acceptance-eligible: 25 records
  and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-HLE-ASYNC-POOLS-001` | `as-idle`, `as-wait`, `as-poll`, `as-stat1`, `as-stat0`, `as-waitcb`, `as-held`, `as-running`, `as-open`, `as-missing`, `as-close`, `fpl-stride`, `fpl-option`, `fpl-align`, `fpl-order`, `fpl-free`, `fpl-create`, `vpl-create`, `vpl-odd`, `vpl-place`, `vpl-holes`, `vpl-fit`, `vpl-size`, `vpl-free`, `pool-alarm`, `hle-async-pools-done` (boot 453) | background writes, ioctl and 64-bit seeks; another device than `flash0:`; option sizes 5 and 6; the game context; another console | MEASURED: 25 records and the done record, all PASS |

  *Background reads* (`as-*`, #5868), on a font of the console opened for reading:

  | Asked | Answer |
  | --- | --- |
  | wait, poll, GetAsyncStat with 0 or 1, or WaitCB after the result was collected, or with nothing ever asked for | `0x8002032a`, the result untouched |
  | Read, Lseek32, ReadAsync, Lseek32Async, CloseAsync or Close while a request runs, or after it ended but before its result was collected | `0x80020329`; a poll then still gives the result |
  | OpenAsync of a file that does not exist | a descriptor; its poll returns 0 with the result `0xffffffff80010002`, and then the descriptor is gone |
  | any call after CloseAsync was collected | `0x80020323` |

  *Memory pools* (`fpl-*`, `vpl-*`, #2397):

  | What | On the PSP |
  | --- | --- |
  | a fixed pool of 0 blocks, a variable pool of 0 bytes | `0x800201b7` |
  | the distance of a fixed pool's blocks | their size rounded up to 4 |
  | the alignment in a fixed pool's option | counts when the option's size is 7 or more, not when it is 0 or 4; an option in the kernel's half: `0x800200d3` |
  | which freed block of a fixed pool comes next | the one freed first |
  | the size of a variable pool | rounded up to 8, less 0x20: 0x3f9 to 0x400 give 0x3e0. Of 8 to 0x30 bytes it is made too, with a size of `0xffffffe8` |
  | the places in a variable pool of 0x400 | the highest block of 1 byte at +0x3f0, the next at +0x3e0, the lowest at +0x20; 62 blocks of 8 bytes fill it |
  | which hole a variable pool takes | the search starts at the hole freed last, or where the last allocation left off, goes up and round, and takes the top of the first that fits |
  | too much from a variable pool | 0 bytes or more than its size: `0x800201b7`; what fits its size but never the pool: `0x80020190` from Try, else a wait |
  | FreeFpl or FreeVpl of a wrong, a freed or a NULL block | `0x800201b6` |
  | in an alarm's handler | Allocate and Free of both kinds: `0x80020064`; both Try calls work |

- **PSP-3000 run of `hle-module-self-live` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 454, case
  292 in `tests/fixtures/psp_oracle/probe_kernel_semantics.c` at `94a60f5f683f`. Complete and acceptance-eligible: 8
  records and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-HLE-MODULE-SELF-001` | `ml-status-beside`, `ml-self-0x12`, `ml-self-minus-17`, `ml-self-args`, `ml-self-refused`, `ml-self-result-0x44`, `ml-self-beside`, `ml-self-argp-past-ram`, `hle-module-self-live-done` (boot 454) | a second thread that is ready or running at that moment; the main program making the call; the game context; another console | MEASURED: 8 records and the done record, all PASS |

  What it establishes (#5656, #2397), for a module whose own thread ends it:
  - `sceKernelStopUnloadSelfModuleWithStatus` and `sceKernelSelfStopUnloadModule` run `module_stop` once, end the
    thread that called with the status given, and the module and its memory go. **A second thread of the module,
    asleep, lives on:** it still waits, and it can be terminated afterwards. A status of -17 ends the thread with
    `0x800200d2`.
  - `module_stop` gets the argument's length and a pointer to a copy of it. For 4 bytes at `0x0c000000`, behind the end
    of memory, there is no error: it gets 4 and a copy that reads 0.
  - When `module_stop` returns 1 the call returns `0x80020136`, for `0x44` it returns `0x80020138`; the module stays,
    and a later stop and unload work.
- **PSP-3000 runs of `hle-rtc-callback` (2026-12-28 UTC)**: one PSP-3000, two launches, on boot 456 in the XMB context
  and on boot 478 in the game context, case 247 in `tests/fixtures/psp_oracle/probe_kernel_semantics.c` at
  `63ee5522b914`. Both are complete and acceptance-eligible: 11 records and the done record, all PASS. The raw logs stay
  private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-HLE-RTC-CALLBACK-001` | `rc-stubs`, `rc-alarm-state`, `rc-unregister-unknown`, `rc-register`, `rc-slot-form`, `rc-four`, `rc-pending`, `rc-pending-twice`, `rc-wrong-object`, `rc-other-thread`, `rc-deleted`, `hle-rtc-callback-done` (boots 456 and 478) | a real alarm; another console | MEASURED: 11 records and the done record each time, all PASS |

  What it establishes (#5334). The console has one place for a callback, and both calls take the callback as their first
  argument.

  | Call | In a game | In the menu, whose own callback has the place |
  | --- | --- | --- |
  | `sceRtcRegisterCallback` of a good callback, the thread's own or another thread's | 0; `0x80000020` when one is registered, the same one again too | `0x80000020` |
  | `sceRtcRegisterCallback` of 0, 1, -1, a semaphore, a thread, a deleted callback or one whose thread has ended | `0x80000100` | the same |
  | `sceRtcUnregisterCallback` of the registered one | 0, then `0x80000025` | |
  | `sceRtcUnregisterCallback` of anything else, also of what is no callback | `0x80000025`; -1 with an empty place answers 0 | `0x80000025` |
  | `sceRtcIsAlarmed`, `sceRtcGetAlarmTick` with no alarm set | 0; 0 and a time of 0 | the same |

  - **Registering a callback notifies it at once**: its count goes up by one, with the argument 0.
  - Taking a callback out drops none of its waiting notifications.
  - A callback that was deleted while it was registered, or whose thread has ended, can still be taken out once, with 0.
    Registering it again gives `0x80000100`. Whether another one can be registered before it is taken out wasn't asked.
  - A refused call leaves the callback and its waiting notifications as they were.
- **PSP-3000 run of `ge-region` (2026-12-29 UTC)**: one PSP-3000, one launch on boot 505 in the game context, case 304 in
  `tests/fixtures/psp_oracle/probe_ge_sample.c` at `66c2337765be`. It is complete and acceptance-eligible: 469 records
  and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-29) |
  | --- | --- | --- | --- |
  | `PSP-GE-REGION-001` | `8888-512-0-0`, `565-512-0-0`, `8888-128-0-4`, `8888-128-8-0`, `8888-128-17-3`, `8888-128-18-0`, `8888-128-19-9`, `8888-256-0-4`, `8888-256-8-0`, `8888-256-17-3`, `8888-256-18-0`, `8888-256-19-9`, `8888-512-0-4`, `8888-512-8-0`, `8888-512-17-3`, `8888-512-18-0`, `8888-512-19-9`, `8888-64-18-3`, `8888-64-19-9`, `8888-128-66-16`, `8888-512-70-20`, `8888-512-131-33`, `8888-512-1-17`, `8888-192-19-9`, `8888-480-18-3`, `565-64-8-4`, `565-64-18-0`, `565-64-19-9`, `565-128-8-4`, `565-128-18-0`, `565-128-19-9`, `565-256-8-4`, `565-256-18-0`, `565-256-19-9`, `565-512-8-4`, `565-512-18-0`, `565-512-19-9`, `565-480-17-5`, `5551-64-18-3`, `5551-512-19-9`, `4444-64-18-3`, `4444-512-19-9`, `tri-8888-64-18-3`, `tri-8888-512-19-9`, `dot-8888-512-19-9`, `add-8888-64-18-3`, `add-8888-512-19-9`, `z512-8888-512-0-0`, `z512-565-512-0-0`, `z512-8888-512-19-9`, `z512-565-512-19-9`, `z512-8888-256-18-3`, `z256-565-256-8-4`, `z64-8888-64-18-3`, `c64-8888-64-18-3`, `c512-8888-512-19-9`, `t64-8888-64-18-3`, `t512-8888-512-19-9`, `ge-region-done` | lines, textures, primitives larger than the buffer; another console | MEASURED: 469 records and the done record, all PASS |

  What it establishes (#5717), for a region that starts at (rx, ry), with L as rx rounded up to a multiple of 4:

  - A pixel with x < rx or y < ry isn't drawn. Every other one lands ry rows further up and L columns further left.
  - With an odd rx the four pixels of each group (x 0 to 3, 4 to 7 and so on) also swap their places: the first with the
    fourth, the second with the third.
  - A column below 0 wraps at 1,024: column -1 becomes column 1,023 of the same row. In a buffer 64 pixels wide that is
    column 63, 15 rows further down.
  - As a formula: `x' = ((rx odd ? x ^ 3 : x) - L) & 1023`, `y' = y - ry`, and the place is `y' * width + x'`.
  - Depth moves the same way, by the width of its own buffer. A blend and the depth test read at the moved place.
  - The rule is the same in 8888, 5650, 5551 and 4444, at widths 64 to 512, for sprites, triangles, points and clear mode.
- **PSP-3000 runs of `ge-depth-views` (2026-12-28 UTC)**: one PSP-3000, two launches, on boot 457 in the XMB context and
  on boot 480 in the game context, case 294 in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `32809c9d22d0`. The
  second is complete and acceptance-eligible: 68 records and the done record, all PASS. In the first the 7 cells that
  draw through a view of VRAM are SKIP: they need the 2 MiB a game has, and the menu has 4 MiB switched on. The raw logs
  stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-DEPTHMAP-001` | `vram`, `cpu-v*`, `dz-*`, `tx-*`, `fb-*`, `vram-restore`, `ge-depth-views-done` (boots 457 and 480) | a depth buffer that wraps at the end of VRAM; another console | MEASURED: 68 records and the done record, all PASS |

  What it establishes (#2279). Every pixel and texel had a number of its own, and every one was found where these rules
  put it:

  | Depth drawn beside | Where the value of the plain address `a` lies (`a` = zbp + 2 (y zbw + x)) |
  | --- | --- |
  | a 5650, 5551 or 4444 picture | `a ^ 0x2040`, the rule of `PSP-VRAM-MIRROR-001` |
  | an 8888 picture | bits 5 to 9 of `a` rotated left by one (bit 9 to bit 5), then `^ 0x2040` |

  - The rule goes by the address itself, not by the place in the buffer or by zbw: 512 and 256 values a row and a zbp
    with bit 13 set give the same.
  - **A game's views of its 2 MiB, for the CPU and for the texture unit alike:** `0x04200000` is `a ^ 0x2040`,
    `0x04400000` is `a` itself, and `0x04600000` the rotation and then `^ 0x2040`. So the first shows the depth beside
    a 16-bit picture in plain order and the last the depth beside an 8888 picture. The texture unit was asked in 5650
    and 8888, plain and swizzled.
  - The GE's own buffers ignore the view's bits: a depth buffer at 0x308000 or 0x708000 lies where one at 0x108000 does,
    and a picture drawn at 0x200000 or 0x600000 lies in plain order.
  - With 4 MiB switched on (`sceGeEdramGetSize` 0x400000) the views lie elsewhere: `0x04400000` is the first 2 MiB with
    `^ 0x2040`, and `0x04200000` and `0x04600000` reach the second 2 MiB.
- **PSP-3000 runs of `at3-starts` (2026-12-28 UTC)**: one PSP-3000, two launches, on boot 458 in the XMB context and on
  boot 482 in the game context, case 295 in `tests/fixtures/psp_oracle/probe.c` at `68858000bf8a`. The second is complete
  and acceptance-eligible: 433 records and the done record, all PASS. In the first the 75 ATRAC3plus rows are SKIP, as
  their module loads only in the game context; its other rows are the same. The raw logs stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-AT3-005` | `at3-starts-*` (boots 458 and 482) | where an ATRAC3plus track starts: `sceAtracSetData` refuses the probe's made-up silent frames with `0x80630002`; other start offsets; another console | MEASURED: 433 records and the done record, all PASS |

  What it establishes (#5634, #5685). Every sample of the ATRAC3 tracks was found in the reference play, and none
  differs. For every shape of the fact chunk, with D as the start offset of the file:

  | What | On the PSP |
  | --- | --- |
  | D | the third word of a fact chunk of 12 or 16 bytes, the second of one with 8; 0, a chunk of 4 bytes and no chunk count as 1024 |
  | the first sample returned | decoded sample D + 69 of the file; the first call gives 1024 - ((D + 69) mod 1024) samples, every later one 1024, the last one the rest with the end flag |
  | `sceAtracResetPlayPosition` to sample 3000 | goes on exactly there: decoded sample 3000 + D + 69 |
  | loop points | count from D in the file. The frame with the loop end is returned whole, then playback goes on at the loop start |
  | the most samples `sceAtracSetData` takes | frames x 1024 - D - 69; one more is refused with `0x80630008` |
  | the length without a fact chunk | the same number |
  | a streamed track whose loop ends before its last sample | every decode answers `0x80630012` until a second buffer is set |

  D was 500, 1024, 1208 and 2500. Decodable frames start in frame 0 at offsets 1 through 954
  (455 samples at 500). The earlier refusal on the #1096 stream may have been a bad first
  frame. That explanation is inferred.
- **PSP-3000 run of `at3-refusals` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 462, case 297 in
  `tests/fixtures/psp_oracle/probe.c` at `509c237a3873`. Complete and acceptance-eligible: 385 records and the done
  record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-AT3-006` | `at3-refusals-*` (boot 462) | ATRAC3plus and mono tracks; a SAS-bound ID; the MOut calls; the game context; another console | MEASURED: 385 records and the done record, all PASS |

  The tracks are synthetic (#5930, #5634, #5685): ATRAC3 frames of 304 bytes and 1024 samples. The track of the first
  table has a header of 144 bytes and 14 frames.

  | The first piece ends after | `sceAtracSetData`, `sceAtracSetDataAndGetID` | `sceAtracSetHalfwayBuffer`, `sceAtracSetHalfwayBufferAndGetID` |
  | --- | --- | --- |
  | 8 to 144 bytes, inside the header or at its end | `0x80630011` | `0x80630011` |
  | 145 or 447 bytes, inside the first frame | `0x80630011` | `0x80630023` |
  | 448 or 1055 bytes, one or two whole frames | `0x80630011` | taken |
  | 1056 bytes, three whole frames | taken | taken |

  - With no sound units in frame 0, offsets 1024 and 955 fail during `sceAtracSetData`
    with `0x80630002`. At 954 and 500 setup succeeds and each decode returns `0x80630002`
    with zero samples. With frame 3 broken, two calls succeed. Repeated failures at position
    1979 return the same error, zero samples and end flag 0, leaving the remaining count
    untouched. `sceAtracGetInternalErrorInfo` returns 0 and writes 386.
  - The data chunk sets the length. RIFF sizes one or three frames short, header only, 1
    and too large gave identical playback.
  - A data chunk that names one frame more than the file has makes a whole track a streamed one: it asks for 304 bytes
    at the file's end. If the sample count needs that frame, the decode after the last whole frame answers `0x80630023`
    with zero samples and end flag 0; if not, the track plays to its end.
  - A streamed track of 14 frames whose loop ends in its frame 9 needs a second buffer. `sceAtracGetSecondBufferInfo`
    names frame 10 on, a decode answers `0x80630012` until the buffer is set, and one byte less than three frames is
    refused with `0x80630011`. What follows the last pass comes from that buffer, wrong frames too.
  - #6158 names two more answers of this program. `sceAtracSetLoopNum` after the end gives `0x80630021`, and the
    track stays ended. A changed loop count never takes back what a streamed track has asked
    for: the next places in the file stay as they were until the loop ends. Nakagawa answers
    as the PSP does for the first, and not yet for the second (`atrac_refit_ring`).
  - After a replacement returns `0x80630008`, the previous track is at position 0 and the
    next decode gives 955 samples. The state of a SAS-bound ID on refusal is unmeasured.
- **PSP-3000 run of `ge-signal-handlers` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 461, case
  296 in `tests/fixtures/psp_oracle/probe.c` at `d094600e990b`. Complete and acceptance-eligible: 38 display lists, 154
  records and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-GE-SIGNAL-002` | `gsg-setup`, `gsg-*-cb`, `gsg-*-run`, `gsg-*-end`, `gsg-*-act`, `gsg-teardown`, `ge-signal-handlers-done` (boot 461) | how soon a handler runs, because the menu draws too; the calls named last below; the game context; another console | MEASURED: 154 records and the done record, all PASS |

  What it shows (#2397):

  - 0x01 (suspend): the signal handler gets the SIGNAL's 16 bits, `signal_arg` and the address after its END. Nothing
    after the END runs until it returns. 0x02 (continue) gives the same call, but the commands after the END have run
    when the handler starts, and the GE waits at the next SIGNAL or FINISH until the handler is back.
  - 0x03 (pause): the list runs on to its next FINISH and END and stops there. Only then comes the signal handler, with
    the address after the FINISH's END. No finish callback comes, and the list's state is 4 until `sceGeContinue`.
  - 0x08 (sync): no handler, and the next FINISH and END do not end the list. 0x00 and 0x04 stop at the SIGNAL for good.
  - The finish callback's third argument is the address after the list's last END. A program compiled for SDK 2.00 gets
    0 there, in both callbacks.
  - In the handler of 0x01, for its own list: `sceGeListUpdateStallAddr` returns 0 and the list goes on to the new
    address, `sceGeListEnQueue` puts a list behind this one, `sceGeListEnQueueHead` returns `0x800001FE`,
    `sceGeListDeQueue` `0x80000021` and `sceGeContinue` `0x80000020`.
  - The runtime tests cover a NULL handler. Only 0x03 pauses. In `in-cont-b03`, `sceGeContinue` returns 0
    in the pause handler and the list runs on when the handler returns.
  - For SDK 2.00 the tests check that the suspend handler sees list state 4 for END arguments 0 through 4.
    The list resumes without a call to `sceGeContinue`.
  - While interrupts are suspended no handler runs. Both calls come after the resume, and none is lost.
  - Case 296 includes the aligned `rjump-al` and `rcall-al` lists (offset `0x20`). The
    [boot 179 capture](#psp-ge-signal-001-capture-2026-11-10) shows which FINISH ran in each.
    Case 296 records the reset for `b00` and `b04` as a result.
  - Not measured: `sceGeBreak`, `sceGeSetCallback` and `sceGeUnsetCallback` inside a handler, and `sceGeListSync` and
    `sceGeDrawSync` with 0 there. On boot 179 `rjump-un` froze the PSP before `rcall-un` ran.
    The owner excluded both on 28 December. Do not repeat them.
- **PSP-3000 run of `hle-unload-armed` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 459, case 246
  in `tests/fixtures/psp_oracle/probe_kernel_semantics.c` at `63ee5522b914`. Complete and acceptance-eligible: 7
  records and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-HLE-UNLOAD-ARMED-001` | `ua-alarm`, `ua-timer`, `ua-vblank`, `ua-alarm-start-refused`, `ua-alarm-own`, `ua-timer-own`, `ua-vblank-own`, `hle-unload-armed-done` (boot 459) | a handler that runs in the memory of a module that is gone; the game context; another console | MEASURED: 7 records and the done record, all PASS |

  What it establishes (#5333): `sceKernelStopModule` and `sceKernelUnloadModule` cancel nothing that the module's
  `module_start` armed.

  | Armed for 150 ms by a module that was gone after 3 ms | Afterwards |
  | --- | --- |
  | an alarm whose handler is in code that stays | runs once, 150,055 us after it was set, and is then unknown (`0x8002019f`) |
  | a VTimer handler in code that stays | runs once at 150,080 us; the timer still counts, stops and can be deleted |
  | a VBLANK handler in code that stays | runs at every VBLANK until it is disabled and released |
  | the same three with the handler in the module itself | still there after the unload: cancel, stop, disable and release answer as for a live one. The module's memory was already changed, so the probe took them out before their time |
  | an alarm set by a `module_start` that returned 1 | the module goes by itself (stop and unload answer `0x8002012e`), and the alarm runs at 150,082 us |

- **PSP-3000 run of `hle-user-misc` (2026-12-26 UTC)**: one PSP-3000, game context, one launch on boot 436, case 231 in
  `tests/fixtures/psp_oracle/probe_hle_measure.c` at `1c031aa9cda5`. Complete and acceptance-eligible: 5 records and the
  done record, all PASS; the probe's folder on the Memory Stick was gone afterwards. The raw envelope and host0 log stay
  private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-HLE-USER-MISC-001` | `misc-psid`, `misc-printf`, `misc-time`, `misc-rename`, `misc-rename-cleanup`, `hle-user-misc-done` | the seconds of `sceKernelLibcGettimeofday` (see below), what sets `sceKernelLibcClock`'s zero, a text `sceKernelPrintf` cannot read, a debug console, another console | MEASURED |

  What it establishes (#6094):
  - *The console's ID.* `sceOpenPSIDGetOpenPSID` returns 0 twice and writes 16 bytes, the same both times, and nothing in
    the 16 bytes behind them. No byte of the ID was recorded.
  - *`sceKernelPrintf`* returns 0 for `"nk\n"`, for `"%d %s\n"` with a number and a string, and for an empty text; never a
    length.
  - *The libc clocks.* `sceKernelLibcTime` writes the time it returns. `sceKernelLibcGettimeofday` returns 0 and writes the
    timezone record. Over a 20 ms delay `sceKernelLibcClock` went on by 20045 us and the system time by 20044 us; the clock
    stood 232389374 us behind the system time before the delay and one less after it.
  - *Not established: `sceKernelLibcGettimeofday`'s seconds.* out2 is 0: its seconds, read after `sceKernelLibcTime`'s, were
    neither the same nor one more. The word is 0 as well when they are one less or when the call left the time record at
    the 0 it held before, and out3, microseconds under a million, is 1 for that too. The row cannot tell these apart.
    The separate `tt-libc-time` rows on boots 438 and 442 recorded seconds since midnight UTC.
  - *`sceIoRename`,* in a folder of the probe's own: to a free name 0; to a taken one `0x80010011`; of a missing file
    `0x80010002`; to `ms0:/NKRENAME2/D.BIN`, a folder that does not exist, 0, and the file is then `D.BIN` in its own folder.
    This is the rule of `PSP-HLE-IO-NAMES-001` (#5620) on another boot.

- **PSP-3000 run of `hle-libc-pointers` (2026-12-28 UTC)**: one PSP-3000, XMB context, one launch on boot 451, case 236 in
  `tests/fixtures/psp_oracle/probe_hle_measure.c` at `ff69de1c469a`. Complete and acceptance-eligible: 4 records and the
  done record, all PASS. That commit is no ancestor of this tree, but the case's source is the same. The raw envelope and
  host0 log stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-28) |
  | --- | --- | --- | --- |
  | `PSP-HLE-LIBC-PTR-001` | `libcptr-time`, `libcptr-day`, `libcptr-zone`, `libcptr-module`, `hle-libc-pointers-done` | an address below `0x80000000` that is no memory; a misaligned address other than `0xDEADBEEF`; the game context; another console | MEASURED |

  What it establishes (#6094). Every address names the probe's own memory or code, in four forms:

  | Call | As it is | Uncached (+ `0x40000000`) | + `0x80000000`, + `0xA0000000` |
  | --- | --- | --- | --- |
  | `sceKernelLibcTime` | the time, written too | the same | 0, nothing written |
  | `sceKernelLibcGettimeofday`, the time record or the zone record in this form and the other as it is | 0, two words written to each record | the same | 1, neither record written |
  | `sceKernelGetModuleIdByAddress` | the module's id | `0x8002012e` | `0x800200d3` |

  `sceKernelLibcTime(0xDEADBEEF)` returns 0 and writes nothing, as PSPAutotests recorded it.

- **PSP-3000 run of `hle-io-names` (2026-12-23 UTC)**: one PSP-3000, XMB context, system software 6.61
  (operator-declared; PSPLink `pspver` reports 6.6.0), PSPLink v3.2.1, custom firmware ARK-5 5.2.0
  (operator-declared), one launch on boot 357 after a Nakagawa Link restart and the `transport-write` preflight
  (PSP-TRANSPORT-001 is not re-cited), case 212 in `tests/fixtures/psp_oracle/probe_hle_measure.c` at `1ee181287`
  (`hle_io_names.prx` sha256 `57d30b81516df3b2161e72d3889434905e2400c71a777b397b9d591925d0e59e`).
  Acceptance-eligible with 0 blockers: 67 records and the done record, all PASS. The case wrote only its own folder
  `ms0:/NKIOSK04` and removed it. The raw envelope and host0 log stay in the private run directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-HLE-IO-NAMES-001` | `io-rename-*`, `io-openasync-*`, `io-path-*`, `io-stat-*`, `io-list-*`, `io-chstat-*`, `io-readonly-use`, `hle-io-names-done` | `io-chdir-*`: a missing folder and a file both returned 0, where PSPAutotests recorded an error for a missing folder, so the point is open; the disc, which was not used | MEASURED |

  What it establishes:
  - *`sceIoRename` (#5620).* The file stays in its own folder: only the last part of the new name counts, whatever
    folder it names, a missing one included. A name taken in the file's own folder, by a file or a folder, gives
    `0x80010011` and changes nothing; so does the file's own name, also in other case. Another device gives
    `0x80020322`, and `fatms0:` is the same device. A missing source gives `0x80010002`. An open file can be renamed.
    Folders follow the same rule.
  - *`sceIoOpenAsync` (#5621).* It returns a descriptor for a missing file (result `0x80010002`), a folder
    (`0x8001000d`) and an existing file with `CREAT` and `EXCL` (`0x80010011`). Once that result is read, the
    descriptor is gone (`0x80020323`). An unknown device is refused at once (`0x80020321`).
  - *Dates, lists and modes (#5622).* Created and changed carry date and time in even seconds, last used only a date,
    which `sceIoChstat` does not change. `.` and `..` come first in a folder below the top; the top has neither. Mode
    `0444`, with or without the type bits, gives `0x216d` and attributes `0x21`; `0777` gives `0x21ff` and `0x20`. A
    read-only file refuses a write open and a removal with `0x8001000d`. `sceIoGetstat` gives `0x80010016` for the top
    folder and for a path that ends in a slash.
  - *Paths (#5619).* `..` is worked out as text, so what stands before it need not exist. A `..` above the top gives
    `0x80010002`, and doubled slashes give `0x80010016`.
- **PSP-3000 run of `hle-hprm-keys` (2026-12-23 UTC)**: one PSP-3000 with nothing plugged into its headphone socket,
  XMB context, system software 6.61 (operator-declared; PSPLink `pspver` reports 6.6.0), PSPLink v3.2.1, custom
  firmware ARK-5 5.2.0 (operator-declared), one launch on boot 358 after a Nakagawa Link restart and the
  `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited), case 213 in
  `tests/fixtures/psp_oracle/probe_hle_measure.c` at `e8f96af26` (`hle_hprm_keys.prx` sha256
  `574117ea6b3d4783494adea2fc96fbba2d9c7e052ce38e31e4211643ff4ff390`). Since then the source
  gained one progress step before its 0.1 s wait and spells out the matrix row names; the cells are the same. Acceptance-eligible with 0 blockers: 26 records
  and the done record, all PASS. The raw envelope and host0 log stay in the private run directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-HLE-HPRM-002` | `hk-exist`, `hk-key-*`, `hk-peek-latch-*`, `hk-read-latch-*`, `hk-power-tick`, `hk-random-*`, `hk-matrix-*`, `hle-hprm-keys-done` | a remote plugged in, a key pressed, an output that cannot be written (none was tried), the matrices' values (the system menu's own) | MEASURED |

  What it establishes (#5678):
  - *The remote's keys.* `sceHprmIsRemoteExist` and `sceHprmIsHeadphoneExist` return 0 and `sceHprmIsMicrophoneExist` 1.
    `sceHprmPeekCurrentKey` returns 0 and writes one word, 0. `sceHprmPeekLatch` and `sceHprmReadLatch` return 0 and
    write four words, all 0, in every order tried.
  - *`scePowerTick`* returns 0 for types 0, 1, 2 and 6.
  - *`sceKernelUtilsMt19937Init` and `sceKernelUtilsMt19937UInt`* are the published MT19937. The init returns 0 and leaves
    the context's count 0 and its 624 words already advanced once; each draw raises the count by 1. Seed 5489 gives
    `0xd091bb5c`, `0x22ae9ef6`, `0xe7e1faee`; seed 0 `0x8c7f0aac`, `0x97c4aa2f`, `0xb716a675`; seed `0xffffffff`
    `0x18fe69a3`, `0x1c924122`, `0xe991ec0c`.
  - *`sceGeGetMtx`* on an idle GE returns 0 for types 0 to 11 and writes 12 words, 16 for type 10, each with a zero top
    byte. Type 12 returns `0x80000102` and writes nothing.
- **PSP-3000 run of `ge-family-edges` (2026-12-23 UTC)**: one PSP-3000, XMB context, system software 6.61
  (operator-declared; PSPLink `pspver` reports 6.6.0), PSPLink v3.2.1, custom firmware ARK-5 5.2.0
  (operator-declared), case 215 in `tests/fixtures/psp_oracle/probe_ge_sample.c`, each launch on a fresh boot after a
  Nakagawa Link restart and the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). The cited launch is
  boot 365 at `c23ecf0e9` (`ge_family_edges.prx` sha256 `c25c42a6a19eda6351be6ba88c826d86160149e0b3b2296ebd3170a1303e49e5`): 469 records and the done record, all PASS,
  acceptance-eligible with 0 blockers. Boot 364 at `817ed5d55` had 60 of these cells. It gave the same buffer in
  58 of the 59 cells both launches have. The other, `nx-fan`, has four pixels of the system menu beside the shape on
  boot 365, so its value here is boot 364's. Boot 364 is not eligible, because one cell drew into the guard row behind
  the buffer; that cell is replaced. The raw envelopes and host0 logs stay in the private run directories.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-GE-FAMILY-002` | all 78 cells (`ls-*`, `lg-*`, `rs-*`, `cut-*`, `nx-*`) | `vram-restore`; Gouraud shading, textures and culling where a plane cuts; REGION1 with other formats and strides; type 7 after a light, fog or texture size command | MEASURED: 469 records and the done record, all PASS |

  What it establishes:
  - *PRIM type 7 (#5776).* It goes on with the vertices as the PRIM before it left them. A world or view matrix, viewport
    or offset set in between moves only the new vertices, a texture scale only their texture coordinates, and a new
    vertex format is read for them alone. A shade mode set in between has no effect. The primitive also goes on between
    through and transform mode, over two PRIMs of type 7 in a row, and in the next display list.
  - *The drawing region's start (REGION1, #5717).* The picture moves up by the start's y and left by its x rounded up to
    a multiple of 4, and pixels before the start are not drawn. With an odd x, each aligned group of four columns is
    also mirrored: a pixel moves from column c to `c ^ 3` before the shift. With an even x, 18 among them, it is not.
    With an x that is no multiple of 4, the drawn pixels of the group of four that x lies in land at the right edge of
    the 64 pixel wide buffer instead, 15 rows further down than the others: one to three columns (x 17, 18 and 19 were
    tried there; the sprite of `rs-spr-1-0` has no pixel in that group). The native selftest applies this rule to the
    picture drawn with a start of 0 and gets the PSP's buffer in all 16 `rs-*` cells. `ge.c` also draws those lists
    directly. The Vulkan renderer leaves every draw under a start to it.
  - *A flat triangle that the near plane cuts (#5717), with clipping on.* Let P be the last visible corner before the
    outline leaves, L the point where it leaves and E the one where it comes back. The triangle P, L, E has the colour
    interpolated at L, the rest the one at E, and the two meet along P-E. Half way between `ff` and `00` the colour is
    `7f`. A corner past the far plane cuts nothing here, where the viewport maps every depth to one value.
  - *Long sloped lines (#5777).* A line lights the same pixels from either end. Each end is kept in sixteenths of a
    pixel, counted from the viewport's centre and cut off towards it. At the centre of each pixel along the line the
    row is the one that the line's value lies in. That gives every pixel of all 33 lines, 58 to 3760 pixels long;
    rounding the ends to the nearest or to the lower sixteenth does not. The viewport centres were 2048 and 3832.
- **PSP-3000 runs of `ge-corner-grid` (2026-12-23 UTC)**: the same PSP-3000 and setup as the two entries around this
  one, XMB context, case 217 in `tests/fixtures/psp_oracle/probe_ge_sample.c`. The cited launch is boot 368 at
  `a666efccc` (`ge_corner_grid.prx` sha256 `cf37d062b926e76da6acf81ed531a5c72b121fa8682f54378b6ced740d70a340`):
  289 records and the done record, all PASS, acceptance-eligible with 0 blockers. Boot 367 at `c004b7cc8`, also eligible,
  had the first 24 of the 48 cells and gave the same buffers.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-GE-FAMILY-003` | all 48 cells (`sn-*`) | `vram-restore`; w other than 1; which texel a sprite's extra column shows | MEASURED: 289 records and the done record, all PASS |

  Each cell draws 16 rectangles, one edge of which passes a pixel's centre in steps of 1/64 pixel: the left or top edge,
  and in the `sn-end-*` cells the right or bottom one. What it establishes, for triangles and sprites alike:
  - *Through mode.* A corner is rounded down to a sixteenth of a pixel.
  - *Transform mode.* The position times the viewport's scale is first cut off, towards the viewport's centre, at the
    last of the 16 significant bits of the larger operand of the addition; the sum is then rounded down to a sixteenth.
    With the centre at 2048 or 3000 that last bit is a sixteenth, so a corner left of or above the centre moves towards
    it. With the centre at 1000 it is 1/64, and only the rounding down shows. A negative scale changes nothing.
  - *Which pixels are lit.* A pixel is lit when its centre is not before the rounded left or top edge and lies before the
    rounded right or bottom one. There is one exception: the left edge of a sprite, in both modes, still lights the
    pixel when it is one sixteenth past the centre.

  Runtime comparison: both renderers follow these rules (`ge_corner_snap`, `line_end_grid` and `ge_sprite_columns` in
  `src/rt/ge_shared.h`). A corner with a w other than 1 follows them too, with 1/w to 17 significant bits
  (`ge_corner_rw`). That fits the eight corners of `ge-exact-rest`'s `persp0` and `persp1`: the one with w 3 lands a
  sixteenth beside its pixel, the others on it (#5832, #6099). It does not fit 25 of the 64 corners of
  `ge-exact-steps`.

  The native selftest runs the 221 lists of PSP-GE-FAMILY-001, -002 and -003 through the software renderer, which
  draws all of them as the PSP does. `gpu_coherence_selftest --case psp-family` runs them through the Vulkan renderer
  at render scale 1: 211 are drawn on the GPU and equal the PSP, 9 draw nothing on either, and `sp-one` is 1 off in a
  colour field.

- **PSP-3000 runs of `ge-family` (2026-12-23 UTC)**: one PSP-3000, XMB context, system software 6.61
  (operator-declared; PSPLink `pspver` reports 6.6.0), PSPLink v3.2.1, custom firmware ARK-5 5.2.0
  (operator-declared), case 210 in `tests/fixtures/psp_oracle/probe_ge_sample.c`, each launch on a fresh boot after a
  Nakagawa Link restart and the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). The cited launch is
  boot 360 at `96b5208f0` (`ge_family.prx` sha256 `a99356c7dcd22cf076bd53b324fefbbf8cecb0272d111ee177b75fe4f5998b1b`):
  476 records and the done record, all PASS, acceptance-eligible with 0 blockers. Boot 359 at `1038ca062` gave the same
  window in all 95 cells and is not eligible, only because the system menu drew a frame during its last check of the
  restored video memory. Boots 355 and 356 at `c85e8631b` gave the same windows in the first 75 cells. The raw
  envelopes and host0 logs stay in the private run directories.

  The menu owns the frame buffer that the cells draw in (video memory 0x100000 to 0x1027ff, saved and put back). Each
  cell draws again when a guard row shows that the menu drew in between. Pixels of the menu can still be counted outside
  the window, in one cell of a launch: `ix-16-odd` on boot 356 (199), `tx-sw-c32` on boot 359 (378) and `al-dxt1` on
  boot 360 (199). The same cells counted 0 in the other launches, and every window is the same in all of them.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-GE-FAMILY-001` | all 95 cells (`cu-*`, `sc-*`, `rg-*`, `ix-*`, `vf-*`, `tx-*`, `al-*`, `gb-*`, `nf-*`, `ma-*`, `sp-*`, `zb-*`, `ln-*`, `eq-*`) and `ge-family-done` | the time a list took, the pixels counted outside the window | MEASURED |

  The native selftest compares every cell with the software renderer and names each difference. What the last twenty
  cells establish:
  - *Material colours (#5669).* The ambient and the diffuse colour are separate, in whichever order they are set, with
    and without lighting. MATERIALUPDATE does nothing for vertices without a colour.
  - *Separate highlights (#5671).* With LIGHTMODE 1 the highlight is added after the texture, in MODULATE and in
    REPLACE. Without a texture both modes give the same colour.
  - *Depth buffer at the end of video memory (#5670).* A 256-wide depth buffer at 0x1E0000, whose 256 rows end with
    video memory, draws like one at 0x1C0000.
  - *Long lines (#5674).* A line more than 3,700 pixels long is drawn to its end, from either end and on a slope.
  - *DXT (#5608).* A block with two equal colours has three colours and black in DXT1, DXT3 and DXT5. The alpha of
    DXT1's black texel is 0.

- **PSP-3000 runs of `hle-io-open-cells` and `cpu-edges` (2026-12-22 UTC)**: one PSP-3000, XMB context, three
  launches of each case, one launch per boot after the `transport-write` preflight (PSP-TRANSPORT-001 is not
  re-cited): `hle-io-open-cells` on boots 335, 337 and 339, `cpu-edges` on boots 336, 338 and 340. Boot 335 was found idle;
  each later boot followed a Nakagawa Link restart. A first `cpu-edges` attempt on boot 336
  stopped while the link was starting, before any module was loaded; the launch cited for that boot followed it. No
  physical step was needed. Firmware identity: system software
  6.61 (operator-declared); PSPLink `pspver` reports 6.6.0 in the XMB context; custom firmware ARK-5 5.2.0
  (operator-declared, not read by a tool); PSPLink v3.2.1 built from `pspdev/psplinkusb` `7a0035d9`. The first
  two launches of each case were built from `f9cb9ff68` and the third from `cd8d0a20f`, which adds progress steps to case 208 and
  leaves its measured calls, their order and its records as they were: case 208 in `tests/fixtures/psp_oracle/probe_hle_measure.c` (82 records and the done record) and
  case 209 in `tests/fixtures/psp_oracle/probe_hle_issues.c` (37 records and the done record). All six envelopes are
  acceptance-eligible with 0 blockers (evidence class `PSP_HARDWARE`), every record is PASS, and every stream ends
  COMPLETE PASS. The three `hle-io-open-cells` streams give the same return values and positions. They differ only in
  how many polls the nine `io-flash-async-*` requests took: 2 in the first two launches and 1 in the third, whose
  build writes a progress step before the first poll. So the poll count is not cited. The three `cpu-edges` streams
  are identical except the measured counts and times of `count-rate-222` and `count-rate-333`. The probe removed its `ms0:/NKIOSK03`
  directory each time. The raw envelopes and host0 logs stay in the private run directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-22) |
  | --- | --- | --- | --- |
  | `PSP-HLE-IO-OPEN-001` | `io-open-*`, `io-seek-*`, `io-ioctl-ms-*`, `io-write-async-*`, `io-flash-*`, `io-host-*`, `hle-io-open-cells-done` | writes on `flash0:` (never attempted), `disc0:` and UMD devices, the poll counts of `io-flash-async-*`, the high word of a refused seek on fonts other than `ltn0.pgf` | MEASURED: 82 records and the done record, all PASS, three times |
  | `PSP-CPU-EDGES-001` | `div-*`, `divu-*`, `llsc-*`, `mtic-*`, `count-rate-*`, `registry-close*`, `cpu-edges-done` | a system-timer interrupt's acknowledge, `sceRegOpenRegistry` with an invalid mode (neither was attempted) | MEASURED: 37 records and the done record, all PASS, three times |

  What `hle-io-open-cells` establishes (#2811), with a 16-byte probe-owned file:
  - *Read-only creates.* `ms0:` and `fatms0:` answer alike. `PSP_O_RDONLY | PSP_O_CREAT` opens an existing file and is
    `0x80010016` on a missing one. With `PSP_O_APPEND` or with `PSP_O_TRUNC` it is `0x80010016` on an existing and on a
    missing file. With `PSP_O_EXCL` it is `0x80010011` on an existing file, `0x80010016` on a missing one and
    `0x80010002` under a missing directory. Nothing was created or cut.
  - *Truncating opens.* `PSP_O_RDONLY | PSP_O_TRUNC` on an existing file (both names) and `PSP_O_RDWR | PSP_O_TRUNC |
    PSP_O_APPEND` on an existing `ms0:` file are `0x80010016`; the file keeps its 16 bytes.
  - *Seeks on a read-only descriptor.* On `ms0:` and `fatms0:` a destination of `0x100000000` or more, from any
    whence, and `SEEK_SET` -1 return `0x80010016` (high word `0xffffffff`) and leave the position at 8; size+16 is
    reached. A `host0:` file (PSPLink's USB file system, not a game device) reaches every 64-bit destination up to
    `0x7fffffffffffffff` and returns -1 for `SEEK_SET` -1.
  - *`sceIoIoctl` on an `ms0:` file.* All 17 calls return `0x80020325` and change neither the output nor the position:
    `0x01010005` with `SEEK_CUR`, `SEEK_END`, a nonzero reserved word, a 12-byte or no input; `0x01020004` with a 2-byte
    output or an input; `0x01020007` with a 4-byte output; `0x01030008` with an input; `0x01020001`, `0x01020002`,
    `0x01d20001`, `0x01f30003`, `0x01f100a6`; and the PGD commands `0x04100001`, `0x04100002` and `0x04100010` on this
    file, which is not a PGD and was opened without the protected-file flag.
  - *`sceIoWriteAsync` on a `PSP_O_RDONLY` descriptor* returns `0x80020323` at once on `fatms0:` and `host0:`, as on
    `ms0:`; the file is unchanged.
  - *`flash0:` asynchronous seeks* (`ltn0.pgf`, opened read-only). The call returns 0 and the request completes with
    the direct call's answer: 16 for `SEEK_SET` 16; otherwise `0x80010016`, position unchanged, with high word 0 for
    `0x100000000` and `0xffffffff` for size+16, -1, `SEEK_CUR` -9 and `SEEK_END` +16. `sceIoLseek32Async` matches.
  - *Other fonts.* `ltn8.pgf`, `jpn0.pgf` and `kr0.pgf` refuse size+16, -1, `SEEK_END` +16 and `0x100000000` with
    `0x80010016` and keep the position, as `ltn0.pgf` does.

  What `cpu-edges` establishes (#3915):
  - *`div` and `divu`.* A zero divisor leaves HI = rs. `div` then leaves LO 1 for a negative rs and `0xffffffff`
    otherwise; `divu` leaves LO `0xffff` for rs up to `0xffff` and `0xffffffff` from `0x10000`. `0x80000000 / -1`
    leaves LO `0x80000000` and HI 0. The values HI and LO held before make no difference.
  - *`ll`/`sc`.* `sc` stores and writes 1 in 8 of 8 trials with nothing between, after a store to the same word and
    after a store to the next word; it writes 0 and stores nothing in 8 of 8 trials after a `sceKernelGetThreadId`
    call and after a 1 ms `sceKernelDelayThread`.
  - *`mfic`/`mtic`.* With interrupts enabled the interrupt-enable word reads 1 and Status `0x00088601`. `mtic` of 0
    clears Status.IE: the next instruction reads `0x00088600`, and the word reads 0. Writing 1 back restores both.
    Inside `sceKernelCpuSuspendIntr` the word is 0 and Status `0x00088600`. So the word and Status.IE are one state.
  - *COP0 Count* advances once per CPU clock cycle: 220.8 to 221.1 counts per system-clock microsecond at 222 MHz
    and 331.2 to 331.6 at 333 MHz, over windows of about 0.1 s.
  - *`sceRegCloseRegistry`* returns `0x80082715` for a handle already closed and for the forged handle `0xffffffff`.
    That is not the `0x8008272E` that `sceRegGetKeysNum` gives a forged handle.

- **PSP-3000 runs of `hle-intr-order` (2026-12-23 UTC)**: one PSP-3000, XMB context, system software 6.61
  (operator-declared; PSPLink `pspver` reports 6.6.0), PSPLink v3.2.1, custom firmware ARK-5 5.2.0
  (operator-declared), case 216 in `tests/fixtures/psp_oracle/probe_hle_issues.c`, each launch on a fresh boot after a
  Nakagawa Link restart and the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). The cited launch is
  boot 363 at `6f5ee9fbc` (`hle_intr_order.prx` sha256
  `3933700e2e06c823283d9c56f9c7e9bf30f42e2e20ca38558528df12f2a67faf`): 38 records and the done record, all PASS,
  acceptance-eligible with 0 blockers. Boots 361 and 362 at `e213860bb`, also eligible, gave the same order in every
  pass but one: on boot 362 the thread woke 3.2 ms after its VBLANK, too late for the 3 ms alarm of
  `mask-alarm-again-p2`, and the probe asked for a wrapped delay. That cell now uses 5 ms, and a pass that starts too
  late is a FAIL record. The raw envelopes and host0 logs stay in the private run directories.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-HLE-INTR-002` | `vbl-register`, `free-*`, `mask-*`, `hold-*`, `vbl-release` | `hle-intr-order-done`; the game context; two timers with the same due time; more than one timer together with a VBLANK; the VCOUNT a timer's handler reads before the window's VBLANK; GE and other interrupts | MEASURED: 38 records and the done record, all PASS |

  What it establishes (#325), in all three passes of each cell and on all three boots:
  - *A VBLANK and an alarm that came due inside one `sceKernelCpuSuspendIntr` window:* the alarm's handler runs first
    and the VBLANK's 60 to 130 us later, whether the alarm was due before the VBLANK or after it (18 of 18 windows).
  - *Two timers that came due inside a window* run in the order of their due times, about 9 us apart: two alarms in
    either order of setting them, and an alarm and a VTimer either way round.
  - *The resume.* The first pending handler runs before the statement after `sceKernelCpuResumeIntr`.
  - *An alarm that reschedules itself and fell behind* gets one call at the resume. Its other late calls follow about
    215 us apart, and the interrupted thread runs in between. A call that is not late comes at its scheduled time.
  - *Handlers do not nest.* An alarm due inside a 3 ms VBLANK handler, a VBLANK inside a 3 ms alarm handler and an
    alarm inside another alarm's handler each run after that handler has returned, 70 to 220 us later.

  Runtime comparison: `src/rt/sched.c` ran a VBLANK before every due alarm. At the resume of a window that owes a
  VBLANK it now runs the due timers first, by due time and one call each
  (`test_alarms_of_a_masked_window_run_before_its_vblank` and
  `test_each_due_timer_of_a_masked_window_runs_once_before_its_vblank` in `tests/native/sched_selftest.c`). Which of
  the two a PSP takes first when both come due with interrupts enabled is a matter of time order there, and stays as it
  was here. The other rows match in order, with one difference: a rescheduling alarm that fell behind
  (`mask-alarm-again`) makes all its late calls here before `sceKernelCpuResumeIntr` returns, with no time for the
  interrupted thread between them. That predates this change and stays open in #325. Three things are this runtime's
  choice and not measured: several timers before one VBLANK, a GE completion that waited in the window running after its
  VBLANK and so after those timers, and a timer's handler reading the VCOUNT that the resume has already credited.

- **PSP-3000 run of `ge-time-all` (2026-12-26 UTC), captured, not complete**: one PSP-3000, game context, one launch
  on boot 448, case 1275 in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `969cd62103ff`. It runs the five
  `ge-time` cases in one launch. It wrote 250 records and the done record: 249 PASS (the done record included), 1
  TIMEOUT (`8888-512-x4`) and 1 SKIP (`skipped`), and stopped there. Not acceptance-eligible: the registered list has
  no row `skipped`, and the cells after it are missing. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-GE-TIME-006` | the 246 PASS cells of fill, through mode and textures up to `8888-512-x2` (boot 448) | what was not reached: the textures after `8888-512-x4`, all vertex and patch cells, palettes, texture switches, transformed triangles and block transfers; another console | CAPTURED: 249 PASS, 1 TIMEOUT, 1 SKIP |

  *Why it stopped.* This probe waited at most 0.2 s for a list, and the small list of `8888-512-x4` takes 0.26 s (boot
  474). So the limit was too short, as in `ge-time-texture`.

  What it is good for (#6092): it repeats every cell that the later single cases measured in these three groups. The
  two runs are on two boots, two days apart.

  | Cells in both | Number | Median difference | Largest |
  | --- | --- | --- | --- |
  | fill, against boot 476 | 126 | 0.17 % | 1.8 % (`w4-8888`) |
  | through mode, against boot 472 | 64 | 0.20 % | 4.1 % (`tri-pf-uvf`) |
  | textures, against boot 474 | 56 | 0.30 % | 6.8 % (`8888s-64-lin`) |

  Of all 246 cells 208 agree within 1 % and 9 differ by more than 3 %, seven of them textures of more than 8 KiB. The
  values are those under `ge-time-fill`, `ge-time-through` and `ge-time-texture`.
- **PSP-3000 run of `scratch-costs` (2026-12-26 UTC), captured, not measured**: one PSP-3000, game context, one launch
  on boot 418, case 287 in `tests/fixtures/psp_oracle/probe_hle_issues.c` at `ba5ee0973e03`. It ran to its end, but
  says nothing about the scratchpad (#6092): `sceKernelCreateThread` refuses the attribute that asks for it, 0x8000,
  from a user program with `0x80020191`. So `scratch-thread-222` is HANG and `scratch-thread-333` SKIP, and the run is
  not acceptance-eligible. The clocks and the two rows of loads from cached RAM ran. The case has to be asked again
  from a thread without that attribute. The raw log stays private.
- **PSP-3000 run of `ge-exact-steps` (2026-12-26 UTC)**: one PSP-3000, game context, one launch on boot 446, case 289
  in `tests/fixtures/psp_oracle/probe_ge_sample.c` at `3ed18538d26b`. Complete and acceptance-eligible: 1,195 records
  and the done record, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-GE-EXACT-007` | `pw-*`, `pu-*`, `pa-*`, `gt-*`, `gl-*`, `pc*`, `ge-exact-steps-done` (boot 446) | projected textures; smoothing and smaller texture levels; what 1/w is for any other w; another console | MEASURED: 1,195 records and the done record, all PASS |

  What it establishes (#6099): how far the steps under `ge-exact-rest` (`PSP-GE-EXACT-006`) hold. The pictures are raw
  and were compared with the rule afterwards.

  - *Smooth triangles,* `gt-*`. All 3,763 pixels are as the rule says, and no other pixel is drawn. The colours do not
    start from the leftmost corner, but from an end of the edge that joins the top corner and the bottom one: its left
    end when the third corner lies right of that edge, its right end when it lies left. Only `gt-0` has it on the left.
    From the leftmost corner 155 of its 1,375 pixels would be one step off.
  - *Lines,* `gl-*`. To the left, down, up and sloped, 741 of 745 pixels have the colour of the same step along the longer
    axis. In each of the two steep ones red is one lower than that in 2 pixels.
  - *Textures in perspective,* `pw-*`, `pu-*`, `pa-1`, `pa-3`: 11 pictures, 45,056 pixels. The 15-bit values hold for a
    w that differs 1000 times, for a w of 1/64, for one w everywhere, and for coordinates below 0 and 100 repeats
    out. With the corners where the last point puts them, the rule misses 1,093 pixels with a 1/(1/w) of 16 bits and
    1,505 with an exact one. With values of 14 or 16 bits it would miss 5,681 or 4,304; steps of 10 or 12 bits instead
    of 11 change less than 1 %. Of the 1,093, 730 lie in `pu-100`, by up to four texels, and 333 in `pu-narrow` and
    `pu-8`, by one.
  - *A coordinate is cut to a sixteenth of a texel towards 0* before it is rounded down, in through mode too. Without
    that cut `pu-neg` misses 278 pixels instead of 4, and `pa-thru-neg` 256 instead of none.
  - *Corners with a w other than 1,* `pc`: 64 squares, each with a corner at a pixel's centre. The pixel is drawn when the
    corner stays there, and is not when it moves a sixteenth towards the viewport's centre. Of w = 3, 5, 7 to 129 it stays
    for 13: 5, 11, 15, 29, 43, 53, 59, 71, 95, 105, 109, 111 and 113. So the PSP's 1/w is not the quotient rounded to a
    fixed number of bits: for 8 to 24 bits at least 17 of the 64 squares come out wrong. The textures fit the same
    places: the corner moves for w 3, 37, 83, 701 and 1000, and stays for 2.5, 5, 11, 16, 30 and 64.

  Runtime comparison: `src/rt/ge_shared.h` follows the first four points, with an exact 1/(1/w). It rounds a corner's 1/w to
  17 bits (`ge_corner_rw`), which puts 25 of the 64 squares a sixteenth of a pixel beside the PSP's (#5832).
- **PSP-3000 run of `thread-costs` (2026-12-26), captured, not measured**: one PSP-3000, game context, one launch on
  boot 400 of `ba5ee0973e03` (case 286, `tests/fixtures/psp_oracle/probe_hle_issues.c`, #6092): 80 records and the
  done record, all PASS. The runner did not count it as acceptance-eligible, only because the case had no registered
  completion contract. One run on one console; a later run under the contract can turn it into a measurement.

  Microseconds of system time that a `sceKernelDelayThread` and a `sceKernelWaitSema` that times out really took: the
  smallest, middle and largest of 15 readings.

  | Asked | 222 MHz, delay | 222 MHz, timeout | 333 MHz, delay | 333 MHz, timeout |
  | --- | --- | --- | --- | --- |
  | 1 | 13, 17, 260 | 22, 23, 28 | 9, 232, 237 | 14, 15, 18 |
  | 2 | 18, 251, 260 | 22, 23, 28 | 232, 235, 237 | 14, 16, 250 |
  | 5 | 250, 253, 263 | 27, 273, 279 | 233, 236, 315 | 244, 245, 251 |
  | 10 | 249, 254, 260 | 266, 276, 339 | 232, 234, 237 | 244, 245, 251 |
  | 20 | 250, 253, 379 | 266, 276, 361 | 233, 237, 238 | 239, 245, 251 |
  | 50 | 249, 258, 261 | 266, 269, 278 | 233, 234, 239 | 244, 247, 324 |
  | 100 | 249, 258, 262 | 267, 277, 279 | 232, 234, 238 | 243, 245, 250 |
  | 150 | 250, 253, 378 | 267, 275, 390 | 232, 236, 238 | 244, 245, 251 |
  | 200 | 250, 255, 320 | 266, 274, 390 | 232, 235, 238 | 243, 246, 251 |
  | 210 | 251, 255, 262 | 266, 273, 391 | 237, 238, 309 | 247, 249, 283 |
  | 250 | 291, 292, 380 | 306, 315, 362 | 277, 278, 483 | 287, 290, 291 |
  | 300 | 341, 347, 361 | 355, 360, 366 | 326, 327, 331 | 337, 338, 371 |
  | 400 | 440, 442, 448 | 456, 461, 463 | 427, 427, 430 | 437, 439, 442 |
  | 500 | 541, 546, 553 | 556, 563, 632 | 525, 530, 533 | 536, 538, 541 |
  | 700 | 740, 742, 748 | 758, 761, 779 | 727, 729, 732 | 737, 740, 742 |
  | 1000 | 1041, 1046, 1085 | 1057, 1064, 1108 | 1026, 1027, 1037 | 1037, 1040, 1041 |

  - *One rule fits.* With f the CPU clock in MHz, the middle reading of every delay of n >= 5 is within 3 microseconds of
    `max(n, 200 + 2500/f) + 9800/f`, and of every timeout within 4 of `max(n, 200 + 2600/f) + 13600/f`, but for the
    timeouts of 1 and 2 and the delays of 1 and 2, which can come back at once. The rule is a fit, not a reading of the
    system's code.
  - *Cycles, at 222 and at 333 MHz*, the middle reading less the row `empty`: a semaphore signal and poll that switch
    nothing 971 and 899; a wake-up and sleep round trip between two threads 3,357 and 3,314; a semaphore
    round trip 10,554 and 10,322, with VFPU threads 12,276 and 12,035; a thread created, started, ended, waited for and
    deleted 75,032 and 72,250. Both waits of the semaphore round trip have a time limit, so it also sets and clears
    two timers; a wait without a limit is not measured.

- **PSP-3000 run of `wait-kinds` (2026-12-26 UTC)**: one PSP-3000, game context, one launch on boot 426, case 288 in
  `tests/fixtures/psp_oracle/probe_hle_issues.c` at `f80526efb170`. Complete and acceptance-eligible: 50 records and the
  done record, all PASS. That commit is no ancestor of this tree, but the case's source is the same. The raw log stays
  private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-WAIT-KINDS-001` | `clock-*`, `cost-222-*`, `cost-333-*` (boot 426) | a wait that another thread ends; other lengths than 10 and 500 microseconds; another console | MEASURED: 50 records and the done record, all PASS |

  What it establishes (#6092, #6101): microseconds of system time from before the call to after it, or to the handler, the
  middle one of 15 readings.

  | Wait | 10 at 222 MHz | 500 at 222 MHz | 10 at 333 MHz | 500 at 333 MHz |
  | --- | --- | --- | --- | --- |
  | `sceKernelDelayThread` | 231 | 525 | 220 | 517 |
  | `sceKernelDelayThreadCB` | 230 | 525 | 219 | 517 |
  | `sceKernelDelaySysClockThread` | 230 | 525 | 221 | 517 |
  | `sceKernelDelaySysClockThreadCB` | 229 | 526 | 220 | 517 |
  | `sceKernelWaitSema`, timed out | 245 | 540 | 230 | 525 |
  | `sceKernelWaitEventFlag`, timed out | 240 | 538 | 227 | 523 |
  | `sceKernelReceiveMbx`, timed out | 244 | 538 | 228 | 524 |
  | `sceKernelWaitThreadEnd`, timed out | 240 | 534 | 227 | 522 |
  | `sceKernelSetAlarm`, to its handler | 269 | 538 | 244 | 525 |
  | `sceKernelSetVTimerHandler`, to its handler | 259 | 521 | 232 | 514 |

  - *Answers.* Every delay returns 0, every wait that times out `0x800201a8`, and every handler ran once.
  - *One rule fits.* With f the CPU clock in MHz, all four delays are within 2 microseconds of
    `max(n, 200 + 1200/f) + 5600/f`, and the timed-out semaphore wait is within 2 of `max(n, 200 + 1300/f) + 8700/f`; the
    other three timed waits are 1 to 5 shorter than that. The rule is a fit, not a reading of the system's code.
  - *`thread-costs` has 13 to 31 microseconds more* for the same waits. It reads COP0 Count through a kernel call right
    before each wait and this case doesn't, so its waits probably start with a colder cache.
  - *A limit has a price.* A semaphore round trip between two threads takes 10,821 cycles at 222 MHz and 10,787 at 333
    when both waits have a limit that isn't reached, and 6,929 and 6,781 without limits.

- **PSP-3000 run of `cpu-costs` (2026-12-26 UTC)**: one PSP-3000, game context, one launch on boot 424, case 285 in
  `tests/fixtures/psp_oracle/probe_hle_issues.c` at `f152eb5391f2`. Complete and acceptance-eligible: 232 records and the
  done record, all PASS, the eDRAM rows too. That commit is no ancestor of this tree; the case's source is the same but for
  `fpu-load-1nop-add`, which read a denormal in this run and now reads 1.0. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-CPU-COSTS-001` | `clock-*`, `cost-222-*`, `cost-333-*` (boot 424) | the cost of a single integer, FPU or VFPU instruction, of a load that hits the cache and of a write-back by range, which the readings can't tell from their noise; another console | MEASURED: 232 records and the done record, all PASS |

  What it establishes (#6092):
  - *How far a reading can be trusted.* An empty one takes about 44,500 cycles at 222 MHz and 43,500 at 333: that is the
    price of the two kernel calls that read COP0 Count. The 15 readings of half the rows lie more than 1,700 cycles apart.
    In 29 of the 110 rows the smallest reading is above the largest of the empty row at both clocks; the others say
    nothing about their cost.
  - *A row's own code is loaded anew at each reading* (inferred). The walk through 8 KiB of code costs about the same
    whether the code cache was emptied or not. `div-32nop-mflo`, `div-40nop-mflo` and `fpu-div-24nop` take one cycle an instruction
    and 62 or 66 for each 64 bytes of code, within 6 %, so they say nothing about a division. The loads and stores below
    carry 4 to 8 cycles a unit of this.

  Cycles a unit: the middle reading less the middle one of the empty row, by the units in it.

  | What | Row | 222 MHz | 333 MHz |
  | --- | --- | --- | --- |
  | a load that misses the data cache, each address from the load before | `miss-chase` | 82 | 77 |
  | the same, every load 4,160 bytes further | `miss-chase-far` | 95 | 91 |
  | the same as the first, the cache full of changed lines | `miss-chase-dirty` | 79 | 79 |
  | a load from each of 128 lines in a row | `miss-load-lines` | 73 | 71 |
  | a store to each of 128 lines in a row | `miss-store-lines` | 101 | 92 |
  | an uncached load, each address from the load before | `uncached-chase` | 61 | 57 |
  | the same, every load 4,160 bytes further | `uncached-chase-far` | 77 | 75 |
  | uncached loads of 64 words in a row | `uncached-load-words` | 48 | 56 |
  | a load from eDRAM that misses the data cache | `vram-miss-chase` | 60 | 60 |
  | an uncached load from eDRAM | `vram-uncached-chase` | 49 | 53 |
  | a store to each of 128 lines of eDRAM | `vram-store-lines` | 68 | 60 |
  | a jump to the next 64 bytes of code | `code-hit` | 62 | 66 |
  | the same, the code cache emptied before | `code-miss` | 64 | 54 |
  | `sceKernelGetThreadId` | `call-get-thread-id` | 151 | 197 |
  | `sceKernelGetSystemTimeLow` | `call-system-time` | 161 | 172 |
  | `sceKernelDcacheWritebackAll`, nothing changed | `writeback-all-clean` | 3,874 | 3,598 |
  | the same, 16 KiB changed | `writeback-all-dirty` | 2,902 | 4,836 |
  | `sceKernelDcacheWritebackInvalidateAll`, 16 KiB changed | `writeback-invalidate-all-dirty` | 1,598 | 1,336 |
  | `sceKernelIcacheInvalidateAll` | `code-invalidate-all` | 5,392 | 5,558 |

- **PSP-3000 run of `hle-font-faults` (2026-12-26), captured; it hung the console and is never run again**: one
  PSP-3000, game context, one launch on boot 408 of `a5d6c0abb94c` (case 251,
  `tests/fixtures/psp_oracle/probe_hle_measure.c`, #6094), with a game's font library resident. 25 records came, then
  `sceFontOpenUserMemory` with a font's handle as the library never returned. No thread of the program ran again, the
  guard thread of better priority included, while the kernel's heartbeat went on; the console needed a power cycle.
  There is no completion record, so nothing here is a measurement.

  | Call | What came back |
  | --- | --- |
  | `sceFontNewLib` without a function to free with | 0, error `0x80460003` |
  | `sceFontOpenUserMemory` at NULL, or with a size of 0 | 0, error `0x80460003` |
  | `sceFontOpenUserMemory` with 16 bytes, or half of the font | a handle, error 0 |
  | `sceFontGetCharInfo`, `sceFontGetFontInfo`, `sceFontGetCharGlyphImage` with a NULL output | `0x80460003` |
  | `sceFontGetCharGlyphImage` with the pixel format 5 or 255 | 0, and no byte is drawn |
  | `sceFontGetFontInfo` on a closed font whose memory was cleared, or on zeros | `0x8046000b` |
  | `sceFontClose` on such a font, on zeros, or on the library | 0 |
  | `sceFontOpen` with a font as the library | 0, error `0x80460003` |
  | `sceFontOpenUserMemory` with 4 KiB of zeros; an image without a buffer; a character of a cleared font, of zeros or of the library; an image of a cleared font or of the library; the library's info | `HANG` (the guard ended the thread) |

- **PSP-3000 run of `vcodec-words` (2026-12-26 UTC), captured, not measured**: one PSP-3000, game context, one launch on
  boot 414 of `a45e344a5fce` (case 160, `tests/fixtures/psp_oracle/probe.c`, #286): complete, 977 records, 96 PASS and
  881 SKIP. The decoder refused the case's made-up pictures, so the rows that need a picture are SKIP and the runner did
  not count the run as acceptance-eligible. The raw log stays private.

  What came back; +n is the word at byte n of the context, or of the work area for the last calls:

  | Call | Answer and words |
  | --- | --- |
  | `sceVideocodecOpen`, type 0 | 0; +0 `0x05100601`, +8 1, +24 `0x8344` |
  | the same, type 1 | `0x80628001`; +0 `0x05100601`, +8 `0x80000000`, +24 `0x264c` |
  | `sceVideocodecGetEDRAM` | 0; +92 the address, +20 the address rounded up to 64 |
  | `sceVideocodecInit` | 0; +8 0, +12 the word at +20 for type 0 and 8 more for type 1 |
  | `sceVideocodecSetMemory` | 0; no word changes |
  | `sceVideocodecStop` with nothing decoded | `0x806201fe` for type 0, 0 for type 1 |
  | `sceVideocodecDecode` of the made-up pictures, 480 and 464 wide | `0x80628001`; +8 -6 |
  | `sceVideocodecStop` after that, `sceVideocodecReleaseEDRAM`, `sceVideocodecDelete` | 0; the release clears +20 and +92 |
  | `sceAudiocodecCheckNeedMem` for `0x1000`, the halfword at +40 being 0 | `0x807f00fd`; +8 `0x20f`, +52 32000, +64 8 |
  | the same with `0x5c28` | 0; +16 `0x7bc0`, +52 44100, +60 2, +64 `0x2e8` |
  | the same with `0x5c5c` | 0; +16 `0x1f6c0`, +52 48000, +60 7, +64 `0x2e8` |
  | the same for `0x1001` and `0x1002` | 0; +16 `0x3de0` and `0x3b68` |

  `sceMpegBaseCscInit` returned 0. Nothing came back about a decoded picture, its eight bands or their colour conversion:
  that needs a stream the decoder takes.

- **PSP-3000 single-case run of `hle-io-seek-edges` (2026-11-11 UTC)**: one PSP-3000, XMB context, one launch on
  its own boot (boot 192) after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Firmware
  identity: console PSP-3000; system software 6.61 (operator-declared; `flash0:/vsh/etc/version.txt` read
  `release:6.61:` on 2026-11-10, before the custom firmware update); PSPLink `pspver` printed `0x06060010` ("6.6.0")
  in the XMB context on this boot, which the runner records as 6.6.0; custom firmware ARK-5 with cIPL, version 5.2.0
  (operator-declared, updated from 5.1.0 on 2026-11-10, not read by a tool); PSPLink v3.2.1 built from
  `pspdev/psplinkusb` `7a0035d9` on the host and the console. `hle-io-seek-edges` (case 186,
  `tests/fixtures/psp_oracle/probe_hle_measure.c`) at `1a5157e37`, 23 records and the done record. The envelope is
  acceptance-eligible with 0 blockers (evidence class `PSP_HARDWARE`), every record is PASS, the stream ends
  COMPLETE PASS, and the PSP stayed qualified on boot 192 afterwards. The probe created its own `ms0:/NKIOSK02`
  and removed it (the check after removal opened nothing, `0x80010002`). The raw envelope and host0 log stay in
  the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-11) |
  | --- | --- | --- | --- |
  | `PSP-HLE-IO-SEEK-002` | `io-edge-flash-*`, `io-edge-ms-*`, `hle-io-seek-edges-done` (boot 192) | other flash0 files, other devices, descriptors opened for writing, an asynchronous write that is queued (none was) | MEASURED: 23 records and the done record, all PASS |

  What the cells establish, for `flash0:/font/ltn0.pgf` opened `PSP_O_RDONLY` and a probe-owned Memory Stick file
  only. The position was 8 before every seek.
  - *Refused seeks.* All 14 out-of-range seeks return `0x80010016` and leave the position at 8: 64-bit `SEEK_CUR`
    -9, to size+16, to `0xFFFFFFFF` and to `0x100000000`; 32-bit `sceIoLseek32` `SEEK_CUR` -9 and to size+16;
    64-bit `SEEK_SET` `0x100000001`, `0x200000000`, `0x7FFFFFFFFFFFFFFF`, `0x7FFFFFFF`, `0x80000000` and
    `0xFFFFFFFE`; 64-bit `SEEK_END` to `0xFFFFFFFF` and to `0x100000000`. `SEEK_SET` `0x10000` succeeds (returns
    `0x10000`, position `0x10000`).
  - *High word of a refused 64-bit seek.* `0xffffffff` (the error sign-extended) for `SEEK_CUR` -9, `SEEK_CUR` to
    size+16 and `SEEK_SET` `0x7FFFFFFF`; `0` for the other nine 64-bit refusals (every target at or above
    `0x80000000` reached by `SEEK_SET`, `SEEK_CUR` or `SEEK_END`). With the `hle-io-seek` cells this fits a
    refusal whose high word is 0 exactly when the requested target is at or above `0x80000000`.
  - *`PSP_O_RDONLY|PSP_O_CREAT` on an existing file* opens it; a 4-byte `sceIoWrite` returns `0x80020323`, the
    close returns 0, and the file is unchanged.
  - *`PSP_O_RDONLY|PSP_O_CREAT|PSP_O_TRUNC` on an existing file* is refused with `0x80010016`; the file keeps its
    16 bytes.
  - *`PSP_O_RDONLY|PSP_O_CREAT|PSP_O_EXCL` on a missing name* is refused with `0x80010016`; nothing is created
    (`sceIoGetstat` `0x80010002`).
  - *`sceIoWriteAsync` of 4 bytes on a `PSP_O_RDONLY` descriptor* returns `0x80020323` at once and queues nothing,
    so no poll or wait was made; the close returns 0.

- **PSP-3000 single-case run of `sas-key` (2026-12-25 UTC)**: one PSP-3000, game context (standalone PSPLink), one
  launch on boot 374, 17:30:38 to 17:30:51 UTC, after the `transport-write` preflight passed. Firmware: system software
  6.61, which PSPLink reports as 6.6.1; custom firmware ARK 5.3.1 (operator-declared). `sas-key` (case 218,
  `run_sas_key` in `tests/fixtures/psp_oracle/probe.c`) at `972c8d53f`: complete, 13 of 13 records, acceptance-eligible
  with 0 blockers, teardown PASS, no exception, runner status 0. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-25) |
  | --- | --- | --- | --- |
  | `PSP-SAS-005` | `sas-key-*` (boot 374) | sounds set over a PCM or noise voice, on a paused voice or in the release; what follows the first sound's end; other pitches; another console | MEASURED: 13 of 13 records |

  The values are listed under [PSP-SAS-005 capture 2026-12-25](#psp-sas-005-capture-2026-12-25).

- **PSP-3000 single-case run of `sas-next` (2026-12-26 UTC)**: the same PSP-3000, game context, one launch on boot 376,
  started at 01:11:51 UTC, after an acceptance-eligible `transport-write`. System software 6.61, which PSPLink reports as
  6.6.1; custom firmware ARK 5.3.1 (operator-declared). `sas-next` (case 219, `run_sas_next` in
  `tests/fixtures/psp_oracle/probe.c`) at `3cac63e9f808`: complete, 12 of 12 records, acceptance-eligible, idle and no
  exception afterwards. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-SAS-006` | `sas-next-*` (boot 376) | sounds set over a PCM or noise voice, on a paused voice or in the release; a key-off on a voice that is off for another reason than its sound's end (PSP-SAS-002 has it for one its envelope stopped); other pitches; another console | MEASURED: 12 of 12 records |

  The values are listed under [PSP-SAS-006 capture 2026-12-26](#psp-sas-006-capture-2026-12-26).

- **PSP-3000 single-case run of `sas-off` (2026-12-26 UTC)**: one PSP-3000, game context, one launch on boot 380.
  `sas-off` (case 220, `run_sas_off` in `tests/fixtures/psp_oracle/probe.c`) at `8de513651dc8`: complete, 8 of 8
  records, all PASS, acceptance-eligible. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-SAS-007` | `sas-off-*` (boot 380) | a key-off right after a key-on without a sound, with no grain between; a paused voice that is off or in its release; PCM and noise voices that play; another console | MEASURED: 8 of 8 records |

  The values are listed under [PSP-SAS-007 capture 2026-12-26](#psp-sas-007-capture-2026-12-26).

- **PSP-3000 single-case run of `at3-calls` (night of 2026-12-25 to 26 UTC)**: one PSP-3000, game context, one launch on
  boot 386. `at3-calls` (case 222, `run_at3_calls` in `tests/fixtures/psp_oracle/probe.c`) at `b375f7430bfb`: complete,
  227 of 227 records, all PASS. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-AT3-004` | `at3-calls-*` (boot 386) | ATRAC3plus tracks; mono tracks; the halfway, second-buffer and seek calls; a loop count above 1 on a stream; another console | MEASURED: 227 of 227 records |

  The values are listed under [PSP-AT3-004 capture 2026-12-26](#psp-at3-004-capture-2026-12-26).

- **PSP-3000 single-case runs of `sas-rest` and `audio-chan` (night of 2026-12-25 to 26 UTC)**: one PSP-3000, game
  context, one launch each. `sas-rest` (case 221, `run_sas_rest` in `tests/fixtures/psp_oracle/probe.c`) at
  `8b0da842ec60` on boot 382: complete, 234 of 234 records, all PASS. `audio-chan` (case 223, `run_audio_chan`) at
  `b375f7430bfb` on boot 384: complete, 8 of 8 records, all PASS, acceptance-eligible. The raw logs stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-SAS-008` | `sas-rest-*` (boot 382) | noise with a pitch or a pause; an effect with a delay or feedback set; a PCM voice at pitch 0; another console | MEASURED: 234 of 234 records |
  | `PSP-HLE-AUDIO-CHAN-001` | `audio-chan-*` (boot 384) | the same calls while a thread waits; Output2 and SRC; a bad format while a block plays; another console | MEASURED: 8 of 8 records |

  The values are listed under [PSP-SAS-008 capture 2026-12-26](#psp-sas-008-capture-2026-12-26) and
  [PSP-HLE-AUDIO-CHAN-001 capture 2026-12-26](#psp-hle-audio-chan-001-capture-2026-12-26).

- **PSP-3000 single-case run of `sas-mix` (2026-11-12 UTC)**: one PSP-3000, game context (entered from the XMB by one `nkctl --owner-present game-context` soft reset, the owner at the console), one launch on its own boot (boot 197) after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Firmware identity: console
  PSP-3000; system software 6.61 (operator-declared; `flash0:/vsh/etc/version.txt` read `release:6.61:` on
  2026-11-10); PSPLink `pspver` printed `0x06060110` ("6.6.1") in the game context on this boot, which the runner
  records as 6.6.1; custom firmware ARK-5 with cIPL, version 5.2.0 (operator-declared, not read by a tool); PSPLink
  v3.2.1 built from `pspdev/psplinkusb` `7a0035d9`. `sas-mix` (case 155, `run_sas_mix` in
  `tests/fixtures/psp_oracle/probe.c`) at `3872796c`, 204 cells and the done record (out0 `0xcc`). The envelope is
  acceptance-eligible with 0 blockers (evidence class `PSP_HARDWARE`, source commit binding on a clean committed
  tree), every record is PASS, and the stream ends COMPLETE PASS. After the done record the case unloaded SASCORE,
  then AVCODEC (the first run of that unload), and the teardown found the module set the launch started from; the
  PSP stayed qualified on boot 197 afterwards. Every record's result and out words equal those of the 2026-11-07
  (boot 146) and 2026-11-11 (boot 191) captures. The raw envelope and host0 log stay in the private campaign
  directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-12) |
  | --- | --- | --- | --- |
  | `PSP-SAS-003` | `sas-mix-*` (boot 197) | other volumes, mix gains, pitches and inputs; the XMB context; unloading SASCORE while a SAS core is initialised as a separate claim | MEASURED: 204 records and the done record, all PASS |

  The values are listed under [PSP-SAS-003 capture 2026-11-07](#psp-sas-003-capture-2026-11-07).

- **PSP-3000 run of `sas-atrac3` (2026-12-23 UTC)**: one PSP-3000, game context (entered from the XMB by one nkctl
  game-context soft reset, with the owner's approval), one launch on its own boot (boot 366) after the
  `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). System software 6.61 (operator-declared; PSPLink
  `pspver` reports 6.6.1 in the game context), PSPLink v3.2.1, custom firmware ARK-5 5.2.0 (operator-declared), case 214
  in `tests/fixtures/psp_oracle/probe.c` at `b68586701` (`nakagawa_psp_oracle.prx` sha256
  `2664bea02db328f377f7698b2a728cf5cd83409b0a7e736db829cb4cdb8f79ef`): 379 records and the done record, all PASS,
  acceptance-eligible with 0 blockers. The case unloaded its three AV modules, and the PSP was idle afterwards. The raw
  envelope and host0 log stay in the private run directory.
  The case has the number 227 in this tree, because 214 is `sysclock-more` here. The cells are the same.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-23) |
  | --- | --- | --- | --- |
  | `PSP-SAS-004` | `sas-at3-*` (boot 366) | a null or unaligned context, a null buffer and frames that do not decode (the public recordings have these last two), the PCM buffer and the end flag of `sceAtracDecodeData` in state 0x10, `sceAtracDecodeData` on any track but the plain one, the sound of a stereo track, other grains and voices, the XMB context | MEASURED: 379 records and the done record, all PASS |

  What it establishes (#322), beyond the public recordings pspautotests `audio/atrac/sas` and `sasstream`:
  - *Answers.* A voice index of -1 or 32 gives `0x80420010` from all three calls. A bind on a voice that has an ATRAC3
    source gives `0x80420040`, with the same or with another context; so do `__sceSasSetVoice` and
    `__sceSasSetVoicePCM`. One context may be bound to two voices. `__sceSasSetNoise` returns 0 on such a voice and takes
    its source away. `__sceSasConcatenateATRAC3` and `__sceSasUnsetATRAC3` on a voice without an ATRAC3 source give
    `0x80420041`, on a VAG voice too. A bind over a VAG voice, playing or not, returns 0.
  - *`__sceSasConcatenateATRAC3`* writes the address and the size into the context (secondBuffer, secondBufferByte) and
    returns `0x80420042` while an address is waiting there. It takes sizes 0 and -1, an unaligned address, and a buffer
    for a track that is all in memory: each returns 0.
  - *`__sceSasSetVoiceATRAC3`* checks neither the context's state nor its channels: state 2 and a stereo track return 0.
    It changes no word of the context. The first `__sceSasCore` sets buffer to 0 and nothing else, seven more change
    nothing, and `__sceSasUnsetATRAC3` changes nothing.
  - *sceAtrac calls on an ID in state 0x10.* `sceAtracDecodeData`, `sceAtracGetRemainFrame` and `sceAtracGetNextSample`
    return `0x80630040`. The sample count and the next sample keep the -1 they were preset to. So does the word for the
    remaining frames, but -1 is also a regular value of it, so that does not show that it was left alone. The end flag
    and the PCM buffer of `sceAtracDecodeData` were not recorded. `sceAtracSetData` returns 0 and sets the state again.
  - *`__sceSasInit`* unbinds a voice.
  - *Samples.* All positions here count from 0. At pitch 0x1000 and full volume the output is 33 zeros and then the
    decoded samples of the track, left and right alike, from sample (firstValidSample - 1) mod 1024 of the first frame
    on: 68 for a fact delay of 0, 1023 for 955. That is not where `sceAtracDecodeData` starts: it drops (delay + 69)
    mod 1024 samples (`PSP-AT3-003`, #3703), so it starts at sample 69 for a delay of 0 and at sample 0 for 955. The
    case decodes only the plain track (delay 0) with it. There its output is the SAS output from output sample 34 on;
    output sample 33 is one that it never returns. For a delay of 955 the two starts are 1023 samples apart. The 34
    follows from the two measured starts; it was not read again from the raw envelope. The 33 zeros are there at pitch
    0x800 and 0x1800 too. Every second output sample is then exactly one of the plain run's, one source sample further
    at 0x800 and three further at 0x1800.
  - *The end.* All frames are played, whatever the fact chunk's sample count. After the last one the voice is silent,
    stays on at its height, and its end flag stays 0. `__sceSasSetKeyOn` then returns `0x80420016`, as while it plays.
  - *Key-off and pause.* After a key-off the release runs out, the height is 0 and the end flag 1. A key-on after that
    returns 0, but the voice stays silent and ended. The first grain of a pause still has sound, the next ones have none,
    and after it the voice goes on with the very samples the pause held back.
  - *A track in two parts,* the cut in the middle of a frame. Setting the first part makes sceAtrac step over frame 0, so
    the voice starts with frame 1 and frame 0 is not heard. That puts it 1024 samples, four grains, ahead of the track
    in one part: grain g of `stream` stands against grain g + 4 of `whole`, both counted from 0. This shift follows
    from the two starts; it was not read again from the raw envelope. At that shift the first grains differ and the
    later ones are equal, also over the cut (inside frame 8, which sounds in grains 27 to 31 of `stream`): no sample
    is lost or repeated there. Which grain is the first equal one is open. The capture's note says "the fifth"
    (index 4, against 8 of `whole`); a host model with the project's vendored decoder, started without frame 0,
    gives index 5, against 9 (emulator-derived, no PSP evidence). The hashes in the raw envelope decide it. If the
    second part comes only after the first has run out, the voice is silent and then plays all remaining frames, but
    the samples are no longer in step with the grains of the undivided run.

  The runtime still refuses these three calls (`h_SasUnsupportedVoice`). Nothing in it changes with this record.
- **PSP-3000 single-case runs of `sas-rev`, `sas-rev-set` and `sas-voice` (2026-12-26 UTC)**: one PSP-3000, game context,
  one launch each; all three complete and acceptance-eligible, every record PASS. `sas-rev` (case 224, `run_sas_rev` in
  `tests/fixtures/psp_oracle/probe.c`) at `fcddb5d100cc` on boot 428: 1221 of 1221 records. `sas-rev-set` (case 225) at the
  same commit on boot 430: 771 of 771. `sas-voice` (case 226) at `fd187908bd87` on boot 432: 916 of 916. Both
  commits are no ancestors of this tree, but the cases' source is the same. The raw logs stay private.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-SAS-009` | `sas-rev-*` (boot 428) | more than one voice in an effect; other grain sizes and sample rates; another console | MEASURED: 1221 of 1221 records |
  | `PSP-SAS-010` | `sas-rev-set-*` (boot 430) | the samples behind the hashes of the 45 effect cells after `sas-rev-set-t7-d001-f127`, where the probe's store was full; which call makes a volume step; a delay or feedback changed while an echo sounds; another console | MEASURED: 771 of 771 records |
  | `PSP-SAS-012` | `sas-voice-*` (boot 432) | other grain sizes and sample rates; a pitch above `0x1000` on a PCM sound that plays once; another console | MEASURED: 916 of 916 records |

  The values are listed under
  [PSP-SAS-009 and PSP-SAS-010 captures 2026-12-26](#psp-sas-009-and-psp-sas-010-captures-2026-12-26) and
  [PSP-SAS-012 capture 2026-12-26](#psp-sas-012-capture-2026-12-26).

- **PSP-3000 single-case run of `sas-adsr` (2026-11-13 UTC)**: one PSP-3000, game context (entered from the XMB by
  one `nkctl --owner-present game-context` soft reset, the owner at the console), one launch on its own boot (boot 208)
  after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Firmware identity: console PSP-3000;
  system software 6.61 (operator-declared); PSPLink `pspver` printed `0x06060110` ("6.6.1") in the game context on
  this boot (`0x06060010` in the XMB context before and after), which the runner records as 6.6.1; custom firmware
  ARK-5 with cIPL, version 5.2.0 (operator-declared, not read by a tool); PSPLink v3.2.1 built from
  `pspdev/psplinkusb` `7a0035d9`. `sas-adsr` (case 152, `tests/fixtures/psp_oracle/probe.c`) at `06a6c942c`, 696 records
  and the done record (out0 `0x2b7`). The envelope is acceptance-eligible with 0 blockers (evidence class
  `PSP_HARDWARE`, source commit binding on a clean committed tree), every record is PASS, and the stream ends COMPLETE
  PASS. After the done record the case unloaded SASCORE, then AVCODEC, and the teardown found the module set the
  launch started from; the PSP stayed qualified on boot 208 afterwards. Every record's result and out words equal
  those of the 2026-11-10 capture (boot 185, `74acbe42`) and the 2026-11-05 run. The raw envelope and host0 log stay
  in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-13) |
  | --- | --- | --- | --- |
  | `PSP-SAS-002` | `sas-adsr-*` (boot 208) | other envelope settings, grains and voices; the XMB context; unloading SASCORE while a SAS core is initialised as a separate claim | MEASURED: 696 records and the done record, all PASS |

  The values are listed in the `sas-adsr` row of `tests/fixtures/psp_oracle/README.md` and under
  [PSP-SAS-002 capture 2026-11-10](#psp-sas-002-capture-2026-11-10).

- **PSP-3000 single-case run of `hle-std-handles` in the XMB context under ARK-5 5.2.0 (2026-11-17 UTC)**: one
  PSP-3000, XMB context, one launch on its own boot (boot 222) after the `transport-write` preflight
  (PSP-TRANSPORT-001 is not re-cited). Firmware identity as for the `safe-scalar` run of the same day (boot 221):
  console PSP-3000 (operator-recorded label); system software 6.61 (operator-declared); PSPLink `pspver` printed
  `0x06060010` ("6.6.0") in the XMB context on this boot, before and after the launch, which the runner records as
  6.6.0; custom firmware ARK-5, version 5.2.0 (operator-declared, not read by a tool); PSPLink v3.2.1.
  `hle-std-handles` (case 156, `tests/fixtures/psp_oracle/probe_hle_measure.c`) at `3872796c`, the commit of the
  game-context run below; the source of the case is the same at `d5fed0ba`, at `3872796c` and in this tree.
  4 records and the done record (out0 4), all PASS, COMPLETE PASS. The runner exited 0 and both envelopes of its
  report (`transport-write` and `hle-std-handles`) are acceptance-eligible with 0 blockers (evidence class
  `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, teardown check PASS, the runner's state
  `READY` with no terminal reason). The raw envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-17, `3872796c`) |
  | --- | --- | --- | --- |
  | `PSP-HLE-STDIO-001` | `stdio-handles`, `stdio-write-stdout`, `stdio-write-stderr`, `stdio-close-stdout`, `hle-std-handles-done` (boot 222, XMB context) | a read from Stdin, the game context under ARK-5 5.1.0, a launch without PSPLink, the UID values on other boots | MEASURED (`hle-std-handles`) |

  The records, as the runner's strict parser reads them from the envelope (`tools/psp_oracle/parse_golden.py`,
  `HLE_STD_HANDLES_ROWS`, gives each row's word count):

  | Case id | Status | Result | Output words (out0 onward) |
  | --- | --- | --- | --- |
  | `stdio-handles` | PASS | `0x00938a15` | `0x0093a513` `0x00938a15` `0x00936f17` |
  | `stdio-write-stdout` | PASS | `0x00000001` | `0x00938a15` `0x00938a15` |
  | `stdio-write-stderr` | PASS | `0x00000001` | `0x00936f17` `0x00936f17` |
  | `stdio-close-stdout` | PASS | `0x800200d1` | `0x00000001` `0x00938a15` `0x00938a15` |
  | `hle-std-handles-done` | PASS | `0x00000000` | `0x00000004` |

  What the cells establish:
  - *`stdio-handles`.* `sceKernelStdin`, `sceKernelStdout` and `sceKernelStderr` returned `0x0093a513`,
    `0x00938a15` and `0x00936f17` (the result word is Stdout's): three distinct UIDs, the same three as on boot 135
    and boot 200.
  - *`stdio-write-stdout`, `stdio-write-stderr`.* A one-byte `sceIoWrite` returned 1 on Stdout and on Stderr, and
    each handle read the same UID again after its write.
  - *`stdio-close-stdout`.* `sceIoClose` of the Stdout UID returned `0x800200d1` and closed nothing: the write
    after it returned 1 and `sceKernelStdout` returned the UID that was closed.

  The close's answer by launch context and custom firmware version, one launch each, all three launched through
  PSPLink on this console:

  | Launch context | ARK-5 5.1.0 | ARK-5 5.2.0 |
  | --- | --- | --- |
  | XMB | `0x800200d1` (boot 135, `d5fed0ba`) | `0x800200d1` (boot 222, `3872796c`) |
  | game | not measured | `0x80020325` (boot 200, `3872796c`) |

  Boot 222 and boot 200 ran the same commit under the same ARK-5 version and differ in the launch context, and
  boot 222 answers as boot 135 did under the older version. So for these launches the launch context decides the
  close's answer and the ARK-5 version does not. Not measured: the game context under ARK-5 5.1.0, a launch
  without PSPLink (under PSPLink the three handles are its tty), a close of the Stdin or Stderr handle, and any
  other console or system software.

  The runtime uses the game result `0x80020325` for closing Stdout and leaves it open (#2397). The three UIDs
  name the same streams as descriptors 0, 1 and 2. A read from Stdin was not tested on the PSP.

- **PSP-3000 single-case run of `hle-std-handles` in the game context (2026-11-12 UTC)**: one PSP-3000, game
  context (entered from the XMB by one `nkctl --owner-present game-context` soft reset, the owner at the console),
  one launch on its own boot (boot 200) after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited).
  Firmware identity as for the `sas-mix` run above: system software 6.61 (operator-declared); PSPLink `pspver`
  printed `0x06060110` ("6.6.1") in the game context on this boot; custom firmware ARK-5 with cIPL, version 5.2.0
  (operator-declared, not read by a tool); PSPLink v3.2.1 built from `pspdev/psplinkusb` `7a0035d9`.
  `hle-std-handles` (case 156, `tests/fixtures/psp_oracle/probe_hle_measure.c`) at `3872796c`: 4 records and the done
  record (out0 4), all PASS, COMPLETE PASS, acceptance-eligible with 0 blockers (evidence class `PSP_HARDWARE`,
  source commit binding on a clean committed tree). The raw envelope and host0 log stay in the private campaign
  directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-12, `3872796c`) |
  | --- | --- | --- | --- |
  | `PSP-HLE-STDIO-001` | `stdio-handles`, `stdio-write-stdout`, `stdio-write-stderr`, `stdio-close-stdout`, `hle-std-handles-done` (boot 200, game context) | a read from Stdin, the UID values on other boots | MEASURED (`hle-std-handles`) |

  In the game context `sceKernelStdin`, `sceKernelStdout` and `sceKernelStderr` returned the same three distinct
  UIDs as the XMB run on boot 135 (`0x0093a513`, `0x00938a15`, `0x00936f17`), and a one-byte `sceIoWrite` returned 1
  on Stdout and on Stderr. `sceIoClose` of the Stdout UID returned `0x80020325` here, where the XMB run returned
  `0x800200d1`; it again closed nothing: a write afterwards returned 1 and `sceKernelStdout` returned the same UID.
  The two runs also differ in custom firmware version (ARK-5 5.1.0 with `pspver` declared 6.6.0 on boot 135,
  ARK-5 5.2.0 with 6.6.1 on boot 200), so these two runs alone do not separate the launch context from the
  firmware version. The 2026-11-17 XMB run above does: the launch context decides the close's answer.

- **PSP-3000 single-case runs of `hle-issues-batch`, `hle-kernel-pool-bounds` and `registry-font` (2026-11-10)**:
  one PSP-3000, all three PRXs built from `979c6a1dd`, XMB context, one launch per boot (boots 172, 173 and 174),
  each after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). An earlier `hle-issues-batch`
  launch, on boot 171, was not acceptance-eligible (its declared source commit did not match the clean checkout)
  and is not cited. Firmware identity: console
  PSP-3000 (`kuKernelGetModel` returned 3 in the boot-172 run); system software 6.61 (`flash0:/vsh/etc/version.txt`:
  `release:6.61:`, `system:58401@release_661,0x06060110:`); the probe's own user-mode `sceKernelDevkitVersion()`
  returned `0x06060110`; PSPLink `pspver` printed `0x06060010` ("6.6.0") in the XMB context on these boots and prints
  `0x06060110` in the game context; custom firmware ARK-5 with cIPL, version 5.1.0 (the version was not read by a
  tool; the modules SystemControl, ARKCompatLayer and VshCtrl were loaded). The `hle-issues-batch` and
  `hle-kernel-pool-bounds` envelopes are acceptance-eligible with 0 blockers (evidence class `PSP_HARDWARE`, source
  commit binding `MATCH` on a clean committed tree, harness verdict ok). The `registry-font` stream is complete but
  not acceptance-eligible: one scalar record is FAIL. The raw envelopes, host0 logs and decoded tables stay in the
  private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-10, `979c6a1dd`) |
  | --- | --- | --- | --- |
  | `PSP-HLE-ISSUES-001` | `model-ku-get-model`, `model-sce-get-model`, `model-ku-get-model-again`, `model-sce-get-model-again`, `model-kernel-get-model-07c586a1`, `model-kernel-get-model-6373995d`, `vscmp-p0-*`, `rcar-p0-*`, `rcbig-p0-*`, `vscmp-p1-*`, `rcar-p1-*`, `rcbig-p1-*` (boot 172) | `hle-issues-batch-done`; the `kuKernelGetModel` stub's syscall word (a per-boot number); the kernel getter's address | MEASURED: 1858 records and the done record, all PASS |
  | `PSP-HLE-KERNEL-STATUS-002` | `fpl-create-size-0x00`, `fpl-delete-size-0x00`, `fpl-create-size-0x7fffffff`, `fpl-delete-size-0x7fffffff`, `vpl-create`, `vpl-try-alloc-refusal`, `vpl-free-all`, `vpl-delete`, `hle-kernel-pool-bounds-done` (boot 173) | the size at which an FPL create starts to fail; other block counts and partitions; the UID values; the return of each `sceKernelFreeVpl` after the first | MEASURED: 8 records and the done record, all PASS |
  | `PSP-REGISTRY-002` | none (boot 174) | every cell: `font-category-0000` is FAIL, so the envelope is not acceptance-eligible | CAPTURED: 3 records, 2 PASS and 1 FAIL |

  What the cells establish, for these exact words only:
  - *Model getters (`PSP-HLE-ISSUES-001`, #356).* `kuKernelGetModel` returned 3 on both calls; its stub was linked
    (first word `0x03E00008`, `jr $ra`; the second is the per-boot syscall word). The `SysMemUserForUser`
    `sceKernelGetModel` import (NID `0x6373995D`) stayed unlinked (stub words `0x0000054C` and 0) and both calls
    returned `0x8002013A`. `sctrlHENFindFunction` found the `SysMemForKernel` NIDs `0x07C586A1` and `0x6373995D` at
    the same kernel-RAM address; `kuKernelCall` returned 0 and the getter returned 3 for both. Every model row read
    `0x06060110` from `sceKernelDevkitVersion()`.
  - *`vscmp` (`PSP-HLE-ISSUES-001`, #326).* In all 60 cells (six operand sets, `.s`, `.p`, `.t`, `.q` and the
    same-register `.q`, two passes), each lane is -1, 0 or +1 in sign-magnitude integer order of the raw words, with
    a denormal flushed to a zero of its sign (+0 equals -0) and a NaN ordered by its bit pattern beyond the
    infinities. Lanes past the width keep their old words, the VFPU_CC preset `0x15` is unchanged, and no other
    register-file word changes.
  - *Random-unit step (`PSP-HLE-ISSUES-001`, #326).* In all 1792 `rcar` and `rcbig` rows, RCX0-7 read back as
    written, the step rule of the 2026-10-24 entry above reproduces the returned word and RCX0-7 after the step,
    and C000 lanes 1-3 keep their sentinel. Passes 0 and 1 are identical record for record.
  - *Fixed and variable pools (`PSP-HLE-KERNEL-STATUS-002`).* Partition 2, attribute 0, NULL option pointer:
    `sceKernelCreateFpl` with block size 0 and one block returned `0x800201B7`, and with block size `0x7FFFFFFF` and
    one block returned `0x80020190`. Neither created a pool, so neither delete cell issued a call (result 0, out0 0).
    `sceKernelCreateVpl` of a `0x1000`-byte pool returned a UID. `sceKernelTryAllocateVpl` of `0x100` bytes
    succeeded 15 times and the 16th call returned `0x80020190`. The 15 `sceKernelFreeVpl` calls were issued and
    the first returned 0, and `sceKernelDeleteVpl` returned 0.
  - *Font registry walk (`PSP-REGISTRY-002`, captured only).* `sceRegOpenRegistry` (mode 1, regtype 1) returned 0
    (`font-registry-open`). `sceRegGetKeysNum` on the registry handle returned `0x8008272E`, the bad-handle code
    `registry-readonly` measured for a forged handle, and left the count at the probe's preset -1, so
    `sceRegGetKeys` was not called (`font-category-0000`: result 0, because the root is never opened; out0
    `0x8008272E`; out1 and out2 `0xFFFFFFFF`). The walk therefore opened no category and read no key, and
    `sceRegCloseRegistry` returned 0 (`font-registry-done`: 1 category record, 0 keys, 0 opened, 0 refused, root
    not listed). Nothing about `/DATA/FONT` or `/SYSPROFILE/RESOLUTION` was learned. In the XMB context on this
    firmware the registry handle does not list the root through `sceRegGetKeysNum`; whether another context or
    handle does is not measured.

- **PSP-3000 single-case runs of `vfpu-prefix-state`, `vfpu-wider-ops` and `vfpu-constants` (2026-11-10 UTC)**:
  one PSP-3000, XMB context, one launch per boot, each after the `transport-write` preflight (PSP-TRANSPORT-001
  is not re-cited). Firmware identity: console PSP-3000; system software 6.61 (`flash0:/vsh/etc/version.txt`:
  `release:6.61:`, `system:58401@release_661,0x06060110:`); PSPLink `pspver` printed `0x06060010` ("6.6.0") in
  the XMB context on these boots, which the runner records as 6.6.0; custom firmware ARK-5 with cIPL, version
  5.1.0 (the version was not read by a tool). All three are in `tests/fixtures/psp_oracle/probe_hle_issues.c`:
  `vfpu-prefix-state` (case 182) on boot 175 at `48cea955`, 199 records; `vfpu-wider-ops` (case 183) on boot 176
  at `9426722a`, 223 records; `vfpu-constants` (case 175) on boot 178 at `9426722a`, 9 records. Each launch
  commit is an ancestor of this tree, and its case section, case number and test id in `probe_hle_issues.c` and
  its Makefile CASE lines are identical to this tree's. Every envelope is acceptance-eligible with 0 blockers
  (evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree), every record is PASS,
  each stream ends COMPLETE PASS, no exception or hang occurred, and passes 0 and 1 agree record for record. The
  raw envelopes, host0 logs and decoded tables stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-10) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-PREFIX-001` | `operands-p0`, `pfxs-*-p0`, `pfxt-*-p0`, `pfxd-*-p0`, `life-*-p0`, `vfim-*-p0`, `viim-*-p0`, `operands-p1`, `pfxs-*-p1`, `pfxt-*-p1`, `pfxd-*-p1`, `life-*-p1`, `vfim-*-p1`, `viim-*-p1`, `vfpu-prefix-state-done` (boot 175) | prefixes on other forms and widths, swizzles past the width, a prefix pending across an exception or a delay slot, a denormal half for vfim | MEASURED: 198 records and the done record, all PASS |
  | `PSP-VFPU-WIDEROPS-001` | `vdiv-*-p0-*`, `vsin-*-p0`, `vcos-*-p0`, `vrcp-*-p0`, `vrsq-q-p0`, `vsqrt-q-p0`, `vocp-*-p0`, `*-c*-p0`, `vm*-p0`, `vidt-*-p0`, `vzero-t-p0`, `vone-t-p0`, `vdiv-*-p1-*`, `vsin-*-p1`, `vcos-*-p1`, `vrcp-*-p1`, `vrsq-q-p1`, `vsqrt-q-p1`, `vocp-*-p1`, `*-c*-p1`, `vm*-p1`, `vidt-*-p1`, `vzero-t-p1`, `vone-t-p1`, `vfpu-wider-ops-done` (boot 176) | non-identity prefixes, vrsq/vsqrt at .s/.p/.t, vocp at .p/.t, specials in other matrix elements | MEASURED: 222 records and the done record, all PASS |
  | `PSP-VFPU-CONSTANTS-001` | `vcst-s-p0`, `vcst-q-p0`, `vcst-s-p1`, `vcst-q-p1`, `vcst-s-res-p0`, `vcst-q-res-p0`, `vcst-s-res-p1`, `vcst-q-res-p1`, `vfpu-constants-done` (boot 178) | vcst at .p/.t, vcst under a non-identity vpfxd | MEASURED: 8 records and the done record, all PASS |

  What the cells establish, for these exact words only. Operand sets A (C000) / B (C010) of `vfpu-prefix-state`:
  (1.5, -2.25, 3, 0.625) / (0.75, 4, -1.5, 2.5); (`0xffc00022`, +inf, `0x00000001`, -0) / (1, -inf, `0x80000001`,
  +0); (+0, `0x7f800033`, `0x807fffff`, -1) / (-0, 2, +inf, `0x7fc00011`).
  - *S and T prefixes (`PSP-VFPU-PREFIX-001`).* The swizzle, abs, negate and constant fields act on the raw words
    before the operation. `vmov.q` under a `vpfxs` returns them bit for bit: |`0xffc00022`| = `0x7fc00022`,
    -`0x7f800033` = `0xff800033`, |`0x807fffff`| = `0x007fffff`, -(+0) = `0x80000000` and -|+0| = `0x80000000`.
    The constants are 0, 1, 2, 0.5, 3, `0x3eaaaaab` (1/3), 0.25 and `0x3e2aaaab` (1/6), and a negated constant 0
    is `0x80000000`. The operation then follows the `vfpu-basic-arith` rules on the prefixed values: a denormal
    counts as a zero of its sign; `vadd.q` gives `0x7f800001` for a NaN operand or inf - inf; `vmul.q` gives
    `0x7f800001` with the XOR of the operand signs (`0x7f800033` * -0 = `0xff800001`); `vmin.q` returns the raw
    operand word (min(`0xffc00022`, -inf) = `0xffc00022`, min(-0, `0x80000001`) = `0x80000001`). `vdot.q` writes
    S200 only (C200 lanes 1-3 keep the sentinel): A0 swizzled y,x,w,z . B0 = 10.875, and any NaN term gives
    `0x7f800001`. `vmov.q` ignores `vpfxt`: all five T-prefixed `vmov.q` cells return A unchanged.
  - *D prefix (`PSP-VFPU-PREFIX-001`).* The write mask ,m,,m (`0xde000a00`) leaves lanes 1 and 3 at the sentinel
    for `vadd.q`, `vmov.q`, `vneg.q`, `vzero.q` and `vidt.q`. Saturation applies to the result and passes a NaN
    unchanged with its sign and payload (`vmov.q` keeps `0xffc00022` and `0x7f800033`). [0:1] gives `0x00000000`
    for -2.25, -1, -0, -inf and `0x807fffff`, keeps the denormal `0x00000001`, and gives 1.0 for 1.5, 3 and +inf;
    [-1:1] keeps -0 (`0x80000000`) and the denormals `0x00000001`, `0x80000001` and `0x807fffff`, and gives -1.0
    for -2.25 and -inf.
  - *Prefix lifetime (`PSP-VFPU-PREFIX-001`).* With S000 = -2, a pending `vpfxs` -x,y,z,w (`0xdc0100e4`) made the
    next `vmov.s` S200, S000 write +2 and the `vmov.s` S201, S000 after it -2 in every cell: with nothing, `vnop`,
    `vsync`, `vflush`, a taken branch with a `nop` delay slot, `add.s`, `mtv`, `mfv`, `lv.q`, `vpfxt` -x,-y,-z,-w
    or three `mfvc` reads between. None of those cleared or consumed the prefix; the first `vmov.s` consumed
    it. A pending `vpfxd` [0:1] (`0xde000001`) survived `vnop`, `vsync` and `vflush` the same way
    (S200 `0x00000000`, S201 -2). `mfvc` read VFPU_PFXS `0x000000e4`, VFPU_PFXT `0x000000e4` and VFPU_PFXD
    `0x00000000` at identity and VFPU_PFXS `0x000100e4` while the `vpfxs` was pending, and all three read identity
    again after the consuming `vmov.s`.
  - *`vfim.s` and `viim.s` (`PSP-VFPU-PREFIX-001`).* With no `vpfxd`, `vfim.s` of the halves `0x0000`, `0x3c00`,
    `0xc000`, `0x7c00`, `0x7c01`, `0x8000`, `0x0400` and `0x7bff` wrote `0x00000000`, `0x3f800000`, `0xc0000000`,
    `0x7f800000`, `0x7f800001`, `0x80000000`, `0x38800000` and `0x477fe000`. Under [0:1], -2.0 and -0 give
    `0x00000000` and +inf and 65504 give 1.0; under [-1:1], -2.0 gives -1.0 and -0 stays `0x80000000`; the NaN
    stays `0x7f800001` under both; under the mask m,,, (`0xde000100`) S200 keeps the sentinel. `viim.s` of 0, 1,
    `0xffff`, `0x7fff` and `0x8000` wrote 0, 1.0, -1.0, 32767.0 (`0x46fffe00`) and -32768.0 (`0xc7000000`); [0:1]
    gives 0, 1, 0, 1, 0 and [-1:1] gives 0, 1, -1, 1, -1; the mask leaves the sentinel.
  - *`vdiv` widths (`PSP-VFPU-WIDEROPS-001`).* `vdiv.p`, `vdiv.t` and `vdiv.q` (`0x63810088`, `0x63818008`,
    `0x63818088`) give the same word per pair at all three widths over all 100 pairs (the 20 `vfpu-basic-arith`
    classes against 1, +0, +inf, `0x7fc00011` and `0x00000001`), by the `vdiv.s` rule above: a denormal counts as a
    zero of its sign (+`0x00000001` / 1 = 0, 1 / `0x00000001` = +inf); x / +0 = an infinity of the sign of x;
    x / +inf = a zero of the sign of x; 0/0, inf/inf and a NaN operand give `0x7f800001` with the XOR of the signs
    (-0 / `0x7fc00011` = `0xff800001`); 2^127 / 1 = `0x7f000000` and FLT_MAX / 1 = `0x7f7fffff`.
  - *Unary widths (`PSP-VFPU-WIDEROPS-001`).* Over the 20 specials in order (+0, -0, +-`0x00000001`, +-1, +-0.5,
    +-2, +-`0x00800000`, +-2^127, +-inf, `0x7fc00000`, `0xffc00000`, `0x7f800001`, `0xff800001`), `vsin`, `vcos` and
    `vrcp` give the same word per input at `.p`, `.t` and `.q`. `vsin`: 0, -0, 0, -0, 1, -1, `0x3f3504f0`,
    `0xbf3504f0`, -0, 0, 0, -0, 0, -0, then `0x7f800001` or `0xff800001` by the input's sign. `vcos`: 1, 1, 1, 1,
    -0, -0, `0x3f3504f0`, `0x3f3504f0`, -1, -1, 1, 1, 1, 1, then `0x7f800001` six times. `vrcp`: +inf, -inf, +inf,
    -inf, 1, -1, 2, -2, 0.5, -0.5, `0x7e800000`, `0xfe800000`, 0, -0, 0, -0, then `0x7f800001` or `0xff800001` by
    sign. `vrsq.q`: +inf, -inf, +inf, -inf, 1, `0xff800001`, `0x3fb504f0`, `0xff800001`, `0x3f3504f0`,
    `0xff800001`, `0x5f000000`, `0xff800001`, `0x1fb504f0`, `0xff800001`, 0, `0xff800001`, then `0x7f800001`,
    `0xff800001`, `0x7f800001`, `0xff800001`. `vsqrt.q`: 0 for both zeros and both denormals, 1, `0x7f800001`,
    `0x3f3504f0`, `0x7f800001`, `0x3fb504f0`, `0x7f800001`, `0x20000000`, `0x7f800001`, `0x5f3504f0`,
    `0x7f800001`, +inf, then `0x7f800001` five times. `vocp.s` and `vocp.q` (1 - x) agree: 1, 1, 1, 1, 0, 2, 0.5,
    1.5, -1, 3, 1, 1, `0xff000000`, `0x7f000000`, -inf, +inf, then `0x7f800001` four times.
  - *Dot and matrix widths (`PSP-VFPU-WIDEROPS-001`).* Cells in order finite, first source `0x7fc00011`, +inf and
    `0x00000001`: `vdot.t` (1e8, 1, -1e8) . (1, 1, 1) = 0, `0x7f800001`, +inf, `0xccbebc20`; `vhdp.p`
    (2^24, 1) . (1, 1) = `0x4b800000`, `0x7f800001`, +inf, 1.0; `vhdp.t` (1e8, 1, 1) . (1, 1, -1e8) = 0,
    `0x7f800001`, +inf, `0xccbebc20`; `vscl.t` (1e8, 1, -1e8) * `0x3eaaaaab` = (`0x4bfe502b`, `0x3eaaaaab`,
    `0xcbfe502b`), lane 0 becoming `0x7f800001`, +inf and 0; `vcrs.t` (1e8, 1, -1e8), (0.75, 4, -1.5) =
    (a1 b2, a2 b0, a0 b1) = (-1.5, `0xcc8f0d18`, `0x4dbebc20`), lane 2 becoming `0x7f800001`, +inf and 0. Over a
    matrix whose rows and columns are permutations of (1e8, 1, -1e8), `vmmul.t`, `vtfm3.t` and `vhtfm3.t` give 0 in
    every finite output in every order; over (2^24, 1; 1, 2^24), `vmmul.p`, `vtfm2.p` and `vhtfm2.p` give
    `0x4b800000`. A NaN source gives `0x7f800001` only in the outputs whose terms include it, an infinite source the
    infinity with the product's sign, and a denormal source a zero term (`vtfm3.t` with (`0x00000001`, 1, 1) gives
    (`0xccbebc20`, 0, `0x4cbebc20`)). `vmscl.p`/`.t` multiply each element by S010 = `0x3eaaaaab` (2^24 gives
    `0x4aaaaaab`, 1e8 `0x4bfe502b`); a NaN scalar gives `0x7f800001` with the XOR of the signs, an infinite one
    infinities of the element's sign, a denormal one zeros with the XOR sign. `vmmov.p`/`.t` copy `0x7fc00011` and
    `0x00000001` bit for bit.
  - *Constant forms and `vidt` (`PSP-VFPU-WIDEROPS-001`).* `vmidt`, `vmzero` and `vmone` at `.p`/`.t` write the
    2x2 or 3x3 identity, zeros and ones, `vzero.t` and `vone.t` write lanes 0-2, and every word outside the width
    keeps the sentinel. `vidt.q` writes 1.0 to lane (vd & 3) and 0 to the other lanes of C200, C210, C220, C230 and
    R200-R203; `vidt.p` writes 1.0 to lane (vd & 1) and 0 to the other in C200, C202, C210, C212, C220, C222, C230,
    C232, R200-R203 and R220-R223 (C210, C212, C230, C232, R201, R203, R221 and R223 give (0, 1); the others
    (1, 0)).
  - *`vcst` (`PSP-VFPU-CONSTANTS-001`).* `vcst.s` (`0xd0600008` | index << 16) and `vcst.q` (`0xd0608088` |
    index << 16) write the same word to lane 0 and to all four lanes, and the first word past the written lanes
    keeps the sentinel `0x7a5a5a5a`. Indices 0-19: `0x00000000`, `0x7f7fffff`, `0x3fb504f3`, `0x3f3504f3`,
    `0x3f906ebb`, `0x3f22f983`, `0x3ea2f983`, `0x3f490fdb`, `0x3fc90fdb`, `0x40490fdb`, `0x402df854`,
    `0x3fb8aa3b`, `0x3ede5bd9`, `0x3f317218`, `0x40135d8e`, `0x40c90fdb`, `0x3f060a92`, `0x3e9a209b`,
    `0x40549a78`, `0x3f5db3d7`. The reserved indices 20-31 wrote `0x00000000` to every written lane, and none
    faulted.

- **PSP-3000 single-case run of `ge-through-z` (2026-11-10 UTC)**: one PSP-3000, XMB context, one launch on its
  own boot after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Firmware identity: console
  PSP-3000; system software 6.61 (`flash0:/vsh/etc/version.txt`: `release:6.61:`,
  `system:58401@release_661,0x06060110:`); PSPLink `pspver` printed `0x06060010` ("6.6.0") in the XMB context on
  this boot, which the runner records as 6.6.0; custom firmware ARK-5 with cIPL, version 5.1.0 (operator-declared,
  not read by a tool). `ge-through-z` (case 185, `tests/fixtures/psp_oracle/probe_ge_sample.c`) on boot 180 at
  `e4e6a3a2`, 23 records. The launch commit is an ancestor of this tree, and its cells, case number and test id
  in `probe_ge_sample.c` and its Makefile CASE lines are identical to this tree's (the case has since changed
  where it reads the depth words, where it draws its colour and what it restores: the 2026-11-20 entry below; and
  since #3343 it refuses the XMB context: section 8). The
  envelope is
  acceptance-eligible with 0 blockers (evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean
  committed tree), every record is PASS, the stream ends COMPLETE PASS, and every list reached GE idle. The raw
  envelope, host0 log and decoded table stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-10) |
  | --- | --- | --- | --- |
  | `PSP-GE-THROUGHZ-001` | `z*-draw`, `z*-z`, `ge-through-z-done` (boot 180) | the depth the GE stores for any z (not in the block read), clamp or wrap, other vertex formats, transform mode, the game context | MEASURED: 22 records and the done record, all PASS |

  What the cells establish, for these exact lists only (a 16x16 flat sprite at x 16..31, y 8..23, both vertices at
  the cell's z, into a 64x32 5650 colour block at VRAM `0x100000` and a 64x32 16-bit depth block at `0x110000`
  cleared to `0x1234`, depth test ALWAYS with writes on, both blocks read through the uncached linear mirror):
  - *The draw is never dropped.* At z = -1.0, -0.5, 0.0, 0.5, 1.5, 65535.0, 65535.5, 65536.0, 70000.0, +inf and NaN
    the list and draw states read 0, the GE went idle with no `sceGeBreak` reset (25 to 31 us per cell, 146 us for
    +inf), and all 256 colour pixels of the sprite were written (centre `0x07e0`).
  - *No depth word in the block changed.* In every cell, the in-range ones included, all 2048 words still read
    `0x1234` (changed count 0, lowest `0xffffffff`, highest 0, first index `0xffffffff`), and row y 16 under the
    sprite read `0x1234` throughout. The read therefore does not show the depth the GE stored, and does not decide
    clamp, wrap or truncation. Under the depth address rule `PSP-VRAM-MIRROR-001` measured (the XOR `0x2040` on
    the absolute offset), this buffer's depth words lie `0x2000` bytes above the block the probe scanned; that is
    an inference, as the probe did not read there.
  - *XMB context.* The VSH draws its own lists, so a cell's time may include its work. A VSH write to either block
    during a cell would show as extra colour pixels or changed depth words; none appeared.

- **PSP-3000 single-case runs of `ge-raster-bounds` and `ge-depth-round` (2026-11-13 UTC)**: one PSP-3000, XMB
  context, one launch per boot (boots 214 and 215), an unattended run with nobody at the console. Firmware identity:
  console PSP-3000; system software 6.61 (operator-declared); custom firmware ARK-5 with cIPL, version 5.2.0
  (operator-declared, not read by a tool); PSPLink built from `pspdev/psplinkusb` `7a0035d9`. Both cases (cases 187
  and 188, `tests/fixtures/psp_oracle/probe_ge_sample.c`) were built from `05aafe975`, the head of the pull request that
  added them; it is not an ancestor of this tree, and its `probe_ge_sample.c` and its Makefile CASE lines for these
  cases are identical to this tree's apart from the #3343 scanout refusal, which came after these runs and makes
  both cases refuse the XMB context ("VRAM 0x110000..0x13ffff and the XMB context" in section 8). Each envelope is
  acceptance-eligible with 0 blockers (evidence class
  `PSP_HARDWARE`, source commit binding on a clean committed tree), every record is PASS, each stream ends COMPLETE
  PASS, every wait ended DONE and no `sceGeBreak` reset ran. The raw envelopes and host0 logs stay in the private
  campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-13) |
  | --- | --- | --- | --- |
  | `PSP-GE-RASTER-002` | `raster-*`, `ge-raster-bounds-done` (boot 214) | `depth-zbw256-past` and `depth-clear-scissor` (UNDECIDED, below); other formats, strides and scissors; the game context | MEASURED: 38 records and the done record, all PASS |
  | `PSP-GE-RASTER-003` | `zr-*`, `ge-depth-round-done` (boot 215) | other depths, depth functions and vertex formats; the stored depth word itself; the game context | MEASURED: 18 records and the done record, all PASS |

  What the cells establish, for these exact lists only:
  - *Colour runs on linearly past the frame-buffer width (`ge-raster-bounds`).* A sprite to x 511 at fbw 500 drew
    8012 pixels (500x16+12): row 16 x 0..11 is drawn and x 12 onwards keeps the fill. A sprite on rows 100..109
    under scissor x 0..479 at fbw 256 drew 2784 pixels (256x10+224): row 110 x 0..223 is drawn and x 224 onwards
    keeps the fill. Only the scissor clips.
  - *Alpha byte.* Drawn 8888 pixels read `0x5a00ff00`: they keep the fill's alpha (stencil) byte.
  - *Depth cells UNDECIDED.* The depth view the case reads through the `0x04200000` mirror read 0 for every word in
    `depth-zbw256-past` and `depth-clear-scissor`, including the depth fill the case's own expectations say it
    should show. These reads therefore do not show the depth the GE stored; they are recorded as read, and neither
    cell is measured. `PSP-GE-RASTER-004` (2026-11-20, below) asks the same questions and reads them as colour.
  - *Depth rounding (`ge-depth-round`).* The pass masks read `0x1f1f1f1f` in both words for `zr-thru-eq`,
    `0xe0e0e0e0` for `zr-thru-gt` and `0xffffffff` for `zr-xf-eq`, that is 0x1f, 0xe0 and 0xff per eight pixels:
    "truncate or reduced precision" by the probe's reading key in all three cells. Truncation alone is not claimed.

- **PSP-3000 single-case runs of `ge-depth-bounds` and `ge-through-z` (2026-11-20 UTC)**: one PSP-3000, XMB
  context, one launch per boot after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited), with
  nobody operating the console. Firmware identity: console PSP-3000; system software 6.61 (operator-declared);
  PSPLink v3.2.1, whose `pspver` printed `0x06060010` ("6.6.0") in the XMB context on both boots, which the runner
  records as 6.6.0; custom firmware ARK-5 with cIPL, version 5.2.0 (operator-declared, not read by a tool).
  `ge-depth-bounds` (case 192, `tests/fixtures/psp_oracle/probe_ge_sample.c`) ran on boot 225 at `306579a11`, 63
  records; `ge-through-z` (case 185, the same file) ran on boot 226 at `6380c2c5a`, 22 records. Both commits are
  ancestors of this tree. The `ge-depth-bounds` section of `probe_ge_sample.c` and both cases' Makefile CASE lines
  are identical to this tree's apart from the #3343 scanout refusal, which came after these runs and makes both
  cases refuse the XMB context (section 8); `ge-through-z` has since gained a save and restore (last sub-bullet
  below), with its cells and per-cell records unchanged. Each envelope is acceptance-eligible with 0 blockers (evidence class
  `PSP_HARDWARE`, source commit
  binding `MATCH` on a clean committed tree), every record is PASS, each stream ends COMPLETE PASS, every wait ended
  with the list done or the GE idle and no `sceGeBreak` reset ran. The raw envelopes and host0 logs stay in the
  private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-20) |
  | --- | --- | --- | --- |
  | `PSP-GE-RASTER-004` | `edram`, `ctl-*`, `dw-*`, `dr-*`, `dc-*`, `ge-depth-bounds-done` (boot 225) | `display-check`, `vram-restore`; other strides, formats and depth functions; transform-mode draws; the game context | MEASURED: 63 records and the done record, all PASS |
  | `PSP-GE-THROUGHZ-001` | `z*-draw`, `z*-z`, `ge-through-z-done` (boot 226; the stored depth words) | the colour-pixel count of this run (the colour block lies inside an XMB frame buffer); -inf, a negative NaN and a signalling NaN; other vertex formats; the game context | MEASURED again: 22 records and the done record, all PASS |

  What the cells establish, for these exact lists only:
  - *How `ge-depth-bounds` reads depth.* After a cell's depth writes, sprites drawn with the depth test on
    (EQUAL) and depth writes off each paint one colour where the stored depth equals one value, so a colour pixel
    names the depth the GE's own test read there. A tag is a 16x1 sprite; tag y lies on row y at group y (a group is
    16 columns). In the control `ctl-zbw512` (zbw 512, every column inside the depth buffer) each tag reads back
    where it was written.
  - *A depth write at a column at or past zbw runs on linearly into the next row (`dw-test-zbw256`,
    `dw-clear-zbw256`).* With zbw 256, tag y written at x 256 + 16y on row y reads back at row y + 1, group y, for
    all fifteen tags, whether a tested draw (depth test on, ALWAYS, depth writes on) or a clear-mode depth-only
    sprite wrote it; no tag reads back on its own row. The 512x272 depth-only clear at zbw 256 wrote `0x11100`
    depth words, that is 256 x 272 + 256. The tested tags' colour was drawn at their columns (240 pixels).
  - *The depth test at a column at or past zbw reads on linearly too (`dr-zbw256`).* With tags written inside the
    buffer (row y, group y, over a background of another depth), a tested sprite over x 256..511 shows row y's
    pixels with the depth of row y + 1: blue at group y + 1 for rows 0..14 and the background throughout on row 15.
    No pixel passed against a depth nothing wrote and none was left undrawn. So the write and the test use the
    same index, y * zbw + x, as colour does at its own stride (`PSP-GE-RASTER-002`).
  - *A depth-only clear honours the scissor (`dc-scissor`).* Under scissor x 0..99 a 512x272 depth-only clear
    left `0x4000` at x 0..99 on all 272 rows (27200 pixels) and the earlier depth at x 100..511 (112064 pixels).
  - *Reading depth from the CPU in the XMB context.* `sceGeEdramGetSize` returned `0x00400000` and
    `sceGeEdramGetAddr` `0x04000000`. Through the uncached `0x04200000` view the depth block read 0 for every word
    in every cell, as in `PSP-GE-RASTER-002`'s run. Through the plain uncached mirror the block's words read back
    with the counts each cell wrote, and `ctl-zbw512-zx` found all 240 tag words at the 16-bit word index XOR
    `0x1020` (byte offset XOR `0x2040`, the address rule of `PSP-VRAM-MIRROR-001`) and none at the plain index.
    These reads describe this context only.
  - *The depth a through-mode float z stores (`ge-through-z`).* The case now fills, scans and reads the depth
    words at that XOR index. In every cell exactly 256 depth words changed, the first at the sprite's first pixel,
    and all hold one value: `0x0000` for z = -1.0, -0.5, 0.0 and 0.5; `0x0001` for 1.5; `0xffff` for 65535.0,
    65535.5, 65536.0, 70000.0, +inf and the quiet NaN `0x7fc00000`. So the z is clamped to 0..65535 and its fraction
    is dropped, and +inf and that NaN store `0xffff`. The centre colour is `0x07e0` in every cell.
  - *After the `ge-through-z` run.* About 30 seconds after the probe unloaded, the console restarted by itself;
    the cause is not established. That revision restored neither the depth words it filled nor its colour block
    at `0x100000` (inside an XMB frame buffer), and it queued its lists without a GE context, so the GE state they
    set stayed behind. The case now draws its colour at `0x120000`, queues each list with its own GE context, and
    saves VRAM `0x110000..0x120fff` before the first cell and restores it after the last (`vram-restore`).

- **PSP-3000 single-case reruns of `ge-through-z` and `ge-depth-bounds` (2026-11-20 UTC, second sitting)**: the
  PSP-3000 and firmware identity of the entry above, XMB context, one launch per boot after the `transport-write`
  preflight (PSP-TRANSPORT-001 is not re-cited), with nobody operating the console. `ge-through-z` ran on boot 229
  at `1972d515c`, the revision that saves and restores its VRAM (an ancestor of this tree whose case section and
  Makefile CASE lines are identical to this tree's apart from the later #3343 scanout refusal), 23 records; `ge-depth-bounds` ran on boot 230 at `306579a11`
  with the binary of the boot 225 run, 63 records. Each envelope is acceptance-eligible with 0 blockers (evidence
  class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree), every record is PASS, each stream
  ends COMPLETE PASS and no `sceGeBreak` reset ran. The raw envelopes and host0 logs stay in the private campaign
  directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-20, second sitting) |
  | --- | --- | --- | --- |
  | `PSP-GE-THROUGHZ-001` | `z*-draw`, `z*-z`, `ge-through-z-done` (boot 229) | `vram-restore`; -inf, a negative NaN and a signalling NaN; other vertex formats; the game context | MEASURED again: 23 records and the done record, all PASS |
  | `PSP-GE-RASTER-004` | `edram`, `ctl-*`, `dw-*`, `dr-*`, `dc-*`, `ge-depth-bounds-done` (boot 230) | `display-check`, `vram-restore`; what the first run does not cite | MEASURED again: 63 records and the done record, all PASS |

  - *`ge-through-z` with its own colour block.* The stored depth words equal the boot 226 run's in every cell: 256
    changed words, the first at the sprite's first pixel, holding `0x0000` for z = -1.0, -0.5, 0.0 and 0.5,
    `0x0001` for 1.5 and `0xffff` for 65535.0, 65535.5, 65536.0, 70000.0, +inf and the quiet NaN `0x7fc00000`. With
    the colour block at `0x120000` every cell counted exactly 256 colour pixels (centre `0x07e0`), so the colour
    count is cited for this run. The peek of the case's own list read 0 in nine cells and the error `0x80000100`
    in `zm0p5` and `zinf`; the GE read idle in all eleven. `vram-restore` wrote back `0x4400` words and found 0
    that differed.
  - *No restart this time.* The console was read for 5 minutes 48 seconds after the probe unloaded and stayed on
    boot 229, idle; a soft reset then rebooted it normally. One run does not establish what caused the restart
    after the boot 226 run.
  - *`ge-depth-bounds` repeats.* Every record equals the boot 225 record word for word, except the queue id and
    elapsed-time words of the five `-draw` records and the display address in `display-check`: `0x04088000` was on
    screen this time and `0x04000000` on boot 225, each a 512-wide 8888 buffer of `0x88000` bytes. `vram-restore`
    wrote back `0x22000` words and found 0 that differed.

- **PSP-3000 single-case run of `vfpu-reserved-widths` (2026-11-10 UTC)**: one PSP-3000, XMB context, one launch on
  its own boot after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited), with the owner present
  (POWER RISK: reserved encodings). Firmware identity: console PSP-3000; system software 6.61
  (`flash0:/vsh/etc/version.txt`: `release:6.61:`, `system:58401@release_661,0x06060110:`); PSPLink `pspver`
  printed `0x06060010` ("6.6.0") in the XMB context on this boot, which the runner records as 6.6.0; custom
  firmware ARK-5 with cIPL, version 5.1.0 (operator-declared, not read by a tool). `vfpu-reserved-widths` (case
  184, `tests/fixtures/psp_oracle/probe_hle_issues.c`) on boot 182 at `c6abab53`, 9 records; an earlier attempt on boot
  181 was refused by the PC-side controller before any module started, and nothing ran. The launch commit is an
  ancestor of this tree, and its case section, case number and test id in `probe_hle_issues.c` and its Makefile
  CASE lines are identical to this tree's. The envelope is acceptance-eligible with 0 blockers (evidence class
  `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree), every record is PASS, the stream ends
  COMPLETE PASS, none of the four reserved words raised an exception, and passes 0 and 1 agree record for record.
  The raw envelope, host0 log and decoded table stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-10) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-RESERVED-001` | `vus2i-t-p0`, `vus2i-q-p0`, `vs2i-t-p0`, `vs2i-q-p0`, `vus2i-t-p1`, `vus2i-q-p1`, `vs2i-t-p1`, `vs2i-q-p1`, `vfpu-reserved-widths-done` (boot 182) | non-identity prefixes, other source or destination registers, other consoles | MEASURED: 8 records and the done record, all PASS |

  What the cells establish, for these exact words only. C000 holds (`0x80017fff`, `0x0000ffff`, `0x12345678`,
  `0xfedcba98`) and C010 (`0x11112222`, `0x33334444`, `0x55556666`, `0x77778888`); every other register word starts
  as the sentinel `0x7a5a5a5a`.
  - *`vus2i.t` and `vus2i.q` (`0xd03a8008`, `0xd03a8088`)* both wrote C200 = (`0x3fff8000`, `0x40008000`,
    `0x7fff8000`, `0x00000000`): the `vus2i.p` result of S000 and S001, each 16-bit half zero-extended and shifted
    left by 15, the low half to the even lane (the rule `PSP-VFPU-VUS2I-001` measured at `.s` and `.p`).
  - *`vs2i.t` and `vs2i.q` (`0xd03b8008`, `0xd03b8088`)* both wrote C200 = (`0x7fff0000`, `0x80010000`,
    `0xffff0000`, `0x00000000`): the `vs2i.p` result, each half shifted left by 16.
  - In all four the other 12 words of M200 kept the sentinel and C000 was unchanged: at `.t` and `.q` both forms
    read two source lanes and write four, as at `.p`.

- **PSP run of `hle-module-calls-edge` (2026-12-26 UTC)**: PSP-3000 (operator-declared model), pspver 6.6.1, custom firmware
  ARK-5.3.1, boot 412, game context, one launch of case 243 built from `4c5ed6e2e9b9` (branch
  `claude/psp-modules-threads-20261225`), 13 records and the done record, all PASS, no hang. The helper module of case 242 has a `module_start` and a `module_stop` of its own. The probe
  declares no SDK version. The raw records stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-HLE-MODULE-CALLS-002` | `me-busy-start`, `me-busy-stop`, `me-args-kernel`, `me-start-own`, `me-unload-own`, `me-live-thread`, `me-self-stop`, `me-self-stop-args`, `me-self-stop-refused` | `me-load-cut-52` and `me-load-cut-512` (`0x80020148`, see `PSP-HLE-MODULE-CALLS-001`); `me-path-kernel` (`0x80010002`) and `me-option-kernel` (`0x80020132`) depend on what the kernel's memory held; start and stop during a running entry; another SDK version | MEASURED (one run) |

  | Situation | PSP result |
  | --- | --- |
  | `sceKernelUnloadModule` 10 ms into a `module_start` of 60 ms on another thread | came back after 63 ms with `0x80020138`: it waited, and the module was started by then; the start answered the UID and wrote 0 |
  | the same during a `module_stop` of 60 ms | came back after 62 ms with the UID: it waited, and the stopped module went; the stop answered 0 |
  | `sceKernelStartModule` of a stopped module | `0x80020001`, status not written |
  | start, stop and `sceKernelGetModuleIdByAddress` after the unload | `0x8002012e`, status not written |
  | start with an argument block at `0x88000000` | `0x800200d3`, status not written; the module stays loaded (stop `0x80020134`, unload the UID) |
  | the probe starts its own, started module | `0x80020001`, status not written |
  | the probe unloads its own module | `0x80020138` |
  | stop and unload of a module whose own thread sleeps | stop 0, unload the UID; the thread is still there, waiting, and can be terminated |
  | the module's own thread calls `sceKernelStopUnloadSelfModuleWithStatus(0x11, 0, NULL, &status, NULL)` | the call does not return; `module_stop` ran once with (0, NULL) and its 0 went to `status`; the module is gone, and the thread that waited for the caller got `0x11` |
  | the same with 8 argument bytes, `module_stop` returning `0x44` | answers `0x80020138`, `status` is `0x44`, `module_stop` got a copy of the 8 bytes; the module stays started and stops and unloads normally afterwards |
  | the same, `module_stop` returning 1 | answers `0x80020136`, `status` is 1; the module stays started |

  Each `module_stop` ran on a thread of its own with priority `0x20`, stack `0x40000` and attribute `0x800000ff`, and
  `sceKernelGetModuleId` there and on the module's own thread answered the module's UID.

- **PSP runs of `hle-thread-time-calls`, the same with SDK 6.06 declared, and `hle-module-calls` (2026-12-26 UTC)**: the
  console and firmware of boot 412 above; boots 438 (case 240), 442 (case 244) and 440 (case 241), built from
  `4c5ed6e2e9b9`, game context, one launch each, 58, 59 and 56 records and the done records, all PASS, no hang. The raw
  records stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26) |
  | --- | --- | --- | --- |
  | `PSP-HLE-THREAD-TIME-001` | case 240: `tt-wait-never-started`, `tt-wait-ended-0x77`, `tt-wait-ended-minus-17`, `tt-wait-ended-0`, `tt-wait-gone`, `tt-wait-self`, `tt-wait-uid-0`, `tt-wait-uid-minus-1`, `tt-wait-uid-sema`, `tt-wait-running`, `tt-wait-running-negative`, `tt-wait-exit-delete`, `tt-wait-timeout-10ms`, `tt-wait-timeout-0`, `tt-wait-timeout-200`, `tt-wait-wakeup`, `tt-wait-release`, `tt-wait-terminate`, `tt-wait-terminate-delete`, `tt-wait-suspend`, `tt-wait-delete-refused`, `tt-wait-three-waiters`, `tt-cb-one`, `tt-cb-two`, `tt-cb-plain-wait`, `tt-cb-pending`, `tt-cb-pending-ended`, `tt-cb-pending-bad-uid`, `tt-cb-returns-1`, `tt-cb-target-ends-inside`, `tt-cb-timeout-inside`, `tt-cb-timeout-after`, `tt-cb-timeout-0`, `tt-dispatch-off`, `tt-interrupts-off`, `tt-alarm-handler`, `tt-libc-clock`, `tt-libc-time`, `tt-libc-second` | `tt-wait-timeout-1` left 1 of 1 µs, one reading; `tt-cache-*`; an ended thread in a handler; the plain form without dispatch | MEASURED (one run) |
  | `PSP-HLE-THREAD-TIME-002` | case 244, SDK 6.06 declared: `tt-wait-wakeup` and the other five rows with a waiter, `tt-libc-clock`, `tt-libc-time`, `tt-exit-uid-minus-1`, `tt-exit-uid-thread`, `tt-exit-uid-deleted`, `tt-exit-first`, `tt-exit-same-again`, `tt-exit-second`, `tt-exit-bad-after-good`, `tt-exit-uid-0`, `tt-exit-first-again`, `tt-exit-other-thread`, `tt-exit-delete-registered` | from which SDK version on; the wait type of the plain form and of other CB waits | MEASURED (one run) |
  | `PSP-HLE-MODULE-CALLS-001` | case 241: `mc-id-no-module`, `mc-id-by-address`, `mc-unload-loaded`, `mc-load-opt-low`, `mc-load-opt-high`, `mc-load-opt-flags-1`, `mc-load-opt-position-9`, `mc-load-opt-partition-9`, `mc-load-opt-size-0`, `mc-load-opt-size-16`, `mc-start-where`, `mc-start-again`, `mc-start-unloaded`, `mc-start-result-1`, `mc-start-result-2`, `mc-start-result-0x1234`, `mc-start-result-minus-1`, `mc-start-result-0x80020001`, `mc-start-opt-plain`, `mc-start-opt-zeros`, `mc-start-opt-size-0`, `mc-start-opt-size-16`, `mc-start-opt-stack-0x10`, `mc-start-opt-priority-5`, `mc-start-opt-priority-0x7f`, `mc-start-opt-partition-9`, `mc-stop-loaded`, `mc-stop-again`, `mc-stop-unloaded`, `mc-stop-result-1`, `mc-stop-result-2`, `mc-stop-result-minus-1`, `mc-stop-option`, `mc-unload-loaded`, `mc-unload-loaded`, `mc-unload-started`, `mc-unload-again`, `mc-wrong-uid-minus-1`, `mc-wrong-uid-0x7fffffff`, `mc-wrong-uid-thread`, `mc-wrong-uid-0`, `mc-load-missing`, `mc-load-no-device`, `mc-load-empty-path`, `mc-load-no-colon`, `mc-load-garbage`, `mc-load-empty-file` | another SDK version, see the next row | MEASURED (one run) |
  | `PSP-HLE-MODULE-CALLS-003` | case 245 (boot 450, 57 records and the done record, all PASS, no hang), SDK 6.06 declared: the rows of case 241 that the row above cites | from which SDK version on a wrong option size is refused | MEASURED (one run) |

  `sceKernelWaitThreadEndCB`:

  | Situation | PSP result |
  | --- | --- |
  | a pending callback, an unknown thread | `0x80020198`, and the callback stays pending |
  | a pending callback, an ended thread | the callback runs, then the exit status; the timeout word is untouched |
  | a callback of 30 ms from 10 ms on, the thread ends at 20 ms | the exit status after 40 ms, 290 of 300 ms left: the time left is that when the callback began |
  | the same from 5 ms on with a timeout of 15 ms | `0x800201a8` after 35 ms, 10 ms left |
  | the waiter is suspended, the thread ends at 80 ms, the waiter is resumed at 110 ms | the exit status, 220 of 300 ms left |
  | dispatch or interrupts off, a running or an ended thread | `0x800201a7`, timeout untouched |
  | in an alarm handler, a running thread | `0x80020064`, timeout untouched |
  | `sceKernelReferThreadStatus` of a waiter | wait type 9, with SDK 6.06 declared `0x109`; the wait's id is the thread's UID |

  The libc clocks, in both runs: `sceKernelLibcClock` is the low word of `sceRtcGetCurrentTick`; `sceKernelLibcTime` is
  the seconds since 1970 in UTC; `sceKernelLibcGettimeofday` gives the seconds since midnight UTC (`0x544f`, where the
  time was `0x6b2f57cf`) and a timezone record of 0 and 0, although the console's local time is five hours behind UTC.
  Both runs were on one UTC day, 26 December, about 6 minutes apart: what the seconds do at the next midnight is not
  measured. The runtime counts on from the midnight before the program started, without a jump.

  Modules, beyond what the entries around this one have:

  | Situation | PSP result |
  | --- | --- |
  | `sceKernelGetModuleIdByAddress` of 0, 4, `0x04000000`, `0x08000000`, `0x0c000000`, or a module's address with `0x40000000` | `0x8002012e` |
  | the same of `0x88000000`, `0xfffffffc`, or a module's address with `0x80000000` | `0x800200d3` |
  | load option position 9; partition 9 | `0x800200d8`; `0x80020132` |
  | load or start option of size 0 or 16 with no SDK version; with SDK 6.06 declared | loaded or started; `0x800201bc`, no status, and the module to start stays loaded |
  | start option stack `0x10`; priority 5 or `0x7f`; partition 9 | `0x80020194`; `0x80020193`; `0x80020132`; no status, the module stays loaded |
  | load of a missing file or folder, an empty path, a path with no device; an unknown device | `0x80010002`; `0x80020321` |
  | load of a file of 64 bytes `0x4e`; of an empty file | `0x80020148`; `0x80020130` |

  With SDK 6.06 declared every other code of case 241 is the same. Between no version and 6.06 nothing is measured: the
  runtime refuses a load or start option of another size from 2.08 on, the limit in uOFW's
  `src/kd/modulemgr/loadModuleChecks_inline.h`, and names it on stderr.

  Not modelled: the last row of the table, and the cut-off files of case 243. The runtime doesn't read a file the title's manifest
  does not declare: such a module is served by the host, whatever the file holds.

- **PSP-3000 run of a module-result test program (2026-12-25)**: PSP-3000 on custom firmware 6.61, operator-declared
  model, XMB context, one run, no hang. The program is not one of this harness's cases: it loads a helper module whose
  `module_start` and `module_stop` return the value it asks for, and keeps a weak import (attribute `0x0009`) of an
  export of that helper. Neither the program nor its raw output is in this repository.

  | Evidence id | Covers | Not covered | Outcome (2026-12-25) |
  | --- | --- | --- | --- |
  | `PSP-HLE-MODULE-RESULT-001` | results 1, 2, `0xffffffff` and `0x80001234` of `module_start` and of `module_stop`; a call into the module after its start failed; a second load of the same file | starting the second copy while the first one runs; the game context; an import that is not weak; another console | MEASURED (one run) |

  | `module_start` returned | `sceKernelStartModule` | status word |
  | --- | --- | --- |
  | 1 | 0 | 1 |
  | 2 | 2 | 2 |
  | `0xffffffff`, `0x80001234` | `0x800200d2` | `0x800200d2` |

  The module is gone each time, and a later stop or unload of its UID answers `0x8002012e`. The import stub is back in
  its unlinked form (`0x0000054c`, `0x00000000`), as it was before the first load. A call through it answers
  `0x8002013a`, and the program goes on.

  | `module_stop` returned | `sceKernelStopModule` | status word |
  | --- | --- | --- |
  | 1 | `0x80020136` | 1 |
  | 2 | 2 | 2 |
  | `0xffffffff`, `0x80001234` | `0x800200d2` | `0x800200d2` |

  The module stays and can be called, and `sceKernelUnloadModule` answers `0x80020138`. The same file can be loaded a
  second time and gets a UID of its own. Once `module_stop` returns 0, the stop and the unload work.

  The runtime gives the same answers. It links an import by its NID and does not write the stub's words, so only the
  call shows the unlinked state. A second load of the same file gets a UID and an image of its own here too. A
  module with a fixed link address has no second place, so its second load is still refused with `0x80020002`; that
  is the runtime's own limit ([#704](https://github.com/Jstar269/nakagawa-recomp/issues/704)), not a PSP answer.

- **PSP-3000 single-case run of `hle-module-nostart` (2026-12-08)**: PSP-3000 6.61 measurement. Firmware 6.61
  (`pspver` reports 6.6.0 in the XMB context), PSPLink v3.2.1, operator-declared model PSP-3000, XMB context, one
  launch on its own boot (boot 302) at `ef9efd3df`, 18 records and the done record, all PASS, teardown PASS, no
  exception report. Case 196 is in `tests/fixtures/psp_oracle/probe_hle_measure.c` and loads three helper PRXs
  built from `tests/fixtures/psp_oracle/probe_hle_nostart_helper.c` without crt0 and with no ELF entry: case 197
  (no `module_start`, no `module_stop`; exports only `module_info`), case 198 (only a `module_stop`, which writes a
  marker and returns 0) and case 199 (as case 197 plus one library export). The raw envelope and host0 log stay in
  the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-08) |
  | --- | --- | --- | --- |
  | `PSP-HLE-MODULE-NOSTART-001` | `nostart-load-query`, `nostart-start`, `nostart-unload-started`, `nostart-unload-started-stop`, `nostart-stop-unload`, `nostart-stop-loaded`, `nostart-start-twice`, `nostart-reload-loaded`, `nostart-reload-started`, `nostart-reload-after-unload`, `nostart-lib-load-start`, `nostart-lib-reload-started`, `nostart-lib-unload-started`, `stoponly-load-query`, `stoponly-unload-started`, `stoponly-unload-started-stop`, `stoponly-stop-unload`, `nostart-cleanup` (boot 302) | the game context, a helper with a `module_start`, a `module_stop` that returns nonzero | MEASURED (`hle-module-nostart`) |

  `hle-module-nostart` (#3939): every status word is preset to a sentinel, so a status the call did not write
  shows.

  | Cell | PSP result |
  | --- | --- |
  | load the start-less helper | a UID; `sceKernelQueryModuleInfo` gave `entry_addr` `0xffffffff`, text address `0x0a0ef800`, `nsegment` 1; `sceKernelGetModuleIdByAddress` answered right after the load |
  | `sceKernelStartModule` (no `module_start`) | returned the UID; status written 0 |
  | `sceKernelUnloadModule` right after the start | `0x80020138` (NOT_REMOVABLE); the module stayed, its query returned 0 |
  | `sceKernelStopModule` of the started start-less module | 0; status not written (no `module_stop`) |
  | `sceKernelUnloadModule` after the stop | returned the UID; `sceKernelGetModuleIdByAddress` afterwards `0x8002012e` |
  | `sceKernelStopModule` before any start | `0x80020134`; status not written |
  | `sceKernelUnloadModule` of a never-started module | returned the UID |
  | a second `sceKernelStartModule` | `0x80020001`; status not written |
  | a second `sceKernelLoadModule` of the same path while the first is loaded or started | succeeded: a new UID, its image at the first one's text address + `0x200` |
  | `sceKernelLoadModule` after an unload | a new UID; text address `0x0a0ef800` reused; a UID value can recur later (`0x05512761` was seen twice) |
  | the library helper | as the start-less helper; its second load succeeded with the library export declared twice |
  | stop-only helper: unload while started | `0x80020138`; `module_stop` not run |
  | stop-only helper: `sceKernelStopModule` | 0, status 0, `module_stop` ran once with argument size 4; the unload after it returned the UID |

  So a module with no `module_start` starts, cannot be unloaded until it is stopped, and stops with 0 whether or
  not it has a `module_stop`; a second start of it is refused.

- **PSP-3000 single-case run of `hle-self-stop-unload` (2026-11-08)**: system software 6.6.0 as reported by
  `pspver`, operator-declared model PSP-3000, XMB context, one launch on its own boot (boot 165) at `935f225d`,
  harness verdict ok, 6 records, all PASS, no exception, no hang. Case 167 is in
  `tests/fixtures/psp_oracle/probe_hle_measure.c` and loads the helper PRX of case 172
  (`tests/fixtures/psp_oracle/probe_hle_self_stop_helper.c`; the helper was case 168 when this run was made). The raw
  envelope and host0 log stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-08) |
  | --- | --- | --- | --- |
  | `PSP-HLE-SELFSTOP-001` | `self-stop-arg0`, `self-stop-arg0-cleanup`, `self-stop-arg1`, `self-stop-arg1-cleanup`, `self-stop-argp-past-ram`, `self-stop-argp-past-ram-cleanup` (boot 165) | a call from the module_start thread, a nonzero module_stop return | MEASURED (`hle-self-stop-unload`) |

  `hle-self-stop-unload` (#341): the helper module's own thread calls `sceKernelSelfStopUnloadModule`; the probe's
  thread never does. Three forms, each loaded and started fresh: `(0, 0, NULL)`, `(1, 0, NULL)` and `(0, 4, argp)`
  with an argp past the 64 MB of RAM (run last). In each, `sceKernelStartModule` returned the UID
  `sceKernelLoadModule` had returned for the helper (`out1` equal to `out0`), and the helper's `module_start` status
  was 0 (`out2`). All three behaved the same: the call did not return to its caller
  and the module was unloaded. The helper's thread reached the call and never resumed after it, its `module_stop`
  ran exactly once, and `sceKernelGetModuleIdByAddress` on the helper's code afterwards answered `0x8002012e` (the
  module is gone). Because that answer was below zero, the probe did not call `sceKernelStopModule` or
  `sceKernelUnloadModule`; the three `-cleanup` records hold only their preset sentinels. `module_stop` saw argument size 0
  and argp 0 for the first two forms; for the third it saw size 4 and an argp that was not the caller's
  out-of-RAM pointer, and the call was neither refused nor faulted. So a helper thread's self stop-unload runs
  `module_stop`, unloads the module and never returns to the calling thread.

- **PSP-3000 single-case runs of `vfpu-basic-arith` and `vfpu-vus2i` (2026-11-08)**: system software 6.6.0 as
  reported by `pspver`, operator-declared model PSP-3000, XMB context, one launch per case on its own boot, harness
  verdict ok, all PASS, no exception, no hang, both in `tests/fixtures/psp_oracle/probe_hle_issues.c`. `vfpu-basic-arith`
  (case 168) on boot 166 at `187681f0`, 359 records; `vfpu-vus2i` (case 171) on boot 164 at `3cf15b8c`, 120 records.
  The raw envelopes, host0 logs and decoded tables stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-08) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-VUS2I-001` | `vus2i-s-p0-*`, `vus2i-p-p0-*`, `vs2i-s-p0-*`, `vs2i-p-p0-*`, `vsgn-p-p0-*`, `vsgn-t-p0-*`, `vsgn-q-p0-*`, `vflush-vmov-p0-*`, `vflush-ctrl-p0-*`, `vus2i-s-p1-*`, `vus2i-p-p1-*`, `vs2i-s-p1-*`, `vs2i-p-p1-*`, `vsgn-p-p1-*`, `vsgn-t-p1-*`, `vsgn-q-p1-*`, `vflush-vmov-p1-*`, `vflush-ctrl-p1-*`, `vfpu-vus2i-done` (boot 164) | the `vflush-vadd-*` cells, non-identity prefixes, vus2i.t/.q | MEASURED (`vfpu-vus2i`) |
  | `PSP-VFPU-BASICARITH-001` | `vadd-s-p0*`, `vadd-p-p0*`, `vadd-t-p0*`, `vadd-q-p0*`, `vsub-s-p0*`, `vsub-p-p0*`, `vsub-t-p0*`, `vsub-q-p0*`, `vmul-s-p0*`, `vmul-p-p0*`, `vmul-t-p0*`, `vmul-q-p0*`, `vmin-s-p0*`, `vmin-p-p0*`, `vmin-t-p0*`, `vmin-q-p0*`, `vmax-s-p0*`, `vmax-p-p0*`, `vmax-t-p0*`, `vmax-q-p0*`, `vscl-p-p0*`, `vscl-q-p0*`, `vdiv-s-p0*`, `vmov-s-p0*`, `vmov-p-p0*`, `vmov-q-p0*`, `vabs-s-p0*`, `vabs-p-p0*`, `vabs-q-p0*`, `vneg-s-p0*`, `vneg-p-p0*`, `vneg-q-p0*`, `vzero-s-p0*`, `vzero-p-p0*`, `vzero-q-p0*`, `vone-s-p0*`, `vone-p-p0*`, `vone-q-p0*`, `vidt-p-p0*`, `vidt-q-p0*`, `vadd-s-p1*`, `vadd-p-p1*`, `vadd-t-p1*`, `vadd-q-p1*`, `vsub-s-p1*`, `vsub-p-p1*`, `vsub-t-p1*`, `vsub-q-p1*`, `vmul-s-p1*`, `vmul-p-p1*`, `vmul-t-p1*`, `vmul-q-p1*`, `vmin-s-p1*`, `vmin-p-p1*`, `vmin-t-p1*`, `vmin-q-p1*`, `vmax-s-p1*`, `vmax-p-p1*`, `vmax-t-p1*`, `vmax-q-p1*`, `vscl-p-p1*`, `vscl-q-p1*`, `vdiv-s-p1*`, `vmov-s-p1*`, `vmov-p-p1*`, `vmov-q-p1*`, `vabs-s-p1*`, `vabs-p-p1*`, `vabs-q-p1*`, `vneg-s-p1*`, `vneg-p-p1*`, `vneg-q-p1*`, `vzero-s-p1*`, `vzero-p-p1*`, `vzero-q-p1*`, `vone-s-p1*`, `vone-p-p1*`, `vone-q-p1*`, `vidt-p-p1*`, `vidt-q-p1*`, `vidt-s-p0`, `vidt-s-p1`, `vfpu-basic-arith-done` (boot 166) | non-identity prefixes, other vidt destination rows, vdiv.p/.t/.q | MEASURED (`vfpu-basic-arith`) |

  `vfpu-basic-arith` (#326): over 20 operand classes (zeros, denormals, normals, 2^127, FLT_MAX, infinities, quiet
  and signalling NaNs of both signs), all 400 ordered pairs for the binary forms, with `.s`, `.p`, `.t` and `.q`
  identical per pair, and passes 0 and 1 agreeing in every record. `vadd`, `vsub` and `vmul` are IEEE float32 with
  denormals flushed to zero on input and output (sign kept), round to nearest, and overflow to infinity. Any NaN
  operand and inf-inf give `0x7f800001` for `vadd` and `vsub`; `vmul` with a NaN operand or 0*inf gives `0x7f800001`
  or `0xff800001`, the sign being the XOR of the operand signs; input NaN payloads are never propagated. `vscl`
  equals `vmul` of the same pair. `vmin` and `vmax` compare the sign-magnitude bit pattern with denormals equal to
  zero, return the operand's raw bits, return the second operand on a tie, and order NaNs by sign beyond the
  infinities (a positive NaN is larger than +inf, a negative NaN smaller than -inf), the NaN returned with its own
  payload. `vdiv.s` gives 1/+0 = +inf, 1/-0 = -inf, and `0x7f800001` for 0/0, inf/inf and a NaN divisor, with a
  denormal divisor acting as zero. `vmov`, `vabs` and `vneg` are bitwise. `vzero`, `vone` and `vidt` write only the
  lanes of the width (`vidt.q` gives (1.0, 0, 0, 0), `vidt.p` gives (1.0, 0)); the `vidt.s` word did not fault and
  wrote lane 0 = 1.0, measured for destination row 0 only.

  `vfpu-vus2i` (#326): the two passes agree in all 60 cells. `vus2i` zero-extends each 16-bit half and shifts it
  left by 15 (result = half << 15), the low half to the even output lane and the high half to the odd lane: `.s`
  writes two words and `.p` four, and lanes beyond the width keep the sentinel (`0x00000001` gives `0x00008000`
  and 0; `0x0000ffff` gives `0x7fff8000` and 0; `0xffffffff` gives `0x7fff8000` twice). `vs2i` shifts each half
  left by 16 with the same lane order (`0x00008000` gives `0x80000000` and 0; `0xffffffff` gives `0xffff0000`
  twice). `vsgn.p`/`.t`/`.q` gives +1.0 for a positive input, -1.0 for a negative, +0 for both +0 and -0, 0 for
  positive and negative denormals, and for NaNs the sign bit decides (positive quiet and signalling NaNs give
  +1.0, a negative quiet NaN gives -1.0). With a pending S prefix, `vflush` did not clear it: the prefix applied to
  the first following instruction and was consumed, the same as the control without the `vflush`. The
  `vflush-vadd-*` cells did not return an addition result and are not cited.

- **PSP-3000 single-case runs of `vfpu-mfv-mtv`, `vfpu-wide-dot-matrix` and `vfpu-round-sep` (2026-11-09
  UTC)**: system software 6.61 (`flash0:/vsh/etc/version.txt`, read on 2026-11-10: `release:6.61:`,
  `system:58401@release_661,0x06060110:`); PSPLink `pspver` 0x06060010, which the runner records as 6.6.0 and
  which `pspver` prints in the XMB context (0x06060110 in the game context); custom firmware ARK-5 with cIPL,
  version 5.1.0 (operator-declared, not read by a tool). Operator-declared model PSP-3000, XMB context, one
  launch per case on its own boot after a mailbox reset, each after the `transport-write` preflight
  (PSP-TRANSPORT-001 is not re-cited), harness verdict ok, all PASS, acceptance-eligible with 0 blockers, no
  exception, no hang; passes 0 and 1 agree in every case. All three are in
  `tests/fixtures/psp_oracle/probe_hle_issues.c`: `vfpu-mfv-mtv` (case 174) on boot 167 at `1301371e`, 5 records;
  `vfpu-wide-dot-matrix` (case 173) on boot 168 at `b2271c93`, 367 records; `vfpu-round-sep` (case 176) on
  boot 169 at `f50333e8`, 15 records. Each launch commit is a pre-publication commit of the same case; its case
  section, case number and test id in `probe_hle_issues.c` and its Makefile CASE lines are identical to this
  tree's. The raw envelopes and host0 logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-09) |
  | --- | --- | --- | --- |
  | `PSP-VFPU-MFVMTV-001` | `mtv-mfv-p0`, `mtv-mfv2-p0`, `mtv-mfv-p1`, `mtv-mfv2-p1`, `vfpu-mfv-mtv-done` (boot 167) | other VFPU registers, mtv/mfv of a pair or quad | MEASURED (`vfpu-mfv-mtv`) |
  | `PSP-VFPU-WIDEDOT-001` | `vdot-p-p0*`, `vdot-q-p0*`, `vhdp-q-p0*`, `vcrsp-t-p0*`, `vqmul-q-p0*`, `vtfm-q-p0*`, `vhtfm-q-p0*`, `vmmul-q-p0*`, `vmmul-qt-p0*`, `vmscl-q-p0*`, `vmzero-q-p0*`, `vmidt-q-p0*`, `vmone-q-p0*`, `vmmov-q-p0*`, `vrot-q-p0*`, `vdot-p-p1*`, `vdot-q-p1*`, `vhdp-q-p1*`, `vcrsp-t-p1*`, `vqmul-q-p1*`, `vtfm-q-p1*`, `vhtfm-q-p1*`, `vmmul-q-p1*`, `vmmul-qt-p1*`, `vmscl-q-p1*`, `vmzero-q-p1*`, `vmidt-q-p1*`, `vmone-q-p1*`, `vmmov-q-p1*`, `vrot-q-p1*`, `vfpu-wide-dot-matrix-done` (boot 168) | non-identity prefixes, the .p/.t matrix forms, specials in off-diagonal matrix elements | MEASURED (`vfpu-wide-dot-matrix`) |
  | `PSP-VFPU-ROUNDSEP-001` | `vdot-rs-p0*`, `vmscl-rs-p0*`, `vmul-rs-p0*`, `vadd-rs-p0*`, `vsub-rs-p0*`, `vdot-rs-p1*`, `vmscl-rs-p1*`, `vmul-rs-p1*`, `vadd-rs-p1*`, `vsub-rs-p1*`, `vfpu-round-sep-done` (boot 169) | rounding modes other than the power-on mode | MEASURED (`vfpu-round-sep`) |

  `vfpu-mfv-mtv` (#326): `mtv.s` then `mfv.s` returned each of 17 words bit for bit through S000 (mtv
  `0x48e80000`, mfv `0x48690000`) and through S733 (`0x48e8007f`, `0x4869007f`): `0x00000000`, `0x80000000`,
  `0x00000001`, `0x80000001`, `0x007fffff`, `0x807fffff`, `0x7fc00011`, `0xffc00022`, `0x7f800033`,
  `0xff800044`, `0x7f800000`, `0xff800000`, `0x7f7fffff`, `0x3f800000`, `0xdeadbeef`, `0xffffffff` and a closing
  `0x00000000`. No denormal was flushed, no NaN was quieted and no payload changed.

  `vfpu-wide-dot-matrix` (#326): one rule reproduces all 537 cells of `vdot.p` (33), `vdot.q` (73), `vhdp.q`
  (73), `vtfm4.q` (73), `vhtfm4.q` (65), `vcrsp.t` (57), `vqmul.q` (73), `vmmul.q` (73) and `vmscl.q` (17), and
  the `vmmul.q` transposed-source cell. Denormal inputs count as zero. Each exact product is aligned to the
  largest term exponent and truncated toward zero one or two guard bits below its 24-bit mantissa (the cells fit
  either); the terms are summed exactly, so their order never changes the result; the sum is truncated toward
  zero to 24 bits, and a sum that carries into a higher binade is rounded to nearest even (the `vfpu-round-sep`
  cells below separate that case). Cells: (1, 2^-24, 2^-24, 2^-24) . (1, 1, 1, 1) = `0x3f800001`;
  (2^24, 1, 1, 1) . (1, 1, 1, 1) = `0x4b800001`; (1e8, 1, -1e8, 1) . (1, 1, 1, 1) = 0 in four orders;
  `vcrsp.t` (1, 2^-24, 2^-24) x (1, 1, 1) = (0, `0xbf7ffffe`, `0x3f7ffffe`).
  - *Terms:* `vhdp.q` is a0 b0 + a1 b1 + a2 b2 + b3 (a3 is ignored); `vtfm4.q` output j sums the recorded matrix
    image words 4j..4j+3 times the vector, and `vhtfm4.q` takes 1.0 for the fourth vector lane; `vcrsp.t` is
    (a1 b2 - a2 b1, a2 b0 - a0 b2, a0 b1 - a1 b0); `vqmul.q` is the quaternion product with w in lane 3.
  - *Specials:* in the multi-term forms any NaN operand, 0*inf or a sum of infinities of both signs gives
    `0x7f800001` and no NaN payload is propagated; one infinite term gives the infinity with the product's sign;
    a NaN or infinity reaches only the outputs whose terms include it. `vmscl.q` gives `0x7f800001` or
    `0xff800001` (the XOR of the operand signs) for a NaN or 0*inf, and a zero with the XOR sign for a
    denormal scalar.
  - *Constant and move forms:* `vmzero.q`, `vmidt.q` and `vmone.q` write sixteen 0.0, the identity and sixteen
    1.0; `vmmov.q` copies NaN payloads, denormals and -0 bit for bit (9 cells).
  - *`vrot.q` [c,s,0,0]* gives (cos, sin) of the angle times pi/2: 0 gives (1, 0); -0 (1, -0); 0.25
    (`0x3f6c835c`, `0x3ec3ef14`); 0.5 (`0x3f3504f0`, `0x3f3504f0`); 1 (-0, 1); 1.5 (`0xbf3504f0`, `0x3f3504f0`);
    2 (-1, -0); 3 (0, -1); 4 and 100 (1, 0); -0.5 (`0x3f3504f0`, `0xbf3504f0`); -1 (-0, -1); +inf and a quiet NaN
    (`0x7f800001`, `0x7f800001`); -inf (`0x7f800001`, `0xff800001`); a denormal (1, 0). Lanes 2 and 3 are 0 in
    every cell.

  `vfpu-round-sep` (#326): `vdot.q` (`0x64818088`), a . b with b = (1, 1, 0, 0) unless stated: (`0x3f800003`,
  `0x3f800000`) gives `0x40000002` (truncation would give `0x40000001`); (`0x3f800003`, `0x3f800003`,
  `0x3f800000`) . (1, 1, 1, 1) gives `0x40400003`; (`0x3f800001`, `0x3f800000`) gives `0x40000000`;
  (`0xbf800003`, `0xbf800000`) gives `0xc0000002`; (`0x3f800007`, `0x3f800000`) gives `0x40000004`;
  (`0x3f800005`, `0x3f800000`) gives `0x40000002`; (`0x40000001`, `0x40000000`) gives `0x40800000`. A sum that
  carries into a higher binade is therefore rounded to nearest, ties to even. `vmscl.q` (`0xf2018488`) and
  `vmul.s` (`0x64010008`) round single products to nearest: `0x3fc00001 * 0x3fc00001 = 0x40100002`
  (truncation would give `0x40100001`), `0x3fc00001 * 0xbfc00001 = 0xc0100002`,
  `0x3f800001 * 0x3f800001 = 0x3f800002` and `0x3fc00003 * 0x3fc00001 = 0x40100003`; `vmscl.q` also gives
  `0xbfc00001 * 0x3fc00001 = 0xc0100002` and `0xbfc00001 * 0xbfc00001 = 0x40100002`. `vadd.s`
  (`0x60010008`): `0x3f800003` + `0x3f800000` = `0x40000002`, `0x3f800001` + `0x3f000000` = `0x3fc00001`,
  `0xbf800003` + `0xbf800000` = `0xc0000002`; `vsub.s` (`0x60810008`): `0x3f800003` - `0xbf800000` =
  `0x40000002`.

- **PSP-3000 single-case runs of six probes (2026-11-08)**: system software 6.6.0 as reported by `pspver`,
  operator-declared model PSP-3000, XMB context, one launch per case, each after the `transport-write` preflight
  (PSP-TRANSPORT-001 is not re-cited). The runs of cases 162-165 and 170 and the boot-159 run of case 169 are
  acceptance-eligible with harness verdict ok and all PASS, and none raised an exception, but the PSP needed its
  watchdog after case 163; the boot-161 vcmp re-run is recorded as complete with no exception (its harness verdict
  is not cited here): `hle-io-seek` (case 162, boot 156, `59520eb0`,
  30 records), `vfpu-unmodeled` (case 163, boot 157, `d1d8558a`, 115 records), `hle-nickname-limit` (case 164, boot 155,
  `07e58170`, 16 records), `vfpu-quad-wb` (case 165, boot 159, `ecc203af`, 19 records), `vfpu-convert` (case 170,
  boot 160, `266552d0`, 229 records) and `vfpu-cc-cmov` (case 169: boot 159, `750c5fb1`, 217 records, and the
  vcmp re-run on boot 161, `831d54f0`, 153 records). The cases are in `tests/fixtures/psp_oracle/probe_hle_measure.c`
  (162, 164) and `tests/fixtures/psp_oracle/probe_hle_issues.c` (the rest). The raw envelopes, host0 logs and decoded
  tables stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-08) |
  | --- | --- | --- | --- |
  | `PSP-HLE-IO-SEEK-001` | `io-seek-flash-*`, `io-seek-ms-*`, `io-seek-umd-*` (boot 156) | other flash0 files, other devices, the position after a successful ioctl seek on Memory Stick | MEASURED (`hle-io-seek`) |
  | `PSP-VFPU-UNMODELED-001` | `vsgn-q-p0-*`, `vt4444-p-p0-*`, `vt4444-t-p0-*`, `vbfy1-s-p0-*`, `vbfy1-t-p0-*`, `vbfy2-p-p0-*`, `vcrs-s-p0-*`, `vcrs-p-p0-*`, `vcrs-q-p0-*`, `cmov0-p0-*`, `cmov1-p0-*`, `cmov2-p0-*`, `cmov3-p0-*`, `mfvc255-p0`, `mtvc255-zero-p0`, `mtvc255-val-p0`, `vsgn-q-p1-*`, `vt4444-p-p1-*`, `vt4444-t-p1-*`, `vbfy1-s-p1-*`, `vbfy1-t-p1-*`, `vbfy2-p-p1-*`, `vcrs-s-p1-*`, `vcrs-p-p1-*`, `vcrs-q-p1-*`, `cmov0-p1-*`, `cmov1-p1-*`, `cmov2-p1-*`, `cmov3-p1-*`, `mfvc255-p1`, `mtvc255-zero-p1`, `mtvc255-val-p1`, `vfpu-unmodeled-done` (boot 157) | exceptions: none occurred; the cause of the watchdog recovery afterwards | MEASURED (`vfpu-unmodeled`) |
  | `PSP-HLE-NICKNAME-001` | `reg-*`, `nick-len-*` (boot 155) | the maximum nickname length, lengths below the stored string | MEASURED (`hle-nickname-limit`) |
  | `PSP-VFPU-QUADWB-001` | `lvq-wb-*-p0`, `svq-wb-*-p0`, `svq-wb-run-p0`, `lvq-wb-*-p1`, `svq-wb-*-p1`, `svq-wb-run-p1`, `vfpu-quad-wb-done` (boot 159) | other base registers, unaligned bases | MEASURED (`vfpu-quad-wb`) |
  | `PSP-VFPU-CONVERT-001` | `vf2iz-s-sc0-p0-*`, `vf2iz-s-sc1-p0-*`, `vf2iz-s-sc8-p0-*`, `vf2iz-s-sc15-p0-*`, `vf2iz-s-sc16-p0-*`, `vf2iz-s-sc23-p0-*`, `vf2iz-s-sc30-p0-*`, `vf2iz-s-sc31-p0-*`, `vf2iz-q-sc0-p0-*`, `vf2iz-q-sc1-p0-*`, `vf2iz-q-sc8-p0-*`, `vf2iz-q-sc15-p0-*`, `vf2iz-q-sc16-p0-*`, `vf2iz-q-sc23-p0-*`, `vf2iz-q-sc30-p0-*`, `vf2iz-q-sc31-p0-*`, `vf2in-s-sc0-p0-*`, `vf2in-s-sc8-p0-*`, `vf2iu-s-sc0-p0-*`, `vf2iu-s-sc8-p0-*`, `vf2id-s-sc0-p0-*`, `vf2id-s-sc8-p0-*`, `vi2f-s-sc0-p0-*`, `vi2f-s-sc8-p0-*`, `vi2f-s-sc31-p0-*`, `vi2f-p-sc0-p0-*`, `vi2f-p-sc8-p0-*`, `vi2f-p-sc31-p0-*`, `vi2f-t-sc0-p0-*`, `vi2f-t-sc8-p0-*`, `vi2f-t-sc31-p0-*`, `vi2f-q-sc0-p0-*`, `vi2f-q-sc8-p0-*`, `vi2f-q-sc31-p0-*`, `vi2s-q-p0-*`, `vi2us-q-p0-*`, `vi2c-q-p0-*`, `vi2uc-q-p0-*`, `vf2iz-s-sc0-p1-*`, `vf2iz-s-sc1-p1-*`, `vf2iz-s-sc8-p1-*`, `vf2iz-s-sc15-p1-*`, `vf2iz-s-sc16-p1-*`, `vf2iz-s-sc23-p1-*`, `vf2iz-s-sc30-p1-*`, `vf2iz-s-sc31-p1-*`, `vf2iz-q-sc0-p1-*`, `vf2iz-q-sc1-p1-*`, `vf2iz-q-sc8-p1-*`, `vf2iz-q-sc15-p1-*`, `vf2iz-q-sc16-p1-*`, `vf2iz-q-sc23-p1-*`, `vf2iz-q-sc30-p1-*`, `vf2iz-q-sc31-p1-*`, `vf2in-s-sc0-p1-*`, `vf2in-s-sc8-p1-*`, `vf2iu-s-sc0-p1-*`, `vf2iu-s-sc8-p1-*`, `vf2id-s-sc0-p1-*`, `vf2id-s-sc8-p1-*`, `vi2f-s-sc0-p1-*`, `vi2f-s-sc8-p1-*`, `vi2f-s-sc31-p1-*`, `vi2f-p-sc0-p1-*`, `vi2f-p-sc8-p1-*`, `vi2f-p-sc31-p1-*`, `vi2f-t-sc0-p1-*`, `vi2f-t-sc8-p1-*`, `vi2f-t-sc31-p1-*`, `vi2f-q-sc0-p1-*`, `vi2f-q-sc8-p1-*`, `vi2f-q-sc31-p1-*`, `vi2s-q-p1-*`, `vi2us-q-p1-*`, `vi2c-q-p1-*`, `vi2uc-q-p1-*`, `vfpu-convert-done` (boot 160) | prefixes other than identity | MEASURED (`vfpu-convert`) |
  | `PSP-VFPU-CCCMOV-001` | `vcmp-c00-*`, `vcmp-c01-*`, `vcmp-c02-*`, `vcmp-c03-*`, `vcmp-c04-*`, `vcmp-c05-*`, `vcmp-c06-*`, `vcmp-c07-*`, `vcmp-c08-*`, `vcmp-c09-*`, `vcmp-c0a-*`, `vcmp-c0b-*`, `vcmp-c0c-*`, `vcmp-c0d-*`, `vcmp-c0e-*`, `vcmp-c0f-*`, `vcmovt0-*`, `vcmovt1-*`, `vcmovt2-*`, `vcmovt3-*`, `vcmovt4-*`, `vcmovt5-*`, `vcmovt6-*`, `vcmovf0-*`, `vcmovf1-*`, `vcmovf2-*`, `vcmovf3-*`, `vcmovf4-*`, `vcmovf5-*`, `vcmovf6-*`, `cc-initial-p0`, `cc-roundtrip-p0`, `cc-initial-p1`, `cc-roundtrip-p1`, `vfpu-cc-cmov-done` (boots 159 and 161) | vcmp with a prefix | MEASURED (`vfpu-cc-cmov`) |

  `hle-io-seek` (#1380): on a flash0 file opened read-only every refused seek leaves the position unchanged. The
  64-bit `sceIoLseek` of SET -1, SET size+16, END +16 and END -(size+1) returns `0x80010016` in the low word and
  `0xffffffff` in the high word; SET `0x100000000` and SET `0xFFFFFFFF` return low `0x80010016` with a zero high
  word; `sceIoLseek32` of the same offsets returns `0x80010016`. Every `sceIoIoctl` file command on a probe-owned
  Memory Stick file (seek `0x01010005` to -1, 8, 16 and 32; queries `0x01020004`, `0x01020003`, `0x01020006`,
  `0x01020007` and `0x01030008`) returns `0x80020325` and changes nothing. On a disc0 file the ioctl seek to -1
  returns `0x80010005`, to the file size returns 0 and to size+1 returns `0x80010005` (range-checked at the size,
  inclusive); the position ioctl returns 0 and writes only the low out word. `sceIoWrite` on a `PSP_O_RDONLY`
  descriptor returns `0x80020323` and leaves the file unchanged; `PSP_O_RDONLY|PSP_O_CREAT` on a missing file fails
  the open with `0x80010016` and creates nothing. No flash0 or disc0 byte was recorded.

  `vfpu-unmodeled` (#326): no instruction raised an exception and every form executed; the two passes agree.
  `vcrs.s`, `vcrs.p` and `vcrs.q` execute and write one, two and four words (lane 3 of `vcrs.q` is 0; VFPU_CC is
  unchanged). `vcmov` with imm3 7 (`0xd2a70000`, `0xd2a701ff`, `0xd2a7808f`) changed no register word at VFPU_CC
  `0x00`, `0x3f` or `0x15`, and `0xd2bfff00` moved three lanes unconditionally at all three: condition 7 is always
  clear, and both lanes read it so (`check_vcmov_condition_seven`). `mfvc` of control 255
  returns 0, and `mtvc` to control 255 changes none of controls 0-15. `vsgn.q`, `vt4444.p`/`.t`, `vbfy1.s`/`.t` and
  `vbfy2.p` write result words with and without a negate-all S prefix. After the launch the PSP did not answer
  PSPLink and needed its watchdog to recover; the last words run were the control-255 `mtvc`, so those words stay
  a POWER RISK.

  `hle-nickname-limit` (W-NET-1, #2197): read-only, no registry write and no value bytes recorded.
  `sceRegOpenRegistry` returns 0, `/CONFIG` and `/CONFIG/SYSTEM` open, and `sceRegGetKeyInfo` of the `owner_name`
  key returns 0 with type 3 (a string). `sceUtilityGetSystemParamString` returned 0 at every tested buffer length
  (`0x10`, `0x11`, `0x20`, `0x21`, `0x40`, `0x41`, `0x80` and `0x81`), never `0x80110102`, so no refusal boundary
  is bracketed. The maximum nickname length is not answered.

  `vfpu-quad-wb` (#326): the write-back flag (word bit 1) did not change the base register in any form, and the
  access used base plus the instruction offset. `lv.q` with wb (`0xd9400002`, `0xd9400012`, `0xd9400022`,
  `0xd940fff2`: offsets 0, +16, +32, -16) left the base unchanged and loaded the four buffer words at base +
  offset. `sv.q` with wb (`0xf9400002`, `0xf9400012`, `0xf9400022`, `0xf940fff2`) left the base unchanged and
  stored the four seeded lanes at base + offset. Four wb `sv.q` at +0, +16, +32 and +48 from one base showed no
  drift and each store hit its own offset. Only an aligned base in one register inside a probe-owned buffer was
  tested; no exception was raised.

  `vfpu-convert` (#326): the two passes agree in all 114 cells. `vf2iz` truncates toward zero and saturates
  (2^31 and above, +inf and every NaN give `0x7fffffff`; -2^31 and below and -inf give `0x80000000`; denormals and
  -0 give 0); scale 16 and 31 shift the binary point and saturate from `0x4effffff` and 1.0. `vf2in` rounds to
  nearest even, `vf2iu` up and `vf2id` down, with the same saturation and NaN results. `vi2f` rounds to nearest
  (`0x7fffffff` gives `0x4f000000`) and a scale divides by 2^scale. `vi2s.q` takes the upper 16 bits of each lane
  pair, `vi2c.q` the top bytes of four lanes, `vi2us.q` bits 30..15 and `vi2uc.q` bits 30..23, the unsigned forms
  clamping negatives to 0. `.p`, `.t` and `.q` agree with `.s` lane for lane. The scale regression (#2809)
  checks scales 0, 8 and 31 in `tests/native/vfpu_interp_selftest.c` at all four widths and in
  `tools/test_codegen_fp_convert.py` through compiled generated scalar instructions. It pins the published rounding
  example and uses fixed result words derived from this rule for the remaining cases.

  `vfpu-cc-cmov` (#326): VFPU_CC reads `0x20` at launch. Of the values written with `mtvc` only the low six bits are
  stored (bits 6 and up read back as 0). `vcmovt` and `vcmovf` with imm3 0-5 are all-or-nothing over the lanes of the
  width: `vcmovt` moves iff CC bit imm3 is set and `vcmovf` iff it is clear; lanes beyond the width keep their old
  value. imm3 6 is per lane: lane j moves for `vcmovt` iff CC bit j is set and for `vcmovf` iff it is clear. After
  `vcmp`, a plain `mfvc` straight after the instruction returns the old CC (255 of 256 cells; the boot-159 "CC
  unchanged" reading was this stale read); after `vsync` or `vflush`, which agree in all 256 cells, bits 0-3 hold the
  per-lane results (lane j at bit j), bit 4 the OR and bit 5 the AND of the lanes the instruction covers. `vcmp.s`
  writes only lane 0 and recomputes bits 4 and 5 from it; `vcmp.q` writes all four lane bits. The vcmov cells ran as
  a second launch on boot 159 because the mailbox reset was refused; the vcmp cells ran on their own boot 161.

- **PSP-3000 single-case run of the `hle-audio-rest` probe on commit `8db3ec9d` (2026-11-06)**: system software
  6.61, ARK-5.1.0 (owner); `pspver` 6.6.0, the firmware declared to the runner. PSPLink 3.2.1, operator-declared
  model PSP-3000, XMB context. `hle-audio-rest` (case 159, `tests/fixtures/psp_oracle/probe_hle_measure.c`) on boot 138,
  after the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Both envelopes are acceptance-eligible
  with 0 blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict
  golden sequence (102 records and the done record), all PASS. The raw envelopes and host0 logs stay in the private
  campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-06, `8db3ec9d`) |
  | --- | --- | --- | --- |
  | `PSP-HLE-AUDIO-REST-001` | `audio-rest-1024-*`, `audio-rest-2048-*`, `audio-rest-4096-*`, `hle-audio-rest-done` (boot 138) | mono channels, other sizes or frequencies, several channels at once, non-blocking output, the game context | MEASURED (`hle-audio-rest`) |

  `hle-audio-rest` (#279): for each stereo channel of F = 1024, 2048 and 4096 frames, 32 back-to-back blocking
  outputs, with the rest length read right after each return. For these exact states:
  - *Return value:* `sceAudioOutputBlocking` returns F, not 0.
  - *Timing:* the first call returns at once (about 0.1 ms); each later one returns one block after the previous
    return (mean 23.37, 46.47 and 92.90 ms against blocks of 23.22, 46.44 and 92.88 ms at 44.1 kHz).
  - *Rest length at return:* `sceAudioGetChannelRestLen` and `sceAudioGetChannelRestLength` agree and read F or
    F - 64, so a channel holds one block (less any 64-sample unit already played) when a blocking output returns,
    never two.
  - *Drain:* after the last return the rest length reaches 0 within about one block, and `sceAudioChRelease` then
    returns 0.

- **PSP-3000 single-case run of `hle-audio-rest-short` (night of 2026-12-25 to 26 UTC)**: one PSP-3000, game context,
  one launch on boot 378. Case 206 (`tests/fixtures/psp_oracle/probe_hle_measure.c`) at `a45e344a5fce`: complete, 171 of
  171 records, all PASS, acceptance-eligible. The raw log stays private.

  | Evidence id | Cells cited | Not cited | Outcome |
  | --- | --- | --- | --- |
  | `PSP-HLE-AUDIO-REST-002` | `audio-short-ch256-*`, `audio-short-ch768-*`, `audio-short-out2-256-*`, `audio-short-out2-768-*`, `audio-short-src768-*`, `hle-audio-rest-short-done` (boot 378) | mono channels, other sizes or frequencies, several channels at once, non-blocking output | MEASURED (`hle-audio-rest-short`) |

  32 back-to-back blocking outputs on each channel, with the rest length read right after each return (#2361, #6095).
  The first three outputs, the time each call took in microseconds and the frames left:

  | Channel | First output | Second | Third |
  | --- | --- | --- | --- |
  | regular, 256 frames | 116, 192 left | 4371, 256 left | 5790, 256 left |
  | regular, 768 frames | 133, 704 left | 15983, 768 left | 17408, 768 left |
  | Output2, 256 frames | 48, 256 left | 5834, 256 left | 5800, 256 left |
  | Output2, 768 frames | 68, 768 left | 17442, 768 left | 17398, 768 left |
  | SRC, 768 frames at 44100 Hz | 69, 768 left | 17439, 768 left | 17410, 768 left |

  - *One block is left* at each return, on all three kinds of channel, and a call takes one block's time (5805 us for
    256 frames, 17415 us for 768). Every later output reads as the third.
  - *A regular channel's first output* leaves 64 frames less, and the second returns when those 192 or 704 frames have
    played (4354 and 15964 us). So the 64 frames are out of the queue and are not only left out of the count.

- **PSP-3000 single-case run of `ge-tex-cache` (2026-12-26 UTC)**: game context, one launch on boot 392, commit
  `acad7c488d90`, case 280 of `tests/fixtures/psp_oracle/probe_ge_sample.c`. 309 records and the done record, all PASS
  and acceptance-eligible; no list timed out and the console was clean afterwards. One console, one launch. The raw
  records stay in the private campaign directory. From the run's envelope and log: model label PSP-3000, recorded by
  the operator; system software 6.61 (the device reports 6.6.1); custom firmware ARK 5.3.1; source commit binding
  MATCH. The `transport-write` preflight was staged at 03:22:46 UTC and passed. The launch lay between the full
  check at 03:24:12 UTC and the end with status 0 at 03:24:46 UTC. An earlier attempt on this boot stopped before any
  launch.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26, `acad7c488d90`) |
  | --- | --- | --- | --- |
  | `PSP-GE-TEXCACHE-001` | `ram-*`, `vram-*`, `big-*`, `clut-*`, `t8-*`, `rtt-*`, `over-*`, `xfer-*`, `line-*`, `k1-*` (103 cells, by the old, new, third and other texels of their second picture) and `ge-tex-cache-done` (boot 392) | other formats than 8888 texels and T8 with an 8888 palette, mip levels, bilinear reads, a palette in another format, a page read under another format or size, a break of 50 ms for VRAM, a new frame on the display between two draws, the XMB context, another console, the wait timings | MEASURED (`ge-tex-cache`) |

  Each cell draws a texture, rewrites it, does one thing or nothing and draws it again (#5676, #3311). "Old" is a
  texel as it was at the first draw. Memory held every new texel before the second draw, except in the `cn` cells; it
  was not counted where the GE itself made the change. No texel was ever anything but old, new or, in the `over`
  cells, the second picture's.
  - *A page that was read stays old* (1024 of 1024 texels of a 4 KiB page): in the same list and in the next one, in
    main memory and in VRAM, whether the CPU stored it past its cache or through it with a write-back. In main memory
    also 50 ms later.
  - *TEXFLUSH ends that*: every texel of a rewritten page was new, in all cells whose data had reached memory. One
    cell is an exception, the block transfer below.
  - *What does not end it*: TEXSYNC, the same texture address set again, and another address set and then the first
    again without a draw in between.
  - *Other textures push it out, somewhere above 8 KiB and by 16 KiB at the latest.* After a draw of another texture
    of 1, 2, 4 or 8 KiB the page was all old, after one of 16 KiB all new; the same for a page of 1 KiB. No size in
    between was asked. A page of 32 KiB was all new at its second draw, with and without a TEXFLUSH.
  - *The size does not follow from these cells.* A cache that gives each address one place of its own is out: in main memory
    the other texture lay exactly 16 KiB before the page. `PSP-GE-TEXCACHE-002` asked in steps of 1 KiB: it is the 9th KiB of
    others that starts to push a page out. The pixels of the other texture were not read back.
  - *One texel brings in 4 x 8 texels* (8888: 128 bytes), those of columns 4 to 7 and rows 0 to 7 for texel (5, 3):
    eight rows of a linear page, 16 bytes of each, and the same 4 x 8 texels of a swizzled one. One row brought in its
    eight rows, one column its four columns.
  - *A palette is read by CLUTLOAD alone.* A rewritten palette showed after a CLUTLOAD, with and without a TEXFLUSH,
    and not after a TEXFLUSH alone or its address set again. A T8 page that was read keeps its *indices*: the new
    palette showed on it without a TEXFLUSH, new indices only after one.
  - *What the GE draws* is as old to a texture that was read as what the CPU stores (`rtt`, `over-warm`), also in the
    next list, until a TEXFLUSH. A region that was not read before shows what was drawn last without one: also the
    rows that a second frame buffer over the same bytes drew (`over-cold`, `PSP-GE-RTT-001`'s cold fetch).
  - *A block transfer does not hold up the draw behind it.* With a TEXFLUSH right behind the transfer in the same
    list, 140 of 512 texels were old, all in texel rows 24 to 31; with the draw in a list of its own, none. The
    transfer was most likely still running. A race: the number is this one run's. TEXSYNC behind a
    transfer: `PSP-GE-TEXCACHE-002`.
  - *Stores that stay in the CPU's cache* are not seen, with a TEXFLUSH or without. In the `cn-flush` cells 52 to 128
    of 1024 texels were new, mostly in runs of 16 texels (64 bytes): most likely lines that the CPU's cache wrote back
    in the meantime.

- **PSP-3000 single-case run of `ge-tex-cache-2` (2026-12-26 UTC)**: game context, one launch on boot 434, commit
  `f8c129fac6b0`, case 281 of `tests/fixtures/psp_oracle/probe_ge_sample.c`. 214 records and the done record, all PASS and
  acceptance-eligible; no list timed out and the console was clean afterwards. One console, one launch. The raw log stays
  in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-12-26, `f8c129fac6b0`) |
  | --- | --- | --- | --- |
  | `PSP-GE-TEXCACHE-002` | `cap-*`, `capv-*`, `cap1-*`, `lru*`, `alias-*`, `as-*`, `ctx-*`, `t4-*`, `t8-*`, `t16-*`, `t32-*`, `565-*`, `dxt1-*`, `dxt3-*`, `dxt5-*`, `xf-*` (107 cells) and `ge-tex-cache-2-done` (boot 434) | 5551 and 4444 texels, mip levels, bilinear reads, a DXT page of less than 4 KiB, 9 and 10 KiB in VRAM and in other formats than 8888, the wait timings | MEASURED (`ge-tex-cache-2`) |

  Each cell reads a page of texels after a TEXFLUSH, the CPU rewrites it past its cache, and a second list reads it again
  with something in between and no TEXFLUSH. "Old" is a texel as it was at the first read.
  - *Up to 8 KiB of other texels leave a page alone; more than 8 don't.* A 4 KiB page of 8888 in main memory: all old after
    8 KiB of others, half old after 9 (rows 8 to 15 and 24 to 31), all new after 10 to 16. A 1 KiB page: all new after 9 to
    15 KiB (all old after 8: `PSP-GE-TEXCACHE-001`). In VRAM all new after 11 to 13; 9 and 10 were not asked there. 4 KiB
    pages in 4, 8, 16 and 32 bits: all old after 4 and 8 KiB of their own format, all new after 12 and 16.
  - *What was read last stays.* With 8 KiB of others, the page again and 8 KiB more, the page was all old.
  - *No fixed places that repeat every 16 KiB*: eight pieces of 1 KiB, each a multiple of 16 KiB behind the page's first,
    left it all old.
  - *How large the cache is does not follow.* A 4 KiB page that outlasts 8 KiB of others needs 12 KiB if what was read
    longest ago goes first, but then a 1 KiB page would outlast 9 to 11 KiB, and it does not. Caches of up to 20 KiB with one
    to 64 sets, chosen by plain address bits, and either order were tried against these cells, read row by row: none fits them all.
  - *One texel brings in 16 bytes of each of eight rows*, 128 bytes, in every plain format: 32 texels in 32 bits, 64 in 16,
    128 in 8 and 256 in 4.
  - *DXT is kept unpacked*, as far as the cells show: one texel brings in 4 x 8 texels in DXT1, DXT3 and DXT5, as many as
    of 32 bits. The 4 KiB pages of `dxt*-o4` to `-o16` are 16 or 32 KiB unpacked, more than stays by itself, and were all
    new; how much else pushes out a small DXT texture is not measured.
  - *The cache goes by address and bytes, not by the texture's description.* The same bytes read as 565, with half the
    buffer width, swizzled or as a smaller texture still show old texels: all of them as 565, swizzled and smaller, half
    of them at the other width. A page read as 565 and then as 8888 is all old. Between 8 and 32 or 4 bits part or all of
    the texels were neither the old nor the new ones: a T8 page read as 8888 showed `0x151515` in every texel, where its
    words are `0x0a150a15`.
  - *A GE context*: a list with a context of its own that comes first, or an empty one between the two, and the page is
    all new; on the second list alone it changes nothing.
  - *TEXSYNC waits for a block transfer.* A TEXFLUSH right behind the transfer in the same list left 100 or 104 of 4,096
    texels old in each of eight runs, all in the first 20 columns of rows 1 to 7. With a TEXSYNC before the TEXFLUSH or behind
    it, or 256 NOPs before it, none in eight runs each.

- **PSP-3000 triangle on boot 265 (2026-11-30)**. Case 193 ran in standalone PSPLink with no
  framebuffer on display. The GE finished the list and went idle. The probe restored the context
  and all 256 words. Issue #343, comment 7289343145, gives the build and PRX in the corpus.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-30, `b553caffd`) |
  | --- | --- | --- | --- |
  | `PSP-GE-PIXEL-001` | `solid-triangle-8888-v1-guard`, `solid-triangle-8888-v1-input`, `solid-triangle-8888-v1-draw`, `solid-triangle-8888-v1-restore`, `solid-triangle-8888-v1-r*`, `solid-triangle-8888-v1-done` | other triangles or scanout states | MEASURED (`solid-triangle-8888-v1`) |

- **PSP-3000 single-case run of the `ge-rtt` probe on commit `cb3702cf` (2026-11-06)**: system software 6.61,
  ARK-5.1.0 (owner); `pspver` 6.6.0, the firmware declared to the runner. PSPLink 3.2.1, operator-declared model
  PSP-3000, XMB context. `ge-rtt` (case 158, `tests/fixtures/psp_oracle/probe_ge_sample.c`) on boot 137, after the
  `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited). Both envelopes are acceptance-eligible with 0
  blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict golden
  sequence (126 records and the done record), all PASS; every list reached GE idle. The raw envelopes and host0
  logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-06, `cb3702cf`) |
  | --- | --- | --- | --- |
  | `PSP-GE-RTT-001` | `cpu-*`, `flush-*`, `noflush-*`, `warm-noflush-*`, `warm-flush-*`, `warm-texsync-*`, `warm-both-*`, `565-flush-*`, `565-warm-noflush-*`, `ge-rtt-done` (boot 137) | the texture cache's size, line or eviction rule, fetches across lists, a 5650 target with a TEXFLUSH after a warm fetch, other formats, the wait timings | MEASURED (`ge-rtt`) |

  `ge-rtt` (#343): in one display list each cell draws a flat colour C1 over the first 16x4 texels of a VRAM
  target the CPU filled with a pattern P0, and fetches those texels into a colour buffer before and after the
  draw. Every list starts with TEXFLUSH. What the cells establish, for these exact states only:
  - *Cold fetch:* a fetch of a region not fetched earlier in the list reads what the CPU wrote (`cpu`) or what
    the GE drew, with or without TEXFLUSH after the draw (`flush`, `noflush`, `565-flush`).
  - *Warm fetch:* once the region has been fetched, a fetch after the draw reads the old P0 texels
    (`warm-noflush`, `565-warm-noflush`) unless TEXFLUSH comes between the draw and the fetch (`warm-flush`, and
    `warm-both` with TEXSYNC before it). TEXSYNC alone does not (`warm-texsync`).
  - *5650:* a 5650 target sampled as 5650 writes each channel expanded by replicating its high bits (C1, stored
    as `0x241c`, reads `0x002182e7`).

- **PSP-3000 single-case runs of the `hle-std-handles` and `ge-weight` probes on commit `d5fed0ba`
  (2026-11-06)**: system software 6.61, ARK-5.1.0 (owner); `pspver` 6.6.0, the firmware declared to the runner.
  PSPLink 3.2.1, operator-declared model PSP-3000, XMB context. `hle-std-handles` (case 156,
  `tests/fixtures/psp_oracle/probe_hle_measure.c`) on boot 135 and `ge-weight` (case 157,
  `tests/fixtures/psp_oracle/probe_ge_sample.c`) on boot 136, each after the `transport-write` preflight
  (PSP-TRANSPORT-001 is not re-cited). All four envelopes are acceptance-eligible with 0 blockers: evidence class
  `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict golden sequence
  (`hle-std-handles` 4 records and the done record, `ge-weight` 288 and the done record), all PASS; every
  `ge-weight` list reached GE idle. The raw envelopes and host0 logs stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-06, `d5fed0ba`) |
  | --- | --- | --- | --- |
  | `PSP-HLE-STDIO-001` | `stdio-handles`, `stdio-write-stdout`, `stdio-write-stderr`, `stdio-close-stdout`, `hle-std-handles-done` (boot 135) | a read from Stdin, the handles in the game context, the UID values on other boots | MEASURED (`hle-std-handles`) |
  | `PSP-GE-WEIGHT-001` | `f32-w1-*`, `u8-w1-*`, `u16-w1-*`, `u8-hi-*`, `u16-hi-*`, `f32-neg-*`, `f32-c1-*`, `f32-c3-*`, `f32-c4-*`, `f32-c5-*`, `f32-c6-*`, `f32-c7-*`, `f32-c8-*`, `u8-c3-*`, `u8-c5-*`, `u16-c3-*`, `ge-weight-done` (boot 136) | sub-pixel rounding of weighted positions, weights with lighting or normals, morph targets, the wait timings | MEASURED (`ge-weight`) |

  `hle-std-handles` (#341): `sceKernelStdin`, `sceKernelStdout` and `sceKernelStderr` return three distinct
  kernel UIDs, not 1. A one-byte `sceIoWrite` returns 1 on Stdout and on Stderr. `sceIoClose` of the Stdout UID
  returns `0x800200d1` and closes nothing: a write afterwards returns 1 and `sceKernelStdout` returns the same UID.

  `ge-weight` (#343): sixteen transform-mode draws whose slot 0 carries each one-pixel quad through bone 0 at
  weight 1.0 while the target slot moves it by 16 w pixels, so the row a sample lands on reads the weight the GE
  used. Every sample of every cell lands on the modelled row:
  - *Scale:* u8 weights are w / 128 and u16 weights w / 32768, both unsigned and both usable above 1.0
    (u8 to `0xf8`, u16 to `0xf800`); float weights are used as they are, negative included.
  - *Count and slots:* VTYPE bits 14-16 give 1 to 8 weights, and slot k selects bone k; no decoy bone (every
    unused slot's) moved a quad.
  - *Layout:* weights, then the colour aligned to 4 bytes, then the position, with the vertex size a multiple of
    4, for three and five u8 weights and three u16 weights.

  `test_ge_weight_cells_match_psp` in `tests/native/hle_thread_selftest.c` runs the sixteen display lists
  through production dispatch and the software GE: every cell's 17 window rows match the PSP's, checked by
  the corpus window digest and by the one pixel each sample must light (column s, its modelled row, its
  vertex colour). The input-sensitivity pass recodes each u8 weight byte `b` to `round(128*b/255)` so the
  stock `w/128` decoder approximates the `w/255` scale. Exactly the four u8 windows must change
  (`u8-w1`, `u8-hi`, `u8-c3`, `u8-c5`), and the other twelve must still match their PSP digests.
  The separate scratch decoder build uses `1.0f / 255.0f` in `read_weights` on the original input.
  In that build, exactly the four u8 cells fail and the other twelve still match.

- **PSP-3000 single-case run of the `insn-trace` probe on commit `84568280` (2026-10-29)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000, case 119 in `tests/fixtures/psp_oracle/probe_insn_trace.c` with
  `insn_trace_tramp.S` and `insn_trace_fixtures.h`. One launch on its own boot after the `transport-write`
  preflight (PSP-TRANSPORT-001 is not re-cited). The case envelope is acceptance-eligible with 0 blockers:
  evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a clean committed tree, a strict golden
  sequence of 136 records and the done record, all PASS. An earlier launch of `3edde7f2` traced the same
  steps but its step records were cut to 34 of 35 words by the record writer, so it is not cited. The raw
  log and traces stay in the private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29, `84568280`) |
  | --- | --- | --- | --- |
  | `PSP-TRACE-001` | `alu-branch-ls-*`, `delay-slots-*` | `insn-trace-done`; any instruction form, register or memory outside the two fixtures | MEASURED (`insn-trace`) |

  What the run establishes (issue #312). The probe executed each fixture one instruction at a time on the
  Allegrex: conditional branches were decided by the CPU, the link value (pc + 8) and the j/jal/jr targets
  follow the architecture's definition in the probe, and every delay slot ran as its own step except the
  annulled delay slot of a not-taken `beql`. `tools/psp_oracle/insn_trace.py` turned the log into v2
  `PSP_HARDWARE` traces: `alu-branch-ls` 105 records (SHA-256 of the step records
  `6d0acdf1a49be864ffe909991c302d534d8f75b7fa588da3a50d6ff2fd85654c`) and `delay-slots` 27 records
  (`4b70f42c94fc8460efd0f81295fdbe9b9c680ae67d59a47a7ff587a2fecbfbec`). Nakagawa's `LOCAL_COSIM` traces of
  the same words at the same commit agree with both under `strict_hardware_diff` (`STRICT_V2_AGREEMENT`, also
  through `verify_gates.run_hardware_trace_gate`), and `tools/test_insn_trace.py` pins the two digests. A
  codegen mutation that emits the fixture's `xor` as `or` is reported at step 13, pc `0x08900034`, the first
  `xor`, with its differing `r16` write.

- **PSP-3000 single-case run of the `insn-trace` probe on commit `1fbab0c6` (2026-11-02)**: system software
  6.61, ARK-5.1.0 (owner); `pspver` 6.6.1, PSPLink 3.2.1, boot 98, one launch after the `transport-write`
  preflight. The build adds the `fpu-state` and `vfpu-state` fixtures. The case envelope is
  acceptance-eligible with 0 blockers: source commit binding `MATCH` on a clean committed tree, and a strict
  golden sequence of 149 records plus the done record, all PASS.

  | Evidence id | Cells cited | Not cited | Outcome (2026-11-02, `1fbab0c6`) |
  | --- | --- | --- | --- |
  | `PSP-TRACE-001` | `fpu-state-*`, `vfpu-state-*` | `insn-trace-done`; FPU or VFPU registers and instruction forms outside the two fixtures | MEASURED (`insn-trace`) |

  All four v2 `PSP_HARDWARE` traces agree with Nakagawa's `LOCAL_COSIM` traces under `strict_hardware_diff`.
  `fpu-state` has 4 records (`d6ab944213f8e5fd57bb018f2fc228a5e18677e8b383e369ce191ab3f3f2e2e7`) and
  `vfpu-state` 5 (`a42868073c7695c17dbb3b7775e0f036b45e218173d8025511d71ca37bb392aa`).
  `alu-branch-ls` and `delay-slots` reproduce the 2026-10-29 digests above, and `tools/test_insn_trace.py`
  pins all four. Values and the boot's other runs are in
  [#1375 and #312 runs 2026-11-02](#1375-and-312-runs-2026-11-02).

- **PSP-3000 single-case runs for #325 on commits `77a1a5e3` and `2c199df8` (2026-10-29)**: firmware 6.6.1,
  PSPLink 3.2.1, operator-declared model PSP-3000, standalone PSPLink. Two launches, each on its own boot after
  a PSPLink soft reset and the `transport-write` preflight (PSP-TRANSPORT-001 is not re-cited): boot 66 ran
  `hle-intr-cells` (case 107) built from `77a1a5e3`, and boot 67 ran `intr-cause` (case 120, added by
  `2c199df8`), both from `tests/fixtures/psp_oracle/probe_hle_issues.c`. Both case envelopes are
  acceptance-eligible with 0 blockers: evidence class `PSP_HARDWARE`, source commit binding `MATCH` on a
  clean committed tree, strict golden sequences of 43 and 58 records plus the done record, all PASS. The
  `hle-intr-cells` run promotes the 2026-10-24 observations above to MEASURED. The raw logs stay in the
  private campaign directory.

  | Evidence id | Cells cited | Not cited | Outcome (2026-10-29) |
  | --- | --- | --- | --- |
  | `PSP-HLE-INTR-001` | `vtimer-ret-20ms-call*`, `vtimer-ret-20ms`, `vtimer-ret-20ms-after-zero`, `vtimer-ret-1us-call*`, `vtimer-ret-1us`, `vtimer-ret-1us-after-zero`, `vtimer-ret-mixed-call*`, `vtimer-ret-mixed`, `vtimer-ret-mixed-after-zero`, `alarm-ret-20ms-call*`, `alarm-ret-20ms`, `alarm-ret-20ms-after-zero`, `alarm-ret-1us-call*`, `alarm-ret-1us`, `alarm-ret-1us-after-zero`, `vbl-register`, `vbl-free`, `vbl-masked-20ms`, `vbl-masked-50ms`, `vbl-masked-20ms-again`, `vbl-hold-25ms`, `vbl-release` | `hle-intr-cells-done`; absolute system-time words | MEASURED (`hle-intr-cells`, `77a1a5e3`, boot 66) |
  | `PSP-INTR-CAUSE-001` | `cause-enabled-*`, `cause-masked-p0-*`, `cause-resumed-p0`, `cause-window-p0`, `cause-masked-p1-*`, `cause-resumed-p1`, `cause-window-p1` | `intr-cause-done`; absolute Count and system-time words | MEASURED (`intr-cause`, `2c199df8`, boot 67) |

  - *Handler returns (`PSP-HLE-INTR-001`).* The values repeat the 2026-10-24 observation. VTimer, return
    20000: scheduled times 10000, 30000, ... 110000 us, actual times 13 to 19 us later. Return 1: scheduled
    10000, 10100, 10200, 10300, 10400, actual 10015, 10240, 10454, 10668, 10882. Mixed returns 5000, 30000,
    1000: scheduled 10000, 15000, 45000, 46000. Alarm, return 20000: calls at 10046, 30049, 50053, 70046,
    90047 and 110048 us after the set call, on the scheduled grid. Alarm, return 1: calls at 10048, 10264,
    10480, 10694 and 10908 us. Every series stopped at a return of 0, with no further call in 150 ms.
  - *VBLANK (`PSP-HLE-INTR-001`).* The sub-interrupt took slot 0. Free-running entries were 16 673 to 16 692 us
    apart. In the 20, 50 and 20 ms `sceKernelCpuSuspendIntr` windows no entry ran, exactly one entry ran 30,
    99 and 30 us after the resume, and the next entry came on the original grid. In the hold cell the entry at
    16 167 us returned at 41 168 us, one entry followed at 41 322 us, and the next came at 49 538 us.
  - *COP0 state (`PSP-INTR-CAUSE-001`).* Each snapshot is one `kuKernelCall` of a function that reads Cause,
    Status and Count and the Allegrex interrupt-enable word (`mfic $0`) in kernel mode. With interrupts
    enabled, Cause read 0x90000020 (BD set, CE 1, ExcCode 8: the read runs in the syscall handler of an
    import stub whose `syscall` sits in a delay slot) and once 0x10000000 (ExcCode 0: an interrupt was taken
    during that call). Status read 0x00088601 (IE set, EXL clear, IM1, IM2 and IM7 set) and the
    interrupt-enable word 1. Inside both suspended windows Status read 0x00088600 and the interrupt-enable
    word 0. Cause read 0x90000020 at 0.2 ms and 0x90000420 (IP2 set) from 1.2 ms to the end of the 24 ms
    window. 200 us after the resume, Cause read 0x90000020 again, with Status 0x00088601 and the word 1. No
    other IP bit was set in any of the 58 reads. The probe reads no interrupt-controller register, so which
    source raised IP2 in the first millisecond is not identified. The VBLANK that fell in the window does
    not show separately, because IP2 was already set. `sceDisplayGetVcount` stayed at its pre-suspend value
    through each window, read one more 200 us after the resume, and three more 30 ms later. Count advanced
    220.9 counts per system-clock microsecond across each window (5 300 284 and 5 301 136 counts in
    23 995 and 24 004 us).

  Runtime comparison. Alarms (`src/rt/sched.c`) rescheduled from the delivery time, so each late call
  pushed the grid back. They now reschedule from the call's scheduled time, and a call that falls behind
  owes the scheduled points it missed (`test_alarm_rearm_counts_from_the_scheduled_time` in
  `tests/native/sched_selftest.c`). Alarm call times cannot show whether a return below 100 us is raised to
  100 us, because consecutive calls land about 215 us apart, so the runtime uses the return as returned.
  VTimer handlers (`src/rt/hle.c`) already rescheduled from the scheduled time; a return below 100 us now
  reschedules 100 us on (`test_vtimer_handler_return_below_100us_reschedules_100us_on` in
  `tests/native/hle_thread_selftest.c`). The VBLANK cells match the scheduler's model (one coalesced episode per
  masked window, VCOUNT frozen while masked). For the LLE CPU, `SR_INTC_PSP_CPU_IP_BIT` in
  `src/rt/cpu_lle.h` records IP2 as the controller's line, and
  `test_hw_psp_intr_cause_ip2_while_suspended` in `tests/native/cpu_lle_selftest.c` reproduces the measured
  Cause words with Status.IE clear. Interrupt delivery at safe points (`sr_cpu_poll`, #325) follows the generic
  MIPS32 rule behind the opt-in LLE CPU and a controller only the selftests configure; `test_intc_poll_delivery`
  checks that the measured suspended Status word 0x00088600 holds a pending source back and the resumed word
  0x00088601 takes it. The other delivery rules (IM map, software interrupts, delay-slot and mtc0 timing) are
  not measured.

- **Captured only, not acceptance-eligible (2026-10-15, `22b027f6`)**: these establish nothing about PSP behaviour.
  - `PSP-HLE-AUDIO-SRC-001`, case `hle-audio-src`: the stream was complete, with 16 records PASS and 2 SKIP (`src-final-cleanup` and `out2-final-cleanup`). Both SKIP records were the probe's own gate for "nothing left to release", a pass-rule flaw that `7fc1641e` fixed, and a SKIP record makes the envelope ineligible. The 16 other records carry the same words as the eligible re-run above.

- **PSP-3000 requalification of the 32-case campaign queue on public commit `f2d6c91a` (2026-10-15)**: firmware 6.6.1, PSPLink 3.2.1, operator-declared model PSP-3000. Each case was one runner invocation with the `transport-write` preflight, which was acceptance-eligible on all 32 launches. All 32 cases launched and exited, the teardown check passed on all 32, every envelope binds the source commit (`MATCH`, clean committed tree), and 26 case envelopes are acceptance-eligible. Device identity is `PARTIAL` (an operator-declared model label) and the PRX digest is the host-side `PLACEHOLDER` binding described under "Device build identity" in the [fixture runbook](../tests/fixtures/psp_oracle/README.md). This entry is a newer acceptance citation for the campaign cases below. It cites no new cell, and each row keeps the cells it already names. A record is "identical" when its status and every word match the 2026-10-10 run (`f6ccfb33`); in the cases whose probe did not change, the other records are time-stamped or carry UIDs, and their statuses agree. Raw envelopes and host0 logs stay in the private campaign directory.

  | Campaign case | Evidence id | Outcome (2026-10-15, acceptance-eligible) |
  | --- | --- | --- |
  | `audio-query` | `PSP-AUDIO-001` | 14 records PASS; 11 identical to 2026-10-10; the three blocking-output records differ only in the elapsed-microsecond word |
  | `cache-alias` | `PSP-CACHE-001` | 5 records PASS, all identical |
  | `display-mask-duty` | `PSP-DISPLAY-001` | 2 records PASS; clock and VBLANK-counter words differ |
  | `display-vblank-window` | `PSP-DISPLAY-004` | 1 record PASS; clock and VBLANK-counter words differ |
  | `display-wait-late` | `PSP-DISPLAY-002` | 13 records PASS; clock and VBLANK-counter words differ |
  | `display-wait-priority` | `PSP-DISPLAY-003` | 3 records PASS; clock and VBLANK-counter words differ |
  | `dma-cells` | `PSP-DMAC-001` | 93 records PASS, all identical |
  | `fpu-cc` | `PSP-FPU-CC-001` | first campaign-queue run of this case; not compared |
  | `fpu-vector` | `PSP-FPU-001` | 16 records PASS, all identical |
  | `ge-break-continue` | `PSP-GE-CONTROL-001` | 14 records PASS (the revised probe; the 2026-10-10 run was of an earlier revision) |
  | `ge-nan` | `PSP-GE-001` | 21 records PASS, all identical |
  | `io-matrix` | `PSP-IO-001` | 7 records PASS, all identical |
  | `kernel-alarm` | `PSP-ALARM-001` | 9 records PASS; 4 identical, the others differ in UID and clock words |
  | `kernel-misc` | `PSP-KERNEL-MISC-001` | 8 records PASS; 7 identical, `vtimer-basic` differs in clock words |
  | `llsc-link` | `PSP-LLSC-001` | first campaign-queue run of this case; not compared |
  | `mutex-interrupt-context` | `PSP-MUTEX-001` | 21 records PASS (the corrected pass rule; the 2026-10-10 run failed the probe's own assertions) |
  | `mutex-priority-inheritance` | `PSP-MUTEX-001` | 1 record PASS, identical |
  | `mutex-refer-unlocked` | `PSP-MUTEX-001` | 1 record PASS; two UID words differ |
  | `mutex-timeout-quanta` | `PSP-MUTEX-001` | 1 record PASS; timing words differ |
  | `refer-status-size` | `PSP-KERNEL-STATUS-001` | 13 records PASS, all identical |
  | `registry-readonly` | `PSP-REGISTRY-001` | 414 records PASS, all identical |
  | `smoke` | `PSP-SMOKE-001` | 1 record PASS, identical |
  | `thread-exit-delete` | `PSP-THREAD-EXIT-001` | 12 records PASS, all identical |
  | `thread-scheduler` | `PSP-THREAD-003` | 7 records PASS, all identical |
  | `vfpu-compare` | `PSP-VFPU-CMP-001` | first campaign-queue run of this case; not compared |
  | `wait-outcomes` | `PSP-WAIT-001` | 5 records PASS, all identical |

  Six cases ran to completion but were not acceptance-eligible, so they stay `CAPTURED` only and establish nothing:
  - `teardown-test` (`PSP-TEARDOWN-001`): `exitdelete-main` is a SKIP record, as on 2026-10-10.
  - `dma-invalid-tail-s0`, `dma-invalid-tail-memcpy-src`, `dma-invalid-tail-memcpy-dst`, `dma-invalid-tail-try-src` and `dma-invalid-tail-try-dst` (`PSP-DMAC-001`): every record is a SKIP, identical to the 2026-10-10 run.

  Runtime boundary (`PSP-CACHE-001`), issue #311: each `cache-alias` record's pass rule checks
  only the word read after the maintenance call: the uncached alias after
  `sceKernelDcacheWritebackRange` (`cache-writeback-contrast`) or `sceKernelDcacheWritebackAll`
  (`cache-wball`), and the cached alias after `sceKernelDcacheInvalidateRange` (`cache-alias-init`,
  `cache-inval-contrast`). The runtime keeps guest RAM as one coherent byte array, and its Dcache
  handlers in `src/rt/hle.c` keep no cache state (beyond a renderer notice they return 0), so every
  alias read returns the newest word. It meets those post-maintenance results, but it does not reproduce the contrast words read
  before the maintenance call: the uncached read before the writeback and the stale cached read
  before the invalidate. Those words stay in the private envelope, are not cited here, and no
  runtime selftest asserts them. A title that depends on reading stale data through the cached
  alias is outside this model.

  What the `ge-nan` cells establish (`PSP-GE-001`, issue #69), for these exact words only. All 21 records were identical in both runs. Each input word was loaded into `S000`, with `S001` set to `0.0` for `vadd.s` and `1.0` for `vmul.s`:

  | Input word | `vadd.s S002, S000, S001` (+0) | `vmul.s S002, S000, S001` (x1) |
  | --- | --- | --- |
  | `0x7FC00000` (qNaN) | `0x7F800001` | `0x7F800001` |
  | `0x7F800000` (+Inf) | `0x7F800000` | `0x7F800000` |
  | `0xFF800000` (-Inf) | `0xFF800000` | `0xFF800000` |
  | `0x80000000` (-0) | `0x00000000` | `0x80000000` |
  | `0x00000001` (minimum positive denormal) | `0x00000000` | `0x00000000` |

  A quiet NaN comes back as `0x7F800001`, and the denormal is flushed to zero. Negative zero plus zero is positive zero, and negative zero times one keeps its sign. Which of the two operands a NaN or a denormal flush applies to is not separable from these cells, and no other VFPU arithmetic form (`vsub`, `vdiv`, the pair, triple and quad widths) was measured.

  The draw cells put the same input word in one vertex of a triangle (the x of a 2D screen-coordinate vertex, the x of a 3D clip-position vertex, and a lit-normal vertex) and record a framebuffer hash, a changed-pixel count and the draw state after `sceGuFinish` and a bounded drain:

  | Input word | `screen2d` hash | `clip3d` hash | `litnormal` hash |
  | --- | --- | --- | --- |
  | `0x7FC00000` (qNaN) | `0x2B6647A7` | `0x9DBEB5C5` | `0x9DBEB5C5` |
  | `0x7F800000` (+Inf) | `0x2B6647A7` | `0x9DBEB5C5` | `0x9DBEB5C5` |
  | `0xFF800000` (-Inf) | `0xA1F002BD` | `0x9DBEB5C5` | `0x9DBEB5C5` |
  | `0x80000000` (-0) | `0xA929B835` | `0x9DBEB5C5` | `0x9DBEB5C5` |
  | `0x00000001` (denormal) | `0xA929B835` | `0x9DBEB5C5` | `0x9DBEB5C5` |

  In all fifteen draw records the changed-pixel count is `0x0001FBFE` (130,046 of the 480 x 272 = 130,560 scanned pixels) and the draw-state word is 0. These are probe observations. A hash is a function of the whole scanned frame: it shows that two draws left the same frame or different frames, and nothing about which pixels differ or why, and with almost every scanned pixel differing from the probe's background word the cells do not isolate the triangle either. No rasterization rule for a non-finite vertex follows from them, and that verdict stays NOT_MEASURED. The runtime's `vadd.s` and `vmul.s` (the generated code and `sr_vfpu_interp` alike) return the host IEEE result: the qNaN input stays `0x7FC00000` and the denormal stays `0x00000001`, where the console wrote `0x7F800001` and `0x00000000`. The other six words match. This entry does not change that.

### PSP-VRAM-MIRROR-001 measured run 2026-10-16

Three source-owned `vram-mirror` probe revisions ran on a PSP-3000 / 6.61 on
2026-10-16: `24c1472e`, `fd3efc64`, and `df41dba2`. VRAM restoration was verified
for each; the final `df41dba2` run was acceptance-eligible. The raw host0 logs
remain private; this entry publishes only derived rules and probe-defined inputs.

The full position-encoded fill had zero mismatches across 4,134 sampled words
per alias. Cached and uncached aliases agreed:

| Cached alias | Uncached alias | Physical VRAM offset for sampled word-aligned alias offset `o` |
| --- | --- | --- |
| `0x04000000` | `0x44000000` | `o` |
| `0x04200000` | `0x44200000` | `o ^ 0x2040` |
| `0x04400000` | `0x44400000` | `o` |
| `0x04600000` | `0x44600000` | bits 5..9 of `o` rotated left one (bit 9 to bit 5), then `^ 0x2040` |

The position samples use 32-bit words, so they establish the transform constant
and columns for offset bits 2..20. Address bits 0 and 1 are not independently
decoded by these samples.

Mirror writes landed at the same transformed offset; for example, a write to
`0x04200100` was found at physical offset `0x002140`.

The GE depth buffer was 16-bit with stride 512 and `zbp=0x0CC000`. After a
`0x5A5A` clear, the GE drew through-mode sprites with raw Z values: A at x
0..31/y 0..15 with Z `0x1111`, B at x 64..95/y 8..11 with Z `0x2222`, and C
at x 200..207/y 100 with Z `0x3333`. The reported depth address rule is
`(y * 1024 + 2x) ^ 0x2040`; the `0x04200000` view presents depth linearly and
colour remains linear. The clear leaves physical x 448..479 unwritten and
writes x 480..511 in each row. It remains unresolved whether the XOR applies
to the absolute VRAM offset or to the offset within the depth buffer, because
`zbp=0x0CC000` has bits 6 and 13 clear.

The host analyzer derives each cached/uncached alias's affine constant and
measured columns from the position samples, decodes the mirror-write scans, and
reports depth XOR candidates from the raw-Z rows. The flat sprite footprints
leave byte-phase candidates that the current samples do not distinguish; the
reported common mask is `0x2040`. The analyzer preserves that ambiguity rather
than selecting an unobserved value. No raw PSP words are stored in this document.

Probe APIs cited: `sceDisplayGetFrameBuf`, `sceGeEdramGetAddr`, `sceGeDrawSync`, `sceGuDepthBuffer`, `sceGuDrawArray`, `sceGuClearDepth`, `sceGuClear`, `sceGuEnable`, `sceGuDepthFunc`, `sceGuDepthMask`, `sceKernelDcacheWritebackInvalidateRange`, `sceKernelDcacheInvalidateRange`.

Exact strict result IDs (726 ordered records including the terminal record):

```text
vram-mirror-info
vram-cpu-pattern-000
vram-cpu-pattern-001
vram-cpu-pattern-002
vram-cpu-pattern-003
vram-cpu-pattern-004
vram-cpu-pattern-005
vram-cpu-pattern-006
vram-cpu-pattern-007
vram-cpu-pattern-008
vram-cpu-pattern-009
vram-cpu-pattern-010
vram-cpu-pattern-011
vram-cpu-pattern-012
vram-cpu-pattern-013
vram-cpu-pattern-014
vram-cpu-pattern-015
vram-cpu-pattern-016
vram-cpu-pattern-017
vram-cpu-pattern-018
vram-cpu-pattern-019
vram-cpu-pattern-020
vram-cpu-pattern-021
vram-cpu-pattern-022
vram-cpu-pattern-023
vram-cpu-pattern-024
vram-cpu-pattern-025
vram-cpu-pattern-026
vram-cpu-pattern-027
vram-cpu-pattern-028
vram-cpu-pattern-029
vram-cpu-pattern-030
vram-cpu-pattern-031
vram-cpu-pattern-032
vram-cpu-pattern-033
vram-cpu-pattern-034
vram-cpu-pattern-035
vram-cpu-pattern-036
vram-cpu-pattern-037
vram-cpu-pattern-038
vram-cpu-pattern-039
vram-cpu-pattern-040
vram-cpu-pattern-041
vram-cpu-pattern-042
vram-cpu-pattern-043
vram-cpu-pattern-044
vram-cpu-pattern-045
vram-cpu-pattern-046
vram-cpu-pattern-047
vram-cpu-pattern-048
vram-cpu-pattern-049
vram-cpu-pattern-050
vram-cpu-pattern-051
vram-cpu-pattern-052
vram-cpu-pattern-053
vram-cpu-pattern-054
vram-cpu-pattern-055
vram-cpu-pattern-056
vram-cpu-pattern-057
vram-cpu-pattern-058
vram-cpu-pattern-059
vram-cpu-pattern-060
vram-cpu-pattern-061
vram-cpu-pattern-062
vram-cpu-pattern-063
vram-cpu-pattern-064
vram-cpu-pattern-065
vram-cpu-pattern-066
vram-cpu-pattern-067
vram-cpu-pattern-068
vram-cpu-pattern-069
vram-cpu-pattern-070
vram-cpu-pattern-071
vram-cpu-pattern-072
vram-cpu-pattern-073
vram-cpu-pattern-074
vram-cpu-pattern-075
vram-cpu-pattern-076
vram-cpu-pattern-077
vram-cpu-pattern-078
vram-cpu-pattern-079
vram-cpu-pattern-080
vram-cpu-pattern-081
vram-cpu-pattern-082
vram-cpu-pattern-083
vram-cpu-pattern-084
vram-cpu-pattern-085
vram-cpu-pattern-086
vram-cpu-pattern-087
vram-cpu-pattern-088
vram-cpu-pattern-089
vram-cpu-pattern-090
vram-cpu-pattern-091
vram-cpu-pattern-092
vram-cpu-pattern-093
vram-cpu-pattern-094
vram-cpu-pattern-095
vram-cpu-pattern-096
vram-cpu-pattern-097
vram-cpu-pattern-098
vram-cpu-pattern-099
vram-cpu-pattern-100
vram-cpu-pattern-101
vram-cpu-pattern-102
vram-cpu-pattern-103
vram-cpu-pattern-104
vram-cpu-pattern-105
vram-cpu-pattern-106
vram-cpu-pattern-107
vram-cpu-pattern-108
vram-cpu-pattern-109
vram-cpu-pattern-110
vram-cpu-pattern-111
vram-cpu-pattern-112
vram-cpu-pattern-113
vram-cpu-pattern-114
vram-cpu-pattern-115
vram-cpu-pattern-116
vram-cpu-pattern-117
vram-cpu-pattern-118
vram-cpu-pattern-119
vram-cpu-pattern-120
vram-cpu-pattern-121
vram-cpu-pattern-122
vram-cpu-pattern-123
vram-cpu-pattern-124
vram-cpu-pattern-125
vram-cpu-pattern-126
vram-cpu-pattern-127
vram-cpu-pattern-128
vram-cpu-pattern-129
vram-cpu-pattern-130
vram-cpu-pattern-131
vram-cpu-pattern-132
vram-cpu-pattern-133
vram-cpu-pattern-134
vram-cpu-pattern-135
vram-cpu-pattern-136
vram-cpu-pattern-137
vram-cpu-pattern-138
vram-cpu-pattern-139
vram-cpu-pattern-140
vram-cpu-pattern-141
vram-cpu-pattern-142
vram-cpu-pattern-143
vram-cpu-pattern-144
vram-cpu-pattern-145
vram-cpu-pattern-146
vram-cpu-pattern-147
vram-cpu-pattern-148
vram-cpu-pattern-149
vram-cpu-pattern-150
vram-cpu-pattern-151
vram-cpu-pattern-152
vram-cpu-pattern-153
vram-cpu-pattern-154
vram-cpu-pattern-155
vram-cpu-pattern-156
vram-cpu-pattern-157
vram-cpu-pattern-158
vram-cpu-pattern-159
vram-cpu-pattern-160
vram-cpu-pattern-161
vram-cpu-pattern-162
vram-cpu-pattern-163
vram-cpu-pattern-164
vram-cpu-pattern-165
vram-cpu-pattern-166
vram-cpu-pattern-167
vram-cpu-pattern-168
vram-cpu-pattern-169
vram-cpu-pattern-170
vram-cpu-pattern-171
vram-cpu-pattern-172
vram-cpu-pattern-173
vram-cpu-pattern-174
vram-cpu-pattern-175
vram-cpu-pattern-176
vram-cpu-pattern-177
vram-cpu-pattern-178
vram-cpu-pattern-179
vram-cpu-pattern-180
vram-cpu-pattern-181
vram-cpu-pattern-182
vram-cpu-pattern-183
vram-cpu-pattern-184
vram-cpu-pattern-185
vram-cpu-pattern-186
vram-cpu-pattern-187
vram-cpu-pattern-188
vram-cpu-pattern-189
vram-cpu-pattern-190
vram-cpu-pattern-191
vram-cpu-pattern-192
vram-cpu-pattern-193
vram-cpu-pattern-194
vram-cpu-pattern-195
vram-cpu-pattern-196
vram-cpu-pattern-197
vram-cpu-pattern-198
vram-cpu-pattern-199
vram-cpu-pattern-200
vram-cpu-pattern-201
vram-cpu-pattern-202
vram-cpu-pattern-203
vram-cpu-pattern-204
vram-cpu-pattern-205
vram-cpu-pattern-206
vram-cpu-pattern-207
vram-cpu-pattern-208
vram-cpu-pattern-209
vram-cpu-pattern-210
vram-cpu-pattern-211
vram-cpu-pattern-212
vram-cpu-pattern-213
vram-cpu-pattern-214
vram-cpu-pattern-215
vram-cpu-pattern-216
vram-cpu-pattern-217
vram-cpu-pattern-218
vram-cpu-pattern-219
vram-cpu-pattern-220
vram-cpu-pattern-221
vram-cpu-pattern-222
vram-cpu-pattern-223
vram-cpu-pattern-224
vram-cpu-pattern-225
vram-cpu-pattern-226
vram-cpu-pattern-227
vram-cpu-pattern-228
vram-cpu-pattern-229
vram-cpu-pattern-230
vram-cpu-pattern-231
vram-cpu-pattern-232
vram-cpu-pattern-233
vram-cpu-pattern-234
vram-cpu-pattern-235
vram-cpu-pattern-236
vram-cpu-pattern-237
vram-cpu-pattern-238
vram-cpu-pattern-239
vram-cpu-pattern-240
vram-cpu-pattern-241
vram-cpu-pattern-242
vram-cpu-pattern-243
vram-cpu-pattern-244
vram-cpu-pattern-245
vram-cpu-pattern-246
vram-cpu-pattern-247
vram-cpu-pattern-248
vram-cpu-pattern-249
vram-cpu-pattern-250
vram-cpu-pattern-251
vram-cpu-pattern-252
vram-cpu-pattern-253
vram-cpu-pattern-254
vram-cpu-pattern-255
vram-cpu-pattern-256
vram-cpu-pattern-257
vram-cpu-pattern-258
vram-cpu-pattern-259
vram-cpu-pattern-260
vram-cpu-pattern-261
vram-cpu-pattern-262
vram-cpu-pattern-263
vram-cpu-pattern-264
vram-cpu-pattern-265
vram-cpu-pattern-266
vram-cpu-pattern-267
vram-cpu-pattern-268
vram-cpu-pattern-269
vram-cpu-pattern-270
vram-cpu-pattern-271
vram-cpu-pattern-272
vram-cpu-pattern-273
vram-cpu-pattern-274
vram-cpu-pattern-275
vram-cpu-pattern-276
vram-cpu-pattern-277
vram-cpu-pattern-278
vram-cpu-pattern-279
vram-cpu-pattern-280
vram-cpu-pattern-281
vram-cpu-pattern-282
vram-cpu-pattern-283
vram-cpu-pattern-284
vram-cpu-pattern-285
vram-cpu-pattern-286
vram-cpu-pattern-287
vram-cpu-pattern-288
vram-cpu-pattern-289
vram-cpu-pattern-290
vram-cpu-pattern-291
vram-cpu-pattern-292
vram-cpu-pattern-293
vram-cpu-pattern-294
vram-cpu-pattern-295
vram-cpu-pattern-296
vram-cpu-pattern-297
vram-cpu-pattern-298
vram-cpu-pattern-299
vram-cpu-pattern-300
vram-cpu-pattern-301
vram-cpu-pattern-302
vram-cpu-pattern-303
vram-cpu-pattern-304
vram-cpu-pattern-305
vram-cpu-pattern-306
vram-cpu-pattern-307
vram-cpu-pattern-308
vram-cpu-pattern-309
vram-cpu-pattern-310
vram-cpu-pattern-311
vram-cpu-pattern-312
vram-cpu-pattern-313
vram-cpu-pattern-314
vram-cpu-pattern-315
vram-cpu-pattern-316
vram-cpu-pattern-317
vram-cpu-pattern-318
vram-cpu-pattern-319
vram-cpu-pattern-320
vram-cpu-pattern-321
vram-cpu-pattern-322
vram-cpu-pattern-323
vram-cpu-pattern-324
vram-cpu-pattern-325
vram-cpu-pattern-326
vram-cpu-pattern-327
vram-cpu-pattern-328
vram-cpu-pattern-329
vram-cpu-pattern-330
vram-cpu-pattern-331
vram-cpu-pattern-332
vram-cpu-pattern-333
vram-cpu-pattern-334
vram-cpu-pattern-335
vram-cpu-pattern-336
vram-cpu-pattern-337
vram-cpu-pattern-338
vram-cpu-pattern-339
vram-cpu-pattern-340
vram-cpu-pattern-341
vram-cpu-pattern-342
vram-cpu-pattern-343
vram-cpu-pattern-344
vram-cpu-pattern-345
vram-cpu-pattern-346
vram-cpu-pattern-347
vram-cpu-pattern-348
vram-cpu-pattern-349
vram-cpu-pattern-350
vram-cpu-pattern-351
vram-cpu-pattern-352
vram-cpu-pattern-353
vram-cpu-pattern-354
vram-cpu-pattern-355
vram-cpu-pattern-356
vram-cpu-pattern-357
vram-cpu-pattern-358
vram-cpu-pattern-359
vram-cpu-pattern-360
vram-cpu-pattern-361
vram-cpu-pattern-362
vram-cpu-pattern-363
vram-cpu-pattern-364
vram-cpu-pattern-365
vram-cpu-pattern-366
vram-cpu-pattern-367
vram-cpu-pattern-368
vram-cpu-pattern-369
vram-cpu-pattern-370
vram-cpu-pattern-371
vram-cpu-pattern-372
vram-cpu-pattern-373
vram-cpu-pattern-374
vram-cpu-pattern-375
vram-cpu-pattern-376
vram-cpu-pattern-377
vram-cpu-pattern-378
vram-cpu-pattern-379
vram-cpu-pattern-380
vram-cpu-pattern-381
vram-cpu-pattern-382
vram-cpu-pattern-383
vram-cpu-pattern-384
vram-cpu-pattern-385
vram-cpu-pattern-386
vram-cpu-pattern-387
vram-cpu-pattern-388
vram-cpu-pattern-389
vram-cpu-pattern-390
vram-cpu-pattern-391
vram-cpu-pattern-392
vram-cpu-pattern-393
vram-cpu-pattern-394
vram-cpu-pattern-395
vram-cpu-pattern-396
vram-cpu-pattern-397
vram-cpu-pattern-398
vram-cpu-pattern-399
vram-cpu-pattern-400
vram-cpu-pattern-401
vram-cpu-pattern-402
vram-cpu-pattern-403
vram-cpu-pattern-404
vram-cpu-pattern-405
vram-cpu-pattern-406
vram-cpu-pattern-407
vram-cpu-pattern-408
vram-cpu-pattern-409
vram-cpu-pattern-410
vram-cpu-pattern-411
vram-cpu-pattern-412
vram-cpu-pattern-413
vram-cpu-pattern-414
vram-cpu-pattern-415
vram-cpu-pattern-416
vram-cpu-pattern-417
vram-cpu-pattern-418
vram-cpu-pattern-419
vram-cpu-pattern-420
vram-cpu-pattern-421
vram-cpu-pattern-422
vram-cpu-pattern-423
vram-cpu-pattern-424
vram-cpu-pattern-425
vram-cpu-pattern-426
vram-cpu-pattern-427
vram-cpu-pattern-428
vram-cpu-pattern-429
vram-cpu-pattern-430
vram-cpu-pattern-431
vram-cpu-pattern-432
vram-cpu-pattern-433
vram-cpu-pattern-434
vram-cpu-pattern-435
vram-cpu-pattern-436
vram-cpu-pattern-437
vram-cpu-pattern-438
vram-cpu-pattern-439
vram-cpu-pattern-440
vram-cpu-pattern-441
vram-cpu-pattern-442
vram-cpu-pattern-443
vram-cpu-pattern-444
vram-cpu-pattern-445
vram-cpu-pattern-446
vram-cpu-pattern-447
vram-cpu-pattern-448
vram-cpu-pattern-449
vram-cpu-pattern-450
vram-cpu-pattern-451
vram-cpu-pattern-452
vram-cpu-pattern-453
vram-cpu-pattern-454
vram-cpu-pattern-455
vram-cpu-pattern-456
vram-cpu-pattern-457
vram-cpu-pattern-458
vram-cpu-pattern-459
vram-cpu-pattern-460
vram-cpu-pattern-461
vram-cpu-pattern-462
vram-cpu-pattern-463
vram-cpu-pattern-464
vram-cpu-pattern-465
vram-cpu-pattern-466
vram-cpu-pattern-467
vram-cpu-pattern-468
vram-cpu-pattern-469
vram-cpu-pattern-470
vram-cpu-pattern-471
vram-cpu-pattern-472
vram-cpu-pattern-473
vram-cpu-pattern-474
vram-cpu-pattern-475
vram-cpu-pattern-476
vram-cpu-pattern-477
vram-cpu-pattern-478
vram-cpu-pattern-479
vram-cpu-pattern-480
vram-cpu-pattern-481
vram-cpu-pattern-482
vram-cpu-pattern-483
vram-cpu-pattern-484
vram-cpu-pattern-485
vram-cpu-pattern-486
vram-cpu-pattern-487
vram-cpu-pattern-488
vram-cpu-pattern-489
vram-cpu-pattern-490
vram-cpu-pattern-491
vram-cpu-pattern-492
vram-cpu-pattern-493
vram-cpu-pattern-494
vram-cpu-pattern-495
vram-cpu-pattern-496
vram-cpu-pattern-497
vram-cpu-pattern-498
vram-cpu-pattern-499
vram-cpu-pattern-500
vram-cpu-pattern-501
vram-cpu-pattern-502
vram-cpu-pattern-503
vram-cpu-pattern-504
vram-cpu-pattern-505
vram-cpu-pattern-506
vram-cpu-pattern-507
vram-cpu-pattern-508
vram-cpu-pattern-509
vram-cpu-pattern-510
vram-cpu-pattern-511
vram-cpu-pattern-512
vram-cpu-pattern-513
vram-cpu-pattern-514
vram-cpu-pattern-515
vram-cpu-pattern-516
vram-cpu-write-mirror-00-00
vram-cpu-write-mirror-00-01
vram-cpu-write-mirror-00-02
vram-cpu-write-mirror-01-00
vram-cpu-write-mirror-01-01
vram-cpu-write-mirror-01-02
vram-cpu-write-mirror-02-00
vram-cpu-write-mirror-02-01
vram-cpu-write-mirror-02-02
vram-cpu-write-mirror-03-00
vram-cpu-write-mirror-03-01
vram-cpu-write-mirror-03-02
vram-cpu-write-mirror-04-00
vram-cpu-write-mirror-04-01
vram-cpu-write-mirror-04-02
vram-cpu-write-mirror-05-00
vram-cpu-write-mirror-05-01
vram-cpu-write-mirror-05-02
vram-ge-clear-sync
vram-ge-sprite-a-sync
vram-ge-sprite-b-sync
vram-ge-sprite-c-sync
vram-ge-depth-row0-00
vram-ge-depth-row0-01
vram-ge-depth-row0-02
vram-ge-depth-row0-03
vram-ge-depth-row0-04
vram-ge-depth-row0-05
vram-ge-depth-row0-06
vram-ge-depth-row0-07
vram-ge-depth-row0-08
vram-ge-depth-row0-09
vram-ge-depth-row0-10
vram-ge-depth-row0-11
vram-ge-depth-row0-12
vram-ge-depth-row0-13
vram-ge-depth-row0-14
vram-ge-depth-row0-15
vram-ge-depth-row1-00
vram-ge-depth-row1-01
vram-ge-depth-row1-02
vram-ge-depth-row1-03
vram-ge-depth-row1-04
vram-ge-depth-row1-05
vram-ge-depth-row1-06
vram-ge-depth-row1-07
vram-ge-depth-row1-08
vram-ge-depth-row1-09
vram-ge-depth-row1-10
vram-ge-depth-row1-11
vram-ge-depth-row1-12
vram-ge-depth-row1-13
vram-ge-depth-row1-14
vram-ge-depth-row1-15
vram-ge-depth-row2-00
vram-ge-depth-row2-01
vram-ge-depth-row2-02
vram-ge-depth-row2-03
vram-ge-depth-row2-04
vram-ge-depth-row2-05
vram-ge-depth-row2-06
vram-ge-depth-row2-07
vram-ge-depth-row2-08
vram-ge-depth-row2-09
vram-ge-depth-row2-10
vram-ge-depth-row2-11
vram-ge-depth-row2-12
vram-ge-depth-row2-13
vram-ge-depth-row2-14
vram-ge-depth-row2-15
vram-ge-depth-row3-00
vram-ge-depth-row3-01
vram-ge-depth-row3-02
vram-ge-depth-row3-03
vram-ge-depth-row3-04
vram-ge-depth-row3-05
vram-ge-depth-row3-06
vram-ge-depth-row3-07
vram-ge-depth-row3-08
vram-ge-depth-row3-09
vram-ge-depth-row3-10
vram-ge-depth-row3-11
vram-ge-depth-row3-12
vram-ge-depth-row3-13
vram-ge-depth-row3-14
vram-ge-depth-row3-15
vram-ge-depth-row4-00
vram-ge-depth-row4-01
vram-ge-depth-row4-02
vram-ge-depth-row4-03
vram-ge-depth-row4-04
vram-ge-depth-row4-05
vram-ge-depth-row4-06
vram-ge-depth-row4-07
vram-ge-depth-row4-08
vram-ge-depth-row4-09
vram-ge-depth-row4-10
vram-ge-depth-row4-11
vram-ge-depth-row4-12
vram-ge-depth-row4-13
vram-ge-depth-row4-14
vram-ge-depth-row4-15
vram-ge-depth-row5-00
vram-ge-depth-row5-01
vram-ge-depth-row5-02
vram-ge-depth-row5-03
vram-ge-depth-row5-04
vram-ge-depth-row5-05
vram-ge-depth-row5-06
vram-ge-depth-row5-07
vram-ge-depth-row5-08
vram-ge-depth-row5-09
vram-ge-depth-row5-10
vram-ge-depth-row5-11
vram-ge-depth-row5-12
vram-ge-depth-row5-13
vram-ge-depth-row5-14
vram-ge-depth-row5-15
vram-ge-depth-row6-00
vram-ge-depth-row6-01
vram-ge-depth-row6-02
vram-ge-depth-row6-03
vram-ge-depth-row6-04
vram-ge-depth-row6-05
vram-ge-depth-row6-06
vram-ge-depth-row6-07
vram-ge-depth-row6-08
vram-ge-depth-row6-09
vram-ge-depth-row6-10
vram-ge-depth-row6-11
vram-ge-depth-row6-12
vram-ge-depth-row6-13
vram-ge-depth-row6-14
vram-ge-depth-row6-15
vram-ge-depth-row7-00
vram-ge-depth-row7-01
vram-ge-depth-row7-02
vram-ge-depth-row7-03
vram-ge-depth-row7-04
vram-ge-depth-row7-05
vram-ge-depth-row7-06
vram-ge-depth-row7-07
vram-ge-depth-row7-08
vram-ge-depth-row7-09
vram-ge-depth-row7-10
vram-ge-depth-row7-11
vram-ge-depth-row7-12
vram-ge-depth-row7-13
vram-ge-depth-row7-14
vram-ge-depth-row7-15
vram-ge-depth-row8-00
vram-ge-depth-row8-01
vram-ge-depth-row8-02
vram-ge-depth-row8-03
vram-ge-depth-row8-04
vram-ge-depth-row8-05
vram-ge-depth-row8-06
vram-ge-depth-row8-07
vram-ge-depth-row8-08
vram-ge-depth-row8-09
vram-ge-depth-row8-10
vram-ge-depth-row8-11
vram-ge-depth-row8-12
vram-ge-depth-row8-13
vram-ge-depth-row8-14
vram-ge-depth-row8-15
vram-ge-depth-row9-00
vram-ge-depth-row9-01
vram-ge-depth-row9-02
vram-ge-depth-row9-03
vram-ge-depth-row9-04
vram-ge-depth-row9-05
vram-ge-depth-row9-06
vram-ge-depth-row9-07
vram-ge-depth-row9-08
vram-ge-depth-row9-09
vram-ge-depth-row9-10
vram-ge-depth-row9-11
vram-ge-depth-row9-12
vram-ge-depth-row9-13
vram-ge-depth-row9-14
vram-ge-depth-row9-15
vram-ge-color-row0-00
vram-ge-color-row0-01
vram-ge-color-row0-02
vram-ge-color-row0-03
vram-ge-color-row0-04
vram-ge-color-row0-05
vram-ge-color-row0-06
vram-ge-color-row0-07
vram-ge-color-row1-00
vram-ge-color-row1-01
vram-ge-color-row1-02
vram-ge-color-row1-03
vram-ge-color-row1-04
vram-ge-color-row1-05
vram-ge-color-row1-06
vram-ge-color-row1-07
vram-ge-color-row2-00
vram-ge-color-row2-01
vram-ge-color-row2-02
vram-ge-color-row2-03
vram-ge-color-row2-04
vram-ge-color-row2-05
vram-ge-color-row2-06
vram-ge-color-row2-07
vram-restore
vram-mirror-done
```

### PSP-GE-TIMING-001 measured runs 2026-10-27

Two acceptance-eligible `ge-timing` launches ran on the project PSP-3000 / 6.61 / ARK-5.1.0 / PSPLink v3.2.1 on
2026-10-27 from commit `8f707fc0`, each preceded by `transport-write` and each on its own boot, under the
hardware-lock protocol and Nakagawa Link's watchdog:

- boot 46, standalone PSPLink after a PSPLink soft reset (game context): 47.9 s;
- boot 45, PSPLink in the XMB (VSH context): 44.5 s.

Each stream was complete under the runner's strict contract (671 records and `ge-timing-done`), every record
`PASS`, no timing-cell timeout or enqueue error, and a clean teardown check. The raw host0 logs and envelopes
stay private; this entry publishes derived values only. The game-context run agrees with the 2026-10-25
game-context capture of probe `e9ad91d9` (run without a runner envelope) to a median of 0.0% over 579 common
timing cells, 95th percentile 8.4%; the largest differences are the 256-entry CLUT loads (up to 16%) and DXT1
512-px textures (up to 11%).

The two contexts differ systematically, so every model value below names its context. Against the game
context, the VSH run's command-word, float-vertex, texel-fetch and RAM-to-eDRAM transfer costs are 5 to 10%
lower, its eDRAM fill 4 to 5% higher, and a busy enqueue returns in 16 us instead of 66 us; 16-bit positions and
skinning weights cost the same in both. Games run in the game context.

A 2026-10-26 launch of `3a5c57c0` got the runner's default 30 s case timeout: the runner stopped the probe at
266 records with GE work in flight, the probe thread survived the stop, host0 went silent and the PSP needed a
power cycle. The runner now refuses a `ge-timing` case with `--timeout` below 180 s.

Method. Times are microseconds from just before `sceGeListEnQueue` on the 1 us system timer; a cost in bus
clocks (clk) is the time multiplied by the bus clock in MHz (111 or 166). For a cell family, clk/unit is the
least-squares slope of the median finish time over the family's three sizes in the 222/111 MHz pass, so it
excludes the fixed per-list cost. The probe's cell names and units are described in
[`tests/fixtures/psp_oracle/README.md`](../tests/fixtures/psp_oracle/README.md).

| Item | Game (boot 46) | VSH (boot 45) |
| --- | --- | --- |
| `t0` empty list, enqueue to finish, b111 | 16 us (1776 clk) | 10 us (1110 clk) |
| `t0` empty list, enqueue to finish, b166 | 10 us (1660 clk) | 7 us (1162 clk) |
| b166/b111 finish-time ratio, cells of 200 us or more | 0.649 (0.616-0.674, 263 cells) | 0.654 (0.644-0.667, 264 cells) |

The GE runs on the bus clock: from 222/111 to 333/166 MHz the finish time of every cell of 200 us or more
scales by 0.62 to 0.67, against a bus-period ratio of 0.669.

| Cell family (b111 pass) | Unit | Game (boot 46) clk/unit | VSH (boot 45) clk/unit |
| --- | --- | --- | --- |
| `t1-nop` | command word | 2.062 | 1.851 |
| `t2-state` | command word | 2.029 | 1.851 |
| `t3-matrix` | command word | 2.039 | 1.855 |
| `t4-clear-c8888` | px | 0.478 | 0.500 |
| `t4-clear-cz8888` | px | 0.756 | 0.794 |
| `t4-clear-c5650` | px | 0.270 | 0.285 |
| `t4-clear-cz5650` | px | 0.282 | 0.298 |
| `t6-tri1px` | triangle | 18.38 | 16.56 |
| `t6-tri1px-perprim` | triangle | 82.91 | 75.38 |
| `t7-list` | vertex | 6.17 | 5.54 |
| `t7-strip` | vertex | 6.09 | 5.55 |
| `t7-indexed` | vertex | 38.73 | 34.49 |
| `t8-pos16` | vertex | 5.02 | 5.03 |
| `t8-pos8` | vertex | 9.39 | 8.37 |
| `t8-color` | vertex | 8.14 | 7.39 |
| `t8-uv` | vertex | 10.17 | 9.23 |
| `t8-normal` | vertex | 12.22 | 11.07 |
| `t8-full` | vertex | 18.34 | 16.59 |
| `t9-lights0` | vertex | 12.21 | 11.08 |
| `t9-lights1` | vertex | 12.23 | 11.07 |
| `t9-lights4` | vertex | 13.38 | 12.30 |
| `t10-weights1` | vertex | 10.66 | 10.12 |
| `t10-weights4` | vertex | 31.26 | 31.17 |
| `t10-weights8` | vertex | 59.35 | 59.31 |
| `t11-5650-64-nearest` | px | 0.478 | 0.502 |
| `t11-5650-64-linear` | px | 0.478 | 0.502 |
| `t11-5650-512-nearest` | px | 3.60 | 3.39 |
| `t11-5650-512-linear` | px | 4.11 | 3.89 |
| `t11-5650s-64-nearest` | px | 0.478 | 0.502 |
| `t11-5650s-64-linear` | px | 0.478 | 0.502 |
| `t11-5650s-512-nearest` | px | 1.260 | 1.174 |
| `t11-5650s-512-linear` | px | 1.426 | 1.311 |
| `t11-8888-64-nearest` | px | 5.17 | 4.83 |
| `t11-8888-64-linear` | px | 5.25 | 4.90 |
| `t11-8888-512-nearest` | px | 7.77 | 7.36 |
| `t11-8888-512-linear` | px | 8.50 | 8.05 |
| `t11-8888s-64-nearest` | px | 1.878 | 1.718 |
| `t11-8888s-64-linear` | px | 1.904 | 1.739 |
| `t11-8888s-512-nearest` | px | 2.044 | 1.869 |
| `t11-8888s-512-linear` | px | 2.185 | 2.052 |
| `t11-t4-64-nearest` | px | 0.478 | 0.502 |
| `t11-t4-64-linear` | px | 0.478 | 0.502 |
| `t11-t4-512-nearest` | px | 1.139 | 1.076 |
| `t11-t4-512-linear` | px | 1.490 | 1.434 |
| `t11-t4s-64-nearest` | px | 0.478 | 0.501 |
| `t11-t4s-64-linear` | px | 0.478 | 0.501 |
| `t11-t4s-512-nearest` | px | 0.654 | 0.645 |
| `t11-t4s-512-linear` | px | 0.775 | 0.749 |
| `t11-t8-64-nearest` | px | 0.478 | 0.502 |
| `t11-t8-64-linear` | px | 0.478 | 0.502 |
| `t11-t8-512-nearest` | px | 1.870 | 1.791 |
| `t11-t8-512-linear` | px | 2.324 | 2.200 |
| `t11-t8s-64-nearest` | px | 0.478 | 0.502 |
| `t11-t8s-64-linear` | px | 0.479 | 0.501 |
| `t11-t8s-512-nearest` | px | 0.857 | 0.815 |
| `t11-t8s-512-linear` | px | 0.991 | 0.937 |
| `t11-dxt1-64-nearest` | px | 2.194 | 2.099 |
| `t11-dxt1-64-linear` | px | 2.221 | 2.124 |
| `t11-dxt1-512-nearest` | px | 2.425 | 2.305 |
| `t11-dxt1-512-linear` | px | 2.609 | 2.512 |
| `t12-base` | px | 0.478 | 0.501 |
| `t12-blend` | px | 0.478 | 0.500 |
| `t12-alphatest` | px | 0.478 | 0.502 |
| `t12-depth` | px | 0.756 | 0.794 |
| `t12-dither` | px | 0.478 | 0.501 |
| `t12-xfbase` | px | 0.478 | 0.500 |
| `t12-fog` | px | 0.478 | 0.502 |
| `t13-clut16` | entry | 5.25 | 4.80 |
| `t13-clut256` | entry | 0.886 | 0.813 |
| `t14-copy-ram` | byte | 0.677 | 0.621 |
| `t14-copy-vram` | byte | 0.442 | 0.463 |
| `s3-tex-8888-128` | px | 6.24 | 5.84 |
| `s3-tex-8888-256` | px | 6.74 | 6.35 |
| `s3-tex-8888s-128` | px | 2.045 | 1.869 |
| `s3-tex-8888s-256` | px | 2.045 | 1.869 |
| `s3-tex-5650-128` | px | 3.00 | 2.817 |
| `s3-tex-5650-256` | px | 3.32 | 3.15 |
| `s3-tex-t8-128` | px | 1.041 | 1.018 |
| `s3-tex-t8-256` | px | 1.791 | 1.681 |
| `s3-tex-dxt1-128` | px | 2.405 | 2.292 |
| `s3-tex-dxt1-256` | px | 2.411 | 2.293 |

Derived, game context, 222/111 MHz pass:

- A command word costs about 2.03 to 2.06 clk, NOP, state and matrix alike (1.85 in the VSH context).
- One PRIM costs about 56 clk beyond its command words (`t6-tri1px-perprim` against `t6-tri1px`, less four
  words per triangle); a one-pixel triangle inside one PRIM costs 18.4 clk.
- Per transformed vertex: 6.1 clk for a float position in a list or strip, 5.0 for 16-bit and 9.4 for 8-bit
  positions, 38.7 indexed (u16). A colour 8888 adds 2.0, a float uv 4.0, a float normal 6.1. One float weight
  costs 10.7 and each further weight about 7.0. One light adds nothing over none; four lights add 1.2.
- Untextured 8888 fill costs 0.478 clk/px; colour plus depth 0.756; 5650 0.270 and 0.282. Blend, alpha test,
  dither, the transform-base state and fog add nothing on 8888; depth test and write match the colour+depth cost.
- A 64-px texture in 5650, T4 or T8, plain or swizzled, draws at the untextured fill rate. At 512 px the
  per-format costs are in the table; swizzling cuts 8888 from 7.77 to 2.04 clk/px. Linear filtering adds 7%
  (swizzled 8888) to 31% (T4) at 512 px.
- A CLUT load costs 5.25 clk per entry at 16 entries and 0.89 at 256. A block transfer costs 0.68 clk/byte from
  RAM to eDRAM and 0.44 from eDRAM to eDRAM.

Through-mode sprites tiling 256x256 (`s1`, every height from 8 to 256 px at each width) depend on the sprite
width only:

| s1 sprite width (256x256 tiled, b111) | Game (boot 46) us (clk/px) | VSH (boot 45) us (clk/px) |
| --- | --- | --- |
| 8 | 236-236 (0.40-0.40) | 243-245 (0.41-0.41) |
| 16 | 198-200 (0.34-0.34) | 205-207 (0.35-0.35) |
| 32 | 180-182 (0.30-0.31) | 187-188 (0.32-0.32) |
| 64 | 302-305 (0.51-0.52) | 314-314 (0.53-0.53) |
| 128 | 307-307 (0.52-0.52) | 319-319 (0.54-0.54) |
| 256 | 309-311 (0.52-0.53) | 321-324 (0.54-0.55) |

| Completion (median over 8 reps, us from before the enqueue) | Game (boot 46) | VSH (boot 45) |
| --- | --- | --- |
| c13: finish callback | 5404.5 | 5638.5 |
| c13: last pixel visible in eDRAM | 5423.0 | 5647.0 |
| c13: sceGeDrawSync(1) first change | 5426.0 | 5648.5 |
| c13: sceGeListSync(qid,1) first change | 5424.5 | 5648.0 |
| c4: SIGNAL callback | 2734.5 | 2800.0 |
| c4: finish callback | 5393.0 | 5601.5 |
| c5: second enqueue returned (GE busy) | 66.0 | 16.0 |
| c5: first list finish | 5399.5 | 5598.5 |
| c5: second list finish | 5424.0 | 5612.0 |
| c2: sceGeDrawSync(0) returned | 5464.0 | 5633.0 |
| c2: finish callback | 5397.5 | 5605.0 |
| c6: sceGeListSync(qid,0) returned | 5439.0 | 5619.0 |
| c6: finish callback | 5399.5 | 5601.0 |
| c13: list/draw state at the first poll after the callback ran | list [0, 2], draw [0, 2] | list [0, 2], draw [0, 2] |
| c2/c6: finish callbacks counted when the blocking sync returned | [1] | [1] |

Completion, both contexts: the finish callback runs at the end of the list, and the final pixel is visible
through the uncached eDRAM mirror 8 to 19 us (median) after the callback's own timestamp. At the first poll after
the callback ran, `sceGeListSync(qid, 1)` and `sceGeDrawSync(1)` read 2 (drawing) in some reps and 0 in others.
A blocking `sceGeDrawSync(0)` or `sceGeListSync(qid, 0)` returns after the callback has run (one callback counted
in every rep). A `SIGNAL` with behaviour CONTINUE calls the signal callback halfway through the list and the list
continues. A list enqueued while the GE is busy finishes after the running one.

Not measured, so not model values: vertex formats uv 8/16, colour 5650/5551/4444, normal 8/16, weights 8/16,
index8 and morph; 16-bit fill and depth against span width; the texture-cache geometry behind the size steps;
lines, points and fans; any PSP model other than this PSP-3000.

Probe APIs cited: `sceGeListEnQueue`, `sceGeDrawSync`, `sceGeListSync`, `sceGeBreak`, `sceGuInit`, `sceGuTerm`,
`scePowerSetClockFrequency`, `sceKernelGetSystemTimeLow`.

Exact strict result IDs (672 ordered records including the terminal record):

```text
gt-setup
gt-b111-t0-empty-0
gt-b111-t1-nop-1024
gt-b111-t2-state-1024
gt-b111-t3-matrix-1024
gt-b111-t1-nop-4096
gt-b111-t2-state-4096
gt-b111-t3-matrix-4096
gt-b111-t1-nop-16384
gt-b111-t2-state-16384
gt-b111-t3-matrix-16384
gt-b111-t4-clear-c8888-1
gt-b111-t4-clear-c8888-4
gt-b111-t4-clear-c8888-16
gt-b111-t4-clear-cz8888-1
gt-b111-t4-clear-cz8888-4
gt-b111-t4-clear-cz8888-16
gt-b111-t4-clear-c5650-1
gt-b111-t4-clear-c5650-4
gt-b111-t4-clear-c5650-16
gt-b111-t4-clear-cz5650-1
gt-b111-t4-clear-cz5650-4
gt-b111-t4-clear-cz5650-16
gt-b111-t5-sprite-8
gt-b111-t5-sprite-perprim-8
gt-b111-t5-sprite-32
gt-b111-t5-sprite-perprim-32
gt-b111-t5-sprite-128
gt-b111-t5-sprite-perprim-128
gt-b111-t6-tri1px-1024
gt-b111-t6-tri1px-perprim-1024
gt-b111-t6-tri1px-4096
gt-b111-t6-tri1px-perprim-4096
gt-b111-t6-tri1px-16384
gt-b111-t6-tri1px-perprim-16384
gt-b111-t7-list-1536
gt-b111-t7-strip-1536
gt-b111-t7-indexed-1536
gt-b111-t8-pos16-1536
gt-b111-t8-pos8-1536
gt-b111-t8-color-1536
gt-b111-t8-uv-1536
gt-b111-t8-normal-1536
gt-b111-t8-full-1536
gt-b111-t9-lights0-1536
gt-b111-t9-lights1-1536
gt-b111-t9-lights4-1536
gt-b111-t10-weights1-1536
gt-b111-t10-weights4-1536
gt-b111-t10-weights8-1536
gt-b111-t7-list-6144
gt-b111-t7-strip-6144
gt-b111-t7-indexed-6144
gt-b111-t8-pos16-6144
gt-b111-t8-pos8-6144
gt-b111-t8-color-6144
gt-b111-t8-uv-6144
gt-b111-t8-normal-6144
gt-b111-t8-full-6144
gt-b111-t9-lights0-6144
gt-b111-t9-lights1-6144
gt-b111-t9-lights4-6144
gt-b111-t10-weights1-6144
gt-b111-t10-weights4-6144
gt-b111-t10-weights8-6144
gt-b111-t7-list-18432
gt-b111-t7-strip-18432
gt-b111-t7-indexed-18432
gt-b111-t8-pos16-18432
gt-b111-t8-pos8-18432
gt-b111-t8-color-18432
gt-b111-t8-uv-18432
gt-b111-t8-normal-18432
gt-b111-t8-full-18432
gt-b111-t9-lights0-18432
gt-b111-t9-lights1-18432
gt-b111-t9-lights4-18432
gt-b111-t10-weights1-18432
gt-b111-t10-weights4-18432
gt-b111-t10-weights8-18432
gt-b111-t11-5650-64-nearest-1
gt-b111-t11-5650-64-nearest-4
gt-b111-t11-5650-64-nearest-16
gt-b111-t11-5650-64-linear-1
gt-b111-t11-5650-64-linear-4
gt-b111-t11-5650-64-linear-16
gt-b111-t11-5650-512-nearest-1
gt-b111-t11-5650-512-nearest-4
gt-b111-t11-5650-512-nearest-16
gt-b111-t11-5650-512-linear-1
gt-b111-t11-5650-512-linear-4
gt-b111-t11-5650-512-linear-16
gt-b111-t11-5650s-64-nearest-1
gt-b111-t11-5650s-64-nearest-4
gt-b111-t11-5650s-64-nearest-16
gt-b111-t11-5650s-64-linear-1
gt-b111-t11-5650s-64-linear-4
gt-b111-t11-5650s-64-linear-16
gt-b111-t11-5650s-512-nearest-1
gt-b111-t11-5650s-512-nearest-4
gt-b111-t11-5650s-512-nearest-16
gt-b111-t11-5650s-512-linear-1
gt-b111-t11-5650s-512-linear-4
gt-b111-t11-5650s-512-linear-16
gt-b111-t11-8888-64-nearest-1
gt-b111-t11-8888-64-nearest-4
gt-b111-t11-8888-64-nearest-16
gt-b111-t11-8888-64-linear-1
gt-b111-t11-8888-64-linear-4
gt-b111-t11-8888-64-linear-16
gt-b111-t11-8888-512-nearest-1
gt-b111-t11-8888-512-nearest-4
gt-b111-t11-8888-512-nearest-16
gt-b111-t11-8888-512-linear-1
gt-b111-t11-8888-512-linear-4
gt-b111-t11-8888-512-linear-16
gt-b111-t11-8888s-64-nearest-1
gt-b111-t11-8888s-64-nearest-4
gt-b111-t11-8888s-64-nearest-16
gt-b111-t11-8888s-64-linear-1
gt-b111-t11-8888s-64-linear-4
gt-b111-t11-8888s-64-linear-16
gt-b111-t11-8888s-512-nearest-1
gt-b111-t11-8888s-512-nearest-4
gt-b111-t11-8888s-512-nearest-16
gt-b111-t11-8888s-512-linear-1
gt-b111-t11-8888s-512-linear-4
gt-b111-t11-8888s-512-linear-16
gt-b111-t11-t4-64-nearest-1
gt-b111-t11-t4-64-nearest-4
gt-b111-t11-t4-64-nearest-16
gt-b111-t11-t4-64-linear-1
gt-b111-t11-t4-64-linear-4
gt-b111-t11-t4-64-linear-16
gt-b111-t11-t4-512-nearest-1
gt-b111-t11-t4-512-nearest-4
gt-b111-t11-t4-512-nearest-16
gt-b111-t11-t4-512-linear-1
gt-b111-t11-t4-512-linear-4
gt-b111-t11-t4-512-linear-16
gt-b111-t11-t4s-64-nearest-1
gt-b111-t11-t4s-64-nearest-4
gt-b111-t11-t4s-64-nearest-16
gt-b111-t11-t4s-64-linear-1
gt-b111-t11-t4s-64-linear-4
gt-b111-t11-t4s-64-linear-16
gt-b111-t11-t4s-512-nearest-1
gt-b111-t11-t4s-512-nearest-4
gt-b111-t11-t4s-512-nearest-16
gt-b111-t11-t4s-512-linear-1
gt-b111-t11-t4s-512-linear-4
gt-b111-t11-t4s-512-linear-16
gt-b111-t11-t8-64-nearest-1
gt-b111-t11-t8-64-nearest-4
gt-b111-t11-t8-64-nearest-16
gt-b111-t11-t8-64-linear-1
gt-b111-t11-t8-64-linear-4
gt-b111-t11-t8-64-linear-16
gt-b111-t11-t8-512-nearest-1
gt-b111-t11-t8-512-nearest-4
gt-b111-t11-t8-512-nearest-16
gt-b111-t11-t8-512-linear-1
gt-b111-t11-t8-512-linear-4
gt-b111-t11-t8-512-linear-16
gt-b111-t11-t8s-64-nearest-1
gt-b111-t11-t8s-64-nearest-4
gt-b111-t11-t8s-64-nearest-16
gt-b111-t11-t8s-64-linear-1
gt-b111-t11-t8s-64-linear-4
gt-b111-t11-t8s-64-linear-16
gt-b111-t11-t8s-512-nearest-1
gt-b111-t11-t8s-512-nearest-4
gt-b111-t11-t8s-512-nearest-16
gt-b111-t11-t8s-512-linear-1
gt-b111-t11-t8s-512-linear-4
gt-b111-t11-t8s-512-linear-16
gt-b111-t11-dxt1-64-nearest-1
gt-b111-t11-dxt1-64-nearest-4
gt-b111-t11-dxt1-64-nearest-16
gt-b111-t11-dxt1-64-linear-1
gt-b111-t11-dxt1-64-linear-4
gt-b111-t11-dxt1-64-linear-16
gt-b111-t11-dxt1-512-nearest-1
gt-b111-t11-dxt1-512-nearest-4
gt-b111-t11-dxt1-512-nearest-16
gt-b111-t11-dxt1-512-linear-1
gt-b111-t11-dxt1-512-linear-4
gt-b111-t11-dxt1-512-linear-16
gt-b111-t12-base-1
gt-b111-t12-base-4
gt-b111-t12-base-16
gt-b111-t12-blend-1
gt-b111-t12-blend-4
gt-b111-t12-blend-16
gt-b111-t12-alphatest-1
gt-b111-t12-alphatest-4
gt-b111-t12-alphatest-16
gt-b111-t12-depth-1
gt-b111-t12-depth-4
gt-b111-t12-depth-16
gt-b111-t12-dither-1
gt-b111-t12-dither-4
gt-b111-t12-dither-16
gt-b111-t12-xfbase-1
gt-b111-t12-xfbase-4
gt-b111-t12-xfbase-16
gt-b111-t12-fog-1
gt-b111-t12-fog-4
gt-b111-t12-fog-16
gt-b111-t13-clut16-64
gt-b111-t13-clut16-256
gt-b111-t13-clut16-1024
gt-b111-t13-clut256-64
gt-b111-t13-clut256-256
gt-b111-t13-clut256-1024
gt-b111-t14-copy-ram-64
gt-b111-t14-copy-ram-256
gt-b111-t14-copy-ram-480
gt-b111-t14-copy-vram-64
gt-b111-t14-copy-vram-256
gt-b111-t14-copy-vram-480
gt-b111-t15-twolists-32
gt-b111-s1-sprite-8x8-1024
gt-b111-s1-sprite-8x16-512
gt-b111-s1-sprite-8x32-256
gt-b111-s1-sprite-8x64-128
gt-b111-s1-sprite-8x128-64
gt-b111-s1-sprite-8x256-32
gt-b111-s1-sprite-16x8-512
gt-b111-s1-sprite-16x16-256
gt-b111-s1-sprite-16x32-128
gt-b111-s1-sprite-16x64-64
gt-b111-s1-sprite-16x128-32
gt-b111-s1-sprite-16x256-16
gt-b111-s1-sprite-32x8-256
gt-b111-s1-sprite-32x16-128
gt-b111-s1-sprite-32x32-64
gt-b111-s1-sprite-32x64-32
gt-b111-s1-sprite-32x128-16
gt-b111-s1-sprite-32x256-8
gt-b111-s1-sprite-64x8-128
gt-b111-s1-sprite-64x16-64
gt-b111-s1-sprite-64x32-32
gt-b111-s1-sprite-64x64-16
gt-b111-s1-sprite-64x128-8
gt-b111-s1-sprite-64x256-4
gt-b111-s1-sprite-128x8-64
gt-b111-s1-sprite-128x16-32
gt-b111-s1-sprite-128x32-16
gt-b111-s1-sprite-128x64-8
gt-b111-s1-sprite-128x128-4
gt-b111-s1-sprite-128x256-2
gt-b111-s1-sprite-256x8-32
gt-b111-s1-sprite-256x16-16
gt-b111-s1-sprite-256x32-8
gt-b111-s1-sprite-256x64-4
gt-b111-s1-sprite-256x128-2
gt-b111-s1-sprite-256x256-1
gt-b111-s2-triquad-8-2048
gt-b111-s2-triquad-16-512
gt-b111-s2-triquad-32-128
gt-b111-s2-triquad-64-32
gt-b111-s2-triquad-128-8
gt-b111-s2-triquad-256-2
gt-b111-s3-tex-8888-128-1
gt-b111-s3-tex-8888-128-4
gt-b111-s3-tex-8888-128-16
gt-b111-s3-tex-8888-256-1
gt-b111-s3-tex-8888-256-4
gt-b111-s3-tex-8888-256-16
gt-b111-s3-tex-8888s-128-1
gt-b111-s3-tex-8888s-128-4
gt-b111-s3-tex-8888s-128-16
gt-b111-s3-tex-8888s-256-1
gt-b111-s3-tex-8888s-256-4
gt-b111-s3-tex-8888s-256-16
gt-b111-s3-tex-5650-128-1
gt-b111-s3-tex-5650-128-4
gt-b111-s3-tex-5650-128-16
gt-b111-s3-tex-5650-256-1
gt-b111-s3-tex-5650-256-4
gt-b111-s3-tex-5650-256-16
gt-b111-s3-tex-t8-128-1
gt-b111-s3-tex-t8-128-4
gt-b111-s3-tex-t8-128-16
gt-b111-s3-tex-t8-256-1
gt-b111-s3-tex-t8-256-4
gt-b111-s3-tex-t8-256-16
gt-b111-s3-tex-dxt1-128-1
gt-b111-s3-tex-dxt1-128-4
gt-b111-s3-tex-dxt1-128-16
gt-b111-s3-tex-dxt1-256-1
gt-b111-s3-tex-dxt1-256-4
gt-b111-s3-tex-dxt1-256-16
gt-b111-s4-mix-vertex-fill-0
gt-b111-c13-peeks-r0
gt-b111-c13-peeks-r1
gt-b111-c13-peeks-r2
gt-b111-c13-peeks-r3
gt-b111-c13-peeks-r4
gt-b111-c13-peeks-r5
gt-b111-c13-peeks-r6
gt-b111-c13-peeks-r7
gt-b111-c4-signal-r0
gt-b111-c4-signal-r1
gt-b111-c4-signal-r2
gt-b111-c4-signal-r3
gt-b111-c4-signal-r4
gt-b111-c4-signal-r5
gt-b111-c4-signal-r6
gt-b111-c4-signal-r7
gt-b111-c5-busyenq-r0
gt-b111-c5-busyenq-r1
gt-b111-c5-busyenq-r2
gt-b111-c5-busyenq-r3
gt-b111-c5-busyenq-r4
gt-b111-c5-busyenq-r5
gt-b111-c5-busyenq-r6
gt-b111-c5-busyenq-r7
gt-b111-c2-drawsync-r0
gt-b111-c2-drawsync-r1
gt-b111-c2-drawsync-r2
gt-b111-c2-drawsync-r3
gt-b111-c2-drawsync-r4
gt-b111-c2-drawsync-r5
gt-b111-c2-drawsync-r6
gt-b111-c2-drawsync-r7
gt-b111-c6-listsync-r0
gt-b111-c6-listsync-r1
gt-b111-c6-listsync-r2
gt-b111-c6-listsync-r3
gt-b111-c6-listsync-r4
gt-b111-c6-listsync-r5
gt-b111-c6-listsync-r6
gt-b111-c6-listsync-r7
gt-b166-t0-empty-0
gt-b166-t1-nop-1024
gt-b166-t2-state-1024
gt-b166-t3-matrix-1024
gt-b166-t1-nop-4096
gt-b166-t2-state-4096
gt-b166-t3-matrix-4096
gt-b166-t1-nop-16384
gt-b166-t2-state-16384
gt-b166-t3-matrix-16384
gt-b166-t4-clear-c8888-1
gt-b166-t4-clear-c8888-4
gt-b166-t4-clear-c8888-16
gt-b166-t4-clear-cz8888-1
gt-b166-t4-clear-cz8888-4
gt-b166-t4-clear-cz8888-16
gt-b166-t4-clear-c5650-1
gt-b166-t4-clear-c5650-4
gt-b166-t4-clear-c5650-16
gt-b166-t4-clear-cz5650-1
gt-b166-t4-clear-cz5650-4
gt-b166-t4-clear-cz5650-16
gt-b166-t5-sprite-8
gt-b166-t5-sprite-perprim-8
gt-b166-t5-sprite-32
gt-b166-t5-sprite-perprim-32
gt-b166-t5-sprite-128
gt-b166-t5-sprite-perprim-128
gt-b166-t6-tri1px-1024
gt-b166-t6-tri1px-perprim-1024
gt-b166-t6-tri1px-4096
gt-b166-t6-tri1px-perprim-4096
gt-b166-t6-tri1px-16384
gt-b166-t6-tri1px-perprim-16384
gt-b166-t7-list-1536
gt-b166-t7-strip-1536
gt-b166-t7-indexed-1536
gt-b166-t8-pos16-1536
gt-b166-t8-pos8-1536
gt-b166-t8-color-1536
gt-b166-t8-uv-1536
gt-b166-t8-normal-1536
gt-b166-t8-full-1536
gt-b166-t9-lights0-1536
gt-b166-t9-lights1-1536
gt-b166-t9-lights4-1536
gt-b166-t10-weights1-1536
gt-b166-t10-weights4-1536
gt-b166-t10-weights8-1536
gt-b166-t7-list-6144
gt-b166-t7-strip-6144
gt-b166-t7-indexed-6144
gt-b166-t8-pos16-6144
gt-b166-t8-pos8-6144
gt-b166-t8-color-6144
gt-b166-t8-uv-6144
gt-b166-t8-normal-6144
gt-b166-t8-full-6144
gt-b166-t9-lights0-6144
gt-b166-t9-lights1-6144
gt-b166-t9-lights4-6144
gt-b166-t10-weights1-6144
gt-b166-t10-weights4-6144
gt-b166-t10-weights8-6144
gt-b166-t7-list-18432
gt-b166-t7-strip-18432
gt-b166-t7-indexed-18432
gt-b166-t8-pos16-18432
gt-b166-t8-pos8-18432
gt-b166-t8-color-18432
gt-b166-t8-uv-18432
gt-b166-t8-normal-18432
gt-b166-t8-full-18432
gt-b166-t9-lights0-18432
gt-b166-t9-lights1-18432
gt-b166-t9-lights4-18432
gt-b166-t10-weights1-18432
gt-b166-t10-weights4-18432
gt-b166-t10-weights8-18432
gt-b166-t11-5650-64-nearest-1
gt-b166-t11-5650-64-nearest-4
gt-b166-t11-5650-64-nearest-16
gt-b166-t11-5650-64-linear-1
gt-b166-t11-5650-64-linear-4
gt-b166-t11-5650-64-linear-16
gt-b166-t11-5650-512-nearest-1
gt-b166-t11-5650-512-nearest-4
gt-b166-t11-5650-512-nearest-16
gt-b166-t11-5650-512-linear-1
gt-b166-t11-5650-512-linear-4
gt-b166-t11-5650-512-linear-16
gt-b166-t11-5650s-64-nearest-1
gt-b166-t11-5650s-64-nearest-4
gt-b166-t11-5650s-64-nearest-16
gt-b166-t11-5650s-64-linear-1
gt-b166-t11-5650s-64-linear-4
gt-b166-t11-5650s-64-linear-16
gt-b166-t11-5650s-512-nearest-1
gt-b166-t11-5650s-512-nearest-4
gt-b166-t11-5650s-512-nearest-16
gt-b166-t11-5650s-512-linear-1
gt-b166-t11-5650s-512-linear-4
gt-b166-t11-5650s-512-linear-16
gt-b166-t11-8888-64-nearest-1
gt-b166-t11-8888-64-nearest-4
gt-b166-t11-8888-64-nearest-16
gt-b166-t11-8888-64-linear-1
gt-b166-t11-8888-64-linear-4
gt-b166-t11-8888-64-linear-16
gt-b166-t11-8888-512-nearest-1
gt-b166-t11-8888-512-nearest-4
gt-b166-t11-8888-512-nearest-16
gt-b166-t11-8888-512-linear-1
gt-b166-t11-8888-512-linear-4
gt-b166-t11-8888-512-linear-16
gt-b166-t11-8888s-64-nearest-1
gt-b166-t11-8888s-64-nearest-4
gt-b166-t11-8888s-64-nearest-16
gt-b166-t11-8888s-64-linear-1
gt-b166-t11-8888s-64-linear-4
gt-b166-t11-8888s-64-linear-16
gt-b166-t11-8888s-512-nearest-1
gt-b166-t11-8888s-512-nearest-4
gt-b166-t11-8888s-512-nearest-16
gt-b166-t11-8888s-512-linear-1
gt-b166-t11-8888s-512-linear-4
gt-b166-t11-8888s-512-linear-16
gt-b166-t11-t4-64-nearest-1
gt-b166-t11-t4-64-nearest-4
gt-b166-t11-t4-64-nearest-16
gt-b166-t11-t4-64-linear-1
gt-b166-t11-t4-64-linear-4
gt-b166-t11-t4-64-linear-16
gt-b166-t11-t4-512-nearest-1
gt-b166-t11-t4-512-nearest-4
gt-b166-t11-t4-512-nearest-16
gt-b166-t11-t4-512-linear-1
gt-b166-t11-t4-512-linear-4
gt-b166-t11-t4-512-linear-16
gt-b166-t11-t4s-64-nearest-1
gt-b166-t11-t4s-64-nearest-4
gt-b166-t11-t4s-64-nearest-16
gt-b166-t11-t4s-64-linear-1
gt-b166-t11-t4s-64-linear-4
gt-b166-t11-t4s-64-linear-16
gt-b166-t11-t4s-512-nearest-1
gt-b166-t11-t4s-512-nearest-4
gt-b166-t11-t4s-512-nearest-16
gt-b166-t11-t4s-512-linear-1
gt-b166-t11-t4s-512-linear-4
gt-b166-t11-t4s-512-linear-16
gt-b166-t11-t8-64-nearest-1
gt-b166-t11-t8-64-nearest-4
gt-b166-t11-t8-64-nearest-16
gt-b166-t11-t8-64-linear-1
gt-b166-t11-t8-64-linear-4
gt-b166-t11-t8-64-linear-16
gt-b166-t11-t8-512-nearest-1
gt-b166-t11-t8-512-nearest-4
gt-b166-t11-t8-512-nearest-16
gt-b166-t11-t8-512-linear-1
gt-b166-t11-t8-512-linear-4
gt-b166-t11-t8-512-linear-16
gt-b166-t11-t8s-64-nearest-1
gt-b166-t11-t8s-64-nearest-4
gt-b166-t11-t8s-64-nearest-16
gt-b166-t11-t8s-64-linear-1
gt-b166-t11-t8s-64-linear-4
gt-b166-t11-t8s-64-linear-16
gt-b166-t11-t8s-512-nearest-1
gt-b166-t11-t8s-512-nearest-4
gt-b166-t11-t8s-512-nearest-16
gt-b166-t11-t8s-512-linear-1
gt-b166-t11-t8s-512-linear-4
gt-b166-t11-t8s-512-linear-16
gt-b166-t11-dxt1-64-nearest-1
gt-b166-t11-dxt1-64-nearest-4
gt-b166-t11-dxt1-64-nearest-16
gt-b166-t11-dxt1-64-linear-1
gt-b166-t11-dxt1-64-linear-4
gt-b166-t11-dxt1-64-linear-16
gt-b166-t11-dxt1-512-nearest-1
gt-b166-t11-dxt1-512-nearest-4
gt-b166-t11-dxt1-512-nearest-16
gt-b166-t11-dxt1-512-linear-1
gt-b166-t11-dxt1-512-linear-4
gt-b166-t11-dxt1-512-linear-16
gt-b166-t12-base-1
gt-b166-t12-base-4
gt-b166-t12-base-16
gt-b166-t12-blend-1
gt-b166-t12-blend-4
gt-b166-t12-blend-16
gt-b166-t12-alphatest-1
gt-b166-t12-alphatest-4
gt-b166-t12-alphatest-16
gt-b166-t12-depth-1
gt-b166-t12-depth-4
gt-b166-t12-depth-16
gt-b166-t12-dither-1
gt-b166-t12-dither-4
gt-b166-t12-dither-16
gt-b166-t12-xfbase-1
gt-b166-t12-xfbase-4
gt-b166-t12-xfbase-16
gt-b166-t12-fog-1
gt-b166-t12-fog-4
gt-b166-t12-fog-16
gt-b166-t13-clut16-64
gt-b166-t13-clut16-256
gt-b166-t13-clut16-1024
gt-b166-t13-clut256-64
gt-b166-t13-clut256-256
gt-b166-t13-clut256-1024
gt-b166-t14-copy-ram-64
gt-b166-t14-copy-ram-256
gt-b166-t14-copy-ram-480
gt-b166-t14-copy-vram-64
gt-b166-t14-copy-vram-256
gt-b166-t14-copy-vram-480
gt-b166-t15-twolists-32
gt-b166-s1-sprite-8x8-1024
gt-b166-s1-sprite-8x16-512
gt-b166-s1-sprite-8x32-256
gt-b166-s1-sprite-8x64-128
gt-b166-s1-sprite-8x128-64
gt-b166-s1-sprite-8x256-32
gt-b166-s1-sprite-16x8-512
gt-b166-s1-sprite-16x16-256
gt-b166-s1-sprite-16x32-128
gt-b166-s1-sprite-16x64-64
gt-b166-s1-sprite-16x128-32
gt-b166-s1-sprite-16x256-16
gt-b166-s1-sprite-32x8-256
gt-b166-s1-sprite-32x16-128
gt-b166-s1-sprite-32x32-64
gt-b166-s1-sprite-32x64-32
gt-b166-s1-sprite-32x128-16
gt-b166-s1-sprite-32x256-8
gt-b166-s1-sprite-64x8-128
gt-b166-s1-sprite-64x16-64
gt-b166-s1-sprite-64x32-32
gt-b166-s1-sprite-64x64-16
gt-b166-s1-sprite-64x128-8
gt-b166-s1-sprite-64x256-4
gt-b166-s1-sprite-128x8-64
gt-b166-s1-sprite-128x16-32
gt-b166-s1-sprite-128x32-16
gt-b166-s1-sprite-128x64-8
gt-b166-s1-sprite-128x128-4
gt-b166-s1-sprite-128x256-2
gt-b166-s1-sprite-256x8-32
gt-b166-s1-sprite-256x16-16
gt-b166-s1-sprite-256x32-8
| `vfpu-funnel` | `PSP-VFPU-FUNNEL-001` | `MEASURED` (2026-10-29, `8d0f75ad`; single launch, not in the campaign queue) | #326, two passes, register-only: raw result words of `vfad.p/.t/.q` and `vavg.p/.t/.q` of C000 into S200 over 26 operand sets (summation-order, cancellation, signed-zero, infinity, NaN, denormal, overflow and divide-by-3 cases), under no S prefix and two S prefixes, with VFPU_CC and a changed-word census. 936 result records. |
| `vfpu-sort` | `PSP-VFPU-SORT-001` | `MEASURED` (2026-10-29, `9171f055`; single launch, not in the campaign queue) | #326, two passes, register-only: raw result words of `vsrt1.q`, `vsrt2.q`, `vsrt3.q` and `vsrt4.q` of C000 into C200 over 24 operand sets (ordinary orders, equal values, signed zeros, NaNs against numbers in several lane positions, infinities, denormals, neighbouring floats), under no S prefix and two S prefixes, with VFPU_CC and a changed-word census. 576 result records. |
| `vfpu-forms2` | `PSP-VFPU-FORMS2-001` | `MEASURED` (2026-10-29, `97827132`; single launch, not in the campaign queue) | #326, two passes, register-only: raw result words of `vrnds.s` from two random-unit states, `vrndi`, `vrndf1` and `vrndf2` at .p, .t and .q from eight states, `vf2h.p`/`.q` over 28 operand quads and `vc2i.s` over ten byte patterns, the conversions under no S prefix, negate-all and wzyx with lanes 0 and 2 negated |
gt-b166-s1-sprite-256x64-4
gt-b166-s1-sprite-256x128-2
gt-b166-s1-sprite-256x256-1
gt-b166-s2-triquad-8-2048
gt-b166-s2-triquad-16-512
gt-b166-s2-triquad-32-128
gt-b166-s2-triquad-64-32
gt-b166-s2-triquad-128-8
gt-b166-s2-triquad-256-2
gt-b166-s3-tex-8888-128-1
gt-b166-s3-tex-8888-128-4
gt-b166-s3-tex-8888-128-16
gt-b166-s3-tex-8888-256-1
gt-b166-s3-tex-8888-256-4
gt-b166-s3-tex-8888-256-16
gt-b166-s3-tex-8888s-128-1
gt-b166-s3-tex-8888s-128-4
gt-b166-s3-tex-8888s-128-16
gt-b166-s3-tex-8888s-256-1
gt-b166-s3-tex-8888s-256-4
gt-b166-s3-tex-8888s-256-16
gt-b166-s3-tex-5650-128-1
gt-b166-s3-tex-5650-128-4
gt-b166-s3-tex-5650-128-16
gt-b166-s3-tex-5650-256-1
gt-b166-s3-tex-5650-256-4
gt-b166-s3-tex-5650-256-16
gt-b166-s3-tex-t8-128-1
gt-b166-s3-tex-t8-128-4
gt-b166-s3-tex-t8-128-16
gt-b166-s3-tex-t8-256-1
gt-b166-s3-tex-t8-256-4
gt-b166-s3-tex-t8-256-16
gt-b166-s3-tex-dxt1-128-1
gt-b166-s3-tex-dxt1-128-4
gt-b166-s3-tex-dxt1-128-16
gt-b166-s3-tex-dxt1-256-1
gt-b166-s3-tex-dxt1-256-4
gt-b166-s3-tex-dxt1-256-16
gt-b166-s4-mix-vertex-fill-0
gt-b166-c13-peeks-r0
gt-b166-c13-peeks-r1
gt-b166-c13-peeks-r2
gt-b166-c13-peeks-r3
gt-b166-c13-peeks-r4
gt-b166-c13-peeks-r5
gt-b166-c13-peeks-r6
gt-b166-c13-peeks-r7
gt-b166-c4-signal-r0
gt-b166-c4-signal-r1
gt-b166-c4-signal-r2
gt-b166-c4-signal-r3
gt-b166-c4-signal-r4
gt-b166-c4-signal-r5
gt-b166-c4-signal-r6
gt-b166-c4-signal-r7
gt-b166-c5-busyenq-r0
gt-b166-c5-busyenq-r1
gt-b166-c5-busyenq-r2
gt-b166-c5-busyenq-r3
gt-b166-c5-busyenq-r4
gt-b166-c5-busyenq-r5
gt-b166-c5-busyenq-r6
gt-b166-c5-busyenq-r7
gt-b166-c2-drawsync-r0
gt-b166-c2-drawsync-r1
gt-b166-c2-drawsync-r2
gt-b166-c2-drawsync-r3
gt-b166-c2-drawsync-r4
gt-b166-c2-drawsync-r5
gt-b166-c2-drawsync-r6
gt-b166-c2-drawsync-r7
gt-b166-c6-listsync-r0
gt-b166-c6-listsync-r1
gt-b166-c6-listsync-r2
gt-b166-c6-listsync-r3
gt-b166-c6-listsync-r4
gt-b166-c6-listsync-r5
gt-b166-c6-listsync-r6
gt-b166-c6-listsync-r7
gt-gu-teardown
gt-done
ge-timing-done
```

### VFPU prefixes pspautotests records

Not a run of this project's probes, so no evidence id: the `.expected` files of pspautotests `49ed32cd`
`tests/cpu/vfpu`, recorded on a PSP (issue #5706). `check_pspautotests_prefixes` in
`tests/native/vfpu_interp_selftest.c` pins their rows, and both lanes share the rules in `src/rt/recomp.h`.
S, T and D are the words `vpfxs`, `vpfxt` and `vpfxd` leave pending.

| Form | Rule the rows fix | Rows |
| --- | --- | --- |
| `vrcp`, `vrsq`, `vsin`, `vcos`, `vexp2`, `vlog2`, `vsqrt`, `vasin`, `vnrcp`, `vnsin`, `vrexp2`, `vdiv` | A prefix acts on the last lane only, by the fields of lane 0, as on `.s` | `prefix_sat`, `prefix_consume` |
| `vadd.s/.p/.t` and the last lane above | A swizzle that names a lane past the width writes +0 | `prefix_ctrl`, `prefix_sat` |
| `vscl` | T applies, but its swizzle is the scalar's own row, a constant's index too (the rows have a scalar in row 0) | `prefix_consume`, `prefixes` |
| `vcrs.t` | The S swizzle is ignored and the negate applies | `prefix_consume` |
| `vneg`, `vabs` | A negated lane stays negated; `vabs` takes the absolute value under the negate | `prefix_consume` |
| `vone`, `vidt` | The S negate applies to the constant | `prefix_consume` |
| `vsat1` | Its own [-1:1] replaces the D saturation | `prefix_consume` |
| `vbfy1` | T applies under the form's own swizzle | `prefix_consume` |
| `vdot`, `vhdp`, `vfad`, `vavg` | A constant pair in a lane past the width joins the sum; `vfad` and `vavg` keep T's abs bits and take D | `prefix_lanes`, `prefix_consume` |
| `vuc2i.s`, `vc2i.s`, `vus2i`, `vs2i`, `vh2f`, `vf2h` | S acts on the raw word, T changes nothing, D saturates each result word as a float | `prefix_unpack`, `prefix_consume` |

Three rules without a prefix come from the same files. With the angle in a destination register, `vrot.p`, `vrot.t`
and `vrot.q` write the sine and zero lanes first and take the cosine of what that register then holds (`vrot`).
This order is inferred for `.s`. When the destination of `vcrsp.t` overlaps S, it writes z, then y, then x, each
reading S as it is by then (`overlap_vcrsp`). A product below the smallest normal is a zero of its sign even where
rounding would reach the smallest normal (`fcr31`).

`PSP-VFPU-PREFIX-002` (69 forms, most at `.q`) and `PSP-VFPU-PREFIX-003` (64 more, the pair, triple and matrix
widths) fix the rules of the other forms; `check_vfpu_prefix_forms_measured` holds their rows as digests. What no row
covers is refused, or extended by a rule and listed here.

Refused by name in both lanes. These need a PSP read:

- a prefix on the second encoding of `vmscl`;
- a prefix on a size no assembler writes: `vmmov.s`, `vmscl.s`, and a transform of a size other than its own two;
- an integer unpack or a pair pack whose S swizzle leaves the width (it replays an earlier word of the prefix unit).

What a prefix does on `vmscl` or `vmmov` whose destination holds a lane of the source or the scalar is recorded in
`PSP-VFPU-PREFIX-004` ([VFPU prefix forms](#vfpu-prefix-forms)).

[Case 309](#vfpu-overlap-and-branch-timing-326) records the narrow prefix and overlap cells listed there.
The following cases still rely on inference.

- positive zero under negate at widths recorded only by pspautotests, except for `vadd` and `vneg.t`, and
  untested conditional move widths and selectors;
- `vabs.q` of a constant;
- the write order for other last-lane functions and, under a prefix, for `vmmul.p`, `vmmul.t`, `vtfm2.p`,
  `vtfm3.t`, `vmscl.p`, `vmscl.t` and `vmmov.p`;
- the same order in `vmmul`, `vmscl` and `vmmov` with a transposed destination: every recorded one that lies over an
  operand has a plain one.

A constant in T of `vscl`, or of the last column of `vmscl`, is the one that the scalar's own row selects, also with the
scalar in rows 1 to 3. `PSP-VFPU-PREFIX-004` measured that, and PPSSPP does the same (hrydgard/ppsspp
`bbdc8a8f9847ba777056e8f11f9406cc1c8e18c0`, `Int_VScl` and `Int_Vmscl`).

PPSSPP `e454d4986d547aa8d6ac6a52cd858a0d49ff00c9` is no second source for these recorded cells, where it gives another
result: a lane past the width in `vneg` (-0), a `vcmov` lane where only the operand it does not take is past the width
(it takes the other one), a negate on `y` of T in `vdet` (it cancels the form's own), an infinity facing a lane past
the width in `vdet`, `vtfm` and `vhtfm` (a NaN), and `vcrsp.t` or `vqmul.q` onto an operand (all operands read first).

### VFPU prefix forms

`PSP-VFPU-PREFIX-002` (PSP-3000, boot 455, 2026-12-27, `087a794175ad`, case `vfpu-prefix-forms`, #326 and #5706) measured
69 forms, each without a prefix over three operand sets (row `n`) and under eight `vpfxs`, eight
`vpfxt` and eight `vpfxd` or combined words over two of them (rows `s0` to `d1`).
`check_vfpu_prefix_forms_measured` in `tests/native/vfpu_interp_selftest.c` lists the exact words and row digests.
The digests omit the `stop_s` and `stop_d` cells where a swizzle outside the width replays an earlier prefix-unit
word. Both execution paths refuse those cells.

```text
prefixes-st prefixes-d operands-float operands-compare operands-word
vsgn-q-n vsgn-q-s0 vsgn-q-s1 vsgn-q-t0 vsgn-q-t1 vsgn-q-d0 vsgn-q-d1
vbfy1-p-n vbfy1-p-s0 vbfy1-p-s1 vbfy1-p-t0 vbfy1-p-t1 vbfy1-p-d0 vbfy1-p-d1
vbfy1-q-n vbfy1-q-s0 vbfy1-q-s1 vbfy1-q-t0 vbfy1-q-t1 vbfy1-q-d0 vbfy1-q-d1
vbfy2-q-n vbfy2-q-s0 vbfy2-q-s1 vbfy2-q-t0 vbfy2-q-t1 vbfy2-q-d0 vbfy2-q-d1
vsrt1-q-n vsrt1-q-s0 vsrt1-q-s1 vsrt1-q-t0 vsrt1-q-t1 vsrt1-q-d0 vsrt1-q-d1
vsrt2-q-n vsrt2-q-s0 vsrt2-q-s1 vsrt2-q-t0 vsrt2-q-t1 vsrt2-q-d0 vsrt2-q-d1
vsrt3-q-n vsrt3-q-s0 vsrt3-q-s1 vsrt3-q-t0 vsrt3-q-t1 vsrt3-q-d0 vsrt3-q-d1
vsrt4-q-n vsrt4-q-s0 vsrt4-q-s1 vsrt4-q-t0 vsrt4-q-t1 vsrt4-q-d0 vsrt4-q-d1
vfad-p-n vfad-p-s0 vfad-p-s1 vfad-p-t0 vfad-p-t1 vfad-p-d0 vfad-p-d1
vfad-t-n vfad-t-s0 vfad-t-s1 vfad-t-t0 vfad-t-t1 vfad-t-d0 vfad-t-d1
vfad-q-n vfad-q-s0 vfad-q-s1 vfad-q-t0 vfad-q-t1 vfad-q-d0 vfad-q-d1
vavg-p-n vavg-p-s0 vavg-p-s1 vavg-p-t0 vavg-p-t1 vavg-p-d0 vavg-p-d1
vavg-t-n vavg-t-s0 vavg-t-s1 vavg-t-t0 vavg-t-t1 vavg-t-d0 vavg-t-d1
vavg-q-n vavg-q-s0 vavg-q-s1 vavg-q-t0 vavg-q-t1 vavg-q-d0 vavg-q-d1
vocp-p-n vocp-p-s0 vocp-p-s1 vocp-p-t0 vocp-p-t1 vocp-p-d0 vocp-p-d1
vocp-q-n vocp-q-s0 vocp-q-s1 vocp-q-t0 vocp-q-t1 vocp-q-d0 vocp-q-d1
vsocp-s-n vsocp-s-s0 vsocp-s-s1 vsocp-s-t0 vsocp-s-t1 vsocp-s-d0 vsocp-s-d1
vsocp-p-n vsocp-p-s0 vsocp-p-s1 vsocp-p-t0 vsocp-p-t1 vsocp-p-d0 vsocp-p-d1
vwbn-s-n vwbn-s-s0 vwbn-s-s1 vwbn-s-t0 vwbn-s-t1 vwbn-s-d0 vwbn-s-d1
vrcp-q-n vrcp-q-s0 vrcp-q-s1 vrcp-q-t0 vrcp-q-t1 vrcp-q-d0 vrcp-q-d1
vnrcp-q-n vnrcp-q-s0 vnrcp-q-s1 vnrcp-q-t0 vnrcp-q-t1 vnrcp-q-d0 vnrcp-q-d1
vrexp2-q-n vrexp2-q-s0 vrexp2-q-s1 vrexp2-q-t0 vrexp2-q-t1 vrexp2-q-d0 vrexp2-q-d1
vf2h-p-n vf2h-p-s0 vf2h-p-s1 vf2h-p-t0 vf2h-p-t1 vf2h-p-d0 vf2h-p-d1
vf2h-q-n vf2h-q-s0 vf2h-q-s1 vf2h-q-t0 vf2h-q-t1 vf2h-q-d0 vf2h-q-d1
vf2iz-q-n vf2iz-q-s0 vf2iz-q-s1 vf2iz-q-t0 vf2iz-q-t1 vf2iz-q-d0 vf2iz-q-d1
vdet-p-n vdet-p-s0 vdet-p-s1 vdet-p-t0 vdet-p-t1 vdet-p-d0 vdet-p-d1
vsbn-s-n vsbn-s-s0 vsbn-s-s1 vsbn-s-t0 vsbn-s-t1 vsbn-s-d0 vsbn-s-d1
vcrs-t-n vcrs-t-s0 vcrs-t-s1 vcrs-t-t0 vcrs-t-t1 vcrs-t-d0 vcrs-t-d1
vhdp-q-n vhdp-q-s0 vhdp-q-s1 vhdp-q-t0 vhdp-q-t1 vhdp-q-d0 vhdp-q-d1
vscl-q-n vscl-q-s0 vscl-q-s1 vscl-q-t0 vscl-q-t1 vscl-q-d0 vscl-q-d1
vdiv-q-n vdiv-q-s0 vdiv-q-s1 vdiv-q-t0 vdiv-q-t1 vdiv-q-d0 vdiv-q-d1
vcmovt-q-1-n vcmovt-q-1-s0 vcmovt-q-1-s1 vcmovt-q-1-t0 vcmovt-q-1-t1 vcmovt-q-1-d0 vcmovt-q-1-d1
vcmovt-q-6-n vcmovt-q-6-s0 vcmovt-q-6-s1 vcmovt-q-6-t0 vcmovt-q-6-t1 vcmovt-q-6-d0 vcmovt-q-6-d1
vqmul-q-n vqmul-q-s0 vqmul-q-s1 vqmul-q-t0 vqmul-q-t1 vqmul-q-d0 vqmul-q-d1
vcrsp-t-n vcrsp-t-s0 vcrsp-t-s1 vcrsp-t-t0 vcrsp-t-t1 vcrsp-t-d0 vcrsp-t-d1
vrot-q-n vrot-q-s0 vrot-q-s1 vrot-q-t0 vrot-q-t1 vrot-q-d0 vrot-q-d1
vtfm4-q-n vtfm4-q-s0 vtfm4-q-s1 vtfm4-q-t0 vtfm4-q-t1 vtfm4-q-d0 vtfm4-q-d1
vhtfm4-q-n vhtfm4-q-s0 vhtfm4-q-s1 vhtfm4-q-t0 vhtfm4-q-t1 vhtfm4-q-d0 vhtfm4-q-d1
vsge-q-n vsge-q-s0 vsge-q-s1 vsge-q-t0 vsge-q-t1 vsge-q-d0 vsge-q-d1
vslt-q-n vslt-q-s0 vslt-q-s1 vslt-q-t0 vslt-q-t1 vslt-q-d0 vslt-q-d1
vscmp-q-n vscmp-q-s0 vscmp-q-s1 vscmp-q-t0 vscmp-q-t1 vscmp-q-d0 vscmp-q-d1
vt4444-q-n vt4444-q-s0 vt4444-q-s1 vt4444-q-t0 vt4444-q-t1 vt4444-q-d0 vt4444-q-d1
vt5551-q-n vt5551-q-s0 vt5551-q-s1 vt5551-q-t0 vt5551-q-t1 vt5551-q-d0 vt5551-q-d1
vt5650-q-n vt5650-q-s0 vt5650-q-s1 vt5650-q-t0 vt5650-q-t1 vt5650-q-d0 vt5650-q-d1
vh2f-s-n vh2f-s-s0 vh2f-s-s1 vh2f-s-t0 vh2f-s-t1 vh2f-s-d0 vh2f-s-d1
vh2f-p-n vh2f-p-s0 vh2f-p-s1 vh2f-p-t0 vh2f-p-t1 vh2f-p-d0 vh2f-p-d1
vc2i-s-n vc2i-s-s0 vc2i-s-s1 vc2i-s-t0 vc2i-s-t1 vc2i-s-d0 vc2i-s-d1
vuc2i-s-n vuc2i-s-s0 vuc2i-s-s1 vuc2i-s-t0 vuc2i-s-t1 vuc2i-s-d0 vuc2i-s-d1
vus2i-s-n vus2i-s-s0 vus2i-s-s1 vus2i-s-t0 vus2i-s-t1 vus2i-s-d0 vus2i-s-d1
vus2i-p-n vus2i-p-s0 vus2i-p-s1 vus2i-p-t0 vus2i-p-t1 vus2i-p-d0 vus2i-p-d1
vs2i-s-n vs2i-s-s0 vs2i-s-s1 vs2i-s-t0 vs2i-s-t1 vs2i-s-d0 vs2i-s-d1
vs2i-p-n vs2i-p-s0 vs2i-p-s1 vs2i-p-t0 vs2i-p-t1 vs2i-p-d0 vs2i-p-d1
vi2uc-q-n vi2uc-q-s0 vi2uc-q-s1 vi2uc-q-t0 vi2uc-q-t1 vi2uc-q-d0 vi2uc-q-d1
vi2c-q-n vi2c-q-s0 vi2c-q-s1 vi2c-q-t0 vi2c-q-t1 vi2c-q-d0 vi2c-q-d1
vi2us-p-n vi2us-p-s0 vi2us-p-s1 vi2us-p-t0 vi2us-p-t1 vi2us-p-d0 vi2us-p-d1
vi2us-q-n vi2us-q-s0 vi2us-q-s1 vi2us-q-t0 vi2us-q-t1 vi2us-q-d0 vi2us-q-d1
vi2s-p-n vi2s-p-s0 vi2s-p-s1 vi2s-p-t0 vi2s-p-t1 vi2s-p-d0 vi2s-p-d1
vi2s-q-n vi2s-q-s0 vi2s-q-s1 vi2s-q-t0 vi2s-q-t1 vi2s-q-d0 vi2s-q-d1
vi2f-q-n vi2f-q-s0 vi2f-q-s1 vi2f-q-t0 vi2f-q-t1 vi2f-q-d0 vi2f-q-d1
vrndi-s-n vrndi-s-s0 vrndi-s-s1 vrndi-s-t0 vrndi-s-t1 vrndi-s-d0 vrndi-s-d1
vrndi-q-n vrndi-q-s0 vrndi-q-s1 vrndi-q-t0 vrndi-q-t1 vrndi-q-d0 vrndi-q-d1
vrndf1-s-n vrndf1-s-s0 vrndf1-s-s1 vrndf1-s-t0 vrndf1-s-t1 vrndf1-s-d0 vrndf1-s-d1
vrndf1-q-n vrndf1-q-s0 vrndf1-q-s1 vrndf1-q-t0 vrndf1-q-t1 vrndf1-q-d0 vrndf1-q-d1
vrndf2-q-n vrndf2-q-s0 vrndf2-q-s1 vrndf2-q-t0 vrndf2-q-t1 vrndf2-q-d0 vrndf2-q-d1
vrnds-s-n vrnds-s-s0 vrnds-s-s1 vrnds-s-t0 vrnds-s-t1 vrnds-s-d0 vrnds-s-d1
vmmov-q-n vmmov-q-s0 vmmov-q-s1 vmmov-q-t0 vmmov-q-t1 vmmov-q-d0 vmmov-q-d1
vmidt-q-n vmidt-q-s0 vmidt-q-s1 vmidt-q-t0 vmidt-q-t1 vmidt-q-d0 vmidt-q-d1
vmscl-q-n vmscl-q-s0 vmscl-q-s1 vmscl-q-t0 vmscl-q-t1 vmscl-q-d0 vmscl-q-d1
vmmul-q-n vmmul-q-s0 vmmul-q-s1 vmmul-q-t0 vmmul-q-t1 vmmul-q-d0 vmmul-q-d1
vfpu-prefix-forms-done
```

`PSP-VFPU-PREFIX-003` (PSP-3000, boot 463, 2026-12-28 UTC, case `vfpu-prefix-widths`, the same issues) measured 66 more
words the same way: the pair, triple and matrix widths of these forms, the forms with no earlier record under a
prefix, and `vcrsp.t` and `vqmul.q` written over an operand. The same test holds the rows of 64 of them. The rules of
the other two, `vsbz.s` and `vlgb.s`, come from `PSP-VFPU-PREFIX-004`.

```text
prefixes-st prefixes-d operands-float operands-compare operands-word
vdiv-t-n vdiv-t-s0 vdiv-t-s1 vdiv-t-t0 vdiv-t-t1 vdiv-t-d0 vdiv-t-d1
vscl-t-n vscl-t-s0 vscl-t-s1 vscl-t-t0 vscl-t-t1 vscl-t-d0 vscl-t-d1
vhdp-p-n vhdp-p-s0 vhdp-p-s1 vhdp-p-t0 vhdp-p-t1 vhdp-p-d0 vhdp-p-d1
vhdp-t-n vhdp-t-s0 vhdp-t-s1 vhdp-t-t0 vhdp-t-t1 vhdp-t-d0 vhdp-t-d1
vdet-t-n vdet-t-s0 vdet-t-s1 vdet-t-t0 vdet-t-t1 vdet-t-d0 vdet-t-d1
vdet-q-n vdet-q-s0 vdet-q-s1 vdet-q-t0 vdet-q-t1 vdet-q-d0 vdet-q-d1
vdot-p-n vdot-p-s0 vdot-p-s1 vdot-p-t0 vdot-p-t1 vdot-p-d0 vdot-p-d1
vdot-t-n vdot-t-s0 vdot-t-s1 vdot-t-t0 vdot-t-t1 vdot-t-d0 vdot-t-d1
vsge-t-n vsge-t-s0 vsge-t-s1 vsge-t-t0 vsge-t-t1 vsge-t-d0 vsge-t-d1
vslt-t-n vslt-t-s0 vslt-t-s1 vslt-t-t0 vslt-t-t1 vslt-t-d0 vslt-t-d1
vscmp-t-n vscmp-t-s0 vscmp-t-s1 vscmp-t-t0 vscmp-t-t1 vscmp-t-d0 vscmp-t-d1
vmin-t-n vmin-t-s0 vmin-t-s1 vmin-t-t0 vmin-t-t1 vmin-t-d0 vmin-t-d1
vmax-t-n vmax-t-s0 vmax-t-s1 vmax-t-t0 vmax-t-t1 vmax-t-d0 vmax-t-d1
vsbn-s-word-n vsbn-s-word-s0 vsbn-s-word-s1 vsbn-s-word-t0 vsbn-s-word-t1 vsbn-s-word-d0 vsbn-s-word-d1
vmov-t-n vmov-t-s0 vmov-t-s1 vmov-t-t0 vmov-t-t1 vmov-t-d0 vmov-t-d1
vabs-t-n vabs-t-s0 vabs-t-s1 vabs-t-t0 vabs-t-t1 vabs-t-d0 vabs-t-d1
vneg-t-n vneg-t-s0 vneg-t-s1 vneg-t-t0 vneg-t-t1 vneg-t-d0 vneg-t-d1
vsat0-t-n vsat0-t-s0 vsat0-t-s1 vsat0-t-t0 vsat0-t-t1 vsat0-t-d0 vsat0-t-d1
vsat1-t-n vsat1-t-s0 vsat1-t-s1 vsat1-t-t0 vsat1-t-t1 vsat1-t-d0 vsat1-t-d1
vidt-p-n vidt-p-s0 vidt-p-s1 vidt-p-t0 vidt-p-t1 vidt-p-d0 vidt-p-d1
vidt-q-n vidt-q-s0 vidt-q-s1 vidt-q-t0 vidt-q-t1 vidt-q-d0 vidt-q-d1
vzero-q-n vzero-q-s0 vzero-q-s1 vzero-q-t0 vzero-q-t1 vzero-q-d0 vzero-q-d1
vone-q-n vone-q-s0 vone-q-s1 vone-q-t0 vone-q-t1 vone-q-d0 vone-q-d1
vrcp-p-n vrcp-p-s0 vrcp-p-s1 vrcp-p-t0 vrcp-p-t1 vrcp-p-d0 vrcp-p-d1
vrcp-t-n vrcp-t-s0 vrcp-t-s1 vrcp-t-t0 vrcp-t-t1 vrcp-t-d0 vrcp-t-d1
vnrcp-t-n vnrcp-t-s0 vnrcp-t-s1 vnrcp-t-t0 vnrcp-t-t1 vnrcp-t-d0 vnrcp-t-d1
vnsin-q-n vnsin-q-s0 vnsin-q-s1 vnsin-q-t0 vnsin-q-t1 vnsin-q-d0 vnsin-q-d1
vrexp2-t-n vrexp2-t-s0 vrexp2-t-s1 vrexp2-t-t0 vrexp2-t-t1 vrexp2-t-d0 vrexp2-t-d1
vsgn-p-n vsgn-p-s0 vsgn-p-s1 vsgn-p-t0 vsgn-p-t1 vsgn-p-d0 vsgn-p-d1
vsgn-t-n vsgn-t-s0 vsgn-t-s1 vsgn-t-t0 vsgn-t-t1 vsgn-t-d0 vsgn-t-d1
vocp-t-n vocp-t-s0 vocp-t-s1 vocp-t-t0 vocp-t-t1 vocp-t-d0 vocp-t-d1
vf2iz-t-n vf2iz-t-s0 vf2iz-t-s1 vf2iz-t-t0 vf2iz-t-t1 vf2iz-t-d0 vf2iz-t-d1
vi2f-t-n vi2f-t-s0 vi2f-t-s1 vi2f-t-t0 vi2f-t-t1 vi2f-t-d0 vi2f-t-d1
vcmovt-t-1-n vcmovt-t-1-s0 vcmovt-t-1-s1 vcmovt-t-1-t0 vcmovt-t-1-t1 vcmovt-t-1-d0 vcmovt-t-1-d1
vcmovt-t-6-n vcmovt-t-6-s0 vcmovt-t-6-s1 vcmovt-t-6-t0 vcmovt-t-6-t1 vcmovt-t-6-d0 vcmovt-t-6-d1
vrndi-p-n vrndi-p-s0 vrndi-p-s1 vrndi-p-t0 vrndi-p-t1 vrndi-p-d0 vrndi-p-d1
vrndi-t-n vrndi-t-s0 vrndi-t-s1 vrndi-t-t0 vrndi-t-t1 vrndi-t-d0 vrndi-t-d1
vrndf1-p-n vrndf1-p-s0 vrndf1-p-s1 vrndf1-p-t0 vrndf1-p-t1 vrndf1-p-d0 vrndf1-p-d1
vrndf1-t-n vrndf1-t-s0 vrndf1-t-s1 vrndf1-t-t0 vrndf1-t-t1 vrndf1-t-d0 vrndf1-t-d1
vrndf2-s-n vrndf2-s-s0 vrndf2-s-s1 vrndf2-s-t0 vrndf2-s-t1 vrndf2-s-d0 vrndf2-s-d1
vsbz-s-n vsbz-s-s0 vsbz-s-s1 vsbz-s-t0 vsbz-s-t1 vsbz-s-d0 vsbz-s-d1
vlgb-s-n vlgb-s-s0 vlgb-s-s1 vlgb-s-t0 vlgb-s-t1 vlgb-s-d0 vlgb-s-d1
vcst-t-n vcst-t-s0 vcst-t-s1 vcst-t-t0 vcst-t-t1 vcst-t-d0 vcst-t-d1
vcst-q-n vcst-q-s0 vcst-q-s1 vcst-q-t0 vcst-q-t1 vcst-q-d0 vcst-q-d1
vrot-p-n vrot-p-s0 vrot-p-s1 vrot-p-t0 vrot-p-t1 vrot-p-d0 vrot-p-d1
vrot-t-n vrot-t-s0 vrot-t-s1 vrot-t-t0 vrot-t-t1 vrot-t-d0 vrot-t-d1
vtfm2-p-n vtfm2-p-s0 vtfm2-p-s1 vtfm2-p-t0 vtfm2-p-t1 vtfm2-p-d0 vtfm2-p-d1
vhtfm2-p-n vhtfm2-p-s0 vhtfm2-p-s1 vhtfm2-p-t0 vhtfm2-p-t1 vhtfm2-p-d0 vhtfm2-p-d1
vtfm3-t-n vtfm3-t-s0 vtfm3-t-s1 vtfm3-t-t0 vtfm3-t-t1 vtfm3-t-d0 vtfm3-t-d1
vhtfm3-t-n vhtfm3-t-s0 vhtfm3-t-s1 vhtfm3-t-t0 vhtfm3-t-t1 vhtfm3-t-d0 vhtfm3-t-d1
vcrsp-t-ds-n vcrsp-t-ds-s0 vcrsp-t-ds-s1 vcrsp-t-ds-t0 vcrsp-t-ds-t1 vcrsp-t-ds-d0 vcrsp-t-ds-d1
vcrsp-t-dt-n vcrsp-t-dt-s0 vcrsp-t-dt-s1 vcrsp-t-dt-t0 vcrsp-t-dt-t1 vcrsp-t-dt-d0 vcrsp-t-dt-d1
vqmul-q-ds-n vqmul-q-ds-s0 vqmul-q-ds-s1 vqmul-q-ds-t0 vqmul-q-ds-t1 vqmul-q-ds-d0 vqmul-q-ds-d1
vqmul-q-dt-n vqmul-q-dt-s0 vqmul-q-dt-s1 vqmul-q-dt-t0 vqmul-q-dt-t1 vqmul-q-dt-d0 vqmul-q-dt-d1
vmmov-p-n vmmov-p-s0 vmmov-p-s1 vmmov-p-t0 vmmov-p-t1 vmmov-p-d0 vmmov-p-d1
vmmov-t-n vmmov-t-s0 vmmov-t-s1 vmmov-t-t0 vmmov-t-t1 vmmov-t-d0 vmmov-t-d1
vmidt-p-n vmidt-p-s0 vmidt-p-s1 vmidt-p-t0 vmidt-p-t1 vmidt-p-d0 vmidt-p-d1
vmidt-t-n vmidt-t-s0 vmidt-t-s1 vmidt-t-t0 vmidt-t-t1 vmidt-t-d0 vmidt-t-d1
vmzero-t-n vmzero-t-s0 vmzero-t-s1 vmzero-t-t0 vmzero-t-t1 vmzero-t-d0 vmzero-t-d1
vmzero-q-n vmzero-q-s0 vmzero-q-s1 vmzero-q-t0 vmzero-q-t1 vmzero-q-d0 vmzero-q-d1
vmone-p-n vmone-p-s0 vmone-p-s1 vmone-p-t0 vmone-p-t1 vmone-p-d0 vmone-p-d1
vmone-q-n vmone-q-s0 vmone-q-s1 vmone-q-t0 vmone-q-t1 vmone-q-d0 vmone-q-d1
vmscl-p-n vmscl-p-s0 vmscl-p-s1 vmscl-p-t0 vmscl-p-t1 vmscl-p-d0 vmscl-p-d1
vmscl-t-n vmscl-t-s0 vmscl-t-s1 vmscl-t-t0 vmscl-t-t1 vmscl-t-d0 vmscl-t-d1
vmmul-p-n vmmul-p-s0 vmmul-p-s1 vmmul-p-t0 vmmul-p-t1 vmmul-p-d0 vmmul-p-d1
vmmul-t-n vmmul-t-s0 vmmul-t-s1 vmmul-t-t0 vmmul-t-t1 vmmul-t-d0 vmmul-t-d1
vfpu-prefix-widths-done
```

`PSP-VFPU-PREFIX-004` (PSP-3000, 2026-12-29 UTC, boot 504, probe case `vfpu-prefix-rest`, issue #326) asked for the cells
that the lists in "VFPU prefixes pspautotests records" had left open: 48 forms the same way, `vcmp` at every width with
all its 16 conditions, and `vsbz.s` and `vlgb.s` over 32 words. The rows `-m` hold the whole matrix.

- **`vcmp`** compares a lane, of all four at every width, when both operands come from inside the width or from a
  constant. Only those lanes' condition bits are written, and the any and all bits go over them. With no such lane
  `VFPU_CC` stays as it was.
- **A destination that lies over an operand.** In these forms a PSP works from the last step to the first. It writes each
  result before the next step reads, and the first step uses the prefixes up. The rows have `vrcp.q`, `vdiv.q` and
  `vtfm4.q`, lane by lane; `vmmul.q`, the last lane of every column first, from the last column to the first; and
  `vmscl.q`, `vmmov.t` and `vmmov.q`, column by column. Not every form does this: the cells of issue #40 have `vcrs.t`,
  which reads both operands before it writes.
- **`vsbz.s`** leaves zeros, denormals and NaNs as they are. Every other word, an infinity too, gives `0x3F800000` with
  the word's mantissa, without its sign.
- **`vlgb.s`** gives the exponent less 127 as a float: -infinity for a zero or a denormal, an infinity as it is, and for
  a NaN its sign, `0x7F800000` and the lowest seven bits of its mantissa in bits 16 to 22.

The 91 cells of issue #40, without a prefix, follow the same orders: `vmmul.p`, `.t` and `.q`, `vtfm2.p`, `vtfm3.t`,
`vtfm4.q`, `vmscl.p`, `.t` and `.q`, and `vmmov.p` and `.t`. Only they show that `vmmul` goes by lanes and not by
columns; the rows here fit both.

The other cells confirm what had been extended by a rule, the constant in T of `vscl` and `vmscl` too. The interpreter
and the generated code follow all of these rules.

```text
prefixes-st prefixes-d operands-float operands-compare operands-word
values vsbz-s-values vlgb-s-values
vcmp-s-n vcmp-s-s0 vcmp-s-s1 vcmp-s-t0 vcmp-s-t1 vcmp-s-d0 vcmp-s-d1
vcmp-p-n vcmp-p-s0 vcmp-p-s1 vcmp-p-t0 vcmp-p-t1 vcmp-p-d0 vcmp-p-d1
vcmp-t-n vcmp-t-s0 vcmp-t-s1 vcmp-t-t0 vcmp-t-t1 vcmp-t-d0 vcmp-t-d1
vcmp-q-n vcmp-q-s0 vcmp-q-s1 vcmp-q-t0 vcmp-q-t1 vcmp-q-d0 vcmp-q-d1
vsub-p-n vsub-p-s0 vsub-p-s1 vsub-p-t0 vsub-p-t1 vsub-p-d0 vsub-p-d1
vmul-t-n vmul-t-s0 vmul-t-s1 vmul-t-t0 vmul-t-t1 vmul-t-d0 vmul-t-d1
vscl-p-n vscl-p-s0 vscl-p-s1 vscl-p-t0 vscl-p-t1 vscl-p-d0 vscl-p-d1
vmov-p-n vmov-p-s0 vmov-p-s1 vmov-p-t0 vmov-p-t1 vmov-p-d0 vmov-p-d1
vneg-s-n vneg-s-s0 vneg-s-s1 vneg-s-t0 vneg-s-t1 vneg-s-d0 vneg-s-d1
vneg-p-n vneg-p-s0 vneg-p-s1 vneg-p-t0 vneg-p-t1 vneg-p-d0 vneg-p-d1
vabs-s-n vabs-s-s0 vabs-s-s1 vabs-s-t0 vabs-s-t1 vabs-s-d0 vabs-s-d1
vabs-p-n vabs-p-s0 vabs-p-s1 vabs-p-t0 vabs-p-t1 vabs-p-d0 vabs-p-d1
vsat1-p-n vsat1-p-s0 vsat1-p-s1 vsat1-p-t0 vsat1-p-t1 vsat1-p-d0 vsat1-p-d1
vmax-s-n vmax-s-s0 vmax-s-s1 vmax-s-t0 vmax-s-t1 vmax-s-d0 vmax-s-d1
vmin-p-n vmin-p-s0 vmin-p-s1 vmin-p-t0 vmin-p-t1 vmin-p-d0 vmin-p-d1
vsge-s-n vsge-s-s0 vsge-s-s1 vsge-s-t0 vsge-s-t1 vsge-s-d0 vsge-s-d1
vsge-p-n vsge-p-s0 vsge-p-s1 vsge-p-t0 vsge-p-t1 vsge-p-d0 vsge-p-d1
vslt-p-n vslt-p-s0 vslt-p-s1 vslt-p-t0 vslt-p-t1 vslt-p-d0 vslt-p-d1
vscmp-s-n vscmp-s-s0 vscmp-s-s1 vscmp-s-t0 vscmp-s-t1 vscmp-s-d0 vscmp-s-d1
vcmovt-s-0-n vcmovt-s-0-s0 vcmovt-s-0-s1 vcmovt-s-0-t0 vcmovt-s-0-t1 vcmovt-s-0-d0 vcmovt-s-0-d1
vcmovt-s-1-n vcmovt-s-1-s0 vcmovt-s-1-s1 vcmovt-s-1-t0 vcmovt-s-1-t1 vcmovt-s-1-d0 vcmovt-s-1-d1
vcmovt-p-6-n vcmovt-p-6-s0 vcmovt-p-6-s1 vcmovt-p-6-t0 vcmovt-p-6-t1 vcmovt-p-6-d0 vcmovt-p-6-d1
vcmovt-t-0-n vcmovt-t-0-s0 vcmovt-t-0-s1 vcmovt-t-0-t0 vcmovt-t-0-t1 vcmovt-t-0-d0 vcmovt-t-0-d1
vcmovf-t-1-n vcmovf-t-1-s0 vcmovf-t-1-s1 vcmovf-t-1-t0 vcmovf-t-1-t1 vcmovf-t-1-d0 vcmovf-t-1-d1
vcmovf-t-6-n vcmovf-t-6-s0 vcmovf-t-6-s1 vcmovf-t-6-t0 vcmovf-t-6-t1 vcmovf-t-6-d0 vcmovf-t-6-d1
vtfm2-p-n vtfm2-p-s0 vtfm2-p-s1 vtfm2-p-t0 vtfm2-p-t1 vtfm2-p-d0 vtfm2-p-d1
vhtfm2-p-n vhtfm2-p-s0 vhtfm2-p-s1 vhtfm2-p-t0 vhtfm2-p-t1 vhtfm2-p-d0 vhtfm2-p-d1
vtfm3-t-n vtfm3-t-s0 vtfm3-t-s1 vtfm3-t-t0 vtfm3-t-t1 vtfm3-t-d0 vtfm3-t-d1
vhtfm3-t-n vhtfm3-t-s0 vhtfm3-t-s1 vhtfm3-t-t0 vhtfm3-t-t1 vhtfm3-t-d0 vhtfm3-t-d1
vscl-t-r1-n vscl-t-r1-s0 vscl-t-r1-s1 vscl-t-r1-t0 vscl-t-r1-t1 vscl-t-r1-d0 vscl-t-r1-d1
vscl-q-r1-n vscl-q-r1-s0 vscl-q-r1-s1 vscl-q-r1-t0 vscl-q-r1-t1 vscl-q-r1-d0 vscl-q-r1-d1
vscl-q-r2-n vscl-q-r2-s0 vscl-q-r2-s1 vscl-q-r2-t0 vscl-q-r2-t1 vscl-q-r2-d0 vscl-q-r2-d1
vscl-q-r3-n vscl-q-r3-s0 vscl-q-r3-s1 vscl-q-r3-t0 vscl-q-r3-t1 vscl-q-r3-d0 vscl-q-r3-d1
vrcp-q-03-n vrcp-q-03-s0 vrcp-q-03-s1 vrcp-q-03-t0 vrcp-q-03-t1 vrcp-q-03-d0 vrcp-q-03-d1
vrcp-q-30-n vrcp-q-30-s0 vrcp-q-30-s1 vrcp-q-30-t0 vrcp-q-30-t1 vrcp-q-30-d0 vrcp-q-30-d1
vdiv-q-s03-n vdiv-q-s03-s0 vdiv-q-s03-s1 vdiv-q-s03-t0 vdiv-q-s03-t1 vdiv-q-s03-d0 vdiv-q-s03-d1
vdiv-q-s30-n vdiv-q-s30-s0 vdiv-q-s30-s1 vdiv-q-s30-t0 vdiv-q-s30-t1 vdiv-q-s30-d0 vdiv-q-s30-d1
vdiv-q-t03-n vdiv-q-t03-s0 vdiv-q-t03-s1 vdiv-q-t03-t0 vdiv-q-t03-t1 vdiv-q-t03-d0 vdiv-q-t03-d1
vqmul-q-s03-n vqmul-q-s03-s0 vqmul-q-s03-s1 vqmul-q-s03-t0 vqmul-q-s03-t1 vqmul-q-s03-d0 vqmul-q-s03-d1
vcrsp-t-t02-n vcrsp-t-t02-s0 vcrsp-t-t02-s1 vcrsp-t-t02-t0 vcrsp-t-t02-t1 vcrsp-t-t02-d0 vcrsp-t-t02-d1
vtfm4-q-dt-n vtfm4-q-dt-s0 vtfm4-q-dt-s1 vtfm4-q-dt-t0 vtfm4-q-dt-t1 vtfm4-q-dt-d0 vtfm4-q-dt-d1
vtfm4-q-ds-n vtfm4-q-ds-s0 vtfm4-q-ds-s1 vtfm4-q-ds-t0 vtfm4-q-ds-t1 vtfm4-q-ds-d0 vtfm4-q-ds-d1
vmscl-q-r2-n vmscl-q-r2-s0 vmscl-q-r2-s1 vmscl-q-r2-t0 vmscl-q-r2-t1 vmscl-q-r2-d0 vmscl-q-r2-d1
vmscl-t-inf-n vmscl-t-inf-s0 vmscl-t-inf-s1 vmscl-t-inf-t0 vmscl-t-inf-t1 vmscl-t-inf-d0 vmscl-t-inf-d1
vmmov-t-n vmmov-t-s0 vmmov-t-s1 vmmov-t-t0 vmmov-t-t1 vmmov-t-d0 vmmov-t-d1
vmmul-q-ds-n vmmul-q-ds-s0 vmmul-q-ds-s1 vmmul-q-ds-t0 vmmul-q-ds-t1 vmmul-q-ds-d0 vmmul-q-ds-d1 vmmul-q-ds-m
vmmul-q-dt-n vmmul-q-dt-s0 vmmul-q-dt-s1 vmmul-q-dt-t0 vmmul-q-dt-t1 vmmul-q-dt-d0 vmmul-q-dt-d1 vmmul-q-dt-m
vmscl-q-e-n vmscl-q-e-s0 vmscl-q-e-s1 vmscl-q-e-t0 vmscl-q-e-t1 vmscl-q-e-d0 vmscl-q-e-d1 vmscl-q-e-m
vmscl-q-k00-n vmscl-q-k00-s0 vmscl-q-k00-s1 vmscl-q-k00-t0 vmscl-q-k00-t1 vmscl-q-k00-d0 vmscl-q-k00-d1 vmscl-q-k00-m
vmscl-q-k33-n vmscl-q-k33-s0 vmscl-q-k33-s1 vmscl-q-k33-t0 vmscl-q-k33-t1 vmscl-q-k33-d0 vmscl-q-k33-d1 vmscl-q-k33-m
vmmov-q-e-n vmmov-q-e-s0 vmmov-q-e-s1 vmmov-q-e-t0 vmmov-q-e-t1 vmmov-q-e-d0 vmmov-q-e-d1 vmmov-q-e-m
vmmov-t-e-n vmmov-t-e-s0 vmmov-t-e-s1 vmmov-t-e-t0 vmmov-t-e-t1 vmmov-t-e-d0 vmmov-t-e-d1 vmmov-t-e-m
vfpu-prefix-rest-done
```

### PSP-3000 runs on 2026-12-31 and 2027-01-01

Each launch had a boot of its own: one PSP-3000, system software 6.61, custom firmware ARK-5 5.3.1, PSPLink
pspver 6.6.0, XMB context. Boots 520 to 524 ran on 2026-12-31, 525 and 526 on 2027-01-01 (UTC).
The five eligible runs used `e20d332368cc2302cc6f39dcf033d2507acb6518`. No game ran.

#### VFPU overlap and branch timing (#326)

`PSP-VFPU-OVERLAP-001` (`vfpu-overlap`, case 309, boot 521, `e20d332368cc`) has 66 records, all PASS.
Boot 520 (`6bec44c70c4b`) gave the same 66 records byte for byte, but its source tree was dirty. Only boot 521 counts.

The branch result and out0 mean taken (1) or fell through (0) with CC bit 0 initially clear and set, respectively.
The gap counts nops between the write and the ordinary branch on bit 0. `mtvc` flips that bit.
`mtv` writes S000 and leaves CC alone.

| Rows | Result, out0 | What the branch saw |
| --- | --- | --- |
| `mtvc-bvt-3`, `mtvc-bvt-4`, `mtvc-bvt-5` | 0, 1 | Old bit |
| `mtvc-bvt-6` | 1, 0 | New bit |
| `mtvc-bvf-3` | 1, 0 | Old bit |
| `mtvc-bvf-4`, `mtvc-bvf-5` | 0, 0 | Neither rule fits. Both paths still stop by name. |
| `mtv-bvt-3`, `mtv-bvt-4`, `mtv-bvt-5` | 0, 1 | Unchanged bit |
| `mtv-bvf-3`, `mtv-bvf-4`, `mtv-bvf-5` | 1, 0 | Unchanged bit |

There is no single delay for both branches. Only the consistent pairs above justify reading the old bit at the new gaps.
Other selectors, likely branches and other intervening instructions weren't measured at gaps three through five.
They still stop there, and both paths call every such stop `Unknown branch timing after mtvc`.
Generated code runs the `mtv` controls. The guest interpreter still stops at `mtv` itself.
These rows are one straight line of write, nops and branch. They don't cover a write in a delay slot or right after
a `vcmp`, where both paths read the new bit.

The next 52 records give the first opcode as result. Each of their 683 cells gives four words starting at the
destination column base (the last column for `vmscl.p`), including untouched lanes, then one checksum.
Starting with 2166136261, xor each word and multiply by 16777619 modulo 2^32 in register order, then S, T, D,
CC and RCX0 through RCX7. `check_vfpu_overlap_measured` in `tests/native/vfpu_interp_selftest.c` holds every
word and checks both execution paths. `vfpu-overlap-done` gave result 0 and out0 65.

- The 45 overlap cells fit last lane first. Later reads see earlier writes in the tested pairs and triples of
  `vrcp` and `vdiv`, all three `vhtfm` sizes and the four partial overlaps of `vqmul.q` with T.
- The 638 prefix cells cover the narrow forms below, including S and T swizzles, constants, signs, clamps and
  masks where tested. A lane past the width gives positive zero even with negate. For `vdiv.p` the prefix
  reaches the last lane. The scales test only w with a negative scalar and negated w with infinity.
  The conditional moves used CC `0x15`. These cells do not establish other inputs or layouts.

```text
vrcp-p vrcp-t vdiv-p vdiv-t vhtfm2 vhtfm3 vhtfm4 vqmul-q pfx-vsub-s pfx-vsub-t pfx-vmul-s pfx-vmul-p
pfx-vdiv-p pfx-vmov-s pfx-vsat0-s pfx-vsat0-p pfx-vsat1-s pfx-vmin-s pfx-vmax-p pfx-vslt-s pfx-vscmp-p
pfx-vscl-s pfx-vscl-t pfx-vmscl-p pfx-vcmovf-s-1 pfx-vcmovf-p-1 pfx-vcmovf-s-6 pfx-vcmovf-p-6
pfx-vcmovt-s-2 pfx-vcmovt-s-3 pfx-vcmovt-s-4 pfx-vcmovt-s-5 pfx-vcmovf-s-2 pfx-vcmovf-s-3 pfx-vcmovf-s-4
pfx-vcmovf-s-5 pfx-vcmovt-p-2 pfx-vcmovt-p-3 pfx-vcmovt-p-4 pfx-vcmovt-p-5 pfx-vcmovf-p-2 pfx-vcmovf-p-3
pfx-vcmovf-p-4 pfx-vcmovf-p-5 pfx-vcmovt-t-2 pfx-vcmovt-t-3 pfx-vcmovt-t-4 pfx-vcmovt-t-5 pfx-vcmovf-t-2
pfx-vcmovf-t-3 pfx-vcmovf-t-4 pfx-vcmovf-t-5
```

#### Lookup and print returns (#6301)

`PSP-HLE-315` (`hle-callback-nids`, case 315, boot 522, `e20d332368cc`) has 3 records, all PASS.
The `sceKernelPrintf("nk\n")` control returned 0. The answer result was 0 (out1), with outputs
`3 0 0 0 0 0 0 0`. `hle-callback-nids-done` reported 2. Out0 through out2 are lookup masks for `0xe81caf8f`
(CreateCallback), `0x9f9b46b9` and `0x0ed48fe2`. Bits 0 through 3 stand for ThreadManForUser and
ThreadManForKernel in sceThreadManager, SysMemUserForUser in sceSystemMemoryManager, and LoadExecForUser in
sceLoadExec. Only the control matched, in both ThreadMan libraries. The other two libraries had no name that was
known to be there, so their zeros don't show that the lookup reaches them. Neither target was called. Their
identities, signatures and presence elsewhere remain open. Both named stops stay.

`PSP-HLE-314` (`hle-printf`, case 314, boot 523, `e20d332368cc`) has 3 records, all PASS.
The same `sceKernelPrintf` control returned 0. The answer result was 3 (out1), with outputs
`0 3 4 0 0 0 0 0`. `hle-printf-done` reported 2. Out1 through out3 are the returns of StdioForKernel
`printf` (`0xcab439df`) for `"nk\n"`, `"%d %s\n"` with 7 and `"x"`, and `""`.
Out4 through out6 are the three successful bridge statuses. The returns match the rendered lengths.
This leaves bad pointers and other formats unmeasured.

#### Cache attempt (#6301)

`PSP-HLE-319` (`hle-icache`, boot 524) answered FAIL. PSPLink then stopped responding, and answered again on
the next boot, 525. The attempt is ineligible. Neither return is measured. The original probe could
report FAIL on either missing link. The likely miss is `0xd8779ac6` (ClearAll), absent from PSPSDK's
`src/user/UtilsForUser.S`. The weak table also supplied the D-cache call used to check the table itself.
The failure does not establish which link failed or why PSPLink stopped.

The revised case uses the SDK stub for InvalidateAll. Out0 is its link status, out1 its return, out2 stays
at the sentinel and out3 reports only a ClearAll lookup in sceSystemMemoryManager's UtilsForUser.
A safe call to ClearAll still needs an identified export and signature. The revised case hasn't run. It stays
crash-prone and needs the owner present.

#### Cache range and a missing program (#6301)

`PSP-HLE-320` (`hle-icache-range`, case 320, boot 525, `e20d332368cc`) has 3 records, all PASS.
The same `sceKernelPrintf` control returned 0. The answer result was 0 (out1), with outputs
`0 0 0 0 0 0 0 0`. `hle-icache-range-done` reported 2. `sceKernelIcacheInvalidateRange` (`0xc2df770e`) got one
64-byte line of the program's own memory, aligned to 64 bytes. PSPLink still answered afterwards, with no exception.
NULL, a start that isn't aligned, other sizes and a range past the end of memory stay unmeasured.

That build called the SDK's own stub, an ordinary import and not a weak one, but didn't check its link. Its out0 is a
cleared word, not a link status. The case now checks the link first, so a new run would give 1 there.

`PSP-HLE-321` (`hle-loadexec`, case 321, boot 526, `e20d332368cc`) has 3 records, all PASS.
The same control returned 0. The answer result was `0x80020149` (out1), and every other output was 0.
`hle-loadexec-done` reported 2. `sceKernelLoadExec` (`0xbd2f1094`) got `ms0:/nk-6301-absent.prx` and a parameter
block of 16 bytes without arguments. `sceIoGetstat` had just answered `0x80010002` for that path, or the row would be
FAIL. The call returned, and the program went on.

PPSSPP and uOFW name `0x80020149` an illegal permission call, which is about the caller and not about the file.
In uOFW's `sceKernelLoadExec` (c82c4ba3, `src/kd/loadexec/loadexec.c`) every check that returns it comes before the
path is read, and the first one asks where the system was booted from. Which check refused here wasn't read. This
caller was a user program that PSPLink had started under the XMB. So the record doesn't say what a game booted from
its disc gets, and the runtime doesn't give it this answer.

## Pending PSP-3000 measurement campaign

The following source-owned cases are in the PSP-3000 / 6.61 measurement
registry; the status column distinguishes measured, captured-only and pending evidence.
Six were measured by the 2026-10-10 campaign on `f6ccfb33`; `ge-break-continue`
was measured by its acceptance-eligible 2026-10-15 re-run on `c642039a` after two
captured-only runs; `llsc-link`, `vfpu-compare` and `fpu-cc` were measured on
2026-10-15 from `e45e667b`. The five initial single-launch HLE cases (97-101)
ran on 2026-10-15 from `b5d6fc5b`: the two VTimer cases and power-float case
were measured, the earlier pool-bounds revision was captured only (the revised
form was measured on 2026-11-10 from `979c6a1dd`), and null-out was captured incomplete. The added HLE timer-order
case (103) and the VFPU transcendental corpus were measured on 2026-10-15 from
`22b027f6`, and the HLE audio case (102) from `7fc1641e` after a first run from
`22b027f6` was captured only.
The HLE issue cells `hle-issues-batch` (106) and `hle-intr-cells` (107),
built from `probe_hle_issues.c`, were observed from `da97b2c0` on 2026-10-24
without a runner envelope, so they were not acceptance-eligible; `hle-intr-cells`
was measured on 2026-10-29 from `77a1a5e3`, together with the new `intr-cause` (120), and
`hle-issues-batch` on 2026-11-10 from `979c6a1dd`.
These probes and `rtc-zero` (313) run as single launches outside the campaign queue
(`CAMPAIGN_QUEUE_CASES`); the manifest distinguishes measured, captured and
not-run states. Their parsers check record order, scalar fields and completion,
not expected PSP values.

| Case | Evidence id | Hardware status | Contract being measured |
| --- | --- | --- | --- |
| `rtc-zero` | `PSP-RTC-ZERO-001` | `MEASURED` (2026-12-31 UTC, PSP-3000, boot 519, XMB context, `d5791322d5`; 8 records and the done record, all PASS, acceptance-eligible) | #6326, case 313. `sceRtcGetTime_t` for 0-0-0, 0-1-1 and 1-0-0 at midnight and 0-0-0 at 12:34:56. The all-zero date also goes to Time64, GetTick, CheckValid and GetDosTime. pspautotests `tests/rtc/convert.expected` already records GetWin32FileTime for that date. |
| `kernel-alarm` | `PSP-ALARM-001` | `MEASURED` (2026-10-10, `f6ccfb33`) | Alarm creation with a null handler and zero clock; alarm-table exhaustion capped at 1024 pending alarms; cancel after one-shot fire, repeat cancel, unknown UID; handler-return re-arm base; interrupt state and a bounded blocking call in an alarm handler. |
| `thread-scheduler` | `PSP-THREAD-003` | `MEASURED` (2026-10-10, `f6ccfb33`) | Suspend UID 0 and self; resume UID 0; invalid ready-queue priority; ready-thread ordering after rotation; a timed wait expiring while its thread is suspended. |
| `wait-outcomes` | `PSP-WAIT-001` | `MEASURED` (2026-10-10, `f6ccfb33`) | Semaphore and event-flag signal/cancel before the timeout deadline, followed by dispatch after that deadline. |
| `ge-break-continue` | `PSP-GE-CONTROL-001` | `MEASURED` (2026-10-15, `c642039a`; the earlier revision's 2026-10-10 `f6ccfb33` and 2026-10-15 `e45e667b` runs were not acceptance-eligible) | `sceGeBreak`/`sceGeContinue` return values without active/paused lists, invalid break mode, list/draw sync states for paused/cancelled lists, and a bounded continue drain and queue quiesce (`TIMEOUT` instead of a hang). The probe was revised after that capture: the cancelled-list cells are read after a `sceGeBreak(1)` reset, a stalled-list `sceGeListDeQueue` is a PASS cell whatever it returns, and `sceGeBreak(1)` with no prior dequeue is its own cell. |
| `vram-mirror` | `PSP-VRAM-MIRROR-001` | `MEASURED` (2026-10-16, PSP-3000 / 6.61; revisions `24c1472e`, `fd3efc64`, `df41dba2`) | Full position-encoded EDRAM fill followed by eight-alias reads: 0 mismatches over 4,134 samples per alias. `0x04000000`/`0x04400000` and uncached peers are identity; `0x04200000` and peers map `o ^ 0x2040`; `0x04600000` and peers rotate bits 5..9 left one, then XOR `0x2040`. Mirror write scans find the same transforms. The GE depth rule reported for the 512-pixel, 16-bit buffer is `(y * 1024 + 2x) ^ 0x2040`; `0x04200000` reads depth linearly and colour remains linear. Absolute-VRAM versus buffer-relative XOR is unresolved because zbp `0x0CC000` has bits 6 and 13 clear. Three through-mode raw-Z sprites, ten full depth rows and three color rows were captured; VRAM restore was verified. Raw PSP words remain private. |
| `refer-status-size` | `PSP-KERNEL-STATUS-001` | `MEASURED` (2026-10-10, `f6ccfb33`) | Bytes written and size-word results for `ReferSemaStatus`, `ReferEventFlagStatus`, and `ReferMbxStatus` at size 0, 8, 40, and full size. |
| `registry-readonly` | `PSP-REGISTRY-001` | `MEASURED` (2026-10-10, `f6ccfb33`) | Read-only root/category opening and `/CONFIG` category/key enumeration, metadata, selected modeled settings, error returns, handle exhaustion capped at 256 opens, and the forged-handle call last. |
| `llsc-link` | `PSP-LLSC-001` | `MEASURED` (2026-10-15, `e45e667b`) | Three ll/sc link windows: a plain ll and sc pair (control), a second sc after a successful sc with no new ll, and an sc to an address other than the one ll linked. Each record is the sc result, the word ll loaded, the words at both addresses, and the project's model words; all three cells match the model. |
| `kernel-misc` | `PSP-KERNEL-MISC-001` | `MEASURED` (2026-10-10, `f6ccfb33`) | Wide clock conversion, controller default mode, profiler-pointer returns, basic VTimer behavior, display return values, battery-icon status, and UMD-popup returns. |
| `vfpu-compare` | `PSP-VFPU-CMP-001` | `MEASURED` (2026-10-15, `e45e667b`) | `vscmp.s`, `vsge.s`, and `vslt.s` on 15 operand pairs: less-than, equal, greater, signed zeros in both orders, quiet, signalling, and negative NaN on each side, and infinities. Each record is the raw result word against the project's model at the time; the five `vscmp` NaN words differed from it, and the model now returns the measured words. |
| `fpu-cc` | `PSP-FPU-CC-001` | `MEASURED` (2026-10-15, `e45e667b`) | COP1 condition codes: which FCR31 condition bits exist, which bit `c.eq.s` sets for each condition code 0..7, and whether `bc1t`/`bc1f` with each code are taken under FCC0, no flag, and that code's own flag. Condition code 0 is the control. Only FCC0 exists; every code writes and tests it. |
| `vfpu-transcendental-corpus` | `PSP-VFPU-TRANSCENDENTAL-001` | `MEASURED` (2026-10-15, `22b027f6`; single launch, not in the campaign queue) | Raw single-lane result words for vsin, vcos, vexp2, vlog2, vrsq, vrcp, vsqrt, vasin, vnrcp, vnsin, and vrexp2. Each operation uses 63 raw-word inputs: 20 special encodings and 43 evenly spaced domain constants. VASIN substitutes three in-domain words for its previously measured edge inputs. Eight-word chunks produce 88 data records plus one completion record (89 result records total); parsing checks format only and asserts no hardware values. |
| `registry-font` | `PSP-REGISTRY-002` | `CAPTURED` (2026-11-10, PSP-3000, boot 174, `979c6a1dd`; 3 records, `font-category-0000` FAIL, so not acceptance-eligible: `sceRegGetKeysNum` on the registry handle returned `0x8008272E` and no subtree was walked) | Whether the registry handle lists the root, then the `/DATA/FONT` and `/SYSPROFILE/RESOLUTION` subtrees: every key's name, type, size, value and enumeration order, reached only through categories the console listed first. |
| `umd-io` | `PSP-UMDIO-001` | `MEASURED` (2026-10-17, PSP-3000 / 6.61 / ARK CFW; `e2180970`) | `sceIoOpen` and `sceIoDopen` results for bare UMD devices, disc paths, the two extra-flag opens, and `msstor0p1:/`; successful descriptors were closed with result 0. The UMD remained inserted and was not activated or changed. |
| `umd-raw-read` | `PSP-UMDRAW-001` | `CAPTURED` (2026-10-17 and 2026-10-18, incomplete; source commits `6a9a39aa`, `97ccbf87`, `61574d37`) | Three attempts used 360 s, 900 s and 1800 s host case timeouts. The two 2026-10-18 runs emitted 31 complete records through `size-4096-read`, then no 32 KiB read result. On the 1800 s run, `usbipd` reported the PSP absent at 3m46, before the 1800-second deadline; L1 reattach and three `ver` retries failed. Teardown/unload remains unverified. This records USB loss before the host timeout but does not distinguish a PSP-side read hang from PSPLink/USB transport failure. No raw UMD read or seek semantics are inferred; a fresh physical power-cycle is required before another launch. |
| `hle-vtimer-unit` | `PSP-HLE-VTIMER-002` | `MEASURED` (2026-10-15, `b5d6fc5b`; single launch, not in the campaign queue) | One VTimer: start; a `sceKernelGetVTimerTime` and a system-clock reading either side of a bounded 20 ms delay; the VTimer base and Refer base field while running and after stop; stop; delete. Each 64-bit clock is recorded as its low word then its high word. |
| `hle-vtimer-errors` | `PSP-HLE-VTIMER-003` | `MEASURED` (2026-10-15, `b5d6fc5b`; single launch, not in the campaign queue) | Start, stop, and `sceKernelGetVTimerTime` on a deleted UID, then a cleanup delete of that UID after its last use; a live timer created and deleted; up to 64 creates; out1 records whether a refusal occurred; every created timer deleted. The NULL option pointer of `sceKernelCreateVTimer` is the optional argument. |
| `hle-kernel-pool-bounds` | `PSP-HLE-KERNEL-STATUS-002` | `MEASURED` (2026-11-10, PSP-3000, boot 173, `979c6a1dd`; 9 records; single launch, not in the campaign queue; the earlier revision's 2026-10-15 `b5d6fc5b` run was captured only) | FPL creation with block size 0 and with a 0x7fffffff-byte block, each deleted when its create returned a pool; a refused create gives a PASS delete cell with out0 0 and no delete call; VPL allocation: up to 64 allocations; out1 records whether a refusal occurred; every block freed and the VPL deleted. The NULL option pointers of the pool creates are the optional argument. |
| `hle-power-float-v0` | `PSP-HLE-POWER-002` | `MEASURED` (2026-10-15, `b5d6fc5b`; single launch, not in the campaign queue) | Raw `$v0` and `$f0` bits of `scePowerGetPllClockFrequencyFloat`, `scePowerGetCpuClockFrequencyFloat`, and `scePowerGetBusClockFrequencyFloat`, one call each, through a short assembly wrapper. |
| `hle-null-out-pointers` | `PSP-HLE-NULL-OUT-001` | `CAPTURED` (2026-10-15, `b5d6fc5b`; incomplete, not measured; retired, never to be scheduled) | The existing capture stopped at the first mandatory NULL output, `sceKernelReferSystemStatus(NULL)`, and the console needed a power cycle. The kernel pointer check rejects kernel-space addresses but not address 0, so that call writes through NULL and faults; the VTimer getters also write through their output pointers. No game can rely on these results. |
| `hle-audio-src` | `PSP-HLE-AUDIO-SRC-001` | `MEASURED` (2026-10-15, `7fc1641e`; the earlier run of `22b027f6` was captured only; single launch, not in the campaign queue) | Unreserved SRC release and silent output; reserve 1024 samples at 44100 Hz stereo; second reserve; one silent blocking output; release after the blocking drain and release again; six invalid reserve shapes, immediately releasing any unexpected success; Output2-then-SRC and SRC-then-Output2 reservation attempts with cleanup. 18 result records. No SRC rest-sample query exists in the public NID corpus. Risk high: two silent blocking SRC calls, at most one block per call; schedule after the other new probes. |
| `hle-timer-order` | `PSP-HLE-TIMER-ORDER-001` | `MEASURED` (2026-10-15, `22b027f6`; single launch, not in the campaign queue) | Two equal-delay alarms set A then B; long-delay then short-delay alarm; nominally equal VTimer handler and alarm; SetAlarm(0). Each callback stores a shared sequence number and system-time low/high words. Every wait has an elapsed-time deadline; cancel all alarms and stop/delete the VTimer. Ordering only, no absolute-time claim; 18 result records. |
| `hle-savedata-getsize` | `PSP-HLE-SAVEDATA-GETSIZE-001` | `MEASURED` (2026-11-02, `eded11ac`, boot 107; single launch, not in the campaign queue) | #308: savedata mode 22 for a save that does not exist, under the probe-owned names `NKPROBE01` and `GETSIZE`: one secure entry that fits, no entries, one secure entry larger than the Memory Stick, and a NULL `sizeInfo` last, each dialog polled once a vblank at most 1200 times, recording InitStart's return, the common result word, the bind word, the status sequence and the 15 `sizeInfo` words; `sceIoGetstat` of the save directory around each dialog, where any return but 0x80010002 makes COMPLETE report FAIL and the host contract refuse the stream, because the cells then measured nothing. The recorded stream predates that check and passes it. Read-only on the Memory Stick; needs game context and a runner `--timeout` of at least 120 s. |
| `hle-savedata-nodata` | `PSP-HLE-SAVEDATA-NODATA-001` | `CAPTURED` (2026-11-10, PSP-3000, boot 183, game context, `dbb47db4`; 35 records, 34 PASS and 1 SKIP; `nodir-load` stayed VISIBLE to its bound and the console needed a power cycle; not acceptance-eligible; single launch, not in the campaign queue) | The answers `src/rt/savedata.c` marks UNMEASURED: savedata modes on a save that is not there, under the probe-owned game name `NKPROBE01`, driven as a game drives it (GetStatus once a vblank, `Update(1)` while VISIBLE, ShutdownStart once at QUIT, at most 1200 polls). State A, no directory (`NODIR`): modes 0, 8, 11, 12, 15, 16, 19, 20, 21, 9 and 22 (the GETSIZE control). State B, `ms0:/PSP/SAVEDATA/NKPROBE01NOSFO`, which the probe makes with one 16-byte `DATA.BIN` of its own and no `PARAM.SFO`: modes 0, 8, 11, 12, 15, 16, 20, 21 and 9, then the probe removes its file and the directory. State C, `NKPROBE01DATA` made by AUTOSAVE (1 KiB of probe pattern bytes, a synthetic 16-byte key, SFO strings `NK probe`, no icons): modes 0, 8, 11, 12, 15, 20 on a file not in the save, then 9; if the directory is still there the probe removes each regular file in it and the directory. Each dialog records InitStart's return, the common result word, the bind word, the status sequence, `sceIoGetstat` of the save directory before and after, and the mode's output words (dataSize and the read buffer, the SIZES blocks, the LIST `idList` entries, the FILES counts and entries, the GETSIZE `sizeInfo`), each preset so that a word left untouched shows. Last, LOAD (mode 2) and DELETE (mode 10) of `NODIR`: these may show a system dialog; owner present to press a button (cross). Each is polled for under 30 s (1790 vblanks); one still VISIBLE at the bound records TIMEOUT and gets one ShutdownStart, and after any TIMEOUT no further savedata call is made (later dialog cells are SKIP). When any `NKPROBE01*` save directory exists at start, every cell is SKIP and nothing on the Memory Stick is touched. Game context only: under the XMB a dialog stays at INIT. One launch, a runner `--timeout` of at least 240 s, 34 result records. See [PSP-HLE-SAVEDATA-NODATA-001 capture 2026-11-10](#psp-hle-savedata-nodata-001-capture-2026-11-10). |
| `hle-io-trunc` | `PSP-HLE-IO-TRUNC-001` | `MEASURED` (2026-11-02, PSP-3000, boot 107, game context, `08934592f`; 9 records; single launch, not in the campaign queue) | #1892: `PSP_O_TRUNC` on one probe-owned Memory Stick file, `ms0:/NKTRUNC.BIN`, refused untouched if it exists: what a truncating open shows through the same descriptor (size, seek, read, a seek-and-write), after a close without a write, and beside a second descriptor; then the file is removed twice. Every word is an observation. Writes and removes only that file. See the [2026-11-02 `hle-io-trunc` bullet](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-issues-batch` | `PSP-HLE-ISSUES-001` | `MEASURED` (2026-11-10, PSP-3000, boot 172, `979c6a1dd`; 1858 records and the done record; observed earlier from `da97b2c0` without a runner envelope; single launch, not in the campaign queue) | #356 model getters: `kuKernelGetModel` and the `SysMemUserForUser` `sceKernelGetModel` import (NID `0x6373995d`), each twice with `$v0` preset to `0xA5A5A5A5`, with the import stub's words after loading; the `SysMemForKernel` getter through `sctrlHENFindFunction` and `kuKernelCall` (only for a kernel-RAM address). #326, two passes: `vscmp.s/p/t/q` and the same-register form over six NaN/infinity/signed-zero/denormal operand sets (C200 lanes, VFPU_CC, changed-word census), and one `vrndi.s` step from each of 2 x 448 written RCX states (RCX0-7 after the write and after the step). 1858 result records; register-only VFPU cells and read-only getters. |
| `hle-intr-cells` | `PSP-HLE-INTR-001` | `MEASURED` (2026-10-29, `77a1a5e3`, boot 66; observed earlier from `da97b2c0` without a runner envelope; single launch, not in the campaign queue) | #325: VTimer and alarm handlers returning a reschedule interval then 0 (20 ms series, 1 us series, mixed series): the sequence number, scheduled and actual VTimer time and system time of every call, and whether a call follows a return of 0; a VBLANK sub-interrupt handler in the first free slot of 0..15, counted while free, across 20 ms, 50 ms and 20 ms `sceKernelCpuSuspendIntr` windows, and while one entry holds for 25 ms. Every VTimer is stopped and deleted, every alarm cancelled, every suspension resumed, and the handler disabled and released whenever a slot was registered. Risk medium: interrupts suspended for at most 50 ms. |
| `intr-cause` | `PSP-INTR-CAUSE-001` | `MEASURED` (2026-10-29, `2c199df8`, boot 67; single launch, not in the campaign queue) | #325: COP0 Cause, Status and Count and the Allegrex interrupt-enable word, read in kernel mode by one `kuKernelCall` each, with the system time and `sceDisplayGetVcount`: four reads with interrupts enabled after a VBLANK start, then per pass (two passes) a read every 1 ms through a 24 ms `sceKernelCpuSuspendIntr` window, one read 200 us after the resume and the window summary. Read-only; nothing is installed. 58 result records. |
| `thread-k0-block` | `PSP-THREAD-K0-001` | `MEASURED` (2026-10-28, PSP-3000 / PSPLink `pspver` 6.6.0; `96cbbf9c`; single launch, not in the campaign queue; acceptance-eligible, 9 of 9 records) | The probe thread's k0, its stack span and k0+4; a new thread's k0, stack span, sp at entry, k0+4, its two lowest stack words and the 64 words from k0; then, for thread attributes 0, NO_FILLSTACK (0x00100000) and CLEAR_STACK (0x00200000), a thread that fills its stack between the lowest 16 words and sp, and its k0+4, with 0xa5a5a5a5 exits and is deleted, and a new thread of the same size and attribute reports its stack base, k0, k0+4 and the surviving fill words. 9 records. Answers whether the kernel hands every new thread a block with k0+4 == 0 (#363, launcher reent ownership). Risk low: user-mode thread calls only; writes stay inside the probe's own threads' stacks. Result: k0 is the top 0x100 bytes of the thread's own stack (the probe's thread, stack 0x40000, and a new 0x4000-byte thread); the probe's main thread, which its module_start created, held [0x09f80000, 0x09fc0000) and the new thread got [0x09ffc000, 0x0a000000): the module-start thread's default 0x40000-byte stack above the main thread had been released when module_start returned, and the new stack was carved from the top of that highest free block, not from below the main thread; the block is zero except the thread UID at +0xc0, the stack base at +0xc8 and 0xffffffff at +0xf8 and +0xfc, so k0+4 is 0. A thread created with the same size and attribute after a thread that dirtied the same memory got the same stack base and again k0+4 == 0 for attribute 0, NO_FILLSTACK (the dirty words below sp survived: no fill) and CLEAR_STACK; only the UID word of the block differed. With attribute 0 the stack below k0 reads 0xff except its lowest word, which holds the UID. An earlier launch of `10114d86` that also overwrote the lowest stack words hung after its sixth record; its first six records match the ones above. |
| `vfpu-forms` | `PSP-VFPU-FORMS-001` | `MEASURED` (2026-10-28, `781ccd34`; single launch, not in the campaign queue) | #326, two passes, register-only: raw result words of `vh2f.s`/`.p` (and in place), `vuc2i.s`, `vsocp.s`/`.p`, `vwbn.s` at eight exponents and one `vrndf1.s`/`vrndf2.s` draw from 17 written RCX states, under no S prefix (and two S prefixes for most forms), with VFPU_CC and a changed-word census. 950 result records. |
| `module-start` | `PSP-MODULE-START-001` | `MEASURED` (2026-10-29, `fd2a75fd`; single launch, not in the campaign queue) | Module lifecycle: a module with its own `module_start` records that thread's status, the free memory before and after it returns, whether its UID still answers, and the thread list |
| `kernel-semantics` | `PSP-KERNEL-SEM-001` | `MEASURED` (2026-10-31, `0c3cf0da`, boot 84; single launch, not in the campaign queue) | #1287, #1390, #1383, #1380, #1382: VBLANK sub-interrupt delivery order, controller read consumption, peek counts, analog by sampling mode and cycle spacing, volatile-lock types and partition-5 allocations, Memory Stick exclusive create and seeks past 4 GiB in a probe-owned directory, WLAN switch and power state; never the MAC or OpenPSID |
| `io-seek-eof` | `PSP-IO-EOF-001` | `MEASURED` (2026-11-02, `f484ef58`, boot 100; single launch, not in the campaign queue) | #1380: Memory Stick opens of a missing file without `PSP_O_CREAT`, seeks before the start from each whence and through `sceIoLseek32`, a write after a seek past the end (sizes, position, tail) and a read past the end, in a probe-owned directory; the gap bytes stay private |
| `io-umd-eof` | `PSP-IO-EOF-002` | `MEASURED` (2026-11-04, `999f3ce3`, boot 116; single launch, not in the campaign queue) | #1380: read-only, a game disc in the drive: seeks past the end and before the start of two `disc0:` files and of the raw device `umd0:` through `sceIoLseek` and `sceIoLseek32`, each with the position after it, reads across and at the end (count, bytes changed, position), and the UMD state before and after; sizes, the last sector's number and the bytes read stay private |
| `safe-scalar` | `PSP-SAFE-SCALAR-001` | `MEASURED` (2026-11-17 UTC, PSP-3000, boot 221, XMB context, `86279e852`; 49 records and the done record, all PASS, acceptance-eligible; built as case 141; single launch, not in the campaign queue) | #2640: cells the runtime stops at by name or answers from an emulator, with no device, dialog, GE or radio call and no handler installed: `sceRtcCheckValid` for a day of 0 or past the month's length; `sceRtcGetDayOfWeek` for a month of 0 or 13 to 24, a year of 0 or 10000 and a day past 1000000; `sceRtcGetTime_t` before 1970, past 32 bits and with one field out of range; `sceRtcTickAddYears` from a tick past year 9999; `sceKernelGetThreadmanIdList` for the thread event handler and alarm classes; and where `sceKernelCreateTlspl` places a pool without and with attribute `0x4000`, each address recorded only as a difference from a block the probe allocated; the first TLS row records whether the free memory was one run ([how to read the TLS rows](#reading-the-safe-scalar-tls-rows)). 49 records. See the [2026-11-17 `safe-scalar` bullet](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `partition-place` | `PSP-KERNEL-PARTITION-001` | `MEASURED` (2026-12-08, PSP-3000, firmware 6.61, boot 303, XMB context, `d40719a76`; 20 records, all PASS; built as case 200; single launch, not in the campaign queue) | #3908: where `sceKernelAllocPartitionMemory` places Low, High, LowAligned and HighAligned blocks in the user partition (2), whether Low and High ignore the fifth argument, where an aligned block lies for alignments `0x10` to `0x10000`, and which alignments the aligned types refuse; every block freed before the next row |
| `partition-frag` | `PSP-KERNEL-PARTITION-002` | `MEASURED` (2026-12-22, PSP-3000, system software 6.61, boots 341, 343 and 345, XMB context, `e51849dfe`; 7 records, all PASS, acceptance-eligible, three runs; built as case 202; not in the campaign queue) | #4050: which free range Low and LowAligned blocks take when a larger lower and a smaller higher range both hold them, and when the lower holds one only unaligned; the High rows made no request |
| `partition-high-frag` | `PSP-KERNEL-PARTITION-003` | `MEASURED` (2026-12-22, PSP-3000, system software 6.61, boots 342, 344 and 346, XMB context, `e51849dfe`; 6 records, all PASS, acceptance-eligible, three runs; built as case 203; not in the campaign queue) | #4050: the free layout above the largest range, found by bounded search, then which range High and HighAligned blocks take when two or more hold them, and when the higher holds one only unaligned |
| `ge-tex-cache` | `PSP-GE-TEXCACHE-001` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 392, game context, `acad7c488d90`; 310 records, all PASS; built as case 280; single launch) | #5676, #3311: when a texture, a palette or a picture that was rewritten shows, in main memory and VRAM, in the same list and the next, with and without a TEXFLUSH, a TEXSYNC, the address again or other textures in between, and which texels stay old. |
| `ge-exact-blend` | `PSP-GE-EXACT-001` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 394, game context, `11784b9a4a3b`; 68 records, all PASS, acceptance-eligible; single launch, not in the campaign queue) | #2808: every blend factor, FIX value and equation in an 8888 target, 67 rules of 65,536 input pairs each: `ge.c` equals the PSP in every pixel |
| `ge-exact-texfunc` | `PSP-GE-EXACT-002` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 396, game context, `11784b9a4a3b`; 69 records, all PASS, acceptance-eligible; single launch, not in the campaign queue) | #2808: texture functions, colour doubling, decal over every alpha, 16-bit texels and vertex colours, 68 rules: `ge.c` equals the PSP in every pixel |
| `ge-exact-rest` | `PSP-GE-EXACT-006` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 398, game context, `11784b9a4a3b`; 1110 records, all PASS, acceptance-eligible; single launch, not in the campaign queue) | #2808: 16-bit targets, dither, fog, bilinear filtering, and raw interpolation. 87 of 95 rules equal; bilinear in both directions is cut twice on a PSP (#6099) |
| `ge-exact-steps` | `PSP-GE-EXACT-007` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 446, game context, `3ed18538d26b`; 1,195 records and the done record, all PASS, acceptance-eligible) | #6099: how a colour and a texture in perspective step over a triangle and a line, where `ge-exact-rest` leaves it open: large ratios of w, coordinates outside 0 to 1, the corner the steps start from, other line directions, the rounding of 1/w. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-exact-prims` | `PSP-GE-EXACT-008` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 452, XMB context, `06475bfa4f91`; 991 records, all PASS, acceptance-eligible) | #5776, #6088, #6057, #3249: what a strip does that goes on after a light, material, fog, texture or shade change; which texels mirrored 2D pictures show; the pixels of lines at 45 degrees; lines and points in clear mode. It also runs in the menu. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-depth-views` | `PSP-GE-DEPTHMAP-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 457, XMB context, with 7 SKIP, and boot 480, game context, `32809c9d22d0`; 68 records and the done record, all PASS, acceptance-eligible) | Where the GE keeps each depth value beside a 5650, 5551, 4444 and 8888 picture, and which bytes its texture unit, a picture address and a depth address reach through the views `0x04200000`, `0x04400000` and `0x04600000`. It also runs in the menu. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-region` | `PSP-GE-REGION-001` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 505, game context, `66c2337765be`; 469 records and the done record, all PASS, acceptance-eligible) | #5717: where a drawing region that does not start at 0 puts pixels and their depth, in the picture widths and formats that `PSP-GE-FAMILY-002` does not have, and what a blend and the depth test read there. Case 304, 58 cells; it draws only in the game context. A pixel left of or above the start isn't drawn. Every other one moves up by the start's y and left by its x rounded up to a multiple of 4; with an odd x the four pixels of a group also swap their places, and a column below 0 wraps at 1,024. Depth moves the same way in its own buffer. `ge.c` puts every pixel of the 58 pictures where the PSP put it. |
| `ge-tall` | `PSP-GE-TALL-001` | `PLANNED` (hardware `NOT_RUN`) | #6253, case 311. Which rows through 600 receive sprites, transformed triangles, lines and points as REGION2 and SCISSOR2 change? Check colour and depth clears, GEQUAL and a 512x480 picture drawn at 480x272. Game context only. No draw past the end of VRAM has been shown safe. |
| `ge-exact-filter` | `PSP-GE-EXACT-003` | `NOT_RUN` | #2808: its cells were measured by the `ge-exact-rest` launch (`PSP-GE-EXACT-006`), which runs them in one program; this case alone was not launched |
| `ge-exact-target` | `PSP-GE-EXACT-004` | `NOT_RUN` | #2808: its cells were measured by the `ge-exact-rest` launch (`PSP-GE-EXACT-006`), which runs them in one program; this case alone was not launched |
| `ge-exact-raster` | `PSP-GE-EXACT-005` | `NOT_RUN` | #2808: its cells were measured by the `ge-exact-rest` launch (`PSP-GE-EXACT-006`), which runs them in one program; this case alone was not launched |
| `ge-tex-cache-2` | `PSP-GE-TEXCACHE-002` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 434, game context, `f8c129fac6b0`; 215 records, all PASS; built as case 281; single launch) | #5676, #3311: how much the texture cache holds and what leaves it first, its lines in each format, the same bytes read in another format, GE contexts, and a TEXFLUSH behind a block transfer |
| `ge-transfer-mirror` | `PSP-GE-XFER-MIRROR-001` | `MEASURED` (2026-12-09 UTC, PSP-3000, system software 6.61, boot 314, game context, `beabf427d`; 14 records, all PASS; built as case 201; single launch, not in the campaign queue) | #3578: where a GE block transfer reads and writes when its rectangle lies in or crosses the `0x04200000` and `0x04600000` VRAM views, RAM to VRAM and VRAM to RAM, after two controls that touch no VRAM |
| `ge-time-vertex` | `PSP-GE-TIME-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 464, game context, `c935766ddc4f`; 80 records and the done record, all PASS, acceptance-eligible) | #6092, case 275: transformed vertices, lights and patches. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-time-through` | `PSP-GE-TIME-002` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 472, game context, `c935766ddc4f`; 66 records and the done record, all PASS, acceptance-eligible) | #6092, case 276: through-mode primitives. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-time-texture` | `PSP-GE-TIME-003` | `CAPTURED` (2026-12-28 UTC, PSP-3000, boot 474, game context, `c935766ddc4f`; 80 records and the done record: 59 PASS, 1 TIMEOUT (8888-512-x4, whose list needs longer than the probe waits) and 21 SKIP after it, not acceptance-eligible) | #6092, case 277: texture formats, dimensions and filtering. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-time-fill` | `PSP-GE-TIME-004` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 476, game context, `c935766ddc4f`; 128 records and the done record, all PASS, acceptance-eligible) | #6092, case 278: fill, clears and pixel operations. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-time-misc` | `PSP-GE-TIME-005` | `CAPTURED` (2026-12-28 UTC, PSP-3000, boot 466, game context, `c935766ddc4f`; 19 records, all PASS, and no done record: the console stopped answering in step sw-tex-clut-8888, not acceptance-eligible) | #6092, case 279: palette loads, state changes and transfers. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-time-all` | `PSP-GE-TIME-006` | `CAPTURED` (2026-12-26 UTC, PSP-3000, boot 448, game context, `969cd62103ff`; 250 records and the done record: 249 PASS, 1 TIMEOUT (8888-512-x4) and 1 SKIP (skipped), after which the case stopped, not acceptance-eligible) | #6092, case 1275: all five groups, with transfers last. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-thread-time-calls` | `PSP-HLE-THREAD-TIME-001` | `MEASURED` (2026-12-26 UTC, boot 438, one run) | #6094: `sceKernelGetThreadCurrentPriority`, `sceKernelWaitThreadEndCB` (result, rest of the timeout, who is woken, when callbacks run), `sceKernelRegisterExitCallback` (good, repeated, deleted and wrong uids; HOME is never pressed), `sceKernelDcacheWritebackInvalidateAll`, `sceKernelGetGPI` and the three libc clocks; the calls from an alarm handler, with dispatch off and with interrupts off come last. Case 240, 58 records and the done record. |
| `hle-module-calls` | `PSP-HLE-MODULE-CALLS-001` | `MEASURED` (2026-12-26 UTC, boot 440, one run) | #6094: the module manager on a module of our own that has a `module_start` and a `module_stop`: `sceKernelGetModuleId`, `sceKernelGetModuleIdByAddress`, and load, start, stop and unload with options, wrong uids, wrong states and results other than 0. Case 241, 56 records and the done record. The helper module is case 242, `hle-module-calls-helper` (`probe_hle_nostart_helper.c`), beside the probe on host0. |
| `hle-module-calls-edge` | `PSP-HLE-MODULE-CALLS-002` | `MEASURED` (2026-12-26 UTC, boot 412, one run) | #6094: the same calls while another thread is inside `module_start` or `module_stop`, cut-off module files, kernel addresses as inputs, the probe's own module, an unload while the module's thread lives, and last of all `sceKernelStopUnloadSelfModuleWithStatus` from the helper's thread. Case 243, 13 records and the done record. The helper module is case 242, `hle-module-calls-helper` (`probe_hle_nostart_helper.c`), beside the probe on host0. |
| `hle-thread-time-calls-sdk6` | `PSP-HLE-THREAD-TIME-002` | `MEASURED` (2026-12-26 UTC, boot 442, one run) | #6094: the cells of `hle-thread-time-calls` by a program that first declares SDK 6.06 (`sceKernelSetCompiledSdkVersion606`), because several answers depend on the declared version. Case 244, 59 records and the done record. |
| `hle-module-calls-sdk6` | `PSP-HLE-MODULE-CALLS-003` | `MEASURED` (2026-12-26 UTC, boot 450, one run) | #6094: the cells of `hle-module-calls` by a program that first declares SDK 6.06 (`sceKernelSetCompiledSdkVersion606`), because several answers depend on the declared version. Case 245, 57 records and the done record. It loads the helper module of case 242. |
| `hle-module-self-live` | `PSP-HLE-MODULE-SELF-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 454, XMB context, `94a60f5f683f`; 8 records and the done record, all PASS, acceptance-eligible) | #5656, #2397: the helper module ends itself, with `sceKernelStopUnloadSelfModuleWithStatus` and with `sceKernelSelfStopUnloadModule`, while a second thread of its own sleeps; the status its thread ends with; what `module_stop` is given; and a `module_stop` that refuses. Case 292, 8 records and the done record. It loads the helper module of case 242. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-unload-armed` | `PSP-HLE-UNLOAD-ARMED-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 459, XMB context, `63ee5522b914`; 7 records and the done record, all PASS, acceptance-eligible) | #5333: the helper module is stopped and unloaded while an alarm, a timer or a VBLANK handler that its `module_start` set is still to come: does the handler run, is the object still there, and can another module end it? With the handler in the probe's code, in the unloaded module's own code, and after a `module_start` that returns 1. Case 246, 7 records and the done record. It loads the helper module of case 242. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-rtc-callback` | `PSP-HLE-RTC-CALLBACK-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 456, XMB context, and boot 478, game context, `63ee5522b914`; 11 records and the done record, all PASS, acceptance-eligible) | #5334: `sceRtcRegisterCallback` and `sceRtcUnregisterCallback`: twice, for four callbacks, for other objects, for another thread's callback and for a deleted one, and whether a waiting notification stays when its callback is taken out. No alarm is set and the clock is not changed, so what the clock itself delivers stays open. Case 247, 11 records and the done record. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-utility-none` | `PSP-HLE-UTILITY-NONE-001` | `MEASURED` (2026-11-04, `999f3ce3`, boot 115, XMB context; single launch, not in the campaign queue) | #1386: `GetStatus`, `Update(1)` and `ShutdownStart` of savedata, the message dialog, netconf, gamedata install and game sharing with no `InitStart`; no dialog is started |
| `ge-sample` | `PSP-GE-SAMPLE-001` | `MEASURED` (2026-10-28, `86e55611`; single launch, not in the campaign queue) | #282: the raw 8888 pixels of a 16x16 window after 48 through-mode draws (triangle pair and sprite, nearest and bilinear, two parity textures) over 1:1, +0.5-texel, 2x-magnified and 20-to-12 mappings with float and 16-bit vertex words. 816 result records. |
| `dma-timing` | `PSP-DMAC-002` | `MEASURED` (2026-10-29, `0e40e7d3`, `281a21a4` and `1310e632`; single launches, not in the campaign queue) | #303: `sceDmacMemcpy` / `sceDmacTryMemcpy` per-call duration by size (0x10 to 0x100000) and main-RAM/VRAM pair, relative-alignment cost, BUSY against the NULL and zero-size checks, what a refused Try copies, the order of queued callers, the busy window, and the sizes a pending transfer lets through. 202 result records in the last build. |
| `dma-timing-large` | `PSP-DMAC-003` | `MEASURED` (2026-12-23 UTC, PSP-3000, boots 352 and 353, XMB context, `9fa372c2f`; 25 records, two runs) | #303: `sceDmacMemcpy` time from 4 KiB to 8 MiB, main RAM to main RAM, at 222/111 and 333/166 MHz, and at four distances between the spans. |
| `ge-raster` | `PSP-GE-RASTER-001` | `MEASURED` (2026-10-29, `990748ec`; single launch, not in the campaign queue) | #343: the raw pixels of a 16x4 window after 189 project-written display lists: blend factors and equations, alpha, colour, stencil and depth tests, texture functions, formats, CLUT modes and row pitch, wrap and clamp, triangle, line and point coverage, 16-bit framebuffers, dithering, pixel masks, logic operations, clear mode, and transform-mode triangles, sprites and fog. 945 result records. |
| `ge-through-z` | `PSP-GE-THROUGHZ-001` | `MEASURED` (2026-11-10, PSP-3000, boot 180, XMB context, `e4e6a3a2`; 23 records) | Through-mode vertex z outside 0..65535, fractional, infinite and NaN: the depth word the GE writes under a 16x16 sprite (depth test ALWAYS, writes on, cleared to 0x1234) and whether colour is written: clamp, wrap or a dropped draw (a Ridge Racer 2 fix). Every z, +inf and NaN included, drew all 256 colour pixels; no word of the depth block the probe read linearly changed, so the stored depth, and clamp or wrap, is not shown. Run again on 2026-11-20 UTC (boot 226, XMB context, `6380c2c5a`, 22 records and the done record) with the depth words read at word index XOR 0x1020: the z is clamped to 0..65535 and its fraction dropped (0x0000 for -1.0 to 0.5, 0x0001 for 1.5, 0xffff from 65535.0 up, for +inf and for the quiet NaN). Run a third time on 2026-11-20 UTC (boot 229, `1972d515c`, 23 records and the done record) after the case gained its VRAM save and restore: the same depth words, exactly 256 colour pixels per cell, and 0 words differing after the restore. |
| `ge-raster-bounds` | `PSP-GE-RASTER-002` | `MEASURED` (2026-11-13 UTC, PSP-3000, boot 214, XMB context, `05aafe975`; 38 records and the done record, all PASS, acceptance-eligible; unattended run; the depth cells UNDECIDED) | #2193: colour writes past the frame-buffer stride (fbw 512, 500, 256), depth writes past zbw 256, and a depth-only clear under a scissor. Colour written past the frame-buffer width continues linearly (8012 pixels at fbw 500, 2784 at fbw 256) and only the scissor clips; drawn 8888 pixels keep the fill's alpha byte (`0x5a00ff00`). The depth view read 0 for every word, so `depth-zbw256-past` and `depth-clear-scissor` are UNDECIDED, not measured. See the `ge-raster-bounds` run in the measured-to-date index. Development runs of earlier builds (PSP-3000, XMB context, 2026-11-12, boots 194 and 195) are not results. |
| `ge-depth-round` | `PSP-GE-RASTER-003` | `MEASURED` (2026-11-13 UTC, PSP-3000, boot 215, XMB context, `05aafe975`; 18 records and the done record, all PASS, acceptance-eligible; unattended run) | #343 cells `zr-thru-eq`, `zr-thru-gt` and `zr-xf-eq`: whether the GE truncates or rounds a fractional depth, read as colour in the `ge-raster` window (a 0x1f, 0xe0 or 0xff mask reads "truncate or reduced precision"). The pass masks read 0x1f, 0xe0 and 0xff per eight pixels, so "truncate or reduced precision" in all three cells; truncation alone is not claimed. Development runs of earlier builds (PSP-3000, XMB context, 2026-11-12, boots 194 and 195) are not results. |
| `ge-depth-bounds` | `PSP-GE-RASTER-004` | `MEASURED` (2026-11-20 UTC, PSP-3000, boot 225, XMB context, `306579a11`; 63 records and the done record, all PASS, acceptance-eligible) | #2193 cells `ctl-zbw512`, `dw-test-zbw256`, `dw-clear-zbw256`, `dr-zbw256` and `dc-scissor`, read as colour through EQUAL depth tests: a depth write and the depth test at a column at or past zbw both use index y * zbw + x (the next row), and a depth-only clear honours the scissor. Also the eDRAM size in this context and position-free counts of the depth block through the plain and the `0x04200000` mirror. Run again on boot 230 with the same binary: every measured word identical. |
| `insn-trace` | `PSP-TRACE-001` | `MEASURED` (2026-10-29, `84568280`; 2026-11-02, `1fbab0c6`, boot 98; single launches, not in the campaign queue) | #312: per instruction of four source-owned microprograms single-stepped on the Allegrex (ALU, shifts, compares, mult/divu, loads and stores of every width, a delay-slot loop; branches and likely branches, bal/bltzal calls returning by jr, a store in a delay slot; `add.s`/`mfc1`/`c.eq.s`/`cfc1` and `mfv`/`mtv`), the traced register state, including FCR31 and selected VFPU registers, and any store. 136 result records in 2026-10-29's two-fixture build, 149 in the four-fixture build; the v2 traces agree with Nakagawa's. See [#1375 and #312 runs 2026-11-02](#1375-and-312-runs-2026-11-02). |
| `ge-sync-ids` | `PSP-GE-SYNC-001` | `MEASURED` (2026-10-31, `66940d76`, boot 86; single launch, not in the campaign queue; captured earlier from `96fe29f6` and `f6da6125`) | #1374: `sceGeListSync`, `sceGeDrawSync` and `sceGeListDeQueue` on an unknown queue id, on completed lists before and after later lists, on a list a `sceGeBreak(1)` reset removed, and with sync types other than 0 and 1, each blocking call bounded in a helper thread. See [PSP-GE-SYNC-001 runs 2026-10-31](#psp-ge-sync-001-runs-2026-10-31). |
| `ge-signal-handlers` | `PSP-GE-SIGNAL-002` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 461, XMB context, `d094600e990b`; 154 records and the done record, all PASS, acceptance-eligible) | #2397: the `ge-signal` cells that end, with a reset as a word of a passing record, and what the runtime stopped at by name before this run: `sceGeContinue`, `sceGeListEnQueue`, `sceGeListEnQueueHead`, `sceGeListDeQueue` and `sceGeListUpdateStallAddr` inside a signal handler, two SIGNALs in a row, a SIGNAL met while interrupts are suspended, other END arguments for 0x01 and 0x03, behaviour 0x08, and a program compiled for SDK 2.00. The unaligned jumps are left out. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `ge-list-in-handler` | `PSP-GE-SIGNAL-003` | `PLANNED` (hardware `NOT_RUN`) | #6341, case 336. Does the signal or finish callback of a list run inside the VBLANK or alarm handler that started it, or after it? Does a finish callback nest? In which order do a VBLANK, an alarm and a list run that came due with the interrupts off? Is a thread that waits for the list awake before its finish callback or after it? Each order is repeated 100 times. Game context, SDK 6.06 declared. |
| `ge-handler-calls` | `PSP-GE-SIGNAL-004` | `PLANNED` (hardware `NOT_RUN`) | #3747, case 340. What do `sceGeSetCallback`, `sceGeUnsetCallback`, `sceGeBreak(0)`, `sceGeBreak(1)`, `sceGeListSync(id, 0)` and `sceGeDrawSync(0)` answer inside a signal handler of 0x01 or 0x02 and inside a finish handler, and what becomes of the list and of one behind it? Whose `$gp` does a GE callback, an alarm, a VTimer or a VBLANK handler get, are interrupts on there, and can an alarm come between? Each cell is repeated 100 times. Game context, SDK 6.06 declared. The two syncs come last and may hang the PSP: only attended. |
| `ge-queue-states` | `PSP-GE-QUEUE-001` | `PLANNED` (hardware `NOT_RUN`) | #341, #2808, case 341. With lists waiting behind a stalled, drawing or paused one: what do `sceGeListDeQueue`, `sceGeListEnQueueHead` and `sceGeListSync(id, 1)` answer, and in which order do the lists end? What do an address that is queued already, one off a word, the 65th list, the 17th callback and `sceGeUnsetCallback` of 16, -1 and a free id give? What do `sceGeBreak(0)`, `(1)` and `(2)` answer for a stalled, a drawing and a paused list, and at which word does `sceGeContinue` go on? Each cell is repeated 100 times. Game context, SDK 6.06 declared. |
| `ge-queue-head` | `PSP-GE-QUEUE-002` | `PLANNED` (hardware `NOT_RUN`) | #341, #2808, case 370. What `ge-queue-states` left open. Does a refused `sceGeListEnQueueHead` use up one of the driver's 64 places for lists, so that later calls are refused for want of one, and does `sceGeBreak(1)` free them? How often does `sceGeDrawSync(1)` right behind the last finish answer 2, had the finish callback come by then, and how long after it does the answer become 0? Each cell is repeated 100 times, and every different answer is kept with its count and its first repeat. Game context, SDK 6.06 declared. |
| `ge-ret-empty` | `PSP-GE-RET-001` | `PLANNED` (hardware `NOT_RUN`) | #6327 and #6266, case 337. What does the GE do with a RET when no CALL is open: go on, end the list, or stop? The same as the last word before FINISH, after CALL and RET pairs, with an OFFSET, with a context, and inside a SIGNAL CALL. What does `sceGeGetStack` give inside nested CALLs and SIGNAL CALLs? A list without a CALL of its own runs only if the RET went on in lists that have one, because its return addresses are probably 0. Game context. POWER RISK, MAY HANG: the GE may stop for good, so run it attended, as the last launch of a queue. |
| `ge-signal` | `PSP-GE-SIGNAL-001` | `CAPTURED` (2026-11-10, PSP-3000, boot 179, XMB context, `80e7c9eb`; 37 records, 12 of 14 cells; incomplete, stalled at `rjump-un`, console power-cycled; not acceptance-eligible) | #2095: whether the signal handler runs for SIGNAL behaviours 0x01-0x03 (and the undefined 0x00 and 0x04), whether the list waits for it, whether 0x03 pauses until `sceGeContinue`, what a NULL-handler callback id does, and where RJUMP and RCALL go with an aligned and an unaligned offset; every cell bounded, a `sceGeBreak(1)` reset after a `TIMEOUT`. Continue and reset are decided from the probe's own list state and a bounded (100 ms) idle wait, never one `sceGeDrawSync(1)` sample, as the VSH draws its own lists in the XMB context. POWER RISK: `rjump-un` and `rcall-un` are not to be re-run unattended. See [PSP-GE-SIGNAL-001 capture 2026-11-10](#psp-ge-signal-001-capture-2026-11-10). |
| `ge-mip` | `PSP-GE-MIP-001` | `MEASURED` (2026-10-31, `66940d76`, boot 86, 57 cells; 2026-11-03, `99a384bb`, boot 111, 66 cells; single launches, not in the campaign queue) | #1373: the raw pixels of a 16x4 window after 66 textured draws over eight one-colour mip levels: constant, automatic, slope and the unused level mode, biases and their rounding, blends, the highest-level clamp, footprints along either axis, and transform-mode quads at fixed and varying w, mirrored ramps included. 330 result records (285 in the 57-cell run, whose windows the 66-cell run repeats bit for bit). |
| `memory-edge` | `PSP-MEMEDGE-001` | `CAPTURED` (2026-11-02, `bb3f36e4`, boot 104, game context, firmware 6.6.1; single launch, not in the campaign queue; 33 PASS and 42 intentional SKIP, so not acceptance-eligible) | #303, #1380: the top of user RAM from the partition allocator and the end of VRAM from the DMA engine; `sceIoWrite`, `sceIoRead`, `sceDmacMemcpy` and `sceDmacTryMemcpy` with a buffer whose last 0x100 bytes sit at the edge and lengths 0x100 plus 0, 1, 4 and 0x1000. See [PSP-MEMEDGE-001 capture 2026-11-02](#psp-memedge-001-capture-2026-11-02). |
| `ge-clut-mip` | `PSP-GE-MIP-002` | `MEASURED` (2026-11-06, PSP-3000, boot 134, `2795f150`; 94 records) | Multi-CLUT mip sampling cells across palette formats, banks and level selection. |
| `ge-weight` | `PSP-GE-WEIGHT-001` | `MEASURED` (2026-11-06, PSP-3000, boot 136, `d5fed0ba`; 288 records) | Weighted-vertex format and count combinations with raw GE output windows. |
| `solid-triangle-8888-v1` | `PSP-GE-PIXEL-001` | `MEASURED` (2026-11-30, PSP-3000, firmware 6.6.1, boot 265, game context, `b553caffd`) | All 20 records and the done record passed. The corpus holds the 16×16 window hash and three pixels. |
| `ge-rtt` | `PSP-GE-RTT-001` | `MEASURED` (2026-11-06, PSP-3000, boot 137, `cb3702cf`; 126 records) | Render-to-texture CPU reads, flush variants and output pixels. |
| `hle-std-handles` | `PSP-HLE-STDIO-001` | `MEASURED` (2026-11-06, PSP-3000, boot 135, `d5fed0ba`, XMB context; again 2026-11-12, boot 200, `3872796c`, game context; again 2026-11-17 UTC, boot 222, `3872796c`, XMB context; 4 records each) | Standard-handle write and close results; the probe does not read stdin. The close of Stdout answered `0x800200d1` in the XMB context on boot 135 (ARK-5 5.1.0) and on boot 222 (ARK-5 5.2.0), and `0x80020325` in the game context on boot 200 (ARK-5 5.2.0): for these launches the launch context decides it, not the ARK-5 version. The game context under ARK-5 5.1.0 is not measured. |
| `hle-audio-rest` | `PSP-HLE-AUDIO-REST-001` | `MEASURED` (2026-11-06, PSP-3000, boot 138, `8db3ec9d`; 102 records) | RestLen and RestLength after 32 blocking-output calls at 1024, 2048 and 4096 frames. |
| `hle-audio-rest-short` | `PSP-HLE-AUDIO-REST-002` | `MEASURED` (night of 2026-12-25 to 26 UTC, PSP-3000, boot 378, game context, `a45e344a5fce`; 171 of 171 records, acceptance-eligible) | #2361, #6095: the same for blocks of 256 and 768 frames, on Output2 and the SRC channel too: one block is left at each return. |
| `sas-adsr` | `PSP-SAS-002` | `MEASURED` (2026-11-13 UTC, PSP-3000, boot 208, game context, `06a6c942c`; 696 records and the done record, all PASS, acceptance-eligible; captured earlier on boot 185 with the same records) | The SAS envelope for #1296; every record repeats the 2026-11-05 values. See [PSP-SAS-002 capture 2026-11-10](#psp-sas-002-capture-2026-11-10). |
| `sas-mix` | `PSP-SAS-003` | `MEASURED` (2026-11-12, PSP-3000, boot 197, game context, `3872796c`; 205 records, all PASS, acceptance-eligible; captured earlier on boots 146 and 191 with the same records) | Synthetic volume, WithMix and pitch cells for #2135 and #2054. See [PSP-SAS-003 capture 2026-11-07](#psp-sas-003-capture-2026-11-07). |
| `sas-atrac3` | `PSP-SAS-004` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 366, game context, `b68586701`; 380 records, all PASS, acceptance-eligible) | #322: ATRAC3 voices in SAS over synthetic frames: answers, context words and samples. |
| `sas-key` | `PSP-SAS-005` | `MEASURED` (2026-12-25, PSP-3000, boot 374, game context, `972c8d53f`; 13 of 13 records, acceptance-eligible) | #5651: what a SAS voice does when its sound is set while its key is down. See [PSP-SAS-005 capture 2026-12-25](#psp-sas-005-capture-2026-12-25). |
| `sas-next` | `PSP-SAS-006` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 376, game context, `3cac63e9f808`; 12 of 12 records, acceptance-eligible) | #5651, #6062: what comes after a VAG set over a playing VAG: the first sound plays on to its end or round its loop, and the next key-on starts the new one. See [PSP-SAS-006 capture 2026-12-26](#psp-sas-006-capture-2026-12-26). |
| `sas-off` | `PSP-SAS-007` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 380, game context, `8de513651dc8`; 8 of 8 records, acceptance-eligible) | #5651: a key-off on a voice that was never keyed on, that a PCM sound stopped, that is in its release, that is paused, or that has no sound: refused with `0x80420016`, and the voice goes on as it was. See [PSP-SAS-007 capture 2026-12-26](#psp-sas-007-capture-2026-12-26). |
| `sas-rest` | `PSP-SAS-008` | `MEASURED` (night of 2026-12-25 to 26 UTC, PSP-3000, boot 382, game context, `8b0da842ec60`; 234 of 234 records, all PASS) | #6094, #5864, #3413: argument limits, pitch 0, pause, noise at ten clock values and a click through the nine effect types. See [PSP-SAS-008 capture 2026-12-26](#psp-sas-008-capture-2026-12-26). |
| `at3-starts` | `PSP-AT3-005` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 458, XMB context, with 75 SKIP, and boot 482, game context, `68858000bf8a`; 433 records and the done record, all PASS, acceptance-eligible) | #5634, #5685: which samples of an ATRAC track come first, after a loop and after a seek, for a fact chunk of 4, 8 and 12 bytes and without one. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `at3-refusals` | `PSP-AT3-006` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 462, XMB context, `509c237a3873`; 385 records and the done record, all PASS, acceptance-eligible) | #5930, #5634, #5685: what an ATRAC3 track does whose first piece ends inside its header, whose RIFF or data size is wrong, or which has a frame without sound units; what a refused `sceAtracSetData` leaves of the track before; the second buffer of a track that loops in its middle; a loop count set late. The tracks are built in RAM. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `at3-calls` | `PSP-AT3-004` | `MEASURED` (night of 2026-12-25 to 26 UTC, PSP-3000, boot 386, game context, `b375f7430bfb`; 227 of 227 records, all PASS) | #6094: the sceAtrac calls a game streams and loops with, and `sceAtracReinit`. See [PSP-AT3-004 capture 2026-12-26](#psp-at3-004-capture-2026-12-26). |
| `audio-chan` | `PSP-HLE-AUDIO-CHAN-001` | `MEASURED` (night of 2026-12-25 to 26 UTC, PSP-3000, boot 384, game context, `b375f7430bfb`; 8 of 8 records, acceptance-eligible) | #6094: format, volume and length changes of a regular audio channel. See [PSP-HLE-AUDIO-CHAN-001 capture 2026-12-26](#psp-hle-audio-chan-001-capture-2026-12-26). |
| `audio-calls` | `PSP-HLE-AUDIO-CALLS-001` | `CAPTURED` (2026-12-28 UTC, PSP-3000, boot 488, XMB context, `80f7b417b1b3`; 18 records and the done record, one of them SKIP, as the menu holds channels 4 to 7, not acceptance-eligible) | #2807: what the regular outputs, reservations, one-shot sounds and the second output answer to wrong arguments, to a channel that plays and to one that another thread waits on. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `sas-rev` | `PSP-SAS-009` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 428, game context, `fcddb5d100cc`; 1221 of 1221 records, acceptance-eligible) | #3413: a click through each SAS effect type, sample by sample. See [PSP-SAS-009 and PSP-SAS-010 captures 2026-12-26](#psp-sas-009-and-psp-sas-010-captures-2026-12-26). |
| `sas-rev-set` | `PSP-SAS-010` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 430, game context, `fcddb5d100cc`; 771 of 771 records, acceptance-eligible) | #3413, #5864: the SAS effects with other settings and sounds, and the noise at all 64 clock values. See [PSP-SAS-009 and PSP-SAS-010 captures 2026-12-26](#psp-sas-009-and-psp-sas-010-captures-2026-12-26). |
| `sas-voice` | `PSP-SAS-012` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 432, game context, `fd187908bd87`; 916 of 916 records, acceptance-eligible) | #1296, #5653: one SAS voice sample by sample: pitches between two samples, rounding, envelope curves, and pauses, key-offs and changes. See [PSP-SAS-012 capture 2026-12-26](#psp-sas-012-capture-2026-12-26). |
| `sas-effect` | `PSP-SAS-013` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 497, game context, `0b1f13fec51a`; 505 records and the done record, all PASS, acceptance-eligible) | #3413: which call moves the SAS effect volume and the wet switch, the effect after an init, two voices, four-channel output and changes while it sounds. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `sas-generators` | `PSP-SAS-014` | `PLANNED` (hardware `NOT_RUN`) | #6301, #2807 and #5651, case 338. What do the two SAS wave calls play for each argument, and which do they refuse? Is a voice without an envelope call silent? What does a new sound do on a voice that holds PCM, noise or a wave, is paused, or is in its release? Where does a looping VAG without a loop start go back to? Does a PCM voice take pitch 0? How long are the mixes after a new grain? Game context. |
| `sas-atrac-two` | `PSP-SAS-015` | `PLANNED` (hardware `NOT_RUN`) | #6158, case 339. What does a stereo ATRAC3 track on one SAS voice give, left and right? What do two voices on one ATRAC ID play, keyed on together and three grains apart? In which grain comes the first sound at grains 64, 128, 512 and 1024? What happens when a playing voice's ID is released, and after a frame that does not decode? Which ATRAC3plus headers and frames does `sceAtracSetData` take, and when does such a track start in SAS? Game context. |
| `sas-end` | `PSP-SAS-011` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 468, game context, `c935766ddc4f`; 11 records and the done record, all PASS, acceptance-eligible) | #6094: whether the SAS end flags change at a key-on or at the next grain, which grain reports a short sound's end, and key-ons and key-offs with no grain between them. The runtime keeps the flags of the last grain. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `vcodec-words` | `PSP-VCODEC-001` | `CAPTURED` (2026-12-26 UTC, PSP-3000, boot 414, game context, `a45e344a5fce`; 977 records, 96 PASS and 881 SKIP, as the decoder refused the made-up pictures; not acceptance-eligible) | #286: Media Engine boundary words over synthetic AVC access units. The answers and words of the set-up calls are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize); no picture was decoded. |
| `hle-mpeg-feed` | `PSP-MPEG-FEED-001` | `NOT_RUN` | #286, case 263. [Short puts, last picture and drain](#movie-input-and-end-of-feed). |
| `hle-self-stop-unload` | `PSP-HLE-SELFSTOP-001` | `MEASURED` (2026-11-08, PSP-3000, boot 165, `935f225d`; 6 records) | #341: sceKernelSelfStopUnloadModule from a helper PRX's own thread: the call does not return, module_stop runs once and the module is unloaded. |
| `hle-module-nostart` | `PSP-HLE-MODULE-NOSTART-001` | `MEASURED` (2026-12-08, PSP-3000 6.61 measurement, boot 302, XMB context, `ef9efd3df`; 18 records and the done record, all PASS) | #3939: modules with no `module_start` (one with no `module_stop` either, one with a library export, one with only a `module_stop`): the start returns the UID, an unload of a started module is refused with `0x80020138` until it is stopped, a stop returns 0, a second start returns `0x80020001`, and a second load of a loaded module succeeds. |
| `hle-utility-dialogs` | `PSP-HLE-UTILITY-DIALOG-001` | `NOT_RUN` (captured twice, PSP-3000, game context, 2026-11-12 boots 204 and 206; not acceptance-eligible) | Built #1386 dialog timing and wrong-state cells; no hardware result is claimed. A netconf dialog (boot 204) and a gamedata install dialog (boot 206) stayed RUNNING to the poll cap and the console then needed a power cycle: [captures](#psp-hle-utility-dialog-001-captures-2026-11-12). |
| `hle-utility-netconf-sharing` | `PSP-HLE-UTILITY-DIALOG-002` | `CAPTURED` (2026-11-13 UTC, PSP-3000, boot 211, game context, `e8b9b0cd5`; game sharing stayed RUNNING to the poll cap, the netconf cells did not run, and the console needed a power cycle; not acceptance-eligible) | See [PSP-HLE-UTILITY-DIALOG-002 capture 2026-11-13](#psp-hle-utility-dialog-002-capture-2026-11-13). Built #1386 game sharing and netconf dialog cells (case 166), game sharing first and netconf last, with no savedata and no gamedata install dialog; no hardware result is claimed. POWER RISK, owner present, one launch per boot: case 161's netconf dialog stuck RUNNING on boot 204 ([captures](#psp-hle-utility-dialog-001-captures-2026-11-12)), so netconf-timing is expected to stick here too and the console to need a power cycle either way (on boot 204 it followed a net teardown that completed; case 166 tears down as case 161 does). Game context, WLAN switch on; the game sharing dialog is expected to use the PSP's ad hoc radio, and nothing is sent to an access point or any server. |
| `hle-utility-attended-netconf` | `PSP-HLE-UTILITY-DIALOG-003` | `MEASURED` (2026-12-01 UTC, PSP-3000, boot 278, game context, `52732dfa8`) | See [PSP-HLE-UTILITY-DIALOG-003 and 004 captures 2026-12-01](#psp-hle-utility-dialog-003-and-004-captures-2026-12-01). #1386 ATTENDED netconf run (case 189): the netconf dialog alone, dismissed by hand by a person at the console within a 90-second window, so the sequence reaches FINISHED and ShutdownStart is made there. Game context, WLAN switch on, one launch per boot; a dialog still up at the window's end needs a power cycle. |
| `hle-utility-attended-sharing` | `PSP-HLE-UTILITY-DIALOG-004` | `MEASURED` (2026-12-01 UTC, PSP-3000, boot 280, game context, `52732dfa8`) | See [PSP-HLE-UTILITY-DIALOG-003 and 004 captures 2026-12-01](#psp-hle-utility-dialog-003-and-004-captures-2026-12-01). #1386 ATTENDED game sharing run (case 190), dismissed by hand as for case 189. Game context, WLAN switch on (the dialog starts the ad hoc radio on its own), one launch per boot. |
| `hle-utility-attended-gamedata` | `PSP-HLE-UTILITY-DIALOG-005` | `NOT_RUN` | Built #1386 ATTENDED gamedata install run (case 191), after case 161's precheck and with its cleanup, dismissed by hand as for case 189; no hardware result is claimed. Game context, no UMD, one launch per boot. |
| `hle-adhocctl-switch` | `PSP-HLE-ADHOCCTL-SWITCH-001` | `MEASURED` (WLAN off, `bfbfc20d63b1`; WLAN on, 2026-12-23, boot 354, `da2d039ac`) | #4084, case 204. See the [WLAN-off measurement](#psp-hle-adhocctl-switch-001-wlan-off-measurement) for the exact calls and return codes and the [WLAN-on measurement](#psp-hle-adhocctl-switch-001-wlan-on-measurement) for the events. Each switch position uses a separate boot. |
| `hle-net-args` | `PSP-HLE-NET-ARGS-001` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 495, game context, `0b1f13fec51a`; 25 records and the done record, all PASS, acceptance-eligible) | Built #6094 case 230: `sceNetEtherStrton` and `sceNetEtherNtostr` with made-up addresses, and Init, AddHandler, DelHandler and Term of `sceNetAdhocctl` in the wrong and the right order. No connect, scan or socket call is linked. Game context. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-user-misc` | `PSP-HLE-USER-MISC-001` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 436, `1c031aa9cda5`; 5 records and the done record) | #6094, case 231: how many bytes `sceOpenPSIDGetOpenPSID` writes (never its bytes), the return of `sceKernelPrintf`, the libc clocks, and a rename in a Memory Stick folder of its own. Game context. |
| `hle-utility-args` | `PSP-HLE-UTILITY-ARGS-001` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 501, game context, `0b1f13fec51a`; 13 records and the done record, all PASS, acceptance-eligible) | Built #6094 case 232: six dialogs with nothing started, then InitStart with sizes that none accepts. No dialog should open; if one does, it is given up to 300 vblanks to finish and nothing more is measured; if it stays open, the program stays parked. Game context. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-impose-language` | `PSP-HLE-IMPOSE-LANG-001` | `NOT_RUN` | Case 233 needs the pinned PSPSDK for `pspimpose.h`. #6094: `sceImposeSetLanguageMode`, with the first language and button put back after every cell. Run only with the console owner's yes. No hardware result is claimed. Game context. |
| `hle-utility-busy` | `PSP-HLE-UTILITY-BUSY-001` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 493, game context, `0b1f13fec51a`; 25 records and the done record, all PASS, acceptance-eligible) | Built #6094 case 234: what the other five dialogs answer while a savedata dialog is active and after it. The active one is `hle-savedata-getsize`'s for a missing save, which shows nothing; the others get only a size that none accepts. Game context. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-libc-pointers` | `PSP-HLE-LIBC-PTR-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 451, XMB context, `ff69de1c469a`; 4 records and the done record, acceptance-eligible) | #6094, case 236: whether `sceKernelLibcTime`, `sceKernelLibcGettimeofday` and `sceKernelGetModuleIdByAddress` take an uncached or a kernel address of the probe's own memory. |
| `hle-async-pools` | `PSP-HLE-ASYNC-POOLS-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 453, XMB context, `5b7d53ad7214`; 25 records and the done record, all PASS, acceptance-eligible) | Built case 291. #5868: what `sceIoWaitAsync`, `sceIoPollAsync`, `sceIoGetAsyncStat` and `sceIoWaitAsyncCB` answer after the result of a read on `flash0:` was collected, and what the descriptor allows before that. #2397: where fixed and variable pools place their blocks, in which order they give freed ones out, and what they answer to bad frees and to a request that never fits. No hardware result is claimed. Menu or game context. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-io-seek` | `PSP-HLE-IO-SEEK-001` | `MEASURED` (2026-11-08, PSP-3000, boot 156, `59520eb0`; 30 records) | #1380: flash0 seeks (64- and 32-bit), sceIoIoctl file commands, and writes on read-only descriptors. |
| `hle-io-seek-edges` | `PSP-HLE-IO-SEEK-002` | `MEASURED` (2026-11-11, PSP-3000, boot 192, `1a5157e37`; 24 records) | #1380: flash0 SEEK_CUR and past-0x100000000 seeks, and Memory Stick open-flag and async-write cells on a probe-owned file. |
| `hle-io-open-cells` | `PSP-HLE-IO-OPEN-001` | `MEASURED` (2026-12-22, PSP-3000, boots 335, 337 and 339, `f9cb9ff68` and `cd8d0a20f`; 83 records, three runs with the same results) | #2811: `ms0:` and `fatms0:` open flags, seeks past 4 GiB off `flash0:`, `sceIoIoctl` forms, async writes on read-only descriptors, and `flash0:` async seeks and other fonts. |
| `hle-io-names` | `PSP-HLE-IO-NAMES-001` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 357, `1ee181287`; 68 records) | #5619 to #5622: Memory Stick renames, asynchronous opens, paths with `..`, dates, folder lists and `sceIoChstat`, in a folder of the probe's own. The `io-chdir` rows are not cited. |
| `hle-mpeg-lifecycle` | `PSP-HLE-MPEG-LIFECYCLE-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 470, game context, `c935766ddc4f`; 26 records and the done record, all PASS, acceptance-eligible) | #6094: `sceMpegInit` and `sceMpegFinish` twice, out of order, with a live handle and before the first Init. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-mpeg-ycbcr` | `PSP-MPEG-YCBCR-001` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 416, game context, `e6af07f28`; 72 records and the done record, all PASS, acceptance-eligible) | #302: the cells of `mpeg-ycbcr` below with a registered list of rows, one decode in mode 3 and the project's own movie. See [PSP-MPEG-YCBCR-001 capture 2026-12-26](#psp-mpeg-ycbcr-001-capture-2026-12-26). |
| `hle-mpeg-csc16` | `PSP-MPEG-CSC16-001` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 503, game context, `d26834493747`; 49 records and the done record, all PASS, acceptance-eligible) | #302: where `sceMpegAvcCsc` puts the pixels of a whole 480x272 picture in 5650, 5551 and 4444. Case 262 has {0, 0, 64, 64} only, whose blocks of 32 pixels lie 128 bytes apart. Three conversions in a game's order, then a pattern of known bytes in place of the picture: whole pictures, eleven other sizes and origins, four frame widths and video memory. Last, `sceMpegAvcDecode` itself in the three formats. Case 305, game context; the destinations are written to host0 and stay private. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-mpeg-rest` | `PSP-MPEG-REST-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 486, game context, `84033a47936f`; 85 records and the done record, all PASS, acceptance-eligible) | #302: the movie calls that no PSP had answered, on the movie of `hle-mpeg-ycbcr`: `sceMpegQueryPcmEsSize`, `sceMpegGetPcmAu` and `sceMpegGetUserdataAu` on streams the movie does not have, `sceMpegGetAvcAu` while its stream is set to skip and after it, `sceMpegFlushStream`, `sceMpegFlushAllStream`, `sceMpegAvcCopyYCbCr` in both orders of its arguments, `sceMpegAvcCsc` into 16 bits for wider ranges, other origins and frame widths, `sceMpegAvcDecode` into 16 bits, and `sceMpegAvcDecodeFlush`. Case 301, 85 records and the done record. Game context. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-psmf-player` | `PSP-HLE-PSMF-PLAYER-001` | `CAPTURED` (2026-12-26 UTC, PSP-3000, boot 410, game context, `e6af07f28`; 85 records, all PASS; not acceptance-eligible, as four threads of the library were left after the unload) | #6094: `scePsmfPlayer` from Create to Delete with the status after each call, on the project's own movie. See [PSP-HLE-PSMF-PLAYER-001 capture 2026-12-26](#psp-hle-psmf-player-001-capture-2026-12-26). |
| `hle-hprm-keys` | `PSP-HLE-HPRM-002` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 358, `e8f96af26`; 27 records) | #5678: `sceHprmPeekCurrentKey` and the two `sceHprm` latches with no remote plugged in, `scePowerTick`, the Mt19937 pair and `sceGeGetMtx`. |
| `ge-corner-grid` | `PSP-GE-FAMILY-003` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 368, `a666efccc`; 290 records; boot 367 agrees) | #2808: how the corners of triangles and sprites are rounded to sixteenths of a pixel. |
| `ge-family-edges` | `PSP-GE-FAMILY-002` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 365, `c23ecf0e9`; 470 records; boot 364 agrees) | #2808: long sloped lines (#5777), the drawing region's start and flat triangles cut by the near plane (#5717), and PRIM type 7 after a state change (#5776). |
| `ge-family` | `PSP-GE-FAMILY-001` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 360, `96b5208f0`; 477 records) | #2808: 95 GE cells: culling, scissor and region, index buffers, vertex formats, swizzled, wide-index and DXT textures, the drawing area's edge, the near and far planes, material order, separate highlights, a depth buffer at the end of video memory and long lines. |
| `hle-intr-order` | `PSP-HLE-INTR-002` | `MEASURED` (2026-12-23 UTC, PSP-3000, boot 363, `6f5ee9fbc`; 39 records; boots 361 and 362 agree) | #325: two interrupt sources at once. After a masked window an alarm runs before the VBLANK and timers run by due time; handlers do not nest. |
| `cpu-edges` | `PSP-CPU-EDGES-001` | `MEASURED` (2026-12-22, PSP-3000, boots 336, 338 and 340, `f9cb9ff68` and `cd8d0a20f`; 38 records, three runs) | #3915: `div`/`divu` edges, `sc` after a store, a syscall or a thread switch, `mtic` against Status.IE, the COP0 Count rate at 222 and 333 MHz, and `sceRegCloseRegistry` on closed and forged handles. |
| `cpu-costs` | `PSP-CPU-COSTS-001` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 424, game context, `f152eb5391f2`; 232 records and the done record, acceptance-eligible) | #6092: memory, latencies, FPU and VFPU operations and cache calls in CPU cycles, at 222 and 333 MHz. The numbers that stand clear of the noise are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `thread-costs` | `PSP-THREAD-COSTS-001` | `CAPTURED` (2026-12-26, PSP-3000, boot 400, `ba5ee0973e03`; 81 records; no contract was registered yet) | #6092: thread switches, a thread's life, and how long short delays and timed-out waits take, at 222 and 333 MHz. |
| `scratch-costs` | `PSP-CPU-COSTS-002` | `CAPTURED` (2026-12-26 UTC, PSP-3000, boot 418, game context, `ba5ee0973e03`; 12 records and the done record, 10 PASS, one HANG and one SKIP: sceKernelCreateThread refuses the scratchpad attribute with 0x80020191, not acceptance-eligible) | #6092: the scratchpad's load and store costs from a user thread, at 222 and 333 MHz. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `wait-kinds` | `PSP-WAIT-KINDS-001` | `MEASURED` (2026-12-26 UTC, PSP-3000, boot 426, game context, `f80526efb170`; 50 records and the done record, acceptance-eligible) | #6092: delays with callbacks or a system clock, timed waits for an event flag, a message box and a thread's end, alarms and VTimer handlers for 10 and 500 microseconds, and a semaphore round trip with and without a limit, at 222 and 333 MHz. The numbers are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `cpu-loops` | `PSP-CPU-COSTS-003` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 460, XMB context, and boot 484, game context, `ac6f49392598`; 300 records and the done record, all PASS, acceptance-eligible) | #6092: what 142 kinds of instruction and memory access and five short calls cost, from loops that last one reading of system time (`cpu-costs` could tell only 29 of its 110 rows from the price of a reading). Integer, branches, loads and stores that hit, miss and go past the cache, FPU, VFPU, five calls, at 222 and 333 MHz. Case 248, 300 records and the done record. It also runs in the menu. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `io-times` | `PSP-IO-TIMES-001` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 487, XMB context, `6fca0a82e3f2`; 43 records and the done record, all PASS, acceptance-eligible) | #6092: how long the Memory Stick and the flash take to answer: reads, writes, opens, seeks and queued reads, two readers at once, and what the other threads can do meanwhile. The runtime charges a disc read a synthetic time and a Memory Stick read none. The disc needs a UMD in the drive and is not asked here. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-font-calls` | `PSP-HLE-FONT-CALLS-001` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 499, game context, `0b1f13fec51a`; 74 records and the done record, all PASS, acceptance-eligible) | #6094: the eight `sceLibFont` calls Hot Shots Tennis makes, asked of a game's font library: limits, missing characters, small image buffers, and a closed font's info and second close. The values are under [Measured to date](#measured-to-date-index--exact-cells-only-do-not-generalize). |
| `hle-font-faults` | `PSP-HLE-FONT-CALLS-002` | `CAPTURED` (2026-12-26, PSP-3000, boot 408, `a5d6c0abb94c`; 25 records, then the console hung). **NEVER RUN IT AGAIN** | #6094: the same calls on a game's font library, with handles and buffers a library may use unchecked. A font passed as the library hung the PSP until a power cycle. |
| `hle-nickname-limit` | `PSP-HLE-NICKNAME-001` | `MEASURED` (2026-11-08, PSP-3000, boot 155, `07e58170`; 16 records) | W-NET-1 (#2197): the owner_name key type and the nickname string call at eight buffer lengths; no value bytes. |
| `vfpu-unmodeled` | `PSP-VFPU-UNMODELED-001` | `MEASURED` (2026-11-08, PSP-3000, boot 157, `d1d8558a`; 115 records; the PSP needed its watchdog afterwards) | #326: VFPU forms the runtime refused then (vcrs, vcmov imm3 7, control 255, VFPU9 widths). POWER RISK. |
| `vfpu-quad-wb` | `PSP-VFPU-QUADWB-001` | `MEASURED` (2026-11-08, PSP-3000, boot 159, `ecc203af`; 19 records) | #326: lv.q and sv.q with the write-back flag; the base register is unchanged and the access is base plus offset. |
| `vfpu-convert` | `PSP-VFPU-CONVERT-001` | `MEASURED` (2026-11-08, PSP-3000, boot 160, `266552d0`; 229 records) | #326: VFPU float/integer conversions (vf2iz/in/iu/id, vi2f, vi2s/us/c/uc). |
| `vfpu-cc-cmov` | `PSP-VFPU-CCCMOV-001` | `MEASURED` (2026-11-08, PSP-3000, boot 159 `750c5fb1` and boot 161 `831d54f0`; 217 and 153 records) | #326: VFPU_CC round trip, vcmovt/vcmovf, and vcmp CC bits (readable only after vsync or vflush). |
| `vfpu-vus2i` | `PSP-VFPU-VUS2I-001` | `MEASURED` (2026-11-08, PSP-3000, boot 164, `3cf15b8c`; 120 records) | #326: vus2i/vs2i double-width unpack, vsgn over float lanes, and the vflush pending-prefix cell. |
| `vfpu-basic-arith` | `PSP-VFPU-BASICARITH-001` | `MEASURED` (2026-11-08, PSP-3000, boot 166, `187681f0`; 359 records) | #326: vadd/vsub/vmul/vmin/vmax .s-.q, vscl, vdiv.s, vmov/vabs/vneg, vzero/vone/vidt over 20 operand classes. |
| `vfpu-wide-dot-matrix` | `PSP-VFPU-WIDEDOT-001` | `MEASURED` (2026-11-09, PSP-3000, boot 168, `b2271c93`; 367 records) | #326: vdot, vhdp, vcrsp, vqmul, vtfm, vhtfm, vmmul, vmscl, vmzero/vmidt/vmone/vmmov and vrot over one special lane at a time and order-sensitive four-term sums. |
| `vfpu-mfv-mtv` | `PSP-VFPU-MFVMTV-001` | `MEASURED` (2026-11-09, PSP-3000, boot 167, `1301371e`; 5 records) | #326 mtv.s/mfv.s word round trip through S000 and S733 over 17 words (zeros, denormals, NaNs, infinities, patterns); every word came back bit for bit. |
| `vfpu-constants` | `PSP-VFPU-CONSTANTS-001` | `MEASURED` (2026-11-10, PSP-3000, boot 178, `9426722a`; 9 records) | #326 vcst.s/vcst.q for constant indices 0-31 over a sentinel background (reserved indices 20-31 run last); indices 1-19 are the named float32 constants (index 4 is `0x3f906ebb`), indices 0 and 20-31 write +0, and no index faulted. |
| `vfpu-round-sep` | `PSP-VFPU-ROUNDSEP-001` | `MEASURED` (2026-11-09, PSP-3000, boot 169, `f50333e8`; 15 records) | #326: vdot.q, vmscl.q, vmul.s, vadd.s and vsub.s over operands whose exact result lies between two float32 values, separating round-to-nearest-even from truncation. |
| `vfpu-prefix-state` | `PSP-VFPU-PREFIX-001` | `MEASURED` (2026-11-10, PSP-3000, boot 175, `48cea955`; 199 records) | #326: non-identity vpfxs/vpfxt/vpfxd on vadd/vmul/vdot/vmin/vmov/vneg/vzero/vidt .q over NaN, inf, denormal and -0 lanes; prefix lifetime across vnop, vsync, vflush, a branch, add.s, mtv, mfv, lv.q, vpfxt and mfvc with the raw prefix control words; vfim.s/viim.s under a pending vpfxd. |
| `vfpu-wider-ops` | `PSP-VFPU-WIDEROPS-001` | `MEASURED` (2026-11-10, PSP-3000, boot 176, `9426722a`; 223 records) | #326: vdiv.p/.t/.q, vsin/vcos/vrcp .p/.t/.q, vrsq.q, vsqrt.q, vocp.s/.q, the .p/.t dot and matrix forms over finite order-sensitive, NaN, inf and denormal cells, and vidt.q/.p into every column and row register of one matrix. |
| `vfpu-reserved-widths` | `PSP-VFPU-RESERVED-001` | `MEASURED` (2026-11-10, PSP-3000, boot 182, `c6abab53`; 9 records; POWER RISK: reserved encodings; owner present) | #326: hand-encoded vus2i.t/.q and vs2i.t/.q words (refused by psp-as) over a sentinel image, M200 and C000 recorded. No word raised an exception; at .t and .q each form wrote what its .p form writes, four lanes from two source words. |
| `vfpu-prefix-forms` | `PSP-VFPU-PREFIX-002` | `MEASURED` (2026-12-27, PSP-3000) | #326: 69 VFPU forms that `vfpu-prefix-state` left out (sorts, butterflies, averages, conversions, colour packing, the random unit, cross and matrix products, conditional moves), each under eight `vpfxs`, eight `vpfxt` and eight `vpfxd` or combined cells. Case 293, 488 records and the done record. |
| `vfpu-prefix-widths` | `PSP-VFPU-PREFIX-003` | `MEASURED` (2026-12-28 UTC, PSP-3000, boot 463, `749df4a373fb`) | #326: the cells of `vfpu-prefix-forms` for 66 more words: the pair, triple and matrix widths of the forms of `vfpu-prefix-forms`, the forms that no record had with a prefix (`vsbz.s`, `vlgb.s`, `vdet.t`, `vdet.q`, `vcst`), and `vcrsp.t` and `vqmul.q` written over an operand. Case 298, 467 records and the done record. |
| `vfpu-prefix-rest` | `PSP-VFPU-PREFIX-004` | `MEASURED` (2026-12-29 UTC, PSP-3000, boot 504, XMB context, `66c2337765be`; 379 records and the done record, all PASS, acceptance-eligible) | #326: the prefix cells that "VFPU prefixes pspautotests records" had listed as refused, extended by rule or taken from PPSSPP, and `vsbz.s` and `vlgb.s` over 32 words. Case 303, 379 records and the done record. The rules are under [VFPU prefix forms](#vfpu-prefix-forms). |
| `vfpu-overlap` | `PSP-VFPU-OVERLAP-001` | `MEASURED` (2026-12-31 UTC, PSP-3000, boot 521, `e20d332368cc`; 66 records including done, acceptance-eligible) | Case 309, #326. 13 branch pairs and 683 overlap and prefix cells. Both initial values fall through for mtvc-bvf-4 and -5. Boot 520 matched but its tree was dirty and is excluded. |
| `mpeg-ycbcr` | `PSP-MPEG-YCBCR-001` | `NOT_RUN` (not registered; captured three times, PSP-3000, firmware 6.6.1: 2026-11-07 boot 145, 2026-11-08 boot 152 and 2026-11-12 boot 202 in the game context; rerun required; the probe prints `test_id=PSP-MPEG-001` and the cell is registered here as `PSP-MPEG-YCBCR-001`) | Each mode begins from a fresh stream, ringbuffer and MPEG context. The capture measured mode 2 (query 128, a 128-byte header after a decode, a CSC of zero pixels), the CSC y and h refusals and the 16-bit CSC output (#302). Mode 3's second decode never returned on boot 145 and again on boot 152 (the first returned 0 and left a 16-byte header over a black 4:2:0 frame); the probe now bounds each mode 2 and 3 decode with a 3 s helper thread and stops making MPEG calls after a block. On boot 202, at `3872796c` with that bound, mode 3's first decode returned 0 and the second again did not return: the bound recorded `0x800201a8`, and the CSC and decode-stop cells were not called. That envelope is not acceptance-eligible either: the probe still prints the earlier `RC` status, its completion contract is unregistered and its module was not proven unloaded. The console powered off during the Nakagawa Link reset that followed it. |

### Proposed HLE probes for #2807

Issue #6301 adds the following single launches. The table distinguishes eligible runs from open questions.
Leave out 319 and 324 through 335 when unattended. Use a fresh boot for each case.
Each starts with the known zero of `misc-printf`. A missing answer, timeout or fault is no return.

| Case | Evidence id | Hardware status | Question |
| --- | --- | --- | --- |
| `hle-mpeg-atrac` | `PSP-HLE-310` | `PLANNED` | Time both AU getters, both video decoders, ATRAC decode, CSC and copy. |
| `hle-printf` | `PSP-HLE-314` | `MEASURED` (2026-12-31 UTC, PSP-3000, boot 523, `e20d332368cc`; 3 records including done, acceptance-eligible) | Control 0. Answer 3, outputs `0 3 4 0 0 0 0 0`. StdioForKernel printf returned lengths 3, 4 and 0. Done count 2. |
| `hle-callback-nids` | `PSP-HLE-315` | `MEASURED` (2026-12-31 UTC, PSP-3000, boot 522, `e20d332368cc`; 3 records including done, acceptance-eligible) | Control 0. Answer 0, outputs `3 0 0 0 0 0 0 0`. Only CreateCallback matched, in both ThreadMan libraries. Neither target was called. Done count 2. |
| `sas-grain-step` | `PSP-HLE-316` | `PLANNED` | Compare Init and SetGrain at 64, 96 and 128 samples. |
| `hle-mpeg-size` | `PSP-HLE-317` | `PLANNED` | Check the size word of the RAM movie. |
| `hle-atrac-end` | `PSP-HLE-318` | `PLANNED` | Check a live ID across EndEntry and repeat when idle. |
| `hle-icache` | `PSP-HLE-319` | `CAPTURED` (2026-12-31 UTC, PSP-3000, boot 524, XMB context, `e20d332368cc`) | Crash-prone. FAIL, then PSPLink stopped responding until the next boot. Ineligible and unmeasured. Owner present. Revised probe checks InvalidateAll and only looks up ClearAll. It hasn't run. |
| `hle-icache-range` | `PSP-HLE-320` | `MEASURED` (2027-01-01 UTC, PSP-3000, boot 525, `e20d332368cc`; 3 records including done, acceptance-eligible) | Control 0. Answer 0 for one aligned 64-byte line, outputs `0 0 0 0 0 0 0 0`. No crash. That build had no link check. Done count 2. |
| `hle-loadexec` | `PSP-HLE-321` | `MEASURED` (2027-01-01 UTC, PSP-3000, boot 526, `e20d332368cc`; 3 records including done, acceptance-eligible) | Control 0. Answer `0x80020149` for a missing file on `ms0:`, asked by a PSPLink program in the XMB. What a game booted from its disc gets stays open. Done count 2. |
| `hle-module-id` | `PSP-HLE-322` | `PLANNED` | Load hle_nostart_helper.prx by descriptor and unload without starting. |
| `hle-mpeg-restart` | `PSP-HLE-323` | `PLANNED` | Count pictures after reopen, stop and decoder flush. |
| `hle-mpeg-unreg` | `PSP-HLE-324` | `PLANNED` | Crash-prone. Unregister the same stream twice on a live handle. |
| `hle-printf-null` | `PSP-HLE-325` | `PLANNED` | Crash-prone. NULL format on a linked user export only. |
| `hle-printf-bad` | `PSP-HLE-326` | `PLANNED` | Crash-prone. Unmapped format on a linked user export only. |
| `hle-kprintf-null` | `PSP-HLE-327` | `PLANNED` | Crash-prone. NULL kernel print format. |
| `hle-kprintf-bad` | `PSP-HLE-328` | `PLANNED` | Crash-prone. Unmapped kernel print format. |
| `hle-mpeg-size-header` | `PSP-HLE-329` | `PLANNED` | Crash-prone. Unmapped header. |
| `hle-mpeg-size-out` | `PSP-HLE-330` | `PLANNED` | Crash-prone. Unmapped size word. |
| `hle-icache-null` | `PSP-HLE-331` | `PLANNED` | Crash-prone. NULL start. |
| `hle-icache-odd` | `PSP-HLE-332` | `PLANNED` | Crash-prone. Odd start in owned memory. |
| `hle-icache-end` | `PSP-HLE-333` | `PLANNED` | Crash-prone. Range across the end of RAM. |
| `hle-loadexec-null` | `PSP-HLE-334` | `PLANNED` | Crash-prone. NULL path. |
| `hle-loadexec-size` | `PSP-HLE-335` | `PLANNED` | Crash-prone. Short parameter size and a missing file. |

310 adds the project's synthetic stereo frames to the RAM movie. Each row gives the last return,
count, minimum, twice the median, maximum (microseconds), calls in which the weaker thread ran between the two
time stamps, FNV-1a of the sorted times, a checksum of the last output and the number of calls that gave no picture.
Halve out2 to keep half microseconds. Only a complete set of 100 counts. `empty` is GetAtracAu before any put. Any
answer but `0x80618001` there is kept, and the run fails. The weaker thread ran if the call gave up the CPU at least
once, which doesn't say for how long.

Every call is checked by itself, outside the timed part. The run fails at the first getter that gives a unit of size
0, or one longer than the ring or the sound buffer, before anything decodes it. It also fails at the first RGB picture
or conversion that leaves one of the 480x272 visible pixels as the program had filled it, at planes or sound in which
no byte changed, and at a copy that differs. A video decoder gives its pictures one call late, so its first call
answers 0 without one (`PSP-MPEG-YCBCR-001`). A call that says it gave no picture is counted, and its output isn't
looked at. Two things are still required: one RGB call has to give a picture, and the last call for planes has to,
because the conversion and the copy read it.

The cases 310 and 314 to 335 run in parts, each on a worker of its own: the control, the question, then each unload
and, in 322, the close. All parts together have 50 seconds. When these are over, or when `sceMpegFinish` doesn't give
0, the run has failed and the PSP needs a restart. Main writes `restart-needed` to the log, prints no answer, starts no
further part, and the program refuses to unload until the PSP starts again. A worker that comes back after that can
only finish its own part, and the names of its steps may still reach the log. The log goes over USB and has no time
limit: if that blocks, the line is missing, but the program still refuses to unload.

`sceMpegFinish` answers `0x80618009` with a handle left and after an earlier finish, so a refusal doesn't show that
the library is done with the program's memory. 323 closes the library between its two handles, because both use the
same memory.

314 uses the same bridge as case 106 for valid text. PSPSDK lists printf in StdioForKernel.
325 and 326 require a user export. If absent, those inputs cannot safely be tested through the bridge.
315 tests four libraries, two of them without a control. A miss says nothing about other exports. 321 and 335
use the same missing path, so `0x80020149` from 335 too cannot establish whether the parameter size was checked.
322 needs case 197 on host0. Its unload should answer the module's UID, as in case 197.
324 uses a released stream whose storage still belongs to the live handle.

The original questions follow.

| Case | Contract being measured |
| --- | --- |
| `hle-printf` | Repeat misc-printf with `printf` (0xcab439df). Try null and unmapped formats in separate runs for both it and `sceKernelPrintf` (0x13a5abef). |
| `hle-callback-nids` | Check which library, if any, exports 0x9f9b46b9 and 0x0ed48fe2. Do not call either without a known signature. |
| `sas-grain-step` | Compare Init and SetGrain at 0x40, 0x60 and 0x80 on fresh cores. Record each result, GetGrain and the next mix length. |
| `hle-mpeg-size` | Call sceMpegQueryStreamSize with a valid synthetic header and size word, then an unmapped address for each in turn. Check for a change to the size word. |
| `hle-mpeg-atrac` | Time sceMpegGetAtracAu with and without data and sceMpegAtracDecode with a held unit. Record returns and whether a ready peer runs. |

The public PSP recording `tests/audio/blocking/errors.expected` (pspautotests 59f23c04) settles
`sceAudioOutput2ChangeLength` with a bad length and no reservation (0x80260006).
`h_FontGetGlyphImageById` was removed in 92d25e7f4. It had no registered import to probe.

### Reading the safe-scalar TLS rows

`safe-scalar` (`PSP-SAFE-SCALAR-001`) ran on 2026-11-17 (the bullet in the measured index gives its records).
This is how its sixteen TLS rows are read. Every word is a size, a return value or the difference of two addresses, never an address; a SKIP row has
its words at `0xA5A5A5A5` and measures nothing.

1. `tls-fragmentation`: out0 is the user partition's total free size minus its largest free block, before the
   probe allocates anything. `0` means the free memory is one run, so the two brackets of the next row are its
   two ends. Any other value means several free runs (or that the two calls round differently).
2. `tls-brackets`: out0 and out1 are 1 when the low and the high bracket (`0x100` bytes each) were obtained;
   out2 is the high bracket's head minus the low bracket's; out5 and out6 are how far the total and the largest
   free size fell (`0x200` each when both brackets came out of one run).
3. `tls-create-normal`, `tls-create-high`, `tls-create-high-2`: the result is 1 when the pool was created,
   else the error; out0 is the pool's footprint in the total free size.
4. `tls-place-normal`, `tls-place-high`: out2 is a fresh low block's head minus the low bracket's, out3 the high
   bracket's head minus a fresh high block's. When row 1 is `0`, a distance of `0x100` means nothing new lies at
   that end and a larger one means a pool does, the excess being its footprint (`tls-place-high` includes the
   first pool). When row 1 is not `0` these two rows are a cross-check only: a block asked from an end takes
   the first hole it fits, so a pool can lie at an end and still leave the distance at `0x100`.
5. `tls-addr-normal`, `tls-addr-high`, `tls-addr-high-2` decide the placement in every case: out1 is the
   thread's TLS block address minus the low bracket's head, out2 the high bracket's head minus that address.
   The two differ by about the size of the free memory, so the smaller one names the end the pool lies at. out5
   is the distance from the previous pool's block.
6. `tls-thread`: out2 and out3 are the second thread's block minus the main thread's in each of the first two
   pools.
7. `tls-free`, `tls-delete`: return values. `tls-cleanup`: out2 and out3 are the total and the largest free
   size at the start minus the same at the end, `0` and `0` when nothing leaked.

The runtime places a pool with attribute `0x4000` at the top of the partition, a rule it took from PPSSPP. On
2026-11-17 row 1 was not `0`, so rows 5 decided: the pool with the attribute lies directly below the high
bracket and the second one directly below the first, and the pool without it directly above the low bracket.
For the pool shape the probe used (partition 2, attribute exactly `0x4000`, four `0x100`-byte blocks, no options)
the runtime's rule is therefore PSP-measured; for every other pool with the attribute, partition 6 among them,
it stays PPSSPP-derived and is logged as such.

### PSP-HLE-ADHOCCTL-SWITCH-001 WLAN-off measurement

On 2026-12-11 (ET), case 204 ran once on a PSP-3000 with system software 6.61 and the
probe built from `bfbfc20d63b1`. Transport-write passed first. Both runs returned 0
and passed teardown. The case emitted 16 PASS rows and COMPLETE PASS. The switch
reads in the first and last rows both reported OFF. PASS records probe completion,
including calls that returned a PSP error.

| Probe row | API returns in call order |
| --- | --- |
| `adhocsw-switch-begin`, `adhocsw-switch-end` | Switch and WLAN power queries each returned `0` both times. |
| `adhocsw-load` | COMMON and ADHOC module loads both returned `0`. |
| `adhocsw-init` | NetInit `0`, empty-name Connect before ad hoc Init `0x80410B08`, AdhocInit `0`, AdhocctlInit `0`. |
| `adhocsw-handler` | AddHandler `0`, GetState `0`. |
| `adhocsw-create`, `adhocsw-create-leave`, `adhocsw-connect`, `adhocsw-connect-leave`, `adhocsw-scan`, `adhocsw-connect-empty`, `adhocsw-connect-empty-leave` | Create, named Connect, Scan, empty-name Connect, each Disconnect and each subsequent GetState all returned `0`. |
| `adhocsw-scan-info` | GetScanInfo with a NULL buffer returned `0`. |
| `adhocsw-term` | DelHandler, AdhocctlTerm, AdhocTerm, NetTerm and both unloads returned `0`. |
| `adhocsw-watchdog` | Both thread-end waits returned `0`. |
| `hle-adhocctl-switch-done` | PASS. |

### PSP-HLE-ADHOCCTL-SWITCH-001 WLAN-on measurement

On 2026-12-23 (UTC), case 204 ran once on the same PSP-3000 (system software 6.61, boot 354, XMB context) with the
WLAN switch on, built from `da2d039ac` (main), after the `transport-write` preflight. The run is acceptance-eligible:
15 PASS rows, the done record and COMPLETE PASS, and the console was idle afterwards. Both switch reads and both
power reads returned `1`. Nobody else was in range.

Every call returned what the WLAN-off table above gives, the `0x80410B08` of the empty-name Connect before ad hoc
Init included. What differs is the state and the events. Each request got one handler event, with error `0`:

| Probe row | Event | Milliseconds after the call | GetState then |
| --- | --- | --- | --- |
| `adhocsw-create` | 1 (connected) | 1,076 | 1 |
| `adhocsw-connect`, named | 1 (connected) | 3,568 | 1 |
| `adhocsw-connect-empty` | 1 (connected) | 4,042 | 1 |
| `adhocsw-create-leave`, `adhocsw-connect-leave`, `adhocsw-connect-empty-leave` | 2 (disconnected) | 104, 104 and 105 | 0 |
| `adhocsw-scan` | 3 (scan done) | 982 | 0 |

So a Connect with an empty name does what a Connect to a group nobody hosts does (#4084), and the runtime models it
so. Not measured: a Create with an empty name, and what `sceNetAdhocctlGetParameter` answers in that group. With the
WLAN switch off, an earlier capture (boot 315, `e8f144a2e`) shows event 0 (error) with `0x80410B03` at once after each
Create, Connect and Scan, and the state staying 0. The runtime answers so when the console profile's
`wlan_switch` is 0 and neither Online play nor Local play is on (`adhocctl_start` in `src/rt/hle_network.c`).

### PSP-HLE-UTILITY-DIALOG-001 captures 2026-11-12

`hle-utility-dialogs` (case 161, `tests/fixtures/psp_oracle/probe_hle_measure.c`) ran twice on 2026-11-12 (UTC) on the
PSP-3000 at `3872796c`, each in the game context (entered from the XMB by one
`nkctl --owner-present game-context` soft reset, the owner at the console and pressing nothing), each after a `transport-write` preflight. Firmware: system software 6.61
(operator-declared); PSPLink `pspver` 0x06060110, recorded as 6.6.1; custom firmware ARK-5 with cIPL, version 5.2.0
(operator-declared). Neither envelope is acceptance-eligible, so these captures establish nothing about PSP
behaviour; the values below are what was captured. Each stream is complete (24 records and the done record, out0
`0x18`) and ends COMPLETE FAIL with three blockers: "loaded module was not proven unloaded",
`PHYSICAL_INTERVENTION_REQUIRED` and a record that did not pass. Each time a dialog stayed RUNNING to the poll cap,
PSPLink then stopped answering, and the console needed a power cycle by the owner. The raw envelopes and host0 logs
stay in the private campaign directory.

- Boot 204, a UMD in the drive. The three `savedata-timing` runs (mode 22 GETSIZE on a save no game owns) each
  returned 0 from InitStart and reached NONE. Run 1 went INIT at vblank 0, RUNNING at 7, FINISHED at 125 and NONE
  at 127 (126 polls, 116 Update calls); its first ShutdownStart, at the cancel bound while RUNNING (vblank 67),
  returned `0x80110001`, and its second, at FINISHED, was accepted. Runs 2 and 3 went RUNNING at 7, FINISHED at 11,
  NONE at 13 (13 and 14 polls, 4 Update calls each, one ShutdownStart at FINISHED returning 0). The common result
  word after each run was `0x80110327`. The gamedata timing and state cells were SKIP with reason 1 (a UMD present) and `gamedata-cleanup` with reason 7. `netconf-setup`
  passed; in `netconf-timing` InitStart returned 0, the dialog went RUNNING at vblank 44 and was still RUNNING at
  the 600-poll cap (563 Update calls, last poll at vblank 616); the first ShutdownStart while RUNNING (vblank 111)
  returned `0x80110001`; a second was made at the next cancel bound, its return is not recorded, and the dialog
  stayed RUNNING; `hotspot_connected` stayed 0. Every later dialog cell was SKIP with reason 5
  (an earlier dialog stuck); `netconf-teardown` undid all 5 setup calls.
- Boot 206, the UMD removed. The `savedata-timing` runs gave the same shape (run 1: RUNNING at 7, FINISHED at 126,
  NONE at 127, a ShutdownStart at vblank 66 while RUNNING returning `0x80110001`; runs 2 and 3: RUNNING at 6 and 7,
  FINISHED at 10 and 11, NONE at 11 and 12), each ending with the common result word `0x80110327`.
  `gamedata-precheck` found no disc and no probe directory (`sceUmdCheckMedium` 0, the Dopen and the Getstat both
  `0x80010002`). In `gamedata-timing` InitStart returned 0, the install dialog went RUNNING at vblank 48 and was
  still RUNNING at the 600-poll cap (559 Update calls, last poll at vblank 615); the first ShutdownStart while
  RUNNING (vblank 114) returned `0x80110001`; a second was made at the next cancel bound, its return is not
  recorded, and the dialog stayed RUNNING; the progress word stayed 0. `gamedata-cleanup` found
  no directory to remove (its Dopen `0x80010002`). Every later dialog cell, net setup included, was SKIP with reason
  5, so no netconf or game sharing cell ran.

Every ShutdownStart these captures recorded while RUNNING (four of the six issued) returned `0x80110001`. The
runtime's utility slot now refuses ShutdownStart during INIT and RUNNING with `0x80110001` for every dialog type, as
the message dialog's measured rule does (`utility_shutdown_refused` in `src/rt/hle_utility.c`); for savedata, netconf
and gamedata while RUNNING that agrees with these captures, and for game sharing while RUNNING it agrees with the
[PSP-HLE-UTILITY-DIALOG-002 capture 2026-11-13](#psp-hle-utility-dialog-002-capture-2026-11-13). The refusals at
SHUTDOWN and at NONE are measured for netconf and game sharing
([captures of 2026-12-01](#psp-hle-utility-dialog-003-and-004-captures-2026-12-01)); the other cells stay UNMEASURED.
An acceptance-eligible run is needed before any of the RUNNING answers is a measured claim (#1386).

### PSP-HLE-UTILITY-DIALOG-002 capture 2026-11-13

`hle-utility-netconf-sharing` (case 166, `tests/fixtures/psp_oracle/probe_hle_measure.c`) ran once on 2026-11-13 (UTC) on
the PSP-3000, boot 211, in the game context (entered from the XMB by one `nkctl --owner-present game-context` soft
reset, the owner at the console), built from `e8b9b0cd5`, a descendant of this tree's base whose
`tests/fixtures/psp_oracle` sources and `tools/psp_oracle/parse_golden.py` are identical to this tree's. Firmware: system
software 6.61 (operator-declared); PSPLink `pspver` 0x06060110, recorded as 6.6.1 in the game context; custom
firmware ARK-5 with cIPL, version 5.2.0 (operator-declared, not read by a tool); PSPLink built from
`pspdev/psplinkusb` `7a0035d9`. The envelope is not acceptance-eligible: the loaded module was not proven unloaded
and the console needed a power cycle. The capture is therefore `CAPTURED`, establishes nothing about PSP behaviour,
and no cell is MEASURED; the values below are what it shows. The raw envelope and host0 log stay in the private
campaign directory.

- The sharing net setup returned 0 for all five calls.
- Game sharing InitStart returned 0. The status went NONE, then INIT at vblank 0, then RUNNING at vblank 44, and
  stayed RUNNING to the 600-poll cap.
- The first ShutdownStart, sent while RUNNING at vblank 111, returned `0x80110001`; 2 ShutdownStart calls were made
  in all, and the dialog stayed RUNNING.
- The common result word (+0x1c) and the sharing result word (+0x4c) both read `0x80110703`.
- The sharing teardown returned 0 for all five calls.

No netconf cell ran: the case runs netconf only if game sharing does not stick, so this capture shows nothing about
the netconf dialog.

### PSP-HLE-UTILITY-DIALOG-003 and 004 captures 2026-12-01

`hle-utility-attended-netconf` (case 189, records `netconf-*`) and `hle-utility-attended-sharing` (case 190, records
`sharing-*`), both in `tests/fixtures/psp_oracle/probe_hle_measure.c`, each ran once on 2026-12-01 (UTC) on the
PSP-3000, one launch per boot, with the owner at the console and the WLAN switch on. Both were built from
`52732dfa8` (branch `oracle/psp-night-20261130`), whose dialog section of `probe_hle_measure.c` differs from this
tree's only in that it draws a frame under the dialog. Firmware: system software 6.61 (operator-declared); PSPLink
v3.2.1, firmware word 0x06060110 in the game context; custom firmware ARK-5 with cIPL, version 5.2.0
(operator-declared, not read by a tool). Each stream has 4 records and the done record, all
PASS, and both envelopes are acceptance-eligible. The values below are the ones the owner published on #1386; the raw
envelopes and host0 logs stay in the private campaign directory. Vblanks are counted from InitStart.

| | Netconf, action 0 (boot 278) | Game sharing (boot 280) |
| --- | --- | --- |
| What the person did | Circle (Back) in the dialog | Circle as the dialog appeared; the dialog then showed a communication error |
| INIT, RUNNING, FINISHED, SHUTDOWN, NONE at vblank | 0, 44, 185, 186, 188 | 0, 44, 150, 151, 153 |
| Common result word (+0x1c) | 1 | `0x80110703` |
| Sharing result word (+0x4c) | not part of the block | `0x80110703` |
| ShutdownStart at FINISHED | 0 | 0 |
| ShutdownStart at SHUTDOWN and at NONE | `0x80110001` | `0x80110001` |

The calls are `sceUtilityNetconfInitStart`, `sceUtilityNetconfGetStatus`, `sceUtilityNetconfUpdate` and
`sceUtilityNetconfShutdownStart`, and `sceUtilityGameSharingInitStart`, `sceUtilityGameSharingGetStatus`,
`sceUtilityGameSharingUpdate` and `sceUtilityGameSharingShutdownStart`.

What they do not show: one console and one run of each; no other netconf action; no access point selected and no
receiver for the shared program; how long a dialog stays FINISHED before ShutdownStart, because the probe calls it at
once.

An earlier launch of case 189 (boot 276, `5ee0e15bb`) found two faults in the probe. A utility dialog draws only on
top of a frame the program scans out, and standalone PSPLink scans none out, so the dialog ran behind a black screen
where nobody could dismiss it. The probe then called ShutdownStart while the dialog was RUNNING. That call never
returned, and the console left USB and powered itself off. The attended cases (189–191) now skip ShutdownStart
while RUNNING. Cases 161 and 166 still make that call if they reach a running netconf dialog.
The attended probe does not draw the frame yet, because the code of `52732dfa8` waits for the GE without a bound.
The gamedata install case (191) needs that frame before it can run.

### PSP-HLE-SAVEDATA-NODATA-001 capture 2026-11-10

`hle-savedata-nodata` (case 180, `tests/fixtures/psp_oracle/probe_hle_measure.c`) ran once on 2026-11-10 (UTC) on the
PSP-3000, boot 183, in the game context (standalone PSPLink), at `dbb47db4`, an ancestor of this tree. Its
`probe_hle_measure.c` differs from this tree's in one place only: the synthetic 16-byte key is a byte array there
and the text `NKPROBE01KEY0001` here (`f7607bce`), so the bytes the probe passes at +0x5dc are the same; its
Makefile CASE lines are identical to this tree's. Firmware: system software 6.61 (`flash0:/vsh/etc/version.txt`:
`release:6.61:`, `system:58401@release_661,0x06060110:`); PSPLink `pspver` 0x06060110, which the runner records as
6.6.1 and which `pspver` prints in the game context on this boot (0x06060010 in the XMB context); custom firmware
ARK-5 with cIPL, version 5.1.0 (operator-declared, not read by a tool). The stream has 35 records, 34 PASS and 1
SKIP (`nodir-delete`, result 2: an earlier dialog timed out), and ends COMPLETE FAIL. The envelope is not
acceptance-eligible; its blockers are "loaded module was not proven unloaded", "PHYSICAL_INTERVENTION_REQUIRED" and
"one or more scalar result records did not pass". The capture is therefore `CAPTURED` and establishes nothing about
PSP behaviour; the values below are what it shows. A rerun of this revision would end the same way: the LOAD
(mode 2) dialog of a missing save stays VISIBLE because the probe draws no frame, and `nodir-delete` after it is
then skipped. LOAD and DELETE (mode 10) have to move into a case of their own before states A to C can give an
acceptance-eligible envelope that confirms these values. The raw envelope, host0 log and decode stay in the private campaign
directory.

The `nodir-load` cell (mode 2 LOAD of the missing save `NODIR`, owner present) went INIT then VISIBLE and stayed
VISIBLE for its whole 1790-poll bound, with 1752 `Update(1)` calls. The probe draws no frame; the operator reports
that the screen stayed black and that cross presses had no effect. Its one ShutdownStart returned `0x80110001`, the
common result and bind words kept their presets, and no further savedata call was made, so `nodir-delete` (mode 10)
did not run. After the stream the teardown check found a leaked thread and a changed module set. The PSPLink shell
still answered, but after the recovery's PSPLink reset it no longer answered `ver`, and the console needed a manual
power cycle.

How to read it. Every other dialog went INIT, VISIBLE, QUIT, NONE, with InitStart and ShutdownStart returning 0.
"Preset" means the probe's fill (`0xa5a5a5a5` for words, `0xA5` for buffer bytes) was still there. The bind word
(+0x34) kept its preset in every cell except AUTOLOAD, READDATASECURE and FILES of the real save, which wrote
`0x3fd` (1021). `sceIoGetstat` returns `0x80010002` for a missing path. Free-space figures are not reproduced here.

- *No save (`NODIR`):* AUTOLOAD (0) `0x80110307`; READDATASECURE (15), READDATA (16), ERASESECURE (19), ERASE (20)
  and DELETEDATA (21) `0x80110327`; AUTODELETE (9) `0x80110347`; GETSIZE (22) `0x80110327`, as
  `PSP-HLE-SAVEDATA-GETSIZE-001` measured. dataSize was never written and no read buffer byte changed. SIZES (8)
  `0x801103c7`, with the msData used block left at its preset. LIST (11) 0, resultCount 0, the entries untouched.
  FILES (12) `0x80110327`, with the secure, normal and system counts all left at the preset (not zeroed), every
  entry untouched and the three list pointers kept. The directory did not exist before or after any cell.
- *A directory without PARAM.SFO (`NOSFO`, holding the probe's 16-byte `DATA.BIN`):* AUTOLOAD `0x80110306`;
  READDATASECURE, READDATA, FILES and ERASE `0x80110326`, leaving dataSize, the read buffer, the FILES counts and
  entries, and `DATA.BIN` as they were. SIZES 0, msData used block 2 clusters, 128 KB ("128 KB"), 64 ("64 KB").
  LIST 0, resultCount 0. DELETEDATA 0, after which `DATA.BIN` and the directory were gone; AUTODELETE then
  `0x80110347`.
- *A save AUTOSAVE made (`DATA`):* AUTOSAVE (1) 0, making `DATA.BIN` and `PARAM.SFO` (dataSize stayed at the 0x400 the probe passed). AUTOLOAD and
  READDATASECURE 0, dataSize 0x400 and the probe's 1 KiB back, the first sfoParam title word "NK p". SIZES 0, msData
  used block 3 clusters, 192 KB ("192 KB"), 96 ("96 KB"). LIST 0, resultCount 0. FILES 0: 1 secure entry
  (st_mode `0x21ff`, st_size 0x400), 0 normal entries (the list untouched) and 1 system entry (st_mode `0x21ff`,
  st_size 0x1330). ERASE of `NOFILE.BIN`, a file not in the save, `0x80110329`, `DATA.BIN` kept. AUTODELETE 0,
  after which the directory was gone.
- *Sizes:* SIZES and GETSIZE report a 0x10000-byte cluster. SIZES' usedData block for the 1 KiB request read 3
  clusters, 192 KB and 96 in every state.
- *Cleanup:* the precheck listed `ms0:/PSP/SAVEDATA` to its end and found no `NKPROBE01*` directory. `NKPROBE01NODIR`
  was never created; `NKPROBE01NOSFO` was removed by DELETEDATA, so the probe's own remove and rmdir returned
  `0x80010002`; `NKPROBE01DATA` was removed by AUTODELETE, so `data-cleanup` had nothing to remove. Every final
  `sceIoGetstat` of the three directories returned `0x80010002`: no probe directory was left on the Memory Stick.

Not shown: mode 10 DELETE of a missing save; what mode 2 LOAD returns after a button press; FILES on a directory
the utility cannot read (the probe does not construct one); any of this in the XMB context.

*Rerun of 2026-12-01 (UTC), boot 286, `fac96bf41` (branch `oracle/psp-night-20261130`), the same console and context.*
That revision draws a frame at every poll, which this tree's does not do yet, so its last two dialogs show and a
person can dismiss them. All 35 records were PASS and the envelope is
acceptance-eligible. LOAD (mode 2) of the missing save said there was no data and offered only Back; after Circle it
ended with `0x80110307`, INIT, VISIBLE, QUIT, FINISHED, NONE in 1338 polls. DELETE (mode 10) did the same and ended
with `0x80110347` after 575 polls. Both are the codes the runtime already gives (`src/rt/savedata.c`). The owner
published these on #1386 together with the statement that every unattended cell matched the shape of the capture above;
the row stays `CAPTURED` until the rerun's own per-cell values are entered here.

### PSP-SAS-002 capture 2026-11-10

`sas-adsr` (case 152, `tests/fixtures/psp_oracle/probe.c`) ran once on 2026-11-10 (UTC) on the PSP-3000, boot 185, in the
game context (standalone PSPLink), at `74acbe42`, an ancestor of this tree whose `sas-adsr` section of `probe.c` and
Makefile CASE and LIBS lines are identical to this tree's, apart from the two AV-module unloads after the done record
added on 2026-11-11, which run after every record. Firmware: system software 6.61 (`flash0:/vsh/etc/version.txt`:
`release:6.61:`, `system:58401@release_661,0x06060110:`); PSPLink `pspver` 0x06060110, which the runner records as
6.6.1; custom firmware ARK-5 with cIPL, version 5.1.0 (operator-declared, not read by a tool). The stream is
complete: 696 records, all PASS, and COMPLETE PASS, after a `transport-write` preflight. The envelope is not
acceptance-eligible: its one acceptance blocker is "loaded module was not proven unloaded" (the teardown found the
post-unload module set different from the one before the launch), and the runner's recovery then reset the PSP to
boot 186. The capture is therefore `CAPTURED` and establishes nothing about PSP behaviour. The raw envelope, host0
log and decode stay in the private campaign directory.

It is the first run of the current status encoding, which writes `PASS` or `ERROR` where the 2026-11-05 run of the
earlier source revision wrote `RC`. The two streams have the same 696 case ids, and every record has the same result
and out words in both. The values described in `tests/fixtures/psp_oracle/README.md` are therefore what both runs show. The
case used to keep AVCODEC and SASCORE loaded (as `sas-init` does), so the module set after it always differed from
the one before the launch. Since 2026-11-11 it unloads SASCORE, then AVCODEC, after its done record. The 2026-11-13
(UTC) rerun on boot 208 at `06a6c942c` passed the runner's teardown check and is acceptance-eligible; its 696 records
equal this capture's, so it measures the values above (see the `sas-adsr` run in the measured-to-date index).

### PSP-SAS-003 capture 2026-11-07

`sas-mix` (case 155, `run_sas_mix` in `tests/fixtures/psp_oracle/probe.c`) ran once on 2026-11-07 on the PSP-3000, boot
146, in the game context, at `979de58f`, a pre-publication commit whose `sas_mix` functions, tables and constants in
`probe.c` and whose Makefile CASE and LIBS lines are identical to this tree's, apart from the two AV-module unloads
after the done record added on 2026-11-11, which run after every record. Firmware: system software 6.61
(`flash0:/vsh/etc/version.txt`, read on 2026-11-10: `release:6.61:`, `system:58401@release_661,0x06060110:`); PSPLink
`pspver` 0x06060110, which the runner records as 6.6.1 and which `pspver` prints in the game context (0x06060010 in
the XMB context); custom firmware ARK-5 with cIPL, version 5.1.0 (operator-declared, not read by a tool). The stream
is complete: 205 records (204 cells and the done record, out0 `0xcc`), all PASS, COMPLETE PASS, after a
`transport-write` preflight. The envelope is not acceptance-eligible: its one acceptance blocker is "loaded module
was not proven unloaded" (the teardown found the post-unload module set different from the one before the launch),
and the runner's recovery then reset the PSP to boot 147. This capture alone established nothing about PSP
behaviour; the 2026-11-12 run measures the values below. The case kept AVCODEC and SASCORE loaded, so the module set
after it differed.

A second capture on 2026-11-11 (UTC), boot 191, game context, at `a39f7a14c` (the same `sas_mix` source as
`979de58f`), after the custom firmware update to ARK-5 5.2.0 (operator-declared; `pspver` 0x06060110, recorded as
6.6.1; PSPLink built from `pspdev/psplinkusb` `7a0035d9`), gave the same 205 records with the same result and out
words, all PASS, COMPLETE PASS. It is not acceptance-eligible, with three blockers: the same module blocker (54
modules after the unload against 52 before the launch), "source worktree is dirty" (the runner ran from a worktree
with uncommitted edits, so `a39f7a14c` is the commit the probe reported, not a clean-source binding) and
`PHYSICAL_INTERVENTION_REQUIRED`; the runner's recovery then could not get a PSPLink reply, so the Nakagawa Link
watchdog reset the PSP to boot 192. Since 2026-11-11 the case unloads SASCORE, then AVCODEC, after its done record,
so a rerun can pass the teardown check. That rerun ran on 2026-11-12 (UTC), boot 197, game context, at `3872796c`,
ARK-5 5.2.0 (`pspver` 0x06060110, recorded as 6.6.1): the same 205 records with the same result and out words, all
PASS, COMPLETE PASS, acceptance-eligible with 0 blockers, and the teardown found the module set the launch started
from. It was the first run of the unload itself; that unloading SASCORE while a SAS core is initialised succeeds is
shown only by that teardown, not by a record. The raw envelopes, host0 logs and decode stay in the private
campaign directory.

The voice is a flat VAG of sample `0x0700`, whose full-scale output is `0x06fe`.

- *Volume:* with no `__sceSasSetVolume` after `__sceSasInit`, the dry and send planes all peak at `0x06fe` (mode
  0 and raw mode 1). `__sceSasSetVolume` with 0 on all four sides is silent, 0x800 gives `0x037f`, and
  (0, 0, 0x1000, 0x1000) in raw mode leaves the dry planes 0 and the send planes at `0x06fe`. -0x1000 on any side
  returns 0 and plays inverted (`0xf901`); +0x1001 and -0x1001 on any side return `0x80420018` and keep the
  previous volume (0x800). A second `__sceSasInit` after SetVolume 0x800 restores `0x06fe`.
- *`__sceSasCoreWithMix`*, output mode 0, caller PCM (i - 256) * 97 per sample, no voice keyed: (0x1000, 0x1000)
  returns 0 and leaves the buffer unchanged; (0x800, 0x800) returns 0 and halves it (`0x9f00` becomes `0xcf80`);
  (0, -0x1000), (0x2000, 0x3000) and (0x7fffffff, 0x80000000) return `0x80420018` and leave it untouched. With
  one voice keyed at 0x1000, (0, 0) returns 0 and leaves the voice alone (`0x06fe`), and (0x1000, 0x1000) the
  sum (`0x9f61` + `0x06fe` = `0xa65f`). In raw mode (output mode 1), (0x1000, 0x1000) returns `0x80000004` and
  leaves the buffer untouched.
- *Pitch:* every `__sceSasCore` returned 0, the envelope height was `0x3ff00000`, `__sceSasGetEndFlag`
  returned `0xfffffffe`, and the output starts with 33 zero samples. A stepped VAG whose block b holds
  ((b % 15) - 7) << 8 gives 28 output samples per block at pitch 0x1000; at 0x1800, blocks of 18 or 19 samples
  with an in-between sample at some block ends (-1663 between -1791 and -1535), 28 / 1.5 on average; at 0x2a00,
  10 or 11 (28 / 2.625 on average). A PCM ramp of 8 * i rises 8 per output sample at pitch 0x2000 and 4 per
  output sample on average at 0x0800.

### PSP-SAS-005 capture 2026-12-25

`sas-key` (case 218, `run_sas_key` in `tests/fixtures/psp_oracle/probe.c`) measures #5651: a voice is keyed on, with a
sound or without one, another sound is set with no key-off, two grains run, the voice is keyed on again and two more
grains run. The run itself is described above, under "PSP-3000 single-case run of `sas-key`". The tables and the
samples below are the words of the run that this project uses; the rest stays with the raw log, which is private.

| Cell | Setter (out6) | End flag after it (out9) | Second key-on (out10) | First sample heard after the setter (out14) | After the second key-on (out15) |
| --- | --- | --- | --- | --- | --- |
| `play-vag` | 0 | `0xfffffffe` | `0x80420016` | 0 | not entered |
| `play-pcm` | 0 | `0xffffffff` | 0 | `0xffffffff` (none) | `0x21` |
| `wait-vag` | 0 | `0xfffffffe` | `0x80420016` | `0x21` | not entered |
| `wait-core-vag` | 0 | `0xffffffff` | 0 | `0xffffffff` (none) | `0x21` |

| Cell | Height before the setter (out5) | Right after it (out7) | After its two grains (out8) | At the end (out11) | End flag at the end (out12) |
| --- | --- | --- | --- | --- | --- |
| `play-vag` | `0x3ff00000` | `0x3ff00000` | `0x3ff00000` | `0x3ff00000` | `0xfffffffe` |
| `play-pcm` | `0x3ff00000` | `0x3ff00000` | 0 | `0x3ff00000` | `0xfffffffe` |
| `wait-vag` | 0 | 0 | `0x3ff00000` | `0x3ff00000` | `0xfffffffe` |
| `wait-core-vag` | 0 | 0 | 0 | `0x3ff00000` | `0xfffffffe` |

- *`play-vag`, a VAG set over a playing VAG:* the voice stays on and its key stays down. All 32 samples of `-set` and
  all 32 of `-key` are `0x06fe`. That is the level of the first sound: its samples are all `0x0700`, and at the
  envelope height `0x3ff00000` (PSP-SAS-003) `0x0700` comes out as floor(1792 * 1023 / 1024) = `0x06fe`. The new sound
  has another value in every 28 samples, so none of it is heard. Whether the first sound plays on or its last sample
  is held does not show here, because every sample of it is the same; PSP-SAS-006 below shows that it plays on, and
  what comes at its end.
- *`play-pcm`, a PCM sound set over a playing VAG:* silence, and the key is up. The height is still at the top right
  after the setter and 0 after the two grains. The second key-on starts the PCM ramp (`0x1000` + 8 i) at its start:
  `0000 0000 0000 107b 10fb 117b 11fb 127b`, every 16th sample.
- *`wait-vag`, a key-on without a sound, then the VAG with no grain in between:* the sound starts by itself after 33
  zeros, from block 0 (`f901`, which is -`0x0700` at that height), and the key stays down.
- *`wait-core-vag`, the same with two grains in between:* silence, and the key is up. The second key-on plays the VAG
  after 33 zeros.

### PSP-SAS-006 capture 2026-12-26

`sas-next` (case 219, `run_sas_next` in `tests/fixtures/psp_oracle/probe.c`) goes past the end of the first sound
(#6062). Its first sound is a VAG of 32 blocks (896 samples) whose level changes from block to block: two grains,
another VAG set, four grains, a key-off, a key-on, two grains; once with a first sound that loops and once with one that
ends. The second sound has the same levels negated, so the sign names the sound. The run itself is described above,
under "PSP-3000 single-case run of `sas-next`". Every call before the key-off returned 0, `__sceSasCore` always did, and
the height right after the second setter (out6) is `0x3ff00000` in both cells.

| Cell | Height after the four grains (out7) | End flag (out8) | Key-off (out9) | Second key-on (out10) | Height and end flag at the end (out11, out12) | First sample heard after the setter (out14) | After the second key-on (out15) |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `loop` | `0x3ff00000` | `0xfffffffe` | 0 | 0 | `0x3ff00000`, `0xfffffffe` | 0 | 0 |
| `end` | 0 | `0xffffffff` | `0x80420016` | 0 | `0x3ff00000`, `0xfffffffe` | 0 | `0x21` |

Every 16th left sample, in the order they were heard:

| Part | `loop` | `end` |
| --- | --- | --- |
| `-before`, two grains | `0000 0000 0000 00ff 01ff 01ff 02ff 02ff 03ff 03ff 04fe 05fe 05fe 06fe 06fe 00ff 00ff 01ff 02ff 02ff 03ff 03ff 04fe 04fe 05fe 06fe 06fe 00ff 00ff 01ff 01ff 02ff` | the same |
| `-seta`, the first two after the setter | `03ff 03ff 04fe 04fe 05fe 05fe 06fe 00ff 00ff 01ff 01ff 02ff 02ff 03ff 04fe 04fe 05fe 05fe 06fe 06fe 00ff 01ff 01ff 02ff 02ff 03ff 03ff 00ff 01ff 01ff 02ff 02ff` | `03ff 03ff 04fe 04fe 05fe 05fe 06fe 00ff 00ff 01ff 01ff 02ff 02ff 03ff 04fe 04fe 05fe 05fe 06fe 06fe 00ff 01ff 01ff 02ff 02ff 03ff`, then six times 0 |
| `-setb`, the next two | `03ff 03ff 04fe 05fe 05fe 06fe 06fe 00ff 00ff 01ff 02ff 02ff 03ff 03ff 04fe 04fe 05fe 06fe 06fe 00ff 00ff 01ff 01ff 02ff 03ff 03ff 04fe 04fe 05fe 05fe 06fe 00ff` | all 0 |
| `-key`, two after the second key-on | `00ff 0000 0000 ff00 fe00 fe00 fd00 fd00 fc01 fc01 fb01 fa01 fa01 f901 f901 ff00 ff00 fe00 fd00 fd00 fc01 fc01 fb01 fb01 fa01 f901 f901 ff00 ff00 fe00 fe00 fd00` | `0000`, the rest the same |

- *The first sound plays on* after the setter: its levels keep changing, block by block, and no recorded sample is
  the second sound's.
- *At its end* a sound that loops goes back to its first block. One that does not loop ends as any other: silence,
  height 0, the end flag set.
- *A key-off* on the voice whose sound has ended is refused with `0x80420016`, as PSP-SAS-002 has it for a voice that its
  envelope stopped.
- *The next key-on* plays the second sound from its first block, 33 samples after the key-on.
- *The 33 samples* are the delay PSP-SAS-005 has too. It is probably why the last of the first sound's 896 samples,
  due at 928, is not heard in `end` (the record has 0 there), and why the first sample after the second key-on in `loop`
  is still the first sound's. The
  runtime plays every recorded sample.

### PSP-SAS-007 capture 2026-12-26

`sas-off` (case 220, `run_sas_off` in `tests/fixtures/psp_oracle/probe.c`) asks what a key-off answers on six kinds of
voice (#5651). The run itself is described above, under "PSP-3000 single-case run of `sas-off`". Every call before the
key-off returned 0, and so did `__sceSasCore` and the resume of the paused voice. The first and the second key-off
(out8, out10) returned `0x80420016` in all six cells, and the height right after the first (out9) is the one before it.

| Cell | The voice | Height and end flag before the key-off (out6, out7) | A grain after it (out12, out11) | A key-on then (out13) | First sample after that (out14) |
| --- | --- | --- | --- | --- | --- |
| `never` | has a VAG, never keyed on | 0, `0xffffffff` | the same | 0 | `0x21` |
| `pcm` | a PCM sound set over the playing VAG, two grains before | 0, `0xffffffff` | the same | 0 | `0x21` |
| `release` | keyed off a grain before | `0x3bf00000`, `0xfffffffe` | `0x37f00000`, `0xfffffffe` | 0 | 0 |
| `paused` | paused while it plays, resumed after the key-offs | `0x3ff00000`, `0xfffffffe` | the same | `0x80420016` | 0 |
| `bare` | no sound, never keyed on | 0, `0xffffffff` | the same | 0 | none |
| `wait-core` | keyed on without a sound, two grains before | 0, `0xffffffff` | the same | 0 | none |

- *A refused key-off changes nothing:* the release goes on at its rate, and the paused voice still has its key down
  after the resume.
- *A grain lifts the key* of a voice that was keyed on without a sound: a key-off is refused and a key-on taken, as
  PSP-SAS-005 has it for a sound that is set then.
- *The first sample* comes 33 samples after the key-on, as in PSP-SAS-005 and PSP-SAS-006. In `release` the old sound is
  heard before it, fading; every recorded word is the runtime's.

### PSP-AT3-004 capture 2026-12-26

`at3-calls` (case 222, `run_at3_calls` in `tests/fixtures/psp_oracle/probe.c`) sends the sceAtrac calls a game streams and
loops with to ATRAC3 tracks built in RAM: two channels, 304-byte frames, synthetic sound (#6094). The run itself is
described above, under "PSP-3000 single-case run of `at3-calls`".

| Question | Answer |
| --- | --- |
| ids without a `sceAtracReinit` | ATRAC3plus 0 and 1, ATRAC3 2 and 3; a third of either `0x80630003`; codecs 0, `0x1002` and -1 `0x80630004` |
| an id without data | `0x80630010` to GetRemainFrame, GetNextSample, GetStreamDataInfo, AddStreamData, SetLoopNum, GetNextDecodePosition, GetLoopStatus and DecodeData; no output word is written; the release returns 0 |
| ids -1 and 6 | `0x80630005` to every call |
| `sceAtracSetData` on an 8-frame track | 0 and 16 bytes, the header, and the header with 303, 304 or 608 bytes: `0x80630011`; with 912 bytes (three frames) and the whole track: 0; zeros: `0x80630006`; on an ATRAC3plus id: `0x80630007`; again on the same id after a decode: 0, the position 0 |
| `sceAtracSetLoopNum(0)` on a track without a loop | `0x80630021` |
| after the call that sets the end flag | DecodeData `0x80630024`, 0 samples, end flag 1, the remaining frames not written; GetNextSample 0; GetNextDecodePosition `0x80630024` |
| an empty buffer with data still to come | DecodeData `0x80630023`, 0 samples, end flag 0, the remaining frames not written |
| `sceAtracGetLoopStatus` | status 1 for a track with a loop until the position has gone past the loop's end on the last pass, then 0 |
| a stream of 24 frames in a buffer of 8, looping from 5120 to 20479 of 22000 samples, one loop, no second buffer | DecodeData `0x80630012` each time; no output word is written and nothing moves |
| `sceAtracAddStreamData` | one byte more than asked for: `0x80630018`; 0 bytes, one byte or the rest: 0 |
| `sceAtracReinit(ATRAC3, ATRAC3plus)` | (1, 1), (6, 0), (0, 3), (4, 1), (0, 0) and (2, 2) return 0 and leave that many ids; (8, 0) returns `0x80000022` and leaves 6 ATRAC3 ids; (-1, 1) returns 0 and leaves none; with an id in use `0x80000021` |

The offsets, writable bytes and positions of the four ways to play a track are in
`tests/native/hle_thread_selftest.c` (`test_at3_calls_psp_at3_004`), 65 of the records word for word; the runtime gives
the same. The hashes of the samples are not compared with the runtime's.

### PSP-SAS-008 capture 2026-12-26

`sas-rest` (case 221, `run_sas_rest` in `tests/fixtures/psp_oracle/probe.c`) asks for what no other SAS case covers
(#6094). The run itself is described above, under "PSP-3000 single-case runs of `sas-rest` and `audio-chan`".

- *Limits:* `__sceSasRevParam` takes 0 to 127 for the delay and the feedback; 128, 129, 256 and -1 are refused, the delay
  first with `0x80420022`, the feedback with `0x80420021`. `__sceSasRevEVOL` takes 0 to `0x1000` (else `0x80420023`),
  `__sceSasRevType` -1 to 8 (else `0x80420020`), `__sceSasRevVON` every pair, `__sceSasSetNoise` 0 to 63 (else
  `0x80420011`), `__sceSasSetPitch` 0 to `0x4000` (else `0x80420012`). `__sceSasSetOutputmode` refuses 2 and -1 with
  `0x80420003` and keeps the mode. `__sceSasSetSimpleADSR` refuses a second word with bit 13 set (`0x80420013`). Voices -1
  and 32 answer `0x80420010`, before the value is looked at. `tests/native/hle_thread_selftest.c`
  (`test_sas_rest_args_psp_sas_008`) has every answer.
- *Pitch 0:* a VAG voice that plays is silent from the next sample on, keeps its height and goes on where it was when a
  pitch is set again; one keyed on at pitch 0 is silent and starts with the pitch. At pitch 1 the samples climb in a
  straight line from 0 to the first one (`fffd fff6 ffef`, every 8th sample).
- *Pause:* a paused voice is silent after a few samples (`fb01`, 8 samples later `ffe2`, then `ffff`, then 0) and goes on
  where it was after the resume; a key-on while it is paused answers `0x80420016`.
- *Noise (#5864):* the values 0 and 1 are silent over the 66 grains recorded. The longest run of equal samples is 514,
  130, 34, 10, 4 and 2 for the values 24, 32, 40, 48, 56 and 63. What is heard is a 16-bit register that starts at 0 and
  moves up one bit at a step. A 1 comes in where an even number of the bits `0x4e00` is set. The replay checks
  statistics for ten clocks and sample runs for five. PSP-SAS-010 below gives the timing for all 64 clocks.
- *Effects:* a click of 64 samples sent to the effect alone comes back first after 492, 122, 474, 506, 528, 624, 2094, 2094
  and 250 samples for the types 0 to 8, on both sides, and dies away over 8192 samples or more except for the types 6 and
  7, which are single echoes. The runtime models stereo reverb (#3413). Four-channel output gives the raw effect sends.

### PSP-HLE-AUDIO-CHAN-001 capture 2026-12-26

`audio-chan` (case 223, `run_audio_chan` in `tests/fixtures/psp_oracle/probe.c`) changes the format, the volumes and the
length of a regular channel (#6094). Every answer is in `tests/native/hle_thread_selftest.c`
(`test_audio_chan_psp_hle_audio_chan_001`).

- *On a channel that is not reserved:* a format answers `0x80260008`, a length `0x80260001` (a bad one `0x80260006`), a volume
  0 (a bad one `0x8026000b`), the rest length 0. Channels 8 and -1 answer `0x80260003`, a bad volume first `0x8026000b`.
- *Values:* formats 0 and `0x10`, else `0x80260007`; volumes up to `0xffff` and negative ones, else `0x8026000b`; lengths that
  are multiples of 64 from 64 to `0xffc0`, else `0x80260006`.
- *While a block of 4096 frames plays* and no thread waits, a new format and a second output are refused with `0x80260002`,
  a new length and a new volume are taken. The rest length reads 4032 right after the output and does not follow the new
  length. Once the block has played, a new format is taken.
- *Timing:* four blocks of 1024, 2048 and 64 frames take 92874, 185780 and 5824 us, mono as long as stereo.

### PSP-SAS-003 extension capture 2026-11-26

The `sas-mix` case, extended with cells for what the record above leaves open, ran once on 2026-11-26 (UTC) on the
PSP-3000, boot 237, in the game context (system software 6.61; `pspver` 0x06060110, recorded as 6.6.1; custom
firmware ARK-5 5.2.0, operator-declared), after a `transport-write` preflight: 377 records and the done record, all
PASS, COMPLETE PASS, teardown PASS. The capture is `CAPTURED`, not `MEASURED`, and no manifest record cites it. The
probe was built from `75ea7f222` plus a probe change that is on no public branch, so the added cells are not in
`tests/fixtures/psp_oracle/probe.c` or `tools/psp_oracle/parse_golden.py`, and nobody can check the commit the
envelope names. The values become manifest evidence only when the probe change is public and the case has run
again from that commit. This is one console, one boot and one run; its control is that the 204 cell records it
shares with the 2026-11-12 run equal that run's. The raw envelope stays private.

The cells are described by their arguments, not by case ids, because the public stream registers none of them.
Each used a core of grain 256 and 32 voices initialised fresh. The caller's buffer held a known ramp before the
call and was read in three 32-sample windows; "untouched" means those windows. Only the `__sceSasCoreWithMix` cells
are published here; the run's other cells (`__sceSasSetVolume` rounding, PCM pitch, and the argument checks of
other SAS calls) wait for their own change under #2807.

- *One side out of range,* output mode 0, no voice keyed: (-0x1000, 0x1000), (-1, 0x1000), (0x1000, -1),
  (-0xfff, 0x1000), (0, -0x2000), (0x1001, 0x1000), (0x1000, 0x1001), (0x1000, 0x1fff), (0x2000, 0x1000) and
  (0x1000, 0x2000) each returned `0x80420018` and left the buffer untouched. Each side takes 0 to 0x1000, and
  each of the four bounds is isolated.
- *Scaling,* output mode 0, no voice keyed: (0x555, 0xfff) and (1, 0xaab) returned 0, and every sample read was
  floor(in * volume / 4096) for its side (at volume 1, -24832 gives -7, -194 gives -1 and 21728 gives 5).
  (0x1000, 0) returned 0, left the left side unchanged and made the right side 0.
- *Raw mode* (output mode 1 at `__sceSasInit`): (0x800, 0x800) and (0, 0) returned `0x80000004`, and
  (0x2000, 0x3000) and (0, -0x1000) returned `0x80420018`, so the volume check answers before the raw-mode check.
  The buffer was untouched in all four.
- *Output mode changed after the init:* after an init in mode 0, `__sceSasSetOutputmode(1)` returned 0,
  `__sceSasGetOutputmode` returned 1, and (0x1000, 0x1000) returned `0x80000004` with the buffer untouched. After
  an init in mode 1, `__sceSasSetOutputmode(0)` returned 0, `__sceSasGetOutputmode` returned 0, and
  (0x1000, 0x1000) returned 0 with the buffer equal to the input.
- *A voice playing:* (0x800, 0x800) returned 0 and gave floor(in / 2) plus the voice's sample (1790);
  (0x2000, 0x3000) returned `0x80420018` and left the buffer untouched.
- *Voice advance:* a voice playing, two `__sceSasCore` grains (grains 0 and 1), one `__sceSasCoreWithMix` call,
  then one more `__sceSasCore`. After (0x1000, 0x1000), which returned 0 and gave the ramp plus the voice's grain
  2, the next grain was grain 3: an accepted call advances the voice by one grain. After (0x2000, 0x3000)
  (`0x80420018`), and in output mode 1 after (0x1000, 0x1000) (`0x80000004`), the buffer was untouched and the
  next grain was grain 2: a refused call of either kind does not advance the voice.

Not captured: the order of the volume and raw-mode checks against the core and address checks (an uninitialised
or misaligned core, a bad output pointer), a second console, and other firmware.

### PSP-SAS-009 and PSP-SAS-010 captures 2026-12-26

`sas-rev` and `sas-rev-set` (cases 224 and 225, `run_sas_rev` in `tests/fixtures/psp_oracle/probe.c`) send a sound of one
sample, `0x7000`, to the SAS effect and record what comes back (#3413): eight hashes over 65,536 frames for each cell, and
its first frames whole. The runs are described above, under "PSP-3000 single-case runs of `sas-rev`, `sas-rev-set` and
`sas-voice`". Every call returned 0. Heard by itself the sound is at frame 33 (`sas-rev-off`).

With a delay and a feedback of 64, for the sound sent left and sent right:

| Type | Left: first and last frame that is not 0 | Loudest | Right: first and last | Loudest |
| --- | --- | --- | --- | --- |
| 0 | 492, 8242 | 5260 | 568, 7310 | 5260 |
| 1 | 122, 7066 | 6842 | 210, 7306 | 4890 |
| 2 | 474, 11186 | 4890 | 568, 10842 | 4890 |
| 3 | 506, 65520 | 5016 | 600, 65478 | 5016 |
| 4 | 528, 65524 | 4826 | 540, 65244 | 4826 |
| 5 | 932, 65462 | 5782 | 624, 65378 | 5782 |
| 6 and 7 | 2094, 33014 | 14334 | 2094, 32998 | 14334 |
| 8 | 312, 65534 | 6764 | 250, 65532 | 8004 |

- *Every second frame.* Only the send of an odd frame goes in, counted from 0 at the first grain, and only even frames
  bring something back. The same sound one frame later is on an even frame, and it comes back as silence (`later-t0`,
  `later-t4`, `later-t6`).
- *The sides are apart.* What is sent left is heard on the left alone, and the same on the right.
- *Types 6 and 7 are one echo.* All their hashes agree, but for two pairs of cells at the start of `sas-rev-set`, where the
  volume still climbs (below). The first loud echo comes `61 + 64 * delay` frames after the sound on the left and
  `53 + 64 * delay` on the right; then there is one every `32 * delay + 8` frames, each -feedback/128 of the one before. Quieter
  samples lie around them.
- *The other types* don't use the delay and the feedback: with 0 and 0 they give what they give with 127 and 127.
- *The two switches* of `__sceSasRevVON` work each for itself: the first lets the sound itself through, the second lets
  it into the effect. An effect that sounds when the second goes off dies away as if nothing had happened: `dry-t4` has
  the eight hashes of `sas-rev-t4-l`.
- *`__sceSasRevType`* ends an effect that sounds, with the same type too (`again-t4`, `other-t4`: silence from the call on).
- *Without a type* (-1) the send comes out unchanged and at every frame. With both switches on the sound is there twice, cut
  at `0x7fff`.
- *A new volume is not taken whole.* Once in each cell both volumes of the effect go `x += (target - x) * 31 >> 5`: that of
  `__sceSasRevEVOL` on a scale of 4096, and the second switch, which scales what goes in, on one of 32. Rounding down stops
  them at 4095 and 31. A set-up without a type makes both exact. This is a fit. Every cell makes each call once, so these
  two programs don't say which call makes the step: `PSP-SAS-013` does, and with its rules one model of the effect gives
  all 84 effect cells in every hash.

The noise at all 64 values of `__sceSasSetNoise` (#5864): with the value as 4a + r, a tick comes every (`0x4000` >> a) + 1
frames from the sound's start on, and of eight ticks 4 + r move the register. What is heard is that register as a signed
sample. It has 16 bits, starts at 0 and moves up one bit; a 1 comes in where an even number of the bits `0x4e00` is set.

| r | Ticks, counted from 0, that move the register |
| --- | --- |
| 0 | 1, 3, 5, 7 |
| 1 | 1, 3, 5, 6, 7 |
| 2 | 1, 2, 3, 5, 6, 7 |
| 3 | 1 to 7 |
| any, with a value of 60 or more | 0, 2, 4, 6 |

This gives all 680 changes the 64 rows record, the first 11 of each value or as many as came in 163,840 frames.

### PSP-SAS-012 capture 2026-12-26

`sas-voice` (case 226, `run_sas_rev` in `tests/fixtures/psp_oracle/probe.c`) plays one voice without an effect and records
every sample of 41 cells, 90,624 frames, with the envelope's height beside them (#1296, #5653). The run is described above,
under "PSP-3000 single-case runs of `sas-rev`, `sas-rev-set` and `sas-voice`". Every call returned 0 but the second key-off
of `sas-voice-off`, on a voice in its release: `0x80420016`.

- *Between two samples* a PSP plays the straight line, rounded up: `a - ((-(b - a) * f) >> 12)`, with f the low 12 bits of
  the position. For a VAG the line goes from the sample before to the current one, so at pitch `0x1000` a sound is heard one
  sample behind its position. For PCM it goes from the current sample to the next, and one sample further in both when the
  last step reached no new sample. The VAG that begins 2048, 0, 14336 is heard at pitch `0x0800` as 0, 1024, 2046, 1023, 0,
  7161, 14322 from frame 32 on.
- *A PCM sound is never faster* than pitch `0x1000`: `pcm-p1800` equals `pcm-p1000`.
- *Volume and height* make one factor, `(volume * height) >> 28`, and a sample is `(sample * factor) >> 14`, both rounded
  down. The first sample heard is at the full height `0x40000000`, the next at `0x3ff00000`: a level of `0x7000` is 28672,
  then 28644.
- *A sound that plays once* ends without a fade, one sample early: the last sample of the VAG and of the PCM sound isn't
  heard.
- *A pause, and a key-on while the voice sounds,* fade what was heard: each sample has 5/8 of the factor of the one before,
  the first the full one, for 21 samples (28644, 17902, 11187, 6993, 4369 and so on to 1). In a pause the sample stands
  still, but a noise runs on; at a key-on the old sound moves on at its pitch. The envelope stands still in both. The
  resume goes on at once where the pause began, and the new sound is heard 33 frames after the key-on.
- *A PCM sound set over a VAG, and a VAG set over a PCM sound,* are silent at once, and the height is 0 after the next grain.
- *A new volume or pitch* counts from the next grain on, without a ramp.
- *Every noise voice* has a register of its own, which a key-on starts anew.
- *An exponential release ends:* the height goes to 0 at a level between `0x35fa` and `0x40cc`, most likely `0x4000`. The
  upper end is recorded (`curve-p1`), the lower one follows from the rate.

### PSP-GE-SIGNAL-001 capture 2026-11-10

`ge-signal` (case 181, `run_ge_signal` in `tests/fixtures/psp_oracle/probe.c`) ran once on 2026-11-10 (UTC) on the
PSP-3000, boot 179, in the XMB context, at `80e7c9eb`. Firmware: system software 6.61
(`flash0:/vsh/etc/version.txt`: `release:6.61:`, `system:58401@release_661,0x06060110:`); PSPLink `pspver`
0x06060010, which the runner records as 6.6.0 and which `pspver` prints in the XMB context on this boot
(0x06060110 in the game context); custom firmware ARK-5 with cIPL, version 5.1.0 (operator-declared, not read
by a tool). The stream is incomplete: the setup record and the three records of 12 of the 14 cells (`ctl`
through `rcall-al`), 37 records, 35 `PASS` and 2 `TIMEOUT` (`gsg-b00-end` and `gsg-b04-end`, the cells' own
bounded reset). The last line is the step marker `step=rjump-un`, the RJUMP cell with the unaligned offset
0x22: no record of that cell, of `rcall-un`, of the teardown or the done record followed. The last host0
write came 5.2 s after the launch, the runner's 300 s case timeout expired, the PSPLink USB device then
disappeared and the shell did not answer, and the console needed a manual power cycle. The envelope is not
acceptance-eligible: no completion marker, the loaded module not proven unloaded, the host0 round trip
failed after it, and 8 records missing. The capture is therefore `CAPTURED` and establishes nothing about PSP
behaviour; the values below are what it shows. A rerun of this revision cannot be acceptance-eligible either:
the undefined behaviours (cells `b00` and `b04`) leave the GE busy and end `TIMEOUT`, and `rjump-un` stalled the
console, with `rcall-un` after it. Case 296 keeps the other 12 cells and records the expected reset as an
outcome. The raw envelope, host0 log and decode stay in the private campaign directory.

POWER RISK: `rjump-un` stalled the console until a power cycle, and `rcall-un` never ran; neither is to be
re-run. Whether the GE, the driver or something else stalled is not shown.

How to read it. The handler words were sampled inside the GE interrupt at the call, so they belong to this
list. The marker reads after a cell are not that strong: in the XMB context the VSH's own lists write
0x55-0x57 (the setup read, before any probe list ran, was `0x54000000`, `0x55ffffff`, `0x56ffffff`,
`0x57ffffff`), so a later `0x55ffffff`, `0x56ffffff` or `0x57ffffff` is the VSH's and says nothing about the
probe's list. A read holding the cell's own value is the probe's. List states are uofw's: 0 completed, 1
queued, 2 drawing, 4 paused; `0x80000100` is the invalid-id error. Times are microseconds after the stall
release.

- *Setup:* compiled SDK version `0x06060110`. `sceGeSetCallback` returned id 1 for the handlers and accepted an
  all-NULL structure as id 2; whether the VSH holds id 0 is not shown.
- *Control (FINISH only):* the finish handler ran once (id `0x5678`, arg `0xf161`, third argument
  `0x0a0dcf98`, list state 0, 0x55 the cell's first value) at 2486 us. Across the handler calls the third
  argument is always the address of the word after the END that follows the SIGNAL or FINISH being handled,
  if the list base is `0x0a0dcf80` (an inference: no record holds the base).
- *0x01 with handlers (`b01`):* the signal handler ran once (id `0x1234`, the SIGNAL argument; arg `0x5161`;
  state 2), with marker A in 0x55 on entry and on return (1939 us, 1948 us), so marker B had not run while the
  handler ran. The finish handler ran 8 us after it returned, state 0, marker B. No `sceGeContinue`, no reset.
- *0x02 with handlers (`b02`, `b02-block`):* the signal handler ran once, state 2, with marker B already in 0x55
  on entry (4586 us), so the list ran on past the SIGNAL/END before the handler sampled it. With the handler
  held for 5 ms (`b02-block`), marker B was there at entry (16 us), the handler returned at 5018 us and the
  finish handler ran only after that, at 5026 us. No `sceGeContinue`, no reset.
- *0x03 with END 2 (`b03`):* the signal handler ran once at 1646 us, state 4, marker B in 0x55, its third argument
  past the END of the FINISH (word 9); the FINISH at word 8 did not call the finish handler. The list read
  queued (2 polls) and then paused (98 polls), with the cell's own values in 0x54-0x57. `sceGeContinue`
  returned 0; the list then completed and the finish handler ran once at 132768 us (state 0, third argument
  past word 26). 0x54 then held the bad-return marker of word 24: after the continue the list ran on from word
  10 to the FINISH at word 25. No reset.
- *NULL-handler id 2 (`b01-nocb`, `b02-nocb`, `b03-nocb`):* no handler ran. 0x01 and 0x02 completed without a
  continue; 0x03 paused (2 queued, 98 paused polls) until `sceGeContinue`, which returned 0, and then ran on to
  word 24 (`0x540bad07`).
- *Undefined 0x00 and 0x04 (`b00`, `b04`):* no handler ran. Marker A ran and marker B never did (0x55 held the
  cell's marker A in every later read). The list read 2 for all 200 polls, `sceGeContinue` returned
  `0x80000020`, and the GE was still busy after the 100 ms idle wait; the probe's `sceGeBreak(1)` reset returned
  0 and `sceGeDrawSync(1)` then read 0 (`TIMEOUT`).
- *RJUMP, offset 0x20 (`rjump-al`):* no signal handler call. The finish handler ran once at 22 us with word
  14's marker in 0x55, its third argument past word 16. 0x54 still held the cell's first value afterwards, so
  word 7 (the word after the SIGNAL/END) did not run. 0x56 and 0x57 read the VSH's values, so whether words 12
  and 13 ran is not shown: the capture does not separate a target of word 12, 13 or 14.
- *RCALL, offset 0x20 (`rcall-al`):* no signal handler call. Word 14 ran (the finish handler's 0x55, at 36 us),
  and the RET returned to word 7: 0x54 then held word 7's marker, and the finish handler's third argument was
  past word 9, not past the bad-return sublist, so no stale stack slot was used. Words 12 and 13: not shown.
- *Completed lists:* `sceGeListSync(qid, 1)` read 0 for 0 to 9 polls and then `0x80000100` for the rest of the
  100 ms, though the probe never called `sceGeDrawSync(0)`; whether the VSH's own calls freed the slot is not
  shown.

Not shown: what an unaligned RJUMP or RCALL offset does; which of words 12 and 13 a jump ran; 0x01 under a
compiled SDK version of 0x02000010 or lower; the teardown (marker restore, `sceGeUnsetCallback` results);
more than one call of a handler (no count exceeded 1); the meaning of `0x80000020`; any of this in the game
context.

### PSP-HLE-PSMF-PLAYER-001 capture 2026-12-26

Case 261 (`hle-psmf-player`, #6094), PSP-3000, firmware 6.61, game context. No utility module of the console brings
`scePsmfPlayer`: `0x0304` to `0x0308` load without it, and `0x0309` to `0x030F` answer `0x80111101` (boot 402). The two
library files were the operator's own, from a disc they own, named at build time; the library's version was not recorded.

| Boot | Commit | Result |
| --- | --- | --- |
| 402 | `4c89c8d0d` | No library: 70 rows `SKIP`. |
| 406 | `4c89c8d0d` | 77 records, eligible. The case did not call `sceMpegInit`, so no player existed. |
| 410 | `e6af07f28` | 85 records, all `PASS`, no hang. Not acceptance-eligible: the teardown check found four threads (`ScePsmfPlayerMCThread`, `AbortThread`, `DecodeThread`, `ReadThread`) and about 290 KB still there. |

**The leftover.** The third player was alive when `pp-create-over` was refused, and the refusal cleared the player word. The
Delete after it then had no player to delete. That is the likely cause; a run that keeps a copy of the word would show it.

**Without a player** every call answers `0x80616001`, whatever its other arguments are (boots 406 and 410).

**Create.** The size is checked first (`0x285800 - 1` bytes: `0x80616005`), then the priority (`0x0F` and `0x6E`:
`0x80616008`), then whether `sceMpegInit` was called (`0x80618009`). A good Create took 26 to 40 ms and leaves status 1.

| Status | Calls and answers |
| --- | --- |
| 1, created | Update, Start, Stop and ReleasePsmf `0x80616001`; Break 0; GetAudioOutSize `0x2000`; ConfigPlayer loop 0 and 1, pixel mode -1, 0 and 3: 0; loop 2 and -1, pixel mode -2 and 4: `0x80616008`; keys 2 and -1 `0x80616006`; SetTempBuf 0, a second time too, and `0x80616008` for `0xFFFF` bytes; SetPsmfCB `0x800200D2` for a missing file, and 0 (5.5 ms) for the movie, also after that refusal |
| 2, movie set | SetPsmfCB, SetTempBuf, Update and Stop `0x80616001`; Break 0; GetAudioOutSize `0x2000`; Start: video codec `0x0B` `0x80616003`, video stream 9 `0x80616006`, play mode 9 `0x80616008`, then 0 |
| 4, playing | Start again 0; Update 0; ConfigPlayer 0; SetTempBuf `0x80616001`; GetAudioOutSize `0x2000`; Delete 0 (33 ms) |
| 0x200, ended | Update 0, Break 0 twice, Stop 0 and status 2; Stop again `0x80616001`; Start 0 again; ReleasePsmf 0 (1.3 ms) and status 1; again `0x80616001`; Delete 0 (29 ms) |

**Playing.** The movie has 60 pictures at 29.97 a second and no sound. One Update and one GetVideoData every 1/60 s took 123
rounds to status `0x200`. GetVideoData gave 121 pictures and refused two calls, the first with `0x8061600C`; every Update answered 0.
So each picture came about twice. PSPAutotests' `basic.expected`, with two Updates in each round, gives a new picture in every round. Both
fit one picture for two Updates. That is a reading of the two runs; no run varied it.

**A second Create over a living player** answers `0x80618005` and clears the player word. `sceMpegFinish` after it and after the Delete that found no
player answered `0x80618009`, the answer of a library that is not initialised. The cause is open. The refused Create did not end `sceMpeg` in PSPAutotests:
in `create.expected` a new Create works right after one, with no new `sceMpegInit`. Whether `sceMpegFinish` answers this while a player lives, case 260
(`hle-mpeg-lifecycle`) can show.

**Where this project's runtime differs** (`src/rt/hle_mpeg.c` on `main` `a45e344a5`). Create, SetPsmfCB, Start, Update, GetVideoData, Stop,
ReleasePsmf and Delete were driven with the same movie through the media self-test; ConfigPlayer, SetTempBuf, Break, GetAudioOutSize and the missing
file were compared by reading the code. The answers not in this table agree.

| Call | PSP | Runtime |
| --- | --- | --- |
| Create without `sceMpegInit` | `0x80618009`, after the size and priority checks | 0, a player |
| Create over a living player | `0x80618005`, the word cleared | 0, a new player |
| `sceMpegFinish` after that | `0x80618009` | 0 |
| SetPsmfCB, missing file | `0x800200D2` | `0x80616008` (read in the code, not run) |
| Start, play mode 9 | `0x80616008` | `0x80616006` |
| Start, a movie without sound, audio codec `0x0F` | 0 (PSPAutotests `start.expected`: every audio codec; case 261 used 0 only) | `0x80616003` |
| One Update and one GetVideoData a round | 60 pictures in 123 rounds, each about twice | 60 pictures in 65 rounds, each once: about twice as fast |
| Two Updates and one GetVideoData a round | a new picture in every round (PSPAutotests) | the same |
| Calls refused before the first picture | at most 2 | 3 |
| Time of SetPsmfCB, Stop, Create | 5.5 ms (from `host0:`), 0.7 ms, 26 to 40 ms | 3.1 ms, 3 ms, 20 ms |

### Movie input and end of feed

Run each case on its own boot in game context. Both revised probes are **NOT_RUN** on a PSP.

Case 160 on boots 267 and 414 reached Decode with type 0 after Open, GetEDRAM, Init and SetMemory
all returned 0. Decode returned `0x80628001` (context +8 was -6 on boot 414). The cause is still open.
FFmpeg decodes the old pictures. Its CAVLC decoder accepts macroblock type 25 and reads aligned PCM
(`libavcodec/h264_cavlc.c`). But one all-PCM slice made the first unit 196890 or 190328 bytes.
That fits the probe's 224 KiB input and 256 KiB ES buffer but exceeds the 85 KiB buffer advertised
by case 262. That size is a clue, not a measured limit on direct Decode. The old Baseline 3.0 stream
sent SPS and PPS only once and used three-byte prefixes even where ITU-T H.264 Annex B requires
a leading zero byte.

The new ladder keeps that call order and a fresh context at each step. Each unit fits 2048 bytes.
It uses four-byte start codes, a delimiter, Main 2.1 SPS (order type 2), CAVLC PPS and one IDR slice
with deblocking off. Compare `grey` (DC prediction), `one` (one PCM block), `d480` (three) and
`d464` (same pattern, narrower). The three d480 units match case 262 on boot 416 byte for byte.
That run used `sceMpeg`. If direct Decode still fails, compare the input lengths, hashes and setup
words before blaming the bitstream. The source row names the first decode with eight readable bands,
counting from zero. A picture can arrive late.

Case 263 uses four packs with the picture size table below. Only `early` queries the header.
Compare with `mpeg_feed_stopped` in `src/rt/mpeg.c`. Each row records a call, not an expected answer.

- `dry` supplies two of four packets and keeps asking for pictures.
- `more` starts the same way and puts the other two after two getters.
- `empty` supplies two of two and then asks to put zero with room left.
- `early` supplies three of the four declared packs, then puts zero after the fourth getter.
- `whole` supplies all four packs when asked for five.

For put and next, read result as Put's return. The words give the request, free slots, callback count,
packets requested by callbacks, packets supplied, total supplied and free slots after.
For get0 through get5, result is GetAvcAu's return. The words give free slots, total supplied,
PTS and DTS low words, AU bytes, attribute, Decode return (`0xffffffff` if omitted), picture count,
first pixel, frame hash and free slots after. Drain uses DecodeStop instead and records its status
in the count slot. Compare the pixel and hash with the last output before drain.

### PSP-MPEG-YCBCR-001 capture 2026-12-26

Case 262 (`hle-mpeg-ycbcr`, #302), PSP-3000, firmware 6.61, game context, boot 416, commit `e6af07f28`: 72 records and the done record, all `PASS`,
acceptance-eligible, no hang. The movie is the probe's own: 480x272, 60 pictures, three 16x16 blocks of known samples in each, whose luma
goes up by one from picture to picture. So a colour names its picture. An earlier run (boot 404, `4c89c8d0d`) decoded nothing and does not count:

**The table of picture sizes.** That movie had no private stream 2 packet. `sceMpegGetAvcAu` answered `0x80618001` for every call and wrote the first
picture's time and a size of 0. With the table, and nothing else to find the size from, it answers 0 and the size of the picture (`0x6A6`, `yc-m1-decode-1`).
The table's layout is in the comment of `mv_group` in `tests/fixtures/psp_oracle/probe_hle_measure.c`. The access unit's time is 90000 for the first
picture, which has a time stamp, and -1 for the later ones, which have none.

**Sizes and Init** (480x272 in all): mode 1 `0x2FD80` bytes, mode 2 `0x80`, mode 3 `0x2FD00`; modes 0, 4 and -1 `0x806101FE`. Mode 3 answers for wider
pictures too: 480x288 `0x32A00`, 496x272 and 512x272 `0x33000`, 720x480 `0x7E900`. Init in mode 1 writes the header with the eight plane pointers
(`yc-m1-after-init`). In mode 2 it writes all 128 bytes: 2 into words 4 to 11 and 0 into words 0 to 3 and 12 to 15; the row lists no more words (`yc-m2-after-init`). In mode 3 it fills the buffer with a black
frame, `0x10` for 480x272 bytes and `0x80` for the rest (`yc-m3-after-init`; the checksum of such a frame is the recorded one).

**Decoding.** The decoder gives a picture one call late: the first call after Create answers 0 with no picture, for `sceMpegAvcDecodeYCbCr`
(`yc-m1-decode-1`, `yc-m2-decode-1`) and, after `sceMpegAvcDecodeStopYCbCr`, for `sceMpegAvcDecode` too (`yc-direct-1`). Each stop gave one more picture
(`yc-m1-stop`, `yc-m2-stop`, `yc-direct-stop`). `yc-csc-full`, `yc-direct-picture` and `yc-m2-csc` show the pictures 1, 3 and 0 of the movie, exactly.

The recorded checksums (32-bit FNV-1a), which the media self-test holds. For a picture it runs over the 512x272 pixels of four bytes, which were filled with `0x5A`
before; for the frame of mode 3 over the buffer from byte 128 on.

| Row | Checksum | Pixels at (0, 0), (16, 16), (20, 20) and (100, 100) |
| --- | --- | --- |
| `yc-csc-full` (mode 1, picture 1) | `0x621FAE29` | `0x90`, `0x722C00`, `0xA05A0F`, `0x278A00` |
| `yc-direct-picture` (picture 3) | `0x66A07AE2` | `0x92`, `0x742E00`, `0xA35C11`, `0x2A8C00` |
| `yc-m2-csc` (mode 2, picture 0) | `0xB9D9CA63` | `0x8F`, `0x712A00`, `0x9F590E`, `0x268900` |
| `yc-m3-after-init` | `0xD684E7C5` | |

**Mode 2 holds a picture.** Its 128 bytes have no plane pointer, and `sceMpegAvcCsc` still converts the real picture (`yc-m2-csc`). The capture of boot 145 read
a black one there. Its movie was private; a movie that starts black gives the same record, so that capture does not show that nothing is converted.

**Mode 3, one decode** (`yc-m3-decode-1`): it answers 0 with no picture and leaves the buffer as Init did, and the handle can be closed after it. The
second decode, which never returned on boots 145, 152 and 202, was not made.

**`sceMpegAvcCsc`** on a mode 1 buffer:

| Range or change | Answer |
| --- | --- |
| whole picture; `{16, y, 64, 64}` for y 0, 16, 32 and 160; `{16, 0, 464, 272}`; frame width 480; `{0, 16, 480, 256}` | 0; x selects the columns, y no rows |
| x 1; w 63; y 1, 161 and 200; h 63 | `0x806101FE` |
| w 496; h 288; x -16; y -16; frame width 256; `{0, 16, 480, 272}`; a header of zeros | `0x800001FE` |
| `{0, 0, 0, 0}` | 0, nothing written |
| planes filled with `0x80`; the first and third plane pointer exchanged | 0; it reads the game's own memory |
| 5650, 5551 and 4444, `{0, 0, 64, 64}` | 0; blocks of 32 pixels, 64 pixels apart |

**Compared with this project's runtime** (`src/rt/mpeg.c` at the head of #6059): the same movie went through the same calls in the media self-test. All mode 1 rows and
all `sceMpegAvcCsc` rows agree bit for bit, checksums included (`yc-m1-picture`, `yc-csc-full` and the rest). These differ:

| Call | PSP | Runtime |
| --- | --- | --- |
| `sceMpegAvcCsc` of a mode 2 buffer | the picture | black |
| Init in mode 2 | words 4 to 11 are 2 | zeros |
| Init in mode 3 | a black frame | writes nothing |
| the first decode in mode 3 | 0, no picture | refused by name, `0x806101FE` |
| mode 3 sizes wider than 480 | as above | refused by name, `0x806101FE` |
| first `sceMpegAvcDecode` | 0, no picture; the next call gives it | the picture at once |
| size of an access unit | its bytes | always `0x840` |
| time of an access unit without a time stamp | -1 | one picture after the last |

**Runtime after #302's boot 416 checks.** Mode 2 Init and conversion and mode 3 Init now match the rows above. Mode 3 movie decoding
stays refused. The owner removed it from the issue on 28 December after the hangs. For the measured size queries, 1.5 times the
width times the height works if 496x272 uses a row of 512 pixels. Rounding all widths to 32 pixels would give the wrong answer
for 720x480. Above 480 pixels the runtime accepts only the three measured pairs. This does not extend Init.

The runtime's `sceMpegGetAvcAu` checks that the 24-byte access unit is writable and aligned to four bytes. It writes the presentation time at byte 0,
the decode time at byte 8 (high word first for both), and the picture's byte count at byte 20. A missing time stays -1. The probe
read only the low word of the presentation time and the byte count. The runtime still finds picture boundaries without a size
table. The playback clock fills gaps between stamps. After the YCbCr stop, two direct calls give no picture and then picture 3.
The direct stop gives picture 4 in the test. The PSP row records only the count. A host decoder can take longer.

### PSP-MEMEDGE-001 capture 2026-11-02

`memory-edge` (CASE 138, `tests/fixtures/psp_oracle/probe_memory_edge.c`) uses the placement helper
`tests/fixtures/psp_oracle/mem_edge.h`, which any probe source can include. It measures where
user-visible memory ends, puts a probe-owned buffer so that its last (or first) 0x100 bytes sit at
a measured edge, and records every call's outcome as data. A record exists only if the call
returned. Word layout of a call cell: return code, whether it returned, N, length, buffer bytes
changed, sink bytes or position, first changed offset, outside-edge changed bytes, guard bytes
changed, setup mask, skip reason, call pointer. A call that faults or hangs leaves the
`NAKAGAWA_PSP_STEP` before it as the last line.

The capture is `CAPTURED`: 75 records (74 cells and the done record), 33 `PASS` and 42 `SKIP`.
The runner counts a `SKIP` as a record that did not pass, so the envelope is not
acceptance-eligible. The raw stream, host0 log and runner envelope stay in the private campaign
directory.

| Measurement | Result |
| --- | --- |
| Top of user RAM (game context) | `0x0a000000`: the last high-address allocator page ends there and the pages above answer `0x800200d9`. In the VSH context the top is not page-aligned and not usable as an edge. |
| Bottom of user RAM | Not measurable from user mode: every non-allocatable page answers `0x800200d9`, so in-use and outside memory look alike. The `ramhead` placement and its 21 call cells are `SKIP` (reason 1). |
| Scratchpad | Not a placement. A whole-scratchpad `sceIoWrite` from `0x00010000` wrote its step and never returned (first launch); the watchdog recovered the PSP. |
| End of VRAM | `0x04200000` by the DMA engine: `sceDmacMemcpy` of the last VRAM page and of its last 64 bytes returned 0 and the page copied. A one-page `sceIoWrite` from the last VRAM page never returned (third launch), so no file call is handed a VRAM pointer; the 7 VRAM file cells are `SKIP` (reason 5). |
| Reading past the top of user RAM | `sceIoWrite`, `sceDmacMemcpy` and `sceDmacTryMemcpy` from a buffer whose last 0x100 bytes end at `0x0a000000` with length 0x100 + 0, 1, 4 and 0x1000 all returned success and copied every requested byte (`sceIoWrite` returned the whole length). No call checked the source range against the top of the user partition. |
| Reading past the end of VRAM | `sceDmacMemcpy` and `sceDmacTryMemcpy` from a buffer ending at the VRAM end with the same lengths all returned 0 and copied every requested byte, with all 0x1100 sink bytes changed for the longest. |
| Writing at the edge | Delta 0 (the buffer exactly at the edge) ran for `sceIoRead` and both DMA calls and returned success with 0x100 bytes changed. Deltas 1 and 4 stayed `SKIP` (reason 3): the safety gate sends a write past an edge only after the same API refused the same overrun on the reading side, and none did. |
| CPU load and store past an edge | `SKIP` (reason 5): a fault in user mode cannot be recorded by the mechanisms the probes use. |

Provenance of the run: probe commits `2ecb1893` (VRAM end by DMA oracle) and `bb3f36e4` (a file
read's buffer is written back before it is checked, because the first control recorded only 0x40
changed bytes from a stale line). Two earlier launches hung on a file call and were kept as
findings, not repeated.

Comparison with Nakagawa's guest-range validation (AGENTS.md section 6): the runtime accepts a DMA
or file source that runs past the top of user RAM as long as it stays inside the guest arena
(`[0, 0x0c000000)`), which agrees with the reading cells. One disagreement was found and fixed: a
`sceDmacMemcpy` source that starts in VRAM and runs past its end into the swizzled mirror returned
an error in the runtime while the PSP copies it. `dmac_transfer` in `src/rt/hle_cache_dma.c` now
copies such a source through a bounce buffer; the regression is in `hle-thread-selftest`
(`test_dmac_hardware_semantics`, "a VRAM source running past the end of VRAM").

Not measured, so not claimed: the bottom of user RAM, the scratchpad bounds, any write past an
edge, `sceIoRead` into a boundary buffer beyond delta 0 (#1380), and a CPU fault at an edge.

### #1375 and #312 captures 2026-11-01

The captures below came from one case per `nkctl probe` launch with the runner's
`transport-write` preflight. The first measured launches reported `pspver 6.6.0`.
On the next launch attempt the PSP came back in boot 96 and reported `pspver 6.6.1`.

`PSP-NULLCODE-001` used source commit `17cc8ee302bb096aa7d88af20eea94127f5c13a6`.
The entry stub records `$ra`, `$sp`, `$gp`, `$a0-$a3` and `$t0-$t3` before its C
prologue. The measured `$ra`/stack/global-pointer and argument values were:

| Entry | `$ra` | `$sp` | `$gp` | `$a0-$a3` | Calls observed |
| --- | --- | --- | --- | --- | ---: |
| Thread | `0x0b7eecb0` | `0x0b7eecb0` | `0x0a0e01e0` | `0x00000004, 0x0b7eecf0, 0xdeadbeef, 0xdeadbeef` | 1 |
| Callback | `0x0b7ae9e8` | `0x0b7ae9e8` | `0x0a0e01e0` | `0x00000001, 0x10203040, 0x2468ace0, 0x00000000` | 1 |
| Alarm | `0x0880cfb0` | `0x0880cfa0` | `0x0a0e01e0` | `0x11223344, 0x00000000, 0x00000000, 0x00000000` | 1 |
| VTimer | `0x0880cfa0` | `0x0880cf90` | `0x0a0e01e0` | `0x05516c7d, 0x0880cfb0, 0x0880cfb8, 0x55667788` | 1 |
| VBLANK sub-interrupt | `0x0880cfb0` | `0x0880cfa0` | `0x0a0e01e0` | `0x00000001, 0x89abcdef, 0x00000000, 0x00000000` | 3 |

These raw `$ra` values differ from the design's expectation that the return address
would be outside user space. `CreateThread(NULL)` returned a UID; `ReferThreadStatus`
returned 0 and reported entry 0; `DeleteThread` returned 0. `CreateCallback(NULL)`
also returned a UID; `ReferCallbackStatus` returned 0 and reported callback 0;
`DeleteCallback` returned 0. A NULL VBLANK registration returned 0 for slot 1;
its immediate `ReleaseSubIntrHandler` returned `0x80020068`. It was never enabled.
`sceGeDrawSync(0)` returned 0, `sceGeSetCallback({NULL,NULL})` returned ID 1, and
`sceGeUnsetCallback` returned 0. No NULL interrupt or GE handler was enabled or
queued. The P1/P2 envelope remains `CAPTURED`, not acceptance-eligible, because the
two intentional non-invocation rows are `SKIP` records.

The separately guarded thread invocation returned 0 from `sceKernelStartThread` and
produced an exprint frame: instruction bus error (ExcCode 6), EPC 0, BadVAddr 0,
Cause `0x10000018` (BD clear), Status `0x00088613` (user mode). Its envelope was
acceptance-eligible. The callback invocation's `sceKernelNotifyCallback` returned 0,
but `sceKernelCheckCallback` did not return before the case timeout; no frame was
available, and `nkctl`'s watchdog recovered the PSP to a qualified boot. This is a
captured hang, not a measured callback exception.

`PSP-EXCEPTION-FETCH-001` captures were made on the owner PSP-3000; system software 6.61 and
ARK-5.1.0 are owner-reported. The runner measured `pspver` per launch. The P1/P2 and fetch-from-zero
runs reported 6.6.0; the first `0x08000000` launch reported 6.6.1; the later `0x40000000` launch
reported 6.6.0. These exception results stay separated by firmware; no cross-version comparison of
fault semantics is claimed.

- Fetch from `0x00000000` at `pspver 6.6.0` retained an instruction bus error frame: EPC `0`,
  BadVAddr `0`, Cause `0x10000018` (BD clear). The source-bound envelope is diagnostic-only because
  the faulting case cannot emit its completion marker or complete the host0 round trip.
- Fetch from `0x08000000` at `pspver 6.6.1` retained an instruction bus error frame: EPC `0x08000000`,
  BadVAddr `0`, Cause `0x10000018` (BD clear), Status `0x40088613`. This capture is diagnostic-only:
  the host0 round trip failed, and the PRX source commit `9e78dd00d628d07d1f7cc28e6d7af5970ab994f9`
  did not match the then-current worktree head. A later exact-head run at `pspver 6.6.0` emitted the
  `0x08000000` armed marker but `exprint` returned the earlier `0x40000000` frame; that stale frame
  is not cited.
- Fetch from `0x40000000` at `pspver 6.6.0` retained an instruction bus error frame: EPC `0x40000000`,
  BadVAddr `0`, Cause `0x10000018` (BD clear), Status `0x40088613`. This capture is diagnostic-only:
  the host0 round trip failed and the PRX source commit did not match the then-current worktree head.
  No exact-head `0x40000000` follow-up was run.

All three fetch cases stop at the intentional user-mode fault, so a completion sentinel or host0
round trip cannot follow the measured instruction without changing the probe. They remain diagnostic.
The P1/P2 envelope also remains diagnostic because its deliberate VBLANK and GE non-invocation rows
are `SKIP`; adding a terminal record would not change those row results.

For #312, exact-head trace PRXs built at `194abdf0ec4f5200f2b766ff4e0a710acd51c9d2` passed the
PSPSDK build and user-mode import gate. The `insn-trace` launch reported `pspver 6.6.0`, but stopped
at its `transport-write` preflight because the previous faulting module was not proven unloaded.
The runner marked `PHYSICAL_INTERVENTION_REQUIRED`; the one bounded `nkctl` recovery returned
`NEEDS_PERSON` after the PSPLink channel remained unavailable. The trace PRX was not loaded, so no
FPU/VFPU state records or delay-slot exception frame were captured. `insn-trace-exception` was not
launched. The lock was released and the WSL USBHostFS server stopped; further PSP work needs owner
intervention. The owner power-cycled the PSP, and these runs were made on 2026-11-02; see
[#1375 and #312 runs 2026-11-02](#1375-and-312-runs-2026-11-02).

### #1375 and #312 runs 2026-11-02

After the owner's power cycle, five launches ran under the hardware-lock protocol on the project
PSP-3000. The console is system software 6.61 with ARK-5.1.0 (owner-reported), and PSPLink reported
`pspver` 6.6.1 (0x06060110) on boots 98, 99 and 100. Every launch was one case through `nkctl probe`,
after the runner's `transport-write` preflight. The PRXs were built from a clean clone at exact source
commit `1fbab0c665766a70ac4375fa4d2820be2ae9a986`, and the worktree stayed at that commit. Each
preflight's `exprint` reported "No exception occurred" except where noted. So every frame cited below
was raised by its own launch. The raw logs and frames stay private.

- **`insn-trace` (`PSP-TRACE-001`, boot 98).** The envelope is acceptance-eligible: source commit
  binding `MATCH` on a clean committed tree, a strict golden sequence, teardown `PASS`.
  `tools/psp_oracle/insn_trace.py` turned the log into four v2 `PSP_HARDWARE` traces, and each one
  agrees with Nakagawa's `LOCAL_COSIM` trace of the same words under `strict_hardware_diff`
  (`STRICT_V2_AGREEMENT`). `alu-branch-ls` (105 records) and `delay-slots` (27) reproduce the
  2026-10-29 step-record digests exactly. These are same-`pspver` repeats.
  - `fpu-state` (4 records, SHA-256 of the step records
    `d6ab944213f8e5fd57bb018f2fc228a5e18677e8b383e369ce191ab3f3f2e2e7`): `add.s` wrote f2 =
    `0x40700000`, `mfc1` moved it to r8, `c.eq.s` left FCR31 = `0x00800000` (condition bit set) and
    `cfc1` read that into r9.
  - `vfpu-state` (5 records, `a42868073c7695c17dbb3b7775e0f036b45e218173d8025511d71ca37bb392aa`):
    `mfv` read S000 `0x3f000000`, S001 `0x40000000` and S200 `0x40400000`, `mtv` wrote S000 from r10
    (`0x0a0a0a0a`), and a second `mfv` read `0x0a0a0a0a` back.

  `tools/test_insn_trace.py` pins all four digests.
- **`exception-a3-fetch-08000000` (`PSP-EXCEPTION-FETCH-001`, boot 98).** This was an instruction bus
  error: EPC `0x08000000`, Cause `0x10000018` (ExcCode 6, BD 0), Status `0x40088613`, BadVAddr
  `0x0000002D`. The faulting thread outlived the module unload, and the case has no completion marker
  or host0 round trip, so the envelope is not acceptance-eligible and the frame is diagnostic.
- **`insn-trace-exception` (`PSP-TRACE-EXCEPTION-001`, boot 99).** This was a Breakpoint exception:
  EPC `0x0880464C`, Cause `0x90000024` (ExcCode 9, BD 1), Status `0x40088613`, BadVAddr `0x0000002D`.
  The EPC is the armed record's address of the always-taken `beq`, so the `break` in its delay slot
  reports the branch address with BD set. That is the same EPC and Cause as PSP-A2-01 (2026-09-17).
  Status differs from that run's `0x00088613` only in CU2 (`0x40000000`), which the probe's VFPU-enabled
  thread carries. The module stayed loaded after the break, so `nkctl` requalified the PSP with a
  PSPLink soft reset (boot 99 to 100). The envelope is diagnostic for the same reasons as the fetch
  cases.
- **`exception-a3-fetch-40000000` (`PSP-EXCEPTION-FETCH-001`, boot 100).** This was an instruction bus
  error: EPC `0x40000000`, Cause `0x10000018` (ExcCode 6, BD 0), Status `0x40088613`, BadVAddr
  `0x0000002D`. The frame is diagnostic.

Not cited: an earlier `insn-trace-exception` launch on boot 98. Its `exprint` returned the
`0x08000000` fetch frame from the same boot unchanged (same thread ID and EPC), and the worktree was
dirty during it. PSPLink's `exprint` showed the first exception of a boot for the rest of that boot.
So a faulting launch is cited only when it ran on a boot with no earlier exception, with that boot's
preflight `exprint` reporting none.

BadVAddr read `0x0000002D` in the bus error frames and in the Breakpoint frame on boots 98, 99 and 100.
On 2026-11-01 it read 0. Neither an instruction bus error nor a breakpoint writes BadVAddr, so that
field holds an earlier value, and none of these frames measures it. Values at `pspver` 6.6.1 match the
2026-11-01 captures at `pspver` 6.6.0 for EPC, Cause and Status. That comparison is offered only as
firmware-insensitive CPU behaviour, not as a firmware claim.

### PSP-GE-SYNC-001 runs 2026-10-31

Four `ge-sync-ids` launches, each preceded by `transport-write`, ran on the project PSP-3000 (system software
6.61, ARK-5.1.0 (owner); `pspver` 6.6.0 except where noted) on
2026-10-31 under the hardware-lock protocol: revision `96fe29f6` on boot 80 and `f6da6125` on boot 81 (PSPLink
`pspver` 6.6.0, standalone PSPLink after a soft reset; complete but not acceptance-eligible, their bounded
blocking cells were recorded as `TIMEOUT`), then `66940d76`, which records that outcome as data (`out1` = 0, the
call had not returned within 200 ms), twice on boot 86: first with `pspver` 6.6.1 (not eligible: the runner's
checkout was not at the source commit) and then with `pspver` 6.6.0, the acceptance-eligible launch the
measured index cites. The runtime (`src/rt/hle.c`, #1374) follows the cells that agree in every launch and the
GE driver's list lifecycle as uofw reconstructs it (`src/kd/ge/ge.c`, MIT). The raw logs stay private.

Agreeing in every launch (measured):

- `ge-list-sync-unknown-poll`: `sceGeListSync(0x0badf00d, 1)` and `sceGeListSync(-1, 1)` return
  0x80000100; `sceGeDrawSync(1)` reads 0.
- `ge-list-dequeue-unknown`: `sceGeListDeQueue(0x0badf00d)` returns 0x80000100.
- `ge-list-sync-unknown-wait`: `sceGeListSync(0x0badf00d, 0)` returns 0x80000100 at once.
- `ge-sync-invalid-mode`: `sceGeListSync(qid, 2)`, `sceGeDrawSync(2)` and `sceGeDrawSync(-1)` return
  0x80000107.
- `ge-list-sync-cancelled-poll`: a list stalled at its start and removed by `sceGeBreak(1)` peeks
  0x80000100.
- `ge-list-sync-cancelled-wait`: `sceGeListSync(qid, 0)` on that list did not return within 200 ms.
- `ge-list-sync-completed-wait`, `ge-list-sync-stale-wait`: `sceGeListSync(qid, 0)` on a completed
  list returns 0 at once, also when its peek already reads 0x80000100.
- `ge-list-sync-after-draw-wait` (the two `66940d76` launches): after a completed `sceGeDrawSync(0)`, a
  completed list peeks 0x80000100.

Not consistent, and not cited:

- `ge-list-sync-completed-poll`, `ge-list-sync-after-reenqueue`, `ge-list-sync-stale-1`,
  `ge-list-sync-stale-2`, `ge-list-sync-stale-3`: a completed list's peek before any `sceGeDrawSync(0)`.
  In the `pspver` 6.6.1 launch every completed list peeked 0 and dequeued 0x80000021 (BUSY) until the
  probe's own `sceGeDrawSync(0)`; in the `pspver` 6.6.0 launches some or most peeked 0x80000100 (and
  dequeued 0x80000100) within 1 ms of their completion. Nothing in the driver's list lifecycle frees a slot
  there unless another caller's `sceGeDrawSync(0)` or enqueue does; the runtime, where the game is the only
  GE client, keeps a completed list's peek at 0 until a `sceGeDrawSync(0)` frees its slot, as the 6.6.1
  launch shows.
- `ge-draw-sync-after-reset-wait` (`ge-draw-sync-idle-wait` in the first two revisions, which ran it after
  the reset): after the reset of a stalled list, `sceGeDrawSync(0)` returned 0 in some launches and did not
  return within 200 ms in others. With no list active the runtime returns 0.

Not measured yet: a dequeue of a list that is queued behind another, and the queued peek.

### PSP-CPU-TIMING-001 measured run 2026-10-27

One acceptance-eligible `cpu-timing` launch, preceded by `transport-write`, ran on the project PSP-3000 / 6.61 /
ARK-5.1.0 / PSPLink v3.2.1 on 2026-10-27 from commit `3a14a88e`, on boot 49 in standalone PSPLink (game context,
after a PSPLink soft reset), under the hardware-lock protocol and Nakagawa Link's watchdog. The stream was
complete under the runner's strict contract (65 semantic records and `cpu-timing-complete`), every record
`PASS`, with a clean teardown check, in 10.1 s. The raw host0 log and envelope stay private; this entry
publishes derived values only.

Two earlier launches that day were not acceptance-eligible, although every other record passed: on boot 47
(`299c0519`) standalone PSPLink displayed no framebuffer, so the display cell was `SKIP`; on boot 48
(`49ae70f4`) the probe's own framebuffer, set with `PSP_DISPLAY_SETBUF_IMMEDIATE`, was refused with
`0x80000107` because the set changed the stride. The probe now sets its buffer, and later the null one, on
the next frame. On boot 49 `cpu-timing-framebuffer` reports that the probe displayed its own 8888 buffer
(stride 512) at the start of eDRAM and that setting back the null framebuffer returned 0.

Method. The measurements run at 333/166 MHz and the boot clocks are restored afterwards. A `result` is
hundredths of a CPU cycle per counted instruction or per API call, after subtracting a matched control loop,
over the median of seven trials on the 1 us system timer ([`tests/fixtures/psp_oracle/README.md`](../tests/fixtures/psp_oracle/README.md)
describes the bodies). The tables give `result / 100`.

CPU cycles per counted instruction, unrolled bodies of eight:

| Cell | 2048 blocks | 8192 blocks | 32768 blocks |
| --- | --- | --- | --- |
| `alu-addu` | 1.01 | 1.01 | 1.01 |
| `alu-shift` | 1.01 | 1.01 | 1.01 |
| `alu-logic` | 1.00 | 1.00 | 1.01 |
| `multu-mflo-pair` | 3.02 | 3.03 | 3.02 |
| `divu-mflo-pair` | 10.63 | 10.59 | 10.59 |
| `load-cache-hit` | 1.01 | 1.00 | 1.01 |
| `store-cache-hit` | 2.76 | 2.76 | 2.77 |
| `branch-taken-delay` | 2.01 | 2.02 | 2.01 |
| `branch-not-taken-delay` | 1.01 | 1.01 | 1.01 |
| `branch-useful-delay` | 2.01 | 2.03 | 2.02 |
| `fpu-add-s` | 4.52 | 4.56 | 4.54 |
| `fpu-mul-s` | 4.52 | 4.54 | 4.54 |
| `fpu-div-s` | 30.68 | 30.64 | 30.63 |
| `vfpu-add-s` | 4.40 | 4.40 | 4.42 |
| `vfpu-mul-s` | 4.40 | 4.42 | 4.42 |

Streamed accesses, one cache line apart over a 128 KiB buffer, CPU cycles per access:

| Cell | 32 blocks | 128 blocks | 256 blocks |
| --- | --- | --- | --- |
| `load-cache-miss` | 8.78 | 59.14 | 59.12 |
| `store-cache-miss` | 10.89 | 110.61 | 111.32 |

API calls (the semaphore signal-and-wait and LwMutex lock-and-unlock pairs count as two calls each):

| Cell | CPU cycles per API call | Counted calls per trial | Median measured / control us |
| --- | --- | --- | --- |
| `syscall-display-setframebuf` | 419 | 2048 | 2578 / 1 |
| `syscall-display-accumulated-hcount` | 247 | 2048 | 1522 / 1 |
| `syscall-ge-drawsync-done` | 0 | 4 | 0 / 0 |
| `syscall-ge-list-enqueue` | 2331 | 1 | 8 / 1 |
| `syscall-ge-list-update-stall` | 2997 | 1 | 10 / 1 |
| `syscall-sema-signal-wait` | 483 | 4096 | 5945 / 1 |
| `syscall-lwmutex-lock-unlock` | 67 | 4096 | 829 / 1 |

The GE cells use one call per trial, so their 1 us timer resolution is about 333 cycles; four completed
`sceGeDrawSync(0)` calls stayed below that resolution. `sceDisplayWaitVblankStart` is wall latency, not CPU
service time: median 16682 us over 7 trials (range 15590 to 16694 us).

Not measured: other instruction classes, dependent versus independent issue, other clocks than 333/166 MHz,
the VSH context, and any PSP model other than this PSP-3000.

Exact strict result IDs (66 ordered records including the terminal record):

```text
cpu-timing-clock
alu-addu-2048
alu-shift-2048
alu-logic-2048
multu-mflo-pair-2048
divu-mflo-pair-2048
load-cache-hit-2048
store-cache-hit-2048
branch-taken-delay-2048
branch-not-taken-delay-2048
branch-useful-delay-2048
fpu-add-s-2048
fpu-mul-s-2048
fpu-div-s-2048
vfpu-add-s-2048
vfpu-mul-s-2048
alu-addu-8192
alu-shift-8192
alu-logic-8192
multu-mflo-pair-8192
divu-mflo-pair-8192
load-cache-hit-8192
store-cache-hit-8192
branch-taken-delay-8192
branch-not-taken-delay-8192
branch-useful-delay-8192
fpu-add-s-8192
fpu-mul-s-8192
fpu-div-s-8192
vfpu-add-s-8192
vfpu-mul-s-8192
alu-addu-32768
alu-shift-32768
alu-logic-32768
multu-mflo-pair-32768
divu-mflo-pair-32768
load-cache-hit-32768
store-cache-hit-32768
branch-taken-delay-32768
branch-not-taken-delay-32768
branch-useful-delay-32768
fpu-add-s-32768
fpu-mul-s-32768
fpu-div-s-32768
vfpu-add-s-32768
vfpu-mul-s-32768
load-cache-miss-32
store-cache-miss-32
load-cache-miss-128
store-cache-miss-128
load-cache-miss-256
store-cache-miss-256
syscall-display-setframebuf
cpu-timing-framebuffer
syscall-display-accumulated-hcount
cpu-timing-ge-idle
syscall-ge-drawsync-done
syscall-ge-list-enqueue
syscall-ge-list-update-stall
cpu-timing-gu-teardown
syscall-vblank-start-latency
cpu-timing-sync-setup
syscall-sema-signal-wait
syscall-lwmutex-lock-unlock
cpu-timing-done
cpu-timing-complete
```

### PSP-UMDIO-001 measured run 2026-10-17

Acceptance-eligible measurement on a PSP-3000 with firmware 6.61 and ARK CFW,
at public commit `e2180970`. A UMD was inserted; `sceUmdCheckMedium` returned 1
and `sceUmdGetDriveStat` returned `0x32` both before and after the calls. Every
successful open or directory open returned descriptor 3 and its matching close
returned 0. The probe did not activate the UMD or perform any read, write, seek,
ioctl, devctl, or getstat through a raw descriptor; those semantics remain
unmeasured.

| Call | Flags | Result |
| --- | --- | --- |
| `sceIoOpen("umd0:")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("umd1:")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("umd:")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("umd0:/")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("umd1:/")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("disc0:")` | `PSP_O_RDONLY` | `0x80010016` |
| `sceIoOpen("disc0:/")` | `PSP_O_RDONLY` | `0x80010002` |
| `sceIoOpen("disc0:/PSP_GAME")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("disc0:/PSP_GAME/SYSDIR")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("disc0:/UMD_DATA.BIN")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoOpen("umd0:")` | `PSP_O_RDONLY \| 0x000f0000` | descriptor `3`; close `0` |
| `sceIoOpen("umd1:")` | `PSP_O_RDONLY \| 0x000f0000` | descriptor `3`; close `0` |
| `sceIoOpen("msstor0p1:/")` | `PSP_O_RDONLY` | descriptor `3`; close `0` |
| `sceIoDopen("umd0:")` | — | `0x80020325` |
| `sceIoDopen("umd1:")` | — | `0x80020325` |
| `sceIoDopen("umd:")` | — | `0x80020325` |
| `sceIoDopen("disc0:")` | — | `0x80010016` |
| `sceIoDopen("disc0:/")` | — | descriptor `3`; close `0` |
| `sceIoDopen("disc0:/PSP_GAME")` | — | descriptor `3`; close `0` |

The recorded cells are `umd-state-before`, `io-open-0000`, `io-open-0001`,
`io-open-0002`, `io-open-0003`, `io-open-0004`, `io-open-0005`, `io-open-0006`,
`io-open-0007`, `io-open-0008`, `io-open-0009`, `io-open-0010`, `io-open-0011`,
`io-open-0012`, `io-dopen-0000`, `io-dopen-0001`, `io-dopen-0002`,
`io-dopen-0003`, `io-dopen-0004`, `io-dopen-0005`, `umd-state-after`, and
`umdio-done`.

### PSP-UMDRAW-001 raw UMD read probe

Status: CAPTURED, not measured. The source-owned case opens only umd0: with read-only flags.
It records 64-bit seek results as low then high words, sceIoLseek32 results,
read counts, the single immediate async poll and its following wait,
sceIoGetstat, and UMD state before and after. Reads request at most 32,768
bytes. The only disc bytes emitted are the first eight bytes of designated
sector-16 reads, plus a whole-buffer-zero flag; no checksum or other payload is
recorded. The async request is waited before the descriptor closes. The host
fixture uses a synthetic byte-addressed disc and is not hardware evidence.

Two incomplete hardware captures are now recorded. The first, from local
source commit 6a9a39aa on 2026-10-17, emitted 31 result records through
size-4096-read, then stopped at the combined size-32768-read progress marker.
It reached the 360-second host case timeout without umdraw-done; the runner
could not verify module unload or the host0 round-trip.

The second, from local source commit 97ccbf87 on 2026-10-18 after an
owner-confirmed power-cycle, passed the transport-write preflight and recorded
all raw-read results through 4096 bytes. The updated probe emitted separate
size-32768-seek and size-32768-read markers. Its last host0 write was 27.2
seconds after launch; no 32 KiB result or umdraw-done arrived within the
900-second host case timeout. The runner stopped with HOST0_ROUNDTRIP_FAILED.
PSPLink was absent from usbipd list during recovery, later ver retries failed,
and module unload was not verified.

The 900-second event is a host-harness timeout followed by transport loss. It
does not establish the PSP sceIoRead return semantics or distinguish a PSP call
hang from a USBHostFS/PSPLink loss. No raw UMD read or seek semantics are
measured. The former runner required a physical power-cycle before another
launch. Under the device-state attestation route, keep the same-boot refusal;
resume only after the controller has recovered and requalified PSPLink on a
newer boot. Physical intervention remains for a hard kernel hang, a dead cable
or PC, an inert boot, or low battery.

A third bounded run on 2026-10-18, from a local probe variant whose size cells
stopped at 24,576 units, emitted every remaining record through umdraw-done,
but the session lost its host0 round-trip afterwards, so teardown is unproven
and the capture is not acceptance-qualified either. Read together, the
captured cells show what the console counts:

- Positions are 2048-byte sectors. SEEK_SET 16 returns 16; after SEEK_SET
  32768 a read returns an all-zero buffer, not the volume descriptor header that
  starts at byte 32768; SEEK_END 0 returns the inserted disc's last sector, its
  sector count minus one. sceIoLseek32 returns the same positions.
- Read counts are sectors too. Two consecutive 2048-unit reads from sector 16
  each return 2048 and leave the position at 4112 (16 + 2 × 2048). So each size
  cell of N requested N sectors, N × 2048 bytes, into the 32 KiB buffer. Every
  cell above 16 wrote past it, up to 64 MiB for the 32,768 cell, which fits the
  hangs and USB losses at the largest cells.
- A position of -1 or 0x7fffffff is refused with 0x8001b003 (high word
  0xffffffff) and leaves the position unchanged. A zero count is refused with
  0x80010016. One sceIoReadAsync of 2048 returned 0, its immediate poll 1, and
  its wait 0 with result 2048. sceIoGetstat on umd0: returned 0x80020325. The
  read-only open (flags 1) seeks the same way.

Do not relaunch this case as written: its size cells must first be expressed
in sectors, at most 16 for the 32 KiB buffer. The runtime's UMD block device
(sceIoRead, sceIoLseek and sceIoLseek32 on umd0:, umd1: and umd:) follows these
captured cells. Its asynchronous reads and seeks (sceIoReadAsync, sceIoLseekAsync,
sceIoLseek32Async, sceIoCloseAsync and the poll, wait and status calls) go through
the runtime's asynchronous request queue and complete through the same sector
calls, matching the captured async cells: submission returns 0, an immediate poll
returns 1 and the wait stores the sector count. A synchronous read or seek while a
request is pending is refused as busy, as for files. The completion delay is the
queue's synthetic two-import policy, not a measured interval. The device's
refusals (a zero count, a destination that cannot hold the sectors) are the
request's result rather than the submission's, as the I/O manager hands the
request to its worker before the device read runs; no cell captures them. It keeps a named boundary for a read that crosses the last sector,
for sceIoOpenAsync, sceIoWriteAsync and sceIoIoctlAsync on the device, and it
refuses every position past the last sector: the edge between the last sector
and 0x7fffffff is inferred from SEEK_END, not captured.

Captured result-record IDs:

```text
umd-state-before, raw-open-extra, seek-set-0, seek-set-16, seek-set-32768,
seek-cur-0, seek-end-0, seek-set-1, seek-set-neg1, seek32-set-0,
seek32-set-16, seek32-set-32768, seek32-end-0, pos-advance-seek,
pos-advance-first, pos-advance-second, pos-advance-cur, byte-sector16-seek,
byte-sector16-read, size-1-seek, size-1-read, size-512-seek, size-512-read,
size-2047-seek, size-2047-read, size-2048-seek, size-2048-read,
size-2049-seek, size-2049-read, size-4096-seek, size-4096-read
```

The fixed output sequence is umd-state-before, raw-open-extra, seven 64-bit
seek cells, four 32-bit seek cells, pos-advance-seek plus two consecutive reads
and pos-advance-cur, byte-sector16-seek and byte-sector16-read, seek/read pairs
for sizes 1, 512, 2047, 2048, 2049, 4096, 32768 and 0,
unaligned-seek/unaligned-read, far-seek/far-read, async-seek, async-read,
async-poll, async-wait, async-data, getstat, raw-close, readonly-open with
three seeks and readonly-close, umd-state-after, and umdraw-done.

The registry probe opens the registry and categories in read mode and never
calls a write, create, remove, or flush API. Values are emitted only for keys
the runtime models (`language`, `button_assign`, date/time format, `timezone`,
`summer_time`, and `adhoc_channel`); other keys emit name, type, and size only.
The resulting registry and console-specific files remain in the private
campaign output directory.

The font-registry probe (`registry-font`, `tests/fixtures/psp_oracle/registry_walk.h`)
opens no category by a literal path. On PSP-3000 6.6.1 opening a missing
category creates it, so the probe lists the root through the registry handle
itself and opens a category only after its open parent listed it as a
directory with a name shorter than the 26-byte stored-name limit. If the
registry handle does not list the root, or its listing does not show the
measured `CONFIG` category as a directory, the probe opens nothing below it and
records that result. It enters only `/DATA`, `/DATA/FONT`, `/SYSPROFILE` and
`/SYSPROFILE/RESOLUTION` and what lies below the last two, and reads values only
there. The build pins the probe's `sceReg` imports to the eight read calls. On the
2026-11-10 PSP-3000 launch (XMB context, captured only) `sceRegGetKeysNum` on the
registry handle returned `0x8008272E`, so the probe opened nothing below the root.

The `font-files` case (`PSP-FONTFILES-001`, `tests/fixtures/psp_oracle/font_files.h`)
is not in the campaign queue; it runs only when the maintainer asks for it. It
lists `flash0:/font`, opens each regular file read-only, and copies it to
`host0:/fonts/` for the maintainer's private use, verifying each copy with
SHA-256 over the flash0 read, the host0 read-back and a second flash0 read. The
copies and digests are private evidence and are never committed. The user-facing
Nakagawa Font Copy app (`src/psp_companion/fontcopy.c`) runs the same code with its
own settings: `.pgf` files only, its Memory Stick folder in place of `host0:/fonts`,
and the firmware font names opened one by one when the listing is refused.

On the PSP-3000 (ARK-5 5.2.0, XMB context), the case listed `flash0:/font` from
user mode: 23 entries, 21 of them regular files, each copy verified. The
2026-11-11 boot-190 run (`a39f7a14c`) still ended with `status=FAIL`. probe.c
records every host0 path opened with `PSP_O_CREAT` for teardown to remove, in a
16-entry table; the 21 copies overflowed it, and teardown removed 16 of them. The
copies now track only their descriptors. The boot-193 run of the fixed source
(`e7eb9987`) completed with `status=PASS` and was acceptance-eligible, and all 21
copies stayed on host0.

The campaign queue is ordered in `tools/psp_oracle/run_psplink.py`. It starts
with the host0 `transport-write` preflight, then the new cases above, followed
by the remaining README `NOT_RUN` cases: smoke, thread exit/delete, teardown,
I/O matrix, display mask duty, display waits, FPU, cache alias, audio, GE
non-finite, DMA cells, five invalid-tail cases, and four mutex cases. The
already measured `delay-zero` case is excluded. The runner launches one PRX per
boot, performs a PSPLink soft reset between completed cases, validates the
whole private plan in offline dry-run mode, and checkpoints each case. A timed
out or incomplete launch stops the queue. The checkpoint records the boot
number qualified for the interrupted case. Resume requires a fresh,
same-session device-state record with a strictly newer boot number, a successful
PSPLink qualification, a current timestamp, and a healthy watchdog on that
boot. Here `healthy` means the watchdog is running without disabled, crashed,
exhausted, or low-battery flags; the independent 600-second healthy-uptime
milestone is also recorded. The former `--confirm-power-cycle` override is removed because a manual
confirmation does not identify the boot that ran the case. A missing, stale,
wrong-session, unqualified, or same/older-boot record keeps the campaign
stopped. A stop before a launch, such as a transport start failure, keeps the
checkpoint at the same case and does not require a newer boot.

## 1. The gap this closes

With no pair of strict v2 hardware inputs, `tools/verify_gates.py` reports:

```text
NOT_RUN: set both PSP_HARDWARE_TRACE and LOCAL_COSIM_TRACE
```

The codegen and microtest comparisons still accept legacy v1 traces, and the verifier reports
those as `CORROBORATIVE_ONLY`. A v2 `PPSSPP_CORROBORATIVE` trace is also corroborative only.
Neither can satisfy the hardware gate: that gate requires a matching `PSP_HARDWARE` and
`LOCAL_COSIM` pair, validated by `strict_hardware_diff`. Agreement with another reimplementation
remains corroboration, not hardware evidence.

A PSP running custom firmware executes on real Allegrex silicon and is the only ground truth
available in the absence of documentation.

## 2. Integration surface that already exists

| Existing piece | Role |
| --- | --- |
| [`TRACE_FORMAT.md`](../tools/TRACE_FORMAT.md) | Versioned textual CPU-state-diff format |
| `tools/gen_microtest.py` | Emits CRT-free Allegrex test modules; takes `--groups` / `--opcodes`; seeded and deterministic |
| `tools/microtest_gate.py` | Compares `src/ref` against an oracle trace, truncated at the first syscall so everything compared is pure CPU |
| `tools/codegen_gate.py` | Same shape, generated code vs oracle |
| `tools/verify_gates.py` | Reports trace tiers and runs the strict hardware gate; absent hardware inputs are `NOT_RUN` |
| `src/rt/vfpu_interp.c`, `vfpu_fuzz.c` | Existing differential harness over pinned tables |

The legacy v1 trace header is:

```text
# psp-recomp trace v1 target=<name> oracle=<ppsspp|interp|recomp> start_pc=<hpc> steps=<N>
```

Strict v2 adds the `source_tier` field (`PSP_HARDWARE`, `LOCAL_COSIM`, or
`PPSSPP_CORROBORATIVE`) and the identity fields described in
[`TRACE_FORMAT.md`](../tools/TRACE_FORMAT.md). The `insn-trace` probe emits `PSP_HARDWARE` traces of
the source-owned microprograms (#312, `PSP-TRACE-001` above); arbitrary code is not traced.

## 3. Architecture: a resident runner, not per-test rebuilds

Generating and cross-compiling a module per test costs a `psp-gcc` build and an upload per
iteration. Instead, build **one resident runner PRX that interprets test descriptors**:

```text
  Host                                     PSP (CFW + PSPLink)
  ----                                     -------------------
  write descriptor  ──> host0:in/NNN.bin ──> set state, execute, dcache writeback
  read + compare   <── host0:out/NNN.bin <── write result vector
  localize divergence, patch, repeat
```

The runner is built once. Each iteration is a file write, a device-side execution, and a file
read. This is the difference between a message pass and a build step, and it is what makes the
loop viable at all.

**`host0:` maps to the host directory `usbhostfs_pc` was started in.** That is the automation
primitive: no memory-stick swapping, no manual copying.

### Why not emit full per-instruction traces on hardware

Single-stepping via the PSPLink GDB stub would let the existing gates run unmodified, but it is
slow (est. tens to low hundreds of steps/sec) and does not scale.

**Recommended split:** result-vector comparison for bulk work (needs a small new
`tools/hwtest_gate.py`), and single-step traces only to localize a divergence once found. Bulk
compare to learn *that* something diverged; single-step to learn *where*.

## 4. Three loops, ranked

### Loop A — VFPU differential fuzz (highest value)

The VFPU is under-documented and the tables in `assets/vfpu/` come from PPSSPP. The PPSSPP 2.0
release notes report bit-exact agreement with the PSP across all CPU backends for dot products
and special functions such as sine, cosine and exponentiation. We still need PSP measurements
for the operations and inputs we test here.

Generate random (opcode, prefix, register state) → execute on hardware → compare against
`sr_vfpu_interp` → minimize → regression test. Fully mechanical, no game content, serves #36.
Target prefixes, NaN propagation, rounding modes, `vrot`, divide-by-zero, denormals.
Bulk fuzz is still unbuilt; the measured Group-A/Group-B fixture cells indexed
above are the exception, not the rule.

### Loop B — Per-opcode microtests (lowest integration cost)

`gen_microtest.py` already emits the right module shape and already accepts `--opcodes`. Pointing
its oracle at hardware turns the microtest gate into a real gate.

### Loop C — Kernel/HLE semantics (largest issue payoff)

Where "PPSSPP does X" is explicitly not proof: #1 callbacks, #2 mutex/LwMutex, #13 semaphore
waiter cancellation, #14 async I/O, #16 FPL/thread-stack lifetime, #64 VBLANK sub-interrupts, #88
interrupt pending state. Bespoke per probe, but it is where the unanswered questions live.
Measured-index carve-outs (these cells need no new probe): #2 mutex context
expectations are now implemented against (dedicated handlers in `src/rt/hle.c`;
see the intr-conformance snapshot), and display-mask/vcount coalescing is
HARDWARE_MEASURED per the index above. The loops remain for the unmeasured
remainder — VBLANK sub-interrupts beyond the masked-window cells, async I/O,
FPL/thread-stack lifetime, and the interrupt-controller registers stay NOT_MEASURED until
a probe measures them. The Cause.IP line and its pending state while interrupts are
suspended are measured (`PSP-INTR-CAUSE-001`).

## 5. Device choice: PSP vs PS Vita

A Vita does **not** contain Allegrex. It runs PSP titles through Sony's PspEmu on ARM. But
Adrenaline and ARK-4 do not reimplement the PSP kernel — they modify PspEmu to boot **real PSP
6.61 firmware modules**. So the Vita splits the two layers:

| Oracle | CPU | Kernel/HLE |
| --- | --- | --- |
| PSP | real silicon | real Sony firmware |
| Vita ePSP | emulated on ARM | **real Sony firmware** |
| PPSSPP 2.0 | emulated | Reimplemented kernel and a mix of HLE and PSP library code |
| This project | reimplemented | reimplemented |

PPSSPP 2.0 can run the disc's `sceFont` module with fonts from installed firmware. It can load
`sceMpeg` from the disc or firmware. Running the PSP implementation of `sceMp4` requires both
firmware modules, `mp4msv.prx` and `libmp4.prx`.

Before interpreting a disagreement, compare the inputs, firmware versions, loaded modules and
settings. Use the pattern to choose what to investigate next.

| Pattern | Next check |
| --- | --- |
| PSP = Vita, PPSSPP differs | Check which PPSSPP backend or library ran the probe. |
| PSP = PPSSPP, Vita differs | Repeat the probe on ePSP before using the Vita as a proxy for this class. |
| PSP differs from both | Minimize the case and confirm the result on PSP hardware. |
| PSP ≠ Vita on kernel behaviour | Check for firmware differences and isolate the effect of CPU emulation. |

**Calibrate before trusting.** Run the same microtest corpus on both devices. Treat the Vita as
a proxy only for the cases where its results agree with the PSP. Record discrepancies in the
regression corpus and leave the cause open until a probe isolates it.

**Do not use the Vita for instruction semantics.** Recording an emulation layer's approximations as
hardware truth would produce something that looks like tier-1 evidence and is not.

## 6. Physical setup

> [!NOTE]
> This is the maintainer's measurement rig. You don't need it to play games, and players should not follow these
> steps. It needs custom firmware on the PSP and a USB driver change on the PC (Zadig, for the PSPLink device only),
> both at your own risk; this project never installs either. The oracle tools never write the PSP's system storage
> (`flash0`).

Requires a PSP that can run PSPLink homebrew (1000/2000/3000 use **mini-USB Type B**; the Go uses a
proprietary connector), a **Memory Stick PRO Duo**, a data-capable cable, and mains power.

1. **Device** — the measured cells above were taken on a PSP running the ARK custom firmware
   (version 5.1.0; "ARK-4" elsewhere in this document is the upstream project name). Do not cite a
   measurement against a setup you did not run it on.
2. **PSPLink** — extract the psplinkusb release to `ms0:/PSP/GAME`.
3. **Windows driver** — with PSPLink running and USB connected, use Zadig: *Options → List All
   Devices*, select **`"PSP" type B`**, install the **`libusb-win32`** driver.
4. **Connect** — run `usbhostfs_pc -t 0` and `pspsh` in two terminals, **both opened in the build
   directory**. `pspsh` gives a `host0:/>` prompt. Don't leave `-t 0` out:
   [why](HARDWARE_RUNNER_AUTONOMY.md#the-usb-link-reads-without-a-time-limit).
5. **Toolchain** — PSPSDK on the host; build homebrew as an unencrypted `.prx` with `BUILD_PRX=1`.
   Keep PSPSDK out of the native build, like the other optional tools in [SETUP.md](SETUP.md).

**Vita transport (if used):** Adrenaline exposes `ux0:/pspemu/` as the ePSP's virtual memory stick,
so `ms0:` ↔ `ux0:pspemu/`, and VitaShell serves FTP on port 1337. That routes around USB
device-mode entirely. Caveat: VitaShell's FTP needs VitaShell in the foreground while Adrenaline
takes the foreground when running, making this a batch loop rather than a tight one.

### First milestone

A hello-world `.prx` built on the host runs on the device without touching the memory stick, and
something it writes appears in the host build directory. If that is painful, reconsider before
building further.

## 7. Determinism rules

Violating these makes the oracle lie:

- **Set `fcr31` explicitly per test.** Allegrex flush-to-zero and denormal behaviour depends on it,
  and that is often exactly what is being measured.
- **Keep the measured window single-threaded / interrupts disabled.**
- **`sceKernelDcacheWritebackAll`** (or the range variant) before the host reads a result buffer,
  or stale bytes are read over USB.
- **Pin the CPU clock** (222 vs 333 MHz) for anything timing-sensitive.
- **Record model, firmware, CFW version and clock** in every trace header.

## 8. Agent execution contract

### Probe teardown for repeated launches

A probe can leave child threads asleep or runnable after its records finish. Those
threads share PSPLink's kernel namespace with the next probe: names can collide,
priorities can change scheduling, and thread stacks consume partition memory. The
probe's main thread also remains parked until its module is stopped.

Do not end the probe's main thread with `sceKernelExitDeleteThread(0)`. That bypasses
the PSPSDK CRT exit path. The observed result was a broken PSPLink
`modstun` handshake (`Module Stop/Unload 0x00000000/` was not reported), which
escalated cleanup. The exact kernel transition is not established.

Stopping and unloading a module does not end the threads it created. PSPSDK's PRX
CRT (`crt0_prx`) creates main in `module_start` and exports no `module_stop`. Its
only exit path, `exit()` to `_exit()`, runs `_fini` and `__libcglue_deinit` and then
calls `sceKernelExitGame()`. PSPLink hooks that call: with `resetonexit=1` (its
default) it resets, and otherwise it exits the calling thread without deleting it.
PSPLink's `modstun` calls `sceKernelStopModule` and then `sceKernelUnloadModule`,
and nothing in that sequence ends main. On 2026-10-08 a PSP-3000 run showed the
result. `transport-write` passed its records and `modstun` unloaded the module, but
S2 still listed one more thread than S0 (the parked main), and about 52.5 MB of
the probe's default newlib heap stayed allocated.

The probe therefore owns the stop half of its lifecycle. Main records its thread
UID first. After the completion marker it sleeps until a stop request arrives;
a wakeup sent before the sleep is counted, not lost. The probe's exported
`module_stop` sets the request, wakes main, waits up to one second for main to end,
deletes it, and returns 0. On the request, main runs the CRT runtime
de-initialisation (`_fini`, then `__libcglue_deinit`, which frees the newlib heap
and the C runtime's kernel objects) without the `sceKernelExitGame` tail, then
calls `sceKernelExitThread(0)`. If main does not end within the bound,
`module_stop` returns 1 rather than remove a thread that may still be running; the
module stays loaded and the unload and snapshot checks below report the failure.
The Makefile generates the PRX export table (`module_start`, `module_stop`,
`module_info`) into the build directory for every `probe.c` case. Releasing the heap
at stop is the general fix for repeated launches, so the default heap size is kept.
A smaller global bound would change the memory environment that existing cases
measure; only the DMAC cases bound it, for their own measurement reasons.

The probe now runs one ordered teardown after its case records: write back the data
cache; terminate, delete, and verify its created child threads; delete tracked kernel
objects and registered sub-interrupts; release audio channels and close descriptors;
free partition blocks; restore CPU/bus clocks, captured FCR31, and any pending
interrupt-resume tokens; remove tracked disposable `host0:` files; write and read a
64-byte `host0:` round-trip file for the host; append the completion marker last; and
park main in `sceKernelSleepThread()` until `module_stop` ends it. The case result log
and round-trip file remain available until the host has captured and checked them.

`tools/psp_oracle/run_psplink.py` compares three PSPLink snapshots around each launch.
It uses `modlist` for the full loaded-module inventory; `modinfo <uid>` is the
single-module query used for the unload handshake. S0 records threads,
per-partition total/largest free bytes, and modules before load. Before S0, the
runner issues `ls host0:/`, a listing that writes nothing, then re-reads the thread
list, which must match S0; a failed warm-up or a thread set that still moves blocks
the case before load. Measured 2026-10-12 (session `psp-session-1012`, PSP-3000,
PSPLink v3.2.1, commit `5ce131f4`): four `transport-write` runs all classified with
S0 = S2 = 17 threads, the qualified one as `QUALIFIED_CAPTURE`. On that device the
listing started no thread `thlist` reports — a freshly reset shell read 17 threads
before any host0 access and 17 after the listing, byte-identical — and control runs
with the warm-up disabled, and with the warm-up and the post-unload settle both
disabled, passed teardown as well. The warm-up is a conditional baseline guard: if
first host0 I/O starts a service thread on a particular boot, taking S0 afterwards
includes it in the baseline. These campaigns did not observe a new thread and did
not establish that a service thread caused the original 17-versus-18 discrepancy,
which did not reproduce on the measured boot.
S1 records them after the completion marker and before unload; `modinfo <uid> t`
must show that the probe's only remaining thread is its main thread. Right after
the `modstun` stop/unload handshake the runner settles the link before any
post-unload PSPLink command: it issues `ver` through the same bounded shell
verifier as qualification (at most three attempts within
`--shell-verification-timeout`) until PSPLink answers. On 2026-10-10 seven
single-case runs captured complete data and confirmed the unload, then failed the
post-unload shell qualification and host0 round-trip the way `ver` fails right
after USBHostFS connects. The teardown report records `settle_status` (`PASS`,
`EXHAUSTED`, or `NOT_RUN` when no `modstun` was issued or the session had already
stopped) and `settle_attempts` (the number of settle `ver` commands); recovery
events carry each attempt with a `post-unload settle:` prefix. The settle never
decides the verdict: an exhausted settle adds no issue, and S2, the shell
qualification, `exprint`, and the round-trip then run in their usual order and
classify the case as they would without it. After the handshake and the settle,
S2 must match S0 for thread UID/name pairs and module UID/name pairs, with the
probe UID absent. The verdict lists the threads S2
gained or lost relative to S0. When the only extra threads are the module's own S1
threads, it also names the boundary: the probe main thread survived the module stop
and unload. The verdict also keeps PSPLink's `modstun` reply in `modstun_reply`.
Its `Status` field is the probe's `module_stop` return value: 0 only after main
ended and was deleted. Per-partition free-memory changes
are retained as diagnostics; allocator equality is not a teardown gate. The runner
also requires a qualified shell and the host0 round-trip, and it reads PSPLink's
`exprint` reply after every case (#3343). PSPLink keeps the first exception it caught
on a boot, in any thread, and every later `exprint` on that boot repeats it. On
2026-11-30 a probe's VRAM fill faulted the XMB's own graphics thread; the teardown's
`exprint` named that exception, the snapshots were clean, the case was reported PASS,
and the console froze about 13 minutes later. So only the exact reply "No exception
occurred" from a command that exited passes (`exprint_status` `PASS`). Any other reply
is `FAIL`: the issue names the exception, thread and module the frame gives, the reply
stays whole in `exprint_reply` and its named lines in `exprint_exception`, and the runner
stops with `PHYSICAL_INTERVENTION_REQUIRED` without a reset, so no further case launches on
that boot. The next launch needs a newer qualified boot: a soft reset has requalified the PSP
after a probe's deliberate exception (the `exception-a*` and `insn-trace-exception` cases),
and a console that hangs, as the XMB did, needs a power cycle. No reply, or a command that
did not exit, is `BLOCKED`, because an exception cannot be ruled out.
Missing snapshots, incomplete host0 capture, or a failed probe block recovery. Only a
completed probe with passing case records and a confirmed teardown failure may enter
the L0/L1/L2 recovery ladder. The ladder allows one PSP reset per runner campaign/session,
shared across every case in that launch: post-restart qualification, unload,
host-stack restart, or L1 transport re-attach failure may proceed to the
bounded L2 reset and transport re-attach when PSPLink shell qualification still
answers. If qualification is lost or the L1 re-attach budget is exhausted, the
runner withholds the reset command and stops at L4. An L2 re-attach failure
stops at L4.
**Repeated-launch PSPLink
teardown hardware acceptance** remains `NOT_RUN`; source and unit-test success do not
establish that a qualified console passes these checks.

### VRAM 0x110000..0x13ffff and the XMB context (#3343)

On 2026-11-30 a `ge-aa-line` launch in the XMB context filled VRAM 0x110000..0x13ffff, which lies
clear of both XMB display buffers (0x0 and 0x88000). The teardown's `exprint` named an
address-store exception in the XMB's own graphics thread on a word of that fill, and the console
froze about 13 minutes later. The XMB keeps live data in that block, and saving and restoring it
does not help, because the XMB reads it while a probe has it filled. No VRAM range is recorded as
free in the XMB context, so a probe case that writes the block draws only in the game context: it
reads `sceDisplayGetFrameBuf` first and goes on only when no framebuffer is scanned out (result
>= 0 and a null address, what standalone PSPLink reports after a soft reset, PSP-CPU-TIMING-001).
Any scanout, the XMB's included, or an unreadable display refuses the launch before it touches
VRAM or the GE. The cases, from their sources:

| Case | What it writes in the block | Measured context | Since #3343 |
| --- | --- | --- | --- |
| `ge-aa-line` (194) | colour rows of 0x110000..0x13ffff, saved and restored | XMB (boot 244), not cited | refuses any scanout in `display-check` (#3344) |
| `ge-raster-bounds` (187), `ge-depth-bounds` (192) | 0x110000..0x197fff, saved and restored | XMB (boots 214, 225 and 230) | `display-check` refuses any scanout; before, it refused a null scanout and drew only in the XMB |
| `ge-raster` (123), `ge-depth-round` (188) | the GE's depth words, 0x112000..0x113fff | `ge-raster`: not recorded; `ge-depth-round`: XMB (boot 215) | refuses any scanout; every record SKIP |
| `ge-through-z` (185) | depth and colour, 0x110000..0x120fff, saved and restored | XMB (boots 180, 226 and 229) | refuses any scanout; every record SKIP |
| `ge-rtt` (158) | its render target, 0x120000..0x120fff | XMB (boot 137) | refuses any scanout; every record SKIP |
| `dma-timing` (118) | both 1 MiB VRAM halves, the XMB's display buffers included | game context, inferred (boots 61 to 63 are recorded only as after a PSPLink soft reset) | refuses any scanout; every record SKIP |

`ge-sample`, `ge-mip`, `ge-light`, `ge-overlap`, `ge-clut-mip` and `ge-weight` write VRAM only at
0x100000..0x101fff; their depth pointer is 0x110000 with the depth test and depth writes off, so the
GE neither reads nor writes there, and they are unchanged. `solid-triangle-8888-v1` writes only the
first 1 KiB of VRAM, behind its own scanout guard.

The two `display-check` cases keep their record; its word 6 is now refuse | overlap << 1, where it
was the overlap-or-unreadable flag. The other five add no record: a refused launch writes every
registered record SKIP, with its usual word count (all 0) and, as its result, the scanned-out
address or the failed call's result. A launch that draws writes the stream it always wrote, so the
measured streams and the `ge-raster` and `ge-rtt` corpus runs keep their registered shape.
`parse_golden.ge_display_rule_problems` and `parse_golden.scanout_refusal` check a stream against
these rules. Nothing a cell measures changed, and the cited runs stand for the cells they measured.
On 2026-11-30 (UTC) all seven changed cases ran at `9a49f0d23` (a #3370 head with this tree's
probe sources) on a PSP-3000 in the game context: no framebuffer scanned out, one soft reset from
the XMB to standalone PSPLink, one launch per boot after the transport-write preflight (boots 251
to 263). Every case drew, every record PASSed, every envelope was acceptance-eligible (evidence
class `PSP_HARDWARE`, source commit `MATCH` on a clean committed tree), and PSPLink's `exprint`
read "No exception occurred" before and after each launch. The draw streams match the cited runs
as each row in `tools/psp_oracle/manifest.json` states. This is PSP hardware evidence on synthetic
patterns, one launch per case, on one console; the boots, cases and PRX SHA-256 values are in
[the run's report on #3370](https://github.com/Jstar269/Nakagawa-Recomp/pull/3370#issuecomment-7289214806), and the raw envelopes stay private. The refusal path has not
run on hardware: it needs the XMB context, which is the risk the rule removes. Any new run of
these cases needs the game context.

An AI agent may own the host-side work. It must **never**:

- install or flash custom firmware, or update console firmware;
- install USB drivers (the Zadig step);
- commit, publish or send retail game content: it stays in the private workspace (`AGENTS.md` hard limits).

Physical gates requiring a human: inserting the memory stick, firmware/CFW install, the Zadig
driver step, launching PSPLink, connecting USB, power-cycling after a hang, and Vita foreground
app switching.

An agent may own: the PSPSDK toolchain, the runner PRX and its build, the descriptor format and
codecs, `tools/hwtest_gate.py`, driving `pspsh` non-interactively, comparison, divergence
bisection, fuzz-input minimization, and writing regression tests.

**The handoff must be machine-checkable.** This is now partly shipped as
`tools/psp_readiness.py`, which verifies `psp-gcc`/`usbhostfs_pc`/`pspsh` presence and reports
`OPTIONAL_MISSING`/`HARDWARE_NOT_CONNECTED` rather than silently downgrading. Still outstanding is
the *real* precondition: that a file round-trips through `host0:` in both directions, and that
`usbhostfs_pc` is actually running and `pspsh` responds. Extend `tools/psp_readiness.py` with those
live checks; do not add a separate `tools/hw_doctor.py`.

Agents without a persistent background process cannot host `usbhostfs_pc` and cannot drive the USB
loop; route those to the batch path.

## 9. Repository changes required

1. `tools/TRACE_FORMAT.md` — strict v2 tier and identity envelope implemented; PSP-side trace
   production remains unbuilt.
2. `tools/hwtest_gate.py` — **new**, result-vector comparison.
3. `tests/fixtures/psp_runner/` — PSPSDK sources for the resident runner, excluded from the native
   build. Tracked; the `hw-verify` target and `tools/hwtest_gate.py` below are still unbuilt.
4. ~~`tools/hw_doctor.py` — **new**, the machine-checkable precondition check.~~ Superseded by the
   shipped `tools/psp_readiness.py`; add the live `host0:` round-trip check there.
5. `Makefile` — a `hw-verify` target reporting BLOCKED when no device is attached.
6. `tools/verify_gates.py` — strict v2 `PSP_HARDWARE` + `LOCAL_COSIM` consumer implemented;
   missing inputs report `NOT_RUN`.
7. `publish_audit.py` / `.gitignore` — permit homebrew traces, reject retail-derived captures.

## 10. Scope discipline

| Artifact | Status |
| --- | --- |
| Homebrew module authored here + curated, reviewed result records | Ours. The probe source and reviewed result records are committable. Raw traces, envelopes and host0 logs stay private (AGENTS.md Section 5). |
| VFPU fuzz corpus + curated, reviewed result records | Ours. The corpus source and reviewed result records are committable. Raw traces, envelopes and host0 logs stay private. |
| Any trace of the **retail game** on hardware | Game-derived. Private, permanently. |
| Frame or memory dumps from the retail title | Game-derived. Private, permanently. |

This is the strategic argument for the whole plan. A pre-republication tracker
item, historically numbered #35, was blocked on obtaining oracle evidence
without redistributing proprietary inputs. **Hardware microtests authored here are the
only oracle path identified so far that is committable**, and therefore the only one that could
ever run in public CI. Loops A and B stay entirely on the committable side; Loop C does too, as
long as probes are homebrew rather than instrumentation of the shipped title.

## 11. Limits and anti-patterns

- **Not a decompilation aid.** Recovering source that compiles to identical bytes is a
  compiler-output matching problem ([DECOMPME_INTEGRATION.md](DECOMPME_INTEGRATION.md)). Hardware
  has nothing to say about it. This is behavioural verification only.
- **Never majority-vote oracles.** With several oracles it is tempting to take best-of-N. Two
  emulators can outvote real silicon, which is exactly how an emulation artifact becomes enshrined
  as ground truth. Disagreement is data.
- **Never merge provenance.** A Vita result must never be readable as a PSP result.
- **One console is one data point.** Model and firmware differences exist; do not generalize.
- **A hardware result proves the behaviour actually executed** — one opcode, not a subsystem.
- **All oracles agreeing does not mean correct.** They may share an assumption inherited from the
  same documentation.
- **Physical intervention remains a hard stop** when software cannot run or regain its channel: a kernel hard hang,
  dead cable or PC, inert boot, or low battery needs a person. Recoverable PSPLink and probe failures use the
  controller's kill, reset, watchdog, and requalification path.
- **A whole-game hardware trace is not realistic.** Do not plan around it.

## Sources

- [PSPLink Windows setup](https://pspdev.github.io/psplink/windows.html) ·
  [PSPLink debugging](https://pspdev.github.io/debugging.html) ·
  [pspdev/psplinkusb](https://github.com/pspdev/psplinkusb) ·
  [PSPSDK](https://github.com/pspdev/pspsdk)
- [ARK-4](https://github.com/PSP-Archive/ARK-4) ·
  [Adrenaline](https://github.com/TheOfficialFloW/Adrenaline) ·
  [VitaShell](https://github.com/TheOfficialFloW/VitaShell)
